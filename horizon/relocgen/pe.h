/* pe.h: internal to relocgen. The analysis state and the PE reader, which follows pefile 2024.8.26 (the parts
 * relocgen.py relies on: headers, sections, import directory, TLS) so both tools see the same imports. */
#ifndef RELOCGEN_PE_H
#define RELOCGEN_PE_H

#include <capstone/capstone.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stddef.h>

typedef int64_t i64;
typedef uint64_t u64;
typedef uint32_t u32;
typedef uint16_t u16;
typedef uint8_t u8;

#ifndef RELOCGEN_MAX_IMAGE
#define RELOCGEN_MAX_IMAGE (1024u << 20) /* SizeOfImage above this is refused (the image is held in memory) */
#endif
#define DCACHE 4096                       /* decoded-instruction cache of the register walk (entries, power of 2) */

typedef struct { i64 lo, hi; } range_t;
typedef struct { void *p; size_t n, cap; } vec_t;
typedef struct { u64 *w; i64 lo, hi; } bm_t;
typedef struct { u64 k; u32 v; } hm_ent;
typedef struct { hm_ent *e; size_t cap, used, n; } hm_t;

typedef struct {
    u8 name[8];
    u32 vsize, va, rawsize, rawptr, chars;
    /* pefile SectionStructure.contains_rva, computed on first use */
    int cached;
    i64 min_addr, max_addr;
    int has_next;
    u32 next_va;
} sect_t;

typedef struct { u32 addr; u16 mask; u32 seq; } impmap_t; /* IAT slot VA -> FLAG_ARGS bits of the named import */

typedef struct {
    FILE *f;
    i64 flen;
    u16 machine, nsections, characteristics, magic;
    u32 timestamp, entry, base, salign, falign, size, soh;
    u32 dva[16], dsz[16];
    sect_t *sec;
    int nsec;
    i64 hdrlen;   /* pefile PE.header length */
    int lastsec;  /* pefile _get_section_by_rva_last_used */
    int total_import_symbols;
    vec_t impmap;  /* impmap_t, sorted by addr */
    vec_t impskip; /* range_t: what rva_structures skips for the import directory */
    int has_tls;
    u32 tls_callbacks;
} pe_t;

typedef struct { i64 f; u32 v; size_t seq; } imm_t;
typedef struct { i64 f; i64 irva; unsigned base; size_t seq; int verdict; } based_t;

typedef struct { u8 type, size; u16 reg, base, index; int scale; i64 val; } cop_t;
typedef struct {
    int valid;
    i64 rva;
    u16 id;
    u8 size, is_call, nops, nwr;
    u16 wr[64];
    cop_t ops[8];
} cins_t;

typedef struct R {
    jmp_buf jb;
    char *err;
    size_t errcap;
    pe_t pe;
    u32 base, size;
    u8 *mem;
    range_t *code, *codem; /* Image.code (section order), and merged/sorted for in_code */
    int ncode, ncodem;
    csh cs;
    cs_insn *insn, *insn2;
    /* Disasm */
    bm_t cov1, cov2, starts, data_refs, rejected, lsdas, call_t, branch_t, flag_args;
    bm_t rel, tables;
    hm_t relv;
    size_t nstarts;
    vec_t queue, spec, found, newv, imms, based, skipv, absolute, proven, targets;
    u32 gen, mask_gen[X86_REG_ENDING], mask_v[X86_REG_ENDING];
    i64 pending[13];
    int pending_ok[13];
    i64 pushes[16];
    size_t npushes;
    cins_t *dcache;
    int big_structs;
    size_t oob;
    u8 *outbuf;
} R;

void rg_fail(R *r, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((noreturn, format(printf, 2, 3)))
#endif
    ;
void *rg_malloc(size_t n);
void *rg_calloc(size_t n);
void *rg_realloc(void *q, size_t n);
void rg_free(void *q);
void *rg_xcalloc(R *r, size_t n);
void *rg_vec_push(R *r, vec_t *v, size_t esz);
void rg_vec_free(vec_t *v);
int rg_hm_get(const hm_t *h, u64 k, u32 *v);
void rg_hm_put(R *r, hm_t *h, u64 k, u32 v);
void rg_hm_free(hm_t *h);

/* pe.c */
void rg_pe_open(R *r, const char *path, int full); /* full: also sections, imports, TLS */
void rg_pe_load_image(R *r);                        /* r->mem: headers and sections at their RVAs */
void rg_pe_close(pe_t *pe);

#endif
