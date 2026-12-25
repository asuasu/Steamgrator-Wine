/* relocgen.c: C port of relocgen.py, a PC tool (default path, sidecar output). See relocgen.h.
 *
 * The comments name the Python function each part mirrors; the reasons behind every heuristic are in
 * relocgen.py and are not repeated here. Where the Python tool would raise (IndexError, struct.error), this
 * port longjmps out with an error instead, so it fails on the same inputs and agrees on all the others.
 *
 * Memory: the image (SizeOfImage bytes, like Python's img.mem), one bitmap over the whole image (relocations),
 * a handful of bitmaps over the code range only (covered, starts, roots...), and small vectors. The file itself
 * is never loaded whole: headers, import tables and section bytes are read with fseek/fread.
 */
#include "relocgen.h"
#include "pe.h"

#include <capstone/capstone.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------------------------------------ */
/* allocation accounting                                                                            */

static size_t g_cur, g_peak, g_last_count;

void *rg_malloc(size_t n)
{
    size_t *p = malloc(n + 16);
    if (!p) return NULL;
    p[0] = n;
    g_cur += n;
    if (g_cur > g_peak) g_peak = g_cur;
    return (char *)p + 16;
}

void *rg_calloc(size_t n)
{
    void *p = rg_malloc(n);
    if (p) memset(p, 0, n);
    return p;
}

void *rg_realloc(void *q, size_t n)
{
    size_t *p, *np, old;
    if (!q) return rg_malloc(n);
    p = (size_t *)((char *)q - 16);
    old = p[0];
    np = realloc(p, n + 16);
    if (!np) return NULL;
    np[0] = n;
    g_cur = g_cur - old + n;
    if (g_cur > g_peak) g_peak = g_cur;
    return (char *)np + 16;
}

void rg_free(void *q)
{
    size_t *p;
    if (!q) return;
    p = (size_t *)((char *)q - 16);
    g_cur -= p[0];
    free(p);
}

/* writes to a bitmap outside the range it covers in the last call: 0 unless a range assumption is wrong */
size_t relocgen_debug_oob;
/* bytes relocgen still holds after the last call returned: 0 unless something leaks */
size_t relocgen_debug_live;

size_t relocgen_peak_bytes(void) { return g_peak; }
size_t relocgen_last_count(void) { return g_last_count; }

void rg_fail(R *r, const char *fmt, ...)
{
    va_list ap;
    if (r->err && r->errcap) {
        va_start(ap, fmt);
        vsnprintf(r->err, r->errcap, fmt, ap);
        va_end(ap);
    }
    longjmp(r->jb, 1);
}

void *rg_xcalloc(R *r, size_t n)
{
    void *p = rg_calloc(n ? n : 1);
    if (!p) rg_fail(r, "out of memory (%lu bytes)", (unsigned long)n);
    return p;
}

void *rg_vec_push(R *r, vec_t *v, size_t esz)
{
    if (v->n == v->cap) {
        size_t nc = v->cap ? v->cap * 2 : 64;
        void *np = rg_realloc(v->p, nc * esz);
        if (!np) rg_fail(r, "out of memory (vector of %lu)", (unsigned long)nc);
        v->p = np;
        v->cap = nc;
    }
    return (char *)v->p + v->n++ * esz;
}

void rg_vec_free(vec_t *v)
{
    rg_free(v->p);
    memset(v, 0, sizeof(*v));
}

/* ------------------------------------------------------------------------------------------------ */
/* bitmaps over [lo, hi)                                                                            */

static void bm_init(R *r, bm_t *b, i64 lo, i64 hi)
{
    if (hi < lo) hi = lo;
    b->lo = lo;
    b->hi = hi;
    b->w = rg_xcalloc(r, (size_t)(((hi - lo) + 63) / 64) * 8);
}

static inline int bm_get(const bm_t *b, i64 i)
{
    if (i < b->lo || i >= b->hi) return 0;
    i -= b->lo;
    return (int)(b->w[i >> 6] >> (i & 63) & 1);
}

static inline void bm_set(R *r, bm_t *b, i64 i)
{
    if (i < b->lo || i >= b->hi) { r->oob++; return; }
    i -= b->lo;
    b->w[i >> 6] |= 1ull << (i & 63);
}

/* for sets whose members outside the bitmap are never asked about (data_refs, call/branch targets) */
static inline void bm_set_q(bm_t *b, i64 i)
{
    if (i < b->lo || i >= b->hi) return;
    i -= b->lo;
    b->w[i >> 6] |= 1ull << (i & 63);
}

static inline void bm_clr(bm_t *b, i64 i)
{
    if (i < b->lo || i >= b->hi) return;
    i -= b->lo;
    b->w[i >> 6] &= ~(1ull << (i & 63));
}

static inline int ctz64(u64 x) { return __builtin_ctzll(x); }
static inline int clz64(u64 x) { return __builtin_clzll(x); }

/* first member >= i, or -1 */
static i64 bm_next(const bm_t *b, i64 i)
{
    i64 n = b->hi - b->lo, k;
    u64 w;
    if (i < b->lo) i = b->lo;
    if (i >= b->hi) return -1;
    k = i - b->lo;
    w = b->w[k >> 6] & (~0ull << (k & 63));
    k >>= 6;
    for (;;) {
        if (w) {
            i64 x = (k << 6) + ctz64(w);
            return x < n ? x + b->lo : -1;
        }
        if (++k >= (n + 63) / 64) return -1;
        w = b->w[k];
    }
}

/* last member < i, or -1 */
static i64 bm_prev(const bm_t *b, i64 i)
{
    i64 k;
    u64 w;
    if (i > b->hi) i = b->hi;
    if (i <= b->lo) return -1;
    k = i - 1 - b->lo;
    w = b->w[k >> 6] & (~0ull >> (63 - (k & 63)));
    k >>= 6;
    for (;;) {
        if (w) return (k << 6) + 63 - clz64(w) + b->lo;
        if (--k < 0) return -1;
        w = b->w[k];
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* hash map u64 -> u32 (open addressing; key stored + 2: 0 empty, 1 deleted)                        */

static void hm_grow(R *r, hm_t *h)
{
    size_t oc = h->cap, nc = oc ? oc * 2 : 256, i;
    hm_ent *old = h->e;
    h->e = rg_xcalloc(r, nc * sizeof(hm_ent));
    h->cap = nc;
    h->used = h->n = 0;
    for (i = 0; i < oc; i++)
        if (old[i].k >= 2) rg_hm_put(r, h, old[i].k - 2, old[i].v);
    rg_free(old);
}

static inline size_t hm_hash(u64 k) { k *= 0x9e3779b97f4a7c15ull; return (size_t)(k ^ (k >> 29)); }

int rg_hm_get(const hm_t *h, u64 k, u32 *v)
{
    size_t m, i;
    if (!h->cap) return 0;
    m = h->cap - 1;
    for (i = hm_hash(k) & m;; i = (i + 1) & m) {
        if (h->e[i].k == 0) return 0;
        if (h->e[i].k == k + 2) { if (v) *v = h->e[i].v; return 1; }
    }
}

void rg_hm_put(R *r, hm_t *h, u64 k, u32 v)
{
    size_t m, i, tomb = (size_t)-1;
    if ((h->used + 1) * 2 > h->cap) hm_grow(r, h);
    m = h->cap - 1;
    for (i = hm_hash(k) & m;; i = (i + 1) & m) {
        if (h->e[i].k == k + 2) { h->e[i].v = v; return; }
        if (h->e[i].k == 1 && tomb == (size_t)-1) tomb = i;
        if (h->e[i].k == 0) break;
    }
    if (tomb != (size_t)-1) i = tomb; else h->used++;
    h->e[i].k = k + 2;
    h->e[i].v = v;
    h->n++;
}

static void hm_del(hm_t *h, u64 k)
{
    size_t m, i;
    if (!h->cap) return;
    m = h->cap - 1;
    for (i = hm_hash(k) & m;; i = (i + 1) & m) {
        if (h->e[i].k == 0) return;
        if (h->e[i].k == k + 2) { h->e[i].k = 1; h->n--; return; }
    }
}

void rg_hm_free(hm_t *h)
{
    rg_free(h->e);
    memset(h, 0, sizeof(*h));
}

/* ------------------------------------------------------------------------------------------------ */
/* image access with Python semantics                                                               */

static inline int in_image(const R *r, i64 va) { return (i64)r->base <= va && va < (i64)r->base + (i64)r->size; }

static inline int in_code(const R *r, i64 rva)
{
    int i;
    if (r->ncodem == 1) return r->codem[0].lo <= rva && rva < r->codem[0].hi;
    for (i = 0; i < r->ncodem; i++)
        if (r->codem[i].lo <= rva && rva < r->codem[i].hi) return 1;
    return 0;
}

/* mem[i]: IndexError past the end */
static inline u8 M(R *r, i64 i)
{
    if (i < 0 || i >= (i64)r->size) rg_fail(r, "index %lld outside the image (malformed PE)", (long long)i);
    return r->mem[i];
}

static inline u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* struct.unpack_from('<I', mem, i): negative offsets count from the end, struct.error outside */
static inline u32 DW(R *r, i64 i)
{
    if (i < 0) i += r->size;
    if (i < 0 || i + 4 > (i64)r->size) rg_fail(r, "dword read at %lld outside the image (malformed PE)", (long long)i);
    return rd32(r->mem + i);
}

/* dword that never fails (zero-padded): for values of fields known to be inside the image */
static inline u32 dw0(const R *r, i64 i)
{
    u8 b[4] = {0};
    int k;
    for (k = 0; k < 4; k++)
        if (i + k >= 0 && i + k < (i64)r->size) b[k] = r->mem[i + k];
    return rd32(b);
}

/* covered[i]: 0 none, 1 instruction byte, 2 table byte; IndexError past the end */
static inline int COV(R *r, i64 i)
{
    if (i < 0 || i >= (i64)r->size) rg_fail(r, "covered[%lld] outside the image (malformed PE)", (long long)i);
    return bm_get(&r->cov2, i) ? 2 : bm_get(&r->cov1, i);
}

static inline void cov_set1(R *r, i64 i)
{
    if (!bm_get(&r->cov1, i) && !bm_get(&r->cov2, i)) bm_set(r, &r->cov1, i);
}

static inline void cov_set2(R *r, i64 i)
{
    bm_clr(&r->cov1, i);
    bm_set(r, &r->cov2, i);
}

/* relocations: a bitmap over the image plus the values that are not the dword at the field */
static inline int rel_has(const R *r, i64 f) { return bm_get(&r->rel, f); }

static inline void rel_set(R *r, i64 f, u32 v)
{
    bm_set(r, &r->rel, f);
    if (v != dw0(r, f)) rg_hm_put(r, &r->relv, (u64)f, v);
    else hm_del(&r->relv, (u64)f);
}

static inline u32 rel_get(const R *r, i64 f)
{
    u32 v;
    if (rg_hm_get(&r->relv, (u64)f, &v)) return v;
    return dw0(r, f);
}

static inline void rel_del(R *r, i64 f) { bm_clr(&r->rel, f); }

/* ------------------------------------------------------------------------------------------------ */
/* instruction tables                                                                               */

static int is_stop(unsigned id)
{
    return id == X86_INS_RET || id == X86_INS_RETF || id == X86_INS_JMP || id == X86_INS_LJMP || id == X86_INS_INT3 ||
           id == X86_INS_HLT || id == X86_INS_UD2;
}

static int is_logic(unsigned id)
{
    switch (id) {
    case X86_INS_AND: case X86_INS_OR: case X86_INS_XOR: case X86_INS_TEST: case X86_INS_SHL: case X86_INS_SHR:
    case X86_INS_SAR: case X86_INS_ROL: case X86_INS_ROR: case X86_INS_IMUL: case X86_INS_BT: case X86_INS_BTS:
    case X86_INS_BTR: case X86_INS_BTC:
        return 1;
    }
    return 0;
}

static int is_integer_op(unsigned id)
{
    switch (id) {
    case X86_INS_IMUL: case X86_INS_SHL: case X86_INS_SAL: case X86_INS_SHR: case X86_INS_SAR: case X86_INS_MOVZX:
    case X86_INS_MOVSX: case X86_INS_AND: case X86_INS_CDQ: case X86_INS_MUL: case X86_INS_DIV: case X86_INS_IDIV:
    case X86_INS_NEG: case X86_INS_NOT: case X86_INS_SETE: case X86_INS_SETNE: case X86_INS_BSF: case X86_INS_BSR:
        return 1;
    }
    return 0;
}

static int is_implausible(unsigned id)
{
    switch (id) {
    case X86_INS_IN: case X86_INS_OUT: case X86_INS_INSB: case X86_INS_INSD: case X86_INS_OUTSB: case X86_INS_OUTSD:
    case X86_INS_HLT: case X86_INS_CLI: case X86_INS_STI: case X86_INS_LDS: case X86_INS_LES: case X86_INS_ARPL:
    case X86_INS_BOUND: case X86_INS_INTO: case X86_INS_AAA: case X86_INS_AAS: case X86_INS_DAA: case X86_INS_DAS:
        return 1;
    }
    return 0;
}

static int has_group(const cs_insn *ins, int g)
{
    int i;
    for (i = 0; i < ins->detail->groups_count; i++)
        if (ins->detail->groups[i] == g) return 1;
    return 0;
}

static const struct { const u8 *b; int n; } PROLOGUE[] = {
    {(const u8 *)"\x55", 1}, {(const u8 *)"\x56", 1}, {(const u8 *)"\x57", 1}, {(const u8 *)"\x53", 1},
    {(const u8 *)"\x83\xec", 2}, {(const u8 *)"\x81\xec", 2}, {(const u8 *)"\x8b\xff", 2}, {(const u8 *)"\x6a", 1},
    {(const u8 *)"\x68", 1}, {(const u8 *)"\x8b\x44\x24", 3}, {(const u8 *)"\x8b\x54\x24", 3},
    {(const u8 *)"\x8b\x4c\x24", 3}, {(const u8 *)"\xb8", 1}, {(const u8 *)"\xe9", 1}, {(const u8 *)"\xff\x25", 2},
};

static int prologue_at(const R *r, i64 t)
{
    size_t i;
    if (t < 0) return 0;
    for (i = 0; i < sizeof(PROLOGUE) / sizeof(PROLOGUE[0]); i++)
        if (t + PROLOGUE[i].n <= (i64)r->size && !memcmp(r->mem + t, PROLOGUE[i].b, PROLOGUE[i].n)) return 1;
    return 0;
}

/* one instruction at rva from mem[rva:rva+16] (or up to limit), into ins */
static int decode(R *r, i64 rva, i64 limit, cs_insn *ins)
{
    const uint8_t *code;
    size_t n;
    uint64_t addr;
    if (rva < 0 || rva >= (i64)r->size) return 0;
    if (limit > (i64)r->size) limit = r->size;
    if (limit > rva + 16) limit = rva + 16;
    if (limit <= rva) return 0;
    code = r->mem + rva;
    n = (size_t)(limit - rva);
    addr = (uint64_t)r->base + (uint64_t)rva;
    return cs_disasm_iter(r->cs, &code, &n, &addr, ins);
}

/* ------------------------------------------------------------------------------------------------ */
/* rva_structures                                                                                   */

static void skip_add(R *r, i64 a, i64 b)
{
    range_t *x;
    if (b <= a) return;
    x = rg_vec_push(r, &r->skipv, sizeof(range_t));
    x->lo = a;
    x->hi = b;
}

static int range_cmp(const void *a, const void *b)
{
    const range_t *x = a, *y = b;
    if (x->lo != y->lo) return x->lo < y->lo ? -1 : 1;
    return x->hi < y->hi ? -1 : x->hi > y->hi;
}

static void rva_structures(R *r)
{
    static const int idx[] = {1, 2, 12, 13};
    size_t i, n;
    int k;
    range_t *v;
    u32 iat_va = r->pe.dva[12], iat_sz = r->pe.dsz[12];

    for (k = 0; k < 4; k++)
        if (r->pe.dsz[idx[k]]) skip_add(r, r->pe.dva[idx[k]], (i64)r->pe.dva[idx[k]] + r->pe.dsz[idx[k]]);
    /* import descriptors, thunk arrays, hint/name entries, dll names: collected by pe_imports */
    for (i = 0; i < r->pe.impskip.n; i++) {
        range_t *s = (range_t *)r->pe.impskip.p + i;
        skip_add(r, s->lo, s->hi);
    }
    for (k = 0; k < r->pe.nsec; k++) {
        const sect_t *s = &r->pe.sec[k];
        char nm[9];
        int l = 8;
        memcpy(nm, s->name, 8);
        nm[8] = 0;
        while (l > 0 && nm[l - 1] == 0) l--;
        if ((l == 5 && !memcmp(nm, ".rsrc", 5)) || (l == 6 && !memcmp(nm, ".reloc", 6)))
            skip_add(r, s->va, (i64)s->va + s->vsize);
    }
    /* MinGW runtime pseudo-relocation list v2 */
    for (k = 0; k < r->pe.nsec; k++) {
        const sect_t *s = &r->pe.sec[k];
        i64 a = s->va, b = (i64)s->va + s->rawsize, off, end;
        static const u8 pat[12] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0};
        if (s->chars & 0x20000000) continue;
        end = b - 12;
        if (end > (i64)r->size - 11) end = (i64)r->size - 11; /* mem[off:off+12] is shorter past that */
        for (off = a; off < end; off += 4) {
            i64 p;
            if (memcmp(r->mem + off, pat, 12)) continue;
            p = off + 12;
            while (p + 12 <= b) {
                u32 sym = DW(r, p), flags = DW(r, p + 8);
                (void)DW(r, p + 4);
                if (!((i64)iat_va <= sym && (i64)sym < (i64)iat_va + iat_sz &&
                      ((flags & 0xff) == 8 || (flags & 0xff) == 16 || (flags & 0xff) == 32)))
                    break;
                p += 12;
            }
            if (p > off + 12) skip_add(r, off, p);
        }
    }
    /* union of the ranges, sorted: skipped(rva) asks for byte rva or rva + 3 */
    n = r->skipv.n;
    v = r->skipv.p;
    if (n) {
        size_t o = 0;
        qsort(v, n, sizeof(range_t), range_cmp);
        for (i = 1; i < n; i++) {
            if (v[i].lo <= v[o].hi) { if (v[i].hi > v[o].hi) v[o].hi = v[i].hi; }
            else v[++o] = v[i];
        }
        r->skipv.n = o + 1;
    }
}

static int in_skip(const R *r, i64 x)
{
    const range_t *v = r->skipv.p;
    size_t lo = 0, hi = r->skipv.n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (v[m].hi <= x) lo = m + 1;
        else if (v[m].lo > x) hi = m;
        else return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* string_tail, short_table, scan_data                                                              */

static inline int is_text(u8 b) { return (0x20 <= b && b < 0x7f) || b == 9 || b == 10 || b == 13 || (0x81 <= b && b <= 0xfc); }
static inline int is_ascii(u8 b) { return 0x20 <= b && b < 0x7f; }

static int string_tail(R *r, i64 rva)
{
    i64 n;
    int i;
    if (!(M(r, rva + 3) == 0 && is_text(M(r, rva)) && is_text(M(r, rva + 1)) && is_text(M(r, rva + 2)))) return 0;
    if (rva > 0 && is_text(M(r, rva - 1))) return 1;
    if ((i64)r->base + (i64)r->size > 0x1000000) return 0;
    for (i = 0; i < 3; i++)
        if (!is_ascii(M(r, rva + i))) return 0;
    if (rva >= 5 && in_image(r, DW(r, rva - 4)) && !is_text(M(r, rva - 5))) return 0;
    if (rva < 2 || M(r, rva - 1) != 0 || !is_ascii(M(r, rva - 2))) return 0;
    n = rva + 4;
    if (!(n + 4 <= (i64)r->size) || M(r, n + 3) == 0) return 0;
    for (i = 0; i < 4; i++)
        if (!(is_ascii(M(r, n + i)) || M(r, n + i) == 0)) return 0;
    return 1;
}

static inline int sm16(u32 h) { return h < 0x400 || h >= 0xfc00; }

static int short_table(R *r, i64 rva, i64 a, i64 b)
{
    u32 v = DW(r, rva);
    int small = 0, low = 0, n = 0;
    i64 o;
    if (!sm16(v & 0xffff)) return 0;
    for (o = rva - 32; o < rva + 36; o += 4) {
        u32 w;
        if (o == rva || o < a || o + 4 > b) continue;
        w = DW(r, o);
        n++;
        if (sm16(w & 0xffff) && sm16(w >> 16)) {
            small++;
            if ((w >> 16) && !in_image(r, w)) low++;
        }
    }
    return n >= 12 && small >= n - 2 && low >= n / 3;
}

static int cmp_i64(const void *a, const void *b)
{
    i64 x = *(const i64 *)a, y = *(const i64 *)b;
    return x < y ? -1 : x > y;
}

static int cmp_u32(const void *a, const void *b)
{
    u32 x = *(const u32 *)a, y = *(const u32 *)b;
    return x < y ? -1 : x > y;
}

static void sort_unique_i64(vec_t *v)
{
    i64 *a = v->p;
    size_t i, o = 0;
    if (!v->n) return;
    qsort(a, v->n, sizeof(i64), cmp_i64);
    for (i = 1; i < v->n; i++)
        if (a[i] != a[o]) a[++o] = a[i];
    v->n = o + 1;
}

static int bsearch_u32(const vec_t *v, u32 x)
{
    const u32 *a = v->p;
    size_t lo = 0, hi = v->n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (a[m] < x) lo = m + 1;
        else if (a[m] > x) hi = m;
        else return 1;
    }
    return 0;
}

static void scan_data(R *r)
{
    int k;
    for (k = 0; k < r->pe.nsec; k++) {
        const sect_t *s = &r->pe.sec[k];
        i64 a, b, rva;
        u32 vs_or;
        if (s->chars & 0x20000000) continue;
        if (s->chars & 0x02000000) continue;
        vs_or = s->vsize ? s->vsize : s->rawsize;
        a = s->va;
        b = (i64)s->va + (s->rawsize < vs_or ? s->rawsize : vs_or);
        for (rva = (a + 3) & ~(i64)3; rva < b - 3; rva += 4) {
            u32 v = DW(r, rva);
            i64 t;
            if (!in_image(r, v) || in_skip(r, rva) || in_skip(r, rva + 3)) continue;
            t = (i64)v - r->base;
            if (string_tail(r, rva)) continue;
            if (short_table(r, rva, a, b)) continue;
            if (t < (i64)r->pe.soh && t != 0) continue;
            *(i64 *)rg_vec_push(r, &r->found, sizeof(i64)) = rva;
        }
    }
    sort_unique_i64(&r->found);
}

/* ------------------------------------------------------------------------------------------------ */
/* lsda_types: (ttbase, maxf) or None. Python integers are unbounded; here a LEB128 value that does not   */
/* fit in 62 bits is clamped to +-2^62, which only matters for garbage that Python itself chokes on.      */

#define LEB_BIG ((i64)1 << 62)

static int mget(const R *r, i64 p, u8 *b)
{
    if (p < 0 || p >= (i64)r->size) return 0;
    *b = r->mem[p];
    return 1;
}

static int uleb(const R *r, i64 *p, i64 *out)
{
    u64 v = 0;
    i64 sh = 0;
    int big = 0;
    u8 b;
    for (;;) {
        u64 bits;
        if (!mget(r, *p, &b)) return 0;
        (*p)++;
        bits = b & 0x7f;
        if (bits) {
            if (sh >= 62 || (bits << sh) >> sh != bits || ((bits << sh) >> 62)) big = 1;
            else v |= bits << sh;
        }
        sh += 7;
        if (!(b & 0x80)) break;
    }
    if (big || v >= (u64)LEB_BIG) *out = LEB_BIG;
    else *out = (i64)v;
    return 1;
}

static int sleb(const R *r, i64 *p, i64 *out)
{
    u64 lo = 0;
    i64 sh = 0;
    int one_hi = 0, zero_hi = 0, sign;
    u8 b;
    for (;;) {
        int j;
        if (!mget(r, *p, &b)) return 0;
        (*p)++;
        for (j = 0; j < 7; j++) {
            i64 pos = sh + j;
            int bit = (b >> j) & 1;
            if (pos < 64 && bit) lo |= 1ull << pos;
            if (pos >= 63) { if (bit) one_hi = 1; else zero_hi = 1; }
        }
        sh += 7;
        if (!(b & 0x80)) break;
    }
    sign = (b & 0x40) != 0;
    if (sign && sh < 64) lo |= ~0ull << sh;
    if (sign ? zero_hi : one_hi) { *out = sign ? -LEB_BIG : LEB_BIG; return 1; }
    {
        i64 v = (i64)lo;
        if (v > LEB_BIG) v = LEB_BIG;
        if (v < -LEB_BIG) v = -LEB_BIG;
        *out = v;
    }
    return 1;
}

static void hs_add(R *r, hm_t *h, i64 x) { rg_hm_put(r, h, (u64)x, 0); }
static int hs_has(const hm_t *h, i64 x) { return rg_hm_get(h, (u64)x, NULL); }

static int lsda_types(R *r, i64 p, i64 *ttbase_o, i64 *maxf_o)
{
    u8 b, ttenc, csenc;
    i64 ttoff, ttbase, cslen, csend, maxf = 0;
    int ok = 0;
    vec_t work = {0};
    hm_t seen = {0};

    if (!mget(r, p, &b) || b != 0xff) return 0;
    if (!mget(r, p + 1, &ttenc)) return 0;
    p += 2;
    if (ttenc == 0xff) { *ttbase_o = 0; *maxf_o = 0; return 1; }
    if (ttenc != 0x00 && ttenc != 0x03) return 0;
    if (!uleb(r, &p, &ttoff)) return 0;
    ttbase = p + ttoff;
    if (!mget(r, p, &csenc)) return 0;
    p++;
    if (!uleb(r, &p, &cslen)) return 0;
    csend = p + cslen;
    while (p < csend) {
        i64 a, d;
        if (csenc == 0x01) { if (!uleb(r, &p, &d)) goto out; }
        else if (csenc == 0x03 || csenc == 0x0b) p += 12;
        else goto out;
        if (!uleb(r, &p, &a)) goto out;
        if (a) *(i64 *)rg_vec_push(r, &work, sizeof(i64)) = csend + a - 1;
    }
    while (work.n) {
        i64 q = ((i64 *)work.p)[--work.n], q2, f, nxt, t;
        if (hs_has(&seen, q) || !(csend <= q && q < ttbase)) continue;
        hs_add(r, &seen, q);
        q2 = q;
        if (!sleb(r, &q2, &f)) goto out;
        t = q2;
        if (!sleb(r, &t, &nxt)) goto out;
        if (f > maxf) maxf = f;
        if (nxt) *(i64 *)rg_vec_push(r, &work, sizeof(i64)) = q2 + nxt;
    }
    *ttbase_o = ttbase;
    *maxf_o = maxf;
    ok = 1;
out:
    rg_vec_free(&work);
    rg_hm_free(&seen);
    return ok;
}

/* ------------------------------------------------------------------------------------------------ */
/* Disasm                                                                                           */

static void add_root(R *r, i64 rva)
{
    if (in_code(r, rva) && !bm_get(&r->starts, rva)) *(i64 *)rg_vec_push(r, &r->queue, sizeof(i64)) = rva;
}

static void spec_add(R *r, i64 rva) { *(i64 *)rg_vec_push(r, &r->spec, sizeof(i64)) = rva; }

static void maybe_code(R *r, u32 va)
{
    i64 rva = (i64)va - r->base;
    if (in_code(r, rva) && !bm_get(&r->starts, rva)) spec_add(r, rva);
}

static void jump_table(R *r, i64 t)
{
    int n = 0;
    while (t + 4 <= (i64)r->size) {
        u32 v = DW(r, t);
        int i;
        if (!(in_image(r, v) && in_code(r, (i64)v - r->base)) || (n && COV(r, t) == 1)) break;
        rel_set(r, t, v);
        if (in_code(r, t))
            for (i = 0; i < 4; i++) cov_set2(r, t + i);
        add_root(r, (i64)v - r->base);
        t += 4;
        n++;
    }
}

static void branch(R *r, const cs_insn *ins)
{
    const cs_x86 *x = &ins->detail->x86;
    const cs_x86_op *op;
    if (!x->op_count) return;
    op = &x->operands[0];
    if (op->type == X86_OP_IMM && has_group(ins, CS_GRP_BRANCH_RELATIVE)) {
        i64 t = op->imm - (i64)r->base;
        if (!has_group(ins, CS_GRP_CALL)) bm_set_q(&r->branch_t, t);
        add_root(r, t);
    } else if (op->type == X86_OP_MEM && op->mem.index != 0 && op->mem.scale == 4 && op->mem.base == 0 &&
               ins->id == X86_INS_JMP && in_image(r, (u32)op->mem.disp)) {
        jump_table(r, (i64)(u32)op->mem.disp - r->base);
    }
}

static void track_arg(R *r, const cs_insn *ins, i64 field, u32 v)
{
    const cs_x86_op *op0 = &ins->detail->x86.operands[0];
    if (op0->type == X86_OP_REG) {
        unsigned reg = op0->reg;
        if (ins->id == X86_INS_CMP && reg < X86_REG_ENDING && r->mask_gen[reg] == r->gen && r->mask_v[reg] == v)
            bm_set(r, &r->flag_args, field);
        if (reg < X86_REG_ENDING) r->mask_gen[reg] = 0;
    }
    if (ins->id == X86_INS_MOV && op0->type == X86_OP_MEM && op0->mem.base == X86_REG_ESP && op0->mem.index == 0) {
        int64_t d = op0->mem.disp;
        if (d >= 0 && d / 4 < 13) { r->pending[d / 4] = field; r->pending_ok[d / 4] = 1; }
    } else if (ins->id == X86_INS_PUSH) {
        r->pushes[r->npushes % 16] = field;
        r->npushes++;
    }
}

static void operands(R *r, i64 rva, const cs_insn *ins)
{
    const cs_x86 *x = &ins->detail->x86;
    int i;
    if (x->encoding.disp_size == 4) {
        for (i = 0; i < x->op_count; i++) {
            const cs_x86_op *op = &x->operands[i];
            if (op->type == X86_OP_MEM && in_image(r, (u32)op->mem.disp)) {
                u32 v = (u32)op->mem.disp;
                i64 f = rva + x->encoding.disp_offset;
                rel_set(r, f, v);
                if (op->mem.base) {
                    based_t *b = rg_vec_push(r, &r->based, sizeof(based_t));
                    b->f = f;
                    b->irva = rva;
                    b->base = op->mem.base;
                    b->seq = r->based.n;
                } else {
                    bm_set_q(&r->data_refs, (i64)v - r->base);
                }
                break;
            }
        }
    }
    if (x->encoding.imm_size == 4 && !has_group(ins, CS_GRP_BRANCH_RELATIVE)) {
        for (i = 0; i < x->op_count; i++) {
            const cs_x86_op *op = &x->operands[i];
            if (op->type == X86_OP_IMM && in_image(r, (u32)op->imm)) {
                u32 v = (u32)op->imm;
                i64 f;
                imm_t *m;
                if (is_logic(ins->id)) {
                    if (ins->id == X86_INS_AND && x->operands[0].type == X86_OP_REG && x->operands[0].reg < X86_REG_ENDING) {
                        r->mask_gen[x->operands[0].reg] = r->gen;
                        r->mask_v[x->operands[0].reg] = v;
                    }
                    break;
                }
                f = rva + x->encoding.imm_offset;
                rel_set(r, f, v);
                m = rg_vec_push(r, &r->imms, sizeof(imm_t));
                m->f = f;
                m->v = v;
                m->seq = r->imms.n;
                track_arg(r, ins, f, v);
                maybe_code(r, v);
                break;
            }
        }
    }
}

static u16 import_flags(const R *r, u32 addr, int *found)
{
    const impmap_t *a = r->pe.impmap.p;
    size_t lo = 0, hi = r->pe.impmap.n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (a[m].addr < addr) lo = m + 1;
        else if (a[m].addr > addr) hi = m;
        else { *found = 1; return a[m].mask; }
    }
    *found = 0;
    return 0;
}

static void on_call(R *r, const cs_insn *ins)
{
    const cs_x86 *x = &ins->detail->x86;
    u16 mask = 0;
    int found = 0, i;
    if (x->op_count) {
        const cs_x86_op *op = &x->operands[0];
        if (op->type == X86_OP_MEM && op->mem.base == 0 && op->mem.index == 0) {
            mask = import_flags(r, (u32)op->mem.disp, &found);
        } else if (op->type == X86_OP_IMM) {
            i64 t = op->imm - (i64)r->base;
            bm_set_q(&r->call_t, t);
            if (0 <= t && t < (i64)r->size - 6 && r->mem[t] == 0xff && r->mem[t + 1] == 0x25)
                mask = import_flags(r, rd32(r->mem + t + 2), &found);
        }
    }
    if (mask) {
        for (i = 0; i < 13; i++) {
            i64 f = -1;
            if (!(mask >> i & 1)) continue;
            if ((size_t)i < r->npushes) f = r->pushes[(r->npushes - 1 - i) % 16];
            else if (r->pending_ok[i]) f = r->pending[i];
            if (f >= 0 && rel_has(r, f)) bm_set(r, &r->flag_args, f);
        }
    }
    memset(r->pending_ok, 0, sizeof(r->pending_ok));
    r->npushes = 0;
}

static void run(R *r)
{
    cs_insn *ins = r->insn;
    while (r->queue.n) {
        i64 rva = ((i64 *)r->queue.p)[--r->queue.n];
        memset(r->pending_ok, 0, sizeof(r->pending_ok));
        r->npushes = 0;
        r->gen++;
        while (in_code(r, rva) && !bm_get(&r->starts, rva)) {
            int i, j, c;
            if (COV(r, rva)) break; /* overlap */
            if (!decode(r, rva, rva + 16, ins)) break;
            bm_set(r, &r->starts, rva);
            r->nstarts++;
            for (i = 0; i < ins->size; i++) cov_set1(r, rva + i);
            operands(r, rva, ins);
            if (is_stop(ins->id)) {
                if (ins->id == X86_INS_JMP) branch(r, ins);
                break;
            }
            j = has_group(ins, CS_GRP_JUMP);
            c = has_group(ins, CS_GRP_CALL);
            if (j || c) branch(r, ins);
            if (c) on_call(r, ins);
            rva += ins->size;
        }
    }
}

static int plausible(R *r, i64 rva)
{
    cs_insn *ins = r->insn;
    i64 tb, mf;
    int n = 0;
    if (COV(r, rva) || bm_get(&r->data_refs, rva)) return 0;
    if (lsda_types(r, rva, &tb, &mf)) return 0;
    while (n < 24 && in_code(r, rva)) {
        if (COV(r, rva) == 2 || (bm_get(&r->data_refs, rva) && n)) return 0;
        if (!decode(r, rva, rva + 16, ins)) return 0;
        if ((ins->size >= 2 && ins->bytes[0] == 0 && ins->bytes[1] == 0) || is_implausible(ins->id)) return 0;
        if (is_stop(ins->id)) return 1;
        rva += ins->size;
        n++;
    }
    return 1;
}

static void take_speculative(R *r)
{
    size_t i;
    sort_unique_i64(&r->spec);
    for (i = 0; i < r->spec.n; i++) {
        i64 rva = ((i64 *)r->spec.p)[i];
        if (bm_get(&r->starts, rva)) continue;
        if (plausible(r, rva)) add_root(r, rva);
        else bm_set(r, &r->rejected, rva);
    }
    r->spec.n = 0;
}

/* ------------------------------------------------------------------------------------------------ */
/* data_in_code (returns the values of the relocations it found in r->newv)                         */

static int ctor_list(R *r, i64 t)
{
    u32 n;
    if (!(t + 8 <= (i64)r->size) || DW(r, t) != 0xffffffff) return 0;
    n = DW(r, t + 4);
    return n == 0 || in_code(r, (i64)n - r->base);
}

static void data_in_code(R *r)
{
    bm_t *tables = &r->tables; /* in R: a longjmp out of the loop below must not leak it */
    i64 t;
    size_t k;
    r->newv.n = 0;
    bm_init(r, tables, r->cov1.lo, r->cov1.hi);
    for (t = bm_next(&r->rejected, 0); t >= 0; t = bm_next(&r->rejected, t + 1))
        if (ctor_list(r, t)) bm_set_q(tables, t);
    for (k = 0; k < (size_t)((tables->hi - tables->lo + 63) / 64); k++) {
        tables->w[k] |= r->data_refs.w[k];
        r->rejected.w[k] &= ~tables->w[k];
    }
    for (t = bm_next(tables, 0); t >= 0; t = bm_next(tables, t + 1)) {
        i64 rr;
        if (!in_code(r, t) || COV(r, t)) continue;
        rr = t;
        while (rr + 4 <= (i64)r->size && in_code(r, rr) && !COV(r, rr) && !COV(r, rr + 1) && !COV(r, rr + 2) &&
               !COV(r, rr + 3)) {
            u32 v = DW(r, rr);
            int i;
            if (in_image(r, v) && !rel_has(r, rr)) {
                rel_set(r, rr, v);
                *(u32 *)rg_vec_push(r, &r->newv, sizeof(u32)) = v;
            }
            for (i = 0; i < 4; i++) cov_set2(r, rr + i);
            rr += 4;
            if (v == 0 && DW(r, rr) == 0xffffffff) continue;
            if (v == 0) break;
        }
    }
    rg_free(tables->w);
    tables->w = NULL;
    for (t = bm_next(&r->rejected, 0); t >= 0; t = bm_next(&r->rejected, t + 1)) {
        i64 ttbase, maxf, i;
        if (!lsda_types(r, t, &ttbase, &maxf)) continue;
        bm_set(r, &r->lsdas, t);
        if (maxf <= 0) continue;
        /* Python walks ttbase - 4, ttbase - 8, ... and fails on the first read outside the image */
        if (ttbase - 4 + 4 > (i64)r->size || ttbase - 4 * maxf < -(i64)r->size)
            rg_fail(r, "LSDA at rva %#llx: type table outside the image", (long long)t);
        for (i = 1; i <= maxf; i++) {
            i64 rr = ttbase - 4 * i;
            u32 v = DW(r, rr);
            if (v && in_image(r, v)) {
                if (rr < 0) rg_fail(r, "LSDA at rva %#llx: relocation at negative rva", (long long)t);
                rel_set(r, rr, v);
                *(u32 *)rg_vec_push(r, &r->newv, sizeof(u32)) = v;
            }
        }
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* gap_functions                                                                                    */

static int is_padding(const cs_insn *ins)
{
    const cs_x86 *x = &ins->detail->x86;
    if (ins->id == X86_INS_NOP || ins->id == X86_INS_INT3) return 1;
    if (ins->id == X86_INS_LEA && x->op_count == 2) {
        const x86_op_mem *m = &x->operands[1].mem;
        return m->disp == 0 && m->base == x->operands[0].reg && (m->index == 0 || m->index == X86_REG_EIZ);
    }
    if ((ins->id == X86_INS_MOV || ins->id == X86_INS_XCHG) && x->op_count == 2 && x->operands[0].type == X86_OP_REG &&
        x->operands[1].type == X86_OP_REG)
        return x->operands[0].reg == x->operands[1].reg;
    return 0;
}

static void gap_functions(R *r)
{
    int k;
    for (k = 0; k < r->ncode; k++) {
        i64 a = r->code[k].lo, b = r->code[k].hi, end, rva;
        end = (b < (i64)r->size ? b : (i64)r->size) - 4;
        for (rva = (a + 15) & ~(i64)15; rva < end; rva += 16) {
            i64 p, q;
            int ok = 1;
            if (COV(r, rva) || bm_get(&r->starts, rva) || bm_get(&r->data_refs, rva) || bm_get(&r->rejected, rva)) continue;
            if (!prologue_at(r, rva)) continue;
            p = rva;
            while (p > a && !COV(r, p - 1) && rva - p < 16) p--;
            if (p > a && !COV(r, p - 1)) continue;
            if (p > a && COV(r, p - 1) != 1) continue;
            q = p;
            while (q < rva && decode(r, q, rva, r->insn)) {
                if (!is_padding(r->insn)) { ok = 0; break; }
                q += r->insn->size;
            }
            if (ok && q == rva) spec_add(r, rva);
        }
    }
}

/* ------------------------------------------------------------------------------------------------ */
/* RegKind (backward register walk) with a small decode cache                                       */

enum { K_UNK = 0, K_INT = 1, K_PTR = 2 };

static const cins_t *dec(R *r, i64 rva)
{
    cins_t *c = &r->dcache[(size_t)(rva * 0x9e3779b1u) >> 4 & (DCACHE - 1)];
    const cs_x86 *x;
    cs_regs rr, rw;
    uint8_t nr = 0, nw = 0;
    int i;
    if (c->valid && c->rva == rva) return c;
    if (!decode(r, rva, rva + 16, r->insn2)) rg_fail(r, "instruction at rva %#llx no longer decodes", (long long)rva);
    x = &r->insn2->detail->x86;
    c->valid = 1;
    c->rva = rva;
    c->id = (u16)r->insn2->id;
    c->size = (u8)r->insn2->size;
    c->is_call = (u8)has_group(r->insn2, CS_GRP_CALL);
    c->nops = x->op_count > 8 ? 8 : x->op_count;
    for (i = 0; i < c->nops; i++) {
        const cs_x86_op *o = &x->operands[i];
        cop_t *d = &c->ops[i];
        d->type = (u8)o->type;
        d->size = o->size;
        d->reg = 0;
        d->base = d->index = 0;
        d->scale = 0;
        d->val = 0;
        if (o->type == X86_OP_REG) d->reg = (u16)o->reg;
        else if (o->type == X86_OP_IMM) d->val = o->imm;
        else if (o->type == X86_OP_MEM) { d->base = (u16)o->mem.base; d->index = (u16)o->mem.index; d->scale = o->mem.scale; d->val = o->mem.disp; }
    }
    if (cs_regs_access(r->cs, r->insn2, rr, &nr, rw, &nw) != CS_ERR_OK) nw = 0;
    c->nwr = nw > 64 ? 64 : nw;
    memcpy(c->wr, rw, c->nwr * sizeof(u16));
    return c;
}

static int kind(R *r, i64 rva, unsigned reg, int depth);
static int stack_slot(R *r, i64 rva, i64 slot, int depth);

static int sub(R *r, i64 rva, unsigned reg, int depth) { return depth > 6 ? K_UNK : kind(r, rva, reg, depth + 1); }

static int classify(R *r, i64 rva, const cins_t *ci, unsigned reg, int depth)
{
    cins_t c = *ci; /* the cache entry may be evicted by the recursion */
    const cop_t *ops = c.ops;
    if (is_integer_op(c.id)) return K_INT;
    if (c.id == X86_INS_XOR && c.nops == 2 && ops[1].type == X86_OP_REG && ops[1].reg == reg) return K_INT;
    if (c.id == X86_INS_LEA) {
        const cop_t *m = &ops[1];
        if (c.nops < 2) rg_fail(r, "lea without two operands at rva %#llx", (long long)rva);
        if (m->base == X86_REG_ESP) return K_PTR;
        if (m->scale > 1 && !in_image(r, (u32)m->val))
            return (m->base == 0 || m->base == m->index) ? K_INT : sub(r, rva, m->base, depth);
        if (in_image(r, (u32)m->val) && m->base == 0) return K_PTR;
        if (m->base && m->index == 0) return sub(r, rva, m->base, depth);
        return K_UNK;
    }
    if (c.id == X86_INS_MOV && c.nops == 2) {
        const cop_t *src = &ops[1];
        if (src->type == X86_OP_IMM) return in_image(r, (u32)src->val) ? K_PTR : K_INT;
        if (src->type == X86_OP_REG) return sub(r, rva, src->reg, depth);
        if (src->type == X86_OP_MEM && src->base == X86_REG_ESP && src->index == 0 && src->size == 4)
            return stack_slot(r, rva, src->val, depth);
        return K_UNK;
    }
    if ((c.id == X86_INS_ADD || c.id == X86_INS_SUB) && c.nops == 2) {
        if (ops[1].type == X86_OP_IMM) return in_image(r, (u32)ops[1].val) ? K_PTR : sub(r, rva, reg, depth);
        if (ops[1].type == X86_OP_REG) {
            int a, b;
            if (c.id == X86_INS_ADD && ops[1].reg == reg) return K_INT;
            a = sub(r, rva, reg, depth);
            b = sub(r, rva, ops[1].reg, depth);
            if (c.id == X86_INS_SUB) {
                if (a == K_PTR && b == K_PTR) return K_INT;
                if (a == K_PTR && b == K_INT) return K_PTR;
                if (a == K_INT && b == K_INT) return K_INT;
                return K_UNK;
            }
            if (a == K_PTR || b == K_PTR) return K_PTR;
            if (a == K_INT && b == K_INT) return K_INT;
        }
        return K_UNK;
    }
    if (c.id == X86_INS_INC || c.id == X86_INS_DEC) return sub(r, rva, reg, depth);
    return K_UNK;
}

static int kind(R *r, i64 rva, unsigned reg, int depth)
{
    i64 cur = rva;
    int step, i;
    for (step = 0; step < 40; step++) {
        i64 prev = bm_prev(&r->starts, cur);
        const cins_t *c;
        int w = 0;
        if (prev < 0) return K_UNK;
        c = dec(r, prev);
        if (prev + c->size != cur) return K_UNK;
        if (is_stop(c->id)) return K_UNK;
        if (c->is_call) {
            if (reg == X86_REG_EAX || reg == X86_REG_ECX || reg == X86_REG_EDX) return reg == X86_REG_EAX ? K_PTR : K_UNK;
            cur = prev;
            continue;
        }
        for (i = 0; i < c->nwr; i++)
            if (c->wr[i] == reg) { w = 1; break; }
        if (!w) { cur = prev; continue; }
        return classify(r, prev, c, reg, depth);
    }
    return K_UNK;
}

static int stack_slot(R *r, i64 rva, i64 slot, int depth)
{
    i64 cur = rva;
    int step, kinds = 0;
    if (depth > 6) return K_UNK;
    for (step = 0; step < 2000; step++) {
        i64 prev = bm_prev(&r->starts, cur);
        const cins_t *c;
        if (prev < 0) return K_UNK;
        c = dec(r, prev);
        cur = prev;
        if (c->id == X86_INS_SUB && c->nops == 2 && c->ops[0].type == X86_OP_REG && c->ops[0].reg == X86_REG_ESP)
            goto done;
        if (c->id == X86_INS_PUSH || c->id == X86_INS_POP || c->id == X86_INS_CALL || c->id == X86_INS_RET || !c->nops)
            continue;
        if (c->ops[0].type == X86_OP_MEM && c->ops[0].base == X86_REG_ESP && c->ops[0].index == 0 && c->ops[0].val == slot) {
            cop_t src;
            if (c->id != X86_INS_MOV) return K_UNK;
            if (c->nops < 2) rg_fail(r, "mov without a source at rva %#llx", (long long)prev);
            src = c->ops[1];
            if (src.type == X86_OP_IMM) kinds |= 1 << (in_image(r, (u32)src.val) ? K_PTR : K_INT);
            else if (src.type == X86_OP_REG) kinds |= 1 << kind(r, prev, src.reg, depth + 1);
            else return K_UNK;
        }
    }
    return K_UNK;
done:
    if (kinds == 1 << K_UNK) return K_UNK;
    if (kinds == 1 << K_INT) return K_INT;
    if (kinds == 1 << K_PTR) return K_PTR;
    return K_UNK;
}

/* sibling_pointer() is not needed: based_accesses gives 'ptr' whether it finds a sibling or not. */

/* ------------------------------------------------------------------------------------------------ */
/* not_addresses, based_accesses, single_bit_constants                                              */

static int cmp_seq_f(const void *a, const void *b)
{
    const imm_t *x = a, *y = b;
    if (x->f != y->f) return x->f < y->f ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static int cmp_based(const void *a, const void *b)
{
    const based_t *x = a, *y = b;
    if (x->f != y->f) return x->f < y->f ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

/* dict semantics: one entry per field, the last value written wins */
static void dedupe_imms(R *r)
{
    imm_t *a = r->imms.p;
    size_t i, o = 0;
    if (!r->imms.n) return;
    qsort(a, r->imms.n, sizeof(imm_t), cmp_seq_f);
    for (i = 1; i < r->imms.n; i++) {
        if (a[i].f == a[o].f) a[o] = a[i];
        else a[++o] = a[i];
    }
    r->imms.n = o + 1;
}

static void dedupe_based(R *r)
{
    based_t *a = r->based.p;
    size_t i, o = 0;
    if (!r->based.n) return;
    qsort(a, r->based.n, sizeof(based_t), cmp_based);
    for (i = 1; i < r->based.n; i++) {
        if (a[i].f == a[o].f) a[o] = a[i];
        else a[++o] = a[i];
    }
    r->based.n = o + 1;
}

static const imm_t *imm_find(const R *r, i64 f)
{
    const imm_t *a = r->imms.p;
    size_t lo = 0, hi = r->imms.n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (a[m].f < f) lo = m + 1;
        else if (a[m].f > f) hi = m;
        else return &a[m];
    }
    return NULL;
}

static int based_has(const R *r, i64 f)
{
    const based_t *a = r->based.p;
    size_t lo = 0, hi = r->based.n;
    while (lo < hi) {
        size_t m = (lo + hi) / 2;
        if (a[m].f < f) lo = m + 1;
        else if (a[m].f > f) hi = m;
        else return 1;
    }
    return 0;
}

static void not_addresses(R *r)
{
    i64 f;
    size_t i;
    for (f = bm_next(&r->flag_args, 0); f >= 0; f = bm_next(&r->flag_args, f + 1))
        if (rel_has(r, f) && imm_find(r, f)) rel_del(r, f);
    for (i = 0; i < r->imms.n; i++) {
        const imm_t *m = (const imm_t *)r->imms.p + i;
        i64 t = (i64)m->v - r->base;
        if (!rel_has(r, m->f) || !in_code(r, t) || bm_get(&r->call_t, t) || !bm_get(&r->branch_t, t)) continue;
        if (prologue_at(r, t)) continue;
        rel_del(r, m->f);
    }
}

static void based_accesses(R *r)
{
    vec_t *absolute = &r->absolute, *proven = &r->proven; /* in R, freed by cleanup() if the walk fails */
    based_t *b = r->based.p;
    size_t i, n_ptr = 0, n_int = 0;
    int big;
    i64 f, hdr_end = (i64)r->base + r->pe.soh;

    for (f = bm_next(&r->rel, 0); f >= 0; f = bm_next(&r->rel, f + 1))
        if (!based_has(r, f)) *(u32 *)rg_vec_push(r, absolute, sizeof(u32)) = rel_get(r, f);
    if (absolute->n) qsort(absolute->p, absolute->n, sizeof(u32), cmp_u32);
    for (i = 0; i < r->based.n; i++) {
        b[i].verdict = -1;
        if (!rel_has(r, b[i].f)) continue;
        b[i].verdict = kind(r, b[i].irva, b[i].base, 0);
        if (b[i].verdict == K_PTR) { n_ptr++; *(u32 *)rg_vec_push(r, proven, sizeof(u32)) = rel_get(r, b[i].f); }
        else if (b[i].verdict == K_INT) n_int++;
    }
    if (proven->n) qsort(proven->p, proven->n, sizeof(u32), cmp_u32);
    big = n_ptr >= 8 && n_ptr * 20 >= n_ptr + n_int;
    for (i = 0; i < r->based.n; i++) {
        u32 disp;
        int k = b[i].verdict;
        if (k < 0) continue;
        disp = rel_get(r, b[i].f);
        if (k == K_UNK) {
            if ((i64)disp < hdr_end) k = K_INT;
            else if (bsearch_u32(absolute, disp)) {
                /* near_offset: bisect_left(proven, disp - 0x1000), then proven[i] <= disp + 0x1000 */
                const u32 *pv = proven->p;
                size_t lo = 0, hi = proven->n;
                i64 lim = (i64)disp - 0x1000;
                int near;
                while (lo < hi) {
                    size_t m = (lo + hi) / 2;
                    if ((i64)pv[m] < lim) lo = m + 1;
                    else hi = m;
                }
                near = lo < proven->n && (i64)pv[lo] <= (i64)disp + 0x1000;
                if (!near) k = K_INT;
            }
            if (k == K_UNK) {
                if (!big) k = K_INT;
                else k = K_PTR; /* sibling or default: a field offset either way */
            }
        }
        if (k == K_PTR) rel_del(r, b[i].f);
    }
    r->big_structs = big;
    rg_vec_free(absolute);
    rg_vec_free(proven);
}

static void single_bit_constants(R *r)
{
    vec_t *targets = &r->targets;
    i64 f;
    size_t i;
    for (f = bm_next(&r->rel, 0); f >= 0; f = bm_next(&r->rel, f + 1)) {
        u32 v = rel_get(r, f);
        if (!(imm_find(r, f) && (v & (v - 1)) == 0)) *(u32 *)rg_vec_push(r, targets, sizeof(u32)) = v;
    }
    if (targets->n) qsort(targets->p, targets->n, sizeof(u32), cmp_u32);
    for (i = 0; i < r->imms.n; i++) {
        const imm_t *m = (const imm_t *)r->imms.p + i;
        u32 v = m->v;
        if (!rel_has(r, m->f) || (v & (v - 1))) continue;
        if (bm_get(&r->flag_args, m->f)) rel_del(r, m->f);
        else if (v != r->base && !bsearch_u32(targets, v)) rel_del(r, m->f);
    }
    rg_vec_free(targets);
}

/* ------------------------------------------------------------------------------------------------ */
/* build                                                                                            */

static void build(R *r)
{
    size_t i;
    i64 lo = 0, hi = 0;
    int k;

    /* Image.code, and the range the code bitmaps cover: code plus the 16 bytes an instruction or a table
       starting in code may run past it */
    r->code = rg_xcalloc(r, (size_t)(r->pe.nsec + 1) * sizeof(range_t));
    for (k = 0; k < r->pe.nsec; k++) {
        const sect_t *s = &r->pe.sec[k];
        if (!(s->chars & 0x20000000)) continue;
        r->code[r->ncode].lo = s->va;
        r->code[r->ncode].hi = (i64)s->va + (s->vsize > s->rawsize ? s->vsize : s->rawsize);
        r->ncode++;
    }
    r->codem = rg_xcalloc(r, (size_t)(r->ncode + 1) * sizeof(range_t));
    if (r->ncode) {
        memcpy(r->codem, r->code, r->ncode * sizeof(range_t));
        qsort(r->codem, r->ncode, sizeof(range_t), range_cmp);
        r->ncodem = 1;
        for (k = 1; k < r->ncode; k++) {
            if (r->codem[k].lo <= r->codem[r->ncodem - 1].hi) {
                if (r->codem[k].hi > r->codem[r->ncodem - 1].hi) r->codem[r->ncodem - 1].hi = r->codem[k].hi;
            } else r->codem[r->ncodem++] = r->codem[k];
        }
        lo = r->codem[0].lo;
        hi = r->codem[r->ncodem - 1].hi + 16;
        if (lo > (i64)r->size) lo = r->size;
        if (hi > (i64)r->size) hi = r->size;
        if (hi < lo) hi = lo;
    }
    bm_init(r, &r->cov1, lo, hi);
    bm_init(r, &r->cov2, lo, hi);
    bm_init(r, &r->starts, lo, hi);
    bm_init(r, &r->data_refs, lo, hi);
    bm_init(r, &r->rejected, lo, hi);
    bm_init(r, &r->lsdas, lo, hi);
    bm_init(r, &r->call_t, lo, hi);
    bm_init(r, &r->branch_t, lo, hi);
    bm_init(r, &r->flag_args, lo, hi);
    bm_init(r, &r->rel, 0, r->size);
    r->dcache = rg_xcalloc(r, DCACHE * sizeof(cins_t));

    rva_structures(r);
    add_root(r, r->pe.entry);
    if (r->pe.has_tls) {
        i64 cb = r->pe.tls_callbacks;
        while (cb && in_image(r, cb) && DW(r, cb - r->base)) {
            add_root(r, (i64)DW(r, cb - r->base) - r->base);
            cb += 4;
        }
    }
    scan_data(r);
    for (;;) {
        size_t before = r->nstarts;
        for (i = 0; i < r->found.n; i++) {
            i64 t = (i64)DW(r, ((i64 *)r->found.p)[i]) - r->base;
            if (in_code(r, t) && !bm_get(&r->starts, t)) spec_add(r, t);
        }
        take_speculative(r);
        run(r);
        data_in_code(r);
        for (i = 0; i < r->newv.n; i++) {
            i64 t = (i64)((u32 *)r->newv.p)[i] - r->base;
            if (in_code(r, t) && !bm_get(&r->starts, t)) spec_add(r, t);
        }
        take_speculative(r);
        run(r);
        gap_functions(r);
        take_speculative(r);
        run(r);
        if (r->nstarts == before) break;
    }
    data_in_code(r);
    for (i = 0; i < r->found.n; i++) {
        i64 rva = ((i64 *)r->found.p)[i];
        u32 v = DW(r, rva);
        i64 t = (i64)v - r->base;
        if (in_code(r, t) && !bm_get(&r->starts, t) && COV(r, t) != 2 && !bm_get(&r->lsdas, t)) continue;
        if (rel_has(r, rva)) continue;
        rel_set(r, rva, v);
    }
    dedupe_imms(r);
    dedupe_based(r);
    not_addresses(r);
    based_accesses(r);
    single_bit_constants(r);
}

/* ------------------------------------------------------------------------------------------------ */
/* reloc_blocks + write_sidecar                                                                     */

static void put32(u8 *p, u32 v) { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24); }

static void write_sidecar(R *r, const char *out)
{
    size_t n = 20, count = 0, pages = 0;
    u8 *buf;
    i64 f, last = -1;
    char tmp[4096];
    FILE *o;

    /* reloc_blocks: one block per 4 KB page, HIGHLOW entries, padded to an even count */
    for (f = bm_next(&r->rel, 0); f >= 0; f = bm_next(&r->rel, f + 1)) {
        if ((f & ~(i64)0xfff) != last) { pages++; last = f & ~(i64)0xfff; }
        count++;
    }
    buf = r->outbuf = rg_xcalloc(r, 20 + pages * 8 + (count + pages) * 2);
    f = bm_next(&r->rel, 0);
    while (f >= 0) {
        i64 page = f & ~(i64)0xfff;
        size_t hdr = n, ne = 0;
        n += 8;
        while (f >= 0 && (f & ~(i64)0xfff) == page) {
            buf[n] = (u8)(f & 0xff);
            buf[n + 1] = (u8)(0x30 | ((f >> 8) & 0x0f));
            n += 2;
            ne++;
            f = bm_next(&r->rel, f + 1);
        }
        if (ne & 1) { buf[n] = buf[n + 1] = 0; n += 2; ne++; }
        put32(buf + hdr, (u32)page);
        put32(buf + hdr + 4, (u32)(8 + 2 * ne));
    }
    memcpy(buf, "SGRL", 4);
    put32(buf + 4, r->pe.timestamp);
    put32(buf + 8, r->size);
    put32(buf + 12, r->base);
    put32(buf + 16, (u32)(n - 20));
    g_last_count = count;

    if (snprintf(tmp, sizeof(tmp), "%s.tmp", out) >= (int)sizeof(tmp)) rg_fail(r, "output path too long");
    if (!(o = fopen(tmp, "wb"))) rg_fail(r, "can't create %s", tmp);
    if (fwrite(buf, 1, n, o) != n) { fclose(o); remove(tmp); rg_fail(r, "short write to %s", tmp); }
    if (fclose(o)) { remove(tmp); rg_fail(r, "can't write %s", tmp); }
    remove(out);
    if (rename(tmp, out)) { remove(tmp); rg_fail(r, "can't rename %s to %s", tmp, out); }
}

/* ------------------------------------------------------------------------------------------------ */
/* API                                                                                              */

static void cleanup(R *r)
{
    bm_t *bms[] = {&r->cov1, &r->cov2, &r->starts, &r->data_refs, &r->rejected, &r->lsdas, &r->call_t, &r->branch_t,
                   &r->flag_args, &r->rel, &r->tables};
    size_t i;
    relocgen_debug_oob = r->oob;
    for (i = 0; i < sizeof(bms) / sizeof(bms[0]); i++) rg_free(bms[i]->w);
    rg_hm_free(&r->relv);
    rg_vec_free(&r->queue);
    rg_vec_free(&r->spec);
    rg_vec_free(&r->found);
    rg_vec_free(&r->newv);
    rg_vec_free(&r->imms);
    rg_vec_free(&r->based);
    rg_vec_free(&r->skipv);
    rg_vec_free(&r->absolute);
    rg_vec_free(&r->proven);
    rg_vec_free(&r->targets);
    rg_free(r->code);
    rg_free(r->codem);
    rg_free(r->dcache);
    rg_free(r->mem);
    rg_free(r->outbuf);
    if (r->insn) cs_free(r->insn, 1);
    if (r->insn2) cs_free(r->insn2, 1);
    if (r->cs) cs_close(&r->cs);
    rg_pe_close(&r->pe);
}

int relocgen_sidecar_file(const char *exe_path, const char *out_path, int force, char *err, size_t errcap)
{
    R *r;
    volatile int ret = -1;
    char dummy[8];

    g_cur = g_peak = g_last_count = 0;
    if (!err || !errcap) { err = dummy; errcap = sizeof(dummy); }
    err[0] = 0;
    r = rg_calloc(sizeof(R));
    if (!r) { snprintf(err, errcap, "out of memory"); return -1; }
    r->err = err;
    r->errcap = errcap;
    if (setjmp(r->jb)) {
        ret = -1;
        goto done;
    }
    rg_pe_open(r, exe_path, 1);
    if (r->pe.machine != 0x14c) { ret = 0; goto done; }
    if (r->pe.magic == 0x20b) rg_fail(r, "%s: i386 machine with a PE32+ optional header", exe_path);
    if (!force && !(r->pe.characteristics & 1) && r->pe.dsz[5]) { ret = 0; goto done; }
    if (!r->pe.size) rg_fail(r, "%s: SizeOfImage is 0", exe_path);
    if (r->pe.size > RELOCGEN_MAX_IMAGE) rg_fail(r, "%s: SizeOfImage %#x too large", exe_path, r->pe.size);
    r->base = r->pe.base;
    r->size = r->pe.size;
    rg_pe_load_image(r);
    if (cs_open(CS_ARCH_X86, CS_MODE_32, &r->cs) != CS_ERR_OK) rg_fail(r, "capstone: cs_open failed");
    cs_option(r->cs, CS_OPT_DETAIL, CS_OPT_ON);
    if (!(r->insn = cs_malloc(r->cs)) || !(r->insn2 = cs_malloc(r->cs))) rg_fail(r, "capstone: out of memory");
    build(r);
    write_sidecar(r, out_path);
    ret = 1;
done:
    cleanup(r);
    rg_free(r);
    relocgen_debug_live = g_cur;
    return ret;
}

int relocgen_sidecar(const char *exe_path, const char *out_dir, char *err, size_t errcap)
{
    char name[32], path[4096];
    size_t l;
    int k = relocgen_sidecar_name(exe_path, name, sizeof(name));
    if (k < 0) {
        if (err && errcap) snprintf(err, errcap, "%s: not a readable PE", exe_path);
        return -1;
    }
    if (k == 0) return 0;
    l = strlen(out_dir);
    if (snprintf(path, sizeof(path), "%s%s%s", out_dir, (l && (out_dir[l - 1] == '/' || out_dir[l - 1] == '\\')) ? "" : "/",
                 name) >= (int)sizeof(path)) {
        if (err && errcap) snprintf(err, errcap, "output path too long");
        return -1;
    }
    return relocgen_sidecar_file(exe_path, path, 0, err, errcap);
}

int relocgen_sidecar_name(const char *exe_path, char *buf, size_t cap)
{
    R *r;
    volatile int ret = -1;
    char err[8];
    if (buf && cap) buf[0] = 0;
    r = rg_calloc(sizeof(R));
    if (!r) return -1;
    r->err = err;
    r->errcap = sizeof(err);
    if (setjmp(r->jb)) goto done;
    rg_pe_open(r, exe_path, 0);
    if (buf && cap) snprintf(buf, cap, "%08x-%08x.sgreloc", r->pe.timestamp, r->pe.size);
    ret = r->pe.machine == 0x14c && r->pe.magic != 0x20b && ((r->pe.characteristics & 1) || !r->pe.dsz[5]);
done:
    rg_pe_close(&r->pe);
    rg_free(r);
    return ret;
}
