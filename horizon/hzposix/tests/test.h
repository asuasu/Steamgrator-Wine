/* Shared by the host tests: always-on asserts and a small thread helper (Win32 host). */
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include "hzposix.h"

struct test_call_ { void *(*fn)(void *); void *arg; };
static DWORD WINAPI test_tramp_(LPVOID p)
{
    struct test_call_ c = *(struct test_call_ *)p;
    free(p);
    c.fn(c.arg);
    return 0;
}
static inline HANDLE test_start(void *(*fn)(void *), void *arg)
{
    struct test_call_ *c = malloc(sizeof(*c));
    c->fn = fn;
    c->arg = arg;
    HANDLE h = CreateThread(NULL, 0, test_tramp_, c, 0, NULL);
    assert(h);
    return h;
}
static inline void test_join(HANDLE h) { WaitForSingleObject(h, INFINITE); CloseHandle(h); }
#define PASS(name) (printf("  ok  %s\n", name), fflush(stdout))
