/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Check for updates (src/player/update_check.c): version order, the release
 * list, checksums and their minisign signatures, the download's verification and
 * the install folder. Every answer comes from a fake transport; nothing here
 * touches the internet (AGENTS.md section 5).
 * tests/fixtures/update_check/github_releases_20261028.json is the public Releases API
 * answer for this repository, recorded on 2026-10-28 with its author and uploader
 * objects removed.
 *
 * Signatures here are made with TEST-ONLY keys that this file derives at run
 * time from a fixed label (test_key below), so no key is stored anywhere: an Ed25519
 * key for the .minisig and an SLH-DSA-SHA2-128s key for the post-quantum .minisig2
 * (NK_SIG_TEST_SIGNER compiles in the TEST-ONLY signer). They are not the
 * update-signing keys and verify nothing outside this test. Real minisign output and
 * NIST's SLH-DSA vectors are checked in tests/native/test_nk_sig.c. */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "update_check.h"
#include "nk_platform.h"
#include "native_test_isolation.h"
#include "nk_shared_helpers.h"   /* NkSha256 */
#include "monocypher.h"
#include "monocypher-ed25519.h"

#ifndef NK_SIG_TEST_SIGNER
#error "build this test with -DNK_SIG_TEST_SIGNER (its nk_sig.c too): it signs with TEST-ONLY keys"
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#else
#include <unistd.h>
#endif

/* A case the host could not run: main then exits 77, which the Makefile reports as
   SKIP, never as a pass. */
static int g_skipped = 0;

#define RECORDED_ZIP_SHA256 "032afce5b9b4713e6c4fa065c299f72ab732f59967624cffc25484f83516ab9f"
/* The v0.0.1 ZIP's published .sha256 asset, byte for byte. */
static const char k_recorded_checksum[] =
    RECORDED_ZIP_SHA256 "  nakagawa-recomp-0.0.1-windows-x64.zip\r\n";

/* ---- minisign signatures by a TEST-ONLY key --------------------------------------- */

typedef struct {
    NkUpdateSigningKeys keys;    /* what the player is given to check with */
    uint8_t secret[64];          /* Monocypher's Ed25519 secret key: seed, public key */
    uint8_t pq_secret[64];       /* SLH-DSA: SK.seed, SK.prf, PK.seed, PK.root */
} TestSigner;

static void sha256_of(const void *data, size_t size, uint8_t out[32]) {
    NkSha256 sha;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, (const uint8_t *)data, size);
    nk_sha256_finish(&sha, out);
}

/* Key pairs derived from a label. Ed25519: BLAKE2b-256 of the label is the seed, and
   the first 8 bytes of BLAKE2b-512 of it are the key ID. SLH-DSA: SHA-256 of
   "<label>|pq-seed" and the first 16 bytes of SHA-256 of "<label>|pq-seed2" are the
   48 seed bytes, and the first 8 bytes of SHA-256 of "<label>|pq-id" the key ID. */
static TestSigner test_key(const char *label) {
    TestSigner signer;
    uint8_t seed[32];
    uint8_t id[64];
    uint8_t pq_seed[64];
    char text[160];
    memset(&signer, 0, sizeof(signer));
    crypto_blake2b(seed, sizeof(seed), (const uint8_t *)label, strlen(label));
    crypto_blake2b(id, sizeof(id), (const uint8_t *)label, strlen(label));
    memcpy(signer.keys.classic.key_id, id, sizeof(signer.keys.classic.key_id));
    crypto_ed25519_key_pair(signer.secret, signer.keys.classic.public_key, seed);   /* wipes seed */
    snprintf(text, sizeof(text), "%s|pq-seed", label);
    sha256_of(text, strlen(text), pq_seed);
    snprintf(text, sizeof(text), "%s|pq-seed2", label);
    sha256_of(text, strlen(text), pq_seed + 32);
    snprintf(text, sizeof(text), "%s|pq-id", label);
    sha256_of(text, strlen(text), id);
    memcpy(signer.keys.pq.key_id, id, sizeof(signer.keys.pq.key_id));
    assert(nk_slhdsa_sha2_128s_test_keygen(pq_seed, signer.pq_secret, signer.keys.pq.public_key));
    return signer;
}

static void base64(const uint8_t *data, size_t size, char *out) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t used = 0;
    for (size_t i = 0; i < size; i += 3) {
        uint32_t bits = (uint32_t)data[i] << 16;
        if (i + 1 < size) bits |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < size) bits |= data[i + 2];
        out[used++] = alphabet[(bits >> 18) & 63u];
        out[used++] = alphabet[(bits >> 12) & 63u];
        out[used++] = i + 1 < size ? alphabet[(bits >> 6) & 63u] : '=';
        out[used++] = i + 2 < size ? alphabet[bits & 63u] : '=';
    }
    out[used] = '\0';
}

/* The .minisig `minisign -S` writes for message, "ED" (prehashed) unless legacy. */
static void sign_minisig(const TestSigner *signer, const char *message, size_t length,
                         bool legacy, const char *trusted_comment, char *out, size_t out_size) {
    uint8_t sig[74];
    uint8_t digest[64];
    uint8_t global[64];
    uint8_t signed_comment[64 + 256];
    char sig_text[104];
    char global_text[92];
    size_t comment_length = strlen(trusted_comment);
    assert(comment_length <= 256);
    memcpy(sig, legacy ? "Ed" : "ED", 2);
    memcpy(sig + 2, signer->keys.classic.key_id, 8);
    if (legacy) {
        crypto_ed25519_sign(sig + 10, signer->secret, (const uint8_t *)message, length);
    } else {
        crypto_blake2b(digest, sizeof(digest), (const uint8_t *)message, length);
        crypto_ed25519_sign(sig + 10, signer->secret, digest, sizeof(digest));
    }
    memcpy(signed_comment, sig + 10, 64);
    memcpy(signed_comment + 64, trusted_comment, comment_length);
    crypto_ed25519_sign(global, signer->secret, signed_comment, 64 + comment_length);
    base64(sig, sizeof(sig), sig_text);
    base64(global, sizeof(global), global_text);
    assert((size_t)snprintf(out, out_size,
                            "untrusted comment: signature from minisign secret key\n%s\n"
                            "trusted comment: %s\n%s\n",
                            sig_text, trusted_comment, global_text) < out_size);
}

/* The .minisig2 `minisign -S` (2.0.0, SLH-DSA key) writes for message: "SL", the key
   ID, the signature over SHA-256(message) followed by the trusted comment, with the
   context "minisign". A fixed TEST-ONLY hedge stands in for minisign's 16 random
   bytes. Each signing takes a second or so, so the files are kept in a cache for the
   whole run (freed by free_minisig2_cache); the returned text belongs to it. */
typedef struct {
    uint8_t digest[32];      /* SHA-256 of key ID, public key, message, NUL, comment */
    char *text;
} Minisig2CacheEntry;
static Minisig2CacheEntry g_minisig2_cache[32];
static size_t g_minisig2_cache_count = 0;

static const char *sign_minisig2(const TestSigner *signer, const char *message, size_t length,
                                 const char *trusted_comment) {
    static const uint8_t hedge[16] = {'T', 'E', 'S', 'T', '-', 'O', 'N', 'L', 'Y', ' ',
                                      'h', 'e', 'd', 'g', 'e', '!'};
    uint8_t raw[2u + NK_MINISIGN_KEY_ID_BYTES + NK_SLHDSA_SIGNATURE_BYTES];
    uint8_t digest[32];
    uint8_t *signed_message;
    char *text;
    size_t comment_length = strlen(trusted_comment);
    size_t text_size = 4u * sizeof(raw) / 3u + comment_length + 128u;
    NkSha256 sha;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, signer->keys.pq.key_id, sizeof(signer->keys.pq.key_id));
    nk_sha256_update(&sha, signer->keys.pq.public_key, sizeof(signer->keys.pq.public_key));
    nk_sha256_update(&sha, (const uint8_t *)message, length);
    nk_sha256_update(&sha, (const uint8_t *)"", 1);
    nk_sha256_update(&sha, (const uint8_t *)trusted_comment, comment_length);
    nk_sha256_finish(&sha, digest);
    for (size_t i = 0; i < g_minisig2_cache_count; i++) {
        if (memcmp(g_minisig2_cache[i].digest, digest, sizeof(digest)) == 0) {
            return g_minisig2_cache[i].text;
        }
    }
    assert(g_minisig2_cache_count < sizeof(g_minisig2_cache) / sizeof(g_minisig2_cache[0]));
    signed_message = (uint8_t *)malloc(32u + comment_length);
    text = (char *)malloc(text_size);
    assert(signed_message && text);
    sha256_of(message, length, signed_message);
    memcpy(signed_message + 32, trusted_comment, comment_length);
    memcpy(raw, "SL", 2);
    memcpy(raw + 2, signer->keys.pq.key_id, NK_MINISIGN_KEY_ID_BYTES);
    assert(nk_slhdsa_sha2_128s_test_sign(raw + 2 + NK_MINISIGN_KEY_ID_BYTES, signed_message,
                                         32u + comment_length, (const uint8_t *)"minisign", 8u,
                                         signer->pq_secret, hedge));
    free(signed_message);
    {
        size_t used = (size_t)snprintf(text, text_size,
                                       "untrusted comment: signature from minisign2 secret key\n");
        base64(raw, sizeof(raw), text + used);
        used += strlen(text + used);
        assert((size_t)snprintf(text + used, text_size - used, "\ntrusted comment: %s\n",
                                trusted_comment) < text_size - used);
    }
    memcpy(g_minisig2_cache[g_minisig2_cache_count].digest, digest, sizeof(digest));
    g_minisig2_cache[g_minisig2_cache_count].text = text;
    g_minisig2_cache_count++;
    return text;
}

static void free_minisig2_cache(void) {
    for (size_t i = 0; i < g_minisig2_cache_count; i++) free(g_minisig2_cache[i].text);
    g_minisig2_cache_count = 0;
}

static const char k_good_checksum[] =   /* SHA-256 of "hello" */
    "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824"
    "  nakagawa-recomp-0.0.2-windows-x64.zip\r\n";
#define TEST_TRUSTED_COMMENT "nakagawa-recomp 0.0.2 windows-x64 zip checksum"
#define TEST_SIGNER_LABEL "Nakagawa Recomp TEST-ONLY update signing key; never for releases"

/* ---- A fake transport: each URL answers with fixed bytes ------------------------ */

typedef struct {
    const char *url;
    const char *final_url;   /* NULL: the URL itself */
    const unsigned char *body;
    size_t size;
    bool reachable;
    bool misdeclared;        /* Content-Length says declared_length, not size */
    size_t declared_length;
} FakeAnswer;

typedef struct {
    FakeAnswer answers[6];
    size_t answer_count;
    char requested[8][512];
    char hosts[8][128];
    size_t request_count;
    const FakeAnswer *open;
    size_t offset;
    int closes;
} FakeNet;

static bool fake_read(void *context, unsigned char *buffer, size_t capacity, size_t *read) {
    FakeNet *net = (FakeNet *)context;
    size_t left = net->open->size - net->offset;
    size_t count = left < capacity ? left : capacity;
    memcpy(buffer, net->open->body + net->offset, count);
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
    assert(net->request_count < 8);
    snprintf(net->requested[net->request_count], sizeof(net->requested[0]), "%s", url);
    snprintf(net->hosts[net->request_count], sizeof(net->hosts[0]), "%s", allowed_hosts);
    net->request_count++;
    for (size_t i = 0; i < net->answer_count; i++) {
        const FakeAnswer *answer = &net->answers[i];
        if (strcmp(answer->url, url) != 0) continue;
        if (!answer->reachable) return false;
        net->open = answer;
        net->offset = 0;
        memset(response, 0, sizeof(*response));
        response->final_url = answer->final_url ? answer->final_url : answer->url;
        response->has_content_length = true;
        response->content_length = answer->misdeclared ? answer->declared_length : answer->size;
        response->context = net;
        response->read = fake_read;
        response->close = fake_close;
        return true;
    }
    return false;
}

static void add_answer(FakeNet *net, const char *url, const void *body, size_t size) {
    FakeAnswer *answer;
    assert(net->answer_count < sizeof(net->answers) / sizeof(net->answers[0]));
    answer = &net->answers[net->answer_count++];
    memset(answer, 0, sizeof(*answer));
    answer->url = url;
    answer->body = (const unsigned char *)body;
    answer->size = size;
    answer->reachable = true;
}

static char *read_fixture(const char *path, size_t *length) {
    FILE *file = fopen(path, "rb");
    char *data;
    long size;
    assert(file && "run from the repository root");
    assert(fseek(file, 0, SEEK_END) == 0);
    size = ftell(file);
    assert(size > 0);
    rewind(file);
    data = (char *)malloc((size_t)size + 1);
    assert(data);
    assert(fread(data, 1, (size_t)size, file) == (size_t)size);
    fclose(file);
    data[size] = '\0';
    *length = (size_t)size;
    return data;
}

/* ---- Versions -------------------------------------------------------------------- */

static int compare(const char *a, const char *b) {
    NkSemver va;
    NkSemver vb;
    assert(nk_semver_parse(a, &va));
    assert(nk_semver_parse(b, &vb));
    return nk_semver_compare(&va, &vb);
}

static void test_versions(void) {
    /* The precedence list of SemVer 2.0.0 item 11, then this project's versions. */
    static const char *const ascending[] = {
        "1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta", "1.0.0-beta.2",
        "1.0.0-beta.11", "1.0.0-rc.1", "1.0.0", "1.0.1", "1.1.0", "2.0.0"
    };
    static const char *const invalid[] = {
        "", "v", "1", "1.2", "1.2.3.4", "01.2.3", "1.02.3", "1.2.3-", "1.2.3-01", "1.2.3-a..b",
        "1.2.3+", "1.2.3 ", "V1.2.3", "1.2.3-a_b", "99999999999.0.0", "vv1.2.3"
    };
    NkSemver version;
    size_t count = sizeof(ascending) / sizeof(ascending[0]);
    for (size_t i = 0; i < count; i++) {
        for (size_t j = 0; j < count; j++) {
            int c = compare(ascending[i], ascending[j]);
            assert(i < j ? c < 0 : i > j ? c > 0 : c == 0);
        }
    }
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        assert(!nk_semver_parse(invalid[i], &version));
    }
    assert(nk_semver_parse("v0.0.2-rc.1+build.7", &version));
    assert(version.major == 0 && version.minor == 0 && version.patch == 2);
    assert(strcmp(version.prerelease, "rc.1") == 0);
    assert(compare("v0.0.1", "0.0.1") == 0);
    assert(compare("0.0.1+a", "0.0.1+b") == 0);
    /* The running "0.0.2-dev" is newer than the v0.0.1 release and older than
       the v0.0.2 release and its release candidates. */
    assert(compare("0.0.1", "0.0.2-dev") < 0);
    assert(compare("0.0.2-dev", "0.0.2") < 0);
    assert(compare("0.0.2-dev", "0.0.2-rc.1") < 0);
    assert(compare("0.0.10", "0.0.9") > 0);
    /* v0.0.3 as the installed base sees it: a v0.0.2 player is offered it. A development
       build that called itself 0.1.0-dev ranks above it and reads it as not newer. */
    assert(compare("0.0.2", "0.0.3") < 0);
    assert(compare("0.1.0-dev", "0.0.3") > 0);
    /* v0.0.4 as the installed base sees it: a v0.0.3 player is offered it, and a
       development build that calls itself 0.1.0-dev still ranks above it. */
    assert(compare("0.0.3", "0.0.4") < 0);
    assert(compare("0.1.0-dev", "0.0.4") > 0);
    printf("[UPDATE_CHECK_TEST] versions: PASS\n");
}

/* ---- The recorded release list --------------------------------------------------- */

static void test_recorded_release_list(void) {
    size_t length = 0;
    char *json = read_fixture("tests/fixtures/update_check/github_releases_20261028.json", &length);
    NkUpdateRelease release;
    NkUpdateError error;
    assert(nk_update_parse_releases(json, length, &release, &error));
    assert(strcmp(release.tag, "v0.0.1") == 0);
    assert(strcmp(release.version, "0.0.1") == 0);
    assert(release.prerelease);
    assert(strcmp(release.page_url,
                  "https://github.com/Jstar269/nakagawa-recomp/releases/tag/v0.0.1") == 0);
    assert(strcmp(release.published, "2026-10-28") == 0);
    assert(release.has_zip && release.has_checksum);
    assert(strcmp(release.zip_name, "nakagawa-recomp-0.0.1-windows-x64.zip") == 0);
    assert(strcmp(release.zip_url, "https://github.com/Jstar269/nakagawa-recomp/releases/"
                                   "download/v0.0.1/nakagawa-recomp-0.0.1-windows-x64.zip") == 0);
    assert(release.zip_size == 284758051u);
    assert(strcmp(release.zip_digest, RECORDED_ZIP_SHA256) == 0);
    assert(release.checksum_size == 105u);
    /* v0.0.1 shipped before release signing: no signature, so no download. */
    assert(!release.has_signature && release.signature_url[0] == '\0');
    assert(!release.has_signature_pq && release.signature_pq_url[0] == '\0');
    /* The notes are the first two paragraphs as plain text: the quoted notice
       without its [!IMPORTANT] marker, bold or link, then the first paragraph. */
    {
        static const char start[] = "This is the first public preview, and it will be buggy. "
                                    "Read the known issues below and the full release notes "
                                    "before you start, and please tell us what breaks. "
                                    "Nakagawa Recomp turns the program code";
        static const char end[] = "Your games, saves and fonts stay on your PC.";
        size_t notes_length = strlen(release.notes);
        assert(strncmp(release.notes, start, sizeof(start) - 1) == 0);
        assert(notes_length > sizeof(end) &&
               strcmp(release.notes + notes_length - (sizeof(end) - 1), end) == 0);
        assert(!strstr(release.notes, "**") && !strstr(release.notes, "](") &&
               !strstr(release.notes, "[!") && !strstr(release.notes, "> ") &&
               !strstr(release.notes, "Highlights"));
    }

    /* The check itself: one anonymous request to the API host, and no other. */
    {
        static const char *const versions[] = { "0.0.2-dev", "0.0.1", "0.0.1-rc.1", "0.0.0" };
        static const bool newer[] = { false, false, true, true };
        for (size_t i = 0; i < 4; i++) {
            FakeNet net;
            NkUpdateCheckResult result;
            memset(&net, 0, sizeof(net));
            add_answer(&net, NK_UPDATE_RELEASES_URL, json, length);
            assert(nk_update_check(fake_open, &net, versions[i], &result, &error));
            assert(result.newer == newer[i]);
            assert(strcmp(result.newest.tag, "v0.0.1") == 0);
            assert(net.request_count == 1 && net.closes == 1);
            assert(strcmp(net.requested[0], "https://api.github.com/repos/Jstar269/"
                                            "nakagawa-recomp/releases?per_page=10") == 0);
            assert(strcmp(net.hosts[0], "api.github.com") == 0);
        }
    }
    free(json);
    printf("[UPDATE_CHECK_TEST] recorded release list: PASS\n");
}

/* ---- Synthetic release lists ----------------------------------------------------- */

#define PAGE "https://github.com/Jstar269/nakagawa-recomp/releases/tag/"
#define DOWNLOAD "https://github.com/Jstar269/nakagawa-recomp/releases/download/"

static bool parse(const char *json, NkUpdateRelease *release, NkUpdateError *error) {
    return nk_update_parse_releases(json, strlen(json), release, error);
}

static void test_synthetic_release_lists(void) {
    NkUpdateRelease release;
    NkUpdateError error;
    /* The newest by version wins, whatever the order; drafts and tags that are
       not versions are skipped. */
    assert(parse("[{\"tag_name\":\"v0.0.1\",\"html_url\":\"" PAGE "v0.0.1\",\"assets\":[]},"
                 "{\"tag_name\":\"v0.0.3\",\"draft\":true,\"html_url\":\"" PAGE "v0.0.3\"},"
                 "{\"tag_name\":\"nightly\",\"html_url\":\"https://example.com/\"},"
                 "{\"tag_name\":\"v0.0.2-rc.1\",\"prerelease\":true,\"html_url\":\"" PAGE
                 "v0.0.2-rc.1\",\"body\":\"## Notes\\n\\nSecond **candidate**.\","
                 "\"assets\":[{\"name\":\"nakagawa-recomp-0.0.2-rc.1-windows-x64.zip\","
                 "\"state\":\"uploaded\",\"size\":10,\"browser_download_url\":\"" DOWNLOAD
                 "v0.0.2-rc.1/nakagawa-recomp-0.0.2-rc.1-windows-x64.zip\"}]}]",
                 &release, &error));
    assert(strcmp(release.tag, "v0.0.2-rc.1") == 0 && release.prerelease);
    assert(release.has_zip && !release.has_checksum && release.zip_digest[0] == '\0');
    assert(strcmp(release.notes, "Second candidate.") == 0);
    /* A release with no Windows ZIP is still the newest release. */
    assert(parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\"}]", &release, &error));
    assert(!release.has_zip && strcmp(release.version, "1.0.0") == 0);
    /* GitHub answers with the repository's current capitalisation (Jstar269/Nakagawa-Recomp
       since its rename). Owner and repository names are case-insensitive; the rest of a
       URL is not. */
#define PAGE_CASED "https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/"
#define DOWNLOAD_CASED "https://github.com/Jstar269/Nakagawa-Recomp/releases/download/"
    assert(parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE_CASED "v1.0.0\",\"assets\":"
                 "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip\",\"state\":\"uploaded\","
                 "\"size\":10,\"browser_download_url\":\"" DOWNLOAD_CASED
                 "v1.0.0/nakagawa-recomp-1.0.0-windows-x64.zip\"}]}]", &release, &error));
    assert(release.has_zip && strcmp(release.page_url, PAGE_CASED "v1.0.0") == 0);
    assert(nk_update_is_release_page(release.page_url));
    assert(nk_update_is_release_page(PAGE "v0.0.1"));
    /* A look-alike repository, a different owner or a changed path stays outside. */
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://github.com/Jstar269/"
                  "Nakagawa-Recomp-fork/releases/tag/v1.0.0\"}]", &release, &error));
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://github.com/Jstar269/"
                  "Nakagawa-Recomp/Releases/tag/v1.0.0\"}]", &release, &error));
    assert(!nk_update_is_release_page("https://github.com/Jstar269/Nakagawa-Recomp-fork/"
                                      "releases/tag/v1.0.0"));
    assert(!nk_update_is_release_page("https://github.com/other/nakagawa-recomp/releases/tag/v1"));
    assert(!nk_update_is_release_page("https://github.com/Jstar269/Nakagawa-Recomp"));
    assert(!nk_update_is_release_page(NULL));
    /* Audit 2026-11-17: what follows the prefix is a tag, as the release list's own
       check reads one: no path, query, fragment, space or quote. */
    assert(nk_update_is_release_page(PAGE "v1.0.0-rc.1+build.5"));
    assert(!nk_update_is_release_page(PAGE "../../../../other/repo"));
    assert(!nk_update_is_release_page(PAGE "v1.0.0/extra"));
    assert(!nk_update_is_release_page(PAGE "v1.0.0?x=y"));
    assert(!nk_update_is_release_page(PAGE "v1.0.0#top"));
    assert(!nk_update_is_release_page(PAGE "v1 0"));
    assert(!nk_update_is_release_page(PAGE "v1\"0"));
    /* Pages and files outside this repository fail closed. */
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://github.com/other/"
                  "nakagawa-recomp/releases/tag/v1.0.0\"}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0 && release.tag[0] == '\0');
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip\",\"size\":10,"
                  "\"browser_download_url\":\"https://example.com/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256\",\"size\":99999,"
                  "\"browser_download_url\":\"" DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip.sha256\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    /* The checksum's signature: read beside it, and size-capped and bound to this
       repository like it. */
    assert(parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                 "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig\",\"size\":"
                 "330,\"browser_download_url\":\"" DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-"
                 "windows-x64.zip.sha256.minisig\"},{\"name\":\"nakagawa-recomp-0.9.0-"
                 "windows-x64.zip.sha256.minisig\",\"size\":330,\"browser_download_url\":\""
                 DOWNLOAD "v1.0.0/nakagawa-recomp-0.9.0-windows-x64.zip.sha256.minisig\"}]}]",
                 &release, &error));
    assert(release.has_signature && release.signature_size == 330u);
    assert(strcmp(release.signature_url, DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-windows-x64.zip"
                                         ".sha256.minisig") == 0);
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig\",\"size\":"
                  "4097,\"browser_download_url\":\"" DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip.sha256.minisig\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig\",\"size\":"
                  "330,\"browser_download_url\":\"" DOWNLOAD "v0.9.0/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip.sha256.minisig\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    /* The post-quantum .minisig2 beside it: read the same way, with its own larger cap
       (an SLH-DSA-SHA2-128s signature is 7856 bytes, about 10.6 KB as minisign 2 writes
       it). */
    assert(parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                 "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig2\",\"size\":"
                 "10650,\"browser_download_url\":\"" DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-"
                 "windows-x64.zip.sha256.minisig2\"}]}]", &release, &error));
    assert(release.has_signature_pq && release.signature_pq_size == 10650u);
    assert(!release.has_signature);
    assert(strcmp(release.signature_pq_url, DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-windows-x64"
                                            ".zip.sha256.minisig2") == 0);
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig2\",\"size\":"
                  "20481,\"browser_download_url\":\"" DOWNLOAD "v1.0.0/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip.sha256.minisig2\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    assert(!parse("[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":"
                  "[{\"name\":\"nakagawa-recomp-1.0.0-windows-x64.zip.sha256.minisig2\",\"size\":"
                  "10650,\"browser_download_url\":\"https://example.com/nakagawa-recomp-1.0.0-"
                  "windows-x64.zip.sha256.minisig2\"}]}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    assert(!parse("[]", &release, &error) && strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    assert(!parse("{\"message\":\"API rate limit exceeded\"}", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNREADABLE") == 0);
    assert(!parse("not json", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNREADABLE") == 0);
    printf("[UPDATE_CHECK_TEST] synthetic release lists: PASS\n");
}

static void test_short_notes(void) {
    char notes[64];
    nk_update_short_notes("# Title\n\n> [!NOTE]\n> **Bold** and `code` with a "
                          "[link](https://example.com) ![img](x.png).\n\n- one\n- two\n\nThird.",
                          notes, sizeof(notes));
    assert(strcmp(notes, "Bold and code with a link . one two") == 0);
    nk_update_short_notes("A long sentence that is cut at a word boundary before the end of "
                          "the room.", notes, 32);
    assert(strcmp(notes, "A long sentence that is cut…") == 0);
    nk_update_short_notes(NULL, notes, sizeof(notes));
    assert(notes[0] == '\0');
    /* Audit 2026-11-17: a comment over several lines and a fenced code block are not
       notes; the card shows the prose around them. */
    nk_update_short_notes("<!--\nMaintainer note: keep this short\n-->\nWhat's new.", notes,
                          sizeof(notes));
    assert(strcmp(notes, "What's new.") == 0);
    nk_update_short_notes("<!-- one line --> \nFirst.\n<!-- a\nb -->\nSecond.", notes,
                          sizeof(notes));
    assert(strcmp(notes, "First. Second.") == 0);
    nk_update_short_notes("Run:\n```powershell\nInvoke-WebRequest x\n```\nThen play.\n~~~\n"
                          "code\n~~~\nDone.", notes, sizeof(notes));
    assert(strcmp(notes, "Run: Then play.") == 0);
    /* Audit 2026-11-17: a room too small for the ellipsis cuts the text, whole
       characters only, and never writes past it. */
    {
        char small[8];
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("Hello world", small, 1);
        assert(small[0] == '\0' && small[1] == 'X');
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("Hello world", small, 2);
        assert(strcmp(small, "H") == 0 && small[2] == 'X');
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("Hello world", small, 3);
        assert(strcmp(small, "He") == 0 && small[3] == 'X');
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("\xC3\xA9t\xC3\xA9", small, 2);
        assert(small[0] == '\0' && small[2] == 'X');
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("Hello world", small, 4);
        assert(strcmp(small, "\xE2\x80\xA6") == 0 && small[4] == 'X');
        memset(small, 'X', sizeof(small));
        nk_update_short_notes("Hi", small, 3);
        assert(strcmp(small, "Hi") == 0);
    }
    printf("[UPDATE_CHECK_TEST] short notes: PASS\n");
}

/* ---- Checksums and signatures ---------------------------------------------------- */

/* nk_update_expected_sha256 on checksum signed by signer both ways (the .minisig
   prehashed, the minisign default, and the post-quantum .minisig2), as a release with
   all three files would serve them. */
static bool expected_signed(const NkUpdateRelease *release, const TestSigner *signer,
                            const NkUpdateSigningKeys *keys, const char *checksum, char sha[65],
                            NkUpdateError *error) {
    char minisig[512];
    const char *minisig2 = sign_minisig2(signer, checksum, strlen(checksum), TEST_TRUSTED_COMMENT);
    sign_minisig(signer, checksum, strlen(checksum), false, TEST_TRUSTED_COMMENT, minisig,
                 sizeof(minisig));
    return nk_update_expected_sha256(release, keys, checksum, strlen(checksum), minisig,
                                     strlen(minisig), minisig2, strlen(minisig2), sha, error);
}

static void test_checksums(void) {
    TestSigner signer = test_key(TEST_SIGNER_LABEL);
    NkUpdateRelease release;
    NkUpdateError error;
    char sha[65];
    const char *name = "nakagawa-recomp-0.0.1-windows-x64.zip";
    memset(&release, 0, sizeof(release));
    snprintf(release.zip_name, sizeof(release.zip_name), "%s", name);
    release.has_zip = true;
    release.has_checksum = true;
    release.has_signature = true;
    release.has_signature_pq = true;
    /* Good: the recorded file, also with an upper-case digest, a byte-order mark,
       a binary-mode star and a bare LF. */
    assert(expected_signed(&release, &signer, &signer.keys, k_recorded_checksum, sha, &error));
    assert(strcmp(sha, RECORDED_ZIP_SHA256) == 0);
    {
        static const char variant[] = "\xEF\xBB\xBF" "032AFCE5B9B4713E6C4FA065C299F72AB732F599"
                                      "67624CFFC25484F83516AB9F *nakagawa-recomp-0.0.1-"
                                      "windows-x64.zip\n";
        assert(nk_update_parse_checksum(variant, strlen(variant), name, sha, &error));
        assert(strcmp(sha, RECORDED_ZIP_SHA256) == 0);
        assert(expected_signed(&release, &signer, &signer.keys, variant, sha, &error));
        assert(strcmp(sha, RECORDED_ZIP_SHA256) == 0);
    }
    /* GitHub's digest agrees: good. */
    snprintf(release.zip_digest, sizeof(release.zip_digest), "%s", RECORDED_ZIP_SHA256);
    assert(expected_signed(&release, &signer, &signer.keys, k_recorded_checksum, sha, &error));
    /* Bad: GitHub's digest disagrees with the signed checksum file. */
    release.zip_digest[0] = 'f';
    assert(!expected_signed(&release, &signer, &signer.keys, k_recorded_checksum, sha, &error));
    assert(strcmp(error.code, "UPDATE_CHECKSUM_CONFLICT") == 0 && sha[0] == '\0');
    release.zip_digest[0] = '\0';
    /* Bad, even when validly signed: two files, a short digest, no name. */
    {
        static const char *const bad[] = {
            RECORDED_ZIP_SHA256 "  nakagawa-recomp-0.0.1-windows-x64.zip\n"
            RECORDED_ZIP_SHA256 "  other.zip\n",
            "032afce5  nakagawa-recomp-0.0.1-windows-x64.zip\n",
            RECORDED_ZIP_SHA256 "\n",
            RECORDED_ZIP_SHA256 "nakagawa-recomp-0.0.1-windows-x64.zip\n",
            RECORDED_ZIP_SHA256 "  \n",
            "",
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            assert(!expected_signed(&release, &signer, &signer.keys, bad[i], sha, &error));
            assert(strcmp(error.code, "UPDATE_CHECKSUM_INVALID") == 0 && sha[0] == '\0');
        }
    }
    /* Bad: another file's checksum, even validly signed. */
    {
        static const char other[] = RECORDED_ZIP_SHA256 "  nakagawa-recomp-0.0.2-windows-x64.zip\n";
        assert(!nk_update_parse_checksum(other, strlen(other), name, sha, &error));
        assert(strcmp(error.code, "UPDATE_CHECKSUM_WRONG_FILE") == 0 && sha[0] == '\0');
    }
    /* Missing: no checksum file in the release. */
    release.has_checksum = false;
    assert(!nk_update_expected_sha256(&release, &signer.keys, NULL, 0, NULL, 0, NULL, 0, sha,
                                      &error));
    assert(strcmp(error.code, "UPDATE_CHECKSUM_MISSING") == 0);
    printf("[UPDATE_CHECK_TEST] checksums: PASS\n");
}

/* The signatures decide before anything in the checksum file is read. Both must
   verify, each under its own key: the Ed25519 .minisig and the post-quantum .minisig2
   (docs/RELEASE_SIGNING.md). */
static void test_signatures(void) {
    TestSigner signer = test_key(TEST_SIGNER_LABEL);
    TestSigner stranger = test_key("another TEST-ONLY key, as a stranger would sign with");
    NkUpdateRelease release;
    NkUpdateError error;
    NkUpdateSigningKeys key = signer.keys;
    char sha[65];
    char minisig[512];
    const char *minisig2;
    size_t minisig2_length;
    const size_t good_length = strlen(k_good_checksum);
    memset(&release, 0, sizeof(release));
    snprintf(release.tag, sizeof(release.tag), "v0.0.2");
    snprintf(release.zip_name, sizeof(release.zip_name), "nakagawa-recomp-0.0.2-windows-x64.zip");
    release.has_zip = true;
    release.has_checksum = true;
    release.has_signature = true;
    release.has_signature_pq = true;
    minisig2 = sign_minisig2(&signer, k_good_checksum, good_length, TEST_TRUSTED_COMMENT);
    minisig2_length = strlen(minisig2);

    /* Good: the prehashed form (minisign's default) and the legacy form, each beside
       the .minisig2. */
    for (int legacy = 0; legacy < 2; legacy++) {
        sign_minisig(&signer, k_good_checksum, good_length, legacy != 0, TEST_TRUSTED_COMMENT,
                     minisig, sizeof(minisig));
        assert(nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                         strlen(minisig), minisig2, minisig2_length, sha,
                                         &error));
        assert(strncmp(sha, k_good_checksum, 64) == 0 && error.code[0] == '\0');
    }
    sign_minisig(&signer, k_good_checksum, good_length, false, TEST_TRUSTED_COMMENT, minisig,
                 sizeof(minisig));

    /* A tampered checksum file: one digit, or one byte added. */
    {
        char tampered[sizeof(k_good_checksum) + 1];
        memcpy(tampered, k_good_checksum, sizeof(k_good_checksum));
        tampered[0] = '3';
        assert(!nk_update_expected_sha256(&release, &key, tampered, good_length, minisig,
                                          strlen(minisig), minisig2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
        memcpy(tampered, k_good_checksum, sizeof(k_good_checksum));
        tampered[good_length] = '\n';
        assert(!nk_update_expected_sha256(&release, &key, tampered, good_length + 1, minisig,
                                          strlen(minisig), minisig2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0);
    }
    /* A tampered trusted comment: the global signature no longer matches, and in the
       .minisig2 the signature over the comment no longer does. */
    {
        char tampered[512];
        char *tampered2 = (char *)malloc(minisig2_length + 1);
        char *at;
        assert(tampered2);
        snprintf(tampered, sizeof(tampered), "%s", minisig);
        at = strstr(tampered, "0.0.2 windows");
        assert(at);
        at[4] = '3';
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, tampered,
                                          strlen(tampered), minisig2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0);
        memcpy(tampered2, minisig2, minisig2_length + 1);
        at = strstr(tampered2, "0.0.2 windows");
        assert(at);
        at[4] = '3';
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), tampered2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
        free(tampered2);
    }
    /* Signed by another key: its key ID is not this player's. */
    {
        char other[512];
        const char *other2;
        sign_minisig(&stranger, k_good_checksum, good_length, false, TEST_TRUSTED_COMMENT, other,
                     sizeof(other));
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, other,
                                          strlen(other), minisig2, minisig2_length, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0);
        assert(strstr(error.message, "release page") != NULL);
        /* The .minisig2 alone from another key: refused the same way. */
        other2 = sign_minisig2(&stranger, k_good_checksum, good_length, TEST_TRUSTED_COMMENT);
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), other2, strlen(other2), sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 && sha[0] == '\0');
        /* The stranger copies this key's IDs: the signatures themselves still fail. */
        memcpy(stranger.keys.classic.key_id, signer.keys.classic.key_id,
               sizeof(stranger.keys.classic.key_id));
        memcpy(stranger.keys.pq.key_id, signer.keys.pq.key_id, sizeof(stranger.keys.pq.key_id));
        sign_minisig(&stranger, k_good_checksum, good_length, false, TEST_TRUSTED_COMMENT, other,
                     sizeof(other));
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, other,
                                          strlen(other), minisig2, minisig2_length, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0);
        other2 = sign_minisig2(&stranger, k_good_checksum, good_length, TEST_TRUSTED_COMMENT);
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), other2, strlen(other2), sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
        /* The player holding another public key under the same ID: fails too, for
           either key. */
        {
            NkUpdateSigningKeys wrong = key;
            wrong.classic.public_key[0] ^= 0x40u;
            assert(!nk_update_expected_sha256(&release, &wrong, k_good_checksum, good_length,
                                              minisig, strlen(minisig), minisig2,
                                              minisig2_length, sha, &error));
            assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0);
            wrong = key;
            wrong.pq.public_key[31] ^= 0x01u;
            assert(!nk_update_expected_sha256(&release, &wrong, k_good_checksum, good_length,
                                              minisig, strlen(minisig), minisig2,
                                              minisig2_length, sha, &error));
            assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
        }
    }
    /* Truncated or garbled signature files. */
    {
        char garbled[512];
        char *garbled2 = (char *)malloc(minisig2_length + 1);
        size_t length = strlen(minisig);
        assert(garbled2);
        for (size_t cut = 0; cut + 1 < length; cut += 5) {
            assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length,
                                              minisig, cut, minisig2, minisig2_length, sha,
                                              &error));
            assert(strncmp(error.code, "UPDATE_SIGNATURE_", 17) == 0 && sha[0] == '\0');
        }
        for (size_t cut = 0; cut + 1 < minisig2_length; cut += 97) {
            assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length,
                                              minisig, strlen(minisig), minisig2, cut, sha,
                                              &error));
            assert(strncmp(error.code, "UPDATE_SIGNATURE_", 17) == 0 && sha[0] == '\0');
        }
        snprintf(garbled, sizeof(garbled), "%s", minisig);
        garbled[strlen("untrusted comment: signature from minisign secret key\n") + 20] = '#';
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, garbled,
                                          strlen(garbled), minisig2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0);
        memcpy(garbled2, minisig2, minisig2_length + 1);
        garbled2[strlen("untrusted comment: signature from minisign2 secret key\n") + 5000] = '#';
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), garbled2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0);
        /* One base64 character changed inside the signature: it decodes, and fails. */
        memcpy(garbled2, minisig2, minisig2_length + 1);
        {
            char *line = strchr(garbled2, '\n') + 1;
            line[5000] = line[5000] == 'A' ? 'B' : 'A';
        }
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), garbled2, minisig2_length, sha,
                                          &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
        free(garbled2);
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length,
                                          k_good_checksum, good_length, minisig2,
                                          minisig2_length, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0);
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, "", 0,
                                          minisig2, minisig2_length, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0);
        assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                          strlen(minisig), "", 0, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0 && sha[0] == '\0');
    }
    /* The two kinds swapped or doubled: a classic .minisig where the .minisig2 belongs
       (a release signed only the classic way under the hybrid rule) is refused, and so
       is a .minisig2 where the .minisig belongs. */
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                      strlen(minisig), minisig, strlen(minisig), sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0 && sha[0] == '\0');
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig2,
                                      minisig2_length, minisig2, minisig2_length, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_UNREADABLE") == 0 && sha[0] == '\0');
    /* No signature in the release, or only one of the two: classic only (every release
       signed before the post-quantum key) or post-quantum only. */
    release.has_signature = false;
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, NULL, 0,
                                      minisig2, minisig2_length, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0);
    assert(strcmp(error.title, "Release not signed") == 0);
    release.has_signature_pq = false;
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, NULL, 0, NULL,
                                      0, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0);
    release.has_signature = true;
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                      strlen(minisig), NULL, 0, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && sha[0] == '\0');
    /* Even with the text at hand: a .minisig2 the release does not list is not used. */
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                      strlen(minisig), minisig2, minisig2_length, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && sha[0] == '\0');
    release.has_signature_pq = true;
    /* Listed, but no text came back for one of them. */
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, NULL, 0,
                                      minisig2, minisig2_length, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && sha[0] == '\0');
    assert(!nk_update_expected_sha256(&release, &key, k_good_checksum, good_length, minisig,
                                      strlen(minisig), NULL, 0, sha, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && sha[0] == '\0');
    /* A build with no keys: nothing is trusted, whatever the files say. */
    assert(!nk_update_expected_sha256(&release, NULL, k_good_checksum, good_length, minisig,
                                      strlen(minisig), minisig2, minisig2_length, sha, &error));
    assert(strcmp(error.code, "UPDATE_NO_SIGNING_KEY") == 0 && sha[0] == '\0');
    assert(strstr(error.message, "release page") != NULL);
#if defined(NK_UPDATE_SIGNING_KEY) && defined(NK_UPDATE_SIGNING_KEY_PQ)
    /* The keys the build embedded from assets/update_signing_key.pub and
       assets/update_signing_key_pq.pub read back. */
    assert(nk_update_builtin_signing_keys(&key));
#else
    assert(!nk_update_builtin_signing_keys(&key));
#endif
    assert(!nk_update_builtin_signing_keys(NULL));

    /* Rollback or swap: the validly signed checksum of v0.0.1 served as v0.0.2's.
       The signatures are good, but the checksum names v0.0.1's ZIP, and the ZIP's
       name is what carries the version. */
    {
        static const char old_comment[] = "nakagawa-recomp 0.0.1 windows-x64 zip checksum";
        char old_minisig[512];
        const char *old_minisig2 = sign_minisig2(&signer, k_recorded_checksum,
                                                 strlen(k_recorded_checksum), old_comment);
        sign_minisig(&signer, k_recorded_checksum, strlen(k_recorded_checksum), false,
                     old_comment, old_minisig, sizeof(old_minisig));
        assert(!nk_update_expected_sha256(&release, &signer.keys, k_recorded_checksum,
                                          strlen(k_recorded_checksum), old_minisig,
                                          strlen(old_minisig), old_minisig2, strlen(old_minisig2),
                                          sha, &error));
        assert(strcmp(error.code, "UPDATE_CHECKSUM_WRONG_FILE") == 0 && sha[0] == '\0');
        /* Or v0.0.1's signatures beside v0.0.2's checksum file: not its signatures. */
        assert(!nk_update_expected_sha256(&release, &signer.keys, k_good_checksum, good_length,
                                          old_minisig, strlen(old_minisig), minisig2,
                                          minisig2_length, sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0);
        assert(!nk_update_expected_sha256(&release, &signer.keys, k_good_checksum, good_length,
                                          minisig, strlen(minisig), old_minisig2,
                                          strlen(old_minisig2), sha, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && sha[0] == '\0');
    }
    printf("[UPDATE_CHECK_TEST] signatures: PASS\n");
}

/* ---- The network answers --------------------------------------------------------- */

static void test_check_failures(void) {
    FakeNet net;
    NkUpdateCheckResult result;
    NkUpdateError error;
    static const char big[] = "[]";
    /* Offline: the transport cannot connect. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_UPDATE_RELEASES_URL, big, 2);
    net.answers[0].reachable = false;
    assert(!nk_update_check(fake_open, &net, "0.0.1", &result, &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    assert(strcmp(error.title, "Couldn't reach GitHub") == 0);
    assert(net.request_count == 1);   /* no retry */
    /* A redirect to another host. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_UPDATE_RELEASES_URL, big, 2);
    net.answers[0].final_url = "https://example.com/releases";
    assert(!nk_update_check(fake_open, &net, "0.0.1", &result, &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.closes == 1);
    /* A redirect that names an allowed host as userinfo, or adds a port: still another
       host, refused, and nothing more is asked. */
    {
        static const char *const disguised[] = {
            "https://api.github.com@example.com/releases",
            "https://api.github.com:8443/releases",
        };
        for (size_t i = 0; i < sizeof(disguised) / sizeof(disguised[0]); i++) {
            memset(&net, 0, sizeof(net));
            add_answer(&net, NK_UPDATE_RELEASES_URL, big, 2);
            net.answers[0].final_url = disguised[i];
            assert(!nk_update_check(fake_open, &net, "0.0.1", &result, &error));
            assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0);
            assert(net.request_count == 1 && net.closes == 1);
        }
    }
    /* A Content-Length shorter than the body (none, or one byte): the whole answer is
       still read, so the empty list is what is reported. */
    for (size_t declared = 0; declared < 2; declared++) {
        memset(&net, 0, sizeof(net));
        add_answer(&net, NK_UPDATE_RELEASES_URL, big, 2);
        net.answers[0].misdeclared = true;
        net.answers[0].declared_length = declared;
        assert(!nk_update_check(fake_open, &net, "0.0.1", &result, &error));
        assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0 && net.closes == 1);
    }
    /* An answer larger than any release list. */
    memset(&net, 0, sizeof(net));
    {
        size_t size = NK_UPDATE_MAX_RELEASES_BYTES + 1u;
        unsigned char *huge = (unsigned char *)calloc(size, 1);
        assert(huge);
        add_answer(&net, NK_UPDATE_RELEASES_URL, huge, size);
        assert(!nk_update_check(fake_open, &net, "0.0.1", &result, &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.closes == 1);
        free(huge);
    }
    /* A build without a comparable version asks nothing. */
    memset(&net, 0, sizeof(net));
    assert(!nk_update_check(fake_open, &net, "dev", &result, &error));
    assert(strcmp(error.code, "UPDATE_VERSION_UNKNOWN") == 0 && net.request_count == 0);
    printf("[UPDATE_CHECK_TEST] check failures: PASS\n");
}

static NkUpdateRelease synthetic_release(void) {
    NkUpdateRelease release;
    memset(&release, 0, sizeof(release));
    snprintf(release.tag, sizeof(release.tag), "v0.0.2");
    snprintf(release.version, sizeof(release.version), "0.0.2");
    snprintf(release.zip_name, sizeof(release.zip_name), "nakagawa-recomp-0.0.2-windows-x64.zip");
    snprintf(release.zip_url, sizeof(release.zip_url),
             DOWNLOAD "v0.0.2/nakagawa-recomp-0.0.2-windows-x64.zip");
    snprintf(release.checksum_url, sizeof(release.checksum_url),
             DOWNLOAD "v0.0.2/nakagawa-recomp-0.0.2-windows-x64.zip.sha256");
    snprintf(release.signature_url, sizeof(release.signature_url),
             DOWNLOAD "v0.0.2/nakagawa-recomp-0.0.2-windows-x64.zip.sha256.minisig");
    snprintf(release.signature_pq_url, sizeof(release.signature_pq_url),
             DOWNLOAD "v0.0.2/nakagawa-recomp-0.0.2-windows-x64.zip.sha256.minisig2");
    release.has_zip = true;
    release.has_checksum = true;
    release.has_signature = true;
    release.has_signature_pq = true;
    release.zip_size = 5;
    release.checksum_size = 105;
    release.signature_size = 300;
    release.signature_pq_size = 10650;
    return release;
}

static bool stop_download(void *context, uint64_t received, uint64_t expected) {
    int *calls = (int *)context;
    (void)received;
    (void)expected;
    ++*calls;
    return false;
}

/* Neither the ZIP nor its ".part" file is left in the downloads folder. */
static void assert_nothing_left(const char *zip_path) {
    char partial[NATIVE_TEST_PATH_MAX + 200];
    snprintf(partial, sizeof(partial), "%s.part", zip_path);
    assert(!nk_platform_file_exists(zip_path));
    assert(!nk_platform_file_exists(partial));
}

static void test_download(void) {
    static const char wrong[] = "0000000000000000000000000000000000000000000000000000000000000000"
                                "  nakagawa-recomp-0.0.2-windows-x64.zip\r\n";
    TestSigner signer = test_key(TEST_SIGNER_LABEL);
    NkUpdateRelease release = synthetic_release();
    NkUpdateError error;
    char good_sig[512];
    char wrong_sig[512];
    const char *good_sig2;
    const char *wrong_sig2;
    char downloads[NATIVE_TEST_PATH_MAX];
    char zip[NATIVE_TEST_PATH_MAX + 64];
    char expected_zip[NATIVE_TEST_PATH_MAX + 192];
    FakeNet net;
    sign_minisig(&signer, k_good_checksum, strlen(k_good_checksum), false, TEST_TRUSTED_COMMENT,
                 good_sig, sizeof(good_sig));
    sign_minisig(&signer, wrong, strlen(wrong), false, TEST_TRUSTED_COMMENT, wrong_sig,
                 sizeof(wrong_sig));
    good_sig2 = sign_minisig2(&signer, k_good_checksum, strlen(k_good_checksum),
                              TEST_TRUSTED_COMMENT);
    wrong_sig2 = sign_minisig2(&signer, wrong, strlen(wrong), TEST_TRUSTED_COMMENT);
    snprintf(downloads, sizeof(downloads), "%s%cdownloads", native_test_get_root(),
             nk_platform_path_separator());
    snprintf(expected_zip, sizeof(expected_zip), "%s%c%s", downloads,
             nk_platform_path_separator(), release.zip_name);

    /* Missing checksum file, either signature missing, or a build with no keys:
       nothing is requested at all. */
    memset(&net, 0, sizeof(net));
    release.has_checksum = false;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_CHECKSUM_MISSING") == 0 && net.request_count == 0);
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    release.has_checksum = true;
    release.has_signature = false;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && net.request_count == 0);
    release.has_signature = true;
    release.has_signature_pq = false;   /* signed the classic way only */
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && net.request_count == 0);
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    release.has_signature_pq = true;
    assert(!nk_update_download(fake_open, &net, &release, NULL, downloads, NULL, NULL, zip,
                               sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_NO_SIGNING_KEY") == 0 && net.request_count == 0);
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));

    /* Good: the checksum file and its two signatures first, then the ZIP, all from
       the download hosts. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    net.answers[3].final_url = "https://release-assets.githubusercontent.com/asset";
    {
        bool ok = nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                     NULL, zip, sizeof(zip), &error);
        assert(net.request_count == 4);
        assert(strcmp(net.requested[0], release.checksum_url) == 0);
        assert(strcmp(net.requested[1], release.signature_url) == 0);
        assert(strcmp(net.requested[2], release.signature_pq_url) == 0);
        assert(strcmp(net.requested[3], release.zip_url) == 0);
        for (size_t i = 0; i < 4; i++) {
            assert(strcmp(net.hosts[i], "github.com;release-assets.githubusercontent.com") == 0);
        }
#if defined(_WIN32) || defined(_WIN64)
        assert(ok && strcmp(zip, expected_zip) == 0);
        {
            char saved[8] = { 0 };
            FILE *file = nk_fopen_utf8(zip, "rb");
            assert(file && fread(saved, 1, sizeof(saved), file) == 5);
            fclose(file);
            assert(memcmp(saved, "hello", 5) == 0);
        }
#else
        /* Linux has no native transport or SHA-256 check yet: the download is
           refused and leaves nothing behind. */
        assert(!ok && strcmp(error.code, "UPDATE_PLATFORM_UNSUPPORTED") == 0);
        assert(!nk_platform_file_exists(expected_zip));
#endif
    }

    /* A tampered checksum file under a good signature: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, wrong, strlen(wrong));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && net.request_count == 3);
    assert(zip[0] == '\0');
    /* A good .minisig beside a .minisig2 over another checksum file: stop before the
       ZIP too. Both signatures must hold. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, wrong_sig2, strlen(wrong_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && net.request_count == 3);
    assert(zip[0] == '\0');

    /* Signed with another key: stop before the ZIP. */
    {
        TestSigner stranger = test_key("another TEST-ONLY key, as a stranger would sign with");
        char stranger_sig[512];
        const char *stranger_sig2 = sign_minisig2(&stranger, k_good_checksum,
                                                  strlen(k_good_checksum), TEST_TRUSTED_COMMENT);
        sign_minisig(&stranger, k_good_checksum, strlen(k_good_checksum), false,
                     TEST_TRUSTED_COMMENT, stranger_sig, sizeof(stranger_sig));
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, stranger_sig, strlen(stranger_sig));
        add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 && net.request_count == 3);
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, stranger_sig2, strlen(stranger_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 && net.request_count == 3);
        assert(zip[0] == '\0');
    }

    /* The .minisig listed but gone (offline at it): no ZIP is asked for. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0 && net.request_count == 2);

    /* A .minisig larger than any signature: refused unread. */
    {
        size_t size = NK_UPDATE_MAX_SIGNATURE_BYTES + 1u;
        unsigned char *huge = (unsigned char *)calloc(size, 1);
        assert(huge);
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, huge, size);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.request_count == 2);
        free(huge);
    }

    /* The .minisig2 listed but gone (offline at it): no ZIP is asked for. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0 && net.request_count == 3);
    assert(strcmp(net.requested[2], release.signature_pq_url) == 0 && zip[0] == '\0');

    /* A .minisig2 larger than any post-quantum signature: refused unread. */
    {
        size_t size = NK_UPDATE_MAX_SIGNATURE_PQ_BYTES + 1u;
        unsigned char *huge = (unsigned char *)calloc(size, 1);
        assert(huge);
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, huge, size);
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.request_count == 3);
        free(huge);
    }

    /* Bad: a validly signed checksum the body doesn't match. The earlier download
       of the same version is replaced, never trusted, and nothing is left. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, wrong, strlen(wrong));
    add_answer(&net, release.signature_url, wrong_sig, strlen(wrong_sig));
    add_answer(&net, release.signature_pq_url, wrong_sig2, strlen(wrong_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
#if defined(_WIN32) || defined(_WIN64)
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0);
#else
    assert(strcmp(error.code, "UPDATE_PLATFORM_UNSUPPORTED") == 0);
#endif
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    {
        char partial[NATIVE_TEST_PATH_MAX + 200];
        snprintf(partial, sizeof(partial), "%s.part", expected_zip);
        assert(!nk_platform_file_exists(partial));
    }

    /* The checksum file redirected off GitHub: stop before the signature. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    net.answers[0].final_url = "https://example.com/sums";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 1);
    /* The signature redirected off GitHub: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    net.answers[1].final_url = "https://example.com/sig";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 2);
    /* The .minisig2 redirected off GitHub: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    net.answers[2].final_url = "https://example.com/sig2";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 3);
    assert(zip[0] == '\0');

    /* A redirect that names a download host as userinfo, or adds a port: refused for the
       checksum file before the signature, and for the ZIP before any byte is saved. */
    {
        static const char *const disguised[] = {
            "https://github.com@example.com/x",
            "https://github.com:8443/x",
        };
        for (size_t i = 0; i < sizeof(disguised) / sizeof(disguised[0]); i++) {
            memset(&net, 0, sizeof(net));
            add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
            net.answers[0].final_url = disguised[i];
            assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                       NULL, zip, sizeof(zip), &error));
            assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 1);
            memset(&net, 0, sizeof(net));
            add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
            add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
            add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
            add_answer(&net, release.zip_url, "hello", 5);
            net.answers[3].final_url = disguised[i];
            assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                       NULL, zip, sizeof(zip), &error));
            assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 4);
            assert(zip[0] == '\0');
            assert_nothing_left(expected_zip);
        }
    }

    /* The ZIP is not the size the release lists: shorter or longer than announced, or
       its body ends before its own Content-Length. Nothing is left behind. */
    {
        static const struct {
            const char *body;
            size_t size;
            bool misdeclared;
            size_t declared_length;
        } wrong_size[] = {
            { "hell", 4, false, 0 },     /* announced short */
            { "hello!", 6, false, 0 },   /* announced long */
            { "hello!", 6, true, 5 },    /* longer than it announced */
            { "hell", 4, true, 5 },      /* ends early */
        };
        for (size_t i = 0; i < sizeof(wrong_size) / sizeof(wrong_size[0]); i++) {
            memset(&net, 0, sizeof(net));
            add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
            add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
            add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
            add_answer(&net, release.zip_url, wrong_size[i].body, wrong_size[i].size);
            net.answers[3].misdeclared = wrong_size[i].misdeclared;
            net.answers[3].declared_length = wrong_size[i].declared_length;
            assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                       NULL, zip, sizeof(zip), &error));
            assert(strcmp(error.code, "UPDATE_INCOMPLETE_DOWNLOAD") == 0);
            assert(strcmp(error.title, "Download incomplete") == 0);
            assert(zip[0] == '\0');
            assert_nothing_left(expected_zip);
        }
    }

    /* Cancelled from the progress callback: stopped at the first answer, nothing left. */
    {
        int calls = 0;
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads,
                                   stop_download, &calls, zip, sizeof(zip), &error));
        assert(calls == 1);
        assert(strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0);
        assert(zip[0] == '\0');
        assert_nothing_left(expected_zip);
    }

    /* Offline at the checksum: the clear offline card. */
    memset(&net, 0, sizeof(net));
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    printf("[UPDATE_CHECK_TEST] download verification: PASS\n");
}

/* ---- The install folder ---------------------------------------------------------- */

static void write_file(const char *path) {
    FILE *file = nk_fopen_utf8(path, "wb");
    assert(file);
    fputs("synthetic\n", file);
    fclose(file);
}

/* A directory link at link to target: a junction on Windows (no privilege needed), a
   symlink elsewhere. False when the host will not make one: on Windows the caller says
   SKIP; elsewhere symlink() must work and a failure fails the test. */
static bool make_dir_link(const char *link, const char *target) {
#if defined(_WIN32) || defined(_WIN64)
    char cmd[2 * NATIVE_TEST_PATH_MAX + 64];
    snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\" \"%s\" >nul 2>&1", link, target);
    if (system(cmd) != 0) return false;
    DWORD attributes = GetFileAttributesA(link);
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    return symlink(target, link) == 0;
#endif
}

static void test_install_folder(void) {
    char sep = nk_platform_path_separator();
    char games[NATIVE_TEST_PATH_MAX + 8];
    char install[NATIVE_TEST_PATH_MAX + 48];
    char bin[NATIVE_TEST_PATH_MAX + 56];
    char marker[NATIVE_TEST_PATH_MAX + 72];
    char downloads[NATIVE_TEST_PATH_MAX + 24];
    char expected[NATIVE_TEST_PATH_MAX + 72];
    char out[NK_MAX_PATH];
    const char *zip = "nakagawa-recomp-0.0.2-windows-x64.zip";
    snprintf(games, sizeof(games), "%s%cgames", native_test_get_root(), sep);
    snprintf(install, sizeof(install), "%s%cnakagawa-recomp-0.0.1-windows-x64", games, sep);
    snprintf(bin, sizeof(bin), "%s%cbin%c", install, sep, sep);
    snprintf(marker, sizeof(marker), "%s%cSTART HERE.txt", install, sep);
    snprintf(downloads, sizeof(downloads), "%s%cdata%cdownloads", native_test_get_root(), sep, sep);
    assert(nk_platform_mkdir_p(bin));

    /* Not a release folder yet (no START HERE.txt): the downloads folder. */
    snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-windows-x64", downloads, sep);
    assert(nk_update_install_folder(bin, downloads, zip, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);
    /* A release ZIP's bin folder: beside the running version. */
    write_file(marker);
    snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-windows-x64", games, sep);
    assert(nk_update_install_folder(bin, downloads, zip, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);
    bin[strlen(bin) - 1] = '\0';   /* without the trailing separator */
    assert(nk_update_install_folder(bin, downloads, zip, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);
    /* Any other folder (a developer build): the downloads folder. */
    snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-windows-x64", downloads, sep);
    assert(nk_update_install_folder(install, downloads, zip, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);
    assert(nk_update_install_folder(NULL, downloads, zip, out, sizeof(out)));
    assert(strcmp(out, expected) == 0);
    /* Only a plain ZIP name. */
    assert(!nk_update_install_folder(bin, downloads, "x.tar", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, "../x.zip", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, ".zip", out, sizeof(out)));

    /* #4583: a portable copy's data, downloads folder included, is in bin\data, which the
       player copies into the new version: the new version goes beside this copy, with or
       without START HERE.txt, never under that data. Failing-before: without the marker
       the new version was unpacked into bin\data\downloads, inside the folder to copy. */
    {
        /* Sized for the longest install path plus "/bin" (and its trailing "/"), then "/data",
           and each snprintf is checked, so a truncated path fails here instead of testing it. */
        char portable_bin[NATIVE_TEST_PATH_MAX + 56];
        char portable_data[NATIVE_TEST_PATH_MAX + 72];
        int written = snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-windows-x64", games, sep);
        assert(written > 0 && (size_t)written < sizeof(expected));
        written = snprintf(portable_bin, sizeof(portable_bin), "%s%cbin", install, sep);
        assert(written > 0 && (size_t)written < sizeof(portable_bin) - 1u);  /* room for the "/" below */
        written = snprintf(portable_data, sizeof(portable_data), "%s%cdata", portable_bin, sep);
        assert(written > 0 && (size_t)written < sizeof(portable_data));
        assert(nk_update_portable_install_folder(portable_bin, zip, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        assert(strncmp(out, portable_data, strlen(portable_data)) != 0);
        assert(nk_remove_utf8(marker) == 0);         /* START HERE.txt deleted */
        assert(nk_update_portable_install_folder(portable_bin, zip, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        strcat(portable_bin, "/");                   /* with a trailing separator */
        assert(nk_update_portable_install_folder(portable_bin, zip, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        /* The executable in a folder of its own (not bin): beside that folder. */
        assert(nk_update_portable_install_folder(install, zip, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        /* Nothing beside a drive or file-system root, and never the downloads folder. */
        assert(!nk_update_portable_install_folder("E:\\bin", zip, out, sizeof(out)) && out[0] == '\0');
        assert(!nk_update_portable_install_folder("/bin/", zip, out, sizeof(out)));
        assert(!nk_update_portable_install_folder(NULL, zip, out, sizeof(out)));
        assert(!nk_update_portable_install_folder("", zip, out, sizeof(out)));
        assert(!nk_update_portable_install_folder(install, "../x.zip", out, sizeof(out)));
        assert(!nk_update_portable_install_folder(install, zip, out, 8u));
        write_file(marker);
    }

    /* A copy the Windows installer put in place has Inno's uninstaller beside bin: it
       updates through the next Setup.exe, not a ZIP. A ZIP copy never does. */
    {
        char uninstaller[NATIVE_TEST_PATH_MAX + 72];
        char other[NATIVE_TEST_PATH_MAX + 80];
        snprintf(uninstaller, sizeof(uninstaller), "%s%cunins000.exe", install, sep);
        assert(!nk_update_installed_by_setup(bin));
        write_file(uninstaller);
        assert(nk_update_installed_by_setup(bin));            /* without a trailing separator */
        snprintf(other, sizeof(other), "%s%c", bin, sep);
        assert(nk_update_installed_by_setup(other));
        assert(!nk_update_installed_by_setup(install));       /* not the bin folder */
        assert(!nk_update_installed_by_setup(NULL));
        assert(!nk_update_installed_by_setup(""));
        assert(!nk_update_installed_by_setup("bin"));
        snprintf(other, sizeof(other), "%s%cnotbin", install, sep);
        assert(!nk_update_installed_by_setup(other));
        /* The player's download and install steps refuse such a copy with a named error, and a
           check (which writes nothing) is not asked. */
        {
            NkUpdateError refused;
            memset(&refused, 'x', sizeof(refused));
            assert(nk_update_refuse_for_setup_copy(bin, &refused));
            assert(strcmp(refused.code, "UPDATE_INSTALLED_BY_SETUP") == 0);
            assert(strstr(refused.message, "Setup") != NULL);
            assert(!nk_update_refuse_for_setup_copy(install, &refused));  /* not the bin folder */
            assert(refused.code[0] == '\0');
            assert(!nk_update_refuse_for_setup_copy(NULL, &refused));
        }
    }

    {
        NkUpdateError error;
        char log_path[NATIVE_TEST_PATH_MAX + 16];
        snprintf(log_path, sizeof(log_path), "%s%cinstall.log", native_test_get_root(), sep);
#if defined(_WIN32) || defined(_WIN64)
        /* An existing folder is never written into. */
        assert(!nk_update_install("missing.zip", install, log_path, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_EXISTS") == 0);
        assert(nk_platform_file_exists(marker));
        /* The launcher offers the download exactly where install works. */
        assert(nk_update_install_supported());
#else
        assert(!nk_update_install("missing.zip", install, log_path, &error));
        assert(strcmp(error.code, "UPDATE_PLATFORM_UNSUPPORTED") == 0);
        assert(!nk_update_install_supported());
#endif
    }
    printf("[UPDATE_CHECK_TEST] install folder: PASS\n");
}

/* An install interrupted mid-unpack leaves "<target>.partial" behind; the next try must
   work without the person deleting it, and must never remove a folder Nakagawa did not
   make (#324). */
static void test_interrupted_install_staging(void) {
    char sep = nk_platform_path_separator();
    char staging[NATIVE_TEST_PATH_MAX + 48];
    char mark[NATIVE_TEST_PATH_MAX + 80];
    char half[NATIVE_TEST_PATH_MAX + 96];
    char theirs[NATIVE_TEST_PATH_MAX + 96];
    NkUpdateError error;
    snprintf(staging, sizeof(staging), "%s%cnakagawa-recomp-0.1.0-windows-x64.partial",
             native_test_get_root(), sep);
    snprintf(mark, sizeof(mark), "%s%c%s", staging, sep, NK_UPDATE_STAGING_MARK);
    snprintf(half, sizeof(half), "%s%cbin%cSDL3.dll", staging, sep, sep);
    snprintf(theirs, sizeof(theirs), "%s%cnotes.txt", staging, sep);

    /* A fresh claim makes the folder and marks it. */
    memset(&error, 'x', sizeof(error));
    assert(nk_update_claim_staging(staging, &error));
    assert(error.code[0] == '\0');
    assert(nk_platform_file_exists(mark));

    /* The unpack stopped half way: the next claim clears the folder and marks it again. */
    {
        char bin[NATIVE_TEST_PATH_MAX + 56];
        snprintf(bin, sizeof(bin), "%s%cbin", staging, sep);
        assert(nk_platform_mkdir_p(bin));
        write_file(half);
    }
    assert(nk_update_claim_staging(staging, &error));
    assert(!nk_platform_file_exists(half));
    assert(nk_platform_file_exists(mark));

#if defined(_WIN32) || defined(_WIN64)
    /* A file in the leftover is held open (a window or a scanner has it): the claim is
       refused as in use, and the mark stays, so the next try still knows the folder as
       Nakagawa's own and removes it. */
    {
        FILE *held;
        write_file(theirs);
        held = fopen(theirs, "rb");
        assert(held != NULL);
        assert(!nk_update_claim_staging(staging, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_LEFTOVER_IN_USE") == 0);
        assert(nk_platform_file_exists(mark));
        fclose(held);
        assert(nk_update_claim_staging(staging, &error));
        assert(!nk_platform_file_exists(theirs));
        assert(nk_platform_file_exists(mark));
    }

    /* A window open on the leftover folder itself: every file goes but the folder does
       not. The claim is refused as in use, and the folder is marked again, so the next
       try still removes it rather than calling it someone else's. */
    {
        HANDLE held;
        write_file(theirs);
        held = CreateFileA(staging, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
        assert(held != INVALID_HANDLE_VALUE);
        assert(!nk_update_claim_staging(staging, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_LEFTOVER_IN_USE") == 0);
        assert(!nk_platform_file_exists(theirs));
        assert(nk_platform_file_exists(mark));
        CloseHandle(held);
        assert(nk_update_claim_staging(staging, &error));
        assert(nk_platform_file_exists(mark));
    }
#endif

    /* Links never lead the removal out of the leftover: a link inside it, and the staging
       path itself as a link, go as themselves and their targets keep their files. */
    {
        char outside[NATIVE_TEST_PATH_MAX + 48];
        char outside_file[NATIVE_TEST_PATH_MAX + 64];
        char outside_mark[NATIVE_TEST_PATH_MAX + 80];
        char inner_link[NATIVE_TEST_PATH_MAX + 64];
        snprintf(outside, sizeof(outside), "%s%cnot-the-update", native_test_get_root(), sep);
        snprintf(outside_file, sizeof(outside_file), "%s%ckeep.txt", outside, sep);
        snprintf(outside_mark, sizeof(outside_mark), "%s%c%s", outside, sep, NK_UPDATE_STAGING_MARK);
        snprintf(inner_link, sizeof(inner_link), "%s%clinked", staging, sep);
        assert(nk_platform_mkdir_p(outside));
        write_file(outside_file);
        /* The leftover is marked (the claim above made it). */
        bool linked = make_dir_link(inner_link, outside);
#if !defined(_WIN32) && !defined(_WIN64)
        assert(linked);
#endif
        if (!linked) {
            printf("[UPDATE_CHECK_TEST] SKIP links: this host would not make a directory link\n");
            g_skipped++;
        } else {
            assert(nk_update_claim_staging(staging, &error));
            assert(nk_platform_path_missing(inner_link));
            assert(nk_platform_file_exists(outside_file));
            assert(nk_platform_file_exists(mark));

            /* The staging path itself a link to a folder that holds a mark and a file. */
            assert(nk_platform_remove_tree(staging, NULL));
            write_file(outside_mark);
            assert(make_dir_link(staging, outside));
            assert(nk_update_claim_staging(staging, &error));
            assert(nk_platform_file_exists(outside_file));
            assert(nk_platform_file_exists(outside_mark));
            assert(nk_platform_file_exists(mark));
#if defined(_WIN32) || defined(_WIN64)
            assert((GetFileAttributesA(staging) & FILE_ATTRIBUTE_REPARSE_POINT) == 0);
#endif
        }
        assert(nk_platform_remove_tree(outside, NULL));
    }

    /* A folder of that name without the mark is not Nakagawa's: refused, left as it is. */
    assert(nk_platform_remove_tree(staging, NULL));
    assert(nk_platform_mkdir_p(staging));
    write_file(theirs);
    assert(!nk_update_claim_staging(staging, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_LEFTOVER") == 0);
    assert(strstr(error.message, "Delete it") != NULL);
    assert(nk_platform_file_exists(theirs));
    assert(!nk_platform_file_exists(mark));
    assert(nk_platform_remove_tree(staging, NULL));

    /* No folder, no path. */
    assert(!nk_update_claim_staging(NULL, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    assert(!nk_update_claim_staging("", &error));

#if defined(_WIN32) || defined(_WIN64)
    /* Through the install itself: a marked leftover beside a new target no longer stops
       it; the unpack of a missing ZIP fails next, and removes the staging folder. */
    {
        char target[NATIVE_TEST_PATH_MAX + 40];
        char log_path[NATIVE_TEST_PATH_MAX + 24];
        snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.1.0-windows-x64",
                 native_test_get_root(), sep);
        snprintf(log_path, sizeof(log_path), "%s%cinstall-retry.log", native_test_get_root(), sep);
        assert(nk_update_claim_staging(staging, &error));
        assert(!nk_update_install("missing.zip", target, log_path, &error));
        assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
        assert(nk_platform_path_missing(staging));
        assert(nk_platform_path_missing(target));
        /* An unmarked folder still stops it, untouched. */
        assert(nk_platform_mkdir_p(staging));
        write_file(theirs);
        assert(!nk_update_install("missing.zip", target, log_path, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_LEFTOVER") == 0);
        assert(nk_platform_file_exists(theirs));
        assert(nk_platform_remove_tree(staging, NULL));
    }
#endif
    printf("[UPDATE_CHECK_TEST] interrupted install staging: PASS\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* One file of a synthetic ustar archive (Windows' tar.exe reads it whatever the
   file is called): a 512-byte header, then the bytes padded to 512. */
static void tar_add(FILE *archive, const char *name, const char *bytes) {
    unsigned char header[512];
    size_t size = strlen(bytes);
    unsigned sum = 0;
    static const unsigned char zeros[512];
    memset(header, 0, sizeof(header));
    assert(strlen(name) < 100);
    memcpy(header, name, strlen(name));
    memcpy(header + 100, "0000644", 7);
    memcpy(header + 108, "0000000", 7);
    memcpy(header + 116, "0000000", 7);
    snprintf((char *)header + 124, 12, "%011o", (unsigned)size);
    memcpy(header + 136, "00000000000", 11);
    memset(header + 148, ' ', 8);
    header[156] = '0';
    memcpy(header + 257, "ustar", 6);
    memcpy(header + 263, "00", 2);
    for (size_t i = 0; i < sizeof(header); i++) sum += header[i];
    snprintf((char *)header + 148, 8, "%06o", sum);
    header[155] = ' ';
    assert(fwrite(header, 1, sizeof(header), archive) == sizeof(header));
    assert(fwrite(bytes, 1, size, archive) == size);
    if (size % 512u) {
        assert(fwrite(zeros, 1, 512u - size % 512u, archive) == 512u - size % 512u);
    }
}

/* A release archive at path holding the player, a file with two dots in its name,
   and a SHA256SUMS.txt that lists both, then extra_line when it is not NULL. */
static void write_release_archive(const char *path, const char *extra_line) {
    static const char digest[] =
        "0000000000000000000000000000000000000000000000000000000000000000";
    char sums[2048];
    static const unsigned char end[1024];
    FILE *archive = nk_fopen_utf8(path, "wb");
    assert(archive);
    snprintf(sums, sizeof(sums), "%s  bin/nakagawa_player.exe\r\n%s *licenses/notes..txt\r\n%s",
             digest, digest, extra_line ? extra_line : "");
    tar_add(archive, "bin/nakagawa_player.exe", "synthetic player\n");
    tar_add(archive, "licenses/notes..txt", "synthetic notes\n");
    tar_add(archive, "SHA256SUMS.txt", sums);
    assert(fwrite(end, 1, sizeof(end), archive) == sizeof(end));
    fclose(archive);
}

/* SHA256SUMS.txt names are read as paths: dots inside a file name are a name, a
   component of dots alone is refused, and a line too long for the buffer is a path
   too long for the folder, never a file the unpack left out. */
static void test_install_listed_names(void) {
    char sep = nk_platform_path_separator();
    char archive[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char notes[NATIVE_TEST_PATH_MAX + 80];
    char log_path[NATIVE_TEST_PATH_MAX + 24];
    char long_line[1200];
    NkUpdateError error;
    snprintf(archive, sizeof(archive), "%s%crelease.zip", native_test_get_root(), sep);
    snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.2.0-windows-x64",
             native_test_get_root(), sep);
    snprintf(notes, sizeof(notes), "%s%clicenses%cnotes..txt", target, sep, sep);
    snprintf(log_path, sizeof(log_path), "%s%cinstall-names.log", native_test_get_root(), sep);

    write_release_archive(archive, NULL);
    assert(nk_update_install(archive, target, log_path, &error));
    assert(error.code[0] == '\0');
    assert(nk_platform_file_exists(notes));
    assert(nk_platform_remove_tree(target, NULL));

    write_release_archive(archive,
                          "0000000000000000000000000000000000000000000000000000000000000000"
                          "  licenses/../SHA256SUMS.txt\r\n");
    assert(!nk_update_install(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0);
    assert(strstr(error.message, "licenses/../SHA256SUMS.txt") != NULL);
    assert(nk_platform_path_missing(target));

    memset(long_line, 'a', sizeof(long_line));
    memcpy(long_line, "0000000000000000000000000000000000000000000000000000000000000000  ", 66);
    memcpy(long_line + sizeof(long_line) - 3, "\r\n", 3);
    write_release_archive(archive, long_line);
    assert(!nk_update_install(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    assert(strstr(error.message, "too long") != NULL);
    assert(strstr(error.message, "SHA256SUMS.txt") == NULL);
    assert(nk_platform_path_missing(target));
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] install listed names: PASS\n");
}
#endif

int main(void) {
    native_test_create_root("update-check");
    native_test_isolate_user_data_roots();
    test_versions();
    test_recorded_release_list();
    test_synthetic_release_lists();
    test_short_notes();
    test_checksums();
    test_signatures();
    test_check_failures();
    test_download();
    test_install_folder();
    test_interrupted_install_staging();
#if defined(_WIN32) || defined(_WIN64)
    test_install_listed_names();
#endif
    free_minisig2_cache();
    if (g_skipped) {
        printf("[UPDATE_CHECK_TEST] all others: PASS, %d case(s) SKIPPED\n", g_skipped);
        return 77;
    }
    printf("[UPDATE_CHECK_TEST] all: PASS\n");
    return 0;
}
