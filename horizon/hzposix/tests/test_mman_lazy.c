/* The lazy region (hz_mmap_lazy): memory only for accessible pages. On the host a reservation with a
 * commit budget stands in for the alias region and the Horizon pool (HZ_LAZY=1, HZ_LAZY_MB=8). */
#include "test.h"

#define PG HZ_PAGE_SIZE
#define MB ((size_t)1 << 20)
#define ANON (HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS)
#define FIX (ANON | HZ_MAP_FIXED)
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)

/* The page has memory (a lent page is decommitted). Asks the OS: never reads the page. */
static int page_committed(const void *p)
{
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(p, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT;
}

int main(void)
{
    /* lending: no scanner thread (deterministic: hz_lend_scan runs its pass by hand), no age rule
     * (the blocks are committed just before they are lent) */
    _putenv("HZ_LEND_SCAN_S=0");
    _putenv("HZ_LEND_MIN_AGE=0");
    _putenv("HZ_LEND_RESUME_MB=0"); /* the 8 MB budget: any free resumes lending (the dry test sets its own) */
    _putenv("HZ_LAZY=1");
    _putenv("HZ_LAZY_MB=8");
    assert(hz_mmap_init_at(0, 64u << 20) == 0);
    void *lb, *ab;
    size_t ls, as;
    assert(hz_mmap_lazy(&lb, &ls) == 0 && lb && ls >= 64 * MB);
    hz_mmap_arena(&ab, &as);
    assert((char *)lb + ls <= (char *)ab || (char *)ab + as <= (char *)lb);
    assert(hz_mmap_lazy_free() == 8 * MB);
    PASS("lazy region next to the arena, full budget");

    /* a reservation (PROT_NONE) far bigger than the budget costs nothing */
    char *r = (char *)lb;
    assert(hz_mmap(r, 512 * MB, HZ_PROT_NONE, FIX, -1, 0) == r);
    assert(hz_mmap_lazy_free() == 8 * MB);
    PASS("PROT_NONE reservation costs nothing");

    /* committing pieces takes memory, zeroed */
    assert(hz_mprotect(r, 2 * MB, RW) == 0);
    assert(r[0] == 0 && r[2 * MB - 1] == 0);
    memset(r, 0xab, 2 * MB);
    assert(hz_mmap_lazy_free() == 6 * MB);
    assert(hz_mprotect(r + 100 * MB, 4 * MB, RW) == 0);
    assert(hz_mmap_lazy_free() == 2 * MB);
    PASS("commit takes memory");

    /* past the budget: ENOMEM, nothing changes */
    errno = 0;
    assert(hz_mprotect(r + 200 * MB, 4 * MB, RW) == -1 && errno == ENOMEM);
    assert(hz_mmap_lazy_free() == 2 * MB);
    PASS("out of memory is ENOMEM");

    /* read-only / no access keep the memory and the contents */
    assert(hz_mprotect(r, 2 * MB, HZ_PROT_READ) == 0 && (unsigned char)r[5] == 0xab);
    assert(hz_mprotect(r, 2 * MB, HZ_PROT_NONE) == 0);
    assert(hz_mprotect(r, 2 * MB, RW) == 0 && (unsigned char)r[5] == 0xab);
    assert(hz_mmap_lazy_free() == 2 * MB);
    PASS("protection changes keep the memory");

    /* decommit (MAP_FIXED PROT_NONE, as Wine's decommit) gives it back; recommit is zeroed */
    assert(hz_mmap(r + 100 * MB, 4 * MB, HZ_PROT_NONE, FIX, -1, 0) == r + 100 * MB);
    assert(hz_mmap_lazy_free() == 6 * MB);
    assert(hz_mprotect(r + 64 * 1024, 64 * 1024, HZ_PROT_NONE) == 0);
    assert(hz_mmap(r + 64 * 1024, 64 * 1024, HZ_PROT_NONE, FIX, -1, 0) == r + 64 * 1024);  /* a hole in a commit */
    assert(hz_mmap_lazy_free() == 6 * MB + 64 * 1024);
    assert(hz_mprotect(r, 2 * MB, RW) == 0 && r[64 * 1024] == 0 && (unsigned char)r[0] == 0xab);
    assert(hz_mmap_lazy_free() == 6 * MB);
    PASS("decommit gives memory back, a hole recommits zeroed");

    /* munmap gives it back too; the region is not a fixed region */
    assert(hz_munmap(r, 512 * MB) == 0);
    assert(hz_mmap_lazy_free() == 8 * MB);
    errno = 0;
    assert(hz_unmap_fixed(lb, ls) == -1 && errno == EINVAL);
    assert(hz_mmap(r, PG, RW, FIX, -1, 0) == r && r[0] == 0);
    PASS("munmap gives memory back; region stays");

    /* plain hz_mmap(NULL) stays in the arena */
    char *h = hz_mmap(NULL, 4 * PG, RW, ANON, -1, 0);
    assert(h != HZ_MAP_FAILED && (char *)ab <= h && h < (char *)ab + as);
    PASS("anonymous mmap without an address uses the arena");

    /* hz_lazy_alloc: the tail past what hz_mmap_lazy reports, same budget, aligned, zeroed */
    size_t before = hz_mmap_lazy_free();
    char *g = hz_lazy_alloc(2 * MB + 1, MB);
    assert(g && hz_lazy_owns(g) && !hz_lazy_owns(r) && g >= (char *)lb + ls);
    assert(((uintptr_t)g & (MB - 1)) == 0 && g[0] == 0 && g[2 * MB] == 0);
    memset(g, 0x5a, 2 * MB + 1);
    assert(hz_lazy_block_size(g) == 2 * MB + PG && hz_lazy_dev_used() == 2 * MB + PG);
    assert(hz_mmap_lazy_free() == before - 2 * MB - PG);
    assert(hz_lazy_alloc(64 * MB, PG) == NULL && hz_mmap_lazy_free() == before - 2 * MB - PG);
    char *g2 = hz_lazy_alloc(PG, 0);
    assert(g2 && g2 != g && hz_lazy_block_size(g2) == PG);
    hz_lazy_release(g);
    hz_lazy_release(g2);
    assert(hz_mmap_lazy_free() == before && hz_lazy_dev_used() == 0 && hz_lazy_block_size(g) == 0);
    g = hz_lazy_alloc(MB, MB);
    assert(g && g[5] == 0);
    hz_lazy_release(g);
    PASS("hz_lazy_alloc blocks share the budget and come back zeroed");

    /* out of pool: the never-written top of a big block is lent to the commit that would fail.
     * (main: no scanner thread, age 0) */
    _putenv("HZ_LEND_MIN_MB=1");
    size_t base_free = hz_mmap_lazy_free();
    char *big = r + 600 * MB, *other = r + 700 * MB;
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB); /* written: the first MB and the last page */
    big[6 * MB - 1] = 0x33;
    assert(hz_mmap_lazy_free() == base_free - 6 * MB);
    assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other); /* only 2 MB left: lends from big */
    assert(other[0] == 0 && other[4 * MB - 1] == 0);
    memset(other, 0x22, 4 * MB);
    assert((unsigned char)big[MB - 1] == 0x11 && big[MB] == 0); /* written part and the gap keep memory */
    size_t run = 5 * MB / PG - 1, lent = (run - 2 * (run / 4)) * PG; /* the middle half of the null run (short run: gaps of a quarter) */
    assert((unsigned char)big[6 * MB - 1] == 0x33);
    assert(hz_mmap_lazy_free() == base_free - 6 * MB + lent - 4 * MB);
    assert(hz_lent_bytes() == lent);
    assert(hz_mprotect(big + 5 * MB, MB, HZ_PROT_READ) == 0); /* lent pages: recorded only */
    PASS("a failing commit takes a never-written run of a big block");

    assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 4 * MB) == 0);
    assert(hz_mmap_lazy_free() == base_free);
    _putenv("HZ_LEND_MIN_MB=0");
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    errno = 0;
    assert(hz_mprotect(other, 4 * MB, RW) == -1 && errno == ENOMEM); /* lending off */
    assert(hz_munmap(big, 6 * MB) == 0 && hz_mmap_lazy_free() == base_free);
    PASS("lent memory comes back with the block; HZ_LEND_MIN_MB=0 turns lending off");

    /* the runtime switch (the in-game menu): off stops new loans and keeps what is lent; on lends again */
    {
        char *third = r + 720 * MB;
        assert(!hz_lend_enabled()); /* HZ_LEND_MIN_MB=0 wins over the switch */
        _putenv("HZ_LEND_MIN_MB=1");
        assert(hz_lend_enabled());
        assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
        memset(big, 0x11, MB);
        big[6 * MB - 1] = 0x33;
        assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other && hz_lent_bytes() == lent); /* lends */
        hz_lend_set_enabled(0);
        assert(!hz_lend_enabled());
        assert(hz_lent_bytes() == lent); /* what is lent stays lent */
        errno = 0;
        assert(hz_mprotect(third, 2 * MB, RW) == -1 && errno == ENOMEM); /* pool short, switched off: no loan */
        hz_lend_scan(); /* a pass by hand still runs (tests); the scanner thread skips its passes while off */
        errno = 0;
        assert(hz_mprotect(third, 2 * MB, RW) == -1 && errno == ENOMEM && hz_lent_bytes() == lent);
        assert((unsigned char)big[MB - 1] == 0x11 && (unsigned char)big[6 * MB - 1] == 0x33);
        hz_lend_set_enabled(1);
        assert(hz_lend_enabled());
        assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 4 * MB) == 0 && hz_lent_bytes() == 0);
        assert(hz_mmap_lazy_free() == base_free);
        assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
        memset(big, 0x11, MB);
        big[6 * MB - 1] = 0x33;
        assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other && hz_lent_bytes() == lent); /* on: lends again */
        assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 4 * MB) == 0 && hz_lent_bytes() == 0);
        assert(hz_mmap_lazy_free() == base_free);
        PASS("hz_lend_set_enabled: off stops new loans and keeps the lent ones, on lends again");
    }

    /* short null holes between written pages are never lent */
    _putenv("HZ_LEND_MIN_MB=1");
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    for (size_t o = 0; o < 6 * MB; o += 2 * PG) big[o] = 1; /* every other page written */
    errno = 0;
    assert(hz_mprotect(other, 4 * MB, RW) == -1 && errno == ENOMEM);
    assert(hz_munmap(big, 6 * MB) == 0 && hz_mmap_lazy_free() == base_free);
    PASS("null holes shorter than a run are not lent");

    /* the scanner's candidates: same window as the full scan, the pages read in full at lend time */
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB);
    big[6 * MB - 1] = 0x33;
    hz_lend_scan();
    assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other);
    assert(hz_lent_bytes() == lent && hz_mmap_lazy_free() == base_free - 6 * MB + lent - 4 * MB);
    assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 4 * MB) == 0);
    assert(hz_lent_bytes() == 0 && hz_mmap_lazy_free() == base_free);
    PASS("lending from the scanner's candidates");

    /* a page written after the scan: the candidate is dropped, the written byte keeps its memory */
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB);
    big[6 * MB - 1] = 0x33;
    hz_lend_scan();
    big[4 * MB + MB / 2] = 0x44; /* inside the candidate window (2.25-4.75 MB) */
    /* the full scan lends the middle of the 3.5 MB run below it (1.75 MB): ask for 3 MB, 1 MB short */
    assert(hz_mmap(other, 3 * MB, RW, FIX, -1, 0) == other);
    assert(big[4 * MB + MB / 2] == 0x44 && hz_lent_bytes() > 0 && hz_lent_bytes() < lent);
    assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 3 * MB) == 0 && hz_lent_bytes() == 0);
    PASS("a page written after the scan is not lent");

    /* boot 1219t: a lend that finds nothing stops lending (no more scans) until HZ_LEND_RESUME_MB are
     * freed (boot 1219u: 128 KB frees brought the scans back) */
    {
        char *small1 = r + 800 * MB, *small2 = r + 810 * MB;
        size_t blen = base_free - 2 * MB; /* big, then two 1 MB blocks: the pool is empty */
        _putenv("HZ_LEND_RESUME_MB=2");
        assert(blen >= 5 * MB);
        assert(hz_mmap(big, blen, RW, FIX, -1, 0) == big);
        for (size_t o = 0; o < blen; o += 2 * PG) big[o] = 1; /* nothing lendable */
        assert(hz_mmap(small1, MB, RW, FIX, -1, 0) == small1);
        assert(hz_mmap(small2, MB, RW, FIX, -1, 0) == small2);
        errno = 0;
        assert(hz_mprotect(other, 4 * MB, RW) == -1 && errno == ENOMEM); /* scans, finds nothing: dry */
        memset(big + MB, 0, blen - MB - PG); /* a null run again, but no memory was freed */
        errno = 0;
        assert(hz_mprotect(other, 4 * MB, RW) == -1 && errno == ENOMEM && hz_lent_bytes() == 0); /* no scan */
        assert(hz_munmap(small1, MB) == 0); /* 1 MB freed: under HZ_LEND_RESUME_MB, still dry */
        errno = 0;
        assert(hz_mprotect(other, 4 * MB, RW) == -1 && errno == ENOMEM && hz_lent_bytes() == 0);
        assert(hz_munmap(small2, MB) == 0); /* 2 MB freed: lending resumes */
        assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other && hz_lent_bytes() > 0);
        assert(hz_munmap(big, blen) == 0 && hz_munmap(other, 4 * MB) == 0);
        assert(hz_lent_bytes() == 0 && hz_mmap_lazy_free() == base_free);
        _putenv("HZ_LEND_RESUME_MB=0");
        PASS("nothing to lend: no scans until HZ_LEND_RESUME_MB are freed");
    }

    /* young pages: neither the scanner nor the aged full scan take them; the last resort does */
    _putenv("HZ_LEND_MIN_AGE=3600");
    assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
    memset(big, 0x11, MB);
    big[6 * MB - 1] = 0x33;
    hz_lend_scan();
    assert(hz_mmap(other, 4 * MB, RW, FIX, -1, 0) == other);
    assert(hz_lent_bytes() == lent); /* the logged young fallback, same window */
    assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, 4 * MB) == 0 && hz_lent_bytes() == 0);
    _putenv("HZ_LEND_MIN_AGE=0");
    PASS("young pages are lent only as the last resort");

    /* the lend position (start | middle | end) inside the window [lo + gap, hi - gap) of the null run,
     * both paths, two loans each: the second grows the span the first began. The null run of big is
     * pages 256-1535 (5 MB - a page), gaps of a quarter (319): the window is pages 575-1216. Loans of
     * 1 MB (256 pages): HZ_LEND_CHUNK_KB keeps them at what the commit asks. */
    _putenv("HZ_LEND_CHUNK_KB=64");
    {
        static const struct { int pos; size_t lo1, hi1, lo2, hi2; } want[] = {
            { HZ_LEND_POS_START, 575, 831, 575, 1087 },
            { HZ_LEND_POS_MIDDLE, 767, 1023, 704, 1216 }, /* centred, then the roomier side, then the other */
            { HZ_LEND_POS_END, 960, 1216, 704, 1216 },
        };
        char *other2 = r + 705 * MB, *filler = r + 740 * MB;
        for (int scan = 0; scan < 2; scan++)
            for (size_t w = 0; w < sizeof(want) / sizeof(*want); w++) {
                hz_lend_set_position(want[w].pos);
                assert(hz_lend_position() == want[w].pos);
                assert(hz_mmap(big, 6 * MB, RW, FIX, -1, 0) == big);
                memset(big, 0x11, MB);
                big[6 * MB - PG] = big[6 * MB - 1] = 0x33; /* the scanner's sample sees the first byte */
                size_t fill = hz_mmap_lazy_free() - MB / 2; /* half a MB left: each 1 MB commit lends 1 MB */
                assert(hz_mmap(filler, fill, RW, FIX, -1, 0) == filler);
                memset(filler, 0x55, fill); /* written: nothing to lend there */
                if (scan) hz_lend_scan();
                for (int loan = 0; loan < 2; loan++) {
                    char *o = loan ? other2 : other;
                    size_t lo = loan ? want[w].lo2 : want[w].lo1, hi = loan ? want[w].hi2 : want[w].hi1;
                    assert(hz_mmap(o, MB, RW, FIX, -1, 0) == o);
                    memset(o, 0x22, MB);
                    assert(hz_lent_bytes() == (hi - lo) * PG && hi - lo == (size_t)(loan + 1) * MB / PG);
                    for (size_t k = 560; k < 1230; k++) /* lent pages are decommitted, every other one kept */
                        assert(page_committed(big + k * PG) == (k < lo || k >= hi));
                }
                assert((unsigned char)big[MB - 1] == 0x11 && (unsigned char)big[6 * MB - 1] == 0x33);
                assert(hz_munmap(big, 6 * MB) == 0 && hz_munmap(other, MB) == 0 && hz_munmap(other2, MB) == 0);
                assert(hz_munmap(filler, fill) == 0);
                assert(hz_lent_bytes() == 0 && hz_mmap_lazy_free() == base_free);
            }
        /* HZ_LEND_POS wins over the setting; a value it does not know is ignored */
        _putenv("HZ_LEND_POS=end");
        hz_lend_set_position(HZ_LEND_POS_START);
        assert(hz_lend_position() == HZ_LEND_POS_END);
        _putenv("HZ_LEND_POS=top");
        assert(hz_lend_position() == HZ_LEND_POS_START);
        _putenv("HZ_LEND_POS=");
        hz_lend_set_position(7); /* not a position: middle */
        assert(hz_lend_position() == HZ_LEND_POS_MIDDLE);
        assert(!strcmp(hz_lend_position_name(HZ_LEND_POS_START), "start") &&
               !strcmp(hz_lend_position_name(HZ_LEND_POS_END), "end"));
    }
    _putenv("HZ_LEND_CHUNK_KB=");
    PASS("lend position start / middle / end: the full scan and the scanner, the span grows contiguous");

    assert(hz_mmap_shutdown() == 0);
    PASS("shutdown");
    puts("test_mman_lazy: all passed");
    return 0;
}
