/* SPDX-License-Identifier: GPL-3.0-or-later
 * Local wireless play ("ad hoc") over the handheld's own Wi-Fi network.
 *
 * A PS Vita builds a private Wi-Fi link between consoles for ad hoc play,
 * but the game only ever sees IP traffic on it. Here the handhelds use the
 * network they are already on (a home router or a phone hotspot):
 *
 *   SceNetCtl ad hoc        "connected", with the Wi-Fi address, once the
 *                           game runs its ad hoc network check dialog
 *   SceNet sockets          plain UDP sockets
 *   SceNetAdhocMatching     finding and joining players: the host announces
 *                           itself by broadcast, the others ask to join
 *
 * All handhelds run this same code, so the matching packets use our own
 * small format (not the Vita's). Ports below 1024 are moved up by
 * DCRT_ADHOC_PORT_OFFSET (default 10000), as PPSSPP does, because a normal
 * user can't bind them on Linux.
 *
 *   DCRT_ADHOC=0           report no ad hoc network (the old behaviour)
 *   DCRT_ADHOC_ADDR=a.b.c.d  use this address instead of the Wi-Fi one
 *   DCRT_ADHOC_BCAST=a.b.c.d broadcast address (default: the interface's)
 *   DCRT_TRACE_ADHOC=1     log every ad hoc call and event
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "hle.h"
#include "hle_adhoc.h"

/* ---- common ------------------------------------------------------------ */

static int g_trace = -1;
#define TRACE(...)                                                            \
    do {                                                                      \
        if (g_trace > 0)                                                      \
            fprintf(stderr, "[dcrt] adhoc: " __VA_ARGS__);                    \
    } while (0)
#define NOTE(...) fprintf(stderr, "[dcrt] adhoc: " __VA_ARGS__)

static uint64_t now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint16_t port_offset(void)
{
    static int off = -1;
    if (off < 0) {
        const char *e = getenv("DCRT_ADHOC_PORT_OFFSET");
        off = e ? atoi(e) : 10000;
        if (off < 0 || off > 60000)
            off = 10000;
    }
    return (uint16_t)off;
}

/* Vita port (host order) to the port we bind and send to. */
static uint16_t real_port(uint16_t vita_port)
{
    return vita_port < 1024 ? (uint16_t)(vita_port + port_offset()) : vita_port;
}

int adhoc_enabled(void)
{
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("DCRT_ADHOC");
        on = !(e && *e == '0');
        const char *t = getenv("DCRT_TRACE_ADHOC");
        g_trace = t && *t && *t != '0';
    }
    return on;
}

/* Own and broadcast address (network order), from DCRT_ADHOC_ADDR or the
 * first up, non-loopback IPv4 interface (Wi-Fi on a handheld). */
static uint32_t g_addr, g_bcast;

static int find_address(void)
{
    const char *a = getenv("DCRT_ADHOC_ADDR"), *b = getenv("DCRT_ADHOC_BCAST");
    struct in_addr ia;
    g_addr = g_bcast = 0;
    if (a && inet_pton(AF_INET, a, &ia) == 1)
        g_addr = ia.s_addr;
    struct ifaddrs *list = NULL, *best = NULL;
    if (getifaddrs(&list) == 0) {
        for (struct ifaddrs *i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET)
                continue;
            if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK))
                continue;
            const uint32_t ip = ((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr;
            if (g_addr ? ip == g_addr : !best) {
                best = i;
                if (g_addr)
                    break;
            }
        }
        if (best) {
            if (!g_addr)
                g_addr = ((struct sockaddr_in *)best->ifa_addr)->sin_addr.s_addr;
            if ((best->ifa_flags & IFF_BROADCAST) && best->ifa_broadaddr)
                g_bcast = ((struct sockaddr_in *)best->ifa_broadaddr)->sin_addr.s_addr;
            else if (best->ifa_netmask)
                g_bcast = g_addr | ~((struct sockaddr_in *)best->ifa_netmask)->sin_addr.s_addr;
        }
        freeifaddrs(list);
    }
    if (b && inet_pton(AF_INET, b, &ia) == 1)
        g_bcast = ia.s_addr;
    if (g_addr && !g_bcast)
        g_bcast = INADDR_BROADCAST;
    return g_addr != 0;
}

static const char *ip_str(uint32_t a, char buf[16])
{
    struct in_addr ia = {a};
    inet_ntop(AF_INET, &ia, buf, 16);
    return buf;
}

/* ---- SceNetCtl ad hoc --------------------------------------------------- */

#define NETCTL_STATE_DISCONNECTED 0
#define NETCTL_STATE_CONNECTED 3
#define NETCTL_EVENT_DISCONNECTED 1
#define NETCTL_EVENT_DISCONNECT_REQ_FINISHED 2
#define NETCTL_EVENT_IPOBTAINED 3
#define NETCTL_ERROR_INVALID_ADDR 0x80412102
#define NETCTL_ERROR_CALLBACK_MAX 0x80412103
#define NETCTL_ERROR_ID_NOT_FOUND 0x80412104

typedef void (*NetCtlCallback)(int event, void *arg);

static pthread_mutex_t g_ctl_m = PTHREAD_MUTEX_INITIALIZER;
static struct {
    NetCtlCallback fn;
    void *arg;
} g_ctl_cb[8];
static int g_ctl_state = NETCTL_STATE_DISCONNECTED;
static int g_ctl_event, g_ctl_event_sent;

static void ctl_set(int state, int event)
{
    pthread_mutex_lock(&g_ctl_m);
    g_ctl_state = state;
    g_ctl_event = event;
    pthread_mutex_unlock(&g_ctl_m);
}

int adhoc_netcheck(void)
{
    if (!adhoc_enabled())
        return 0;
    if (!find_address()) {
        NOTE("no network address (is Wi-Fi on?), local play unavailable\n");
        return 0;
    }
    char a[16], b[16];
    NOTE("connected as %s, broadcast %s\n", ip_str(g_addr, a), ip_str(g_bcast, b));
    ctl_set(NETCTL_STATE_CONNECTED, NETCTL_EVENT_IPOBTAINED);
    return 1;
}

static int hle_sceNetCtlAdhocGetState(int *state)
{
    if (!state)
        return NETCTL_ERROR_INVALID_ADDR;
    pthread_mutex_lock(&g_ctl_m);
    *state = g_ctl_state;
    pthread_mutex_unlock(&g_ctl_m);
    TRACE("NetCtlAdhocGetState -> %d\n", *state);
    return 0;
}

static int hle_sceNetCtlAdhocGetInAddr(uint32_t *addr)
{
    if (!addr)
        return NETCTL_ERROR_INVALID_ADDR;
    if (!g_addr)
        find_address();
    *addr = g_addr;
    char a[16];
    TRACE("NetCtlAdhocGetInAddr -> %s\n", ip_str(g_addr, a));
    return 0;
}

static int hle_sceNetCtlAdhocRegisterCallback(NetCtlCallback fn, void *arg, int *cid)
{
    if (!fn || !cid)
        return NETCTL_ERROR_INVALID_ADDR;
    pthread_mutex_lock(&g_ctl_m);
    int i = 0;
    while (i < 8 && g_ctl_cb[i].fn)
        i++;
    if (i < 8) {
        g_ctl_cb[i].fn = fn;
        g_ctl_cb[i].arg = arg;
        *cid = i;
    }
    pthread_mutex_unlock(&g_ctl_m);
    TRACE("NetCtlAdhocRegisterCallback %p -> %d\n", (void *)fn, i);
    return i < 8 ? 0 : (int)NETCTL_ERROR_CALLBACK_MAX;
}

static int hle_sceNetCtlAdhocUnregisterCallback(int cid)
{
    if (cid < 0 || cid >= 8)
        return NETCTL_ERROR_ID_NOT_FOUND;
    pthread_mutex_lock(&g_ctl_m);
    g_ctl_cb[cid].fn = NULL;
    pthread_mutex_unlock(&g_ctl_m);
    return 0;
}

static int hle_sceNetCtlAdhocDisconnect(void)
{
    NOTE("disconnect\n");
    ctl_set(NETCTL_STATE_DISCONNECTED, NETCTL_EVENT_DISCONNECT_REQ_FINISHED);
    return 0;
}

/* Callbacks run on the game's thread that calls sceNetCtlCheckCallback. */
static int hle_sceNetCtlCheckCallback(void)
{
    NetCtlCallback fn[8];
    void *arg[8];
    int n = 0, ev = 0;
    pthread_mutex_lock(&g_ctl_m);
    if (g_ctl_event && g_ctl_event != g_ctl_event_sent) {
        ev = g_ctl_event;
        g_ctl_event_sent = ev;
        for (int i = 0; i < 8; i++)
            if (g_ctl_cb[i].fn) {
                fn[n] = g_ctl_cb[i].fn;
                arg[n++] = g_ctl_cb[i].arg;
            }
    }
    pthread_mutex_unlock(&g_ctl_m);
    for (int i = 0; i < n; i++) {
        TRACE("NetCtl adhoc event %d -> callback %p\n", ev, (void *)fn[i]);
        fn[i](ev, arg[i]);
    }
    return 0;
}

/* ---- SceNet sockets ----------------------------------------------------- */

#define NET_SOCK_DGRAM 2
#define NET_SOCK_DGRAM_P2P 6
#define NET_SOL_SOCKET 0xFFFF
#define NET_SO_REUSEADDR 0x0004
#define NET_SO_BROADCAST 0x0020
#define NET_SO_REUSEPORT 0x0200
#define NET_SO_SNDBUF 0x1001
#define NET_SO_RCVBUF 0x1002
#define NET_SO_SNDTIMEO 0x1005
#define NET_SO_RCVTIMEO 0x1006
#define NET_SO_NBIO 0x1100
#define NET_ERROR_EBADF 0x80410109
#define NET_ERROR_EINVAL 0x80410116
#define NET_ERROR_EMFILE 0x80410118
#define NET_ERROR_EADDRINUSE 0x80410130
#define NET_ERROR_EPROTONOSUPPORT 0x8041012b

/* SceNetSockaddrIn: len, family, port (net order), addr, vport, zero[6]. */
typedef struct {
    uint8_t len, family;
    uint16_t port;
    uint32_t addr;
    uint16_t vport;
    uint8_t zero[6];
} VitaSockaddrIn;

#define MAX_SOCKS 32
#define SOCK_BASE 0x100
static pthread_mutex_t g_sock_m = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int fd; /* 0 = free slot, else fd + 1 */
    int type;
    uint16_t port, vport; /* host order, as the game asked */
    int nbio;
} g_sock[MAX_SOCKS];

int adhoc_socket_fd(int id, uint16_t *vport)
{
    const int i = id - SOCK_BASE;
    if (i < 0 || i >= MAX_SOCKS || !g_sock[i].fd)
        return -1;
    if (vport)
        *vport = g_sock[i].vport;
    return g_sock[i].fd - 1;
}

static int hle_sceNetSocket(const char *name, int domain, int type, int protocol)
{
    if (type != NET_SOCK_DGRAM && type != NET_SOCK_DGRAM_P2P) {
        NOTE("socket \"%s\" type %d not supported\n", name ? name : "", type);
        return NET_ERROR_EPROTONOSUPPORT;
    }
    const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return NET_ERROR_EMFILE;
    pthread_mutex_lock(&g_sock_m);
    int i = 0;
    while (i < MAX_SOCKS && g_sock[i].fd)
        i++;
    if (i < MAX_SOCKS) {
        memset(&g_sock[i], 0, sizeof(g_sock[i]));
        g_sock[i].fd = fd + 1;
        g_sock[i].type = type;
    }
    pthread_mutex_unlock(&g_sock_m);
    if (i == MAX_SOCKS) {
        close(fd);
        return NET_ERROR_EMFILE;
    }
    NOTE("socket \"%s\" domain %d type %d proto %d -> %#x\n", name ? name : "", domain,
         type, protocol, SOCK_BASE + i);
    return SOCK_BASE + i;
}

static int hle_sceNetBind(int id, const VitaSockaddrIn *sa, unsigned len)
{
    const int fd = adhoc_socket_fd(id, NULL);
    if (fd < 0)
        return NET_ERROR_EBADF;
    if (!sa || len < 8)
        return NET_ERROR_EINVAL;
    const int i = id - SOCK_BASE;
    g_sock[i].port = ntohs(sa->port);
    g_sock[i].vport = ntohs(sa->vport);
    struct sockaddr_in in = {0};
    in.sin_family = AF_INET;
    in.sin_port = htons(real_port(g_sock[i].port));
    in.sin_addr.s_addr = htonl(INADDR_ANY); /* broadcasts need the any address */
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(fd, (struct sockaddr *)&in, sizeof(in)) < 0) {
        NOTE("bind %#x port %u: %s\n", id, real_port(g_sock[i].port), strerror(errno));
        return errno == EADDRINUSE ? (int)NET_ERROR_EADDRINUSE : (int)NET_ERROR_EINVAL;
    }
    NOTE("bind %#x port %u (udp %u) vport %u\n", id, g_sock[i].port,
         real_port(g_sock[i].port), g_sock[i].vport);
    return 0;
}

static int hle_sceNetSetsockopt(int id, int level, int opt, const void *val, unsigned len)
{
    const int fd = adhoc_socket_fd(id, NULL);
    if (fd < 0)
        return NET_ERROR_EBADF;
    const int v = val && len >= 4 ? *(const int *)val : 0;
    TRACE("setsockopt %#x level %#x opt %#x val %d\n", id, level, opt, v);
    if (level != NET_SOL_SOCKET)
        return 0;
    switch (opt) {
    case NET_SO_BROADCAST:
        setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &v, sizeof(v));
        break;
    case NET_SO_REUSEADDR:
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &v, sizeof(v));
        break;
    case NET_SO_REUSEPORT:
        setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &v, sizeof(v));
        break;
    case NET_SO_SNDBUF:
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &v, sizeof(v));
        break;
    case NET_SO_RCVBUF:
        setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &v, sizeof(v));
        break;
    case NET_SO_SNDTIMEO:
    case NET_SO_RCVTIMEO: {
        struct timeval tv = {v / 1000000, v % 1000000};
        setsockopt(fd, SOL_SOCKET, opt == NET_SO_SNDTIMEO ? SO_SNDTIMEO : SO_RCVTIMEO,
                   &tv, sizeof(tv));
        break;
    }
    case NET_SO_NBIO:
        g_sock[id - SOCK_BASE].nbio = v;
        break;
    default:
        break; /* crypto, signature, policy: nothing to do */
    }
    return 0;
}

static int hle_sceNetSocketClose(int id)
{
    const int fd = adhoc_socket_fd(id, NULL);
    if (fd < 0)
        return NET_ERROR_EBADF;
    pthread_mutex_lock(&g_sock_m);
    g_sock[id - SOCK_BASE].fd = 0;
    pthread_mutex_unlock(&g_sock_m);
    close(fd);
    TRACE("close %#x\n", id);
    return 0;
}

/* ---- SceNetAdhocMatching ------------------------------------------------- */

#define M_ERR_INVALID_MODE 0x80413101
#define M_ERR_INVALID_MAXNUM 0x80413103
#define M_ERR_INVALID_OPTLEN 0x80413105
#define M_ERR_INVALID_ARG 0x80413106
#define M_ERR_INVALID_ID 0x80413107
#define M_ERR_NO_SPACE 0x80413109
#define M_ERR_IS_RUNNING 0x8041310a
#define M_ERR_NOT_RUNNING 0x8041310b
#define M_ERR_UNKNOWN_TARGET 0x8041310c
#define M_ERR_TARGET_NOT_READY 0x8041310d
#define M_ERR_EXCEED_MAXNUM 0x8041310e
#define M_ERR_REQUEST_IN_PROGRESS 0x8041310f
#define M_ERR_ALREADY_ESTABLISHED 0x80413110
#define M_ERR_ALREADY_INITIALIZED 0x80413112
#define M_ERR_NOT_INITIALIZED 0x80413113
#define M_ERR_PORT_IN_USE 0x80413114
#define M_ERR_INVALID_DATALEN 0x80413116
#define M_ERR_NOT_ESTABLISHED 0x80413117
#define M_ERR_DATA_BUSY 0x80413118

enum { MODE_PARENT = 1, MODE_CHILD = 2, MODE_P2P = 3 };

/* Events passed to the game's handler (same numbers as the PSP's). */
enum {
    EV_HELLO = 1,
    EV_REQUEST = 2,
    EV_LEAVE = 3,
    EV_DENY = 4,
    EV_CANCEL = 5,
    EV_ACCEPT = 6,
    EV_ESTABLISHED = 7,
    EV_TIMEOUT = 8,
    EV_ERROR = 9,
    EV_BYE = 10,
    EV_DATA = 11,
    EV_DATA_ACK = 12,
    EV_DATA_TIMEOUT = 13,
};

/* Our packets. */
enum {
    PK_HELLO = 1,    /* host -> everyone (broadcast), hello opt */
    PK_REQUEST,      /* joiner -> host, opt */
    PK_ACCEPT,       /* host -> joiner, opt */
    PK_COMPLETE,     /* joiner -> host, after ACCEPT */
    PK_DENY,         /* host -> joiner, opt */
    PK_CANCEL,       /* joiner -> host: request withdrawn, opt */
    PK_BYE,          /* either way: leaving an established link */
    PK_KEEPALIVE,
    PK_DATA,         /* seq, data */
    PK_DATA_ACK,     /* seq */
};

#define PK_MAGIC 0x4D41434Du /* "MCAM" */
#define PK_VERSION 1
#define MAX_OPT 9000

typedef struct {
    uint32_t magic;
    uint8_t version, type, mode, pad;
    uint32_t seq;
    uint32_t len; /* bytes after the header */
} PkHeader;

enum { PEER_SEEN = 1, PEER_REQUESTING, PEER_REQUESTED, PEER_ACCEPTED, PEER_ESTABLISHED };

typedef struct {
    uint32_t addr; /* network order; 0 = free slot */
    uint16_t port; /* network order, the port it sends from */
    int state;
    uint64_t last_rx;
    /* SendData in flight */
    int data_busy;
    uint32_t data_seq;
    uint64_t data_next;
    int data_tries;
    uint32_t data_len;
    uint8_t *data;
    uint32_t rx_seq; /* last DATA seq delivered from this peer */
} Peer;

#define MAX_PEERS 16
#define MAX_CTX 8

typedef void (*MatchingHandler)(int id, int event, uint32_t *addr, int optlen, void *opt);

typedef struct {
    int used, running;
    int mode, max_members;
    uint16_t port; /* Vita port, host order */
    int rxbuflen;
    uint32_t hello_us, keepalive_us, rexmt_us;
    int retry;
    MatchingHandler handler;
    int fd;
    pthread_t th;
    volatile int stop, alive;
    uint8_t *hello_opt;
    int hello_len;
    uint64_t next_hello, next_keepalive;
    uint32_t seq;
    Peer peer[MAX_PEERS];
} Ctx;

static pthread_mutex_t g_m_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_m_inited;
static Ctx g_ctx[MAX_CTX];

/* Events are queued under the lock and handed to the game after it's
 * released, so the handler can call back into the matching library. */
typedef struct {
    int event;
    uint32_t addr;
    int optlen;
    uint8_t *opt;
} Event;
#define MAX_EVENTS 64
typedef struct {
    Event ev[MAX_EVENTS];
    int n;
} EventList;

static void ev_push(EventList *l, int event, uint32_t addr, const void *opt, int optlen)
{
    if (l->n == MAX_EVENTS)
        return;
    Event *e = &l->ev[l->n++];
    e->event = event;
    e->addr = addr;
    e->optlen = opt && optlen > 0 ? optlen : 0;
    e->opt = NULL;
    if (e->optlen) {
        e->opt = malloc((size_t)e->optlen);
        memcpy(e->opt, opt, (size_t)e->optlen);
    }
}

static const char *ev_name(int e)
{
    static const char *n[] = {"?", "HELLO", "REQUEST", "LEAVE", "DENY", "CANCEL", "ACCEPT",
                              "ESTABLISHED", "TIMEOUT", "ERROR", "BYE", "DATA", "DATA_ACK",
                              "DATA_TIMEOUT"};
    return e > 0 && e <= EV_DATA_TIMEOUT ? n[e] : n[0];
}

static void ev_deliver(int id, MatchingHandler h, EventList *l)
{
    for (int i = 0; i < l->n; i++) {
        Event *e = &l->ev[i];
        char a[16];
        if (g_trace > 0 || (e->event != EV_HELLO && e->event != EV_DATA && e->event != EV_DATA_ACK))
            NOTE("matching %d event %s from %s, %d bytes\n", id, ev_name(e->event),
                 ip_str(e->addr, a), e->optlen);
        uint32_t addr = e->addr;
        if (h)
            h(id, e->event, &addr, e->optlen, e->optlen ? e->opt : NULL);
        free(e->opt);
    }
    l->n = 0;
}

static Ctx *ctx_get(int id)
{
    return id >= 1 && id <= MAX_CTX && g_ctx[id - 1].used ? &g_ctx[id - 1] : NULL;
}

static Peer *peer_find(Ctx *c, uint32_t addr)
{
    for (int i = 0; i < MAX_PEERS; i++)
        if (c->peer[i].addr == addr)
            return &c->peer[i];
    return NULL;
}

static Peer *peer_add(Ctx *c, uint32_t addr, uint16_t port)
{
    Peer *p = peer_find(c, addr);
    if (p)
        return p;
    for (int i = 0; i < MAX_PEERS; i++)
        if (!c->peer[i].addr) {
            p = &c->peer[i];
            memset(p, 0, sizeof(*p));
            p->addr = addr;
            p->port = port ? port : htons(real_port(c->port));
            p->last_rx = now_us();
            return p;
        }
    return NULL;
}

static void peer_drop(Peer *p)
{
    free(p->data);
    memset(p, 0, sizeof(*p));
}

static int established_count(Ctx *c)
{
    int n = 0;
    for (int i = 0; i < MAX_PEERS; i++)
        if (c->peer[i].addr && c->peer[i].state == PEER_ESTABLISHED)
            n++;
    return n;
}

static void send_pk(Ctx *c, uint32_t addr, uint16_t port, int type, uint32_t seq,
                    const void *body, uint32_t len)
{
    uint8_t buf[sizeof(PkHeader) + MAX_OPT];
    if (len > MAX_OPT)
        len = MAX_OPT;
    PkHeader h = {PK_MAGIC, PK_VERSION, (uint8_t)type, (uint8_t)c->mode, 0, seq, len};
    memcpy(buf, &h, sizeof(h));
    if (len)
        memcpy(buf + sizeof(h), body, len);
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = port ? port : htons(real_port(c->port));
    to.sin_addr.s_addr = addr;
    sendto(c->fd, buf, sizeof(h) + len, MSG_DONTWAIT, (struct sockaddr *)&to, sizeof(to));
}

static void handle_packet(Ctx *c, int id, const uint8_t *buf, ssize_t n,
                          const struct sockaddr_in *from, EventList *ev)
{
    if (n < (ssize_t)sizeof(PkHeader))
        return;
    PkHeader h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != PK_MAGIC || h.version != PK_VERSION || h.len > (uint32_t)(n - sizeof(h)))
        return;
    const uint32_t addr = from->sin_addr.s_addr;
    if (addr == g_addr)
        return; /* our own broadcast */
    const uint8_t *body = buf + sizeof(h);
    const int len = (int)h.len;
    Peer *p = peer_find(c, addr);
    if (p)
        p->last_rx = now_us();

    switch (h.type) {
    case PK_HELLO:
        /* Children and P2P peers report hosts they hear, until joined. */
        if (c->mode == MODE_PARENT || h.mode == MODE_CHILD)
            break;
        if (c->mode == MODE_CHILD && established_count(c))
            break;
        if (!p)
            p = peer_add(c, addr, from->sin_port);
        if (p && p->state <= PEER_SEEN) {
            p->state = PEER_SEEN;
            ev_push(ev, EV_HELLO, addr, body, len);
        }
        break;
    case PK_REQUEST:
        if (c->mode == MODE_CHILD)
            break;
        if (!p)
            p = peer_add(c, addr, from->sin_port);
        if (!p)
            break;
        if (p->state == PEER_ESTABLISHED || p->state == PEER_ACCEPTED) {
            /* Lost ACCEPT: send it again. */
            send_pk(c, addr, p->port, PK_ACCEPT, 0, NULL, 0);
            break;
        }
        if (p->state != PEER_REQUESTED) {
            p->state = PEER_REQUESTED;
            ev_push(ev, EV_REQUEST, addr, body, len);
        }
        break;
    case PK_ACCEPT:
        if (!p || (p->state != PEER_REQUESTING && p->state != PEER_ESTABLISHED))
            break;
        send_pk(c, addr, p->port, PK_COMPLETE, 0, NULL, 0);
        if (p->state == PEER_REQUESTING) {
            p->state = PEER_ESTABLISHED;
            ev_push(ev, EV_ACCEPT, addr, body, len);
            ev_push(ev, EV_ESTABLISHED, addr, NULL, 0);
        }
        break;
    case PK_COMPLETE:
        if (p && p->state == PEER_ACCEPTED) {
            p->state = PEER_ESTABLISHED;
            ev_push(ev, EV_ESTABLISHED, addr, NULL, 0);
        }
        break;
    case PK_DENY:
        if (p && p->state == PEER_REQUESTING) {
            p->state = PEER_SEEN;
            ev_push(ev, EV_DENY, addr, body, len);
        }
        break;
    case PK_CANCEL:
        if (p && (p->state == PEER_REQUESTED || p->state == PEER_ACCEPTED)) {
            ev_push(ev, EV_CANCEL, addr, body, len);
            peer_drop(p);
        }
        break;
    case PK_BYE:
        if (p && p->state == PEER_ESTABLISHED) {
            ev_push(ev, EV_BYE, addr, NULL, 0);
            peer_drop(p);
        }
        break;
    case PK_KEEPALIVE:
        break;
    case PK_DATA:
        if (!p || p->state != PEER_ESTABLISHED)
            break;
        send_pk(c, addr, p->port, PK_DATA_ACK, h.seq, NULL, 0);
        if (h.seq != p->rx_seq) { /* a resend of what we have is only acked */
            p->rx_seq = h.seq;
            ev_push(ev, EV_DATA, addr, body, len);
        }
        break;
    case PK_DATA_ACK:
        if (p && p->data_busy && h.seq == p->data_seq) {
            p->data_busy = 0;
            free(p->data);
            p->data = NULL;
            ev_push(ev, EV_DATA_ACK, addr, NULL, 0);
        }
        break;
    }
}

static void timers(Ctx *c, EventList *ev)
{
    const uint64_t t = now_us();
    if (c->mode != MODE_CHILD && t >= c->next_hello) {
        const int full = c->mode == MODE_PARENT && established_count(c) + 1 >= c->max_members;
        if (!full)
            send_pk(c, g_bcast, 0, PK_HELLO, 0, c->hello_opt, (uint32_t)c->hello_len);
        c->next_hello = t + c->hello_us;
    }
    const int ka = t >= c->next_keepalive;
    if (ka)
        c->next_keepalive = t + c->keepalive_us;
    /* A peer is lost after (retry + 1) keep-alive periods of silence, but
     * never sooner than 5 s, since handheld Wi-Fi can stall briefly. */
    uint64_t lost = (uint64_t)c->keepalive_us * (uint64_t)(c->retry + 1);
    if (lost < 5000000)
        lost = 5000000;
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &c->peer[i];
        if (!p->addr)
            continue;
        if (p->state == PEER_SEEN) {
            if (t - p->last_rx > lost) /* host stopped announcing */
                peer_drop(p);
            continue;
        }
        if (t - p->last_rx > lost) {
            ev_push(ev, EV_TIMEOUT, p->addr, NULL, 0);
            peer_drop(p);
            continue;
        }
        if (p->state == PEER_REQUESTING && ka) /* resend the join request */
            send_pk(c, p->addr, p->port, PK_REQUEST, 0, NULL, 0);
        if (p->state == PEER_ACCEPTED && ka)
            send_pk(c, p->addr, p->port, PK_ACCEPT, 0, NULL, 0);
        if (p->state == PEER_ESTABLISHED && ka)
            send_pk(c, p->addr, p->port, PK_KEEPALIVE, 0, NULL, 0);
        if (p->state == PEER_ESTABLISHED && p->data_busy && t >= p->data_next) {
            if (p->data_tries++ > c->retry) {
                p->data_busy = 0;
                free(p->data);
                p->data = NULL;
                ev_push(ev, EV_DATA_TIMEOUT, p->addr, NULL, 0);
            } else {
                send_pk(c, p->addr, p->port, PK_DATA, p->data_seq, p->data, p->data_len);
                p->data_next = t + c->rexmt_us;
            }
        }
    }
}

static void *matching_thread(void *arg)
{
    Ctx *c = arg;
    const int id = (int)(c - g_ctx) + 1;
    uint8_t *buf = malloc(sizeof(PkHeader) + MAX_OPT);
    EventList *ev = calloc(1, sizeof(*ev));
    c->alive = 1;
    while (!c->stop) {
        struct pollfd pf = {c->fd, POLLIN, 0};
        poll(&pf, 1, 10);
        pthread_mutex_lock(&g_m_lock);
        MatchingHandler h = c->handler;
        for (int k = 0; k < 32; k++) {
            struct sockaddr_in from;
            socklen_t fl = sizeof(from);
            const ssize_t n = recvfrom(c->fd, buf, sizeof(PkHeader) + MAX_OPT, MSG_DONTWAIT,
                                       (struct sockaddr *)&from, &fl);
            if (n < 0)
                break;
            handle_packet(c, id, buf, n, &from, ev);
        }
        timers(c, ev);
        pthread_mutex_unlock(&g_m_lock);
        ev_deliver(id, h, ev);
    }
    free(buf);
    free(ev);
    pthread_mutex_lock(&g_m_lock);
    close(c->fd);
    c->fd = -1;
    pthread_mutex_unlock(&g_m_lock);
    c->alive = 0;
    return NULL;
}

static int hle_sceNetAdhocMatchingInit(unsigned pool_size, void *pool)
{
    (void)pool;
    adhoc_enabled();
    pthread_mutex_lock(&g_m_lock);
    const int was = g_m_inited;
    g_m_inited = 1;
    pthread_mutex_unlock(&g_m_lock);
    NOTE("MatchingInit pool %u\n", pool_size);
    return was ? (int)M_ERR_ALREADY_INITIALIZED : 0;
}

static int hle_sceNetAdhocMatchingCreate(int mode, int max_members, unsigned port,
                                         int rxbuflen, unsigned hello_us, unsigned keepalive_us,
                                         int retry, unsigned rexmt_us, MatchingHandler handler)
{
    NOTE("MatchingCreate mode %d max %d port %u rxbuf %d hello %u keepalive %u retry %d "
         "rexmt %u handler %p\n",
         mode, max_members, port & 0xffff, rxbuflen, hello_us, keepalive_us, retry, rexmt_us,
         (void *)handler);
    if (!g_m_inited)
        return M_ERR_NOT_INITIALIZED;
    if (mode < MODE_PARENT || mode > MODE_P2P)
        return M_ERR_INVALID_MODE;
    if (max_members < 2 || max_members > MAX_PEERS)
        return M_ERR_INVALID_MAXNUM;
    pthread_mutex_lock(&g_m_lock);
    int i = 0;
    while (i < MAX_CTX && g_ctx[i].used)
        i++;
    int rc = M_ERR_NO_SPACE;
    if (i < MAX_CTX) {
        for (int k = 0; k < MAX_CTX; k++)
            if (g_ctx[k].used && g_ctx[k].port == (port & 0xffff))
                i = -1;
        if (i < 0) {
            rc = M_ERR_PORT_IN_USE;
        } else {
            Ctx *c = &g_ctx[i];
            memset(c, 0, sizeof(*c));
            c->used = 1;
            c->mode = mode;
            c->max_members = max_members;
            c->port = (uint16_t)port;
            c->rxbuflen = rxbuflen;
            c->hello_us = hello_us ? hello_us : 1000000;
            c->keepalive_us = keepalive_us ? keepalive_us : 1000000;
            c->rexmt_us = rexmt_us ? rexmt_us : 200000;
            c->retry = retry > 0 ? retry : 3;
            c->handler = handler;
            c->fd = -1;
            rc = i + 1;
        }
    }
    pthread_mutex_unlock(&g_m_lock);
    return rc;
}

static int hle_sceNetAdhocMatchingStart(int id, int prio, int stack, int cpu, int hello_len,
                                        const void *hello)
{
    (void)prio, (void)stack, (void)cpu;
    NOTE("MatchingStart %d hello %d bytes\n", id, hello_len);
    if (!g_addr && !find_address())
        return M_ERR_NOT_INITIALIZED;
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    int rc = 0;
    if (!c)
        rc = M_ERR_INVALID_ID;
    else if (c->running)
        rc = M_ERR_IS_RUNNING;
    else if (hello_len < 0 || hello_len > MAX_OPT || (hello_len && !hello))
        rc = M_ERR_INVALID_OPTLEN;
    if (rc) {
        pthread_mutex_unlock(&g_m_lock);
        return rc;
    }
    c->fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    const int one = 1;
    setsockopt(c->fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
    setsockopt(c->fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in in = {0};
    in.sin_family = AF_INET;
    in.sin_port = htons(real_port(c->port));
    in.sin_addr.s_addr = htonl(INADDR_ANY);
    if (c->fd < 0 || bind(c->fd, (struct sockaddr *)&in, sizeof(in)) < 0) {
        NOTE("matching %d: can't use udp port %u: %s\n", id, real_port(c->port),
             strerror(errno));
        if (c->fd >= 0)
            close(c->fd);
        c->fd = -1;
        pthread_mutex_unlock(&g_m_lock);
        return M_ERR_PORT_IN_USE;
    }
    free(c->hello_opt);
    c->hello_opt = NULL;
    c->hello_len = hello_len;
    if (hello_len) {
        c->hello_opt = malloc((size_t)hello_len);
        memcpy(c->hello_opt, hello, (size_t)hello_len);
    }
    c->next_hello = c->next_keepalive = 0;
    c->stop = 0;
    if (pthread_create(&c->th, NULL, matching_thread, c)) {
        close(c->fd);
        c->fd = -1;
        rc = M_ERR_NO_SPACE;
    } else {
        c->running = 1;
    }
    pthread_mutex_unlock(&g_m_lock);
    return rc;
}

static int hle_sceNetAdhocMatchingStop(int id)
{
    NOTE("MatchingStop %d\n", id);
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    if (!c || !c->running) {
        pthread_mutex_unlock(&g_m_lock);
        return c ? (int)M_ERR_NOT_RUNNING : (int)M_ERR_INVALID_ID;
    }
    for (int i = 0; i < MAX_PEERS; i++) {
        Peer *p = &c->peer[i];
        if (p->addr && p->state == PEER_ESTABLISHED)
            send_pk(c, p->addr, p->port, PK_BYE, 0, NULL, 0);
        else if (p->addr && p->state == PEER_REQUESTING)
            send_pk(c, p->addr, p->port, PK_CANCEL, 0, NULL, 0);
        if (p->addr)
            peer_drop(p);
    }
    c->stop = 1;
    c->running = 0;
    const pthread_t th = c->th;
    pthread_mutex_unlock(&g_m_lock);
    /* The game may call Stop from inside its handler, on our thread. */
    if (!pthread_equal(th, pthread_self()))
        pthread_join(th, NULL);
    else
        pthread_detach(th);
    return 0;
}

static int hle_sceNetAdhocMatchingDelete(int id)
{
    NOTE("MatchingDelete %d\n", id);
    Ctx *c = ctx_get(id);
    if (!c)
        return M_ERR_INVALID_ID;
    if (c->running)
        return M_ERR_IS_RUNNING;
    for (int i = 0; i < 100 && c->alive; i++) /* a Stop from its own handler */
        usleep(10000);
    pthread_mutex_lock(&g_m_lock);
    free(c->hello_opt);
    memset(c, 0, sizeof(*c));
    pthread_mutex_unlock(&g_m_lock);
    return 0;
}

static int hle_sceNetAdhocMatchingTerm(void)
{
    NOTE("MatchingTerm\n");
    for (int i = 1; i <= MAX_CTX; i++) {
        Ctx *c = ctx_get(i);
        if (c && c->running)
            hle_sceNetAdhocMatchingStop(i);
        if (ctx_get(i))
            hle_sceNetAdhocMatchingDelete(i);
    }
    g_m_inited = 0;
    return 0;
}

static int hle_sceNetAdhocMatchingSetHelloOpt(int id, int len, const void *opt)
{
    TRACE("MatchingSetHelloOpt %d %d bytes\n", id, len);
    if (len < 0 || len > MAX_OPT || (len && !opt))
        return M_ERR_INVALID_OPTLEN;
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    if (c) {
        free(c->hello_opt);
        c->hello_opt = NULL;
        c->hello_len = len;
        if (len) {
            c->hello_opt = malloc((size_t)len);
            memcpy(c->hello_opt, opt, (size_t)len);
        }
        c->next_hello = 0; /* announce the change now */
    }
    pthread_mutex_unlock(&g_m_lock);
    return c ? 0 : (int)M_ERR_INVALID_ID;
}

/* The joiner picks a host (sends a join request); the host picks a joiner
 * that asked (accepts it). In P2P mode either side may go first. */
static int hle_sceNetAdhocMatchingSelectTarget(int id, const uint32_t *target, int len,
                                               const void *opt)
{
    char a[16];
    NOTE("MatchingSelectTarget %d %s, %d bytes\n", id, target ? ip_str(*target, a) : "-", len);
    if (!target)
        return M_ERR_INVALID_ARG;
    if (len < 0 || len > MAX_OPT || (len && !opt))
        return M_ERR_INVALID_OPTLEN;
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    int rc = 0;
    Peer *p = c ? peer_find(c, *target) : NULL;
    if (!c)
        rc = M_ERR_INVALID_ID;
    else if (!c->running)
        rc = M_ERR_NOT_RUNNING;
    else if (!p)
        rc = M_ERR_UNKNOWN_TARGET;
    else if (p->state == PEER_ESTABLISHED)
        rc = M_ERR_ALREADY_ESTABLISHED;
    else if (p->state == PEER_REQUESTING || p->state == PEER_ACCEPTED)
        rc = M_ERR_REQUEST_IN_PROGRESS;
    else if (p->state == PEER_REQUESTED) {
        /* host accepting a joiner */
        if (c->mode == MODE_PARENT && established_count(c) + 1 >= c->max_members)
            rc = M_ERR_EXCEED_MAXNUM;
        else {
            p->state = PEER_ACCEPTED;
            send_pk(c, p->addr, p->port, PK_ACCEPT, 0, opt, (uint32_t)len);
        }
    } else if (c->mode == MODE_PARENT) {
        rc = M_ERR_TARGET_NOT_READY;
    } else {
        /* joiner asking a host */
        if (c->mode == MODE_CHILD && established_count(c))
            rc = M_ERR_EXCEED_MAXNUM;
        else {
            p->state = PEER_REQUESTING;
            p->last_rx = now_us();
            send_pk(c, p->addr, p->port, PK_REQUEST, 0, opt, (uint32_t)len);
        }
    }
    pthread_mutex_unlock(&g_m_lock);
    if (rc)
        NOTE("MatchingSelectTarget -> %#x\n", (unsigned)rc);
    return rc;
}

static int hle_sceNetAdhocMatchingCancelTarget(int id, const uint32_t *target)
{
    char a[16];
    NOTE("MatchingCancelTarget %d %s\n", id, target ? ip_str(*target, a) : "-");
    if (!target)
        return M_ERR_INVALID_ARG;
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    Peer *p = c ? peer_find(c, *target) : NULL;
    int rc = 0;
    if (!c)
        rc = M_ERR_INVALID_ID;
    else if (!p)
        rc = M_ERR_UNKNOWN_TARGET;
    else {
        if (p->state == PEER_ESTABLISHED)
            send_pk(c, p->addr, p->port, PK_BYE, 0, NULL, 0);
        else if (p->state == PEER_REQUESTED || p->state == PEER_ACCEPTED)
            send_pk(c, p->addr, p->port, PK_DENY, 0, NULL, 0);
        else if (p->state == PEER_REQUESTING)
            send_pk(c, p->addr, p->port, PK_CANCEL, 0, NULL, 0);
        if (p->state == PEER_SEEN)
            ; /* nothing to tell; keep hearing its hellos */
        else
            peer_drop(p);
    }
    pthread_mutex_unlock(&g_m_lock);
    return rc;
}

static int hle_sceNetAdhocMatchingSendData(int id, const uint32_t *target, int len,
                                           const void *data)
{
    char a[16];
    TRACE("MatchingSendData %d %s %d bytes\n", id, target ? ip_str(*target, a) : "-", len);
    if (!target)
        return M_ERR_INVALID_ARG;
    if (len <= 0 || len > MAX_OPT || !data)
        return M_ERR_INVALID_DATALEN;
    pthread_mutex_lock(&g_m_lock);
    Ctx *c = ctx_get(id);
    Peer *p = c ? peer_find(c, *target) : NULL;
    int rc = 0;
    if (!c)
        rc = M_ERR_INVALID_ID;
    else if (!c->running)
        rc = M_ERR_NOT_RUNNING;
    else if (!p)
        rc = M_ERR_UNKNOWN_TARGET;
    else if (p->state != PEER_ESTABLISHED)
        rc = M_ERR_NOT_ESTABLISHED;
    else if (p->data_busy)
        rc = M_ERR_DATA_BUSY;
    else {
        p->data = malloc((size_t)len);
        memcpy(p->data, data, (size_t)len);
        p->data_len = (uint32_t)len;
        p->data_seq = ++c->seq ? c->seq : ++c->seq;
        p->data_busy = 1;
        p->data_tries = 0;
        p->data_next = now_us() + c->rexmt_us;
        send_pk(c, p->addr, p->port, PK_DATA, p->data_seq, data, (uint32_t)len);
    }
    pthread_mutex_unlock(&g_m_lock);
    return rc;
}

/* ---- network check dialog ---------------------------------------------- */

static int g_netcheck_ok;

/* SceNetCheckDialogParam: mode at +0x50 (after sdkVersion and the 0x4C
 * byte common dialog param). */
int adhoc_netcheck_init(const void *param)
{
    g_netcheck_ok = 0;
    if (!param)
        return 0;
    int32_t mode;
    memcpy(&mode, (const uint8_t *)param + 0x50, 4);
    NOTE("network check dialog, mode %d%s\n", mode, mode == 1 ? " (ad hoc)" : "");
    if (mode != 1)
        return 0;
    g_netcheck_ok = adhoc_netcheck();
    return 1;
}

int adhoc_netcheck_ok(void) { return g_netcheck_ok; }

/* ---- not used for ad hoc, logged so the game's use shows in the log ---- */

const HleNamed hle_adhoc_table[] = {
    HLE("SceNetCtl", sceNetCtlAdhocGetState),
    HLE("SceNetCtl", sceNetCtlAdhocGetInAddr),
    HLE("SceNetCtl", sceNetCtlAdhocRegisterCallback),
    HLE("SceNetCtl", sceNetCtlAdhocUnregisterCallback),
    HLE("SceNetCtl", sceNetCtlAdhocDisconnect),
    HLE("SceNetCtl", sceNetCtlCheckCallback),
    HLE("SceNet", sceNetSocket),
    HLE("SceNet", sceNetBind),
    HLE("SceNet", sceNetSetsockopt),
    HLE("SceNet", sceNetSocketClose),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingInit),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingTerm),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingCreate),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingStart),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingStop),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingDelete),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingSetHelloOpt),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingSelectTarget),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingCancelTarget),
    HLE("SceNetAdhocMatching", sceNetAdhocMatchingSendData),
};
const unsigned hle_adhoc_count = sizeof(hle_adhoc_table) / sizeof(hle_adhoc_table[0]);
