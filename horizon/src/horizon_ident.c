/* horizon_ident.c: file identity (st_dev, st_ino) on the SD card.
 *
 * libnx's fs device leaves st_dev and st_ino 0 for every file. Wine identifies files by that pair:
 * find_drive_nt_root maps a Unix path to a drive letter by comparing the pair of each parent
 * directory with the drive roots (every directory would be A:, whose absent entry is 0/0), the
 * wineserver keys its inode objects (sharing, locks) by it, and ntdll's loader takes two files with
 * one pair for one module. So the "sdmc" device is replaced by a copy whose stat/lstat/fstat fill
 * the pair from the file's canonical path: absolute, without "sdmc:", "." and "..", lowercase (exFAT
 * is case-insensitive). newlib's dev_t and ino_t are 16 bits each: a 31-bit part of a FNV-1a hash
 * is split across both. dev_t is signed (short) and the wineserver hashes it with %, so st_dev is
 * kept in 1..0x7fff: a negative one indexed device_hash out of bounds (data abort in get_device).
 *
 * shortcut: identity follows the path, so a renamed file gets a new one, and two paths may collide
 * (32 bits); upgrade to a path->id table if a game renames open files or a collision shows up.
 *
 * The same device also lets one file be open more than once while somebody writes to it. Horizon's FS
 * gives a file open for writing to nobody else: every other open, and libnx's stat (which opens the file
 * for its size), fails with EIO. Windows programs do that all the time: Unity 2018 opens output_log.txt
 * twice (stdout and stderr), and with the second open refused it went on with a closed stdout and died in
 * the CRT's invalid parameter handler (AKIBA'S TRIP). See "shared opens" below.
 * Compiled WITHOUT -include horizon.h. */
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

/* path as "/lower/case", without "sdmc:", "." and ".."; not terminated: returns the length */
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

/* 32-bit identity of a path (relative paths are taken from cwd, both may carry "sdmc:") */
uint32_t horizon_path_identity( const char *path, const char *cwd )
{
    char buf[CANON_MAX];
    return canonical_hash( buf, canonical_path( path, cwd, buf ) );
}

/* st_dev from an identity: positive as a signed 16-bit dev_t, never 0 */
static unsigned int identity_dev( uint32_t id )
{
    unsigned int dev = (id >> 16) & 0x7fff;
    return dev ? dev : 1;
}

#ifndef HORIZON_IDENT_TEST
#include <sys/iosupport.h>

static void set_identity( struct stat *st, uint32_t id )
{
    st->st_dev = (dev_t)identity_dev( id );
    st->st_ino = (ino_t)(id & 0xffff);
}

static devoptab_t sdmc_ident;
static const devoptab_t *sdmc_orig;
static size_t id_offset;  /* our uint32_t identity sits after sdmc's own file struct */

static uint32_t identity( const char *path )
{
    char cwd[1024];
    return horizon_path_identity( path, getcwd( cwd, sizeof(cwd) ) );
}

/* ---- shared opens. Each file open for writing is in this list with a copy of libnx's file struct
 * (fs_dev.c fsdev_file_t: the FsFile session, the open flags, the position, the timestamps). Another open
 * of the same path gets the same session in a struct of its own, so with its own position and access;
 * the session closes with the last of them. The real open asks for reading and writing, whatever the
 * first one wanted, so that any later access can use it; each struct's flags still hold its own access.
 * shortcut: a file open only for reading, then opened for writing, is still refused by the FS (logged);
 * upgrade by reopening the readers' sessions if a game needs it. */
#define FSDEV_SIZE   0x40   /* the layout checked below */
#define FSDEV_FLAGS  0x10
#define FSDEV_OFFSET 0x18
#define FSDEV_FLAGS_KEPT (O_ACCMODE | O_APPEND | O_SYNC)  /* what libnx keeps of the open flags */

struct shared_file
{
    struct shared_file *next;
    int refs;
    size_t len;
    char *path;                    /* canonical */
    _Alignas(8) char fs[FSDEV_SIZE];
};
static struct shared_file *shared_files;
static pthread_mutex_t shared_lock = PTHREAD_MUTEX_INITIALIZER;
static int shared_ok;              /* the file struct is the one known here */

static int *fs_flags( void *fs ) { return (int *)((char *)fs + FSDEV_FLAGS); }

/* lock held */
static struct shared_file *shared_find( const char *path, size_t len )
{
    struct shared_file *s;
    for (s = shared_files; s; s = s->next)
        if (s->len == len && !memcmp( s->path, path, len )) return s;
    return NULL;
}

/* lock held: a new file struct on an open session */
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

/* lock held: remember a file just opened for writing (without memory it only can't be shared) */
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
        if (memcmp( s->fs, fs, FSDEV_FLAGS )) continue;  /* another session */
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
    ret = sdmc_orig->close_r( r, fs );  /* under the lock: an open waiting for it finds the file free */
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
    int ret = fn( r, path, st );
    if (ret && shared_ok && r->_errno == EIO)  /* open for writing: ask the open file */
    {
        char cwd[1024], canon[CANON_MAX];
        size_t len = canonical_path( path, getcwd( cwd, sizeof(cwd) ), canon );
        struct shared_file *s;

        pthread_mutex_lock( &shared_lock );
        if ((s = shared_find( canon, len ))) ret = sdmc_orig->fstat_r( r, s->fs, st );
        else ret = fn( r, path, st );
        pthread_mutex_unlock( &shared_lock );
    }
    if (!ret) set_identity( st, identity( path ) );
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

/* Replace "sdmc" (AddDevice replaces a device of the same name in place, so it stays the default
 * device). 0, or -1. Call before anything copies the sdmc devoptab (horizon_dosdevices_init). */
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
    return AddDevice( &sdmc_ident ) < 0 ? -1 : 0;
}
#endif
