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

NkAdhocTransport *nk_relay_client_transport(NkAdhocRelayClient *client);
bool nk_relay_client_lobby_connected(const NkAdhocRelayClient *client);
bool nk_relay_client_lobby_dead(const NkAdhocRelayClient *client);
const char *nk_relay_client_last_error(const NkAdhocRelayClient *client);
/* Ends every connection now (the lobby and each data stream) and opens none again: the lobby
 * reads as dead, reason becomes the last error, and login and new sockets are refused. Used when
 * the user turns Online play off while a game runs (#1139). */
void nk_relay_client_shutdown(NkAdhocRelayClient *client, const char *reason);
bool nk_relay_client_is_shut_down(const NkAdhocRelayClient *client);
/* Logs in again after the lobby connection was lost (#5661), with the login the caller gave before;
 * the PDP sockets, PTP listeners and PTP streams stay open. NK_NET_OK when the lobby is up or the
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

typedef bool (*NkRelayTestResolveFn)(const char *host, uint8_t out_ipv4[4], void *ctx);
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
