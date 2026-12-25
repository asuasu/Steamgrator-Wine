/* readv for the Horizon GStreamer build (gst/compat/include/sys/uio.h): reads each buffer in turn
 * through Wine's fd dispatcher (horizon_read, horizon/src/horizon_posix.c), stopping at a short
 * read. */
#include <errno.h>
#include <sys/types.h>
#include <sys/_iovec.h>

ssize_t horizon_read( int fd, void *buf, size_t count );

ssize_t hz_compat_readv( int fd, const struct iovec *iov, int iovcnt )
{
    ssize_t total = 0;

    for (int i = 0; i < iovcnt; i++)
    {
        ssize_t r;

        if (!iov[i].iov_len) continue;
        r = horizon_read( fd, iov[i].iov_base, iov[i].iov_len );
        if (r < 0) return total ? total : -1;
        total += r;
        if ((size_t)r < iov[i].iov_len) break;
    }
    return total;
}
