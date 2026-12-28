/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* In-process TCP loopback test for NkAdhocRelayClient: starts an ephemeral 127.0.0.1 test server
 * speaking aemu_postoffice lobby + data relay frames, verifies two clients meet, exchange PDP
 * and PTP traffic, consume canned CHAT frames cleanly, and fail closed on bad server frames, and
 * that three keep the room rule (#4952). */

#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#endif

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
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <pthread.h>
#  include <sys/ioctl.h>
#  include <sys/resource.h>
#  include <sys/select.h>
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
#endif

static int g_failures;

static void check_fn(int cond, const char *fmt, ...) {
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

static void t_close(TSock s) {
    if (s == T_INV) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

static bool t_would_block(void) {
#ifdef _WIN32
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINPROGRESS;
#else
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINPROGRESS;
#endif
}

static void t_nonblock(TSock s) {
#ifdef _WIN32
    u_long on = 1u;
    ioctlsocket(s, FIONBIO, &on);
#else
    int f = fcntl(s, F_GETFL, 0);
    if (f >= 0) fcntl(s, F_SETFL, f | O_NONBLOCK);
#endif
    /* Disable Nagle on the in-process loopback server sockets so small sequential
     * lobby/data frames flush immediately on POSIX without waiting for delayed ACKs. */
    int nodelay = 1;
    (void)setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
}

/* Listens on *port of 127.0.0.1, or on a port the system picks when it is 0; *port gets the port. */
static TSock t_listen_loopback(uint16_t *port) {
    TSock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == T_INV) return T_INV;
    int yes = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&yes, sizeof(yes));
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(*port);
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(s, 16) != 0) {
        t_close(s);
        return T_INV;
    }
    socklen_t len = (socklen_t)sizeof sa;
    if (getsockname(s, (struct sockaddr *)&sa, &len) != 0) {
        t_close(s);
        return T_INV;
    }
    t_nonblock(s);
    *port = ntohs(sa.sin_port);
    return s;
}

static void put16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void put32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static uint16_t get16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }

static uint32_t get32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* ---- minimal test relay server (in-process, synchronous pump) ------------------------------ */

#define MAX_SRV_CONNS 24

typedef struct LobbyPeer {
    TSock fd;
    int active;
    int logged_in;
    int in_group;
    uint32_t peer_id;
    uint8_t mac[6];
    char nick[128];
    char game[9];
    uint8_t group[8];
    uint8_t rx[2048];
    size_t rx_len;
} LobbyPeer;

typedef struct DataConn {
    TSock fd;
    int active;
    int kind; /* -1 init pending, 0 pdp, 1 ptp_listen, 2 ptp_connect, 3 ptp_accept, 4 ptp_pair */
    uint8_t src_mac[6];
    uint16_t sport;
    uint8_t dst_mac[6];
    uint16_t dport;
    int partner;
    uint8_t rx[65536];
    size_t rx_len;
} DataConn;

typedef struct TestServer {
    TSock lobby_listen;
    TSock data_listen;
    uint16_t lobby_port;
    uint16_t data_port;
    LobbyPeer peers[8];
    DataConn conns[MAX_SRV_CONNS];
    uint8_t group_bssid[6];
    uint8_t active_group[8];
    int group_exists;
    int ping_count;
    int cuts_names;   /* keeps a nickname up to its zero byte, as aemu_postoffice's lobby does */
    int hold_bssid;   /* a join's last packet is left for the test to send */
    int stray_leaves; /* a leave from outside a group, for which PPSSPP's server logs out */
    int wrong_ack;    /* a PTP acknowledgement that lies: WRONG_ACK_* */
} TestServer;

/* To whom the server's next PTP acknowledgement lies, and about what. */
enum { WRONG_ACK_NONE = 0, WRONG_ACK_CONNECTOR_MAC, WRONG_ACK_CONNECTOR_PORT, WRONG_ACK_ACCEPTOR_MAC,
       WRONG_ACK_ACCEPTOR_PORT };

static bool t_send_all(TSock fd, const uint8_t *buf, size_t n) {
    size_t off = 0u;
    while (off < n) {
#ifdef _WIN32
        int w = send(fd, (const char *)(buf + off), (int)(n - off), TSND);
#else
        ssize_t w = send(fd, buf + off, n - off, TSND);
#endif
        if (w > 0) {
            off += (size_t)w;
            continue;
        }
        if (w < 0 && t_would_block()) continue;
        return false;
    }
    return true;
}

static size_t t_drain(TSock fd, uint8_t *buf, size_t len, size_t cap, int *closed) {
    while (len < cap) {
#ifdef _WIN32
        int r = recv(fd, (char *)(buf + len), (int)(cap - len), 0);
#else
        ssize_t r = recv(fd, buf + len, cap - len, 0);
#endif
        if (r > 0) {
            len += (size_t)r;
            continue;
        }
        if (r == 0) {
            if (closed) *closed = 1;
            break;
        }
        if (t_would_block()) break;
        if (closed) *closed = 1;
        break;
    }
    return len;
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

static void srv_init(TestServer *s) {
    memset(s, 0, sizeof *s);
    s->lobby_listen = t_listen_loopback(&s->lobby_port);
    s->data_listen = t_listen_loopback(&s->data_port);
    for (int i = 0; i < 8; i++) s->peers[i].fd = T_INV;
    for (int i = 0; i < MAX_SRV_CONNS; i++) {
        s->conns[i].fd = T_INV;
        s->conns[i].kind = -1;
        s->conns[i].partner = -1;
    }
    static const uint8_t bssid[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    memcpy(s->group_bssid, bssid, 6);
}

static void srv_destroy(TestServer *s) {
    t_close(s->lobby_listen);
    t_close(s->data_listen);
    for (int i = 0; i < 8; i++) t_close(s->peers[i].fd);
    for (int i = 0; i < MAX_SRV_CONNS; i++) t_close(s->conns[i].fd);
}

static void srv_cut_name(LobbyPeer *p) {
    const char *end = memchr(p->nick, 0, sizeof p->nick);
    if (end) memset(p->nick + (end - p->nick), 0, sizeof p->nick - (size_t)(end - p->nick));
}

static void srv_send_s2c_connect(LobbyPeer *to, const LobbyPeer *about) {
    uint8_t pkt[139];
    memset(pkt, 0, sizeof pkt);
    pkt[0] = 0x02u;
    memcpy(pkt + 1, about->nick, 128);
    memcpy(pkt + 129, about->mac, 6);
    put32le(pkt + 135, about->peer_id);
    t_send_all(to->fd, pkt, sizeof pkt);
}

static void srv_send_s2c_bssid(LobbyPeer *to, const uint8_t bssid[6]) {
    uint8_t pkt[7];
    pkt[0] = 0x06u;
    memcpy(pkt + 1, bssid, 6);
    t_send_all(to->fd, pkt, sizeof pkt);
}

static void srv_send_s2c_disconnect(LobbyPeer *to, uint32_t peer_id) {
    uint8_t pkt[5];
    pkt[0] = 0x03u;
    put32le(pkt + 1, peer_id);
    t_send_all(to->fd, pkt, sizeof pkt);
}

static void srv_pump(TestServer *s) {
    for (;;) {
        TSock cli = accept(s->lobby_listen, NULL, NULL);
        if (cli == T_INV) break;
        t_nonblock(cli);
        int placed = 0;
        for (int i = 0; i < 8; i++) {
            if (!s->peers[i].active) {
                memset(&s->peers[i], 0, sizeof s->peers[i]);
                s->peers[i].fd = cli;
                s->peers[i].active = 1;
                s->peers[i].peer_id = (uint32_t)(i + 1);
                placed = 1;
                break;
            }
        }
        if (!placed) t_close(cli);
    }
    for (;;) {
        TSock cli = accept(s->data_listen, NULL, NULL);
        if (cli == T_INV) break;
        t_nonblock(cli);
        int placed = 0;
        for (int i = 0; i < MAX_SRV_CONNS; i++) {
            if (!s->conns[i].active) {
                memset(&s->conns[i], 0, sizeof s->conns[i]);
                s->conns[i].fd = cli;
                s->conns[i].active = 1;
                s->conns[i].kind = -1;
                s->conns[i].partner = -1;
                placed = 1;
                break;
            }
        }
        if (!placed) t_close(cli);
    }

    for (int i = 0; i < 8; i++) {
        LobbyPeer *p = &s->peers[i];
        if (!p->active) continue;
        int closed = 0;
        p->rx_len = t_drain(p->fd, p->rx, p->rx_len, sizeof p->rx, &closed);
        while (p->rx_len > 0u) {
            uint8_t op = p->rx[0];
            size_t need = 0u;
            if (op == 0x00u || op == 0x03u || op == 0x04u) need = NK_LOBBY_BARE_SIZE;
            else if (op == 0x01u) need = NK_LOBBY_LOGIN_SIZE;
            else if (op == 0x02u) need = NK_LOBBY_CONNECT_SIZE;
            else {
                p->rx_len = 0u;
                break;
            }
            if (p->rx_len < need) break;
            if (op == 0x00u) {
                s->ping_count++;
            } else if (op == 0x01u) {
                memcpy(p->mac, p->rx + 1, 6);
                memcpy(p->nick, p->rx + 7, 128);
                memcpy(p->game, p->rx + 135, 9);
                p->logged_in = 1;
            } else if (op == 0x02u) {
                memcpy(p->group, p->rx + 1, 8);
                if (!s->group_exists) {
                    s->group_exists = 1;
                    memcpy(s->active_group, p->group, 8);
                }
                for (int j = 0; j < 8; j++) {
                    if (s->peers[j].active && s->peers[j].in_group &&
                        memcmp(s->peers[j].group, p->group, 8) == 0) {
                        if (s->cuts_names) {
                            srv_cut_name(p);
                            srv_cut_name(&s->peers[j]);
                        }
                        srv_send_s2c_connect(p, &s->peers[j]);
                        srv_send_s2c_connect(&s->peers[j], p);
                    }
                }
                p->in_group = 1;
                if (!s->hold_bssid) srv_send_s2c_bssid(p, s->group_bssid);
            } else if (op == 0x03u) {
                if (!p->in_group) s->stray_leaves++;
                if (p->in_group) {
                    p->in_group = 0;
                    for (int j = 0; j < 8; j++) {
                        if (j != i && s->peers[j].active && s->peers[j].in_group)
                            srv_send_s2c_disconnect(&s->peers[j], p->peer_id);
                    }
                    int any_left = 0;
                    for (int j = 0; j < 8; j++) {
                        if (s->peers[j].active && s->peers[j].in_group) any_left = 1;
                    }
                    if (!any_left) s->group_exists = 0;
                }
            } else if (op == 0x04u) {
                /* Inject a canned CHAT packet ahead of SCAN to ensure chat frames are consumed. */
                uint8_t chat[193];
                memset(chat, 0, sizeof chat);
                chat[0] = 0x07u;
                memcpy(chat + 1, "ignored-chat", 12);
                memcpy(chat + 65, "Sys", 3);
                t_send_all(p->fd, chat, sizeof chat);
                if (s->group_exists) {
                    uint8_t scan[15];
                    scan[0] = 0x04u;
                    memcpy(scan + 1, s->active_group, 8);
                    memcpy(scan + 9, s->group_bssid, 6);
                    t_send_all(p->fd, scan, sizeof scan);
                }
                uint8_t done = 0x05u;
                t_send_all(p->fd, &done, 1u);
            }
            if (need < p->rx_len) memmove(p->rx, p->rx + need, p->rx_len - need);
            p->rx_len -= need;
        }
        if (closed) {
            if (p->in_group) {
                for (int j = 0; j < 8; j++) {
                    if (j != i && s->peers[j].active && s->peers[j].in_group)
                        srv_send_s2c_disconnect(&s->peers[j], p->peer_id);
                }
            }
            t_close(p->fd);
            p->fd = T_INV;
            p->active = 0;
        }
    }

    for (int i = 0; i < MAX_SRV_CONNS; i++) {
        DataConn *dc = &s->conns[i];
        if (!dc->active) continue;
        int closed = 0;
        dc->rx_len = t_drain(dc->fd, dc->rx, dc->rx_len, sizeof dc->rx, &closed);
        if (dc->kind < 0 && dc->rx_len >= 24u) {
            dc->kind = (int)get32le(dc->rx);
            memcpy(dc->src_mac, dc->rx + 4, 6);
            dc->sport = get16le(dc->rx + 12);
            memcpy(dc->dst_mac, dc->rx + 14, 6);
            dc->dport = get16le(dc->rx + 22);
            if (dc->rx_len > 24u) memmove(dc->rx, dc->rx + 24, dc->rx_len - 24u);
            dc->rx_len -= 24u;

            if (dc->kind == 2) { /* PTP_CONNECT: notify matching listener */
                for (int j = 0; j < MAX_SRV_CONNS; j++) {
                    DataConn *ls = &s->conns[j];
                    if (ls->active && ls->kind == 1 &&
                        memcmp(ls->src_mac, dc->dst_mac, 6) == 0 && ls->sport == dc->dport) {
                        uint8_t note[10];
                        memset(note, 0, sizeof note);
                        memcpy(note, dc->src_mac, 6);
                        put16le(note + 8, dc->sport);
                        t_send_all(ls->fd, note, sizeof note);
                        break;
                    }
                }
            } else if (dc->kind == 3) { /* PTP_ACCEPT: pair with PTP_CONNECT and ack both */
                for (int j = 0; j < MAX_SRV_CONNS; j++) {
                    DataConn *cl = &s->conns[j];
                    if (cl->active && cl->kind == 2 &&
                        memcmp(cl->src_mac, dc->dst_mac, 6) == 0 && cl->sport == dc->dport &&
                        memcmp(cl->dst_mac, dc->src_mac, 6) == 0 && cl->dport == dc->sport) {
                        uint8_t ack_cl[10], ack_ac[10];
                        memset(ack_cl, 0, sizeof ack_cl);
                        memset(ack_ac, 0, sizeof ack_ac);
                        memcpy(ack_cl, dc->src_mac, 6);
                        put16le(ack_cl + 8, dc->sport);
                        memcpy(ack_ac, cl->src_mac, 6);
                        put16le(ack_ac + 8, cl->sport);
                        if (s->wrong_ack == WRONG_ACK_CONNECTOR_MAC) ack_cl[5] ^= 0x40u;
                        if (s->wrong_ack == WRONG_ACK_CONNECTOR_PORT) put16le(ack_cl + 8, (uint16_t)(dc->sport + 1u));
                        if (s->wrong_ack == WRONG_ACK_ACCEPTOR_MAC) ack_ac[5] ^= 0x40u;
                        if (s->wrong_ack == WRONG_ACK_ACCEPTOR_PORT) put16le(ack_ac + 8, (uint16_t)(cl->sport + 1u));
                        t_send_all(cl->fd, ack_cl, sizeof ack_cl);
                        t_send_all(dc->fd, ack_ac, sizeof ack_ac);
                        cl->kind = 4;
                        dc->kind = 4;
                        cl->partner = i;
                        dc->partner = j;
                        break;
                    }
                }
            }
        }
        if (dc->kind == 0) { /* PDP forward */
            while (dc->rx_len >= 14u) {
                uint32_t plen = get32le(dc->rx + 10);
                if (dc->rx_len < 14u + plen) break;
                uint8_t dst[6];
                memcpy(dst, dc->rx, 6);
                uint16_t dp = get16le(dc->rx + 8);
                for (int j = 0; j < MAX_SRV_CONNS; j++) {
                    DataConn *dst_c = &s->conns[j];
                    if (dst_c->active && dst_c->kind == 0 &&
                        memcmp(dst_c->src_mac, dst, 6) == 0 && dst_c->sport == dp) {
                        uint8_t hdr[14];
                        memset(hdr, 0, sizeof hdr);
                        memcpy(hdr, dc->src_mac, 6);
                        put16le(hdr + 8, dc->sport);
                        put32le(hdr + 10, plen);
                        t_send_all(dst_c->fd, hdr, sizeof hdr);
                        if (plen) t_send_all(dst_c->fd, dc->rx + 14, plen);
                    }
                }
                const size_t total = 14u + plen;
                if (total < dc->rx_len) memmove(dc->rx, dc->rx + total, dc->rx_len - total);
                dc->rx_len -= total;
            }
        } else if (dc->kind == 4 && dc->partner >= 0 && dc->rx_len > 0u) {
            DataConn *pt = &s->conns[dc->partner];
            if (pt->active) t_send_all(pt->fd, dc->rx, dc->rx_len);
            dc->rx_len = 0u;
        }
        if (closed) {
            if (dc->kind == 4 && dc->partner >= 0 && s->conns[dc->partner].active) {
                t_close(s->conns[dc->partner].fd);
                s->conns[dc->partner].fd = T_INV;
                s->conns[dc->partner].active = 0;
            }
            t_close(dc->fd);
            dc->fd = T_INV;
            dc->active = 0;
        }
    }
}

static size_t pump_take(TestServer *s, NkAdhocTransport *a, NkAdhocTransport *b,
                        NkAdhocTransport *who, NkLobbyEvent *out, size_t cap) {
    size_t n = 0u;
    for (int step = 0; step < 50 && n < cap; step++) {
        srv_pump(s);
        if (a) a->ops->pump(a);
        if (b) b->ops->pump(b);
        n += who->ops->take_events(who, out + n, cap - n);
        if (n > 0u) break;
    }
    return n;
}

static void test_two_clients_loopback(void) {
    TestServer srv;
    srv_init(&srv);
    CHECK(srv.lobby_listen != T_INV && srv.data_listen != T_INV, "loopback server binds");

    NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
    CHECK(ca != NULL && cb != NULL, "both relay clients created");
    NkAdhocTransport *ta = nk_relay_client_transport(ca);
    NkAdhocTransport *tb = nk_relay_client_transport(cb);

    static const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
    static const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
    static const uint8_t grp[8] = {'M', 'H', 'F', 'U', '0', '0', '1', 0};

    CHECK(ta->ops->login(ta, mac_a, "HunterA", "ULUS10391") == NK_NET_OK, "A login queued");
    CHECK(tb->ops->login(tb, mac_b, "HunterB", "ULUS10391") == NK_NET_OK, "B login queued");
    for (int i = 0; i < 15; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
    }
    CHECK(nk_relay_client_lobby_connected(ca) && nk_relay_client_lobby_connected(cb),
          "both clients connected over loopback TCP");

    CHECK(ta->ops->connect(ta, grp) == NK_NET_OK, "A creates group");
    NkLobbyEvent ev[8];
    size_t na = pump_take(&srv, ta, tb, ta, ev, 8);
    CHECK(na == 1u && ev[0].kind == NK_LOBBY_CONNECT_BSSID, "A receives group BSSID");

    CHECK(tb->ops->scan(tb) == NK_NET_OK, "B scans groups");
    size_t nb = 0u;
    for (int step = 0; step < 50 && nb < 2u; step++) {
        nb += pump_take(&srv, ta, tb, tb, ev + nb, 8 - nb);
    }
    CHECK(nb == 2u && ev[0].kind == NK_LOBBY_SCAN && memcmp(ev[0].group, grp, 8) == 0 &&
              ev[1].kind == NK_LOBBY_SCAN_COMPLETE,
          "B receives SCAN + SCAN_COMPLETE and consumes canned CHAT cleanly");

    CHECK(tb->ops->connect(tb, grp) == NK_NET_OK, "B joins A's group");
    na = 0u;
    for (int step = 0; step < 50 && na < 1u; step++) na += pump_take(&srv, ta, tb, ta, ev, 8);
    CHECK(na == 1u && ev[0].kind == NK_LOBBY_CONNECT &&
              strcmp(ev[0].nickname, "HunterB") == 0 && memcmp(ev[0].mac, mac_b, 6) == 0,
          "A learns HunterB joined");
    nb = 0u;
    for (int step = 0; step < 50 && nb < 2u; step++) nb += pump_take(&srv, ta, tb, tb, ev + nb, 8 - nb);
    CHECK(nb == 2u && ev[0].kind == NK_LOBBY_CONNECT &&
              strcmp(ev[0].nickname, "HunterA") == 0 && ev[1].kind == NK_LOBBY_CONNECT_BSSID,
          "B receives existing member HunterA then BSSID");

    /* PDP exchange across relay with +10000 port offset */
    const int pa = ta->ops->pdp_open(ta, 0x1234u);
    const int pb = tb->ops->pdp_open(tb, 0x2345u);
    CHECK(pa >= 0 && pb >= 0, "both PDP relay streams open");
    for (int i = 0; i < 15; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
    }
    CHECK(ta->ops->pdp_send(ta, pa, mac_b, 0x2345u, "quest-ping", 10u) == NK_NET_OK,
          "A sends PDP datagram to B");
    uint8_t rmac[6] = {0};
    uint16_t rport = 0u;
    uint32_t rlen = 0u;
    uint8_t buf[64];
    int got_pdp = NK_NET_AGAIN;
    for (int i = 0; i < 40 && got_pdp == NK_NET_AGAIN; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
        got_pdp = tb->ops->pdp_recv(tb, pb, rmac, &rport, buf, sizeof buf, &rlen);
    }
    CHECK(got_pdp == NK_NET_OK && rlen == 10u && memcmp(buf, "quest-ping", 10) == 0 &&
              memcmp(rmac, mac_a, 6) == 0 && rport == 0x1234u,
          "B receives PDP datagram with unshifted port and sender MAC");

    /* PTP listen / connect / accept / bidirectional stream / close */
    const int ls = ta->ops->ptp_listen(ta, 0x3000u, 2);
    CHECK(ls >= 0, "A opens PTP listener");
    for (int i = 0; i < 15; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
    }
    const int cli = tb->ops->ptp_open(tb, 0x4001u, mac_a, 0x3000u);
    CHECK(cli >= 0, "B initiates PTP connect");
    int cstat = 0;
    for (int i = 0; i < 60; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
        cstat = tb->ops->ptp_connect_poll(tb, cli);
        if (cstat != 0) break;
    }
    CHECK(cstat == 1, "B's PTP connect completes once A eagerly accepts into backlog");
    int srv_ptp = NK_NET_AGAIN;
    for (int i = 0; i < 30 && srv_ptp == NK_NET_AGAIN; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        srv_ptp = ta->ops->ptp_accept(ta, ls, rmac, &rport);
    }
    CHECK(srv_ptp >= 0 && memcmp(rmac, mac_b, 6) == 0 && rport == 0x4001u,
          "A accepts connected PTP peer from backlog");
    uint32_t sent = 0u;
    CHECK(tb->ops->ptp_send(tb, cli, "stream-payload", 14u, &sent) == NK_NET_OK && sent == 14u,
          "B sends PTP payload");
    int rrc = NK_NET_AGAIN;
    for (int i = 0; i < 40 && rrc == NK_NET_AGAIN; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
        rrc = ta->ops->ptp_recv(ta, srv_ptp, buf, sizeof buf, &rlen);
    }
    CHECK(rrc == NK_NET_OK && rlen == 14u && memcmp(buf, "stream-payload", 14) == 0,
          "A receives PTP payload cleanly");

    tb->ops->ptp_close(tb, cli);
    for (int i = 0; i < 20; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
    }
    CHECK(ta->ops->ptp_is_dead(ta, srv_ptp), "A observes peer PTP close");
    ta->ops->ptp_close(ta, srv_ptp);
    ta->ops->ptp_close(ta, ls);
    ta->ops->pdp_close(ta, pa);
    tb->ops->pdp_close(tb, pb);
    ta->ops->logout(ta);
    tb->ops->logout(tb);
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

/* Nakagawa's mark (#5842), with a server that keeps the names it is sent: A plays with the mark,
 * B is a program that knows nothing of it, C is another Nakagawa. */
static void test_name_mark(void) {
    TestServer srv;
    srv_init(&srv);
    const NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    static const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
    static const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
    static const uint8_t grp[8] = {'M', 'A', 'R', 'K', 0, 0, 0, 0};
    static const struct {
        bool other_marks;
        const char *a, *a_sent;     /* the name A logs in with, and what the server gets */
        const char *b, *b_sent;
        const char *b_sees;         /* the name the other player's game gets for A */
    } k[] = {
        {false, "HunterA", "HunterA  ", "HunterB", "HunterB", "HunterA  "},
        {true, "HunterA", "HunterA  ", "HunterC", "HunterC  ", "HunterA"},
        {true, "A  ", "A    ", "C ", "C   ", "A  "},
        {true, "a-name-of-thirty-one-characters", "a-name-of-thirty-one-characters", "C", "C  ",
         "a-name-of-thirty-one-characters"},
    };
    for (size_t i = 0u; i < sizeof k / sizeof k[0]; i++) {
        NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
        NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
        CHECK(ca != NULL && cb != NULL, "both relay clients created");
        nk_relay_client_set_name_mark(ca, true);
        if (k[i].other_marks) nk_relay_client_set_name_mark(cb, true); /* a new client has it off */
        NkAdhocTransport *ta = nk_relay_client_transport(ca);
        NkAdhocTransport *tb = nk_relay_client_transport(cb);
        NkLobbyEvent ev[8];
        CHECK(ta->ops->login(ta, mac_a, k[i].a, "ULUS10391") == NK_NET_OK &&
                  tb->ops->login(tb, mac_b, k[i].b, "ULUS10391") == NK_NET_OK,
              "case %u: both log in", (unsigned)i);
        CHECK(ta->ops->connect(ta, grp) == NK_NET_OK, "case %u: A creates the group", (unsigned)i);
        size_t n = 0u;
        for (int step = 0; step < 50 && n < 1u; step++) n += pump_take(&srv, ta, tb, ta, ev, 8);
        CHECK(tb->ops->connect(tb, grp) == NK_NET_OK, "case %u: B joins", (unsigned)i);
        n = 0u;
        for (int step = 0; step < 50 && n < 1u; step++) n += pump_take(&srv, ta, tb, ta, ev, 8);
        CHECK(n == 1u && ev[0].kind == NK_LOBBY_CONNECT && strcmp(ev[0].nickname, k[i].b) == 0,
              "case %u: A's game gets the other player's plain name", (unsigned)i);
        n = 0u;
        for (int step = 0; step < 50 && n < 1u; step++) n += pump_take(&srv, ta, tb, tb, ev, 8);
        CHECK(n >= 1u && ev[0].kind == NK_LOBBY_CONNECT && strcmp(ev[0].nickname, k[i].b_sees) == 0,
              "case %u: the other game gets \"%s\"", (unsigned)i, k[i].b_sees);
        unsigned seen = 0u;
        for (size_t j = 0u; j < sizeof srv.peers / sizeof srv.peers[0]; j++) {
            if (!srv.peers[j].logged_in) continue;
            const char *want = memcmp(srv.peers[j].mac, mac_a, 6) == 0 ? k[i].a_sent : k[i].b_sent;
            char field[128] = {0};
            memcpy(field, want, strlen(want));
            CHECK(memcmp(srv.peers[j].nick, field, sizeof field) == 0,
                  "case %u: the server gets \"%s\" and zeros after it", (unsigned)i, want);
            seen++;
        }
        CHECK(seen == 2u, "case %u: the server holds both names", (unsigned)i);
        nk_relay_client_destroy(ca);
        nk_relay_client_destroy(cb);
        for (int step = 0; step < 15; step++) srv_pump(&srv);
    }
    srv_destroy(&srv);
}

/* ---- the room rule (#4952) ------------------------------------------------------------------ */

static const uint8_t k_room[8] = {'F', 'A', 'I', 'R', '0', '0', '1', 0};
static const NkRoomTag k_ours = {{1, 1, 1, 1, 1, 1, 1, 1}};
static const NkRoomTag k_newer = {{2, 2, 2, 2, 2, 2, 2, 2}};
static const NkRoomTag k_no_build = {{0}};

/* The server and three players in one room of it, each with what it has heard. */
typedef struct Trio {
    TestServer srv;
    NkAdhocRelayClient *c[3];
    NkAdhocTransport *t[3];
    uint8_t mac[3][6];
    NkLobbyEvent ev[3][32];
    size_t n[3];
    int pdp[3];
} Trio;

static void trio_spin(Trio *r) {
    for (int step = 0; step < 30; step++) {
        srv_pump(&r->srv);
        for (int i = 0; i < 3 && r->t[i]; i++)
            r->n[i] += r->t[i]->ops->take_events(r->t[i], r->ev[i] + r->n[i], 32u - r->n[i]);
        if (step % 10 == 9) test_sleep_ms(1u);
    }
}

/* Logs three players in; a NULL tag is a PSP, PPSSPP or an older Nakagawa. "Play with PSP and PPSSPP
 * players" is off for player i when bit i of only_tagged is set, and its tag stays unsent, as its
 * player has not agreed to it, when bit i of unsent is. */
static Trio *trio_start_choice(const NkRoomTag *a, const NkRoomTag *b, const NkRoomTag *c, unsigned only_tagged,
                               unsigned unsent) {
    static const char *const names[3] = {"PlayerA", "PlayerB", "PlayerC"};
    const NkRoomTag *const tags[3] = {a, b, c};
    Trio *r = calloc(1u, sizeof *r);
    if (!r) abort();
    srv_init(&r->srv);
    const NkAdhocRelayConfig cfg = {"127.0.0.1", r->srv.lobby_port, r->srv.data_port, NK_RELAY_PORT_OFFSET};
    for (int i = 0; i < 3; i++) {
        const uint8_t mac[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xee, (uint8_t)(i + 1)};
        memcpy(r->mac[i], mac, 6u);
        r->c[i] = nk_relay_client_create(&cfg);
        r->t[i] = nk_relay_client_transport(r->c[i]);
        nk_relay_client_set_room_tag(r->c[i], tags[i], !(unsent & (1u << i)), !(only_tagged & (1u << i)));
        CHECK(r->t[i]->ops->login(r->t[i], mac, names[i], "ULUS10391") == NK_NET_OK, "%s logs in", names[i]);
        r->pdp[i] = r->t[i]->ops->pdp_open(r->t[i], 0x1000u);
        trio_spin(r);
    }
    return r;
}

static Trio *trio_start(const NkRoomTag *a, const NkRoomTag *b, const NkRoomTag *c) {
    return trio_start_choice(a, b, c, 0u, 0u);
}

static void trio_stop(Trio *r) {
    CHECK(r->srv.stray_leaves == 0, "no leave reached the server from outside a room (%d)", r->srv.stray_leaves);
    for (int i = 0; i < 3; i++) nk_relay_client_destroy(r->c[i]);
    srv_destroy(&r->srv);
    free(r);
}

static void trio_join(Trio *r, int who) {
    for (int i = 0; i < 3; i++) r->n[i] = 0u;
    CHECK(r->t[who]->ops->connect(r->t[who], k_room) == NK_NET_OK, "player %d asks for the room", who);
    trio_spin(r);
}

static bool trio_heard(const Trio *r, int who, NkLobbyOpcode kind, int about) {
    for (size_t i = 0u; i < r->n[who]; i++)
        if (r->ev[who][i].kind == kind && (kind != NK_LOBBY_CONNECT || memcmp(r->ev[who][i].mac, r->mac[about], 6u) == 0))
            return true;
    return false;
}

/* The player is in, heard of exactly `members` players before the room's BSSID, and is told `why`
 * another one there is hidden. */
static bool trio_in_hiding(const Trio *r, int who, size_t members, NkRoomMismatch why) {
    return r->n[who] == members + 1u && r->ev[who][members].kind == NK_LOBBY_CONNECT_BSSID &&
           r->ev[who][members].hidden == why && r->srv.peers[who].in_group;
}

static bool trio_in(const Trio *r, int who, size_t members) {
    return trio_in_hiding(r, who, members, NK_ROOM_MATCH);
}

static bool trio_data(Trio *r, int from, int to) {
    uint8_t mac[6], buf[8];
    uint16_t port;
    uint32_t len = 0u;
    CHECK(r->t[from]->ops->pdp_send(r->t[from], r->pdp[from], r->mac[to], 0x1000u, "data", 4u) == NK_NET_OK,
          "a datagram is sent");
    trio_spin(r);
    return r->t[to]->ops->pdp_recv(r->t[to], r->pdp[to], mac, &port, buf, sizeof buf, &len) == NK_NET_OK && len == 4u;
}

/* No datagram and no stream passes between the two, whoever starts. */
static bool trio_apart(Trio *r, int a, int b) {
    bool apart = !trio_data(r, a, b) && !trio_data(r, b, a);
    for (int turn = 0; turn < 2; turn++) {
        const int from = turn ? b : a, to = turn ? a : b;
        const int listener = r->t[to]->ops->ptp_listen(r->t[to], 0x2000u, 2);
        const int stream = r->t[from]->ops->ptp_open(r->t[from], 0u, r->mac[to], 0x2000u);
        trio_spin(r);
        if (r->t[to]->ops->ptp_accept_pending(r->t[to], listener)) apart = false;
        if (stream >= 0) r->t[from]->ops->ptp_close(r->t[from], stream);
        r->t[to]->ops->ptp_close(r->t[to], listener);
        trio_spin(r);
    }
    return apart;
}

static void test_room_rule_hides_who_does_not_match(void) {
    Trio *r = trio_start(&k_ours, &k_ours, &k_ours);
    trio_join(r, 0);
    CHECK(trio_in(r, 0, 0u), "the first player makes the room");
    trio_join(r, 1);
    CHECK(trio_in(r, 1, 1u) && trio_heard(r, 0, NK_LOBBY_CONNECT, 1), "a matching one joins, and both hear");
    trio_join(r, 2);
    CHECK(trio_in(r, 2, 2u) && trio_heard(r, 0, NK_LOBBY_CONNECT, 2) && trio_heard(r, 1, NK_LOBBY_CONNECT, 2),
          "and a third");
    CHECK(trio_data(r, 0, 1) && trio_data(r, 1, 2) && trio_data(r, 2, 0), "their data passes");
    CHECK(!trio_apart(r, 0, 1), "and their streams");
    trio_stop(r);

    static const struct { const NkRoomTag *room, *later; const char *what; } cases[] = {
        {&k_ours, &k_newer, "another build"},
        {&k_newer, &k_ours, "another build there"},
        {&k_ours, &k_no_build, "a build not known"},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        const char *const what = cases[i].what;
        /* Player C is like A: the room goes on, with the other one in it. */
        r = trio_start(cases[i].room, cases[i].later, cases[i].room);
        trio_join(r, 0);
        trio_join(r, 1);
        CHECK(trio_in_hiding(r, 1, 0u, NK_ROOM_OTHER_BUILD), "%s: the later player reads why, and hears of nobody", what);
        CHECK(r->n[0] == 0u, "%s: the player in the room hears nothing", what);
        CHECK(trio_apart(r, 0, 1), "%s: no data passes", what);
        trio_join(r, 2);
        CHECK(trio_in_hiding(r, 2, 1u, NK_ROOM_OTHER_BUILD) && trio_heard(r, 2, NK_LOBBY_CONNECT, 0) &&
                  r->n[0] == 1u && trio_heard(r, 0, NK_LOBBY_CONNECT, 2) && trio_data(r, 0, 2) && trio_data(r, 2, 0),
              "%s: a matching player joins the first one all the same", what);
        for (int p = 0; p < 3; p++) r->n[p] = 0u;
        CHECK(r->t[1]->ops->disconnect(r->t[1]) == NK_NET_OK, "%s: the other one leaves", what);
        trio_spin(r);
        CHECK(r->n[0] == 0u && r->n[2] == 0u && trio_data(r, 0, 2), "%s: which nobody hears", what);
        trio_join(r, 1);
        CHECK(trio_in_hiding(r, 1, 0u, NK_ROOM_OTHER_BUILD) && r->n[0] == 0u && r->n[2] == 0u,
              "%s: coming again changes nothing", what);
        trio_stop(r);
    }
}

/* "Play with PSP and PPSSPP players", on and off, with a matching, a mismatched and an untagged player,
 * whoever was in the room first. */
static void test_room_rule_cross_play(void) {
    static const struct { const NkRoomTag *own, *other; bool cross_play; NkRoomMismatch why; const char *what; } cases[] = {
        {&k_ours, &k_ours, true, NK_ROOM_MATCH, "on, the same build"},
        {&k_ours, &k_newer, true, NK_ROOM_OTHER_BUILD, "on, another build"},
        {&k_ours, NULL, true, NK_ROOM_MATCH, "on, no tag"},
        {&k_ours, &k_ours, false, NK_ROOM_MATCH, "off, the same build"},
        {&k_ours, &k_newer, false, NK_ROOM_OTHER_BUILD, "off, another build"},
        {&k_ours, NULL, false, NK_ROOM_TAGGED_ONLY, "off, no tag"},
        {NULL, NULL, false, NK_ROOM_TAGGED_ONLY, "off, no build of its own, no tag"},
    };
    for (size_t i = 0u; i < sizeof cases / sizeof cases[0]; i++) {
        for (int first = 0; first < 2; first++) {
            const bool fits = cases[i].why == NK_ROOM_MATCH;
            Trio *r = trio_start_choice(cases[i].own, cases[i].other, NULL, cases[i].cross_play ? 0u : 1u, 0u);
            trio_join(r, first ? 0 : 1);
            trio_join(r, first ? 1 : 0);
            if (first) CHECK(r->n[0] == (fits ? 1u : 0u), "%s: the player in the room", cases[i].what);
            else CHECK(trio_in_hiding(r, 0, fits ? 1u : 0u, cases[i].why), "%s: the player who comes", cases[i].what);
            CHECK(trio_apart(r, 0, 1) == !fits, "%s: their data", cases[i].what);
            trio_stop(r);
        }
    }

    /* The choice is each player's own: C plays with A alone, while A plays with both. */
    Trio *r = trio_start_choice(&k_ours, NULL, &k_ours, 4u, 0u);
    trio_join(r, 0);
    trio_join(r, 1);
    trio_join(r, 2);
    CHECK(trio_in_hiding(r, 2, 1u, NK_ROOM_TAGGED_ONLY) && trio_heard(r, 2, NK_LOBBY_CONNECT, 0),
          "with the switch off it sees the matching player and not the one with no tag");
    CHECK(trio_data(r, 2, 0) && trio_data(r, 0, 1) && trio_data(r, 1, 0) && trio_apart(r, 1, 2),
          "and the other two still play together");
    trio_stop(r);
}

/* A player who has not agreed to the tag, one of v0.1.0 say: the server gets the login of v0.1.0, byte for
 * byte, and the player meets who a player of v0.1.0 meets. With the switch off its own build is still
 * compared, on the device alone. */
static void test_room_rule_tag_not_sent(void) {
    Trio *r = trio_start_choice(&k_ours, NULL, &k_newer, 0u, 1u);
    for (int i = 0; i < 3; i++) {
        char field[128] = {0};
        memcpy(field, i == 0 ? "PlayerA" : i == 1 ? "PlayerB" : "PlayerC", 7u);
        if (i == 2) nk_room_tag_put((uint8_t *)field, &k_newer);
        CHECK(memcmp(r->srv.peers[i].nick, field, sizeof field) == 0,
              "the server gets the name, zeros after it, and the tag of the player who agreed alone");
    }
    trio_join(r, 0);
    trio_join(r, 1);
    trio_join(r, 2);
    CHECK(trio_in(r, 2, 2u) && !trio_apart(r, 0, 1) && !trio_apart(r, 0, 2) && !trio_apart(r, 1, 2),
          "it plays with a PSP and with another build");
    trio_stop(r);

    /* A sends no tag and has the switch off; B sends the same build, C another. */
    r = trio_start_choice(&k_ours, &k_ours, &k_newer, 1u, 1u);
    trio_join(r, 1);
    trio_join(r, 2);
    trio_join(r, 0);
    CHECK(trio_in_hiding(r, 0, 1u, NK_ROOM_OTHER_BUILD) && trio_heard(r, 0, NK_LOBBY_CONNECT, 1),
          "with the switch off it sees the player of its own build alone");
    CHECK(trio_data(r, 0, 1) && trio_data(r, 1, 0) && !trio_data(r, 2, 0), "and hears no other");
    trio_stop(r);
}

/* Two joins at once have the server's order: both have the room, and the later one reads why. */
static void test_room_rule_two_joins_at_once(void) {
    Trio *r = trio_start(&k_ours, &k_newer, &k_ours);
    CHECK(r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK && r->t[2]->ops->connect(r->t[2], k_room) == NK_NET_OK,
          "two players who do not match ask at once");
    r->n[1] = r->n[2] = 0u;
    trio_spin(r);
    CHECK((trio_in(r, 1, 0u) && trio_in_hiding(r, 2, 0u, NK_ROOM_OTHER_BUILD)) ||
              (trio_in(r, 2, 0u) && trio_in_hiding(r, 1, 0u, NK_ROOM_OTHER_BUILD)),
          "both are in, and exactly one is told");
    CHECK(trio_apart(r, 1, 2), "and they do not meet");
    trio_stop(r);
}

/* What reaches a joiner before its join is answered waits for the names, and is then judged. */
static void test_room_rule_data_waits_for_the_answer(void) {
    for (int match = 0; match < 2; match++) {
        /* A plain member, which writes at once; the joiner's own switch decides. */
        Trio *r = trio_start_choice(NULL, &k_ours, NULL, match ? 0u : 2u, 0u);
        trio_join(r, 0);
        r->srv.hold_bssid = 1;
        CHECK(r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK, "the join is sent");
        trio_spin(r);
        CHECK(!trio_data(r, 0, 1), "a member's datagram waits");
        r->srv.hold_bssid = 0;
        srv_send_s2c_bssid(&r->srv.peers[1], r->srv.group_bssid);
        trio_spin(r);
        uint8_t mac[6], buf[8];
        uint16_t port;
        uint32_t len = 0u;
        const int got = r->t[1]->ops->pdp_recv(r->t[1], r->pdp[1], mac, &port, buf, sizeof buf, &len);
        if (match) CHECK(got == NK_NET_OK && len == 4u, "in the room it arrives");
        else CHECK(got == NK_NET_AGAIN, "from a hidden player it is dropped");
        /* A player the lobby has not named, though it knows the address. */
        CHECK(!trio_data(r, 2, 1), "one from outside the room never arrives");
        trio_stop(r);
    }
}

/* Nor is a stream connect accepted, or refused, before the join is answered. */
static void test_room_rule_streams_wait_for_the_answer(void) {
    for (int match = 0; match < 2; match++) {
        Trio *r = trio_start_choice(NULL, &k_ours, NULL, match ? 0u : 2u, 0u);
        trio_join(r, 0);
        const int listener = r->t[1]->ops->ptp_listen(r->t[1], 0x2000u, 2);
        r->srv.hold_bssid = 1;
        CHECK(listener >= 0 && r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK, "the join is sent");
        trio_spin(r);
        CHECK(r->t[0]->ops->ptp_open(r->t[0], 0x2001u, r->mac[1], 0x2000u) >= 0, "a member opens a stream to the joiner");
        trio_spin(r);
        CHECK(!r->t[1]->ops->ptp_accept_pending(r->t[1], listener), "it waits");
        r->srv.hold_bssid = 0;
        srv_send_s2c_bssid(&r->srv.peers[1], r->srv.group_bssid);
        trio_spin(r);
        CHECK(r->t[1]->ops->ptp_accept_pending(r->t[1], listener) == (match != 0),
              "it is there to accept only from a player who matches");
        trio_stop(r);
    }
}

/* A join given up before its answer tells nothing, and the one after it does. */
static void test_room_rule_join_given_up(void) {
    Trio *r = trio_start(&k_ours, &k_newer, &k_ours);
    trio_join(r, 0);
    CHECK(r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK && r->t[1]->ops->disconnect(r->t[1]) == NK_NET_OK &&
              r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK, "a join, its leave and a join");
    r->n[0] = r->n[1] = 0u;
    trio_spin(r);
    /* The first answer is the caller's to drop, as before (hle_network.c counts it). */
    CHECK(r->n[1] == 2u && r->ev[1][0].kind == NK_LOBBY_CONNECT_BSSID && r->ev[1][0].hidden == NK_ROOM_MATCH &&
              r->ev[1][1].kind == NK_LOBBY_CONNECT_BSSID && r->ev[1][1].hidden == NK_ROOM_OTHER_BUILD,
          "the second answer says why");
    CHECK(r->srv.peers[1].in_group && r->n[0] == 0u, "the player is in, and the other heard nothing");
    trio_stop(r);
}

/* A tag counts from the next login, and who comes back is the later player. */
static void test_room_rule_reconnect(void) {
    Trio *r = trio_start(&k_ours, &k_newer, &k_ours);
    trio_join(r, 0);
    trio_join(r, 1);
    CHECK(trio_in_hiding(r, 1, 0u, NK_ROOM_OTHER_BUILD), "another build does not match");
    r->t[1]->ops->logout(r->t[1]);
    trio_spin(r);
    nk_relay_client_set_room_tag(r->c[1], &k_ours, true, true);
    CHECK(r->t[1]->ops->login(r->t[1], r->mac[1], "PlayerB", "ULUS10391") == NK_NET_OK, "logged in again");
    r->pdp[1] = r->t[1]->ops->pdp_open(r->t[1], 0x1000u);
    trio_spin(r);
    trio_join(r, 1);
    CHECK(trio_in(r, 1, 1u) && trio_heard(r, 0, NK_LOBBY_CONNECT, 1) && trio_data(r, 1, 0) && trio_data(r, 0, 1),
          "with the same build the two play");
    /* The room's maker drops out and returns with another build: now it is the later one. */
    r->t[0]->ops->logout(r->t[0]);
    trio_spin(r);
    CHECK(trio_heard(r, 1, NK_LOBBY_DISCONNECT, 0), "a visible player's leave is heard");
    nk_relay_client_set_room_tag(r->c[0], &k_newer, true, true);
    CHECK(r->t[0]->ops->login(r->t[0], r->mac[0], "PlayerA", "ULUS10391") == NK_NET_OK, "the maker is back");
    r->pdp[0] = r->t[0]->ops->pdp_open(r->t[0], 0x1000u);
    trio_spin(r);
    trio_join(r, 0);
    CHECK(trio_in_hiding(r, 0, 0u, NK_ROOM_OTHER_BUILD) && r->n[1] == 0u && trio_apart(r, 0, 1),
          "and is hidden, though its address was a player's before");
    trio_stop(r);
}

/* A login starts afresh: who was hidden in the last session's room is not hidden before a room is asked
 * for, so what the game sends then goes out.
 * MUTANT: rc_login keeps the last room's players (room_forget). */
static void test_room_rule_login_forgets_the_last_room(void) {
    Trio *r = trio_start(&k_ours, &k_newer, &k_ours);
    trio_join(r, 0);
    trio_join(r, 1);
    CHECK(trio_in_hiding(r, 1, 0u, NK_ROOM_OTHER_BUILD) && trio_apart(r, 0, 1), "another build is hidden");
    for (int i = 0; i < 2; i++) {
        r->t[i]->ops->logout(r->t[i]);
        trio_spin(r);
        CHECK(r->t[i]->ops->login(r->t[i], r->mac[i], "Again", "ULUS10391") == NK_NET_OK, "player %d is back", i);
        r->pdp[i] = r->t[i]->ops->pdp_open(r->t[i], 0x1000u);
        trio_spin(r);
    }
    CHECK(trio_data(r, 1, 0) && trio_data(r, 0, 1), "after a new login nobody of the last room is hidden");
    trio_stop(r);
}

/* A PPSSPP server names players by IP address, so two at one address share a peer id. A leave of the
 * hidden one must not take the visible one along, nor open the hidden one's traffic. */
static void test_room_rule_shared_peer_id(void) {
    Trio *r = trio_start(&k_ours, &k_ours, &k_newer);
    trio_join(r, 0);
    trio_join(r, 1);
    CHECK(trio_in(r, 1, 1u), "two players who match");
    LobbyPeer *const to = &r->srv.peers[1];
    LobbyPeer other = r->srv.peers[0];
    const uint32_t id = other.peer_id;
    memcpy(other.mac, r->mac[2], 6u);
    nk_room_tag_put((uint8_t *)other.nick, &k_newer);
    for (int i = 0; i < 3; i++) r->n[i] = 0u;
    srv_send_s2c_connect(to, &other);
    srv_send_s2c_disconnect(to, id);
    trio_spin(r);
    CHECK(r->n[1] == 0u && trio_data(r, 0, 1) && !trio_data(r, 2, 1), "the hidden one came and went");
    srv_send_s2c_disconnect(to, id);
    trio_spin(r);
    CHECK(r->n[1] == 1u && r->ev[1][0].kind == NK_LOBBY_DISCONNECT && r->ev[1][0].peer_id == id,
          "the next leave is the visible one's");

    /* The visible one's leave was taken for the hidden one's, and it returns with another build: the
     * game hears that the player it still lists is gone. */
    other = r->srv.peers[0];
    srv_send_s2c_connect(to, &other);
    trio_spin(r);
    r->n[1] = 0u;
    nk_room_tag_put((uint8_t *)other.nick, &k_newer);
    other.peer_id = id + 50u;
    srv_send_s2c_connect(to, &other);
    trio_spin(r);
    CHECK(r->n[1] == 1u && r->ev[1][0].kind == NK_LOBBY_DISCONNECT && r->ev[1][0].peer_id == id && !trio_data(r, 0, 1),
          "a visible player who comes back with another build is gone for the game");
    trio_stop(r);
}

/* aemu_postoffice's own lobby keeps the nickname up to its zero byte, so every player reads as one
 * with no tag: all play together while the switch is on, whatever their build, and nobody with one
 * whose switch is off. */
static void test_room_rule_server_that_cuts_the_field(void) {
    Trio *r = trio_start_choice(&k_ours, &k_newer, &k_ours, 4u, 0u);
    r->srv.cuts_names = 1;
    trio_join(r, 0);
    trio_join(r, 1);
    CHECK(trio_in(r, 1, 1u) && trio_heard(r, 0, NK_LOBBY_CONNECT, 1), "games of two builds meet: nobody can tell");
    trio_join(r, 2);
    CHECK(trio_in_hiding(r, 2, 0u, NK_ROOM_TAGGED_ONLY), "with the switch off a game sees nobody");
    trio_stop(r);
}

/* The client remembers 64 players of a room. One who has left makes room for the next, not one who still
 * plays. */
static void test_room_rule_many_come_and_go(void) {
    Trio *r = trio_start(&k_newer, &k_newer, &k_newer);
    trio_join(r, 0);
    trio_join(r, 1);
    LobbyPeer crowd;
    memset(&crowd, 0, sizeof crowd);
    memcpy(crowd.nick, "Crowd", 6u);
    memcpy(crowd.mac, r->mac[0], 6u);
    nk_room_tag_put((uint8_t *)crowd.nick, &k_newer);
    for (unsigned i = 0u; i < 70u; i++) {
        crowd.mac[4] = (uint8_t)i;
        crowd.peer_id = 1000u + i;
        srv_send_s2c_connect(&r->srv.peers[0], &crowd);
        srv_send_s2c_disconnect(&r->srv.peers[0], crowd.peer_id);
        r->n[0] = 0u;
        if (i % 8u == 7u) trio_spin(r);
    }
    trio_spin(r);
    CHECK(trio_data(r, 1, 0) && trio_data(r, 0, 1), "the player who was there before them is still heard");
    trio_stop(r);
}

/* More members than the event queue and the client's list hold: every name is still judged, and hidden
 * ones never cost a visible one its place. */
static void test_room_rule_crowded_room(void) {
    Trio *r = trio_start(&k_ours, &k_ours, &k_ours);
    trio_join(r, 0);
    LobbyPeer member;
    memset(&member, 0, sizeof member);
    memcpy(member.nick, "Crowd", 6u);
    memcpy(member.mac, r->mac[0], 6u);
    nk_room_tag_put((uint8_t *)member.nick, &k_newer);
    r->srv.hold_bssid = 1;
    CHECK(r->t[1]->ops->connect(r->t[1], k_room) == NK_NET_OK, "the join is sent");
    r->n[1] = 0u;
    trio_spin(r);
    for (unsigned i = 0u; i < 200u; i++) {
        member.mac[4] = (uint8_t)i;
        member.peer_id = 1000u + i;
        if (i == 100u) memcpy(member.mac, r->mac[2], 6u); /* player C, whose tag they carry here */
        srv_send_s2c_connect(&r->srv.peers[1], &member);
        member.mac[5] = 0x77u;
    }
    r->srv.hold_bssid = 0;
    srv_send_s2c_bssid(&r->srv.peers[1], r->srv.group_bssid);
    for (int step = 0; step < 3; step++) trio_spin(r);
    CHECK(trio_in_hiding(r, 1, 1u, NK_ROOM_OTHER_BUILD) && r->t[1]->ops->events_dropped(r->t[1]) == 0u,
          "of 201 members it hears of the one who matches");
    CHECK(trio_data(r, 0, 1) && trio_data(r, 1, 0) && !trio_data(r, 2, 1), "and plays with that one alone");
    trio_stop(r);
}

/* A relay passes a datagram or a stream connect to any address, whatever room its sender is in: this
 * test's server does, as a public one does. So the client keeps the edge of the room itself (review of
 * 27 December, finding 2): a player who has left the room is out of it, for the one who left and for
 * those who stayed, with the room rule or without it. What was sent before the leave still arrives.
 * MUTANT: room_hears and room_answers without `left` and `wants_room` -- "out of the room" passes. */
static void test_out_of_the_room(void) {
    static const uint8_t other_room[8] = {'O', 'T', 'H', 'E', 'R', '0', '1', 0};
    for (int rule = 0; rule < 2; rule++) {
        const char *const what = rule ? "with the room rule" : "without the room rule";
        Trio *r = rule ? trio_start(&k_ours, &k_ours, &k_ours) : trio_start(NULL, NULL, NULL);
        trio_join(r, 0);
        trio_join(r, 1);
        trio_join(r, 2);
        CHECK(trio_data(r, 1, 0) && trio_data(r, 0, 1), "%s: in the room data passes", what);

        /* B's last datagram and its leave, before anybody else has a turn. */
        for (int i = 0; i < 3; i++) r->n[i] = 0u;
        CHECK(r->t[1]->ops->pdp_send(r->t[1], r->pdp[1], r->mac[0], 0x1000u, "last", 4u) == NK_NET_OK &&
                  r->t[1]->ops->disconnect(r->t[1]) == NK_NET_OK, "%s: B sends and leaves at once", what);
        trio_spin(r);
        uint8_t mac[6], buf[8];
        uint16_t port;
        uint32_t len = 0u;
        CHECK(r->t[0]->ops->pdp_recv(r->t[0], r->pdp[0], mac, &port, buf, sizeof buf, &len) == NK_NET_OK && len == 4u &&
                  memcmp(buf, "last", 4u) == 0, "%s: what B sent before it left still arrives", what);
        CHECK(trio_heard(r, 0, NK_LOBBY_DISCONNECT, 1) && trio_heard(r, 2, NK_LOBBY_DISCONNECT, 1),
              "%s: those who stayed hear the leave", what);
        CHECK(trio_apart(r, 0, 1) && trio_apart(r, 2, 1),
              "%s: out of the room no datagram and no new stream passes, whoever starts", what);
        CHECK(trio_data(r, 0, 2) && trio_data(r, 2, 0), "%s: the two who stayed still play", what);

        CHECK(r->t[1]->ops->connect(r->t[1], other_room) == NK_NET_OK, "%s: B asks for another room", what);
        trio_spin(r);
        CHECK(r->srv.peers[1].in_group && trio_apart(r, 0, 1) && trio_apart(r, 2, 1),
              "%s: from another room nothing passes either", what);

        CHECK(r->t[1]->ops->disconnect(r->t[1]) == NK_NET_OK, "%s: B leaves that room", what);
        trio_spin(r);
        trio_join(r, 1);
        CHECK(!trio_apart(r, 0, 1) && trio_data(r, 1, 2) && trio_data(r, 2, 1),
              "%s: back in the room everything passes again", what);
        trio_stop(r);
    }
}

/* Two players behind one address have one peer id on a PPSSPP server, and a leave names the id alone:
 * nobody can tell which of the two left, so both are heard until both have left. */
static void test_out_of_the_room_shared_peer_id(void) {
    Trio *r = trio_start(&k_ours, &k_ours, &k_ours);
    trio_join(r, 0);
    trio_join(r, 1);
    LobbyPeer *const to = &r->srv.peers[1];
    LobbyPeer other = r->srv.peers[2];
    const uint32_t id = r->srv.peers[0].peer_id;
    other.peer_id = id;
    srv_send_s2c_connect(to, &other);
    trio_spin(r);
    CHECK(trio_data(r, 0, 1) && trio_data(r, 2, 1), "shared id: both players are heard");
    srv_send_s2c_disconnect(to, id);
    trio_spin(r);
    CHECK(trio_data(r, 0, 1) && trio_data(r, 2, 1), "shared id: after one leave both are still heard");
    srv_send_s2c_disconnect(to, id);
    trio_spin(r);
    CHECK(!trio_data(r, 0, 1) && !trio_data(r, 2, 1), "shared id: after the second leave neither is");
    trio_stop(r);
}

/* A relay that acknowledges a stream with another peer than the socket asked for, or accepted (review of
 * 27 December, finding 14): the stream is not established on that side. A connect ends as refused, which
 * the game reads as SCE_NET_ADHOC_ERROR_CONNECTION_REFUSED; an accept never reaches the game.
 * MUTANT: pump_ptp_socket takes any acknowledgement -- "is not established". */
static void test_ptp_ack_names_the_peer(void) {
    static const char *const names[] = {"", "another MAC to the connector", "another port to the connector",
                                        "another MAC to the acceptor", "another port to the acceptor"};
    for (int lie = WRONG_ACK_NONE; lie <= WRONG_ACK_ACCEPTOR_PORT; lie++) {
        Trio *r = trio_start(NULL, NULL, NULL);
        trio_join(r, 0);
        trio_join(r, 1);
        const int listener = r->t[0]->ops->ptp_listen(r->t[0], 0x2000u, 2);
        trio_spin(r);
        r->srv.wrong_ack = lie;
        const int stream = r->t[1]->ops->ptp_open(r->t[1], 0x2001u, r->mac[0], 0x2000u);
        CHECK(listener >= 0 && stream >= 0, "ack: a listener and a connect");
        int poll = 0;
        for (int turn = 0; turn < 6 && poll == 0; turn++) {
            trio_spin(r);
            poll = r->t[1]->ops->ptp_connect_poll(r->t[1], stream);
        }
        uint8_t mac[6];
        uint16_t port = 0u;
        const bool pending = r->t[0]->ops->ptp_accept_pending(r->t[0], listener);
        if (lie == WRONG_ACK_NONE) {
            const int child = r->t[0]->ops->ptp_accept(r->t[0], listener, mac, &port);
            CHECK(poll == 1 && pending && child >= 0 && memcmp(mac, r->mac[1], 6u) == 0 && port == 0x2001u,
                  "ack: an honest acknowledgement establishes both ends (poll %d, accept %d)", poll, child);
        } else if (lie <= WRONG_ACK_CONNECTOR_PORT) {
            uint32_t sent = 0u;
            CHECK(poll == NK_NET_CONNECTION_REFUSED && r->t[1]->ops->ptp_is_dead(r->t[1], stream) &&
                      r->t[1]->ops->ptp_send(r->t[1], stream, "x", 1u, &sent) == NK_NET_DEAD,
                  "ack: with %s the connect is not established: it ends as refused (poll %d)", names[lie], poll);
            CHECK(strstr(nk_relay_client_last_error(r->c[1]), "another peer") != NULL, "ack: and the client says why");
        } else {
            CHECK(!pending && r->t[0]->ops->ptp_accept(r->t[0], listener, mac, &port) == NK_NET_AGAIN,
                  "ack: with %s the accept is not established: the game never hears of it", names[lie]);
            for (int turn = 0; turn < 6 && !r->t[1]->ops->ptp_is_dead(r->t[1], stream); turn++) trio_spin(r);
            CHECK(r->t[1]->ops->ptp_is_dead(r->t[1], stream), "ack: and the connector's stream ends with it");
        }
        r->srv.wrong_ack = WRONG_ACK_NONE;
        trio_stop(r);
    }
}

/* A connection to 127.0.0.1:port that the caller writes to by hand. */
static TSock t_connect_loopback(uint16_t port) {
    TSock s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == T_INV) return T_INV;
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(port);
    if (connect(s, (struct sockaddr *)&sa, sizeof sa) != 0) {
        t_close(s);
        return T_INV;
    }
    t_nonblock(s);
    return s;
}

/* The sender a relay names is taken on trust by nobody (the same kind as the review's findings, found by
 * reading): a datagram or a stream connect whose sender is a group address, no address, or has no port
 * never reaches the game. The sender here is a bare connection that opens with such an address, which
 * this test's server passes on as a public relay would.
 * MUTANT: parse_pdp_rx and the listener without relay_peer_ok -- the game receives from ff:ff:ff:ff:ff:ff. */
static void test_frames_from_nobody(void) {
    static const struct { const char *what; uint8_t mac[6]; uint16_t port; bool taken; } senders[] = {
        {"a console", {0x02, 0x55, 0x44, 0x33, 0x22, 0x11}, 0x1234u, true},
        {"the all-ones address", {0xff, 0xff, 0xff, 0xff, 0xff, 0xff}, 0x1234u, false},
        {"a group address", {0x03, 0x00, 0x5e, 0x00, 0x00, 0x01}, 0x1234u, false},
        {"no address", {0, 0, 0, 0, 0, 0}, 0x1234u, false},
        {"no port", {0x02, 0x55, 0x44, 0x33, 0x22, 0x12}, 0u, false},
    };
    for (size_t i = 0u; i < sizeof senders / sizeof senders[0]; i++) {
        /* The player has asked for no room, so nothing is judged by the room: only the sender is. */
        Trio *r = trio_start(NULL, NULL, NULL);
        const uint16_t wire_from = nk_relay_port_out(senders[i].port, NK_RELAY_PORT_OFFSET);
        const uint16_t wire_to = nk_relay_port_out(0x1000u, NK_RELAY_PORT_OFFSET);
        const uint16_t wire_listen = nk_relay_port_out(0x2000u, NK_RELAY_PORT_OFFSET);
        const int listener = r->t[0]->ops->ptp_listen(r->t[0], 0x2000u, 2);
        trio_spin(r);
        uint8_t init[NK_RELAY_INIT_SIZE], hdr[NK_RELAY_PDP_HEADER_SIZE];
        TSock pdp = t_connect_loopback(r->srv.data_port), ptp = t_connect_loopback(r->srv.data_port);
        bool sent = pdp != T_INV && ptp != T_INV && listener >= 0 &&
                    nk_relay_init(init, NK_RELAY_INIT_PDP, senders[i].mac, wire_from, NULL, 0u) == sizeof init &&
                    t_send_all(pdp, init, sizeof init) &&
                    nk_relay_pdp_header(hdr, r->mac[0], wire_to, 4u) == sizeof hdr && t_send_all(pdp, hdr, sizeof hdr) &&
                    t_send_all(pdp, (const uint8_t *)"data", 4u);
        sent = sent && nk_relay_init(init, NK_RELAY_INIT_PTP_CONNECT, senders[i].mac, wire_from, r->mac[0], wire_listen) ==
                           sizeof init && t_send_all(ptp, init, sizeof init);
        for (int turn = 0; turn < 4; turn++) trio_spin(r);
        uint8_t mac[6], buf[8];
        uint16_t port = 0u;
        uint32_t len = 0u;
        const int got = r->t[0]->ops->pdp_recv(r->t[0], r->pdp[0], mac, &port, buf, sizeof buf, &len);
        const bool pending = r->t[0]->ops->ptp_accept_pending(r->t[0], listener);
        if (senders[i].taken)
            CHECK(sent && got == NK_NET_OK && len == 4u && memcmp(mac, senders[i].mac, 6u) == 0 && port == senders[i].port &&
                      pending, "from %s: the datagram arrives and the stream connect is there to accept (%d, %d)",
                  senders[i].what, got, (int)pending);
        else
            CHECK(sent && got == NK_NET_AGAIN && !pending,
                  "from %s: neither the datagram nor the stream connect reaches the game (%d, %d)", senders[i].what, got,
                  (int)pending);
        t_close(pdp);
        t_close(ptp);
        trio_stop(r);
    }
}

static void test_bad_server_frames_fail_closed(void) {
    NkAdhocRelayConfig bad = {"", 0, 0, NK_RELAY_PORT_OFFSET};
    CHECK(nk_relay_client_create(&bad) == NULL, "empty host rejected");
    CHECK(nk_relay_client_create(NULL) == NULL, "NULL config rejected");

    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "client created for hostile frame test");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 5};
    CHECK(t->ops->login(t, mac, "Tester", "ULUS10000") == NK_NET_OK, "login queued");
    TSock accepted = T_INV;
    for (int i = 0; i < 40 && accepted == T_INV; i++) {
        accepted = accept(ls, NULL, NULL);
        t->ops->pump(t);
    }
    CHECK(accepted != T_INV, "hostile test server accepted lobby client");
    /* Send forbidden S2C opcode 0x01 (LOGIN) -- client must mark lobby dead cleanly. */
    const uint8_t bad_op = 0x01u;
    t_send_all(accepted, &bad_op, 1u);
    for (int i = 0; i < 20; i++) t->ops->pump(t);
    CHECK(!nk_relay_client_lobby_connected(c), "lobby session fails closed on invalid opcode");
    const uint8_t grp[8] = {'T', 'E', 'S', 'T', '0', '0', '1', 0};
    CHECK(t->ops->connect(t, grp) == NK_NET_DEAD, "subsequent connect refused after dead lobby");
    t_close(accepted);

    /* Open PDP channel and inject oversized (> NK_RELAY_PDP_MAX) frame: client must close/dead. */
    t_close(ls);
    lp = 0u;
    ls = t_listen_loopback(&lp);
    cfg.lobby_port = lp;
    NkAdhocRelayClient *c2 = nk_relay_client_create(&cfg);
    CHECK(c2 != NULL, "second client created for PDP overflow test");
    NkAdhocTransport *t2 = nk_relay_client_transport(c2);
    CHECK(t2->ops->login(t2, mac, "Tester2", "ULUS10000") == NK_NET_OK, "c2 login");
    TSock acc_lobby = T_INV, acc_data = T_INV;
    const int pdp = t2->ops->pdp_open(t2, 0x1000u);
    CHECK(pdp >= 0, "c2 pdp opened");
    for (int i = 0; i < 60 && (acc_lobby == T_INV || acc_data == T_INV); i++) {
        if (acc_lobby == T_INV) acc_lobby = accept(ls, NULL, NULL);
        if (acc_data == T_INV) acc_data = accept(ds, NULL, NULL);
        t2->ops->pump(t2);
    }
    CHECK(acc_data != T_INV, "hostile server accepted data channel");
    uint8_t bad_pdp[NK_RELAY_PDP_HEADER_SIZE];
    memset(bad_pdp, 0, sizeof bad_pdp);
    memcpy(bad_pdp, mac, 6);
    put16le(bad_pdp + 8, nk_relay_port_out(0x1000u, NK_RELAY_PORT_OFFSET));
    put32le(bad_pdp + 10, NK_RELAY_PDP_MAX + 1u);
    t_send_all(acc_data, bad_pdp, sizeof bad_pdp);
    for (int i = 0; i < 20; i++) t2->ops->pump(t2);
    uint8_t out_mac[6], out_buf[16];
    uint16_t out_port = 0u;
    uint32_t out_len = 0u;
    CHECK(t2->ops->pdp_recv(t2, pdp, out_mac, &out_port, out_buf, sizeof out_buf, &out_len) ==
              NK_NET_DEAD,
          "oversized PDP header fails closed cleanly with NK_NET_DEAD");
    t_close(acc_lobby);
    t_close(acc_data);
    t_close(ls);
    t_close(ds);
    nk_relay_client_destroy(c2);
    nk_relay_client_destroy(c);
}

/* Accepts one connection from the client, non-blocking; T_INV after a second. */
static TSock accept_from(TSock listener, NkAdhocTransport *t) {
    TSock s = T_INV;
    for (int i = 0; i < 200 && s == T_INV; i++) {
        s = accept(listener, NULL, NULL);
        t->ops->pump(t);
        if (s == T_INV) test_sleep_ms(5u);
    }
    if (s != T_INV) t_nonblock(s);
    return s;
}

/* The server's side of one connection, read by a thread of its own until it ends. */
typedef struct Sink {
    TSock fd;
    size_t got;
    int closed;
} Sink;

static void sink_run(Sink *s) {
    static uint8_t bytes[65536];
    const uint64_t end = test_now_ms() + 1500u;
    while (!s->closed && test_now_ms() < end) {
        const size_t n = t_drain(s->fd, bytes, 0u, sizeof bytes, &s->closed);
        s->got += n;
        if (n == 0u) test_sleep_ms(1u);
    }
}
#ifdef _WIN32
static DWORD WINAPI sink_thread(LPVOID arg) {
    sink_run((Sink *)arg);
    return 0u;
}
#else
static void *sink_thread(void *arg) {
    sink_run((Sink *)arg);
    return NULL;
}
#endif

enum { CLOSE_PDP, CLOSE_PTP, CLOSE_LEAVE };

/* A client in a room whose one socket holds all it takes: the server at its other end reads nothing. */
typedef struct {
    TSock ls, ds, lobby, data;
    NkAdhocRelayClient *c;
    NkAdhocTransport *t;
    int sock;
    size_t want; /* every byte the client was given for the socket */
} Full;
static const uint8_t FULL_TO[6] = {0x02, 1, 2, 3, 4, 6};

static bool full_begin(Full *f, const char *what, bool ptp, bool small_window) {
    uint16_t lp = 0u, dp = 0u;
    f->ls = t_listen_loopback(&lp);
    f->ds = t_listen_loopback(&dp);
    int small = 4096;
    if (small_window) (void)setsockopt(f->ds, SOL_SOCKET, SO_RCVBUF, (const char *)&small, sizeof small);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    f->c = nk_relay_client_create(&cfg);
    CHECK(f->c != NULL, "%s: client", what);
    NkAdhocTransport *t = f->t = nk_relay_client_transport(f->c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 5};
    CHECK(t->ops->login(t, mac, "Tester", "ULUS10000") == NK_NET_OK, "%s: login", what);
    f->lobby = accept_from(f->ls, t);
    f->sock = ptp ? t->ops->ptp_open(t, 0x1000u, FULL_TO, 0x1000u) : t->ops->pdp_open(t, 0x1000u);
    f->data = accept_from(f->ds, t);
    CHECK(f->lobby != T_INV && f->data != T_INV && f->sock >= 0, "%s: connected", what);
    if (f->data == T_INV || f->sock < 0) return false;
    static uint8_t block[NK_RELAY_PDP_MAX];
    f->want = NK_RELAY_INIT_SIZE;
    if (ptp) { /* the other end accepted: its MAC, and its port as the client's opening packet carries it */
        uint8_t note[NK_RELAY_PTP_CONNECT_SIZE] = {0x02, 1, 2, 3, 4, 6, 0, 0, 0, 0};
        put16le(note + 8, nk_relay_port_out(0x1000u, NK_RELAY_PORT_OFFSET));
        t_send_all(f->data, note, sizeof note);
        int up = 0;
        for (int i = 0; i < 200 && up == 0; i++) {
            up = t->ops->ptp_connect_poll(t, f->sock);
            if (up == 0) test_sleep_ms(1u);
        }
        CHECK(up == 1, "%s: the stream opens", what);
    }
    /* Until the client itself holds a full buffer. */
    int rc = NK_NET_OK;
    for (unsigned i = 0u; i < 4096u && rc == NK_NET_OK; i++) {
        uint32_t sent = 0u;
        rc = ptp ? t->ops->ptp_send(t, f->sock, block, sizeof block, &sent)
                 : t->ops->pdp_send(t, f->sock, FULL_TO, 0x1000u, block, sizeof block);
        if (rc == NK_NET_OK)
            f->want += ptp ? NK_RELAY_PTP_DATA_HEADER_SIZE + sent : NK_RELAY_PDP_HEADER_SIZE + sizeof block;
    }
    CHECK(rc == NK_NET_AGAIN, "%s: the client's buffer is full (%u bytes sent)", what, (unsigned)f->want);
    return true;
}

static void full_end(Full *f) {
    t_close(f->data);
    t_close(f->lobby);
    t_close(f->ls);
    t_close(f->ds);
    nk_relay_client_destroy(f->c);
}

/* A socket closed with more queued than the system takes at once still sends all of it (#5894): a
 * PDP or a PTP socket of a game that goes on, or a PDP socket still open when the game leaves. */
static void test_close_sends_what_waits(int mode) {
    const bool leave = mode == CLOSE_LEAVE, ptp = mode == CLOSE_PTP;
    const char *what = leave ? "leave" : (ptp ? "PTP close" : "PDP close");
    Full f;
    /* A small window: the client's own buffers have to hold the rest. Not when leaving, where all of
     * it has to go within the logout's limit. */
    if (full_begin(&f, what, ptp, !leave)) {
        NkAdhocTransport *t = f.t;
        const int sock = f.sock;
        const size_t want = f.want;
        /* Something the game never reads is on the socket too: a plain close would be a reset. */
        uint8_t unread[NK_RELAY_PDP_HEADER_SIZE];
        (void)nk_relay_pdp_header(unread, FULL_TO, 0x1000u, 0u);
        t_send_all(f.data, unread, sizeof unread);
        Sink sink = {f.data, 0u, 0};
        if (leave) {
            /* The logout itself waits for the bytes, so the server reads beside it. */
#ifdef _WIN32
            HANDLE th = CreateThread(NULL, 0u, sink_thread, &sink, 0u, NULL);
            const bool started = th != NULL;
#else
            pthread_t th;
            const bool started = pthread_create(&th, NULL, sink_thread, &sink) == 0;
#endif
            CHECK(started, "%s: the server's thread", what);
            CHECK(t->ops->logout(t) == NK_NET_OK, "%s: left at once", what);
            if (started) {
#ifdef _WIN32
                WaitForSingleObject(th, INFINITE);
                CloseHandle(th);
#else
                pthread_join(th, NULL);
#endif
            }
        } else {
            CHECK((ptp ? t->ops->ptp_close(t, sock) : t->ops->pdp_close(t, sock)) == NK_NET_OK,
                  "%s: closed at once", what);
            CHECK((ptp ? t->ops->ptp_open(t, 0x1000u, FULL_TO, 0x1000u) : t->ops->pdp_open(t, 0x1000u)) >= 0,
                  "%s: the port is free again", what);
            static uint8_t bytes[65536];
            const uint64_t end = test_now_ms() + 1500u;
            while (!sink.closed && test_now_ms() < end) {
                const size_t n = t_drain(f.data, bytes, 0u, sizeof bytes, &sink.closed);
                sink.got += n;
                t->ops->pump(t);
                if (n == 0u) test_sleep_ms(1u);
            }
        }
        CHECK(sink.closed && sink.got == want,
              "%s: the server gets everything, then the end (%u of %u bytes)", what, (unsigned)sink.got,
              (unsigned)want);
    }
    full_end(&f);
}

enum { OFFLINE_PUMP, OFFLINE_SHUTDOWN, OFFLINE_CLOSE, OFFLINE_CLOSED_BEFORE, OFFLINE_LEAVE, OFFLINE_WAYS };

/* Go offline (#4959) with a full socket: from then on the server gets nothing, neither what the client
 * holds nor what the system has not sent yet, whichever way the client meets the switch. `arrived` had
 * left before it. */
static void test_offline_drops_what_waits(int way, bool ptp) {
    static const char *const ways[OFFLINE_WAYS] = {"pump", "end of the session", "close", "socket closed before",
                                                   "leave"};
    char what[64];
    snprintf(what, sizeof what, "offline, %s, %s", ptp ? "PTP" : "PDP", ways[way]);
    Full f;
    if (full_begin(&f, what, ptp, true)) {
        NkAdhocTransport *t = f.t;
        const uint8_t group[NK_RELAY_GROUP_LEN] = "ROOM";
        CHECK(t->ops->connect(t, group) == NK_NET_OK, "%s: asked for a room", what);
        if (way == OFFLINE_CLOSED_BEFORE)
            (void)(ptp ? t->ops->ptp_close(t, f.sock) : t->ops->pdp_close(t, f.sock));
        test_sleep_ms(20u);
        const size_t arrived = t_waiting(f.data), told = t_waiting(f.lobby);
        CHECK(arrived < f.want, "%s: bytes wait on this side (%u of %u arrived)", what, (unsigned)arrived,
              (unsigned)f.want);
        nk_offline_force_for_test(true);
        if (way == OFFLINE_SHUTDOWN) nk_relay_client_shutdown(f.c, "test");
        if (way == OFFLINE_CLOSE) (void)(ptp ? t->ops->ptp_close(t, f.sock) : t->ops->pdp_close(t, f.sock));
        if (way == OFFLINE_LEAVE) {
            const uint64_t begin = test_now_ms();
            (void)t->ops->logout(t);
            CHECK(test_now_ms() - begin < 200u, "%s: it does not wait for bytes that are never sent", what);
        }
        t->ops->pump(t);
        Sink sink = {f.data, 0u, 0};
        static uint8_t bytes[65536];
        const uint64_t end = test_now_ms() + 500u;
        while (!sink.closed && test_now_ms() < end) {
            const size_t n = t_drain(f.data, bytes, 0u, sizeof bytes, &sink.closed);
            sink.got += n;
            t->ops->pump(t);
            if (n == 0u) test_sleep_ms(1u);
        }
        CHECK(sink.closed && sink.got <= arrived, "%s: %u bytes went out after the switch (closed %d)", what,
              (unsigned)(sink.got > arrived ? sink.got - arrived : 0u), sink.closed);
        uint8_t late[256];
        int lobby_closed = 0;
        size_t lobby = 0u;
        for (int i = 0; i < 100 && !lobby_closed; i++) {
            lobby = t_drain(f.lobby, late, lobby, sizeof late, &lobby_closed);
            test_sleep_ms(1u);
        }
        /* Going offline ends the connection with a reset (sock_close_fd). Windows then throws away
         * what this side had received but not read, and Linux keeps it, so fewer bytes than had
         * arrived are right too. More would have been sent after the switch. */
        CHECK(lobby_closed && lobby <= told, "%s: the lobby ends with no word after the switch (%u bytes of %u)",
              what, (unsigned)lobby, (unsigned)told);
        nk_offline_force_for_test(false);
    }
    full_end(&f);
}

/* A login that waits for its connection when the switch goes on is never sent. The server's queue is full,
 * so the connection is not up yet, and there is room again right after the switch: the system would then
 * finish the connection by itself, after a second. */
static void test_offline_drops_a_waiting_login(void) {
#ifdef _WIN32
    printf("SKIP offline, waiting login: Windows refuses a connection to a full queue\n");
#else
    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    CHECK(listen(ls, 0) == 0, "waiting login: a short queue");
    TSock fill[8];
    for (unsigned i = 0u; i < 8u; i++) {
        struct sockaddr_in to;
        memset(&to, 0, sizeof to);
        to.sin_family = AF_INET;
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        to.sin_port = htons(lp);
        fill[i] = socket(AF_INET, SOCK_STREAM, 0);
        t_nonblock(fill[i]);
        (void)connect(fill[i], (struct sockaddr *)&to, sizeof to);
    }
    test_sleep_ms(20u);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 5};
    CHECK(t->ops->login(t, mac, "Tester", "ULUS10000") == NK_NET_OK, "waiting login: login");
    test_sleep_ms(20u);
    t->ops->pump(t);
    CHECK(!nk_relay_client_lobby_connected(c) && !nk_relay_client_lobby_dead(c), "waiting login: it waits");
    nk_offline_force_for_test(true);
    for (unsigned i = 0u; i < 8u; i++) t_close(fill[i]);
    size_t got = 0u;
    const uint64_t end = test_now_ms() + 1800u;
    while (got == 0u && test_now_ms() < end) {
        t->ops->pump(t);
        TSock lobby = accept(ls, NULL, NULL);
        if (lobby == T_INV) {
            test_sleep_ms(5u);
            continue;
        }
        t_nonblock(lobby);
        for (int i = 0; i < 20; i++) {
            uint8_t bytes[256];
            t->ops->pump(t);
            got += t_drain(lobby, bytes, 0u, sizeof bytes, NULL);
            test_sleep_ms(1u);
        }
        t_close(lobby);
    }
    CHECK(got == 0u, "waiting login: %u bytes went out after the switch", (unsigned)got);
    nk_offline_force_for_test(false);
    nk_relay_client_destroy(c);
    t_close(ls);
    t_close(ds);
#endif
}

/* Local play's refusal (#5896) counts as one only from a server that then ends the lobby, and not
 * inside a group, where a chat comes from a player. */
static void test_login_refusal(bool in_group) {
    const char *what = in_group ? "refusal text in a group" : "refused login";
    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "%s: client", what);
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 5};
    CHECK(t->ops->login(t, mac, "Tester", "ULUS10000") == NK_NET_OK, "%s: login", what);
    TSock lobby = accept_from(ls, t);
    CHECK(lobby != T_INV, "%s: connected", what);
    if (lobby != T_INV) {
        uint8_t bssid[NK_LOBBY_S2C_CONNECT_BSSID_SIZE] = {NK_LOBBY_CONNECT_BSSID, 2, 0, 0, 0, 0, 1};
        uint8_t no[NK_LOBBY_S2C_CHAT_SIZE];
        (void)nk_lobby_login_refusal(no, NK_LOBBY_REFUSED_SAME_ADDRESS);
        if (in_group) {
            const uint8_t group[NK_RELAY_GROUP_LEN] = "ROOM";
            CHECK(t->ops->connect(t, group) == NK_NET_OK, "%s: asked for the room", what);
            t_send_all(lobby, bssid, sizeof bssid);
        }
        t_send_all(lobby, no, sizeof no);
        for (int i = 0; i < 20; i++) {
            t->ops->pump(t);
            test_sleep_ms(1u);
        }
        CHECK(!nk_relay_client_lobby_dead(c) && nk_relay_client_login_refused(c) == NK_LOBBY_NOT_REFUSED,
              "%s: nothing is refused while the lobby is up", what);
        t_close(lobby);
        for (int i = 0; i < 200 && !nk_relay_client_lobby_dead(c); i++) {
            t->ops->pump(t);
            test_sleep_ms(1u);
        }
        CHECK(nk_relay_client_login_refused(c) ==
                  (in_group ? NK_LOBBY_NOT_REFUSED : NK_LOBBY_REFUSED_SAME_ADDRESS),
              "%s: what the player is told", what);

        /* The next login is not refused, and its lobby then goes for another reason. */
        CHECK(t->ops->login(t, mac, "Tester", "ULUS10000") == NK_NET_OK, "%s: login again", what);
        lobby = accept_from(ls, t);
        CHECK(lobby != T_INV, "%s: connected again", what);
        t_close(lobby);
        for (int i = 0; i < 200 && !nk_relay_client_lobby_dead(c); i++) {
            t->ops->pump(t);
            test_sleep_ms(1u);
        }
        CHECK(nk_relay_client_lobby_dead(c) && nk_relay_client_login_refused(c) == NK_LOBBY_NOT_REFUSED,
              "%s: an old refusal is not told again", what);
    }
    t_close(ls);
    t_close(ds);
    nk_relay_client_destroy(c);
}

/* Turning Online play off while a game runs (#1139): shutdown ends the lobby and every data
 * stream at once, the server sees each connection close, and nothing connects again. */
static void test_shutdown_ends_every_connection(void) {
    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(ls != T_INV && ds != T_INV && c != NULL, "shutdown: server and client ready");
    if (!c) {
        t_close(ls);
        t_close(ds);
        return;
    }
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 9, 8, 7, 6, 5};
    CHECK(t->ops->login(t, mac, "Leaver", "ULUS10000") == NK_NET_OK, "shutdown: login queued");
    const int pdp = t->ops->pdp_open(t, 0x1000u);
    CHECK(pdp >= 0, "shutdown: PDP stream opened");
    TSock lobby = T_INV, data = T_INV;
    for (int i = 0; i < 200 && (lobby == T_INV || data == T_INV); i++) {
        if (lobby == T_INV) lobby = accept(ls, NULL, NULL);
        if (data == T_INV) data = accept(ds, NULL, NULL);
        t->ops->pump(t);
        if (lobby == T_INV || data == T_INV) test_sleep_ms(5u);
    }
    CHECK(lobby != T_INV && data != T_INV, "shutdown: server accepted the lobby and the stream");
    if (lobby != T_INV) t_nonblock(lobby);
    if (data != T_INV) t_nonblock(data);
    for (int i = 0; i < 20; i++) t->ops->pump(t);
    CHECK(nk_relay_client_lobby_connected(c) && !nk_relay_client_lobby_dead(c),
          "shutdown: the lobby is connected before");

    nk_relay_client_shutdown(c, "online play turned off in the launcher");
    CHECK(nk_relay_client_lobby_dead(c) && !nk_relay_client_lobby_connected(c),
          "shutdown: the lobby reads as dead at once");
    CHECK(strcmp(nk_relay_client_last_error(c), "online play turned off in the launcher") == 0,
          "shutdown: the reason is the last error");
    int lobby_closed = 0, data_closed = 0;
    uint8_t sink[512];
    for (int i = 0; i < 200 && (!lobby_closed || !data_closed); i++) {
        if (lobby != T_INV && !lobby_closed) (void)t_drain(lobby, sink, 0u, sizeof sink, &lobby_closed);
        if (data != T_INV && !data_closed) (void)t_drain(data, sink, 0u, sizeof sink, &data_closed);
        if (!lobby_closed || !data_closed) test_sleep_ms(5u);
    }
    CHECK(lobby_closed && data_closed, "shutdown: the server sees the lobby and the stream close");

    static const uint8_t grp[8] = {'T', 'E', 'S', 'T', '0', '0', '1', 0};
    CHECK(t->ops->login(t, mac, "Leaver", "ULUS10000") == NK_NET_DEAD &&
              t->ops->connect(t, grp) == NK_NET_DEAD && t->ops->pdp_open(t, 0x1001u) == NK_NET_DEAD,
          "shutdown: login, a group and a new stream are refused afterwards");
    for (int i = 0; i < 20; i++) t->ops->pump(t);
    TSock again = accept(ls, NULL, NULL);
    TSock again_data = accept(ds, NULL, NULL);
    CHECK(again == T_INV && again_data == T_INV, "shutdown: nothing connects again");
    t_close(again);
    t_close(again_data);
    CHECK(strcmp(nk_relay_client_last_error(c), "online play turned off in the launcher") == 0,
          "shutdown: the reason stays the last error");
    t_close(lobby);
    t_close(data);
    t_close(ls);
    t_close(ds);
    nk_relay_client_destroy(c);
}

/* Pumps the server and both clients a few rounds, with real time for the loopback in between. */
static void pump_rounds(TestServer *s, NkAdhocTransport *a, NkAdhocTransport *b, int rounds) {
    for (int i = 0; i < rounds; i++) {
        srv_pump(s);
        a->ops->pump(a);
        b->ops->pump(b);
        test_sleep_ms(1u);
    }
}

/* Closes the server's side of the open data connection of `kind` that `mac` opened. */
static int srv_drop_stream(TestServer *s, const uint8_t mac[6], int kind) {
    for (int i = 0; i < MAX_SRV_CONNS; i++) {
        DataConn *dc = &s->conns[i];
        if (!dc->active || dc->kind != kind || memcmp(dc->src_mac, mac, 6) != 0) continue;
        t_close(dc->fd);
        dc->fd = T_INV;
        dc->active = 0;
        return 1;
    }
    return 0;
}

/* Sends `text` from one client's PDP socket until the other's receives it; the last receive result. */
static int pdp_roundtrip(TestServer *s, NkAdhocTransport *from, int from_pdp, const uint8_t to_mac[6],
                         uint16_t to_port, NkAdhocTransport *to, int to_pdp, const char *text) {
    uint8_t mac[6], buf[64];
    uint16_t port = 0u;
    uint32_t len = 0u;
    if (from->ops->pdp_send(from, from_pdp, to_mac, to_port, text, (uint32_t)strlen(text)) != NK_NET_OK)
        return -100;
    int rc = NK_NET_AGAIN;
    for (int i = 0; i < 100 && rc == NK_NET_AGAIN; i++) {
        pump_rounds(s, from, to, 1);
        rc = to->ops->pdp_recv(to, to_pdp, mac, &port, buf, sizeof buf, &len);
    }
    return rc == NK_NET_OK && (len != strlen(text) || memcmp(buf, text, len) != 0) ? -101 : rc;
}

/* #5661: while the lobby is up a PDP socket or a PTP listener whose stream the relay ended is opened
 * again, at most every two seconds; a lost lobby is logged in to again on request, and the streams
 * outlive it. The clock is moved on instead of waited for. */
static void test_ended_streams_and_lobby_come_back(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
    CHECK(ca != NULL && cb != NULL, "come back: clients created");
    if (!ca || !cb) return;
    nk_relay_client_set_name_mark(ca, true);
    NkAdhocTransport *a = nk_relay_client_transport(ca), *b = nk_relay_client_transport(cb);
    static const uint8_t mac_a[6] = {0x02, 0xc0, 0, 0, 0, 1}, mac_b[6] = {0x02, 0xc0, 0, 0, 0, 2};
    static const uint8_t grp[8] = {'C', 'O', 'M', 'E', 'B', 'A', 'C', 'K'};
    CHECK(a->ops->login(a, mac_a, "PlayerA", "ULUS10000") == NK_NET_OK &&
              b->ops->login(b, mac_b, "PlayerB", "ULUS10000") == NK_NET_OK, "come back: logins queued");
    const int pa = a->ops->pdp_open(a, 0x1100u), pb = b->ops->pdp_open(b, 0x1200u);
    const int la = a->ops->ptp_listen(a, 0x1300u, 2);
    CHECK(pa >= 0 && pb >= 0 && la >= 0, "come back: sockets open");
    pump_rounds(&srv, a, b, 20);
    CHECK(nk_relay_client_reconnect(ca) == NK_NET_OK && nk_relay_client_lobby_connected(ca),
          "come back: a reconnect while the lobby is up changes nothing");
    CHECK(pdp_roundtrip(&srv, b, pb, mac_a, 0x1100u, a, pa, "before") == NK_NET_OK,
          "come back: a datagram arrives before anything is lost");

    /* The stream ends after more than two seconds: opened again at once, and no call says DEAD. */
    uint8_t m[6], buf[64];
    uint16_t port = 0u;
    uint32_t len = 0u;
    nk_relay_client_advance_clock_for_test(3000u);
    CHECK(srv_drop_stream(&srv, mac_a, 0), "come back: the relay ends A's PDP stream");
    int dead = 0;
    for (int i = 0; i < 40; i++) {
        pump_rounds(&srv, a, b, 1);
        if (a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) == NK_NET_DEAD) dead++;
    }
    CHECK(dead == 0 && nk_relay_client_streams_reopened(ca, &port) == 1u && port == 0x1100u,
          "come back: A's PDP stream is opened again (DEAD %d times, opened again %u, port 0x%x)", dead,
          (unsigned)nk_relay_client_streams_reopened(ca, NULL), (unsigned)port);
    CHECK(pdp_roundtrip(&srv, b, pb, mac_a, 0x1100u, a, pa, "again") == NK_NET_OK,
          "come back: a datagram arrives on the new stream");

    /* It ends again within two seconds: the socket reads as dead until the wait is over. */
    CHECK(srv_drop_stream(&srv, mac_a, 0), "come back: the relay ends the new stream too");
    pump_rounds(&srv, a, b, 20);
    CHECK(a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) == NK_NET_DEAD &&
              a->ops->pdp_send(a, pa, mac_b, 0x1200u, "x", 1u) == NK_NET_DEAD &&
              nk_relay_client_streams_reopened(ca, NULL) == 1u,
          "come back: a stream that ends at once is not opened again at once");
    nk_relay_client_advance_clock_for_test(3000u);
    pump_rounds(&srv, a, b, 20);
    CHECK(pdp_roundtrip(&srv, a, pa, mac_b, 0x1200u, b, pb, "third") == NK_NET_OK &&
              nk_relay_client_streams_reopened(ca, NULL) == 2u,
          "come back: after two seconds it is, and A sends on it");

    /* The listener's stream. */
    CHECK(srv_drop_stream(&srv, mac_a, 1), "come back: the relay ends A's listener");
    pump_rounds(&srv, a, b, 20);
    const int conn = b->ops->ptp_open(b, 0x1400u, mac_a, 0x1300u);
    int acc = NK_NET_AGAIN;
    for (int i = 0; i < 100 && acc == NK_NET_AGAIN; i++) {
        pump_rounds(&srv, a, b, 1);
        acc = a->ops->ptp_accept(a, la, m, &port);
    }
    CHECK(conn >= 0 && acc >= 0 && port == 0x1400u, "come back: A's listener takes a connection again (%d)",
          acc);

    /* A's lobby and its PDP stream are lost together. */
    for (int i = 0; i < 8; i++) {
        if (!srv.peers[i].active || memcmp(srv.peers[i].mac, mac_a, 6) != 0) continue;
        t_close(srv.peers[i].fd);
        srv.peers[i].fd = T_INV;
        srv.peers[i].active = 0;
    }
    CHECK(srv_drop_stream(&srv, mac_a, 0), "come back: the relay ends A's PDP stream with the lobby");
    nk_relay_client_advance_clock_for_test(3000u); /* so only the lobby can keep the stream closed */
    pump_rounds(&srv, a, b, 20);
    CHECK(nk_relay_client_lobby_dead(ca) &&
              a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) == NK_NET_DEAD,
          "come back: with the lobby lost an ended stream stays closed");
    uint32_t sent = 0u;
    CHECK(b->ops->ptp_send(b, conn, "live", 4u, &sent) == NK_NET_OK && sent == 4u,
          "come back: B sends on the PTP stream A still holds");
    CHECK(a->ops->connect(a, grp) == NK_NET_DEAD, "come back: the lost lobby takes no request");
    nk_relay_client_advance_clock_for_test(3000u);
    CHECK(nk_relay_client_reconnect(ca) == NK_NET_OK && a->ops->connect(a, grp) == NK_NET_OK,
          "come back: a new login and a group join are queued");
    NkLobbyEvent ev[8];
    CHECK(pump_take(&srv, a, b, a, ev, 8) == 1u && ev[0].kind == NK_LOBBY_CONNECT_BSSID,
          "come back: the lobby answers the join after the new login");
    unsigned marked = 0u;
    for (size_t j = 0u; j < sizeof srv.peers / sizeof srv.peers[0]; j++)
        marked += srv.peers[j].logged_in && memcmp(srv.peers[j].mac, mac_a, 6) == 0 &&
                  strcmp((const char *)srv.peers[j].nick, "PlayerA  ") == 0;
    /* It is lost again at once: no new login before two seconds, so that a game that asks all the
     * time does not hammer someone else's server. */
    for (size_t j = 0u; j < sizeof srv.peers / sizeof srv.peers[0]; j++) {
        if (!srv.peers[j].active || memcmp(srv.peers[j].mac, mac_a, 6) != 0) continue;
        t_close(srv.peers[j].fd);
        srv.peers[j].fd = T_INV;
        srv.peers[j].active = 0;
    }
    pump_rounds(&srv, a, b, 20);
    CHECK(nk_relay_client_lobby_dead(ca) && nk_relay_client_reconnect(ca) == NK_NET_DEAD,
          "come back: a new login right after a lost one is refused");
    nk_relay_client_advance_clock_for_test(3000u);
    CHECK(nk_relay_client_reconnect(ca) == NK_NET_OK && a->ops->connect(a, grp) == NK_NET_OK &&
              pump_take(&srv, a, b, a, ev, 8) == 1u && ev[0].kind == NK_LOBBY_CONNECT_BSSID,
          "come back: two seconds later it goes through");
    CHECK(marked == 1u, "come back: the new login has Nakagawa's mark on the name, like the first (#5842)");
    pump_rounds(&srv, a, b, 20);
    CHECK(pdp_roundtrip(&srv, b, pb, mac_a, 0x1100u, a, pa, "fourth") == NK_NET_OK,
          "come back: A's PDP stream is open again after the lobby");
    CHECK(a->ops->ptp_recv(a, acc, buf, sizeof buf, &len) == NK_NET_OK && len == 4u &&
              memcmp(buf, "live", 4) == 0,
          "come back: the PTP stream kept its data through the lost lobby");

    /* A frame that does not parse ends the stream for good. */
    uint8_t bad[NK_RELAY_PDP_HEADER_SIZE];
    memset(bad, 0, sizeof bad);
    put32le(bad + 10, NK_RELAY_PDP_MAX + 1u);
    for (int i = 0; i < MAX_SRV_CONNS; i++) {
        if (srv.conns[i].active && srv.conns[i].kind == 0 && memcmp(srv.conns[i].src_mac, mac_a, 6) == 0)
            t_send_all(srv.conns[i].fd, bad, sizeof bad);
    }
    pump_rounds(&srv, a, b, 20);
    const uint32_t opened = nk_relay_client_streams_reopened(ca, NULL);
    nk_relay_client_advance_clock_for_test(3000u);
    pump_rounds(&srv, a, b, 20);
    CHECK(nk_relay_client_lobby_connected(ca) &&
              a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) == NK_NET_DEAD &&
              nk_relay_client_streams_reopened(ca, NULL) == opened,
          "come back: a stream that carried an invalid frame is never opened again");

    nk_relay_client_shutdown(ca, "test end");
    nk_relay_client_advance_clock_for_test(3000u);
    CHECK(nk_relay_client_reconnect(ca) == NK_NET_DEAD, "come back: a client that was shut down stays down");
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

/* #4952 with #5661: the login that follows a lost lobby carries the room tag like the first one, so
 * the others, who compare tags themselves, go on seeing this player.
 * MUTANT: nk_relay_client_reconnect builds its login without the tag -- the second count is 0. */
static void test_new_login_after_a_lost_lobby_keeps_the_room_tag(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
    CHECK(ca != NULL && cb != NULL, "tag again: clients created");
    if (!ca || !cb) return;
    nk_relay_client_set_room_tag(ca, &k_ours, true, true);
    NkAdhocTransport *a = nk_relay_client_transport(ca), *b = nk_relay_client_transport(cb);
    static const uint8_t mac_a[6] = {0x02, 0xc1, 0, 0, 0, 1}, mac_b[6] = {0x02, 0xc1, 0, 0, 0, 2};
    static const uint8_t grp[8] = {'T', 'A', 'G', 'A', 'G', 'A', 'I', 'N'};
    CHECK(a->ops->login(a, mac_a, "PlayerA", "ULUS10000") == NK_NET_OK &&
              b->ops->login(b, mac_b, "PlayerB", "ULUS10000") == NK_NET_OK, "tag again: logins queued");
    pump_rounds(&srv, a, b, 20);
    unsigned tagged[2] = {0u, 0u};
    for (int round = 0; round < 2; round++) {
        for (size_t j = 0u; j < sizeof srv.peers / sizeof srv.peers[0]; j++) {
            NkRoomTag sent;
            if (!srv.peers[j].active || !srv.peers[j].logged_in || memcmp(srv.peers[j].mac, mac_a, 6) != 0)
                continue;
            tagged[round] += nk_room_tag_get((const uint8_t *)srv.peers[j].nick, &sent) &&
                             memcmp(&sent, &k_ours, sizeof sent) == 0;
            if (round == 0) { /* the server ends this lobby connection */
                t_close(srv.peers[j].fd);
                srv.peers[j].fd = T_INV;
                srv.peers[j].active = 0;
            }
        }
        if (round == 1) break;
        pump_rounds(&srv, a, b, 20);
        nk_relay_client_advance_clock_for_test(3000u);
        NkLobbyEvent ev[8];
        CHECK(nk_relay_client_lobby_dead(ca) && nk_relay_client_reconnect(ca) == NK_NET_OK &&
                  a->ops->connect(a, grp) == NK_NET_OK &&
                  pump_take(&srv, a, b, a, ev, 8) == 1u && ev[0].kind == NK_LOBBY_CONNECT_BSSID,
              "tag again: the lobby is lost, and a new login joins a room");
    }
    CHECK(tagged[0] == 1u, "tag again: the first login carries the room tag");
    CHECK(tagged[1] == 1u, "tag again: the login after the lost lobby carries it too");
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

/* #5661: a server that refuses the new connection, and says so only after a while, as over a real
 * network. Each socket answers "dead" from the first refusal until a connection is up, also while
 * the next try is on its way, and only that connection counts as a stream opened again. */
static void test_refused_streams_stay_down_and_uncounted(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
    CHECK(ca != NULL && cb != NULL, "refused: clients created");
    if (!ca || !cb) return;
    NkAdhocTransport *a = nk_relay_client_transport(ca), *b = nk_relay_client_transport(cb);
    static const uint8_t mac_a[6] = {0x02, 0xc1, 0, 0, 0, 1}, mac_b[6] = {0x02, 0xc1, 0, 0, 0, 2};
    CHECK(a->ops->login(a, mac_a, "PlayerA", "ULUS10000") == NK_NET_OK &&
              b->ops->login(b, mac_b, "PlayerB", "ULUS10000") == NK_NET_OK, "refused: logins queued");
    const int pa = a->ops->pdp_open(a, 0x2100u), pb = b->ops->pdp_open(b, 0x2200u);
    const int la = a->ops->ptp_listen(a, 0x2300u, 2);
    CHECK(pa >= 0 && pb >= 0 && la >= 0, "refused: sockets open");
    pump_rounds(&srv, a, b, 20);
    CHECK(pdp_roundtrip(&srv, b, pb, mac_a, 0x2100u, a, pa, "before") == NK_NET_OK,
          "refused: a datagram arrives before anything is lost");

    nk_relay_client_hold_connects_for_test(8u);
    nk_relay_client_advance_clock_for_test(3000u);
    t_close(srv.data_listen);
    srv.data_listen = T_INV;
    CHECK(srv_drop_stream(&srv, mac_a, 0) && srv_drop_stream(&srv, mac_a, 1),
          "refused: the relay ends A's two streams and takes no new one");
    uint8_t m[6], buf[64];
    uint16_t port = 0u;
    uint32_t len = 0u;
    int pdp_rc = NK_NET_AGAIN, acc_rc = NK_NET_AGAIN;
    /* Windows tries a refused loopback connect again for about two seconds before it says so. */
    const uint64_t refused_by = test_now_ms() + 10000u;
    while ((pdp_rc != NK_NET_DEAD || acc_rc != NK_NET_DEAD) && test_now_ms() < refused_by) {
        pump_rounds(&srv, a, b, 1);
        pdp_rc = a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len);
        acc_rc = a->ops->ptp_accept(a, la, m, &port);
    }
    CHECK(pdp_rc == NK_NET_DEAD && acc_rc == NK_NET_DEAD,
          "refused: both sockets answer dead (PDP %d, listener %d)", pdp_rc, acc_rc);

    /* Many more tries: every answer stays dead, and nothing counts as opened again. */
    int pdp_other = 0, acc_other = 0;
    for (int i = 0; i < 100; i++) {
        nk_relay_client_advance_clock_for_test(500u);
        pump_rounds(&srv, a, b, 1);
        if (a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) != NK_NET_DEAD) pdp_other++;
        if (a->ops->ptp_accept(a, la, m, &port) != NK_NET_DEAD) acc_other++;
    }
    CHECK(nk_relay_client_lobby_connected(ca) && pdp_other == 0 && acc_other == 0,
          "refused: with the lobby up each stays dead while the server refuses (other answers: PDP %d, "
          "listener %d)", pdp_other, acc_other);
    CHECK(nk_relay_client_streams_reopened(ca, NULL) == 0u,
          "refused: a refused connection is no stream opened again (%u)",
          (unsigned)nk_relay_client_streams_reopened(ca, NULL));

    srv.data_listen = t_listen_loopback(&srv.data_port);
    CHECK(srv.data_listen != T_INV, "refused: the server listens on its data port again");
    const uint64_t back_by = test_now_ms() + 10000u;
    while (nk_relay_client_streams_reopened(ca, NULL) < 2u && test_now_ms() < back_by) {
        nk_relay_client_advance_clock_for_test(500u);
        pump_rounds(&srv, a, b, 1);
    }
    pump_rounds(&srv, a, b, 20);
    CHECK(nk_relay_client_streams_reopened(ca, NULL) == 2u &&
              a->ops->pdp_recv(a, pa, m, &port, buf, sizeof buf, &len) == NK_NET_AGAIN &&
              a->ops->ptp_accept(a, la, m, &port) == NK_NET_AGAIN,
          "refused: each stream counts once when the server takes it, and both sockets work (%u)",
          (unsigned)nk_relay_client_streams_reopened(ca, NULL));
    CHECK(pdp_roundtrip(&srv, b, pb, mac_a, 0x2100u, a, pa, "after") == NK_NET_OK,
          "refused: a datagram arrives on the new stream");

    nk_relay_client_hold_connects_for_test(0u);
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

static void test_ptp_accept_waits_for_free_slot(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg_a = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayConfig cfg_b = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg_a);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg_b);
    CHECK(ca && cb, "slot-wait: clients created");
    NkAdhocTransport *ta = nk_relay_client_transport(ca);
    NkAdhocTransport *tb = nk_relay_client_transport(cb);
    static const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0x01, 0x00, 0x01};
    static const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0x01, 0x00, 0x02};
    static const uint8_t grp[8] = {'S', 'L', 'O', 'T', 'T', 'E', 'S', 'T'};
    CHECK(ta->ops->login(ta, mac_a, "Alpha", "ULUS10001") == NK_NET_OK &&
          tb->ops->login(tb, mac_b, "Beta", "ULUS10001") == NK_NET_OK,
          "slot-wait: both logged in");
    for (int i = 0; i < 30; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }
    CHECK(ta->ops->connect(ta, grp) == NK_NET_OK && tb->ops->connect(tb, grp) == NK_NET_OK,
          "slot-wait: joined group");
    for (int i = 0; i < 30; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }

    const int main_lsn = ta->ops->ptp_listen(ta, 0x4001u, 4);
    CHECK(main_lsn >= 0, "slot-wait: main PTP listener opened");
    int fillers[15];
    int nfill = 0;
    for (int i = 0; i < 15; i++) {
        fillers[i] = ta->ops->ptp_listen(ta, (uint16_t)(0x4100u + i), 1);
        if (fillers[i] >= 0) nfill++;
    }
    CHECK(nfill == 15, "slot-wait: filled all 16 PTP slots on console A");
    for (int i = 0; i < 20; i++) { srv_pump(&srv); ta->ops->pump(ta); }

    const int cli = tb->ops->ptp_open(tb, 0x4009u, mac_a, 0x4001u);
    CHECK(cli >= 0, "slot-wait: console B started PTP connect while A slots full");
    for (int i = 0; i < 25; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }
    /* Still full: nothing consumed/lost, so accept cannot return a child yet. */
    uint8_t pmac[6] = {0};
    uint16_t pport = 0u;
    CHECK(ta->ops->ptp_accept(ta, main_lsn, pmac, &pport) == NK_NET_AGAIN,
          "slot-wait: ptp_accept waits while no free PTP slot");

    /* Free one slot on A; pending connect must now be accepted cleanly. */
    if (nfill > 0) (void)ta->ops->ptp_close(ta, fillers[--nfill]);
    int child = NK_NET_AGAIN;
    int poll = 0;
    for (int i = 0; i < 60 && (child < 0 || poll == 0); i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
        if (child < 0) child = ta->ops->ptp_accept(ta, main_lsn, pmac, &pport);
        poll = tb->ops->ptp_connect_poll(tb, cli);
    }
    CHECK(child >= 0 && pport == 0x4009u && poll == 1,
          "slot-wait: incoming PTP connect accepted cleanly after slot freed (child=%d poll=%d)",
          child, poll);

    if (child >= 0) ta->ops->ptp_close(ta, child);
    for (int i = 0; i < nfill; i++) ta->ops->ptp_close(ta, fillers[i]);
    if (main_lsn >= 0) ta->ops->ptp_close(ta, main_lsn);
    if (cli >= 0) tb->ops->ptp_close(tb, cli);
    ta->ops->logout(ta);
    tb->ops->logout(tb);
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

/* Audit 2026-11-17 (F-33b0dd4e): a lobby burst larger than the event queue is not decoded and
 * dropped. The client leaves the frames it has no room for in its receive buffer (TCP holds the
 * rest), and take_events decodes them as the queue drains, so a scan answer of 70 groups still
 * ends with its SCAN_COMPLETE and events_dropped stays 0. */
static void test_lobby_burst_waits_for_queue_room(void) {
    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "lobby burst: client created");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 6};
    CHECK(t->ops->login(t, mac, "Burst", "ULUS10000") == NK_NET_OK, "lobby burst: login queued");
    TSock accepted = T_INV;
    for (int i = 0; i < 40 && accepted == T_INV; i++) {
        accepted = accept(ls, NULL, NULL);
        t->ops->pump(t);
    }
    CHECK(accepted != T_INV, "lobby burst: server accepted the lobby client");
    enum { GROUPS = 70 };
    uint8_t burst[GROUPS * NK_LOBBY_S2C_SCAN_SIZE + 1u];
    for (unsigned g = 0u; g < GROUPS; g++) {
        uint8_t *f = burst + g * NK_LOBBY_S2C_SCAN_SIZE;
        memset(f, 0, NK_LOBBY_S2C_SCAN_SIZE);
        f[0] = (uint8_t)NK_LOBBY_SCAN;
        memcpy(f + 1, "GRP", 3u);
        f[4] = (uint8_t)('0' + g / 10u);
        f[5] = (uint8_t)('0' + g % 10u);
        f[9] = 0x02u;
        f[14] = (uint8_t)g;
    }
    burst[sizeof(burst) - 1u] = (uint8_t)NK_LOBBY_SCAN_COMPLETE;
    CHECK(t_send_all(accepted, burst, sizeof(burst)), "lobby burst: server sent 70 groups and the end");
    for (int i = 0; i < 40; i++) {
        t->ops->pump(t);
        test_sleep_ms(1u);
    }
    unsigned scans = 0u, completes = 0u;
    NkLobbyEvent ev[16];
    for (int round = 0; round < 40; round++) {
        const size_t n = t->ops->take_events(t, ev, 16u);
        for (size_t i = 0u; i < n; i++) {
            if (ev[i].kind == NK_LOBBY_SCAN) scans++;
            if (ev[i].kind == NK_LOBBY_SCAN_COMPLETE) completes++;
        }
        if (completes) break;
    }
    CHECK(scans == GROUPS && completes == 1u && t->ops->events_dropped(t) == 0u,
          "lobby burst: every group and the SCAN_COMPLETE arrive (scans %u, completes %u, dropped %u)",
          scans, completes, (unsigned)t->ops->events_dropped(t));
    t_close(accepted);
    t_close(ls);
    t_close(ds);
    nk_relay_client_destroy(c);
}

/* Review of #2832 (2026-11-20): more PDP datagrams than a socket's queue holds (NK_NET_PDP_QUEUE)
 * arrive between two pumps. None is dropped: the ones the queue cannot hold wait in the stream
 * and arrive, in order, as the queue drains. */
static void test_pdp_burst_waits_for_queue_room(void) {
    uint16_t lp = 0u, dp = 0u;
    TSock ls = t_listen_loopback(&lp);
    TSock ds = t_listen_loopback(&dp);
    NkAdhocRelayConfig cfg = {"127.0.0.1", lp, dp, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "pdp burst: client created");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 1, 2, 3, 4, 7};
    static const uint8_t peer[6] = {0x02, 1, 2, 3, 4, 8};
    CHECK(t->ops->login(t, mac, "Burst", "ULUS10000") == NK_NET_OK, "pdp burst: login queued");
    TSock lobby = T_INV;
    for (int i = 0; i < 400 && (lobby == T_INV || !nk_relay_client_lobby_connected(c)); i++) {
        if (lobby == T_INV) lobby = accept(ls, NULL, NULL);
        t->ops->pump(t);
        test_sleep_ms(1u);
    }
    CHECK(lobby != T_INV && nk_relay_client_lobby_connected(c), "pdp burst: lobby connected");
    const int pdp = t->ops->pdp_open(t, 0x2222u);
    CHECK(pdp >= 0, "pdp burst: PDP socket open");
    TSock data = T_INV;
    uint8_t init[NK_RELAY_INIT_SIZE];
    size_t init_len = 0u;
    for (int i = 0; i < 400 && init_len < sizeof(init); i++) {
        if (data == T_INV) {
            data = accept(ds, NULL, NULL);
            if (data != T_INV) t_nonblock(data);
        }
        t->ops->pump(t);
        if (data != T_INV) init_len = t_drain(data, init, init_len, sizeof(init), NULL);
        test_sleep_ms(1u);
    }
    CHECK(data != T_INV && init_len == sizeof(init), "pdp burst: the relay got the stream's init");
    enum { DGRAMS = 70, PAYLOAD = 100 };
    static uint8_t burst[DGRAMS * (NK_RELAY_PDP_HEADER_SIZE + PAYLOAD)];
    for (unsigned g = 0u; g < DGRAMS; g++) {
        uint8_t *f = burst + g * (NK_RELAY_PDP_HEADER_SIZE + PAYLOAD);
        CHECK(nk_relay_pdp_header(f, peer, (uint16_t)(0x3333u + NK_RELAY_PORT_OFFSET), PAYLOAD) ==
                  NK_RELAY_PDP_HEADER_SIZE,
              "pdp burst: header %u encodes", g);
        memset(f + NK_RELAY_PDP_HEADER_SIZE, (int)g, PAYLOAD);
    }
    CHECK(t_send_all(data, burst, sizeof(burst)), "pdp burst: the relay sent %d datagrams at once",
          (int)DGRAMS);
    /* The relay ends the stream behind them, long enough after it began that it could be opened
     * again at once (#5661): the datagrams the queue has no room for yet must not go with it. */
    t_close(data);
    nk_relay_client_advance_clock_for_test(3000u);
    /* Every datagram reaches the client's socket before it is read: more than the queue holds
     * are there at the next pump. */
    test_sleep_ms(50u);
    t->ops->pump(t);
    t->ops->pump(t);
    unsigned got = 0u, in_order = 1u;
    uint8_t buf[PAYLOAD];
    for (int round = 0; round < 400 && got < DGRAMS; round++) {
        uint8_t rmac[6];
        uint16_t rport = 0u;
        uint32_t rlen = 0u;
        const int rc = t->ops->pdp_recv(t, pdp, rmac, &rport, buf, sizeof(buf), &rlen);
        if (rc == NK_NET_OK) {
            if (rlen != PAYLOAD || buf[0] != (uint8_t)got || buf[PAYLOAD - 1] != (uint8_t)got ||
                rport != 0x3333u || memcmp(rmac, peer, 6u) != 0)
                in_order = 0u;
            got++;
            continue;
        }
        if (rc != NK_NET_AGAIN) break;
        t->ops->pump(t);
        test_sleep_ms(1u);
    }
    CHECK(got == DGRAMS && in_order && t->ops->pdp_dropped(t) == 0u,
          "pdp burst: all %d datagrams arrive in order and none is dropped (got %u, in order %u, "
          "dropped %u)",
          (int)DGRAMS, got, in_order, (unsigned)t->ops->pdp_dropped(t));
    t_close(lobby);
    t_close(ls);
    t_close(ds);
    nk_relay_client_destroy(c);
}

/* Audit 2026-11-17 (F-008632bb, F-4e51f13d): the relay client refuses a local PTP port by the HLE
 * layer's rule (hle_network.c adhoc_ptp_port_in_use, after PPSSPP's isPTPPortInUse): a listen only
 * for another listener on the port, an open only for a stream with the same local port, peer MAC
 * and peer port. A listener, its accepted children and streams to other peers share the port. */
static void test_ptp_port_reuse(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *ca = nk_relay_client_create(&cfg);
    NkAdhocRelayClient *cb = nk_relay_client_create(&cfg);
    CHECK(ca && cb, "port reuse: clients created");
    NkAdhocTransport *ta = nk_relay_client_transport(ca);
    NkAdhocTransport *tb = nk_relay_client_transport(cb);
    static const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0x02, 0x00, 0x01};
    static const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0x02, 0x00, 0x02};
    static const uint8_t mac_c[6] = {0x02, 0xaa, 0xbb, 0x02, 0x00, 0x03};
    static const uint8_t grp[8] = {'P', 'O', 'R', 'T', 'T', 'E', 'S', 'T'};
    CHECK(ta->ops->login(ta, mac_a, "Alpha", "ULUS10001") == NK_NET_OK &&
          tb->ops->login(tb, mac_b, "Beta", "ULUS10001") == NK_NET_OK,
          "port reuse: both logged in");
    for (int i = 0; i < 30; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }
    CHECK(ta->ops->connect(ta, grp) == NK_NET_OK && tb->ops->connect(tb, grp) == NK_NET_OK,
          "port reuse: joined group");
    for (int i = 0; i < 30; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }

    /* A listens on 0x4001, then opens streams from 0x4001 to two different peers. */
    const int lsn = ta->ops->ptp_listen(ta, 0x4001u, 4);
    CHECK(lsn >= 0, "port reuse: A listens on 0x4001");
    const int to_b = ta->ops->ptp_open(ta, 0x4001u, mac_b, 0x4100u);
    CHECK(to_b >= 0, "port reuse: A opens 0x4001 -> B beside its listener on 0x4001 (got %d)", to_b);
    const int to_c = ta->ops->ptp_open(ta, 0x4001u, mac_c, 0x4100u);
    CHECK(to_c >= 0, "port reuse: A opens 0x4001 -> C beside a stream 0x4001 -> B (got %d)", to_c);
    CHECK(ta->ops->ptp_open(ta, 0x4001u, mac_b, 0x4100u) == NK_NET_PORT_IN_USE,
          "port reuse: a second stream 0x4001 -> B:0x4100 is refused");
    CHECK(ta->ops->ptp_listen(ta, 0x4001u, 1) == NK_NET_PORT_IN_USE,
          "port reuse: a second listener on 0x4001 is refused");
    if (to_b >= 0) ta->ops->ptp_close(ta, to_b);
    if (to_c >= 0) ta->ops->ptp_close(ta, to_c);
    for (int i = 0; i < 20; i++) { srv_pump(&srv); ta->ops->pump(ta); tb->ops->pump(tb); }

    /* B connects to A's listener; A accepts, closes the listener and listens again. */
    const int cli = tb->ops->ptp_open(tb, 0x4009u, mac_a, 0x4001u);
    CHECK(cli >= 0, "port reuse: B connects to A:0x4001");
    uint8_t pmac[6] = {0};
    uint16_t pport = 0u;
    int child = NK_NET_AGAIN;
    for (int i = 0; i < 60 && child < 0; i++) {
        srv_pump(&srv);
        ta->ops->pump(ta);
        tb->ops->pump(tb);
        child = ta->ops->ptp_accept(ta, lsn, pmac, &pport);
    }
    CHECK(child >= 0 && pport == 0x4009u, "port reuse: A accepts B on 0x4001 (child=%d)", child);
    ta->ops->ptp_close(ta, lsn);
    const int lsn2 = ta->ops->ptp_listen(ta, 0x4001u, 4);
    CHECK(lsn2 >= 0, "port reuse: A listens on 0x4001 again while the accepted child lives (got %d)",
          lsn2);

    if (lsn2 >= 0) ta->ops->ptp_close(ta, lsn2);
    if (child >= 0) ta->ops->ptp_close(ta, child);
    if (cli >= 0) tb->ops->ptp_close(tb, cli);
    ta->ops->logout(ta);
    tb->ops->logout(tb);
    nk_relay_client_destroy(ca);
    nk_relay_client_destroy(cb);
    srv_destroy(&srv);
}

/* Audit 2026-11-17 (F-45cfed21): a host name that resolves to more than one address is tried in
 * order until the lobby connects. "localhost" resolves through the hosts table, with no network
 * use, to ::1 and 127.0.0.1 on Windows and to 127.0.0.1 alone on a stock Ubuntu. The test server
 * listens on 127.0.0.1 only. The IPv4 addresses come first, so this connects on its first address;
 * going on to a later one is test_lobby_passes_over_a_silent_address's. */
static void test_lobby_tries_each_resolved_address(void) {
    TestServer srv;
    srv_init(&srv);
    NkAdhocRelayConfig cfg = {"localhost", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "addr fallback: client created");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 0x31, 0x32, 0x33, 0x34, 0x35};
    static const uint8_t grp[8] = {'F', 'A', 'L', 'L', 'B', 'A', 'C', 'K'};
    CHECK(t->ops->login(t, mac, "Fallback", "ULUS10003") == NK_NET_OK,
          "addr fallback: login queued");
    const int pdp = t->ops->pdp_open(t, 0x3100u);
    CHECK(pdp >= 0, "addr fallback: PDP socket queued before the lobby connects");
    const uint64_t deadline = test_now_ms() + 10000u;
    while (test_now_ms() < deadline && !nk_relay_client_lobby_connected(c) &&
           !nk_relay_client_lobby_dead(c)) {
        srv_pump(&srv);
        t->ops->pump(t);
        test_sleep_ms(2u);
    }
    CHECK(nk_relay_client_lobby_connected(c),
          "addr fallback: lobby connected through a later address (dead %d, error '%s')",
          (int)nk_relay_client_lobby_dead(c), nk_relay_client_last_error(c));
    CHECK(t->ops->connect(t, grp) == NK_NET_OK, "addr fallback: group join queued");
    int joined = 0;
    for (uint64_t end = test_now_ms() + 5000u; test_now_ms() < end && !joined;) {
        srv_pump(&srv);
        t->ops->pump(t);
        NkLobbyEvent evs[4];
        const size_t n = t->ops->take_events(t, evs, 4u);
        for (size_t k = 0; k < n; k++) {
            if (evs[k].kind == NK_LOBBY_CONNECT_BSSID) joined = 1;
        }
        test_sleep_ms(2u);
    }
    CHECK(joined, "addr fallback: group joined over the address that connected");
    static const uint8_t peer[6] = {0x02, 0x31, 0x32, 0x33, 0x34, 0x36};
    static const uint8_t payload[3] = {1, 2, 3};
    CHECK(pdp < 0 || t->ops->pdp_send(t, pdp, peer, 0x3100u, payload, 3u) == NK_NET_OK,
          "addr fallback: the PDP socket opened before the lobby connected still sends");
    t->ops->logout(t);
    nk_relay_client_destroy(c);
    srv_destroy(&srv);
}

/* socom.cc has an IPv6 address whose lobby port drops connections without an answer, so a device
 * with IPv6 never got into a room. A silent address may cost no time when it is an IPv6 one, and
 * about two seconds when it is an IPv4 one; the game waits five. The address that connects gets the
 * login queued before any did, and the data sockets go to it, not to the silent one.
 * MUTANT: the queued login is dropped on the way to the next address.
 * MUTANT: the data sockets keep the first address, or do not wait for the lobby. */
static void test_lobby_passes_over_a_silent_address(void) {
    static const struct {
        NkRelayTestSilentAddr kind;
        uint64_t least_ms, most_ms;
        const char *what;
    } cases[] = {{NK_RELAY_TEST_SILENT_IPV6, 0u, 1500u, "a silent IPv6 address"},
                 {NK_RELAY_TEST_SILENT_IPV4, 1500u, 4500u, "a silent IPv4 address"}};
    static const uint8_t mac[6] = {0x02, 0x41, 0x42, 0x43, 0x44, 0x45};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        TestServer srv;
        srv_init(&srv);
        NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
        NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
        CHECK(c != NULL, "%s: client created", cases[i].what);
        NkAdhocTransport *t = nk_relay_client_transport(c);
        nk_relay_client_set_silent_addr_for_test(cases[i].kind);
        const uint64_t start = test_now_ms();
        CHECK(t->ops->login(t, mac, "Silent", "ULUS10003") == NK_NET_OK, "%s: login queued",
              cases[i].what);
        CHECK(t->ops->pdp_open(t, 0x3200u) >= 0, "%s: PDP socket opened before the lobby connects",
              cases[i].what);
        while (test_now_ms() - start < 6000u && !nk_relay_client_lobby_connected(c) &&
               !nk_relay_client_lobby_dead(c)) {
            srv_pump(&srv);
            t->ops->pump(t);
            test_sleep_ms(2u);
        }
        const uint64_t took = test_now_ms() - start;
        nk_relay_client_set_silent_addr_for_test(NK_RELAY_TEST_SILENT_NONE);
        CHECK(nk_relay_client_lobby_connected(c), "%s: the lobby connected (error '%s')",
              cases[i].what, nk_relay_client_last_error(c));
        CHECK(took >= cases[i].least_ms && took <= cases[i].most_ms, "%s: took %u ms",
              cases[i].what, (unsigned)took);
        bool login = false, pdp = false;
        for (const uint64_t end = test_now_ms() + 3000u; test_now_ms() < end && !(login && pdp);) {
            srv_pump(&srv);
            t->ops->pump(t);
            for (int k = 0; k < 8; k++)
                if (srv.peers[k].logged_in && memcmp(srv.peers[k].mac, mac, 6u) == 0) login = true;
            for (int k = 0; k < MAX_SRV_CONNS; k++)
                if (srv.conns[k].active && srv.conns[k].kind == 0 &&
                    memcmp(srv.conns[k].src_mac, mac, 6u) == 0) pdp = true;
            test_sleep_ms(2u);
        }
        CHECK(login, "%s: the address that connected got the queued login", cases[i].what);
        CHECK(pdp, "%s: the PDP socket went to the address that connected", cases[i].what);
        t->ops->logout(t);
        nk_relay_client_destroy(c);
        srv_destroy(&srv);
    }
}

/* A server given as numbers is connected inside the login. With no network that connect fails at once,
 * and the login failed with it: Hot Shots Tennis ignored the failed start and stood in an empty room.
 * By name the same failure comes after the login. Both now take the login and leave a dead lobby, and
 * the next login connects again. The system refuses a TCP connect to 255.255.255.255 itself, so nothing
 * is sent: POSIX hosts in the call, Windows just after it, which is the end a name already had.
 * MUTANT: the login answers NK_NET_DEAD, as before. */
static void test_numeric_address_that_cannot_connect(void) {
    static const uint8_t mac[6] = {0x02, 0x51, 0x52, 0x53, 0x54, 0x55};
    static const uint8_t grp[8] = {'N', 'O', 'N', 'E', 'T', 0, 0, 0};
#ifdef _WIN32
    static const char reason[] = "lobby connection failed";
#else
    static const char reason[] = "could not connect to lobby server";
#endif
    NkAdhocRelayConfig cfg = {"255.255.255.255", 27312u, 27313u, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "no network: client created");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    CHECK(t->ops->login(t, mac, "NoNet", "bad") == NK_NET_BAD_ARG,
          "no network: a bad product code is still refused");
    for (int round = 0; round < 2; round++) {
        CHECK(t->ops->login(t, mac, "NoNet", "ULUS10003") == NK_NET_OK, "no network: the login is taken");
        for (const uint64_t end = test_now_ms() + 3000u;
             test_now_ms() < end && !nk_relay_client_lobby_dead(c);) {
            test_sleep_ms(2u);
            t->ops->pump(t);
        }
        CHECK(nk_relay_client_lobby_dead(c) && !nk_relay_client_lobby_connected(c),
              "no network: the lobby is dead");
        t->ops->pump(t);
        CHECK(strcmp(nk_relay_client_last_error(c), reason) == 0,
              "no network: the reason is kept (got '%s')", nk_relay_client_last_error(c));
        CHECK(t->ops->scan(t) == NK_NET_DEAD && t->ops->connect(t, grp) == NK_NET_DEAD,
              "no network: a scan and a join are refused");
#ifndef _WIN32
        /* #5661: logging in again fails the same way, and says so. */
        nk_relay_client_advance_clock_for_test(3000u);
        CHECK(nk_relay_client_reconnect(c) == NK_NET_DEAD && nk_relay_client_lobby_dead(c) &&
                  strcmp(nk_relay_client_last_error(c), reason) == 0,
              "no network: a new login that can't connect is no login (got '%s')", nk_relay_client_last_error(c));
#endif
        CHECK(t->ops->pdp_open(t, 0x3300u) == NK_NET_DEAD && t->ops->ptp_listen(t, 0x3301u, 1) == NK_NET_DEAD &&
                  t->ops->ptp_open(t, 0x3302u, mac, 0x3303u) == NK_NET_CONNECTION_REFUSED,
              "no network: no socket opens");
        CHECK(t->ops->logout(t) == NK_NET_OK, "no network: logout ends the session");
    }
    nk_relay_client_shutdown(c, "turned off");
    CHECK(t->ops->login(t, mac, "NoNet", "ULUS10003") == NK_NET_DEAD,
          "no network: a client that was shut down still refuses");
    nk_relay_client_destroy(c);
}

static bool probe_cancel_now(void *ctx) {
    (void)ctx;
    return true;
}

/* #4759: nk_relay_probe, "Check online features" for Online play. It connects to the lobby and
 * the data port once each and closes, and the server reads no byte on either. */
static void test_probe_connects_and_sends_nothing(void) {
    uint16_t lobby_port = 0u;
    uint16_t data_port = 0u;
    TSock lobby = t_listen_loopback(&lobby_port);
    TSock data = t_listen_loopback(&data_port);
    CHECK(lobby != T_INV && data != T_INV, "probe: two loopback listeners");
    const NkAdhocRelayConfig cfg = {"127.0.0.1", lobby_port, data_port, 0u};
    CHECK(nk_relay_probe(&cfg, 5000u, NULL, NULL) == NK_RELAY_PROBE_OK, "probe: both ports answer");
    const TSock listeners[2] = {lobby, data};
    for (int i = 0; i < 2; i++) {
        TSock peer = T_INV;
        for (uint64_t end = test_now_ms() + 5000u; peer == T_INV && test_now_ms() < end;) {
            peer = accept(listeners[i], NULL, NULL);
            if (peer == T_INV) test_sleep_ms(2u);
        }
        CHECK(peer != T_INV, "probe: listener %d saw a connection", i);
        if (peer == T_INV) continue;
        t_nonblock(peer);
        char byte = 0;
        int got = -1;
        for (uint64_t end = test_now_ms() + 5000u; got < 0 && test_now_ms() < end;) {
            got = (int)recv(peer, &byte, 1, 0);
            if (got < 0 && !t_would_block()) break;
            if (got < 0) test_sleep_ms(2u);
        }
        CHECK(got == 0, "probe: listener %d read the end and no byte before it (%d)", i, got);
        t_close(peer);
        CHECK(accept(listeners[i], NULL, NULL) == T_INV, "probe: listener %d saw one", i);
    }

    CHECK(nk_relay_probe(&cfg, 5000u, probe_cancel_now, NULL) == NK_RELAY_PROBE_CANCELLED,
          "probe: cancelled before it starts");
    t_close(data);
    CHECK(nk_relay_probe(&cfg, 5000u, NULL, NULL) == NK_RELAY_PROBE_DATA_REFUSED,
          "probe: a server whose data port does not answer is named");
    t_close(lobby);
    CHECK(nk_relay_probe(&cfg, 5000u, NULL, NULL) == NK_RELAY_PROBE_LOBBY_REFUSED,
          "probe: a server that does not answer is named");
    const NkAdhocRelayConfig none = {"", 0u, 0u, 0u};
    CHECK(nk_relay_probe(&none, 5000u, NULL, NULL) == NK_RELAY_PROBE_BAD_SERVER &&
              nk_relay_probe(NULL, 5000u, NULL, NULL) == NK_RELAY_PROBE_BAD_SERVER,
          "probe: no server");
    CHECK(strcmp(nk_relay_probe_name(NK_RELAY_PROBE_TIMED_OUT), "RELAY_TIMED_OUT") == 0,
          "probe: results have names");
}

/* Go offline (#4959): a server that would answer sees nothing, by address or by name. Turned on
 * between the lobby and a data socket, that socket is not opened either. */
static int offline_hook_calls;
static bool offline_resolve_hook(const char *host, uint8_t ip4[4], void *ctx) {
    (void)host;
    (void)ctx;
    offline_hook_calls++;
    ip4[0] = 127u;
    ip4[3] = 1u;
    return true;
}

static void test_offline_opens_nothing(void) {
    static const uint8_t mac[6] = {0x02, 0x61, 0x62, 0x63, 0x64, 0x65};
    static const char *const hosts[] = {"127.0.0.1", "relay.example.invalid"};
    for (size_t i = 0u; i < sizeof hosts / sizeof hosts[0]; i++) {
        uint16_t lp = 0u, dp = 0u;
        TSock ls = t_listen_loopback(&lp);
        TSock ds = t_listen_loopback(&dp);
        NkAdhocRelayConfig cfg = {hosts[i], lp, dp, NK_RELAY_PORT_OFFSET};
        CHECK(ls != T_INV && ds != T_INV, "offline: server ready");
        nk_offline_force_for_test(true);
        offline_hook_calls = 0;
        nk_relay_client_set_resolve_hook_for_test(offline_resolve_hook, NULL);
        NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
        CHECK(c != NULL, "offline: client created");
        NkAdhocTransport *t = nk_relay_client_transport(c);
        (void)t->ops->login(t, mac, "Offline", "ULUS10000");
        (void)t->ops->pdp_open(t, 0x1000u);
        for (int k = 0; k < 40; k++) {
            t->ops->pump(t);
            test_sleep_ms(5u);
        }
        TSock lobby = accept(ls, NULL, NULL);
        TSock data = accept(ds, NULL, NULL);
        CHECK(lobby == T_INV && data == T_INV && !nk_relay_client_lobby_connected(c),
              "offline: nothing reaches the server");
        CHECK(offline_hook_calls == 0, "offline: no name is looked up");
        /* Nor does Check online features connect (#4759). */
        CHECK(nk_relay_probe(&cfg, 500u, NULL, NULL) != NK_RELAY_PROBE_OK, "offline: the check does not connect");
        CHECK(accept(ls, NULL, NULL) == T_INV && accept(ds, NULL, NULL) == T_INV && offline_hook_calls == 0,
              "offline: the check reaches no server and looks up no name");
        nk_relay_client_destroy(c);
        nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
        nk_offline_force_for_test(false);
        t_close(lobby);
        t_close(data);
        t_close(ls);
        t_close(ds);
    }
}

/* Audit 2026-11-17 (F-23278c14): a descriptor can reach FD_SETSIZE only when the open-file
 * limit allows it, and a stock Linux shell's soft limit is 1024 (macOS: 256). The case raises
 * the soft limit within the hard limit first and restores it after; where even the hard limit
 * is too low it prints SKIP and counts neither a pass nor a failure. */
static void test_posix_high_fd_above_fd_setsize(void) {
#ifndef _WIN32
    struct rlimit saved;
    int raised = 0;
    const rlim_t want = (rlim_t)FD_SETSIZE + 64u;
    if (getrlimit(RLIMIT_NOFILE, &saved) == 0 && saved.rlim_cur != RLIM_INFINITY &&
        saved.rlim_cur < want) {
        struct rlimit more = saved;
        more.rlim_cur = (saved.rlim_max == RLIM_INFINITY || saved.rlim_max >= want) ? want
                                                                                   : saved.rlim_max;
        raised = setrlimit(RLIMIT_NOFILE, &more) == 0;
    }
    int dummy_fds[1200];
    int ndummy = 0;
    int out_of_fds = 0;
    while (ndummy < (int)(sizeof(dummy_fds) / sizeof(dummy_fds[0]))) {
        int d = open("/dev/null", O_RDONLY);
        if (d < 0) {
            out_of_fds = (errno == EMFILE);
            break;
        }
        dummy_fds[ndummy++] = d;
        if (d >= (int)FD_SETSIZE + 32) break;
    }
    int high_ok = (ndummy > 0 && dummy_fds[ndummy - 1] >= (int)FD_SETSIZE + 32);
    if (!high_ok && out_of_fds) {
        printf("SKIP: posix-high-fd: the hard open-file limit keeps descriptors below "
               "FD_SETSIZE + 32 (highest %d)\n",
               ndummy > 0 ? dummy_fds[ndummy - 1] : -1);
    } else {
        CHECK(high_ok, "posix-high-fd: raised next fd past FD_SETSIZE (%d)",
              ndummy > 0 ? dummy_fds[ndummy - 1] : -1);
    }
    if (high_ok) {
        TestServer srv;
        srv_init(&srv);
        NkAdhocRelayConfig cfg = {"127.0.0.1", srv.lobby_port, srv.data_port, NK_RELAY_PORT_OFFSET};
        NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
        CHECK(c != NULL, "posix-high-fd: client created");
        NkAdhocTransport *t = nk_relay_client_transport(c);
        static const uint8_t mac[6] = {0x02, 0x55, 0x66, 0x77, 0x88, 0x99};
        CHECK(t->ops->login(t, mac, "HighFd", "ULUS10002") == NK_NET_OK,
              "posix-high-fd: login queued on fd >= FD_SETSIZE");
        for (int i = 0; i < 40 && !nk_relay_client_lobby_connected(c); i++) {
            srv_pump(&srv);
            t->ops->pump(t);
        }
        CHECK(nk_relay_client_lobby_connected(c),
              "posix-high-fd: client connected cleanly with socket fd >= FD_SETSIZE");
        t->ops->logout(t);
        nk_relay_client_destroy(c);
        srv_destroy(&srv);
    }
    for (int i = 0; i < ndummy; i++) close(dummy_fds[i]);
    if (raised) (void)setrlimit(RLIMIT_NOFILE, &saved);
#endif
}

/* Flags shared between the test thread and the resolver thread. */
#ifdef _WIN32
typedef volatile LONG TFlag;
static int t_flag_get(TFlag *f) { return (int)InterlockedCompareExchange(f, 0, 0); }
static void t_flag_set(TFlag *f, int v) { (void)InterlockedExchange(f, (LONG)v); }
#else
typedef int TFlag;
static pthread_mutex_t g_flag_lock = PTHREAD_MUTEX_INITIALIZER;
static int t_flag_get(TFlag *f) {
    (void)pthread_mutex_lock(&g_flag_lock);
    const int v = *f;
    (void)pthread_mutex_unlock(&g_flag_lock);
    return v;
}
static void t_flag_set(TFlag *f, int v) {
    (void)pthread_mutex_lock(&g_flag_lock);
    *f = v;
    (void)pthread_mutex_unlock(&g_flag_lock);
}
#endif

/* Ends a wait that would otherwise never finish because the code is broken. No check measures it,
 * so a slow or busy PC does not come near it. */
#define TEST_WATCHDOG_MS 30000u

typedef struct LatchHookCtx {
    TFlag started;
    TFlag release;
    TFlag returned;
    TFlag winsock_ok;
    /* Read by the test only once the client has seen the lookup end. */
    int calls;
    bool succeed;
    char last_host[NK_ADHOC_SERVER_MAX_LEN + 1u];
} LatchHookCtx;

/* Static so a detached resolver may still use it after the client is gone. */
static LatchHookCtx g_latch;

/* Stands in for a slow getaddrinfo: blocks until the test releases it, then uses Winsock the way
 * getaddrinfo would. */
static bool latch_resolve_hook(const char *host, uint8_t out_ipv4[4], void *ctx) {
    LatchHookCtx *h = (LatchHookCtx *)ctx;
    h->calls++;
    snprintf(h->last_host, sizeof(h->last_host), "%s", host ? host : "");
    t_flag_set(&h->started, 1);
    const uint64_t end = test_now_ms() + TEST_WATCHDOG_MS;
    while (!t_flag_get(&h->release) && test_now_ms() < end) test_sleep_ms(1u);
#ifdef _WIN32
    SOCKET probe = socket(AF_INET, SOCK_STREAM, 0);
    t_flag_set(&h->winsock_ok, probe != INVALID_SOCKET);
    if (probe != INVALID_SOCKET) closesocket(probe);
#else
    t_flag_set(&h->winsock_ok, 1);
#endif
    if (h->succeed) {
        out_ipv4[0] = 127u;
        out_ipv4[1] = 0u;
        out_ipv4[2] = 0u;
        out_ipv4[3] = 1u;
    }
    t_flag_set(&h->returned, 1);
    return h->succeed;
}

/* The probe tests' lookup: it takes a set time and then fails or names this machine. The login tests
 * hold theirs with the latch above (#5738). */
typedef struct AsyncDnsHookCtx {
    int calls;
    unsigned delay_ms;
    bool succeed;
    char last_host[NK_ADHOC_SERVER_MAX_LEN + 1u];
} AsyncDnsHookCtx;

static bool async_dns_test_hook(const char *host, uint8_t out_ipv4[4], void *ctx) {
    AsyncDnsHookCtx *h = (AsyncDnsHookCtx *)ctx;
    h->calls++;
    snprintf(h->last_host, sizeof(h->last_host), "%s", host ? host : "");
    if (h->delay_ms) test_sleep_ms(h->delay_ms);
    if (!h->succeed) return false;
    out_ipv4[0] = 127u;
    out_ipv4[1] = 0u;
    out_ipv4[2] = 0u;
    out_ipv4[3] = 1u;
    return true;
}

/* #4759: a name that is not found, and a lookup slower than the time the probe has: the probe
 * returns on time and the lookup ends by itself. */
static void test_probe_name_lookup(void) {
    static AsyncDnsHookCtx ctx; /* the detached lookup may outlive this call */
    const NkAdhocRelayConfig cfg = {"slow.example.invalid", 1u, 1u, 0u};
    memset(&ctx, 0, sizeof(ctx));
    nk_relay_client_set_resolve_hook_for_test(async_dns_test_hook, &ctx);
    CHECK(nk_relay_probe(&cfg, 5000u, NULL, NULL) == NK_RELAY_PROBE_NAME_NOT_FOUND,
          "probe: an unknown name is named");
    ctx.delay_ms = 1500u;
    const uint64_t began = test_now_ms();
    CHECK(nk_relay_probe(&cfg, 50u, NULL, NULL) == NK_RELAY_PROBE_TIMED_OUT,
          "probe: a lookup slower than the limit times out");
    CHECK(test_now_ms() - began < 1400u, "probe: it did not wait for the lookup");
    for (uint64_t end = test_now_ms() + 5000u;
         nk_relay_client_resolve_jobs_live_for_test() != 0u && test_now_ms() < end;) {
        test_sleep_ms(5u);
    }
    CHECK(nk_relay_client_resolve_jobs_live_for_test() == 0u, "probe: the lookup freed its job");
    nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
}

/* True from the third time it is asked. */
static bool probe_cancel_third(void *ctx) {
    unsigned *asked = (unsigned *)ctx;
    return ++*asked >= 3u;
}

/* #4759: CANCEL while the probe waits, here for a slow lookup, ends it at once. */
static void test_probe_cancelled_while_waiting(void) {
    static AsyncDnsHookCtx ctx; /* the detached lookup may outlive this call */
    const NkAdhocRelayConfig cfg = {"slow.example.invalid", 1u, 1u, 0u};
    unsigned asked = 0u;
    memset(&ctx, 0, sizeof(ctx));
    ctx.delay_ms = 1500u;
    nk_relay_client_set_resolve_hook_for_test(async_dns_test_hook, &ctx);
    const uint64_t began = test_now_ms();
    CHECK(nk_relay_probe(&cfg, 10000u, probe_cancel_third, &asked) == NK_RELAY_PROBE_CANCELLED,
          "probe: cancelled while it waits");
    CHECK(asked == 3u, "probe: it did not go on after the cancel (asked %u times)", asked);
    CHECK(test_now_ms() - began < 1400u, "probe: the cancel did not wait for the lookup");
    for (uint64_t end = test_now_ms() + 5000u;
         nk_relay_client_resolve_jobs_live_for_test() != 0u && test_now_ms() < end;) {
        test_sleep_ms(5u);
    }
    CHECK(nk_relay_client_resolve_jobs_live_for_test() == 0u, "probe: the lookup freed its job");
    nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
}

/* 127.0.0.2, where the server is not, and then 127.0.0.1, where it is. */
static bool probe_two_addresses(const char *host, uint8_t *out_ipv4, void *ctx) {
    static const uint8_t both[8] = {127u, 0u, 0u, 2u, 127u, 0u, 0u, 1u};
    (void)host;
    (void)ctx;
    memcpy(out_ipv4, both, sizeof(both));
    return true;
}

/* #4759: a name with two addresses whose first one does not serve, as with an IPv6 address this
 * network can't reach. The probe goes on to the second, both when the first refuses and when it
 * never answers. For the latter a listener on the first address takes no connection and its queue
 * is full, so Linux drops the probe's request; a system that refuses it instead, or that has no
 * 127.0.0.2, must reach the second address just the same. */
static void test_probe_tries_each_address(void) {
    enum { FILLERS = 4 };
    uint16_t lobby_port = 0u;
    uint16_t data_port = 0u;
    TSock lobby = t_listen_loopback(&lobby_port);
    TSock data = t_listen_loopback(&data_port);
    TSock fillers[FILLERS];
    CHECK(lobby != T_INV && data != T_INV, "probe: two loopback listeners");
    const NkAdhocRelayConfig cfg = {"two.example.invalid", lobby_port, data_port, 0u};
    nk_relay_client_set_resolve_hook_for_test(probe_two_addresses, NULL);
    CHECK(nk_relay_probe(&cfg, 10000u, NULL, NULL) == NK_RELAY_PROBE_OK,
          "probe: the second address answers after the first refused");

    struct sockaddr_in first;
    memset(&first, 0, sizeof(first));
    first.sin_family = AF_INET;
    first.sin_addr.s_addr = htonl(INADDR_LOOPBACK + 1u);
    first.sin_port = htons(lobby_port);
    TSock silent = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(silent != T_INV, "probe: a socket for the silent address");
    if (silent != T_INV && bind(silent, (struct sockaddr *)&first, sizeof(first)) == 0) {
        CHECK(listen(silent, 0) == 0, "probe: the silent address listens");
    }
    for (int i = 0; i < FILLERS; i++) {
        fillers[i] = socket(AF_INET, SOCK_STREAM, 0);
        if (fillers[i] == T_INV) continue;
        t_nonblock(fillers[i]);
        (void)connect(fillers[i], (struct sockaddr *)&first, sizeof(first));
    }
    test_sleep_ms(50u);
    const uint64_t began = test_now_ms();
    CHECK(nk_relay_probe(&cfg, 4000u, NULL, NULL) == NK_RELAY_PROBE_OK,
          "probe: the second address answers after the first said nothing");
    /* Its share is half of the 4 seconds; a probe that spent them all would end after them. */
    CHECK(test_now_ms() - began < 3500u,
          "probe: an address that never answers leaves time for the next");
    nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
    for (int i = 0; i < FILLERS; i++) t_close(fillers[i]);
    t_close(silent);
    t_close(lobby);
    t_close(data);
}

/* Login, and what is queued behind it, returns while the lookup is still held (#5738): the hook
 * ends only once the test releases it, so the order is checked and not a time. */
static void test_async_dns_resolve_nonblocking_and_failure(void) {
    TestServer srv;
    srv_init(&srv);

    memset((void *)&g_latch, 0, sizeof(g_latch));
    g_latch.succeed = true;
    nk_relay_client_set_resolve_hook_for_test(latch_resolve_hook, &g_latch);

    NkAdhocRelayConfig cfg = {"slow.example.invalid", srv.lobby_port, srv.data_port,
                              NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "async-dns: client created");
    NkAdhocTransport *t = nk_relay_client_transport(c);
    static const uint8_t mac[6] = {0x02, 0x10, 0x20, 0x30, 0x40, 0x51};
    static const uint8_t grp[8] = {'D', '9', 'T', 'E', 'S', 'T', '0', '1'};

    CHECK(t->ops->login(t, mac, "DnsSlow", "ULUS10009") == NK_NET_OK,
          "async-dns: login queued cleanly");
    CHECK(!t_flag_get(&g_latch.returned), "async-dns: login returned before the lookup finished");
    CHECK(t->ops->connect(t, grp) == NK_NET_OK,
          "async-dns: connect queued cleanly before resolve finishes");
    const int pdp = t->ops->pdp_open(t, 0x3000u);
    CHECK(pdp >= 0, "async-dns: pdp_open queued cleanly before resolve finishes");
    t->ops->pump(t);
    CHECK(!nk_relay_client_lobby_dead(c), "async-dns: lobby stays alive while resolving");
    CHECK(!t_flag_get(&g_latch.returned),
          "async-dns: connect, pdp_open and pump did not wait for the lookup");
    t_flag_set(&g_latch.release, 1);

    int joined = 0;
    for (uint64_t end = test_now_ms() + TEST_WATCHDOG_MS; !joined && test_now_ms() < end;) {
        test_sleep_ms(5u);
        srv_pump(&srv);
        t->ops->pump(t);
        NkLobbyEvent evs[4];
        size_t n = t->ops->take_events(t, evs, 4u);
        for (size_t k = 0; k < n; k++) {
            if (evs[k].kind == NK_LOBBY_CONNECT_BSSID) joined = 1;
        }
    }
    CHECK(joined == 1, "async-dns: resolved and processed queued CONNECT_BSSID");
    CHECK(g_latch.calls == 1, "async-dns: single resolution per login (calls=%d)", g_latch.calls);
    CHECK(strcmp(g_latch.last_host, "slow.example.invalid") == 0,
          "async-dns: resolved configured host");
    t->ops->logout(t);
    nk_relay_client_destroy(c);

    /* Failure surfaces lobby dead + named error asynchronously. */
    memset((void *)&g_latch, 0, sizeof(g_latch));
    c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "async-dns-fail: client created");
    t = nk_relay_client_transport(c);
    CHECK(t->ops->login(t, mac, "DnsFail", "ULUS10009") == NK_NET_OK,
          "async-dns-fail: login queued cleanly");
    t->ops->pump(t);
    CHECK(!nk_relay_client_lobby_dead(c), "async-dns-fail: lobby stays alive while resolving");
    CHECK(!t_flag_get(&g_latch.returned),
          "async-dns-fail: login returned before the lookup finished");
    t_flag_set(&g_latch.release, 1);
    for (uint64_t end = test_now_ms() + TEST_WATCHDOG_MS;
         !nk_relay_client_lobby_dead(c) && test_now_ms() < end;) {
        test_sleep_ms(5u);
        t->ops->pump(t);
    }
    CHECK(nk_relay_client_lobby_dead(c), "async-dns-fail: dead flag set after failed resolve");
    CHECK(strstr(nk_relay_client_last_error(c), "resolve") != NULL,
          "async-dns-fail: last_error mentions resolve (%s)", nk_relay_client_last_error(c));
    nk_relay_client_destroy(c);
    nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
    srv_destroy(&srv);
}

/* Audit 2026-11-17 (F-b9935c48, F-5a546d12): destroying a client while its server name is still
 * resolving does not wait for the lookup. The resolver runs on detached, frees its job itself
 * once it finishes, and keeps its own Winsock reference, so the lookup still works after the
 * client's WSACleanup dropped the last other one. */
static void test_destroy_detaches_pending_resolve(void) {
    memset((void *)&g_latch, 0, sizeof(g_latch));
    g_latch.succeed = true;
#ifdef _WIN32
    /* Drop main's reference: from here only the client and its resolver hold Winsock. */
    WSACleanup();
#endif
    nk_relay_client_set_resolve_hook_for_test(latch_resolve_hook, &g_latch);
    NkAdhocRelayConfig cfg = {"pending.example.invalid", 1u, 2u, NK_RELAY_PORT_OFFSET};
    NkAdhocRelayClient *c = nk_relay_client_create(&cfg);
    CHECK(c != NULL, "detach: client created");
    const unsigned live_before = nk_relay_client_resolve_jobs_live_for_test();
    if (c) {
        NkAdhocTransport *t = nk_relay_client_transport(c);
        static const uint8_t mac[6] = {0x02, 0x41, 0x42, 0x43, 0x44, 0x45};
        CHECK(t->ops->login(t, mac, "Detach", "ULUS10009") == NK_NET_OK,
              "detach: login started a lookup");
        for (uint64_t end = test_now_ms() + TEST_WATCHDOG_MS;
             test_now_ms() < end && !t_flag_get(&g_latch.started);)
            test_sleep_ms(1u);
        CHECK(t_flag_get(&g_latch.started), "detach: the resolver is inside its lookup");
        nk_relay_client_destroy(c);
        CHECK(!t_flag_get(&g_latch.returned),
              "detach: destroy returned without waiting for the pending lookup");
        CHECK(nk_relay_client_resolve_jobs_live_for_test() == live_before + 1u,
              "detach: the detached resolver still owns its job (live %u, before %u)",
              nk_relay_client_resolve_jobs_live_for_test(), live_before);
    }
    t_flag_set(&g_latch.release, 1);
    for (uint64_t end = test_now_ms() + TEST_WATCHDOG_MS;
         test_now_ms() < end && nk_relay_client_resolve_jobs_live_for_test() != live_before;)
        test_sleep_ms(1u);
    CHECK(nk_relay_client_resolve_jobs_live_for_test() == live_before,
          "detach: the resolver freed its job once the lookup finished (live %u)",
          nk_relay_client_resolve_jobs_live_for_test());
    CHECK(t_flag_get(&g_latch.winsock_ok),
          "detach: the lookup still had Winsock after the client's cleanup");
    nk_relay_client_set_resolve_hook_for_test(NULL, NULL);
#ifdef _WIN32
    WSADATA wsa;
    CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "detach: Winsock started again for main");
#endif
}

int main(void) {
#ifdef _WIN32
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        fprintf(stderr, "WSAStartup failed\n");
        return 1;
    }
#endif
    test_two_clients_loopback();
    test_name_mark();
    test_room_rule_hides_who_does_not_match();
    test_room_rule_cross_play();
    test_room_rule_tag_not_sent();
    test_room_rule_two_joins_at_once();
    test_room_rule_data_waits_for_the_answer();
    test_room_rule_streams_wait_for_the_answer();
    test_room_rule_join_given_up();
    test_room_rule_reconnect();
    test_room_rule_login_forgets_the_last_room();
    test_room_rule_shared_peer_id();
    test_room_rule_server_that_cuts_the_field();
    test_room_rule_crowded_room();
    test_room_rule_many_come_and_go();
    test_out_of_the_room();
    test_out_of_the_room_shared_peer_id();
    test_ptp_ack_names_the_peer();
    test_frames_from_nobody();
    test_bad_server_frames_fail_closed();
    test_close_sends_what_waits(CLOSE_PDP);
    test_close_sends_what_waits(CLOSE_PTP);
    test_close_sends_what_waits(CLOSE_LEAVE);
    test_login_refusal(false);
    test_login_refusal(true);
    test_shutdown_ends_every_connection();
    test_ended_streams_and_lobby_come_back();
    test_new_login_after_a_lost_lobby_keeps_the_room_tag();
    test_refused_streams_stay_down_and_uncounted();
    test_ptp_accept_waits_for_free_slot();
    test_lobby_burst_waits_for_queue_room();
    test_pdp_burst_waits_for_queue_room();
    test_ptp_port_reuse();
    test_lobby_tries_each_resolved_address();
    test_lobby_passes_over_a_silent_address();
    test_numeric_address_that_cannot_connect();
    test_probe_connects_and_sends_nothing();
    test_probe_name_lookup();
    test_probe_cancelled_while_waiting();
    test_probe_tries_each_address();
    test_offline_opens_nothing();
    for (int way = 0; way < OFFLINE_WAYS; way++) {
        test_offline_drops_what_waits(way, false);
        test_offline_drops_what_waits(way, true);
    }
    test_offline_drops_a_waiting_login();
    test_posix_high_fd_above_fd_setsize();
    test_async_dns_resolve_nonblocking_and_failure();
    test_destroy_detaches_pending_resolve();
#ifdef _WIN32
    WSACleanup();
#endif
    if (g_failures) {
        fprintf(stderr, "test_nk_adhoc_relay_client: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_nk_adhoc_relay_client: PASS\n");
    return 0;
}
