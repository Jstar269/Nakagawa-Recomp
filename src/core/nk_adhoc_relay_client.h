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

/* One 60 FPS setting, one cheats setting and one build in a room (#4952). After this call, made
 * while logged out, each login carries this game's room tag, and the client keeps the rule, which
 * needs nothing from the server but the order in which it already answers:
 *  - The later player checks. The lobby takes joins one after another and tells a joiner of every
 *    member before it sends the group's BSSID, so a CONNECT before our BSSID names a player who was
 *    there first, and one after it names a player who came later. Two joins at once have an order
 *    too: the server's.
 *  - A member we do not match: the client leaves before it hands out anything of the room. The
 *    game's event is one CONNECT_BSSID with `refused` set, and no member.
 *  - A member who matches neither us nor one of the members who do may itself be about to leave under
 *    this rule, its leave still on the way to the server. Then the join waits up to 2 seconds for that
 *    leave: with it the player is in, and without it the client leaves as above.
 *  - A newcomer who does not match us leaves by the same rule, and the caller never hears of it. A
 *    PSP or PPSSPP does not know the rule and may stay: it is kept out of our view for as long.
 *  - A leave names a peer id, which some servers let players of one address share. One that may be a
 *    kept-out player's is taken for theirs, and the player stays kept out all the same.
 *  - Nothing passes meanwhile: datagrams wait until the join is decided, and those to and from a
 *    player kept out are dropped, as are its stream connects.
 *  - The tag is the login's, so a change counts from the next login. A player who comes back joins
 *    again and is then the later one.
 * A Local play host that refuses a join by itself (nk_adhoc_lan_host.h) reads the same way. Without
 * this call, or with NULL, the login carries no tag and nothing is checked. */
void nk_relay_client_set_room_tag(NkAdhocRelayClient *client, const NkRoomTag *tag);
/* Whether a client with a room tag shares a room with players who have none (a PSP, PPSSPP or an older
 * Nakagawa), as far as the tags allow. On from the start; off, such a member is a mismatch
 * (NK_ROOM_NO_CROSS_PLAY) and such a newcomer is kept out. Nothing of it is sent. Made while logged
 * out. */
void nk_relay_client_set_cross_play(NkAdhocRelayClient *client, bool on);

NkAdhocTransport *nk_relay_client_transport(NkAdhocRelayClient *client);
bool nk_relay_client_lobby_connected(const NkAdhocRelayClient *client);
bool nk_relay_client_lobby_dead(const NkAdhocRelayClient *client);
const char *nk_relay_client_last_error(const NkAdhocRelayClient *client);
/* Ends every connection now (the lobby and each data stream) and opens none again: the lobby
 * reads as dead, reason becomes the last error, and login and new sockets are refused. Used when
 * the user turns Online play off while a game runs (#1139). */
void nk_relay_client_shutdown(NkAdhocRelayClient *client, const char *reason);
bool nk_relay_client_is_shut_down(const NkAdhocRelayClient *client);

typedef bool (*NkRelayTestResolveFn)(const char *host, uint8_t out_ipv4[4], void *ctx);
void nk_relay_client_set_resolve_hook_for_test(NkRelayTestResolveFn fn, void *ctx);
/* Resolver jobs not yet freed, across all clients: a destroyed client's pending lookup runs on
 * detached and frees its job itself, so a test can wait for that. */
unsigned nk_relay_client_resolve_jobs_live_for_test(void);

#ifdef __cplusplus
}
#endif

#endif /* NK_ADHOC_RELAY_CLIENT_H */
