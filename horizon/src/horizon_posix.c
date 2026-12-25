/* horizon_posix.c: the horizon_* functions that horizon.h maps POSIX names onto.
 *
 * Compiled WITHOUT -include horizon.h: here read/close/poll are the real newlib / libounce ones.
 * Rule: fds >= HZ_FD_BASE belong to hzposix (pipes, socketpairs), all others to newlib (files on
 * sdmc:) or libounce (BSD sockets).
 *
 * Directory fds (horizon_fs.c) are a third kind, above the shim range.
 * All three kinds pass through SCM_RIGHTS (init_fd_passing below). */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <hzposix.h>

#define IS_SHIM(fd) ((fd) >= HZ_FD_BASE && (fd) < HZ_FD_BASE + HZ_FD_MAX)

/* horizon_socks.c: the game's traffic outside the LAN through the PC's SOCKS5 server */
void horizon_socks_close( int fd );
ssize_t horizon_socks_sendmsg( int fd, const struct msghdr *msg, int flags );
ssize_t horizon_socks_recvmsg( int fd, struct msghdr *msg, int flags );
int horizon_socks_handshaking( void );
int horizon_socks_poll( struct pollfd *fds, nfds_t nfds, int timeout, int (*inner)( struct pollfd *, nfds_t, int ) );

/* horizon_fs.c */
int horizon_is_dirfd( int fd );
int horizon_dirfd_close( int fd );
int horizon_dirfd_fstat( int fd, struct stat *st );
int horizon_dirfd_dup( int fd );
#define IS_DIR(fd) horizon_is_dirfd( fd )

ssize_t horizon_read( int fd, void *buf, size_t count )
{
    if (IS_DIR(fd)) { errno = EISDIR; return -1; }
    return IS_SHIM(fd) ? hz_read( fd, buf, count ) : read( fd, buf, count );
}

ssize_t horizon_write( int fd, const void *buf, size_t count )
{
    return IS_SHIM(fd) ? hz_write( fd, buf, count ) : write( fd, buf, count );
}

extern int horizon_is_log_fd( int fd );  /* nro_main.c */
extern ssize_t horizon_remote_pread( int fd, void *buf, size_t len, off_t off );  /* horizon_remote.c */
extern void horizon_remote_wait(void);

/* newlib has no pread/pwrite: seek + read under one lock, then restore the position.
 * shortcut: one global lock; a per-fd lock (or fsFileRead with an offset) is the real fix. */
static pthread_mutex_t pio_lock = PTHREAD_MUTEX_INITIALIZER;

static ssize_t positioned_io( int fd, void *buf, size_t count, off_t offset, int is_write )
{
    off_t old;
    ssize_t ret = -1;

    if (IS_SHIM(fd)) return is_write ? hz_pwrite( fd, buf, count, offset ) : hz_pread( fd, buf, count, offset );
    if (IS_DIR(fd)) { errno = EISDIR; return -1; }
    /* Wine writes its std handles (the DXVK log) with pwrite at its own file position. The
     * seek here moved the offset shared with every other writer of wine.log, so lines landed inside
     * other lines and past the end (holes of stale SD data). The log is append-only: write at the end. */
    if (is_write && horizon_is_log_fd( fd )) return write( fd, buf, count );
    pthread_mutex_lock( &pio_lock );
    if ((old = lseek( fd, 0, SEEK_CUR )) != -1 && lseek( fd, offset, SEEK_SET ) != -1)
    {
        ret = is_write ? write( fd, buf, count ) : read( fd, buf, count );
        lseek( fd, old, SEEK_SET );
    }
    pthread_mutex_unlock( &pio_lock );
    return ret;
}

ssize_t horizon_pread( int fd, void *buf, size_t count, off_t offset )
{
    ssize_t ret = IS_SHIM(fd) || IS_DIR(fd) ? -2 : horizon_remote_pread( fd, buf, count, offset );
    return ret == -2 ? positioned_io( fd, buf, count, offset, 0 ) : ret;
}

ssize_t horizon_pwrite( int fd, const void *buf, size_t count, off_t offset )
{
    return positioned_io( fd, (void *)buf, count, offset, 1 );
}

int horizon_ftruncate( int fd, off_t length )
{
    return IS_SHIM(fd) ? hz_ftruncate( fd, length ) : ftruncate( fd, length );
}

/* ioctl: ntsync's on hzposix ntsync fds (horizon_fs.c opens /dev/ntsync), else the C library's.
 * The request numbers are built here with the same _IOW/_IOR/_IOWR (libounce's sys/ioccom.h) and the
 * same argument sizes as wine/src/dlls/ntdll/unix/ntsync_tmp.h, which ntdll and the server use. */
#include <sys/ioctl.h>
#include <time.h>
#define NT_CREATE_SEM   _IOW ('N', 0x80, struct hz_ntsync_sem_args)
#define NT_WAIT_ANY     _IOWR('N', 0x82, struct hz_ntsync_wait_args)
#define NT_WAIT_ALL     _IOWR('N', 0x83, struct hz_ntsync_wait_args)
#define NT_CREATE_MUTEX _IOW ('N', 0x84, struct hz_ntsync_mutex_args)
#define NT_CREATE_EVENT _IOW ('N', 0x87, struct hz_ntsync_event_args)
#define NT_SEM_RELEASE  _IOWR('N', 0x81, uint32_t)
#define NT_MUTEX_UNLOCK _IOWR('N', 0x85, struct hz_ntsync_mutex_args)
#define NT_MUTEX_KILL   _IOW ('N', 0x86, uint32_t)
#define NT_EVENT_SET    _IOR ('N', 0x88, uint32_t)
#define NT_EVENT_RESET  _IOR ('N', 0x89, uint32_t)
#define NT_EVENT_PULSE  _IOR ('N', 0x8a, uint32_t)
#define NT_SEM_READ     _IOR ('N', 0x8b, struct hz_ntsync_sem_args)
#define NT_MUTEX_READ   _IOR ('N', 0x8c, struct hz_ntsync_mutex_args)
#define NT_EVENT_READ   _IOR ('N', 0x8d, struct hz_ntsync_event_args)
_Static_assert( sizeof(struct hz_ntsync_wait_args) == 40, "struct ntsync_wait_args layout" );

/* int, as ioctl's request: libounce's _IOC casts to int, so these are negative (boot 1219o: compared as
 * an unsigned long none matched, the server's first CREATE_EVENT failed and it quit "out of memory") */
static int ntsync_op( int request )
{
    switch (request)
    {
    case NT_CREATE_SEM:   return HZ_NTSYNC_CREATE_SEM;
    case NT_WAIT_ANY:     return HZ_NTSYNC_WAIT_ANY;
    case NT_WAIT_ALL:     return HZ_NTSYNC_WAIT_ALL;
    case NT_CREATE_MUTEX: return HZ_NTSYNC_CREATE_MUTEX;
    case NT_CREATE_EVENT: return HZ_NTSYNC_CREATE_EVENT;
    case NT_SEM_RELEASE:  return HZ_NTSYNC_SEM_RELEASE;
    case NT_MUTEX_UNLOCK: return HZ_NTSYNC_MUTEX_UNLOCK;
    case NT_MUTEX_KILL:   return HZ_NTSYNC_MUTEX_KILL;
    case NT_EVENT_SET:    return HZ_NTSYNC_EVENT_SET;
    case NT_EVENT_RESET:  return HZ_NTSYNC_EVENT_RESET;
    case NT_EVENT_PULSE:  return HZ_NTSYNC_EVENT_PULSE;
    case NT_SEM_READ:     return HZ_NTSYNC_SEM_READ;
    case NT_MUTEX_READ:   return HZ_NTSYNC_MUTEX_READ;
    case NT_EVENT_READ:   return HZ_NTSYNC_EVENT_READ;
    }
    return -1;
}

/* the clocks Wine computes ntsync deadlines with (ntdll's linux_wait_objs: clock_gettime) */
static uint64_t ntsync_clock( clockid_t id )
{
    struct timespec ts;
    clock_gettime( id, &ts );
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
static uint64_t ntsync_monotonic( void ) { return ntsync_clock( CLOCK_MONOTONIC ); }
static uint64_t ntsync_realtime( void ) { return ntsync_clock( CLOCK_REALTIME ); }
static void __attribute__((constructor)) init_ntsync_clocks( void )
{
    hz_ntsync_set_clocks( ntsync_monotonic, ntsync_realtime );
}

int horizon_ioctl( int fd, int request, ... )
{
    va_list ap;
    void *arg;
    int op;

    va_start( ap, request );
    arg = va_arg( ap, void * );
    va_end( ap );
    if (IS_SHIM(fd) && hz_is_ntsync_fd( fd ))
    {
        static int logged;
        op = ntsync_op( request );
        if (op == HZ_NTSYNC_WAIT_ANY || op == HZ_NTSYNC_WAIT_ALL) horizon_remote_wait();  /* the PC is away: paused */
        if (op >= 0) return hz_ntsync_ioctl( fd, op, arg );
        if (logged++ < 5)  /* a request number this file builds differently from ntsync_tmp.h */
            fprintf( stderr, "horizon: ntsync fd %d: unknown request %#x\n", fd, (unsigned int)request );
        errno = ENOTTY;
        return -1;
    }
    return ioctl( fd, request, arg );
}

int horizon_close( int fd )
{
    if (IS_DIR(fd)) return horizon_dirfd_close( fd );
    if (!IS_SHIM(fd)) horizon_socks_close( fd );
    return IS_SHIM(fd) ? hz_close( fd ) : close( fd );
}

int horizon_dup( int fd )
{
    if (IS_DIR(fd)) return horizon_dirfd_dup( fd );
    return IS_SHIM(fd) ? hz_dup( fd ) : dup( fd );
}

/* SCM_RIGHTS of newlib files, BSD sockets and directory fds: hzposix sends a dup of them. */
static void __attribute__((constructor)) init_fd_passing(void)
{
    hz_set_external_fd_ops( horizon_dup, horizon_close );
}

int horizon_dup2( int fd, int fd2 )
{
    if (IS_DIR(fd) || IS_DIR(fd2)) { errno = EBADF; return -1; }
    if (IS_SHIM(fd) || IS_SHIM(fd2)) return hz_dup2( fd, fd2 );  /* EBADF unless both are shim */
    return dup2( fd, fd2 );
}

int horizon_fcntl( int fd, int cmd, ... )
{
    va_list ap;
    long arg;

    va_start( ap, cmd );
    arg = va_arg( ap, long );
    va_end( ap );
    if (IS_DIR(fd))
    {
        switch (cmd)
        {
        case F_GETFD:
        case F_SETFD: return 0;  /* FD_CLOEXEC: nothing ever execs */
        case F_GETFL: return O_RDONLY;
        default: errno = EINVAL; return -1;
        }
    }
    if (!IS_SHIM(fd)) return fcntl( fd, cmd, arg );
    switch (cmd)  /* newlib values -> Linux values (hzposix) */
    {
    case F_GETFD: return hz_fcntl( fd, HZ_F_GETFD, 0 );
    case F_SETFD: return hz_fcntl( fd, HZ_F_SETFD, (arg & FD_CLOEXEC) ? HZ_FD_CLOEXEC : 0 );
    case F_GETFL:
    {
        int fl = hz_fcntl( fd, HZ_F_GETFL, 0 ), ret;
        if (fl == -1) return -1;
        ret = (fl & 3) == HZ_O_WRONLY ? O_WRONLY : (fl & 3) == HZ_O_RDWR ? O_RDWR : O_RDONLY;
        return ret | ((fl & HZ_O_NONBLOCK) ? O_NONBLOCK : 0);
    }
    case F_SETFL: return hz_fcntl( fd, HZ_F_SETFL, (arg & O_NONBLOCK) ? HZ_O_NONBLOCK : 0 );
    case F_DUPFD: return hz_fcntl( fd, HZ_F_DUPFD, (int)arg );
    default: errno = EINVAL; return -1;
    }
}

int horizon_fstat( int fd, struct stat *st )
{
    if (IS_DIR(fd)) return horizon_dirfd_fstat( fd, st );
    if (!IS_SHIM(fd))
    {
        if (!fstat( fd, st )) return 0;
        /* the NRO's stdin sits on libsysbase's stdnull device, which has no fstat (ENOSYS), and so
         * does every dup of it (the wineserver gets one through SCM_RIGHTS, boots 6-7): report a
         * character device, as /dev/null is */
        if (errno != ENOSYS) return -1;
        memset( st, 0, sizeof(*st) );
        st->st_mode = S_IFCHR | 0666;
        st->st_nlink = 1;
        return 0;
    }
    memset( st, 0, sizeof(*st) );
    st->st_mode = S_IFIFO | 0600;   /* the wineserver only asks "is it a pipe/socket" */
    st->st_nlink = 1;
    return 0;
}

int horizon_pipe( int fds[2] ) { return hz_pipe( fds ); }
int horizon_pipe2( int fds[2], int flags ) { return hz_pipe2( fds, flags ); }

int horizon_socketpair( int domain, int type, int protocol, int sv[2] )
{
    return hz_socketpair( domain, type, protocol, sv );
}

/* struct msghdr/cmsghdr here are libounce's (BSD layout); hzposix uses the Linux layout. */
static int convert_msg( const struct msghdr *msg, struct hz_msghdr *hz, struct hz_iovec *iov,
                        unsigned char *ctl, size_t ctl_size )
{
    size_t i;

    if ((size_t)msg->msg_iovlen > 64) { errno = EINVAL; return -1; }
    for (i = 0; i < (size_t)msg->msg_iovlen; i++)
    {
        iov[i].iov_base = msg->msg_iov[i].iov_base;
        iov[i].iov_len = msg->msg_iov[i].iov_len;
    }
    memset( hz, 0, sizeof(*hz) );
    hz->msg_iov = iov;
    hz->msg_iovlen = msg->msg_iovlen;
    hz->msg_control = ctl_size ? ctl : NULL;
    hz->msg_controllen = ctl_size;
    return 0;
}

ssize_t horizon_sendmsg( int fd, const struct msghdr *msg, int flags )
{
    struct hz_iovec iov[64];
    struct hz_msghdr hz;
    unsigned char ctl[HZ_CMSG_SPACE(HZ_SCM_MAX_FDS * sizeof(int))];
    size_t ctl_size = 0;
    struct cmsghdr *c;

    if (!IS_SHIM(fd)) return horizon_socks_sendmsg( fd, msg, flags );

    for (c = CMSG_FIRSTHDR( (struct msghdr *)msg ); c; c = CMSG_NXTHDR( (struct msghdr *)msg, c ))
    {
        size_t n = c->cmsg_len - CMSG_LEN(0);
        struct hz_cmsghdr *h = (struct hz_cmsghdr *)(ctl + ctl_size);
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        if (ctl_size + HZ_CMSG_SPACE(n) > sizeof(ctl)) { errno = EINVAL; return -1; }
        h->cmsg_len = HZ_CMSG_LEN(n);
        h->cmsg_level = HZ_SOL_SOCKET;
        h->cmsg_type = HZ_SCM_RIGHTS;
        memcpy( HZ_CMSG_DATA(h), CMSG_DATA(c), n );
        ctl_size += HZ_CMSG_SPACE(n);
    }
    if (convert_msg( msg, &hz, iov, ctl, ctl_size )) return -1;
    return hz_sendmsg( fd, &hz, flags & MSG_DONTWAIT ? HZ_MSG_DONTWAIT : 0 );
}

ssize_t horizon_recvmsg( int fd, struct msghdr *msg, int flags )
{
    struct hz_iovec iov[64];
    struct hz_msghdr hz;
    unsigned char ctl[HZ_CMSG_SPACE(HZ_SCM_MAX_FDS * sizeof(int))];
    struct hz_cmsghdr *h;
    size_t out = 0;
    ssize_t ret;

    if (!IS_SHIM(fd)) return horizon_socks_recvmsg( fd, msg, flags );

    if (convert_msg( msg, &hz, iov, ctl, msg->msg_controllen ? sizeof(ctl) : 0 )) return -1;
    if ((ret = hz_recvmsg( fd, &hz, flags & MSG_DONTWAIT ? HZ_MSG_DONTWAIT : 0 )) < 0) return ret;

    msg->msg_flags = (hz.msg_flags & HZ_MSG_CTRUNC) ? MSG_CTRUNC : 0;
    for (h = HZ_CMSG_FIRSTHDR( &hz ); h; h = HZ_CMSG_NXTHDR( &hz, h ))
    {
        size_t n = h->cmsg_len - HZ_CMSG_LEN(0);
        struct cmsghdr *c = (struct cmsghdr *)((char *)msg->msg_control + out);
        if (out + CMSG_SPACE(n) > msg->msg_controllen) { msg->msg_flags |= MSG_CTRUNC; break; }
        c->cmsg_len = CMSG_LEN(n);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        memcpy( CMSG_DATA(c), HZ_CMSG_DATA(h), n );
        out += CMSG_SPACE(n);
    }
    msg->msg_controllen = out;
    return ret;
}

static int poll_fds( struct pollfd *fds, nfds_t nfds, int timeout )
{
    nfds_t i, shim = 0;

    for (i = 0; i < nfds; i++) if (IS_SHIM(fds[i].fd)) shim++;
    if (!shim) return poll( fds, nfds, timeout );
    /* Same layout and bit values (BSD = Linux for these six). hz_poll waits on shim and BSD
     * socket fds together (the wineserver's main loop with Winsock sockets). */
    return hz_poll( (struct hz_pollfd *)fds, nfds, timeout );
}

int horizon_poll( struct pollfd *fds, nfds_t nfds, int timeout )
{
    /* while a SOCKS5 handshake runs, its socket stays out of the poll (horizon_socks.c) */
    if (horizon_socks_handshaking()) return horizon_socks_poll( fds, nfds, timeout, poll_fds );
    return poll_fds( fds, nfds, timeout );
}

int horizon_select( int nfds, hz_fd_set *r, hz_fd_set *w, hz_fd_set *e, struct timeval *tv )
{
    struct hz_timeval htv, *ptv = NULL;
    if (tv) { htv.tv_sec = tv->tv_sec; htv.tv_usec = tv->tv_usec; ptv = &htv; }
    return hz_select( nfds, r, w, e, ptv );
}

int horizon_shutdown( int fd, int how )
{
    return IS_SHIM(fd) ? hz_shutdown( fd, how ) : shutdown( fd, how );
}

int horizon_pthread_kill( pthread_t thread, int sig )
{
    if (pthread_equal( thread, pthread_self() )) return hz_raise( sig ) ? errno : 0;
    /* Another thread: the suspend path is cooperative (horizon/README.md "suspend"). */
    (void)sig;
    return ENOSYS;
}

pid_t horizon_fork(void) { errno = ENOSYS; return -1; }

int horizon_execv( const char *path, char *const argv[] )
{
    (void)path; (void)argv;
    errno = ENOSYS;
    return -1;
}

pid_t horizon_gettid(void)
{
    return (pid_t)hz_thread_self();
}

/* ---- stand-ins for what newlib / libounce lack (see horizon.h) --------------------------- */

long horizon_syscall( long nr, ... )
{
    (void)nr;
    errno = ENOSYS;  /* futex/membarrier users switch themselves off */
    return -1;
}

int horizon_shm_open( const char *name, int oflag, mode_t mode )
{
    (void)name; (void)oflag; (void)mode;
    errno = ENOSYS;
    return -1;
}

int horizon_shm_unlink( const char *name )
{
    (void)name;
    errno = ENOSYS;
    return -1;
}

struct horizon_iovec { void *iov_base; size_t iov_len; };  /* = struct iovec */

ssize_t horizon_writev( int fd, const struct horizon_iovec *iov, int iovcnt )
{
    ssize_t total = 0;
    int i;

    for (i = 0; i < iovcnt; i++)
    {
        size_t done = 0;
        while (done < iov[i].iov_len)
        {
            ssize_t r = horizon_write( fd, (const char *)iov[i].iov_base + done, iov[i].iov_len - done );
            if (r < 0) return total ? total : -1;
            done += r;
            total += r;
        }
    }
    return total;
}

#include <sys/statvfs.h>
struct statfs { long f_type, f_bsize; unsigned long f_blocks, f_bfree, f_bavail, f_files, f_ffree; long f_namelen, f_frsize; };

int horizon_fstatvfs( int fd, struct statvfs *st )
{
    if (IS_SHIM(fd)) { errno = EINVAL; return -1; }
    /* newlib has no fstatvfs; every Wine file lives on the SD card. */
    return statvfs( "sdmc:/", st );
}

int horizon_fstatfs( int fd, struct statfs *st )
{
    struct statvfs v;

    if (horizon_fstatvfs( fd, &v )) return -1;
    memset( st, 0, sizeof(*st) );
    st->f_type = 0x2011BAB0;  /* exFAT magic, as Linux reports it */
    st->f_bsize = v.f_bsize;
    st->f_frsize = v.f_frsize;
    st->f_blocks = v.f_blocks;
    st->f_bfree = v.f_bfree;
    st->f_bavail = v.f_bavail;
    st->f_files = v.f_files;
    st->f_ffree = v.f_ffree;
    st->f_namelen = 255;
    return 0;
}

struct utsname { char sysname[65], nodename[65], release[65], version[65], machine[65]; };

int horizon_uname( struct utsname *buf )
{
    memset( buf, 0, sizeof(*buf) );
    strcpy( buf->sysname, "Horizon" );
    strcpy( buf->nodename, "switch2" );
    strcpy( buf->release, "0" );
    strcpy( buf->version, "kaiHEN" );
    strcpy( buf->machine, "aarch64" );
    return 0;
}

long horizon_sysconf( int name )
{
    switch (name)
    {
    case _SC_PAGESIZE:         return 4096;
    case _SC_NPROCESSORS_ONLN:
    case _SC_NPROCESSORS_CONF: return 8;  /* TODO: svcGetInfo(CoreMask) of the process */
    case _SC_CLK_TCK:          return 100;
    case _SC_PHYS_PAGES:
    {
        /* heap override (horizon/README.md); HZ_RAM_MB (env.txt) reports less, for games that size their heaps by RAM */
        const char *mb = getenv( "HZ_RAM_MB" );
        unsigned long long ram = (mb && atoll( mb ) > 0 ? atoll( mb ) : 8879ull) * 1024 * 1024;
        return (long)(ram / 4096);
    }
    default: errno = EINVAL; return -1;
    }
}

/* ---- the GPU driver's allocations ------------------------------------------------------------
 * build.sh renames libouncevk.a's memalign/aligned_alloc/_memalign_r/free/realloc to these. The
 * driver takes GPU memory as big aligned blocks (16 MB segments, a 32 MB arena), marks them uncached
 * and maps them for the GPU. From the malloc heap they were a fixed share of the pool, which ran out
 * (and fragmented: no 16 MB block with 336 MB free, boot 1218c) while the lazy region still had room,
 * or the other way round. Blocks of 1 MB and up now come from the lazy region's tail (hz_lazy_alloc),
 * the pool Wine commits from; the heap remains the fallback. */
#include <malloc.h>
#include <reent.h>
#include <stdio.h>

#define GPU_LAZY_MIN ((size_t)1 << 20)

static void *gpu_lazy( size_t align, size_t size )
{
    static int logged_ok, logged_fail;
    void *p;
    if (size < GPU_LAZY_MIN) return NULL;
    p = hz_lazy_alloc( size, align );
    if (p && !logged_ok++)
        fprintf( stderr, "nro: GPU memory from the lazy region (first block %zu KB at %p)\n", size >> 10, p );
    if (!p && !logged_fail++)
        fprintf( stderr, "nro: GPU block of %zu KB (align %zu) not in the lazy region, malloc instead\n", size >> 10, align );
    return p;
}

void *hz_gpu_memalign( size_t align, size_t size )
{
    void *p = gpu_lazy( align, size );
    return p ? p : memalign( align, size );
}

void *hz_gpu_aligned_alloc( size_t align, size_t size )
{
    void *p = gpu_lazy( align, size );
    return p ? p : aligned_alloc( align, size );
}

void *hz_gpu_memalign_r( struct _reent *r, size_t align, size_t size )
{
    void *p = gpu_lazy( align, size );
    return p ? p : _memalign_r( r, align, size );
}

/* boot 1218o died writing into the first GPU block: log every lazy block given back */
static void lazy_release_logged( const char *who, void *p )
{
    fprintf( stderr, "nro: %s frees lazy block %p (%zu KB)\n", who, p, hz_lazy_block_size( p ) >> 10 );
    hz_lazy_release( p );
}

void hz_gpu_free( void *p )
{
    if (hz_lazy_owns( p )) lazy_release_logged( "GPU", p );
    else free( p );
}

void *hz_gpu_realloc( void *p, size_t n )
{
    size_t old;
    void *q;
    if (!hz_lazy_owns( p )) return realloc( p, n );
    old = hz_lazy_block_size( p );
    if ((q = malloc( n ))) {
        memcpy( q, p, old < n ? old : n );
        lazy_release_logged( "GPU realloc", p );
    }
    return q;
}

/* Plain malloc/calloc of 1 MB and up go to the lazy region too (the driver may take segments that way). */
void *hz_gpu_malloc( size_t size )
{
    void *p = gpu_lazy( 0, size );
    return p ? p : malloc( size );
}

void *hz_gpu_calloc( size_t n, size_t size )
{
    void *p = (size && n > ((size_t)-1) / size) ? NULL : gpu_lazy( 0, n * size ); /* hz_lazy_alloc zeroes */
    return p ? p : calloc( n, size );
}

/* The driver grows its GPU memory only while the heap has room (boot 1218d: "native segment: growth of
 * 16 MB failed at step 2" with ~300-500 MB free; the heap is small now that the pool is the lazy region's).
 * Its heap figures count the lazy region's pool too. */
extern unsigned long heapGetFreeSize( void ), heapGetTotalSize( void );
unsigned long hz_gpu_heap_free( void )
{
    return heapGetFreeSize() + hz_mmap_lazy_free();
}

unsigned long hz_gpu_heap_total( void )
{
    static unsigned long lazy_total; /* pool minus heap: fixed after startup (the stats walk the region) */
    if (!lazy_total)
    {
        size_t mapped = 0, total = 0, used = 0, heap = 0;
        hz_mmap_lazy_stats( &mapped, &total, &used, &heap );
        lazy_total = total > heap ? total - heap : 1;
    }
    return heapGetTotalSize() + lazy_total;
}

/* FEX's JIT memory (fex FEXUnixLibHorizonJit.cpp): libnx jitCreate takes the code's source and its RW
 * staging buffer from __libnx_aligned_alloc, twice the code buffer in malloc's heap, and FEX grows the
 * buffer 16 -> 128 MB (boot 1218j died at 128 MB: "JITMemory: backend failed to allocate"). While
 * hz_jit_lazy is on for the calling thread, big ones come from the lazy region like the GPU's. */
static __thread int jit_lazy;
void hz_jit_lazy( int on ) { jit_lazy = on; }

void *__libnx_aligned_alloc( size_t alignment, size_t size )
{
    if (jit_lazy && size >= ((size_t)1 << 20))
    {
        void *p = hz_lazy_alloc( size, alignment );
        if (p)
        {
            fprintf( stderr, "nro: JIT block %p-%p (%zu KB)\n", p, (char *)p + size, size >> 10 );
            return p;
        }
    }
    return aligned_alloc( alignment, size );
}

void __libnx_free( void *p )
{
    if (hz_lazy_owns( p )) lazy_release_logged( "libnx (JIT)", p );
    else free( p );
}


