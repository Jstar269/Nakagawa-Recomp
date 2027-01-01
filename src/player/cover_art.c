/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Opt-in libretro box art client & cache (cover_art.h). */

#include "cover_art.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define NK_COVER_ART_READ_CHUNK 16384u

static PackageHttpOpen resolve_transport(PackageHttpOpen transport, void **context) {
    static const PackageHttpOptions options = { NK_COVER_ART_USER_AGENT, NULL };
    if (transport) return transport;
    /* The caller's PackageHttpOptions carry its cancel (cover_art.h). */
    if (context && !*context) *context = (void *)&options;
    return package_builder_native_transport();
}

static bool is_libretro_replaced_char(char c) {
    return c == '&' || c == '*' || c == '/' || c == ':' || c == '<' ||
           c == '>' || c == '?' || c == '\\' || c == '|' || c == '"';
}

static bool is_unreserved_uri_byte(unsigned char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~';
}

static bool normalize_sha1_lower(const char *sha1_hex, char out[41]) {
    if (!sha1_hex || strlen(sha1_hex) != 40u) return false;
    for (size_t i = 0u; i < 40u; i++) {
        int nib = nk_hex_nibble(sha1_hex[i]);
        if (nib < 0) return false;
        out[i] = (char)(nib < 10 ? '0' + nib : 'a' + (nib - 10));
    }
    out[40] = '\0';
    return true;
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

const char *nk_cover_art_status_name(NkCoverArtStatus status) {
    switch (status) {
        case NK_COVER_ART_OK: return "OK";
        case NK_COVER_ART_NO_MATCH: return "NO_MATCH";
        case NK_COVER_ART_NOT_FOUND: return "NOT_FOUND";
        case NK_COVER_ART_INVALID_PNG: return "INVALID_PNG";
        case NK_COVER_ART_TOO_LARGE: return "TOO_LARGE";
        case NK_COVER_ART_CANCELLED: return "CANCELLED";
        case NK_COVER_ART_UNSUPPORTED: return "UNSUPPORTED";
        case NK_COVER_ART_IO_ERROR: return "IO_ERROR";
        case NK_COVER_ART_REDIRECT_REFUSED: return "REDIRECT_REFUSED";
        case NK_COVER_ART_UNREACHABLE: return "UNREACHABLE";
        case NK_COVER_ART_UNCHANGED: return "UNCHANGED";
        case NK_COVER_ART_OWN_PICTURE: return "OWN_PICTURE";
        default: return "UNKNOWN";
    }
}

void nk_cover_art_misses_clear(NkCoverArtMisses *misses) {
    if (!misses) return;
    misses->count = 0u;
    misses->next = 0u;
}

bool nk_cover_art_misses_contains(const NkCoverArtMisses *misses, const char *sha1_hex) {
    char lower[41];
    if (!misses || !normalize_sha1_lower(sha1_hex, lower)) return false;
    for (size_t i = 0u; i < misses->count; i++) {
        if (memcmp(misses->sha1[i], lower, sizeof(lower)) == 0) return true;
    }
    return false;
}

bool nk_cover_art_misses_add(NkCoverArtMisses *misses, const char *sha1_hex) {
    char lower[41];
    if (!misses || !normalize_sha1_lower(sha1_hex, lower)) return false;
    if (nk_cover_art_misses_contains(misses, lower)) return true;
    if (misses->count < NK_COVER_ART_MISS_SLOTS) {
        memcpy(misses->sha1[misses->count++], lower, sizeof(lower));
        return true;
    }
    memcpy(misses->sha1[misses->next], lower, sizeof(lower));
    misses->next = (misses->next + 1u) % NK_COVER_ART_MISS_SLOTS;
    return true;
}

bool nk_cover_art_sanitize_name(const char *redump_name, char *out, size_t out_size) {
    if (out && out_size > 0u) out[0] = '\0';
    if (!redump_name || !redump_name[0] || !out || out_size == 0u) return false;
    size_t len = strlen(redump_name);
    if (len >= out_size) return false;
    if (!nk_json_validate_utf8((const uint8_t *)redump_name, len)) return false;
    for (size_t i = 0u; i < len; i++) {
        unsigned char c = (unsigned char)redump_name[i];
        if (c < 0x20u || c == 0x7Fu) {
            out[0] = '\0';
            return false;
        }
        out[i] = is_libretro_replaced_char((char)c) ? '_' : (char)c;
    }
    out[len] = '\0';
    return true;
}

bool nk_cover_art_boxart_url(const char *redump_name, char *out_url, size_t out_url_size) {
    static const char hex[] = "0123456789ABCDEF";
    static const char prefix[] = NK_COVER_ART_BOXARTS_URL_PREFIX;
    char sanitized[NK_DISC_DAT_MAX_GAME_NAME + 1];
    if (out_url && out_url_size > 0u) out_url[0] = '\0';
    if (!out_url || out_url_size == 0u) return false;
    if (!nk_cover_art_sanitize_name(redump_name, sanitized, sizeof(sanitized))) return false;
    size_t cap = out_url_size < NK_COVER_ART_URL_MAX ? out_url_size : NK_COVER_ART_URL_MAX;
    size_t used = sizeof(prefix) - 1u;
    if (used + 5u > cap) return false;
    memcpy(out_url, prefix, used);
    for (size_t i = 0u; sanitized[i] != '\0'; i++) {
        unsigned char c = (unsigned char)sanitized[i];
        if (is_unreserved_uri_byte(c)) {
            if (used + 1u >= cap) {
                out_url[0] = '\0';
                return false;
            }
            out_url[used++] = (char)c;
        } else {
            if (used + 3u >= cap) {
                out_url[0] = '\0';
                return false;
            }
            out_url[used++] = '%';
            out_url[used++] = hex[c >> 4];
            out_url[used++] = hex[c & 0x0Fu];
        }
    }
    if (used + 5u > cap) {
        out_url[0] = '\0';
        return false;
    }
    memcpy(out_url + used, ".png", 5u);
    return true;
}

bool nk_cover_art_cache_dir(const char *data_root, char *out_dir, size_t out_size) {
    char sep = nk_platform_path_separator();
    int n;
    if (out_dir && out_size > 0u) out_dir[0] = '\0';
    if (!data_root || !data_root[0] || !out_dir || out_size == 0u) return false;
    n = snprintf(out_dir, out_size, "%s%c%s%c%s", data_root, sep,
                 NK_COVER_ART_CACHE_DIR, sep, NK_COVER_ART_CACHE_SUBDIR);
    if (n < 0 || (size_t)n >= out_size) {
        out_dir[0] = '\0';
        return false;
    }
    return true;
}

bool nk_cover_art_cache_path(const char *data_root, const char *sha1_hex,
                             char *out_path, size_t out_size) {
    char dir[NK_MAX_PATH];
    char lower[41];
    char sep = nk_platform_path_separator();
    int n;
    if (out_path && out_size > 0u) out_path[0] = '\0';
    if (!out_path || out_size == 0u) return false;
    if (!nk_cover_art_cache_dir(data_root, dir, sizeof(dir)) ||
        !normalize_sha1_lower(sha1_hex, lower)) {
        return false;
    }
    n = snprintf(out_path, out_size, "%s%c%s.png", dir, sep, lower);
    if (n < 0 || (size_t)n >= out_size) {
        out_path[0] = '\0';
        return false;
    }
    return true;
}

bool nk_cover_art_cache_size(const char *data_root, uint64_t *out_bytes) {
    char dir[NK_MAX_PATH];
    if (out_bytes) *out_bytes = 0u;
    if (!out_bytes || !nk_cover_art_cache_dir(data_root, dir, sizeof(dir))) return false;
    return nk_platform_tree_size(dir, NULL, out_bytes);
}

void nk_cover_art_format_size(uint64_t bytes, char *out, size_t out_size) {
    if (!out || out_size == 0u) return;
    if (bytes == 0u) {
        snprintf(out, out_size, "0 KB");
    } else if (bytes < 1024u * 1024u) {
        uint64_t kb = (bytes + 1023u) / 1024u;
        snprintf(out, out_size, "%llu KB", (unsigned long long)kb);
    } else if (bytes < 1024ull * 1024ull * 1024ull) {
        double mb = (double)bytes / (1024.0 * 1024.0);
        snprintf(out, out_size, "%.1f MB", mb);
    } else {
        double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
        snprintf(out, out_size, "%.1f GB", gb);
    }
}

bool nk_cover_art_validate_png_header(const uint8_t *bytes, size_t size,
                                      uint32_t max_side,
                                      uint32_t *out_width, uint32_t *out_height) {
    static const uint8_t kPngSig[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    if (out_width) *out_width = 0u;
    if (out_height) *out_height = 0u;
    if (!bytes || size < 33u) return false;
    if (memcmp(bytes, kPngSig, 8u) != 0) return false;
    if (read_be32(bytes + 8u) != 13u || memcmp(bytes + 12u, "IHDR", 4u) != 0) return false;
    uint32_t width = read_be32(bytes + 16u);
    uint32_t height = read_be32(bytes + 20u);
    if (width == 0u || height == 0u || (max_side > 0u && (width > max_side || height > max_side))) {
        return false;
    }
    if (out_width) *out_width = width;
    if (out_height) *out_height = height;
    return true;
}

bool nk_cover_art_validate_png(const uint8_t *bytes, size_t size, uint32_t max_side) {
    size_t at = 8u;
    bool pixels = false;
    if (!nk_cover_art_validate_png_header(bytes, size, max_side, NULL, NULL)) return false;
    /* Each chunk: a length, a type, its data and the CRC of type and data. */
    while (size - at >= 12u) {
        const uint8_t *type = bytes + at + 4u;
        const uint32_t length = read_be32(bytes + at);
        if (length > size - at - 12u) return false;
        if (nk_crc32_update(0u, type, (size_t)length + 4u) != read_be32(type + 4u + length)) {
            /* A small first letter marks a note beside the picture, such as its color profile.
               Some covers carry one with a wrong CRC (#6219). Transparency is drawn. */
            if ((type[0] & 0x20u) == 0u || memcmp(type, "tRNS", 4u) == 0) return false;
        }
        if (memcmp(type, "IDAT", 4u) == 0 && length > 0u) pixels = true;
        if (memcmp(type, "IEND", 4u) == 0) return pixels;
        at += (size_t)length + 12u;
    }
    return false;
}

static bool ensure_parent_dir_for_file(const char *file_path) {
    char dir[NK_MAX_PATH];
    size_t len;
    if (!file_path || !file_path[0]) return false;
    len = strlen(file_path);
    if (len >= sizeof(dir)) return false;
    memcpy(dir, file_path, len + 1u);
    while (len > 0u && dir[len - 1u] != '/' && dir[len - 1u] != '\\') {
        --len;
    }
    if (len == 0u) return false;
    dir[len - 1u] = '\0';
    return nk_platform_mkdir_p_private(dir);
}

static bool write_file_atomic(const char *dest_path, const uint8_t *bytes, size_t size) {
    char tmp[NK_MAX_PATH + 16];
    int n;
    if (!dest_path || !bytes || size == 0u) return false;
    if (!ensure_parent_dir_for_file(dest_path)) return false;
    n = snprintf(tmp, sizeof(tmp), "%s.tmp", dest_path);
    if (n < 0 || (size_t)n >= sizeof(tmp)) return false;
    FILE *f = nk_platform_fopen_private(tmp, "wb");
    if (!f) return false;
    bool ok = fwrite(bytes, 1u, size, f) == size && nk_platform_sync_file(f);
    if (fclose(f) != 0) ok = false;
    if (ok) ok = nk_replace_wait_utf8(tmp, dest_path) == 0;
    if (!ok) (void)nk_remove_utf8(tmp);
    return ok;
}

/* Beside each picture the player downloaded, "<picture>.sha256" holds that picture's SHA-256.
   A picture that doesn't match its record, or has none, may be the person's own, whatever it
   holds: one that no longer opens could be a download that was damaged or a file the person is
   still writing. So only a picture that matches its record is ever replaced. */
#define NK_COVER_ART_RECORD_SUFFIX ".sha256"

static void digest_hex(NkSha256 *sha, char out[65]) {
    uint8_t digest[32];
    nk_sha256_finish(sha, digest);
    for (size_t i = 0u; i < sizeof(digest); i++) {
        snprintf(out + 2u * i, 3u, "%02x", (unsigned)digest[i]);
    }
}

static bool file_digest(const char *path, char out[65]) {
    uint8_t chunk[NK_COVER_ART_READ_CHUNK];
    NkSha256 sha;
    size_t got;
    FILE *f = nk_fopen_utf8(path, "rb");
    if (!f) return false;
    nk_sha256_init(&sha);
    while ((got = fread(chunk, 1u, sizeof(chunk), f)) > 0u) nk_sha256_update(&sha, chunk, got);
    const bool ok = !ferror(f);
    fclose(f);
    if (ok) digest_hex(&sha, out);
    return ok;
}

/* Only the player's exact 64 bytes count. A checksum with a file name may be the user's. */
static bool read_record(const char *record_path, char recorded[65]) {
    FILE *f = nk_fopen_utf8(record_path, "rb");
    if (!f) return false;
    const size_t got = fread(recorded, 1u, 65u, f);
    const bool ok = got == 64u && feof(f) && !ferror(f);
    recorded[64] = '\0';
    return fclose(f) == 0 && ok && strspn(recorded, "0123456789abcdef") == 64u;
}

/* A picture is there, and it is not the one the record names. */
static bool picture_not_recorded(const char *path, const NkCoverArtCacheLock *lock) {
    char record_path[NK_MAX_PATH + 8], digest[65];
    uint64_t size = 0u;
    const bool locked = lock && lock->lock && lock->unlock;
    snprintf(record_path, sizeof(record_path), "%s" NK_COVER_ART_RECORD_SUFFIX, path);
    if (locked) lock->lock(lock->context);
    const NkEntryKind there = nk_platform_inspect_entry(path, &size);
    const bool other = there != NK_ENTRY_MISSING && !(there == NK_ENTRY_FILE && size == 0u) &&
                       !(there == NK_ENTRY_FILE && file_digest(path, digest) &&
                         record_matches(record_path, digest));
    if (locked) lock->unlock(lock->context);
    return other;
}

/* Puts a checked picture at dest_path, in place of nothing or of one the player downloaded.
   The record is taken away before the swap and written after it, so a player that ends in
   between leaves a picture with no record, which the next refresh compares again. */
static NkCoverArtStatus install_picture(const char *dest_path, const uint8_t *bytes, size_t size) {
    char record_path[NK_MAX_PATH + 8];
    char digest[65];
    char old_digest[65] = "";
    uint64_t old_size = 0u;
    NkSha256 sha;
    int n = snprintf(record_path, sizeof(record_path), "%s" NK_COVER_ART_RECORD_SUFFIX, dest_path);
    if (n < 0 || (size_t)n >= sizeof(record_path)) return NK_COVER_ART_IO_ERROR;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, bytes, size);
    digest_hex(&sha, digest);

    char recorded[65] = "";
    uint64_t record_size;
    const NkEntryKind record = nk_platform_inspect_entry(record_path, &record_size);
    if (record != NK_ENTRY_MISSING &&
        (record != NK_ENTRY_FILE || record_size != 64u || !read_record(record_path, recorded))) {
        return NK_COVER_ART_OWN_PICTURE;
    }
    const NkEntryKind there = nk_platform_inspect_entry(dest_path, &old_size);
    /* An empty file is no picture: a write cut off by a power loss leaves one. */
    if (there != NK_ENTRY_MISSING && !(there == NK_ENTRY_FILE && old_size == 0u)) {
        if (there != NK_ENTRY_FILE || !file_digest(dest_path, old_digest)) {
            return NK_COVER_ART_OWN_PICTURE;
        }
        if (recorded[0] && strcmp(recorded, old_digest) != 0) return NK_COVER_ART_OWN_PICTURE;
        if (strcmp(old_digest, digest) == 0) {
            /* A different recorded digest means the player replaced this picture. */
            if (!recorded && !nk_platform_path_missing(record_path)) return NK_COVER_ART_OWN_PICTURE;
            /* Downloaded by a version that kept no record: it has one from now on. */
            if (!recorded[0]) (void)write_file_atomic(record_path, (const uint8_t *)digest, 64u);
            return NK_COVER_ART_UNCHANGED;
        }
        if (!recorded[0]) return NK_COVER_ART_OWN_PICTURE;
    }
    (void)nk_remove_utf8(record_path);
    if (!write_file_atomic(dest_path, bytes, size)) {
        if (old_digest[0]) (void)write_file_atomic(record_path, (const uint8_t *)old_digest, 64u);
        return NK_COVER_ART_IO_ERROR;
    }
    (void)write_file_atomic(record_path, (const uint8_t *)digest, 64u);
    return NK_COVER_ART_OK;
}

NkCoverArtStatus nk_cover_art_fetch_url(PackageHttpOpen transport, void *transport_context,
                                        const char *url, const char *allowed_hosts,
                                        const char *dest_path,
                                        NkCoverArtCancelFn should_cancel, void *cancel_ctx,
                                        const NkCoverArtCacheLock *cache_lock) {
    PackageHttpResponse response;
    uint8_t *buffer = NULL;
    size_t used = 0u;
    size_t capacity = 0u;
    NkCoverArtStatus status = NK_COVER_ART_UNREACHABLE;

    if (!url || strncmp(url, "https://", 8u) != 0 || !allowed_hosts || !allowed_hosts[0] ||
        !dest_path || !dest_path[0]) {
        return NK_COVER_ART_NO_MATCH;
    }
    if (should_cancel && should_cancel(cancel_ctx)) return NK_COVER_ART_CANCELLED;

    transport = resolve_transport(transport, &transport_context);
    if (!transport) return NK_COVER_ART_UNSUPPORTED;

    memset(&response, 0, sizeof(response));
    if (!transport(transport_context, url, allowed_hosts, &response)) {
        /* Both transports report an interrupted connection as refused (#5168). */
        if (should_cancel && should_cancel(cancel_ctx)) return NK_COVER_ART_CANCELLED;
        if (response.refused) return NK_COVER_ART_UNSUPPORTED;
        /* The server says it has no such picture. Any other failure says nothing about that. */
        return response.http_status == 404 || response.http_status == 410
                   ? NK_COVER_ART_NOT_FOUND : NK_COVER_ART_UNREACHABLE;
    }
    /* A transport that followed redirects reports where the bytes come from; a
       host outside the allowlist is refused here, whatever the transport did. */
    if (!response.final_url || !package_builder_url_allowed(response.final_url, allowed_hosts)) {
        if (response.close) response.close(response.context);
        return NK_COVER_ART_REDIRECT_REFUSED;
    }
    if (response.has_content_length && response.content_length > NK_COVER_ART_MAX_BYTES) {
        if (response.close) response.close(response.context);
        return NK_COVER_ART_TOO_LARGE;
    }

    capacity = response.has_content_length && response.content_length > 0u &&
                       response.content_length <= NK_COVER_ART_MAX_BYTES
                   ? (size_t)response.content_length
                   : 65536u;
    buffer = (uint8_t *)malloc(capacity);
    if (!buffer) {
        if (response.close) response.close(response.context);
        return NK_COVER_ART_IO_ERROR;
    }

    for (;;) {
        uint8_t chunk[NK_COVER_ART_READ_CHUNK];
        size_t bytes_read = 0u;
        if (should_cancel && should_cancel(cancel_ctx)) {
            status = NK_COVER_ART_CANCELLED;
            goto cleanup;
        }
        if (!response.read || !response.read(response.context, chunk, sizeof(chunk), &bytes_read)) {
            status = should_cancel && should_cancel(cancel_ctx) ? NK_COVER_ART_CANCELLED
                                                                : NK_COVER_ART_UNREACHABLE;
            goto cleanup;
        }
        if (bytes_read == 0u) break;
        if (bytes_read > NK_COVER_ART_MAX_BYTES - used) {
            status = NK_COVER_ART_TOO_LARGE;
            goto cleanup;
        }
        if (used + bytes_read > capacity) {
            size_t grown = capacity;
            while (grown < used + bytes_read) {
                grown = grown > NK_COVER_ART_MAX_BYTES / 2u ? NK_COVER_ART_MAX_BYTES : grown * 2u;
            }
            uint8_t *resized = (uint8_t *)realloc(buffer, grown);
            if (!resized) {
                status = NK_COVER_ART_IO_ERROR;
                goto cleanup;
            }
            buffer = resized;
            capacity = grown;
        }
        memcpy(buffer + used, chunk, bytes_read);
        used += bytes_read;
    }

    if (should_cancel && should_cancel(cancel_ctx)) {
        status = NK_COVER_ART_CANCELLED;
        goto cleanup;
    }
    /* A body that ended before its declared length is a broken download, whatever it holds. */
    if (response.has_content_length && (uint64_t)used != response.content_length) {
        status = NK_COVER_ART_UNREACHABLE;
        goto cleanup;
    }
    if (!package_http_type_matches(&response, "image/png") ||
        !nk_cover_art_validate_png(buffer, used, NK_COVER_ART_MAX_SIDE)) {
        status = NK_COVER_ART_INVALID_PNG;
        goto cleanup;
    }
    {
        const bool locked = cache_lock && cache_lock->lock && cache_lock->unlock;
        if (locked) cache_lock->lock(cache_lock->context);
        /* Checked again under the lock: a deleter cancels before it takes the lock. */
        if (should_cancel && should_cancel(cancel_ctx)) {
            status = NK_COVER_ART_CANCELLED;
        } else {
            status = install_picture(dest_path, buffer, used);
        }
        if (locked) cache_lock->unlock(cache_lock->context);
    }

cleanup:
    if (response.close) response.close(response.context);
    free(buffer);
    return status;
}

/* M and F date misses and fallbacks. P marks a confirmed preferred download. */
static int64_t last_check(const char *record, bool cached) {
    char text[24];
    FILE *f = nk_fopen_utf8(record, "rb");
    if (!f) return 0;
    size_t n = fread(text, 1, sizeof(text), f);
    bool complete = feof(f) && !ferror(f);
    fclose(f);
    if (cached && complete && n == 1 && text[0] == 'P') return -1;
    if (!complete || n < 2 || n >= sizeof(text) || text[0] != (cached ? 'F' : 'M')) return 0;
    text[n] = '\0';
    char *end;
    int64_t when = strtoll(text + 1, &end, 10);
    return end == text + n && when > 0 ? when : 0;
}

bool nk_cover_art_needs_download(const char *root, const char *sha1, bool refresh,
                                 NkCoverArtOptions *options, bool *cached) {
    char path[NK_MAX_PATH], record[NK_MAX_PATH + 8];
    *cached = false;
    if (!nk_cover_art_cache_path(root, sha1, path, sizeof(path))) return false;
    *cached = nk_platform_get_file_size(path) > 0;
    if (options) options->preferred_only = *cached && !refresh;
    if (refresh) return true;
    snprintf(record, sizeof(record), "%s.retry", path);
    int64_t checked = last_check(record, *cached);
    if (*cached && checked < 0) return false;
    snprintf(record, sizeof(record), "%s" NK_COVER_ART_RECORD_SUFFIX, path);
    if (*cached && nk_platform_path_missing(record)) return false;
    if (!checked) return true;
    const int64_t now = options && options->now ? options->now : time(NULL);
    return now < checked || now - checked >= (*cached ? 7 : 1) * 86400;
}

static NkCoverArtStatus remember_result(const char *path, NkCoverArtStatus status,
                                       bool fallback, int64_t now,
                                       NkCoverArtCancelFn cancel, void *context,
                                       const NkCoverArtCacheLock *lock) {
    char record[NK_MAX_PATH + 8], text[24];
    snprintf(record, sizeof(record), "%s.retry", path);
    const bool locked = lock && lock->lock && lock->unlock;
    if (locked) lock->lock(lock->context);
    if (cancel && cancel(context)) {
        if (status == NK_COVER_ART_NOT_FOUND) status = NK_COVER_ART_CANCELLED;
    } else if (!fallback && (status == NK_COVER_ART_OK || status == NK_COVER_ART_UNCHANGED)) {
        (void)write_file_atomic(record, (const uint8_t *)"P", 1);
    } else if (fallback || status == NK_COVER_ART_NOT_FOUND) {
        bool cached = nk_platform_get_file_size(path) > 0;
        if (fallback || !cached || last_check(record, true) >= 0) {
            if (!now) now = time(NULL);
            int n = snprintf(text, sizeof(text), "%c%lld", cached ? 'F' : 'M', (long long)now);
            if (now > 0 && n > 0 && (size_t)n < sizeof(text))
                (void)write_file_atomic(record, (const uint8_t *)text, (size_t)n);
        }
    }
    if (locked) lock->unlock(lock->context);
    return status;
}

#define COVER_LIMIT 4u

static size_t title_length(const char *name) {
    const char *suffix = strstr(name, " (");
    return suffix ? (size_t)(suffix - name) : strlen(name);
}

static bool same_game(const NkDiscDat *dat, const NkDiscDatGame *a, const NkDiscDatGame *b) {
    const char *left = dat->names + a->name_offset;
    const char *right = dat->names + b->name_offset;
    size_t n = title_length(left);
    if (!n || n != title_length(right) || strncmp(left, right, n) ||
        strcmp(a->category, b->category)) return false;
    /* Some lists put the kind of disc in the name alone. */
    static const char *const kinds[] = {
        "(Demo)", "(Trade Demo)", "(Taikenban)", "(Senkou Taikenban)", "(Video)",
        "(UMD Video)", "(Beta)", "(Proto)", "(Bonus Disc)", "(Data Install Senyou Disc)"};
    for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        if (!!strstr(left + n, kinds[i]) != !!strstr(right + n, kinds[i])) return false;
    }
    return true;
}

static bool same_region(const char *a, const char *b) {
    const char *region = strstr(a, " (");
    const char *end = region ? strchr(region, ')') : NULL;
    return end && !strncmp(region, b + title_length(b), (size_t)(end - region + 1));
}

static void add_name(const char **names, size_t *count, const char *name) {
    if (*count == COVER_LIMIT) return;
    for (size_t i = 0; i < *count; i++) {
        if (!strcmp(names[i], name)) return;
    }
    names[(*count)++] = name;
}

static bool has_serial(const NkDiscDat *dat, const NkDiscDatGame *row, const char *id) {
    for (size_t i = 0; i < row->serial_count; i++) {
        if (!nk_ascii_casecmp(dat->row_serials[row->first_serial + i], id)) return true;
    }
    return false;
}

static size_t cover_names(const NkDiscDat *dat, const char *exact, const char *id, const char **names) {
    if (!dat || !dat->names || (!exact && !nk_disc_dat_has_serial(dat, id))) return 0;
    const NkDiscDatGame *game = NULL;
    size_t count = 0;
    /* Check every row for ambiguity, even after filling all four slots. */
    for (size_t i = 0; i < dat->row_count; i++) {
        const NkDiscDatGame *row = &dat->rows[i];
        const char *name = dat->names + row->name_offset;
        if (exact ? name != exact : !has_serial(dat, row, id)) continue;
        if (!*name || (game && !same_game(dat, game, row))) return 0;
        if (!game) game = row;
        add_name(names, &count, name);
        if (exact) break;
    }
    if (!game) return 0;
    for (int local = 1; local >= 0; local--) {
        for (size_t i = 0; i < dat->row_count && count < COVER_LIMIT; i++) {
            const NkDiscDatGame *row = &dat->rows[i];
            const char *name = dat->names + row->name_offset;
            if (same_game(dat, game, row) && same_region(names[0], name) == local)
                add_name(names, &count, name);
        }
    }
    return count;
}

NkCoverArtStatus nk_cover_art_fetch_for_disc(PackageHttpOpen transport, void *transport_context,
                                             const NkDiscDat *dat,
                                             const char *data_root,
                                             const char *disc_id,
                                             const char *sha1_hex,
                                             const char *crc32_hex,
                                             const NkCoverArtOptions *options,
                                             NkCoverArtCancelFn should_cancel, void *cancel_ctx,
                                             const NkCoverArtCacheLock *cache_lock,
                                             NkCoverArtSource *out_source) {
    char dest_path[NK_MAX_PATH];
    char url[NK_COVER_ART_URL_MAX];
    const char *names[COVER_LIMIT];
    NkCoverArtStatus primary_status = NK_COVER_ART_NO_MATCH;

    if (out_source) *out_source = NK_COVER_ART_SOURCE_NONE;
    if (should_cancel && should_cancel(cancel_ctx)) return NK_COVER_ART_CANCELLED;
    if (!nk_cover_art_cache_path(data_root, sha1_hex, dest_path, sizeof(dest_path))) {
        return NK_COVER_ART_NO_MATCH;
    }
    const bool preferred_only = options && options->preferred_only;
    /* Nothing could take this picture's place, so the site is not asked for its own one. */
    if (preferred_only && picture_not_recorded(dest_path, cache_lock)) return NK_COVER_ART_OWN_PICTURE;

    const char *exact = nk_disc_dat_find_game_name(dat, sha1_hex, crc32_hex, 0u);
    /* A disc with one of its two hashes in the list is no unlisted copy: ask for nothing. */
    const bool half = !exact && nk_disc_dat_has_hash(dat, sha1_hex, crc32_hex);
    size_t count = half ? 0u : cover_names(dat, exact, disc_id, names);
    const int64_t now = options ? options->now : 0;
    if (preferred_only && count) count = 1;
    for (size_t i = 0; i < count; i++) {
        if (!nk_cover_art_boxart_url(names[i], url, sizeof(url))) continue;
        primary_status = nk_cover_art_fetch_url(transport, transport_context, url,
                                                NK_COVER_ART_HOST, dest_path,
                                                should_cancel, cancel_ctx, cache_lock);
        if (primary_status == NK_COVER_ART_OK || primary_status == NK_COVER_ART_UNCHANGED) {
            if (out_source) *out_source = NK_COVER_ART_SOURCE_LIBRETRO;
            return remember_result(dest_path, primary_status, i != 0, now,
                                   should_cancel, cancel_ctx, cache_lock);
        }
        if (primary_status != NK_COVER_ART_NOT_FOUND) return primary_status;
    }

    if (should_cancel && should_cancel(cancel_ctx)) return NK_COVER_ART_CANCELLED;

    /* RetroAchievements (#1316) fallback seam: only queried when primary lookup
       found no Redump/libretro box art and a provider is installed. */
    if (count < COVER_LIMIT && !preferred_only && options && options->fallback) {
        char fb_url[NK_COVER_ART_URL_MAX];
        char fb_hosts[256];
        memset(fb_url, 0, sizeof(fb_url));
        memset(fb_hosts, 0, sizeof(fb_hosts));
        if (options->fallback(options->fallback_context,
                              disc_id ? disc_id : "",
                              sha1_hex ? sha1_hex : "",
                              crc32_hex ? crc32_hex : "",
                              fb_url, sizeof(fb_url),
                              fb_hosts, sizeof(fb_hosts)) &&
            strncmp(fb_url, "https://", 8u) == 0 && fb_hosts[0] != '\0') {
            NkCoverArtStatus fb_status = nk_cover_art_fetch_url(
                transport, transport_context, fb_url, fb_hosts, dest_path,
                should_cancel, cancel_ctx, cache_lock);
            if (fb_status == NK_COVER_ART_OK || fb_status == NK_COVER_ART_UNCHANGED) {
                if (out_source) *out_source = NK_COVER_ART_SOURCE_RETROACHIEVEMENTS;
                return remember_result(dest_path, fb_status, true, now,
                                       should_cancel, cancel_ctx, cache_lock);
            }
            if (fb_status != NK_COVER_ART_NOT_FOUND) return fb_status;
        }
    }

    if (primary_status != NK_COVER_ART_NOT_FOUND) return primary_status;
    return remember_result(dest_path, primary_status, false, now, should_cancel, cancel_ctx, cache_lock);
}
