/* Host check of horizon_process.c with fake copies of Wine (Linux):
 *   gcc -Wall -g -fsanitize=undefined -DHORIZON_PROCESS_TEST -I<folder with empty switch.h and hzposix.h> process_test.c -lpthread */
#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void svcSleepThread( long long ns ) { usleep( ns / 1000 ); }
static __thread int cur;
int hz_process(void) { return cur; }
void hz_process_set( int p ) { cur = p; }
static int closed[4], next_fd = 1000;
void hz_close_process( int p ) { __atomic_add_fetch( &closed[p], 1, __ATOMIC_SEQ_CST ); }
int hz_dup( int fd ) { (void)fd; return __atomic_add_fetch( &next_fd, 1, __ATOMIC_SEQ_CST ); }
int hz_close( int fd ) { (void)fd; return 0; }
void hz_thread_detach(void) { }
void hz_thread_dump_all(void) { }
static int pads[4];
void horizon_pad_release( int p ) { __atomic_add_fetch( &pads[p], 1, __ATOMIC_SEQ_CST ); }
const char *horizon_chain_helper( const char *p ) { return strstr( p, "crash" ) ? "a helper program" : NULL; }

static __thread int joined;
static int horizon_thread_ended( pthread_t t ) { if (!joined) joined = !pthread_tryjoin_np( t, NULL ); return joined; }
static int join_stub( pthread_t t ) { (void)t; return 0; }
#define pthread_join( t, r ) join_stub( t )

/* the trampoline of nro_main.c: a new thread belongs to its creator's program */
struct begin { void *(*fn)( void * ); void *arg; int p; };
static void *tramp( void *a ) { struct begin b = *(struct begin *)a; free( a ); cur = b.p; return b.fn( b.arg ); }
static int create( pthread_t *t, const pthread_attr_t *attr, void *(*fn)( void * ), void *arg )
{
    struct begin *b = malloc( sizeof(*b) );
    *b = (struct begin){ fn, arg, cur };
    return pthread_create( t, attr, tramp, b );
}
#define pthread_create create
#include "../src/horizon_process.c"
#undef pthread_create

/* one block of .data and .bss for each copy */
static struct { char data[16]; } data[3] = { { "first" }, { "first" }, { "first" } };
static struct { long v[2]; } bss[3];
static int starts, drivers[3], jits[3], memory[3], rings[3], fd_seen;
static volatile int extra[3], stop_extra[3], hold;

static void *worker( void *arg )
{
    (void)arg;
    while (stop_extra[cur] != 1) usleep( 1000 );
    __atomic_sub_fetch( &extra[cur], 1, __ATOMIC_SEQ_CST );
    return NULL;
}

static void fake_main( int argc, char **argv )
{
    int p = cur;
    pthread_t t;

    assert( p && argc == 2 && !strcmp( argv[0], "wine" ) );
    assert( !strcmp( data[p].data, "first" ) && !bss[p].v[0] );  /* clean each time */
    strcpy( data[p].data, "dirty" );
    bss[p].v[0] = 1;
    fd_seen = horizon_process_socket();
    assert( horizon_getpid() == 1000 + p );
    __atomic_add_fetch( &starts, 1, __ATOMIC_SEQ_CST );
    if (!strcmp( argv[1], "threads" ) || !strcmp( argv[1], "stuck" ))
    {
        stop_extra[p] = 0;
        extra[p] = 1;
        create( &t, NULL, worker, NULL );
        pthread_detach( t );
    }
    if (!strcmp( argv[1], "fatal" )) horizon_instance__exit( 1 );
    while (hold && !strcmp( argv[1], "wait" )) usleep( 1000 );
    if (!strcmp( argv[1], "stuck" )) stop_extra[p] = -2;
    horizon_process_exit( 0 );
}
static int libs(void) { return 0; }
static void ring(void)
{
    int p = cur ? cur : 0;
    rings[p]++;
    if (stop_extra[p] != -2) stop_extra[p] = 1;
}
static int running(void) { return extra[cur]; }
static void rel_drivers(void) { drivers[cur]++; }
static int rel_jit(void) { assert( drivers[cur] ); return ++jits[cur]; }
static void rel_memory(void) { assert( !extra[cur] ); memory[cur]++; }
#define COPY(i) const struct horizon_instance horizon_instance_##i = { fake_main, libs, ring, running, rel_drivers, rel_jit, \
    rel_memory, data[i].data, data[i].data + 16, (char *)&bss[i], (char *)(&bss[i] + 1) }
COPY(0); COPY(1); COPY(2);

static int run( char *mode )
{
    char **argv = calloc( 3, sizeof(char *) );
    argv[0] = (char *)"wine";
    argv[1] = mode;
    return horizon_process_start( argv, 5 );
}
static void wait_free( int p ) { int i; for (i = 0; i < 9000 && horizon_process_alive( 1000 + p ); i++) usleep( 1000 ); assert( i < 9000 ); }

static void check_parts(void)
{
    char *base = (char *)0x100000000, *last = base;
    void *start = base, *end = base + 0x8000000;

    horizon_process_part( &start, &end );            /* off: all of it */
    assert( start == base && end == base + 0x8000000 );
    setenv( "SG_PROCESSES", "1", 1 );
    for (cur = 0; cur < HORIZON_INSTANCES; cur++)
    {
        start = base;
        end = base + 0x8000000;
        horizon_process_part( &start, &end );
        assert( (char *)start >= last && (char *)end > (char *)start && (char *)end <= base + 0x8000000 );
        assert( !((size_t)start & 0xffff) && !((size_t)end & 0xffff) );
        last = end;
    }
    cur = 0;
    unsetenv( "SG_PROCESSES" );
}

int main(void)
{
    int i;

    check_parts();
    assert( !horizon_processes_enabled() );
    horizon_process_exit( 0 );                       /* off: returns at once */
    setenv( "SG_PROCESSES", "1", 1 );
    assert( horizon_process_refusal( "C:\\windows\\explorer.exe" ) && horizon_process_refusal( "Z:\\g\\crash.exe" ) );
    assert( !horizon_process_refusal( "Z:\\g\\game.exe" ) );

    for (i = 1; i <= 5; i++)                         /* the same copy, clean each time */
    {
        assert( !run( i % 2 ? "quick" : "threads" ) );
        assert( cur == 0 );
        wait_free( 1 );
        assert( starts == i && drivers[1] == i && jits[1] == i && memory[1] == i && closed[1] == i && pads[1] == i && fd_seen > 1000 );
    }
    assert( !strcmp( data[1].data, "first" ) && !bss[1].v[0] );
    assert( !run( "fatal" ) );
    wait_free( 1 );

    hold = 1;                                        /* two at once, no room for a third */
    assert( !run( "wait" ) && !run( "wait" ) );
    assert( run( "quick" ) == EAGAIN );
    while (starts != 8) usleep( 1000 );
    horizon_process_killed( 1001 );
    usleep( 100000 );
    assert( rings[1] );
    hold = 0;
    horizon_process_exit( 0 );                       /* the first one waits for both */
    assert( !horizon_process_alive( 1001 ) && !horizon_process_alive( 1002 ) && rings[0] );

    assert( !run( "stuck" ) );                       /* its memory stays and its copy is not used again */
    horizon_process_exit( 0 );
    while (slots[1].state != STUCK) usleep( 1000 );
    assert( memory[1] == 7 && closed[1] == 8 && pads[1] == 8 );
    assert( !run( "quick" ) );
    wait_free( 2 );
    assert( horizon_process_alive( 1001 ) );
    puts( "process ok" );
    return 0;
}
