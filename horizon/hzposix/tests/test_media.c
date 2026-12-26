#include "test.h"
#include <malloc.h>
#include <stdatomic.h>
#include <stdint.h>
static atomic_int plain_frees;
static void *host_memalign(size_t a, size_t n) { (void)a; return malloc(n); } /* the CRT's version needs its own free */
static void host_free(void *p) { plain_frees++; free(p); }
#define memalign host_memalign
#define free host_free
#define malloc_usable_size _msize
#include "../../src/horizon_media.c"
#undef free
#undef malloc_usable_size
#undef memalign

#define MB ((size_t)1 << 20)

/* some blocks are freed by another thread, like a decoder does */
#define NT 8
#define SLOTS 64
static _Atomic(unsigned char *) shared_slot[SLOTS];
static atomic_int bad;
static void check(unsigned char *b)
{
    uint32_t n;
    memcpy(&n, b, 4);
    for (uint32_t i = 4; i < n; i += i < 64 ? 1 : 61) if (b[i] != (unsigned char)(n * 7)) { bad++; return; }
    if (b[n - 1] != (unsigned char)(n * 7)) bad++;
}
static uint32_t rnd(uint32_t *s) { *s ^= *s << 13; *s ^= *s >> 17; *s ^= *s << 5; return *s; }
static DWORD WINAPI stress(void *arg)
{
    uint32_t s = 12345 + 777 * (uint32_t)(uintptr_t)arg;
    for (int i = 0; i < 40000; i++) {
        uint32_t r = rnd(&s), n = 8 + (r % 16 == 0 ? rnd(&s) % 300000 : r % 4 == 0 ? rnd(&s) % 20000 : rnd(&s) % 600);
        uint32_t al = 16u << (rnd(&s) % 4);
        void *v = NULL;
        unsigned char *b;
        if (r & 1024) { if (hz_media_posix_memalign(&v, al, n) || ((uintptr_t)v & (al - 1))) bad++; b = v; }
        else b = hz_media_malloc(n);
        if (!b || ((uintptr_t)b & 15)) { bad++; continue; }
        memset(b, (unsigned char)(n * 7), n);
        memcpy(b, &n, 4);
        if (i % 9 == 0) { /* contents survive */
            uint32_t m = n * 3;
            unsigned char *g = hz_media_realloc(b, m);
            if (!g) { bad++; continue; }
            check(g);
            b = g;
        }
        if ((b = atomic_exchange(&shared_slot[rnd(&s) % SLOTS], b))) { check(b); hz_media_free(b); }
    }
    return 0;
}

int main(void)
{
    void *p, *q;
    long heap, lazy;
    int blocks;
    _putenv("HZ_LEND_SCAN_S=0");
    _putenv("HZ_LAZY=1");
    _putenv("HZ_LAZY_MB=64");
    p = hz_media_malloc(100); /* like a constructor, before the region exists */
    assert(p && !hz_lazy_owns(p));
    hz_media_free(p);
    no_pool = 0;
    assert(hz_mmap_init_at(0, 64u << 20) == 0);
    assert(hz_mmap_lazy(&p, &(size_t){0}) == 0);
    plain_frees = 0;

    p = hz_media_malloc(5544960); /* a 1440p frame */
    assert(hz_lazy_owns(p) && hz_mmap_lazy_free() < 59 * MB);
    memset(p, 0xaa, 5544960);
    hz_media_free(p);
    assert(!plain_frees && hz_mmap_lazy_free() == 64 * MB);
    p = hz_media_calloc(3, MB); /* same pages again, must be zeroed */
    for (size_t i = 0; i < 3 * MB; i++) assert(!((char *)p)[i]);
    PASS("big blocks: lent, given back, zeroed");

    memset(p, 7, 3 * MB);
    q = hz_media_realloc(p, 6 * MB);
    assert(hz_lazy_owns(q) && ((char *)q)[3 * MB - 1] == 7);
    p = hz_media_realloc(q, 1000); /* shrinks into the arena */
    assert(chunk_of(p) && ((char *)p)[999] == 7 && hz_mmap_lazy_free() == 62 * MB);
    p = hz_media_realloc(p, 100000);
    assert(chunk_of(p) && ((char *)p)[999] == 7);
    memset(p, 9, 100000);
    hz_media_free(p);
    p = hz_media_calloc(1000, 100); /* used pages, zeroed by hand */
    for (size_t i = 0; i < 100000; i++) assert(!((char *)p)[i]);
    hz_media_free(p);
    p = malloc(50); /* newlib's strdup, grown by a library */
    memset(p, 5, 50);
    p = hz_media_realloc(p, 5000);
    assert(chunk_of(p) && ((char *)p)[49] == 5 && plain_frees == 1);
    hz_media_free(p);
    heap_bytes = 0; /* newlib's block was never counted */
    PASS("realloc and calloc");

    for (size_t al = 16; al <= 65536; al *= 2)
        for (size_t n = 1; n < 40000; n = n * 3 + 1) {
            assert(!hz_media_posix_memalign(&p, al, n) && hz_lazy_owns(p) && !((uintptr_t)p & (al - 1)));
            assert(borrowed_size(p) >= n);
            memset(p, 1, n);
            hz_media_free(p);
        }
    assert(hz_media_posix_memalign(&q, 3, 2 * MB) == EINVAL);
    p = hz_media_malloc(0);
    assert(p);
    hz_media_free(p);
    hz_media_free(NULL);
    for (int c = 0; c < NCLASSES; c++) assert(class_for(class_size(c), 1) == c);
    assert(class_size(NCLASSES - 1) == SMALL_MAX);
    PASS("every alignment and size class");

    static void *many[2000]; /* like the decoder's tables: 200 MB */
    for (int i = 0; i < 200; i++) { assert(chunk_of(many[i] = hz_media_malloc(100000 + i * 16))); memset(many[i], i, 100000); }
    hz_media_stats(&heap, &lazy, &blocks);
    assert(lazy <= 24 * (long)MB && !heap);
    for (int i = 0; i < 200; i++) { assert(((unsigned char *)many[i])[99999] == (unsigned char)i); hz_media_free(many[i]); }
    hz_media_stats(&heap, &lazy, &blocks);
    assert(!heap && blocks == 1 && lazy == (long)CHUNK && hz_mmap_lazy_free() == 62 * MB); /* only the spare chunk */
    PASS("the video's end gives the memory back");

    HANDLE t[NT];
    for (int i = 0; i < NT; i++) assert((t[i] = CreateThread(NULL, 0, stress, (void *)(uintptr_t)i, 0, NULL)));
    for (int i = 0; i < NT; i++) WaitForSingleObject(t[i], INFINITE);
    for (int i = 0; i < SLOTS; i++) if ((p = atomic_exchange(&shared_slot[i], NULL))) { check(p); hz_media_free(p); }
    hz_media_stats(&heap, &lazy, &blocks);
    assert(!bad && !heap && blocks == 1 && hz_mmap_lazy_free() == 62 * MB);
    PASS("8 threads, blocks freed by others");

    p = hz_media_malloc(61 * MB); /* the game has the pool: fall back to malloc and still free right */
    q = hz_media_malloc(12 * MB);
    assert(hz_lazy_owns(p) && q && !hz_lazy_owns(q));
    int n = 0;
    while (n < 2000 && chunk_of(many[n] = hz_media_malloc(200000))) n++;
    assert(n && n < 2000 && many[n] && !hz_lazy_owns(many[n]));
    for (int i = 0; i <= n; i++) hz_media_free(many[i]);
    hz_media_free(q);
    hz_media_free(p);
    hz_media_stats(&heap, &lazy, &blocks);
    assert(!heap && blocks == 1 && hz_mmap_lazy_free() == 62 * MB);
    PASS("fallback when nothing can be lent");

    p = hz_media_malloc(1000);
    borrow_mode = 0;
    _putenv("HZ_MEDIA_LAZY=0"); /* older blocks must still be freed right */
    q = hz_media_malloc(4 * MB);
    assert(chunk_of(p) && q && !hz_lazy_owns(q));
    hz_media_free(p);
    hz_media_free(q);
    p = hz_media_malloc(1000);
    assert(p && !hz_lazy_owns(p));
    hz_media_free(p);
    hz_media_stats(&heap, &lazy, &blocks);
    assert(!heap && blocks == 1);
    PASS("the option off");
    return 0;
}
