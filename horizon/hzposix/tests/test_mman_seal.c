/* hz_seal_image: a fixed region holding an image becomes executable in its exec ranges, contents
 * kept, and those pages stay RX. On the host the code is x86-64; on the console the RO path is what
 * spikes/imageseal checks. */
#include "test.h"

#define PG HZ_PAGE_SIZE
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)

static int va_free(void *p)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.State == MEM_FREE;
}

int main(void)
{
    char *f = (char *)0x390000000ull; /* region: header page, code page, data page */
    const size_t fs = 3 * PG;
    struct hz_exec_range code = { PG, PG };
    static const unsigned char ret42[] = { 0xb8, 0x2a, 0x00, 0x00, 0x00, 0xc3 }; /* mov eax, 42; ret */

    assert(va_free(f));
    assert(hz_map_fixed(f, fs, RW) == f);
    memcpy(f + PG, ret42, sizeof(ret42));
    strcpy(f, "header");
    strcpy(f + 2 * PG, "data");
    assert(hz_mprotect(f, PG, HZ_PROT_READ) == 0); /* the header R before the seal: kept after */

    struct hz_exec_range bad = { PG + 1, PG };
    assert(hz_seal_image(f, fs, &bad, 1) == -1 && errno == EINVAL);
    assert(hz_seal_image(f, 2 * PG, &code, 1) == -1 && errno == EINVAL); /* not the whole region */
    assert(hz_seal_image(f, fs, &code, 0) == -1 && errno == EINVAL);
    PASS("bad arguments refused");

    assert(hz_seal_image(f, fs, &code, 1) == 0);
    assert(((int (*)(void))(f + PG))() == 42);
    assert(!strcmp(f, "header") && !strcmp(f + 2 * PG, "data"));
    MEMORY_BASIC_INFORMATION mbi;
    assert(VirtualQuery(f, &mbi, sizeof(mbi)) && mbi.Protect == PAGE_READONLY);
    PASS("sealed: code runs, contents and data protections kept");

    assert(hz_seal_image(f, fs, &code, 1) == -1 && errno == EINVAL); /* once */
    assert(hz_mprotect(f + PG, PG, RW) == -1 && errno == EACCES);
    assert(hz_mprotect(f, fs, RW) == -1 && errno == EACCES); /* nothing changed */
    assert(VirtualQuery(f, &mbi, sizeof(mbi)) && mbi.Protect == PAGE_READONLY);
    assert(hz_mprotect(f + PG, PG, HZ_PROT_READ) == 0 && ((int (*)(void))(f + PG))() == 42); /* stays RX */
    assert(hz_mprotect(f, fs, HZ_PROT_READ) == 0 && ((int (*)(void))(f + PG))() == 42);
    assert(hz_mprotect(f + 2 * PG, PG, RW) == 0);
    strcpy(f + 2 * PG, "data2");
    assert(hz_mmap(f + PG, PG, RW, HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS | HZ_MAP_FIXED, -1, 0) == HZ_MAP_FAILED && errno == EACCES);
    PASS("code pages: WRITE refused, READ keeps them RX, MAP_FIXED refused");

    assert(hz_munmap(f, fs) == 0 && va_free(f));
    PASS("munmap of the sealed region frees it");
    printf("test_mman_seal: all passed\n");
    return 0;
}
