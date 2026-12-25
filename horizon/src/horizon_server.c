/* horizon_server.c: the wineserver as a thread of the game's process, and the memory it shares
 * with ntdll by plain pointer (horizon/README.md, "wineserver").
 *
 * Compiled WITHOUT -include horizon.h: hz_* directly.
 *
 * Connection model: there is no master socket in the filesystem. horizon_server_start makes an
 * hzposix pipe and starts the server thread, whose open_master_socket (server/request.c,
 * __horizon__) watches the pipe's read end. horizon_server_connect makes an hzposix socketpair,
 * writes the server's end (a process-wide fd number) into the pipe, where the server takes it as
 * an accepted connection, and returns the client's end to ntdll's server_connect. */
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

/* read end of the connection pipe, for the server's open_master_socket */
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
    /* main_loop returns when horizon_server_stop asks it to (patch 0024), or when the last user
     * is gone */
    horizon_wineserver_main( 2, argv );
    hz_thread_detach();
    __atomic_store_n( &server_done, 1, __ATOMIC_RELEASE );
    return NULL;
}

/* The server's own exit() calls (horizon/build.sh renames them in server.o to this): on Linux they end
 * the wineserver process; here they would end the game's, from the server thread. close_socket_timeout
 * did, once the last Wine process was gone (boot 31: the server thread ran the process exit and
 * returned to hbloader while the main thread still waited for it in horizon_server_stop). End only
 * the server thread. */
void horizon_server_exit( int status ) __attribute__((noreturn));
void horizon_server_exit( int status )
{
    if (!server_thread || !pthread_equal( pthread_self(), server_thread )) exit( status );
    fprintf( stderr, "wineserver: horizon: exit(%d) ends the server thread\n", status );
    hz_thread_detach();
    __atomic_store_n( &server_done, 1, __ATOMIC_RELEASE );
    pthread_exit( NULL );
}

/* atexit: the process is exiting (ntdll's process_exit_wrapper closed its server socket and called
 * exit). Stop the server thread before libnx's exit unmounts sdmc: the server would otherwise go on
 * closing the dead process's files (kill_process -> fd_destroy -> close) on a device that is gone
 * (crash 2168-0002 in _close_r, boot 19). Waits at most 2 s; past that, exit goes on anyway. */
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
    /* TODO: a priority above the game's threads (horizon/README.md); libounce's default for now */
    if ((start_error = pthread_create( &server_thread, NULL, server_main, NULL )))
    {
        hz_close( conn[0] );
        hz_close( conn[1] );
        conn[0] = conn[1] = -1;
        return;
    }
    atexit( horizon_server_stop );
}

/* Start the server thread (once). The NRO may call it before __wine_main; otherwise the first
 * server_connect does. 0, or -1 with errno. */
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

/* KUSER_SHARED_DATA: one fixed RW region at 0x7ffe0000, made by whichever of ntdll
 * (virtual_alloc_first_teb) and the server (create_user_data_mapping) asks first. The server
 * writes the time fields, Windows code reads them at the absolute address. NULL if the address
 * cannot be had (e.g. this run's stack region covers it): ntdll then stops with an error. */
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
