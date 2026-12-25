/*
 * nsiproxy.sys unixlib for Horizon (Nintendo Switch 2)
 *
 * Replaces Wine's dlls/nsiproxy.sys/{nsi,ndis,ip,tcp,udp,icmp_echo}.c, which read /proc, sysctl,
 * netlink and getifaddrs: Horizon has none of them. The console has one network interface (Wi-Fi, or
 * the dock's LAN), which nifm describes (horizon/src/horizon_unixlibs_net.c), plus loopback:
 *
 *   index 1  loopback   127.0.0.1/8
 *   index 2  the console's Wi-Fi/LAN: nifm's address, mask, gateway, MTU, link state; set:cal's MAC
 *
 * Tables: NDIS interface info and index -> LUID; IPv4 unicast, interface, forward (loopback routes,
 * the subnet, the default route), compartment; IP/ICMP statistics as zeros. No IPv6 on the console:
 * the IPv6 tables are empty. TCP/UDP connection tables are empty (the sockets live in libnx, not in a
 * kernel Wine can list), their statistics zeros. ICMP echo and change notifications are not supported.
 *
 * The dispatch and the table semantics (sizes, count, STATUS_BUFFER_OVERFLOW) are those of Wine's
 * nsi.c, so iphlpapi sees what it sees on Linux. Called by nsi.dll directly (patch 0041: no
 * winedevice.exe in one process), 32-bit nsi.dll through the wow64 table below. Horizon cannot catch
 * a memory fault: every pointer and size from the caller is checked before use.
 *
 * Copyright 2021 Huw Davies (the table layouts and fill rules follow Wine's nsiproxy.sys)
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"
#include <stdarg.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "winioctl.h"
#define USE_WS_PREFIX
#include "ws2def.h"
#include "ws2ipdef.h"
#include "nldef.h"
#include "ifdef.h"
#include "ipmib.h"
#include "tcpmib.h"
#include "netiodef.h"
#include "wine/nsi.h"
#include "wine/debug.h"
#include "wine/unixlib.h"

#include "horizon_net.h"

WINE_DEFAULT_DEBUG_CHANNEL(nsi);

/* The NPI module ids, as netiodef.h's __WINE_INIT_NPI_MODULEID would define them, but local: every
 * unixlib is linked into one NRO, and these must not become global definitions there. */
#define HZ_NPI_MS_MODULEID(n) \
    { sizeof(NPI_MODULEID), MIT_GUID, { { 0xeb004a00 + (n), 0x9b1a, 0x11d4, { 0x91, 0x23, 0x00, 0x50, 0x04, 0x77, 0x59, 0xbc } } } }
static const NPI_MODULEID hz_ipv4_moduleid = HZ_NPI_MS_MODULEID( 0x00 );
static const NPI_MODULEID hz_ipv6_moduleid = HZ_NPI_MS_MODULEID( 0x01 );
static const NPI_MODULEID hz_udp_moduleid  = HZ_NPI_MS_MODULEID( 0x02 );
static const NPI_MODULEID hz_tcp_moduleid  = HZ_NPI_MS_MODULEID( 0x03 );
static const NPI_MODULEID hz_ndis_moduleid = HZ_NPI_MS_MODULEID( 0x11 );

/* host byte order <-> IN_ADDR (no htonl: Wine's headers and the C library's would clash) */
#ifdef WORDS_BIGENDIAN
#define IPV4_ADDR(b1, b2, b3, b4) (((UINT)(b1) << 24) | ((b2) << 16) | ((b3) << 8) | (b4))
#else
#define IPV4_ADDR(b1, b2, b3, b4) (((UINT)(b4) << 24) | ((b3) << 16) | ((b2) << 8) | (b1))
#endif

#define LOOPBACK_INDEX  1
#define CONSOLE_INDEX   2
#define MAX_IFACES      2

struct iface
{
    UINT index;
    UINT type;                /* IF_TYPE_*, also the LUID's IfType */
    NET_LUID luid;
    GUID guid;
    const char *alias;        /* FriendlyName (Wine: the unix name) */
    const char *descr;        /* Description */
    IF_PHYSICAL_ADDRESS phys;
    UINT oper_status;
    UINT media_state;
    UINT mtu;
    ULONG64 speed;
    UINT addr, mask, gateway; /* network byte order, 0 = none */
    BOOL dhcp;
};

struct snapshot
{
    struct iface ifaces[MAX_IFACES];
    UINT count;
};

static ULONG64 get_boot_time( void )
{
    SYSTEM_TIMEOFDAY_INFORMATION ti;

    memset( &ti, 0, sizeof(ti) );
    if (NtQuerySystemInformation( SystemTimeOfDayInformation, &ti, sizeof(ti), NULL )) return 0;
    return ti.BootTime.QuadPart;
}

static UINT popcount32( UINT m )
{
    m -= m >> 1 & 0x55555555;
    m = (m & 0x33333333) + (m >> 2 & 0x33333333);
    return ((m + (m >> 4)) & 0x0f0f0f0f) * 0x01010101 >> 24;
}

static void init_iface( struct iface *e, UINT index, UINT type, const char *alias, const char *descr )
{
    memset( e, 0, sizeof(*e) );
    e->index = index;
    e->type = type;
    e->luid.Info.Reserved = 0;
    e->luid.Info.NetLuidIndex = index;
    e->luid.Info.IfType = type;
    /* the GUID Wine's ndis.c makes: index, then "NetDev" */
    e->guid.Data1 = index;
    memcpy( e->guid.Data4 + 2, "NetDev", 6 );
    e->alias = alias;
    e->descr = descr;
}

/* Both interfaces, from one nifm snapshot. The console's interface is always listed, also when it is
 * down (as Windows lists a disconnected adapter); it is reported as Ethernet even on Wi-Fi: its LUID
 * (which holds the type) then stays the same when the console moves between Wi-Fi and the dock's LAN,
 * and games that look for an Ethernet adapter find one (Wine's WINE_FAKE_ETH_PRESENCE exists for them). */
static void get_snapshot( struct snapshot *snap )
{
    struct horizon_net_info info;
    struct iface *e;

    memset( snap, 0, sizeof(*snap) );
    memset( &info, 0, sizeof(info) );
    horizon_net_get_info( &info );

    e = &snap->ifaces[snap->count++];
    init_iface( e, LOOPBACK_INDEX, IF_TYPE_SOFTWARE_LOOPBACK, "lo", "lo" );
    e->oper_status = IfOperStatusUp;
    e->media_state = MediaConnectStateConnected;
    e->mtu = 65536;
    e->speed = 1000000000;
    e->addr = IPV4_ADDR( 127, 0, 0, 1 );
    e->mask = IPV4_ADDR( 255, 0, 0, 0 );

    e = &snap->ifaces[snap->count++];
    init_iface( e, CONSOLE_INDEX, MIB_IF_TYPE_ETHERNET, "eth0",
                info.wireless ? "Nintendo Switch 2 Wi-Fi" : "Nintendo Switch 2 network adapter" );
    e->phys.Length = 6;
    memcpy( e->phys.Address, info.mac, 6 );
    e->mtu = info.mtu ? info.mtu : 1500;
    e->dhcp = info.dhcp;
    if (info.addr)
    {
        e->addr = info.addr;
        e->mask = info.mask;
        e->gateway = info.gateway;
    }
    if (info.connected && info.addr)
    {
        e->oper_status = IfOperStatusUp;
        e->media_state = MediaConnectStateConnected;
        /* some applications check for link speed >= 1000000 (Wine's ndis.c) */
        e->speed = info.wireless ? 300000000 : 1000000000;
    }
    else
    {
        e->oper_status = IfOperStatusDown;
        e->media_state = MediaConnectStateDisconnected;
    }
}

static const struct iface *find_by_luid( const struct snapshot *snap, const NET_LUID *luid )
{
    UINT i;
    for (i = 0; i < snap->count; i++)
        if (snap->ifaces[i].luid.Value == luid->Value) return &snap->ifaces[i];
    return NULL;
}

static const struct iface *find_by_index( const struct snapshot *snap, UINT index )
{
    UINT i;
    for (i = 0; i < snap->count; i++)
        if (snap->ifaces[i].index == index) return &snap->ifaces[i];
    return NULL;
}

static void counted_string_init( IF_COUNTED_STRING *str, const char *value )
{
    UINT i, len = 0;

    memset( str, 0, sizeof(*str) );
    if (!value) return;
    while (value[len] && len < ARRAY_SIZE(str->String) - 1) len++;
    for (i = 0; i < len; i++) str->String[i] = (unsigned char)value[i];
    str->Length = len * sizeof(WCHAR);
}

/* ---- enumeration helper: Wine's semantics for count and STATUS_BUFFER_OVERFLOW ------------------ */

struct enum_ctx
{
    BYTE *data[4];
    UINT sizes[4];
    UINT_PTR count;
    UINT num;
};

static void enum_init( struct enum_ctx *ctx, void *key, UINT key_size, void *rw, UINT rw_size,
                       void *dyn, UINT dyn_size, void *stat, UINT stat_size, const UINT_PTR *count )
{
    ctx->data[0] = key;  ctx->sizes[0] = key_size;
    ctx->data[1] = rw;   ctx->sizes[1] = rw_size;
    ctx->data[2] = dyn;  ctx->sizes[2] = dyn_size;
    ctx->data[3] = stat; ctx->sizes[3] = stat_size;
    ctx->count = *count;
    ctx->num = 0;
}

/* one row; the parts the table has, each exactly its size (the dispatcher checked the sizes) */
static void enum_add( struct enum_ctx *ctx, const void *key, const void *rw, const void *dyn, const void *stat )
{
    const void *src[4] = { key, rw, dyn, stat };
    UINT i;

    if (ctx->num < ctx->count)
    {
        for (i = 0; i < 4; i++)
        {
            BYTE *dst;
            if (!ctx->data[i] || !ctx->sizes[i]) continue;
            dst = ctx->data[i] + (SIZE_T)ctx->num * ctx->sizes[i];
            if (src[i]) memcpy( dst, src[i], ctx->sizes[i] );
            else memset( dst, 0, ctx->sizes[i] );
        }
    }
    ctx->num++;
}

static NTSTATUS enum_done( const struct enum_ctx *ctx, UINT_PTR *count )
{
    BOOL want_data = ctx->sizes[0] || ctx->sizes[1] || ctx->sizes[2] || ctx->sizes[3];

    if (!want_data || ctx->num <= *count)
    {
        *count = ctx->num;
        return STATUS_SUCCESS;
    }
    return STATUS_BUFFER_OVERFLOW;
}

/* ---- NDIS -------------------------------------------------------------------------------------- */

static void ifinfo_fill( const struct iface *e, struct nsi_ndis_ifinfo_rw *rw, struct nsi_ndis_ifinfo_dynamic *dyn,
                         struct nsi_ndis_ifinfo_static *stat )
{
    memset( rw, 0, sizeof(*rw) );
    rw->admin_status = MIB_IF_ADMIN_STATUS_UP;
    counted_string_init( &rw->alias, e->alias );
    rw->phys_addr = e->phys;
    counted_string_init( &rw->name2, NULL );

    memset( dyn, 0, sizeof(*dyn) );
    dyn->oper_status = e->oper_status;
    dyn->media_conn_state = e->media_state;
    dyn->mtu = e->mtu;
    dyn->xmit_speed = dyn->rcv_speed = e->speed;

    memset( stat, 0, sizeof(*stat) );
    stat->if_index = e->index;
    counted_string_init( &stat->descr, e->descr );
    stat->type = e->type;
    stat->access_type = (e->type == IF_TYPE_SOFTWARE_LOOPBACK) ? NET_IF_ACCESS_LOOPBACK : NET_IF_ACCESS_BROADCAST;
    stat->conn_type = NET_IF_CONNECTION_DEDICATED;
    stat->if_guid = e->guid;
    stat->conn_present = e->type != IF_TYPE_SOFTWARE_LOOPBACK;
    stat->perm_phys_addr = e->phys;
    stat->flags.hw = e->type != IF_TYPE_SOFTWARE_LOOPBACK;
}

static NTSTATUS ifinfo_enumerate_all( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                                      void *dynamic_data, UINT dynamic_size,
                                      void *static_data, UINT static_size, UINT_PTR *count )
{
    struct nsi_ndis_ifinfo_rw rw;
    struct nsi_ndis_ifinfo_dynamic dyn;
    struct nsi_ndis_ifinfo_static stat;
    struct snapshot snap;
    struct enum_ctx ctx;
    UINT i;

    get_snapshot( &snap );
    enum_init( &ctx, key_data, key_size, rw_data, rw_size, dynamic_data, dynamic_size, static_data, static_size, count );
    for (i = 0; i < snap.count; i++)
    {
        ifinfo_fill( &snap.ifaces[i], &rw, &dyn, &stat );
        enum_add( &ctx, &snap.ifaces[i].luid, &rw, &dyn, &stat );
    }
    return enum_done( &ctx, count );
}

static NTSTATUS ifinfo_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                           void *dynamic_data, UINT dynamic_size,
                                           void *static_data, UINT static_size )
{
    struct nsi_ndis_ifinfo_rw rw;
    struct nsi_ndis_ifinfo_dynamic dyn;
    struct nsi_ndis_ifinfo_static stat;
    const struct iface *e;
    struct snapshot snap;
    NET_LUID luid;

    memcpy( &luid, key, sizeof(luid) );
    get_snapshot( &snap );
    if (!(e = find_by_luid( &snap, &luid ))) return STATUS_OBJECT_NAME_NOT_FOUND;
    ifinfo_fill( e, &rw, &dyn, &stat );
    if (rw_data) memcpy( rw_data, &rw, sizeof(rw) );
    if (dynamic_data) memcpy( dynamic_data, &dyn, sizeof(dyn) );
    if (static_data) memcpy( static_data, &stat, sizeof(stat) );
    return STATUS_SUCCESS;
}

/* any field of the three parts (Wine's ndis.c handles alias, if_index and if_guid only; the
 * dispatcher has checked offset + size against the part's size) */
static NTSTATUS ifinfo_get_parameter( const void *key, UINT key_size, UINT param_type,
                                      void *data, UINT data_size, UINT data_offset )
{
    struct nsi_ndis_ifinfo_rw rw;
    struct nsi_ndis_ifinfo_dynamic dyn;
    struct nsi_ndis_ifinfo_static stat;
    const struct iface *e;
    struct snapshot snap;
    const BYTE *src;
    NET_LUID luid;

    memcpy( &luid, key, sizeof(luid) );
    get_snapshot( &snap );
    if (!(e = find_by_luid( &snap, &luid ))) return STATUS_OBJECT_NAME_NOT_FOUND;
    ifinfo_fill( e, &rw, &dyn, &stat );
    switch (param_type)
    {
    case NSI_PARAM_TYPE_RW:      src = (const BYTE *)&rw; break;
    case NSI_PARAM_TYPE_DYNAMIC: src = (const BYTE *)&dyn; break;
    case NSI_PARAM_TYPE_STATIC:  src = (const BYTE *)&stat; break;
    default: return STATUS_INVALID_PARAMETER;
    }
    if (data_size) memcpy( data, src + data_offset, data_size );
    return STATUS_SUCCESS;
}

static NTSTATUS index_luid_get_parameter( const void *key, UINT key_size, UINT param_type,
                                          void *data, UINT data_size, UINT data_offset )
{
    const struct iface *e;
    struct snapshot snap;
    UINT index;

    if (param_type != NSI_PARAM_TYPE_STATIC || data_size != sizeof(NET_LUID) || data_offset != 0)
        return STATUS_INVALID_PARAMETER;
    memcpy( &index, key, sizeof(index) );
    get_snapshot( &snap );
    if (!(e = find_by_index( &snap, index ))) return STATUS_OBJECT_NAME_NOT_FOUND;
    memcpy( data, &e->luid, sizeof(e->luid) );
    return STATUS_SUCCESS;
}

/* ---- IPv4 / IPv6 ------------------------------------------------------------------------------- */

static UINT count_ipv4_routes( const struct snapshot *snap );
static UINT count_ipv4_addrs( const struct snapshot *snap );

static NTSTATUS ip_cmpt_get_all_parameters( BOOL v4, const void *key, struct nsi_ip_cmpt_rw *rw_data,
                                            struct nsi_ip_cmpt_dynamic *dynamic_data )
{
    struct nsi_ip_cmpt_rw rw;
    struct nsi_ip_cmpt_dynamic dyn;
    struct snapshot snap;
    UINT cmpt;

    memcpy( &cmpt, key, sizeof(cmpt) );
    if (cmpt != 1) return STATUS_NOT_SUPPORTED;

    get_snapshot( &snap );
    memset( &rw, 0, sizeof(rw) );
    memset( &dyn, 0, sizeof(dyn) );
    rw.not_forwarding = 1;  /* a console routes nothing */
    rw.default_ttl = 64;    /* the BSD stack's default (and Linux's, which Wine reports) */
    dyn.num_ifs = snap.count;
    if (v4)
    {
        dyn.num_routes = count_ipv4_routes( &snap );
        dyn.num_addrs = count_ipv4_addrs( &snap );
    }
    if (rw_data) *rw_data = rw;
    if (dynamic_data) *dynamic_data = dyn;
    return STATUS_SUCCESS;
}

static NTSTATUS ipv4_cmpt_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    return ip_cmpt_get_all_parameters( TRUE, key, rw_data, dynamic_data );
}

static NTSTATUS ipv6_cmpt_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    return ip_cmpt_get_all_parameters( FALSE, key, rw_data, dynamic_data );
}

/* The console's stack keeps no statistics anyone can read: zeros (Wine on non-Linux fails here,
 * which makes GetIpStatistics/GetIcmpStatistics fail; zeros are what an idle Windows reports). */
static NTSTATUS ip_icmpstats_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                                 void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    if (dynamic_data) memset( dynamic_data, 0, sizeof(struct nsi_ip_icmpstats_dynamic) );
    return STATUS_SUCCESS;
}

static NTSTATUS ip_ipstats_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                               void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    if (dynamic_data) memset( dynamic_data, 0, sizeof(struct nsi_ip_ipstats_dynamic) );
    if (static_data)
    {
        struct nsi_ip_ipstats_static stat;
        memset( &stat, 0, sizeof(stat) );
        stat.reasm_timeout = 60;
        memcpy( static_data, &stat, sizeof(stat) );
    }
    return STATUS_SUCCESS;
}

/* IPv4 interface table: interfaces with an IPv4 address (as Wine's ip.c, from getifaddrs) */
static void ipv4_interface_fill( const struct iface *e, struct nsi_ip_interface_rw *rw,
                                 struct nsi_ip_interface_dynamic *dyn, struct nsi_ip_interface_static *stat )
{
    const UINT base_reachable_time = 30000;  /* the usual default, ms */

    memset( rw, 0, sizeof(*rw) );
    rw->mtu = e->mtu;
    rw->site_prefix_len = 64;
    rw->base_reachable_time = base_reachable_time;
    rw->dad_transmits = (e->type == IF_TYPE_SOFTWARE_LOOPBACK) ? 0 : 3;
    rw->retransmit_time = 1000;
    rw->path_mtu_discovery_timeout = 600000;
    rw->link_local_address_behavior = LinkLocalDelayed;
    rw->link_local_address_timeout = 6500;

    memset( dyn, 0, sizeof(*dyn) );
    dyn->if_index = e->index;
    dyn->connected = (e->media_state == MediaConnectStateConnected);
    dyn->reachable_time = base_reachable_time;

    memset( stat, 0, sizeof(*stat) );
}

static NTSTATUS ipv4_interface_enumerate_all( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size,
                                              void *static_data, UINT static_size, UINT_PTR *count )
{
    struct nsi_ip_interface_key key;
    struct nsi_ip_interface_rw rw;
    struct nsi_ip_interface_dynamic dyn;
    struct nsi_ip_interface_static stat;
    struct snapshot snap;
    struct enum_ctx ctx;
    UINT i;

    get_snapshot( &snap );
    enum_init( &ctx, key_data, key_size, rw_data, rw_size, dynamic_data, dynamic_size, static_data, static_size, count );
    for (i = 0; i < snap.count; i++)
    {
        if (!snap.ifaces[i].addr) continue;
        key.luid = snap.ifaces[i].luid;
        ipv4_interface_fill( &snap.ifaces[i], &rw, &dyn, &stat );
        enum_add( &ctx, &key, &rw, &dyn, &stat );
    }
    return enum_done( &ctx, count );
}

static NTSTATUS ipv4_interface_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                                   void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    struct nsi_ip_interface_key ip_key;
    struct nsi_ip_interface_rw rw;
    struct nsi_ip_interface_dynamic dyn;
    struct nsi_ip_interface_static stat;
    const struct iface *e;
    struct snapshot snap;

    memcpy( &ip_key, key, sizeof(ip_key) );
    get_snapshot( &snap );
    if (!(e = find_by_luid( &snap, &ip_key.luid )) || !e->addr) return STATUS_NOT_FOUND;
    ipv4_interface_fill( e, &rw, &dyn, &stat );
    if (rw_data) memcpy( rw_data, &rw, sizeof(rw) );
    if (dynamic_data) memcpy( dynamic_data, &dyn, sizeof(dyn) );
    if (static_data) memcpy( static_data, &stat, sizeof(stat) );
    return STATUS_SUCCESS;
}

static void ipv4_unicast_fill( const struct iface *e, ULONG64 boot_time, struct nsi_ipv4_unicast_key *key,
                               struct nsi_ip_unicast_rw *rw, struct nsi_ip_unicast_dynamic *dyn,
                               struct nsi_ip_unicast_static *stat )
{
    memset( key, 0, sizeof(*key) );
    key->luid = e->luid;
    key->addr.WS_s_addr = e->addr;

    memset( rw, 0, sizeof(*rw) );
    rw->preferred_lifetime = 60000;
    rw->valid_lifetime = 60000;
    if (e->type == IF_TYPE_SOFTWARE_LOOPBACK || !e->dhcp)
    {
        rw->prefix_origin = IpPrefixOriginManual;
        rw->suffix_origin = IpSuffixOriginManual;
    }
    else
    {
        rw->prefix_origin = IpPrefixOriginDhcp;
        rw->suffix_origin = IpSuffixOriginDhcp;
    }
    rw->on_link_prefix = popcount32( e->mask );

    memset( dyn, 0, sizeof(*dyn) );
    dyn->scope_id = 0;
    dyn->dad_state = IpDadStatePreferred;

    memset( stat, 0, sizeof(*stat) );
    stat->creation_time = boot_time;
}

static UINT count_ipv4_addrs( const struct snapshot *snap )
{
    UINT i, n = 0;
    for (i = 0; i < snap->count; i++) if (snap->ifaces[i].addr) n++;
    return n;
}

static NTSTATUS ipv4_unicast_enumerate_all( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                                            void *dynamic_data, UINT dynamic_size,
                                            void *static_data, UINT static_size, UINT_PTR *count )
{
    struct nsi_ipv4_unicast_key key;
    struct nsi_ip_unicast_rw rw;
    struct nsi_ip_unicast_dynamic dyn;
    struct nsi_ip_unicast_static stat;
    ULONG64 boot_time = get_boot_time();
    struct snapshot snap;
    struct enum_ctx ctx;
    UINT i;

    get_snapshot( &snap );
    enum_init( &ctx, key_data, key_size, rw_data, rw_size, dynamic_data, dynamic_size, static_data, static_size, count );
    /* getifaddrs order on Linux: loopback first */
    for (i = 0; i < snap.count; i++)
    {
        if (!snap.ifaces[i].addr) continue;
        ipv4_unicast_fill( &snap.ifaces[i], boot_time, &key, &rw, &dyn, &stat );
        enum_add( &ctx, &key, &rw, &dyn, &stat );
    }
    return enum_done( &ctx, count );
}

static NTSTATUS ipv4_unicast_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                                 void *dynamic_data, UINT dynamic_size,
                                                 void *static_data, UINT static_size )
{
    struct nsi_ipv4_unicast_key in, out;
    struct nsi_ip_unicast_rw rw;
    struct nsi_ip_unicast_dynamic dyn;
    struct nsi_ip_unicast_static stat;
    const struct iface *e;
    struct snapshot snap;

    memcpy( &in, key, sizeof(in) );
    get_snapshot( &snap );
    if (!(e = find_by_luid( &snap, &in.luid )) || !e->addr || e->addr != in.addr.WS_s_addr) return STATUS_NOT_FOUND;
    ipv4_unicast_fill( e, get_boot_time(), &out, &rw, &dyn, &stat );
    if (rw_data) memcpy( rw_data, &rw, sizeof(rw) );
    if (dynamic_data) memcpy( dynamic_data, &dyn, sizeof(dyn) );
    if (static_data) memcpy( static_data, &stat, sizeof(stat) );
    return STATUS_SUCCESS;
}

/* IPv4 routes, as Wine's ip.c reports them on Linux: the two loopback routes it adds, then the
 * kernel's (the subnet on the interface, the default route through the gateway). */
struct ipv4_route
{
    const struct iface *e;
    UINT prefix, prefix_len, next_hop, metric, protocol;
    BYTE loopback;
};

static UINT get_ipv4_routes( const struct snapshot *snap, struct ipv4_route *routes, UINT max )
{
    UINT i, n = 0;

    for (i = 0; i < snap->count; i++)
    {
        const struct iface *e = &snap->ifaces[i];

        if (e->type == IF_TYPE_SOFTWARE_LOOPBACK)
        {
            if (n + 2 > max) break;
            routes[n].e = e;
            routes[n].prefix = IPV4_ADDR( 127, 0, 0, 0 );
            routes[n].prefix_len = 8;
            routes[n].next_hop = 0;
            routes[n].metric = ~0u;
            routes[n].protocol = MIB_IPPROTO_LOCAL;
            routes[n].loopback = 1;
            n++;
            routes[n] = routes[n - 1];
            routes[n].prefix = IPV4_ADDR( 127, 0, 0, 1 );
            routes[n].prefix_len = 32;
            n++;
            continue;
        }
        if (!e->addr || e->oper_status != IfOperStatusUp) continue;
        if (e->mask && n < max)
        {
            routes[n].e = e;
            routes[n].prefix = e->addr & e->mask;
            routes[n].prefix_len = popcount32( e->mask );
            routes[n].next_hop = 0;
            routes[n].metric = 0;
            routes[n].protocol = MIB_IPPROTO_LOCAL;
            routes[n].loopback = routes[n].prefix_len == 32;
            n++;
        }
        if (e->gateway && n < max)
        {
            routes[n].e = e;
            routes[n].prefix = 0;
            routes[n].prefix_len = 0;
            routes[n].next_hop = e->gateway;
            routes[n].metric = 0;
            routes[n].protocol = MIB_IPPROTO_NETMGMT;
            routes[n].loopback = 0;
            n++;
        }
    }
    return n;
}

static UINT count_ipv4_routes( const struct snapshot *snap )
{
    struct ipv4_route routes[2 * MAX_IFACES + 2];
    return get_ipv4_routes( snap, routes, ARRAY_SIZE(routes) );
}

static NTSTATUS ipv4_forward_enumerate_all( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                                            void *dynamic_data, UINT dynamic_size,
                                            void *static_data, UINT static_size, UINT_PTR *count )
{
    struct ipv4_route routes[2 * MAX_IFACES + 2];
    struct nsi_ipv4_forward_key key;
    struct nsi_ip_forward_rw rw;
    struct nsi_ipv4_forward_dynamic dyn;
    struct nsi_ip_forward_static stat;
    struct snapshot snap;
    struct enum_ctx ctx;
    UINT i, n;

    get_snapshot( &snap );
    n = get_ipv4_routes( &snap, routes, ARRAY_SIZE(routes) );
    enum_init( &ctx, key_data, key_size, rw_data, rw_size, dynamic_data, dynamic_size, static_data, static_size, count );
    for (i = 0; i < n; i++)
    {
        memset( &key, 0, sizeof(key) );
        key.prefix.WS_s_addr = routes[i].prefix;
        key.prefix_len = routes[i].prefix_len;
        key.luid = routes[i].e->luid;
        key.luid2 = routes[i].e->luid;
        key.next_hop.WS_s_addr = routes[i].next_hop;

        memset( &rw, 0, sizeof(rw) );
        rw.valid_lifetime = ~0u;
        rw.preferred_lifetime = ~0u;
        rw.metric = routes[i].metric;
        rw.protocol = routes[i].protocol;
        rw.loopback = routes[i].loopback;
        rw.autoconf = 1;
        rw.immortal = 1;

        memset( &dyn, 0, sizeof(dyn) );

        memset( &stat, 0, sizeof(stat) );
        stat.origin = NlroManual;
        stat.if_index = routes[i].e->index;

        enum_add( &ctx, &key, &rw, &dyn, &stat );
    }
    return enum_done( &ctx, count );
}

/* Tables with no rows: the console has no IPv6, no ARP cache anyone can read, and its sockets live in
 * libnx's BSD service, not in a kernel table. */
static NTSTATUS empty_enumerate_all( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                                     void *dynamic_data, UINT dynamic_size,
                                     void *static_data, UINT static_size, UINT_PTR *count )
{
    *count = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS not_found_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    return STATUS_NOT_FOUND;
}

/* ---- TCP / UDP --------------------------------------------------------------------------------- */

static NTSTATUS tcp_stats_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    if (dynamic_data) memset( dynamic_data, 0, sizeof(struct nsi_tcp_stats_dynamic) );
    if (static_data)
    {
        struct nsi_tcp_stats_static stat;
        memset( &stat, 0, sizeof(stat) );
        stat.rto_algo = MIB_TCP_RTO_VANJ;
        stat.rto_min = 200;
        stat.rto_max = 120000;
        stat.max_conns = ~0u;
        memcpy( static_data, &stat, sizeof(stat) );
    }
    return STATUS_SUCCESS;
}

static NTSTATUS udp_stats_get_all_parameters( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                              void *dynamic_data, UINT dynamic_size, void *static_data, UINT static_size )
{
    if (dynamic_data) memset( dynamic_data, 0, sizeof(struct nsi_udp_stats_dynamic) );
    return STATUS_SUCCESS;
}

/* ---- the tables (sizes as Wine's nsiproxy.sys) ------------------------------------------------- */

struct module_table
{
    UINT table;
    UINT sizes[4];
    NTSTATUS (*enumerate_all)( void *key_data, UINT key_size, void *rw_data, UINT rw_size,
                               void *dynamic_data, UINT dynamic_size,
                               void *static_data, UINT static_size, UINT_PTR *count );
    NTSTATUS (*get_all_parameters)( const void *key, UINT key_size, void *rw_data, UINT rw_size,
                                    void *dynamic_data, UINT dynamic_size,
                                    void *static_data, UINT static_size );
    NTSTATUS (*get_parameter)( const void *key, UINT key_size, UINT param_type,
                               void *data, UINT data_size, UINT data_offset );
};

struct module
{
    const NPI_MODULEID *module;
    const struct module_table *tables;
};

static const struct module_table ndis_tables[] =
{
    {
        NSI_NDIS_IFINFO_TABLE,
        { sizeof(NET_LUID), sizeof(struct nsi_ndis_ifinfo_rw),
          sizeof(struct nsi_ndis_ifinfo_dynamic), sizeof(struct nsi_ndis_ifinfo_static) },
        ifinfo_enumerate_all, ifinfo_get_all_parameters, ifinfo_get_parameter
    },
    {
        NSI_NDIS_INDEX_LUID_TABLE,
        { sizeof(UINT), 0, 0, sizeof(NET_LUID) },
        NULL, NULL, index_luid_get_parameter
    },
    { ~0u }
};

static const struct module_table ipv4_tables[] =
{
    {
        NSI_IP_COMPARTMENT_TABLE,
        { sizeof(UINT), sizeof(struct nsi_ip_cmpt_rw), sizeof(struct nsi_ip_cmpt_dynamic), 0 },
        NULL, ipv4_cmpt_get_all_parameters
    },
    {
        NSI_IP_ICMPSTATS_TABLE,
        { 0, 0, sizeof(struct nsi_ip_icmpstats_dynamic), 0 },
        NULL, ip_icmpstats_get_all_parameters
    },
    {
        NSI_IP_IPSTATS_TABLE,
        { 0, 0, sizeof(struct nsi_ip_ipstats_dynamic), sizeof(struct nsi_ip_ipstats_static) },
        NULL, ip_ipstats_get_all_parameters
    },
    {
        NSI_IP_INTERFACE_TABLE,
        { sizeof(struct nsi_ip_interface_key), sizeof(struct nsi_ip_interface_rw),
          sizeof(struct nsi_ip_interface_dynamic), sizeof(struct nsi_ip_interface_static) },
        ipv4_interface_enumerate_all, ipv4_interface_get_all_parameters
    },
    {
        NSI_IP_UNICAST_TABLE,
        { sizeof(struct nsi_ipv4_unicast_key), sizeof(struct nsi_ip_unicast_rw),
          sizeof(struct nsi_ip_unicast_dynamic), sizeof(struct nsi_ip_unicast_static) },
        ipv4_unicast_enumerate_all, ipv4_unicast_get_all_parameters
    },
    {
        NSI_IP_NEIGHBOUR_TABLE,
        { sizeof(struct nsi_ipv4_neighbour_key), sizeof(struct nsi_ip_neighbour_rw),
          sizeof(struct nsi_ip_neighbour_dynamic), 0 },
        empty_enumerate_all
    },
    {
        NSI_IP_FORWARD_TABLE,
        { sizeof(struct nsi_ipv4_forward_key), sizeof(struct nsi_ip_forward_rw),
          sizeof(struct nsi_ipv4_forward_dynamic), sizeof(struct nsi_ip_forward_static) },
        ipv4_forward_enumerate_all
    },
    { ~0u }
};

static const struct module_table ipv6_tables[] =
{
    {
        NSI_IP_COMPARTMENT_TABLE,
        { sizeof(UINT), sizeof(struct nsi_ip_cmpt_rw), sizeof(struct nsi_ip_cmpt_dynamic), 0 },
        NULL, ipv6_cmpt_get_all_parameters
    },
    {
        NSI_IP_ICMPSTATS_TABLE,
        { 0, 0, sizeof(struct nsi_ip_icmpstats_dynamic), 0 },
        NULL, ip_icmpstats_get_all_parameters
    },
    {
        NSI_IP_IPSTATS_TABLE,
        { 0, 0, sizeof(struct nsi_ip_ipstats_dynamic), sizeof(struct nsi_ip_ipstats_static) },
        NULL, ip_ipstats_get_all_parameters
    },
    {
        NSI_IP_INTERFACE_TABLE,
        { sizeof(struct nsi_ip_interface_key), sizeof(struct nsi_ip_interface_rw),
          sizeof(struct nsi_ip_interface_dynamic), sizeof(struct nsi_ip_interface_static) },
        empty_enumerate_all, not_found_get_all_parameters
    },
    {
        NSI_IP_UNICAST_TABLE,
        { sizeof(struct nsi_ipv6_unicast_key), sizeof(struct nsi_ip_unicast_rw),
          sizeof(struct nsi_ip_unicast_dynamic), sizeof(struct nsi_ip_unicast_static) },
        empty_enumerate_all, not_found_get_all_parameters
    },
    {
        NSI_IP_NEIGHBOUR_TABLE,
        { sizeof(struct nsi_ipv6_neighbour_key), sizeof(struct nsi_ip_neighbour_rw),
          sizeof(struct nsi_ip_neighbour_dynamic), 0 },
        empty_enumerate_all
    },
    {
        NSI_IP_FORWARD_TABLE,
        { sizeof(struct nsi_ipv6_forward_key), sizeof(struct nsi_ip_forward_rw),
          sizeof(struct nsi_ipv6_forward_dynamic), sizeof(struct nsi_ip_forward_static) },
        empty_enumerate_all
    },
    { ~0u }
};

static const struct module_table tcp_tables[] =
{
    {
        NSI_TCP_STATS_TABLE,
        { sizeof(USHORT), 0, sizeof(struct nsi_tcp_stats_dynamic), sizeof(struct nsi_tcp_stats_static) },
        NULL, tcp_stats_get_all_parameters
    },
    {
        NSI_TCP_ALL_TABLE,
        { sizeof(struct nsi_tcp_conn_key), 0, sizeof(struct nsi_tcp_conn_dynamic), sizeof(struct nsi_tcp_conn_static) },
        empty_enumerate_all
    },
    {
        NSI_TCP_ESTAB_TABLE,
        { sizeof(struct nsi_tcp_conn_key), 0, sizeof(struct nsi_tcp_conn_dynamic), sizeof(struct nsi_tcp_conn_static) },
        empty_enumerate_all
    },
    {
        NSI_TCP_LISTEN_TABLE,
        { sizeof(struct nsi_tcp_conn_key), 0, sizeof(struct nsi_tcp_conn_dynamic), sizeof(struct nsi_tcp_conn_static) },
        empty_enumerate_all
    },
    { ~0u }
};

static const struct module_table udp_tables[] =
{
    {
        NSI_UDP_STATS_TABLE,
        { sizeof(USHORT), 0, sizeof(struct nsi_udp_stats_dynamic), 0 },
        NULL, udp_stats_get_all_parameters
    },
    {
        NSI_UDP_ENDPOINT_TABLE,
        { sizeof(struct nsi_udp_endpoint_key), 0, 0, sizeof(struct nsi_udp_endpoint_static) },
        empty_enumerate_all
    },
    { ~0u }
};

static const struct module modules[] =
{
    { &hz_ndis_moduleid, ndis_tables },
    { &hz_ipv4_moduleid, ipv4_tables },
    { &hz_ipv6_moduleid, ipv6_tables },
    { &hz_tcp_moduleid,  tcp_tables },
    { &hz_udp_moduleid,  udp_tables },
};

static const struct module_table *get_module_table( const NPI_MODULEID *id, UINT_PTR table )
{
    const struct module_table *entry;
    NPI_MODULEID copy;
    UINT i;

    if (!id) return NULL;
    memcpy( &copy, id, sizeof(copy) );
    for (i = 0; i < ARRAY_SIZE(modules); i++)
        if (NmrIsEqualNpiModuleId( modules[i].module, &copy ))
            for (entry = modules[i].tables; entry->table != ~0u; entry++)
                if (entry->table == table) return entry;
    return NULL;
}

/* ---- the dispatcher: Wine's nsi.c, plus the pointer checks a fault-free process needs ----------- */

static NTSTATUS nsi_enumerate_all_ex( struct nsi_enumerate_all_ex *params )
{
    const struct module_table *entry;
    UINT sizes[4];
    void *data[4];
    int i;

    if (!params) return STATUS_INVALID_PARAMETER;
    if (!(entry = get_module_table( params->module, params->table )) || !entry->enumerate_all)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    sizes[0] = params->key_size;     data[0] = params->key_data;
    sizes[1] = params->rw_size;      data[1] = params->rw_data;
    sizes[2] = params->dynamic_size; data[2] = params->dynamic_data;
    sizes[3] = params->static_size;  data[3] = params->static_data;
    for (i = 0; i < ARRAY_SIZE(sizes); i++)
    {
        if (!sizes[i]) data[i] = NULL;
        else if (sizes[i] != entry->sizes[i]) return STATUS_INVALID_PARAMETER;
        /* a row count with no buffer to put the rows in */
        else if (!data[i] && params->count) return STATUS_INVALID_PARAMETER;
    }

    return entry->enumerate_all( data[0], sizes[0], data[1], sizes[1], data[2], sizes[2], data[3], sizes[3],
                                 &params->count );
}

static NTSTATUS nsi_get_all_parameters_ex( struct nsi_get_all_parameters_ex *params )
{
    const struct module_table *entry;
    void *rw, *dyn, *stat;

    if (!params) return STATUS_INVALID_PARAMETER;
    if (!(entry = get_module_table( params->module, params->table )) || !entry->get_all_parameters)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    if (params->key_size != entry->sizes[0]) return STATUS_INVALID_PARAMETER;
    if (params->key_size && !params->key) return STATUS_INVALID_PARAMETER;
    rw = params->rw_data;
    dyn = params->dynamic_data;
    stat = params->static_data;
    if (!params->rw_size) rw = NULL;
    else if (params->rw_size != entry->sizes[1] || !rw) return STATUS_INVALID_PARAMETER;
    if (!params->dynamic_size) dyn = NULL;
    else if (params->dynamic_size != entry->sizes[2] || !dyn) return STATUS_INVALID_PARAMETER;
    if (!params->static_size) stat = NULL;
    else if (params->static_size != entry->sizes[3] || !stat) return STATUS_INVALID_PARAMETER;

    return entry->get_all_parameters( params->key, params->key_size, rw, params->rw_size,
                                      dyn, params->dynamic_size, stat, params->static_size );
}

static NTSTATUS nsi_get_parameter_ex( struct nsi_get_parameter_ex *params )
{
    const struct module_table *entry;

    if (!params) return STATUS_INVALID_PARAMETER;
    if (!(entry = get_module_table( params->module, params->table )) || !entry->get_parameter)
    {
        WARN( "table not found\n" );
        return STATUS_INVALID_PARAMETER;
    }

    if (params->param_type > 2) return STATUS_INVALID_PARAMETER;
    if (params->key_size != entry->sizes[0]) return STATUS_INVALID_PARAMETER;
    if (params->key_size && !params->key) return STATUS_INVALID_PARAMETER;
    /* 64-bit sum: offset + size must not wrap around */
    if ((ULONGLONG)params->data_offset + params->data_size > entry->sizes[params->param_type + 1])
        return STATUS_INVALID_PARAMETER;
    if (params->data_size && !params->data) return STATUS_INVALID_PARAMETER;
    return entry->get_parameter( params->key, params->key_size, params->param_type,
                                 params->data, params->data_size, params->data_offset );
}

static NTSTATUS unix_nsi_enumerate_all_ex( void *args )
{
    return nsi_enumerate_all_ex( args );
}

static NTSTATUS unix_nsi_get_all_parameters_ex( void *args )
{
    return nsi_get_all_parameters_ex( args );
}

static NTSTATUS unix_nsi_get_parameter_ex( void *args )
{
    return nsi_get_parameter_ex( args );
}

/* ICMP echo needs raw sockets, which libnx's BSD service does not give an application */
static NTSTATUS icmp_get_reply( void *args )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS icmp_listen( void *args )
{
    return STATUS_NOT_SUPPORTED;
}

static NTSTATUS icmp_send_echo( void *args )
{
    return STATUS_NOT_SUPPORTED;
}

/* no netlink: nothing to wait on (Wine's nsi.c returns the same without rtnetlink) */
static NTSTATUS unix_nsi_get_notification( void *args )
{
    return STATUS_NOT_IMPLEMENTED;
}

/* the order of nsiproxy.sys's enum unix_calls (device.c) */
const unixlib_entry_t __wine_unix_call_funcs[] =
{
    icmp_get_reply,
    icmp_listen,
    icmp_send_echo,
    unix_nsi_enumerate_all_ex,
    unix_nsi_get_all_parameters_ex,
    unix_nsi_get_parameter_ex,
    unix_nsi_get_notification,
};

/* ---- WoW64: nsiproxy.sys itself is never 32-bit, but on Horizon a 32-bit nsi.dll calls this unixlib
 * directly (patch 0041), with 32-bit pointers in the parameter structs. The table rows themselves
 * have the same layout in both (they cross the ioctl unchanged in Wine). */

typedef ULONG PTR32;

struct nsi_enumerate_all_ex32
{
    PTR32 unknown[2];
    PTR32 module;
    ULONG table;
    UINT first_arg;
    UINT second_arg;
    PTR32 key_data;
    UINT key_size;
    PTR32 rw_data;
    UINT rw_size;
    PTR32 dynamic_data;
    UINT dynamic_size;
    PTR32 static_data;
    UINT static_size;
    ULONG count;
};

struct nsi_get_all_parameters_ex32
{
    PTR32 unknown[2];
    PTR32 module;
    ULONG table;
    UINT first_arg;
    UINT unknown2;
    PTR32 key;
    UINT key_size;
    PTR32 rw_data;
    UINT rw_size;
    PTR32 dynamic_data;
    UINT dynamic_size;
    PTR32 static_data;
    UINT static_size;
};

struct nsi_get_parameter_ex32
{
    PTR32 unknown[2];
    PTR32 module;
    ULONG table;
    UINT first_arg;
    UINT unknown2;
    PTR32 key;
    UINT key_size;
    ULONG param_type;
    PTR32 data;
    UINT data_size;
    UINT data_offset;
};

static NTSTATUS wow64_nsi_enumerate_all_ex( void *args )
{
    struct nsi_enumerate_all_ex32 *params32 = args;
    struct nsi_enumerate_all_ex params;
    NTSTATUS status;

    if (!params32) return STATUS_INVALID_PARAMETER;
    params.unknown[0] = params.unknown[1] = NULL;
    params.module = ULongToPtr( params32->module );
    params.table = params32->table;
    params.first_arg = params32->first_arg;
    params.second_arg = params32->second_arg;
    params.key_data = ULongToPtr( params32->key_data );
    params.key_size = params32->key_size;
    params.rw_data = ULongToPtr( params32->rw_data );
    params.rw_size = params32->rw_size;
    params.dynamic_data = ULongToPtr( params32->dynamic_data );
    params.dynamic_size = params32->dynamic_size;
    params.static_data = ULongToPtr( params32->static_data );
    params.static_size = params32->static_size;
    params.count = params32->count;
    status = nsi_enumerate_all_ex( &params );
    params32->count = params.count;
    return status;
}

static NTSTATUS wow64_nsi_get_all_parameters_ex( void *args )
{
    const struct nsi_get_all_parameters_ex32 *params32 = args;
    struct nsi_get_all_parameters_ex params;

    if (!params32) return STATUS_INVALID_PARAMETER;
    params.unknown[0] = params.unknown[1] = NULL;
    params.module = ULongToPtr( params32->module );
    params.table = params32->table;
    params.first_arg = params32->first_arg;
    params.unknown2 = params32->unknown2;
    params.key = ULongToPtr( params32->key );
    params.key_size = params32->key_size;
    params.rw_data = ULongToPtr( params32->rw_data );
    params.rw_size = params32->rw_size;
    params.dynamic_data = ULongToPtr( params32->dynamic_data );
    params.dynamic_size = params32->dynamic_size;
    params.static_data = ULongToPtr( params32->static_data );
    params.static_size = params32->static_size;
    return nsi_get_all_parameters_ex( &params );
}

static NTSTATUS wow64_nsi_get_parameter_ex( void *args )
{
    const struct nsi_get_parameter_ex32 *params32 = args;
    struct nsi_get_parameter_ex params;

    if (!params32) return STATUS_INVALID_PARAMETER;
    params.unknown[0] = params.unknown[1] = NULL;
    params.module = ULongToPtr( params32->module );
    params.table = params32->table;
    params.first_arg = params32->first_arg;
    params.unknown2 = params32->unknown2;
    params.key = ULongToPtr( params32->key );
    params.key_size = params32->key_size;
    params.param_type = params32->param_type;
    params.data = ULongToPtr( params32->data );
    params.data_size = params32->data_size;
    params.data_offset = params32->data_offset;
    return nsi_get_parameter_ex( &params );
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    icmp_get_reply,
    icmp_listen,
    icmp_send_echo,
    wow64_nsi_enumerate_all_ex,
    wow64_nsi_get_all_parameters_ex,
    wow64_nsi_get_parameter_ex,
    unix_nsi_get_notification,
};

C_ASSERT( ARRAY_SIZE(__wine_unix_call_funcs) == ARRAY_SIZE(__wine_unix_call_wow64_funcs) );
