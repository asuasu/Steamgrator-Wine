/* Horizon can't set another thread's registers, so the target applies them itself at a safe point.
 * Same-priority threads on one core aren't time-sliced: anything that spins needs
 * a lower priority than main (higher number, e.g. 0x3B). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

struct thr {
    struct thr *next;
    uint64_t tid;
    uintptr_t handle;
    int suspend;              /* nested */
    uint32_t pending;         /* the owner reads it without the lock */
    hz_thread_context req;
};

static hzb_mutex lock;
static struct thr *threads;   /* TODO: linear list, fine for a few hundred threads */
static _Thread_local struct thr *self;

static struct thr *find(uint64_t tid)
{
    for (struct thr *t = threads; t; t = t->next)
        if (t->tid == tid) return t;
    return NULL;
}

static void copy_groups(hz_thread_context *dst, const hz_thread_context *src, unsigned which)
{
    if (which & HZ_CTX_INTEGER) memcpy(dst->regs, src->regs, 29 * sizeof(uint64_t));
    if (which & HZ_CTX_CONTROL) {
        dst->regs[29] = src->regs[29];
        dst->regs[30] = src->regs[30];
        dst->sp = src->sp;
        dst->pc = src->pc;
        dst->pstate = src->pstate;
    }
    if (which & HZ_CTX_FLOAT) {
        memcpy(dst->vregs, src->vregs, sizeof(dst->vregs));
        dst->fpcr = src->fpcr;
        dst->fpsr = src->fpsr;
    }
}

int hz_thread_attach(void)
{
    if (self) return 0;
    struct thr *t = calloc(1, sizeof(*t));
    if (!t) { errno = ENOMEM; return -1; }
    t->tid = hzb_thread_id();
    if (!(t->handle = hzb_thread_handle())) { free(t); errno = EIO; return -1; }
    hzb_mutex_lock(&lock);
    t->next = threads;
    threads = t;
    hzb_mutex_unlock(&lock);
    self = t;
    return 0;
}

void hz_thread_detach(void)
{
    struct thr *t = self;
    if (!t) return;
    hzb_mutex_lock(&lock);
    for (struct thr **pp = &threads; *pp; pp = &(*pp)->next)
        if (*pp == t) { *pp = t->next; break; }
    hzb_mutex_unlock(&lock);
    hzb_thread_handle_close(t->handle);
    free(t);
    self = NULL;
}

int hz_thread_suspend(uint64_t tid)
{
    if (tid == hzb_thread_id()) { errno = EINVAL; return -1; } /* Horizon can't pause itself */
    int err = 0, prev = -1;
    hzb_mutex_lock(&lock);
    struct thr *t = find(tid);
    if (!t) err = ESRCH;
    else if (t->suspend == 0 && hzb_thread_pause(t->handle)) err = EIO;
    else prev = t->suspend++;
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : prev;
}

int hz_thread_resume(uint64_t tid)
{
    int err = 0, prev = -1;
    hzb_mutex_lock(&lock);
    struct thr *t = find(tid);
    if (!t) err = ESRCH;
    else if ((prev = t->suspend) == 1 && hzb_thread_unpause(t->handle)) err = EIO;
    else if (prev > 0) t->suspend--;
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : prev;
}

int hz_thread_get_context(uint64_t tid, hz_thread_context *ctx)
{
    int err = 0;
    hzb_mutex_lock(&lock);
    struct thr *t = find(tid);
    if (!t) err = tid == hzb_thread_id() ? EINVAL : ESRCH;
    else if (!t->suspend) err = EBUSY;
    else if (hzb_thread_get_context(t->handle, ctx)) err = EIO;
    else if (t->pending) copy_groups(ctx, &t->req, t->pending);
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

int hz_thread_set_context(uint64_t tid, const hz_thread_context *ctx, unsigned which)
{
    int err = 0;
    if (which & ~HZ_CTX_ALL) { errno = EINVAL; return -1; }
    hzb_mutex_lock(&lock);
    struct thr *t = find(tid);
    if (!t) err = ESRCH;
    else {
        copy_groups(&t->req, ctx, which);
        __atomic_store_n(&t->pending, t->pending | which, __ATOMIC_RELEASE);
    }
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

const volatile uint32_t *hz_thread_pending_flag(void) { return self ? &self->pending : NULL; }

unsigned hz_thread_take_context(hz_thread_context *ctx)
{
    struct thr *t = self;
    if (!t || !__atomic_load_n(&t->pending, __ATOMIC_ACQUIRE)) return 0;
    hzb_mutex_lock(&lock);
    unsigned which = t->pending;
    copy_groups(ctx, &t->req, which);
    __atomic_store_n(&t->pending, 0, __ATOMIC_RELEASE);
    hzb_mutex_unlock(&lock);
    return which;
}

/* Horizon can't kill threads, so pause them while the memory goes away. Returns how many.
 * hz_thread_end_others must end them later: hbloader dies on a thread that is already paused. */
/* for the profiler, which isn't an attached thread */
void hz_thread_sample_all(void (*cb)(uint64_t tid, const uintptr_t regs[4], void *arg), void *arg)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next) {
        uintptr_t regs[4];
        if (t != self && !hzb_thread_sample(t->handle, regs)) cb(t->tid, regs, arg);
    }
    hzb_mutex_unlock(&lock);
}

/* in system ticks */
void hz_thread_ticks_all(void (*cb)(uint64_t tid, uint64_t ticks, void *arg), void *arg)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next) {
        uint64_t ticks;
        if (!hzb_thread_ticks(t->handle, &ticks)) cb(t->tid, ticks, arg);
    }
    hzb_mutex_unlock(&lock);
}

/* for the watchdog, which isn't an attached thread */
void hz_thread_dump_all(void)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next)
        if (t != self) hzb_thread_dump(t->handle, t->tid);
    hzb_mutex_unlock(&lock);
}

static uintptr_t paused_handles[64];
static uint64_t paused_tids[64];
static int npaused;

int hz_thread_pause_others(void)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next) {
        if (t == self || npaused >= 64 || hzb_thread_pause(t->handle)) continue;
        paused_handles[npaused] = t->handle;
        paused_tids[npaused++] = t->tid;
    }
    hzb_mutex_unlock(&lock);
    return npaused;
}

/* Only threads asleep in the kernel can be ended. No lock, this runs at the very end.
 * Arm all of them before any runs: they share condvars and take the mutex in turn. */
int hz_thread_end_others(void)
{
    static uintptr_t keys[64];
    static char armed[64];
    int n = 0;
    for (int i = 0; i < npaused; i++) {
        armed[i] = !hzb_thread_end_arm(paused_handles[i], paused_tids[i], &keys[i]);
        if (!armed[i]) hz_logf("hzposix: exit: thread %llu left paused", (unsigned long long)paused_tids[i]);
    }
    for (int i = 0; i < npaused; i++)
        if (armed[i]) hzb_thread_end_release(paused_handles[i], keys[i]);
    /* one budget for all, the screen is frozen meanwhile */
    uint64_t deadline = hzb_now_ns() + 3000000000ull;
    for (int i = 0; i < npaused; i++) {
        if (!armed[i]) continue;
        uint64_t now = hzb_now_ns();
        int64_t left = now < deadline ? (int64_t)(deadline - now) : 0;
        if (!hzb_thread_end_wait(paused_handles[i], paused_tids[i], left)) n++;
    }
    return n;
}
