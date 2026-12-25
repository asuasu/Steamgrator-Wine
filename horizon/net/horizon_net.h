/* horizon_net.h: the console's network as the unix sides of dnsapi and nsiproxy.sys see it
 * (horizon/net/dnsapi_unix.c, nsiproxy_unix.c).
 *
 * Implemented in horizon/src/horizon_unixlibs_net.c over libnx (nifm, set:cal, csrng). Plain C
 * types only: the unix sides are built with Wine's headers and the glue with switch.h, and the two
 * cannot be mixed in one file (both define Event, Mutex, ...). Every function always fills its whole
 * output, also when the console has no network or a service fails: never garbage, never a fault. */
#ifndef HORIZON_NET_H
#define HORIZON_NET_H

#include <stddef.h>

struct horizon_net_info
{
    unsigned int  valid;       /* nifm answered GetCurrentIpConfigInfo */
    unsigned int  addr;        /* IPv4, network byte order (struct in_addr); 0 = no address */
    unsigned int  mask;
    unsigned int  gateway;
    unsigned int  dns[2];      /* 0 = none */
    unsigned int  dhcp;        /* address set automatically (profile's ip_address_setting.is_automatic) */
    unsigned int  connected;   /* nifm reports the connection up */
    unsigned int  wireless;    /* Wi-Fi (else Ethernet or unknown) */
    unsigned int  mtu;         /* from the current network profile, 1500 when it has none */
    unsigned char mac[6];      /* the Wi-Fi MAC from set:cal, else a fixed locally administered one */
    unsigned int  mac_real;
};

/* A snapshot, cached for a short while (nifm is an IPC round trip and iphlpapi asks many times per call). */
void horizon_net_get_info( struct horizon_net_info *info );

/* Cryptographically random bytes (DNS query ids). */
void horizon_net_random( void *buf, size_t len );

#endif /* HORIZON_NET_H */
