/* Unixlib of libarm64ecfex (the FEX x86-64 -> ARM64EC emulator the Wine PE side loads as
 * libarm64ecfex.dll). Wine's PE side calls into it through NtQueryVirtualMemory(MemoryWineLoadUnixLibByName),
 * which dlsym's "__wine_unix_call_funcs" and calls the entry at the index of FEXUnixLibFunctions.
 * On Horizon there is no dlopen: the NRO entry publishes this table with
 *   hz_dl_register("libarm64ecfex.so", {{"__wine_unix_call_funcs", fex_unix_call_funcs}, {0,0}});
 * The C symbol is fex_unix_call_funcs, not __wine_unix_call_funcs: every Wine unixlib defines that global
 * and they all link into one NRO (the dlsym string stays "__wine_unix_call_funcs").
 *
 * Only the JIT calls are implemented here. The host (Horizon/kaiHEN) never allows RWX, so FEX uses the
 * RW/RX split (fex/patches/0001): JitAllocate/JitFree/JitPublish are FEXUnixLib_HorizonJit* in
 * fex/src/Source/Windows/UnixLib/FEXUnixLibHorizonJit.cpp (jitCreate + kaihenJitPublishRanges). The rest
 * of the table is not used on this target -> STATUS_NOT_SUPPORTED (shortcut: if a first boot shows FEX
 * calling one of them, implement that entry; see horizon/README.md "FEX" #2). */

#include <stdint.h>

typedef int32_t NTSTATUS;                       /* Wine's NTSTATUS (LONG) == FEX's int32_t here */
#define STATUS_NOT_SUPPORTED ((NTSTATUS)0xC00000BBL)

typedef NTSTATUS (*unixlib_entry_t)( void *args );

/* defined in FEXUnixLibHorizonJit.cpp (extern "C"), linked from the FEX library into the NRO */
NTSTATUS FEXUnixLib_HorizonJitAllocate( void *args );
NTSTATUS FEXUnixLib_HorizonJitFree( void *args );
NTSTATUS FEXUnixLib_HorizonJitPublish( void *args );

static NTSTATUS fex_unix_not_supported( void *args )
{
    (void)args;
    return STATUS_NOT_SUPPORTED;
}

/* order = enum class FEXUnixLibFunctions (fex/src/Source/Windows/UnixLib/FEXUnixLib.h) */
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
