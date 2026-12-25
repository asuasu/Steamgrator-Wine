/* horizon_chain.c: a program that starts another one, in the only process there is.
 *
 * Games come in two programs: a launcher that saves the settings and starts the game, or a game that opens
 * its launcher when there are no settings yet (AKIBA'S TRIP: refused, it went on without them and stayed
 * on a black screen). There is one process here and no fork, so the second program takes the first one's
 * place: NtCreateUserProcess (patch 0045) tells the caller it worked, the caller leaves (by itself, as launchers
 * do, or after CHAIN_GRACE_MS at its next look for messages or wait, or CHAIN_WAIT_MS into a wait for the second
 * program's end: Unreal's launcher has no window and only waits for the game), and the exit asks hbloader for wine.nro again
 * with the new program and the same launch.env. The end of the last program returns to the app as always.
 *
 * Only for programs in the game's own folder, and not for helpers that live beside the game (crash
 * handlers, web views, installers): for those CreateProcess still fails, as before. SG_CHAIN_OFF=1 in env.txt
 * turns it off. The checks are plain C: horizon/test/chain_test.c. Compiled WITHOUT -include horizon.h. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CHAIN_MAX 10            /* programs in a row: two that keep opening each other end somewhere */
#define CHAIN_GRACE_MS 4000
#define CHAIN_WAIT_MS 1000      /* the caller waits for the second program: nothing left to do but leave */

/* how long a wait on the second program really lasts, in ms: 0 leaves the caller's timeout (in 100 ns, negative
 * when relative, NULL for ever) as it is; past the result, the caller has to end */
static unsigned int chain_wait_ms( const long long *timeout )
{
    if (!timeout || *timeout >= 0) return CHAIN_WAIT_MS;  /* for ever or up to a date */
    return *timeout < -CHAIN_WAIT_MS * 10000ll ? CHAIN_WAIT_MS : 0;
}

/* length of "/steamgrator/library/<appid>/common/<game>/" at the start of path, 0 when it is not there */
static size_t game_folder( const char *path )
{
    static const char lib[] = "/steamgrator/library/";
    const char *p = path + sizeof(lib) - 1;

    if (strncasecmp( path, lib, sizeof(lib) - 1 ) || !isdigit( (unsigned char)*p )) return 0;
    while (isdigit( (unsigned char)*p )) p++;
    if (strncasecmp( p, "/common/", 8 )) return 0;
    if (!(p = strchr( p + 8, '/' ))) return 0;
    return p + 1 - path;
}

/* why child can't take parent's place, or NULL when it can */
static const char *chain_refusal( const char *parent, const char *child )
{
    static const char * const helpers[] = { "crash", "report", "helper", "cef", "webview", "subprocess", "unins",
                                            "redist", "setup", "install", "update", "dxweb" };
    size_t len = game_folder( parent ), n = strlen( child ), i;
    const char *name = strrchr( child, '/' );
    char low[256];

    if (!len || strncasecmp( parent, child, len )) return "not in the game's folder";
    if (strstr( child, "/../" ) || strchr( child, '"' )) return "path";
    if (n < 4 || strcasecmp( child + n - 4, ".exe" )) return "not an .exe";
    for (i = 0; name[i + 1] && i < sizeof(low) - 1; i++) low[i] = tolower( (unsigned char)name[i + 1] );
    low[i] = 0;
    for (i = 0; i < sizeof(helpers) / sizeof(helpers[0]); i++) if (strstr( low, helpers[i] )) return "a helper program";
    return NULL;
}

/* what follows the program's name in a command line */
static const char *command_args( const char *cmd )
{
    int quoted = 0;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    for (; *cmd && (quoted || (*cmd != ' ' && *cmd != '\t')); cmd++) if (*cmd == '"') quoted = !quoted;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    return cmd;
}

#ifndef HORIZON_CHAIN_TEST
#include <sys/stat.h>
#include <switch.h>

#define WINE_DIR "sdmc:/steamgrator/wine"

static char *launch_env;             /* launch.env's text: the next program needs it all, the token too */
static char return_path[512], self_path[512], program_path[600];
static char next_args[1900];         /* hbloader's argument line (2 KB) */
static volatile u64 next_tick;       /* when it was asked for; 0: nothing waits */

/* nro_main.c, as it reads what the app left */
void horizon_chain_launch_env( const char *line )
{
    size_t old = launch_env ? strlen( launch_env ) : 0, n = strlen( line );
    char *text = realloc( launch_env, old + n + 2 );

    if (!text) return;
    memcpy( text + old, line, n );
    strcpy( text + old + n, "\n" );
    launch_env = text;
}

void horizon_chain_return_path( const char *path ) { snprintf( return_path, sizeof(return_path), "%s", path ); }

static int write_text( const char *path, const char *text, const char *more )
{
    FILE *f = fopen( path, "wb" );
    if (!f) return 0;
    fprintf( f, "%s%s", text, more );
    return !fclose( f );
}

static void chain_exit(void)
{
    const char *count = getenv( "SG_CHAIN" );
    char more[32];

    if (!next_tick) return;
    snprintf( more, sizeof(more), "SG_CHAIN=%d\n", (count ? atoi( count ) : 0) + 1 );
    if (!write_text( WINE_DIR "/launch.env", launch_env, more )) { fprintf( stderr, "nro: chain: no launch.env\n" ); return; }
    if (return_path[0]) write_text( WINE_DIR "/return.txt", return_path, "\n" );
    fprintf( stderr, "nro: chain: next %s: rc %#x\n", next_args, envSetNextLoad( self_path, next_args ) );
}

/* nro_main.c, once: register before Wine starts (the SD is still there when it runs) */
void horizon_chain_init( const char *self, const char *program )
{
    snprintf( self_path, sizeof(self_path), "%s", self && *self ? self : "sdmc:/steamgrator/wine/wine.nro" );
    snprintf( program_path, sizeof(program_path), "%s", program );
    atexit( chain_exit );
}

/* ntdll's NtCreateUserProcess: 1 when path will run after this program ends */
int horizon_chain_process( const char *path, const char *command_line )
{
    const char *off = getenv( "SG_CHAIN_OFF" ), *count = getenv( "SG_CHAIN" ), *why, *args = command_args( command_line );
    char sd[620];
    struct stat st;

    if (off && off[0] == '1') why = "off";
    else if (!launch_env || !envHasNextLoad()) why = "not started by the app";
    else if (next_tick) why = "another one waits";
    else if (count && atoi( count ) >= CHAIN_MAX) why = "too many in a row";
    else why = chain_refusal( program_path, path );
    snprintf( sd, sizeof(sd), "sdmc:%s", path );
    if (!why && stat( sd, &st )) why = "no such file";
    if (!why && snprintf( next_args, sizeof(next_args), "%s \"%s\"%s%s", self_path, path, *args ? " " : "", args ) >=
        (int)sizeof(next_args)) why = "command line too long";
    if (why)
    {
        fprintf( stderr, "nro: chain: %s refused: %s\n", path, why );
        return 0;
    }
    next_tick = armGetSystemTick();
    fprintf( stderr, "nro: chain: %s runs when this program ends\n", next_args );
    return 1;
}

/* ntdll's waits: whether another program waits for this one to end (one load, they are a hot path) */
int horizon_chain_pending(void) { return next_tick != 0; }

unsigned int horizon_chain_wait_ms( const long long *timeout ) { return chain_wait_ms( timeout ); }

/* horizon_drv.c, looking for messages, and ntdll's waits: 1 (once) when the program should have left by now */
int horizon_chain_due(void)
{
    static int told;
    if (!next_tick || armTicksToNs( armGetSystemTick() - next_tick ) < CHAIN_GRACE_MS * 1000000ull) return 0;
    if (__atomic_exchange_n( &told, 1, __ATOMIC_ACQ_REL )) return 0;
    fprintf( stderr, "nro: chain: the program is still here: ending it\n" );
    return 1;
}
#endif
