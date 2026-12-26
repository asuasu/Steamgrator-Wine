/* Plain C types only: Wine's headers and switch.h both define Event, Mutex, ... and can't be mixed.
 * Every function always fills its whole output, even with no network. */
#ifndef HORIZON_NET_H
#define HORIZON_NET_H

#include <stddef.h>

struct horizon_net_info
{
    unsigned int  valid;       /* nifm answered GetCurrentIpConfigInfo */
    unsigned int  addr;        /* IPv4, network byte order; 0 = no address */
    unsigned int  mask;
    unsigned int  gateway;
    unsigned int  dns[2];
    unsigned int  dhcp;        /* from the profile's is_automatic */
    unsigned int  connected;
    unsigned int  wireless;
    unsigned int  mtu;         /* 1500 when the profile has none */
    unsigned char mac[6];      /* from set:cal, else a fixed locally administered one */
    unsigned int  mac_real;
};

/* cached briefly: nifm is an IPC round trip and iphlpapi asks many times per call */
void horizon_net_get_info( struct horizon_net_info *info );

/* cryptographically random, for DNS query ids */
void horizon_net_random( void *buf, size_t len );

#endif /* HORIZON_NET_H */
