/* Host check of horizon_exit_turn.h (Linux): gcc -Wall -g -fsanitize=thread exit_turn_test.c -lpthread */
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void svcSleepThread( long long ns ) { usleep( ns / 100000 ); }   /* 100 times faster */
#include "../src/horizon_exit_turn.h"

static int leaving, by_main, code;

static void leave( unsigned int self, int is_main, int status )
{
    if (!exit_turn( self, is_main, &status )) return;
    assert( exit_turn( self, is_main, &status ) );   /* an atexit handler may exit again */
    __atomic_add_fetch( &leaving, 1, __ATOMIC_SEQ_CST );
    by_main = is_main;
    code = status;
}
static void *parked( void *arg ) { leave( 1, 1, exit_wait_asked() ); return NULL; }
static void *main_exits( void *arg ) { leave( 1, 1, 7 ); return NULL; }
static void *other( void *arg ) { leave( 2 + (long)arg, 0, 5 ); return NULL; }

static void run( void *(*main_fn)( void * ), int others )
{
    pthread_t t[5];
    long i;
    int n = 0;

    exit_owner = 0;
    exit_asked = exit_status = leaving = 0;
    if (main_fn) pthread_create( &t[n++], NULL, main_fn, NULL );
    for (i = 0; i < others; i++) pthread_create( &t[n++], NULL, other, (void *)i );
    while (n) pthread_join( t[--n], NULL );
    assert( leaving == 1 );
}

int main(void)
{
    int i;
    for (i = 0; i < 200; i++)
    {
        run( parked, 1 ); assert( by_main && code == 5 );
        run( parked, 4 ); assert( by_main && code == 5 );
        run( main_exits, 0 ); assert( by_main && code == 7 );
        run( main_exits, 3 ); assert( by_main && code == 7 );
    }
    run( NULL, 3 ); assert( !by_main && code == 5 );   /* main never comes */
    puts( "exit_turn: ok" );
    return 0;
}
