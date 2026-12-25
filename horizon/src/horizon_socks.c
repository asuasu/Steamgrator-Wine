/* horizon_socks.c: the game's Internet traffic through the PC (SOCKS5, Steamgrator Proxy).
 *
 * The console only reaches the LAN; the user's PC runs Steamgrator Proxy. The console as a whole gets no
 * Internet, but Wine's sockets (the game's Winsock) do: TCP connects and UDP datagrams to addresses
 * outside the LAN go through the PC's SOCKS5 server, transparently. LAN (RFC 1918, link-local),
 * loopback, multicast and broadcast destinations stay direct, which also keeps Steamgrator's own
 * HTTP CONNECT traffic to the PC (STEAMGRATOR_PROXY) direct. Nothing is emulated or altered: the game
 * talks to its real servers, only routed.
 *
 * Configuration: STEAMGRATOR_SOCKS=host:port (an IPv4 address), "off" (or "0", or empty) disables it.
 * Unset: STEAMGRATOR_PROXY's host, port 1080. Neither: off.
 *
 * - TCP (horizon_connect): the socket connects to the SOCKS server instead; a thread does the SOCKS5
 *   CONNECT handshake (the wineserver, which calls connect, must not block), and until it ends the
 *   socket is hidden from poll (horizon_socks_poll), so Wine sees it writable only once the tunnel
 *   is up. getsockopt(SO_ERROR) then reports the handshake's result, getpeername the destination.
 * - UDP (horizon_socks_sendmsg/recvmsg): the first datagram to a non-LAN address opens a UDP
 *   ASSOCIATE (its TCP control connection lives as long as the socket); datagrams to non-LAN addresses
 *   go to the relay with the SOCKS UDP header, datagrams from the relay are unwrapped. A UDP connect
 *   to a non-LAN address is kept here (the BSD socket stays unconnected) and applied on send/recv.
 * - Names (horizon_getaddrinfo): resolved by the PC (Tor's SOCKS5 RESOLVE extension, command 0xF0,
 *   which proxy.py implements), so the console needs no Internet DNS; the console's own resolver is
 *   the fallback (LAN names). Why not SOCKS domain-name CONNECT: Winsock code resolves first and then
 *   connects or sends to an address, so the names never reach connect.
 * State is per socket (libsysbase handle: dup'ed fds, as the wineserver and ntdll hold, share it).
 * Compiled without horizon.h: connect/poll/sendmsg/... here are libounce's. No fault handling. */
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/iosupport.h>
#include <sys/socket.h>
#include <hzposix.h>

#define IS_SHIM(fd) ((fd) >= HZ_FD_BASE && (fd) < HZ_FD_BASE + HZ_FD_MAX)
#define POLL_SLICE_MS 10     /* poll's longest sleep while a handshake hides a socket */
#define CONNECT_MS    20000  /* proxy connect + SOCKS reply (the PC's own connect waits up to 15 s) */
#define CONTROL_MS    3000   /* UDP ASSOCIATE and RESOLVE: a LAN round trip */

struct redir
{
    struct redir *next;
    void *key;
    int udp;
    /* TCP */
    int connecting;          /* handshake running: hidden from poll */
    int err;                 /* its result (errno), 0 = tunnel up */
    struct sockaddr_in dest;
    /* UDP */
    int ctl;                 /* the association's TCP control connection, -1 none */
    struct sockaddr_in relay;
    uint64_t retry_at, check_at;
    int associating, closed; /* an associate() is running; the socket was closed meanwhile */
    int has_peer;            /* a UDP connect to a non-LAN address */
    struct sockaddr_in peer;
};

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int enabled;
static struct sockaddr_in socks_addr;
static char socks_name[32];
static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static struct redir *list;  /* L */
static int handshaking;     /* atomic: TCP handshakes running */

static uint64_t now_ms( void )
{
    struct timespec ts;
    clock_gettime( CLOCK_MONOTONIC, &ts );
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static const char *ip4( const struct sockaddr_in *a, char *buf, size_t n )
{
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop( AF_INET, &a->sin_addr, ip, sizeof(ip) );
    snprintf( buf, n, "%s:%u", ip, ntohs( a->sin_port ) );
    return buf;
}

static void init( void )
{
    const char *s = getenv( "STEAMGRATOR_SOCKS" ), *p = getenv( "STEAMGRATOR_PROXY" ), *c;
    char host[64];
    int port = 1080;

    if (s && (!*s || !strcmp( s, "0" ) || !strcasecmp( s, "off" )))
    {
        fprintf( stderr, "horizon socks: off (STEAMGRATOR_SOCKS=%s): the game reaches the LAN only\n", s );
        return;
    }
    if (!s && !p) return;  /* no PC to go through */
    if (!s) s = p;
    if (!(c = strrchr( s, ':' )) || (size_t)(c - s) >= sizeof(host))
    {
        if (s == p) return;
        fprintf( stderr, "horizon socks: STEAMGRATOR_SOCKS=%s is not host:port: off\n", s );
        return;
    }
    memcpy( host, s, c - s );
    host[c - s] = 0;
    if (s != p) port = atoi( c + 1 );
    memset( &socks_addr, 0, sizeof(socks_addr) );
    socks_addr.sin_family = AF_INET;
    socks_addr.sin_port = htons( (uint16_t)port );
    if (port <= 0 || port > 65535 || inet_pton( AF_INET, host, &socks_addr.sin_addr ) != 1)
    {
        fprintf( stderr, "horizon socks: %s:%d is not an IPv4 address and port: off\n", host, port );
        return;
    }
    ip4( &socks_addr, socks_name, sizeof(socks_name) );
    enabled = 1;
    fprintf( stderr, "horizon socks: the game's connections outside the LAN go through SOCKS5 %s%s\n", socks_name,
             getenv( "STEAMGRATOR_SOCKS" ) ? "" : " (STEAMGRATOR_PROXY's host, port 1080)" );
}

static int on( void )
{
    pthread_once( &once, init );
    return enabled;
}

/* stays on the LAN: private, link-local, loopback, this-network, multicast, broadcast; and the PC */
static int is_local( const struct sockaddr_in *a )
{
    uint32_t ip = ntohl( a->sin_addr.s_addr );
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 24) == 0 || (ip >> 20) == 0xac1 ||
           (ip >> 16) == 0xc0a8 || (ip >> 16) == 0xa9fe || (ip >> 28) == 0xe || ip == 0xffffffffu ||
           a->sin_addr.s_addr == socks_addr.sin_addr.s_addr;
}

static int outside( const struct sockaddr *sa, socklen_t len )
{
    return sa && len >= (socklen_t)sizeof(struct sockaddr_in) && sa->sa_family == AF_INET &&
           !is_local( (const struct sockaddr_in *)sa );
}

static void *key_of( int fd )
{
    __handle *h = __get_handle( fd );
    return h ? (void *)h : (void *)(intptr_t)(fd + 1);
}

/* the handle's last fd: the socket goes away with this close */
static int last_ref( int fd )
{
    __handle *h = __get_handle( fd );
    return !h || h->refcount <= 1;
}

static struct redir *find( void *key )  /* L */
{
    struct redir *r;
    for (r = list; r; r = r->next) if (r->key == key) return r;
    return NULL;
}

static void drop( struct redir *r )  /* L */
{
    struct redir **p;
    for (p = &list; *p; p = &(*p)->next) if (*p == r) { *p = r->next; break; }
    if (r->ctl >= 0) close( r->ctl );
    free( r );
}

static struct redir *get_or_add( int fd, int udp )  /* L */
{
    void *key = key_of( fd );
    struct redir *r = find( key );
    if (r) return r;
    if (!(r = calloc( 1, sizeof(*r) ))) return NULL;
    r->key = key;
    r->udp = udp;
    r->ctl = -1;
    r->next = list;
    __atomic_store_n( &list, r, __ATOMIC_RELEASE );
    return r;
}

static int socket_type( int fd )
{
    int type = 0;
    socklen_t len = sizeof(type);
    return getsockopt( fd, SOL_SOCKET, SO_TYPE, &type, &len ) ? -1 : type;
}

/* ---- blocking helpers on a non-blocking socket, with a deadline ------------------------------ */

static int wait_fd( int fd, short ev, uint64_t deadline )
{
    for (;;)
    {
        struct pollfd p = { fd, ev, 0 };
        uint64_t now = now_ms();
        int r;
        if (now >= deadline) { errno = ETIMEDOUT; return -1; }
        r = poll( &p, 1, (int)(deadline - now) );
        if (r > 0) return 0;
        if (r < 0 && errno != EINTR) return -1;
    }
}

static int send_all( int fd, const void *buf, size_t n, uint64_t deadline )
{
    const char *p = buf;
    while (n)
    {
        ssize_t r = send( fd, p, n, 0 );
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
        if (wait_fd( fd, POLLOUT, deadline )) return -1;
    }
    return 0;
}

/* exactly n bytes: what follows the SOCKS reply is the tunnel's and stays in the socket */
static int recv_all( int fd, void *buf, size_t n, uint64_t deadline )
{
    char *p = buf;
    while (n)
    {
        ssize_t r = recv( fd, p, n, 0 );
        if (r > 0) { p += r; n -= (size_t)r; continue; }
        if (!r) { errno = ECONNRESET; return -1; }
        if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return -1;
        if (wait_fd( fd, POLLIN, deadline )) return -1;
    }
    return 0;
}

static int rep_errno( unsigned rep )
{
    switch (rep)
    {
    case 2: return EACCES;        /* not allowed by the ruleset */
    case 3: return ENETUNREACH;
    case 4: return EHOSTUNREACH;
    case 6: return ETIMEDOUT;     /* TTL expired */
    case 7: case 8: return EOPNOTSUPP;
    default: return ECONNREFUSED;
    }
}

/* after the greeting: one request, its reply up to the bound address. 0 or an errno. */
static int socks_request( int fd, const unsigned char *req, size_t len, struct sockaddr_in *bound, uint64_t deadline )
{
    unsigned char hello[3] = { 5, 1, 0 }, buf[262];
    size_t alen;

    if (send_all( fd, hello, sizeof(hello), deadline ) || send_all( fd, req, len, deadline )) return errno;
    if (recv_all( fd, buf, 2, deadline )) return errno;
    if (buf[0] != 5 || buf[1] != 0) return EPROTO;
    if (recv_all( fd, buf, 4, deadline )) return errno;
    if (buf[0] != 5) return EPROTO;
    if (buf[1]) return rep_errno( buf[1] );
    switch (buf[3])
    {
    case 1: alen = 4; break;
    case 4: alen = 16; break;
    case 3: if (recv_all( fd, buf + 4, 1, deadline )) return errno; alen = buf[4]; break;
    default: return EPROTO;
    }
    if (recv_all( fd, buf + 8, alen + 2, deadline )) return errno;
    if (bound)
    {
        memset( bound, 0, sizeof(*bound) );
        bound->sin_family = AF_INET;
        if (buf[3] == 1) memcpy( &bound->sin_addr, buf + 8, 4 );
        memcpy( &bound->sin_port, buf + 8 + alen, 2 );
    }
    return 0;
}

/* a new blocking-style (non-blocking + deadline) TCP connection to the SOCKS server, or -1 */
static int dial( uint64_t deadline )
{
    int fd = socket( AF_INET, SOCK_STREAM, 0 ), err = 0;
    socklen_t len = sizeof(err);
    if (fd < 0) return -1;
    fcntl( fd, F_SETFL, fcntl( fd, F_GETFL, 0 ) | O_NONBLOCK );
    if (connect( fd, (struct sockaddr *)&socks_addr, sizeof(socks_addr) ) &&
        (errno != EINPROGRESS || wait_fd( fd, POLLOUT, deadline ) ||
         getsockopt( fd, SOL_SOCKET, SO_ERROR, &err, &len ) || (err && (errno = err))))
    {
        int e = errno;
        close( fd );
        errno = e;
        return -1;
    }
    return fd;
}

static void socks_unreachable( const char *what, int err )
{
    fprintf( stderr, "horizon socks: SOCKS5 endpoint %s unreachable (%s): %s failed. Is Steamgrator Proxy open on the PC?\n",
             socks_name, strerror( err ), what );
}

/* ---- TCP ----------------------------------------------------------------------------------- */

struct handshake { int fd; void *key; struct sockaddr_in dest; };

static void *handshake_main( void *arg )
{
    struct handshake *h = arg;
    uint64_t deadline = now_ms() + CONNECT_MS;
    unsigned char req[10] = { 5, 1, 0, 1 };
    int err = 0;
    socklen_t len = sizeof(err);
    char d[32];
    struct redir *r;

    memcpy( req + 4, &h->dest.sin_addr, 4 );
    memcpy( req + 8, &h->dest.sin_port, 2 );
    if (wait_fd( h->fd, POLLOUT, deadline ) || getsockopt( h->fd, SOL_SOCKET, SO_ERROR, &err, &len )) err = errno;
    if (err) socks_unreachable( "tcp connect", err );
    else if ((err = socks_request( h->fd, req, sizeof(req), NULL, deadline )))
        fprintf( stderr, "horizon socks: tcp %s: refused through the PC (%s)\n", ip4( &h->dest, d, sizeof(d) ), strerror( err ) );
    if (err) shutdown( h->fd, SHUT_RDWR );  /* Wine sees the hangup, then SO_ERROR */

    pthread_mutex_lock( &L );
    if ((r = find( h->key )))
    {
        r->err = err;
        r->connecting = 0;
        if (r->closed || last_ref( h->fd )) drop( r );  /* the game closed it meanwhile */
    }
    __atomic_sub_fetch( &handshaking, 1, __ATOMIC_RELEASE );
    pthread_mutex_unlock( &L );
    close( h->fd );
    free( h );
    return NULL;
}

int horizon_connect( int fd, const struct sockaddr *addr, socklen_t len )
{
    struct handshake *h;
    struct redir *r;
    pthread_t t;
    pthread_attr_t attr;
    int type, ret, e;
    char d[32];

    if (IS_SHIM(fd) || !addr) return connect( fd, addr, len );
    if (addr->sa_family == AF_UNSPEC && __atomic_load_n( &list, __ATOMIC_ACQUIRE ))  /* UDP disconnect */
    {
        pthread_mutex_lock( &L );
        if ((r = find( key_of( fd ) ))) r->has_peer = 0;
        pthread_mutex_unlock( &L );
    }
    if (!outside( addr, len ) || !on()) return connect( fd, addr, len );
    type = socket_type( fd );

    if (type == SOCK_DGRAM)  /* kept here: the BSD socket stays free to talk to the relay */
    {
        pthread_mutex_lock( &L );
        if ((r = get_or_add( fd, 1 )))
        {
            r->has_peer = 1;
            memcpy( &r->peer, addr, sizeof(r->peer) );
        }
        pthread_mutex_unlock( &L );
        if (!r) { errno = ENOMEM; return -1; }
        return 0;
    }
    if (type != SOCK_STREAM) return connect( fd, addr, len );

    if (!(h = malloc( sizeof(*h) ))) { errno = ENOMEM; return -1; }
    memcpy( &h->dest, addr, sizeof(h->dest) );
    h->key = key_of( fd );
    fprintf( stderr, "horizon socks: tcp %s through the PC\n", ip4( &h->dest, d, sizeof(d) ) );
    ret = connect( fd, (struct sockaddr *)&socks_addr, sizeof(socks_addr) );
    if (ret && errno != EINPROGRESS)
    {
        e = errno;
        socks_unreachable( "tcp connect", e );
        free( h );
        errno = e;
        return -1;
    }
    /* the handshake gets its own fd (a dup: the same socket), so a close by the game meanwhile
     * cannot hand it someone else's socket */
    if ((h->fd = dup( fd )) < 0) { e = errno; free( h ); errno = e; return -1; }

    pthread_mutex_lock( &L );
    if (!(r = get_or_add( fd, 0 ))) { pthread_mutex_unlock( &L ); close( h->fd ); free( h ); errno = ENOMEM; return -1; }
    r->udp = 0;
    r->connecting = 1;
    r->err = 0;
    r->dest = h->dest;
    __atomic_add_fetch( &handshaking, 1, __ATOMIC_RELEASE );
    pthread_mutex_unlock( &L );

    if (!(fcntl( fd, F_GETFL, 0 ) & O_NONBLOCK))  /* a blocking socket: the caller waits anyway */
    {
        handshake_main( h );
        pthread_mutex_lock( &L );
        r = find( key_of( fd ) );
        e = r ? r->err : ECONNREFUSED;
        pthread_mutex_unlock( &L );
        if (e) { errno = e; return -1; }
        return 0;
    }
    pthread_attr_init( &attr );
    pthread_attr_setdetachstate( &attr, PTHREAD_CREATE_DETACHED );
    pthread_attr_setstacksize( &attr, 64 * 1024 );
    ret = pthread_create( &t, &attr, handshake_main, h );
    pthread_attr_destroy( &attr );
    if (ret)
    {
        pthread_mutex_lock( &L );
        if ((r = find( key_of( fd ) ))) drop( r );
        __atomic_sub_fetch( &handshaking, 1, __ATOMIC_RELEASE );
        pthread_mutex_unlock( &L );
        close( h->fd );
        free( h );
        errno = EAGAIN;
        return -1;
    }
    errno = EINPROGRESS;
    return -1;
}

int horizon_socks_handshaking( void )
{
    return __atomic_load_n( &handshaking, __ATOMIC_ACQUIRE ) > 0;
}

/* poll with the sockets whose handshake is running left out (they become writable when the tunnel
 * is up, not when the proxy accepted), sleeping at most POLL_SLICE_MS so they are seen soon after */
int horizon_socks_poll( struct pollfd *fds, nfds_t nfds, int timeout, int (*inner)( struct pollfd *, nfds_t, int ) )
{
    struct pollfd stackbuf[64], *sub = nfds <= 64 ? stackbuf : malloc( nfds * sizeof(*sub) );
    unsigned char hidebuf[64], *hide = nfds <= 64 ? hidebuf : malloc( nfds );
    nfds_t i, k = 0;
    int ret, hidden = 0;

    if (!sub || !hide)
    {
        if (sub != stackbuf) free( sub );
        if (hide != hidebuf) free( hide );
        return inner( fds, nfds, timeout );
    }
    pthread_mutex_lock( &L );
    for (i = 0; i < nfds; i++)
    {
        struct redir *r;
        hide[i] = fds[i].fd >= 0 && !IS_SHIM(fds[i].fd) && (r = find( key_of( fds[i].fd ) )) && !r->udp && r->connecting;
        hidden |= hide[i];
    }
    pthread_mutex_unlock( &L );
    if (!hidden) ret = inner( fds, nfds, timeout );
    else
    {
        if (timeout < 0 || timeout > POLL_SLICE_MS) timeout = POLL_SLICE_MS;
        for (i = 0; i < nfds; i++) if (!hide[i]) sub[k++] = fds[i];
        if (k) ret = inner( sub, k, timeout );
        else
        {
            struct timespec ts = { 0, (long)timeout * 1000000 };
            nanosleep( &ts, NULL );
            ret = 0;
        }
        for (i = 0, k = 0; i < nfds; i++) fds[i].revents = hide[i] ? 0 : sub[k++].revents;
    }
    if (sub != stackbuf) free( sub );
    if (hide != hidebuf) free( hide );
    return ret;
}

int horizon_getsockopt( int fd, int level, int name, void *val, socklen_t *len )
{
    if (level == SOL_SOCKET && name == SO_ERROR && !IS_SHIM(fd) && __atomic_load_n( &list, __ATOMIC_ACQUIRE ) &&
        val && len && *len >= (socklen_t)sizeof(int))
    {
        struct redir *r;
        int err = 0, found = 0;
        pthread_mutex_lock( &L );
        if ((r = find( key_of( fd ) )) && !r->udp && (r->connecting || r->err)) { found = 1; err = r->err; }
        pthread_mutex_unlock( &L );
        if (found)
        {
            *(int *)val = err;
            *len = sizeof(int);
            return 0;
        }
    }
    return getsockopt( fd, level, name, val, len );
}

int horizon_getpeername( int fd, struct sockaddr *addr, socklen_t *len )
{
    if (!IS_SHIM(fd) && __atomic_load_n( &list, __ATOMIC_ACQUIRE ) && addr && len)
    {
        struct redir *r;
        struct sockaddr_in a;
        int found = 0;
        pthread_mutex_lock( &L );
        if ((r = find( key_of( fd ) )))
        {
            if (!r->udp && !r->connecting && !r->err) { a = r->dest; found = 1; }
            else if (r->udp && r->has_peer) { a = r->peer; found = 1; }
        }
        pthread_mutex_unlock( &L );
        if (found)
        {
            memcpy( addr, &a, *len < (socklen_t)sizeof(a) ? *len : sizeof(a) );
            *len = sizeof(a);
            return 0;
        }
    }
    return getpeername( fd, addr, len );
}

/* before the C library's close of a BSD socket fd */
void horizon_socks_close( int fd )
{
    struct redir *r;
    if (IS_SHIM(fd) || !__atomic_load_n( &list, __ATOMIC_ACQUIRE )) return;
    pthread_mutex_lock( &L );
    if ((r = find( key_of( fd ) )) && last_ref( fd ))
    {
        if (r->connecting || r->associating) r->closed = 1;  /* their thread drops it */
        else drop( r );
    }
    pthread_mutex_unlock( &L );
}

/* ---- UDP ----------------------------------------------------------------------------------- */

/* L held on entry and on return, but not during the LAN round trip (once per socket, or after the
 * PC's proxy restarted). 0, or an errno for the send. */
static int associate( int fd, struct redir *r )
{
    uint64_t now = now_ms(), deadline = now + CONTROL_MS;
    unsigned char req[10] = { 5, 3, 0, 1 };
    struct sockaddr_in local, relay;
    socklen_t len = sizeof(local);
    int err, ctl;

    if (r->ctl >= 0 && now >= r->check_at)  /* the proxy never writes on it: readable = closed */
    {
        struct pollfd p = { r->ctl, POLLIN, 0 };
        r->check_at = now + 2000;
        if (poll( &p, 1, 0 ) != 0)
        {
            fprintf( stderr, "horizon socks: udp association lost (the PC closed it): opening a new one\n" );
            close( r->ctl );
            r->ctl = -1;
        }
    }
    if (r->ctl >= 0) return 0;
    if (now < r->retry_at) return ENETUNREACH;
    if (r->associating) return EAGAIN;  /* another thread is opening it: this datagram is lost */
    r->associating = 1;
    pthread_mutex_unlock( &L );

    /* DST: the address this socket sends from, if bound (else 0: the proxy learns the port) */
    memset( &local, 0, sizeof(local) );
    if (!getsockname( fd, (struct sockaddr *)&local, &len ) && local.sin_family == AF_INET)
        memcpy( req + 8, &local.sin_port, 2 );
    if ((ctl = dial( deadline )) < 0) err = errno;
    else if ((err = socks_request( ctl, req, sizeof(req), &relay, deadline ))) close( ctl );
    if (err)
    {
        if (ctl < 0) socks_unreachable( "udp associate", err );
        else fprintf( stderr, "horizon socks: udp associate refused by the PC (%s)\n", strerror( err ) );
    }
    else
    {
        char a[32];
        if (!relay.sin_addr.s_addr) relay.sin_addr = socks_addr.sin_addr;
        fprintf( stderr, "horizon socks: udp association (relay %s) for a game socket\n", ip4( &relay, a, sizeof(a) ) );
    }

    pthread_mutex_lock( &L );
    r->associating = 0;
    if (err) r->retry_at = now + 5000;
    else
    {
        r->relay = relay;
        r->ctl = ctl;
        r->check_at = now + 2000;
    }
    if (r->closed)  /* the game closed the socket meanwhile */
    {
        drop( r );
        return EBADF;
    }
    return err;
}

static size_t iov_total( const struct msghdr *msg )
{
    size_t n = 0;
    int i;
    for (i = 0; i < (int)msg->msg_iovlen; i++) n += msg->msg_iov[i].iov_len;
    return n;
}

ssize_t horizon_socks_sendmsg( int fd, const struct msghdr *msg, int flags )
{
    const struct sockaddr_in *dest = NULL;
    struct sockaddr_in relay;
    struct redir *r;
    unsigned char small[1536], *buf;
    size_t n, off;
    ssize_t ret;
    int i, err;

    if (outside( msg->msg_name, msg->msg_namelen ))
    {
        if (!on()) return sendmsg( fd, msg, flags );
        pthread_mutex_lock( &L );
        r = find( key_of( fd ) );
        pthread_mutex_unlock( &L );
        if (!r && socket_type( fd ) != SOCK_DGRAM) return sendmsg( fd, msg, flags );
        dest = msg->msg_name;
    }
    else if (msg->msg_name || !__atomic_load_n( &list, __ATOMIC_ACQUIRE )) return sendmsg( fd, msg, flags );

    pthread_mutex_lock( &L );
    r = dest ? get_or_add( fd, 1 ) : find( key_of( fd ) );
    if (!r || !r->udp || (!dest && !r->has_peer))
    {
        pthread_mutex_unlock( &L );
        if (dest && !r) { errno = ENOMEM; return -1; }
        return sendmsg( fd, msg, flags );
    }
    if (!dest) dest = &r->peer;
    {
        struct sockaddr_in d = *dest;  /* msg_name may not outlive the lock's purpose */
        if ((err = associate( fd, r ))) { pthread_mutex_unlock( &L ); errno = err; return -1; }
        relay = r->relay;
        pthread_mutex_unlock( &L );

        n = iov_total( msg );
        if (n > 65507 - 10) { errno = EMSGSIZE; return -1; }
        buf = n + 10 <= sizeof(small) ? small : malloc( n + 10 );
        if (!buf) { errno = ENOMEM; return -1; }
        buf[0] = buf[1] = buf[2] = 0;
        buf[3] = 1;
        memcpy( buf + 4, &d.sin_addr, 4 );
        memcpy( buf + 8, &d.sin_port, 2 );
    }
    for (i = 0, off = 10; i < (int)msg->msg_iovlen; i++)
    {
        memcpy( buf + off, msg->msg_iov[i].iov_base, msg->msg_iov[i].iov_len );
        off += msg->msg_iov[i].iov_len;
    }
    ret = sendto( fd, buf, n + 10, flags, (struct sockaddr *)&relay, sizeof(relay) );
    err = errno;
    if (buf != small) free( buf );
    errno = err;
    return ret < 0 ? ret : ret >= 10 ? ret - 10 : 0;
}

static int same( const struct sockaddr_in *a, const struct sockaddr_in *b )
{
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}

ssize_t horizon_socks_recvmsg( int fd, struct msghdr *msg, int flags )
{
    struct redir *r;
    struct sockaddr_in relay, peer, from;
    int has_peer = 0, use = 0;
    unsigned char small[1536], *buf;
    size_t cap;
    ssize_t ret;

    if (!__atomic_load_n( &list, __ATOMIC_ACQUIRE )) return recvmsg( fd, msg, flags );
    pthread_mutex_lock( &L );
    if ((r = find( key_of( fd ) )) && r->udp && (r->ctl >= 0 || r->has_peer))
    {
        use = 1;
        relay = r->relay;
        if (r->ctl < 0) memset( &relay, 0, sizeof(relay) );  /* no association yet: nothing to unwrap */
        peer = r->peer;
        has_peer = r->has_peer;
    }
    pthread_mutex_unlock( &L );
    if (!use) return recvmsg( fd, msg, flags );

    cap = iov_total( msg ) + 10;
    if (cap > 65536) cap = 65536;
    buf = cap <= sizeof(small) ? small : malloc( cap );
    if (!buf) { errno = ENOMEM; return -1; }
    for (;;)
    {
        struct iovec iov = { buf, cap };
        struct msghdr m = *msg;
        size_t off = 0, n, left, i;
        m.msg_name = &from;
        m.msg_namelen = sizeof(from);
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        if ((ret = recvmsg( fd, &m, flags )) < 0) break;
        n = (size_t)ret;
        if (from.sin_family == AF_INET && same( &from, &relay ))
        {
            /* RSV RSV FRAG ATYP ADDR PORT; fragments and non-IPv4 sources are dropped */
            if (n < 10 || buf[2] || buf[3] != 1) { if (flags & MSG_PEEK) recv( fd, buf, 1, 0 ); continue; }
            memset( &from, 0, sizeof(from) );
            from.sin_family = AF_INET;
            memcpy( &from.sin_addr, buf + 4, 4 );
            memcpy( &from.sin_port, buf + 8, 2 );
            off = 10;
        }
        if (has_peer && !same( &from, &peer ))  /* a connected UDP socket hears its peer only */
        {
            if (flags & MSG_PEEK) recv( fd, buf, 1, 0 );
            continue;
        }
        n -= off;
        for (i = 0, left = n; i < (size_t)msg->msg_iovlen && left; i++)
        {
            size_t c = msg->msg_iov[i].iov_len < left ? msg->msg_iov[i].iov_len : left;
            memcpy( msg->msg_iov[i].iov_base, buf + off, c );
            off += c;
            left -= c;
        }
        msg->msg_controllen = m.msg_controllen;
        msg->msg_flags = m.msg_flags | (left ? MSG_TRUNC : 0);
        if (msg->msg_name)
        {
            memcpy( msg->msg_name, &from, msg->msg_namelen < sizeof(from) ? msg->msg_namelen : sizeof(from) );
            msg->msg_namelen = sizeof(from);
        }
        ret = (ssize_t)(n - left);
        break;
    }
    if (buf != small) { int e = errno; free( buf ); errno = e; }
    return ret;
}

/* ---- names --------------------------------------------------------------------------------- */

/* Tor's RESOLVE (SOCKS5 command 0xF0): the PC's resolver gives an IPv4 address. 0 or an errno. */
static int socks_resolve( const char *name, struct in_addr *out )
{
    unsigned char req[4 + 1 + 255 + 2] = { 5, 0xf0, 0, 3 };
    size_t n = strlen( name );
    struct sockaddr_in bound;
    int fd, err;
    uint64_t deadline = now_ms() + CONTROL_MS;

    if (!n || n > 255) return EINVAL;
    req[4] = (unsigned char)n;
    memcpy( req + 5, name, n );
    req[5 + n] = req[6 + n] = 0;
    if ((fd = dial( deadline )) < 0) { err = errno; socks_unreachable( "name resolution", err ); return err; }
    err = socks_request( fd, req, 7 + n, &bound, deadline );
    close( fd );
    if (!err && !bound.sin_addr.s_addr) err = EHOSTUNREACH;
    if (!err) *out = bound.sin_addr;
    return err;
}

int horizon_getaddrinfo( const char *node, const char *service, const struct addrinfo *hints, struct addrinfo **res )
{
    struct addrinfo h;
    struct in_addr ip;
    char str[INET_ADDRSTRLEN];
    int err;

    if (!node || !*node || (hints && ((hints->ai_flags & AI_NUMERICHOST) || hints->ai_family == AF_INET6)) ||
        inet_pton( AF_INET, node, &ip ) == 1 || strchr( node, ':' ) || !strcasecmp( node, "localhost" ) || !on())
        return getaddrinfo( node, service, hints, res );
    if ((err = socks_resolve( node, &ip )))
    {
        fprintf( stderr, "horizon socks: the PC could not resolve %s (%s): asking the console's resolver\n", node, strerror( err ) );
        return getaddrinfo( node, service, hints, res );
    }
    inet_ntop( AF_INET, &ip, str, sizeof(str) );
    fprintf( stderr, "horizon socks: %s is %s (resolved by the PC)\n", node, str );
    if (hints) h = *hints;
    else memset( &h, 0, sizeof(h) );
    h.ai_family = AF_INET;
    h.ai_flags = (h.ai_flags & ~AI_CANONNAME) | AI_NUMERICHOST;
    return getaddrinfo( str, service, &h, res );
}
