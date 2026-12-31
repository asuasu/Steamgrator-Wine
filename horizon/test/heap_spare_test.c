/* Host check of libounce-malloc.patch: the spare end of the heap goes to whoever needs it first (Linux):
 *   heap_spare_test.sh <libounce>/nx */
#include MALLOC_C
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#define MB ((size_t)1 << 20)
char *fake_heap_start, *fake_heap_end;

static size_t size = 1024 * MB;

/* before mimalloc's own constructor, as on the console */
__attribute__((constructor( 100 ))) static void heap_init(void)
{
    fake_heap_start = mmap( (void *)0x5000000000, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0 );
    assert( fake_heap_start != MAP_FAILED );
    fake_heap_end = fake_heap_start + size;
    _mallocInitialize();
}

int main( int argc, char **argv )
{
    static char *p[4096];
    size_t n = 0, total, before;
    char *heap = (char *)0x5000000000;
    int take = argc > 1 ? atoi( argv[1] ) : 0; /* MB taken before the heap fills up */

    total = heapGetTotalSize();
    before = heapGetFreeSize();
    assert( total == size && before > 1000 * MB );

    if (take)
    {
        assert( heapTakeTop( take * MB ));
        assert( heapGetFreeSize() == before - take * MB && heapGetTotalSize() == total );
        assert( !mprotect( heap + size - take * MB, take * MB, PROT_NONE )); /* gone, as on the console */
        assert( !heapTakeTop( 500 * MB ));                                   /* the main arena is there */
    }
    while (n < 4096 && (p[n] = mi_malloc( MB / 2 ))) memset( p[n++], 1, MB / 2 );
    fprintf( stderr, "take %d MB: %zu MB allocated, %zu MB free\n", take, n / 2, (size_t)heapGetFreeSize() / MB );
    assert( n / 2 >= 960 - take ); /* the spare end serves the heap too */
    if (!take) assert( !heapTakeTop( 16 * MB ) && heapGetFreeSize() < 64 * MB );
    while (n) mi_free( p[--n] );
    for (int i = 0; i < 100000; i++)
    {
        char *q = mi_malloc( 16 + i % 60000 );
        assert( q );
        q[0] = 1;
        mi_free( q );
    }
    puts( "heap spare ok" );
    return 0;
}
