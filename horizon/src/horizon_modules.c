/* Shows the drive_c of each optional module inside C:, see modules/recipes.ini. Module files are read only
 * and win over the prefix. Build without -include horizon.h. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/time.h>
#ifdef HORIZON_MODULES_TEST
#include "remote_stub.h"
#else
#include <sys/iosupport.h>
#endif

#define MODULES_DIR "sdmc:/steamgrator/wine/modules"
#define MODULES_MAX 16
#define PATH_CAP    1024

static char ids[MODULES_MAX][33];
static unsigned count;
static const devoptab_t *base;
static devoptab_t overlay;
static char root[600];  /* sdmc:<prefix>/drive_c */

/* libnx takes the SD card from deviceData, newlib only sets it in its own _reent */
#define SD_REENT { .deviceData = base->deviceData }

/* NULL past the last module */
const char *horizon_module_file( unsigned i, const char *name, char *buf, size_t size )
{
    if (i >= count) return NULL;
    snprintf( buf, size, MODULES_DIR "/%s/%s", ids[i], name );
    return buf;
}

/* Whether the app turned it on, also before the modules are loaded. */
int horizon_module_listed( const char *id )
{
    const char *p = getenv( "SG_MODULES" );
    size_t n = strlen( id );
    for (; p && *p; p += strcspn( p, "," ), p += *p == ',')
        if (strcspn( p, "," ) == n && !memcmp( p, id, n )) return 1;
    return 0;
}

static void load_ids(void)
{
    const char *p = getenv( "SG_MODULES" );
    struct _reent r = SD_REENT;
    struct stat st;
    char path[128];

    count = 0;
    for (; p && *p; p += *p == ',')
    {
        size_t n = strcspn( p, "," );
        if (n && n < sizeof(ids[0]) && strspn( p, "abcdefghijklmnopqrstuvwxyz0123456789_-" ) >= n && count < MODULES_MAX)
        {
            memcpy( ids[count], p, n );
            ids[count][n] = 0;
            snprintf( path, sizeof(path), MODULES_DIR "/%s/module.txt", ids[count] );
            if (!base->stat_r( &r, path, &st ))
            {
                fprintf( stderr, "nro: module %s\n", ids[count] );
                count++;
            }
            else fprintf( stderr, "nro: module %s is not installed\n", ids[count] );
        }
        p += n;
    }
}

/* "" or "/dir/file", NULL when the path isn't for the modules */
static const char *relative( const char *path )
{
    size_t n = strlen( root );
    const char *rel, *p;

    if (!strncasecmp( path, root, n )) rel = path + n;
    else if (!strncmp( path, "drive_c", 7 )) rel = path + 7;
    else return NULL;
    if (*rel && *rel != '/') return NULL;
    /* ntdll expects the SD's own answer for "dir/.." */
    for (p = rel; (p = strstr( p, "/.." )); p += 3) if (!p[3] || p[3] == '/') return NULL;
    return rel;
}

/* in: the module's path. Keeps errno */
static int find( const char *path, char in[PATH_CAP], struct stat *st )
{
    const char *rel = relative( path );
    struct _reent r = SD_REENT;
    unsigned i;

    if (!rel) return 0;
    for (i = 0; i < count; i++)
        if (snprintf( in, PATH_CAP, MODULES_DIR "/%s/drive_c%s", ids[i], rel ) < PATH_CAP && !base->stat_r( &r, in, st )) return 1;
    return 0;
}

static int fail( struct _reent *r, int err ) { r->_errno = err; return -1; }

static int refuse( struct _reent *r, const char *what, const char *path )
{
    static int logged;
    if (logged < 20)
    {
        logged++;
        fprintf( stderr, "nro: modules are read only: %s %s\n", what, path );
    }
    return fail( r, EACCES );
}

/* Makes the folder in the prefix too, so a file can go there. */
static int make_parents( const char *path )
{
    const char *rel = relative( path ), *last = strrchr( path, '/' );
    char dir[PATH_CAP], in[PATH_CAP], *p;
    struct _reent r = SD_REENT;
    struct stat st;

    if (!rel || !last || last < rel || (size_t)(last - path) >= sizeof(dir)) return 0;
    memcpy( dir, path, last - path );
    dir[last - path] = 0;
    if (!find( dir, in, &st ) || !S_ISDIR(st.st_mode)) return 0;
    for (p = dir + (rel - path); *p; )
    {
        for (p++; *p && *p != '/'; p++) ;
        char c = *p;
        *p = 0;
        base->mkdir_r( &r, dir, 0777 );
        *p = c;
    }
    return !base->stat_r( &r, dir, &st );
}

static int m_open( struct _reent *r, void *fs, const char *path, int flags, int mode )
{
    char in[PATH_CAP];
    struct stat st;
    int ret;

    if (find( path, in, &st ))
    {
        if ((flags & (O_CREAT | O_EXCL)) == (O_CREAT | O_EXCL)) return fail( r, EEXIST );
        if (!S_ISDIR(st.st_mode) && ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC))) return refuse( r, "open", path );
        return base->open_r( r, fs, in, flags & ~O_CREAT, mode );
    }
    ret = base->open_r( r, fs, path, flags, mode );
    if (ret == -1 && r->_errno == ENOENT && (flags & O_CREAT) && make_parents( path )) ret = base->open_r( r, fs, path, flags, mode );
    return ret;
}

static int m_stat( struct _reent *r, const char *path, struct stat *st )
{
    char in[PATH_CAP];
    return find( path, in, st ) ? 0 : base->stat_r( r, path, st );
}

static int m_lstat( struct _reent *r, const char *path, struct stat *st )
{
    char in[PATH_CAP];
    return find( path, in, st ) ? 0 : (base->lstat_r ? base->lstat_r : base->stat_r)( r, path, st );
}

static int m_unlink( struct _reent *r, const char *path )
{
    char in[PATH_CAP];
    struct stat st;
    return find( path, in, &st ) ? refuse( r, "delete", path ) : base->unlink_r( r, path );
}

static int m_rmdir( struct _reent *r, const char *path )
{
    char in[PATH_CAP];
    struct stat st;
    if (find( path, in, &st )) return fail( r, S_ISDIR(st.st_mode) ? ENOTEMPTY : ENOTDIR );
    return (base->rmdir_r ? base->rmdir_r : base->unlink_r)( r, path );
}

static int m_rename( struct _reent *r, const char *from, const char *to )
{
    char in[PATH_CAP];
    struct stat st;
    int ret;

    if (find( from, in, &st )) return refuse( r, "rename", from );
    if (find( to, in, &st )) return refuse( r, "rename to", to );
    ret = base->rename_r( r, from, to );
    if (ret == -1 && r->_errno == ENOENT && !base->stat_r( r, from, &st ) && make_parents( to )) ret = base->rename_r( r, from, to );
    return ret;
}

static int m_mkdir( struct _reent *r, const char *path, int mode )
{
    char in[PATH_CAP];
    struct stat st;
    int ret;

    if (find( path, in, &st )) return fail( r, EEXIST );
    ret = base->mkdir_r( r, path, mode );
    if (ret == -1 && r->_errno == ENOENT && make_parents( path )) ret = base->mkdir_r( r, path, mode );
    return ret;
}

static int m_utimes( struct _reent *r, const char *path, const struct timeval t[2] )
{
    char in[PATH_CAP];
    struct stat st;
    return find( path, in, &st ) ? refuse( r, "touch", path ) : base->utimes_r( r, path, t );
}

/* the modules' entries first, then the prefix's that no module has */
struct entry { struct entry *next; struct stat st; char name[]; };
struct dir
{
    struct entry *first, *at;
    int on_sd;
    DIR_ITER sd;
    uint64_t state[];
};

static int listed( const struct dir *d, const char *name )
{
    const struct entry *e;
    for (e = d->first; e; e = e->next) if (!strcasecmp( e->name, name )) return 1;
    return 0;
}

static void free_entries( struct dir *d )
{
    struct entry *e;
    while ((e = d->first))
    {
        d->first = e->next;
        free( e );
    }
}

/* 0 when out of memory */
static int add_module( struct dir *d, const char *path )
{
    DIR_ITER it = { d->sd.device, calloc( 1, base->dirStateSize ) };
    char name[PATH_CAP];
    struct _reent r = SD_REENT;
    struct stat st;
    struct entry *e;
    int ok = 1;

    if (!it.dirStruct) return 0;
    if (base->diropen_r( &r, &it, path ))
    {
        while (ok && !base->dirnext_r( &r, &it, name, &st ))
        {
            if (listed( d, name )) continue;
            if (!(e = malloc( sizeof(*e) + strlen( name ) + 1 ))) ok = 0;
            else
            {
                strcpy( e->name, name );
                e->st = st;
                e->next = d->first;
                d->first = e;
            }
        }
        base->dirclose_r( &r, &it );
    }
    free( it.dirStruct );
    return ok;
}

static DIR_ITER *m_diropen( struct _reent *r, DIR_ITER *it, const char *path )
{
    struct dir *d = it->dirStruct;
    const char *rel = relative( path );
    char in[PATH_CAP];
    struct _reent mr = SD_REENT;
    struct stat st;
    int any = 0;
    unsigned i;

    memset( d, 0, sizeof(*d) + base->dirStateSize );
    d->sd.device = it->device;
    d->sd.dirStruct = d->state;
    for (i = 0; rel && i < count; i++)
    {
        if (snprintf( in, sizeof(in), MODULES_DIR "/%s/drive_c%s", ids[i], rel ) >= (int)sizeof(in)) continue;
        if (base->stat_r( &mr, in, &st ) || !S_ISDIR(st.st_mode)) continue;
        any = 1;
        if (!add_module( d, in ))
        {
            free_entries( d );
            fail( r, ENOMEM );
            return NULL;
        }
    }
    d->at = d->first;
    d->on_sd = base->diropen_r( r, &d->sd, path ) != NULL;
    return any || d->on_sd ? it : NULL;
}

static int m_dirreset( struct _reent *r, DIR_ITER *it )
{
    struct dir *d = it->dirStruct;
    d->at = d->first;
    return d->on_sd ? base->dirreset_r( r, &d->sd ) : 0;
}

static int m_dirnext( struct _reent *r, DIR_ITER *it, char *name, struct stat *st )
{
    struct dir *d = it->dirStruct;
    struct stat unused;  /* libnx's fsdev_dirnext writes to it unasked */
    int ret;

    if (d->at)
    {
        strcpy( name, d->at->name );
        if (st) *st = d->at->st;
        d->at = d->at->next;
        return 0;
    }
    if (!d->on_sd) return fail( r, ENOENT );
    do ret = base->dirnext_r( r, &d->sd, name, st ? st : &unused );
    while (!ret && listed( d, name ));
    return ret;
}

static int m_dirclose( struct _reent *r, DIR_ITER *it )
{
    struct dir *d = it->dirStruct;
    free_entries( d );
    return d->on_sd ? base->dirclose_r( r, &d->sd ) : 0;
}

/* Just sd when there are no modules. target: sdmc:<prefix>/drive_c */
const devoptab_t *horizon_modules_overlay( const devoptab_t *sd, const char *target )
{
    base = sd;
    load_ids();
    if (!count) return sd;
    snprintf( root, sizeof(root), "%s", target );
    overlay = *sd;
    overlay.open_r = m_open; overlay.stat_r = m_stat; overlay.lstat_r = m_lstat; overlay.unlink_r = m_unlink;
    overlay.rmdir_r = m_rmdir; overlay.rename_r = m_rename; overlay.mkdir_r = m_mkdir;
    if (sd->utimes_r) overlay.utimes_r = m_utimes;
    overlay.dirStateSize = sizeof(struct dir) + sd->dirStateSize;
    overlay.diropen_r = m_diropen; overlay.dirreset_r = m_dirreset; overlay.dirnext_r = m_dirnext; overlay.dirclose_r = m_dirclose;
    return &overlay;
}
