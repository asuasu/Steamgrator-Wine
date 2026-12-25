/* wintest.exe: the second x86-64 program for the Wine NRO, after hello.exe. A battery of Win32
 * features a game needs, each one logged before it runs ("RUN x"), so that a crash names the test
 * it died in. Safe tests first, risky ones last (exceptions, null read, DLLs with a unix side).
 * kernel32 only at link time; every other DLL goes through LoadLibrary, so a missing one is a FAIL
 * line, not a failed process start. No CRT: memset/memcpy below, no stack arrays over 4 KiB.
 *   x86_64-w64-mingw32-clang -O2 -nostdlib -e entry -o wintest.exe wintest.c -lkernel32  (horizon/build.sh pe)
 * Output goes to wine.log; the exit code is the number of failures. */
#include <winsock2.h>  /* types only: the functions come from GetProcAddress */
#include <windows.h>
#include <intrin.h>

void *memset( void *d, int c, size_t n )
{
    volatile unsigned char *p = d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

void *memcpy( void *d, const void *s, size_t n )
{
    volatile unsigned char *p = d;
    const unsigned char *q = s;
    while (n--) *p++ = *q++;
    return d;
}

/* ---- output ---------------------------------------------------------------------------------- */

static HANDLE out;
static int passes, fails;
static char line[512];
static int pos;

static void put( const char *s )
{
    while (*s && pos < (int)sizeof(line) - 3) line[pos++] = *s++;
}

static void put_u( unsigned long long v )
{
    char b[24];
    int i = 0;
    do b[i++] = (char)('0' + v % 10); while (v /= 10);
    while (i && pos < (int)sizeof(line) - 3) line[pos++] = b[--i];
}

static void put_i( long long v )
{
    if (v < 0) { put( "-" ); put_u( (unsigned long long)-v ); }
    else put_u( (unsigned long long)v );
}

static void put_x( unsigned long long v )
{
    static const char hex[] = "0123456789abcdef";
    char b[16];
    int i = 0;
    do b[i++] = hex[v & 15]; while (v >>= 4);
    put( "0x" );
    while (i && pos < (int)sizeof(line) - 3) line[pos++] = b[--i];
}

static void flush(void)
{
    DWORD n;
    line[pos++] = '\r';
    line[pos++] = '\n';
    WriteFile( out, line, pos, &n, NULL );
    pos = 0;
}

static void run( const char *name )
{
    put( "RUN " );
    put( name );
    flush();
}

/* starts a result line; the caller adds detail with put*() and calls flush() */
static void result( BOOL ok, const char *name )
{
    if (ok) passes++; else fails++;
    put( ok ? "PASS " : "FAIL " );
    put( name );
    put( ": " );
}

static LONGLONG qpf;

static LONGLONG now_us(void)
{
    LARGE_INTEGER c;
    QueryPerformanceCounter( &c );
    return c.QuadPart * 1000000 / qpf;
}

/* ---- tests ----------------------------------------------------------------------------------- */

static void test_sysinfo(void)
{
    SYSTEM_INFO si;
    MEMORYSTATUSEX ms;

    run( "sysinfo" );
    GetNativeSystemInfo( &si );
    result( si.dwPageSize == 4096 && si.dwNumberOfProcessors >= 1, "GetNativeSystemInfo" );
    put( "arch " ); put_u( si.wProcessorArchitecture );
    put( ", cpus " ); put_u( si.dwNumberOfProcessors );
    put( ", page " ); put_u( si.dwPageSize );
    put( ", granularity " ); put_x( si.dwAllocationGranularity );
    put( ", app " ); put_x( (ULONG_PTR)si.lpMinimumApplicationAddress );
    put( ".." ); put_x( (ULONG_PTR)si.lpMaximumApplicationAddress );
    flush();

    ms.dwLength = sizeof(ms);
    result( GlobalMemoryStatusEx( &ms ), "GlobalMemoryStatusEx" );
    put( "phys " ); put_u( ms.ullTotalPhys >> 20 ); put( " MB, avail " ); put_u( ms.ullAvailPhys >> 20 );
    put( " MB, virtual " ); put_u( ms.ullTotalVirtual >> 20 ); put( " MB" );
    flush();
}

static void test_time(void)
{
    LARGE_INTEGER f;
    LONGLONG t0, t1;
    ULONGLONG k0, k1;
    SYSTEMTIME st;

    run( "time" );
    QueryPerformanceFrequency( &f );
    qpf = f.QuadPart ? f.QuadPart : 1;
    result( f.QuadPart > 0, "QueryPerformanceFrequency" );
    put_u( f.QuadPart ); put( " Hz" ); flush();

    t0 = now_us();
    k0 = GetTickCount64();
    Sleep( 50 );
    t1 = now_us();
    k1 = GetTickCount64();
    result( t1 - t0 >= 45000 && t1 - t0 < 200000, "Sleep(50)" );
    put( "qpc " ); put_i( t1 - t0 ); put( " us, ticks " ); put_u( k1 - k0 ); put( " ms" ); flush();

    GetSystemTime( &st );
    result( st.wYear >= 2025, "GetSystemTime" );
    put_u( st.wYear ); put( "-" ); put_u( st.wMonth ); put( "-" ); put_u( st.wDay ); put( " " );
    put_u( st.wHour ); put( ":" ); put_u( st.wMinute ); put( " UTC" ); flush();
}

static void test_cpu(void)
{
    int r[4];
    char vendor[13];
    volatile unsigned long long acc = 1;
    unsigned long long i;
    volatile double d = 2.0;
    LONGLONG t0, t1;

    run( "cpu" );
    __cpuid( r, 0 );
    memcpy( vendor, &r[1], 4 );
    memcpy( vendor + 4, &r[3], 4 );
    memcpy( vendor + 8, &r[2], 4 );
    vendor[12] = 0;
    result( r[0] >= 1, "cpuid" );
    put( vendor ); put( ", max leaf " ); put_u( r[0] );
    __cpuid( r, 1 );
    put( ", leaf1 ecx " ); put_x( (unsigned)r[2] ); put( " edx " ); put_x( (unsigned)r[3] );
    flush();

    t0 = now_us();
    for (i = 0; i < 100000000ull; i++) acc = acc * 6364136223846793005ull + i;
    t1 = now_us();
    result( TRUE, "100M integer mul-add" );
    put_i( t1 - t0 ); put( " us (" ); put_u( t1 > t0 ? 100000000ull / (unsigned long long)(t1 - t0) : 0 );
    put( " M/s), acc " ); put_x( acc ); flush();

    t0 = now_us();
    for (i = 0; i < 10000000ull; i++) d = d * 1.0000001 + 0.5 / d;
    t1 = now_us();
    result( d > 2.0, "10M double ops" );
    put_i( t1 - t0 ); put( " us" ); flush();
}

/* Memory access patterns, to measure what FEX's guest null checks cost (run once with
 * FEX_GUESTNULLCHECKS=1 and once with =0 in env.txt, and compare). Each loop does a fixed amount
 * of work and prints its time; the results feed a volatile sink so nothing is optimized away. */
struct node { struct node *next; unsigned pad[14]; };
struct item { int x, y, z, w; };
static volatile unsigned long long bench_sink;

static __attribute__((noinline)) unsigned long long fib( unsigned n )
{
    volatile unsigned local = n;  /* a stack load and store per call */
    return local < 2 ? local : fib( local - 1 ) + fib( local - 2 );
}

static void bench_line( const char *name, LONGLONG us, unsigned long long ops )
{
    result( TRUE, name );
    put_i( us ); put( " us, " ); put_u( us > 0 ? ops * 1000 / (unsigned long long)us : 0 ); put( " ops/ms" ); flush();
}

static void test_membench(void)
{
    const SIZE_T words = 4 << 20;  /* 16 MiB of DWORDs */
    const unsigned nodes = 4096;   /* 256 KiB of nodes: L2-resident chase */
    const unsigned items = 65536;  /* 1 MiB of structs */
    unsigned *arr;
    struct node *chain;
    struct item *it;
    unsigned char *bytes;
    unsigned long long sum, i, pass;
    unsigned j;
    LONGLONG t0;

    run( "memory benchmark (FEX guest null check cost)" );
    arr = VirtualAlloc( NULL, words * 4 + nodes * sizeof(*chain) + items * sizeof(*it) + (1 << 20),
                        MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE );
    if (!arr) { result( FALSE, "VirtualAlloc" ); flush(); return; }
    chain = (struct node *)(arr + words);
    it = (struct item *)(chain + nodes);
    bytes = (unsigned char *)(it + items);
    for (i = 0; i < words; i++) arr[i] = (unsigned)i * 2654435761u;
    /* odd multiplier mod 2^12: one cycle through all nodes, in a scattered order */
    for (j = 0; j < nodes; j++) chain[j].next = &chain[(j * 2654435761u + 1) % nodes];
    for (j = 0; j < items; j++) { it[j].x = j; it[j].y = j * 3; it[j].z = 0; it[j].w = 7; }
    for (j = 0; j < (1 << 20); j++) bytes[j] = (unsigned char)(j * 31 + 1) | 1;
    bytes[(1 << 20) - 1] = 0;

    /* 1: sequential DWORD loads, scalar (one load per element) */
    t0 = now_us();
    sum = 0;
    for (pass = 0; pass < 8; pass++)
    {
#pragma clang loop vectorize(disable) interleave(disable)
        for (i = 0; i < words; i++) sum += arr[i];
    }
    bench_sink = sum;
    bench_line( "seq load 8 x 4M DWORD (scalar)", now_us() - t0, 8 * words );

    /* 2: load + store in place (read-modify-write) */
    t0 = now_us();
    for (pass = 0; pass < 4; pass++)
    {
#pragma clang loop vectorize(disable) interleave(disable)
        for (i = 0; i < words; i++) arr[i] = arr[i] * 3 + 1;
    }
    bench_sink = arr[words / 2];
    bench_line( "load+store 4 x 4M DWORD (scalar)", now_us() - t0, 4 * words );

    /* 3: dependent pointer chase in L2 (latency bound) */
    {
        struct node *p = chain;
        t0 = now_us();
        for (i = 0; i < 20000000ull; i++) p = p->next;
        bench_sink = (ULONG_PTR)p;
        bench_line( "pointer chase 20M (L2)", now_us() - t0, 20000000ull );
    }

    /* 4: struct fields, base + displacement */
    t0 = now_us();
    for (pass = 0; pass < 100; pass++)
    {
#pragma clang loop vectorize(disable) interleave(disable)
        for (j = 0; j < items; j++) it[j].z += it[j].x * it[j].w - it[j].y;
    }
    bench_sink = it[items / 3].z;
    bench_line( "struct fields 100 x 64k (3 loads + 1 store)", now_us() - t0, 100ull * items * 4 );

    /* 5: byte strlen-style scan */
    t0 = now_us();
    sum = 0;
    for (pass = 0; pass < 20; pass++)
    {
        const volatile unsigned char *s = bytes;
        while (*s) s++;
        sum += s - bytes;
    }
    bench_sink = sum;
    bench_line( "byte scan 20 x 1 MiB", now_us() - t0, 20ull << 20 );

    /* 6: calls with stack traffic */
    t0 = now_us();
    bench_sink = fib( 27 );
    bench_line( "fib(27) with a volatile local (stack)", now_us() - t0, 317811ull * 2 );

    VirtualFree( arr, 0, MEM_RELEASE );
}

static void test_virtual(void)
{
    const SIZE_T size = 64 << 20;
    MEMORY_BASIC_INFORMATION mbi;
    unsigned char *p;
    DWORD old;
    SIZE_T i;
    BOOL ok;

    run( "virtual memory" );
    p = VirtualAlloc( NULL, size, MEM_RESERVE, PAGE_NOACCESS );
    result( p != NULL, "VirtualAlloc reserve 64 MB" );
    put_x( (ULONG_PTR)p ); flush();
    if (!p) return;

    ok = VirtualAlloc( p, 1 << 20, MEM_COMMIT, PAGE_READWRITE ) == p;
    for (i = 0; ok && i < (1 << 20); i += 4096) p[i] = (unsigned char)i;
    for (i = 0; ok && i < (1 << 20); i += 4096) ok = p[i] == (unsigned char)i;
    result( ok, "commit 1 MB + write/read" ); flush();

    ok = VirtualProtect( p, 1 << 20, PAGE_READONLY, &old ) && old == PAGE_READWRITE;
    ok = ok && VirtualQuery( p, &mbi, sizeof(mbi) ) && mbi.Protect == PAGE_READONLY && mbi.State == MEM_COMMIT;
    result( ok, "VirtualProtect RW->R + VirtualQuery" );
    put( "protect " ); put_x( mbi.Protect ); put( " state " ); put_x( mbi.State ); flush();

    ok = VirtualQuery( p + (2 << 20), &mbi, sizeof(mbi) ) && mbi.State == MEM_RESERVE;
    result( ok, "VirtualQuery reserved part" );
    put( "state " ); put_x( mbi.State ); flush();

    ok = VirtualFree( p, 0, MEM_RELEASE );
    result( ok, "VirtualFree release" ); flush();

    p = VirtualAlloc( NULL, 256 << 20, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE );
    result( p != NULL, "VirtualAlloc commit 256 MB" );
    put_x( (ULONG_PTR)p ); flush();
    if (p)
    {
        p[0] = 1;
        p[(256 << 20) - 1] = 2;
        VirtualFree( p, 0, MEM_RELEASE );
    }
}

static void test_heap(void)
{
    HANDLE h = GetProcessHeap();
    void *ptrs[256];
    int i;
    BOOL ok = TRUE;
    LONGLONG t0, t1;

    run( "heap" );
    t0 = now_us();
    for (i = 0; i < 256; i++)
    {
        ptrs[i] = HeapAlloc( h, HEAP_ZERO_MEMORY, 16 + i * 64 );
        if (!ptrs[i]) ok = FALSE;
        else ((unsigned char *)ptrs[i])[i * 64] = (unsigned char)i;
    }
    for (i = 0; i < 256; i++)
        if (ptrs[i] && ((unsigned char *)ptrs[i])[i * 64] != (unsigned char)i) ok = FALSE;
    for (i = 0; i < 256; i++) if (ptrs[i]) HeapFree( h, 0, ptrs[i] );
    t1 = now_us();
    result( ok, "256 HeapAlloc/HeapFree" );
    put_i( t1 - t0 ); put( " us" ); flush();
}

static DWORD tls_index;
static volatile LONG counter;

static DWORD WINAPI count_thread( void *arg )
{
    int i;
    TlsSetValue( tls_index, arg );
    for (i = 0; i < 100000; i++) InterlockedIncrement( &counter );
    return TlsGetValue( tls_index ) == arg ? 7 : 1;
}

static void test_threads(void)
{
    HANDLE th[4];
    DWORD code, w, err = 0;
    int i, started = 0;
    BOOL ok = TRUE;
    LONGLONG t0, t1;

    run( "threads" );
    tls_index = TlsAlloc();
    result( tls_index != TLS_OUT_OF_INDEXES, "TlsAlloc" ); put_u( tls_index ); flush();

    t0 = now_us();
    for (i = 0; i < 4; i++)
    {
        th[i] = CreateThread( NULL, 0, count_thread, (void *)(ULONG_PTR)(i + 1), 0, NULL );
        if (th[i]) started++;
        else err = GetLastError();
    }
    result( started == 4, "CreateThread x4" ); put_u( started ); put( " started, err " ); put_u( err ); flush();
    if (started != 4) return;

    w = WaitForMultipleObjects( 4, th, TRUE, 10000 );
    t1 = now_us();
    for (i = 0; i < 4; i++)
    {
        if (!GetExitCodeThread( th[i], &code ) || code != 7) ok = FALSE;
        CloseHandle( th[i] );
    }
    result( w == WAIT_OBJECT_0 && counter == 400000 && ok, "4 threads x 100k InterlockedIncrement + TLS" );
    put( "wait " ); put_x( w ); put( ", counter " ); put_i( counter ); put( ", " ); put_i( t1 - t0 ); put( " us" );
    flush();
}

static CRITICAL_SECTION cs;
static CONDITION_VARIABLE cv;
static volatile int turn, rounds_done;
static HANDLE ev_ping, ev_pong;

static DWORD WINAPI pong_thread( void *arg )
{
    int i;
    (void)arg;
    for (i = 0; i < 1000; i++)
    {
        if (WaitForSingleObject( ev_ping, 5000 ) != WAIT_OBJECT_0) return 1;
        SetEvent( ev_pong );
    }
    for (i = 0; i < 1000; i++)
    {
        EnterCriticalSection( &cs );
        while (turn != 1) SleepConditionVariableCS( &cv, &cs, INFINITE );
        turn = 0;
        rounds_done++;
        WakeConditionVariable( &cv );
        LeaveCriticalSection( &cs );
    }
    return 0;
}

static void test_sync(void)
{
    HANDLE th, sem, mtx;
    LONG prev;
    int i;
    BOOL ok = TRUE;
    LONGLONG t0, t1;

    run( "sync" );
    ev_ping = CreateEventA( NULL, FALSE, FALSE, NULL );
    ev_pong = CreateEventA( NULL, FALSE, FALSE, NULL );
    InitializeCriticalSection( &cs );
    InitializeConditionVariable( &cv );
    th = CreateThread( NULL, 0, pong_thread, NULL, 0, NULL );
    if (!th || !ev_ping || !ev_pong)
    {
        result( FALSE, "sync setup" ); flush();
        return;
    }

    t0 = now_us();
    for (i = 0; ok && i < 1000; i++)
    {
        SetEvent( ev_ping );
        ok = WaitForSingleObject( ev_pong, 5000 ) == WAIT_OBJECT_0;
    }
    t1 = now_us();
    result( ok, "1000 event ping-pong between threads" );
    put_i( t1 - t0 ); put( " us (" ); put_i( (t1 - t0) / 1000 ); put( " us per round trip)" ); flush();

    t0 = now_us();
    for (i = 0; ok && i < 1000; i++)
    {
        EnterCriticalSection( &cs );
        turn = 1;
        WakeConditionVariable( &cv );
        while (turn != 0) SleepConditionVariableCS( &cv, &cs, INFINITE );
        LeaveCriticalSection( &cs );
    }
    t1 = now_us();
    result( rounds_done == 1000, "1000 critical section + condition variable rounds" );
    put_i( t1 - t0 ); put( " us" ); flush();
    WaitForSingleObject( th, 5000 );
    CloseHandle( th );

    sem = CreateSemaphoreA( NULL, 2, 2, NULL );
    ok = sem && WaitForSingleObject( sem, 0 ) == WAIT_OBJECT_0 && WaitForSingleObject( sem, 0 ) == WAIT_OBJECT_0 &&
         WaitForSingleObject( sem, 0 ) == WAIT_TIMEOUT && ReleaseSemaphore( sem, 2, &prev ) && prev == 0;
    result( ok, "semaphore" ); flush();

    mtx = CreateMutexA( NULL, TRUE, NULL );
    ok = mtx && WaitForSingleObject( mtx, 0 ) == WAIT_OBJECT_0 && ReleaseMutex( mtx ) && ReleaseMutex( mtx ) &&
         !ReleaseMutex( mtx );
    result( ok, "mutex recursion" ); flush();

    t0 = now_us();
    ok = WaitForSingleObject( ev_ping, 100 ) == WAIT_TIMEOUT;
    t1 = now_us();
    result( ok && t1 - t0 >= 90000, "wait timeout 100 ms" ); put_i( t1 - t0 ); put( " us" ); flush();

    if (sem) CloseHandle( sem );
    if (mtx) CloseHandle( mtx );
    CloseHandle( ev_ping );
    CloseHandle( ev_pong );
}

static void test_process_info(void)
{
    char buf[MAX_PATH];
    DWORD n;

    run( "process info" );
    n = GetModuleFileNameA( NULL, buf, sizeof(buf) );
    result( n > 0, "GetModuleFileNameA" ); put( buf ); flush();

    n = GetCurrentDirectoryA( sizeof(buf), buf );
    result( n > 0, "GetCurrentDirectoryA" ); put( buf ); flush();

    n = GetEnvironmentVariableA( "WINEPREFIX", buf, sizeof(buf) );
    result( TRUE, "GetEnvironmentVariableA(WINEPREFIX)" );
    put( n ? buf : "(unset)" ); flush();

    n = GetWindowsDirectoryA( buf, sizeof(buf) );
    result( n > 0, "GetWindowsDirectoryA" ); put( buf ); flush();

    n = GetTempPathA( sizeof(buf), buf );
    result( n > 0, "GetTempPathA" ); put( buf ); flush();

    result( GetCurrentProcessId() != 0, "GetCurrentProcessId" );
    put_u( GetCurrentProcessId() ); put( ", tid " ); put_u( GetCurrentThreadId() ); flush();
}

static void test_files(void)
{
    static const char dir[] = "C:\\wintest", path[] = "C:\\wintest\\file.bin";
    static unsigned char buf[4096], back[4096];
    WIN32_FIND_DATAA fd;
    HANDLE h, f;
    DWORD n, i;
    LARGE_INTEGER size;
    BOOL ok;
    int found = 0;
    LONGLONG t0, t1;

    run( "files" );
    ok = CreateDirectoryA( dir, NULL ) || GetLastError() == ERROR_ALREADY_EXISTS;
    result( ok, "CreateDirectoryA C:\\wintest" ); put( "err " ); put_u( ok ? 0 : GetLastError() ); flush();

    for (i = 0; i < sizeof(buf); i++) buf[i] = (unsigned char)(i * 7);
    h = CreateFileA( path, GENERIC_READ | GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL );
    result( h != INVALID_HANDLE_VALUE, "CreateFileA create" ); put( "err " ); put_u( GetLastError() ); flush();
    if (h == INVALID_HANDLE_VALUE) return;

    t0 = now_us();
    ok = TRUE;
    for (i = 0; ok && i < 256; i++) ok = WriteFile( h, buf, sizeof(buf), &n, NULL ) && n == sizeof(buf);
    t1 = now_us();
    result( ok, "WriteFile 1 MB" ); put_i( t1 - t0 ); put( " us" ); flush();

    ok = GetFileSizeEx( h, &size ) && size.QuadPart == 1 << 20;
    result( ok, "GetFileSizeEx" ); put_i( size.QuadPart ); flush();

    ok = SetFilePointer( h, 4096 * 100, NULL, FILE_BEGIN ) == 4096 * 100 &&
         ReadFile( h, back, sizeof(back), &n, NULL ) && n == sizeof(back);
    for (i = 0; ok && i < sizeof(back); i++) ok = back[i] == buf[i];
    result( ok, "SetFilePointer + ReadFile" ); flush();
    CloseHandle( h );

    f = FindFirstFileA( "C:\\wintest\\*", &fd );
    if (f != INVALID_HANDLE_VALUE)
    {
        do if (!lstrcmpiA( fd.cFileName, "file.bin" )) found = 1; while (FindNextFileA( f, &fd ));
        FindClose( f );
    }
    result( found, "FindFirstFileA sees file.bin" ); flush();

    ok = MoveFileExA( path, "C:\\wintest\\moved.bin", MOVEFILE_REPLACE_EXISTING );
    result( ok, "MoveFileExA" ); put( "err " ); put_u( ok ? 0 : GetLastError() ); flush();

    ok = DeleteFileA( ok ? "C:\\wintest\\moved.bin" : path );
    result( ok, "DeleteFileA" ); put( "err " ); put_u( ok ? 0 : GetLastError() ); flush();

    ok = RemoveDirectoryA( dir );
    result( ok, "RemoveDirectoryA" ); put( "err " ); put_u( ok ? 0 : GetLastError() ); flush();

    h = CreateFileA( "C:\\does\\not\\exist.txt", GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL );
    n = GetLastError();
    result( h == INVALID_HANDLE_VALUE && (n == ERROR_PATH_NOT_FOUND || n == ERROR_FILE_NOT_FOUND),
            "open missing file fails cleanly" );
    put( "err " ); put_u( n ); flush();
}

static volatile LONG veh_hits;
static volatile DWORD veh_code;

static LONG CALLBACK veh( EXCEPTION_POINTERS *ep )
{
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    veh_code = code;
    if (code == 0xe0001234)
    {
        InterlockedIncrement( &veh_hits );
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_ACCESS_VIOLATION)
    {
        InterlockedIncrement( &veh_hits );
#ifdef __i386__
        ep->ContextRecord->Eip += 5;  /* the mov in test_null_read: a1 10 00 00 00 on i386 */
#else
        ep->ContextRecord->Rip += 7;  /* the 7-byte mov in test_null_read */
#endif
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static void test_exceptions(void)
{
    void *h;

    run( "exceptions (RaiseException + vectored handler)" );
    h = AddVectoredExceptionHandler( 1, veh );
    result( h != NULL, "AddVectoredExceptionHandler" ); flush();
    if (!h) return;
    RaiseException( 0xe0001234, 0, 0, NULL );
    result( veh_hits == 1, "RaiseException continued by VEH" );
    put( "hits " ); put_i( veh_hits ); put( ", code " ); put_x( veh_code ); flush();
}

static void test_libraries(void)
{
    static const char *const names[] = { "msvcrt.dll", "ucrtbase.dll", "advapi32.dll", "sechost.dll", "ws2_32.dll" };
    HMODULE m;
    unsigned i;

    for (i = 0; i < sizeof(names) / sizeof(names[0]); i++)
    {
        put( "RUN LoadLibrary " ); put( names[i] ); flush();
        m = LoadLibraryA( names[i] );
        result( m != NULL, "LoadLibraryA" );
        put( names[i] ); put( " -> " ); put_x( (ULONG_PTR)m ); put( ", err " ); put_u( m ? 0 : GetLastError() );
        flush();
    }

    run( "msvcrt sprintf + strtod" );
    m = GetModuleHandleA( "msvcrt.dll" );
    if (m)
    {
        int (__cdecl *p_sprintf)( char *, const char *, ... ) = (void *)GetProcAddress( m, "sprintf" );
        double (__cdecl *p_strtod)( const char *, char ** ) = (void *)GetProcAddress( m, "strtod" );
        char b[64];
        if (p_sprintf && p_strtod)
        {
            double v = p_strtod( "3.25", NULL );
            p_sprintf( b, "%d-%s-%.2f", 42, "ok", v * 2 );
            result( !lstrcmpA( b, "42-ok-6.50" ), "msvcrt sprintf/strtod" ); put( b ); flush();
        }
        else { result( FALSE, "msvcrt GetProcAddress" ); flush(); }
    }

    run( "registry (advapi32)" );
    m = GetModuleHandleA( "advapi32.dll" );
    if (m)
    {
        LONG (WINAPI *p_create)( HKEY, LPCSTR, DWORD, LPSTR, DWORD, REGSAM, void *, HKEY *, DWORD * ) =
            (void *)GetProcAddress( m, "RegCreateKeyExA" );
        LONG (WINAPI *p_set)( HKEY, LPCSTR, DWORD, DWORD, const BYTE *, DWORD ) = (void *)GetProcAddress( m, "RegSetValueExA" );
        LONG (WINAPI *p_query)( HKEY, LPCSTR, DWORD *, DWORD *, BYTE *, DWORD * ) = (void *)GetProcAddress( m, "RegQueryValueExA" );
        LONG (WINAPI *p_close)( HKEY ) = (void *)GetProcAddress( m, "RegCloseKey" );
        LONG (WINAPI *p_delete)( HKEY, LPCSTR ) = (void *)GetProcAddress( m, "RegDeleteKeyA" );
        HKEY key;
        DWORD v = 0x1234, back = 0, type = 0, len = sizeof(back), disp;
        LONG r1 = -1, r2 = -1, r3 = -1;
        if (p_create && p_set && p_query && p_close && p_delete)
        {
            r1 = p_create( HKEY_CURRENT_USER, "Software\\wintest", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &key, &disp );
            if (!r1)
            {
                r2 = p_set( key, "value", 0, REG_DWORD, (BYTE *)&v, sizeof(v) );
                r3 = p_query( key, "value", NULL, &type, (BYTE *)&back, &len );
                p_close( key );
                p_delete( HKEY_CURRENT_USER, "Software\\wintest" );
            }
        }
        result( !r1 && !r2 && !r3 && back == v && type == REG_DWORD, "RegCreateKeyEx/SetValue/QueryValue" );
        put( "create " ); put_i( r1 ); put( ", set " ); put_i( r2 ); put( ", query " ); put_i( r3 ); flush();
    }
}

/* a window and its message loop (user32 -> win32u syscalls, and back into the program through the
 * window procedure): what LeyLine's launcher died in under WoW64 (boot 50, NtUserPeekMessage) */
static LONG wndproc_calls;

static LRESULT CALLBACK test_wndproc( HWND hwnd, UINT msg, WPARAM wp, LPARAM lp )
{
    static LRESULT (WINAPI *p_def)( HWND, UINT, WPARAM, LPARAM );
    InterlockedIncrement( &wndproc_calls );
    if (!p_def) p_def = (void *)GetProcAddress( GetModuleHandleA( "user32.dll" ), "DefWindowProcA" );
    if (msg == WM_GETMINMAXINFO)
    {
        /* what the 64-bit side sent, as the 32-bit window procedure sees it (boot 58/59: LeyLine's
         * windows came back with ptMinTrackSize 5439628x5439531) */
        const MINMAXINFO *mm = (const MINMAXINFO *)lp;
        LRESULT r;
        put( "INFO WM_GETMINMAXINFO in: max " ); put_i( mm->ptMaxSize.x ); put( "x" ); put_i( mm->ptMaxSize.y );
        put( " pos " ); put_i( mm->ptMaxPosition.x ); put( "," ); put_i( mm->ptMaxPosition.y );
        put( " mintrack " ); put_i( mm->ptMinTrackSize.x ); put( "x" ); put_i( mm->ptMinTrackSize.y );
        put( " maxtrack " ); put_i( mm->ptMaxTrackSize.x ); put( "x" ); put_i( mm->ptMaxTrackSize.y ); flush();
        r = p_def( hwnd, msg, wp, lp );
        put( "INFO WM_GETMINMAXINFO out: mintrack " ); put_i( mm->ptMinTrackSize.x ); put( "x" ); put_i( mm->ptMinTrackSize.y );
        put( " maxtrack " ); put_i( mm->ptMaxTrackSize.x ); put( "x" ); put_i( mm->ptMaxTrackSize.y ); flush();
        return r;
    }
    return p_def( hwnd, msg, wp, lp );
}

static void put_rect( const char *name, const RECT *r )
{
    put( name ); put( " (" ); put_i( r->left ); put( "," ); put_i( r->top ); put( ")-(" );
    put_i( r->right ); put( "," ); put_i( r->bottom ); put( ") " );
}

static void test_window(void)
{
    HMODULE u;
    ATOM (WINAPI *p_register)( const WNDCLASSA * );
    HWND (WINAPI *p_create)( DWORD, LPCSTR, LPCSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, void * );
    BOOL (WINAPI *p_peek)( MSG *, HWND, UINT, UINT, UINT );
    BOOL (WINAPI *p_translate)( const MSG * );
    LRESULT (WINAPI *p_dispatch)( const MSG * );
    BOOL (WINAPI *p_post)( HWND, UINT, WPARAM, LPARAM );
    LRESULT (WINAPI *p_send)( HWND, UINT, WPARAM, LPARAM );
    BOOL (WINAPI *p_destroy)( HWND );
    WNDCLASSA wc;
    HWND hwnd;
    MSG msg;
    ATOM atom;
    LONG before;
    int i, peeked = 0;

    run( "LoadLibrary user32.dll" );
    u = LoadLibraryA( "user32.dll" );
    result( u != NULL, "LoadLibraryA user32" ); put_x( (ULONG_PTR)u ); flush();
    if (!u) return;
    p_register = (void *)GetProcAddress( u, "RegisterClassA" );
    p_create = (void *)GetProcAddress( u, "CreateWindowExA" );
    p_peek = (void *)GetProcAddress( u, "PeekMessageA" );
    p_translate = (void *)GetProcAddress( u, "TranslateMessage" );
    p_dispatch = (void *)GetProcAddress( u, "DispatchMessageA" );
    p_post = (void *)GetProcAddress( u, "PostMessageA" );
    p_send = (void *)GetProcAddress( u, "SendMessageA" );
    p_destroy = (void *)GetProcAddress( u, "DestroyWindow" );

    run( "PeekMessage, no window yet" );
    peeked = p_peek( &msg, NULL, 0, 0, PM_REMOVE );
    result( TRUE, "PeekMessageA (empty queue)" ); put( "returned " ); put_i( peeked ); flush();

    run( "screen metrics (GetSystemMetrics, SPI_GETWORKAREA, desktop rects)" );
    {
        int (WINAPI *p_metrics)( int ) = (void *)GetProcAddress( u, "GetSystemMetrics" );
        BOOL (WINAPI *p_spi)( UINT, UINT, void *, UINT ) = (void *)GetProcAddress( u, "SystemParametersInfoA" );
        HWND (WINAPI *p_desktop)( void ) = (void *)GetProcAddress( u, "GetDesktopWindow" );
        BOOL (WINAPI *p_wrect)( HWND, RECT * ) = (void *)GetProcAddress( u, "GetWindowRect" );
        BOOL (WINAPI *p_crect)( HWND, RECT * ) = (void *)GetProcAddress( u, "GetClientRect" );
        RECT work, dw, dc;
        int cx = p_metrics( SM_CXSCREEN ), cy = p_metrics( SM_CYSCREEN );
        memset( &work, 0x55, sizeof(work) ); memset( &dw, 0x55, sizeof(dw) ); memset( &dc, 0x55, sizeof(dc) );
        p_spi( SPI_GETWORKAREA, 0, &work, 0 );
        p_wrect( p_desktop(), &dw );
        p_crect( p_desktop(), &dc );
        result( cx == 1280 && cy == 720 && dc.right == 1280 && dc.bottom == 720 && work.right == 1280 && work.bottom == 720,
                "screen metrics" );
        put( "screen " ); put_i( cx ); put( "x" ); put_i( cy ); put( " virtual " ); put_i( p_metrics( SM_CXVIRTUALSCREEN ) );
        put( "x" ); put_i( p_metrics( SM_CYVIRTUALSCREEN ) ); put( " min " ); put_i( p_metrics( SM_CXMIN ) ); put( "x" );
        put_i( p_metrics( SM_CYMIN ) ); put( " mintrack " ); put_i( p_metrics( SM_CXMINTRACK ) ); put( "x" );
        put_i( p_metrics( SM_CYMINTRACK ) ); put( " " );
        put_rect( "work", &work ); put_rect( "desktop", &dw ); put_rect( "client", &dc ); flush();
    }

    run( "RegisterClassA" );
    memset( &wc, 0, sizeof(wc) );
    wc.lpfnWndProc = test_wndproc;
    wc.hInstance = GetModuleHandleA( NULL );
    wc.lpszClassName = "wintest_class";
    atom = p_register( &wc );
    result( atom != 0, "RegisterClassA" ); put( "atom " ); put_u( atom ); put( ", err " ); put_u( atom ? 0 : GetLastError() ); flush();

    run( "CreateWindowExA (calls the window procedure: WM_NCCREATE, WM_CREATE, ...)" );
    before = wndproc_calls;
    hwnd = p_create( 0, "wintest_class", "wintest", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, NULL, NULL, wc.hInstance, NULL );
    result( hwnd != NULL, "CreateWindowExA" ); put( "hwnd " ); put_x( (ULONG_PTR)hwnd ); put( ", wndproc calls " );
    put_i( wndproc_calls - before ); put( ", err " ); put_u( hwnd ? 0 : GetLastError() ); flush();
    if (!hwnd) return;
    {
        BOOL (WINAPI *p_wrect)( HWND, RECT * ) = (void *)GetProcAddress( u, "GetWindowRect" );
        RECT wr;
        memset( &wr, 0x55, sizeof(wr) );
        p_wrect( hwnd, &wr );
        result( wr.left == 0 && wr.top == 0 && wr.right == 320 && wr.bottom == 240, "window rect as created" );
        put_rect( "window", &wr ); flush();
    }

    run( "SendMessageA (direct call into the window procedure)" );
    before = wndproc_calls;
    p_send( hwnd, WM_USER + 1, 1, 2 );
    result( wndproc_calls > before, "SendMessageA" ); put( "wndproc calls " ); put_i( wndproc_calls - before ); flush();

    run( "PostMessageA + PeekMessage/Dispatch loop" );
    p_post( hwnd, WM_USER + 2, 3, 4 );
    before = wndproc_calls;
    for (i = 0, peeked = 0; i < 50; i++)
        while (p_peek( &msg, NULL, 0, 0, PM_REMOVE ))
        {
            peeked++;
            p_translate( &msg );
            p_dispatch( &msg );
        }
    result( peeked > 0, "PeekMessage loop" ); put( "messages " ); put_i( peeked ); put( ", wndproc calls " );
    put_i( wndproc_calls - before ); flush();

    run( "DestroyWindow" );
    result( p_destroy( hwnd ), "DestroyWindow" ); flush();
}

/* loopback TCP through ws2_32 (its unix side runs on libnx's BSD sockets) */
static void test_sockets(void)
{
    HMODULE m;
    int (WINAPI *p_startup)( WORD, WSADATA * );
    SOCKET (WINAPI *p_socket)( int, int, int );
    int (WINAPI *p_bind)( SOCKET, const struct sockaddr *, int );
    int (WINAPI *p_listen)( SOCKET, int );
    int (WINAPI *p_getsockname)( SOCKET, struct sockaddr *, int * );
    int (WINAPI *p_connect)( SOCKET, const struct sockaddr *, int );
    SOCKET (WINAPI *p_accept)( SOCKET, struct sockaddr *, int * );
    int (WINAPI *p_send)( SOCKET, const char *, int, int );
    int (WINAPI *p_recv)( SOCKET, char *, int, int );
    int (WINAPI *p_closesocket)( SOCKET );
    int (WINAPI *p_lasterror)( void );
    WSADATA wsa;
    struct sockaddr_in sa;
    int len = sizeof(sa), r, n = 0;
    SOCKET ls = INVALID_SOCKET, cs = INVALID_SOCKET, as = INVALID_SOCKET;
    char buf[16];
    LONGLONG t0, t1;

    run( "sockets (ws2_32 loopback TCP)" );
    if (!(m = GetModuleHandleA( "ws2_32.dll" )))
    {
        result( FALSE, "ws2_32 not loaded" ); flush();
        return;
    }
    p_startup = (void *)GetProcAddress( m, "WSAStartup" );
    p_socket = (void *)GetProcAddress( m, "socket" );
    p_bind = (void *)GetProcAddress( m, "bind" );
    p_listen = (void *)GetProcAddress( m, "listen" );
    p_getsockname = (void *)GetProcAddress( m, "getsockname" );
    p_connect = (void *)GetProcAddress( m, "connect" );
    p_accept = (void *)GetProcAddress( m, "accept" );
    p_send = (void *)GetProcAddress( m, "send" );
    p_recv = (void *)GetProcAddress( m, "recv" );
    p_closesocket = (void *)GetProcAddress( m, "closesocket" );
    p_lasterror = (void *)GetProcAddress( m, "WSAGetLastError" );

    r = p_startup( MAKEWORD( 2, 2 ), &wsa );
    result( !r, "WSAStartup" ); put_i( r ); flush();
    if (r) return;

    ls = p_socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
    result( ls != INVALID_SOCKET, "socket" ); put( "err " ); put_i( ls == INVALID_SOCKET ? p_lasterror() : 0 ); flush();
    if (ls == INVALID_SOCKET) return;

    memset( &sa, 0, sizeof(sa) );
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = 0x0100007f;  /* 127.0.0.1 */
    r = p_bind( ls, (struct sockaddr *)&sa, sizeof(sa) );
    if (!r) r = p_listen( ls, 1 );
    if (!r) r = p_getsockname( ls, (struct sockaddr *)&sa, &len );
    result( !r, "bind + listen 127.0.0.1" ); put( "port " ); put_u( ((sa.sin_port & 0xff) << 8) | (sa.sin_port >> 8) );
    put( ", err " ); put_i( r ? p_lasterror() : 0 ); flush();
    if (r) goto done;

    cs = p_socket( AF_INET, SOCK_STREAM, IPPROTO_TCP );
    t0 = now_us();
    r = cs == INVALID_SOCKET ? -1 : p_connect( cs, (struct sockaddr *)&sa, sizeof(sa) );
    if (!r) as = p_accept( ls, NULL, NULL );
    result( !r && as != INVALID_SOCKET, "connect + accept" ); put( "err " ); put_i( r || as == INVALID_SOCKET ? p_lasterror() : 0 ); flush();
    if (r || as == INVALID_SOCKET) goto done;

    r = p_send( cs, "ping", 4, 0 );
    if (r == 4) n = p_recv( as, buf, sizeof(buf), 0 );
    t1 = now_us();
    result( r == 4 && n == 4 && buf[0] == 'p' && buf[3] == 'g', "send + recv" );
    put( "sent " ); put_i( r ); put( ", got " ); put_i( n ); put( ", " ); put_i( t1 - t0 ); put( " us" ); flush();

done:
    if (as != INVALID_SOCKET) p_closesocket( as );
    if (cs != INVALID_SOCKET) p_closesocket( cs );
    p_closesocket( ls );
}

static void test_null_read(void)
{
    LONG before = veh_hits;
    unsigned v = 0;

    /* last: an access below 64 KiB. FEX's guest null check (fex patch 0003) should turn it into
     * an access violation without touching memory; without it the process dies here. */
    /* FEX_GUESTNULLCHECKS=0 (env.txt, to measure the checks' cost): the read would really fault */
    {
        char val[8];
        DWORD n = GetEnvironmentVariableA( "FEX_GUESTNULLCHECKS", val, sizeof(val) );
        if (n == 1 && val[0] == '0')
        {
            put( "SKIP null read: FEX_GUESTNULLCHECKS=0" ); flush();
            return;
        }
    }
    run( "null read -> access violation via VEH (may kill the process)" );
    __asm__ volatile( "movl 0x10, %0" : "=a"(v) :: "memory" );  /* 8b 04 25 10 00 00 00: 7 bytes */
    result( veh_hits == before + 1 && veh_code == EXCEPTION_ACCESS_VIOLATION, "null read caught" );
    put( "code " ); put_x( veh_code ); put( ", value " ); put_u( v ); flush();
}

void __stdcall entry(void)
{
    out = GetStdHandle( STD_OUTPUT_HANDLE );
    qpf = 1;
#ifdef __i386__
    put( "wintest: i386 (WoW64) Win32 battery on Horizon" ); flush();
#else
    put( "wintest: x86-64 Win32 battery on Horizon" ); flush();
#endif

    test_sysinfo();
    test_time();
    test_cpu();
    test_membench();
    test_virtual();
    test_heap();
    test_threads();
    test_sync();
    test_process_info();
    test_files();
    test_exceptions();
    test_libraries();
    test_window();
    test_sockets();
    test_null_read();

    put( "wintest DONE pass=" ); put_u( passes ); put( " fail=" ); put_u( fails ); flush();
    ExitProcess( fails );
}
