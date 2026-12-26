/* The console pad as a wired Xbox 360 HID device. Horizon has no HID stack, and Unity's legacy input
 * only finds pads by enumerating HID. nro_main.c writes the registry entries.
 * Only with WINE_HORIZON_HID_PAD=1: SDL would take this device and drop the XInput pad. */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>
#include <time.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "winioctl.h"
#include "ddk/hidclass.h"
#include "wine/hid.h"
#include "unix_private.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(hid);

#include "hidpad_data.h"

/* horizon_video.c: fills an XINPUT_STATE, 0 when connected */
extern int horizon_pad_xinput( void *state ) __attribute__((weak));

/* up to the interface GUID */
static const WCHAR hidpad_prefixW[] = u"\\??\\HID#VID_045E&PID_028E&IG_00#";
static const WCHAR hidpad_productW[] = u"Controller (XBOX 360 For Windows)";
static const WCHAR hidpad_manufacturerW[] = u"Microsoft";

#define HIDPAD_MAX_HANDLES 32
static pthread_mutex_t hidpad_mutex = PTHREAD_MUTEX_INITIALIZER;
static HANDLE hidpad_handles[HIDPAD_MAX_HANDLES];

/* oldest first for each handle */
#define HIDPAD_REPORT_SIZE 13
#define HIDPAD_MAX_READS 4
struct hidpad_read
{
    HANDLE       handle;
    HANDLE       event;
    client_ptr_t iosb;
    void        *buffer;
    ULONG_PTR    cvalue;
};
static struct hidpad_file
{
    BOOL               sync;                       /* opened without FILE_FLAG_OVERLAPPED */
    BYTE               last[HIDPAD_REPORT_SIZE];   /* last report this handle got */
    unsigned int       count;
    struct hidpad_read reads[HIDPAD_MAX_READS];
} hidpad_files[HIDPAD_MAX_HANDLES];                /* same index as hidpad_handles */
static LONG hidpad_waiting;                        /* reads in all of them */

static void hidpad_report( BYTE report[HIDPAD_REPORT_SIZE] );
static int hidpad_enabled = -1;
static LONG hidpad_serial;

static BOOL hidpad_on(void)
{
    if (hidpad_enabled < 0)
    {
        const char *s = getenv( "WINE_HORIZON_HID_PAD" );
        hidpad_enabled = s && s[0] == '1' && horizon_pad_xinput;
    }
    return hidpad_enabled;
}

static BOOL is_hidpad_name( const OBJECT_ATTRIBUTES *attr )
{
    const UNICODE_STRING *name = attr->ObjectName;
    size_t len = ARRAY_SIZE(hidpad_prefixW) - 1;

    if (attr->RootDirectory || !name || name->Length / sizeof(WCHAR) < len) return FALSE;
    return !ntdll_wcsnicmp( name->Buffer, hidpad_prefixW, len );
}

static BOOL is_hidpad_handle( HANDLE handle )
{
    unsigned int i;
    BOOL ret = FALSE;

    if (hidpad_enabled != 1 || !handle) return FALSE;
    pthread_mutex_lock( &hidpad_mutex );
    for (i = 0; i < HIDPAD_MAX_HANDLES && !ret; i++) ret = hidpad_handles[i] == handle;
    pthread_mutex_unlock( &hidpad_mutex );
    return ret;
}

/* STATUS_NOT_FOUND when the name isn't the pad's */
NTSTATUS hidpad_create_file( HANDLE *handle, ACCESS_MASK access, OBJECT_ATTRIBUTES *attr, IO_STATUS_BLOCK *io,
                             ULONG options )
{
    char nameA[64];
    WCHAR nameW[64];
    UNICODE_STRING name;
    OBJECT_ATTRIBUTES slot_attr;
    unsigned int i, status;
    BYTE report[HIDPAD_REPORT_SIZE];

    if (!is_hidpad_name( attr )) return STATUS_NOT_FOUND;
    if (!hidpad_on()) return STATUS_OBJECT_NAME_NOT_FOUND;

    /* an empty mailslot gives a real handle that reads can wait on */
    snprintf( nameA, sizeof(nameA), "\\??\\MAILSLOT\\horizon_hidpad_%u",
              (unsigned int)InterlockedIncrement( &hidpad_serial ) );
    ascii_to_unicode( nameW, nameA, strlen( nameA ) + 1 );
    init_unicode_string( &name, nameW );
    InitializeObjectAttributes( &slot_attr, &name, attr->Attributes & OBJ_INHERIT, NULL, NULL );
    status = NtCreateMailslotFile( handle, GENERIC_READ | SYNCHRONIZE | (access & GENERIC_WRITE), &slot_attr, io,
                                   options & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT), 0, 0,
                                   NULL );
    if (status) return status;

    hidpad_report( report );
    pthread_mutex_lock( &hidpad_mutex );
    for (i = 0; i < HIDPAD_MAX_HANDLES; i++) if (!hidpad_handles[i]) break;
    if (i < HIDPAD_MAX_HANDLES)
    {
        memset( &hidpad_files[i], 0, sizeof(hidpad_files[i]) );
        hidpad_files[i].sync = !!(options & (FILE_SYNCHRONOUS_IO_ALERT | FILE_SYNCHRONOUS_IO_NONALERT));
        memcpy( hidpad_files[i].last, report, sizeof(report) );  /* the first read waits for a change */
        hidpad_handles[i] = *handle;
    }
    pthread_mutex_unlock( &hidpad_mutex );
    if (i == HIDPAD_MAX_HANDLES)
    {
        NtClose( *handle );
        *handle = 0;
        return STATUS_TOO_MANY_OPENED_FILES;
    }
    io->Status = STATUS_SUCCESS;
    io->Information = FILE_OPENED;
    TRACE( "%s -> %p\n", debugstr_us(attr->ObjectName), *handle );
    {
        static int logged;
        if (!logged++) fprintf( stderr, "horizon input: a game opened the HID pad (Xbox 360, IG_00)\n" );
    }
    return STATUS_SUCCESS;
}

/* a thread that ended with a read waiting took its stack with it, and a fault can't be caught here */
static BOOL hidpad_writable( void *ptr, SIZE_T size )
{
    MEMORY_BASIC_INFORMATION info;

    if (NtQueryVirtualMemory( GetCurrentProcess(), ptr, MemoryBasicInformation, &info, sizeof(info), NULL ))
        return FALSE;
    if (info.State != MEM_COMMIT || (char *)ptr + size > (char *)info.BaseAddress + info.RegionSize) return FALSE;
    return virtual_check_buffer_for_write( ptr, size );
}

/* call without the lock, the event and completion can be server calls */
static void hidpad_complete( const struct hidpad_read *read, NTSTATUS status, const BYTE *report )
{
    ULONG size = status ? 0 : HIDPAD_REPORT_SIZE;

    if (!hidpad_writable( wine_server_get_ptr( read->iosb ),
                          in_wow64_call() ? sizeof(IO_STATUS_BLOCK32) : sizeof(IO_STATUS_BLOCK) )) return;
    if (size)
    {
        if (!hidpad_writable( read->buffer, size )) return;
        memcpy( read->buffer, report, size );
    }
    set_async_iosb( read->iosb, status, size );
    if (read->event) NtSetEvent( read->event, NULL );
    if (read->cvalue) hidpad_add_completion( read->handle, read->cvalue, status, size, TRUE );
}

/* all reads, or the one with this iosb. needs the lock */
static unsigned int hidpad_take_reads( struct hidpad_file *file, client_ptr_t iosb, struct hidpad_read *reads )
{
    unsigned int i, kept = 0, taken = 0;

    for (i = 0; i < file->count; i++)
    {
        if (!iosb || file->reads[i].iosb == iosb) reads[taken++] = file->reads[i];
        else file->reads[kept++] = file->reads[i];
    }
    file->count = kept;
    InterlockedExchangeAdd( &hidpad_waiting, -(LONG)taken );
    return taken;
}

/* call before the handle goes, ends its reads like the device would */
void hidpad_close( HANDLE handle )
{
    struct hidpad_read reads[HIDPAD_MAX_READS];
    unsigned int i, count = 0;

    if (hidpad_enabled != 1 || !handle) return;
    pthread_mutex_lock( &hidpad_mutex );
    for (i = 0; i < HIDPAD_MAX_HANDLES; i++)
    {
        if (hidpad_handles[i] != handle) continue;
        count = hidpad_take_reads( &hidpad_files[i], 0, reads );
        hidpad_handles[i] = 0;
        break;
    }
    pthread_mutex_unlock( &hidpad_mutex );
    for (i = 0; i < count; i++) hidpad_complete( &reads[i], STATUS_CANCELLED, NULL );
}

/* io NULL = every read of the handle. STATUS_NOT_FOUND if there are none */
NTSTATUS hidpad_cancel( HANDLE handle, IO_STATUS_BLOCK *io )
{
    struct hidpad_read reads[HIDPAD_MAX_READS];
    unsigned int i, count = 0;

    if (hidpad_enabled != 1 || !handle) return STATUS_NOT_FOUND;
    pthread_mutex_lock( &hidpad_mutex );
    for (i = 0; i < HIDPAD_MAX_HANDLES; i++)
        if (hidpad_handles[i] == handle)
        {
            count = hidpad_take_reads( &hidpad_files[i], wine_server_client_ptr( io ), reads );
            break;
        }
    pthread_mutex_unlock( &hidpad_mutex );
    for (i = 0; i < count; i++) hidpad_complete( &reads[i], STATUS_CANCELLED, NULL );
    return count ? STATUS_SUCCESS : STATUS_NOT_FOUND;
}

/* STATUS_NOT_FOUND when the handle isn't the pad's.
 * Overlapped reads wait for hidpad_pump, others wait here. */
NTSTATUS hidpad_read( HANDLE handle, HANDLE event, PIO_APC_ROUTINE apc, ULONG_PTR cvalue, IO_STATUS_BLOCK *io,
                      void *buffer, ULONG length )
{
    BYTE report[HIDPAD_REPORT_SIZE];
    struct hidpad_file *file;
    unsigned int i;
    NTSTATUS status;

    if (!is_hidpad_handle( handle )) return STATUS_NOT_FOUND;
    if (apc) return STATUS_NOT_FOUND;  /* ReadFileEx: not done, it waits on the mailslot */
    if (length < HIDPAD_REPORT_SIZE) return STATUS_INVALID_BUFFER_SIZE;  /* as hidclass.sys */
    if (!virtual_check_buffer_for_write( buffer, HIDPAD_REPORT_SIZE )) return STATUS_ACCESS_VIOLATION;
    event = (HANDLE)((ULONG_PTR)event & ~(ULONG_PTR)3);  /* low bit: no completion wanted (cvalue is 0) */
    if (event) NtResetEvent( event, NULL );

    for (;;)
    {
        LARGE_INTEGER delay = { .QuadPart = -40000 };  /* 4 ms */

        hidpad_report( report );
        pthread_mutex_lock( &hidpad_mutex );
        for (i = 0; i < HIDPAD_MAX_HANDLES; i++) if (hidpad_handles[i] == handle) break;
        file = i < HIDPAD_MAX_HANDLES ? &hidpad_files[i] : NULL;
        if (!file) status = STATUS_CANCELLED;  /* closed meanwhile */
        else if (!file->count && memcmp( file->last, report, sizeof(report) ))
        {
            memcpy( file->last, report, sizeof(report) );
            status = STATUS_SUCCESS;
        }
        else if (file->sync) status = STATUS_PENDING;
        else if (file->count == HIDPAD_MAX_READS) status = STATUS_INSUFFICIENT_RESOURCES;
        else
        {
            struct hidpad_read *read = &file->reads[file->count++];

            read->handle = handle;
            read->event  = event;
            read->iosb   = iosb_client_ptr( io );
            read->buffer = buffer;
            read->cvalue = cvalue;
            InterlockedIncrement( &hidpad_waiting );
            pthread_mutex_unlock( &hidpad_mutex );
            return STATUS_PENDING;
        }
        pthread_mutex_unlock( &hidpad_mutex );
        if (status != STATUS_PENDING) break;
        NtDelayExecution( FALSE, &delay );
    }
    if (status) return status;

    memcpy( buffer, report, sizeof(report) );
    io->Status = STATUS_SUCCESS;
    io->Information = sizeof(report);
    if (event) NtSetEvent( event, NULL );
    if (cvalue) hidpad_add_completion( handle, cvalue, STATUS_SUCCESS, sizeof(report), FALSE );
    return STATUS_SUCCESS;
}

/* called from the driver's ProcessEvents, at most once every 2 ms */
void hidpad_pump(void)
{
    static LONG64 last_time;
    struct hidpad_read done[HIDPAD_MAX_HANDLES];
    BYTE report[HIDPAD_REPORT_SIZE];
    unsigned int i, count = 0;
    struct timespec ts;
    LONG64 now, last = last_time;

    if (!ReadNoFence( &hidpad_waiting )) return;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    now = ts.tv_sec * (LONG64)1000000 + ts.tv_nsec / 1000;
    if (now - last < 2000 || InterlockedCompareExchange64( &last_time, now, last ) != last) return;

    hidpad_report( report );
    pthread_mutex_lock( &hidpad_mutex );
    for (i = 0; i < HIDPAD_MAX_HANDLES; i++)
    {
        struct hidpad_file *file = &hidpad_files[i];

        if (!hidpad_handles[i] || !file->count || !memcmp( file->last, report, sizeof(report) )) continue;
        memcpy( file->last, report, sizeof(report) );
        done[count++] = file->reads[0];
        memmove( file->reads, file->reads + 1, --file->count * sizeof(file->reads[0]) );
        InterlockedDecrement( &hidpad_waiting );
    }
    pthread_mutex_unlock( &hidpad_mutex );
    for (i = 0; i < count; i++) hidpad_complete( &done[i], STATUS_SUCCESS, report );
    if (count)
    {
        static int logged;
        if (!logged++) fprintf( stderr, "horizon input: the HID pad sends reports\n" );
    }
}

/* Layout of hidpad_descriptor: report ID 0, X Y Rx Ry Z (16 bits, Y down), 10 buttons,
 * hat (1 = up, clockwise, 0 = none), 2 bits padding */
static void hidpad_report( BYTE report[HIDPAD_REPORT_SIZE] )
{
    struct { UINT32 packet; UINT16 buttons; BYTE lt, rt; INT16 lx, ly, rx, ry; } xs;
    static const UINT16 button_bits[10] =
        { 0x1000, 0x2000, 0x4000, 0x8000, 0x0100, 0x0200, 0x0020, 0x0010, 0x0040, 0x0080 };
    static const BYTE hats[16] = { 0, 1, 5, 0, 7, 8, 6, 0, 3, 2, 4, 0, 0, 0, 0, 0 };  /* by up|down|left|right */
    UINT16 v[5], buttons = 0;
    unsigned int i;

    memset( &xs, 0, sizeof(xs) );
    if (horizon_pad_xinput( &xs )) memset( &xs, 0, sizeof(xs) );
    v[0] = xs.lx + 32768;
    v[1] = 32767 - xs.ly;
    v[2] = xs.rx + 32768;
    v[3] = 32767 - xs.ry;
    v[4] = 32768 + (xs.lt - xs.rt) * 128 - (xs.lt > xs.rt);
    for (i = 0; i < 10; i++) if (xs.buttons & button_bits[i]) buttons |= 1 << i;
    report[0] = 0;
    for (i = 0; i < 5; i++)
    {
        report[1 + 2 * i] = v[i] & 0xff;
        report[2 + 2 * i] = v[i] >> 8;
    }
    report[11] = buttons & 0xff;
    report[12] = (buttons >> 8) | (hats[xs.buttons & 0xf] << 2);
}

static NTSTATUS copy_out( IO_STATUS_BLOCK *io, void *out, ULONG out_size, const void *data, ULONG size )
{
    if (!out || out_size < size) return STATUS_BUFFER_TOO_SMALL;
    memcpy( out, data, size );
    io->Information = size;
    return STATUS_SUCCESS;
}

/* STATUS_NOT_FOUND when the handle isn't the pad's */
NTSTATUS hidpad_ioctl( HANDLE handle, HANDLE event, IO_STATUS_BLOCK *io, ULONG code, void *in, ULONG in_size,
                       void *out, ULONG out_size )
{
    NTSTATUS status;

    if (!is_hidpad_handle( handle )) return STATUS_NOT_FOUND;
    io->Information = 0;
    switch (code)
    {
    case IOCTL_HID_GET_WINE_RAWINPUT_HANDLE:
    {
        UINT32 rawinput = 0x5a0d;  /* any value but 1 or 2 (mouse, keyboard) */
        status = copy_out( io, out, out_size, &rawinput, sizeof(rawinput) );
        break;
    }
    case IOCTL_HID_GET_COLLECTION_INFORMATION:
    {
        HID_COLLECTION_INFORMATION info = { 0 };
        info.DescriptorSize = sizeof(hidpad_preparsed);
        info.Polled = FALSE;
        info.VendorID = 0x045e;
        info.ProductID = 0x028e;
        info.VersionNumber = 0x0114;
        status = copy_out( io, out, out_size, &info, sizeof(info) );
        break;
    }
    case IOCTL_HID_GET_COLLECTION_DESCRIPTOR:
        status = copy_out( io, out, out_size, hidpad_preparsed, sizeof(hidpad_preparsed) );
        break;
    case IOCTL_HID_GET_PRODUCT_STRING:
        status = copy_out( io, out, out_size, hidpad_productW, sizeof(hidpad_productW) );
        break;
    case IOCTL_HID_GET_MANUFACTURER_STRING:
        status = copy_out( io, out, out_size, hidpad_manufacturerW, sizeof(hidpad_manufacturerW) );
        break;
    case IOCTL_HID_GET_SERIALNUMBER_STRING:
        status = STATUS_INVALID_PARAMETER;  /* as xusb22: no serial number */
        break;
    case IOCTL_HID_GET_INPUT_REPORT:
    {
        BYTE report[13];
        hidpad_report( report );
        status = copy_out( io, out, out_size, report, sizeof(report) );
        break;
    }
    case IOCTL_HID_GET_POLL_FREQUENCY_MSEC:
    {
        ULONG msec = 0;
        status = copy_out( io, out, out_size, &msec, sizeof(msec) );
        break;
    }
    case IOCTL_HID_SET_POLL_FREQUENCY_MSEC:
    case IOCTL_SET_NUM_DEVICE_INPUT_BUFFERS:
    case IOCTL_HID_FLUSH_QUEUE:
        status = STATUS_SUCCESS;
        break;
    case IOCTL_GET_NUM_DEVICE_INPUT_BUFFERS:
    {
        ULONG count = 32;
        status = copy_out( io, out, out_size, &count, sizeof(count) );
        break;
    }
    default:  /* features, output reports (no rumble), indexed strings */
        FIXME( "ioctl %#x not supported\n", (int)code );
        status = STATUS_INVALID_PARAMETER;
        break;
    }
    io->Status = status;
    if (event) NtSetEvent( event, NULL );
    return status;
}
