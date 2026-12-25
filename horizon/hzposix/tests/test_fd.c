#include "test.h"
#include <winsock2.h> /* Winsock SOCKETs stand in for libounce BSD sockets (fds below HZ_FD_BASE) */
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>

static int pfd[2];
static void *slow_writer(void *arg)
{
    (void)arg;
    Sleep(50);
    assert(hz_write(pfd[1], "hello", 5) == 5);
    return NULL;
}

static char big[200000];
static void *big_reader(void *arg)
{
    size_t got = 0;
    char buf[7000];
    (void)arg;
    for (hz_ssize_t r; (r = hz_read(pfd[0], buf, sizeof(buf))) > 0; got += (size_t)r)
        assert(!memcmp(buf, big + got, (size_t)r));
    assert(got == sizeof(big));
    return NULL;
}

static void send_fd(int sock, int fd, const char *payload)
{
    struct hz_iovec v = { (void *)payload, strlen(payload) };
    union { struct hz_cmsghdr h; char buf[HZ_CMSG_SPACE(sizeof(int))]; } ctl;
    struct hz_msghdr m = { 0 };
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = ctl.buf;
    m.msg_controllen = sizeof(ctl.buf);
    struct hz_cmsghdr *c = HZ_CMSG_FIRSTHDR(&m);
    c->cmsg_len = HZ_CMSG_LEN(sizeof(int));
    c->cmsg_level = HZ_SOL_SOCKET;
    c->cmsg_type = HZ_SCM_RIGHTS;
    memcpy(HZ_CMSG_DATA(c), &fd, sizeof(int));
    assert(hz_sendmsg(sock, &m, 0) == (hz_ssize_t)v.iov_len);
}

/* Returns bytes read; *fd = received fd or -1. */
static hz_ssize_t recv_fd(int sock, char *buf, size_t n, int *fd)
{
    struct hz_iovec v = { buf, n };
    union { struct hz_cmsghdr h; char buf[HZ_CMSG_SPACE(4 * sizeof(int))]; } ctl;
    struct hz_msghdr m = { 0 };
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = ctl.buf;
    m.msg_controllen = sizeof(ctl.buf);
    hz_ssize_t r = hz_recvmsg(sock, &m, 0);
    struct hz_cmsghdr *c = HZ_CMSG_FIRSTHDR(&m);
    *fd = -1;
    if (c && c->cmsg_level == HZ_SOL_SOCKET && c->cmsg_type == HZ_SCM_RIGHTS) memcpy(fd, HZ_CMSG_DATA(c), sizeof(int));
    return r;
}

/* Loopback TCP pair: *cli connected to *srv. */
static void tcp_pair(SOCKET *cli, SOCKET *srv)
{
    SOCKET l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    struct sockaddr_in a = { 0 };
    int alen = sizeof(a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(l != INVALID_SOCKET && !bind(l, (struct sockaddr *)&a, sizeof(a)) && !listen(l, 1));
    assert(!getsockname(l, (struct sockaddr *)&a, &alen));
    *cli = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    assert(*cli != INVALID_SOCKET && !connect(*cli, (struct sockaddr *)&a, sizeof(a)));
    *srv = accept(l, NULL, NULL);
    assert(*srv != INVALID_SOCKET);
    closesocket(l);
    assert(*cli < HZ_FD_BASE && *srv < HZ_FD_BASE); /* C-library fd range, like newlib's on Horizon */
}

static SOCKET late_sock;
static void *late_send(void *arg)
{
    (void)arg;
    Sleep(30);
    assert(send(late_sock, "net", 3, 0) == 3);
    return NULL;
}

static int late_pipe;
static void *late_write(void *arg)
{
    (void)arg;
    Sleep(30);
    assert(hz_write(late_pipe, "pip", 3) == 3);
    return NULL;
}

static int64_t ms_since(LARGE_INTEGER t0)
{
    LARGE_INTEGER f, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t1);
    return (t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart;
}

/* External fds (newlib files / BSD sockets / dir fds on Horizon) through SCM_RIGHTS: CRT files here. */
static int ext_closes;
static int t_dup(int fd)
{
    if (fd == 999) { errno = EMFILE; return -1; } /* a dup that fails: its errno reaches sendmsg */
    return _dup(fd);
}
static int t_close(int fd) { ext_closes++; return _close(fd); }

static void test_external_fds(void)
{
    char buf[16], path[MAX_PATH];
    int s[2], xf, got;
    struct hz_iovec v = { "m", 1 };
    union { struct hz_cmsghdr h; char buf[HZ_CMSG_SPACE(sizeof(int))]; } ctl;
    struct hz_msghdr m = { 0 };
    m.msg_iov = &v;
    m.msg_iovlen = 1;
    m.msg_control = ctl.buf;
    m.msg_controllen = sizeof(ctl.buf);
    struct hz_cmsghdr *c = HZ_CMSG_FIRSTHDR(&m);
    c->cmsg_len = HZ_CMSG_LEN(sizeof(int));
    c->cmsg_level = HZ_SOL_SOCKET;
    c->cmsg_type = HZ_SCM_RIGHTS;

    GetTempPathA(sizeof(path), path);
    strcat(path, "hzposix_extfd.tmp");
    xf = _open(path, _O_CREAT | _O_TRUNC | _O_RDWR | _O_BINARY, _S_IREAD | _S_IWRITE);
    assert(xf >= 0 && xf < HZ_FD_BASE);
    assert(hz_socketpair(HZ_AF_UNIX, HZ_SOCK_STREAM, 0, s) == 0);

    /* without the port layer's ops: refused, nothing queued */
    memcpy(HZ_CMSG_DATA(c), &xf, sizeof(int));
    errno = 0;
    assert(hz_sendmsg(s[0], &m, 0) == -1 && errno == EBADF);
    hz_set_external_fd_ops(t_dup, t_close);

    /* received: a new C-library fd for the same file (shared offset), alive after the sender closes */
    send_fd(s[0], xf, "F");
    assert(recv_fd(s[1], buf, sizeof(buf), &got) == 1 && buf[0] == 'F');
    assert(got >= 0 && got < HZ_FD_BASE && got != xf);
    assert(_write(xf, "ab", 2) == 2 && _tell(got) == 2);
    assert(_close(xf) == 0);
    assert(_write(got, "cd", 2) == 2 && _lseek(got, 0, SEEK_SET) == 0);
    assert(_read(got, buf, 4) == 4 && !memcmp(buf, "abcd", 4));
    assert(ext_closes == 0);

    /* never received: the dup is closed (read() discards, MSG_CTRUNC, socket closed with it queued) */
    send_fd(s[0], got, "R");
    assert(hz_read(s[1], buf, sizeof(buf)) == 1 && ext_closes == 1);
    send_fd(s[0], got, "T");
    struct hz_msghdr m0 = { 0 };
    m0.msg_iov = &v;
    m0.msg_iovlen = 1;
    v.iov_base = buf;
    assert(hz_recvmsg(s[1], &m0, 0) == 1 && (m0.msg_flags & HZ_MSG_CTRUNC) && m0.msg_controllen == 0 && ext_closes == 2);
    v.iov_base = "m";
    send_fd(s[0], got, "Q");
    assert(hz_close(s[0]) == 0 && ext_closes == 2 && hz_close(s[1]) == 0 && ext_closes == 3);

    /* refusals: a free shim number, a negative fd, the port's dup failing */
    assert(hz_socketpair(HZ_AF_UNIX, HZ_SOCK_STREAM, 0, s) == 0);
    int bad[] = { HZ_FD_BASE + HZ_FD_MAX - 1, -1, 999 }, want[] = { EBADF, EBADF, EMFILE };
    for (int i = 0; i < 3; i++) {
        memcpy(HZ_CMSG_DATA(c), &bad[i], sizeof(int));
        errno = 0;
        assert(hz_sendmsg(s[0], &m, 0) == -1 && errno == want[i]);
    }
    assert(hz_poll(&(struct hz_pollfd){ s[1], HZ_POLLIN, 0 }, 1, 0) == 0); /* nothing was queued */
    hz_close(s[0]);
    hz_close(s[1]);
    _close(got);
    assert(ext_closes == 3);
    hz_set_external_fd_ops(NULL, NULL);
    DeleteFileA(path);
    PASS("SCM_RIGHTS of external (C-library) fds");
}

/* Stress (boot 1219a's lock split): clients ping-pong over their own socketpair with one server that
 * polls them all, as Wine's threads talk to the wineserver; a churner opens and closes pipes meanwhile,
 * so fd numbers are reused under poll and pin. */
#define STRESS_CLIENTS 8
#define STRESS_ROUNDS 3000
static int stress_sp[STRESS_CLIENTS][2];
static volatile LONG stress_done;
static void *stress_client(void *arg)
{
    int *sp = arg;
    for (int i = 0; i < STRESS_ROUNDS; i++) {
        char req[64], rep[64];
        int len = 1 + i % 60;
        for (int k = 0; k < len; k++) req[k] = (char)(i + k + sp[1]);
        assert(hz_write(sp[1], req, len) == len);
        int got = 0;
        while (got < len) {
            struct hz_pollfd pf = { sp[1], HZ_POLLIN, 0 }; /* every client is a poller too, as Wine's are */
            if (i & 1) assert(hz_poll(&pf, 1, -1) == 1 && (pf.revents & HZ_POLLIN));
            hz_ssize_t r = hz_read(sp[1], rep + got, sizeof(rep) - got);
            assert(r > 0);
            got += (int)r;
        }
        assert(got == len && !memcmp(req, rep, len));
    }
    InterlockedIncrement(&stress_done);
    return NULL;
}
static void *stress_server(void *arg)
{
    struct hz_pollfd pf[STRESS_CLIENTS];
    (void)arg;
    for (int i = 0; i < STRESS_CLIENTS; i++) pf[i] = (struct hz_pollfd){ stress_sp[i][0], HZ_POLLIN, 0 };
    while (stress_done < STRESS_CLIENTS) {
        int n = hz_poll(pf, STRESS_CLIENTS, 50);
        assert(n >= 0);
        for (int i = 0; i < STRESS_CLIENTS && n; i++)
            if (pf[i].revents & HZ_POLLIN) {
                char buf[64];
                hz_ssize_t r = hz_read(pf[i].fd, buf, sizeof(buf));
                assert(r > 0 && hz_write(pf[i].fd, buf, (size_t)r) == r);
            }
    }
    return NULL;
}
static void *stress_churn(void *arg)
{
    (void)arg;
    while (stress_done < STRESS_CLIENTS) {
        int p[2];
        struct hz_pollfd pf = { 0, HZ_POLLIN, 0 };
        assert(hz_pipe(p) == 0);
        pf.fd = p[0];
        assert(hz_write(p[1], "z", 1) == 1);
        assert(hz_poll(&pf, 1, 0) == 1);
        assert(hz_close(p[0]) == 0 && hz_close(p[1]) == 0);
        pf.fd = p[0] + 1; /* a stale or someone else's fd: any answer, but no crash */
        hz_poll(&pf, 1, 0);
    }
    return NULL;
}

/* An idle poller on a pipe nobody writes: must time out, not be woken into a busy loop. */
static void *stress_idle(void *arg)
{
    int p[2];
    int wakes = 0;
    (void)arg;
    assert(hz_pipe(p) == 0);
    while (stress_done < STRESS_CLIENTS) {
        struct hz_pollfd pf = { p[0], HZ_POLLIN, 0 };
        assert(hz_poll(&pf, 1, 20) == 0);
        wakes++;
    }
    assert(wakes < 2000); /* ~20 ms each: a few hundred at most over the run */
    hz_close(p[0]); hz_close(p[1]);
    return NULL;
}

static void test_stress(void)
{
    HANDLE t[STRESS_CLIENTS + 5];
    for (int i = 0; i < STRESS_CLIENTS; i++) assert(hz_socketpair(HZ_AF_UNIX, HZ_SOCK_STREAM, 0, stress_sp[i]) == 0);
    t[0] = test_start(stress_server, NULL);
    t[1] = test_start(stress_churn, NULL);
    for (int i = 0; i < STRESS_CLIENTS; i++) t[2 + i] = test_start(stress_client, stress_sp[i]);
    for (int i = 0; i < 3; i++) t[STRESS_CLIENTS + 2 + i] = test_start(stress_idle, NULL);
    for (int i = 0; i < STRESS_CLIENTS + 5; i++) test_join(t[i]);
    for (int i = 0; i < STRESS_CLIENTS; i++) { hz_close(stress_sp[i][0]); hz_close(stress_sp[i][1]); }
    PASS("stress: 8 clients x 3000 round trips through one polling server, with fd churn and idle pollers");
}

int main(void)
{
    char buf[64];
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    /* fd numbering and blocking read across threads */
    assert(hz_pipe(pfd) == 0 && pfd[0] >= HZ_FD_BASE && pfd[1] >= HZ_FD_BASE && pfd[0] != pfd[1]);
    HANDLE t = test_start(slow_writer, NULL);
    assert(hz_read(pfd[0], buf, sizeof(buf)) == 5 && !memcmp(buf, "hello", 5));
    test_join(t);
    errno = 0;
    assert(hz_write(pfd[0], "x", 1) == -1 && errno == EBADF); /* read end */
    assert(hz_read(5, buf, 1) == -1 && errno == EBADF);       /* newlib's range is not ours */
    PASS("pipe blocking read across threads");

    /* blocking writer larger than the ring, reader drains concurrently */
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (char)(i * 31 + 3);
    t = test_start(big_reader, NULL);
    assert(hz_write(pfd[1], big, sizeof(big)) == (hz_ssize_t)sizeof(big));
    assert(hz_close(pfd[1]) == 0);
    test_join(t);
    PASS("pipe blocking write > buffer, then EOF");

    /* EOF and EPIPE */
    assert(hz_read(pfd[0], buf, 1) == 0);
    assert(hz_close(pfd[0]) == 0);
    errno = 0;
    assert(hz_close(pfd[0]) == -1 && errno == EBADF);
    assert(hz_pipe(pfd) == 0 && hz_close(pfd[0]) == 0);
    errno = 0;
    assert(hz_write(pfd[1], "x", 1) == -1 && errno == EPIPE);
    hz_close(pfd[1]);
    PASS("EOF / EPIPE");

    /* nonblocking: EAGAIN on empty read and on full pipe; PIPE_BUF atomicity */
    assert(hz_pipe2(pfd, HZ_O_NONBLOCK | HZ_O_CLOEXEC) == 0);
    errno = 0;
    assert(hz_read(pfd[0], buf, 1) == -1 && errno == EAGAIN);
    hz_ssize_t total = 0, r;
    while ((r = hz_write(pfd[1], big, sizeof(big))) > 0) total += r;
    assert(r == -1 && errno == EAGAIN && total == 65536);
    assert(hz_read(pfd[0], buf, 10) == 10);
    errno = 0;
    assert(hz_write(pfd[1], big, 100) == -1 && errno == EAGAIN); /* atomic write does not fit in 10 */
    assert(hz_write(pfd[1], big, 10) == 10);
    errno = 0;
    assert(hz_pipe2(pfd, 0x1) == -1 && errno == EINVAL);
    PASS("nonblocking EAGAIN");

    /* poll: timeout with nothing ready, then readiness */
    int sp[2];
    assert(hz_socketpair(HZ_AF_UNIX, HZ_SOCK_STREAM, 0, sp) == 0);
    struct hz_pollfd pf[2] = { { sp[0], HZ_POLLIN, 0 }, { 3, HZ_POLLIN, 0 } };
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    assert(hz_poll(pf, 1, 60) == 0 && pf[0].revents == 0);
    QueryPerformanceCounter(&t1);
    assert((t1.QuadPart - t0.QuadPart) * 1000 / f.QuadPart >= 50);
    assert(hz_poll(pf, 2, 0) == 1 && pf[1].revents == HZ_POLLNVAL);
    pf[0].events = HZ_POLLOUT;
    assert(hz_poll(pf, 1, 0) == 1 && pf[0].revents == HZ_POLLOUT);
    pf[0].events = HZ_POLLIN;
    pfd[0] = sp[1]; /* reuse slow_writer: writes "hello" to pfd[1] after 50 ms */
    pfd[1] = sp[1];
    t = test_start(slow_writer, NULL);
    assert(hz_poll(pf, 1, -1) == 1 && pf[0].revents == HZ_POLLIN);
    test_join(t);
    assert(hz_read(sp[0], buf, sizeof(buf)) == 5);
    PASS("poll timeout and readiness");

    /* select over the same fds */
    hz_fd_set rs;
    HZ_FD_ZERO(&rs);
    HZ_FD_SET(sp[0], &rs);
    struct hz_timeval tv = { 0, 20000 };
    assert(hz_select(sp[0] + 1, &rs, NULL, NULL, &tv) == 0 && !HZ_FD_ISSET(sp[0], &rs));
    assert(hz_write(sp[1], "z", 1) == 1);
    HZ_FD_SET(sp[0], &rs);
    hz_fd_set ws;
    HZ_FD_ZERO(&ws);
    HZ_FD_SET(sp[1], &ws);
    assert(hz_select(sp[1] + 1 > sp[0] + 1 ? sp[1] + 1 : sp[0] + 1, &rs, &ws, NULL, NULL) == 2);
    assert(HZ_FD_ISSET(sp[0], &rs) && HZ_FD_ISSET(sp[1], &ws));
    assert(hz_read(sp[0], buf, 1) == 1);
    PASS("select");

    /* socketpair + SCM_RIGHTS: the received fd is a new number for the same pipe */
    int p2[2];
    assert(hz_pipe(p2) == 0);
    send_fd(sp[0], p2[1], "req1");
    assert(hz_write(sp[0], "tail", 4) == 4);
    int got;
    memset(buf, 0, sizeof(buf));
    assert(recv_fd(sp[1], buf, sizeof(buf), &got) == 4 && !memcmp(buf, "req1", 4)); /* stops at the end of the fd-carrying message */
    assert(got >= HZ_FD_BASE && got != p2[1]);
    assert(hz_close(p2[1]) == 0); /* sender's copy gone, received one keeps the pipe writable */
    assert(hz_write(got, "via", 3) == 3 && hz_read(p2[0], buf, 3) == 3 && !memcmp(buf, "via", 3));
    assert(hz_close(got) == 0);
    assert(hz_read(p2[0], buf, 1) == 0); /* last writer closed -> EOF */
    hz_close(p2[0]);
    assert(recv_fd(sp[1], buf, sizeof(buf), &got) == 4 && got == -1 && !memcmp(buf, "tail", 4));
    /* two fd-carrying messages are not merged by one read */
    assert(hz_pipe(p2) == 0);
    send_fd(sp[1], p2[0], "AB");
    send_fd(sp[1], p2[1], "CD");
    int g1, g2;
    assert(recv_fd(sp[0], buf, sizeof(buf), &g1) == 2 && !memcmp(buf, "AB", 2));
    assert(recv_fd(sp[0], buf, sizeof(buf), &g2) == 2 && !memcmp(buf, "CD", 2));
    assert(g1 >= HZ_FD_BASE && g2 >= HZ_FD_BASE && g1 != g2);
    assert(hz_write(g2, "!", 1) == 1 && hz_read(g1, buf, 1) == 1 && buf[0] == '!');
    errno = 0;
    assert(hz_socketpair(2, HZ_SOCK_STREAM, 0, p2) == -1 && errno == EAFNOSUPPORT);
    PASS("socketpair + SCM_RIGHTS");

    test_external_fds();

    /* socket peer close: EOF for the reader, EPIPE for the writer, POLLHUP */
    assert(hz_close(sp[1]) == 0);
    assert(hz_read(sp[0], buf, 1) == 0);
    errno = 0;
    assert(hz_write(sp[0], "x", 1) == -1 && errno == EPIPE);
    pf[0] = (struct hz_pollfd){ sp[0], HZ_POLLIN, 0 };
    assert(hz_poll(pf, 1, 0) == 1 && (pf[0].revents & HZ_POLLHUP));
    PASS("socket peer close");

    /* fcntl: access mode, O_NONBLOCK per open file description, FD_CLOEXEC per fd, F_DUPFD */
    int q[2];
    assert(hz_pipe2(q, HZ_O_CLOEXEC) == 0);
    assert(hz_fcntl(q[0], HZ_F_GETFL, 0) == HZ_O_RDONLY && hz_fcntl(q[1], HZ_F_GETFL, 0) == HZ_O_WRONLY);
    assert(hz_fcntl(q[0], HZ_F_GETFD, 0) == HZ_FD_CLOEXEC);
    assert(hz_fcntl(q[0], HZ_F_SETFD, 0) == 0 && hz_fcntl(q[0], HZ_F_GETFD, 0) == 0);
    int qd = hz_fcntl(q[0], HZ_F_DUPFD, HZ_FD_BASE + 500);
    assert(qd >= HZ_FD_BASE + 500 && hz_fcntl(qd, HZ_F_GETFD, 0) == 0);
    assert(hz_fcntl(q[0], HZ_F_SETFL, HZ_O_NONBLOCK) == 0);
    assert(hz_fcntl(qd, HZ_F_GETFL, 0) == (HZ_O_RDONLY | HZ_O_NONBLOCK)); /* shared description */
    errno = 0;
    assert(hz_read(qd, buf, 1) == -1 && errno == EAGAIN);
    assert(hz_fcntl(qd, HZ_F_SETFL, 0) == 0 && hz_fcntl(q[0], HZ_F_GETFL, 0) == HZ_O_RDONLY);
    errno = 0;
    assert(hz_fcntl(q[0], 99, 0) == -1 && errno == EINVAL);
    errno = 0;
    assert(hz_fcntl(HZ_FD_BASE + HZ_FD_MAX - 1, HZ_F_GETFL, 0) == -1 && errno == EBADF);
    PASS("fcntl");

    /* dup / dup2 / dup3 */
    int d = hz_dup(q[1]);
    assert(d >= HZ_FD_BASE && d != q[1]);
    assert(hz_close(q[1]) == 0 && hz_write(d, "dup", 3) == 3); /* dup keeps the write end alive */
    assert(hz_read(q[0], buf, 3) == 3 && !memcmp(buf, "dup", 3));
    int r2[2];
    assert(hz_pipe(r2) == 0);
    assert(hz_dup2(d, r2[1]) == r2[1]);         /* replaces r2's write end, which closes */
    assert(hz_read(r2[0], buf, 1) == 0);          /* -> EOF on r2 */
    assert(hz_write(r2[1], "x", 1) == 1 && hz_read(q[0], buf, 1) == 1 && buf[0] == 'x');
    assert(hz_dup2(d, d) == d);
    errno = 0;
    assert(hz_dup3(d, d, 0) == -1 && errno == EINVAL);
    assert(hz_dup3(d, r2[0], HZ_O_CLOEXEC) == r2[0] && hz_fcntl(r2[0], HZ_F_GETFD, 0) == HZ_FD_CLOEXEC);
    errno = 0;
    assert(hz_dup2(d, 5) == -1 && errno == EBADF);  /* fd2 must be a shim number */
    errno = 0;
    assert(hz_dup(5) == -1 && errno == ENOSYS);     /* C-library fd */
    hz_close(d); hz_close(r2[0]); hz_close(r2[1]); hz_close(qd);
    assert(hz_read(q[0], buf, 1) == 0);             /* every write end gone */
    hz_close(q[0]);
    PASS("dup / dup2 / dup3");

    /* shutdown on a shim socketpair */
    int ss[2];
    assert(hz_socketpair(HZ_AF_UNIX, HZ_SOCK_STREAM, 0, ss) == 0);
    assert(hz_write(ss[0], "bye", 3) == 3 && hz_shutdown(ss[0], HZ_SHUT_WR) == 0);
    errno = 0;
    assert(hz_write(ss[0], "x", 1) == -1 && errno == EPIPE);
    pf[0] = (struct hz_pollfd){ ss[1], HZ_POLLIN | HZ_POLLOUT, 0 };
    assert(hz_poll(pf, 1, 0) == 1 && pf[0].revents == (HZ_POLLIN | HZ_POLLOUT)); /* half-closed: no HUP */
    assert(hz_read(ss[1], buf, sizeof(buf)) == 3 && hz_read(ss[1], buf, 1) == 0); /* data, then EOF */
    assert(hz_write(ss[1], "back", 4) == 4 && hz_read(ss[0], buf, 4) == 4); /* other direction still open */
    assert(hz_shutdown(ss[1], HZ_SHUT_WR) == 0);
    pf[0] = (struct hz_pollfd){ ss[0], HZ_POLLIN, 0 };
    assert(hz_poll(pf, 1, 0) == 1 && pf[0].revents == (HZ_POLLIN | HZ_POLLHUP));
    errno = 0;
    assert(hz_shutdown(ss[0], 7) == -1 && errno == EINVAL);
    assert(hz_pipe(q) == 0);
    errno = 0;
    assert(hz_shutdown(q[0], HZ_SHUT_RD) == -1 && errno == ENOTSOCK);
    hz_close(ss[0]); hz_close(ss[1]);
    PASS("shutdown");

    /* mixed poll: shim pipe + C-library (BSD) socket */
    SOCKET cli, srv;
    tcp_pair(&cli, &srv);
    struct hz_pollfd mx[2] = { { q[0], HZ_POLLIN, 0 }, { (int)srv, HZ_POLLIN, 0 } };
    assert(hz_poll(mx, 2, 0) == 0 && mx[0].revents == 0 && mx[1].revents == 0);
    QueryPerformanceCounter(&t0);
    assert(hz_poll(mx, 2, 50) == 0);
    assert(ms_since(t0) >= 45);
    late_sock = cli;
    t = test_start(late_send, NULL);
    assert(hz_poll(mx, 2, -1) == 1 && mx[0].revents == 0 && mx[1].revents == HZ_POLLIN);
    test_join(t);
    assert(recv(srv, buf, sizeof(buf), 0) == 3 && !memcmp(buf, "net", 3));
    late_pipe = q[1];
    t = test_start(late_write, NULL);
    QueryPerformanceCounter(&t0);
    assert(hz_poll(mx, 2, 2000) == 1 && mx[0].revents == HZ_POLLIN && mx[1].revents == 0);
    assert(ms_since(t0) < 1000);
    test_join(t);
    assert(hz_read(q[0], buf, sizeof(buf)) == 3);
    mx[1].events = HZ_POLLOUT;
    assert(hz_poll(mx, 2, 0) == 1 && mx[1].revents == HZ_POLLOUT);
    /* only sockets: one blocking wait in the C library */
    struct hz_pollfd so = { (int)srv, HZ_POLLIN, 0 };
    t = test_start(late_send, NULL);
    assert(hz_poll(&so, 1, 2000) == 1 && so.revents == HZ_POLLIN);
    test_join(t);
    assert(recv(srv, buf, sizeof(buf), 0) == 3);
    PASS("mixed poll: shim pipe + socket");

    /* select over both kinds */
    hz_fd_set rs2, ws2;
    HZ_FD_ZERO(&rs2);
    HZ_FD_ZERO(&ws2);
    HZ_FD_SET(q[0], &rs2);
    HZ_FD_SET((int)srv, &rs2);
    HZ_FD_SET((int)cli, &ws2);
    assert(send(cli, "s", 1, 0) == 1);
    Sleep(20);
    assert(hz_select(q[0] + 1, &rs2, &ws2, NULL, NULL) == 2);
    assert(HZ_FD_ISSET((int)srv, &rs2) && !HZ_FD_ISSET(q[0], &rs2) && HZ_FD_ISSET((int)cli, &ws2));
    assert(recv(srv, buf, 1, 0) == 1);
    PASS("select: shim pipe + socket");

    /* fcntl O_NONBLOCK and shutdown on a socket */
    assert(hz_fcntl((int)srv, HZ_F_GETFL, 0) == HZ_O_RDWR);
    assert(hz_fcntl((int)srv, HZ_F_SETFL, HZ_O_RDWR | HZ_O_NONBLOCK) == 0);
    assert(hz_fcntl((int)srv, HZ_F_GETFL, 0) == (HZ_O_RDWR | HZ_O_NONBLOCK));
    assert(recv(srv, buf, 1, 0) == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK);
    assert(hz_shutdown((int)cli, HZ_SHUT_WR) == 0);
    so = (struct hz_pollfd){ (int)srv, HZ_POLLIN, 0 };
    assert(hz_poll(&so, 1, 1000) == 1 && (so.revents & (HZ_POLLIN | HZ_POLLHUP)));
    assert(recv(srv, buf, 1, 0) == 0); /* EOF */
    errno = 0;
    assert(hz_fcntl((int)srv, HZ_F_DUPFD, 0) == -1 && errno == ENOSYS);
    closesocket(cli);
    closesocket(srv);
    hz_close(q[0]); hz_close(q[1]);
    PASS("socket fcntl / shutdown");

    test_stress();
    WSACleanup();
    puts("test_fd: all passed");
    return 0;
}
