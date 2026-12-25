/* Signals as an in-process dispatcher, all on the calling thread: hz_raise, hz_pthread_kill to self,
 * and hz_deliver_fault for software-raised faults (FEX's explicit guest checks). No hardware fault
 * ever reaches the process on Horizon (it dies), so nothing here is entered from an exception. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

static hzb_mutex lock;
static struct hz_sigaction actions[HZ_NSIG];
static _Thread_local hz_sigset_t mask, pending;

#define BIT(s) ((hz_sigset_t)1 << ((s) - 1))
#define UNBLOCKABLE (BIT(HZ_SIGKILL) | BIT(HZ_SIGSTOP))

int hz_sigaction(int sig, const struct hz_sigaction *act, struct hz_sigaction *old)
{
    if (sig < 1 || sig >= HZ_NSIG || (act && (BIT(sig) & UNBLOCKABLE))) { errno = EINVAL; return -1; }
    hzb_mutex_lock(&lock);
    if (old) *old = actions[sig];
    if (act) actions[sig] = *act;
    hzb_mutex_unlock(&lock);
    return 0;
}

/* Call the handler; returns -1 if there is none (default or ignore). */
static int dispatch(int sig, hz_siginfo_t *info, hz_ucontext_t *uc)
{
    hzb_mutex_lock(&lock);
    struct hz_sigaction a = actions[sig];
    if (a.sa_flags & HZ_SA_RESETHAND) actions[sig].sa_handler = HZ_SIG_DFL;
    hzb_mutex_unlock(&lock);
    if (a.sa_handler == HZ_SIG_DFL || a.sa_handler == HZ_SIG_IGN) return a.sa_handler == HZ_SIG_IGN ? 0 : -1;
    hz_sigset_t saved = mask;
    if (uc) uc->uc_sigmask = saved;
    mask |= (a.sa_mask | (a.sa_flags & HZ_SA_NODEFER ? 0 : BIT(sig))) & ~UNBLOCKABLE;
    if (a.sa_flags & HZ_SA_SIGINFO) a.sa_sigaction(sig, info, uc);
    else a.sa_handler(sig);
    mask = uc ? uc->uc_sigmask : saved; /* a handler may edit uc_sigmask, as with sigreturn */
    return 0;
}

int hz_deliver_fault(int sig, hz_siginfo_t *info, hz_ucontext_t *uc)
{
    if (sig < 1 || sig >= HZ_NSIG || (mask & BIT(sig))) return -1; /* blocked fault: fatal, like Linux */
    hzb_mutex_lock(&lock);
    int ignored = actions[sig].sa_handler == HZ_SIG_IGN;
    hzb_mutex_unlock(&lock);
    return ignored ? -1 : dispatch(sig, info, uc); /* an ignored fault would just refault */
}

/* Asynchronous delivery to the current thread: default action of everything but these is to die. */
static void deliver(int sig)
{
    hz_siginfo_t info;
    hz_ucontext_t uc;
    memset(&info, 0, sizeof(info));
    memset(&uc, 0, sizeof(uc));
    info.si_signo = sig;
    info.si_code = HZ_SI_TKILL;
    /* shortcut: uc carries no register state for raise/pthread_kill (Wine needs it for faults,
     * which the caller of hz_deliver_fault fills, and for SIGUSR1 suspend, replaced by
     * hz_thread_suspend / hz_thread_get_context). */
    if (dispatch(sig, &info, &uc) && sig != HZ_SIGCHLD) abort();
}

static void flush_pending(void)
{
    hz_sigset_t ready;
    while ((ready = pending & ~mask)) {
        int sig = 1;
        while (!(ready & BIT(sig))) sig++;
        pending &= ~BIT(sig);
        deliver(sig);
    }
}

int hz_sigprocmask(int how, const hz_sigset_t *set, hz_sigset_t *old)
{
    if (old) *old = mask;
    if (!set) return 0;
    if (how == HZ_SIG_BLOCK) mask |= *set;
    else if (how == HZ_SIG_UNBLOCK) mask &= ~*set;
    else if (how == HZ_SIG_SETMASK) mask = *set;
    else { errno = EINVAL; return -1; }
    mask &= ~UNBLOCKABLE;
    flush_pending();
    return 0;
}

int hz_raise(int sig)
{
    if (sig < 1 || sig >= HZ_NSIG) { errno = EINVAL; return -1; }
    pending |= BIT(sig);
    flush_pending();
    return 0;
}

uint64_t hz_thread_self(void) { return hzb_thread_id(); }

int hz_pthread_kill(uint64_t thread, int sig)
{
    if (sig < 0 || sig >= HZ_NSIG) return EINVAL;
    if (thread == hzb_thread_id()) return sig ? (hz_raise(sig), 0) : 0;
    /* Another thread: Horizon cannot make it run a handler (no way to set its registers, and no
     * fault/interrupt delivery). Wine's SIGUSR1 suspend uses hz_thread_suspend (thread.c) instead. */
    return ENOSYS;
}
