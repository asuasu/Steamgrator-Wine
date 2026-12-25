/*
 * secur32 (schannel) unix side for Horizon (Switch 2), backed by mbedTLS 2.28 instead of GnuTLS.
 *
 * Same unix call table and WoW64 table as wine/src/dlls/secur32/schannel_gnutls.c, so schannel.c is
 * unchanged. TLS 1.0, 1.1 and 1.2 (this mbedTLS has no TLS 1.3, and DTLS is not offered: the PE side
 * only enables what get_enabled_protocols reports). Client, and server when the credentials carry a
 * certificate and its RSA key.
 *
 * Certificate validation: exactly as the GnuTLS backend, which never checks the peer's chain itself.
 * schannel.c hands the peer chain (get_session_peer_certificate) to its callers (winhttp, wininet,
 * crypt32's CertVerifyCertificateChainPolicy with the root store of crypt32_mbedtls.c), which validate it
 * as on Windows. The TLS handshake itself is fully checked by mbedTLS: the ServerKeyExchange signature
 * against the certificate's key, the Finished MACs, record MACs.
 *
 * The record layer reads and writes the caller's SecBuffers through the bio callbacks below, the
 * GnuTLS pull/push adapters translated: WANT_READ / WANT_WRITE when they run out.
 *
 * Horizon cannot catch memory faults: buffers are only touched within the cbBuffer the caller gave,
 * WoW64 descriptors with more buffers than the local arrays are refused instead of asserted.
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include <mbedtls/ssl.h>
#include <mbedtls/ssl_ciphersuites.h>
#include <mbedtls/x509_crt.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>
#include <mbedtls/cipher.h>
#include <mbedtls/md.h>
#include <mbedtls/platform_util.h>
#include "hz_mbedtls_rng.h"

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "sspi.h"
#include "wincrypt.h"
#include "secur32_priv.h"

#include "wine/unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(secur32);

static struct hz_drbg drbg = HZ_DRBG_INIT;
static DWORD supported_protocols;

struct schan_buffers
{
    SIZE_T offset;
    SIZE_T limit;
    const SecBufferDesc *desc;
    int current_buffer_idx;
};

struct certificate_creds
{
    BOOL has_cert;
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
};

struct session
{
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    struct schan_buffers in, out;
    const char **alpn;      /* NULL-terminated, into alpn_data; the config points to it */
    char *alpn_data;
};

static struct session *session_from_handle( schan_session handle )
{
    return (struct session *)(ULONG_PTR)handle;
}

static struct certificate_creds *creds_from_handle( UINT64 handle )
{
    return (struct certificate_creds *)(ULONG_PTR)handle;
}

/* ---- SecBuffer adapters (schannel_gnutls.c) ------------------------------------------------------ */

static void init_schan_buffers( struct schan_buffers *s, const SecBufferDesc *desc )
{
    s->offset = 0;
    s->limit = ~0UL;
    s->desc = desc;
    s->current_buffer_idx = -1;
}

static int get_next_buffer( const struct schan_buffers *s )
{
    if (s->current_buffer_idx == -1)
        return s->desc->cBuffers ? 0 : -1;
    if (s->current_buffer_idx >= (int)s->desc->cBuffers - 1)
        return -1;
    return s->current_buffer_idx + 1;
}

static char *get_buffer( struct schan_buffers *s, SIZE_T *count )
{
    SIZE_T max_count;
    PSecBuffer buffer;

    if (!s->desc || !s->desc->pBuffers) return NULL;

    if (s->current_buffer_idx == -1)
    {
        int buffer_idx = get_next_buffer( s );
        if (buffer_idx == -1) return NULL;
        s->current_buffer_idx = buffer_idx;
    }

    buffer = &s->desc->pBuffers[s->current_buffer_idx];
    max_count = buffer->pvBuffer && buffer->cbBuffer > s->offset ? buffer->cbBuffer - s->offset : 0;
    if (s->limit != ~0UL && s->limit < max_count) max_count = s->limit;

    while (!max_count)
    {
        int buffer_idx = get_next_buffer( s );

        if (buffer_idx == -1) return NULL;
        s->current_buffer_idx = buffer_idx;
        s->offset = 0;
        buffer = &s->desc->pBuffers[buffer_idx];
        max_count = buffer->pvBuffer ? buffer->cbBuffer : 0;
        if (s->limit != ~0UL && s->limit < max_count) max_count = s->limit;
    }

    if (*count > max_count) *count = max_count;
    if (s->limit != ~0UL) s->limit -= *count;
    return (char *)buffer->pvBuffer + s->offset;
}

static int pull_adapter( void *ctx, unsigned char *buff, size_t buff_len )
{
    struct session *s = ctx;
    SIZE_T len = buff_len;
    char *b;

    if (!len) return MBEDTLS_ERR_SSL_WANT_READ;
    if (!(b = get_buffer( &s->in, &len )) || !len) return MBEDTLS_ERR_SSL_WANT_READ;
    memcpy( buff, b, len );
    s->in.offset += len;
    TRACE( "read %lu bytes\n", (unsigned long)len );
    return len;
}

static int push_adapter( void *ctx, const unsigned char *buff, size_t buff_len )
{
    struct session *s = ctx;
    SIZE_T len = buff_len;
    char *b;

    if (!len) return 0;
    if (!(b = get_buffer( &s->out, &len )) || !len) return MBEDTLS_ERR_SSL_WANT_WRITE;
    memcpy( b, buff, len );
    s->out.offset += len;
    TRACE( "wrote %lu bytes\n", (unsigned long)len );
    return len;
}

/* ---- protocols / sessions ------------------------------------------------------------------------ */

static NTSTATUS process_attach( void *args )
{
    supported_protocols = 0;
#ifdef MBEDTLS_SSL_PROTO_TLS1
    supported_protocols |= SP_PROT_TLS1_0_CLIENT | SP_PROT_TLS1_0_SERVER;
#endif
#ifdef MBEDTLS_SSL_PROTO_TLS1_1
    supported_protocols |= SP_PROT_TLS1_1_CLIENT | SP_PROT_TLS1_1_SERVER;
#endif
#ifdef MBEDTLS_SSL_PROTO_TLS1_2
    supported_protocols |= SP_PROT_TLS1_2_CLIENT | SP_PROT_TLS1_2_SERVER;
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS process_detach( void *args )
{
    return STATUS_SUCCESS;
}

static NTSTATUS schan_get_enabled_protocols( void *args )
{
    return supported_protocols;
}

/* TLS minor versions (1 = TLS 1.0 .. 3 = TLS 1.2) enabled in the credentials for this role */
static BOOL get_version_range( const schan_credentials *cred, BOOL server, int *min, int *max )
{
    static const struct { DWORD client, server; int minor; } versions[] =
    {
        { SP_PROT_TLS1_0_CLIENT, SP_PROT_TLS1_0_SERVER, MBEDTLS_SSL_MINOR_VERSION_1 },
        { SP_PROT_TLS1_1_CLIENT, SP_PROT_TLS1_1_SERVER, MBEDTLS_SSL_MINOR_VERSION_2 },
        { SP_PROT_TLS1_2_CLIENT, SP_PROT_TLS1_2_SERVER, MBEDTLS_SSL_MINOR_VERSION_3 },
    };
    DWORD enabled = cred->enabled_protocols & supported_protocols;
    unsigned int i;

    *min = *max = -1;
    for (i = 0; i < ARRAY_SIZE(versions); i++)
    {
        if (!(enabled & (server ? versions[i].server : versions[i].client))) continue;
        if (*min == -1) *min = versions[i].minor;
        *max = versions[i].minor;
    }
    return *min != -1;
}

static void free_session( struct session *s )
{
    mbedtls_ssl_free( &s->ssl );
    mbedtls_ssl_config_free( &s->conf );
    free( s->alpn );
    free( s->alpn_data );
    free( s );
}

static NTSTATUS schan_create_session( void *args )
{
    const struct create_session_params *params = args;
    schan_credentials *cred = params->cred;
    struct certificate_creds *creds = creds_from_handle( cred->credentials );
    BOOL server = cred->credential_use == SECPKG_CRED_INBOUND;
    struct session *s;
    int min, max, err;

    *params->session = 0;

    if (cred->enabled_protocols & SP_PROT_DTLS1_X)
    {
        FIXME( "DTLS not supported\n" );
        return STATUS_NOT_SUPPORTED;
    }
    if (!get_version_range( cred, server, &min, &max ))
    {
        WARN( "no supported protocol enabled (%#x)\n", (unsigned)cred->enabled_protocols );
        return STATUS_INTERNAL_ERROR;
    }
    if (server && (!creds || !creds->has_cert))
    {
        WARN( "server credentials without a certificate\n" );
        return STATUS_INTERNAL_ERROR;
    }

    if (!(s = calloc( 1, sizeof(*s) ))) return STATUS_NO_MEMORY;
    mbedtls_ssl_init( &s->ssl );
    mbedtls_ssl_config_init( &s->conf );

    if ((err = mbedtls_ssl_config_defaults( &s->conf, server ? MBEDTLS_SSL_IS_SERVER : MBEDTLS_SSL_IS_CLIENT,
                                            MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT )))
        goto fail;
    mbedtls_ssl_conf_rng( &s->conf, hz_drbg_random, &drbg );
    mbedtls_ssl_conf_min_version( &s->conf, MBEDTLS_SSL_MAJOR_VERSION_3, min );
    mbedtls_ssl_conf_max_version( &s->conf, MBEDTLS_SSL_MAJOR_VERSION_3, max );
    /* the peer chain is checked by schannel's callers, as with GnuTLS (see the top of the file); clients
     * do not ask for a client certificate */
    mbedtls_ssl_conf_authmode( &s->conf, MBEDTLS_SSL_VERIFY_NONE );
#ifdef MBEDTLS_SSL_CBC_RECORD_SPLITTING
    /* one record per EncryptMessage, as schannel.c sizes header/data/trailer for */
    mbedtls_ssl_conf_cbc_record_splitting( &s->conf, MBEDTLS_SSL_CBC_RECORD_SPLITTING_DISABLED );
#endif
#ifdef MBEDTLS_SSL_RENEGOTIATION
    mbedtls_ssl_conf_renegotiation( &s->conf, MBEDTLS_SSL_RENEGOTIATION_DISABLED );
#endif
    if (creds && creds->has_cert && (err = mbedtls_ssl_conf_own_cert( &s->conf, &creds->crt, &creds->key )))
        goto fail;
    if ((err = mbedtls_ssl_setup( &s->ssl, &s->conf ))) goto fail;
    mbedtls_ssl_set_bio( &s->ssl, s, push_adapter, pull_adapter, NULL );

    *params->session = (ULONG_PTR)s;
    return STATUS_SUCCESS;

fail:
    ERR( "mbedTLS session setup failed: -0x%x\n", -err );
    free_session( s );
    return STATUS_INTERNAL_ERROR;
}

static NTSTATUS schan_dispose_session( void *args )
{
    const struct session_params *params = args;
    struct session *s = session_from_handle( params->session );

    if (s) free_session( s );
    return STATUS_SUCCESS;
}

static NTSTATUS schan_set_session_target( void *args )
{
    const struct set_session_target_params *params = args;
    struct session *s = session_from_handle( params->session );

    if (!s || !params->target) return STATUS_INVALID_PARAMETER;
    if (mbedtls_ssl_set_hostname( &s->ssl, params->target )) return STATUS_INVALID_PARAMETER;
    return STATUS_SUCCESS;
}

/* ---- handshake ---------------------------------------------------------------------------------- */

static NTSTATUS send_alert( struct session *s, unsigned int type, unsigned int number )
{
    int ret;

    if ((type != TLS1_ALERT_WARNING && type != TLS1_ALERT_FATAL) || number > 255)
    {
        FIXME( "unknown alert type %u number %u\n", type, number );
        return SEC_E_INTERNAL_ERROR;
    }
    /* the TLS1_ALERT_* numbers are the TLS wire values */
    if ((ret = mbedtls_ssl_send_alert_message( &s->ssl, type, number )))
    {
        WARN( "sending alert failed: -0x%x\n", -ret );
        return SEC_E_INTERNAL_ERROR;
    }
    return SEC_E_OK;
}

static NTSTATUS schan_handshake( void *args )
{
    const struct handshake_params *params = args;
    struct session *s = session_from_handle( params->session );
    NTSTATUS status;
    int err;

    if (!s) return SEC_E_INVALID_HANDLE;
    init_schan_buffers( &s->in, params->input );
    s->in.limit = params->input_size;
    init_schan_buffers( &s->out, params->output );

    if (params->control_token)
    {
        status = send_alert( s, params->alert_type, params->alert_number );
        goto done;
    }

    err = mbedtls_ssl_handshake( &s->ssl );
    if (!err)
    {
        TRACE( "Handshake completed: %s %s\n", mbedtls_ssl_get_version( &s->ssl ),
               mbedtls_ssl_get_ciphersuite( &s->ssl ));
        status = SEC_E_OK;
    }
    else if (err == MBEDTLS_ERR_SSL_WANT_READ || err == MBEDTLS_ERR_SSL_WANT_WRITE)
    {
        TRACE( "Continue...\n" );
        status = SEC_I_CONTINUE_NEEDED;
    }
    else
    {
        if (err == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE)
            WARN( "FATAL ALERT: %d\n", s->ssl.in_msg ? s->ssl.in_msg[1] : -1 );
        else
            WARN( "handshake failed: -0x%x\n", -err );
        status = SEC_E_INTERNAL_ERROR;
    }

done:
    *params->input_offset = s->in.offset;
    *params->output_buffer_idx = s->out.current_buffer_idx;
    *params->output_offset = s->out.offset;
    return status;
}

/* ---- connection information --------------------------------------------------------------------- */

static const mbedtls_ssl_ciphersuite_t *get_suite( struct session *s )
{
    const char *name = mbedtls_ssl_get_ciphersuite( &s->ssl );
    int id;

    if (!name || !(id = mbedtls_ssl_get_ciphersuite_id( name ))) return NULL;
    return mbedtls_ssl_ciphersuite_from_id( id );
}

static const mbedtls_cipher_info_t *get_cipher( const mbedtls_ssl_ciphersuite_t *suite )
{
    return suite ? mbedtls_cipher_info_from_type( suite->cipher ) : NULL;
}

static BOOL is_aead( const mbedtls_cipher_info_t *cipher )
{
    return cipher && (cipher->mode == MBEDTLS_MODE_GCM || cipher->mode == MBEDTLS_MODE_CCM ||
                      cipher->mode == MBEDTLS_MODE_CHACHAPOLY);
}

static DWORD get_protocol( struct session *s )
{
    switch (s->ssl.minor_ver)
    {
    case MBEDTLS_SSL_MINOR_VERSION_1: return SP_PROT_TLS1_0_CLIENT;
    case MBEDTLS_SSL_MINOR_VERSION_2: return SP_PROT_TLS1_1_CLIENT;
    case MBEDTLS_SSL_MINOR_VERSION_3: return SP_PROT_TLS1_2_CLIENT;
    default: return 0;
    }
}

static ALG_ID get_cipher_algid( const mbedtls_cipher_info_t *cipher )
{
    if (!cipher) return 0;
    switch (cipher->type)
    {
    case MBEDTLS_CIPHER_AES_128_CBC: case MBEDTLS_CIPHER_AES_128_GCM: case MBEDTLS_CIPHER_AES_128_CCM:
        return CALG_AES_128;
    case MBEDTLS_CIPHER_AES_192_CBC: case MBEDTLS_CIPHER_AES_192_GCM: case MBEDTLS_CIPHER_AES_192_CCM:
        return CALG_AES_192;
    case MBEDTLS_CIPHER_AES_256_CBC: case MBEDTLS_CIPHER_AES_256_GCM: case MBEDTLS_CIPHER_AES_256_CCM:
        return CALG_AES_256;
    case MBEDTLS_CIPHER_DES_EDE3_CBC: return CALG_3DES;
    case MBEDTLS_CIPHER_DES_CBC: return CALG_DES;
    case MBEDTLS_CIPHER_ARC4_128: return CALG_RC4;
    default:
        FIXME( "unknown cipher %d\n", cipher->type );
        return 0;
    }
}

static ALG_ID get_md_algid( mbedtls_md_type_t md )
{
    switch (md)
    {
    case MBEDTLS_MD_MD5: return CALG_MD5;
    case MBEDTLS_MD_SHA1: return CALG_SHA1;
    case MBEDTLS_MD_SHA256: return CALG_SHA_256;
    case MBEDTLS_MD_SHA384: return CALG_SHA_384;
    case MBEDTLS_MD_SHA512: return CALG_SHA_512;
    default: return 0;
    }
}

static unsigned int get_md_bits( mbedtls_md_type_t md )
{
    const mbedtls_md_info_t *info = mbedtls_md_info_from_type( md );
    return info ? mbedtls_md_get_size( info ) * 8 : 0;
}

static ALG_ID get_kx_algid( const mbedtls_ssl_ciphersuite_t *suite )
{
    if (!suite) return 0;
    switch (suite->key_exchange)
    {
    case MBEDTLS_KEY_EXCHANGE_RSA: return CALG_RSA_KEYX;
    case MBEDTLS_KEY_EXCHANGE_DHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_DHE_PSK: return CALG_DH_EPHEM;
    case MBEDTLS_KEY_EXCHANGE_ECDH_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_ECDSA: return CALG_ECDH;
    case MBEDTLS_KEY_EXCHANGE_ECDHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA:
    case MBEDTLS_KEY_EXCHANGE_ECDHE_PSK: return CALG_ECDH_EPHEM;
    default:
        FIXME( "unknown key exchange %d\n", suite->key_exchange );
        return 0;
    }
}

static NTSTATUS schan_get_session_cipher_block_size( void *args )
{
    const struct session_params *params = args;
    struct session *s = session_from_handle( params->session );
    const mbedtls_cipher_info_t *cipher = s ? get_cipher( get_suite( s )) : NULL;

    return cipher && cipher->block_size ? cipher->block_size : 1;
}

static NTSTATUS schan_get_max_message_size( void *args )
{
    const struct session_params *params = args;
    struct session *s = session_from_handle( params->session );
    int ret = s ? mbedtls_ssl_get_max_out_record_payload( &s->ssl ) : 0;

    return ret > 0 ? ret : 16384;
}

static NTSTATUS schan_get_connection_info( void *args )
{
    const struct get_connection_info_params *params = args;
    struct session *s = session_from_handle( params->session );
    SecPkgContext_ConnectionInfo *info = params->info;
    const mbedtls_ssl_ciphersuite_t *suite;
    const mbedtls_cipher_info_t *cipher;

    if (!s || !info) return SEC_E_INVALID_HANDLE;
    suite = get_suite( s );
    cipher = get_cipher( suite );

    info->dwProtocol = get_protocol( s );
    info->aiCipher = get_cipher_algid( cipher );
    info->dwCipherStrength = cipher ? cipher->key_bitlen : 0;
    /* AEAD: the PRF hash (RFC 5289) and no MAC key, as GnuTLS reports them */
    info->aiHash = suite ? get_md_algid( suite->mac ) : 0;
    info->dwHashStrength = suite && !is_aead( cipher ) ? get_md_bits( suite->mac ) : 0;
    info->aiExch = get_kx_algid( suite );
    info->dwExchStrength = 0;
    return SEC_E_OK;
}

static DWORD get_protocol_version( struct session *s )
{
    switch (s->ssl.minor_ver)
    {
    case MBEDTLS_SSL_MINOR_VERSION_1: return 0x301;
    case MBEDTLS_SSL_MINOR_VERSION_2: return 0x302;
    case MBEDTLS_SSL_MINOR_VERSION_3: return 0x303;
    default: return 0;
    }
}

static const char *get_cipher_str( const mbedtls_cipher_info_t *cipher )
{
    switch (get_cipher_algid( cipher ))
    {
    case CALG_AES_128: case CALG_AES_192: case CALG_AES_256: return "AES";
    case CALG_3DES: return "3DES";
    case CALG_DES: return "DES";
    case CALG_RC4: return "RC4";
    default: return "<unknown>";
    }
}

static const char *get_md_str( mbedtls_md_type_t md, BOOL full )
{
    switch (md)
    {
    case MBEDTLS_MD_MD5:    return "MD5";
    case MBEDTLS_MD_SHA1:   return full ? "SHA1" : "SHA";
    case MBEDTLS_MD_SHA224: return "SHA224";
    case MBEDTLS_MD_SHA256: return "SHA256";
    case MBEDTLS_MD_SHA384: return "SHA384";
    case MBEDTLS_MD_SHA512: return "SHA512";
    default: return "<unknown>";
    }
}

static const char *get_exchange_str( const mbedtls_ssl_ciphersuite_t *suite, BOOL full )
{
    switch (suite ? suite->key_exchange : MBEDTLS_KEY_EXCHANGE_NONE)
    {
    case MBEDTLS_KEY_EXCHANGE_ECDHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA: return full ? "ECDHE" : "ECDH";
    case MBEDTLS_KEY_EXCHANGE_ECDH_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_ECDSA: return "ECDH";
    case MBEDTLS_KEY_EXCHANGE_DHE_RSA: return full ? "DHE" : "DH";
    case MBEDTLS_KEY_EXCHANGE_RSA: return "RSA";
    default: return "<unknown>";
    }
}

static const char *get_certificate_str( const mbedtls_ssl_ciphersuite_t *suite )
{
    switch (suite ? suite->key_exchange : MBEDTLS_KEY_EXCHANGE_NONE)
    {
    case MBEDTLS_KEY_EXCHANGE_RSA:
    case MBEDTLS_KEY_EXCHANGE_DHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_RSA: return "RSA";
    case MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_ECDSA: return "ECDSA";
    default: return "<unknown>";
    }
}

static const char *get_chaining_mode_str( const mbedtls_cipher_info_t *cipher )
{
    switch (cipher ? cipher->mode : MBEDTLS_MODE_NONE)
    {
    case MBEDTLS_MODE_CBC: return "CBC";
    case MBEDTLS_MODE_GCM: return "GCM";
    case MBEDTLS_MODE_CCM: return "CCM";
    default: return "<unknown>";
    }
}

/* appends the ASCII src to dst[SZ_ALG_MAX_SIZE], truncating */
static void append_str( WCHAR *dst, const char *src )
{
    size_t len = 0;

    while (len < SZ_ALG_MAX_SIZE - 1 && dst[len]) len++;
    while (*src && len < SZ_ALG_MAX_SIZE - 1) dst[len++] = (unsigned char)*src++;
    dst[len] = 0;
}

static NTSTATUS schan_get_cipher_info( void *args )
{
    const struct get_cipher_info_params *params = args;
    struct session *s = session_from_handle( params->session );
    SecPkgContext_CipherInfo *info = params->info;
    const mbedtls_ssl_ciphersuite_t *suite;
    const mbedtls_cipher_info_t *cipher;
    char bits[12];

    if (!s || !info) return SEC_E_INVALID_HANDLE;
    suite = get_suite( s );
    cipher = get_cipher( suite );

    info->dwProtocol = get_protocol_version( s );
    info->dwCipherSuite = suite ? suite->id : 0;
    info->dwBaseCipherSuite = suite ? suite->id : 0;
    info->szCipher[0] = 0;
    append_str( info->szCipher, get_cipher_str( cipher ));
    info->dwCipherLen = cipher ? cipher->key_bitlen : 0;
    info->dwCipherBlockLen = cipher && cipher->block_size ? cipher->block_size : 1;
    info->szHash[0] = 0;
    append_str( info->szHash, is_aead( cipher ) ? "" : get_md_str( suite ? suite->mac : MBEDTLS_MD_NONE, TRUE ));
    info->dwHashLen = suite && !is_aead( cipher ) ? get_md_bits( suite->mac ) : 0;
    info->szExchange[0] = 0;
    append_str( info->szExchange, get_exchange_str( suite, FALSE ));
    info->dwMinExchangeLen = 0;
    info->dwMaxExchangeLen = 65536;
    info->szCertificate[0] = 0;
    append_str( info->szCertificate, get_certificate_str( suite ));
    info->dwKeyType = 0; /* FIXME */

    snprintf( bits, sizeof(bits), "%u", (unsigned int)info->dwCipherLen );

    /* TLS_<kx>_<cert>_WITH_<cipher>_<bits>_<mode>_<hash>; AEAD suites end with their PRF hash */
    info->szCipherSuite[0] = 0;
    append_str( info->szCipherSuite, "TLS_" );
    append_str( info->szCipherSuite, get_exchange_str( suite, TRUE ));
    append_str( info->szCipherSuite, "_" );
    append_str( info->szCipherSuite, get_certificate_str( suite ));
    append_str( info->szCipherSuite, "_WITH_" );
    append_str( info->szCipherSuite, get_cipher_str( cipher ));
    append_str( info->szCipherSuite, "_" );
    append_str( info->szCipherSuite, bits );
    append_str( info->szCipherSuite, "_" );
    append_str( info->szCipherSuite, get_chaining_mode_str( cipher ));
    append_str( info->szCipherSuite, "_" );
    append_str( info->szCipherSuite, get_md_str( suite ? suite->mac : MBEDTLS_MD_NONE, FALSE ));
    return SEC_E_OK;
}

/* tls-unique (RFC 5929): the first Finished message of the handshake. Sessions are never resumed here
 * (no session cache, no ticket kept), so that is always the client's Finished. */
static NTSTATUS schan_get_unique_channel_binding( void *args )
{
    const struct get_unique_channel_binding_params *params = args;
    struct session *s = session_from_handle( params->session );
    const char *data;
    size_t len;

    if (!s || !params->bufsize) return SEC_E_INVALID_HANDLE;
#ifdef MBEDTLS_SSL_RENEGOTIATION
    if (s->ssl.state != MBEDTLS_SSL_HANDSHAKE_OVER || !s->ssl.verify_data_len ||
        s->ssl.verify_data_len > MBEDTLS_SSL_VERIFY_DATA_MAX_LEN)
        return SEC_E_INTERNAL_ERROR;
    len = s->ssl.verify_data_len;
    data = s->conf.endpoint == MBEDTLS_SSL_IS_CLIENT ? s->ssl.own_verify_data : s->ssl.peer_verify_data;
    if (params->buffer && *params->bufsize >= len)
    {
        memcpy( params->buffer, data, len );
        *params->bufsize = len;
        return SEC_E_OK;
    }
    *params->bufsize = len;
    return SEC_E_BUFFER_TOO_SMALL;
#else
    (void)data; (void)len;
    return SEC_E_UNSUPPORTED_FUNCTION;
#endif
}

static NTSTATUS schan_get_key_signature_algorithm( void *args )
{
    const struct session_params *params = args;
    struct session *s = session_from_handle( params->session );
    const mbedtls_ssl_ciphersuite_t *suite = s ? get_suite( s ) : NULL;

    switch (suite ? suite->key_exchange : MBEDTLS_KEY_EXCHANGE_NONE)
    {
    case MBEDTLS_KEY_EXCHANGE_NONE: return 0;
    case MBEDTLS_KEY_EXCHANGE_RSA:
    case MBEDTLS_KEY_EXCHANGE_DHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDHE_RSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_RSA: return CALG_RSA_SIGN;
    case MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA:
    case MBEDTLS_KEY_EXCHANGE_ECDH_ECDSA: return CALG_ECDSA;
    default:
        FIXME( "unknown key exchange %d\n", suite->key_exchange );
        return 0;
    }
}

static NTSTATUS schan_get_session_peer_certificate( void *args )
{
    const struct get_session_peer_certificate_params *params = args;
    struct session *s = session_from_handle( params->session );
    const mbedtls_x509_crt *chain, *crt;
    unsigned int count = 0;
    UINT64 size = 0;
    ULONG *sizes;
    BYTE *ptr;

    if (!s || !params->bufsize) return SEC_E_INVALID_HANDLE;
    if (!(chain = mbedtls_ssl_get_peer_cert( &s->ssl ))) return SEC_E_INTERNAL_ERROR;

    for (crt = chain; crt && crt->raw.p && crt->raw.len; crt = crt->next)
    {
        count++;
        size += sizeof(*sizes) + crt->raw.len;
    }
    if (!count || size > 0xffffffff) return SEC_E_INTERNAL_ERROR;

    if (!params->buffer || *params->bufsize < size)
    {
        *params->bufsize = size;
        return SEC_E_BUFFER_TOO_SMALL;
    }
    sizes = (ULONG *)params->buffer;
    ptr = params->buffer + count * sizeof(*sizes);
    for (crt = chain; crt && crt->raw.p && crt->raw.len; crt = crt->next)
    {
        *sizes++ = crt->raw.len;
        memcpy( ptr, crt->raw.p, crt->raw.len );
        ptr += crt->raw.len;
    }
    *params->bufsize = size;
    if (params->retcount) *params->retcount = count;
    return SEC_E_OK;
}

/* ---- records ------------------------------------------------------------------------------------- */

static NTSTATUS schan_send( void *args )
{
    const struct send_params *params = args;
    struct session *s = session_from_handle( params->session );
    SIZE_T total = 0;
    int ret;

    if (!s) return SEC_E_INVALID_HANDLE;
    if (!params->buffer && params->length) return SEC_E_INVALID_TOKEN;
    init_schan_buffers( &s->out, params->output );

    while (total < params->length)
    {
        ret = mbedtls_ssl_write( &s->ssl, (const unsigned char *)params->buffer + total, params->length - total );
        if (ret >= 0)
        {
            total += ret;
            TRACE( "sent %d now %lu/%u\n", ret, (unsigned long)total, (unsigned)params->length );
        }
        else if (ret == MBEDTLS_ERR_SSL_WANT_WRITE || ret == MBEDTLS_ERR_SSL_WANT_READ)
        {
            SIZE_T count = 0;

            /* mbedTLS keeps the pending record and must be called again with the same data */
            if (get_buffer( &s->out, &count )) continue;
            return SEC_I_CONTINUE_NEEDED;
        }
        else
        {
            WARN( "mbedtls_ssl_write failed: -0x%x\n", -ret );
            return SEC_E_INTERNAL_ERROR;
        }
    }

    *params->output_buffer_idx = s->out.current_buffer_idx;
    *params->output_offset = s->out.offset;
    return SEC_E_OK;
}

static NTSTATUS schan_recv( void *args )
{
    const struct recv_params *params = args;
    struct session *s = session_from_handle( params->session );
    size_t data_size, received = 0;
    SECURITY_STATUS status = SEC_E_OK;
    int ret;

    if (!s || !params->length) return SEC_E_INVALID_HANDLE;
    data_size = *params->length;
    if (!params->buffer && data_size) return SEC_E_INVALID_TOKEN;
    init_schan_buffers( &s->in, params->input );
    s->in.limit = params->input_size;
    init_schan_buffers( &s->out, NULL );

    while (received < data_size)
    {
        ret = mbedtls_ssl_read( &s->ssl, (unsigned char *)params->buffer + received, data_size - received );

        if (ret > 0) received += ret;
        else if (!ret || ret == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) break;
        else if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
        {
            SIZE_T count = 0;

            if (ret == MBEDTLS_ERR_SSL_WANT_WRITE || !get_buffer( &s->in, &count )) break;
        }
        else
        {
            WARN( "mbedtls_ssl_read failed: -0x%x\n", -ret );
            return SEC_E_INTERNAL_ERROR;
        }
    }

    *params->length = received;
    return status;
}

/* ---- ALPN ------------------------------------------------------------------------------------- */

static unsigned int parse_alpn_protocol_list( const unsigned char *buffer, unsigned int buflen, const char **list,
                                              char *data )
{
    unsigned int len, offset = 0, count = 0;

    while (buflen)
    {
        len = buffer[offset++];
        buflen--;
        if (!len || len > buflen) return 0;
        if (list)
        {
            memcpy( data, buffer + offset, len );
            data[len] = 0;
            list[count] = data;
            data += len + 1;
        }
        buflen -= len;
        offset += len;
        count++;
    }
    if (list) list[count] = NULL;
    return count;
}

static NTSTATUS schan_set_application_protocols( void *args )
{
    const struct set_application_protocols_params *params = args;
    struct session *s = session_from_handle( params->session );
    unsigned int extension_len, extension, count, offset = 0;
    unsigned short list_len;
    const char **list;
    char *data;

    if (!s || !params->buffer) return STATUS_INVALID_PARAMETER;
    if (sizeof(extension_len) > params->buflen) return STATUS_INVALID_PARAMETER;
    memcpy( &extension_len, params->buffer + offset, sizeof(extension_len) );
    offset += sizeof(extension_len);

    if (offset + sizeof(extension) > params->buflen) return STATUS_INVALID_PARAMETER;
    memcpy( &extension, params->buffer + offset, sizeof(extension) );
    if (extension != SecApplicationProtocolNegotiationExt_ALPN)
    {
        FIXME( "extension %u not supported\n", extension );
        return STATUS_NOT_SUPPORTED;
    }
    offset += sizeof(extension);

    if (offset + sizeof(list_len) > params->buflen) return STATUS_INVALID_PARAMETER;
    memcpy( &list_len, params->buffer + offset, sizeof(list_len) );
    offset += sizeof(list_len);

    if (offset + list_len > params->buflen) return STATUS_INVALID_PARAMETER;
    if (!(count = parse_alpn_protocol_list( params->buffer + offset, list_len, NULL, NULL )))
        return STATUS_NO_MEMORY;

    /* list_len bytes hold count length bytes + the names: the names and their NULs fit in list_len */
    if (!(list = calloc( count + 1, sizeof(*list) ))) return STATUS_NO_MEMORY;
    if (!(data = malloc( list_len + 1 )))
    {
        free( list );
        return STATUS_NO_MEMORY;
    }
    parse_alpn_protocol_list( params->buffer + offset, list_len, list, data );
    if (mbedtls_ssl_conf_alpn_protocols( &s->conf, list ))
    {
        WARN( "invalid ALPN list\n" );
        free( list );
        free( data );
        return STATUS_SUCCESS;  /* as GnuTLS: an ALPN error is not fatal */
    }
    free( s->alpn );
    free( s->alpn_data );
    s->alpn = list;
    s->alpn_data = data;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_get_application_protocol( void *args )
{
    const struct get_application_protocol_params *params = args;
    struct session *s = session_from_handle( params->session );
    SecPkgContext_ApplicationProtocol *protocol = params->protocol;
    const char *selected;
    size_t len;

    if (!s || !protocol) return SEC_E_INVALID_HANDLE;
    memset( protocol, 0, sizeof(*protocol) );
    if (!(selected = mbedtls_ssl_get_alpn_protocol( &s->ssl ))) return SEC_E_OK;

    len = strlen( selected );
    if (len <= sizeof(protocol->ProtocolId))
    {
        protocol->ProtoNegoStatus = SecApplicationProtocolNegotiationStatus_Success;
        protocol->ProtoNegoExt    = SecApplicationProtocolNegotiationExt_ALPN;
        protocol->ProtocolIdSize  = len;
        memcpy( protocol->ProtocolId, selected, len );
        TRACE( "returning %s\n", debugstr_an( selected, len ));
    }
    return SEC_E_OK;
}

/* DTLS sessions are never created (create_session refuses them) */
static NTSTATUS schan_set_dtls_mtu( void *args )
{
    return SEC_E_OK;
}

static NTSTATUS schan_set_dtls_timeouts( void *args )
{
    return SEC_E_OK;
}

/* ---- credentials --------------------------------------------------------------------------------- */

/* the CAPI PRIVATEKEYBLOB of an RSA key (crypt32's import_store_key): m, p, q, e1, e2, u, d little-endian */
static BOOL import_capi_rsa_key( mbedtls_pk_context *pk, ULONG key_size, const BYTE *key_blob )
{
    const BLOBHEADER *hdr = (const BLOBHEADER *)key_blob;
    const RSAPUBKEY *rsakey;
    ULONG bitlen, len8, len16;
    UINT64 need;
    BYTE *buf = NULL, *m, *p, *q, *d, e[4];
    const BYTE *src;
    unsigned int i;
    int err;

    if (!key_blob || key_size < sizeof(*hdr) + sizeof(*rsakey)) return FALSE;
    rsakey = (const RSAPUBKEY *)(hdr + 1);
    bitlen = rsakey->bitlen;
    if (rsakey->magic != (('R') | ('S' << 8) | ('A' << 16) | ('2' << 24)) || bitlen < 256 || bitlen > 8192 ||
        bitlen % 16)
        return FALSE;
    len8 = bitlen / 8;
    len16 = bitlen / 16;
    need = (UINT64)sizeof(*hdr) + sizeof(*rsakey) + 2 * (UINT64)len8 + 5 * (UINT64)len16;
    if (key_size < need) return FALSE;
    TRACE( "RSA key bitlen %u pubexp %u\n", (unsigned)bitlen, (unsigned)rsakey->pubexp );

    /* big-endian copies of m, p, q, d */
    if (!(buf = malloc( 2 * len8 + 2 * len16 ))) return FALSE;
    m = buf;
    p = m + len8;
    q = p + len16;
    d = q + len16;
    src = (const BYTE *)(rsakey + 1);
    for (i = 0; i < len8; i++) m[i] = src[len8 - 1 - i];
    src += len8;
    for (i = 0; i < len16; i++) p[i] = src[len16 - 1 - i];
    src += len16;
    for (i = 0; i < len16; i++) q[i] = src[len16 - 1 - i];
    src += 4 * len16;  /* q, then e1, e2, u: mbedtls_rsa_complete recomputes the CRT values */
    for (i = 0; i < len8; i++) d[i] = src[len8 - 1 - i];
    e[0] = rsakey->pubexp >> 24;
    e[1] = rsakey->pubexp >> 16;
    e[2] = rsakey->pubexp >> 8;
    e[3] = rsakey->pubexp;

    err = mbedtls_pk_setup( pk, mbedtls_pk_info_from_type( MBEDTLS_PK_RSA )) ||
          mbedtls_rsa_import_raw( mbedtls_pk_rsa( *pk ), m, len8, p, len16, q, len16, d, len8, e, 4 ) ||
          mbedtls_rsa_complete( mbedtls_pk_rsa( *pk )) || mbedtls_rsa_check_privkey( mbedtls_pk_rsa( *pk ));
    mbedtls_platform_zeroize( buf, 2 * len8 + 2 * len16 );
    free( buf );
    return !err;
}

static void free_creds( struct certificate_creds *creds )
{
    if (!creds) return;
    mbedtls_x509_crt_free( &creds->crt );
    mbedtls_pk_free( &creds->key );
    free( creds );
}

static NTSTATUS schan_allocate_certificate_credentials( void *args )
{
    const struct allocate_certificate_credentials_params *params = args;
    struct certificate_creds *creds;

    if (!params->c) return STATUS_INVALID_PARAMETER;
    if (!(creds = calloc( 1, sizeof(*creds) ))) return STATUS_NO_MEMORY;
    mbedtls_x509_crt_init( &creds->crt );
    mbedtls_pk_init( &creds->key );

    if (!params->cert_blob)
    {
        params->c->credentials = (ULONG_PTR)creds;
        return STATUS_SUCCESS;
    }

    if (params->cert_encoding != X509_ASN_ENCODING)
    {
        FIXME( "encoding type %u not supported\n", (unsigned)params->cert_encoding );
        free_creds( creds );
        return STATUS_INTERNAL_ERROR;
    }
    if (!params->cert_size || mbedtls_x509_crt_parse_der( &creds->crt, params->cert_blob, params->cert_size ))
    {
        WARN( "invalid certificate\n" );
        free_creds( creds );
        return STATUS_INTERNAL_ERROR;
    }
    if (!import_capi_rsa_key( &creds->key, params->key_size, params->key_blob ) ||
        mbedtls_pk_check_pair( &creds->crt.pk, &creds->key ))
    {
        WARN( "invalid or mismatched RSA key\n" );
        free_creds( creds );
        return STATUS_INTERNAL_ERROR;
    }
    creds->has_cert = TRUE;
    params->c->credentials = (ULONG_PTR)creds;
    return STATUS_SUCCESS;
}

static NTSTATUS schan_free_certificate_credentials( void *args )
{
    const struct free_certificate_credentials_params *params = args;

    if (params->c)
    {
        free_creds( creds_from_handle( params->c->credentials ));
        params->c->credentials = 0;
    }
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    process_attach,
    process_detach,
    schan_allocate_certificate_credentials,
    schan_create_session,
    schan_dispose_session,
    schan_free_certificate_credentials,
    schan_get_application_protocol,
    schan_get_cipher_info,
    schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    schan_get_session_peer_certificate,
    schan_get_unique_channel_binding,
    schan_handshake,
    schan_recv,
    schan_send,
    schan_set_application_protocols,
    schan_set_dtls_mtu,
    schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count);

#ifdef _WIN64

/* the WoW64 thunks of schannel_gnutls.c; descriptors with too many buffers are refused, not asserted */

typedef ULONG PTR32;

typedef struct SecBufferDesc32
{
    ULONG ulVersion;
    ULONG cBuffers;
    PTR32 pBuffers;
} SecBufferDesc32;

typedef struct SecBuffer32
{
    ULONG cbBuffer;
    ULONG BufferType;
    PTR32 pvBuffer;
} SecBuffer32;

static NTSTATUS wow64_schan_allocate_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
        ULONG cert_encoding;
        ULONG cert_size;
        PTR32 cert_blob;
        ULONG key_size;
        PTR32 key_blob;
    } const *params32 = args;
    struct allocate_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
        params32->cert_encoding,
        params32->cert_size,
        ULongToPtr(params32->cert_blob),
        params32->key_size,
        ULongToPtr(params32->key_blob),
    };
    return schan_allocate_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_create_session( void *args )
{
    struct
    {
        PTR32 cred;
        PTR32 session;
    } const *params32 = args;
    struct create_session_params params =
    {
        ULongToPtr(params32->cred),
        ULongToPtr(params32->session),
    };
    return schan_create_session(&params);
}

static NTSTATUS wow64_schan_free_certificate_credentials( void *args )
{
    struct
    {
        PTR32 c;
    } const *params32 = args;
    struct free_certificate_credentials_params params =
    {
        ULongToPtr(params32->c),
    };
    return schan_free_certificate_credentials(&params);
}

static NTSTATUS wow64_schan_get_application_protocol( void *args )
{
    struct
    {
        schan_session session;
        PTR32 protocol;
    } const *params32 = args;
    struct get_application_protocol_params params =
    {
        params32->session,
        ULongToPtr(params32->protocol),
    };
    return schan_get_application_protocol(&params);
}

static NTSTATUS wow64_schan_get_connection_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_connection_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_connection_info(&params);
}

static NTSTATUS wow64_schan_get_cipher_info( void *args )
{
    struct
    {
        schan_session session;
        PTR32 info;
    } const *params32 = args;
    struct get_cipher_info_params params =
    {
        params32->session,
        ULongToPtr(params32->info),
    };
    return schan_get_cipher_info(&params);
}

static NTSTATUS wow64_schan_get_session_peer_certificate( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
        PTR32 retcount;
    } const *params32 = args;
    struct get_session_peer_certificate_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
        ULongToPtr(params32->retcount),
    };
    return schan_get_session_peer_certificate(&params);
}

static NTSTATUS wow64_schan_get_unique_channel_binding( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        PTR32 bufsize;
    } const *params32 = args;
    struct get_unique_channel_binding_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->bufsize),
    };
    return schan_get_unique_channel_binding(&params);
}

/* FALSE if the 32-bit descriptor has more buffers than desc can hold */
static BOOL secbufferdesc_32to64( const SecBufferDesc32 *desc32, SecBufferDesc *desc, ULONG max )
{
    unsigned int i;

    if (desc32->cBuffers > max) return FALSE;
    if (desc32->cBuffers && !desc32->pBuffers) return FALSE;
    desc->ulVersion = desc32->ulVersion;
    desc->cBuffers = desc32->cBuffers;
    for (i = 0; i < desc->cBuffers; ++i)
    {
        SecBuffer32 *buffer32 = ULongToPtr(desc32->pBuffers + i * sizeof(*buffer32));
        desc->pBuffers[i].cbBuffer = buffer32->cbBuffer;
        desc->pBuffers[i].BufferType = buffer32->BufferType;
        desc->pBuffers[i].pvBuffer = ULongToPtr(buffer32->pvBuffer);
    }
    return TRUE;
}

static NTSTATUS wow64_schan_handshake( void *args )
{
    SecBuffer input_buffers[3];
    SecBufferDesc input = { 0, 0, input_buffers };
    SecBuffer output_buffers[3];
    SecBufferDesc output = { 0, 0, output_buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 output;
        PTR32 input_offset;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
        enum control_token control_token;
        unsigned int alert_type;
        unsigned int alert_number;
    } const *params32 = args;
    struct handshake_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        params32->output ? &output : NULL,
        ULongToPtr(params32->input_offset),
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
        params32->control_token,
        params32->alert_type,
        params32->alert_number,
    };
    if (params32->input &&
        !secbufferdesc_32to64( ULongToPtr(params32->input), &input, ARRAY_SIZE(input_buffers) ))
        return SEC_E_INVALID_TOKEN;
    if (params32->output &&
        !secbufferdesc_32to64( ULongToPtr(params32->output), &output, ARRAY_SIZE(output_buffers) ))
        return SEC_E_INVALID_TOKEN;
    return schan_handshake(&params);
}

static NTSTATUS wow64_schan_recv( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc input = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 input;
        ULONG input_size;
        PTR32 buffer;
        PTR32 length;
    } const *params32 = args;
    struct recv_params params =
    {
        params32->session,
        params32->input ? &input : NULL,
        params32->input_size,
        ULongToPtr(params32->buffer),
        ULongToPtr(params32->length),
    };
    if (params32->input && !secbufferdesc_32to64( ULongToPtr(params32->input), &input, ARRAY_SIZE(buffers) ))
        return SEC_E_INVALID_TOKEN;
    return schan_recv(&params);
}

static NTSTATUS wow64_schan_send( void *args )
{
    SecBuffer buffers[3];
    SecBufferDesc output = { 0, 0, buffers };

    struct
    {
        schan_session session;
        PTR32 output;
        PTR32 buffer;
        ULONG length;
        PTR32 output_buffer_idx;
        PTR32 output_offset;
    } const *params32 = args;
    struct send_params params =
    {
        params32->session,
        params32->output ? &output : NULL,
        ULongToPtr(params32->buffer),
        params32->length,
        ULongToPtr(params32->output_buffer_idx),
        ULongToPtr(params32->output_offset),
    };
    if (params32->output && !secbufferdesc_32to64( ULongToPtr(params32->output), &output, ARRAY_SIZE(buffers) ))
        return SEC_E_INVALID_TOKEN;
    return schan_send(&params);
}

static NTSTATUS wow64_schan_set_application_protocols( void *args )
{
    struct
    {
        schan_session session;
        PTR32 buffer;
        unsigned int buflen;
    } const *params32 = args;
    struct set_application_protocols_params params =
    {
        params32->session,
        ULongToPtr(params32->buffer),
        params32->buflen,
    };
    return schan_set_application_protocols(&params);
}

static NTSTATUS wow64_schan_set_session_target( void *args )
{
    struct
    {
        schan_session session;
        PTR32 target;
    } const *params32 = args;
    struct set_session_target_params params =
    {
        params32->session,
        ULongToPtr(params32->target),
    };
    return schan_set_session_target(&params);
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    process_attach,
    process_detach,
    wow64_schan_allocate_certificate_credentials,
    wow64_schan_create_session,
    schan_dispose_session,
    wow64_schan_free_certificate_credentials,
    wow64_schan_get_application_protocol,
    wow64_schan_get_cipher_info,
    wow64_schan_get_connection_info,
    schan_get_enabled_protocols,
    schan_get_key_signature_algorithm,
    schan_get_max_message_size,
    schan_get_session_cipher_block_size,
    wow64_schan_get_session_peer_certificate,
    wow64_schan_get_unique_channel_binding,
    wow64_schan_handshake,
    wow64_schan_recv,
    wow64_schan_send,
    wow64_schan_set_application_protocols,
    schan_set_dtls_mtu,
    wow64_schan_set_session_target,
    schan_set_dtls_timeouts,
};

C_ASSERT(ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count);

#endif /* _WIN64 */
