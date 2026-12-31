/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* Local play's LAN host (src/core/nk_adhoc_lan_host.c, #4085) on 127.0.0.1 with system-picked
 * ports, never another address: the real relay client (nk_adhoc_relay_client.c) as two and four
 * players (meet, see each other, PDP and PTP both ways, leave), then raw sockets sending what a
 * hostile peer would (oversized, truncated, wrong-state, flood, slow, over the limits, from
 * outside the network, a stolen MAC), each checked by the host's own counters and the peer's
 * view. Addresses other than 127.0.0.1 appear only through the host's test hook, which relabels
 * a loopback connection's source; nothing connects anywhere but 127.0.0.1. */

#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

/* The hook is declared, and compiled into the host, only with this switch: lan-host-selftest
 * builds both with it (mk/native_ui_tests.mk), and a production build has neither. */
#ifndef NK_LAN_HOST_TEST_HOOKS
#  define NK_LAN_HOST_TEST_HOOKS 1
#endif

#include "nk_adhoc_lan_host.h"
#include "nk_adhoc_relay_client.h"
#include "nk_shared_helpers.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET TSock;
#  define T_INV INVALID_SOCKET
#  define TSND 0
static void test_sleep_ms(unsigned ms) { Sleep((DWORD)ms); }
static uint64_t test_now_ms(void) { return (uint64_t)GetTickCount64(); }
static void t_close(TSock s) {
    if (s != T_INV) closesocket(s);
}
static bool t_would_block(void) {
    const int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
}
static void t_nonblock(TSock s) {
    u_long on = 1u;
    ioctlsocket(s, FIONBIO, &on);
}
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <pthread.h>
#  include <sys/ioctl.h>
#  include <sys/socket.h>
#  include <time.h>
#  include <unistd.h>
typedef int TSock;
#  define T_INV (-1)
#  ifdef MSG_NOSIGNAL
#    define TSND MSG_NOSIGNAL
#  else
#    define TSND 0
#  endif
static void test_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)((ms % 1000u) * 1000000u);
    (void)nanosleep(&ts, NULL);
}
static uint64_t test_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L);
}
static void t_close(TSock s) {
    if (s != T_INV) close(s);
}
static bool t_would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
static void t_nonblock(TSock s) {
    const int f = fcntl(s, F_GETFL, 0);
    if (f >= 0) fcntl(s, F_SETFL, f | O_NONBLOCK);
}
#endif

static int g_failures;
static int g_checks;

static void check_fn(int cond, const char *fmt, ...) {
    g_checks++;
    if (cond) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "FAIL: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    g_failures++;
}
#define CHECK(cond, ...) check_fn((cond) != 0, __VA_ARGS__)

#define PRODUCT "ULUS10000"
#define OTHER_PRODUCT "ULES10000"
#define LOOPBACK_IP 0x7f000001u

/* ---- the host's log and the address hook --------------------------------------------------- */

static char g_log[64][256];
static unsigned g_log_n;

static void capture_log(void *ctx, const char *line) {
    (void)ctx;
    if (g_log_n < 64u) snprintf(g_log[g_log_n++], sizeof g_log[0], "%s", line);
}

static bool log_has(const char *needle) {
    for (unsigned i = 0u; i < g_log_n; i++)
        if (strstr(g_log[i], needle)) return true;
    return false;
}

typedef struct AddrMap {
    uint16_t port;
    uint32_t addr;
} AddrMap;
static AddrMap g_map[64];
static unsigned g_map_n;

/* The host sees connections from `port` come from `addr`, or from their real address when it is 0.
 * The system may give a closed connection's port to a later one, which must not inherit the closed
 * one's entry: the host would put it at another address than its player's and never bind it (#5420). */
static void map_port(uint16_t port, uint32_t addr) {
    unsigned i = 0u;
    while (i < g_map_n && g_map[i].port != port) i++;
    if (i < g_map_n) g_map[i] = g_map[--g_map_n];
    if (addr && g_map_n < 64u) {
        g_map[g_map_n].port = port;
        g_map[g_map_n].addr = addr;
        g_map_n++;
    }
}

static uint32_t map_hook(uint32_t real, uint16_t port, void *ctx) {
    (void)ctx;
    for (unsigned i = 0u; i < g_map_n; i++)
        if (g_map[i].port == port) return g_map[i].addr;
    return real;
}

/* ---- the rig: a host on 127.0.0.1 and the clients pumped with it ---------------------------- */

typedef struct Rig {
    NkLanHost *h;
    NkAdhocRelayClient *c[6];
    unsigned nc;
} Rig;

static bool rig_start(Rig *r, const NkLanHostLimits *lim) {
    memset(r, 0, sizeof *r);
    g_log_n = 0u;
    g_map_n = 0u;
    NkLanHostConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.address = "127.0.0.1";
    cfg.any_port_for_test = true;
    if (lim) cfg.limits = *lim;
    cfg.log = capture_log;
    char err[160];
    r->h = nk_lan_host_start(&cfg, err, sizeof err);
    CHECK(r->h != NULL, "host starts on 127.0.0.1 (%s)", err);
    return r->h != NULL;
}

static NkAdhocTransport *rig_client(Rig *r) {
    NkAdhocRelayConfig cfg = {"127.0.0.1", nk_lan_host_lobby_port(r->h), nk_lan_host_data_port(r->h),
                              NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    if (!c) return NULL;
    r->c[r->nc++] = c;
    return nk_relay_client_transport(c);
}

static void rig_pump(Rig *r) {
    if (r->h) nk_lan_host_pump(r->h);
    for (unsigned i = 0u; i < r->nc; i++) {
        NkAdhocTransport *t = nk_relay_client_transport(r->c[i]);
        t->ops->pump(t);
    }
}

static void rig_spin(Rig *r, unsigned ms) {
    const uint64_t end = test_now_ms() + ms;
    while (test_now_ms() < end) {
        rig_pump(r);
        test_sleep_ms(1u);
    }
}

#define SPIN_UNTIL(rig, cond, ms)                                                                  \
    do {                                                                                           \
        const uint64_t spin_end_ = test_now_ms() + (ms);                                           \
        while (!(cond) && test_now_ms() < spin_end_) {                                             \
            rig_pump(rig);                                                                         \
            test_sleep_ms(1u);                                                                     \
        }                                                                                          \
    } while (0)

static void rig_stop(Rig *r) {
    for (unsigned i = 0u; i < r->nc; i++) nk_relay_client_destroy(r->c[i]);
    r->nc = 0u;
    nk_lan_host_stop(r->h);
    r->h = NULL;
}

static NkLanHostStats stats(const Rig *r) {
    NkLanHostStats s;
    nk_lan_host_stats(r->h, &s);
    return s;
}

static NkLanHostWorkForTest host_work(const Rig *r) {
    NkLanHostWorkForTest w;
    nk_lan_host_work_for_test(r->h, &w);
    return w;
}

/* Pumps until n data connections belong to their players: a peer can reach them from then on. An
 * accepted connection (data_conns) is not that yet: its opening packet can come later, on a busy
 * machine much later (#6089). A wait that runs out names the line it stands on. */
#define wait_bound(r, n) wait_bound_at((r), (n), __LINE__)
static void wait_bound_at(Rig *r, unsigned n, int line) {
    SPIN_UNTIL(r, host_work(r).data_bound == n, 5000u);
    CHECK(host_work(r).data_bound == n, "line %d: %u data connections belong to their players (%u do)", line, n,
          host_work(r).data_bound);
}

/* Until the host's own clock has gone ms. It gains 250 ms at most in one pump, so after a pause of
 * this whole process it is behind the test's. */
static void spin_host_ms(Rig *r, unsigned ms) {
    const uint64_t end = host_work(r).clock_ms + ms;
    SPIN_UNTIL(r, host_work(r).clock_ms >= end, ms + 20000u);
    CHECK(host_work(r).clock_ms >= end, "the host's clock goes %u ms", ms);
}

/* A send buffer far smaller than the host's own queues, for the tests with a peer that never reads:
 * what the system took once is all it takes, so a queue the host holds stays with the host. */
static void fix_send_buffers(Rig *r) {
    CHECK(nk_lan_host_fix_send_buffers_for_test(r->h, 4096), "the host's send buffers are fixed");
}

/* Lobby events a client has received, kept across calls. */
typedef struct Events {
    NkLobbyEvent ev[64];
    size_t n;
} Events;

static void take(NkAdhocTransport *t, Events *e) {
    if (e->n < 64u) e->n += t->ops->take_events(t, e->ev + e->n, 64u - e->n);
}

static size_t count_kind(const Events *e, NkLobbyOpcode kind) {
    size_t n = 0u;
    for (size_t i = 0u; i < e->n; i++)
        if (e->ev[i].kind == kind) n++;
    return n;
}

static const NkLobbyEvent *find_connect(const Events *e, const uint8_t mac[6]) {
    for (size_t i = 0u; i < e->n; i++)
        if (e->ev[i].kind == NK_LOBBY_CONNECT && memcmp(e->ev[i].mac, mac, 6) == 0) return &e->ev[i];
    return NULL;
}

static bool has_disconnect(const Events *e, uint32_t id) {
    for (size_t i = 0u; i < e->n; i++)
        if (e->ev[i].kind == NK_LOBBY_DISCONNECT && e->ev[i].peer_id == id) return true;
    return false;
}

/* ---- raw sockets: what a peer that does not follow the protocol sends --------------------- */

typedef struct Raw {
    TSock fd;
    uint16_t local_port;
    uint8_t in[4096];
    size_t in_len;
    size_t in_total;
    int closed;
} Raw;

/* Connects to 127.0.0.1:port; with map_to set, the host sees the connection come from map_to. */
static void raw_open(Raw *r, uint16_t port, uint32_t map_to, int rcvbuf) {
    memset(r, 0, sizeof *r);
    r->fd = socket(AF_INET, SOCK_STREAM, 0);
    if (r->fd == T_INV) {
        r->closed = 1;
        return;
    }
    if (rcvbuf > 0) (void)setsockopt(r->fd, SOL_SOCKET, SO_RCVBUF, (const char *)&rcvbuf, sizeof rcvbuf);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(LOOPBACK_IP);
    sa.sin_port = 0u;
    /* Bind first, so the hook's entry exists before the host can accept the connection. */
    socklen_t len = (socklen_t)sizeof sa;
    if (bind(r->fd, (struct sockaddr *)&sa, (socklen_t)sizeof sa) != 0 ||
        getsockname(r->fd, (struct sockaddr *)&sa, &len) != 0) {
        r->closed = 1;
        return;
    }
    r->local_port = ntohs(sa.sin_port);
    map_port(r->local_port, map_to);
    sa.sin_port = htons(port);
    if (connect(r->fd, (struct sockaddr *)&sa, (socklen_t)sizeof sa) != 0) {
        r->closed = 1;
        return;
    }
    int nodelay = 1;
    (void)setsockopt(r->fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof nodelay);
    t_nonblock(r->fd);
}

static void raw_close(Raw *r) {
    t_close(r->fd);
    r->fd = T_INV;
    r->closed = 1;
}

/* Reads what has arrived; sets closed on EOF or a reset. */
static void raw_poll(Raw *r) {
    if (r->fd == T_INV) return;
    for (;;) {
        uint8_t tmp[4096];
#ifdef _WIN32
        const int got = recv(r->fd, (char *)tmp, (int)sizeof tmp, 0);
#else
        const ssize_t got = recv(r->fd, tmp, sizeof tmp, 0);
#endif
        if (got > 0) {
            const size_t room = sizeof r->in - r->in_len;
            const size_t keep = (size_t)got < room ? (size_t)got : room;
            memcpy(r->in + r->in_len, tmp, keep);
            r->in_len += keep;
            r->in_total += (size_t)got;
            continue;
        }
        if (got < 0 && t_would_block()) return;
        r->closed = 1;
        return;
    }
}

static bool raw_closed(Raw *r) {
    raw_poll(r);
    return r->closed != 0;
}

static bool raw_has(Raw *r, size_t n) {
    raw_poll(r);
    return r->in_len >= n;
}

static void raw_consume(Raw *r, size_t n) {
    if (n >= r->in_len) {
        r->in_len = 0u;
        return;
    }
    memmove(r->in, r->in + n, r->in_len - n);
    r->in_len -= n;
}

/* Sends everything, pumping the rig while the socket is full. False if the host closed it. */
static bool raw_send(Rig *rig, Raw *r, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    const uint64_t end = test_now_ms() + 5000u;
    while (n > 0u && test_now_ms() < end) {
#ifdef _WIN32
        const int sent = send(r->fd, (const char *)p, (int)n, TSND);
#else
        const ssize_t sent = send(r->fd, p, n, TSND);
#endif
        if (sent > 0) {
            p += sent;
            n -= (size_t)sent;
            continue;
        }
        if (sent < 0 && t_would_block()) {
            rig_pump(rig);
            continue;
        }
        r->closed = 1;
        return false;
    }
    return n == 0u;
}

static const uint8_t MAC_A[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x01};
static const uint8_t MAC_B[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x02};
static const uint8_t MAC_C[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x03};
static const uint8_t MAC_D[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x04};
static const uint8_t MAC_E[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x05};
static const uint8_t TEST_GROUP[8] = {'L', 'A', 'N', 'T', 'E', 'S', 'T', '1'};

/* A raw player: connects to the lobby and logs in; true once the host counts one more player. */
static bool raw_login(Rig *rig, Raw *r, const uint8_t mac[6], const char *nick, const char *product,
                      uint32_t map_to) {
    const unsigned before = stats(rig).players;
    raw_open(r, nk_lan_host_lobby_port(rig->h), map_to, 0);
    uint8_t pkt[NK_LOBBY_LOGIN_SIZE];
    if (nk_lobby_login(pkt, mac, nick, product) != NK_LOBBY_LOGIN_SIZE) return false;
    if (!raw_send(rig, r, pkt, sizeof pkt)) return false;
    SPIN_UNTIL(rig, stats(rig).players > before || raw_closed(r), 2000u);
    return stats(rig).players > before;
}

/* A raw data connection: connects and sends the opening packet. */
static void raw_data(Rig *rig, Raw *r, NkRelayInit kind, const uint8_t src[6], uint16_t sport,
                     const uint8_t *dst, uint16_t dport, uint32_t map_to, int rcvbuf) {
    raw_open(r, nk_lan_host_data_port(rig->h), map_to, rcvbuf);
    uint8_t init[NK_RELAY_INIT_SIZE];
    (void)nk_relay_init(init, kind, src, sport, dst, dport);
    (void)raw_send(rig, r, init, sizeof init);
}

static bool raw_pdp_send(Rig *rig, Raw *r, const uint8_t dst[6], uint16_t dport, const void *data,
                         uint32_t len) {
    uint8_t hdr[NK_RELAY_PDP_HEADER_SIZE];
    if (nk_relay_pdp_header(hdr, dst, dport, len) != NK_RELAY_PDP_HEADER_SIZE) return false;
    return raw_send(rig, r, hdr, sizeof hdr) && (len == 0u || raw_send(rig, r, data, len));
}

/* ---- address rules ------------------------------------------------------------------------- */

static uint32_t ip(unsigned a, unsigned b, unsigned c, unsigned d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16) | ((uint32_t)c << 8) | (uint32_t)d;
}

static void test_address_rules(void) {
    uint32_t v = 0u;
    CHECK(nk_relay_parse_ipv4("192.168.1.20", &v) && v == ip(192, 168, 1, 20), "parses a dotted address");
    CHECK(nk_relay_parse_ipv4("0.0.0.0", &v) && v == 0u, "parses zeros");
    static const char *const bad[] = {"", "1.2.3", "1.2.3.4.5", "256.1.1.1", "01.2.3.4", "1.2.3.4 ",
                                      "1..2.3", "a.b.c.d", "1.2.3.-4", "1.2.3.4:27312", "1234.1.1.1"};
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!nk_relay_parse_ipv4(bad[i], &v), "refuses \"%s\"", bad[i]);
    CHECK(!nk_relay_parse_ipv4(NULL, &v), "refuses NULL");

    const char *why = NULL;
    CHECK(nk_relay_lan_address_ok(ip(127, 0, 0, 1), 0u, &why) && why == NULL, "loopback may host");
    CHECK(nk_relay_lan_address_ok(ip(192, 168, 1, 20), 24u, NULL), "192.168/16 may host");
    CHECK(nk_relay_lan_address_ok(ip(10, 1, 2, 3), 8u, NULL), "10/8 may host");
    CHECK(nk_relay_lan_address_ok(ip(172, 20, 0, 5), 16u, NULL), "172.16/12 may host");
    CHECK(nk_relay_lan_address_ok(ip(169, 254, 7, 9), 16u, NULL), "link-local may host");
    CHECK(!nk_relay_lan_address_ok(ip(8, 8, 8, 8), 24u, &why) && why != NULL, "a public address may not host");
    CHECK(!nk_relay_lan_address_ok(ip(172, 32, 0, 5), 16u, NULL), "172.32 is not private");
    CHECK(!nk_relay_lan_address_ok(ip(0, 0, 0, 0), 8u, NULL), "every interface (0.0.0.0) may not host");
    CHECK(!nk_relay_lan_address_ok(ip(192, 168, 1, 20), 7u, NULL), "prefix below 8 refused");
    CHECK(!nk_relay_lan_address_ok(ip(192, 168, 1, 20), 33u, NULL), "prefix above 32 refused");
    CHECK(!nk_relay_lan_address_ok(ip(192, 168, 1, 0), 24u, NULL), "the network address refused");
    CHECK(!nk_relay_lan_address_ok(ip(192, 168, 1, 255), 24u, NULL), "the broadcast address refused");
    CHECK(nk_relay_lan_address_ok(ip(192, 168, 1, 255), 32u, NULL), "a /32 has no broadcast address");

    const uint32_t served = ip(192, 168, 1, 20);
    CHECK(nk_relay_lan_peer_ok(served, 24u, ip(192, 168, 1, 77)), "a peer in the subnet is local");
    CHECK(nk_relay_lan_peer_ok(served, 24u, ip(127, 0, 0, 1)), "a loopback peer is local");
    CHECK(!nk_relay_lan_peer_ok(served, 24u, ip(192, 168, 2, 77)), "another subnet is not local");
    CHECK(!nk_relay_lan_peer_ok(served, 24u, ip(8, 8, 8, 8)), "a public peer is not local");
    CHECK(!nk_relay_lan_peer_ok(ip(10, 0, 0, 5), 8u, ip(11, 0, 0, 5)), "outside 10/8 is not local");
    CHECK(!nk_relay_lan_peer_ok(served, 0u, ip(192, 168, 1, 77)), "a bad prefix accepts nobody but loopback");
    CHECK(!nk_relay_lan_peer_ok(ip(127, 0, 0, 1), 8u, ip(192, 168, 1, 77)),
          "a loopback host accepts no network peer");
    CHECK(nk_relay_lan_peer_ok(ip(169, 254, 1, 1), 16u, ip(169, 254, 200, 3)), "link-local peers are local");
    CHECK(!nk_relay_lan_peer_ok(ip(100, 64, 0, 1), 10u, ip(100, 64, 0, 2)), "carrier NAT space is not local");

    unsigned prefix = 99u;
    CHECK(nk_relay_parse_ipv4_prefix("192.168.1.20/24", &v, &prefix) && v == ip(192, 168, 1, 20) && prefix == 24u,
          "parses an address with its prefix");
    CHECK(nk_relay_parse_ipv4_prefix("10.0.0.1/0", &v, &prefix) && prefix == 0u, "prefix 0 parses");
    CHECK(nk_relay_parse_ipv4_prefix("10.0.0.1/32", &v, &prefix) && prefix == 32u, "prefix 32 parses");
    static const char *const bad_cidr[] = {"192.168.1.20", "192.168.1.20/", "/24", "192.168.1.20/33",
                                           "192.168.1.20/024", "192.168.1.20/24x", "192.168.1.256/24",
                                           "192.168.1.20/24/8", "192.168.001.20/24", " 192.168.1.20/24"};
    for (size_t i = 0u; i < sizeof bad_cidr / sizeof bad_cidr[0]; i++)
        CHECK(!nk_relay_parse_ipv4_prefix(bad_cidr[i], &v, &prefix), "refuses \"%s\"", bad_cidr[i]);
    CHECK(!nk_relay_parse_ipv4_prefix(NULL, &v, &prefix), "refuses NULL");

    /* This machine's own list: whatever it holds, each entry may host and none is loopback. */
    NkLanHostAddress mine[NK_LAN_HOST_MAX_ADDRESSES];
    const size_t n = nk_lan_host_local_addresses(mine, NK_LAN_HOST_MAX_ADDRESSES);
    CHECK(n <= NK_LAN_HOST_MAX_ADDRESSES, "the address list stays in its bounds");
    for (size_t i = 0u; i < n; i++) {
        uint32_t a = 0u;
        unsigned pl = 0u;
        CHECK(nk_relay_lan_address_ok(mine[i].address, mine[i].prefix_len, NULL) &&
                  (mine[i].address >> 24) != 127u && nk_relay_parse_ipv4_prefix(mine[i].text, &a, &pl) &&
                  a == mine[i].address && pl == mine[i].prefix_len,
              "local address %s may host and reads back", mine[i].text);
    }
    for (size_t i = 0u; i < n; i++)
        CHECK(!nk_lan_host_address_missing(mine[i].address), "local address %s is not missing", mine[i].text);
    CHECK(nk_lan_host_local_addresses(mine, 0u) == 0u && nk_lan_host_local_addresses(NULL, 4u) == 0u,
          "no room, no addresses");
    printf("test_nk_adhoc_lan_host: this machine offers %u home-network address(es)\n", (unsigned)n);
}

/* A refused configuration opens no socket. */
static void test_refused_start_opens_nothing(void) {
    const unsigned before = nk_lan_host_listeners_opened();
    static const char *const refused[] = {"8.8.8.8", "0.0.0.0", "192.168.1.0", "255.255.255.255",
                                          "localhost", "", "127.0.0.1:27312", "::1"};
    for (size_t i = 0u; i < sizeof refused / sizeof refused[0]; i++) {
        NkLanHostConfig cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.address = refused[i];
        cfg.prefix_len = 24u;
        char err[160] = "unset";
        CHECK(nk_lan_host_start(&cfg, err, sizeof err) == NULL && err[0] != '\0',
              "start on \"%s\" is refused with a reason", refused[i]);
    }
    NkLanHostConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.address = "192.168.1.20";
    cfg.prefix_len = 24u;
    cfg.any_port_for_test = true;
    CHECK(nk_lan_host_start(&cfg, NULL, 0u) == NULL, "a system-picked port is refused off loopback");
    cfg.address = "127.0.0.1";
    cfg.any_port_for_test = false;
    cfg.lobby_port = 40000u;
    cfg.data_port = 40000u;
    CHECK(nk_lan_host_start(&cfg, NULL, 0u) == NULL, "equal lobby and data ports are refused");
    CHECK(nk_lan_host_start(NULL, NULL, 0u) == NULL, "no configuration is refused");
    CHECK(nk_lan_host_listeners_opened() == before, "a refused start opened no socket (%u -> %u)",
          before, nk_lan_host_listeners_opened());
    /* Go offline (#4959): a room that would open does not, and does again once online. */
    memset(&cfg, 0, sizeof cfg);
    cfg.address = "127.0.0.1";
    cfg.prefix_len = 8u;
    cfg.any_port_for_test = true;
    char why[160] = "unset";
    nk_offline_force_for_test(true);
    CHECK(nk_lan_host_start(&cfg, why, sizeof why) == NULL && strcmp(why, "Go offline is on") == 0,
          "offline: hosting is refused (%s)", why);
    CHECK(nk_lan_host_listeners_opened() == before, "offline: nothing listens");
    nk_offline_force_for_test(false);
    NkLanHost *host = nk_lan_host_start(&cfg, why, sizeof why);
    CHECK(host != NULL && nk_lan_host_listeners_opened() == before + 2u, "online again: the room opens");
    nk_lan_host_stop(host);
}

/* Why the host could not listen: a port another program has, or an address this device does not have
 * (the router gave it another one). Only the first is blamed on another program (#5662). */
static void test_refused_listen_names_the_reason(void) {
    NkLanHostConfig cfg;
    memset(&cfg, 0, sizeof cfg);
    cfg.prefix_len = 24u;
    cfg.address = "127.0.0.1";
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(LOOPBACK_IP);
    socklen_t len = (socklen_t)sizeof sa;
    TSock other = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(other != T_INV && bind(other, (struct sockaddr *)&sa, (socklen_t)sizeof sa) == 0 &&
              listen(other, 1) == 0 && getsockname(other, (struct sockaddr *)&sa, &len) == 0,
          "another listener holds a port");
    cfg.lobby_port = ntohs(sa.sin_port);
    cfg.data_port = (uint16_t)(cfg.lobby_port == 27313u ? 27314u : 27313u);
    char err[192] = "";
    NkLanHost *h = nk_lan_host_start(&cfg, err, sizeof err);
    CHECK(h == NULL && strstr(err, "another program may be using it") != NULL,
          "a port in use is named as one (%s)", err);
    nk_lan_host_stop(h);
    t_close(other);

    /* An address no interface of this machine has. */
    static const char *const nowhere[] = {"10.254.253.77", "172.31.253.77", "192.168.253.77"};
    const char *absent = NULL;
    for (size_t i = 0u; i < sizeof nowhere / sizeof nowhere[0] && !absent; i++) {
        uint32_t a = 0u;
        if (nk_relay_parse_ipv4(nowhere[i], &a) && nk_lan_host_address_missing(a)) absent = nowhere[i];
    }
    CHECK(absent != NULL, "this machine lacks one of the test's addresses");
    if (!absent) return;
    cfg.address = absent;
    err[0] = '\0';
    h = nk_lan_host_start(&cfg, err, sizeof err);
    CHECK(h == NULL && strstr(err, "does not have that address") != NULL && strstr(err, "another program") == NULL,
          "an address this device does not have is named as one (%s)", err);
    nk_lan_host_stop(h);
}

/* ---- the real client as two players -------------------------------------------------------- */

static int pdp_recv_wait(Rig *r, NkAdhocTransport *t, int h, uint8_t mac[6], uint16_t *port,
                         uint8_t *buf, uint32_t cap, uint32_t *len) {
    int rc = NK_NET_AGAIN;
    const uint64_t end = test_now_ms() + 2000u;
    while (rc == NK_NET_AGAIN && test_now_ms() < end) {
        rig_pump(r);
        rc = t->ops->pdp_recv(t, h, mac, port, buf, cap, len);
        if (rc == NK_NET_AGAIN) test_sleep_ms(1u);
    }
    return rc;
}

static void test_two_real_clients(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = rig_client(&r);
    NkAdhocTransport *tb = rig_client(&r);
    CHECK(ta && tb, "two relay clients");
    if (!ta || !tb) {
        rig_stop(&r);
        return;
    }
    CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK, "A logs in");
    CHECK(tb->ops->login(tb, MAC_B, "PlayerB", PRODUCT) == NK_NET_OK, "B logs in");
    SPIN_UNTIL(&r, stats(&r).players == 2u, 3000u);
    CHECK(stats(&r).players == 2u, "the host counts two players");

    Events ea, eb;
    memset(&ea, 0, sizeof ea);
    memset(&eb, 0, sizeof eb);
    CHECK(ta->ops->connect(ta, TEST_GROUP) == NK_NET_OK, "A creates the group");
    SPIN_UNTIL(&r, (take(ta, &ea), count_kind(&ea, NK_LOBBY_CONNECT_BSSID) == 1u), 2000u);
    CHECK(ea.n == 1u && ea.ev[0].kind == NK_LOBBY_CONNECT_BSSID && ea.ev[0].bssid[0] == 0x02u,
          "A hears the group's own BSSID");
    uint8_t bssid[6];
    memcpy(bssid, ea.ev[0].bssid, 6);

    CHECK(tb->ops->scan(tb) == NK_NET_OK, "B scans");
    SPIN_UNTIL(&r, (take(tb, &eb), count_kind(&eb, NK_LOBBY_SCAN_COMPLETE) == 1u), 2000u);
    CHECK(eb.n == 2u && eb.ev[0].kind == NK_LOBBY_SCAN && memcmp(eb.ev[0].group, TEST_GROUP, 8) == 0 &&
              memcmp(eb.ev[0].bssid, bssid, 6) == 0 && eb.ev[1].kind == NK_LOBBY_SCAN_COMPLETE,
          "B's scan lists A's group with its BSSID, then completes");
    eb.n = 0u;

    CHECK(tb->ops->connect(tb, TEST_GROUP) == NK_NET_OK, "B joins");
    SPIN_UNTIL(&r, (take(ta, &ea), take(tb, &eb), count_kind(&eb, NK_LOBBY_CONNECT_BSSID) == 1u &&
                                                       count_kind(&ea, NK_LOBBY_CONNECT) == 1u),
               2000u);
    const NkLobbyEvent *a_sees_b = find_connect(&ea, MAC_B);
    const NkLobbyEvent *b_sees_a = find_connect(&eb, MAC_A);
    CHECK(a_sees_b && strcmp(a_sees_b->nickname, "PlayerB") == 0, "A hears PlayerB joined");
    CHECK(b_sees_a && strcmp(b_sees_a->nickname, "PlayerA") == 0, "B hears PlayerA is there");
    CHECK(eb.n == 2u && eb.ev[0].kind == NK_LOBBY_CONNECT && eb.ev[1].kind == NK_LOBBY_CONNECT_BSSID &&
              memcmp(eb.ev[1].bssid, bssid, 6) == 0,
          "B hears the member first, then the BSSID");
    const uint32_t id_a = b_sees_a ? b_sees_a->peer_id : 0u;
    const uint32_t id_b = a_sees_b ? a_sees_b->peer_id : 0u;
    CHECK(id_a != 0u && id_b != 0u && id_a != id_b, "peer ids are distinct and not zero");

    /* PDP both ways. */
    const int pa = ta->ops->pdp_open(ta, 0x1234u);
    const int pb = tb->ops->pdp_open(tb, 0x2345u);
    CHECK(pa >= 0 && pb >= 0, "both PDP sockets open");
    wait_bound(&r, 2u);
    CHECK(ta->ops->pdp_send(ta, pa, MAC_B, 0x2345u, "serve-to-b", 10u) == NK_NET_OK, "A sends to B");
    uint8_t mac[6], buf[128];
    uint16_t port = 0u;
    uint32_t len = 0u;
    int rc = pdp_recv_wait(&r, tb, pb, mac, &port, buf, sizeof buf, &len);
    CHECK(rc == NK_NET_OK && len == 10u && memcmp(buf, "serve-to-b", 10) == 0 &&
              memcmp(mac, MAC_A, 6) == 0 && port == 0x1234u,
          "B receives A's datagram with A's MAC and port");
    CHECK(tb->ops->pdp_send(tb, pb, MAC_A, 0x1234u, "return-to-a!", 12u) == NK_NET_OK, "B sends to A");
    rc = pdp_recv_wait(&r, ta, pa, mac, &port, buf, sizeof buf, &len);
    CHECK(rc == NK_NET_OK && len == 12u && memcmp(buf, "return-to-a!", 12) == 0 &&
              memcmp(mac, MAC_B, 6) == 0 && port == 0x2345u,
          "A receives B's datagram with B's MAC and port");
    CHECK(stats(&r).pdp_delivered == 2u, "the host delivered two datagrams");

    /* PTP: A listens, B connects, both ways, B closes. */
    const int ls = ta->ops->ptp_listen(ta, 0x3000u, 2);
    CHECK(ls >= 0, "A listens");
    wait_bound(&r, 3u);
    const int cs = tb->ops->ptp_open(tb, 0x4001u, MAC_A, 0x3000u);
    CHECK(cs >= 0, "B connects");
    int cstat = 0;
    SPIN_UNTIL(&r, (cstat = tb->ops->ptp_connect_poll(tb, cs)) != 0, 3000u);
    CHECK(cstat == 1, "B's connect is accepted through the host");
    int as = NK_NET_AGAIN;
    SPIN_UNTIL(&r, (as = ta->ops->ptp_accept(ta, ls, mac, &port)) != NK_NET_AGAIN, 2000u);
    CHECK(as >= 0 && memcmp(mac, MAC_B, 6) == 0 && port == 0x4001u, "A accepts B, port 0x4001");
    uint32_t sent = 0u;
    CHECK(tb->ops->ptp_send(tb, cs, "stream-to-a", 11u, &sent) == NK_NET_OK && sent == 11u, "B streams");
    rc = NK_NET_AGAIN;
    SPIN_UNTIL(&r, (rc = ta->ops->ptp_recv(ta, as, buf, sizeof buf, &len)) != NK_NET_AGAIN, 2000u);
    CHECK(rc == NK_NET_OK && len == 11u && memcmp(buf, "stream-to-a", 11) == 0, "A reads B's stream");
    CHECK(ta->ops->ptp_send(ta, as, "stream-to-b", 11u, &sent) == NK_NET_OK && sent == 11u, "A streams");
    rc = NK_NET_AGAIN;
    SPIN_UNTIL(&r, (rc = tb->ops->ptp_recv(tb, cs, buf, sizeof buf, &len)) != NK_NET_AGAIN, 2000u);
    CHECK(rc == NK_NET_OK && len == 11u && memcmp(buf, "stream-to-b", 11) == 0, "B reads A's stream");
    tb->ops->ptp_close(tb, cs);
    SPIN_UNTIL(&r, ta->ops->ptp_is_dead(ta, as), 2000u);
    CHECK(ta->ops->ptp_is_dead(ta, as), "A sees B's stream end");
    ta->ops->ptp_close(ta, as);

    /* A leaves the group: B hears it. Then both log out and the host is empty. */
    eb.n = 0u;
    CHECK(ta->ops->disconnect(ta) == NK_NET_OK, "A leaves the group");
    SPIN_UNTIL(&r, (take(tb, &eb), has_disconnect(&eb, id_a)), 2000u);
    CHECK(has_disconnect(&eb, id_a), "B hears A left, by A's id");
    ta->ops->logout(ta);
    tb->ops->logout(tb);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 0u && stats(&r).data_conns == 0u, 3000u);
    const NkLanHostStats s = stats(&r);
    CHECK(s.players == 0u && s.lobby_conns == 0u && s.data_conns == 0u && s.groups == 0u,
          "after both log out the host holds nothing (%u players, %u lobby, %u data, %u groups)",
          s.players, s.lobby_conns, s.data_conns, s.groups);
    CHECK(s.closed_bad_packet == 0u && s.closed_wrong_state == 0u && s.closed_flood == 0u &&
              s.closed_slow == 0u && s.closed_handshake == 0u && s.refused_not_local == 0u,
          "the real client never trips a hostile-input rule");
    rig_stop(&r);
}

/* A block sent just before its sender closes the stream still arrives, and before the receiver
 * hears the end: the review of #4085 found the host ended both ends before sending it on. */
static void test_ptp_send_then_close(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = rig_client(&r);
    NkAdhocTransport *tb = rig_client(&r);
    if (!ta || !tb) {
        rig_stop(&r);
        return;
    }
    CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK &&
              tb->ops->login(tb, MAC_B, "PlayerB", PRODUCT) == NK_NET_OK,
          "send-then-close: both log in");
    SPIN_UNTIL(&r, stats(&r).players == 2u, 3000u);
    CHECK(ta->ops->connect(ta, TEST_GROUP) == NK_NET_OK && tb->ops->connect(tb, TEST_GROUP) == NK_NET_OK,
          "send-then-close: both join the group");
    SPIN_UNTIL(&r, stats(&r).groups == 1u, 2000u);
    const int ls = ta->ops->ptp_listen(ta, 0x3000u, 2);
    CHECK(ls >= 0, "send-then-close: A listens");
    wait_bound(&r, 1u);
    for (unsigned round = 0u; ls >= 0 && round < 3u; round++) {
        const int cs = tb->ops->ptp_open(tb, (uint16_t)(0x4001u + round), MAC_A, 0x3000u);
        int cstat = 0;
        SPIN_UNTIL(&r, cs < 0 || (cstat = tb->ops->ptp_connect_poll(tb, cs)) != 0, 3000u);
        uint8_t mac[6];
        uint16_t port = 0u;
        int as = NK_NET_AGAIN;
        SPIN_UNTIL(&r, (as = ta->ops->ptp_accept(ta, ls, mac, &port)) != NK_NET_AGAIN, 2000u);
        CHECK(cs >= 0 && cstat == 1 && as >= 0, "send-then-close round %u: the stream opens", round);
        if (cs < 0 || as < 0) break;
        uint32_t sent = 0u;
        CHECK(tb->ops->ptp_send(tb, cs, "last", 4u, &sent) == NK_NET_OK && sent == 4u,
              "send-then-close round %u: B sends its last block", round);
        CHECK(tb->ops->ptp_close(tb, cs) == NK_NET_OK, "send-then-close round %u: B closes at once", round);
        test_sleep_ms(20u); /* the block and the end both reach the host before its next pump */
        uint8_t buf[16];
        uint32_t len = 0u;
        int rc = NK_NET_AGAIN;
        SPIN_UNTIL(&r, (rc = ta->ops->ptp_recv(ta, as, buf, sizeof buf, &len)) != NK_NET_AGAIN, 2000u);
        CHECK(rc == NK_NET_OK && len == 4u && memcmp(buf, "last", 4) == 0,
              "send-then-close round %u: A reads B's last block before the end (rc %d, %u bytes)", round, rc,
              (unsigned)len);
        SPIN_UNTIL(&r, ta->ops->ptp_is_dead(ta, as), 2000u);
        CHECK(ta->ops->ptp_is_dead(ta, as), "send-then-close round %u: then A sees the end", round);
        ta->ops->ptp_close(ta, as);
    }
    ta->ops->logout(ta);
    tb->ops->logout(tb);
    rig_stop(&r);
}

/* Logs A and B in, puts both in the group and opens a PDP socket for each. */
static bool two_with_pdp(Rig *r, NkAdhocTransport **ta, NkAdhocTransport **tb, int *pa, int *pb) {
    *ta = rig_client(r);
    *tb = rig_client(r);
    if (!*ta || !*tb) return false;
    if ((*ta)->ops->login(*ta, MAC_A, "PlayerA", PRODUCT) != NK_NET_OK ||
        (*tb)->ops->login(*tb, MAC_B, "PlayerB", PRODUCT) != NK_NET_OK)
        return false;
    SPIN_UNTIL(r, stats(r).players == 2u, 3000u);
    if ((*ta)->ops->connect(*ta, TEST_GROUP) != NK_NET_OK || (*tb)->ops->connect(*tb, TEST_GROUP) != NK_NET_OK)
        return false;
    Events ea;
    memset(&ea, 0, sizeof ea);
    SPIN_UNTIL(r, (take(*ta, &ea), count_kind(&ea, NK_LOBBY_CONNECT) == 1u), 2000u);
    *pa = (*ta)->ops->pdp_open(*ta, 0x1234u);
    *pb = (*tb)->ops->pdp_open(*tb, 0x2345u);
    SPIN_UNTIL(r, stats(r).data_conns == 2u, 2000u);
    rig_spin(r, 20u);
    return *pa >= 0 && *pb >= 0 && stats(r).data_conns == 2u && stats(r).groups == 1u;
}

/* A player's last message reaches the others when the player leaves at once (#5894), and the host
 * lets the player go. `quit`: the player's game ends; otherwise it only closes its socket and
 * leaves the group. `reopen`: it opens the same socket again before the host has read anything. */
static void test_last_message(bool quit, bool reopen) {
    const char *what = quit ? "last message, then the game ends"
                            : (reopen ? "last message, then the socket opens again"
                                      : "last message, then the group is left");
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = NULL, *tb = NULL;
    int pa = -1, pb = -1;
    const bool ready = two_with_pdp(&r, &ta, &tb, &pa, &pb);
    CHECK(ready, "%s: two players with PDP sockets", what);
    if (ready) {
        /* Something unread at A too: B's datagram, which A never takes. */
        (void)tb->ops->pdp_send(tb, pb, MAC_A, 0x1234u, "unread", 6u);
        nk_lan_host_pump(r.h);
        CHECK(ta->ops->pdp_send(ta, pa, MAC_B, 0x2345u, "leaving", 7u) == NK_NET_OK, "%s: A sends", what);
        if (quit) {
            ta->ops->logout(ta);
        } else {
            ta->ops->pdp_close(ta, pa);
            if (reopen) CHECK(ta->ops->pdp_open(ta, 0x1234u) >= 0, "%s: A opens it again", what);
            else ta->ops->disconnect(ta);
        }
        uint8_t mac[6], buf[32];
        uint16_t port = 0u;
        uint32_t len = 0u;
        const int rc = pdp_recv_wait(&r, tb, pb, mac, &port, buf, sizeof buf, &len);
        CHECK(rc == NK_NET_OK && len == 7u && memcmp(buf, "leaving", 7) == 0,
              "%s: B gets it (rc %d, %u bytes)", what, rc, (unsigned)len);
        const unsigned players = quit ? 1u : 2u, conns = reopen ? 2u : 1u;
        SPIN_UNTIL(&r, stats(&r).players == players && stats(&r).data_conns == conns, 2000u);
        CHECK(stats(&r).players == players && stats(&r).data_conns == conns,
              "%s: nothing of A's is left behind (%u players, %u data)", what, stats(&r).players,
              stats(&r).data_conns);
        if (quit) {
            /* The same player comes back before the host has read that it left. */
            CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK, "%s: A is back", what);
            SPIN_UNTIL(&r, stats(&r).players == 2u, 2000u);
            ta->ops->logout(ta);
            CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK, "%s: A is back at once", what);
            rig_spin(&r, 30u);
            /* The host has read that the old login ended; on a busy machine the new one comes later. */
            SPIN_UNTIL(&r, stats(&r).players == 2u || nk_relay_client_lobby_dead(r.c[0]), 5000u);
            CHECK(stats(&r).players == 2u && !nk_relay_client_lobby_dead(r.c[0]) &&
                      stats(&r).closed_bad_login == 0u,
                  "%s: a player who comes back at once is not taken for another one", what);
        }
    }
    rig_stop(&r);
}

/* A player sends, leaves and logs in again before the host's next pump (a hosting game that loads or
 * is paused): the host lets the old login go first, so everything it sent arrives, more than one read
 * of it, and the new login and its socket work. */
static void test_back_at_once(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = NULL, *tb = NULL;
    int pa = -1, pb = -1;
    const bool ready = two_with_pdp(&r, &ta, &tb, &pa, &pb);
    CHECK(ready, "back at once: two players with PDP sockets");
    if (ready) {
        static uint8_t big[NK_RELAY_PDP_MAX], buf[NK_RELAY_PDP_MAX];
        const unsigned count = 9u; /* over 64 KiB, the host's receive buffer */
        unsigned sent = 0u, got = 0u;
        for (unsigned i = 0u; i < count; i++) {
            big[0] = (uint8_t)i;
            if (ta->ops->pdp_send(ta, pa, MAC_B, 0x2345u, big, sizeof big) == NK_NET_OK) sent++;
        }
        CHECK(sent == count, "back at once: A sends (%u)", sent);
        Events eb;
        memset(&eb, 0, sizeof eb);
        take(tb, &eb);
        eb.n = 0u;
        ta->ops->logout(ta);
        CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK &&
                  ta->ops->connect(ta, TEST_GROUP) == NK_NET_OK,
              "back at once: A logs in again");
        pa = ta->ops->pdp_open(ta, 0x1234u);
        uint8_t mac[6];
        uint16_t port = 0u;
        uint32_t len = 0u;
        for (unsigned i = 0u; i < count; i++)
            if (pdp_recv_wait(&r, tb, pb, mac, &port, buf, sizeof buf, &len) == NK_NET_OK &&
                len == sizeof buf && buf[0] == (uint8_t)i)
                got++;
        CHECK(got == count, "back at once: B gets all that A sent before it left (%u of %u)", got, count);
        SPIN_UNTIL(&r, (take(tb, &eb), count_kind(&eb, NK_LOBBY_CONNECT) == 1u), 2000u);
        CHECK(eb.n == 2u && eb.ev[0].kind == NK_LOBBY_DISCONNECT && eb.ev[1].kind == NK_LOBBY_CONNECT,
              "back at once: B hears that A left, then that A is back");
        SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 2000u);
        rig_spin(&r, 20u);
        CHECK(stats(&r).players == 2u && stats(&r).data_conns == 2u && stats(&r).closed_bad_login == 0u &&
                  !nk_relay_client_lobby_dead(r.c[0]),
              "back at once: A is in the room once");
        (void)ta->ops->pdp_send(ta, pa, MAC_B, 0x2345u, "again", 5u);
        CHECK(pdp_recv_wait(&r, tb, pb, mac, &port, buf, sizeof buf, &len) == NK_NET_OK && len == 5u &&
                  memcmp(buf, "again", 5) == 0,
              "back at once: A's new socket works");
    }
    rig_stop(&r);
}

/* As above, with two things the host meets only in one pump: the player also opened a socket, sent on it
 * and closed it since the last pump, and the new login stands before the old one in the host's table. */
static void test_back_with_a_short_socket(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw spare, a, b, pb, brief, again;
    CHECK(raw_login(&r, &spare, MAC_C, "Spare", PRODUCT, 0u) && raw_login(&r, &a, MAC_A, "Again", PRODUCT, 0u) &&
              raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
          "short socket: three log in");
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_close(&spare); /* leaves the first place in the table free */
    SPIN_UNTIL(&r, stats(&r).players == 2u, 1000u);
    rig_spin(&r, 5u);

    raw_data(&r, &brief, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    CHECK(raw_pdp_send(&r, &brief, MAC_B, 0x5000u, "brief", 5u), "short socket: A sends on a new socket");
    raw_close(&brief);
    raw_close(&a);
    raw_open(&again, nk_lan_host_lobby_port(r.h), 0u, 0);
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    (void)nk_lobby_login(login, MAC_A, "Again", PRODUCT);
    CHECK(raw_send(&r, &again, login, sizeof login), "short socket: A logs in again");
    test_sleep_ms(20u); /* all of it reaches the host before its next pump */
    SPIN_UNTIL(&r, raw_has(&pb, NK_RELAY_PDP_HEADER_SIZE + 5u), 1000u);
    CHECK(pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 5u && memcmp(pb.in + NK_RELAY_PDP_HEADER_SIZE, "brief", 5) == 0,
          "short socket: B gets what A sent on it (%u bytes)", (unsigned)pb.in_len);
    rig_spin(&r, 20u);
    CHECK(!raw_closed(&again) && stats(&r).players == 2u && stats(&r).lobby_conns == 2u &&
              stats(&r).closed_bad_login == 0u,
          "short socket: the new login is not taken for another player");
    raw_close(&again);
    raw_close(&pb);
    raw_close(&b);
    rig_stop(&r);
}

/* A login that waits for the player's old one is looked at on every pump. Only the login itself counts
 * for the packet rate, not each look: with one packet a second it would be a flood before its turn came.
 * MUTANT: the rate check before login_waits in lobby_process. */
static void test_a_waiting_login_is_no_flood(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.lobby_packets_per_s = 1u;
    lim.flood_ms = 100u;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a, held, again;
    CHECK(raw_login(&r, &a, MAC_A, "Again", PRODUCT, 0u), "waiting login: A logs in");
    raw_data(&r, &held, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_close(&a); /* its socket stays open, so the player leaves only at the time limit */
    raw_open(&again, nk_lan_host_lobby_port(r.h), 0u, 0);
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    (void)nk_lobby_login(login, MAC_A, "Again", PRODUCT);
    CHECK(raw_send(&r, &again, login, sizeof login), "waiting login: A logs in again");
    rig_spin(&r, 200u);
    CHECK(!raw_closed(&again) && stats(&r).lobby_conns == 2u, "waiting login: the login waits");
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 1u, 3000u);
    rig_spin(&r, 20u);
    CHECK(!raw_closed(&again) && stats(&r).players == 1u && stats(&r).closed_flood == 0u,
          "waiting login: it is taken, and its waiting was no flood");
    raw_close(&held);
    raw_close(&again);
    rig_stop(&r);
}

/* Go offline (#4959): a host that stops for it sends nothing more, neither what waits nor a stream's rest,
 * where a host that stops by itself relays for a moment. */
static void test_go_offline_ends_at_once(void) {
    for (int offline = 0; offline < 2; offline++) {
        Rig r;
        if (!rig_start(&r, NULL)) return;
        Raw a, b, pa, pb;
        CHECK(raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
              "offline end: both log in");
        raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
        raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
        SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
        CHECK(raw_pdp_send(&r, &pa, MAC_B, 0x5000u, "last", 4u), "offline end: A sends");
        test_sleep_ms(20u); /* it is at the host, which has not looked yet */
        nk_offline_force_for_test(offline != 0);
        if (offline) nk_lan_host_pump(r.h);   /* a pump that comes before the stop relays nothing either */
        nk_lan_host_stop(r.h);
        r.h = NULL;
        nk_offline_force_for_test(false);
        for (int i = 0; i < 300 && !raw_closed(&pb); i++) {
            test_sleep_ms(1u);
        }
        CHECK(raw_closed(&pb) && (pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 4u) == (offline == 0),
              "offline end: what A sent %s B (%u bytes)", offline ? "does not reach" : "reaches", (unsigned)pb.in_len);
        raw_close(&pa);
        raw_close(&pb);
        raw_close(&a);
        raw_close(&b);
        rig_stop(&r);
    }
}

/* Bytes that have arrived on `fd` and were not read. */
static size_t t_waiting(TSock fd) {
#ifdef _WIN32
    u_long n = 0u;
    return ioctlsocket(fd, FIONREAD, &n) == 0 ? (size_t)n : 0u;
#else
    int n = 0;
    return ioctl(fd, FIONREAD, &n) == 0 ? (size_t)n : 0u;
#endif
}

/* The same with a player that reads slowly, and reads on only when the host is gone: until then the system holds
 * what the host sent it. A host that stops by itself leaves it there, so the player still gets all of it. After
 * Go offline none of it goes out. */
static void test_a_slow_player_at_the_end(void) {
    for (int offline = 0; offline < 2; offline++) {
        const char *what = offline ? "slow player, offline" : "slow player, normal end";
        /* Offline as much as fits; else what any system takes from the host at once. */
        const unsigned blocks = offline ? 60u : 6u;
        Rig r;
        if (!rig_start(&r, NULL)) return;
        Raw a, b, pa, pb;
        CHECK(raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
              "%s: both log in", what);
        raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
        raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 4096);
        SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
        static uint8_t block[NK_RELAY_PDP_MAX];
        size_t given = 0u;
        for (unsigned i = 0u; i < blocks; i++) {
            if (!raw_pdp_send(&r, &pa, MAC_B, 0x5000u, block, sizeof block)) break;
            given += NK_RELAY_PDP_HEADER_SIZE + sizeof block;
        }
        rig_spin(&r, 50u);
        const size_t arrived = t_waiting(pb.fd), told = t_waiting(b.fd);
        CHECK(arrived < given / 2u, "%s: much of it waits on the host's side (%u of %u arrived)", what,
              (unsigned)arrived, (unsigned)given);
        nk_offline_force_for_test(offline != 0);
        nk_lan_host_stop(r.h);
        r.h = NULL;
        size_t got = 0u;
        int closed = 0;
        const uint64_t end = test_now_ms() + 2000u;
        while (!closed && test_now_ms() < end) {
            static char bytes[65536];
            const long n = (long)recv(pb.fd, bytes, sizeof bytes, 0);
            if (n > 0) got += (size_t)n;
            else if (n == 0 || !t_would_block()) closed = 1;
            else test_sleep_ms(1u);
        }
        nk_offline_force_for_test(false);
        CHECK(closed, "%s: its connection ends", what);
        if (offline) {
            CHECK(got <= arrived, "%s: %u bytes went out after the switch", what,
                  (unsigned)(got > arrived ? got - arrived : 0u));
            CHECK(t_waiting(b.fd) <= told, "%s: the lobby says nothing more", what);
        } else {
            CHECK(got == given, "%s: the player gets everything (%u of %u bytes)", what, (unsigned)got,
                  (unsigned)given);
        }
        raw_close(&pa);
        raw_close(&pb);
        raw_close(&a);
        raw_close(&b);
        rig_stop(&r);
    }
}

/* A connection the host is already ending when the switch goes on: its player has left the room and still has much to
 * read. It goes with the host too, and what waits is not left to the system to send.
 * MUTANT: ending_free closes its socket as after a normal end. */
static void test_go_offline_drops_an_ending_connection(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, pa, pb;
    CHECK(raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
          "offline, ending: both log in");
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 4096);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    static uint8_t block[NK_RELAY_PDP_MAX];
    size_t given = 0u;
    for (unsigned i = 0u; i < 60u; i++) {
        if (!raw_pdp_send(&r, &pa, MAC_B, 0x5000u, block, sizeof block)) break;
        given += NK_RELAY_PDP_HEADER_SIZE + sizeof block;
    }
    rig_spin(&r, 50u);
    raw_close(&b); /* its data socket stays open, so the player leaves at the time limit */
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 3000u);
    const size_t arrived = t_waiting(pb.fd);
    CHECK(stats(&r).data_conns == 1u && arrived < given / 2u,
          "offline, ending: the host ends it while much still waits (%u of %u arrived)", (unsigned)arrived,
          (unsigned)given);
    nk_offline_force_for_test(true);
    nk_lan_host_stop(r.h);
    r.h = NULL;
    size_t got = 0u;
    int closed = 0;
    const uint64_t end = test_now_ms() + 2000u;
    while (!closed && test_now_ms() < end) {
        static char bytes[65536];
        const long n = (long)recv(pb.fd, bytes, sizeof bytes, 0);
        if (n > 0) got += (size_t)n;
        else if (n == 0 || !t_would_block()) closed = 1;
        else test_sleep_ms(1u);
    }
    nk_offline_force_for_test(false);
    CHECK(closed && got <= arrived, "offline, ending: %u bytes went out after the switch",
          (unsigned)(got > arrived ? got - arrived : 0u));
    raw_close(&pa);
    raw_close(&pb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* One player connects from one port to three listeners: these are three sockets, and none replaces
 * another. */
static void test_one_port_to_three_listeners(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, c, l[3], s[3];
    CHECK(raw_login(&r, &a, MAC_A, "Caller", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "One", PRODUCT, 0u) &&
              raw_login(&r, &c, MAC_C, "Two", PRODUCT, 0u),
          "one port: three log in");
    const uint8_t *const mac[3] = {MAC_B, MAC_B, MAC_C};
    const uint16_t port[3] = {0x3000u, 0x3001u, 0x3000u};
    for (unsigned i = 0u; i < 3u; i++) raw_data(&r, &l[i], NK_RELAY_INIT_PTP_LISTEN, mac[i], port[i], NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 3u, 1000u);
    rig_spin(&r, 5u);
    for (unsigned i = 0u; i < 3u; i++) raw_data(&r, &s[i], NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4001u, mac[i], port[i], 0u, 0);
    for (unsigned i = 0u; i < 3u; i++) SPIN_UNTIL(&r, raw_has(&l[i], NK_RELAY_PTP_CONNECT_SIZE), 1000u);
    rig_spin(&r, 20u);
    for (unsigned i = 0u; i < 3u; i++)
        CHECK(raw_has(&l[i], NK_RELAY_PTP_CONNECT_SIZE) && !raw_closed(&s[i]),
              "one port: connect %u reaches its listener and stays", i);
    for (unsigned i = 0u; i < 3u; i++) {
        raw_close(&s[i]);
        raw_close(&l[i]);
    }
    raw_close(&a);
    raw_close(&b);
    raw_close(&c);
    rig_stop(&r);
}

/* The new connection of a reopened socket may stand before the old one in the host's table: what
 * waits on the old one still goes first. */
static void test_reopened_socket_order(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, spare, old, again, pb;
    CHECK(raw_login(&r, &a, MAC_A, "Again", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
          "reopened: both log in");
    raw_data(&r, &spare, NK_RELAY_INIT_PDP, MAC_A, 0x6000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_data(&r, &old, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 3u, 1000u);
    raw_close(&spare);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    CHECK(raw_pdp_send(&r, &old, MAC_B, 0x5000u, "last", 4u), "reopened: A sends");
    raw_close(&old);
    raw_data(&r, &again, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&pb, NK_RELAY_PDP_HEADER_SIZE + 4u), 1000u);
    CHECK(pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 4u, "reopened: B gets what A sent before it closed");
    raw_close(&again);
    raw_close(&pb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* A leaving player's data may arrive after its lobby connection ended: it is still passed on. One
 * whose data connection stays open does not stay in the room for it. */
static void test_leaving_is_bounded(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, pa, pb;
    CHECK(raw_login(&r, &a, MAC_A, "Leaver", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Stays", PRODUCT, 0u),
          "bounded leave: both log in");
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    rig_spin(&r, 10u);
    raw_close(&a);
    rig_spin(&r, 10u);
    (void)raw_pdp_send(&r, &pa, MAC_B, 0x5000u, "late", 4u);
    SPIN_UNTIL(&r, raw_has(&pb, NK_RELAY_PDP_HEADER_SIZE + 4u), 1000u);
    CHECK(pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 4u, "bounded leave: what comes a little later still arrives");
    SPIN_UNTIL(&r, stats(&r).players == 1u, 2000u);
    CHECK(stats(&r).players == 1u && stats(&r).data_conns == 1u, "bounded leave: the player goes");
    CHECK(raw_closed(&pa), "bounded leave: its connection hears the end");
    raw_close(&pa);
    raw_close(&pb);
    raw_close(&b);
    rig_stop(&r);
}

/* Two copies of one data folder have one MAC (#5896): the second player is told why, the first
 * stays, and with a new MAC both play. */
static void test_same_address(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = rig_client(&r);
    NkAdhocTransport *tb = rig_client(&r);
    if (!ta || !tb) {
        rig_stop(&r);
        return;
    }
    CHECK(ta->ops->login(ta, MAC_A, "First", PRODUCT) == NK_NET_OK, "same address: the first logs in");
    SPIN_UNTIL(&r, stats(&r).players == 1u, 2000u);
    /* The game asks for its group at once: the host refuses with that request still unread. */
    CHECK(tb->ops->login(tb, MAC_A, "Second", PRODUCT) == NK_NET_OK &&
              tb->ops->connect(tb, TEST_GROUP) == NK_NET_OK,
          "same address: the second asks");
    CHECK(nk_relay_client_login_refused(r.c[1]) == NK_LOBBY_NOT_REFUSED, "same address: no answer yet");
    SPIN_UNTIL(&r, nk_relay_client_lobby_dead(r.c[1]), 2000u);
    CHECK(nk_relay_client_lobby_dead(r.c[1]) &&
              nk_relay_client_login_refused(r.c[1]) == NK_LOBBY_REFUSED_SAME_ADDRESS,
          "same address: the second hears why");
    CHECK(strstr(nk_relay_client_last_error(r.c[1]), "same MAC address") != NULL,
          "same address: the client's error names it (%s)", nk_relay_client_last_error(r.c[1]));
    CHECK(log_has("another player has the same MAC address"), "same address: so does the host's log");
    CHECK(stats(&r).players == 1u && stats(&r).closed_bad_login == 1u && !nk_relay_client_lobby_dead(r.c[0]) &&
              nk_relay_client_login_refused(r.c[0]) == NK_LOBBY_NOT_REFUSED,
          "same address: the first player stays");

    CHECK(tb->ops->login(tb, MAC_B, "Second", PRODUCT) == NK_NET_OK, "same address: a new one logs in");
    SPIN_UNTIL(&r, stats(&r).players == 2u, 2000u);
    CHECK(stats(&r).players == 2u && nk_relay_client_login_refused(r.c[1]) == NK_LOBBY_NOT_REFUSED,
          "same address: with a new one the host takes the second player");
    Events ea;
    memset(&ea, 0, sizeof ea);
    CHECK(ta->ops->connect(ta, TEST_GROUP) == NK_NET_OK && tb->ops->connect(tb, TEST_GROUP) == NK_NET_OK,
          "same address: both join");
    SPIN_UNTIL(&r, (take(ta, &ea), find_connect(&ea, MAC_B) != NULL), 2000u);
    CHECK(find_connect(&ea, MAC_B) != NULL, "same address: and meet");
    rig_stop(&r);

    /* A client that does not know the reason sees one CHAT, then the end, as at any refusal. */
    if (!rig_start(&r, NULL)) return;
    Raw a, old;
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    CHECK(raw_login(&r, &a, MAC_A, "First", PRODUCT, 0u), "same address: a raw player");
    (void)nk_lobby_login(login, MAC_A, "Old", PRODUCT);
    raw_open(&old, nk_lan_host_lobby_port(r.h), 0u, 0);
    (void)raw_send(&r, &old, login, sizeof login);
    SPIN_UNTIL(&r, raw_closed(&old), 2000u);
    NkLobbyEvent ev;
    CHECK(raw_closed(&old) && old.in_len == NK_LOBBY_S2C_CHAT_SIZE &&
              nk_lobby_parse(old.in, old.in_len, &ev) == (int)NK_LOBBY_S2C_CHAT_SIZE &&
              ev.kind == NK_LOBBY_CHAT,
          "same address: on the wire it is one chat message and the end (%u bytes)", (unsigned)old.in_len);
    raw_close(&old);
    raw_close(&a);
    rig_stop(&r);
}

/* ---- the real client as four players, and one from another game ------------------------------ */

static void test_four_real_clients(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    const uint8_t *macs[4] = {MAC_A, MAC_B, MAC_C, MAC_D};
    static const char *const nicks[4] = {"One", "Two", "Three", "Four"};
    NkAdhocTransport *t[4];
    Events ev[4];
    memset(ev, 0, sizeof ev);
    for (unsigned i = 0u; i < 4u; i++) {
        t[i] = rig_client(&r);
        CHECK(t[i] && t[i]->ops->login(t[i], macs[i], nicks[i], PRODUCT) == NK_NET_OK, "player %u logs in", i);
    }
    SPIN_UNTIL(&r, stats(&r).players == 4u, 3000u);
    CHECK(stats(&r).players == 4u, "four players");
    for (unsigned i = 0u; i < 4u; i++) {
        CHECK(t[i]->ops->connect(t[i], TEST_GROUP) == NK_NET_OK, "player %u joins", i);
        SPIN_UNTIL(&r, (take(t[i], &ev[i]), count_kind(&ev[i], NK_LOBBY_CONNECT_BSSID) == 1u), 2000u);
    }
    SPIN_UNTIL(&r, (take(t[0], &ev[0]), take(t[1], &ev[1]), take(t[2], &ev[2]), take(t[3], &ev[3]),
                    count_kind(&ev[0], NK_LOBBY_CONNECT) == 3u && count_kind(&ev[1], NK_LOBBY_CONNECT) == 3u &&
                        count_kind(&ev[2], NK_LOBBY_CONNECT) == 3u && count_kind(&ev[3], NK_LOBBY_CONNECT) == 3u),
               2000u);
    uint32_t ids[4] = {0u, 0u, 0u, 0u};
    for (unsigned i = 0u; i < 4u; i++) {
        CHECK(count_kind(&ev[i], NK_LOBBY_CONNECT) == 3u, "player %u hears of three others", i);
        for (unsigned j = 0u; j < 4u; j++) {
            if (i == j) continue;
            const NkLobbyEvent *c = find_connect(&ev[i], macs[j]);
            CHECK(c && strcmp(c->nickname, nicks[j]) == 0, "player %u sees %s", i, nicks[j]);
            if (c) {
                CHECK(ids[j] == 0u || ids[j] == c->peer_id, "everyone hears one id for %s", nicks[j]);
                ids[j] = c->peer_id;
            }
        }
    }
    /* The fourth joiner hears the members newest first: Three, Two, One. */
    CHECK(ev[3].n == 4u && ev[3].ev[0].kind == NK_LOBBY_CONNECT && memcmp(ev[3].ev[0].mac, MAC_C, 6) == 0 &&
              memcmp(ev[3].ev[1].mac, MAC_B, 6) == 0 && memcmp(ev[3].ev[2].mac, MAC_A, 6) == 0,
          "the last joiner hears the members newest first");

    /* Every player sends one datagram to every other; each arrives once, from its sender. */
    int ph[4];
    for (unsigned i = 0u; i < 4u; i++) ph[i] = t[i]->ops->pdp_open(t[i], 0x5000u);
    wait_bound(&r, 4u);
    for (unsigned i = 0u; i < 4u; i++)
        for (unsigned j = 0u; j < 4u; j++) {
            if (i == j) continue;
            uint8_t msg[2] = {(uint8_t)i, (uint8_t)j};
            CHECK(t[i]->ops->pdp_send(t[i], ph[i], macs[j], 0x5000u, msg, 2u) == NK_NET_OK, "%u -> %u", i, j);
        }
    for (unsigned j = 0u; j < 4u; j++) {
        unsigned seen = 0u;
        for (unsigned k = 0u; k < 3u; k++) {
            uint8_t mac[6], buf[16];
            uint16_t port = 0u;
            uint32_t len = 0u;
            const int rc = pdp_recv_wait(&r, t[j], ph[j], mac, &port, buf, sizeof buf, &len);
            if (rc != NK_NET_OK || len != 2u || buf[1] != j || buf[0] >= 4u || buf[0] == j ||
                memcmp(mac, macs[buf[0]], 6) != 0 || port != 0x5000u)
                continue;
            seen |= 1u << buf[0];
        }
        CHECK(seen == (0xfu & ~(1u << j)), "player %u got one datagram from each other player (%x)", j, seen);
    }
    CHECK(stats(&r).pdp_delivered == 12u, "twelve datagrams delivered (%u)", stats(&r).pdp_delivered);

    /* A player of another game sees no group and reaches nobody. */
    NkAdhocTransport *other = rig_client(&r);
    Events eo;
    memset(&eo, 0, sizeof eo);
    CHECK(other && other->ops->login(other, MAC_E, "Elsewhere", OTHER_PRODUCT) == NK_NET_OK, "other game logs in");
    SPIN_UNTIL(&r, stats(&r).players == 5u, 2000u);
    CHECK(other->ops->scan(other) == NK_NET_OK, "other game scans");
    SPIN_UNTIL(&r, (take(other, &eo), count_kind(&eo, NK_LOBBY_SCAN_COMPLETE) == 1u), 2000u);
    CHECK(eo.n == 1u && eo.ev[0].kind == NK_LOBBY_SCAN_COMPLETE, "another game's scan lists no group");
    const int po = other->ops->pdp_open(other, 0x5000u);
    wait_bound(&r, 5u);
    const uint32_t missed = stats(&r).pdp_no_receiver;
    CHECK(other->ops->pdp_send(other, po, MAC_A, 0x5000u, "x", 1u) == NK_NET_OK, "other game sends");
    SPIN_UNTIL(&r, stats(&r).pdp_no_receiver == missed + 1u, 2000u);
    CHECK(stats(&r).pdp_no_receiver == missed + 1u && stats(&r).pdp_delivered == 12u,
          "a datagram to a player of another game is not delivered");

    /* Four leaves the group, Three logs out: the rest hear each by its id. */
    for (unsigned i = 0u; i < 4u; i++) ev[i].n = 0u;
    CHECK(t[3]->ops->disconnect(t[3]) == NK_NET_OK, "Four leaves");
    SPIN_UNTIL(&r, (take(t[0], &ev[0]), take(t[1], &ev[1]), take(t[2], &ev[2]),
                    has_disconnect(&ev[0], ids[3]) && has_disconnect(&ev[1], ids[3]) &&
                        has_disconnect(&ev[2], ids[3])),
               2000u);
    for (unsigned i = 0u; i < 3u; i++) CHECK(has_disconnect(&ev[i], ids[3]), "player %u hears Four left", i);
    t[2]->ops->logout(t[2]);
    SPIN_UNTIL(&r, (take(t[0], &ev[0]), take(t[1], &ev[1]), take(t[3], &ev[3]),
                    has_disconnect(&ev[0], ids[2]) && has_disconnect(&ev[1], ids[2])),
               2000u);
    CHECK(has_disconnect(&ev[0], ids[2]) && has_disconnect(&ev[1], ids[2]), "One and Two hear Three logged out");
    CHECK(!has_disconnect(&ev[3], ids[2]), "Four, out of the group, hears nothing");
    rig_stop(&r);
}

/* ---- the room tag ------------------------------------------------------------------------- */

/* One client's join of TEST_GROUP, and its answer: the CONNECT_BSSID event, or NULL. */
static const NkLobbyEvent *join_answer(Rig *r, NkAdhocTransport *t, Events *e) {
    e->n = 0u;
    CHECK(t->ops->connect(t, TEST_GROUP) == NK_NET_OK, "the join is sent");
    SPIN_UNTIL(r, (take(t, e), count_kind(e, NK_LOBBY_CONNECT_BSSID) == 1u), 2000u);
    return e->n && e->ev[e->n - 1u].kind == NK_LOBBY_CONNECT_BSSID ? &e->ev[e->n - 1u] : NULL;
}

/* Who sees whom in a Local play room (#4952): the members of a room hear nothing of a joiner whose game has
 * another build, nor of its leave; the joiner sees those who match and learns why the others are hidden;
 * one with no tag (a PSP, PPSSPP, an older Nakagawa) sees everybody. */
static void test_room_hides_who_does_not_match(void) {
    static const NkRoomTag ours = {{1, 1, 1, 1, 1, 1, 1, 1}};
    static const NkRoomTag newer = {{2, 2, 2, 2, 2, 2, 2, 2}};
    const uint8_t *const macs[5] = {MAC_A, MAC_B, MAC_C, MAC_D, MAC_E};
    static const char *const nicks[5] = {"PlayerA", "PlayerB", "PlayerC", "PlayerD", "PlayerE"};
    /* In the order they join. `only_tagged` is "Play with PSP and PPSSPP players" off; `sees` has a bit
     * for each player seen, by both sides unless it is in `silent` (seen, and answers nobody). */
    static const struct {
        const char *what;
        struct { const NkRoomTag *tag; bool only_tagged; unsigned sees; NkRoomMismatch why; } p[5];
        unsigned silent[5];
        const char *log;
    } cases[] = {
        {"two builds and a PSP", {{NULL, false, 0x1eu, NK_ROOM_MATCH}, {&ours, false, 0x11u, NK_ROOM_MATCH},
                                  {&newer, false, 0x09u, NK_ROOM_OTHER_BUILD}, {&newer, false, 0x05u, NK_ROOM_OTHER_BUILD},
                                  {&ours, false, 0x03u, NK_ROOM_OTHER_BUILD}}, {0u}, "different Nakagawa builds"},
        {"the switch off", {{&ours, true, 0x18u, NK_ROOM_MATCH}, {NULL, false, 0x10u, NK_ROOM_MATCH},
                            {&newer, true, 0u, NK_ROOM_TAGGED_ONLY}, {&ours, true, 0x11u, NK_ROOM_OTHER_BUILD},
                            {&ours, false, 0x0bu, NK_ROOM_OTHER_BUILD}}, {0u, 0x0du, 0u, 0u, 0u}, NULL},
    };
    for (size_t c = 0u; c < sizeof cases / sizeof cases[0]; c++) {
        const char *const what = cases[c].what;
        Rig r;
        if (!rig_start(&r, NULL)) return;
        NkAdhocTransport *t[5];
        Events ev[5];
        int pdp[5];
        for (unsigned i = 0u; i < 5u; i++) {
            t[i] = rig_client(&r);
            nk_relay_client_set_room_tag(r.c[i], cases[c].p[i].tag, true, !cases[c].p[i].only_tagged);
            CHECK(t[i] && t[i]->ops->login(t[i], macs[i], nicks[i], PRODUCT) == NK_NET_OK, "%s: %s logs in", what, nicks[i]);
            pdp[i] = t[i]->ops->pdp_open(t[i], 0x500u);
        }
        SPIN_UNTIL(&r, stats(&r).players == 5u && stats(&r).data_conns == 5u, 3000u);
        rig_spin(&r, 30u);
        for (unsigned i = 0u; i < 5u; i++) {
            const NkLobbyEvent *a = join_answer(&r, t[i], &ev[i]);
            const NkRoomMismatch want = cases[c].p[i].why;
            CHECK(a && a->bssid[0] == 0x02u && a->hidden == want, "%s: %s joins, and reads reason %d (%d)", what,
                  nicks[i], (int)want, a ? (int)a->hidden : -1);
        }
        for (int step = 0; step < 50; step++) {
            rig_spin(&r, 1u);
            for (unsigned i = 0u; i < 5u; i++) take(t[i], &ev[i]);
        }
        for (unsigned i = 0u; i < 5u; i++) {
            const unsigned seen = cases[c].p[i].sees | cases[c].silent[i];
            for (unsigned o = 0u; o < 5u; o++) {
                if (o == i) continue;
                const NkLobbyEvent *e = find_connect(&ev[i], macs[o]);
                CHECK((e != NULL) == ((seen >> o & 1u) != 0u), "%s: %s %s %s", what, nicks[i],
                      seen >> o & 1u ? "hears of" : "does not hear of", nicks[o]);
                if (e) CHECK(strcmp(e->nickname, nicks[o]) == 0, "%s: by its name", what);
                /* A datagram each way, with the sender's number in it. */
                const uint8_t from = (uint8_t)o;
                (void)t[o]->ops->pdp_send(t[o], pdp[o], macs[i], 0x500u, &from, 1u);
            }
        }
        unsigned got[5] = {0u};
        for (int step = 0; step < 200; step++) {
            rig_spin(&r, 1u);
            for (unsigned i = 0u; i < 5u; i++) {
                uint8_t mac[6], from = 0xffu;
                uint16_t port;
                uint32_t len = 0u;
                if (t[i]->ops->pdp_recv(t[i], pdp[i], mac, &port, &from, 1u, &len) == NK_NET_OK && from < 5u)
                    got[i] |= 1u << from;
            }
        }
        for (unsigned i = 0u; i < 5u; i++)
            CHECK(got[i] == cases[c].p[i].sees, "%s: %s gets data from 0x%02x alone (0x%02x)", what, nicks[i],
                  cases[c].p[i].sees, got[i]);
        CHECK(stats(&r).groups == 1u && stats(&r).players == 5u && (!cases[c].log || log_has(cases[c].log)),
              "%s: one room, nobody closed, and the host's log says why", what);

        /* Each one's leave is heard by those who heard of it. */
        for (unsigned gone = 0u; gone < 5u; gone++) {
            for (unsigned i = 0u; i < 5u; i++) ev[i].n = 0u;
            CHECK(t[gone]->ops->disconnect(t[gone]) == NK_NET_OK, "%s: %s leaves", what, nicks[gone]);
            for (int step = 0; step < 50; step++) {
                rig_spin(&r, 1u);
                for (unsigned i = 0u; i < 5u; i++) take(t[i], &ev[i]);
            }
            for (unsigned i = gone + 1u; i < 5u; i++) {
                const unsigned seen = cases[c].p[i].sees | cases[c].silent[i];
                CHECK(ev[i].n == (seen >> gone & 1u), "%s: %s %s it", what, nicks[i],
                      seen >> gone & 1u ? "hears" : "does not hear");
            }
        }
        CHECK(stats(&r).groups == 0u && stats(&r).closed_wrong_state == 0u, "%s: the room is empty", what);
        rig_stop(&r);
    }
}

/* The members hear nothing of a hidden player on the wire either: the host itself keeps quiet. The member
 * here is a bare socket, with no client that could hide anybody. */
static void test_host_keeps_quiet_to_the_members(void) {
    static const NkRoomTag ours = {{1, 1, 1, 1, 1, 1, 1, 1}}, newer = {{2, 2, 2, 2, 2, 2, 2, 2}};
    for (int same = 0; same < 2; same++) {
        Rig r;
        if (!rig_start(&r, NULL)) return;
        Raw member;
        uint8_t login[NK_LOBBY_LOGIN_SIZE], join[NK_LOBBY_CONNECT_SIZE];
        raw_open(&member, nk_lan_host_lobby_port(r.h), 0u, 0);
        CHECK(nk_lobby_login(login, MAC_A, "Member", PRODUCT) == sizeof login &&
                  nk_lobby_connect(join, TEST_GROUP) == sizeof join, "the member's packets");
        nk_room_tag_put(login + 1u + NK_RELAY_MAC_LEN, &ours);
        CHECK(raw_send(&r, &member, login, sizeof login) && raw_send(&r, &member, join, sizeof join), "it asks for the room");
        SPIN_UNTIL(&r, raw_has(&member, NK_LOBBY_S2C_CONNECT_BSSID_SIZE), 3000u);
        CHECK(member.in_len == NK_LOBBY_S2C_CONNECT_BSSID_SIZE && member.in[0] == NK_LOBBY_CONNECT_BSSID, "and has it");
        raw_consume(&member, member.in_len);

        NkAdhocTransport *other = rig_client(&r);
        Events eo;
        nk_relay_client_set_room_tag(r.c[0], same ? &ours : &newer, true, true);
        CHECK(other->ops->login(other, MAC_B, "Other", PRODUCT) == NK_NET_OK, "another player logs in");
        SPIN_UNTIL(&r, stats(&r).players == 2u, 3000u);
        const NkLobbyEvent *a = join_answer(&r, other, &eo);
        CHECK(a && a->hidden == (same ? NK_ROOM_MATCH : NK_ROOM_OTHER_BUILD) && eo.n == (same ? 2u : 1u), "and joins");
        other->ops->disconnect(other);
        rig_spin(&r, 50u);
        raw_poll(&member);
        CHECK(member.in_len == (same ? (size_t)NK_LOBBY_S2C_CONNECT_SIZE + NK_LOBBY_S2C_DISCONNECT_SIZE : 0u) &&
                  !member.closed && stats(&r).joins_hidden == (same ? 0u : 1u),
              "the member hears of one with its own build coming and going, and nothing of the other (%u bytes)",
              (unsigned)member.in_len);
        raw_close(&member);
        rig_stop(&r);
    }
}

static void backlog_send(Raw *x, const uint8_t *data, size_t size, size_t *sent);

/* Sends one datagram each way between two data connections and says how many arrived. */
static unsigned pdp_both_ways(Rig *r, Raw *pa, Raw *pb, const char *tag) {
    const NkLanHostStats before = stats(r);
    raw_consume(pa, pa->in_len);
    raw_consume(pb, pb->in_len);
    (void)raw_pdp_send(r, pb, MAC_A, 0x5000u, tag, 4u);
    (void)raw_pdp_send(r, pa, MAC_B, 0x5000u, tag, 4u);
    SPIN_UNTIL(r, stats(r).pdp_delivered + stats(r).pdp_no_receiver ==
                      before.pdp_delivered + before.pdp_no_receiver + 2u, 2000u);
    rig_spin(r, 20u);
    return (raw_has(pa, NK_RELAY_PDP_HEADER_SIZE + 4u) ? 1u : 0u) + (raw_has(pb, NK_RELAY_PDP_HEADER_SIZE + 4u) ? 1u : 0u);
}

/* The edge of a room on the host (review of 27 December, finding 2): a player who has left a room, or
 * moved to another, neither reaches its members nor is reached by them, with a datagram or a new stream.
 * What it sent before the host read its leave still arrives, and a socket made before the room is joined
 * works in it. The players are bare sockets: no client of this project stands between them and the host.
 * MUTANT: play_together without the group -- "out of the room" and "in another room" deliver 2. */
static void test_left_the_room(bool new_socket) {
    static const uint8_t OTHER_ROOM[8] = {'R', 'O', 'O', 'M', '2', 0, 0, 0};
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, pa, pb, la, cb = {.fd = T_INV}, cb2 = {.fd = T_INV};
    uint8_t join[NK_LOBBY_CONNECT_SIZE], other[NK_LOBBY_CONNECT_SIZE];
    const uint8_t leave = NK_LOBBY_DISCONNECT;
    (void)nk_lobby_connect(join, TEST_GROUP);
    (void)nk_lobby_connect(other, OTHER_ROOM);
    CHECK(raw_login(&r, &a, MAC_A, "Stays", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Leaves", PRODUCT, 0u),
          "left the room: both log in");
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &la, NK_RELAY_INIT_PTP_LISTEN, MAC_A, 0x6000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 3u);
    CHECK(raw_send(&r, &a, join, sizeof join) && raw_send(&r, &b, join, sizeof join), "left the room: both ask for the room");
    SPIN_UNTIL(&r, raw_has(&a, NK_LOBBY_S2C_CONNECT_BSSID_SIZE + NK_LOBBY_S2C_CONNECT_SIZE), 2000u);
    CHECK(stats(&r).groups == 1u && pdp_both_ways(&r, &pa, &pb, "in..") == 2u,
          "left the room: sockets made before the room was joined work in it");

    /* The opening packet can be waiting in the same pump as the datagram and the leave. */
    Raw last;
    if (new_socket) raw_data(&r, &last, NK_RELAY_INIT_PDP, MAC_B, 0x5100u, NULL, 0u, 0u, 0);
    raw_consume(&a, a.in_len);
    raw_consume(&pa, pa.in_len);
    CHECK(raw_pdp_send(&r, new_socket ? &last : &pb, MAC_A, 0x5000u, "bye!", 4u) &&
              raw_send(&r, &b, &leave, 1u), "left the room: B says bye and leaves");
    test_sleep_ms(20u);
    SPIN_UNTIL(&r, raw_has(&a, NK_LOBBY_S2C_DISCONNECT_SIZE), 2000u);
    CHECK(raw_has(&pa, NK_RELAY_PDP_HEADER_SIZE + 4u) && memcmp(pa.in + NK_RELAY_PDP_HEADER_SIZE, "bye!", 4) == 0,
          "left the room: what B sent before it left still arrives (%u bytes)", (unsigned)pa.in_len);
    CHECK(a.in_len == NK_LOBBY_S2C_DISCONNECT_SIZE && a.in[0] == NK_LOBBY_DISCONNECT, "left the room: A hears the leave");

    if (new_socket) raw_close(&last);
    unsigned got = pdp_both_ways(&r, &pa, &pb, "out.");
    CHECK(got == 0u, "left the room: out of the room nothing passes either way (%u datagrams did)", got);

    /* The same with more than the host reads at once (64 KiB): B is back in the room, sends eight of the
     * largest datagrams and leaves, all before the host's next turn. MUTANT: data_before_leave reads once. */
    {
        static uint8_t big[NK_RELAY_PDP_MAX];
        const size_t all = 8u * (NK_RELAY_PDP_HEADER_SIZE + sizeof big);
        CHECK(raw_send(&r, &b, join, sizeof join), "left the room: B is back for a moment");
        SPIN_UNTIL(&r, raw_has(&a, NK_LOBBY_S2C_DISCONNECT_SIZE + NK_LOBBY_S2C_CONNECT_SIZE), 2000u);
        raw_consume(&a, a.in_len);
        raw_poll(&pa);
        const size_t before = pa.in_total;
        bool sent = true;
        for (unsigned i = 0u; i < 8u; i++) {
            big[0] = (uint8_t)i;
            uint8_t hdr[NK_RELAY_PDP_HEADER_SIZE];
            (void)nk_relay_pdp_header(hdr, MAC_A, 0x5000u, (uint32_t)sizeof big);
            size_t done = 0u;
            backlog_send(&pb, hdr, sizeof hdr, &done);
            sent = sent && done == sizeof hdr;
            done = 0u;
            backlog_send(&pb, big, sizeof big, &done);
            sent = sent && done == sizeof big;
        }
        sent = sent && raw_send(&r, &b, &leave, 1u);
        test_sleep_ms(20u);
        SPIN_UNTIL(&r, (raw_poll(&pa), raw_consume(&pa, pa.in_len), pa.in_total - before >= all) ||
                           raw_has(&a, NK_LOBBY_S2C_DISCONNECT_SIZE), 3000u);
        rig_spin(&r, 30u);
        raw_poll(&pa);
        CHECK(sent && pa.in_total - before == all,
              "left the room: all of 82 KiB that B sent before it left arrives (%u of %u bytes)",
              (unsigned)(pa.in_total - before), (unsigned)all);
        raw_consume(&pa, pa.in_len);
        SPIN_UNTIL(&r, raw_has(&a, NK_LOBBY_S2C_DISCONNECT_SIZE), 2000u);
        raw_consume(&a, a.in_len);
    }
    CHECK(raw_send(&r, &b, other, sizeof other), "left the room: B asks for another room");
    SPIN_UNTIL(&r, stats(&r).groups == 2u, 2000u);
    got = pdp_both_ways(&r, &pa, &pb, "far.");
    CHECK(stats(&r).groups == 2u && got == 0u, "left the room: in another room nothing passes either way (%u did)", got);

    /* A new stream from the other room finds no listener. */
    const uint32_t refused = stats(&r).ptp_refused;
    raw_data(&r, &cb, NK_RELAY_INIT_PTP_CONNECT, MAC_B, 0x6001u, MAC_A, 0x6000u, 0u, 0);
    SPIN_UNTIL(&r, raw_closed(&cb), 2000u);
    CHECK(raw_closed(&cb) && stats(&r).ptp_refused == refused + 1u && !raw_has(&la, 1u),
          "left the room: a stream connect from another room is refused, and the listener hears nothing");

    /* Back in the room everything passes again. */
    CHECK(raw_send(&r, &b, &leave, 1u) && raw_send(&r, &b, join, sizeof join), "left the room: B comes back");
    SPIN_UNTIL(&r, stats(&r).groups == 1u && raw_has(&a, NK_LOBBY_S2C_CONNECT_SIZE), 2000u);
    got = pdp_both_ways(&r, &pa, &pb, "back");
    raw_data(&r, &cb2, NK_RELAY_INIT_PTP_CONNECT, MAC_B, 0x6002u, MAC_A, 0x6000u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&la, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    CHECK(got == 2u && la.in_len == NK_RELAY_PTP_CONNECT_SIZE && memcmp(la.in, MAC_B, 6) == 0 && !raw_closed(&cb2),
          "left the room: back in it, datagrams pass (%u) and a stream connect reaches the listener", got);
    CHECK(stats(&r).closed_bad_packet == 0u && stats(&r).closed_wrong_state == 0u, "left the room: nobody broke a rule");
    raw_close(&cb2);
    raw_close(&cb);
    raw_close(&la);
    raw_close(&pb);
    raw_close(&pa);
    raw_close(&b);
    raw_close(&a);
    rig_stop(&r);
}

/* ---- timeouts ------------------------------------------------------------------------------ */

static void test_idle_timeout_and_stalled_host(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.idle_ms = 600u;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a, b;
    CHECK(raw_login(&r, &a, MAC_A, "Quiet", PRODUCT, 0u), "a raw player logs in");
    CHECK(raw_login(&r, &b, MAC_B, "Chatty", PRODUCT, 0u), "a second raw player logs in");
    uint8_t join[NK_LOBBY_CONNECT_SIZE], ping = NK_LOBBY_PING;
    (void)nk_lobby_connect(join, TEST_GROUP);
    (void)raw_send(&r, &a, join, sizeof join);
    SPIN_UNTIL(&r, raw_has(&a, NK_LOBBY_S2C_CONNECT_BSSID_SIZE), 2000u);
    (void)raw_send(&r, &b, join, sizeof join);
    SPIN_UNTIL(&r, raw_has(&b, NK_LOBBY_S2C_CONNECT_SIZE + NK_LOBBY_S2C_CONNECT_BSSID_SIZE), 2000u);
    CHECK(b.in_len == NK_LOBBY_S2C_CONNECT_SIZE + NK_LOBBY_S2C_CONNECT_BSSID_SIZE && b.in[0] == NK_LOBBY_CONNECT,
          "B hears A in the group");
    const uint32_t id_a = (uint32_t)b.in[135] | ((uint32_t)b.in[136] << 8) | ((uint32_t)b.in[137] << 16) |
                          ((uint32_t)b.in[138] << 24);
    raw_consume(&b, b.in_len);

    /* The host itself stalls for longer than the idle limit: nobody is logged out for it. */
    test_sleep_ms(1500u);
    nk_lan_host_pump(r.h);
    CHECK(stats(&r).players == 2u && stats(&r).closed_idle == 0u,
          "a stalled host does not count its own stall as its players' silence");

    /* Then A stays silent while B pings: A is logged out and B hears it. */
    const uint64_t end = test_now_ms() + 3000u;
    while (test_now_ms() < end && stats(&r).closed_idle == 0u) {
        (void)raw_send(&r, &b, &ping, 1u);
        rig_spin(&r, 50u);
    }
    CHECK(stats(&r).closed_idle == 1u && stats(&r).players == 1u, "the silent player is logged out");
    SPIN_UNTIL(&r, raw_has(&b, NK_LOBBY_S2C_DISCONNECT_SIZE), 1000u);
    CHECK(b.in_len >= NK_LOBBY_S2C_DISCONNECT_SIZE && b.in[0] == NK_LOBBY_DISCONNECT &&
              ((uint32_t)b.in[1] | ((uint32_t)b.in[2] << 8) | ((uint32_t)b.in[3] << 16) |
               ((uint32_t)b.in[4] << 24)) == id_a,
          "the group hears the silent player leave");
    SPIN_UNTIL(&r, raw_closed(&a), 2000u);
    CHECK(raw_closed(&a), "the silent player's connection is closed");
    CHECK(log_has("silent for too long"), "the host logs the idle timeout by name");
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* Port 0x5000 of B sends datagram `n` of a run to port 0x5000 of A: the number, low byte first. */
enum { BACKLOG_FRAME = NK_RELAY_PDP_HEADER_SIZE + 2 };
static void backlog_build(uint8_t *out, unsigned count) {
    for (unsigned i = 0u; i < count; i++) {
        uint8_t *f = out + i * BACKLOG_FRAME;
        (void)nk_relay_pdp_header(f, MAC_A, 0x5000u, 2u);
        f[BACKLOG_FRAME - 2] = (uint8_t)i;
        f[BACKLOG_FRAME - 1] = (uint8_t)(i >> 8);
    }
}

/* Sends what the socket takes now, without pumping the host. */
static void backlog_send(Raw *x, const uint8_t *data, size_t size, size_t *sent) {
    while (*sent < size) {
#ifdef _WIN32
        const int n = send(x->fd, (const char *)data + *sent, (int)(size - *sent), TSND);
#else
        const ssize_t n = send(x->fd, data + *sent, size - *sent, TSND);
#endif
        if (n <= 0) return;
        *sent += (size_t)n;
    }
}

/* The hosting game is paused for three minutes while B goes on sending 60 datagrams a second. What
 * piled up reaches the host at once, over the limits in datagrams (4096 a second) and in bytes (64 KiB
 * here); it is read over the next seconds, and B stays connected (#5664). So does its lobby connection, with more PINGs than the lobby
 * takes in a second (256). With opened_in_pause, B opens its socket during the pause too. */
static void test_backlog_after_a_pause(bool opened_in_pause) {
    enum { PAUSE_S = 180, COUNT = 60 * PAUSE_S };
    const char *what = opened_in_pause ? "a socket opened in the host's pause" : "a socket open before the host's pause";
    static uint8_t backlog[COUNT * BACKLOG_FRAME];
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.data_bytes_per_s = 64u * 1024u;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, pa = {.fd = T_INV}, pb = {.fd = T_INV};
    Rig r;
    if (!rig_start(&r, &lim)) return;
    CHECK(raw_login(&r, &a, MAC_A, "Host", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Joiner", PRODUCT, 0u),
          "%s: both log in", what);
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    /* A datagram A sends to its own socket comes back once that socket is A's. */
    CHECK(raw_pdp_send(&r, &pa, MAC_A, 0x5000u, "a", 1u), "%s: A sends to itself", what);
    SPIN_UNTIL(&r, raw_has(&pa, NK_RELAY_PDP_HEADER_SIZE + 1u), 2000u);
    raw_consume(&pa, pa.in_len);
    if (!opened_in_pause) {
        raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
        CHECK(raw_pdp_send(&r, &pb, MAC_A, 0x5000u, "b", 1u), "%s: B sends before the pause", what);
        SPIN_UNTIL(&r, raw_has(&pa, NK_RELAY_PDP_HEADER_SIZE + 1u), 2000u);
        raw_consume(&pa, pa.in_len);
    }

    /* The pause: nothing pumps the host. */
    const NkLanHostStats before = stats(&r);
    uint8_t pings[600];
    memset(pings, NK_LOBBY_PING, sizeof pings);
    (void)raw_send(&r, &b, pings, sizeof pings);
    if (opened_in_pause) raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    backlog_build(backlog, COUNT);
    size_t sent = 0u;
    backlog_send(&pb, backlog, sizeof backlog, &sent);
    nk_lan_host_pause_for_test(r.h, PAUSE_S * 1000u);

    /* The host resumes. What the system could not hold follows as the host reads; A reads too. */
    uint32_t handled = 0u;
    const uint64_t end = test_now_ms() + 20000u;
    while (handled < COUNT && !raw_closed(&pb) && test_now_ms() < end) {
        nk_lan_host_pump(r.h);
        backlog_send(&pb, backlog, sizeof backlog, &sent);
        raw_poll(&pa);
        raw_consume(&pa, pa.in_len);
        const NkLanHostStats now = stats(&r);
        handled = now.pdp_delivered + now.pdp_dropped_full + now.pdp_no_receiver -
                  (before.pdp_delivered + before.pdp_dropped_full + before.pdp_no_receiver);
    }
    CHECK(handled == COUNT, "%s: the host takes all %u datagrams (%u)", what, (unsigned)COUNT, (unsigned)handled);
    CHECK(stats(&r).closed_flood == 0u && !raw_closed(&pb), "%s: B is not cut off as a flood", what);
    CHECK(stats(&r).players == 2u && !raw_closed(&b), "%s: B stays in the room", what);

    /* And B's socket still works. */
    const uint32_t delivered = stats(&r).pdp_delivered;
    CHECK(raw_pdp_send(&r, &pb, MAC_A, 0x5000u, "z", 1u), "%s: B sends again", what);
    SPIN_UNTIL(&r, stats(&r).pdp_delivered > delivered, 2000u);
    CHECK(stats(&r).pdp_delivered == delivered + 1u, "%s: and reaches A", what);
    raw_close(&pb);
    raw_close(&pa);
    raw_close(&b);
    raw_close(&a);
    rig_stop(&r);
}

/* A full room opens its sockets during the host's pause: more than one pump accepts (16). The one
 * accepted last sends all it had, too (#5664). */
static void test_many_sockets_opened_in_a_pause(void) {
    enum { PLAYERS = 3, PER_PLAYER = 6, SOCKETS = PLAYERS * PER_PLAYER, COUNT = 10800 };
    static uint8_t backlog[COUNT * BACKLOG_FRAME];
    static const uint8_t *const macs[PLAYERS] = {MAC_B, MAC_C, MAC_D};
    static Raw lobby[PLAYERS], data[SOCKETS];
    Rig r;
    if (!rig_start(&r, NULL)) return;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    for (unsigned i = 0u; i < PLAYERS; i++)
        CHECK(raw_login(&r, &lobby[i], macs[i], "Joiner", PRODUCT, LOOPBACK_IP + 1u + i),
              "sockets opened in a pause: player %u logs in", i);
    backlog_build(backlog, COUNT);
    size_t sent = 0u;
    for (unsigned i = 0u; i < SOCKETS; i++) {
        const unsigned p = i % PLAYERS;
        raw_data(&r, &data[i], NK_RELAY_INIT_PDP, macs[p], (uint16_t)(0x5000u + i), NULL, 0u,
                 LOOPBACK_IP + 1u + p, 0);
    }
    backlog_send(&data[SOCKETS - 1], backlog, sizeof backlog, &sent);
    CHECK(stats(&r).data_conns == 0u, "sockets opened in a pause: the host has read nothing yet");
    nk_lan_host_pause_for_test(r.h, 180000u);
    const uint64_t end = test_now_ms() + 20000u;
    while (stats(&r).pdp_no_receiver < COUNT && !raw_closed(&data[SOCKETS - 1]) && test_now_ms() < end) {
        nk_lan_host_pump(r.h);
        backlog_send(&data[SOCKETS - 1], backlog, sizeof backlog, &sent);
    }
    CHECK(stats(&r).pdp_no_receiver == COUNT && stats(&r).closed_flood == 0u,
          "sockets opened in a pause: the last of %u sends all it had, no flood (%u datagrams)",
          (unsigned)SOCKETS, (unsigned)stats(&r).pdp_no_receiver);
    CHECK(stats(&r).data_conns == SOCKETS && stats(&r).players == PLAYERS,
          "sockets opened in a pause: every one is open and every player in the room");
    for (unsigned i = 0u; i < SOCKETS; i++) raw_close(&data[i]);
    for (unsigned i = 0u; i < PLAYERS; i++) raw_close(&lobby[i]);
    rig_stop(&r);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
}

/* The host keeps its ports open while its game is paused (on Android, also in the background): a
 * player who logs in then waits, however long, and is in the room when the game goes on (#5063). */
static void test_login_during_a_pause(void) {
    Raw b = {.fd = T_INV};
    Rig r;
    if (!rig_start(&r, NULL)) return;
    nk_lan_host_pump(r.h);
    raw_open(&b, nk_lan_host_lobby_port(r.h), 0u, 0);
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    (void)nk_lobby_login(login, MAC_B, "Joiner", PRODUCT);
    size_t sent = 0u;
    backlog_send(&b, login, sizeof login, &sent);
    CHECK(!b.closed && sent == sizeof login, "a paused host still takes a connection");
    nk_lan_host_pause_for_test(r.h, 180000u);
    SPIN_UNTIL(&r, stats(&r).players == 1u, 2000u);
    CHECK(stats(&r).players == 1u && stats(&r).closed_handshake == 0u && !raw_closed(&b),
          "who joined during the pause is in the room after it");
    raw_close(&b);
    rig_stop(&r);
}

/* ---- hostile lobby input ------------------------------------------------------------------- */

static bool closed_after(Rig *r, Raw *x, const void *bytes, size_t n) {
    (void)raw_send(r, x, bytes, n);
    SPIN_UNTIL(r, raw_closed(x), 2000u);
    return raw_closed(x);
}

static void test_hostile_lobby(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.handshake_ms = 400u;
    lim.lobby_packets_per_s = 40u;
    lim.flood_ms = 2500u;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    const uint16_t lp = nk_lan_host_lobby_port(r.h);
    Raw x;

    raw_open(&x, lp, 0u, 0);
    const uint8_t unknown = 0x09u;
    CHECK(closed_after(&r, &x, &unknown, 1u) && stats(&r).closed_bad_packet == 1u,
          "an opcode the protocol does not have closes the connection");
    raw_close(&x);

    raw_open(&x, lp, 0u, 0);
    uint8_t join[NK_LOBBY_CONNECT_SIZE];
    (void)nk_lobby_connect(join, TEST_GROUP);
    CHECK(closed_after(&r, &x, join, sizeof join) && stats(&r).closed_wrong_state == 1u,
          "a join before a login closes the connection");
    raw_close(&x);

    raw_open(&x, lp, 0u, 0);
    const uint8_t scan = NK_LOBBY_SCAN;
    CHECK(closed_after(&r, &x, &scan, 1u) && stats(&r).closed_wrong_state == 2u,
          "a scan before a login closes the connection");
    raw_close(&x);

    /* Bad logins: each field the host checks. */
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    struct {
        const char *what;
        int field; /* 0 product, 1 MAC, 2 nickname */
        const uint8_t *bytes;
        size_t n;
    } bad[] = {
        {"a product code with a lower-case letter", 0, (const uint8_t *)"ulus10000", 9u},
        {"a product code with a space", 0, (const uint8_t *)"ULUS 0000", 9u},
        {"the all-zero MAC", 1, (const uint8_t *)"\0\0\0\0\0\0", 6u},
        {"the all-ones MAC", 1, (const uint8_t *)"\xff\xff\xff\xff\xff\xff", 6u},
        {"a group MAC", 1, (const uint8_t *)"\x01\x10\x20\x30\x40\x09", 6u},
        {"an empty nickname", 2, (const uint8_t *)"\0", 1u},
        {"a nickname with a bell", 2, (const uint8_t *)"Ring\x07", 6u},
        {"a nickname with a newline", 2, (const uint8_t *)"Two\nLines", 10u},
        {"a nickname with DEL", 2, (const uint8_t *)"Del\x7f", 5u},
    };
    for (size_t i = 0u; i < sizeof bad / sizeof bad[0]; i++) {
        (void)nk_lobby_login(login, MAC_C, "Fine", PRODUCT);
        if (bad[i].field == 0) memcpy(login + 135, bad[i].bytes, 9u);
        if (bad[i].field == 1) memcpy(login + 1, bad[i].bytes, 6u);
        if (bad[i].field == 2) {
            memset(login + 7, 0, 128u);
            memcpy(login + 7, bad[i].bytes, bad[i].n);
        }
        raw_open(&x, lp, 0u, 0);
        const uint32_t before = stats(&r).closed_bad_login;
        CHECK(closed_after(&r, &x, login, sizeof login) && stats(&r).closed_bad_login == before + 1u &&
                  stats(&r).players == 0u,
              "a login with %s is refused", bad[i].what);
        raw_close(&x);
    }

    /* A MAC already playing is refused; the first player stays. */
    Raw a, dup;
    CHECK(raw_login(&r, &a, MAC_A, "First", PRODUCT, 0u), "a first player logs in");
    (void)nk_lobby_login(login, MAC_A, "Second", PRODUCT);
    raw_open(&dup, lp, 0u, 0);
    CHECK(closed_after(&r, &dup, login, sizeof login) && stats(&r).players == 1u && !raw_closed(&a),
          "a second login with the same MAC is refused; the first player stays");
    raw_close(&dup);
    /* So is one that differs in the first byte only: the games' runtime takes both for one player,
     * because it compares bytes 1 to 5 (#5063). */
    {
        uint8_t near_mac[6], near_login[NK_LOBBY_LOGIN_SIZE];
        memcpy(near_mac, MAC_A, sizeof near_mac);
        near_mac[0] ^= 0x04u;
        (void)nk_lobby_login(near_login, near_mac, "Third", PRODUCT);
        const uint32_t refused = stats(&r).closed_bad_login;
        raw_open(&dup, lp, 0u, 0);
        CHECK(closed_after(&r, &dup, near_login, sizeof near_login) && stats(&r).players == 1u &&
                  stats(&r).closed_bad_login == refused + 1u && !raw_closed(&a),
              "a login whose MAC differs in the first byte only is refused; the first player stays");
        raw_close(&dup);
        /* One that differs in the second byte only is another player. */
        memcpy(near_mac, MAC_A, sizeof near_mac);
        near_mac[1] ^= 0x04u;
        CHECK(raw_login(&r, &dup, near_mac, "Fourth", PRODUCT, 0u) && !raw_closed(&a),
              "a login whose MAC differs in the second byte only is accepted");
        raw_close(&dup);
        SPIN_UNTIL(&r, stats(&r).players == 1u, 2000u);
    }

    /* Wrong-state requests from a logged-in player end it, as PPSSPP's server does. */
    const uint32_t ws = stats(&r).closed_wrong_state;
    CHECK(closed_after(&r, &a, login, sizeof login) && stats(&r).closed_wrong_state == ws + 1u,
          "a second LOGIN on a logged-in connection closes it");
    raw_close(&a);
    Raw p;
    CHECK(raw_login(&r, &p, MAC_B, "Leaver", PRODUCT, 0u), "a player logs in");
    const uint8_t leave = NK_LOBBY_DISCONNECT;
    CHECK(closed_after(&r, &p, &leave, 1u) && stats(&r).closed_wrong_state == ws + 2u,
          "a leave outside a group closes the connection");
    raw_close(&p);
    CHECK(raw_login(&r, &p, MAC_B, "Joiner", PRODUCT, 0u), "a player logs in");
    (void)raw_send(&r, &p, join, sizeof join);
    SPIN_UNTIL(&r, raw_has(&p, NK_LOBBY_S2C_CONNECT_BSSID_SIZE), 2000u);
    CHECK(closed_after(&r, &p, &scan, 1u) && stats(&r).closed_wrong_state == ws + 3u,
          "a scan inside a group closes the connection");
    raw_close(&p);
    CHECK(stats(&r).groups == 0u, "the group went with its last member");
    CHECK(raw_login(&r, &p, MAC_B, "BadGroup", PRODUCT, 0u), "a player logs in");
    uint8_t bad_join[NK_LOBBY_CONNECT_SIZE] = {NK_LOBBY_CONNECT, 'A', 'B', '-', 'C', 0, 0, 0, 0};
    const uint32_t bp = stats(&r).closed_bad_packet;
    CHECK(closed_after(&r, &p, bad_join, sizeof bad_join) && stats(&r).closed_bad_packet == bp + 1u &&
              stats(&r).groups == 0u,
          "a group name with a character outside A-Z, a-z and 0-9 closes the connection");
    raw_close(&p);

    /* Truncated: half a login, then silence, is closed at the handshake limit and never parsed. */
    raw_open(&x, lp, 0u, 0);
    (void)nk_lobby_login(login, MAC_D, "Half", PRODUCT);
    const uint32_t hs = stats(&r).closed_handshake;
    (void)raw_send(&r, &x, login, 100u);
    SPIN_UNTIL(&r, raw_closed(&x), 3000u);
    CHECK(raw_closed(&x) && stats(&r).closed_handshake == hs + 1u && stats(&r).players == 0u,
          "half a login is closed at the handshake limit");
    raw_close(&x);
    raw_open(&x, lp, 0u, 0);
    (void)raw_send(&r, &x, login, 100u);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 1u, 2000u);
    rig_spin(&r, 30u);
    raw_close(&x);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 0u, 2000u);
    CHECK(stats(&r).lobby_conns == 0u && stats(&r).players == 0u, "half a login then a close leaves nothing");

    /* More lobby packets than a second's limit wait for the next second and the player stays; more
     * in every second for flood_ms is a flood.
     * MUTANT: the first packet over the limit closes the connection. */
    CHECK(raw_login(&r, &p, MAC_E, "Flooder", PRODUCT, 0u), "a player logs in");
    uint8_t pings[60];
    memset(pings, NK_LOBBY_PING, sizeof pings);
    const uint32_t fl = stats(&r).closed_flood;
    for (unsigned i = 0u; i < 2u; i++) {
        (void)raw_send(&r, &p, pings, sizeof pings);
        spin_host_ms(&r, 2500u);
        CHECK(!raw_closed(&p) && stats(&r).players == 1u && stats(&r).closed_flood == fl,
              "sixty pings at once against a limit of forty a second leave the player in");
    }
    const uint64_t flood_from = test_now_ms(), flood_end = flood_from + 15000u;
    while (!raw_closed(&p) && test_now_ms() < flood_end) {
        (void)raw_send(&r, &p, pings, sizeof pings);
        rig_spin(&r, 100u);
    }
    CHECK(raw_closed(&p) && stats(&r).closed_flood == fl + 1u && test_now_ms() - flood_from >= 1500u,
          "pings over the limit in every second close the connection after the flood limit");
    CHECK(log_has("too many packets per second"), "the host logs the flood by name");
    raw_close(&p);
    rig_stop(&r);
}

/* A lobby peer that never reads what it asked for is dropped at its queue's limit. */
static void test_slow_lobby_reader(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.lobby_packets_per_s = 1000000u;
    lim.slow_ms = 1000u; /* four pumps' worth of host clock, so a loaded machine does not trip it */
    lim.idle_ms = 60000u; /* the group makers stay silent: 400 slow rounds must not log them out */
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw makers[6];
    const char *names[6] = {"G0", "G1", "G2", "G3", "G4", "G5"};
    for (unsigned i = 0u; i < 6u; i++) {
        uint8_t mac[6] = {0x02, 0x50, 0, 0, 0, (uint8_t)(i + 1u)};
        uint8_t join[NK_LOBBY_CONNECT_SIZE];
        uint8_t group[8] = {'G', 'R', 'O', 'U', 'P', (uint8_t)('0' + i), 0, 0};
        (void)nk_lobby_connect(join, group);
        CHECK(raw_login(&r, &makers[i], mac, names[i], PRODUCT, 0u), "group maker %u logs in", i);
        (void)raw_send(&r, &makers[i], join, sizeof join);
    }
    SPIN_UNTIL(&r, stats(&r).groups == 6u, 2000u);
    /* Sixty-four scans a round, each answered with six groups (91 bytes): one round's answers fit
     * the host's queue, so only a peer that does not read can fill it. */
    uint8_t scans[64];
    memset(scans, NK_LOBBY_SCAN, sizeof scans);

    /* A peer that reads each round's answers before it asks again keeps up for 400 rounds (2.3 MB)
     * and stays. */
    const size_t answers = sizeof scans * (6u * NK_LOBBY_S2C_SCAN_SIZE + 1u);
    Raw reader;
    raw_open(&reader, nk_lan_host_lobby_port(r.h), 0u, 2048);
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    (void)nk_lobby_login(login, MAC_B, "Reads", PRODUCT);
    (void)raw_send(&r, &reader, login, sizeof login);
    SPIN_UNTIL(&r, stats(&r).players == 7u, 2000u);
    unsigned read_rounds = 0u;
    while (read_rounds < 400u && !reader.closed) {
        (void)raw_send(&r, &reader, scans, sizeof scans);
        const size_t want = (read_rounds + 1u) * answers;
        const uint64_t round_end = test_now_ms() + 2000u;
        while (reader.in_total < want && !reader.closed && test_now_ms() < round_end) {
            nk_lan_host_pump(r.h);
            raw_poll(&reader);
            raw_consume(&reader, reader.in_len);
        }
        if (reader.in_total != want) break;
        read_rounds++;
    }
    CHECK(read_rounds == 400u && !raw_closed(&reader) && stats(&r).closed_slow == 0u,
          "a lobby peer that reads its answers stays (%u rounds, %u bytes read)", read_rounds,
          (unsigned)reader.in_total);
    raw_close(&reader);
    SPIN_UNTIL(&r, stats(&r).players == 6u, 2000u);

    Raw slow;
    raw_open(&slow, nk_lan_host_lobby_port(r.h), 0u, 2048);
    (void)nk_lobby_login(login, MAC_A, "NeverReads", PRODUCT);
    (void)raw_send(&r, &slow, login, sizeof login);
    SPIN_UNTIL(&r, stats(&r).players == 7u, 2000u);
    const uint64_t end = test_now_ms() + 20000u;
    unsigned rounds = 0u;
    while (stats(&r).closed_slow == 0u && test_now_ms() < end) {
        /* Never read: only send. A send the host refuses means it closed the connection. */
#ifdef _WIN32
        (void)send(slow.fd, (const char *)scans, (int)sizeof scans, TSND);
#else
        (void)send(slow.fd, scans, sizeof scans, TSND);
#endif
        nk_lan_host_pump(r.h);
        if (++rounds % 64u == 0u) test_sleep_ms(1u);
    }
    CHECK(stats(&r).closed_slow == 1u, "a lobby peer that never reads is disconnected (after %u rounds)", rounds);
    CHECK(stats(&r).players == 6u, "the other players stay");
    for (unsigned i = 0u; i < 6u; i++) raw_close(&makers[i]);
    raw_close(&slow);
    rig_stop(&r);
}

/* ---- hostile data relay input -------------------------------------------------------------- */

static void test_hostile_data(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.handshake_ms = 400u;
    lim.ptp_accept_ms = 400u;
    lim.data_frames_per_s = 50u;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    const uint16_t dp = nk_lan_host_data_port(r.h);
    Raw a, b;
    CHECK(raw_login(&r, &a, MAC_A, "DataA", PRODUCT, 0u), "player A");
    CHECK(raw_login(&r, &b, MAC_B, "DataB", PRODUCT, 0u), "player B");
    Raw x;

    /* Opening packets the host refuses. */
    uint8_t init[NK_RELAY_INIT_SIZE];
    (void)nk_relay_init(init, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u);
    init[0] = 4u; /* PDP over ENet/UDP: not served */
    raw_open(&x, dp, 0u, 0);
    CHECK(closed_after(&r, &x, init, sizeof init) && stats(&r).closed_bad_packet == 1u,
          "an opening packet of type 4 is refused");
    raw_close(&x);
    init[0] = 0x77u;
    raw_open(&x, dp, 0u, 0);
    CHECK(closed_after(&r, &x, init, sizeof init) && stats(&r).closed_bad_packet == 2u,
          "an unknown opening type is refused");
    raw_close(&x);
    (void)nk_relay_init(init, NK_RELAY_INIT_PDP, MAC_A, 0u, NULL, 0u);
    raw_open(&x, dp, 0u, 0);
    CHECK(closed_after(&r, &x, init, sizeof init) && stats(&r).closed_bad_packet == 3u,
          "port 0 is refused");
    raw_close(&x);
    static const uint8_t zero_mac[6] = {0, 0, 0, 0, 0, 0};
    (void)nk_relay_init(init, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x5000u, zero_mac, 0x6000u);
    raw_open(&x, dp, 0u, 0);
    CHECK(closed_after(&r, &x, init, sizeof init) && stats(&r).closed_bad_packet == 4u,
          "a connect to the all-zero MAC is refused");
    raw_close(&x);

    /* Truncated opening, then silence: the handshake limit. A MAC nobody logged in: the same. */
    raw_open(&x, dp, 0u, 0);
    (void)raw_send(&r, &x, init, 10u);
    SPIN_UNTIL(&r, raw_closed(&x), 3000u);
    CHECK(raw_closed(&x) && stats(&r).closed_handshake == 1u, "half an opening packet times out");
    raw_close(&x);
    raw_data(&r, &x, NK_RELAY_INIT_PDP, MAC_E, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, raw_closed(&x), 3000u);
    CHECK(raw_closed(&x) && stats(&r).closed_handshake == 2u, "a socket for a MAC nobody logged in times out");
    raw_close(&x);

    /* B's PDP socket, and a stranger at another (loopback) address claiming A's MAC. */
    Raw pb, spoof;
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &spoof, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0x7f000002u, 0);
    wait_bound(&r, 1u);
    (void)raw_pdp_send(&r, &spoof, MAC_B, 0x5000u, "stolen", 6u);
    SPIN_UNTIL(&r, raw_closed(&spoof), 3000u);
    raw_poll(&pb);
    CHECK(raw_closed(&spoof) && stats(&r).closed_handshake == 3u && pb.in_total == 0u &&
              stats(&r).pdp_delivered == 0u,
          "a MAC claimed from another address never binds and delivers nothing");
    raw_close(&spoof);

    /* A's real PDP socket: one datagram reaches B; an oversized header ends A's socket. */
    Raw pa;
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    CHECK(raw_pdp_send(&r, &pa, MAC_B, 0x5000u, "hello", 5u), "A sends");
    SPIN_UNTIL(&r, raw_has(&pb, NK_RELAY_PDP_HEADER_SIZE + 5u), 2000u);
    uint8_t mac[6];
    uint16_t port = 0u;
    uint32_t size = 0u;
    CHECK(pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 5u && nk_relay_parse_pdp_header(pb.in, mac, &port, &size) &&
              memcmp(mac, MAC_A, 6) == 0 && port == 0x5000u && size == 5u &&
              memcmp(pb.in + NK_RELAY_PDP_HEADER_SIZE, "hello", 5) == 0,
          "B gets A's datagram, named as A's");
    raw_consume(&pb, pb.in_len);
    uint8_t huge[NK_RELAY_PDP_HEADER_SIZE];
    (void)nk_relay_pdp_header(huge, MAC_B, 0x5000u, 0u);
    huge[10] = 0x01u; /* size 10241 */
    huge[11] = 0x28u;
    const uint32_t bp = stats(&r).closed_bad_packet;
    CHECK(closed_after(&r, &pa, huge, sizeof huge) && stats(&r).closed_bad_packet == bp + 1u,
          "a PDP length over 10240 closes the socket");
    raw_close(&pa);

    /* A truncated datagram, then a close: nothing reaches B. */
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    uint8_t part[NK_RELAY_PDP_HEADER_SIZE + 3];
    (void)nk_relay_pdp_header(part, MAC_B, 0x5000u, 100u);
    memcpy(part + NK_RELAY_PDP_HEADER_SIZE, "abc", 3);
    (void)raw_send(&r, &pa, part, sizeof part);
    raw_close(&pa);
    wait_bound(&r, 1u);
    raw_poll(&pb);
    CHECK(pb.in_len == 0u && stats(&r).pdp_delivered == 1u, "a datagram cut short is never delivered");

    /* More datagrams at once than a second's limit, as after a pause: the rest waits for the next
     * second, all of them arrive, and nobody is closed.
     * MUTANT: the first datagram over the limit closes the sender. */
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    uint8_t burst[60 * (NK_RELAY_PDP_HEADER_SIZE + 1u)];
    for (unsigned i = 0u; i < 60u; i++) {
        (void)nk_relay_pdp_header(burst + i * (NK_RELAY_PDP_HEADER_SIZE + 1u), MAC_B, 0x5000u, 1u);
        burst[i * (NK_RELAY_PDP_HEADER_SIZE + 1u) + NK_RELAY_PDP_HEADER_SIZE] = (uint8_t)i;
    }
    const uint32_t had = stats(&r).pdp_delivered;
    (void)raw_send(&r, &pa, burst, sizeof burst);
    SPIN_UNTIL(&r, stats(&r).pdp_delivered - had >= 60u, 5000u);
    CHECK(stats(&r).pdp_delivered - had == 60u && stats(&r).closed_flood == 0u && !raw_closed(&pa) &&
              !raw_closed(&pb),
          "sixty datagrams at once against a limit of fifty a second all arrive (%u did)",
          (unsigned)(stats(&r).pdp_delivered - had));
    raw_close(&pa);
    wait_bound(&r, 1u); /* or A's closed socket still counts below, and stands for B's listener */

    /* PTP: a connect with no listener is refused; one nobody accepts times out; a listener that
     * sends is closed; an oversized block ends both ends of a stream. */
    raw_data(&r, &x, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4001u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(&r, raw_closed(&x), 2000u);
    CHECK(raw_closed(&x) && stats(&r).ptp_refused == 1u, "a connect with no listener is refused");
    raw_close(&x);
    Raw lb;
    raw_data(&r, &lb, NK_RELAY_INIT_PTP_LISTEN, MAC_B, 0x3000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    raw_data(&r, &x, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4001u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&lb, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    CHECK(lb.in_len == NK_RELAY_PTP_CONNECT_SIZE && memcmp(lb.in, MAC_A, 6) == 0 &&
              lb.in[8] == 0x01u && lb.in[9] == 0x40u,
          "the listener hears the connector's MAC and port");
    raw_consume(&lb, lb.in_len);
    SPIN_UNTIL(&r, raw_closed(&x), 3000u);
    CHECK(raw_closed(&x) && stats(&r).ptp_unanswered == 1u, "a connect nobody accepts times out");
    raw_close(&x);

    Raw ca, ab;
    raw_data(&r, &ca, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4002u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&lb, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    raw_consume(&lb, lb.in_len);
    raw_data(&r, &ab, NK_RELAY_INIT_PTP_ACCEPT, MAC_B, 0x3000u, MAC_A, 0x4002u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&ca, NK_RELAY_PTP_CONNECT_SIZE) && raw_has(&ab, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    CHECK(ca.in_len == NK_RELAY_PTP_CONNECT_SIZE && memcmp(ca.in, MAC_B, 6) == 0 &&
              ab.in_len == NK_RELAY_PTP_CONNECT_SIZE && memcmp(ab.in, MAC_A, 6) == 0,
          "the accept pairs with its connect and both ends are acknowledged");
    raw_consume(&ca, ca.in_len);
    raw_consume(&ab, ab.in_len);
    uint8_t block[NK_RELAY_PTP_DATA_HEADER_SIZE + 4];
    (void)nk_relay_ptp_data_header(block, 4u);
    memcpy(block + NK_RELAY_PTP_DATA_HEADER_SIZE, "ping", 4);
    (void)raw_send(&r, &ca, block, sizeof block);
    SPIN_UNTIL(&r, raw_has(&ab, sizeof block), 2000u);
    CHECK(ab.in_len == sizeof block && memcmp(ab.in, block, sizeof block) == 0, "a block crosses the stream");
    uint8_t big[NK_RELAY_PTP_DATA_HEADER_SIZE];
    (void)nk_relay_ptp_data_header(big, 0u);
    big[0] = 0x01u; /* 51201 */
    big[1] = 0xc8u;
    const uint32_t bp2 = stats(&r).closed_bad_packet;
    CHECK(closed_after(&r, &ca, big, sizeof big) && stats(&r).closed_bad_packet == bp2 + 1u,
          "a PTP block over 51200 closes the stream");
    SPIN_UNTIL(&r, raw_closed(&ab), 2000u);
    CHECK(raw_closed(&ab), "and the other end hears it end");
    raw_close(&ca);
    raw_close(&ab);
    const uint32_t ws = stats(&r).closed_wrong_state;
    const uint8_t stray = 0x55u;
    CHECK(closed_after(&r, &lb, &stray, 1u) && stats(&r).closed_wrong_state == ws + 1u,
          "a byte from a listener closes it");
    raw_close(&lb);

    /* Leaving the lobby ends the player's data sockets. */
    raw_close(&b);
    SPIN_UNTIL(&r, raw_closed(&pb), 2000u);
    CHECK(raw_closed(&pb), "a player's data socket goes when the player does");
    raw_close(&pb);
    raw_close(&a);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
    rig_stop(&r);
}

/* Pumps in a row without a byte queued before a queue counts as full to stay. */
#define STILL_PUMPS 50u

/* A PDP receiver that never reads loses datagrams, not the host's memory, and is then dropped;
 * the sender is untouched. */
static void test_slow_pdp_reader(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.slow_ms = 1000u; /* many pumps, so the queue below is full long before it counts as slow */
    lim.data_frames_per_s = 1000000u;
    lim.data_bytes_per_s = 0x7fffffffu;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    fix_send_buffers(&r);
    Raw a, b, pa, pb;
    CHECK(raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u), "sender logs in");
    CHECK(raw_login(&r, &b, MAC_B, "Sleeper", PRODUCT, 0u), "sleeper logs in");
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 2048);
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    static uint8_t frame[NK_RELAY_PDP_HEADER_SIZE + NK_RELAY_PDP_MAX];
    (void)nk_relay_pdp_header(frame, MAC_B, 0x5000u, NK_RELAY_PDP_MAX);
    memset(frame + NK_RELAY_PDP_HEADER_SIZE, 0x5a, NK_RELAY_PDP_MAX);
    unsigned sent = 0u;
    while (stats(&r).pdp_dropped_full == 0u && sent < 6400u) {
        if (!raw_send(&r, &pa, frame, sizeof frame)) break;
        sent++;
        nk_lan_host_pump(r.h);
    }
    CHECK(stats(&r).pdp_dropped_full > 0u, "datagrams to a full receiver are dropped (after %u)", sent);
    /* The first drop can come while the system still takes bytes, and a receiver with nothing queued
     * is not slow (#5270). So send until the host has queued nothing more for STILL_PUMPS pumps in a
     * row, then send nothing: only the time the queue has waited can end the receiver. */
    uint32_t queued = stats(&r).pdp_delivered;
    const uint64_t fill_end = test_now_ms() + 5000u;
    unsigned still = 0u;
    while (still < STILL_PUMPS && test_now_ms() < fill_end) {
        if (!raw_send(&r, &pa, frame, sizeof frame)) break;
        nk_lan_host_pump(r.h);
        still = stats(&r).pdp_delivered == queued ? still + 1u : 0u;
        queued = stats(&r).pdp_delivered;
    }
    SPIN_UNTIL(&r, stats(&r).closed_slow == 1u, 3000u);
    CHECK(stats(&r).closed_slow == 1u, "the receiver that never reads is disconnected");
    CHECK(!raw_closed(&pa) && stats(&r).closed_flood == 0u, "the sender is not");
    raw_close(&pa);
    raw_close(&pb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* Takes every datagram waiting on a real client's PDP socket: each must come from MAC_A's port
 * 0x5000, carry the next round in its first three bytes and `peer` in its fifth. */
static void take_rounds(NkAdhocTransport *t, int h, uint8_t peer, unsigned *got, unsigned *wrong) {
    static uint8_t buf[NK_RELAY_PDP_MAX];
    for (;;) {
        uint8_t mac[6];
        uint16_t port = 0u;
        uint32_t len = 0u;
        if (t->ops->pdp_recv(t, h, mac, &port, buf, sizeof buf, &len) != NK_NET_OK) return;
        const unsigned round = (unsigned)buf[0] | (unsigned)buf[1] << 8 | (unsigned)buf[2] << 16;
        if (len == NK_RELAY_PDP_MAX && memcmp(mac, MAC_A, 6) == 0 && port == 0x5000u && round == *got &&
            buf[4] == peer)
            (*got)++;
        else
            (*wrong)++;
    }
}

/* One player's single PDP socket sends to three others, one datagram each per round, as a game's
 * broadcast does (#4951). The protocol keys a PDP stream by MAC and port, so that socket is one
 * connection to the host whatever the number of receivers; each receiver has its own queue there.
 * The third receiver never reads: datagrams to it are dropped and it is then disconnected, while
 * the other two get every datagram, in order, and nobody else is disconnected. */
static void test_one_slow_peer_of_three(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.slow_ms = 1000u; /* many rounds, so a host that holds the sender meanwhile shows */
    lim.data_frames_per_s = 1000000u;
    lim.data_bytes_per_s = 0x7fffffffu;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    const uint8_t *macs[3] = {MAC_A, MAC_B, MAC_C};
    static const char *const nicks[3] = {"Sender", "Two", "Three"};
    NkAdhocTransport *t[3];
    for (unsigned i = 0u; i < 3u; i++) {
        t[i] = rig_client(&r);
        CHECK(t[i] && t[i]->ops->login(t[i], macs[i], nicks[i], PRODUCT) == NK_NET_OK, "player %u logs in", i);
        if (!t[i]) {
            rig_stop(&r);
            return;
        }
    }
    SPIN_UNTIL(&r, stats(&r).players == 3u, 3000u);
    Raw d, pd;
    CHECK(raw_login(&r, &d, MAC_D, "Sleeper", PRODUCT, 0u), "the sleeper logs in");
    int ph[3];
    for (unsigned i = 0u; i < 3u; i++) ph[i] = t[i]->ops->pdp_open(t[i], 0x5000u);
    raw_data(&r, &pd, NK_RELAY_INIT_PDP, MAC_D, nk_relay_port_out(0x5000u, NK_RELAY_PORT_OFFSET), NULL, 0u, 0u,
             2048);
    wait_bound(&r, 4u);

    static uint8_t msg[NK_RELAY_PDP_MAX];
    memset(msg, 0x5a, sizeof msg);
    const uint8_t *to[3] = {MAC_B, MAC_C, MAC_D};
    unsigned rounds = 0u, send_failed = 0u, after_close = 0u;
    unsigned got[2] = {0u, 0u}, wrong[2] = {0u, 0u};
    unsigned had[2] = {0u, 0u};
    uint64_t heard[2], most_idle = 0u; /* the longest time without a datagram, in ms */
    heard[0] = heard[1] = test_now_ms();
    const uint64_t end = test_now_ms() + 10000u;
    /* Rounds until the sleeper is disconnected, and twenty more after it. */
    while (test_now_ms() < end && after_close < 20u) {
        msg[0] = (uint8_t)rounds;
        msg[1] = (uint8_t)(rounds >> 8);
        msg[2] = (uint8_t)(rounds >> 16);
        for (unsigned k = 0u; k < 3u; k++) {
            msg[4] = (uint8_t)k;
            if (t[0]->ops->pdp_send(t[0], ph[0], to[k], 0x5000u, msg, sizeof msg) != NK_NET_OK) send_failed++;
        }
        rounds++;
        rig_pump(&r);
        take_rounds(t[1], ph[1], 0u, &got[0], &wrong[0]);
        take_rounds(t[2], ph[2], 1u, &got[1], &wrong[1]);
        for (unsigned k = 0u; k < 2u; k++) {
            const uint64_t at = test_now_ms();
            if (got[k] != had[k]) heard[k] = at;
            had[k] = got[k];
            if (at - heard[k] > most_idle) most_idle = at - heard[k];
        }
        if (stats(&r).closed_slow > 0u) after_close++;
        test_sleep_ms(1u);
    }
    SPIN_UNTIL(&r,
               (take_rounds(t[1], ph[1], 0u, &got[0], &wrong[0]), take_rounds(t[2], ph[2], 1u, &got[1], &wrong[1]),
                got[0] == rounds && got[1] == rounds &&
                    stats(&r).pdp_delivered + stats(&r).pdp_dropped_full + stats(&r).pdp_no_receiver == 3u * rounds),
               2000u);
    const NkLanHostStats s = stats(&r);
    CHECK(send_failed == 0u, "the sender's %u sends all succeed (%u failed)", 3u * rounds, send_failed);
    CHECK(s.pdp_dropped_full > 0u, "datagrams to the receiver that never reads are dropped (%u)", s.pdp_dropped_full);
    /* A host that holds the sender for the third holds it for the whole of slow_ms. */
    CHECK(most_idle < lim.slow_ms / 2u,
          "Two and Three keep receiving while the third is full (%u ms without a datagram)", (unsigned)most_idle);
    CHECK(s.closed_slow == 1u, "the receiver that never reads is disconnected (%u)", s.closed_slow);
    CHECK(got[0] == rounds && wrong[0] == 0u, "Two gets all %u datagrams in order (%u, %u wrong)", rounds, got[0],
          wrong[0]);
    CHECK(got[1] == rounds && wrong[1] == 0u, "Three gets all %u datagrams in order (%u, %u wrong)", rounds,
          got[1], wrong[1]);
    CHECK(s.pdp_delivered + s.pdp_dropped_full + s.pdp_no_receiver == 3u * rounds,
          "every datagram is delivered, dropped at the full receiver, or finds it gone");
    CHECK(s.closed_flood == 0u && s.data_conns == 3u && s.players == 4u,
          "the sender and the two readers stay connected (%u data, %u players)", s.data_conns, s.players);
    raw_close(&pd);
    raw_close(&d);
    rig_stop(&r);
}

/* ---- a stream end with blocks still queued to it ------------------------------------------- */

/* Three of these leave 11060 bytes of the host's 128 KiB queue free. A fourth waits until the system
 * has taken 28944 bytes, far more than fix_send_buffers and B's small receive buffer let it. */
#define DRAIN_BLOCK 40000u
#define DRAIN_FRAME (NK_RELAY_PTP_DATA_HEADER_SIZE + DRAIN_BLOCK)

/* The tests of a stream's last blocks (#5894: a close with unread bytes, a stop while a stream moves)
 * send many small blocks. They were written while DRAIN_BLOCK was 4096; #5599 made it ten times larger
 * for the tests of a full queue, and twelve of those no longer fit what the host may hold for a player
 * who reads nothing. So they keep their own size. */
#define LAST_BLOCK 4096u
#define LAST_FRAME (NK_RELAY_PTP_DATA_HEADER_SIZE + LAST_BLOCK)

/* Byte p of a stream of `block`-byte blocks whose contents count up modulo 251. */
static uint8_t stream_byte(size_t p, uint32_t block) {
    const size_t frame = NK_RELAY_PTP_DATA_HEADER_SIZE + block;
    const size_t q = p % frame;
    if (q < NK_RELAY_PTP_DATA_HEADER_SIZE) {
        uint8_t hdr[NK_RELAY_PTP_DATA_HEADER_SIZE];
        (void)nk_relay_ptp_data_header(hdr, block);
        return hdr[q];
    }
    return (uint8_t)(((p / frame) * block + (q - NK_RELAY_PTP_DATA_HEADER_SIZE)) % 251u);
}

/* The same for DRAIN_BLOCK-byte blocks. */
static uint8_t drain_byte(size_t p) { return stream_byte(p, DRAIN_BLOCK); }

/* Sends what the socket takes of the stream from byte *sent on, without waiting. */
static void drain_send(Raw *x, size_t *sent) {
    uint8_t tmp[8192];
    while (*sent < 64u * 1024u * 1024u) {
        for (size_t i = 0u; i < sizeof tmp; i++) tmp[i] = drain_byte(*sent + i);
#ifdef _WIN32
        const int got = send(x->fd, (const char *)tmp, (int)sizeof tmp, TSND);
#else
        const ssize_t got = send(x->fd, tmp, sizeof tmp, TSND);
#endif
        if (got <= 0) return;
        *sent += (size_t)got;
    }
}

/* Sends bytes [at, at + n) of the drain stream, pumping the rig while the socket is full. */
static bool drain_send_range(Rig *r, Raw *x, size_t at, size_t n) {
    uint8_t tmp[DRAIN_FRAME];
    while (n > 0u) {
        const size_t part = n < sizeof tmp ? n : sizeof tmp;
        for (size_t i = 0u; i < part; i++) tmp[i] = drain_byte(at + i);
        if (!raw_send(r, x, tmp, part)) return false;
        at += part;
        n -= part;
    }
    return true;
}

/* A sends the drain stream to B, who reads nothing, until B's queue on the host has no room for A's
 * next block and nothing more was queued for STILL_PUMPS pumps in a row. With one_block, A sends a
 * block only once the last one is queued, so exactly one whole block waits behind the queue;
 * otherwise A sends all its socket takes. before is the host's count of queued bytes at the start of
 * the stream. */
static bool drain_fill(Rig *r, Raw *x, uint64_t before, bool one_block, size_t *sent) {
    uint64_t queued = 0u;
    unsigned still = 0u;
    const uint64_t end = test_now_ms() + 5000u;
    while (still < STILL_PUMPS && test_now_ms() < end) {
        if (!one_block) {
            drain_send(x, sent);
        } else if (*sent == queued) {
            if (!drain_send_range(r, x, *sent, DRAIN_FRAME)) return false;
            *sent += DRAIN_FRAME;
        }
        nk_lan_host_pump(r->h);
        const NkLanHostWorkForTest w = host_work(r);
        const bool full = w.data_tx_waiting > NK_LAN_HOST_DATA_TX_CAP - DRAIN_FRAME &&
                          *sent >= w.ptp_bytes_queued - before + DRAIN_FRAME;
        still = full && w.ptp_bytes_queued - before == queued ? still + 1u : 0u;
        queued = w.ptp_bytes_queued - before;
    }
    return still == STILL_PUMPS;
}

typedef struct DrainRx {
    size_t got;
    size_t wrong;
    int ended; /* EOF or a reset */
    uint32_t block; /* the stream's block size; 0 is DRAIN_BLOCK */
} DrainRx;

/* Reads at most `most` bytes, checking each against the stream. */
static void drain_read(Raw *x, DrainRx *s, size_t most) {
    uint8_t tmp[8192];
    while (most > 0u && !s->ended) {
        const size_t want = most < sizeof tmp ? most : sizeof tmp;
#ifdef _WIN32
        const int n = recv(x->fd, (char *)tmp, (int)want, 0);
#else
        const ssize_t n = recv(x->fd, tmp, want, 0);
#endif
        if (n > 0) {
            for (size_t i = 0u; i < (size_t)n; i++)
                if (tmp[i] != stream_byte(s->got + i, s->block ? s->block : DRAIN_BLOCK)) s->wrong++;
            s->got += (size_t)n;
            most -= (size_t)n;
            continue;
        }
        if (n < 0 && t_would_block()) return;
        s->ended = 1;
    }
}

static void test_stream_input_done(void) {
    const size_t header = NK_RELAY_PTP_DATA_HEADER_SIZE;
    CHECK(nk_lan_host_stream_input_done_for_test(0u, 0u), "EOF: empty input ends the stream");
    CHECK(nk_lan_host_stream_input_done_for_test(header - 1u, header),
          "EOF: a short header ends the stream");
    CHECK(nk_lan_host_stream_input_done_for_test(header + 1u, header + 2u),
          "EOF: a short body ends the stream");
    CHECK(!nk_lan_host_stream_input_done_for_test(header + 2u, 0u),
          "EOF: a complete block can wait for the sender budget or the receiving queue");
}

/* A streams to B until the queues fill. A's lobby then closes. B's stream stays open
 * until it receives all the queued blocks. The slow-reader timer ends it if B never reads. */
static void test_stream_drain(bool reads) {
    const char *what = reads ? "drain" : "drain to a reader that never reads";
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.slow_ms = 2000u; /* well above the time the full queue is watched for below */
    Rig r;
    if (!rig_start(&r, reads ? NULL : &lim)) return;
    fix_send_buffers(&r);
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool logged_in = raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) &&
                           raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u);
    CHECK(logged_in, "%s: both log in", what);
    if (!logged_in) goto cleanup;
    raw_data(&r, &lb, NK_RELAY_INIT_PTP_LISTEN, MAC_B, 0x3000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 1u);
    raw_data(&r, &snd, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4002u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&lb, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    raw_consume(&lb, lb.in_len);
    raw_data(&r, &rcv, NK_RELAY_INIT_PTP_ACCEPT, MAC_B, 0x3000u, MAC_A, 0x4002u, 0u, 2048);
    SPIN_UNTIL(&r, raw_has(&snd, NK_RELAY_PTP_CONNECT_SIZE) && raw_has(&rcv, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    const bool connected = snd.in_len == NK_RELAY_PTP_CONNECT_SIZE && rcv.in_len == NK_RELAY_PTP_CONNECT_SIZE &&
                           stats(&r).data_conns == 3u;
    CHECK(connected, "%s: the stream opens", what);
    if (!connected) goto cleanup;
    raw_consume(&snd, snd.in_len);
    raw_consume(&rcv, rcv.in_len);

    size_t sent = 0u;
    const bool full = drain_fill(&r, &snd, 0u, false, &sent);
    CHECK(full, "%s: B's queue fills (%u bytes sent) while B reads nothing", what, (unsigned)sent);
    if (!full) goto cleanup;

    raw_close(&a);
    SPIN_UNTIL(&r, stats(&r).players == 1u && stats(&r).data_conns < 3u, 10000u);
    rig_spin(&r, 100u); /* B's end has to stay, not only to be there now */
    CHECK(stats(&r).players == 1u && stats(&r).data_conns == 2u,
          "%s: A's player and its end are gone, and B's end stays open while its queue waits (%u players, %u "
          "data connections, %u slow)", what, stats(&r).players, stats(&r).data_conns, stats(&r).closed_slow);
    const NkLanHostWorkForTest work = host_work(&r);

    DrainRx rx;
    memset(&rx, 0, sizeof rx);
    const uint64_t end = test_now_ms() + 15000u;
    while (!rx.ended && test_now_ms() < end) {
        nk_lan_host_pump(r.h);
        if (reads) drain_read(&rcv, &rx, 64u * 1024u);
        else if (stats(&r).data_conns < 2u) break;
        test_sleep_ms(1u);
    }
    if (reads) {
        CHECK(rx.ended && rx.wrong == 0u && rx.got == work.ptp_bytes_queued &&
                  work.ptp_bytes_queued > NK_LAN_HOST_DATA_TX_CAP - DRAIN_FRAME &&
                  stats(&r).closed_slow == 0u,
              "drain: B reads every block in order, then EOF (%u bytes of %llu queued, %u wrong)",
              (unsigned)rx.got, (unsigned long long)work.ptp_bytes_queued, (unsigned)rx.wrong);
    } else {
        CHECK(stats(&r).data_conns == 1u && stats(&r).closed_slow == 1u,
              "%s: the drain ends as slow (%u data connections, %u slow)", what, stats(&r).data_conns,
              stats(&r).closed_slow);
    }
    CHECK(stats(&r).data_conns == 1u, "%s: only the listener is left", what);
cleanup:
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* ---- many small packets: the host's work per pump (#5062) ----------------------------------- */

/* A and B log in; B listens, A connects, B accepts: snd is A's end of the stream, rcv is B's, with
 * rcv_buf as its receive buffer when nonzero. */
static bool open_stream(Rig *r, Raw *a, Raw *b, Raw *lb, Raw *snd, Raw *rcv, int rcv_buf) {
    if (!raw_login(r, a, MAC_A, "Sender", PRODUCT, 0u) || !raw_login(r, b, MAC_B, "Reader", PRODUCT, 0u))
        return false;
    raw_data(r, lb, NK_RELAY_INIT_PTP_LISTEN, MAC_B, 0x3000u, NULL, 0u, 0u, 0);
    wait_bound(r, 1u);
    raw_data(r, snd, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4002u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(r, raw_has(lb, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    raw_consume(lb, lb->in_len);
    raw_data(r, rcv, NK_RELAY_INIT_PTP_ACCEPT, MAC_B, 0x3000u, MAC_A, 0x4002u, 0u, rcv_buf);
    SPIN_UNTIL(r, raw_has(snd, NK_RELAY_PTP_CONNECT_SIZE) && raw_has(rcv, NK_RELAY_PTP_CONNECT_SIZE), 2000u);
    const bool ok = snd->in_len == NK_RELAY_PTP_CONNECT_SIZE && rcv->in_len == NK_RELAY_PTP_CONNECT_SIZE;
    raw_consume(snd, snd->in_len);
    raw_consume(rcv, rcv->in_len);
    return ok;
}

static long raw_send_some(Raw *x, const uint8_t *p, size_t n) {
#ifdef _WIN32
    return (long)send(x->fd, (const char *)p, (int)n, TSND);
#else
    return (long)send(x->fd, p, n, TSND);
#endif
}

/* A full 64 KiB of PTP blocks of size 0 (4 bytes each, 16384 of them): no pump relays more than
 * its budget, the bytes moved inside the host's receive buffer stay within the bytes it relayed
 * instead of a shift of the buffer per block (hundreds of megabytes before), and all of them reach
 * the other end, no more than the rate limit in one second; the sender is not closed. */
static void test_tiny_blocks(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 0);
    CHECK(opened, "tiny blocks: the stream opens");
    if (!opened) goto cleanup;
    static uint8_t tiny[16384u * NK_RELAY_PTP_DATA_HEADER_SIZE];
    for (size_t i = 0u; i < sizeof tiny; i += NK_RELAY_PTP_DATA_HEADER_SIZE)
        (void)nk_relay_ptp_data_header(tiny + i, 0u);
    NkLanHostWorkForTest w0, w;
    nk_lan_host_work_for_test(r.h, &w0);
    const uint32_t flood0 = stats(&r).closed_flood;
    const size_t got0 = rcv.in_total;
    size_t off = 0u;
    uint32_t most = 0u;
    const uint64_t start = test_now_ms(), end = start + 20000u;
    while (rcv.in_total - got0 < sizeof tiny && !snd.closed && test_now_ms() < end) {
        if (off < sizeof tiny) {
            const long n = raw_send_some(&snd, tiny + off, sizeof tiny - off);
            if (n > 0) off += (size_t)n;
        }
        nk_lan_host_pump(r.h);
        nk_lan_host_work_for_test(r.h, &w);
        if (w.frames_last_pump > most) most = w.frames_last_pump;
        raw_poll(&rcv);
        raw_consume(&rcv, rcv.in_len);
    }
    const uint64_t took = test_now_ms() - start;
    nk_lan_host_work_for_test(r.h, &w);
    CHECK(most > 0u && most <= NK_LAN_HOST_FRAMES_PER_PUMP,
          "tiny blocks: no pump relays more than %u blocks (at most %u)", NK_LAN_HOST_FRAMES_PER_PUMP,
          (unsigned)most);
    CHECK(stats(&r).closed_flood == flood0 && !raw_closed(&snd) && !raw_closed(&rcv),
          "tiny blocks: neither end is closed");
    const size_t relayed = rcv.in_total - got0;
    /* 16384 blocks at 4096 a second take part of a first second, two whole ones and part of a fourth. */
    CHECK(relayed == sizeof tiny && took >= 2000u,
          "tiny blocks: all reach the other end at the rate limit (%u bytes in %u ms)", (unsigned)relayed,
          (unsigned)took);
    /* The Local play card: a player that goes silent, as an Android game in the background, is out after
     * more than 15 s, and pings every 5. */
    CHECK(w.limits.idle_ms >= 20000u && w.limits.slow_ms > w.limits.idle_ms && w.limits.flood_ms == 60000u,
          "the default limits keep what the Local play card says");
    CHECK(w.rx_bytes_moved - w0.rx_bytes_moved <= relayed,
          "tiny blocks: the host moves no more bytes inside its buffer than it relayed (%llu moved)",
          (unsigned long long)(w.rx_bytes_moved - w0.rx_bytes_moved));
cleanup:
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* A stream of blocks of many sizes, sent in pieces that cut headers and blocks anywhere, reaches
 * the other end whole and in order. It opens with 20000 bytes of small blocks and the first bytes
 * of a 51200-byte block: the host has read the small ones, so the big block can complete only if
 * the host makes room for it at the front of its buffer. */
static uint8_t g_split[512u * 1024u];

static size_t split_build(void) {
    static const uint32_t sizes[] = {0u, 1u, 2u, 3u, 7u, 100u, 4093u, NK_RELAY_PTP_MAX, 12345u, 5u, 40000u, 0u};
    size_t at = 0u;
    for (unsigned i = 0u; i < 20u; i++) { /* 20 frames of 1000 bytes */
        (void)nk_relay_ptp_data_header(g_split + at, 996u);
        for (unsigned k = 0u; k < 996u; k++) g_split[at + 4u + k] = (uint8_t)((at + k) % 251u);
        at += 1000u;
    }
    for (unsigned i = 0u;; i++) {
        const uint32_t n = i == 0u ? NK_RELAY_PTP_MAX : sizes[i % (sizeof sizes / sizeof sizes[0])];
        if (at + NK_RELAY_PTP_DATA_HEADER_SIZE + n > sizeof g_split) break;
        (void)nk_relay_ptp_data_header(g_split + at, n);
        for (uint32_t k = 0u; k < n; k++) g_split[at + 4u + k] = (uint8_t)((at + k * 7u) % 253u);
        at += NK_RELAY_PTP_DATA_HEADER_SIZE + n;
    }
    return at;
}

static void read_matching(Raw *x, size_t *got, size_t *wrong,
                          const uint8_t *expected, size_t total) {
    uint8_t tmp[8192];
    for (;;) {
#ifdef _WIN32
        const int n = recv(x->fd, (char *)tmp, (int)sizeof tmp, 0);
#else
        const ssize_t n = recv(x->fd, tmp, sizeof tmp, 0);
#endif
        if (n <= 0) {
            if (n == 0 || !t_would_block()) x->closed = 1;
            return;
        }
        for (size_t i = 0u; i < (size_t)n; i++)
            if (*got + i >= total || tmp[i] != expected[*got + i]) (*wrong)++;
        *got += (size_t)n;
    }
}

static void test_split_blocks(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.data_frames_per_s = 1000000u;
    lim.data_bytes_per_s = 0x7fffffffu;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 0);
    CHECK(opened, "split blocks: the stream opens");
    if (!opened) goto cleanup;
    const size_t total = split_build();
    NkLanHostWorkForTest w0, w;
    nk_lan_host_work_for_test(r.h, &w0);
    size_t got = 0u, wrong = 0u;
    CHECK(raw_send(&r, &snd, g_split, 20010u), "split blocks: the small blocks go");
    const uint64_t first_end = test_now_ms() + 2000u;
    while (got < 20000u && test_now_ms() < first_end) {
        nk_lan_host_pump(r.h);
        read_matching(&rcv, &got, &wrong, g_split, total);
        test_sleep_ms(1u);
    }
    CHECK(got == 20000u, "split blocks: the small blocks arrive before the big one is sent (%u)", (unsigned)got);
    static const size_t pieces[] = {1u, 3u, 4103u, 30011u, 65536u, 2u, 51203u, 9u};
    size_t off = 20010u;
    unsigned turn = 0u;
    const uint64_t end = test_now_ms() + 10000u;
    while ((off < total || got < total) && test_now_ms() < end) {
        if (off < total) {
            size_t want = pieces[turn++ % (sizeof pieces / sizeof pieces[0])];
            if (want > total - off) want = total - off;
            const long n = raw_send_some(&snd, g_split + off, want);
            if (n > 0) off += (size_t)n;
        }
        nk_lan_host_pump(r.h);
        read_matching(&rcv, &got, &wrong, g_split, total);
    }
    nk_lan_host_work_for_test(r.h, &w);
    CHECK(off == total && got == total && wrong == 0u,
          "split blocks: all %u bytes arrive whole and in order (%u sent, %u read, %u wrong)", (unsigned)total,
          (unsigned)off, (unsigned)got, (unsigned)wrong);
    CHECK(w.rx_bytes_moved - w0.rx_bytes_moved <= 2u * total,
          "split blocks: the host moves at most twice the bytes sent inside its buffer (%llu)",
          (unsigned long long)(w.rx_bytes_moved - w0.rx_bytes_moved));
    CHECK(stats(&r).closed_bad_packet == 0u && stats(&r).closed_flood == 0u && stats(&r).closed_slow == 0u &&
              !raw_closed(&rcv) && !raw_closed(&snd),
          "split blocks: nothing is closed");

    enum { COUNT = 30000, BLOCK = NK_RELAY_PTP_DATA_HEADER_SIZE + 2u };
    for (unsigned i = 0u; i < COUNT; ++i) {
        uint8_t *frame = g_split + i * BLOCK;
        (void)nk_relay_ptp_data_header(frame, 2u);
        frame[BLOCK - 2u] = (uint8_t)i;
        frame[BLOCK - 1u] = (uint8_t)(i >> 8);
    }
    const size_t numbered_bytes = (size_t)COUNT * BLOCK;
    const uint64_t numbered_end = test_now_ms() + 5000u;
    uint32_t full_pumps = 0u;
    off = got = wrong = 0u;
    while ((off < numbered_bytes || got < numbered_bytes) && test_now_ms() < numbered_end) {
        if (off < numbered_bytes) {
            const long n = raw_send_some(&snd, g_split + off, numbered_bytes - off);
            if (n > 0) off += (size_t)n;
        }
        nk_lan_host_pump(r.h);
        nk_lan_host_work_for_test(r.h, &w);
        if (w.frames_last_pump == NK_LAN_HOST_FRAMES_PER_PUMP) full_pumps++;
        read_matching(&rcv, &got, &wrong, g_split, numbered_bytes);
    }
    raw_close(&snd);
    SPIN_UNTIL(&r, (read_matching(&rcv, &got, &wrong, g_split, numbered_bytes), rcv.closed), 2000u);
    CHECK(full_pumps >= 3u && off == numbered_bytes && got == numbered_bytes && wrong == 0u && rcv.closed,
          "numbered PTP blocks: all %u arrive once and in order (%u full pumps, %u wrong bytes)",
          (unsigned)COUNT, (unsigned)full_pumps, (unsigned)wrong);
cleanup:
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* ---- a stream that ends in the middle of a block (#4749) ------------------------------------- */

/* Ends what x sends while its socket stays open: the host reads an ordinary end of stream after
 * the bytes sent before it. */
static bool raw_end_sending(Raw *x) {
#ifdef _WIN32
    return shutdown(x->fd, SD_SEND) == 0;
#else
    return shutdown(x->fd, SHUT_WR) == 0;
#endif
}

/* No rate limit to reach, and players that stay logged in long after each deadline below, so
 * only the stream's own end can end it. */
static void stream_end_limits(NkLanHostLimits *lim) {
    memset(lim, 0, sizeof *lim);
    lim->idle_ms = 60000u;
    lim->data_frames_per_s = 1000000u;
    lim->data_bytes_per_s = 0x7fffffffu;
}

/* A sends one whole block and the first `cut` bytes of the next, then ends its stream; both
 * players stay. The rest of that block can no longer come, so B reads the whole block and then
 * the end, without waiting for A's player to leave or time out. */
static void test_stream_end_mid_block(size_t cut) {
    const char *what = cut < NK_RELAY_PTP_DATA_HEADER_SIZE ? "a stream that ends inside a header"
                                                           : "a stream that ends inside a block";
    NkLanHostLimits lim;
    stream_end_limits(&lim);
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 0);
    CHECK(opened, "%s: the stream opens", what);
    if (!opened) goto cleanup;
    const bool sent = drain_send_range(&r, &snd, 0u, DRAIN_FRAME + cut) && raw_end_sending(&snd);
    CHECK(sent, "%s: A sends a block and %u bytes of the next, then ends its stream", what, (unsigned)cut);
    if (!sent) goto cleanup;

    DrainRx rx;
    memset(&rx, 0, sizeof rx);
    unsigned pumps = 0u;
    const uint64_t end = test_now_ms() + 2000u;
    while (!rx.ended && test_now_ms() < end) {
        const size_t before = rx.got;
        nk_lan_host_pump(r.h);
        pumps++;
        drain_read(&rcv, &rx, 64u * 1024u);
        if (rx.got == before && !rx.ended) test_sleep_ms(1u);
    }
    CHECK(rx.ended && rx.got == DRAIN_FRAME && rx.wrong == 0u,
          "%s: B reads the whole block, then the end, within 2 s (%u bytes, %u wrong, %u pumps)", what,
          (unsigned)rx.got, (unsigned)rx.wrong, pumps);
    CHECK(stats(&r).players == 2u && stats(&r).data_conns == 1u,
          "%s: both ends of the stream close while both players stay", what);
cleanup:
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* B reads nothing until its queue on the host is full and a whole block of A's waits behind it.
 * A then sends the first `tail` bytes of the next block and ends its stream. A's end stays open
 * while that whole block waits; once B reads, B gets every whole block, then the end. With
 * big_first, a larger block that reaches the host in two parts goes first (#5410): what the host
 * still needed of that one must not count against the block that waits. */
static void test_stream_end_behind_full_queue(size_t tail, bool big_first) {
    const char *what = big_first ? "a stream that ends behind a full queue, after a block in two parts"
                       : tail    ? "a stream that ends behind a full queue"
                                 : "a stream that ends right after the block behind a full queue";
    NkLanHostLimits lim;
    stream_end_limits(&lim);
    Rig r;
    if (!rig_start(&r, &lim)) return;
    fix_send_buffers(&r);
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 2048);
    CHECK(opened, "%s: the stream opens", what);
    if (!opened) goto cleanup;

    if (big_first) {
        /* An empty block goes with the first part: once B has it, the host has read that part. */
        enum { HEADER = NK_RELAY_PTP_DATA_HEADER_SIZE, BIG = NK_RELAY_PTP_MAX, PART = 2 * HEADER + BIG / 2 };
        static uint8_t big[2 * HEADER + BIG];
        (void)nk_relay_ptp_data_header(big, 0u);
        (void)nk_relay_ptp_data_header(big + HEADER, BIG);
        size_t got = 0u, wrong = 0u;
        bool sent_big = raw_send(&r, &snd, big, PART);
        SPIN_UNTIL(&r, (read_matching(&rcv, &got, &wrong, big, sizeof big), got == HEADER), 2000u);
        sent_big = sent_big && got == HEADER && raw_send(&r, &snd, big + PART, sizeof big - PART);
        SPIN_UNTIL(&r, (read_matching(&rcv, &got, &wrong, big, sizeof big), got == sizeof big), 2000u);
        CHECK(sent_big && got == sizeof big && wrong == 0u, "%s: B reads the block in two parts (%u bytes)", what,
              (unsigned)got);
        if (got != sizeof big) goto cleanup;
    }

    const uint64_t before = host_work(&r).ptp_bytes_queued;
    size_t sent = 0u;
    const bool full = drain_fill(&r, &snd, before, true, &sent);
    CHECK(full, "%s: B's queue fills and one whole block waits behind it (%llu of %u bytes queued)", what,
          (unsigned long long)(host_work(&r).ptp_bytes_queued - before), (unsigned)sent);
    if (!full) goto cleanup;

    const bool ended = drain_send_range(&r, &snd, sent, tail) && raw_end_sending(&snd);
    CHECK(ended, "%s: A sends %u bytes of the next block, then ends its stream", what, (unsigned)tail);
    if (!ended) goto cleanup;
    rig_spin(&r, 100u);
    CHECK(stats(&r).data_conns == 3u, "%s: A's end stays open while its whole block waits", what);

    DrainRx rx;
    memset(&rx, 0, sizeof rx);
    const uint64_t end = test_now_ms() + 10000u;
    while (!rx.ended && test_now_ms() < end) {
        const size_t before = rx.got;
        nk_lan_host_pump(r.h);
        drain_read(&rcv, &rx, 64u * 1024u);
        if (rx.got == before && !rx.ended) test_sleep_ms(1u);
    }
    CHECK(rx.ended && rx.wrong == 0u && rx.got == sent && host_work(&r).ptp_bytes_queued - before == sent,
          "%s: B reads every whole block in order, then the end (%u of %u bytes, %u wrong)", what,
          (unsigned)rx.got, (unsigned)sent, (unsigned)rx.wrong);
    CHECK(stats(&r).players == 2u && stats(&r).data_conns == 1u && stats(&r).closed_slow == 0u &&
              stats(&r).closed_flood == 0u,
          "%s: both ends of the stream close while both players stay", what);
cleanup:
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* 3000 numbered datagrams, more than one pump relays, then the sender closes at once: the ones the
 * budget left waiting are still relayed in the next pumps before the connection closes. */
static void test_pdp_over_budget_then_close(void) {
    NkLanHostLimits lim;
    memset(&lim, 0, sizeof lim);
    lim.data_frames_per_s = 1000000u;
    lim.data_bytes_per_s = 0x7fffffffu;
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a, b, pa, pb;
    CHECK(raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u),
          "datagrams over the budget: both log in");
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    raw_data(&r, &pa, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    wait_bound(&r, 2u);
    enum { COUNT = 3000, FRAME = NK_RELAY_PDP_HEADER_SIZE + 2u };
    static uint8_t burst[COUNT * FRAME], expected[COUNT * FRAME];
    for (unsigned i = 0u; i < COUNT; i++) {
        uint8_t *sent = burst + i * FRAME;
        uint8_t *received = expected + i * FRAME;
        (void)nk_relay_pdp_header(sent, MAC_B, 0x5000u, 2u);
        (void)nk_relay_pdp_header(received, MAC_A, 0x5000u, 2u);
        sent[FRAME - 2u] = received[FRAME - 2u] = (uint8_t)i;
        sent[FRAME - 1u] = received[FRAME - 1u] = (uint8_t)(i >> 8);
    }
    const uint32_t delivered0 = stats(&r).pdp_delivered;
    CHECK(raw_send(&r, &pa, burst, sizeof burst), "datagrams over the budget: they are sent");
    raw_close(&pa);
    size_t got = 0u, wrong = 0u;
    uint32_t most = 0u;
    const uint64_t end = test_now_ms() + 3000u;
    while ((got < sizeof expected || stats(&r).data_conns != 1u) && test_now_ms() < end) {
        NkLanHostWorkForTest work;
        nk_lan_host_pump(r.h);
        nk_lan_host_work_for_test(r.h, &work);
        if (work.frames_last_pump > most) most = work.frames_last_pump;
        read_matching(&pb, &got, &wrong, expected, sizeof expected);
    }
    CHECK(most == NK_LAN_HOST_FRAMES_PER_PUMP &&
              stats(&r).pdp_delivered - delivered0 == (uint32_t)COUNT &&
              got == sizeof expected && wrong == 0u,
          "datagrams over the budget: all %u reach the receiver once and in order (%u wrong bytes)",
          (unsigned)COUNT, (unsigned)wrong);
    CHECK(stats(&r).data_conns == 1u && !raw_closed(&pb), "datagrams over the budget: then the sender's end closes");
    raw_close(&pb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* Separate receivers keep the host's per-socket send queue below its limit. Each pair is
 * bound and verified before opening the next pair. This keeps the test below the limit on
 * unbound connections even though the data sent to all pairs in one pump exceeds 1 MiB. */
static void test_pdp_byte_budget(void) {
    enum { PAIRS = 20, COUNT = 6, PAYLOAD = 10u * 1024u, FRAME = NK_RELAY_PDP_HEADER_SIZE + PAYLOAD };
    static uint8_t burst[PAIRS][COUNT * FRAME], expected[PAIRS][COUNT * FRAME];
    Raw a = {.fd = T_INV}, b = {.fd = T_INV};
    Raw senders[PAIRS], receivers[PAIRS];
    Rig r;
    if (!rig_start(&r, NULL)) return;
    unsigned opened = 0u;
    if (!raw_login(&r, &a, MAC_A, "Sender", PRODUCT, 0u) ||
        !raw_login(&r, &b, MAC_B, "Reader", PRODUCT, 0u)) {
        CHECK(false, "PDP byte budget: both players log in");
        goto done;
    }
    for (unsigned i = 0u; i < PAIRS; ++i) {
        const uint16_t port = (uint16_t)(0x6000u + i);
        raw_data(&r, &receivers[i], NK_RELAY_INIT_PDP, MAC_B, port, NULL, 0u, 0u, 0);
        wait_bound(&r, 2u * i + 1u);
        raw_data(&r, &senders[i], NK_RELAY_INIT_PDP, MAC_A, port, NULL, 0u, 0u, 0);
        ++opened;
        const uint8_t marker = (uint8_t)i;
        const bool sent = raw_pdp_send(&r, &senders[i], MAC_B, port, &marker, 1u);
        SPIN_UNTIL(&r, raw_has(&receivers[i], NK_RELAY_PDP_HEADER_SIZE + 1u), 2000u);
        const bool bound = sent && receivers[i].in_len == NK_RELAY_PDP_HEADER_SIZE + 1u &&
                           receivers[i].in[NK_RELAY_PDP_HEADER_SIZE] == marker;
        if (!bound) {
            CHECK(false, "PDP byte budget: pair %u binds", i);
            goto done;
        }
        for (unsigned j = 0u; j < COUNT; ++j) {
            uint8_t *tx = burst[i] + j * FRAME;
            uint8_t *rx = expected[i] + j * FRAME;
            (void)nk_relay_pdp_header(tx, MAC_B, port, PAYLOAD);
            (void)nk_relay_pdp_header(rx, MAC_A, port, PAYLOAD);
            for (unsigned k = NK_RELAY_PDP_HEADER_SIZE; k < FRAME; ++k)
                tx[k] = rx[k] = (uint8_t)(i * COUNT + j + 3u * k);
        }
    }
    const uint32_t delivered = stats(&r).pdp_delivered;
    const uint32_t frame_ceiling = (NK_LAN_HOST_BYTES_PER_PUMP + FRAME - 1u) / FRAME;
    for (unsigned i = 0u; i < PAIRS; ++i) {
        const int send_buffer = 2 * (int)sizeof burst[i];
        if (setsockopt(senders[i].fd, SOL_SOCKET, SO_SNDBUF, (const char *)&send_buffer,
                       sizeof send_buffer) != 0) {
            CHECK(false, "PDP byte budget: pair %u sets its send buffer", i);
            goto done;
        }
    }
    /* One pump has to find more than its budget. The host reads nothing before the first pump, so
     * the datagrams get 100 ms to come; a machine that is later still gets the burst again. */
    size_t wrong = 0u;
    uint32_t most = 0u, bursts = 0u;
    bool complete = true;
    while (complete && most < frame_ceiling && bursts < 5u) {
        for (unsigned i = 0u; i < PAIRS; ++i) {
            /* Queue the burst without calling a helper that can pump the host while sending. */
            if (raw_send_some(&senders[i], burst[i], sizeof burst[i]) != (long)sizeof burst[i]) {
                CHECK(false, "PDP byte budget: pair %u queues its datagrams before the pump", i);
                goto done;
            }
        }
        ++bursts;
        test_sleep_ms(100u);
        size_t got[PAIRS] = {0};
        const uint64_t end = test_now_ms() + 5000u;
        do {
            NkLanHostWorkForTest work;
            nk_lan_host_pump(r.h);
            nk_lan_host_work_for_test(r.h, &work);
            if (work.frames_last_pump > most) most = work.frames_last_pump;
            complete = true;
            for (unsigned i = 0u; i < PAIRS; ++i) {
                read_matching(&receivers[i], &got[i], &wrong, expected[i], sizeof expected[i]);
                if (got[i] != sizeof expected[i]) complete = false;
            }
        } while (!complete && test_now_ms() < end);
    }
    CHECK(most == frame_ceiling,
          "PDP byte budget: the budget binds at %u frames (maximum observed %u in %u bursts)",
          (unsigned)frame_ceiling, (unsigned)most, (unsigned)bursts);
    CHECK(complete && wrong == 0u && stats(&r).pdp_delivered - delivered == bursts * PAIRS * COUNT,
          "PDP byte budget: all %u datagrams arrive once and in order (%u wrong bytes)",
          (unsigned)(bursts * PAIRS * COUNT), (unsigned)wrong);
done:
    for (unsigned i = 0u; i < opened; ++i) {
        raw_close(&senders[i]);
        raw_close(&receivers[i]);
    }
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* The last bytes of a stream survive a close on either side with unread bytes on it (#5894): a
 * close that leaves some sends a reset, which overtakes what is still on its way. */
static void test_close_with_unread(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 2048);
    CHECK(opened, "close with unread: the stream opens");
    if (opened) {
        uint8_t stray[NK_RELAY_PTP_DATA_HEADER_SIZE + 1u] = {1u, 0u, 0u, 0u, 'x'};
        /* B's block reaches A, who never reads it, so A's close is a reset. */
        (void)raw_send(&r, &rcv, stray, sizeof stray);
        rig_spin(&r, 20u);
        static uint8_t blocks[12u * LAST_FRAME];
        for (size_t i = 0u; i < sizeof blocks; i++) blocks[i] = stream_byte(i, LAST_BLOCK);
#ifdef _WIN32
        NkLanHostWorkForTest work;
        nk_lan_host_work_for_test(r.h, &work);
        const uint64_t queued = work.ptp_bytes_queued;
#endif
        CHECK(raw_send(&r, &snd, blocks, sizeof blocks), "close with unread: A sends its last blocks");
#ifdef _WIN32
        /* Windows throws away what the host has received but not read when A's reset comes, and
         * Linux keeps it. So the host reads the blocks first here; B still reads nothing. */
        SPIN_UNTIL(&r, (nk_lan_host_work_for_test(r.h, &work),
                        work.ptp_bytes_queued - queued >= sizeof blocks), 5000u);
#endif
        raw_close(&snd);
        SPIN_UNTIL(&r, stats(&r).data_conns < 3u, 2000u);
        rig_spin(&r, 20u);
        /* The host is done with the stream; B, who has read little of it, still sends. */
        for (unsigned i = 0u; i < 3u; i++) {
            (void)raw_send_some(&rcv, stray, sizeof stray);
            rig_spin(&r, 5u);
        }
        DrainRx rx;
        memset(&rx, 0, sizeof rx);
        rx.block = LAST_BLOCK;
        const uint64_t end = test_now_ms() + 3000u;
        while (!rx.ended && test_now_ms() < end) {
            nk_lan_host_pump(r.h);
            drain_read(&rcv, &rx, sizeof blocks);
            test_sleep_ms(1u);
        }
        CHECK(rx.ended && rx.got == sizeof blocks && rx.wrong == 0u,
              "close with unread: B reads every block, then the end (%u of %u bytes, %u wrong)",
              (unsigned)rx.got, (unsigned)sizeof blocks, (unsigned)rx.wrong);
    }
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* ---- a PTP connect before its listener (#5895) ------------------------------------------------ */

static void test_early_connect(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *ta = rig_client(&r);
    NkAdhocTransport *tb = rig_client(&r);
    if (!ta || !tb) {
        rig_stop(&r);
        return;
    }
    CHECK(ta->ops->login(ta, MAC_A, "PlayerA", PRODUCT) == NK_NET_OK &&
              tb->ops->login(tb, MAC_B, "PlayerB", PRODUCT) == NK_NET_OK,
          "early connect: both log in");
    SPIN_UNTIL(&r, stats(&r).players == 2u, 3000u);
    int cs = tb->ops->ptp_open(tb, 0x4001u, MAC_A, 0x3000u);
    rig_spin(&r, 20u);
    CHECK(cs >= 0 && tb->ops->ptp_connect_poll(tb, cs) == 0 && stats(&r).ptp_refused == 0u,
          "early connect: B's connect waits while A does not listen yet");
    const int ls = ta->ops->ptp_listen(ta, 0x3000u, 2);
    int cstat = 0, as = NK_NET_AGAIN;
    uint8_t mac[6];
    uint16_t port = 0u;
    SPIN_UNTIL(&r, (cstat = tb->ops->ptp_connect_poll(tb, cs)) != 0, 2000u);
    SPIN_UNTIL(&r, (as = ta->ops->ptp_accept(ta, ls, mac, &port)) != NK_NET_AGAIN, 2000u);
    CHECK(cstat == 1 && as >= 0 && port == 0x4001u, "early connect: A listens and the stream opens");
    uint32_t sent = 0u, len = 0u;
    uint8_t buf[16];
    int rc = NK_NET_AGAIN;
    (void)tb->ops->ptp_send(tb, cs, "early", 5u, &sent);
    SPIN_UNTIL(&r, (rc = ta->ops->ptp_recv(ta, as, buf, sizeof buf, &len)) != NK_NET_AGAIN, 2000u);
    CHECK(rc == NK_NET_OK && len == 5u && memcmp(buf, "early", 5) == 0, "early connect: and carries data");

    /* Nobody listens: refused, after the wait. */
    const uint64_t begin = test_now_ms();
    cs = tb->ops->ptp_open(tb, 0x4002u, MAC_A, 0x3001u);
    cstat = 0;
    SPIN_UNTIL(&r, (cstat = tb->ops->ptp_connect_poll(tb, cs)) != 0, 3000u);
    const uint64_t took = test_now_ms() - begin;
    CHECK(cstat == NK_NET_CONNECTION_REFUSED && stats(&r).ptp_refused == 1u &&
              took + 20u >= NK_LAN_HOST_PTP_EARLY_MS,
          "early connect: with no listener it is refused after the wait (%d, %u ms)", cstat, (unsigned)took);

    /* One that closes while it waits is gone: a later listener hears nothing of it. */
    const unsigned conns = stats(&r).data_conns;
    cs = tb->ops->ptp_open(tb, 0x4003u, MAC_A, 0x3002u);
    SPIN_UNTIL(&r, stats(&r).data_conns == conns + 1u, 1000u);
    rig_spin(&r, 5u);
    tb->ops->ptp_close(tb, cs);
    const int late = ta->ops->ptp_listen(ta, 0x3002u, 2);
    rig_spin(&r, 30u);
    CHECK(late >= 0 && stats(&r).data_conns == conns + 1u && !ta->ops->ptp_accept_pending(ta, late) &&
              stats(&r).ptp_refused == 1u,
          "early connect: one that closed while it waited is removed");

    /* One player keeps at most NK_LAN_HOST_MAX_PTP_EARLY waiting. */
    Raw early[NK_LAN_HOST_MAX_PTP_EARLY + 1u];
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_PTP_EARLY; i++) {
        raw_data(&r, &early[i], NK_RELAY_INIT_PTP_CONNECT, MAC_B, (uint16_t)(0x5000u + i), MAC_A, 0x3003u, 0u, 0);
        rig_pump(&r);
    }
    rig_spin(&r, 5u);
    CHECK(stats(&r).ptp_refused == 2u && raw_closed(&early[NK_LAN_HOST_MAX_PTP_EARLY]) && !raw_closed(&early[0]),
          "early connect: one waiting connect too many is refused at once");
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_PTP_EARLY; i++) raw_close(&early[i]);
    rig_stop(&r);
}

/* A socket opened again stands before its older connection in the host's table, and both start only
 * now: the newer one stays, whichever starts first. */
static void test_newer_connection_stays(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a, b, spare, older, newer, lb, pb;
    /* PTP: both connects wait for a listener that comes late. */
    CHECK(raw_login(&r, &a, MAC_A, "Again", PRODUCT, 0u) && raw_login(&r, &b, MAC_B, "Listener", PRODUCT, 0u),
          "newer stays: both log in");
    raw_data(&r, &spare, NK_RELAY_INIT_PDP, MAC_A, 0x6000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_data(&r, &older, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4001u, MAC_B, 0x3000u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    raw_close(&spare);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_data(&r, &newer, NK_RELAY_INIT_PTP_CONNECT, MAC_A, 0x4001u, MAC_B, 0x3000u, 0u, 0);
    raw_data(&r, &lb, NK_RELAY_INIT_PTP_LISTEN, MAC_B, 0x3000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, raw_has(&lb, NK_RELAY_PTP_CONNECT_SIZE), 1000u);
    rig_spin(&r, 20u);
    CHECK(raw_closed(&older) && !raw_closed(&newer), "newer stays: the older connect ends, the newer waits");
    CHECK(raw_has(&lb, NK_RELAY_PTP_CONNECT_SIZE) && lb.in_len == NK_RELAY_PTP_CONNECT_SIZE,
          "newer stays: the listener hears of one connect (%u bytes)", (unsigned)lb.in_len);
    raw_close(&older);
    raw_close(&newer);
    raw_close(&lb);
    raw_close(&a);
    SPIN_UNTIL(&r, stats(&r).players == 1u && stats(&r).data_conns == 0u, 2000u);

    /* PDP: both opened before their player's login. */
    raw_data(&r, &pb, NK_RELAY_INIT_PDP, MAC_B, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 1000u);
    raw_data(&r, &spare, NK_RELAY_INIT_PDP, MAC_B, 0x6000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    raw_data(&r, &older, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    CHECK(raw_pdp_send(&r, &older, MAC_B, 0x5000u, "last", 4u), "newer stays: the older socket sends");
    SPIN_UNTIL(&r, stats(&r).data_conns == 3u, 1000u);
    raw_close(&spare);
    SPIN_UNTIL(&r, stats(&r).data_conns == 2u, 1000u);
    raw_data(&r, &newer, NK_RELAY_INIT_PDP, MAC_A, 0x5000u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == 3u, 1000u);
    CHECK(raw_login(&r, &a, MAC_A, "Again", PRODUCT, 0u), "newer stays: the player logs in after them");
    rig_spin(&r, 20u);
    CHECK(raw_closed(&older) && !raw_closed(&newer) && stats(&r).data_conns == 2u,
          "newer stays: of two PDP sockets on one port the newer stays");
    CHECK(raw_has(&pb, NK_RELAY_PDP_HEADER_SIZE + 4u) && pb.in_len == NK_RELAY_PDP_HEADER_SIZE + 4u,
          "newer stays: and what the older one sent arrives");
    raw_close(&older);
    raw_close(&newer);
    raw_close(&pb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* ---- bounds and sources -------------------------------------------------------------------- */

static void test_limits(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    const uint16_t lp = nk_lan_host_lobby_port(r.h);
    const uint16_t dp = nk_lan_host_data_port(r.h);

    /* One address holds at most eight lobby connections. */
    Raw same[NK_LAN_HOST_MAX_LOBBY_PER_ADDR + 1u];
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_LOBBY_PER_ADDR; i++) raw_open(&same[i], lp, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == NK_LAN_HOST_MAX_LOBBY_PER_ADDR && stats(&r).refused_full == 1u &&
                       raw_closed(&same[NK_LAN_HOST_MAX_LOBBY_PER_ADDR]), 2000u);
    CHECK(stats(&r).lobby_conns == NK_LAN_HOST_MAX_LOBBY_PER_ADDR && stats(&r).refused_full == 1u &&
              raw_closed(&same[NK_LAN_HOST_MAX_LOBBY_PER_ADDR]),
          "a ninth lobby connection from one address is refused (%u held)", stats(&r).lobby_conns);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_LOBBY_PER_ADDR; i++) raw_close(&same[i]);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 0u, 2000u);

    /* Sixteen in all, from different (loopback) addresses. */
    Raw many[NK_LAN_HOST_MAX_LOBBY + 1u];
    uint32_t full = stats(&r).refused_full;
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_LOBBY; i++) raw_open(&many[i], lp, 0x7f000100u + i, 0);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == NK_LAN_HOST_MAX_LOBBY && stats(&r).refused_full == full + 1u, 2000u);
    CHECK(stats(&r).lobby_conns == NK_LAN_HOST_MAX_LOBBY && stats(&r).refused_full == full + 1u,
          "a seventeenth lobby connection is refused (%u held)", stats(&r).lobby_conns);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_LOBBY; i++) raw_close(&many[i]);
    SPIN_UNTIL(&r, stats(&r).lobby_conns == 0u, 2000u);

    /* Data connections that belong to nobody yet: eight per address. */
    Raw loose[NK_LAN_HOST_MAX_UNBOUND_PER_ADDR + 1u];
    full = stats(&r).refused_full;
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_UNBOUND_PER_ADDR; i++) raw_open(&loose[i], dp, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns == NK_LAN_HOST_MAX_UNBOUND_PER_ADDR && stats(&r).refused_full == full + 1u,
               2000u);
    CHECK(stats(&r).data_conns == NK_LAN_HOST_MAX_UNBOUND_PER_ADDR && stats(&r).refused_full == full + 1u,
          "a ninth unopened data connection from one address is refused (%u held)", stats(&r).data_conns);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_UNBOUND_PER_ADDR; i++) raw_close(&loose[i]);
    SPIN_UNTIL(&r, stats(&r).data_conns == 0u, 2000u);

    /* One player holds at most forty data connections. */
    Raw a;
    CHECK(raw_login(&r, &a, MAC_A, "Hoarder", PRODUCT, 0u), "a player logs in");
    static Raw socks[NK_LAN_HOST_MAX_DATA_PER_PLAYER + 1u];
    full = stats(&r).refused_full;
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++) {
        raw_data(&r, &socks[i], NK_RELAY_INIT_PDP, MAC_A, (uint16_t)(0x6000u + i), NULL, 0u, 0u, 0);
        if (i < NK_LAN_HOST_MAX_DATA_PER_PLAYER) wait_bound(&r, i + 1u);
    }
    SPIN_UNTIL(&r, stats(&r).data_conns == NK_LAN_HOST_MAX_DATA_PER_PLAYER && stats(&r).refused_full == full + 1u,
               2000u);
    CHECK(stats(&r).data_conns == NK_LAN_HOST_MAX_DATA_PER_PLAYER && stats(&r).refused_full == full + 1u,
          "a forty-first data socket of one player is refused (%u held)", stats(&r).data_conns);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++) raw_close(&socks[i]);
    raw_close(&a);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
    rig_stop(&r);
}

/* The host pauses while connections wait in the listener's queue (#5798): it reads what one
 * address opened before it takes a ninth from it, so a joined player keeps every socket up to the
 * player's own bound. */
static void test_player_opens_many_during_a_pause(void) {
    enum { OPENED = NK_LAN_HOST_MAX_DATA_PER_PLAYER + 1u };
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a;
    static Raw socks[OPENED];
    CHECK(raw_login(&r, &a, MAC_A, "Pauser", PRODUCT, 0u), "opened during a pause: a player logs in");
    for (unsigned i = 0u; i < OPENED; i++)
        raw_data(&r, &socks[i], NK_RELAY_INIT_PDP, MAC_A, (uint16_t)(0x6000u + i), NULL, 0u, 0u, 0);
    CHECK(stats(&r).data_conns == 0u, "opened during a pause: the host has taken none of them yet");
    SPIN_UNTIL(&r, stats(&r).data_conns + stats(&r).refused_full >= OPENED, 2000u);
    rig_spin(&r, 50u);
    CHECK(stats(&r).data_conns == NK_LAN_HOST_MAX_DATA_PER_PLAYER && stats(&r).refused_full == 1u,
          "opened during a pause: a player keeps %u sockets and only the next is refused (%u held, %u refused)",
          (unsigned)NK_LAN_HOST_MAX_DATA_PER_PLAYER, stats(&r).data_conns, (unsigned)stats(&r).refused_full);
    for (unsigned i = 0u; i < OPENED; i++) raw_close(&socks[i]);
    raw_close(&a);
    rig_stop(&r);
}

/* The same pause, with an address that never says who it is ahead of a player in the queue: it
 * stops at eight, and the player behind it keeps every socket. */
static void test_silent_address_ahead_of_a_player(void) {
    enum { SILENT = 2u * NK_LAN_HOST_MAX_UNBOUND_PER_ADDR, OPENED = 12u };
    Rig r;
    if (!rig_start(&r, NULL)) return;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    const uint16_t dp = nk_lan_host_data_port(r.h);
    Raw a, silent[SILENT], socks[OPENED];
    CHECK(raw_login(&r, &a, MAC_A, "Behind", PRODUCT, 0u), "silent address: a player logs in");
    for (unsigned i = 0u; i < SILENT; i++) raw_open(&silent[i], dp, 0x7f000009u, 0);
    for (unsigned i = 0u; i < OPENED; i++)
        raw_data(&r, &socks[i], NK_RELAY_INIT_PDP, MAC_A, (uint16_t)(0x6000u + i), NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).data_conns + stats(&r).refused_full >= (unsigned)SILENT + OPENED, 2000u);
    rig_spin(&r, 50u);
    unsigned silent_open = 0u, player_open = 0u;
    for (unsigned i = 0u; i < SILENT; i++) silent_open += raw_closed(&silent[i]) ? 0u : 1u;
    for (unsigned i = 0u; i < OPENED; i++) player_open += raw_closed(&socks[i]) ? 0u : 1u;
    CHECK(silent_open == NK_LAN_HOST_MAX_UNBOUND_PER_ADDR,
          "silent address: it holds eight connections and no more (%u open)", silent_open);
    CHECK(player_open == OPENED, "silent address: the player behind it keeps every socket (%u open)", player_open);
    for (unsigned i = 0u; i < SILENT; i++) raw_close(&silent[i]);
    for (unsigned i = 0u; i < OPENED; i++) raw_close(&socks[i]);
    raw_close(&a);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
    rig_stop(&r);
}

/* A player's own burst of sockets (review of 27 December, finding 8): every socket a game opens at once,
 * or while the hosting game stood still, is the player's as soon as its opening packet is read, up to the
 * forty a player may hold. Connections that are nobody's still stop at eight for an address.
 * MUTANT: accept_data without the read as it accepts -- the ninth of the forty is refused. */
static void test_a_burst_of_one_players_sockets(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    Raw a;
    static Raw socks[NK_LAN_HOST_MAX_DATA_PER_PLAYER + 1u], loose[NK_LAN_HOST_MAX_UNBOUND_PER_ADDR + 1u];
    CHECK(raw_login(&r, &a, MAC_A, "Burst", PRODUCT, 0u), "burst: a player logs in");
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++)
        raw_data(&r, &socks[i], NK_RELAY_INIT_PDP, MAC_A, (uint16_t)(0x6000u + i), NULL, 0u, 0u, 0);
    CHECK(stats(&r).data_conns == 0u, "burst: the host has read nothing of the forty yet");
    nk_lan_host_pause_for_test(r.h, 180000u);
    SPIN_UNTIL(&r, host_work(&r).data_bound == NK_LAN_HOST_MAX_DATA_PER_PLAYER || stats(&r).refused_full > 0u, 3000u);
    unsigned closed = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++) closed += raw_closed(&socks[i]) ? 1u : 0u;
    CHECK(host_work(&r).data_bound == NK_LAN_HOST_MAX_DATA_PER_PLAYER && stats(&r).refused_full == 0u && closed == 0u,
          "burst: forty sockets opened at once are all the player's (%u are, %u refused, %u closed)",
          host_work(&r).data_bound, (unsigned)stats(&r).refused_full, closed);
    /* Each one works: a datagram to the player's own first socket comes back there. */
    unsigned back = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++) {
        raw_consume(&socks[0], socks[0].in_len);
        if (!raw_pdp_send(&r, &socks[i], MAC_A, 0x6000u, "x", 1u)) continue;
        SPIN_UNTIL(&r, raw_has(&socks[0], NK_RELAY_PDP_HEADER_SIZE + 1u), 1000u);
        back += socks[0].in_len == NK_RELAY_PDP_HEADER_SIZE + 1u ? 1u : 0u;
    }
    CHECK(back == NK_LAN_HOST_MAX_DATA_PER_PLAYER, "burst: every one of them carries data (%u do)", back);
    raw_data(&r, &socks[NK_LAN_HOST_MAX_DATA_PER_PLAYER], NK_RELAY_INIT_PDP, MAC_A, 0x6100u, NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, raw_closed(&socks[NK_LAN_HOST_MAX_DATA_PER_PLAYER]), 2000u);
    CHECK(raw_closed(&socks[NK_LAN_HOST_MAX_DATA_PER_PLAYER]) && stats(&r).refused_full == 1u &&
              host_work(&r).data_bound == NK_LAN_HOST_MAX_DATA_PER_PLAYER,
          "burst: the forty-first is refused, as before");

    /* Connections that open for a MAC nobody is logged in with are nobody's: eight, as before. */
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_UNBOUND_PER_ADDR; i++)
        raw_data(&r, &loose[i], NK_RELAY_INIT_PDP, MAC_B, (uint16_t)(0x7000u + i), NULL, 0u, 0u, 0);
    SPIN_UNTIL(&r, stats(&r).refused_full == 2u && raw_closed(&loose[NK_LAN_HOST_MAX_UNBOUND_PER_ADDR]), 2000u);
    CHECK(stats(&r).refused_full == 2u && raw_closed(&loose[NK_LAN_HOST_MAX_UNBOUND_PER_ADDR]) &&
              stats(&r).data_conns == NK_LAN_HOST_MAX_DATA_PER_PLAYER + NK_LAN_HOST_MAX_UNBOUND_PER_ADDR,
          "burst: a ninth connection that is nobody's is still refused (%u connections held)", stats(&r).data_conns);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_UNBOUND_PER_ADDR; i++) raw_close(&loose[i]);
    for (unsigned i = 0u; i <= NK_LAN_HOST_MAX_DATA_PER_PLAYER; i++) raw_close(&socks[i]);
    raw_close(&a);
    SPIN_UNTIL(&r, stats(&r).data_conns == 0u && stats(&r).players == 0u, 2000u);

    /* The reviewer's case with the project's own client: a login and ten sockets at once, then the host
     * stands still for three minutes. No socket answers "dead" afterwards. */
    NkAdhocTransport *t = rig_client(&r);
    CHECK(t && t->ops->login(t, MAC_C, "Client", PRODUCT) == NK_NET_OK, "burst: a client logs in");
    int pdp[10];
    for (unsigned i = 0u; i < 10u; i++) pdp[i] = t ? t->ops->pdp_open(t, (uint16_t)(0x5100u + i)) : -1;
    for (int turn = 0; t && turn < 5; turn++) {
        t->ops->pump(t); /* the client alone: its connects end and its opening packets go out */
        test_sleep_ms(2u);
    }
    nk_lan_host_pause_for_test(r.h, 180000u);
    rig_spin(&r, 60u);
    unsigned alive = 0u;
    for (unsigned i = 0u; t && i < 10u; i++)
        alive += pdp[i] >= 0 && t->ops->pdp_send(t, pdp[i], MAC_C, 0x5100u, "y", 1u) == NK_NET_OK ? 1u : 0u;
    CHECK(alive == 10u && host_work(&r).data_bound == 10u && stats(&r).refused_full == 2u,
          "burst: a client's login and ten sockets at once all work after the host's pause (%u alive, %u bound)", alive,
          host_work(&r).data_bound);
    rig_stop(&r);
}

static void test_sources_outside_the_network(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    const uint16_t lp = nk_lan_host_lobby_port(r.h);
    map_port(1u, 0x08080808u);
    map_port(2u, 0x0a000005u);
    map_port(1u, 0u);
    CHECK(map_hook(LOOPBACK_IP, 1u, NULL) == LOOPBACK_IP && map_hook(LOOPBACK_IP, 2u, NULL) == 0x0a000005u,
          "a new socket on a closed one's port comes from its own address");
    uint8_t login[NK_LOBBY_LOGIN_SIZE];
    (void)nk_lobby_login(login, MAC_A, "Outsider", PRODUCT);
    static const uint32_t outside[] = {0x08080808u /* 8.8.8.8 */, 0xc0a80114u /* 192.168.1.20 */,
                                       0x0a000005u /* 10.0.0.5 */};
    for (unsigned i = 0u; i < 3u; i++) {
        Raw x;
        raw_open(&x, lp, outside[i], 0);
        (void)raw_send(&r, &x, login, sizeof login);
        SPIN_UNTIL(&r, raw_closed(&x), 2000u);
        CHECK(raw_closed(&x) && stats(&r).refused_not_local == i + 1u && stats(&r).players == 0u &&
                  stats(&r).lobby_conns == 0u,
              "a connection from outside the served network is closed unread (%u)", i);
        raw_close(&x);
    }
    Raw d;
    raw_open(&d, nk_lan_host_data_port(r.h), 0x08080808u, 0);
    SPIN_UNTIL(&r, raw_closed(&d), 2000u);
    CHECK(raw_closed(&d) && stats(&r).refused_not_local == 4u && stats(&r).data_conns == 0u,
          "a data connection from outside is closed unread");
    raw_close(&d);
    CHECK(log_has("not on this network"), "the host logs the refusal by name");
    Raw ok;
    CHECK(raw_login(&r, &ok, MAC_A, "Local", PRODUCT, 0x7f000002u), "another loopback address may play");
    raw_close(&ok);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
    rig_stop(&r);
}

/* Stopping the host ends every connection and leaves nothing listening. */
static void test_stop_ends_everything(void) {
    Rig r;
    if (!rig_start(&r, NULL)) return;
    NkAdhocTransport *t = rig_client(&r);
    CHECK(t && t->ops->login(t, MAC_A, "Stays", PRODUCT) == NK_NET_OK, "a player logs in");
    SPIN_UNTIL(&r, stats(&r).players == 1u, 2000u);
    const int ph = t->ops->pdp_open(t, 0x5000u);
    SPIN_UNTIL(&r, stats(&r).data_conns == 1u, 2000u);
    const uint16_t lp = nk_lan_host_lobby_port(r.h);
    nk_lan_host_stop(r.h);
    r.h = NULL;
    SPIN_UNTIL(&r, nk_relay_client_lobby_dead(r.c[0]), 2000u);
    CHECK(nk_relay_client_lobby_dead(r.c[0]), "the player's lobby ends when hosting stops");
    uint8_t mac[6], buf[8];
    uint16_t port = 0u;
    uint32_t len = 0u;
    int rc = NK_NET_AGAIN;
    SPIN_UNTIL(&r, (rc = t->ops->pdp_recv(t, ph, mac, &port, buf, sizeof buf, &len)) == NK_NET_DEAD, 2000u);
    CHECK(rc == NK_NET_DEAD, "and so does its PDP socket");
    Raw x;
    raw_open(&x, lp, 0u, 0);
    CHECK(x.closed, "nothing listens on the lobby port any more");
    raw_close(&x);
    nk_lan_host_stop(NULL);
    rig_stop(&r);
}

/* Another device's game while this one stops hosting: a thread of its own pumps the client until
 * both its PDP socket and its lobby connection see the end, so both sides close (#6250). */
typedef struct Elsewhere {
    NkAdhocTransport *t;
    NkAdhocRelayClient *client;
    int pdp;
    uint8_t got[32];
    uint32_t len;
} Elsewhere;

static void elsewhere_run(Elsewhere *e) {
    const uint64_t end = test_now_ms() + 3000u;
    uint8_t mac[6];
    uint16_t port = 0u;
    int rc = NK_NET_AGAIN;
    while ((rc != NK_NET_DEAD || !nk_relay_client_lobby_dead(e->client)) && test_now_ms() < end) {
        uint8_t buf[32];
        uint32_t len = 0u;
        e->t->ops->pump(e->t);
        if (rc != NK_NET_DEAD) {
            rc = e->t->ops->pdp_recv(e->t, e->pdp, mac, &port, buf, sizeof buf, &len);
            if (rc == NK_NET_OK) {
                memcpy(e->got, buf, len);
                e->len = len;
            }
        }
        if ((rc != NK_NET_DEAD || !nk_relay_client_lobby_dead(e->client)) && rc != NK_NET_OK)
            test_sleep_ms(1u);
    }
}
#ifdef _WIN32
static DWORD WINAPI elsewhere_thread(LPVOID arg) {
    elsewhere_run((Elsewhere *)arg);
    return 0u;
}
#else
static void *elsewhere_thread(void *arg) {
    elsewhere_run((Elsewhere *)arg);
    return NULL;
}
#endif

/* The hosting game says goodbye and ends: the others get it, and hosting ends quickly (#5894).
 * A busy machine may delay the other game's thread past the host's own limit, or pause the host
 * inside a short sleep (#6250), so the check inspects what the host waited for and tries again
 * when a try hit a limit before both sides finished closing. */
static void test_stop_sends_what_waits(void) {
    Rig r;
    bool told = false;
    bool ok = true;
    NkLanHostStopForTest last;
    memset(&last, 0, sizeof last);
    for (unsigned n = 0u; n < 40u && !told; n++) {
        if (!rig_start(&r, NULL)) return;
        NkAdhocTransport *ta = NULL, *tb = NULL;
        int pa = -1, pb = -1;
        const bool ready = two_with_pdp(&r, &ta, &tb, &pa, &pb);
        CHECK(ready, "stop: two players with PDP sockets");
        bool started = false;
        if (ready) {
            Elsewhere e = {tb, r.c[1], pb, {0}, 0u};
            (void)ta->ops->pdp_send(ta, pa, MAC_B, 0x2345u, "closing", 7u);
            ta->ops->logout(ta);
#ifdef _WIN32
            HANDLE th = CreateThread(NULL, 0u, elsewhere_thread, &e, 0u, NULL);
            started = th != NULL;
#else
            pthread_t th;
            started = pthread_create(&th, NULL, elsewhere_thread, &e) == 0;
#endif
            CHECK(started, "stop: the other game's thread");
            if (started) {
                nk_lan_host_stop(r.h);
                r.h = NULL;
                nk_lan_host_last_stop_for_test(&last);
#ifdef _WIN32
                WaitForSingleObject(th, INFINITE);
                CloseHandle(th);
#else
                pthread_join(th, NULL);
#endif
                if (!last.end_checked) {
                    told = true;
                    ok = false;
                } else if (!last.relay_at_limit && last.end_left == 0u &&
                           last.spent_ms < last.end_limit_ms &&
                           last.end_sleeps < last.end_limit_ms) {
                    told = true;
                    ok = true;
                }
                if (told)
                    CHECK(e.len == 7u && memcmp(e.got, "closing", 7) == 0,
                          "stop: B gets the last message (%u bytes)", (unsigned)e.len);
            }
        }
        rig_stop(&r);
        if (!ready || !started) return;
    }
    CHECK(told && ok,
          "stop: it does not wait out its limit when the others close (%u ms, %u left, %u sleeps%s%s)",
          (unsigned)last.spent_ms, last.end_left, last.end_sleeps,
          last.relay_at_limit ? ", relay at limit" : "", last.end_checked ? "" : ", unchecked");

    /* Others that never close cost one short wait together, and nobody at all costs none. */
    if (!rig_start(&r, NULL)) return;
    Raw still[4];
    for (unsigned i = 0u; i < 4u; i++) {
        uint8_t mac[6];
        memcpy(mac, MAC_A, 6u);
        mac[5] = (uint8_t)(0x20u + i);
        CHECK(raw_login(&r, &still[i], mac, "Still", PRODUCT, 0u), "stop: silent player %u", i);
    }
    uint64_t begin = test_now_ms();
    nk_lan_host_stop(r.h);
    const uint64_t four = test_now_ms() - begin;
    r.h = NULL;
    CHECK(four < 800u, "stop: four who do not close have one limit together (%u ms)", (unsigned)four);
    for (unsigned i = 0u; i < 4u; i++) {
        CHECK(raw_closed(&still[i]), "stop: silent player %u hears the end", i);
        raw_close(&still[i]);
    }
    if (!rig_start(&r, NULL)) return;
    begin = test_now_ms();
    rig_stop(&r);
    CHECK(test_now_ms() - begin < 100u, "stop: an empty room ends at once");
}

/* A stream still moves when the host stops: its sender has more to send than the sockets hold, and its
 * reader reads. */
typedef struct Moving {
    Raw *snd;
    Raw *rcv;
    size_t total;
    size_t sent;
    DrainRx rx;
} Moving;

static void moving_run(Moving *m) {
    const uint64_t end = test_now_ms() + 3000u;
    while (!m->rx.ended && test_now_ms() < end) {
        uint8_t tmp[LAST_FRAME];
        size_t n = m->total - m->sent < sizeof tmp ? m->total - m->sent : sizeof tmp;
        long put = 0;
        if (n > 0u) {
            for (size_t i = 0u; i < n; i++) tmp[i] = stream_byte(m->sent + i, LAST_BLOCK);
            put = raw_send_some(m->snd, tmp, n);
            if (put > 0) m->sent += (size_t)put;
        }
        const size_t before = m->rx.got;
        drain_read(m->rcv, &m->rx, 64u * 1024u);
        if (put <= 0 && m->rx.got == before) test_sleep_ms(1u);
    }
}
#ifdef _WIN32
static DWORD WINAPI moving_thread(LPVOID arg) {
    moving_run((Moving *)arg);
    return 0u;
}
#else
static void *moving_thread(void *arg) {
    moving_run((Moving *)arg);
    return NULL;
}
#endif

static void test_stop_lets_a_stream_finish(void) {
    NkLanHostLimits lim;
    stream_end_limits(&lim);
    Rig r;
    if (!rig_start(&r, &lim)) return;
    Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
    Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
    const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 0);
    CHECK(opened, "stop with a stream: it opens");
    if (opened) {
        Moving m;
        memset(&m, 0, sizeof m);
        m.snd = &snd;
        m.rcv = &rcv;
        m.total = 150u * LAST_FRAME;
        m.rx.block = LAST_BLOCK;
#ifdef _WIN32
        HANDLE th = CreateThread(NULL, 0u, moving_thread, &m, 0u, NULL);
        const bool started = th != NULL;
#else
        pthread_t th;
        const bool started = pthread_create(&th, NULL, moving_thread, &m) == 0;
#endif
        CHECK(started, "stop with a stream: the players' thread");
        /* The stop starts once the stream moves: a busy machine may run the thread late. */
        const uint64_t until = test_now_ms() + 2000u;
        bool moves = false;
        while (started && !moves && test_now_ms() < until) {
            nk_lan_host_pump(r.h);
            NkLanHostWorkForTest work;
            nk_lan_host_work_for_test(r.h, &work);
            moves = work.frames_last_pump > 0u;
            if (!moves) test_sleep_ms(1u);
        }
        CHECK(moves, "stop with a stream: it moves when the host stops");
        const uint64_t begin = test_now_ms();
        nk_lan_host_stop(r.h);
        const uint64_t took = test_now_ms() - begin;
        r.h = NULL;
        if (started) {
#ifdef _WIN32
            WaitForSingleObject(th, INFINITE);
            CloseHandle(th);
#else
            pthread_join(th, NULL);
#endif
        }
        CHECK(m.rx.ended && m.rx.got == m.total && m.rx.wrong == 0u,
              "stop with a stream: B reads every block, then the end (%u of %u bytes, %u wrong)",
              (unsigned)m.rx.got, (unsigned)m.total, (unsigned)m.rx.wrong);
        CHECK(took < 600u, "stop with a stream: within its limit (%u ms)", (unsigned)took);
    }
    raw_close(&rcv);
    raw_close(&snd);
    raw_close(&lb);
    raw_close(&a);
    raw_close(&b);
    rig_stop(&r);
}

/* Another device's blocks that are still on their way when the host stops, each LATE_GAP_MS after the
 * last. The thread notes the longest time from one to the next, the first counted from `begin`. */
#define LATE_BLOCKS 4u
#define LATE_GAP_MS 22u
typedef struct Late {
    Raw *snd;
    uint64_t begin;
    unsigned sent;
    uint64_t longest_ms;
} Late;

static void late_run(Late *l) {
    uint8_t block[NK_RELAY_PTP_DATA_HEADER_SIZE + 4u];
    (void)nk_relay_ptp_data_header(block, 4u);
    memcpy(block + NK_RELAY_PTP_DATA_HEADER_SIZE, "late", 4u);
    uint64_t last = l->begin;
    for (unsigned i = 0u; i < LATE_BLOCKS; i++) {
        test_sleep_ms(LATE_GAP_MS);
        if (raw_send_some(l->snd, block, sizeof block) == (long)sizeof block) l->sent++;
        const uint64_t now = test_now_ms();
        if (now - last > l->longest_ms) l->longest_ms = now - last;
        last = now;
    }
}
#ifdef _WIN32
static DWORD WINAPI late_thread(LPVOID arg) {
    late_run((Late *)arg);
    return 0u;
}
#else
static void *late_thread(void *arg) {
    late_run((Late *)arg);
    return NULL;
}
#endif

/* Blocks that reach the host after the stop began are still relayed. The host waits 50 ms for each
 * (LAN_HOST_SETTLE_STREAM_MS), counted from the one before: the last two come later than 50 ms after the
 * stop began. Only a try with at most 40 ms from block to block can tell; on a busy machine another try
 * follows. All four then come within 160 of the 200 ms for relaying (LAN_HOST_STOP_RELAY_MS). */
static void test_stop_waits_for_the_network(void) {
    const size_t want = LATE_BLOCKS * (NK_RELAY_PTP_DATA_HEADER_SIZE + 4u);
    bool told = false;
    for (unsigned n = 0u; n < 40u && !told; n++) {
        Rig r;
        if (!rig_start(&r, NULL)) return;
        Raw a = {.fd = T_INV}, b = {.fd = T_INV}, lb = {.fd = T_INV};
        Raw snd = {.fd = T_INV}, rcv = {.fd = T_INV};
        const bool opened = open_stream(&r, &a, &b, &lb, &snd, &rcv, 0);
        CHECK(opened, "stop, late blocks: the stream opens");
        if (opened) {
            Late l = {&snd, test_now_ms(), 0u, 0u};
#ifdef _WIN32
            HANDLE th = CreateThread(NULL, 0u, late_thread, &l, 0u, NULL);
            const bool started = th != NULL;
#else
            pthread_t th;
            const bool started = pthread_create(&th, NULL, late_thread, &l) == 0;
#endif
            CHECK(started, "stop, late blocks: the other device's thread");
            nk_lan_host_stop(r.h);
            r.h = NULL;
            if (started) {
#ifdef _WIN32
                WaitForSingleObject(th, INFINITE);
                CloseHandle(th);
#else
                pthread_join(th, NULL);
#endif
            }
            if (started && l.longest_ms <= 40u) {
                told = true;
                const bool ended = raw_closed(&rcv);
                CHECK(l.sent == LATE_BLOCKS && ended && rcv.in_len == want,
                      "stop, late blocks: B reads all, then the end (%u of %u bytes)", (unsigned)rcv.in_len,
                      (unsigned)want);
            }
        }
        raw_close(&rcv);
        raw_close(&snd);
        raw_close(&lb);
        raw_close(&a);
        raw_close(&b);
        rig_stop(&r);
        if (!opened) return;
    }
    CHECK(told, "stop, late blocks: one try sent them in time");
}

/* Project protocol (#4085), no PSP counterpart. Only the destination of the
 * broadcast changes in this test: both sockets use 127.0.0.1. */
static void test_discovery(void) {
    NkLanDiscovery host = {0}, find = {0};
    const NkLanHostAddress net = {LOOPBACK_IP, 8u, "127.0.0.1/8"};
    nk_offline_force_for_test(true);
    CHECK(!nk_lan_discovery_start(&find, net, false, 0), "offline never searches");
    nk_offline_force_for_test(false);
    CHECK(nk_lan_discovery_start(&host, net, true, 0) &&
          nk_lan_discovery_start(&find, net, false, 0), "open two discovery sockets");
    if (!host.open || !find.open) return;
    CHECK(nk_lan_discovery_tick(&find, 0, NULL, NULL), "ask once");
    CHECK(nk_lan_discovery_tick(&host, 0, "Tennis", "Sam"), "answer");
    CHECK(nk_lan_discovery_tick(&find, 999, NULL, NULL) && find.count == 1 &&
          !strcmp(find.rooms[0].address, "127.0.0.1") && strstr(find.rooms[0].label, "Sam") &&
          strstr(find.rooms[0].label, "Tennis"), "show the sender, player and game");
    nk_lan_discovery_tick(&host, 999, "Tennis", "Sam");
    CHECK(host.reads == 1, "no second request before one second");
    nk_lan_discovery_tick(&find, 1000, NULL, NULL);
    nk_lan_discovery_tick(&host, 1000, "Tennis", "Sam");
    nk_lan_discovery_tick(&find, 1001, NULL, NULL);
    CHECK(find.count == 1 && find.reads == 1, "repeat the question without duplicating a room");

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(LOOPBACK_IP);
    to.sin_port = htons(27315);
    unsigned char reply[77] = {'N','K','R','1',127,0,0,2,0x6a,0xb0,'S', [43] = 'T'};
    find.count = 0;
    for (int i = 0; i < 48; i++) {
        int len = i == 1 ? 77 : i == 2 ? 75 : 76;
        reply[7] = i == 0 ? 2 : 1;
        reply[10] = i == 3 ? '\n' : 'S';
        reply[43] = i == 4 ? 0xff : 'T';
        reply[9] = i == 5 ? 0 : 0xb0;
        reply[0] = i >= 6 ? '?' : 'N';
        CHECK(sendto((TSock)host.fd, (const char *)reply, len, 0, (struct sockaddr *)&to, sizeof to) == len,
              "inject a reply");
    }
    nk_lan_discovery_tick(&find, 1002, NULL, NULL);
    CHECK(!find.count && find.reads == 16, "reject a borrowed address, bad size, text, port and flood");
    nk_lan_discovery_tick(&find, 10000, NULL, NULL);
    CHECK(!find.open, "a search ends after ten seconds");
    CHECK(!nk_lan_discovery_tick(&host, 10000, NULL, NULL) && !host.open, "no host, no answers");
    CHECK(nk_lan_discovery_start(&host, net, true, 11000), "open again");
    nk_lan_discovery_close(&host);
    CHECK(!host.open && nk_lan_discovery_start(&find, net, true, 11000), "leaving frees the port");
    nk_lan_discovery_close(&find);
}

static void test_discovery_loss(void) {
    const NkLanHostAddress net = {LOOPBACK_IP, 8u, "127.0.0.1/8"};
    NkLanDiscovery host = {0}, find = {0};
    CHECK(nk_lan_discovery_start(&host, net, true, 0) &&
          nk_lan_discovery_start(&find, net, false, 0), "open discovery for a departing player");
    if (!host.open || !find.open) return;
    CHECK(nk_lan_discovery_tick(&find, 0, NULL, NULL), "ask and leave");
    nk_lan_discovery_close(&find);
    CHECK(nk_lan_discovery_tick(&host, 0, "Tennis", "Sam") && host.reads >= 1,
          "a player who leaves before the answer does not end the invitation");

    /* Winsock reports a closed UDP port on a later read. Linux need not report it. */
#ifdef _WIN32
    host.recv_error_for_test = WSAECONNRESET;
    const int refused = WSAECONNREFUSED;
#else
    host.recv_error_for_test = ECONNRESET;
    const int refused = ECONNREFUSED;
#endif
    unsigned before = host.reads;
    CHECK(nk_lan_discovery_tick(&host, 1, "Tennis", "Sam") && host.reads > before,
          "a reset costs a read and leaves the invitation open");
    CHECK(nk_lan_discovery_start(&find, net, false, 0), "another player looks for the room");
    CHECK(nk_lan_discovery_tick(&find, 0, NULL, NULL), "another player asks");
    host.fail_sends_for_test = 2u;   /* an answer is tried twice */
    CHECK(nk_lan_discovery_tick(&host, 2, "Tennis", "Sam") && host.open && !host.fail_sends_for_test,
          "one failed reply leaves the invitation open");
    find.recv_error_for_test = refused;
    CHECK(nk_lan_discovery_tick(&find, 3, NULL, NULL) && !find.count && find.reads == 1,
          "a refusal costs a read and leaves the search open");
    CHECK(nk_lan_discovery_tick(&find, 1000, NULL, NULL) &&
          nk_lan_discovery_tick(&host, 1000, "Tennis", "Sam") &&
          nk_lan_discovery_tick(&find, 1001, NULL, NULL) && find.count == 1, "the next reply arrives");

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(LOOPBACK_IP);
    to.sin_port = htons(27314);
    for (unsigned i = 0; i < 10; i++) {
        host.fail_sends_for_test = i == 4 ? 1u : 2u;   /* the second try of the fifth answer gets out */
        CHECK(sendto((TSock)find.fd, "NKQ1", 4, 0, (struct sockaddr *)&to, sizeof to) == 4, "ask again");
        CHECK(nk_lan_discovery_tick(&host, 2000u + i, "Tennis", "Sam") == (i < 9) && host.open == (i < 9),
              "one answer that gets out keeps the room, five in a row that don't end it (question %u)", i);
    }
    CHECK(nk_lan_discovery_start(&host, net, true, 3000), "show the room again");

    nk_offline_force_for_test(true);
    CHECK(!nk_lan_discovery_tick(&find, 1002, NULL, NULL) && !find.open, "offline ends a search");
    CHECK(!nk_lan_discovery_tick(&host, 1002, "Tennis", "Sam") && !host.open, "offline ends an invitation");
    nk_offline_force_for_test(false);
    nk_lan_discovery_close(&host);
    CHECK(nk_lan_discovery_start(&find, net, false, 0), "start a new search");
    find.fail_sends_for_test = 1u;
    CHECK(!nk_lan_discovery_tick(&find, 0, NULL, NULL) && !find.open, "report a failed broadcast");
    nk_lan_discovery_close(&find);
}

static void test_discovery_packets(void) {
    const NkLanHostAddress net = {LOOPBACK_IP, 8u, "127.0.0.1/8"};
    NkLanDiscovery host = {0}, find = {0};
    CHECK(nk_lan_discovery_start(&host, net, true, 0) &&
          nk_lan_discovery_start(&find, net, false, 0), "open discovery for foreign packets");
    if (!host.open || !find.open) return;
    const char name[] = "123456789012345678901234567890\xc3\xa9";
    const char game[] = "1234567890123456789012345678901\xc3\xa9";
    CHECK(nk_lan_discovery_tick(&find, 0, NULL, NULL) &&
          nk_lan_discovery_tick(&host, 0, game, name) &&
          nk_lan_discovery_tick(&find, 1, NULL, NULL) && find.count == 1 &&
          !strcmp(find.rooms[0].label, "123456789012345678901234567890\xc3\xa9 / 1234567890123456789012345678901"),
          "keep a 32-byte nickname and cut the title before a split letter");
    const char *const titles[][2] = {
        {"Ten\nnis", "Sam / Ten nis"}, {"Ten\tnis\x7f", "Sam / Ten nis "}, {"Ten\xc2\x85nis", "Sam / Ten  nis"},
        {"123456789012345678901234567890\n\xc2\x85", "Sam / 123456789012345678901234567890 "},
    };
    for (unsigned i = 0; i < sizeof titles / sizeof titles[0]; i++) {
        find.count = 0;
        const uint64_t now = 1000u * (i + 1u);
        CHECK(nk_lan_discovery_tick(&find, now, NULL, NULL) &&
              nk_lan_discovery_tick(&host, now, titles[i][0], "Sam") && host.open &&
              nk_lan_discovery_tick(&find, now + 1u, NULL, NULL) && find.count == 1 &&
              !strcmp(find.rooms[0].label, titles[i][1]),
              "a control character in the title is a space in the answer (title %u)", i);
    }

    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_addr.s_addr = htonl(LOOPBACK_IP);
    to.sin_port = htons(27314);
    CHECK(sendto((TSock)find.fd, "NKQ2", 4, 0, (struct sockaddr *)&to, sizeof to) == 4 &&
          sendto((TSock)find.fd, "NKQ1!", 5, 0, (struct sockaddr *)&to, sizeof to) == 5 &&
          sendto((TSock)host.fd, "NKQ1", 4, 0, (struct sockaddr *)&to, sizeof to) == 4,
          "send questions with wrong magic, length and source port");
    CHECK(nk_lan_discovery_tick(&host, 2, game, name) && host.reads == 4 &&
          nk_lan_discovery_tick(&find, 2, NULL, NULL) && find.reads == 1, "ignore all three questions");

    /* Only the source seen by the reader changes. All sends still go to loopback. */
    find.count = 0;
    find.net.address = 0xc0a80101u;
    find.net.prefix_len = 24;
    nk_lan_host_set_peer_addr_hook_for_test(map_hook, NULL);
    to.sin_port = htons(27315);
    unsigned char reply[76] = {'N','K','R','1',192,168,1,2,0x6a,0xb0,'S', [43] = 'T'};
    for (unsigned i = 0; i < 10; i++) {
        uint32_t ip = i ? find.net.address + i : 0xc0a80202u;
        map_port(27314, ip);
        uint32_t addr = htonl(ip);
        memcpy(reply + 4, &addr, 4);
        CHECK(sendto((TSock)host.fd, (const char *)reply, sizeof reply, 0,
                     (struct sockaddr *)&to, sizeof to) == 76, "send a room");
        CHECK(nk_lan_discovery_tick(&find, 3, NULL, NULL) && find.count == (i > 8 ? 8 : i),
              "ignore a foreign subnet, keep eight rooms and refuse the ninth (packet %u)", i);
    }
    CHECK(!nk_lan_discovery_tick(&host, 4, "Tennis", game) && !host.open,
          "refuse a 33-byte nickname instead of cutting it");
    map_port(27314, 0);
    nk_lan_host_set_peer_addr_hook_for_test(NULL, NULL);
    nk_lan_discovery_close(&find);
    nk_lan_discovery_close(&host);
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "FAIL: WSAStartup\n");
        return 1;
    }
#endif
    test_discovery();
    test_discovery_loss();
    test_discovery_packets();
    test_address_rules();
    test_refused_start_opens_nothing();
    test_refused_listen_names_the_reason();
    test_two_real_clients();
    test_ptp_send_then_close();
    test_last_message(true, false);
    test_last_message(false, false);
    test_last_message(false, true);
    test_back_at_once();
    test_back_with_a_short_socket();
    test_a_waiting_login_is_no_flood();
    test_go_offline_ends_at_once();
    test_a_slow_player_at_the_end();
    test_go_offline_drops_an_ending_connection();
    test_one_port_to_three_listeners();
    test_reopened_socket_order();
    test_leaving_is_bounded();
    test_same_address();
    test_four_real_clients();
    test_room_hides_who_does_not_match();
    test_host_keeps_quiet_to_the_members();
    test_left_the_room(false);
    test_left_the_room(true);
    test_idle_timeout_and_stalled_host();
    test_backlog_after_a_pause(false);
    test_backlog_after_a_pause(true);
    test_many_sockets_opened_in_a_pause();
    test_login_during_a_pause();
    test_hostile_lobby();
    test_slow_lobby_reader();
    test_hostile_data();
    test_slow_pdp_reader();
    test_one_slow_peer_of_three();
    test_stream_input_done();
    test_stream_drain(true);
    test_stream_drain(false);
    test_stream_end_mid_block(2u);
    test_stream_end_mid_block(DRAIN_FRAME / 2u);
    test_stream_end_behind_full_queue(DRAIN_FRAME / 2u, false);
    test_stream_end_behind_full_queue(0u, false);
    test_stream_end_behind_full_queue(0u, true);
    test_tiny_blocks();
    test_split_blocks();
    test_pdp_over_budget_then_close();
    test_pdp_byte_budget();
    test_close_with_unread();
    test_early_connect();
    test_newer_connection_stays();
    test_limits();
    test_player_opens_many_during_a_pause();
    test_silent_address_ahead_of_a_player();
    test_a_burst_of_one_players_sockets();
    test_sources_outside_the_network();
    test_stop_ends_everything();
    test_stop_sends_what_waits();
    test_stop_lets_a_stream_finish();
    test_stop_waits_for_the_network();
#ifdef _WIN32
    WSACleanup();
#endif
    if (g_failures) {
        fprintf(stderr, "test_nk_adhoc_lan_host: %d of %d checks FAILED\n", g_failures, g_checks);
        return 1;
    }
    printf("test_nk_adhoc_lan_host: all %d checks passed\n", g_checks);
    return 0;
}
