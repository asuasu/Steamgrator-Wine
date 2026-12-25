/* iconv for the Horizon GStreamer build (gst/build.sh): newlib ships <iconv.h> but no implementation,
 * and GLib requires one (g_convert; GStreamer converts ID3/ASF tag text with it).
 *
 * Unicode encodings and the single-byte sets tags use: UTF-8, UTF-16 (BOM, default big endian),
 * UTF-16LE/BE, UCS-2(LE/BE), UTF-32/UCS-4 (BOM) and LE/BE, ASCII/US-ASCII/ANSI_X3.4-1968,
 * ISO-8859-1/LATIN1, ISO-8859-15, WINDOWS-1252/CP1252. Names are matched case-insensitively,
 * ignoring '-' and '_'; "//TRANSLIT" and "//IGNORE" suffixes are accepted (IGNORE skips characters
 * the target can't hold; otherwise they give EILSEQ, as glibc does). */
#include <errno.h>
#include <iconv.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

enum enc { E_UTF8, E_UTF16, E_UTF16LE, E_UTF16BE, E_UTF32, E_UTF32LE, E_UTF32BE, E_ASCII, E_LATIN1,
           E_LATIN9, E_CP1252 };

struct conv
{
    enum enc from, to;
    int ignore;
    int in_bom_done;  /* UTF-16/UTF-32 input: BOM seen or default chosen */
    int in_le;
    int out_bom_done; /* UTF-16/UTF-32 output: BOM written */
};

static int name_eq( const char *a, const char *b )
{
    for (;;)
    {
        while (*a == '-' || *a == '_') a++;
        while (*b == '-' || *b == '_') b++;
        if (!*a || (a[0] == '/' && a[1] == '/')) return !*b;
        if (!*b) return 0;
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb) return 0;
        a++, b++;
    }
}

static int parse( const char *name, enum enc *e )
{
    static const struct { const char *name; enum enc e; } names[] =
    {
        { "UTF8", E_UTF8 }, { "UTF16", E_UTF16 }, { "UTF16LE", E_UTF16LE }, { "UTF16BE", E_UTF16BE },
        { "UCS2", E_UTF16 }, { "UCS2LE", E_UTF16LE }, { "UCS2BE", E_UTF16BE },
        { "UTF32", E_UTF32 }, { "UTF32LE", E_UTF32LE }, { "UTF32BE", E_UTF32BE }, { "UCS4", E_UTF32 },
        { "UCS4LE", E_UTF32LE }, { "UCS4BE", E_UTF32BE }, { "WCHART", E_UTF32LE },
        { "ASCII", E_ASCII }, { "USASCII", E_ASCII }, { "ANSIX3.41968", E_ASCII }, { "646", E_ASCII },
        { "ISO88591", E_LATIN1 }, { "LATIN1", E_LATIN1 }, { "L1", E_LATIN1 }, { "ISO885915", E_LATIN9 },
        { "LATIN9", E_LATIN9 }, { "WINDOWS1252", E_CP1252 }, { "CP1252", E_CP1252 },
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if (name_eq( name, names[i].name )) { *e = names[i].e; return 1; }
    return 0;
}

static const uint16_t cp1252_80[32] =
{
    0x20ac, 0xfffd, 0x201a, 0x0192, 0x201e, 0x2026, 0x2020, 0x2021, 0x02c6, 0x2030, 0x0160, 0x2039, 0x0152, 0xfffd, 0x017d, 0xfffd,
    0xfffd, 0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x02dc, 0x2122, 0x0161, 0x203a, 0x0153, 0xfffd, 0x017e, 0x0178,
};
static const struct { uint8_t byte; uint16_t cp; } latin9_diff[8] =
{
    { 0xa4, 0x20ac }, { 0xa6, 0x0160 }, { 0xa8, 0x0161 }, { 0xb4, 0x017d },
    { 0xb8, 0x017e }, { 0xbc, 0x0152 }, { 0xbd, 0x0153 }, { 0xbe, 0x0178 },
};

/* Decode one character: returns bytes used, 0 = need more input (EINVAL), -1 = invalid (EILSEQ). */
static int decode( struct conv *c, const unsigned char *p, size_t n, uint32_t *cp )
{
    switch (c->from)
    {
    case E_UTF8:
    {
        unsigned int len, i;
        uint32_t v;
        if (!n) return 0;
        if (p[0] < 0x80) { *cp = p[0]; return 1; }
        if ((p[0] & 0xe0) == 0xc0) len = 2, v = p[0] & 0x1f;
        else if ((p[0] & 0xf0) == 0xe0) len = 3, v = p[0] & 0x0f;
        else if ((p[0] & 0xf8) == 0xf0) len = 4, v = p[0] & 0x07;
        else return -1;
        if (n < len) return 0;
        for (i = 1; i < len; i++)
        {
            if ((p[i] & 0xc0) != 0x80) return -1;
            v = (v << 6) | (p[i] & 0x3f);
        }
        if ((len == 2 && v < 0x80) || (len == 3 && v < 0x800) || (len == 4 && v < 0x10000) ||
            v > 0x10ffff || (v >= 0xd800 && v <= 0xdfff)) return -1;
        *cp = v;
        return len;
    }
    case E_UTF16: case E_UTF16LE: case E_UTF16BE:
    {
        int le = c->from == E_UTF16LE || (c->from == E_UTF16 && c->in_le), used = 0;
        uint32_t u, u2;
        if (n < 2) return 0;
        if (c->from == E_UTF16 && !c->in_bom_done)
        {
            c->in_bom_done = 1;
            if (p[0] == 0xff && p[1] == 0xfe) { c->in_le = 1; return 2 | 0x100; }
            if (p[0] == 0xfe && p[1] == 0xff) { c->in_le = 0; return 2 | 0x100; }
            le = c->in_le = 0;
        }
        u = le ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
        used = 2;
        if (u >= 0xdc00 && u <= 0xdfff) return -1;
        if (u >= 0xd800 && u <= 0xdbff)
        {
            if (n < 4) return 0;
            u2 = le ? p[2] | (p[3] << 8) : (p[2] << 8) | p[3];
            if (u2 < 0xdc00 || u2 > 0xdfff) return -1;
            u = 0x10000 + ((u - 0xd800) << 10) + (u2 - 0xdc00);
            used = 4;
        }
        *cp = u;
        return used;
    }
    case E_UTF32: case E_UTF32LE: case E_UTF32BE:
    {
        int le = c->from == E_UTF32LE || (c->from == E_UTF32 && c->in_le);
        uint32_t u;
        if (n < 4) return 0;
        if (c->from == E_UTF32 && !c->in_bom_done)
        {
            c->in_bom_done = 1;
            if (p[0] == 0xff && p[1] == 0xfe && !p[2] && !p[3]) { c->in_le = 1; return 4 | 0x100; }
            if (!p[0] && !p[1] && p[2] == 0xfe && p[3] == 0xff) { c->in_le = 0; return 4 | 0x100; }
            le = c->in_le = 0;
        }
        u = le ? p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24)
               : ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
        if (u > 0x10ffff || (u >= 0xd800 && u <= 0xdfff)) return -1;
        *cp = u;
        return 4;
    }
    case E_ASCII:
        if (!n) return 0;
        if (p[0] >= 0x80) return -1;
        *cp = p[0];
        return 1;
    case E_LATIN1:
        if (!n) return 0;
        *cp = p[0];
        return 1;
    case E_LATIN9:
        if (!n) return 0;
        *cp = p[0];
        for (int i = 0; i < 8; i++) if (latin9_diff[i].byte == p[0]) *cp = latin9_diff[i].cp;
        return 1;
    case E_CP1252:
        if (!n) return 0;
        if (p[0] >= 0x80 && p[0] < 0xa0)
        {
            if (cp1252_80[p[0] - 0x80] == 0xfffd) return -1;
            *cp = cp1252_80[p[0] - 0x80];
        }
        else *cp = p[0];
        return 1;
    }
    return -1;
}

/* Encode one character: returns bytes written, 0 = no room (E2BIG), -1 = not representable. */
static int encode( struct conv *c, uint32_t cp, unsigned char *p, size_t n )
{
    unsigned char tmp[8];
    int len = 0, i;

    switch (c->to)
    {
    case E_UTF8:
        if (cp < 0x80) tmp[len++] = cp;
        else if (cp < 0x800) { tmp[len++] = 0xc0 | (cp >> 6); tmp[len++] = 0x80 | (cp & 0x3f); }
        else if (cp < 0x10000)
        {
            tmp[len++] = 0xe0 | (cp >> 12); tmp[len++] = 0x80 | ((cp >> 6) & 0x3f); tmp[len++] = 0x80 | (cp & 0x3f);
        }
        else
        {
            tmp[len++] = 0xf0 | (cp >> 18); tmp[len++] = 0x80 | ((cp >> 12) & 0x3f);
            tmp[len++] = 0x80 | ((cp >> 6) & 0x3f); tmp[len++] = 0x80 | (cp & 0x3f);
        }
        break;
    case E_UTF16: case E_UTF16LE: case E_UTF16BE:
    {
        int le = c->to == E_UTF16LE;
        uint16_t u[2];
        int units = 1;
        if (c->to == E_UTF16 && !c->out_bom_done) { tmp[len++] = 0xfe; tmp[len++] = 0xff; }
        if (cp >= 0x10000) { cp -= 0x10000; u[0] = 0xd800 + (cp >> 10); u[1] = 0xdc00 + (cp & 0x3ff); units = 2; }
        else u[0] = cp;
        for (i = 0; i < units; i++)
        {
            if (le) { tmp[len++] = u[i] & 0xff; tmp[len++] = u[i] >> 8; }
            else { tmp[len++] = u[i] >> 8; tmp[len++] = u[i] & 0xff; }
        }
        break;
    }
    case E_UTF32: case E_UTF32LE: case E_UTF32BE:
    {
        int le = c->to == E_UTF32LE;
        if (c->to == E_UTF32 && !c->out_bom_done) { tmp[len++] = 0; tmp[len++] = 0; tmp[len++] = 0xfe; tmp[len++] = 0xff; }
        if (le) { tmp[len++] = cp; tmp[len++] = cp >> 8; tmp[len++] = cp >> 16; tmp[len++] = cp >> 24; }
        else { tmp[len++] = cp >> 24; tmp[len++] = cp >> 16; tmp[len++] = cp >> 8; tmp[len++] = cp; }
        break;
    }
    case E_ASCII:
        if (cp >= 0x80) return -1;
        tmp[len++] = cp;
        break;
    case E_LATIN1:
        if (cp >= 0x100) return -1;
        tmp[len++] = cp;
        break;
    case E_LATIN9:
    {
        int found = -1;
        for (i = 0; i < 8; i++)
        {
            if (latin9_diff[i].cp == cp) found = latin9_diff[i].byte;
            if (latin9_diff[i].byte == cp) return -1;  /* that byte means something else here */
        }
        if (found >= 0) tmp[len++] = found;
        else if (cp < 0x100) tmp[len++] = cp;
        else return -1;
        break;
    }
    case E_CP1252:
        if (cp < 0x80 || (cp >= 0xa0 && cp < 0x100)) tmp[len++] = cp;
        else
        {
            for (i = 0; i < 32; i++) if (cp1252_80[i] == cp && cp != 0xfffd) break;
            if (i == 32) return -1;
            tmp[len++] = 0x80 + i;
        }
        break;
    }
    if ((size_t)len > n) return 0;
    memcpy( p, tmp, len );
    if (c->to == E_UTF16 || c->to == E_UTF32) c->out_bom_done = 1;
    return len;
}

iconv_t iconv_open( const char *to, const char *from )
{
    struct conv *c;
    enum enc t, f;

    if (!parse( to, &t ) || !parse( from, &f ))
    {
        errno = EINVAL;
        return (iconv_t)-1;
    }
    if (!(c = calloc( 1, sizeof(*c) ))) return (iconv_t)-1;
    c->to = t;
    c->from = f;
    c->ignore = strstr( to, "//IGNORE" ) || strstr( to, "//ignore" );
    return (iconv_t)c;
}

size_t iconv( iconv_t cd, char **inbuf, size_t *inleft, char **outbuf, size_t *outleft )
{
    struct conv *c = (struct conv *)cd;
    size_t skipped = 0;

    if (cd == (iconv_t)-1 || !c) { errno = EBADF; return (size_t)-1; }
    if (!inbuf || !*inbuf)
    {
        c->in_bom_done = 0;  /* reset shift state; nothing to flush for these encodings */
        c->out_bom_done = 0;
        return 0;
    }
    while (*inleft)
    {
        uint32_t cp;
        int used = decode( c, (const unsigned char *)*inbuf, *inleft, &cp ), wrote;

        if (used == 0) { errno = EINVAL; return (size_t)-1; }
        if (used < 0) { errno = EILSEQ; return (size_t)-1; }
        if (used & 0x100)  /* a BOM: consumed, nothing to write */
        {
            *inbuf += used & 0xff;
            *inleft -= used & 0xff;
            continue;
        }
        wrote = encode( c, cp, (unsigned char *)*outbuf, *outleft );
        if (wrote == 0) { errno = E2BIG; return (size_t)-1; }
        if (wrote < 0)
        {
            if (!c->ignore) { errno = EILSEQ; return (size_t)-1; }
            skipped++;
        }
        else
        {
            *outbuf += wrote;
            *outleft -= wrote;
        }
        *inbuf += used;
        *inleft -= used;
    }
    return skipped;
}

int iconv_close( iconv_t cd )
{
    if (cd == (iconv_t)-1) { errno = EBADF; return -1; }
    free( cd );
    return 0;
}
