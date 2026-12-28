/* libounce can't detach threads, so they kept their stack for good. PTHREAD_CREATE_DETACHED is 0, the
 * default, so it can't be seen. */
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#ifdef __SWITCH__
#include <pthread.h>
#include <stdio.h>
#include <switch.h>
#endif

struct detached { struct detached *next; pthread_t thread; };

static Mutex detached_lock;
static struct detached *detached_list;
static int detached_waiting, detached_released;

void hz_detached_stats( int *waiting, int *released )
{
    mutexLock( &detached_lock );
    *waiting = detached_waiting;
    *released = detached_released;
    mutexUnlock( &detached_lock );
}

/* before each pthread_create */
void hz_detached_reap(void)
{
    struct detached **pp, *d, *ended = NULL;

    mutexLock( &detached_lock );
    for (pp = &detached_list; (d = *pp);)
    {
        /* struct __pthread_t starts with libnx's Thread */
        if (R_FAILED( svcWaitSynchronizationSingle( ((Thread *)d->thread)->handle, 0 ) ))
        {
            pp = &d->next;
            continue;
        }
        *pp = d->next;
        d->next = ended;
        ended = d;
        detached_waiting--;
        detached_released++;
    }
    mutexUnlock( &detached_lock );
    while ((d = ended))
    {
        ended = d->next;
        pthread_join( d->thread, NULL );
        free( d );
    }
}

int __syscall_thread_detach( struct __pthread_t *thread )  /* newlib's pthread_detach calls it when it exists */
{
    struct detached *d;

    if (thread == (struct __pthread_t *)~(uintptr_t)0) return 0;  /* libounce's value for the main thread */
    if (!(d = malloc( sizeof(*d) ))) return ENOMEM;
    d->thread = thread;
    mutexLock( &detached_lock );
    d->next = detached_list;
    detached_list = d;
    detached_waiting++;
    mutexUnlock( &detached_lock );
    return 0;
}

#ifdef __SWITCH__
/* pthread_create always says ENOMEM, so log the real error */
extern Result __real_threadCreate( Thread *t, ThreadFunc entry, void *arg, void *stack, size_t size, int prio, int cpu );

Result __wrap_threadCreate( Thread *t, ThreadFunc entry, void *arg, void *stack, size_t size, int prio, int cpu )
{
    static int logged;
    Result rc = __real_threadCreate( t, entry, arg, stack, size, prio, cpu );

    if (R_FAILED( rc ) && __atomic_fetch_add( &logged, 1, __ATOMIC_RELAXED ) < 8)
    {
        int waiting, released;
        u64 left = 0;
        svcGetInfo( &left, InfoType_FreeThreadCount, CUR_PROCESS_HANDLE, 0 );
        hz_detached_stats( &waiting, &released );
        fprintf( stderr, "nro: threadCreate failed: rc %#x, stack %zu KB, %lu threads left, heap %zu MiB free, detached %d waiting %d released\n",
                 rc, size >> 10, (unsigned long)left, heapGetFreeSize() >> 20, waiting, released );
    }
    return rc;
}
#endif
