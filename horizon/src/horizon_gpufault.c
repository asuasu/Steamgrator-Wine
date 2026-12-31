/* When the GPU channel dies the driver only logs an error number. With HZ_GPU_FAULT=1 the details go to
 * gpu-fault.bin, for tools/gpu_fault.py. Off by default, it follows every submission. */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_RANGES 4096
#define MAX_MAPS   8192
#define RING       32      /* submissions kept */
#define RING_SPANS 128     /* command buffers kept of each */
#define MAX_CODE   128
#define MAX_QMDS   512     /* compute dispatches */
#define CODE_SIZE  0x4000
#define PUSH_MAX   (1u << 20)
#define FILE_MAX   (24u << 20)

struct range { uint32_t id; uint64_t cpu, size; };
struct map { uint64_t va, size, cpu; };
struct submission { uint32_t target, count, result, fd; uint64_t span[RING_SPANS]; };

static struct range ranges[MAX_RANGES];
static struct map maps[MAX_MAPS];
static unsigned nb_ranges, nb_maps, lost;
static struct submission ring[RING];
static unsigned ring_pos;
static uint64_t code[MAX_CODE], qmds[MAX_QMDS];
static unsigned nb_code, nb_qmds;

static void range_add( uint32_t id, uint64_t cpu, uint64_t size )
{
    if (nb_ranges == MAX_RANGES) lost++;
    else ranges[nb_ranges++] = (struct range){ id, cpu, size };
}

static void range_remove( uint32_t id )
{
    unsigned i;
    for (i = nb_ranges; i--; )
        if (ranges[i].id == id)
        {
            ranges[i] = ranges[--nb_ranges];
            return;
        }
}

static void map_remove( uint64_t va, uint64_t size )
{
    uint64_t end = va + size;
    unsigned i;
    for (i = nb_maps; i--; )
    {
        struct map *m = &maps[i], tail = *m;
        uint64_t m_end = m->va + m->size;
        if (m->va >= end || m_end <= va) continue;
        if (m->va < va) m->size = va - m->va;
        else *m = maps[--nb_maps];
        if (m_end <= end) continue;
        tail.cpu += end - tail.va;
        tail.va = end;
        tail.size = m_end - end;
        if (nb_maps == MAX_MAPS) lost++;
        else maps[nb_maps++] = tail;
    }
}

static void map_add( uint64_t va, uint64_t size, uint32_t id, uint64_t offset )
{
    unsigned i;
    map_remove( va, size );
    for (i = 0; i < nb_ranges && ranges[i].id != id; i++) {}
    if (i == nb_ranges || nb_maps == MAX_MAPS) lost++;
    else maps[nb_maps++] = (struct map){ va, size, ranges[i].cpu + offset };
}

/* CPU address of a GPU one, *size is cut to what is mapped */
static uint64_t map_find( uint64_t va, uint32_t *size )
{
    unsigned i;
    for (i = 0; i < nb_maps; i++)
    {
        uint64_t left;
        if (va < maps[i].va || va - maps[i].va >= maps[i].size) continue;
        left = maps[i].size - (va - maps[i].va);
        if (*size > left) *size = left;
        return maps[i].cpu + (va - maps[i].va);
    }
    return 0;
}

static void code_add( uint64_t va )
{
    unsigned i;
    for (i = 0; i < nb_code; i++) if (code[i] == va) return;
    if (nb_code < MAX_CODE) code[nb_code++] = va;
}

/* SET_PIPELINE_PROGRAM_ADDRESS_A/B(0..5) of the 3D class on subchannel 0, SEND_PCAS_A of the compute class on 1 */
static void find_code( const uint32_t *p, uint32_t words )
{
    uint32_t i = 0, high = 0, high_mthd = 0;
    while (i < words)
    {
        uint32_t h = p[i++], op = h >> 29, count = (h >> 16) & 0x1fff, mthd = (h & 0xfff) << 2, n;
        if (op == 4 || !op) continue;  /* the data is in the header, or padding */
        for (n = 0; n < count && i < words; n++, i++)
        {
            uint32_t m = op == 1 ? mthd + 4 * n : op == 5 && n ? mthd + 4 : mthd;
            if (((h >> 13) & 7) == 1 && m == 0x2b4 && nb_qmds < MAX_QMDS) qmds[nb_qmds++] = (uint64_t)p[i] << 8;
            if ((h >> 13) & 7 || m < 0x2000 || m >= 0x2180) continue;
            if ((m & 0x3f) == 0x14) { high = p[i] & 0xff; high_mthd = m; }
            else if ((m & 0x3f) == 0x18 && high_mthd == m - 4) code_add( (uint64_t)high << 32 | p[i] );
        }
    }
}

/* shader local memory of the compute class: address, bytes per TPC, and the submission that set them */
static uint32_t slm[5];

static void find_slm( const uint32_t *p, uint32_t words, uint32_t target )
{
    uint32_t i = 0;
    while (i < words)
    {
        uint32_t h = p[i++], op = h >> 29, count = (h >> 16) & 0x1fff, mthd = (h & 0xfff) << 2;
        if (op == 4 || !op) continue;
        if (op == 1 && ((h >> 13) & 7) == 1 && count >= 2 && i + 2 <= words && (mthd == 0x790 || mthd == 0x2e4))
        {
            memcpy( slm + (mthd == 0x790 ? 0 : 2), p + i, 8 );
            slm[4] = target;
        }
        i += count;
    }
}

#ifndef HORIZON_GPUFAULT_TEST
#include <switch.h>
#include <switch2/services/gsv.h>

#define CHANNEL_SUBMIT 0xc018481b
#define CHANNEL_NOTIFICATION 0xc0104817
#define STATE_MAX 1024    /* the driver sets its pools and local memory in a short command buffer */
#define FAULT_FILE "sdmc:/steamgrator/gpu-fault.bin"

extern void hz_logf( const char *fmt, ... );

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int reported;

static int enabled(void)
{
    static int on = -1;
    if (on < 0)
    {
        const char *s = getenv( "HZ_GPU_FAULT" );
        on = s && atoi( s ) > 0;
    }
    return on;
}

/* reading an unmapped page would end the game before the file is complete */
static int readable( uint64_t addr, uint64_t size )
{
    uint64_t end = addr + size;
    while (addr < end)
    {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED( svcQueryMemory( &mi, &pi, addr ) ) || !mi.type || !(mi.perm & Perm_R)) return 0;
        addr = mi.addr + mi.size;
    }
    return 1;
}

/* from the driver built with tools/ouncevk/debug/crumbs.patch, only with OUNCEVK_CRUMBS set */
#define CRUMB_COUNT 32768
static struct { uint64_t va; const uint32_t *map; } crumbs[4];

void hz_gpu_crumbs( uint64_t va, const uint32_t *map )
{
    unsigned i;
    pthread_mutex_lock( &lock );
    for (i = 0; i < 4; i++)
        if (map ? !crumbs[i].map : crumbs[i].map && crumbs[i].va == va)
        {
            crumbs[i].va = va;
            crumbs[i].map = map;
            break;
        }
    pthread_mutex_unlock( &lock );
    hz_logf( "nro: GPU completion numbers %s at %#llx", map ? "on" : "off", (unsigned long long)va );
}

static uint32_t written;

static void put( FILE *f, const char *tag, uint64_t va, const void *data, uint32_t size )
{
    static uint8_t copy[0x10000];
    uint32_t i, n;
    if (written + size > FILE_MAX) return;
    written += size + 16;
    fwrite( tag, 4, 1, f );
    fwrite( &size, 4, 1, f );
    fwrite( &va, 8, 1, f );
    for (i = 0; i < size; i += n)  /* the file service cannot read the driver's uncached pages */
    {
        n = size - i < sizeof(copy) ? size - i : sizeof(copy);
        memcpy( copy, (const uint8_t *)data + i, n );
        fwrite( copy, 1, n, f );
    }
}

static void put_gpu( FILE *f, const char *tag, uint64_t va, uint32_t size )
{
    uint64_t cpu = map_find( va, &size );
    if (cpu && readable( cpu, size )) put( f, tag, va, (void *)cpu, size );
    else put( f, "MISS", va, tag, 4 );
}

/* a dispatch (QMD 3.0) and the constant buffers it binds */
static void put_qmd( FILE *f, uint64_t va )
{
    uint32_t size = 256, q[64], i;
    uint64_t cpu = map_find( va, &size );
    if (!cpu || size < 256 || !readable( cpu, 256 ))
    {
        put( f, "MISS", va, "QMD ", 4 );
        return;
    }
    memcpy( q, (void *)cpu, sizeof(q) );
    put( f, "QMD ", va, q, sizeof(q) );
    code_add( (uint64_t)(q[49] & 0x1ffff) << 32 | q[48] );
    for (i = 0; i < 8; i++)
    {
        uint32_t cb_size = (q[33 + 2 * i] >> 19) << 4;
        if (!(q[20] >> i & 1)) continue;
        if (cb_size > 0x1000) cb_size = 0x1000;
        put_gpu( f, "CBUF", (uint64_t)(q[33 + 2 * i] & 0x1ffff) << 32 | q[32 + 2 * i], cb_size );
    }
}

static void report( u32 fd, const char *why )
{
    NvNotification note = {0};
    NvError err = {0};
    Result rc_note, rc_err;
    unsigned i, j;
    FILE *f;

    pthread_mutex_lock( &lock );
    if (reported++)
    {
        pthread_mutex_unlock( &lock );
        return;
    }
    rc_note = nvioctlChannel_GetErrorNotification( fd, &note );
    rc_err = nvioctlChannel_GetErrorInfo( fd, &err );
    hz_logf( "nro: GPU fault (%s): notification rc %#x error %#x detail %#x status %#x, details rc %#x type %u",
             why, rc_note, note.info32, note.info16, note.status, rc_err, err.type );
    for (i = 0; i < 31; i += 8)
    {
        u32 w[8] = {0};
        memcpy( w, err.info + i, (31 - i < 8 ? 31 - i : 8) * 4 );
        hz_logf( "nro: GPU fault info %2u: %08x %08x %08x %08x %08x %08x %08x %08x", i,
                 w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7] );
    }
    if ((f = fopen( FAULT_FILE, "wb" )))
    {
        put( f, "NOTE", rc_note, &note, sizeof(note) );
        put( f, "INFO", rc_err, &err, sizeof(err) );
        put( f, "SLM ", 0, slm, sizeof(slm) );
        for (i = 0; i < 4; i++)
            if (crumbs[i].map) put( f, "CRUM", crumbs[i].va, crumbs[i].map, CRUMB_COUNT * 4 );
        put( f, "MAPS", 0, maps, nb_maps * sizeof(maps[0]) );
        fflush( f );  /* the game may exit during the rest */
        for (i = 0; i < RING; i++)  /* newest first, in case the end is lost */
        {
            struct submission *s = &ring[(ring_pos + 2 * RING - 1 - i) % RING];
            if (!s->count) continue;
            put( f, "SUBM", s->target, s, 16 );
            for (j = 0; j < s->count && j < RING_SPANS; j++)
            {
                uint64_t va = s->span[j] & 0xfffffffffc;
                uint32_t size = ((s->span[j] >> 42) & 0x1fffff) * 4;
                uint64_t cpu;
                if (size > PUSH_MAX) size = PUSH_MAX;
                if ((cpu = map_find( va, &size )) && readable( cpu, size )) find_code( (void *)cpu, size / 4 );
                put_gpu( f, "PUSH", va, size );
            }
        }
        for (i = 0; i < nb_code; i++) put_gpu( f, "CODE", code[i], CODE_SIZE );
        nb_code = 0;  /* the compute shaders get a list of their own */
        for (i = 0; i < nb_qmds; i++) put_qmd( f, qmds[i] );
        for (i = 0; i < nb_code; i++) put_gpu( f, "CCOD", code[i], CODE_SIZE );
        fclose( f );
    }
    hz_logf( "nro: GPU fault: %s, %u KB, %u compute shaders, %u maps, %u not tracked", f ? FAULT_FILE : "no file",
             written >> 10, nb_code, nb_maps, lost );
    pthread_mutex_unlock( &lock );
}

Result hz_gpu_nvIoctl( u32 fd, u32 request, void *arg )
{
    Result rc = nvIoctl( fd, request, arg );
    if (request == CHANNEL_NOTIFICATION && enabled() && R_SUCCEEDED( rc ) && ((NvNotification *)arg)->status)
        report( fd, "channel error" );
    return rc;
}

extern int hz_waitlog_on(void);
extern void hz_waitlog_add( int kind, uint64_t start, uint64_t object, uint64_t extra, uint64_t timeout );

Result hz_gpu_nvIoctl2( u32 fd, u32 request, void *arg, const void *in, size_t in_size )
{
    u64 start = armGetSystemTick();
    Result rc = nvIoctl2( fd, request, arg, in, in_size );
    if (request == CHANNEL_SUBMIT && hz_waitlog_on()) hz_waitlog_add( 4, start, fd, ((u32 *)arg)[5], 0 );
    if (request == CHANNEL_SUBMIT && enabled())
    {
        struct submission *s;
        unsigned i;
        pthread_mutex_lock( &lock );
        s = &ring[ring_pos++ % RING];
        s->target = ((u32 *)arg)[5];
        s->count = in_size / 8;
        s->result = rc;
        s->fd = fd;
        memcpy( s->span, in, in_size < sizeof(s->span) ? in_size : sizeof(s->span) );
        for (i = 0; i < s->count && i < RING_SPANS; i++)
        {
            uint32_t size = ((s->span[i] >> 42) & 0x1fffff) * 4;
            uint64_t cpu;
            if (size <= STATE_MAX && (cpu = map_find( s->span[i] & 0xfffffffffc, &size )))
                find_slm( (void *)cpu, size / 4, s->target );
        }
        pthread_mutex_unlock( &lock );
        if (R_FAILED( rc )) report( fd, "submission refused" );
    }
    return rc;
}

Result hz_gpu_gsvGpuRegisterMemory( GsvGpu *g, u64 address, u64 size, u8 client, u32 *id )
{
    Result rc = gsvGpuRegisterMemory( g, address, size, client, id );
    if (!enabled()) return rc;
    pthread_mutex_lock( &lock );
    if (R_SUCCEEDED( rc )) range_add( *id, address, size );
    pthread_mutex_unlock( &lock );
    return rc;
}

Result hz_gpu_gsvGpuUnregisterMemory( GsvGpu *g, u32 id, u32 slot )
{
    if (!enabled()) return gsvGpuUnregisterMemory( g, id, slot );
    pthread_mutex_lock( &lock );
    range_remove( id );
    pthread_mutex_unlock( &lock );
    return gsvGpuUnregisterMemory( g, id, slot );
}

Result hz_gpu_gsvGpuMap( GsvGpu *g, const GsvGpuMapping *m, u32 slot, u8 *kind )
{
    Result rc = gsvGpuMap( g, m, slot, kind );
    if (!enabled()) return rc;
    pthread_mutex_lock( &lock );
    if (R_SUCCEEDED( rc )) map_add( m->va, m->size, m->range_id, m->range_offset );
    pthread_mutex_unlock( &lock );
    return rc;
}

Result hz_gpu_gsvGpuUnmap( GsvGpu *g, u32 vm, u64 va, u64 size, u32 slot )
{
    if (!enabled()) return gsvGpuUnmap( g, vm, va, size, slot );
    pthread_mutex_lock( &lock );
    map_remove( va, size );
    pthread_mutex_unlock( &lock );
    return gsvGpuUnmap( g, vm, va, size, slot );
}
#endif
