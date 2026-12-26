/* The only platform-specific surface: backend_horizon.c, and backend_host.c for tests. */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "hzposix.h"

/* Zero-initialized == ready on both backends. */
typedef struct { uintptr_t v; } hzb_mutex;
typedef struct { uintptr_t v; } hzb_cond;

/* Only call these on runs of uniform state, the kernel refuses a change over mixed permissions. */
/* *size is the wish in (0 = default), the actual size out. Starts inaccessible, NULL on failure, never freed. */
void *hzb_arena(size_t *size);
size_t hzb_arena_default(void);
/* Inaccessible on return, like the arena. hzb_fixed_unmap needs *cookie.
 * -1: ENOSYS (no fixed maps), EEXIST (taken), EINVAL (address refused), ENOMEM. */
int hzb_fixed_map(uintptr_t addr, size_t size, void **cookie);
/* Every page must be RW first. 0 or -1. */
int hzb_fixed_unmap(uintptr_t addr, size_t size, void *cookie);
/* Every page must be RW first, contents are kept. On failure the map is RW again if possible. 0 or -1 (EIO). */
int hzb_fixed_seal(uintptr_t addr, size_t size, void *cookie, const struct hz_exec_range *exec, size_t n);
/* Address space only, called once after the arena. NULL if there is none or HZ_LAZY says no.
 * hzb_commit takes memory here (ENOMEM when out) and hzb_decommit gives it back. */
void *hzb_lazy_region(size_t *size);
size_t hzb_lazy_free(void);
void hzb_lazy_stats(size_t *mapped, size_t *pool_total, size_t *pool_used, size_t *heap);
/* Process exit: also gives back what the region took from the heap. 0 or -1 */
int hzb_lazy_shutdown(void *base, size_t size);
/* 1 if there will be a lazy region, the arena can be small then. */
int hzb_lazy_wanted(void);
void hzb_query_log(const void *p, size_t n); /* only where it is not plain RW */
int hzb_commit(void *p, size_t n);   /* make RW, contents unspecified (mman.c zeroes). 0 or -1 */
int hzb_decommit(void *p, size_t n); /* make inaccessible, may or may not drop the backing */
/* *until: end of the kernel block holding p, the answer holds up to there. */
int hzb_readable(const void *p, uintptr_t *until);
/* Uncached. q = { block address, block size, type | attr << 32, perm }. Returns whether p can be read. */
int hzb_query(const void *p, uint64_t q[4]);
int hzb_protect(void *p, size_t n, int prot); /* committed pages: HZ_PROT_NONE, READ or READ|WRITE */
/* For mmap of files. Returns bytes read or -1. */
intptr_t hzb_file_read(int fd, void *buf, size_t n, int64_t off);

void *hz_shared_alloc(size_t len);        /* RW and zeroed, pinned. NULL + errno. */
void hz_shared_free(void *base);

/* release(obj) runs when the last fd goes. hz_fd_obj_get returns NULL if fd was made with another release. */
int hz_fd_obj_new(void *obj, void (*release)(void *), int cloexec);
void *hz_fd_obj_get(int fd, void (*release)(void *), void (*ref)(void *));
void hz_logf(const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* Linux flag values in and out, -1 + errno. */
/* fds are all in [0, HZ_FD_BASE). One that is not a socket gets POLLNVAL. */
int hzb_os_poll(struct hz_pollfd *fds, size_t n, int timeout_ms);
int hzb_os_getfl(int fd);             /* HZ_O_RDWR | HZ_O_NONBLOCK as known */
int hzb_os_setfl(int fd, int flags);  /* only HZ_O_NONBLOCK matters */
int hzb_os_shutdown(int fd, int how);

void hzb_mutex_lock(hzb_mutex *m);
void hzb_mutex_unlock(hzb_mutex *m);
/* timeout_ns < 0: forever. Returns 0 when woken (maybe spuriously), 1 on timeout. */
int hzb_cond_wait(hzb_cond *c, hzb_mutex *m, int64_t timeout_ns);
void hzb_cond_broadcast(hzb_cond *c);
uint64_t hzb_now_ns(void); /* monotonic */
/* Never joined. 0 or -1. */
int hzb_thread_start(void (*fn)(void *), void *arg);
void hzb_sleep_ns(int64_t ns);
int hzb_cpu_now(void); /* for logs */

uint64_t hzb_thread_id(void);
/* Usable from other threads, 0 on failure. Closed at detach. */
uintptr_t hzb_thread_handle(void);
void hzb_thread_handle_close(uintptr_t h);
int hzb_thread_pause(uintptr_t h);   /* returns once the thread no longer runs. 0 or -1 */
int hzb_thread_unpause(uintptr_t h);
int hzb_thread_get_context(uintptr_t h, hz_thread_context *ctx); /* paused thread. 0 or -1 */
/* Process exit: end a paused thread that sleeps in the kernel. 0 or -1 */
int hzb_thread_end_arm(uintptr_t h, uint64_t tid, uintptr_t *wake_key);
void hzb_thread_end_release(uintptr_t h, uintptr_t wake_key);
int hzb_thread_end_wait(uintptr_t h, uint64_t tid, int64_t timeout_ns);
void hzb_thread_dump(uintptr_t h, uint64_t tid);
int hzb_thread_sample(uintptr_t h, uintptr_t regs[4]); /* pause, read pc, lr, fp, x18, resume. 0 or -1 */
int hzb_thread_ticks(uintptr_t h, uint64_t *ticks); /* in system ticks. 0 or -1 */
