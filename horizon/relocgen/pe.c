/* pe.c: the parts of pefile 2024.8.26 that relocgen.py depends on, with pefile's own quirks (section order,
 * header length, rva -> file offset adjustments, the import directory's sanity limits), so that the imports,
 * skip ranges and TLS callbacks come out the same. Reads the file with fseek/fread, never whole. */
#include "pe.h"

#include <stdlib.h>
#include <string.h>

#define MAX_SECTIONS 0x800
#define MAX_IMPORT_SYMBOLS 0x2000
#define MAX_IMPORT_NAME_LENGTH 0x200
#define MAX_DLL_LENGTH 0x200

static u16 g16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 g32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

/* file bytes [off, off + len), clipped to the file; returns how many */
static i64 rd(pe_t *pe, i64 off, i64 len, u8 *out)
{
    size_t n;
    if (off < 0 || off >= pe->flen || len <= 0) return 0;
    if (len > pe->flen - off) len = pe->flen - off;
    if (fseek(pe->f, (long)off, SEEK_SET)) return 0;
    n = fread(out, 1, (size_t)len, pe->f);
    return (i64)n;
}

/* ---- pefile section geometry ---- */

static i64 adj_sa(const pe_t *pe, i64 val)
{
    i64 sa = pe->salign;
    if (sa < 0x1000) sa = pe->falign;
    if (sa && val % sa) return sa * (val / sa);
    return val;
}

static i64 ptr_adj(const pe_t *pe, const sect_t *s)
{
    i64 p = s->rawptr & ~(u32)0x1ff;
    if (pe->salign < 0x1000 && s->rawptr == s->va) p = s->va;
    return p;
}

static int sec_contains(const pe_t *pe, sect_t *s, i64 rva)
{
    if (!s->cached) {
        i64 vadj = adj_sa(pe, s->va), size;
        if (pe->flen - ptr_adj(pe, s) < (i64)s->rawsize) size = s->vsize;
        else size = s->rawsize > s->vsize ? s->rawsize : s->vsize;
        if (s->has_next && s->next_va > s->va && vadj + size > (i64)s->next_va) size = (i64)s->next_va - vadj;
        s->min_addr = vadj;
        s->max_addr = vadj + size;
        s->cached = 1;
    }
    return s->min_addr <= rva && rva < s->max_addr;
}

static int sec_by_rva(pe_t *pe, i64 rva)
{
    int i;
    if (pe->lastsec >= 0 && sec_contains(pe, &pe->sec[pe->lastsec], rva)) return pe->lastsec;
    for (i = 0; i < pe->nsec; i++)
        if (sec_contains(pe, &pe->sec[i], rva)) { pe->lastsec = i; return i; }
    return -1;
}

static i64 sec_get(pe_t *pe, const sect_t *s, i64 rva, i64 len, u8 *out)
{
    i64 off = rva - adj_sa(pe, s->va) + ptr_adj(pe, s), end = off + len, lim = (i64)s->rawptr + s->rawsize;
    if (end > lim) end = lim;
    if (end <= off) return 0;
    return rd(pe, off, end - off, out);
}

/* PE.get_data(rva, len): bytes read, or -1 for PEFormatError */
static i64 get_data(pe_t *pe, i64 rva, i64 len, u8 *out)
{
    int k = sec_by_rva(pe, rva);
    if (k < 0) {
        if (rva < pe->hdrlen) {
            i64 end = rva + len < pe->hdrlen ? rva + len : pe->hdrlen;
            return rd(pe, rva, end - rva, out);
        }
        if (rva < pe->flen) return rd(pe, rva, len, out);
        return -1;
    }
    return sec_get(pe, &pe->sec[k], rva, len, out);
}

/* PE.get_string_at_rva: bytes up to the first NUL */
static i64 get_string(pe_t *pe, i64 rva, i64 max, u8 *out)
{
    int k = sec_by_rva(pe, rva);
    i64 n, i;
    n = k < 0 ? rd(pe, rva, max, out) : sec_get(pe, &pe->sec[k], rva, max, out);
    for (i = 0; i < n; i++)
        if (!out[i]) return i;
    return n;
}

static i64 get_offset_from_rva(pe_t *pe, i64 rva)
{
    int k = sec_by_rva(pe, rva);
    if (k < 0) return rva; /* get_data succeeded on this rva, so rva < len(data) */
    return rva - adj_sa(pe, pe->sec[k].va) + ptr_adj(pe, &pe->sec[k]);
}

/* ---- names ---- */

static int is_alnum(u8 c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); }

static int valid_function_name(const u8 *s, i64 n)
{
    i64 i;
    for (i = 0; i < n; i++)
        if (!is_alnum(s[i]) && !strchr("._?@$()<>", s[i])) return 0;
    return 1;
}

static int valid_dos_filename(const u8 *s, i64 n)
{
    i64 i;
    for (i = 0; i < n; i++)
        if (!is_alnum(s[i]) && !strchr("!#$%&'()-@^_`{}~+,.;=[]:\\/", s[i])) return 0;
    return 1;
}

/* relocgen.py FLAG_ARGS: 0-based argument indexes that are flags/sizes */
static const struct { const char *name; u16 mask; } FLAG_ARGS[] = {
#define B(x) (1u << (x))
    {"CreateWindowExA", B(0) | B(3)}, {"CreateWindowExW", B(0) | B(3)}, {"AdjustWindowRect", B(1)},
    {"AdjustWindowRectEx", B(1) | B(3)}, {"SetWindowLongA", B(1)}, {"SetWindowLongW", B(1)}, {"SetWindowPos", B(6)},
    {"ShowWindow", B(1)}, {"MessageBoxA", B(3)}, {"MessageBoxW", B(3)}, {"CreateFileA", B(1) | B(2) | B(4) | B(5)},
    {"CreateFileW", B(1) | B(2) | B(4) | B(5)}, {"VirtualAlloc", B(1) | B(2) | B(3)}, {"HeapAlloc", B(1) | B(2)},
    {"HeapCreate", B(0) | B(1) | B(2)}, {"GlobalAlloc", B(0) | B(1)}, {"LocalAlloc", B(0) | B(1)},
    {"SetFilePointer", B(1) | B(3)}, {"ReadFile", B(2)}, {"WriteFile", B(2)}, {"GetSystemMetrics", B(0)},
    {"MultiByteToWideChar", B(0) | B(1) | B(3) | B(5)}, {"WideCharToMultiByte", B(0) | B(1) | B(3) | B(5)},
    {"CreateThread", B(1) | B(4)}, {"WaitForSingleObject", B(1)}, {"Sleep", B(0)}, {"SetTimer", B(1) | B(2)},
    {"PeekMessageA", B(2) | B(3) | B(4)}, {"PeekMessageW", B(2) | B(3) | B(4)}, {"SendMessageA", B(1)},
    {"SendMessageW", B(1)}, {"PostMessageA", B(1)}, {"PostMessageW", B(1)}, {"LoadImageA", B(2) | B(3) | B(4) | B(5)},
    {"LoadImageW", B(2) | B(3) | B(4) | B(5)}, {"CreateFontA", 0x1fff}, {"CreateFontW", 0x1fff},
    {"ChangeDisplaySettingsA", B(1)}, {"timeSetEvent", B(0) | B(1) | B(4)}, {"SetWindowLongPtrA", B(1)},
    {"memset", B(1) | B(2)}, {"memcpy", B(2)}, {"memmove", B(2)}, {"memcmp", B(2)}, {"malloc", B(0)},
    {"calloc", B(0) | B(1)}, {"realloc", B(1)}, {"strncpy", B(2)}, {"strncmp", B(2)}, {"strncat", B(2)},
    {"fread", B(1) | B(2)}, {"fwrite", B(1) | B(2)}, {"qsort", B(1) | B(2)}, {"_snprintf", B(1)},
    {"operator new", B(0)}, {"_Znwj", B(0)}, {"_Znaj", B(0)},
#undef B
};

static u16 flag_mask(const u8 *name, i64 n)
{
    size_t i;
    for (i = 0; i < sizeof(FLAG_ARGS) / sizeof(FLAG_ARGS[0]); i++)
        if ((i64)strlen(FLAG_ARGS[i].name) == n && !memcmp(FLAG_ARGS[i].name, name, (size_t)n)) return FLAG_ARGS[i].mask;
    return 0;
}

/* ---- import directory ---- */

typedef struct { i64 name_len; i64 hnt; u64 address; u16 mask; int named; } imp_t;

/* PE.get_import_table: the thunk values (None and [] both come back empty) */
static void get_import_table(R *r, i64 rva, i64 max_len, vec_t *tab)
{
    pe_t *pe = &r->pe;
    i64 start = rva;
    int repeated = 0, have = 0;
    u32 mn = 0, mx = 0;
    hm_t set = {0};
    tab->n = 0;
    while (rva) {
        u8 b[4];
        u32 aod;
        if (rva >= start + max_len) break;
        if (pe->total_import_symbols > MAX_IMPORT_SYMBOLS) break;
        pe->total_import_symbols++;
        if (repeated >= 15) { tab->n = 0; break; }
        if (have && (i64)mx - mn > 128 * (1 << 20)) { tab->n = 0; break; }
        if (get_data(pe, rva, 4, b) != 4) { tab->n = 0; break; }
        aod = g32(b);
        if (aod >= start && aod <= rva) break;
        if (aod) {
            if (aod & 0x80000000u) {
                if ((aod & 0x7fffffff) > 0xffff) { tab->n = 0; break; }
            } else {
                if (rg_hm_get(&set, aod, NULL)) repeated++;
                rg_hm_put(r, &set, aod, 0);
                if (!have || aod < mn) mn = aod;
                if (!have || aod > mx) mx = aod;
                have = 1;
            }
        }
        if (!aod) break;
        rva += 4;
        *(u32 *)rg_vec_push(r, tab, sizeof(u32)) = aod;
    }
    rg_hm_free(&set);
}

/* PE.parse_imports: 1 with the symbols in out, 0 if it raised */
static int parse_imports(R *r, u32 oft, u32 ft, i64 max_len, vec_t *ilt, vec_t *iat, vec_t *out)
{
    pe_t *pe = &r->pe;
    vec_t *table;
    size_t idx;
    int num_invalid = 0;
    u8 name[MAX_IMPORT_NAME_LENGTH];
    out->n = 0;
    get_import_table(r, oft, max_len, ilt);
    get_import_table(r, ft, max_len, iat);
    if (!ilt->n && !iat->n) return 1;
    table = ilt->n ? ilt : iat;
    for (idx = 0; idx < table->n; idx++) {
        u32 aod = ((u32 *)table->p)[idx];
        int by_ord = 0, has_name = 0, invalid = 0;
        u32 ord = 0;
        i64 nlen = 0, hnt = 0;
        imp_t *m;
        if (aod & 0x80000000u) {
            by_ord = 1;
            ord = aod & 0xffff;
        } else {
            u8 h[2];
            hnt = aod & 0x7fffffff;
            if (get_data(pe, hnt, 2, h) >= 0) {
                nlen = get_string(pe, (i64)aod + 2, MAX_IMPORT_NAME_LENGTH, name);
                has_name = 1;
                if (!valid_function_name(name, nlen)) invalid = 1;
            }
        }
        if (!by_ord && !has_name) return 0; /* "Invalid entries, aborting parsing." */
        if (invalid) {
            if (num_invalid > 1000 && (size_t)num_invalid == idx) return 0;
            num_invalid++;
            continue;
        }
        if (by_ord ? ord == 0 : nlen == 0) continue;
        m = rg_vec_push(r, out, sizeof(imp_t));
        m->named = !by_ord;
        m->name_len = nlen;
        m->hnt = by_ord ? 0 : hnt;
        m->address = (u64)ft + pe->base + (u64)idx * 4;
        m->mask = by_ord ? 0 : flag_mask(name, nlen);
    }
    return 1;
}

static void skip(R *r, i64 a, i64 b)
{
    range_t *x = rg_vec_push(r, &r->pe.impskip, sizeof(range_t));
    x->lo = a;
    x->hi = b;
}

static int cmp_imp(const void *a, const void *b)
{
    const impmap_t *x = a, *y = b;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return x->seq < y->seq ? -1 : x->seq > y->seq;
}

static void parse_import_directory(R *r)
{
    pe_t *pe = &r->pe;
    i64 rva = pe->dva[1];
    int error_count = 0;
    u32 seq = 0;
    vec_t ilt = {0}, iat = {0}, syms = {0};
    u8 dll[MAX_DLL_LENGTH];

    for (;;) {
        u8 d[20];
        u32 oft, ft, name;
        i64 file_offset, max_len, dlen, n;
        size_t i;
        int ok, k;
        n = get_data(pe, rva, 20, d);
        if (n < 20) break;
        for (k = 0; k < 20 && !d[k]; k++) {}
        if (k == 20) break;
        oft = g32(d);
        name = g32(d + 12);
        ft = g32(d + 16);
        file_offset = get_offset_from_rva(pe, rva);
        rva += 20;
        max_len = pe->flen - file_offset;
        if (rva > (i64)oft || rva > (i64)ft) max_len = (rva - oft > rva - ft) ? rva - oft : rva - ft;
        ok = parse_imports(r, oft, ft, max_len, &ilt, &iat, &syms);
        if (!ok) syms.n = 0;
        if (error_count > 5) break;
        if (!syms.n) { error_count++; continue; }
        dlen = get_string(pe, name, MAX_DLL_LENGTH, dll);
        if (!valid_dos_filename(dll, dlen)) dlen = 9; /* "*invalid*" */
        if (!dlen) continue;
        /* rva_structures: thunk arrays, hint/name entries, dll name */
        if (oft) skip(r, oft, (i64)oft + 4 * ((i64)syms.n + 1));
        if (ft) skip(r, ft, (i64)ft + 4 * ((i64)syms.n + 1));
        for (i = 0; i < syms.n; i++) {
            imp_t *m = (imp_t *)syms.p + i;
            if (m->named && m->hnt) skip(r, m->hnt, m->hnt + 2 + m->name_len + 2);
            if (m->named && m->address <= 0xffffffffu) {
                impmap_t *e = rg_vec_push(r, &pe->impmap, sizeof(impmap_t));
                e->addr = (u32)m->address;
                e->mask = m->mask;
                e->seq = seq++;
            }
        }
        skip(r, name, (i64)name + dlen + 1);
    }
    rg_vec_free(&ilt);
    rg_vec_free(&iat);
    rg_vec_free(&syms);
    /* dict: the last import written at an address wins */
    if (pe->impmap.n) {
        impmap_t *a = pe->impmap.p;
        size_t i, o = 0;
        qsort(a, pe->impmap.n, sizeof(impmap_t), cmp_imp);
        for (i = 1; i < pe->impmap.n; i++) {
            if (a[i].addr == a[o].addr) a[o] = a[i];
            else a[++o] = a[i];
        }
        pe->impmap.n = o + 1;
    }
}

/* ---- headers ---- */

void rg_pe_open(R *r, const char *path, int full)
{
    pe_t *pe = &r->pe;
    u8 b[0x200 + 128];
    u32 lfanew, nt, opt_off, sec_off, nrva, i, ndirs = 0;
    u16 sizeopt;
    i64 n, off, after, lowest = 0;
    int have_lowest = 0;

    pe->lastsec = -1;
    if (!(pe->f = fopen(path, "rb"))) rg_fail(r, "can't open %s", path);
    if (fseek(pe->f, 0, SEEK_END)) rg_fail(r, "can't seek %s", path);
    pe->flen = ftell(pe->f);
    if (pe->flen <= 0) rg_fail(r, "%s: the file is empty", path);

    if (rd(pe, 0, 64, b) != 64) rg_fail(r, "%s: unable to read the DOS header", path);
    if (g16(b) == 0x4d5a) rg_fail(r, "%s: probably a ZM executable (not a PE file)", path);
    if (g16(b) != 0x5a4d) rg_fail(r, "%s: DOS header magic not found", path);
    lfanew = g32(b + 0x3c);
    if ((i64)lfanew > pe->flen) rg_fail(r, "%s: invalid e_lfanew value", path);
    nt = lfanew;
    if (rd(pe, nt, 4, b) != 4 || !g32(b)) rg_fail(r, "%s: NT headers not found", path);
    if (g32(b) != 0x4550) rg_fail(r, "%s: invalid NT headers signature", path);
    if (rd(pe, (i64)nt + 4, 20, b) != 20) rg_fail(r, "%s: file header missing", path);
    pe->machine = g16(b);
    pe->nsections = g16(b + 2);
    pe->timestamp = g32(b + 4);
    sizeopt = g16(b + 16);
    pe->characteristics = g16(b + 18);
    opt_off = nt + 24;
    sec_off = opt_off + sizeopt;
    memset(b, 0, sizeof(b));
    n = rd(pe, opt_off, 0x200, b);
    if (n < 69) rg_fail(r, "%s: no optional header found", path);
    pe->magic = g16(b);
    pe->entry = g32(b + 16);
    pe->base = g32(b + 28);
    pe->salign = g32(b + 32);
    pe->falign = g32(b + 36);
    pe->size = g32(b + 56);
    pe->soh = g32(b + 60);
    nrva = g32(b + 92);
    if (pe->magic == 0x20b) return; /* PE32+: never an i386 image relocgen handles */

    /* data directories, right after the 96-byte PE32 optional header whatever SizeOfOptionalHeader says */
    off = (i64)opt_off + 96;
    for (i = 0; i < (nrva & 0x7fffffff) && i < 16; i++) {
        u8 e[8] = {0};
        if (pe->flen - off == 0) break;
        rd(pe, off, 8, e);
        pe->dva[i] = g32(e);
        pe->dsz[i] = g32(e + 4);
        off += 8;
        ndirs++;
    }
    if (!full || pe->machine != 0x14c) return;

    /* sections */
    pe->sec = rg_xcalloc(r, (size_t)(pe->nsections < MAX_SECTIONS ? pe->nsections : MAX_SECTIONS) * sizeof(sect_t) + 1);
    for (i = 0; i < pe->nsections; i++) {
        u8 h[40];
        sect_t s;
        int errs = 0, k;
        i64 so = (i64)sec_off + 40 * (i64)i;
        if (i >= MAX_SECTIONS) break;
        n = rd(pe, so, 40, h);
        if (n == 40) {
            for (k = 0; k < 40 && !h[k]; k++) {}
            if (k == 40) break;
        }
        if (n == 0) break;
        if (n < 40) rg_fail(r, "%s: section header %u truncated", path, i);
        memset(&s, 0, sizeof(s));
        memcpy(s.name, h, 8);
        s.vsize = g32(h + 8);
        s.va = g32(h + 12);
        s.rawsize = g32(h + 16);
        s.rawptr = g32(h + 20);
        s.chars = g32(h + 36);
        if ((i64)s.rawsize + s.rawptr > pe->flen) errs++;
        if ((i64)(s.rawptr & ~(u32)0x1ff) > pe->flen) errs++;
        if (s.vsize > 0x10000000) errs++;
        if (adj_sa(pe, s.va) > 0x10000000) errs++;
        if (pe->falign && s.rawptr % pe->falign) errs++;
        if (errs >= 3) break;
        pe->sec[pe->nsec++] = s;
    }
    /* stable sort by VirtualAddress */
    for (i = 1; i < (u32)pe->nsec; i++) {
        sect_t t = pe->sec[i];
        int j = (int)i - 1;
        while (j >= 0 && pe->sec[j].va > t.va) { pe->sec[j + 1] = pe->sec[j]; j--; }
        pe->sec[j + 1] = t;
    }
    for (i = 0; i + 1 < (u32)pe->nsec; i++) {
        pe->sec[i].has_next = 1;
        pe->sec[i].next_va = pe->sec[i + 1].va;
    }
    after = (pe->nsections > 0 && pe->nsec > 0) ? (i64)sec_off + 40 * (i64)pe->nsections : (i64)sec_off;
    for (i = 0; i < (u32)pe->nsec; i++) {
        if (pe->sec[i].rawptr > 0) {
            i64 p = pe->sec[i].rawptr & ~(u32)0x1ff;
            if (!have_lowest || p < lowest) lowest = p;
            have_lowest = 1;
        }
    }
    pe->hdrlen = (!have_lowest || !lowest || lowest < after) ? after : lowest;
    if (pe->hdrlen > pe->flen) pe->hdrlen = pe->flen;
    sec_by_rva(pe, pe->entry); /* pefile looks the entry point up once, which primes its section cache */

    /* parse_data_directories: import first; TLS is reached only with at least 10 directories */
    if (ndirs > 1 && pe->dva[1]) parse_import_directory(r);
    if (ndirs > 9 && pe->dva[9]) {
        u8 t[24];
        if (get_data(pe, pe->dva[9], 24, t) == 24) {
            pe->has_tls = 1;
            pe->tls_callbacks = g32(t + 12);
        }
    }
}

void rg_pe_load_image(R *r)
{
    pe_t *pe = &r->pe;
    int k;
    r->mem = rg_xcalloc(r, r->size);
    rd(pe, 0, pe->soh < r->size ? pe->soh : r->size, r->mem);
    for (k = 0; k < pe->nsec; k++) {
        const sect_t *s = &pe->sec[k];
        u32 l = s->vsize ? s->vsize : s->rawsize;
        if (s->rawsize < l) l = s->rawsize;
        if (s->va >= r->size) continue;
        if ((i64)l > (i64)r->size - s->va) l = r->size - s->va;
        rd(pe, s->rawptr, l, r->mem + s->va);
    }
}

void rg_pe_close(pe_t *pe)
{
    if (pe->f) fclose(pe->f);
    pe->f = NULL;
    rg_free(pe->sec);
    pe->sec = NULL;
    rg_vec_free(&pe->impmap);
    rg_vec_free(&pe->impskip);
}
