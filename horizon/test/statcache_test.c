/* Host check: the lookup cache must answer like the card itself, over a model that ignores case.
 * cc -Istub statcache_test.c -lpthread */
#define _GNU_SOURCE
#include "../src/horizon_ident.c"
#undef NDEBUG
#include <assert.h>
#include <strings.h>

#define NODES 2600
static struct { char path[128]; int dir; } node[NODES];
static int asked;
static pthread_mutex_t card = PTHREAD_MUTEX_INITIALIZER;
static const char *plain( const char *p ) { return strncmp( p, "sdmc:", 5 ) ? p : p + 5; }
static int find( const char *p )
{
    for (int i = 0; i < NODES; i++) if (node[i].path[0] && !strcasecmp( node[i].path, plain( p ) )) return i;
    return -1;
}
static int parent_ok( const char *p )
{
    char up[128]; int i;
    snprintf( up, sizeof(up), "%s", plain( p ) );
    *strrchr( up, '/' ) = 0;
    return !up[0] || ((i = find( up )) >= 0 && node[i].dir);
}
static int add( const char *p, int dir )
{
    for (int i = 0; i < NODES; i++) if (!node[i].path[0])
        { snprintf( node[i].path, 128, "%s", plain( p ) ); node[i].dir = dir; return 0; }
    abort();
}
static int children( const char *p )
{
    size_t n = strlen( plain( p ) );
    for (int i = 0; i < NODES; i++) if (!strncasecmp( node[i].path, plain( p ), n ) && node[i].path[n] == '/') return 1;
    return 0;
}
#define FAIL(e) do { r->_errno = e; ret = -1; goto out; } while (0)
#define BEGIN int ret = 0, i; pthread_mutex_lock( &card ); i = find( path )
#define END out: pthread_mutex_unlock( &card ); return ret
static int c_open( struct _reent *r, void *fs, const char *path, int flags, int mode )
{
    BEGIN;
    memset( fs, 0, FSDEV_SIZE );
    if (i < 0 && (!(flags & O_CREAT) || !parent_ok( path ))) FAIL( ENOENT );
    if (i >= 0 && node[i].dir) FAIL( EISDIR );
    if (i < 0) add( path, 0 );
    END;
}
static int c_close( struct _reent *r, void *fs ) { return 0; }
static int c_fstat( struct _reent *r, void *fs, struct stat *st ) { memset( st, 0, sizeof(*st) ); return 0; }
static int c_stat( struct _reent *r, const char *path, struct stat *st )
{
    BEGIN;
    asked++;
    memset( st, 0, sizeof(*st) );
    if (strcmp( plain( path ), "/" ) && i < 0) FAIL( ENOENT );
    st->st_mode = i < 0 || node[i].dir ? S_IFDIR | 0777 : S_IFREG | 0666;
    if (S_ISREG( st->st_mode )) st->st_mtime = 5;
    END;
}
static int c_mkdir( struct _reent *r, const char *path, int mode )
{
    BEGIN;
    if (i >= 0) FAIL( EEXIST );
    if (!parent_ok( path )) FAIL( ENOENT );
    add( path, 1 );
    END;
}
static int c_rmdir( struct _reent *r, const char *path )
{
    BEGIN;
    if (i < 0) FAIL( ENOENT );
    if (!node[i].dir || children( path )) FAIL( ENOTEMPTY );
    node[i].path[0] = 0;
    END;
}
static int c_unlink( struct _reent *r, const char *path )
{
    BEGIN;
    if (i < 0) FAIL( ENOENT );
    if (node[i].dir) FAIL( EISDIR );
    node[i].path[0] = 0;
    END;
}
static int c_rename( struct _reent *r, const char *path, const char *to )
{
    size_t n = strlen( plain( path ) );
    BEGIN;
    if (i < 0 || !parent_ok( to )) FAIL( ENOENT );
    if (find( to ) >= 0 || (!strncasecmp( plain( to ), plain( path ), n ) && plain( to )[n] == '/')) FAIL( EEXIST );
    for (int k = 0; k < NODES; k++)
        if (!strncasecmp( node[k].path, plain( path ), n ) && (!node[k].path[n] || node[k].path[n] == '/'))
        {
            char moved[256];
            snprintf( moved, sizeof(moved), "%s%s", plain( to ), node[k].path + n );
            snprintf( node[k].path, 128, "%.127s", moved );
        }
    END;
}
static devoptab_t fake = { FSDEV_SIZE, c_open, c_close, c_fstat, c_stat, NULL, NULL, c_mkdir, c_rmdir, c_unlink, c_rename };
static devoptab_t dev;
__thread struct _reent stub_reent;
const devoptab_t *GetDeviceOpTab( const char *n ) { return dev.open_r ? &dev : &fake; }
int AddDevice( const devoptab_t *d ) { dev = *d; return 0; }

static __thread unsigned seed;
static unsigned rnd( unsigned n ) { seed = seed * 1103515245 + 12345; return (seed >> 16) % n; }
static void any_path( char *out, const char *root )
{
    static const char *names[] = { "a", "A", "dll", "DLL", "x.dll", "\xc3\x89", "\xc3\xa9", "a~1" };
    int depth = 1 + rnd( 3 );
    out += sprintf( out, "%s%s", rnd( 2 ) ? "sdmc:" : "", root );
    while (depth--) out += sprintf( out, "/%s", names[rnd( 8 )] );
}
/* one random call; each thread has its own folder, so what it sees must be what it did */
static void step( const char *root, int check )
{
    struct _reent r = { 0 }, r2 = { 0 };
    _Alignas(8) char fs[96];
    char p[128], q[128];
    struct stat a, b;
    any_path( p, root );
    any_path( q, root );
    switch (rnd( 16 ))
    {
    case 0: case 1: if (!dev.open_r( &r, fs, p, O_CREAT | O_RDONLY, 0 )) dev.close_r( &r, fs ); break;
    case 2: case 3: dev.mkdir_r( &r, p, 0 ); break;
    case 4: dev.rmdir_r( &r, p ); break;
    case 5: dev.unlink_r( &r, p ); break;
    case 6: dev.rename_r( &r, p, q ); break;
    default: break;
    }
    for (int k = 0; k < check; k++)
    {
        if (k) any_path( p, root );
        int x = dev.stat_r( &r, p, &a ), y = c_stat( &r2, p, &b );
        asked--;
        assert( x == y && (x ? r._errno == r2._errno : a.st_mode == b.st_mode && a.st_mtime == b.st_mtime) );
        if (!x) assert( a.st_ino == (ino_t)(horizon_path_identity( p, NULL ) & 0xffff) );
    }
}
static void *worker( void *arg )
{
    char root[8];
    seed = 77 + (int)(intptr_t)arg;
    sprintf( root, "/t%d", (int)(intptr_t)arg );
    dev.mkdir_r( &stub_reent, root, 0 );
    for (int i = 0; i < 12000; i++) step( root, 2 );
    return NULL;
}
/* one thread creates and removes while others ask: once the creation is done nobody may be told "missing" */
static volatile int there, stop;
static void *asker( void *arg )
{
    struct _reent r; struct stat st;
    while (!stop)
    {
        int before = there, ret = dev.stat_r( &r, "/race", &st );
        __sync_synchronize();
        if (before && there == before) assert( !ret );
    }
    return NULL;
}

int main(void)
{
    struct _reent r = { 0 };
    struct stat st;
    pthread_t t[4];
    int i, n;

    assert( !horizon_identity_init() && S_ISDIR( folder_stat.st_mode ) );
    /* a DLL that is not in any folder of the search path */
    dev.mkdir_r( &r, "/game", 0 );
    for (asked = i = 0; i < 1000; i++)
    {
        assert( dev.stat_r( &r, "sdmc:/game/nvapi64.dll", &st ) && r._errno == ENOENT );
        assert( !dev.stat_r( &r, "sdmc:/Game", &st ) && S_ISDIR( st.st_mode ) );
    }
    printf( "2000 questions, %d reached the card\n", asked );
    assert( asked <= 4 );
    /* changed by someone else: seen after the age limit */
    add( "/game/nvapi64.dll", 0 );
    assert( dev.stat_r( &r, "/game/nvapi64.dll", &st ) );
    usleep( (STATCACHE_AGE_MS + 50) * 1000 );
    assert( !dev.stat_r( &r, "/game/nvapi64.dll", &st ) );

    memset( node, 0, sizeof(node) );
    statcache_changed( NULL, 0, 0 );
    seed = 1;
    for (i = 0; i < 60000; i++) step( "", 3 );
    memset( node, 0, sizeof(node) );
    statcache_changed( NULL, 0, 0 );
    for (i = 0; i < 4; i++) pthread_create( &t[i], NULL, worker, (void *)(intptr_t)i );
    for (i = 0; i < 4; i++) pthread_join( t[i], NULL );
    for (i = 0; i < 3; i++) pthread_create( &t[i], NULL, asker, NULL );
    for (n = 1; n < 20000; n++)
    {
        dev.mkdir_r( &r, "/race", 0 );
        there = n;
        __sync_synchronize();
        assert( !dev.stat_r( &r, "/race", &st ) );
        there = 0;
        __sync_synchronize();
        dev.rmdir_r( &r, "/race" );
        assert( dev.stat_r( &r, "/race", &st ) );
    }
    stop = 1;
    for (i = 0; i < 3; i++) pthread_join( t[i], NULL );
    puts( "statcache ok" );
    return 0;
}
