/* hzposix: minimal POSIX subset over libounce (Horizon), see horizon/README.md
 * Everything is hz_/HZ_-prefixed so it never clashes with newlib (or the host CRT in tests);
 * the Wine/FEX port maps the POSIX names onto these. Numeric values follow Linux/aarch64.
 * Errors: return -1 (or NULL / MAP_FAILED) and set the C library's errno. */
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef _WIN32
#undef __reserved /* host tests only: MSVC sal.h annotation; include windows.h before this header */
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef intptr_t hz_ssize_t;

/* ---- mmap ---------------------------------------------------------------- */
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

/* Mappings live in one arena set up at init, plus fixed-address regions (below). The memory is
 * backed from the start (heap pages), so "commit" only changes page permissions and munmap never
 * returns arena memory to the system (pages go back to the arena as PROT_NONE).
 * Arena placement: at HZ_ARENA_LOW_BASE as one fixed mapping (Horizon: kaiHEN's RO maps heap pages
 * there), so guest VAs stay below HZ_GUEST_VA_LIMIT for FEX; if that fails (no RO session, address
 * taken, RO refuses) the arena is a plain heap block (near 2^38 on Horizon). The choice is logged.
 * MAP_FIXED / MAP_FIXED_NOREPLACE outside every region creates a fixed region exactly there
 * (as hz_map_fixed). A range that is partly inside a region and partly outside is refused (ENOMEM).
 * Nothing here relies on catching a fault: touching a PROT_NONE page kills the process. */
#ifndef HZ_ARENA_LOW_BASE
#define HZ_ARENA_LOW_BASE 0x200000000ull /* 8 GiB; build with -DHZ_ARENA_LOW_BASE=0 for the heap arena */
#endif
#define HZ_GUEST_VA_LIMIT (1ull << 36)   /* FEX's tables assume guest VAs below 64 GiB */
#define HZ_FIXED_MAX 256                 /* fixed regions besides the arena: one per native DLL (an Unreal game loads 65+); kaiHEN's RO allows 4096 maps */
void *hz_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off);
int hz_munmap(void *addr, size_t len);
int hz_mprotect(void *addr, size_t len, int prot);
/* Set the arena up now with this many bytes (rounded down to pages) at HZ_ARENA_LOW_BASE, falling
 * back to the heap. 0 = backend default (Horizon: half of the free heap, the rest stays for malloc,
 * GPU memory, etc.; capped so the low arena ends by HZ_GUEST_VA_LIMIT; host: 4 GiB).
 * Call before the first mmap / hz_map_fixed; otherwise the first one sets up the default.
 * -1 with EBUSY if the arena exists already, ENOMEM if the memory cannot be had. */
int hz_mmap_init(size_t size);
/* As hz_mmap_init with another fixed base; base 0 = heap arena only. */
int hz_mmap_init_at(uintptr_t base, size_t size);
/* As hz_mmap_init_at, but only the fixed mapping: no heap fallback, so the caller can try another
 * base or size. -1 with errno (EEXIST, ENOMEM, EINVAL, ENOSYS, EBUSY) and no arena on failure. */
int hz_mmap_init_fixed(uintptr_t base, size_t size);
/* Process exit only, with every other thread paused (hz_thread_pause_others): unmap every fixed
 * region (RO maps, sealed images, the low arena) and make a heap arena RW again, so the loader
 * (hbloader) can reuse the heap. No lock taken. 0, or -1 if something could not be undone. */
int hz_mmap_shutdown(void);
/* The arena (set up on first use). For tests and Wine's virtual.c. */
void hz_mmap_arena(void **base, size_t *size);
/* The arena's pages in use (mapped by anyone) and, of those, the accessible ones (not PROT_NONE). */
void hz_mmap_arena_usage(size_t *used, size_t *accessible);
/* 1 if the arena is a fixed mapping at the requested base, 0 if it is a heap block. */
int hz_mmap_arena_fixed(void);
/* The lazy region: address space whose pages have memory only while they are accessible. mmap /
 * mprotect with a prot other than NONE commits a page (memory taken then, ENOMEM when there is none
 * left), munmap and MAP_FIXED PROT_NONE give it back; a PROT_NONE page costs nothing. Horizon: the
 * kernel's alias region with svcMapPhysicalMemory, fed by the top of the loader's heap given back to
 * the kernel (horizon/README.md, spike physmem); its VA is above HZ_GUEST_VA_LIMIT and moves every
 * launch. Set up with the arena, the default one or hz_mmap_init_fixed's (WoW64: the 64-bit side's memory).
 * The heap is cut to LAZY_HEAP_KEEP before malloc starts (backend_horizon.c, __libnx_initheap): the rest of the
 * pool is the lazy region's; HZ_ARENA_PERCENT / HZ_ARENA_MB then do nothing. HZ_LAZY_VA_GB: its
 * address space in GB (32 by default, 96 at most; read when it is set up). Host tests: HZ_LAZY=1, a reservation. 0 and the region, or -1 if there is none. */
int hz_mmap_lazy(void **base, size_t *size);
/* Memory the lazy region can still commit (Horizon: what the kernel's pool has left). */
size_t hz_mmap_lazy_free(void);
/* Blocks in the lazy region's tail (outside what hz_mmap_lazy reports), committed on the spot from the
 * same pool: the GPU driver's big aligned allocations (horizon/src). NULL when the region is missing,
 * the pool is short or no aligned range is free; align is a power of two. */
void *hz_lazy_alloc(size_t size, size_t align);
void hz_lazy_release(void *p);            /* p from hz_lazy_alloc */
size_t hz_lazy_block_size(const void *p); /* p from hz_lazy_alloc, page-rounded; 0 if not one */
int hz_lazy_owns(const void *p);          /* p inside the tail */
size_t hz_lazy_dev_used(void);
void hz_lazy_dev_query(void); /* log the kernel's perm/attribute of GPU/JIT blocks where not plain RW */
/* Loans of never-written memory made so far (mman.c lend). */
void hz_lend_scan(void);                     /* one pass of the lending scanner now (tests) */
size_t hz_lent_bytes(void);                  /* memory lent away right now */
/* Commit memory again for the lent pages of [addr, addr + len) (zeroed, their recorded protection), before
 * a system call touches a game buffer. 0 when nothing there is lent any more, -1 (ENOMEM) when the pool
 * could not back them. */
int hz_lend_reclaim(const void *addr, size_t len);
/* The most memory lent at once (0: no limit); loans stop there. */
void hz_lend_set_limit(size_t bytes);
unsigned int hz_lend_count(void);            /* bytes in live hz_lazy_alloc blocks */
/* The memory lender's runtime switch (on at start). Off: no new loans and no scanner passes; memory
 * already lent stays lent until its blocks are freed (taking it back is impossible). hz_lend_enabled:
 * 1 when lending can happen (the switch on and HZ_LEND_MIN_MB not 0). */
void hz_lend_set_enabled(int on);
int hz_lend_enabled(void);
/* Where in the window [lo + gap, hi - gap) of a never-written run the lender takes pages: middle (the
 * default: grows from the middle on its roomier side), start (grows up from lo + gap) or end (grows down
 * from hi - gap); each loan stays next to what is lent in that window. HZ_LEND_POS=start|middle|end
 * wins over the setting. hz_lend_set_position logs the position in effect; anything else is middle. */
#define HZ_LEND_POS_START 0
#define HZ_LEND_POS_MIDDLE 1
#define HZ_LEND_POS_END 2
void hz_lend_set_position(int pos);
int hz_lend_position(void);                 /* the position in effect (HZ_LEND_POS first) */
const char *hz_lend_position_name(int pos); /* "start", "middle" or "end" */
/* For the out-of-memory log: memory mapped in the lazy region, the pool's total and used, the heap. */
void hz_mmap_lazy_stats(size_t *mapped, size_t *pool_total, size_t *pool_used, size_t *heap);

/* Fixed-address memory: a new region of exactly [addr, addr + size) (page aligned), zeroed, with
 * prot (NONE / READ / READ|WRITE). Horizon: kaiHEN's RO maps fresh heap pages there RW
 * (MapJitImage), then hzposix applies prot; the address must be free and in the ASLR region
 * (e.g. 0x7ffe0000 KUSER_SHARED_DATA, 0x140000000 .exe base). Host tests: VirtualAlloc at addr
 * (64 KiB aligned). Inside the region hz_mmap(MAP_FIXED), hz_mprotect and hz_munmap work as in the
 * arena; when its last page is unmapped the region goes away and its heap pages are freed.
 * Prefer few large regions. Returns addr, or HZ_MAP_FAILED with errno: EEXIST (overlaps a region or
 * other memory), EINVAL (alignment / prot / address refused), EACCES (PROT_EXEC), ENOSYS (no RO
 * session), ENOMEM (out of memory or HZ_FIXED_MAX regions). */
void *hz_map_fixed(void *addr, size_t size, int prot);
/* Unmaps a whole region made by hz_map_fixed (or a MAP_FIXED outside the arena): addr and size
 * must match it. EINVAL if not; EIO if the unmap failed (the region stays, its pages unmapped). */
int hz_unmap_fixed(void *addr, size_t size);

/* Native code (the only way to get it): a finished image in one fixed region (hz_map_fixed or a
 * MAP_FIXED outside the arena; addr/size exactly that region, every page mapped) is remapped in
 * place as an image by kaiHEN's RO, contents kept. Pages in an exec range become READ|EXEC and
 * stay so: hz_mprotect asking WRITE on one fails EACCES (nothing changed), one asking READ or
 * NONE leaves them RX and succeeds; MAP_FIXED over them fails EACCES; munmap works. The other
 * pages keep their protection. Ranges: page-aligned offsets into the region, ascending, not
 * overlapping, at least one. 0, or -1 with errno: EINVAL (not one whole fixed region / bad
 * ranges / already sealed), ENOMEM (a page not mapped), EIO (the remap failed; the region is RW
 * as before when RO could restore it, else unusable). Host tests: VirtualProtect. */
struct hz_exec_range { size_t offset, size; };

/* 1 and the memfd's backing (arena memory, RW, where every mmap(MAP_SHARED) of it lands: one
 * process, so sharing means one address) if fd is a memfd, else 0. Wine maps a section backed by
 * one as a view at that address (virtual_map_section). */
int hz_memfd_backing(int fd, void **base, int64_t *size);
int hz_seal_image(void *addr, size_t size, const struct hz_exec_range *exec, size_t n);

/* Diagnostics (e.g. which arena is in use): one line per call, no newline. Default: stderr.
 * NULL = silent. */
void hz_set_log(void (*fn)(const char *line));

/* ---- fds: pipes, AF_UNIX socketpairs, poll/select ------------------------- */
/* Shim fds are allocated from HZ_FD_BASE upward, so they never collide with newlib's
 * (small) fd numbers. An fd below HZ_FD_BASE is a C-library fd (on Horizon: a newlib file or a
 * libounce BSD socket). hz_poll/hz_select wait on both kinds at once; hz_fcntl and hz_shutdown
 * pass such fds to the C library; hz_read/hz_write/hz_close/hz_sendmsg/hz_recvmsg give EBADF and
 * hz_dup* ENOSYS for them (the port layer sends those calls to newlib).
 * SCM_RIGHTS carries them too once hz_set_external_fd_ops is set (otherwise EBADF). */
#define HZ_FD_BASE 0x4000
/* 65536 (was 1024): with Wine's ntsync (ntsync.c) every event, mutex and semaphore is an fd, twice
 * (the server's and ntdll's cached copy); boot 1219p ran out ("Too many open files") at load. Proton on
 * Linux raises the limit to the hard one for the same reason. */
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
/* Passing fds that are not shim fds (newlib files, BSD sockets, the port's directory fds) through
 * SCM_RIGHTS. One process: sending one is a dup_fn (a new fd for the same open file, -1 + errno on
 * failure), receiving it hands that dup to the receiver as is, and close_fn drops a dup that is never
 * received (MSG_CTRUNC, read() instead of recvmsg, the socket closed with it queued). Both run with
 * hzposix's fd lock held: they must not call hz_* fd functions. NULL, NULL (default) = EBADF. */
void hz_set_external_fd_ops(int (*dup_fn)(int fd), int (*close_fn)(int fd));

/* ---- memfd: an in-memory file backed by arena pages (Wine's wineserver shared sections) --------
 * hz_memfd_create gives a shim fd; hz_ftruncate sets its size once, growing from 0; then
 * mmap(MAP_SHARED, fd, off) returns the same arena pointer every time and through every fd that
 * dup/SCM_RIGHTS made for it (one process: "shared" is literally the same memory). The backing is
 * freed when the last such fd closes. MAP_PRIVATE / MAP_FIXED of a memfd, and read/write on it, are
 * unsupported (EINVAL / EBADF); Wine only mmaps these shared. */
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
/* F_DUPFD[_CLOEXEC], F_GETFD/F_SETFD, F_GETFL/F_SETFL (only O_NONBLOCK can change). C-library fds:
 * F_GETFL/F_SETFL go to the C library (O_NONBLOCK on sockets), F_GETFD gives 0, F_SETFD is
 * accepted, F_DUPFD gives ENOSYS. Other commands: EINVAL. */
int hz_fcntl(int fd, int cmd, int arg);
/* Shim fds only (a C-library fd gives ENOSYS); dup2/dup3 also need fd2 in the shim range (EBADF). */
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
/* Shim fds, C-library fds (BSD sockets) or both. Only one kind: one blocking wait. Both kinds: the
 * wait is sliced; the shim side wakes at once, the socket side is polled every 1 ms at first,
 * backing off to HZ_POLL_SLICE_MAX_MS while nothing happens. */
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

/* ---- signals -------------------------------------------------------------- */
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

/* aarch64 Linux sigcontext, what Wine's signal_arm64.c reads. */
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
/* The calling thread only. Another thread gives ENOSYS: Horizon cannot interrupt a thread; use
 * hz_thread_suspend below in place of Wine's SIGUSR1 suspend. */
int hz_pthread_kill(uint64_t thread, int sig);
/* Run the handler for a software-raised synchronous fault on the current thread. There are no
 * hardware ones: any real memory fault kills the process (horizon/README.md, zero-fault design).
 * The user is FEX's explicit guest checks, e.g. a guest access below 64 KiB reported as an access
 * violation without touching memory. uc is what the handler sees; the caller resumes from it
 * itself. Returns 0 if a handler ran, -1 if the fault is fatal (SIG_DFL, SIG_IGN or blocked). */
int hz_deliver_fault(int sig, hz_siginfo_t *info, hz_ucontext_t *uc);

/* ---- thread suspend / context (Wine's NtSuspendThread, NtGet/SetContextThread) ------------- *
 * Horizon can pause another thread and read its registers (svcSetThreadActivity +
 * svcGetThreadContext3, ~1.4 us per cycle on hardware) but cannot write them: there is no
 * svcSetThreadContext3 / svcSetDebugThreadContext in the NPDM. So setting a context is
 * cooperative: the request is stored, and the target applies it itself at a safe point (FEX: a
 * block boundary) through hz_thread_take_context. A thread must call hz_thread_attach before
 * others can suspend it. Suspending a thread that holds a lock the caller then needs deadlocks,
 * as on Windows. */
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

int hz_thread_attach(void);  /* register the calling thread (idempotent). 0 or -1 */
void hz_thread_detach(void); /* before the thread exits */
/* Process exit only: pause every other attached thread for good (Horizon has no way to kill
 * another thread). Returns how many were paused. Call before hz_mmap_shutdown. */
int hz_thread_pause_others(void);
/* Diagnostics: pause each attached thread in turn, log pc, lr and frame-record callers, resume it. */
void hz_thread_dump_all(void);
void hz_thread_sample_all(void (*cb)(uint64_t tid, const uintptr_t regs[4], void *arg), void *arg); /* pc, lr, fp, x18 */
void hz_thread_ticks_all(void (*cb)(uint64_t tid, uint64_t ticks, void *arg), void *arg); /* CPU time so far, in system ticks */
/* Process exit only: end the threads hz_thread_pause_others paused, right before the NRO returns
 * (hbloader cannot park a thread that is already paused). Returns how many ended. */
int hz_thread_end_others(void);
/* Return the previous suspend count, or -1 with ESRCH (not attached), EINVAL (the calling thread)
 * or EIO (the kernel refused). Nested: the thread runs again when the count drops back to 0. */
int hz_thread_suspend(uint64_t tid);
int hz_thread_resume(uint64_t tid);
/* Registers of a suspended thread (EBUSY if it is running), with a still-pending
 * hz_thread_set_context request merged in, as Windows shows it. */
int hz_thread_get_context(uint64_t tid, hz_thread_context *ctx);
/* Store a request for the groups in `which`; requests merge until the target takes them. */
int hz_thread_set_context(uint64_t tid, const hz_thread_context *ctx, unsigned which);
/* Calling thread. Non-zero while a request waits: cheap to poll from JIT code. NULL if not attached. */
const volatile uint32_t *hz_thread_pending_flag(void);
/* Calling thread, at a safe point: copy the pending groups over *ctx (the caller's current state)
 * and clear the request. Returns the groups copied, 0 if none. */
unsigned hz_thread_take_context(hz_thread_context *ctx);

/* ---- dlopen over a static registry ------------------------------------------ */
#define HZ_RTLD_LAZY   1
#define HZ_RTLD_NOW    2
#define HZ_RTLD_GLOBAL 0x100
#define HZ_RTLD_LOCAL  0
#define HZ_RTLD_DEFAULT ((void *)0)
typedef struct { const char *name; void *addr; } hz_dl_sym;
/* table ends with {NULL, NULL}; name is matched against the basename passed to dlopen. */
int hz_dl_register(const char *name, const hz_dl_sym *table);
void *hz_dlopen(const char *path, int flags);
void *hz_dlsym(void *handle, const char *sym);
int hz_dlclose(void *handle);
const char *hz_dlerror(void);

/* ---- ntsync (ntsync.c): Linux's /dev/ntsync in this process, for Wine's in-process sync (events,
 * mutexes, semaphores and waits without a wineserver round trip). hz_ntsync_open gives the device fd;
 * the CREATE ops give object fds, which close, dup and SCM_RIGHTS handle like any shim fd.
 * hz_ntsync_ioctl: the op on fd with arg laid out as Linux's (struct ntsync_*_args, or a u32).
 * Returns what the ioctl returns (an fd for CREATE, else 0), or -1 with errno as the driver sets it
 * (ENOTTY: fd is no ntsync fd). Timeouts are absolute ns on the clocks set by hz_ntsync_set_clocks
 * (default: hzb_now_ns for both), which must be the ones the caller computes them with. */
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
int hz_ntsync_ioctl(int fd, int op, void *arg);
int hz_is_ntsync_fd(int fd);
void hz_ntsync_set_clocks(uint64_t (*monotonic_ns)(void), uint64_t (*realtime_ns)(void));
/* What a signal does to Linux's driver: the thread's wait (thread = hz_thread_self's id, low 32 bits
 * compared) returns -1/EINTR now, or its next blocking one if it is not waiting. Wine's server calls
 * it in place of SIGUSR1 so the thread fetches its system APCs (async I/O completions). */
int hz_ntsync_interrupt(uint64_t thread);

#ifdef __cplusplus
}
#endif
