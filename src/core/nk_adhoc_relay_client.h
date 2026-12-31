/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_ADHOC_RELAY_CLIENT_H
#define NK_ADHOC_RELAY_CLIENT_H

#include <stdbool.h>
#include <stdint.h>

#include "nk_adhoc_net.h"

#ifdef __cplusplus
extern "C" {
#endif

/* TCP client implementing NkAdhocTransport for community ad hoc relay servers speaking the
 * aemu_postoffice / PPSSPP protocol (lobby on TCP 27312, data relay on TCP 27313 by default).
 * Non-blocking and unencrypted plain TCP, active only when opted in by configuration. */
typedef struct NkAdhocRelayClient NkAdhocRelayClient;

typedef struct NkAdhocRelayConfig {
    const char *host;     /* DNS name or IPv4 address (no port); NULL or empty is refused */
    uint16_t lobby_port;  /* 0 -> NK_RELAY_LOBBY_PORT (27312) */
    uint16_t data_port;   /* 0 -> NK_RELAY_DATA_PORT (27313) */
    uint16_t port_offset; /* offset added on wire (normally NK_RELAY_PORT_OFFSET = 10000) */
} NkAdhocRelayConfig;

NkAdhocRelayClient *nk_relay_client_create(const NkAdhocRelayConfig *cfg);
void nk_relay_client_destroy(NkAdhocRelayClient *client);
/* Optional per-game check before each socket attempt, including automatic reopen and fallback.
 * A nonzero result refuses the connection. The callback must not reenter the client. */
void nk_relay_client_set_off_check(NkAdhocRelayClient *client, int (*fn)(void));

/* Who plays with whom in a room (#4952): Nakagawa players whose games have one build, and, when cross_play
 * is true, players without a room tag (a PSP, PPSSPP, an older Nakagawa). After this call, made while
 * logged out, each login carries this game's room tag when `send` is true, and the client hides every
 * player of a room who does not match (nk_room_tag_compare):
 *  - The caller never hears of a hidden player: not of its coming, not of its leave. Nobody is
 *    refused a room and nobody leaves one, so a room that plays goes on whoever comes.
 *  - No data passes either way. Nothing goes to a hidden player, and what arrives reaches the game
 *    only from a player the lobby has named and who matches. While a join is unanswered it waits for
 *    the names; before the first join of a login no name is known and nothing is checked.
 *  - The later player reads why. The lobby names every member to a joiner before it sends the
 *    group's BSSID, so that event says, in `hidden`, why the first hidden member is hidden.
 *  - Two tagged players compare the same two tags, so they hide each other. A player without a tag
 *    cannot hide anybody: it has a silent member in its list until that one leaves.
 *  - The tag and cross_play are fixed at the login. cross_play is not sent.
 * A tag that is not sent is for cross_play false alone: the others take this player for one without a
 * tag, so with cross_play true it hides nobody either, as a PSP does. With a NULL tag no tag is sent, and
 * cross_play false then hides everybody. A client this was never called for sends none and hides nobody.
 *
 * Out of a room, with this rule or without it: a relay passes a datagram or a stream connect to any MAC
 * and port, whatever room its sender is in, so the client keeps the room's edge itself. Once the caller
 * has asked for a room, the lobby's CONNECT and DISCONNECT say who is in it:
 *  - Nothing is taken from a player the lobby said has left, and nothing is sent to one: no datagram, no
 *    new stream either way. The same holds for everybody while the caller is out of its room, from its
 *    leave until its next join is answered, and for the players of the room it left until the lobby
 *    names them again.
 *  - A datagram that had arrived before the leave was read is still the caller's, as far as its socket's
 *    queue holds them (NK_NET_PDP_QUEUE). A stream that is open stays open until one end closes it.
 *  - Players who share one peer id (a PPSSPP server names them by IP address) cannot be told apart: each
 *    stays in until all of them have left.
 *  - Without the room rule a player the lobby has not named is heard, as before. Before the first join
 *    of a login nothing is judged, so a socket made before a room is joined works. */
void nk_relay_client_set_room_tag(NkAdhocRelayClient *client, const NkRoomTag *tag, bool send, bool cross_play);

NkAdhocTransport *nk_relay_client_transport(NkAdhocRelayClient *client);
bool nk_relay_client_lobby_connected(const NkAdhocRelayClient *client);
bool nk_relay_client_lobby_dead(const NkAdhocRelayClient *client);
/* Why a Local play host refused the last login, once the lobby is dead; NK_LOBBY_NOT_REFUSED when
 * it gave no reason this version knows (#5896). */
NkLobbyLoginRefusal nk_relay_client_login_refused(const NkAdhocRelayClient *client);
const char *nk_relay_client_last_error(const NkAdhocRelayClient *client);
/* Ends every connection now (the lobby and each data stream) and opens none again: the lobby
 * reads as dead, reason becomes the last error, and login and new sockets are refused. Used when
 * the user turns Online play off while a game runs (#1139). */
void nk_relay_client_shutdown(NkAdhocRelayClient *client, const char *reason);
bool nk_relay_client_is_shut_down(const NkAdhocRelayClient *client);
/* Logs in again after the lobby connection was lost (#5661), with the login the caller gave before;
 * the client's own PDP sockets, PTP listeners and PTP streams stay open. What a game's sockets answer
 * after a lost lobby is not decided here: the caller ends those it held in a group, for good (#5954;
 * docs/ONLINE_FEATURES.md, "A connection lost in a match"). NK_NET_OK when the lobby is up or the
 * new login is on its way, NK_NET_DEAD when it cannot be sent: the client was shut down, the last
 * login was less than two seconds ago, or the connection failed at once. */
int nk_relay_client_reconnect(NkAdhocRelayClient *client);
/* How many data streams (a PDP socket's or a PTP listener's) the server ended or refused and then
 * took again since the client was created, each counted once its new connection is up; port, when
 * not NULL, gets the last one's. */
uint32_t nk_relay_client_streams_reopened(const NkAdhocRelayClient *client, uint16_t *port);

/* Online play only (#5842): with the mark on, later logins send the nickname with Nakagawa's mark
 * (nk_adhoc_relay.h), and the mark is taken off the names of the players the server reports. Off,
 * as a new client is, both pass as they are. */
void nk_relay_client_set_name_mark(NkAdhocRelayClient *client, bool on);

/* Whether a relay server answers, for "Check online features" (#4759). Resolves the name and
 * opens one plain TCP connection to the lobby port and then one to the data port of the address
 * that answered, and closes each: no login or any other byte is sent, so the server learns the
 * address that connected and nothing else. Blocks for at most about timeout_ms: call it from a
 * worker thread. cancelled may be NULL; it is asked between short waits. A lookup still on its
 * way when this returns ends by itself. */
typedef enum NkRelayProbe {
    NK_RELAY_PROBE_OK = 0,
    NK_RELAY_PROBE_BAD_SERVER,       /* no host, or one too long */
    NK_RELAY_PROBE_NAME_NOT_FOUND,
    NK_RELAY_PROBE_LOBBY_REFUSED,    /* no address accepted a lobby connection */
    NK_RELAY_PROBE_DATA_REFUSED,     /* the lobby answered; the data port did not */
    NK_RELAY_PROBE_TIMED_OUT,
    NK_RELAY_PROBE_CANCELLED
} NkRelayProbe;
/* Its stable name, "RELAY_LOBBY_REFUSED" and so on. */
const char *nk_relay_probe_name(NkRelayProbe result);
NkRelayProbe nk_relay_probe(const NkAdhocRelayConfig *cfg, uint32_t timeout_ms,
                            bool (*cancelled)(void *ctx), void *ctx);

/* out_ipv4 arrives zeroed and holds two addresses, four bytes each; a second one left at 0.0.0.0
 * is not used. */
typedef bool (*NkRelayTestResolveFn)(const char *host, uint8_t *out_ipv4, void *ctx);
void nk_relay_client_set_resolve_hook_for_test(NkRelayTestResolveFn fn, void *ctx);
/* Puts one address in front of the resolved ones whose connect never ends, as a server that drops
 * connections without an answer. */
typedef enum NkRelayTestSilentAddr {
    NK_RELAY_TEST_SILENT_NONE = 0,
    NK_RELAY_TEST_SILENT_IPV4,
    NK_RELAY_TEST_SILENT_IPV6
} NkRelayTestSilentAddr;
void nk_relay_client_set_silent_addr_for_test(NkRelayTestSilentAddr kind);
/* Resolver jobs not yet freed, across all clients: a destroyed client's pending lookup runs on
 * detached and frees its job itself, so a test can wait for that. */
unsigned nk_relay_client_resolve_jobs_live_for_test(void);
/* Moves every client's clock on by ms, for the PING interval and the waits before opening again. */
void nk_relay_client_advance_clock_for_test(uint64_t ms);
/* Each connect begun from now on shows its result, taken or refused, only after it was looked at
 * polls times, as over a real network; on loopback the result is there at once. 0 ends it. */
void nk_relay_client_hold_connects_for_test(unsigned polls);

#ifdef __cplusplus
}
#endif

#endif /* NK_ADHOC_RELAY_CLIENT_H */
