/* The only platform-specific surface. backend_horizon.c (libounce) and backend_host.c (Win32, tests). */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "hzposix.h"

/* Zero-initialized == ready on both backends (Horizon Mutex/CondVar, Win32 SRWLOCK/CONDITION_VARIABLE). */
typedef struct { uintptr_t v; } hzb_mutex;
typedef struct { uintptr_t v; } hzb_cond;

/* ---- memory. mman.c calls these only on page runs whose current state is uniform (the Horizon
 * kernel refuses a permission change over blocks with different permissions). */
/* The arena: *size is the wish in (0 = backend default), the actual size out. Page aligned and
 * inaccessible (HZ_PROT_NONE). NULL on failure. Never freed. */
void *hzb_arena(size_t *size);
/* The default arena size (what hzb_arena(0) starts from), page aligned. */
size_t hzb_arena_default(void);
/* Memory at exactly [addr, addr + size) (page aligned, checked by mman.c), inaccessible on return,
 * like the arena; commit/decommit/protect work on it. *cookie is what hzb_fixed_unmap needs.
 * -1 with errno: ENOSYS (no way to map at a fixed VA), EEXIST (something is there), EINVAL (the
 * address is refused), ENOMEM (no memory to back it). */
int hzb_fixed_map(uintptr_t addr, size_t size, void **cookie);
/* Undo hzb_fixed_map. mman.c makes every page RW first (one uniform block). 0 or -1. */
int hzb_fixed_unmap(uintptr_t addr, size_t size, void *cookie);
/* The fixed map at addr, every page RW, mapped again over the same memory (contents kept) with
 * the exec ranges R+X and the rest RW, data cache cleaned before and instruction cache
 * invalidated after. On failure the map is RW again if possible. 0 or -1 (errno EIO). */
int hzb_fixed_seal(uintptr_t addr, size_t size, void *cookie, const struct hz_exec_range *exec, size_t n);
/* The lazy region (hz_mmap_lazy): address space only, page aligned. Called once, after the arena.
 * NULL if the backend has none (or HZ_LAZY says no). In it, hzb_commit takes memory (-1 + ENOMEM when
 * there is none left) and hzb_decommit gives it back. */
void *hzb_lazy_region(size_t *size);
/* Memory hzb_commit can still take in the lazy region. */
size_t hzb_lazy_free(void);
void hzb_lazy_stats(size_t *mapped, size_t *pool_total, size_t *pool_used, size_t *heap);
/* Process exit: give every page of the lazy region back, then what the region took from the heap. 0 or -1 */
int hzb_lazy_shutdown(void *base, size_t size);
/* 1 if the backend will make a lazy region (then the arena only needs to be small). */
int hzb_lazy_wanted(void);
void hzb_query_log(const void *p, size_t n); /* log what the kernel says of [p, p+n) where it is not plain RW */
int hzb_commit(void *p, size_t n);   /* make RW; contents unspecified (mman.c zeroes). 0 or -1 */
int hzb_decommit(void *p, size_t n); /* make inaccessible; may or may not drop the backing */
/* Can p be read now? *until: where the kernel's block holding p ends (the answer holds up to there). */
int hzb_readable(const void *p, uintptr_t *until);
/* The kernel's answer for p right now, uncached: q = { block address, block size, type | attr << 32, perm }.
 * Returns whether p can be read. */
int hzb_query(const void *p, uint64_t q[4]);
int hzb_protect(void *p, size_t n, int prot); /* committed pages: HZ_PROT_NONE, READ or READ|WRITE */
/* Read up to n bytes of a C-library fd at off (mmap of files). Returns bytes read or -1. */
intptr_t hzb_file_read(int fd, void *buf, size_t n, int64_t off);

/* ---- memfd backing (mman.c <-> fd.c). hz_shared_alloc/free live in mman.c and are called from
 * fd.c; hz_memfd_backing (hzposix.h) lives in fd.c and is called from hz_mmap. Not platform-specific. */
void *hz_shared_alloc(size_t len);        /* len bytes of arena, RW and zeroed, pinned. NULL + errno. */
void hz_shared_free(void *base);          /* release what hz_shared_alloc returned */

/* ---- object fds (fd.c <-> ntsync.c). hz_fd_obj_new: a new fd whose description holds obj until its
 * last reference goes, then release(obj). hz_fd_obj_get: the obj behind fd if it was made with this
 * release function, after ref(obj) (taken while the description is pinned), else NULL. */
int hz_fd_obj_new(void *obj, void (*release)(void *), int cloexec);
void *hz_fd_obj_get(int fd, void (*release)(void *), void (*ref)(void *));
/* Diagnostics line through the hz_set_log hook (mman.c). */
void hz_logf(const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 1, 2)))
#endif
    ;

/* ---- C-library fds (below HZ_FD_BASE: BSD sockets). Linux flag values in and out; -1 + errno. */
/* fds[i].fd are all >= 0 and < HZ_FD_BASE. An fd that is not a socket gets POLLNVAL. */
int hzb_os_poll(struct hz_pollfd *fds, size_t n, int timeout_ms);
int hzb_os_getfl(int fd);             /* HZ_O_RDWR | HZ_O_NONBLOCK as known */
int hzb_os_setfl(int fd, int flags);  /* only HZ_O_NONBLOCK matters */
int hzb_os_shutdown(int fd, int how);

/* ---- sync, time */
void hzb_mutex_lock(hzb_mutex *m);
void hzb_mutex_unlock(hzb_mutex *m);
/* timeout_ns < 0: forever. Returns 0 when woken (maybe spuriously), 1 on timeout. */
int hzb_cond_wait(hzb_cond *c, hzb_mutex *m, int64_t timeout_ns);
void hzb_cond_broadcast(hzb_cond *c);
uint64_t hzb_now_ns(void); /* monotonic */
/* A background thread running fn(arg), at the priority of the process's other threads and on any of
 * its cores; never joined. 0 or -1. */
int hzb_thread_start(void (*fn)(void *), void *arg);
void hzb_sleep_ns(int64_t ns);
int hzb_cpu_now(void); /* the core the caller runs on, for logs */

/* ---- threads */
uint64_t hzb_thread_id(void);
/* A handle to the calling thread that other threads can use; 0 on failure. Closed at detach. */
uintptr_t hzb_thread_handle(void);
void hzb_thread_handle_close(uintptr_t h);
int hzb_thread_pause(uintptr_t h);   /* returns once the thread no longer runs. 0 or -1 */
int hzb_thread_unpause(uintptr_t h);
int hzb_thread_get_context(uintptr_t h, hz_thread_context *ctx); /* paused thread. 0 or -1 */
/* Process exit: end a paused thread that sleeps in the kernel (see backend_horizon.c). 0 or -1 */
int hzb_thread_end_arm(uintptr_t h, uint64_t tid, uintptr_t *wake_key);
void hzb_thread_end_release(uintptr_t h, uintptr_t wake_key);
int hzb_thread_end_wait(uintptr_t h, uint64_t tid, int64_t timeout_ns);
void hzb_thread_dump(uintptr_t h, uint64_t tid);
int hzb_thread_sample(uintptr_t h, uintptr_t regs[4]); /* pause, read pc, lr, fp, x18, resume. 0 or -1 */
int hzb_thread_ticks(uintptr_t h, uint64_t *ticks); /* CPU time the thread got so far (system ticks). 0 or -1 */
