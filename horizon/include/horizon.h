/* horizon.h: POSIX compatibility for the unix side of Wine on Horizon (Switch 2 homebrew).
 *
 * Force-included first in every unix-side object (-include horizon.h, see horizon/build.sh), so the
 * system headers are read here, before the renames below, and their prototypes keep the newlib /
 * libounce names. Everything Wine then writes as mmap/pipe/poll/sigaction/... lands on hzposix
 * (hzposix/include/hzposix.h) or on the fd dispatchers in horizon/src (horizon_*), which send
 * shim fds (>= HZ_FD_BASE) to hzposix and everything else (newlib files, libounce BSD sockets) to
 * the C library.
 *
 * The renames are object-like macros on purpose: a struct member called "read" or "poll" (the
 * wineserver's fd_ops) is renamed in its definition and in every use alike, which is harmless;
 * a function-like macro would rewrite only the calls.
 *
 * Zero-fault rule (horizon/README.md): nothing here installs a fault handler. sigaction() for
 * SIGSEGV/SIGBUS/SIGILL succeeds (hzposix records it) but no fault ever reaches it.
 */
#ifndef WINE_HORIZON_H
#define WINE_HORIZON_H

#ifndef __horizon__
#error horizon.h is only for the Horizon (aarch64-none-elf) target
#endif

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

/* ---- system headers, read before any rename ------------------------------------------------ */
#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <sys/types.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netdb.h>
#include <poll.h>
#include <dlfcn.h>
#include <hzposix.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- fds: shim fds go to hzposix, the rest to newlib / libounce sockets -------------------- */
ssize_t horizon_read( int fd, void *buf, size_t count );
ssize_t horizon_write( int fd, const void *buf, size_t count );
ssize_t horizon_pread( int fd, void *buf, size_t count, off_t offset );
ssize_t horizon_pwrite( int fd, const void *buf, size_t count, off_t offset );
int horizon_close( int fd );
int horizon_dup( int fd );
int horizon_ftruncate( int fd, off_t length );
int hz_memfd_create( const char *name, unsigned int flags ); /* hzposix: backs memfd_create below */
int horizon_dup2( int fd, int fd2 );
int horizon_fcntl( int fd, int cmd, ... );
int horizon_fstat( int fd, struct stat *st );
int horizon_pipe( int fds[2] );
int horizon_pipe2( int fds[2], int flags );
int horizon_socketpair( int domain, int type, int protocol, int sv[2] );
ssize_t horizon_sendmsg( int fd, const struct msghdr *msg, int flags );
ssize_t horizon_recvmsg( int fd, struct msghdr *msg, int flags );
int horizon_poll( struct pollfd *fds, nfds_t nfds, int timeout );
int horizon_shutdown( int fd, int how );
/* open: a directory gives a directory fd of horizon_fs.c (libnx cannot open one), which
 * openat/fstatat/fdopendir/fchdir (also horizon_fs.c, under their own names) understand. */
int horizon_open( const char *path, int flags, ... );
char *horizon_dirfd_path( int fd );        /* malloc'd absolute path of a directory fd, else NULL + errno */

#define read       horizon_read
#define write      horizon_write
#define pread      horizon_pread
#define pwrite     horizon_pwrite
#define ftruncate  horizon_ftruncate
#define memfd_create(name, flags) hz_memfd_create((name), 0)  /* MFD_EXEC/CLOEXEC moot: one process, no exec */
#ifndef MFD_EXEC
#define MFD_EXEC   0x0010U
#endif
#define close      horizon_close
#define dup        horizon_dup
#define dup2       horizon_dup2
#define fcntl      horizon_fcntl
#define fstat      horizon_fstat
#define pipe       horizon_pipe
#define pipe2      horizon_pipe2
#define socketpair horizon_socketpair
#define sendmsg    horizon_sendmsg
#define recvmsg    horizon_recvmsg
#define poll       horizon_poll
#define shutdown   horizon_shutdown
#define open       horizon_open
/* ioctl: ntsync's on /dev/ntsync fds (hzposix ntsync.c), the C library's otherwise (horizon_posix.c) */
#include <sys/ioctl.h>
int horizon_ioctl( int fd, int request, ... );
#define ioctl      horizon_ioctl
/* the game's connections outside the LAN through the PC's SOCKS5 server (horizon_socks.c); sendmsg,
 * recvmsg, poll and close above take part too */
int horizon_connect( int fd, const struct sockaddr *addr, socklen_t len );
int horizon_getsockopt( int fd, int level, int name, void *val, socklen_t *len );
int horizon_getpeername( int fd, struct sockaddr *addr, socklen_t *len );
int horizon_getaddrinfo( const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res );
#define connect     horizon_connect
#define getsockopt  horizon_getsockopt
#define getpeername horizon_getpeername
#define getaddrinfo horizon_getaddrinfo

/* newlib's fd_set has 64 bits; shim fds start at 0x4000. */
#undef FD_SETSIZE
#undef FD_ZERO
#undef FD_SET
#undef FD_CLR
#undef FD_ISSET
#define FD_SETSIZE  HZ_FD_SETSIZE
#define fd_set      hz_fd_set
#define FD_ZERO     HZ_FD_ZERO
#define FD_SET      HZ_FD_SET
#define FD_CLR      HZ_FD_CLR
#define FD_ISSET    HZ_FD_ISSET
int horizon_select( int nfds, hz_fd_set *r, hz_fd_set *w, hz_fd_set *e, struct timeval *tv );
#define select      horizon_select

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif
#ifndef MSG_CMSG_CLOEXEC
#define MSG_CMSG_CLOEXEC 0
#endif
#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

/* ---- signals: Linux numbers and layouts from hzposix --------------------------------------- */
#undef SIGHUP
#undef SIGINT
#undef SIGQUIT
#undef SIGILL
#undef SIGTRAP
#undef SIGABRT
#undef SIGBUS
#undef SIGFPE
#undef SIGKILL
#undef SIGUSR1
#undef SIGSEGV
#undef SIGUSR2
#undef SIGPIPE
#undef SIGALRM
#undef SIGTERM
#undef SIGCHLD
#undef SIGSTOP
#undef NSIG
#define SIGHUP  HZ_SIGHUP
#define SIGINT  HZ_SIGINT
#define SIGQUIT HZ_SIGQUIT
#define SIGILL  HZ_SIGILL
#define SIGTRAP HZ_SIGTRAP
#define SIGABRT HZ_SIGABRT
#define SIGBUS  HZ_SIGBUS
#define SIGFPE  HZ_SIGFPE
#define SIGKILL HZ_SIGKILL
#define SIGUSR1 HZ_SIGUSR1
#define SIGSEGV HZ_SIGSEGV
#define SIGUSR2 HZ_SIGUSR2
#define SIGPIPE HZ_SIGPIPE
#define SIGALRM HZ_SIGALRM
#define SIGTERM HZ_SIGTERM
#define SIGCHLD HZ_SIGCHLD
#define SIGSTOP HZ_SIGSTOP
#define NSIG    HZ_NSIG

#undef SA_SIGINFO
#undef SA_ONSTACK
#undef SA_RESTART
#undef SA_NODEFER
#undef SA_RESETHAND
#define SA_SIGINFO   HZ_SA_SIGINFO
#define SA_ONSTACK   HZ_SA_ONSTACK
#define SA_RESTART   HZ_SA_RESTART
#define SA_NODEFER   HZ_SA_NODEFER
#define SA_RESETHAND HZ_SA_RESETHAND

#undef SIG_BLOCK
#undef SIG_UNBLOCK
#undef SIG_SETMASK
#define SIG_BLOCK   HZ_SIG_BLOCK
#define SIG_UNBLOCK HZ_SIG_UNBLOCK
#define SIG_SETMASK HZ_SIG_SETMASK

#undef SEGV_MAPERR
#undef SEGV_ACCERR
#undef BUS_ADRALN
#undef ILL_ILLOPC
#undef TRAP_BRKPT
#undef SI_USER
#undef SI_TKILL
#define SEGV_MAPERR HZ_SEGV_MAPERR
#define SEGV_ACCERR HZ_SEGV_ACCERR
#define BUS_ADRALN  HZ_BUS_ADRALN
#define ILL_ILLOPC  HZ_ILL_ILLOPC
#define TRAP_BRKPT  HZ_TRAP_BRKPT
#define SI_USER     HZ_SI_USER
#define SI_TKILL    HZ_SI_TKILL

#define sigset_t    hz_sigset_t
#define siginfo_t   hz_siginfo_t
#define stack_t     hz_stack_t
#define ucontext_t  hz_ucontext_t
#define mcontext_t  hz_mcontext_t
#define sigaction   hz_sigaction      /* the struct tag and the function */

#undef sigemptyset
#undef sigfillset
#undef sigaddset
#undef sigdelset
#undef sigismember
#define sigemptyset hz_sigemptyset
#define sigfillset  hz_sigfillset
#define sigaddset   hz_sigaddset
#define sigdelset   hz_sigdelset
#define sigismember hz_sigismember
#define sigprocmask     hz_sigprocmask
#define pthread_sigmask hz_sigprocmask   /* hzposix masks are already per thread */
#define raise           hz_raise

/* No alternate signal stacks: faults are never delivered (zero-fault design). */
static inline int horizon_sigaltstack( const hz_stack_t *ss, hz_stack_t *old )
{
    (void)ss;
    if (old) { old->ss_sp = 0; old->ss_flags = 0; old->ss_size = 0; }
    return 0;
}
#define sigaltstack horizon_sigaltstack

/* pthread_kill on another thread: SIGUSR1 becomes a cooperative suspend request (horizon/README.md,
 * "suspend"). pthread_t is libounce's; horizon_posix.c maps it to a kernel thread. */
int horizon_pthread_kill( pthread_t thread, int sig );
#define pthread_kill horizon_pthread_kill

/* ---- dlopen over the static table (hz_dl_register) ----------------------------------------- */
#undef RTLD_LAZY
#undef RTLD_NOW
#undef RTLD_GLOBAL
#undef RTLD_LOCAL
#undef RTLD_DEFAULT
#define RTLD_LAZY    HZ_RTLD_LAZY
#define RTLD_NOW     HZ_RTLD_NOW
#define RTLD_GLOBAL  HZ_RTLD_GLOBAL
#define RTLD_LOCAL   HZ_RTLD_LOCAL
#define RTLD_DEFAULT HZ_RTLD_DEFAULT
#define dlopen  hz_dlopen
#define dlsym   hz_dlsym
#define dlclose hz_dlclose
#define dlerror hz_dlerror

/* ---- process: one process, no fork/exec ---------------------------------------------------- */
pid_t horizon_fork(void);                                  /* -1, ENOSYS */
int horizon_execv( const char *path, char *const argv[] ); /* -1, ENOSYS */
#define fork   horizon_fork
#define vfork  horizon_fork
#define execv  horizon_execv
#define execvp horizon_execv
pid_t horizon_gettid(void);                                /* svcGetThreadId of the caller */
#define gettid horizon_gettid

/* ---- what newlib / libounce lack, as harmless stand-ins -------------------------------------- *
 * Each one either has no meaning in a single Horizon process or makes the Linux-only feature that
 * uses it switch itself off at run time (fsync: syscall() fails with ENOSYS). */

/* syscall(): only Linux futex/membarrier/gettid users (fsync.c, virtual.c). Always ENOSYS. */
long horizon_syscall( long nr, ... );
#define syscall(...) horizon_syscall(__VA_ARGS__)  /* function-like: "syscall" is also a debug channel */
#ifndef __NR_futex
#define __NR_futex 98
#endif
int horizon_shm_open( const char *name, int oflag, mode_t mode );  /* ENOSYS */
int horizon_shm_unlink( const char *name );
#define shm_open   horizon_shm_open
#define shm_unlink horizon_shm_unlink

/* writev: libounce has no sys/uio.h writev; loops over write(). */
struct iovec;
ssize_t horizon_writev( int fd, const struct iovec *iov, int iovcnt );
#define writev horizon_writev

/* rlimits: nothing to raise. */
#ifndef RLIMIT_NOFILE
struct rlimit { unsigned long rlim_cur, rlim_max; };
#define RLIMIT_NOFILE 7
#define RLIMIT_AS     9
#define RLIMIT_STACK  3
#define RLIM_INFINITY (~0UL)
static inline int horizon_getrlimit( int res, struct rlimit *rl )
{
    (void)res;
    rl->rlim_cur = rl->rlim_max = RLIM_INFINITY;
    return 0;
}
static inline int horizon_setrlimit( int res, const struct rlimit *rl ) { (void)res; (void)rl; return 0; }
#define getrlimit horizon_getrlimit
#define setrlimit horizon_setrlimit
#endif

/* newlib's struct rusage has no context-switch counters (NtYieldExecution uses them). */
#include <sys/resource.h>
#undef RUSAGE_THREAD

/* glibc malloc tuning */
#ifndef M_PERTURB
#define M_PERTURB (-6)
#endif

/* terminal size of the output fd: there is no tty. */
#ifndef TIOCGWINSZ
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGWINSZ 0x5413
#endif

/* pthread scope: libounce threads are all kernel threads. */
#ifndef PTHREAD_SCOPE_SYSTEM
#define PTHREAD_SCOPE_SYSTEM  0
#define PTHREAD_SCOPE_PROCESS 1
#endif
static inline int horizon_pthread_attr_setscope( pthread_attr_t *attr, int scope ) { (void)attr; (void)scope; return 0; }
#define pthread_attr_setscope horizon_pthread_attr_setscope

/* dladdr: static binary, no file names. Callers fall back to fixed paths. */
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
static inline int horizon_dladdr( const void *addr, Dl_info *info ) { (void)addr; (void)info; return 0; }
#define dladdr horizon_dladdr

/* statfs/fstatvfs: newlib declares statvfs only. Filled from statvfs of "sdmc:/" (horizon_posix.c). */
#include <sys/statvfs.h>
struct statfs { long f_type, f_bsize; unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree; long f_namelen, f_frsize; };
int horizon_fstatfs( int fd, struct statfs *st );
int horizon_fstatvfs( int fd, struct statvfs *st );
#define fstatfs  horizon_fstatfs
#define fstatvfs horizon_fstatvfs

/* sysconf: newlib declares it, nothing implements it. Fixed Switch 2 answers (horizon_posix.c). */
long horizon_sysconf( int name );
#define sysconf horizon_sysconf
/* umask: one user, files on exFAT have no modes. */
static inline mode_t horizon_umask( mode_t mask ) { (void)mask; return 022; }
#define umask horizon_umask
/* getuid/getpwuid: newlib has neither. One user, uid 0 = the st_uid newlib's stat reports, so the
 * "not owned by you" checks pass. No passwd entry: HOME/USER come from the env (nro_main.c). */
struct passwd;
static inline uid_t horizon_getuid( void ) { return 0; }
static inline struct passwd *horizon_getpwuid( uid_t uid ) { (void)uid; return NULL; }
#define getuid   horizon_getuid
/* getcwd without libnx's "sdmc:" prefix (horizon_fs.c), so joined paths keep one ':' at most */
char *horizon_getcwd( char *buf, size_t size );
#define getcwd   horizon_getcwd
/* realpath: newlib's returns NULL; lexical canonical path + existence check (horizon_fs.c) */
char *horizon_realpath( const char *path, char *resolved );
#define realpath horizon_realpath
#define getpwuid horizon_getpwuid

/* uname */
struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };
int horizon_uname( struct utsname *buf );
#define uname horizon_uname

/* signal codes that hzposix does not name */
#ifndef TRAP_TRACE
#define TRAP_TRACE 2
#endif
#ifndef TRAP_HWBKPT
#define TRAP_HWBKPT 4
#endif

/* errno values newlib lacks (numbers chosen outside newlib's range; never produced by the system) */
#ifndef ESOCKTNOSUPPORT
#define ESOCKTNOSUPPORT 2001
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 2002
#endif
#ifndef ETOOMANYREFS
#define ETOOMANYREFS 2003
#endif
#ifndef EHOSTDOWN
#define EHOSTDOWN 2004
#endif
#ifndef ENOTSUP
#define ENOTSUP EOPNOTSUPP
#endif

/* Interface list (wineserver sock.c, binding UDP sockets to an interface). TODO: build it from
 * nifm (one Wi-Fi/LAN interface); until then "no interfaces", and binds stay unrestricted. */
#ifndef HAVE_IFADDRS_H
struct ifaddrs
{
    struct ifaddrs *ifa_next;
    char *ifa_name;
    unsigned int ifa_flags;
    struct sockaddr *ifa_addr, *ifa_netmask, *ifa_broadaddr;
    void *ifa_data;
};
static inline int horizon_getifaddrs( struct ifaddrs **list ) { *list = 0; errno = ENOSYS; return -1; }
static inline void horizon_freeifaddrs( struct ifaddrs *list ) { (void)list; }
#define getifaddrs  horizon_getifaddrs
#define freeifaddrs horizon_freeifaddrs
#endif
static inline unsigned int horizon_if_nametoindex( const char *name ) { (void)name; errno = ENXIO; return 0; }
#define if_nametoindex horizon_if_nametoindex

/* kaiHEN RO service: command number of MapJitImage on the kaiHEN the console runs now (build
 * feature/subsdk9-kaihen-latest, 2026-12-08: latest upstream + subsdk9 port). There MapJitImage =
 * 65017 and 65016 = ReleaseNros; dispatch this number directly with the same wire format
 * (spikes/fixedva/source/main.c, map_jit_image_console). Not used: WriteCode, AttachProcess,
 * ReleaseNros. Change only here (or -D) when the console's kaiHEN is updated. */
#ifndef HORIZON_RO_CMD_MAP_JIT_IMAGE
#define HORIZON_RO_CMD_MAP_JIT_IMAGE 65017
#endif

/* byte order helpers (htonl & co.) */
#include <arpa/inet.h>

#ifdef __cplusplus
}
#endif

#endif /* WINE_HORIZON_H */
