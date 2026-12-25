/* The arena falls back to the heap when the low base cannot be had (on the console: no RO session,
 * address taken, RO refuses). Here something else already holds an explicit base, which (unlike
 * the default base, test_mman_move.c) is not moved. */
#include "test.h"

#define PG HZ_PAGE_SIZE
#define ANON (HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS)
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)

static char g_log[1024];
static void log_line(const char *line)
{
    strncat(g_log, line, sizeof(g_log) - strlen(g_log) - 2);
    strcat(g_log, "|");
    printf("  log %s", line);
    puts("");
}

int main(void)
{
    const uintptr_t at = 0x300000000ull;
    void *squat = VirtualAlloc((void *)at, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
    assert(squat == (void *)at);
    hz_set_log(log_line);
    assert(hz_mmap_init_at(at, 64u << 20) == 0);
    void *base;
    size_t size;
    hz_mmap_arena(&base, &size);
    assert(base && base != squat && size == 64u << 20 && !hz_mmap_arena_fixed());
    assert(strstr(g_log, "no fixed arena") && strstr(g_log, "on the heap"));
    PASS("low base taken: heap arena, logged");

    char *a = hz_mmap(NULL, 4 * PG, RW, ANON, -1, 0);
    assert(a != HZ_MAP_FAILED && (char *)base <= a && a < (char *)base + size && a[0] == 0);
    a[0] = 1;
    assert(hz_munmap(a, 4 * PG) == 0);
    PASS("heap arena maps");

    errno = 0;
    assert(hz_map_fixed(squat, 0x10000, RW) == HZ_MAP_FAILED && errno == EEXIST);
    char *f = (char *)0x3b0000000ull; /* fixed regions still work beside a heap arena */
    assert(hz_mmap(f, 0x10000, RW, ANON | HZ_MAP_FIXED, -1, 0) == f && f[0] == 0);
    assert(hz_unmap_fixed(f, 0x10000) == 0);
    PASS("fixed regions beside the heap arena");

    hz_set_log(NULL);
    puts("test_mman_fallback: all passed");
    return 0;
}
