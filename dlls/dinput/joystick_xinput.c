/*
 * DirectInput joystick over XInput (Horizon: the console pad)
 *
 * Horizon has no HID stack, so joystick_hid.c finds no device and a game that reads its pad
 * through DirectInput8 sees none (Neptunia Re;Birth1, logs nep6: EnumDevices type 0 found only the
 * mouse and the keyboard). On Windows an XInput pad is a DirectInput device too; this shows the
 * pad XInput already serves (xinput unix call 0) the way Windows' driver does,
 * "Controller (XBOX 360 For Windows)": X/Y left stick, Z both triggers, Rx/Ry right stick,
 * one POV (d-pad), 10 buttons A B X Y LB RB Back Start LS RS.
 *
 * Enumerating does not touch XInput: the first XInput read makes the console pad the game's
 * controller (horizon_video.c), so it happens on the first poll of an acquired device only.
 */

#include <stdarg.h>
#include <string.h>

#include "windef.h"
#include "winbase.h"
#include "winuser.h"
#include "winerror.h"
#include "devguid.h"
#include "dinput.h"
#include "xinput.h"

#include "dinput_private.h"
#include "device_private.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dinput);

/* {5e0b2c1a-7d3f-4b8e-9c4a-1f6d2e8a3b70} */
static const GUID xpad_instance_guid = {0x5e0b2c1a, 0x7d3f, 0x4b8e, {0x9c, 0x4a, 0x1f, 0x6d, 0x2e, 0x8a, 0x3b, 0x70}};
#define XPAD_VIDPID MAKELONG( 0x045e, 0x028e )

#define XPAD_AXES    5
#define XPAD_POV     XPAD_AXES
#define XPAD_BUTTONS 10
#define XPAD_OBJECTS (XPAD_AXES + 1 + XPAD_BUTTONS)

struct xpad
{
    struct dinput_device base;
    DWORD (WINAPI *get_state)( DWORD, XINPUT_STATE * );
    DWORD packet;
    BOOL have_packet;
};

static const struct dinput_device_vtbl xpad_vtbl;

static inline struct xpad *impl_from_IDirectInputDevice8W( IDirectInputDevice8W *iface )
{
    return CONTAINING_RECORD( CONTAINING_RECORD( iface, struct dinput_device, IDirectInputDevice8W_iface ), struct xpad, base );
}

static void xpad_guid_product( GUID *guid )
{
    *guid = dinput_pidvid_guid;
    guid->Data1 = XPAD_VIDPID;
}

BOOL xpad_matches_guid( const GUID *guid )
{
    GUID product;
    xpad_guid_product( &product );
    return IsEqualGUID( guid, &xpad_instance_guid ) || IsEqualGUID( guid, &product );
}

HRESULT xpad_enum_device( DWORD type, DWORD flags, DIDEVICEINSTANCEW *instance, DWORD version )
{
    DWORD size;

    TRACE( "type %#lx, flags %#lx, instance %p, version %#lx\n", type, flags, instance, version );

    size = instance->dwSize;
    memset( instance, 0, size );
    instance->dwSize = size;
    instance->guidInstance = xpad_instance_guid;
    xpad_guid_product( &instance->guidProduct );
    if (version >= 0x0800) instance->dwDevType = DI8DEVTYPE_GAMEPAD | (DI8DEVTYPEGAMEPAD_STANDARD << 8) | DIDEVTYPE_HID;
    else instance->dwDevType = DIDEVTYPE_JOYSTICK | (DIDEVTYPEJOYSTICK_GAMEPAD << 8) | DIDEVTYPE_HID;
    if (size >= sizeof(DIDEVICEINSTANCEW))
    {
        instance->wUsagePage = 0x01; /* generic desktop */
        instance->wUsage = 0x05;     /* game pad */
    }
    lstrcpynW( instance->tszInstanceName, L"Controller (XBOX 360 For Windows)", MAX_PATH );
    lstrcpynW( instance->tszProductName, L"Controller (XBOX 360 For Windows)", MAX_PATH );
    return DI_OK;
}

static void xpad_object( DIDEVICEOBJECTINSTANCEW *instance, UINT index )
{
    static const GUID *axis_guids[XPAD_AXES] = { &GUID_XAxis, &GUID_YAxis, &GUID_ZAxis, &GUID_RxAxis, &GUID_RyAxis };
    static const DWORD axis_ofs[XPAD_AXES] = { DIJOFS_X, DIJOFS_Y, DIJOFS_Z, DIJOFS_RX, DIJOFS_RY };
    static const WCHAR *axis_names[XPAD_AXES] = { L"X Axis", L"Y Axis", L"Z Axis", L"X Rotation", L"Y Rotation" };
    static const WORD axis_usages[XPAD_AXES] = { 0x30, 0x31, 0x32, 0x33, 0x34 };

    memset( instance, 0, sizeof(*instance) );
    instance->dwSize = sizeof(*instance);
    if (index < XPAD_AXES)
    {
        instance->guidType = *axis_guids[index];
        instance->dwOfs = axis_ofs[index];
        instance->dwType = DIDFT_ABSAXIS | DIDFT_MAKEINSTANCE( index );
        instance->dwFlags = DIDOI_ASPECTPOSITION;
        lstrcpynW( instance->tszName, axis_names[index], MAX_PATH );
        instance->wUsagePage = 0x01;
        instance->wUsage = axis_usages[index];
    }
    else if (index == XPAD_POV)
    {
        instance->guidType = GUID_POV;
        instance->dwOfs = DIJOFS_POV( 0 );
        instance->dwType = DIDFT_POV | DIDFT_MAKEINSTANCE( 0 );
        lstrcpynW( instance->tszName, L"Hat Switch", MAX_PATH );
        instance->wUsagePage = 0x01;
        instance->wUsage = 0x39;
    }
    else
    {
        UINT button = index - XPAD_AXES - 1;
        instance->guidType = GUID_Button;
        instance->dwOfs = DIJOFS_BUTTON( button );
        instance->dwType = DIDFT_PSHBUTTON | DIDFT_MAKEINSTANCE( button );
        swprintf( instance->tszName, MAX_PATH, L"Button %u", button );
        instance->wUsagePage = 0x09;
        instance->wUsage = button + 1;
    }
}

static HRESULT xpad_enum_objects( IDirectInputDevice8W *iface, const DIPROPHEADER *filter,
                                  DWORD flags, enum_object_callback callback, void *context )
{
    struct xpad *impl = impl_from_IDirectInputDevice8W( iface );
    DIDEVICEOBJECTINSTANCEW instance;
    BOOL ret;
    UINT i;

    for (i = 0; i < XPAD_OBJECTS; ++i)
    {
        xpad_object( &instance, i );
        if (flags != DIDFT_ALL && !(flags & DIDFT_GETTYPE( instance.dwType ))) continue;
        switch (filter->dwHow)
        {
        case DIPH_DEVICE: break;
        case DIPH_BYOFFSET: if (filter->dwObj != instance.dwOfs) continue; break;
        case DIPH_BYID: if ((filter->dwObj & 0x00ffffff) != (instance.dwType & 0x00ffffff)) continue; break;
        case DIPH_BYUSAGE:
            if (HIWORD( filter->dwObj ) != instance.wUsagePage || LOWORD( filter->dwObj ) != instance.wUsage) continue;
            break;
        default: continue;
        }
        ret = callback( &impl->base, i, NULL, &instance, context );
        if (ret != DIENUM_CONTINUE) return DIENUM_STOP;
    }
    return DIENUM_CONTINUE;
}

static BOOL init_object_properties( struct dinput_device *device, UINT index, struct hid_value_caps *caps,
                                    const DIDEVICEOBJECTINSTANCEW *instance, void *data )
{
    struct object_properties *properties;

    if (index == -1) return DIENUM_STOP;
    properties = device->object_properties + index;

    if (index < XPAD_AXES)
    {
        properties->bit_size = 16;
        properties->logical_min = index == 2 ? -255 : -32768;
        properties->logical_max = index == 2 ? 255 : 32767;
        properties->range_max = 65535;
    }
    else
    {
        properties->bit_size = 4;
        properties->logical_min = 0;
        properties->logical_max = 7;
        properties->range_max = 31500;
    }
    properties->physical_min = properties->logical_min;
    properties->physical_max = properties->logical_max;
    properties->range_min = 0;
    properties->saturation = 10000;
    properties->granularity = 1;
    return DIENUM_CONTINUE;
}

/* logical value to the application's range, with its dead zone and saturation (as joystick_hid.c) */
static LONG scale_axis( LONG value, const struct object_properties *p )
{
    double ctr = (p->logical_min + p->logical_max) / 2.0, half = (p->logical_max - p->logical_min) / 2.0;
    double v = (value - ctr) / half, mag = v < 0 ? -v : v;
    double dead = p->deadzone / 10000.0, sat = p->saturation / 10000.0;
    double out_ctr = (p->range_min + p->range_max) / 2.0, out_half = (p->range_max - p->range_min) / 2.0;
    LONG out;

    if (mag <= dead) mag = 0;
    else if (mag >= sat) mag = 1;
    else mag = (mag - dead) / (sat - dead);
    if (mag > 1) mag = 1;
    out = (LONG)(out_ctr + (v < 0 ? -mag : mag) * out_half + (v < 0 ? -0.5 : 0.5));
    if (out < p->range_min) out = p->range_min;
    if (out > p->range_max) out = p->range_max;
    return out;
}

static LONG neg_axis( SHORT value )
{
    return value == -32768 ? 32767 : -value;
}

static void xpad_values( struct xpad *impl, const XINPUT_GAMEPAD *pad, LONG values[XPAD_OBJECTS] )
{
    static const WORD buttons[XPAD_BUTTONS] =
    {
        XINPUT_GAMEPAD_A, XINPUT_GAMEPAD_B, XINPUT_GAMEPAD_X, XINPUT_GAMEPAD_Y,
        XINPUT_GAMEPAD_LEFT_SHOULDER, XINPUT_GAMEPAD_RIGHT_SHOULDER, XINPUT_GAMEPAD_BACK, XINPUT_GAMEPAD_START,
        XINPUT_GAMEPAD_LEFT_THUMB, XINPUT_GAMEPAD_RIGHT_THUMB,
    };
    static const LONG pov_dirs[16] =   /* index: up | down << 1 | left << 2 | right << 3 */
    {
        -1, 0, 18000, -1, 27000, 31500, 22500, 27000, 9000, 4500, 13500, 9000, -1, 0, 18000, -1,
    };
    struct object_properties *props = impl->base.object_properties;
    LONG raw[XPAD_AXES];
    UINT i, dir;

    raw[0] = pad->sThumbLX;
    raw[1] = neg_axis( pad->sThumbLY );   /* DirectInput: down is positive */
    raw[2] = (LONG)pad->bLeftTrigger - (LONG)pad->bRightTrigger;
    raw[3] = pad->sThumbRX;
    raw[4] = neg_axis( pad->sThumbRY );
    for (i = 0; i < XPAD_AXES; ++i) values[i] = scale_axis( raw[i], props + i );

    dir = (pad->wButtons & XINPUT_GAMEPAD_DPAD_UP ? 1 : 0) | (pad->wButtons & XINPUT_GAMEPAD_DPAD_DOWN ? 2 : 0) |
          (pad->wButtons & XINPUT_GAMEPAD_DPAD_LEFT ? 4 : 0) | (pad->wButtons & XINPUT_GAMEPAD_DPAD_RIGHT ? 8 : 0);
    values[XPAD_POV] = pov_dirs[dir];

    for (i = 0; i < XPAD_BUTTONS; ++i) values[XPAD_AXES + 1 + i] = (pad->wButtons & buttons[i]) ? 0x80 : 0;
}

static HRESULT xpad_poll( IDirectInputDevice8W *iface )
{
    struct xpad *impl = impl_from_IDirectInputDevice8W( iface );
    DIDEVICEOBJECTINSTANCEW instance;
    LONG values[XPAD_OBJECTS];
    XINPUT_STATE state;
    BOOL notify = FALSE;
    DWORD seq, time;
    UINT i;

    if (!impl->get_state) return DI_OK;
    memset( &state, 0, sizeof(state) );
    if (impl->get_state( 0, &state ) != ERROR_SUCCESS) return DI_OK;

    EnterCriticalSection( &impl->base.crit );
    xpad_values( impl, &state.Gamepad, values );
    seq = impl->base.dinput->evsequence++;
    time = GetCurrentTime();
    for (i = 0; i < XPAD_OBJECTS; ++i)
    {
        xpad_object( &instance, i );
        if (i <= XPAD_POV)   /* axes and the POV are LONG, buttons a BYTE */
        {
            LONG *cur = (LONG *)(impl->base.device_state + instance.dwOfs);
            if (*cur == values[i]) continue;
            *cur = values[i];
        }
        else
        {
            BYTE *cur = impl->base.device_state + instance.dwOfs;
            if (*cur == values[i]) continue;
            *cur = values[i];
        }
        queue_event( iface, i, values[i], time, seq );
        notify = TRUE;
    }
    if (notify && impl->base.hEvent) SetEvent( impl->base.hEvent );
    LeaveCriticalSection( &impl->base.crit );

    if (!impl->have_packet || impl->packet != state.dwPacketNumber)
        TRACE( "packet %lu buttons %#x\n", state.dwPacketNumber, state.Gamepad.wButtons );
    impl->packet = state.dwPacketNumber;
    impl->have_packet = TRUE;
    return DI_OK;
}

static HRESULT xpad_acquire( IDirectInputDevice8W *iface )
{
    struct xpad *impl = impl_from_IDirectInputDevice8W( iface );
    static const WCHAR *dlls[] = { L"xinput1_4.dll", L"xinput1_3.dll", L"xinput9_1_0.dll" };
    HMODULE module;
    UINT i;

    for (i = 0; !impl->get_state && i < ARRAY_SIZE(dlls); ++i)
        if ((module = LoadLibraryW( dlls[i] )))
            impl->get_state = (void *)GetProcAddress( module, "XInputGetState" );
    if (!impl->get_state) ERR( "no XInputGetState: the pad stays idle\n" );
    return DI_OK;
}

static HRESULT xpad_unacquire( IDirectInputDevice8W *iface )
{
    return DI_OK;
}

static HRESULT xpad_get_property( IDirectInputDevice8W *iface, DWORD property, DIPROPHEADER *header,
                                  const DIDEVICEOBJECTINSTANCEW *instance )
{
    switch (property)
    {
    case (DWORD_PTR)DIPROP_PRODUCTNAME:
    case (DWORD_PTR)DIPROP_INSTANCENAME:
    {
        DIPROPSTRING *value = (DIPROPSTRING *)header;
        lstrcpynW( value->wsz, L"Controller (XBOX 360 For Windows)", MAX_PATH );
        return DI_OK;
    }
    case (DWORD_PTR)DIPROP_VIDPID:
    {
        DIPROPDWORD *value = (DIPROPDWORD *)header;
        value->dwData = XPAD_VIDPID;
        return DI_OK;
    }
    case (DWORD_PTR)DIPROP_JOYSTICKID:
    {
        DIPROPDWORD *value = (DIPROPDWORD *)header;
        value->dwData = 0;
        return DI_OK;
    }
    case (DWORD_PTR)DIPROP_GUIDANDPATH:
    {
        DIPROPGUIDANDPATH *value = (DIPROPGUIDANDPATH *)header;
        value->guidClass = GUID_DEVCLASS_HIDCLASS;
        lstrcpynW( value->wszPath, L"\\\\?\\hid#vid_045e&pid_028e&ig_00#horizon#{4d1e55b2-f16f-11cf-88cb-001111000030}", MAX_PATH );
        return DI_OK;
    }
    }
    return DIERR_UNSUPPORTED;
}

HRESULT xpad_create_device( struct dinput *dinput, const GUID *guid, IDirectInputDevice8W **out )
{
    static const DIPROPHEADER filter =
    {
        .dwSize = sizeof(filter),
        .dwHeaderSize = sizeof(filter),
        .dwHow = DIPH_DEVICE,
    };
    struct xpad *impl;
    HRESULT hr;
    UINT i;

    TRACE( "dinput %p, guid %s, out %p\n", dinput, debugstr_guid( guid ), out );

    *out = NULL;
    if (!xpad_matches_guid( guid )) return DIERR_DEVICENOTREG;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    dinput_device_init( &impl->base, &xpad_vtbl, guid, dinput );
    impl->base.crit.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": struct xpad*->base.crit");

    impl->base.instance.dwSize = sizeof(impl->base.instance);
    xpad_enum_device( 0, 0, &impl->base.instance, dinput->dwVersion );
    impl->base.caps.dwDevType = impl->base.instance.dwDevType;
    impl->base.caps.dwFlags = DIDC_ATTACHED | DIDC_EMULATED;
    impl->base.caps.dwFirmwareRevision = 100;
    impl->base.caps.dwHardwareRevision = 100;
    impl->base.dwCoopLevel = DISCL_NONEXCLUSIVE | DISCL_BACKGROUND;

    if (FAILED(hr = dinput_device_init_device_format( &impl->base.IDirectInputDevice8W_iface ))) goto failed;
    xpad_enum_objects( &impl->base.IDirectInputDevice8W_iface, &filter, DIDFT_ALL, init_object_properties, NULL );

    /* at rest: axes centred, no POV, no button */
    for (i = 0; i < XPAD_AXES; ++i)
        *(LONG *)(impl->base.device_state + DIJOFS_X + 4 * i) = 32767;
    *(LONG *)(impl->base.device_state + DIJOFS_POV( 0 )) = -1;

    *out = &impl->base.IDirectInputDevice8W_iface;
    return DI_OK;

failed:
    IDirectInputDevice_Release( &impl->base.IDirectInputDevice8W_iface );
    return hr;
}

static const struct dinput_device_vtbl xpad_vtbl =
{
    NULL,
    xpad_poll,
    NULL,
    xpad_acquire,
    xpad_unacquire,
    xpad_enum_objects,
    xpad_get_property,
    NULL,
    NULL,
    NULL,
    NULL,
    NULL,
};
