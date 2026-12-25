/* A 96 GB lazy region (HZ_LAZY_VA_GB, the app's "Reserva estendida"): Unreal 5's allocator reserves 48 GB
 * at startup, commits a few pages here and there and may give it all back. */
#include "test.h"
#include <time.h>

#define MB ((size_t)1 << 20)
#define GB ((size_t)1 << 30)
#define FIX (HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS | HZ_MAP_FIXED)
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)
static long ms(void) { return (long)(clock() * 1000 / CLOCKS_PER_SEC); }

int main(void)
{
    _putenv("HZ_LEND_SCAN_S=0");
    _putenv("HZ_LAZY=1");
    _putenv("HZ_LAZY_MB=64");
    _putenv("HZ_LAZY_VA_GB=96");
    assert(hz_mmap_init_at(0, 64u << 20) == 0);
    void *lb;
    size_t ls;
    long t0 = ms();
    assert(hz_mmap_lazy(&lb, &ls) == 0 && ls == 92 * GB); /* 4 GB of it are the GPU's tail */
    PASS("96 GB region");
    char *r = (char *)lb + 40 * GB;
    long t1 = ms();
    assert(hz_mmap(r, 48 * GB, HZ_PROT_NONE, FIX, -1, 0) == r && hz_mmap_lazy_free() == 64 * MB);
    long t2 = ms();
    for (size_t i = 0; i < 48; i++) { /* one piece of each pool */
        assert(hz_mprotect(r + i * GB, MB, RW) == 0);
        memset(r + i * GB, (int)i + 1, MB);
    }
    assert(hz_mmap_lazy_free() == 16 * MB);
    for (size_t i = 0; i < 48; i++) assert(r[i * GB] == (char)(i + 1) && r[i * GB + MB - 1] == (char)(i + 1));
    PASS("48 GB reserved, 48 MB used");
    void *g = hz_lazy_alloc(2 * MB, 65536); /* the tail still works */
    assert(g && (char *)g >= (char *)lb + ls);
    hz_lazy_release(g);
    long t3 = ms();
    assert(hz_munmap(r, 48 * GB) == 0 && hz_mmap_lazy_free() == 64 * MB);
    long t4 = ms();
    assert(hz_mmap_shutdown() == 0);
    printf("  setup %ld ms, reserve %ld ms, release %ld ms\n", t1 - t0, t2 - t1, t4 - t3);
    PASS("released");
    return 0;
}
