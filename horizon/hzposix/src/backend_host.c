/* Win32 backend so the portable logic runs as unit tests on the dev host. */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <errno.h>
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include "backend.h"
#include "hzposix.h"

struct start_ { void (*fn)(void *); void *arg; };
static DWORD WINAPI start_tramp_(LPVOID p)
{
    struct start_ s = *(struct start_ *)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

void hzb_sleep_ns(int64_t ns) { Sleep((DWORD)((ns + 999999) / 1000000)); }

int hzb_cpu_now(void) { return (int)GetCurrentProcessorNumber(); }

int hzb_thread_start(void (*fn)(void *), void *arg)
{
    struct start_ *s = malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn;
    s->arg = arg;
    HANDLE h = CreateThread(NULL, 0, start_tramp_, s, 0, NULL);
    if (!h) { free(s); return -1; }
    SetThreadPriority(h, THREAD_PRIORITY_LOWEST);
    CloseHandle(h);
    return 0;
}

/* ---- memory: a reservation stands in for the Horizon heap block */
void *hzb_arena(size_t *size)
{
    if (!*size) *size = (size_t)1 << 32;
    *size &= ~(size_t)(HZ_PAGE_SIZE - 1);
    return VirtualAlloc(NULL, *size, MEM_RESERVE, PAGE_NOACCESS);
}

size_t hzb_arena_default(void) { return (size_t)1 << 32; }

/* Fixed VA: a reservation at the address stands in for kaiHEN's RO image. Windows reserves at
 * 64 KiB granularity, so the host needs addr 64 KiB aligned (Horizon: 4 KiB). Note on Windows x64
 * 0x7ffe0000 is the real KUSER_SHARED_DATA and 0x140000000 the test .exe: both EEXIST here. */
uintptr_t hzb_host_refuse_va; /* tests: a fixed map starting here fails with EINVAL, like RO's 0xdc01 on Horizon */

int hzb_fixed_map(uintptr_t addr, size_t size, void **cookie)
{
    if (addr % 0x10000 || (hzb_host_refuse_va && addr == hzb_host_refuse_va)) { errno = EINVAL; return -1; }
    for (uintptr_t p = addr; p < addr + size;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)p, &mbi, sizeof(mbi))) { errno = EINVAL; return -1; } /* beyond user space */
        if (mbi.State != MEM_FREE) { errno = EEXIST; return -1; }
        p = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    void *p = VirtualAlloc((void *)addr, size, MEM_RESERVE, PAGE_NOACCESS);
    if (p != (void *)addr) {
        if (p) VirtualFree(p, 0, MEM_RELEASE);
        errno = ENOMEM;
        return -1;
    }
    *cookie = NULL;
    return 0;
}

int hzb_fixed_unmap(uintptr_t addr, size_t size, void *cookie)
{
    (void)size;
    (void)cookie;
    return VirtualFree((void *)addr, 0, MEM_RELEASE) ? 0 : -1;
}

int hzb_fixed_seal(uintptr_t addr, size_t size, void *cookie, const struct hz_exec_range *exec, size_t n)
{
    (void)size;
    (void)cookie;
    DWORD old;
    for (size_t i = 0; i < n; i++)
        if (!VirtualProtect((void *)(addr + exec[i].offset), exec[i].size, PAGE_EXECUTE_READ, &old)) { errno = EIO; return -1; }
    FlushInstructionCache(GetCurrentProcess(), (void *)addr, size);
    return 0;
}

/* The lazy region (HZ_LAZY=1 only, for the tests): a reservation whose commits are counted against a
 * budget (HZ_LAZY_MB, default 64), as the Horizon pool limits svcMapPhysicalMemory. */
static uintptr_t lazy_base, lazy_end;
static size_t lazy_budget, lazy_used;

int hzb_lazy_wanted(void)
{
    const char *e = getenv("HZ_LAZY");
    return e && *e == '1';
}

void *hzb_lazy_region(size_t *size)
{
    if (!hzb_lazy_wanted() || lazy_end) return NULL;
    const char *mb = getenv("HZ_LAZY_MB");
    lazy_budget = (size_t)(mb && *mb ? strtoull(mb, NULL, 10) : 64) << 20;
    lazy_used = 0;
    const char *gb = getenv("HZ_LAZY_VA_GB");
    *size = (size_t)(gb && *gb ? strtoull(gb, NULL, 10) : 1) << 30;
    void *p = VirtualAlloc(NULL, *size, MEM_RESERVE, PAGE_NOACCESS);
    if (p) { lazy_base = (uintptr_t)p; lazy_end = lazy_base + *size; }
    return p;
}

size_t hzb_lazy_free(void) { return lazy_end ? lazy_budget - lazy_used : 0; }
void hzb_query_log(const void *p, size_t n) { (void)p; (void)n; }
void hzb_lazy_stats(size_t *m, size_t *t, size_t *u, size_t *h) { *m = lazy_used; *t = lazy_budget; *u = lazy_used; *h = 0; }

int hzb_lazy_shutdown(void *base, size_t size)
{
    (void)size;
    lazy_end = 0;
    return VirtualFree(base, 0, MEM_RELEASE) ? 0 : -1;
}

static int in_lazy(const void *p, size_t n)
{
    uintptr_t a = (uintptr_t)p;
    return lazy_end && a >= lazy_base && a < lazy_end && n <= lazy_end - a;
}

/* Bytes of [p, p+n) not committed yet. */
static size_t uncommitted(void *p, size_t n)
{
    size_t c = 0;
    for (uintptr_t a = (uintptr_t)p, end = a + n; a < end;) {
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery((void *)a, &mbi, sizeof(mbi))) break;
        uintptr_t e = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
        if (e > end) e = end;
        if (mbi.State != MEM_COMMIT) c += e - a;
        a = e;
    }
    return c;
}

int hzb_commit(void *p, size_t n)
{
    if (in_lazy(p, n)) {
        size_t add = uncommitted(p, n);
        if (add > lazy_budget - lazy_used) { errno = ENOMEM; return -1; }
        lazy_used += add;
    }
    return VirtualAlloc(p, n, MEM_COMMIT, PAGE_READWRITE) ? 0 : -1;
}

int hzb_readable(const void *p, uintptr_t *until)
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) { *until = (uintptr_t)p + 4096; return 0; }
    *until = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    return mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

int hzb_query(const void *p, uint64_t q[4])
{
    MEMORY_BASIC_INFORMATION mbi;
    if (!VirtualQuery(p, &mbi, sizeof(mbi))) { q[0] = q[1] = q[2] = q[3] = 0; return 0; }
    q[0] = (uint64_t)(uintptr_t)mbi.BaseAddress;
    q[1] = mbi.RegionSize;
    q[2] = mbi.State;
    q[3] = mbi.Protect;
    return mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

int hzb_decommit(void *p, size_t n)
{
    if (in_lazy(p, n)) lazy_used -= n - uncommitted(p, n);
    return VirtualFree(p, n, MEM_DECOMMIT) ? 0 : -1;
}

int hzb_protect(void *p, size_t n, int prot)
{
    DWORD old, w = prot & HZ_PROT_WRITE ? PAGE_READWRITE : prot & HZ_PROT_READ ? PAGE_READONLY : PAGE_NOACCESS;
    return VirtualProtect(p, n, w, &old) ? 0 : -1;
}

intptr_t hzb_file_read(int fd, void *buf, size_t n, int64_t off)
{
    if (_lseeki64(fd, off, SEEK_SET) < 0) return -1;
    size_t done = 0;
    while (done < n) {
        int r = _read(fd, (char *)buf + done, (unsigned)(n - done > 0x40000000 ? 0x40000000 : n - done));
        if (r < 0) return -1;
        if (r == 0) break;
        done += (size_t)r;
    }
    return (intptr_t)done;
}

/* ---- C-library fds: Winsock SOCKETs stand in for libounce BSD sockets (the tests check that the
 * SOCKET values fall below HZ_FD_BASE). */
static uint8_t os_nonblock[HZ_FD_BASE]; /* Winsock cannot report FIONBIO back */

int hzb_os_poll(struct hz_pollfd *fds, size_t n, int timeout_ms)
{
    WSAPOLLFD *p = calloc(n ? n : 1, sizeof(*p));
    if (!p) { errno = ENOMEM; return -1; }
    for (size_t i = 0; i < n; i++) {
        short e = fds[i].events, w = 0;
        if (e & HZ_POLLIN) w |= POLLRDNORM;
        if (e & HZ_POLLPRI) w |= POLLRDBAND;
        if (e & HZ_POLLOUT) w |= POLLWRNORM;
        p[i].fd = (SOCKET)fds[i].fd;
        p[i].events = w;
    }
    int r = WSAPoll(p, (ULONG)n, timeout_ms);
    if (r < 0 && WSAGetLastError() == WSAENOTSOCK) { /* find the non-socket, report POLLNVAL */
        r = 0;
        for (size_t i = 0; i < n; i++) {
            WSAPOLLFD one = p[i];
            if (WSAPoll(&one, 1, 0) < 0) one.revents = POLLNVAL;
            p[i].revents = one.revents;
            r += one.revents != 0;
        }
    }
    for (size_t i = 0; i < n && r >= 0; i++) {
        short w = p[i].revents, e = 0;
        if (w & POLLRDNORM) e |= HZ_POLLIN;
        if (w & POLLRDBAND) e |= HZ_POLLPRI;
        if (w & POLLWRNORM) e |= HZ_POLLOUT;
        if (w & POLLERR) e |= HZ_POLLERR;
        if (w & POLLHUP) e |= HZ_POLLHUP;
        if (w & POLLNVAL) e |= HZ_POLLNVAL;
        fds[i].revents = e;
    }
    if (r < 0) errno = EBADF;
    free(p);
    return r;
}

int hzb_os_getfl(int fd)
{
    return HZ_O_RDWR | (os_nonblock[fd] ? HZ_O_NONBLOCK : 0);
}

int hzb_os_setfl(int fd, int flags)
{
    u_long nb = (flags & HZ_O_NONBLOCK) != 0;
    if (ioctlsocket((SOCKET)fd, FIONBIO, &nb)) { errno = EBADF; return -1; }
    os_nonblock[fd] = (uint8_t)nb;
    return 0;
}

int hzb_os_shutdown(int fd, int how) /* SD_RECEIVE/SEND/BOTH == SHUT_RD/WR/RDWR */
{
    if (shutdown((SOCKET)fd, how)) { errno = WSAGetLastError() == WSAENOTSOCK ? ENOTSOCK : ENOTCONN; return -1; }
    return 0;
}

/* ---- sync, time */
void hzb_mutex_lock(hzb_mutex *m) { AcquireSRWLockExclusive((PSRWLOCK)&m->v); }
void hzb_mutex_unlock(hzb_mutex *m) { ReleaseSRWLockExclusive((PSRWLOCK)&m->v); }

int hzb_cond_wait(hzb_cond *c, hzb_mutex *m, int64_t timeout_ns)
{
    DWORD ms = timeout_ns < 0 ? INFINITE : (DWORD)((timeout_ns + 999999) / 1000000);
    if (SleepConditionVariableSRW((PCONDITION_VARIABLE)&c->v, (PSRWLOCK)&m->v, ms, 0)) return 0;
    return GetLastError() == ERROR_TIMEOUT ? 1 : 0;
}

void hzb_cond_broadcast(hzb_cond *c) { WakeAllConditionVariable((PCONDITION_VARIABLE)&c->v); }

uint64_t hzb_now_ns(void)
{
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (uint64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
}

/* ---- threads: SuspendThread/GetThreadContext stand in for svcSetThreadActivity/GetThreadContext3 */
uint64_t hzb_thread_id(void) { return GetCurrentThreadId(); }

uintptr_t hzb_thread_handle(void)
{
    HANDLE h;
    if (!DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &h, 0, FALSE, DUPLICATE_SAME_ACCESS))
        return 0;
    return (uintptr_t)h;
}

void hzb_thread_handle_close(uintptr_t h) { CloseHandle((HANDLE)h); }

static int get_ctx(HANDLE h, CONTEXT *c)
{
    memset(c, 0, sizeof(*c));
    c->ContextFlags = CONTEXT_FULL;
    return GetThreadContext(h, c) ? 0 : -1;
}

int hzb_thread_pause(uintptr_t h)
{
    CONTEXT c;
    if (SuspendThread((HANDLE)h) == (DWORD)-1) return -1;
    return get_ctx((HANDLE)h, &c); /* SuspendThread is asynchronous; this waits until it took effect */
}

int hzb_thread_unpause(uintptr_t h) { return ResumeThread((HANDLE)h) == (DWORD)-1 ? -1 : 0; }
int hzb_thread_end_arm(uintptr_t h, uint64_t tid, uintptr_t *wake_key) { (void)h; (void)tid; *wake_key = 0; return -1; }
void hzb_thread_end_release(uintptr_t h, uintptr_t wake_key) { (void)h; (void)wake_key; }
int hzb_thread_end_wait(uintptr_t h, uint64_t tid, int64_t timeout_ns) { (void)h; (void)tid; (void)timeout_ns; return -1; }
void hzb_thread_dump(uintptr_t h, uint64_t tid) { (void)h; (void)tid; }
int hzb_thread_sample(uintptr_t h, uintptr_t regs[4]) { (void)h; (void)regs; return -1; }
int hzb_thread_ticks(uintptr_t h, uint64_t *ticks) { (void)h; (void)ticks; return -1; }

int hzb_thread_get_context(uintptr_t h, hz_thread_context *ctx)
{
    CONTEXT c;
    if (get_ctx((HANDLE)h, &c)) return -1;
    memset(ctx, 0, sizeof(*ctx));
#if defined(_M_ARM64)
    for (int i = 0; i < 29; i++) ctx->regs[i] = c.X[i];
    ctx->regs[29] = c.Fp;
    ctx->regs[30] = c.Lr;
    ctx->sp = c.Sp;
    ctx->pc = c.Pc;
    ctx->pstate = c.Cpsr;
#else /* x64: the integer registers in encoding order stand in for x0..x15 */
    const DWORD64 r[16] = { c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi,
                            c.R8, c.R9, c.R10, c.R11, c.R12, c.R13, c.R14, c.R15 };
    for (int i = 0; i < 16; i++) ctx->regs[i] = r[i];
    ctx->sp = c.Rsp;
    ctx->pc = c.Rip;
    ctx->pstate = c.EFlags;
#endif
    return 0;
}
