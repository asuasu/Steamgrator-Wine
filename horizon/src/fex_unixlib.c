/* Unixlib of libarm64ecfex. No dlopen on Horizon, so the NRO registers this table with hz_dl_register.
 * Not named __wine_unix_call_funcs because every unixlib defines that and they all link into one NRO.
 * TODO: only the JIT calls are implemented, the rest return STATUS_NOT_SUPPORTED. */

#include <stdint.h>

typedef int32_t NTSTATUS;                       /* Wine's NTSTATUS (LONG) == FEX's int32_t here */
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)

typedef NTSTATUS (*unixlib_entry_t)( void *args );

NTSTATUS FEXUnixLib_HorizonJitAllocate( void *args );
NTSTATUS FEXUnixLib_HorizonJitFree( void *args );
NTSTATUS FEXUnixLib_HorizonJitPublish( void *args );

static NTSTATUS fex_unix_not_supported( void *args )
{
    (void)args;
    return STATUS_NOT_SUPPORTED;
}

/* same order as enum class FEXUnixLibFunctions */
const unixlib_entry_t fex_unix_call_funcs[] =
{
    fex_unix_not_supported,         /*  0  SetHardwareTSOControl */
    fex_unix_not_supported,         /*  1  SetKernelUnalignedAtomicControl */
    fex_unix_not_supported,         /*  2  Madvise */
    fex_unix_not_supported,         /*  3  SetVMAName */
    fex_unix_not_supported,         /*  4  GetSHMStatsVMA */
    fex_unix_not_supported,         /*  5  DeleteSHMStatsFile */
    fex_unix_not_supported,         /*  6  MapFile */
    fex_unix_not_supported,         /*  7  GetPID */
    fex_unix_not_supported,         /*  8  CheckSupportsTPIDRRO_CPU */
    FEXUnixLib_HorizonJitAllocate,  /*  9  JitAllocate */
    FEXUnixLib_HorizonJitFree,      /* 10  JitFree */
    FEXUnixLib_HorizonJitPublish,   /* 11  JitPublish */
};
