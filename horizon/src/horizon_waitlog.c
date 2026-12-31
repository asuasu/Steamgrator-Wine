/* The sampling profiler shows that threads wait, but not on whom. Only with HZ_PROFILE, goes to waits.bin for
 * tools/wait_chain.py. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <switch.h>

#define EVENTS 65536
#define STACK 10
#define GUEST 4
#define GUEST_LO 0x140000000ull   /* where a Windows game's exe normally sits */
#define GUEST_HI 0x150000000ull
#define WAITS_FILE "sdmc:/steamgrator/waits.bin"

enum { EV_WAIT = 1, EV_WAKE, EV_READ, EV_SUBMIT };

struct event
{
    uint32_t kind, tid;
    uint64_t start, end, object;
    uint64_t extra;               /* wait: 1 = timed out; wake: how many; read: bytes */
    uint64_t timeout;
    uint64_t stack[STACK], guest[GUEST];
};

static struct event *events;
static _Atomic uint32_t next_event, writers;
static _Atomic int on;

extern void hz_logf( const char *fmt, ... );

/* Horizon can't catch a fault, so check before loading */
static int readable( uintptr_t a, uintptr_t block[2] )
{
    MemoryInfo mi;
    u32 pi;
    if (!a || (a & 7)) return 0;
    if (a >= block[0] && a + 16 <= block[1]) return 1;
    if (R_FAILED( svcQueryMemory( &mi, &pi, a ) ) || mi.type == MemType_Unmapped || !(mi.perm & Perm_R)) return 0;
    block[0] = mi.addr;
    block[1] = mi.addr + mi.size;
    return a + 16 <= block[1];
}

static void walk( struct event *e, uintptr_t fp )
{
    uintptr_t block[2] = { 0, 0 }, last = 0;
    int i, n;
    for (i = 0; i < STACK && readable( fp, block ); i++)
    {
        e->stack[i] = ((uintptr_t *)fp)[1];
        last = fp;
        fp = ((uintptr_t *)fp)[0];
    }
    /* the frame chain ends at the emulated code, whose return addresses are further up on the same stack */
    if (e->kind != EV_WAIT || !last) return;
    for (i = n = 0; i < 1024 && n < GUEST; i++)
    {
        uintptr_t a = last + 16 + i * 8, v;
        if (!readable( a, block )) break;
        v = *(uintptr_t *)a;
        if (v >= GUEST_LO && v < GUEST_HI) e->guest[n++] = v;
    }
}

int hz_waitlog_on(void) { return on; }

void hz_waitlog_add( int kind, uint64_t start, uint64_t object, uint64_t extra, uint64_t timeout )
{
    uint32_t i;
    u64 tid = 0;
    writers++;
    if (on && (i = next_event++) < EVENTS)
    {
        struct event *e = &events[i];
        memset( e, 0, sizeof(*e) );
        svcGetThreadId( &tid, CUR_THREAD_HANDLE );
        e->kind = kind;
        e->tid = tid;
        e->start = start;
        e->end = armGetSystemTick();
        e->object = object;
        e->extra = extra;
        e->timeout = timeout;
        walk( e, (uintptr_t)__builtin_frame_address( 0 ) );
    }
    writers--;
}

extern void __real_svcSignalProcessWideKey( u32 *key, s32 num );

void __wrap_svcSignalProcessWideKey( u32 *key, s32 num )
{
    if (on) hz_waitlog_add( EV_WAKE, armGetSystemTick(), (uintptr_t)key, (uint32_t)num, 0 );
    __real_svcSignalProcessWideKey( key, num );
}

void hz_waitlog_start(void)
{
    if (!events && !(events = malloc( EVENTS * sizeof(*events) ))) return;
    next_event = 0;
    on = 1;
}

void hz_waitlog_stop(void)
{
    uint32_t n, head[4];
    FILE *f;
    if (!on) return;
    on = 0;
    while (writers) svcSleepThread( 1000000 );
    n = next_event < EVENTS ? next_event : EVENTS;
    if (!(f = fopen( WAITS_FILE, "wb" ))) return;
    memcpy( head, "WLG1", 4 );
    head[1] = sizeof(struct event);
    head[2] = n;
    head[3] = armGetSystemTickFreq();
    fwrite( head, sizeof(head), 1, f );
    fwrite( events, sizeof(*events), n, f );
    fclose( f );
    hz_logf( "nro: waits: %u of %u events in %s", n, (unsigned)next_event, WAITS_FILE );
}
