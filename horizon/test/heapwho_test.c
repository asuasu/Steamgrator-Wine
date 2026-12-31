/* horizon_heapwho.c on the PC: gcc -g -O2 -fno-omit-frame-pointer -DHEAPWHO_TEST heapwho_test.c -lpthread */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
void (*heapWhoAdd)( void *p, size_t size );
void (*heapWhoDrop)( void *p );
static __thread uintptr_t stack_end;
uintptr_t test_stack_end( void )
{
    if (!stack_end)
    {
        pthread_attr_t a; void *base; size_t size;
        pthread_getattr_np( pthread_self(), &a );
        pthread_attr_getstack( &a, &base, &size );
        stack_end = (uintptr_t)base + size;
    }
    return stack_end;
}
#include "../src/horizon_heapwho.c"

static __attribute__((noinline)) void *take( size_t n ) { void *p = malloc( n ); heapWhoAdd( p, n ); return p; }
static __attribute__((noinline)) void give( void *p ) { heapWhoDrop( p ); free( p ); }

#define SMALL 400000
#define THREADS 6
static __attribute__((noinline)) void small_owner( void **v, int n ) { for (int i = 0; i < n; i++) v[i] = take( 256 ); __asm__ volatile( "" ); }
static __attribute__((noinline)) void big_owner( void **v, int n ) { for (int i = 0; i < n; i++) v[i] = take( 3 << 20 ); __asm__ volatile( "" ); }
static void *churn( void *arg )
{
    void *keep[64] = { 0 };
    unsigned int r = (uintptr_t)arg * 7919 + 1;
    for (int i = 0; i < 1500000; i++)
    {
        r = r * 1103515245 + 12345;
        int k = (r >> 16) % 64;
        if (keep[k]) give( keep[k] );
        keep[k] = take( (r >> 8) % 9000 + 1 );
    }
    for (int k = 0; k < 64; k++) if (keep[k]) give( keep[k] );
    return NULL;
}
static long live( int *n )
{
    long kb = 0; *n = 0;
    for (int i = 0; i < STACKS; i++) { kb += atomic_load( &stacks[i].kb ); *n += atomic_load( &stacks[i].blocks ); }
    return kb;
}
static int check( const char *what, long got, long want, long slack )
{
    int bad = labs( got - want ) > slack;
    printf( "%-34s %8ld, want %ld +- %ld: %s\n", what, got, want, slack, bad ? "FAILED" : "ok" );
    return bad;
}
int main( void )
{
    void **a = malloc( SMALL * sizeof(*a) ), *b[50];
    pthread_t t[THREADS];
    int n, bad = 0;
    horizon_heap_who_start( 0 );
    small_owner( a, SMALL );
    bad |= check( "small blocks, KB", live( &n ), (long)SMALL * 272 / 1024, SMALL * 272L / 1024 / 7 );
    big_owner( b, 50 );
    long with = live( &n );
    for (int i = 0; i < 50; i++) give( b[i] );
    bad |= check( "big blocks, KB", with - live( &n ), 50 * 3072, 0 );
    big_owner( b, 50 );
    horizon_heap_who_report( 0, 5 );
    for (int i = 0; i < 50; i++) give( b[i] );
    for (int i = 0; i < SMALL; i++) give( a[i] );
    bad |= check( "all freed, KB", live( &n ), 0, 0 );
    for (uintptr_t i = 0; i < THREADS; i++) pthread_create( &t[i], NULL, churn, (void *)i );
    for (int i = 0; i < THREADS; i++) pthread_join( t[i], NULL );
    bad |= check( "after the threads, KB", live( &n ), 0, 0 );
    bad |= check( "after the threads, samples", n, 0, 0 );
    bad |= check( "not followed, KB", atomic_load( &lost_kb ), 0, 0 );
    return bad;
}
