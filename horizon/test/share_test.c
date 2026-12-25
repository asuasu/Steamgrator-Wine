/* Host check of horizon_ident.c's shared opens over a model of Horizon's FS (one writer and nobody else,
 * or any number of readers): cc -Istub share_test.c -lpthread */
#define _GNU_SOURCE
#include "../src/horizon_ident.c"
#undef NDEBUG
#include <assert.h>

struct fake { uint32_t session, own, object, ptr; int flags, pad; uint64_t offset; char times[0x20]; };
_Static_assert( sizeof(struct fake) == FSDEV_SIZE, "size" );
_Static_assert( offsetof(struct fake, flags) == FSDEV_FLAGS && offsetof(struct fake, offset) == FSDEV_OFFSET, "layout" );

static int readers, writers, exists, real_opens, real_closes;
static long long size;
static uint32_t next_session = 100, live[64];

static int f_open( struct _reent *r, void *fs, const char *path, int flags, int mode )
{
    struct fake *f = fs;
    int w = (flags & O_ACCMODE) != O_RDONLY;
    if (exists && (flags & O_CREAT) && (flags & O_EXCL)) { r->_errno = EEXIST; return -1; }
    if (!exists && !(flags & O_CREAT)) { r->_errno = ENOENT; return -1; }
    exists = 1;
    if (writers || (w && readers)) { r->_errno = EIO; return -1; }
    if (w) writers++; else readers++;
    if (w && (flags & O_TRUNC)) size = 0;
    memset( f, 0, sizeof(*f) );
    f->session = next_session++;
    f->flags = flags & FSDEV_FLAGS_KEPT;
    live[f->session % 64] = w ? 2 : 1;
    real_opens++;
    return 0;
}
static int f_close( struct _reent *r, void *fs )
{
    struct fake *f = fs;
    assert( live[f->session % 64] );
    if (live[f->session % 64] == 2) writers--; else readers--;
    live[f->session % 64] = 0;
    real_closes++;
    return 0;
}
static int f_fstat( struct _reent *r, void *fs, struct stat *st )
{
    assert( live[((struct fake *)fs)->session % 64] );
    memset( st, 0, sizeof(*st) );
    st->st_size = size;
    return 0;
}
static int f_stat( struct _reent *r, const char *path, struct stat *st )
{
    if (!exists) { r->_errno = ENOENT; return -1; }
    if (writers) { r->_errno = EIO; return -1; }
    memset( st, 0, sizeof(*st) );
    st->st_size = size;
    return 0;
}
static int f_trunc( struct _reent *r, void *fs, long long len ) { size = len; return 0; }
static devoptab_t fake = { FSDEV_SIZE, f_open, f_close, f_fstat, f_stat, NULL, f_trunc };
static devoptab_t dev;
const devoptab_t *GetDeviceOpTab( const char *n ) { return dev.open_r ? &dev : &fake; }
int AddDevice( const devoptab_t *d ) { dev = *d; return 0; }

#define LOG "sdmc:/Users/x/output_log.txt"
static void *hammer( void *arg )
{
    int i;
    for (i = 0; i < 20000; i++)
    {
        struct _reent r = { 0 };
        _Alignas(8) char fs[96];
        struct stat st;
        assert( !dev.open_r( &r, fs, LOG, (i % 3 ? O_WRONLY : O_RDWR) | O_CREAT, 0 ) );
        assert( !dev.stat_r( &r, LOG, &st ) );
        assert( !dev.close_r( &r, fs ) );
    }
    return arg;
}

int main(void)
{
    struct _reent r = { 0 };
    _Alignas(8) char a[96], b[96], c[96];
    struct stat st, st2;
    pthread_t t[4];
    int i;

    assert( !horizon_identity_init() && shared_ok );
    /* Unity: the same log for stdout and stderr, append */
    assert( !dev.open_r( &r, a, LOG, O_WRONLY | O_CREAT | O_TRUNC, 0 ) );
    size = 7;
    ((struct fake *)a)->offset = 7;
    assert( !dev.open_r( &r, b, "/users/X/./Output_Log.txt", O_WRONLY | O_CREAT | O_APPEND, 0 ) );
    assert( real_opens == 1 && ((struct fake *)b)->session == ((struct fake *)a)->session );
    assert( ((struct fake *)b)->offset == 0 && ((struct fake *)a)->offset == 7 && size == 7 );
    assert( ((struct fake *)b)->flags == (O_WRONLY | O_APPEND) && ((struct fake *)a)->flags == O_WRONLY );
    /* a reader and stat while it is being written; both see the same identity and the size */
    assert( !dev.open_r( &r, c, LOG, O_RDONLY, 0 ) && ((struct fake *)c)->flags == O_RDONLY );
    assert( !dev.stat_r( &r, LOG, &st ) && st.st_size == 7 );
    assert( !dev.lstat_r( &r, LOG, &st ) && st.st_size == 7 );
    assert( !dev.fstat_r( &r, c, &st2 ) && st2.st_ino == st.st_ino && st2.st_dev == st.st_dev );
    /* exclusive creation still fails; truncation acts on the shared file */
    { char d[96]; assert( dev.open_r( &r, d, LOG, O_RDWR | O_CREAT | O_EXCL, 0 ) == -1 && r._errno == EEXIST ); }
    /* the session outlives the first opener and closes once */
    assert( !dev.close_r( &r, a ) && real_closes == 0 && writers == 1 );
    assert( !dev.open_r( &r, a, LOG, O_RDWR | O_TRUNC, 0 ) && size == 0 );
    assert( !dev.close_r( &r, c ) && !dev.close_r( &r, b ) && real_closes == 0 );
    assert( !dev.close_r( &r, a ) && real_closes == 1 && writers == 0 && !shared_files );
    /* readers alone: the FS itself; a writer over a reader is still refused */
    assert( !dev.open_r( &r, a, LOG, O_RDONLY, 0 ) && !dev.open_r( &r, b, LOG, O_RDONLY, 0 ) && readers == 2 );
    assert( dev.open_r( &r, c, LOG, O_WRONLY, 0 ) == -1 && r._errno == EIO );
    assert( !dev.close_r( &r, a ) && !dev.close_r( &r, b ) && readers == 0 );
    assert( dev.open_r( &r, c, LOG, O_WRONLY, 0 ) == 0 && !dev.close_r( &r, c ) );
    exists = 0;
    assert( dev.open_r( &r, c, LOG, O_WRONLY, 0 ) == -1 && r._errno == ENOENT );
    /* threads */
    for (i = 0; i < 4; i++) pthread_create( &t[i], NULL, hammer, NULL );
    for (i = 0; i < 4; i++) pthread_join( t[i], NULL );
    assert( !writers && !readers && real_opens == real_closes && !shared_files );
    puts( "share ok" );
    return 0;
}
