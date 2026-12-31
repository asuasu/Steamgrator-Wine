/* the wide margins are lent only when the commit would fail otherwise */
#include "test.h"

#define MB ((size_t)1 << 20)
#define FIX (HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS | HZ_MAP_FIXED)
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)

int main(void)
{
    _putenv("HZ_LEND_SCAN_S=0");
    _putenv("HZ_LEND_MIN_AGE=0");
    _putenv("HZ_LAZY=1");
    _putenv("HZ_LAZY_MB=200");
    _putenv("HZ_LAZY_VA_GB=8");
    assert(hz_mmap_init_at(0, 64u << 20) == 0);
    void *lb;
    size_t ls;
    assert(hz_mmap_lazy(&lb, &ls) == 0);
    /* the other blocks stay under the 64 MB a loan needs */
    char *big = (char *)lb + 64 * MB, *a = (char *)lb + 512 * MB, *b = a + 128 * MB, *c = b + 128 * MB, *d = c + 128 * MB;
    assert(hz_mmap(big, 168 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB);
    memset(big + 167 * MB, 0x33, MB); /* a null run of 166 MB, 38 MB of it outside the margins */

    assert(hz_mmap(a, 48 * MB, RW, FIX, -1, 0) == a);
    memset(a, 0x22, 48 * MB);
    assert(hz_lent_bytes() >= 16 * MB && hz_lent_bytes() <= 38 * MB);
    PASS("wide margins first");

    assert(hz_mmap(b, 48 * MB, RW, FIX, -1, 0) == b);
    memset(b, 0x44, 48 * MB);
    assert(hz_mmap(c, 48 * MB, RW, FIX, -1, 0) == c);
    assert(hz_lent_bytes() > 100 * MB && hz_lent_bytes() <= 150 * MB);
    memset(big + MB, 0x55, 8 * MB); /* the narrow margins are still there */
    memset(big + 159 * MB, 0x55, 8 * MB);
    assert(big[0] == 0x11 && big[168 * MB - 1] == 0x33 && a[48 * MB - 1] == 0x22 && b[0] == 0x44 && !c[0]);
    PASS("narrow margins instead of running out");

    errno = 0;
    assert(hz_mmap(d, 60 * MB, HZ_PROT_NONE, FIX, -1, 0) == d && hz_mprotect(d, 60 * MB, RW) == -1 && errno == ENOMEM);
    PASS("out of memory when even those are lent");

    assert(hz_munmap(big, 168 * MB) == 0 && hz_munmap(a, 48 * MB) == 0 && hz_munmap(b, 48 * MB) == 0 && hz_munmap(c, 48 * MB) == 0);
    assert(hz_lent_bytes() == 0 && hz_mmap_lazy_free() == 200 * MB);
    assert(hz_mmap(big, 168 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB);
    memset(big + 167 * MB, 0x33, MB);
    assert(hz_mmap(a, 48 * MB, RW, FIX, -1, 0) == a && hz_lent_bytes() <= 38 * MB);
    PASS("wide margins again once memory was freed");
    assert(hz_munmap(big, 168 * MB) == 0 && hz_munmap(a, 48 * MB) == 0 && hz_munmap(d, 60 * MB) == 0);
    assert(hz_mmap_shutdown() == 0);
    return 0;
}
