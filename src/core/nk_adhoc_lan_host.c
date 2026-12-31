/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2014- PPSSPP Project
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * Local play's LAN host (#4085): the ad hoc lobby and data relay served from one player's device
 * on its own network (nk_adhoc_lan_host.h says what it does and what it refuses).
 *
 * The lobby (host_login, a player's logout in sweep, host_join, host_leave, host_scan and the opcode
 * rules of lobby_process) is translated from PPSSPP's ad hoc server (https://github.com/hrydgard/ppsspp)
 * Core/HLE/proAdhocServer.cpp at revision 3bc60270eae3069f13dfbfdb7292a7e1375de6f6
 * (GPL-2.0-or-later; that file is PPSSPP's port of Coldbird's aemu server): login_user_stream,
 * login_user_data, logout_user, connect_user, disconnect_user, send_scan_results,
 * get_user_state's timeout and the opcode rules of server_loop. Label: derived-translated
 * (docs/provenance/INDEPENDENCE_MODEL.md). This file is conveyed as GPL-3.0-or-later.
 *
 * Modified for this project (2026-12-16; see src/core/PROVENANCE.md):
 *   - C99 over fixed arrays instead of linked lists of user, game and group nodes, as
 *     nk_adhoc_net.c's lobby does: a group's members are kept newest first and groups carry a
 *     creation number, so a join and a scan go newest first as PPSSPP's head-linked lists do.
 *     A group's BSSID is 02:00 then its creation number (the medium's numbering) where PPSSPP
 *     draws random bytes.
 *   - Non-blocking Winsock2 or POSIX sockets pumped by the caller, with no thread, no select and
 *     no status log. Each connection's bytes are queued, bounded, and written as the peer reads.
 *   - Refused where PPSSPP accepts: a source outside loopback and the served subnet (before any
 *     byte is read); a connection over the bounds of nk_adhoc_lan_host.h; a MAC already logged in,
 *     bytes 1 to 5 compared (PPSSPP logs it and accepts it); a group-address (multicast) MAC; a
 *     nickname with a control byte (below 0x20, or 0x7F) before its first zero byte; a client that
 *     stays over the lobby packet rate for NkLanHostLimits.flood_ms (what is over waits, unread,
 *     until then). Each closes the connection, as PPSSPP's logout_user closes the stream for the
 *     requests it refuses.
 *   - The peer id in CONNECT and DISCONNECT is a number the host gives each login (never 0, never
 *     two live players alike) where PPSSPP sends the client's IP address, which several consoles
 *     on one device share.
 *   - A nickname and a group name are sent on with the bytes after their first zero byte zeroed.
 *     A room tag there (nk_adhoc_relay.h; #4952) goes on with the name, so each player's game can
 *     compare it as it does online.
 *   - Two players whose games do not match do not hear of each other (host_join; #4952): both
 *     have a room tag, of two builds. The joiner still hears of the member: its own client hides it and
 *     says why. The data relay passes nothing between the two.
 *   - CHAT is read and dropped: the project's client shows no chat, so the host relays none.
 *   - The idle timeout runs on the host's own clock, which advances at most LAN_HOST_CLOCK_STEP_MS
 *     per pump: a host that stalls (a paused game, a slow frame) does not count the stall as its
 *     peers' silence. What they sent meanwhile is read at the usual rate (#5664).
 *   - Left out: the product-code overrides (game_product_override), the status log and the
 *     shutdown chat message.
 *   - 2026-12-24 (#5894, #5896): a player whose connection ends leaves once its data connections
 *     have ended too, and a connection that ends is sent what waits for it first (Ending). A login
 *     with the MAC of a player who is leaving waits for that (login_waits); one refused for its
 *     MAC gets one CHAT that says so (nk_lobby_login_refusal) before the close.
 *   - 2026-12-27: before a player who asks to leave is taken out of its group (host_leave), the
 *     datagrams it sent that have arrived are relayed (data_before_leave); data connections are
 *     accepted after the lobby was read (nk_lan_host_pump).
 *
 * The data relay (data_*) is this project's own, written from the wire format of
 * nk_adhoc_relay.h as nk_adhoc_relay_client.c implements it: no aemu_postoffice code is used. Its
 * rules are this file's: a data connection belongs to the logged-in player at its source address
 * whose MAC it names, as soon as its opening packet is read (accept_data), and datagrams and PTP
 * connects reach only players of the same game who are in the same room now (play_together). The
 * list of this device's addresses for the Local play card (nk_lan_host_local_addresses) is this
 * project's own too; the address rules it and the host apply are in nk_adhoc_relay.c. */

#ifndef _WIN32
#  ifndef _POSIX_C_SOURCE
#    define _POSIX_C_SOURCE 200809L
#  endif
#  ifndef _DEFAULT_SOURCE
#    define _DEFAULT_SOURCE /* glibc: IFF_UP and IFF_LOOPBACK in <net/if.h> */
#  endif
#endif

#include "nk_adhoc_lan_host.h"
#include "nk_adhoc_relay.h"
#include "nk_nickname.h"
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
typedef SOCKET HostSock;
#  define HOST_BROADCAST_BIND net.address
#  define HOST_MSG_TOO_LONG WSAEMSGSIZE
#  define HOST_CONN_RESET WSAECONNRESET
#  define HOST_CONN_REFUSED WSAECONNREFUSED
#  define HOST_BAD_SOCK INVALID_SOCKET
#  define HOST_END_SENDING SD_SEND
#  define HOST_SEND_FLAGS 0
static uint64_t host_now_ms(void) { return (uint64_t)GetTickCount64(); }
static int host_sock_err(void) { return WSAGetLastError(); }
static bool host_would_block(int err) {
    return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEALREADY;
}
#  define HOST_ERR_ADDR_NOT_HERE WSAEADDRNOTAVAIL
#  define HOST_ERR_ADDR_IN_USE WSAEADDRINUSE
static void host_close_sock(HostSock fd) {
    if (fd != HOST_BAD_SOCK) closesocket(fd);
}
static bool host_net_ref(void) {
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
}
static void host_net_unref(void) { (void)WSACleanup(); }
static void host_sleep_1ms(void) { Sleep(1u); }
/* Non-blocking, not inherited by child processes. */
static bool host_sock_setup(HostSock fd) {
    u_long on = 1u;
    if (ioctlsocket(fd, FIONBIO, &on) != 0) return false;
    (void)SetHandleInformation((HANDLE)fd, HANDLE_FLAG_INHERIT, 0);
    return true;
}
/* No other socket may bind the port while the host holds it. */
static void host_listen_opts(HostSock fd) {
    int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&on, sizeof(on));
}
static long host_send(HostSock fd, const uint8_t *p, size_t n) {
    const int want = n > 0x7fffffffu ? 0x7fffffff : (int)n;
    return (long)send(fd, (const char *)p, want, HOST_SEND_FLAGS);
}
static long host_recv(HostSock fd, uint8_t *p, size_t n) {
    const int want = n > 0x7fffffffu ? 0x7fffffff : (int)n;
    return (long)recv(fd, (char *)p, want, 0);
}
/* Each IPv4 interface that is up and not loopback, with its netmask (host order). False when the
 * system does not give the list. */
static bool host_list_ipv4(void (*fn)(uint32_t address, uint32_t mask, void *ctx), void *ctx) {
    if (!host_net_ref()) return false;
    bool listed = false;
    const SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s != INVALID_SOCKET) {
        INTERFACE_INFO list[32];
        DWORD bytes = 0u;
        if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, NULL, 0u, list, (DWORD)sizeof list, &bytes, NULL,
                     NULL) == 0) {
            listed = true;
            const DWORD count = bytes / (DWORD)sizeof list[0];
            for (DWORD i = 0u; i < count && i < 32u; i++) {
                if (!(list[i].iiFlags & IFF_UP) || (list[i].iiFlags & IFF_LOOPBACK)) continue;
                fn((uint32_t)ntohl(list[i].iiAddress.AddressIn.sin_addr.s_addr),
                   (uint32_t)ntohl(list[i].iiNetmask.AddressIn.sin_addr.s_addr), ctx);
            }
        }
        closesocket(s);
    }
    host_net_unref();
    return listed;
}
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <ifaddrs.h>
#  include <net/if.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <time.h>
#  include <unistd.h>
typedef int HostSock;
#  define HOST_BROADCAST_BIND broadcast
#  define HOST_MSG_TOO_LONG EMSGSIZE
#  define HOST_CONN_RESET ECONNRESET
#  define HOST_CONN_REFUSED ECONNREFUSED
#  define HOST_BAD_SOCK (-1)
#  define HOST_END_SENDING SHUT_WR
#  ifdef MSG_NOSIGNAL
#    define HOST_SEND_FLAGS MSG_NOSIGNAL
#  else
#    define HOST_SEND_FLAGS 0
#  endif
/* With the time the device was suspended where the system has such a clock (Linux and Android), as
 * GetTickCount64 has it on Windows: a suspend is a pause of the host like any other. */
#  ifdef CLOCK_BOOTTIME
#    define HOST_CLOCK CLOCK_BOOTTIME
#  else
#    define HOST_CLOCK CLOCK_MONOTONIC
#  endif
static uint64_t host_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(HOST_CLOCK, &ts) != 0) return 0u;
    return (uint64_t)ts.tv_sec * UINT64_C(1000) + (uint64_t)(ts.tv_nsec / 1000000L);
}
static int host_sock_err(void) { return errno; }
static bool host_would_block(int err) {
    return err == EAGAIN || err == EWOULDBLOCK || err == EINPROGRESS || err == EALREADY ||
           err == EINTR;
}
#  define HOST_ERR_ADDR_NOT_HERE EADDRNOTAVAIL
#  define HOST_ERR_ADDR_IN_USE EADDRINUSE
static void host_close_sock(HostSock fd) {
    if (fd != HOST_BAD_SOCK) (void)close(fd);
}
static bool host_net_ref(void) { return true; }
static void host_net_unref(void) {}
static void host_sleep_1ms(void) {
    const struct timespec ts = {0, 1000000L};
    (void)nanosleep(&ts, NULL);
}
static bool host_sock_setup(HostSock fd) {
    const int fl = fcntl(fd, F_GETFL, 0);
    if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return false;
    const int fdf = fcntl(fd, F_GETFD, 0);
    if (fdf >= 0) (void)fcntl(fd, F_SETFD, fdf | FD_CLOEXEC);
    return true;
}
/* A restarted host may bind again while old connections wait out TIME_WAIT. */
static void host_listen_opts(HostSock fd) {
    int on = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&on, sizeof(on));
}
static long host_send(HostSock fd, const uint8_t *p, size_t n) {
    return (long)send(fd, p, n, HOST_SEND_FLAGS);
}
static long host_recv(HostSock fd, uint8_t *p, size_t n) { return (long)recv(fd, p, n, 0); }
static bool host_list_ipv4(void (*fn)(uint32_t address, uint32_t mask, void *ctx), void *ctx) {
    struct ifaddrs *all = NULL;
    if (getifaddrs(&all) != 0) return false;
    for (const struct ifaddrs *i = all; i; i = i->ifa_next) {
        if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET) continue;
        if (!(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in a, m;
        memcpy(&a, i->ifa_addr, sizeof a);
        memcpy(&m, i->ifa_netmask, sizeof m);
        fn((uint32_t)ntohl(a.sin_addr.s_addr), (uint32_t)ntohl(m.sin_addr.s_addr), ctx);
    }
    freeifaddrs(all);
    return true;
}
#endif

#define LAN_HOST_LOBBY_RX 512u                 /* the largest lobby packet is 144 bytes */
#define LAN_HOST_DATA_RX (64u * 1024u)         /* holds the largest frame, 4 + 51200 bytes */
#define LAN_HOST_ACCEPTS_PER_PUMP 16u
#define LAN_HOST_CLOCK_STEP_MS UINT64_C(250)   /* the most one pump advances the host's clock */
#define LAN_HOST_CHAT_C2S_SIZE 65u             /* opcode, message 64 */
#define LAN_HOST_LOG_PER_REASON 4u

/* How long an end may take (#5894). Choices of this project, not measured on a PSP. */
#define LAN_HOST_END_MS UINT64_C(2000)  /* one connection: until its peer has closed too */
#define LAN_HOST_LEAVE_MS UINT64_C(500) /* a player whose lobby connection ended: until its data
                                         * connections have ended too */
#define LAN_HOST_STOP_MS UINT64_C(250)  /* nk_lan_host_stop, for every connection together */
#define LAN_HOST_STOP_RELAY_MS UINT64_C(200) /* of which relaying what still arrives may take this
                                              * much; the rest is for the ends */
#define LAN_HOST_SETTLE_MS UINT64_C(5)  /* relaying lasts at least this long, and as long after a PTP
                                         * stream last moved: the hosting game's own last bytes may
                                         * still cross loopback */
#define LAN_HOST_SETTLE_STREAM_MS UINT64_C(50) /* the same while a PTP stream is open: another player's
                                                * next block may still cross the network */
#define LAN_HOST_END_READS 16u          /* reads thrown away per ending connection and pump */

/* Why a connection closed or was refused: each has a stats counter and logs its first few. */
enum {
    WHY_NOT_LOCAL = 0,
    WHY_FULL,
    WHY_BAD_PACKET,
    WHY_WRONG_STATE,
    WHY_BAD_LOGIN,
    WHY_SAME_ADDRESS,  /* told to the peer before it closes (nk_lobby_login_refusal) */
    WHY_FLOOD,
    WHY_SLOW,
    WHY_HANDSHAKE,
    WHY_IDLE,
    WHY_PTP_REFUSED,
    WHY_PTP_UNANSWERED,
    WHY_PEER_CLOSED,   /* the peer ended it, or a socket error: not counted */
    WHY_FOLLOWS,       /* its player or its stream partner went: not counted */
    WHY_REPLACED,      /* the same player opened the same socket again: not counted */
    WHY_COUNT
};

typedef struct Link {
    HostSock fd;
    uint32_t addr; /* host order, as nk_relay_lan_peer_ok judged it */
    uint16_t port;
    uint64_t opened_ms;
    uint64_t last_rx_ms;
    uint64_t stall_ms; /* when the queued bytes last moved; meaningful while tx_len > 0 */
    uint8_t *rx;   /* the unread bytes are rx[rx_off, rx_len) */
    size_t rx_off;
    size_t rx_len;
    size_t rx_cap;
    size_t rx_need; /* the unread bytes the packet at the front needs, when it stopped for more */
    int rx_held;    /* the last processing stopped at the pump's budget or the per-second rate */
    uint8_t *tx;
    size_t tx_len;
    size_t tx_cap;
    size_t tx_limit;
    uint64_t win_ms;
    uint32_t win_frames;
    uint64_t win_bytes;
    int win_over;     /* something waited for the end of this second */
    uint64_t over_ms; /* the first of the seconds in a row in which something waited */
    int eof;
    int rx_got;    /* the last link_read took bytes from the socket */
    int closing;   /* 0, or 1 + a WHY_ reason */
    int drain;     /* 0, or 1 + a WHY_ reason: closes once what is queued to it is sent */
    int reset;     /* the socket failed: nothing more can be sent, what arrived is still used */
} Link;

/* A connection that is over for the host but not yet for its peer (#5894): what was queued is
 * sent, then the sending side is shut down, and what still comes is read and dropped until the
 * peer closes. Closing a socket with unread bytes instead sends a reset, and a reset can take the
 * last bytes on their way to the peer with it. */
typedef struct Ending {
    int used;
    HostSock fd;
    uint8_t *tx;
    size_t tx_off;
    size_t tx_len;
    int sent_all; /* everything is sent and the sending side is shut down */
    uint64_t until_ms;
} Ending;
#define LAN_HOST_ENDINGS (NK_LAN_HOST_MAX_LOBBY + NK_LAN_HOST_MAX_DATA) /* a stop ends them all */

enum { LOBBY_FREE = 0, LOBBY_WAIT_LOGIN, LOBBY_PLAYER };

typedef struct Player {
    int state;
    Link link;
    uint8_t rx_store[LAN_HOST_LOBBY_RX];
    int leaving; /* its lobby connection ended (finish_leaving), at left_ms */
    uint64_t left_ms;
    int returning; /* it is leaving, and a login with its MAC waits for that (login_waits) */
    uint32_t id;
    uint8_t mac[NK_RELAY_MAC_LEN];
    uint8_t name[NK_RELAY_NICKNAME_LEN];
    char product[NK_RELAY_PRODUCT_LEN + 1u];
    int group; /* index, or -1 */
    bool has_tag;
    NkRoomTag tag;
} Player;

typedef struct Group {
    int used;
    uint64_t number;
    char product[NK_RELAY_PRODUCT_LEN + 1u];
    uint8_t name[NK_RELAY_GROUP_LEN];
    uint8_t bssid[NK_RELAY_MAC_LEN];
    int members[NK_LAN_HOST_MAX_LOBBY]; /* player indices, newest first */
    unsigned count;
} Group;

enum {
    DATA_FREE = 0,
    DATA_WAIT_INIT,    /* the 24-byte opening packet has not all arrived */
    DATA_UNBOUND,      /* opened, waiting for its player's login */
    DATA_PDP,
    DATA_LISTEN,
    DATA_EARLY_CONNECT, /* a PTP connect whose listener is not there yet (#5895) */
    DATA_CONNECT_WAIT, /* a PTP connect told to its listener, waiting for the accept */
    DATA_STREAM
};

typedef struct DataConn {
    int state;
    uint32_t serial;     /* unique per accepted connection, so a stored index can be checked */
    Link link;
    uint32_t kind;       /* NkRelayInit */
    uint8_t src[NK_RELAY_MAC_LEN];
    uint16_t sport;      /* wire ports, as the client sends them */
    uint8_t dst[NK_RELAY_MAC_LEN];
    uint16_t dport;
    uint64_t state_ms;   /* when it entered its state */
    int owner;           /* player index once bound */
    uint32_t owner_id;
    int partner;         /* CONNECT_WAIT: its listener; STREAM: the other end */
    uint32_t partner_serial;
} DataConn;

struct NkLanHost {
    HostSock lobby_fd;
    HostSock data_fd;
    uint32_t served;
    unsigned prefix;
    uint16_t lobby_port;
    uint16_t data_port;
    NkLanHostLimits lim;
    NkLanHostLogFn log;
    void *log_ctx;
    int net_ref;
    uint64_t last_real_ms;
    uint64_t clock_ms;
    uint32_t next_id;
    uint32_t next_serial;
    uint64_t groups_made;
    Player players[NK_LAN_HOST_MAX_LOBBY];
    Group groups[NK_LAN_HOST_MAX_LOBBY];
    DataConn data[NK_LAN_HOST_MAX_DATA];
    Ending endings[LAN_HOST_ENDINGS];
    unsigned data_first;  /* the data slot each pass starts at: where the last budget ran out */
    int budget_out_at;    /* this pump: the slot where the budget ran out, or -1 */
    uint32_t frames_left; /* this pump's budget (NK_LAN_HOST_FRAMES_PER_PUMP, _BYTES_PER_PUMP) */
    size_t bytes_left;
    uint32_t frames_last_pump;
    uint64_t rx_moved;    /* bytes moved inside receive buffers since start */
#ifdef NK_LAN_HOST_TEST_HOOKS
    uint64_t ptp_bytes_queued;
    uint64_t paused_ms;   /* added to the real clock by nk_lan_host_pause_for_test */
#endif
    NkLanHostStats st;
    uint32_t logged[WHY_COUNT];
};

static unsigned s_listeners_opened;

unsigned nk_lan_host_listeners_opened(void) { return s_listeners_opened; }

#ifdef NK_LAN_HOST_TEST_HOOKS
static NkLanHostPeerAddrHook s_addr_hook;
static void *s_addr_hook_ctx;

void nk_lan_host_set_peer_addr_hook_for_test(NkLanHostPeerAddrHook fn, void *ctx) {
    s_addr_hook = fn;
    s_addr_hook_ctx = ctx;
}
#endif

/* ---- addresses ----------------------------------------------------------------------------- */

static bool ip_loopback(uint32_t a) { return (a >> 24) == 127u; }
static uint32_t prefix_mask(unsigned prefix) {
    return prefix == 0u ? 0u : (prefix >= 32u ? 0xffffffffu : ~(0xffffffffu >> prefix));
}

static void fmt_ip(char out[16], uint32_t a) {
    snprintf(out, 16, "%u.%u.%u.%u", (unsigned)(a >> 24), (unsigned)((a >> 16) & 0xffu),
             (unsigned)((a >> 8) & 0xffu), (unsigned)(a & 0xffu));
}

typedef struct AddrList {
    NkLanHostAddress *out;
    size_t cap;
    size_t n;
} AddrList;

/* One interface address from host_list_ipv4: kept when it may host and is not loopback. */
static void addr_collect(uint32_t address, uint32_t mask, void *ctx) {
    AddrList *list = (AddrList *)ctx;
    unsigned prefix = 0u;
    while (prefix < 32u && (mask & (0x80000000u >> prefix))) prefix++;
    if (mask != prefix_mask(prefix) || ip_loopback(address) ||
        !nk_relay_lan_address_ok(address, prefix, NULL) || list->n >= list->cap)
        return;
    for (size_t i = 0u; i < list->n; i++)
        if (list->out[i].address == address) return;
    NkLanHostAddress *a = &list->out[list->n++];
    char ip[16];
    fmt_ip(ip, address);
    a->address = address;
    a->prefix_len = prefix;
    snprintf(a->text, sizeof a->text, "%s/%u", ip, prefix);
}

size_t nk_lan_host_local_addresses(NkLanHostAddress *out, size_t cap) {
    if (!out || cap == 0u) return 0u;
    AddrList list = {out, cap, 0u};
    (void)host_list_ipv4(addr_collect, &list);
    return list.n;
}

typedef struct AddrFind {
    uint32_t address;
    bool found;
} AddrFind;

static void addr_find(uint32_t address, uint32_t mask, void *ctx) {
    AddrFind *find = (AddrFind *)ctx;
    (void)mask;
    if (address == find->address) find->found = true;
}

bool nk_lan_host_address_missing(uint32_t address) {
    AddrFind find = {address, false};
    return host_list_ipv4(addr_find, &find) && !find.found;
}

/* Local play discovery (#4085). NKQ1 asks on the subnet. NKR1 carries the
 * sender's IPv4 address, lobby port (network order) and two zero-padded
 * UTF-8 strings. Only the launcher opens this socket, for one card. */
enum { ROOM_PORT = 27314, FIND_PORT = 27315, REPLY_SIZE = 76 };

void nk_lan_discovery_close(NkLanDiscovery *d) {
    if (!d->open) return;
    host_close_sock((HostSock)d->fd);
    host_net_unref();
    d->open = false;
}

bool nk_lan_discovery_start(NkLanDiscovery *d, NkLanHostAddress net, bool hosting, uint64_t now) {
    nk_lan_discovery_close(d);
    memset(d, 0, sizeof *d);
    uint32_t broadcast = net.address | ~prefix_mask(net.prefix_len);
    if (nk_offline() || net.prefix_len < 8 || net.prefix_len > 30 ||
        !nk_relay_lan_address_ok(net.address, net.prefix_len, NULL) ||
        !nk_relay_lan_peer_ok(net.address, net.prefix_len, broadcast)) return false;
#if defined(NK_LAN_HOST_TEST_HOOKS) || defined(NK_PLAYER_STATE_TEST_SEAMS)
    if (net.address != 0x7f000001u) return false;
    broadcast = net.address;
#else
    if (ip_loopback(net.address)) return false;
#endif
    if (!host_net_ref()) return false;
    HostSock fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    const int one = 1;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(hosting ? ROOM_PORT : FIND_PORT);
    sa.sin_addr.s_addr = htonl(hosting ? HOST_BROADCAST_BIND : net.address);
    if (fd == HOST_BAD_SOCK || !host_sock_setup(fd) ||
        setsockopt(fd, SOL_SOCKET, SO_DONTROUTE, (const char *)&one, sizeof one) ||
        setsockopt(fd, IPPROTO_IP, IP_TTL, (const char *)&one, sizeof one) ||
        (!hosting && setsockopt(fd, SOL_SOCKET, SO_BROADCAST, (const char *)&one, sizeof one)) ||
        bind(fd, (struct sockaddr *)&sa, sizeof sa)) {
        host_close_sock(fd);
        host_net_unref();
        return false;
    }
    d->fd = (uintptr_t)fd;
    d->open = true;
    d->hosting = hosting;
    d->net = net;
    d->broadcast = broadcast;
    d->start = d->next = now;
    return true;
}

static bool discovery_send(NkLanDiscovery *d, uint32_t ip, const char *data, int size) {
    struct sockaddr_in to = {0};
    to.sin_family = AF_INET;
    to.sin_port = htons(d->hosting ? FIND_PORT : ROOM_PORT);
#ifdef NK_LAN_HOST_TEST_HOOKS
    if (d->fail_sends_for_test) {
        d->fail_sends_for_test--;
        return false;
    }
#endif
    to.sin_addr.s_addr = htonl(ip);
    return !nk_offline() && sendto((HostSock)d->fd, data, size, 0,
                                    (struct sockaddr *)&to, sizeof to) == size;
}

static bool discovery_text(const char *s) {
    if (s[32] || !nk_nickname_valid(s)) return false;
    for (size_t i = strlen(s); i < 32; i++) if (s[i]) return false;
    return true;
}

/* The title in an answer: 32 bytes at most, never half a letter. A disc's title may hold line breaks
 * and tabs, which discovery_text() refuses, so each control character becomes a space. */
static void discovery_title(char *out, const char *game) {
    size_t bytes = strlen(game);
    if (bytes > 32) {
        bytes = 32;
        while (bytes && (game[bytes] & 0xc0) == 0x80) bytes--;
    }
    for (size_t i = 0; i < bytes; i++) {
        const unsigned char c = (unsigned char)game[i];
        const bool c1 = c == 0xc2u && (unsigned char)game[i + 1] < 0xa0u; /* U+0080 to U+009F, two bytes */
        out[i] = c < 0x20u || c == 0x7fu || c1 ? ' ' : game[i];
        if (c1 && i + 1 < bytes) out[++i] = ' ';
    }
}

bool nk_lan_discovery_tick(NkLanDiscovery *d, uint64_t now, const char *game, const char *name) {
    if (!d->open) return false;
    if (nk_offline() || (d->hosting && (!game || !nk_nickname_valid(name)))) goto failed;
    if (!d->hosting && now - d->start >= 10000u) {
        nk_lan_discovery_close(d);
        return true;
    }
    if (now >= d->next) {
        d->next = now + 1000u;
        d->reads = 0;
        if (!d->hosting && !discovery_send(d, d->broadcast, "NKQ1", 4)) goto failed;
    }
    /* Count even discarded packets against the budget. The extra byte
     * distinguishes a long datagram from a complete reply after truncation. */
    while (d->reads < 16) {
        char msg[REPLY_SIZE + 1];
        struct sockaddr_in from = {0};
        socklen_t len = sizeof from;
        int n = (int)recvfrom((HostSock)d->fd, msg, sizeof msg, 0, (struct sockaddr *)&from, &len);
        if (n < 0) {
            int err = host_sock_err();
#ifdef NK_LAN_HOST_TEST_HOOKS
            if (d->recv_error_for_test && host_would_block(err)) {
                err = d->recv_error_for_test;
                d->recv_error_for_test = 0;
            }
#endif
            if (host_would_block(err)) break;
            /* A peer can close its UDP port before the answer arrives.
             * Winsock reports that lost packet on a later read. */
            if (err != HOST_MSG_TOO_LONG && err != HOST_CONN_RESET && err != HOST_CONN_REFUSED) goto failed;
            d->reads++;
            continue;
        }
        d->reads++;
#ifdef NK_LAN_HOST_TEST_HOOKS
        if (!d->hosting && s_addr_hook)
            from.sin_addr.s_addr = htonl(s_addr_hook(ntohl(from.sin_addr.s_addr), ntohs(from.sin_port),
                                                    s_addr_hook_ctx));
#endif
        uint32_t ip = ntohl(from.sin_addr.s_addr);
        if (from.sin_family != AF_INET || ntohs(from.sin_port) != (d->hosting ? FIND_PORT : ROOM_PORT) ||
            ip_loopback(ip) != ip_loopback(d->net.address) ||
            !nk_relay_lan_peer_ok(d->net.address, d->net.prefix_len, ip) ||
            !nk_relay_lan_address_ok(ip, d->net.prefix_len, NULL)) continue;
        uint16_t port = htons(NK_RELAY_LOBBY_PORT);
        if (d->hosting) {
            if (n != 4 || memcmp(msg, "NKQ1", 4)) continue;
            uint32_t addr = htonl(d->net.address);
            char reply[REPLY_SIZE] = "NKR1";
            memcpy(reply + 4, &addr, 4);
            memcpy(reply + 8, &port, 2);
            memcpy(reply + 10, name, strlen(name));
            discovery_title(reply + 43, game);
            if (!discovery_text(reply + 43)) goto failed;
            /* Losing one answer must not hide the room from other players. The second try is for an
             * error that an earlier answer left on the socket. Five answers in a row that can't be
             * sent mean that nobody sees this room (a firewall, for example). */
            if (discovery_send(d, ip, reply, sizeof reply) || discovery_send(d, ip, reply, sizeof reply)) {
                d->unsent = 0;
            } else if (++d->unsent >= 5) {
                goto failed;
            }
        } else {
            if (n != REPLY_SIZE || memcmp(msg, "NKR1", 4) ||
                memcmp(msg + 4, &from.sin_addr.s_addr, 4) || memcmp(msg + 8, &port, 2) ||
                !discovery_text(msg + 10) || !discovery_text(msg + 43) || d->count >= 8) continue;
            char address[16];
            fmt_ip(address, ip);
            unsigned i = 0;
            while (i < d->count && strcmp(address, d->rooms[i].address)) i++;
            if (i < d->count) continue;
            memcpy(d->rooms[i].address, address, strlen(address) + 1u);
            snprintf(d->rooms[i].label, sizeof d->rooms[i].label, "%.32s / %.32s", msg + 10, msg + 43);
            d->count++;
        }
    }
    return true;
failed:
    nk_lan_discovery_close(d);
    return false;
}

/* ---- logging and counting ------------------------------------------------------------------ */

static void host_log(NkLanHost *h, const char *fmt, ...) {
    if (!h->log) return;
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    h->log(h->log_ctx, line);
}

static const char *const s_why_text[WHY_COUNT] = {
    "not on this network",
    "too many connections",
    "a packet the protocol does not have, or one over its size limit",
    "a packet its state does not take",
    "a login with a bad game code, MAC or nickname",
    "another player has the same MAC address (a copied data folder?); New console ID makes a new one",
    "too many packets per second",
    "it did not read what the host sent it",
    "it did not log in or open in time",
    "silent for too long",
    "no PTP listener or connect to match",
    "a PTP connect nobody accepted",
    "closed by the peer",
    "its player or partner left",
    "replaced by the same socket opened again",
};

static void count_why(NkLanHost *h, int why) {
    switch (why) {
    case WHY_NOT_LOCAL: h->st.refused_not_local++; break;
    case WHY_FULL: h->st.refused_full++; break;
    case WHY_BAD_PACKET: h->st.closed_bad_packet++; break;
    case WHY_WRONG_STATE: h->st.closed_wrong_state++; break;
    case WHY_BAD_LOGIN:
    case WHY_SAME_ADDRESS: h->st.closed_bad_login++; break;
    case WHY_FLOOD: h->st.closed_flood++; break;
    case WHY_SLOW: h->st.closed_slow++; break;
    case WHY_HANDSHAKE: h->st.closed_handshake++; break;
    case WHY_IDLE: h->st.closed_idle++; break;
    case WHY_PTP_REFUSED: h->st.ptp_refused++; break;
    case WHY_PTP_UNANSWERED: h->st.ptp_unanswered++; break;
    default: break;
    }
}

/* Counts why, and logs the first few of each reason by name. */
static void note_why(NkLanHost *h, int why, const char *what, uint32_t addr, uint16_t port) {
    count_why(h, why);
    if (why < 0 || why >= WHY_COUNT || why >= WHY_PEER_CLOSED) return;
    if (h->logged[why] >= LAN_HOST_LOG_PER_REASON) return;
    h->logged[why]++;
    char ip[16];
    fmt_ip(ip, addr);
    host_log(h, "Local play host: %s from %s:%u closed: %s%s", what, ip, (unsigned)port,
             s_why_text[why],
             h->logged[why] == LAN_HOST_LOG_PER_REASON ? " (further ones are counted, not logged)"
                                                        : "");
}

/* ---- links --------------------------------------------------------------------------------- */

/* Closes a player's connection. After a plain close the system goes on sending what it holds; while Go offline
 * (#4959) is on it drops that and ends the connection with a reset. */
static void link_close_sock(HostSock fd) {
    if (fd != HOST_BAD_SOCK && nk_offline()) {
        const struct linger drop = {1, 0};
        (void)setsockopt(fd, SOL_SOCKET, SO_LINGER, (const char *)&drop, sizeof drop);
    }
    host_close_sock(fd);
}

static void link_init(Link *l, HostSock fd, uint32_t addr, uint16_t port, uint64_t now,
                      uint8_t *rx, size_t rx_cap, size_t tx_limit) {
    memset(l, 0, sizeof *l);
    l->fd = fd;
    l->addr = addr;
    l->port = port;
    l->opened_ms = now;
    l->last_rx_ms = now;
    l->win_ms = now;
    l->over_ms = now;
    l->rx = rx;
    l->rx_cap = rx_cap;
    l->tx_limit = tx_limit;
}

static void link_free(Link *l, bool rx_owned) {
    link_close_sock(l->fd);
    l->fd = HOST_BAD_SOCK;
    if (rx_owned) free(l->rx);
    free(l->tx);
    l->rx = NULL;
    l->tx = NULL;
    l->rx_off = l->rx_len = l->tx_len = l->tx_cap = 0u;
}

/* One step of an ending connection; false once it is over. */
static bool ending_step(Ending *e, uint64_t now) {
    while (e->tx_off < e->tx_len) {
        const long sent = host_send(e->fd, e->tx + e->tx_off, e->tx_len - e->tx_off);
        if (sent <= 0) {
            if (sent < 0 && host_would_block(host_sock_err())) break;
            return false;
        }
        e->tx_off += (size_t)sent;
    }
    if (!e->sent_all && e->tx_off == e->tx_len) {
        (void)shutdown(e->fd, HOST_END_SENDING);
        e->sent_all = 1;
    }
    for (unsigned n = 0u; n < LAN_HOST_END_READS; n++) {
        uint8_t dropped[4096];
        const long got = host_recv(e->fd, dropped, sizeof dropped);
        if (got > 0) continue;
        if (got == 0 && e->sent_all) return false;
        if (got < 0 && !host_would_block(host_sock_err())) return false;
        break;
    }
    return now < e->until_ms;
}

static void ending_free(Ending *e) {
    link_close_sock(e->fd);
    free(e->tx);
    memset(e, 0, sizeof *e);
}

/* Steps every ending connection; how many are left. */
static unsigned endings_step(NkLanHost *h, uint64_t now) {
    unsigned left = 0u;
    for (unsigned i = 0u; i < LAN_HOST_ENDINGS; i++) {
        Ending *e = &h->endings[i];
        if (!e->used) continue;
        if (ending_step(e, now)) left++;
        else ending_free(e);
    }
    return left;
}

/* Frees a link whose connection is over. One that kept to the rules ends as Ending says; one closed
 * for what it sent or did not do is closed at once, and so is any while no place is free. */
static void link_end(NkLanHost *h, Link *l, int why, uint64_t now, bool rx_owned) {
    const bool gently = why == WHY_PEER_CLOSED || why == WHY_FOLLOWS || why == WHY_REPLACED ||
                        why == WHY_SAME_ADDRESS;
    const bool over = l->reset || (l->eof && l->tx_len == 0u);
    for (unsigned i = 0u; i < LAN_HOST_ENDINGS && gently && !over; i++) {
        Ending *e = &h->endings[i];
        if (e->used) continue;
        e->used = 1;
        e->fd = l->fd;
        e->tx = l->tx;
        e->tx_len = l->tx_len;
        e->until_ms = now + LAN_HOST_END_MS;
        l->fd = HOST_BAD_SOCK;
        l->tx = NULL;
        break;
    }
    link_free(l, rx_owned);
}

static void link_mark(Link *l, int why) {
    if (!l->closing) l->closing = 1 + why;
}

/* A stream end whose other end has gone: it still receives the blocks that other end completed,
 * then closes. Nothing new is queued to it, and the slow-reader timer (check_times) ends it if its
 * reader stops reading. */
static void link_drain(Link *l, int why) {
    if (!l->closing && !l->drain) l->drain = 1 + why;
}

/* Queues bytes to the peer. False, with nothing queued, when they would pass its limit. */
static bool link_queue(Link *l, uint64_t now, const uint8_t *a, size_t an, const uint8_t *b,
                       size_t bn) {
    if (l->closing) return false;
    const size_t n = an + bn;
    if (l->tx_len > l->tx_limit || n > l->tx_limit - l->tx_len) return false;
    if (l->tx_len + n > l->tx_cap) {
        size_t cap = l->tx_cap ? l->tx_cap : 1024u;
        while (cap < l->tx_len + n) cap *= 2u;
        if (cap > l->tx_limit) cap = l->tx_limit;
        uint8_t *grown = realloc(l->tx, cap);
        if (!grown) return false;
        l->tx = grown;
        l->tx_cap = cap;
    }
    if (l->tx_len == 0u) l->stall_ms = now;
    if (an) memcpy(l->tx + l->tx_len, a, an);
    if (bn) memcpy(l->tx + l->tx_len + an, b, bn);
    l->tx_len += n;
    return true;
}

static bool link_room(const Link *l, size_t n) {
    return !l->closing && l->tx_len <= l->tx_limit && n <= l->tx_limit - l->tx_len;
}

static size_t link_unread(const Link *l) { return l->rx_len - l->rx_off; }
static const uint8_t *link_next(const Link *l) { return l->rx + l->rx_off; }

static bool stream_input_done(const Link *l) {
    const size_t unread = link_unread(l);
    /* At EOF, an incomplete header or body cannot become a complete block. */
    return unread == 0u || unread < l->rx_need;
}

/* Takes n bytes off the front: the read offset moves and nothing is copied (#5062). */
static void link_consume(Link *l, size_t n) {
    if (n >= link_unread(l)) {
        l->rx_off = l->rx_len = 0u;
        return;
    }
    l->rx_off += n;
}

static void link_discard(Link *l) { l->rx_off = l->rx_len = 0u; }

/* Once the buffer is full to its end, moves the unread bytes to its front when at least half of it
 * has been read (the move is then no larger than what was read since the last one) or when the
 * packet at the front needs the room (a packet is moved at most once). So the bytes moved stay
 * within about twice the bytes read, however small the packets. */
static void link_make_room(NkLanHost *h, Link *l) {
    if (l->rx_off == 0u || l->rx_len < l->rx_cap) return;
    const size_t unread = link_unread(l);
    if (l->rx_off < l->rx_cap / 2u && l->rx_need <= unread) return;
    memmove(l->rx, l->rx + l->rx_off, unread);
    h->rx_moved += unread;
    l->rx_off = 0u;
    l->rx_len = unread;
}

/* The socket failed. What arrived before is still used, and then the link ends as at its EOF. */
static void link_reset(Link *l) {
    l->reset = 1;
    l->tx_len = 0u;
}

/* Reads what fits in the receive buffer. */
static void link_read(NkLanHost *h, Link *l, uint64_t now) {
    l->rx_got = 0;
    if (l->closing || l->eof) return;
    link_make_room(h, l);
    while (l->rx_len < l->rx_cap) {
        const long got = host_recv(l->fd, l->rx + l->rx_len, l->rx_cap - l->rx_len);
        if (got > 0) {
            l->rx_len += (size_t)got;
            l->last_rx_ms = now;
            l->rx_got = 1;
            continue;
        }
        if (got == 0) {
            l->eof = 1;
            return;
        }
        if (!host_would_block(host_sock_err())) {
            link_reset(l);
            l->eof = 1;
        }
        return;
    }
}

static void link_flush(Link *l, uint64_t now) {
    if (l->closing) return;
    if (l->reset) l->tx_len = 0u;
    while (l->tx_len > 0u) {
        const long sent = host_send(l->fd, l->tx, l->tx_len);
        if (sent > 0) {
            const size_t n = (size_t)sent;
            if (n < l->tx_len) memmove(l->tx, l->tx + n, l->tx_len - n);
            l->tx_len -= n;
            l->stall_ms = now;
            continue;
        }
        if (sent < 0 && host_would_block(host_sock_err())) return;
        link_reset(l); /* link_read then finds what is left, and the end */
        return;
    }
}

/* Whether the per-second limits have room for one more packet, frame or block. When they do not, it
 * stays unread until the next second, and the sender's stream backs up behind it: after a pause a
 * peer's waiting data comes all at once. Seconds like that in a row for flood_ms are a flood, which
 * closes the connection. */
static bool link_rate_ok(Link *l, uint64_t now, uint32_t frames_limit, uint64_t bytes_limit,
                         uint32_t flood_ms, size_t bytes) {
    const uint64_t passed = now - l->win_ms;
    if (passed >= 1000u) {
        if (!l->win_over || passed >= 2000u) l->over_ms = now;
        l->win_ms = now;
        l->win_frames = 0u;
        l->win_bytes = 0u;
        l->win_over = 0;
    }
    if (l->win_frames < frames_limit && bytes <= bytes_limit && l->win_bytes <= bytes_limit - bytes)
        return true;
    l->win_over = 1;
    l->rx_held = 1;
    if (now - l->over_ms >= flood_ms) link_mark(l, WHY_FLOOD);
    return false;
}

static void link_rate_count(Link *l, size_t bytes) {
    l->win_frames++;
    l->win_bytes += bytes;
}

/* ---- the lobby, translated from proAdhocServer.cpp ----------------------------------------- */

static void put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static void put_u16le(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}
static uint32_t get_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t get_u16le(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }

/* A lobby packet to one player. One that does not fit its queue means the player is not reading:
 * it is disconnected (PPSSPP logs a failed send and carries on). */
static void lobby_send(NkLanHost *h, Player *to, const uint8_t *pkt, size_t n, uint64_t now) {
    (void)h;
    if (to->link.closing) return;
    if (!link_queue(&to->link, now, pkt, n, NULL, 0u)) link_mark(&to->link, WHY_SLOW);
}

/* OPCODE_CONNECT to `to` about `who` (connect_user's packet). */
static void send_connect(NkLanHost *h, Player *to, const Player *who, uint64_t now) {
    uint8_t pkt[NK_LOBBY_S2C_CONNECT_SIZE];
    pkt[0] = NK_LOBBY_CONNECT;
    memcpy(pkt + 1, who->name, NK_RELAY_NICKNAME_LEN);
    memcpy(pkt + 1 + NK_RELAY_NICKNAME_LEN, who->mac, NK_RELAY_MAC_LEN);
    put_u32le(pkt + 1 + NK_RELAY_NICKNAME_LEN + NK_RELAY_MAC_LEN, who->id);
    lobby_send(h, to, pkt, sizeof pkt, now);
}

static NkRoomMismatch room_mismatch(const Player *a, const Player *b) {
    return nk_room_tag_compare(a->has_tag ? &a->tag : NULL, b->has_tag ? &b->tag : NULL, true);
}

/* disconnect_user for a player in a group: it leaves the member list, each remaining member
 * (newest first) that heard of it hears OPCODE_DISCONNECT with its id, and an empty group is
 * deleted. Heard of it: it matches, or it came later (host_join). */
static void host_leave(NkLanHost *h, int pi, uint64_t now) {
    Player *p = &h->players[pi];
    if (p->group < 0) return;
    Group *g = &h->groups[p->group];
    unsigned at = 0u;
    while (at < g->count && g->members[at] != pi) at++;
    if (at < g->count) {
        for (unsigned i = at; i + 1u < g->count; i++) g->members[i] = g->members[i + 1u];
        g->count--;
    }
    uint8_t pkt[NK_LOBBY_S2C_DISCONNECT_SIZE];
    pkt[0] = NK_LOBBY_DISCONNECT;
    put_u32le(pkt + 1, p->id);
    for (unsigned i = 0u; i < g->count; i++) {
        Player *member = &h->players[g->members[i]];
        if (room_mismatch(p, member) == NK_ROOM_MATCH || i < at)
            lobby_send(h, member, pkt, sizeof pkt, now);
    }
    if (g->count == 0u) memset(g, 0, sizeof *g);
    p->group = -1;
}

/* connect_user's group name check: up to the first zero byte, A-Z, a-z and 0-9 only. */
static bool group_name_ok(const uint8_t name[NK_RELAY_GROUP_LEN]) {
    for (unsigned i = 0u; i < NK_RELAY_GROUP_LEN; i++) {
        const uint8_t ch = name[i];
        if (ch == 0u) break;
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) continue;
        return false;
    }
    return true;
}

static bool bssid_number_in_use(const NkLanHost *h, uint32_t low) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++)
        if (h->groups[i].used && (uint32_t)h->groups[i].number == low) return true;
    return false;
}

/* connect_user. For each member already in the group, newest first: the member hears of the
 * joiner, then the joiner of the member, if their games match (#4952; when not, the
 * member hears nothing, and the joiner's client hides the member). The joiner then heads the member list and hears the
 * group's BSSID. A new group gets a BSSID of its own. */
static void host_join(NkLanHost *h, int pi, const uint8_t raw[NK_RELAY_GROUP_LEN], uint64_t now) {
    Player *p = &h->players[pi];
    uint8_t name[NK_RELAY_GROUP_LEN];
    memset(name, 0, sizeof name);
    for (unsigned i = 0u; i < NK_RELAY_GROUP_LEN && raw[i]; i++) name[i] = raw[i];
    int gi = -1;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && gi < 0; i++) {
        const Group *g = &h->groups[i];
        if (g->used && strcmp(g->product, p->product) == 0 &&
            memcmp(g->name, name, NK_RELAY_GROUP_LEN) == 0)
            gi = (int)i;
    }
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && gi < 0; i++) {
        Group *g = &h->groups[i];
        if (g->used) continue;
        uint64_t number;
        do number = ++h->groups_made;
        while (bssid_number_in_use(h, (uint32_t)number));
        memset(g, 0, sizeof *g);
        g->used = 1;
        g->number = number;
        memcpy(g->product, p->product, sizeof g->product);
        memcpy(g->name, name, NK_RELAY_GROUP_LEN);
        g->bssid[0] = 0x02u; /* locally administered, unicast */
        g->bssid[1] = 0x00u;
        g->bssid[2] = (uint8_t)(number >> 24);
        g->bssid[3] = (uint8_t)(number >> 16);
        g->bssid[4] = (uint8_t)(number >> 8);
        g->bssid[5] = (uint8_t)number;
        gi = (int)i;
    }
    /* A player outside every group leaves a free group slot, so gi is set; PPSSPP logs the
     * client out when it cannot allocate a group. */
    if (gi < 0) {
        link_mark(&p->link, WHY_FULL);
        return;
    }
    Group *g = &h->groups[gi];
    bool hidden = false;
    for (unsigned i = 0u; i < g->count; i++) {
        Player *member = &h->players[g->members[i]];
        if (room_mismatch(p, member) == NK_ROOM_MATCH) send_connect(h, member, p, now);
        else hidden = true;
        send_connect(h, p, member, now);
    }
    if (hidden && h->st.joins_hidden++ < LAN_HOST_LOG_PER_REASON)
        host_log(h, "Local play host: a player and a member of its room do not see each other: their games come "
                    "from different Nakagawa builds");
    for (unsigned i = g->count; i > 0u; i--) g->members[i] = g->members[i - 1u];
    g->members[0] = pi;
    g->count++;
    p->group = gi;
    uint8_t pkt[NK_LOBBY_S2C_CONNECT_BSSID_SIZE];
    pkt[0] = NK_LOBBY_CONNECT_BSSID;
    memcpy(pkt + 1, g->bssid, NK_RELAY_MAC_LEN);
    lobby_send(h, p, pkt, sizeof pkt, now);
}

/* send_scan_results: one OPCODE_SCAN per group of the player's game, newest first, each with its
 * BSSID, then OPCODE_SCAN_COMPLETE. */
static void host_scan(NkLanHost *h, int pi, uint64_t now) {
    Player *p = &h->players[pi];
    uint64_t below = UINT64_MAX;
    for (;;) {
        int next = -1;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
            const Group *g = &h->groups[i];
            if (!g->used || g->number >= below || strcmp(g->product, p->product) != 0) continue;
            if (next < 0 || g->number > h->groups[next].number) next = (int)i;
        }
        if (next < 0) break;
        const Group *g = &h->groups[next];
        uint8_t pkt[NK_LOBBY_S2C_SCAN_SIZE];
        pkt[0] = NK_LOBBY_SCAN;
        memcpy(pkt + 1, g->name, NK_RELAY_GROUP_LEN);
        memcpy(pkt + 1 + NK_RELAY_GROUP_LEN, g->bssid, NK_RELAY_MAC_LEN);
        lobby_send(h, p, pkt, sizeof pkt, now);
        below = g->number;
    }
    const uint8_t done = NK_LOBBY_SCAN_COMPLETE;
    lobby_send(h, p, &done, 1u, now);
}

/* A nickname field the host passes on: a first byte that is not zero (login_user_data), and no
 * control byte before the first zero byte (this project's rule). */
static bool nickname_field_ok(const uint8_t *f) {
    if (f[0] == 0u) return false;
    for (unsigned i = 0u; i < NK_RELAY_NICKNAME_LEN && f[i]; i++)
        if (f[i] < 0x20u || f[i] == 0x7fu) return false;
    return true;
}

static uint32_t new_player_id(NkLanHost *h) {
    for (;;) {
        const uint32_t id = h->next_id++;
        if (id == 0u) continue;
        bool taken = false;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && !taken; i++)
            taken = h->players[i].state == LOBBY_PLAYER && h->players[i].id == id;
        if (!taken) return id;
    }
}

/* The same player again, before the host has let the last connection go: its lobby connection has
 * ended, so the login waits until finish_leaving lets it go, LAN_HOST_LEAVE_MS at most. What that
 * player sent last still reaches the others, and they hear that it left before it is back. A MAC
 * matches as in the games' runtime (hle_network.c, is_mac_match). */
static bool login_waits(NkLanHost *h, int pi, const uint8_t mac[NK_RELAY_MAC_LEN]) {
    bool waits = false;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        Player *o = &h->players[i];
        if ((int)i == pi || o->state != LOBBY_PLAYER || o->link.closing ||
            memcmp(o->mac + 1, mac + 1, NK_RELAY_MAC_LEN - 1u) != 0)
            continue;
        link_read(h, &o->link, h->clock_ms); /* its end may not have been read yet */
        if (!o->link.eof) continue;
        o->returning = 1;
        waits = true;
    }
    return waits;
}

/* Tells the peer why its login is refused, for the closing that follows (link_end). */
static int refuse_same_address(Link *l, uint64_t now) {
    uint8_t pkt[NK_LOBBY_S2C_CHAT_SIZE];
    (void)nk_lobby_login_refusal(pkt, NK_LOBBY_REFUSED_SAME_ADDRESS);
    (void)link_queue(l, now, pkt, sizeof pkt, NULL, 0u);
    return WHY_SAME_ADDRESS;
}

/* login_user_data: the product code (nine characters A-Z or 0-9), then the MAC (neither all ones
 * nor all zero), then the nickname, in PPSSPP's order; then this project's rules: no group MAC,
 * no MAC another player holds. Two MACs that differ only in the first byte count as one, as they
 * do in the games' runtime (hle_network.c, is_mac_match), which could not tell the two players
 * apart (#5063). A login that fails any closes the connection. */
static void host_login(NkLanHost *h, int pi, const uint8_t *pkt) {
    Player *p = &h->players[pi];
    char product[NK_RELAY_PRODUCT_LEN + 1u];
    memcpy(product, pkt + 1 + NK_RELAY_MAC_LEN + NK_RELAY_NICKNAME_LEN, NK_RELAY_PRODUCT_LEN);
    product[NK_RELAY_PRODUCT_LEN] = '\0';
    const uint8_t *mac = pkt + 1;
    const uint8_t *name = pkt + 1 + NK_RELAY_MAC_LEN;
    bool ok = nk_relay_product_ok(product) && nk_relay_mac_ok(mac) && (mac[0] & 1u) == 0u &&
              nickname_field_ok(name);
    const bool valid = ok;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && ok; i++) {
        const Player *o = &h->players[i];
        if ((int)i != pi && o->state == LOBBY_PLAYER && !o->link.closing &&
            memcmp(o->mac + 1, mac + 1, NK_RELAY_MAC_LEN - 1u) == 0)
            ok = false;
    }
    if (!ok) {
        link_mark(&p->link, valid ? refuse_same_address(&p->link, h->clock_ms) : WHY_BAD_LOGIN);
        return;
    }
    memcpy(p->mac, mac, NK_RELAY_MAC_LEN);
    memset(p->name, 0, sizeof p->name);
    for (unsigned i = 0u; i < NK_RELAY_NICKNAME_LEN && name[i]; i++) p->name[i] = name[i];
    memcpy(p->product, product, sizeof p->product);
    p->has_tag = nk_room_tag_get(name, &p->tag);
    if (p->has_tag) nk_room_tag_put(p->name, &p->tag);
    p->group = -1;
    p->id = new_player_id(h);
    p->state = LOBBY_PLAYER;
}

/* server_loop's opcode rules, packet by packet. Waiting for a login, only LOGIN is taken; logged
 * in, PING, CONNECT, DISCONNECT, SCAN and CHAT are. A known opcode in the wrong state, a join
 * while in a group, a leave or a scan in the wrong place, closes the connection as PPSSPP's
 * logout_user does; so does an opcode the protocol does not have. */
static void data_before_leave(NkLanHost *h, int pi, uint64_t now);

static void lobby_process(NkLanHost *h, int pi, uint64_t now, bool defer_leave) {
    Player *p = &h->players[pi];
    Link *l = &p->link;
    l->rx_need = 0u;
    while (!l->closing && link_unread(l) > 0u) {
        const uint8_t op = link_next(l)[0];
        size_t need;
        switch (op) {
        case NK_LOBBY_PING:
        case NK_LOBBY_DISCONNECT:
        case NK_LOBBY_SCAN: need = NK_LOBBY_BARE_SIZE; break;
        case NK_LOBBY_LOGIN: need = NK_LOBBY_LOGIN_SIZE; break;
        case NK_LOBBY_CONNECT: need = NK_LOBBY_CONNECT_SIZE; break;
        case NK_LOBBY_CHAT: need = LAN_HOST_CHAT_C2S_SIZE; break;
        default:
            link_mark(l, WHY_BAD_PACKET);
            return;
        }
        if (p->state == LOBBY_WAIT_LOGIN && op != NK_LOBBY_LOGIN) {
            link_mark(l, WHY_WRONG_STATE);
            return;
        }
        if (p->state == LOBBY_PLAYER && op == NK_LOBBY_LOGIN) {
            link_mark(l, WHY_WRONG_STATE);
            return;
        }
        if (link_unread(l) < need) {
            l->rx_need = need;
            return;
        }
        if (defer_leave && op == NK_LOBBY_DISCONNECT) return;
        if (op == NK_LOBBY_LOGIN && login_waits(h, pi, link_next(l) + 1)) return;
        if (!link_rate_ok(l, now, h->lim.lobby_packets_per_s, UINT64_MAX, h->lim.flood_ms, need)) return;
        link_rate_count(l, need);
        uint8_t pkt[NK_LOBBY_LOGIN_SIZE];
        memcpy(pkt, link_next(l), need);
        link_consume(l, need);
        switch (op) {
        case NK_LOBBY_LOGIN: host_login(h, pi, pkt); break;
        case NK_LOBBY_PING: break;
        case NK_LOBBY_CHAT: break; /* read and dropped: no chat is relayed */
        case NK_LOBBY_CONNECT:
            if (!group_name_ok(pkt + 1)) link_mark(l, WHY_BAD_PACKET);
            else if (p->group >= 0) link_mark(l, WHY_WRONG_STATE);
            else host_join(h, pi, pkt + 1, now);
            break;
        case NK_LOBBY_DISCONNECT:
            if (p->group < 0) {
                link_mark(l, WHY_WRONG_STATE);
            } else {
                data_before_leave(h, pi, now);
                host_leave(h, pi, now);
            }
            break;
        case NK_LOBBY_SCAN:
            if (p->group >= 0) link_mark(l, WHY_WRONG_STATE);
            else host_scan(h, pi, now);
            break;
        default: break;
        }
    }
}

/* ---- the data relay (this project's own) --------------------------------------------------- */

static DataConn *data_ref(NkLanHost *h, int index, uint32_t serial) {
    if (index < 0 || (unsigned)index >= NK_LAN_HOST_MAX_DATA) return NULL;
    DataConn *d = &h->data[index];
    return (d->state != DATA_FREE && d->serial == serial && !d->link.closing) ? d : NULL;
}

static const Player *data_owner(const NkLanHost *h, const DataConn *d) {
    if (d->owner < 0 || (unsigned)d->owner >= NK_LAN_HOST_MAX_LOBBY) return NULL;
    const Player *p = &h->players[d->owner];
    return (p->state == LOBBY_PLAYER && p->id == d->owner_id && !p->link.closing) ? p : NULL;
}

static bool data_bound(const DataConn *d) {
    return d->state == DATA_PDP || d->state == DATA_LISTEN || d->state == DATA_EARLY_CONNECT ||
           d->state == DATA_CONNECT_WAIT || d->state == DATA_STREAM;
}

/* Whether the two ends' players play together: one game, games that match (#4952), and one room now.
 * A player who has left a room, or moved to another, neither reaches its members nor is reached by
 * them. Two players in no room pass data as before, so a socket made before a room is joined works. */
static bool play_together(const NkLanHost *h, const DataConn *a, const DataConn *b) {
    const Player *pa = data_owner(h, a);
    const Player *pb = data_owner(h, b);
    return pa && pb && pa->group == pb->group && strcmp(pa->product, pb->product) == 0 &&
           room_mismatch(pa, pb) == NK_ROOM_MATCH;
}

static void data_process(NkLanHost *h, int di, uint64_t now);

/* Two bound connections of one player for the same socket: the same kind and local port, and for a
 * PTP connect the same remote end. */
static bool data_same_socket(const DataConn *a, const DataConn *b) {
    return a->kind == b->kind && a->owner_id == b->owner_id && a->sport == b->sport &&
           (a->kind != NK_RELAY_INIT_PTP_CONNECT ||
            (a->dport == b->dport && memcmp(a->dst, b->dst, NK_RELAY_MAC_LEN) == 0));
}

/* Ends a connection whose socket was opened again. What the client sent on a PDP socket before it
 * closed it goes on first. */
static void data_replace(NkLanHost *h, int di) {
    DataConn *d = &h->data[di];
    if (d->state == DATA_PDP) {
        link_read(h, &d->link, h->clock_ms);
        data_process(h, di, h->clock_ms);
    }
    link_mark(&d->link, WHY_REPLACED);
}

/* The client closed a socket and opened it again: the connection that came last is the one it uses,
 * whichever of them starts first here. Closes the others in the same state; true when `di` itself
 * is an older one, and closed. */
static bool data_replace_older(NkLanHost *h, int di) {
    const DataConn *d = &h->data[di];
    bool older = false;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *o = &h->data[i];
        if ((int)i == di || !data_bound(o) || o->link.closing || !data_same_socket(o, d)) continue;
        if (o->serial > d->serial) older = true;
        else if (o->state == d->state) data_replace(h, (int)i);
    }
    if (older) data_replace(h, di);
    return older;
}

static void put_ptp_note(uint8_t out[NK_RELAY_PTP_CONNECT_SIZE], const uint8_t mac[NK_RELAY_MAC_LEN],
                         uint16_t port) {
    memset(out, 0, NK_RELAY_PTP_CONNECT_SIZE);
    memcpy(out, mac, NK_RELAY_MAC_LEN);
    put_u16le(out + 8, port);
}

/* A PTP connect finds no listener (#5895): the other game may be about to open one, so the connect
 * waits NK_LAN_HOST_PTP_EARLY_MS and data_process tries it again. True while it may wait. */
static bool data_wait_early(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    if (d->state == DATA_EARLY_CONNECT) return now - d->state_ms < NK_LAN_HOST_PTP_EARLY_MS;
    unsigned early = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *o = &h->data[i];
        if (o->state == DATA_EARLY_CONNECT && !o->link.closing && o->owner_id == d->owner_id) early++;
    }
    if (early >= NK_LAN_HOST_MAX_PTP_EARLY) return false;
    d->state = DATA_EARLY_CONNECT;
    d->state_ms = now;
    return true;
}

/* A bound connection starts its kind's work: PDP and listen sockets register, a PTP connect is
 * told to its listener, and a PTP accept is paired with the connect it answers. */
static void data_start(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    switch (d->kind) {
    case NK_RELAY_INIT_PDP:
        d->state = DATA_PDP;
        (void)data_replace_older(h, di);
        break;
    case NK_RELAY_INIT_PTP_LISTEN:
        d->state = DATA_LISTEN;
        (void)data_replace_older(h, di);
        break;
    case NK_RELAY_INIT_PTP_CONNECT: {
        int li = -1;
        unsigned waiting = 0u;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
            DataConn *o = &h->data[i];
            if (o->state == DATA_LISTEN && !o->link.closing && o->sport == d->dport &&
                memcmp(o->src, d->dst, NK_RELAY_MAC_LEN) == 0 && play_together(h, o, d))
                li = (int)i;
        }
        if (data_replace_older(h, di)) return; /* its listener hears only of the newer one */
        if (li < 0) {
            if (!data_wait_early(h, di, now)) link_mark(&d->link, WHY_PTP_REFUSED);
            return;
        }
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
            const DataConn *o = &h->data[i];
            if (o->state == DATA_CONNECT_WAIT && !o->link.closing && o->partner == li &&
                o->partner_serial == h->data[li].serial)
                waiting++;
        }
        uint8_t note[NK_RELAY_PTP_CONNECT_SIZE];
        put_ptp_note(note, d->src, d->sport);
        if (waiting >= NK_LAN_HOST_MAX_PTP_PENDING || !link_queue(&h->data[li].link, now, note, sizeof note, NULL, 0u)) {
            link_mark(&d->link, WHY_PTP_REFUSED);
            return;
        }
        d->state = DATA_CONNECT_WAIT;
        d->state_ms = now;
        d->partner = li;
        d->partner_serial = h->data[li].serial;
        (void)data_replace_older(h, di);
        break;
    }
    case NK_RELAY_INIT_PTP_ACCEPT: {
        int ci = -1;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
            DataConn *o = &h->data[i];
            if (o->state == DATA_CONNECT_WAIT && !o->link.closing && o->sport == d->dport &&
                o->dport == d->sport && memcmp(o->src, d->dst, NK_RELAY_MAC_LEN) == 0 &&
                memcmp(o->dst, d->src, NK_RELAY_MAC_LEN) == 0 && play_together(h, o, d) &&
                (ci < 0 || o->serial > h->data[ci].serial))
                ci = (int)i;
        }
        if (ci < 0) {
            link_mark(&d->link, WHY_PTP_REFUSED);
            return;
        }
        DataConn *c = &h->data[ci];
        uint8_t to_connector[NK_RELAY_PTP_CONNECT_SIZE];
        uint8_t to_acceptor[NK_RELAY_PTP_CONNECT_SIZE];
        put_ptp_note(to_connector, d->src, d->sport);
        put_ptp_note(to_acceptor, c->src, c->sport);
        if (!link_queue(&c->link, now, to_connector, sizeof to_connector, NULL, 0u)) {
            link_mark(&c->link, WHY_SLOW);
            link_mark(&d->link, WHY_FOLLOWS);
            return;
        }
        if (!link_queue(&d->link, now, to_acceptor, sizeof to_acceptor, NULL, 0u)) {
            link_mark(&d->link, WHY_SLOW);
            return;
        }
        c->state = DATA_STREAM;
        c->state_ms = now;
        c->partner = di;
        c->partner_serial = d->serial;
        d->state = DATA_STREAM;
        d->state_ms = now;
        d->partner = ci;
        d->partner_serial = c->serial;
        break;
    }
    default:
        link_mark(&d->link, WHY_BAD_PACKET);
        break;
    }
}

/* The opening packet: type, the sender's MAC and port, and for a PTP connect or accept the other
 * end's. An unknown type (4, PDP over ENet/UDP, included), a bad or group MAC, or a port of 0
 * closes the connection. */
static void data_parse_init(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    const uint8_t *in = link_next(&d->link);
    const uint32_t kind = get_u32le(in);
    memcpy(d->src, in + 4, NK_RELAY_MAC_LEN);
    d->sport = get_u16le(in + 12);
    memcpy(d->dst, in + 14, NK_RELAY_MAC_LEN);
    d->dport = get_u16le(in + 22);
    link_consume(&d->link, NK_RELAY_INIT_SIZE);
    bool ok = kind <= NK_RELAY_INIT_PTP_ACCEPT && nk_relay_mac_ok(d->src) && (d->src[0] & 1u) == 0u &&
              d->sport != 0u;
    if (ok && (kind == NK_RELAY_INIT_PTP_CONNECT || kind == NK_RELAY_INIT_PTP_ACCEPT))
        ok = nk_relay_mac_ok(d->dst) && (d->dst[0] & 1u) == 0u && d->dport != 0u;
    if (!ok) {
        link_mark(&d->link, WHY_BAD_PACKET);
        return;
    }
    if (kind == NK_RELAY_INIT_PDP || kind == NK_RELAY_INIT_PTP_LISTEN) {
        memset(d->dst, 0, sizeof d->dst);
        d->dport = 0u;
    }
    d->kind = kind;
    d->state = DATA_UNBOUND;
    d->state_ms = now;
}

/* An opened connection becomes its player's once a player logged in from the same address holds
 * its MAC. While that player is leaving and logs in again, one that is still open is the new
 * login's and waits for it. */
static void data_try_bind(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    int owner = -1;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && owner < 0; i++) {
        const Player *p = &h->players[i];
        if (p->state == LOBBY_PLAYER && !p->link.closing && p->link.addr == d->link.addr &&
            !(p->returning && !d->link.eof) && memcmp(p->mac, d->src, NK_RELAY_MAC_LEN) == 0)
            owner = (int)i;
    }
    if (owner < 0) return;
    unsigned held = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *o = &h->data[i];
        if ((int)i != di && data_bound(o) && !o->link.closing && o->owner_id == h->players[owner].id)
            held++;
    }
    if (held >= NK_LAN_HOST_MAX_DATA_PER_PLAYER) {
        link_mark(&d->link, WHY_FULL);
        return;
    }
    d->owner = owner;
    d->owner_id = h->players[owner].id;
    data_start(h, di, now);
}

/* One PDP datagram or PTP block from this pump's budget; false, taking nothing, once it has run
 * out. A frame is taken while any bytes are left, so the largest one always passes. */
static bool budget_take(NkLanHost *h, int di, size_t bytes) {
    if (h->frames_left == 0u || h->bytes_left == 0u) {
        h->data[di].link.rx_held = 1;
        if (h->budget_out_at < 0) h->budget_out_at = di;
        return false;
    }
    h->frames_left--;
    h->bytes_left = bytes < h->bytes_left ? h->bytes_left - bytes : 0u;
    return true;
}

/* PDP frames: the receiver's MAC and port, the size, the datagram. Each goes to the PDP socket of
 * a player of the same game (play_together) at that MAC and port, with the sender's MAC and port in its header.
 * No socket there, or a receiver whose queue is full, drops it, as UDP does. */
static void data_pdp(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    Link *l = &d->link;
    while (!l->closing && link_unread(l) > 0u) {
        uint8_t mac[NK_RELAY_MAC_LEN];
        uint16_t port = 0u;
        uint32_t size = 0u;
        if (link_unread(l) < NK_RELAY_PDP_HEADER_SIZE) {
            l->rx_need = NK_RELAY_PDP_HEADER_SIZE;
            return;
        }
        if (!nk_relay_parse_pdp_header(link_next(l), mac, &port, &size)) {
            link_mark(l, WHY_BAD_PACKET);
            return;
        }
        const size_t total = NK_RELAY_PDP_HEADER_SIZE + (size_t)size;
        if (link_unread(l) < total) {
            l->rx_need = total;
            return;
        }
        if (!link_rate_ok(l, now, h->lim.data_frames_per_s, h->lim.data_bytes_per_s, h->lim.flood_ms, total) ||
            !budget_take(h, di, total))
            return;
        link_rate_count(l, total);
        int ri = -1;
        if ((mac[0] & 1u) == 0u) {
            for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA && ri < 0; i++) {
                const DataConn *o = &h->data[i];
                if (o->state == DATA_PDP && !o->link.closing && o->sport == port &&
                    memcmp(o->src, mac, NK_RELAY_MAC_LEN) == 0 && play_together(h, o, d))
                    ri = (int)i;
            }
        }
        if (ri < 0) {
            h->st.pdp_no_receiver++;
        } else {
            uint8_t hdr[NK_RELAY_PDP_HEADER_SIZE];
            (void)nk_relay_pdp_header(hdr, d->src, d->sport, size);
            if (link_queue(&h->data[ri].link, now, hdr, sizeof hdr, link_next(l) + NK_RELAY_PDP_HEADER_SIZE, size))
                h->st.pdp_delivered++;
            else
                h->st.pdp_dropped_full++;
        }
        link_consume(l, total);
    }
}

/* PTP blocks: a size, then the bytes, passed to the other end as they came. A block waits while
 * the other end's queue has no room for it, and so does everything behind it: the sender's
 * stream backs up to it, as a stream does. */
static void data_stream(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    Link *l = &d->link;
    DataConn *peer = data_ref(h, d->partner, d->partner_serial);
    if (!peer) {
        /* What this end sends now has nowhere to go; it is read and dropped while it drains. */
        link_drain(l, WHY_FOLLOWS);
        link_discard(l);
        return;
    }
    while (!l->closing && link_unread(l) > 0u) {
        uint32_t size = 0u;
        if (link_unread(l) < NK_RELAY_PTP_DATA_HEADER_SIZE) {
            l->rx_need = NK_RELAY_PTP_DATA_HEADER_SIZE;
            return;
        }
        if (!nk_relay_parse_ptp_data_header(link_next(l), &size)) {
            link_mark(l, WHY_BAD_PACKET);
            return;
        }
        const size_t total = NK_RELAY_PTP_DATA_HEADER_SIZE + (size_t)size;
        if (link_unread(l) < total) {
            l->rx_need = total;
            return;
        }
        if (!link_room(&peer->link, total) ||
            !link_rate_ok(l, now, h->lim.data_frames_per_s, h->lim.data_bytes_per_s, h->lim.flood_ms, total) ||
            !budget_take(h, di, total))
            return;
        link_rate_count(l, total);
        if (!link_queue(&peer->link, now, link_next(l), total, NULL, 0u)) return;
#ifdef NK_LAN_HOST_TEST_HOOKS
        h->ptp_bytes_queued += total;
#endif
        link_consume(l, total);
    }
}

static void data_process(NkLanHost *h, int di, uint64_t now) {
    DataConn *d = &h->data[di];
    if (d->link.closing) return;
    d->link.rx_need = 0u;
    d->link.rx_held = 0;
    if (d->state == DATA_WAIT_INIT) {
        if (link_unread(&d->link) < NK_RELAY_INIT_SIZE) {
            d->link.rx_need = NK_RELAY_INIT_SIZE;
            return;
        }
        data_parse_init(h, di, now);
    }
    if (d->link.closing) return;
    if (d->state == DATA_UNBOUND) data_try_bind(h, di, now);
    if (d->link.closing) return;
    switch (d->state) {
    case DATA_PDP: data_pdp(h, di, now); break;
    case DATA_EARLY_CONNECT:
    case DATA_LISTEN:
    case DATA_CONNECT_WAIT:
        /* Nothing comes from a listener or a connect before its accept. */
        if (link_unread(&d->link) > 0u) link_mark(&d->link, WHY_WRONG_STATE);
        else if (d->state == DATA_EARLY_CONNECT && !d->link.eof) data_start(h, di, now);
        break;
    case DATA_STREAM: data_stream(h, di, now); break;
    default: break;
    }
}

/* A player asks to leave its room. What it sent before that still belongs to the room: its datagrams
 * that have arrived are relayed while it is a member, and sent on before the members hear of the leave.
 * All of them: more may wait than one read of the receive buffer takes, so each connection is read until
 * nothing more comes or the pump's budget or its own rate holds it. A socket it opened since the last
 * pump is not bound yet, so those of its address get their turn too. */
static void data_before_leave(NkLanHost *h, int pi, uint64_t now) {
    const Player *p = &h->players[pi];
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        DataConn *d = &h->data[i];
        const bool waits = (d->state == DATA_WAIT_INIT || d->state == DATA_UNBOUND) && d->link.addr == p->link.addr;
        if (d->link.closing || !(waits || (d->state == DATA_PDP && d->owner_id == p->id))) continue;
        do {
            link_read(h, &d->link, now);
            data_process(h, (int)i, now);
        } while (d->link.rx_got && !d->link.rx_held && !d->link.closing && d->state == DATA_PDP &&
                 d->owner_id == p->id);
    }
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++)
        if (h->data[i].state != DATA_FREE) link_flush(&h->data[i].link, now);
}

/* ---- accepting ----------------------------------------------------------------------------- */

static unsigned lobby_from(const NkLanHost *h, uint32_t addr) {
    unsigned n = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++)
        if (h->players[i].state != LOBBY_FREE && h->players[i].link.addr == addr) n++;
    return n;
}

static unsigned unbound_from(const NkLanHost *h, uint32_t addr) {
    unsigned n = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *d = &h->data[i];
        if ((d->state == DATA_WAIT_INIT || d->state == DATA_UNBOUND) && d->link.addr == addr) n++;
    }
    return n;
}

/* Takes one waiting connection from a listener, judges its source, and returns it with its
 * address, or HOST_BAD_SOCK when none waits. A source that is not local is closed here, before
 * any byte is read. */
static HostSock accept_one(NkLanHost *h, HostSock lfd, const char *what, uint32_t *addr_out,
                           uint16_t *port_out, bool *again) {
    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof sa;
    memset(&sa, 0, sizeof sa);
    *again = false;
    if (nk_offline()) return HOST_BAD_SOCK;
    HostSock fd = accept(lfd, (struct sockaddr *)&sa, &len);
    if (fd == HOST_BAD_SOCK) return HOST_BAD_SOCK;
    *again = true;
    uint32_t addr = sa.sin_family == AF_INET ? (uint32_t)ntohl(sa.sin_addr.s_addr) : 0u;
    const uint16_t port = (uint16_t)ntohs(sa.sin_port);
#ifdef NK_LAN_HOST_TEST_HOOKS
    if (s_addr_hook) addr = s_addr_hook(addr, port, s_addr_hook_ctx);
#endif
    if (sa.sin_family != AF_INET || !nk_relay_lan_peer_ok(h->served, h->prefix, addr)) {
        note_why(h, WHY_NOT_LOCAL, what, addr, port);
        host_close_sock(fd);
        return HOST_BAD_SOCK;
    }
    if (!host_sock_setup(fd)) {
        host_close_sock(fd);
        return HOST_BAD_SOCK;
    }
    int nodelay = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&nodelay, sizeof(nodelay));
    *addr_out = addr;
    *port_out = port;
    return fd;
}

static void accept_lobby(NkLanHost *h, uint64_t now) {
    for (unsigned n = 0u; n < LAN_HOST_ACCEPTS_PER_PUMP; n++) {
        uint32_t addr = 0u;
        uint16_t port = 0u;
        bool again = false;
        HostSock fd = accept_one(h, h->lobby_fd, "lobby connection", &addr, &port, &again);
        if (fd == HOST_BAD_SOCK) {
            if (!again) return;
            continue;
        }
        int slot = -1;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY && slot < 0; i++)
            if (h->players[i].state == LOBBY_FREE) slot = (int)i;
        if (slot < 0 || lobby_from(h, addr) >= NK_LAN_HOST_MAX_LOBBY_PER_ADDR) {
            note_why(h, WHY_FULL, "lobby connection", addr, port);
            host_close_sock(fd);
            continue;
        }
        Player *p = &h->players[slot];
        memset(p, 0, sizeof *p);
        link_init(&p->link, fd, addr, port, now, p->rx_store, sizeof p->rx_store, NK_LAN_HOST_LOBBY_TX_CAP);
        p->state = LOBBY_WAIT_LOGIN;
        p->group = -1;
    }
}

/* The connections of one address that are nobody's yet get their turn: one whose opening packet has
 * arrived since, for a player who is logged in, becomes that player's and no longer counts as waiting. */
static void data_serve_waiting(NkLanHost *h, uint32_t addr, uint64_t now) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        DataConn *d = &h->data[i];
        if ((d->state != DATA_WAIT_INIT && d->state != DATA_UNBOUND) || d->link.addr != addr || d->link.closing)
            continue;
        link_read(h, &d->link, now);
        data_process(h, (int)i, now);
    }
}

/* Runs after the lobby was read, so a login of this pump is known. Each connection is read as it is
 * accepted: when its opening packet is there and names a logged-in player of its address, it is that
 * player's at once. So the limit on connections that are nobody's yet counts only those that still
 * wait, and a player's own burst (every socket of a game opened in one frame, or while the hosting
 * game stood still) is served up to NK_LAN_HOST_MAX_DATA_PER_PLAYER. */
static void accept_data(NkLanHost *h, uint64_t now) {
    for (unsigned n = 0u; n < LAN_HOST_ACCEPTS_PER_PUMP; n++) {
        uint32_t addr = 0u;
        uint16_t port = 0u;
        bool again = false;
        HostSock fd = accept_one(h, h->data_fd, "data connection", &addr, &port, &again);
        if (fd == HOST_BAD_SOCK) {
            if (!again) return;
            continue;
        }
        int slot = -1;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA && slot < 0; i++)
            if (h->data[i].state == DATA_FREE) slot = (int)i;
        uint8_t *rx = NULL;
        if (slot >= 0 && unbound_from(h, addr) >= NK_LAN_HOST_MAX_UNBOUND_PER_ADDR) data_serve_waiting(h, addr, now);
        if (slot >= 0 && unbound_from(h, addr) < NK_LAN_HOST_MAX_UNBOUND_PER_ADDR)
            rx = malloc(LAN_HOST_DATA_RX);
        if (!rx) {
            note_why(h, WHY_FULL, "data connection", addr, port);
            host_close_sock(fd);
            continue;
        }
        DataConn *d = &h->data[slot];
        memset(d, 0, sizeof *d);
        link_init(&d->link, fd, addr, port, now, rx, LAN_HOST_DATA_RX, NK_LAN_HOST_DATA_TX_CAP);
        d->state = DATA_WAIT_INIT;
        d->serial = ++h->next_serial;
        d->state_ms = now;
        d->owner = -1;
        d->partner = -1;
        link_read(h, &d->link, now);
        data_process(h, slot, now);
    }
}

/* ---- timeouts and closing ------------------------------------------------------------------ */

static void check_times(NkLanHost *h, uint64_t now) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        Player *p = &h->players[i];
        if (p->state == LOBBY_FREE || p->link.closing) continue;
        if (p->state == LOBBY_WAIT_LOGIN && now - p->link.opened_ms >= h->lim.handshake_ms)
            link_mark(&p->link, WHY_HANDSHAKE);
        else if (p->state == LOBBY_PLAYER && now - p->link.last_rx_ms >= h->lim.idle_ms)
            link_mark(&p->link, WHY_IDLE);
        else if (p->link.tx_len > 0u && now - p->link.stall_ms >= h->lim.slow_ms)
            link_mark(&p->link, WHY_SLOW);
    }
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        DataConn *d = &h->data[i];
        if (d->state == DATA_FREE || d->link.closing) continue;
        if (d->state == DATA_WAIT_INIT && now - d->link.opened_ms >= h->lim.handshake_ms)
            link_mark(&d->link, WHY_HANDSHAKE);
        else if (d->state == DATA_UNBOUND && now - d->state_ms >= h->lim.handshake_ms)
            link_mark(&d->link, WHY_HANDSHAKE);
        else if (d->state == DATA_CONNECT_WAIT && now - d->state_ms >= h->lim.ptp_accept_ms)
            link_mark(&d->link, WHY_PTP_UNANSWERED);
        else if (d->link.tx_len > 0u && now - d->link.stall_ms >= h->lim.slow_ms)
            link_mark(&d->link, WHY_SLOW);
        else if (data_bound(d) && !data_owner(h, d))
            link_mark(&d->link, WHY_FOLLOWS);
    }
}

/* A player whose lobby connection has ended leaves once its data connections have ended too, or
 * after LAN_HOST_LEAVE_MS: what it sent last on them ("I'm leaving") still reaches the others, and
 * before they hear that it left. */
static void finish_leaving(NkLanHost *h, uint64_t now) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        Player *p = &h->players[i];
        if (p->state != LOBBY_PLAYER || p->link.closing || !p->link.eof) continue;
        if (!p->leaving) {
            p->leaving = 1;
            p->left_ms = now;
        }
        bool open = false;
        for (unsigned k = 0u; k < NK_LAN_HOST_MAX_DATA && !open; k++) {
            const DataConn *d = &h->data[k];
            open = data_bound(d) && !d->link.closing && d->owner_id == p->id;
        }
        if (!open || now - p->left_ms >= LAN_HOST_LEAVE_MS) link_mark(&p->link, WHY_PEER_CLOSED);
    }
}

/* Closes what is marked, and what follows from it: a player's leaving tells its group and ends its
 * data connections; a stream's end drains the other end, which then closes; a listener's end
 * refuses the connects that wait on it. Repeats until nothing more is marked. */
static void sweep(NkLanHost *h, uint64_t now) {
    bool again = true;
    while (again) {
        again = false;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
            Player *p = &h->players[i];
            if (p->state == LOBBY_FREE || !p->link.closing) continue;
            const int why = p->link.closing - 1;
            note_why(h, why, p->state == LOBBY_PLAYER ? "player" : "lobby connection", p->link.addr,
                     p->link.port);
            if (p->state == LOBBY_PLAYER) {
                host_leave(h, (int)i, now);
                for (unsigned k = 0u; k < NK_LAN_HOST_MAX_DATA; k++) {
                    DataConn *d = &h->data[k];
                    if (data_bound(d) && d->owner_id == p->id) link_mark(&d->link, WHY_FOLLOWS);
                }
            }
            link_end(h, &p->link, why, now, false);
            memset(p, 0, sizeof *p);
            p->group = -1;
            again = true;
        }
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
            DataConn *d = &h->data[i];
            if (d->state == DATA_FREE || !d->link.closing) continue;
            const int why = d->link.closing - 1;
            note_why(h, why, "data connection", d->link.addr, d->link.port);
            if (d->state == DATA_STREAM) {
                DataConn *peer = data_ref(h, d->partner, d->partner_serial);
                if (peer) link_drain(&peer->link, WHY_FOLLOWS);
            } else if (d->state == DATA_LISTEN) {
                for (unsigned k = 0u; k < NK_LAN_HOST_MAX_DATA; k++) {
                    DataConn *c = &h->data[k];
                    if (c->state == DATA_CONNECT_WAIT && c->partner == (int)i &&
                        c->partner_serial == d->serial)
                        link_mark(&c->link, WHY_PTP_REFUSED);
                }
            }
            link_end(h, &d->link, why, now, true);
            memset(d, 0, sizeof *d);
            d->owner = -1;
            d->partner = -1;
            again = true;
        }
    }
}

/* ---- the host ------------------------------------------------------------------------------ */

/* On failure the system's error is in *sys_err; it stays as it was when Go offline refused the socket. */
static HostSock open_listener(uint32_t addr, uint16_t port, int *sys_err) {
    if (nk_offline()) return HOST_BAD_SOCK;
    HostSock fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (fd == HOST_BAD_SOCK) {
        *sys_err = host_sock_err();
        return HOST_BAD_SOCK;
    }
    s_listeners_opened++;
    host_listen_opts(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof sa);
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(addr);
    sa.sin_port = htons(port);
    /* The backlog holds a burst (every player's sockets opening at once while the host's caller
     * is busy); the bounds above decide what stays. */
    if (bind(fd, (struct sockaddr *)&sa, (socklen_t)sizeof sa) != 0 || listen(fd, 128) != 0 ||
        !host_sock_setup(fd)) {
        *sys_err = host_sock_err();
        host_close_sock(fd);
        return HOST_BAD_SOCK;
    }
    return fd;
}

static uint16_t bound_port(HostSock fd) {
    struct sockaddr_in sa;
    socklen_t len = (socklen_t)sizeof sa;
    memset(&sa, 0, sizeof sa);
    if (getsockname(fd, (struct sockaddr *)&sa, &len) != 0) return 0u;
    return (uint16_t)ntohs(sa.sin_port);
}

static void set_err(char *err, size_t cap, const char *fmt, ...) {
    if (!err || cap == 0u) return;
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(err, cap, fmt, ap);
    va_end(ap);
}

NkLanHost *nk_lan_host_start(const NkLanHostConfig *cfg, char *err, size_t err_cap) {
    set_err(err, err_cap, "%s", "");
    uint32_t addr = 0u;
    const char *why = NULL;
    if (nk_offline()) {
        set_err(err, err_cap, "%s", "Go offline is on");
        return NULL;
    }
    if (!cfg || !nk_relay_parse_ipv4(cfg->address, &addr)) {
        set_err(err, err_cap, "%s", "the address to host on is not an IPv4 address such as 192.168.1.20");
        return NULL;
    }
    if (!nk_relay_lan_address_ok(addr, cfg->prefix_len, &why)) {
        set_err(err, err_cap, "cannot host on %s: %s", cfg->address, why);
        return NULL;
    }
    if (cfg->any_port_for_test && !ip_loopback(addr)) {
        set_err(err, err_cap, "%s", "a system-picked port is for tests on 127.0.0.1 only");
        return NULL;
    }
    const uint16_t lobby_port = cfg->lobby_port ? cfg->lobby_port : (uint16_t)NK_RELAY_LOBBY_PORT;
    const uint16_t data_port = cfg->data_port ? cfg->data_port : (uint16_t)NK_RELAY_DATA_PORT;
    if (!cfg->any_port_for_test && lobby_port == data_port) {
        set_err(err, err_cap, "%s", "the lobby and data ports must differ");
        return NULL;
    }
    NkLanHost *h = calloc(1, sizeof *h);
    if (!h) {
        set_err(err, err_cap, "%s", "out of memory");
        return NULL;
    }
    h->lobby_fd = h->data_fd = HOST_BAD_SOCK;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        h->players[i].link.fd = HOST_BAD_SOCK;
        h->players[i].group = -1;
    }
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        h->data[i].link.fd = HOST_BAD_SOCK;
        h->data[i].owner = -1;
        h->data[i].partner = -1;
    }
    h->served = addr;
    h->prefix = ip_loopback(addr) ? 8u : cfg->prefix_len;
    h->lim = cfg->limits;
    if (!h->lim.handshake_ms) h->lim.handshake_ms = 5000u;
    if (!h->lim.idle_ms) h->lim.idle_ms = 20000u;
    if (!h->lim.slow_ms) h->lim.slow_ms = 30000u;
    if (!h->lim.flood_ms) h->lim.flood_ms = 60000u;
    if (!h->lim.ptp_accept_ms) h->lim.ptp_accept_ms = 10000u;
    if (!h->lim.lobby_packets_per_s) h->lim.lobby_packets_per_s = 256u;
    if (!h->lim.data_frames_per_s) h->lim.data_frames_per_s = 4096u;
    if (!h->lim.data_bytes_per_s) h->lim.data_bytes_per_s = 8u * 1024u * 1024u;
    h->log = cfg->log;
    h->log_ctx = cfg->log_ctx;
    h->next_id = 1u;
    if (!host_net_ref()) {
        free(h);
        set_err(err, err_cap, "%s", "the system's network library did not start");
        return NULL;
    }
    h->net_ref = 1;
    int sys_err = 0;
    h->lobby_fd = open_listener(addr, cfg->any_port_for_test ? 0u : lobby_port, &sys_err);
    if (h->lobby_fd != HOST_BAD_SOCK)
        h->data_fd = open_listener(addr, cfg->any_port_for_test ? 0u : data_port, &sys_err);
    if (h->lobby_fd == HOST_BAD_SOCK || h->data_fd == HOST_BAD_SOCK) {
        const unsigned port = h->lobby_fd == HOST_BAD_SOCK ? lobby_port : data_port;
        if (nk_offline()) /* it came on after the check above: no system error to name */
            set_err(err, err_cap, "%s", "Go offline is on");
        else if (sys_err == HOST_ERR_ADDR_NOT_HERE)
            set_err(err, err_cap, "cannot listen on %s: this device does not have that address now",
                    cfg->address);
        else if (sys_err == HOST_ERR_ADDR_IN_USE)
            set_err(err, err_cap, "cannot listen on %s port %u: another program may be using it",
                    cfg->address, port);
        else
            set_err(err, err_cap, "cannot listen on %s port %u: the system refused it (error %d)",
                    cfg->address, port, sys_err);
        nk_lan_host_stop(h);
        return NULL;
    }
    h->lobby_port = bound_port(h->lobby_fd);
    h->data_port = bound_port(h->data_fd);
    h->last_real_ms = host_now_ms();
    h->clock_ms = 0u;
    host_log(h, "Local play host: serving on %s, lobby port %u, data port %u", cfg->address,
             (unsigned)h->lobby_port, (unsigned)h->data_port);
    return h;
}

/* A PTP stream still moves: it delivered bytes in the last pump, or holds a whole block that waits for
 * room at the other end. */
static bool stream_moves(const NkLanHost *h) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *d = &h->data[i];
        if (d->state == DATA_STREAM && !d->link.closing && !d->link.drain &&
            (d->link.rx_got || !stream_input_done(&d->link)))
            return true;
    }
    return false;
}

/* How long relaying goes on without a stream that moves. Only a room with an open PTP stream waits for
 * the network: a stream whose sender has closed has nothing more to come. */
static uint64_t settle_ms(const NkLanHost *h) {
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        const DataConn *d = &h->data[i];
        if (d->state == DATA_STREAM && !d->link.closing && !d->link.drain && !d->link.eof)
            return LAN_HOST_SETTLE_STREAM_MS;
    }
    return LAN_HOST_SETTLE_MS;
}

#ifdef NK_LAN_HOST_TEST_HOOKS
static NkLanHostStopForTest s_last_stop_for_test;
#endif

/* The end of hosting (#5894): what the players have sent is relayed, then every connection ends as
 * Ending says, within LAN_HOST_STOP_MS for all of them together. */
static void finish_all(NkLanHost *h) {
    NkLanHostStats held;
#ifdef NK_LAN_HOST_TEST_HOOKS
    memset(&s_last_stop_for_test, 0, sizeof s_last_stop_for_test);
#endif
    if (nk_offline()) return;   /* Go offline (#4959): nothing more is sent, the last words included */
    nk_lan_host_stats(h, &held);
    if (held.lobby_conns == 0u && held.data_conns == 0u && endings_step(h, h->clock_ms) == 0u) return;
    const uint64_t begin = host_now_ms();
    uint64_t spent = 0u, moved = 0u; /* since `begin`: now, and when a stream last moved */
    bool more = true;
    for (unsigned n = 0u; more && n < LAN_HOST_STOP_RELAY_MS && spent < LAN_HOST_STOP_RELAY_MS; n++) {
        nk_lan_host_pump(h);
        if (stream_moves(h)) moved = spent;
        more = spent - moved < settle_ms(h) || h->budget_out_at >= 0;
        for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) more = more || h->players[i].leaving;
        if (more) host_sleep_1ms();
        spent = host_now_ms() - begin;
    }
    host_close_sock(h->lobby_fd);
    host_close_sock(h->data_fd);
    h->lobby_fd = h->data_fd = HOST_BAD_SOCK;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++)
        if (h->players[i].state == LOBBY_PLAYER) link_mark(&h->players[i].link, WHY_FOLLOWS);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++)
        if (data_bound(&h->data[i])) link_mark(&h->data[i].link, WHY_FOLLOWS);
    sweep(h, h->clock_ms);
    unsigned end_left = LAN_HOST_ENDINGS + 1u;
    unsigned end_sleeps = 0u;
    for (; (end_left = endings_step(h, h->clock_ms)) > 0u && end_sleeps < LAN_HOST_STOP_MS &&
           spent < LAN_HOST_STOP_MS; end_sleeps++) {
        host_sleep_1ms();
        spent = host_now_ms() - begin;
    }
#ifdef NK_LAN_HOST_TEST_HOOKS
    s_last_stop_for_test.end_checked = end_left <= LAN_HOST_ENDINGS;
    s_last_stop_for_test.relay_at_limit = more;
    s_last_stop_for_test.end_left = end_left;
    s_last_stop_for_test.end_sleeps = end_sleeps;
    s_last_stop_for_test.spent_ms = spent;
    s_last_stop_for_test.end_limit_ms = LAN_HOST_STOP_MS;
#else
    (void)end_left;
#endif
}

void nk_lan_host_stop(NkLanHost *h) {
    if (!h) return;
    finish_all(h);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++)
        if (h->players[i].state != LOBBY_FREE) link_free(&h->players[i].link, false);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++)
        if (h->data[i].state != DATA_FREE) link_free(&h->data[i].link, true);
    for (unsigned i = 0u; i < LAN_HOST_ENDINGS; i++)
        if (h->endings[i].used) ending_free(&h->endings[i]);
    host_close_sock(h->lobby_fd);
    host_close_sock(h->data_fd);
    if (h->net_ref) host_net_unref();
    host_log(h, "%s", "Local play host: stopped");
    free(h);
}

void nk_lan_host_pump(NkLanHost *h) {
    if (!h || nk_offline()) return;   /* Go offline (#4959): nothing is relayed; nk_lan_host_stop follows */
    uint64_t real = host_now_ms();
#ifdef NK_LAN_HOST_TEST_HOOKS
    real += h->paused_ms;
#endif
    uint64_t step = real >= h->last_real_ms ? real - h->last_real_ms : 0u;
    if (step > LAN_HOST_CLOCK_STEP_MS) step = LAN_HOST_CLOCK_STEP_MS;
    h->last_real_ms = real;
    h->clock_ms += step;
    const uint64_t now = h->clock_ms;
    /* The pump's budget of relayed frames, across every data connection (#5062). Both passes
     * start at the slot where the last budget ran out, so the work left there goes on first and
     * every connection gets its turn. */
    h->frames_left = NK_LAN_HOST_FRAMES_PER_PUMP;
    h->bytes_left = NK_LAN_HOST_BYTES_PER_PUMP;
    h->budget_out_at = -1;
    const unsigned first = h->data_first;

    accept_lobby(h, now);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        Player *p = &h->players[i];
        if (p->state == LOBBY_FREE) continue;
        link_read(h, &p->link, now);
        lobby_process(h, (int)i, now, true);
        if (p->link.eof && p->state != LOBBY_PLAYER) link_mark(&p->link, WHY_PEER_CLOSED);
    }
    /* Bind pending sockets after login, before a leave drains the sender's final datagrams. */
    accept_data(h, now);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; ++i) {
        Player *p = &h->players[i];
        if (p->state == LOBBY_PLAYER && link_unread(&p->link) &&
            *link_next(&p->link) == NK_LOBBY_DISCONNECT)
            lobby_process(h, (int)i, now, false);
    }
    for (unsigned n = 0u; n < NK_LAN_HOST_MAX_DATA; n++) {
        const unsigned i = (first + n) % NK_LAN_HOST_MAX_DATA;
        DataConn *d = &h->data[i];
        if (d->state == DATA_FREE) continue;
        link_read(h, &d->link, now);
        data_process(h, (int)i, now);
    }
    /* A second pass lets a block or connect that waited on a stream partner or a login go on. */
    for (unsigned n = 0u; n < NK_LAN_HOST_MAX_DATA; n++) {
        const unsigned i = (first + n) % NK_LAN_HOST_MAX_DATA;
        DataConn *d = &h->data[i];
        if (d->state != DATA_FREE) data_process(h, (int)i, now);
        /* End an EOF stream after relaying its complete blocks. A block waiting on the
         * budget, the rate or its partner's queue must still be relayed. */
        if (d->state != DATA_FREE && d->link.eof && !d->link.closing && !d->link.rx_held &&
            (d->state != DATA_STREAM || stream_input_done(&d->link) ||
             !data_ref(h, d->partner, d->partner_serial)))
            link_mark(&d->link, WHY_PEER_CLOSED);
    }
    if (h->budget_out_at >= 0) h->data_first = (unsigned)h->budget_out_at;
    h->frames_last_pump = NK_LAN_HOST_FRAMES_PER_PUMP - h->frames_left;
    finish_leaving(h, now);
    check_times(h, now);
    sweep(h, now);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++)
        if (h->players[i].state != LOBBY_FREE) link_flush(&h->players[i].link, now);
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        Link *l = &h->data[i].link;
        if (h->data[i].state == DATA_FREE) continue;
        link_flush(l, now);
        if (l->drain && l->tx_len == 0u) link_mark(l, l->drain - 1);
    }
    sweep(h, now);
    (void)endings_step(h, now);
}

#ifdef NK_LAN_HOST_TEST_HOOKS
void nk_lan_host_work_for_test(const NkLanHost *h, NkLanHostWorkForTest *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!h) return;
    out->rx_bytes_moved = h->rx_moved;
    out->ptp_bytes_queued = h->ptp_bytes_queued;
    out->frames_last_pump = h->frames_last_pump;
    out->clock_ms = h->clock_ms;
    out->limits = h->lim;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++) {
        out->data_tx_waiting += h->data[i].link.tx_len;
        if (data_bound(&h->data[i])) out->data_bound++;
    }
}

/* An accepted connection takes the listener's buffer size, and one set by hand no longer grows. */
bool nk_lan_host_fix_send_buffers_for_test(NkLanHost *h, int bytes) {
    return h &&
           setsockopt(h->lobby_fd, SOL_SOCKET, SO_SNDBUF, (const char *)&bytes, sizeof bytes) == 0 &&
           setsockopt(h->data_fd, SOL_SOCKET, SO_SNDBUF, (const char *)&bytes, sizeof bytes) == 0;
}

bool nk_lan_host_stream_input_done_for_test(size_t buffered, size_t needed) {
    const Link l = {.rx_off = 8u, .rx_len = 8u + buffered, .rx_need = needed};
    return stream_input_done(&l);
}

void nk_lan_host_pause_for_test(NkLanHost *h, uint32_t ms) {
    if (h) h->paused_ms += ms;
}

void nk_lan_host_last_stop_for_test(NkLanHostStopForTest *out) {
    if (out) *out = s_last_stop_for_test;
}
#endif

uint16_t nk_lan_host_lobby_port(const NkLanHost *h) { return h ? h->lobby_port : 0u; }
uint16_t nk_lan_host_data_port(const NkLanHost *h) { return h ? h->data_port : 0u; }

void nk_lan_host_stats(const NkLanHost *h, NkLanHostStats *out) {
    if (!out) return;
    memset(out, 0, sizeof *out);
    if (!h) return;
    *out = h->st;
    out->players = out->lobby_conns = out->data_conns = out->groups = 0u;
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_LOBBY; i++) {
        if (h->players[i].state != LOBBY_FREE) out->lobby_conns++;
        if (h->players[i].state == LOBBY_PLAYER) out->players++;
        if (h->groups[i].used) out->groups++;
    }
    for (unsigned i = 0u; i < NK_LAN_HOST_MAX_DATA; i++)
        if (h->data[i].state != DATA_FREE) out->data_conns++;
}
