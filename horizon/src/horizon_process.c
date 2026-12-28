/* Windows programs that run at the same time, with SG_PROCESSES=1. See horizon_process.h. Build without
 * -include horizon.h. */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>
#include <hzposix.h>
#include "horizon_process.h"

#define FIRST_PID  1000
#define MAIN_STACK (1024 * 1024)
#define END_MS     5000   /* for the threads of a program that ended to leave */

extern const char *horizon_chain_helper( const char *path );   /* horizon_chain.c */
extern void horizon_pad_release( int process );                /* horizon_video.c */

static const struct horizon_instance *const instances[HORIZON_INSTANCES] =
    { &horizon_instance_0, &horizon_instance_1, &horizon_instance_2 };

enum { FREE, STARTING, RUNNING, ENDED, STUCK };  /* STUCK: a thread never left, the copy can't be used again */

static struct slot
{
    int state, status, socket, registered;
    volatile int killed;
    char **argv;
    char *first_data;        /* its .data before the first program */
    pthread_t main;
} slots[HORIZON_INSTANCES] = { { RUNNING } };

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;

#ifndef HORIZON_PROCESS_TEST
/* newlib's thread starts with libnx's */
int horizon_thread_ended( pthread_t thread )
{
    return R_SUCCEEDED( svcWaitSynchronizationSingle( ((Thread *)thread)->handle, 0 ) );
}
#endif

int horizon_processes_enabled(void)
{
    const char *on = getenv( "SG_PROCESSES" );
    return on && on[0] == '1';
}

int horizon_getpid(void) { return FIRST_PID + hz_process(); }

/* Each Wine reserves a whole region for itself, so programs that share one get a part each. */
void horizon_process_part( void **start, void **end )
{
    size_t part;

    if (!horizon_processes_enabled()) return;
    part = ((char *)*end - (char *)*start) / HORIZON_INSTANCES & ~(size_t)0xffff;
    *start = (char *)*start + part * hz_process();
    *end = (char *)*start + part;
}

/* the socket its parent made for it, -1 for the first program */
int horizon_process_socket(void)
{
    int p = hz_process();
    return p ? slots[p].socket : -1;
}

/* the server ended its threads, but Horizon has no signal to tell them */
void horizon_process_killed( int pid )
{
    int p = pid - FIRST_PID;
    if (p >= 0 && p < HORIZON_INSTANCES) slots[p].killed = 1;
}

int horizon_process_alive( int pid )
{
    int p = pid - FIRST_PID;
    return p >= 0 && p < HORIZON_INSTANCES && slots[p].state != FREE;
}

static void reap( int p )
{
    const struct horizon_instance *in = instances[p];
    int ms, left = 1;

    /* a thread may hold a lock the others need, so let them leave by themselves */
    for (ms = 0; ms < END_MS; ms += 10)
    {
        left = in->running() + !horizon_thread_ended( slots[p].main );
        if (!left) break;
        if (!(ms % 50)) in->ring();
        svcSleepThread( 10000000 );
    }
    if (left)
    {
        fprintf( stderr, "nro: process %d: %d threads did not end, its memory stays\n", p, left );
        hz_thread_dump_all();
        hz_close_process( p );   /* the server must see it gone */
    }
    else
    {
        int jits;
        pthread_join( slots[p].main, NULL );
        in->release_drivers();
        jits = in->release_jit();
        in->release_memory();
        hz_close_process( p );
        /* shortcut: its malloc memory stays, find a way to tell it apart when games start many programs */
        memcpy( in->data, slots[p].first_data, in->data_end - in->data );
        memset( in->bss, 0, in->bss_end - in->bss );
        fprintf( stderr, "nro: process %d: released, %d JIT regions, %d ms\n", p, jits, ms );
    }
    horizon_pad_release( p );
    pthread_mutex_lock( &lock );
    slots[p].state = left ? STUCK : FREE;
    pthread_cond_broadcast( &changed );
    pthread_mutex_unlock( &lock );
}

static void *run_main( void *arg )
{
    struct slot *s = &slots[(intptr_t)arg];
    int argc = 0;

    while (s->argv[argc]) argc++;
    instances[(intptr_t)arg]->main( argc, s->argv );
    return NULL;
}

static void *supervise( void *arg )
{
    int p = (intptr_t)arg;
    pthread_attr_t attr;
    struct slot *s = &slots[p];
    int err;

    if (!s->registered && instances[p]->register_libs()) fprintf( stderr, "nro: process %d: no unix libraries\n", p );
    s->registered = 1;
    pthread_attr_init( &attr );
    pthread_attr_setstacksize( &attr, MAIN_STACK );
    err = pthread_create( &s->main, &attr, run_main, arg );
    pthread_attr_destroy( &attr );
    if (err)
    {
        fprintf( stderr, "nro: process %d: no thread: %d\n", p, err );
        hz_close_process( p );   /* the parent's wait ends */
        pthread_mutex_lock( &lock );
        s->state = FREE;
        pthread_cond_broadcast( &changed );
        pthread_mutex_unlock( &lock );
        return NULL;
    }
    pthread_mutex_lock( &lock );
    if (s->state == STARTING) s->state = RUNNING;
    while (s->state != ENDED)
    {
        pthread_mutex_unlock( &lock );
        svcSleepThread( 20000000 );
        if (s->killed) instances[p]->ring();
        pthread_mutex_lock( &lock );
    }
    pthread_mutex_unlock( &lock );
    reap( p );
    return NULL;
}

/* argv is ours from here. 0, or an errno. The caller keeps its socket. */
int horizon_process_start( char **argv, int socket )
{
    pthread_t thread;
    pthread_attr_t attr;
    size_t size;
    int p, err = 0, parent = hz_process();

    pthread_mutex_lock( &lock );
    for (p = 1; p < HORIZON_INSTANCES && slots[p].state != FREE; p++) ;
    if (p == HORIZON_INSTANCES) err = EAGAIN;
    else
    {
        size = instances[p]->data_end - instances[p]->data;
        if (!slots[p].first_data)
        {
            if ((slots[p].first_data = malloc( size ))) memcpy( slots[p].first_data, instances[p]->data, size );
            else err = ENOMEM;
        }
        if (!err)
        {
            slots[p].argv = argv;
            slots[p].killed = 0;
            hz_process_set( p );   /* the new fd and the new thread are the child's */
            if ((slots[p].socket = hz_dup( socket )) < 0) err = errno;
            else
            {
                slots[p].state = STARTING;
                pthread_attr_init( &attr );
                pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_DETACHED );
                pthread_attr_setstacksize( &attr, 0x20000 );
                if ((err = pthread_create( &thread, &attr, supervise, (void *)(intptr_t)p )))
                {
                    hz_close( slots[p].socket );
                    slots[p].state = FREE;
                }
                else pthread_detach( thread );
                pthread_attr_destroy( &attr );
            }
            hz_process_set( parent );
        }
    }
    pthread_mutex_unlock( &lock );
    fprintf( stderr, "nro: process %d starts process %d: %s: %d\n", parent, p, argv[1] ? argv[1] : "?", err );
    return err;
}

/* Why it won't start, NULL if it will. Takes a Windows path. */
const char *horizon_process_refusal( const char *path )
{
    /* shortcut: Windows' own programs don't start, allow them when a launcher needs one */
    if (!strncasecmp( path, "\\??\\C:\\windows\\", 15 ) || !strncasecmp( path, "C:\\windows\\", 11 )) return "part of Windows";
    return horizon_chain_helper( path );
}

/* Returns only for the first program, once the others are gone. */
void horizon_process_exit( int status )
{
    int p = hz_process(), i, left;

    if (p)
    {
        pthread_mutex_lock( &lock );
        fprintf( stderr, "nro: process %d ends with status %d\n", p, status );
        slots[p].status = status;
        slots[p].state = ENDED;
        pthread_mutex_unlock( &lock );
        hz_thread_detach();
        pthread_exit( NULL );
    }
    if (!horizon_processes_enabled()) return;
    /* shortcut: its memory stays until the others end, release it here if a game runs short */
    for (;;)
    {
        pthread_mutex_lock( &lock );
        for (i = 1, left = 0; i < HORIZON_INSTANCES; i++) left += slots[i].state != FREE && slots[i].state != STUCK;
        pthread_mutex_unlock( &lock );
        if (!left) return;
        instances[0]->ring();
        svcSleepThread( 50000000 );
    }
}

/* fatal errors in a copy of Wine, build.sh renames its exit and _exit */
void horizon_instance_exit( int status ) __attribute__((noreturn));
void horizon_instance_exit( int status )
{
    if (hz_process()) horizon_process_exit( status );
    exit( status );
}
void horizon_instance__exit( int status ) __attribute__((noreturn, alias("horizon_instance_exit")));

/* at the end of everything, other threads are paused */
void horizon_process_release_drivers(void)
{
    int p;
    for (p = 0; p < HORIZON_INSTANCES; p++) if (slots[p].state != FREE) instances[p]->release_drivers();
}

int horizon_process_release_jits(void)
{
    int p, n = 0;
    for (p = 0; p < HORIZON_INSTANCES; p++) if (slots[p].state != FREE) n += instances[p]->release_jit();
    return n;
}

void horizon_process_main( int argc, char *argv[] ) { instances[0]->main( argc, argv ); }
int horizon_process_register_libs(void) { return instances[0]->register_libs(); }

