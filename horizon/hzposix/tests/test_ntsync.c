#include "test.h"

static int dev;

static uint64_t now_ns(void)
{
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
}

static int mk_event(int manual, int signaled)
{
    struct hz_ntsync_event_args a = { (uint32_t)manual, (uint32_t)signaled };
    int fd = hz_ntsync_ioctl(dev, HZ_NTSYNC_CREATE_EVENT, &a);
    assert(fd >= 0);
    return fd;
}

static int mk_sem(uint32_t count, uint32_t max)
{
    struct hz_ntsync_sem_args a = { count, max };
    return hz_ntsync_ioctl(dev, HZ_NTSYNC_CREATE_SEM, &a);
}

static int mk_mutex(uint32_t owner, uint32_t count)
{
    struct hz_ntsync_mutex_args a = { owner, count };
    return hz_ntsync_ioctl(dev, HZ_NTSYNC_CREATE_MUTEX, &a);
}

/* timeout_ms < 0: forever, 0: poll */
static int wait_objs(int all, const int *fds, uint32_t n, int alert, uint32_t owner, int timeout_ms, uint32_t *index)
{
    struct hz_ntsync_wait_args a;
    memset(&a, 0, sizeof(a));
    a.timeout = timeout_ms < 0 ? ~(uint64_t)0 : now_ns() + (uint64_t)timeout_ms * 1000000u;
    a.objs = (uint64_t)(uintptr_t)fds;
    a.count = n;
    a.owner = owner;
    a.alert = (uint32_t)alert;
    a.index = ~0u;
    int r = hz_ntsync_ioctl(dev, all ? HZ_NTSYNC_WAIT_ALL : HZ_NTSYNC_WAIT_ANY, &a);
    if (index) *index = a.index;
    return r;
}

static uint32_t ev_read(int fd)
{
    struct hz_ntsync_event_args a = { 9, 9 };
    assert(hz_ntsync_ioctl(fd, HZ_NTSYNC_EVENT_READ, &a) == 0);
    return a.signaled;
}

struct waiter { int fd; int all; const int *fds; uint32_t n; uint32_t owner; int r; uint32_t index; int err; };
static void *waiter_main(void *p)
{
    struct waiter *w = p;
    w->r = wait_objs(w->all, w->fds ? w->fds : &w->fd, w->fds ? w->n : 1, 0, w->owner, 5000, &w->index);
    w->err = errno;
    return NULL;
}

/* like a game's jobs: wake every worker, then spin until all are idle */
enum { WORKERS = 5 };
static int pool_sem;
static volatile LONG pool_idle, pool_quit;
static void *pool_main(void *p)
{
    uint32_t idx, owner = (uint32_t)(uintptr_t)p;
    for (;;) {
        InterlockedIncrement(&pool_idle);
        assert(wait_objs(0, &pool_sem, 1, 0, owner, -1, &idx) == 0);
        if (pool_quit) return NULL;
    }
}

/* all the ways out of a wait at once */
static int st_sem, st_ev;
static volatile LONG st_taken, st_stop;
static void *stress_main(void *p)
{
    uint32_t idx, prev, owner = (uint32_t)(uintptr_t)p;
    int twice[3] = { st_sem, st_ev, st_sem }, both[2] = { st_sem, st_ev };
    for (unsigned i = owner; !st_stop; i++) {
        int all = i % 4 == 0;
        int r = all ? wait_objs(1, both, 2, 0, owner, (int)(i % 3), &idx) : wait_objs(0, twice, 3, 0, owner, (int)(i % 3), &idx);
        if (r) assert(errno == ETIMEDOUT || errno == EINTR);
        else if (all || idx != 1) InterlockedIncrement(&st_taken);
        if (!r && all) assert(hz_ntsync_ioctl(st_ev, HZ_NTSYNC_EVENT_SET, &prev) == 0);
    }
    return NULL;
}

static void run(int parallel)
{
    uint32_t idx, prev;
    printf("parallel wake %s\n", parallel ? "on" : "off");
    hz_ntsync_set_parallel_wake(parallel);
    pool_idle = pool_quit = st_stop = st_taken = 0;
    hz_ntsync_set_clocks(now_ns, now_ns);
    dev = hz_ntsync_open();
    assert(dev >= 0 && hz_is_ntsync_fd(dev));

    /* auto-reset is consumed by a wait, manual isn't */
    {
        int a = mk_event(0, 0), m = mk_event(1, 1);
        assert(wait_objs(0, &a, 1, 0, 1, 0, &idx) == -1 && errno == ETIMEDOUT);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_SET, &prev) == 0 && prev == 0);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_SET, &prev) == 0 && prev == 1);
        assert(wait_objs(0, &a, 1, 0, 1, 0, &idx) == 0 && idx == 0);
        assert(ev_read(a) == 0);
        assert(wait_objs(0, &m, 1, 0, 1, 0, &idx) == 0 && ev_read(m) == 1);
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_EVENT_RESET, &prev) == 0 && prev == 1 && ev_read(m) == 0);
        /* a pulse with nobody waiting leaves it reset */
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_EVENT_PULSE, &prev) == 0 && prev == 0 && ev_read(m) == 0);
        /* wrong type */
        struct hz_ntsync_sem_args s;
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_SEM_READ, &s) == -1 && errno == EINVAL);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_CREATE_EVENT, &s) == -1 && errno == ENOTTY);
        hz_close(a);
        hz_close(m);
        PASS("events: set, reset, pulse, auto-reset consumed by a wait");
    }

    {
        int a = mk_event(0, 0);
        struct waiter w = { a, 0, NULL, 1, 7, 99, 99 };
        HANDLE t = test_start(waiter_main, &w);
        Sleep(50);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        test_join(t);
        assert(w.r == 0 && w.index == 0 && ev_read(a) == 0);
        w.r = 99;
        t = test_start(waiter_main, &w);
        Sleep(50);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_PULSE, &prev) == 0 && prev == 0);
        test_join(t);
        assert(w.r == 0 && ev_read(a) == 0);
        hz_close(a);
        PASS("wait woken by set and by pulse from another thread");
    }

    /* manual pulse wakes everyone, auto set wakes one */
    {
        int m = mk_event(1, 0), a = mk_event(0, 0);
        struct waiter w1 = { m, 0, NULL, 1, 1, 99, 99 }, w2 = { m, 0, NULL, 1, 2, 99, 99 };
        HANDLE t1 = test_start(waiter_main, &w1), t2 = test_start(waiter_main, &w2);
        Sleep(50);
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_EVENT_PULSE, &prev) == 0);
        test_join(t1);
        test_join(t2);
        assert(w1.r == 0 && w2.r == 0 && ev_read(m) == 0);
        struct waiter v1 = { a, 0, NULL, 1, 1, 99, 99 }, v2 = { a, 0, NULL, 1, 2, 99, 99 };
        t1 = test_start(waiter_main, &v1);
        t2 = test_start(waiter_main, &v2);
        Sleep(50);
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        Sleep(100);
        assert((v1.r == 0) + (v2.r == 0) == 1); /* one woken, the other still waits */
        assert(hz_ntsync_ioctl(a, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        test_join(t1);
        test_join(t2);
        assert(v1.r == 0 && v2.r == 0);
        hz_close(m);
        hz_close(a);
        PASS("manual pulse wakes all, auto set wakes one");
    }

    {
        assert(mk_sem(3, 2) == -1 && errno == EINVAL);
        int s = mk_sem(1, 2);
        uint32_t n = 2;
        assert(hz_ntsync_ioctl(s, HZ_NTSYNC_SEM_RELEASE, &n) == -1 && errno == EOVERFLOW);
        n = 1;
        assert(hz_ntsync_ioctl(s, HZ_NTSYNC_SEM_RELEASE, &n) == 0 && n == 1);
        assert(wait_objs(0, &s, 1, 0, 1, 0, &idx) == 0);
        assert(wait_objs(0, &s, 1, 0, 1, 0, &idx) == 0);
        assert(wait_objs(0, &s, 1, 0, 1, 0, &idx) == -1 && errno == ETIMEDOUT);
        struct hz_ntsync_sem_args r;
        assert(hz_ntsync_ioctl(s, HZ_NTSYNC_SEM_READ, &r) == 0 && r.count == 0 && r.max == 2);
        hz_close(s);
        PASS("semaphores: take, release, max");
    }

    /* a killed owner gives EOWNERDEAD only once */
    {
        assert(mk_mutex(5, 0) == -1 && errno == EINVAL);
        int m = mk_mutex(0, 0);
        struct hz_ntsync_mutex_args a;
        assert(wait_objs(0, &m, 1, 0, 5, 0, &idx) == 0);
        assert(wait_objs(0, &m, 1, 0, 5, 0, &idx) == 0);                       /* recursive */
        assert(wait_objs(0, &m, 1, 0, 6, 0, &idx) == -1 && errno == ETIMEDOUT); /* other owner */
        a.owner = 6;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_UNLOCK, &a) == -1 && errno == EPERM);
        a.owner = 5;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_UNLOCK, &a) == 0 && a.count == 2);
        a.owner = 0; a.count = 0;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_READ, &a) == 0 && a.owner == 5 && a.count == 1);
        uint32_t tid = 6;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_KILL, &tid) == -1 && errno == EPERM);
        tid = 5;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_KILL, &tid) == 0);
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_READ, &a) == -1 && errno == EOWNERDEAD && a.owner == 0);
        idx = 99;
        assert(wait_objs(0, &m, 1, 0, 6, 0, &idx) == -1 && errno == EOWNERDEAD && idx == 0);
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_READ, &a) == 0 && a.owner == 6 && a.count == 1);
        struct waiter w = { m, 0, NULL, 1, 7, 99, 99 };
        HANDLE t = test_start(waiter_main, &w);
        Sleep(50);
        assert(w.r == 99);
        a.owner = 6;
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_UNLOCK, &a) == 0 && a.count == 1);
        test_join(t);
        assert(w.r == 0);
        assert(hz_ntsync_ioctl(m, HZ_NTSYNC_MUTEX_READ, &a) == 0 && a.owner == 7);
        hz_close(m);
        PASS("mutexes: recursion, EPERM, kill and EOWNERDEAD, wake on unlock");
    }

    /* WAIT_ALL refuses duplicates */
    {
        int e1 = mk_event(1, 0), e2 = mk_event(1, 1), s = mk_sem(0, 5);
        int fds[3] = { e1, e2, s };
        assert(wait_objs(0, fds, 3, 0, 1, 0, &idx) == 0 && idx == 1);
        assert(wait_objs(1, fds, 3, 0, 1, 0, &idx) == -1 && errno == ETIMEDOUT);
        int dup[2] = { e1, e1 };
        assert(wait_objs(1, dup, 2, 0, 1, 0, &idx) == -1 && errno == EINVAL);
        struct waiter w = { 0, 1, fds, 3, 1, 99, 99 };
        HANDLE t = test_start(waiter_main, &w);
        Sleep(50);
        assert(hz_ntsync_ioctl(e1, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        Sleep(50);
        assert(w.r == 99); /* the semaphore is still 0 */
        uint32_t n = 1;
        assert(hz_ntsync_ioctl(s, HZ_NTSYNC_SEM_RELEASE, &n) == 0);
        test_join(t);
        assert(w.r == 0);
        struct hz_ntsync_sem_args r;
        assert(hz_ntsync_ioctl(s, HZ_NTSYNC_SEM_READ, &r) == 0 && r.count == 0); /* taken with the rest */
        hz_close(e1); hz_close(e2); hz_close(s);
        PASS("WAIT_ANY order, WAIT_ALL takes everything at once");
    }

    /* the alert comes after the objects, index = count */
    {
        int e = mk_event(0, 0), al = mk_event(0, 1);
        assert(wait_objs(0, &e, 1, al, 1, 0, &idx) == 0 && idx == 1 && ev_read(al) == 0);
        assert(hz_ntsync_ioctl(e, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        assert(hz_ntsync_ioctl(al, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        assert(wait_objs(0, &e, 1, al, 1, 0, &idx) == 0 && idx == 0); /* objects first */
        assert(wait_objs(1, &e, 1, al, 1, 0, &idx) == 0 && idx == 1); /* e is reset now */
        hz_close(e); hz_close(al);
        PASS("alert event as index count");
    }

    /* objects survive the creator's close */
    {
        int e = mk_event(1, 1), d = hz_dup(e);
        assert(d >= 0 && hz_is_ntsync_fd(d));
        hz_close(e);
        assert(ev_read(d) == 1);
        assert(wait_objs(0, &e, 1, 0, 1, 0, &idx) == -1 && errno == EINVAL);
        hz_close(d);
        int p[2];
        assert(hz_pipe(p) == 0 && !hz_is_ntsync_fd(p[0]));
        assert(hz_ntsync_ioctl(p[0], HZ_NTSYNC_EVENT_SET, &prev) == -1 && errno == ENOTTY);
        hz_close(p[0]); hz_close(p[1]);
        PASS("dup, close, non-ntsync fds");
    }

    {
        int e = mk_event(0, 0);
        uint64_t t0 = now_ns();
        assert(wait_objs(0, &e, 1, 0, 1, 100, &idx) == -1 && errno == ETIMEDOUT);
        uint64_t dt = now_ns() - t0;
        assert(dt >= 90000000u && dt < 1000000000u);
        hz_close(e);
        PASS("timeout");
    }

    /* way past 1024 fds, the lowest free one must be reused */
    {
        enum { N = 20000 };
        static int fds[N];
        for (int i = 0; i < N; i++) fds[i] = mk_event(0, 0);
        assert(fds[N - 1] - fds[0] == N - 1);
        hz_close(fds[100]);
        hz_close(fds[50]);
        int a = mk_event(0, 0), b = mk_event(0, 0), c = mk_event(0, 0);
        assert(a == fds[50] && b == fds[100] && c == fds[N - 1] + 1);
        fds[50] = a;
        fds[100] = b;
        hz_close(c);
        for (int i = 0; i < N; i++) hz_close(fds[i]);
        assert(mk_event(0, 0) == fds[0]); /* everything above dev is free again */
        hz_close(fds[0]);
        PASS("20000 objects, lowest free fd reused");
    }

    /* a thread that isn't waiting gets EINTR once, from its next wait */
    {
        int e = mk_event(0, 0);
        struct waiter w = { e, 0, NULL, 1, 3, 99, 99, 0 };
        HANDLE t = test_start(waiter_main, &w);
        Sleep(50);
        assert(hz_ntsync_interrupt((uint64_t)GetThreadId(t)) == 0);
        test_join(t);
        assert(w.r == -1 && w.err == EINTR);
        assert(hz_ntsync_interrupt(hz_thread_self()) == 0); /* this thread, not waiting */
        uint64_t t0 = now_ns();
        assert(wait_objs(0, &e, 1, 0, 1, 2000, &idx) == -1 && errno == EINTR);
        assert(now_ns() - t0 < 1000000000u);
        assert(wait_objs(0, &e, 1, 0, 1, 50, &idx) == -1 && errno == ETIMEDOUT); /* consumed */
        assert(hz_ntsync_ioctl(e, HZ_NTSYNC_EVENT_SET, &prev) == 0);
        assert(wait_objs(0, &e, 1, 0, 1, 0, &idx) == 0 && ev_read(e) == 0);
        hz_close(e);
        PASS("interrupt: a blocked wait gets EINTR, a running thread's next wait too");
    }

    {
        enum { ROUNDS = 20000 };
        HANDLE t[WORKERS];
        pool_sem = mk_sem(0, WORKERS);
        for (int i = 0; i < WORKERS; i++) t[i] = test_start(pool_main, (void *)(uintptr_t)(i + 1));
        uint64_t t0 = 0;
        for (int i = 0; i <= ROUNDS; i++) {
            while (pool_idle != WORKERS) YieldProcessor();
            if (!i) t0 = now_ns();
            if (i == ROUNDS) break;
            pool_idle = 0;
            uint32_t n = WORKERS;
            /* the last round's tokens may still be there */
            while (hz_ntsync_ioctl(pool_sem, HZ_NTSYNC_SEM_RELEASE, &n)) { assert(errno == EOVERFLOW); n = WORKERS; }
        }
        double us = (double)(now_ns() - t0) / 1000 / ROUNDS;
        pool_quit = 1;
        uint32_t n = WORKERS;
        assert(hz_ntsync_ioctl(pool_sem, HZ_NTSYNC_SEM_RELEASE, &n) == 0);
        for (int i = 0; i < WORKERS; i++) test_join(t[i]);
        hz_close(pool_sem);
        printf("job pool: %.1f us per round\n", us);
        PASS("job pool: no wake lost");
    }

    {
        enum { THREADS = 8 };
        HANDLE t[THREADS];
        LONG given = 0;
        st_sem = mk_sem(0, 1000000);
        st_ev = mk_event(0, 0);
        for (int i = 0; i < THREADS; i++) t[i] = test_start(stress_main, (void *)(uintptr_t)(i + 1));
        for (uint64_t end = now_ns() + 3000000000u, i = 0; now_ns() < end; i++) {
            uint32_t n = 1 + (uint32_t)(i % 3);
            given += (LONG)n;
            assert(hz_ntsync_ioctl(st_sem, HZ_NTSYNC_SEM_RELEASE, &n) == 0);
            if (i % 5 == 0) assert(hz_ntsync_ioctl(st_ev, i % 2 ? HZ_NTSYNC_EVENT_PULSE : HZ_NTSYNC_EVENT_SET, &prev) == 0);
            if (i % 7 == 0) assert(hz_ntsync_interrupt((uint64_t)GetThreadId(t[i % THREADS])) == 0);
            while (given - st_taken > 64) YieldProcessor();
        }
        st_stop = 1;
        for (int i = 0; i < THREADS; i++) test_join(t[i]);
        struct hz_ntsync_sem_args s;
        assert(hz_ntsync_ioctl(st_sem, HZ_NTSYNC_SEM_READ, &s) == 0);
        assert((LONG)s.count + st_taken == given && given > 1000);
        hz_close(st_sem); hz_close(st_ev);
        printf("stress: %ld tokens\n", given);
        PASS("stress: no token lost or taken twice");
    }

    hz_close(dev);
}

int main(void)
{
    run(0);
    run(1);
    printf("ntsync: all passed\n");
    return 0;
}
