#include "test.h"
#include <stdint.h>
#include "../../src/horizon_condwait.c"

static void *hammer(void *arg)
{
    uint32_t base = (uint32_t)(uintptr_t)arg;
    for (uint32_t i = 0; i < 20000; i++) {
        uint32_t h = base + (i << 15);
        uintptr_t cv = 0, m = 0;
        int s = hz_cond_wait_begin(h, h + 1, h + 2);
        assert(s >= 0);
        assert(!hz_cond_wait_lookup(h, &cv, &m) && cv == h + 1 && m == h + 2);
        hz_cond_wait_end(s);
        assert(hz_cond_wait_lookup(h, &cv, &m));
    }
    return NULL;
}

int main(void)
{
    uintptr_t cv, m;
    int s[256];
    for (uint32_t h = 1; h <= 5000; h++) hz_cond_wait_end(hz_cond_wait_begin(h << 15 | 7, 8, 16));
    s[0] = hz_cond_wait_begin(0x7e01b8, 0x1000, 0x2000);
    assert(s[0] >= 0 && !hz_cond_wait_lookup(0x7e01b8, &cv, &m) && cv == 0x1000 && m == 0x2000);
    PASS("a wait is on record after 5000 other threads waited");
    for (int i = 1; i < 256; i++) assert((s[i] = hz_cond_wait_begin(i << 15 | 0x1b8, i, i)) >= 0);
    assert(hz_cond_wait_begin(0x999, 1, 1) == -1);
    hz_cond_wait_end(-1);
    hz_cond_wait_end(s[3]); /* a hole before others that share the start slot */
    for (int i = 4; i < 256; i++) assert(!hz_cond_wait_lookup(i << 15 | 0x1b8, &cv, &m) && cv == (uintptr_t)i);
    for (int i = 0; i < 256; i++) if (i != 3) hz_cond_wait_end(s[i]);
    PASS("full table refuses, holes hide nobody");
    HANDLE h[4];
    for (int i = 0; i < 4; i++) h[i] = test_start(hammer, (void *)(uintptr_t)(i + 1));
    for (int i = 0; i < 4; i++) test_join(h[i]);
    PASS("4 threads, 80000 waits");
    return 0;
}
