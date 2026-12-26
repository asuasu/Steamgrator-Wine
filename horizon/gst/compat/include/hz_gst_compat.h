/* Force-included in the GStreamer build. Skipped for assembly, horizon.h is C. */
#ifndef HZ_GST_COMPAT_H
#define HZ_GST_COMPAT_H

#ifndef __ASSEMBLER__

#include <horizon.h>

#include <limits.h>
#include <sys/resource.h>
#include <netinet/in.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef SSIZE_MAX
#define SSIZE_MAX LONG_MAX
#endif
#ifndef _POSIX_HOST_NAME_MAX
#define _POSIX_HOST_NAME_MAX 255
#endif
#ifndef HOST_NAME_MAX
#define HOST_NAME_MAX 255
#endif
#ifndef RLIMIT_CORE
#define RLIMIT_CORE 4
#endif
/* devkitPro's pcre2 is 10.33, this came in 10.34. Without it GRegex rejects invalid UTF-8 subjects. */
#ifndef PCRE2_MATCH_INVALID_UTF
#define PCRE2_MATCH_INVALID_UTF 0
#endif

/* libounce has IPv6 addresses but no multicast request, gsocket.c needs it. */
struct ipv6_mreq
{
    struct in6_addr ipv6mr_multiaddr;
    unsigned int ipv6mr_interface;
};

#ifdef __cplusplus
}
#endif

#endif /* __ASSEMBLER__ */
#endif
