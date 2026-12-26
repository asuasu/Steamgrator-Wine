/* The GPU driver's allocation calls, renamed by build.sh. Blocks of 1 MB and up come from the lazy region, since they
 * ran out of or fragmented the malloc heap, which stays as fallback.
 * The other way around too: a small block malloc refuses comes from the lazy region. The driver's Rust code ends the
 * process on a NULL, and mimalloc needs 512 KB in a row for a 51 KB block, so it refuses with 160 MB free in pieces. */
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hzposix.h"

#define GPU_LAZY_MIN ((size_t)1 << 20)

extern void hz_logf( const char *fmt, ... );
extern unsigned long heapGetFreeSize( void ), heapGetTotalSize( void );
extern void *hz_rescue_alloc( size_t align, size_t size );  /* horizon_media.c */
extern size_t hz_rescue_size( void *p );
extern int hz_rescue_free( void *p );

static void *gpu_lazy( size_t align, size_t size )
{
    static atomic_int logged_ok, logged_fail;
    void *p;
    if (size < GPU_LAZY_MIN) return NULL;
    p = hz_lazy_alloc( size, align );
    if (p && !atomic_fetch_add( &logged_ok, 1 ))
        hz_logf( "nro: GPU memory from the lazy region (first block %zu KB at %p)", size >> 10, p );
    if (!p && !atomic_fetch_add( &logged_fail, 1 ))
        hz_logf( "nro: GPU block of %zu KB (align %zu) not in the lazy region, malloc instead", size >> 10, align );
    return p;
}

/* Largest block malloc still gives, in KB. Above 512 KB mimalloc takes just the 64 KB units it needs. */
static size_t heap_largest_kb(void)
{
    size_t kb;
    for (kb = 64 << 10; kb >= 576; kb = kb > 1024 ? kb / 2 : kb - 64)
    {
        void *p = malloc( kb << 10 );
        if (!p) continue;
        free( p );
        return kb;
    }
    return 0;
}

static void *rescue( size_t align, size_t size )
{
    static atomic_int count;
    int n;
    void *p;

    if (!size) return NULL;
    p = hz_rescue_alloc( align, size );
    n = atomic_fetch_add( &count, 1 ) + 1;
    if (n == 1)
    {
        size_t largest = heap_largest_kb();
        hz_logf( "nro: malloc refused the GPU driver %zu bytes with %lu KB free, largest block %s%zu KB",
                 size, heapGetFreeSize() >> 10, largest ? "" : "under ", largest ? largest : 576 );
    }
    if (!(n & (n - 1)) || !p)
        hz_logf( "nro: GPU driver block %d of %zu bytes: %s (pool %zu KB free)", n, size,
                 p ? "from the lazy region" : "no memory anywhere", hz_mmap_lazy_free() >> 10 );
    return p;
}

void *hz_gpu_memalign( size_t align, size_t size )
{
    void *p = gpu_lazy( align, size );
    if (!p) p = memalign( align, size );
    return p ? p : rescue( align, size );
}

void *hz_gpu_aligned_alloc( size_t align, size_t size )
{
    return hz_gpu_memalign( align, size );
}

struct _reent;
void *hz_gpu_memalign_r( struct _reent *r, size_t align, size_t size )
{
    (void)r;
    return hz_gpu_memalign( align, size );
}

/* 1 MB and up go to the lazy region too: the driver may take segments this way */
void *hz_gpu_malloc( size_t size )
{
    void *p = gpu_lazy( 0, size );
    if (!p) p = malloc( size );
    return p ? p : rescue( 0, size );
}

void *hz_gpu_calloc( size_t n, size_t size )
{
    void *p;
    if (size && n > SIZE_MAX / size) return NULL;
    if ((p = gpu_lazy( 0, n * size )) || (p = calloc( n, size ))) return p;  /* hz_lazy_alloc zeroes */
    if ((p = rescue( 0, n * size ))) memset( p, 0, n * size );
    return p;
}

void hz_lazy_release_logged( const char *who, void *p )
{
    hz_logf( "nro: %s frees lazy block %p (%zu KB)", who, p, hz_lazy_block_size( p ) >> 10 );
    hz_lazy_release( p );
}

void hz_gpu_free( void *p )
{
    if (!hz_lazy_owns( p )) free( p );
    else if (hz_rescue_free( p )) {}
    else if (hz_lazy_block_size( p ) < GPU_LAZY_MIN) hz_lazy_release( p );
    else hz_lazy_release_logged( "GPU", p );
}

void *hz_gpu_realloc( void *p, size_t n )
{
    size_t old;
    void *q;

    if (!p) return hz_gpu_malloc( n );
    if (!hz_lazy_owns( p ))
    {
        if ((q = realloc( p, n )) || !n) return q;
        old = malloc_usable_size( p );
        q = rescue( 0, n );
    }
    else
    {
        if (!n)
        {
            hz_gpu_free( p );
            return NULL;
        }
        if (!(old = hz_rescue_size( p ))) old = hz_lazy_block_size( p );
        else if (n <= old && n >= old / 2) return p;
        q = hz_gpu_malloc( n );
    }
    if (q)
    {
        memcpy( q, p, old < n ? old : n );
        hz_gpu_free( p );
    }
    return q;
}

/* the driver only grows while the heap has room, so count the lazy pool too */
unsigned long hz_gpu_heap_free( void )
{
    return heapGetFreeSize() + hz_mmap_lazy_free();
}

unsigned long hz_gpu_heap_total( void )
{
    static unsigned long lazy_total; /* pool minus heap: fixed after startup (the stats walk the region) */
    if (!lazy_total)
    {
        size_t mapped = 0, total = 0, used = 0, heap = 0;
        hz_mmap_lazy_stats( &mapped, &total, &used, &heap );
        lazy_total = total > heap ? total - heap : 1;
    }
    return heapGetTotalSize() + lazy_total;
}
