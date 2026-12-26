/* Registers the crypto unixlibs, whose tables stage nro renames (one NRO, one global name).
 * Build without -include horizon.h. */
#include <stddef.h>
#include <stdio.h>
#include <pthread.h>
#include <switch.h>
#include <hzposix.h>

int horizon_crypto_random( void *buf, size_t len );
int horizon_register_crypto_unixlibs( void );

extern const void *bcrypt_unix_call_funcs[], *bcrypt_unix_call_wow64_funcs[];
extern const void *crypt32_unix_call_funcs[], *crypt32_unix_call_wow64_funcs[];
extern const void *secur32_unix_call_funcs[], *secur32_unix_call_wow64_funcs[];

static const hz_dl_sym bcrypt_syms[] = { { "__wine_unix_call_funcs", (void *)bcrypt_unix_call_funcs },
                                         { "__wine_unix_call_wow64_funcs", (void *)bcrypt_unix_call_wow64_funcs },
                                         { NULL, NULL } };
static const hz_dl_sym crypt32_syms[] = { { "__wine_unix_call_funcs", (void *)crypt32_unix_call_funcs },
                                          { "__wine_unix_call_wow64_funcs", (void *)crypt32_unix_call_wow64_funcs },
                                          { NULL, NULL } };
static const hz_dl_sym secur32_syms[] = { { "__wine_unix_call_funcs", (void *)secur32_unix_call_funcs },
                                          { "__wine_unix_call_wow64_funcs", (void *)secur32_unix_call_wow64_funcs },
                                          { NULL, NULL } };

/* -1 if the static registry is full */
int horizon_register_crypto_unixlibs( void )
{
    if (hz_dl_register( "bcrypt.so", bcrypt_syms ) || hz_dl_register( "crypt32.so", crypt32_syms ) ||
        hz_dl_register( "secur32.so", secur32_syms ))
    {
        fprintf( stderr, "nro: hz_dl_register bcrypt/crypt32/secur32 failed\n" );
        return -1;
    }
    return 0;
}

/* Seeds every mbedTLS DRBG. No weaker fallback: when csrng is unavailable the caller fails. */
static pthread_mutex_t csrng_lock = PTHREAD_MUTEX_INITIALIZER;
static int csrng_state;  /* 0 not tried, 1 up, -1 failed */

int horizon_crypto_random( void *buf, size_t len )
{
    unsigned char *out = buf;
    int ok;

    if (!len) return 0;
    if (!out) return -1;

    pthread_mutex_lock( &csrng_lock );
    if (!csrng_state)
    {
        Result rc = csrngInitialize();
        csrng_state = R_SUCCEEDED(rc) ? 1 : -1;
        if (!R_SUCCEEDED(rc)) fprintf( stderr, "crypto: csrngInitialize failed: 0x%x\n", (unsigned)rc );
    }
    ok = csrng_state == 1;
    pthread_mutex_unlock( &csrng_lock );
    if (!ok) return -1;

    while (len)
    {
        size_t chunk = len > 0x1000 ? 0x1000 : len;
        Result rc = csrngGetRandomBytes( out, chunk );
        if (R_FAILED(rc))
        {
            fprintf( stderr, "crypto: csrngGetRandomBytes failed: 0x%x\n", (unsigned)rc );
            return -1;
        }
        out += chunk;
        len -= chunk;
    }
    return 0;
}
