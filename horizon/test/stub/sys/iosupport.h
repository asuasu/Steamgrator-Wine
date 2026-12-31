/* host stand-in for libsysbase's header, for share_test.c */
#pragma once
#include <stddef.h>
#include <sys/stat.h>
struct _reent { int _errno; };
extern __thread struct _reent stub_reent;
#define _REENT (&stub_reent)
typedef struct
{
    size_t structSize;
    int (*open_r)( struct _reent *, void *, const char *, int, int );
    int (*close_r)( struct _reent *, void * );
    int (*fstat_r)( struct _reent *, void *, struct stat * );
    int (*stat_r)( struct _reent *, const char *, struct stat * );
    int (*lstat_r)( struct _reent *, const char *, struct stat * );
    int (*ftruncate_r)( struct _reent *, void *, long long );
    int (*mkdir_r)( struct _reent *, const char *, int );
    int (*rmdir_r)( struct _reent *, const char * );
    int (*unlink_r)( struct _reent *, const char * );
    int (*rename_r)( struct _reent *, const char *, const char * );
} devoptab_t;
const devoptab_t *GetDeviceOpTab( const char * );
int AddDevice( const devoptab_t * );
