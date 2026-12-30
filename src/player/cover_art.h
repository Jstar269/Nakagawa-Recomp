/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Opt-in cover art from the libretro thumbnails set (issue #2632).
 *
 * Disabled by default: the player makes no connection unless the user explicitly
 * enables "Download cover art". Only names from Redump's list are
 * matched against Named_Boxarts for
 * "Sony - PlayStation Portable" over HTTPS on thumbnails.libretro.com, using
 * the shared transport (package_builder.h). A clean fallback seam
 * (NkCoverArtProviders) allows RetroAchievements (#1316) to supply box art when
 * the primary set has no match. Downloaded PNGs are validated and cached under
 * <data_root>/cache/cover-art/. */

#ifndef NK_COVER_ART_H
#define NK_COVER_ART_H

#include "nk_disc_verify.h"
#include "nk_types.h"
#include "package_builder.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Only host contacted for primary box art; docs/SETUP.md "Network use" and
   tools/test_prereq_fetcher.py mirror these constants. */
#define NK_COVER_ART_HOST "thumbnails.libretro.com"
#define NK_COVER_ART_BOXARTS_URL_PREFIX \
    "https://" NK_COVER_ART_HOST "/Sony%20-%20PlayStation%20Portable/Named_Boxarts/"
/* The client name the native transport sends with each request (resolve_transport). */
#define NK_COVER_ART_USER_AGENT "NakagawaRecomp/CoverArt"

#define NK_COVER_ART_MAX_BYTES (8u * 1024u * 1024u)
#define NK_COVER_ART_MAX_SIDE 2048u
#define NK_COVER_ART_URL_MAX 1536u
#define NK_COVER_ART_CACHE_DIR "cache"
#define NK_COVER_ART_CACHE_SUBDIR "cover-art"

typedef enum {
    NK_COVER_ART_OK = 0,
    NK_COVER_ART_NO_MATCH,
    NK_COVER_ART_NOT_FOUND,
    NK_COVER_ART_INVALID_PNG,
    NK_COVER_ART_TOO_LARGE,
    NK_COVER_ART_CANCELLED,
    NK_COVER_ART_UNSUPPORTED,
    NK_COVER_ART_IO_ERROR,
    NK_COVER_ART_REDIRECT_REFUSED,  /* the response came from a host outside the allowlist */
    NK_COVER_ART_UNREACHABLE,       /* no whole answer arrived, so nothing is known about a cover;
                                       NOT_FOUND is the server's own "no such picture" */
    NK_COVER_ART_UNCHANGED,         /* the picture there is the one that was downloaded */
    NK_COVER_ART_OWN_PICTURE        /* the picture there is not known to be a download: kept */
} NkCoverArtStatus;

typedef enum {
    NK_COVER_ART_SOURCE_NONE = 0,
    NK_COVER_ART_SOURCE_LIBRETRO,
    NK_COVER_ART_SOURCE_RETROACHIEVEMENTS
} NkCoverArtSource;

/* Clean fallback seam for RetroAchievements (#1316): invoked when primary
   Redump/libretro box art lookup has no match or image. Implementations populate
   an HTTPS URL in out_url and ';' separated allowed_hosts in out_allowed_hosts
   and return true when an image URL is available. */
typedef bool (*NkCoverArtFallbackFn)(void *context,
                                     const char *disc_id,
                                     const char *sha1_hex,
                                     const char *crc32_hex,
                                     char *out_url, size_t out_url_size,
                                     char *out_allowed_hosts, size_t out_hosts_size);

typedef struct {
    NkCoverArtFallbackFn fallback;
    void *fallback_context;
} NkCoverArtProviders;

typedef bool (*NkCoverArtCancelFn)(void *context);

/* Serializes cache writes with whoever moves or deletes the cache. A fetch takes the lock
   around writing its PNG and checks its cancel callback again while it holds it,
   so a deleter that cancels the fetch first and then takes the lock knows that
   fetch never writes afterwards. NULL (or a NULL lock or unlock) writes without it. */
typedef struct {
    void (*lock)(void *context);
    void (*unlock)(void *context);
    void *context;
} NkCoverArtCacheLock;

/* SHA-1 sets for dated misses, session failures and completed Refresh items.
   Each holds one library, evicting the oldest entry when full. */
#define NK_COVER_ART_MISS_SLOTS NK_MAX_GAMES
typedef struct {
    char sha1[NK_COVER_ART_MISS_SLOTS][41];
    size_t count;
    size_t next;   /* the slot the next miss overwrites once every slot is used */
} NkCoverArtMisses;

void nk_cover_art_misses_clear(NkCoverArtMisses *misses);
/* False only for a NULL set or a malformed SHA-1. */
bool nk_cover_art_misses_add(NkCoverArtMisses *misses, const char *sha1_hex);
bool nk_cover_art_misses_contains(const NkCoverArtMisses *misses, const char *sha1_hex);

/* Replace every character in `& * / : < > ? \ | "` with `_` per libretro's
   thumbnail naming specification. Fails on NULL, empty input, ASCII control
   bytes, invalid UTF-8, or an undersized output buffer. */
bool nk_cover_art_sanitize_name(const char *redump_name, char *out, size_t out_size);

/* Build the HTTPS Named_Boxarts PNG URL for `redump_name` using RFC 3986
   percent-encoding after libretro sanitization. */
bool nk_cover_art_boxart_url(const char *redump_name, char *out_url, size_t out_url_size);

/* Cache folder `<data_root>/cache/cover-art` and per-disc `<sha1>.png` file. */
bool nk_cover_art_cache_dir(const char *data_root, char *out_dir, size_t out_size);
bool nk_cover_art_cache_path(const char *data_root, const char *sha1_hex,
                             char *out_path, size_t out_size);
/* Check before scheduling. Pass Unix seconds here and to fetch_for_disc_at.
   Refresh bypasses both the one-day miss and the seven-day regional retry. */
bool nk_cover_art_needs_download(const char *root, const char *sha1, int64_t now,
                                 bool refresh, bool *cached);

/* Total bytes stored in `<data_root>/cache/cover-art` (0 if missing). */
bool nk_cover_art_cache_size(const char *data_root, uint64_t *out_bytes);
void nk_cover_art_format_size(uint64_t bytes, char *out, size_t out_size);

/* Check that `bytes` carries a valid PNG signature and IHDR width/height within
   1..max_side. */
bool nk_cover_art_validate_png_header(const uint8_t *bytes, size_t size,
                                      uint32_t max_side,
                                      uint32_t *out_width, uint32_t *out_height);

/* The same, and that every chunk up to IEND is there with its own CRC and holds image data: a
   page of text, a picture cut short or one damaged on the way is refused. */
bool nk_cover_art_validate_png(const uint8_t *bytes, size_t size, uint32_t max_side);

/* Fetch a PNG from an HTTPS URL allowed by `allowed_hosts` and atomically write
   it to `dest_path`. Pass transport == NULL for the platform native transport, with
   transport_context NULL or a PackageHttpOptions: its cancel ends a request that waits
   on the network, which `should_cancel` alone cannot (#5665). A request that fails
   once `should_cancel` says so is NK_COVER_ART_CANCELLED. A
   response whose final URL (after redirects) is not on `allowed_hosts` is refused
   with NK_COVER_ART_REDIRECT_REFUSED before any byte is read. `cache_lock` may be
   NULL. What is at `dest_path` stays until a whole, checked picture has arrived, and is
   replaced only if the player downloaded it (`dest_path`.sha256 records that): a
   picture a person put there gives NK_COVER_ART_OWN_PICTURE. */
NkCoverArtStatus nk_cover_art_fetch_url(PackageHttpOpen transport, void *transport_context,
                                        const char *url, const char *allowed_hosts,
                                        const char *dest_path,
                                        NkCoverArtCancelFn should_cancel, void *cancel_ctx,
                                        const NkCoverArtCacheLock *cache_lock);

/* Match the hashes first, then an unambiguous disc ID. Fetch up to four names from
   thumbnails.libretro.com (or `providers->fallback` when absent), validate and
   save to `<data_root>/cache/cover-art/<sha1>.png`. */
NkCoverArtStatus nk_cover_art_fetch_for_disc(PackageHttpOpen transport, void *transport_context,
                                             const NkDiscDat *dat,
                                             const char *data_root,
                                             const char *disc_id,
                                             const char *sha1_hex,
                                             const char *crc32_hex,
                                             const NkCoverArtProviders *providers,
                                             NkCoverArtCancelFn should_cancel, void *cancel_ctx,
                                             const NkCoverArtCacheLock *cache_lock,
                                             NkCoverArtSource *out_source);

/* A scheduled regional retry sets preferred_only to keep the existing
   fallback if all the local names miss. */
NkCoverArtStatus nk_cover_art_fetch_for_disc_at(PackageHttpOpen transport, void *transport_context,
                                               const NkDiscDat *dat, const char *data_root,
                                               int64_t now, bool preferred_only, const char *disc_id,
                                               const char *sha1_hex, const char *crc32_hex,
                                               const NkCoverArtProviders *providers,
                                               NkCoverArtCancelFn should_cancel, void *cancel_ctx,
                                               const NkCoverArtCacheLock *cache_lock,
                                               NkCoverArtSource *out_source);

const char *nk_cover_art_status_name(NkCoverArtStatus status);

#ifdef __cplusplus
}
#endif

#endif /* NK_COVER_ART_H */
