/* POSIX calls GLib uses that newlib, libounce and hzposix don't have (Horizon GStreamer build). */
#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

/* One process, no parent we can name: GLib only mixes it into g_rand_new's seed. */
pid_t getppid(void)
{
    return 1;
}

/* Timestamps can't be set on an open file here; GLib reports the error (g_file_set_attribute). */
int futimens(int fd, const struct timespec times[2])
{
    (void)fd; (void)times;
    errno = ENOSYS;
    return -1;
}

/* Thread names aren't kept: an empty name, which GLib treats as "unnamed". */
int pthread_getname_np(pthread_t thread, char *name, size_t len)
{
    (void)thread;
    if (!name || !len) return ERANGE;
    name[0] = 0;
    return 0;
}
