/* The console pad's HID reads (dlls/ntdll/unix/hidpad.c, patch 0048) on the PC, with Wine's calls stubbed:
 *   gcc -g -fsanitize=undefined -fshort-wchar -DWINE_UNIX_LIB -D__WINESRC__ -Ibuild/wine-tools/include -Iwine/src/include
 *       -Iwine/src/dlls/ntdll horizon/test/hidpad_test.c -lpthread
 * As Unity 2018 does: an overlapped read that waits, a button, one report, then the next read. */
#include "../../src/dlls/ntdll/unix/hidpad.c"
#include <assert.h>
#include <unistd.h>

static struct { UINT32 packet; UINT16 buttons; BYTE lt, rt; INT16 lx, ly, rx, ry; } pad;
static int events_set, completions;
static ULONG_PTR next_handle = 0x100;

WOW_PEB *wow_peb;
const char *__wine_dbg_strdup( const char *s ) { return s; }
int __wine_dbg_output( const char *s ) { return 0; }
int __wine_dbg_header( enum __wine_debug_class c, struct __wine_debug_channel *ch, const char *f ) { return -1; }
int horizon_pad_xinput( void *state ) { memcpy( state, &pad, 16 ); return 0; }
int ntdll_wcsnicmp( const WCHAR *a, const WCHAR *b, int n )
{
    for (; n > 0; n--, a++, b++) if (*a != *b || !*a) return *a - *b;
    return 0;
}
NTSTATUS WINAPI NtCreateMailslotFile( HANDLE *h, ULONG a, OBJECT_ATTRIBUTES *b, IO_STATUS_BLOCK *c, ULONG d, ULONG e,
                                      ULONG f, LARGE_INTEGER *g ) { *h = (HANDLE)(next_handle += 4); return 0; }
NTSTATUS WINAPI NtClose( HANDLE h ) { hidpad_close( h ); return 0; }
NTSTATUS WINAPI NtSetEvent( HANDLE h, LONG *p ) { events_set++; return 0; }
NTSTATUS WINAPI NtResetEvent( HANDLE h, LONG *p ) { return 0; }
NTSTATUS WINAPI NtDelayExecution( BOOLEAN a, const LARGE_INTEGER *t ) { usleep( -t->QuadPart / 10 ); return 0; }
NTSTATUS WINAPI NtQueryVirtualMemory( HANDLE p, LPCVOID a, MEMORY_INFORMATION_CLASS c, PVOID buf, SIZE_T len, SIZE_T *r )
{
    MEMORY_BASIC_INFORMATION *info = buf;
    info->BaseAddress = (void *)a; info->RegionSize = 0x1000;
    info->State = a == (void *)0x1000 ? MEM_FREE : MEM_COMMIT;  /* 0x1000: an ended thread's stack */
    return 0;
}
BOOL virtual_check_buffer_for_write( void *ptr, SIZE_T size ) { return TRUE; }
void hidpad_add_completion( HANDLE h, ULONG_PTR v, NTSTATUS s, ULONG i, BOOL a ) { completions++; }

static HANDLE open_pad( ULONG options )
{
    static WCHAR path[] = u"\\??\\HID#VID_045E&PID_028E&IG_00#1&1&0&0#{4d1e55b2}";
    UNICODE_STRING name = { sizeof(path) - 2, sizeof(path), path };
    OBJECT_ATTRIBUTES attr = { sizeof(attr), 0, &name };
    IO_STATUS_BLOCK io;
    HANDLE h;
    assert( !hidpad_create_file( &h, GENERIC_READ, &attr, &io, options ) );
    return h;
}
static void pump( void ) { usleep( 2500 ); hidpad_pump(); }
static HANDLE sync_handle;
static void *sync_reader( void *arg )
{
    BYTE b[13];
    IO_STATUS_BLOCK io;
    return (void *)(ULONG_PTR)(UINT)hidpad_read( sync_handle, 0, NULL, 0, &io, b, 13 );
}

int main( void )
{
    BYTE a[13], b[13], c[13];
    IO_STATUS_BLOCK io, io2, io3;
    HANDLE ev = (HANDLE)0x40, h, h2;
    pthread_t t;
    void *ret;
    int i;

    setenv( "WINE_HORIZON_HID_PAD", "1", 1 );
    h = open_pad( 0 );
    assert( hidpad_read( (HANDLE)0x999, ev, NULL, 0, &io, a, 13 ) == STATUS_NOT_FOUND );
    assert( hidpad_read( h, ev, NULL, 0, &io, a, 12 ) == STATUS_INVALID_BUFFER_SIZE );

    /* waits while nothing changes; A gives one report */
    io.Status = STATUS_PENDING;
    assert( hidpad_read( h, ev, NULL, 0, &io, a, 13 ) == STATUS_PENDING );
    pump(); assert( io.Status == STATUS_PENDING && !events_set );
    pad.buttons = 0x1000; pump();
    assert( !io.Status && io.Information == 13 && events_set == 1 && a[11] == 1 && !(a[12] & 0x3c) );
    pump(); assert( events_set == 1 && !hidpad_waiting );

    /* released before the next read: that read has it at once; the one after waits */
    pad.buttons = 0;
    assert( !hidpad_read( h, ev, NULL, 7, &io, a, 13 ) && !a[11] && events_set == 2 && completions == 1 );
    assert( hidpad_read( h, ev, NULL, 7, &io, a, 13 ) == STATUS_PENDING );

    /* a second read on the handle gets the second change; two handles both get a change */
    io.Status = io2.Status = io3.Status = STATUS_PENDING;
    assert( hidpad_read( h, ev, NULL, 0, &io2, b, 13 ) == STATUS_PENDING );
    h2 = open_pad( 0 );
    assert( hidpad_read( h2, ev, NULL, 0, &io3, c, 13 ) == STATUS_PENDING );
    pad.buttons = 0x2001; pump();
    assert( !io.Status && io2.Status == STATUS_PENDING && !io3.Status );
    assert( a[11] == 2 && (a[12] >> 2) == 1 && !memcmp( a, c, 13 ) && completions == 2 );
    pad.buttons = 0; pump(); assert( !io2.Status && !b[11] && !hidpad_waiting );

    /* cancel one, cancel all, none left; close ends what waits */
    io.Status = io2.Status = io3.Status = STATUS_PENDING;
    hidpad_read( h, ev, NULL, 0, &io, a, 13 );
    hidpad_read( h, ev, NULL, 0, &io2, b, 13 );
    assert( !hidpad_cancel( h, &io2 ) && io2.Status == STATUS_CANCELLED && io.Status == STATUS_PENDING );
    assert( !hidpad_cancel( h, NULL ) && io.Status == STATUS_CANCELLED );
    assert( hidpad_cancel( h, NULL ) == STATUS_NOT_FOUND );
    assert( !hidpad_read( h2, ev, NULL, 0, &io3, c, 13 ) && !c[11] );  /* it had not seen the release */
    io3.Status = STATUS_PENDING;
    assert( hidpad_read( h2, ev, NULL, 0, &io3, c, 13 ) == STATUS_PENDING );
    hidpad_close( h2 ); assert( io3.Status == STATUS_CANCELLED && !hidpad_waiting );
    pad.buttons = 0x4000; pump(); assert( io3.Status == STATUS_CANCELLED );

    /* a reader whose memory is gone is dropped */
    pad.buttons = 0; assert( !hidpad_cancel( h, NULL ) || 1 );
    hidpad_read( h, ev, NULL, 0, &io, a, 13 ); hidpad_cancel( h, NULL );
    hidpad_files[0].reads[0].iosb = 0x1000; hidpad_files[0].reads[0].handle = h;
    hidpad_files[0].count = 1; hidpad_waiting = 1;
    i = events_set; pad.buttons = 0x8000; pump(); assert( events_set == i && !hidpad_waiting );

    /* no more than HIDPAD_MAX_READS */
    for (i = 0; i < HIDPAD_MAX_READS; i++) assert( hidpad_read( h, ev, NULL, 0, &io, a, 13 ) == STATUS_PENDING );
    assert( hidpad_read( h, ev, NULL, 0, &io, a, 13 ) == STATUS_INSUFFICIENT_RESOURCES );
    hidpad_close( h ); assert( !hidpad_waiting );

    /* not overlapped: the call waits; closing ends it */
    sync_handle = open_pad( FILE_SYNCHRONOUS_IO_NONALERT );
    pthread_create( &t, NULL, sync_reader, NULL ); usleep( 30000 ); pad.buttons = 0x100;
    pthread_join( t, &ret ); assert( !ret );
    pthread_create( &t, NULL, sync_reader, NULL ); usleep( 30000 ); hidpad_close( sync_handle );
    pthread_join( t, &ret ); assert( (UINT)(ULONG_PTR)ret == STATUS_CANCELLED );
    printf( "hidpad ok\n" );
    return 0;
}
