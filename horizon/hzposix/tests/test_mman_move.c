/* The default arena base taken (seen on the console: something at 8 GiB on one boot): the arena
 * moves up 1 GiB at a time, still below HZ_GUEST_VA_LIMIT, instead of falling back to the heap. */
#include "test.h"

extern uintptr_t hzb_host_refuse_va;

int main(int argc, char **argv)
{
    if (argc > 1) { /* run in its own process: the arena is one-shot */
        hzb_host_refuse_va = HZ_ARENA_LOW_BASE;
        assert(hz_mmap_init(64u << 20) == 0);
        void *base;
        size_t size;
        hz_mmap_arena(&base, &size);
        assert(hz_mmap_arena_fixed() && (uintptr_t)base == HZ_ARENA_LOW_BASE + (1ull << 30));
        PASS("default base refused (EINVAL): fixed arena 1 GiB up");
        return 0;
    }
    void *squat = VirtualAlloc((void *)(uintptr_t)HZ_ARENA_LOW_BASE, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
    assert(squat == (void *)(uintptr_t)HZ_ARENA_LOW_BASE);
    assert(hz_mmap_init(64u << 20) == 0);
    void *base;
    size_t size;
    hz_mmap_arena(&base, &size);
    assert(hz_mmap_arena_fixed() && size == 64u << 20);
    assert((uintptr_t)base == HZ_ARENA_LOW_BASE + (1ull << 30));
    PASS("default base taken: fixed arena 1 GiB up");
    puts("test_mman_move: all passed");
    return 0;
}
