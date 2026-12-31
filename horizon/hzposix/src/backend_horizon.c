/* No exception handler here, the process just dies on a memory fault. */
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

/* heap pages can't be executable */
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
        want /= 2; /* back off until the heap gives it */
    }
}

/* HZ_ARENA_MB from env.txt wins over the app's setting. */
static size_t game_share(size_t free_heap)
{
    const char *mb = getenv( "HZ_ARENA_MB" ), *pct = getenv( "HZ_ARENA_PERCENT" );
    unsigned long p = pct && *pct ? strtoul( pct, NULL, 10 ) : 75;
    if (p < 10 || p > 95) p = 75;
    size_t want = mb && *mb ? (size_t)strtoull( mb, NULL, 10 ) << 20 : free_heap / 100 * p;
    return want > free_heap ? free_heap : want;
}

/* with the lazy region little goes in the arena */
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

/* Careful: on the current kaiHEN 65017 is MapJitImage and 65016 unloads every NRO. */
#ifndef HZ_KAIHEN_CMD_MAP_JIT_IMAGE
#define HZ_KAIHEN_CMD_MAP_JIT_IMAGE 65017
#endif
#ifndef HZ_KAIHEN_CMD_UNMAP_JIT_IMAGE
#define HZ_KAIHEN_CMD_UNMAP_JIT_IMAGE 65011
#endif

typedef struct { u64 offset, size; u32 permission, reserved; } ro_image_range; /* KaihenJitImageRange */
_Static_assert(sizeof(ro_image_range) == 24, "RO image range layout");

/* The ldr:ro session from hbloader. Not owned, never close it. */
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

/* RO makes the gaps read only, so list them too */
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

/* 0 if nothing is mapped there, else EEXIST or ENOMEM */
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

/* RO refuses the alias and stack regions, svcMapMemory works there */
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

/* bit 0 of the cookie: mapped with svcMapMemory */
#define SVC_MAPPED(c) ((uintptr_t)(c) & 1)
#define SRC_OF(c) ((void *)((uintptr_t)(c) & ~(uintptr_t)1))

/* Past what malloc owns. */
static void *heap_top_alloc(size_t size);
static int heap_top_free(void *p);
static void src_free(void *p)
{
    if (!heap_top_free(p)) free(p);
}

/* A big program would leave malloc too little for thread stacks, the driver and Wine itself. */
#define FIXED_BIG ((size_t)16 << 20)
#define FIXED_HEAP_LEFT ((size_t)384 << 20)
static uintptr_t lazy_end;

static void *src_alloc(size_t size)
{
    void *p = NULL;
    if (lazy_end && size >= FIXED_BIG && (size_t)heapGetFreeSize() < size + FIXED_HEAP_LEFT) p = heap_top_alloc(size);
    if (!p) p = aligned_alloc(HZ_PAGE_SIZE, size);
    /* the WoW64 arena, before the lazy region, is bigger than malloc's heap */
    if (!p && (!lazy_end || size >= FIXED_BIG)) p = heap_top_alloc(size);
    return p;
}

int hzb_fixed_map(uintptr_t addr, size_t size, void **cookie)
{
    Service ro;
    if (R_FAILED(ro_session(&ro))) { errno = ENOSYS; return -1; } /* not started from hbloader under kaiHEN */
    if (va_free(addr, size)) return -1;
    void *src = src_alloc(size);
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
    /* mman.c zeroes pages when it exposes them. */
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
    /* clean the cache before RO moves the pages */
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
        /* log what still holds it */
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

/* The memory comes from the end of the heap, so this must run before malloc takes it all. */
#define LAZY_VA_GB 32       /* GB, unless HZ_LAZY_VA_GB asks for more. Costs one byte of page map per 4 KB */
#define LAZY_VA_GB_MAX 96   /* of the alias region's 128 */
#define LAZY_HEAP_KEEP ((size_t)8 << 27)  /* 1 GB: malloc plus the 128 MB arena. The GPU driver's big blocks come from the lazy region */
static uintptr_t lazy_base, lazy_end;
static size_t lazy_given;       /* heap given back to the kernel at startup */
static size_t lazy_heap_size;   /* the heap's size before */
static uintptr_t lazy_init_info[4]; /* for the log, __libnx_initheap runs before logging */

/* 0 under some host titles; svcMapPhysicalMemory then returns InvalidState */
static u64 system_resource(void)
{
    u64 n = 0;
    return R_SUCCEEDED(svcGetInfo(&n, InfoType_SystemResourceSizeTotal, CUR_PROCESS_HANDLE, 0)) ? n : 0;
}

static int lazy_capable(void)
{
    return envIsSyscallHinted(0x01) && envIsSyscallHinted(0x2C) && envIsSyscallHinted(0x2D) && system_resource();
}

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

/* runs before malloc and stdio, so no logs here */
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
    /* hbloader keeps the start of the heap, so only the end has to match */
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

/* nothing may be mapped in the lazy region */
static int heap_restore(void)
{
    if (!lazy_given) return 0;
    void *a = NULL;
    Result rc = svcSetHeapSize(&a, lazy_heap_size);
    if (R_FAILED(rc)) { hz_logf("hzposix: lazy: heap back to %zu MB rc=0x%x", lazy_heap_size >> 20, rc); return -1; }
    lazy_given = 0;  /* the top is heap again, but unused until exit */
    return 0;
}

/* Heap pages past malloc's end. They stay heap until exit, freed blocks are kept for reuse. */
#define HEAP_TOP_MAX 16
static struct { uintptr_t at; size_t size; int used; } heap_top[HEAP_TOP_MAX];
static int heap_tops;

/* needs mman.c's lock, like all of the fixed maps */
static void *heap_top_alloc(size_t size)
{
    size_t n = (size + (2 << 20) - 1) & ~(size_t)((2 << 20) - 1);
    u64 heap_start = 0;
    for (int i = 0; i < heap_tops; i++)
        if (!heap_top[i].used && heap_top[i].size >= n && heap_top[i].size / 2 <= n) {
            heap_top[i].used = 1;
            return (void *)heap_top[i].at;
        }
    if (heap_tops == HEAP_TOP_MAX || n >= lazy_given ||
        R_FAILED(svcGetInfo(&heap_start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0)))
        return NULL;
    size_t cur = lazy_heap_size - lazy_given;
    void *a = NULL;
    Result rc = svcSetHeapSize(&a, cur + n);
    if (R_FAILED(rc)) {
        hz_logf("hzposix: heap top: %zu -> %zu MB failed rc=0x%x", cur >> 20, (cur + n) >> 20, rc);
        return NULL;
    }
    lazy_given -= n;
    heap_top[heap_tops].at = heap_start + cur;
    heap_top[heap_tops].size = n;
    heap_top[heap_tops++].used = 1;
    hz_logf("hzposix: heap top: %zu MB at 0x%llx from the lazy pool (heap %zu -> %zu MB)", n >> 20,
            (unsigned long long)(heap_start + cur), cur >> 20, (cur + n) >> 20);
    return (void *)(uintptr_t)(heap_start + cur);
}

/* 0 if p is malloc's */
static int heap_top_free(void *p)
{
    for (int i = 0; i < heap_tops; i++)
        if (heap_top[i].at == (uintptr_t)p) { heap_top[i].used = 0; return 1; }
    return 0;
}

int hzb_lazy_wanted(void) { return lazy_given != 0; }

static int in_lazy(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    return lazy_end && a >= lazy_base && a < lazy_end && n <= lazy_end - a;
}

void *hzb_lazy_region(size_t *size)
{
    if (!lazy_given) hz_logf("hzposix: lazy: off (heap override %#lx+%#lx, heap %#lx+%#lx, capable %d, system resource %lu KB)",
                             (unsigned long)lazy_init_info[0], (unsigned long)lazy_init_info[1],
                             (unsigned long)lazy_init_info[2], (unsigned long)lazy_init_info[3], lazy_capable(),
                             (unsigned long)(system_resource() >> 10));
    if (!lazy_given || lazy_end) return NULL;
    u64 alias = 0, alias_size = 0;
    if (R_FAILED(svcGetInfo(&alias, InfoType_AliasRegionAddress, CUR_PROCESS_HANDLE, 0)) ||
        R_FAILED(svcGetInfo(&alias_size, InfoType_AliasRegionSize, CUR_PROCESS_HANDLE, 0)) || alias_size < ((u64)4 << 30)) {
        hz_logf("hzposix: lazy: no alias region (%#lx+%#lx)", (unsigned long)alias, (unsigned long)alias_size);
        heap_restore();
        return NULL;
    }
    /* HZ_LAZY_VA_GB is for Unreal 5, which reserves 48 GB. If it doesn't fit: 64, then 32. */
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
    /* unmapping takes uniform blocks, so make every block RW first */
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

/* one block at a time, mixed permissions may be refused */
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

/* only what is not plain RW */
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

/* libounce-malloc.patch */
extern bool heapTakeTop(size_t size) __attribute__((weak));
#define HEAP_SPARE_FLOOR ((size_t)192 << 20) /* stays free in the heap: running out there ends the game */

/* Safer than a loan from the game's own memory. Needs mman.c's lock. */
static int heap_to_pool(size_t need)
{
    static int off;
    size_t left = hzb_lazy_free(), n = need > left ? need - left : 0;
    if (n < ((size_t)16 << 20)) n = (size_t)16 << 20;
    n = (n + (2 << 20) - 1) & ~(size_t)((2 << 20) - 1);
    /* heap_top_lo: the end of the heap is not malloc's then */
    if (off || !lazy_given || heap_top_lo || !heapTakeTop || heapGetFreeSize() < n + HEAP_SPARE_FLOOR || !heapTakeTop(n))
        return 0;
    void *a = NULL;
    size_t size = lazy_heap_size - lazy_given - n;
    Result rc = svcSetHeapSize(&a, size);
    if (R_FAILED(rc)) {
        off = 1;
        hz_logf("hzposix: lazy: heap to %zu MB failed rc=0x%x: no more heap memory for the game", size >> 20, rc);
        return 0;
    }
    lazy_given += n;
    hz_logf("hzposix: lazy: %zu MB of unused heap given to the game (heap %zu MB, %zu MB of it free)", n >> 20, size >> 20,
            (size_t)heapGetFreeSize() >> 20);
    return 1;
}

int hzb_commit(void *p, size_t n)
{
    if (!in_lazy(p, n)) return set_perm(p, n, Perm_Rw);
    Result rc = svcMapPhysicalMemory(p, n);
    if (R_FAILED(rc) && heap_to_pool(n)) rc = svcMapPhysicalMemory(p, n);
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
    /* only plain memory, nothing the GPU or the system holds */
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

/* poll's BSD flag values match Linux for these. */
#define POLL_MASK (HZ_POLLIN | HZ_POLLPRI | HZ_POLLOUT | HZ_POLLERR | HZ_POLLHUP | HZ_POLLNVAL)

int hzb_os_poll(struct hz_pollfd *fds, size_t n, int timeout_ms)
{
    struct pollfd buf[16], *p = n <= 16 ? buf : malloc(n * sizeof(*p));
    if (!p) { errno = ENOMEM; return -1; }
    for (size_t i = 0; i < n; i++) p[i] = (struct pollfd){ fds[i].fd, (short)(fds[i].events & POLL_MASK), 0 };
    int r = poll(p, (nfds_t)n, timeout_ms);
    if (r < 0 && (errno == EBADF || errno == ENOTSOCK)) {
        /* one of them is not a socket, find which */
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

/* Same priority as Wine's threads, lower ones may never run. fn must not spin. */
int hzb_thread_start(void (*fn)(void *), void *arg)
{
    static Thread t[4];
    static int n;
    if (n >= 4) return -1;
    if (R_FAILED(threadCreate(&t[n], fn, arg, NULL, 0x10000, 0x3b, -2))) return -1;
    u64 mask = 0;
    if (R_SUCCEEDED(svcGetInfo(&mask, InfoType_CoreMask, CUR_PROCESS_HANDLE, 0)) && mask)
        svcSetThreadCoreMask(t[n].handle, -1, (u32)mask); /* -1: no ideal core, any in the mask */
    if (R_FAILED(threadStart(&t[n]))) { threadClose(&t[n]); return -1; }
    n++;
    return 0;
}

int hzb_cpu_now(void) { return (int)svcGetCurrentProcessorNumber(); }

/* a thread can't pause itself */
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

/* time really spent on a core */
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

/* the wait comes back holding the mutex, so release it before ending */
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

/* Makes a paused thread end itself when it runs again. Only works while it sleeps in svcSleepThread or
 * condvarWaitTimeout. 0, or -1 if it can't. */
/* Filled by the NRO's condvarWaitTimeout wrapper (nro_main.c). Weak: hztest links without it. */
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
    if (!readable_rw(fp, 16)) return -1;
    if ((pc == sleep || pc == sleep + 4) && returns_from(lr, sleep)) {
        ((uintptr_t *)fp)[1] = (uintptr_t)exit_this_thread;
    } else if ((pc == cvwait || pc == cvwait + 4) && returns_from(lr, cvwait)) {
        /* the kernel hides the condvar here, so it comes from the wrapper in nro_main.c */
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
        /* the owner (tag) is who holds the mutex */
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

void hzb_thread_end_release(uintptr_t h, uintptr_t wake_key)
{
    svcSetThreadActivity((Handle)h, ThreadActivity_Runnable);
    if (wake_key) svcSignalProcessWideKey((u32 *)wake_key, -1);
}

/* 0 once h has ended, -1 on timeout */
int hzb_thread_end_wait(uintptr_t h, uint64_t tid, int64_t timeout_ns)
{
    s32 idx;
    Result rc = svcWaitSynchronization(&idx, (Handle *)&h, 1, timeout_ns);
    hz_logf("hzposix: exit: thread %llu %s", (unsigned long long)tid, R_SUCCEEDED(rc) ? "ended" : "did not end");
    return R_SUCCEEDED(rc) ? 0 : -1;
}
