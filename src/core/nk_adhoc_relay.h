/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_ADHOC_RELAY_H
#define NK_ADHOC_RELAY_H

/* The wire format of the ad hoc relay (#1139): the protocol PPSSPP's online ad hoc play speaks, so
 * Nakagawa players can meet PPSSPP players and PSPs running the aemu plugin on the same servers.
 *
 * Two channels, both plain TCP with no encryption and no authentication, on one server:
 *   - the lobby ("adhocctl", port 27312): log in, find and join groups, learn who is in them;
 *   - the data relay ("postoffice", port 27313): one connection per ad hoc socket, carrying the
 *     game's own PDP datagrams and PTP streams between consoles.
 *
 * This file and nk_adhoc_relay.c encode and decode a wire format; no aemu_postoffice code is
 * copied. nk_adhoc_relay.c is labelled derived-translated for the two parts translated from
 * PPSSPP below (src/core/PROVENANCE.md); this header is this project's own. The protocol is
 * that of Kethen/aemu_postoffice at commit 02abf18fd161a1639d9f93c48c4c46638c7c6d15 (the
 * commit PPSSPP 3bc60270 pins). What the code was written from:
 *   - the packet layouts, opcode and init-type numbers and the 10 KiB and 50 KiB limits: that
 *     project's aemu_postoffice_packets.h (marked GPL-3.0-only) and adhocctl/packets_v1.h and
 *     adhocctl/pspstructs.h (PRO ONLINE notice, GPL version 3 or later); the lobby layouts are
 *     also in PPSSPP's Core/HLE/proAdhoc.h; its design.md gives the two ports and the order of
 *     the connections;
 *   - that a PDP or PTP length over its limit ends the session: the client in that project's
 *     client/postoffice.c (marked GPL-3.0-only), which does the same;
 *   - the login checks (nk_relay_product_ok, nk_relay_mac_ok, nk_relay_nickname_ok and the
 *     checks in nk_lobby_login): PPSSPP's Core/HLE/proAdhocServer.cpp login_user_data at
 *     3bc60270eae3069f13dfbfdb7292a7e1375de6f6 (GPL-2.0-or-later), all of them written from it on
 *     2026-11-12 (nothing in them is from aemu_postoffice);
 *   - the port offset (nk_relay_port_out, nk_relay_port_in): PPSSPP's Core/HLE/sceNetAdhoc.cpp
 *     offset_port_simple and reverse_port_simple at the same revision (GPL-2.0-or-later,
 *     Copyright (c) 2013- PPSSPP Project), and its PortOffset default in Core/Config.cpp.
 * Every multi-byte field is little-endian. It encodes and decodes bytes only: it opens no
 * connection and holds no host name. The owner's decision on #1139 (2026-11-06) allows exactly
 * these fields to leave the PC: the disc ID, the nickname, the console profile's random MAC and
 * the group name in the lobby, and the game's own ad hoc packets with their MAC and port
 * addressing in the relay. The owner's decision on #4952 (2026-12-23) adds the room tag below. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NK_RELAY_LOBBY_PORT 27312u
#define NK_RELAY_DATA_PORT 27313u

/* Ports carried over the relay are shifted by this offset, as PPSSPP's default PortOffset
 * setting does; peers must agree on it, because the relay keys its sessions by MAC and port. */
#define NK_RELAY_PORT_OFFSET 10000u

#define NK_RELAY_MAC_LEN 6u
#define NK_RELAY_GROUP_LEN 8u
#define NK_RELAY_NICKNAME_LEN 128u /* the field; the text may fill it, with no terminator */
#define NK_RELAY_PRODUCT_LEN 9u   /* the disc ID, for example ULUS12345 */

/* ---- lobby (adhocctl protocol v1) --------------------------------------------------------- */

typedef enum NkLobbyOpcode {
    NK_LOBBY_PING = 0,
    NK_LOBBY_LOGIN = 1,
    NK_LOBBY_CONNECT = 2,
    NK_LOBBY_DISCONNECT = 3,
    NK_LOBBY_SCAN = 4,
    NK_LOBBY_SCAN_COMPLETE = 5,
    NK_LOBBY_CONNECT_BSSID = 6,
    NK_LOBBY_CHAT = 7
} NkLobbyOpcode;

/* Client to server: one opcode byte, then a fixed body. */
#define NK_LOBBY_LOGIN_SIZE 144u  /* opcode, MAC 6, nickname 128, product code 9 */
#define NK_LOBBY_CONNECT_SIZE 9u  /* opcode, group 8 */
#define NK_LOBBY_BARE_SIZE 1u     /* PING, SCAN and DISCONNECT are the opcode alone */

/* Server to client. */
#define NK_LOBBY_S2C_SCAN_SIZE 15u          /* opcode, group 8, the group's BSSID 6 */
#define NK_LOBBY_S2C_SCAN_COMPLETE_SIZE 1u
#define NK_LOBBY_S2C_CONNECT_SIZE 139u      /* opcode, nickname 128, MAC 6, peer id 4 */
#define NK_LOBBY_S2C_DISCONNECT_SIZE 5u     /* opcode, peer id 4 */
#define NK_LOBBY_S2C_CONNECT_BSSID_SIZE 7u  /* opcode, the group's BSSID 6 */
#define NK_LOBBY_S2C_CHAT_SIZE 193u         /* opcode, message 64, nickname 128 */

/* The room tag (#4952; this project's own, no part of the protocol): what a game must share with
 * the others to play in one room. The lobby's packets have fixed sizes and no spare field, and a
 * server drops a client that sends any other size, so the tag takes the last bytes of LOGIN's
 * nickname field, after the name's zero byte, where a program that does not know it reads nothing.
 * PPSSPP's server and the original aemu server pass the whole field on in the CONNECT notice;
 * aemu_postoffice's own lobby keeps only the name, so behind it nobody's tag is seen
 * (docs/ONLINE_FEATURES.md has the revisions). A player with no tag is a PSP, PPSSPP or an older
 * Nakagawa, and is taken to run the stock game.
 * The tag is a courtesy between honest players and proves nothing: a changed program can send
 * any. One that arrives comes from a stranger: it is compared here and never shown, logged, or used
 * as a path or a format. */
#define NK_ROOM_TAG_BUILD_LEN 8u
#define NK_ROOM_TAG_SIZE 13u /* "NKRT", mode 1, build 8 */
/* The mode's bits. A tag from before NK_ROOM_MODE_CHEATS reads as cheats off; any other bit is
 * from a version this one does not know. */
enum { NK_ROOM_MODE_STOCK = 0, NK_ROOM_MODE_60FPS = 1 /* 60 FPS game logic runs */,
       NK_ROOM_MODE_CHEATS = 2 };
typedef struct NkRoomTag {
    uint8_t mode;
    uint8_t build[NK_ROOM_TAG_BUILD_LEN]; /* all zero: not known */
} NkRoomTag;
/* Why two games cannot share a room, for the one that asks to join. The value is also the last
 * byte of a Local play host's refusal. */
typedef enum NkRoomMismatch {
    NK_ROOM_MATCH = 0,
    NK_ROOM_OTHER_MODE = 1,
    NK_ROOM_OTHER_BUILD = 2,
    NK_ROOM_CHEATS_HERE = 3,  /* the joining game has cheats on, the other does not */
    NK_ROOM_CHEATS_THERE = 4, /* the other way round */
    NK_ROOM_STOCK_ONLY = 5,   /* one of the two has no tag, and the other is not the stock game */
    NK_ROOM_NO_CROSS_PLAY = 6 /* one of the two has no tag, and the other plays with tagged games only
                               * (its own choice, which no tag says: nk_room_tag_compare never
                               * answers it) */
} NkRoomMismatch;

/* The checks PPSSPP's ad hoc server makes of a LOGIN packet (login_user_data), in its order:
 * product code, MAC, nickname. Each is false for NULL. */
/* True for exactly nine characters, each A-Z or 0-9 (nine is the field's size). */
bool nk_relay_product_ok(const char *product);
/* True for any MAC but the all-ones and the all-zero one. */
bool nk_relay_mac_ok(const uint8_t mac[NK_RELAY_MAC_LEN]);
/* True for a nickname of 1 to 128 bytes: the server refuses only a first byte of zero, and 128
 * is the field's size, so the longest fills it with no terminator. The argument is a C string,
 * read up to its terminator or byte 128, whichever comes first: a 128-byte field with no
 * terminator goes to nk_relay_nickname_field_ok instead. */
bool nk_relay_nickname_ok(const char *nickname);
/* The same rule for a raw 128-byte field (a packet's, or the guest's parameter), terminated or
 * not: true when its first byte is not zero. Reads field[0] only. */
bool nk_relay_nickname_field_ok(const uint8_t field[NK_RELAY_NICKNAME_LEN]);

/* The LOGIN packet. Returns NK_LOBBY_LOGIN_SIZE, or 0 (out untouched) when any of the three
 * checks above fails. The nickname is zero-padded to the field's 128 bytes; a 128-byte nickname
 * fills it. */
size_t nk_lobby_login(uint8_t out[NK_LOBBY_LOGIN_SIZE], const uint8_t mac[NK_RELAY_MAC_LEN],
                      const char *nickname, const char *product);
/* The CONNECT packet (join or create the group). Returns NK_LOBBY_CONNECT_SIZE. */
size_t nk_lobby_connect(uint8_t out[NK_LOBBY_CONNECT_SIZE],
                        const uint8_t group[NK_RELAY_GROUP_LEN]);
/* A bare PING, SCAN or DISCONNECT. Returns 1, or 0 for any other opcode. */
size_t nk_lobby_bare(uint8_t out[NK_LOBBY_BARE_SIZE], NkLobbyOpcode opcode);

/* Exactly 16 lowercase hex digits into a tag's build. False, with build all zero, for anything
 * else. */
bool nk_room_tag_parse_build(const char *text, uint8_t build[NK_ROOM_TAG_BUILD_LEN]);
/* Puts the tag into a nickname field. A name over 114 bytes leaves no room for the tag and the zero
 * byte before it, so its end is cut, between two UTF-8 characters: without its tag the game would
 * pass for a stock one. */
void nk_room_tag_put(uint8_t field[NK_RELAY_NICKNAME_LEN], const NkRoomTag *tag);
/* The tag of a nickname field; false, with *tag all zero, when it carries none. */
bool nk_room_tag_get(const uint8_t field[NK_RELAY_NICKNAME_LEN], NkRoomTag *tag);
/* Whether the joining game can play with another; NULL is a player with no tag. The mode is
 * compared first, then the build. A build that is not known matches none. */
NkRoomMismatch nk_room_tag_compare(const NkRoomTag *joining, const NkRoomTag *other);
/* The host's answer to a join it refuses: a CONNECT_BSSID, as every join gets one, whose address
 * is zero but for the reason, which no group has. why is not NK_ROOM_MATCH. */
void nk_lobby_join_refusal(uint8_t out[NK_LOBBY_S2C_CONNECT_BSSID_SIZE], NkRoomMismatch why);
/* The reason such an address carries, or NK_ROOM_MATCH for any other. A reason this version does
 * not know came from another build. */
NkRoomMismatch nk_lobby_refusal_reason(const uint8_t bssid[NK_RELAY_MAC_LEN]);

typedef struct NkLobbyEvent {
    NkLobbyOpcode kind;
    uint8_t group[NK_RELAY_GROUP_LEN];           /* SCAN: 8 bytes as sent, not terminated */
    uint8_t bssid[NK_RELAY_MAC_LEN];             /* SCAN, CONNECT_BSSID: the group's BSSID */
    uint8_t mac[NK_RELAY_MAC_LEN];               /* CONNECT: the member's MAC */
    char nickname[NK_RELAY_NICKNAME_LEN + 1u];   /* CONNECT, CHAT: the whole field, then a NUL */
    uint32_t peer_id;                            /* CONNECT, DISCONNECT: the server's id */
    bool has_tag;                                /* CONNECT: the nickname field carries a room tag */
    NkRoomTag tag;
    NkRoomMismatch refused;                      /* CONNECT_BSSID from a client with a room tag:
                                                  * this game is not in the room, and why */
} NkLobbyEvent;

#define NK_LOBBY_NEED_MORE 0
#define NK_LOBBY_BAD (-1)
/* Decodes the first server packet in buf[0..len). Returns the bytes it used (> 0) and fills ev;
 * NK_LOBBY_NEED_MORE when buf holds only part of a packet; NK_LOBBY_BAD for an opcode a server
 * never sends (LOGIN, PING), which ends the session. A CHAT packet is decoded and used up, but the
 * player shows no chat. Only the opcode and the length are checked: the fields are decoded as the
 * server sent them, and the consumer validates MACs, nicknames, peer ids and group names
 * (nk_adhoc_relay.c, "Known limits for the wiring step"). */
int nk_lobby_parse(const uint8_t *buf, size_t len, NkLobbyEvent *ev);

/* ---- data relay (postoffice) --------------------------------------------------------------- */

typedef enum NkRelayInit {
    NK_RELAY_INIT_PDP = 0,
    NK_RELAY_INIT_PTP_LISTEN = 1,
    NK_RELAY_INIT_PTP_CONNECT = 2,
    NK_RELAY_INIT_PTP_ACCEPT = 3
    /* 4, PDP over unreliable ENet/UDP, is not used: Nakagawa speaks the TCP form only. */
} NkRelayInit;

#define NK_RELAY_INIT_SIZE 24u        /* type 4, src MAC 8 (6 used), sport 2, dst MAC 8, dport 2 */
#define NK_RELAY_PDP_HEADER_SIZE 14u  /* MAC 8 (6 used), port 2, size 4 */
#define NK_RELAY_PTP_CONNECT_SIZE 10u /* MAC 8 (6 used), port 2 */
#define NK_RELAY_PTP_DATA_HEADER_SIZE 4u
#define NK_RELAY_PDP_MAX (10u * 1024u)
#define NK_RELAY_PTP_MAX (50u * 1024u)

/* The packet that opens every relay connection. dst may be NULL for PDP and PTP_LISTEN, which
 * name only the local end; unused bytes are zero. Returns NK_RELAY_INIT_SIZE, or 0 for an unknown
 * type, a NULL src, or a missing dst for PTP_CONNECT and PTP_ACCEPT. Ports are as sent, after
 * nk_relay_port_out. */
size_t nk_relay_init(uint8_t out[NK_RELAY_INIT_SIZE], NkRelayInit type,
                     const uint8_t src[NK_RELAY_MAC_LEN], uint16_t sport,
                     const uint8_t *dst, uint16_t dport);

/* The header before each PDP datagram: to the server it names the receiver, from the server the
 * sender. Encoding returns NK_RELAY_PDP_HEADER_SIZE, or 0 when size exceeds NK_RELAY_PDP_MAX.
 * Decoding returns false for a size over the limit, which ends the session. */
size_t nk_relay_pdp_header(uint8_t out[NK_RELAY_PDP_HEADER_SIZE],
                           const uint8_t mac[NK_RELAY_MAC_LEN], uint16_t port, uint32_t size);
bool nk_relay_parse_pdp_header(const uint8_t in[NK_RELAY_PDP_HEADER_SIZE],
                               uint8_t mac[NK_RELAY_MAC_LEN], uint16_t *port, uint32_t *size);

/* What the server sends on a PTP listen connection for each incoming connect (the connector's
 * MAC and port), and once as the acknowledgement on a new connect or accept connection. */
bool nk_relay_parse_ptp_connect(const uint8_t in[NK_RELAY_PTP_CONNECT_SIZE],
                                uint8_t mac[NK_RELAY_MAC_LEN], uint16_t *port);

/* The size before each PTP block once a connection carries data. */
size_t nk_relay_ptp_data_header(uint8_t out[NK_RELAY_PTP_DATA_HEADER_SIZE], uint32_t size);
bool nk_relay_parse_ptp_data_header(const uint8_t in[NK_RELAY_PTP_DATA_HEADER_SIZE],
                                    uint32_t *size);

/* A PSP port as the relay carries it, and back. Port 0 stays 0, and a port the offset wraps to 0
 * becomes 65535, as PPSSPP's offset_port_simple does; the way back subtracts the offset, as
 * reverse_port_simple does, except that 0 comes back as 0 (this project's rule). 65535 comes
 * back as 65535 minus the offset: the one port that wrapped to 0 on the way out does not round
 * trip, as in PPSSPP. */
uint16_t nk_relay_port_out(uint16_t port, uint16_t offset);
uint16_t nk_relay_port_in(uint16_t port, uint16_t offset);

/* ---- server address & presets ------------------------------------------------------------- */

#define NK_ADHOC_SERVER_MAX_LEN 127u
#define NK_ADHOC_DEFAULT_SERVER "socom.cc"

typedef struct NkAdhocServerPreset {
    const char *host;
    const char *label;
} NkAdhocServerPreset;

/* The shipped servers, socom.cc (the default) first. Each is a host the player may contact only after
 * the user chose TURN ON on the Online play card for it. */
size_t nk_adhoc_server_preset_count(void);
const NkAdhocServerPreset *nk_adhoc_server_preset(size_t index);

/* True for a host name or IPv4 literal this client may name: 1 to NK_ADHOC_SERVER_MAX_LEN bytes of
 * dot-separated labels, each 1 to 63 of A-Z, a-z, 0-9 and '-', not starting or ending with '-'. A name
 * whose last label is all digits must be a dotted IPv4 address (four decimal parts, 0-255, no leading
 * zero). No port, user info, path, IPv6, space, control or non-ASCII byte. False for NULL. */
bool nk_adhoc_relay_host_ok(const char *host);

/* Parses a user server string in the form "host", "host:lobby_port", or
 * "host:lobby_port,data_port". Missing ports default to NK_RELAY_LOBBY_PORT (27312) and
 * NK_RELAY_DATA_PORT (27313). Returns true if the host and ports are valid; otherwise writes an
 * empty string to host_out (when non-NULL with host_cap > 0) and returns false. */
bool nk_adhoc_relay_parse_server(const char *spec, char *host_out, size_t host_cap,
                                 uint16_t *lobby_port, uint16_t *data_port);

/* Why nk_adhoc_relay_parse_server refuses `spec`, in words a player can act on ("it has a
 * space", "a port is not a whole number from 1 to 65535", ...); NULL when it accepts it.
 * Static text, never NULL for a refused spec. */
const char *nk_adhoc_relay_server_problem(const char *spec);

/* Local play's address rules (#4085; this project's own). Addresses are host-order IPv4. */

/* Dotted-decimal IPv4 (four parts 0-255, no leading zero, nothing else). False for NULL. */
bool nk_relay_parse_ipv4(const char *text, uint32_t *out);
/* "a.b.c.d/nn": an address and its subnet prefix (0-32). False for anything else. */
bool nk_relay_parse_ipv4_prefix(const char *text, uint32_t *address, unsigned *prefix_len);
/* Whether a Local play host may serve on this address with this subnet prefix: a loopback
 * address (any prefix), or a private (10/8, 172.16/12, 192.168/16) or link-local (169.254/16)
 * address with a prefix of 8 to 32 that is neither the subnet's network nor its broadcast
 * address (prefixes below 31). When false, *why (if not NULL) gets a static reason a player can
 * read. */
bool nk_relay_lan_address_ok(uint32_t address, unsigned prefix_len, const char **why);
/* Whether a peer may use a host serving on `served`/`prefix_len`: a loopback peer, or a private
 * or link-local peer inside the served subnet. */
bool nk_relay_lan_peer_ok(uint32_t served, unsigned prefix_len, uint32_t peer);
/* Whether Local play may join a host at this address: loopback, private or link-local. */
bool nk_relay_lan_join_ok(uint32_t address);

#ifdef __cplusplus
}
#endif

#endif /* NK_ADHOC_RELAY_H */
