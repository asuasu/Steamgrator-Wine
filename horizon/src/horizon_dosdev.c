/* exFAT has no symlinks, so dosdevices/c: and z: are devices that call sdmc. Build without -include
 * horizon.h. */
#define _GNU_SOURCE  /* asprintf */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HORIZON_MODULES_TEST
#include "remote_stub.h"
#else
#include <sys/iosupport.h>
#endif

enum { DOS_C, DOS_Z, DOS_C_REL, DOS_COUNT };

static devoptab_t dev[DOS_COUNT];
static char dev_name[DOS_COUNT][512];
static char dev_target[DOS_COUNT][512];
static const devoptab_t *under[DOS_COUNT];

extern const devoptab_t *horizon_modules_overlay( const devoptab_t *sd, const char *target );  /* horizon_modules.c */

static char *rewrite( int i, const char *path )
{
    size_t n = strlen( dev_name[i] );
    char *ret;

    if (strncmp( path, dev_name[i], n ) || path[n] != ':') return (char *)path;
    path += n + 1;
    if (asprintf( &ret, "%s%s", dev_target[i], (i == DOS_Z && !*path) ? "/" : path ) < 0) return NULL;
    return ret;
}

static void done( const char *orig, char *p ) { if (p != orig) free( p ); }

/* one set per device: the index is fixed at compile time */
#define WRAP(I) \
static int open_##I( struct _reent *r, void *fs, const char *path, int flags, int mode ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->open_r( r, fs, p, flags, mode ); done( path, p ); return ret; } \
static int stat_##I( struct _reent *r, const char *path, struct stat *st ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->stat_r( r, p, st ); done( path, p ); return ret; } \
static int lstat_##I( struct _reent *r, const char *path, struct stat *st ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = (under[I]->lstat_r ? under[I]->lstat_r : under[I]->stat_r)( r, p, st ); done( path, p ); return ret; } \
static int unlink_##I( struct _reent *r, const char *path ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->unlink_r( r, p ); done( path, p ); return ret; } \
static int chdir_##I( struct _reent *r, const char *path ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->chdir_r( r, p ); done( path, p ); return ret; } \
static int rename_##I( struct _reent *r, const char *a, const char *b ) \
{ char *p = rewrite( I, a ), *q = rewrite( I, b ); int ret = -1; \
  if (!p || !q) r->_errno = ENOMEM; else ret = under[I]->rename_r( r, p, q ); \
  if (p) done( a, p ); \
  if (q) done( b, q ); \
  return ret; } \
static int mkdir_##I( struct _reent *r, const char *path, int mode ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->mkdir_r( r, p, mode ); done( path, p ); return ret; } \
static DIR_ITER *diropen_##I( struct _reent *r, DIR_ITER *ds, const char *path ) \
{ char *p = rewrite( I, path ); DIR_ITER *ret; if (!p) { r->_errno = ENOMEM; return NULL; } \
  ret = under[I]->diropen_r( r, ds, p ); done( path, p ); return ret; } \
static int statvfs_##I( struct _reent *r, const char *path, struct statvfs *buf ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->statvfs_r( r, p, buf ); done( path, p ); return ret; } \
static int rmdir_##I( struct _reent *r, const char *path ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = (under[I]->rmdir_r ? under[I]->rmdir_r : under[I]->unlink_r)( r, p ); done( path, p ); return ret; } \
static int utimes_##I( struct _reent *r, const char *path, const struct timeval t[2] ) \
{ char *p = rewrite( I, path ); int ret; if (!p) { r->_errno = ENOMEM; return -1; } \
  ret = under[I]->utimes_r( r, p, t ); done( path, p ); return ret; }

WRAP(0)
WRAP(1)
WRAP(2)

#define SET(I) \
    dev[I].open_r = open_##I; dev[I].stat_r = stat_##I; dev[I].lstat_r = lstat_##I; \
    dev[I].unlink_r = unlink_##I; dev[I].chdir_r = under[I]->chdir_r ? chdir_##I : NULL; \
    dev[I].rename_r = rename_##I; dev[I].mkdir_r = mkdir_##I; dev[I].diropen_r = diropen_##I; \
    dev[I].statvfs_r = under[I]->statvfs_r ? statvfs_##I : NULL; dev[I].rmdir_r = rmdir_##I; \
    dev[I].utimes_r = under[I]->utimes_r ? utimes_##I : NULL; \
    dev[I].link_r = NULL; dev[I].chmod_r = NULL; dev[I].pathconf_r = NULL; \
    dev[I].symlink_r = NULL; dev[I].readlink_r = NULL;

/* prefix: absolute, no trailing '/'. 0, or -1. */
int horizon_dosdevices_init( const char *prefix )
{
    const devoptab_t *sdmc;
    int i;

    if (!prefix || prefix[0] != '/' || !(sdmc = GetDeviceOpTab( "sdmc" ))) return -1;
    snprintf( dev_name[DOS_C], sizeof(dev_name[0]), "%s/dosdevices/c", prefix );
    snprintf( dev_name[DOS_Z], sizeof(dev_name[0]), "%s/dosdevices/z", prefix );
    snprintf( dev_name[DOS_C_REL], sizeof(dev_name[0]), "dosdevices/c" );
    snprintf( dev_target[DOS_C], sizeof(dev_target[0]), "sdmc:%s/drive_c", prefix );
    snprintf( dev_target[DOS_Z], sizeof(dev_target[0]), "sdmc:" );
    snprintf( dev_target[DOS_C_REL], sizeof(dev_target[0]), "drive_c" );
    under[DOS_C] = under[DOS_C_REL] = horizon_modules_overlay( sdmc, dev_target[DOS_C] );
    under[DOS_Z] = sdmc;
    for (i = 0; i < DOS_COUNT; i++)
    {
        dev[i] = *under[i];  /* same file/dir state sizes and file ops */
        dev[i].name = dev_name[i];
    }
    SET(0)
    SET(1)
    SET(2)
    for (i = 0; i < DOS_COUNT; i++)
        if (AddDevice( &dev[i] ) < 0) return -1;
    return 0;
}
