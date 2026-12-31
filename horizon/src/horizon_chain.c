/* A program that starts another one: it is told it worked, and the new one runs after it leaves. Only for
 * programs in the game's folder. SG_CHAIN_OFF=1 turns it off. Build without -include horizon.h. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CHAIN_MAX 10            /* so two programs that keep opening each other stop somewhere */
#define CHAIN_GRACE_MS 4000
/* for a launcher that never shows a window. TODO: a game that draws later than this is ended */
#define CHAIN_SILENT_MS 30000
#define CHAIN_WAIT_MS 1000      /* it only waits for the other program */

/* 0 keeps the caller's timeout, which is in 100 ns */
static unsigned int chain_wait_ms( const long long *timeout )
{
    if (!timeout || *timeout >= 0) return CHAIN_WAIT_MS;  /* for ever or up to a date */
    return *timeout < -CHAIN_WAIT_MS * 10000ll ? CHAIN_WAIT_MS : 0;
}

/* length of the game's folder in path, 0 if it isn't in one */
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

static int main_failed;

/* the main program didn't load, start.exe would ask for it forever */
void horizon_chain_main_failed(void) { main_failed = 1; }

/* programs that only cost memory here, NULL if it isn't one */
const char *horizon_chain_helper( const char *path )
{
    static const char * const helpers[] = { "crash", "report", "helper", "cef", "webview", "subprocess", "unins",
                                            "redist", "setup", "install", "update", "dxweb" };
    const char *name = path, *p;
    char low[256];
    size_t i;

    for (p = path; *p; p++) if (*p == '/' || *p == '\\') name = p + 1;
    for (i = 0; name[i] && i < sizeof(low) - 1; i++) low[i] = tolower( (unsigned char)name[i] );
    low[i] = 0;
    for (i = 0; i < sizeof(helpers) / sizeof(helpers[0]); i++) if (strstr( low, helpers[i] )) return "a helper program";
    return NULL;
}

static const char *chain_refusal( const char *parent, const char *child )
{
    size_t len = game_folder( parent ), n = strlen( child );

    if (!len || strncasecmp( parent, child, len )) return "not in the game's folder";
    if (main_failed && !strcasecmp( parent, child )) return "it did not load";
    if (strstr( child, "/../" ) || strchr( child, '"' )) return "path";
    if (n < 4 || strcasecmp( child + n - 4, ".exe" )) return "not an .exe";
    return horizon_chain_helper( child );
}

static const char *command_args( const char *cmd )
{
    int quoted = 0;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    for (; *cmd && (quoted || (*cmd != ' ' && *cmd != '\t')); cmd++) if (*cmd == '"') quoted = !quoted;
    while (*cmd == ' ' || *cmd == '\t') cmd++;
    return cmd;
}

/* Started before the caller has a window, the other program may be only a helper of the game. */
static int has_window, tentative;

static void chain_asked(void) { tentative = !has_window; }

/* 1 when the waiting program must be forgotten */
static int chain_window_drops(void)
{
    int drop = tentative;
    has_window = 1;
    tentative = 0;
    return drop;
}

#ifndef HORIZON_CHAIN_TEST
#include <sys/stat.h>
#include <switch.h>

#define WINE_DIR "sdmc:/steamgrator/wine"

static char *launch_env;             /* launch.env's text: the next program needs it all, the token too */
static char return_path[512], self_path[512], program_path[600];
static char next_args[1900];
static volatile u64 next_tick;       /* when it was asked for; 0: nothing waits */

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

/* call once, before Wine starts */
void horizon_chain_init( const char *self, const char *program )
{
    snprintf( self_path, sizeof(self_path), "%s", self && *self ? self : "sdmc:/steamgrator/wine/wine.nro" );
    snprintf( program_path, sizeof(program_path), "%s", program );
    atexit( chain_exit );
}

/* 1 when path will run after this program ends */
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
    chain_asked();
    next_tick = armGetSystemTick();
    fprintf( stderr, "nro: chain: %s runs when this program ends\n", next_args );
    return 1;
}

void horizon_chain_window_shown(void)
{
    if (!chain_window_drops() || !next_tick) return;
    next_tick = 0;
    fprintf( stderr, "nro: chain: this program opened its window: %s will not run\n", next_args );
}

/* hot path: keep it to one load */
int horizon_chain_pending(void) { return next_tick != 0; }

unsigned int horizon_chain_wait_ms( const long long *timeout ) { return chain_wait_ms( timeout ); }

/* returns 1 only once, when the program should have left by now */
int horizon_chain_due(void)
{
    static int told;
    if (!next_tick || armTicksToNs( armGetSystemTick() - next_tick ) < (tentative ? CHAIN_SILENT_MS : CHAIN_GRACE_MS) * 1000000ull) return 0;
    if (__atomic_exchange_n( &told, 1, __ATOMIC_ACQ_REL )) return 0;
    fprintf( stderr, "nro: chain: the program is still here: ending it\n" );
    return 1;
}
#endif
