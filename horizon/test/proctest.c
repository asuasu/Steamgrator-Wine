/* Two programs alive at once: wait, exit code, named and inherited objects, pipe, TerminateProcess, many starts.
 * The result goes to proctest.txt beside it. Exit code = number of failures. No CRT.
 *   x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o proctest.exe proctest.c -lkernel32  (horizon/build.sh pe) */
#include <windows.h>

static HANDLE out;
static int fails;
static char self[MAX_PATH];
static HANDLE map, go, in_child;
static volatile LONG *shared;     /* [0] child's sum, [1] child's pid, [2] child is looping */
static int private_value = 1;     /* .data: each program must have its own */

static void check( int ok, const char *what, DWORD value )
{
    char line[200], num[16];
    int i = 15;
    DWORD n;

    if (!ok) fails++;
    num[i] = 0;
    do num[--i] = "0123456789abcdef"[value & 15]; while (value >>= 4);
    lstrcpyA( line, ok ? "ok   " : "FAIL " );
    lstrcatA( line, what );
    lstrcatA( line, "  0x" );
    lstrcatA( line, num + i );
    lstrcatA( line, "\r\n" );
    WriteFile( out, line, lstrlenA( line ), &n, NULL );
    FlushFileBuffers( out );
}

static DWORD WINAPI forever( void *arg ) { WaitForSingleObject( in_child, INFINITE ); return 0; }
static DWORD WINAPI busy( void *arg ) { volatile LONG n = 0; for (;;) n++; return 0; }

static HANDLE start( const char *mode, HANDLE std_in )
{
    STARTUPINFOA si;
    PROCESS_INFORMATION pi;
    char cmd[MAX_PATH + 32];
    char *p = (char *)&si;
    unsigned int i;

    for (i = 0; i < sizeof(si); i++) ((volatile char *)p)[i] = 0;
    si.cb = sizeof(si);
    if (std_in)
    {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = std_in;
    }
    lstrcpyA( cmd, "\"" );
    lstrcatA( cmd, self );
    lstrcatA( cmd, "\" " );
    lstrcatA( cmd, mode );
    if (!CreateProcessA( self, cmd, NULL, NULL, std_in != NULL, 0, NULL, NULL, &si, &pi ))
    {
        check( 0, "CreateProcess", GetLastError() );
        return NULL;
    }
    CloseHandle( pi.hThread );
    return pi.hProcess;
}

static int open_shared( int create )
{
    map = create ? CreateFileMappingA( INVALID_HANDLE_VALUE, NULL, PAGE_READWRITE, 0, 4096, "proctest_mem" )
                 : OpenFileMappingA( FILE_MAP_ALL_ACCESS, FALSE, "proctest_mem" );
    if (map) shared = MapViewOfFile( map, FILE_MAP_ALL_ACCESS, 0, 0, 0 );
    go = CreateEventA( NULL, TRUE, FALSE, "proctest_go" );
    return shared != NULL && go;
}

static DWORD child( char mode )
{
    char text[8];
    DWORD n = 0;

    if (!open_shared( 0 )) return 90;
    if (private_value != 1) return 91;
    private_value = 2;
    shared[1] = GetCurrentProcessId();
    in_child = CreateEventA( NULL, TRUE, FALSE, NULL );
    if (mode == 'q') return 7;                     /* quick */
    if (mode == 'w')                               /* waits for the parent */
    {
        SetEvent( go );
        while (shared[0] != 5) Sleep( 5 );
        return 42;
    }
    if (mode == 'p')                               /* reads the pipe it inherited */
        return ReadFile( GetStdHandle( STD_INPUT_HANDLE ), text, 5, &n, NULL ) && n == 5 && text[4] == 'o' ? 55 : 56;
    /* one thread that waits and one that never calls the system */
    CreateThread( NULL, 0, forever, NULL, 0, NULL );
    CreateThread( NULL, 0, busy, NULL, 0, NULL );
    Sleep( 100 );
    if (mode == 'x') ExitProcess( 77 );            /* leaves with both still there */
    InterlockedExchange( &shared[2], 1 );
    WaitForSingleObject( in_child, INFINITE );
    return 92;
}

static DWORD finish( HANDLE process, DWORD *wait )
{
    DWORD code = 0xdead;
    *wait = WaitForSingleObject( process, 20000 );
    GetExitCodeProcess( process, &code );
    CloseHandle( process );
    return code;
}

void entry(void)
{
    char *cmd = GetCommandLineA(), path[MAX_PATH];
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE p, q, rd, wr;
    DWORD code, wait, n, i, base;
    int len = lstrlenA( cmd );

    GetModuleFileNameA( NULL, self, MAX_PATH );
    if (len > 3 && cmd[len - 2] == '-') ExitProcess( child( cmd[len - 1] ) );

    lstrcpyA( path, self );
    lstrcpyA( path + lstrlenA( path ) - 3, "txt" );
    out = CreateFileA( path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, 0, NULL );
    check( open_shared( 1 ), "named memory", GetLastError() );
    base = GetCurrentProcessId();

    /* each one waits for the other */
    if ((p = start( "-w", NULL )))
    {
        wait = WaitForSingleObject( go, 20000 );
        check( !wait, "the child runs while the parent waits", wait );
        check( WaitForSingleObject( p, 0 ) == WAIT_TIMEOUT, "it is still alive", 0 );
        check( shared[1] && shared[1] != (LONG)base, "it has its own pid", shared[1] );
        private_value = 3;
        InterlockedExchange( &shared[0], 5 );
        code = finish( p, &wait );
        check( !wait && code == 42, "exit code 42", code );
        check( private_value == 3, "variables are apart", private_value );
    }

    CreatePipe( &rd, &wr, &sa, 0 );
    if ((p = start( "-p", rd )))
    {
        WriteFile( wr, "hello", 5, &n, NULL );
        code = finish( p, &wait );
        check( !wait && code == 55, "inherited pipe", code );
    }
    CloseHandle( rd );
    CloseHandle( wr );

    if ((p = start( "-x", NULL )))
    {
        code = finish( p, &wait );
        check( !wait && code == 77, "ExitProcess with other threads", code );
    }

    if ((p = start( "-t", NULL )))
    {
        for (i = 0; i < 2000 && !shared[2]; i++) Sleep( 10 );
        TerminateProcess( p, 33 );
        code = finish( p, &wait );
        check( !wait && code == 33, "TerminateProcess from the parent", code );
    }

    /* the same copy again and again, and two children together */
    for (i = 0; i < 6; i++)
    {
        for (n = 0; n < 100 && !(p = start( "-q", NULL )); n++) Sleep( 100 );
        code = p ? finish( p, &wait ) : 0;
        check( p && !wait && code == 7, "started again", code );
        Sleep( 300 );
    }
    p = start( "-q", NULL );
    q = start( "-q", NULL );
    code = p ? finish( p, &wait ) : 0;
    check( code == 7, "two children: first", code );
    code = q ? finish( q, &wait ) : 0;
    check( code == 7, "two children: second", code );

    check( !fails, "all: failures", fails );
    CloseHandle( out );
    ExitProcess( fails );
}
