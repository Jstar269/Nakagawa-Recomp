// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The ad hoc relay's wire format (src/core/nk_adhoc_relay.c, #1139): every packet byte by byte,
 * the login checks of PPSSPP's ad hoc server (proAdhocServer.cpp login_user_data at 3bc60270:
 * product code, MAC, and a nickname refused only for a zero first byte),
 * the decoder's partial and refused input, and the port offset (PPSSPP's offset_port_simple).
 * The expected bytes are written out by hand from the packet layouts the relay protocol uses
 * (aemu_postoffice 02abf18f aemu_postoffice_packets.h and adhocctl/packets_v1.h; the lobby
 * layouts are also PPSSPP's Core/HLE/proAdhoc.h): little-endian, no padding. No socket and no
 * network. MACs, names and IDs are synthetic. */

#include "nk_adhoc_relay.h"
#include "nk_invite.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;
#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            g_failures++;                                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                             \
            fprintf(stderr, __VA_ARGS__);                                                    \
            fputc('\n', stderr);                                                             \
        }                                                                                    \
    } while (0)

static const uint8_t k_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
static const uint8_t k_peer[6] = {0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5};

static int all_zero(const uint8_t *p, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (p[i]) return 0;
    return 1;
}

static void test_sizes(void) {
    /* Each size is the sum of its packed fields. */
    CHECK(NK_LOBBY_LOGIN_SIZE == 1u + 6u + 128u + 9u, "login");
    CHECK(NK_LOBBY_CONNECT_SIZE == 1u + 8u, "connect");
    CHECK(NK_LOBBY_S2C_SCAN_SIZE == 1u + 8u + 6u, "scan");
    CHECK(NK_LOBBY_S2C_CONNECT_SIZE == 1u + 128u + 6u + 4u, "s2c connect");
    CHECK(NK_LOBBY_S2C_DISCONNECT_SIZE == 1u + 4u, "s2c disconnect");
    CHECK(NK_LOBBY_S2C_CONNECT_BSSID_SIZE == 1u + 6u, "bssid");
    CHECK(NK_LOBBY_S2C_CHAT_SIZE == 1u + 64u + 128u, "chat");
    CHECK(NK_RELAY_INIT_SIZE == 4u + 8u + 2u + 8u + 2u, "init");
    CHECK(NK_RELAY_PDP_HEADER_SIZE == 8u + 2u + 4u, "pdp header");
    CHECK(NK_RELAY_PTP_CONNECT_SIZE == 8u + 2u, "ptp connect");
}

static void test_login(void) {
    uint8_t p[NK_LOBBY_LOGIN_SIZE];
    memset(p, 0xee, sizeof p);
    CHECK(nk_lobby_login(p, k_mac, "Player", "ULUS10000") == 144u, "login size");
    CHECK(p[0] == 0x01, "opcode LOGIN");
    CHECK(memcmp(p + 1, k_mac, 6) == 0, "MAC at 1");
    CHECK(memcmp(p + 7, "Player", 6) == 0 && all_zero(p + 13, 128u - 6u), "nickname at 7, padded");
    CHECK(memcmp(p + 135, "ULUS10000", 9) == 0, "product code at 135");

    /* PPSSPP's server refuses a nickname only when its first byte is zero, so the longest is
     * the whole 128-byte field, sent with no terminator; 129 bytes do not fit the field. */
    char longest[129];
    memset(longest, 'n', 128);
    longest[128] = '\0';
    memset(p, 0xee, sizeof p);
    CHECK(nk_relay_nickname_ok(longest) && nk_lobby_login(p, k_mac, longest, "NPJH50000") == 144u &&
              p[7] == 'n' && p[7 + 127] == 'n' && memcmp(p + 135, "NPJH50000", 9) == 0,
          "a 128-byte nickname is accepted and fills the field with no terminator");
    char too_long[130];
    memset(too_long, 'n', 129);
    too_long[129] = '\0';
    memset(p, 0xee, sizeof p);
    CHECK(!nk_relay_nickname_ok(too_long) && nk_lobby_login(p, k_mac, too_long, "ULUS10000") == 0u &&
              p[0] == 0xee,
          "a 129-byte nickname, the first that does not fit, is refused and nothing is written");
    CHECK(nk_relay_nickname_ok("n") && nk_relay_nickname_ok("\x01"), "one non-zero byte is enough");
    CHECK(!nk_relay_nickname_ok(NULL) && nk_lobby_login(p, k_mac, NULL, "ULUS10000") == 0u,
          "NULL nickname");
    memset(p, 0xee, sizeof p);
    CHECK(!nk_relay_nickname_ok("") && nk_lobby_login(p, k_mac, "", "ULUS10000") == 0u && p[0] == 0xee,
          "an empty nickname is refused, as PPSSPP's server refuses one");

    /* PPSSPP's server refuses exactly the all-zero and the all-ones MAC. */
    const uint8_t zero[6] = {0};
    const uint8_t ones[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    const uint8_t zero_tail[6] = {0x02, 0, 0, 0, 0, 0};
    const uint8_t one_bit[6] = {0, 0, 0, 0, 0, 0x01};
    const uint8_t ones_but_one[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xfe};
    CHECK(!nk_relay_mac_ok(zero) && !nk_relay_mac_ok(ones) && !nk_relay_mac_ok(NULL),
          "the all-zero and all-ones MACs are refused");
    CHECK(nk_relay_mac_ok(zero_tail) && nk_relay_mac_ok(one_bit) && nk_relay_mac_ok(ones_but_one),
          "any other MAC is accepted");
    CHECK(nk_lobby_login(p, zero, "Player", "ULUS10000") == 0u &&
              nk_lobby_login(p, ones, "Player", "ULUS10000") == 0u,
          "login with a refused MAC");
    CHECK(nk_lobby_login(p, zero_tail, "Player", "ULUS10000") == 144u, "login with an accepted MAC");

    static const char *bad[] = {"ulus10000", "ULUS1000", "ULUS100000", "ULUS-0000", "", NULL};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!nk_relay_product_ok(bad[i]) && nk_lobby_login(p, k_mac, "P", bad[i]) == 0u,
              "product code %s is refused", bad[i] ? bad[i] : "(null)");
    CHECK(nk_relay_product_ok("ULJM05000") && nk_relay_product_ok("NPUH10000"), "A-Z0-9 x9");
}

/* The room tag (#4952): in LOGIN's nickname field after the name, so the packet keeps the one size a
 * server reads and the name reads the same; a server that passes the field on hands it to the others. */
static void test_room_tag(void) {
    const NkRoomTag stock = {{1, 2, 3, 4, 5, 6, 7, 8}};
    NkRoomTag got;
    uint8_t plain[NK_LOBBY_LOGIN_SIZE], p[NK_LOBBY_LOGIN_SIZE];
    CHECK(nk_lobby_login(plain, k_mac, "Player", "ULUS10000") == 144u, "login without a tag");
    CHECK(!nk_room_tag_get(plain + 7, &got) && all_zero(got.build, 8u), "a plain login has no tag");
    memcpy(p, plain, sizeof p);
    nk_room_tag_put(p + 7, &stock);
    CHECK(strcmp((const char *)p + 7, "Player") == 0 && memcmp(p, plain, 7u + 116u) == 0 &&
              memcmp(p + 135, "ULUS10000", 9) == 0,
          "the MAC, name and product code are as before");
    CHECK(NK_ROOM_TAG_SIZE == 12u && memcmp(p + 7 + 116, "NKRT\1\2\3\4\5\6\7\10", 12u) == 0,
          "the tag's 12 bytes, a mark and the build, end the field");
    CHECK(nk_room_tag_get(p + 7, &got) && memcmp(got.build, stock.build, 8u) == 0, "the tag reads back");
    for (unsigned i = 0u; i < 4u; i++) {
        p[7u + 116u + i] ^= 0x20u;
        CHECK(!nk_room_tag_get(p + 7, &got) && all_zero(got.build, 8u), "a damaged mark is no tag");
        p[7u + 116u + i] ^= 0x20u;
    }
    /* Nakagawa's mark on the name (#5842) has at most 32 bytes: the two never touch. */
    char marked[NK_RELAY_NICKNAME_LEN + 1u];
    uint8_t m[NK_LOBBY_LOGIN_SIZE];
    CHECK(NK_RELAY_MARKED_NAME_MAX < NK_RELAY_NICKNAME_LEN - NK_ROOM_TAG_SIZE &&
              nk_relay_name_add_mark(marked, "a-name-of-thirty-characters-ok") &&
              nk_lobby_login(m, k_mac, marked, "ULUS10000") == 144u, "a marked name logs in");
    nk_room_tag_put(m + 7, &stock);
    CHECK(strcmp((const char *)m + 7, marked) == 0 && nk_relay_name_has_mark((const char *)m + 7, strlen(marked)) &&
              nk_room_tag_get(m + 7, &got), "and carries the mark and the tag");

    /* The others' copy: the CONNECT notice. */
    uint8_t notice[NK_LOBBY_S2C_CONNECT_SIZE] = {NK_LOBBY_CONNECT};
    NkLobbyEvent member;
    memcpy(notice + 1, p + 7, 128u);
    CHECK(nk_lobby_parse(notice, sizeof notice, &member) == 139 && member.has_tag &&
              memcmp(member.tag.build, stock.build, 8u) == 0 && strcmp(member.nickname, "Player") == 0,
          "a member's notice gives its tag and its name");
    memset(notice + 1 + 6, 0, 122u);
    CHECK(nk_lobby_parse(notice, sizeof notice, &member) == 139 && !member.has_tag,
          "one whose field was cut at the zero byte has none");

    char name[129];
    for (size_t len = 115u; len <= 128u; len++) {
        memset(name, 'n', len);
        name[len] = '\0';
        (void)nk_lobby_login(p, k_mac, name, "ULUS10000");
        nk_room_tag_put(p + 7, &stock);
        CHECK(strlen((const char *)p + 7) == 115u && nk_room_tag_get(p + 7, &got) &&
                  memcmp(p + 135, "ULUS10000", 9) == 0,
              "a %u-byte name is cut to make room", (unsigned)len);
    }
    memset(name, 'n', 128);
    memcpy(name + 113, "\xe3\x83\x8a", 3u); /* a character over bytes 113 to 115 */
    (void)nk_lobby_login(p, k_mac, name, "ULUS10000");
    nk_room_tag_put(p + 7, &stock);
    CHECK(strlen((const char *)p + 7) == 113u, "no character is cut in two");
    memset(name, 0x80, 128);
    (void)nk_lobby_login(p, k_mac, name, "ULUS10000");
    nk_room_tag_put(p + 7, &stock);
    CHECK(strlen((const char *)p + 7) == 115u, "a name of no character keeps its bytes");
    memset(name, 'n', 128);
    memcpy(name + 116, "NKRT", 4u);
    name[128] = '\0';
    (void)nk_lobby_login(p, k_mac, name, "ULUS10000");
    CHECK(!nk_room_tag_get(p + 7, &got), "a full-length name that spells the mark is no tag");

    uint8_t build[8];
    CHECK(nk_room_tag_parse_build("0123456789abcdef", build) && build[0] == 0x01 && build[7] == 0xef,
          "16 hex digits are a build");
    static const char *const bad[] = {"", "unknown", "0123456789abcde", "0123456789abcdef0",
                                      "0123456789ABCDEF", "0123456789abcdeg"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++)
        CHECK(!nk_room_tag_parse_build(bad[i], build) && all_zero(build, 8u), "\"%s\" is no build", bad[i]);
    CHECK(!nk_room_tag_parse_build(NULL, build), "NULL is no build");

    NkRoomTag other = stock;
    const NkRoomTag unknown = {{0}};
    for (int cross_play = 0; cross_play < 2; cross_play++) {
        const bool on = cross_play != 0;
        other = stock;
        CHECK(nk_room_tag_compare(&stock, &other, on) == NK_ROOM_MATCH, "the same build matches");
        other.build[7]++;
        CHECK(nk_room_tag_compare(&stock, &other, on) == NK_ROOM_OTHER_BUILD, "another build does not");
        CHECK(nk_room_tag_compare(&stock, &unknown, on) == NK_ROOM_OTHER_BUILD &&
                  nk_room_tag_compare(&unknown, &stock, on) == NK_ROOM_OTHER_BUILD &&
                  nk_room_tag_compare(&unknown, &unknown, on) == NK_ROOM_OTHER_BUILD, "a build not known matches none");
    }
    /* A player with no tag plays with everybody, unless this player's switch, "Play with PSP and PPSSPP
     * players", is off: then with nobody. */
    CHECK(nk_room_tag_compare(NULL, NULL, true) == NK_ROOM_MATCH && nk_room_tag_compare(&stock, NULL, true) == NK_ROOM_MATCH &&
              nk_room_tag_compare(NULL, &stock, true) == NK_ROOM_MATCH, "on: a player with no tag matches any");
    CHECK(nk_room_tag_compare(&stock, NULL, false) == NK_ROOM_TAGGED_ONLY &&
              nk_room_tag_compare(NULL, NULL, false) == NK_ROOM_TAGGED_ONLY, "off: no player with no tag");
    CHECK(nk_room_tag_compare(NULL, &stock, false) == NK_ROOM_OTHER_BUILD, "off: nor one whose build this game can't compare");
}

static void test_lobby_requests(void) {
    uint8_t p[NK_LOBBY_CONNECT_SIZE];
    const uint8_t group[8] = {'A', 'B', 'C', 'D', '1', '2', '3', '4'};
    CHECK(nk_lobby_connect(p, group) == 9u && p[0] == 0x02 && memcmp(p + 1, group, 8) == 0,
          "CONNECT is 02 + group");
    uint8_t b[1];
    CHECK(nk_lobby_bare(b, NK_LOBBY_PING) == 1u && b[0] == 0x00, "PING");
    CHECK(nk_lobby_bare(b, NK_LOBBY_SCAN) == 1u && b[0] == 0x04, "SCAN");
    CHECK(nk_lobby_bare(b, NK_LOBBY_DISCONNECT) == 1u && b[0] == 0x03, "DISCONNECT");
    CHECK(nk_lobby_bare(b, NK_LOBBY_LOGIN) == 0u, "LOGIN is not bare");
    CHECK(nk_lobby_bare(b, NK_LOBBY_CHAT) == 0u, "no chat is sent");
}

static void test_lobby_parse(void) {
    NkLobbyEvent ev;
    uint8_t scan[15] = {0x04, 'G', 'R', 'O', 'U', 'P', '0', '0', '1'};
    memcpy(scan + 9, k_peer, 6);
    CHECK(nk_lobby_parse(scan, 0, &ev) == NK_LOBBY_NEED_MORE, "empty");
    CHECK(nk_lobby_parse(scan, 14, &ev) == NK_LOBBY_NEED_MORE, "a SCAN one byte short");
    CHECK(nk_lobby_parse(scan, 15, &ev) == 15 && ev.kind == NK_LOBBY_SCAN &&
              memcmp(ev.group, "GROUP001", 8) == 0 && memcmp(ev.bssid, k_peer, 6) == 0,
          "SCAN: group and the group's BSSID");

    uint8_t connect[139];
    memset(connect, 0, sizeof connect);
    connect[0] = 0x02;
    memcpy(connect + 1, "Peer", 4);
    memcpy(connect + 129, k_peer, 6);
    connect[135] = 0x78;
    connect[136] = 0x56;
    connect[137] = 0x34;
    connect[138] = 0x12;
    CHECK(nk_lobby_parse(connect, 138, &ev) == NK_LOBBY_NEED_MORE, "CONNECT one byte short");
    CHECK(nk_lobby_parse(connect, 139, &ev) == 139 && ev.kind == NK_LOBBY_CONNECT &&
              strcmp(ev.nickname, "Peer") == 0 && memcmp(ev.mac, k_peer, 6) == 0 &&
              ev.peer_id == 0x12345678u,
          "CONNECT: nickname, MAC and little-endian peer id (%08x)", ev.peer_id);
    memset(connect + 1, 'x', 128);
    CHECK(nk_lobby_parse(connect, 139, &ev) == 139 && strlen(ev.nickname) == 128u &&
              ev.nickname[127] == 'x' && memcmp(ev.mac, k_peer, 6) == 0,
          "an unterminated 128-byte nickname from the server is kept whole and terminated");

    const uint8_t disconnect[5] = {0x03, 0x01, 0x00, 0x00, 0x80};
    CHECK(nk_lobby_parse(disconnect, 5, &ev) == 5 && ev.kind == NK_LOBBY_DISCONNECT &&
              ev.peer_id == 0x80000001u,
          "DISCONNECT: peer id");
    uint8_t bssid[7] = {0x06};
    memcpy(bssid + 1, k_peer, 6);
    CHECK(nk_lobby_parse(bssid, 7, &ev) == 7 && ev.kind == NK_LOBBY_CONNECT_BSSID &&
              memcmp(ev.bssid, k_peer, 6) == 0,
          "CONNECT_BSSID: the group's BSSID");
    const uint8_t done[1] = {0x05};
    CHECK(nk_lobby_parse(done, 1, &ev) == 1 && ev.kind == NK_LOBBY_SCAN_COMPLETE, "SCAN_COMPLETE");
    uint8_t chat[193];
    memset(chat, 0, sizeof chat);
    chat[0] = 0x07;
    memcpy(chat + 1, "hello", 5);
    memcpy(chat + 65, "Peer", 4);
    CHECK(nk_lobby_parse(chat, 192, &ev) == NK_LOBBY_NEED_MORE, "CHAT one byte short");
    CHECK(nk_lobby_parse(chat, 193, &ev) == 193 && ev.kind == NK_LOBBY_CHAT &&
              strcmp(ev.nickname, "Peer") == 0,
          "CHAT is used up whole");
    CHECK(nk_lobby_login_refused(chat) == NK_LOBBY_NOT_REFUSED, "a player's chat refuses nothing");

    /* Local play's refusal (#5896) is a CHAT that any client can read. */
    uint8_t no[193];
    memset(no, 0xee, sizeof no);
    CHECK(nk_lobby_login_refusal(no, NK_LOBBY_NOT_REFUSED) == 0u && no[0] == 0xeeu, "no reason, no packet");
    CHECK(nk_lobby_login_refusal(no, NK_LOBBY_REFUSED_SAME_ADDRESS) == 193u &&
              nk_lobby_parse(no, 193, &ev) == 193 && ev.kind == NK_LOBBY_CHAT &&
              strcmp(ev.nickname, "Nakagawa") == 0,
          "the refusal is a chat from Nakagawa");
    CHECK(strcmp((const char *)no + 1, "Another player in the room has the same MAC address.") == 0,
          "its text says why");
    CHECK(memcmp(no + 60, "NKLR\x01", 5) == 0 && nk_lobby_login_refused(no) == NK_LOBBY_REFUSED_SAME_ADDRESS,
          "its last five message bytes carry the reason");
    no[64] = 0x02;
    CHECK(nk_lobby_login_refused(no) == NK_LOBBY_NOT_REFUSED, "a reason of a later version is not known");
    no[64] = 0x01;
    memset(no + 1, 'x', 59);
    CHECK(nk_lobby_login_refused(no) == NK_LOBBY_NOT_REFUSED, "a chat text that reaches the mark is a text");

    const uint8_t never[3] = {0x00, 0x01, 0x08};
    for (int i = 0; i < 3; i++)
        CHECK(nk_lobby_parse(&never[i], 1, &ev) == NK_LOBBY_BAD,
              "opcode %u never comes from a server", never[i]);

    /* Two packets in one read: the first is decoded and only its bytes are used. */
    uint8_t two[16];
    memcpy(two, scan, 15);
    two[15] = 0x05;
    CHECK(nk_lobby_parse(two, 16, &ev) == 15 && nk_lobby_parse(two + 15, 1, &ev) == 1 &&
              ev.kind == NK_LOBBY_SCAN_COMPLETE,
          "back-to-back packets");
}

/* Nakagawa's mark (#5842): two spaces after the name, as a public status list shows it. */
static void test_name_mark(void) {
    char out[NK_RELAY_NICKNAME_LEN + 1u];
    uint8_t p[NK_LOBBY_LOGIN_SIZE];
    CHECK(nk_relay_name_add_mark(out, "Player") && strcmp(out, "Player  ") == 0, "the mark is two spaces");
    CHECK(nk_lobby_login(p, k_mac, out, "ULUS10000") == 144u && memcmp(p + 7, "Player  ", 8) == 0 &&
              all_zero(p + 15, 128u - 8u),
          "the login holds the marked name and zeros");
    CHECK(nk_relay_name_has_mark(out, strlen(out)), "a marked name reads as marked");
    nk_relay_name_remove_mark(out);
    CHECK(strcmp(out, "Player") == 0, "the mark comes off again");
    nk_relay_name_remove_mark(out);
    CHECK(strcmp(out, "Player") == 0, "a name with no mark stays as it is");
    nk_relay_name_remove_mark(NULL);

    /* A name that ends in spaces, like the mark, comes back as it was. */
    static const char *const names[] = {"P", "P ", "P  ", "P   ", " ", "A  B", "\xE3\x83\x8A"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) {
        CHECK(nk_relay_name_add_mark(out, names[i]) && strlen(out) == strlen(names[i]) + 2u &&
                  nk_relay_name_has_mark(out, strlen(out)),
              "name %u is marked", (unsigned)i);
        nk_relay_name_remove_mark(out);
        CHECK(strcmp(out, names[i]) == 0, "name %u comes back as it was", (unsigned)i);
    }

    /* 30 bytes are the longest name that carries it; a longer one is copied as it is. */
    char name[NK_RELAY_NICKNAME_LEN + 2u];
    for (size_t len = 29u; len <= NK_RELAY_NICKNAME_LEN; len++) {
        memset(name, 'n', len);
        name[len] = '\0';
        const bool marked = nk_relay_name_add_mark(out, name);
        CHECK(marked == (len <= 30u) && strncmp(out, name, len) == 0 &&
                  strlen(out) == len + (marked ? 2u : 0u) &&
                  nk_relay_name_has_mark(out, strlen(out)) == marked,
              "a name of %u bytes", (unsigned)len);
    }
    memset(name, 'n', sizeof name - 1u);
    name[sizeof name - 1u] = '\0';
    CHECK(!nk_relay_name_add_mark(out, name) && out[0] == '\0', "a 129-byte name is no name");
    CHECK(!nk_relay_name_add_mark(out, "") && out[0] == '\0' && !nk_relay_name_add_mark(out, NULL),
          "nor is an empty one");

    /* From a status list: a piece of a text, not terminated. */
    CHECK(nk_relay_name_has_mark("Player  </user>", 8u) && !nk_relay_name_has_mark("Player  </user>", 7u),
          "only the bytes given are read");
    CHECK(!nk_relay_name_has_mark("  ", 2u) && !nk_relay_name_has_mark("", 0u) &&
              !nk_relay_name_has_mark(NULL, 8u) && !nk_relay_name_has_mark("Player \t", 8u),
          "two spaces alone, nothing and a tab are no mark");
}

static void test_relay_init(void) {
    uint8_t p[NK_RELAY_INIT_SIZE];
    memset(p, 0xee, sizeof p);
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PDP, k_mac, 0x2b67u, NULL, 0) == 24u, "PDP init");
    const uint8_t pdp[24] = {0, 0, 0, 0, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 0, 0, 0x67, 0x2b,
                             0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(memcmp(p, pdp, 24) == 0, "PDP init bytes");
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PTP_LISTEN, k_mac, 0x2b67u, k_peer, 7) == 24u &&
              p[0] == 1 && all_zero(p + 14, 10),
          "a listen names only the local end");
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PTP_CONNECT, k_mac, 0x1001u, k_peer, 0x2002u) == 24u,
          "PTP connect init");
    const uint8_t conn[24] = {2, 0, 0, 0, 0x02, 0x11, 0x22, 0x33, 0x44, 0x55, 0, 0, 0x01, 0x10,
                              0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0, 0, 0x02, 0x20};
    CHECK(memcmp(p, conn, 24) == 0, "PTP connect init bytes");
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PTP_ACCEPT, k_mac, 1, k_peer, 2) == 24u && p[0] == 3,
          "PTP accept init");
    memset(p, 0xee, sizeof p);
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PTP_ACCEPT, k_mac, 1, NULL, 2) == 0u && p[0] == 0xee,
          "an accept needs the peer");
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PTP_CONNECT, k_mac, 1, NULL, 2) == 0u, "connect too");
    CHECK(nk_relay_init(p, (NkRelayInit)4, k_mac, 1, NULL, 0) == 0u, "no unreliable UDP form");
    CHECK(nk_relay_init(p, NK_RELAY_INIT_PDP, NULL, 1, NULL, 0) == 0u, "NULL source");
}

static void test_relay_data(void) {
    uint8_t h[NK_RELAY_PDP_HEADER_SIZE];
    CHECK(nk_relay_pdp_header(h, k_peer, 0x1234u, NK_RELAY_PDP_MAX) == 14u, "PDP header");
    const uint8_t want[14] = {0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0, 0, 0x34, 0x12,
                              0x00, 0x28, 0x00, 0x00};
    CHECK(memcmp(h, want, 14) == 0, "PDP header bytes (10240 = 0x2800)");
    CHECK(nk_relay_pdp_header(h, k_peer, 1, NK_RELAY_PDP_MAX + 1u) == 0u, "a datagram over 10 KiB");
    CHECK(nk_relay_pdp_header(h, k_peer, 1, 0u) == 14u, "an empty datagram is allowed");
    uint8_t mac[6];
    uint16_t port = 0;
    uint32_t size = 0;
    CHECK(nk_relay_parse_pdp_header(want, mac, &port, &size) && memcmp(mac, k_peer, 6) == 0 &&
              port == 0x1234u && size == 10240u,
          "PDP header round trip");
    uint8_t big[14];
    memcpy(big, want, 14);
    big[10] = 0x01;  /* 10241 */
    CHECK(!nk_relay_parse_pdp_header(big, mac, &port, &size), "a sender over 10 KiB ends the session");

    const uint8_t pc[10] = {0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0x77, 0x77, 0xb8, 0x22};
    CHECK(nk_relay_parse_ptp_connect(pc, mac, &port) && memcmp(mac, k_peer, 6) == 0 &&
              port == 0x22b8u,
          "PTP connect request: the connector's MAC and port");

    uint8_t d[4];
    CHECK(nk_relay_ptp_data_header(d, NK_RELAY_PTP_MAX) == 4u && d[0] == 0x00 && d[1] == 0xc8 &&
              d[2] == 0 && d[3] == 0,
          "PTP block size 51200 = 0xc800");
    CHECK(nk_relay_ptp_data_header(d, NK_RELAY_PTP_MAX + 1u) == 0u, "a block over 50 KiB");
    const uint8_t over[4] = {0x01, 0xc8, 0x00, 0x00};
    CHECK(!nk_relay_parse_ptp_data_header(over, &size), "a received block over 50 KiB");
    CHECK(nk_relay_parse_ptp_data_header(d, &size) && size == 51200u, "PTP size round trip");
}

static void test_ports(void) {
    CHECK(nk_relay_port_out(0, NK_RELAY_PORT_OFFSET) == 0u, "port 0 stays 0");
    CHECK(nk_relay_port_out(1000, NK_RELAY_PORT_OFFSET) == 11000u, "1000 -> 11000");
    CHECK(nk_relay_port_out(55536, NK_RELAY_PORT_OFFSET) == 65535u, "a port that wraps to 0");
    CHECK(nk_relay_port_out(60000, NK_RELAY_PORT_OFFSET) == 4464u, "a port that wraps past 0");
    CHECK(nk_relay_port_in(11000, NK_RELAY_PORT_OFFSET) == 1000u, "11000 -> 1000");
    CHECK(nk_relay_port_in(4464, NK_RELAY_PORT_OFFSET) == 60000u, "and back across the wrap");
    CHECK(nk_relay_port_in(0, NK_RELAY_PORT_OFFSET) == 0u, "port 0 comes back as 0, as it went out");
    CHECK(nk_relay_port_in(65535, NK_RELAY_PORT_OFFSET) == 55535u,
          "65535 comes back as 55535: 55536, which went out as 65535, does not round trip, as in PPSSPP");
    CHECK(NK_RELAY_LOBBY_PORT == 27312u && NK_RELAY_DATA_PORT == 27313u, "the two ports");
}

/* Hostile and short input (review of #2549 at eaebd9c1b5e9, tests 3 to 5). */
static void test_short_reads(void) {
    static const struct { uint8_t op; int need; } k_s2c[] = {
        {0x02, 139}, {0x03, 5}, {0x04, 15}, {0x05, 1}, {0x06, 7}, {0x07, 193}};
    uint8_t buf[200];
    NkLobbyEvent ev;
    for (size_t k = 0; k < sizeof k_s2c / sizeof k_s2c[0]; k++) {
        memset(buf, 0x5a, sizeof buf);
        buf[0] = k_s2c[k].op;
        for (int n = 1; n < k_s2c[k].need; n++)
            CHECK(nk_lobby_parse(buf, (size_t)n, &ev) == NK_LOBBY_NEED_MORE,
                  "opcode %u at %d of %d bytes is a short read", (unsigned)k_s2c[k].op, n, k_s2c[k].need);
        CHECK(nk_lobby_parse(buf, (size_t)k_s2c[k].need, &ev) == k_s2c[k].need,
              "opcode %u whole at %d bytes", (unsigned)k_s2c[k].op, k_s2c[k].need);
    }
    const uint8_t disconnect4[4] = {0x03, 0x01, 0x00, 0x00};
    CHECK(nk_lobby_parse(disconnect4, 4, &ev) == NK_LOBBY_NEED_MORE, "DISCONNECT one byte short");
    const uint8_t bssid6[6] = {0x06, 0x02, 0xa1, 0xb2, 0xc3, 0xd4};
    CHECK(nk_lobby_parse(bssid6, 6, &ev) == NK_LOBBY_NEED_MORE, "CONNECT_BSSID one byte short");
    for (unsigned op = 0; op < 256u; op++) {
        if (op >= 0x02u && op <= 0x07u) continue;
        const uint8_t one[1] = {(uint8_t)op};
        CHECK(nk_lobby_parse(one, 1, &ev) == NK_LOBBY_BAD, "opcode %u from a server is refused", op);
    }
}

static void test_size_fields_are_32_bits(void) {
    static const uint8_t k_sizes[3][4] = {{0x00, 0x00, 0x01, 0x00}, {0x00, 0x00, 0x00, 0x80},
                                          {0xff, 0xff, 0xff, 0xff}};
    for (size_t k = 0; k < 3; k++) {
        uint8_t h[NK_RELAY_PDP_HEADER_SIZE] = {0x02, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0, 0, 0x34, 0x12};
        memcpy(h + 10, k_sizes[k], 4);
        uint8_t mac[6] = {0x77, 0x77, 0x77, 0x77, 0x77, 0x77};
        uint16_t port = 0x7777u;
        uint32_t size = 0x77777777u;
        CHECK(!nk_relay_parse_pdp_header(h, mac, &port, &size) && mac[0] == 0x77 && port == 0x7777u &&
                  size == 0x77777777u,
              "PDP size %02x %02x %02x %02x is refused with the outputs untouched", k_sizes[k][0],
              k_sizes[k][1], k_sizes[k][2], k_sizes[k][3]);
    }
    uint32_t size = 0x77777777u;
    CHECK(!nk_relay_parse_ptp_data_header(k_sizes[0], &size) && size == 0x77777777u,
          "PTP size 00 00 01 00 (65536) is refused with the output untouched");
}

/* A CONNECT carrying values no real console holds. The codec checks only opcode and length, so
 * each is decoded as sent; the consumer validates (nk_adhoc_relay.c, known limits). */
static void test_hostile_connect(void) {
    static const uint8_t k_macs[4][6] = {{0xff, 0xff, 0xff, 0xff, 0xff, 0xff},
                                         {0x01, 0x00, 0x5e, 0x00, 0x00, 0x01},
                                         {0x00, 0x00, 0x00, 0x00, 0x00, 0x00},
                                         {0x02, 0x11, 0x22, 0x33, 0x44, 0x55}}; /* k_mac, the console's own */
    uint8_t c[139];
    NkLobbyEvent ev;
    for (size_t k = 0; k < 4; k++) {
        memset(c, 0, sizeof c);
        c[0] = 0x02;
        memcpy(c + 1, "Peer", 4);
        memcpy(c + 129, k_macs[k], 6);
        c[135] = 0x02;
        CHECK(nk_lobby_parse(c, 139, &ev) == 139 && memcmp(ev.mac, k_macs[k], 6) == 0 && ev.peer_id == 2u,
              "a CONNECT with MAC %02x:%02x:.. decodes as sent", k_macs[k][0], k_macs[k][1]);
    }
    memset(c, 0, sizeof c);
    c[0] = 0x02;
    memcpy(c + 129, k_peer, 6);
    CHECK(nk_lobby_parse(c, 139, &ev) == 139 && ev.nickname[0] == '\0',
          "a CONNECT with an empty nickname decodes as sent");
}

static void test_check_boundaries(void) {
    CHECK(nk_relay_product_ok("AZ0912345") && nk_relay_product_ok("ULUS10000"), "A-Z and 0-9");
    CHECK(!nk_relay_product_ok("@LUS10000") && !nk_relay_product_ok("[LUS10000") &&
              !nk_relay_product_ok("ULUS1000/") && !nk_relay_product_ok("ULUS1000:"),
          "the bytes either side of A-Z and 0-9 are refused");
    CHECK(!nk_relay_product_ok("ULUS1000") && !nk_relay_product_ok("ULUS100000") &&
              !nk_relay_product_ok(""),
          "eight, ten and no characters are refused");
    uint8_t *field = (uint8_t *)malloc(NK_RELAY_NICKNAME_LEN); /* exactly the field: no terminator */
    CHECK(field != NULL, "allocate a field");
    if (field) {
        memset(field, 'n', NK_RELAY_NICKNAME_LEN);
        CHECK(nk_relay_nickname_field_ok(field), "a full 128-byte field with no terminator");
        field[0] = 0u;
        CHECK(!nk_relay_nickname_field_ok(field), "a field whose first byte is zero");
        free(field);
    }
    CHECK(!nk_relay_nickname_field_ok(NULL), "no field");
    /* The field at the end of a buffer, then a guard byte the check must never read: its answer
     * is the same whatever the guard holds. */
    uint8_t guarded[NK_RELAY_NICKNAME_LEN + 1u];
    memset(guarded, 'n', NK_RELAY_NICKNAME_LEN);
    for (unsigned guard = 0; guard < 256u; guard++) {
        guarded[NK_RELAY_NICKNAME_LEN] = (uint8_t)guard;
        CHECK(nk_relay_nickname_field_ok(guarded), "a full field followed by guard byte %u", guard);
    }
}

static void test_server_parsing_and_presets(void) {
    char host[NK_ADHOC_SERVER_MAX_LEN + 1u];
    uint16_t lp = 0u, dp = 0u;
    /* The shipped servers (owner decision of 2026-11-19 on #1139): socom.cc first, the default,
       then the four ArenaAnywhere relays, and no other. */
    static const char *const shipped[] = {
        "socom.cc", "relay.arenaanywhere.site", "relay-usa.arenaanywhere.site",
        "relay-sa.arenaanywhere.site", "relay-asia.arenaanywhere.site"};
    CHECK(nk_adhoc_server_preset_count() == 5u, "five servers are shipped (got %u)",
          (unsigned)nk_adhoc_server_preset_count());
    const NkAdhocServerPreset *p0 = nk_adhoc_server_preset(0u);
    CHECK(p0 && strcmp(p0->host, NK_ADHOC_DEFAULT_SERVER) == 0 && strcmp(p0->host, "socom.cc") == 0,
          "the first shipped server is the default, socom.cc");
    for (size_t i = 0; i < sizeof(shipped) / sizeof(shipped[0]); i++) {
        const NkAdhocServerPreset *p = nk_adhoc_server_preset(i);
        CHECK(p && strcmp(p->host, shipped[i]) == 0 && p->label && p->label[0] &&
                  nk_adhoc_relay_host_ok(p->host),
              "shipped server %zu is %s, labelled, and a valid host", i, shipped[i]);
    }
    CHECK(nk_adhoc_server_preset(5u) == NULL, "no sixth preset exists");
    /* The strict host check every server name passes before it is used or shown. */
    static const char *const good_hosts[] = {"socom.cc", "a.b", "185.183.157.234", "x-1.example",
                                             "localhost", "0.0.0.0"};
    for (size_t i = 0; i < sizeof(good_hosts) / sizeof(good_hosts[0]); i++) {
        CHECK(nk_adhoc_relay_host_ok(good_hosts[i]), "host %s accepted", good_hosts[i]);
    }
    char long_label[80];
    memset(long_label, 'a', 64u);
    memcpy(long_label + 64u, ".cc", 4u);
    char long_host[NK_ADHOC_SERVER_MAX_LEN + 8u];
    for (size_t i = 0; i + 1u < sizeof(long_host); i++) long_host[i] = (i % 4u == 3u) ? '.' : 'a';
    long_host[sizeof(long_host) - 1u] = '\0';
    static const char *const bad_hosts[] = {
        NULL, "", ".", "a..b", ".a", "a.", "-a.cc", "a-.cc", "a.-cc", "a_b.cc", "a b.cc", "a\tb",
        "a\x01.cc", "1.2.3", "1.2.3.4.5", "256.1.1.1", "01.2.3.4", "1.2.3.04", "[::1]", "::1",
        "user@host", "host:1", "h\xc3\xa9.cc", "http://x.cc"};
    for (size_t i = 0; i < sizeof(bad_hosts) / sizeof(bad_hosts[0]); i++) {
        CHECK(!nk_adhoc_relay_host_ok(bad_hosts[i]), "bad host %zu refused", i);
    }
    CHECK(!nk_adhoc_relay_host_ok(long_label), "a 64-byte label is refused");
    CHECK(!nk_adhoc_relay_host_ok(long_host), "a host longer than the field is refused");
    CHECK(!nk_adhoc_relay_parse_server("aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa.cc",
                                       host, sizeof host, &lp, &dp),
          "a server spec whose host fails the host check is refused");
    CHECK(nk_adhoc_relay_parse_server("socom.cc", host, sizeof host, &lp, &dp) &&
              strcmp(host, "socom.cc") == 0 && lp == NK_RELAY_LOBBY_PORT &&
              dp == NK_RELAY_DATA_PORT,
          "bare host selects default ports");
    CHECK(nk_adhoc_relay_parse_server("127.0.0.1:41001", host, sizeof host, &lp, &dp) &&
              strcmp(host, "127.0.0.1") == 0 && lp == 41001u && dp == NK_RELAY_DATA_PORT,
          "host:port overrides lobby port");
    CHECK(nk_adhoc_relay_parse_server("127.0.0.1:41001,41002", host, sizeof host, &lp, &dp) &&
              strcmp(host, "127.0.0.1") == 0 && lp == 41001u && dp == 41002u,
          "host:lobby,data overrides both ports");
    static const char *const bad[] = {"", " ", "socom.cc/path", "socom..cc", "-bad.cc",
                                      "socom.cc:0", "socom.cc:70000", "socom.cc:1234,0",
                                      "user@socom.cc", NULL};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        CHECK(!nk_adhoc_relay_parse_server(bad[i], host, sizeof host, &lp, &dp),
              "invalid server spec %zu refused", i);
    }
}

/* #1139, review of 2026-11-20 ("is it tested how custom servers are shown?"): every form a
   player may type for their own server is accepted with the host and ports it names, the
   longest host included, and every refused one is refused with its reason in words. */
static void test_own_server_forms_and_reasons(void) {
    char host[NK_ADHOC_SERVER_MAX_LEN + 1u];
    char longest[NK_ADHOC_SERVER_MAX_LEN + 1u];
    char too_long[NK_ADHOC_SERVER_MAX_LEN + 2u];
    uint16_t lp = 0u, dp = 0u;
    /* 127 bytes: two 63-byte labels around a dot. */
    memset(longest, 'a', 63u);
    longest[63] = '.';
    memset(longest + 64, 'b', 63u);
    longest[127] = '\0';
    memcpy(too_long, longest, 127u);
    too_long[127] = 'b';
    too_long[128] = '\0';
    static const struct {
        const char *spec;
        const char *host;
        uint16_t lobby;
        uint16_t data;
    } good[] = {
        {"relay.example.org", "relay.example.org", 27312u, 27313u},
        {"relay.example.org:40000", "relay.example.org", 40000u, 27313u},
        {"relay.example.org:40000,40001", "relay.example.org", 40000u, 40001u},
        {"192.0.2.10", "192.0.2.10", 27312u, 27313u},
        {"192.0.2.10:1,65535", "192.0.2.10", 1u, 65535u},
    };
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
        CHECK(nk_adhoc_relay_parse_server(good[i].spec, host, sizeof host, &lp, &dp) &&
                  strcmp(host, good[i].host) == 0 && lp == good[i].lobby && dp == good[i].data &&
                  nk_adhoc_relay_server_problem(good[i].spec) == NULL,
              "own server %s is accepted as %s, ports %u and %u", good[i].spec, good[i].host,
              (unsigned)good[i].lobby, (unsigned)good[i].data);
    }
    CHECK(nk_adhoc_relay_parse_server(longest, host, sizeof host, &lp, &dp) &&
              strcmp(host, longest) == 0 && nk_adhoc_relay_server_problem(longest) == NULL,
          "the longest host (127 bytes) is accepted whole");
    static const struct {
        const char *spec;
        const char *reason; /* a part of the reason */
    } refused[] = {
        {"", "empty"},
        {"relay.example.org extra", "a space"},
        {"relay.\x01example.org", "a control character"},
        {"relay.example.org\x7f", "a control character"},
        {"relay.\xE2\x80\xAE" "gro.elpmaxe", "bidirectional"},
        {"\xE2\x81\xA6relay.example.org", "bidirectional"},
        {"rel\xC3\xA9.example.org", "outside A to Z"},
        {"http://relay.example.org", "scheme"},
        {"relay.example.org/adhoc", "a path"},
        {"relay.example.org:0", "a port"},
        {"relay.example.org:65536", "a port"},
        {"relay.example.org:40000,0", "a port"},
        {"relay.example.org:", "a port"},
        {"relay..example.org", "the host"},
        {"user@relay.example.org", "the host"},
        {":40000", "the host"},
    };
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        const char *why = nk_adhoc_relay_server_problem(refused[i].spec);
        CHECK(!nk_adhoc_relay_parse_server(refused[i].spec, host, sizeof host, &lp, &dp) &&
                  why != NULL && strstr(why, refused[i].reason) != NULL,
              "own server %zu is refused because %s (got: %s)", i, refused[i].reason,
              why ? why : "accepted");
    }
    CHECK(nk_adhoc_relay_server_problem(NULL) != NULL &&
              strstr(nk_adhoc_relay_server_problem(too_long), "longer than 127") != NULL,
          "NULL and a 128-byte host are refused, the long one as too long");
}

/* Launcher protocol #5830. The ID and group widths and build tag come from
 * nk_adhoc_relay.h and docs/ONLINE_FEATURES.md, Same game in a room. */
static void test_invite(void) {
    static const char good[] = "nakagawa://invite/v1?disc=ULUS12345&build=0123456789abcdef"
                               "&server=socom.cc&room=ABC&from=A%20B";
    static const char *bad[] = {
        "--launch", "\" --launch", "a b", "a\nb", "nakagawa://invite/v2?",
        "&server=user:password@host", "&server=example.org:65536", "&server=x:0",
        "&server=x:01", "&server=x:27312", "&server=X", "&home=127.0.0.1",
        "&home=8.8.8.8", "&home=192.168.1.2/24", "&room=123456789", "&room=../",
        "&from=%", "&from=%0", "&from=%00", "&from=%0A", "&from=%7F", "&from=%C2%80",
        "&from=%E2%80%AE", "&from=%D8%9C", "&from=%E2%81%A6", "&from=%FF",
        "&from=%41", "&from=%2F", "&from=A&from=B", "&extra=y", "&from=a b",
        "&from=123456789012345678901234567890123"
    };
    NkInvite in;
    char link[NK_INVITE_CAP], out[NK_INVITE_CAP];
    CHECK(!nk_invite_parse(good, &in) && !strcmp(in.sender, "A B"), "decode");
    CHECK(!nk_invite_write(&in, out) && !strcmp(out, good), "encode");
    for (size_t cut = 0; cut < sizeof(good) - 1; ++cut) {
        memcpy(link, good, cut);
        link[cut] = 0;
        /* The sender is optional. Even an empty one keeps its field. */
        if (cut < (size_t)(strstr(good, "&from=") - good) + strlen("&from="))
            CHECK(nk_invite_parse(link, &in), "short invite %zu", cut);
    }
    in.disc[0] = '1';
    CHECK(!strcmp(nk_invite_write(&in, out), "The disc ID is invalid."), "disc");
    in.disc[0] = 'U';
    in.build[15] = 0;
    CHECK(!strcmp(nk_invite_write(&in, out), "The build ID is invalid."), "build");
    CHECK(!nk_invite_parse(good, &in), "restore");
    in.home = true;
    strcpy(in.server, "192.168.1.2");
    strcpy(in.sender, "Zo\xc3\xab");
    CHECK(!nk_invite_write(&in, out) && strstr(out, "&home=192.168.1.2&room=ABC&from=Zo%C3%AB")
          && !nk_invite_parse(out, &in) && in.home, "home and UTF-8");
    for (size_t i = 0; i < sizeof(bad) / sizeof(*bad); ++i) {
        const char *start = good;
        const char *end = "";
        if (*bad[i] == '&') {
            start = strstr(good, !strncmp(bad[i], "&room", 5) ? "&room" :
                                 !strncmp(bad[i], "&from", 5) ? "&from" : "&server");
            end = strstr(start + 1, "&");
        }
        snprintf(link, sizeof(link), "%.*s%s%s", (int)(start - good), good, bad[i], end ? end : "");
        CHECK(nk_invite_parse(link, &in), "refuse %zu", i);
    }
    static char huge[1024 * 1024 + 1];
    memset(huge, 'x', sizeof(huge) - 1);
    CHECK(nk_invite_parse(huge, &in), "too long");
    unsigned seed = 1;
    for (int i = 0; i < 1000000; ++i) {
        memcpy(link, good, sizeof(good));
        seed = seed * 1664525u + 1013904223u;
        size_t n = i % 2 ? seed % sizeof(link) : 1;
        for (size_t j = 0; j < n; ++j) {
            seed = seed * 1664525u + 1013904223u;
            link[i % 2 ? j : seed % sizeof(good)] = (char)(seed >> 24);
        }
        link[i % 2 ? n : sizeof(good)] = 0;
        if (!nk_invite_parse(link, &in))
            CHECK(!nk_invite_write(&in, out) && !strcmp(out, link), "unique spelling");
    }
}

int main(void) {
    test_invite();
    test_sizes();
    test_login();
    test_room_tag();
    test_lobby_requests();
    test_lobby_parse();
    test_name_mark();
    test_relay_init();
    test_relay_data();
    test_ports();
    test_short_reads();
    test_size_fields_are_32_bits();
    test_hostile_connect();
    test_check_boundaries();
    test_own_server_forms_and_reasons();
    test_server_parsing_and_presets();
    if (g_failures) {
        fprintf(stderr, "test_nk_adhoc_relay: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_nk_adhoc_relay: PASS\n");
    return 0;
}
