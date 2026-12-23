/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "news.h"
#include "nk_json.h"

#include <string.h>

const char *nk_news_status_name(NkNewsStatus status) {
    switch (status) {
        case NK_NEWS_OK: return "ok";
        case NK_NEWS_INVALID: return "NEWS_INVALID";
        case NK_NEWS_VERSION: return "NEWS_VERSION";
        case NK_NEWS_TOO_LARGE: return "NEWS_TOO_LARGE";
        case NK_NEWS_TRUNCATED: return "NEWS_TRUNCATED";
        case NK_NEWS_NOT_REACHED: return "NEWS_NOT_REACHED";
        case NK_NEWS_REDIRECT_REFUSED: return "NEWS_REDIRECT_REFUSED";
        case NK_NEWS_HTTP_STATUS: return "NEWS_HTTP_STATUS";
    }
    return "unknown";
}

static NkNewsStatus result(NkNewsStatus status, char *error, size_t size) {
    if (error && size) {
        const char *name = status == NK_NEWS_OK ? "" : nk_news_status_name(status);
        size_t len = strlen(name);
        if (len >= size) len = size - 1u;
        memcpy(error, name, len);
        error[len] = '\0';
    }
    return status;
}

static bool control(uint32_t cp) {
    return cp < 0x20 || (cp >= 0x7f && cp <= 0x9f);
}

/* Invisible format characters that reorder or hide text (#5061): the bidirectional embeddings,
 * overrides and isolates, the zero-width space and the byte-order mark. A headline is plain
 * text, so none of them has a use there. */
static bool format_char(uint32_t cp) {
    return cp == 0x200b || (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2066 && cp <= 0x2069) ||
           cp == 0xfeff;
}

/* The same characters written as UTF-8 bytes, not as a \u escape. */
static bool format_bytes(const unsigned char *p, size_t left) {
    if (left < 3u) return false;
    if (p[0] == 0xef && p[1] == 0xbb && p[2] == 0xbf) return true;
    if (p[0] != 0xe2) return false;
    if (p[1] == 0x80) return p[2] == 0x8b || (p[2] >= 0xaa && p[2] <= 0xae);
    return p[1] == 0x81 && p[2] >= 0xa6 && p[2] <= 0xa9;
}

/* Check every string, even keys and future fields. Do this before the JSON
 * reader turns an escaped NUL into the end of a C string. The reader checks
 * UTF-8, raw C0 characters inside strings and the rest of the JSON grammar. */
static bool clean_strings(const char *text, size_t size) {
    for (size_t i = 0; i < size; ++i) {
        unsigned char c = (unsigned char)text[i];
        if (c == 0 || c == 0x7f ||
            (c == 0xc2 && i + 1 < size && (unsigned char)text[i + 1] <= 0x9f) ||
            format_bytes((const unsigned char *)text + i, size - i))
            return false;
        if (c == '\\') {
            uint32_t cp;
            size_t consumed;
            if (nk_json_decode_escape(text + i + 1, size - i - 1, &cp, &consumed) ||
                control(cp) || format_char(cp)) return false;
            i += consumed;
        }
    }
    return true;
}

/* Browsers resolve a parent path (including %2e escapes) before navigation.
 * A matching prefix alone would let such a link leave the repository. */
static bool parent_segment(const unsigned char *p) {
    for (int i = 0; i < 2; ++i) {
        if (*p == '.') ++p;
        else if (*p == '%' && p[1] == '2' && (p[2] == 'e' || p[2] == 'E')) p += 3;
        else return false;
    }
    return !*p || *p == '/' || *p == '?' || *p == '#';
}

bool nk_news_link_allowed(const char *url) {
    static const char prefix[] = "https://github.com/";
    static const char repo[] = "jstar269/nakagawa-recomp";
    if (!url || strlen(url) >= sizeof(((NkNewsItem *)0)->link) ||
        strncmp(url, prefix, sizeof(prefix) - 1u) != 0) return false;
    const unsigned char *p = (const unsigned char *)url + sizeof(prefix) - 1u;
    for (size_t i = 0; repo[i]; ++i) {
        unsigned char c = *p++;
        if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
        if (c != repo[i]) return false;
    }
    if (*p && *p != '/') return false;
    if (!nk_json_validate_utf8(p, strlen((const char *)p))) return false;
    bool path = true;
    /* Exclude Unicode whitespace as well as ASCII separators and controls. */
    for (; *p; ++p) {
        if (*p == '?' || *p == '#') path = false;
        if (path && *p == '/' && parent_segment(p + 1)) return false;
        if (*p <= ' ' || *p == 0x7f || *p == '@' || *p == '\\' ||
            (*p == 0xc2 && p[1] <= 0xa0) ||
            (*p == 0xe1 && p[1] == 0x9a && p[2] == 0x80) ||
            (*p == 0xe2 && p[1] == 0x80 &&
             (p[2] <= 0x8a || p[2] == 0xa8 || p[2] == 0xa9 || p[2] == 0xaf)) ||
            (*p == 0xe2 && p[1] == 0x81 && p[2] == 0x9f) ||
            (*p == 0xe3 && p[1] == 0x80 && p[2] == 0x80)) return false;
    }
    return true;
}

static bool valid_date(const char *date) {
    static const int days[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (strlen(date) != 10u) return false;
    for (int i = 0; i < 10; ++i) {
        if (i == 4 || i == 7) {
            if (date[i] != '-') return false;
        } else if (date[i] < '0' || date[i] > '9') return false;
    }
    int year = (date[0] - '0') * 1000 + (date[1] - '0') * 100 +
               (date[2] - '0') * 10 + date[3] - '0';
    int month = (date[5] - '0') * 10 + date[6] - '0';
    int day = (date[8] - '0') * 10 + date[9] - '0';
    bool leap = year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
    return year && month >= 1 && month <= 12 && day >= 1 &&
           day <= days[month] + (month == 2 && leap);
}

static bool field(const NkJsonNode *obj, const char *key, char *dst, size_t size) {
    const char *value = nk_json_get_string(nk_json_obj_get(obj, key));
    if (!value || !*value || strlen(value) >= size) return false;
    memcpy(dst, value, strlen(value) + 1u);
    return true;
}

static NkNewsStatus parse_feed(const NkJsonNode *root, NkNewsFeed *out) {
    const char *format = nk_json_get_string(nk_json_obj_get(root, "format"));
    const NkJsonNode *items = nk_json_obj_get(root, "items");
    const NkJsonNode *schema = nk_json_obj_get(root, "schema_version");
    int64_t version;
    /* A version past 64 bits is not a number the reader holds, so the file is invalid, not a
     * newer version (#5061): nk_json_get_int64 returns the clamped value. */
    if (!format || strcmp(format, "nakagawa-news") || !nk_json_get_int64(schema, &version) ||
        schema->u.num.integer_overflow)
        return NK_NEWS_INVALID;
    if (version != 1) return NK_NEWS_VERSION;
    if (!nk_json_is_array(items)) return NK_NEWS_INVALID;

    NkNewsFeed feed = {0};
    for (size_t i = 0; i < nk_json_array_count(items); ++i) {
        const NkJsonNode *obj = nk_json_array_get(items, i);
        const NkJsonNode *kind = nk_json_obj_get(obj, "kind");
        NkNewsItem item = {0};
        if (!nk_json_is_object(obj) || (kind && !nk_json_is_string(kind))) return NK_NEWS_INVALID;
        if (kind && strcmp(nk_json_get_string(kind), "news")) continue;
        if (!field(obj, "date", item.date, sizeof(item.date)) || !valid_date(item.date) ||
            !field(obj, "title", item.title, sizeof(item.title)) ||
            !field(obj, "text", item.text, sizeof(item.text)) ||
            (nk_json_obj_get(obj, "link") &&
             (!field(obj, "link", item.link, sizeof(item.link)) ||
              !nk_news_link_allowed(item.link)))) return NK_NEWS_INVALID;
        /* Validate the tail too, even when there is no room to display it. */
        if (feed.count < NK_NEWS_MAX_ITEMS) feed.items[feed.count++] = item;
    }
    *out = feed;
    return NK_NEWS_OK;
}

NkNewsStatus nk_news_parse(const char *text, size_t size, NkNewsFeed *out,
                           char *error, size_t error_size) {
    if (size > NK_NEWS_MAX_BYTES) return result(NK_NEWS_TOO_LARGE, error, error_size);
    if (!text || !out || !clean_strings(text, size))
        return result(NK_NEWS_INVALID, error, error_size);
    NkJsonNode *root = nk_json_parse(text, size, NULL, 0);
    NkNewsStatus status = parse_feed(root, out);
    nk_json_free(root);
    return result(status, error, error_size);
}

static NkNewsStatus read_feed(PackageHttpResponse *response, NkNewsFeed *out) {
    char body[NK_NEWS_MAX_BYTES + 1u];
    size_t used = 0;
    if (!response->final_url || !package_builder_url_allowed(response->final_url, NK_NEWS_HOST))
        return NK_NEWS_REDIRECT_REFUSED;
    if (response->http_status != 200) return NK_NEWS_HTTP_STATUS;
    if (response->has_content_length && response->content_length > NK_NEWS_MAX_BYTES)
        return NK_NEWS_TOO_LARGE;
    for (;;) {
        size_t got = 0, room = sizeof(body) - used;
        if (!response->read ||
            !response->read(response->context, (unsigned char *)body + used, room, &got) ||
            got > room) return NK_NEWS_TRUNCATED;
        if (!got) break;
        used += got;
        if (used > NK_NEWS_MAX_BYTES) return NK_NEWS_TOO_LARGE;
    }
    if (response->has_content_length && used != response->content_length)
        return NK_NEWS_TRUNCATED;
    return nk_news_parse(body, used, out, NULL, 0);
}

/* The default transport: one anonymous GET that refuses every redirect, like the player's. */
static bool news_default_get(void *options, const char *url, const char *allowed_host,
                             PackageHttpResponse *response) {
    return allowed_host && strcmp(allowed_host, NK_NEWS_HOST) == 0 &&
           package_builder_native_transport_request(options, url, NK_NEWS_HOST,
                                                    "GET", NULL, NULL, 0u, response);
}

NkNewsStatus nk_news_fetch(PackageHttpOpen transport, void *ctx, NkNewsFeed *out,
                           char *error, size_t error_size) {
    static const PackageHttpOptions options = {NK_NEWS_USER_AGENT, NULL};
    PackageHttpResponse response = {0};
    if (!out) return result(NK_NEWS_INVALID, error, error_size);
    if (!transport) {
        transport = news_default_get;
        ctx = (void *)&options;
    }
    if (!transport || !transport(ctx, NK_NEWS_URL, NK_NEWS_HOST, &response))
        return result(NK_NEWS_NOT_REACHED, error, error_size);
    NkNewsStatus status = read_feed(&response, out);
    if (response.close) response.close(response.context);
    return result(status, error, error_size);
}
