/* libounce backend (Switch 2 homebrew under kaiHEN).
 *
 * Zero-fault design (horizon/README.md): on this console a memory fault is never delivered to the
 * process; any fault kills it (the hbloader host runs with enable_debug and the fault goes to
 * creport). So there is no exception handler here, nothing overrides __libnx_exception_handler or
 * the exception stack, and nothing in hzposix waits for a fault. The former exception -> signal
 * glue (ThreadExceptionDump -> ucontext, an asm resume) was removed for that reason; see git
 * history if fault recovery ever comes back (own NPDM, horizon/README.md). */
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <switch.h>
#include "backend.h"
#include "hzposix.h"

/* ---- memory ----------------------------------------------------------------------------------
 * The arena is one page-aligned block of the heap. Proven on hardware (sgprobe addrspace/pageperm):
 * the loader gives a ~8.9 GB heap override (malloc up to ~9 GB); svcSetMemoryPermission on heap
 * pages R<->RW works at ~4-5 us per call, Perm_None works, RX is refused (0xd801). Not used: the
 * alias region + svcMapPhysicalMemory (0xdc01 outside alias, untested inside; alias and stack
 * regions also move every launch). Consequence: the memory is backed from the start and never
 * returned; commit/decommit are permission changes. */
void *hzb_arena(size_t *size)
{
    size_t want = *size;
    int dflt = want == 0;
    if (dflt) want = (size_t)(heapGetFreeSize() / 2); /* the other half stays for malloc, GPU memory, FEX */
    for (;;) {
        want &= ~(size_t)(HZ_PAGE_SIZE - 1);
        if (want < 64 * HZ_PAGE_SIZE) return NULL;
        void *p = memalign(HZ_PAGE_SIZE, want);
        if (p) {
            if (R_SUCCEEDED(svcSetMemoryPermission(p, want, Perm_None))) { *size = want; return p; }
            free(p);
        }
        if (!dflt) return NULL;
        want /= 2; /* default size: back off until the heap gives it */
    }
}

/* The game's share: HZ_ARENA_PERCENT (the app's per-game memory bar, through launch.env) of the free
 * heap, or HZ_ARENA_MB (env.txt, wins). Without the lazy region it is the arena, all of it backed up
 * front (no faults, no overcommit; Dark Souls III commits ~4.3 GB at startup); with it, the memory the
 * lazy region can commit. The rest stays for malloc, the GPU driver and FEX. */
static size_t game_share(size_t free_heap)
{
    const char *mb = getenv( "HZ_ARENA_MB" ), *pct = getenv( "HZ_ARENA_PERCENT" );
    unsigned long p = pct && *pct ? strtoul( pct, NULL, 10 ) : 75;
    if (p < 10 || p > 95) p = 75;
    size_t want = mb && *mb ? (size_t)strtoull( mb, NULL, 10 ) << 20 : free_heap / 100 * p;
    return want > free_heap ? free_heap : want;
}

/* With the lazy region the arena only serves hz_mmap(NULL) users (Wine's tables, the wineserver, the
 * unix libs) and allocations Wine keeps below HZ_GUEST_VA_LIMIT: HZ_LOW_ARENA_MB, 128 MB by default (boot 1217u: Wine used 6 of its 768 MB there; 1218c: 42 of 512 MB accessible). */
size_t hzb_arena_default(void)
{
    size_t free_heap = (size_t)heapGetFreeSize();
    size_t want = game_share(free_heap);
    if (hzb_lazy_wanted()) {
        const char *e = getenv( "HZ_LOW_ARENA_MB" );
        want = (e && *e ? (size_t)strtoull( e, NULL, 10 ) : 128) << 20;
        if (want > free_heap / 2) want = free_heap / 2;  /* malloc keeps LAZY_HEAP_KEEP: 1 GB */
    }
    return want & ~(size_t)(HZ_PAGE_SIZE - 1);
}

/* ---- fixed-address memory through kaiHEN's RO ------------------------------------------------
 * Proven on hardware (spikes/fixedva, 2026-12-07): RO's MapJitImage maps heap source pages
 * (aligned_alloc(0x1000, size), inaccessible while mapped) at a destination WE choose in the ASLR
 * region, with one range {0, size, Perm_Rw}: 0x7ffe0000 64 KB, 0x140000000 2 MB, 0x200000000
 * 256 MB (533 us), 0x400000000 4 GB (9.3 ms). Memory type 0x9; the process itself can then
 * svcSetMemoryPermission R / None / RW on those pages (contents kept); UnmapJitCode undoes it.
 * Code memory SVCs (svcCreateCodeMemory/svcControlCodeMemory) are NOT in this process's NPDM and
 * calling an SVC outside the NPDM is fatal, so this is the only route. RO also caps a process at
 * 4096 maps: hzposix keeps few, large regions (HZ_FIXED_MAX).
 *
 * !!! COMMAND ID MISMATCH -- read before touching these numbers !!!
 * Target: the kaiHEN now on the console (build feature/subsdk9-kaihen-latest of switch/kaihen-src,
 * 2026-12-08: latest upstream + our subsdk9 port + growable RO JIT), where MapJitImage = 65017 and
 * 65016 = ReleaseNros (unloads every NRO of the session!). The old custom build (protocol 6) used
 * 65016 for MapJitImage. hzposix never calls the header's kaihenMapJitImage, does not include
 * kaihen.h and uses no other RO command (no WriteCode, AttachProcess, ReleaseNros): it sends
 * MapJitImage itself with the id below. Override at build time only if the console's kaiHEN
 * changes, e.g. make lib HZ_DEFINES=-DHZ_KAIHEN_CMD_MAP_JIT_IMAGE=65016 for the old protocol-6 build.
 * Unmap (UnmapJitCode, 65011) is the same in both versions. Wire format of both is the header's. */
#ifndef HZ_KAIHEN_CMD_MAP_JIT_IMAGE
#define HZ_KAIHEN_CMD_MAP_JIT_IMAGE 65017
#endif
#ifndef HZ_KAIHEN_CMD_UNMAP_JIT_IMAGE
#define HZ_KAIHEN_CMD_UNMAP_JIT_IMAGE 65011
#endif

typedef struct { u64 offset, size; u32 permission, reserved; } ro_image_range; /* KaihenJitImageRange */
_Static_assert(sizeof(ro_image_range) == 24, "RO image range layout");

/* The ldr:ro session hbloader passes to the NRO (as kaihenGetRoSession). Not owned: never closed. */
static Result ro_session(Service *ro)
{
    Handle h = smGetServiceOverride(smEncodeName("ldr:ro"));
    if (h == INVALID_HANDLE) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    serviceCreate(ro, h);
    ro->own_handle = 0;
    return 0;
}

static Result ro_map_image(u64 dst, void *src, u64 size)
{
    Service ro;
    Result rc = ro_session(&ro);
    if (R_FAILED(rc)) return rc;
    const ro_image_range range = { 0, size, Perm_Rw, 0 };
    const struct { u64 pid_placeholder, destination, source, size, count; } in = { 0, dst, (u64)src, size, 1 };
    return serviceDispatchIn(&ro, HZ_KAIHEN_CMD_MAP_JIT_IMAGE, in, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                             .buffers = { { &range, sizeof(range) } }, .in_send_pid = true);
}

/* MapJitImage with per-range permissions: exec ranges Perm_Rx, the gaps Perm_Rw (RO would make
 * uncovered pages R; listing every page keeps the process able to change the data pages). */
static Result ro_map_image_ranges(u64 dst, void *src, u64 size, const struct hz_exec_range *exec, size_t n)
{
    Service ro;
    Result rc = ro_session(&ro);
    if (R_FAILED(rc)) return rc;
    size_t count = 0, cap = 2 * n + 1;
    ro_image_range *r = malloc(cap * sizeof(*r));
    if (!r) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    u64 at = 0;
    for (size_t i = 0; i < n; i++) {
        if (exec[i].offset > at) r[count++] = (ro_image_range){ at, exec[i].offset - at, Perm_Rw, 0 };
        r[count++] = (ro_image_range){ exec[i].offset, exec[i].size, Perm_Rx, 0 };
        at = exec[i].offset + exec[i].size;
    }
    if (size > at) r[count++] = (ro_image_range){ at, size - at, Perm_Rw, 0 };
    const struct { u64 pid_placeholder, destination, source, size, count; } in = { 0, dst, (u64)src, size, count };
    rc = serviceDispatchIn(&ro, HZ_KAIHEN_CMD_MAP_JIT_IMAGE, in, .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
                           .buffers = { { r, count * sizeof(*r) } }, .in_send_pid = true);
    free(r);
    return rc;
}

static Result ro_unmap_image(u64 dst, void *src, u64 size)
{
    Service ro;
    Result rc = ro_session(&ro);
    if (R_FAILED(rc)) return rc;
    const struct { u64 pid_placeholder, destination, source, size; } in = { 0, dst, (u64)src, size };
    return serviceDispatchIn(&ro, HZ_KAIHEN_CMD_UNMAP_JIT_IMAGE, in, .in_send_pid = true);
}

/* Is all of [a, a + n) unmapped? Read with svcQueryMemory only. */
/* 0 if [a, a + n) is all unmapped, else -1 with errno: EEXIST if something is mapped there, ENOMEM if
 * it is outside the address space (Inaccessible). MAP_FIXED_NOREPLACE callers tell the two apart: the
 * wineserver probes high addresses and takes EEXIST as "this VA exists" (server/mapping.c). */
static int va_free(u64 a, u64 n)
{
    for (u64 p = a, end = a + n; p < end;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, p)) || mi.type == MemType_Reserved) { errno = ENOMEM; return -1; } /* 0x10: the kernel's Inaccessible */
        if (mi.type != MemType_Unmapped || mi.addr + mi.size <= p) { errno = EEXIST; return -1; }
        p = mi.addr + mi.size;
    }
    return 0;
}

/* Is [a, a + n) inside the alias or the stack region? Their place changes every launch (kernel ASLR):
 * RO refuses them (0xdc01), but svcMapMemory maps heap pages exactly there. */
static int in_kernel_map_region(u64 a, u64 n)
{
    static const u32 kinds[][2] = { { InfoType_AliasRegionAddress, InfoType_AliasRegionSize },
                                    { InfoType_StackRegionAddress, InfoType_StackRegionSize } };
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        u64 b = 0, s = 0;
        if (R_SUCCEEDED(svcGetInfo(&b, kinds[i][0], CUR_PROCESS_HANDLE, 0)) &&
            R_SUCCEEDED(svcGetInfo(&s, kinds[i][1], CUR_PROCESS_HANDLE, 0)) && a >= b && a + n <= b + s)
            return 1;
    }
    return 0;
}

/* The cookie is the heap source block; bit 0 set = mapped with svcMapMemory (data only, never executable). */
#define SVC_MAPPED(c) ((uintptr_t)(c) & 1)
#define SRC_OF(c) ((void *)((uintptr_t)(c) & ~(uintptr_t)1))

/* Source pages from the heap's top, past what malloc owns (defined with the lazy region below). */
static void *heap_top_alloc(size_t size);
static int heap_top_owns(const void *p);
static void src_free(void *p)
{
    if (!heap_top_owns(p)) free(p); /* heap-top pages stay until exit (the WoW64 arena: one, for good) */
}

int hzb_fixed_map(uintptr_t addr, size_t size, void **cookie)
{
    Service ro;
    if (R_FAILED(ro_session(&ro))) { errno = ENOSYS; return -1; } /* not started from hbloader under kaiHEN */
    if (va_free(addr, size)) return -1;
    void *src = aligned_alloc(HZ_PAGE_SIZE, size);
    /* Ley-Line, logs72: the WoW64 arena could only be 752 MB out of malloc's 1 GB (LAZY_HEAP_KEEP), and the
     * game's 351 MB block found a 244 MB gap at most. The pool given to the kernel for the lazy region is
     * still free here (arena first, then the lazy region): grow the heap's top by the size instead (before the
     * lazy region exists only: the WoW64 arena). */
    if (!src) src = heap_top_alloc(size);
    if (!src) { errno = ENOMEM; return -1; }
    if (in_kernel_map_region(addr, size)) {
        Result rc = svcMapMemory((void *)addr, src, size);
        if (R_SUCCEEDED(rc)) rc = svcSetMemoryPermission((void *)addr, size, Perm_None);
        if (R_FAILED(rc)) {
            hz_logf("hzposix: svcMapMemory + Perm_None at 0x%lx + 0x%lx: rc=0x%x", (unsigned long)addr, (unsigned long)size, rc);
            if (R_SUCCEEDED(svcUnmapMemory((void *)addr, src, size)) || !va_free(addr, size)) src_free(src);
            errno = EINVAL;
            return -1;
        }
        *cookie = (void *)((uintptr_t)src | 1);
        return 0;
    }
    Result rc = ro_map_image(addr, src, size);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: RO MapJitImage (cmd %d) at 0x%lx + 0x%lx: rc=0x%x", HZ_KAIHEN_CMD_MAP_JIT_IMAGE, (unsigned long)addr,
                (unsigned long)size, rc);
        src_free(src);
        errno = EINVAL;
        return -1;
    }
    /* Inaccessible, like the arena: mman.c zeroes pages when it exposes them. */
    rc = svcSetMemoryPermission((void *)addr, size, Perm_None);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: Perm_None on the fixed map 0x%lx: rc=0x%x", (unsigned long)addr, rc);
        if (R_SUCCEEDED(ro_unmap_image(addr, src, size))) src_free(src); /* else leak: the pages stay mapped away */
        errno = EINVAL;
        return -1;
    }
    *cookie = src;
    return 0;
}

int hzb_fixed_seal(uintptr_t addr, size_t size, void *cookie, const struct hz_exec_range *exec, size_t n)
{
    if (SVC_MAPPED(cookie)) {
        hz_logf("hzposix: seal 0x%lx: in the alias/stack region, cannot be made executable", (unsigned long)addr);
        errno = EIO;
        return -1;
    }
    /* The pages are written through this RW mapping: clean them to the point of unification
     * before RO moves them, so the instruction fetch from the new RX mapping sees the bytes. */
    for (uintptr_t p = addr & ~(uintptr_t)63; p < addr + size; p += 64) __asm__ volatile("dc cvau, %0" ::"r"(p) : "memory");
    __asm__ volatile("dsb ish" ::: "memory");
    Result rc = ro_unmap_image(addr, cookie, size);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: seal 0x%lx: RO unmap rc=0x%x", (unsigned long)addr, rc);
        errno = EIO;
        return -1;
    }
    rc = ro_map_image_ranges(addr, cookie, size, exec, n);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: seal 0x%lx + 0x%lx (%lu exec ranges): RO MapJitImage rc=0x%x", (unsigned long)addr,
                (unsigned long)size, (unsigned long)n, rc);
        Result back = ro_map_image(addr, cookie, size); /* the old single RW range */
        if (R_FAILED(back)) hz_logf("hzposix: seal 0x%lx: restoring the RW map failed rc=0x%x", (unsigned long)addr, back);
        errno = EIO;
        return -1;
    }
    for (size_t i = 0; i < n; i++) {
        uintptr_t s = addr + exec[i].offset, e = s + exec[i].size;
        for (uintptr_t p = s & ~(uintptr_t)63; p < e; p += 64) __asm__ volatile("ic ivau, %0" ::"r"(p) : "memory");
    }
    __asm__ volatile("dsb ish\n\tisb" ::: "memory");
    return 0;
}

int hzb_fixed_unmap(uintptr_t addr, size_t size, void *cookie)
{
    if (SVC_MAPPED(cookie)) {
        Result rc = svcUnmapMemory((void *)addr, SRC_OF(cookie), size);
        if (R_FAILED(rc)) {
            hz_logf("hzposix: svcUnmapMemory at 0x%lx: rc=0x%x (source pages leak)", (unsigned long)addr, rc);
            return -1;
        }
        src_free(SRC_OF(cookie));
        return 0;
    }
    Result rc = ro_unmap_image(addr, cookie, size);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: RO UnmapJitCode at 0x%lx: rc=0x%x (source pages leak)", (unsigned long)addr, rc);
        /* what still holds it: device-mapped (4), IPC (2), borrowed (1), uncached (8) pages; first ranges */
        int shown = 0;
        for (uintptr_t a = addr; a < addr + size && shown < 8; ) {
            MemoryInfo mi;
            u32 pi;
            if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size) break;
            if (mi.attr || mi.perm != Perm_Rw) {
                hz_logf("hzposix:   0x%lx-0x%lx type %#x perm %#x attr %#x ipc %u dev %u", (unsigned long)mi.addr,
                        (unsigned long)(mi.addr + mi.size), mi.type, mi.perm, mi.attr, mi.ipc_refcount, mi.device_refcount);
                shown++;
            }
            a = mi.addr + mi.size;
        }
        return -1;
    }
    src_free(cookie); /* the source pages are the heap's again */
    return 0;
}

static int set_perm(void *p, size_t n, u32 perm)
{
    return R_FAILED(svcSetMemoryPermission(p, n, perm)) ? -1 : 0;
}

/* ---- the lazy region ----------------------------------------------------------------------------
 * Proven on hardware (spikes/physmem, 2026-12-17): svcMapPhysicalMemory / svcUnmapPhysicalMemory are in
 * the host title's NPDM and work in the kernel's alias region (128 GB, a new place every launch): 2 MB in
 * ~160 us, 4 KB in ~9 us, holes, a map over a partly mapped range, R/None/RW on the pages. They draw on
 * the process's memory pool, which hbloader's heap (8954 of 9024 MB) fills, so the heap's top goes back to
 * the kernel (svcSetHeapSize can only move the heap's end). That must happen before malloc starts:
 * libounce hands nearly the whole heap to mimalloc at startup (one arena, no way to take part of it back;
 * boot 1217o: the lazy region found no free top and DS3 had 1 GB). So __libnx_initheap below keeps only
 * LAZY_HEAP_KEEP for malloc (the GPU driver, FEX, Wine, and the low arena's source) and gives the rest
 * back; exit (hzb_lazy_shutdown) grows the heap again for hbloader. */
#define LAZY_VA_GB 32       /* address space, unless HZ_LAZY_VA_GB asks for more (one byte of page map per 4 KB: 8 MB) */
#define LAZY_VA_GB_MAX 96   /* of the alias region's 128 */
#define LAZY_HEAP_KEEP ((size_t)8 << 27)  /* 1 GB: ~0.875 GB for malloc + the 128 MB arena. The GPU driver's big blocks come from the lazy region since 1218d; boot 1218e: malloc used ~915 MB (1007 MB of 1922 free at the OOM); DS3 1219d (1.375 GB): free fell 1392 -> 631 MB (~760 MB used), so 384 MB more go to the lazy pool and ~250 MB stay spare at that peak */
static uintptr_t lazy_base, lazy_end;
static size_t lazy_given;       /* heap given back to the kernel at startup */
static size_t lazy_heap_size;   /* the heap's size before */
static uintptr_t lazy_init_info[4]; /* what __libnx_initheap saw, for the log (it runs before logging) */

static int lazy_capable(void)
{
    return envIsSyscallHinted(0x01) && envIsSyscallHinted(0x2C) && envIsSyscallHinted(0x2D);
}

/* The heap's size: its blocks from the heap region's start. */
static size_t heap_size_now(void)
{
    u64 a = 0;
    if (R_FAILED(svcGetInfo(&a, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0))) return 0;
    u64 n = 0;
    for (;;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a + n)) || (mi.type & 0xff) != MemType_Heap) return (size_t)n;
        n = mi.addr + mi.size - a;
    }
}

/* libounce's own (runtime/init.c), plus the give-back. Runs before malloc, stdio and getenv: no logs. */
void __libnx_initheap(void)
{
    extern char *fake_heap_start, *fake_heap_end;
    extern size_t __nx_heap_size;
    void *addr = NULL;
    size_t size = 0;
    if (envHasHeapOverride()) {
        addr = envGetHeapOverrideAddr();
        size = envGetHeapOverrideSize();
    } else {
        u64 avail = 0, used = 0;
        if (__nx_heap_size == 0) {
            svcGetInfo(&avail, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
            svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
            if (avail > used + 0x200000) size = (avail - used - 0x200000) & ~(size_t)0x1FFFFF;
            if (size == 0) size = 0x2000000 * 16;
        } else size = __nx_heap_size;
        if (R_FAILED(svcSetHeapSize(&addr, size))) diagAbortWithResult(MAKERESULT(Module_Libnx, LibnxError_HeapAllocFailed));
    }
    /* hbloader's override starts ~65 MB into the heap (the rest is its own) and ends at the heap's end
     * (physmem: 0x6fa847c000+0x22b984000, heap 0x6fa4400000+8954 MB): only the end has to match */
    u64 heap_start = 0;
    size_t heap = 0, give = size > LAZY_HEAP_KEEP ? (size - LAZY_HEAP_KEEP) & ~(size_t)((2 << 20) - 1) : 0;
    if (lazy_capable() && give >= ((size_t)512 << 20) &&
        R_SUCCEEDED(svcGetInfo(&heap_start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)) &&
        (heap = heap_size_now()) > give && (uintptr_t)addr + size == heap_start + heap && heap % (2 << 20) == 0) {
        void *a = NULL;
        if (R_SUCCEEDED(svcSetHeapSize(&a, heap - give))) {
            lazy_heap_size = heap;
            lazy_given = give;
            size -= give;
        }
    }
    lazy_init_info[0] = (uintptr_t)addr; lazy_init_info[1] = size; lazy_init_info[2] = heap_start; lazy_init_info[3] = heap;
    fake_heap_start = (char *)addr;
    fake_heap_end = (char *)addr + size;
}

/* The heap back to what hbloader gave (the pool must hold it: nothing mapped in the lazy region). */
static int heap_restore(void)
{
    if (!lazy_given) return 0;
    void *a = NULL;
    Result rc = svcSetHeapSize(&a, lazy_heap_size);
    if (R_FAILED(rc)) { hz_logf("hzposix: lazy: heap back to %zu MB rc=0x%x", lazy_heap_size >> 20, rc); return -1; }
    lazy_given = 0;  /* the top is heap again, but outside the page allocator: unused until exit */
    return 0;
}

static uintptr_t heap_top_lo, heap_top_hi; /* heap pages handed out past malloc's end */

static void *heap_top_alloc(size_t size)
{
    size_t n = (size + (2 << 20) - 1) & ~(size_t)((2 << 20) - 1);
    u64 heap_start = 0;
    if (!lazy_given || n > lazy_given || lazy_end ||
        R_FAILED(svcGetInfo(&heap_start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)))
        return NULL;
    /* the heap's size as we set it: heap_size_now() stops at the first top block RO has moved away */
    static size_t heap_set;
    if (!heap_set) heap_set = heap_size_now();
    size_t cur = heap_set;
    void *a = NULL;
    Result rc = svcSetHeapSize(&a, cur + n);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: heap top: %zu -> %zu MB failed rc=0x%x", cur >> 20, (cur + n) >> 20, rc);
        return NULL;
    }
    lazy_given -= n;
    heap_set = cur + n;
    if (!heap_top_lo) heap_top_lo = heap_start + cur;
    heap_top_hi = heap_start + cur + n;
    hz_logf("hzposix: heap top: %zu MB at 0x%llx from the lazy pool (heap %zu -> %zu MB)", n >> 20,
            (unsigned long long)(heap_start + cur), cur >> 20, (cur + n) >> 20);
    return (void *)(uintptr_t)(heap_start + cur);
}

static int heap_top_owns(const void *p)
{
    return (uintptr_t)p >= heap_top_lo && (uintptr_t)p < heap_top_hi;
}

int hzb_lazy_wanted(void) { return lazy_given != 0; }

static int in_lazy(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    return lazy_end && a >= lazy_base && a < lazy_end && n <= lazy_end - a;
}

void *hzb_lazy_region(size_t *size)
{
    if (!lazy_given) hz_logf("hzposix: lazy: off (heap override %#lx+%#lx, heap %#lx+%#lx, hints %d)",
                             (unsigned long)lazy_init_info[0], (unsigned long)lazy_init_info[1],
                             (unsigned long)lazy_init_info[2], (unsigned long)lazy_init_info[3], lazy_capable());
    if (!lazy_given || lazy_end) return NULL;
    u64 alias = 0, alias_size = 0;
    if (R_FAILED(svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)) || alias_size < ((u64)4 << 30)) {
        hz_logf("hzposix: lazy: no alias region (%#lx+%#lx)", (unsigned long)alias, (unsigned long)alias_size);
        heap_restore();
        return NULL;
    }
    /* address space: 32 GB, 1 GB into the alias region (nothing of ours sits there). HZ_LAZY_VA_GB (the app's
     * "Reserva estendida"): Unreal 5's Binned3 allocator reserves 48 GB at startup. If that does not fit: 64, then 32. */
    const char *e = getenv("HZ_LAZY_VA_GB");
    unsigned long gb = e && *e ? strtoul(e, NULL, 10) : LAZY_VA_GB;
    if (gb < LAZY_VA_GB) gb = LAZY_VA_GB;
    if (gb > LAZY_VA_GB_MAX) gb = LAZY_VA_GB_MAX;
    size_t va;
    uintptr_t base = 0;
    for (;;) {
        va = (size_t)gb << 30;
        if (va > alias_size - ((u64)2 << 30)) va = (size_t)(alias_size - ((u64)2 << 30));
        va &= ~(size_t)((2 << 20) - 1);
        for (u64 b = (alias + ((u64)1 << 30)) & ~(u64)((2 << 20) - 1); b + va <= alias + alias_size; b += (u64)1 << 30)
            if (!va_free(b, va)) { base = b; break; }
        if (base || gb == LAZY_VA_GB) break;
        hz_logf("hzposix: lazy: no %lu GB free in the alias region, trying less", gb);
        gb = gb > 64 ? 64 : LAZY_VA_GB;
    }
    if (!base) {
        hz_logf("hzposix: lazy: no %zu GB free in the alias region %#lx+%#lx", va >> 30, (unsigned long)alias, (unsigned long)alias_size);
        heap_restore();
        return NULL;
    }
    hz_logf("hzposix: lazy: heap %zu -> %zu MB at startup, %zu MB given to the kernel", lazy_heap_size >> 20,
            (lazy_heap_size - lazy_given) >> 20, lazy_given >> 20);
    lazy_base = base;
    lazy_end = base + va;
    *size = va;
    return (void *)base;
}

size_t hzb_lazy_free(void)
{
    u64 total = 0, used = 0;
    if (!lazy_end || R_FAILED(svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&used, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0)) || used > total)
        return 0;
    return (size_t)(total - used);
}

void hzb_lazy_stats(size_t *mapped, size_t *pool_total, size_t *pool_used, size_t *heap)
{
    u64 t = 0, u = 0;
    size_t m = 0;
    for (uintptr_t a = lazy_base; a < lazy_end;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size) break;
        uintptr_t e = mi.addr + mi.size < lazy_end ? mi.addr + mi.size : lazy_end;
        if (mi.type != MemType_Unmapped) m += e - a;
        a = e;
    }
    svcGetInfo(&t, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&u, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    *mapped = m; *pool_total = (size_t)t; *pool_used = (size_t)u; *heap = heap_size_now();
}

int hzb_lazy_shutdown(void *base, size_t size)
{
    int failed = 0;
    if (!lazy_end) return 0;
    /* every mapped block RW (unmapping takes uniform blocks), then all of it at once (holes included) */
    for (uintptr_t a = (uintptr_t)base, end = a + size; a < end;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size) break;
        uintptr_t e = mi.addr + mi.size < end ? mi.addr + mi.size : end;
        if (mi.type != MemType_Unmapped && mi.perm != Perm_Rw) set_perm((void *)a, e - a, Perm_Rw);
        a = e;
    }
    Result rc = svcUnmapPhysicalMemory(base, size);
    if (R_FAILED(rc)) { hz_logf("hzposix: lazy: unmap at exit rc=0x%x", rc); failed = 1; }
    if (!failed && heap_restore()) failed = 1;
    lazy_end = 0;
    return failed ? -1 : 0;
}

/* In the lazy region a commit maps memory (fresh pages come RW) and a decommit gives it back. */
/* Every mapped block of [p, p+n) RW, one at a time (a range over blocks of different perms may be refused). */
static void lazy_rw(void *p, size_t n)
{
    for (uintptr_t a = (uintptr_t)p, end = a + n; a < end;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size) break;
        uintptr_t e = mi.addr + mi.size < end ? mi.addr + mi.size : end;
        if (mi.type != MemType_Unmapped && mi.perm != Perm_Rw) set_perm((void *)a, e - a, Perm_Rw);
        a = e;
    }
}

static void lazy_log_stats(void)
{
    size_t m, t, u, h;
    hzb_lazy_stats(&m, &t, &u, &h);
    hz_logf("hzposix: lazy: %zu MB mapped in the region; pool %zu of %zu MB used, heap %zu MB, other %ld MB",
            m >> 20, u >> 20, t >> 20, h >> 20, ((long)u - (long)m - (long)h) >> 20);
}

/* Boots 1218o/q died writing 8 bytes at the same offset (+0x1cf81f4, 4-aligned) of the first GPU block,
 * which was never freed: log the kernel's view of it (perm, attribute: uncached memory takes no unaligned
 * access) wherever it is not plain RW with no attribute. */
void hzb_query_log(const void *p, size_t n)
{
    for (uintptr_t a = (uintptr_t)p, end = a + n; a < end;) {
        MemoryInfo mi;
        u32 pi;
        if (R_FAILED(svcQueryMemory(&mi, &pi, a)) || !mi.size) break;
        if (mi.perm != Perm_Rw || mi.attr || mi.type == MemType_Unmapped)
            hz_logf("hzposix: query %p: region %p+%#lx type %#x perm %#x attr %#x ipc %u device %u", (void *)a,
                    (void *)mi.addr, (unsigned long)mi.size, mi.type, mi.perm, mi.attr, mi.ipc_refcount, mi.device_refcount);
        a = mi.addr + mi.size;
    }
}

/* In the lazy region a commit maps memory (fresh pages come RW) and a decommit gives it back. */
int hzb_commit(void *p, size_t n)
{
    if (!in_lazy(p, n)) return set_perm(p, n, Perm_Rw);
    Result rc = svcMapPhysicalMemory(p, n);
    if (R_SUCCEEDED(rc)) {
        if (!set_perm(p, n, Perm_Rw)) return 0;
        lazy_rw(p, n); /* parts mapped already keep their perm otherwise */
        return 0;
    }
    static int told;
    if (!told++) {
        hz_logf("hzposix: lazy: out of memory committing %zu KB at %p (rc=0x%x, %zu MB left)", n >> 10, p, rc,
                hzb_lazy_free() >> 20);
        lazy_log_stats();
    }
    errno = ENOMEM;
    return -1;
}

int hzb_decommit(void *p, size_t n)
{
    if (!in_lazy(p, n)) return set_perm(p, n, Perm_None); /* memory stays ours */
    if (set_perm(p, n, Perm_Rw)) lazy_rw(p, n);
    Result rc = svcUnmapPhysicalMemory(p, n);
    if (R_SUCCEEDED(rc)) return 0;
    static int told;
    if (told++ < 5) hz_logf("hzposix: lazy: unmap %zu KB at %p failed rc=0x%x: memory kept", n >> 10, p, rc);
    return -1;
}

int hzb_readable(const void *p, uintptr_t *until)
{
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (uintptr_t)p)) || !mi.size) { *until = (uintptr_t)p + 4096; return 0; }
    *until = mi.addr + mi.size;
    return mi.type != MemType_Unmapped && (mi.perm & Perm_R);
}

int hzb_query(const void *p, uint64_t q[4])
{
    MemoryInfo mi;
    u32 pi;
    if (R_FAILED(svcQueryMemory(&mi, &pi, (uintptr_t)p)) || !mi.size) { q[0] = q[1] = q[2] = q[3] = 0; return 0; }
    q[0] = mi.addr;
    q[1] = mi.size;
    q[2] = (uint64_t)mi.type | (uint64_t)mi.attr << 32;
    q[3] = mi.perm;
    /* Only plain memory: no device-shared (GPU-mapped), borrowed, IPC-locked or uncached pages (attr 0). */
    return mi.type != MemType_Unmapped && (mi.perm & Perm_R) && !mi.attr;
}

int hzb_protect(void *p, size_t n, int prot)
{
    return set_perm(p, n, prot & HZ_PROT_WRITE ? Perm_Rw : prot & HZ_PROT_READ ? Perm_R : Perm_None);
}

intptr_t hzb_file_read(int fd, void *buf, size_t n, int64_t off)
{
    if (lseek(fd, off, SEEK_SET) < 0) return -1;
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, (char *)buf + done, n - done);
        if (r < 0) return -1;
        if (r == 0) break;
        done += (size_t)r;
    }
    return (intptr_t)done;
}

/* ---- C-library fds: libounce BSD sockets ---------------------------------------------------------
 * Proven on hardware (sgprobe nettest): blocking connect, SO_RCVTIMEO, select, poll, and
 * O_NONBLOCK connect + poll(POLLOUT) + SO_ERROR. poll's flag values are the BSD ones, which match
 * Linux for IN/PRI/OUT/ERR/HUP/NVAL. */
#define POLL_MASK (HZ_POLLIN | HZ_POLLPRI | HZ_POLLOUT | HZ_POLLERR | HZ_POLLHUP | HZ_POLLNVAL)

int hzb_os_poll(struct hz_pollfd *fds, size_t n, int timeout_ms)
{
    struct pollfd buf[16], *p = n <= 16 ? buf : malloc(n * sizeof(*p));
    if (!p) { errno = ENOMEM; return -1; }
    for (size_t i = 0; i < n; i++) p[i] = (struct pollfd){ fds[i].fd, (short)(fds[i].events & POLL_MASK), 0 };
    int r = poll(p, (nfds_t)n, timeout_ms);
    if (r < 0 && (errno == EBADF || errno == ENOTSOCK)) {
        /* Some fd is not a socket: find which, as Linux reports it (POLLNVAL, no wait). */
        r = 0;
        for (size_t i = 0; i < n; i++) {
            struct pollfd one = p[i];
            if (poll(&one, 1, 0) < 0) one.revents = POLLNVAL;
            p[i].revents = one.revents;
            r += one.revents != 0;
        }
    }
    for (size_t i = 0; i < n && r >= 0; i++) fds[i].revents = (short)(p[i].revents & POLL_MASK);
    if (p != buf) free(p);
    return r;
}

int hzb_os_getfl(int fd)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    return HZ_O_RDWR | (fl & O_NONBLOCK ? HZ_O_NONBLOCK : 0);
}

int hzb_os_setfl(int fd, int flags)
{
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0) return -1;
    fl = flags & HZ_O_NONBLOCK ? fl | O_NONBLOCK : fl & ~O_NONBLOCK; /* newlib's O_NONBLOCK is not Linux's */
    return fcntl(fd, F_SETFL, fl) < 0 ? -1 : 0;
}

int hzb_os_shutdown(int fd, int how) { return shutdown(fd, how); } /* SHUT_* match Linux */

/* ---- sync, time ----------------------------------------------------------------------------- */
void hzb_mutex_lock(hzb_mutex *m) { mutexLock((Mutex *)&m->v); }
void hzb_mutex_unlock(hzb_mutex *m) { mutexUnlock((Mutex *)&m->v); }

int hzb_cond_wait(hzb_cond *c, hzb_mutex *m, int64_t timeout_ns)
{
    Result rc = condvarWaitTimeout((CondVar *)&c->v, (Mutex *)&m->v, timeout_ns < 0 ? UINT64_MAX : (u64)timeout_ns);
    return R_VALUE(rc) == KERNELRESULT(TimedOut) ? 1 : 0;
}

void hzb_cond_broadcast(hzb_cond *c) { condvarWakeAll((CondVar *)&c->v); }

uint64_t hzb_now_ns(void) { return armTicksToNs(armGetSystemTick()); }

void hzb_sleep_ns(int64_t ns) { svcSleepThread(ns); }

/* A background thread at the priority of libnx's pthreads (0x3B, every Wine thread), free to run on
 * any of the process's cores. It was 0x3f on the default core alone: below every Wine thread, pinned
 * to one core that a busy Wine thread rarely leaves (Horizon does not time-slice priorities; boot
 * 1219d: the lending scanner never logged once in 3 minutes). HZ_BG_THREAD_OLD=1 brings that back,
 * to check the cause. The thread must not spin: equal priorities on one core are not time-sliced. */
int hzb_thread_start(void (*fn)(void *), void *arg)
{
    static Thread t[4];
    static int n;
    if (n >= 4) return -1;
    const char *e = getenv("HZ_BG_THREAD_OLD");
    int old = e && *e && strtoul(e, NULL, 10);
    if (R_FAILED(threadCreate(&t[n], fn, arg, NULL, 0x10000, old ? 0x3f : 0x3b, -2))) return -1;
    u64 mask = 0;
    if (!old && R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask)
        svcSetThreadCoreMask(t[n].handle, -1, (u32)mask); /* -1: no ideal core, any in the mask */
    if (R_FAILED(threadStart(&t[n]))) { threadClose(&t[n]); return -1; }
    n++;
    return 0;
}

int hzb_cpu_now(void) { return (int)svcGetCurrentProcessorNumber(); }

/* ---- threads ----------------------------------------------------------------------------------
 * Proven on hardware (spike threadsuspend, 9/9): pause + svcGetThreadContext3 + resume ~1.4 us.
 * Pausing yourself fails. No context setter exists (see thread.c). Test threads that spin must run
 * at a lower priority than main (0x3B, not main's 0x2C): equal priorities on one core hang main. */
uint64_t hzb_thread_id(void)
{
    u64 id = 0;
    svcGetThreadId(&id, CUR_THREAD_HANDLE);
    return id;
}

uintptr_t hzb_thread_handle(void) { return (uintptr_t)threadGetCurHandle(); } /* libnx owns it */
void hzb_thread_handle_close(uintptr_t h) { (void)h; }

int hzb_thread_pause(uintptr_t h)
{
    return R_FAILED(svcSetThreadActivity((Handle)h, ThreadActivity_Paused)) ? -1 : 0;
}

int hzb_thread_unpause(uintptr_t h)
{
    return R_FAILED(svcSetThreadActivity((Handle)h, ThreadActivity_Runnable)) ? -1 : 0;
}

int hzb_thread_get_context(uintptr_t h, hz_thread_context *ctx)
{
    ThreadContext tc;
    if (R_FAILED(svcGetThreadContext3(&tc, (Handle)h))) return -1;
    memset(ctx, 0, sizeof(*ctx));
    for (int i = 0; i < 29; i++) ctx->regs[i] = tc.cpu_gprs[i].x;
    ctx->regs[29] = tc.fp;
    ctx->regs[30] = tc.lr;
    ctx->sp = tc.sp;
    ctx->pc = tc.pc.x;
    ctx->pstate = tc.psr;
    ctx->fpcr = tc.fpcr;
    ctx->fpsr = tc.fpsr;
    ctx->tpidr = tc.tpidr;
    memcpy(ctx->vregs, tc.fpu_gprs, sizeof(ctx->vregs));
    return 0;
}

/* ---- diagnostics: where a thread stands (pause it, read its context, let it go) */
static int readable_rw(uintptr_t a, size_t n);

int hzb_thread_sample(uintptr_t h, uintptr_t regs[4])
{
    ThreadContext tc;
    if (R_FAILED(svcSetThreadActivity((Handle)h, ThreadActivity_Paused))) return -1;
    Result rc = svcGetThreadContext3(&tc, (Handle)h);
    svcSetThreadActivity((Handle)h, ThreadActivity_Runnable);
    if (R_FAILED(rc)) return -1;
    regs[0] = tc.pc.x;
    regs[1] = tc.lr;
    regs[2] = tc.fp;
    regs[3] = tc.cpu_gprs[18].x;
    return 0;
}

/* The kernel's count of the time the thread really ran on a core (all cores), unlike the profiler's samples,
 * which count a thread that is ready but waiting for a core as running too. */
int hzb_thread_ticks(uintptr_t h, uint64_t *ticks)
{
    if (R_SUCCEEDED(svcGetInfo(ticks, InfoType_ThreadTickCount, (Handle)h, UINT64_MAX))) return 0;
    return R_SUCCEEDED(svcGetInfo(ticks, InfoType_ThreadTickCountDeprecated, (Handle)h, UINT64_MAX)) ? 0 : -1;
}

void hzb_thread_dump(uintptr_t h, uint64_t tid)
{
    ThreadContext tc;
    if (R_FAILED(svcSetThreadActivity((Handle)h, ThreadActivity_Paused))) {
        hz_logf("hzposix: dump: thread %llu: cannot pause", (unsigned long long)tid);
        return;
    }
    if (R_FAILED(svcGetThreadContext3(&tc, (Handle)h))) {
        svcSetThreadActivity((Handle)h, ThreadActivity_Runnable);
        hz_logf("hzposix: dump: thread %llu: no context", (unsigned long long)tid);
        return;
    }
    svcSetThreadActivity((Handle)h, ThreadActivity_Runnable);
    char chain[400];
    int len = 0, n = 0;
    for (uintptr_t f = tc.fp; n < 24 && len < (int)sizeof(chain) - 24 && readable_rw(f, 16); n++) {
        uintptr_t ret = ((uintptr_t *)f)[1], next = ((uintptr_t *)f)[0];
        len += snprintf(chain + len, sizeof(chain) - len, " 0x%lx", (unsigned long)ret);
        if (next <= f) break;
        f = next;
    }
    chain[len] = 0;
    uintptr_t x18 = tc.cpu_gprs[18].x;
    unsigned long wtid = readable_rw(x18 + 0x48, 8) ? (unsigned long)((uintptr_t *)x18)[9] : 0;
    hz_logf("hzposix: dump: thread %llu (x18 0x%lx, TEB tid %04lx) pc 0x%lx lr 0x%lx sp 0x%lx x0 0x%lx x8 0x%lx callers:%s",
            (unsigned long long)tid, (unsigned long)x18, wtid, (unsigned long)tc.pc.x, (unsigned long)tc.lr,
            (unsigned long)tc.sp, (unsigned long)tc.cpu_gprs[0].x, (unsigned long)tc.cpu_gprs[8].x,
            len ? chain : " ?");
}

/* ---- process exit: end a thread that is paused inside svcSleepThread */

static int readable_rw(uintptr_t a, size_t n)
{
    MemoryInfo mi;
    u32 pi;
    if (!a || (a & 7)) return 0;
    if (R_FAILED(svcQueryMemory(&mi, &pi, a))) return 0;
    return (mi.perm & Perm_Rw) == Perm_Rw && mi.type != MemType_Unmapped && a + n <= mi.addr + mi.size;
}

static void NX_NORETURN exit_this_thread(void)
{
    svcExitThread();
}

/* Threads armed in a condition-variable wait return holding the condvar's mutex (the kernel hands it
 * over with the wake-up): release it on the way out, or the next waiter on the same queue never
 * runs. Filled before any armed thread runs; read only by them. */
static struct { uint64_t tid; Mutex *mutex; } end_unlock[64];
static int n_end_unlock;

static void NX_NORETURN exit_this_thread_unlock(void)
{
    u64 tid = 0;
    svcGetThreadId(&tid, CUR_THREAD_HANDLE);
    for (int i = 0; i < n_end_unlock; i++)
        if (end_unlock[i].tid == tid) { mutexUnlock(end_unlock[i].mutex); break; }
    svcExitThread();
}

/* lr right after a BL to target */
static int returns_from(uintptr_t lr, uintptr_t target)
{
    if (lr < 4 || (lr & 3)) return 0;
    u32 bl = *(const u32 *)(lr - 4);
    if ((bl & 0xfc000000u) != 0x94000000u) return 0;
    int64_t off = (int64_t)(int32_t)((bl & 0x03ffffffu) << 6) >> 4;  /* imm26 * 4, signed */
    return lr - 4 + off == target;
}

/* Arm the paused thread h to end itself once it runs again. Two states are known:
 * - svcSleepThread, called by libnx's __syscall_nanosleep: the return address in
 *   __syscall_nanosleep's frame record becomes svcExitThread; it ends when the sleep does.
 * - svcWaitProcessWideKeyAtomic, called by libnx's condvarWaitTimeout (pthread_cond_wait: GLib,
 *   GStreamer, FFmpeg and Mesa threads waiting for work, boot 80): condvarWaitTimeout's return
 *   address becomes exit_this_thread_unlock, its mutex (x19 there) is recorded, and *wake_key gets
 *   the condvar to signal (x1 at the svc; 0 when the wait already completed).
 * Only NRO code runs on the way (the Wine images are gone by now); hbloader then sees an ended libnx
 * thread and releases it. Logs the callers first. 0 if armed (still paused), -1 if not endable. */
/* The NRO's --wrap=condvarWaitTimeout records which condvar and mutex each thread waits on (nro_main.c).
 * Weak: hztest links without it. */
int hz_cond_wait_lookup(uintptr_t handle, uintptr_t *cv, uintptr_t *mutex) __attribute__((weak));

int hzb_thread_end_arm(uintptr_t h, uint64_t tid, uintptr_t *wake_key)
{
    ThreadContext tc;
    *wake_key = 0;
    if (R_FAILED(svcGetThreadContext3(&tc, (Handle)h))) return -1;
    uintptr_t pc = tc.pc.x, lr = tc.lr, fp = tc.fp, sleep = (uintptr_t)svcSleepThread;
    uintptr_t cvwait = (uintptr_t)svcWaitProcessWideKeyAtomic;
    char chain[160];
    int len = 0;
    for (uintptr_t f = fp; len < (int)sizeof(chain) - 24 && readable_rw(f, 16); ) {
        uintptr_t ret = ((uintptr_t *)f)[1], next = ((uintptr_t *)f)[0];
        len += snprintf(chain + len, sizeof(chain) - len, " 0x%lx", (unsigned long)ret);
        if (next <= f) break;
        f = next;
    }
    chain[len] = 0;
    hz_logf("hzposix: exit: thread %llu pc 0x%lx lr 0x%lx callers:%s", (unsigned long long)tid,
            (unsigned long)pc, (unsigned long)lr, len ? chain : " ?");
    /* lr must be right after a BL to the svc wrapper, fp the caller's own frame record */
    if (!readable_rw(fp, 16)) return -1;
    if ((pc == sleep || pc == sleep + 4) && returns_from(lr, sleep)) {
        ((uintptr_t *)fp)[1] = (uintptr_t)exit_this_thread;
    } else if ((pc == cvwait || pc == cvwait + 4) && returns_from(lr, cvwait)) {
        /* x19 is the mutex (condvarWaitTimeout keeps it there for its retry). Inside the svc the kernel
         * reports x0-x18 as 0 (boot 114), so the condvar, which only lived in x1, comes from the record
         * kept by the NRO's condvarWaitTimeout wrapper; without it, the wake never happened (boot 113). */
        uintptr_t m = tc.cpu_gprs[19].x, cv = 0, rm = 0;
        if (pc == cvwait && (!hz_cond_wait_lookup || hz_cond_wait_lookup(h, &cv, &rm) || rm != m || !cv)) {
            hz_logf("hzposix: exit: thread %llu: no condvar on record (mutex %#lx, record %#lx)",
                    (unsigned long long)tid, (unsigned long)m, (unsigned long)rm);
            return -1;
        }
        MemoryInfo mi;
        u32 pi;
        if (!m || (m & 3) || n_end_unlock >= 64 || R_FAILED(svcQueryMemory(&mi, &pi, m)) ||
            (mi.perm & Perm_Rw) != Perm_Rw || mi.type == MemType_Unmapped) return -1;
        /* boot 113: none of 7 GStreamer waiters came back from the wake-up; the owner (tag) is who holds it */
        hz_logf("hzposix: exit: thread %llu (handle %#x) waits on cv %#lx, mutex %#lx = %#x", (unsigned long long)tid,
                (unsigned)h, (unsigned long)cv, (unsigned long)m, *(volatile u32 *)m);
        end_unlock[n_end_unlock].tid = tid;
        end_unlock[n_end_unlock++].mutex = (Mutex *)m;
        ((uintptr_t *)fp)[1] = (uintptr_t)exit_this_thread_unlock;
        if (pc == cvwait) *wake_key = cv;
    } else return -1;
    __asm__ volatile("dmb ish" ::: "memory");
    return 0;
}

/* Let an armed thread run (and wake its condvar, if any) */
void hzb_thread_end_release(uintptr_t h, uintptr_t wake_key)
{
    svcSetThreadActivity((Handle)h, ThreadActivity_Runnable);
    if (wake_key) svcSignalProcessWideKey((u32 *)wake_key, -1);
}

/* 0 once the released thread h has ended (timeout_ns at most), else -1 */
int hzb_thread_end_wait(uintptr_t h, uint64_t tid, int64_t timeout_ns)
{
    s32 idx;
    Result rc = svcWaitSynchronization(&idx, (Handle *)&h, 1, timeout_ns);
    hz_logf("hzposix: exit: thread %llu %s", (unsigned long long)tid, R_SUCCEEDED(rc) ? "ended" : "did not end");
    return R_SUCCEEDED(rc) ? 0 : -1;
}
