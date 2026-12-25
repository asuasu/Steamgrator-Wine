#include "test.h"
#include <stddef.h>

_Static_assert(sizeof(hz_siginfo_t) == 128, "siginfo size");
_Static_assert(offsetof(hz_siginfo_t, si_addr) == 16, "si_addr");
_Static_assert(offsetof(hz_ucontext_t, uc_sigmask) == 40, "uc_sigmask");
_Static_assert(offsetof(hz_ucontext_t, uc_mcontext) == 176, "uc_mcontext"); /* Linux arm64: 0xb0 */
_Static_assert(offsetof(hz_mcontext_t, regs) == 8 && offsetof(hz_mcontext_t, sp) == 256 &&
               offsetof(hz_mcontext_t, pc) == 264 && offsetof(hz_mcontext_t, pstate) == 272 &&
               offsetof(hz_mcontext_t, __reserved) == 288, "mcontext");
_Static_assert(sizeof(struct hz_fpsimd_context) == 528, "fpsimd_context");

static int calls, last_sig;
static hz_siginfo_t *last_info;
static hz_ucontext_t *last_uc;
static hz_sigset_t mask_in_handler;

static void on_fault(int sig, hz_siginfo_t *info, void *ctx)
{
    hz_ucontext_t *uc = ctx;
    calls++;
    last_sig = sig;
    last_info = info;
    last_uc = uc;
    hz_sigprocmask(HZ_SIG_BLOCK, NULL, &mask_in_handler);
    uc->uc_mcontext.pc += 4; /* skip the faulting instruction, as Wine does after handling */
    uc->uc_mcontext.regs[0] = 0x1234;
}

static int usr_calls;
static void on_usr(int sig) { assert(sig == HZ_SIGUSR1); usr_calls++; }

int main(void)
{
    struct hz_sigaction sa = { 0 };
    sa.sa_sigaction = on_fault;
    sa.sa_flags = HZ_SA_SIGINFO;
    hz_sigaddset(&sa.sa_mask, HZ_SIGUSR2);
    assert(hz_sigaction(HZ_SIGSEGV, &sa, NULL) == 0);

    /* a software-raised fault, as FEX's explicit guest check delivers it (no hardware faults) */
    hz_siginfo_t si = { 0 };
    si.si_signo = HZ_SIGSEGV;
    si.si_code = HZ_SEGV_ACCERR;
    si.si_addr = (void *)0xdead000;
    static hz_ucontext_t uc;
    uc.uc_mcontext.pc = 0x400000;
    uc.uc_mcontext.fault_address = 0xdead000;
    struct hz_fpsimd_context *fp = (struct hz_fpsimd_context *)uc.uc_mcontext.__reserved;
    fp->head.magic = HZ_FPSIMD_MAGIC;
    fp->head.size = sizeof(*fp);
    assert(hz_deliver_fault(HZ_SIGSEGV, &si, &uc) == 0);
    assert(calls == 1 && last_sig == HZ_SIGSEGV && last_info == &si && last_uc == &uc);
    assert(last_info->si_addr == (void *)0xdead000 && last_info->si_code == HZ_SEGV_ACCERR);
    assert(uc.uc_mcontext.pc == 0x400004 && uc.uc_mcontext.regs[0] == 0x1234); /* edits reach the resumer */
    assert(hz_sigismember(&mask_in_handler, HZ_SIGSEGV) && hz_sigismember(&mask_in_handler, HZ_SIGUSR2));
    hz_sigset_t now;
    hz_sigprocmask(HZ_SIG_BLOCK, NULL, &now);
    assert(now == 0); /* restored after the handler */
    PASS("fault dispatch with ucontext");

    /* no handler, or blocked: fatal (-1), the caller then aborts */
    assert(hz_deliver_fault(HZ_SIGBUS, &si, &uc) == -1);
    hz_sigset_t s = 0;
    hz_sigaddset(&s, HZ_SIGSEGV);
    hz_sigprocmask(HZ_SIG_BLOCK, &s, NULL);
    assert(hz_deliver_fault(HZ_SIGSEGV, &si, &uc) == -1 && calls == 1);
    hz_sigprocmask(HZ_SIG_UNBLOCK, &s, NULL);
    PASS("unhandled / blocked fault is fatal");

    /* raise: immediate, or pending until unblocked */
    struct hz_sigaction su = { 0 }, old;
    su.sa_handler = on_usr;
    assert(hz_sigaction(HZ_SIGUSR1, &su, NULL) == 0);
    assert(hz_sigaction(HZ_SIGUSR1, NULL, &old) == 0 && old.sa_handler == on_usr);
    assert(hz_raise(HZ_SIGUSR1) == 0 && usr_calls == 1);
    s = 0;
    hz_sigaddset(&s, HZ_SIGUSR1);
    hz_sigprocmask(HZ_SIG_BLOCK, &s, NULL);
    assert(hz_raise(HZ_SIGUSR1) == 0 && usr_calls == 1);
    hz_sigprocmask(HZ_SIG_UNBLOCK, &s, NULL);
    assert(usr_calls == 2);
    assert(hz_pthread_kill(hz_thread_self(), HZ_SIGUSR1) == 0 && usr_calls == 3);
    assert(hz_pthread_kill(hz_thread_self() + 1, HZ_SIGUSR1) == ENOSYS); /* other threads: hz_thread_suspend */
    errno = 0;
    assert(hz_sigaction(HZ_SIGKILL, &su, NULL) == -1 && errno == EINVAL);
    PASS("raise / sigprocmask / pthread_kill");

    puts("test_signal: all passed");
    return 0;
}
