/* <sys/uio.h> for the Horizon GStreamer build (gst/compat): libounce has struct iovec but no header
 * for readv/writev. writev is horizon.h's horizon_writev (Wine's fd dispatcher); readv loops over
 * read() (gst/compat/uio.c). */
#ifndef HZ_COMPAT_SYS_UIO_H
#define HZ_COMPAT_SYS_UIO_H

#include <sys/types.h>
#include <sys/_iovec.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef IOV_MAX
#define IOV_MAX 1024
#endif
#ifndef UIO_MAXIOV
#define UIO_MAXIOV IOV_MAX
#endif

ssize_t hz_compat_readv( int fd, const struct iovec *iov, int iovcnt );
#define readv hz_compat_readv

#ifdef __cplusplus
}
#endif

#endif
