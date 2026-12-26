/* Force-included first in every unix-side object, so the system headers are read before the renames below.
 * The renames are object-like on purpose: a struct member called "read" or "poll" gets renamed everywhere alike.
 * sigaction() for SIGSEGV/SIGBUS/SIGILL succeeds, but no fault ever reaches the handler. */
#ifndef WINE_HORIZON_H
#define WINE_HORIZON_H

#ifndef __horizon__
#error horizon.h is only for the Horizon (aarch64-none-elf) target
#endif

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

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

/* shim fds go to hzposix, the rest to newlib / libounce */
ssize_t horizon_read( int fd, void *buf, size_t count );
ssize_t horizon_write( int fd, const void *buf, size_t count );
ssize_t horizon_pread( int fd, void *buf, size_t count, off_t offset );
ssize_t horizon_pwrite( int fd, const void *buf, size_t count, off_t offset );
int horizon_close( int fd );
int horizon_dup( int fd );
int horizon_ftruncate( int fd, off_t length );
int hz_memfd_create( const char *name, unsigned int flags ); /* hzposix */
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
/* libnx can't open a directory: those get an fd from horizon_fs.c */
int horizon_open( const char *path, int flags, ... );
char *horizon_dirfd_path( int fd );        /* malloc'd; NULL + errno if not a directory fd */

#define read       horizon_read
#define write      horizon_write
#define pread      horizon_pread
#define pwrite     horizon_pwrite
#define ftruncate  horizon_ftruncate
#define memfd_create(name, flags) hz_memfd_create((name), 0)  /* MFD_EXEC/CLOEXEC mean nothing here, there's no exec */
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
/* ntsync's on /dev/ntsync fds, the C library's otherwise */
#include <sys/ioctl.h>
int horizon_ioctl( int fd, int request, ... );
#define ioctl      horizon_ioctl
/* connections outside the LAN go through the PC's SOCKS5 server (horizon_socks.c) */
int horizon_connect( int fd, const struct sockaddr *addr, socklen_t len );
int horizon_getsockopt( int fd, int level, int name, void *val, socklen_t *len );
int horizon_getpeername( int fd, struct sockaddr *addr, socklen_t *len );
int horizon_getaddrinfo( const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res );
#define connect     horizon_connect
#define getsockopt  horizon_getsockopt
#define getpeername horizon_getpeername
#define getaddrinfo horizon_getaddrinfo

/* newlib's fd_set has 64 bits; shim fds start at 0x4000 */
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

/* Linux numbers and layouts, from hzposix */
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
#define sigaction   hz_sigaction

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

/* no alternate stacks: faults are never delivered */
static inline int horizon_sigaltstack( const hz_stack_t *ss, hz_stack_t *old )
{
    (void)ss;
    if (old) { old->ss_sp = 0; old->ss_flags = 0; old->ss_size = 0; }
    return 0;
}
#define sigaltstack horizon_sigaltstack

/* on another thread SIGUSR1 is a cooperative suspend request (horizon/README.md) */
int horizon_pthread_kill( pthread_t thread, int sig );
#define pthread_kill horizon_pthread_kill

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

/* one process, no fork/exec */
pid_t horizon_fork(void);
int horizon_execv( const char *path, char *const argv[] );
#define fork   horizon_fork
#define vfork  horizon_fork
#define execv  horizon_execv
#define execvp horizon_execv
pid_t horizon_gettid(void);
#define gettid horizon_gettid

/* Stand-ins for what newlib / libounce lack: meaningless here, or make the Linux feature turn itself off. */

/* always ENOSYS; only futex/membarrier/gettid users call it */
long horizon_syscall( long nr, ... );
#define syscall(...) horizon_syscall(__VA_ARGS__)  /* function-like: "syscall" is also a debug channel */
#ifndef __NR_futex
#define __NR_futex 98
#endif
int horizon_shm_open( const char *name, int oflag, mode_t mode );  /* ENOSYS */
int horizon_shm_unlink( const char *name );
#define shm_open   horizon_shm_open
#define shm_unlink horizon_shm_unlink

/* libounce has no writev */
struct iovec;
ssize_t horizon_writev( int fd, const struct iovec *iov, int iovcnt );
#define writev horizon_writev

/* rlimits: nothing to raise */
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

/* newlib's struct rusage has no context-switch counters */
#include <sys/resource.h>
#undef RUSAGE_THREAD

/* glibc malloc tuning */
#ifndef M_PERTURB
#define M_PERTURB (-6)
#endif

/* there is no tty */
#ifndef TIOCGWINSZ
struct winsize { unsigned short ws_row, ws_col, ws_xpixel, ws_ypixel; };
#define TIOCGWINSZ 0x5413
#endif

#ifndef PTHREAD_SCOPE_SYSTEM
#define PTHREAD_SCOPE_SYSTEM  0
#define PTHREAD_SCOPE_PROCESS 1
#endif
static inline int horizon_pthread_attr_setscope( pthread_attr_t *attr, int scope ) { (void)attr; (void)scope; return 0; }
#define pthread_attr_setscope horizon_pthread_attr_setscope

/* static binary, no file names: callers fall back to fixed paths */
typedef struct { const char *dli_fname; void *dli_fbase; const char *dli_sname; void *dli_saddr; } Dl_info;
static inline int horizon_dladdr( const void *addr, Dl_info *info ) { (void)addr; (void)info; return 0; }
#define dladdr horizon_dladdr

/* newlib only declares statvfs */
#include <sys/statvfs.h>
struct statfs { long f_type, f_bsize; unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree; long f_namelen, f_frsize; };
int horizon_fstatfs( int fd, struct statfs *st );
int horizon_fstatvfs( int fd, struct statvfs *st );
#define fstatfs  horizon_fstatfs
#define fstatvfs horizon_fstatvfs

/* newlib declares it, nothing implements it */
long horizon_sysconf( int name );
#define sysconf horizon_sysconf
/* exFAT has no modes */
static inline mode_t horizon_umask( mode_t mask ) { (void)mask; return 022; }
#define umask horizon_umask
/* uid 0 matches newlib's st_uid, so "not owned by you" checks pass.
 * No passwd entry: HOME/USER come from the env. */
struct passwd;
static inline uid_t horizon_getuid( void ) { return 0; }
static inline struct passwd *horizon_getpwuid( uid_t uid ) { (void)uid; return NULL; }
#define getuid   horizon_getuid
/* without libnx's "sdmc:" prefix, so joined paths keep one ':' at most */
char *horizon_getcwd( char *buf, size_t size );
#define getcwd   horizon_getcwd
/* newlib's returns NULL */
char *horizon_realpath( const char *path, char *resolved );
#define realpath horizon_realpath
#define getpwuid horizon_getpwuid

struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };
int horizon_uname( struct utsname *buf );
#define uname horizon_uname

/* not named by hzposix */
#ifndef TRAP_TRACE
#define TRAP_TRACE 2
#endif
#ifndef TRAP_HWBKPT
#define TRAP_HWBKPT 4
#endif

/* outside newlib's range; the system never returns them */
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

/* TODO: build it from nifm. Until then no interfaces, and binds stay unrestricted. */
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

/* MapJitImage's number on the console's current kaiHEN (65016 is ReleaseNros there).
 * Change it here when kaiHEN is updated. */
#ifndef HORIZON_RO_CMD_MAP_JIT_IMAGE
#define HORIZON_RO_CMD_MAP_JIT_IMAGE 65017
#endif

#include <arpa/inet.h>

#ifdef __cplusplus
}
#endif

#endif /* WINE_HORIZON_H */
