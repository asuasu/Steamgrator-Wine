/* Suspend/resume another thread and read its registers; set them cooperatively.
 *
 * Proven on hardware (spike threadsuspend): svcSetThreadActivity(Paused) + svcGetThreadContext3 +
 * svcSetThreadActivity(Runnable) ~1.4 us per cycle on a thread of this process. There is no setter
 * (svcSetThreadContext3 / svcSetDebugThreadContext are not in the NPDM), so a set_context request is
 * stored here and the target applies it itself at a safe point (FEX: block boundary), through
 * hz_thread_take_context.
 *
 * Priorities on Horizon: equal priorities on one core are not time-sliced. A thread that spins at
 * the main thread's priority (0x2C) on main's core hangs main; worker/test threads that may spin
 * must have a LOWER priority (higher number, e.g. 0x3B). */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

struct thr {
    struct thr *next;
    uint64_t tid;
    uintptr_t handle;
    int suspend;              /* nested suspend count */
    uint32_t pending;         /* groups waiting in req; the owner reads it without the lock */
    hz_thread_context req;
};

static hzb_mutex lock;
static struct thr *threads;   /* shortcut: linear list; a few hundred threads at most */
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
    if (tid == hzb_thread_id()) { errno = EINVAL; return -1; } /* Horizon refuses to pause itself */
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

/* Process exit: pause every other attached thread while the process takes its memory back
 * (Horizon cannot kill another thread), logging where each one stands. Returns how many were paused.
 * hz_thread_end_others then ends them before the NRO returns: hbloader parks the threads an NRO
 * leaves behind by pausing them itself, and the kernel refuses to pause a thread that is already
 * paused (hbloader then ends the whole process); resuming them instead lets them run into the
 * released Wine images (boot 30). */
/* Diagnostics (a sampling profiler, not an attached thread): pc and lr of every attached thread. */
void hz_thread_sample_all(void (*cb)(uint64_t tid, const uintptr_t regs[4], void *arg), void *arg)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next) {
        uintptr_t regs[4];
        if (t != self && !hzb_thread_sample(t->handle, regs)) cb(t->tid, regs, arg);
    }
    hzb_mutex_unlock(&lock);
}

/* Diagnostics: the CPU time every attached thread got so far (system ticks). */
void hz_thread_ticks_all(void (*cb)(uint64_t tid, uint64_t ticks, void *arg), void *arg)
{
    hzb_mutex_lock(&lock);
    for (struct thr *t = threads; t; t = t->next) {
        uint64_t ticks;
        if (!hzb_thread_ticks(t->handle, &ticks)) cb(t->tid, ticks, arg);
    }
    hzb_mutex_unlock(&lock);
}

/* Diagnostics (a watchdog, not an attached thread): log where every attached thread stands. */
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

/* End the threads hz_thread_pause_others paused, where the backend can (a thread asleep in the
 * kernel); the others stay paused, and are logged. No lock: called at the very end of the exit.
 * Every endable thread is armed before any runs: waiters on one condvar wake together and take its
 * mutex in turn, so none may still be paused holding it. Returns how many ended. */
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
    /* one 3 s budget for all of them (boot 113: 3 s each, 7 threads, 21 s of a frozen screen) */
    uint64_t deadline = hzb_now_ns() + 3000000000ull;
    for (int i = 0; i < npaused; i++) {
        if (!armed[i]) continue;
        uint64_t now = hzb_now_ns();
        int64_t left = now < deadline ? (int64_t)(deadline - now) : 0;
        if (!hzb_thread_end_wait(paused_handles[i], paused_tids[i], left)) n++;
    }
    return n;
}
