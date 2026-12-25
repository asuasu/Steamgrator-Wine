/* Host test of horizon_remote.c: remote_test.py makes the game, plays the PC and runs this. */
#define _GNU_SOURCE
#define HORIZON_REMOTE_TEST
#include "../src/horizon_remote.c"
#undef getcwd
#undef fopen
#define HORIZON_IDENT_TEST
#undef CANON_MAX
#include "../src/horizon_ident.c"
#include <assert.h>

#define G "/steamgrator/library/10/common/Jogo"
static struct _reent R, *r = &R;
static const char *sd;
static const devoptab_t *cur;
static char cwd_[1024] = "sdmc:/";
static _Atomic int notices, cleared, drawn, draws_ok = 1;

static const char *host( const char *p )
{
    static _Thread_local char b[2][4096];
    static _Thread_local int i;
    char tmp[4096];
    i ^= 1;
    if (!strncmp( p, "sdmc:", 5 )) p += 5;
    else if (p[0] != '/') { snprintf( tmp, sizeof(tmp), "%s/%s", cwd_ + 5, p ); p = tmp; }
    snprintf( b[i], sizeof(b[i]), "%s%s", sd, p );
    return b[i];
}
#define RET(x) do { long v_ = (x); if (v_ < 0) r->_errno = errno; return v_; } while (0)
struct sf { int fd; };
static int s_open( struct _reent *r, void *f, const char *p, int fl, int m ) { RET( ((struct sf *)f)->fd = open( host( p ), fl, m ) ); }
static int s_close( struct _reent *r, void *f ) { RET( close( ((struct sf *)f)->fd ) ); }
static ssize_t s_write( struct _reent *r, void *f, const char *b, size_t n ) { RET( write( ((struct sf *)f)->fd, b, n ) ); }
static ssize_t s_read( struct _reent *r, void *f, char *b, size_t n ) { RET( read( ((struct sf *)f)->fd, b, n ) ); }
static off_t s_seek( struct _reent *r, void *f, off_t o, int w ) { RET( lseek( ((struct sf *)f)->fd, o, w ) ); }
static int s_fstat( struct _reent *r, void *f, struct stat *st ) { RET( fstat( ((struct sf *)f)->fd, st ) ); }
static int s_stat( struct _reent *r, const char *p, struct stat *st ) { RET( stat( host( p ), st ) ); }
static int s_unlink( struct _reent *r, const char *p ) { RET( unlink( host( p ) ) ); }
static int s_rmdir( struct _reent *r, const char *p ) { RET( rmdir( host( p ) ) ); }
static int s_chdir( struct _reent *r, const char *p )
{
    struct stat st;
    if (stat( host( p ), &st )) { r->_errno = errno; return -1; }
    snprintf( cwd_, sizeof(cwd_), "sdmc:%s", p );
    return 0;
}
static int s_rename( struct _reent *r, const char *a, const char *b ) { RET( rename( host( a ), host( b ) ) ); }
static int s_mkdir( struct _reent *r, const char *p, int m ) { RET( mkdir( host( p ), m ) ); }
static int s_trunc( struct _reent *r, void *f, off_t n ) { RET( ftruncate( ((struct sf *)f)->fd, n ) ); }
static int s_utimes( struct _reent *r, const char *p, const struct timeval t[2] ) { RET( utimes( host( p ), t ) ); }
static DIR_ITER *s_diropen( struct _reent *r, DIR_ITER *it, const char *p )
{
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
    memset( st, 0, sizeof(*st) );  /* as libnx's fsdev_dirnext: it never checks for NULL */
    return 0;
}
static int s_dirclose( struct _reent *r, DIR_ITER *it ) { return closedir( *(DIR **)it->dirStruct ); }
static const devoptab_t sdcard = { "sdmc", sizeof(struct sf), s_open, s_close, s_write, s_read, s_seek, s_fstat, s_stat, s_unlink,
    s_chdir, s_rename, s_mkdir, sizeof(DIR *), s_diropen, s_dirreset, s_dirnext, s_dirclose, s_trunc, NULL, s_rmdir, s_stat, s_utimes };
const devoptab_t *GetDeviceOpTab( const char *n ) { return cur; }
int AddDevice( const devoptab_t *d ) { cur = d; return 0; }
static __handle handle;
__handle *__get_handle( int fd ) { return fd == 77 ? &handle : NULL; }
char *stub_getcwd( char *b, size_t n ) { snprintf( b, n, "%s", cwd_ ); return b; }
FILE *stub_fopen( const char *p, const char *m ) { return fopen( host( p ), m ); }
void horizon_video_notice( const uint32_t *px ) { if (px) notices++; else cleared++; }
uint32_t *horizon_notice_create( const char *a, const char *b, const char *c ) { return malloc( 4 ); }
static int draw( const uint32_t *px, int w, int h ) { drawn++; assert( !gpu_users ); return draws_ok; }

/* a file through the device */
struct h { void *fs; };
static struct h xopen( const char *p, int fl ) { struct h h = { malloc( 64 ) }; if (cur->open_r( r, h.fs, p, fl, 0666 ) == -1) { free( h.fs ); h.fs = NULL; } return h; }
static void xclose( struct h h ) { assert( !cur->close_r( r, h.fs ) ); free( h.fs ); }
static int slurp( const char *p, char *b, int cap )
{
    struct h h = xopen( p, O_RDONLY );
    int n = 0, k;
    if (!h.fs) return -1;
    while ((k = cur->read_r( r, h.fs, b + n, cap - n )) > 0) n += k;
    xclose( h );
    return k < 0 ? -2 : n;
}
static int is( const char *p, const char *want ) { char b[256]; int n = slurp( p, b, 255 ); b[n < 0 ? 0 : n] = 0; return n >= 0 && !strcmp( b, want ); }
static int exists( const char *p ) { struct stat st; return !cur->stat_r( r, p, &st ); }
static int on_host( const char *p ) { struct stat st; return !stat( host( p ), &st ); }
static int cmps( const void *a, const void *b ) { return strcmp( *(char **)a, *(char **)b ); }
static char *ls( const char *p )
{
    static char out[4096];
    char *state = calloc( 1, 64 ), name[1024], *v[64];
    DIR_ITER it = { 0, state };
    struct stat st;
    int n = 0, i, pass;
    if (!cur->diropen_r( r, &it, p )) { free( state ); return "none"; }
    for (pass = 0; pass < 2; pass++)
    {
        for (i = 0; i < n; i++) free( v[i] );
        for (n = 0; !cur->dirnext_r( r, &it, name, &st ); ) v[n++] = strdup( name );
        assert( cur->dirnext_r( r, &it, name, &st ) );
        if (!pass) cur->dirreset_r( r, &it );
    }
    qsort( v, n, sizeof(*v), cmps );
    for (out[0] = 0, i = 0; i < n; i++) { strcat( strcat( out, v[i] ), i < n - 1 ? "," : "" ); free( v[i] ); }
    cur->dirclose_r( r, &it );
    free( state );
    return out;
}
static unsigned char big_at( uint64_t i ) { return (i * 2654435761u) >> 13; }

static _Atomic int reader_ok, waiter_through, gpu_through;
static void *reader( void *arg )
{
    static char b[1000003];
    struct h h = xopen( G "/Data/big.pak", O_RDONLY );
    uint64_t off = 0, i;
    ssize_t k;
    unsigned seed = (uintptr_t)arg;
    (void)seed;
    while ((k = cur->read_r( r, h.fs, b, sizeof(b) )) > 0)
    {
        for (i = 0; i < (uint64_t)k; i++) if ((unsigned char)b[i] != big_at( off + i )) return NULL;
        off += k;
        nap( 60 );
    }
    reader_ok = !k && off == nodes[find_node( "/Data/big.pak" )].size;
    xclose( h );
    return NULL;
}
static void *waiter( void *arg ) { (void)arg; while (!lost) nap( 5 ); horizon_remote_wait(); waiter_through = 1; return NULL; }
static void *gpu( void *arg )
{
    int e;
    (void)arg;
    while (!gpu_closed) { e = horizon_remote_gpu_enter(); nap( 2 ); horizon_remote_gpu_leave( e ); nap( 1 ); }
    e = horizon_remote_gpu_enter();
    gpu_through = 1;
    horizon_remote_gpu_leave( e );
    return NULL;
}

static void overlay(void)
{
    char *b = malloc( 9 << 20 );
    struct stat st, st2;
    struct h h, h2;
    int i, n;

    assert( is( G "/game.exe", "MZgame" ) && is( "sdmc:" G "/DATA/a.TXT", "aaa" ) && is( G "/Data/Ação.txt", "utf8" ) && is( G "/empty.txt", "" ) );
    assert( is( "/steamgrator/library/10/./common//Jogo/Data/../game.exe", "MZgame" ) );
    assert( !exists( G "/nada" ) && r->_errno == ENOENT && !exists( G "/game.exe/x" ) && !exists( "/steamgrator/library/10/common/Jogo2/game.exe" ) );
    n = slurp( G "/Data/big.pak", b, 9 << 20 );
    assert( n == 5000001 );
    for (i = 0; i < n; i++) assert( (unsigned char)b[i] == big_at( i ) );
    assert( !cur->stat_r( r, G "/Data", &st ) && S_ISDIR( st.st_mode ) );
    assert( !cur->stat_r( r, G "/Data/big.pak", &st ) && st.st_size == 5000001 && S_ISREG( st.st_mode ) );
    h = xopen( G "/data/BIG.PAK", O_RDONLY );
    assert( !cur->fstat_r( r, h.fs, &st2 ) && st2.st_ino == st.st_ino && st2.st_dev == st.st_dev && st2.st_mtime == st.st_mtime );
    assert( cur->seek_r( r, h.fs, -5, SEEK_END ) == 4999996 && cur->read_r( r, h.fs, b, 100 ) == 5 && (unsigned char)b[0] == big_at( 4999996 ) );
    assert( cur->write_r( r, h.fs, "x", 1 ) == -1 && r->_errno == EBADF );
    handle.fileStruct = h.fs;
    assert( horizon_remote_pread( 77, b, 10, 131070 ) == 10 && (unsigned char)b[9] == big_at( 131079 ) );
    handle.fileStruct = b;
    assert( horizon_remote_pread( 77, b, 10, 0 ) == -2 && horizon_remote_pread( 5, b, 10, 0 ) == -2 );
    xclose( h );
    puts( "ok  reads: whole file, end, any case, pread" );

    assert( !strcmp( ls( G ), "Data,cfg,empty.txt,game.exe,vazia" ) && !strcmp( ls( G "/vazia" ), "" ) && !strcmp( ls( G "/nada" ), "none" ) );
    assert( !on_host( G "/Data" ) );

    h = xopen( G "/cfg/game.ini", O_RDWR );   /* open for writing, only read: nothing is copied */
    assert( cur->read_r( r, h.fs, b, 3 ) == 3 && !on_host( G "/cfg/game.ini" ) );
    assert( cur->write_r( r, h.fs, "XY", 2 ) == 2 && on_host( G "/cfg/game.ini" ) );
    assert( cur->seek_r( r, h.fs, 0, SEEK_CUR ) == 5 );
    xclose( h );
    assert( is( G "/cfg/game.ini", "valXY=1" ) && is( G "/CFG/other.ini", "o" ) );
    assert( !strcmp( ls( G "/cfg" ), "game.ini,other.ini" ) );
    h = xopen( G "/cfg/new/save.dat", O_WRONLY | O_CREAT );
    assert( !h.fs );                          /* no such folder */
    assert( cur->mkdir_r( r, G "/cfg", 0777 ) && r->_errno == EEXIST && !cur->mkdir_r( r, G "/vazia/s", 0777 ) );
    h = xopen( G "/vazia/s/save.dat", O_WRONLY | O_CREAT | O_EXCL );
    assert( h.fs && cur->write_r( r, h.fs, "save", 4 ) == 4 );
    xclose( h );
    h = xopen( G "/Data/novo.txt", O_WRONLY | O_CREAT );
    assert( h.fs );
    xclose( h );
    assert( !strcmp( ls( G "/Data" ), "Ação.txt,a.txt,b.txt,big.pak,novo.txt,sub" ) );
    h = xopen( G "/Data/b.txt", O_WRONLY | O_TRUNC );
    assert( h.fs && cur->write_r( r, h.fs, "z", 1 ) == 1 );
    xclose( h );
    assert( is( G "/Data/b.txt", "z" ) );
    assert( !xopen( G "/Data/a.txt", O_RDWR | O_CREAT | O_EXCL ).fs && r->_errno == EEXIST );
    h = xopen( G "/Data/sub/t.txt", O_RDWR );
    assert( !cur->ftruncate_r( r, h.fs, 2 ) );
    xclose( h );
    assert( is( G "/Data/sub/t.txt", "tt" ) );
    puts( "ok  writes stay on the SD, over the PC's files" );

    assert( !cur->unlink_r( r, G "/Data/a.txt" ) && !exists( G "/Data/a.txt" ) && cur->unlink_r( r, G "/Data/a.txt" ) );
    assert( !cur->unlink_r( r, G "/Data/b.txt" ) && !exists( G "/Data/b.txt" ) );   /* on both */
    assert( !strcmp( ls( G "/Data" ), "Ação.txt,big.pak,novo.txt,sub" ) );
    h = xopen( G "/Data/a.txt", O_WRONLY | O_CREAT );
    assert( h.fs && cur->write_r( r, h.fs, "2", 1 ) == 1 );
    xclose( h );
    assert( is( G "/Data/a.txt", "2" ) );
    assert( cur->rmdir_r( r, G "/Data" ) && r->_errno == ENOTEMPTY );
    assert( !cur->rename_r( r, G "/Data/sub/u.txt", G "/cfg/v.txt" ) && is( G "/cfg/v.txt", "uuu" ) && !exists( G "/Data/sub/u.txt" ) );
    assert( !cur->rename_r( r, G "/cfg/v.txt", G "/cfg/other.ini" ) && is( G "/cfg/other.ini", "uuu" ) );
    assert( cur->rename_r( r, G "/Data", G "/D2" ) && r->_errno == EACCES );
    assert( !cur->unlink_r( r, G "/Data/sub/t.txt" ) && !cur->rmdir_r( r, G "/Data/sub" ) && !exists( G "/Data/sub" ) );
    assert( !cur->mkdir_r( r, G "/Data/sub", 0777 ) && !strcmp( ls( G "/Data/sub" ), "" ) );
    puts( "ok  deletes and renames" );

    assert( !cur->chdir_r( r, G "/vazia" ) && is( "../game.exe", "MZgame" ) && is( "s/save.dat", "save" ) );
    assert( !cur->chdir_r( r, "/steamgrator" ) );
    h = xopen( "/steamgrator/other.txt", O_WRONLY | O_CREAT );
    assert( h.fs && cur->write_r( r, h.fs, "k", 1 ) == 1 );
    h2 = xopen( "/steamgrator/other.txt", O_RDONLY );
    assert( h2.fs );
    xclose( h2 );
    xclose( h );
    assert( is( "/steamgrator/other.txt", "k" ) );
    puts( "ok  relative paths, and the rest of the SD as before" );
    free( b );
}

int main( int argc, char **argv )
{
    int step = atoi( argv[1] );
    pthread_t t[3];

    (void)argc;
    sd = getenv( "SD" );
    cur = &sdcard;
    setvbuf( stdout, NULL, _IONBF, 0 );
    if (step == 0) { unsetenv( "SG_REMOTE" ); assert( !horizon_remote_start() && cur == &sdcard && !horizon_remote_gpu_enter() ); puts( "ok  without SG_REMOTE nothing changes" ); return 0; }
    if (step == 4) { assert( horizon_remote_start() == -1 && cur == &sdcard ); puts( "ok  no PC: refused" ); return 0; }
    assert( horizon_remote_start() == 1 );
    if (step == 1) overlay();
    if (step == 2)  /* the next run */
    {
        assert( !exists( G "/Data/b.txt" ) && !exists( G "/Data/sub/u.txt" ) && is( G "/Data/a.txt", "2" ) && is( G "/cfg/game.ini", "valXY=1" ) );
        assert( !strcmp( ls( G "/Data" ), "Ação.txt,a.txt,big.pak,novo.txt,sub" ) );
        puts( "ok  the next run finds it as it was left" );
    }
    if (step == 3)  /* the PC goes away and comes back (remote_test.py) */
    {
        int64_t t0;
        horizon_remote_set_notice( draw );
        pthread_create( &t[0], NULL, reader, NULL );
        pthread_create( &t[1], NULL, waiter, NULL );
        pthread_create( &t[2], NULL, gpu, NULL );
        nap( 200 );
        puts( "READY" );
        for (t0 = now_ms(); !lost && now_ms() - t0 < 12000; ) nap( 10 );
        assert( lost );
        printf( "ok  lost noticed\n" );
        nap( 700 );
        assert( drawn == 1 && !waiter_through && !gpu_through && !reader_ok && horizon_remote_lost() );
        puts( "LOST" );
        for (t0 = now_ms(); lost && now_ms() - t0 < 15000; ) nap( 10 );
        assert( !lost );
        pthread_join( t[0], NULL );
        pthread_join( t[1], NULL );
        pthread_join( t[2], NULL );
        assert( reader_ok && waiter_through && gpu_through && cleared == 1 );
        puts( "ok  back: every thread went on, the file read is whole" );
    }
    if (step == 5)  /* the end while the PC is away */
    {
        puts( "READY" );
        while (!lost) nap( 10 );
        nap( 300 );
    }
    {
        int64_t t0 = now_ms();
        horizon_remote_shutdown();
        assert( now_ms() - t0 < 3000 );
    }
    if (step == 5) puts( "ok  leaves while the PC is away" );
    return 0;
}
