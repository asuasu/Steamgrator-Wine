/* libnx gives no file ids and Wine needs them, so hash the path. Also lets a file be open twice while
 * written. Build without -include horizon.h. */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>

#define CANON_MAX 1024

/* lowercase, no "sdmc:", "." or ".."; returns the length, not terminated */
static size_t canonical_path( const char *path, const char *cwd, char buf[CANON_MAX] )
{
    const char *src[2], *p;
    size_t len = 0, i, n, count = 0;

    if (path[0] != '/' && strncmp( path, "sdmc:", 5 ) && cwd) src[count++] = cwd;  /* relative */
    src[count++] = path;
    for (i = 0; i < count; i++)
    {
        p = src[i];
        if (!strncmp( p, "sdmc:", 5 )) p += 5;
        while (*p)
        {
            while (*p == '/') p++;
            for (n = 0; p[n] && p[n] != '/'; n++) ;
            if (!n) break;
            if (n == 1 && p[0] == '.') ;
            else if (n == 2 && p[0] == '.' && p[1] == '.')
            {
                while (len && buf[len - 1] != '/') len--;
                if (len) len--;
            }
            else if (len + n + 1 < CANON_MAX)
            {
                buf[len++] = '/';
                for (size_t k = 0; k < n; k++) buf[len++] = tolower( (unsigned char)p[k] );
            }
            p += n;
        }
    }
    if (!len) buf[len++] = '/';
    return len;
}

static uint32_t canonical_hash( const char *buf, size_t len )
{
    uint32_t h = 2166136261u;
    size_t i;
    for (i = 0; i < len; i++) { h ^= (unsigned char)buf[i]; h *= 16777619u; }
    return h;
}

/* relative paths are taken from cwd; both may carry "sdmc:" */
uint32_t horizon_path_identity( const char *path, const char *cwd )
{
    char buf[CANON_MAX];
    return canonical_hash( buf, canonical_path( path, cwd, buf ) );
}

/* dev_t is signed 16-bit and the server uses %, so keep it positive */
static unsigned int identity_dev( uint32_t id )
{
    unsigned int dev = (id >> 16) & 0x7fff;
    return dev ? dev : 1;
}

#ifndef HORIZON_IDENT_TEST
#include <time.h>
#include <sys/iosupport.h>
#include "horizon_statcache.h"

static void set_identity( struct stat *st, uint32_t id )
{
    st->st_dev = (dev_t)identity_dev( id );
    st->st_ino = (ino_t)(id & 0xffff);
}

static devoptab_t sdmc_ident;
static const devoptab_t *sdmc_orig;
static size_t id_offset;  /* our uint32_t identity sits after sdmc's own file struct */

static struct stat folder_stat;

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static size_t canonical( const char *path, char canon[CANON_MAX] )
{
    char cwd[1024];
    if (path[0] == '/' || !strncmp( path, "sdmc:", 5 )) return canonical_path( path, NULL, canon );
    return canonical_path( path, getcwd( cwd, sizeof(cwd) ), canon );
}

static void path_changed( const char *path )
{
    char canon[CANON_MAX];
    size_t len = canonical( path, canon );
    statcache_changed( canon, len, canonical_hash( canon, len ) );
}

/* Everyone who opens a file being written shares one session. TODO: open for reading, then for writing, is
 * still refused. */
#define FSDEV_SIZE   0x40   /* the layout checked below */
#define FSDEV_FLAGS  0x10
#define FSDEV_OFFSET 0x18
#define FSDEV_FLAGS_KEPT (O_ACCMODE | O_APPEND | O_SYNC)  /* what libnx keeps of the open flags */

struct shared_file
{
    struct shared_file *next;
    int refs;
    size_t len;
    char *path;
    _Alignas(8) char fs[FSDEV_SIZE];
};
static struct shared_file *shared_files;
static pthread_mutex_t shared_lock = PTHREAD_MUTEX_INITIALIZER;
static int shared_ok;              /* the file struct is the one known here */

static int *fs_flags( void *fs ) { return (int *)((char *)fs + FSDEV_FLAGS); }

/* needs lock */
static struct shared_file *shared_find( const char *path, size_t len )
{
    struct shared_file *s;
    for (s = shared_files; s; s = s->next)
        if (s->len == len && !memcmp( s->path, path, len )) return s;
    return NULL;
}

/* needs the lock */
static int shared_open( struct _reent *r, struct shared_file *s, void *fs, int flags )
{
    static int told;

    if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) { r->_errno = EEXIST; return -1; }
    memcpy( fs, s->fs, FSDEV_SIZE );
    *fs_flags( fs ) = flags & FSDEV_FLAGS_KEPT;
    *(uint64_t *)((char *)fs + FSDEV_OFFSET) = 0;
    if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY && sdmc_orig->ftruncate_r( r, fs, 0 )) return -1;
    s->refs++;
    if (told < 8)
    {
        told++;
        fprintf( stderr, "horizon_ident: %.*s open again while open for writing: shared (%d opens)\n",
                 (int)s->len, s->path, s->refs );
    }
    return 0;
}

/* needs the lock; out of memory only means it can't be shared */
static void shared_add( const char *path, size_t len, const void *fs )
{
    struct shared_file *s = malloc( sizeof(*s) );

    if (!s) return;
    if (!(s->path = malloc( len ))) { free( s ); return; }
    memcpy( s->path, path, len );
    memcpy( s->fs, fs, FSDEV_SIZE );
    s->len = len;
    s->refs = 1;
    s->next = shared_files;
    shared_files = s;
}

static int ident_open( struct _reent *r, void *fs, const char *path, int flags, int mode )
{
    char cwd[1024], canon[CANON_MAX];
    size_t len = canonical_path( path, getcwd( cwd, sizeof(cwd) ), canon );
    int writing = (flags & O_ACCMODE) != O_RDONLY, ret = -1;
    struct shared_file *s;

    if (!shared_ok || !writing) ret = sdmc_orig->open_r( r, fs, path, flags, mode );
    if (ret == -1 && shared_ok && (writing || r->_errno == EIO))
    {
        pthread_mutex_lock( &shared_lock );
        if ((s = shared_find( canon, len ))) ret = shared_open( r, s, fs, flags );
        else if (!writing) ret = sdmc_orig->open_r( r, fs, path, flags, mode );  /* the writer just closed it */
        else if ((ret = sdmc_orig->open_r( r, fs, path, (flags & ~O_ACCMODE) | O_RDWR, mode )) != -1)
        {
            *fs_flags( fs ) = flags & FSDEV_FLAGS_KEPT;
            shared_add( canon, len, fs );
        }
        else if (r->_errno == EIO)
        {
            static int told;
            if (told++ < 8) fprintf( stderr, "horizon_ident: %.*s: open for writing refused, already open for reading?\n",
                                     (int)len, canon );
            r->_errno = EIO;
        }
        pthread_mutex_unlock( &shared_lock );
    }
    if (flags & O_CREAT) statcache_changed( canon, len, canonical_hash( canon, len ) );
    if (ret != -1) *(uint32_t *)((char *)fs + id_offset) = canonical_hash( canon, len );
    return ret;
}

static int ident_close( struct _reent *r, void *fs )
{
    struct shared_file **p, *s;
    int ret;

    pthread_mutex_lock( &shared_lock );
    for (p = &shared_files; (s = *p); p = &s->next)
    {
        if (memcmp( s->fs, fs, FSDEV_FLAGS )) continue;
        if (--s->refs)
        {
            pthread_mutex_unlock( &shared_lock );
            return 0;
        }
        *p = s->next;
        free( s->path );
        free( s );
        break;
    }
    ret = sdmc_orig->close_r( r, fs );  /* under the lock, so an open waiting for it finds the file free */
    pthread_mutex_unlock( &shared_lock );
    return ret;
}

static int ident_fstat( struct _reent *r, void *fs, struct stat *st )
{
    int ret = sdmc_orig->fstat_r( r, fs, st );
    if (!ret) set_identity( st, *(uint32_t *)((char *)fs + id_offset) );
    return ret;
}

static int stat_path( struct _reent *r, int (*fn)( struct _reent *, const char *, struct stat * ),
                      const char *path, struct stat *st )
{
    char canon[CANON_MAX];
    size_t len = canonical( path, canon );
    uint32_t id = canonical_hash( canon, len );
    uint64_t ticket, now = now_ms();
    int ret;

    switch (statcache_find( canon, len, id, now, &ticket ))
    {
    case STATCACHE_MISSING:
        r->_errno = ENOENT;
        return -1;
    case STATCACHE_FOLDER:
        *st = folder_stat;
        set_identity( st, id );
        return 0;
    default:
        break;
    }
    ret = fn( r, path, st );
    if (ret && r->_errno == ENOENT) statcache_store( canon, len, id, now, ticket, STATCACHE_MISSING );
    else if (!ret && st->st_mode == folder_stat.st_mode && S_ISDIR( st->st_mode ) &&
             st->st_size == folder_stat.st_size && st->st_mtime == folder_stat.st_mtime)
        statcache_store( canon, len, id, now, ticket, STATCACHE_FOLDER );
    if (ret && shared_ok && r->_errno == EIO)  /* open for writing: ask the open file */
    {
        struct shared_file *s;

        pthread_mutex_lock( &shared_lock );
        if ((s = shared_find( canon, len ))) ret = sdmc_orig->fstat_r( r, s->fs, st );
        else ret = fn( r, path, st );
        pthread_mutex_unlock( &shared_lock );
    }
    if (!ret) set_identity( st, id );
    return ret;
}

static int ident_stat( struct _reent *r, const char *path, struct stat *st )
{
    return stat_path( r, sdmc_orig->stat_r, path, st );
}

static int ident_lstat( struct _reent *r, const char *path, struct stat *st )
{
    return stat_path( r, sdmc_orig->lstat_r ? sdmc_orig->lstat_r : sdmc_orig->stat_r, path, st );
}

/* a failure may have done part of the work, so these don't look at the result */
static int ident_mkdir( struct _reent *r, const char *path, int mode )
{
    int ret = sdmc_orig->mkdir_r( r, path, mode );
    path_changed( path );
    return ret;
}

static int ident_rmdir( struct _reent *r, const char *path )
{
    int ret = sdmc_orig->rmdir_r( r, path );
    path_changed( path );
    return ret;
}

static int ident_unlink( struct _reent *r, const char *path )
{
    int ret = sdmc_orig->unlink_r( r, path );
    path_changed( path );
    return ret;
}

static int ident_rename( struct _reent *r, const char *from, const char *to )
{
    int ret = sdmc_orig->rename_r( r, from, to );
    statcache_changed( NULL, 0, 0 );
    return ret;
}

/* 0, or -1. Call before horizon_dosdevices_init */
int horizon_identity_init(void)
{
    if (!(sdmc_orig = GetDeviceOpTab( "sdmc" ))) return -1;
    if (sdmc_orig->open_r == ident_open) return 0;
    sdmc_ident = *sdmc_orig;
    id_offset = (sdmc_orig->structSize + 7) & ~(size_t)7;
    sdmc_ident.structSize = id_offset + sizeof(uint32_t);
    shared_ok = sdmc_orig->structSize == FSDEV_SIZE;
    if (!shared_ok) fprintf( stderr, "horizon_ident: libnx's file struct is %zu bytes, not %d: no shared opens\n",
                             sdmc_orig->structSize, FSDEV_SIZE );
    sdmc_ident.open_r = ident_open;
    sdmc_ident.close_r = ident_close;
    sdmc_ident.fstat_r = ident_fstat;
    sdmc_ident.stat_r = ident_stat;
    sdmc_ident.lstat_r = ident_lstat;
    sdmc_ident.mkdir_r = ident_mkdir;
    sdmc_ident.rmdir_r = ident_rmdir;
    sdmc_ident.unlink_r = ident_unlink;
    sdmc_ident.rename_r = ident_rename;
    /* folders have no times or sizes here, so they all look the same */
    if (sdmc_orig->stat_r( _REENT, "sdmc:/", &folder_stat )) memset( &folder_stat, 0, sizeof(folder_stat) );
    return AddDevice( &sdmc_ident ) < 0 ? -1 : 0;
}
#endif
