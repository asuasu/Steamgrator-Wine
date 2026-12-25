/* Host stand-in for libsysbase's sys/iosupport.h: what horizon_ident.c uses (share_test.c). */
#pragma once
#include <stddef.h>
#include <sys/stat.h>
struct _reent { int _errno; };
typedef struct
{
    size_t structSize;
    int (*open_r)( struct _reent *, void *, const char *, int, int );
    int (*close_r)( struct _reent *, void * );
    int (*fstat_r)( struct _reent *, void *, struct stat * );
    int (*stat_r)( struct _reent *, const char *, struct stat * );
    int (*lstat_r)( struct _reent *, const char *, struct stat * );
    int (*ftruncate_r)( struct _reent *, void *, long long );
} devoptab_t;
const devoptab_t *GetDeviceOpTab( const char * );
int AddDevice( const devoptab_t * );
