/*
 * bcrypt unix side for Horizon (Switch 2), backed by mbedTLS 2.28 instead of GnuTLS (+ GMP/gcrypt).
 *
 * Same unix call table and WoW64 table as wine/src/dlls/bcrypt/gnutls.c, with the same blob formats and
 * return conventions, so bcrypt's PE side is unchanged. Hashes, HMAC, PBKDF2 and the RNG are on the PE
 * side (libtomcrypt / ntdll); only ciphers and public-key operations come here.
 *
 *   symmetric:  AES-ECB/CBC/CFB8/GCM (128/192/256), 3DES-ECB/CBC (2- and 3-key). CCM, RC4: NOT_SUPPORTED.
 *   RSA:        generate (<= 8192 bits), import/export (public, private, full private), PKCS#1 v1.5
 *               (raw and DigestInfo) / PSS sign+verify, PKCS#1 v1.5 / OAEP / raw encrypt+decrypt.
 *   ECDSA/ECDH: P-256, P-384, P-521: generate, import/export, sign/verify (r||s), ECDH shared secret.
 *   DH:         generate (RFC 7919 groups for 2048..8192 bits, a fresh safe prime below 2048), import/export
 *               (key blobs and BCRYPT_DH_PARAMETERS), secret agreement.
 *   DSA:        STATUS_NOT_SUPPORTED.
 *
 * Backend state lives on the heap, its pointer in key->private[0] (the WoW64 thunks copy private[] back).
 * mbedTLS is built without MBEDTLS_THREADING_C: one lock serializes the public-key operations (RSA
 * blinding and the ECP precomputation tables mutate the key's context), and the DRBG has its own.
 *
 * Horizon cannot catch memory faults: every blob length is checked here before it is read, even where
 * the PE side checked it already, and every write is checked against the caller's length.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include <mbedtls/aes.h>
#include <mbedtls/des.h>
#include <mbedtls/gcm.h>
#include <mbedtls/rsa.h>
#include <mbedtls/ecp.h>
#include <mbedtls/ecdsa.h>
#include <mbedtls/ecdh.h>
#include <mbedtls/bignum.h>
#include <mbedtls/dhm.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include "hz_mbedtls_rng.h"

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "ntsecapi.h"
#include "wincrypt.h"
#include "bcrypt.h"

#include "bcrypt_internal.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(bcrypt);

static struct hz_drbg drbg = HZ_DRBG_INIT;
static pthread_mutex_t asym_lock = PTHREAD_MUTEX_INITIALIZER;

#define RNG hz_drbg_random, &drbg

static NTSTATUS process_attach( void *args ) { return STATUS_SUCCESS; }
static NTSTATUS process_detach( void *args ) { return STATUS_SUCCESS; }

/* ================================ symmetric ===================================================== */

enum sym_kind { SYM_AES_ECB, SYM_AES_CBC, SYM_AES_CFB8, SYM_AES_GCM, SYM_3DES_ECB, SYM_3DES_CBC };

struct sym_state
{
    enum sym_kind kind;
    unsigned int block;
    unsigned char iv[16];
    mbedtls_aes_context aes_enc, aes_dec;
    mbedtls_des3_context des3_enc, des3_dec;
    mbedtls_gcm_context gcm;
    /* GCM: mbedTLS 2.28 wants the direction and the AAD at gcm_starts, bcrypt gives the AAD before the
     * data and the direction with it: keep the AAD until the first encrypt/decrypt */
    unsigned char *aad;
    size_t aad_len;
    int gcm_started, gcm_done, gcm_tail;
    unsigned char tag[16];
};

static struct sym_state *sym_state( struct key *key )
{
    return (struct sym_state *)(ULONG_PTR)key->private[0];
}

static void sym_free( struct key *key )
{
    struct sym_state *st = sym_state( key );

    if (!st) return;
    mbedtls_aes_free( &st->aes_enc );
    mbedtls_aes_free( &st->aes_dec );
    mbedtls_des3_free( &st->des3_enc );
    mbedtls_des3_free( &st->des3_dec );
    mbedtls_gcm_free( &st->gcm );
    if (st->aad) { mbedtls_platform_zeroize( st->aad, st->aad_len ); free( st->aad ); }
    mbedtls_platform_zeroize( st, sizeof(*st) );
    free( st );
    key->private[0] = 0;
}

static NTSTATUS sym_init( struct key *key, struct sym_state **ret )
{
    const UCHAR *secret = key->u.s.secret;
    unsigned int len = key->u.s.secret_len;
    struct sym_state *st;
    int err = 0;

    if ((st = sym_state( key ))) { *ret = st; return STATUS_SUCCESS; }
    if (!secret || !len) return STATUS_INVALID_PARAMETER;
    if (!(st = calloc( 1, sizeof(*st) ))) return STATUS_NO_MEMORY;
    mbedtls_aes_init( &st->aes_enc );
    mbedtls_aes_init( &st->aes_dec );
    mbedtls_des3_init( &st->des3_enc );
    mbedtls_des3_init( &st->des3_dec );
    mbedtls_gcm_init( &st->gcm );

    switch (key->alg_id)
    {
    case ALG_ID_AES:
        if (len != 16 && len != 24 && len != 32) goto unsupported;
        st->block = 16;
        switch (key->u.s.mode)
        {
        case CHAIN_MODE_ECB: st->kind = SYM_AES_ECB; break;
        case CHAIN_MODE_CBC: st->kind = SYM_AES_CBC; break;
        case CHAIN_MODE_CFB: st->kind = SYM_AES_CFB8; break;
        case CHAIN_MODE_GCM: st->kind = SYM_AES_GCM; break;
        default: goto unsupported;  /* CCM */
        }
        if (st->kind == SYM_AES_GCM) err = mbedtls_gcm_setkey( &st->gcm, MBEDTLS_CIPHER_ID_AES, secret, len * 8 );
        else err = mbedtls_aes_setkey_enc( &st->aes_enc, secret, len * 8 ) ||
                   mbedtls_aes_setkey_dec( &st->aes_dec, secret, len * 8 );
        break;

    case ALG_ID_3DES:
        st->block = 8;
        switch (key->u.s.mode)
        {
        case CHAIN_MODE_ECB: st->kind = SYM_3DES_ECB; break;
        case CHAIN_MODE_CBC: st->kind = SYM_3DES_CBC; break;
        default: goto unsupported;
        }
        if (len == 24) err = mbedtls_des3_set3key_enc( &st->des3_enc, secret ) ||
                             mbedtls_des3_set3key_dec( &st->des3_dec, secret );
        else if (len == 16) err = mbedtls_des3_set2key_enc( &st->des3_enc, secret ) ||
                                  mbedtls_des3_set2key_dec( &st->des3_dec, secret );
        else goto unsupported;
        break;

    default:
        goto unsupported;  /* RC4 */
    }
    if (err) goto fail;

    if (st->kind == SYM_AES_CBC || st->kind == SYM_AES_CFB8 || st->kind == SYM_3DES_CBC)
    {
        /* no IV: zeros, as GnuTLS does; a longer one: its first block */
        if (key->u.s.vector)
        {
            if (key->u.s.vector_len < st->block) goto fail;
            memcpy( st->iv, key->u.s.vector, st->block );
        }
    }
    else if (st->kind == SYM_AES_GCM && (!key->u.s.vector || !key->u.s.vector_len)) goto fail;

    key->private[0] = (ULONG_PTR)st;
    *ret = st;
    return STATUS_SUCCESS;

unsupported:
    FIXME( "algorithm %u mode %u key length %u not supported\n", key->alg_id, key->u.s.mode, len );
    key->private[0] = (ULONG_PTR)st;
    sym_free( key );
    return STATUS_NOT_SUPPORTED;
fail:
    key->private[0] = (ULONG_PTR)st;
    sym_free( key );
    return STATUS_INTERNAL_ERROR;
}

static NTSTATUS key_symmetric_vector_reset( void *args )
{
    struct key *key = args;

    if (!sym_state( key )) return STATUS_SUCCESS;
    TRACE( "invalidating cipher state\n" );
    sym_free( key );
    return STATUS_SUCCESS;
}

static NTSTATUS key_symmetric_set_auth_data( void *args )
{
    const struct key_symmetric_set_auth_data_params *params = args;
    struct sym_state *st;
    NTSTATUS status;
    unsigned char *aad;

    if (!params->auth_data) return STATUS_SUCCESS;
    if ((status = sym_init( params->key, &st ))) return status;
    if (st->kind != SYM_AES_GCM || st->gcm_started) return STATUS_INTERNAL_ERROR;
    if (!params->len) return STATUS_SUCCESS;
    if (st->aad_len + params->len < st->aad_len) return STATUS_INVALID_PARAMETER;
    if (!(aad = realloc( st->aad, st->aad_len + params->len ))) return STATUS_NO_MEMORY;
    memcpy( aad + st->aad_len, params->auth_data, params->len );
    st->aad = aad;
    st->aad_len += params->len;
    return STATUS_SUCCESS;
}

static NTSTATUS gcm_start( struct key *key, struct sym_state *st, int mode )
{
    if (st->gcm_started) return STATUS_SUCCESS;
    if (mbedtls_gcm_starts( &st->gcm, mode, key->u.s.vector, key->u.s.vector_len, st->aad, st->aad_len ))
        return STATUS_INTERNAL_ERROR;
    st->gcm_started = 1;
    return STATUS_SUCCESS;
}

static NTSTATUS sym_crypt( struct key *key, const UCHAR *input, unsigned int len, UCHAR *output, ULONG output_len,
                           BOOL encrypt )
{
    struct sym_state *st;
    NTSTATUS status;
    unsigned int i;
    int err = 0;

    if ((status = sym_init( key, &st ))) return status;
    if (!len) return STATUS_SUCCESS;
    if (!input || !output) return STATUS_INVALID_PARAMETER;
    if (output_len < len) return STATUS_BUFFER_TOO_SMALL;

    switch (st->kind)
    {
    case SYM_AES_GCM:
        /* mbedTLS 2.28: every update but the last must be a multiple of 16 bytes */
        if (st->gcm_done || st->gcm_tail) return STATUS_INTERNAL_ERROR;
        if ((status = gcm_start( key, st, encrypt ? MBEDTLS_GCM_ENCRYPT : MBEDTLS_GCM_DECRYPT ))) return status;
        err = mbedtls_gcm_update( &st->gcm, len, input, output );
        if (len % 16) st->gcm_tail = 1;
        break;

    case SYM_AES_CFB8:
        err = mbedtls_aes_crypt_cfb8( &st->aes_enc, encrypt ? MBEDTLS_AES_ENCRYPT : MBEDTLS_AES_DECRYPT, len,
                                      st->iv, input, output );
        break;

    case SYM_AES_CBC:
        if (len % 16) return STATUS_INVALID_BUFFER_SIZE;
        err = encrypt ? mbedtls_aes_crypt_cbc( &st->aes_enc, MBEDTLS_AES_ENCRYPT, len, st->iv, input, output )
                      : mbedtls_aes_crypt_cbc( &st->aes_dec, MBEDTLS_AES_DECRYPT, len, st->iv, input, output );
        break;

    case SYM_AES_ECB:
        if (len % 16) return STATUS_INVALID_BUFFER_SIZE;
        for (i = 0; i < len && !err; i += 16)
            err = encrypt ? mbedtls_aes_crypt_ecb( &st->aes_enc, MBEDTLS_AES_ENCRYPT, input + i, output + i )
                          : mbedtls_aes_crypt_ecb( &st->aes_dec, MBEDTLS_AES_DECRYPT, input + i, output + i );
        break;

    case SYM_3DES_CBC:
        if (len % 8) return STATUS_INVALID_BUFFER_SIZE;
        err = encrypt ? mbedtls_des3_crypt_cbc( &st->des3_enc, MBEDTLS_DES_ENCRYPT, len, st->iv, input, output )
                      : mbedtls_des3_crypt_cbc( &st->des3_dec, MBEDTLS_DES_DECRYPT, len, st->iv, input, output );
        break;

    case SYM_3DES_ECB:
        if (len % 8) return STATUS_INVALID_BUFFER_SIZE;
        for (i = 0; i < len && !err; i += 8)
            err = mbedtls_des3_crypt_ecb( encrypt ? &st->des3_enc : &st->des3_dec, input + i, output + i );
        break;
    }
    if (err)
    {
        ERR( "mbedTLS cipher error -0x%x\n", -err );
        return STATUS_INTERNAL_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS key_symmetric_encrypt( void *args )
{
    const struct key_symmetric_encrypt_params *params = args;
    return sym_crypt( params->key, params->input, params->input_len, params->output, params->output_len, TRUE );
}

static NTSTATUS key_symmetric_decrypt( void *args )
{
    const struct key_symmetric_decrypt_params *params = args;
    return sym_crypt( params->key, params->input, params->input_len, params->output, params->output_len, FALSE );
}

static NTSTATUS key_symmetric_get_tag( void *args )
{
    const struct key_symmetric_get_tag_params *params = args;
    struct sym_state *st;
    NTSTATUS status;

    if ((status = sym_init( params->key, &st ))) return status;
    if (st->kind != SYM_AES_GCM) return STATUS_NOT_SUPPORTED;
    if (!params->tag || params->len < 4 || params->len > 16) return STATUS_INVALID_PARAMETER;
    if (!st->gcm_done)
    {
        if ((status = gcm_start( params->key, st, MBEDTLS_GCM_ENCRYPT ))) return status;
        if (mbedtls_gcm_finish( &st->gcm, st->tag, sizeof(st->tag) )) return STATUS_INTERNAL_ERROR;
        st->gcm_done = 1;
    }
    memcpy( params->tag, st->tag, params->len );
    return STATUS_SUCCESS;
}

static NTSTATUS key_symmetric_destroy( void *args )
{
    sym_free( args );
    return STATUS_SUCCESS;
}

/* ================================ asymmetric ==================================================== */

enum asym_kind { ASYM_NONE, ASYM_RSA, ASYM_EC };

struct asym_state
{
    enum asym_kind kind;
    BOOL has_priv;
    mbedtls_rsa_context rsa;
    mbedtls_ecp_keypair ec;   /* grp, d (has_priv), Q */
    /* DH: the same layout as gnutls.c: BCRYPT_DH_KEY_BLOB + p, g, y (bitlen/8 each) and x (bitlen/8) */
    UCHAR *dh_pub;
    UCHAR *dh_priv;
};

static struct asym_state *asym_state( struct key *key )
{
    return (struct asym_state *)(ULONG_PTR)key->private[0];
}

static void asym_state_free( struct asym_state *st, ULONG bitlen )
{
    if (!st) return;
    mbedtls_rsa_free( &st->rsa );
    mbedtls_ecp_keypair_free( &st->ec );
    if (st->dh_priv) { mbedtls_platform_zeroize( st->dh_priv, bitlen / 8 ); free( st->dh_priv ); }
    free( st->dh_pub );
    free( st );
}

static struct asym_state *asym_state_alloc( void )
{
    struct asym_state *st = calloc( 1, sizeof(*st) );

    if (!st) return NULL;
    mbedtls_rsa_init( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
    mbedtls_ecp_keypair_init( &st->ec );
    return st;
}

/* the key's state, created empty if it has none */
static struct asym_state *asym_get( struct key *key )
{
    struct asym_state *st = asym_state( key );

    if (!st && (st = asym_state_alloc())) key->private[0] = (ULONG_PTR)st;
    return st;
}

/* replaces the key's RSA/EC material with st's; st is consumed */
static void asym_install( struct key *key, struct asym_state *st )
{
    struct asym_state *old = asym_state( key );

    if (old)
    {
        /* keep the DH blobs, which live in the same state */
        st->dh_pub = old->dh_pub;
        st->dh_priv = old->dh_priv;
        old->dh_pub = old->dh_priv = NULL;
        asym_state_free( old, key->u.a.bitlen );
    }
    key->private[0] = (ULONG_PTR)st;
}

static BOOL is_ecc( enum alg_id id )
{
    switch (id)
    {
    case ALG_ID_ECDH: case ALG_ID_ECDH_P256: case ALG_ID_ECDH_P384: case ALG_ID_ECDH_P521:
    case ALG_ID_ECDSA: case ALG_ID_ECDSA_P256: case ALG_ID_ECDSA_P384: case ALG_ID_ECDSA_P521:
        return TRUE;
    default:
        return FALSE;
    }
}

static BOOL is_ecdh( enum alg_id id )
{
    return id == ALG_ID_ECDH || id == ALG_ID_ECDH_P256 || id == ALG_ID_ECDH_P384 || id == ALG_ID_ECDH_P521;
}

/* curve of an ECC key: from the algorithm, or its curve_id for the generic ECDH/ECDSA algorithms */
static BOOL ecc_curve( const struct key *key, mbedtls_ecp_group_id *grp, ULONG *size )
{
    enum ecc_curve_id curve;

    switch (key->alg_id)
    {
    case ALG_ID_ECDH_P256: case ALG_ID_ECDSA_P256: curve = ECC_CURVE_P256R1; break;
    case ALG_ID_ECDH_P384: case ALG_ID_ECDSA_P384: curve = ECC_CURVE_P384R1; break;
    case ALG_ID_ECDH_P521: case ALG_ID_ECDSA_P521: curve = ECC_CURVE_P521R1; break;
    case ALG_ID_ECDH: case ALG_ID_ECDSA: curve = key->u.a.curve_id; break;
    default: return FALSE;
    }
    switch (curve)
    {
    case ECC_CURVE_P256R1: *grp = MBEDTLS_ECP_DP_SECP256R1; *size = 32; return TRUE;
    case ECC_CURVE_P384R1: *grp = MBEDTLS_ECP_DP_SECP384R1; *size = 48; return TRUE;
    case ECC_CURVE_P521R1: *grp = MBEDTLS_ECP_DP_SECP521R1; *size = 66; return TRUE;
    default: return FALSE;
    }
}

static DWORD ecc_magic( const struct key *key, ULONG size, BOOL private )
{
    if (is_ecdh( key->alg_id ))
    {
        if (size == 32) return private ? BCRYPT_ECDH_PRIVATE_P256_MAGIC : BCRYPT_ECDH_PUBLIC_P256_MAGIC;
        if (size == 48) return private ? BCRYPT_ECDH_PRIVATE_P384_MAGIC : BCRYPT_ECDH_PUBLIC_P384_MAGIC;
        return private ? BCRYPT_ECDH_PRIVATE_P521_MAGIC : BCRYPT_ECDH_PUBLIC_P521_MAGIC;
    }
    if (size == 32) return private ? BCRYPT_ECDSA_PRIVATE_P256_MAGIC : BCRYPT_ECDSA_PUBLIC_P256_MAGIC;
    if (size == 48) return private ? BCRYPT_ECDSA_PRIVATE_P384_MAGIC : BCRYPT_ECDSA_PUBLIC_P384_MAGIC;
    return private ? BCRYPT_ECDSA_PRIVATE_P521_MAGIC : BCRYPT_ECDSA_PUBLIC_P521_MAGIC;
}

static mbedtls_md_type_t get_md_from_id( const WCHAR *alg_id, BOOL *known )
{
    *known = TRUE;
    if (!wcscmp( alg_id, BCRYPT_SHA1_ALGORITHM ))   return MBEDTLS_MD_SHA1;
    if (!wcscmp( alg_id, BCRYPT_SHA256_ALGORITHM )) return MBEDTLS_MD_SHA256;
    if (!wcscmp( alg_id, BCRYPT_SHA384_ALGORITHM )) return MBEDTLS_MD_SHA384;
    if (!wcscmp( alg_id, BCRYPT_SHA512_ALGORITHM )) return MBEDTLS_MD_SHA512;
    if (!wcscmp( alg_id, BCRYPT_MD5_ALGORITHM ))    return MBEDTLS_MD_MD5;
    *known = FALSE;  /* MD2/MD4: not in this mbedTLS build */
    return MBEDTLS_MD_NONE;
}

static unsigned int md_size( mbedtls_md_type_t md )
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type( md );
    return info ? mbedtls_md_get_size( info ) : 0;
}

/* big-endian, left-padded with zeros to exactly len bytes */
static BOOL write_mpi( const mbedtls_mpi *X, UCHAR *dst, size_t len )
{
    return !mbedtls_mpi_write_binary( X, dst, len );
}

/* ---- DH ------------------------------------------------------------------------------------------ */

static ULONG dh_pubkey_len( const struct key *key )
{
    return sizeof(BCRYPT_DH_KEY_BLOB) + key->u.a.bitlen / 8 * 3;
}

static BOOL dh_alloc_pub( struct key *key, struct asym_state *st )
{
    if (!st->dh_pub) st->dh_pub = calloc( 1, dh_pubkey_len( key ));
    return st->dh_pub != NULL;
}

static BOOL dh_alloc_priv( struct key *key, struct asym_state *st )
{
    if (!st->dh_priv) st->dh_priv = calloc( 1, key->u.a.bitlen / 8 );
    return st->dh_priv != NULL;
}

static const unsigned char ffdhe2048_p[] = MBEDTLS_DHM_RFC7919_FFDHE2048_P_BIN;
static const unsigned char ffdhe3072_p[] = MBEDTLS_DHM_RFC7919_FFDHE3072_P_BIN;
static const unsigned char ffdhe4096_p[] = MBEDTLS_DHM_RFC7919_FFDHE4096_P_BIN;
static const unsigned char ffdhe6144_p[] = MBEDTLS_DHM_RFC7919_FFDHE6144_P_BIN;
static const unsigned char ffdhe8192_p[] = MBEDTLS_DHM_RFC7919_FFDHE8192_P_BIN;

/* p and g for a key without imported parameters, written into the public blob */
static NTSTATUS dh_make_params( struct key *key, UCHAR *p_out, UCHAR *g_out )
{
    ULONG len = key->u.a.bitlen / 8;
    const unsigned char *p = NULL;
    mbedtls_mpi P, G;
    NTSTATUS status = STATUS_SUCCESS;

    switch (key->u.a.bitlen)
    {
    case 2048: p = ffdhe2048_p; break;
    case 3072: p = ffdhe3072_p; break;
    case 4096: p = ffdhe4096_p; break;
    case 6144: p = ffdhe6144_p; break;
    case 8192: p = ffdhe8192_p; break;
    }
    if (p)
    {
        memcpy( p_out, p, len );
        memset( g_out, 0, len );
        g_out[len - 1] = 2;
        return STATUS_SUCCESS;
    }
    if (key->u.a.bitlen > 2048 || key->u.a.bitlen % 8)
    {
        FIXME( "DH group of %u bits not supported\n", (unsigned)key->u.a.bitlen );
        return STATUS_NOT_SUPPORTED;
    }

    /* a fresh safe prime p = 2q + 1 (slow, but only below 2048 bits) and g = 4, a square, so it generates
     * the subgroup of prime order q */
    WARN( "generating a %u-bit safe prime\n", (unsigned)key->u.a.bitlen );
    mbedtls_mpi_init( &P );
    mbedtls_mpi_init( &G );
    if (mbedtls_mpi_gen_prime( &P, key->u.a.bitlen, MBEDTLS_MPI_GEN_PRIME_FLAG_DH, RNG ) ||
        mbedtls_mpi_lset( &G, 4 ) || !write_mpi( &P, p_out, len ) || !write_mpi( &G, g_out, len ))
        status = STATUS_INTERNAL_ERROR;
    mbedtls_mpi_free( &P );
    mbedtls_mpi_free( &G );
    return status;
}

static NTSTATUS key_dh_generate( struct key *key )
{
    ULONG len = key->u.a.bitlen / 8;
    struct asym_state *st;
    mbedtls_mpi P, Pm1, G, X, Y;
    unsigned char *rnd = NULL;
    NTSTATUS status = STATUS_INTERNAL_ERROR;
    UCHAR *p, *g, *y;
    unsigned int i;

    if (key->u.a.flags & KEY_FLAG_FINALIZED)
    {
        WARN( "Key is already finalized.\n" );
        return STATUS_INVALID_HANDLE;
    }
    if (key->u.a.bitlen < 512 || key->u.a.bitlen > 8192 || key->u.a.bitlen % 8) return STATUS_NOT_SUPPORTED;
    if (!(st = asym_get( key )) || !dh_alloc_pub( key, st ) || !dh_alloc_priv( key, st )) return STATUS_NO_MEMORY;

    p = (UCHAR *)((BCRYPT_DH_KEY_BLOB *)st->dh_pub + 1);
    g = p + len;
    y = g + len;
    if (!(key->u.a.flags & KEY_FLAG_DH_PARAMS_SET))
    {
        if ((status = dh_make_params( key, p, g ))) return status;
        key->u.a.flags |= KEY_FLAG_DH_PARAMS_SET;
        status = STATUS_INTERNAL_ERROR;
    }

    mbedtls_mpi_init( &P ); mbedtls_mpi_init( &Pm1 ); mbedtls_mpi_init( &G );
    mbedtls_mpi_init( &X ); mbedtls_mpi_init( &Y );
    if (!(rnd = malloc( len ))) { status = STATUS_NO_MEMORY; goto done; }

    if (mbedtls_mpi_read_binary( &P, p, len ) || mbedtls_mpi_read_binary( &G, g, len )) goto done;
    if (mbedtls_mpi_cmp_int( &P, 3 ) < 0 || mbedtls_mpi_get_bit( &P, 0 ) != 1 || mbedtls_mpi_cmp_int( &G, 2 ) < 0)
    {
        ERR( "invalid DH parameters\n" );
        goto done;
    }
    if (mbedtls_mpi_sub_int( &Pm1, &P, 1 )) goto done;
    if (mbedtls_mpi_cmp_mpi( &G, &Pm1 ) >= 0) goto done;

    for (i = 0; i < 3; i++)
    {
        if (hz_drbg_random( &drbg, rnd, len )) goto done;
        if (mbedtls_mpi_read_binary( &X, rnd, len ) || mbedtls_mpi_mod_mpi( &X, &X, &P ) ||
            mbedtls_mpi_exp_mod( &Y, &G, &X, &P, NULL ))
            goto done;
        if (mbedtls_mpi_cmp_int( &Y, 1 )) break;
    }
    if (i == 3)
    {
        ERR( "Could not generate key after 3 iterations.\n" );
        goto done;
    }
    if (mbedtls_mpi_cmp_mpi( &Y, &Pm1 ) >= 0)
    {
        ERR( "pubkey > p - 1.\n" );
        goto done;
    }
    if (!write_mpi( &X, st->dh_priv, len ) || !write_mpi( &Y, y, len )) goto done;
    key->u.a.flags |= KEY_FLAG_FINALIZED;
    status = STATUS_SUCCESS;

done:
    if (rnd) { mbedtls_platform_zeroize( rnd, len ); free( rnd ); }
    mbedtls_mpi_free( &P ); mbedtls_mpi_free( &Pm1 ); mbedtls_mpi_free( &G );
    mbedtls_mpi_free( &X ); mbedtls_mpi_free( &Y );
    return status;
}

/* ---- generate ------------------------------------------------------------------------------------- */

static NTSTATUS key_asymmetric_generate( void *args )
{
    struct key *key = args;
    struct asym_state *st, *cur;
    mbedtls_ecp_group_id grp;
    NTSTATUS status;
    ULONG size;

    if (key->alg_id == ALG_ID_DH)
    {
        pthread_mutex_lock( &asym_lock );
        status = key_dh_generate( key );
        pthread_mutex_unlock( &asym_lock );
        return status;
    }

    cur = asym_state( key );
    if (cur && cur->has_priv) return STATUS_INVALID_HANDLE;

    if (key->alg_id == ALG_ID_RSA || key->alg_id == ALG_ID_RSA_SIGN)
    {
        ULONG bitlen = key->u.a.bitlen;
        int err;

        if (bitlen < 512 || bitlen > 8192 || bitlen % 2)
        {
            FIXME( "RSA key size %u not supported\n", (unsigned)bitlen );
            return STATUS_NOT_SUPPORTED;
        }
        if (!(st = asym_state_alloc())) return STATUS_NO_MEMORY;
        /* generated without the lock: the context is not reachable from any other thread yet */
        if ((err = mbedtls_rsa_gen_key( &st->rsa, RNG, bitlen, 65537 )))
        {
            ERR( "mbedtls_rsa_gen_key failed: -0x%x\n", -err );
            asym_state_free( st, 0 );
            return STATUS_INTERNAL_ERROR;
        }
        st->kind = ASYM_RSA;
    }
    else if (is_ecc( key->alg_id ))
    {
        if (!ecc_curve( key, &grp, &size ))
        {
            FIXME( "unsupported ECDH/ECDSA curve %u\n", key->u.a.curve_id );
            return STATUS_INVALID_PARAMETER;
        }
        if (!(st = asym_state_alloc())) return STATUS_NO_MEMORY;
        if (mbedtls_ecp_gen_key( grp, &st->ec, RNG ))
        {
            asym_state_free( st, 0 );
            return STATUS_INTERNAL_ERROR;
        }
        st->kind = ASYM_EC;
    }
    else
    {
        FIXME( "algorithm %u not supported\n", key->alg_id );  /* DSA */
        return STATUS_NOT_SUPPORTED;
    }

    st->has_priv = TRUE;
    pthread_mutex_lock( &asym_lock );
    asym_install( key, st );
    pthread_mutex_unlock( &asym_lock );
    return STATUS_SUCCESS;
}

/* ---- export --------------------------------------------------------------------------------------- */

static NTSTATUS export_rsa( struct key *key, struct asym_state *st, ULONG flags, UCHAR *buf, ULONG len,
                            ULONG *ret_len )
{
    BCRYPT_RSAKEY_BLOB *blob = (BCRYPT_RSAKEY_BLOB *)buf;
    ULONG size = len_from_bitlen( key->u.a.bitlen ), half = size / 2, e_len, total;
    BOOL public = flags & KEY_EXPORT_FLAG_PUBLIC, full = !public && (flags & KEY_EXPORT_FLAG_RSA_FULL);
    mbedtls_mpi N, P, Q, D, E, DP, DQ, QP;
    NTSTATUS status = STATUS_INTERNAL_ERROR;
    UCHAR *dst;

    if (st->kind != ASYM_RSA || (!public && !st->has_priv)) return STATUS_INVALID_PARAMETER;
    if (!ret_len) return STATUS_INVALID_PARAMETER;

    mbedtls_mpi_init( &N ); mbedtls_mpi_init( &P ); mbedtls_mpi_init( &Q ); mbedtls_mpi_init( &D );
    mbedtls_mpi_init( &E ); mbedtls_mpi_init( &DP ); mbedtls_mpi_init( &DQ ); mbedtls_mpi_init( &QP );

    if (mbedtls_rsa_export( &st->rsa, &N, public ? NULL : &P, public ? NULL : &Q, public ? NULL : &D, &E ))
        goto done;
    if (full && mbedtls_rsa_export_crt( &st->rsa, &DP, &DQ, &QP )) goto done;

    e_len = mbedtls_mpi_size( &E );
    total = sizeof(*blob) + e_len + size;
    if (!public) total += 2 * half;
    if (full) total += 3 * half + size;
    *ret_len = total;
    status = STATUS_SUCCESS;
    if (!buf || len < total) goto done;

    status = STATUS_INTERNAL_ERROR;
    dst = (UCHAR *)(blob + 1);
    if (!write_mpi( &E, dst, e_len )) goto done;
    dst += e_len;
    if (!write_mpi( &N, dst, size )) goto done;
    dst += size;
    if (!public)
    {
        if (!write_mpi( &P, dst, half ) || !write_mpi( &Q, dst + half, half )) goto done;
        dst += 2 * half;
    }
    if (full)
    {
        if (!write_mpi( &DP, dst, half ) || !write_mpi( &DQ, dst + half, half ) ||
            !write_mpi( &QP, dst + 2 * half, half ) || !write_mpi( &D, dst + 3 * half, size ))
            goto done;
    }
    blob->Magic       = public ? BCRYPT_RSAPUBLIC_MAGIC : full ? BCRYPT_RSAFULLPRIVATE_MAGIC : BCRYPT_RSAPRIVATE_MAGIC;
    blob->BitLength   = key->u.a.bitlen;
    blob->cbPublicExp = e_len;
    blob->cbModulus   = size;
    blob->cbPrime1    = public ? 0 : half;
    blob->cbPrime2    = public ? 0 : half;
    status = STATUS_SUCCESS;

done:
    if (status && buf && len >= *ret_len) mbedtls_platform_zeroize( buf, *ret_len );
    mbedtls_mpi_free( &N ); mbedtls_mpi_free( &P ); mbedtls_mpi_free( &Q ); mbedtls_mpi_free( &D );
    mbedtls_mpi_free( &E ); mbedtls_mpi_free( &DP ); mbedtls_mpi_free( &DQ ); mbedtls_mpi_free( &QP );
    return status;
}

static NTSTATUS export_ecc( struct key *key, struct asym_state *st, BOOL public, UCHAR *buf, ULONG len,
                            ULONG *ret_len )
{
    BCRYPT_ECCKEY_BLOB *blob = (BCRYPT_ECCKEY_BLOB *)buf;
    mbedtls_ecp_group_id grp;
    ULONG size, total;
    UCHAR *dst;

    if (!ecc_curve( key, &grp, &size ))
    {
        FIXME( "unsupported curve %u\n", key->u.a.curve_id );
        return STATUS_NOT_IMPLEMENTED;
    }
    if (st->kind != ASYM_EC || st->ec.grp.id != grp || (!public && !st->has_priv)) return STATUS_INVALID_PARAMETER;
    if (!ret_len) return STATUS_INVALID_PARAMETER;

    total = sizeof(*blob) + size * (public ? 2 : 3);
    *ret_len = total;
    if (!buf || len < total) return STATUS_SUCCESS;

    dst = (UCHAR *)(blob + 1);
    if (!write_mpi( &st->ec.Q.X, dst, size ) || !write_mpi( &st->ec.Q.Y, dst + size, size ) ||
        (!public && !write_mpi( &st->ec.d, dst + 2 * size, size )))
    {
        mbedtls_platform_zeroize( buf, total );
        return STATUS_INTERNAL_ERROR;
    }
    blob->dwMagic = ecc_magic( key, size, !public );
    blob->cbKey   = size;
    return STATUS_SUCCESS;
}

static NTSTATUS export_dh( struct key *key, struct asym_state *st, ULONG flags, UCHAR *buf, ULONG len,
                           ULONG *ret_len )
{
    ULONG klen = key->u.a.bitlen / 8;

    if (flags & KEY_EXPORT_FLAG_DH_PARAMETERS)
    {
        BCRYPT_DH_PARAMETER_HEADER *h = (BCRYPT_DH_PARAMETER_HEADER *)buf;
        ULONG data_size = sizeof(*h) + klen * 2;

        if (!st || !st->dh_pub) return STATUS_INVALID_HANDLE;
        if (ret_len) *ret_len = data_size;
        if (!buf) return STATUS_SUCCESS;
        if (len < data_size) return STATUS_BUFFER_TOO_SMALL;
        h->cbLength = data_size;
        h->dwMagic = BCRYPT_DH_PARAMETERS_MAGIC;
        h->cbKeyLength = klen;
        memcpy( h + 1, (BCRYPT_DH_KEY_BLOB *)st->dh_pub + 1, klen * 2 );
    }
    else
    {
        BCRYPT_DH_KEY_BLOB *h = (BCRYPT_DH_KEY_BLOB *)buf;
        BOOL private = !(flags & KEY_EXPORT_FLAG_PUBLIC);

        if (!st || !st->dh_pub || (private && !st->dh_priv)) return STATUS_INVALID_HANDLE;
        if (!ret_len) return STATUS_INVALID_PARAMETER;
        *ret_len = dh_pubkey_len( key ) + (private ? klen : 0);
        if (!buf || len < *ret_len) return STATUS_SUCCESS;  /* as gnutls.c: the PE side checks the size */

        memcpy( buf, st->dh_pub, dh_pubkey_len( key ));
        if (private) memcpy( buf + dh_pubkey_len( key ), st->dh_priv, klen );
        h->dwMagic = private ? BCRYPT_DH_PRIVATE_MAGIC : BCRYPT_DH_PUBLIC_MAGIC;
        h->cbKey = klen;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS key_asymmetric_export( void *args )
{
    const struct key_asymmetric_export_params *params = args;
    struct key *key = params->key;
    struct asym_state *st;
    NTSTATUS status;

    if (!(key->u.a.flags & KEY_FLAG_FINALIZED)) return STATUS_INVALID_HANDLE;

    pthread_mutex_lock( &asym_lock );
    st = asym_state( key );
    switch (key->alg_id)
    {
    case ALG_ID_ECDH: case ALG_ID_ECDH_P256: case ALG_ID_ECDH_P384: case ALG_ID_ECDH_P521:
    case ALG_ID_ECDSA: case ALG_ID_ECDSA_P256: case ALG_ID_ECDSA_P384: case ALG_ID_ECDSA_P521:
        status = st ? export_ecc( key, st, params->flags & KEY_EXPORT_FLAG_PUBLIC, params->buf, params->len,
                                  params->ret_len ) : STATUS_INVALID_PARAMETER;
        break;
    case ALG_ID_RSA:
    case ALG_ID_RSA_SIGN:
        status = st ? export_rsa( key, st, params->flags, params->buf, params->len, params->ret_len )
                    : STATUS_INVALID_PARAMETER;
        break;
    case ALG_ID_DH:
        status = export_dh( key, st, params->flags, params->buf, params->len, params->ret_len );
        break;
    default:
        FIXME( "algorithm %u not supported\n", key->alg_id );  /* DSA */
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    pthread_mutex_unlock( &asym_lock );
    return status;
}

/* ---- import --------------------------------------------------------------------------------------- */

static NTSTATUS import_rsa( struct key *key, BOOL public, const UCHAR *buf, ULONG len )
{
    const BCRYPT_RSAKEY_BLOB *blob = (const BCRYPT_RSAKEY_BLOB *)buf;
    const UCHAR *e, *m, *p, *q;
    struct asym_state *st;
    UINT64 need;
    int err;

    if (!buf || len < sizeof(*blob)) return STATUS_INVALID_PARAMETER;
    need = (UINT64)sizeof(*blob) + blob->cbPublicExp + blob->cbModulus;
    if (!public) need += (UINT64)blob->cbPrime1 + blob->cbPrime2;
    if (need > len || !blob->cbPublicExp || !blob->cbModulus || (!public && (!blob->cbPrime1 || !blob->cbPrime2)))
        return STATUS_INVALID_PARAMETER;
    if (blob->cbModulus > MBEDTLS_MPI_MAX_SIZE) return STATUS_NOT_SUPPORTED;

    e = (const UCHAR *)(blob + 1);
    m = e + blob->cbPublicExp;
    p = m + blob->cbModulus;
    q = p + blob->cbPrime1;

    if (!(st = asym_state_alloc())) return STATUS_NO_MEMORY;
    st->kind = ASYM_RSA;
    if (public)
        err = mbedtls_rsa_import_raw( &st->rsa, m, blob->cbModulus, NULL, 0, NULL, 0, NULL, 0, e, blob->cbPublicExp ) ||
              mbedtls_rsa_complete( &st->rsa ) || mbedtls_rsa_check_pubkey( &st->rsa );
    else
        err = mbedtls_rsa_import_raw( &st->rsa, m, blob->cbModulus, p, blob->cbPrime1, q, blob->cbPrime2, NULL, 0,
                                      e, blob->cbPublicExp ) ||
              mbedtls_rsa_complete( &st->rsa ) || mbedtls_rsa_check_privkey( &st->rsa );
    /* the exports write the modulus in len_from_bitlen( bitlen ) bytes */
    if (!err && mbedtls_rsa_get_len( &st->rsa ) > len_from_bitlen( key->u.a.bitlen )) err = 1;
    if (err)
    {
        WARN( "invalid RSA key blob\n" );
        asym_state_free( st, 0 );
        return STATUS_INVALID_PARAMETER;
    }
    st->has_priv = !public;
    asym_install( key, st );
    return STATUS_SUCCESS;
}

static NTSTATUS import_ecc( struct key *key, BOOL public, const UCHAR *buf, ULONG len )
{
    const BCRYPT_ECCKEY_BLOB *blob = (const BCRYPT_ECCKEY_BLOB *)buf;
    mbedtls_ecp_group_id grp;
    struct asym_state *st;
    const UCHAR *x, *y, *d;
    ULONG size;
    int err;

    if (!ecc_curve( key, &grp, &size ))
    {
        FIXME( "algorithm %u not yet supported\n", key->alg_id );
        return STATUS_NOT_IMPLEMENTED;
    }
    if (!buf || len < sizeof(*blob) || blob->cbKey != size ||
        (UINT64)len < (UINT64)sizeof(*blob) + (UINT64)size * (public ? 2 : 3))
        return STATUS_INVALID_PARAMETER;
    x = (const UCHAR *)(blob + 1);
    y = x + size;
    d = y + size;

    if (!(st = asym_state_alloc())) return STATUS_NO_MEMORY;
    st->kind = ASYM_EC;
    err = mbedtls_ecp_group_load( &st->ec.grp, grp );
    if (!err && public)
    {
        err = mbedtls_mpi_read_binary( &st->ec.Q.X, x, size ) || mbedtls_mpi_read_binary( &st->ec.Q.Y, y, size ) ||
              mbedtls_mpi_lset( &st->ec.Q.Z, 1 ) || mbedtls_ecp_check_pubkey( &st->ec.grp, &st->ec.Q );
    }
    else if (!err)
    {
        mbedtls_mpi X, Y;

        /* Q from d; the blob's X and Y are only compared */
        err = mbedtls_mpi_read_binary( &st->ec.d, d, size ) || mbedtls_ecp_check_privkey( &st->ec.grp, &st->ec.d ) ||
              mbedtls_ecp_mul( &st->ec.grp, &st->ec.Q, &st->ec.d, &st->ec.grp.G, RNG );
        mbedtls_mpi_init( &X );
        mbedtls_mpi_init( &Y );
        if (!err && !mbedtls_mpi_read_binary( &X, x, size ) && !mbedtls_mpi_read_binary( &Y, y, size ) &&
            (mbedtls_mpi_cmp_int( &X, 0 ) || mbedtls_mpi_cmp_int( &Y, 0 )) &&
            (mbedtls_mpi_cmp_mpi( &X, &st->ec.Q.X ) || mbedtls_mpi_cmp_mpi( &Y, &st->ec.Q.Y )))
            WARN( "ECC private blob: public point does not match the private key, using d*G\n" );
        mbedtls_mpi_free( &X );
        mbedtls_mpi_free( &Y );
    }
    if (err)
    {
        WARN( "invalid ECC key blob\n" );
        asym_state_free( st, 0 );
        return STATUS_INVALID_PARAMETER;
    }
    st->has_priv = !public;
    asym_install( key, st );
    return STATUS_SUCCESS;
}

static NTSTATUS import_dh( struct key *key, ULONG flags, const UCHAR *buf, ULONG len )
{
    ULONG klen = key->u.a.bitlen / 8;
    struct asym_state *st;

    if (key->u.a.flags & KEY_FLAG_FINALIZED)
    {
        ERR( "Key is already finalized.\n" );
        return STATUS_INVALID_HANDLE;
    }
    if (key->u.a.bitlen < 512 || key->u.a.bitlen > 8192 || key->u.a.bitlen % 8) return STATUS_NOT_SUPPORTED;

    if (flags & KEY_IMPORT_FLAG_DH_PARAMETERS)
    {
        const BCRYPT_DH_PARAMETER_HEADER *h = (const BCRYPT_DH_PARAMETER_HEADER *)buf;
        ULONG param_size = sizeof(*h) + klen * 2;

        if (len < param_size) return STATUS_BUFFER_TOO_SMALL;
        if (!h || h->cbLength != param_size || h->dwMagic != BCRYPT_DH_PARAMETERS_MAGIC || h->cbKeyLength != klen)
            return STATUS_INVALID_PARAMETER;
        if (!(st = asym_get( key )) || !dh_alloc_pub( key, st )) return STATUS_NO_MEMORY;
        memcpy( (BCRYPT_DH_KEY_BLOB *)st->dh_pub + 1, h + 1, klen * 2 );
        key->u.a.flags |= KEY_FLAG_DH_PARAMS_SET;
    }
    else
    {
        const BCRYPT_DH_KEY_BLOB *h = (const BCRYPT_DH_KEY_BLOB *)buf;
        BOOL private = !(flags & KEY_IMPORT_FLAG_PUBLIC);
        UINT64 size;

        if (!h || len < sizeof(*h)) return STATUS_INVALID_PARAMETER;
        if (h->dwMagic != (private ? BCRYPT_DH_PRIVATE_MAGIC : BCRYPT_DH_PUBLIC_MAGIC))
        {
            WARN( "unexpected dwMagic %#x.\n", (int)h->dwMagic );
            return STATUS_INVALID_PARAMETER;
        }
        size = sizeof(*h) + (UINT64)h->cbKey * 3;
        if (private) size += h->cbKey;
        if (len != size) return STATUS_INVALID_PARAMETER;
        if ((UINT64)h->cbKey * 8 < 512) return STATUS_INVALID_PARAMETER;
        /* the blobs here are sized from the key's bitlen */
        if (h->cbKey != klen) return STATUS_INVALID_PARAMETER;

        if (!(st = asym_get( key )) || !dh_alloc_pub( key, st ) || (private && !dh_alloc_priv( key, st )))
            return STATUS_NO_MEMORY;
        memcpy( st->dh_pub, buf, dh_pubkey_len( key ));
        key->u.a.flags |= KEY_FLAG_DH_PARAMS_SET;
        if (private) memcpy( st->dh_priv, buf + sizeof(*h) + klen * 3, klen );
        key->u.a.flags |= KEY_FLAG_FINALIZED;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS key_asymmetric_import( void *args )
{
    const struct key_asymmetric_import_params *params = args;
    struct key *key = params->key;
    BOOL public = params->flags & KEY_IMPORT_FLAG_PUBLIC;
    NTSTATUS status;

    pthread_mutex_lock( &asym_lock );
    if (is_ecc( key->alg_id )) status = import_ecc( key, public, params->buf, params->len );
    else if (key->alg_id == ALG_ID_RSA || key->alg_id == ALG_ID_RSA_SIGN)
        status = import_rsa( key, public, params->buf, params->len );
    else if (key->alg_id == ALG_ID_DH) status = import_dh( key, params->flags, params->buf, params->len );
    else
    {
        FIXME( "algorithm %u not supported\n", key->alg_id );  /* DSA */
        status = STATUS_NOT_SUPPORTED;
    }
    pthread_mutex_unlock( &asym_lock );
    return status;
}

/* ---- sign / verify -------------------------------------------------------------------------------- */

static NTSTATUS sign_ecdsa( struct key *key, struct asym_state *st, const struct key_asymmetric_sign_params *params )
{
    mbedtls_ecp_group_id grp;
    mbedtls_mpi r, s;
    NTSTATUS status = STATUS_INTERNAL_ERROR;
    ULONG size;

    /* the digest is found from the hash length, and checked against the padding's */
    switch (params->input_len)
    {
    case 20: case 32: case 48: case 64: break;
    default:
        FIXME( "hash size %u not yet supported\n", params->input_len );
        return STATUS_INVALID_PARAMETER;
    }
    if (params->flags == BCRYPT_PAD_PKCS1)
    {
        BCRYPT_PKCS1_PADDING_INFO *pad = params->padding;
        BOOL known;

        if (pad && pad->pszAlgId && md_size( get_md_from_id( pad->pszAlgId, &known )) != params->input_len)
        {
            WARN( "incorrect hashing algorithm %s\n", debugstr_w(pad->pszAlgId) );
            return STATUS_INVALID_PARAMETER;
        }
    }
    if (!ecc_curve( key, &grp, &size )) return STATUS_NOT_SUPPORTED;
    if (!params->ret_len) return STATUS_INVALID_PARAMETER;
    if (!params->output)
    {
        *params->ret_len = 2 * size;
        return STATUS_SUCCESS;
    }
    if (!st || st->kind != ASYM_EC || !st->has_priv || st->ec.grp.id != grp) return STATUS_INVALID_PARAMETER;
    if (!params->input) return STATUS_INVALID_PARAMETER;
    *params->ret_len = 2 * size;
    if (params->output_len < 2 * size) return STATUS_BUFFER_TOO_SMALL;

    mbedtls_mpi_init( &r );
    mbedtls_mpi_init( &s );
    if (!mbedtls_ecdsa_sign( &st->ec.grp, &r, &s, &st->ec.d, params->input, params->input_len, RNG ) &&
        write_mpi( &r, params->output, size ) && write_mpi( &s, params->output + size, size ))
        status = STATUS_SUCCESS;
    mbedtls_mpi_free( &r );
    mbedtls_mpi_free( &s );
    return status;
}

static NTSTATUS sign_rsa( struct key *key, struct asym_state *st, const struct key_asymmetric_sign_params *params )
{
    mbedtls_md_type_t md = MBEDTLS_MD_NONE;
    unsigned char *sig;
    BOOL pss = FALSE, known;
    size_t rsa_len;
    int err;

    if (params->flags == BCRYPT_PAD_PKCS1)
    {
        BCRYPT_PKCS1_PADDING_INFO *pad = params->padding;

        if (!pad)
        {
            WARN( "padding info not found\n" );
            return STATUS_INVALID_PARAMETER;
        }
        if (pad->pszAlgId && (md = get_md_from_id( pad->pszAlgId, &known ), !known))
        {
            FIXME( "hash algorithm %s not recognized\n", debugstr_w(pad->pszAlgId) );
            return STATUS_NOT_SUPPORTED;
        }
    }
    else if (params->flags == BCRYPT_PAD_PSS)
    {
        BCRYPT_PSS_PADDING_INFO *pad = params->padding;

        if (!pad || !pad->pszAlgId)
        {
            WARN( "padding info not found\n" );
            return STATUS_INVALID_PARAMETER;
        }
        if ((md = get_md_from_id( pad->pszAlgId, &known ), !known))
        {
            FIXME( "hash algorithm %s not recognized\n", debugstr_w(pad->pszAlgId) );
            return STATUS_NOT_SUPPORTED;
        }
        pss = TRUE;
    }
    else if (!params->flags)
    {
        WARN( "invalid flags %#x\n", params->flags );
        return STATUS_INVALID_PARAMETER;
    }
    else
    {
        FIXME( "flags %#x not implemented\n", params->flags );
        return STATUS_NOT_IMPLEMENTED;
    }

    if (!params->ret_len) return STATUS_INVALID_PARAMETER;
    if (!params->output)
    {
        *params->ret_len = len_from_bitlen( key->u.a.bitlen );
        return STATUS_SUCCESS;
    }
    if (!st || st->kind != ASYM_RSA || !st->has_priv) return STATUS_INVALID_PARAMETER;
    /* mbedTLS reads md_size( md ) bytes of hash whatever hashlen says */
    if (md != MBEDTLS_MD_NONE && params->input_len != md_size( md )) return STATUS_INVALID_PARAMETER;
    if (!params->input && params->input_len) return STATUS_INVALID_PARAMETER;

    rsa_len = mbedtls_rsa_get_len( &st->rsa );
    *params->ret_len = rsa_len;
    if (params->output_len < rsa_len) return STATUS_BUFFER_TOO_SMALL;
    if (!(sig = malloc( rsa_len ))) return STATUS_NO_MEMORY;

    if (pss)
    {
        BCRYPT_PSS_PADDING_INFO *pad = params->padding;

        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V21, md );
        err = mbedtls_rsa_rsassa_pss_sign_ext( &st->rsa, RNG, md, params->input_len, params->input, pad->cbSalt, sig );
    }
    else
    {
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        err = mbedtls_rsa_rsassa_pkcs1_v15_sign( &st->rsa, RNG, MBEDTLS_RSA_PRIVATE, md, params->input_len,
                                                 params->input, sig );
    }
    mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
    if (!err) memcpy( params->output, sig, rsa_len );
    free( sig );
    if (err)
    {
        WARN( "RSA sign failed: -0x%x\n", -err );
        return err == MBEDTLS_ERR_RSA_BAD_INPUT_DATA ? STATUS_INVALID_PARAMETER : STATUS_INTERNAL_ERROR;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS key_asymmetric_sign( void *args )
{
    const struct key_asymmetric_sign_params *params = args;
    struct key *key = params->key;
    NTSTATUS status;

    if (key->alg_id == ALG_ID_DSA)
    {
        FIXME( "DSA not supported\n" );
        return STATUS_NOT_SUPPORTED;
    }
    if (key->alg_id == ALG_ID_ECDH || key->alg_id == ALG_ID_ECDH_P256 || key->alg_id == ALG_ID_ECDH_P384 ||
        key->alg_id == ALG_ID_ECDH_P521 || key->alg_id == ALG_ID_DH)
        return STATUS_NOT_SUPPORTED;

    pthread_mutex_lock( &asym_lock );
    if (is_ecc( key->alg_id )) status = sign_ecdsa( key, asym_state( key ), params );
    else if (key->alg_id == ALG_ID_RSA || key->alg_id == ALG_ID_RSA_SIGN)
        status = sign_rsa( key, asym_state( key ), params );
    else if (params->flags == BCRYPT_PAD_PSS)
    {
        FIXME( "BCRYPT_PAD_PSS not supported for key algorithm %u\n", key->alg_id );
        status = STATUS_NOT_SUPPORTED;
    }
    else status = STATUS_NOT_SUPPORTED;
    pthread_mutex_unlock( &asym_lock );
    return status;
}

static NTSTATUS verify_ecdsa( struct key *key, struct asym_state *st, const struct key_asymmetric_verify_params *params )
{
    mbedtls_ecp_group_id grp;
    mbedtls_mpi r, s;
    NTSTATUS status = STATUS_INVALID_SIGNATURE;
    ULONG size;

    if (params->flags) FIXME( "flags %#x not supported\n", params->flags );
    /* only the hash size must match, not the actual hash function */
    switch (params->hash_len)
    {
    case 20: case 32: case 48: case 64: break;
    default:
        FIXME( "hash size %u not yet supported\n", params->hash_len );
        return STATUS_INVALID_SIGNATURE;
    }
    if (!ecc_curve( key, &grp, &size )) return STATUS_NOT_IMPLEMENTED;
    if (!st || st->kind != ASYM_EC || st->ec.grp.id != grp) return STATUS_INVALID_HANDLE;
    if (!params->hash || !params->signature || params->signature_len != 2 * size) return STATUS_INVALID_SIGNATURE;

    mbedtls_mpi_init( &r );
    mbedtls_mpi_init( &s );
    if (!mbedtls_mpi_read_binary( &r, params->signature, size ) &&
        !mbedtls_mpi_read_binary( &s, params->signature + size, size ) &&
        !mbedtls_ecdsa_verify( &st->ec.grp, params->hash, params->hash_len, &st->ec.Q, &r, &s ))
        status = STATUS_SUCCESS;
    mbedtls_mpi_free( &r );
    mbedtls_mpi_free( &s );
    return status;
}

static NTSTATUS verify_rsa( struct key *key, struct asym_state *st, const struct key_asymmetric_verify_params *params )
{
    mbedtls_md_type_t md = MBEDTLS_MD_NONE;
    BOOL known;
    int err;

    if (params->flags & BCRYPT_PAD_PKCS1)
    {
        BCRYPT_PKCS1_PADDING_INFO *info = params->padding;

        if (!info) return STATUS_INVALID_PARAMETER;
        if (info->pszAlgId && (md = get_md_from_id( info->pszAlgId, &known ), !known))
        {
            FIXME( "hash algorithm %s not supported\n", debugstr_w(info->pszAlgId) );
            return STATUS_NOT_SUPPORTED;
        }
    }
    else if (params->flags & BCRYPT_PAD_PSS)
    {
        BCRYPT_PSS_PADDING_INFO *info = params->padding;

        if (!info) return STATUS_INVALID_PARAMETER;
        if (!info->pszAlgId) return STATUS_INVALID_SIGNATURE;
        if ((md = get_md_from_id( info->pszAlgId, &known ), !known))
        {
            FIXME( "hash algorithm %s not supported\n", debugstr_w(info->pszAlgId) );
            return STATUS_NOT_SUPPORTED;
        }
    }
    else return STATUS_INVALID_PARAMETER;

    if (!st || st->kind != ASYM_RSA) return STATUS_INVALID_HANDLE;
    /* mbedTLS reads exactly the modulus length of signature and md_size( md ) bytes of hash */
    if (!params->signature || params->signature_len != mbedtls_rsa_get_len( &st->rsa )) return STATUS_INVALID_SIGNATURE;
    if (md != MBEDTLS_MD_NONE && params->hash_len != md_size( md )) return STATUS_INVALID_SIGNATURE;
    if (!params->hash && params->hash_len) return STATUS_INVALID_SIGNATURE;

    if (params->flags & BCRYPT_PAD_PKCS1)
    {
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        err = mbedtls_rsa_rsassa_pkcs1_v15_verify( &st->rsa, NULL, NULL, MBEDTLS_RSA_PUBLIC, md, params->hash_len,
                                                   params->hash, params->signature );
    }
    else
    {
        BCRYPT_PSS_PADDING_INFO *info = params->padding;

        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V21, md );
        err = mbedtls_rsa_rsassa_pss_verify_ext( &st->rsa, NULL, NULL, MBEDTLS_RSA_PUBLIC, md, params->hash_len,
                                                 params->hash, md, info->cbSalt, params->signature );
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
    }
    return err ? STATUS_INVALID_SIGNATURE : STATUS_SUCCESS;
}

static NTSTATUS key_asymmetric_verify( void *args )
{
    const struct key_asymmetric_verify_params *params = args;
    struct key *key = params->key;
    NTSTATUS status;

    pthread_mutex_lock( &asym_lock );
    if (is_ecc( key->alg_id ) && !is_ecdh( key->alg_id )) status = verify_ecdsa( key, asym_state( key ), params );
    else if (key->alg_id == ALG_ID_RSA || key->alg_id == ALG_ID_RSA_SIGN)
        status = verify_rsa( key, asym_state( key ), params );
    else
    {
        FIXME( "algorithm %u not supported\n", key->alg_id );  /* DSA */
        status = STATUS_NOT_SUPPORTED;
    }
    pthread_mutex_unlock( &asym_lock );
    return status;
}

/* ---- encrypt / decrypt ---------------------------------------------------------------------------- */

static NTSTATUS get_oaep( void *padding, mbedtls_md_type_t *md, const UCHAR **label, size_t *label_len )
{
    BCRYPT_OAEP_PADDING_INFO *pad = padding;
    BOOL known;

    if (!pad || !pad->pszAlgId)
    {
        WARN( "padding info not found\n" );
        return STATUS_INVALID_PARAMETER;
    }
    if ((*md = get_md_from_id( pad->pszAlgId, &known ), !known))
    {
        FIXME( "hash algorithm %s not recognized\n", debugstr_w(pad->pszAlgId) );
        return STATUS_NOT_SUPPORTED;
    }
    if (!pad->pbLabel && pad->cbLabel) return STATUS_INVALID_PARAMETER;
    *label = pad->pbLabel;
    *label_len = pad->cbLabel;
    return STATUS_SUCCESS;
}

static NTSTATUS key_asymmetric_encrypt( void *args )
{
    const struct key_asymmetric_encrypt_params *params = args;
    struct key *key = params->key;
    struct asym_state *st;
    const UCHAR *label = NULL;
    size_t label_len = 0, rsa_len;
    mbedtls_md_type_t md;
    unsigned char *out;
    NTSTATUS status;
    int err;

    if (key->alg_id != ALG_ID_RSA) return STATUS_NOT_SUPPORTED;
    if (!params->ret_len) return STATUS_INVALID_PARAMETER;

    pthread_mutex_lock( &asym_lock );
    st = asym_state( key );
    if (!st || st->kind != ASYM_RSA) { status = STATUS_INVALID_HANDLE; goto done; }

    rsa_len = mbedtls_rsa_get_len( &st->rsa );
    if (!params->output || len_from_bitlen( key->u.a.bitlen ) > params->output_len || rsa_len > params->output_len)
    {
        *params->ret_len = len_from_bitlen( key->u.a.bitlen );
        status = !params->output ? STATUS_SUCCESS : STATUS_BUFFER_TOO_SMALL;
        goto done;
    }
    if (!params->input && params->input_len) { status = STATUS_INVALID_PARAMETER; goto done; }
    if (!(out = malloc( rsa_len ))) { status = STATUS_NO_MEMORY; goto done; }

    switch (params->flags)
    {
    case BCRYPT_PAD_NONE:
        /* raw RSA: exactly one modulus-sized block */
        if (params->input_len != rsa_len) { status = STATUS_INVALID_PARAMETER; break; }
        err = mbedtls_rsa_public( &st->rsa, params->input, out );
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    case BCRYPT_PAD_PKCS1:
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        err = mbedtls_rsa_rsaes_pkcs1_v15_encrypt( &st->rsa, RNG, MBEDTLS_RSA_PUBLIC, params->input_len,
                                                   params->input, out );
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    case BCRYPT_PAD_OAEP:
        if ((status = get_oaep( params->padding, &md, &label, &label_len ))) break;
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V21, md );
        err = mbedtls_rsa_rsaes_oaep_encrypt( &st->rsa, RNG, MBEDTLS_RSA_PUBLIC, label, label_len,
                                              params->input_len, params->input, out );
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    default:
        FIXME( "flags %#x not supported\n", (unsigned)params->flags );
        status = STATUS_INVALID_PARAMETER;
        break;
    }
    if (!status)
    {
        memcpy( params->output, out, rsa_len );
        *params->ret_len = rsa_len;
    }
    free( out );

done:
    pthread_mutex_unlock( &asym_lock );
    return status;
}

static NTSTATUS key_asymmetric_decrypt( void *args )
{
    const struct key_asymmetric_decrypt_params *params = args;
    struct key *key = params->key;
    struct asym_state *st;
    const UCHAR *label = NULL;
    size_t label_len = 0, rsa_len = 0, olen = 0;
    mbedtls_md_type_t md;
    unsigned char *out = NULL;
    NTSTATUS status;
    int err;

    if (key->alg_id != ALG_ID_RSA) return STATUS_NOT_SUPPORTED;
    if (!params->ret_len) return STATUS_INVALID_PARAMETER;

    pthread_mutex_lock( &asym_lock );
    st = asym_state( key );
    if (!st || st->kind != ASYM_RSA || !st->has_priv) { status = STATUS_INVALID_PARAMETER; goto done; }

    rsa_len = mbedtls_rsa_get_len( &st->rsa );
    /* mbedTLS reads exactly one modulus-sized block of input */
    if (!params->input || params->input_len != rsa_len) { status = STATUS_INVALID_PARAMETER; goto done; }
    if (!(out = malloc( rsa_len ))) { status = STATUS_NO_MEMORY; goto done; }

    switch (params->flags)
    {
    case BCRYPT_PAD_NONE:
        err = mbedtls_rsa_private( &st->rsa, RNG, params->input, out );
        olen = rsa_len;
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    case BCRYPT_PAD_PKCS1:
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        err = mbedtls_rsa_rsaes_pkcs1_v15_decrypt( &st->rsa, RNG, MBEDTLS_RSA_PRIVATE, &olen, params->input, out,
                                                   rsa_len );
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    case BCRYPT_PAD_OAEP:
        if ((status = get_oaep( params->padding, &md, &label, &label_len ))) break;
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V21, md );
        err = mbedtls_rsa_rsaes_oaep_decrypt( &st->rsa, RNG, MBEDTLS_RSA_PRIVATE, label, label_len, &olen,
                                              params->input, out, rsa_len );
        mbedtls_rsa_set_padding( &st->rsa, MBEDTLS_RSA_PKCS_V15, MBEDTLS_MD_NONE );
        status = err ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    default:
        FIXME( "flags %#x not supported\n", (unsigned)params->flags );
        status = STATUS_INVALID_PARAMETER;
        break;
    }
    if (status) goto done;

    *params->ret_len = olen;
    if (params->output && params->output_len >= olen) memcpy( params->output, out, olen );
    else if (params->output && params->output_len) status = STATUS_BUFFER_TOO_SMALL;

done:
    if (out) { mbedtls_platform_zeroize( out, rsa_len ); free( out ); }
    pthread_mutex_unlock( &asym_lock );
    return status;
}

/* ---- duplicate / destroy --------------------------------------------------------------------------- */

static NTSTATUS key_asymmetric_duplicate( void *args )
{
    const struct key_asymmetric_duplicate_params *params = args;
    struct key *orig = params->key_orig, *copy = params->key_copy;
    struct asym_state *src, *dst;
    NTSTATUS status = STATUS_SUCCESS;

    pthread_mutex_lock( &asym_lock );
    if (!(src = asym_state( orig ))) goto done;
    if (!(dst = asym_state_alloc())) { status = STATUS_NO_MEMORY; goto done; }

    dst->kind = src->kind;
    dst->has_priv = src->has_priv;
    if (src->kind == ASYM_RSA && mbedtls_rsa_copy( &dst->rsa, &src->rsa )) status = STATUS_INTERNAL_ERROR;
    if (src->kind == ASYM_EC && (mbedtls_ecp_group_copy( &dst->ec.grp, &src->ec.grp ) ||
                                 mbedtls_mpi_copy( &dst->ec.d, &src->ec.d ) ||
                                 mbedtls_ecp_copy( &dst->ec.Q, &src->ec.Q )))
        status = STATUS_INTERNAL_ERROR;
    if (!status && src->dh_pub)
    {
        if ((dst->dh_pub = malloc( dh_pubkey_len( orig )))) memcpy( dst->dh_pub, src->dh_pub, dh_pubkey_len( orig ));
        else status = STATUS_NO_MEMORY;
    }
    if (!status && src->dh_priv)
    {
        if ((dst->dh_priv = malloc( orig->u.a.bitlen / 8 ))) memcpy( dst->dh_priv, src->dh_priv, orig->u.a.bitlen / 8 );
        else status = STATUS_NO_MEMORY;
    }
    if (status)
    {
        asym_state_free( dst, orig->u.a.bitlen );
        goto done;
    }
    asym_state_free( asym_state( copy ), copy->u.a.bitlen );
    copy->private[0] = (ULONG_PTR)dst;

done:
    pthread_mutex_unlock( &asym_lock );
    return status;
}

static NTSTATUS key_asymmetric_destroy( void *args )
{
    struct key *key = args;

    pthread_mutex_lock( &asym_lock );
    asym_state_free( asym_state( key ), key->u.a.bitlen );
    key->private[0] = 0;
    pthread_mutex_unlock( &asym_lock );
    return STATUS_SUCCESS;
}

/* ---- derive ------------------------------------------------------------------------------------- */

static NTSTATUS derive_dh( struct key *priv_key, struct key *peer_key, UCHAR *secret, ULONG len )
{
    struct asym_state *priv = asym_state( priv_key ), *peer = asym_state( peer_key );
    mbedtls_mpi P, Pm1, X, Y, K;
    NTSTATUS status = STATUS_INTERNAL_ERROR;

    if (!(priv_key->u.a.flags & KEY_FLAG_FINALIZED) || !(peer_key->u.a.flags & KEY_FLAG_FINALIZED) ||
        !priv || !peer || !priv->dh_priv || !priv->dh_pub || !peer->dh_pub)
    {
        WARN( "Keys are not initialized.\n" );
        return STATUS_INVALID_HANDLE;
    }
    if (peer_key->u.a.bitlen != priv_key->u.a.bitlen) return STATUS_INVALID_PARAMETER;
    if (memcmp( (BCRYPT_DH_KEY_BLOB *)priv->dh_pub + 1, (BCRYPT_DH_KEY_BLOB *)peer->dh_pub + 1, 2 * len ))
    {
        ERR( "peer DH parameters do not match.\n" );
        return STATUS_INTERNAL_ERROR;
    }

    mbedtls_mpi_init( &P ); mbedtls_mpi_init( &Pm1 ); mbedtls_mpi_init( &X ); mbedtls_mpi_init( &Y );
    mbedtls_mpi_init( &K );
    if (mbedtls_mpi_read_binary( &P, (UCHAR *)((BCRYPT_DH_KEY_BLOB *)priv->dh_pub + 1), len ) ||
        mbedtls_mpi_read_binary( &X, priv->dh_priv, len ) ||
        mbedtls_mpi_read_binary( &Y, (UCHAR *)((BCRYPT_DH_KEY_BLOB *)peer->dh_pub + 1) + 2 * len, len ) ||
        mbedtls_mpi_sub_int( &Pm1, &P, 1 ))
        goto done;
    if (mbedtls_mpi_cmp_int( &P, 3 ) < 0 || mbedtls_mpi_get_bit( &P, 0 ) != 1)
    {
        ERR( "Invalid prime.\n" );
        goto done;
    }
    /* the peer's public value must be in [2, p-2] */
    if (mbedtls_mpi_cmp_int( &Y, 2 ) < 0 || mbedtls_mpi_cmp_mpi( &Y, &Pm1 ) >= 0)
    {
        WARN( "invalid peer DH public value\n" );
        status = STATUS_INVALID_PARAMETER;
        goto done;
    }
    if (!mbedtls_mpi_exp_mod( &K, &Y, &X, &P, NULL ) && write_mpi( &K, secret, len )) status = STATUS_SUCCESS;

done:
    mbedtls_mpi_free( &P ); mbedtls_mpi_free( &Pm1 ); mbedtls_mpi_free( &X ); mbedtls_mpi_free( &Y );
    mbedtls_mpi_free( &K );
    return status;
}

static NTSTATUS derive_ecdh( struct key *priv_key, struct key *peer_key, UCHAR *secret, ULONG len )
{
    struct asym_state *priv = asym_state( priv_key ), *peer = asym_state( peer_key );
    mbedtls_ecp_group_id grp;
    NTSTATUS status = STATUS_INTERNAL_ERROR;
    mbedtls_mpi Z;
    ULONG size;

    if (!ecc_curve( priv_key, &grp, &size ) || size != len) return STATUS_INVALID_HANDLE;
    if (!priv || !peer || priv->kind != ASYM_EC || peer->kind != ASYM_EC || !priv->has_priv ||
        priv->ec.grp.id != grp || peer->ec.grp.id != grp)
        return STATUS_INVALID_HANDLE;

    mbedtls_mpi_init( &Z );
    if (!mbedtls_ecdh_compute_shared( &priv->ec.grp, &Z, &peer->ec.Q, &priv->ec.d, RNG ) && write_mpi( &Z, secret, len ))
        status = STATUS_SUCCESS;
    mbedtls_mpi_free( &Z );
    return status;
}

static NTSTATUS key_asymmetric_derive_key( void *args )
{
    const struct key_asymmetric_derive_key_params *params = args;
    struct key *priv_key = params->privkey, *peer_key = params->pubkey;
    NTSTATUS status;
    UCHAR *secret;
    ULONG len;

    if (!params->ret_len) return STATUS_INVALID_PARAMETER;
    if (priv_key->alg_id == ALG_ID_DH) len = priv_key->u.a.bitlen / 8;
    else if (is_ecdh( priv_key->alg_id )) len = len_from_bitlen( priv_key->u.a.bitlen );
    else
    {
        ERR( "unhandled algorithm %u\n", priv_key->alg_id );
        return STATUS_INVALID_HANDLE;
    }
    if (peer_key->alg_id != priv_key->alg_id || !len || len > MBEDTLS_MPI_MAX_SIZE) return STATUS_INVALID_PARAMETER;
    if (!(secret = malloc( len ))) return STATUS_NO_MEMORY;

    pthread_mutex_lock( &asym_lock );
    status = priv_key->alg_id == ALG_ID_DH ? derive_dh( priv_key, peer_key, secret, len )
                                           : derive_ecdh( priv_key, peer_key, secret, len );
    pthread_mutex_unlock( &asym_lock );

    if (!status)
    {
        *params->ret_len = len;
        if (params->output)
        {
            if (params->output_len < len) status = STATUS_BUFFER_TOO_SMALL;
            else memcpy( params->output, secret, len );
        }
    }
    mbedtls_platform_zeroize( secret, len );
    free( secret );
    return status;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    process_attach,
    process_detach,
    key_symmetric_vector_reset,
    key_symmetric_set_auth_data,
    key_symmetric_encrypt,
    key_symmetric_decrypt,
    key_symmetric_get_tag,
    key_symmetric_destroy,
    key_asymmetric_generate,
    key_asymmetric_decrypt,
    key_asymmetric_encrypt,
    key_asymmetric_duplicate,
    key_asymmetric_sign,
    key_asymmetric_verify,
    key_asymmetric_destroy,
    key_asymmetric_export,
    key_asymmetric_import,
    key_asymmetric_derive_key,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

/* the WoW64 thunks of gnutls.c, unchanged */

typedef ULONG PTR32;

struct key_symmetric32
{
    enum chain_mode mode;
    ULONG           block_size;
    PTR32           vector;
    ULONG           vector_len;
    PTR32           secret;
    ULONG           secret_len;
    ULONG           __cs[6];
};

struct key_asymmetric32
{
    ULONG             bitlen;     /* ignored for ECC keys */
    enum ecc_curve_id curve_id;
    ULONG             flags;
    DSSSEED           dss_seed;
};

struct key32
{
    struct object hdr;
    enum alg_id   alg_id;
    UINT64        private[PRIVATE_DATA_SIZE];  /* private data for backend */
    union
    {
        struct key_symmetric32 s;
        struct key_asymmetric32 a;
    } u;
};

union padding
{
    BCRYPT_OAEP_PADDING_INFO oaep;
    BCRYPT_PKCS1_PADDING_INFO pkcs1;
    BCRYPT_PSS_PADDING_INFO pss;
};

union padding32
{
    struct
    {
        PTR32 pszAlgId;
        PTR32 pbLabel;
        ULONG cbLabel;
    } oaep;
    struct
    {
        PTR32 pszAlgId;
    } pkcs1;
    struct
    {
        PTR32 pszAlgId;
        ULONG cbSalt;
    } pss;
};

static union padding *get_padding( union padding32 *padding32, union padding *padding, ULONG flags)
{
    if (!padding32) return NULL;

    switch (flags)
    {
    case BCRYPT_PAD_OAEP:
        padding->oaep.pszAlgId = ULongToPtr( padding32->oaep.pszAlgId );
        padding->oaep.pbLabel = ULongToPtr( padding32->oaep.pbLabel );
        padding->oaep.cbLabel = padding32->oaep.cbLabel;
        return padding;

    case BCRYPT_PAD_PKCS1:
        padding->pkcs1.pszAlgId = ULongToPtr( padding32->pkcs1.pszAlgId );
        return padding;

    case BCRYPT_PAD_PSS:
        padding->pss.pszAlgId = ULongToPtr( padding32->pss.pszAlgId );
        padding->pss.cbSalt = padding32->pss.cbSalt;
        return padding;

    default:
        break;
    }
    return NULL;
}

static struct key *get_symmetric_key( struct key32 *key32, struct key *key )
{
    key->hdr            = key32->hdr;
    key->alg_id         = key32->alg_id;
    memcpy( key->private, key32->private, sizeof(key->private) );
    key->u.s.mode       = key32->u.s.mode;
    key->u.s.block_size = key32->u.s.block_size;
    key->u.s.vector     = ULongToPtr(key32->u.s.vector);
    key->u.s.vector_len = key32->u.s.vector_len;
    key->u.s.secret     = ULongToPtr(key32->u.s.secret);
    key->u.s.secret_len = key32->u.s.secret_len;
    return key;
}

static struct key *get_asymmetric_key( struct key32 *key32, struct key *key )
{
    key->hdr            = key32->hdr;
    key->alg_id         = key32->alg_id;
    memcpy( key->private, key32->private, sizeof(key->private) );
    key->u.a.bitlen     = key32->u.a.bitlen;
    key->u.a.curve_id   = key32->u.a.curve_id;
    key->u.a.flags      = key32->u.a.flags;
    key->u.a.dss_seed   = key32->u.a.dss_seed;
    return key;
}

static void put_symmetric_key32( struct key *key, struct key32 *key32 )
{
    memcpy( key32->private, key->private, sizeof(key32->private) );
}

static void put_asymmetric_key32( struct key *key, struct key32 *key32 )
{
    memcpy( key32->private, key->private, sizeof(key32->private) );
    key32->u.a.curve_id   = key->u.a.curve_id;
    key32->u.a.flags      = key->u.a.flags;
    key32->u.a.dss_seed   = key->u.a.dss_seed;
}

static NTSTATUS wow64_key_symmetric_vector_reset( void *args )
{
    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = args;

    ret = key_symmetric_vector_reset( get_symmetric_key( key32, &key ));
    put_symmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_symmetric_set_auth_data( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 auth_data;
        ULONG len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_symmetric_set_auth_data_params params =
    {
        get_symmetric_key( key32, &key ),
        ULongToPtr(params32->auth_data),
        params32->len
    };

    ret = key_symmetric_set_auth_data( &params );
    put_symmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_symmetric_encrypt( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 input;
        ULONG input_len;
        PTR32 output;
        ULONG output_len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_symmetric_encrypt_params params =
    {
        get_symmetric_key( key32, &key ),
        ULongToPtr(params32->input),
        params32->input_len,
        ULongToPtr(params32->output),
        params32->output_len
    };

    ret = key_symmetric_encrypt( &params );
    put_symmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_symmetric_decrypt( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 input;
        ULONG input_len;
        PTR32 output;
        ULONG output_len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_symmetric_decrypt_params params =
    {
        get_symmetric_key( key32, &key ),
        ULongToPtr(params32->input),
        params32->input_len,
        ULongToPtr(params32->output),
        params32->output_len
    };

    ret = key_symmetric_decrypt( &params );
    put_symmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_symmetric_get_tag( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 tag;
        ULONG len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_symmetric_get_tag_params params =
    {
        get_symmetric_key( key32, &key ),
        ULongToPtr(params32->tag),
        params32->len
    };

    ret = key_symmetric_get_tag( &params );
    put_symmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_symmetric_destroy( void *args )
{
    struct key32 *key32 = args;
    struct key key;

    return key_symmetric_destroy( get_symmetric_key( key32, &key ));
}

static NTSTATUS wow64_key_asymmetric_generate( void *args )
{
    struct key32 *key32 = args;
    struct key key;
    NTSTATUS ret;

    ret = key_asymmetric_generate( get_asymmetric_key( key32, &key ));
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_decrypt( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 input;
        ULONG input_len;
        PTR32 padding;
        PTR32 output;
        ULONG output_len;
        PTR32 ret_len;
        ULONG flags;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    union padding padding;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_decrypt_params params =
    {
        get_asymmetric_key( key32, &key ),
        ULongToPtr(params32->input),
        params32->input_len,
        get_padding( ULongToPtr(params32->padding), &padding, params32->flags ),
        ULongToPtr(params32->output),
        params32->output_len,
        ULongToPtr(params32->ret_len),
        params32->flags
    };

    ret = key_asymmetric_decrypt( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_encrypt( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 input;
        ULONG input_len;
        PTR32 padding;
        PTR32 output;
        ULONG output_len;
        PTR32 ret_len;
        ULONG flags;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    union padding padding;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_encrypt_params params =
    {
        get_asymmetric_key( key32, &key ),
        ULongToPtr(params32->input),
        params32->input_len,
        get_padding( ULongToPtr(params32->padding), &padding, params32->flags ),
        ULongToPtr(params32->output),
        params32->output_len,
        ULongToPtr(params32->ret_len),
        params32->flags
    };

    ret = key_asymmetric_encrypt( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_duplicate( void *args )
{
    struct
    {
        PTR32 key_orig;
        PTR32 key_copy;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key_orig, key_copy;
    struct key32 *key_orig32 = ULongToPtr( params32->key_orig );
    struct key32 *key_copy32 = ULongToPtr( params32->key_copy );
    struct key_asymmetric_duplicate_params params =
    {
        get_asymmetric_key( key_orig32, &key_orig ),
        get_asymmetric_key( key_copy32, &key_copy )
    };

    ret = key_asymmetric_duplicate( &params );
    put_asymmetric_key32( &key_copy, key_copy32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_sign( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 padding;
        PTR32 input;
        ULONG input_len;
        PTR32 output;
        ULONG output_len;
        PTR32 ret_len;
        ULONG flags;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    union padding padding;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_sign_params params =
    {
        get_asymmetric_key( key32, &key ),
        get_padding(ULongToPtr( params32->padding ), &padding, params32->flags),
        ULongToPtr(params32->input),
        params32->input_len,
        ULongToPtr(params32->output),
        params32->output_len,
        ULongToPtr(params32->ret_len),
        params32->flags
    };

    ret = key_asymmetric_sign( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_verify( void *args )
{
    struct
    {
        PTR32 key;
        PTR32 padding;
        PTR32 hash;
        ULONG hash_len;
        PTR32 signature;
        ULONG signature_len;
        ULONG flags;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    union padding padding;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_verify_params params =
    {
        get_asymmetric_key( key32, &key ),
        get_padding(ULongToPtr( params32->padding ), &padding, params32->flags),
        ULongToPtr(params32->hash),
        params32->hash_len,
        ULongToPtr(params32->signature),
        params32->signature_len,
        params32->flags
    };

    ret = key_asymmetric_verify( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_destroy( void *args )
{
    struct key32 *key32 = args;
    struct key key;

    return key_asymmetric_destroy( get_asymmetric_key( key32, &key ));
}

static NTSTATUS wow64_key_asymmetric_export( void *args )
{
    struct
    {
        PTR32 key;
        ULONG flags;
        PTR32 buf;
        ULONG len;
        PTR32 ret_len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_export_params params =
    {
        get_asymmetric_key( key32, &key ),
        params32->flags,
        ULongToPtr(params32->buf),
        params32->len,
        ULongToPtr(params32->ret_len),
    };

    ret = key_asymmetric_export( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_import( void *args )
{
    struct
    {
        PTR32 key;
        ULONG flags;
        PTR32 buf;
        ULONG len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key key;
    struct key32 *key32 = ULongToPtr( params32->key );
    struct key_asymmetric_import_params params =
    {
        get_asymmetric_key( key32, &key ),
        params32->flags,
        ULongToPtr(params32->buf),
        params32->len
    };

    ret = key_asymmetric_import( &params );
    put_asymmetric_key32( &key, key32 );
    return ret;
}

static NTSTATUS wow64_key_asymmetric_derive_key( void *args )
{
    struct
    {
        PTR32 privkey;
        PTR32 pubkey;
        PTR32 output;
        ULONG output_len;
        PTR32 ret_len;
    } const *params32 = args;

    NTSTATUS ret;
    struct key privkey, pubkey;
    struct key32 *privkey32 = ULongToPtr( params32->privkey );
    struct key32 *pubkey32 = ULongToPtr( params32->pubkey );
    struct key_asymmetric_derive_key_params params =
    {
        get_asymmetric_key( privkey32, &privkey ),
        get_asymmetric_key( pubkey32, &pubkey ),
        ULongToPtr(params32->output),
        params32->output_len,
        ULongToPtr(params32->ret_len),
    };

    ret = key_asymmetric_derive_key( &params );
    put_asymmetric_key32( &privkey, privkey32 );
    put_asymmetric_key32( &pubkey, pubkey32 );
    return ret;
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    process_attach,
    process_detach,
    wow64_key_symmetric_vector_reset,
    wow64_key_symmetric_set_auth_data,
    wow64_key_symmetric_encrypt,
    wow64_key_symmetric_decrypt,
    wow64_key_symmetric_get_tag,
    wow64_key_symmetric_destroy,
    wow64_key_asymmetric_generate,
    wow64_key_asymmetric_decrypt,
    wow64_key_asymmetric_encrypt,
    wow64_key_asymmetric_duplicate,
    wow64_key_asymmetric_sign,
    wow64_key_asymmetric_verify,
    wow64_key_asymmetric_destroy,
    wow64_key_asymmetric_export,
    wow64_key_asymmetric_import,
    wow64_key_asymmetric_derive_key,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif  /* _WIN64 */
