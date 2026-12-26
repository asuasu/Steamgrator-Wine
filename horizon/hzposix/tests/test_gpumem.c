#include "test.h"
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>

/* malloc refuses blocks of refuse_from bytes up to refuse_to, like mimalloc with a heap in pieces */
static atomic_size_t refuse_from = SIZE_MAX, refuse_to = SIZE_MAX;
static atomic_int plain_frees;
static int refused(size_t n) { return n >= refuse_from && n < refuse_to; }
static void *host_malloc(size_t n) { return refused(n) ? NULL : malloc(n); }
static void *host_calloc(size_t n, size_t s) { return refused(n * s) ? NULL : calloc(n, s); }
static void *host_realloc(void *p, size_t n) { return refused(n) ? NULL : realloc(p, n); }
static void *host_memalign(size_t a, size_t n) { (void)a; return host_malloc(n); }
static void host_free(void *p) { plain_frees++; free(p); }
unsigned long heapGetFreeSize(void) { return 160ul << 20; }
unsigned long heapGetTotalSize(void) { return 1024ul << 20; }
#define malloc host_malloc
#define calloc host_calloc
#define realloc host_realloc
#define memalign host_memalign
#define free host_free
#define malloc_usable_size _msize
#include "../../src/horizon_media.c"
#include "../../src/horizon_gpumem.c"
#undef malloc
#undef calloc
#undef realloc
#undef memalign
#undef free
#undef malloc_usable_size

#define MB ((size_t)1 << 20)
#define KB ((size_t)1 << 10)

static atomic_int bad;
static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static void fill(unsigned char *b, uint32_t n) { memset(b, (unsigned char)(n * 7), n); memcpy(b, &n, 4); }
static void check(unsigned char *b)
{
    uint32_t n;
    memcpy(&n, b, 4);
    for (uint32_t i = 4; i < n; i += i < 64 ? 1 : 61) if (b[i] != (unsigned char)(n * 7)) { bad++; return; }
}
#define SLOTS 32
static _Atomic(unsigned char *) slot[SLOTS];
static void *stress(void *arg)
{
    uint32_t s = 991 + 777 * (uint32_t)(uintptr_t)arg;
    for (int i = 0; i < 20000; i++) {
        uint32_t n = 8 + rnd(&s) % (i % 8 ? 3000 : 400000);
        unsigned char *b = rnd(&s) & 1 ? hz_gpu_malloc(n) : hz_gpu_memalign(64, n);
        if (!b) { bad++; continue; }
        fill(b, n);
        if (i % 5 == 0) {
            if (!(b = hz_gpu_realloc(b, n * 2))) { bad++; continue; }
            check(b);
        }
        if (i % 50 == 0) refuse_from = rnd(&s) & 1 ? 1 : SIZE_MAX; /* the heap fills and empties meanwhile */
        if ((b = atomic_exchange(&slot[rnd(&s) % SLOTS], b))) { check(b); hz_gpu_free(b); }
    }
    return NULL;
}

int main(void)
{
    void *p, *q;
    long heap, lazy;
    int blocks;
    _putenv("HZ_LEND_SCAN_S=0");
    _putenv("HZ_LAZY=1");
    _putenv("HZ_LAZY_MB=128");
    _putenv("HZ_MEDIA_LAZY=0"); /* the videos' option does not matter here */
    assert(hz_mmap_init_at(0, 64u << 20) == 0);
    assert(hz_mmap_lazy(&p, &(size_t){0}) == 0);

    p = hz_gpu_malloc(51208);
    assert(p && !hz_lazy_owns(p));
    hz_gpu_free(p);
    assert(plain_frees == 1 && hz_mmap_lazy_free() == 128 * MB);
    PASS("malloc first while it works");

    refuse_from = 10 * KB;
    refuse_to = 512 * KB;
    p = hz_gpu_malloc(51208); /* DARK SOULS III, 26/12/2026 */
    assert(p && hz_rescue_size(p) >= 51208);
    memset(p, 3, 51208);
    q = hz_gpu_realloc(p, 120000);
    assert(q && hz_rescue_size(q) >= 120000 && ((char *)q)[51207] == 3);
    hz_gpu_free(q);
    p = hz_gpu_calloc(1000, 60);
    for (int i = 0; i < 60000; i++) assert(!((char *)p)[i]);
    hz_gpu_free(p);
    p = hz_gpu_malloc(400 * KB);
    assert(hz_lazy_owns(p) && !hz_rescue_size(p));
    memset(p, 4, 400 * KB);
    q = hz_gpu_realloc(p, 300 * KB);
    assert(hz_lazy_owns(q) && ((char *)q)[300 * KB - 1] == 4);
    q = hz_gpu_realloc(q, 100); /* back to malloc */
    assert(!hz_lazy_owns(q) && ((char *)q)[99] == 4);
    p = hz_gpu_realloc(q, 51208); /* malloc's block grown when malloc refuses */
    assert(hz_rescue_size(p) && ((char *)p)[99] == 4);
    hz_gpu_free(p);
    for (size_t al = 16; al <= 65536; al *= 2) {
        p = hz_gpu_memalign(al, 51208);
        assert(hz_lazy_owns(p) && !((uintptr_t)p & (al - 1)));
        hz_gpu_free(p);
    }
    assert(hz_gpu_calloc(SIZE_MAX / 2, 3) == NULL);
    assert(hz_gpu_realloc(NULL, 0) != (void *)1);
    hz_gpu_free(NULL);
    assert(hz_mmap_lazy_free() == 126 * MB); /* only the spare chunk */
    q = hz_media_malloc(1000);
    assert(borrow_mode == 2 && !hz_lazy_owns(q)); /* still off for the videos */
    hz_media_free(q);
    PASS("small blocks from the lazy region when malloc refuses");

    refuse_from = SIZE_MAX;
    HANDLE t[8];
    for (int i = 0; i < 8; i++) t[i] = test_start(stress, (void *)(uintptr_t)i);
    for (int i = 0; i < 8; i++) test_join(t[i]);
    for (int i = 0; i < SLOTS; i++) if ((p = atomic_exchange(&slot[i], NULL))) { check(p); hz_gpu_free(p); }
    hz_media_stats(&heap, &lazy, &blocks);
    assert(!bad && blocks == 1 && hz_mmap_lazy_free() == 126 * MB);
    PASS("8 threads while malloc starts and stops refusing");

    refuse_from = 1;
    refuse_to = SIZE_MAX;
    static void *all[4000];
    int n = 0;
    while (n < 4000 && (all[n] = hz_gpu_malloc(200000))) n++;
    assert(n > 400 && n < 4000);
    hz_gpu_free(all[--n]);
    assert((all[n++] = hz_gpu_malloc(200000))); /* asks again at once, no back-off */
    while (n) hz_gpu_free(all[--n]);
    assert(hz_mmap_lazy_free() == 126 * MB);
    PASS("nothing left anywhere: NULL, then works again");
    return 0;
}
