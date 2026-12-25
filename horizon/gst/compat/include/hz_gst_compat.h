/* Force-included in the Horizon GStreamer build (gst/cross-horizon.txt). For C and C++ it brings in
 * Wine's horizon.h (the POSIX-name -> hzposix map, as on Wine's unix side), then the constants and
 * types newlib, libounce or the devkit libraries lack. Assembly sources (libffi's .S) get nothing:
 * horizon.h is C. */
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
/* devkitPro's pcre2 is 10.33; PCRE2_MATCH_INVALID_UTF came in 10.34. Without it GRegex rejects
 * invalid UTF-8 subjects instead of skipping them (GStreamer doesn't use GRegex on media data). */
#ifndef PCRE2_MATCH_INVALID_UTF
#define PCRE2_MATCH_INVALID_UTF 0
#endif

/* libounce's <netinet/in.h> has IPv6 addresses but no multicast request (GIO's gsocket.c). */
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
