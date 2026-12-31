/* Samples who holds the native heap, only with HZ_PROFILE. No locks, an allocation can happen anywhere. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef HEAPWHO_TEST
#include <switch.h>
#endif

#define WHO_STEP   (128 * 1024)
#define SETS       8192
#define WAYS       8
#define STACKS     8192   /* power of two */
#define DEPTH      12
#define COUNTERS   64

extern void (*heapWhoAdd)( void *p, size_t size );
extern void (*heapWhoDrop)( void *p );

struct block { atomic_uintptr_t p[WAYS]; uint32_t kb[WAYS]; uint32_t stack[WAYS]; };
struct stack { atomic_int state; atomic_int blocks; atomic_long kb; uintptr_t pc[DEPTH]; };  /* state: 0 free, 1 being filled, 2 ready */

static struct block *blocks;
static struct stack *stacks;
static atomic_int left[COUNTERS];
static atomic_long lost_kb;

static unsigned int mix( uintptr_t v )
{
    return (unsigned int)((v * 0x9e3779b97f4a7c15ull) >> 40);
}

/* Up to DEPTH callers. x29 may be anything in generated code, so stay inside the current stack. */
static void walk( uintptr_t *pc )
{
    uintptr_t *fp = __builtin_frame_address( 0 ), end;
    int n = 0;
#ifdef HEAPWHO_TEST
    extern uintptr_t test_stack_end( void );
    end = test_stack_end();
#else
    MemoryInfo info;
    u32 page;
    if (R_FAILED( svcQueryMemory( &info, &page, (u64)fp ) ) || (info.perm & Perm_Rw) != Perm_Rw) return;
    end = info.addr + info.size;
#endif
    while (n < DEPTH && end - (uintptr_t)fp >= 16)
    {
        uintptr_t next = fp[0];
        if (!fp[1]) break;
        pc[n++] = fp[1];
        if (next <= (uintptr_t)fp || next >= end || (next & 15)) break;
        fp = (uintptr_t *)next;
    }
}

static int find_stack( const uintptr_t *pc )
{
    uintptr_t h = 0;
    unsigned int i, k;
    for (i = 0; i < DEPTH; i++) h = (h ^ pc[i]) * 0x100000001b3ull;
    for (i = mix( h ), k = 0; k < 64; i++, k++)
    {
        struct stack *s = &stacks[i % STACKS];
        int state = atomic_load_explicit( &s->state, memory_order_acquire );
        if (!state && atomic_compare_exchange_strong( &s->state, &state, 1 ))
        {
            memcpy( s->pc, pc, sizeof(s->pc) );
            atomic_store_explicit( &s->state, 2, memory_order_release );
            return i % STACKS;
        }
        /* one being filled by another thread is skipped: a stack listed twice does no harm */
        if (state == 2 && !memcmp( s->pc, pc, sizeof(s->pc) )) return i % STACKS;
    }
    return -1;
}

static __attribute__((noinline)) void remember( void *p, size_t bytes )
{
    struct block *b = &blocks[mix( (uintptr_t)p >> 4 ) % SETS];
    uintptr_t pc[DEPTH] = { 0 };
    uint32_t kb = bytes >> 10;
    int i, id;

    walk( pc );
    if ((id = find_stack( pc )) >= 0)
        for (i = 0; i < WAYS; i++)
        {
            uintptr_t none = 0;
            if (!atomic_compare_exchange_strong( &b->p[i], &none, 1 )) continue;
            b->kb[i] = kb;
            b->stack[i] = id;
            atomic_fetch_add( &stacks[id].kb, kb );
            atomic_fetch_add( &stacks[id].blocks, 1 );
            atomic_store_explicit( &b->p[i], (uintptr_t)p, memory_order_release );
            return;
        }
    atomic_fetch_add( &lost_kb, kb );
}

static void who_add( void *p, size_t size )
{
    static atomic_uint seed;
    atomic_int *c;
#if defined(__aarch64__) && !defined(HEAPWHO_TEST)
    c = &left[((uintptr_t)armGetTls() >> 9) % COUNTERS];
#else
    c = &left[0];
#endif
    if (!p) return;
    if (size >= WHO_STEP) { remember( p, size ); return; }
    if (atomic_fetch_sub_explicit( c, (int)size + 16, memory_order_relaxed ) >= (int)size + 16) return;
    /* random, so a loop's pattern can't hide a caller */
    atomic_store_explicit( c, mix( atomic_fetch_add_explicit( &seed, 1, memory_order_relaxed ) + 1 ) % (2 * WHO_STEP), memory_order_relaxed );
    remember( p, WHO_STEP );
}

static void who_drop( void *p )
{
    struct block *b = &blocks[mix( (uintptr_t)p >> 4 ) % SETS];
    int i;
    if (!p) return;
    for (i = 0; i < WAYS; i++)
    {
        if (atomic_load_explicit( &b->p[i], memory_order_acquire ) != (uintptr_t)p) continue;
        atomic_fetch_sub( &stacks[b->stack[i]].kb, b->kb[i] );
        atomic_fetch_sub( &stacks[b->stack[i]].blocks, 1 );
        atomic_store_explicit( &b->p[i], 0, memory_order_release );
        return;
    }
}

void horizon_heap_who_start( unsigned long used_kb )
{
    blocks = calloc( SETS, sizeof(*blocks) );
    stacks = calloc( STACKS, sizeof(*stacks) );
    if (!blocks || !stacks) return;
    heapWhoDrop = who_drop;
    heapWhoAdd = who_add;
    fprintf( stderr, "nro: heap who: started with %lu KB already in use, horizon_heap_who_start() at %p\n",
             used_kb, (void *)horizon_heap_who_start );
}

/* used_kb is more than the callers add up to: it has free space inside pages and what came before the start */
void horizon_heap_who_report( unsigned long used_kb, int count )
{
    static unsigned char done[STACKS];
    long total = 0;
    long shown = 0;
    int i, n;

    if (!heapWhoAdd) return;
    memset( done, 0, sizeof(done) );
    for (i = 0; i < STACKS; i++) if (atomic_load( &stacks[i].state ) == 2) total += atomic_load( &stacks[i].kb );
    fprintf( stderr, "nro: heap who: %lu KB in use, %ld KB of it by known callers, %ld KB not followed\n",
             used_kb, total, atomic_load( &lost_kb ) );
    for (n = 0; n < count; n++)
    {
        char line[DEPTH * 20 + 1];
        int best = -1, len = 0;
        long most = 0;
        for (i = 0; i < STACKS; i++)
        {
            long kb;
            if (done[i] || atomic_load( &stacks[i].state ) != 2) continue;
            if ((kb = atomic_load( &stacks[i].kb )) > most) { most = kb; best = i; }
        }
        if (best < 0) break;
        done[best] = 1;
        shown += most;
        for (i = 0; i < DEPTH && stacks[best].pc[i]; i++)
            len += snprintf( line + len, sizeof(line) - len, " 0x%lx", (unsigned long)stacks[best].pc[i] );
        line[len] = 0;
        fprintf( stderr, "nro: heap who: %7ld KB in %d samples:%s\n", most, atomic_load( &stacks[best].blocks ), line );
    }
    fprintf( stderr, "nro: heap who: listed %ld KB\n", shown );
}
