/* threads of two programs: libraries, handlers and fds stay apart */
#include "test.h"
#include "hzposix.h"
#include "backend.h"
#include <errno.h>
#include <string.h>

#define CHECK(x) assert(x)
static int hits[2], done, a_fd[2], sock;
static void h0(int s) { (void)s; hits[0]++; }
static void h1(int s) { (void)s; hits[1]++; }
static int x0, x1;
static const hz_dl_sym t0[] = { { "f", &x0 }, { 0, 0 } }, t1[] = { { "f", &x1 }, { 0, 0 } };

static void handler(void (*fn)(int))
{
    struct hz_sigaction a;
    memset(&a, 0, sizeof(a));
    a.sa_handler = fn;
    CHECK(!hz_sigaction(HZ_SIGUSR1, &a, NULL));
}

static void child(void *arg)
{
    CHECK(hz_process() == 0);
    hz_process_set(1);
    CHECK(!hz_dl_register("lib.so", t1));
    CHECK(hz_dlsym(hz_dlopen("/x/lib.so", 0), "f") == &x1);
    CHECK(hz_dlsym(HZ_RTLD_DEFAULT, "f") == &x1);
    handler(h1);
    hz_raise(HZ_SIGUSR1);
    sock = hz_dup(a_fd[1]);
    CHECK(sock >= 0);
    __atomic_store_n(&done, 1, __ATOMIC_RELEASE);
}

int main(void)
{
    char c;
    CHECK(!hz_pipe(a_fd));
    CHECK(!hz_dl_register("lib.so", t0));
    handler(h0);
    CHECK(!hzb_thread_start(child, NULL));
    while (!__atomic_load_n(&done, __ATOMIC_ACQUIRE)) hzb_sleep_ns(1000000);
    CHECK(hz_dlsym(hz_dlopen("lib.so", 0), "f") == &x0);
    hz_raise(HZ_SIGUSR1);
    CHECK(hits[0] == 1 && hits[1] == 1);
    /* the child's end keeps the pipe open until its program is closed */
    CHECK(!hz_close(a_fd[1]));
    CHECK(!hz_fcntl(a_fd[0], HZ_F_SETFL, HZ_O_NONBLOCK));
    CHECK(hz_read(a_fd[0], &c, 1) == -1 && errno == EAGAIN);
    hz_close_process(1);
    CHECK(hz_read(a_fd[0], &c, 1) == 0);
    CHECK(hz_write(sock, "x", 1) == -1 && errno == EBADF);
    CHECK(!hz_close(a_fd[0]));
    hz_process_set(99);
    CHECK(hz_process() == 0);
    PASS("two programs in one process");
    return 0;
}
