/* In-process fds: pipes and AF_UNIX stream socketpairs as ring buffers, SCM_RIGHTS, poll/select
 * (also over C-library fds: BSD sockets), fcntl, dup, shutdown.
 * Everything lives in one process (wineserver is a thread, plan item 2), so passing an fd means
 * passing a reference to its open file description. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "backend.h"
#include "hzposix.h"

#define RING_SIZE 65536 /* Linux pipe default */
#define RIGHTS_Q 16

struct ofd;
/* A poll call waiting: registered (pnode) on every ring it polls, fired by a change on any of them. */
struct poller { hzb_mutex m; hzb_cond c; int fired; };
struct pnode { struct poller *p; struct pnode *next, *prev; };
struct rights { uint64_t pos; size_t len; int n; struct ofd *f[HZ_SCM_MAX_FDS]; }; /* fds sent with bytes [pos, pos+len) */
struct ring {
    uint8_t buf[RING_SIZE];
    size_t head, len;
    uint64_t rd_total;        /* bytes consumed so far; rights are anchored to stream positions */
    int readers, writers;     /* open descriptions on each side */
    int shut_wr, shut_rd;     /* shutdown(): no more writes into / reads out of this ring */
    struct rights q[RIGHTS_Q];
    int qhead, qn;
    struct pnode *pollers;    /* polls waiting on this ring */
    hzb_mutex m;              /* guards everything above */
    hzb_cond cond;            /* readers and writers blocked on this ring */
};
/* Open file description: shared by fds created by SCM_RIGHTS. Pipe ends use one side only.
 * ext >= 0: an in-flight external fd (a dup the port layer made at sendmsg); never in the table.
 * refs: atomic. The table holds one, and so does every call using the description (pin). */
struct ofd { int refs; int nonblock; struct ring *rx, *tx; int ext; void *mem; int64_t memsize;
             void *obj; void (*obj_release)(void *); };
/* obj: an object fd (hz_fd_obj_new, ntsync.c): no rings, no memory; obj_release(obj) runs when the
 * last reference to the description goes, and also tells what kind of object it is. */
/* A memfd (hz_memfd_create): no rings, not external. mem is its arena backing (NULL until
 * hz_ftruncate), memsize its size. */
static int is_memfd(const struct ofd *f) { return f && !f->rx && !f->tx && f->ext < 0 && !f->obj; }

static int (*ext_dup)(int), (*ext_close)(int);

void hz_set_external_fd_ops(int (*dup_fn)(int), int (*close_fn)(int))
{
    ext_dup = dup_fn;
    ext_close = close_fn;
}

/* Locks (boot 1219a: one lock for the whole layer made a convoy of every wineserver message).
 * - lock: the fd table, fdflags and memfd fields. Readers do not take it: pin() looks an fd up
 *   lock-free and takes a reference, which keeps the description and its rings alive.
 * - ring->m: one ring's bytes and state; blocked readers/writers wait on ring->cond.
 * - poller->m: a poll call registers on the rings it polls and a change fires only those
 *   (boot 1219b: a global poll condvar woke every thread in select on every message).
 * Order: lock -> ring->m -> poller->m; fd -> mman. */
static hzb_mutex lock;
static struct ofd *table[HZ_FD_MAX];
static uint8_t fdflags[HZ_FD_MAX]; /* HZ_FD_CLOEXEC, per fd: kept for F_GETFD only, nothing ever execs */

/* r->m held: something on r changed; wake its blocked readers/writers and its polls. */
static void ring_changed(struct ring *r)
{
    hzb_cond_broadcast(&r->cond);
    for (struct pnode *n = r->pollers; n; n = n->next) {
        hzb_mutex_lock(&n->p->m);
        n->p->fired = 1;
        hzb_cond_broadcast(&n->p->c);
        hzb_mutex_unlock(&n->p->m);
    }
}

static int is_os_fd(int fd) { return fd >= 0 && fd < HZ_FD_BASE; }
static int in_range(int fd) { return fd >= HZ_FD_BASE && fd < HZ_FD_BASE + HZ_FD_MAX; }

/* Lock held. */
static struct ofd *get(int fd) { return in_range(fd) ? table[fd - HZ_FD_BASE] : NULL; }

/* The description behind fd with a reference taken (release it with unref), or NULL. No lock:
 * a description is never freed (shortcut: ~56 bytes leak per closed fd, a free list if that grows),
 * so a racing close leaves refs at 0, which this refuses. */
static struct ofd *pin(int fd)
{
    if (!in_range(fd)) return NULL;
    for (;;) {
        struct ofd *f = __atomic_load_n(&table[fd - HZ_FD_BASE], __ATOMIC_ACQUIRE);
        if (!f) return NULL;
        int r = __atomic_load_n(&f->refs, __ATOMIC_ACQUIRE);
        while (r > 0 && !__atomic_compare_exchange_n(&f->refs, &r, r + 1, 1, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE)) {}
        if (r > 0) return f;
        /* closed under us: the table no longer holds it, look again */
    }
}

/* Lock held. */
static void install(int i, struct ofd *f, int cloexec)
{
    fdflags[i] = cloexec ? HZ_FD_CLOEXEC : 0;
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&table[i], f, __ATOMIC_RELEASE);
}

/* Lock held. Every index below free_hint is in use, so the lowest free one is searched from there:
 * with tens of thousands of ntsync fds a scan from 0 on every new fd would be slow. */
static int free_hint;

/* Lock held. Lowest free table index >= from, or -1. */
static int free_slot(int from)
{
    int start = from > free_hint ? from : free_hint;
    for (int i = start; i < HZ_FD_MAX; i++)
        if (!table[i]) {
            if (from <= free_hint) free_hint = i; /* everything in [free_hint, i) was in use */
            return i;
        }
    if (from <= free_hint) free_hint = HZ_FD_MAX;
    return -1;
}

/* Lowest free fd >= min. Lock held. */
static int alloc_fd_from(struct ofd *f, int min, int cloexec)
{
    int i = free_slot(min > HZ_FD_BASE ? min - HZ_FD_BASE : 0);
    if (i < 0) return -1;
    install(i, f, cloexec);
    return HZ_FD_BASE + i;
}

static int alloc_fd(struct ofd *f) { return alloc_fd_from(f, HZ_FD_BASE, 0); }

static void unref(struct ofd *f);

/* A description on one side of r went away. Returns whether r has no description left. */
static int ring_leave(struct ring *r, int writer)
{
    hzb_mutex_lock(&r->m);
    if (writer) r->writers--; else r->readers--;
    int dead = !r->readers && !r->writers;
    ring_changed(r);
    hzb_mutex_unlock(&r->m);
    return dead;
}

static void ring_free(struct ring *r)
{
    /* shortcut: no garbage collection of rights cycles (a socket sent over itself leaks). */
    for (; r->qn; r->qn--, r->qhead = (r->qhead + 1) % RIGHTS_Q)
        for (int i = 0; i < r->q[r->qhead].n; i++) unref(r->q[r->qhead].f[i]);
    free(r);
}

/* Drop a reference; the last one closes the description. Takes no table lock. */
static void unref(struct ofd *f)
{
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL)) return;
    int drop_rx = f->rx && ring_leave(f->rx, 0), drop_tx = f->tx && ring_leave(f->tx, 1);
    if (drop_rx) ring_free(f->rx);
    if (drop_tx) ring_free(f->tx);
    if (f->ext >= 0) ext_close(f->ext); /* never delivered: dropped with its message */
    if (f->mem) hz_shared_free(f->mem); /* a memfd: free its arena backing */
    if (f->obj) f->obj_release(f->obj);
    f->rx = f->tx = NULL;
    f->mem = NULL;
    f->obj = NULL;
    f->ext = -1;
}

int hz_fd_obj_new(void *obj, void (*release)(void *), int cloexec)
{
    struct ofd *f = calloc(1, sizeof(*f));
    if (!f) { errno = ENOMEM; return -1; }
    f->ext = -1;
    f->obj = obj;
    f->obj_release = release;
    hzb_mutex_lock(&lock);
    int fd = alloc_fd_from(f, HZ_FD_BASE, cloexec);
    hzb_mutex_unlock(&lock);
    if (fd < 0) { free(f); errno = EMFILE; return -1; }
    return fd;
}

void *hz_fd_obj_get(int fd, void (*release)(void *), void (*ref)(void *))
{
    struct ofd *f = pin(fd);
    void *obj = f && f->obj && f->obj_release == release ? f->obj : NULL;
    if (obj) ref(obj); /* while pinned: the description cannot release it under us */
    if (f) unref(f);
    return obj;
}

/* Two descriptions over ring a (and b for a socket), installed as out[0] and out[1].
 * Pipe: 0 reads a, 1 writes a. Socket: 0 reads a/writes b, 1 reads b/writes a. */
static int make_pair(int out[2], int flags, int socket)
{
    int nb = (flags & HZ_O_NONBLOCK) != 0; /* O_CLOEXEC: accepted and ignored, there is no exec */
    struct ring *a = calloc(1, sizeof(*a)), *b = socket ? calloc(1, sizeof(*b)) : NULL;
    struct ofd *f0 = calloc(1, sizeof(*f0)), *f1 = calloc(1, sizeof(*f1));
    if (!a || (socket && !b) || !f0 || !f1) {
        free(a); free(b); free(f0); free(f1);
        errno = ENOMEM;
        return -1;
    }
    *f0 = (struct ofd){ 0, nb, a, b, -1, NULL, 0 };
    *f1 = (struct ofd){ 0, nb, b, a, -1, NULL, 0 };
    a->readers = a->writers = 1;
    if (b) b->readers = b->writers = 1;
    int ce = (flags & HZ_O_CLOEXEC) != 0;
    hzb_mutex_lock(&lock);
    int i0 = free_slot(0), i1 = i0 < 0 ? -1 : free_slot(i0 + 1);
    if (i1 >= 0) { install(i0, f0, ce); install(i1, f1, ce); }
    hzb_mutex_unlock(&lock);
    if (i1 < 0) {
        free(a); free(b); free(f0); free(f1);
        errno = EMFILE;
        return -1;
    }
    out[0] = HZ_FD_BASE + i0;
    out[1] = HZ_FD_BASE + i1;
    return 0;
}

int hz_pipe(int fds[2]) { return hz_pipe2(fds, 0); }

int hz_pipe2(int fds[2], int flags)
{
    if (flags & ~(HZ_O_NONBLOCK | HZ_O_CLOEXEC)) { errno = EINVAL; return -1; }
    return make_pair(fds, flags, 0);
}

int hz_socketpair(int domain, int type, int protocol, int sv[2])
{
    if (domain != HZ_AF_UNIX) { errno = EAFNOSUPPORT; return -1; }
    if ((type & ~(HZ_SOCK_NONBLOCK | HZ_SOCK_CLOEXEC)) != HZ_SOCK_STREAM || protocol) { errno = EPROTONOSUPPORT; return -1; }
    return make_pair(sv, type, 1);
}

int hz_close(int fd)
{
    hzb_mutex_lock(&lock);
    struct ofd *f = get(fd);
    if (f) {
        __atomic_store_n(&table[fd - HZ_FD_BASE], NULL, __ATOMIC_RELEASE);
        if (fd - HZ_FD_BASE < free_hint) free_hint = fd - HZ_FD_BASE;
    }
    hzb_mutex_unlock(&lock);
    if (!f) { errno = EBADF; return -1; }
    unref(f);
    return 0;
}

static size_t iov_total(const struct hz_iovec *iov, size_t n)
{
    size_t t = 0;
    for (size_t i = 0; i < n; i++) t += iov[i].iov_len;
    return t;
}

/* f pinned, f->tx->m held. Returns bytes sent or -errno. rights (already referenced) are anchored to the first byte. */
static hz_ssize_t send_locked(struct ofd *f, const struct hz_iovec *iov, size_t iovcnt, struct ofd **rights, int nrights, int dontwait)
{
    struct ring *r = f->tx;
    size_t total = iov_total(iov, iovcnt), sent = 0;
    int nb = dontwait || f->nonblock;
    if (nrights && r->qn == RIGHTS_Q) return -ENOBUFS;
    for (;;) {
        if (!r->readers || r->shut_wr || r->shut_rd) return sent ? (hz_ssize_t)sent : -EPIPE; /* shortcut: no SIGPIPE is raised */
        size_t space = RING_SIZE - r->len;
        size_t need = sent == 0 && total <= HZ_PIPE_BUF ? total : 1; /* small writes are atomic */
        if (space < need || (total && space == 0)) {
            if (nb) return sent ? (hz_ssize_t)sent : -EAGAIN;
            hzb_cond_wait(&r->cond, &r->m, -1);
            continue;
        }
        if (nrights && sent == 0) {
            struct rights *q = &r->q[(r->qhead + r->qn++) % RIGHTS_Q];
            q->pos = r->rd_total + r->len;
            q->len = total;
            q->n = nrights;
            memcpy(q->f, rights, nrights * sizeof(*rights));
        }
        size_t want = total - sent < space ? total - sent : space, off = sent, done = 0;
        for (size_t i = 0; i < iovcnt && done < want; i++) {
            size_t l = iov[i].iov_len;
            if (off >= l) { off -= l; continue; }
            size_t c = l - off < want - done ? l - off : want - done;
            const uint8_t *src = (const uint8_t *)iov[i].iov_base + off;
            for (size_t k = 0; k < c;) { /* copy into the ring, wrapping */
                size_t tail = (r->head + r->len) % RING_SIZE;
                size_t chunk = RING_SIZE - tail < c - k ? RING_SIZE - tail : c - k;
                memcpy(r->buf + tail, src + k, chunk);
                r->len += chunk; k += chunk;
            }
            off = 0; done += c;
        }
        sent += done;
        ring_changed(r); /* before blocking on a full ring too: the reader may be a poller */
        if (sent == total || nb) return (hz_ssize_t)sent;
    }
}

/* f pinned, f->rx->m held. Returns bytes received or -errno; *got receives the rights anchored at the read position. */
static hz_ssize_t recv_locked(struct ofd *f, const struct hz_iovec *iov, size_t iovcnt, struct rights *got, int dontwait)
{
    struct ring *r = f->rx;
    got->n = 0;
    while (!r->len && !(r->qn && r->q[r->qhead].pos == r->rd_total)) {
        if (!r->writers || r->shut_wr || r->shut_rd) return 0;
        if (dontwait || f->nonblock) return -EAGAIN;
        hzb_cond_wait(&r->cond, &r->m, -1);
    }
    size_t avail = r->len;
    if (r->qn && r->q[r->qhead].pos == r->rd_total) {
        *got = r->q[r->qhead];
        if (got->len < avail) avail = got->len; /* like Linux: a read stops after the fd-carrying message */
        r->qhead = (r->qhead + 1) % RIGHTS_Q;
        r->qn--;
    }
    if (r->qn && r->q[r->qhead].pos - r->rd_total < avail) /* never merge into the next fd-carrying message */
        avail = (size_t)(r->q[r->qhead].pos - r->rd_total);
    size_t done = 0;
    for (size_t i = 0; i < iovcnt && done < avail; i++) {
        uint8_t *dst = iov[i].iov_base;
        size_t c = iov[i].iov_len < avail - done ? iov[i].iov_len : avail - done;
        for (size_t k = 0; k < c;) {
            size_t chunk = RING_SIZE - r->head < c - k ? RING_SIZE - r->head : c - k;
            memcpy(dst + k, r->buf + r->head, chunk);
            r->head = (r->head + chunk) % RING_SIZE;
            r->len -= chunk; k += chunk;
        }
        done += c;
    }
    r->rd_total += done;
    ring_changed(r);
    return (hz_ssize_t)done;
}

static hz_ssize_t ret_errno(hz_ssize_t r)
{
    if (r < 0) { errno = (int)-r; return -1; }
    return r;
}

static hz_ssize_t send_pinned(struct ofd *f, const struct hz_iovec *iov, size_t iovcnt, struct ofd **rights, int nrights, int dontwait)
{
    hzb_mutex_lock(&f->tx->m);
    hz_ssize_t r = send_locked(f, iov, iovcnt, rights, nrights, dontwait);
    hzb_mutex_unlock(&f->tx->m);
    return r;
}

static hz_ssize_t recv_pinned(struct ofd *f, const struct hz_iovec *iov, size_t iovcnt, struct rights *got, int dontwait)
{
    hzb_mutex_lock(&f->rx->m);
    hz_ssize_t r = recv_locked(f, iov, iovcnt, got, dontwait);
    hzb_mutex_unlock(&f->rx->m);
    return r;
}

hz_ssize_t hz_write(int fd, const void *buf, size_t n)
{
    struct hz_iovec v = { (void *)buf, n };
    struct ofd *f = pin(fd);
    hz_ssize_t r = !f || !f->tx ? -EBADF : send_pinned(f, &v, 1, NULL, 0, 0);
    if (f) unref(f);
    return ret_errno(r);
}

hz_ssize_t hz_read(int fd, void *buf, size_t n)
{
    struct hz_iovec v = { buf, n };
    struct rights got = { 0 };
    struct ofd *f = pin(fd);
    hz_ssize_t r = !f || !f->rx ? -EBADF : recv_pinned(f, &v, 1, &got, 0);
    for (int i = 0; i < got.n; i++) unref(got.f[i]); /* read() discards passed fds, like Linux */
    if (f) unref(f);
    return ret_errno(r);
}

struct hz_cmsghdr *hz_cmsg_nxthdr(struct hz_msghdr *m, struct hz_cmsghdr *c)
{
    uint8_t *next = (uint8_t *)c + HZ_CMSG_ALIGN(c->cmsg_len), *end = (uint8_t *)m->msg_control + m->msg_controllen;
    return next + sizeof(struct hz_cmsghdr) > end ? NULL : (struct hz_cmsghdr *)next;
}

hz_ssize_t hz_sendmsg(int fd, const struct hz_msghdr *msg, int flags)
{
    struct ofd *rights[HZ_SCM_MAX_FDS];
    int n = 0;
    hz_ssize_t r = 0;
    for (struct hz_cmsghdr *c = HZ_CMSG_FIRSTHDR(msg); c && !r; c = hz_cmsg_nxthdr((struct hz_msghdr *)msg, c)) {
        if (c->cmsg_level != HZ_SOL_SOCKET || c->cmsg_type != HZ_SCM_RIGHTS || c->cmsg_len < HZ_CMSG_LEN(0)) { r = -EINVAL; break; }
        int cnt = (int)((c->cmsg_len - HZ_CMSG_LEN(0)) / sizeof(int));
        const int *fds = (const int *)HZ_CMSG_DATA(c);
        for (int i = 0; i < cnt && !r; i++) {
            struct ofd *f;
            if (n == HZ_SCM_MAX_FDS) r = -EINVAL;
            else if ((f = pin(fds[i]))) rights[n++] = f; /* the pin is the in-flight reference */
            else if (fds[i] < 0 || in_range(fds[i]) || !ext_dup) r = -EBADF;
            else if (!(f = calloc(1, sizeof(*f)))) r = -ENOMEM;
            else if ((errno = 0, f->ext = ext_dup(fds[i])) < 0) { r = errno ? -errno : -EBADF; free(f); }
            else { f->refs = 1; rights[n++] = f; }
        }
    }
    struct ofd *self = r ? NULL : pin(fd);
    if (!r) r = !self ? -EBADF : !(self->rx && self->tx) ? -ENOTSOCK : 0;
    if (!r) r = send_pinned(self, msg->msg_iov, msg->msg_iovlen, rights, n, flags & HZ_MSG_DONTWAIT);
    if (self) unref(self);
    if (r < 0) /* the rights were not queued: drop the references taken above */
        for (int i = 0; i < n; i++) unref(rights[i]);
    return ret_errno(r);
}

hz_ssize_t hz_recvmsg(int fd, struct hz_msghdr *msg, int flags)
{
    struct rights got = { 0 };
    size_t room = msg->msg_controllen;
    msg->msg_flags = 0;
    msg->msg_controllen = 0;
    struct ofd *self = pin(fd);
    hz_ssize_t r = !self ? -EBADF : !(self->rx && self->tx) ? -ENOTSOCK
                 : recv_pinned(self, msg->msg_iov, msg->msg_iovlen, &got, flags & HZ_MSG_DONTWAIT);
    if (self) unref(self);
    if (r >= 0 && got.n) {
        int fit = room < HZ_CMSG_LEN(0) ? 0 : (int)((room - HZ_CMSG_LEN(0)) / sizeof(int)), installed = 0;
        int *out = (int *)HZ_CMSG_DATA(msg->msg_control);
        hzb_mutex_lock(&lock);
        for (int i = 0; i < got.n; i++) {
            struct ofd *f = got.f[i];
            int nfd = i >= fit ? -1 : f->ext >= 0 ? f->ext : alloc_fd(f);
            if (nfd >= 0) { out[installed++] = nfd; f->ext = -1; } /* the external dup now belongs to the receiver */
            else msg->msg_flags |= HZ_MSG_CTRUNC;
        }
        hzb_mutex_unlock(&lock);
        for (int i = 0; i < got.n; i++) unref(got.f[i]); /* the in-flight reference; the new fd holds its own */
        if (installed) {
            struct hz_cmsghdr *c = msg->msg_control;
            c->cmsg_len = HZ_CMSG_LEN(installed * sizeof(int));
            c->cmsg_level = HZ_SOL_SOCKET;
            c->cmsg_type = HZ_SCM_RIGHTS;
            msg->msg_controllen = HZ_CMSG_SPACE(installed * sizeof(int));
        }
    }
    return ret_errno(r);
}

/* f pinned (NULL: a bad fd). Takes the rings' locks one at a time. */
static short revents(struct ofd *f, short events)
{
    short rev = 0;
    if (!f) return HZ_POLLNVAL;
    struct ring *rx = f->rx, *tx = f->tx;
    int rx_data = 0, rx_done = 0, rx_orphan = 0, tx_room = 0, tx_done = 0, tx_orphan = 0;
    if (rx) {
        hzb_mutex_lock(&rx->m);
        rx_data = rx->len || (rx->qn && rx->q[rx->qhead].pos == rx->rd_total);
        rx_orphan = !rx->writers;
        rx_done = rx_orphan || rx->shut_wr || rx->shut_rd;
        hzb_mutex_unlock(&rx->m);
    }
    if (tx) {
        hzb_mutex_lock(&tx->m);
        tx_room = tx->len < RING_SIZE;
        tx_orphan = !tx->readers;
        tx_done = tx_orphan || tx->shut_rd || tx->shut_wr;
        hzb_mutex_unlock(&tx->m);
    }
    if (rx && tx) { /* socket: HUP only when both directions are done, as on Linux */
        if (rx_data || rx_done) rev |= HZ_POLLIN;
        if (rx_done && tx_done) rev |= HZ_POLLHUP;
        else if (!tx_done && tx_room) rev |= HZ_POLLOUT;
    } else if (rx) {
        if (rx_data) rev |= HZ_POLLIN;
        if (rx_orphan) rev |= HZ_POLLHUP;
    } else if (tx) {
        if (tx_orphan) rev |= HZ_POLLERR;
        else if (tx_room) rev |= HZ_POLLOUT;
    }
    return rev & (events | HZ_POLLERR | HZ_POLLHUP | HZ_POLLNVAL);
}

/* The shim side of one poll call: its fds pinned for the whole call (so their rings stay alive)
 * and the poller registered on each of their rings. */
struct shim_set { size_t nfds; struct ofd **f; struct pnode *nodes; struct poller p; };

static int shim_begin(struct shim_set *s, const struct hz_pollfd *fds, size_t nfds)
{
    memset(s, 0, sizeof(*s));
    s->nfds = nfds;
    s->f = calloc(nfds ? nfds : 1, sizeof(*s->f));
    s->nodes = calloc(nfds ? 2 * nfds : 1, sizeof(*s->nodes));
    if (!s->f || !s->nodes) { free(s->f); free(s->nodes); errno = ENOMEM; return -1; }
    for (size_t i = 0; i < nfds; i++) {
        if (is_os_fd(fds[i].fd) || fds[i].fd < 0 || !(s->f[i] = pin(fds[i].fd))) continue;
        struct ring *rings[2] = { s->f[i]->rx, s->f[i]->tx };
        for (int k = 0; k < 2; k++) {
            struct pnode *n = &s->nodes[2 * i + k];
            if (!rings[k]) continue;
            n->p = &s->p;
            hzb_mutex_lock(&rings[k]->m);
            n->next = rings[k]->pollers;
            if (n->next) n->next->prev = n;
            rings[k]->pollers = n;
            hzb_mutex_unlock(&rings[k]->m);
        }
    }
    return 0;
}

static void shim_end(struct shim_set *s)
{
    for (size_t i = 0; i < s->nfds; i++) {
        if (!s->f[i]) continue;
        struct ring *rings[2] = { s->f[i]->rx, s->f[i]->tx };
        for (int k = 0; k < 2; k++) {
            struct pnode *n = &s->nodes[2 * i + k];
            if (!rings[k] || !n->p) continue;
            hzb_mutex_lock(&rings[k]->m);
            if (n->prev) n->prev->next = n->next; else rings[k]->pollers = n->next;
            if (n->next) n->next->prev = n->prev;
            hzb_mutex_unlock(&rings[k]->m);
        }
        unref(s->f[i]);
    }
    free(s->f);
    free(s->nodes);
}

/* Fill revents of the shim entries (C-library fds are skipped). Returns how many are set. Clears
 * fired first, so a change after this scan fires the wait that follows. */
static int shim_scan(struct shim_set *s, struct hz_pollfd *fds)
{
    int n = 0;
    hzb_mutex_lock(&s->p.m);
    s->p.fired = 0;
    hzb_mutex_unlock(&s->p.m);
    for (size_t i = 0; i < s->nfds; i++)
        if (!is_os_fd(fds[i].fd) && fds[i].fd >= 0 && (fds[i].revents = revents(s->f[i], fds[i].events))) n++;
    return n;
}

/* Wait until a polled ring changes. 0 when one did, 1 on timeout (timeout_ns < 0: none). */
static int shim_wait(struct shim_set *s, int64_t timeout_ns)
{
    int r = 0;
    hzb_mutex_lock(&s->p.m);
    if (!s->p.fired) r = hzb_cond_wait(&s->p.c, &s->p.m, timeout_ns); /* one wait: a spurious wake just rescans */
    hzb_mutex_unlock(&s->p.m);
    return r;
}

static int shim_poll(struct hz_pollfd *fds, size_t nfds, int timeout_ms)
{
    uint64_t deadline = hzb_now_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000;
    struct shim_set s;
    int n;
    if (shim_begin(&s, fds, nfds)) return -1;
    for (;;) {
        n = shim_scan(&s, fds);
        if (n || timeout_ms == 0) break;
        int64_t wait = -1;
        if (timeout_ms > 0) {
            uint64_t now = hzb_now_ns();
            if (now >= deadline) break;
            wait = (int64_t)(deadline - now);
        }
        shim_wait(&s, wait);
    }
    shim_end(&s);
    return n;
}

int hz_poll(struct hz_pollfd *fds, size_t nfds, int timeout_ms)
{
    size_t nos = 0, nshim = 0;
    for (size_t i = 0; i < nfds; i++) {
        fds[i].revents = 0;
        if (is_os_fd(fds[i].fd)) nos++;
        else if (fds[i].fd >= 0) nshim++;
    }
    if (!nos) return shim_poll(fds, nfds, timeout_ms);

    /* C-library fds go to the C library's poll as one compact array. */
    struct hz_pollfd stackbuf[16], *os = nos <= 16 ? stackbuf : malloc(nos * sizeof(*os));
    if (!os) { errno = ENOMEM; return -1; }
    for (size_t i = 0, k = 0; i < nfds; i++)
        if (is_os_fd(fds[i].fd)) os[k++] = (struct hz_pollfd){ fds[i].fd, fds[i].events, 0 };

    int n;
    if (!nshim) {
        n = hzb_os_poll(os, nos, timeout_ms); /* one blocking wait in the kernel */
    } else {
        /* Both kinds: there is no object that wakes a BSD poll from our condvar, so slice. Each round
         * polls the sockets without waiting, then sleeps on the shim poller (a shim change wakes it
         * at once) for the slice. shortcut: socket readiness can lag by up to the slice; a wakeup
         * socket (loopback) the shim writes to would remove that. */
        uint64_t deadline = hzb_now_ns() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * 1000000;
        int64_t slice = 1000000;
        struct shim_set s;
        if (shim_begin(&s, fds, nfds)) { if (os != stackbuf) free(os); return -1; }
        for (;;) {
            n = shim_scan(&s, fds);
            int m = hzb_os_poll(os, nos, 0);
            if (m < 0) { n = -1; break; }
            n += m;
            if (n || timeout_ms == 0) break;
            int64_t wait = slice;
            if (timeout_ms > 0) {
                uint64_t now = hzb_now_ns();
                wait = now >= deadline ? 0 : (int64_t)(deadline - now) < slice ? (int64_t)(deadline - now) : slice;
            }
            if (wait <= 0) break;
            if (shim_wait(&s, wait) == 0) slice = 1000000; /* something moved: stay sharp */
            else if (slice < (int64_t)HZ_POLL_SLICE_MAX_MS * 1000000) slice *= 2;
        }
        shim_end(&s);
    }
    if (n >= 0) {
        n = 0;
        for (size_t i = 0, k = 0; i < nfds; i++) {
            if (is_os_fd(fds[i].fd)) fds[i].revents = os[k++].revents;
            if (fds[i].revents) n++;
        }
    }
    if (os != stackbuf) free(os);
    return n;
}

int hz_select(int nfds, hz_fd_set *rs, hz_fd_set *ws, hz_fd_set *es, struct hz_timeval *tv)
{
    if (nfds < 0 || nfds > HZ_FD_SETSIZE) { errno = EINVAL; return -1; }
    struct hz_pollfd *p = malloc((size_t)(nfds ? nfds : 1) * sizeof(*p));
    if (!p) { errno = ENOMEM; return -1; }
    size_t n = 0;
    for (int fd = 0; fd < nfds; fd++) {
        short ev = (short)((rs && HZ_FD_ISSET(fd, rs) ? HZ_POLLIN : 0) | (ws && HZ_FD_ISSET(fd, ws) ? HZ_POLLOUT : 0) |
                           (es && HZ_FD_ISSET(fd, es) ? HZ_POLLPRI : 0));
        if (ev) p[n++] = (struct hz_pollfd){ fd, ev, 0 };
    }
    int timeout = tv ? (int)(tv->tv_sec * 1000 + (tv->tv_usec + 999) / 1000) : -1;
    int ret = hz_poll(p, n, timeout), count = 0;
    for (size_t i = 0; i < n && ret >= 0; i++)
        if (p[i].revents & HZ_POLLNVAL) { errno = EBADF; ret = -1; }
    for (size_t i = 0; i < n && ret > 0; i++) {
        int fd = p[i].fd;
        short re = p[i].revents;
        if (rs && HZ_FD_ISSET(fd, rs)) { if (re & (HZ_POLLIN | HZ_POLLHUP | HZ_POLLERR)) count++; else HZ_FD_CLR(fd, rs); }
        if (ws && HZ_FD_ISSET(fd, ws)) { if (re & (HZ_POLLOUT | HZ_POLLERR)) count++; else HZ_FD_CLR(fd, ws); }
        if (es && HZ_FD_ISSET(fd, es)) { if (re & HZ_POLLPRI) count++; else HZ_FD_CLR(fd, es); }
    }
    if (ret == 0) {
        if (rs) HZ_FD_ZERO(rs);
        if (ws) HZ_FD_ZERO(ws);
        if (es) HZ_FD_ZERO(es);
    }
    free(p);
    return ret > 0 ? count : ret;
}

int hz_fcntl(int fd, int cmd, int arg)
{
    if (is_os_fd(fd)) {
        switch (cmd) {
        case HZ_F_GETFL: return hzb_os_getfl(fd);
        case HZ_F_SETFL: return hzb_os_setfl(fd, arg);
        case HZ_F_GETFD: return 0;
        case HZ_F_SETFD: return 0;
        case HZ_F_DUPFD: case HZ_F_DUPFD_CLOEXEC: errno = ENOSYS; return -1;
        default: errno = EINVAL; return -1;
        }
    }
    int ret = -1, err = 0;
    hzb_mutex_lock(&lock);
    struct ofd *f = get(fd);
    if (!f) err = EBADF;
    else switch (cmd) {
    case HZ_F_GETFL:
        ret = (f->rx && f->tx ? HZ_O_RDWR : f->tx ? HZ_O_WRONLY : HZ_O_RDONLY) | (f->nonblock ? HZ_O_NONBLOCK : 0);
        break;
    case HZ_F_SETFL: /* per open file description, like Linux: dup'ed fds see it too */
        f->nonblock = (arg & HZ_O_NONBLOCK) != 0;
        for (int s = 0; s < 2; s++) { /* a blocked reader or writer of this description re-checks */
            struct ring *r = s ? f->tx : f->rx;
            if (!r) continue;
            hzb_mutex_lock(&r->m);
            hzb_cond_broadcast(&r->cond);
            hzb_mutex_unlock(&r->m);
        }
        ret = 0;
        break;
    case HZ_F_GETFD: ret = fdflags[fd - HZ_FD_BASE]; break;
    case HZ_F_SETFD: fdflags[fd - HZ_FD_BASE] = (uint8_t)(arg & HZ_FD_CLOEXEC); ret = 0; break;
    case HZ_F_DUPFD: case HZ_F_DUPFD_CLOEXEC:
        if (arg < 0 || arg >= HZ_FD_BASE + HZ_FD_MAX) { err = EINVAL; break; }
        if ((ret = alloc_fd_from(f, arg, cmd == HZ_F_DUPFD_CLOEXEC)) < 0) err = EMFILE;
        break;
    default: err = EINVAL;
    }
    hzb_mutex_unlock(&lock);
    if (err) { errno = err; return -1; }
    return ret;
}

int hz_dup(int fd)
{
    if (is_os_fd(fd)) { errno = ENOSYS; return -1; }
    return hz_fcntl(fd, HZ_F_DUPFD, HZ_FD_BASE);
}

static int dup_to(int fd, int fd2, int flags, int is_dup3)
{
    if (is_os_fd(fd)) { errno = ENOSYS; return -1; }
    if (flags & ~HZ_O_CLOEXEC) { errno = EINVAL; return -1; }
    int err = 0;
    hzb_mutex_lock(&lock);
    struct ofd *f = get(fd), *old = NULL;
    if (!f || fd2 < HZ_FD_BASE || fd2 >= HZ_FD_BASE + HZ_FD_MAX) err = EBADF;
    else if (fd == fd2) err = is_dup3 ? EINVAL : 0; /* dup2(fd, fd) returns fd; dup3 refuses */
    else {
        old = table[fd2 - HZ_FD_BASE];
        install(fd2 - HZ_FD_BASE, f, flags & HZ_O_CLOEXEC); /* atomic replace, as dup2 is */
    }
    hzb_mutex_unlock(&lock);
    if (old) unref(old);
    if (err) { errno = err; return -1; }
    return fd2;
}

int hz_dup2(int fd, int fd2) { return dup_to(fd, fd2, 0, 0); }
int hz_dup3(int fd, int fd2, int flags) { return dup_to(fd, fd2, flags, 1); }

int hz_shutdown(int fd, int how)
{
    if (how < HZ_SHUT_RD || how > HZ_SHUT_RDWR) { errno = EINVAL; return -1; }
    if (is_os_fd(fd)) return hzb_os_shutdown(fd, how);
    int err = 0;
    struct ofd *f = pin(fd);
    if (!f) err = EBADF;
    else if (!(f->rx && f->tx)) err = ENOTSOCK;
    else {
        /* Affects the socket, so every fd sharing it (dup, SCM_RIGHTS): the flags live on the rings. */
        hzb_mutex_lock(&f->rx->m);
        if (how != HZ_SHUT_WR) f->rx->shut_rd = 1;
        ring_changed(f->rx);
        hzb_mutex_unlock(&f->rx->m);
        hzb_mutex_lock(&f->tx->m);
        if (how != HZ_SHUT_RD) f->tx->shut_wr = 1;
        ring_changed(f->tx);
        hzb_mutex_unlock(&f->tx->m);
    }
    if (f) unref(f);
    if (err) { errno = err; return -1; }
    return 0;
}

int hz_memfd_create(const char *name, unsigned int flags)
{
    (void)name;
    if (flags & ~HZ_MFD_CLOEXEC) { errno = EINVAL; return -1; }
    struct ofd *f = calloc(1, sizeof(*f));
    if (!f) { errno = ENOMEM; return -1; }
    f->ext = -1; /* not an in-flight external fd (calloc gives 0, which would read as fd 0) */
    hzb_mutex_lock(&lock);
    int fd = alloc_fd_from(f, HZ_FD_BASE, (flags & HZ_MFD_CLOEXEC) != 0);
    hzb_mutex_unlock(&lock);
    if (fd < 0) { free(f); errno = EMFILE; return -1; }
    return fd;
}

/* Only memfds; a newlib file's ftruncate is the C library's. shortcut: the size is set once, from 0
 * to a positive value, as Wine does before mapping; any later change gives ENOTSUP. */
int hz_ftruncate(int fd, int64_t length)
{
    if (length <= 0) { errno = EINVAL; return -1; }
    int err = 0;
    hzb_mutex_lock(&lock); /* held across hz_shared_alloc: lock order is fd -> mman, never the reverse */
    struct ofd *f = get(fd);
    if (!is_memfd(f)) err = f ? EINVAL : EBADF;
    else if (f->memsize == length) err = 0; /* idempotent */
    else if (f->mem) err = ENOTSUP;
    else {
        void *p = hz_shared_alloc((size_t)length); /* mman's lock; the anonymous path never re-enters fd.c */
        if (!p) err = errno;
        else { f->mem = p; f->memsize = length; }
    }
    hzb_mutex_unlock(&lock);
    if (err) errno = err;
    return err ? -1 : 0;
}

int hz_memfd_backing(int fd, void **base, int64_t *size)
{
    hzb_mutex_lock(&lock);
    struct ofd *f = get(fd);
    int ok = is_memfd(f);
    if (ok) { *base = f->mem; *size = f->memsize; }
    hzb_mutex_unlock(&lock);
    return ok;
}

/* pread/pwrite on a memfd memcpy its arena backing; any other shim fd is a pipe (no position) -> ESPIPE.
 * The wineserver seeds a shared mapping's initial bytes this way (server/mapping.c, via horizon_pwrite). */
static hz_ssize_t memfd_io(int fd, void *buf, size_t n, int64_t off, int write)
{
    hzb_mutex_lock(&lock);
    struct ofd *f = get(fd);
    hz_ssize_t r;
    if (!f) r = -EBADF;
    else if (!is_memfd(f)) r = -ESPIPE;
    else if (off < 0) r = -EINVAL;
    else if (off >= f->memsize) r = write ? -EINVAL : 0;          /* write past end fails; read at end = EOF */
    else if (write && (int64_t)n > f->memsize - off) r = -EINVAL;  /* a memfd's size is fixed after ftruncate */
    else {
        if (!write && (int64_t)n > f->memsize - off) n = (size_t)(f->memsize - off);
        if (write) memcpy((uint8_t *)f->mem + off, buf, n);
        else memcpy(buf, (uint8_t *)f->mem + off, n);
        r = (hz_ssize_t)n;
    }
    hzb_mutex_unlock(&lock);
    return ret_errno(r);
}

hz_ssize_t hz_pread(int fd, void *buf, size_t n, int64_t off) { return memfd_io(fd, buf, n, off, 0); }
hz_ssize_t hz_pwrite(int fd, const void *buf, size_t n, int64_t off) { return memfd_io(fd, (void *)buf, n, off, 1); }
