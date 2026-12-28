/* The exit needs to know what each thread waits on, and the kernel hides it. A slot is held only during the
 * wait. */
#include <stdint.h>

static struct { uint32_t handle; uintptr_t cv, mutex; } cond_waits[256];
#define NSLOTS (sizeof(cond_waits) / sizeof(cond_waits[0]))

int hz_cond_wait_begin( uint32_t handle, uintptr_t cv, uintptr_t mutex )
{
    unsigned i;
    for (i = 0; i < NSLOTS; i++)
    {
        unsigned s = (handle + i) % NSLOTS;
        uint32_t zero = 0;
        if (__atomic_load_n( &cond_waits[s].handle, __ATOMIC_RELAXED )) continue;
        if (!__atomic_compare_exchange_n( &cond_waits[s].handle, &zero, handle, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED )) continue;
        __atomic_store_n( &cond_waits[s].mutex, mutex, __ATOMIC_RELAXED );
        __atomic_store_n( &cond_waits[s].cv, cv, __ATOMIC_RELEASE );
        return s;
    }
    return -1;
}

void hz_cond_wait_end( int s )
{
    if (s < 0) return;
    __atomic_store_n( &cond_waits[s].cv, 0, __ATOMIC_RELAXED );
    __atomic_store_n( &cond_waits[s].handle, 0, __ATOMIC_RELEASE );
}

/* the thread is paused */
int hz_cond_wait_lookup( uintptr_t handle, uintptr_t *cv, uintptr_t *mutex )
{
    unsigned s;
    for (s = 0; s < NSLOTS; s++)
    {
        if (__atomic_load_n( &cond_waits[s].handle, __ATOMIC_ACQUIRE ) != (uint32_t)handle) continue;
        *cv = __atomic_load_n( &cond_waits[s].cv, __ATOMIC_ACQUIRE );
        *mutex = __atomic_load_n( &cond_waits[s].mutex, __ATOMIC_RELAXED );
        return 0;
    }
    return -1;
}
