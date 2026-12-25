/* Minimal <resolv.h> for the Horizon GStreamer build (gst/compat): no DNS resolver; every query
 * fails with h_errno = NO_RECOVERY (gst/compat/resolv.c). */
#ifndef HZ_COMPAT_RESOLV_H
#define HZ_COMPAT_RESOLV_H

#include <sys/types.h>
#include <netinet/in.h>
#include <arpa/nameser.h>

#ifdef __cplusplus
extern "C" {
#endif

#define _PATH_RESCONF "/etc/resolv.conf"

int res_init( void );
int res_query( const char *dname, int klass, int type, unsigned char *answer, int anslen );
int res_search( const char *dname, int klass, int type, unsigned char *answer, int anslen );
int dn_expand( const unsigned char *msg, const unsigned char *eom, const unsigned char *src, char *dst, int dstsiz );

#ifdef __cplusplus
}
#endif

#endif
