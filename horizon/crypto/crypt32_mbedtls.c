/*
 * crypt32 unix side for Horizon (Switch 2), backed by mbedTLS 2.28 instead of GnuTLS.
 *
 * Same unix call table as wine/src/dlls/crypt32/unixlib.c (process_attach, process_detach,
 * open_cert_store, import_store_key, import_store_cert, close_cert_store, enum_root_certs) and the
 * same WoW64 table, so crypt32's PE side is unchanged.
 *
 * - enum_root_certs: the PEM bundle on the SD (the root store code of unixlib.c, reading the file
 *   into memory instead of fdopen, which does not know Horizon's shim fds).
 * - open_cert_store: a PKCS#12 parser of its own over mbedTLS ASN.1 / ciphers (mbedTLS 2.28 has no
 *   PKCS#12 container parser): MAC check (HMAC-SHA1/224/256/384/512), PBE-SHA1 3DES/2DES/RC4/RC2
 *   (RC2 implemented here, RFC 2268) and PBES2 (PBKDF2-HMAC, AES-CBC / DES-EDE3-CBC / DES-CBC),
 *   keyBag, pkcs8ShroudedKeyBag, certBag (X.509), safeContentsBag. RSA keys only, like the GnuTLS
 *   backend. DER only (no BER indefinite lengths).
 *
 * Root store code: Copyright 2019 Hans Leidekker for CodeWeavers (LGPL 2.1 or later, as Wine).
 *
 * Horizon cannot catch memory faults: every length read from the blob is checked against its
 * enclosing bounds (mbedtls_asn1_get_* do that), every output size against the caller's size.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#include <pthread.h>

#include <mbedtls/asn1.h>
#include <mbedtls/oid.h>
#include <mbedtls/md.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pkcs5.h>
#include <mbedtls/aes.h>
#include <mbedtls/des.h>
#include <mbedtls/arc4.h>
#include <mbedtls/platform_util.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "wincrypt.h"
#include "crypt32_private.h"
#include "wine/debug.h"
#include "wine/list.h"

WINE_DEFAULT_DEBUG_CHANNEL(crypt);

#define RSA_MAGIC_KEY  ('R' | ('S' << 8) | ('A' << 16) | ('2' << 24))

#define PFX_MAX_ITERATIONS  (1u << 24)  /* refuse absurd iteration counts instead of hanging */
#define PFX_MAX_DEPTH       4           /* safeContentsBag nesting */
#define PFX_MAX_CERTS       256

static NTSTATUS process_attach( void *args ) { return STATUS_SUCCESS; }
static NTSTATUS process_detach( void *args ) { return STATUS_SUCCESS; }

/* ---- OIDs ---------------------------------------------------------------------------------- */

static const unsigned char oid_data[]          = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x07,0x01 };
static const unsigned char oid_encrypted[]     = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x07,0x06 };
static const unsigned char oid_key_bag[]       = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x0c,0x0a,0x01,0x01 };
static const unsigned char oid_shrouded_bag[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x0c,0x0a,0x01,0x02 };
static const unsigned char oid_cert_bag[]      = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x0c,0x0a,0x01,0x03 };
static const unsigned char oid_contents_bag[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x0c,0x0a,0x01,0x06 };
static const unsigned char oid_x509_cert[]     = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x09,0x16,0x01 };
static const unsigned char oid_pkcs12_pbe[]    = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x0c,0x01 }; /* + 1..6 */
static const unsigned char oid_pbes2[]         = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x05,0x0d };
static const unsigned char oid_pbkdf2[]        = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x01,0x05,0x0c };
static const unsigned char oid_aes_cbc[]       = { 0x60,0x86,0x48,0x01,0x65,0x03,0x04,0x01 };      /* + 2/22/42 */
static const unsigned char oid_des_ede3_cbc[]  = { 0x2a,0x86,0x48,0x86,0xf7,0x0d,0x03,0x07 };
static const unsigned char oid_des_cbc[]       = { 0x2b,0x0e,0x03,0x02,0x07 };

static int oid_is( const mbedtls_asn1_buf *oid, const unsigned char *val, size_t len )
{
    return oid->len == len && !memcmp( oid->p, val, len );
}

/* ---- passwords ------------------------------------------------------------------------------- */

struct pfx_password
{
    unsigned char *bmp;   size_t bmp_len;   /* PKCS#12 KDF: UTF-16BE with the terminating 00 00 */
    unsigned char *utf8;  size_t utf8_len;  /* PBES2: UTF-8, no terminator */
};

static void free_password( struct pfx_password *pw )
{
    if (pw->bmp) mbedtls_platform_zeroize( pw->bmp, pw->bmp_len );
    if (pw->utf8) mbedtls_platform_zeroize( pw->utf8, pw->utf8_len );
    free( pw->bmp );
    free( pw->utf8 );
    memset( pw, 0, sizeof(*pw) );
}

/* mode 0: the password given (NULL counts as ""); mode 1: no password at all (zero-length KDF input,
 * what some exporters mean by "no password"; Windows tries both too) */
static BOOL make_password( const WCHAR *str, int mode, struct pfx_password *pw )
{
    static const WCHAR empty[] = { 0 };
    size_t i, len = 0, u8 = 0;

    memset( pw, 0, sizeof(*pw) );
    if (mode == 1 || !str) str = empty;
    while (str[len]) len++;
    if (len > 0x10000) return FALSE;

    if (!(pw->bmp = malloc( len * 2 + 2 ))) return FALSE;
    for (i = 0; i < len; i++)
    {
        pw->bmp[i * 2] = str[i] >> 8;
        pw->bmp[i * 2 + 1] = str[i] & 0xff;
    }
    pw->bmp[len * 2] = pw->bmp[len * 2 + 1] = 0;
    pw->bmp_len = mode == 1 ? 0 : len * 2 + 2;

    if (!(pw->utf8 = malloc( len * 3 + 1 ))) { free_password( pw ); return FALSE; }
    for (i = 0; i < len; i++)
    {
        unsigned int c = str[i];
        if (c >= 0xd800 && c <= 0xdbff && i + 1 < len && str[i + 1] >= 0xdc00 && str[i + 1] <= 0xdfff)
        {
            c = 0x10000 + ((c - 0xd800) << 10) + (str[i + 1] - 0xdc00);
            i++;
        }
        if (c < 0x80) pw->utf8[u8++] = c;
        else if (c < 0x800) { pw->utf8[u8++] = 0xc0 | (c >> 6); pw->utf8[u8++] = 0x80 | (c & 0x3f); }
        else if (c < 0x10000)
        {
            pw->utf8[u8++] = 0xe0 | (c >> 12);
            pw->utf8[u8++] = 0x80 | ((c >> 6) & 0x3f);
            pw->utf8[u8++] = 0x80 | (c & 0x3f);
        }
        else
        {
            /* 4 bytes: the surrogate pair took 2 WCHARs, so 3 per WCHAR still bounds it */
            pw->utf8[u8++] = 0xf0 | (c >> 18);
            pw->utf8[u8++] = 0x80 | ((c >> 12) & 0x3f);
            pw->utf8[u8++] = 0x80 | ((c >> 6) & 0x3f);
            pw->utf8[u8++] = 0x80 | (c & 0x3f);
        }
    }
    pw->utf8_len = u8;
    return TRUE;
}

/* ---- PKCS#12 key derivation (RFC 7292 appendix B.2) ------------------------------------------- */

static int pkcs12_kdf( mbedtls_md_type_t md_type, const struct pfx_password *pw, const unsigned char *salt,
                       size_t salt_len, unsigned int id, unsigned int iterations, unsigned char *out,
                       size_t out_len )
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type( md_type );
    unsigned char D[128], A[64], B[128];
    unsigned char *I = NULL;
    size_t u, v, s_len, p_len, i_len, i, j;
    mbedtls_md_context_t md;
    int ret = -1;

    if (!info || !iterations || iterations > PFX_MAX_ITERATIONS) return -1;
    u = mbedtls_md_get_size( info );
    v = (md_type == MBEDTLS_MD_SHA384 || md_type == MBEDTLS_MD_SHA512) ? 128 : 64;
    if (u > sizeof(A) || salt_len > 0x10000) return -1;

    s_len = salt_len ? v * ((salt_len + v - 1) / v) : 0;
    p_len = pw->bmp_len ? v * ((pw->bmp_len + v - 1) / v) : 0;
    i_len = s_len + p_len;
    if (i_len && !(I = malloc( i_len ))) return -1;
    for (i = 0; i < s_len; i++) I[i] = salt[i % salt_len];
    for (i = 0; i < p_len; i++) I[s_len + i] = pw->bmp[i % pw->bmp_len];
    memset( D, id, v );

    mbedtls_md_init( &md );
    if (mbedtls_md_setup( &md, info, 0 )) goto done;

    while (out_len)
    {
        size_t n = out_len < u ? out_len : u;
        unsigned int it;

        if (mbedtls_md_starts( &md ) || mbedtls_md_update( &md, D, v ) ||
            (i_len && mbedtls_md_update( &md, I, i_len )) || mbedtls_md_finish( &md, A ))
            goto done;
        for (it = 1; it < iterations; it++)
            if (mbedtls_md( info, A, u, A )) goto done;

        memcpy( out, A, n );
        out += n;
        out_len -= n;
        if (!out_len) break;

        /* I_j = (I_j + B + 1) mod 2^(8v) for every v-byte block */
        for (i = 0; i < v; i++) B[i] = A[i % u];
        for (j = 0; j < i_len; j += v)
        {
            unsigned int carry = 1;
            for (i = v; i-- > 0;)
            {
                carry += I[j + i] + B[i];
                I[j + i] = carry & 0xff;
                carry >>= 8;
            }
        }
    }
    ret = 0;

done:
    mbedtls_md_free( &md );
    mbedtls_platform_zeroize( A, sizeof(A) );
    mbedtls_platform_zeroize( B, sizeof(B) );
    if (I) { mbedtls_platform_zeroize( I, i_len ); free( I ); }
    return ret;
}

/* ---- RC2 (RFC 2268), decryption only: pbeWithSHAAnd128BitRC2-CBC / 40BitRC2-CBC ---------------- */

static const unsigned char rc2_pitable[256] =
{
    0xd9,0x78,0xf9,0xc4,0x19,0xdd,0xb5,0xed,0x28,0xe9,0xfd,0x79,0x4a,0xa0,0xd8,0x9d,
    0xc6,0x7e,0x37,0x83,0x2b,0x76,0x53,0x8e,0x62,0x4c,0x64,0x88,0x44,0x8b,0xfb,0xa2,
    0x17,0x9a,0x59,0xf5,0x87,0xb3,0x4f,0x13,0x61,0x45,0x6d,0x8d,0x09,0x81,0x7d,0x32,
    0xbd,0x8f,0x40,0xeb,0x86,0xb7,0x7b,0x0b,0xf0,0x95,0x21,0x22,0x5c,0x6b,0x4e,0x82,
    0x54,0xd6,0x65,0x93,0xce,0x60,0xb2,0x1c,0x73,0x56,0xc0,0x14,0xa7,0x8c,0xf1,0xdc,
    0x12,0x75,0xca,0x1f,0x3b,0xbe,0xe4,0xd1,0x42,0x3d,0xd4,0x30,0xa3,0x3c,0xb6,0x26,
    0x6f,0xbf,0x0e,0xda,0x46,0x69,0x07,0x57,0x27,0xf2,0x1d,0x9b,0xbc,0x94,0x43,0x03,
    0xf8,0x11,0xc7,0xf6,0x90,0xef,0x3e,0xe7,0x06,0xc3,0xd5,0x2f,0xc8,0x66,0x1e,0xd7,
    0x08,0xe8,0xea,0xde,0x80,0x52,0xee,0xf7,0x84,0xaa,0x72,0xac,0x35,0x4d,0x6a,0x2a,
    0x96,0x1a,0xd2,0x71,0x5a,0x15,0x49,0x74,0x4b,0x9f,0xd0,0x5e,0x04,0x18,0xa4,0xec,
    0xc2,0xe0,0x41,0x6e,0x0f,0x51,0xcb,0xcc,0x24,0x91,0xaf,0x50,0xa1,0xf4,0x70,0x39,
    0x99,0x7c,0x3a,0x85,0x23,0xb8,0xb4,0x7a,0xfc,0x02,0x36,0x5b,0x25,0x55,0x97,0x31,
    0x2d,0x5d,0xfa,0x98,0xe3,0x8a,0x92,0xae,0x05,0xdf,0x29,0x10,0x67,0x6c,0xba,0xc9,
    0xd3,0x00,0xe6,0xcf,0xe1,0x9e,0xa8,0x2c,0x63,0x16,0x01,0x3f,0x58,0xe2,0x89,0xa9,
    0x0d,0x38,0x34,0x1b,0xab,0x33,0xff,0xb0,0xbb,0x48,0x0c,0x5f,0xb9,0xb1,0xcd,0x2e,
    0xc5,0xf3,0xdb,0x47,0xe5,0xa5,0x9c,0x77,0x0a,0xa6,0x20,0x68,0xfe,0x7f,0xc1,0xad,
};

static void rc2_setkey( unsigned short K[64], const unsigned char *key, size_t len, unsigned int bits )
{
    unsigned char L[128];
    size_t i, T8 = (bits + 7) / 8;
    unsigned char TM = 0xff >> ((8 * T8 - bits) & 7);

    memcpy( L, key, len );  /* 1 <= len <= 128, T8 <= len: checked by the caller */
    for (i = len; i < 128; i++) L[i] = rc2_pitable[(L[i - 1] + L[i - len]) & 0xff];
    L[128 - T8] = rc2_pitable[L[128 - T8] & TM];
    for (i = 128 - T8; i-- > 0;) L[i] = rc2_pitable[L[i + 1] ^ L[i + T8]];
    for (i = 0; i < 64; i++) K[i] = L[2 * i] | (L[2 * i + 1] << 8);
    mbedtls_platform_zeroize( L, sizeof(L) );
}

static void rc2_decrypt_block( const unsigned short K[64], unsigned char blk[8] )
{
    unsigned short R[4];
    int i, j;

    for (i = 0; i < 4; i++) R[i] = blk[2 * i] | (blk[2 * i + 1] << 8);
    j = 63;
    for (i = 15; i >= 0; i--)
    {
        R[3] = ((R[3] << 11) | (R[3] >> 5)) & 0xffff;
        R[3] -= K[j--] + (R[2] & R[1]) + (~R[2] & R[0]);
        R[2] = ((R[2] << 13) | (R[2] >> 3)) & 0xffff;
        R[2] -= K[j--] + (R[1] & R[0]) + (~R[1] & R[3]);
        R[1] = ((R[1] << 14) | (R[1] >> 2)) & 0xffff;
        R[1] -= K[j--] + (R[0] & R[3]) + (~R[0] & R[2]);
        R[0] = ((R[0] << 15) | (R[0] >> 1)) & 0xffff;
        R[0] -= K[j--] + (R[3] & R[2]) + (~R[3] & R[1]);
        if (i == 11 || i == 5)  /* r-mashing rounds after mixing rounds 5 and 11 (in reverse) */
        {
            R[3] -= K[R[2] & 63];
            R[2] -= K[R[1] & 63];
            R[1] -= K[R[0] & 63];
            R[0] -= K[R[3] & 63];
        }
    }
    for (i = 0; i < 4; i++) { blk[2 * i] = R[i] & 0xff; blk[2 * i + 1] = R[i] >> 8; }
}

static int rc2_cbc_decrypt( const unsigned char *key, size_t key_len, unsigned int bits, const unsigned char iv[8],
                            const unsigned char *in, size_t len, unsigned char *out )
{
    unsigned short K[64];
    unsigned char prev[8], cur[8], blk[8];
    size_t i, k;

    if (!key_len || key_len > 128 || (bits + 7) / 8 > key_len || len % 8) return -1;
    rc2_setkey( K, key, key_len, bits );
    memcpy( prev, iv, 8 );
    for (i = 0; i < len; i += 8)
    {
        memcpy( cur, in + i, 8 );
        memcpy( blk, cur, 8 );
        rc2_decrypt_block( K, blk );
        for (k = 0; k < 8; k++) out[i + k] = blk[k] ^ prev[k];
        memcpy( prev, cur, 8 );
    }
    mbedtls_platform_zeroize( K, sizeof(K) );
    return 0;
}

/* ---- PBE decryption --------------------------------------------------------------------------- */

static int strip_padding( const unsigned char *buf, size_t *len, size_t block )
{
    size_t n, i;

    if (!*len || *len % block) return -1;
    n = buf[*len - 1];
    if (!n || n > block || n > *len) return -1;
    for (i = 0; i < n; i++) if (buf[*len - 1 - i] != n) return -1;
    *len -= n;
    return 0;
}

/* the block cipher CBC decryptions used by both PBE schemes; out has room for len bytes */
enum pbe_cipher { PBE_3DES3, PBE_3DES2, PBE_DES, PBE_AES, PBE_RC2, PBE_RC4 };

static int cipher_decrypt( enum pbe_cipher cipher, const unsigned char *key, size_t key_len, unsigned int rc2_bits,
                           const unsigned char *iv_in, const unsigned char *in, size_t len, unsigned char *out,
                           size_t *out_len )
{
    unsigned char iv[16];
    int ret = -1;

    switch (cipher)
    {
    case PBE_RC4:
    {
        mbedtls_arc4_context arc4;
        mbedtls_arc4_init( &arc4 );
        mbedtls_arc4_setup( &arc4, key, key_len );
        ret = mbedtls_arc4_crypt( &arc4, len, in, out );
        mbedtls_arc4_free( &arc4 );
        if (!ret) *out_len = len;
        return ret;
    }
    case PBE_RC2:
        if (rc2_cbc_decrypt( key, key_len, rc2_bits, iv_in, in, len, out )) return -1;
        *out_len = len;
        return strip_padding( out, out_len, 8 );
    case PBE_3DES3:
    case PBE_3DES2:
    {
        mbedtls_des3_context des3;
        if (!len || len % 8) return -1;
        memcpy( iv, iv_in, 8 );
        mbedtls_des3_init( &des3 );
        ret = cipher == PBE_3DES3 ? mbedtls_des3_set3key_dec( &des3, key ) : mbedtls_des3_set2key_dec( &des3, key );
        if (!ret) ret = mbedtls_des3_crypt_cbc( &des3, MBEDTLS_DES_DECRYPT, len, iv, in, out );
        mbedtls_des3_free( &des3 );
        if (ret) return ret;
        *out_len = len;
        return strip_padding( out, out_len, 8 );
    }
    case PBE_DES:
    {
        mbedtls_des_context des;
        if (!len || len % 8) return -1;
        memcpy( iv, iv_in, 8 );
        mbedtls_des_init( &des );
        ret = mbedtls_des_setkey_dec( &des, key );
        if (!ret) ret = mbedtls_des_crypt_cbc( &des, MBEDTLS_DES_DECRYPT, len, iv, in, out );
        mbedtls_des_free( &des );
        if (ret) return ret;
        *out_len = len;
        return strip_padding( out, out_len, 8 );
    }
    case PBE_AES:
    {
        mbedtls_aes_context aes;
        if (!len || len % 16) return -1;
        memcpy( iv, iv_in, 16 );
        mbedtls_aes_init( &aes );
        ret = mbedtls_aes_setkey_dec( &aes, key, key_len * 8 );
        if (!ret) ret = mbedtls_aes_crypt_cbc( &aes, MBEDTLS_AES_DECRYPT, len, iv, in, out );
        mbedtls_aes_free( &aes );
        if (ret) return ret;
        *out_len = len;
        return strip_padding( out, out_len, 16 );
    }
    }
    return -1;
}

/* PBES2-params ::= SEQUENCE { keyDerivationFunc AlgorithmIdentifier, encryptionScheme AlgorithmIdentifier } */
static int pbes2_decrypt( unsigned char *p, const unsigned char *end, const struct pfx_password *pw,
                          const unsigned char *in, size_t len, unsigned char *out, size_t *out_len )
{
    mbedtls_asn1_buf kdf_oid, enc_oid, salt, prf_oid, iv;
    mbedtls_md_type_t prf = MBEDTLS_MD_SHA1;
    const mbedtls_md_info_t *info;
    mbedtls_md_context_t md;
    unsigned char *kdf_end, *enc_end, *q;
    unsigned char key[32];
    enum pbe_cipher cipher;
    size_t key_len = 0, n;
    int iterations, ret;

    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    end = p + n;

    /* keyDerivationFunc: PBKDF2 { salt OCTET STRING, iterationCount INTEGER, keyLength INTEGER OPTIONAL,
     *                             prf AlgorithmIdentifier DEFAULT hmacWithSHA1 } */
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    kdf_end = p + n;
    if (mbedtls_asn1_get_tag( &p, kdf_end, &kdf_oid.len, MBEDTLS_ASN1_OID )) return -1;
    kdf_oid.p = p;
    p += kdf_oid.len;
    if (!oid_is( &kdf_oid, oid_pbkdf2, sizeof(oid_pbkdf2) )) { FIXME( "PBES2 KDF not PBKDF2\n" ); return -1; }
    if (mbedtls_asn1_get_tag( &p, kdf_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    q = p + n;
    if (q != kdf_end) return -1;
    if (mbedtls_asn1_get_tag( &p, q, &salt.len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
    salt.p = p;
    p += salt.len;
    if (mbedtls_asn1_get_int( &p, q, &iterations ) || iterations <= 0 ||
        (unsigned int)iterations > PFX_MAX_ITERATIONS) return -1;
    if (p < q && *p == MBEDTLS_ASN1_INTEGER)
    {
        int kl;
        if (mbedtls_asn1_get_int( &p, q, &kl ) || kl <= 0 || kl > 32) return -1;
        key_len = kl;
    }
    if (p < q)
    {
        mbedtls_asn1_buf params;
        if (mbedtls_asn1_get_alg( &p, q, &prf_oid, &params )) return -1;
        if (mbedtls_oid_get_md_hmac( &prf_oid, &prf )) { FIXME( "unsupported PBKDF2 PRF\n" ); return -1; }
    }
    p = kdf_end;

    /* encryptionScheme: { OID, IV OCTET STRING } */
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    enc_end = p + n;
    if (mbedtls_asn1_get_tag( &p, enc_end, &enc_oid.len, MBEDTLS_ASN1_OID )) return -1;
    enc_oid.p = p;
    p += enc_oid.len;
    if (mbedtls_asn1_get_tag( &p, enc_end, &iv.len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
    iv.p = p;

    if (enc_oid.len == sizeof(oid_aes_cbc) + 1 && !memcmp( enc_oid.p, oid_aes_cbc, sizeof(oid_aes_cbc) ) &&
        (enc_oid.p[sizeof(oid_aes_cbc)] == 2 || enc_oid.p[sizeof(oid_aes_cbc)] == 22 ||
         enc_oid.p[sizeof(oid_aes_cbc)] == 42))
    {
        size_t want = enc_oid.p[sizeof(oid_aes_cbc)] == 2 ? 16 : enc_oid.p[sizeof(oid_aes_cbc)] == 22 ? 24 : 32;
        if (key_len && key_len != want) return -1;
        key_len = want;
        cipher = PBE_AES;
        if (iv.len != 16) return -1;
    }
    else if (oid_is( &enc_oid, oid_des_ede3_cbc, sizeof(oid_des_ede3_cbc) ))
    {
        if (key_len && key_len != 24) return -1;
        key_len = 24;
        cipher = PBE_3DES3;
        if (iv.len != 8) return -1;
    }
    else if (oid_is( &enc_oid, oid_des_cbc, sizeof(oid_des_cbc) ))
    {
        if (key_len && key_len != 8) return -1;
        key_len = 8;
        cipher = PBE_DES;
        if (iv.len != 8) return -1;
    }
    else
    {
        FIXME( "unsupported PBES2 encryption scheme\n" );
        return -1;
    }

    if (!(info = mbedtls_md_info_from_type( prf ))) return -1;
    mbedtls_md_init( &md );
    ret = mbedtls_md_setup( &md, info, 1 );
    if (!ret) ret = mbedtls_pkcs5_pbkdf2_hmac( &md, pw->utf8, pw->utf8_len, salt.p, salt.len, iterations,
                                               key_len, key );
    mbedtls_md_free( &md );
    if (!ret) ret = cipher_decrypt( cipher, key, key_len, 0, iv.p, in, len, out, out_len );
    mbedtls_platform_zeroize( key, sizeof(key) );
    return ret;
}

/* PKCS#12 PBE: pkcs-12PbeParams ::= SEQUENCE { salt OCTET STRING, iterations INTEGER } */
static int pkcs12_pbe_decrypt( unsigned int scheme, unsigned char *p, const unsigned char *end,
                               const struct pfx_password *pw, const unsigned char *in, size_t len,
                               unsigned char *out, size_t *out_len )
{
    unsigned char key[24], iv[8];
    mbedtls_asn1_buf salt;
    enum pbe_cipher cipher;
    size_t key_len, n;
    unsigned int rc2_bits = 0;
    int iterations, ret;

    switch (scheme)
    {
    case 1: cipher = PBE_RC4;   key_len = 16; break;
    case 2: cipher = PBE_RC4;   key_len = 5;  break;
    case 3: cipher = PBE_3DES3; key_len = 24; break;
    case 4: cipher = PBE_3DES2; key_len = 16; break;
    case 5: cipher = PBE_RC2;   key_len = 16; rc2_bits = 128; break;
    case 6: cipher = PBE_RC2;   key_len = 5;  rc2_bits = 40;  break;
    default: return -1;
    }

    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    end = p + n;
    if (mbedtls_asn1_get_tag( &p, end, &salt.len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
    salt.p = p;
    p += salt.len;
    if (mbedtls_asn1_get_int( &p, end, &iterations ) || iterations <= 0) return -1;

    if (pkcs12_kdf( MBEDTLS_MD_SHA1, pw, salt.p, salt.len, 1, iterations, key, key_len )) return -1;
    if (cipher != PBE_RC4 && pkcs12_kdf( MBEDTLS_MD_SHA1, pw, salt.p, salt.len, 2, iterations, iv, 8 ))
        ret = -1;
    else
        ret = cipher_decrypt( cipher, key, key_len, rc2_bits, iv, in, len, out, out_len );
    mbedtls_platform_zeroize( key, sizeof(key) );
    return ret;
}

/* decrypts in[len] with the AlgorithmIdentifier at [*p, end); returns a malloc'd plaintext */
static unsigned char *pbe_decrypt( unsigned char **p, const unsigned char *end, const struct pfx_password *pw,
                                   const unsigned char *in, size_t len, size_t *out_len )
{
    mbedtls_asn1_buf oid;
    unsigned char *alg_end, *out;
    size_t n;
    int ret = -1;

    if (mbedtls_asn1_get_tag( p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return NULL;
    alg_end = *p + n;
    if (mbedtls_asn1_get_tag( p, alg_end, &oid.len, MBEDTLS_ASN1_OID )) return NULL;
    oid.p = *p;
    *p += oid.len;
    if (!len || !(out = malloc( len ))) return NULL;

    if (oid.len == sizeof(oid_pkcs12_pbe) + 1 && !memcmp( oid.p, oid_pkcs12_pbe, sizeof(oid_pkcs12_pbe) ))
        ret = pkcs12_pbe_decrypt( oid.p[sizeof(oid_pkcs12_pbe)], *p, alg_end, pw, in, len, out, out_len );
    else if (oid_is( &oid, oid_pbes2, sizeof(oid_pbes2) ))
        ret = pbes2_decrypt( *p, alg_end, pw, in, len, out, out_len );
    else
        FIXME( "unsupported encryption algorithm\n" );

    *p = alg_end;
    if (ret)
    {
        mbedtls_platform_zeroize( out, len );
        free( out );
        return NULL;
    }
    return out;
}

/* ---- the store --------------------------------------------------------------------------------- */

struct pfx_cert
{
    unsigned char *der;
    size_t len;
};

struct cert_store_data
{
    mbedtls_pk_context key;
    BOOL have_key;
    unsigned int key_bitlen;   /* modulus bits rounded up to a multiple of 16 (the CAPI blob layout) */
    DWORD pubexp;
    struct pfx_cert *certs;    /* certs[0] is the key's certificate */
    unsigned int cert_count;
};

static struct cert_store_data *get_store_data( cert_store_data_t data )
{
    return (struct cert_store_data *)(ULONG_PTR)data;
}

static void free_store( struct cert_store_data *data )
{
    unsigned int i;

    if (!data) return;
    for (i = 0; i < data->cert_count; i++) free( data->certs[i].der );
    free( data->certs );
    mbedtls_pk_free( &data->key );
    free( data );
}

static int add_pfx_cert( struct cert_store_data *data, const unsigned char *der, size_t len )
{
    struct pfx_cert *certs;

    if (!len || data->cert_count >= PFX_MAX_CERTS) return -1;
    if (!(certs = realloc( data->certs, (data->cert_count + 1) * sizeof(*certs) ))) return -1;
    data->certs = certs;
    if (!(certs[data->cert_count].der = malloc( len ))) return -1;
    memcpy( certs[data->cert_count].der, der, len );
    certs[data->cert_count].len = len;
    data->cert_count++;
    return 0;
}

/* a PrivateKeyInfo (PKCS#8, unencrypted); only the first RSA key is kept */
static int add_pfx_key( struct cert_store_data *data, const unsigned char *der, size_t len )
{
    mbedtls_pk_context pk;

    if (data->have_key) return 0;
    mbedtls_pk_init( &pk );
    if (mbedtls_pk_parse_key( &pk, der, len, NULL, 0 ))
    {
        mbedtls_pk_free( &pk );
        return -1;
    }
    if (mbedtls_pk_get_type( &pk ) != MBEDTLS_PK_RSA)
    {
        FIXME( "key algorithm %d not supported\n", mbedtls_pk_get_type( &pk ) );
        mbedtls_pk_free( &pk );
        return -2;
    }
    data->key = pk;  /* the context owns a heap pointer: moving the struct moves the key */
    data->have_key = TRUE;
    return 0;
}

static int parse_safe_contents( struct cert_store_data *data, unsigned char *p, const unsigned char *end,
                                const struct pfx_password *pw, int depth );

/* SafeBag ::= SEQUENCE { bagId OID, bagValue [0] EXPLICIT ANY, bagAttributes SET OF Attribute OPTIONAL } */
static int parse_safe_bag( struct cert_store_data *data, unsigned char *p, const unsigned char *end,
                           const struct pfx_password *pw, int depth )
{
    mbedtls_asn1_buf bag_id;
    unsigned char *val_end;
    size_t n;

    if (mbedtls_asn1_get_tag( &p, end, &bag_id.len, MBEDTLS_ASN1_OID )) return -1;
    bag_id.p = p;
    p += bag_id.len;
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0 ))
        return -1;
    val_end = p + n;

    if (oid_is( &bag_id, oid_key_bag, sizeof(oid_key_bag) ))
        return add_pfx_key( data, p, val_end - p );

    if (oid_is( &bag_id, oid_shrouded_bag, sizeof(oid_shrouded_bag) ))
    {
        /* EncryptedPrivateKeyInfo ::= SEQUENCE { encryptionAlgorithm AlgorithmIdentifier, encryptedData OCTET STRING } */
        unsigned char *seq_end, *plain;
        size_t enc_len, plain_len;
        int ret;

        if (data->have_key) return 0;
        if (mbedtls_asn1_get_tag( &p, val_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
        seq_end = p + n;
        {
            unsigned char *alg = p, *enc;
            size_t alg_len;
            /* skip the AlgorithmIdentifier to reach the ciphertext, then decrypt with it */
            if (mbedtls_asn1_get_tag( &p, seq_end, &alg_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE ))
                return -1;
            p += alg_len;
            if (mbedtls_asn1_get_tag( &p, seq_end, &enc_len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
            enc = p;
            if (!(plain = pbe_decrypt( &alg, seq_end, pw, enc, enc_len, &plain_len ))) return -1;
        }
        ret = add_pfx_key( data, plain, plain_len );
        mbedtls_platform_zeroize( plain, enc_len );
        free( plain );
        return ret;
    }

    if (oid_is( &bag_id, oid_cert_bag, sizeof(oid_cert_bag) ))
    {
        /* CertBag ::= SEQUENCE { certId OID, certValue [0] EXPLICIT OCTET STRING } */
        mbedtls_asn1_buf cert_id;
        unsigned char *seq_end;

        if (mbedtls_asn1_get_tag( &p, val_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
        seq_end = p + n;
        if (mbedtls_asn1_get_tag( &p, seq_end, &cert_id.len, MBEDTLS_ASN1_OID )) return -1;
        cert_id.p = p;
        p += cert_id.len;
        if (!oid_is( &cert_id, oid_x509_cert, sizeof(oid_x509_cert) ))
        {
            WARN( "skipping non-X.509 certificate bag\n" );
            return 0;
        }
        if (mbedtls_asn1_get_tag( &p, seq_end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0 ))
            return -1;
        if (mbedtls_asn1_get_tag( &p, seq_end, &n, MBEDTLS_ASN1_OCTET_STRING )) return -1;
        return add_pfx_cert( data, p, n );
    }

    if (oid_is( &bag_id, oid_contents_bag, sizeof(oid_contents_bag) ))
    {
        if (depth >= PFX_MAX_DEPTH) return -1;
        return parse_safe_contents( data, p, val_end, pw, depth + 1 );
    }

    TRACE( "skipping bag type\n" );  /* crlBag, secretBag */
    return 0;
}

/* SafeContents ::= SEQUENCE OF SafeBag */
static int parse_safe_contents( struct cert_store_data *data, unsigned char *p, const unsigned char *end,
                                const struct pfx_password *pw, int depth )
{
    unsigned char *seq_end;
    size_t n;
    int ret;

    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    seq_end = p + n;
    while (p < seq_end)
    {
        if (mbedtls_asn1_get_tag( &p, seq_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
        if ((ret = parse_safe_bag( data, p, p + n, pw, depth ))) return ret;
        p += n;
    }
    return 0;
}

/* the content of a [0] holding an OCTET STRING, primitive or (DER, definite) constructed */
static unsigned char *get_octets( unsigned char **p, const unsigned char *end, size_t *len, BOOL *allocated )
{
    unsigned char *ret, *q, *seg_end;
    size_t n, total = 0;

    *allocated = FALSE;
    if (*p >= end) return NULL;
    if (**p == MBEDTLS_ASN1_OCTET_STRING)
    {
        if (mbedtls_asn1_get_tag( p, end, len, MBEDTLS_ASN1_OCTET_STRING )) return NULL;
        ret = *p;
        *p += *len;
        return ret;
    }
    if (mbedtls_asn1_get_tag( p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_OCTET_STRING )) return NULL;
    seg_end = *p + n;
    for (q = *p; q < seg_end; q += n)
    {
        if (mbedtls_asn1_get_tag( &q, seg_end, &n, MBEDTLS_ASN1_OCTET_STRING )) return NULL;
        total += n;
    }
    if (!total || !(ret = malloc( total ))) return NULL;
    total = 0;
    for (q = *p; q < seg_end; q += n)
    {
        mbedtls_asn1_get_tag( &q, seg_end, &n, MBEDTLS_ASN1_OCTET_STRING );
        memcpy( ret + total, q, n );
        total += n;
    }
    *p = seg_end;
    *len = total;
    *allocated = TRUE;
    return ret;
}

/* EncryptedData ::= SEQUENCE { version INTEGER, encryptedContentInfo SEQUENCE { contentType OID,
 *     contentEncryptionAlgorithm AlgorithmIdentifier, encryptedContent [0] IMPLICIT OCTET STRING OPTIONAL } } */
static int parse_encrypted_data( struct cert_store_data *data, unsigned char *p, const unsigned char *end,
                                 const struct pfx_password *pw )
{
    unsigned char *eci_end, *alg, *enc, *plain;
    size_t n, enc_len, alg_len, plain_len;
    int version, ret;

    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    end = p + n;
    if (mbedtls_asn1_get_int( &p, end, &version )) return -1;
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    eci_end = p + n;
    if (mbedtls_asn1_get_tag( &p, eci_end, &n, MBEDTLS_ASN1_OID )) return -1;
    p += n;
    alg = p;
    if (mbedtls_asn1_get_tag( &p, eci_end, &alg_len, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    p += alg_len;
    if (p >= eci_end) return 0;  /* no content */

    if (*p == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | 0))
    {
        if (mbedtls_asn1_get_tag( &p, eci_end, &enc_len, MBEDTLS_ASN1_CONTEXT_SPECIFIC | 0 )) return -1;
        enc = p;
        plain = pbe_decrypt( &alg, eci_end, pw, enc, enc_len, &plain_len );
    }
    else if (*p == (MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0))
    {
        /* constructed: a run of OCTET STRING segments */
        unsigned char *q, *seg_end, *buf;
        size_t total = 0;

        if (mbedtls_asn1_get_tag( &p, eci_end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0 ))
            return -1;
        seg_end = p + n;
        for (q = p; q < seg_end; q += n)
        {
            if (mbedtls_asn1_get_tag( &q, seg_end, &n, MBEDTLS_ASN1_OCTET_STRING )) return -1;
            total += n;
        }
        if (!total || !(buf = malloc( total ))) return -1;
        enc_len = 0;
        for (q = p; q < seg_end; q += n)
        {
            mbedtls_asn1_get_tag( &q, seg_end, &n, MBEDTLS_ASN1_OCTET_STRING );
            memcpy( buf + enc_len, q, n );
            enc_len += n;
        }
        plain = pbe_decrypt( &alg, eci_end, pw, buf, enc_len, &plain_len );
        free( buf );
    }
    else return -1;

    if (!plain) return -1;
    ret = parse_safe_contents( data, plain, plain + plain_len, pw, 0 );
    mbedtls_platform_zeroize( plain, enc_len );
    free( plain );
    return ret;
}

/* MacData ::= SEQUENCE { mac DigestInfo, macSalt OCTET STRING, iterations INTEGER DEFAULT 1 } */
static int verify_mac( unsigned char *p, const unsigned char *end, const struct pfx_password *pw,
                       const unsigned char *content, size_t content_len )
{
    mbedtls_asn1_buf md_oid, params, digest, salt;
    const mbedtls_md_info_t *info;
    mbedtls_md_type_t md_type;
    unsigned char key[64], mac[64], diff = 0;
    unsigned char *di_end;
    int iterations = 1;
    size_t n, i, md_len;

    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    end = p + n;
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    di_end = p + n;
    if (mbedtls_asn1_get_alg( &p, di_end, &md_oid, &params )) return -1;
    if (mbedtls_asn1_get_tag( &p, di_end, &digest.len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
    digest.p = p;
    p = di_end;
    if (mbedtls_asn1_get_tag( &p, end, &salt.len, MBEDTLS_ASN1_OCTET_STRING )) return -1;
    salt.p = p;
    p += salt.len;
    if (p < end && mbedtls_asn1_get_int( &p, end, &iterations )) return -1;
    if (iterations <= 0) return -1;

    if (mbedtls_oid_get_md_alg( &md_oid, &md_type ) || !(info = mbedtls_md_info_from_type( md_type )))
    {
        FIXME( "unsupported MAC digest\n" );
        return -1;
    }
    md_len = mbedtls_md_get_size( info );
    if (md_len > sizeof(mac) || digest.len != md_len) return -1;

    if (pkcs12_kdf( md_type, pw, salt.p, salt.len, 3, iterations, key, md_len )) return -1;
    if (mbedtls_md_hmac( info, key, md_len, content, content_len, mac )) return -1;
    for (i = 0; i < md_len; i++) diff |= mac[i] ^ digest.p[i];
    mbedtls_platform_zeroize( key, sizeof(key) );
    return diff ? -1 : 0;
}

/* one complete parse of the PFX with one form of the password; 0 on success, -2 for a non-RSA key */
static int parse_pfx( struct cert_store_data *data, const unsigned char *blob, size_t blob_len,
                      const struct pfx_password *pw, BOOL *mac_ok )
{
    unsigned char *p = (unsigned char *)blob, *end = p + blob_len, *ci_end, *auth, *auth_end;
    mbedtls_asn1_buf oid;
    size_t n, auth_len;
    BOOL auth_alloc;
    int version, ret = -1;

    *mac_ok = FALSE;
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    end = p + n;
    if (mbedtls_asn1_get_int( &p, end, &version ) || version != 3) return -1;

    /* authSafe ContentInfo: data only (password integrity; public-key integrity is not supported) */
    if (mbedtls_asn1_get_tag( &p, end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) return -1;
    ci_end = p + n;
    if (mbedtls_asn1_get_tag( &p, ci_end, &oid.len, MBEDTLS_ASN1_OID )) return -1;
    oid.p = p;
    p += oid.len;
    if (!oid_is( &oid, oid_data, sizeof(oid_data) ))
    {
        FIXME( "authSafe is not pkcs7-data (public-key integrity mode)\n" );
        return -1;
    }
    if (mbedtls_asn1_get_tag( &p, ci_end, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0 ))
        return -1;
    if (!(auth = get_octets( &p, ci_end, &auth_len, &auth_alloc ))) return -1;
    p = ci_end;

    if (p < end)
    {
        if (verify_mac( p, end, pw, auth, auth_len )) goto done;
        *mac_ok = TRUE;
    }

    /* AuthenticatedSafe ::= SEQUENCE OF ContentInfo */
    {
        unsigned char *q = auth, *safe_end = auth + auth_len;

        if (mbedtls_asn1_get_tag( &q, safe_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) goto done;
        auth_end = q + n;
        while (q < auth_end)
        {
            unsigned char *ci_e;

            if (mbedtls_asn1_get_tag( &q, auth_end, &n, MBEDTLS_ASN1_CONSTRUCTED | MBEDTLS_ASN1_SEQUENCE )) goto done;
            ci_e = q + n;
            if (mbedtls_asn1_get_tag( &q, ci_e, &oid.len, MBEDTLS_ASN1_OID )) goto done;
            oid.p = q;
            q += oid.len;
            if (q >= ci_e) { q = ci_e; continue; }  /* no content */
            if (mbedtls_asn1_get_tag( &q, ci_e, &n, MBEDTLS_ASN1_CONTEXT_SPECIFIC | MBEDTLS_ASN1_CONSTRUCTED | 0 ))
                goto done;

            if (oid_is( &oid, oid_data, sizeof(oid_data) ))
            {
                unsigned char *sc;
                size_t sc_len;
                BOOL sc_alloc;
                int r;

                if (!(sc = get_octets( &q, ci_e, &sc_len, &sc_alloc ))) goto done;
                r = parse_safe_contents( data, sc, sc + sc_len, pw, 0 );
                if (sc_alloc) free( sc );
                if (r) { ret = r; goto done; }
            }
            else if (oid_is( &oid, oid_encrypted, sizeof(oid_encrypted) ))
            {
                int r = parse_encrypted_data( data, q, ci_e, pw );
                if (r) { ret = r; goto done; }
            }
            else FIXME( "skipping unsupported ContentInfo (enveloped data?)\n" );
            q = ci_e;
        }
    }
    ret = 0;

done:
    if (auth_alloc) free( auth );
    return ret;
}

/* puts the certificate matching the key first; FALSE if there is none */
static BOOL order_certs( struct cert_store_data *data )
{
    unsigned int i;

    for (i = 0; i < data->cert_count; i++)
    {
        mbedtls_x509_crt crt;
        BOOL match;

        mbedtls_x509_crt_init( &crt );
        match = !mbedtls_x509_crt_parse_der( &crt, data->certs[i].der, data->certs[i].len ) &&
                mbedtls_pk_get_type( &crt.pk ) == MBEDTLS_PK_RSA &&
                !mbedtls_pk_check_pair( &crt.pk, &data->key );
        mbedtls_x509_crt_free( &crt );
        if (match)
        {
            struct pfx_cert tmp = data->certs[i];
            memmove( data->certs + 1, data->certs, i * sizeof(*data->certs) );
            data->certs[0] = tmp;
            return TRUE;
        }
    }
    return FALSE;
}

static NTSTATUS open_cert_store( void *args )
{
    struct open_cert_store_params *params = args;
    const CRYPT_DATA_BLOB *pfx = params->pfx;
    struct cert_store_data *data = NULL;
    int mode;

    if (!pfx || !pfx->pbData || !pfx->cbData || !params->data_ret) return STATUS_INVALID_PARAMETER;

    for (mode = 0; mode < 2; mode++)
    {
        struct pfx_password pw;
        BOOL mac_ok;
        int ret;

        if (!make_password( params->password, mode, &pw )) return STATUS_NO_MEMORY;
        if (!(data = calloc( 1, sizeof(*data) )))
        {
            free_password( &pw );
            return STATUS_NO_MEMORY;
        }
        mbedtls_pk_init( &data->key );
        ret = parse_pfx( data, pfx->pbData, pfx->cbData, &pw, &mac_ok );
        free_password( &pw );

        if (ret == -2)
        {
            free_store( data );
            return STATUS_INVALID_PARAMETER;  /* a non-RSA key, like the GnuTLS backend */
        }
        if (!ret && data->have_key) break;
        free_store( data );
        data = NULL;
        if (mac_ok) break;  /* the MAC took this password: another form of it cannot be right */
    }
    if (!data)
    {
        WARN( "could not parse the PFX (wrong password, no RSA key, or unsupported format)\n" );
        return STATUS_INVALID_PARAMETER;
    }

    {
        mbedtls_rsa_context *rsa = mbedtls_pk_rsa( data->key );
        mbedtls_mpi E;
        size_t bits = mbedtls_pk_get_bitlen( &data->key );
        BOOL e_ok;

        mbedtls_mpi_init( &E );
        e_ok = !mbedtls_rsa_export( rsa, NULL, NULL, NULL, NULL, &E ) && mbedtls_mpi_bitlen( &E ) <= 32;
        if (e_ok)
        {
            unsigned char e[4];
            e_ok = !mbedtls_mpi_write_binary( &E, e, 4 );
            data->pubexp = (e[0] << 24) | (e[1] << 16) | (e[2] << 8) | e[3];
        }
        mbedtls_mpi_free( &E );
        if (!e_ok || bits < 256 || bits > 16384)
        {
            free_store( data );
            return STATUS_INVALID_PARAMETER;
        }
        data->key_bitlen = (bits + 15) & ~15u;
    }

    if (!order_certs( data )) WARN( "no certificate matches the private key\n" );
    *params->data_ret = (ULONG_PTR)data;
    return STATUS_SUCCESS;
}

/* writes mpi little-endian into exactly len bytes */
static int write_le( const mbedtls_mpi *X, BYTE *dst, size_t len )
{
    size_t i;

    if (mbedtls_mpi_write_binary( X, dst, len )) return -1;
    for (i = 0; i < len / 2; i++)
    {
        BYTE t = dst[i];
        dst[i] = dst[len - 1 - i];
        dst[len - 1 - i] = t;
    }
    return 0;
}

static NTSTATUS import_store_key( void *args )
{
    struct import_store_key_params *params = args;
    struct cert_store_data *data = get_store_data( params->data );
    mbedtls_mpi N, P, Q, D, E, DP, DQ, QP;
    unsigned int bitlen;
    BLOBHEADER *hdr;
    RSAPUBKEY *rsakey;
    BYTE *dst;
    DWORD size;
    int ok;

    if (!data || !data->have_key || !params->buf_size) return STATUS_INVALID_PARAMETER;
    bitlen = data->key_bitlen;
    size = sizeof(*hdr) + sizeof(*rsakey) + (bitlen * 9 / 16);
    if (!params->buf || *params->buf_size < size)
    {
        *params->buf_size = size;
        return STATUS_BUFFER_TOO_SMALL;
    }

    mbedtls_mpi_init( &N ); mbedtls_mpi_init( &P ); mbedtls_mpi_init( &Q ); mbedtls_mpi_init( &D );
    mbedtls_mpi_init( &E ); mbedtls_mpi_init( &DP ); mbedtls_mpi_init( &DQ ); mbedtls_mpi_init( &QP );

    hdr = params->buf;
    rsakey = (RSAPUBKEY *)(hdr + 1);
    dst = (BYTE *)(rsakey + 1);
    ok = !mbedtls_rsa_export( mbedtls_pk_rsa( data->key ), &N, &P, &Q, &D, &E ) &&
         !mbedtls_rsa_export_crt( mbedtls_pk_rsa( data->key ), &DP, &DQ, &QP ) &&
         !write_le( &N,  dst, bitlen / 8 ) &&
         !write_le( &P,  dst + bitlen / 8, bitlen / 16 ) &&
         !write_le( &Q,  dst + bitlen / 8 + bitlen / 16, bitlen / 16 ) &&
         !write_le( &DP, dst + bitlen / 8 + 2 * (bitlen / 16), bitlen / 16 ) &&
         !write_le( &DQ, dst + bitlen / 8 + 3 * (bitlen / 16), bitlen / 16 ) &&
         !write_le( &QP, dst + bitlen / 8 + 4 * (bitlen / 16), bitlen / 16 ) &&
         !write_le( &D,  dst + bitlen / 8 + 5 * (bitlen / 16), bitlen / 8 );

    mbedtls_mpi_free( &N ); mbedtls_mpi_free( &P ); mbedtls_mpi_free( &Q ); mbedtls_mpi_free( &D );
    mbedtls_mpi_free( &E ); mbedtls_mpi_free( &DP ); mbedtls_mpi_free( &DQ ); mbedtls_mpi_free( &QP );

    if (!ok)
    {
        /* a prime longer than half the modulus: CAPI's layout cannot hold it */
        memset( params->buf, 0, size );
        return STATUS_INVALID_PARAMETER;
    }

    hdr->bType    = PRIVATEKEYBLOB;
    hdr->bVersion = CUR_BLOB_VERSION;
    hdr->reserved = 0;
    hdr->aiKeyAlg = CALG_RSA_KEYX;
    rsakey->magic  = RSA_MAGIC_KEY;
    rsakey->bitlen = bitlen;
    rsakey->pubexp = data->pubexp;
    return STATUS_SUCCESS;
}

static NTSTATUS import_store_cert( void *args )
{
    struct import_store_cert_params *params = args;
    struct cert_store_data *data = get_store_data( params->data );
    size_t size;

    if (!data || !params->buf_size) return STATUS_INVALID_PARAMETER;
    if (params->index >= data->cert_count) return STATUS_NO_MORE_ENTRIES;

    size = data->certs[params->index].len;
    if (!params->buf || *params->buf_size < size)
    {
        *params->buf_size = size;
        return STATUS_BUFFER_TOO_SMALL;
    }
    memcpy( params->buf, data->certs[params->index].der, size );
    return STATUS_SUCCESS;
}

static NTSTATUS close_cert_store( void *args )
{
    struct close_cert_store_params *params = args;

    free_store( get_store_data( params->data ) );
    return STATUS_SUCCESS;
}

/* ---- root store (from wine/src/dlls/crypt32/unixlib.c) ------------------------------------------ */

struct root_cert
{
    struct list entry;
    SIZE_T      size;
    BYTE        data[1];
};

static struct list root_cert_list = LIST_INIT(root_cert_list);
static pthread_mutex_t root_cert_lock = PTHREAD_MUTEX_INITIALIZER;

static BYTE *add_cert( SIZE_T size )
{
    struct root_cert *cert;

    if (!size || !(cert = malloc( offsetof( struct root_cert, data[size] )))) return NULL;
    cert->size = size;
    list_add_tail( &root_cert_list, &cert->entry );
    return cert->data;
}

#define BASE64_DECODE_PADDING    0x100
#define BASE64_DECODE_WHITESPACE 0x200
#define BASE64_DECODE_INVALID    0x300

static inline int decodeBase64Byte(char c)
{
    int ret = BASE64_DECODE_INVALID;

    if (c >= 'A' && c <= 'Z')
        ret = c - 'A';
    else if (c >= 'a' && c <= 'z')
        ret = c - 'a' + 26;
    else if (c >= '0' && c <= '9')
        ret = c - '0' + 52;
    else if (c == '+')
        ret = 62;
    else if (c == '/')
        ret = 63;
    else if (c == '=')
        ret = BASE64_DECODE_PADDING;
    else if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
        ret = BASE64_DECODE_WHITESPACE;
    return ret;
}

/* str[0..len) is the base64 body of one certificate */
static BOOL base64_to_cert( const char *str, size_t len )
{
    size_t i, valid, out, hasPadding;
    BYTE block[4], *data;

    for (i = valid = out = hasPadding = 0; i < len; i++)
    {
        int d = decodeBase64Byte( str[i] );
        if (d == BASE64_DECODE_INVALID) return FALSE;
        if (d == BASE64_DECODE_WHITESPACE) continue;

        /* When padding starts, data is not acceptable */
        if (hasPadding && d != BASE64_DECODE_PADDING) return FALSE;

        /* Padding after a full block (like "VVVV=") is ok and stops decoding */
        if (d == BASE64_DECODE_PADDING && (valid & 3) == 0) break;

        valid++;
        if (d == BASE64_DECODE_PADDING)
        {
            hasPadding = 1;
            /* When padding reaches a full block, stop decoding */
            if ((valid & 3) == 0) break;
            continue;
        }

        /* out is incremented in the 4-char block as follows: "1-23" */
        if ((valid & 3) != 2) out++;
    }
    /* Fail if the block has bad padding; omitting padding is fine */
    if ((valid & 3) != 0 && hasPadding) return FALSE;

    if (!(data = add_cert( out ))) return FALSE;
    for (i = valid = out = 0; i < len; i++)
    {
        int d = decodeBase64Byte( str[i] );
        if (d == BASE64_DECODE_WHITESPACE) continue;
        if (d == BASE64_DECODE_PADDING) break;
        block[valid & 3] = d;
        valid += 1;
        switch (valid & 3)
        {
        case 1:
            data[out++] = (block[0] << 2);
            break;
        case 2:
            data[out-1] = (block[0] << 2) | (block[1] >> 4);
            break;
        case 3:
            data[out++] = (block[1] << 4) | (block[2] >> 2);
            break;
        case 0:
            data[out++] = (block[2] << 6) | (block[3] >> 0);
            break;
        }
    }
    return TRUE;
}

#define MAX_BUNDLE_SIZE (16 * 1024 * 1024)

/* the whole file in memory, NUL-terminated; newlib's stdio straight on the SD (no shim fds) */
static char *read_file( const char *path, size_t *len )
{
    FILE *f;
    char *buf = NULL;
    long size;

    if (!(f = fopen( path, "rb" ))) return NULL;
    if (!fseek( f, 0, SEEK_END ) && (size = ftell( f )) > 0 && size <= MAX_BUNDLE_SIZE &&
        !fseek( f, 0, SEEK_SET ) && (buf = malloc( size + 1 )))
    {
        *len = fread( buf, 1, size, f );
        buf[*len] = 0;
    }
    fclose( f );
    return buf;
}

/* imports every PEM certificate of the file */
static void import_certs_from_file( const char *path )
{
    static const char header[] = "-----BEGIN CERTIFICATE-----";
    static const char trailer[] = "-----END CERTIFICATE-----";
    size_t len = 0, pos = 0;
    const char *body = NULL;
    int num_certs = 0;
    char *buf;

    if (!(buf = read_file( path, &len ))) return;
    while (pos < len)
    {
        const char *line = buf + pos;
        size_t line_len = 0;

        while (pos + line_len < len && buf[pos + line_len] != '\n') line_len++;
        if (line_len >= sizeof(header) - 1 && !memcmp( line, header, sizeof(header) - 1 ))
            body = line + line_len;  /* the body starts at this line's newline (whitespace) */
        else if (body && line_len >= sizeof(trailer) - 1 && !memcmp( line, trailer, sizeof(trailer) - 1 ))
        {
            if (base64_to_cert( body, line - body )) num_certs++;
            body = NULL;
        }
        pos += line_len + 1;
    }
    free( buf );
    TRACE( "%s: read %d certs\n", debugstr_a(path), num_certs );
}

static void import_certs_from_path( const char *path, BOOL allow_dir );

static void import_certs_from_dir( const char *path )
{
    DIR *dir;
    struct dirent *entry;
    size_t path_len = strlen( path );
    char *filebuf;

    if (!(dir = opendir( path ))) return;
    while ((entry = readdir( dir )))
    {
        size_t size;

        if (!strcmp( entry->d_name, "." ) || !strcmp( entry->d_name, ".." )) continue;
        size = path_len + 1 + strlen( entry->d_name ) + 1;
        if (!(filebuf = malloc( size ))) break;
        snprintf( filebuf, size, "%s/%s", path, entry->d_name );
        import_certs_from_path( filebuf, FALSE );
        free( filebuf );
    }
    closedir( dir );
}

static void import_certs_from_path( const char *path, BOOL allow_dir )
{
    struct stat st;

    TRACE( "(%s, %d)\n", debugstr_a(path), allow_dir );
    if (stat( path, &st )) return;
    if (S_ISREG(st.st_mode)) import_certs_from_file( path );
    else if (S_ISDIR(st.st_mode))
    {
        if (allow_dir) import_certs_from_dir( path );
        else WARN( "%s is a directory and directories are disallowed\n", debugstr_a(path) );
    }
}

/* Horizon: the bundle the frontend keeps on the SD (app/CMakeLists.txt: sdmc:/steamgrator/cacert.pem),
 * then the Unix locations (a copied Linux tree), first non-empty wins like unixlib.c */
static const char * const CRYPT_knownLocations[] = {
 "/steamgrator/wine/cacert.pem",
 "/steamgrator/wine/steam/cacert.pem",
 "/steamgrator/cacert.pem",
 "/etc/ssl/certs/ca-certificates.crt",
 "/etc/ssl/certs",
 "/etc/pki/tls/certs/ca-bundle.crt",
};

static void load_root_certs(void)
{
    const char *additional_dir;
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(CRYPT_knownLocations) && list_empty(&root_cert_list); i++)
        import_certs_from_path( CRYPT_knownLocations[i], TRUE );

    if ((additional_dir = getenv( "WINE_ADDITIONAL_CERTS_DIR" )))
        import_certs_from_path( additional_dir, TRUE );

    if (list_empty(&root_cert_list)) ERR( "no root certificates found (sdmc:/steamgrator/cacert.pem)\n" );
}

static NTSTATUS enum_root_certs( void *args )
{
    struct enum_root_certs_params *params = args;
    static BOOL loaded;
    struct list *ptr;
    struct root_cert *cert;
    NTSTATUS status = STATUS_SUCCESS;

    if (!params->needed) return STATUS_INVALID_PARAMETER;

    pthread_mutex_lock( &root_cert_lock );
    if (!loaded) load_root_certs();
    loaded = TRUE;

    if (!(ptr = list_head( &root_cert_list ))) status = STATUS_NO_MORE_ENTRIES;
    else
    {
        cert = LIST_ENTRY( ptr, struct root_cert, entry );
        *params->needed = cert->size;
        if (cert->size <= params->size && params->buffer)
        {
            memcpy( params->buffer, cert->data, cert->size );
            list_remove( &cert->entry );
            free( cert );
        }
    }
    pthread_mutex_unlock( &root_cert_lock );
    return status;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    process_attach,
    process_detach,
    open_cert_store,
    import_store_key,
    import_store_cert,
    close_cert_store,
    enum_root_certs,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

typedef ULONG PTR32;

typedef struct
{
    DWORD cbData;
    PTR32 pbData;
} CRYPT_DATA_BLOB32;

static NTSTATUS wow64_open_cert_store( void *args )
{
    struct
    {
        PTR32 pfx;
        PTR32 password;
        PTR32 data_ret;
    } const *params32 = args;

    const CRYPT_DATA_BLOB32 *pfx32 = ULongToPtr( params32->pfx );
    CRYPT_DATA_BLOB pfx;
    struct open_cert_store_params params;

    if (!pfx32) return STATUS_INVALID_PARAMETER;
    pfx.cbData = pfx32->cbData;
    pfx.pbData = ULongToPtr( pfx32->pbData );
    params.pfx = &pfx;
    params.password = ULongToPtr( params32->password );
    params.data_ret = ULongToPtr( params32->data_ret );
    return open_cert_store( &params );
}

static NTSTATUS wow64_import_store_key( void *args )
{
    struct
    {
        cert_store_data_t data;
        PTR32 buf;
        PTR32 buf_size;
    } const *params32 = args;

    struct import_store_key_params params =
    {
        params32->data,
        ULongToPtr( params32->buf ),
        ULongToPtr( params32->buf_size )
    };

    return import_store_key( &params );
}

static NTSTATUS wow64_import_store_cert( void *args )
{
    struct
    {
        cert_store_data_t data;
        unsigned int index;
        PTR32 buf;
        PTR32 buf_size;
    } const *params32 = args;

    struct import_store_cert_params params =
    {
        params32->data,
        params32->index,
        ULongToPtr( params32->buf ),
        ULongToPtr( params32->buf_size )
    };

    return import_store_cert( &params );
}

static NTSTATUS wow64_enum_root_certs( void *args )
{
    struct
    {
        PTR32  buffer;
        DWORD  size;
        PTR32  needed;
    } const *params32 = args;

    struct enum_root_certs_params params =
    {
        ULongToPtr( params32->buffer ),
        params32->size,
        ULongToPtr( params32->needed )
    };

    return enum_root_certs( &params );
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    process_attach,
    process_detach,
    wow64_open_cert_store,
    wow64_import_store_key,
    wow64_import_store_cert,
    close_cert_store,
    wow64_enum_root_certs,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif  /* _WIN64 */
