/* Host test of horizon_modules.c under the C: device (Linux, gcc), from the superproject:
 *   gcc -Wall -g -fsanitize=undefined -Ihorizon/test -o /tmp/m horizon/test/modules_test.c && /tmp/m */
#define _GNU_SOURCE
#define HORIZON_MODULES_TEST
#include "../src/horizon_modules.c"
#define rewrite dos_rewrite
#include "../src/horizon_dosdev.c"
#undef fopen
#undef getcwd
#include <assert.h>
#include <unistd.h>

#define P "/steamgrator/prefix"
#define C P "/dosdevices/c:"
#define M "/steamgrator/wine/modules"
static char sd[] = "/tmp/modulesXXXXXX";
static struct _reent R = { .deviceData = sd }, *r = &R;
static const devoptab_t *devs[8];
static int ndevs, stats;

/* cwd is the prefix, as in the wineserver */
static const char *host( const char *p )
{
    static char b[2][4096];
    static int i;
    i ^= 1;
    if (!strncmp( p, "sdmc:", 5 )) p += 5;
    snprintf( b[i], sizeof(b[i]), "%s%s%s", sd, p[0] == '/' ? "" : P "/", p );
    return b[i];
}
/* libnx takes the card from r->deviceData, newlib sets it before each call */
#define RET(x) do { assert( r->deviceData == sd ); long v_ = (x); if (v_ < 0) r->_errno = errno; return v_; } while (0)
static int s_open( struct _reent *r, void *f, const char *p, int fl, int m ) { RET( *(int *)f = open( host( p ), fl, m ) ); }
static int s_close( struct _reent *r, void *f ) { RET( close( *(int *)f ) ); }
static ssize_t s_write( struct _reent *r, void *f, const char *b, size_t n ) { RET( write( *(int *)f, b, n ) ); }
static ssize_t s_read( struct _reent *r, void *f, char *b, size_t n ) { RET( read( *(int *)f, b, n ) ); }
static int s_stat( struct _reent *r, const char *p, struct stat *st ) { stats++; RET( stat( host( p ), st ) ); }
static int s_unlink( struct _reent *r, const char *p ) { RET( unlink( host( p ) ) ); }
static int s_rmdir( struct _reent *r, const char *p ) { RET( rmdir( host( p ) ) ); }
static int s_rename( struct _reent *r, const char *a, const char *b ) { RET( rename( host( a ), host( b ) ) ); }
static int s_mkdir( struct _reent *r, const char *p, int m ) { RET( mkdir( host( p ), m ) ); }
static int s_utimes( struct _reent *r, const char *p, const struct timeval t[2] ) { RET( utimes( host( p ), t ) ); }
static DIR_ITER *s_diropen( struct _reent *r, DIR_ITER *it, const char *p )
{
    assert( r->deviceData == sd );
    DIR *d = opendir( host( p ) );
    if (!d) { r->_errno = errno; return NULL; }
    *(DIR **)it->dirStruct = d;
    return it;
}
static int s_dirreset( struct _reent *r, DIR_ITER *it ) { rewinddir( *(DIR **)it->dirStruct ); return 0; }
static int s_dirnext( struct _reent *r, DIR_ITER *it, char *name, struct stat *st )
{
    struct dirent *e;
    while ((e = readdir( *(DIR **)it->dirStruct )) && e->d_name[0] == '.') ;
    if (!e) { r->_errno = ENOENT; return -1; }
    strcpy( name, e->d_name );
    memset( st, 0, sizeof(*st) );  /* like libnx, never checks for NULL */
    return 0;
}
static int s_dirclose( struct _reent *r, DIR_ITER *it ) { return closedir( *(DIR **)it->dirStruct ); }
static const devoptab_t sdcard = { .deviceData = sd, .name = "sdmc", .structSize = sizeof(int), .open_r = s_open, .close_r = s_close,
    .write_r = s_write, .read_r = s_read, .stat_r = s_stat, .unlink_r = s_unlink, .rename_r = s_rename, .mkdir_r = s_mkdir,
    .dirStateSize = sizeof(DIR *), .diropen_r = s_diropen, .dirreset_r = s_dirreset, .dirnext_r = s_dirnext,
    .dirclose_r = s_dirclose, .rmdir_r = s_rmdir, .utimes_r = s_utimes };
const devoptab_t *GetDeviceOpTab( const char *n ) { return &sdcard; }
int AddDevice( const devoptab_t *d ) { devs[ndevs++] = d; return 0; }

/* newlib: the text before the first ':' names the device */
static const devoptab_t *of( const char *p )
{
    size_t n = strcspn( p, ":" );
    for (int i = 0; i < ndevs; i++) if (strlen( devs[i]->name ) == n && !strncmp( devs[i]->name, p, n )) return devs[i];
    return &sdcard;
}
static void put( const char *p, const char *text )
{
    char cmd[4096];
    snprintf( cmd, sizeof(cmd), "mkdir -p \"$(dirname '%s')\" && printf %%s '%s' > '%s'", host( p ), text, host( p ) );
    assert( !system( cmd ) );
}
static const char *get( const char *p )
{
    static char b[256];
    int f, n;
    if (of( p )->open_r( r, &f, p, O_RDONLY, 0 ) == -1) return "none";
    n = of( p )->read_r( r, &f, b, 255 );
    b[n < 0 ? 0 : n] = 0;
    of( p )->close_r( r, &f );
    return b;
}
static int write_to( const char *p, int flags )
{
    int f;
    r->_errno = 0;
    if (of( p )->open_r( r, &f, p, flags, 0666 ) == -1) return r->_errno;
    of( p )->write_r( r, &f, "new", 3 );
    of( p )->close_r( r, &f );
    return 0;
}
static int is( const char *p, const char *want ) { return !strcmp( get( p ), want ); }
static int on_sd( const char *p ) { struct stat st; return !stat( host( p ), &st ); }
static int has( const char *p ) { struct stat st; return !of( p )->stat_r( r, p, &st ); }
static int cmp( const void *a, const void *b ) { return strcmp( a, b ); }
static const char *ls( const char *p )
{
    static char out[2048];
    char v[32][64], name[1024];
    const devoptab_t *d = of( p );
    DIR_ITER it = { 0, malloc( d->dirStateSize ) };
    struct stat st;
    int n = 0;
    out[0] = 0;
    if (!d->diropen_r( r, &it, p )) { free( it.dirStruct ); return "none"; }
    while (!d->dirnext_r( r, &it, name, NULL ? NULL : &st )) n++;
    assert( r->_errno == ENOENT );
    d->dirreset_r( r, &it );
    for (n = 0; !d->dirnext_r( r, &it, name, &st ); ) strcpy( v[n++], name );
    d->dirclose_r( r, &it );
    free( it.dirStruct );
    qsort( v, n, sizeof(*v), cmp );
    for (int i = 0; i < n; i++) strcat( strcat( out, i ? "," : "" ), v[i] );
    return out;
}
static void start( const char *modules )
{
    ndevs = 0;
    setenv( "SG_MODULES", modules, 1 );
    assert( !horizon_dosdevices_init( P ) );
}
#define ok(x) do { if (!(x)) { printf( "FAILED line %d: %s\n", __LINE__, #x ); return 1; } } while (0)
#define ERR(x) (r->_errno = 0, (x) == -1 ? r->_errno : 0)

int main(void)
{
    const devoptab_t *c;
    struct timeval t[2] = { { 0 } };
    char buf[128], cmd[64];

    assert( mkdtemp( sd ) );
    put( P "/drive_c/windows/system32/a.dll", "prefix a" );
    put( P "/drive_c/windows/system32/Both.dll", "prefix both" );
    put( P "/drive_c/game/save.txt", "save" );
    put( M "/one/module.txt", "" );
    put( M "/one/drive_c/windows/system32/both.dll", "one both" );
    put( M "/one/drive_c/windows/mono/mono-2.0/etc/m.config", "config" );
    put( M "/two/module.txt", "" );
    put( M "/two/drive_c/windows/system32/both.dll", "two both" );
    put( M "/two/drive_c/windows/system32/two.dll", "two" );
    put( M "/half/drive_c/windows/system32/half.dll", "half" );  /* no module.txt */

    /* no modules: the SD's own functions */
    start( "" );
    ok( of( C "/" )->dirStateSize == sdcard.dirStateSize && under[0] == &sdcard && of( C "/" )->read_r == s_read );
    ok( is( C "/windows/system32/a.dll", "prefix a" ) && !has( C "/windows/mono" ) );
    stats = 0;
    ok( is( C "/windows/system32/a.dll", "prefix a" ) && !stats );
    ok( !horizon_module_file( 0, "system.reg", buf, sizeof(buf) ) );
    ok( !horizon_module_listed( "nvapi" ) );
    setenv( "SG_MODULES", "mono,nvapi", 1 );
    ok( horizon_module_listed( "nvapi" ) && horizon_module_listed( "mono" ) && !horizon_module_listed( "nva" ) && !horizon_module_listed( "nvapi2" ) );
    unsetenv( "SG_MODULES" );
    start( "half,../one,ONE,none,one/../two,,aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" );
    ok( under[0] == &sdcard );
    puts( "ok: no modules, invalid ids and half installed ones change nothing" );

    start( "one,two" );
    c = of( C "/" );
    ok( !strcmp( horizon_module_file( 1, "system.reg", buf, sizeof(buf) ), "sdmc:" M "/two/system.reg" ) && !horizon_module_file( 2, "x", buf, sizeof(buf) ) );
    ok( is( C "/windows/system32/both.dll", "one both" ) && is( "dosdevices/c:/windows/system32/both.dll", "one both" ) );
    ok( is( C "/windows/system32/two.dll", "two" ) && is( C "/windows/system32/a.dll", "prefix a" ) && is( C "/game/save.txt", "save" ) );
    ok( is( C "/windows/mono/mono-2.0/etc/m.config", "config" ) && is( C "/windows/nope", "none" ) );
    ok( is( "sdmc:" P "/drive_c/windows/system32/Both.dll", "prefix both" ) );  /* Z: shows the real files */
    puts( "ok: reads, the first module wins" );
    ok( !strcmp( ls( C "/windows/system32" ), "a.dll,both.dll,two.dll" ) || !strcmp( ls( C "/windows/system32" ), "both.dll,a.dll,two.dll" ) );
    ok( !strcmp( ls( C "/windows" ), "mono,system32" ) && !strcmp( ls( C "" ), "game,windows" ) && !strcmp( ls( C "/" ), "game,windows" ) );
    ok( !strcmp( ls( C "/windows/mono/mono-2.0" ), "etc" ) && !strcmp( ls( C "/nope" ), "none" ) && !strcmp( ls( C "/game" ), "save.txt" ) );
    puts( "ok: listings are merged, without repeats" );

    /* the modules stay as they are */
    ok( write_to( C "/windows/system32/both.dll", O_WRONLY | O_CREAT | O_TRUNC ) == EACCES );
    ok( write_to( C "/windows/system32/both.dll", O_RDWR ) == EACCES );
    ok( write_to( C "/windows/system32/both.dll", O_RDWR | O_CREAT | O_EXCL ) == EEXIST );
    ok( ERR( c->unlink_r( r, C "/windows/system32/two.dll" ) ) == EACCES && ERR( c->rmdir_r( r, C "/windows/mono" ) ) == ENOTEMPTY );
    ok( ERR( c->rename_r( r, C "/windows/system32/two.dll", C "/x" ) ) == EACCES );
    ok( ERR( c->rename_r( r, C "/game/save.txt", C "/windows/system32/two.dll" ) ) == EACCES );
    ok( ERR( c->mkdir_r( r, C "/windows/mono", 0777 ) ) == EEXIST && ERR( c->utimes_r( r, C "/windows/system32/two.dll", t ) ) == EACCES );
    ok( is( M "/one/drive_c/windows/system32/both.dll", "one both" ) && is( M "/two/drive_c/windows/system32/two.dll", "two" ) );
    puts( "ok: modules are read only" );

    /* writes in a folder that only a module has */
    ok( !on_sd( P "/drive_c/windows/mono" ) );
    ok( !write_to( C "/windows/mono/mono-2.0/etc/new.txt", O_WRONLY | O_CREAT ) );
    ok( on_sd( P "/drive_c/windows/mono/mono-2.0/etc/new.txt" ) && !on_sd( M "/one/drive_c/windows/mono/mono-2.0/etc/new.txt" ) );
    ok( !strcmp( ls( C "/windows/mono/mono-2.0/etc" ), "m.config,new.txt" ) );
    ok( write_to( C "/nope/new.txt", O_WRONLY | O_CREAT ) == ENOENT && !on_sd( P "/drive_c/nope" ) );
    put( M "/two/drive_c/deep/er/f", "f" );
    ok( !c->mkdir_r( r, C "/deep/er/dir", 0777 ) && on_sd( P "/drive_c/deep/er/dir" ) );
    put( M "/two/drive_c/moved/f", "f" );
    ok( !c->rename_r( r, C "/game/save.txt", C "/moved/save.txt" ) && on_sd( P "/drive_c/moved/save.txt" ) );
    ok( !c->unlink_r( r, C "/moved/save.txt" ) && !on_sd( P "/drive_c/moved/save.txt" ) );
    puts( "ok: writes go to the prefix" );

    ok( has( C "/windows/.." ) == !system( "true" ) && !relative( "drive_c/windows/../x" ) && relative( "drive_c/a..b/..c" ) );
    ok( !relative( "sdmc:" P "/drive_cx/a" ) && !relative( "drive_cx" ) && !relative( "sdmc:/other" ) );
    puts( "ok: \"..\" goes to the SD as before" );

    snprintf( cmd, sizeof(cmd), "rm -r %s", sd );
    return system( cmd );
}
