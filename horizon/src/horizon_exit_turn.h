/* Which thread leaves the NRO. hbloader keeps using the main thread's handle, so the next program crashes if
 * that thread is gone. */
#ifndef HORIZON_EXIT_TURN_H
#define HORIZON_EXIT_TURN_H

#define EXIT_MAIN_MS 10000   /* it may be stuck in a driver */

static unsigned int exit_owner;
static int exit_asked, exit_status;

/* 1: this thread leaves, with *status. 0: another one does. */
static int exit_turn( unsigned int self, int is_main, int *status )
{
    unsigned int none = 0;
    int ms;

    if (__atomic_load_n( &exit_owner, __ATOMIC_ACQUIRE ) == self) return 1;
    if (!is_main)
    {
        int first = 0;
        if (!__atomic_compare_exchange_n( &exit_asked, &first, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE )) return 0;
        exit_status = *status;
        __atomic_store_n( &exit_asked, 2, __ATOMIC_RELEASE );
        for (ms = 0; ms < EXIT_MAIN_MS && !__atomic_load_n( &exit_owner, __ATOMIC_ACQUIRE ); ms += 10)
            svcSleepThread( 10000000 );
    }
    return __atomic_compare_exchange_n( &exit_owner, &none, self, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE );
}

/* the main thread's program code is over, returns the status when another thread wants to leave */
static int exit_wait_asked(void)
{
    while (__atomic_load_n( &exit_asked, __ATOMIC_ACQUIRE ) != 2) svcSleepThread( 10000000 );
    return exit_status;
}

#endif
