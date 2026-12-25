/* hz_mbedtls_rng.h: the random source of the mbedTLS unix sides (bcrypt, crypt32, secur32) on Horizon.
 *
 * One CTR_DRBG (AES-256) per module, seeded and reseeded from horizon_crypto_random() in
 * horizon/src/horizon_unixlibs_crypto.c (the csrng service: the kernel's CSPRNG). There is no
 * fallback to a weaker source: if csrng cannot be reached, seeding fails and so does the operation
 * that needed randomness (key generation, signing, TLS), with an error status, never a weak key.
 * mbedTLS is built without MBEDTLS_THREADING_C, so the DRBG is behind its own mutex. */
#ifndef HZ_MBEDTLS_RNG_H
#define HZ_MBEDTLS_RNG_H

#include <stddef.h>
#include <pthread.h>
#include <mbedtls/ctr_drbg.h>

/* horizon/src/horizon_unixlibs_crypto.c: fills buf from csrng; 0 on success */
extern int horizon_crypto_random( void *buf, size_t len );

struct hz_drbg
{
    pthread_mutex_t lock;
    int seeded;
    mbedtls_ctr_drbg_context ctx;
};

#define HZ_DRBG_INIT { PTHREAD_MUTEX_INITIALIZER, 0 }

static int hz_drbg_entropy( void *unused, unsigned char *out, size_t len )
{
    (void)unused;
    return horizon_crypto_random( out, len ) ? MBEDTLS_ERR_CTR_DRBG_ENTROPY_SOURCE_FAILED : 0;
}

/* mbedTLS f_rng: p is a struct hz_drbg */
static int hz_drbg_random( void *p, unsigned char *out, size_t len )
{
    static const unsigned char pers[] = "steamgrator-horizon-wine-mbedtls";
    struct hz_drbg *drbg = p;
    int ret = 0;

    if (!drbg || (!out && len)) return MBEDTLS_ERR_CTR_DRBG_REQUEST_TOO_BIG;
    pthread_mutex_lock( &drbg->lock );
    if (!drbg->seeded)
    {
        mbedtls_ctr_drbg_init( &drbg->ctx );
        if ((ret = mbedtls_ctr_drbg_seed( &drbg->ctx, hz_drbg_entropy, NULL, pers, sizeof(pers) - 1 )))
        {
            mbedtls_ctr_drbg_free( &drbg->ctx );
            pthread_mutex_unlock( &drbg->lock );
            return ret;
        }
        drbg->seeded = 1;
    }
    while (len)
    {
        size_t chunk = len > MBEDTLS_CTR_DRBG_MAX_REQUEST ? MBEDTLS_CTR_DRBG_MAX_REQUEST : len;
        if ((ret = mbedtls_ctr_drbg_random( &drbg->ctx, out, chunk ))) break;
        out += chunk;
        len -= chunk;
    }
    pthread_mutex_unlock( &drbg->lock );
    return ret;
}

#endif /* HZ_MBEDTLS_RNG_H */
