/*
 * ps3recomp - sceNpSignaling HLE (see sceNpSignaling.h)
 *
 * A connection is one peer seen from one context. Activating it asks the
 * signaling server (np_signal_client.h) where the peer is and tells the
 * peer; the answer makes the connection ACTIVE, and the title's handlers
 * hear ESTABLISHED a moment later (PS3_NP_SIGNALING_DELAY_MS, default 500:
 * on PSN it took a round trip or two, and titles that act on the event count
 * on having filed the connection id first). A peer that activates one to us
 * gives EXT_PEER_ACTIVATED, both sides activated EXT_MUTUAL_ACTIVATED. A
 * peer that cannot be found within 15 seconds gives DEAD (TIMEOUT), one
 * that leaves DEAD (TERMINATED_BY_PEER).
 *
 * Players on other networks: the title's P2P socket probes the server's UDP
 * port (so the server can tell peers how that socket looks from outside),
 * and once a peer's address is known both sides punch toward each other. A
 * punch answered both ways makes the path direct; a peer still silent after
 * 3 seconds gets our datagrams through the server's relay (always, with
 * PS3_NP_SIGNALING_RELAY=1). ESTABLISHED waits for one or the other; with
 * neither after 15 seconds the connection is DEAD (PEER_UNREACHABLE). The
 * signaling datagrams never reach the title (np_psnr's P2P hooks).
 *
 * The title tells its peers apart by address, so each connection has one it
 * keeps while it lives (title_ip): the first the server gave, or a made-up
 * one when that is another connection's too (two players behind one router,
 * both said to be on its P2P port) or not known. The hooks put it in place
 * of the address the peer is really at, which may change.
 *
 * Handler calls are queued for the title's next cellSysutilCheckCallback,
 * which also runs np_signaling_pump through np_psnr's ticks.
 */

#include "sceNpSignaling.h"
#include "np_signal_client.h"
#include "np_psnr.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../../runtime/ppu/ppu_memory.h"   /* vm_write*: guest EA -> host, byte-swapped */

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
static SRWLOCK s_lock = SRWLOCK_INIT;
#  define LOCK()   AcquireSRWLockExclusive(&s_lock)
#  define UNLOCK() ReleaseSRWLockExclusive(&s_lock)
#else
#  include <pthread.h>
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
#  define LOCK()   pthread_mutex_lock(&s_lock)
#  define UNLOCK() pthread_mutex_unlock(&s_lock)
#endif

s32 cellSysutilQueueGuestCallbackArgs(u32 opd, const u64 args[8]);
int np_is_initialized(void);
void sys_net_allow_peer(const uint8_t ip[4]);   /* sysNet.c: the network guard lets peers through */

#define ACTIVATE_TIMEOUT_MS 15000
#define ACTIVATE_RETRY_MS   1000
#define RTT_US              20000u      /* GetConnectionInfo: what we report */
#define BANDWIDTH_BPS       10000000u
#define NETINFO_REQ_MAX     8
#define PROBE_MS            500         /* until the server answers a probe */
#define REPROBE_MS          20000       /* then now and then: routers forget idle mappings */
#define PUNCH_MS            200
#define PUNCHES_FAST        10          /* then one a second */
#define DIRECT_WAIT_MS      3000        /* no answer to our punches by then: the relay */
#define GIVE_UP_MS          15000       /* no path at all by then: DEAD */
#define QUIET_MS            3000        /* no game datagram from a peer for this long: a line in the log */
#define QUIET_SAID          10          /* at most, for one connection */

static int s_initialized = 0;

typedef struct {
    int in_use;
    char self[17];             /* the context's own online id */
    u32 handler, handler_arg;  /* guest OPD and argument; 0 = none */
    u32 ext_handler, ext_arg;
    s32 bw_probe;
} SignalingCtx;

typedef struct {
    int in_use;
    u32 ctx;                   /* 1-based */
    char peer[17];
    u8 npid[SCE_NP_SIGNALING_NPID_SIZE];
    int status;
    int we_active, peer_active;
    int known;                 /* the peer's address came from the server */
    int confirmed;             /* the server has our activation (PEER, found): the peer was told */
    u8 ip[4];
    u16 port;
    int established_sent, mutual_sent;
    uint64_t due;              /* when ESTABLISHED (and MUTUAL) may go out */
    uint64_t deadline, retry_at;
    /* the path to the peer's P2P socket */
    int direct;                /* a punch of ours was answered */
    int relay;                 /* our datagrams to it go through the server */
    int punches;
    uint64_t next_punch, path_since;
    int heard;                 /* a punch or an answer with the peer's name came from ip:port */
    u8 title_ip[4];            /* where the title has it (0 port: not given yet) */
    u16 title_port;
    /* the title's datagrams, for the log */
    unsigned sent, got;
    uint64_t opened_at, last_got;
    int quiet;                 /* said that nothing comes */
    unsigned quiet_n;
    u8 prev_ip[4];             /* where it was before a MOVED, for datagrams already on their way */
    u16 prev_port;
} SignalingConn;

typedef struct {
    int in_use;
    u32 ctx;
    char peer[17];
    int done, found;
    u8 ip[4];
    u16 port;
} NetInfoReq;

static SignalingCtx  s_ctx[SCE_NP_SIGNALING_CTX_MAX];      /* ctx id = index + 1 */
static SignalingConn s_conn[SCE_NP_SIGNALING_CONN_MAX];    /* conn id = index + 1 */
static NetInfoReq    s_req[NETINFO_REQ_MAX];               /* req id = index + 1 */
static npsig_client* s_server;
static npsig_welcome s_welcome;
static u8  s_mapped_ip[4] = {127, 0, 0, 1};   /* our P2P socket as the server sees it */
static u16 s_mapped_port;
static int s_probed;
static uint64_t s_next_probe;
static int s_tick_added, s_hooks_added;

static int sig_ready(void) { return s_initialized || np_is_initialized(); }

static uint64_t now_ms(void)
{
#ifdef _WIN32
    return GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

static uint64_t delay_ms(void)
{
    const char* v = getenv("PS3_NP_SIGNALING_DELAY_MS");
    return v ? (uint64_t)strtoul(v, NULL, 10) : 500u;
}

static u32 ip_word(const u8 ip[4])
{
    return (u32)ip[0] << 24 | (u32)ip[1] << 16 | (u32)ip[2] << 8 | ip[3];
}

static SignalingCtx* get_ctx(u32 id)
{
    return (id >= 1 && id <= SCE_NP_SIGNALING_CTX_MAX && s_ctx[id - 1].in_use) ? &s_ctx[id - 1] : NULL;
}

static SignalingConn* get_conn(u32 ctx, u32 id)
{
    if (id < 1 || id > SCE_NP_SIGNALING_CONN_MAX) return NULL;
    SignalingConn* c = &s_conn[id - 1];
    return (c->in_use && c->ctx == ctx) ? c : NULL;
}

static u32 conn_id(const SignalingConn* c) { return (u32)(c - s_conn) + 1; }

static void read_online_id(u32 npid_ea, char out[17])
{
    memset(out, 0, 17);
    for (int i = 0; i < 16; i++) out[i] = (char)vm_read8(npid_ea + (u32)i);
}

static SignalingConn* find_conn(u32 ctx, const char* peer)
{
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++)
        if (s_conn[i].in_use && s_conn[i].ctx == ctx && strncmp(s_conn[i].peer, peer, 16) == 0) return &s_conn[i];
    return NULL;
}

static SignalingConn* new_conn(u32 ctx, const char* peer)
{
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++)
        if (!s_conn[i].in_use) {
            memset(&s_conn[i], 0, sizeof(s_conn[i]));
            s_conn[i].in_use = 1;
            s_conn[i].ctx = ctx;
            strncpy(s_conn[i].peer, peer, 16);
            memcpy(s_conn[i].npid, s_conn[i].peer, strlen(s_conn[i].peer));   /* an SceNpId of just the online id */
            return &s_conn[i];
        }
    return NULL;
}

/* How the title's datagrams went, once per connection that had any or was open. */
static void say_traffic(const SignalingConn* c, const char* when)
{
    if (!c->opened_at) return;
    const uint64_t now = now_ms();
    char last[48] = "none came";
    if (c->got) snprintf(last, sizeof(last), "the last %.1f s ago", (double)(now - c->last_got) / 1000.0);
    printf("[sceNpSignaling] \"%s\" %s after %.1f s: %u game datagrams sent, %u received (%s), %s\n", c->peer, when,
           (double)(now - c->opened_at) / 1000.0, c->sent, c->got, last,
           c->direct ? "direct" : c->relay ? "through the relay" : "no path");
}

static void free_conn(SignalingConn* c)
{
    say_traffic(c, "closed");
    memset(c, 0, sizeof(*c));
}

static int force_relay(void)
{
    const char* v = getenv("PS3_NP_SIGNALING_RELAY");
    return v && *v && *v != '0';
}

static int relay_available(void)
{
    return s_server && s_welcome.udp_port && (s_welcome.flags & NPSIG_WELCOME_RELAY) && s_probed;
}

/* The peer's P2P socket is (now) at c->ip:c->port: find the path to it. */
static void start_path(SignalingConn* c)
{
    uint64_t now = now_ms();
    c->direct = 0;
    c->relay = 0;
    c->punches = 0;
    c->next_punch = now;
    c->path_since = now;
    sys_net_allow_peer(c->ip);
}

static SignalingConn* conn_by_peer(const char* peer)
{
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++)
        if (s_conn[i].in_use && strncmp(s_conn[i].peer, peer, 16) == 0) return &s_conn[i];
    return NULL;
}

static int same(const uint8_t a[4], uint16_t ap, const uint8_t b[4], uint16_t bp)
{
    return ap == bp && memcmp(a, b, 4) == 0;
}

static int no_ip(const uint8_t ip[4]) { return !ip[0] && !ip[1] && !ip[2] && !ip[3]; }

/* The connection a datagram from ip:port is of: a peer that said its name from there first (another may only be said
 * to be there), then one said to be there, then one that was. */
static SignalingConn* conn_from(const uint8_t ip[4], uint16_t port)
{
    SignalingConn *said = NULL, *was = NULL;
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++) {
        SignalingConn* c = &s_conn[i];
        if (!c->in_use || !c->known) continue;
        if (same(c->ip, c->port, ip, port)) {
            if (c->heard) return c;
            if (!said) said = c;
        } else if (!was && c->prev_port && same(c->prev_ip, c->prev_port, ip, port)) {
            was = c;
        }
    }
    return said ? said : was;
}

/* The connection the title means by ip:port. */
static SignalingConn* conn_of_title(const uint8_t ip[4], uint16_t port)
{
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++)
        if (s_conn[i].in_use && s_conn[i].title_port && same(s_conn[i].title_ip, s_conn[i].title_port, ip, port))
            return &s_conn[i];
    return NULL;
}

/* The address the title is to know the peer by, once ip:port is known: see the top. */
static void give_title_address(SignalingConn* c)
{
    if (c->title_port) return;
    const char* always = getenv("PS3_NP_SIGNALING_OWN_ADDRESS");   /* tests: a made-up one for every peer */
    const int own = always && *always && *always != '0';
    if (!own && !no_ip(c->ip) && c->port && !conn_of_title(c->ip, c->port)) {
        memcpy(c->title_ip, c->ip, 4);
        c->title_port = c->port;
        return;
    }
    const u8 made_up[4] = {198, 18, 0, (u8)conn_id(c)};     /* RFC 2544's network: nobody is there */
    memcpy(c->title_ip, made_up, 4);
    c->title_port = np_psnr_p2p_port();
    sys_net_allow_peer(c->title_ip);
    printf("[sceNpSignaling] \"%s\": %s, the game gets one of its own\n", c->peer,
           own ? "PS3_NP_SIGNALING_OWN_ADDRESS" : no_ip(c->ip) ? "address not known" : "another player's address too");
}

/* The peer said its name from ip:port. */
static void heard_at(SignalingConn* c, const uint8_t ip[4], uint16_t port)
{
    if (!same(c->ip, c->port, ip, port)) {
        memcpy(c->prev_ip, c->ip, 4);
        c->prev_port = c->port;
        memcpy(c->ip, ip, 4);
        c->port = port;
        sys_net_allow_peer(c->ip);
    }
    c->heard = 1;
}

/* A datagram of the peer's goes to the title: from the address it knows. */
static void to_title(SignalingConn* c, uint8_t from_ip[4], uint16_t* from_port)
{
    const uint64_t now = now_ms();
    if (!c->got && c->opened_at)
        printf("[sceNpSignaling] \"%s\": the first game datagram %.1f s after the connection\n", c->peer,
               (double)(now - c->opened_at) / 1000.0);
    c->got++;
    c->last_got = now;
    memcpy(from_ip, c->title_ip, 4);
    *from_port = c->title_port;
}

/* Queue the handlers' call: the main handler takes DEAD, ESTABLISHED and
 * the net-info events; the extended handler takes every event. */
static void emit(u32 ctx, u32 subject, s32 event, s32 error)
{
    SignalingCtx* c = get_ctx(ctx);
    if (!c) return;
    printf("[sceNpSignaling] -> ctx %u conn %u event %d error 0x%08X\n", ctx, subject, event, (u32)error);
    if (c->handler && event < SCE_NP_SIGNALING_EVENT_EXT_PEER_ACTIVATED) {
        const u64 args[8] = {ctx, subject, (u64)(u32)event, (u64)(u32)error, c->handler_arg, 0, 0, 0};
        cellSysutilQueueGuestCallbackArgs(c->handler, args);
    }
    if (c->ext_handler) {
        const u64 args[8] = {ctx, subject, (u64)(u32)event, (u64)(u32)error, c->ext_arg, 0, 0, 0};
        cellSysutilQueueGuestCallbackArgs(c->ext_handler, args);
    }
}

static void server_lost(void)
{
    printf("[sceNpSignaling] signaling server connection lost\n");
    npsig_close(s_server);
    s_server = NULL;
}

static void server_send(uint8_t type, const char* peer)
{
    if (s_server && npsig_send_peer(s_server, type, peer) < 0) server_lost();
}

/* At a context's start, while not connected. */
static void server_connect(void)
{
    const char* srv = getenv("PS3_NP_SIGNALING_SERVER");
    if (s_server || !srv || !*srv) return;
    char host[256];
    uint16_t port = NPSIG_DEFAULT_PORT;
    snprintf(host, sizeof(host), "%s", srv);
    char* colon = strrchr(host, ':');
    if (colon) { *colon = 0; port = (uint16_t)atoi(colon + 1); }
    int refused = 0;
    s_server = npsig_connect(host, port, np_psnr_online_id(), np_psnr_p2p_port(), 3000, &s_welcome, &refused);
    if (s_server) {
        memcpy(s_mapped_ip, s_welcome.ip, 4);
        s_probed = 0;
        s_next_probe = 0;
        printf("[sceNpSignaling] signaling server %s:%u: \"%s\", P2P port %u, seen from %u.%u.%u.%u%s%s\n", host,
               port, np_psnr_online_id(), np_psnr_p2p_port(), s_mapped_ip[0], s_mapped_ip[1], s_mapped_ip[2],
               s_mapped_ip[3], s_welcome.udp_port ? "" : " (no UDP: no probes, no relay)",
               (s_welcome.flags & NPSIG_WELCOME_RELAY) ? ", relays" : "");
    }
    else if (refused == NPSIG_REFUSED_NAME_TAKEN)
        printf("[sceNpSignaling] signaling server %s:%u: another player is \"%s\"\n", host, port,
               np_psnr_online_id());
    else
        printf("[sceNpSignaling] signaling server %s:%u not reached\n", host, port);
}

/* We activated and the server knows where the peer is: ACTIVE now, its
 * events when due. */
static void make_active(SignalingConn* c, const u8 ip[4], u16 port)
{
    memcpy(c->ip, ip, 4);
    c->port = port;
    c->known = 1;
    c->status = SCE_NP_SIGNALING_CONN_STATUS_ACTIVE;
    if (!c->due) c->due = now_ms() + delay_ms();
    give_title_address(c);
    start_path(c);
}

/* The peer activated first: its address is known, the connection ACTIVE. */
static void peer_opened(SignalingConn* c, const npsig_msg* m)
{
    c->peer_active = 1;
    memcpy(c->ip, m->ip, 4);
    c->port = m->port;
    c->known = 1;
    c->status = SCE_NP_SIGNALING_CONN_STATUS_ACTIVE;
    give_title_address(c);
    start_path(c);
    emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_EXT_PEER_ACTIVATED, 0);
}

static void on_message(const npsig_msg* m)
{
    int seen = 0;
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++) {
        SignalingConn* c = &s_conn[i];
        if (!c->in_use || strncmp(c->peer, m->peer, 16) != 0) continue;
        seen = 1;
        switch (m->type) {
        case NPSIG_PEER:
            if (!m->found || !c->we_active) break;
            c->confirmed = 1;
            if (!c->known) make_active(c, m->ip, m->port);
            break;
        case NPSIG_ACTIVATED:
            if (c->peer_active) break;
            if (c->we_active) {
                c->peer_active = 1;                       /* MUTUAL goes out with ESTABLISHED */
                if (!c->known) make_active(c, m->ip, m->port);
            } else {
                peer_opened(c, m);
            }
            break;
        case NPSIG_DEACTIVATED:
            if (!c->peer_active) break;
            c->peer_active = 0;
            c->mutual_sent = 0;
            say_traffic(c, "deactivated by the peer");
            emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_EXT_PEER_DEACTIVATED, 0);
            if (!c->we_active) free_conn(c);
            break;
        case NPSIG_MOVED:
            if (!c->known || (memcmp(c->ip, m->ip, 4) == 0 && c->port == m->port)) break;
            printf("[sceNpSignaling] \"%s\" is at %u.%u.%u.%u:%u from here\n", c->peer, m->ip[0], m->ip[1], m->ip[2],
                   m->ip[3], m->port);
            memcpy(c->prev_ip, c->ip, 4);
            c->prev_port = c->port;
            memcpy(c->ip, m->ip, 4);
            c->port = m->port;
            c->heard = 0;
            if (!c->direct) start_path(c);
            else sys_net_allow_peer(c->ip);
            break;
        case NPSIG_GONE:
            if (c->status != SCE_NP_SIGNALING_CONN_STATUS_INACTIVE)
                emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_DEAD, (s32)SCE_NP_SIGNALING_ERROR_TERMINATED_BY_PEER);
            free_conn(c);
            break;
        }
    }
    /* A peer we had no connection with activated one to us: it opens on the
     * first context. */
    if (m->type == NPSIG_ACTIVATED && !seen)
        for (u32 x = 1; x <= SCE_NP_SIGNALING_CTX_MAX; x++)
            if (get_ctx(x)) {
                SignalingConn* c = new_conn(x, m->peer);
                if (c) peer_opened(c, m);
                break;
            }
    if (m->type == NPSIG_PEER)
        for (int i = 0; i < NETINFO_REQ_MAX; i++) {
            NetInfoReq* r = &s_req[i];
            if (!r->in_use || r->done || strncmp(r->peer, m->peer, 16) != 0) continue;
            r->done = 1;
            r->found = m->found;
            memcpy(r->ip, m->ip, 4);
            r->port = m->port;
            emit(r->ctx, (u32)i + 1,
                 m->found ? SCE_NP_SIGNALING_EVENT_NETINFO_RESULT : SCE_NP_SIGNALING_EVENT_NETINFO_ERROR,
                 m->found ? 0 : (s32)SCE_NP_SIGNALING_ERROR_PEER_UNREACHABLE);
        }
}

/* Every datagram on the title's P2P socket, first (np_psnr's hook): ours
 * are kept from the title, a relayed one becomes the peer's own. */
static int signal_filter(void* buf, uint32_t* len, uint8_t from_ip[4], uint16_t* from_port)
{
    npsig_udp u;
    uint8_t ack[NPSIG_UDP_HEAD];
    if (!npsig_udp_parse(buf, *len, &u)) {
        LOCK();
        SignalingConn* from = conn_from(from_ip, *from_port);
        if (from) to_title(from, from_ip, from_port);
        UNLOCK();
        return 0;
    }
    LOCK();
    SignalingConn* c = u.peer[0] ? conn_by_peer(u.peer) : NULL;
    switch (u.type) {
    case NPSIG_U_PROBE_REPLY:
        if (memcmp(from_ip, s_welcome.server_ip, 4) == 0 && *from_port == s_welcome.udp_port) {
            if (!s_probed || memcmp(s_mapped_ip, u.ip, 4) != 0 || s_mapped_port != u.port)
                printf("[sceNpSignaling] our P2P socket is %u.%u.%u.%u:%u from the server\n", u.ip[0], u.ip[1],
                       u.ip[2], u.ip[3], u.port);
            s_probed = 1;
            memcpy(s_mapped_ip, u.ip, 4);
            s_mapped_port = u.port;
            s_next_probe = now_ms() + REPROBE_MS;
        }
        break;
    case NPSIG_U_PUNCH:
        /* Answer, whoever it is: the peer learns its datagrams reach us and
         * ours reach it. A peer seen at another port than we were told
         * (its router's doing) is answered, and reached, there. */
        if (c && c->known) heard_at(c, from_ip, *from_port);
        np_psnr_p2p_send(ack, (uint32_t)npsig_udp_punch(ack, sizeof(ack), NPSIG_U_PUNCH_ACK, np_psnr_online_id()),
                         from_ip, *from_port);
        break;
    case NPSIG_U_PUNCH_ACK:
        if (c && c->known && !c->direct) {
            heard_at(c, from_ip, *from_port);
            c->direct = 1;
            if (c->relay && !force_relay()) c->relay = 0;
            printf("[sceNpSignaling] \"%s\" at %u.%u.%u.%u:%u: direct\n", c->peer, from_ip[0], from_ip[1],
                   from_ip[2], from_ip[3], *from_port);
        }
        break;
    case NPSIG_U_RELAYED:
        if (c && c->known && memcmp(from_ip, s_welcome.server_ip, 4) == 0) {
            memmove(buf, u.payload, u.len);
            *len = (uint32_t)u.len;
            to_title(c, from_ip, from_port);
            UNLOCK();
            return 0;
        }
        break;
    }
    UNLOCK();
    return 1;
}

/* Every datagram the title sends from its P2P socket (np_psnr's hook): to a
 * peer on the relay, it goes to the server wrapped; else to where the peer
 * is, when the title knows it by another address. */
static int signal_route(const void* buf, uint32_t len, const uint8_t ip[4], uint16_t port)
{
    char peer[17];
    uint8_t now_ip[4];
    uint16_t now_port = 0;
    peer[0] = 0;
    LOCK();
    SignalingConn* c = conn_of_title(ip, port);
    if (c) {
        c->sent++;
        if (c->relay) memcpy(peer, c->peer, 17);
        else if (!same(c->ip, c->port, ip, port)) {
            memcpy(now_ip, c->ip, 4);
            now_port = c->port;
        }
    }
    uint8_t sip[4];
    memcpy(sip, s_welcome.server_ip, 4);
    uint16_t sport = s_welcome.udp_port;
    UNLOCK();
    if (now_port) {
        np_psnr_p2p_send(buf, len, now_ip, now_port);
        return 1;
    }
    if (!peer[0]) return 0;
    uint8_t stack[1600], *pkt = stack;
    size_t cap = NPSIG_UDP_HEAD + (size_t)len;
    if (cap > sizeof(stack) && !(pkt = (uint8_t*)malloc(cap))) return 0;
    size_t n = npsig_udp_relay(pkt, cap, peer, buf, len);
    np_psnr_p2p_send(pkt, (uint32_t)n, sip, sport);
    if (pkt != stack) free(pkt);
    return 1;
}

void np_signaling_pump(void)
{
    npsig_msg m;
    LOCK();
    while (s_server) {
        int r = npsig_poll(s_server, &m);
        if (r == 0) break;
        if (r < 0) { server_lost(); break; }
        on_message(&m);
    }
    uint64_t now = now_ms();
    uint8_t pkt[NPSIG_UDP_HEAD + 8];
    /* Probe the server from the P2P socket (once the title has bound it). */
    if (s_server && s_welcome.udp_port && now >= s_next_probe) {
        size_t n = npsig_udp_probe(pkt, sizeof(pkt), np_psnr_online_id(), s_welcome.token);
        if (np_psnr_p2p_send(pkt, (uint32_t)n, s_welcome.server_ip, s_welcome.udp_port) >= 0)
            s_next_probe = now + (s_probed ? REPROBE_MS : PROBE_MS);
    }
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++) {
        SignalingConn* c = &s_conn[i];
        if (!c->in_use) continue;
        if (c->opened_at) {
            /* The game gives a player up after 10 s without its data: the log says when none comes. */
            const uint64_t since = c->got ? c->last_got : c->opened_at;
            if (!c->quiet && now >= since + QUIET_MS) {
                c->quiet = 1;
                if (c->quiet_n++ < QUIET_SAID)
                    printf("[sceNpSignaling] \"%s\": no game datagram for %.1f s (%u sent, %u received, %s)\n", c->peer,
                           (double)(now - since) / 1000.0, c->sent, c->got,
                           c->direct ? "direct" : c->relay ? "through the relay" : "no path");
            } else if (c->quiet && now < since + QUIET_MS) {
                c->quiet = 0;
            }
        }
        if (c->known && !c->direct) {
            /* Punch toward the peer until one is answered (the relay too: a
             * direct path found later takes over). */
            if (now >= c->next_punch && !force_relay() && !no_ip(c->ip)) {
                size_t n = npsig_udp_punch(pkt, sizeof(pkt), NPSIG_U_PUNCH, np_psnr_online_id());
                if (np_psnr_p2p_send(pkt, (uint32_t)n, c->ip, c->port) >= 0) c->punches++;
                c->next_punch = now + (c->punches < PUNCHES_FAST ? PUNCH_MS : 1000);
            }
            if (!c->relay && (force_relay() || now - c->path_since >= DIRECT_WAIT_MS) && relay_available()) {
                c->relay = 1;
                printf("[sceNpSignaling] \"%s\" at %u.%u.%u.%u:%u: %s, through the relay\n", c->peer, c->ip[0],
                       c->ip[1], c->ip[2], c->ip[3], c->port, force_relay() ? "PS3_NP_SIGNALING_RELAY" : "no answer");
            }
            if (!c->relay && now - c->path_since >= GIVE_UP_MS) {
                printf("[sceNpSignaling] \"%s\" at %u.%u.%u.%u:%u never answered\n", c->peer, c->ip[0], c->ip[1],
                       c->ip[2], c->ip[3], c->port);
                emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_DEAD, (s32)SCE_NP_SIGNALING_ERROR_PEER_UNREACHABLE);
                free_conn(c);
                continue;
            }
        }
        if (c->we_active && !c->known && (!s_server || now >= c->deadline)) {
            emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_DEAD,
                 (s32)(s_server ? SCE_NP_SIGNALING_ERROR_TIMEOUT : SCE_NP_SIGNALING_ERROR_PEER_UNREACHABLE));
            free_conn(c);
            continue;
        }
        /* Until the server has our activation: the peer may sign in later, or
         * have activated first (then its address is known, but it has not
         * heard of ours yet). */
        if (c->we_active && !c->confirmed && now >= c->retry_at && now < c->deadline) {
            server_send(NPSIG_ACTIVATE, c->peer);
            c->retry_at = now + ACTIVATE_RETRY_MS;
        }
        if (c->we_active && !c->known) continue;
        if (c->we_active && c->due && now >= c->due && (c->direct || c->relay)) {
            if (!c->established_sent) {
                c->established_sent = 1;
                c->opened_at = now;
                emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_ESTABLISHED, 0);
            }
            if (c->peer_active && !c->mutual_sent) {
                c->mutual_sent = 1;
                emit(c->ctx, conn_id(c), SCE_NP_SIGNALING_EVENT_EXT_MUTUAL_ACTIVATED, 0);
            }
        }
    }
    UNLOCK();
}

/* ---------------------------------------------------------------------------
 * Lifecycle and contexts
 * -----------------------------------------------------------------------*/

s32 sceNpSignalingInit(void)
{
    printf("[sceNpSignaling] Init()\n");
    if (s_initialized)
        return (s32)SCE_NP_SIGNALING_ERROR_ALREADY_INITIALIZED;
    s_initialized = 1;
    return CELL_OK;
}

s32 sceNpSignalingTerm(void)
{
    printf("[sceNpSignaling] Term()\n");
    s_initialized = 0;
    return CELL_OK;
}

/* There is no sceNpSignalingInit in the firmware's export list; titles create
 * contexts right after sceNpInit (God of War: Ascension's SAM transport does),
 * so a context is allowed once either has run. */
s32 sceNpSignalingCreateCtx(u32 npId, u32 handler, u32 arg, u32 ctxId)
{
    printf("[sceNpSignaling] CreateCtx(handler 0x%08X)\n", handler);
    if (!sig_ready()) return (s32)SCE_NP_SIGNALING_ERROR_NOT_INITIALIZED;
    if (!ctxId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    LOCK();
    for (int i = 0; i < SCE_NP_SIGNALING_CTX_MAX; i++) {
        if (s_ctx[i].in_use) continue;
        memset(&s_ctx[i], 0, sizeof(s_ctx[i]));
        s_ctx[i].in_use = 1;
        s_ctx[i].handler = handler;
        s_ctx[i].handler_arg = arg;
        if (npId) read_online_id(npId, s_ctx[i].self);
        else strncpy(s_ctx[i].self, np_psnr_online_id(), 16);
        server_connect();
        if (!s_tick_added) {
            s_tick_added = 1;
            np_psnr_add_tick(np_signaling_pump);
        }
        if (s_server && !s_hooks_added) {
            s_hooks_added = 1;
            np_psnr_set_p2p_hooks(signal_filter, signal_route);
        }
        UNLOCK();
        vm_write32(ctxId, (u32)i + 1);
        return CELL_OK;
    }
    UNLOCK();
    return (s32)SCE_NP_SIGNALING_ERROR_CTX_MAX;
}

s32 sceNpSignalingDestroyCtx(u32 ctxId)
{
    printf("[sceNpSignaling] DestroyCtx(%u)\n", ctxId);
    LOCK();
    SignalingCtx* c = get_ctx(ctxId);
    if (!c) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND; }
    for (int i = 0; i < SCE_NP_SIGNALING_CONN_MAX; i++)
        if (s_conn[i].in_use && s_conn[i].ctx == ctxId) {
            if (s_conn[i].we_active) server_send(NPSIG_DEACTIVATE, s_conn[i].peer);
            free_conn(&s_conn[i]);
        }
    for (int i = 0; i < NETINFO_REQ_MAX; i++)
        if (s_req[i].in_use && s_req[i].ctx == ctxId) memset(&s_req[i], 0, sizeof(s_req[i]));
    memset(c, 0, sizeof(*c));
    UNLOCK();
    return CELL_OK;
}

s32 sceNpSignalingAddExtendedHandler(u32 ctxId, u32 handler, u32 arg)
{
    printf("[sceNpSignaling] AddExtendedHandler(ctx %u, handler 0x%08X)\n", ctxId, handler);
    LOCK();
    SignalingCtx* c = get_ctx(ctxId);
    if (c) { c->ext_handler = handler; c->ext_arg = arg; }
    UNLOCK();
    return c ? CELL_OK : (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
}

s32 sceNpSignalingSetCtxOpt(u32 ctxId, s32 optname, s32 optval)
{
    LOCK();
    SignalingCtx* c = get_ctx(ctxId);
    s32 r = CELL_OK;
    if (!c) r = (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    else if (optname != SCE_NP_SIGNALING_CTX_OPT_BANDWIDTH_PROBE ||
             (optval != SCE_NP_SIGNALING_CTX_OPT_BANDWIDTH_PROBE_DISABLE &&
              optval != SCE_NP_SIGNALING_CTX_OPT_BANDWIDTH_PROBE_ENABLE))
        r = (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    else c->bw_probe = optval;
    UNLOCK();
    return r;
}

s32 sceNpSignalingGetCtxOpt(u32 ctxId, s32 optname, u32 optval)
{
    LOCK();
    SignalingCtx* c = get_ctx(ctxId);
    s32 v = c ? c->bw_probe : 0;
    UNLOCK();
    if (!c) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (optname != SCE_NP_SIGNALING_CTX_OPT_BANDWIDTH_PROBE || !optval)
        return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    vm_write32(optval, (u32)v);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Connections
 * -----------------------------------------------------------------------*/

s32 sceNpSignalingActivateConnection(u32 ctxId, u32 npId, u32 connId)
{
    char peer[17];
    if (!npId || !connId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    read_online_id(npId, peer);
    LOCK();
    SignalingCtx* x = get_ctx(ctxId);
    if (!x) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND; }
    if (!peer[0]) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT; }
    if (strncmp(peer, x->self, 16) == 0) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_OWN_NP_ID; }
    SignalingConn* c = find_conn(ctxId, peer);
    if (!c && !(c = new_conn(ctxId, peer))) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_TOO_MANY_CONN; }
    for (int i = 0; i < SCE_NP_SIGNALING_NPID_SIZE; i++) c->npid[i] = vm_read8(npId + (u32)i);
    if (!c->we_active) {
        uint64_t now = now_ms();
        c->we_active = 1;
        c->deadline = now + ACTIVATE_TIMEOUT_MS;
        c->retry_at = now + ACTIVATE_RETRY_MS;
        if (c->known) {
            c->due = now + delay_ms();   /* the peer activated first: ESTABLISHED and MUTUAL when due */
        } else {
            c->status = SCE_NP_SIGNALING_CONN_STATUS_PENDING;
        }
        server_send(NPSIG_ACTIVATE, peer);
    }
    u32 id = conn_id(c);
    int online = s_server != NULL;
    UNLOCK();
    printf("[sceNpSignaling] ActivateConnection(ctx %u, \"%s\") -> conn %u%s\n", ctxId, peer, id,
           online ? "" : " (no signaling server: it will be DEAD)");
    vm_write32(connId, id);
    return CELL_OK;
}

static s32 close_conn(u32 ctxId, u32 connId, const char* what)
{
    LOCK();
    if (!get_ctx(ctxId)) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND; }
    SignalingConn* c = get_conn(ctxId, connId);
    if (!c) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND; }
    printf("[sceNpSignaling] %s(ctx %u, conn %u \"%s\")\n", what, ctxId, connId, c->peer);
    if (c->we_active) server_send(NPSIG_DEACTIVATE, c->peer);
    free_conn(c);
    UNLOCK();
    return CELL_OK;
}

s32 sceNpSignalingDeactivateConnection(u32 ctxId, u32 connId)
{
    return close_conn(ctxId, connId, "DeactivateConnection");
}

s32 sceNpSignalingTerminateConnection(u32 ctxId, u32 connId)
{
    return close_conn(ctxId, connId, "TerminateConnection");
}

s32 sceNpSignalingGetConnectionStatus(u32 ctxId, u32 connId, u32 connStatus, u32 peerAddr, u32 peerPort)
{
    LOCK();
    int ok_ctx = get_ctx(ctxId) != NULL;
    SignalingConn* c = get_conn(ctxId, connId);
    int status = c ? c->status : SCE_NP_SIGNALING_CONN_STATUS_INACTIVE;
    u32 addr = (c && c->known) ? ip_word(c->title_ip) : 0;
    u16 port = (c && c->known) ? c->title_port : 0;
    UNLOCK();
    if (!ok_ctx) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (connStatus) vm_write32(connStatus, (u32)status);
    if (peerAddr) vm_write32(peerAddr, addr);     /* in_addr, network order */
    if (peerPort) vm_write16(peerPort, port);     /* network order */
    return c ? CELL_OK : (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
}

s32 sceNpSignalingGetConnectionInfo(u32 ctxId, u32 connId, s32 code, u32 info)
{
    if (!info) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    SignalingConn copy;
    LOCK();
    int ok_ctx = get_ctx(ctxId) != NULL;
    SignalingConn* c = get_conn(ctxId, connId);
    if (c) copy = *c;
    UNLOCK();
    if (!ok_ctx) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (!c) return (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    switch (code) {
    case SCE_NP_SIGNALING_CONN_INFO_RTT:         vm_write32(info, RTT_US); break;
    case SCE_NP_SIGNALING_CONN_INFO_BANDWIDTH:   vm_write32(info, BANDWIDTH_BPS); break;
    case SCE_NP_SIGNALING_CONN_INFO_PACKET_LOSS: vm_write32(info, 0); break;
    case SCE_NP_SIGNALING_CONN_INFO_PEER_NPID:
        for (int i = 0; i < SCE_NP_SIGNALING_NPID_SIZE; i++) vm_write8(info + (u32)i, copy.npid[i]);
        break;
    case SCE_NP_SIGNALING_CONN_INFO_PEER_ADDRESS:
        vm_write32(info, copy.known ? ip_word(copy.title_ip) : 0);
        vm_write16(info + 4, copy.known ? copy.title_port : 0);
        break;
    case SCE_NP_SIGNALING_CONN_INFO_MAPPED_ADDRESS:
        vm_write32(info, ip_word(s_mapped_ip));
        vm_write16(info + 4, s_probed ? s_mapped_port : np_psnr_p2p_port());
        break;
    default:
        return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    }
    return CELL_OK;
}

s32 sceNpSignalingGetConnectionFromNpId(u32 ctxId, u32 npId, u32 connId)
{
    char peer[17];
    if (!npId || !connId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    read_online_id(npId, peer);
    LOCK();
    int ok_ctx = get_ctx(ctxId) != NULL;
    SignalingConn* c = ok_ctx ? find_conn(ctxId, peer) : NULL;
    u32 id = c ? conn_id(c) : 0;
    UNLOCK();
    if (!ok_ctx) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (!id) return (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    vm_write32(connId, id);
    return CELL_OK;
}

s32 sceNpSignalingGetConnectionFromPeerAddress(u32 ctxId, u32 peerAddr, u32 peerPort, u32 connId)
{
    if (!connId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    LOCK();
    int ok_ctx = get_ctx(ctxId) != NULL;
    u32 id = 0;
    for (int i = 0; ok_ctx && i < SCE_NP_SIGNALING_CONN_MAX && !id; i++) {
        SignalingConn* c = &s_conn[i];
        if (c->in_use && c->ctx == ctxId && c->known && ip_word(c->title_ip) == peerAddr &&
            c->title_port == (u16)peerPort)
            id = conn_id(c);
    }
    UNLOCK();
    if (!ok_ctx) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    if (!id) return (s32)SCE_NP_SIGNALING_ERROR_CONN_NOT_FOUND;
    vm_write32(connId, id);
    return CELL_OK;
}

/* ---------------------------------------------------------------------------
 * Net info
 * -----------------------------------------------------------------------*/

static void write_netinfo(u32 info, const u8 ip[4], u16 port)
{
    vm_write32(info + 4, ip_word(ip));                                  /* local_addr */
    vm_write32(info + 8, ip_word(ip));                                  /* mapped_addr */
    vm_write32(info + 12, SCE_NP_SIGNALING_NETINFO_NAT_STATUS_TYPE2);
    vm_write32(info + 16, SCE_NP_SIGNALING_NETINFO_UPNP_STATUS_VALID);
    vm_write32(info + 20, SCE_NP_SIGNALING_NETINFO_NPPORT_STATUS_OPEN);
    vm_write16(info + 24, port);
}

s32 sceNpSignalingGetLocalNetInfo(u32 ctxId, u32 info)
{
    if (!info) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    u8 ip[4];
    LOCK();
    int ok_ctx = get_ctx(ctxId) != NULL;
    memcpy(ip, s_mapped_ip, 4);
    UNLOCK();
    if (!ok_ctx) return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND;
    write_netinfo(info, ip, s_probed ? s_mapped_port : np_psnr_p2p_port());
    return CELL_OK;
}

s32 sceNpSignalingGetPeerNetInfo(u32 ctxId, u32 npId, u32 reqId)
{
    char peer[17];
    if (!npId || !reqId) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    read_online_id(npId, peer);
    LOCK();
    if (!get_ctx(ctxId)) { UNLOCK(); return (s32)SCE_NP_SIGNALING_ERROR_CTX_NOT_FOUND; }
    for (int i = 0; i < NETINFO_REQ_MAX; i++) {
        if (s_req[i].in_use) continue;
        memset(&s_req[i], 0, sizeof(s_req[i]));
        s_req[i].in_use = 1;
        s_req[i].ctx = ctxId;
        memcpy(s_req[i].peer, peer, sizeof(peer));
        if (s_server) {
            server_send(NPSIG_LOOKUP, peer);
        } else {
            s_req[i].done = 1;
            emit(ctxId, (u32)i + 1, SCE_NP_SIGNALING_EVENT_NETINFO_ERROR,
                 (s32)SCE_NP_SIGNALING_ERROR_PEER_UNREACHABLE);
        }
        UNLOCK();
        vm_write32(reqId, (u32)i + 1);
        return CELL_OK;
    }
    UNLOCK();
    return (s32)SCE_NP_SIGNALING_ERROR_REQID_NOT_AVAILABLE;
}

s32 sceNpSignalingCancelPeerNetInfo(u32 ctxId, u32 reqId)
{
    LOCK();
    int ok = get_ctx(ctxId) && reqId >= 1 && reqId <= NETINFO_REQ_MAX && s_req[reqId - 1].in_use &&
             s_req[reqId - 1].ctx == ctxId;
    if (ok) memset(&s_req[reqId - 1], 0, sizeof(s_req[0]));
    UNLOCK();
    return ok ? CELL_OK : (s32)SCE_NP_SIGNALING_ERROR_REQ_NOT_FOUND;
}

s32 sceNpSignalingGetPeerNetInfoResult(u32 ctxId, u32 reqId, u32 info)
{
    if (!info) return (s32)SCE_NP_SIGNALING_ERROR_INVALID_ARGUMENT;
    NetInfoReq r;
    LOCK();
    int ok = get_ctx(ctxId) && reqId >= 1 && reqId <= NETINFO_REQ_MAX && s_req[reqId - 1].in_use &&
             s_req[reqId - 1].ctx == ctxId;
    if (ok) r = s_req[reqId - 1];
    UNLOCK();
    if (!ok) return (s32)SCE_NP_SIGNALING_ERROR_REQ_NOT_FOUND;
    if (!r.done) return (s32)SCE_NP_SIGNALING_ERROR_RESULT_NOT_FOUND;
    if (!r.found) return (s32)SCE_NP_SIGNALING_ERROR_PEER_UNREACHABLE;
    write_netinfo(info, r.ip, r.port);
    return CELL_OK;
}
