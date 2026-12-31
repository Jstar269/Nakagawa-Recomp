/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_ADHOC_LAN_HOST_H
#define NK_ADHOC_LAN_HOST_H

/* Local play's LAN host (#4085): one player's device serves the ad hoc lobby and the data relay
 * on its own network, so consoles on one home network play with no server on the internet.
 *
 * It speaks the protocol the relay client (nk_adhoc_relay_client.c) already speaks, the wire
 * format of nk_adhoc_relay.h: the lobby on one TCP port (27312 by default) and the data relay on
 * another (27313). The host joins its own server through that same client, at the address it
 * serves on, and the other players type that address.
 *
 * Opt-in and Experimental (docs/ONLINE_FEATURES.md, "Local play"). The TCP listeners live from
 * nk_lan_host_start to nk_lan_host_stop. The card controls UDP separately.
 *
 * Every byte a peer sends is treated as hostile:
 *   - the listeners bind only the IPv4 address the caller names, which must be a loopback,
 *     private (10/8, 172.16/12, 192.168/16) or link-local (169.254/16) address; never every
 *     interface, never a public address;
 *   - a connection is closed before any byte is read unless its source is a loopback address, or
 *     a private or link-local address inside the served address's subnet (nk_relay_lan_peer_ok);
 *   - connections, groups, buffers and per-second packet and byte rates are bounded; a peer that
 *     goes over a bound is disconnected, and its slot is freed;
 *   - each connection has a state machine; a packet with an unknown opcode or type, a length over
 *     the protocol's limit, or a packet that is valid but wrong for the state closes that
 *     connection and is logged once by name;
 *   - a lobby connection that does not log in, a logged-in one that falls silent, a data
 *     connection that does not finish its opening packet or belong to a logged-in player, a PTP
 *     connect nobody accepts, and a peer that does not read what it is sent, all time out;
 *   - the host never connects out, opens no file, and takes no address, port or path from a
 *     packet: the only addresses it uses are its own and those of the peers it accepted.
 * A room is the game's ID and the group name the game chose. Two players in one whose games cannot
 * play together (nk_room_tag_compare, nk_adhoc_relay.h; #4952) are not shown to each other: the member
 * hears nothing, and the joiner's own client hides the member and says why. A PSP, PPSSPP or an older
 * Nakagawa sends no tag and is seen by everybody. The host does not know who plays only with
 * matching tags ("Play with PSP and PPSSPP players" off); that player's own client sees to it.
 * Datagrams and PTP connects pass only between players who are in the same room now: one who has left,
 * or moved to another room, neither reaches its members nor is reached by them. What it sent before
 * the host read its leave is still relayed, a PTP stream that is open stays open, and two players who
 * are in no room pass data as before.
 * Identity is a claim, not authentication: a data connection belongs to the logged-in player whose
 * source address and MAC it names, a duplicate MAC (its first byte aside) is refused at login, and
 * nicknames with a control character are refused. Traffic is plain TCP: anyone on the same network
 * can read it.
 *
 * The host is single-threaded: one thread calls every function of one host. nk_lan_host_pump does
 * a bounded amount of non-blocking work and returns (NK_LAN_HOST_FRAMES_PER_PUMP below, and a
 * receive buffer is read through an offset rather than shifted per packet, #5062); call it often
 * (every few milliseconds). */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nk_adhoc_relay.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bounds. Lobby connections count players and connections that have not logged in yet. */
#define NK_LAN_HOST_MAX_LOBBY 16u          /* lobby connections in all */
#define NK_LAN_HOST_MAX_LOBBY_PER_ADDR 8u  /* lobby connections from one source address */
#define NK_LAN_HOST_MAX_DATA 128u          /* data relay connections in all */
#define NK_LAN_HOST_MAX_DATA_PER_PLAYER 40u /* data connections one player may hold */
/* Data connections from one address that are not yet a player's: no opening packet so far, or one for
 * a MAC nobody at that address is logged in with. A connection that names a logged-in player is that
 * player's as soon as its opening packet is read, also during the accept, so a player's own burst of
 * sockets does not meet this limit. */
#define NK_LAN_HOST_MAX_UNBOUND_PER_ADDR 8u
#define NK_LAN_HOST_MAX_PTP_PENDING 16u    /* PTP connects waiting on one listener */
#define NK_LAN_HOST_MAX_PTP_EARLY 8u       /* PTP connects of one player waiting for a listener */
/* How long a PTP connect waits for the other game to listen before it is refused (#5895). A choice,
 * not a measurement: how long a PSP tries is not known. */
#define NK_LAN_HOST_PTP_EARLY_MS 300u
#define NK_LAN_HOST_LOBBY_TX_CAP (16u * 1024u)  /* bytes queued to one lobby connection */
#define NK_LAN_HOST_DATA_TX_CAP (128u * 1024u)  /* bytes queued to one data connection */
/* What one nk_lan_host_pump relays, across every data connection: PDP datagrams and PTP blocks,
 * and their bytes (a frame is taken while any of the bytes are left, so the largest always
 * passes). What is over waits, in order, for the next pump. */
#define NK_LAN_HOST_FRAMES_PER_PUMP 1024u
#define NK_LAN_HOST_BYTES_PER_PUMP (1024u * 1024u)

/* Timeouts and rates; a zero field takes the default in brackets. */
typedef struct NkLanHostLimits {
    uint32_t handshake_ms;      /* [5000] LOGIN, a data connection's opening packet, and its
                                 * owner's login must arrive within this */
    uint32_t idle_ms;           /* [20000] a logged-in player silent this long is logged out. The
                                 * client sends a PING every 5 s, so one that stops for up to 15 s
                                 * stays, as the Local play card says */
    uint32_t slow_ms;           /* [30000] a peer that reads none of the bytes queued to it for
                                 * this long is disconnected. A paused player still answers but
                                 * reads little (#5661): it stays in the room, and when others keep
                                 * sending it a lot, its data connections end after this time. A
                                 * PDP socket opens again by itself, a PTP stream does not */
    uint32_t ptp_accept_ms;     /* [10000] a PTP connect not accepted in this time is refused */
    uint32_t flood_ms;          /* [60000] what is over a rate below waits, unread, for the next
                                 * second; a connection over it in every second for this long is
                                 * closed */
    uint32_t lobby_packets_per_s; /* [256] */
    uint32_t data_frames_per_s;   /* [4096] PDP datagrams or PTP blocks, per connection */
    uint32_t data_bytes_per_s;    /* [8 MiB] per connection */
} NkLanHostLimits;

typedef void (*NkLanHostLogFn)(void *ctx, const char *line);

typedef struct NkLanHostConfig {
    const char *address;   /* the IPv4 address to serve on, dotted decimal: the one the user chose */
    unsigned prefix_len;   /* that interface's subnet prefix, 8 to 32 (ignored for loopback) */
    uint16_t lobby_port;   /* 0 -> NK_RELAY_LOBBY_PORT (27312) */
    uint16_t data_port;    /* 0 -> NK_RELAY_DATA_PORT (27313) */
    bool any_port_for_test; /* tests: let the system pick both ports (127.0.0.1 only) */
    NkLanHostLimits limits;
    NkLanHostLogFn log;    /* optional; one line per event worth a log, no newline */
    void *log_ctx;
} NkLanHostConfig;

typedef struct NkLanHostStats {
    unsigned players;      /* logged-in lobby connections */
    unsigned lobby_conns;
    unsigned data_conns;
    unsigned groups;
    /* Counts since start. */
    uint32_t refused_not_local;   /* a source outside loopback or the served subnet */
    uint32_t refused_full;        /* a connection over a bound on connections */
    uint32_t closed_bad_packet;   /* an unknown opcode or type, or a length over the limit */
    uint32_t closed_wrong_state;  /* a packet the connection's state does not take */
    uint32_t closed_bad_login;    /* a LOGIN with a bad product code, MAC or nickname, or a MAC
                                   * already logged in */
    uint32_t closed_flood;        /* over a packet, frame or byte rate for flood_ms */
    uint32_t closed_slow;         /* did not read what it was sent */
    uint32_t closed_handshake;    /* did not log in, open or bind in time */
    uint32_t closed_idle;         /* a logged-in player fell silent */
    uint32_t joins_hidden;        /* a joiner and a member whose games have different builds */
    uint32_t pdp_delivered;
    uint32_t pdp_no_receiver;     /* no socket of the same game at that MAC and port */
    uint32_t pdp_dropped_full;    /* the receiver's queue was full: dropped, as UDP does */
    uint32_t ptp_refused;         /* no listener, a full backlog, or no matching connect */
    uint32_t ptp_unanswered;      /* a connect nobody accepted in time */
} NkLanHostStats;

typedef struct NkLanHost NkLanHost;

/* The address rules (nk_relay_parse_ipv4, nk_relay_parse_ipv4_prefix, nk_relay_lan_address_ok,
 * nk_relay_lan_peer_ok) are in nk_adhoc_relay.h, which the player also links. */

/* Starts serving. Returns NULL, with a reason in err (if not NULL), when the configuration is
 * refused (no socket is opened then) or a port cannot be bound. */
NkLanHost *nk_lan_host_start(const NkLanHostConfig *cfg, char *err, size_t err_cap);
/* Relays what the players have sent, sends what is queued, closes every connection and both
 * listeners, then frees the host (#5894). It returns at once when nobody is connected, and waits at
 * most about 250 ms in all for the others to close. NULL is ignored. */
void nk_lan_host_stop(NkLanHost *host);
/* Accepts, reads, relays, times out and writes, without blocking. */
void nk_lan_host_pump(NkLanHost *host);

uint16_t nk_lan_host_lobby_port(const NkLanHost *host);
uint16_t nk_lan_host_data_port(const NkLanHost *host);
void nk_lan_host_stats(const NkLanHost *host, NkLanHostStats *out);

/* Listening sockets this process has opened through nk_lan_host_start, for the test that
 * nothing listens when Local play is off. */
unsigned nk_lan_host_listeners_opened(void);

/* One of this device's home-network addresses, as the Local play card offers them. */
typedef struct NkLanHostAddress {
    uint32_t address;    /* host order */
    unsigned prefix_len;
    char text[20];       /* "192.168.1.20/24" */
} NkLanHostAddress;
#define NK_LAN_HOST_MAX_ADDRESSES 8u

/* This device's IPv4 addresses that may host (nk_relay_lan_address_ok, loopback left out), on
 * interfaces that are up, at most `cap`. It reads the interface list only: nothing is sent and
 * nothing listens. */
size_t nk_lan_host_local_addresses(NkLanHostAddress *out, size_t cap);

/* The Local play card owns this search or invitation. Close on leaving.
 * A finished search keeps its results until the card clears them. */
typedef struct NkLanDiscovery {
    NkLanHostAddress net;
    uintptr_t fd;
    uint32_t broadcast;
    uint64_t start, next;
    unsigned reads, count;
    unsigned unsent; /* answers in a row that couldn't be sent */
    bool open, hosting;
    struct { char address[16], label[68]; } rooms[8];
#ifdef NK_LAN_HOST_TEST_HOOKS
    int recv_error_for_test;
    unsigned fail_sends_for_test;   /* this many of the next sends fail */
#endif
} NkLanDiscovery;

bool nk_lan_discovery_start(NkLanDiscovery *d, NkLanHostAddress net, bool hosting, uint64_t now);
bool nk_lan_discovery_tick(NkLanDiscovery *d, uint64_t now, const char *game, const char *name);
void nk_lan_discovery_close(NkLanDiscovery *d);

/* True when no interface of this device that is up has `address` (host order), so nothing can be
 * hosted there now. False when one has it, and when the interface list cannot be read. */
bool nk_lan_host_address_missing(uint32_t address);

#ifdef NK_LAN_HOST_TEST_HOOKS
/* Tests only (built with -DNK_LAN_HOST_TEST_HOOKS; absent from the runtime and the player):
 * replaces the source address the host sees for each accepted connection (host-order IPv4 in,
 * host-order IPv4 out, with the connection's source port), so a test on 127.0.0.1 can stand in
 * for a peer elsewhere. NULL restores the real address. */
typedef uint32_t (*NkLanHostPeerAddrHook)(uint32_t real_addr, uint16_t real_port, void *ctx);
void nk_lan_host_set_peer_addr_hook_for_test(NkLanHostPeerAddrHook fn, void *ctx);

/* Tests only: fixes the system's send buffer for every connection accepted from now on at about
 * `bytes`. A system may otherwise grow it late and take a whole queue the host holds for a peer
 * that does not read. False when the system refuses. */
bool nk_lan_host_fix_send_buffers_for_test(NkLanHost *host, int bytes);

/* Tests only: the host's own work. rx_bytes_moved counts the bytes moved inside receive buffers
 * since start; frames_last_pump counts the PDP datagrams and PTP blocks the last pump took from
 * its budget; data_tx_waiting counts the bytes queued to data connections that the system has not
 * taken yet; data_bound counts the data connections that belong to a player; clock_ms is the host's
 * own clock, which its time limits run on. */
typedef struct NkLanHostWorkForTest {
    uint64_t rx_bytes_moved;
    uint64_t ptp_bytes_queued; /* complete PTP wire bytes queued since start */
    uint32_t frames_last_pump;
    size_t data_tx_waiting;
    unsigned data_bound;
    uint64_t clock_ms;
    NkLanHostLimits limits;    /* as the host applies them, defaults filled in */
} NkLanHostWorkForTest;
void nk_lan_host_work_for_test(const NkLanHost *host, NkLanHostWorkForTest *out);
bool nk_lan_host_stream_input_done_for_test(size_t buffered, size_t needed);
/* Tests only: the next pump finds that `ms` more passed since the last one, as after a pause. */
void nk_lan_host_pause_for_test(NkLanHost *host, uint32_t ms);

/* Tests only: what the last nk_lan_host_stop waited for. */
typedef struct NkLanHostStopForTest {
    bool end_checked;    /* the ending loop ran endings_step at least once */
    bool relay_at_limit; /* the relaying loop reached its limit with work still pending */
    unsigned end_left;   /* ending connections still open when the wait ended */
    unsigned end_sleeps; /* sleeps while waiting for ending connections to close */
    uint64_t spent_ms;   /* real time spent in the stop's waits */
    uint64_t end_limit_ms;
} NkLanHostStopForTest;
void nk_lan_host_last_stop_for_test(NkLanHostStopForTest *out);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NK_ADHOC_LAN_HOST_H */
