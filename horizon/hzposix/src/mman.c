/* One state byte per page. Pages are zeroed when they become accessible, there are no faults to do it later. */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

/* STALE: not zeroed since unmap. The low bits are the protection */
#define USED  0x80
#define STALE 0x40
#define PROT  0x07
#define RW (HZ_PROT_READ | HZ_PROT_WRITE)
#define RX (HZ_PROT_READ | HZ_PROT_EXEC) /* sealed code page, can't change until the region goes */
#define IS_X(st) (((st) & PROT) == RX)
#define MIN_ARENA (64 * (size_t)HZ_PAGE_SIZE)

struct region {
    uint8_t *base;
    size_t npages;
    uint8_t *state;
    void *cookie; /* handle from hzb_fixed_map */
    int fixed;    /* made by hzb_fixed_map */
    int lazy;     /* memory only for accessible pages, never dropped */
};

static hzb_mutex lock;
static struct region regs[1 + HZ_FIXED_MAX]; /* regs[0]: the arena once nregs > 0 */
static size_t nregs;
/* when each 1 MB was last committed, 0 = never. New ones aren't lent, the game may still fill them */
#define GRAN_PAGES (((size_t)1 << 20) / HZ_PAGE_SIZE)
static uint32_t *born;
static struct region *lazy_region(void);
static size_t lent_pages;

/* the GPU driver's big blocks go at the end of the lazy region */
static size_t dev_pages(const struct region *r)
{
    size_t n = ((size_t)4 << 30) / HZ_PAGE_SIZE;
    return n < r->npages / 8 ? n : r->npages / 8;
}

/* TODO: fixed table, raise it if the log says it is full */
#define DEV_MAX 2048
static struct { uint8_t *base; size_t len; } dev[DEV_MAX];
static uintptr_t dev_lo, dev_hi; /* set by lazy_init, read without the lock */

/* memfds, only close frees them */
#define SHARED_MAX 128
static struct { uint8_t *base; size_t len; } shared[SHARED_MAX];
static size_t nshared;
static int in_shared(uintptr_t a) /* needs lock */
{
    for (size_t i = 0; i < nshared; i++)
        if (a >= (uintptr_t)shared[i].base && a < (uintptr_t)shared[i].base + shared[i].len) return 1;
    return 0;
}

static void log_stderr(const char *line) { fprintf(stderr, "%s\n", line); }
static void (*volatile log_fn)(const char *) = log_stderr;

void hz_set_log(void (*fn)(const char *line)) { log_fn = fn; }

void hz_logf(const char *fmt, ...)
{
    void (*fn)(const char *) = log_fn;
    if (!fn) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fn(line);
}

static size_t pages_of(size_t len) { return (len + HZ_PAGE_SIZE - 1) / HZ_PAGE_SIZE; }

/* needs lock. Without a lazy region everything stays in the arena */
static void lazy_init(void)
{
    size_t size = 0;
    uint8_t *b = hzb_lazy_region(&size);
    if (!b) return;
    size_t n = size / HZ_PAGE_SIZE;
    uint8_t *st = malloc(n);
    if (!st) {
        hz_logf("hzposix: no page map for the lazy region (%llu KB)", (unsigned long long)(n >> 10));
        hzb_lazy_shutdown(b, size);
        return;
    }
    memset(st, STALE | HZ_PROT_NONE, n);
    born = calloc(n / GRAN_PAGES + 1, sizeof(*born)); /* NULL: every page counts as old */
    regs[nregs++] = (struct region){ b, n, st, NULL, 0, 1 };
    dev_hi = (uintptr_t)b + n * HZ_PAGE_SIZE;
    dev_lo = dev_hi - dev_pages(&regs[nregs - 1]) * HZ_PAGE_SIZE;
    hz_logf("hzposix: lazy region at %p, %llu GB of address space, %llu MB of memory to commit", (void *)b,
            (unsigned long long)(size >> 30), (unsigned long long)(hzb_lazy_free() >> 20));
}

/* one fixed mapping at low if the backend can, else a heap block */
static int arena_init(uintptr_t low, size_t wish, int fixed_only)
{
    if (nregs) return 0;
    uint8_t *b = NULL;
    void *cookie = NULL;
    size_t size = 0;
    int fixed = 0;
    if (low) {
        size_t want = wish ? wish : hzb_arena_default();
        if (!wish && low < HZ_GUEST_VA_LIMIT && want > HZ_GUEST_VA_LIMIT - low) want = (size_t)(HZ_GUEST_VA_LIMIT - low);
        int err = EINVAL;
        uintptr_t base = low;
        /* sometimes taken: move up 1 GiB at a time, then retry smaller */
        int movable = low == (uintptr_t)HZ_ARENA_LOW_BASE;
        for (;;) {
            want &= ~(size_t)(HZ_PAGE_SIZE - 1);
            if (want < MIN_ARENA || base % HZ_PAGE_SIZE || base + want < base) break;
            if (!hzb_fixed_map(base, want, &cookie)) { b = (uint8_t *)base; size = want; fixed = 1; low = base; break; }
            err = errno;
            if ((err == EEXIST || err == EINVAL) && movable) { /* EINVAL: RO refused (0xdc01), e.g. across a kernel region */
                if (base + ((uintptr_t)1 << 30) + want <= HZ_GUEST_VA_LIMIT) { base += (uintptr_t)1 << 30; continue; }
                if (wish) break;
                base = low;
                want /= 2;
                continue;
            }
            if (wish || err != ENOMEM) break;
            want /= 2; /* back off until the heap gives it */
        }
        if (!fixed) {
            hz_logf("hzposix: no fixed arena at 0x%llx (%llu MB): errno %d%s", (unsigned long long)low,
                    (unsigned long long)(want >> 20), err, fixed_only ? "" : ", falling back to the heap");
            if (fixed_only) { errno = err; return -1; }
        }
    }
    if (!fixed) {
        size = wish;
        if (!(b = hzb_arena(&size))) {
            hz_logf("hzposix: no heap arena either (%llu MB wished)", (unsigned long long)(wish >> 20));
            return -1;
        }
    }
    size_t n = size / HZ_PAGE_SIZE;
    uint8_t *st = malloc(n);
    if (!st) {
        if (fixed && !hzb_commit(b, size)) hzb_fixed_unmap(low, size, cookie);
        return -1; /* TODO: a heap arena leaks here, but init is one-shot */
    }
    memset(st, STALE | HZ_PROT_NONE, n);
    regs[0] = (struct region){ b, n, st, cookie, fixed, 0 };
    nregs = 1;
    hz_logf("hzposix: mmap arena %s at %p, %llu MB", fixed ? "fixed (low VA)" : "on the heap", (void *)b,
            (unsigned long long)(size >> 20));
    /* WoW64 needs it too, for its 64-bit side */
    lazy_init();
    return 0;
}

/* -1 if none */
static int region_of(uintptr_t a, size_t len)
{
    for (size_t i = 0; i < nregs; i++) {
        uintptr_t b = (uintptr_t)regs[i].base, e = b + regs[i].npages * HZ_PAGE_SIZE;
        if (a >= b && a < e && len <= e - a) return (int)i;
    }
    return -1;
}

static int overlaps(uintptr_t a, size_t len)
{
    for (size_t i = 0; i < nregs; i++) {
        uintptr_t b = (uintptr_t)regs[i].base, e = b + regs[i].npages * HZ_PAGE_SIZE;
        if (a < e && b < a + len) return 1;
    }
    return 0;
}

/* -1 if unaligned or outside */
static int page_range(const struct region *r, void *addr, size_t len, size_t *first, size_t *count)
{
    uintptr_t a = (uintptr_t)addr, b = (uintptr_t)r->base;
    if (a % HZ_PAGE_SIZE || len == 0 || a < b) return -1;
    *first = (a - b) / HZ_PAGE_SIZE;
    *count = pages_of(len);
    return *first + *count <= r->npages && *count <= r->npages ? 0 : -1;
}

static int range_free(const struct region *r, size_t first, size_t count)
{
    for (size_t i = first; i < first + count; i++)
        if (r->state[i] & USED) return 0;
    return 1;
}

/* TODO: linear search, change it if it shows up in profiles */
static size_t find_free(const struct region *r, size_t count)
{
    size_t run = 0;
    for (size_t i = 0; i < r->npages; i++) {
        run = r->state[i] & USED ? 0 : run + 1;
        if (run == count) return i + 1 - count;
    }
    return (size_t)-1;
}

/* the kernel refuses a change over mixed states, so go run by run */
static size_t run_end(const struct region *r, size_t i, size_t end, uint8_t mask)
{
    size_t j = i + 1;
    while (j < end && (r->state[j] & mask) == (r->state[i] & mask)) j++;
    return j;
}

/* Games commit far more than they use. When memory runs out, take some from big blocks that are still zero.
 * If the game touches a lent page it ends, so stay far from the used ones. */
#define LENT 0x20 /* committed for its owner, but its memory was lent away */

/* kept at each end: 1/8, at least 64 MB, 1/4 if the run is short */
#define LEND_GAP_FLOOR_PAGES (((size_t)64 << 20) / HZ_PAGE_SIZE)
#define LEND_GAP_PAGES (((size_t)8 << 20) / HZ_PAGE_SIZE)    /* least kept when lend_tight */
/* needs lock. Set when the commit would fail otherwise: a game rarely survives that */
static int lend_tight;
static size_t lend_gap(size_t len)
{
    static size_t div;
    if (!div) {
        const char *e = getenv("HZ_LEND_GAP_DIV");
        size_t d = e && *e ? strtoull(e, NULL, 10) : 8;
        div = d < 4 ? 4 : d > 64 ? 64 : d;
    }
    size_t gap = lend_tight ? len / 32 : len / div, least = lend_tight ? LEND_GAP_PAGES : LEND_GAP_FLOOR_PAGES;
    if (gap < least) gap = least;
    if (2 * gap >= len) gap = len / 4;
    return gap;
}
#define LEND_CHUNK_PAGES lend_chunk_pages(64)                /* least taken per loan: fewer scans */
#define LEND_RUN_PAGES (((size_t)(lend_tight ? 32 : 64) << 20) / HZ_PAGE_SIZE)   /* shortest null run to lend from, skips lone pages between written data */

/* HZ_LEND_CHUNK_KB overrides def_mb, for the host tests */
static size_t lend_chunk_pages(size_t def_mb)
{
    const char *e = getenv("HZ_LEND_CHUNK_KB");
    size_t kb = e && *e ? strtoull(e, NULL, 10) : def_mb << 10;
    size_t n = (kb << 10) / HZ_PAGE_SIZE;
    return n ? n : 1;
}

/* HZ_LEND_POS wins over the app setting. Middle by default, heaps get there last */
static volatile int lend_pos_set = HZ_LEND_POS_MIDDLE;

static int lend_pos_parse(const char *v)
{
    if (!v || !*v) return -1;
    if (!strcmp(v, "start")) return HZ_LEND_POS_START;
    if (!strcmp(v, "middle")) return HZ_LEND_POS_MIDDLE;
    if (!strcmp(v, "end")) return HZ_LEND_POS_END;
    return -1;
}

const char *hz_lend_position_name(int pos)
{
    return pos == HZ_LEND_POS_START ? "start" : pos == HZ_LEND_POS_END ? "end" : "middle";
}

int hz_lend_position(void)
{
    int env = lend_pos_parse(getenv("HZ_LEND_POS"));
    return env >= 0 ? env : __atomic_load_n(&lend_pos_set, __ATOMIC_SEQ_CST);
}

void hz_lend_set_position(int pos)
{
    if (pos != HZ_LEND_POS_START && pos != HZ_LEND_POS_END) pos = HZ_LEND_POS_MIDDLE;
    __atomic_store_n(&lend_pos_set, pos, __ATOMIC_SEQ_CST);
    const char *e = getenv("HZ_LEND_POS");
    int env = lend_pos_parse(e);
    if (env >= 0 && env != pos)
        hz_logf("hzposix: lazy: memory lender position %s (HZ_LEND_POS=%s overrides the setting %s)",
                hz_lend_position_name(env), e, hz_lend_position_name(pos));
    else
        hz_logf("hzposix: lazy: memory lender position %s%s", hz_lend_position_name(pos),
                e && *e && env < 0 ? " (HZ_LEND_POS not start|middle|end: ignored)" : "");
}

/* needs lock. Picks the next loan, 0 when all lent */
static int lend_pick(const struct region *r, size_t wlo, size_t whi, size_t n, int pos, size_t *s, size_t *t)
{
    size_t a = whi, b = wlo;
    for (size_t m = wlo; m < whi; m++)
        if (r->state[m] & LENT) { if (m < a) a = m; b = m + 1; }
    if (a >= b) { /* nothing lent here yet */
        if (n > whi - wlo) n = whi - wlo;
        if (!n) return 0;
        *s = pos == HZ_LEND_POS_START ? wlo : pos == HZ_LEND_POS_END ? whi - n : wlo + (whi - wlo - n) / 2;
        *t = *s + n;
        return 1;
    }
    size_t below = a - wlo, above = whi - b;
    if (!below && !above) return 0;
    int down = pos == HZ_LEND_POS_START ? below > 0 : pos == HZ_LEND_POS_END ? !above : below >= above;
    if (down) { if (n > below) n = below; *s = a - n; *t = a; }
    else { if (n > above) n = above; *s = b; *t = b + n; }
    return 1;
}

/* needs lock. Some pages turn out unmapped and reading them crashes, so ask the kernel first */
static uintptr_t rd_lo, rd_hi;
static int rd_ok;
static void readable_forget(void) { rd_lo = rd_hi = 0; }
static int page_readable(const uint8_t *p)
{
    uintptr_t a = (uintptr_t)p;
    if (a < rd_lo || a >= rd_hi) {
        uintptr_t until;
        rd_ok = hzb_readable(p, &until);
        rd_lo = a;
        rd_hi = until > a ? until : a + HZ_PAGE_SIZE;
        if (!rd_ok) {
            static int told;
            if (told++ < 10)
                hz_logf("hzposix: lazy: WARNING page %p is committed and RW in our table but not readable (kernel block up to %p): not read", (void *)p, (void *)rd_hi);
        }
    }
    return rd_ok;
}

static int page_zero(const uint8_t *p)
{
    uint64_t k[4];
    if (!page_readable(p) || !hzb_query(p, k)) return 0; /* not lendable, never touch it */
    const uint64_t *q = (const uint64_t *)p;
    for (size_t i = 0; i < HZ_PAGE_SIZE / sizeof(*q); i++)
        if (q[i]) return 0;
    return 1;
}

/* lent pages have no memory, never read them */
static int page_null(struct region *r, size_t k) { return (r->state[k] & LENT) || page_zero(r->base + k * HZ_PAGE_SIZE); }

static uint32_t now_s(void) { return (uint32_t)(hzb_now_ns() / 1000000000u); }

/* HZ_LEND_MIN_AGE: seconds before new memory can be lent */
static uint32_t lend_min_age(void)
{
    const char *e = getenv("HZ_LEND_MIN_AGE");
    return e && *e ? (uint32_t)strtoul(e, NULL, 10) : 30;
}

static int page_old(const struct region *r, size_t k, uint32_t now, uint32_t age)
{
    return !r->lazy || !born || !born[k / GRAN_PAGES] || now - born[k / GRAN_PAGES] >= age;
}

/* aged = 0: ignore the age */
static int page_free(struct region *r, size_t k, int aged, uint32_t now, uint32_t age)
{
    return (r->state[k] & LENT) || ((!aged || page_old(r, k, now, age)) && page_zero(r->base + k * HZ_PAGE_SIZE));
}

/* Quick guess, the page is read in full before it is lent. The kernel's answer stays in x9-x12 for the crash
 * report. */
static int page_zero_sampled(const uint8_t *p)
{
    uint64_t q[4];
    if (!page_readable(p)) return 0;
    if (!hzb_query(p, q)) {
        static int told;
        if (told++ < 10)
            hz_logf("hzposix: lazy: scanner skips %p: kernel block %p+%llx type %llx attr %llx perm %llx", (void *)p,
                    (void *)(uintptr_t)q[0], (unsigned long long)q[1], (unsigned long long)(q[2] & 0xffffffff),
                    (unsigned long long)(q[2] >> 32), (unsigned long long)q[3]);
        return 0;
    }
#if defined(__aarch64__)
    register uint64_t q0 __asm__("x9") = q[0], q1 __asm__("x10") = q[1], q2 __asm__("x11") = q[2], q3 __asm__("x12") = q[3];
    for (size_t o = 0; o < HZ_PAGE_SIZE; o += 512) {
        uint64_t v;
        __asm__ __volatile__("ldr %0, [%1]" : "=r"(v) : "r"(p + o), "r"(q0), "r"(q1), "r"(q2), "r"(q3) : "memory");
        if (v) return 0;
    }
#else
    for (size_t o = 0; o < HZ_PAGE_SIZE; o += 512)
        if (*(const uint64_t *)(p + o)) return 0;
#endif
    return 1;
}

/* most pages lent at once (lender_max_mb in the app) */
static size_t lend_limit_pages = (size_t)-1;

void hz_lend_set_limit(size_t bytes)
{
    hzb_mutex_lock(&lock);
    lend_limit_pages = bytes ? bytes / HZ_PAGE_SIZE : (size_t)-1;
    hzb_mutex_unlock(&lock);
    if (bytes) hz_logf("hzposix: lazy: memory lender limit %zu MB", bytes >> 20);
}

/* returns pages taken, stops at the limit */
static size_t lend_range(struct region *r, size_t s, size_t e)
{
    static int told;
    size_t n = 0;
    for (size_t k = s; k < e;) {
        if (r->state[k] & LENT) { k++; continue; }
        if (lent_pages >= lend_limit_pages) {
            if (!told++)
                hz_logf("hzposix: lazy: memory lender at its limit (%zu MB lent): no more loans",
                        (lent_pages * HZ_PAGE_SIZE) >> 20);
            break;
        }
        size_t m = k;
        while (m < e && !(r->state[m] & LENT) && lent_pages + (m - k) < lend_limit_pages) m++;
        if (!hzb_decommit(r->base + k * HZ_PAGE_SIZE, (m - k) * HZ_PAGE_SIZE)) {
            for (size_t q = k; q < m; q++) r->state[q] |= LENT;
            n += m - k;
            lent_pages += m - k;
        }
        k = m;
    }
    return n;
}

static volatile unsigned int lend_count;

/* needs lock. Nothing to lend: stop looking until memory comes back, the scans stall the game */
static int lend_dry;
static unsigned long lend_dry_skips;
static size_t lend_dry_freed;

/* HZ_LEND_RESUME_MB: how much must be freed to lend again */
static size_t lend_resume_bytes(void)
{
    const char *e = getenv("HZ_LEND_RESUME_MB");
    return (size_t)(e && *e ? strtoull(e, NULL, 10) : 64) << 20;
}
unsigned int hz_lend_count(void) { return lend_count; }

static size_t lend_min_pages(void)
{
    const char *e = getenv("HZ_LEND_MIN_MB");
    return (size_t)(e && *e ? strtoull(e, NULL, 10) : 64) * ((size_t)1 << 20) / HZ_PAGE_SIZE;
}

/* Off only stops new loans. HZ_LEND_MIN_MB=0 still wins */
static volatile int lend_off;

void hz_lend_set_enabled(int on)
{
    __atomic_store_n(&lend_off, !on, __ATOMIC_SEQ_CST);
    hz_logf("hzposix: lazy: memory lender %s by switch%s", on ? "on" : "off",
            on && !lend_min_pages() ? " (but HZ_LEND_MIN_MB=0 keeps it off)" : "");
}

int hz_lend_enabled(void)
{
    return !__atomic_load_n(&lend_off, __ATOMIC_SEQ_CST) && lend_min_pages() != 0;
}

/* needs lock. May free less than asked. aged: only old pages */
static size_t lend_full(struct region *r, const uint8_t *to, size_t need, int aged)
{
    size_t min_pages = lend_min_pages();
    uint32_t now = now_s(), age = lend_min_age();
    size_t want = pages_of(need), got = 0;
    readable_forget();
    if (want < LEND_CHUNK_PAGES) want = LEND_CHUNK_PAGES;
    size_t end = dev_lo ? (dev_lo - (uintptr_t)r->base) / HZ_PAGE_SIZE : r->npages;
    static unsigned calls;
    int tell = calls++ < 3; /* only the first loans log every block they look at */
    size_t blocks = 0, longest = 0;
#define LENDABLE(k) ((r->state[k] & ~LENT) == (USED | RW))
    for (size_t i = 0; i < end && got < want;) {
        if (!LENDABLE(i)) { i++; continue; }
        size_t j = i;
        while (j < end && LENDABLE(j)) j++;
        if (j - i > longest) longest = j - i;
        if (j - i >= min_pages) {
            blocks++;
            if (tell) {
                size_t zero = 0, lent = 0;
                for (size_t k = i; k < j; k++) { zero += page_null(r, k); lent += !!(r->state[k] & LENT); }
                hz_logf("hzposix: lazy: lend: block %p-%p of %zu MB, %zu MB of null pages (%zu MB lent already)",
                        (void *)(r->base + i * HZ_PAGE_SIZE), (void *)(r->base + j * HZ_PAGE_SIZE),
                        ((j - i) * HZ_PAGE_SIZE) >> 20, (zero * HZ_PAGE_SIZE) >> 20, (lent * HZ_PAGE_SIZE) >> 20);
            }
            for (size_t k = j; k > i && got < want;) { /* lent pages count as null */
                size_t hi = k;
                while (k > i && page_free(r, k - 1, aged, now, age)) k--;
                size_t lo = k, len = hi - lo, gap = lend_gap(len);
                if (len < (LEND_RUN_PAGES < (j - i) / 2 ? LEND_RUN_PAGES : (j - i) / 2)) { /* small blocks: host tests */
                    while (k > i && !page_free(r, k - 1, aged, now, age)) k--;
                    continue;
                }
                size_t wlo = lo + gap, whi = hi - gap, s, t;
                int pos = hz_lend_position();
                while (got < want && lend_pick(r, wlo, whi, want - got, pos, &s, &t)) {
                    size_t took = lend_range(r, s, t);
                    if (!took) break;
                    got += took;
                    hz_logf("hzposix: lazy: WARNING lent %zu MB at %p-%p (never written: %s of a null run %p-%p of %zu MB "
                            "in block %p of %zu MB) to the commit at %p (%zu KB); the owner touching it ends the process",
                            (took * HZ_PAGE_SIZE) >> 20, (void *)(r->base + s * HZ_PAGE_SIZE), (void *)(r->base + t * HZ_PAGE_SIZE),
                            hz_lend_position_name(pos),
                            (void *)(r->base + lo * HZ_PAGE_SIZE), (void *)(r->base + hi * HZ_PAGE_SIZE), (len * HZ_PAGE_SIZE) >> 20,
                            (void *)(r->base + i * HZ_PAGE_SIZE), ((j - i) * HZ_PAGE_SIZE) >> 20, (const void *)to, need >> 10);
                }
                while (k > i && !page_free(r, k - 1, aged, now, age)) k--;
            }
        }
        i = j;
    }
#undef LENDABLE
    if (calls <= 10 || !aged)
        hz_logf("hzposix: lazy: full lend scan%s for %zu KB at %p: %zu blocks of %zu MB or more (longest committed run %zu MB), %zu MB freed",
                aged ? "" : " (young pages too)", need >> 10, (const void *)to, blocks, (min_pages * HZ_PAGE_SIZE) >> 20,
                (longest * HZ_PAGE_SIZE) >> 20, (got * HZ_PAGE_SIZE) >> 20);
    return got * HZ_PAGE_SIZE;
}

/* looks for free runs ahead of time, a commit can't wait for that */
#define NCAND 32
#define SCAN_BATCH 4096                                         /* pages per lock hold (16 MB) */
#define CAND_CHUNK_PAGES lend_chunk_pages(16)                   /* least lent from candidates per commit */
struct cand { size_t lo, hi; };
static struct cand cand[NCAND]; /* needs lock, largest first */
static int ncand;
static volatile int scan_started, scan_stop, scan_busy;

static void cand_add(struct cand *c, int *n, size_t lo, size_t hi)
{
    if (hi <= lo) return;
    int i = *n < NCAND ? (*n)++ : NCAND - 1;
    if (i == NCAND - 1 && *n == NCAND && c[i].hi - c[i].lo >= hi - lo) return;
    for (; i > 0 && c[i - 1].hi - c[i - 1].lo < hi - lo; i--) c[i] = c[i - 1];
    c[i] = (struct cand){ lo, hi };
}

/* same limits as the full scan */
static void cand_run(struct cand *c, int *n, size_t lo, size_t hi, size_t blen, size_t min_pages)
{
    size_t len = hi - lo, gap = lend_gap(len);
    if (blen < min_pages || len < (LEND_RUN_PAGES < blen / 2 ? LEND_RUN_PAGES : blen / 2)) return;
    cand_add(c, n, lo + gap, hi - gap);
}

void hz_lend_scan(void)
{
    struct cand found[NCAND];
    int nf = 0;
    size_t run_lo = (size_t)-1, blk_lo = (size_t)-1, k = 0, min_pages = lend_min_pages();
    uint32_t age = lend_min_age();
    for (;;) {
        __atomic_store_n(&scan_busy, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&scan_stop, __ATOMIC_SEQ_CST)) { __atomic_store_n(&scan_busy, 0, __ATOMIC_SEQ_CST); return; }
        hzb_mutex_lock(&lock);
        struct region *r = lazy_region();
        size_t end = r && dev_lo ? (dev_lo - (uintptr_t)r->base) / HZ_PAGE_SIZE : 0;
        if (!r || k >= end) {
            if (r && run_lo != (size_t)-1) cand_run(found, &nf, run_lo, end, end - blk_lo, min_pages);
            if (r) { memcpy(cand, found, nf * sizeof(*found)); ncand = nf; }
            hzb_mutex_unlock(&lock);
            __atomic_store_n(&scan_busy, 0, __ATOMIC_SEQ_CST);
            return;
        }
        uint32_t now = now_s();
        readable_forget(); /* mappings may have changed while unlocked */
        for (size_t stop = k + SCAN_BATCH < end ? k + SCAN_BATCH : end; k < stop; k++) {
            int lendable = (r->state[k] & ~LENT) == (USED | RW);
            int null = lendable && ((r->state[k] & LENT) ||
                                    (page_old(r, k, now, age) && page_zero_sampled(r->base + k * HZ_PAGE_SIZE)));
            if (!lendable && blk_lo != (size_t)-1) { /* the block ends, so does its run */
                if (run_lo != (size_t)-1) cand_run(found, &nf, run_lo, k, k - blk_lo, min_pages);
                run_lo = blk_lo = (size_t)-1;
                continue;
            }
            if (lendable && blk_lo == (size_t)-1) blk_lo = k;
            if (null && run_lo == (size_t)-1) run_lo = k;
            else if (!null && run_lo != (size_t)-1) {
                /* the block's end isn't known yet, so use its size so far */
                cand_run(found, &nf, run_lo, k, k - blk_lo, min_pages);
                run_lo = (size_t)-1;
            }
        }
        hzb_mutex_unlock(&lock);
        __atomic_store_n(&scan_busy, 0, __ATOMIC_SEQ_CST);
    }
}

/* Lent memory paid back in the background can't be cleared, the owner may already be writing to it. So check that
 * new memory from the kernel is zero. */
#define FRESH_ENOUGH 8
static unsigned fresh_seen, fresh_dirty; /* needs lock */

static void fresh_check(const uint8_t *p)
{
    const uint64_t *q = (const uint64_t *)p;
    for (size_t i = 0; i < HZ_PAGE_SIZE / sizeof(*q); i++)
        if (q[i]) {
            if (!fresh_dirty++) hz_logf("hzposix: lazy: new memory at %p is not zero: loans are not paid back early", (const void *)p);
            return;
        }
    fresh_seen++;
}
static int fresh_is_zero(void) { return fresh_seen >= FRESH_ENOUGH && !fresh_dirty; }

/* HZ_LEND_REPAY_MB: what stays free. 0: never pay back early */
static size_t repay_reserve(void)
{
    const char *e = getenv("HZ_LEND_REPAY_MB");
    return (e && *e ? strtoul(e, NULL, 10) : 128) << 20;
}

/* A write to lent memory ends the game, so give it back as soon as there is room. */
size_t hz_lend_repay(void)
{
    static int paying;
    size_t reserve = repay_reserve(), done = 0, left = 0;
    if (!reserve) return 0;
    for (size_t k = 0;;) {
        __atomic_store_n(&scan_busy, 1, __ATOMIC_SEQ_CST);
        if (__atomic_load_n(&scan_stop, __ATOMIC_SEQ_CST)) { __atomic_store_n(&scan_busy, 0, __ATOMIC_SEQ_CST); break; }
        hzb_mutex_lock(&lock);
        struct region *r = lazy_region();
        size_t avail = r && lent_pages ? hzb_lazy_free() : 0;
        int go = r && lent_pages && k < r->npages && fresh_is_zero() && avail >= (paying ? reserve : reserve + reserve / 2);
        paying = go;
        if (go) {
            size_t stop = k + ((size_t)1 << 18) < r->npages ? k + ((size_t)1 << 18) : r->npages;
            while (k < stop && !(r->state[k] & LENT)) k++;
            if (k < stop) {
                size_t j = run_end(r, k, k + GRAN_PAGES < r->npages ? k + GRAN_PAGES : r->npages, PROT | LENT);
                size_t n = (j - k) * HZ_PAGE_SIZE;
                uint8_t *p = r->base + k * HZ_PAGE_SIZE;
                int prot = r->state[k] & PROT;
                if (hzb_commit(p, n)) go = 0;
                else {
                    if (prot != RW) hzb_protect(p, n, prot);
                    for (size_t i = k; i < j; i++) r->state[i] = (uint8_t)(r->state[i] & ~LENT);
                    lent_pages -= j - k;
                    done += n;
                    k = j;
                }
            }
        }
        left = lent_pages * HZ_PAGE_SIZE;
        hzb_mutex_unlock(&lock);
        __atomic_store_n(&scan_busy, 0, __ATOMIC_SEQ_CST);
        if (!go) break;
    }
    if (done) hz_logf("hzposix: lazy: %zu MB free again: gave %zu KB of lent memory back to the game, %zu KB still lent",
                      hzb_lazy_free() >> 20, done >> 10, left >> 10);
    return done;
}

static void scanner(void *arg)
{
    (void)arg;
    hz_logf("hzposix: lazy: lending scanner running on core %d", hzb_cpu_now());
    for (unsigned pass = 0; !__atomic_load_n(&scan_stop, __ATOMIC_SEQ_CST); pass++) {
        uint64_t t0 = hzb_now_ns();
        /* dry or switched off: nothing to look for */
        if (!__atomic_load_n(&lend_dry, __ATOMIC_RELAXED) && !__atomic_load_n(&lend_off, __ATOMIC_RELAXED)) hz_lend_scan();
        if (pass == 0)
            hz_logf("hzposix: lazy: lending scanner: first pass %llu ms, on core %d",
                    (unsigned long long)((hzb_now_ns() - t0) / 1000000), hzb_cpu_now());
        if (pass % 6 == 0) {
            size_t ready = 0;
            hzb_mutex_lock(&lock);
            for (int i = 0; i < ncand; i++) ready += cand[i].hi - cand[i].lo;
            int n = ncand;
            size_t lent = lent_pages;
            hzb_mutex_unlock(&lock);
            hz_logf("hzposix: lazy: %zu MB lent now; scanner: %d candidates, %zu MB ready to lend",
                    (lent * HZ_PAGE_SIZE) >> 20, n, (ready * HZ_PAGE_SIZE) >> 20);
        }
        const char *e = getenv("HZ_LEND_SCAN_S");
        unsigned s = e && *e ? (unsigned)strtoul(e, NULL, 10) : 10;
        for (unsigned ms = 0; ms < s * 1000 && !__atomic_load_n(&scan_stop, __ATOMIC_SEQ_CST); ms += 100) {
            if (ms % 500 == 0) hz_lend_repay();
            hzb_sleep_ns(100000000);
        }
    }
}

/* needs lock. One used page drops the whole window */
static size_t lend_cands(struct region *r, const uint8_t *to, size_t need)
{
    size_t want = pages_of(need), got = 0;
    uint32_t now = now_s(), age = lend_min_age();
    readable_forget();
    if (want < CAND_CHUNK_PAGES) want = CAND_CHUNK_PAGES;
    int pos = hz_lend_position();
    while (got < want && ncand) {
        struct cand c = cand[0];
        size_t s, t;
        if (!lend_pick(r, c.lo, c.hi, want - got, pos, &s, &t)) {
            memmove(cand, cand + 1, (--ncand) * sizeof(*cand));
            continue;
        }
        int bad = 0;
        for (size_t k = s; k < t && !bad; k++)
            bad = (r->state[k] & ~LENT) != (USED | RW) ||
                  (!(r->state[k] & LENT) && !(page_old(r, k, now, age) && page_zero(r->base + k * HZ_PAGE_SIZE)));
        memmove(cand, cand + 1, (--ncand) * sizeof(*cand));
        if (bad) continue;
        size_t took = lend_range(r, s, t);
        got += took;
        if (took)
            hz_logf("hzposix: lazy: WARNING lent %zu MB at %p-%p (old null pages, %s of scanner window %p-%p) to the commit at %p "
                    "(%zu KB); %zu MB lent now", (took * HZ_PAGE_SIZE) >> 20, (void *)(r->base + s * HZ_PAGE_SIZE),
                    (void *)(r->base + t * HZ_PAGE_SIZE), hz_lend_position_name(pos), (void *)(r->base + c.lo * HZ_PAGE_SIZE),
                    (void *)(r->base + c.hi * HZ_PAGE_SIZE), (const void *)to, need >> 10, (lent_pages * HZ_PAGE_SIZE) >> 20);
        if (!took) break; /* decommit failed, leave the window out */
        int m = ncand; /* put the whole window back, lend_pick finds its lent span */
        cand_add(cand, &m, c.lo, c.hi);
        ncand = m;
    }
    return got * HZ_PAGE_SIZE;
}

/* needs lock. Candidates first, then old pages, then new ones */
static size_t lend(struct region *r, const uint8_t *to, size_t need)
{
    if (!r->lazy || __atomic_load_n(&lend_off, __ATOMIC_SEQ_CST) || !lend_min_pages()) return 0;
    if (!scan_started) {
        const char *e = getenv("HZ_LEND_SCAN_S");
        scan_started = 1;
        if (e && *e && !strtoul(e, NULL, 10)) hz_logf("hzposix: lazy: lending scanner off (HZ_LEND_SCAN_S=0)");
        else if (hzb_thread_start(scanner, NULL)) hz_logf("hzposix: lazy: no lending scanner thread");
        else hz_logf("hzposix: lazy: lending scanner thread started (position %s)", hz_lend_position_name(hz_lend_position()));
    }
    if (lend_dry) {
        lend_dry_skips++;
        return 0;
    }
    size_t got = lend_cands(r, to, need);
    if (got < need) got += lend_full(r, to, need - got, 1);
    if (got < need) got += lend_full(r, to, need - got, 0);
    if (got < need && !lend_tight && hzb_lazy_free() < need) {
        lend_tight = 1;
        ncand = 0; /* found with the wide margins */
        hz_logf("hzposix: lazy: WARNING memory is about to run out: lending closer to used pages from now on (%zu MB lent)",
                (lent_pages * HZ_PAGE_SIZE) >> 20);
        got += lend_full(r, to, need - got, 1);
        if (got < need) got += lend_full(r, to, need - got, 0);
    }
    if (got) lend_count++;
    else {
        lend_dry = 1;
        hz_logf("hzposix: lazy: nothing to lend for %zu KB at %p: no lending (and no scanner) until memory is freed",
                need >> 10, (const void *)to);
    }
    return got;
}

/* needs lock. Lent pages were all zero, so zeroed memory is right. 0, or -1 when there is no memory. */
static int take_back(struct region *r, size_t first, size_t last, size_t *taken)
{
    if (born)
        for (size_t g = first / GRAN_PAGES, now = now_s(); g <= (last - 1) / GRAN_PAGES; g++) born[g] = (uint32_t)now;
    for (int pass = 0; pass < 3; pass++) { /* a last-resort lend may take young pages of this range */
        size_t again = 0;
        for (size_t i = first; i < last;) {
            size_t j = run_end(r, i, last, PROT | LENT);
            if (!(r->state[i] & LENT)) { i = j; continue; }
            uint8_t *p = r->base + i * HZ_PAGE_SIZE;
            size_t n = (j - i) * HZ_PAGE_SIZE;
            int prot = r->state[i] & PROT;
            if (hzb_commit(p, n) && !(errno == ENOMEM && lend(r, p, n) && !hzb_commit(p, n))) {
                hz_logf("hzposix: lazy: could not take back %zu KB of lent memory at %p (pool full)", n >> 10, (void *)p);
                errno = ENOMEM;
                return -1;
            }
            if (!fresh_is_zero()) memset(p, 0, n);
            if (prot != RW && hzb_protect(p, n, prot))
                hz_logf("hzposix: lazy: taken back %zu KB at %p, but protection %d failed", n >> 10, (void *)p, prot);
            for (size_t k = i; k < j; k++) r->state[k] = (uint8_t)(r->state[k] & ~LENT);
            lent_pages -= j - i;
            *taken += j - i;
            again = 1;
            i = j;
        }
        if (!again) break;
    }
    return 0;
}

/* Wine calls this before a syscall touches a game buffer. 0, or -1 when there is no memory. */
int hz_lend_reclaim(const void *addr, size_t len)
{
    static unsigned int told;
    if (!len) return 0;
    hzb_mutex_lock(&lock);
    struct region *r = lazy_region();
    if (!r || !lent_pages) {
        hzb_mutex_unlock(&lock);
        return 0;
    }
    uintptr_t lo = (uintptr_t)r->base, hi = lo + r->npages * HZ_PAGE_SIZE;
    uintptr_t a = (uintptr_t)addr, e = a + len < a ? hi : a + len;
    if (e <= lo || a >= hi) {
        hzb_mutex_unlock(&lock);
        return 0;
    }
    if (a < lo) a = lo;
    if (e > hi) e = hi;
    size_t first = (a - lo) / HZ_PAGE_SIZE, last = (e - lo + HZ_PAGE_SIZE - 1) / HZ_PAGE_SIZE;
    size_t taken = 0;
    int ret = take_back(r, first, last, &taken);
    hzb_mutex_unlock(&lock);
    if (taken && told++ < 16)
        hz_logf("hzposix: lazy: took back %zu KB of lent memory at %p-%p for a system call",
                (taken * HZ_PAGE_SIZE) >> 10, (void *)a, (void *)e);
    return ret;
}

size_t hz_lent_bytes(void)
{
    hzb_mutex_lock(&lock);
    size_t n = lent_pages * HZ_PAGE_SIZE;
    hzb_mutex_unlock(&lock);
    return n;
}

/* On -1 the state is still right. */
static int apply(struct region *r, size_t first, size_t count, int prot)
{
    uint8_t *state = r->state;
    for (size_t i = first, end = first + count; i < end;) {
        size_t j = run_end(r, i, end, STALE | PROT | LENT);
        uint8_t *p = r->base + i * HZ_PAGE_SIZE;
        size_t n = (j - i) * HZ_PAGE_SIZE;
        int cur = state[i] & PROT, stale = state[i] & STALE;
        if (state[i] & LENT) { /* no memory behind it, only record the protection. commit() takes it back */
            for (size_t k = i; k < j; k++) state[k] = (uint8_t)(USED | LENT | prot);
            i = j;
            continue;
        }
        if (stale && prot != HZ_PROT_NONE) {
            if (cur != RW && hzb_commit(p, n) && !(errno == ENOMEM && lend(r, p, n) && !hzb_commit(p, n)))
                return -1; /* stale pages are RW only after a failed fixed unmap */
            if (cur != RW && r->lazy) fresh_check(p);
            memset(p, 0, n);
            if (r->lazy && born)
                for (size_t g = i / GRAN_PAGES, now = now_s(); g <= (j - 1) / GRAN_PAGES; g++) born[g] = (uint32_t)now;
            stale = 0;
            cur = RW;
            for (size_t k = i; k < j; k++) state[k] = (uint8_t)((state[k] & USED) | RW);
        }
        if (cur != prot && hzb_protect(p, n, prot)) return -1;
        for (size_t k = i; k < j; k++) state[k] = (uint8_t)((state[k] & USED) | stale | prot);
        i = j;
    }
    return 0;
}

/* A commit or a new protection means the owner is about to use the pages, so lent ones get their memory back. */
static int commit(struct region *r, size_t first, size_t count, int prot)
{
    static unsigned told;
    size_t taken = 0;
    if (apply(r, first, count, prot)) return -1;
    if (prot == HZ_PROT_NONE || !r->lazy || !lent_pages || !count) return 0;
    if (take_back(r, first, first + count, &taken)) return -1;
    if (taken && told++ < 16)
        hz_logf("hzposix: lazy: took back %zu KB of lent memory, the game asked for %p-%p again", (taken * HZ_PAGE_SIZE) >> 10,
                (void *)(r->base + first * HZ_PAGE_SIZE), (void *)(r->base + (first + count) * HZ_PAGE_SIZE));
    return 0;
}

static void release(struct region *r, size_t first, size_t count)
{
    uint8_t *state = r->state;
    for (size_t i = first, end = first + count; i < end;) {
        size_t j = run_end(r, i, end, USED | STALE | PROT | LENT);
        if (IS_X(state[i])) { /* the process can't change RX pages, just mark it free */
            for (size_t k = i; k < j; k++) state[k] = RX;
            i = j;
            continue;
        }
        if (state[i] & LENT) /* its memory is already elsewhere */
            lent_pages -= j - i, hz_logf("hzposix: lazy: lent memory at %p (%zu KB) given back by its owner", (void *)(r->base + i * HZ_PAGE_SIZE),
                    ((j - i) * HZ_PAGE_SIZE) >> 10);
        else if ((state[i] & USED) && !(state[i] & STALE) &&
                 !hzb_decommit(r->base + i * HZ_PAGE_SIZE, (j - i) * HZ_PAGE_SIZE) && r->lazy && lend_dry &&
                 (lend_dry_freed += (j - i) * HZ_PAGE_SIZE) >= lend_resume_bytes()) {
            hz_logf("hzposix: lazy: %zu KB freed since lending went dry (last %zu KB at %p): lending resumes (%lu commits failed without a scan)",
                    lend_dry_freed >> 10, ((j - i) * HZ_PAGE_SIZE) >> 10, (void *)(r->base + i * HZ_PAGE_SIZE), lend_dry_skips);
            lend_dry = 0;
            lend_tight = 0;
            lend_dry_skips = 0;
            lend_dry_freed = 0;
        }
        if (state[i] & USED)
            for (size_t k = i; k < j; k++) state[k] = STALE | HZ_PROT_NONE;
        i = j;
    }
}

/* returns the index, or -1 + errno */
static int fixed_new(uintptr_t a, size_t len)
{
    size_t n = pages_of(len);
    if (nregs >= sizeof(regs) / sizeof(regs[0])) { errno = ENOMEM; return -1; }
    if (overlaps(a, n * HZ_PAGE_SIZE)) { errno = EEXIST; return -1; }
    uint8_t *st = malloc(n);
    if (!st) { errno = ENOMEM; return -1; }
    void *cookie = NULL;
    if (hzb_fixed_map(a, n * HZ_PAGE_SIZE, &cookie)) {
        int e = errno;
        hz_logf("hzposix: fixed map 0x%llx + %llu KB failed: errno %d", (unsigned long long)a,
                (unsigned long long)(n * HZ_PAGE_SIZE >> 10), e);
        free(st);
        errno = e;
        return -1;
    }
    memset(st, STALE | HZ_PROT_NONE, n);
    regs[nregs] = (struct region){ (uint8_t *)a, n, st, cookie, 1, 0 };
    return (int)nregs++;
}

/* RO only unmaps an image that is all RW. On -1 the region stays */
static int drop_if_unused(int idx)
{
    if (idx <= 0 || regs[idx].lazy) return 0;
    struct region *r = &regs[idx];
    if (!range_free(r, 0, r->npages)) return 0;
    for (size_t i = 0; i < r->npages;) {
        size_t j = run_end(r, i, r->npages, PROT);
        if ((r->state[i] & PROT) != RW && !IS_X(r->state[i])) {
            if (hzb_commit(r->base + i * HZ_PAGE_SIZE, (j - i) * HZ_PAGE_SIZE)) return -1;
            for (size_t k = i; k < j; k++) r->state[k] = STALE | RW;
        }
        i = j;
    }
    if (hzb_fixed_unmap((uintptr_t)r->base, r->npages * HZ_PAGE_SIZE, r->cookie)) {
        hz_logf("hzposix: fixed unmap %p failed; the region stays", (void *)r->base);
        return -1;
    }
    free(r->state);
    regs[idx] = regs[--nregs];
    return 0;
}

int hz_mmap_init_at(uintptr_t base, size_t size)
{
    hzb_mutex_lock(&lock);
    int err = nregs ? EBUSY : arena_init(base, size, 0) ? ENOMEM : 0;
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

int hz_mmap_init_fixed(uintptr_t base, size_t size)
{
    if (!base || !size) { errno = EINVAL; return -1; }
    hzb_mutex_lock(&lock);
    int err = nregs ? EBUSY : 0;
    if (!err && arena_init(base, size, 1)) err = errno ? errno : ENOMEM;
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

int hz_mmap_init(size_t size) { return hz_mmap_init_at((uintptr_t)HZ_ARENA_LOW_BASE, size); }

void hz_mmap_arena(void **b, size_t *size)
{
    hzb_mutex_lock(&lock);
    arena_init((uintptr_t)HZ_ARENA_LOW_BASE, 0, 0);
    *b = nregs ? regs[0].base : NULL;
    *size = nregs ? regs[0].npages * HZ_PAGE_SIZE : 0;
    hzb_mutex_unlock(&lock);
}

void hz_mmap_arena_usage(size_t *used, size_t *accessible)
{
    size_t u = 0, a = 0;
    hzb_mutex_lock(&lock);
    if (nregs)
        for (size_t i = 0; i < regs[0].npages; i++)
            if (regs[0].state[i] & USED) {
                u++;
                if (regs[0].state[i] & PROT) a++;
            }
    hzb_mutex_unlock(&lock);
    *used = u * HZ_PAGE_SIZE;
    *accessible = a * HZ_PAGE_SIZE;
}

static struct region *lazy_region(void) /* needs lock */
{
    for (size_t i = 1; i < nregs; i++)
        if (regs[i].lazy) return &regs[i];
    return NULL;
}

int hz_mmap_lazy(void **b, size_t *size)
{
    hzb_mutex_lock(&lock);
    arena_init((uintptr_t)HZ_ARENA_LOW_BASE, 0, 0);
    struct region *r = lazy_region();
    *b = r ? r->base : NULL;
    *size = r ? (r->npages - dev_pages(r)) * HZ_PAGE_SIZE : 0; /* the tail is hz_lazy_alloc's */
    hzb_mutex_unlock(&lock);
    return r ? 0 : -1;
}

int hz_lazy_owns(const void *p)
{
    return dev_lo && (uintptr_t)p >= dev_lo && (uintptr_t)p < dev_hi;
}

void *hz_lazy_alloc(size_t size, size_t align)
{
    void *ret = NULL;
    if (!size || size > SIZE_MAX - HZ_PAGE_SIZE || (align & (align - 1))) return NULL;
    size_t step = align > HZ_PAGE_SIZE ? align / HZ_PAGE_SIZE : 1, count = pages_of(size);
    hzb_mutex_lock(&lock);
    struct region *r = dev_lo ? lazy_region() : NULL;
    size_t slot = 0;
    while (slot < DEV_MAX && dev[slot].base) slot++;
    if (!r || slot == DEV_MAX) {
        if (r) hz_logf("hzposix: hz_lazy_alloc: block table full (%d)", DEV_MAX);
        goto out;
    }
    /* align addresses, not indices */
    size_t base_pg = (uintptr_t)r->base / HZ_PAGE_SIZE;
#define ALIGN_IDX(x) ((((base_pg + (x)) + step - 1) / step * step) - base_pg)
    for (size_t i = ALIGN_IDX((dev_lo - (uintptr_t)r->base) / HZ_PAGE_SIZE); i + count <= r->npages;) {
        size_t k = i;
        while (k < i + count && !(r->state[k] & USED)) k++;
        if (k < i + count) { /* skip past the used page, so it's one pass */
            i = ALIGN_IDX(k + 1);
            continue;
        }
        for (k = i; k < i + count; k++) r->state[k] |= USED;
        if (commit(r, i, count, RW)) { /* out of pool: give back what was committed */
            release(r, i, count);
            break;
        }
        ret = r->base + i * HZ_PAGE_SIZE;
        dev[slot].base = ret;
        dev[slot].len = count * HZ_PAGE_SIZE;
        break;
    }
#undef ALIGN_IDX
out:
    hzb_mutex_unlock(&lock);
    return ret;
}

size_t hz_lazy_block_size(const void *p)
{
    size_t len = 0;
    hzb_mutex_lock(&lock);
    for (size_t i = 0; i < DEV_MAX; i++)
        if (dev[i].base == p) { len = dev[i].len; break; }
    hzb_mutex_unlock(&lock);
    return len;
}

void hz_lazy_release(void *p)
{
    hzb_mutex_lock(&lock);
    struct region *r = lazy_region();
    for (size_t i = 0; r && i < DEV_MAX; i++)
        if (dev[i].base == p) {
            release(r, (size_t)(dev[i].base - r->base) / HZ_PAGE_SIZE, dev[i].len / HZ_PAGE_SIZE);
            dev[i].base = NULL;
            break;
        }
    hzb_mutex_unlock(&lock);
}

void hz_lazy_dev_query(void)
{
    hzb_mutex_lock(&lock);
    for (size_t i = 0; i < DEV_MAX; i++)
        if (dev[i].base) hzb_query_log(dev[i].base, dev[i].len);
    hzb_mutex_unlock(&lock);
}

size_t hz_lazy_dev_used(void)
{
    size_t used = 0;
    hzb_mutex_lock(&lock);
    for (size_t i = 0; i < DEV_MAX; i++)
        if (dev[i].base) used += dev[i].len;
    hzb_mutex_unlock(&lock);
    return used;
}

size_t hz_mmap_lazy_free(void) { return hzb_lazy_free(); }
void hz_mmap_lazy_stats(size_t *m, size_t *t, size_t *u, size_t *h) { hzb_lazy_stats(m, t, u, h); }

int hz_mmap_arena_fixed(void)
{
    hzb_mutex_lock(&lock);
    int f = nregs && regs[0].fixed;
    hzb_mutex_unlock(&lock);
    return f;
}

void *hz_mmap(void *addr, size_t len, int prot, int flags, int fd, int64_t off)
{
    int fixed = flags & (HZ_MAP_FIXED | HZ_MAP_FIXED_NOREPLACE);
    int anon = flags & HZ_MAP_ANONYMOUS;
    uintptr_t a = (uintptr_t)addr;
    if (len == 0 || len > SIZE_MAX - HZ_PAGE_SIZE || ((flags & HZ_MAP_SHARED) != 0) == ((flags & HZ_MAP_PRIVATE) != 0) ||
        (!anon && off % HZ_PAGE_SIZE) || (prot & ~(HZ_PROT_READ | HZ_PROT_WRITE | HZ_PROT_EXEC))) {
        errno = EINVAL;
        return HZ_MAP_FAILED;
    }
    /* x86 code is plain data for FEX, native code goes through kaiHEN's JIT */
    if (prot & HZ_PROT_EXEC) { errno = EACCES; return HZ_MAP_FAILED; }
    /* one process, so shared anonymous memory is the same as private */
    if (!anon) {
        void *mbase;
        int64_t msize;
        if (hz_memfd_backing(fd, &mbase, &msize)) {
            if (!(flags & HZ_MAP_SHARED) || fixed || off < 0 || !mbase || off > msize || (int64_t)len > msize - off) {
                errno = EINVAL;
                return HZ_MAP_FAILED;
            }
            return (uint8_t *)mbase + off; /* same memory for every MAP_SHARED of this memfd, stays RW */
        }
        /* needs write-back. ENODEV makes Wine read the file in instead */
        if (flags & HZ_MAP_SHARED) { errno = ENODEV; return HZ_MAP_FAILED; }
    }

    hzb_mutex_lock(&lock);
    void *ret = HZ_MAP_FAILED;
    size_t first = 0, count = 0;
    int idx;
    if (arena_init((uintptr_t)HZ_ARENA_LOW_BASE, 0, 0)) { errno = ENOMEM; goto out; }
    if (fixed) {
        if (a % HZ_PAGE_SIZE || a + pages_of(len) * HZ_PAGE_SIZE < a) { errno = EINVAL; goto out; }
        if ((idx = region_of(a, len)) < 0) {
            /* outside every region, so make a new one */
            int noreplace = flags & HZ_MAP_FIXED_NOREPLACE;
            if (overlaps(a, pages_of(len) * HZ_PAGE_SIZE)) { errno = noreplace ? EEXIST : ENOMEM; goto out; }
            if ((idx = fixed_new(a, len)) < 0) {
                if (!noreplace || errno != EEXIST) errno = ENOMEM;
                goto out;
            }
        }
        page_range(&regs[idx], addr, len, &first, &count);
        if (flags & HZ_MAP_FIXED_NOREPLACE && !range_free(&regs[idx], first, count)) { /* wins over MAP_FIXED, as on Linux */
            errno = EEXIST;
            goto out;
        }
        for (size_t i = first; i < first + count; i++)
            if (IS_X(regs[idx].state[i])) { errno = EACCES; goto out; } /* sealed code: see hz_seal_image */
        release(&regs[idx], first, count);
    } else {
        /* hints work inside any region, else first fit in the arena */
        uintptr_t h = a & ~(uintptr_t)(HZ_PAGE_SIZE - 1);
        idx = a ? region_of(h, len) : -1;
        if (idx < 0 || page_range(&regs[idx], (void *)h, len, &first, &count) || !range_free(&regs[idx], first, count)) {
            idx = 0;
            count = pages_of(len);
            if ((first = find_free(&regs[0], count)) == (size_t)-1) { errno = ENOMEM; goto out; }
        }
    }

    struct region *r = &regs[idx];
    uint8_t *p = r->base + first * HZ_PAGE_SIZE;
    for (size_t i = first; i < first + count; i++) r->state[i] |= USED;
    /* PROT_NONE pages stay stale, no kernel call until mprotect */
    int err = commit(r, first, count, anon ? prot : RW) ? ENOMEM : 0;
    /* file mappings are private copies */
    if (!err && !anon && hzb_file_read(fd, p, len, off) < 0) err = EBADF;
    if (!err && !anon && prot != RW && apply(r, first, count, prot)) err = ENOMEM;
    if (err) {
        release(r, first, count);
        drop_if_unused(idx);
        errno = err;
        goto out;
    }
    ret = p;
out:
    hzb_mutex_unlock(&lock);
    return ret;
}

int hz_munmap(void *addr, size_t len)
{
    size_t first = 0, count = 0;
    hzb_mutex_lock(&lock);
    if (in_shared((uintptr_t)addr)) { hzb_mutex_unlock(&lock); return 0; } /* memfd backing: freed at close, not here */
    int idx = len ? region_of((uintptr_t)addr, len) : -1;
    int bad = idx < 0 || page_range(&regs[idx], addr, len, &first, &count);
    if (!bad) {
        release(&regs[idx], first, count);
        drop_if_unused(idx); /* a failed unmap just leaves a free region */
    }
    hzb_mutex_unlock(&lock);
    if (bad) errno = EINVAL;
    return bad ? -1 : 0;
}

int hz_mprotect(void *addr, size_t len, int prot)
{
    size_t first = 0, count = 0;
    if (prot & HZ_PROT_EXEC) { errno = EACCES; return -1; } /* see hz_mmap */
    if (prot & ~(HZ_PROT_READ | HZ_PROT_WRITE) || (uintptr_t)addr % HZ_PAGE_SIZE) { errno = EINVAL; return -1; }
    hzb_mutex_lock(&lock);
    int idx = len ? region_of((uintptr_t)addr, len) : -1;
    int err = idx < 0 || page_range(&regs[idx], addr, len, &first, &count) ? ENOMEM : 0;
    for (size_t i = first; !err && i < first + count; i++)
        if (!(regs[idx].state[i] & USED)) err = ENOMEM;
        else if (IS_X(regs[idx].state[i]) && (prot & HZ_PROT_WRITE)) err = EACCES; /* sealed code */
    /* sealed code pages stay RX */
    for (size_t i = first, end = first + count; !err && i < end;) {
        size_t j = run_end(&regs[idx], i, end, RX);
        if (!IS_X(regs[idx].state[i]) && commit(&regs[idx], i, j - i, prot)) err = errno == ENOMEM ? ENOMEM : EACCES; /* lazy region: out of memory */
        i = j;
    }
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

void *hz_map_fixed(void *addr, size_t size, int prot)
{
    uintptr_t a = (uintptr_t)addr;
    if (prot & HZ_PROT_EXEC) { errno = EACCES; return HZ_MAP_FAILED; }
    if (prot & ~(HZ_PROT_READ | HZ_PROT_WRITE) || a % HZ_PAGE_SIZE || size == 0 || size > SIZE_MAX - HZ_PAGE_SIZE ||
        a + pages_of(size) * HZ_PAGE_SIZE < a) {
        errno = EINVAL;
        return HZ_MAP_FAILED;
    }
    hzb_mutex_lock(&lock);
    void *ret = HZ_MAP_FAILED;
    int idx;
    if (arena_init((uintptr_t)HZ_ARENA_LOW_BASE, 0, 0)) { errno = ENOMEM; goto out; }
    if ((idx = fixed_new(a, size)) < 0) goto out;
    struct region *r = &regs[idx];
    for (size_t i = 0; i < r->npages; i++) r->state[i] |= USED;
    if (apply(r, 0, r->npages, prot)) {
        release(r, 0, r->npages);
        drop_if_unused(idx);
        errno = ENOMEM;
        goto out;
    }
    ret = addr;
out:
    hzb_mutex_unlock(&lock);
    return ret;
}

int hz_unmap_fixed(void *addr, size_t size)
{
    hzb_mutex_lock(&lock);
    int idx = size ? region_of((uintptr_t)addr, size) : -1;
    int err = idx <= 0 || regs[idx].lazy || regs[idx].base != addr || regs[idx].npages != pages_of(size) ? EINVAL : 0;
    if (!err) {
        release(&regs[idx], 0, regs[idx].npages);
        if (drop_if_unused(idx)) err = EIO;
    }
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

int hz_seal_image(void *addr, size_t size, const struct hz_exec_range *exec, size_t n)
{
    hzb_mutex_lock(&lock);
    int idx = size ? region_of((uintptr_t)addr, size) : -1, err = 0;
    struct region *r = idx > 0 && !regs[idx].lazy ? &regs[idx] : NULL;
    uint8_t *old = NULL;
    if (!r || r->base != addr || r->npages != pages_of(size) || !n) err = EINVAL;
    size_t at = 0;
    for (size_t i = 0; !err && i < n; i++) /* page aligned, ascending, inside, not empty */
        if ((exec[i].offset | exec[i].size) % HZ_PAGE_SIZE || !exec[i].size || exec[i].offset < at ||
            exec[i].offset > r->npages * HZ_PAGE_SIZE || exec[i].size > r->npages * HZ_PAGE_SIZE - exec[i].offset)
            err = EINVAL;
        else
            at = exec[i].offset + exec[i].size;
    for (size_t i = 0; !err && i < r->npages; i++)
        if (!(r->state[i] & USED)) err = ENOMEM;
        else if (IS_X(r->state[i])) err = EINVAL; /* already sealed */
    if (!err && !(old = malloc(r->npages))) err = ENOMEM;
    if (!err) {
        /* RO wants one uniform RW block, protections are kept in old */
        for (size_t i = 0; i < r->npages; i++) old[i] = r->state[i] & PROT;
        if (apply(r, 0, r->npages, RW)) err = EIO;
    }
    if (!err && hzb_fixed_seal((uintptr_t)r->base, r->npages * HZ_PAGE_SIZE, r->cookie, exec, n)) err = EIO;
    if (!err) {
        for (size_t i = 0; i < n; i++)
            for (size_t k = exec[i].offset / HZ_PAGE_SIZE; k < (exec[i].offset + exec[i].size) / HZ_PAGE_SIZE; k++) r->state[k] = USED | RX;
        /* give the data pages their protection back */
        for (size_t i = 0; !err && i < r->npages;) {
            size_t j = i + 1;
            while (j < r->npages && old[j] == old[i] && IS_X(r->state[j]) == IS_X(r->state[i])) j++;
            if (!IS_X(r->state[i]) && apply(r, i, j - i, old[i])) err = EIO;
            i = j;
        }
    }
    free(old);
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

/* goes through the normal anonymous path, then gets pinned */
void *hz_shared_alloc(size_t len)
{
    void *p = hz_mmap(NULL, len, RW, HZ_MAP_PRIVATE | HZ_MAP_ANONYMOUS, -1, 0);
    if (p == HZ_MAP_FAILED) return NULL;
    int full;
    hzb_mutex_lock(&lock);
    full = nshared >= SHARED_MAX;
    if (!full) { shared[nshared].base = p; shared[nshared].len = pages_of(len) * HZ_PAGE_SIZE; nshared++; }
    hzb_mutex_unlock(&lock);
    if (full) { hz_munmap(p, len); errno = ENOMEM; return NULL; }
    return p;
}

void hz_shared_free(void *base)
{
    size_t len = 0;
    hzb_mutex_lock(&lock);
    for (size_t i = 0; i < nshared; i++)
        if (shared[i].base == base) { len = shared[i].len; shared[i] = shared[--nshared]; break; }
    hzb_mutex_unlock(&lock);
    if (len) hz_munmap(base, len); /* deregistered first, so munmap really frees it */
}

/* Gives the heap back to hbloader. No lock, a paused thread may hold it. */
int hz_mmap_shutdown(void)
{
    int failed = 0;
    /* nothing paused the scanner, so wait for it */
    __atomic_store_n(&scan_stop, 1, __ATOMIC_SEQ_CST);
    for (uint64_t until = hzb_now_ns() + 200000000; __atomic_load_n(&scan_busy, __ATOMIC_SEQ_CST) && hzb_now_ns() < until;)
        hzb_sleep_ns(1000000);
    while (nregs) {
        struct region *r = &regs[nregs - 1];
        size_t size = r->npages * HZ_PAGE_SIZE;
        if (r->lazy) {
            if (hzb_lazy_shutdown(r->base, size)) failed = 1;
        } else if (r->fixed) {
            /* RO needs RW to unmap, sealed code pages stay */
            for (size_t i = 0; i < r->npages;) {
                size_t j = run_end(r, i, r->npages, PROT);
                if ((r->state[i] & PROT) != RW && !IS_X(r->state[i]) && hzb_commit(r->base + i * HZ_PAGE_SIZE, (j - i) * HZ_PAGE_SIZE))
                    failed = 1;
                i = j;
            }
            if (hzb_fixed_unmap((uintptr_t)r->base, size, r->cookie)) failed = 1;
        } else if (hzb_commit(r->base, size)) {
            failed = 1; /* inaccessible pages would fault whoever reuses the heap */
        }
        nregs--;
    }
    nshared = 0;
    memset(dev, 0, sizeof(dev));
    dev_lo = dev_hi = 0;
    free(born);
    born = NULL;
    lent_pages = 0;
    ncand = 0;
    return failed ? -1 : 0;
}
