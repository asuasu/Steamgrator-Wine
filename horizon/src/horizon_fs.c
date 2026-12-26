/* newlib doesn't implement the *at calls and libnx can't open a directory, so directory fds are ours:
 * each stands for an absolute path, fixed at open time (a rename keeps the old one).
 * Build without -include horizon.h. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <unistd.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <hzposix.h>

#define HORIZON_DIRFD_BASE (HZ_FD_BASE + HZ_FD_MAX)  /* above newlib fds and hzposix shim fds */
#define HORIZON_DIRFD_MAX  256

static char *dir_path[HORIZON_DIRFD_MAX];
static pthread_mutex_t dir_lock = PTHREAD_MUTEX_INITIALIZER;

int horizon_is_dirfd( int fd )
{
    return fd >= HORIZON_DIRFD_BASE && fd < HORIZON_DIRFD_BASE + HORIZON_DIRFD_MAX;
}

/* "sdmc:/x" or "/x" */
static int is_absolute( const char *path )
{
    const char *colon = strchr( path, ':' ), *slash = strchr( path, '/' );
    return path[0] == '/' || (colon && (!slash || colon < slash));
}

/* malloc'd, or NULL with errno */
static char *dirfd_path( int fd )
{
    char *ret = NULL;

    if (!horizon_is_dirfd( fd )) { errno = fd < 0 ? EBADF : ENOTDIR; return NULL; }
    pthread_mutex_lock( &dir_lock );
    if (dir_path[fd - HORIZON_DIRFD_BASE]) ret = strdup( dir_path[fd - HORIZON_DIRFD_BASE] );
    else errno = EBADF;
    pthread_mutex_unlock( &dir_lock );
    return ret;  /* NULL: EBADF, or ENOMEM from strdup */
}

/* malloc'd, or NULL + errno. Lets NtQueryDirectoryFile avoid fchdir, which would race the wineserver thread. */
char *horizon_dirfd_path( int fd ) { return dirfd_path( fd ); }

/* no "sdmc:" prefix: libsysbase routes a path by its first ':' */
char *horizon_getcwd( char *buf, size_t size )
{
    char *ret = getcwd( buf, size );
    if (ret && !strncmp( ret, "sdmc:", 5 )) memmove( ret, ret + 5, strlen( ret + 5 ) + 1 );
    return ret;
}

static char *resolve( int dirfd, const char *name );

/* newlib's returns NULL. exFAT has no symlinks, so this is lexical (also for ".." after a drive).
 * Only ENOENT/ENOTDIR mean missing: libnx's stat gives EIO for a file open for writing. */
char *horizon_realpath( const char *path, char *resolved )
{
    char *abs, *out, *src, *dst;
    struct stat st;
    size_t len;

    if (!path) { errno = EINVAL; return NULL; }
    if (!path[0]) { errno = ENOENT; return NULL; }
    if (!(abs = resolve( AT_FDCWD, path ))) return NULL;
    src = abs;
    if (!strncmp( src, "sdmc:", 5 )) src += 5;
    if (!(out = malloc( strlen( src ) + 2 ))) { free( abs ); errno = ENOMEM; return NULL; }

    dst = out;
    while (*src)
    {
        const char *seg;
        size_t n;

        while (*src == '/') src++;
        if (!*src) break;
        seg = src;
        while (*src && *src != '/') src++;
        n = src - seg;
        if (n == 1 && seg[0] == '.') continue;
        if (n == 2 && seg[0] == '.' && seg[1] == '.')
        {
            while (dst > out && dst[-1] != '/') dst--;
            if (dst > out) dst--;
            continue;
        }
        *dst++ = '/';
        memcpy( dst, seg, n );
        dst += n;
    }
    if (dst == out) *dst++ = '/';
    *dst = 0;
    free( abs );

    if (stat( out, &st ))
    {
        static int logged;
        int err = errno;
        if (err == ENOENT || err == ENOTDIR)
        {
            free( out );
            errno = err;
            return NULL;
        }
        if (logged < 8)  /* only a sample: this may be every file opened for writing */
        {
            logged++;
            fprintf( stderr, "horizon_realpath: %s: stat: %s (path kept)\n", out, strerror( err ) );
        }
    }
    if (!resolved) return out;
    len = strlen( out );
    if (len >= PATH_MAX) { free( out ); errno = ENAMETOOLONG; return NULL; }
    memcpy( resolved, out, len + 1 );
    free( out );
    return resolved;
}

/* malloc'd, or NULL with errno */
static char *resolve( int dirfd, const char *name )
{
    char *base, *ret;
    size_t len;

    if (is_absolute( name ))
        return strdup( name );
    if (dirfd == AT_FDCWD)
    {
        char cwd[1024];
        if (!horizon_getcwd( cwd, sizeof(cwd) )) return NULL;
        base = strdup( cwd );
    }
    else base = dirfd_path( dirfd );
    if (!base) return NULL;
    if (!name[0] || !strcmp( name, "." )) return base;
    len = strlen( base );
    if ((ret = malloc( len + strlen( name ) + 2 )))
    {
        strcpy( ret, base );
        if (len && ret[len - 1] != '/') ret[len++] = '/';
        strcpy( ret + len, name );
    }
    free( base );
    if (!ret) errno = ENOMEM;
    return ret;
}

static int new_dirfd( char *path )
{
    int i;

    pthread_mutex_lock( &dir_lock );
    for (i = 0; i < HORIZON_DIRFD_MAX; i++)
        if (!dir_path[i]) { dir_path[i] = path; break; }
    pthread_mutex_unlock( &dir_lock );
    if (i < HORIZON_DIRFD_MAX) return HORIZON_DIRFD_BASE + i;
    free( path );
    errno = EMFILE;
    return -1;
}

void horizon_audio_file_opened( const char *path );

int horizon_open( const char *path, int flags, ... )
{
    struct stat st;
    mode_t mode = 0;

    if (flags & O_CREAT)
    {
        va_list ap;
        va_start( ap, flags );
        mode = va_arg( ap, int );
        va_end( ap );
    }
    /* emulated in hzposix; PROTON_NO_NTSYNC=1 keeps the objects in the server */
    if (!strcmp( path, "/dev/ntsync" )) return hz_ntsync_open();
    horizon_audio_file_opened( path );
    /* newlib can't open a directory, and only read-only opens can name one */
    if ((flags & O_DIRECTORY) || !(flags & (O_CREAT | O_WRONLY | O_RDWR | O_TRUNC)))
    {
        if (!stat( path, &st ) && S_ISDIR( st.st_mode ))
        {
            char *abs = resolve( AT_FDCWD, path );
            return abs ? new_dirfd( abs ) : -1;
        }
        if (flags & O_DIRECTORY)
        {
            if (errno != ENOENT) errno = ENOTDIR;
            return -1;
        }
    }
    {
        int fd = open( path, flags & ~O_DIRECTORY, mode );
        /* ENOSYS from libsysbase: no such device (a ':' in the path) or it lacks the call */
        if (fd == -1 && errno == ENOSYS)
        {
            fprintf( stderr, "horizon_open: %s (flags %#x): ENOSYS\n", path, flags );
            errno = ENOSYS;
        }
        return fd;
    }
}

int horizon_dirfd_close( int fd )
{
    char *path;

    pthread_mutex_lock( &dir_lock );
    path = dir_path[fd - HORIZON_DIRFD_BASE];
    dir_path[fd - HORIZON_DIRFD_BASE] = NULL;
    pthread_mutex_unlock( &dir_lock );
    if (!path) { errno = EBADF; return -1; }
    free( path );
    return 0;
}

int horizon_dirfd_fstat( int fd, struct stat *st )
{
    char *path = dirfd_path( fd );
    int ret;

    if (!path) return -1;
    ret = stat( path, st );
    free( path );
    return ret;
}

int horizon_dirfd_dup( int fd )
{
    char *path = dirfd_path( fd );
    return path ? new_dirfd( path ) : -1;
}

int openat( int dirfd, const char *name, int flags, ... )
{
    mode_t mode = 0;
    char *path;
    int ret;

    if (flags & O_CREAT)
    {
        va_list ap;
        va_start( ap, flags );
        mode = va_arg( ap, int );
        va_end( ap );
    }
    if (!(path = resolve( dirfd, name ))) return -1;
    ret = horizon_open( path, flags, mode );
    free( path );
    return ret;
}

int fstatat( int dirfd, const char *name, struct stat *st, int flags )
{
    char *path;
    int ret;

    if (!(path = resolve( dirfd, name ))) return -1;
    /* exFAT has no symlinks, so AT_SYMLINK_NOFOLLOW changes nothing */
    ret = stat( path, st );
    free( path );
    return ret;
}

/* consumes the fd, as POSIX says */
DIR *fdopendir( int fd )
{
    char *path = dirfd_path( fd );
    DIR *dir;

    if (!path) return NULL;
    if ((dir = opendir( path ))) horizon_dirfd_close( fd );
    free( path );
    return dir;
}

/* the cwd is process-wide, shared with the wineserver thread */
int fchdir( int fd )
{
    char *path = dirfd_path( fd );
    int ret;

    if (!path) return -1;
    ret = chdir( path );
    free( path );
    return ret;
}

/* one process: nothing to spawn or wait for */

int posix_spawn( pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                 const posix_spawnattr_t *attr, char *const argv[], char *const envp[] )
{
    (void)pid; (void)path; (void)actions; (void)attr; (void)argv; (void)envp;
    return ENOSYS;
}

pid_t waitpid( pid_t pid, int *status, int options )
{
    (void)pid; (void)status; (void)options;
    errno = ENOSYS;
    return -1;
}

pid_t setsid(void)
{
    errno = ENOSYS;
    return -1;
}
