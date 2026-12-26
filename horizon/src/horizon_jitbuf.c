/* libkaihen mallocs on every publish, and a failed publish is fatal to FEX when the heap runs out.
 * build.sh renames its malloc/free to these fixed slots and wraps the function to retry and log. */
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <switch.h>
#include <kaihen.h>

#define SLOTS 16
#define SLOT_SIZE 0x8000   /* a publish takes two: the ranges and their bytes */

static uint8_t slots[SLOTS][SLOT_SIZE] __attribute__((aligned(0x1000)));
static atomic_uint slots_used;

void *hz_jit_malloc( size_t size )
{
    if (size <= SLOT_SIZE)
    {
        unsigned int used = atomic_load( &slots_used );
        while (used != (1u << SLOTS) - 1)
        {
            unsigned int i = __builtin_ctz( ~used );
            if (atomic_compare_exchange_weak( &slots_used, &used, used | 1u << i )) return slots[i];
        }
    }
    return malloc( size );
}

void hz_jit_free( void *p )
{
    uintptr_t off = (uintptr_t)p - (uintptr_t)slots;
    if (off < sizeof(slots)) atomic_fetch_and( &slots_used, ~(1u << (off / SLOT_SIZE)) );
    else free( p );
}

extern Result kaihenJitPublishRanges_real( Jit *code, const KaihenJitRange *ranges, size_t count );

Result kaihenJitPublishRanges( Jit *code, const KaihenJitRange *ranges, size_t count )
{
    static atomic_int logged;
    Result rc = kaihenJitPublishRanges_real( code, ranges, count ), first = rc;
    int tries = 0;

    if (R_SUCCEEDED( rc )) return rc;
    while (R_FAILED( rc ) && tries++ < 50)
    {
        svcSleepThread( 2000000 );  /* another thread may give memory back */
        rc = kaihenJitPublishRanges_real( code, ranges, count );
    }
    if (R_FAILED( rc ) || atomic_fetch_add( &logged, 1 ) < 20)
    {
        size_t i, total = 0;
        for (i = 0; i < count; i++) total += ranges[i].size;
        fprintf( stderr, "nro: JIT publish rc 0x%x, %s after %d more tries (rc 0x%x): %zu ranges, %zu bytes, first at %#zx of %#zx; heap %zu KB free\n",
                 first, R_FAILED( rc ) ? "FAILED" : "done", tries, rc, count, total, count ? (size_t)ranges[0].offset : 0,
                 (size_t)code->size, (size_t)heapGetFreeSize() >> 10 );
    }
    return rc;
}
