/* malloc's heap is too small for video, so build.sh points the video libraries' malloc here.
 * Big blocks come from the lazy region, small ones from a shared arena in it; malloc is the fallback.
 * HZ_MEDIA_LAZY=0 keeps everything in malloc's heap. */
#include <errno.h>
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hzposix.h"

extern void hz_logf( const char *fmt, ... );

#ifdef __SWITCH__
#include <switch.h>
static Mutex arena_lock;
#define ARENA_LOCK()   mutexLock( &arena_lock )
#define ARENA_UNLOCK() mutexUnlock( &arena_lock )
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static SRWLOCK arena_lock = SRWLOCK_INIT;
#define ARENA_LOCK()   AcquireSRWLockExclusive( &arena_lock )
#define ARENA_UNLOCK() ReleaseSRWLockExclusive( &arena_lock )
#endif

#define MEDIA_LAZY_MIN ((size_t)256 << 10)  /* from here on, a block of its own in the lazy region */

/* for the log. The heap figure drifts: blocks from newlib (strdup) are only seen when freed. */
static atomic_long heap_bytes, lazy_bytes;
static atomic_int lazy_blocks;
static atomic_int borrow_mode;  /* 0: not known yet (a constructor may allocate before env.txt is read), 1 on, 2 off */

void hz_media_stats( long *heap, long *lazy, int *blocks )
{
    *heap = atomic_load( &heap_bytes );
    *lazy = atomic_load( &lazy_bytes );
    *blocks = atomic_load( &lazy_blocks );
}

/* log it here: GLib's own failure report allocates and recurses until the stack ends */
static void *heap_block( void *p, size_t size )
{
    static atomic_int logged;
    if (p) atomic_fetch_add( &heap_bytes, (long)malloc_usable_size( p ) );
    else if (size && atomic_fetch_add( &logged, 1 ) < 8)
        hz_logf( "nro: video block of %zu bytes: no memory (pool %zu KB free; video holds %ld KB in the heap, %ld KB lent)",
                 size, hz_mmap_lazy_free() >> 10, atomic_load( &heap_bytes ) >> 10, atomic_load( &lazy_bytes ) >> 10 );
    return p;
}

static int borrowing(void)
{
    int mode = atomic_load( &borrow_mode );
    if (!mode)
    {
        const char *e = getenv( "HZ_MEDIA_LAZY" );
        if (!e || strcmp( e, "0" )) return 1;
        atomic_store( &borrow_mode, mode = 2 );
    }
    return mode == 1;
}

static void *lend( size_t size, size_t align )
{
    static atomic_int logged;
    void *p = hz_lazy_alloc( size, align );
    if (!p) return NULL;
    atomic_compare_exchange_strong( &borrow_mode, &(int){ 0 }, 1 );  /* 2 stays: a rescue lends with the option off too */
    atomic_fetch_add( &lazy_bytes, (long)hz_lazy_block_size( p ) );
    atomic_fetch_add( &lazy_blocks, 1 );
    if (!atomic_fetch_add( &logged, 1 ))
        hz_logf( "nro: video memory from the lazy region (first block %zu KB at %p)", size >> 10, p );
    return p;
}

static void give_back( void *p )
{
    atomic_fetch_sub( &lazy_bytes, (long)hz_lazy_block_size( p ) );
    atomic_fetch_sub( &lazy_blocks, 1 );
    hz_lazy_release( p );
}

#define CHUNK     ((size_t)2 << 20)
#define PAGE      ((size_t)16 << 10)
#define NPAGES    (CHUNK / PAGE)
#define SMALL_MAX ((size_t)8 << 10)  /* up to here, pages of equal blocks; above, whole pages */
#define NCLASSES  32
#define NCHUNKS   2048               /* the lazy tail is 4 GB at most: one slot per 2 MB */

enum { PG_FREE, PG_SMALL, PG_RUN, PG_TAIL };

struct page
{
    struct page *next, *prev;
    void *free;
    uint32_t size;
    uint16_t used, fresh, count, kind;
};

struct chunk
{
    struct chunk *next, *prev;
    size_t free_pages;
    struct page pages[NPAGES]; /* [0] is this header */
};
_Static_assert( sizeof(struct chunk) <= PAGE, "the header is one page" );

static _Atomic(struct chunk *) chunk_at[NCHUNKS];  /* read without the lock */
static struct chunk *chunks;
static struct chunk *spare;                        /* the empty chunk that is kept */
static struct page *room[NCLASSES];
static int no_pool;                                /* the pool was empty: chunks to skip before asking again */

/* 16..128 by 16, then four sizes per doubling up to 8 KB */
static size_t class_size( int c )
{
    return c < 8 ? (size_t)(c + 1) * 16 : (size_t)(5 + (c - 8) % 4) << (5 + (c - 8) / 4);
}

static int class_for( size_t size, size_t align )
{
    int c;
    for (c = 0; c < NCLASSES; c++)
        if (class_size( c ) >= size && !(class_size( c ) & (align - 1))) return c;
    return -1;
}

static struct chunk *chunk_of( const void *p )
{
    uintptr_t base = (uintptr_t)p & ~(uintptr_t)(CHUNK - 1);
    struct chunk *c = atomic_load_explicit( &chunk_at[base / CHUNK % NCHUNKS], memory_order_acquire );
    return c && (uintptr_t)c == base ? c : NULL;
}

static struct chunk *page_chunk( struct page *pg )
{
    return (struct chunk *)((uintptr_t)pg & ~(uintptr_t)(CHUNK - 1));
}

static char *page_mem( struct page *pg )
{
    struct chunk *c = page_chunk( pg );
    return (char *)c + (size_t)(pg - c->pages) * PAGE;
}

/* new_chunk to room_remove need the lock */

static struct chunk *new_chunk(void)
{
    struct chunk *c;
    if (no_pool)
    {
        no_pool--;
        return NULL;
    }
    if (!(c = lend( CHUNK, CHUNK )))
    {
        no_pool = 256;
        return NULL;
    }
    memset( c, 0, sizeof(*c) );
    c->pages[0].kind = PG_RUN;
    c->free_pages = NPAGES - 1;
    if ((c->next = chunks)) chunks->prev = c;
    chunks = c;
    atomic_store_explicit( &chunk_at[(uintptr_t)c / CHUNK % NCHUNKS], c, memory_order_release );
    return c;
}

static struct page *take_pages( size_t n )
{
    struct chunk *c;
    size_t i, k;

    for (c = chunks; c; c = c->next)
    {
        if (c->free_pages < n) continue;
        for (i = 1; i + n <= NPAGES; i = k + 1)
        {
            for (k = i; k < i + n && c->pages[k].kind == PG_FREE; k++) {}
            if (k == i + n) goto found;
        }
    }
    if (!(c = new_chunk())) return NULL;
    i = 1;
found:
    if (c == spare) spare = NULL;
    c->free_pages -= n;
    for (k = i; k < i + n; k++) c->pages[k].kind = PG_TAIL;
    c->pages[i].kind = PG_RUN;
    c->pages[i].size = (uint32_t)(n * PAGE);
    return &c->pages[i];
}

/* returns a chunk to give back, once out of the lists */
static struct chunk *drop_pages( struct page *pg, size_t n )
{
    struct chunk *c = page_chunk( pg );

    memset( pg, 0, n * sizeof(*pg) );
    if ((c->free_pages += n) < NPAGES - 1) return NULL;
    if (!spare)
    {
        spare = c;
        return NULL;
    }
    if (c->next) c->next->prev = c->prev;
    if (c->prev) c->prev->next = c->next;
    else chunks = c->next;
    atomic_store_explicit( &chunk_at[(uintptr_t)c / CHUNK % NCHUNKS], NULL, memory_order_release );
    return c;
}

static void room_add( struct page *pg, int c )
{
    pg->prev = NULL;
    if ((pg->next = room[c])) pg->next->prev = pg;
    room[c] = pg;
}

static void room_remove( struct page *pg, int c )
{
    if (pg->next) pg->next->prev = pg->prev;
    if (pg->prev) pg->prev->next = pg->next;
    else room[c] = pg->next;
}

static void *arena_alloc( size_t size, size_t align )
{
    struct page *pg;
    void *p = NULL;
    int c = size <= SMALL_MAX && align <= SMALL_MAX ? class_for( size, align ) : -1;

    ARENA_LOCK();
    if (c < 0)
    {
        if ((pg = take_pages( size ? (size + PAGE - 1) / PAGE : 1 ))) p = page_mem( pg );
    }
    else
    {
        if (!(pg = room[c]) && (pg = take_pages( 1 )))
        {
            pg->kind = PG_SMALL;
            pg->size = (uint32_t)class_size( c );
            pg->count = (uint16_t)(PAGE / pg->size);
            pg->used = pg->fresh = 0;
            pg->free = NULL;
            room_add( pg, c );
        }
        if (pg)
        {
            if ((p = pg->free)) pg->free = *(void **)p;
            else p = page_mem( pg ) + (size_t)pg->fresh++ * pg->size;
            if (++pg->used == pg->count) room_remove( pg, c );
        }
    }
    ARENA_UNLOCK();
    return p;
}

static void arena_free( struct chunk *c, void *p )
{
    struct page *pg = &c->pages[((uintptr_t)p - (uintptr_t)c) / PAGE];
    struct chunk *empty = NULL;

    ARENA_LOCK();
    if (pg->kind == PG_RUN) empty = drop_pages( pg, pg->size / PAGE );
    else if (pg->kind == PG_SMALL)
    {
        int cls = class_for( pg->size, 1 );
        if (pg->used == pg->count) room_add( pg, cls );
        *(void **)p = pg->free;
        pg->free = p;
        if (!--pg->used)
        {
            room_remove( pg, cls );
            empty = drop_pages( pg, 1 );
        }
    }
    ARENA_UNLOCK();
    if (empty) give_back( empty );
}

static void *borrow( size_t align, size_t size )
{
    static atomic_int logged;
    void *p;

    if (!borrowing()) return NULL;
    if (align < 16) align = 16;
    if (size < MEDIA_LAZY_MIN && align <= PAGE) return arena_alloc( size, align );
    if (!(p = lend( size, align )) && !atomic_fetch_add( &logged, 1 ))
        hz_logf( "nro: video block of %zu KB (align %zu) not in the lazy region, malloc instead", size >> 10, align );
    return p;
}

static size_t borrowed_size( void *p )
{
    struct chunk *c;
    if (!hz_lazy_owns( p )) return 0;
    if ((c = chunk_of( p ))) return c->pages[((uintptr_t)p - (uintptr_t)c) / PAGE].size;
    return hz_lazy_block_size( p );
}

void *hz_media_malloc( size_t size )
{
    void *p = borrow( 0, size );
    return p ? p : heap_block( malloc( size ), size );
}

void *hz_media_calloc( size_t n, size_t size )
{
    size_t len = n * size;
    void *p;

    if (size && n > SIZE_MAX / size) return NULL;
    if (!(p = borrow( 0, len ))) return heap_block( calloc( n, size ), len );
    if (chunk_of( p )) memset( p, 0, len ); /* a block of its own is fresh pages: zeroed */
    return p;
}

void *hz_media_memalign( size_t align, size_t size )
{
    void *p = borrow( align, size );
    return p ? p : heap_block( memalign( align, size ), size );
}

void *hz_media_aligned_alloc( size_t align, size_t size ) /* objcopy wants one name per symbol */
{
    return hz_media_memalign( align, size );
}

int hz_media_posix_memalign( void **ret, size_t align, size_t size )
{
    void *p;
    if (align < sizeof(void *) || (align & (align - 1))) return EINVAL;
    if (!(p = hz_media_memalign( align, size ))) return ENOMEM;
    *ret = p;
    return 0;
}

void hz_media_free( void *p )
{
    struct chunk *c;
    if (!p) return;
    if (!hz_lazy_owns( p ))
    {
        atomic_fetch_sub( &heap_bytes, (long)malloc_usable_size( p ) );
        free( p );
    }
    else if ((c = chunk_of( p ))) arena_free( c, p );
    else give_back( p );
}

void *hz_media_realloc( void *p, size_t size )
{
    size_t old, lent;
    void *q;

    if (!p) return hz_media_malloc( size );
    if (!size)
    {
        hz_media_free( p );
        return NULL;
    }
    lent = borrowed_size( p );
    old = lent ? lent : malloc_usable_size( p );
    if (lent)
    {
        if (size <= old && size >= old / 2) return p;
        q = hz_media_malloc( size );
    }
    else if (!(q = borrow( 0, size ))) /* malloc's block (a fallback, or newlib's) stays there if nothing is lent */
    {
        if ((q = heap_block( realloc( p, size ), size ))) atomic_fetch_sub( &heap_bytes, (long)old );
        return q;
    }
    if (q)
    {
        memcpy( q, p, old < size ? old : size );
        hz_media_free( p );
    }
    return q;
}

/* For horizon_gpumem.c, when malloc refused: works with HZ_MEDIA_LAZY=0 too. Not zeroed. */
void *hz_rescue_alloc( size_t align, size_t size )
{
    if (align < 16) align = 16;
    if (size >= MEDIA_LAZY_MIN || align > PAGE) return hz_lazy_alloc( size, align );
    borrowing();                /* settles the option before lend() does */
    ARENA_LOCK();
    no_pool = 0;                /* always ask the pool, the caller has nowhere else to go */
    ARENA_UNLOCK();
    return arena_alloc( size, align );
}

/* 0 if p is not in the arena */
size_t hz_rescue_size( void *p )
{
    return chunk_of( p ) ? borrowed_size( p ) : 0;
}

int hz_rescue_free( void *p )
{
    struct chunk *c = chunk_of( p );
    if (c) arena_free( c, p );
    return c != NULL;
}
