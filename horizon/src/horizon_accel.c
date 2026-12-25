/* horizon_accel.c: the FEX acceleration options and the memory lender switch, chosen in the Steamgrator
 * app (app/source/ui.cpp, Settings: Minus in the library) and kept on the SD in
 * sdmc:/steamgrator/wine/fex-preset.txt:
 *
 *   preset=fast              safe | fast | fastest | custom (the base for options the file leaves out)
 *   lender=on                on | off (no line: the preset's, for old files: off with safe)
 *   lender_pos=middle        start | middle | end: where in a never-written run the lender takes pages
 *                            (hz_lend_set_position; no line or another value: middle; HZ_LEND_POS wins)
 *   fex.TSOEnabled=1         one line per FEX option set by hand (the app writes them all)
 *   dxvk.hud=off             off | fps | full: DXVK_HUD (none, "fps", "fps,frametimes,gpuload,compiler") and GALLIUM_HUD for OpenGL
 *   dxvk.compilers=2         1..4: DXVK_CONFIG dxvk.numCompilerThreads
 *   dxvk.gpu_memory=2048     auto | MB: DXVK_CONFIG dxgi.maxDeviceMemory and maxSharedMemory (auto: the driver's)
 *   lender_max_mb=3072       128..3072 in 128 MB steps: the most memory lent at once (hz_lend_set_limit)
 *   mem.kernel_stack_kb=1024 256 | 512 | 1024: WINE_KERNEL_STACK_SIZE, each thread's Wine kernel stack, also the
 *                            floor of FEX's emulator stack (virtual_alloc_thread_stack)
 *   mem.lazy_reserve=1       1 | 0: WINE_HORIZON_LAZY_RESERVE, big reserve-only PAGE_NOACCESS regions hold no memory
 *                            until committed (ntdll virtual.c allocate_virtual_memory; no line: 1)
 *   mem.extended_reserve=0   0 | 1: HZ_LAZY_VA_GB=96, address space for programs that reserve a lot at once (Unreal 5:
 *                            48 GB) instead of 32 GB; 64-bit games only (WoW64 sets its memory up before this)
 *   input.hid_pad=auto       auto | on | off: WINE_HORIZON_HID_PAD, the console pad also as a HID Xbox 360 pad
 *                            (ntdll unix/hidpad.c); auto (no line): on for Unity games (nro_main.c)
 *   overlay.corner=br        tl | tr | bl | br: STEAMGRATOR_OVERLAY_CORNER, where the achievement notification shows
 *                            (our DXVK draws it, our steamclient calls it; no line: br)
 *
 * A game with its own settings (the app's per-game page) has the same file in
 * sdmc:/steamgrator/wine/games/<appid>.txt; the app names it in launch.env (SG_GAME_SETTINGS) and it is read
 * instead of the global one. The DXVK lines take no part in the presets.
 *
 * FEX reads its configuration once per process: FEX::Config::LoadConfig (ARM64EC Module.cpp ProcessInit)
 * builds the config layers from the environment (FEX_<OPTION>, upper case), and every option here is
 * "AffectsCodeGen" (fex/src/FEXCore/Source/Interface/Config/Config.json.in). horizon_accel_startup sets
 * the FEX_* variables before Wine starts (Wine copies the unix environment into the Windows one, where
 * FEX's EnvLoader reads it), so a change applies at the next launch. Values in env.txt (loaded first) win.
 *
 * Only the options in the table below are taken from the file. Not among them, on purpose: GuestNullChecks
 * and CooperativeSuspend (nro_main.c: without them a null read or a suspend ends the process, the Switch 2
 * can't catch faults) and SMCChecks=mtrack (write-protects code pages: the write fault ends the process).
 *
 * The app keeps two groups apart. The performance profiles (the app's "Perfil de desempenho"; the file keys stay)
 * only trade speed for fidelity to the x86 (FEX's defaults except where noted):
 *   safe     "Mais fiel": full x86 memory ordering: vector loads/stores and REP MOVS/STOS atomic too, flags kept
 *            across call/ret (ABILocalFlags=0), all W+X code hash-checked (SMCChecks=wxfull)
 *   fast     "Equilibrado": FEX's own defaults (every run before the presets), except no nop after TSO loads/stores
 *            (TSOBackpatchPadding=0, see fastest). The default.
 *   fastest  "Fastest (unstable)": no TSO emulation ("highly likely to break any multithreaded application"),
 *            x87 in 64-bit precision; no nop after TSO loads/stores (TSOBackpatchPadding=0: the nop is the slot the
 *            unaligned-access handler patches into a half-barrier, and Horizon never delivers that fault; it only
 *            matters with TSOEnabled=1 set by hand)
 * The compatibility settings (the app's "Compatibilidade": what a game needs to run at all) take no part in the
 * profiles in the app, which always writes their lines: lender, lender_pos, lender_max_mb, fex.CallRetStackKB, mem.*,
 * dxvk.gpu_memory. Only for a file without the "lender=" line (written by hand, or by an app before the profiles) does
 * the preset still choose the lender, as it always did: off with safe, on with the others (preset_lender below; the
 * app's settings_load reads such a file the same way). fex.SMCChecks is on that page too, but the profiles set it: safe
 * checks wxfull, fast and fastest wximage. SMCChecks wxfull/wximage are this port's own modes: wximage skips
 * the per-block hash check on image code sections the PE header marks non-writable, which copy protections set RWX
 * once and never change; logs31, DS3: 85% of blocks hash-checked, 0 failures. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <hzposix.h>

void horizon_audio_load_chime(void);  /* horizon_audio.c */

#define PRESET_FILE "sdmc:/steamgrator/wine/fex-preset.txt"

enum { ACCEL_SAFE, ACCEL_FAST, ACCEL_FASTEST, ACCEL_COUNT };
static const char *const preset_names[ACCEL_COUNT] = { "safe", "fast", "fastest" };
/* the lender for a file without a "lender=" line (the app always writes one; see above) */
static const int preset_lender[ACCEL_COUNT] = { 0, 1, 1 };

static const struct
{
    const char *name;                 /* FEX's option name, as in the file (fex.<name>) */
    const char *values[ACCEL_COUNT];  /* per preset; for CallRetStackKB (compatibility, not part of the app's
                                       * profiles) only when the file has no line for it */
    const char *allowed;              /* the values accepted from the file, '|' separated; NULL: a number */
} options[] =
{
    { "TSOEnabled",            { "1", "1", "0" },                "0|1" },
    { "VectorTSOEnabled",      { "1", "0", "0" },                "0|1" },
    { "MemcpySetTSOEnabled",   { "1", "0", "0" },                "0|1" },
    { "HalfBarrierTSOEnabled", { "1", "1", "1" },                "0|1" },
    { "TSOBackpatchPadding",   { "1", "0", "0" },                "0|1" },
    { "VolatileMetadata",      { "1", "1", "1" },                "0|1" },
    { "X87ReducedPrecision",   { "0", "0", "1" },                "0|1" },
    { "Multiblock",            { "1", "1", "1" },                "0|1" },
    { "MaxInst",               { "5000", "5000", "5000" },       NULL },
    { "SMCChecks",             { "wxfull", "wximage", "wximage" }, "wximage|wxfull|full|none" },
    { "DisableL2Cache",        { "1", "1", "1" },                "0|1" },
    { "DynamicL1Cache",        { "1", "1", "1" },                "0|1" },
    { "ABILocalFlags",         { "0", "1", "1" },                "0|1" },
    { "CallRetStackKB",        { "4096", "4096", "4096" },       "256|512|1024|2048|4096" },
    { "CallRetRing",           { "1", "1", "1" },                "0|1" },
    { "RetMissDispatch",       { "1", "1", "1" },                "0|1" },
    { "BlockHeaderLookup",     { "1", "1", "1" },                "0|1" },
};
#define NUM_OPTIONS (sizeof(options) / sizeof(options[0]))

static int allowed( int i, const char *v )
{
    const char *a = options[i].allowed;
    size_t n = strlen( v );

    if (!a)
    {
        long x;
        char *end;
        if (!n) return 0;
        x = strtol( v, &end, 10 );
        return !*end && x >= 100 && x <= 100000;
    }
    while (*a)
    {
        const char *bar = strchr( a, '|' );
        size_t len = bar ? (size_t)(bar - a) : strlen( a );
        if (len == n && !strncmp( a, v, n )) return 1;
        if (!bar) break;
        a = bar + 1;
    }
    return 0;
}

static void env_name( char *out, size_t size, const char *option )
{
    size_t i = snprintf( out, size, "FEX_" );
    for (; *option && i + 1 < size; option++) out[i++] = toupper( (unsigned char)*option );
    out[i] = 0;
}

/* main, after env.txt and before the port's own FEX_* defaults and Wine: the file's options into FEX_*,
 * the lender switch */
void horizon_accel_startup(void)
{
    char line[160], var[48], summary[512], dxvk_config[160];
    char values[NUM_OPTIONS][16];
    char hud[8] = "off", gpu_memory[8] = "2048", corner[4] = "br";
    int preset = ACCEL_FAST, custom = 0, lender = -1, from_file = 0, lender_pos = HZ_LEND_POS_MIDDLE, compilers = 2;
    int lazy_reserve = 1, extended_reserve = 0, lender_max_mb = 3072, kernel_stack_kb = 1024;
    size_t i, len;
    const char *path = getenv( "SG_GAME_SETTINGS" );
    FILE *f = path && *path ? fopen( path, "r" ) : NULL;

    if (path && *path && !f) fprintf( stderr, "nro: game settings %s missing, using the global ones\n", path );
    if (!f)
    {
        path = PRESET_FILE;
        f = fopen( path, "r" );
    }

    memset( values, 0, sizeof(values) );
    if (f)
    {
        while (fgets( line, sizeof(line), f ))
        {
            len = strlen( line );
            while (len && (line[len - 1] == '\n' || line[len - 1] == '\r' || line[len - 1] == ' ')) line[--len] = 0;
            if (!strncmp( line, "preset=", 7 ))
            {
                int p;
                for (p = 0; p < ACCEL_COUNT; p++) if (!strcmp( line + 7, preset_names[p] )) break;
                if (p < ACCEL_COUNT) preset = p;
                else if (!strcmp( line + 7, "custom" )) custom = 1;
                else fprintf( stderr, "nro: %s: unknown preset \"%s\", using fast\n", path, line + 7 );
            }
            else if (!strncmp( line, "lender=", 7 )) lender = strcmp( line + 7, "off" ) != 0;
            else if (!strncmp( line, "lender_pos=", 11 ))
            {
                if (!strcmp( line + 11, "start" )) lender_pos = HZ_LEND_POS_START;
                else if (!strcmp( line + 11, "middle" )) lender_pos = HZ_LEND_POS_MIDDLE;
                else if (!strcmp( line + 11, "end" )) lender_pos = HZ_LEND_POS_END;
                else
                {
                    lender_pos = HZ_LEND_POS_MIDDLE;
                    fprintf( stderr, "nro: %s: WARNING lender_pos=%s is not start|middle|end, using middle\n", path, line + 11 );
                }
            }
            else if (!strncmp( line, "lender_max_mb=", 14 ))
            {
                int mb = atoi( line + 14 );
                mb = (mb + 64) / 128 * 128;  /* the app's steps, 128 MB to 3 GB */
                lender_max_mb = mb < 128 ? 128 : mb > 3072 ? 3072 : mb;
            }
            else if (!strncmp( line, "mem.kernel_stack_kb=", 20 ))
            {
                int kb = atoi( line + 20 );
                if (kb == 256 || kb == 512 || kb == 1024) kernel_stack_kb = kb;
                else fprintf( stderr, "nro: %s: mem.kernel_stack_kb=%s is not 256|512|1024\n", path, line + 20 );
            }
            else if (!strncmp( line, "mem.lazy_reserve=", 17 )) lazy_reserve = strcmp( line + 17, "0" ) != 0;
            else if (!strncmp( line, "mem.extended_reserve=", 21 )) extended_reserve = !strcmp( line + 21, "1" );
            else if (!strncmp( line, "input.hid_pad=", 14 ))
            {
                /* the console pad as a HID device (ntdll unix/hidpad.c); auto: nro_main.c decides (Unity games) */
                if (!strcmp( line + 14, "on" )) setenv( "WINE_HORIZON_HID_PAD", "1", 0 );  /* env.txt wins */
                else if (!strcmp( line + 14, "off" )) setenv( "WINE_HORIZON_HID_PAD", "0", 0 );
                else if (strcmp( line + 14, "auto" ))
                    fprintf( stderr, "nro: %s: input.hid_pad=%s is not auto|on|off\n", path, line + 14 );
            }
            else if (!strncmp( line, "overlay.corner=", 15 ))
            {
                const char *v = line + 15;
                if (strlen( v ) == 2 && strchr( "tb", v[0] ) && strchr( "lr", v[1] )) strcpy( corner, v );
            }
            else if (!strncmp( line, "dxvk.hud=", 9 ))
            {
                if (!strcmp( line + 9, "off" ) || !strcmp( line + 9, "fps" ) || !strcmp( line + 9, "full" )) strcpy( hud, line + 9 );
            }
            else if (!strncmp( line, "dxvk.compilers=", 15 ))
            {
                int n = atoi( line + 15 );
                if (n >= 1 && n <= 4) compilers = n;
            }
            else if (!strncmp( line, "dxvk.gpu_memory=", 16 ))
            {
                int n = atoi( line + 16 );
                if (!strcmp( line + 16, "auto" ) || (n >= 256 && n <= 8192 && strlen( line + 16 ) < sizeof(gpu_memory)))
                    strcpy( gpu_memory, line + 16 );
            }
            else if (!strncmp( line, "fex.", 4 ))
            {
                char *eq = strchr( line, '=' );
                if (!eq) continue;
                *eq = 0;
                for (i = 0; i < NUM_OPTIONS; i++) if (!strcmp( line + 4, options[i].name )) break;
                if (i == NUM_OPTIONS) fprintf( stderr, "nro: %s: option %s is not settable here\n", path, line + 4 );
                else if (!allowed( i, eq + 1 ) || strlen( eq + 1 ) >= sizeof(values[i]))
                    fprintf( stderr, "nro: %s: %s=%s is not a valid value\n", path, line + 4, eq + 1 );
                else
                {
                    strcpy( values[i], eq + 1 );
                    from_file++;
                }
            }
        }
        fclose( f );
    }
    if (lender < 0) lender = preset_lender[preset];

    summary[0] = 0;
    for (i = 0; i < NUM_OPTIONS; i++)
    {
        const char *value = values[i][0] ? values[i] : options[i].values[preset];
        const char *cur;

        env_name( var, sizeof(var), options[i].name );
        cur = getenv( var );
        if (cur && strcmp( cur, value ))
            fprintf( stderr, "nro: %s=%s from env.txt overrides the settings' %s\n", var, cur, value );
        setenv( var, value, 0 );
        len = strlen( summary );
        snprintf( summary + len, sizeof(summary) - len, "%s%s=%s", i ? " " : "", options[i].name, getenv( var ) );
    }
    /* DXVK: env.txt still wins (setenv without overwrite), as for the FEX options */
    if (strcmp( hud, "off" )) setenv( "DXVK_HUD", strcmp( hud, "fps" ) ? "fps,frametimes,gpuload,compiler,memory" : "fps", 0 );
    /* OpenGL games draw through Mesa's Zink (libouncevk-gl), whose own HUD is GALLIUM_HUD; no cpu graph:
     * it reads /proc/stat, which Horizon has not (Neptunia Re;Birth1 showed no overlay with DXVK_HUD alone) */
    if (strcmp( hud, "off" )) setenv( "GALLIUM_HUD", strcmp( hud, "fps" ) ? "fps,frametime" : "fps", 0 );
    if (!strcmp( gpu_memory, "auto" ))
        snprintf( dxvk_config, sizeof(dxvk_config), "dxvk.numCompilerThreads = %d", compilers );
    else
        snprintf( dxvk_config, sizeof(dxvk_config), "dxvk.numCompilerThreads = %d; dxgi.maxDeviceMemory = %s; dxgi.maxSharedMemory = %s",
                  compilers, gpu_memory, gpu_memory );
    setenv( "DXVK_CONFIG", dxvk_config, 0 );
    setenv( "STEAMGRATOR_OVERLAY_CORNER", corner, 0 );  /* always: our steamclient does nothing without it */
    horizon_audio_load_chime();
    setenv( "WINE_HORIZON_LAZY_RESERVE", lazy_reserve ? "1" : "0", 0 );  /* env.txt wins */
    if (extended_reserve) setenv( "HZ_LAZY_VA_GB", "96", 0 );  /* before the first mmap; env.txt wins */
    {
        char kb[16];
        snprintf( kb, sizeof(kb), "%d", kernel_stack_kb );
        setenv( "WINE_KERNEL_STACK_SIZE", kb, 0 );  /* env.txt wins */
    }
    hz_lend_set_enabled( lender );
    hz_lend_set_position( lender_pos );
    hz_lend_set_limit( (size_t)lender_max_mb << 20 );
    fprintf( stderr, "nro: FEX settings (%s, %s%s, %d set by hand): %s; memory lender %s%s, position %s%s; DXVK %s, HUD %s\n",
             f ? path : "no file: defaults", custom ? "custom on " : "preset ", preset_names[preset], from_file,
             summary, lender ? "on" : "off", lender && !hz_lend_enabled() ? " (but HZ_LEND_MIN_MB=0 keeps it off)" : "",
             hz_lend_position_name( hz_lend_position() ),
             hz_lend_position() != lender_pos ? " (HZ_LEND_POS overrides the setting)" : "",
             getenv( "DXVK_CONFIG" ), getenv( "DXVK_HUD" ) ? getenv( "DXVK_HUD" ) : "off" );
}
