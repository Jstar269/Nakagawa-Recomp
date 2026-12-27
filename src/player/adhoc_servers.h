/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef NK_PLAYER_ADHOC_SERVERS_H
#define NK_PLAYER_ADHOC_SERVERS_H

/* The ad hoc server list for Online play (#1139; owner decisions of 2026-11-19).
 *
 * The server picker shows the shipped servers (nk_adhoc_server_preset), then PPSSPP's public list
 * of ad hoc servers. That list is downloaded over HTTPS from NK_ADHOC_LIST_URL only after the user
 * turned Online play on (chose TURN ON on the Online play card), and only when the user opens the
 * picker or chooses Refresh in it: never at start, never in the background, never while Online
 * play is off. The download goes through the player's HTTPS transport (package_builder.h, WinHTTP
 * on Windows, which checks the certificate against the system's trust store); where the player has
 * no HTTPS transport the live list is unavailable by name. When the live list is unavailable, the
 * copy shipped with the player is shown instead (nk_adhoc_list_load_shipped). The downloaded list
 * is kept for the player session only, never written to disk.
 *
 * The list is untrusted input. It is bounded (NK_ADHOC_LIST_MAX_BYTES, NK_ADHOC_LIST_MAX_ENTRIES),
 * parsed with the project's JSON reader, and each entry is checked: the host by
 * nk_adhoc_relay_host_ok, the name and place for length, control characters and bidirectional
 * overrides. Only servers whose data_mode is "AemuPostoffice" are kept: in PPSSPP (Core/HLE/
 * sceNetAdhoc.cpp at 3bc60270eae3069f13dfbfdb7292a7e1375de6f6) that value alone turns on the
 * aemu_postoffice data relay, and the relay is the only protocol this client speaks (a P2P server
 * runs the lobby only). This reading of data_mode is PPSSPP-derived, not PSP-measured. Entries marked
 * "hidden" are skipped, as PPSSPP's picker does. Every entry dropped is named in one log line. No
 * other field is read: the icon, web page, status page and Discord links are never fetched or shown.
 * An entry never connects by itself: picking one makes it the selected server, and the Online play
 * card names its exact host before the first connection to it. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "nk_adhoc_relay.h"
#include "package_builder.h"

#ifdef __cplusplus
extern "C" {
#endif

#define NK_ADHOC_LIST_HOST "metadata.ppsspp.org"
#define NK_ADHOC_LIST_URL "https://" NK_ADHOC_LIST_HOST "/adhoc-servers.json"
#define NK_ADHOC_LIST_USER_AGENT "NakagawaRecomp/OnlinePlay"
#define NK_ADHOC_LIST_MAX_BYTES (64u * 1024u)
#define NK_ADHOC_LIST_MAX_ENTRIES 64u
#define NK_ADHOC_LIST_NAME_MAX 64u
#define NK_ADHOC_LIST_LOCATION_MAX 48u

typedef struct NkAdhocListEntry {
    char host[NK_ADHOC_SERVER_MAX_LEN + 1u];
    char name[NK_ADHOC_LIST_NAME_MAX + 1u];
    char location[NK_ADHOC_LIST_LOCATION_MAX + 1u];
} NkAdhocListEntry;

typedef struct NkAdhocServerList {
    NkAdhocListEntry entries[NK_ADHOC_LIST_MAX_ENTRIES];
    size_t count;
    size_t dropped; /* entries refused or past the cap, each named in the log */
} NkAdhocServerList;

typedef enum NkAdhocListStatus {
    NK_ADHOC_LIST_OK = 0,
    NK_ADHOC_LIST_OFF,              /* Online play is off: nothing was fetched */
    NK_ADHOC_LIST_UNSUPPORTED,      /* this build has no HTTPS transport */
    NK_ADHOC_LIST_NO_CLIENT,        /* nothing was sent: the system's libcurl can't be used (Linux) */
    NK_ADHOC_LIST_LOCAL_CURL,       /* nothing was sent: a libcurl file is beside the executable */
    NK_ADHOC_LIST_UNREACHABLE,      /* the request or the download failed, or an HTTP error */
    NK_ADHOC_LIST_REDIRECT_REFUSED, /* the answer came from another host */
    NK_ADHOC_LIST_TOO_LARGE,
    NK_ADHOC_LIST_MALFORMED,        /* not the list's JSON form */
    NK_ADHOC_LIST_EMPTY,            /* no entry passed the checks */
    NK_ADHOC_LIST_NO_MEMORY
} NkAdhocListStatus;

/* One line of the log: an entry dropped and why, or the list refused and why. */
typedef void (*NkAdhocListLogFn)(void *context, const char *line);

/* A short sentence for the picker: "Live list unavailable: ..." and so on. */
const char *nk_adhoc_list_status_text(NkAdhocListStatus status);

/* Reads a list in PPSSPP's form ({"servers": [ ... ]}) from text[0..len). Fills out with the
 * entries that pass the checks, in their order, and logs each one dropped. Returns OK, MALFORMED,
 * TOO_LARGE, EMPTY or NO_MEMORY; out is always left consistent (count 0 on refusal). */
NkAdhocListStatus nk_adhoc_list_parse(const char *text, size_t len, NkAdhocServerList *out,
                                      NkAdhocListLogFn log, void *log_context);

/* The copy shipped with the player: the relay entries of PPSSPP's assets/adhoc-servers.json at
 * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6 (name, host, location and data_mode only), read
 * through nk_adhoc_list_parse. */
NkAdhocListStatus nk_adhoc_list_load_shipped(NkAdhocServerList *out, NkAdhocListLogFn log,
                                             void *log_context);

/* Whether this build has a transport for the live list: `transport`, a test's or NULL, else
 * `native`, the player's own. Without one (#4954) the shipped list is used, and the consent card
 * and the picker say so instead of naming the list's host. It is not whether a request would
 * succeed: a transport may still find no HTTPS library when it is first used. */
bool nk_adhoc_list_has_transport(PackageHttpOpen transport, PackageHttpOpen native);

/* nk_adhoc_list_has_transport with the player's own native transport. */
bool nk_adhoc_list_downloadable(PackageHttpOpen transport);

/* Downloads and reads the live list. online_play_on is the user's Online play setting: false
 * returns NK_ADHOC_LIST_OFF before any transport is touched. A NULL transport selects the player's
 * native HTTPS transport; tests pass a fake one. Blocks: call it from a worker thread. */
NkAdhocListStatus nk_adhoc_list_fetch(PackageHttpOpen transport, void *transport_context,
                                      bool online_play_on, NkAdhocServerList *out,
                                      NkAdhocListLogFn log, void *log_context);

/* ---- How many people are playing (#5842) -----------------------------------------------------
 *
 * Many servers of PPSSPP's list publish a status file. It counts everyone on the server, whatever
 * they play on. While Online play is on, the launcher asks the selected server for it while the
 * library or a game's page is open (NkAdhocCountBoard says when). Only the addresses shipped here
 * are asked, all https://. Nothing is sent but the GET and its user agent.
 *
 * The file comes from a stranger and holds players' names. It is bounded in size and time and read
 * strictly: a count that is negative, not a whole number or absurd refuses the whole file. The
 * reader passes over every room and player name, and only counts the names that carry Nakagawa's mark
 * (nk_adhoc_relay.h): a report holds counts alone, and no log line quotes the file. */
#define NK_ADHOC_STATUS_MAX_BYTES (512u * 1024u)
#define NK_ADHOC_STATUS_MAX_GAMES 8192u      /* games in one file */
#define NK_ADHOC_STATUS_MAX_PLAYERS 1000000u /* in a game and in the file */
#define NK_ADHOC_STATUS_TIMEOUT_MS 8000u     /* a server's whole answer */
#define NK_ADHOC_STATUS_INTERVAL_MS 300000u  /* a server is asked at most this often */
#define NK_ADHOC_STATUS_RETRY_MS 600000u     /* and this long after an answer that failed */
/* A count older than this is not "now": the next answer has the time to come first. */
#define NK_ADHOC_STATUS_KEEP_MS (NK_ADHOC_STATUS_INTERVAL_MS + 2u * NK_ADHOC_STATUS_TIMEOUT_MS)

typedef enum NkAdhocStatusFormat {
    NK_ADHOC_STATUS_XML = 1, /* <prometheus usercount><game name usercount><group><user> */
    NK_ADHOC_STATUS_JSON     /* {"games": [{"name", "usercount", "game_ids", "groups"}]} */
} NkAdhocStatusFormat;

/* Where a server says how many people are playing, and in which of the two public forms. */
typedef struct NkAdhocStatusSource {
    const char *server; /* the relay server */
    NkAdhocStatusFormat format;
    const char *host; /* the status address's host, the only one that may answer */
    const char *url;
} NkAdhocStatusSource;

typedef enum NkAdhocStatusResult {
    NK_ADHOC_STATUS_OK = 0,
    NK_ADHOC_STATUS_OFF,         /* Online play is off: nothing was asked */
    NK_ADHOC_STATUS_UNREACHABLE, /* no transport, no answer, an HTTP error or a failed read */
    NK_ADHOC_STATUS_REDIRECTED,  /* the answer came from another host */
    NK_ADHOC_STATUS_TOO_LARGE,
    NK_ADHOC_STATUS_STOPPED,     /* the caller's keep_going said no: too slow, or not wanted */
    NK_ADHOC_STATUS_MALFORMED,   /* cut off, or not one of the two forms */
    NK_ADHOC_STATUS_NO_MEMORY
} NkAdhocStatusResult;

/* For the developer log, never shown to the player. */
const char *nk_adhoc_status_result_name(NkAdhocStatusResult result);

/* The games known to meet online, each with its regions (s_title_groups in adhoc_servers.c). */
#define NK_ADHOC_TITLE_GROUPS 1u

/* What one status file says. */
typedef struct NkAdhocStatusReport {
    uint32_t players;                       /* of all games, known or not */
    uint32_t nakagawa;                      /* of those, the names listed with Nakagawa's mark */
    uint32_t titles[NK_ADHOC_TITLE_GROUPS]; /* of each known game */
} NkAdhocStatusReport;

/* The shipped status address of `server`, or NULL when it has none or names its own ports. */
const NkAdhocStatusSource *nk_adhoc_status_source_for(const char *server);

/* Reads text[0..len) into out, which is all 0 unless the answer is OK. */
NkAdhocStatusResult nk_adhoc_status_parse(NkAdhocStatusFormat format, const char *text, size_t len,
                                          NkAdhocStatusReport *out);

/* Asked before the request and between reads; false ends it. */
typedef bool (*NkAdhocKeepGoing)(void *context);

/* Downloads and reads one status file; online_play_on false touches no transport. A NULL transport
 * selects the player's own, which `cancel` (may be NULL) can end while it waits. Blocks: call it
 * from a worker thread. */
NkAdhocStatusResult nk_adhoc_status_fetch(PackageHttpOpen transport, void *transport_context,
                                          PackageHttpCancel *cancel, bool online_play_on,
                                          const NkAdhocStatusSource *source,
                                          NkAdhocKeepGoing keep_going, void *keep_going_context,
                                          NkAdhocStatusReport *out);

/* The selected server, when each server may be asked next, and what each last said. */
typedef struct NkAdhocCountServer {
    const NkAdhocStatusSource *source; /* NULL: free */
    uint64_t next_ms;                  /* not asked before this */
    bool answered;                     /* report holds the last good one */
    uint64_t answered_ms;
    NkAdhocStatusReport report;
} NkAdhocCountServer;

typedef struct NkAdhocCountBoard {
    NkAdhocCountServer servers[8];
    NkAdhocCountServer *selected; /* NULL: a server without a count */
} NkAdhocCountBoard;

/* Makes `server` the selected one. A server picked again keeps what it said and when it may be
 * asked. With no place free, one that may be asked again gives way; without one, nothing is asked. */
void nk_adhoc_counts_select(NkAdhocCountBoard *board, const char *server, uint64_t now_ms);

/* The address to ask now, or NULL. It then counts as asked. */
const NkAdhocStatusSource *nk_adhoc_counts_ask(NkAdhocCountBoard *board, uint64_t now_ms);

/* Notes an answer from `source`, NULL for one that failed. */
void nk_adhoc_counts_answer(NkAdhocCountBoard *board, const NkAdhocStatusSource *source,
                            const NkAdhocStatusReport *report, uint64_t now_ms);

/* Forgets every count, but not when each server may be asked: turning Online play off and on asks
 * none again early. */
void nk_adhoc_counts_clear(NkAdhocCountBoard *board);

/* What the selected server last said, or NULL while it has no count. */
const NkAdhocStatusReport *nk_adhoc_counts_now(const NkAdhocCountBoard *board, uint64_t now_ms);

/* How many people play the disc's game, its other regions included; 0 for a game that is not one of
 * the known ones. */
uint32_t nk_adhoc_status_players(const NkAdhocStatusReport *report, const char *disc_id);

/* The console ID Online play sends (#1139; owner decision of 2026-11-19): the random WLAN MAC
 * address the runtime made for this installation the first time a game asked for it, kept in the
 * registry overlay <user data root>/registry/system.json ("console": {"wlan_mac_hex": ...}). It
 * is never the PC's hardware address. "New console ID" replaces only that value with a new random
 * one (first octet's two low bits clear, as the runtime makes it) and leaves every other byte of
 * the file as it was, the OpenPSID included. The file is untrusted: it is bounded (1 MiB, the
 * runtime's own limit), read with the project's JSON reader, and changed only when it holds one
 * wlan_mac_hex in the form the runtime writes; the new file is written beside it and renamed over
 * it. The player refuses the change while a game runs, since the runtime keeps the file's values
 * in memory and writes them back. */
#define NK_CONSOLE_ID_HEX_LEN 12u

typedef enum NkConsoleIdStatus {
    NK_CONSOLE_ID_OK = 0,
    NK_CONSOLE_ID_NONE,        /* no file or no console ID yet: made the first time a game asks */
    NK_CONSOLE_ID_UNREADABLE,  /* the file exists but cannot be read, or is over 1 MiB */
    NK_CONSOLE_ID_UNEXPECTED,  /* not the form the runtime writes: left as it is */
    NK_CONSOLE_ID_NO_RANDOM,   /* the system's random source failed */
    NK_CONSOLE_ID_WRITE_FAILED /* the new file could not be written; the old one stays */
} NkConsoleIdStatus;

const char *nk_adhoc_console_id_status_text(NkConsoleIdStatus status);
/* <root><sep>registry<sep>system.json; false when it does not fit. */
bool nk_adhoc_console_registry_path(const char *user_data_root, char *out, size_t out_size);
/* Reads the console ID as 12 lower-case hex digits. */
NkConsoleIdStatus nk_adhoc_console_id_read(const char *registry_path,
                                           char out_hex[NK_CONSOLE_ID_HEX_LEN + 1u]);
/* Replaces it with a new random one, returned in new_hex. */
NkConsoleIdStatus nk_adhoc_console_id_renew(const char *registry_path,
                                            char new_hex[NK_CONSOLE_ID_HEX_LEN + 1u]);
/* "02:1a:2b:3c:4d:5e" from 12 hex digits; false for anything else. */
bool nk_adhoc_console_id_display(const char *hex, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* NK_PLAYER_ADHOC_SERVERS_H */
