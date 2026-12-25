/* ntsync.c: Linux's ntsync driver (drivers/misc/ntsync.c, uapi linux/ntsync.h) inside this process.
 *
 * Wine (Proton 11) keeps NT events, mutexes and semaphores in the kernel through /dev/ntsync when it
 * opens, and then sets, resets and waits on them with ioctls, never asking the wineserver. Without it
 * every SetEvent and every wait is a round trip to the server thread (boot 1219n: DS3's main thread made
 * ~5100 event_op and ~3800 select calls a second, ~44 us each, ~39% of its time). Here the "kernel" is
 * this file: the device and each object are shim fds (fd.c object fds), so the server can create them
 * and hand them to ntdll over SCM_RIGHTS as it does on Linux, and close/dup work as usual.
 *
 * Semantics follow the driver:
 * - semaphore: signaled while count > 0; a wait takes one. Release past max: EOVERFLOW.
 * - mutex: signaled when unowned or owned by the waiter (count below UINT32_MAX); a wait takes it
 *   (count + 1). Unlock by a non-owner: EPERM. Kill marks it abandoned: the next wait that takes it
 *   gets EOWNERDEAD (with index set), as does MUTEX_READ.
 * - event: manual or auto-reset; a wait on an auto-reset one resets it. Pulse = set, wake, reset.
 * - WAIT_ANY: the first signaled object in array order; WAIT_ALL: all at once, no duplicates. The
 *   optional alert event counts as index count, after the objects. Waits are woken in arrival order.
 * - timeouts: absolute ns, monotonic or (NTSYNC_WAIT_REALTIME) realtime; ~0 is forever. ETIMEDOUT.
 * One lock guards every object and wait list (the driver has per-object locks; the critical sections
 * here are a few loads and stores). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"

enum { NT_DEV, NT_SEM, NT_MUTEX, NT_EVENT };

struct nwait;
struct nent { struct nwait *w; uint32_t index; struct nent *prev, *next; };
struct nlist { struct nent *head, *tail; };

struct nobj {
    int refs; /* atomic: one per open description, one per wait using the object */
    int type;
    union {
        struct { uint32_t count, max; } sem;
        struct { uint32_t owner, count; int dead; } mutex;
        struct { int manual, signaled; } event;
    } u;
    struct nlist any, all; /* waits on this object: WAIT_ANY ones (and alerts), WAIT_ALL ones */
};

struct nwait {
    hzb_cond c;
    uint32_t owner, count, index;
    int all, done, ownerdead, intr;
    uint32_t tid;                  /* the waiting thread (hzb_thread_id, low 32 bits) */
    struct nwait *prev_w, *next_w; /* in `blocked`, while asleep */
    struct nobj *objs[HZ_NTSYNC_MAX_WAIT_COUNT + 1]; /* [count]: the alert event, or NULL */
    struct nent ent[HZ_NTSYNC_MAX_WAIT_COUNT + 1];
};

static hzb_mutex G;
static struct nwait *blocked; /* G held: every wait asleep in do_wait (hz_ntsync_interrupt) */
/* G held: interrupts sent to threads that were not asleep; that thread's next wait gets EINTR */
#define PENDING_MAX 256
static uint32_t pending[PENDING_MAX];
static unsigned npending;
static uint64_t (*mono_ns)(void) = hzb_now_ns, (*real_ns)(void) = hzb_now_ns;

void hz_ntsync_set_clocks(uint64_t (*monotonic_ns)(void), uint64_t (*realtime_ns)(void))
{
    if (monotonic_ns) mono_ns = monotonic_ns;
    if (realtime_ns) real_ns = realtime_ns;
}

static void obj_ref(void *p) { __atomic_add_fetch(&((struct nobj *)p)->refs, 1, __ATOMIC_RELAXED); }

/* also the type tag of ntsync fds for hz_fd_obj_get */
static void obj_release(void *p)
{
    struct nobj *o = p;
    if (!__atomic_sub_fetch(&o->refs, 1, __ATOMIC_ACQ_REL)) free(o); /* no wait holds it: no list entry */
}

static struct nobj *get_obj(int fd) { return hz_fd_obj_get(fd, obj_release, obj_ref); }

static int new_obj(int type, const struct nobj *init)
{
    struct nobj *o = calloc(1, sizeof(*o));
    if (!o) { errno = ENOMEM; return -1; }
    if (init) *o = *init;
    o->refs = 1;
    o->type = type;
    int fd = hz_fd_obj_new(o, obj_release, 1); /* the driver's fds are O_CLOEXEC */
    if (fd < 0) free(o);
    return fd;
}

static void list_add(struct nlist *l, struct nent *e)
{
    e->next = NULL;
    e->prev = l->tail;
    if (l->tail) l->tail->next = e; else l->head = e;
    l->tail = e;
}

static void list_del(struct nlist *l, struct nent *e)
{
    if (e->prev) e->prev->next = e->next; else l->head = e->next;
    if (e->next) e->next->prev = e->prev; else l->tail = e->prev;
}

/* G held */
static int signaled(const struct nobj *o, uint32_t owner)
{
    switch (o->type) {
    case NT_SEM: return o->u.sem.count != 0;
    case NT_MUTEX: return (!o->u.mutex.owner || o->u.mutex.owner == owner) && o->u.mutex.count != UINT32_MAX;
    case NT_EVENT: return o->u.event.signaled;
    }
    return 0;
}

/* G held, o signaled for owner: take it. Returns 1 if that was an abandoned mutex. */
static int grab(struct nobj *o, uint32_t owner)
{
    int dead = 0;
    switch (o->type) {
    case NT_SEM: o->u.sem.count--; break;
    case NT_MUTEX:
        dead = o->u.mutex.dead;
        o->u.mutex.dead = 0;
        o->u.mutex.count++;
        o->u.mutex.owner = owner;
        break;
    case NT_EVENT: if (!o->u.event.manual) o->u.event.signaled = 0; break;
    }
    return dead;
}

/* G held */
static void finish(struct nwait *w, uint32_t index, int dead)
{
    w->done = 1;
    w->index = index;
    w->ownerdead |= dead;
    hzb_cond_broadcast(&w->c);
}

/* G held, w a WAIT_ALL not done: take every object if every one is signaled for w's owner */
static void try_all(struct nwait *w)
{
    uint32_t i;
    int dead = 0;
    for (i = 0; i < w->count; i++)
        if (!signaled(w->objs[i], w->owner)) return;
    for (i = 0; i < w->count; i++) dead |= grab(w->objs[i], w->owner);
    finish(w, 0, dead);
}

/* G held: o changed; satisfy the waits it can, oldest first (WAIT_ALL ones first, as the driver) */
static void wake(struct nobj *o)
{
    for (struct nent *e = o->all.head; e; e = e->next)
        if (!e->w->done) try_all(e->w);
    for (struct nent *e = o->any.head; e; e = e->next) {
        struct nwait *w = e->w;
        if (w->done || !signaled(o, w->owner)) continue;
        finish(w, e->index, grab(o, w->owner));
    }
}

static int fail(int err) { errno = err; return -1; }

static int do_wait(struct hz_ntsync_wait_args *a, int all)
{
    struct nwait w;
    uint32_t i, n = 0, j;
    int err = 0;

    if (a->count > HZ_NTSYNC_MAX_WAIT_COUNT || (a->flags & ~HZ_NTSYNC_WAIT_REALTIME) || a->pad || !a->owner)
        return fail(EINVAL);
    memset(&w, 0, offsetof(struct nwait, objs));
    w.owner = a->owner;
    w.count = a->count;
    w.all = all;
    w.objs[a->count] = NULL;
    const int *fds = (const int *)(uintptr_t)a->objs;
    for (; n < a->count; n++) {
        struct nobj *o = get_obj(fds[n]);
        if (!o) { err = EINVAL; break; }
        w.objs[n] = o;
        if (o->type == NT_DEV) { n++; err = EINVAL; break; }
    }
    if (!err && all)
        for (i = 0; i < a->count && !err; i++)
            for (j = i + 1; j < a->count; j++)
                if (w.objs[i] == w.objs[j]) { err = EINVAL; break; }
    if (!err && a->alert) {
        struct nobj *o = get_obj((int)a->alert);
        if (!o) err = EINVAL;
        else {
            w.objs[a->count] = o;
            if (o->type != NT_EVENT) err = EINVAL;
        }
    }

    if (!err) {
        struct nobj *alert = w.objs[a->count];
        hzb_mutex_lock(&G);
        if (all) try_all(&w);
        else
            for (i = 0; i < w.count; i++)
                if (signaled(w.objs[i], w.owner)) { finish(&w, i, grab(w.objs[i], w.owner)); break; }
        if (!w.done && alert && signaled(alert, w.owner)) finish(&w, w.count, grab(alert, w.owner));
        if (!w.done) {
            for (i = 0; i < w.count; i++) {
                w.ent[i] = (struct nent){ &w, i, NULL, NULL };
                list_add(all ? &w.objs[i]->all : &w.objs[i]->any, &w.ent[i]);
            }
            if (alert) {
                w.ent[w.count] = (struct nent){ &w, w.count, NULL, NULL };
                list_add(&alert->any, &w.ent[w.count]);
            }
            w.tid = (uint32_t)hzb_thread_id();
            w.prev_w = NULL;
            w.next_w = blocked;
            if (blocked) blocked->prev_w = &w;
            blocked = &w;
            for (i = 0; i < npending; i++) /* interrupted while it was running */
                if (pending[i] == w.tid) { pending[i] = pending[--npending]; w.intr = 1; break; }
            while (!w.done && !w.intr) {
                int64_t rel = -1;
                if (a->timeout != ~(uint64_t)0) {
                    uint64_t now = (a->flags & HZ_NTSYNC_WAIT_REALTIME) ? real_ns() : mono_ns();
                    if (now >= a->timeout) break;
                    rel = (int64_t)(a->timeout - now);
                }
                hzb_cond_wait(&w.c, &G, rel);
            }
            if (w.prev_w) w.prev_w->next_w = w.next_w; else blocked = w.next_w;
            if (w.next_w) w.next_w->prev_w = w.prev_w;
            for (i = 0; i < w.count; i++) list_del(all ? &w.objs[i]->all : &w.objs[i]->any, &w.ent[i]);
            if (alert) list_del(&alert->any, &w.ent[w.count]);
        }
        hzb_mutex_unlock(&G);
        if (!w.done) err = w.intr ? EINTR : ETIMEDOUT;
    }

    for (i = 0; i < n; i++) obj_release(w.objs[i]);
    if (w.objs[a->count]) obj_release(w.objs[a->count]);
    if (err) return fail(err);
    a->index = w.index;
    return w.ownerdead ? fail(EOWNERDEAD) : 0;
}

static int create(int op, void *arg)
{
    struct nobj init;
    memset(&init, 0, sizeof(init));
    switch (op) {
    case HZ_NTSYNC_CREATE_SEM: {
        const struct hz_ntsync_sem_args *a = arg;
        if (a->count > a->max) return fail(EINVAL);
        init.u.sem.count = a->count;
        init.u.sem.max = a->max;
        return new_obj(NT_SEM, &init);
    }
    case HZ_NTSYNC_CREATE_MUTEX: {
        const struct hz_ntsync_mutex_args *a = arg;
        if (!a->owner != !a->count) return fail(EINVAL);
        init.u.mutex.owner = a->owner;
        init.u.mutex.count = a->count;
        return new_obj(NT_MUTEX, &init);
    }
    case HZ_NTSYNC_CREATE_EVENT: {
        const struct hz_ntsync_event_args *a = arg;
        init.u.event.manual = a->manual != 0;
        init.u.event.signaled = a->signaled != 0;
        return new_obj(NT_EVENT, &init);
    }
    }
    return fail(ENOTTY);
}

/* G held; o is no device */
static int obj_op(struct nobj *o, int op, void *arg)
{
    switch (op) {
    case HZ_NTSYNC_SEM_RELEASE: {
        uint32_t *n = arg, prev = o->u.sem.count;
        if (o->type != NT_SEM) return EINVAL;
        if (prev + *n < prev || prev + *n > o->u.sem.max) return EOVERFLOW;
        o->u.sem.count = prev + *n;
        wake(o);
        *n = prev;
        return 0;
    }
    case HZ_NTSYNC_MUTEX_UNLOCK: {
        struct hz_ntsync_mutex_args *a = arg;
        if (o->type != NT_MUTEX || !a->owner) return EINVAL;
        if (o->u.mutex.owner != a->owner) return EPERM;
        uint32_t prev = o->u.mutex.count;
        if (!--o->u.mutex.count) o->u.mutex.owner = 0;
        wake(o);
        a->count = prev;
        return 0;
    }
    case HZ_NTSYNC_MUTEX_KILL: {
        uint32_t owner = *(const uint32_t *)arg;
        if (o->type != NT_MUTEX || !owner) return EINVAL;
        if (o->u.mutex.owner != owner) return EPERM;
        o->u.mutex.owner = 0;
        o->u.mutex.count = 0;
        o->u.mutex.dead = 1;
        wake(o);
        return 0;
    }
    case HZ_NTSYNC_EVENT_SET:
    case HZ_NTSYNC_EVENT_RESET:
    case HZ_NTSYNC_EVENT_PULSE: {
        if (o->type != NT_EVENT) return EINVAL;
        uint32_t prev = (uint32_t)o->u.event.signaled;
        o->u.event.signaled = op != HZ_NTSYNC_EVENT_RESET;
        if (op != HZ_NTSYNC_EVENT_RESET) wake(o);
        if (op == HZ_NTSYNC_EVENT_PULSE) o->u.event.signaled = 0;
        *(uint32_t *)arg = prev;
        return 0;
    }
    case HZ_NTSYNC_SEM_READ: {
        struct hz_ntsync_sem_args *a = arg;
        if (o->type != NT_SEM) return EINVAL;
        a->count = o->u.sem.count;
        a->max = o->u.sem.max;
        return 0;
    }
    case HZ_NTSYNC_MUTEX_READ: {
        struct hz_ntsync_mutex_args *a = arg;
        if (o->type != NT_MUTEX) return EINVAL;
        a->owner = o->u.mutex.owner;
        a->count = o->u.mutex.count;
        return o->u.mutex.dead ? EOWNERDEAD : 0;
    }
    case HZ_NTSYNC_EVENT_READ: {
        struct hz_ntsync_event_args *a = arg;
        if (o->type != NT_EVENT) return EINVAL;
        a->manual = (uint32_t)o->u.event.manual;
        a->signaled = (uint32_t)o->u.event.signaled;
        return 0;
    }
    }
    return ENOTTY;
}

int hz_ntsync_open(void) { return new_obj(NT_DEV, NULL); }

/* On Linux a signal interrupts a thread asleep in the driver's wait (EINTR): Wine's server sends
 * SIGUSR1 to make a thread fetch the system APCs queued to it (async I/O completions, e.g. every
 * Winsock select/recv that had to wait). Horizon has no signals between threads, so the server
 * calls this instead: the thread's wait (or, if it is running, its next one) returns EINTR. */
int hz_ntsync_interrupt(uint64_t thread)
{
    uint32_t tid = (uint32_t)thread;
    int found = 0;
    hzb_mutex_lock(&G);
    for (struct nwait *w = blocked; w; w = w->next_w)
        if (w->tid == tid && !w->done) { w->intr = 1; hzb_cond_broadcast(&w->c); found = 1; }
    if (!found) {
        unsigned i = 0;
        while (i < npending && pending[i] != tid) i++;
        if (i == npending && npending < PENDING_MAX) pending[npending++] = tid;
    }
    hzb_mutex_unlock(&G);
    return 0;
}

int hz_is_ntsync_fd(int fd)
{
    struct nobj *o = get_obj(fd);
    if (!o) return 0;
    obj_release(o);
    return 1;
}

int hz_ntsync_ioctl(int fd, int op, void *arg)
{
    struct nobj *o = get_obj(fd);
    int r;
    if (!o) return fail(ENOTTY);
    if (o->type == NT_DEV) {
        if (op == HZ_NTSYNC_WAIT_ANY || op == HZ_NTSYNC_WAIT_ALL) r = do_wait(arg, op == HZ_NTSYNC_WAIT_ALL);
        else r = create(op, arg);
    } else if (op == HZ_NTSYNC_WAIT_ANY || op == HZ_NTSYNC_WAIT_ALL || op == HZ_NTSYNC_CREATE_SEM ||
               op == HZ_NTSYNC_CREATE_MUTEX || op == HZ_NTSYNC_CREATE_EVENT) {
        r = fail(ENOTTY);
    } else {
        hzb_mutex_lock(&G);
        int err = obj_op(o, op, arg);
        hzb_mutex_unlock(&G);
        r = err ? fail(err) : 0;
    }
    obj_release(o);
    return r;
}
