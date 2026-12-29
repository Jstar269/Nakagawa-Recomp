/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#include "nk_invite.h"

#include <stdio.h>
#include <string.h>

#define PREFIX "nakagawa://invite/v1?disc="
static const char hex[] = "0123456789ABCDEF";

static bool safe_name(const char *s) {
    if (!*s) return true;
    if (!nk_nickname_valid(s) || strpbrk(s, "/\\:@\"") || strstr(s, "..")) return false;
    /* Direction marks, overrides, isolates and line separators. */
    const unsigned char *p = (const unsigned char *)s;
    for (; *p; ++p) {
        if (*p == 0xd8 && p[1] == 0x9c) return false;
        if (*p != 0xe2) continue;
        if (p[1] == 0x80 && ((p[2] >= 0x8b && p[2] <= 0x8f) ||
                             (p[2] >= 0xa8 && p[2] <= 0xae))) return false;
        if (p[1] == 0x81 && p[2] >= 0xa6 && p[2] <= 0xaf) return false;
    }
    return true;
}

static char *encode(char *p, const char *s) {
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("-._~", c)) {
            *p++ = (char)c;
        } else {
            *p++ = '%';
            *p++ = hex[c >> 4];
            *p++ = hex[c & 15];
        }
    }
    *p = 0;
    return p;
}

const char *nk_invite_write(const NkInvite *in, char out[NK_INVITE_CAP]) {
    if (!in || !out || !memchr(in->disc, 0, sizeof(in->disc)) ||
        !memchr(in->build, 0, sizeof(in->build)) || !memchr(in->server, 0, sizeof(in->server)) ||
        !memchr(in->room, 0, sizeof(in->room)) || !memchr(in->sender, 0, sizeof(in->sender)))
        return "An invite field is too long.";
    if (strlen(in->disc) != NK_RELAY_PRODUCT_LEN ||
        strspn(in->disc, "ABCDEFGHIJKLMNOPQRSTUVWXYZ") != 4 ||
        strspn(in->disc + 4, "0123456789") != 5) return "The disc ID is invalid.";
    uint8_t tag[NK_ROOM_TAG_BUILD_LEN];
    if (!nk_room_tag_parse_build(in->build, tag))
        return "The build ID is invalid.";
    if (!safe_name(in->sender) || !safe_name(in->room)) return "The name or room has unsafe text.";
    char host[sizeof(in->server)];
    uint16_t lobby, data;
    if (!nk_adhoc_relay_parse_server(in->server, host, sizeof(host), &lobby, &data))
        return "The server or port is invalid.";
    uint32_t ip;
    bool numeric = nk_relay_parse_ipv4(host, &ip);
    bool home = numeric && nk_relay_lan_join_ok(ip);
    if (in->home != home || (numeric && (ip >> 24) == 127) ||
        (home && strchr(in->server, ':'))) return "The home address is invalid.";
    for (char *c = host; *c; ++c)
        if (*c >= 'A' && *c <= 'Z') *c += 'a' - 'A';
    char ports[sizeof(":65535,65535")] = "";
    if (data != NK_RELAY_DATA_PORT) snprintf(ports, sizeof(ports), ":%u,%u", lobby, data);
    else if (lobby != NK_RELAY_LOBBY_PORT) snprintf(ports, sizeof(ports), ":%u", lobby);
    int n = snprintf(out, NK_INVITE_CAP, PREFIX "%s&build=%s&%s=%s%s&room=",
                     in->disc, in->build, home ? "home" : "server", host, ports);
    if (n < 0 || (size_t)n + 3 * (strlen(in->room) + strlen(in->sender)) +
                 sizeof("&from=") > NK_INVITE_CAP) return "The invite is too long.";
    char *p = encode(out + n, in->room);
    memcpy(p, "&from=", sizeof("&from="));
    encode(p + sizeof("&from=") - 1, in->sender);
    return NULL;
}

static const char *field(const char **at, char *out, size_t cap) {
    const char *s = *at;
    while (*s && *s != '&') {
        if (cap-- <= 1) return "An invite field is too long.";
        unsigned char c = (unsigned char)*s++;
        if (c == '%') {
            const char *hi = s[0] ? strchr(hex, s[0]) : NULL;
            const char *lo = hi && s[1] ? strchr(hex, s[1]) : NULL;
            if (!lo) return "The invite has a broken escape.";
            c = (unsigned char)((hi - hex) * 16 + (lo - hex));
            s += 2;
        }
        if (c < 32 || c == 127) return "The invite has a control character.";
        *out++ = (char)c;
    }
    *out = 0;
    *at = s;
    return NULL;
}

const char *nk_invite_parse(const char *link, NkInvite *out) {
    if (!link || !out) return "There is no invite.";
    size_t n = 0;
    while (n < NK_INVITE_CAP && link[n]) ++n;
    if (n == NK_INVITE_CAP) return "The invite is too long.";
    if (strncmp(link, PREFIX, sizeof(PREFIX) - 1)) return "Expected a version 1 Nakagawa invite.";
    NkInvite v = {0};
    const char *s = link + sizeof(PREFIX) - 1;
    const char *why = field(&s, v.disc, sizeof(v.disc));
    if (why) return why;
    const char *fields = "An invite field is missing, repeated or unknown.";
    if (strncmp(s, "&build=", 7)) return fields;
    s += 7;
    if ((why = field(&s, v.build, sizeof(v.build)))) return why;
    v.home = !strncmp(s, "&home=", 6);
    if (!v.home && strncmp(s, "&server=", 8)) return fields;
    s += v.home ? 6 : 8;
    if ((why = field(&s, v.server, sizeof(v.server)))) return why;
    if (strncmp(s, "&room=", 6)) return fields;
    s += 6;
    if ((why = field(&s, v.room, sizeof(v.room)))) return why;
    if (strncmp(s, "&from=", 6)) return fields;
    s += 6;
    if ((why = field(&s, v.sender, sizeof(v.sender)))) return why;
    if (*s) return fields;
    char canonical[NK_INVITE_CAP];
    if ((why = nk_invite_write(&v, canonical))) return why;
    if (strcmp(canonical, link)) return "The invite has a nonstandard spelling.";
    *out = v;
    return NULL;
}
