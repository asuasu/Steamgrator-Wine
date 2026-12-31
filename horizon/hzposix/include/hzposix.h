/* The part of POSIX that Wine needs, over libounce. Values follow Linux, errors are -1 and errno. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#undef __reserved /* MSVC sal.h annotation (host tests), include windows.h before this header */
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef intptr_t hz_ssize_t;

#define HZ_PAGE_SIZE 4096u
#define HZ_PROT_NONE  0
#define HZ_PROT_READ  1
#define HZ_PROT_WRITE 2
#define HZ_PROT_EXEC  4
#define HZ_MAP_SHARED          0x01
#define HZ_MAP_PRIVATE         0x02
#define HZ_MAP_FIXED           0x10
#define HZ_MAP_ANONYMOUS       0x20
#define HZ_MAP_FIXED_NOREPLACE 0x100000
#define HZ_MAP_FAILED ((void *)-1)

/* One arena made at init, plus fixed regions. munmap never gives arena memory back, and touching PROT_NONE
 * ends the process. */
#ifndef HZ_ARENA_LOW_BASE
#define HZ_ARENA_LOW_BASE 0x200000000ull /* 8 GiB, 0 = heap arena */
#endif
#define HZ_GUEST_VA_LIMIT (1ull << 36)   /* FEX's tables assume guest VAs below 64 GiB */
#define HZ_FIXED_MAX 256                 /* one per native DLL, big games load 65+. kaiHEN's RO allows 4096 maps */
void *hz_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
int hz_munmap(void *addr, size_t len);
int hz_mprotect(void *addr, size_t len, int prot);
/* Call before the first mmap. 0 means the default size. */
int hz_mmap_init(size_t size);
/* base 0 = heap arena only. */
int hz_mmap_init_at(uintptr_t base, size_t size);
/* No heap fallback, so the caller can try another base or size. */
int hz_mmap_init_fixed(uintptr_t base, size_t size);
/* Only at exit with every other thread paused. */
int hz_mmap_shutdown(void);
/* Set up on first use. For tests and Wine's virtual.c. */
void hz_mmap_arena(void **base, size_t *size);
/* accessible = the used pages that are not PROT_NONE. */
void hz_mmap_arena_usage(size_t *used, size_t *accessible);
/* 1 if the arena is at the requested base, 0 if it is a heap block. */
int hz_mmap_arena_fixed(void);
/* Lazy region: pages only use memory while accessible, so a commit can fail with ENOMEM. Returns 0, or -1 if
 * there is none. */
int hz_mmap_lazy(void **base, size_t *size);
/* What the lazy region can still commit. */
size_t hz_mmap_lazy_free(void);
/* For the GPU driver's big blocks. NULL if it can't, align is a power of two. */
void *hz_lazy_alloc(size_t size, size_t align);
void hz_lazy_release(void *p);            /* p from hz_lazy_alloc */
size_t hz_lazy_block_size(const void *p); /* page-rounded, 0 if p is not from hz_lazy_alloc */
int hz_lazy_owns(const void *p);          /* p inside the tail */
size_t hz_lazy_dev_used(void);
void hz_lazy_dev_query(void); /* logs GPU/JIT blocks that are not plain RW */
void hz_lend_scan(void);                     /* one scanner pass now, for tests */
size_t hz_lent_bytes(void);
/* Gives lent memory back while there is room, returns the bytes. The scanner thread calls it. */
size_t hz_lend_repay(void);
/* Call before a system call touches a game buffer. 0, or -1 when there is no memory left. */
int hz_lend_reclaim(const void *addr, size_t len);
/* Most memory lent at once, 0 = no limit. */
void hz_lend_set_limit(size_t bytes);
unsigned int hz_lend_count(void);
/* Off only stops new loans. */
void hz_lend_set_enabled(int on);
int hz_lend_enabled(void);
/* Where the lender takes pages. The HZ_LEND_POS env wins. */
#define HZ_LEND_POS_START 0
#define HZ_LEND_POS_MIDDLE 1
#define HZ_LEND_POS_END 2
void hz_lend_set_position(int pos);
int hz_lend_position(void);                 /* HZ_LEND_POS first */
const char *hz_lend_position_name(int pos);
/* For the out-of-memory log. */
void hz_mmap_lazy_stats(size_t *mapped, size_t *pool_total, size_t *pool_used, size_t *heap);

/* New zeroed region at exactly this address, which must be free. Prefer few large ones. */
void *hz_map_fixed(void *addr, size_t size, int prot);
/* addr and size must match the whole region */
int hz_unmap_fixed(void *addr, size_t size);

/* The only way to get native code: remaps a whole fixed region, contents kept. Ranges are page aligned and in
 * order. */
struct hz_exec_range { size_t offset, size; };

/* 1 if fd is a memfd. Every shared mapping of it is at this address. */
int hz_memfd_backing(int fd, void **base, int64_t *size);
int hz_seal_image(void *addr, size_t size, const struct hz_exec_range *exec, size_t n);

/* One line per call, no newline. NULL is silent. */
void hz_set_log(void (*fn)(const char *line));

/* Our fds start here, so they don't clash with newlib's or libounce's. poll and select take both. */
#define HZ_FD_BASE 0x4000
/* every ntsync object takes two, and 1024 ran out */
#define HZ_FD_MAX  65536
#define HZ_PIPE_BUF 4096

#define HZ_O_NONBLOCK 04000
#define HZ_O_CLOEXEC  02000000
#define HZ_AF_UNIX 1
#define HZ_SOCK_STREAM   1
#define HZ_SOCK_NONBLOCK HZ_O_NONBLOCK
#define HZ_SOCK_CLOEXEC  HZ_O_CLOEXEC
#define HZ_SOL_SOCKET 1
#define HZ_SCM_RIGHTS 1
#define HZ_MSG_CTRUNC   0x08
#define HZ_MSG_DONTWAIT 0x40
#define HZ_MSG_NOSIGNAL 0x4000
#define HZ_SCM_MAX_FDS 16 /* fds per sendmsg */

struct hz_iovec { void *iov_base; size_t iov_len; };
struct hz_msghdr { /* Linux layout */
    void *msg_name; uint32_t msg_namelen;
    struct hz_iovec *msg_iov; size_t msg_iovlen;
    void *msg_control; size_t msg_controllen;
    int msg_flags;
};
struct hz_cmsghdr { size_t cmsg_len; int cmsg_level; int cmsg_type; };
#define HZ_CMSG_ALIGN(n) (((n) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define HZ_CMSG_LEN(n)   (HZ_CMSG_ALIGN(sizeof(struct hz_cmsghdr)) + (n))
#define HZ_CMSG_SPACE(n) (HZ_CMSG_ALIGN(sizeof(struct hz_cmsghdr)) + HZ_CMSG_ALIGN(n))
#define HZ_CMSG_DATA(c)  ((unsigned char *)(c) + HZ_CMSG_ALIGN(sizeof(struct hz_cmsghdr)))
#define HZ_CMSG_FIRSTHDR(m) ((m)->msg_controllen >= sizeof(struct hz_cmsghdr) ? (struct hz_cmsghdr *)(m)->msg_control : (struct hz_cmsghdr *)0)
#define HZ_CMSG_NXTHDR(m, c) hz_cmsg_nxthdr(m, c)
struct hz_cmsghdr *hz_cmsg_nxthdr(struct hz_msghdr *m, struct hz_cmsghdr *c);

int hz_pipe(int fds[2]);
int hz_pipe2(int fds[2], int flags);
int hz_socketpair(int domain, int type, int protocol, int sv[2]);
hz_ssize_t hz_read(int fd, void *buf, size_t n);
hz_ssize_t hz_write(int fd, const void *buf, size_t n);
hz_ssize_t hz_sendmsg(int fd, const struct hz_msghdr *msg, int flags);
hz_ssize_t hz_recvmsg(int fd, struct hz_msghdr *msg, int flags);
int hz_close(int fd);
/* Lets SCM_RIGHTS carry other fds. Called with the fd lock held, so no hz_* fd calls in them. */
void hz_set_external_fd_ops(int (*dup_fn)(int fd), int (*close_fn)(int fd));

/* In-memory file for the server's shared sections. The size can only be set once. */
#define HZ_MFD_CLOEXEC 0x0001U
int hz_memfd_create(const char *name, unsigned int flags);
int hz_ftruncate(int fd, int64_t length);
hz_ssize_t hz_pread(int fd, void *buf, size_t n, int64_t off);
hz_ssize_t hz_pwrite(int fd, const void *buf, size_t n, int64_t off);

#define HZ_O_RDONLY 0
#define HZ_O_WRONLY 1
#define HZ_O_RDWR   2
#define HZ_F_DUPFD  0
#define HZ_F_GETFD  1
#define HZ_F_SETFD  2
#define HZ_F_GETFL  3
#define HZ_F_SETFL  4
#define HZ_F_DUPFD_CLOEXEC 1030
#define HZ_FD_CLOEXEC 1
/* only O_NONBLOCK can change */
int hz_fcntl(int fd, int cmd, int arg);
/* our fds only */
int hz_dup(int fd);
int hz_dup2(int fd, int fd2);
int hz_dup3(int fd, int fd2, int flags);
#define HZ_SHUT_RD   0
#define HZ_SHUT_WR   1
#define HZ_SHUT_RDWR 2
/* Shim socketpairs (a pipe gives ENOTSOCK) and C-library sockets. */
int hz_shutdown(int fd, int how);

#define HZ_POLLIN   0x001
#define HZ_POLLPRI  0x002
#define HZ_POLLOUT  0x004
#define HZ_POLLERR  0x008
#define HZ_POLLHUP  0x010
#define HZ_POLLNVAL 0x020
struct hz_pollfd { int fd; short events; short revents; };
/* with both kinds of fd, sockets are polled at least this often */
#define HZ_POLL_SLICE_MAX_MS 4
int hz_poll(struct hz_pollfd *fds, size_t nfds, int timeout_ms);

#define HZ_FD_SETSIZE (HZ_FD_BASE + HZ_FD_MAX)
typedef struct { uint64_t bits[HZ_FD_SETSIZE / 64]; } hz_fd_set;
#define HZ_FD_ZERO(s)     do { for (size_t i_ = 0; i_ < HZ_FD_SETSIZE / 64; i_++) (s)->bits[i_] = 0; } while (0)
#define HZ_FD_SET(fd, s)   ((s)->bits[(fd) / 64] |= (uint64_t)1 << ((fd) % 64))
#define HZ_FD_CLR(fd, s)   ((s)->bits[(fd) / 64] &= ~((uint64_t)1 << ((fd) % 64)))
#define HZ_FD_ISSET(fd, s) (((s)->bits[(fd) / 64] >> ((fd) % 64)) & 1)
struct hz_timeval { int64_t tv_sec; int64_t tv_usec; };
int hz_select(int nfds, hz_fd_set *r, hz_fd_set *w, hz_fd_set *e, struct hz_timeval *tv);

#define HZ_SIGHUP 1
#define HZ_SIGINT 2
#define HZ_SIGQUIT 3
#define HZ_SIGILL 4
#define HZ_SIGTRAP 5
#define HZ_SIGABRT 6
#define HZ_SIGBUS 7
#define HZ_SIGFPE 8
#define HZ_SIGKILL 9
#define HZ_SIGUSR1 10
#define HZ_SIGSEGV 11
#define HZ_SIGUSR2 12
#define HZ_SIGPIPE 13
#define HZ_SIGALRM 14
#define HZ_SIGTERM 15
#define HZ_SIGCHLD 17
#define HZ_SIGSTOP 19
#define HZ_NSIG 65

#define HZ_SI_USER 0
#define HZ_SI_TKILL (-6)
#define HZ_SEGV_MAPERR 1
#define HZ_SEGV_ACCERR 2
#define HZ_BUS_ADRALN 1
#define HZ_ILL_ILLOPC 1
#define HZ_TRAP_BRKPT 1

#define HZ_SA_SIGINFO   0x00000004
#define HZ_SA_ONSTACK   0x08000000
#define HZ_SA_RESTART   0x10000000
#define HZ_SA_NODEFER   0x40000000
#define HZ_SA_RESETHAND 0x80000000u

#define HZ_SIG_BLOCK 0
#define HZ_SIG_UNBLOCK 1
#define HZ_SIG_SETMASK 2
#define HZ_SIG_DFL ((void (*)(int))0)
#define HZ_SIG_IGN ((void (*)(int))1)

typedef uint64_t hz_sigset_t; /* the kernel's 64-bit mask */
static inline int hz_sigemptyset(hz_sigset_t *s) { *s = 0; return 0; }
static inline int hz_sigfillset(hz_sigset_t *s) { *s = ~(hz_sigset_t)0; return 0; }
static inline int hz_sigaddset(hz_sigset_t *s, int n) { *s |= (hz_sigset_t)1 << (n - 1); return 0; }
static inline int hz_sigdelset(hz_sigset_t *s, int n) { *s &= ~((hz_sigset_t)1 << (n - 1)); return 0; }
static inline int hz_sigismember(const hz_sigset_t *s, int n) { return (int)((*s >> (n - 1)) & 1); }

typedef struct { /* Linux layout, 128 bytes */
    int si_signo, si_errno, si_code, __pad0;
    union {
        void *si_addr;                            /* SIGSEGV/SIGBUS/SIGILL/SIGTRAP */
        struct { int si_pid; unsigned si_uid; };  /* SI_USER / SI_TKILL */
        int __pad[28];
    };
} hz_siginfo_t;

typedef struct { void *ss_sp; int ss_flags; size_t ss_size; } hz_stack_t;

/* aarch64 Linux sigcontext, Wine's signal_arm64.c reads it. */
typedef struct {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp, pc, pstate;
    _Alignas(16) uint8_t __reserved[4096]; /* chain of hz_aarch64_ctx records, ends with magic 0 */
} hz_mcontext_t;

typedef struct hz_ucontext {
    unsigned long long uc_flags;
    struct hz_ucontext *uc_link;
    hz_stack_t uc_stack;
    hz_sigset_t uc_sigmask;
    uint8_t __pad[128 - sizeof(hz_sigset_t)]; /* glibc's 1024-bit sigset_t */
    hz_mcontext_t uc_mcontext;
} hz_ucontext_t;

struct hz_aarch64_ctx { uint32_t magic, size; };
#define HZ_FPSIMD_MAGIC 0x46508001
#define HZ_ESR_MAGIC    0x45535201
struct hz_fpsimd_context {
    struct hz_aarch64_ctx head;
    uint32_t fpsr, fpcr;
    _Alignas(16) uint64_t vregs[64]; /* 32 x 128-bit, little endian halves */
};
struct hz_esr_context { struct hz_aarch64_ctx head; uint64_t esr; };

struct hz_sigaction {
    union {
        void (*sa_handler)(int);
        void (*sa_sigaction)(int, hz_siginfo_t *, void *);
    };
    hz_sigset_t sa_mask;
    unsigned sa_flags;
};

int hz_sigaction(int sig, const struct hz_sigaction *act, struct hz_sigaction *old);
int hz_sigprocmask(int how, const hz_sigset_t *set, hz_sigset_t *old); /* per thread */
int hz_raise(int sig);
uint64_t hz_thread_self(void);
/* calling thread only, use hz_thread_suspend for others */
int hz_pthread_kill(uint64_t thread, int sig);
/* Runs the handler for a fault raised by FEX's checks. Real ones end the process. 0 if a handler ran. */
int hz_deliver_fault(int sig, hz_siginfo_t *info, hz_ucontext_t *uc);

/* Horizon can't write another thread's registers, so the target takes them with hz_thread_take_context. */
typedef struct {
    uint64_t regs[31];          /* x0..x28, fp (x29), lr (x30) */
    uint64_t sp, pc;
    uint32_t pstate, fpcr, fpsr, __pad;
    uint64_t tpidr;
    _Alignas(16) uint64_t vregs[64]; /* v0..v31, little endian halves */
} hz_thread_context;
#define HZ_CTX_INTEGER 1u /* x0..x28 */
#define HZ_CTX_CONTROL 2u /* fp, lr, sp, pc, pstate */
#define HZ_CTX_FLOAT   4u /* v0..v31, fpcr, fpsr */
#define HZ_CTX_ALL     7u

/* Several Windows programs can share this process. Each thread has a number, 0 is the first program and the
 * shared parts. New threads start in 0. */
#define HZ_PROCESS_MAX 4
int hz_process(void);
void hz_process_set(int process);
void hz_close_process(int process); /* every hzposix fd its threads opened */

int hz_thread_attach(void);  /* can be called twice. 0 or -1 */
void hz_thread_detach(void); /* before the thread exits */
/* Process exit only, before hz_mmap_shutdown: Horizon can't kill another thread. Returns how many were paused. */
int hz_thread_pause_others(void);
/* Logs pc, lr and callers of each attached thread. */
void hz_thread_dump_all(void);
void hz_thread_sample_all(void (*cb)(uint64_t tid, const uintptr_t regs[4], void *arg), void *arg); /* pc, lr, fp, x18 */
void hz_thread_ticks_all(void (*cb)(uint64_t tid, uint64_t ticks, void *arg), void *arg); /* CPU time so far, in system ticks */
/* Process exit only, right before the NRO returns: hbloader can't park a paused thread. Returns how many ended. */
int hz_thread_end_others(void);
/* returns the previous suspend count, or -1 */
int hz_thread_suspend(uint64_t tid);
int hz_thread_resume(uint64_t tid);
/* EBUSY if it is running */
int hz_thread_get_context(uint64_t tid, hz_thread_context *ctx);
/* Requests merge until the target takes them. */
int hz_thread_set_context(uint64_t tid, const hz_thread_context *ctx, unsigned which);
/* non-zero while a request waits, NULL if not attached */
const volatile uint32_t *hz_thread_pending_flag(void);
/* returns what was copied to ctx, 0 if nothing */
unsigned hz_thread_take_context(hz_thread_context *ctx);

#define HZ_RTLD_LAZY   1
#define HZ_RTLD_NOW    2
#define HZ_RTLD_GLOBAL 0x100
#define HZ_RTLD_LOCAL  0
#define HZ_RTLD_DEFAULT ((void *)0)
typedef struct { const char *name; void *addr; } hz_dl_sym;
/* ends with {NULL, NULL}, matched by basename */
int hz_dl_register(const char *name, const hz_dl_sym *table);
void *hz_dlopen(const char *path, int flags);
void *hz_dlsym(void *handle, const char *sym);
int hz_dlclose(void *handle);
const char *hz_dlerror(void);

/* Linux's /dev/ntsync in this process, to save a trip to the server. */
enum {
    HZ_NTSYNC_CREATE_SEM, HZ_NTSYNC_WAIT_ANY, HZ_NTSYNC_WAIT_ALL, HZ_NTSYNC_CREATE_MUTEX, HZ_NTSYNC_CREATE_EVENT,
    HZ_NTSYNC_SEM_RELEASE, HZ_NTSYNC_MUTEX_UNLOCK, HZ_NTSYNC_MUTEX_KILL, HZ_NTSYNC_EVENT_SET,
    HZ_NTSYNC_EVENT_RESET, HZ_NTSYNC_EVENT_PULSE, HZ_NTSYNC_SEM_READ, HZ_NTSYNC_MUTEX_READ, HZ_NTSYNC_EVENT_READ,
};
struct hz_ntsync_sem_args { uint32_t count, max; };
struct hz_ntsync_mutex_args { uint32_t owner, count; };
struct hz_ntsync_event_args { uint32_t manual, signaled; };
#define HZ_NTSYNC_WAIT_REALTIME 0x1
#define HZ_NTSYNC_MAX_WAIT_COUNT 64
struct hz_ntsync_wait_args { uint64_t timeout, objs; uint32_t count, index, flags, owner, alert, pad; };
int hz_ntsync_open(void);
void hz_ntsync_set_parallel_wake(int on); /* before the first wait */
int hz_ntsync_ioctl(int fd, int op, void *arg);
int hz_is_ntsync_fd(int fd);
void hz_ntsync_set_clocks(uint64_t (*monotonic_ns)(void), uint64_t (*realtime_ns)(void));
/* Stands in for SIGUSR1: the thread's current or next wait returns EINTR. */
int hz_ntsync_interrupt(uint64_t thread);

#ifdef __cplusplus
}
#endif
