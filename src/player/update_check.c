/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Check for updates: see update_check.h for what it does and does not do. */

#if !defined(_WIN32) && !defined(_WIN64)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "update_check.h"
#include "../ui/nk_ui_text.h"
#include "nk_json.h"
#include "nk_launch.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
/* Install unpacks the Windows ZIP with Windows' own tar.exe. */
#define UPDATE_INSTALL_WINDOWS 1
#elif defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>   /* access: the system's tar and the new player are programs */
/* Install unpacks the Linux archive with the system's tar (#5102). */
#define UPDATE_INSTALL_LINUX 1
#elif defined(__ANDROID__)
/* Install hands the verified APK to the system installer (#5102). */
#define UPDATE_INSTALL_ANDROID 1
#endif

/* An install message in this host's words, chosen at run time (nk_platform.h): the Linux one
   names the archive and the system's tar where the Windows one names the ZIP, tar.exe or
   Windows Security. */
#define UPDATE_INSTALL_TEXT(windows_id, linux_id) \
    (nk_platform_host_kind() == NK_HOST_LINUX ? NK_UI_STR(linux_id) : NK_UI_STR(windows_id))

static void set_error(NkUpdateError *error, const char *code, const char *title,
                      const char *message) {
    if (!error) return;
    snprintf(error->code, sizeof(error->code), "%s", code);
    snprintf(error->title, sizeof(error->title), "%s", title);
    snprintf(error->message, sizeof(error->message), "%s", message);
}

static void clear_error(NkUpdateError *error) {
    if (error) memset(error, 0, sizeof(*error));
}

/* ---- Versions ------------------------------------------------------------------- */

static bool is_digit(char c) { return c >= '0' && c <= '9'; }

static bool is_identifier_char(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
}

/* One numeric part with no leading zero, below 2^31. */
static bool parse_number(const char **cursor, unsigned long *out) {
    const char *p = *cursor;
    unsigned long value = 0;
    if (!is_digit(*p)) return false;
    if (*p == '0' && is_digit(p[1])) return false;
    while (is_digit(*p)) {
        unsigned long digit = (unsigned long)(*p - '0');
        if (value > (0x7FFFFFFFul - digit) / 10u) return false;
        value = value * 10u + digit;
        p++;
    }
    *cursor = p;
    *out = value;
    return true;
}

/* Dot-separated identifiers; a numeric one has no leading zero. Stops at '+' or
   the end. */
static bool parse_identifiers(const char **cursor, bool numeric_rule, char *out,
                              size_t out_size) {
    const char *p = *cursor;
    const char *start = p;
    for (;;) {
        const char *part = p;
        bool all_digits = true;
        while (is_identifier_char(*p)) {
            if (!is_digit(*p)) all_digits = false;
            p++;
        }
        if (p == part) return false;
        if (numeric_rule && all_digits && *part == '0' && p - part > 1) return false;
        if (*p != '.') break;
        p++;
    }
    if (out) {
        size_t length = (size_t)(p - start);
        if (length >= out_size) return false;
        memcpy(out, start, length);
        out[length] = '\0';
    }
    *cursor = p;
    return true;
}

bool nk_semver_parse(const char *text, NkSemver *out) {
    NkSemver parsed;
    const char *p = text;
    if (!text || !out) return false;
    memset(&parsed, 0, sizeof(parsed));
    if (*p == 'v') p++;
    if (!parse_number(&p, &parsed.major) || *p++ != '.' ||
        !parse_number(&p, &parsed.minor) || *p++ != '.' ||
        !parse_number(&p, &parsed.patch)) {
        return false;
    }
    if (*p == '-') {
        p++;
        if (!parse_identifiers(&p, true, parsed.prerelease, sizeof(parsed.prerelease))) {
            return false;
        }
    }
    if (*p == '+') {
        p++;
        if (!parse_identifiers(&p, false, NULL, 0)) return false;
    }
    if (*p != '\0') return false;
    *out = parsed;
    return true;
}

/* Pre-release precedence, SemVer 2.0.0 item 11: identifiers left to right;
   numeric ones compare as numbers and rank below alphanumeric ones; a shorter
   list that matches so far ranks lower. */
static int compare_prerelease(const char *a, const char *b) {
    while (*a && *b) {
        size_t la = strcspn(a, ".");
        size_t lb = strcspn(b, ".");
        bool na = true;
        bool nb = true;
        for (size_t i = 0; i < la; i++) if (!is_digit(a[i])) na = false;
        for (size_t i = 0; i < lb; i++) if (!is_digit(b[i])) nb = false;
        if (na && nb) {
            if (la != lb) return la < lb ? -1 : 1;
            int c = strncmp(a, b, la);
            if (c != 0) return c < 0 ? -1 : 1;
        } else if (na != nb) {
            return na ? -1 : 1;
        } else {
            size_t n = la < lb ? la : lb;
            int c = strncmp(a, b, n);
            if (c != 0) return c < 0 ? -1 : 1;
            if (la != lb) return la < lb ? -1 : 1;
        }
        a += la;
        b += lb;
        if (*a == '.') a++;
        if (*b == '.') b++;
    }
    if (*a) return 1;
    if (*b) return -1;
    return 0;
}

int nk_semver_compare(const NkSemver *a, const NkSemver *b) {
    if (a->major != b->major) return a->major < b->major ? -1 : 1;
    if (a->minor != b->minor) return a->minor < b->minor ? -1 : 1;
    if (a->patch != b->patch) return a->patch < b->patch ? -1 : 1;
    if (!a->prerelease[0] || !b->prerelease[0]) {
        if (!a->prerelease[0] && !b->prerelease[0]) return 0;
        return a->prerelease[0] ? -1 : 1;
    }
    return compare_prerelease(a->prerelease, b->prerelease);
}

bool nk_semver_is_date_stamped(const NkSemver *version) {
    const char *p = version ? version->prerelease : "";
    while (*p) {
        size_t length = strcspn(p, ".");
        if (length == 8) {
            bool digits = true;
            for (size_t i = 0; i < 8; i++) if (!is_digit(p[i])) digits = false;
            if (digits) {
                int month = (p[4] - '0') * 10 + (p[5] - '0');
                int day = (p[6] - '0') * 10 + (p[7] - '0');
                if (month >= 1 && month <= 12 && day >= 1 && day <= 31) return true;
            }
        }
        p += length;
        if (*p == '.') p++;
    }
    return false;
}

/* ---- Targets -------------------------------------------------------------------- */

/* Each release file is built for one CPU as well as one host: the CPU is the compiler's to
   say, the host is nk_platform's (tools/test_platform_seam.py). */
#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#define UPDATE_BUILD_X64 true
#else
#define UPDATE_BUILD_X64 false
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
#define UPDATE_BUILD_ARM64 true
#else
#define UPDATE_BUILD_ARM64 false
#endif

NkUpdateTarget nk_update_host_target(void) {
    NkUpdateTarget target;
    target.platform = NK_UPDATE_PLATFORM_NONE;
    target.channel = NK_UPDATE_CHANNEL_EARLY_RELEASE;
    switch (nk_platform_host_kind()) {
        case NK_HOST_WINDOWS:
            if (UPDATE_BUILD_X64) target.platform = NK_UPDATE_PLATFORM_WINDOWS_X64;
            break;
        case NK_HOST_LINUX:
            if (UPDATE_BUILD_X64) target.platform = NK_UPDATE_PLATFORM_LINUX_X64;
            break;
        case NK_HOST_ANDROID:
            if (UPDATE_BUILD_ARM64) target.platform = NK_UPDATE_PLATFORM_ANDROID_ARM64;
            break;
        default:
            break;
    }
    return target;
}

/* ---- Release notes -------------------------------------------------------------- */

/* Appends Markdown inline text as plain text: **, __ and ` go, [text](url)
   keeps its text, an image goes entirely. */
static void append_inline(char *out, size_t out_size, size_t *used, const char *line,
                          size_t length) {
    size_t i = 0;
    while (i < length && *used + 1 < out_size) {
        char c = line[i];
        if ((c == '*' || c == '_') && i + 1 < length && line[i + 1] == c) {
            i += 2;
            continue;
        }
        if (c == '`') {
            i++;
            continue;
        }
        if (c == '[' || (c == '!' && i + 1 < length && line[i + 1] == '[')) {
            bool image = c == '!';
            size_t open = image ? i + 1 : i;
            size_t close = open + 1;
            while (close < length && line[close] != ']') close++;
            if (close + 1 < length && line[close + 1] == '(') {
                size_t end = close + 2;
                while (end < length && line[end] != ')') end++;
                if (end < length) {
                    if (!image) append_inline(out, out_size, used, line + open + 1,
                                              close - open - 1);
                    i = end + 1;
                    continue;
                }
            }
        }
        out[(*used)++] = c;
        i++;
    }
    out[*used] = '\0';
}

/* Appends one line, joined to the text before it with a space. */
static void append_plain(char *out, size_t out_size, size_t *used, const char *line,
                         size_t length) {
    if (*used > 0 && *used + 1 < out_size && out[*used - 1] != ' ') out[(*used)++] = ' ';
    append_inline(out, out_size, used, line, length);
}

/* Whether the `length` bytes at `text` hold `needle`. */
static bool contains(const char *text, size_t length, const char *needle) {
    size_t n = strlen(needle);
    for (size_t i = 0; i + n <= length; i++) {
        if (memcmp(text + i, needle, n) == 0) return true;
    }
    return false;
}

void nk_update_short_notes(const char *markdown, char *out, size_t out_size) {
    /* Room for a short card: the first two paragraphs, cut at a word. */
    size_t used = 0;
    int paragraphs = 0;
    bool in_paragraph = false;
    bool cut = false;
    bool in_comment = false;
    char fence = '\0';  /* the open code fence's mark, ` or ~ */
    char text[2048];
    const char *p = markdown;
    if (!out || out_size == 0) return;
    out[0] = '\0';
    if (!markdown) return;
    text[0] = '\0';
    while (*p && paragraphs < 2 && used + 1 < sizeof(text)) {
        const char *end = strchr(p, '\n');
        size_t length = end ? (size_t)(end - p) : strlen(p);
        const char *line = p;
        p = end ? end + 1 : p + length;
        if (length > 0 && line[length - 1] == '\r') length--;
        while (length > 0 && (*line == '>' || *line == ' ' || *line == '\t')) {
            line++;
            length--;
        }
        while (length > 0 && (line[length - 1] == ' ' || line[length - 1] == '\t')) length--;
        /* An HTML comment and a fenced code block are not notes, over however many
           lines they run: each ends the paragraph before it, as a heading does. */
        if (in_comment || (length >= 4 && strncmp(line, "<!--", 4) == 0)) {
            size_t from = in_comment ? 0 : 4;
            in_comment = !contains(line + from, length - from, "-->");
            if (in_paragraph) paragraphs++;
            in_paragraph = false;
            continue;
        }
        if (length >= 3 && (line[0] == '`' || line[0] == '~') && line[1] == line[0] &&
            line[2] == line[0] && (fence == '\0' || fence == line[0])) {
            fence = fence == '\0' ? line[0] : '\0';  /* a fence closes on its own mark */
            if (in_paragraph) paragraphs++;
            in_paragraph = false;
            continue;
        }
        if (fence != '\0') continue;
        if (length == 0) {
            if (in_paragraph) paragraphs++;
            in_paragraph = false;
            continue;
        }
        if (line[0] == '#' || (length >= 2 && line[0] == '[' && line[1] == '!')) {
            if (in_paragraph) paragraphs++;
            in_paragraph = false;
            continue;
        }
        if (length >= 2 && (line[0] == '-' || line[0] == '*') && line[1] == ' ') {
            line += 2;
            length -= 2;
        }
        append_plain(text, sizeof(text), &used, line, length);
        in_paragraph = true;
    }
    if (strlen(text) >= out_size && out_size < 4) {
        /* No room for the ellipsis (3 bytes and the NUL): the text alone, cut at a
           whole character. */
        size_t limit = out_size - 1;
        while (limit > 0 && ((unsigned char)text[limit] & 0xC0) == 0x80) limit--;
        text[limit] = '\0';
    } else if (strlen(text) >= out_size) {
        size_t limit = out_size - 4;
        while (limit > 0 && text[limit] != ' ') limit--;
        if (limit == 0) limit = out_size - 4;
        while (limit > 0 && (unsigned char)text[limit] >= 0x80 &&
               ((unsigned char)text[limit] & 0xC0) == 0x80) {
            limit--;   /* never cut inside a UTF-8 character */
        }
        text[limit] = '\0';
        cut = true;
    }
    snprintf(out, out_size, "%s%s", text, cut ? "…" : "");
}

/* ---- The release list ----------------------------------------------------------- */

static const char *json_string(const NkJsonNode *object, const char *key) {
    const NkJsonNode *node = nk_json_obj_get(object, key);
    return nk_json_is_string(node) ? nk_json_get_string(node) : NULL;
}

static bool safe_tag(const char *tag) {
    size_t length = tag ? strlen(tag) : 0;
    if (length == 0 || length >= 64) return false;
    for (size_t i = 0; i < length; i++) {
        char c = tag[i];
        if (!is_identifier_char(c) && c != '.' && c != '+') return false;
    }
    return true;
}

#define REPOSITORY_URL_LENGTH (sizeof(NK_UPDATE_REPOSITORY_URL) - 1)

/* The first REPOSITORY_URL_LENGTH characters of url name this repository: GitHub owner and
   repository names are case-insensitive, so they compare without ASCII case. */
static bool names_this_repository(const char *url) {
    if (!url || strlen(url) < REPOSITORY_URL_LENGTH) return false;
    for (size_t i = 0; i < REPOSITORY_URL_LENGTH; i++) {
        char a = url[i], b = NK_UPDATE_REPOSITORY_URL[i];
        if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
        if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
        if (a != b) return false;
    }
    return true;
}

/* url is prefix + tag (+ "/" + name), where prefix starts with NK_UPDATE_REPOSITORY_URL; only
   the repository part ignores case. */
static bool exact_url(const char *url, const char *prefix, const char *tag, const char *name) {
    char expected[512];
    int n = name ? snprintf(expected, sizeof(expected), "%s%s/%s", prefix, tag, name)
                 : snprintf(expected, sizeof(expected), "%s%s", prefix, tag);
    return n > 0 && (size_t)n < sizeof(expected) && names_this_repository(url) &&
           strcmp(url + REPOSITORY_URL_LENGTH, expected + REPOSITORY_URL_LENGTH) == 0;
}

bool nk_update_is_release_page(const char *url) {
    static const char page_prefix[] = NK_UPDATE_RELEASE_PAGE_PREFIX;
    const size_t prefix = sizeof(page_prefix) - 1;
    /* What follows the prefix is a tag as the release list reads one (safe_tag): no
       path, query, fragment, space or quote reaches the link opener. */
    return names_this_repository(url) && strlen(url) > prefix &&
           strncmp(url + REPOSITORY_URL_LENGTH, page_prefix + REPOSITORY_URL_LENGTH,
                   prefix - REPOSITORY_URL_LENGTH) == 0 &&
           safe_tag(url + prefix);
}

static bool is_hex(char c) {
    return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

/* text[0..length) is all hex digits, either case; text need not end there. */
static bool hex_span(const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) {
        if (!is_hex(text[i])) return false;
    }
    return true;
}

static bool hex64(const char *text) {
    return text && strlen(text) == 64 && hex_span(text, 64);
}

static void lower_hex(char *text) {
    for (; *text; text++) if (*text >= 'A' && *text <= 'F') *text = (char)(*text - 'A' + 'a');
}

static bool asset_size(const NkJsonNode *asset, uint64_t *out) {
    int64_t size = 0;
    if (!nk_json_get_int64(nk_json_obj_get(asset, "size"), &size) || size <= 0) return false;
    *out = (uint64_t)size;
    return true;
}

static bool unexpected_release(NkUpdateError *error) {
    set_error(error, "UPDATE_ANSWER_UNEXPECTED", NK_UI_STR(UPDATE_TITLE_UNEXPECTED_ANSWER),
              NK_UI_STR(UPDATE_ANSWER_UNEXPECTED_BODY));
    return false;
}

bool nk_update_asset_name(NkUpdatePlatform platform, const char *version, char *out,
                          size_t out_size) {
    int n;
    if (!out || out_size == 0) return false;
    out[0] = '\0';
    /* The version is a tag's, as the release list reads one: never a path. */
    if (!safe_tag(version)) return false;
    switch (platform) {
        case NK_UPDATE_PLATFORM_WINDOWS_X64:
            n = snprintf(out, out_size, "nakagawa-recomp-%s-windows-x64.zip", version);
            break;
        case NK_UPDATE_PLATFORM_LINUX_X64:
            n = snprintf(out, out_size, "nakagawa-recomp-%s-linux-x64.tar.gz", version);
            break;
        case NK_UPDATE_PLATFORM_ANDROID_ARM64:
            n = snprintf(out, out_size, "nakagawa-recomp-%s-android-arm64.apk", version);
            break;
        case NK_UPDATE_PLATFORM_NONE:
        default:
            return false;
    }
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* The platform's release file, its checksum file and that file's two signatures among a
   release's assets. A platform with no release file takes none of them. */
static bool read_assets(const NkJsonNode *assets, NkUpdatePlatform platform,
                        NkUpdateRelease *release, NkUpdateError *error) {
    char checksum_name[160];
    char signature_name[168];
    char signature_pq_name[176];
    if (!nk_update_asset_name(platform, release->version, release->zip_name,
                              sizeof(release->zip_name))) {
        return true;
    }
    snprintf(checksum_name, sizeof(checksum_name), "%s.sha256", release->zip_name);
    snprintf(signature_name, sizeof(signature_name), "%s.minisig", checksum_name);
    snprintf(signature_pq_name, sizeof(signature_pq_name), "%s.minisig2", checksum_name);
    for (size_t i = 0; i < nk_json_array_count(assets); i++) {
        const NkJsonNode *asset = nk_json_array_get(assets, i);
        const char *name = json_string(asset, "name");
        const char *url = json_string(asset, "browser_download_url");
        const char *state = json_string(asset, "state");
        bool is_zip = name && strcmp(name, release->zip_name) == 0;
        bool is_checksum = name && strcmp(name, checksum_name) == 0;
        bool is_signature = name && strcmp(name, signature_name) == 0;
        bool is_signature_pq = name && strcmp(name, signature_pq_name) == 0;
        if (!is_zip && !is_checksum && !is_signature && !is_signature_pq) continue;
        if (state && strcmp(state, "uploaded") != 0) continue;
        if (!exact_url(url, NK_UPDATE_DOWNLOAD_PREFIX, release->tag, name)) {
            return unexpected_release(error);
        }
        if (is_zip) {
            const char *digest = json_string(asset, "digest");
            if (!asset_size(asset, &release->zip_size)) return unexpected_release(error);
            snprintf(release->zip_url, sizeof(release->zip_url), "%s", url);
            if (digest && strncmp(digest, "sha256:", 7) == 0 && hex64(digest + 7)) {
                snprintf(release->zip_digest, sizeof(release->zip_digest), "%s", digest + 7);
                lower_hex(release->zip_digest);
            }
            release->has_zip = true;
        } else if (is_signature) {
            if (!asset_size(asset, &release->signature_size) ||
                release->signature_size > NK_UPDATE_MAX_SIGNATURE_BYTES) {
                return unexpected_release(error);
            }
            snprintf(release->signature_url, sizeof(release->signature_url), "%s", url);
            release->has_signature = true;
        } else if (is_signature_pq) {
            if (!asset_size(asset, &release->signature_pq_size) ||
                release->signature_pq_size > NK_UPDATE_MAX_SIGNATURE_PQ_BYTES) {
                return unexpected_release(error);
            }
            snprintf(release->signature_pq_url, sizeof(release->signature_pq_url), "%s", url);
            release->has_signature_pq = true;
        } else {
            if (!asset_size(asset, &release->checksum_size) ||
                release->checksum_size > NK_UPDATE_MAX_CHECKSUM_BYTES) {
                return unexpected_release(error);
            }
            snprintf(release->checksum_url, sizeof(release->checksum_url), "%s", url);
            release->has_checksum = true;
        }
    }
    return true;
}

bool nk_update_parse_releases(const NkUpdateTarget *target, const char *json, size_t length,
                              NkUpdateRelease *newest, NkUpdateError *error) {
    char parse_error[128];
    const NkJsonNode *best = NULL;
    NkSemver best_version;
    NkUpdateTarget host = nk_update_host_target();
    bool ok = false;
    clear_error(error);
    if (!target) target = &host;
    if (!newest) return false;
    memset(newest, 0, sizeof(*newest));
    NkJsonNode *root = json ? nk_json_parse(json, length, parse_error, sizeof(parse_error)) : NULL;
    /* "releases/latest" answers with one release, a list request with an array of them: the
       one release is read as a list of one, so every rule below holds for it too. An object
       that names no tag is GitHub's error answer, not a release. */
    const bool one_release = nk_json_is_object(root) && json_string(root, "tag_name") != NULL;
    size_t count;
    if (!one_release && !nk_json_is_array(root)) {
        set_error(error, "UPDATE_ANSWER_UNREADABLE", NK_UI_STR(UPDATE_TITLE_UNEXPECTED_ANSWER),
                  NK_UI_STR(UPDATE_ANSWER_UNREADABLE_BODY));
        nk_json_free(root);
        return false;
    }
    count = one_release ? 1u : nk_json_array_count(root);
    memset(&best_version, 0, sizeof(best_version));
    for (size_t i = 0; i < count; i++) {
        const NkJsonNode *release = one_release ? root : nk_json_array_get(root, i);
        bool draft = false;
        bool prerelease = false;
        NkSemver version;
        const char *tag;
        if (!nk_json_is_object(release)) continue;
        tag = json_string(release, "tag_name");
        (void)nk_json_get_bool(nk_json_obj_get(release, "draft"), &draft);
        if (draft || !safe_tag(tag) || !nk_semver_parse(tag, &version)) continue;
        if (!exact_url(json_string(release, "html_url"), NK_UPDATE_RELEASE_PAGE_PREFIX, tag,
                       NULL)) {
            nk_json_free(root);
            return unexpected_release(error);
        }
        /* The Early Release channel, the only one so far, whatever target->channel holds
           (update_check.h): a GitHub pre-release is a Nightly's, and by SemVer
           "0.1.1-20261225" is newer than "0.1.0", so a date-stamped name is skipped too. */
        /* GitHub always sends a boolean. Only false is a full release; any other value that is
           present (null, a string, a number) is read as a pre-release, so an odd answer never
           offers a Nightly (#5119). An entry without the field is a full release, as before. */
        {
            const NkJsonNode *flag = nk_json_obj_get(release, "prerelease");
            if (flag && !nk_json_get_bool(flag, &prerelease)) prerelease = true;
        }
        if (prerelease || nk_semver_is_date_stamped(&version)) continue;
        if (!best || nk_semver_compare(&version, &best_version) > 0) {
            best = release;
            best_version = version;
        }
    }
    if (!best) {
        set_error(error, "UPDATE_NO_RELEASES", NK_UI_STR(UPDATE_NO_RELEASES_TITLE),
                  NK_UI_STR(UPDATE_NO_RELEASES_BODY));
        nk_json_free(root);
        return false;
    }
    {
        const char *tag = json_string(best, "tag_name");
        const char *published = json_string(best, "published_at");
        const char *body = json_string(best, "body");
        snprintf(newest->tag, sizeof(newest->tag), "%s", tag);
        snprintf(newest->version, sizeof(newest->version), "%s", tag[0] == 'v' ? tag + 1 : tag);
        newest->semver = best_version;
        (void)nk_json_get_bool(nk_json_obj_get(best, "prerelease"), &newest->prerelease);
        snprintf(newest->page_url, sizeof(newest->page_url), "%s",
                 json_string(best, "html_url"));
        if (published && strlen(published) >= 10) {
            snprintf(newest->published, sizeof(newest->published), "%.10s", published);
        }
        nk_update_short_notes(body, newest->notes, sizeof(newest->notes));
        ok = read_assets(nk_json_obj_get(best, "assets"), target->platform, newest, error);
    }
    nk_json_free(root);
    if (!ok) memset(newest, 0, sizeof(*newest));
    return ok;
}

/* ---- Checksums ------------------------------------------------------------------ */

bool nk_update_parse_checksum(const char *text, size_t length, const char *file_name,
                              char out_sha256[65], NkUpdateError *error) {
    size_t i = 0;
    size_t name_start;
    size_t name_end;
    clear_error(error);
    if (text && length >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF) {
        i = 3;   /* a byte-order mark */
    }
    if (!text || !file_name || !out_sha256 || length < i + 64 || !hex_span(text + i, 64)) {
        goto invalid;
    }
    memcpy(out_sha256, text + i, 64);
    out_sha256[64] = '\0';
    lower_hex(out_sha256);
    i += 64;
    if (i >= length || (text[i] != ' ' && text[i] != '\t')) goto invalid;
    while (i < length && (text[i] == ' ' || text[i] == '\t')) i++;
    if (i < length && text[i] == '*') i++;
    name_start = i;
    while (i < length && text[i] != '\r' && text[i] != '\n') i++;
    name_end = i;
    while (i < length && (text[i] == '\r' || text[i] == '\n' || text[i] == ' ')) i++;
    if (i != length || name_end == name_start) goto invalid;
    /* The checksum names the file it is for, and the ZIP's name carries the
       version: a checksum file copied from another release names another file. */
    if (name_end - name_start != strlen(file_name) ||
        strncmp(text + name_start, file_name, name_end - name_start) != 0) {
        out_sha256[0] = '\0';
        set_error(error, "UPDATE_CHECKSUM_WRONG_FILE", NK_UI_STR(UPDATE_CHECKSUM_WRONG_FILE_TITLE),
                  NK_UI_STR(UPDATE_CHECKSUM_WRONG_FILE_BODY));
        return false;
    }
    return true;
invalid:
    if (out_sha256) out_sha256[0] = '\0';
    set_error(error, "UPDATE_CHECKSUM_INVALID", NK_UI_STR(UPDATE_CHECKSUM_INVALID_TITLE),
              NK_UI_STR(UPDATE_CHECKSUM_INVALID_BODY));
    return false;
}

/* ---- Signatures ----------------------------------------------------------------- */

bool nk_update_builtin_signing_keys(NkUpdateSigningKeys *out) {
    if (!out) return false;
    memset(out, 0, sizeof(*out));
#if defined(NK_UPDATE_SIGNING_KEY) && defined(NK_UPDATE_SIGNING_KEY_PQ)
    {
        /* The base64 lines of assets/update_signing_key.pub and
           assets/update_signing_key_pq.pub, which the build checked; parsed again here
           so a bad define can only fail closed. */
        static const char key_line[] = NK_UPDATE_SIGNING_KEY;
        static const char key_line_pq[] = NK_UPDATE_SIGNING_KEY_PQ;
        if (nk_minisign_parse_key(key_line, sizeof(key_line) - 1u, &out->classic) &&
            nk_minisign2_parse_key(key_line_pq, sizeof(key_line_pq) - 1u, &out->pq)) {
            return true;
        }
        memset(out, 0, sizeof(*out));
        return false;
    }
#else
    return false;
#endif
}

bool nk_update_release_signed(const NkUpdateRelease *release) {
    return release && release->has_signature && release->has_signature_pq;
}

static void no_signing_key_error(NkUpdateError *error) {
    set_error(error, "UPDATE_NO_SIGNING_KEY", NK_UI_STR(UPDATE_NO_SIGNING_KEY_TITLE),
              NK_UI_STR(UPDATE_NO_SIGNING_KEY_BODY));
}

static void checksum_missing_error(NkUpdateError *error) {
    set_error(error, "UPDATE_CHECKSUM_MISSING", NK_UI_STR(UPDATE_CHECKSUM_MISSING_TITLE),
              NK_UI_STR(UPDATE_CHECKSUM_MISSING_BODY));
}

static void signature_missing_error(NkUpdateError *error) {
    set_error(error, "UPDATE_SIGNATURE_MISSING", NK_UI_STR(UPDATE_SIGNATURE_MISSING_TITLE),
              NK_UI_STR(UPDATE_SIGNATURE_MISSING_BODY));
}

/* The checksum file's bytes are trusted only when both signatures verify. Each
   result maps to the same cards, whichever signature it came from. */
static bool signature_result(NkMinisignResult result, NkUpdateError *error) {
    switch (result) {
        case NK_MINISIGN_VALID:
            return true;
        case NK_MINISIGN_UNKNOWN_KEY:
            set_error(error, "UPDATE_SIGNATURE_UNKNOWN_KEY", NK_UI_STR(UPDATE_SIGNATURE_UNKNOWN_KEY_TITLE),
                      NK_UI_STR(UPDATE_SIGNATURE_UNKNOWN_KEY_BODY));
            return false;
        case NK_MINISIGN_BAD_SIGNATURE:
        case NK_MINISIGN_BAD_COMMENT:
            set_error(error, "UPDATE_SIGNATURE_INVALID", NK_UI_STR(UPDATE_SIGNATURE_INVALID_TITLE),
                      NK_UI_STR(UPDATE_SIGNATURE_INVALID_BODY));
            return false;
        case NK_MINISIGN_MALFORMED:
        default:
            set_error(error, "UPDATE_SIGNATURE_UNREADABLE", NK_UI_STR(UPDATE_SIGNATURE_UNREADABLE_TITLE),
                      NK_UI_STR(UPDATE_SIGNATURE_UNREADABLE_BODY));
            return false;
    }
}

static bool verify_checksum_signatures(const NkUpdateSigningKeys *keys, const char *checksum_text,
                                       size_t checksum_length, const char *signature_text,
                                       size_t signature_length, const char *signature_pq_text,
                                       size_t signature_pq_length, NkUpdateError *error) {
    return signature_result(nk_minisign_verify(&keys->classic, signature_text, signature_length,
                                               (const uint8_t *)checksum_text, checksum_length,
                                               NULL, NULL),
                            error) &&
           signature_result(nk_minisign2_verify(&keys->pq, signature_pq_text, signature_pq_length,
                                                (const uint8_t *)checksum_text, checksum_length,
                                                NULL, NULL),
                            error);
}

bool nk_update_expected_sha256(const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                               const char *checksum_text, size_t checksum_length,
                               const char *signature_text, size_t signature_length,
                               const char *signature_pq_text, size_t signature_pq_length,
                               char out_sha256[65], NkUpdateError *error) {
    clear_error(error);
    if (out_sha256) out_sha256[0] = '\0';
    if (!release || !out_sha256) return false;
    if (!keys) {
        no_signing_key_error(error);
        return false;
    }
    /* What the release lists decides first, then what was fetched. */
    if (!release->has_checksum) {
        checksum_missing_error(error);
        return false;
    }
    if (!nk_update_release_signed(release)) {
        signature_missing_error(error);
        return false;
    }
    if (!checksum_text) {
        checksum_missing_error(error);
        return false;
    }
    if (!signature_text || !signature_pq_text) {
        signature_missing_error(error);
        return false;
    }
    if (!verify_checksum_signatures(keys, checksum_text, checksum_length, signature_text,
                                    signature_length, signature_pq_text, signature_pq_length,
                                    error)) {
        return false;
    }
    if (!nk_update_parse_checksum(checksum_text, checksum_length, release->zip_name, out_sha256,
                                  error)) {
        return false;
    }
    if (release->zip_digest[0] && strcmp(release->zip_digest, out_sha256) != 0) {
        out_sha256[0] = '\0';
        set_error(error, "UPDATE_CHECKSUM_CONFLICT", NK_UI_STR(UPDATE_CHECKSUM_CONFLICT_TITLE),
                  NK_UI_STR(UPDATE_CHECKSUM_CONFLICT_BODY));
        return false;
    }
    return true;
}

/* ---- Network -------------------------------------------------------------------- */

static bool url_host_allowed(const char *url, const char *allowed_hosts) {
    static const char scheme[] = "https://";
    const char *host;
    size_t length;
    if (!url || !allowed_hosts || strncmp(url, scheme, sizeof(scheme) - 1) != 0) return false;
    host = url + sizeof(scheme) - 1;
    length = strcspn(host, "/?#");
    if (length == 0 || memchr(host, '@', length) || memchr(host, ':', length)) return false;
    for (const char *cur = allowed_hosts; *cur;) {
        size_t entry = strcspn(cur, ";");
        if (entry == length) {
            size_t i = 0;
            while (i < length) {
                char a = host[i];
                char b = cur[i];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (a != b) break;
                i++;
            }
            if (i == length) return true;
        }
        cur += entry;
        if (*cur == ';') cur++;
    }
    return false;
}

static void offline_error(NkUpdateError *error) {
    set_error(error, "UPDATE_OFFLINE", NK_UI_STR(UPDATE_OFFLINE_TITLE),
              NK_UI_STR(UPDATE_OFFLINE_BODY));
}

/* GitHub answered with a status that is not 200, such as 403 or 429 after too many requests
   from one address, or a server error. The status goes to detail for the developer log. */
static void github_refused_error(int status, NkUpdateError *error) {
    set_error(error, "UPDATE_GITHUB_REFUSED", NK_UI_STR(UPDATE_GITHUB_REFUSED_TITLE),
              NK_UI_STR(UPDATE_GITHUB_REFUSED_BODY));
    if (error) snprintf(error->detail, sizeof(error->detail), "HTTP %d", status);
}

/* 407 is a proxy on the way asking for a sign-in: GitHub was not reached (#5666). */
static void proxy_sign_in_error(NkUpdateError *error) {
    set_error(error, "UPDATE_PROXY_SIGN_IN", NK_UI_STR(UPDATE_PROXY_SIGN_IN_TITLE),
              NK_UI_STR(UPDATE_PROXY_SIGN_IN_BODY));
    if (error) snprintf(error->detail, sizeof(error->detail), "HTTP 407 (proxy sign-in)");
}
static bool answered_refusal(int status) {
    return status != 0 && status != 200 && status != 407;
}

/* A request the transport did not open: the host has no HTTPS client to send it with
   (PACKAGE_HTTP_REFUSED_NO_CLIENT), GitHub refused it, or GitHub was not reached. The
   transport's own words, a TLS failure's among them, go to detail for the developer log. */
static void unopened_error(const PackageHttpResponse *response, NkUpdateError *error) {
    if (response->refused && strcmp(response->refused, PACKAGE_HTTP_REFUSED_LOCAL_CURL) == 0) {
        set_error(error, "UPDATE_TRANSPORT_MISSING", NK_UI_STR(UPDATE_TRANSPORT_LOCAL_CURL_TITLE),
                  NK_UI_STR(UPDATE_TRANSPORT_LOCAL_CURL_BODY));
        return;
    }
    if (response->refused && strcmp(response->refused, PACKAGE_HTTP_REFUSED_NO_CLIENT) == 0) {
        set_error(error, "UPDATE_TRANSPORT_MISSING", NK_UI_STR(UPDATE_TRANSPORT_MISSING_TITLE),
                  NK_UI_STR(UPDATE_TRANSPORT_MISSING_BODY));
        return;
    }
    if (answered_refusal(response->http_status)) {
        github_refused_error(response->http_status, error);
        return;
    }
    if (response->http_status == 407) {
        proxy_sign_in_error(error);
        return;
    }
    offline_error(error);
    if (error && response->failure) {
        snprintf(error->detail, sizeof(error->detail), "%s", response->failure);
    }
}

PackageHttpOpen nk_update_transport(PackageHttpOpen transport, void **context,
                                    PackageHttpOptions *native) {
    const PackageHttpOptions *given = (const PackageHttpOptions *)*context;
    if (transport) return transport;
    native->user_agent = NK_UPDATE_USER_AGENT;
    native->cancel = given ? given->cancel : NULL;
    *context = native;
    return package_builder_native_transport();
}

static bool unsupported(NkUpdateError *error) {
    set_error(error, "UPDATE_PLATFORM_UNSUPPORTED", NK_UI_STR(UPDATE_TITLE_NOT_AVAILABLE),
              NK_UI_STR(UPDATE_CHECK_UNSUPPORTED_BODY));
    return false;
}

/* Reads a whole answer of at most cap bytes into a NUL-terminated buffer. When the request
   was answered with a status that is not 200, *refused_status (when given) is that status. */
static bool fetch_text(PackageHttpOpen transport, void *context, const char *url,
                       const char *allowed_hosts, size_t cap, char **out, size_t *out_length,
                       int *refused_status, NkUpdateError *error) {
    PackageHttpResponse response;
    char *buffer = NULL;
    size_t capacity;
    size_t used = 0;
    bool ok = false;
    *out = NULL;
    *out_length = 0;
    memset(&response, 0, sizeof(response));
    if (refused_status) *refused_status = 0;
    if (!url_host_allowed(url, allowed_hosts)) return unexpected_release(error);
    if (!transport(context, url, allowed_hosts, &response)) {
        if (refused_status) *refused_status = response.http_status;
        unopened_error(&response, error);
        return false;
    }
    if (!response.final_url || !url_host_allowed(response.final_url, allowed_hosts) ||
        !response.read) {
        set_error(error, "UPDATE_REDIRECT_REJECTED", NK_UI_STR(UPDATE_TITLE_UNEXPECTED_ANSWER),
                  NK_UI_STR(UPDATE_REDIRECT_REJECTED_BODY));
        goto done;
    }
    if (response.has_content_length && response.content_length > cap) goto too_large;
    /* The buffer starts at the announced size; a body that runs past it grows it to
       cap, so the answer is read the same way whatever its Content-Length says. */
    capacity = response.has_content_length ? (size_t)response.content_length : cap;
    buffer = (char *)malloc(capacity + 1);
    if (!buffer) {
        offline_error(error);
        goto done;
    }
    for (;;) {
        size_t count = 0;
        if (used == capacity && capacity < cap) {
            unsigned char extra;
            char *grown;
            if (!response.read(response.context, &extra, 1, &count)) {
                offline_error(error);
                goto done;
            }
            if (count == 0) break;
            grown = (char *)realloc(buffer, cap + 1);
            if (!grown) {
                offline_error(error);
                goto done;
            }
            buffer = grown;
            capacity = cap;
            buffer[used++] = (char)extra;
            continue;
        }
        if (used == cap) {
            unsigned char extra;
            if (!response.read(response.context, &extra, 1, &count)) {
                offline_error(error);
                goto done;
            }
            if (count != 0) goto too_large;
            break;
        }
        if (!response.read(response.context, (unsigned char *)buffer + used, capacity - used,
                           &count)) {
            offline_error(error);
            goto done;
        }
        if (count == 0) break;
        used += count;
    }
    buffer[used] = '\0';
    *out = buffer;
    *out_length = used;
    buffer = NULL;
    ok = true;
    goto done;
too_large:
    set_error(error, "UPDATE_ANSWER_TOO_LARGE", NK_UI_STR(UPDATE_TITLE_UNEXPECTED_ANSWER),
              NK_UI_STR(UPDATE_ANSWER_TOO_LARGE_BODY));
done:
    free(buffer);
    if (response.close) response.close(response.context);
    return ok;
}

bool nk_update_check_supported(void) {
    return package_builder_native_transport() != NULL;
}

bool nk_update_check_available(PackageHttpOpen transport) {
    return transport != NULL || nk_update_check_supported();
}

bool nk_update_check(const NkUpdateTarget *target, PackageHttpOpen transport,
                     void *transport_context, const char *current_version,
                     NkUpdateCheckResult *result, NkUpdateError *error) {
    PackageHttpOptions native;
    char *json = NULL;
    size_t length = 0;
    int status = 0;
    bool ok;
    clear_error(error);
    if (!result) return false;
    memset(result, 0, sizeof(*result));
    if (!nk_semver_parse(current_version, &result->current)) {
        set_error(error, "UPDATE_VERSION_UNKNOWN", NK_UI_STR(UPDATE_VERSION_UNKNOWN_TITLE),
                  NK_UI_STR(UPDATE_VERSION_UNKNOWN_BODY));
        return false;
    }
    transport = nk_update_transport(transport, &transport_context, &native);
    if (!transport) return unsupported(error);
    if (!fetch_text(transport, transport_context, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS,
                    NK_UPDATE_MAX_RELEASES_BYTES, &json, &length, &status, error)) {
        /* GitHub answers 404 while the repository has no full release. */
        if (status == 404) {
            set_error(error, "UPDATE_NO_RELEASES", NK_UI_STR(UPDATE_NO_RELEASES_TITLE),
                      NK_UI_STR(UPDATE_NO_RELEASES_BODY));
            if (error) error->detail[0] = '\0';
        }
        return false;
    }
    ok = nk_update_parse_releases(target, json, length, &result->newest, error);
    free(json);
    if (ok) result->newer = nk_semver_compare(&result->newest.semver, &result->current) > 0;
    return ok;
}

/* The transport of the release file's download, which keeps the status of an answer that
   failed: package_builder_download_verified reports that as a network error. */
typedef struct {
    PackageHttpOpen open;
    void *context;
    int failed_status;
} StatusTransport;

static bool status_transport_open(void *context, const char *url, const char *allowed_hosts,
                                  PackageHttpResponse *response) {
    StatusTransport *transport = (StatusTransport *)context;
    if (transport->open(transport->context, url, allowed_hosts, response)) return true;
    transport->failed_status = response->http_status;
    return false;
}

/* The verified download's failure, in the update's words. */
static void download_error(const char *code, NkUpdateError *error) {
    if (strcmp(code, "OFFLINE_OR_NETWORK_ERROR") == 0) {
        offline_error(error);
    } else if (strcmp(code, "HASH_MISMATCH") == 0) {
        set_error(error, "UPDATE_HASH_MISMATCH", NK_UI_STR(UPDATE_HASH_MISMATCH_TITLE),
                  NK_UI_STR(UPDATE_HASH_MISMATCH_BODY));
    } else if (strcmp(code, "SIZE_MISMATCH") == 0 || strcmp(code, "TRUNCATED_BODY") == 0) {
        set_error(error, "UPDATE_INCOMPLETE_DOWNLOAD", NK_UI_STR(UPDATE_INCOMPLETE_DOWNLOAD_TITLE),
                  NK_UI_STR(UPDATE_INCOMPLETE_DOWNLOAD_BODY));
    } else if (strcmp(code, "INSTALL_CANCELLED") == 0) {
        set_error(error, "UPDATE_DOWNLOAD_CANCELLED", NK_UI_STR(UPDATE_DOWNLOAD_CANCELLED_TITLE),
                  NK_UI_STR(UPDATE_DOWNLOAD_CANCELLED_BODY));
    } else if (strcmp(code, "REDIRECT_REJECTED") == 0) {
        set_error(error, "UPDATE_REDIRECT_REJECTED", NK_UI_STR(UPDATE_TITLE_UNEXPECTED_ANSWER),
                  NK_UI_STR(UPDATE_DOWNLOAD_REDIRECT_REJECTED_BODY));
    } else if (strcmp(code, "PLATFORM_UNSUPPORTED") == 0) {
        (void)unsupported(error);
    } else if (strcmp(code, "DISK_FULL") == 0) {
        set_error(error, "UPDATE_SAVE_FAILED", NK_UI_STR(UPDATE_SAVE_FAILED_TITLE),
                  NK_UI_STR(UPDATE_DISK_FULL_BODY));
    } else if (strcmp(code, "DESTINATION_WRITE_FAILED") == 0 ||
               strcmp(code, "DISK_WRITE_FAILED") == 0 || strcmp(code, "PATH_TOO_LONG") == 0) {
        set_error(error, "UPDATE_SAVE_FAILED", NK_UI_STR(UPDATE_SAVE_FAILED_TITLE),
                  NK_UI_STR(UPDATE_SAVE_FAILED_BODY));
    } else {
        set_error(error, "UPDATE_DOWNLOAD_FAILED", NK_UI_STR(UPDATE_DOWNLOAD_FAILED_TITLE),
                  NK_UI_STR(UPDATE_DOWNLOAD_FAILED_BODY));
    }
}

static bool download_release(PackageHttpOpen transport, void *transport_context,
                             const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                             const char *downloads_dir, PackageDownloadContinue progress,
                             void *progress_context, char *out_zip_path, size_t out_zip_path_size,
                             NkUpdateArchiveIdentity *out_identity, NkUpdateError *error) {
    PackageHttpOptions native;
    PackagePrerequisite item;
    StatusTransport download;
    char *checksum = NULL;
    size_t checksum_length = 0;
    char *signature = NULL;
    size_t signature_length = 0;
    char *signature_pq = NULL;
    size_t signature_pq_length = 0;
    char destination[NK_MAX_PATH];
    char code[48] = "";
    bool trusted;
    int n;
    clear_error(error);
    if (out_identity) memset(out_identity, 0, sizeof(*out_identity));
    if (out_zip_path && out_zip_path_size) out_zip_path[0] = '\0';
    if (!release || !downloads_dir || !out_zip_path || !release->has_zip) {
        set_error(error, "UPDATE_NO_WINDOWS_ZIP", NK_UI_STR(UPDATE_NO_DOWNLOAD_TITLE),
                  NK_UI_STR(UPDATE_NO_DOWNLOAD_BODY));
        return false;
    }
    /* Nothing is fetched that could not be checked: no keys, no checksum file or
       either signature missing stops here, before any request. */
    memset(&item, 0, sizeof(item));
    if (!keys || !release->has_checksum || !nk_update_release_signed(release)) {
        return nk_update_expected_sha256(release, keys, NULL, 0, NULL, 0, NULL, 0, item.sha256,
                                         error);
    }
    transport = nk_update_transport(transport, &transport_context, &native);
    if (!transport) return unsupported(error);
    if (!fetch_text(transport, transport_context, release->checksum_url,
                    NK_UPDATE_DOWNLOAD_HOSTS, NK_UPDATE_MAX_CHECKSUM_BYTES, &checksum,
                    &checksum_length, NULL, error)) {
        return false;
    }
    if (!fetch_text(transport, transport_context, release->signature_url,
                    NK_UPDATE_DOWNLOAD_HOSTS, NK_UPDATE_MAX_SIGNATURE_BYTES, &signature,
                    &signature_length, NULL, error)) {
        free(checksum);
        return false;
    }
    if (!fetch_text(transport, transport_context, release->signature_pq_url,
                    NK_UPDATE_DOWNLOAD_HOSTS, NK_UPDATE_MAX_SIGNATURE_PQ_BYTES, &signature_pq,
                    &signature_pq_length, NULL, error)) {
        free(signature);
        free(checksum);
        return false;
    }
    trusted = nk_update_expected_sha256(release, keys, checksum, checksum_length, signature,
                                        signature_length, signature_pq, signature_pq_length,
                                        item.sha256, error);
    free(signature_pq);
    free(signature);
    free(checksum);
    if (!trusted) return false;
    n = snprintf(destination, sizeof(destination), "%s%c%s", downloads_dir,
                 nk_platform_path_separator(), release->zip_name);
    if (n < 0 || (size_t)n >= sizeof(destination) || (size_t)n >= out_zip_path_size ||
        !nk_platform_mkdir_p(downloads_dir)) {
        download_error("DESTINATION_WRITE_FAILED", error);
        return false;
    }
    /* An earlier download of the same version is replaced, never trusted. */
    if (nk_platform_file_exists(destination) && nk_remove_utf8(destination) != 0) {
        download_error("DESTINATION_WRITE_FAILED", error);
        return false;
    }
    snprintf(item.id, sizeof(item.id), "nakagawa-update");
    snprintf(item.name, sizeof(item.name), "%s", release->zip_name);
    snprintf(item.version, sizeof(item.version), "%.47s", release->version);
    snprintf(item.host, sizeof(item.host), "github.com");
    snprintf(item.allowed_hosts, sizeof(item.allowed_hosts), "%s", NK_UPDATE_DOWNLOAD_HOSTS);
    snprintf(item.url, sizeof(item.url), "%s", release->zip_url);
    snprintf(item.filename, sizeof(item.filename), "%s", release->zip_name);
    item.size_bytes = release->zip_size;
    download.open = transport;
    download.context = transport_context;
    download.failed_status = 0;
    if (!package_builder_download_verified(&item, destination, status_transport_open, &download,
                                           progress, progress_context, code, sizeof(code),
                                           NULL, 0)) {
        if (answered_refusal(download.failed_status)) {
            github_refused_error(download.failed_status, error);
        } else if (download.failed_status == 407) {
            proxy_sign_in_error(error);
        } else {
            download_error(code, error);
        }
        return false;
    }
    /* Antivirus software may remove a file as soon as it is written: on Windows the card
       names Windows Security, elsewhere only what to do. */
    if (!nk_platform_file_exists(destination)) {
        set_error(error, "UPDATE_DOWNLOAD_REMOVED", NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_TITLE),
                  nk_platform_host_kind() == NK_HOST_WINDOWS
                      ? NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_BODY)
                      : NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_DEVICE_BODY));
        return false;
    }
    snprintf(out_zip_path, out_zip_path_size, "%s", destination);
    if (out_identity) {
        memcpy(out_identity->sha256, item.sha256, sizeof(out_identity->sha256));
        out_identity->size_bytes = item.size_bytes;
    }
    return true;
}

bool nk_update_download(PackageHttpOpen transport, void *transport_context,
                        const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                        const char *downloads_dir, PackageDownloadContinue progress,
                        void *progress_context, char *out_zip_path, size_t out_zip_path_size,
                        NkUpdateArchiveIdentity *out_identity, NkUpdateError *error) {
    NkUpdateError failure;
    if (download_release(transport, transport_context, release, keys, downloads_dir, progress,
                         progress_context, out_zip_path, out_zip_path_size, out_identity,
                         &failure)) {
        clear_error(error);
        return true;
    }
    /* A request that a cancel ended reads as a lost connection. Only progress knows that the
       user stopped it (#5211). */
    if (strcmp(failure.code, "UPDATE_OFFLINE") == 0 && progress &&
        !progress(progress_context, 0u, release->zip_size)) {
        download_error("INSTALL_CANCELLED", &failure);
    }
    if (error) *error = failure;
    return false;
}

bool nk_update_error_distrusts_release(const char *code) {
    return code && (strcmp(code, "UPDATE_SIGNATURE_INVALID") == 0 ||
                    strcmp(code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 ||
                    strcmp(code, "UPDATE_HASH_MISMATCH") == 0 ||
                    strcmp(code, "UPDATE_CHECKSUM_CONFLICT") == 0);
}

bool nk_update_error_leaves_checked_download(const char *code) {
    return code && !nk_update_error_distrusts_release(code) &&
           strcmp(code, "UPDATE_DOWNLOAD_REMOVED") != 0 &&
           strcmp(code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") != 0;
}

/* ---- Install -------------------------------------------------------------------- */

static size_t trimmed_length(const char *path) {
    size_t length = strlen(path);
    while (length > 1 && (path[length - 1] == '/' || path[length - 1] == '\\')) length--;
    return length;
}

/* The start of the last component of path[0..length). */
static size_t last_component(const char *path, size_t length) {
    size_t i = length;
    while (i > 0 && path[i - 1] != '/' && path[i - 1] != '\\') i--;
    return i;
}

/* The length of the release file's name without its suffix, which is the new version's
   folder name: ".zip" for the Windows ZIP, ".tar.gz" for the Linux archive. 0 for a name
   with neither, or with a path in it. */
static size_t archive_stem_length(const char *name) {
    size_t length;
    if (strchr(name, '/') || strchr(name, '\\')) return 0;
    length = strlen(name);
    if (length > 4 && strcmp(name + length - 4, ".zip") == 0) return length - 4;
    if (length > 7 && strcmp(name + length - 7, ".tar.gz") == 0) return length - 7;
    return 0;
}

bool nk_update_install_folder(const char *exe_dir, const char *downloads_dir,
                              const char *zip_name, char *out, size_t out_size) {
    char marker[NK_MAX_PATH];
    size_t name_length;
    int n = -1;
    if (!downloads_dir || !zip_name || !out || out_size == 0) return false;
    out[0] = '\0';
    name_length = archive_stem_length(zip_name);
    if (name_length == 0) return false;
    if (exe_dir && exe_dir[0]) {
        /* <parent>/<install>/bin/<player>: a release folder's layout, unpacked from the
           Windows ZIP or the Linux archive. */
        size_t bin_end = trimmed_length(exe_dir);
        size_t bin_start = last_component(exe_dir, bin_end);
        if (bin_end - bin_start == 3 && strncmp(exe_dir + bin_start, "bin", 3) == 0 &&
            bin_start > 1) {
            size_t install_end = bin_start - 1;
            size_t install_start = last_component(exe_dir, install_end);
            /* The file that makes <install> a release folder: the Windows ZIP's START
               HERE.txt; elsewhere SHA256SUMS.txt, which every release folder holds (the
               Linux archive may carry no START HERE.txt, which tools/stage_install.py
               writes for the Windows ZIP's readers). */
            int m = snprintf(marker, sizeof(marker),
                             nk_platform_host_kind() == NK_HOST_WINDOWS ? "%.*s%cSTART HERE.txt"
                                                                        : "%.*s%cSHA256SUMS.txt",
                             (int)install_end, exe_dir, nk_platform_path_separator());
            if (install_start > 1 && m > 0 && (size_t)m < sizeof(marker) &&
                nk_platform_file_exists(marker)) {
                n = snprintf(out, out_size, "%.*s%.*s", (int)install_start, exe_dir,
                             (int)name_length, zip_name);
            }
        }
    }
    if (n < 0) {
        n = snprintf(out, out_size, "%s%c%.*s", downloads_dir, nk_platform_path_separator(),
                     (int)name_length, zip_name);
    }
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

bool nk_update_portable_install_folder(const char *exe_dir, const char *zip_name,
                                       char *out, size_t out_size) {
    size_t name_length;
    size_t copy_end;
    size_t copy_start;
    int n;
    if (!exe_dir || !exe_dir[0] || !zip_name || !out || out_size == 0) return false;
    out[0] = '\0';
    name_length = archive_stem_length(zip_name);
    if (name_length == 0) return false;
    /* The copy's own folder: the one that holds bin, or the executable's folder. */
    copy_end = trimmed_length(exe_dir);
    {
        size_t bin_start = last_component(exe_dir, copy_end);
        if (copy_end - bin_start == 3 && strncmp(exe_dir + bin_start, "bin", 3) == 0 &&
            bin_start > 1) {
            copy_end = bin_start - 1;
        }
    }
    copy_start = last_component(exe_dir, copy_end);
    /* A bin folder at a drive's or the file system's root: the copy is that root, with
       nothing beside it. */
    if (copy_start <= 1 || copy_start >= copy_end) return false;
    n = snprintf(out, out_size, "%.*s%.*s", (int)copy_start, exe_dir, (int)name_length, zip_name);
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}

#if defined(UPDATE_INSTALL_WINDOWS) || defined(UPDATE_INSTALL_LINUX)
/* name has a path component of dots alone ("..", "..."), with either separator; dots
   inside a file name ("notes..txt") are not one. */
static bool has_dots_component(const char *name) {
    while (*name) {
        size_t n = strcspn(name, "/\\");
        if (n >= 2 && strspn(name, ".") == n) return true;
        name += n;
        if (*name) name++;
    }
    return false;
}

/* Every file the release's SHA256SUMS.txt lists is present under root. The
   archive itself was verified, so a missing file means unpacking lost it (an
   antivirus removal, a full disk). Writes the first missing file to missing;
   *too_long says instead that a listed file's path does not fit under root, or is
   longer than the player can open: Windows' tar.exe writes such a file, and the
   player then does not find it. The list names files with "/" on every host. */
static bool listed_files_present(const char *root, char *missing, size_t missing_size,
                                 bool *sums_found, bool *too_long) {
    char sums_path[NK_MAX_PATH];
    char line[1024];
    size_t count = 0;
    FILE *sums;
    *sums_found = false;
    *too_long = false;
    missing[0] = '\0';
#if defined(UPDATE_INSTALL_WINDOWS)
    if (snprintf(sums_path, sizeof(sums_path), "%s\\SHA256SUMS.txt", root) >=
        (int)sizeof(sums_path)) {
#else
    if (snprintf(sums_path, sizeof(sums_path), "%s/SHA256SUMS.txt", root) >=
        (int)sizeof(sums_path)) {
#endif
        return false;
    }
    sums = nk_fopen_utf8(sums_path, "rb");
    if (!sums) return false;
    *sums_found = true;
    while (fgets(line, sizeof(line), sums)) {
        char path[NK_MAX_PATH];
        char *name = line;
        size_t length = strcspn(line, "\r\n");
        /* A line that filled the buffer before its end names a path longer than any
           that fits under root: it is reported as that, never read as two lines. */
        bool whole = line[length] != '\0' || length + 1 < sizeof(line) || feof(sums);
        line[length] = '\0';
        if (length == 0) continue;
        if (length < 67 || line[64] != ' ') {
            fclose(sums);
            snprintf(missing, missing_size, "SHA256SUMS.txt");
            return false;
        }
        name = line + 64;
        while (*name == ' ' || *name == '*') name++;
        if (!*name || name[0] == '/' || name[0] == '\\' || has_dots_component(name) ||
            strchr(name, ':')) {
            fclose(sums);
            snprintf(missing, missing_size, "%.200s", name);
            return false;
        }
        if (!whole || snprintf(path, sizeof(path), "%s%c%s", root, nk_platform_path_separator(),
                               name) >= (int)sizeof(path)) {
            fclose(sums);
            snprintf(missing, missing_size, "%.200s", name);
            *too_long = true;
            return false;
        }
#if defined(UPDATE_INSTALL_WINDOWS)
        for (char *c = path; *c; c++) if (*c == '/') *c = '\\';
#endif
        if (!nk_platform_file_exists(path)) {
            fclose(sums);
            snprintf(missing, missing_size, "%.200s", name);
            *too_long = nk_platform_path_exceeds_limit(path, false);
            return false;
        }
        count++;
    }
    fclose(sums);
    if (count == 0) snprintf(missing, missing_size, "SHA256SUMS.txt");
    return count > 0;
}
#endif

bool nk_update_installed_by_setup(const char *exe_dir) {
    char uninstaller[NK_MAX_PATH];
    size_t bin_end, bin_start, install_end;
    int n;
    if (!exe_dir || !exe_dir[0]) return false;
    /* <install>/bin, with Inno's uninstaller beside bin. */
    bin_end = trimmed_length(exe_dir);
    bin_start = last_component(exe_dir, bin_end);
    if (bin_end - bin_start != 3 || strncmp(exe_dir + bin_start, "bin", 3) != 0 || bin_start < 2) {
        return false;
    }
    install_end = bin_start - 1;
    n = snprintf(uninstaller, sizeof(uninstaller), "%.*s%cunins000.exe", (int)install_end, exe_dir,
                 nk_platform_path_separator());
    return n > 0 && (size_t)n < sizeof(uninstaller) && nk_platform_file_exists(uninstaller);
}

bool nk_update_refuse_for_setup_copy(const char *exe_dir, NkUpdateError *error) {
    clear_error(error);
    if (!nk_update_installed_by_setup(exe_dir)) return false;
    set_error(error, "UPDATE_INSTALLED_BY_SETUP", NK_UI_STR(UPDATE_INSTALLED_BY_SETUP_TITLE),
              NK_UI_STR(UPDATE_INSTALLED_BY_SETUP_BODY));
    return true;
}

/* The path of staging's mark file, NK_UPDATE_STAGING_MARK; false if it does not fit. */
static bool staging_mark_path(const char *staging, char *out, size_t out_size) {
    int n = snprintf(out, out_size, "%s%c%s", staging, nk_platform_path_separator(),
                     NK_UPDATE_STAGING_MARK);
    return n > 0 && (size_t)n < out_size;
}

/* Writes the mark that says staging is Nakagawa's own unpack in progress. */
static bool write_staging_mark(const char *mark) {
    FILE *file = nk_fopen_utf8(mark, "wb");
    bool written = file != NULL && fputs("Nakagawa is unpacking an update here.\n", file) != EOF;
    if (file != NULL && fclose(file) != 0) written = false;
    return written;
}

/* Removes a staging folder with its mark removed last. When the folder does not go (a
   file in it held open, a window open on the folder itself, a file still being deleted),
   it is marked again, so the next try still knows it as Nakagawa's own and removes it
   then. True once the folder is gone; false is reported by the caller. */
static bool remove_staging(const char *staging) {
    char mark[NK_MAX_PATH];
    if (nk_platform_remove_tree(staging, NK_UPDATE_STAGING_MARK) &&
        nk_platform_remove_tree(staging, NULL) && nk_platform_path_missing(staging)) {
        return true;
    }
    if (!nk_platform_path_missing(staging) && staging_mark_path(staging, mark, sizeof(mark))) {
        (void)write_staging_mark(mark);
    }
    return false;
}

static int move_host_remove(void *context, const char *path, int *os_error) {
    int removed = nk_remove_utf8(path);
    /* Read before any other call can change it. */
    *os_error = removed == 0 ? 0 : nk_platform_last_os_error();
    (void)context;
    return removed;
}

static int move_host_rename(void *context, const char *from, const char *to, int *os_error) {
    int moved = nk_rename_utf8(from, to);
    *os_error = moved == 0 ? 0 : nk_platform_last_os_error();
    (void)context;
    return moved;
}

static bool move_host_held(void *context, int os_error) {
    (void)context;
    return nk_platform_os_error_is_held(os_error);
}

static void move_host_pause(void *context, unsigned milliseconds) {
    (void)context;
    nk_platform_pause(milliseconds);
}

NkUpdateMoveResult nk_update_move_staging(const char *staging, const char *target_dir,
                                          const NkUpdateMoveHost *host) {
    static const NkUpdateMoveHost this_computer = {move_host_remove, move_host_rename,
                                                   move_host_held, move_host_pause, NULL};
    static const unsigned waits_ms[NK_UPDATE_MOVE_TRIES - 1] = {100u,  250u,  500u, 1000u,
                                                                1000u, 1000u, 1000u};
    char mark[NK_MAX_PATH];
    NkUpdateMoveResult result = NK_UPDATE_MOVE_FAILED;
    if (!staging || !target_dir || !staging_mark_path(staging, mark, sizeof(mark))) return result;
    if (!host) host = &this_computer;
    for (unsigned tried = 0u;;) {
        int os_error = 0;
        bool held;
        /* The mark was there during the whole unpack, so a program can hold it as well. */
        if (host->remove(host->context, mark, &os_error) != 0 && !nk_platform_path_missing(mark)) {
            result = NK_UPDATE_MOVE_MARK_LEFT;
        } else {
            os_error = 0;
            if (host->rename(host->context, staging, target_dir, &os_error) == 0) {
                return NK_UPDATE_MOVE_DONE;
            }
            result = NK_UPDATE_MOVE_FAILED;
            /* Marked again, so a copy the clean-up cannot remove, or one left by a player closed
               during the wait, is still Nakagawa's own to remove on the next try. */
            (void)write_staging_mark(mark);
        }
        held = host->held(host->context, os_error) && nk_platform_dir_exists(staging) &&
               nk_platform_path_missing(target_dir);
        if (++tried == NK_UPDATE_MOVE_TRIES || !held) break;
        host->pause(host->context, waits_ms[tried - 1u]);
    }
    (void)remove_staging(staging);
    return result;
}

bool nk_update_claim_staging(const char *staging, NkUpdateError *error) {
    char mark[NK_MAX_PATH];
    char text[512];
    clear_error(error);
    if (!staging || !staging[0] || !staging_mark_path(staging, mark, sizeof(mark)) ||
        nk_platform_path_exceeds_limit(staging, true) ||
        nk_platform_path_exceeds_limit(mark, false)) {
        set_error(error, "UPDATE_INSTALL_PATH", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                  UPDATE_INSTALL_TEXT(UPDATE_INSTALL_PATH_TOO_LONG_BODY,
                                      UPDATE_INSTALL_PATH_TOO_LONG_BODY_LINUX));
        return false;
    }
    if (!nk_platform_path_missing(staging)) {
        if (!nk_platform_file_exists(mark)) {
            snprintf(text, sizeof(text),
                     NK_UI_STR(UPDATE_INSTALL_LEFTOVER_BODY),
                     staging);
            set_error(error, "UPDATE_INSTALL_LEFTOVER", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
            return false;
        }
        /* Nakagawa's own unpack from an earlier try that never finished: nothing in it
           was ever in use, and the running version's folder is elsewhere. */
        if (!remove_staging(staging)) {
            snprintf(text, sizeof(text),
                     NK_UI_STR(UPDATE_INSTALL_LEFTOVER_IN_USE_BODY), staging);
            set_error(error, "UPDATE_INSTALL_LEFTOVER_IN_USE", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
            return false;
        }
    }
    if (!nk_platform_mkdir_p(staging)) {
        snprintf(text, sizeof(text),
                 UPDATE_INSTALL_TEXT(UPDATE_INSTALL_CREATE_FAILED_BODY,
                                     UPDATE_INSTALL_CREATE_FAILED_BODY_LINUX), staging);
        set_error(error, "UPDATE_INSTALL_NOT_WRITABLE", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
        return false;
    }
    if (!write_staging_mark(mark)) {
        (void)nk_platform_remove_tree(staging, NULL);
        snprintf(text, sizeof(text),
                 UPDATE_INSTALL_TEXT(UPDATE_INSTALL_MARK_FAILED_BODY,
                                     UPDATE_INSTALL_MARK_FAILED_BODY_LINUX), staging);
        set_error(error, "UPDATE_INSTALL_NOT_WRITABLE", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
        return false;
    }
    return true;
}

#if defined(UPDATE_INSTALL_WINDOWS)
/* Windows' own tar.exe, from the system folder: never one found on PATH. */
static bool find_unpacker(char *out, size_t out_size) {
    WCHAR system_directory_w[MAX_PATH];
    char system_directory[NK_MAX_PATH];
    DWORD length = GetSystemDirectoryW(system_directory_w,
                                       sizeof(system_directory_w) / sizeof(system_directory_w[0]));
    return length && length < sizeof(system_directory_w) / sizeof(system_directory_w[0]) &&
           WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, system_directory_w, -1,
                               system_directory, sizeof(system_directory), NULL, NULL) > 0 &&
           snprintf(out, out_size, "%s\\tar.exe", system_directory) < (int)out_size;
}
#elif defined(UPDATE_INSTALL_LINUX)
/* The system's tar by its fixed path, /usr/bin/tar then /bin/tar, as Windows names
   System32\tar.exe: never one found on PATH. */
static bool find_unpacker(char *out, size_t out_size) {
    static const char *const candidates[] = { "/usr/bin/tar", "/bin/tar" };   /* data */
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (nk_platform_file_exists(candidates[i]) && access(candidates[i], X_OK) == 0) {
            return snprintf(out, out_size, "%s", candidates[i]) < (int)out_size;
        }
    }
    return false;
}

/* How deep a release's folders nest under its one folder at most; deeper is not a release. */
#define UPDATE_UNPACKED_MAX_DEPTH 32

/* A plain file met on the walk: its identity and its name relative to staging. */
typedef struct {
    uint64_t volume, id_high, id_low;
    char *name;
} UnpackedFile;

/* One walk over what tar left in staging (unpacked_tree_plain). */
typedef struct {
    char path[NK_MAX_PATH];   /* the folder being listed, then each entry in it */
    size_t rel_start;         /* where a name relative to staging starts in path */
    const char *top;          /* the release's one folder */
    int depth;                /* 0: staging itself */
    bool failed;
    char foreign[256];        /* the first entry that is not a release's */
    UnpackedFile *files;
    size_t file_count, file_capacity;
} UnpackedWalk;

static bool unpacked_foreign(UnpackedWalk *walk, const char *name) {
    if (!walk->failed) {
        snprintf(walk->foreign, sizeof(walk->foreign), "%.200s", name);
        walk->failed = true;
    }
    return false;
}

/* An entry the listing says is neither a plain file, a folder nor a link: a device, a pipe,
   a socket, or one whose details could not be read. */
static bool unpacked_skipped(const char *name, void *context) {
    UnpackedWalk *walk = (UnpackedWalk *)context;
    char shown[NK_MAX_PATH];
    snprintf(shown, sizeof(shown), "%s%s%s", walk->depth > 0 ? walk->path + walk->rel_start : "",
             walk->depth > 0 ? "/" : "", name);
    return unpacked_foreign(walk, shown);
}

static bool unpacked_remember(UnpackedWalk *walk, const NkDirSizedEntry *entry) {
    UnpackedFile *file;
    if (entry->volume == 0 && entry->id_high == 0 && entry->id_low == 0) return true;
    if (walk->file_count == walk->file_capacity) {
        size_t capacity = walk->file_capacity ? walk->file_capacity * 2u : 256u;
        UnpackedFile *grown = (UnpackedFile *)realloc(walk->files, capacity * sizeof(*grown));
        if (!grown) return false;
        walk->files = grown;
        walk->file_capacity = capacity;
    }
    file = &walk->files[walk->file_count];
    file->volume = entry->volume;
    file->id_high = entry->id_high;
    file->id_low = entry->id_low;
    {
        const char *name = walk->path + walk->rel_start;
        size_t size = strlen(name) + 1u;
        file->name = (char *)malloc(size);
        if (!file->name) return false;
        memcpy(file->name, name, size);
    }
    walk->file_count++;
    return true;
}

static bool unpacked_entry(const NkDirSizedEntry *entry, void *context) {
    UnpackedWalk *walk = (UnpackedWalk *)context;
    size_t length = strlen(walk->path);
    bool ok;
    if (snprintf(walk->path + length, sizeof(walk->path) - length, "/%s", entry->name) >=
        (int)(sizeof(walk->path) - length)) {
        walk->path[length] = '\0';
        return unpacked_skipped(entry->name, walk);
    }
    if (walk->depth == 0 && strcmp(entry->name, NK_UPDATE_STAGING_MARK) == 0) {
        ok = entry->kind == NK_DIR_ENTRY_FILE;
    } else if (walk->depth == 0 && strcmp(entry->name, walk->top) != 0) {
        ok = false;
    } else if (entry->kind == NK_DIR_ENTRY_DIR) {
        ok = walk->depth < UPDATE_UNPACKED_MAX_DEPTH;
        if (ok) {
            walk->depth++;
            ok = nk_platform_list_dir_sized(walk->path, unpacked_entry, unpacked_skipped, walk) &&
                 !walk->failed;
            walk->depth--;
        }
    } else {
        ok = entry->kind == NK_DIR_ENTRY_FILE && walk->depth > 0 && unpacked_remember(walk, entry);
    }
    if (!ok) unpacked_foreign(walk, walk->path + walk->rel_start);
    walk->path[length] = '\0';
    return ok;
}

static int unpacked_file_order(const void *a, const void *b) {
    const UnpackedFile *x = (const UnpackedFile *)a;
    const UnpackedFile *y = (const UnpackedFile *)b;
    if (x->volume != y->volume) return x->volume < y->volume ? -1 : 1;
    if (x->id_high != y->id_high) return x->id_high < y->id_high ? -1 : 1;
    if (x->id_low != y->id_low) return x->id_low < y->id_low ? -1 : 1;
    return strcmp(x->name, y->name);
}

/* What tar left in staging is a release's and nothing else (#5102): staging holds only its
   mark (a plain file) and the folder named top, and every entry under that folder is a
   folder or a plain file with one name, nested no deeper than a release nests. A symbolic
   link, a second name of a file (a hard link), a device, a pipe or a socket is refused, and
   so is any other entry beside top. GNU tar already writes nothing outside staging (it
   strips a leading "/" and every component up to the last "..", from link targets too, and
   makes a link to an absolute or ".." target only after every other entry), but a link the
   archive carries would still lead out of the new version once it is in place. Nothing is
   followed through a link. False with the first such entry's name, relative to staging, in
   foreign. */
static bool unpacked_tree_plain(const char *staging, const char *top, char *foreign,
                                size_t foreign_size) {
    UnpackedWalk *walk = (UnpackedWalk *)calloc(1, sizeof(*walk));
    bool ok;
    if (!walk) {
        snprintf(foreign, foreign_size, "%.200s", top);
        return false;
    }
    snprintf(walk->path, sizeof(walk->path), "%s", staging);
    walk->rel_start = strlen(walk->path) + 1u;
    walk->top = top;
    ok = nk_platform_list_dir_sized(walk->path, unpacked_entry, unpacked_skipped, walk) &&
         !walk->failed;
    if (!ok) unpacked_foreign(walk, top);
    if (ok && walk->file_count > 1u) {
        qsort(walk->files, walk->file_count, sizeof(walk->files[0]), unpacked_file_order);
        for (size_t i = 1; ok && i < walk->file_count; i++) {
            const UnpackedFile *a = &walk->files[i - 1u];
            const UnpackedFile *b = &walk->files[i];
            if (a->volume == b->volume && a->id_high == b->id_high && a->id_low == b->id_low) {
                ok = unpacked_foreign(walk, b->name);
            }
        }
    }
    snprintf(foreign, foreign_size, "%s", walk->foreign);
    for (size_t i = 0; i < walk->file_count; i++) free(walk->files[i].name);
    free(walk->files);
    free(walk);
    return ok;
}
#endif

bool nk_update_install_supported(void) {
#if defined(UPDATE_INSTALL_WINDOWS)
    return true;
#elif defined(UPDATE_INSTALL_LINUX)
    /* The one Linux release file is the x86-64 archive. */
    return UPDATE_BUILD_X64;
#elif defined(UPDATE_INSTALL_ANDROID)
    /* The system installer takes the APK (nk_platform_android_install_update). */
    return true;
#else
    return false;
#endif
}

bool nk_update_download_supported(void) {
    const NkHostKind host = nk_platform_host_kind();
    return host == NK_HOST_WINDOWS || host == NK_HOST_LINUX || host == NK_HOST_ANDROID;
}

bool nk_update_unpack_argv(const char *tar_path, const char *archive, const char *staging,
                           char *archive_arg, size_t archive_arg_size,
                           const char *argv[NK_UPDATE_UNPACK_ARGV_MAX]) {
    size_t count = 0;
    int written;
    if (!tar_path || !archive || !staging || !archive_arg || archive_arg_size == 0u || !argv) {
        return false;
    }
#if defined(UPDATE_INSTALL_LINUX)
    /* GNU tar reads a name with a colon before its first "/" as another computer's file
       (host:file), so the archive is always named by a path with a "/" first. */
    written = snprintf(archive_arg, archive_arg_size, "%s%s", archive[0] == '/' ? "" : "./", archive);
#else
    written = snprintf(archive_arg, archive_arg_size, "%s", archive);
#endif
    argv[count++] = tar_path;
#if defined(UPDATE_INSTALL_LINUX)
    /* Run as root, GNU tar would give each file the archive's owner and keep its setuid,
       setgid and sticky bits; the signed archive never needs either. */
    argv[count++] = "--no-same-owner";
    argv[count++] = "--no-same-permissions";
#endif
    argv[count++] = "-xf";
    argv[count++] = archive_arg;
    argv[count++] = "-C";
    argv[count++] = staging;
    argv[count] = NULL;
    return written >= 0 && written < (int)archive_arg_size;
}

/* Why the downloaded file was not unpacked. */
typedef enum {
    ARCHIVE_UNREADABLE,   /* it could not be read, or there is nothing to compare it with */
    ARCHIVE_MISSING,
    ARCHIVE_CHANGED       /* not the file the download was verified as */
} ArchiveProblem;

#if defined(UPDATE_INSTALL_WINDOWS) || defined(UPDATE_INSTALL_LINUX)
static void refuse_archive(const char *path, ArchiveProblem problem, NkUpdateError *error) {
    if (problem == ARCHIVE_CHANGED) {
        set_error(error, "UPDATE_HASH_MISMATCH", NK_UI_STR(UPDATE_HASH_MISMATCH_TITLE),
                  nk_remove_utf8(path) == 0 ? NK_UI_STR(UPDATE_HASH_MISMATCH_BODY)
                                            : NK_UI_STR(UPDATE_SIGNATURE_INVALID_BODY));
    } else if (problem == ARCHIVE_MISSING) {
        set_error(error, "UPDATE_DOWNLOAD_REMOVED", NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_TITLE),
                  UPDATE_INSTALL_TEXT(UPDATE_DOWNLOAD_REMOVED_BODY,
                                      UPDATE_DOWNLOAD_REMOVED_ELSEWHERE_BODY));
    } else {
        set_error(error, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                  UPDATE_INSTALL_TEXT(UPDATE_DOWNLOAD_FAILED_BODY,
                                      UPDATE_INSTALL_ARCHIVE_UNVERIFIED_BODY));
    }
}
#endif

#if defined(UPDATE_INSTALL_WINDOWS) || defined(UPDATE_INSTALL_ANDROID)
/* The downloaded file when it is still the one the download was verified as; else NULL and why.
   On Windows no other program can change or replace it while it is open. Android's is in the
   app's own folder, and its installer compares the copy it installs again (AppUpdate.java). */
static FILE *open_verified_archive(const char *path, const NkUpdateArchiveIdentity *identity,
                                   ArchiveProblem *problem) {
    NkSha256 hash;
    unsigned char buffer[16 * 1024];
    unsigned char digest[32];
    char hex[65];
    size_t count;
    bool shared = false;
    FILE *zip;

    *problem = ARCHIVE_UNREADABLE;
    if (!identity || identity->sha256[64] != '\0' || !hex_span(identity->sha256, 64)) return NULL;
    zip = nk_platform_open_read_deny_writes(path, &shared);
    if (!zip) {
        if (errno == ENOENT) *problem = ARCHIVE_MISSING;
        return NULL;
    }
    if (!shared) {
        nk_sha256_init(&hash);
        while ((count = fread(buffer, 1, sizeof(buffer), zip)) > 0) {
            nk_sha256_update(&hash, buffer, count);
        }
        nk_sha256_finish(&hash, digest);
        for (size_t i = 0; i < sizeof(digest); i++) {
            snprintf(hex + i * 2, 3, "%02x", (unsigned)digest[i]);
        }
        if (!ferror(zip)) {
            if (strcmp(hex, identity->sha256) == 0) return zip;
            *problem = ARCHIVE_CHANGED;
        }
    }
    fclose(zip);
    return NULL;
}
#endif

#if defined(UPDATE_INSTALL_LINUX)
/* Check the immutable snapshot, then pass that same file to tar. Keeping the original
   download open alone would still allow writes to its inode after verification. */
static FILE *open_verified_archive(const char *path, const NkUpdateArchiveIdentity *identity,
                                   ArchiveProblem *problem) {
    FILE *source = NULL;
    FILE *snapshot = NULL;
    unsigned char buffer[65536];
    unsigned char digest[32];
    char hex[65];
    struct stat st;
    NkSha256 hash;
    uint64_t remaining;
    size_t count;
    int fd;
    bool verified = false;

    *problem = ARCHIVE_UNREADABLE;
    if (!identity || !identity->size_bytes || identity->sha256[64] != '\0' ||
        !hex_span(identity->sha256, 64)) return NULL;
    fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno == ENOENT) *problem = ARCHIVE_MISSING;
        return NULL;
    }
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size >= 0) {
        if ((uint64_t)st.st_size == identity->size_bytes) source = fdopen(fd, "rb");
        else *problem = ARCHIVE_CHANGED;
    }
    if (!source) {
        close(fd);
        return NULL;
    }
    fd = memfd_create("nakagawa-update", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (fd >= 0) {
        snapshot = fdopen(fd, "w+b");
        if (!snapshot) close(fd);
    }
    if (!snapshot) goto done;

    /* The checked transfer size bounds the copy, even if the source grows while open. */
    for (remaining = identity->size_bytes; remaining > 0; remaining -= count) {
        count = remaining < sizeof(buffer) ? (size_t)remaining : sizeof(buffer);
        if (fread(buffer, 1, count, source) != count) {
            if (feof(source)) *problem = ARCHIVE_CHANGED;   /* shorter than it was */
            goto done;
        }
        if (fwrite(buffer, 1, count, snapshot) != count) goto done;
    }
    if (fgetc(source) != EOF) {
        *problem = ARCHIVE_CHANGED;   /* longer than it was */
        goto done;
    }
    if (ferror(source) || fflush(snapshot) != 0 ||
        fcntl(fd, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK) != 0 ||
        fseek(snapshot, 0, SEEK_SET) != 0) goto done;

    nk_sha256_init(&hash);
    while ((count = fread(buffer, 1, sizeof(buffer), snapshot)) != 0) {
        nk_sha256_update(&hash, buffer, count);
    }
    if (ferror(snapshot) || fseek(snapshot, 0, SEEK_SET) != 0) goto done;
    nk_sha256_finish(&hash, digest);
    for (size_t i = 0; i < sizeof(digest); i++) {
        snprintf(hex + i * 2, 3, "%02x", (unsigned)digest[i]);
    }
    verified = strcmp(hex, identity->sha256) == 0;
    if (!verified) *problem = ARCHIVE_CHANGED;

done:
    fclose(source);
    if (!verified && snapshot) fclose(snapshot);
    return verified ? snapshot : NULL;
}
#endif

typedef struct {
    NkSemver running;
    char name[sizeof(((NkUpdateRelease *)0)->zip_name)];   /* one APK to remove, or empty */
} InstalledApkSearch;

static bool find_installed_apk(const char *name, void *context) {
    InstalledApkSearch *search = (InstalledApkSearch *)context;
    char version[sizeof(((NkUpdateRelease *)0)->version)];
    char expected[sizeof(search->name)];
    NkSemver parsed;
    const size_t length = strlen(name);
    const char *suffix = strrchr(name, '.');
    const size_t apk_length = suffix && strcmp(suffix, ".part") == 0 ? (size_t)(suffix - name) : length;
    /* What the version "0" leaves of the name are the asset name's two ends: the version is what
       stands between them. */
    if (!nk_update_asset_name(NK_UPDATE_PLATFORM_ANDROID_ARM64, "0", expected, sizeof(expected))) {
        return true;
    }
    const size_t before = strcspn(expected, "0");
    const size_t ends = strlen(expected) - 1u;
    if (apk_length <= ends || apk_length - ends >= sizeof(version) || length >= sizeof(search->name)) {
        return true;
    }
    memcpy(version, name + before, apk_length - ends);
    version[apk_length - ends] = '\0';
    /* The release reader strips the tag's leading v before naming the asset. */
    if (version[0] == 'v' || !nk_semver_parse(version, &parsed) ||
        !nk_update_asset_name(NK_UPDATE_PLATFORM_ANDROID_ARM64, version, expected, sizeof(expected)) ||
        strlen(expected) != apk_length || memcmp(name, expected, apk_length) != 0 ||
        nk_semver_compare(&parsed, &search->running) > 0) {
        return true;
    }
    memcpy(search->name, name, length + 1u);
    return false;
}

size_t nk_update_remove_installed_apks(const char *downloads_dir, const char *running_version) {
    InstalledApkSearch search;
    char path[NK_MAX_PATH];
    size_t removed = 0u;
    if (!downloads_dir || !nk_semver_parse(running_version, &search.running)) return 0u;
    /* One look per file: a folder is not changed while it is being listed. */
    for (;;) {
        search.name[0] = '\0';
        (void)nk_platform_list_files(downloads_dir, find_installed_apk, &search);
        if (!search.name[0] ||
            snprintf(path, sizeof(path), "%s%c%s", downloads_dir, nk_platform_path_separator(),
                     search.name) >= (int)sizeof(path) ||
            nk_remove_utf8(path) != 0) {
            return removed;
        }
        removed++;
    }
}

bool nk_update_android_install_outcome(int outcome, NkUpdateError *error) {
    clear_error(error);
    if (error) {
        /* Each of these messages tells the player to choose Install again, so the checked
           download stays and Install stays on the page. */
        error->retry_install = outcome == NK_ANDROID_UPDATE_NEEDS_PERMISSION ||
                               outcome == NK_ANDROID_UPDATE_CANCELLED ||
                               outcome == NK_ANDROID_UPDATE_NO_WINDOW;
    }
    switch (outcome) {
        case NK_ANDROID_UPDATE_INSTALLED:
            return true;
        case NK_ANDROID_UPDATE_CHANGED:
            set_error(error, "UPDATE_HASH_MISMATCH", NK_UI_STR(UPDATE_HASH_MISMATCH_TITLE),
                      NK_UI_STR(UPDATE_DOWNLOAD_CHANGED_DEVICE_BODY));
            return false;
        case NK_ANDROID_UPDATE_MISSING:
            set_error(error, "UPDATE_DOWNLOAD_REMOVED", NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_TITLE),
                      NK_UI_STR(UPDATE_DOWNLOAD_REMOVED_DEVICE_BODY));
            return false;
        case NK_ANDROID_UPDATE_NEEDS_PERMISSION:
            set_error(error, "UPDATE_INSTALL_PERMISSION", NK_UI_STR(UPDATE_INSTALL_PERMISSION_TITLE),
                      NK_UI_STR(UPDATE_INSTALL_PERMISSION_BODY));
            return false;
        case NK_ANDROID_UPDATE_CANCELLED:
            set_error(error, "UPDATE_INSTALL_CANCELLED", NK_UI_STR(UPDATE_INSTALL_CANCELLED_TITLE),
                      NK_UI_STR(UPDATE_INSTALL_CANCELLED_BODY));
            return false;
        case NK_ANDROID_UPDATE_NOT_THIS_APP:
            set_error(error, "UPDATE_INSTALL_NOT_THIS_APP", NK_UI_STR(UPDATE_INSTALL_NOT_THIS_APP_TITLE),
                      NK_UI_STR(UPDATE_INSTALL_NOT_THIS_APP_BODY));
            return false;
        case NK_ANDROID_UPDATE_NO_WINDOW:
            set_error(error, "UPDATE_INSTALL_REFUSED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                      NK_UI_STR(UPDATE_INSTALL_NO_WINDOW_BODY));
            return false;
        case NK_ANDROID_UPDATE_FAILED:
        default:
            set_error(error, "UPDATE_INSTALL_REFUSED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                      NK_UI_STR(UPDATE_INSTALL_REFUSED_BODY));
            return false;
    }
}

bool nk_update_download_unchanged(const char *zip_path, const NkUpdateArchiveIdentity *identity) {
#if defined(UPDATE_INSTALL_WINDOWS) || defined(UPDATE_INSTALL_LINUX) || defined(UPDATE_INSTALL_ANDROID)
    ArchiveProblem problem;
    FILE *verified = open_verified_archive(zip_path, identity, &problem);
    if (!verified) return false;
    fclose(verified);
    return true;
#else
    (void)zip_path;
    (void)identity;
    return false;
#endif
}

bool nk_update_install(const char *zip_path, const char *target_dir, const char *log_path,
                       const NkUpdateArchiveIdentity *identity, NkUpdateError *error) {
    clear_error(error);
#if defined(UPDATE_INSTALL_WINDOWS) || defined(UPDATE_INSTALL_LINUX)
    char staging[NK_MAX_PATH];
    char staging_mark[NK_MAX_PATH];
    char tar_exe[NK_MAX_PATH];
    char archive[NK_MAX_PATH];
    /* The unpacked release: staging itself for the Windows ZIP; the archive's one folder,
       named as the new version's, inside staging for the Linux archive. */
    char root[NK_MAX_PATH];
    char player[NK_MAX_PATH] = "";
    char missing[256];
    char text[512];
    const char *unpack_argv[NK_UPDATE_UNPACK_ARGV_MAX];
    const char *unpack_archive = zip_path;
    NkProcessHandle process;
    bool spawned;
    bool sums_found = false;
    bool too_long = false;
    bool listed;
    int exit_code;
    FILE *verified;
    ArchiveProblem problem;
#if defined(UPDATE_INSTALL_LINUX)
    static const char *const unpack_environment[] = { "PATH=/usr/bin:/bin", NULL };
    char top[NK_MAX_PATH];
    size_t target_end = target_dir ? trimmed_length(target_dir) : 0u;
    size_t top_start = target_dir ? last_component(target_dir, target_end) : 0u;
    int top_length = (int)(target_end - top_start);
    unpack_archive = "/proc/self/fd/0";   /* tar opens its own stdin as a seekable file */
#endif
    if (!zip_path || !target_dir || !target_dir[0] ||
        snprintf(staging, sizeof(staging), "%s.partial", target_dir) >= (int)sizeof(staging) ||
        !staging_mark_path(staging, staging_mark, sizeof(staging_mark)) ||
        /* tar_exe is filled in once the unpacker is found; argv keeps its address. */
        !nk_update_unpack_argv(tar_exe, unpack_archive, staging, archive, sizeof(archive), unpack_argv) ||
#if defined(UPDATE_INSTALL_LINUX)
        top_length <= 0 ||
        snprintf(top, sizeof(top), "%.*s", top_length, target_dir + top_start) >= (int)sizeof(top) ||
        strcmp(top, ".") == 0 || strcmp(top, "..") == 0 ||
        snprintf(root, sizeof(root), "%s/%s", staging, top) >= (int)sizeof(root)
#else
        snprintf(root, sizeof(root), "%s", staging) >= (int)sizeof(root)
#endif
    ) {
        set_error(error, "UPDATE_INSTALL_PATH", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                  UPDATE_INSTALL_TEXT(UPDATE_INSTALL_PATH_TOO_LONG_BODY,
                                      UPDATE_INSTALL_PATH_TOO_LONG_BODY_LINUX));
        return false;
    }
    if (!nk_platform_path_missing(target_dir)) {
        snprintf(text, sizeof(text),
                 NK_UI_STR(UPDATE_INSTALL_EXISTS_BODY), target_dir);
        set_error(error, "UPDATE_INSTALL_EXISTS", NK_UI_STR(UPDATE_INSTALL_EXISTS_TITLE), text);
        return false;
    }
    if (!nk_update_claim_staging(staging, error)) return false;
    if (!find_unpacker(tar_exe, sizeof(tar_exe))) {
        (void)remove_staging(staging);
        set_error(error, "UPDATE_UNPACK_UNAVAILABLE", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                  UPDATE_INSTALL_TEXT(UPDATE_UNPACK_UNAVAILABLE_BODY,
                                      UPDATE_UNPACK_UNAVAILABLE_BODY_LINUX));
        return false;
    }
    verified = open_verified_archive(zip_path, identity, &problem);
    if (!verified) {
        (void)remove_staging(staging);
        refuse_archive(zip_path, problem, error);
        return false;
    }
    memset(&process, 0, sizeof(process));
#if defined(UPDATE_INSTALL_LINUX)
    spawned = nk_platform_spawn_tool_with_input(tar_exe, unpack_argv, unpack_environment,
                                               fileno(verified), log_path, &process);
    fclose(verified);
#else
    spawned = nk_platform_spawn_tool(tar_exe, unpack_argv, NULL, NULL, log_path, &process);
#endif
    if (!spawned) {
        (void)remove_staging(staging);
#if defined(UPDATE_INSTALL_WINDOWS)
        NkSpawnBlockReport block;
        fclose(verified);
        if (nk_launch_describe_spawn_block(process.spawn_error,
                                           NK_UI_STR(UPDATE_ARCHIVE_TOOL_NAME),
                                           NK_UI_STR(UPDATE_ARCHIVE_TOOL_SHORT_NAME), tar_exe, &block)) {
            set_error(error, block.code, block.title, block.message);
            return false;
        }
#endif
        set_error(error, "UPDATE_UNPACK_FAILED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                  UPDATE_INSTALL_TEXT(UPDATE_UNPACK_NOT_STARTED_BODY,
                                      UPDATE_UNPACK_NOT_STARTED_BODY_LINUX));
        return false;
    }
    exit_code = nk_platform_wait_process(&process, -1);
    nk_platform_close_process(&process);
#if defined(UPDATE_INSTALL_WINDOWS)
    fclose(verified);   /* held until tar.exe has read it */
#endif
    if (exit_code != 0) {
        (void)remove_staging(staging);
        /* The tool's output went to log_path only when there was one (#5216): with no log
           folder, no sentence points the user at output that was never kept. */
        if (log_path && log_path[0]) {
            snprintf(text, sizeof(text),
                     UPDATE_INSTALL_TEXT(UPDATE_UNPACK_FAILED_BODY, UPDATE_UNPACK_FAILED_BODY_LINUX),
                     exit_code, log_path);
        } else {
            snprintf(text, sizeof(text),
                     UPDATE_INSTALL_TEXT(UPDATE_UNPACK_FAILED_NO_LOG_BODY,
                                         UPDATE_UNPACK_FAILED_NO_LOG_BODY_LINUX),
                     exit_code);
        }
        set_error(error, "UPDATE_UNPACK_FAILED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
        return false;
    }
#if defined(UPDATE_INSTALL_LINUX)
    /* Before anything in it is read: only the release's one folder, and no link. */
    {
        if (!unpacked_tree_plain(staging, top, missing, sizeof(missing))) {
            (void)remove_staging(staging);
            snprintf(text, sizeof(text), NK_UI_STR(UPDATE_INSTALL_FOREIGN_ENTRY_BODY), missing);
            set_error(error, "UPDATE_INSTALL_INCOMPLETE", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED),
                      text);
            return false;
        }
    }
#endif
    listed = listed_files_present(root, missing, sizeof(missing), &sums_found, &too_long);
    if (too_long) {
        (void)remove_staging(staging);
        snprintf(text, sizeof(text),
                 UPDATE_INSTALL_TEXT(UPDATE_INSTALL_LISTED_PATH_TOO_LONG_BODY,
                                     UPDATE_INSTALL_LISTED_PATH_TOO_LONG_BODY_LINUX),
                 missing);
        set_error(error, "UPDATE_INSTALL_PATH", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
        return false;
    }
#if defined(UPDATE_INSTALL_WINDOWS)
    if (listed && snprintf(player, sizeof(player), "%s\\bin\\nakagawa_player.exe", root) >=
                      (int)sizeof(player)) {
        listed = false;
    }
    if (!missing[0]) snprintf(missing, sizeof(missing), "bin\\nakagawa_player.exe");
#else
    if (listed && snprintf(player, sizeof(player), "%s/bin/nakagawa_player", root) >=
                      (int)sizeof(player)) {
        listed = false;
    }
    if (!missing[0]) snprintf(missing, sizeof(missing), "bin/nakagawa_player");
#endif
    if (!listed || !nk_platform_file_exists(player)) {
        (void)remove_staging(staging);
        if (sums_found) {
            snprintf(text, sizeof(text),
                     UPDATE_INSTALL_TEXT(UPDATE_INSTALL_LEFT_OUT_BODY,
                                         UPDATE_INSTALL_LEFT_OUT_BODY_LINUX),
                     missing);
        } else {
            snprintf(text, sizeof(text), "%s",
                     UPDATE_INSTALL_TEXT(UPDATE_INSTALL_NO_FILE_LIST_BODY,
                                         UPDATE_INSTALL_NO_FILE_LIST_BODY_LINUX));
        }
        set_error(error, "UPDATE_INSTALL_INCOMPLETE", NK_UI_STR(UPDATE_INSTALL_INCOMPLETE_TITLE), text);
        return false;
    }
#if defined(UPDATE_INSTALL_LINUX)
    /* The archive carries each program's execute bit; a player without it cannot start. */
    if (access(player, X_OK) != 0) {
        (void)remove_staging(staging);
        set_error(error, "UPDATE_INSTALL_INCOMPLETE", NK_UI_STR(UPDATE_INSTALL_INCOMPLETE_TITLE),
                  NK_UI_STR(UPDATE_INSTALL_NOT_A_PROGRAM_BODY));
        return false;
    }
    /* The release's folder takes the new version's name beside staging; the mark stays in
       staging, so the installed folder holds exactly the release's files. */
    if (rename(root, target_dir) != 0) {
        (void)remove_staging(staging);
        snprintf(text, sizeof(text),
                 NK_UI_STR(UPDATE_INSTALL_MOVE_FAILED_BODY), target_dir);
        set_error(error, "UPDATE_INSTALL_MOVE_FAILED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
        return false;
    }
    /* Only the mark is left. A staging folder that does not go keeps it, so the next try
       removes it; the new version is in place either way. */
    (void)remove_staging(staging);
    return true;
#else
    /* The mark goes before the folder takes the new version's name: the installed
       folder holds exactly the release's files. */
    {
        NkUpdateMoveResult moved = nk_update_move_staging(staging, target_dir, NULL);
        if (moved != NK_UPDATE_MOVE_DONE) {
            if (moved == NK_UPDATE_MOVE_MARK_LEFT) {
                snprintf(text, sizeof(text), NK_UI_STR(UPDATE_INSTALL_FINISH_FAILED_BODY), staging);
            } else {
                snprintf(text, sizeof(text), NK_UI_STR(UPDATE_INSTALL_MOVE_FAILED_BODY), target_dir);
            }
            set_error(error, "UPDATE_INSTALL_MOVE_FAILED", NK_UI_STR(UPDATE_TITLE_INSTALL_FAILED), text);
            return false;
        }
    }
    return true;
#endif
#elif defined(UPDATE_INSTALL_ANDROID)
    (void)target_dir;
    (void)log_path;
    if (!zip_path || !zip_path[0] || !nk_platform_file_exists(zip_path)) {
        return nk_update_android_install_outcome(NK_ANDROID_UPDATE_MISSING, error);
    }
    /* The digest Download authenticated: the system installer gets the APK only if the staged
       copy still matches it. */
    return nk_update_android_install_outcome(
        nk_platform_android_install_update(zip_path, identity ? identity->sha256 : NULL), error);
#else
    (void)zip_path;
    (void)target_dir;
    (void)log_path;
    (void)identity;
    set_error(error, "UPDATE_PLATFORM_UNSUPPORTED", NK_UI_STR(UPDATE_TITLE_NOT_AVAILABLE),
              NK_UI_STR(UPDATE_INSTALL_UNSUPPORTED_BODY));
    return false;
#endif
}
