#include "test.h"
#include <stdint.h>

/* just enough libnx and pthread over Windows threads */
typedef SRWLOCK Mutex;
typedef struct { HANDLE handle; } Thread;
struct __pthread_t { Thread thr; void *rc; };
typedef struct __pthread_t *pthread_t;
#define R_FAILED(rc) ((rc) != 0)
static void mutexLock(Mutex *m) { AcquireSRWLockExclusive(m); }
static void mutexUnlock(Mutex *m) { ReleaseSRWLockExclusive(m); }
static unsigned svcWaitSynchronizationSingle(HANDLE h, uint64_t ns) { return WaitForSingleObject(h, (DWORD)ns); }
static volatile LONG joined;
static int pthread_join(pthread_t t, void **ret)
{
    (void)ret;
    assert(WaitForSingleObject(t->thr.handle, 0) == WAIT_OBJECT_0); /* reaping never blocks */
    CloseHandle(t->thr.handle);
    free(t);
    InterlockedIncrement(&joined);
    return 0;
}
#include "../../src/horizon_detach.c"

static HANDLE gate;
static void *wait_gate(void *arg) { (void)arg; WaitForSingleObject(gate, INFINITE); return NULL; }
static void *quick(void *arg) { return arg; }
static pthread_t start(void *(*fn)(void *))
{
    pthread_t t = calloc(1, sizeof(*t));
    t->thr.handle = test_start(fn, NULL);
    return t;
}
static void stats(int waiting, int released)
{
    int w, r;
    hz_detached_stats(&w, &r);
    assert(w == waiting && r == released && joined == released);
}
static void *hammer(void *arg)
{
    for (int i = 0; i < 500; i++) { hz_detached_reap(); assert(!__syscall_thread_detach(start(quick))); }
    return arg;
}

int main(void)
{
    gate = CreateEventA(NULL, TRUE, FALSE, NULL);
    HANDLE ended[2];
    pthread_t t[3] = { start(quick), start(wait_gate), start(quick) };
    ended[0] = t[0]->thr.handle; ended[1] = t[2]->thr.handle;
    for (int i = 0; i < 3; i++) assert(!__syscall_thread_detach(t[i]));
    WaitForMultipleObjects(2, ended, TRUE, INFINITE);
    hz_detached_reap();
    stats(1, 2);
    PASS("ended threads are released, a running one stays");
    HANDLE last = t[1]->thr.handle;
    SetEvent(gate);
    WaitForSingleObject(last, INFINITE);
    hz_detached_reap();
    stats(0, 3);
    PASS("the last one goes after it ends");
    assert(!__syscall_thread_detach((pthread_t)~(uintptr_t)0));
    stats(0, 3);
    PASS("the main thread is ignored");
    HANDLE h[4];
    for (int i = 0; i < 4; i++) h[i] = test_start(hammer, NULL);
    for (int i = 0; i < 4; i++) test_join(h[i]);
    for (int i = 0; detached_list && i < 200; i++) { Sleep(10); hz_detached_reap(); }
    stats(0, 2003);
    PASS("4 threads, 2000 detached: each released once");
    return 0;
}
