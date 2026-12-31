/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* The Online play server list and console ID (#1139): adhoc_servers.h says what each reads,
   from where and when. */

#include "adhoc_servers.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_json.h"
#include "nk_platform.h"

#define NK_ADHOC_LIST_READ_CHUNK 4096u

/* The relay entries of PPSSPP's assets/adhoc-servers.json at
 * 3bc60270eae3069f13dfbfdb7292a7e1375de6f6 (all 22 are "AemuPostoffice"; none is hidden), with
 * only the four fields this player reads. Non-ASCII place names are JSON escapes. */
static const char s_shipped_json[] =
    "{\"servers\":[\n"
    "{\"name\":\"Socom Adhoc Server\",\"host\":\"socom.cc\",\"location\":\"France\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Madness Gaming Network\",\"host\":\"psp.mgn.pub\",\"location\":\"Alaska USA\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"EA Nation Hub\",\"host\":\"eahub.eu\",\"location\":\"France\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Psi-Hate\",\"host\":\"psi-hate.com\",\"location\":\"Minnesota USA\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Relay Brasileiro\",\"host\":\"jpa36a7.glddns.com\",\"location\":\"S\\u00e3o Paulo Brazil\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"ArenaAnywhere SA\",\"host\":\"relay-sa.arenaanywhere.site\",\"location\":\"South Africa\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"ArenaAnywhere EU\",\"host\":\"relay.arenaanywhere.site\",\"location\":\"Europe\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"ArenaAnywhere US\",\"host\":\"relay-usa.arenaanywhere.site\",\"location\":\"US\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"ArenaAnywhere Asia\",\"host\":\"relay-asia.arenaanywhere.site\",\"location\":\"Singapore\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Saya Akan Lawan! (beta)\",\"host\":\"sayaakanlawan.my.id\",\"location\":\"Indonesia\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Games Nexus\",\"host\":\"adhoc.gamesnexus.ovh\",\"location\":\"Milan Italy\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"CVN-Play\",\"host\":\"cvn-play.top\",\"location\":\"China\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"NT Arena Brasil\",\"host\":\"ntarena.duckdns.org\",\"location\":\"Brazil\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Lason Club Manila Server\",\"host\":\"38.54.80.95\",\"location\":\"Manila, Philippines\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Neko PSP\",\"host\":\"cat.wjg.jp\",\"location\":\"Japan\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Sprawl Relay - Brazil\",\"host\":\"brazil-01.sprawl-relay.link\",\"location\":\"Brazil\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"PSP Brasil\",\"host\":\"pspbrasil.duckdns.org\",\"location\":\"S\\u00e3o Paulo, Brazil\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Jeddah Relay - Middle East\",\"host\":\"jeddah-relay.ddns.net\",\"location\":\"Jeddah, Saudi Arabia\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Alpha Adhoc Server\",\"host\":\"140.245.237.12\",\"location\":\"India\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"aemu_postoffice test server\",\"host\":\"185.183.157.234\",\"location\":\"Germany\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"Andexplaystream\",\"host\":\"psp.andexplaystream.online\",\"location\":\"Jakarta, Indonesia\",\"data_mode\":\"AemuPostoffice\"},\n"
    "{\"name\":\"SWAENET\",\"host\":\"132.226.189.224\",\"location\":\"Mumbai,India\",\"data_mode\":\"AemuPostoffice\"}\n"
    "]}\n";

/* The https:// status addresses of the servers above, from PPSSPP's public list
 * (metadata.ppsspp.org/adhoc-servers.json) as it stood on 2026-12-24. The others publish none, or
 * plain HTTP only. */
static const NkAdhocStatusSource s_shipped_status[] = {
    {"socom.cc", NK_ADHOC_STATUS_XML, "www.socom.cc",
     "https://www.socom.cc/status.xml"},
    {"psp.mgn.pub", NK_ADHOC_STATUS_JSON, "po.mgn.pub",
     "https://po.mgn.pub/"},
    {"eahub.eu", NK_ADHOC_STATUS_JSON, "adhoc.eahub.eu",
     "https://adhoc.eahub.eu/data.json"},
    {"relay-sa.arenaanywhere.site", NK_ADHOC_STATUS_JSON, "relay-sa.arenaanywhere.site",
     "https://relay-sa.arenaanywhere.site/data.json"},
    {"relay.arenaanywhere.site", NK_ADHOC_STATUS_JSON, "relay.arenaanywhere.site",
     "https://relay.arenaanywhere.site/data.json"},
    {"relay-asia.arenaanywhere.site", NK_ADHOC_STATUS_JSON, "relay-asia.arenaanywhere.site",
     "https://relay-asia.arenaanywhere.site/data.json"},
    {"adhoc.gamesnexus.ovh", NK_ADHOC_STATUS_JSON, "adhoc.gamesnexus.ovh",
     "https://adhoc.gamesnexus.ovh/data.json"},
    {"cvn-play.top", NK_ADHOC_STATUS_JSON, "adhoc.cvn-play.top",
     "https://adhoc.cvn-play.top/data.json"},
    {"cat.wjg.jp", NK_ADHOC_STATUS_JSON, "cat.wjg.jp",
     "https://cat.wjg.jp/data.json"},
    {"brazil-01.sprawl-relay.link", NK_ADHOC_STATUS_JSON, "status-brazil-01.sprawl-relay.link",
     "https://status-brazil-01.sprawl-relay.link?format=aemu"},
    {"pspbrasil.duckdns.org", NK_ADHOC_STATUS_JSON, "pspbrasil.duckdns.org",
     "https://pspbrasil.duckdns.org/data.json"},
    {"132.226.189.224", NK_ADHOC_STATUS_JSON, "132.226.189.224",
     "https://132.226.189.224/data.json"},
};

const char *nk_adhoc_list_status_text(NkAdhocListStatus status) {
    switch (status) {
    case NK_ADHOC_LIST_OK: return "Live list from PPSSPP.";
    case NK_ADHOC_LIST_OFF: return "Live list not fetched: Online play is off.";
    case NK_ADHOC_LIST_UNSUPPORTED:
        return "Live list unavailable: this version has no secure web connection.";
    /* The transport looks for libcurl once per run, so both need a restart. */
    case NK_ADHOC_LIST_NO_CLIENT:
        return "Live list unavailable: Nakagawa couldn't load libcurl 7.66 or newer. Install or update it "
               "from your system's packages, then restart Nakagawa.";
    case NK_ADHOC_LIST_LOCAL_CURL:
        return "Live list unavailable: a libcurl file is beside the Nakagawa executable. Remove it, "
               "then restart Nakagawa.";
    case NK_ADHOC_LIST_UNREACHABLE: return "Live list unavailable: the list couldn't be downloaded.";
    case NK_ADHOC_LIST_REDIRECT_REFUSED:
        return "Live list refused: it was sent from another host.";
    case NK_ADHOC_LIST_TOO_LARGE: return "Live list refused: the list is too large.";
    case NK_ADHOC_LIST_MALFORMED: return "Live list refused: it can't be read.";
    case NK_ADHOC_LIST_EMPTY: return "Live list refused: no server in it passed the checks.";
    case NK_ADHOC_LIST_NO_MEMORY: return "Live list unavailable: out of memory.";
    }
    return "Live list unavailable.";
}

static void list_log(NkAdhocListLogFn log, void *context, const char *fmt, ...) {
    char line[256];
    va_list args;
    if (!log) return;
    va_start(args, fmt);
    vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    log(context, line);
}

/* A name or place the picker may show: at most max bytes, and no C0 or C1 control, DEL, or
   bidirectional mark or override (U+061C, U+200E, U+200F, U+202A-U+202E, U+2066-U+2069), which
   could make it read differently from its bytes. The parser has already checked the UTF-8. */
static const char *display_text_problem(const char *text, size_t max) {
    const unsigned char *s = (const unsigned char *)text;
    size_t len = strlen(text);
    if (len > max) return "is too long";
    for (size_t i = 0; i < len; i++) {
        if (s[i] < 0x20u || s[i] == 0x7fu) return "holds a control character";
        if (s[i] == 0xc2u && i + 1u < len && s[i + 1u] >= 0x80u && s[i + 1u] <= 0x9fu)
            return "holds a control character";
        if (s[i] == 0xd8u && i + 1u < len && s[i + 1u] == 0x9cu)
            return "holds a bidirectional mark";
        if (s[i] == 0xe2u && i + 2u < len) {
            const unsigned char b1 = s[i + 1u], b2 = s[i + 2u];
            if ((b1 == 0x80u && (b2 == 0x8eu || b2 == 0x8fu || (b2 >= 0xaau && b2 <= 0xaeu))) ||
                (b1 == 0x81u && b2 >= 0xa6u && b2 <= 0xa9u))
                return "holds a bidirectional mark";
        }
    }
    return NULL;
}

/* An optional string member: absent is "", any other type is a problem. */
static bool optional_string(const NkJsonNode *entry, const char *key, const char **out) {
    const NkJsonNode *node = nk_json_obj_get(entry, key);
    *out = "";
    if (!node) return true;
    if (!nk_json_is_string(node)) return false;
    *out = nk_json_get_string(node);
    return *out != NULL;
}

NkAdhocListStatus nk_adhoc_list_parse(const char *text, size_t len, NkAdhocServerList *out,
                                      NkAdhocListLogFn log, void *log_context) {
    char err[128];
    NkJsonNode *root;
    const NkJsonNode *servers;
    size_t total;
    if (!out) return NK_ADHOC_LIST_MALFORMED;
    memset(out, 0, sizeof(*out));
    if (!text) return NK_ADHOC_LIST_MALFORMED;
    if (len > NK_ADHOC_LIST_MAX_BYTES) {
        list_log(log, log_context, "online play: server list refused: %zu bytes, over the %u-byte cap",
                 len, NK_ADHOC_LIST_MAX_BYTES);
        return NK_ADHOC_LIST_TOO_LARGE;
    }
    if (!nk_json_validate_utf8((const uint8_t *)text, len)) {
        list_log(log, log_context, "online play: server list refused: it is not UTF-8");
        return NK_ADHOC_LIST_MALFORMED;
    }
    /* A string holding \u0000 would end early in a C string, so it could read as something it
       is not; the whole list is refused instead. Each byte is inside the checked span. */
    for (size_t i = 0; i + 6u <= len; i++) {
        if (text[i] == '\\' && memcmp(text + i + 1u, "u0000", 5u) == 0) {
            list_log(log, log_context, "online play: server list refused: a string holds \\u0000");
            return NK_ADHOC_LIST_MALFORMED;
        }
    }
    err[0] = '\0';
    root = nk_json_parse(text, len, err, sizeof(err));
    if (!root) {
        list_log(log, log_context, "online play: server list refused: %s",
                 err[0] ? err : "not JSON");
        return NK_ADHOC_LIST_MALFORMED;
    }
    servers = nk_json_is_object(root) ? nk_json_obj_get(root, "servers") : NULL;
    if (!servers || !nk_json_is_array(servers)) {
        list_log(log, log_context, "online play: server list refused: no \"servers\" array");
        nk_json_free(root);
        return NK_ADHOC_LIST_MALFORMED;
    }
    total = nk_json_array_count(servers);
    for (size_t i = 0; i < total; i++) {
        const NkJsonNode *entry = nk_json_array_get(servers, i);
        const NkJsonNode *host_node, *hidden_node;
        const char *name = "", *location = "", *mode = "", *problem = NULL;
        bool hidden = false;
        if (out->count >= NK_ADHOC_LIST_MAX_ENTRIES) {
            out->dropped += total - i;
            list_log(log, log_context,
                     "online play: server list entries %zu to %zu dropped: past the %u-entry cap",
                     i, total - 1u, NK_ADHOC_LIST_MAX_ENTRIES);
            break;
        }
        if (!entry || !nk_json_is_object(entry)) {
            problem = "is not an object";
        } else if (!(host_node = nk_json_obj_get(entry, "host")) || !nk_json_is_string(host_node) ||
                   !nk_adhoc_relay_host_ok(nk_json_get_string(host_node))) {
            problem = "has no valid host name";
        } else if (!optional_string(entry, "name", &name) ||
                   !optional_string(entry, "location", &location) ||
                   !optional_string(entry, "data_mode", &mode)) {
            problem = "has a name, location or data_mode that is not a string";
        } else if ((hidden_node = nk_json_obj_get(entry, "hidden")) != NULL &&
                   !nk_json_get_bool(hidden_node, &hidden)) {
            problem = "has a hidden flag that is not true or false";
        } else if (hidden) {
            problem = "is marked hidden";
        } else if (strcmp(mode, "AemuPostoffice") != 0) {
            problem = "is a lobby-only (P2P) server; this player speaks the relay only";
        } else {
            const char *name_problem = display_text_problem(name, NK_ADHOC_LIST_NAME_MAX);
            const char *place_problem = display_text_problem(location, NK_ADHOC_LIST_LOCATION_MAX);
            if (name_problem) problem = name_problem;
            else if (place_problem) problem = place_problem;
        }
        if (!problem) {
            const char *host = nk_json_get_string(host_node);
            for (size_t j = 0; j < out->count; j++) {
                if (strcmp(out->entries[j].host, host) == 0) problem = "repeats an earlier host";
            }
            if (!problem) {
                NkAdhocListEntry *e = &out->entries[out->count++];
                snprintf(e->host, sizeof(e->host), "%s", host);
                snprintf(e->name, sizeof(e->name), "%s", name[0] ? name : host);
                snprintf(e->location, sizeof(e->location), "%s", location);
                continue;
            }
        }
        out->dropped++;
        list_log(log, log_context, "online play: server list entry %zu dropped: it %s", i, problem);
    }
    nk_json_free(root);
    if (out->count == 0u) {
        list_log(log, log_context, "online play: server list refused: no entry passed the checks");
        return NK_ADHOC_LIST_EMPTY;
    }
    return NK_ADHOC_LIST_OK;
}

/* A request the transport did not open: nothing was sent (there is no libcurl it can use, for one),
 * the list's host answered with an HTTP error, or the request failed. The picker's sentence is the
 * same for the last two; the log says which it was, with the HTTPS client's own reason where it
 * gives one. */
static NkAdhocListStatus list_unopened(const PackageHttpResponse *response, NkAdhocListLogFn log,
                                       void *log_context) {
    NkAdhocListStatus status = NK_ADHOC_LIST_UNREACHABLE;
    if (response->refused && strcmp(response->refused, PACKAGE_HTTP_REFUSED_NO_CLIENT) == 0) {
        status = NK_ADHOC_LIST_NO_CLIENT;
    } else if (response->refused &&
               strcmp(response->refused, PACKAGE_HTTP_REFUSED_LOCAL_CURL) == 0) {
        status = NK_ADHOC_LIST_LOCAL_CURL;
    }
    if (response->refused) {
        list_log(log, log_context, "online play: live server list unavailable: nothing was sent: %s",
                 response->refused);
    } else if (response->http_status != 0) {
        list_log(log, log_context, "online play: live server list unavailable: %s answered HTTP %d",
                 NK_ADHOC_LIST_HOST, response->http_status);
    } else {
        list_log(log, log_context, "online play: live server list unavailable: the request to %s failed%s%s",
                 NK_ADHOC_LIST_HOST, response->failure ? ": " : "",
                 response->failure ? response->failure : "");
    }
    return status;
}

NkAdhocListStatus nk_adhoc_list_load_shipped(NkAdhocServerList *out, NkAdhocListLogFn log,
                                             void *log_context) {
    return nk_adhoc_list_parse(s_shipped_json, sizeof(s_shipped_json) - 1u, out, log, log_context);
}

bool nk_adhoc_list_has_transport(PackageHttpOpen transport, PackageHttpOpen native) {
    return transport != NULL || native != NULL;
}

bool nk_adhoc_list_downloadable(PackageHttpOpen transport) {
    return nk_adhoc_list_has_transport(transport, package_builder_native_transport());
}

NkAdhocListStatus nk_adhoc_list_fetch(PackageHttpOpen transport, void *transport_context,
                                      bool online_play_on, NkAdhocServerList *out,
                                      NkAdhocListLogFn log, void *log_context) {
    static const PackageHttpOptions options = { NK_ADHOC_LIST_USER_AGENT, NULL };
    PackageHttpResponse response;
    char *buffer = NULL;
    size_t used = 0u;
    NkAdhocListStatus status;
    if (out) memset(out, 0, sizeof(*out));
    if (!out) return NK_ADHOC_LIST_MALFORMED;
    if (!online_play_on) return NK_ADHOC_LIST_OFF;
    if (!transport) {
        transport = package_builder_native_transport();
        transport_context = (void *)&options;
    }
    if (!transport) {
        list_log(log, log_context, "online play: live server list unavailable: no HTTPS transport "
                                   "in this build; the shipped list is used");
        return NK_ADHOC_LIST_UNSUPPORTED;
    }
    memset(&response, 0, sizeof(response));
    if (!transport(transport_context, NK_ADHOC_LIST_URL, NK_ADHOC_LIST_HOST, &response)) {
        return list_unopened(&response, log, log_context);
    }
    /* The bytes count only if they came from the list host, whatever redirects were followed. */
    if (!response.final_url || !package_builder_url_allowed(response.final_url, NK_ADHOC_LIST_HOST)) {
        if (response.close) response.close(response.context);
        list_log(log, log_context, "online play: live server list refused: it was sent from "
                                   "another host");
        return NK_ADHOC_LIST_REDIRECT_REFUSED;
    }
    if (response.has_content_length && response.content_length > NK_ADHOC_LIST_MAX_BYTES) {
        if (response.close) response.close(response.context);
        list_log(log, log_context, "online play: live server list refused: %llu bytes announced, "
                                   "over the %u-byte cap",
                 (unsigned long long)response.content_length, NK_ADHOC_LIST_MAX_BYTES);
        return NK_ADHOC_LIST_TOO_LARGE;
    }
    if (!package_http_type_matches(&response, "application/json")) {
        if (response.close) response.close(response.context);
        list_log(log, log_context, "online play: unexpected server list Content-Type");
        return NK_ADHOC_LIST_MALFORMED;
    }
    buffer = (char *)malloc(NK_ADHOC_LIST_MAX_BYTES + 1u);
    if (!buffer) {
        if (response.close) response.close(response.context);
        return NK_ADHOC_LIST_NO_MEMORY;
    }
    status = NK_ADHOC_LIST_OK;
    for (;;) {
        unsigned char chunk[NK_ADHOC_LIST_READ_CHUNK];
        size_t got = 0u;
        if (!response.read || !response.read(response.context, chunk, sizeof(chunk), &got)) {
            list_log(log, log_context, "online play: live server list unavailable: the download "
                                       "from %s failed", NK_ADHOC_LIST_HOST);
            status = NK_ADHOC_LIST_UNREACHABLE;
            break;
        }
        if (got == 0u) break;
        if (got > sizeof(chunk) || got > NK_ADHOC_LIST_MAX_BYTES - used) {
            list_log(log, log_context, "online play: live server list refused: over the %u-byte cap",
                     NK_ADHOC_LIST_MAX_BYTES);
            status = NK_ADHOC_LIST_TOO_LARGE;
            break;
        }
        memcpy(buffer + used, chunk, got);
        used += got;
    }
    if (response.close) response.close(response.context);
    if (status == NK_ADHOC_LIST_OK && response.has_content_length && used != response.content_length) {
        list_log(log, log_context, "online play: server list length mismatch");
        status = NK_ADHOC_LIST_UNREACHABLE;
    }
    if (status == NK_ADHOC_LIST_OK) {
        buffer[used] = '\0';
        status = nk_adhoc_list_parse(buffer, used, out, log, log_context);
    }
    free(buffer);
    return status;
}

/* ---- how many people are playing (#5842) --------------------------------------------------- */

/* A game's discs that meet online, and the names that mean this game and no other PSP game. The
 * discs and the first name are those of PPSSPP's ad hoc server (Core/HLE/proAdhocServer.cpp, its
 * productids and crosslinks, which join UCJS10101 and UCES01420 to UCUS98701); the other names, and
 * the two serials of the Japanese disc's other editions, are Redump's. */
static const struct {
    const char *discs[5];
    const char *names[4];
} s_title_groups[NK_ADHOC_TITLE_GROUPS] = {
    {{"UCUS98701", "UCES01420", "UCJS10101", "UCAS40293", "UCJS18049"},
     {"Everybody's Tennis", "Hot Shots Tennis: Get a Grip", "Hot Shots Tennis - Get a Grip",
      "Minna no Tennis Portable"}},
};
#define TITLE_GROUP_DISCS (sizeof(s_title_groups[0].discs) / sizeof(s_title_groups[0].discs[0]))
#define TITLE_GROUP_NAMES (sizeof(s_title_groups[0].names) / sizeof(s_title_groups[0].names[0]))

const char *nk_adhoc_status_result_name(NkAdhocStatusResult result) {
    switch (result) {
    case NK_ADHOC_STATUS_OK: return "read";
    case NK_ADHOC_STATUS_OFF: return "not asked: Online play is off";
    case NK_ADHOC_STATUS_UNREACHABLE: return "no answer";
    case NK_ADHOC_STATUS_REDIRECTED: return "refused: sent from another host";
    case NK_ADHOC_STATUS_TOO_LARGE: return "refused: too large";
    case NK_ADHOC_STATUS_STOPPED: return "stopped: too slow, or no longer wanted";
    case NK_ADHOC_STATUS_MALFORMED: return "refused: not a status file this player can read";
    case NK_ADHOC_STATUS_NO_MEMORY: return "out of memory";
    }
    return "unknown";
}

const NkAdhocStatusSource *nk_adhoc_status_source_for(const char *server) {
    for (size_t i = 0; server && i < sizeof(s_shipped_status) / sizeof(s_shipped_status[0]); i++) {
        if (strcmp(s_shipped_status[i].server, server) == 0) return &s_shipped_status[i];
    }
    return NULL;
}

/* The known game with this disc ID or, for by_name, this title or disc ID: PPSSPP's server writes the
   disc ID in place of a name it does not have. NK_ADHOC_TITLE_GROUPS when it is none of them. */
static size_t title_group(const char *text, bool by_name) {
    for (size_t g = 0; g < NK_ADHOC_TITLE_GROUPS; g++) {
        for (size_t i = 0; i < TITLE_GROUP_DISCS; i++) {
            const char *disc = s_title_groups[g].discs[i];
            if (disc && strcmp(disc, text) == 0) return g;
        }
        for (size_t i = 0; by_name && i < TITLE_GROUP_NAMES; i++) {
            const char *name = s_title_groups[g].names[i];
            if (name && strcmp(name, text) == 0) return g;
        }
    }
    return NK_ADHOC_TITLE_GROUPS;
}

static bool report_add(NkAdhocStatusReport *out, size_t group, uint32_t players) {
    if (players > NK_ADHOC_STATUS_MAX_PLAYERS - out->players) return false;
    out->players += players;
    if (group < NK_ADHOC_TITLE_GROUPS) out->titles[group] += players;
    return true;
}

/* A count in digits alone: no sign, space, point or exponent. */
static bool count_text(const char *text, size_t len, uint32_t *out) {
    uint32_t value = 0u;
    if (len == 0u || len > 7u) return false;
    for (size_t i = 0; i < len; i++) {
        if (text[i] < '0' || text[i] > '9') return false;
        value = value * 10u + (uint32_t)(text[i] - '0');
    }
    *out = value;
    return value <= NK_ADHOC_STATUS_MAX_PLAYERS;
}

static bool count_json(const NkJsonNode *node, uint32_t *out) {
    int64_t value = 0;
    if (node && nk_json_is_string(node)) {
        const char *text = nk_json_get_string(node);
        return text && count_text(text, strlen(text), out);
    }
    if (!node || !nk_json_is_number(node) || !nk_json_get_int64(node, &value) || value < 0 ||
        value > (int64_t)NK_ADHOC_STATUS_MAX_PLAYERS) {
        return false;
    }
    *out = (uint32_t)value;
    return true;
}

/* For what held players' names. */
static void wipe(char *text, size_t len) {
    volatile char *p = text;
    while (len--) *p++ = 0;
}

/* The names in a game's "groups": [{"users": [{"name"}]}] that carry Nakagawa's mark. The file's
   counts don't depend on them, so a group or user of another form is only passed over. */
static uint32_t marked_json(const NkJsonNode *groups) {
    uint32_t marked = 0u;
    for (size_t i = 0; i < nk_json_array_count(groups); i++) {
        const NkJsonNode *group = nk_json_array_get(groups, i);
        const NkJsonNode *users = nk_json_is_object(group) ? nk_json_obj_get(group, "users") : NULL;
        for (size_t k = 0; k < nk_json_array_count(users); k++) {
            const NkJsonNode *user = nk_json_array_get(users, k);
            const NkJsonNode *name = nk_json_is_object(user) ? nk_json_obj_get(user, "name") : NULL;
            const char *text = nk_json_is_string(name) ? nk_json_get_string(name) : NULL;
            if (text && nk_relay_name_has_mark(text, strlen(text))) marked++;
        }
    }
    return marked;
}

/* {"games": [{"name", "usercount", "game_ids": [...], "groups": [...]}]} */
static NkAdhocStatusResult parse_status_json(const char *text, size_t len,
                                             NkAdhocStatusReport *out) {
    NkAdhocStatusResult result = NK_ADHOC_STATUS_OK;
    const NkJsonNode *games;
    /* The reader's message can quote the file, so it is not asked for. */
    NkJsonNode *root = nk_json_parse(text, len, NULL, 0u);
    if (!root) return NK_ADHOC_STATUS_MALFORMED;
    games = nk_json_is_object(root) ? nk_json_obj_get(root, "games") : NULL;
    if (!games || !nk_json_is_array(games)) result = NK_ADHOC_STATUS_MALFORMED;
    else if (nk_json_array_count(games) > NK_ADHOC_STATUS_MAX_GAMES)
        result = NK_ADHOC_STATUS_TOO_LARGE;
    for (size_t i = 0; result == NK_ADHOC_STATUS_OK && i < nk_json_array_count(games); i++) {
        const NkJsonNode *game = nk_json_array_get(games, i);
        const NkJsonNode *name, *ids, *groups;
        size_t group = NK_ADHOC_TITLE_GROUPS;
        uint32_t players = 0u;
        if (!game || !nk_json_is_object(game)) {
            result = NK_ADHOC_STATUS_MALFORMED;
            break;
        }
        name = nk_json_obj_get(game, "name");
        ids = nk_json_obj_get(game, "game_ids");
        groups = nk_json_obj_get(game, "groups");
        if (!name || !nk_json_is_string(name) || (ids && !nk_json_is_array(ids)) ||
            (groups && !nk_json_is_array(groups)) ||
            !count_json(nk_json_obj_get(game, "usercount"), &players)) {
            result = NK_ADHOC_STATUS_MALFORMED;
            break;
        }
        for (size_t k = 0; result == NK_ADHOC_STATUS_OK && ids && k < nk_json_array_count(ids);
             k++) {
            const NkJsonNode *id = nk_json_array_get(ids, k);
            const char *disc_id = id && nk_json_is_string(id) ? nk_json_get_string(id) : NULL;
            if (!disc_id) result = NK_ADHOC_STATUS_MALFORMED;
            else if (group == NK_ADHOC_TITLE_GROUPS) group = title_group(disc_id, false);
        }
        if (group == NK_ADHOC_TITLE_GROUPS) group = title_group(nk_json_get_string(name), true);
        const uint32_t marked = marked_json(groups);
        if (marked > players) result = NK_ADHOC_STATUS_MALFORMED;
        if (result == NK_ADHOC_STATUS_OK && !report_add(out, group, players))
            result = NK_ADHOC_STATUS_MALFORMED;
        if (result == NK_ADHOC_STATUS_OK) out->nakagawa += marked;
    }
    nk_json_free(root);
    return result;
}

/* The XML form, read by hand: tags, their "name" and "usercount", and nothing else. A document type
   or CDATA is refused, so there is no entity to expand. */
typedef struct {
    const char *at;
    const char *end;
} XmlText;

typedef struct {
    const char *text;
    size_t len;
} XmlSpan;

typedef struct {
    XmlSpan tag, name, usercount; /* text NULL: the tag has no such attribute */
    bool closing, empty;
} XmlTag;

static bool xml_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

static void xml_skip_space(XmlText *x) {
    while (x->at < x->end && xml_space(*x->at)) x->at++;
}

static bool xml_starts(const XmlText *x, const char *with) {
    const size_t n = strlen(with);
    return (size_t)(x->end - x->at) >= n && memcmp(x->at, with, n) == 0;
}

/* Past the next `mark`; false when the text ends first. */
static bool xml_skip_past(XmlText *x, const char *mark) {
    for (; x->at < x->end; x->at++) {
        if (xml_starts(x, mark)) {
            x->at += strlen(mark);
            return true;
        }
    }
    return false;
}

static XmlSpan xml_word(XmlText *x) {
    XmlSpan span = {x->at, 0u};
    while (x->at < x->end && ((*x->at >= 'a' && *x->at <= 'z') || (*x->at >= 'A' && *x->at <= 'Z') ||
                              (*x->at >= '0' && *x->at <= '9') || *x->at == '_' || *x->at == '-' ||
                              *x->at == ':' || *x->at == '.')) {
        x->at++;
    }
    span.len = (size_t)(x->at - span.text);
    return span;
}

static bool xml_is(XmlSpan span, const char *word) {
    return span.text && span.len == strlen(word) && memcmp(span.text, word, span.len) == 0;
}

/* One tag, from its '<' to past its '>'. */
static bool xml_tag(XmlText *x, XmlTag *out) {
    memset(out, 0, sizeof(*out));
    x->at++;
    if (x->at < x->end && *x->at == '/') {
        out->closing = true;
        x->at++;
    }
    out->tag = xml_word(x);
    if (out->tag.len == 0u) return false;
    for (;;) {
        const char *before = x->at;
        XmlSpan key, value;
        XmlSpan *keep;
        char quote;
        xml_skip_space(x);
        if (x->at >= x->end) return false;
        if (*x->at == '>') {
            x->at++;
            return true;
        }
        if (out->closing) return false;
        if (xml_starts(x, "/>")) {
            x->at += 2;
            out->empty = true;
            return true;
        }
        if (x->at == before) return false; /* attributes stand apart */
        key = xml_word(x);
        xml_skip_space(x);
        if (key.len == 0u || x->at >= x->end || *x->at != '=') return false;
        x->at++;
        xml_skip_space(x);
        if (x->at >= x->end || (*x->at != '"' && *x->at != '\'')) return false;
        quote = *x->at++;
        value.text = x->at;
        while (x->at < x->end && *x->at != quote) {
            if (*x->at == '<') return false;
            x->at++;
        }
        if (x->at >= x->end) return false;
        value.len = (size_t)(x->at - value.text);
        x->at++;
        keep = xml_is(key, "name") ? &out->name : xml_is(key, "usercount") ? &out->usercount : NULL;
        if (keep) {
            if (keep->text) return false; /* said twice */
            *keep = value;
        }
    }
}

/* A name with the five entities XML has, and its length. One too long is cut, and then matches
   nothing in the title table and carries no mark: those names are all shorter. */
static size_t xml_name(XmlSpan span, char *out, size_t out_size) {
    static const struct {
        const char *entity;
        char is;
    } entities[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''}};
    XmlText x = {span.text, span.text + span.len};
    size_t n = 0u;
    while (x.at < x.end && n + 1u < out_size) {
        size_t taken = 1u;
        char c = *x.at;
        for (size_t i = 0; c == '&' && i < sizeof(entities) / sizeof(entities[0]); i++) {
            if (xml_starts(&x, entities[i].entity)) {
                c = entities[i].is;
                taken = strlen(entities[i].entity);
                break;
            }
        }
        out[n++] = c;
        x.at += taken;
    }
    out[n] = '\0';
    return n;
}

static NkAdhocStatusResult parse_status_xml(const char *text, size_t len,
                                            NkAdhocStatusReport *out) {
    static const char *const levels[] = {"prometheus", "game", "group", "user"};
    const size_t level_count = sizeof(levels) / sizeof(levels[0]);
    XmlText x = {text, text + len};
    size_t depth = 0u; /* open elements */
    uint32_t games = 0u;
    uint32_t game_players = 0u, game_marked = 0u;
    char user_name[2u * NK_RELAY_MARKED_NAME_MAX] = {0};
    size_t user_name_length = 0u;
    bool done = false; /* the root element has closed */
    if (xml_starts(&x, "\xEF\xBB\xBF")) x.at += 3;
    for (;;) {
        XmlTag tag;
        if (depth == level_count) {
            /* A player's name may be split by comments; classify it at the closing tag. */
            XmlSpan span = {x.at, 0u};
            while (x.at < x.end && *x.at != '<') x.at++;
            span.len = (size_t)(x.at - span.text);
            user_name_length += xml_name(span, user_name + user_name_length,
                                         sizeof(user_name) - user_name_length);
        } else {
            xml_skip_space(&x);
        }
        if (x.at >= x.end) return done ? NK_ADHOC_STATUS_OK : NK_ADHOC_STATUS_MALFORMED;
        if (*x.at != '<') return NK_ADHOC_STATUS_MALFORMED;
        if (xml_starts(&x, "<?") || xml_starts(&x, "<!--")) {
            const char *mark = xml_starts(&x, "<?") ? "?>" : "-->";
            x.at += 2;
            if (!xml_skip_past(&x, mark)) return NK_ADHOC_STATUS_MALFORMED;
            continue;
        }
        if (!xml_tag(&x, &tag)) return NK_ADHOC_STATUS_MALFORMED;
        if (tag.closing) {
            if (depth == 0u || !xml_is(tag.tag, levels[depth - 1u]))
                return NK_ADHOC_STATUS_MALFORMED;
            if (depth == level_count) {
                if (nk_relay_name_has_mark(user_name, user_name_length)) {
                    game_marked++;
                    out->nakagawa++;
                }
                wipe(user_name, sizeof(user_name));
                user_name_length = 0u;
            }
            if (depth == 2u && game_marked > game_players)
                return NK_ADHOC_STATUS_MALFORMED;
            done = --depth == 0u;
            continue;
        }
        if (done || depth == level_count || !xml_is(tag.tag, levels[depth]))
            return NK_ADHOC_STATUS_MALFORMED;
        if (depth < 3u) { /* everything but a player has a count */
            uint32_t players = 0u;
            if (!tag.usercount.text ||
                !count_text(tag.usercount.text, tag.usercount.len, &players)) {
                return NK_ADHOC_STATUS_MALFORMED;
            }
            if (depth == 1u) {
                char name[128];
                if (!tag.name.text) return NK_ADHOC_STATUS_MALFORMED;
                if (++games > NK_ADHOC_STATUS_MAX_GAMES) return NK_ADHOC_STATUS_TOO_LARGE;
                xml_name(tag.name, name, sizeof(name));
                if (!report_add(out, title_group(name, true), players))
                    return NK_ADHOC_STATUS_MALFORMED;
                game_players = players;
                game_marked = 0u;
            }
        }
        if (depth == 3u) user_name_length = 0u;
        if (depth == 1u && tag.empty && game_marked > game_players)
            return NK_ADHOC_STATUS_MALFORMED;
        if (!tag.empty) depth++;
        else if (depth == 0u) done = true;
    }
}

NkAdhocStatusResult nk_adhoc_status_parse(NkAdhocStatusFormat format, const char *text, size_t len,
                                          NkAdhocStatusReport *out) {
    NkAdhocStatusResult result = NK_ADHOC_STATUS_MALFORMED;
    if (!out) return NK_ADHOC_STATUS_MALFORMED;
    memset(out, 0, sizeof(*out));
    if (!text || len == 0u) return NK_ADHOC_STATUS_MALFORMED;
    if (len > NK_ADHOC_STATUS_MAX_BYTES) return NK_ADHOC_STATUS_TOO_LARGE;
    /* The JSON reader exposes decoded strings as C strings. Reject NUL before a prefix can
       become a plausible count or name; a doubled slash is just a literal backslash. */
    for (size_t i = 0u; i < len; i++) {
        if (text[i] == '\0') return NK_ADHOC_STATUS_MALFORMED;
        if (format == NK_ADHOC_STATUS_JSON && text[i] == '\\' && i + 1u < len) {
            if (i + 5u < len && text[i + 1u] == 'u' &&
                memcmp(text + i + 2u, "0000", 4u) == 0)
                return NK_ADHOC_STATUS_MALFORMED;
            i++;
        }
    }
    if (format == NK_ADHOC_STATUS_XML) {
        result = parse_status_xml(text, len, out);
    } else if (format == NK_ADHOC_STATUS_JSON) {
        /* A nickname cut inside a character is not UTF-8. Nakagawa's mark and every name in the
           title table are ASCII, so other bytes stand as '?' instead of refusing the file. */
        char *plain = (char *)malloc(len);
        if (!plain) return NK_ADHOC_STATUS_NO_MEMORY;
        for (size_t i = 0; i < len; i++) plain[i] = (unsigned char)text[i] < 0x80u ? text[i] : '?';
        result = parse_status_json(plain, len, out);
        wipe(plain, len);
        free(plain);
    }
    if (result != NK_ADHOC_STATUS_OK) memset(out, 0, sizeof(*out));
    if (result == NK_ADHOC_STATUS_OK && out->nakagawa > out->players) {
        result = NK_ADHOC_STATUS_MALFORMED;
        memset(out, 0, sizeof(*out));
    }
    return result;
}

NkAdhocStatusResult nk_adhoc_status_fetch(PackageHttpOpen transport, void *transport_context,
                                          PackageHttpCancel *cancel, bool online_play_on,
                                          const NkAdhocStatusSource *source,
                                          NkAdhocKeepGoing keep_going, void *keep_going_context,
                                          NkAdhocStatusReport *out) {
    PackageHttpOptions options = {NK_ADHOC_LIST_USER_AGENT, cancel};
    PackageHttpResponse response;
    NkAdhocStatusResult result = NK_ADHOC_STATUS_OK;
    char *buffer = NULL;
    size_t used = 0u;
    if (!source || !out) return NK_ADHOC_STATUS_MALFORMED;
    memset(out, 0, sizeof(*out));
    if (!online_play_on) return NK_ADHOC_STATUS_OFF;
    if (keep_going && !keep_going(keep_going_context)) return NK_ADHOC_STATUS_STOPPED;
    if (!transport) {
        transport = package_builder_native_transport();
        transport_context = &options;
    }
    if (!transport) return NK_ADHOC_STATUS_UNREACHABLE;
    memset(&response, 0, sizeof(response));
    if (!transport(transport_context, source->url, source->host, &response)) {
        return keep_going && !keep_going(keep_going_context) ? NK_ADHOC_STATUS_STOPPED
                                                             : NK_ADHOC_STATUS_UNREACHABLE;
    }
    if (!response.final_url || !package_builder_url_allowed(response.final_url, source->host)) {
        result = NK_ADHOC_STATUS_REDIRECTED;
    } else if (response.has_content_length &&
               response.content_length > NK_ADHOC_STATUS_MAX_BYTES) {
        result = NK_ADHOC_STATUS_TOO_LARGE;
    } else if ((buffer = (char *)malloc(NK_ADHOC_STATUS_MAX_BYTES)) == NULL) {
        result = NK_ADHOC_STATUS_NO_MEMORY;
    }
    while (result == NK_ADHOC_STATUS_OK) {
        unsigned char chunk[NK_ADHOC_LIST_READ_CHUNK];
        size_t got = 0u;
        bool read;
        if (keep_going && !keep_going(keep_going_context)) {
            result = NK_ADHOC_STATUS_STOPPED;
            break;
        }
        read = response.read && response.read(response.context, chunk, sizeof(chunk), &got);
        if (!read) result = NK_ADHOC_STATUS_UNREACHABLE;
        else if (got == 0u) break;
        else if (got > sizeof(chunk) || got > NK_ADHOC_STATUS_MAX_BYTES - used)
            result = NK_ADHOC_STATUS_TOO_LARGE;
        else {
            memcpy(buffer + used, chunk, got);
            used += got;
        }
        wipe((char *)chunk, sizeof(chunk));
    }
    if (response.close) response.close(response.context);
    if (result == NK_ADHOC_STATUS_OK && response.has_content_length &&
        used != response.content_length)
        result = NK_ADHOC_STATUS_UNREACHABLE;
    if (result == NK_ADHOC_STATUS_OK) result = nk_adhoc_status_parse(source->format, buffer, used, out);
    if (buffer) wipe(buffer, used);
    free(buffer);
    return result;
}

uint32_t nk_adhoc_status_players(const NkAdhocStatusReport *report, const char *disc_id) {
    const size_t group = report && disc_id ? title_group(disc_id, false) : NK_ADHOC_TITLE_GROUPS;
    return group < NK_ADHOC_TITLE_GROUPS ? report->titles[group] : 0u;
}

void nk_adhoc_counts_select(NkAdhocCountBoard *board, const char *server, uint64_t now_ms) {
    const NkAdhocStatusSource *source = nk_adhoc_status_source_for(server);
    NkAdhocCountServer *place = NULL;
    board->selected = NULL;
    if (!source) return;
    for (size_t i = 0; i < sizeof(board->servers) / sizeof(board->servers[0]); i++) {
        NkAdhocCountServer *held = &board->servers[i];
        if (held->source == source) {
            board->selected = held;
            return;
        }
        if (!held->source) {
            if (!place || place->source) place = held;
        } else if (!place && now_ms >= held->next_ms) {
            place = held;
        }
    }
    if (!place) return;
    memset(place, 0, sizeof(*place));
    place->source = source;
    board->selected = place;
}

const NkAdhocStatusSource *nk_adhoc_counts_ask(NkAdhocCountBoard *board, uint64_t now_ms) {
    if (!board->selected || now_ms < board->selected->next_ms) return NULL;
    board->selected->next_ms = now_ms + NK_ADHOC_STATUS_INTERVAL_MS;
    return board->selected->source;
}

void nk_adhoc_counts_answer(NkAdhocCountBoard *board, const NkAdhocStatusSource *source,
                            const NkAdhocStatusReport *report, uint64_t now_ms) {
    for (size_t i = 0; source && i < sizeof(board->servers) / sizeof(board->servers[0]); i++) {
        NkAdhocCountServer *server = &board->servers[i];
        if (server->source != source) continue;
        if (report) {
            server->report = *report;
            server->answered = true;
            server->answered_ms = now_ms;
        } else {
            server->answered = false;
            server->next_ms = now_ms + NK_ADHOC_STATUS_RETRY_MS;
        }
    }
}

void nk_adhoc_counts_clear(NkAdhocCountBoard *board) {
    for (size_t i = 0; i < sizeof(board->servers) / sizeof(board->servers[0]); i++)
        board->servers[i].answered = false;
}

const NkAdhocStatusReport *nk_adhoc_counts_now(const NkAdhocCountBoard *board, uint64_t now_ms) {
    const NkAdhocCountServer *server = board ? board->selected : NULL;
    return server && server->answered && now_ms - server->answered_ms < NK_ADHOC_STATUS_KEEP_MS
               ? &server->report : NULL;
}

/* ---- console ID ---------------------------------------------------------------------------- */

#define NK_CONSOLE_REGISTRY_MAX_BYTES (1024u * 1024u) /* the runtime's SREG_OVERLAY_MAX_BYTES */

static const char k_hex_digits[] = "0123456789abcdef";

const char *nk_adhoc_console_id_status_text(NkConsoleIdStatus status) {
    switch (status) {
    case NK_CONSOLE_ID_OK: return "New console ID made.";
    case NK_CONSOLE_ID_NONE:
        return "No console ID yet: it is made the first time a game asks for it.";
    case NK_CONSOLE_ID_UNREADABLE:
        return "Console ID not changed: the console profile file cannot be read.";
    case NK_CONSOLE_ID_UNEXPECTED:
        return "Console ID not changed: the console profile file is not in the expected form.";
    case NK_CONSOLE_ID_NO_RANDOM:
        return "Console ID not changed: Nakagawa couldn't get random data from the system.";
    case NK_CONSOLE_ID_WRITE_FAILED:
        return "Console ID not changed: the new console profile file could not be written.";
    }
    return "Console ID not changed.";
}

bool nk_adhoc_console_registry_path(const char *user_data_root, char *out, size_t out_size) {
    const char sep = nk_platform_path_separator();
    int w;
    if (!out || out_size == 0u) return false;
    out[0] = '\0';
    if (!user_data_root || !user_data_root[0]) return false;
    w = snprintf(out, out_size, "%s%cregistry%csystem.json", user_data_root, sep, sep);
    if (w <= 0 || (size_t)w >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

static int hex_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* 12 hex digits whose first octet has its two low bits clear (the runtime's rule). */
static bool console_mac_hex_ok(const char *hex) {
    for (size_t i = 0; i < NK_CONSOLE_ID_HEX_LEN; i++)
        if (hex_value(hex[i]) < 0) return false;
    return hex[NK_CONSOLE_ID_HEX_LEN] == '\0' && (hex_value(hex[1]) & 0x3) == 0;
}

static bool console_psid_hex_ok(const char *hex) {
    bool nonzero = false;
    for (size_t i = 0; i < 32u; i++) {
        const int v = hex_value(hex[i]);
        if (v < 0) return false;
        nonzero = nonzero || v != 0;
    }
    return hex[32] == '\0' && nonzero;
}

/* Reads the file (bounded) into a NUL-terminated buffer. */
static NkConsoleIdStatus console_file_read(const char *path, char **out, size_t *len_out) {
    FILE *f;
    char *buf;
    size_t got;
    int failed;
    *out = NULL;
    *len_out = 0u;
    if (!path || !path[0] || !nk_platform_file_exists(path)) return NK_CONSOLE_ID_NONE;
    f = nk_fopen_utf8(path, "rb");
    if (!f) return NK_CONSOLE_ID_UNREADABLE;
    buf = (char *)malloc((size_t)NK_CONSOLE_REGISTRY_MAX_BYTES + 1u);
    if (!buf) {
        fclose(f);
        return NK_CONSOLE_ID_UNREADABLE;
    }
    got = fread(buf, 1u, (size_t)NK_CONSOLE_REGISTRY_MAX_BYTES + 1u, f);
    failed = ferror(f);
    fclose(f);
    if (failed || got > NK_CONSOLE_REGISTRY_MAX_BYTES) {
        free(buf);
        return NK_CONSOLE_ID_UNREADABLE;
    }
    buf[got] = '\0';
    *out = buf;
    *len_out = got;
    return NK_CONSOLE_ID_OK;
}

/* The console ID the text holds, checked as the runtime checks it: NONE when the file has no
   "console" object yet (the runtime adds one the first time a game asks), UNEXPECTED for any
   other shape. */
static NkConsoleIdStatus console_id_from_text(const char *text, size_t len,
                                              char out_hex[NK_CONSOLE_ID_HEX_LEN + 1u]) {
    char err[96];
    NkJsonNode *root;
    const NkJsonNode *console;
    NkConsoleIdStatus status = NK_CONSOLE_ID_UNEXPECTED;
    out_hex[0] = '\0';
    if (memchr(text, '\0', len) != NULL || !nk_json_validate_utf8((const uint8_t *)text, len))
        return NK_CONSOLE_ID_UNEXPECTED;
    root = nk_json_parse(text, len, err, sizeof(err));
    if (!root) return NK_CONSOLE_ID_UNEXPECTED;
    console = nk_json_is_object(root) ? nk_json_obj_get(root, "console") : NULL;
    if (nk_json_is_object(root) && !console) {
        status = NK_CONSOLE_ID_NONE;
    } else if (console && nk_json_is_object(console)) {
        const NkJsonNode *mac = nk_json_obj_get(console, "wlan_mac_hex");
        const NkJsonNode *psid = nk_json_obj_get(console, "open_psid_hex");
        const char *mac_text = mac && nk_json_is_string(mac) ? nk_json_get_string(mac) : NULL;
        const char *psid_text = psid && nk_json_is_string(psid) ? nk_json_get_string(psid) : NULL;
        if (mac_text && psid_text && strlen(mac_text) == NK_CONSOLE_ID_HEX_LEN &&
            console_mac_hex_ok(mac_text) && strlen(psid_text) == 32u &&
            console_psid_hex_ok(psid_text)) {
            for (size_t i = 0; i < NK_CONSOLE_ID_HEX_LEN; i++)
                out_hex[i] = k_hex_digits[hex_value(mac_text[i])];
            out_hex[NK_CONSOLE_ID_HEX_LEN] = '\0';
            status = NK_CONSOLE_ID_OK;
        }
    }
    nk_json_free(root);
    return status;
}

NkConsoleIdStatus nk_adhoc_console_id_read(const char *registry_path,
                                           char out_hex[NK_CONSOLE_ID_HEX_LEN + 1u]) {
    char *text = NULL;
    size_t len = 0u;
    NkConsoleIdStatus status;
    if (!out_hex) return NK_CONSOLE_ID_UNEXPECTED;
    out_hex[0] = '\0';
    status = console_file_read(registry_path, &text, &len);
    if (status != NK_CONSOLE_ID_OK) return status;
    status = console_id_from_text(text, len, out_hex);
    free(text);
    return status;
}

/* The system's random source, as the runtime uses (nk_platform_random_bytes). */
static bool console_random_bytes(uint8_t *out, size_t n) {
    return nk_platform_random_bytes(out, n);
}

/* Writes data beside path and renames it over path, as the runtime writes the file. */
static bool console_file_replace(const char *path, const char *data, size_t len) {
    const size_t plen = strlen(path);
    char *tmp = (char *)malloc(plen + sizeof(".new"));
    FILE *f;
    bool ok;
    if (!tmp) return false;
    snprintf(tmp, plen + sizeof(".new"), "%s.new", path);
    f = nk_platform_fopen_private(tmp, "wb");
    ok = f != NULL && fwrite(data, 1u, len, f) == len;
    if (f) {
        ok = nk_platform_sync_file(f) && ok;
        if (fclose(f) != 0) ok = false;
    }
    if (ok && nk_rename_utf8(tmp, path) != 0) ok = false;
    if (!ok) (void)nk_remove_utf8(tmp);
    free(tmp);
    return ok;
}

/* Where the value of the one "wlan_mac_hex" key starts in the text, in the form the runtime
   writes ("wlan_mac_hex": "<12 hex digits>") and equal to old_hex; 0 when it is not so. */
static size_t console_mac_value_offset(const char *text, size_t len, const char *old_hex) {
    static const char key[] = "\"wlan_mac_hex\"";
    const char *found = NULL;
    size_t found_count = 0u;
    size_t i;
    for (const char *p = text; (p = strstr(p, key)) != NULL; p += sizeof(key) - 1u) {
        found = p;
        found_count++;
    }
    if (found_count != 1u) return 0u;
    i = (size_t)(found - text) + sizeof(key) - 1u;
    while (i < len && text[i] == ' ') i++;
    if (i >= len || text[i] != ':') return 0u;
    i++;
    while (i < len && text[i] == ' ') i++;
    if (i + NK_CONSOLE_ID_HEX_LEN + 2u > len || text[i] != '"' ||
        text[i + 1u + NK_CONSOLE_ID_HEX_LEN] != '"') {
        return 0u;
    }
    for (size_t k = 0; k < NK_CONSOLE_ID_HEX_LEN; k++) {
        if (hex_value(text[i + 1u + k]) != hex_value(old_hex[k])) return 0u;
    }
    return i + 1u;
}

NkConsoleIdStatus nk_adhoc_console_id_renew(const char *registry_path,
                                            char new_hex[NK_CONSOLE_ID_HEX_LEN + 1u]) {
    char old_hex[NK_CONSOLE_ID_HEX_LEN + 1u];
    char check_hex[NK_CONSOLE_ID_HEX_LEN + 1u];
    char *text = NULL;
    size_t len = 0u, value_at;
    bool fresh = false;
    NkConsoleIdStatus status;
    if (!new_hex) return NK_CONSOLE_ID_UNEXPECTED;
    new_hex[0] = '\0';
    status = console_file_read(registry_path, &text, &len);
    if (status != NK_CONSOLE_ID_OK) return status;
    status = console_id_from_text(text, len, old_hex);
    value_at = status == NK_CONSOLE_ID_OK ? console_mac_value_offset(text, len, old_hex) : 0u;
    if (status == NK_CONSOLE_ID_OK && value_at == 0u) status = NK_CONSOLE_ID_UNEXPECTED;
    for (int attempt = 0; status == NK_CONSOLE_ID_OK && attempt < 4 && !fresh; attempt++) {
        uint8_t mac[6];
        if (!console_random_bytes(mac, sizeof(mac))) {
            status = NK_CONSOLE_ID_NO_RANDOM;
            break;
        }
        mac[0] = (uint8_t)(mac[0] & 0xfcu); /* unicast, as the runtime makes it */
        for (size_t b = 0; b < sizeof(mac); b++) {
            new_hex[2u * b] = k_hex_digits[mac[b] >> 4];
            new_hex[2u * b + 1u] = k_hex_digits[mac[b] & 0x0fu];
        }
        new_hex[NK_CONSOLE_ID_HEX_LEN] = '\0';
        fresh = strcmp(new_hex, old_hex) != 0;
    }
    if (status == NK_CONSOLE_ID_OK && !fresh) status = NK_CONSOLE_ID_NO_RANDOM;
    if (status == NK_CONSOLE_ID_OK) {
        memcpy(text + value_at, new_hex, NK_CONSOLE_ID_HEX_LEN);
        /* The changed text must read back as the runtime will read it, with the new value. */
        if (console_id_from_text(text, len, check_hex) != NK_CONSOLE_ID_OK ||
            strcmp(check_hex, new_hex) != 0) {
            status = NK_CONSOLE_ID_UNEXPECTED;
        } else if (!console_file_replace(registry_path, text, len)) {
            status = NK_CONSOLE_ID_WRITE_FAILED;
        }
    }
    free(text);
    if (status != NK_CONSOLE_ID_OK) new_hex[0] = '\0';
    return status;
}

bool nk_adhoc_console_id_display(const char *hex, char *out, size_t out_size) {
    if (!out || out_size < 18u) return false;
    out[0] = '\0';
    if (!hex || strlen(hex) != NK_CONSOLE_ID_HEX_LEN) return false;
    for (size_t i = 0; i < NK_CONSOLE_ID_HEX_LEN; i++)
        if (hex_value(hex[i]) < 0) return false;
    snprintf(out, out_size, "%.2s:%.2s:%.2s:%.2s:%.2s:%.2s", hex, hex + 2, hex + 4, hex + 6,
             hex + 8, hex + 10);
    return true;
}
