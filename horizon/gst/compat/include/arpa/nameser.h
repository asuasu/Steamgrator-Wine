/* Minimal <arpa/nameser.h> for the Horizon GStreamer build (gst/compat): newlib and libounce have
 * none, and GLib's GIO wants the DNS constants for its resolver. There is no DNS resolver here
 * (res_query fails, gst/compat/resolv.c); GStreamer only reads local files. Values are the RFC/BIND
 * ones. */
#ifndef HZ_COMPAT_ARPA_NAMESER_H
#define HZ_COMPAT_ARPA_NAMESER_H

#include <stdint.h>
#include <sys/types.h>

#define NS_PACKETSZ  512
#define NS_MAXDNAME  1025
#define NS_MAXCDNAME 255
#define NS_HFIXEDSZ  12
#define NS_QFIXEDSZ  4
#define NS_RRFIXEDSZ 10
#define NS_INT32SZ   4
#define NS_INT16SZ   2
#define PACKETSZ  NS_PACKETSZ
#define MAXDNAME  NS_MAXDNAME
#define MAXCDNAME NS_MAXCDNAME
#define HFIXEDSZ  NS_HFIXEDSZ
#define QFIXEDSZ  NS_QFIXEDSZ
#define RRFIXEDSZ NS_RRFIXEDSZ
#define INT32SZ   NS_INT32SZ
#define INT16SZ   NS_INT16SZ

typedef enum __ns_class { ns_c_invalid = 0, ns_c_in = 1, ns_c_any = 255 } ns_class;
#define C_IN  ns_c_in
#define C_ANY ns_c_any

typedef enum __ns_type
{
    ns_t_invalid = 0, ns_t_a = 1, ns_t_ns = 2, ns_t_cname = 5, ns_t_soa = 6, ns_t_ptr = 12,
    ns_t_mx = 15, ns_t_txt = 16, ns_t_aaaa = 28, ns_t_srv = 33, ns_t_any = 255,
} ns_type;
#define T_A     ns_t_a
#define T_NS    ns_t_ns
#define T_CNAME ns_t_cname
#define T_SOA   ns_t_soa
#define T_PTR   ns_t_ptr
#define T_MX    ns_t_mx
#define T_TXT   ns_t_txt
#define T_AAAA  ns_t_aaaa
#define T_SRV   ns_t_srv
#define T_ANY   ns_t_any

typedef enum __ns_rcode { ns_r_noerror = 0, ns_r_formerr = 1, ns_r_servfail = 2, ns_r_nxdomain = 3 } ns_rcode;
#define NOERROR  ns_r_noerror
#define FORMERR  ns_r_formerr
#define SERVFAIL ns_r_servfail
#define NXDOMAIN ns_r_nxdomain

typedef struct
{
    unsigned id :16;
    unsigned rd :1, tc :1, aa :1, opcode :4, qr :1;
    unsigned rcode :4, cd :1, ad :1, unused :1, ra :1;
    unsigned qdcount :16, ancount :16, nscount :16, arcount :16;
} HEADER;

#define NS_GET16(s, cp) do { const unsigned char *t_cp = (const unsigned char *)(cp); \
    (s) = ((uint16_t)t_cp[0] << 8) | (uint16_t)t_cp[1]; (cp) += NS_INT16SZ; } while (0)
#define NS_GET32(l, cp) do { const unsigned char *t_cp = (const unsigned char *)(cp); \
    (l) = ((uint32_t)t_cp[0] << 24) | ((uint32_t)t_cp[1] << 16) | ((uint32_t)t_cp[2] << 8) | (uint32_t)t_cp[3]; \
    (cp) += NS_INT32SZ; } while (0)
#define GETSHORT NS_GET16
#define GETLONG  NS_GET32

#endif
