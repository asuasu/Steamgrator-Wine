#!/bin/bash
# Compares Wine's file name lookup with and without the __horizon__ shortcuts, on a stand-in for the SD card
# (ignores case). Run in any image with gcc, from the repo root.
set -e
t=$(mktemp -d)
src=dlls/ntdll/unix/file.c
{
    awk '/^static BOOL stat_finds_name/,/^}/' $src | sed '1i #ifdef __horizon__' ; echo '#endif'
    awk '/^static NTSTATUS find_file_in_dir/,/^}/' $src
    awk '/^static NTSTATUS lookup_unix_name/,/^}/' $src
} | tr -d '\r' >"$t/body.c"
cat >"$t/test.c" <<'C'
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
typedef unsigned short WCHAR; typedef int BOOL; typedef unsigned char BOOLEAN; typedef unsigned int NTSTATUS, UINT;
typedef struct { unsigned short Length, MaximumLength; WCHAR *Buffer; } UNICODE_STRING;
typedef struct { UNICODE_STRING *ObjectName; } OBJECT_ATTRIBUTES;
enum { FALSE, TRUE };
enum { FILE_OPEN = 1, FILE_CREATE, FILE_OPEN_IF, FILE_OVERWRITE, FILE_OVERWRITE_IF };
#define MAX_DIR_ENTRY_LEN 255
#define INVALID_NT_CHARS '*','?','<','>','|','"'
#define STATUS_SUCCESS 0u
#define STATUS_NO_MEMORY 1u
#define STATUS_NO_SUCH_FILE 0xc000000fu
#define STATUS_OBJECT_NAME_INVALID 0xc0000033u
#define STATUS_OBJECT_NAME_NOT_FOUND 0xc0000034u
#define STATUS_OBJECT_NAME_COLLISION 0xc0000035u
#define STATUS_OBJECT_PATH_NOT_FOUND 0xc000003au
static int stats, lists;
/* the SD card: a path resolves whatever its case, and '?' is never a name */
static int sd_stat( int fd, const char *path, struct stat *st, int flags )
{
    char real[4096] = "", name[256];
    stats++;
    while (*path)
    {
        size_t n = strcspn( path, "/" );
        struct dirent *de; DIR *d; int hit = 0;
        if (!n) { path++; continue; }
        snprintf( name, sizeof(name), "%.*s", (int)n, path ); path += n;
        if (!(d = opendir( *real ? real : "/" ))) { errno = ENOENT; return -1; }
        while (!hit && (de = readdir( d ))) if (!strcasecmp( de->d_name, name ))
            { hit = 1; strcat( real, "/" ); strcat( real, de->d_name ); }
        closedir( d );
        if (!hit) { errno = ENOENT; return -1; }
    }
    return stat( *real ? real : "/", st );
}
static int sd_open( const char *path )
{
    char real[4096] = ""; char *copy = strdup( path ), *p, *save;
    int fd;
    for (p = strtok_r( copy, "/", &save ); p; p = strtok_r( NULL, "/", &save ))
    {
        DIR *d = opendir( *real ? real : "/" ); struct dirent *de; char *at = real + strlen( real );
        if (!d) break;
        while ((de = readdir( d ))) if (!strcasecmp( de->d_name, p )) { sprintf( at, "/%s", de->d_name ); break; }
        closedir( d );
        if (!de) { free( copy ); errno = ENOENT; return -1; }
    }
    free( copy );
    fd = open( *real ? real : "/", O_RDONLY );
    return fd;
}
#define fstatat sd_stat
#define openat(fd,path,...) sd_open( path )
#define fdopendir(fd) (lists++, fdopendir( fd ))
static int wcsnicmp( const WCHAR *a, const WCHAR *b, int n )
{ for (; n--; a++, b++) { int x = *a, y = *b; if (x>='A'&&x<='Z') x+=32; if (y>='A'&&y<='Z') y+=32; if (x==0xc9) x=0xe9; if (y==0xc9) y=0xe9; if (x!=y) return 1; } return 0; }
static const WCHAR *w_chr( const WCHAR *s, WCHAR c ) { for (; *s; s++) if (*s == c) return s; return NULL; }
#define wcschr w_chr
/* UTF-8 up to 0x7ff is enough here */
static int ntdll_wcstoumbs( const WCHAR *s, int n, char *d, int max, BOOL strict )
{ int k = 0; for (; n--; s++) { if (k + 2 > max) return -1; if (*s < 0x80) d[k++] = *s; else { d[k++] = 0xc0|*s>>6; d[k++] = 0x80|(*s&63); } } return k; }
static int ntdll_umbstowcs( const char *s, int n, WCHAR *d, int max )
{ int k = 0; while (n > 0) { unsigned char c = *s++; n--; if (c < 0x80) d[k++] = c; else { d[k++] = (c&31)<<6|(*s++&63); n--; } } return k; }
static BOOLEAN is_legal_8dot3_name( const WCHAR *n, int len )
{ int i, dot = -1; for (i = 0; i < len; i++) { if (n[i]=='.') { if (dot>=0) return 0; dot = i; } if (n[i]==' '||n[i]>=0x80) return 0; } if (dot<0) return len<=8; return dot && dot<=8 && len-dot-1<=3; }
static int hash_short_file_name( const WCHAR *n, int len, WCHAR *out )
{ int i; for (i = 0; i < 4; i++) out[i] = i < len && n[i] < 0x80 ? n[i] : '_'; out[4]='~'; out[5]='1'; return 6; }
static BOOLEAN get_dir_case_sensitivity( int fd, const char *dir ) { return TRUE; }
static NTSTATUS errno_to_status( int e ) { return e == ENOENT || e == ENOTDIR ? STATUS_OBJECT_PATH_NOT_FOUND : 0xc0000001; }
static NTSTATUS resolve_reparse_point( int a, int b, OBJECT_ATTRIBUTES *c, UNICODE_STRING *d, unsigned int e, unsigned int f, char **g,
        int h, int i, UINT j, BOOL k, BOOL l, unsigned int m ) { abort(); }
#include "body.c"
int main( int argc, char **argv )
{
    static const char *dirs[] = { "", "Win", "win", "WIN\\Sys", "Win\\sys", "missing", "Win\\missing", "file.txt", "LongFolder", "Long~1", "Caf\xc3\xa9", "CAF\xc3\x89" };
    static const char *names[] = { "", "a.dll", "A.DLL", "nvapi64.dll", "Sys", "sys\\", "LongFileName.txt", "LONG~1", "Long~1", "none~1", "caf\xc3\xa9.txt", "CAF\xc3\x89.TXT", "bad?name", "x.", ".." , "file.txt" };
    int d, n, how, total_stats = 0, total_lists = 0;
    for (d = 0; d < 12; d++) for (n = 0; n < 16; n++) for (how = FILE_OPEN; how <= FILE_OVERWRITE_IF; how++)
    {
        char path[300]; WCHAR w[300]; UNICODE_STRING us; OBJECT_ATTRIBUTES attr = { &us };
        int unix_len = 700, pos; char *buf = malloc( unix_len ); NTSTATUS st;
        snprintf( path, sizeof(path), "%s%s%s", dirs[d], *dirs[d] && *names[n] ? "\\" : "", names[n] );
        us.Length = 2 * ntdll_umbstowcs( path, strlen( path ), w, 300 ); us.Buffer = w;
        strcpy( buf, argv[1] ); pos = strlen( buf );
        stats = lists = 0;
        st = lookup_unix_name( -1, &attr, &us, 0, &buf, unix_len, pos, how, FALSE, FALSE, 0 );
        total_stats += stats; total_lists += lists;
        printf( "%s how %d: %08x %s\n", path, how, st, !st || st == STATUS_NO_SUCH_FILE ? buf + pos : "-" );
        free( buf );
    }
    fprintf( stderr, "%d stats, %d folder listings\n", total_stats, total_lists );
    return 0;
}
C
mkdir -p "$t/sd/Win/Sys" "$t/sd/LongFolder" "$t/sd/Café"
touch "$t/sd/Win/a.dll" "$t/sd/Win/Sys/a.dll" "$t/sd/a.dll" "$t/sd/file.txt" "$t/sd/LongFolder/LongFileName.txt" "$t/sd/Café/café.txt" "$t/sd/café.txt"
gcc -w -o "$t/old" "$t/test.c"
gcc -w -D__horizon__ -o "$t/new" "$t/test.c"
echo -n "without: "; "$t/old" "$t/sd" >"$t/old.txt"
echo -n "with:    "; "$t/new" "$t/sd" >"$t/new.txt"
diff "$t/old.txt" "$t/new.txt" && echo "same answer in $(wc -l <"$t/old.txt") lookups"
rm -rf "$t"
