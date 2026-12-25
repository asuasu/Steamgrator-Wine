#include "test.h"

static volatile uint64_t spin_tid;
static volatile LONG64 counter;
static volatile int stop, taken_which;
static volatile uint64_t taken_x0;

/* The target: spins and checks for a pending context at its "block boundary", as FEX would. */
static void *spinner(void *arg)
{
    (void)arg;
    assert(hz_thread_attach() == 0 && hz_thread_attach() == 0); /* idempotent */
    const volatile uint32_t *flag = hz_thread_pending_flag();
    assert(flag && *flag == 0);
    spin_tid = hz_thread_self();
    while (!stop) {
        counter++;
        if (*flag) { /* safe point */
            hz_thread_context ctx = { 0 };
            ctx.regs[0] = 1;
            ctx.pc = 0x1111;
            unsigned w = hz_thread_take_context(&ctx);
            assert(ctx.pc == 0x1111); /* CONTROL not requested: untouched */
            taken_x0 = ctx.regs[0];
            taken_which = (int)w;
        }
    }
    hz_thread_detach();
    return NULL;
}

int main(void)
{
    hz_thread_context ctx;
    assert(hz_thread_pending_flag() == NULL); /* main is not attached */
    hz_thread_context dummy = { 0 };
    assert(hz_thread_take_context(&dummy) == 0);

    HANDLE t = test_start(spinner, NULL);
    while (!spin_tid) Sleep(1);
    uint64_t tid = spin_tid;

    errno = 0;
    assert(hz_thread_get_context(tid, &ctx) == -1 && errno == EBUSY); /* running */
    errno = 0;
    assert(hz_thread_suspend(hz_thread_self()) == -1 && errno == EINVAL);
    errno = 0;
    assert(hz_thread_suspend(tid + 12345) == -1 && errno == ESRCH);
    PASS("errors");

    assert(hz_thread_suspend(tid) == 0);
    LONG64 c0 = counter;
    Sleep(20);
    assert(counter == c0);
    assert(hz_thread_suspend(tid) == 1);  /* nested */
    assert(hz_thread_resume(tid) == 2);   /* still suspended */
    Sleep(10);
    assert(counter == c0);
    assert(hz_thread_get_context(tid, &ctx) == 0 && ctx.pc != 0 && ctx.sp != 0);
    PASS("suspend / nested count / get context");

    hz_thread_context req;
    memset(&req, 0, sizeof(req));
    req.regs[0] = 0xfeed;
    req.pc = 0xbad; /* not in `which`: must not be applied */
    errno = 0;
    assert(hz_thread_set_context(tid, &req, 8) == -1 && errno == EINVAL);
    assert(hz_thread_set_context(tid, &req, HZ_CTX_INTEGER) == 0);
    assert(hz_thread_get_context(tid, &ctx) == 0 && ctx.regs[0] == 0xfeed && ctx.pc != 0xbad); /* pending merged */
    assert(hz_thread_resume(tid) == 1);
    while (!taken_which) Sleep(1);
    assert(taken_which == (int)HZ_CTX_INTEGER && taken_x0 == 0xfeed);
    LONG64 c1 = counter;
    Sleep(10);
    assert(counter != c1);
    assert(hz_thread_resume(tid) == 0); /* not suspended: 0, nothing happens */
    PASS("cooperative set context at a safe point");

    /* timing, as the console test reports it */
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    for (int i = 0; i < 200; i++) {
        assert(hz_thread_suspend(tid) == 0);
        assert(hz_thread_get_context(tid, &ctx) == 0);
        assert(hz_thread_resume(tid) == 1);
    }
    QueryPerformanceCounter(&t1);
    printf("  (host) suspend + get context + resume: %lld ns per cycle\n",
           (long long)((t1.QuadPart - t0.QuadPart) * 1000000000 / f.QuadPart / 200));
    PASS("cycles");

    stop = 1;
    test_join(t);
    errno = 0;
    assert(hz_thread_suspend(tid) == -1 && errno == ESRCH); /* detached */
    puts("test_thread: all passed");
    return 0;
}
