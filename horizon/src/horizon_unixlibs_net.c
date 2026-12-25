/* horizon_unixlibs_net.c: the network unixlibs linked into the NRO (dnsapi, nsiproxy.sys) and what
 * they ask of the console (horizon/net/horizon_net.h).
 *
 * - Registration: Wine finds a unixlib by basename (hz_dl_register), as nro_main.c does for ws2_32.
 *   The tables are the modules' __wine_unix_call_funcs / __wine_unix_call_wow64_funcs renamed by
 *   objcopy in stage nro (one NRO, one global name each). dnsapi.dll loads "dnsapi.so" itself; nobody
 *   loads nsiproxy.sys (no winedevice.exe in one process), so nsi.dll loads "nsiproxy.so" by name
 *   (patch 0041) and calls it directly, 32-bit nsi.dll through the wow64 table.
 * - The network: nifm (address, mask, gateway, DNS, link state, MTU) and set:cal (Wi-Fi MAC). The
 *   console has one interface, Wi-Fi or the dock's LAN, both seen through nifm.
 *
 * Compiled WITHOUT -include horizon.h (stage horizon): libnx names directly. No fault handling on
 * Horizon: every service result is checked, every output is filled before it is returned. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <switch.h>
#include <hzposix.h>
#include "../net/horizon_net.h"

/* dnsapi/unixlib (horizon/net/dnsapi_unix.c) and nsiproxy.sys/unixlib (nsiproxy_unix.c), renamed in stage nro */
extern const void *dnsapi_unix_call_funcs[], *dnsapi_unix_call_wow64_funcs[];
extern const void *nsiproxy_unix_call_funcs[], *nsiproxy_unix_call_wow64_funcs[];

static const hz_dl_sym dnsapi_syms[] = { { "__wine_unix_call_funcs", (void *)dnsapi_unix_call_funcs },
                                         { "__wine_unix_call_wow64_funcs", (void *)dnsapi_unix_call_wow64_funcs }, { NULL, NULL } };
static const hz_dl_sym nsiproxy_syms[] = { { "__wine_unix_call_funcs", (void *)nsiproxy_unix_call_funcs },
                                           { "__wine_unix_call_wow64_funcs", (void *)nsiproxy_unix_call_wow64_funcs }, { NULL, NULL } };

int horizon_register_net_unixlibs( void )
{
    if (hz_dl_register( "dnsapi.so", dnsapi_syms ) || hz_dl_register( "nsiproxy.so", nsiproxy_syms ))
    {
        fprintf( stderr, "horizon net: hz_dl_register dnsapi/nsiproxy failed\n" );
        return -1;
    }
    return 0;
}

#define CACHE_MS 2000  /* how long a nifm snapshot is reused */

static pthread_mutex_t net_lock = PTHREAD_MUTEX_INITIALIZER;
static struct horizon_net_info cached;   /* net_lock */
static unsigned long long cached_at;     /* net_lock, 0 = never */
static int nifm_ready;                   /* net_lock */
static int mac_done;                     /* net_lock */
static unsigned char mac[6];             /* net_lock */
static int mac_real;                     /* net_lock */

static unsigned long long now_ms( void )
{
    struct timespec ts;
    if (clock_gettime( CLOCK_MONOTONIC, &ts )) return 1;
    return (unsigned long long)ts.tv_sec * 1000 + (unsigned long long)ts.tv_nsec / 1000000 + 1;
}

static int parse_mac( const char *str, unsigned char out[6] )
{
    unsigned int b[6], i;
    char end;

    if (sscanf( str, "%2x:%2x:%2x:%2x:%2x:%2x%c", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &end ) != 6) return 0;
    for (i = 0; i < 6; i++) out[i] = b[i];
    return 1;
}

/* The MAC, once. set:cal holds the Wi-Fi MAC the console was calibrated with (the dock's LAN adapter
 * has its own, which no service reports; Windows would show that one when docked). Without access to
 * set:cal, a fixed locally administered address: stable across boots, so whatever a game derives from
 * it stays the same. HORIZON_NET_MAC=xx:xx:xx:xx:xx:xx sets one, HORIZON_NET_MAC=fake skips set:cal. */
static void get_mac( void )
{
    static const unsigned char fake[6] = { 0x02, 0x48, 0x5a, 0x00, 0x00, 0x01 };  /* 02:'H':'Z':... */
    const char *env = getenv( "HORIZON_NET_MAC" );
    SetCalMacAddress addr;
    Result rc;

    mac_done = 1;
    memcpy( mac, fake, sizeof(mac) );
    mac_real = 0;
    if (env && *env)
    {
        if (parse_mac( env, mac )) mac_real = 1;
        else memcpy( mac, fake, sizeof(mac) );
        return;
    }
    if (R_FAILED( rc = setcalInitialize() ))
    {
        fprintf( stderr, "horizon net: set:cal unavailable (%#x), fixed MAC\n", rc );
        return;
    }
    memset( &addr, 0, sizeof(addr) );
    rc = setcalGetWirelessLanMacAddress( &addr );
    setcalExit();
    if (R_FAILED( rc ))
    {
        fprintf( stderr, "horizon net: setcalGetWirelessLanMacAddress failed (%#x), fixed MAC\n", rc );
        return;
    }
    /* an all-zero or multicast answer is no address */
    if (!(addr.addr[0] | addr.addr[1] | addr.addr[2] | addr.addr[3] | addr.addr[4] | addr.addr[5]) || (addr.addr[0] & 1))
        return;
    memcpy( mac, addr.addr, sizeof(mac) );
    mac_real = 1;
}

static void refresh( struct horizon_net_info *info )
{
    u32 addr = 0, mask = 0, gw = 0, dns1 = 0, dns2 = 0, strength = 0;
    NifmInternetConnectionType type = 0;
    NifmInternetConnectionStatus status = 0;
    NifmNetworkProfileData *profile;
    Result rc;

    memset( info, 0, sizeof(*info) );
    info->mtu = 1500;

    if (!nifm_ready)
    {
        if (R_FAILED( rc = nifmInitialize( NifmServiceType_User ) ))
        {
            fprintf( stderr, "horizon net: nifmInitialize failed (%#x)\n", rc );
            return;
        }
        nifm_ready = 1;
    }

    if (R_SUCCEEDED( nifmGetCurrentIpConfigInfo( &addr, &mask, &gw, &dns1, &dns2 ) ))
    {
        info->valid = 1;
        info->addr = addr;
        info->mask = mask;
        info->gateway = gw;
        info->dns[0] = dns1;
        info->dns[1] = dns2;
    }
    /* fails while there is no connection at all: then down */
    if (R_SUCCEEDED( nifmGetInternetConnectionStatus( &type, &strength, &status ) ))
    {
        info->connected = 1;  /* a connection exists; status says whether the Internet test passed */
        info->wireless = (type == NifmInternetConnectionType_WiFi);
    }
    if (!info->addr) info->connected = 0;

    /* the profile is big (it holds the Wi-Fi passphrase too): heap, and wiped after use */
    if ((profile = calloc( 1, sizeof(*profile) )))
    {
        if (R_SUCCEEDED( nifmGetCurrentNetworkProfile( profile ) ))
        {
            if (profile->ip_setting_data.mtu >= 576) info->mtu = profile->ip_setting_data.mtu;
            info->dhcp = !!profile->ip_setting_data.ip_address_setting.is_automatic;
        }
        else info->dhcp = 1;
        memset( profile, 0, sizeof(*profile) );
        free( profile );
    }
    else info->dhcp = 1;
}

void horizon_net_get_info( struct horizon_net_info *info )
{
    unsigned long long now = now_ms();

    if (!info) return;
    pthread_mutex_lock( &net_lock );
    if (!mac_done) get_mac();
    if (!cached_at || now - cached_at >= CACHE_MS || now < cached_at)
    {
        refresh( &cached );
        cached_at = now;
    }
    memcpy( cached.mac, mac, sizeof(cached.mac) );
    cached.mac_real = mac_real;
    *info = cached;
    pthread_mutex_unlock( &net_lock );
}

void horizon_net_random( void *buf, size_t len )
{
    if (buf && len) randomGet( buf, len );
}
