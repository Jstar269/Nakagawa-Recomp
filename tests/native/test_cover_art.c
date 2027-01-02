/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Unit tests for opt-in libretro cover art (src/player/cover_art.c, #2632).
 * Steam artwork from SteamGridDB (src/player/steam_art.c, #2810) is tested here too.
 * Most HTTP exchanges use an in-memory fake transport. The route test near the end talks to a
 * server of its own on the loopback address (127.0.0.1, a port the system picks), and so does the
 * stalled-connection test, over the player's own Linux transport. No test here ever
 * touches the internet (AGENTS.md section 5). */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <pthread.h>
#  include <sys/socket.h>
#  include <unistd.h>
#endif

#include "cover_art.h"
#include "nk_disc_verify.h"
#include "nk_platform.h"
#include "nk_ui_image.h"
#include "steam_art.h"
#include "native_test_isolation.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

typedef struct {
    const char *url;
    const unsigned char *body;
    size_t size;
    bool reachable;
    bool has_content_length;
    uint64_t declared_length;
    bool fail_read;
    const char *final_url;   /* NULL: the request URL (no redirect) */
    bool no_final_url;       /* a transport that reports no final URL */
    const char *refused;     /* the transport's own refusal, with nothing sent */
} FakeAnswer;

typedef struct {
    FakeAnswer answers[8];
    size_t answer_count;
    char requested[16][NK_COVER_ART_URL_MAX];
    char hosts[16][256];
    size_t request_count;
    const FakeAnswer *open;
    size_t offset;
    int closes;
    int reads;
    int cancel_after_reads;
} FakeNet;

static bool fake_read(void *context, unsigned char *buffer, size_t capacity, size_t *read) {
    FakeNet *net = (FakeNet *)context;
    net->reads++;
    if (net->open->fail_read) return false;
    size_t left = net->open->size - net->offset;
    size_t count = left < capacity ? left : capacity;
    if (count > 0u) memcpy(buffer, net->open->body + net->offset, count);
    net->offset += count;
    *read = count;
    return true;
}

static void fake_close(void *context) {
    ((FakeNet *)context)->closes++;
}

static bool fake_open(void *context, const char *url, const char *allowed_hosts,
                      PackageHttpResponse *response) {
    FakeNet *net = (FakeNet *)context;
    assert(net->request_count < 16u);
    snprintf(net->requested[net->request_count], sizeof(net->requested[0]), "%s", url ? url : "");
    snprintf(net->hosts[net->request_count], sizeof(net->hosts[0]), "%s",
             allowed_hosts ? allowed_hosts : "");
    net->request_count++;
    for (size_t i = 0u; i < net->answer_count; i++) {
        const FakeAnswer *answer = &net->answers[i];
        if (strcmp(answer->url, url) != 0) continue;
        if (answer->refused) response->refused = answer->refused;
        if (answer->refused || !answer->reachable) return false;
        net->open = answer;
        net->offset = 0u;
        memset(response, 0, sizeof(*response));
        response->final_url = answer->no_final_url ? NULL
                              : answer->final_url ? answer->final_url : answer->url;
        response->has_content_length = answer->has_content_length;
        response->content_length = answer->declared_length;
        response->context = net;
        response->read = fake_read;
        response->close = fake_close;
        return true;
    }
    response->http_status = 404; /* a server that has no such picture */
    return false;
}

static void add_answer(FakeNet *net, const char *url, const void *body, size_t size) {
    FakeAnswer *answer = &net->answers[net->answer_count++];
    memset(answer, 0, sizeof(*answer));
    answer->url = url;
    answer->body = (const unsigned char *)body;
    answer->size = size;
    answer->reachable = true;
    answer->has_content_length = true;
    answer->declared_length = size;
}

static bool cancel_after_first_read(void *ctx) {
    FakeNet *net = (FakeNet *)ctx;
    return net->cancel_after_reads > 0 && net->reads >= net->cancel_after_reads;
}

typedef struct {
    bool called;
    char disc_id[32];
    char sha1[64];
    char crc32[16];
    const char *url;
    const char *hosts;
} FakeFallbackState;

static bool fake_ra_fallback(void *context,
                             const char *disc_id,
                             const char *sha1_hex,
                             const char *crc32_hex,
                             char *out_url, size_t out_url_size,
                             char *out_allowed_hosts, size_t out_hosts_size) {
    FakeFallbackState *st = (FakeFallbackState *)context;
    st->called = true;
    snprintf(st->disc_id, sizeof(st->disc_id), "%s", disc_id ? disc_id : "");
    snprintf(st->sha1, sizeof(st->sha1), "%s", sha1_hex ? sha1_hex : "");
    snprintf(st->crc32, sizeof(st->crc32), "%s", crc32_hex ? crc32_hex : "");
    if (!st->url || !st->hosts) return false;
    snprintf(out_url, out_url_size, "%s", st->url);
    snprintf(out_allowed_hosts, out_hosts_size, "%s", st->hosts);
    return true;
}

static void put_be32(unsigned char *out, uint32_t value) {
    out[0] = (unsigned char)(value >> 24);
    out[1] = (unsigned char)(value >> 16);
    out[2] = (unsigned char)(value >> 8);
    out[3] = (unsigned char)value;
}

/* PNG's CRC-32 (polynomial 0xEDB88320, reflected), over a chunk's type and data. */
static uint32_t png_crc32(const unsigned char *bytes, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0u; i < size; i++) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* One chunk at out: its length, type, data and CRC. Returns the bytes written. */
static size_t png_chunk(unsigned char *out, const char *type, const unsigned char *data,
                        uint32_t size) {
    put_be32(out, size);
    memcpy(out + 4, type, 4u);
    if (size) memcpy(out + 8, data, size);
    put_be32(out + 8 + size, png_crc32(out + 4, 4u + (size_t)size));
    return 12u + (size_t)size;
}

/* A whole PNG of width x height, as the cache takes it: every chunk with its CRC. The image data
   is one byte, which no decoder draws: these tests check what the cache takes, not the picture. */
#define SMALL_PNG_SIZE (8u + (12u + 13u) + (12u + 1u) + 12u)

static void small_png(unsigned char out[SMALL_PNG_SIZE], uint32_t width, uint32_t height,
                      unsigned char data) {
    static const unsigned char kSignature[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    unsigned char ihdr[13] = {0};
    size_t at = sizeof(kSignature);
    put_be32(ihdr, width);
    put_be32(ihdr + 4, height);
    ihdr[8] = 8u;   /* bits a channel */
    ihdr[9] = 6u;   /* RGBA */
    memcpy(out, kSignature, sizeof(kSignature));
    at += png_chunk(out + at, "IHDR", ihdr, (uint32_t)sizeof(ihdr));
    at += png_chunk(out + at, "IDAT", &data, 1u);
    at += png_chunk(out + at, "IEND", NULL, 0u);
    assert(at == SMALL_PNG_SIZE);
}

static bool file_exists(const char *path) {
    return nk_platform_file_exists(path);
}

static void record_path_of(const char *picture, char *out, size_t size) {
    const int n = snprintf(out, size, "%s.sha256", picture);
    assert(n > 0 && (size_t)n < size);
}

static void remove_picture(const char *picture) {
    char record[NK_MAX_PATH + 8];
    record_path_of(picture, record, sizeof(record));
    assert(nk_remove_utf8(picture) == 0);
    (void)nk_remove_utf8(record);
    snprintf(record, sizeof(record), "%s.retry", picture);
    (void)nk_remove_utf8(record);
}

static void test_sanitization_and_urls(void) {
    char out[256];
    char url[NK_COVER_ART_URL_MAX];

    /* Every libretro special character `& * / : < > ? \ | "` maps to `_`. */
    assert(nk_cover_art_sanitize_name("A&B*C/D:E<F>G?H\\I|J\"K", out, sizeof(out)));
    assert(strcmp(out, "A_B_C_D_E_F_G_H_I_J_K") == 0);

    assert(nk_cover_art_sanitize_name(
        "Ratchet & Clank - Size Matters (USA) (En,Fr,De,Es,It)", out, sizeof(out)));
    assert(strcmp(out, "Ratchet _ Clank - Size Matters (USA) (En,Fr,De,Es,It)") == 0);

    /* Valid non-ASCII UTF-8 preserved; controls, invalid UTF-8, empty and tight buffer rejected. */
    assert(nk_cover_art_sanitize_name("Pok\xC3\xA9mon (Japan)", out, sizeof(out)));
    assert(strcmp(out, "Pok\xC3\xA9mon (Japan)") == 0);
    assert(!nk_cover_art_sanitize_name(NULL, out, sizeof(out)));
    assert(!nk_cover_art_sanitize_name("", out, sizeof(out)));
    assert(!nk_cover_art_sanitize_name("Bad\nName", out, sizeof(out)));
    assert(!nk_cover_art_sanitize_name("Bad\x7FName", out, sizeof(out)));
    assert(!nk_cover_art_sanitize_name("Bad\xFFName", out, sizeof(out)));
    assert(!nk_cover_art_sanitize_name("Four", out, 4u));

    /* RFC 3986 encoding over the libretro Named_Boxarts base URL. */
    assert(nk_cover_art_boxart_url(
        "Daxter (USA) (En,Fr,De,Es,It)", url, sizeof(url)));
    assert(strcmp(url,
                  "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/"
                  "Named_Boxarts/Daxter%20%28USA%29%20%28En%2CFr%2CDe%2CEs%2CIt%29.png") == 0);

    assert(nk_cover_art_boxart_url(
        "Ratchet & Clank: 'Test' ~ One_Two.v1", url, sizeof(url)));
    assert(strcmp(url,
                  "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/"
                  "Named_Boxarts/Ratchet%20_%20Clank_%20%27Test%27%20~%20One_Two.v1.png") == 0);

    assert(!nk_cover_art_boxart_url("Abc", url, 16u));
    printf("[COVER_ART_TEST] sanitization_and_urls: PASS\n");
}

static void test_png_validation_and_fetch(void) {
    /* 512 x 885 PNG header (typical libretro PSP boxart dimensions exceed 512 px height). */
    uint8_t valid_png[SMALL_PNG_SIZE];
    uint8_t huge_png[SMALL_PNG_SIZE]; /* 2049 px wide (> NK_COVER_ART_MAX_SIDE) */
    static const uint8_t kNotPng[] = "<html>404 Not Found</html>";

    uint32_t w = 0u, h = 0u;
    small_png(valid_png, 512u, 885u, 0u);
    small_png(huge_png, NK_COVER_ART_MAX_SIDE + 1u, 256u, 0u);
    assert(nk_cover_art_validate_png_header(valid_png, sizeof(valid_png),
                                            NK_COVER_ART_MAX_SIDE, &w, &h));
    assert(w == 512u && h == 885u);
    assert(!nk_cover_art_validate_png_header(huge_png, sizeof(huge_png),
                                             NK_COVER_ART_MAX_SIDE, &w, &h));
    assert(!nk_cover_art_validate_png_header(kNotPng, sizeof(kNotPng),
                                             NK_COVER_ART_MAX_SIDE, &w, &h));

    static const char *const kDatXml =
        "<?xml version=\"1.0\"?>\n"
        "<datafile>\n"
        "  <header><name>Synthetic Redump</name><version>1</version></header>\n"
        "  <game name=\"Daxter &amp; Friends &#39;Test&#39;: Edition (USA)\">\n"
        "    <serial>UCUS-98618</serial>\n"
        "    <rom name=\"daxter.iso\" size=\"2048\" crc=\"aabbccdd\" "
        "sha1=\"0123456789abcdef0123456789abcdef01234567\"/>\n"
        "  </game>\n"
        "  <game name=\"Missing Boxart (USA)\">\n"
        "    <serial>ULUS-99998</serial>\n"
        "    <rom name=\"missing.iso\" size=\"2048\" crc=\"11223344\" "
        "sha1=\"1111111111111111111111111111111111111111\"/>\n"
        "  </game>\n"
        "</datafile>\n";
    NkDiscDat dat;
    NkDiscExpandStatus dat_status;
    assert(nk_disc_dat_parse(kDatXml, strlen(kDatXml), &dat, &dat_status));

    char data_root[NK_MAX_PATH];
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    uint64_t bytes = 999u;
    char size_label[32];
    /* Non-existent cache reports 0 bytes without error. */
    assert(nk_cover_art_cache_size(data_root, &bytes) && bytes == 0u);
    nk_cover_art_format_size(bytes, size_label, sizeof(size_label));
    assert(strcmp(size_label, "0 KB") == 0);
    nk_cover_art_format_size(1468006u, size_label, sizeof(size_label));
    assert(strcmp(size_label, "1.4 MB") == 0);

    FakeNet net;
    memset(&net, 0, sizeof(net));
    char expected_url[NK_COVER_ART_URL_MAX];
    assert(nk_cover_art_boxart_url("Daxter & Friends 'Test': Edition (USA)",
                                   expected_url, sizeof(expected_url)));
    add_answer(&net, expected_url, valid_png, sizeof(valid_png));

    NkCoverArtSource source = NK_COVER_ART_SOURCE_NONE;
    /* Unmatched disc makes zero HTTP calls. */
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "ULUS99999",
               "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "deadbeef",
               NULL, NULL, NULL, NULL, &source) == NK_COVER_ART_NO_MATCH);
    assert(net.request_count == 0u);
    assert(source == NK_COVER_ART_SOURCE_NONE);

    /* Matched disc downloads once from thumbnails.libretro.com and stores <lowercase_sha1>.png. */
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "UCUS98618",
               "0123456789ABCDEF0123456789ABCDEF01234567", "AABBCCDD",
               NULL, NULL, NULL, NULL, &source) == NK_COVER_ART_OK);
    assert(source == NK_COVER_ART_SOURCE_LIBRETRO);
    assert(net.request_count == 1u);
    assert(strcmp(net.requested[0], expected_url) == 0);
    assert(strcmp(net.hosts[0], "thumbnails.libretro.com") == 0);

    char cache_file[NK_MAX_PATH];
    assert(nk_cover_art_cache_path(data_root, "0123456789ABCDEF0123456789ABCDEF01234567",
                                   cache_file, sizeof(cache_file)));
    assert(strstr(cache_file, "0123456789abcdef0123456789abcdef01234567.png") != NULL);
    assert(file_exists(cache_file));
    /* PNG, download digest and the one-byte preferred record. */
    assert(nk_cover_art_cache_size(data_root, &bytes) && bytes == sizeof(valid_png) + 64u + 1u);

    /* Missing (404), non-PNG, oversize PNG/content-length, and cancellation never write a cache file. */
    char bad_file[NK_MAX_PATH];
    assert(nk_cover_art_cache_path(data_root, "1111111111111111111111111111111111111111",
                                   bad_file, sizeof(bad_file)));
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "ULUS99998",
               "1111111111111111111111111111111111111111", "11223344",
               NULL, NULL, NULL, NULL, &source) == NK_COVER_ART_NOT_FOUND);
    assert(!file_exists(bad_file));

    memset(&net, 0, sizeof(net));
    add_answer(&net, "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/Named_Boxarts/NonPng.png",
               kNotPng, sizeof(kNotPng));
    assert(nk_cover_art_fetch_url(fake_open, &net, net.answers[0].url, "thumbnails.libretro.com",
                                  bad_file, NULL, NULL, NULL) == NK_COVER_ART_INVALID_PNG);
    assert(!file_exists(bad_file));

    memset(&net, 0, sizeof(net));
    add_answer(&net, "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/Named_Boxarts/Huge.png",
               huge_png, sizeof(huge_png));
    assert(nk_cover_art_fetch_url(fake_open, &net, net.answers[0].url, "thumbnails.libretro.com",
                                  bad_file, NULL, NULL, NULL) == NK_COVER_ART_INVALID_PNG);
    assert(!file_exists(bad_file));

    memset(&net, 0, sizeof(net));
    add_answer(&net, "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/Named_Boxarts/Big.png",
               valid_png, sizeof(valid_png));
    net.answers[0].declared_length = NK_COVER_ART_MAX_BYTES + 1u;
    assert(nk_cover_art_fetch_url(fake_open, &net, net.answers[0].url, "thumbnails.libretro.com",
                                  bad_file, NULL, NULL, NULL) == NK_COVER_ART_TOO_LARGE);
    assert(!file_exists(bad_file));

    /* Audit 2026-11-17: a connection that ends early. The server declared 4 KiB more than
       arrived and the read then reported a clean end. Failing before: the 33 bytes passed
       the header check and became the permanent cache entry. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/Named_Boxarts/Short.png",
               valid_png, sizeof(valid_png));
    net.answers[0].declared_length = sizeof(valid_png) + 4096u;
    assert(nk_cover_art_fetch_url(fake_open, &net, net.answers[0].url, "thumbnails.libretro.com",
                                  bad_file, NULL, NULL, NULL) == NK_COVER_ART_UNREACHABLE);
    assert(!file_exists(bad_file));
    assert(net.closes == 1);

    memset(&net, 0, sizeof(net));
    add_answer(&net, expected_url, valid_png, sizeof(valid_png));
    net.cancel_after_reads = 1;
    assert(nk_cover_art_fetch_url(fake_open, &net, expected_url, "thumbnails.libretro.com",
                                  bad_file, cancel_after_first_read, &net, NULL) == NK_COVER_ART_CANCELLED);
    assert(!file_exists(bad_file));

    /* #5663: a device with no HTTPS client to use says so. It is neither a missing cover nor a
       server that can't be reached. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, expected_url, valid_png, sizeof(valid_png));
    net.answers[0].refused = PACKAGE_HTTP_REFUSED_NO_CLIENT;
    assert(nk_cover_art_fetch_url(fake_open, &net, expected_url, "thumbnails.libretro.com",
                                  bad_file, NULL, NULL, NULL) == NK_COVER_ART_UNSUPPORTED);
    assert(!file_exists(bad_file));

    /* RetroAchievements fallback seam: invoked when primary libretro has no match. */
    FakeFallbackState ra;
    memset(&ra, 0, sizeof(ra));
    ra.url = "http://insecure.retroachievements.org/bad.png";
    ra.hosts = "retroachievements.org";
    NkCoverArtOptions providers = {.fallback = fake_ra_fallback, .fallback_context = &ra};

    memset(&net, 0, sizeof(net));
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "ULUS99998",
               "1111111111111111111111111111111111111111", "11223344",
               &providers, NULL, NULL, NULL, &source) == NK_COVER_ART_NOT_FOUND);
    assert(ra.called);
    assert(strcmp(ra.disc_id, "ULUS99998") == 0);
    assert(net.request_count == 1u); /* Primary libretro tried once; HTTP fallback refused. */

    ra.called = false;
    ra.url = "https://media.retroachievements.org/Images/099999.png";
    ra.hosts = "media.retroachievements.org";
    add_answer(&net, ra.url, valid_png, sizeof(valid_png));
    net.answers[0].reachable = false;
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "ULUS99998",
               "1111111111111111111111111111111111111111", "11223344",
               &providers, NULL, NULL, NULL, &source) == NK_COVER_ART_UNREACHABLE);
    net.answers[0].reachable = true;
    assert(nk_cover_art_fetch_for_disc(
               fake_open, &net, &dat, data_root, "ULUS99998",
               "1111111111111111111111111111111111111111", "11223344",
               &providers, NULL, NULL, NULL, &source) == NK_COVER_ART_OK);
    assert(source == NK_COVER_ART_SOURCE_RETROACHIEVEMENTS);
    assert(file_exists(bad_file));

    remove_picture(cache_file);
    remove_picture(bad_file);
    assert(nk_cover_art_cache_size(data_root, &bytes) && bytes == 0u);

    nk_disc_dat_free(&dat);
    printf("[COVER_ART_TEST] png_validation_and_fetch: PASS\n");
}

/* A cache lock that records how it is used; cancel_on_lock stands for a deleter
   that cancelled the fetch while the fetch waited for the lock. */
typedef struct {
    int locks;
    int unlocks;
    bool held;
    bool cancel_on_lock;
    bool cancelled;
    int checks_while_held;
} FakeCacheLock;

static void fake_cache_lock(void *context) {
    FakeCacheLock *lock = (FakeCacheLock *)context;
    assert(!lock->held);
    lock->locks++;
    lock->held = true;
    if (lock->cancel_on_lock) lock->cancelled = true;
}

static void fake_cache_unlock(void *context) {
    FakeCacheLock *lock = (FakeCacheLock *)context;
    assert(lock->held);
    lock->unlocks++;
    lock->held = false;
}

static bool fake_lock_cancelled(void *context) {
    FakeCacheLock *lock = (FakeCacheLock *)context;
    if (lock->held) lock->checks_while_held++;
    return lock->cancelled;
}

#define TEST_BOXART_URL \
    "https://thumbnails.libretro.com/Sony%20-%20PlayStation%20Portable/Named_Boxarts/Tiny.png"

/* The response's final URL (after redirects) must be on the allowlist too. */
static void test_redirect_refused(void) {
    char data_root[NK_MAX_PATH];
    char dest[NK_MAX_PATH];
    uint8_t tiny_png[SMALL_PNG_SIZE];
    FakeNet net;
    small_png(tiny_png, 2u, 2u, 0u);
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, "2222222222222222222222222222222222222222",
                                   dest, sizeof(dest)));

    memset(&net, 0, sizeof(net));
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    net.answers[0].final_url = "https://evil.example.com/Tiny.png";
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST,
                                  dest, NULL, NULL, NULL) == NK_COVER_ART_REDIRECT_REFUSED);
    assert(net.reads == 0 && net.closes == 1);
    assert(!file_exists(dest));

    /* A look-alike host and an http:// final URL are refused the same way. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    net.answers[0].final_url = "https://thumbnails.libretro.com.example.com/Tiny.png";
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST,
                                  dest, NULL, NULL, NULL) == NK_COVER_ART_REDIRECT_REFUSED);
    net.answers[0].final_url = "http://thumbnails.libretro.com/Tiny.png";
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST,
                                  dest, NULL, NULL, NULL) == NK_COVER_ART_REDIRECT_REFUSED);
    assert(!file_exists(dest));

    /* No final URL at all is refused, not assumed to be the request URL. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    net.answers[0].no_final_url = true;
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST,
                                  dest, NULL, NULL, NULL) == NK_COVER_ART_REDIRECT_REFUSED);
    assert(net.closes == 1);
    assert(!file_exists(dest));

    /* A redirect that stays on the allowed host (any case) is accepted. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    net.answers[0].final_url = "https://THUMBNAILS.libretro.com/mirror/Tiny.png";
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST,
                                  dest, NULL, NULL, NULL) == NK_COVER_ART_OK);
    assert(file_exists(dest));
    assert(strcmp(nk_cover_art_status_name(NK_COVER_ART_REDIRECT_REFUSED),
                  "REDIRECT_REFUSED") == 0);
    remove_picture(dest);
    printf("[COVER_ART_TEST] redirect_refused: PASS\n");
}

/* A fetch writes only while it holds the cache lock and checks its cancel flag
   again under it, so a deleter that cancels and then takes the lock never sees
   a late write (the player's Refresh, setting off and factory reset). */
static void test_cache_lock_and_late_cancel(void) {
    char data_root[NK_MAX_PATH];
    char dest[NK_MAX_PATH];
    uint8_t tiny_png[SMALL_PNG_SIZE];
    FakeNet net;
    FakeCacheLock state;
    NkCoverArtCacheLock lock = {fake_cache_lock, fake_cache_unlock, &state};
    small_png(tiny_png, 2u, 2u, 0u);
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, "3333333333333333333333333333333333333333",
                                   dest, sizeof(dest)));

    /* Cancelled while it waited for the lock: nothing is written, lock balanced. */
    memset(&net, 0, sizeof(net));
    memset(&state, 0, sizeof(state));
    state.cancel_on_lock = true;
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST, dest,
                                  fake_lock_cancelled, &state, &lock) == NK_COVER_ART_CANCELLED);
    assert(state.locks == 1 && state.unlocks == 1 && !state.held);
    assert(state.checks_while_held == 1);
    assert(!file_exists(dest));

    /* Not cancelled: written under the lock, which is released afterwards. */
    memset(&net, 0, sizeof(net));
    memset(&state, 0, sizeof(state));
    add_answer(&net, TEST_BOXART_URL, tiny_png, sizeof(tiny_png));
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST, dest,
                                  fake_lock_cancelled, &state, &lock) == NK_COVER_ART_OK);
    assert(state.locks == 1 && state.unlocks == 1 && !state.held);
    assert(state.checks_while_held == 1);
    assert(file_exists(dest));

    /* A refused response never takes the lock. */
    memset(&net, 0, sizeof(net));
    memset(&state, 0, sizeof(state));
    add_answer(&net, TEST_BOXART_URL, "nope", 4u);
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST, dest,
                                  fake_lock_cancelled, &state, &lock) == NK_COVER_ART_INVALID_PNG);
    assert(state.locks == 0 && state.unlocks == 0);

    remove_picture(dest);
    printf("[COVER_ART_TEST] cache_lock_and_late_cancel: PASS\n");
}

static void write_picture(const char *path, const void *bytes, size_t size) {
    FILE *file = nk_platform_fopen_private(path, "wb");
    assert(file && fwrite(bytes, 1u, size, file) == size);
    assert(fclose(file) == 0);
}

static bool holds(const char *path, const void *bytes, size_t size) {
    unsigned char got[256];
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
    const size_t count = fread(got, 1u, sizeof(got), file);
    fclose(file);
    return count == size && memcmp(got, bytes, size) == 0;
}

/* #6219: the site's cover of Gran Turismo has a color profile whose CRC is wrong. It draws, and
   the launcher refused it. What makes up the picture still needs its CRC. */
static void test_a_note_with_a_wrong_crc_keeps_the_picture(void) {
    enum { HEAD = 8 + 25, NOTE = 12 + 4 };
    static const unsigned char kNote[4] = {1u, 2u, 3u, 4u};
    static const struct { const char *type; bool taken; } kCases[] = {
        {"iCCP", true}, {"zTXt", true}, {"tRNS", false}, {"PLTE", false}};
    uint8_t plain[SMALL_PNG_SIZE], noted[SMALL_PNG_SIZE + NOTE];
    char data_root[NK_MAX_PATH], dest[NK_MAX_PATH];
    small_png(plain, 2u, 2u, 1u);
    memcpy(noted, plain, HEAD);
    memcpy(noted + HEAD + NOTE, plain + HEAD, sizeof(plain) - HEAD);
    for (size_t i = 0u; i < sizeof(kCases) / sizeof(kCases[0]); i++) {
        assert(png_chunk(noted + HEAD, kCases[i].type, kNote, (uint32_t)sizeof(kNote)) == NOTE);
        assert(nk_cover_art_validate_png(noted, sizeof(noted), NK_COVER_ART_MAX_SIDE));
        noted[HEAD + NOTE - 1] ^= 0x10u;
        assert(nk_cover_art_validate_png(noted, sizeof(noted), NK_COVER_ART_MAX_SIDE) ==
               kCases[i].taken);
    }
    /* The picture arrives as the site sent it. */
    assert(png_chunk(noted + HEAD, "iCCP", kNote, (uint32_t)sizeof(kNote)) == NOTE);
    noted[HEAD + NOTE - 1] ^= 0x10u;
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, "7777777777777777777777777777777777777777", dest,
                                   sizeof(dest)));
    FakeNet net;
    memset(&net, 0, sizeof(net));
    add_answer(&net, TEST_BOXART_URL, noted, sizeof(noted));
    assert(nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST, dest,
                                  NULL, NULL, NULL) == NK_COVER_ART_OK);
    assert(holds(dest, noted, sizeof(noted)));
}

/* The old picture stays until a whole new one has arrived, and one a person put there stays
   for good. Failing before: the refresh deleted every picture first, a picture with a good
   header took the place of the old one whatever followed it, and so did any picture of the
   person's. */
static void test_a_fetch_never_loses_a_picture(void) {
    uint8_t first[SMALL_PNG_SIZE], second[SMALL_PNG_SIZE], damaged[SMALL_PNG_SIZE];
    static const char kPage[] = "<html>Too many requests</html>";
    char data_root[NK_MAX_PATH], dest[NK_MAX_PATH], record[NK_MAX_PATH + 8];
    FakeNet net;
    small_png(first, 2u, 2u, 1u);
    small_png(second, 2u, 2u, 2u);
    small_png(damaged, 2u, 2u, 3u);
    damaged[8u + 25u + 8u] ^= 0x10u; /* the image data no longer matches its CRC */
    assert(nk_cover_art_validate_png(first, sizeof(first), NK_COVER_ART_MAX_SIDE));
    assert(!nk_cover_art_validate_png(damaged, sizeof(damaged), NK_COVER_ART_MAX_SIDE));
    for (size_t cut = 0u; cut < sizeof(first); cut++) {
        assert(!nk_cover_art_validate_png(first, cut, NK_COVER_ART_MAX_SIDE));
    }
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, "6666666666666666666666666666666666666666", dest,
                                   sizeof(dest)));
    record_path_of(dest, record, sizeof(record));
#define FETCH() nk_cover_art_fetch_url(fake_open, &net, TEST_BOXART_URL, NK_COVER_ART_HOST, dest, \
                                       NULL, NULL, NULL)
#define ANSWER(body, size) (memset(&net, 0, sizeof(net)), \
                            add_answer(&net, TEST_BOXART_URL, (body), (size)))
    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_OK && holds(dest, first, sizeof(first)));

    /* #6397: sha256sum puts the file name after the digest. Neither file is ours. */
    char checksum[96];
    FILE *f = nk_fopen_utf8(record, "rb");
    assert(f && fread(checksum, 1u, 64u, f) == 64u);
    fclose(f);
    strcpy(checksum + 64, "  my-cover.png\n");
    write_picture(record, checksum, strlen(checksum));
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(dest, first, sizeof(first)));
    assert(holds(record, checksum, strlen(checksum)));
    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(record, checksum, strlen(checksum)));
    assert(nk_remove_utf8(dest) == 0);
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && !file_exists(dest));
    assert(holds(record, checksum, strlen(checksum)));
    write_picture(dest, first, sizeof(first));
    write_picture(record, checksum, 64u);

    /* Each failure keeps the old picture, and it can still be replaced afterwards. */
    ANSWER(second, sizeof(second));
    net.answers[0].reachable = false;
    assert(FETCH() == NK_COVER_ART_UNREACHABLE && holds(dest, first, sizeof(first)));
    ANSWER(second, sizeof(second));
    net.answers[0].fail_read = true;
    assert(FETCH() == NK_COVER_ART_UNREACHABLE && holds(dest, first, sizeof(first)));
    memset(&net, 0, sizeof(net));
    assert(FETCH() == NK_COVER_ART_NOT_FOUND && holds(dest, first, sizeof(first)));
    ANSWER(kPage, sizeof(kPage) - 1u);
    assert(FETCH() == NK_COVER_ART_INVALID_PNG && holds(dest, first, sizeof(first)));
    ANSWER(damaged, sizeof(damaged));
    assert(FETCH() == NK_COVER_ART_INVALID_PNG && holds(dest, first, sizeof(first)));
    /* Cut short by a server that names no length: its header alone is good. */
    ANSWER(second, 40u);
    net.answers[0].has_content_length = false;
    assert(FETCH() == NK_COVER_ART_INVALID_PNG && holds(dest, first, sizeof(first)));

    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_UNCHANGED && holds(dest, first, sizeof(first)));
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OK && holds(dest, second, sizeof(second)));

    /* A picture a person put over the downloaded one, and one put where there was none. */
    write_picture(dest, first, sizeof(first));
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(dest, first, sizeof(first)));
    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(dest, first, sizeof(first)));
    assert(nk_remove_utf8(record) == 0);
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(dest, first, sizeof(first)));
    write_picture(dest, "my drawing", 10u);
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OWN_PICTURE && holds(dest, "my drawing", 10u));

    /* A cover from a version that kept no record: the source still has it, so it is a
       download, and a later one replaces it. */
    write_picture(dest, first, sizeof(first));
    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_UNCHANGED && file_exists(record));
    ANSWER(second, sizeof(second));
    assert(FETCH() == NK_COVER_ART_OK && holds(dest, second, sizeof(second)));

    /* An empty file is no picture. */
    write_picture(dest, "", 0u);
    ANSWER(first, sizeof(first));
    assert(FETCH() == NK_COVER_ART_OK && holds(dest, first, sizeof(first)));
#undef ANSWER
#undef FETCH
    remove_picture(dest);
    printf("[COVER_ART_TEST] a_fetch_never_loses_a_picture: PASS\n");
}

/* The socket calls the loopback route test needs, the same on Windows and Linux. */
#ifdef _WIN32
typedef SOCKET LbSock;
#  define LB_INVALID INVALID_SOCKET
#  define LB_SEND_FLAGS 0
#  define lb_close closesocket
static bool lb_would_block(void) { return WSAGetLastError() == WSAEWOULDBLOCK; }
static void lb_nonblocking(LbSock sock) {
    u_long on = 1u;
    (void)ioctlsocket(sock, FIONBIO, &on);
}
#else
typedef int LbSock;
#  define LB_INVALID (-1)
#  ifdef MSG_NOSIGNAL
#    define LB_SEND_FLAGS MSG_NOSIGNAL
#  else
#    define LB_SEND_FLAGS 0
#  endif
#  define lb_close close
static bool lb_would_block(void) { return errno == EAGAIN || errno == EWOULDBLOCK; }
static void lb_nonblocking(LbSock sock) {
    int flags = fcntl(sock, F_GETFL, 0);
    (void)fcntl(sock, F_SETFL, flags | O_NONBLOCK);
}
#endif

/* ---- A small HTTP server on the loopback address, and a transport that talks to it ----------
   The route tests below send the player's own requests over a real TCP connection to a server
   that lives in this process and listens on 127.0.0.1 at a port the system picks, so nothing
   leaves the machine. Every https:// host the code under test names is mapped to that one server;
   the server records the request it was sent and answers from a table written for the test. The
   transport sends each request as the player's HTTPS client does (the host, the client name the
   player sends for cover art, nothing else) and follows redirects by the player's own rule,
   package_http_open_following (the rule its WinHTTP transport keeps, #4776): within the allowed
   host only, and a redirect to another host comes back unfollowed, naming that host, for the code
   under test to refuse. The server is pumped from the client's own reads, so no thread, sleep or
   fixed port is needed. */

typedef struct {
    int status;                      /* 200, 302, 404 ... */
    const char *location;            /* Location header, or NULL */
    const char *content_type;        /* Content-Type header, or NULL */
    const unsigned char *body;
    size_t body_size;                /* bytes sent after the headers, then the connection ends */
    long declared_length;            /* Content-Length sent: -1 is body_size, -2 sends none */
} LbReply;

typedef struct {
    LbSock listener;
    unsigned short port;
    const LbReply *replies;          /* answered in order, one per connection */
    size_t reply_count;
    size_t served;                   /* connections the server accepted */
    size_t attempts;
    char requests[6][512];           /* the request text the server read, per connection */
    char location[512];              /* the last answer's Location header */
    const char *bearer;              /* the key the next request carries, or NULL */
    LbSock client;
    LbSock conn;
    unsigned char *out;
    size_t out_size;
    size_t out_sent;
    unsigned char lead[8192];        /* body bytes that arrived with the headers */
    size_t lead_size;
    size_t lead_pos;
    int responses_closed;
} LbServer;

#define LB_REQUIRE(cond)                                                              \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "loopback test setup failed at %s:%d: %s\n", __FILE__,    \
                    __LINE__, #cond);                                                 \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static void lb_start(LbServer *srv, const LbReply *replies, size_t count) {
    struct sockaddr_in addr;
    socklen_t len = (socklen_t)sizeof(addr);
#ifdef _WIN32
    static bool wsa_ready;
    if (!wsa_ready) {
        WSADATA data;
        LB_REQUIRE(WSAStartup(MAKEWORD(2, 2), &data) == 0);
        wsa_ready = true;
    }
#endif
    memset(srv, 0, sizeof(*srv));
    srv->client = LB_INVALID;
    srv->conn = LB_INVALID;
    srv->replies = replies;
    srv->reply_count = count;
    srv->listener = socket(AF_INET, SOCK_STREAM, 0);
    LB_REQUIRE(srv->listener != LB_INVALID);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0; /* the system picks a free port */
    LB_REQUIRE(bind(srv->listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    LB_REQUIRE(listen(srv->listener, 4) == 0);
    LB_REQUIRE(getsockname(srv->listener, (struct sockaddr *)&addr, &len) == 0);
    srv->port = ntohs(addr.sin_port);
}

/* From now on a connection is refused, as to a host that does not answer. */
static void lb_stop_listening(LbServer *srv) {
    if (srv->listener != LB_INVALID) lb_close(srv->listener);
    srv->listener = LB_INVALID;
}

static void lb_drop_connection(LbServer *srv) {
    if (srv->client != LB_INVALID) lb_close(srv->client);
    if (srv->conn != LB_INVALID) lb_close(srv->conn);
    srv->client = LB_INVALID;
    srv->conn = LB_INVALID;
    free(srv->out);
    srv->out = NULL;
    srv->out_size = srv->out_sent = 0u;
}

static void lb_finish(LbServer *srv) {
    lb_drop_connection(srv);
    lb_stop_listening(srv);
}

/* Sends what the answer still has to the client without waiting; the end of the answer closes
   the server's side, which is the client's end of file. */
static void lb_pump(LbServer *srv) {
    if (!srv->out) return;
    while (srv->conn != LB_INVALID && srv->out_sent < srv->out_size) {
        int sent = (int)send(srv->conn, (const char *)srv->out + srv->out_sent,
                             (int)(srv->out_size - srv->out_sent), LB_SEND_FLAGS);
        if (sent <= 0) return;
        srv->out_sent += (size_t)sent;
    }
    if (srv->conn != LB_INVALID && srv->out_sent == srv->out_size) {
        lb_close(srv->conn);
        srv->conn = LB_INVALID;
    }
}

/* 1: bytes, 0: the server ended the answer, -1: nothing came within ten seconds. */
static int lb_recv_some(LbServer *srv, unsigned char *buffer, size_t capacity, size_t *got) {
    time_t deadline = time(NULL) + 10;
    for (;;) {
        int n;
        lb_pump(srv);
        n = (int)recv(srv->client, (char *)buffer, (int)capacity, 0);
        if (n > 0) {
            *got = (size_t)n;
            return 1;
        }
        if (n == 0) return 0;
        if (!lb_would_block() || time(NULL) > deadline) return -1;
    }
}

static bool lb_split_url(const char *url, char *host, size_t host_size, char *path,
                         size_t path_size) {
    const char *slash;
    size_t host_len;
    if (strncmp(url, "https://", 8u) != 0) return false;
    slash = strchr(url + 8, '/');
    host_len = slash ? (size_t)(slash - (url + 8)) : strlen(url + 8);
    if (host_len == 0u || host_len >= host_size) return false;
    memcpy(host, url + 8, host_len);
    host[host_len] = '\0';
    if (snprintf(path, path_size, "%s", slash ? slash : "/") >= (int)path_size) return false;
    return true;
}

/* The server's half of one exchange: accept, read the request, queue the answer. */
static void lb_serve_one(LbServer *srv) {
    char request[512];
    size_t used = 0u;
    const LbReply *reply = srv->served < srv->reply_count ? &srv->replies[srv->served] : NULL;
    LbReply not_found = {404, NULL, "text/plain", (const unsigned char *)"no", 2u, -1};
    char head[512];
    int head_size;
    time_t deadline = time(NULL) + 10;
    LB_REQUIRE(srv->conn == LB_INVALID);
    srv->conn = accept(srv->listener, NULL, NULL);
    LB_REQUIRE(srv->conn != LB_INVALID);
    lb_nonblocking(srv->conn);
    request[0] = '\0';
    while (strstr(request, "\r\n\r\n") == NULL) {
        int n;
        LB_REQUIRE(used + 1u < sizeof(request) && time(NULL) <= deadline);
        n = (int)recv(srv->conn, request + used, (int)(sizeof(request) - 1u - used), 0);
        if (n > 0) {
            used += (size_t)n;
            request[used] = '\0';
        } else {
            LB_REQUIRE(n < 0 && lb_would_block());
        }
    }
    if (srv->served < sizeof(srv->requests) / sizeof(srv->requests[0])) {
        snprintf(srv->requests[srv->served], sizeof(srv->requests[0]), "%s", request);
    }
    srv->served++;
    if (!reply) reply = &not_found;
    if (!reply->status) return; /* Accept the request but send nothing until the client times out. */
    head_size = snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\n", reply->status);
    if (reply->content_type) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Content-Type: %s\r\n", reply->content_type);
    }
    if (reply->location) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Location: %s\r\n", reply->location);
    }
    if (reply->declared_length != -2) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Content-Length: %ld\r\n",
                              reply->declared_length == -1 ? (long)reply->body_size
                                                           : reply->declared_length);
    }
    head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                          "Connection: close\r\n\r\n");
    LB_REQUIRE(head_size > 0 && (size_t)head_size < sizeof(head));
    srv->out_size = (size_t)head_size + reply->body_size;
    srv->out = (unsigned char *)malloc(srv->out_size);
    LB_REQUIRE(srv->out != NULL);
    memcpy(srv->out, head, (size_t)head_size);
    if (reply->body_size) memcpy(srv->out + head_size, reply->body, reply->body_size);
    srv->out_sent = 0u;
}

static bool lb_read(void *context, unsigned char *buffer, size_t capacity, size_t *got) {
    LbServer *srv = (LbServer *)context;
    int state;
    if (srv->lead_pos < srv->lead_size) {
        size_t left = srv->lead_size - srv->lead_pos;
        *got = left < capacity ? left : capacity;
        memcpy(buffer, srv->lead + srv->lead_pos, *got);
        srv->lead_pos += *got;
        return true;
    }
    state = lb_recv_some(srv, buffer, capacity, got);
    if (state == 0) *got = 0u;
    return state >= 0;
}

static void lb_close_response(void *context) {
    LbServer *srv = (LbServer *)context;
    srv->responses_closed++;
    lb_drop_connection(srv);
}

/* One GET over a real connection to the test's server, as the player's HTTPS client sends it: the
   host, the client name and nothing more. Every https:// host is the one loopback server. False,
   with nothing open, when the host does not answer (the server stopped listening) or the
   connection ends before the answer's headers do. */
static bool lb_get_once(void *context, const char *url, const char *user_agent,
                        PackageHttpHop *hop) {
    LbServer *srv = (LbServer *)context;
    char host[256], path[512], request[700];
    unsigned char block[8192];
    struct sockaddr_in addr;
    size_t used = 0u, request_size;
    char *end, *where, *length;
    if (!lb_split_url(url, host, sizeof(host), path, sizeof(path))) return false;
    srv->client = socket(AF_INET, SOCK_STREAM, 0);
    LB_REQUIRE(srv->client != LB_INVALID);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(srv->port);
    if (connect(srv->client, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        lb_drop_connection(srv);
        return false;
    }
    request_size = (size_t)snprintf(request, sizeof(request),
                                    "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\n"
                                    "%s%s%sConnection: close\r\n\r\n",
                                    path, host, user_agent,
                                    srv->bearer ? "Authorization: Bearer " : "",
                                    srv->bearer ? srv->bearer : "", srv->bearer ? "\r\n" : "");
    LB_REQUIRE(request_size < sizeof(request));
    LB_REQUIRE(send(srv->client, request, (int)request_size, LB_SEND_FLAGS) ==
               (int)request_size);
    lb_nonblocking(srv->client);
    lb_serve_one(srv);
    for (;;) {
        size_t got = 0u;
        int state;
        block[used] = 0;
        if (used >= 4u && strstr((const char *)block, "\r\n\r\n")) break;
        LB_REQUIRE(used + 1u < sizeof(block));
        state = lb_recv_some(srv, block + used, sizeof(block) - 1u - used, &got);
        if (state <= 0) {
            lb_drop_connection(srv);
            return false;
        }
        used += got;
    }
    block[used] = 0;
    end = strstr((char *)block, "\r\n\r\n") + 4;
    memset(hop, 0, sizeof(*hop));
    hop->status = atoi((const char *)block + 9);
    where = strstr((char *)block, "\r\nLocation: ");
    if (where != NULL && where < end) {
        where += 12;
        snprintf(srv->location, sizeof(srv->location), "%.*s",
                 (int)(strstr(where, "\r\n") - where), where);
        hop->location = srv->location;
    }
    length = strstr((char *)block, "\r\nContent-Length: ");
    hop->has_content_length = length != NULL && length < end;
    if (hop->has_content_length) hop->content_length = (uint64_t)strtoull(length + 18, NULL, 10);
    const char *type = strstr((char *)block, "\r\nContent-Type: ");
    if (type && type < end) sscanf(type + 16, "%95[^\r\n]", hop->media_type);
    srv->lead_size = used - (size_t)(end - (char *)block);
    srv->lead_pos = 0u;
    LB_REQUIRE(srv->lead_size <= sizeof(srv->lead));
    memcpy(srv->lead, end, srv->lead_size);
    hop->context = srv;
    hop->read = lb_read;
    hop->close = lb_close_response;
    return true;
}

/* The transport under test's stand-in for the player's: the native transport's redirect rule
   (package_http_open_following) over lb_get_once, with the client name the player gives its native
   transport for cover art (resolve_transport in cover_art.c). A host that does not answer, or any
   status but 200 or a redirect, is a failed request. */
static bool lb_open(void *context, const char *url, const char *allowed_hosts,
                    PackageHttpResponse *response) {
    ((LbServer *)context)->attempts++;
    const PackageHttpOptions options = {NK_COVER_ART_USER_AGENT, NULL};
    return package_http_open_following(lb_get_once, context, &options, url, allowed_hosts,
                                       response);
}

/* The route a player's cover art takes, end to end on loopback (#4757, #4776): a disc the player
   verified is matched in the Redump list by name, the box art is requested over a real TCP
   connection from a server this test runs on 127.0.0.1 (the player's own transport is HTTPS-only
   and has no host override, so the test's transport stands in for it: see lb_open above), checked,
   and installed in the cache. The fixtures are written for the test, in the shape
   thumbnails.libretro.com answers with: a real PNG about 45 KB long that arrives over several reads
   and that the library page's own decoder draws, a redirect within the host, a 404 page for a name it
   does not have, a redirect to another host, an answer cut short, one that declares more than the
   limit, and a page where a picture should be. Both the label and the bytes are checked.
   Each failure runs with a cover already installed for the disc, which
   must stay byte for byte as it was. Outside a refresh a failure shows no message: the library page keeps drawing
   that cover, or its placeholder until the next library sync (player_cover_art_tick).
   The switch that keeps the player from asking at all is the
   player's (test_next_ui_cover_art_opt_in_and_refresh in test_player_ui.py checks it with the real
   UI, and it has no confirm step of its own); here the library is shown to send nothing for a disc
   the list does not name. */
static bool read_whole_file(const char *path, unsigned char *out, size_t capacity, size_t *size) {
    FILE *file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
    *size = fread(out, 1u, capacity, file);
    fclose(file);
    return true;
}

static bool install_previous_cover(const char *path, const unsigned char *bytes, size_t size) {
    FILE *file;
    size_t written;
    {
        char folder[NK_MAX_PATH];
        size_t len = strlen(path);
        if (len >= sizeof(folder)) return false;
        memcpy(folder, path, len + 1u);
        while (len > 0u && folder[len - 1u] != '/' && folder[len - 1u] != '\\') len--;
        if (len == 0u) return false;
        folder[len - 1u] = '\0';
        if (!nk_platform_mkdir_p_private(folder)) return false;
    }
    file = nk_platform_fopen_private(path, "wb");
    if (!file) return false;
    written = fwrite(bytes, 1u, size, file);
    return fclose(file) == 0 && written == size;
}

/* The route test's picture: ROUTE_PNG_W by ROUTE_PNG_H RGB pixels at 8 bits a channel, a box art's
   portrait shape, written out as a complete PNG (each chunk with its CRC, the pixel rows in one
   stored zlib block with its Adler-32, then IEND), so any PNG decoder reads it. route_png_pixel
   says what each pixel is, so the decoded picture can be checked. */
#define ROUTE_PNG_W 100u
#define ROUTE_PNG_H 150u
#define ROUTE_PNG_ROWS (ROUTE_PNG_H * (1u + ROUTE_PNG_W * 3u)) /* a filter byte, then the row */
#define ROUTE_PNG_IDAT (2u + 5u + ROUTE_PNG_ROWS + 4u)
#define ROUTE_PNG_SIZE (8u + (12u + 13u) + (12u + ROUTE_PNG_IDAT) + 12u)

static void route_png_pixel(uint32_t x, uint32_t y, unsigned char rgb[3]) {
    rgb[0] = (unsigned char)(x * 2u);
    rgb[1] = (unsigned char)(y + 40u);
    rgb[2] = (unsigned char)((x * 7u) ^ (y * 3u));
}

static size_t route_png(unsigned char *out) {
    static const unsigned char kSignature[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    static unsigned char idat[ROUTE_PNG_IDAT];
    unsigned char ihdr[13];
    uint32_t a = 1u, b = 0u;
    size_t at = 0u, size = 0u;
    put_be32(ihdr, ROUTE_PNG_W);
    put_be32(ihdr + 4, ROUTE_PNG_H);
    ihdr[8] = 8u;   /* bits a channel */
    ihdr[9] = 2u;   /* RGB */
    ihdr[10] = ihdr[11] = ihdr[12] = 0u; /* deflate, adaptive filters, no interlace */
    idat[at++] = 0x78u; /* zlib: deflate with a 32 KiB window; 0x7801 is a multiple of 31 */
    idat[at++] = 0x01u;
    idat[at++] = 0x01u; /* the last block, stored */
    idat[at++] = (unsigned char)(ROUTE_PNG_ROWS & 0xFFu);
    idat[at++] = (unsigned char)(ROUTE_PNG_ROWS >> 8);
    idat[at++] = (unsigned char)~(ROUTE_PNG_ROWS & 0xFFu);
    idat[at++] = (unsigned char)~(ROUTE_PNG_ROWS >> 8);
    for (uint32_t y = 0u; y < ROUTE_PNG_H; y++) {
        idat[at++] = 0u; /* filter: none */
        for (uint32_t x = 0u; x < ROUTE_PNG_W; x++, at += 3u) route_png_pixel(x, y, idat + at);
    }
    for (size_t i = 7u; i < at; i++) {
        a = (a + idat[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    put_be32(idat + at, (b << 16) | a);
    at += 4u;
    memcpy(out, kSignature, sizeof(kSignature));
    size = sizeof(kSignature);
    size += png_chunk(out + size, "IHDR", ihdr, (uint32_t)sizeof(ihdr));
    size += png_chunk(out + size, "IDAT", idat, (uint32_t)at);
    size += png_chunk(out + size, "IEND", NULL, 0u);
    return size;
}

/* The installed file is a picture the library page draws: it decodes with the page's own decoder
   (nk_ui_image_decode_png) within the limits the page reads a cover with (player_ui_art_decode_cover:
   8 MB and 2048 px a side, NK_COVER_ART_MAX_BYTES and NK_COVER_ART_MAX_SIDE), to the pixels drawn. */
static void assert_cover_draws(const unsigned char *bytes, size_t size) {
    static const uint32_t kAt[][2] = {{0u, 0u}, {ROUTE_PNG_W - 1u, 0u}, {37u, 81u},
                                      {0u, ROUTE_PNG_H - 1u}, {ROUTE_PNG_W - 1u, ROUTE_PNG_H - 1u}};
    const NkUiImageLimits limits = {NK_COVER_ART_MAX_BYTES, NK_COVER_ART_MAX_SIDE,
                                    NK_COVER_ART_MAX_SIDE};
    NkUiImage image;
    NkUiImageStatus status;
    memset(&image, 0, sizeof(image));
    status = nk_ui_image_decode_png(bytes, size, &limits, &image);
    if (status != NK_UI_IMAGE_OK) {
        fprintf(stderr, "[COVER_ART_TEST] the installed cover does not decode: %s\n",
                nk_ui_image_status_name(status));
    }
    assert(status == NK_UI_IMAGE_OK);
    assert(image.width == ROUTE_PNG_W && image.height == ROUTE_PNG_H && image.rgba_pm != NULL);
    for (size_t i = 0u; i < sizeof(kAt) / sizeof(kAt[0]); i++) {
        unsigned char rgb[3];
        const uint8_t *pixel = image.rgba_pm + ((size_t)kAt[i][1] * image.width + kAt[i][0]) * 4u;
        route_png_pixel(kAt[i][0], kAt[i][1], rgb);
        assert(pixel[0] == rgb[0] && pixel[1] == rgb[1] && pixel[2] == rgb[2] && pixel[3] == 255u);
    }
    nk_ui_image_free(&image);
}

static bool cancel_after_request(void *context) {
    return ((LbServer *)context)->attempts != 0;
}

/* #6220 and #6256. Disc and names from assets/redump/redump-psp.zip. Only the test
   picture travels over loopback. Each lookup starts with just the files on disk. */
static void test_cover_retries(void) {
    const char *sha = "3238b23f3f99e6d7b598d7703b53a4f5437d0b6c";
    const int64_t day = 86400;
    NkCoverArtOptions options = {.now = 1700000000};
    char root[NK_MAX_PATH], path[NK_MAX_PATH];
    NkDiscDat dat;
    NkDiscExpandStatus status;
    LbServer srv;
    static unsigned char png[ROUTE_PNG_SIZE], got[ROUTE_PNG_SIZE + 16];
    size_t size;
    bool cached;
    assert(nk_platform_resolve_path(NK_PATH_DATA, root, sizeof(root)));
    assert(nk_cover_art_cache_path(root, sha, path, sizeof(path)));
    const char *base = nk_platform_dir_exists("assets/redump") ? "." : "../bin";
    char bundled[NK_MAX_PATH];
    assert(nk_disc_bundled_dat_path(base, bundled, sizeof(bundled)));
    assert(nk_disc_dat_load(bundled, &dat, &status));
    assert(route_png(png) == sizeof(png));
    const LbReply replies[] = {{.status = 404}, {.status = 410}, {.status = 404},
                               {200, NULL, "image/png", png, sizeof(png), -1}};
#define ASK(refresh) nk_cover_art_needs_download(root, sha, refresh, &options, &cached)
#define FETCH() nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, root, "UCUS98737", sha, \
                    "b82d36cb", &options, NULL, NULL, NULL, NULL)
    /* A failure after an earlier 404 is not a miss. */
    const LbReply errors[] = {{.status = 503}, {302, "https://elsewhere.example/a.png", NULL, NULL, 0, -1},
                              {200, NULL, "image/png", png, 12, -1}};
    const NkCoverArtStatus expected[] = {NK_COVER_ART_UNREACHABLE, NK_COVER_ART_REDIRECT_REFUSED,
                                         NK_COVER_ART_INVALID_PNG};
    for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); i++) {
        const LbReply failed[] = {replies[0], errors[i]};
        lb_start(&srv, failed, 2);
        assert(FETCH() == expected[i] && srv.attempts == 2);
        assert(ASK(false) && !cached);
        lb_finish(&srv);
    }
    FakeCacheLock state = {.cancel_on_lock = true};
    NkCoverArtCacheLock lock = {fake_cache_lock, fake_cache_unlock, &state};
    lb_start(&srv, NULL, 0);
    assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, root, "UCUS98737", sha, "b82d36cb",
                                       &options, fake_lock_cancelled, &state, &lock, NULL)
           == NK_COVER_ART_CANCELLED);
    assert(state.locks == 1 && state.unlocks == 1 && state.checks_while_held == 1);
    assert(ASK(false) && !cached);
    lb_finish(&srv);
    lb_start(&srv, NULL, 0);
    assert(FETCH() == NK_COVER_ART_NOT_FOUND && srv.attempts == 4);
    lb_finish(&srv);
    assert(!ASK(false) && !cached);
    assert(ASK(true) && !cached);
    lb_start(&srv, NULL, 0);
    assert(FETCH() == NK_COVER_ART_NOT_FOUND && srv.attempts == 4);
    lb_finish(&srv);
    options.now -= 3600;
    assert(ASK(false) && !cached);
    options.now += 3600;
    options.now += day - 1;
    assert(!ASK(false) && !cached);
    options.now++;
    assert(ASK(false) && !cached);

    lb_start(&srv, replies, 4);
    assert(FETCH() == NK_COVER_ART_OK && srv.attempts == 4);
    assert(strstr(srv.requests[0], "Ghost%20of%20Sparta%20%28USA%29%20%28En%2CFr%2CEs%29.png "));
    assert(strstr(srv.requests[3], "Ghost%20of%20Sparta%20%28Europe%2C%20Australia%29"));
    lb_finish(&srv);
    assert(!ASK(false) && cached);
    assert(ASK(true) && cached);
    lb_start(&srv, replies, 4);
    assert(FETCH() == NK_COVER_ART_UNCHANGED && srv.attempts == 4);
    lb_finish(&srv);
    assert(read_whole_file(path, got, sizeof(got), &size));
    assert_cover_draws(got, size);
    char record[NK_MAX_PATH + 8];
    snprintf(record, sizeof record, "%s.retry", path);
    assert(nk_remove_utf8(record) == 0);
    assert(ASK(false) && cached && options.preferred_only);
    lb_start(&srv, NULL, 0);
    assert(FETCH() == NK_COVER_ART_NOT_FOUND && srv.attempts == 1);
    lb_finish(&srv);
    options.now += 7 * day - 1;
    assert(!ASK(false) && cached);
    options.now++;
    assert(ASK(false) && cached);
    lb_start(&srv, NULL, 0);
    assert(FETCH() == NK_COVER_ART_NOT_FOUND && srv.attempts == 1);
    assert(strstr(srv.requests[0], "%28USA%29"));
    lb_finish(&srv);
    assert(!ASK(false) && cached);
    options.now += 7 * day;
    assert(ASK(false) && cached);
    lb_start(&srv, errors, 1);
    assert(FETCH() == NK_COVER_ART_UNREACHABLE && srv.attempts == 1);
    lb_finish(&srv);
    assert(ASK(false) && cached);
    assert(read_whole_file(path, got, sizeof(got), &size));
    assert(size == sizeof(png) && !memcmp(got, png, size));

    /* Distinguish the preferred PNG by a text chunk before IEND. */
    static unsigned char own[ROUTE_PNG_SIZE + 16];
    memcpy(own, png, sizeof(png) - 12);
    assert(png_chunk(own + sizeof(png) - 12, "tEXt", (const unsigned char *)"R\0US", 4) == 16);
    memcpy(own + sizeof(own) - 12, png + sizeof(png) - 12, 12);
    const LbReply back = {200, NULL, "image/png", own, sizeof(own), -1};
    lb_start(&srv, &back, 1);
    assert(FETCH() == NK_COVER_ART_OK && srv.attempts == 1);
    assert(strstr(srv.requests[0], "%28USA%29"));
    lb_finish(&srv);
    assert(read_whole_file(path, got, sizeof(got), &size));
    assert(size == sizeof(own) && !memcmp(got, own, size));
    assert_cover_draws(got, size);
    options.now += 7 * day;
    assert(!ASK(false) && cached);
    /* Identical bytes under the preferred name also end the weekly check. */
    lb_start(&srv, replies, 4);
    assert(ASK(true) && FETCH() == NK_COVER_ART_OK);
    lb_finish(&srv);
    options.now += 7 * day;
    lb_start(&srv, replies + 3, 1);
    assert(ASK(false) && FETCH() == NK_COVER_ART_UNCHANGED);
    lb_finish(&srv);
    options.now += 7 * day;
    assert(!ASK(false) && cached);
    /* Only the picture that was downloaded, byte for byte, is ever replaced. One with its first
       byte changed, one cut off and another whole picture may each be the person's. The launcher's
       frame shows it and doesn't read it: it still asks for the weekly check, and the worker
       answers it without a request. A refresh keeps the picture too, and it comes back once the
       person deletes it. An empty file is no picture. */
    static unsigned char changed[ROUTE_PNG_SIZE];
    memcpy(changed, png, sizeof(png));
    changed[0] ^= 0x01u;
    const struct { const unsigned char *bytes; size_t size; } kept[] = {
        {changed, sizeof(changed)}, {png, 12u}, {own, sizeof(own)}};
    for (size_t i = 0; i < sizeof(kept) / sizeof(kept[0]); i++) {
        write_picture(path, kept[i].bytes, kept[i].size);
        assert(!ASK(false) && cached);              /* the preferred cover was found before */
        assert(nk_remove_utf8(record) == 0);
        assert(ASK(false) && cached && options.preferred_only);
        lb_start(&srv, NULL, 0);
        assert(FETCH() == NK_COVER_ART_OWN_PICTURE && srv.attempts == 0);
        lb_finish(&srv);
        assert(ASK(true) && cached);
        lb_start(&srv, replies + 3, 1);
        assert(FETCH() == NK_COVER_ART_OWN_PICTURE && srv.attempts == 1);
        lb_finish(&srv);
        assert(read_whole_file(path, got, sizeof(got), &size));
        assert(size == kept[i].size && !memcmp(got, kept[i].bytes, size));
        if (i % 2u) assert(nk_remove_utf8(path) == 0);
        else write_picture(path, "", 0u);
        assert(ASK(false) && !cached);
        lb_start(&srv, replies + 3, 1);
        assert(FETCH() == NK_COVER_ART_OK && srv.attempts == 1);
        lb_finish(&srv);
        assert(read_whole_file(path, got, sizeof(got), &size));
        assert(size == sizeof(png) && !memcmp(got, png, size));
    }
    remove_picture(path);
    nk_disc_dat_free(&dat);
#undef ASK
#undef FETCH
    printf("[COVER_ART_TEST] cover_retries: PASS\n");
}

static void test_route_over_loopback(void) {
    /* Redump's PSP list uses the first parentheses for region. Put the other
       regions first and keep the ROM hashes out of name order (#6220). */
#define ROUTE_ROW(suffix, category, digit, ids) \
    "<game name=\"Route Test &amp; Friends: The Sequel" suffix "\">" \
    "<serial>" ids "</serial>" \
    "<category>" category "</category><rom size=\"1\" crc=\"12345678\" " \
    "sha1=\"" digit "000000000000000000000000000000000000000\"/></game>"
    static const char kDatXml[] =
        "<?xml version=\"1.0\"?>\n<datafile>\n"
        "  <header><name>Synthetic Redump</name><version>1</version></header>\n"
        ROUTE_ROW(" 2 (USA)", "Games", "1", "TEST-00001")
        ROUTE_ROW(" (USA) (Demo)", "Games", "2", "")
        ROUTE_ROW(" (USA) (En)", "Video", "3", "")
        ROUTE_ROW(" (Japan)", "Games", "7", "TEST-00001, TEST-00002")
        ROUTE_ROW(" (Europe)", "Games", "6", "TEST-00003")
        ROUTE_ROW(" (Asia)", "Games", "5", "")
        ROUTE_ROW(" (USA) (v2)", "Games", "4", "ULUS-10001, ULUS-10000")
        "  <game name=\"Route Test &amp; Friends: The Sequel (USA)\">\n"
        "    <category>Games</category>\n"
        "    <serial>ULUS-10000</serial>\n"
        "    <rom name=\"route.iso\" size=\"2048\" crc=\"0badf00d\" "
        "sha1=\"abcdefabcdefabcdefabcdefabcdefabcdefabcd\"/>\n"
        "  </game>\n</datafile>\n";
#undef ROUTE_ROW
    static const char kSha1[] = "abcdefabcdefabcdefabcdefabcdefabcdefabcd";
    static const char kPath[] =
        "/Sony%20-%20PlayStation%20Portable/Named_Boxarts/Route%20Test%20_%20Friends_%20The%20Sequel%20%28USA%29.png";
    static const char kMirror[] = "https://" NK_COVER_ART_HOST "/mirror/route.png";
    static const char kStale[] = "the cover installed before this download";
    static const unsigned char kNotFoundPage[] = "<html><body>404 Not Found</body></html>";
    static unsigned char png[ROUTE_PNG_SIZE];
    static unsigned char got[ROUTE_PNG_SIZE + 16u];
    char data_root[NK_MAX_PATH];
    char cache_path[NK_MAX_PATH];
    char tmp_path[NK_MAX_PATH + 8];
    char expected_request[512];
    NkDiscDat dat;
    NkDiscExpandStatus dat_status;
    NkCoverArtSource source;
    LbServer srv;
    size_t size = 0u;
    const size_t png_size = route_png(png);

    assert(png_size == sizeof(png) && png_size > 2u * 16384u); /* several of the library's reads */
    assert(nk_disc_dat_parse(kDatXml, strlen(kDatXml), &dat, &dat_status));
    assert(nk_platform_resolve_path(NK_PATH_DATA, data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, kSha1, cache_path, sizeof(cache_path)));
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", cache_path);
    snprintf(expected_request, sizeof(expected_request),
             "GET %s HTTP/1.1\r\nHost: " NK_COVER_ART_HOST "\r\nUser-Agent: " NK_COVER_ART_USER_AGENT
             "\r\nConnection: close\r\n\r\n", kPath);

    /* A disc the list does not name asks for nothing, and so does no list at all. */
    {
        const LbReply none[1] = {{200, NULL, "image/png", png, png_size, -1}};
        lb_start(&srv, none, 1u);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS99999",
                                           "1111111111111111111111111111111111111111", "deadbeef",
                                           NULL, NULL, NULL, NULL, &source) == NK_COVER_ART_NO_MATCH);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, NULL, data_root, "ULUS10000", kSha1,
                                           "0badf00d", NULL, NULL, NULL, NULL,
                                           &source) == NK_COVER_ART_NO_MATCH);
        assert(srv.served == 0u);
        assert(!file_exists(cache_path));
        lb_finish(&srv);
    }

    /* #6219: <serial> in Redump's PSP list can name several rows and vice versa. */
    {
        const char *copy = "eeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeeee";
        const LbReply replies[] = {{404, NULL, NULL, NULL, 0u, -1},
                                   {200, NULL, "image/png", png, png_size, -1}};
        char path[NK_MAX_PATH];
        assert(nk_cover_art_cache_path(data_root, copy, path, sizeof(path)));
#define COPY_ART(id, sha, crc) nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, \
                            id, sha, crc, NULL, NULL, NULL, NULL, &source)
        lb_start(&srv, replies, 2);
        assert(COPY_ART("TEST00001", copy, "deadbeef") == NK_COVER_ART_NO_MATCH);
        assert(COPY_ART("", copy, "deadbeef") == NK_COVER_ART_NO_MATCH);
        assert(COPY_ART("TEST00003", copy, "0badf00d") == NK_COVER_ART_NO_MATCH);
        assert(COPY_ART("TEST00003", kSha1, "deadbeef") == NK_COVER_ART_NO_MATCH);
        assert(!srv.attempts);
        assert(COPY_ART("ulus10000", copy, "deadbeef") == NK_COVER_ART_OK);
        assert(srv.served == 2 && strstr(srv.requests[0], "%28USA%29%20%28v2%29.png "));
        assert(!strcmp(srv.requests[1], expected_request));
        assert(read_whole_file(path, got, sizeof(got), &size));
        assert(size == png_size && !memcmp(got, png, size) && !file_exists(cache_path));
        remove_picture(path);
        lb_finish(&srv);

        lb_start(&srv, replies + 1, 1);
        assert(COPY_ART("TEST00003", kSha1, "0badf00d") == NK_COVER_ART_OK);
        assert(srv.served == 1 && !strcmp(srv.requests[0], expected_request));
        remove_picture(cache_path);
        lb_finish(&srv);

        lb_start(&srv, NULL, 0);
        assert(COPY_ART("TEST00002", copy, "deadbeef") == NK_COVER_ART_NOT_FOUND);
        assert(srv.served == 4 && strstr(srv.requests[0], "%28Japan%29.png "));
        assert(strstr(srv.requests[1], "%28Europe%29.png "));
        bool cached;
        assert(!nk_cover_art_needs_download(data_root, copy, false, NULL, &cached) && !cached);
        assert(nk_cover_art_needs_download(data_root, copy, true, NULL, &cached) && !cached);
        lb_finish(&srv);
#undef COPY_ART
    }

    /* A good answer: the request names the host, the sanitized path and the player's client name
       and nothing else, the whole body arrives over several reads, and it is installed byte for
       byte as a picture the library page draws. A redirect within the host is followed, as the
       player's transport follows it, to the same result. */
    {
        const LbReply ok[1] = {{200, NULL, "image/png", png, png_size, -1}};
        const LbReply moved[2] = {{302, kMirror, "text/html", NULL, 0u, -1},
                                  {200, NULL, "image/png", png, png_size, -1}};
        lb_start(&srv, ok, 1u);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000", kSha1,
                                           "0BADF00D", NULL, NULL, NULL, NULL,
                                           &source) == NK_COVER_ART_OK);
        assert(source == NK_COVER_ART_SOURCE_LIBRETRO);
        assert(srv.served == 1u && strcmp(srv.requests[0], expected_request) == 0);
        assert(read_whole_file(cache_path, got, sizeof(got), &size));
        assert(size == png_size && memcmp(got, png, png_size) == 0);
        assert_cover_draws(got, size);
        assert(!file_exists(tmp_path));
        assert(srv.responses_closed == 1);
        lb_finish(&srv);
        assert(nk_remove_utf8(cache_path) == 0);

        lb_start(&srv, moved, 2u);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000", kSha1,
                                           "0badf00d", NULL, NULL, NULL, NULL,
                                           &source) == NK_COVER_ART_OK);
        assert(srv.served == 2u && strcmp(srv.requests[0], expected_request) == 0);
        assert(strcmp(srv.requests[1], "GET /mirror/route.png HTTP/1.1\r\nHost: " NK_COVER_ART_HOST
                                       "\r\nUser-Agent: " NK_COVER_ART_USER_AGENT
                                       "\r\nConnection: close\r\n\r\n") == 0);
        assert(read_whole_file(cache_path, got, sizeof(got), &size));
        assert(size == png_size && memcmp(got, png, png_size) == 0);
        assert(srv.responses_closed == 2);
        lb_finish(&srv);
        assert(nk_remove_utf8(cache_path) == 0);
    }

    /* A refresh follows the same names and still protects a personal picture. */
    {
        LbReply replies[] = {{404, NULL, NULL, NULL, 0u, -1},
                             {200, NULL, "image/png", png, png_size, -1}};
        lb_start(&srv, replies, 2u);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000",
                                           kSha1, "0badf00d", NULL, cancel_after_request, &srv,
                                           NULL, &source) == NK_COVER_ART_CANCELLED);
        assert(srv.attempts == 1 && !file_exists(cache_path));
        lb_finish(&srv);
        const NkCoverArtStatus expected[] = {
            NK_COVER_ART_OK, NK_COVER_ART_UNCHANGED, NK_COVER_ART_OWN_PICTURE};
        for (size_t i = 0; i < 3; i++) {
            if (i == 2) {
                replies[0].status = 410;
                assert(install_previous_cover(cache_path, (const unsigned char *)kStale, sizeof(kStale)));
            }
            lb_start(&srv, replies, 2u);
            assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000",
                                               kSha1, "0badf00d", NULL, NULL, NULL, NULL,
                                               &source) == expected[i]);
            assert(srv.served == 2 && strcmp(srv.requests[0], expected_request) == 0);
            assert(strstr(srv.requests[1], "%28USA%29%20%28v2%29.png "));
            assert(read_whole_file(cache_path, got, sizeof(got), &size));
            if (i == 2) assert(size == sizeof(kStale) && !memcmp(got, kStale, size));
            else assert(size == png_size && !memcmp(got, png, size));
            bool cached;
            assert(!nk_cover_art_needs_download(data_root, kSha1, false, NULL, &cached) && cached);
            assert(nk_cover_art_needs_download(data_root, kSha1, true, NULL, &cached) && cached);
            lb_finish(&srv);
        }
    }

    /* Each failure leaves the cover installed before it as it was, and no half-written file. */
    {
        static const char kLocation[] = "https://images.evil.example/stolen.png";
        const LbReply timeout[1] = {{0}};
        const LbReply truncated[1] = {{200, NULL, "image/png", png, 100u, (long)png_size}};
        const LbReply oversized[1] = {
            {200, NULL, "image/png", NULL, 0u, (long)NK_COVER_ART_MAX_BYTES + 1L}};
        const LbReply elsewhere[2] = {{302, kLocation, "text/plain", NULL, 0u, -1},
                                      {200, NULL, "image/png", png, png_size, -1}};
        const LbReply missing[1] = {{404, NULL, "text/html", kNotFoundPage,
                                     sizeof(kNotFoundPage) - 1u, -1}};
        const LbReply page_as_png[1] = {{200, NULL, "image/png", kNotFoundPage,
                                         sizeof(kNotFoundPage) - 1u, -1}};
        const LbReply png_as_page[1] = {{200, NULL, "text/html", png, png_size, -1}};
        struct {
            const char *name;
            const LbReply *replies;
            size_t count;
            bool listening;
            NkCoverArtStatus status;
            size_t requests;
        } cases[] = {
            {"host unreachable", truncated, 1u, false, NK_COVER_ART_UNREACHABLE, 0u},
            {"timeout", timeout, 1u, true, NK_COVER_ART_UNREACHABLE, 1u},
            {"answer cut short", truncated, 1u, true, NK_COVER_ART_UNREACHABLE, 1u},
            {"answer over the limit", oversized, 1u, true, NK_COVER_ART_TOO_LARGE, 1u},
            {"redirect to another host", elsewhere, 2u, true, NK_COVER_ART_REDIRECT_REFUSED, 1u},
            {"no such cover", missing, 1u, true, NK_COVER_ART_NOT_FOUND, 4u},
            {"a page labelled as a picture", page_as_png, 1u, true, NK_COVER_ART_INVALID_PNG, 1u},
            {"a picture labelled as a page", png_as_page, 1u, true, NK_COVER_ART_INVALID_PNG, 1u},
        };
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            NkCoverArtStatus status;
            assert(install_previous_cover(cache_path, (const unsigned char *)kStale,
                                          sizeof(kStale) - 1u));
            lb_start(&srv, cases[i].replies, cases[i].count);
            if (!cases[i].listening) lb_stop_listening(&srv);
            status = nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000",
                                                 kSha1, "0badf00d", NULL, NULL, NULL, NULL,
                                                 &source);
            if (status != cases[i].status || srv.served != cases[i].requests) {
                fprintf(stderr, "[COVER_ART_TEST] %s: status %s, %lu requests\n", cases[i].name,
                        nk_cover_art_status_name(status), (unsigned long)srv.served);
            }
            assert(status == cases[i].status);
            assert(srv.served == cases[i].requests);
            assert(srv.attempts == (cases[i].listening ? cases[i].requests : 1u));
            assert(source == NK_COVER_ART_SOURCE_NONE);
            assert(read_whole_file(cache_path, got, sizeof(got), &size));
            assert(size == sizeof(kStale) - 1u && memcmp(got, kStale, size) == 0);
            assert(!file_exists(tmp_path));
            if (cases[i].listening) {
                assert(strcmp(srv.requests[0], expected_request) == 0);
                assert((size_t)srv.responses_closed == (cases[i].replies == timeout ? 0 : cases[i].requests));
                if (status == NK_COVER_ART_NOT_FOUND) {
                    assert(strstr(srv.requests[1], "%28USA%29%20%28v2%29.png "));
                    assert(strstr(srv.requests[2], "%28Japan%29.png "));
                    assert(strstr(srv.requests[3], "%28Europe%29.png "));
                }
            }
            lb_finish(&srv);
        }
        /* The redirect to another host was not followed: as the player's own transport does, it
           came back naming that host, which the library refused, and no request went there. */
        lb_start(&srv, elsewhere, 2u);
        assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000", kSha1,
                                           "0badf00d", NULL, NULL, NULL, NULL,
                                           &source) == NK_COVER_ART_REDIRECT_REFUSED);
        assert(srv.served == 1u && srv.requests[1][0] == '\0' && srv.responses_closed == 1);
        lb_finish(&srv);

        /* A picture with no Content-Type still has to decode. */
        assert(nk_remove_utf8(cache_path) == 0);
        {
            const LbReply unlabelled[1] = {{200, NULL, NULL, png, png_size, -1}};
            lb_start(&srv, unlabelled, 1u);
            assert(nk_cover_art_fetch_for_disc(lb_open, &srv, &dat, data_root, "ULUS10000", kSha1,
                                               "0badf00d", NULL, NULL, NULL, NULL,
                                               &source) == NK_COVER_ART_OK);
            assert(srv.served == 1u);
            assert(read_whole_file(cache_path, got, sizeof(got), &size));
            assert(size == png_size && memcmp(got, png, png_size) == 0);
            assert_cover_draws(got, size);
            lb_finish(&srv);
        }
        assert(nk_remove_utf8(cache_path) == 0);
    }
    nk_disc_dat_free(&dat);
    printf("[COVER_ART_TEST] route_over_loopback: PASS\n");
}

/* ---- Steam artwork from SteamGridDB (src/player/steam_art.c, #2810) -------------------------
   The answers below are written for these tests, in the shape SteamGridDB's own open-source
   client reads (success, data[], id, name, url, width, height, author.name). */
#define ART_KEY "a-synthetic-key-for-this-test"
#define ART_API "https://www.steamgriddb.com/api/v2/"
#define ART_SEARCH ART_API "search/autocomplete/Synthetic%20Game%3A%20100%25"
#define ART_LIST ART_API "grids/game/77?mimes=image/png&types=static&nsfw=false&humor=false" \
                         "&dimensions=600x900"
#define ART_PICTURE "https://cdn2.steamgriddb.com/grid/one.png"

typedef struct {
    int status;                    /* 0: no answer */
    const void *body;
    size_t size;
    int64_t declared;              /* -1: the size, -2: none sent */
    const char *final_url;         /* NULL: the address asked for */
    const char *refused;
    bool fail_read;
} ArtAnswer;

typedef struct {
    ArtAnswer answer;
    size_t requests;
    char url[NK_STEAM_ART_URL_MAX];
    char host[64];
    size_t at;
    int opens;
    int closes;
    bool cancel_on_read;
    bool cancelled;
} ArtNet;

static bool art_read(void *context, unsigned char *buffer, size_t capacity, size_t *got) {
    ArtNet *net = (ArtNet *)context;
    const size_t left = net->answer.size - net->at;
    if (net->cancel_on_read) net->cancelled = true;
    if (net->answer.fail_read) return false;
    *got = left < capacity ? left : capacity;
    if (*got) memcpy(buffer, (const unsigned char *)net->answer.body + net->at, *got);
    net->at += *got;
    return true;
}

static void art_close(void *context) {
    ((ArtNet *)context)->closes++;
}

/* Every request of every test below passes here: only the two hosts are asked, over https, the
   key goes with a request to the API host and with no other, and never in an address. */
static bool art_get(void *context, const char *url, const char *allowed_host, const char *key,
                    PackageHttpResponse *response) {
    ArtNet *net = (ArtNet *)context;
    net->requests++;
    assert(strstr(url, ART_KEY) == NULL);
    if (strcmp(allowed_host, "www.steamgriddb.com") == 0) {
        assert(strncmp(url, ART_API, sizeof(ART_API) - 1u) == 0);
        assert(key != NULL && strcmp(key, ART_KEY) == 0);
    } else {
        assert(strcmp(allowed_host, "cdn2.steamgriddb.com") == 0);
        assert(strncmp(url, "https://cdn2.steamgriddb.com/", 29u) == 0);
        assert(key == NULL);
    }
    snprintf(net->url, sizeof(net->url), "%s", url);
    snprintf(net->host, sizeof(net->host), "%s", allowed_host);
    response->refused = net->answer.refused;
    if (net->answer.status == 0) return false;
    net->at = 0u;
    net->opens++;
    response->http_status = net->answer.status;
    response->final_url = net->answer.final_url ? net->answer.final_url : net->url;
    response->has_content_length = net->answer.declared != -2;
    response->content_length = net->answer.declared >= 0 ? (uint64_t)net->answer.declared
                                                         : (uint64_t)net->answer.size;
    response->context = net;
    response->read = art_read;
    response->close = art_close;
    return true;
}

static bool art_cancelled(void *context) {
    return ((ArtNet *)context)->cancelled;
}

static void art_answer(ArtNet *net, int status, const void *body, size_t size) {
    memset(net, 0, sizeof(*net));
    net->answer.status = status;
    net->answer.body = body;
    net->answer.size = size;
    net->answer.declared = -1;
}

/* Runs what the page wants, as the player's worker does, and says what the page then shows. */
static NkSteamArtStatus art_step(NkSteamArtPage *page, ArtNet *net) {
    NkSteamArtTask task;
    if (nk_steam_art_page_take(page, true, ART_KEY, &task)) {
        assert(nk_steam_art_page_waiting(page));
        nk_steam_art_task_run(&task, art_get, net, art_cancelled, net);
        for (size_t i = 0u; i < sizeof(task.key); i++) assert(task.key[i] == '\0');
        assert(net->opens == net->closes);
        nk_steam_art_page_finish(page, &task);
        assert(task.png == NULL && task.preview.rgba_pm == NULL);
    }
    nk_steam_art_page_tidy(page);
    return page->status;
}

static const char k_art_games[] =
    "{\"success\":true,\"data\":[{\"id\":77,\"name\":\"Synthetic Game\",\"release_date\":1167609600,"
    "\"types\":[\"steam\"],\"verified\":true},{\"id\":\"78\",\"name\":\"No number\"},"
    "{\"id\":79,\"name\":\"Second\\nLine\"}]}";
static const char k_art_list[] =
    "{\"success\":true,\"data\":["
    "{\"id\":1,\"width\":600,\"height\":900,\"url\":\"" ART_PICTURE "\",\"mime\":\"image/png\","
    "\"thumb\":\"https://cdn2.steamgriddb.com/thumb/one.jpg\",\"author\":{\"name\":\"Someone\"}},"
    "{\"id\":2,\"width\":600,\"height\":900,\"url\":\"https://example.com/two.png\"},"
    "{\"id\":3,\"width\":600,\"height\":900,\"url\":\"http://cdn2.steamgriddb.com/three.png\"},"
    "{\"id\":4,\"width\":600,\"height\":900,\"url\":\"https://cdn2.steamgriddb.com.example.com/4.png\"},"
    "{\"id\":5,\"width\":600,\"height\":900,\"url\":\"https://cdn2.steamgriddb.com/5.png\",\"nsfw\":true},"
    "{\"id\":6,\"width\":600,\"height\":900,\"url\":\"https://cdn2.steamgriddb.com/6.png\",\"humor\":true},"
    "{\"id\":7,\"width\":600,\"height\":900,\"url\":\"https://cdn2.steamgriddb.com/7.webp\","
    "\"mime\":\"image/webp\"},"
    "{\"id\":8,\"width\":0,\"height\":900,\"url\":\"https://cdn2.steamgriddb.com/8.png\"}]}";

/* A page brought to the pictures of its game. */
static void art_page_at_pictures(NkSteamArtPage *page, ArtNet *net) {
    memset(page, 0, sizeof(*page));
    nk_steam_art_page_open(page, "Synthetic Game: 100%", "TEST00001");
    nk_steam_art_page_search(page);
    art_answer(net, 200, k_art_games, sizeof(k_art_games) - 1u);
    assert(art_step(page, net) == NK_STEAM_ART_OK && page->stage == NK_STEAM_ART_STAGE_GAMES);
    nk_steam_art_page_pick_game(page, 0u);
    art_answer(net, 200, k_art_list, sizeof(k_art_list) - 1u);
    assert(art_step(page, net) == NK_STEAM_ART_OK && page->stage == NK_STEAM_ART_STAGE_PICTURES);
}

static void test_steam_art_consent_and_key(void) {
    static const char *const kBadKeys[] = {NULL, "", "with space", "line\r\nCookie: a", "caf\xC3\xA9"};
    NkSteamArtPage page;
    NkSteamArtTask task;
    ArtNet net;
    char long_key[NK_STEAM_ART_KEY_MAX + 2u];
    memset(&page, 0, sizeof(page));
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    /* Opening the page asks for nothing: there is nothing to take before a press. */
    nk_steam_art_page_open(&page, "Synthetic Game: 100%", "TEST00001");
    assert(!nk_steam_art_page_take(&page, true, ART_KEY, &task));
    /* Not turned on: Search sends nothing, and the page says what is missing. */
    nk_steam_art_page_search(&page);
    assert(!nk_steam_art_page_take(&page, false, ART_KEY, &task));
    assert(page.status == NK_STEAM_ART_OFF && !nk_steam_art_page_waiting(&page));
    /* On, but with no key one header can carry. */
    for (size_t i = 0u; i < sizeof(kBadKeys) / sizeof(kBadKeys[0]); i++) {
        nk_steam_art_page_search(&page);
        assert(!nk_steam_art_page_take(&page, true, kBadKeys[i], &task));
        assert(page.status == NK_STEAM_ART_NO_KEY);
    }
    memset(long_key, 'k', sizeof(long_key) - 1u);
    long_key[sizeof(long_key) - 1u] = '\0';
    assert(!nk_steam_art_key_ok(long_key));
    long_key[NK_STEAM_ART_KEY_MAX] = '\0';
    assert(nk_steam_art_key_ok(long_key));
    /* A task without a key sends nothing either, whoever made it. */
    memset(&task, 0, sizeof(task));
    task.work = NK_STEAM_ART_WORK_SEARCH;
    snprintf(task.url, sizeof(task.url), "%s", ART_SEARCH);
    nk_steam_art_task_run(&task, art_get, &net, NULL, NULL);
    assert(task.status == NK_STEAM_ART_NO_KEY && net.requests == 0u);
    /* The native transport is asked for no other pairing of key and host. */
    {
        PackageHttpResponse response;
        assert(!nk_steam_art_native_get(NULL, ART_PICTURE, NK_STEAM_ART_IMAGE_HOST, ART_KEY,
                                        &response));
        assert(!nk_steam_art_native_get(NULL, ART_PICTURE, NK_STEAM_ART_API_HOST, ART_KEY,
                                        &response));
        assert(!nk_steam_art_native_get(NULL, ART_SEARCH, NK_STEAM_ART_API_HOST, NULL, &response));
        assert(!nk_steam_art_native_get(NULL, "https://example.com/", "example.com", ART_KEY,
                                        &response));
    }
    printf("[COVER_ART_TEST] steam_art_consent_and_key: PASS\n");
}

static void test_steam_art_requests(void) {
    static unsigned char png[ROUTE_PNG_SIZE];
    const size_t png_size = route_png(png);
    NkSteamArtPage page;
    ArtNet net;
    char url[NK_STEAM_ART_URL_MAX];
    /* What is sent is the text shown, whole and encoded; blank or path-like text is not sent. */
    assert(nk_steam_art_search_url("Synthetic Game: 100%", url, sizeof(url)));
    assert(strcmp(url, ART_SEARCH) == 0);
    assert(nk_steam_art_search_url("a/../b?c#d", url, sizeof(url)));
    assert(strcmp(url, ART_API "search/autocomplete/a%2F..%2Fb%3Fc%23d") == 0);
    assert(!nk_steam_art_search_url("  ", url, sizeof(url)) && url[0] == '\0');
    assert(!nk_steam_art_search_url("..", url, sizeof(url)));
    assert(!nk_steam_art_search_url("a\nb", url, sizeof(url)));
    assert(!nk_steam_art_search_url("a\xFF", url, sizeof(url)));
    assert(!nk_steam_art_search_url("Synthetic", url, 50u));
    /* Each kind asks for still PNGs, never adult or joke pictures. */
    {
        static const struct { NkSteamGridSlot slot; const char *path; } kinds[] = {
            {NK_STEAM_GRID_SLOT_PORTRAIT, "grids/game/77?"}, {NK_STEAM_GRID_SLOT_WIDE, "grids/game/77?"},
            {NK_STEAM_GRID_SLOT_HERO, "heroes/game/77?"}, {NK_STEAM_GRID_SLOT_LOGO, "logos/game/77?"},
            {NK_STEAM_GRID_SLOT_ICON, "icons/game/77?"}
        };
        for (size_t i = 0u; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
            assert(nk_steam_art_list_url(kinds[i].slot, 77u, url, sizeof(url)));
            assert(strncmp(url + sizeof(ART_API) - 1u, kinds[i].path, strlen(kinds[i].path)) == 0);
            assert(strstr(url, "mimes=image/png") && strstr(url, "types=static") &&
                   strstr(url, "nsfw=false") && strstr(url, "humor=false"));
        }
        assert(!nk_steam_art_list_url(NK_STEAM_GRID_SLOT_WIDE, 0u, url, sizeof(url)));
        assert(!nk_steam_art_list_url((NkSteamGridSlot)99, 77u, url, sizeof(url)));
    }
    /* The whole way: one request for each press, and only the picked picture is loaded. */
    art_page_at_pictures(&page, &net);
    assert(net.requests == 1u && strcmp(net.url, ART_LIST) == 0);
    assert(page.game_count == 2u && page.games[0].id == 77u && page.games[0].year == 2007);
    assert(strcmp(page.games[1].name, "Second Line") == 0 && page.games[1].year == 0);
    /* Another host, http, a look-alike host, adult, joke, not a PNG and no size: not listed. */
    assert(page.picture_count == 1u && strcmp(page.pictures[0].url, ART_PICTURE) == 0);
    assert(strcmp(page.pictures[0].author, "Someone") == 0 && page.png == NULL);
    art_answer(&net, 200, png, png_size);
    assert(art_step(&page, &net) == NK_STEAM_ART_OK && net.requests == 0u);
    nk_steam_art_page_pick_picture(&page, 0u);
    assert(art_step(&page, &net) == NK_STEAM_ART_OK);
    assert(net.requests == 1u && strcmp(net.url, ART_PICTURE) == 0);
    assert(strcmp(net.host, NK_STEAM_ART_IMAGE_HOST) == 0);
    assert(page.stage == NK_STEAM_ART_STAGE_PICTURE && page.png_size == png_size &&
           memcmp(page.png, png, png_size) == 0);
    assert(page.png_width == ROUTE_PNG_W && page.png_height == ROUTE_PNG_H);
    assert(page.preview.rgba_pm != NULL && page.preview.width <= NK_STEAM_ART_PREVIEW_SIDE);
    /* Back lets go of it, but only between frames. */
    assert(nk_steam_art_page_back(&page) && page.stage == NK_STEAM_ART_STAGE_PICTURES);
    assert(page.png != NULL);
    nk_steam_art_page_tidy(&page);
    assert(page.png == NULL && page.preview.rgba_pm == NULL);
    assert(nk_steam_art_page_back(&page) && nk_steam_art_page_back(&page));
    assert(page.stage == NK_STEAM_ART_STAGE_ASK && !nk_steam_art_page_back(&page));
    /* The disc ID instead of the title. */
    nk_steam_art_page_set_text(&page, page.disc_id);
    nk_steam_art_page_search(&page);
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    assert(art_step(&page, &net) == NK_STEAM_ART_OK);
    assert(strcmp(net.url, ART_API "search/autocomplete/TEST00001") == 0);
    nk_steam_art_page_close(&page);
    nk_steam_art_page_tidy(&page);
    printf("[COVER_ART_TEST] steam_art_requests: PASS\n");
}

static void test_steam_art_errors(void) {
    static const struct {
        int http;
        NkSteamArtStatus search;
        NkSteamArtStatus picture;
    } kCodes[] = {
        {0, NK_STEAM_ART_NOT_REACHED, NK_STEAM_ART_NOT_REACHED},
        {301, NK_STEAM_ART_OTHER_HOST, NK_STEAM_ART_OTHER_HOST},
        {302, NK_STEAM_ART_OTHER_HOST, NK_STEAM_ART_OTHER_HOST},
        {400, NK_STEAM_ART_SERVICE_ERROR, NK_STEAM_ART_SERVICE_ERROR},
        {401, NK_STEAM_ART_KEY_REFUSED, NK_STEAM_ART_KEY_REFUSED},
        {403, NK_STEAM_ART_REFUSED, NK_STEAM_ART_REFUSED},
        {404, NK_STEAM_ART_NOTHING_FOUND, NK_STEAM_ART_PICTURE_GONE},
        {429, NK_STEAM_ART_TOO_MANY, NK_STEAM_ART_TOO_MANY},
        {500, NK_STEAM_ART_SERVICE_ERROR, NK_STEAM_ART_SERVICE_ERROR}
    };
    static const struct { const char *body; NkSteamArtStatus status; } kBodies[] = {
        {"", NK_STEAM_ART_BAD_ANSWER},
        {"<html>login</html>", NK_STEAM_ART_BAD_ANSWER},
        {"{\"success\":true,\"data\":[", NK_STEAM_ART_BAD_ANSWER},
        {"[]", NK_STEAM_ART_BAD_ANSWER},
        {"{\"success\":false,\"errors\":[\"no\"]}", NK_STEAM_ART_BAD_ANSWER},
        {"{\"success\":true,\"data\":{}}", NK_STEAM_ART_BAD_ANSWER},
        {"{\"success\":true,\"data\":[]}", NK_STEAM_ART_NOTHING_FOUND},
        {"{\"success\":true,\"data\":[null,7,{\"id\":-1,\"name\":\"x\"},{\"id\":5}]}",
         NK_STEAM_ART_NOTHING_FOUND}
    };
    static const char kElsewhere[] = "{\"success\":true,\"data\":[{\"id\":1,\"width\":600,"
                                     "\"height\":900,\"url\":\"https://example.com/1.png\"}]}";
    NkSteamArtPage page;
    ArtNet net;
    /* Every status has a sentence of its own, and no two are the same. */
    for (int a = NK_STEAM_ART_OFF; a < NK_STEAM_ART_CANCELLED; a++) {
        const char *text = nk_steam_art_status_text((NkSteamArtStatus)a);
        assert(text[0] != '\0' && strcmp(nk_steam_art_status_name((NkSteamArtStatus)a), "UNKNOWN"));
        for (int b = NK_STEAM_ART_OFF; b < a; b++) {
            assert(strcmp(text, nk_steam_art_status_text((NkSteamArtStatus)b)) != 0);
        }
    }
    for (size_t i = 0u; i < sizeof(kCodes) / sizeof(kCodes[0]); i++) {
        art_page_at_pictures(&page, &net);
        nk_steam_art_page_pick_picture(&page, 0u);
        art_answer(&net, kCodes[i].http, "no", 2u);
        assert(art_step(&page, &net) == kCodes[i].picture && net.requests == 1u);
        assert(page.stage == NK_STEAM_ART_STAGE_PICTURES && page.png == NULL);
        nk_steam_art_page_open(&page, "Synthetic Game", "TEST00001");
        nk_steam_art_page_search(&page);
        art_answer(&net, kCodes[i].http, "no", 2u);
        assert(art_step(&page, &net) == kCodes[i].search && net.requests == 1u);
        assert(page.stage == NK_STEAM_ART_STAGE_ASK);
    }
    for (size_t i = 0u; i < sizeof(kBodies) / sizeof(kBodies[0]); i++) {
        nk_steam_art_page_search(&page);
        art_answer(&net, 200, kBodies[i].body, strlen(kBodies[i].body));
        assert(art_step(&page, &net) == kBodies[i].status);
    }
    /* A transport that followed a redirect anyway, one with no client, an answer over the cap
       by its own word or by its bytes, and one that ends early. */
    nk_steam_art_page_search(&page);
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    net.answer.final_url = "https://example.com/api/v2/search/autocomplete/x";
    assert(art_step(&page, &net) == NK_STEAM_ART_OTHER_HOST && net.at == 0u);
    nk_steam_art_page_search(&page);
    art_answer(&net, 0, NULL, 0u);
    net.answer.refused = PACKAGE_HTTP_REFUSED_NO_CLIENT;
    assert(art_step(&page, &net) == NK_STEAM_ART_NO_CLIENT);
    nk_steam_art_page_search(&page);
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    net.answer.declared = (int64_t)NK_STEAM_ART_JSON_MAX_BYTES + 1;
    assert(art_step(&page, &net) == NK_STEAM_ART_TOO_LARGE && net.at == 0u);
    {
        char *big = (char *)calloc(1u, NK_STEAM_ART_JSON_MAX_BYTES + 1u);
        assert(big != NULL);
        nk_steam_art_page_search(&page);
        art_answer(&net, 200, big, NK_STEAM_ART_JSON_MAX_BYTES + 1u);
        net.answer.declared = -2;
        assert(art_step(&page, &net) == NK_STEAM_ART_TOO_LARGE);
        free(big);
    }
    nk_steam_art_page_search(&page);
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    net.answer.declared = (int64_t)sizeof(k_art_games) + 40;
    assert(art_step(&page, &net) == NK_STEAM_ART_CUT_SHORT);
    /* A list whose every address is on another host asks that host for nothing. */
    nk_steam_art_page_search(&page);
    art_answer(&net, 200, k_art_games, sizeof(k_art_games) - 1u);
    assert(art_step(&page, &net) == NK_STEAM_ART_OK);
    nk_steam_art_page_pick_game(&page, 0u);
    art_answer(&net, 200, kElsewhere, sizeof(kElsewhere) - 1u);
    assert(art_step(&page, &net) == NK_STEAM_ART_OTHER_HOST && net.requests == 1u);
    nk_steam_art_page_close(&page);
    nk_steam_art_page_tidy(&page);
    printf("[COVER_ART_TEST] steam_art_errors: PASS\n");
}

static void test_steam_art_bad_pictures(void) {
    static const unsigned char kJpeg[] = {0xFFu, 0xD8u, 0xFFu, 0xE0u, 0u, 16u, 'J', 'F', 'I', 'F'};
    static unsigned char png[ROUTE_PNG_SIZE + 4u];
    static unsigned char bad[ROUTE_PNG_SIZE];
    const size_t size = route_png(png);
    NkSteamArtPage page;
    ArtNet net;
    const struct {
        const void *body;
        size_t size;
        NkSteamArtStatus status;
    } pictures[] = {
        {kJpeg, sizeof(kJpeg), NK_STEAM_ART_NOT_PNG},
        {"<html>", 6u, NK_STEAM_ART_NOT_PNG},
        {png, size - 12u, NK_STEAM_ART_CUT_SHORT},      /* no IEND */
        {png, 200u, NK_STEAM_ART_CUT_SHORT},
        {png, size + 4u, NK_STEAM_ART_CUT_SHORT},       /* bytes after it */
        {bad, size, NK_STEAM_ART_CUT_SHORT}             /* whole chunks, broken pixels */
    };
    memcpy(bad, png, size);
    bad[8u + 25u + 8u] = 0u;   /* the zlib header, right after IDAT's length and type */
    for (size_t i = 0u; i < sizeof(pictures) / sizeof(pictures[0]); i++) {
        art_page_at_pictures(&page, &net);
        nk_steam_art_page_pick_picture(&page, 0u);
        art_answer(&net, 200, pictures[i].body, pictures[i].size);
        assert(art_step(&page, &net) == pictures[i].status);
        assert(page.png == NULL && page.preview.rgba_pm == NULL &&
               page.stage == NK_STEAM_ART_STAGE_PICTURES);
    }
    /* Too many pixels, by its header alone: 4096 x 4096 is within the side cap and over the
       pixel cap, and 4097 is over the side cap. Nothing is decoded. */
    memcpy(bad, png, size);
    put_be32(bad + 16, 4096u);
    put_be32(bad + 20, 4096u);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, bad, size);
    assert(art_step(&page, &net) == NK_STEAM_ART_TOO_LARGE);
    put_be32(bad + 16, 4097u);
    put_be32(bad + 20, 1u);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, bad, size);
    assert(art_step(&page, &net) == NK_STEAM_ART_TOO_LARGE);
    /* Too many bytes, by its own word, and fewer than it said. */
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    net.answer.declared = (int64_t)NK_STEAM_GRID_PICTURE_MAX_BYTES + 1;
    assert(art_step(&page, &net) == NK_STEAM_ART_TOO_LARGE && net.at == 0u);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    net.answer.declared = (int64_t)size + 1;
    assert(art_step(&page, &net) == NK_STEAM_ART_CUT_SHORT);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    net.answer.fail_read = true;
    assert(art_step(&page, &net) == NK_STEAM_ART_CUT_SHORT && page.png == NULL);
    nk_steam_art_page_close(&page);
    nk_steam_art_page_tidy(&page);
    printf("[COVER_ART_TEST] steam_art_bad_pictures: PASS\n");
}

static void test_steam_art_cancel(void) {
    static unsigned char png[ROUTE_PNG_SIZE];
    const size_t size = route_png(png);
    NkSteamArtPage page;
    NkSteamArtTask task;
    ArtNet net;
    /* Cancelled before it starts: no request. While it reads: nothing is kept. */
    art_page_at_pictures(&page, &net);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    net.cancelled = true;
    assert(art_step(&page, &net) == NK_STEAM_ART_CANCELLED && net.requests == 0u);
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    net.cancel_on_read = true;
    assert(art_step(&page, &net) == NK_STEAM_ART_CANCELLED && page.png == NULL);
    /* Cancel on the page while the request is out: a second press waits, and the late answer
       of the first is dropped though it arrived whole. */
    nk_steam_art_page_pick_picture(&page, 0u);
    art_answer(&net, 200, png, size);
    assert(nk_steam_art_page_take(&page, true, ART_KEY, &task));
    nk_steam_art_page_pick_picture(&page, 0u);
    assert(page.wanted == NK_STEAM_ART_WORK_NONE);   /* busy: the press is not taken */
    assert(nk_steam_art_page_back(&page) && page.cancel);
    assert(!nk_steam_art_page_waiting(&page) && page.stage == NK_STEAM_ART_STAGE_PICTURES);
    nk_steam_art_page_pick_picture(&page, 0u);
    assert(page.wanted == NK_STEAM_ART_WORK_PICTURE);
    {
        NkSteamArtTask second;
        assert(!nk_steam_art_page_take(&page, true, ART_KEY, &second));
        nk_steam_art_task_run(&task, art_get, &net, NULL, NULL);
        assert(task.status == NK_STEAM_ART_OK && task.png != NULL);
        nk_steam_art_page_finish(&page, &task);
        assert(page.png == NULL && page.stage == NK_STEAM_ART_STAGE_PICTURES);
        assert(nk_steam_art_page_take(&page, true, ART_KEY, &second));
        nk_steam_art_page_close(&page);   /* the page goes while it is out */
        nk_steam_art_task_run(&second, art_get, &net, NULL, NULL);
        nk_steam_art_page_finish(&page, &second);
        assert(page.png == NULL && page.busy == NK_STEAM_ART_WORK_NONE);
    }
    printf("[COVER_ART_TEST] steam_art_cancel: PASS\n");
}

/* The loopback server's side of nk_steam_art_native_get: one GET, no redirect followed, the key
   as the one header it goes in. */
static bool lb_steam_art_get(void *context, const char *url, const char *allowed_host,
                             const char *key, PackageHttpResponse *response) {
    LbServer *srv = (LbServer *)context;
    const PackageHttpOptions options = {NK_STEAM_ART_USER_AGENT, NULL};
    srv->bearer = key;
    return package_http_open_once(lb_get_once, context, &options, url, allowed_host, response);
}

static void test_steam_art_over_loopback(void) {
    static unsigned char png[ROUTE_PNG_SIZE];
    const LbReply replies[] = {
        {200, NULL, "application/json", (const unsigned char *)k_art_games, sizeof(k_art_games) - 1u, -1},
        {200, NULL, "application/json", (const unsigned char *)k_art_list, sizeof(k_art_list) - 1u, -1},
        {302, "https://example.com/one.png", NULL, (const unsigned char *)"", 0u, -1},
        {200, NULL, "image/png", png, sizeof(png), -1},
        {429, NULL, "application/json", (const unsigned char *)"{}", 2u, -1}
    };
    static LbServer srv;
    NkSteamArtPage page;
    NkSteamArtTask task;
    assert(route_png(png) == sizeof(png));
    memset(&page, 0, sizeof(page));
    lb_start(&srv, replies, sizeof(replies) / sizeof(replies[0]));
    nk_steam_art_page_open(&page, "Synthetic Game: 100%", "TEST00001");
    for (size_t step = 0u; step < 5u; step++) {
        static const NkSteamArtStatus kExpected[] = {NK_STEAM_ART_OK, NK_STEAM_ART_OK,
                                                     NK_STEAM_ART_OTHER_HOST, NK_STEAM_ART_OK,
                                                     NK_STEAM_ART_TOO_MANY};
        if (step == 0u) nk_steam_art_page_search(&page);
        else if (step == 1u) nk_steam_art_page_pick_game(&page, 0u);
        else if (step < 4u) nk_steam_art_page_pick_picture(&page, 0u);
        else {
            nk_steam_art_page_open(&page, "Again", "TEST00001");
            nk_steam_art_page_search(&page);
        }
        assert(nk_steam_art_page_take(&page, true, ART_KEY, &task));
        nk_steam_art_task_run(&task, lb_steam_art_get, &srv, NULL, NULL);
        nk_steam_art_page_finish(&page, &task);
        assert(page.status == kExpected[step] && srv.served == step + 1u);
        if (step == 3u) assert(page.png_size == sizeof(png) && !memcmp(page.png, png, sizeof(png)));
    }
    /* What went over the wire: the key to the API host only, and the redirect not followed. */
    for (size_t i = 0u; i < srv.served; i++) {
        const bool api = strstr(srv.requests[i], "Host: www.steamgriddb.com\r\n") != NULL;
        assert(api == (i != 2u && i != 3u));
        assert(api || strstr(srv.requests[i], "Host: cdn2.steamgriddb.com\r\n") != NULL);
        assert((strstr(srv.requests[i], "Authorization: Bearer " ART_KEY "\r\n") != NULL) == api);
        assert((strstr(srv.requests[i], ART_KEY) != NULL) == api);
        assert(strstr(srv.requests[i], "User-Agent: NakagawaRecomp/SteamArtwork\r\n") != NULL);
    }
    assert(strstr(srv.requests[0],
                  "GET /api/v2/search/autocomplete/Synthetic%20Game%3A%20100%25 HTTP/1.1\r\n") ==
           srv.requests[0]);
    nk_steam_art_page_close(&page);
    nk_steam_art_page_tidy(&page);
    lb_finish(&srv);
    printf("[COVER_ART_TEST] steam_art_over_loopback: PASS\n");
}

#if defined(__linux__) && !defined(__ANDROID__)
/* The server's side of the stalled connection: takes it, reads nothing and answers nothing, then
   cancels the request as the UI thread does, the flag first. */
typedef struct {
    LbServer srv;
    PackageHttpCancel *http_cancel;
    pthread_mutex_t mutex;
    bool cancelled;
    struct timespec cancelled_at;
} StalledServer;

static bool stalled_is_cancelled(void *context) {
    StalledServer *stalled = (StalledServer *)context;
    pthread_mutex_lock(&stalled->mutex);
    bool cancelled = stalled->cancelled;
    pthread_mutex_unlock(&stalled->mutex);
    return cancelled;
}

static void *stalled_accept_then_cancel(void *context) {
    StalledServer *stalled = (StalledServer *)context;
    stalled->srv.conn = accept(stalled->srv.listener, NULL, NULL);
    LB_REQUIRE(stalled->srv.conn != LB_INVALID);
    clock_gettime(CLOCK_MONOTONIC, &stalled->cancelled_at);
    pthread_mutex_lock(&stalled->mutex);
    stalled->cancelled = true;
    pthread_mutex_unlock(&stalled->mutex);
    package_http_cancel(stalled->http_cancel);
    return NULL;
}
#endif

/* #5665: a cover whose server takes the connection and never answers held the player's close until
   the transport gave up. This is the player's own transport, the system's libcurl: it takes HTTPS
   to a named host only, so the loopback server stands where https_proxy points and nothing leaves
   the machine. 5 seconds is generous for a busy PC and far below the 15 the connection may take. */
static void test_cancel_ends_a_stalled_native_request(void) {
#if defined(__linux__) && !defined(__ANDROID__)
    StalledServer stalled;
    PackageHttpOptions options = {NK_COVER_ART_USER_AGENT, NULL};
    char data_root[NK_MAX_PATH];
    char dest[NK_MAX_PATH];
    char proxy[64];
    struct timespec ended;
    pthread_t server;
    if (!package_http_curl_system()) {
        printf("[COVER_ART_TEST] cancel_ends_a_stalled_native_request: SKIP (no system libcurl)\n");
        return;
    }
    memset(&stalled, 0, sizeof(stalled));
    assert(pthread_mutex_init(&stalled.mutex, NULL) == 0);
    options.cancel = stalled.http_cancel = package_http_cancel_create();
    assert(options.cancel);
    assert(nk_platform_get_app_data_dir(data_root, sizeof(data_root)));
    assert(nk_cover_art_cache_path(data_root, "5555555555555555555555555555555555555555", dest,
                                   sizeof(dest)));
    lb_start(&stalled.srv, NULL, 0u);
    snprintf(proxy, sizeof(proxy), "http://127.0.0.1:%u", (unsigned)stalled.srv.port);
    assert(setenv("https_proxy", proxy, 1) == 0);
    assert(unsetenv("no_proxy") == 0 && unsetenv("NO_PROXY") == 0);
    assert(pthread_create(&server, NULL, stalled_accept_then_cancel, &stalled) == 0);

    assert(nk_cover_art_fetch_url(NULL, &options, TEST_BOXART_URL, NK_COVER_ART_HOST, dest,
                                  stalled_is_cancelled, &stalled, NULL) == NK_COVER_ART_CANCELLED);
    clock_gettime(CLOCK_MONOTONIC, &ended);
    assert(pthread_join(server, NULL) == 0);
    assert(ended.tv_sec - stalled.cancelled_at.tv_sec < 5);
    assert(!file_exists(dest));

    assert(unsetenv("https_proxy") == 0);
    lb_finish(&stalled.srv);
    package_http_cancel_destroy(options.cancel);
    pthread_mutex_destroy(&stalled.mutex);
    printf("[COVER_ART_TEST] cancel_ends_a_stalled_native_request: PASS\n");
#else
    printf("[COVER_ART_TEST] cancel_ends_a_stalled_native_request: SKIP (Linux's transport only)\n");
#endif
}

/* Discs with no cover art this session are remembered by SHA-1 (any case). */
static void test_session_misses(void) {
    NkCoverArtMisses *misses = (NkCoverArtMisses *)calloc(1u, sizeof(*misses));
    char sha1[41];
    assert(misses);
    assert(!nk_cover_art_misses_contains(misses, "4444444444444444444444444444444444444444"));
    assert(nk_cover_art_misses_add(misses, "ABCDEF0123456789ABCDEF0123456789ABCDEF01"));
    assert(nk_cover_art_misses_contains(misses, "abcdef0123456789abcdef0123456789abcdef01"));
    assert(nk_cover_art_misses_add(misses, "abcdef0123456789abcdef0123456789abcdef01"));
    assert(misses->count == 1u);
    assert(!nk_cover_art_misses_add(misses, "not-a-sha1"));
    assert(!nk_cover_art_misses_add(misses, NULL));
    assert(!nk_cover_art_misses_add(NULL, "abcdef0123456789abcdef0123456789abcdef01"));
    assert(!nk_cover_art_misses_contains(misses, "zzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzzz"));

    /* Full: the oldest miss is forgotten first, every newer one is kept. */
    nk_cover_art_misses_clear(misses);
    assert(misses->count == 0u);
    for (size_t i = 0u; i <= NK_COVER_ART_MISS_SLOTS; i++) {
        snprintf(sha1, sizeof(sha1), "%040llx", (unsigned long long)i);
        assert(nk_cover_art_misses_add(misses, sha1));
    }
    assert(misses->count == NK_COVER_ART_MISS_SLOTS);
    snprintf(sha1, sizeof(sha1), "%040llx", 0ull);
    assert(!nk_cover_art_misses_contains(misses, sha1));
    snprintf(sha1, sizeof(sha1), "%040llx", 1ull);
    assert(nk_cover_art_misses_contains(misses, sha1));
    snprintf(sha1, sizeof(sha1), "%040llx", (unsigned long long)NK_COVER_ART_MISS_SLOTS);
    assert(nk_cover_art_misses_contains(misses, sha1));

    nk_cover_art_misses_clear(misses);
    assert(!nk_cover_art_misses_contains(misses, sha1));
    free(misses);
    printf("[COVER_ART_TEST] session_misses: PASS\n");
}

int main(void) {
    native_test_create_root("test_cover_art");
    native_test_capture_real_config_probe();
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();

    test_sanitization_and_urls();
    test_png_validation_and_fetch();
    test_redirect_refused();
    test_cache_lock_and_late_cancel();
    test_a_note_with_a_wrong_crc_keeps_the_picture();
    test_a_fetch_never_loses_a_picture();
    test_route_over_loopback();
    test_cover_retries();
    test_steam_art_consent_and_key();
    test_steam_art_requests();
    test_steam_art_errors();
    test_steam_art_bad_pictures();
    test_steam_art_cancel();
    test_steam_art_over_loopback();
    test_cancel_ends_a_stalled_native_request();
    test_session_misses();

    native_test_assert_real_config_untouched();
    printf("[COVER_ART_TEST] ALL COVER ART TESTS PASSED!\n");
    return 0;
}
