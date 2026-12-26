/* The wineserver as a thread of the game's process. No master socket: clients arrive through a pipe.
 * Build without -include horizon.h. */
#include <errno.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <hzposix.h>

extern int horizon_wineserver_main( int argc, char *argv[] );  /* server/main.c, __horizon__ */

static int conn[2] = { -1, -1 };
static pthread_once_t start_once = PTHREAD_ONCE_INIT;
static int start_error;
static pthread_t server_thread;

int horizon_server_master_fd(void)
{
    return conn[0];
}

static volatile int server_done;

static void *server_main( void *arg )
{
    static char arg0[] = "wineserver", arg1[] = "-f";  /* -f: foreground, no fork */
    static char *argv[] = { arg0, arg1, NULL };

    (void)arg;
    hz_thread_attach();
    horizon_wineserver_main( 2, argv );
    hz_thread_detach();
    __atomic_store_n( &server_done, 1, __ATOMIC_RELEASE );
    return NULL;
}

/* build.sh renames the server's exit() to this: a real exit would end the game too. Ends only the server thread. */
void horizon_server_exit( int status ) __attribute__((noreturn));
void horizon_server_exit( int status )
{
    if (!server_thread || !pthread_equal( pthread_self(), server_thread )) exit( status );
    fprintf( stderr, "wineserver: horizon: exit(%d) ends the server thread\n", status );
    hz_thread_detach();
    __atomic_store_n( &server_done, 1, __ATOMIC_RELEASE );
    pthread_exit( NULL );
}

/* atexit: stop the server before libnx unmounts sdmc, or it closes files on a device that is gone.
 * Waits at most 2 s. */
static void horizon_server_stop(void)
{
    static const int stop = -1;
    const struct timespec tick = { 0, 1000000 };  /* 1 ms */
    int i;

    if (!__atomic_load_n( &server_done, __ATOMIC_ACQUIRE ))
    {
        if (hz_write( conn[1], &stop, sizeof(stop) ) != (hz_ssize_t)sizeof(stop)) return;
        for (i = 0; i < 2000 && !__atomic_load_n( &server_done, __ATOMIC_ACQUIRE ); i++)
            nanosleep( &tick, NULL );
        if (!__atomic_load_n( &server_done, __ATOMIC_ACQUIRE )) return;
    }
    pthread_join( server_thread, NULL );
}

static void start(void)
{
    if (hz_pipe( conn ))
    {
        start_error = errno;
        return;
    }
    /* TODO: a priority above the game's threads */
    if ((start_error = pthread_create( &server_thread, NULL, server_main, NULL )))
    {
        hz_close( conn[0] );
        hz_close( conn[1] );
        conn[0] = conn[1] = -1;
        return;
    }
    atexit( horizon_server_stop );
}

/* Runs once; the first server_connect calls it if the NRO didn't. 0, or -1 with errno. */
int horizon_server_start(void)
{
    pthread_once( &start_once, start );
    if (start_error)
    {
        errno = start_error;
        return -1;
    }
    return 0;
}

int horizon_server_connect(void)
{
    int sv[2];

    if (horizon_server_start()) return -1;
    if (hz_socketpair( HZ_AF_UNIX, HZ_SOCK_STREAM, 0, sv )) return -1;
    if (hz_write( conn[1], &sv[1], sizeof(sv[1]) ) != (hz_ssize_t)sizeof(sv[1]))
    {
        int err = errno;
        hz_close( sv[0] );
        hz_close( sv[1] );
        errno = err;
        return -1;
    }
    return sv[0];
}

/* KUSER_SHARED_DATA: Windows code reads it at this fixed address. Made by whoever asks first,
 * ntdll or the server. NULL if the address is taken. */
#define USD_ADDRESS ((void *)0x7ffe0000)
#define USD_SIZE    0x10000

static void *usd;
static pthread_once_t usd_once = PTHREAD_ONCE_INIT;

static void map_usd(void)
{
    void *p = hz_map_fixed( USD_ADDRESS, USD_SIZE, HZ_PROT_READ | HZ_PROT_WRITE );
    usd = p == HZ_MAP_FAILED ? NULL : p;
}

void *horizon_user_shared_data(void)
{
    pthread_once( &usd_once, map_usd );
    return usd;
}
