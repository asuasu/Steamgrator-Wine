/*
 * dnsapi unixlib for Horizon (Nintendo Switch 2)
 *
 * Replaces Wine's dlls/dnsapi/libresolv.c: Horizon has no libresolv. Same unix calls, same results:
 *
 * - get_serverlist: the DNS servers nifm reports for the current connection (horizon_net.h), or the
 *   ones a DnsQuery caller passed (set_serverlist, kept as libresolv keeps them in _res).
 * - get_searchlist: empty (a console has no search domains).
 * - query: a DNS query of our own over UDP (TCP when the answer is truncated or the caller asks for
 *   it), answering with the raw response message as res_query does; dnsapi.dll parses it. The
 *   sockets go through the port's connect/sendmsg/recvmsg/poll (horizon.h), so a server outside the
 *   LAN is reached through the PC's SOCKS5 relay like every other socket (horizon_socks.c). When no
 *   server gives an answer or a name error (none configured, timeouts, SERVFAIL/REFUSED), A and AAAA
 *   fall back to getaddrinfo (resolved by the PC, as Winsock's names are) and get an answer message
 *   built from its addresses.
 *
 * Only the record types dnsapi.dll parses safely are queried (A, NS, CNAME, SOA, PTR, MX, TXT, AAAA,
 * SRV); others fail with DNS_ERROR_RCODE_NOT_IMPLEMENTED. Every answer is checked end to end (each
 * name, label and record inside the message, compression pointers only backwards) before dnsapi.dll
 * sees it: Horizon cannot catch the memory fault a malformed packet could cause in a parser.
 *
 * Copyright 2021 Hans Leidekker for CodeWeavers (interface and error mapping as libresolv.c)
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <time.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <netdb.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "winbase.h"
#include "windns.h"
#define USE_WS_PREFIX
#include "ws2def.h"
#include "ws2ipdef.h"

#include "wine/debug.h"
#include "dnsapi.h"
#include "horizon_net.h"

WINE_DEFAULT_DEBUG_CHANNEL(dnsapi);

#define MAX_SERVERS     3        /* libresolv's MAXNS */
#define UDP_TIMEOUT_MS  2000     /* per server and try */
#define UDP_TRIES       2        /* rounds over the server list */
#define TCP_TIMEOUT_MS  5000     /* a whole TCP exchange */
#define MAX_QUERY       (12 + 256 + 4)
#define MAX_TCP_ANSWER  65535
#define FALLBACK_TTL    60       /* answers built from getaddrinfo carry no TTL */
#define MAX_FALLBACK_ADDRS 16

/* servers set by DnsQuery's pServers (resolv_set_serverlist); libresolv keeps them in _res for the
 * rest of the process, and so do we */
static pthread_mutex_t override_lock = PTHREAD_MUTEX_INITIALIZER;
static UINT override_servers[MAX_SERVERS]; /* override_lock, network byte order */
static UINT override_count;                /* override_lock */

/* the servers a query goes to: the override, else nifm's; network byte order */
static UINT get_servers( UINT *servers )
{
    struct horizon_net_info info;
    UINT i, count = 0;

    pthread_mutex_lock( &override_lock );
    for (i = 0; i < override_count && count < MAX_SERVERS; i++) servers[count++] = override_servers[i];
    pthread_mutex_unlock( &override_lock );
    if (count) return count;

    memset( &info, 0, sizeof(info) );
    horizon_net_get_info( &info );
    for (i = 0; i < ARRAY_SIZE(info.dns); i++)
    {
        if (!info.dns[i] || info.dns[i] == 0xffffffff) continue;
        if (count && servers[0] == info.dns[i]) continue;
        servers[count++] = info.dns[i];
    }
    return count;
}

static NTSTATUS resolv_get_searchlist( void *args )
{
    const struct get_searchlist_params *params = args;
    DWORD needed = sizeof(WCHAR); /* only the null terminator */

    if (!params || !params->len) return ERROR_INVALID_PARAMETER;
    if (!params->list || *params->len < needed)
    {
        *params->len = needed;
        return !params->list ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }
    *params->len = needed;
    params->list[0] = 0;
    return ERROR_SUCCESS;
}

/* libresolv.c's resolv_get_serverlist, over our list (IPv4 only: nifm has no IPv6 servers) */
static NTSTATUS resolv_get_serverlist( void *args )
{
    const struct get_serverlist_params *params = args;
    UINT servers[MAX_SERVERS];
    DNS_ADDR_ARRAY *addrs;
    DWORD i, total, found, needed;

    if (!params || !params->len) return ERROR_INVALID_PARAMETER;
    addrs = params->addrs;

    total = get_servers( servers );
    if (!total) return DNS_ERROR_NO_DNS_SERVERS;

    if (!addrs && params->family != WS_AF_INET && params->family != WS_AF_INET6)
    {
        *params->len = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[total]);
        return ERROR_SUCCESS;
    }

    found = (params->family == WS_AF_INET6) ? 0 : total;
    if (!found) return DNS_ERROR_NO_DNS_SERVERS;

    needed = FIELD_OFFSET(DNS_ADDR_ARRAY, AddrArray[found]);
    if (!addrs || *params->len < needed)
    {
        *params->len = needed;
        return !addrs ? ERROR_SUCCESS : ERROR_MORE_DATA;
    }
    *params->len = needed;
    memset( addrs, 0, needed );
    addrs->AddrCount = addrs->MaxCount = found;

    for (i = 0; i < found; i++)
    {
        SOCKADDR_IN *sa = (SOCKADDR_IN *)addrs->AddrArray[i].MaxSa;
        sa->sin_family = WS_AF_INET;
        sa->sin_addr.WS_s_addr = servers[i];
        addrs->AddrArray[i].Data.DnsAddrUserDword[0] = sizeof(*sa);
    }
    return ERROR_SUCCESS;
}

static NTSTATUS resolv_set_serverlist( void *args )
{
    const IP4_ARRAY *addrs = args;
    DWORD i, count;

    if (!addrs || !addrs->AddrCount) return ERROR_SUCCESS;
    count = addrs->AddrCount;
    if (count > MAX_SERVERS)
    {
        WARN( "too many servers: %u only using the first: %d\n", (UINT)count, MAX_SERVERS );
        count = MAX_SERVERS;
    }
    pthread_mutex_lock( &override_lock );
    for (i = 0; i < count; i++) override_servers[i] = addrs->AddrArray[i];
    override_count = count;
    pthread_mutex_unlock( &override_lock );
    return ERROR_SUCCESS;
}

/* ---- the DNS message ---------------------------------------------------------------------------- */

static WORD get_word( const BYTE *p )
{
    return (p[0] << 8) | p[1];
}

static void put_word( BYTE *p, WORD w )
{
    p[0] = w >> 8;
    p[1] = w & 0xff;
}

/* the types dnsapi.dll's record.c extracts without trusting anything but what is checked below */
static BOOL type_supported( WORD type )
{
    switch (type)
    {
    case DNS_TYPE_A:
    case DNS_TYPE_NS:
    case DNS_TYPE_CNAME:
    case DNS_TYPE_SOA:
    case DNS_TYPE_PTR:
    case DNS_TYPE_MX:
    case DNS_TYPE_TEXT:
    case DNS_TYPE_AAAA:
    case DNS_TYPE_SRV:
        return TRUE;
    }
    return FALSE;
}

/* name in dotted form -> wire form; FALSE when it is not a valid DNS name */
static BOOL encode_name( const char *name, BYTE *out, UINT *out_len )
{
    UINT pos = 0, len = 0, label;

    while (name[len] && len < 1024) len++;
    if (!len || len >= 1024) return FALSE;
    if (len == 1 && name[0] == '.')
    {
        out[0] = 0;
        *out_len = 1;
        return TRUE;
    }
    while (*name)
    {
        for (label = 0; name[label] && name[label] != '.'; label++)
            ;
        if (!label || label > 63) return FALSE;   /* empty label ("a..b", ".a") or too long */
        if (pos + 1 + label + 1 > 255) return FALSE;
        out[pos++] = label;
        memcpy( out + pos, name, label );
        pos += label;
        name += label;
        if (*name == '.') name++;                   /* a trailing dot ends the name too */
    }
    out[pos++] = 0;
    *out_len = pos;
    return TRUE;
}

/* A name at *pos: every label inside the message, at most 255 bytes, compression pointers only to
 * earlier offsets (so no loops). *pos moves past the name's in-place bytes. */
static BOOL check_name( const BYTE *msg, UINT len, UINT *pos )
{
    UINT p = *pos, total = 0, jumps = 0;
    BOOL jumped = FALSE;

    for (;;)
    {
        BYTE c;

        if (p >= len) return FALSE;
        c = msg[p];
        if (!c)
        {
            if (!jumped) *pos = p + 1;
            return TRUE;
        }
        switch (c & 0xc0)
        {
        case 0xc0:
        {
            UINT target;
            if (p + 1 >= len) return FALSE;
            target = ((c & 0x3f) << 8) | msg[p + 1];
            if (!jumped) *pos = p + 2;
            if (target >= p || ++jumps > 127) return FALSE;
            jumped = TRUE;
            p = target;
            break;
        }
        case 0:
            total += c + 1;
            if (total > 255 || p + 1 + c > len) return FALSE;
            p += 1 + c;
            break;
        default:
            return FALSE;
        }
    }
}

/* a name inside rdata [start, end) whose in-place part must stay inside the record */
static BOOL check_rdata_name( const BYTE *msg, UINT len, UINT *pos, UINT end )
{
    return check_name( msg, len, pos ) && *pos <= end;
}

static BOOL check_rdata( const BYTE *msg, UINT len, WORD type, UINT start, UINT rdlen )
{
    UINT end = start + rdlen, pos = start;

    switch (type)
    {
    case DNS_TYPE_A:
        return rdlen == 4;
    case DNS_TYPE_AAAA:
        return rdlen == 16;
    case DNS_TYPE_CNAME:
    case DNS_TYPE_NS:
    case DNS_TYPE_PTR:
    case DNS_TYPE_MB:
    case DNS_TYPE_MD:
    case DNS_TYPE_MF:
    case DNS_TYPE_MG:
    case DNS_TYPE_MR:
        return check_rdata_name( msg, len, &pos, end );
    case DNS_TYPE_MX:
    case DNS_TYPE_AFSDB:
    case DNS_TYPE_RT:
        if (rdlen < 3) return FALSE;
        pos += 2;
        return check_rdata_name( msg, len, &pos, end );
    case DNS_TYPE_SRV:
        if (rdlen < 7) return FALSE;
        pos += 6;
        return check_rdata_name( msg, len, &pos, end );
    case DNS_TYPE_MINFO:
    case DNS_TYPE_RP:
        return check_rdata_name( msg, len, &pos, end ) && check_rdata_name( msg, len, &pos, end );
    case DNS_TYPE_SOA:
        return check_rdata_name( msg, len, &pos, end ) && check_rdata_name( msg, len, &pos, end ) &&
               pos + 20 <= end;
    case DNS_TYPE_TEXT:
    case DNS_TYPE_HINFO:
    case DNS_TYPE_ISDN:
    case DNS_TYPE_X25:
        while (pos < end)
        {
            pos += 1 + msg[pos];
            if (pos > end) return FALSE;
        }
        return TRUE;
    case DNS_TYPE_SIG:
        /* record.c copies the signature from after the signer's name to the record's end without
         * checking that the name ended inside the record: refuse it */
        return FALSE;
    default:
        /* dnsapi.dll does not parse it (DNS_ERROR_RCODE_NOT_IMPLEMENTED) or only copies rdlen bytes */
        return TRUE;
    }
}

/* the whole message: header, question, every record of every section */
static BOOL check_message( const BYTE *msg, UINT len )
{
    UINT counts[4], pos = 12, i, n;

    if (len < 12) return FALSE;
    for (i = 0; i < 4; i++) counts[i] = get_word( msg + 4 + 2 * i );

    for (n = 0; n < counts[0]; n++)
    {
        if (!check_name( msg, len, &pos ) || pos + 4 > len) return FALSE;
        pos += 4;
    }
    for (i = 1; i < 4; i++)
    {
        for (n = 0; n < counts[i]; n++)
        {
            WORD type, rdlen;

            if (!check_name( msg, len, &pos ) || pos + 10 > len) return FALSE;
            type = get_word( msg + pos );
            rdlen = get_word( msg + pos + 8 );
            pos += 10;
            if (pos + rdlen > len) return FALSE;
            if (!check_rdata( msg, len, type, pos, rdlen )) return FALSE;
            pos += rdlen;
        }
    }
    return pos == len;  /* record.c wants no trailing bytes */
}

/* the answer is to our question: same id, a response, the same name (case-insensitively), type, class */
static BOOL matches_query( const BYTE *ans, UINT ans_len, const BYTE *query, UINT query_len )
{
    UINT qname_len = query_len - 12 - 4, i;

    if (ans_len < 12 || ans_len < query_len) return FALSE;
    if (ans[0] != query[0] || ans[1] != query[1]) return FALSE;
    if (!(ans[2] & 0x80)) return FALSE;        /* QR */
    if ((ans[2] & 0x78) != 0) return FALSE;    /* opcode QUERY */
    if (get_word( ans + 4 ) != 1) return FALSE;
    for (i = 0; i < qname_len + 4; i++)
    {
        BYTE a = ans[12 + i], q = query[12 + i];
        if (a >= 'A' && a <= 'Z') a += 'a' - 'A';
        if (q >= 'A' && q <= 'Z') q += 'a' - 'A';
        if (a != q) return FALSE;
    }
    return TRUE;
}

/* ---- transport ----------------------------------------------------------------------------------- */

static ULONGLONG now_ms( void )
{
    struct timespec ts;
    if (clock_gettime( CLOCK_MONOTONIC, &ts )) return 0;
    return (ULONGLONG)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int remaining_ms( ULONGLONG deadline )
{
    ULONGLONG now = now_ms();
    return now >= deadline ? 0 : (int)(deadline - now);
}

static int wait_fd( int fd, short events, ULONGLONG deadline )
{
    struct pollfd pfd;
    int ret, ms;

    for (;;)
    {
        if (!(ms = remaining_ms( deadline ))) return 0;
        pfd.fd = fd;
        pfd.events = events;
        pfd.revents = 0;
        ret = poll( &pfd, 1, ms );
        if (ret < 0 && errno == EINTR) continue;
        if (ret <= 0) return 0;
        return 1;
    }
}

static int open_socket( int type, UINT server, ULONGLONG deadline )
{
    struct sockaddr_in sa;
    int fd, flags;

    if ((fd = socket( AF_INET, type, 0 )) < 0) return -1;
    /* non-blocking: every wait below has a deadline */
    flags = fcntl( fd, F_GETFL, 0 );
    if (flags < 0 || fcntl( fd, F_SETFL, flags | O_NONBLOCK ) < 0) goto fail;

    memset( &sa, 0, sizeof(sa) );
    sa.sin_family = AF_INET;
    sa.sin_port = htons( 53 );
    sa.sin_addr.s_addr = server;
    if (connect( fd, (struct sockaddr *)&sa, sizeof(sa) ) < 0)
    {
        int err = 0;
        socklen_t len = sizeof(err);

        if (type != SOCK_STREAM || (errno != EINPROGRESS && errno != EAGAIN)) goto fail;
        if (!wait_fd( fd, POLLOUT, deadline )) goto fail;
        if (getsockopt( fd, SOL_SOCKET, SO_ERROR, &err, &len ) < 0 || err) goto fail;
    }
    return fd;

fail:
    close( fd );
    return -1;
}

static int send_all( int fd, const BYTE *buf, UINT len, ULONGLONG deadline )
{
    UINT done = 0;

    while (done < len)
    {
        struct msghdr msg;
        struct iovec iov;
        ssize_t ret;

        iov.iov_base = (void *)(buf + done);
        iov.iov_len = len - done;
        memset( &msg, 0, sizeof(msg) );
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;
        ret = sendmsg( fd, &msg, 0 );
        if (ret > 0)
        {
            done += ret;
            continue;
        }
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) && wait_fd( fd, POLLOUT, deadline ))
            continue;
        return 0;
    }
    return 1;
}

/* > 0: bytes, 0: nothing to read now, < 0: error or closed */
static int recv_some( int fd, BYTE *buf, UINT len )
{
    struct msghdr msg;
    struct iovec iov;
    ssize_t ret;

    iov.iov_base = buf;
    iov.iov_len = len;
    memset( &msg, 0, sizeof(msg) );
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    ret = recvmsg( fd, &msg, 0 );
    if (ret > 0) return ret > (ssize_t)len ? (int)len : (int)ret;
    if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
    return -1;
}

static int recv_all( int fd, BYTE *buf, UINT len, ULONGLONG deadline )
{
    UINT done = 0;

    while (done < len)
    {
        int ret = recv_some( fd, buf + done, len - done );
        if (ret > 0) done += ret;
        else if (ret < 0 || !wait_fd( fd, POLLIN, deadline )) return 0;
    }
    return 1;
}

/* One UDP exchange; the answer (malloc'd) on success. */
static BYTE *query_udp( UINT server, const BYTE *query, UINT query_len, UINT *ans_len )
{
    ULONGLONG deadline = now_ms() + UDP_TIMEOUT_MS;
    BYTE *buf;
    int fd, ret;

    if ((fd = open_socket( SOCK_DGRAM, server, deadline )) < 0) return NULL;
    if (!(buf = malloc( 512 ))) goto fail;
    if (!send_all( fd, query, query_len, deadline )) goto fail;
    for (;;)
    {
        /* RFC 1035 UDP limit; we send no EDNS, so nothing larger may come */
        ret = recv_some( fd, buf, 512 );
        if (ret < 0) goto fail;
        if (!ret)
        {
            if (!wait_fd( fd, POLLIN, deadline )) goto fail;
            continue;
        }
        if (!matches_query( buf, ret, query, query_len )) continue;  /* stale or spoofed: keep waiting */
        close( fd );
        *ans_len = ret;
        return buf;
    }

fail:
    free( buf );
    close( fd );
    return NULL;
}

/* One TCP exchange (RFC 1035 4.2.2: two length bytes, then the message). */
static BYTE *query_tcp( UINT server, const BYTE *query, UINT query_len, UINT *ans_len )
{
    ULONGLONG deadline = now_ms() + TCP_TIMEOUT_MS;
    BYTE head[2], *buf = NULL, *out;
    UINT len;
    int fd;

    if (!(out = malloc( query_len + 2 ))) return NULL;
    put_word( out, query_len );
    memcpy( out + 2, query, query_len );
    if ((fd = open_socket( SOCK_STREAM, server, deadline )) < 0)
    {
        free( out );
        return NULL;
    }
    if (!send_all( fd, out, query_len + 2, deadline ) || !recv_all( fd, head, 2, deadline )) goto fail;
    len = get_word( head );
    if (len < 12 || len > MAX_TCP_ANSWER || !(buf = malloc( len ))) goto fail;
    if (!recv_all( fd, buf, len, deadline ) || !matches_query( buf, len, query, query_len )) goto fail;
    free( out );
    close( fd );
    *ans_len = len;
    return buf;

fail:
    free( buf );
    free( out );
    close( fd );
    return NULL;
}

/* ---- the query ------------------------------------------------------------------------------------ */

/* getaddrinfo's answer as a DNS response to `query`: the question, then one record per address */
static DNS_STATUS query_getaddrinfo( const char *name, WORD type, const BYTE *query, UINT query_len,
                                     BYTE *buf, DWORD *len )
{
    struct addrinfo hints, *res = NULL, *ai;
    UINT count = 0, pos, rdlen = (type == DNS_TYPE_A) ? 4 : 16;
    BYTE addrs[MAX_FALLBACK_ADDRS][16];
    int err, i;

    memset( &hints, 0, sizeof(hints) );
    hints.ai_family = (type == DNS_TYPE_A) ? AF_INET : AF_INET6;
    hints.ai_socktype = SOCK_STREAM;  /* one entry per address */
    if ((err = getaddrinfo( name, NULL, &hints, &res )))
    {
        TRACE( "getaddrinfo %s: %d\n", debugstr_a(name), err );
        switch (err)
        {
        case EAI_AGAIN:  return DNS_ERROR_RCODE_SERVER_FAILURE;
        case EAI_FAIL:   return DNS_ERROR_RCODE_REFUSED;
        case EAI_MEMORY: return ERROR_NOT_ENOUGH_MEMORY;
        default:         return DNS_ERROR_RCODE_NAME_ERROR;
        }
    }
    for (ai = res; ai && count < MAX_FALLBACK_ADDRS; ai = ai->ai_next)
    {
        const BYTE *src;
        UINT j;

        if (!ai->ai_addr || ai->ai_family != hints.ai_family) continue;
        if (type == DNS_TYPE_A)
        {
            if (ai->ai_addrlen < sizeof(struct sockaddr_in)) continue;
            src = (const BYTE *)&((const struct sockaddr_in *)ai->ai_addr)->sin_addr;
        }
        else
        {
            if (ai->ai_addrlen < sizeof(struct sockaddr_in6)) continue;
            src = (const BYTE *)&((const struct sockaddr_in6 *)ai->ai_addr)->sin6_addr;
        }
        for (j = 0; j < count; j++) if (!memcmp( addrs[j], src, rdlen )) break;
        if (j < count) continue;
        memcpy( addrs[count++], src, rdlen );
    }
    freeaddrinfo( res );
    /* no address: libresolv's NO_DATA, which libresolv.c maps to a name error */
    if (!count) return DNS_ERROR_RCODE_NAME_ERROR;

    if (query_len + count * (12 + rdlen) > *len) return DNS_ERROR_BAD_PACKET;
    memcpy( buf, query, query_len );
    buf[2] = 0x81;                 /* QR, RD */
    buf[3] = 0x80;                 /* RA, NOERROR */
    put_word( buf + 6, count );
    put_word( buf + 8, 0 );
    put_word( buf + 10, 0 );
    pos = query_len;
    for (i = 0; i < count; i++)
    {
        put_word( buf + pos, 0xc00c );   /* the question's name */
        put_word( buf + pos + 2, type );
        put_word( buf + pos + 4, 1 );    /* IN */
        put_word( buf + pos + 6, 0 );
        put_word( buf + pos + 8, FALLBACK_TTL );
        put_word( buf + pos + 10, rdlen );
        memcpy( buf + pos + 12, addrs[i], rdlen );
        pos += 12 + rdlen;
    }
    *len = pos;
    return ERROR_SUCCESS;
}

static NTSTATUS resolv_query( void *args )
{
    const struct query_params *params = args;
    BYTE query[MAX_QUERY], id[2];
    UINT servers[MAX_SERVERS], count, name_len, query_len, ans_len, i, round;
    BOOL answered = FALSE, responded = FALSE;
    DNS_STATUS ret = DNS_ERROR_RCODE_SERVER_FAILURE;
    BYTE *ans;

    if (!params || !params->name || !params->buf || !params->len) return ERROR_INVALID_PARAMETER;
    if (!type_supported( params->type ))
    {
        FIXME( "type %u not supported on Horizon\n", params->type );  /* debugstr_type is PE-side */
        return DNS_ERROR_RCODE_NOT_IMPLEMENTED;
    }
    if (!encode_name( params->name, query + 12, &name_len )) return ERROR_INVALID_NAME;

    horizon_net_random( id, sizeof(id) );
    query[0] = id[0];
    query[1] = id[1];
    query[2] = (params->options & DNS_QUERY_NO_RECURSION) ? 0 : 0x01;  /* RD */
    query[3] = 0;
    put_word( query + 4, 1 );
    put_word( query + 6, 0 );
    put_word( query + 8, 0 );
    put_word( query + 10, 0 );
    put_word( query + 12 + name_len, params->type );
    put_word( query + 12 + name_len + 2, 1 );  /* IN */
    query_len = 12 + name_len + 4;

    count = get_servers( servers );
    for (round = 0; round < UDP_TRIES && !answered; round++)
    {
        for (i = 0; i < count && !answered; i++)
        {
            BYTE rcode;

            if (params->options & DNS_QUERY_USE_TCP_ONLY)
                ans = query_tcp( servers[i], query, query_len, &ans_len );
            else if ((ans = query_udp( servers[i], query, query_len, &ans_len )) && (ans[2] & 0x02) &&
                     !(params->options & DNS_QUERY_ACCEPT_TRUNCATED_RESPONSE))
            {
                /* truncated: ask again over TCP */
                free( ans );
                ans = query_tcp( servers[i], query, query_len, &ans_len );
            }
            if (!ans) continue;

            /* res_query's handling: errors in the header become h_errno, mapped as libresolv.c does;
             * SERVFAIL/NOTIMP/REFUSED/FORMERR move on to the next server, as res_send does */
            rcode = ans[3] & 0x0f;
            switch (rcode)
            {
            case 0:  /* NOERROR */
                answered = TRUE;
                if (!get_word( ans + 6 )) ret = DNS_ERROR_RCODE_NAME_ERROR;   /* NO_DATA */
                else if (!check_message( ans, ans_len ))
                {
                    WARN( "malformed answer for %s\n", debugstr_a(params->name) );
                    ret = DNS_ERROR_BAD_PACKET;
                }
                else if (ans_len > *params->len) ret = DNS_ERROR_BAD_PACKET;
                else
                {
                    memcpy( params->buf, ans, ans_len );
                    *params->len = ans_len;
                    ret = ERROR_SUCCESS;
                }
                break;
            case 3:  /* NXDOMAIN: HOST_NOT_FOUND */
                answered = TRUE;
                ret = DNS_ERROR_RCODE_NAME_ERROR;
                break;
            case 2:  /* SERVFAIL: TRY_AGAIN */
                ret = DNS_ERROR_RCODE_SERVER_FAILURE;
                break;
            default: /* NO_RECOVERY */
                ret = DNS_ERROR_RCODE_REFUSED;
                break;
            }
            free( ans );
            responded = TRUE;
        }
        /* another round only when nobody answered at all (lost datagrams) */
        if (responded) break;
    }
    if (answered) return ret;

    /* no server answered (none configured, unreachable, timeouts): addresses as Winsock gets them */
    if (params->type == DNS_TYPE_A || params->type == DNS_TYPE_AAAA)
    {
        TRACE( "no DNS answer for %s, using getaddrinfo\n", debugstr_a(params->name) );
        return query_getaddrinfo( params->name, params->type, query, query_len, params->buf, params->len );
    }
    if (!count) return DNS_ERROR_NO_DNS_SERVERS;
    return ret;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    resolv_get_searchlist,
    resolv_get_serverlist,
    resolv_set_serverlist,
    resolv_query,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

/* WoW64 thunks: libresolv.c's */

typedef ULONG PTR32;

static NTSTATUS wow64_resolv_get_searchlist( void *args )
{
    struct
    {
        PTR32  list;
        PTR32  len;
    } const *params32 = args;
    struct get_searchlist_params params;

    if (!params32) return ERROR_INVALID_PARAMETER;
    params.list = ULongToPtr(params32->list);
    params.len = ULongToPtr(params32->len);
    return resolv_get_searchlist( &params );
}

static NTSTATUS wow64_resolv_get_serverlist( void *args )
{
    struct
    {
        USHORT family;
        PTR32  addrs;
        PTR32  len;
    } const *params32 = args;
    struct get_serverlist_params params;

    if (!params32) return ERROR_INVALID_PARAMETER;
    params.family = params32->family;
    params.addrs = ULongToPtr(params32->addrs);
    params.len = ULongToPtr(params32->len);
    return resolv_get_serverlist( &params );
}

static NTSTATUS wow64_resolv_query( void *args )
{
    struct
    {
        PTR32  name;
        WORD   type;
        DWORD  options;
        PTR32  buf;
        PTR32  len;
    } const *params32 = args;
    struct query_params params;

    if (!params32) return ERROR_INVALID_PARAMETER;
    params.name = ULongToPtr(params32->name);
    params.type = params32->type;
    params.options = params32->options;
    params.buf = ULongToPtr(params32->buf);
    params.len = ULongToPtr(params32->len);
    return resolv_query( &params );
}

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    wow64_resolv_get_searchlist,
    wow64_resolv_get_serverlist,
    resolv_set_serverlist,
    wow64_resolv_query,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );
