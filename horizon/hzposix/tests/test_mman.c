#include "test.h"
#include <fcntl.h>
#include <io.h>

#define PG HZ_PAGE_SIZE
#define ANON (HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS)
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)
/* Does touching p fault? Host only: SEH checks the protection the backend applied. Nothing on
 * Horizon catches faults (any fault kills the process); the console test reads permissions with
 * svcQueryMemory instead. clang only catches faults raised inside a call, hence the noinline. */
static __declspec(noinline) void touch_w(volatile char *p) { *p = 1; }
static __declspec(noinline) void touch_r(volatile char *p) { (void)*p; }
static int faults_on_write(volatile char *p)
{
    __try { touch_w(p); } __except (EXCEPTION_EXECUTE_HANDLER) { return 1; }
    return 0;
}
static int faults_on_read(volatile char *p)
{
    __try { touch_r(p); } __except (EXCEPTION_EXECUTE_HANDLER) { return 1; }
    return 0;
}
static int va_free(void *p)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.State == MEM_FREE;
}
static char g_log[512];
static void log_line(const char *line)
{
    snprintf(g_log, sizeof(g_log), "%s", line);
    printf("  log %s\n", line);
}

/* Fixed-address regions outside the arena: hz_map_fixed and MAP_FIXED routed to it. On the host
 * 0x7ffe0000 is Windows' own KUSER_SHARED_DATA (and 0x140000000 a usual .exe base), so other
 * addresses stand in for them; hztest uses the real ones on the console. */
static void test_fixed(char *arena, size_t arena_size)
{
    char *f = (char *)0x380000000ull;
    const size_t fs = 2u << 20;
    assert(va_free(f));
    assert(hz_map_fixed(f, fs, RW) == f && !va_free(f));
    for (size_t i = 0; i < fs; i += PG) assert(f[i] == 0);
    memset(f, 0x3c, fs);
    PASS("hz_map_fixed RW, zeroed");

    errno = 0;
    assert(hz_map_fixed(f + 16 * PG, PG, RW) == HZ_MAP_FAILED && errno == EEXIST); /* inside a region */
    errno = 0;
    assert(hz_map_fixed(f - 0x10000, 0x20000, RW) == HZ_MAP_FAILED && errno == EEXIST); /* straddles it */
    errno = 0;
    assert(hz_map_fixed(arena + arena_size - 0x10000, 0x20000, RW) == HZ_MAP_FAILED && errno == EEXIST); /* the arena */
    errno = 0;
    assert(hz_map_fixed(GetModuleHandleA(NULL), 0x10000, RW) == HZ_MAP_FAILED && errno == EEXIST); /* this .exe */
    errno = 0;
    assert(hz_map_fixed(f + fs + 1, PG, RW) == HZ_MAP_FAILED && errno == EINVAL);
    errno = 0;
    assert(hz_map_fixed(f + fs, PG, RW | HZ_PROT_EXEC) == HZ_MAP_FAILED && errno == EACCES);
    assert(va_free(f + fs));
    PASS("hz_map_fixed refuses overlaps / bad arguments");

    assert(hz_mprotect(f, PG, HZ_PROT_READ) == 0 && faults_on_write(f) && !faults_on_read(f) && f[0] == 0x3c);
    assert(hz_mprotect(f, 2 * PG, HZ_PROT_NONE) == 0 && faults_on_read(f) && faults_on_read(f + PG));
    assert(hz_mprotect(f, fs, RW) == 0 && f[0] == 0x3c && f[PG] == 0x3c && !faults_on_write(f + 2 * PG));
    PASS("mprotect R / None / RW on a fixed region, contents kept");

    assert(hz_mmap(f + PG, PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == f + PG && f[PG] == 0 && f[0] == 0x3c);
    errno = 0;
    assert(hz_mmap(f, PG, RW, ANON | HZ_MAP_FIXED_NOREPLACE, -1, 0) == HZ_MAP_FAILED && errno == EEXIST);
    errno = 0; /* partly in the region, partly outside */
    assert(hz_mmap(f + fs - PG, 2 * PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == HZ_MAP_FAILED && errno == ENOMEM);
    assert(hz_munmap(f + 4 * PG, PG) == 0 && faults_on_read(f + 4 * PG) && !va_free(f)); /* hole: region stays */
    char *h = hz_mmap(f + 4 * PG, PG, RW, ANON, -1, 0); /* hint inside the region's hole */
    assert(h == f + 4 * PG && h[0] == 0);
    PASS("MAP_FIXED / hint / partial munmap inside a fixed region");

    errno = 0;
    assert(hz_unmap_fixed(f, fs - PG) == -1 && errno == EINVAL);
    errno = 0;
    assert(hz_unmap_fixed(arena, arena_size) == -1 && errno == EINVAL); /* the arena is not one */
    assert(hz_unmap_fixed(f, fs) == 0 && va_free(f));
    assert(hz_map_fixed(f, fs, HZ_PROT_READ) == f && f[fs - 1] == 0 && faults_on_write(f)); /* again: fresh zeros */
    assert(hz_unmap_fixed(f, fs) == 0 && va_free(f));
    PASS("hz_unmap_fixed, then map again");

    /* MAP_FIXED outside the arena routes to a fixed region; the last munmap drops it */
    char *g = (char *)0x390000000ull;
    assert(hz_mmap(g, 0x10000, RW, ANON | HZ_MAP_FIXED, -1, 0) == g && g[0] == 0 && !va_free(g));
    g[0] = 1;
    assert(hz_mprotect(g, 0x10000, HZ_PROT_READ) == 0 && faults_on_write(g));
    assert(hz_munmap(g, 0x8000) == 0 && !va_free(g));
    assert(hz_munmap(g + 0x8000, 0x8000) == 0 && va_free(g));
    assert(hz_mmap(g, 0x10000, HZ_PROT_NONE, ANON | HZ_MAP_FIXED_NOREPLACE, -1, 0) == g && faults_on_read(g));
    assert(hz_mprotect(g, PG, RW) == 0 && g[0] == 0);
    assert(hz_munmap(g, 0x10000) == 0 && va_free(g));
    PASS("MAP_FIXED / NOREPLACE outside the arena -> fixed region, dropped by munmap");

    /* region limit */
    char *l = (char *)0x3a0000000ull;
    int n = 0;
    while (n <= HZ_FIXED_MAX && hz_map_fixed(l + (size_t)n * 0x10000, 0x10000, RW) != HZ_MAP_FAILED) n++;
    assert(n == HZ_FIXED_MAX && errno == ENOMEM);
    for (int i = 0; i < n; i++) assert(hz_unmap_fixed(l + (size_t)i * 0x10000, 0x10000) == 0);
    assert(va_free(l));
    PASS("HZ_FIXED_MAX regions");
}

int main(void)
{
    void *base;
    size_t size;
    hz_set_log(log_line);
    assert(hz_mmap_init(256u << 20) == 0); /* chosen size, before the first mmap */
    errno = 0;
    assert(hz_mmap_init(0) == -1 && errno == EBUSY);
    hz_mmap_arena(&base, &size);
    assert(size == 256u << 20);
    /* the low arena: one fixed mapping at HZ_ARENA_LOW_BASE (host: VirtualAlloc there) */
    assert((uintptr_t)base == HZ_ARENA_LOW_BASE && hz_mmap_arena_fixed() && strstr(g_log, "fixed (low VA)"));
    char *b = base;
    PASS("arena init (fixed, low VA)");

    /* anonymous, zeroed, writable */
    char *a = hz_mmap(NULL, 3 * PG, RW, ANON, -1, 0);
    assert(a != HZ_MAP_FAILED && (uintptr_t)a % PG == 0);
    for (unsigned i = 0; i < 3 * PG; i++) assert(a[i] == 0);
    memset(a, 0xab, 3 * PG);
    PASS("anonymous map");

    /* hint inside a free range is honoured; an occupied hint falls back elsewhere */
    char *hint = b + 1000 * PG;
    char *h = hz_mmap(hint, PG, RW, ANON, -1, 0);
    assert(h == hint);
    char *h2 = hz_mmap(hint, PG, RW, ANON, -1, 0);
    assert(h2 != HZ_MAP_FAILED && h2 != hint);
    PASS("hint address");

    /* MAP_FIXED_NOREPLACE refuses overlap; MAP_FIXED replaces with fresh zero pages */
    errno = 0;
    assert(hz_mmap(a + PG, PG, RW, ANON | HZ_MAP_FIXED_NOREPLACE, -1, 0) == HZ_MAP_FAILED && errno == EEXIST);
    assert(hz_mmap(a + PG, PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == a + PG);
    assert(a[PG] == 0 && (unsigned char)a[0] == 0xab && (unsigned char)a[2 * PG] == 0xab);
    char *f = b + 2000 * PG;
    assert(hz_mmap(f, 2 * PG, RW, ANON | HZ_MAP_FIXED_NOREPLACE, -1, 0) == f);
    errno = 0;
    assert(hz_mmap(a + 1, PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == HZ_MAP_FAILED && errno == EINVAL);
    errno = 0; /* straddles the arena's end: refused */
    assert(hz_mmap(b + size - PG, 2 * PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == HZ_MAP_FAILED && errno == ENOMEM);
    PASS("MAP_FIXED / MAP_FIXED_NOREPLACE");

    /* munmap of the middle page splits the mapping */
    assert(hz_munmap(a + PG, PG) == 0);
    assert(faults_on_read(a + PG));
    assert((unsigned char)a[0] == 0xab && (unsigned char)a[2 * PG] == 0xab);
    assert(hz_mmap(a + PG, PG, RW, ANON | HZ_MAP_FIXED_NOREPLACE, -1, 0) == a + PG); /* hole is free again */
    assert(hz_munmap(a, 3 * PG) == 0);
    assert(faults_on_read(a) && faults_on_read(a + 2 * PG));
    PASS("munmap split");

    /* mprotect: R blocks writes, NONE blocks reads, RW restores; unmapped -> ENOMEM; EXEC -> EACCES */
    char *p = hz_mmap(NULL, 2 * PG, RW, ANON, -1, 0);
    p[0] = 7;
    assert(hz_mprotect(p, PG, HZ_PROT_READ) == 0);
    assert(faults_on_write(p) && !faults_on_read(p) && p[0] == 7 && !faults_on_write(p + PG));
    assert(hz_mprotect(p, 2 * PG, HZ_PROT_NONE) == 0);
    assert(faults_on_read(p) && faults_on_read(p + PG));
    assert(hz_mprotect(p, 2 * PG, RW) == 0 && p[0] == 7 && !faults_on_write(p + PG));
    errno = 0;
    assert(hz_mprotect(p, 3 * PG, HZ_PROT_READ) == -1 && errno == ENOMEM);
    errno = 0;
    assert(hz_mprotect(p, PG, HZ_PROT_READ | HZ_PROT_EXEC) == -1 && errno == EACCES);
    errno = 0;
    assert(hz_mmap(NULL, PG, HZ_PROT_READ | HZ_PROT_EXEC, ANON, -1, 0) == HZ_MAP_FAILED && errno == EACCES);
    char *ro = hz_mmap(NULL, PG, HZ_PROT_READ, ANON, -1, 0);
    assert(ro != HZ_MAP_FAILED && faults_on_write(ro) && ro[0] == 0);
    PASS("mprotect / PROT_EXEC refused");

    /* file-backed MAP_PRIVATE copies the file; MAP_SHARED file -> ENODEV (Wine falls back to read()) */
    const char *path = "hz_test_file.tmp";
    int fd = _open(path, _O_CREAT | _O_TRUNC | _O_RDWR | _O_BINARY, 0600);
    assert(fd >= 0);
    static char data[PG + 100];
    for (int i = 0; i < (int)sizeof(data); i++) data[i] = (char)(i * 7);
    assert(_write(fd, data, sizeof(data)) == (int)sizeof(data));
    char *m = hz_mmap(NULL, 2 * PG, RW, HZ_MAP_PRIVATE, fd, 0);
    assert(m != HZ_MAP_FAILED && !memcmp(m, data, sizeof(data)) && m[sizeof(data)] == 0);
    char *m2 = hz_mmap(NULL, 100, HZ_PROT_READ, HZ_MAP_PRIVATE, fd, PG);
    assert(m2 != HZ_MAP_FAILED && !memcmp(m2, data + PG, 100));
    errno = 0;
    assert(hz_mmap(NULL, PG, RW, HZ_MAP_SHARED, fd, 0) == HZ_MAP_FAILED && errno == ENODEV);
    _close(fd);
    _unlink(path);
    PASS("file MAP_PRIVATE / MAP_SHARED refused");

    /* memfd: every MAP_SHARED hands out the same arena memory by reference (wineserver sections) */
    int mf = hz_memfd_create("wine", HZ_MFD_CLOEXEC);
    assert(mf >= HZ_FD_BASE);
    errno = 0;
    assert(hz_mmap(NULL, PG, RW, HZ_MAP_SHARED, mf, 0) == HZ_MAP_FAILED && errno == EINVAL); /* no size yet */
    assert(hz_ftruncate(mf, 2 * PG) == 0);
    char *s1 = hz_mmap(NULL, 2 * PG, RW, HZ_MAP_SHARED, mf, 0);
    char *s2 = hz_mmap(NULL, 2 * PG, RW, HZ_MAP_SHARED, mf, 0);
    assert(s1 != HZ_MAP_FAILED && s1 == s2 && s1[0] == 0);
    s1[0] = 0x7e;
    s1[PG] = 0x11;
    assert(s2[0] == 0x7e && s2[PG] == 0x11); /* a write through one view shows in the other */
    assert(hz_mmap(NULL, PG, RW, HZ_MAP_SHARED, mf, PG) == s1 + PG); /* offset */
    assert(hz_pwrite(mf, "\xab\xcd", 2, PG - 1) == 2);
    assert(s1[PG - 1] == (char)0xab && s1[PG] == (char)0xcd); /* pwrite shows through a view */
    char rb[2] = { 0 };
    assert(hz_pread(mf, rb, 2, PG - 1) == 2 && rb[0] == (char)0xab && rb[1] == (char)0xcd); /* and reads back */
    errno = 0;
    assert(hz_pwrite(mf, rb, 1, 2 * PG) == -1 && errno == EINVAL); /* write past end */
    assert(hz_pread(mf, rb, 1, 2 * PG) == 0); /* read at end = EOF */
    errno = 0;
    assert(hz_mmap(NULL, 2 * PG, RW, HZ_MAP_SHARED, mf, 2 * PG) == HZ_MAP_FAILED && errno == EINVAL); /* past the end */
    errno = 0;
    assert(hz_mmap(NULL, PG, RW, HZ_MAP_PRIVATE, mf, 0) == HZ_MAP_FAILED && errno == EINVAL); /* needs MAP_SHARED */
    assert(hz_munmap(s1, 2 * PG) == 0 && s2[0] == 0x7e); /* munmap of a view is a no-op until close */
    assert(hz_close(mf) == 0);
    PASS("memfd MAP_SHARED by reference");

    /* zero-fault design: pages are zeroed when they become accessible, never on first touch */
    char *z = hz_mmap(NULL, 4 * PG, RW, ANON, -1, 0);
    memset(z, 0x5a, 4 * PG);
    assert(hz_munmap(z, 4 * PG) == 0);
    char *zn = hz_mmap(z, 4 * PG, HZ_PROT_NONE, ANON | HZ_MAP_FIXED, -1, 0); /* reserve-style */
    assert(zn == z && faults_on_read(z));
    assert(hz_mprotect(z + PG, 2 * PG, HZ_PROT_READ) == 0); /* exposes stale pages: zeroed first */
    assert(z[PG] == 0 && z[3 * PG - 1] == 0 && faults_on_write(z + PG) && faults_on_read(z));
    assert(hz_mprotect(z, 4 * PG, RW) == 0); /* runs NONE+stale / R / NONE+stale in one call */
    for (unsigned i = 0; i < 4 * PG; i++) assert(z[i] == 0);
    memset(z, 0x6b, 4 * PG);
    assert(hz_mmap(z + PG, PG, RW, ANON | HZ_MAP_FIXED, -1, 0) == z + PG); /* replace: zero again */
    assert(z[PG] == 0 && z[2 * PG - 1] == 0 && (unsigned char)z[0] == 0x6b && (unsigned char)z[2 * PG] == 0x6b);
    /* mixed protections in one call (R, RW, NONE runs) */
    assert(hz_mprotect(z, PG, HZ_PROT_READ) == 0 && hz_mprotect(z + 2 * PG, PG, HZ_PROT_NONE) == 0);
    assert(hz_mprotect(z, 4 * PG, RW) == 0 && (unsigned char)z[2 * PG] == 0x6b && !faults_on_write(z + 2 * PG));
    assert(hz_munmap(z, 4 * PG) == 0);
    PASS("lazy zeroing / mixed runs");

    test_fixed(b, size);

    puts("test_mman: all passed");
    return 0;
}
