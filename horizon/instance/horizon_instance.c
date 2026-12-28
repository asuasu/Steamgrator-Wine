/* The way into one copy of Wine's Unix side, see horizon_process.h. Build without -include horizon.h. */
#include <hzposix.h>
#include "../src/horizon_process.h"

extern void __wine_main( int argc, char *argv[] );                    /* ntdll/unix/loader.c */
extern void horizon_adopt_first_teb(void);                            /* ntdll/unix/virtual.c */
extern void horizon_ring_threads(void);                               /* ntdll/unix/virtual.c */
extern int horizon_running_threads(void);
extern void horizon_release_memory(void);
extern void horizon_vulkan_release_host_memory(void);                 /* win32u/vulkan.c */
extern int FEXUnixLib_HorizonJitReleaseAll(void);
extern int horizon_register_net_unixlibs(void);
extern int horizon_register_crypto_unixlibs(void);
extern int horizon_register_shared_libs(void);                        /* nro_main.c */
extern const void *fex_unix_call_funcs[];                             /* fex_unixlib.c */

/* Wine looks for these names, build.sh renames the C symbols. 32-bit programs fail with 0xc0000139 without
 * the wow64 one. */
#define TABLE(name) \
extern const void *name##_unix_call_funcs[], *name##_unix_call_wow64_funcs[]; \
static const hz_dl_sym name##_syms[] = { { "__wine_unix_call_funcs", (void *)name##_unix_call_funcs }, \
                                         { "__wine_unix_call_wow64_funcs", (void *)name##_unix_call_wow64_funcs }, { NULL, NULL } };
TABLE(ws2_32)
TABLE(winevulkan)
TABLE(opengl32)
TABLE(wineoss)
TABLE(winegstreamer)
extern const void *win32u_unix_call_funcs[];
static const hz_dl_sym win32u_syms[] = { { "__wine_unix_call_funcs", (void *)win32u_unix_call_funcs }, { NULL, NULL } };
static const hz_dl_sym fex_syms[] = { { "__wine_unix_call_funcs", (void *)fex_unix_call_funcs }, { NULL, NULL } };

static int register_libs(void)
{
    return horizon_register_shared_libs() || horizon_register_crypto_unixlibs() || horizon_register_net_unixlibs() ||
           hz_dl_register( "win32u.so", win32u_syms ) || hz_dl_register( "winevulkan.so", winevulkan_syms ) ||
           hz_dl_register( "opengl32.so", opengl32_syms ) || hz_dl_register( "wineoss.so", wineoss_syms ) ||
           hz_dl_register( "winegstreamer.so", winegstreamer_syms ) || hz_dl_register( "ws2_32.so", ws2_32_syms ) ||
           hz_dl_register( "libarm64ecfex.so", fex_syms ) || hz_dl_register( "libwow64fex.so", fex_syms ) ? -1 : 0;
}

static void release_drivers(void)
{
    horizon_adopt_first_teb();
    horizon_vulkan_release_host_memory();
}

extern char hz_instance_data[], hz_instance_data_end[], hz_instance_bss[], hz_instance_bss_end[];  /* instance.ld */

const struct horizon_instance horizon_instance =
{
    __wine_main, register_libs, horizon_ring_threads, horizon_running_threads, release_drivers,
    FEXUnixLib_HorizonJitReleaseAll, horizon_release_memory,
    hz_instance_data, hz_instance_data_end, hz_instance_bss, hz_instance_bss_end,
};
