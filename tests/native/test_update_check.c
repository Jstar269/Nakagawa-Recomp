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
 * update-signing keys and verify nothing outside this test. test_published_release checks
 * what those keys did sign, the published v0.1.0 checksum, with the public keys the build
 * embeds. Real minisign output and NIST's SLH-DSA vectors are checked in
 * tests/native/test_nk_sig.c. */

#if defined(__linux__) && !defined(__ANDROID__)
/* unshare(CLONE_NEWUSER): the Linux install run as a user namespace's root (#5102). */
#define _GNU_SOURCE
#endif
#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "update_check.h"
#include "nk_platform.h"
#include "native_test_isolation.h"
#include "nk_shared_helpers.h"   /* NkSha256 */
#include "nk_achievements.h"     /* NK_ACH_USER_AGENT_MAX */
#include "monocypher.h"
#include "monocypher-ed25519.h"

#ifndef NK_SIG_TEST_SIGNER
#error "build this test with -DNK_SIG_TEST_SIGNER (its nk_sig.c too): it signs with TEST-ONLY keys"
#endif

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <bcrypt.h>   /* the download's SHA-256 before #5102, compared below */
#else
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__linux__) && !defined(__ANDROID__)
#include <fcntl.h>
#include <sched.h>
#include <sys/wait.h>
#endif

/* A case the host could not run: main then exits 77, which the Makefile reports as
   SKIP, never as a pass. */
static int g_skipped = 0;

#define RECORDED_ZIP_SHA256 "032afce5b9b4713e6c4fa065c299f72ab732f59967624cffc25484f83516ab9f"
/* The v0.0.1 ZIP's published .sha256 asset, byte for byte. */
static const char k_recorded_checksum[] =
    RECORDED_ZIP_SHA256 "  nakagawa-recomp-0.0.1-windows-x64.zip\r\n";

/* The release lists below name the Windows ZIP: a Windows player's target, given on every
   host so the same answers are read the same way wherever the test runs. */
static const NkUpdateTarget k_windows = { NK_UPDATE_PLATFORM_WINDOWS_X64,
                                          NK_UPDATE_CHANNEL_EARLY_RELEASE };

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
    int http_status;         /* with reachable false: the error GitHub answered with, or 0 */
    bool misdeclared;        /* Content-Length says declared_length, not size */
    size_t declared_length;
    const char *remove_on_close;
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
    FakeNet *net = (FakeNet *)context;
    net->closes++;
    if (net->open->remove_on_close) assert(nk_remove_utf8(net->open->remove_on_close) == 0);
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
        if (!answer->reachable) {
            response->http_status = answer->http_status;
            return false;
        }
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
    /* Older players and pre-release builds see the full release as newer. */
    assert(compare("0.0.4", "v0.1.0") < 0);
    assert(compare("0.1.0-dev", "v0.1.0") < 0);
    assert(compare("0.1.0-rc.1", "v0.1.0") < 0);
    assert(compare("0.1.0", "v0.1.0") == 0);
    /* A build from main after v0.1.0 ranks above that release and below the next one. */
    assert(compare("0.1.1-dev", "v0.1.0") > 0);
    assert(compare("0.1.1-dev", "v0.1.1") < 0);
    printf("[UPDATE_CHECK_TEST] versions: PASS\n");
}

/* ---- The recorded release list --------------------------------------------------- */

/* json with its one `"prerelease": true` made `"prerelease": false`, in a new buffer. */
static char *as_full_release(const char *json, size_t length, size_t *out_length) {
    static const char flag[] = "\"prerelease\": true";
    static const char full[] = "\"prerelease\": false";
    const char *at = strstr(json, flag);
    size_t head;
    char *out;
    assert(at && !strstr(at + 1, flag));
    head = (size_t)(at - json);
    *out_length = length - (sizeof(flag) - 1) + (sizeof(full) - 1);
    out = (char *)malloc(*out_length + 1);
    assert(out);
    memcpy(out, json, head);
    memcpy(out + head, full, sizeof(full) - 1);
    memcpy(out + head + sizeof(full) - 1, at + sizeof(flag) - 1, length - head - (sizeof(flag) - 1));
    out[*out_length] = '\0';
    return out;
}

static void test_recorded_release_list(void) {
    size_t recorded_length = 0;
    size_t length = 0;
    char *recorded = read_fixture("tests/fixtures/update_check/github_releases_20261028.json",
                                  &recorded_length);
    char *json;
    NkUpdateRelease release;
    NkUpdateError error;
    /* v0.0.1 is a GitHub pre-release, which the Early Release channel never offers. */
    assert(!nk_update_parse_releases(&k_windows, recorded, recorded_length, &release, &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    /* Read as a full release, as an Early Release is published. */
    json = as_full_release(recorded, recorded_length, &length);
    free(recorded);
    assert(nk_update_parse_releases(&k_windows, json, length, &release, &error));
    assert(strcmp(release.tag, "v0.0.1") == 0);
    assert(strcmp(release.version, "0.0.1") == 0);
    assert(!release.prerelease);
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
            assert(nk_update_check(&k_windows, fake_open, &net, versions[i], &result, &error));
            assert(result.newer == newer[i]);
            assert(strcmp(result.newest.tag, "v0.0.1") == 0);
            assert(net.request_count == 1 && net.closes == 1);
            assert(strcmp(net.requested[0], "https://api.github.com/repos/Jstar269/"
                                            "nakagawa-recomp/releases/latest") == 0);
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
    return nk_update_parse_releases(&k_windows, json, strlen(json), release, error);
}

static void test_synthetic_release_lists(void) {
    NkUpdateRelease release;
    NkUpdateError error;
    /* The newest by version wins, whatever the order; drafts and tags that are
       not versions are skipped. */
    assert(parse("[{\"tag_name\":\"v0.0.1\",\"html_url\":\"" PAGE "v0.0.1\",\"assets\":[]},"
                 "{\"tag_name\":\"v0.0.3\",\"draft\":true,\"html_url\":\"" PAGE "v0.0.3\"},"
                 "{\"tag_name\":\"nightly\",\"html_url\":\"https://example.com/\"},"
                 "{\"tag_name\":\"v0.0.2-rc.1\",\"prerelease\":false,\"html_url\":\"" PAGE
                 "v0.0.2-rc.1\",\"body\":\"## Notes\\n\\nSecond **candidate**.\","
                 "\"assets\":[{\"name\":\"nakagawa-recomp-0.0.2-rc.1-windows-x64.zip\","
                 "\"state\":\"uploaded\",\"size\":10,\"browser_download_url\":\"" DOWNLOAD
                 "v0.0.2-rc.1/nakagawa-recomp-0.0.2-rc.1-windows-x64.zip\"}]}]",
                 &release, &error));
    assert(strcmp(release.tag, "v0.0.2-rc.1") == 0 && !release.prerelease);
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

/* ---- Targets: the file each platform takes (#5102) ------------------------------- */

/* One uploaded asset of release v<version>, named as tools/stage_install.py names them. */
#define ASSET(version, file)                                                              \
    "{\"name\":\"nakagawa-recomp-" version "-" file "\",\"state\":\"uploaded\",\"size\":10,"  \
    "\"browser_download_url\":\"" DOWNLOAD "v" version "/nakagawa-recomp-" version "-" file "\"}"

/* A release with every platform's file and checksum, the Windows installer and the
   prerequisite sources beside them. */
static const char k_every_platform[] =
    "[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":["
    ASSET("1.0.0", "windows-x64-setup.exe") "," ASSET("1.0.0", "prerequisite-sources.zip") ","
    ASSET("1.0.0", "android-arm64.apk") "," ASSET("1.0.0", "android-arm64.apk.sha256") ","
    ASSET("1.0.0", "linux-x64.tar.gz") "," ASSET("1.0.0", "linux-x64.tar.gz.sha256") ","
    ASSET("1.0.0", "windows-x64.zip") "," ASSET("1.0.0", "windows-x64.zip.sha256") "]}]";

/* A release with the Linux archive only. */
static const char k_linux_only[] =
    "[{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"assets\":["
    ASSET("1.0.0", "linux-x64.tar.gz") "," ASSET("1.0.0", "linux-x64.tar.gz.sha256") "]}]";

static void test_release_targets(void) {
    static const struct {
        NkUpdatePlatform platform;
        const char *file;
    } platforms[] = {
        { NK_UPDATE_PLATFORM_WINDOWS_X64, "nakagawa-recomp-1.0.0-windows-x64.zip" },
        { NK_UPDATE_PLATFORM_LINUX_X64, "nakagawa-recomp-1.0.0-linux-x64.tar.gz" },
        { NK_UPDATE_PLATFORM_ANDROID_ARM64, "nakagawa-recomp-1.0.0-android-arm64.apk" },
    };
    NkUpdateRelease release;
    NkUpdateError error;
    char name[128];
    char url[256];
    for (size_t i = 0; i < sizeof(platforms) / sizeof(platforms[0]); i++) {
        NkUpdateTarget target = { platforms[i].platform, NK_UPDATE_CHANNEL_EARLY_RELEASE };
        assert(nk_update_asset_name(platforms[i].platform, "1.0.0", name, sizeof(name)));
        assert(strcmp(name, platforms[i].file) == 0);
        /* Each target takes its own platform's file and checksum, and no other. */
        assert(nk_update_parse_releases(&target, k_every_platform, strlen(k_every_platform),
                                        &release, &error));
        assert(strcmp(release.tag, "v1.0.0") == 0);
        assert(release.has_zip && release.has_checksum);
        assert(strcmp(release.zip_name, platforms[i].file) == 0);
        snprintf(url, sizeof(url), DOWNLOAD "v1.0.0/%s", platforms[i].file);
        assert(strcmp(release.zip_url, url) == 0);
        snprintf(url, sizeof(url), DOWNLOAD "v1.0.0/%s.sha256", platforms[i].file);
        assert(strcmp(release.checksum_url, url) == 0);
        /* A release without this platform's file is still the newest one, with its page
           and no download. */
        assert(nk_update_parse_releases(&target, k_linux_only, strlen(k_linux_only), &release,
                                        &error));
        assert(strcmp(release.tag, "v1.0.0") == 0);
        assert(release.has_zip == (platforms[i].platform == NK_UPDATE_PLATFORM_LINUX_X64));
        assert(release.has_checksum == release.has_zip);
    }
    /* A platform no release builds for: the newest release, never a file. */
    {
        NkUpdateTarget none = { NK_UPDATE_PLATFORM_NONE, NK_UPDATE_CHANNEL_EARLY_RELEASE };
        assert(nk_update_parse_releases(&none, k_every_platform, strlen(k_every_platform),
                                        &release, &error));
        assert(strcmp(release.tag, "v1.0.0") == 0 && !release.has_zip && !release.has_checksum);
        assert(release.zip_name[0] == '\0' && release.zip_url[0] == '\0');
    }
    /* No name without a platform, a version, a version that is a tag's, or the room. */
    memset(name, 'X', sizeof(name));
    assert(!nk_update_asset_name(NK_UPDATE_PLATFORM_NONE, "1.0.0", name, sizeof(name)));
    assert(name[0] == '\0');
    assert(!nk_update_asset_name(NK_UPDATE_PLATFORM_LINUX_X64, NULL, name, sizeof(name)));
    assert(!nk_update_asset_name(NK_UPDATE_PLATFORM_LINUX_X64, "", name, sizeof(name)));
    assert(!nk_update_asset_name(NK_UPDATE_PLATFORM_LINUX_X64, "1.0.0/../x", name, sizeof(name)));
    assert(name[0] == '\0');
    assert(!nk_update_asset_name(NK_UPDATE_PLATFORM_WINDOWS_X64, "1.0.0", name,
                                 sizeof("nakagawa-recomp-1.0.0-windows-x64.zip") - 1));
    assert(name[0] == '\0');
    assert(nk_update_asset_name(NK_UPDATE_PLATFORM_WINDOWS_X64, "1.0.0", name,
                                sizeof("nakagawa-recomp-1.0.0-windows-x64.zip")));
    /* This build's own target, which a NULL target means. */
    {
        NkUpdateTarget host = nk_update_host_target();
        NkUpdatePlatform expected = NK_UPDATE_PLATFORM_NONE;
#if (defined(_WIN32) || defined(_WIN64)) && (defined(__x86_64__) || defined(_M_X64))
        expected = NK_UPDATE_PLATFORM_WINDOWS_X64;
#elif defined(__ANDROID__) && defined(__aarch64__)
        expected = NK_UPDATE_PLATFORM_ANDROID_ARM64;
#elif defined(__linux__) && !defined(__ANDROID__) && defined(__x86_64__)
        expected = NK_UPDATE_PLATFORM_LINUX_X64;
#endif
        assert(host.platform == expected);
        assert(host.channel == NK_UPDATE_CHANNEL_EARLY_RELEASE);
        assert(nk_update_parse_releases(NULL, k_every_platform, strlen(k_every_platform),
                                        &release, &error));
        assert(release.has_zip == (expected != NK_UPDATE_PLATFORM_NONE));
        if (release.has_zip) {
            assert(nk_update_asset_name(expected, "1.0.0", name, sizeof(name)));
            assert(strcmp(release.zip_name, name) == 0);
        }
    }
    printf("[UPDATE_CHECK_TEST] release file per platform: PASS\n");
}

/* ---- Nightly versions: never offered to an Early Release player (#5102) ----------- */

static bool date_stamped(const char *text) {
    NkSemver version;
    assert(nk_semver_parse(text, &version));
    return nk_semver_is_date_stamped(&version);
}

static void test_nightly_versions(void) {
    static const char *const dated[] = {
        "0.1.1-20261225", "v0.1.1-20261225", "0.2.0-nightly.20261231", "1.0.0-20260101.2",
        "0.1.1-20261225+build.4"
    };
    static const char *const undated[] = {
        "0.1.0", "0.1.1-rc.1", "0.1.1-dev", "0.1.1-2026122", "0.1.1-202612250",
        "0.1.1-20261325", "0.1.1-20261200", "0.1.1-20261232", "0.1.1-20260001",
        "0.1.1-x20261225", "0.1.1-rc.20261325", "20261225.0.0"
    };
    NkUpdateRelease release;
    NkUpdateError error;
    for (size_t i = 0; i < sizeof(dated) / sizeof(dated[0]); i++) assert(date_stamped(dated[i]));
    for (size_t i = 0; i < sizeof(undated) / sizeof(undated[0]); i++) {
        assert(!date_stamped(undated[i]));
    }
    assert(!nk_semver_is_date_stamped(NULL));
    /* Decision on #5102: Nightlies are GitHub pre-releases. Every pre-release is skipped,
       whatever its name, including the names the date test misses (a hyphen inside the
       identifier, no separator, a date in the build metadata); the full release is offered,
       wherever it stands in the list. */
    {
        static const char nightlies[] =
            "{\"tag_name\":\"v0.2.0-nightly-20261231\",\"prerelease\":true,\"html_url\":\"" PAGE
            "v0.2.0-nightly-20261231\"},"
            "{\"tag_name\":\"v0.1.1-20261225-1\",\"prerelease\":true,\"html_url\":\"" PAGE
            "v0.1.1-20261225-1\"},"
            "{\"tag_name\":\"v1.0.0-rc20261225\",\"prerelease\":true,\"html_url\":\"" PAGE
            "v1.0.0-rc20261225\"},"
            "{\"tag_name\":\"v0.1.1+20261225\",\"prerelease\":true,\"html_url\":\"" PAGE
            "v0.1.1+20261225\"},"
            "{\"tag_name\":\"v0.1.2-rc.1\",\"prerelease\":true,\"html_url\":\"" PAGE "v0.1.2-rc.1\"}";
        static const char full[] =
            "{\"tag_name\":\"v0.1.0\",\"prerelease\":false,\"html_url\":\"" PAGE "v0.1.0\"}";
        char list[2048];
        static const NkUpdateTarget stray = { NK_UPDATE_PLATFORM_WINDOWS_X64,
                                              (NkUpdateChannel)7 };
        assert(!date_stamped("v0.2.0-nightly-20261231") && !date_stamped("v0.1.1-20261225-1") &&
               !date_stamped("v1.0.0-rc20261225") && !date_stamped("v0.1.1+20261225"));
        snprintf(list, sizeof(list), "[%s,%s]", nightlies, full);
        assert(parse(list, &release, &error));
        assert(strcmp(release.tag, "v0.1.0") == 0 && !release.prerelease);
        snprintf(list, sizeof(list), "[%s,%s]", full, nightlies);
        assert(parse(list, &release, &error));
        assert(strcmp(release.tag, "v0.1.0") == 0);
        /* A channel value that is not one reads as Early Release: no Nightly. */
        assert(nk_update_parse_releases(&stray, list, strlen(list), &release, &error));
        assert(strcmp(release.tag, "v0.1.0") == 0);
        /* Pre-releases only: no release for this player. */
        snprintf(list, sizeof(list), "[%s]", nightlies);
        assert(!parse(list, &release, &error) && strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    }
    /* The second guard: a date-stamped name published as a full release is still a
       Nightly's. By SemVer v0.1.1-20261225 is newer than v0.1.0; v0.1.0 is offered. */
    assert(parse("[{\"tag_name\":\"v0.1.1-20261225\",\"prerelease\":false,\"html_url\":\"" PAGE
                 "v0.1.1-20261225\"},{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"}]",
                 &release, &error));
    assert(strcmp(release.tag, "v0.1.0") == 0);
    /* Full releases otherwise count, a release candidate published as one included. */
    assert(parse("[{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"},"
                 "{\"tag_name\":\"v0.2.0-nightly.20261231\",\"html_url\":\"" PAGE
                 "v0.2.0-nightly.20261231\"},{\"tag_name\":\"v0.1.1-rc.1\",\"prerelease\":false,"
                 "\"html_url\":\"" PAGE "v0.1.1-rc.1\"}]", &release, &error));
    assert(strcmp(release.tag, "v0.1.1-rc.1") == 0);
    assert(parse("[{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"},"
                 "{\"tag_name\":\"v0.1.1\",\"prerelease\":false,\"html_url\":\"" PAGE "v0.1.1\"}]",
                 &release, &error));
    assert(strcmp(release.tag, "v0.1.1") == 0);
    /* Nightlies only: no release for this player. */
    assert(!parse("[{\"tag_name\":\"v0.1.1-20261225\",\"html_url\":\"" PAGE "v0.1.1-20261225\"}]",
                  &release, &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    /* A Nightly's page outside this repository still fails the whole answer closed. */
    assert(!parse("[{\"tag_name\":\"v0.1.1-20261225\",\"html_url\":\"https://example.com/\"},"
                  "{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    /* #5119: the page check runs before the pre-release skip too, so a pre-release whose page is
       outside this repository fails the whole answer closed, like a date-named one. */
    assert(!parse("[{\"tag_name\":\"v0.1.2-rc.1\",\"prerelease\":true,"
                  "\"html_url\":\"https://example.com/\"},"
                  "{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"}]", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    /* #5119: only false makes a full release. null, the string "true", 1 and even the string
       "false" are read as a pre-release and skipped; an entry without the field is a full one. */
    {
        static const char *const odd[] = { "null", "\"true\"", "1", "\"false\"", "0", "{}" };
        char list[512];
        for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
            snprintf(list, sizeof(list),
                     "[{\"tag_name\":\"v0.1.2\",\"prerelease\":%s,\"html_url\":\"" PAGE
                     "v0.1.2\"},{\"tag_name\":\"v0.1.0\",\"prerelease\":false,\"html_url\":\""
                     PAGE "v0.1.0\"}]", odd[i]);
            assert(parse(list, &release, &error));
            assert(strcmp(release.tag, "v0.1.0") == 0);
        }
        assert(parse("[{\"tag_name\":\"v0.1.2\",\"html_url\":\"" PAGE "v0.1.2\"},"
                     "{\"tag_name\":\"v0.1.0\",\"prerelease\":false,\"html_url\":\"" PAGE
                     "v0.1.0\"}]", &release, &error));
        assert(strcmp(release.tag, "v0.1.2") == 0);
    }
    /* The check: a v0.1.0 player sees no newer release while a Nightly is the newest. */
    {
        static const char list[] =
            "[{\"tag_name\":\"v0.1.1-20261225\",\"html_url\":\"" PAGE "v0.1.1-20261225\"},"
            "{\"tag_name\":\"v0.1.0\",\"html_url\":\"" PAGE "v0.1.0\"}]";
        FakeNet net;
        NkUpdateCheckResult result;
        memset(&net, 0, sizeof(net));
        add_answer(&net, NK_UPDATE_RELEASES_URL, list, strlen(list));
        assert(nk_update_check(&k_windows, fake_open, &net, "0.1.0", &result, &error));
        assert(!result.newer && strcmp(result.newest.tag, "v0.1.0") == 0);
    }
    printf("[UPDATE_CHECK_TEST] Nightly versions: PASS\n");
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
        assert(strstr(error.message, "release page") == NULL);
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
    assert(!nk_update_check(NULL, fake_open, &net, "0.0.1", &result, &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    assert(strcmp(error.title, "Couldn't reach GitHub") == 0);
    assert(net.request_count == 1);   /* no retry */
    /* A redirect to another host. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_UPDATE_RELEASES_URL, big, 2);
    net.answers[0].final_url = "https://example.com/releases";
    assert(!nk_update_check(NULL, fake_open, &net, "0.0.1", &result, &error));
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
            assert(!nk_update_check(NULL, fake_open, &net, "0.0.1", &result, &error));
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
        assert(!nk_update_check(NULL, fake_open, &net, "0.0.1", &result, &error));
        assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0 && net.closes == 1);
    }
    /* An answer larger than any release list. */
    memset(&net, 0, sizeof(net));
    {
        size_t size = NK_UPDATE_MAX_RELEASES_BYTES + 1u;
        unsigned char *huge = (unsigned char *)calloc(size, 1);
        assert(huge);
        add_answer(&net, NK_UPDATE_RELEASES_URL, huge, size);
        assert(!nk_update_check(NULL, fake_open, &net, "0.0.1", &result, &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.closes == 1);
        free(huge);
    }
    /* A build without a comparable version asks nothing. */
    memset(&net, 0, sizeof(net));
    assert(!nk_update_check(NULL, fake_open, &net, "dev", &result, &error));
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

static void assert_finished_download(const char *path) {
    char saved[8] = { 0 };
    FILE *file = nk_fopen_utf8(path, "rb");
    assert(file && fread(saved, 1, sizeof(saved), file) == 5);
    fclose(file);
    assert(memcmp(saved, "hello", 5) == 0);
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
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_CHECKSUM_MISSING") == 0 && net.request_count == 0);
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    release.has_checksum = true;
    release.has_signature = false;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && net.request_count == 0);
    release.has_signature = true;
    release.has_signature_pq = false;   /* signed the classic way only */
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_SIGNATURE_MISSING") == 0 && net.request_count == 0);
    assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    release.has_signature_pq = true;
    assert(!nk_update_download(fake_open, &net, &release, NULL, downloads, NULL, NULL, zip,
                               sizeof(zip), NULL, &error));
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
        NkUpdateArchiveIdentity identity;
        bool ok = nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                     NULL, zip, sizeof(zip), &identity, &error);
        assert(identity.size_bytes == 5u);
        assert(strncmp(identity.sha256, k_good_checksum, 64) == 0 && identity.sha256[64] == '\0');
        assert(net.request_count == 4);
        assert(strcmp(net.requested[0], release.checksum_url) == 0);
        assert(strcmp(net.requested[1], release.signature_url) == 0);
        assert(strcmp(net.requested[2], release.signature_pq_url) == 0);
        assert(strcmp(net.requested[3], release.zip_url) == 0);
        for (size_t i = 0; i < 4; i++) {
            assert(strcmp(net.hosts[i], "github.com;release-assets.githubusercontent.com") == 0);
        }
        /* On every host (#5102): the download's SHA-256 is the project's own, so a given
           transport's download is verified and kept off Windows too. */
        assert(ok && strcmp(zip, expected_zip) == 0);
        assert_finished_download(zip);

        /* #6397: cancel a second download after it has written to the partial file. */
        int calls = 0;
        net.request_count = 0;
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads,
                                   stop_download, &calls, zip, sizeof(zip), &identity, &error));
        assert(calls == 1 && strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0);
        assert(!zip[0] && !identity.size_bytes && !identity.sha256[0]);
        assert_finished_download(expected_zip);
        char partial[NATIVE_TEST_PATH_MAX + 200];
        snprintf(partial, sizeof(partial), "%s.part", expected_zip);
        assert(nk_platform_path_missing(partial));

        net.request_count = 0;
        assert(nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                  NULL, zip, sizeof(zip), &identity, &error));
        assert(net.request_count == 4 && strcmp(zip, expected_zip) == 0);
        assert_finished_download(zip);
    }

    /* A tampered checksum file under a good signature: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, wrong, strlen(wrong));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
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
                               zip, sizeof(zip), NULL, &error));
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
                                   zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 && net.request_count == 3);
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, stranger_sig2, strlen(stranger_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_UNKNOWN_KEY") == 0 && net.request_count == 3);
        assert(zip[0] == '\0');
    }

    /* The .minisig listed but gone (offline at it): no ZIP is asked for. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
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
                                   zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.request_count == 2);
        free(huge);
    }

    /* The .minisig2 listed but gone (offline at it): no ZIP is asked for. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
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
                                   zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0 && net.request_count == 3);
        free(huge);
    }

    /* A bad replacement also leaves the earlier download intact, never trusted. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, wrong, strlen(wrong));
    add_answer(&net, release.signature_url, wrong_sig, strlen(wrong_sig));
    add_answer(&net, release.signature_pq_url, wrong_sig2, strlen(wrong_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0);
    assert(zip[0] == '\0');
    assert_finished_download(expected_zip);
    assert(nk_remove_utf8(expected_zip) == 0);
    {
        char partial[NATIVE_TEST_PATH_MAX + 200];
        snprintf(partial, sizeof(partial), "%s.part", expected_zip);
        assert(!nk_platform_file_exists(partial));
    }

    /* #5411: a folder stands where the ZIP's .part file belongs, so the download cannot be
       saved. The shared download's DISK_WRITE_FAILED shows the updater's own save card, not
       the build tools sentence that comes with it. */
    for (int full = 0; full < 2; full++) {
        char partial[NATIVE_TEST_PATH_MAX + 200];
        snprintf(partial, sizeof(partial), "%s.part", expected_zip);
        if (!full) {
            assert(nk_platform_mkdir_p(partial));
        } else {
            /* /dev/full answers every write as a full disk does. */
#if defined(__linux__)
            if (access("/dev/full", W_OK) != 0)
#endif
            {
                printf("[UPDATE_CHECK_TEST] SKIP: no /dev/full for the full disk\n");
                break;
            }
#if defined(__linux__)
            assert(symlink("/dev/full", partial) == 0);
#endif
        }
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                                   zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_SAVE_FAILED") == 0 && net.request_count == 4);
        assert(!strcmp(error.message, full
            ? "There isn't enough space for the update. Free some up, then try again."
            : "Nakagawa couldn't save the update on this device. Try again, or get it from the release page."));
        assert(full ? !nk_platform_file_exists(partial) : nk_platform_remove_empty_dir(partial));
    }

    /* #5102: the file disappears as the transport closes, before Install is offered. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    net.answers[3].remove_on_close = expected_zip;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(!zip[0] && strcmp(error.code, "UPDATE_DOWNLOAD_REMOVED") == 0);
    if (nk_platform_host_kind() != NK_HOST_WINDOWS) {
        assert(!strcmp(error.message, "The download is no longer on this device. Download it again."));
    }

    /* A bad size stops the shared downloader before it requests the file. */
    net.request_count = 0;
    release.zip_size = 0;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(!zip[0] && net.request_count == 3);
    assert(strcmp(error.code, "UPDATE_DOWNLOAD_FAILED") == 0);
    assert(!strcmp(error.message,
                   "Nakagawa couldn't check the download, so nothing was installed. Try again later."));
    release.zip_size = 5;

    /* The checksum file redirected off GitHub: stop before the signature. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    net.answers[0].final_url = "https://example.com/sums";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 1);
    /* The signature redirected off GitHub: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    net.answers[1].final_url = "https://example.com/sig";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 2);
    /* The .minisig2 redirected off GitHub: stop before the ZIP. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    net.answers[2].final_url = "https://example.com/sig2";
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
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
                                       NULL, zip, sizeof(zip), NULL, &error));
            assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0 && net.request_count == 1);
            memset(&net, 0, sizeof(net));
            add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
            add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
            add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
            add_answer(&net, release.zip_url, "hello", 5);
            net.answers[3].final_url = disguised[i];
            assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                       NULL, zip, sizeof(zip), NULL, &error));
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
                                       NULL, zip, sizeof(zip), NULL, &error));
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
                                   stop_download, &calls, zip, sizeof(zip), NULL, &error));
        assert(calls == 1);
        assert(strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0);
        assert(zip[0] == '\0');
        assert_nothing_left(expected_zip);
    }

    /* Offline at the checksum: the clear offline card. */
    memset(&net, 0, sizeof(net));
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    /* GitHub refuses one of the four files (#5568): never the offline card, nothing asked
       after it and nothing kept. */
    for (size_t refused = 0; refused < 4u; refused++) {
        memset(&net, 0, sizeof(net));
        add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
        add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
        add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
        add_answer(&net, release.zip_url, "hello", 5);
        net.answers[refused].reachable = false;
        net.answers[refused].http_status = 429;
        assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL,
                                   NULL, zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_GITHUB_REFUSED") == 0);
        assert(strcmp(error.detail, "HTTP 429") == 0);
        assert(net.request_count == refused + 1u && zip[0] == '\0');
        assert_nothing_left(expected_zip);
    }
    /* The release file behind a proxy that asks for a sign-in: the same card as for the check. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_good_checksum, strlen(k_good_checksum));
    add_answer(&net, release.signature_url, good_sig, strlen(good_sig));
    add_answer(&net, release.signature_pq_url, good_sig2, strlen(good_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    net.answers[3].reachable = false;
    net.answers[3].http_status = 407;
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_PROXY_SIGN_IN") == 0 && zip[0] == '\0');
    assert(strcmp(error.detail, "HTTP 407 (proxy sign-in)") == 0);
    assert_nothing_left(expected_zip);
    /* The four failures after which the player offers no release page, and no other. */
    assert(nk_update_error_distrusts_release("UPDATE_SIGNATURE_INVALID"));
    assert(nk_update_error_distrusts_release("UPDATE_SIGNATURE_UNKNOWN_KEY"));
    assert(nk_update_error_distrusts_release("UPDATE_HASH_MISMATCH"));
    assert(nk_update_error_distrusts_release("UPDATE_CHECKSUM_CONFLICT"));
    assert(!nk_update_error_distrusts_release("UPDATE_CHECKSUM_WRONG_FILE"));
    assert(!nk_update_error_distrusts_release("UPDATE_SIGNATURE_UNREADABLE"));
    assert(!nk_update_error_distrusts_release("UPDATE_OFFLINE"));
    assert(!nk_update_error_distrusts_release("") && !nk_update_error_distrusts_release(NULL));
    /* Only a download that was checked again is one to unpack by hand. */
    assert(nk_update_error_leaves_checked_download("UPDATE_UNPACK_FAILED"));
    assert(nk_update_error_leaves_checked_download("UPDATE_INSTALL_INCOMPLETE"));
    assert(!nk_update_error_leaves_checked_download("UPDATE_HASH_MISMATCH"));
    assert(!nk_update_error_leaves_checked_download("UPDATE_DOWNLOAD_REMOVED"));
    assert(!nk_update_error_leaves_checked_download("UPDATE_INSTALL_ARCHIVE_UNVERIFIED"));
    printf("[UPDATE_CHECK_TEST] download verification: PASS\n");
}

/* ---- The first signed release ----------------------------------------------------- */

/* v0.1.0's Windows checksum file and its two signatures, byte for byte as they stand beside the ZIP
   on https://github.com/Jstar269/Nakagawa-Recomp/releases/tag/v0.1.0 (#4978). The minisign program
   made them with the owner's update-signing keys, whose public halves this build embeds. After
   a key change, the first release signed with the new key takes their place
   (docs/RELEASE_SIGNING.md). */
#define V010_ZIP_NAME "nakagawa-recomp-0.1.0-windows-x64.zip"
#define V010_ZIP_SHA256 "f25c6be089c7c48baaa7e789efab895508dbdeca5c25d2a2d5e44725568b55d4"
#define V010_TRUSTED_COMMENT "trusted comment: nakagawa-recomp 0.1.0 windows-x64 zip checksum\n"
static const char k_v010_checksum[] = V010_ZIP_SHA256 "  " V010_ZIP_NAME "\r\n";
static const char k_v010_minisig[] =
    "untrusted comment: signature from minisign secret key\n"
    "RUTf1qM4MZEMRG0rgjOPyY2ewUruCiojD0+7V4h80t4Zxr1lJSqssfXZi8bXVA6u1zX0HdSXcspIP+j51oecm2oD"
    "+F0oaZFErwo=\n"
    V010_TRUSTED_COMMENT
    "XmineJ7o+T2u85zq0FtdWOlYZqwUzCDtYvaf5SOWI+LFrceRMIrmHNJ3y7NqoYMEAFZqxdYXYyyuiRZAewjiAg==\n";
static const char k_v010_minisig2[] =
    "untrusted comment: signature from minisign2 secret key\n"
    "U0yQT60sGf8ot2qWrXNHxZE1VizJ2GVYNbcBp+ECYDl2cqGj3nl9AL1ik1454vTXkh/7qCu5ZGLPHx9STvdOoup+"
    "8kTjkZh8Flukv7ItBzgmHWnWChi/aD7AQqUkUqY5rE2g/r/o5Gdkw7OrYV3KeqdJbh5FgY6PXbksltGYteMEnp94"
    "aPzQkawUr2T2bnaRUFuQZEUqDY8lXNRK2IFxLxgoAeYAiycFTBYAkw1i0aB5YHh5VAVd+n99R5fUZpBt/FBUsCO9"
    "Kiw5eP6GoakovbnI5Jo9UNibOP24vxC86N+IbKEpXpoWgc1wwyK89M3U8fPA3BidmuaSeTOn83iSVcRe/+Vb7xhM"
    "k75q1mrU4P4uAsM84ExnP/TveEFhWDk8ueQaq8K4cbL6iiNAqnnG8vmYHT+YefSr3ZGPzb8vF0iyih8QPyk2eySa"
    "uC8yTlsTI3GVpMcdvYOGOtewtjobMbNDBX9gpwhkavXdCVM7USZFv/gxNy7+kbprYQgdecEuzDR6ORuKm4jFS++t"
    "ql45xz3a1jTa/n6NsdzPVNxZAfAtQP1a8msTauvheM0flRA1z0M8567FlnqA1PMCgQRHN5lEpb4DmCyE33fHYl+Q"
    "gQQDSTWEEGoN9fLEqwXkYhkS0ZeLQ0PXvlKzRum3cBMpMnZFDmjzdxyVBnkZIehterEVr9kY8eoHm91wLzT9k+tl"
    "L92RR68yQXxvdnnEaGQJccd7Tccv4ZKXb77K6dNfNn6Njb19AKo26jMreesCoiFbAmtAA08sZRTsQI8crdcgCiIk"
    "L5NjP/7OF+P2szCITOX6P4mxbQF0JMSSk0/4D0o9v+m35N4Pwfbf3g0+vHmX046jZgKVA2xxj55m/osOlfpC2evL"
    "u4dR2tfd0KI4o1CEjZh/wRt3edd4ZIBintJsnKTQfFSc9CsinJ6GTOmjWoTm6SVNqQJFD5kcJ5Y1IcF6qM85pGTg"
    "GlRWCooRu0BjiJYS9Yuw3QcR6qBQgv1zi/1QkKY4eTWgENw6t1oK5+xjO5hBhkqOTtDYI9yUQ1FW4s16UO19J7R0"
    "M52I1hVMGrNDEEzo5kUSTSqH/Gf1iBYpHF6/XFw9HjUKisFAQ8VwYGrNMuBkSOL6NTl8XTJvz7fmtH3WcsFhvdnD"
    "srUVOM3DnVO5NHlHxDsA4In8zMNt5OlW7/QgdApStjyCJ1SYQzb6/u1DrMGxlHiNbeioMLYNr/V4QeB1s7bsqoPP"
    "33hyYN1S/itlgPSU3iszRTAELQJggs55D2RLDUmtSHqnEo6seluMJV0mOM8t2xzpXcK3SP8MoYiCmJ+aujTBQThP"
    "HQMMZf5YeaPoaHBpePUFGTjNaE4Vmm2lV94ZNsP6IxJoi6roeGLcx6UK6jzGBVZiCGNhzooB57JoYUZ6jSzjY0sa"
    "T6zw0Jhnw1a5Kh4d7Fq42TZrKBBRUvjE8aFHdcbadgWp4bkIrKI1yZA5IA4WXoR6SOTcFxUhNqM8CFOuvy3K/jpi"
    "V8FvCkyKUzm0JUGMKyxZIPA69y1Cqi6h7Y3PAQfX4xp1Ru5MP2z380rEhiIv2oFCTa5QluE5mU6qp7Rzr7ZOn3/Z"
    "nLMLnI/vID1IB2n9zPkWEPoitQqx5y4CmBrXYinfzfbXvmSmVee/lDCbn9EipZFN/1YEr7f4qfnxKx25sz4x986w"
    "PCqP90s/RY57XVSZiXAi/1KPJYByYahge715OstzZvo2yTLpXMfjmhCgWpbjwz+cSBKh0O/3xlcZCy7XJiKfd6p3"
    "hbn93YOuQu1LYbr61CaG2z3EAzCxnPLZldldUUc5uk9t/tAXSVufGbkn5CJhmlx35Yal9oSo9acZ3cYZDJma7Q3U"
    "tbWBRQsu4wPZ2yXtoN1q9WmJ0YtT+jzMNxW2a80q0qIChPl+10/V8r+ir3x6UR6H+G+nCNNqzzwqRL9JWy3TJeY5"
    "vcDtmlL8hNG39RCwSgDp2S1KcKm9V9uhPjgvTtSR7FZJqRbC6CEBJ3+ZJtvkZNblG8z4RlyYtF0CPdmwr+p9rIAZ"
    "4MQ5JgnuX0/miHvuBy1UtsaFO2eT0/Wb+cNSpaGCxc9+zLJy2QQXfNTmRuwcztw86L+dC47BlxPzx6dvQkXSi5cf"
    "etTDar/c15v44fiDjQ1WmKYBX7h7AspDog3+3s6l9uOygEuuSfeE5ZwJXnQLr6X40B95mNXpSZs5akM9IGBvzUY0"
    "kNO32qKBDuH/WDj2Fdj2OspAcaDIP/mB4VAAec4c+J52jclMtHvvWSd4DqNidKooGH7vmBm50Y8SkMjUEsGshJVQ"
    "A5ROyijdhGuC1mK537P0/c/DbMC5EgchjIUTQVY44q35sQGYJkdiQia0GxGKitn8tJMWMsNohBmLaKuRVtCiYZ6L"
    "paVxjrsI9YYiqPSOjJx/zbDDT4NBkeiKyM+zRRVFGOpqyEDJFkouLFiMC6sJsKmBK6cuXb3YFjldgrM1giWrE0M3"
    "VJ+ULA8Hz1hGdfjZhPJyu+rz/OLBntqNNJw1j+U+J05c8PjiWeGKAFA61wKCT5MMpfX6bPKiP0r54G4KVdYkLz4w"
    "SPnBYVro8zhMuIQrZUEwgCJCbumSVz0EUmmRGoTDzYaZqQz6Tm5KhAa4lBj0+vWDoIWXOPqn46CYaltQ+8HIucCp"
    "3ZcO4Cc9lYQoxNaEq0iOpsEGpYBhTsWiWo71fGuumGhzxj7J49q+2F6NPLqvHwcVCfNx+d7dtJk3uyu/1gcSvuSe"
    "9ZXyizAura7F6caWfdu0fEziGIO5pvd143KsPsRboUrJhK7kyno3R+VWsvRYuMVqaGaiYUt/qRfAuvYq6/7b09li"
    "GQ2vbNwBchhxxxJt2Z42BwH2zpFLGrMLv0aB5xVC2SvdKfiTc8bAM/aW4GBxEivjhioSptjKcpUNan+UxQ/feqyX"
    "cKbETH8p30g/GiCKIrct4OBRS2VMm3dMvnk5nSkx1haDZTbjKLj4NFzbqcXciqDEta0PsnYtTOOMAQzto85mSuAB"
    "eGUoPqSDxg70X7bXnCxqhRlpXyQSBky+/sSVLzmrCDXTec3Txhv7Xg8E8CLStw2P/1U1Mpa94zkhoscDMaY3Hcbk"
    "p6EG9cwq4gBqx8mcOZoObN/pvcaDiCPioP+hVkE0ZesJlq7hmghjegjB0Gloca/IqaVwCrYfWa4G9A9B8lOW4tfH"
    "VdaGZkZnB0P+G+pH1K/fb7C/Pgg4TuUodIc0qruJu91GV/61gX5EEqrpVgr/ttTRBt+ozYPa2kqqm0lm+7asIK0o"
    "3tY7CXlTazdYxtmVH7pTVJ0owv6sypeBhCMopBAO8BvZb+kINVI/e/1pydbgyXUt/3xqKneLJuaIXreJycTRYNnM"
    "6pn4W/2gd94jHL+9kLMWSt0lCmSfnQIDyYpG+yO/8r3AzAWb0IHfw+KPc9dAmLDQ04TFnf643j7hCOmJFh3ZahMx"
    "wkm6fqAlH8zRrAbLCG8o5Z/CDbDMz1kua4OvsYe49rf7U26ercvK4lD/+g5IwQrrb4rfeP1OddoVCAu0yIxwfrNV"
    "l6W/bw8IxjYkirJ8GGX8szwmfHyQKDE2/raCMGly90q2s1gy3yhEQfrRv1TKpMfh9Tq2GDPhnnimILzwO7/+e3PW"
    "lZ4sz8Sd7vbmFd2ip41AJWsyWJOfgTD6TSCkgD6prpNADXjndiHaiFEhujBkG6lwd3HMZ9SFOAKdJk+WTEJwQ88l"
    "BnBxo+uNnUjaLDbFdi7PIT3OYvItKG+104Up/UC2AWvj0iOafiDrsxMUjlT18AzbE9Osb80kp1xow+X/f/7d8q1A"
    "uwIVVtuTC5ykYd8ruzhBxAV96k7QyS53TflHQwkwk+NVqgsYIvN12+O/HnEpFUw9V4VhK9A4O5e+G2UW3iZ7kKPa"
    "4b/skh5eSQYxFRmMDmwaIGqCSnLY5bG1egbmUSXZ1vPKFSkIy4QyNHN7WxR3TVzRd5QwYfb3rZZCxqbrv8IHEyi9"
    "L4PbKBpjVZAXuJ04z6bga/LoFyvcyes/pWlBWyYXsvKNWNF3PqvPpLghoi72BL6SX026i6KV6C21Oz3X6GLi4I6P"
    "qCJJza0qv4EJQL1kY902HXZ1tLrp2Yme8WQPIpOUVUTRN+qFSPH2jjJlbzrCS9j1TDxGJNQY2b4iWGIur8/fWvXP"
    "2UcYdqs3xSeUnrFn5z79VxriXnJUs4bNr+Pa8H0/hWhfs75OscExC36sY0az4VAvG87p6DHZA6yHal8vNyn4EgRP"
    "2dG6CdnOHZV/gppwBj198Ux9CMAdrzEBVfXQ3Kinl93jpFVvmHzr+/iE0L9uZ58Nl/0lW2x6pAJqEoLNB4oxpElZ"
    "rVKPDQuURTNYMU/uhRyEU4xymR5mxLWyqV6PkSh+kKBxblSnn9NFRxqI7jwDX/QRvTy5xpqaK0MkH1AfZckBQ+xo"
    "CyUjqmk4DHUDr0Pl1fgWVxDrEDgOCiKzdEGgCizjXmJBGcEZsUcCQn6TQ7sfBpoWSs5pCFekhZhINxEbrwagsxST"
    "jf75E4DDtK04/jy8urZ43WB1QQbnn7F/cKlEOy7boeDQmuLbG0of3kIyS1QbgkyxYX4K7cRKG+Qb0PWFRc9V0i+y"
    "ppggyKmIbJ9hsS3MOC4IJM2uNWkkdf2DqojslvpyQ5uFVOu6mlfQHk0GfcObjt2PYfuhIqMSfZEqdp11cmm+//Xy"
    "AZ86bSQMUKu3zv11spoq80QVa8eEw8lolBd1IylfYws7H8mBgyGTbw/Obp0DfOBy1+pabSladifQNjXeDLFPBlxU"
    "nQtNcSHKdeNc20IsBhOykDmW+81XEOnqrcPsLrugWLaC1V9fvvxoe6At0+5WQLlMMNqyscB68a/734D+/Kd5n4U+"
    "qN4n/Yp2X1lBbC86m8ysuaD1NJYXRq7gpIcYQTEJzs1FHMCSDrkuaKKQguMAG5m7PbUgL8MMDVttJtrsTFfYe3lM"
    "2yfg8MJT7zK4gxETtrTrQfbay5/rYCHLg2G5bI6/P9XhHc0uRWr/FQhldxq/2BLuf8chTYV3PLzZhulRu8AirmRJ"
    "vZ4rZFqXjItDYMBKSb0O1mCSoQFWiwNd39cBLqQBrXw8SICwqTGWxkc2a9Q8nrJDgnMVsXSG4JlQe+eUVTv0xiQy"
    "iBa523tbyx81Oiwx17Bq/9WgZFr9SGcegJrUst590ecDpb+704BaY+aw9nzGspGhCt7Wjwj7TiDFrPOTgLYK2B3i"
    "HflYIAGOVasJ/K9bKqQeBg5OgXQgD/iX/BGCW7ToO4gQF+l2XXLskXazjtOcHMIAhy4k5LmjAmML3ASJsPhq4aS4"
    "skvegLVINSfDuuQlBJqWsiCv3v/EHAfqUO3V7QK8y06dtI2VFIHgreihC1ikRpD4ckigJ5ea3LU8gCfzOEf6xRsg"
    "Ot5F9sb1iME4Iag4TNX04w6jUPU42LdG5nUV/kbzGPA1dTM3jsnr0itV6/fberGvEPNz1QI3JfGgWhtGYff4CB7X"
    "9jePn0Bxo/3KhwF3u4eyBqHkS6RnnDsNO6XAKQmB6hkvESYMz2ZBHfwwNQmw3YqYMyBOaQLujkmU7FQXQeSQjy2Q"
    "nOfN2UVCh+lv7nKxy6cgGaNk79w3JEa8XXzEN2wzywPhnyoA2vL7oKmeHBljZ6Js/KsOfwnmlaSyhXpoB+ABdUFk"
    "AbPYrtzLqD2h2+/Lvus3tsj96Cb8aP4o20q9Glekr+cGSc5pkzor5j7IDlTKil4si80vXcv9TQSRCaMqIifkHPeg"
    "3aHf0jalUCtPEfLUiAh/4c8K9+YNVw+PJwqvfOraFi2U0uFCK787AIS8L20kFjJKEWB1XI0ExZbd6LxytmVcSOHc"
    "EeywdtKkgYpfVnKIAN9qOchITEiyphLZXokbUVu+MthFit/eg0/NutQgWETGnq2vfhjJbi/qF6wNor181dgLUQLH"
    "h+RXlNtO5MJqijxLwKTwCzktemagqvG/1i6YuiX4TltxU/P74NQ0wHtPwSmff/XXj5wQXQWlvWx0XPfJaRCm8m2X"
    "pX1sFOszaJp6BV9l3frk1E6nfFkpHBlLz73kKhvOLuMebKUJJu1oZ+ZqrJ46crGgpQa9CjPBN4U2D1FGDL4wVN+0"
    "OjU70iqWJ4WBUZEUvcYyOmSa5Mw4TS/7G+Q3ZxZ4sY7JRIqpIGp4YVg/YOLpCd0xKhILyttZkH9PKp6EqdT0Q0NF"
    "6D6Tq2kmKA2Qhbhtvo0ep3aE0Vkcx9vlHH7kvrvn1Rn+1KCxzH07RczIXwHBeIKw7WR2uDeaHJ28Sf39QW2B+9IP"
    "V4TMIGAbVPcS82qcUHFwpBz8AvtmYXoiSHNrdyT9ezQkhhodxkqT6g3Zh3+WY0xqc8foDZsdCZ3xSdBb61S0JNnq"
    "5Z1qxcHaZ6Gwwsl14TQ327cMHXPxmvculTR+fmlH5f9ZE3/SaQmlq1yBefxXjkcbueU1q+cQI+zAtGKYlPUqueeh"
    "F4Bnz38NA69CIOEhxVzlVsWPnVLz870iJlRX5qZnJXSfiQCLHdkqNIkY+cQ5Xf1D4zWIsJSqdCgwmSz2G8iJIhNW"
    "HnMzngkB9K8UGlTZZa8MvPICVtZeuQzOjHCPWOPrl96oib7oUoyWIt0QHSfmDjfCD0orBflMvI7UVkrqUM0lv511"
    "uWvgwD03+Eo6rcS//UWwVFDRBM86qOvVKZ8O2J03bHjQ3LVHlGViCe4TIlIXhrd9sCJeUS1R0mJD7kT4fW8U2gyP"
    "hYTgfzuz2MB0ZXqrqw9D4tz4SWIW8TeQgSCPEbqPHquO7m5i4lwqWz3AmXaLCJYJeaTwmBwC5Ik/FGEdgvjVIIwV"
    "4akMtS6al4hawPp6whz6IS2BVgb2BKFQ2E6tVMBXGbizw/6tjoWbYjhDG7rNl7ZWCFdDgjHys+KTHzShbvp5kpTs"
    "aMtsKTCBtka/HU2ZXeGQtmpTN8V38Jb4b+59yaql7nNqVNj70d/Bgbw7RdHblJGdTbS5Ef/Sz8g7c5JiThEqNp7Q"
    "ELozN9zZpAV/Z0mrnAgqSkeWIII37hxfl/63Xb9ZgkeGpDJAUncmg5LQOTQbBS+xIjb3cGa9QeQoDnqJxI7K5/2y"
    "oK+czfe9nLD0DMUiRIYzKrne9r+l0UjPFpVfHeurMUO4c0KaLWzb1m1H/tYJoFNLe6g/vHYHYndDzlDyA4saFz6G"
    "Ca7fE/iy/7Pd9YnEi4GsXZLWFFJNQM5NDqroBhtL9X1dqiCKjpa7qKLSGmfm+bl6I91k33oNNfOkSwk53UEBGHFH"
    "vA9EYuFTA3e1j4H/qD0cQ5WvjQAebEE6u5uBA+D6kLkGRXNht6uycS8he7L8OTl7jLClDpl6cuVOHoLjre3nnvHa"
    "UX57xXK1x2NZ50C8ohHJ2c0k6GN/ipwXBW372khXAggnWDDFtvCxKdV+y38yuF6ICWIpovkY6jfENbxKr5CIsiDY"
    "dfd42uisYkLcUnqX4AtUQrxU2wAD+PfA8sjUmcZRmpjSq1ovtjJNf9bcyVbxt+yBHuB+eJP1AaMSAB3VAH+zeYti"
    "LFCmmRSyV03qZdSmECZqKiWNc+nH7ws6JCb9M+hjTMGqLS9b2WPE9eI5sFXc3uOf0dnFfpq5P85RHi08iCCgrtCV"
    "Yw+6mDLwtEtYNpSfiEVZ69wSNy6j+6qAx69HAiOe1EtkA0wJdZerVj1p/EaJ/53zvvtHXDgWvmmo9++10qOYzvMv"
    "8wUXcWq/UV4l+ciMUBhMkgAyudV1IdhVyD7Id96tNWDHymqMQRET+9oWLFhzpe4HLwSujx8antrlcLjW/lftnDjY"
    "uUnPmNpnJYU7DFxcVL/owPW6K3tKCNGk/G9NOxEYunnFMa/0qTYbHP2Y7pw33Pv8IHHCXdwBV30UqOfIp6Ux2BR3"
    "R4xrQsxG6kBImOViNQLT5SZ1gKOrPfD0sixmVI3D0VskDe272W14UPVvkXFGHiQh6ssdDPXzl3Eku1En/2+rLJ5B"
    "pId3sLjjxAZsSf8cK96n/Mn3VYqmgnnxp6Qvb+Y+vj8HtrmwqWuSQzu48fs7urGw7mjNyLIO7OXs3ztaYSxUk4AK"
    "Tbe20pLVBoAgUaElLZydSsqEoGtawH5KuiWWUmO11SX2vQQI2TLAbWkyYd5YgkboaExeiA/LhppCQBqeqY0JM7Ea"
    "PkHX3+53eADlaiGfuA6+jC2PB0BRcRXK6eBZ5R51qfSySIkh01epMFitx/zjFU9wJ4pyAswcjYr1tjf91cwfgUKr"
    "7+S4uekFKJcgCDXLAuK8HTt1+p7zN1QKXyWKiMymGEYo+qpV9/mQPQOtFKLOyle9HnznM0whh7Jk9FKGCzgVUpRA"
    "CiXYyf0yX7V+BR5Ue6nvr25WWZCUeq7ej9TI12t1sUTxzC7KppQYg8cmmfFxU3/bd9MK7UZO+27m4W3Z07zZvSE2"
    "uMhOTDH8Y709xoOEThrEDFIIf2271oV/AreJEKgtpWUOuaWCW2p7W64XjVGUuS8+9gKpIoutYg1NM96sjW6eXIV+"
    "r490hpv3UN+klhFvukQnj8lXmZgZfP2aBjUAEvufeHg/0Bdq9/Ny6Lf6+OGLRJmshJN/exQ8S1xmvY6D+JVXFsl3"
    "R768grzdR5ZZ86RgWQH3we8pOAwtof+eZ2YD/2PO6EBwAOGB4ecFiq1vcvDTL9AhSIKQQRixujT8ZzWLZRkUH0yE"
    "LhSyHMPRyCadrT+h13qWFvxT6QWTrmI/BUJGbkYaLYZslF1RGYYyUAV2xgfGuctgotd4OGw1+aVh9N6Hhd9iSTCi"
    "l5w8TlQPQluJKwxy01wGQ6kDq2j6y9nTJapn2KMufTh5LJxFFVH4ExOliVtsFYGcsQisWIjVGBxDg0eF3tBkSiA9"
    "l0UyHIY2OA+GAsc103wj/2UK9QnKaIjTuI1uqLxpJYnoNh8OkQWMt39+d+z8+vQrcEXCmlhuajwd9spTn603Dozp"
    "IuLC4BjNAZ9mstT/FRksOc2fqAkHNyrOHwZlPkA6rsk34rbUXUirFKz3CZ5I69viVFkeWf8MCESwpbyPSonQUJz+"
    "iQ+bIkVNCMTDyuuPYnAiV1Dnfwg792DL0VvSYdUMXr0ql9y9yOE5lUh9yfmshiku8D8u/O2T2jc9tfZo2CULBYdl"
    "qCEVddNaCg0PBNZNFWKrA5m3BcNES5EEJATU3lqPuWFxCWgw8cPcAVCnTkxZsjHVHiW1C/nOeVfCtfJLo9qQI+wL"
    "HXrkec0o/pesafOeSUbxQRdRbg3wpSFOVbzE+Y/Cc4ZwZ/FNXPVMNOLTq/CKb4ek9LZyRjUb1nlGybuOj/3bx3nC"
    "/H7B5QPGnGK99jOLEuM1JgalRr73kR8U66rNUKSls46/sBNpeMrdaPmRV5Kh8brLmBX1Xq5MvbuEfjm9moCdVnv7"
    "U3RnUS9sAKBhd9M9ySCPwRYajJ3EDygr8aC7LbjPQPVhp2/OiLB0MQNkgUA3Tzsfs4ziXy0aH0eItEEBGEAvMNA7"
    "FYq3jMhMdmXQXalkCFhjUX2S6HwyJsEcO8vrHv+Bh6Q8PZCe1Rfo1CWXsguW9MSI+3C8PDChmZIjAZFUDotjHZOW"
    "cFjhJBRkyT0yssQqNK3sq+i0CRoPLaD55isB8a4aSY/i3v6iXdnsgzH2o5AMov4vZjhLdD2SbJkG3PMSHrtNWngL"
    "wDQfmoXWdEheZ2gG83C6XkXONNfJ/p6B68Zsv5t9yejAr/yKZGhsWYUkJFXXD3R+NyIbjk1fLPvgEJlCFu2w6vZk"
    "BKf19CUapUz5K+tT5gMvZQTiQZCjwkJfJ91enJShfaaiIaUwqG/0GvOw1Q2nlCps1sxt01SypvEzNZYVpLQO2qIP"
    "cEA/7bxCs+EW/E2tyuSaDRYGg4/kudKsJevuBPjuX8fr1wfI2lzLYjRQbyy+yAaWZPff5Bs1jBYYHCmF9LsjsYBx"
    "aYsALykUd0rkUakVYA4yPm8CZZ/r0+ARVy4rw3x20Su/+8GtGCa67ZOkymINJLU3qrp6iyT/kD/yW9Kui40pVBKg"
    "rH1/vsKHGbFK4xEMFR0qmnOumn+1RG1gt+atkNSCAxXXe7B4/jKBe3mcnrPQfQSN9bmscBVG3ORCa1++1dyMNqBi"
    "q4M7B2Lz5pt6hzN0GoZoRvVbUT4/MQY2RHRn37hQVKYmAkPtHFHPk3cuM/NPgQ1nEJi6+zyB02gzbK7eXsjtMU7K"
    "6xtC1DJQG9xUhcXCt87xCydt0dB7GApHV3P2y5PxSH4nMWEkft7kIQ7Ot+J+XbXq5NQNFUAdmpEMJGgE1UOLHTEt"
    "1sH8I7PCIaZKSCT2OpmzEQykEdALWL6KZVco7+X0TQ82osxcCG0UEjtkS7bmUToSWHNigOAmcufVxckri+7g7/wM"
    "C52e0tiRNHxuzEdAjSGaofy+c64dJNyxeL21jN1q9i/NXoEuiM4Edth6N8OhB/6lkFuCJ7PKu4FM9mYvIdqX8Wij"
    "vR+KcKYz8sCTWRpN1E3rpzC/37INHzAg9RS23L/5fsHDa65A8q/lAJQ9X7o5xavThdK4rEQVIF6Ikd/GX67sEYKI"
    "AnxbADF2HQbVA1qw"
    "\n"
    V010_TRUSTED_COMMENT;

#if defined(NK_UPDATE_SIGNING_KEY) && defined(NK_UPDATE_SIGNING_KEY_PQ)
/* The three published texts as the player reads them; an error code, or "" when they are trusted. */
static const char *v010_verdict(const NkUpdateRelease *release, const NkUpdateSigningKeys *keys,
                                const char *checksum, const char *minisig, const char *minisig2,
                                char sha[65], NkUpdateError *error) {
    bool trusted = nk_update_expected_sha256(release, keys, checksum, strlen(checksum), minisig,
                                             strlen(minisig), minisig2, strlen(minisig2), sha,
                                             error);
    assert(trusted == (error->code[0] == '\0') && trusted == (sha[0] != '\0'));
    return error->code;
}

/* A copy of text with one character, the one at offset on its line-th line, changed to another
   base64 character. The caller frees it. */
static char *with_one_change(const char *text, int line, size_t offset) {
    char *copy = (char *)malloc(strlen(text) + 1u);
    char *at = copy;
    assert(copy);
    memcpy(copy, text, strlen(text) + 1u);
    while (line-- > 1) at = strchr(at, '\n') + 1;
    assert(offset < strcspn(at, "\n"));
    at[offset] = at[offset] == 'A' ? 'B' : 'A';
    return copy;
}

static void test_published_release(void) {
    static const struct {
        bool pq;
        int line;
        size_t offset;
    } changes[] = {
        { false, 2, 40 },     /* .minisig: the signature of the checksum file */
        { false, 4, 40 },     /* .minisig: the signature of the trusted comment */
        { true, 2, 20 },      /* .minisig2: the first, a middle and the last part of the signature */
        { true, 2, 5000 },
        { true, 2, 10480 },
    };
    NkUpdateSigningKeys keys;
    NkUpdateRelease release = synthetic_release();
    NkUpdateError error;
    FakeNet net;
    char sha[65];
    char downloads[NATIVE_TEST_PATH_MAX];
    char zip[NATIVE_TEST_PATH_MAX + 64];
    char expected_zip[NATIVE_TEST_PATH_MAX + 192];
    assert(nk_update_builtin_signing_keys(&keys));
    snprintf(release.tag, sizeof(release.tag), "v0.1.0");
    snprintf(release.version, sizeof(release.version), "0.1.0");
    snprintf(release.zip_name, sizeof(release.zip_name), V010_ZIP_NAME);
    snprintf(release.zip_url, sizeof(release.zip_url), DOWNLOAD "v0.1.0/" V010_ZIP_NAME);
    snprintf(release.checksum_url, sizeof(release.checksum_url),
             DOWNLOAD "v0.1.0/" V010_ZIP_NAME ".sha256");
    snprintf(release.signature_url, sizeof(release.signature_url),
             DOWNLOAD "v0.1.0/" V010_ZIP_NAME ".sha256.minisig");
    snprintf(release.signature_pq_url, sizeof(release.signature_pq_url),
             DOWNLOAD "v0.1.0/" V010_ZIP_NAME ".sha256.minisig2");

    /* The keys in this build trust the release that the owner signed. */
    assert(strcmp(v010_verdict(&release, &keys, k_v010_checksum, k_v010_minisig, k_v010_minisig2,
                               sha, &error), "") == 0);
    assert(strcmp(sha, V010_ZIP_SHA256) == 0);

    /* One changed character in either signature, or in the file they sign: nothing is trusted. */
    for (size_t i = 0; i < sizeof(changes) / sizeof(changes[0]); i++) {
        char *changed = with_one_change(changes[i].pq ? k_v010_minisig2 : k_v010_minisig,
                                        changes[i].line, changes[i].offset);
        assert(strcmp(v010_verdict(&release, &keys, k_v010_checksum,
                                   changes[i].pq ? k_v010_minisig : changed,
                                   changes[i].pq ? changed : k_v010_minisig2, sha, &error),
                      "UPDATE_SIGNATURE_INVALID") == 0);
        free(changed);
    }
    {
        char *changed = with_one_change(k_v010_checksum, 1, 0);
        assert(strcmp(v010_verdict(&release, &keys, changed, k_v010_minisig, k_v010_minisig2, sha,
                                   &error), "UPDATE_SIGNATURE_INVALID") == 0);
        free(changed);
    }

    /* The player's download takes the published files as they are: it asks for the ZIP, which it
       does only after both signatures hold, and keeps nothing that is not the ZIP they name. The
       real ZIP, 283 MB, is not in this test. */
    snprintf(downloads, sizeof(downloads), "%s%cdownloads", native_test_get_root(),
             nk_platform_path_separator());
    snprintf(expected_zip, sizeof(expected_zip), "%s%c%s", downloads,
             nk_platform_path_separator(), release.zip_name);
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, k_v010_checksum, strlen(k_v010_checksum));
    add_answer(&net, release.signature_url, k_v010_minisig, strlen(k_v010_minisig));
    add_answer(&net, release.signature_pq_url, k_v010_minisig2, strlen(k_v010_minisig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &keys, downloads, NULL, NULL, zip,
                               sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0 && net.request_count == 4);
    assert(zip[0] == '\0');
    assert_nothing_left(expected_zip);
    printf("[UPDATE_CHECK_TEST] the published v0.1.0 checksum and its two signatures: PASS\n");
}
#else
static void test_published_release(void) {
    (void)k_v010_checksum;
    (void)k_v010_minisig;
    (void)k_v010_minisig2;
    printf("[UPDATE_CHECK_TEST] SKIP the published v0.1.0 signatures: this build embeds no "
           "update-signing keys\n");
    g_skipped++;
}
#endif

/* ---- The download's SHA-256, the same on every host (#5102) ----------------------- */

/* package_builder_download_verified over size bytes served by the fake transport, against
   the pinned digest sha256. The code it fails with goes to code. */
static bool verify_bytes(const unsigned char *bytes, size_t size, const char *sha256,
                         char *code, size_t code_size) {
    PackagePrerequisite item;
    FakeNet net;
    char destination[NATIVE_TEST_PATH_MAX + 32];
    char message[512];
    bool ok;
    memset(&item, 0, sizeof(item));
    snprintf(item.name, sizeof(item.name), "hash vector");
    snprintf(item.host, sizeof(item.host), "github.com");
    snprintf(item.allowed_hosts, sizeof(item.allowed_hosts), "github.com");
    snprintf(item.url, sizeof(item.url), DOWNLOAD "v0.0.2/vector.bin");
    snprintf(item.sha256, sizeof(item.sha256), "%s", sha256);
    item.size_bytes = size;
    snprintf(destination, sizeof(destination), "%s%cvector.bin", native_test_get_root(),
             nk_platform_path_separator());
    (void)nk_remove_utf8(destination);
    memset(&net, 0, sizeof(net));
    add_answer(&net, item.url, bytes, size);
    ok = package_builder_download_verified(&item, destination, fake_open, &net, NULL, NULL,
                                           code, code_size, message, sizeof(message));
    assert(net.request_count == 1 && net.closes == 1);
    /* Kept only when it matched; never a .part left behind. */
    assert(nk_platform_file_exists(destination) == ok);
    {
        char partial[NATIVE_TEST_PATH_MAX + 40];
        snprintf(partial, sizeof(partial), "%s.part", destination);
        assert(!nk_platform_file_exists(partial));
    }
    (void)nk_remove_utf8(destination);
    return ok;
}

#if defined(_WIN32) || defined(_WIN64)
/* The digest as the download computed it before #5102: Windows CNG, in the same calls. */
static void cng_sha256_hex(const unsigned char *bytes, size_t size, char hex_out[65]) {
    static const char hex[] = "0123456789abcdef";
    BCRYPT_ALG_HANDLE algorithm = NULL;
    BCRYPT_HASH_HANDLE hash = NULL;
    unsigned char *object = NULL;
    unsigned char digest[32];
    DWORD object_size = 0;
    DWORD result_size = 0;
    assert(BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, NULL, 0) >= 0);
    assert(BCryptGetProperty(algorithm, BCRYPT_OBJECT_LENGTH, (PUCHAR)&object_size,
                             sizeof(object_size), &result_size, 0) >= 0);
    object = (unsigned char *)malloc(object_size);
    assert(object);
    assert(BCryptCreateHash(algorithm, &hash, object, object_size, NULL, 0, 0) >= 0);
    for (size_t done = 0; done < size;) {   /* in the download's 64 KiB reads */
        size_t count = size - done < 65536u ? size - done : 65536u;
        assert(BCryptHashData(hash, (PUCHAR)(bytes + done), (ULONG)count, 0) >= 0);
        done += count;
    }
    assert(BCryptFinishHash(hash, digest, sizeof(digest), 0) >= 0);
    BCryptDestroyHash(hash);
    free(object);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    for (size_t i = 0; i < 32; i++) {
        hex_out[i * 2] = hex[digest[i] >> 4];
        hex_out[i * 2 + 1] = hex[digest[i] & 15];
    }
    hex_out[64] = '\0';
}
#endif

static void test_download_hash(void) {
    /* FIPS 180-2 appendix B: "abc", the 448-bit message, and a million "a". */
    static const char two_block[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    const size_t million = 1000000u;
    unsigned char *a_million = (unsigned char *)malloc(million);
    unsigned char *noise;
    const size_t noise_size = 200003u;   /* odd, and over three 64 KiB reads */
    uint32_t state = 0x5102u;
    char code[64];
    char vector[65];
    assert(a_million);
    memset(a_million, 'a', million);
    assert(verify_bytes((const unsigned char *)"abc", 3,
                        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                        code, sizeof(code)));
    assert(verify_bytes((const unsigned char *)two_block, strlen(two_block),
                        "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
                        code, sizeof(code)));
    assert(verify_bytes(a_million, million,
                        "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
                        code, sizeof(code)));
    /* A digest written in capitals is the same digest. */
    assert(verify_bytes((const unsigned char *)"abc", 3,
                        "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD",
                        code, sizeof(code)));
    /* One digit off: the download is discarded. */
    snprintf(vector, sizeof(vector), "%s",
             "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd1");
    assert(!verify_bytes(a_million, million, vector, code, sizeof(code)));
    assert(strcmp(code, "HASH_MISMATCH") == 0);
    noise = (unsigned char *)malloc(noise_size);
    assert(noise);
    for (size_t i = 0; i < noise_size; i++) {   /* xorshift32 */
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        noise[i] = (unsigned char)state;
    }
#if defined(_WIN32) || defined(_WIN64)
    /* The digest Windows CNG gives the same bytes is the one the download accepts. */
    cng_sha256_hex((const unsigned char *)"abc", 3, vector);
    assert(strcmp(vector, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
    cng_sha256_hex(a_million, million, vector);
    assert(verify_bytes(a_million, million, vector, code, sizeof(code)));
    cng_sha256_hex(noise, noise_size, vector);
    assert(verify_bytes(noise, noise_size, vector, code, sizeof(code)));
#endif
    /* The same digest from the helper the download now uses, on every host. */
    {
        static const char hex[] = "0123456789abcdef";
        uint8_t digest[32];
        sha256_of(noise, noise_size, digest);
        for (size_t i = 0; i < 32; i++) {
            vector[i * 2] = hex[digest[i] >> 4];
            vector[i * 2 + 1] = hex[digest[i] & 15];
        }
        vector[64] = '\0';
        assert(verify_bytes(noise, noise_size, vector, code, sizeof(code)));
        noise[noise_size / 2] ^= 1u;
        assert(!verify_bytes(noise, noise_size, vector, code, sizeof(code)));
        assert(strcmp(code, "HASH_MISMATCH") == 0);
    }
    free(noise);
    free(a_million);
    printf("[UPDATE_CHECK_TEST] download SHA-256 on every host: PASS\n");
}

/* ---- The redirect rule a host's one-request client shares (#5102) ------------------ */

typedef struct {
    int status;             /* 0: no answer */
    const char *location;
    const char *body;
} ScriptedHop;

typedef struct {
    ScriptedHop hops[8];
    size_t hop_count;
    size_t requests;
    char requested[8][512];
    char user_agent[160];
    int opened;
    int closed;
    const char *body;
    size_t offset;
} HopScript;

static bool hop_read(void *context, unsigned char *buffer, size_t capacity, size_t *bytes_read) {
    HopScript *script = (HopScript *)context;
    size_t left = strlen(script->body) - script->offset;
    size_t count = left < capacity ? left : capacity;
    memcpy(buffer, script->body + script->offset, count);
    script->offset += count;
    *bytes_read = count;
    return true;
}

static void hop_closed(void *context) {
    ((HopScript *)context)->closed++;
}

static bool scripted_get_once(void *context, const char *url, const char *user_agent,
                              PackageHttpHop *hop) {
    HopScript *script = (HopScript *)context;
    const ScriptedHop *answer;
    assert(script->requests < 8);
    snprintf(script->requested[script->requests], sizeof(script->requested[0]), "%s", url);
    snprintf(script->user_agent, sizeof(script->user_agent), "%s", user_agent);
    if (script->requests >= script->hop_count) {
        script->requests++;
        return false;
    }
    answer = &script->hops[script->requests++];
    if (answer->status == 0) return false;
    hop->status = answer->status;
    hop->location = answer->location;
    hop->has_content_length = answer->body != NULL;
    hop->content_length = answer->body ? strlen(answer->body) : 0u;
    hop->context = script;
    hop->read = hop_read;
    hop->close = hop_closed;
    script->body = answer->body ? answer->body : "";
    script->offset = 0;
    script->opened++;
    return true;
}

static bool offline_after_redirect(void *context, const char *url, const char *user_agent,
                                   PackageHttpHop *hop) {
    HopScript *script = (HopScript *)context;
    const bool answered = scripted_get_once(context, url, user_agent, hop);
    if (script->requests == 1u) nk_offline_force_for_test(true);
    return answered;
}

static void script_hop(HopScript *script, int status, const char *location, const char *body) {
    assert(script->hop_count < 8);
    script->hops[script->hop_count].status = status;
    script->hops[script->hop_count].location = location;
    script->hops[script->hop_count].body = body;
    script->hop_count++;
}

/* A PackageHttpOpen over the script, as a host's transport is built on the rule. */
static bool following_open(void *context, const char *url, const char *allowed_hosts,
                           PackageHttpResponse *response) {
    return package_http_open_following(scripted_get_once, context, NULL, url, allowed_hosts,
                                       response);
}

#define UPDATE_HOSTS "github.com;release-assets.githubusercontent.com"
#define ASSET_HOST "https://release-assets.githubusercontent.com/"

static void test_redirect_rule(void) {
    static const char start[] = DOWNLOAD "v0.0.2/nakagawa-recomp-0.0.2-windows-x64.zip";
    static const char *const hops[] = {
        ASSET_HOST "1", DOWNLOAD "2", ASSET_HOST "3", ASSET_HOST "4", ASSET_HOST "5",
        ASSET_HOST "6"
    };
    static const int redirect_codes[] = { 301, 302, 303, 307, 308 };
    PackageHttpOptions options;
    PackageHttpResponse response;
    HopScript script;
    unsigned char body[16];
    size_t got = 0;

    /* No redirect: the answer itself, with the default user agent. */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 200, NULL, "hello");
    assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                       &response));
    assert(strcmp(response.final_url, start) == 0 && response.http_status == 200);
    assert(response.has_content_length && response.content_length == 5u);
    assert(response.read(response.context, body, sizeof(body), &got) && got == 5u);
    assert(memcmp(body, "hello", 5) == 0);
    assert(strcmp(script.user_agent, "NakagawaRecomp/PrerequisiteBootstrap") == 0);
    response.close(response.context);
    assert(script.requests == 1 && script.opened == 1 && script.closed == 1);

    /* Five redirects, each code that redirects, each target allowed: followed, and each
       answer it leaves is closed. */
    memset(&script, 0, sizeof(script));
    for (size_t i = 0; i < 5; i++) script_hop(&script, redirect_codes[i], hops[i], NULL);
    script_hop(&script, 200, NULL, "hello");
    options.user_agent = "NakagawaRecomp/0.0.2 (test)";
    options.cancel = NULL;
    assert(package_http_open_following(scripted_get_once, &script, &options, start,
                                       UPDATE_HOSTS, &response));
    assert(strcmp(response.final_url, hops[4]) == 0 && response.http_status == 200);
    assert(script.requests == 6 && script.closed == 5);
    for (size_t i = 0; i < 5; i++) assert(strcmp(script.requested[i + 1], hops[i]) == 0);
    assert(strcmp(script.user_agent, "NakagawaRecomp/0.0.2 (test)") == 0);
    response.close(response.context);
    assert(script.closed == 6);

    /* A sixth redirect fails, and nothing more is asked for. */
    memset(&script, 0, sizeof(script));
    for (size_t i = 0; i < 6; i++) script_hop(&script, 302, hops[i], NULL);
    script_hop(&script, 200, NULL, "hello");
    assert(!package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                        &response));
    assert(script.requests == 6 && script.closed == script.opened);
    /* A sixth redirect that leaves the hosts is handed back like any other, as WinHTTP's
       transport does: the off-list check comes before the count. */
    memset(&script, 0, sizeof(script));
    for (size_t i = 0; i < 5; i++) script_hop(&script, 302, hops[i], NULL);
    script_hop(&script, 302, "https://example.com/sixth", NULL);
    assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                       &response));
    assert(script.requests == 6 && strcmp(response.final_url, "https://example.com/sixth") == 0);
    assert(response.http_status == 302 && script.closed == 5);
    response.close(response.context);
    assert(script.closed == 6);

    /* A redirect off the allowed hosts is not followed: it comes back for the caller's
       check of final_url to refuse, without the redirect body's length. */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, "https://example.com/nakagawa-recomp.zip", "moved");
    script_hop(&script, 200, NULL, "hello");
    assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                       &response));
    assert(script.requests == 1);
    assert(strcmp(response.final_url, "https://example.com/nakagawa-recomp.zip") == 0);
    assert(!package_builder_url_allowed(response.final_url, UPDATE_HOSTS));
    assert(response.http_status == 302);
    assert(!response.has_content_length && response.content_length == 0u);
    response.close(response.context);
    assert(script.closed == 1);
    /* Hosts that only look like an allowed one, as redirect targets: never asked for. The
       host is compared whole, in any case, with no user part and no port. */
    {
        static const char *const look_alikes[] = {
            "https://evilgithub.com/x", "https://github.com.example.com/x",
            "https://github.com@example.com/x", "https://github.com:8443/x",
            "https://release-assets.githubusercontent.com.example.com/x",
            "https://githubusercontent.com/x"
        };
        for (size_t i = 0; i < sizeof(look_alikes) / sizeof(look_alikes[0]); i++) {
            memset(&script, 0, sizeof(script));
            script_hop(&script, 302, look_alikes[i], NULL);
            script_hop(&script, 200, NULL, "hello");
            assert(package_http_open_following(scripted_get_once, &script, NULL, start,
                                               UPDATE_HOSTS, &response));
            assert(script.requests == 1 && strcmp(response.final_url, look_alikes[i]) == 0);
            assert(!package_builder_url_allowed(response.final_url, UPDATE_HOSTS));
            response.close(response.context);
            /* Nor as the first URL. */
            memset(&script, 0, sizeof(script));
            script_hop(&script, 200, NULL, "hello");
            assert(!package_http_open_following(scripted_get_once, &script, NULL,
                                                look_alikes[i], UPDATE_HOSTS, &response));
            assert(script.requests == 0);
        }
        /* The same host in capitals is the same host: followed. */
        memset(&script, 0, sizeof(script));
        script_hop(&script, 302, "https://GITHUB.COM/x", NULL);
        script_hop(&script, 200, NULL, "hello");
        assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                           &response));
        assert(script.requests == 2 && strcmp(script.requested[1], "https://GITHUB.COM/x") == 0);
        assert(response.http_status == 200 && strcmp(response.final_url, "https://GITHUB.COM/x") == 0);
        response.close(response.context);
    }
    /* A URL of 2048 characters or more, as Location or as the first URL, fails before it is
       asked for; 2047 is the longest the transports carry. */
    {
        static char url[2100];
        static const char prefix[] = "https://github.com/";
        for (size_t length = 2047; length <= 2048; length++) {
            bool fits = length < 2048;
            memset(url, 'a', length);
            memcpy(url, prefix, sizeof(prefix) - 1);
            url[length] = '\0';
            memset(&script, 0, sizeof(script));
            script_hop(&script, 302, url, NULL);
            script_hop(&script, 200, NULL, "hello");
            assert(package_http_open_following(scripted_get_once, &script, NULL, start,
                                               UPDATE_HOSTS, &response) == fits);
            assert(script.requests == (fits ? 2u : 1u) && script.closed == 1);
            if (fits) {
                assert(strcmp(response.final_url, url) == 0);
                response.close(response.context);
                assert(script.closed == 2);
            }
            memset(&script, 0, sizeof(script));
            script_hop(&script, 200, NULL, "hello");
            assert(package_http_open_following(scripted_get_once, &script, NULL, url,
                                               UPDATE_HOSTS, &response) == fits);
            assert(script.requests == (fits ? 1u : 0u));
            if (fits) {
                assert(strlen(response.final_url) == length);
                response.close(response.context);
            }
        }
    }
    /* So is a plain-HTTP or relative one. */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 301, "http://github.com/x", NULL);
    assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                       &response));
    assert(script.requests == 1 && !package_builder_url_allowed(response.final_url, UPDATE_HOSTS));
    response.close(response.context);
    memset(&script, 0, sizeof(script));
    script_hop(&script, 307, "/x", NULL);
    assert(package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                       &response));
    assert(script.requests == 1 && strcmp(response.final_url, "/x") == 0);
    response.close(response.context);

    /* A start outside the hosts, or not HTTPS, is never asked for. */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 200, NULL, "hello");
    assert(!package_http_open_following(scripted_get_once, &script, NULL,
                                        "https://example.com/x", UPDATE_HOSTS, &response));
    assert(!package_http_open_following(scripted_get_once, &script, NULL,
                                        "http://github.com/x", UPDATE_HOSTS, &response));
    assert(script.requests == 0);
    /* Nor is anything with a user agent longer than a transport carries. */
    {
        char long_agent[NK_ACH_USER_AGENT_MAX + 1];
        memset(long_agent, 'a', sizeof(long_agent) - 1);
        long_agent[sizeof(long_agent) - 1] = '\0';
        options.user_agent = long_agent;
        assert(!package_http_open_following(scripted_get_once, &script, &options, start,
                                            UPDATE_HOSTS, &response));
        assert(response.refused && script.requests == 0);
    }

    /* A redirect without a Location, any status but 200, and no answer all fail. */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, NULL, NULL);
    assert(!package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                        &response));
    assert(script.closed == 1);
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, "", NULL);
    assert(!package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                        &response));
    assert(script.closed == 1);
    {
        /* Only 200 is an answer: not another success, a partial body or "not modified". */
        static const int statuses[] = { 404, 204, 206, 304, 300 };
        for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
            memset(&script, 0, sizeof(script));
            script_hop(&script, statuses[i], "https://github.com/elsewhere", "body");
            script_hop(&script, 200, NULL, "hello");
            assert(!package_http_open_following(scripted_get_once, &script, NULL, start,
                                                UPDATE_HOSTS, &response));
            assert(script.requests == 1 && script.closed == 1);
        }
    }
    /* package_http_open_following_any hands such an answer back for the caller to read, from the
       URL that gave it; what the redirects may do stays the same (#5557). */
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, hops[0], NULL);
    script_hop(&script, 404, NULL, "gone");
    assert(package_http_open_following_any(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                           &response));
    assert(response.http_status == 404 && strcmp(response.final_url, hops[0]) == 0);
    assert(response.has_content_length && response.content_length == 4u);
    assert(response.read(response.context, body, sizeof(body), &got) && got == 4u);
    response.close(response.context);
    assert(script.requests == 2 && script.closed == 2);
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, "https://example.com/elsewhere", NULL);
    script_hop(&script, 200, NULL, "hello");
    assert(package_http_open_following_any(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                           &response));
    assert(script.requests == 1 &&
           strcmp(response.final_url, "https://example.com/elsewhere") == 0);
    response.close(response.context);
    memset(&script, 0, sizeof(script));
    for (size_t i = 0; i < 6; i++) script_hop(&script, 302, hops[i], NULL);
    script_hop(&script, 200, NULL, "hello");
    assert(!package_http_open_following_any(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                            &response));
    assert(script.requests == 6 && script.closed == script.opened);
    memset(&script, 0, sizeof(script));
    script_hop(&script, 0, NULL, NULL);
    assert(!package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                        &response));
    assert(script.requests == 1 && script.opened == 0 && script.closed == 0);
    memset(&script, 0, sizeof(script));
    script_hop(&script, 302, ASSET_HOST "offline", NULL);
    script_hop(&script, 200, NULL, "should not be requested");
    assert(!package_http_open_following(offline_after_redirect, &script, NULL, start,
                                        UPDATE_HOSTS, &response));
    assert(script.requests == 1 && script.closed == 1 &&
           response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    nk_offline_force_for_test(false);

    /* The update's own download on the rule: verified through GitHub's redirects to its
       asset host, and refused when one leaves the hosts. */
    {
        TestSigner signer = test_key(TEST_SIGNER_LABEL);
        NkUpdateRelease release = synthetic_release();
        NkUpdateError error;
        char sig[512];
        const char *sig2;
        char downloads[NATIVE_TEST_PATH_MAX];
        char zip[NATIVE_TEST_PATH_MAX + 64];
        char expected_zip[NATIVE_TEST_PATH_MAX + 192];
        sign_minisig(&signer, k_good_checksum, strlen(k_good_checksum), false,
                     TEST_TRUSTED_COMMENT, sig, sizeof(sig));
        sig2 = sign_minisig2(&signer, k_good_checksum, strlen(k_good_checksum),
                             TEST_TRUSTED_COMMENT);
        snprintf(downloads, sizeof(downloads), "%s%cdownloads", native_test_get_root(),
                 nk_platform_path_separator());
        snprintf(expected_zip, sizeof(expected_zip), "%s%c%s", downloads,
                 nk_platform_path_separator(), release.zip_name);
        (void)nk_remove_utf8(expected_zip);
        memset(&script, 0, sizeof(script));
        script_hop(&script, 302, ASSET_HOST "checksum", NULL);
        script_hop(&script, 200, NULL, k_good_checksum);
        script_hop(&script, 200, NULL, sig);
        script_hop(&script, 200, NULL, sig2);
        script_hop(&script, 302, ASSET_HOST "zip", NULL);
        script_hop(&script, 200, NULL, "hello");
        assert(nk_update_download(following_open, &script, &release, &signer.keys, downloads,
                                  NULL, NULL, zip, sizeof(zip), NULL, &error));
        assert(strcmp(zip, expected_zip) == 0 && script.requests == 6);
        assert(script.closed == script.opened);
        (void)nk_remove_utf8(expected_zip);
        memset(&script, 0, sizeof(script));
        script_hop(&script, 302, "https://example.com/checksum", NULL);
        assert(!nk_update_download(following_open, &script, &release, &signer.keys, downloads,
                                   NULL, NULL, zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0);
        assert(script.requests == 1 && script.closed == 1);
        assert(zip[0] == '\0' && !nk_platform_file_exists(expected_zip));
    }
    printf("[UPDATE_CHECK_TEST] redirect rule: PASS\n");
}

/* ---- The install folder ---------------------------------------------------------- */

/* ---- Linux's transport, on a libcurl of the test's own (#5102) ---------------------- */

/* libcurl's numbers as curl/curl.h publishes them: the test's own copy, so a wrong number
   in the transport does not agree with itself here. */
enum {
    T_CURLOPT_WRITEDATA = 10001,
    T_CURLOPT_URL = 10002,
    T_CURLOPT_USERAGENT = 10018,
    T_CURLOPT_HTTPAUTH = 107,
    T_CURLOPT_XOAUTH2_BEARER = 10220,
    T_CURLOPT_LOW_SPEED_LIMIT = 19,
    T_CURLOPT_LOW_SPEED_TIME = 20,
    T_CURLOPT_HEADERDATA = 10029,
    T_CURLOPT_FOLLOWLOCATION = 52,
    T_CURLOPT_SSL_VERIFYPEER = 64,
    T_CURLOPT_SSL_VERIFYHOST = 81,
    T_CURLOPT_NOSIGNAL = 99,
    T_CURLOPT_CONNECTTIMEOUT_MS = 156,
    T_CURLOPT_PROTOCOLS = 181,
    T_CURLOPT_SUPPRESS_CONNECT_HEADERS = 265,
    T_CURLOPT_PROTOCOLS_STR = 10318,
    T_CURLOPT_WRITEFUNCTION = 20011,
    T_CURLOPT_HEADERFUNCTION = 20079,
    T_CURLINFO_RESPONSE_CODE = 0x200002,
    T_CURLINFO_HTTP_CONNECTCODE = 0x200016,
    T_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T = 0x60000F,
    T_CURLPROTO_HTTPS = 2,
    T_CURLE_PARTIAL_FILE = 18,
    T_CURLE_WRITE_ERROR = 23,
    T_CURLE_OPERATION_TIMEDOUT = 28,
    T_CURLE_BAD_FUNCTION_ARGUMENT = 43,
    T_CURLE_UNKNOWN_OPTION = 48,
    T_CURLE_PEER_FAILED_VERIFICATION = 60
};
#define T_CURL_WRITEFUNC_PAUSE ((size_t)0x10000001u)
#define T_TLS_FAILURE_WORDS "SSL peer certificate or SSH remote key was not OK"

typedef size_t (*FakeCurlWrite)(char *data, size_t size, size_t count, void *userdata);

/* How one request is answered. */
typedef struct {
    const char *headers;   /* every header line with its line end; NULL: no answer at all */
    const char *body;
    size_t body_size;
    size_t chunk;          /* body bytes per write; 0: the whole body in one */
    long long announced;   /* the Content-Length libcurl reports; -1: none */
    int result;            /* the code the transfer ends with; 0: success */
    const char *trailer;   /* a header line that arrives after the body */
    bool stall;            /* no byte ever arrives */
    size_t stall_after;    /* no body byte arrives after this many; 0: they all do */
    long tunnel;           /* what a proxy answered to the request for a tunnel; 0: no proxy */
} FakeCurlAnswer;

typedef struct {
    int option;
    long value;
} FakeCurlLong;

/* libcurl's CURLMsg. */
typedef struct {
    int msg;
    void *easy_handle;
    union {
        void *whatever;
        int result;
    } data;
} FakeCurlMessage;

static struct {
    /* The script: the answer to each request in turn, and how this libcurl behaves. */
    FakeCurlAnswer answers[8];
    size_t answer_count;
    int refuse_option;           /* an option this libcurl does not take ... */
    int refuse_code;             /* ... and what it answers */
    int cancel_at_poll;          /* the wait during which a cancel arrives; 0: none */
    bool cancel_at_stall;        /* the cancel arrives once the answer stalls instead */
    PackageHttpCancel *cancel;
    bool *pressed;               /* set just before the cancel, as the page's Cancel does */
    bool no_length_info;         /* a libcurl older than the Content-Length query */
    bool raise_sigpipe;          /* its TLS library writes to a connection already closed */
    /* What the client did. */
    size_t requests;             /* transfers started */
    char urls[8][3200];
    char user_agent[200];
    long auth;
    char bearer[64];
    FakeCurlLong longs[160];
    size_t long_count;
    int easy_inits, easy_cleanups, multi_inits, multi_cleanups, removes;
    int pauses, unpauses, polls;
    /* The handle being set up, and its transfer. */
    long verify_peer, verify_host, follow;   /* -1: not asked for */
    bool https_only;
    FakeCurlWrite on_header, on_body;
    void *header_data, *body_data;
    const FakeCurlAnswer *answer;
    bool live, paused, done, reported, trailer_sent, stalled;
    size_t header_offset, body_offset;
    long code;
    int result;
    FakeCurlMessage message;
    char easy_token, multi_token;
} g_curl;

static void fake_curl_reset(void) {
    memset(&g_curl, 0, sizeof(g_curl));
}

static FakeCurlAnswer *fake_curl_answer(const char *headers, const char *body) {
    FakeCurlAnswer *answer;
    assert(g_curl.answer_count < sizeof(g_curl.answers) / sizeof(g_curl.answers[0]));
    answer = &g_curl.answers[g_curl.answer_count++];
    memset(answer, 0, sizeof(*answer));
    answer->headers = headers;
    answer->body = body;
    answer->body_size = body ? strlen(body) : 0u;
    answer->announced = body ? (long long)strlen(body) : -1;
    return answer;
}

static int fake_curl_global_init(long flags) {
    (void)flags;
    return 0;
}

static void *fake_curl_easy_init(void) {
    assert(g_curl.easy_inits == g_curl.easy_cleanups);   /* one request at a time */
    g_curl.easy_inits++;
    g_curl.verify_peer = g_curl.verify_host = g_curl.follow = -1;
    g_curl.https_only = false;
    g_curl.on_header = g_curl.on_body = NULL;
    return &g_curl.easy_token;
}

static int fake_curl_easy_setopt(void *easy, int option, ...) {
    va_list args;
    assert(easy == &g_curl.easy_token && !g_curl.live);
    if (option == g_curl.refuse_option) return g_curl.refuse_code;
    va_start(args, option);
    if (option >= 20000 && option < 30000) {
        FakeCurlWrite function = va_arg(args, FakeCurlWrite);
        assert(function != NULL);
        if (option == T_CURLOPT_HEADERFUNCTION) g_curl.on_header = function;
        else if (option == T_CURLOPT_WRITEFUNCTION) g_curl.on_body = function;
        else assert(!"a callback option this test does not know");
    } else if (option >= 10000) {
        void *pointer = va_arg(args, void *);
        assert(pointer != NULL);
        if (option == T_CURLOPT_URL) {
            assert(g_curl.easy_inits >= 1 && g_curl.easy_inits <= 8);
            snprintf(g_curl.urls[g_curl.easy_inits - 1], sizeof(g_curl.urls[0]), "%s",
                     (const char *)pointer);
        } else if (option == T_CURLOPT_USERAGENT) {
            snprintf(g_curl.user_agent, sizeof(g_curl.user_agent), "%s", (const char *)pointer);
        } else if (option == T_CURLOPT_XOAUTH2_BEARER) {
            snprintf(g_curl.bearer, sizeof(g_curl.bearer), "%s", (const char *)pointer);
        } else if (option == T_CURLOPT_PROTOCOLS_STR) {
            g_curl.https_only = strcmp((const char *)pointer, "https") == 0;
        } else if (option == T_CURLOPT_HEADERDATA) {
            g_curl.header_data = pointer;
        } else if (option == T_CURLOPT_WRITEDATA) {
            g_curl.body_data = pointer;
        } else {
            /* A header list, a proxy, a CA file or anything else is not this transport's. */
            assert(!"a pointer option this test does not know");
        }
    } else {
        long value = va_arg(args, long);
        assert(g_curl.long_count < sizeof(g_curl.longs) / sizeof(g_curl.longs[0]));
        g_curl.longs[g_curl.long_count].option = option;
        g_curl.longs[g_curl.long_count].value = value;
        g_curl.long_count++;
        switch (option) {
            case T_CURLOPT_SSL_VERIFYPEER: g_curl.verify_peer = value; break;
            case T_CURLOPT_SSL_VERIFYHOST: g_curl.verify_host = value; break;
            case T_CURLOPT_FOLLOWLOCATION: g_curl.follow = value; break;
            case T_CURLOPT_PROTOCOLS: g_curl.https_only = value == T_CURLPROTO_HTTPS; break;
            case T_CURLOPT_NOSIGNAL: assert(value == 1); break;
            case T_CURLOPT_HTTPAUTH: g_curl.auth = value; break;
            /* WinHTTP's limits: 15 s to connect, 30 s without a byte. */
            case T_CURLOPT_CONNECTTIMEOUT_MS: assert(value == 15000); break;
            case T_CURLOPT_LOW_SPEED_LIMIT: assert(value == 1); break;
            case T_CURLOPT_LOW_SPEED_TIME: assert(value == 30); break;
            case T_CURLOPT_SUPPRESS_CONNECT_HEADERS: assert(value == 1); break;
            default: assert(!"a number option this test does not know");
        }
    }
    va_end(args);
    return 0;
}

static int fake_curl_easy_getinfo(void *easy, int info, ...) {
    va_list args;
    int code = 0;
    assert(easy == &g_curl.easy_token);
    va_start(args, info);
    if (info == T_CURLINFO_RESPONSE_CODE) {
        *va_arg(args, long *) = g_curl.code;
    } else if (info == T_CURLINFO_HTTP_CONNECTCODE) {
        *va_arg(args, long *) = g_curl.answer ? g_curl.answer->tunnel : 0;
    } else if (info == T_CURLINFO_CONTENT_LENGTH_DOWNLOAD_T) {
        long long *announced = va_arg(args, long long *);
        if (g_curl.no_length_info) code = T_CURLE_UNKNOWN_OPTION;
        else *announced = g_curl.answer ? g_curl.answer->announced : -1;
    } else {
        assert(!"a query this test does not know");
    }
    va_end(args);
    return code;
}

static void fake_curl_finish(int result) {
    g_curl.done = true;
    g_curl.result = result;
}

/* Hands the body's next chunk to the client, as libcurl does: a chunk the client pauses on
   is kept and given again when the client continues. */
static void fake_curl_write_chunk(void) {
    const FakeCurlAnswer *answer = g_curl.answer;
    size_t left = answer->body_size - g_curl.body_offset;
    size_t count = answer->chunk && answer->chunk < left ? answer->chunk : left;
    char *copy = (char *)malloc(count ? count : 1u);   /* exactly the chunk: no byte after it */
    size_t taken;
    assert(copy);
    memcpy(copy, answer->body + g_curl.body_offset, count);
    taken = g_curl.on_body(copy, 1u, count, g_curl.body_data);
    free(copy);
    if (taken == T_CURL_WRITEFUNC_PAUSE) {
        g_curl.paused = true;
        g_curl.pauses++;
    } else if (taken != count) {
        fake_curl_finish(T_CURLE_WRITE_ERROR);
    } else {
        g_curl.body_offset += count;
    }
}

static int fake_curl_easy_pause(void *easy, int bitmask) {
    assert(easy == &g_curl.easy_token && bitmask == 0);
    assert(g_curl.live && g_curl.paused);   /* the client continues only what is paused */
    g_curl.paused = false;
    g_curl.unpauses++;
    fake_curl_write_chunk();
    return 0;
}

/* What a write to a closed connection does to the thread that makes it. */
static void fake_curl_broken_pipe(void) {
#if defined(__linux__) && !defined(__ANDROID__)
    if (g_curl.raise_sigpipe) (void)raise(SIGPIPE);
#endif
}

static void fake_curl_easy_cleanup(void *easy) {
    assert(easy == &g_curl.easy_token);
    fake_curl_broken_pipe();
    assert(!g_curl.live);   /* taken out of the multi handle first, as libcurl requires */
    g_curl.easy_cleanups++;
}

static const char *fake_curl_easy_strerror(int code) {
    switch (code) {
        case T_CURLE_PARTIAL_FILE: return "Transferred a partial file";
        case T_CURLE_OPERATION_TIMEDOUT: return "Timeout was reached";
        case T_CURLE_PEER_FAILED_VERIFICATION: return T_TLS_FAILURE_WORDS;
        default: return "Failed writing received data to disk/application";
    }
}

static void *fake_curl_multi_init(void) {
    assert(g_curl.multi_inits == g_curl.multi_cleanups);
    g_curl.multi_inits++;
    return &g_curl.multi_token;
}

static int fake_curl_multi_add_handle(void *multi, void *easy) {
    assert(multi == &g_curl.multi_token && easy == &g_curl.easy_token && !g_curl.live);
    /* No request starts unless the certificate chain and the host name are checked, HTTPS is
       the only protocol, and the redirect rule stays the caller's. */
    assert(g_curl.verify_peer == 1 && g_curl.verify_host == 2);
    assert(g_curl.https_only);
    assert(g_curl.follow == 0);
    assert(g_curl.on_header && g_curl.on_body && g_curl.header_data && g_curl.body_data);
    g_curl.answer = g_curl.requests < g_curl.answer_count ? &g_curl.answers[g_curl.requests]
                                                           : NULL;
    g_curl.requests++;
    g_curl.live = true;
    g_curl.paused = g_curl.done = g_curl.reported = g_curl.trailer_sent = g_curl.stalled = false;
    g_curl.header_offset = g_curl.body_offset = 0u;
    g_curl.code = 0;
    g_curl.result = 0;
    return 0;
}

static int fake_curl_multi_remove_handle(void *multi, void *easy) {
    assert(multi == &g_curl.multi_token && easy == &g_curl.easy_token && g_curl.live);
    g_curl.live = false;
    g_curl.removes++;
    return 0;
}

/* One header line to the client, in a buffer that ends where the line ends. */
static bool fake_curl_send_header(const char *line, size_t length) {
    char *copy = (char *)malloc(length ? length : 1u);
    size_t taken;
    assert(copy);
    memcpy(copy, line, length);
    taken = g_curl.on_header(copy, 1u, length, g_curl.header_data);
    free(copy);
    return taken == length;
}

static int fake_curl_multi_perform(void *multi, int *running) {
    const FakeCurlAnswer *answer = g_curl.answer;
    assert(multi == &g_curl.multi_token && running);
    fake_curl_broken_pipe();
    *running = g_curl.live && !g_curl.done ? 1 : 0;
    if (!g_curl.live || g_curl.done || g_curl.paused) return 0;
    if (!answer || !answer->headers) {
        fake_curl_finish(answer && answer->result ? answer->result : 7 /* no connection */);
        *running = 0;
        return 0;
    }
    if (answer->stall) {
        g_curl.stalled = true;
        return 0;
    }
    if (answer->headers[g_curl.header_offset]) {
        /* One header block for each call: an interim answer's, then the answer's own. */
        for (;;) {
            const char *line = answer->headers + g_curl.header_offset;
            const char *end = strchr(line, '\n');
            size_t length = end ? (size_t)(end - line) + 1u : strlen(line);
            bool blank = line[0] == '\r' || line[0] == '\n';
            if (length == 0u) break;
            if (strncmp(line, "HTTP/", 5u) == 0) g_curl.code = strtol(strchr(line, ' '), NULL, 10);
            g_curl.header_offset += length;
            if (!fake_curl_send_header(line, length)) {
                fake_curl_finish(T_CURLE_WRITE_ERROR);
                *running = 0;
                return 0;
            }
            if (blank) break;
        }
        return 0;
    }
    while (!g_curl.done && !g_curl.paused && g_curl.body_offset < answer->body_size) {
        if (answer->stall_after && g_curl.body_offset >= answer->stall_after) {
            g_curl.stalled = true;
            return 0;
        }
        fake_curl_write_chunk();
    }
    if (g_curl.paused) return 0;
    if (!g_curl.done) {
        if (answer->trailer && !g_curl.trailer_sent) {
            g_curl.trailer_sent = true;
            (void)fake_curl_send_header(answer->trailer, strlen(answer->trailer));
        }
        fake_curl_finish(answer->result);
    }
    *running = 0;
    return 0;
}

static int fake_curl_multi_poll(void *multi, void *extra_fds, unsigned int extra_nfds,
                                int timeout_ms, int *numfds) {
    (void)extra_fds;
    (void)numfds;
    assert(multi == &g_curl.multi_token && extra_nfds == 0u);
    /* A short wait, so that a cancel is seen within a moment. */
    assert(timeout_ms > 0 && timeout_ms <= 250);
    g_curl.polls++;
    assert(g_curl.polls < 1000);   /* a request that never ends */
    if ((g_curl.cancel_at_poll && g_curl.polls == g_curl.cancel_at_poll) ||
        (g_curl.cancel_at_stall && g_curl.stalled)) {
        if (g_curl.pressed) *g_curl.pressed = true;
        package_http_cancel(g_curl.cancel);
    }
    return 0;
}

static void *fake_curl_multi_info_read(void *multi, int *queued) {
    assert(multi == &g_curl.multi_token && queued);
    *queued = 0;
    if (!g_curl.live || !g_curl.done || g_curl.reported) return NULL;
    g_curl.reported = true;
    g_curl.message.msg = 1;   /* CURLMSG_DONE */
    g_curl.message.easy_handle = &g_curl.easy_token;
    g_curl.message.data.result = g_curl.result;
    return &g_curl.message;
}

static int fake_curl_multi_cleanup(void *multi) {
    assert(multi == &g_curl.multi_token);
    g_curl.multi_cleanups++;
    return 0;
}

typedef void (*FakeCurlFunction)(void);

static const struct {
    const char *name;
    FakeCurlFunction function;
} k_fake_curl[] = {
    { "curl_global_init", (FakeCurlFunction)fake_curl_global_init },
    { "curl_easy_init", (FakeCurlFunction)fake_curl_easy_init },
    { "curl_easy_setopt", (FakeCurlFunction)fake_curl_easy_setopt },
    { "curl_easy_getinfo", (FakeCurlFunction)fake_curl_easy_getinfo },
    { "curl_easy_pause", (FakeCurlFunction)fake_curl_easy_pause },
    { "curl_easy_cleanup", (FakeCurlFunction)fake_curl_easy_cleanup },
    { "curl_easy_strerror", (FakeCurlFunction)fake_curl_easy_strerror },
    { "curl_multi_init", (FakeCurlFunction)fake_curl_multi_init },
    { "curl_multi_add_handle", (FakeCurlFunction)fake_curl_multi_add_handle },
    { "curl_multi_remove_handle", (FakeCurlFunction)fake_curl_multi_remove_handle },
    { "curl_multi_perform", (FakeCurlFunction)fake_curl_multi_perform },
    { "curl_multi_poll", (FakeCurlFunction)fake_curl_multi_poll },
    { "curl_multi_info_read", (FakeCurlFunction)fake_curl_multi_info_read },
    { "curl_multi_cleanup", (FakeCurlFunction)fake_curl_multi_cleanup },
};
#define FAKE_CURL_FUNCTIONS (sizeof(k_fake_curl) / sizeof(k_fake_curl[0]))

static size_t g_curl_lookups;

/* dlsym's stand-in. context: the name of a function this libcurl lacks, or NULL. */
static void *fake_curl_lookup(void *context, const char *symbol) {
    g_curl_lookups++;
    if (context && strcmp((const char *)context, symbol) == 0) return NULL;
    for (size_t i = 0; i < FAKE_CURL_FUNCTIONS; i++) {
        if (strcmp(k_fake_curl[i].name, symbol) == 0) {
            void *address;
            memcpy(&address, &k_fake_curl[i].function, sizeof(address));
            return address;
        }
    }
    assert(!"a libcurl function this test does not have");
    return NULL;
}

/* Every handle was given back, whatever way the request ended. */
static void assert_curl_idle(void) {
    assert(!g_curl.live);
    assert(g_curl.easy_inits == g_curl.easy_cleanups);
    assert(g_curl.multi_inits == g_curl.multi_cleanups);
    assert((size_t)g_curl.removes == g_curl.requests);
}

/* The PackageHttpOpen the Linux player uses (package_builder_native_transport), over the
   test's libcurl in place of the system's. */
typedef struct {
    PackageCurlClient client;
    PackageHttpOptions options;
} CurlTransport;

static bool curl_transport_open(void *context, const char *url, const char *allowed_hosts,
                                PackageHttpResponse *response) {
    CurlTransport *transport = (CurlTransport *)context;
    return package_http_open_following(package_http_curl_get_once, &transport->client,
                                       &transport->options, url, allowed_hosts, response);
}

static CurlTransport curl_transport(const PackageCurlApi *api, PackageHttpCancel *cancel) {
    CurlTransport transport;
    memset(&transport, 0, sizeof(transport));
    transport.client.api = api;
    transport.client.cancel = cancel;
    transport.options.user_agent = NK_UPDATE_USER_AGENT;
    transport.options.cancel = cancel;
    return transport;
}

#define OK_HEADERS "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n\r\n"

static const NkUpdateTarget k_linux = { NK_UPDATE_PLATFORM_LINUX_X64,
                                        NK_UPDATE_CHANNEL_EARLY_RELEASE };

/* What GitHub's "latest release" answers with: one release, not a list. */
static const char k_latest_release[] =
    "{\"tag_name\":\"v1.0.0\",\"html_url\":\"" PAGE "v1.0.0\",\"draft\":false,"
    "\"prerelease\":false,\"assets\":["
    ASSET("1.0.0", "linux-x64.tar.gz") "," ASSET("1.0.0", "linux-x64.tar.gz.sha256") ","
    ASSET("1.0.0", "windows-x64.zip") "," ASSET("1.0.0", "windows-x64.zip.sha256") "]}";

static void test_curl_binding(void) {
    PackageCurlApi api;
    PackageCurlApi none;
    memset(&none, 0, sizeof(none));
    /* A libcurl without one of the functions the transport calls is no libcurl: nothing of
       it is kept, so nothing of it can be called. */
    for (size_t i = 0; i < FAKE_CURL_FUNCTIONS; i++) {
        memset(&api, 0xa5, sizeof(api));
        assert(!package_http_curl_bind(&api, fake_curl_lookup, (void *)k_fake_curl[i].name));
        assert(memcmp(&api, &none, sizeof(api)) == 0);
    }
    memset(&api, 0xa5, sizeof(api));
    assert(!package_http_curl_bind(&api, NULL, NULL) && memcmp(&api, &none, sizeof(api)) == 0);
    assert(!package_http_curl_bind(NULL, fake_curl_lookup, NULL));
    /* Each function under its own libcurl name, and no name but these. */
    g_curl_lookups = 0;
    assert(package_http_curl_bind(&api, fake_curl_lookup, NULL));
    assert(g_curl_lookups == FAKE_CURL_FUNCTIONS);
    assert(api.global_init == fake_curl_global_init && api.easy_init == fake_curl_easy_init);
    assert(api.easy_setopt == fake_curl_easy_setopt && api.easy_getinfo == fake_curl_easy_getinfo);
    assert(api.easy_pause == fake_curl_easy_pause && api.easy_cleanup == fake_curl_easy_cleanup);
    assert(api.easy_strerror == fake_curl_easy_strerror && api.multi_init == fake_curl_multi_init);
    assert(api.multi_add_handle == fake_curl_multi_add_handle);
    assert(api.multi_remove_handle == fake_curl_multi_remove_handle);
    assert(api.multi_perform == fake_curl_multi_perform && api.multi_poll == fake_curl_multi_poll);
    assert(api.multi_info_read == fake_curl_multi_info_read);
    assert(api.multi_cleanup == fake_curl_multi_cleanup);
    /* The system's own: one answer for the life of the process, and none off Linux. Looking
       for it sends nothing. */
    {
        const PackageCurlApi *system_api = package_http_curl_system();
        assert(package_http_curl_system() == system_api);
        /* #5663: whether this device can download is libcurl's answer on Linux, not whether the
           build has a transport, which it always does there. */
#if defined(__linux__) && !defined(__ANDROID__)
        assert(package_builder_can_download() == (system_api != NULL));
        assert(package_builder_native_transport() != NULL);
        printf("[UPDATE_CHECK_TEST] this system's libcurl: %s\n",
               system_api ? "loaded" : "not installed");
#else
        assert(system_api == NULL);
        assert(package_builder_can_download() == (package_builder_native_transport() != NULL));
#endif
    }
    printf("[UPDATE_CHECK_TEST] libcurl binding: PASS\n");
}

#if defined(__linux__) && !defined(__ANDROID__)
/* A library the loader can find: what a candidate name resolves to, and how it fails. */
typedef struct {
    const char *path;       /* the name looked for, in a folder every Linux build searches */
    const char *resolved;   /* the file it names */
    const char *lacks;      /* a function it does not have, or NULL */
    int init_result;        /* what its curl_global_init answers */
    bool will_not_open;     /* dlopen fails on it */
} FakeLibrary;

static struct {
    const FakeLibrary *libraries;
    size_t count;
    const FakeLibrary *looked_up;
    char asked[32][64];     /* each candidate, in the order it was looked for */
    size_t asked_count;
    char steps[512];        /* what was opened, started and closed, in order */
} g_loader;

static void fake_loader_step(const char *step, const char *resolved) {
    size_t used = strlen(g_loader.steps);
    int written = snprintf(g_loader.steps + used, sizeof(g_loader.steps) - used, "%s %s; ", step,
                           strrchr(resolved, '/') + 1);
    assert(written > 0 && (size_t)written < sizeof(g_loader.steps) - used);
}

static bool fake_loader_resolve(const char *path, char *resolved, size_t capacity) {
    assert(g_loader.asked_count < sizeof(g_loader.asked) / sizeof(g_loader.asked[0]));
    snprintf(g_loader.asked[g_loader.asked_count++], sizeof(g_loader.asked[0]), "%s", path);
    for (size_t i = 0; i < g_loader.count; i++) {
        if (strcmp(g_loader.libraries[i].path, path) == 0) {
            snprintf(resolved, capacity, "%s", g_loader.libraries[i].resolved);
            return true;
        }
    }
    return false;
}

static void *fake_loader_open(const char *path) {
    for (size_t i = 0; i < g_loader.count; i++) {
        if (strcmp(g_loader.libraries[i].resolved, path) != 0) continue;
        fake_loader_step(g_loader.libraries[i].will_not_open ? "refuse" : "open", path);
        return g_loader.libraries[i].will_not_open ? NULL : (void *)&g_loader.libraries[i];
    }
    assert(!"a file no candidate resolves to was opened");
    return NULL;
}

static int fake_loader_global_init(long flags) {
    assert(flags == 3);   /* CURL_GLOBAL_DEFAULT */
    fake_loader_step("start", g_loader.looked_up->resolved);
    return g_loader.looked_up->init_result;
}

static void *fake_loader_lookup(void *library, const char *symbol) {
    g_loader.looked_up = (const FakeLibrary *)library;
    if (strcmp(symbol, "curl_global_init") == 0) {
        FakeCurlFunction function = (FakeCurlFunction)fake_loader_global_init;
        void *address;
        memcpy(&address, &function, sizeof(address));
        return g_loader.looked_up->lacks && strcmp(g_loader.looked_up->lacks, symbol) == 0
                   ? NULL : address;
    }
    return fake_curl_lookup((void *)g_loader.looked_up->lacks, symbol);
}

static int fake_loader_close(void *library) {
    fake_loader_step("close", ((const FakeLibrary *)library)->resolved);
    return 0;
}

/* Runs the loader over the given libraries: whether it kept one, with its steps in
   g_loader.steps. One it kept is bound whole; otherwise nothing is left bound. */
static bool fake_loader_run(const FakeLibrary *libraries, size_t count) {
    static const PackageCurlOpener opener = { fake_loader_resolve, fake_loader_open,
                                              fake_loader_lookup, fake_loader_close };
    PackageCurlApi api;
    PackageCurlApi none;
    bool loaded;
    memset(&none, 0, sizeof(none));
    memset(&api, 0xa5, sizeof(api));
    memset(&g_loader, 0, sizeof(g_loader));
    g_loader.libraries = libraries;
    g_loader.count = count;
    loaded = package_http_curl_load(&api, &opener);
    if (loaded) assert(api.global_init == fake_loader_global_init && api.multi_poll);
    else assert(memcmp(&api, &none, sizeof(api)) == 0);
    return loaded;
}

/* #5166: the loader's own choices, over libraries that fail one way each. */
static void test_curl_loader(void) {
    FakeLibrary both[2] = {
        { "/usr/lib/libcurl.so.4", "/usr/lib/libcurl.so.4.8.0", NULL, 0, false },
        { "/usr/lib/libcurl-gnutls.so.4", "/usr/lib/libcurl-gnutls.so.4.8.0", NULL, 0, false },
    };
    const FakeLibrary good = both[0];
    /* The first name is enough: the second is not looked for, and nothing is closed. */
    assert(fake_loader_run(both, 2));
    assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; start libcurl.so.4.8.0; ") == 0);
    for (size_t i = 0; i < g_loader.asked_count; i++) {
        assert(strstr(g_loader.asked[i], "/libcurl.so.4") != NULL);
    }
    /* Debian's name is the fallback. */
    assert(fake_loader_run(&both[1], 1));
    assert(strcmp(g_loader.steps, "open libcurl-gnutls.so.4.8.0; "
                                  "start libcurl-gnutls.so.4.8.0; ") == 0);
    /* The name decides before the folder: libcurl.so.4 in the last folder searched is taken
       over the other name in an earlier one. */
    {
        static const FakeLibrary spread[] = {
            { "/usr/lib64/libcurl-gnutls.so.4", "/usr/lib64/libcurl-gnutls.so.4.8.0", NULL, 0,
              false },
            { "/lib/libcurl.so.4", "/lib/libcurl.so.4.8.0", NULL, 0, false },
        };
        assert(fake_loader_run(spread, 2));
        assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; start libcurl.so.4.8.0; ") == 0);
    }
    /* One that lacks a needed function is closed, never started, and the next is tried. */
    for (size_t i = 0; i < FAKE_CURL_FUNCTIONS; i++) {
        both[0].lacks = k_fake_curl[i].name;
        assert(fake_loader_run(both, 2));
        assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; close libcurl.so.4.8.0; "
                                      "open libcurl-gnutls.so.4.8.0; "
                                      "start libcurl-gnutls.so.4.8.0; ") == 0);
    }
    /* So is one that does not start. */
    both[0] = good;
    both[0].init_result = 2;   /* CURLE_FAILED_INIT */
    assert(fake_loader_run(both, 2));
    assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; start libcurl.so.4.8.0; "
                                  "close libcurl.so.4.8.0; open libcurl-gnutls.so.4.8.0; "
                                  "start libcurl-gnutls.so.4.8.0; ") == 0);
    /* One the system will not open leaves nothing to close. */
    both[0] = good;
    both[0].will_not_open = true;
    assert(fake_loader_run(both, 2));
    assert(strcmp(g_loader.steps, "refuse libcurl.so.4.8.0; open libcurl-gnutls.so.4.8.0; "
                                  "start libcurl-gnutls.so.4.8.0; ") == 0);
    /* One that resolves outside the system's folders is never opened. */
    both[0] = good;
    both[0].resolved = "/opt/other/libcurl.so.4.8.0";
    assert(fake_loader_run(both, 2));
    assert(strcmp(g_loader.steps, "open libcurl-gnutls.so.4.8.0; "
                                  "start libcurl-gnutls.so.4.8.0; ") == 0);
    /* The last one fails too: closed, and there is no libcurl. A libcurl before 7.66.0 is
       this case, since it has no curl_multi_poll (#5167). */
    both[0] = good;
    both[0].lacks = both[1].lacks = "curl_multi_poll";
    assert(!fake_loader_run(both, 2));
    assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; close libcurl.so.4.8.0; "
                                  "open libcurl-gnutls.so.4.8.0; "
                                  "close libcurl-gnutls.so.4.8.0; ") == 0);
    both[0] = both[1] = good;
    both[0].init_result = both[1].init_result = 2;
    assert(!fake_loader_run(both, 1));
    assert(strcmp(g_loader.steps, "open libcurl.so.4.8.0; start libcurl.so.4.8.0; "
                                  "close libcurl.so.4.8.0; ") == 0);
    /* With none installed every folder is searched for the first name, then for the second. */
    assert(!fake_loader_run(NULL, 0));
    assert(g_loader.steps[0] == '\0' && g_loader.asked_count >= 8 && g_loader.asked_count % 2 == 0);
    for (size_t i = 0; i < g_loader.asked_count; i++) {
        size_t half = g_loader.asked_count / 2;
        const char *first = g_loader.asked[i % half];
        size_t folder = (size_t)(strrchr(first, '/') - first);
        assert(strcmp(g_loader.asked[i] + folder,
                      i < half ? "/libcurl.so.4" : "/libcurl-gnutls.so.4") == 0);
        assert(strncmp(g_loader.asked[i], first, folder) == 0);
    }
    printf("[UPDATE_CHECK_TEST] libcurl loader: PASS\n");
}
#endif

static void test_curl_missing(const NkUpdateSigningKeys *keys, const char *downloads) {
    CurlTransport transport = curl_transport(NULL, NULL);
    NkUpdateRelease release = synthetic_release();
    NkUpdateCheckResult result;
    NkUpdateError error;
    PackageHttpResponse response;
    char zip[NATIVE_TEST_PATH_MAX + 64];
    fake_curl_reset();
    /* No libcurl on this device: the request is refused in words the Updates page turns
       into its own card, and the player goes on. */
    assert(!curl_transport_open(&transport, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS,
                                &response));
    assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_NO_CLIENT) == 0);
    assert(response.http_status == 0 && response.failure == NULL && response.read == NULL);
    assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                            &error));
    assert(strcmp(error.code, "UPDATE_TRANSPORT_MISSING") == 0);
    assert(strcmp(error.title, "libcurl is missing or too old") == 0);
    /* #5167: a libcurl is often installed and only too old, so the card says how new. */
    assert(strstr(error.message, "libcurl, version 7.66 or newer") != NULL);
    assert(strstr(error.message, "Install or update libcurl") != NULL);
    assert(strstr(error.message, "libcurl") && strstr(error.message, "release page"));
    /* libcurl is looked for once per run (curl_system_api), so only a restart finds a new copy. */
    assert(strstr(error.message, "restart Nakagawa") && !strstr(error.message, "try again"));
    assert(!strstr(error.message, "Windows") && !strstr(error.message, "phone"));
    assert(!nk_update_download(curl_transport_open, &transport, &release, keys, downloads, NULL,
                               NULL, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_TRANSPORT_MISSING") == 0 && zip[0] == '\0');
    assert(g_curl.easy_inits == 0 && g_curl.multi_inits == 0 && g_curl.requests == 0);
    printf("[UPDATE_CHECK_TEST] no libcurl: PASS\n");
}

static void test_curl_check(const PackageCurlApi *api) {
    CurlTransport transport = curl_transport(api, NULL);
    NkUpdateCheckResult result;
    NkUpdateError error;
    FakeCurlAnswer *answer;
    /* The one request Check for updates makes: GitHub's latest full release, asked for
       with the same user agent as on Windows, the body arriving a few bytes at a time. */
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, k_latest_release);
    answer->chunk = 7u;
    assert(nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result, &error));
    assert(result.newer && strcmp(result.newest.tag, "v1.0.0") == 0 && result.newest.has_zip);
    assert(strcmp(result.newest.zip_name, "nakagawa-recomp-1.0.0-linux-x64.tar.gz") == 0);
    assert(g_curl.requests == 1);
    assert(strcmp(g_curl.urls[0], "https://api.github.com/repos/Jstar269/nakagawa-recomp/"
                                  "releases/latest") == 0);
    assert(strcmp(g_curl.user_agent, "NakagawaRecomp/UpdateCheck") == 0);
    /* Every chunk but the first waited for the one before it to be read, and none was lost
       (the release above was read whole). */
    assert(g_curl.pauses > 10 && g_curl.pauses == g_curl.unpauses);
    assert_curl_idle();
    /* The same answer in one piece, and with no Content-Length at all. */
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, k_latest_release);
    answer->announced = -1;
    assert(nk_update_check(&k_linux, curl_transport_open, &transport, "1.0.0", &result, &error));
    assert(!result.newer && g_curl.requests == 1 && g_curl.pauses == 0);
    assert_curl_idle();
    /* A libcurl too old to say the length reads the same. */
    fake_curl_reset();
    g_curl.no_length_info = true;
    (void)fake_curl_answer(OK_HEADERS, k_latest_release);
    assert(nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result, &error));
    assert_curl_idle();
    /* No full release yet: GitHub answers 404, which is "no releases", not a failure to
       reach it. Any other refusal says that GitHub refused (#5568). */
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 404 Not Found\r\n\r\n", "{\"message\":\"Not Found\"}");
    assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                            &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0 && error.detail[0] == '\0');
    assert(g_curl.requests == 1);
    assert_curl_idle();
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 403 Forbidden\r\n\r\n", "{\"message\":\"rate limit\"}");
    assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                            &error));
    assert(strcmp(error.code, "UPDATE_GITHUB_REFUSED") == 0 && g_curl.requests == 1);
    assert(strcmp(error.detail, "HTTP 403") == 0);
    assert_curl_idle();
    printf("[UPDATE_CHECK_TEST] check through libcurl: PASS\n");
}

/* Go offline (#4959): the one HTTPS client every internet feature uses. Nothing is asked for, a
   request on its way ends at its next step, and once online again the same transport and the same
   cancel work as before. */
static void test_curl_offline(const PackageCurlApi *api) {
    PackageHttpCancel *cancel = package_http_cancel_create();
    CurlTransport transport = curl_transport(api, cancel);
    PackageCurlClient client = { api, cancel, NULL };
    PackageHttpResponse response;
    PackageHttpHop hop;
    unsigned char part[4];
    size_t got = 0u;
    FakeCurlAnswer *answer;
    assert(cancel);
    nk_offline_force_for_test(true);
    fake_curl_reset();
    assert(!curl_transport_open(&transport, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS, &response));
    assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    assert(!package_http_open_once(package_http_curl_get_once, &client, NULL, NK_UPDATE_RELEASES_URL,
                                   NK_UPDATE_API_HOSTS, &response));
    assert(strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    assert(!package_http_curl_get_once(&client, NK_UPDATE_RELEASES_URL, "test", &hop));
    assert(hop.refused && strcmp(hop.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    assert(g_curl.easy_inits == 0 && g_curl.multi_inits == 0 && g_curl.requests == 0);
    /* This host's own transport, where it has one, says the same before it looks for a client. */
    if (package_builder_native_transport()) {
        assert(!package_builder_native_transport()(NULL, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS,
                                                   &response));
        assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
        assert(!package_builder_native_transport_request(NULL, NK_UPDATE_RELEASES_URL,
                                                         NK_UPDATE_API_HOSTS, "GET", NULL, NULL, 0u,
                                                         &response));
        assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
        assert(!package_builder_native_transport_get_following(
            NULL, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS, &response));
        assert(response.refused && strcmp(response.refused, PACKAGE_HTTP_REFUSED_OFFLINE) == 0);
    }
    /* Turned on while an answer is read: no more of it is taken. */
    nk_offline_force_for_test(false);
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, k_latest_release);
    answer->chunk = 4u;
    assert(curl_transport_open(&transport, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS, &response));
    assert(response.read(response.context, part, sizeof(part), &got) && got > 0u);
    nk_offline_force_for_test(true);
    package_http_end_all();
    got = 1u;
    while (got > 0u && response.read(response.context, part, sizeof(part), &got)) {
        assert(got <= sizeof(part));   /* at most what had already arrived */
    }
    assert(!response.read(response.context, part, sizeof(part), &got));
    response.close(response.context);
    assert_curl_idle();
    /* Off again: nothing was used up. */
    nk_offline_force_for_test(false);
    fake_curl_reset();
    (void)fake_curl_answer(OK_HEADERS, k_latest_release);
    assert(curl_transport_open(&transport, NK_UPDATE_RELEASES_URL, NK_UPDATE_API_HOSTS, &response));
    response.close(response.context);
    assert(g_curl.requests == 1);
    assert_curl_idle();
    package_http_cancel_destroy(cancel);
    printf("[UPDATE_CHECK_TEST] Go offline stops the HTTPS client: PASS\n");
}

/* The same gate in the call slots WinHTTP's requests go through, on every host. */
static void test_offline_call_slot(void) {
    int handle = 0;
    PackageHttpCallSlot slot = { &handle, NULL, false };
    PackageHttpCancel *cancel = package_http_cancel_create();
    assert(cancel);
    nk_offline_force_for_test(true);
    assert(!package_http_call_begin(cancel, &slot) && !package_http_call_begin(NULL, &slot));
    nk_offline_force_for_test(false);
    assert(package_http_call_begin(cancel, &slot) && package_http_call_end(cancel, &slot));
    package_http_cancel_destroy(cancel);
    printf("[UPDATE_CHECK_TEST] Go offline and a request's calls: PASS\n");
}

static void test_latest_release_choice(void) {
    NkUpdateRelease release;
    NkUpdateError error;
    NkUpdateCheckResult result;
    HopScript script;
    /* The release list is GitHub's "latest release": the newest full release, whatever the
       number of Nightlies (pre-releases) published after it (#5102). */
    assert(strcmp(NK_UPDATE_RELEASES_URL,
                  "https://api.github.com/repos/Jstar269/nakagawa-recomp/releases/latest") == 0);
    /* Its answer is one release, read under the rules of a list of one. */
    assert(nk_update_parse_releases(&k_linux, k_latest_release, strlen(k_latest_release),
                                    &release, &error));
    assert(strcmp(release.tag, "v1.0.0") == 0 && release.has_zip && release.has_checksum);
    assert(nk_update_parse_releases(&k_windows, k_latest_release, strlen(k_latest_release),
                                    &release, &error));
    assert(strcmp(release.zip_name, "nakagawa-recomp-1.0.0-windows-x64.zip") == 0);
    assert(!parse("{\"tag_name\":\"v1.0.0\",\"prerelease\":true,\"html_url\":\"" PAGE "v1.0.0\"}",
                  &release, &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    assert(!parse("{\"tag_name\":\"v1.0.0\",\"draft\":true,\"html_url\":\"" PAGE "v1.0.0\"}",
                  &release, &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    assert(!parse("{\"tag_name\":\"v0.1.1-20261225\",\"html_url\":\"" PAGE "v0.1.1-20261225\"}",
                  &release, &error));
    assert(strcmp(error.code, "UPDATE_NO_RELEASES") == 0);
    /* GitHub's error answer is an object too, and not a release. */
    assert(!parse("{\"message\":\"Not Found\"}", &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNREADABLE") == 0);
    assert(!parse("{\"tag_name\":\"v1.0.0\",\"html_url\":\"https://example.com/v1.0.0\"}",
                  &release, &error));
    assert(strcmp(error.code, "UPDATE_ANSWER_UNEXPECTED") == 0);
    {
        static const char *const not_releases[] = { "null", "7", "\"v1.0.0\"", "true", "" };
        for (size_t i = 0; i < sizeof(not_releases) / sizeof(not_releases[0]); i++) {
            assert(!parse(not_releases[i], &release, &error));
            assert(strcmp(error.code, "UPDATE_ANSWER_UNREADABLE") == 0);
        }
    }
    /* On any host's one-request client: 404 is "no releases" (GitHub's answer while the
       repository has no full release), 407 is the network's proxy asking for a sign-in (#5666), every
       other refusal the refused card (#5568), each after one request with its answer closed. */
    {
        static const int statuses[] = { 404, 407, 403, 429, 500, 304 };
        for (size_t i = 0; i < sizeof(statuses) / sizeof(statuses[0]); i++) {
            memset(&script, 0, sizeof(script));
            script_hop(&script, statuses[i], NULL, "{\"message\":\"Not Found\"}");
            assert(!nk_update_check(&k_windows, following_open, &script, "0.0.1", &result,
                                    &error));
            assert(strcmp(error.code, statuses[i] == 404   ? "UPDATE_NO_RELEASES"
                                      : statuses[i] == 407 ? "UPDATE_PROXY_SIGN_IN"
                                                           : "UPDATE_GITHUB_REFUSED") == 0);
            if (statuses[i] != 404 && statuses[i] != 407) {
                assert(strstr(error.message, "GitHub answered") != NULL);
                assert(strstr(error.message, "internet connection") == NULL);
            }
            assert(script.requests == 1 && script.opened == 1 && script.closed == 1);
        }
        /* A proxy that asks for a sign-in answers in GitHub's place: that is not reaching it. */
        memset(&script, 0, sizeof(script));
        script_hop(&script, 407, NULL, "proxy");
        assert(!nk_update_check(&k_windows, following_open, &script, "0.0.1", &result, &error));
        assert(strcmp(error.code, "UPDATE_PROXY_SIGN_IN") == 0);
        assert(strcmp(error.detail, "HTTP 407 (proxy sign-in)") == 0);
        assert(script.requests == 1 && script.opened == 1 && script.closed == 1);
    }
    printf("[UPDATE_CHECK_TEST] latest full release: PASS\n");
}

/* One GET through the client itself, for what the redirect rule never shows. */
static bool curl_get(const PackageCurlApi *api, PackageHttpCancel *cancel, const char *url,
                     const char *user_agent, PackageHttpHop *hop) {
    PackageCurlClient client;
    client.api = api;
    client.cancel = cancel;
    client.key = NULL;
    return package_http_curl_get_once(&client, url, user_agent, hop);
}

/* A scripted redirect, then a cancel before libcurl is asked for the address it named. */
typedef struct {
    HopScript script;
    PackageCurlClient client;
} RedirectThenCancel;

static bool redirect_then_cancel(void *context, const char *url, const char *user_agent,
                                 PackageHttpHop *hop) {
    RedirectThenCancel *state = (RedirectThenCancel *)context;
    if (state->script.requests == 0) {
        return scripted_get_once(&state->script, url, user_agent, hop);
    }
    package_http_cancel(state->client.cancel);
    return package_http_curl_get_once(&state->client, url, user_agent, hop);
}

static void test_curl_answers(const PackageCurlApi *api) {
    static const char url[] = DOWNLOAD "v0.0.2/file";
    PackageHttpHop hop;
    PackageHttpResponse response;
    PackageCurlClient client;
    PackageHttpOptions options = { NK_UPDATE_USER_AGENT, NULL };
    unsigned char bytes[64];
    size_t got = 0;
    client.api = api;
    client.cancel = NULL;
    client.key = NULL;
    /* The keyed GET's client (#2810): the key as libcurl's own bearer option, for that request
       only, redirects still not followed; a key that is no header value sends nothing. */
    {
        static const char *const bad_keys[] = { "", "two words", "a\r\nCookie: b" };
        fake_curl_reset();
        (void)fake_curl_answer("HTTP/1.1 302 Found\r\nLocation: https://example.com/a\r\n\r\n", NULL);
        client.key = "synthetic-key";
        assert(package_http_open_once(package_http_curl_get_once, &client, &options, url,
                                      NK_UPDATE_DOWNLOAD_HOSTS, &response));
        assert(response.http_status == 302 && g_curl.requests == 1 && g_curl.follow == 0);
        assert(g_curl.auth == 64 && strcmp(g_curl.bearer, "synthetic-key") == 0);
        assert(strstr(g_curl.urls[0], "synthetic-key") == NULL);
        response.close(response.context);
        assert_curl_idle();
        for (size_t i = 0; i < sizeof(bad_keys) / sizeof(bad_keys[0]); i++) {
            fake_curl_reset();
            client.key = bad_keys[i];
            assert(!package_http_curl_get_once(&client, url, NK_UPDATE_USER_AGENT, &hop));
            assert(g_curl.requests == 0 && g_curl.bearer[0] == '\0');
            assert(!package_builder_native_transport_get_with_key(
                NULL, "https://example.com/", "example.com", bad_keys[i], &response));
        }
        client.key = NULL;
        fake_curl_reset();
        (void)fake_curl_answer(OK_HEADERS, "hello");
        assert(package_http_curl_get_once(&client, url, NK_UPDATE_USER_AGENT, &hop));
        assert(g_curl.auth == 0 && g_curl.bearer[0] == '\0');
        hop.close(hop.context);
        assert_curl_idle();
        /* One host only, and the address must be on it. */
        assert(!package_builder_native_transport_get_with_key(
            NULL, "https://example.com/", "example.com;example.org", "k", &response));
        assert(!package_builder_native_transport_get_with_key(
            NULL, "https://example.org/", "example.com", "k", &response));
    }
    /* A redirect's Location, however the server cased and spaced the header. */
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 302 Found\r\nlOCATION: \t" ASSET_HOST "a  \r\n"
                           "Content-Length: 0\r\n\r\n", NULL);
    assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.status == 302 && hop.location && strcmp(hop.location, ASSET_HOST "a") == 0);
    assert(strcmp(g_curl.urls[0], url) == 0);
    hop.close(hop.context);
    assert_curl_idle();
    /* An interim answer's Location is not the answer's. */
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 103 Early Hints\r\nLocation: https://example.com/early\r\n"
                           "Content-Type: text/html\r\n\r\nHTTP/1.1 200 OK\r\nContent-Length: 5\r\n"
                           "content-type: application/json; charset=utf-8\r\n\r\n", "hello");
    assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.status == 200 && hop.location == NULL);
    assert(strcmp(hop.media_type, "application/json; charset=utf-8") == 0);
    assert(hop.has_content_length && hop.content_length == 5u);
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 5u);
    assert(memcmp(bytes, "hello", 5u) == 0);
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 0u);   /* the end */
    assert(!hop.read(hop.context, bytes, 0u, &got));
    hop.close(hop.context);
    assert_curl_idle();
    /* Nor is a header that arrives after the body (a trailer). */
    fake_curl_reset();
    fake_curl_answer(OK_HEADERS, "hello")->trailer = "Location: https://example.com/late\r\n";
    assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.location == NULL);
    assert(hop.read(hop.context, bytes, 2u, &got) && got == 2u);
    assert(hop.read(hop.context, bytes + 2, sizeof(bytes) - 2u, &got) && got == 3u);
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 0u);
    assert(hop.location == NULL);
    hop.close(hop.context);
    assert_curl_idle();
    /* And a trailer cannot change the Location the answer was handed out with. */
    fake_curl_reset();
    fake_curl_answer("HTTP/1.1 302 Found\r\nLocation: " ASSET_HOST "a\r\n\r\n", "moved")->trailer =
        "Location: https://example.com/late\r\n";
    assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.status == 302 && hop.location && strcmp(hop.location, ASSET_HOST "a") == 0);
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 5u);
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 0u);
    assert(strcmp(hop.location, ASSET_HOST "a") == 0);
    hop.close(hop.context);
    assert_curl_idle();
    /* A Location longer than the rule carries is an empty one, which no host list allows. */
    {
        static char headers[3100];
        size_t used = (size_t)snprintf(headers, sizeof(headers),
                                       "HTTP/1.1 302 Found\r\nLocation: " ASSET_HOST);
        memset(headers + used, 'a', 2048u);
        snprintf(headers + used + 2048u, sizeof(headers) - used - 2048u, "\r\n\r\n");
        fake_curl_reset();
        (void)fake_curl_answer(headers, NULL);
        assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
        assert(hop.status == 302 && hop.location && hop.location[0] == '\0');
        hop.close(hop.context);
        fake_curl_reset();
        (void)fake_curl_answer(headers, NULL);
        (void)fake_curl_answer(OK_HEADERS, "hello");
        if (package_http_open_following(package_http_curl_get_once, &client, &options, url,
                                        UPDATE_HOSTS, &response)) {
            assert(!package_builder_url_allowed(response.final_url, UPDATE_HOSTS));
            response.close(response.context);
        }
        assert(g_curl.requests == 1);
        assert_curl_idle();
    }
    /* An address or a user agent that would break out of its line is never sent: a
       Location is a server's text. */
    {
        static const char *const unsendable[] = {
            "http://github.com/Jstar269/nakagawa-recomp/releases/download/v0.0.2/file",
            DOWNLOAD "v0.0.2/a b", DOWNLOAD "v0.0.2/a\r\nX-Injected: 1", DOWNLOAD "v0.0.2/a\tb",
            DOWNLOAD "v0.0.2/a\x7f", "", NULL
        };
        fake_curl_reset();
        for (size_t i = 0; i < sizeof(unsendable) / sizeof(unsendable[0]); i++) {
            assert(!curl_get(api, NULL, unsendable[i], NK_UPDATE_USER_AGENT, &hop));
            assert(hop.refused && hop.read == NULL);
        }
        assert(!curl_get(api, NULL, url, "Agent\r\nX-Injected: 1", &hop) && hop.refused);
        assert(!curl_get(api, NULL, url, "", &hop) && hop.refused);
        assert(!curl_get(api, NULL, url, NULL, &hop) && hop.refused);
        assert(g_curl.easy_inits == 0 && g_curl.requests == 0);
        /* The same through the rule: the redirect's target is not asked for. */
        (void)fake_curl_answer("HTTP/1.1 302 Found\r\nLocation: " ASSET_HOST "a b\r\n\r\n", NULL);
        (void)fake_curl_answer(OK_HEADERS, "hello");
        assert(!package_http_open_following(package_http_curl_get_once, &client, &options, url,
                                            UPDATE_HOSTS, &response));
        assert(g_curl.requests == 1);
        /* #5540: the first request was sent, so the redirect failed and nothing says "refused". */
        assert(response.refused == NULL && response.http_status == 302 &&
               response.failure == NULL && response.read == NULL);
        assert_curl_idle();
        /* A first address libcurl does not take is still refused: nothing was sent. */
        fake_curl_reset();
        assert(!package_http_open_following(package_http_curl_get_once, &client, &options,
                                            DOWNLOAD "v0.0.2/a b", UPDATE_HOSTS, &response));
        assert(g_curl.requests == 0 && response.refused != NULL && response.http_status == 0);
        /* A cancel between hops cannot undo the first request. */
        RedirectThenCancel cancelled;
        memset(&cancelled, 0, sizeof(cancelled));
        cancelled.client = client;
        cancelled.client.cancel = package_http_cancel_create();
        assert(cancelled.client.cancel != NULL);
        script_hop(&cancelled.script, 302, ASSET_HOST "a", NULL);
        assert(!package_http_open_following(redirect_then_cancel, &cancelled, &options, url,
                                            UPDATE_HOSTS, &response));
        assert(cancelled.script.requests == 1 && g_curl.requests == 0);
        assert(!response.refused && !response.http_status && !response.read);
        assert(response.failure && strcmp(response.failure, "the request was cancelled") == 0);
        package_http_cancel_destroy(cancelled.client.cancel);
        assert_curl_idle();
    }
    /* The single request of the other features: no redirect is followed, and whatever
       status answers is handed back to read. */
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 302 Found\r\nLocation: " ASSET_HOST "a\r\n\r\n", "moved");
    (void)fake_curl_answer(OK_HEADERS, "hello");
    assert(package_http_open_once(package_http_curl_get_once, &client, &options, url,
                                  UPDATE_HOSTS, &response));
    assert(response.http_status == 302 && strcmp(response.final_url, url) == 0);
    assert(response.read(response.context, bytes, sizeof(bytes), &got) && got == 5u);
    assert(memcmp(bytes, "moved", 5u) == 0);
    response.close(response.context);
    assert(g_curl.requests == 1);
    assert_curl_idle();
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 404 Not Found\r\n\r\n", "gone");
    assert(package_http_open_once(package_http_curl_get_once, &client, &options, url,
                                  UPDATE_HOSTS, &response));
    assert(response.http_status == 404);
    response.close(response.context);
    assert_curl_idle();
    fake_curl_reset();
    assert(!package_http_open_once(package_http_curl_get_once, &client, &options,
                                   "https://example.com/file", UPDATE_HOSTS, &response));
    assert(g_curl.requests == 0 && g_curl.easy_inits == 0);
    /* The rule's own failures name the status that failed them. */
    fake_curl_reset();
    (void)fake_curl_answer("HTTP/1.1 503 Service Unavailable\r\n\r\n", "busy");
    assert(!package_http_open_following(package_http_curl_get_once, &client, &options, url,
                                        UPDATE_HOSTS, &response));
    assert(response.http_status == 503 && response.refused == NULL && response.read == NULL);
    assert_curl_idle();
    printf("[UPDATE_CHECK_TEST] libcurl answers: PASS\n");
}

static void test_curl_failures(const PackageCurlApi *api) {
    static const char url[] = DOWNLOAD "v0.0.2/file";
    CurlTransport transport = curl_transport(api, NULL);
    NkUpdateCheckResult result;
    NkUpdateError error;
    PackageHttpResponse response;
    FakeCurlAnswer *answer;
    /* A certificate libcurl does not accept: no answer, one request, never a second try
       with the check off (every request that starts has both checks on: see
       fake_curl_multi_add_handle). libcurl's words reach the developer log. */
    fake_curl_reset();
    answer = fake_curl_answer(NULL, NULL);
    answer->result = T_CURLE_PEER_FAILED_VERIFICATION;
    assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                            &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    assert(strcmp(error.title, "Couldn't reach GitHub") == 0);
    assert(strcmp(error.detail, T_TLS_FAILURE_WORDS) == 0);
    assert(g_curl.requests == 1);
    for (size_t i = 0; i < g_curl.long_count; i++) {
        if (g_curl.longs[i].option == T_CURLOPT_SSL_VERIFYPEER) assert(g_curl.longs[i].value == 1);
        if (g_curl.longs[i].option == T_CURLOPT_SSL_VERIFYHOST) assert(g_curl.longs[i].value == 2);
    }
    assert_curl_idle();
    fake_curl_reset();
    answer = fake_curl_answer(NULL, NULL);
    answer->result = T_CURLE_PEER_FAILED_VERIFICATION;
    assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
    assert(response.failure && strcmp(response.failure, T_TLS_FAILURE_WORDS) == 0);
    assert(response.http_status == 0 && response.refused == NULL && response.read == NULL);
    assert_curl_idle();
    /* A proxy that asks for a sign-in refuses the tunnel, which libcurl reports as an error and no
       status of the request (#5666): the card names the proxy, and the caller gets the 407. Any
       other answer of a proxy is no connection. */
    {
        static const long tunnels[] = {407, 403, 0};
        for (size_t i = 0; i < sizeof(tunnels) / sizeof(tunnels[0]); i++) {
            const bool asks = tunnels[i] == 407;
            fake_curl_reset();
            answer = fake_curl_answer(NULL, NULL);
            answer->result = T_CURLE_OPERATION_TIMEDOUT;
            answer->tunnel = tunnels[i];
            assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                                    &error));
            assert(strcmp(error.code, asks ? "UPDATE_PROXY_SIGN_IN" : "UPDATE_OFFLINE") == 0);
            assert_curl_idle();
            fake_curl_reset();
            answer = fake_curl_answer(NULL, NULL);
            answer->result = T_CURLE_OPERATION_TIMEDOUT;
            answer->tunnel = tunnels[i];
            assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
            assert(response.http_status == (asks ? 407 : 0) && response.failure != NULL);
            assert_curl_idle();
        }
    }
    /* The answer stops after its headers (a timeout): the read fails, it does not end. */
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, "[");
    answer->result = T_CURLE_OPERATION_TIMEDOUT;
    assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                            &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    assert_curl_idle();
    /* A libcurl that does not take an option the request needs sends nothing. */
    {
        static const int needed[] = {
            T_CURLOPT_URL, T_CURLOPT_USERAGENT, T_CURLOPT_FOLLOWLOCATION,
            T_CURLOPT_SSL_VERIFYPEER, T_CURLOPT_SSL_VERIFYHOST, T_CURLOPT_NOSIGNAL,
            T_CURLOPT_CONNECTTIMEOUT_MS, T_CURLOPT_LOW_SPEED_LIMIT, T_CURLOPT_LOW_SPEED_TIME,
            T_CURLOPT_SUPPRESS_CONNECT_HEADERS, T_CURLOPT_HEADERFUNCTION, T_CURLOPT_HEADERDATA,
            T_CURLOPT_WRITEFUNCTION, T_CURLOPT_WRITEDATA
        };
        for (size_t i = 0; i < sizeof(needed) / sizeof(needed[0]); i++) {
            fake_curl_reset();
            g_curl.refuse_option = needed[i];
            g_curl.refuse_code = T_CURLE_UNKNOWN_OPTION;
            (void)fake_curl_answer(OK_HEADERS, "hello");
            assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
            assert(g_curl.requests == 0 && response.failure != NULL);
            assert_curl_idle();
        }
    }
    /* HTTPS only: by name, by number on a libcurl from before the name, and not at all
       when it takes neither way. */
    fake_curl_reset();
    g_curl.refuse_option = T_CURLOPT_PROTOCOLS_STR;
    g_curl.refuse_code = T_CURLE_UNKNOWN_OPTION;
    (void)fake_curl_answer(OK_HEADERS, "hello");
    assert(curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
    response.close(response.context);
    assert(g_curl.requests == 1 && g_curl.long_count > 0);
    assert(g_curl.longs[g_curl.long_count - 1].option == T_CURLOPT_PROTOCOLS);
    assert(g_curl.longs[g_curl.long_count - 1].value == T_CURLPROTO_HTTPS);
    assert_curl_idle();
    fake_curl_reset();
    g_curl.refuse_option = T_CURLOPT_PROTOCOLS_STR;
    g_curl.refuse_code = T_CURLE_BAD_FUNCTION_ARGUMENT;
    (void)fake_curl_answer(OK_HEADERS, "hello");
    assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
    assert(g_curl.requests == 0);
    assert_curl_idle();
    /* An answer larger than any release list, announced or not, is not read to its end. */
    {
        size_t size = NK_UPDATE_MAX_RELEASES_BYTES + 1u;
        char *huge = (char *)calloc(size, 1u);
        assert(huge);
        memset(huge, ' ', size);
        for (int announced = 0; announced < 2; announced++) {
            fake_curl_reset();
            answer = fake_curl_answer(OK_HEADERS, NULL);
            answer->body = huge;
            answer->body_size = size;
            answer->chunk = 16384u;
            answer->announced = announced ? (long long)size : -1;
            assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                                    &error));
            assert(strcmp(error.code, "UPDATE_ANSWER_TOO_LARGE") == 0);
            assert(g_curl.requests == 1);
            if (announced) assert(g_curl.body_offset == 0u || g_curl.body_offset == 16384u);
            assert_curl_idle();
        }
        /* One piece larger than the client keeps fails the transfer; it is not cut short. */
        fake_curl_reset();
        answer = fake_curl_answer(OK_HEADERS, NULL);
        answer->body = huge;
        answer->body_size = (size_t)1024u * 1024u + 1u;
        answer->announced = -1;
        assert(size > answer->body_size);
        assert(!nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                                &error));
        assert(strcmp(error.code, "UPDATE_OFFLINE") == 0 && g_curl.body_offset == 0u);
        assert_curl_idle();
        free(huge);
    }
#if defined(__linux__) && !defined(__ANDROID__)
    /* A TLS library that writes to a connection the server closed raises SIGPIPE, and an
       unhandled SIGPIPE ends the process. The transport holds it back in its own thread for
       the length of each call, so the check below finishes, and afterwards the thread lets
       SIGPIPE through as before with none left waiting. */
    {
        sigset_t mask;
        sigset_t pending;
        fake_curl_reset();
        g_curl.raise_sigpipe = true;
        (void)fake_curl_answer(OK_HEADERS, k_latest_release);
        assert(nk_update_check(&k_linux, curl_transport_open, &transport, "0.0.1", &result,
                               &error));
        assert(sigprocmask(SIG_BLOCK, NULL, &mask) == 0 && sigismember(&mask, SIGPIPE) == 0);
        assert(sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 0);
        assert_curl_idle();
        printf("[UPDATE_CHECK_TEST] SIGPIPE held back during a request: PASS\n");
    }
#endif
    printf("[UPDATE_CHECK_TEST] libcurl failures: PASS\n");
}

/* What makes Cancel on the page end a stalled request of the system's own connection: the job's
   cancel is handed on to it. Nothing is asked for here. */
static void test_native_transport_gets_the_cancel(void) {
    PackageHttpCancel *cancel = package_http_cancel_create();
    PackageHttpOptions given, native;
    void *context = &given;
    assert(cancel != NULL);
    memset(&given, 0, sizeof(given));
    memset(&native, 0xa5, sizeof(native));
    given.cancel = cancel;
    assert(nk_update_transport(NULL, &context, &native) == package_builder_native_transport());
    assert(context == &native && native.cancel == cancel);
    assert(strcmp(native.user_agent, NK_UPDATE_USER_AGENT) == 0);
    /* A check nobody can cancel. */
    context = NULL;
    assert(nk_update_transport(NULL, &context, &native) == package_builder_native_transport());
    assert(context == &native && native.cancel == NULL);
    /* A caller's own transport keeps its own context. */
    context = cancel;
    assert(nk_update_transport(curl_transport_open, &context, &native) == curl_transport_open);
    assert(context == cancel);
    package_http_cancel_destroy(cancel);
    printf("[UPDATE_CHECK_TEST] the system's connection gets the cancel: PASS\n");
}

static void test_curl_cancel(const PackageCurlApi *api) {
    static const char url[] = DOWNLOAD "v0.0.2/file";
    PackageHttpCancel *cancel = package_http_cancel_create();
    CurlTransport transport;
    PackageHttpResponse response;
    PackageHttpHop hop;
    FakeCurlAnswer *answer;
    unsigned char bytes[8];
    size_t got = 0;
    assert(cancel != NULL);
    transport = curl_transport(api, cancel);
    /* A request that never answers ends within a few short waits of the cancel. */
    fake_curl_reset();
    g_curl.cancel = cancel;
    g_curl.cancel_at_poll = 3;
    fake_curl_answer(OK_HEADERS, "hello")->stall = true;
    assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
    assert(g_curl.requests == 1 && g_curl.polls == 3 && response.read == NULL);
    /* Named as WinHTTP's transport names it (#5168). It may have been sent, so it is no refusal. */
    assert(response.failure && strcmp(response.failure, "the request was cancelled") == 0);
    assert(response.refused == NULL && response.http_status == 0);
    assert_curl_idle();
    /* Once cancelled, nothing more is sent. */
    fake_curl_reset();
    (void)fake_curl_answer(OK_HEADERS, "hello");
    assert(!curl_transport_open(&transport, url, UPDATE_HOSTS, &response));
    assert(response.refused && strcmp(response.refused, "refused: the request was canceled") == 0);
    assert(g_curl.easy_inits == 0 && g_curl.requests == 0);
    package_http_cancel_destroy(cancel);
    /* The same for the single request of the other features, and when the connection fails in
       the moment the cancel arrives. A failure without a cancel keeps libcurl's words. */
    for (int i = 0; i < 3; i++) {
        PackageCurlClient client;
        PackageHttpOptions options = { NK_UPDATE_USER_AGENT, NULL };
        cancel = package_http_cancel_create();
        assert(cancel != NULL);
        client.api = api;
        client.cancel = options.cancel = cancel;
        client.key = NULL;
        fake_curl_reset();
        g_curl.cancel = cancel;
        g_curl.cancel_at_poll = i < 2 ? 1 : 0;
        answer = fake_curl_answer(i == 0 ? OK_HEADERS : "HTTP/1.1 103 Early Hints\r\n\r\n", NULL);
        answer->stall = i == 0;
        answer->result = i == 0 ? 0 : T_CURLE_OPERATION_TIMEDOUT;
        assert(!package_http_open_once(package_http_curl_get_once, &client, &options, url,
                                       UPDATE_HOSTS, &response));
        assert(g_curl.requests == 1 && response.read == NULL);
        if (i < 2) {
            assert(response.failure && strcmp(response.failure, "the request was cancelled") == 0);
            assert(response.refused == NULL);
        } else {
            assert(response.refused == NULL && response.failure &&
                   strcmp(response.failure, "Timeout was reached") == 0);
        }
        assert_curl_idle();
        package_http_cancel_destroy(cancel);
    }
    /* A cancel while the body is read ends the read, and the close gives everything back. */
    cancel = package_http_cancel_create();
    assert(cancel != NULL);
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, "hello, world");
    answer->chunk = 4u;
    assert(curl_get(api, cancel, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 4u);
    package_http_cancel(cancel);
    assert(!hop.read(hop.context, bytes, sizeof(bytes), &got) && got == 0u);
    hop.close(hop.context);
    assert_curl_idle();
    package_http_cancel_destroy(cancel);
    /* Closing an answer part-way (the page's Cancel does this to a download) does the same. */
    fake_curl_reset();
    answer = fake_curl_answer(OK_HEADERS, "hello, world");
    answer->chunk = 4u;
    assert(curl_get(api, NULL, url, NK_UPDATE_USER_AGENT, &hop));
    assert(hop.read(hop.context, bytes, 3u, &got) && got == 3u);
    hop.close(hop.context);
    assert(g_curl.body_offset < answer->body_size);
    assert_curl_idle();
    printf("[UPDATE_CHECK_TEST] libcurl cancel: PASS\n");
}

/* The four requests of a download, the first three good, the release file as given. */
static FakeCurlAnswer *curl_download_script(const char *signature, const char *signature_pq) {
    fake_curl_reset();
    (void)fake_curl_answer(OK_HEADERS, k_good_checksum);
    (void)fake_curl_answer(OK_HEADERS, signature);
    (void)fake_curl_answer(OK_HEADERS, signature_pq);
    return fake_curl_answer(OK_HEADERS, "hello");
}

/* The page's half of a download: whether Cancel was pressed, and how often the download asked. */
typedef struct {
    bool pressed;
    int asked;
} PageCancel;

static bool page_progress(void *context, uint64_t received, uint64_t expected) {
    PageCancel *page = (PageCancel *)context;
    (void)received;
    (void)expected;
    page->asked++;
    return !page->pressed;
}

static void test_curl_download(const PackageCurlApi *api) {
    TestSigner signer = test_key(TEST_SIGNER_LABEL);
    NkUpdateRelease release = synthetic_release();
    CurlTransport transport = curl_transport(api, NULL);
    NkUpdateError error;
    FakeCurlAnswer *file;
    char signature[512];
    const char *signature_pq;
    char downloads[NATIVE_TEST_PATH_MAX];
    char zip[NATIVE_TEST_PATH_MAX + 64];
    char expected_zip[NATIVE_TEST_PATH_MAX + 192];
    int stops = 0;
    sign_minisig(&signer, k_good_checksum, strlen(k_good_checksum), false, TEST_TRUSTED_COMMENT,
                 signature, sizeof(signature));
    signature_pq = sign_minisig2(&signer, k_good_checksum, strlen(k_good_checksum),
                                 TEST_TRUSTED_COMMENT);
    snprintf(downloads, sizeof(downloads), "%s%ccurl-downloads", native_test_get_root(),
             nk_platform_path_separator());
    snprintf(expected_zip, sizeof(expected_zip), "%s%c%s", downloads,
             nk_platform_path_separator(), release.zip_name);
    test_curl_missing(&signer.keys, downloads);

    /* Good, the file by way of GitHub's redirect to its asset host: checked against the
       signed SHA-256 and kept. */
    file = curl_download_script(signature, signature_pq);
    file->headers = "HTTP/1.1 302 Found\r\nLocation: " ASSET_HOST "asset\r\n\r\n";
    file->body = "redirecting";
    file->body_size = 11u;
    file->announced = 11;
    fake_curl_answer(OK_HEADERS, "hello")->chunk = 2u;
    assert(nk_update_download(curl_transport_open, &transport, &release, &signer.keys, downloads,
                              NULL, NULL, zip, sizeof(zip), NULL, &error));
    assert(strcmp(zip, expected_zip) == 0 && g_curl.requests == 5);
    assert(strcmp(g_curl.urls[0], release.checksum_url) == 0);
    assert(strcmp(g_curl.urls[1], release.signature_url) == 0);
    assert(strcmp(g_curl.urls[2], release.signature_pq_url) == 0);
    assert(strcmp(g_curl.urls[3], release.zip_url) == 0);
    assert(strcmp(g_curl.urls[4], ASSET_HOST "asset") == 0);
    assert(strcmp(g_curl.user_agent, NK_UPDATE_USER_AGENT) == 0);
    {
        char saved[8] = { 0 };
        FILE *saved_file = nk_fopen_utf8(zip, "rb");
        assert(saved_file && fread(saved, 1, sizeof(saved), saved_file) == 5);
        fclose(saved_file);
        assert(memcmp(saved, "hello", 5) == 0);
    }
    assert_curl_idle();
    assert(nk_remove_utf8(zip) == 0);

    /* A redirect off the download hosts is refused and its target never asked for; so is
       one with no host of its own. */
    {
        static const char *const off_list[] = {
            "HTTP/1.1 302 Found\r\nLocation: https://example.com/asset\r\n\r\n",
            "HTTP/1.1 302 Found\r\nLocation: https://github.com.example.com/asset\r\n\r\n",
            "HTTP/1.1 301 Moved Permanently\r\nLocation: http://github.com/asset\r\n\r\n",
            "HTTP/1.1 307 Temporary Redirect\r\nLocation: /asset\r\n\r\n",
        };
        for (size_t i = 0; i < sizeof(off_list) / sizeof(off_list[0]); i++) {
            file = curl_download_script(signature, signature_pq);
            file->headers = off_list[i];
            (void)fake_curl_answer(OK_HEADERS, "hello");
            assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys,
                                       downloads, NULL, NULL, zip, sizeof(zip), NULL, &error));
            assert(strcmp(error.code, "UPDATE_REDIRECT_REJECTED") == 0);
            assert(g_curl.requests == 4 && zip[0] == '\0');
            assert_nothing_left(expected_zip);
            assert_curl_idle();
        }
    }

    /* A download cut short fails, whether libcurl notices (the announced length was not
       reached) or the server simply stopped; nothing of it is kept. */
    file = curl_download_script(signature, signature_pq);
    file->body = "hel";
    file->body_size = 3u;
    file->announced = 5;
    file->result = T_CURLE_PARTIAL_FILE;
    assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys, downloads,
                               NULL, NULL, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0 && zip[0] == '\0');
    assert_nothing_left(expected_zip);
    assert_curl_idle();
    file = curl_download_script(signature, signature_pq);
    file->body = "hel";
    file->body_size = 3u;
    file->announced = -1;
    assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys, downloads,
                               NULL, NULL, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_INCOMPLETE_DOWNLOAD") == 0 && zip[0] == '\0');
    assert_nothing_left(expected_zip);
    assert_curl_idle();
    /* The right size with other bytes fails the signed SHA-256. */
    file = curl_download_script(signature, signature_pq);
    file->body = "hellx";
    assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys, downloads,
                               NULL, NULL, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0 && zip[0] == '\0');
    assert_nothing_left(expected_zip);
    assert_curl_idle();
    /* A bad signature stops before the file is asked for. */
    {
        char other[512];
        sign_minisig(&signer, "other bytes", 11u, false, TEST_TRUSTED_COMMENT, other,
                     sizeof(other));
        (void)curl_download_script(other, signature_pq);
        assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys,
                                   downloads, NULL, NULL, zip, sizeof(zip), NULL, &error));
        assert(strcmp(error.code, "UPDATE_SIGNATURE_INVALID") == 0 && g_curl.requests == 3);
        assert_nothing_left(expected_zip);
        assert_curl_idle();
    }
    /* Cancel on the page: the download stops, the transfer is closed, nothing is kept. */
    file = curl_download_script(signature, signature_pq);
    file->chunk = 1u;
    assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys, downloads,
                               stop_download, &stops, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0 && stops == 1);
    assert_nothing_left(expected_zip);
    assert_curl_idle();
    /* #5211: the same while the connection stalls, before the first byte of any of the four
       requests and in the middle of the file. The cancel ends the wait itself, within one short
       wait of it, and the page says canceled, not that GitHub was not reached. */
    for (size_t stalled = 0; stalled < 5; stalled++) {
        PackageHttpCancel *cancel = package_http_cancel_create();
        CurlTransport cancellable = curl_transport(api, cancel);
        PageCancel page = { false, 0 };
        assert(cancel != NULL);
        file = curl_download_script(signature, signature_pq);
        file->chunk = 1u;
        if (stalled < 4) g_curl.answers[stalled].stall = true;
        else file->stall_after = 2u;
        g_curl.cancel = cancel;
        g_curl.cancel_at_stall = true;
        g_curl.pressed = &page.pressed;
        assert(!nk_update_download(curl_transport_open, &cancellable, &release, &signer.keys,
                                   downloads, page_progress, &page, zip, sizeof(zip), NULL,
                                   &error));
        assert(page.pressed && page.asked == (stalled < 4 ? 1 : 3));
        assert(strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0);
        assert(strcmp(error.title, "Download canceled") == 0);
        assert(g_curl.requests == (stalled < 4 ? stalled + 1u : 4u) && zip[0] == '\0');
        assert_nothing_left(expected_zip);
        assert_curl_idle();
        package_http_cancel_destroy(cancel);
    }
    /* A connection lost with no Cancel is still GitHub not reached. */
    {
        PageCancel page = { false, 0 };
        file = curl_download_script(signature, signature_pq);
        file->result = T_CURLE_OPERATION_TIMEDOUT;
        assert(!nk_update_download(curl_transport_open, &transport, &release, &signer.keys,
                                   downloads, page_progress, &page, zip, sizeof(zip), NULL,
                                   &error));
        assert(strcmp(error.code, "UPDATE_OFFLINE") == 0 && page.asked == 2);
        assert_nothing_left(expected_zip);
        assert_curl_idle();
    }
    printf("[UPDATE_CHECK_TEST] download through libcurl: PASS\n");
}

static void test_linux_transport(void) {
    PackageCurlApi api;
    test_curl_binding();
#if defined(__linux__) && !defined(__ANDROID__)
    test_curl_loader();
#endif
    assert(package_http_curl_bind(&api, fake_curl_lookup, NULL));
    test_latest_release_choice();
    test_curl_check(&api);
    test_curl_offline(&api);
    test_offline_call_slot();
    test_curl_answers(&api);
    test_curl_failures(&api);
    test_native_transport_gets_the_cancel();
    test_curl_cancel(&api);
    test_curl_download(&api);
}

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

/* Android (#5381, #6196): package_builder_download_verified writes the APK to <name>.part. */
static void test_installed_apks_go(void) {
    static const struct {
        const char *name;
        bool goes;   /* while 0.1.1 runs */
    } files[] = {
        {"nakagawa-recomp-0.1.0-android-arm64.apk", true},
        {"nakagawa-recomp-0.1.1-android-arm64.apk", true},
        {"nakagawa-recomp-0.1.1-rc.1-android-arm64.apk", true},
        {"nakagawa-recomp-0.1.0-android-arm64.apk.part", true},
        {"nakagawa-recomp-0.1.1-android-arm64.apk.part", true},
        {"nakagawa-recomp-0.1.1-rc.1-android-arm64.apk.part", true},
        /* Downloaded and not installed yet. */
        {"nakagawa-recomp-0.1.2-android-arm64.apk", false},
        {"nakagawa-recomp-0.1.2-android-arm64.apk.part", false},
        /* Not a file Download names: another build, another name, no version. */
        {"nakagawa-recomp-0.1.0-windows-x64.zip", false},
        {"nakagawa-recomp-0.1.0-android-arm64.apk.part.part", false},
        {"nakagawa-recomp-0.1.0-android-arm64.apk.part.bak", false},
        {"nakagawa-recomp-0.1.0-android-arm64.zip.part", false},
        {"nakagawa-recomp-v0.1.0-android-arm64.apk.part", false},
        {"my-nakagawa-recomp-0.1.0-android-arm64.apk", false},
        {"xxxxxxxx-xxxxxx-0.1.0-android-arm64.apk", false},
        {"nakagawa-recomp-android-arm64.apk", false},
        {"nakagawa-recomp-old-android-arm64.apk", false},
        {"notes.txt", false},
    };
    const char sep = nk_platform_path_separator();
    char downloads[NATIVE_TEST_PATH_MAX + 24];
    char path[NATIVE_TEST_PATH_MAX + 96];
    char folder[NATIVE_TEST_PATH_MAX + 96];
    uint64_t size = 0;
    snprintf(downloads, sizeof(downloads), "%s%cinstalled-apks", native_test_get_root(), sep);
    /* No folder yet: nothing was ever downloaded. */
    assert(nk_update_remove_installed_apks(downloads, "0.1.1") == 0u);
    snprintf(folder, sizeof(folder), "%s%cnakagawa-recomp-0.0.9-android-arm64.apk", downloads, sep);
    assert(nk_platform_mkdir_p(folder));   /* a folder of such a name stays */
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), "%s%c%s", downloads, sep, files[i].name);
        write_file(path);
    }
    /* A version that can't be compared removes nothing. */
    assert(nk_update_remove_installed_apks(downloads, "unknown") == 0u);
    assert(nk_update_remove_installed_apks(downloads, NULL) == 0u);
    assert(nk_update_remove_installed_apks(NULL, "0.1.1") == 0u);
    /* A development build of 0.1.1 is older than 0.1.1. */
    assert(nk_update_remove_installed_apks(downloads, "0.1.0-dev") == 0u);
    snprintf(path, sizeof(path), "%s%cnakagawa-recomp-0.0.9-android-arm64.apk.part", downloads, sep);
    assert(nk_platform_mkdir_p(path));
#if !defined(_WIN32) && !defined(_WIN64)
    char link[NATIVE_TEST_PATH_MAX + 96];
    snprintf(link, sizeof(link), "%s/nakagawa-recomp-0.0.8-android-arm64.apk.part", downloads);
    assert(symlink("notes.txt", link) == 0);
#endif
    assert(nk_update_remove_installed_apks(downloads, "0.1.1") == 6u);
    assert(nk_platform_inspect_entry(path, &size) == NK_ENTRY_DIRECTORY);
#if !defined(_WIN32) && !defined(_WIN64)
    assert(nk_platform_inspect_entry(link, &size) == NK_ENTRY_OTHER);
    assert(unlink(link) == 0);
#endif
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        snprintf(path, sizeof(path), "%s%c%s", downloads, sep, files[i].name);
        assert(nk_platform_file_exists(path) == !files[i].goes);
    }
    assert(nk_platform_inspect_entry(folder, &size) == NK_ENTRY_DIRECTORY);
    assert(nk_update_remove_installed_apks(downloads, "0.1.1") == 0u);
    assert(nk_platform_remove_tree(downloads, NULL));
    printf("[UPDATE_CHECK_TEST] an installed APK goes and nothing else: PASS\n");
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
    /* What makes <install> a release folder: the Windows ZIP's START HERE.txt; on Linux the
       SHA256SUMS.txt every release folder holds (#5102). */
    snprintf(marker, sizeof(marker), "%s%c%s", install, sep,
             nk_platform_host_kind() == NK_HOST_WINDOWS ? "START HERE.txt" : "SHA256SUMS.txt");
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
    /* Only a plain ZIP or Linux archive name. */
    assert(!nk_update_install_folder(bin, downloads, "x.tar", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, "../x.zip", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, ".zip", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, ".tar.gz", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, "../x.tar.gz", out, sizeof(out)));
    assert(!nk_update_install_folder(bin, downloads, "x.gz", out, sizeof(out)));
    /* #5102: the Linux archive's folder is its name without ".tar.gz", beside the running
       version from a release folder, else in the downloads folder. Failing-before: only a
       ".zip" name was taken, so Linux had no folder to install into. */
    {
        const char *archive = "nakagawa-recomp-0.0.2-linux-x64.tar.gz";
        snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-linux-x64", games, sep);
        assert(nk_update_install_folder(bin, downloads, archive, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-linux-x64", downloads, sep);
        assert(nk_update_install_folder(install, downloads, archive, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-linux-x64", games, sep);
        assert(nk_update_portable_install_folder(bin, archive, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        assert(!nk_update_portable_install_folder(bin, "x.tar", out, sizeof(out)));
    }
    /* The other host's marker alone does not make a release folder. */
    {
        char other_marker[NATIVE_TEST_PATH_MAX + 72];
        snprintf(other_marker, sizeof(other_marker), "%s%c%s", install, sep,
                 nk_platform_host_kind() == NK_HOST_WINDOWS ? "SHA256SUMS.txt" : "START HERE.txt");
        assert(nk_remove_utf8(marker) == 0);
        write_file(other_marker);
        snprintf(expected, sizeof(expected), "%s%cnakagawa-recomp-0.0.2-windows-x64", downloads, sep);
        assert(nk_update_install_folder(bin, downloads, zip, out, sizeof(out)));
        assert(strcmp(out, expected) == 0);
        assert(nk_remove_utf8(other_marker) == 0);
        write_file(marker);
    }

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
        assert(nk_remove_utf8(marker) == 0);         /* the release-folder marker deleted */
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
#if defined(_WIN32) || defined(_WIN64) || (defined(__linux__) && !defined(__ANDROID__))
        /* An existing folder is never written into. */
        assert(!nk_update_install("missing.zip", install, log_path, NULL, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_EXISTS") == 0);
        assert(nk_platform_file_exists(marker));
        /* The launcher offers the download exactly where install works: Windows, and the
           Linux build that has a release file to unpack (#5102). */
        assert(nk_update_install_supported() ==
               (nk_platform_host_kind() == NK_HOST_WINDOWS ||
                nk_update_host_target().platform == NK_UPDATE_PLATFORM_LINUX_X64));
        assert(nk_update_check_supported());   /* the player may offer the check (#5840) */
#elif defined(__ANDROID__)
        /* The system installer takes the APK; a download that is gone is named. */
        assert(!nk_update_install("missing.zip", install, log_path, NULL, &error));
        assert(strcmp(error.code, "UPDATE_DOWNLOAD_REMOVED") == 0);
        assert(nk_update_install_supported());
#else
        assert(!nk_update_install("missing.zip", install, log_path, NULL, &error));
        assert(strcmp(error.code, "UPDATE_PLATFORM_UNSUPPORTED") == 0);
        assert(!nk_update_install_supported());
        assert(!nk_update_check_supported());
#endif
    }
    printf("[UPDATE_CHECK_TEST] install folder: PASS\n");
}

/* Install on Android (part 5 of #5102): what the system installer answered becomes the page's
   result. Only an install Android finished succeeds; the player's own Cancel on Android's prompt,
   the permission still to give, another certificate and a refusal each name what happened, and
   an answer the app does not know is a refusal, never a success. */
static void test_android_install_outcomes(void) {
    static const struct {
        int outcome;
        bool ok;
        const char *code;
    } cases[] = {
        {NK_ANDROID_UPDATE_INSTALLED, true, ""},
        {NK_ANDROID_UPDATE_NEEDS_PERMISSION, false, "UPDATE_INSTALL_PERMISSION"},
        {NK_ANDROID_UPDATE_CANCELLED, false, "UPDATE_INSTALL_CANCELLED"},
        {NK_ANDROID_UPDATE_NOT_THIS_APP, false, "UPDATE_INSTALL_NOT_THIS_APP"},
        {NK_ANDROID_UPDATE_FAILED, false, "UPDATE_INSTALL_REFUSED"},
        {NK_ANDROID_UPDATE_NO_WINDOW, false, "UPDATE_INSTALL_REFUSED"},
        {NK_ANDROID_UPDATE_CHANGED, false, "UPDATE_HASH_MISMATCH"},
        {NK_ANDROID_UPDATE_MISSING, false, "UPDATE_DOWNLOAD_REMOVED"},
        {42, false, "UPDATE_INSTALL_REFUSED"},
        {-1, false, "UPDATE_INSTALL_REFUSED"},
    };
    /* AppUpdateProbe checks the same numbers on the Java side of the bridge. */
    assert(NK_ANDROID_UPDATE_CHANGED == 6 && NK_ANDROID_UPDATE_MISSING == 7);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        NkUpdateError error;
        snprintf(error.code, sizeof(error.code), "STALE");
        assert(nk_update_android_install_outcome(cases[i].outcome, &error) == cases[i].ok);
        assert(strcmp(error.code, cases[i].code) == 0);
        if (cases[i].outcome == NK_ANDROID_UPDATE_CHANGED || cases[i].outcome == NK_ANDROID_UPDATE_MISSING) {
            assert(!nk_update_error_leaves_checked_download(error.code));
            assert(!strcmp(error.message, cases[i].outcome == NK_ANDROID_UPDATE_MISSING
                ? "The download is no longer on this device. Download it again."
                : "The download changed after Nakagawa checked it, so it wasn't installed. Download it again."));
        }
        assert(error.retry_install == (cases[i].outcome == NK_ANDROID_UPDATE_NEEDS_PERMISSION ||
                                       cases[i].outcome == NK_ANDROID_UPDATE_CANCELLED ||
                                       cases[i].outcome == NK_ANDROID_UPDATE_NO_WINDOW));
        assert(cases[i].ok ? error.message[0] == '\0' : error.message[0] != '\0');
        assert(cases[i].ok ? error.title[0] == '\0' : error.title[0] != '\0');
    }
    {
        NkUpdateError error;
        assert(!nk_update_android_install_outcome(NK_ANDROID_UPDATE_CANCELLED, &error));
        assert(strstr(error.message, "Nothing was changed") != NULL);
    }
    printf("[UPDATE_CHECK_TEST] android install outcomes: PASS\n");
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

#if defined(_WIN32) || defined(_WIN64) || (defined(__linux__) && !defined(__ANDROID__))
    /* Through the install itself: a marked leftover beside a new target no longer stops
       it; a missing archive fails next, and removes the staging folder. */
    {
        char target[NATIVE_TEST_PATH_MAX + 40];
        char log_path[NATIVE_TEST_PATH_MAX + 24];
        snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.1.0-windows-x64",
                 native_test_get_root(), sep);
        snprintf(log_path, sizeof(log_path), "%s%cinstall-retry.log", native_test_get_root(), sep);
        assert(nk_update_claim_staging(staging, &error));
        NkUpdateArchiveIdentity identity;
        memset(&identity, 0, sizeof(identity));
        memset(identity.sha256, 'a', sizeof(identity.sha256) - 1);
        identity.size_bytes = 1;
        assert(!nk_update_install("missing.zip", target, log_path, &identity, &error));
        assert(strcmp(error.code, "UPDATE_DOWNLOAD_REMOVED") == 0);
        /* Nothing to compare it with: refused, whatever the file is. */
        assert(!nk_update_install("missing.zip", target, log_path, NULL, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") == 0);
        assert(nk_platform_path_missing(staging));
        assert(nk_platform_path_missing(target));
        /* An unmarked folder still stops it, untouched. */
        assert(nk_platform_mkdir_p(staging));
        write_file(theirs);
        assert(!nk_update_install("missing.zip", target, log_path, NULL, &error));
        assert(strcmp(error.code, "UPDATE_INSTALL_LEFTOVER") == 0);
        assert(nk_platform_file_exists(theirs));
        assert(nk_platform_remove_tree(staging, NULL));
    }
#endif
    printf("[UPDATE_CHECK_TEST] interrupted install staging: PASS\n");
}

/* The computer of nk_update_move_staging: refuses the first `mark_refusals` removals of the mark
   and the first `refusals` renames, then does them. */
typedef struct {
    const char *staging;
    const char *mark;
    unsigned refusals;
    int error;
    const char *appears;   /* a folder that is there once a rename was refused, or NULL */
    unsigned renames, pauses, waited_ms;
    unsigned mark_refusals, removals;
} MoveFixture;

#define MOVE_FIXTURE_HELD 32
#define MOVE_FIXTURE_OTHER 17

static int move_fixture_remove(void *context, const char *path, int *os_error) {
    MoveFixture *fixture = (MoveFixture *)context;
    assert(strcmp(path, fixture->mark) == 0);
    if (++fixture->removals <= fixture->mark_refusals) {
        *os_error = fixture->error;
        return -1;
    }
    return nk_remove_utf8(path);
}

static int move_fixture_rename(void *context, const char *from, const char *to, int *os_error) {
    MoveFixture *fixture = (MoveFixture *)context;
    /* The folder that takes the new name never carries the mark. */
    assert(strcmp(from, fixture->staging) == 0 && nk_platform_path_missing(fixture->mark));
    if (++fixture->renames <= fixture->refusals) {
        if (fixture->appears) assert(nk_platform_mkdir_p(fixture->appears));
        *os_error = fixture->error;
        return -1;
    }
    return nk_rename_utf8(from, to);
}

static bool move_fixture_held(void *context, int os_error) {
    (void)context;
    return os_error == MOVE_FIXTURE_HELD;
}

static void move_fixture_pause(void *context, unsigned milliseconds) {
    MoveFixture *fixture = (MoveFixture *)context;
    /* A player closed now leaves a folder the next install knows as its own. */
    assert(nk_platform_file_exists(fixture->mark));
    fixture->pauses++;
    fixture->waited_ms += milliseconds;
}

#if defined(_WIN32) || defined(_WIN64)
/* Windows' own refusal, for a file in the folder that is let go in the second wait. */
typedef struct {
    FILE *file;
    unsigned removals, renames, pauses;
} MoveHeldFile;

static int move_held_remove(void *context, const char *path, int *os_error) {
    int removed = nk_remove_utf8(path);
    *os_error = removed == 0 ? 0 : nk_platform_last_os_error();
    ((MoveHeldFile *)context)->removals++;
    return removed;
}

static int move_held_rename(void *context, const char *from, const char *to, int *os_error) {
    int moved = nk_rename_utf8(from, to);
    *os_error = moved == 0 ? 0 : nk_platform_last_os_error();
    ((MoveHeldFile *)context)->renames++;
    return moved;
}

static bool move_held_held(void *context, int os_error) {
    (void)context;
    return nk_platform_os_error_is_held(os_error);
}

static void move_held_pause(void *context, unsigned milliseconds) {
    MoveHeldFile *held = (MoveHeldFile *)context;
    (void)milliseconds;
    if (++held->pauses == 2u) {
        fclose(held->file);
        held->file = NULL;
    }
}
#endif

/* #5900: a program that holds a file of the new version for a moment does not fail the
   install; one that never lets go, and any other error, does. */
static void test_move_staging_waits(void) {
    char sep = nk_platform_path_separator();
    char staging[NATIVE_TEST_PATH_MAX + 64];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char mark[NATIVE_TEST_PATH_MAX + 128];
    char program[NATIVE_TEST_PATH_MAX + 96];
    char moved[NATIVE_TEST_PATH_MAX + 64];
    char moved_mark[NATIVE_TEST_PATH_MAX + 128];
    NkUpdateError error;
    MoveFixture fixture;
    NkUpdateMoveHost host = {move_fixture_remove, move_fixture_rename, move_fixture_held,
                             move_fixture_pause, &fixture};
    snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.5.0-windows-x64",
             native_test_get_root(), sep);
    snprintf(staging, sizeof(staging), "%s.partial", target);
    snprintf(mark, sizeof(mark), "%s%c%s", staging, sep, NK_UPDATE_STAGING_MARK);
    snprintf(program, sizeof(program), "%s%cplayer.exe", staging, sep);
    snprintf(moved, sizeof(moved), "%s%cplayer.exe", target, sep);
    snprintf(moved_mark, sizeof(moved_mark), "%s%c%s", target, sep, NK_UPDATE_STAGING_MARK);

    /* Held for two tries. */
    assert(nk_update_claim_staging(staging, &error));
    write_file(program);
    fixture = (MoveFixture){staging, mark, 2u, MOVE_FIXTURE_HELD, NULL, 0u, 0u, 0u, 0u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_DONE);
    assert(fixture.renames == 3u && fixture.pauses == 2u);
    assert(nk_platform_file_exists(moved) && nk_platform_path_missing(moved_mark));
    assert(nk_platform_path_missing(staging));
    assert(nk_platform_remove_tree(target, NULL));

    /* Held for good: a fixed number of tries, then the clean-up. */
    assert(nk_update_claim_staging(staging, &error));
    write_file(program);
    fixture = (MoveFixture){staging, mark, 1000u, MOVE_FIXTURE_HELD, NULL, 0u, 0u, 0u, 0u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_FAILED);
    assert(fixture.renames == NK_UPDATE_MOVE_TRIES);
    assert(fixture.pauses == NK_UPDATE_MOVE_TRIES - 1u && fixture.waited_ms <= 10000u);
    assert(nk_platform_path_missing(staging) && nk_platform_path_missing(target));

    /* Any other error: one try, no wait. */
    assert(nk_update_claim_staging(staging, &error));
    fixture = (MoveFixture){staging, mark, 1000u, MOVE_FIXTURE_OTHER, NULL, 0u, 0u, 0u, 0u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_FAILED);
    assert(fixture.renames == 1u && fixture.pauses == 0u);
    assert(nk_platform_path_missing(staging));

    /* Access denied because the new folder's name is taken: waiting would not help. */
    assert(nk_update_claim_staging(staging, &error));
    fixture = (MoveFixture){staging, mark, 1000u, MOVE_FIXTURE_HELD, target, 0u, 0u, 0u, 0u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_FAILED);
    assert(fixture.renames == 1u && fixture.pauses == 0u);
    assert(nk_platform_path_missing(staging) && nk_platform_dir_exists(target));
    assert(nk_platform_remove_tree(target, NULL));

    /* The mark itself held from the first try on: waited for like any other file. */
    assert(nk_update_claim_staging(staging, &error));
    write_file(program);
    fixture = (MoveFixture){staging, mark, 0u, MOVE_FIXTURE_HELD, NULL, 0u, 0u, 0u, 2u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_DONE);
    assert(fixture.removals == 3u && fixture.renames == 1u && fixture.pauses == 2u);
    assert(nk_platform_file_exists(moved) && nk_platform_path_missing(moved_mark));
    assert(nk_platform_path_missing(staging));
    assert(nk_platform_remove_tree(target, NULL));

    /* The mark held for good: the same number of tries, and no rename. */
    assert(nk_update_claim_staging(staging, &error));
    fixture = (MoveFixture){staging, mark, 0u, MOVE_FIXTURE_HELD, NULL, 0u, 0u, 0u, 1000u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_MARK_LEFT);
    assert(fixture.removals == NK_UPDATE_MOVE_TRIES && fixture.renames == 0u);
    assert(fixture.pauses == NK_UPDATE_MOVE_TRIES - 1u);
    assert(nk_platform_path_missing(staging) && nk_platform_path_missing(target));

    /* The mark refused for another reason: one try, no wait. */
    assert(nk_update_claim_staging(staging, &error));
    fixture = (MoveFixture){staging, mark, 0u, MOVE_FIXTURE_OTHER, NULL, 0u, 0u, 0u, 1000u, 0u};
    assert(nk_update_move_staging(staging, target, &host) == NK_UPDATE_MOVE_MARK_LEFT);
    assert(fixture.removals == 1u && fixture.renames == 0u && fixture.pauses == 0u);
    assert(nk_platform_path_missing(staging));

#if defined(_WIN32) || defined(_WIN64)
    /* The mark open in another handle that shares no deletion. */
    {
        MoveHeldFile held = {NULL, 0u, 0u, 0u};
        NkUpdateMoveHost windows = {move_held_remove, move_held_rename, move_held_held,
                                    move_held_pause, &held};
        assert(nk_update_claim_staging(staging, &error));
        write_file(program);
        held.file = nk_fopen_utf8(mark, "rb");
        assert(held.file != NULL);
        assert(nk_update_move_staging(staging, target, &windows) == NK_UPDATE_MOVE_DONE);
        assert(held.removals == 3u && held.renames == 1u && held.pauses == 2u);
        assert(nk_platform_file_exists(moved) && nk_platform_path_missing(moved_mark));
        assert(nk_platform_remove_tree(target, NULL));
        printf("[UPDATE_CHECK_TEST] a held staging mark: PASS\n");
    }
    {
        MoveHeldFile held = {NULL, 0u, 0u, 0u};
        NkUpdateMoveHost windows = {move_held_remove, move_held_rename, move_held_held,
                                    move_held_pause, &held};
        assert(nk_update_claim_staging(staging, &error));
        write_file(program);
        held.file = nk_fopen_utf8(program, "rb");
        assert(held.file != NULL);
        assert(nk_update_move_staging(staging, target, &windows) == NK_UPDATE_MOVE_DONE);
        assert(held.renames == 3u && held.pauses == 2u);
        assert(nk_platform_file_exists(moved) && nk_platform_path_missing(moved_mark));
        assert(nk_platform_remove_tree(target, NULL));
    }
#endif
    /* This computer's own calls. */
    assert(nk_update_claim_staging(staging, &error));
    write_file(program);
    assert(nk_update_move_staging(staging, target, NULL) == NK_UPDATE_MOVE_DONE);
    assert(nk_platform_file_exists(moved) && nk_platform_path_missing(moved_mark));
    assert(nk_platform_remove_tree(target, NULL));
    printf("[UPDATE_CHECK_TEST] the new version's folder waits for a held file: PASS\n");
}

#if defined(_WIN32) || defined(_WIN64) || (defined(__linux__) && !defined(__ANDROID__))
static bool fixture_archive_identity(const char *path, NkUpdateArchiveIdentity *identity) {
    FILE *file = nk_fopen_utf8(path, "rb");
    NkSha256 hash;
    unsigned char buffer[4096];
    unsigned char bytes[32];
    size_t count;
    bool ok;
    if (!file) return false;
    identity->size_bytes = 0;
    nk_sha256_init(&hash);
    while ((count = fread(buffer, 1, sizeof(buffer), file)) != 0) {
        identity->size_bytes += count;
        nk_sha256_update(&hash, buffer, count);
    }
    ok = !ferror(file);
    fclose(file);
    nk_sha256_finish(&hash, bytes);
    for (size_t i = 0; i < sizeof(bytes); i++) {
        snprintf(identity->sha256 + i * 2, 3, "%02x", (unsigned)bytes[i]);
    }
    return ok;
}

/* Existing extraction fixtures supply the digest of their own synthetic input. */
static bool install_fixture(const char *archive, const char *target, const char *log_path,
                            NkUpdateError *error) {
    NkUpdateArchiveIdentity identity;
    assert(fixture_archive_identity(archive, &identity));
    return nk_update_install(archive, target, log_path, &identity, error);
}
#endif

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

/* The ZIP is hashed again at Install: one that changed since its download was verified is
   deleted and nothing is unpacked; one another program is still writing is refused and
   kept. nk_platform_open_read_deny_writes, which the install holds it open with, lets
   Windows' tar.exe read it (test_install_listed_names installs through it) and lets nobody
   write or delete it. */
static void test_install_checks_the_zip_again(void) {
    char sep = nk_platform_path_separator();
    char archive[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char log_path[NATIVE_TEST_PATH_MAX + 24];
    NkUpdateArchiveIdentity identity;
    NkUpdateError error;
    FILE *file;
    bool shared = true;
    snprintf(archive, sizeof(archive), "%s%cchanged.zip", native_test_get_root(), sep);
    snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.4.0-windows-x64",
             native_test_get_root(), sep);
    snprintf(log_path, sizeof(log_path), "%s%cinstall-changed.log", native_test_get_root(), sep);
    write_release_archive(archive, NULL);
    assert(fixture_archive_identity(archive, &identity));

    file = nk_fopen_utf8(archive, "ab");
    assert(file);
    assert(!nk_update_install(archive, target, log_path, &identity, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") == 0);
    assert(strstr(error.message, "couldn't check the download") != NULL);
    assert(nk_platform_file_exists(archive) && nk_platform_path_missing(target));
    fclose(file);

    file = nk_platform_open_read_deny_writes(archive, &shared);
    assert(file && !shared);
    assert(nk_fopen_utf8(archive, "ab") == NULL && nk_remove_utf8(archive) != 0);
    fclose(file);
    assert(nk_update_download_unchanged(archive, &identity));

    /* Another release archive, valid in itself. The check without an install (#5920) only
       says so. */
    write_release_archive(archive, "\r\n");
    assert(!nk_update_download_unchanged(archive, &identity) && nk_platform_file_exists(archive));
    assert(!nk_update_install(archive, target, log_path, &identity, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0);
    assert(nk_platform_path_missing(archive) && nk_platform_path_missing(target));
    assert(strstr(error.message, "Nakagawa deleted it") != NULL);

    /* One that cannot be deleted either: refused the same way, and not called deleted. */
    write_release_archive(archive, "\r\n");
    assert(SetFileAttributesA(archive, FILE_ATTRIBUTE_READONLY));
    assert(!nk_update_install(archive, target, log_path, &identity, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0);
    assert(strstr(error.message, "deleted") == NULL);
    assert(strstr(error.message, "Don't download it by hand") != NULL);
    assert(nk_platform_file_exists(archive) && nk_platform_path_missing(target));
    assert(SetFileAttributesA(archive, FILE_ATTRIBUTE_NORMAL));
    assert(nk_remove_utf8(archive) == 0);

    assert(!nk_update_install(archive, target, log_path, &identity, &error));
    assert(strcmp(error.code, "UPDATE_DOWNLOAD_REMOVED") == 0);
    assert(!nk_platform_file_exists(log_path));   /* tar.exe never ran */
    printf("[UPDATE_CHECK_TEST] install checks the ZIP again: PASS\n");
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
    assert(install_fixture(archive, target, log_path, &error));
    assert(error.code[0] == '\0');
    assert(nk_platform_file_exists(notes));
    assert(nk_platform_remove_tree(target, NULL));

    write_release_archive(archive,
                          "0000000000000000000000000000000000000000000000000000000000000000"
                          "  licenses/../SHA256SUMS.txt\r\n");
    assert(!install_fixture(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0);
    assert(strstr(error.message, "licenses/../SHA256SUMS.txt") != NULL);
    assert(nk_platform_path_missing(target));

    memset(long_line, 'a', sizeof(long_line));
    memcpy(long_line, "0000000000000000000000000000000000000000000000000000000000000000  ", 66);
    memcpy(long_line + sizeof(long_line) - 3, "\r\n", 3);
    write_release_archive(archive, long_line);
    assert(!install_fixture(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    assert(strstr(error.message, "too long") != NULL);
    assert(strstr(error.message, "SHA256SUMS.txt") == NULL);
    assert(nk_platform_path_missing(target));
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] install listed names: PASS\n");
}

/* #5569: tar.exe unpacks a file whose path is past the system's limit, and the player then
   cannot find it: the path is what is wrong, not a file the unpack left out. */
static void test_install_path_past_the_system_limit(void) {
    char sep = nk_platform_path_separator();
    char archive[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char staging[NATIVE_TEST_PATH_MAX + 64];
    char deep[260];
    char name[96];
    char sums[256];
    static const char digest[] =
        "0000000000000000000000000000000000000000000000000000000000000000";
    static const unsigned char end[1024];
    size_t used;
    NkUpdateError error;
    FILE *file;
    snprintf(archive, sizeof(archive), "%s%cdeep.zip", native_test_get_root(), sep);
    memset(name, 'n', sizeof(name) - 1u);
    name[sizeof(name) - 1u] = '\0';
    memcpy(name, "licenses/", 9u);
    file = nk_fopen_utf8(archive, "wb");
    assert(file);
    snprintf(sums, sizeof(sums), "%s  bin/nakagawa_player.exe\r\n%s  %s\r\n", digest, digest, name);
    tar_add(file, "bin/nakagawa_player.exe", "synthetic player\n");
    tar_add(file, name, "synthetic notes\n");
    tar_add(file, "SHA256SUMS.txt", sums);
    assert(fwrite(end, 1, sizeof(end), file) == sizeof(end));
    assert(fclose(file) == 0);

    /* The staging folder and its mark fit under 260 characters; the listed name does not. */
    used = (size_t)snprintf(deep, sizeof(deep), "%s%c", native_test_get_root(), sep);
    assert(used < 200u);
    memset(deep + used, 'd', 200u - used);
    deep[200] = '\0';
    snprintf(staging, sizeof(staging), "%s.partial%c%s", deep, sep, name);
    if (!nk_platform_path_exceeds_limit(staging, false)) {
        printf("[UPDATE_CHECK_TEST] install past the path limit: SKIP (this process has long paths)\n");
        g_skipped++;
        assert(nk_remove_utf8(archive) == 0);
        return;
    }
    assert(!install_fixture(archive, deep, NULL, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    assert(strstr(error.message, "whose path is too long") != NULL);
    assert(strstr(error.message, "Windows Security") == NULL);
    snprintf(staging, sizeof(staging), "%s.partial", deep);
    assert(nk_platform_path_missing(deep) && nk_platform_path_missing(staging));

    /* A folder whose own files do not fit is the same card, before anything is made. */
    memset(deep + 200, 'd', 40u);
    deep[240] = '\0';
    assert(!install_fixture(archive, deep, NULL, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    snprintf(staging, sizeof(staging), "%s.partial", deep);
    assert(nk_platform_path_missing(staging));

    /* The same archive in a shorter folder installs. */
    snprintf(target, sizeof(target), "%s%cshort", native_test_get_root(), sep);
    assert(install_fixture(archive, target, NULL, &error));
    assert(nk_platform_remove_tree(target, NULL));
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] install past the path limit: PASS\n");
}

/* An unpack that tar.exe ends with an error names the tool's output file only when the
   player gave it one; with no log folder (NULL) no sentence points at output that was never
   kept (#5216). Either way the next step is to unpack the ZIP by hand. A ZIP that unpacks
   but loses a listed file is a different stop, UPDATE_INSTALL_INCOMPLETE, which names it. */
static void test_install_unpack_failures(void) {
    char sep = nk_platform_path_separator();
    char archive[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char log_path[NATIVE_TEST_PATH_MAX + 24];
    NkUpdateError error;
    FILE *not_a_zip;
    snprintf(archive, sizeof(archive), "%s%cbroken.zip", native_test_get_root(), sep);
    snprintf(target, sizeof(target), "%s%cnakagawa-recomp-0.3.0-windows-x64",
             native_test_get_root(), sep);
    snprintf(log_path, sizeof(log_path), "%s%cinstall-unpack.log", native_test_get_root(), sep);
    not_a_zip = nk_fopen_utf8(archive, "wb");
    assert(not_a_zip);
    assert(fputs("this is not an archive\n", not_a_zip) >= 0);
    fclose(not_a_zip);

    assert(!install_fixture(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
    assert(strstr(error.message, "stopped with code") != NULL);
    assert(strstr(error.message, "Couldn't unpack the new version (Windows' archive tool ") == error.message);
    assert(strstr(error.message, log_path) != NULL);
    assert(strstr(error.message, "You can also unpack the ZIP yourself.") != NULL);
    assert(nk_platform_file_exists(log_path));
    assert(nk_platform_path_missing(target));

    assert(!install_fixture(archive, target, NULL, &error));
    assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
    assert(strstr(error.message, "stopped with code") != NULL);
    assert(strstr(error.message, "details") == NULL);
    assert(strstr(error.message, "logs folder") == NULL);
    assert(strstr(error.message, "). You can also unpack the ZIP yourself.") != NULL);
    assert(nk_platform_path_missing(target));

    /* Unpacked whole, but without the player the release lists. */
    {
        FILE *rewrite = nk_fopen_utf8(archive, "wb");
        static const unsigned char end[1024];
        char sums[256];
        assert(rewrite);
        snprintf(sums, sizeof(sums), "%s  bin/nakagawa_player.exe\r\n",
                 "0000000000000000000000000000000000000000000000000000000000000000");
        tar_add(rewrite, "licenses/notes..txt", "synthetic notes\n");
        tar_add(rewrite, "SHA256SUMS.txt", sums);
        assert(fwrite(end, 1, sizeof(end), rewrite) == sizeof(end));
        fclose(rewrite);
    }
    assert(!install_fixture(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0);
    assert(strstr(error.message, "bin/nakagawa_player.exe") != NULL);
    assert(nk_platform_path_missing(target));
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] install unpack failures: PASS\n");
}
#endif

/* #5102 review: the unpacker's command line. On Linux it starts with --no-same-owner and
   --no-same-permissions, so tar run as root never applies the archive's owners or its
   setuid, setgid and sticky bits, and a relative archive path gets "./" first, so a colon
   before its first "/" is never read as host:file. Failing-before: neither flag was passed. */
static void test_unpack_argv(void) {
    const char *argv[NK_UPDATE_UNPACK_ARGV_MAX];
    char arg[64];
    char tiny[8];
    size_t count = 0;
    assert(nk_update_unpack_argv("TAR", "/games/x:y.tar.gz", "/games/new.partial", arg, sizeof(arg),
                                 argv));
    while (count < NK_UPDATE_UNPACK_ARGV_MAX && argv[count]) count++;
    assert(count < NK_UPDATE_UNPACK_ARGV_MAX && count >= 5u);
    assert(strcmp(argv[0], "TAR") == 0);
    assert(strcmp(argv[count - 4u], "-xf") == 0 && argv[count - 3u] == arg);
    assert(strcmp(argv[count - 2u], "-C") == 0 && strcmp(argv[count - 1u], "/games/new.partial") == 0);
    assert(strcmp(arg, "/games/x:y.tar.gz") == 0);
#if defined(__linux__) && !defined(__ANDROID__)
    assert(count == 7u);
    assert(strcmp(argv[1], "--no-same-owner") == 0);
    assert(strcmp(argv[2], "--no-same-permissions") == 0);
    assert(nk_update_unpack_argv("TAR", "host:file.tar.gz", "s", arg, sizeof(arg), argv));
    assert(strcmp(arg, "./host:file.tar.gz") == 0);
    assert(nk_update_unpack_argv("TAR", "downloads/a.tar.gz", "s", arg, sizeof(arg), argv));
    assert(strcmp(arg, "./downloads/a.tar.gz") == 0);
#else
    /* Windows' tar.exe gets the ZIP's path as it is. */
    assert(count == 5u);
    assert(nk_update_unpack_argv("TAR", "a.zip", "s", arg, sizeof(arg), argv));
    assert(strcmp(arg, "a.zip") == 0);
#endif
    assert(!nk_update_unpack_argv("TAR", "/games/longer-than-tiny.tar.gz", "s", tiny, sizeof(tiny),
                                  argv));
    assert(!nk_update_unpack_argv(NULL, "a.tar.gz", "s", arg, sizeof(arg), argv));
    assert(!nk_update_unpack_argv("TAR", "a.tar.gz", "s", arg, 0u, argv));
    printf("[UPDATE_CHECK_TEST] unpack command line: PASS\n");
}

#if defined(__linux__) && !defined(__ANDROID__)
/* ---- Linux install (#5102) ------------------------------------------------------- */

/* A synthetic release archive built in memory: ustar entries, then gzip around them, as
   the Linux release's .tar.gz is (the system's tar finds the gzip itself). */
typedef struct {
    unsigned char *data;
    size_t size, capacity;
} TarBuffer;

static void tar_append(TarBuffer *tar, const void *bytes, size_t size) {
    if (tar->size + size > tar->capacity) {
        size_t capacity = tar->capacity ? tar->capacity : 4096u;
        while (capacity < tar->size + size) capacity *= 2u;
        tar->data = (unsigned char *)realloc(tar->data, capacity);
        assert(tar->data);
        tar->capacity = capacity;
    }
    memcpy(tar->data + tar->size, bytes, size);
    tar->size += size;
}

/* The owner and group each entry names (octal): root unless a case says otherwise. */
static const char *g_tar_owner = "0000000";

/* One entry: type '0' a file holding bytes, '1' a hard link and '2' a symbolic link to
   link, '5' a folder. A name of 100 bytes or more is split at a "/" into ustar's prefix. */
static void tar_entry(TarBuffer *tar, const char *name, char type, const char *mode,
                      const char *bytes, const char *link) {
    unsigned char header[512];
    static const unsigned char zeros[512];
    size_t size = type == '0' && bytes ? strlen(bytes) : 0u;
    size_t length = strlen(name);
    unsigned sum = 0;
    memset(header, 0, sizeof(header));
    if (length < 100u) {
        memcpy(header, name, length);
    } else {
        size_t cut = length;
        while (cut > 0u && (name[cut - 1u] != '/' || length - cut >= 100u || cut - 1u > 155u)) cut--;
        assert(cut > 0u && length - cut < 100u && cut - 1u <= 155u);
        memcpy(header, name + cut, length - cut);
        memcpy(header + 345, name, cut - 1u);
    }
    memcpy(header + 100, mode, 7);
    memcpy(header + 108, g_tar_owner, 7);
    memcpy(header + 116, g_tar_owner, 7);
    snprintf((char *)header + 124, 12, "%011o", (unsigned)size);
    memcpy(header + 136, "00000000000", 11);
    memset(header + 148, ' ', 8);
    header[156] = (unsigned char)type;
    if (link) {
        assert(strlen(link) < 100u);
        memcpy(header + 157, link, strlen(link));
    }
    memcpy(header + 257, "ustar", 6);
    memcpy(header + 263, "00", 2);
    for (size_t i = 0; i < sizeof(header); i++) sum += header[i];
    snprintf((char *)header + 148, 8, "%06o", sum);
    header[155] = ' ';
    tar_append(tar, header, sizeof(header));
    if (size) {
        tar_append(tar, bytes, size);
        if (size % 512u) tar_append(tar, zeros, 512u - size % 512u);
    }
}

static uint32_t crc32_bytes(const unsigned char *bytes, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; i++) {
        crc ^= bytes[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

/* Ends the archive and writes it to path as gzip (RFC 1952) with stored deflate blocks. */
static void tar_write_gzip(TarBuffer *tar, const char *path) {
    static const unsigned char end[1024];
    static const unsigned char header[10] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 255 };
    FILE *file;
    size_t offset = 0;
    uint32_t crc;
    unsigned char trailer[8];
    tar_append(tar, end, sizeof(end));
    file = nk_fopen_utf8(path, "wb");
    assert(file);
    assert(fwrite(header, 1, sizeof(header), file) == sizeof(header));
    do {
        size_t n = tar->size - offset > 65535u ? 65535u : tar->size - offset;
        unsigned char block[5];
        block[0] = offset + n == tar->size ? 1u : 0u;
        block[1] = (unsigned char)(n & 255u);
        block[2] = (unsigned char)(n >> 8);
        block[3] = (unsigned char)(~n & 255u);
        block[4] = (unsigned char)((~n >> 8) & 255u);
        assert(fwrite(block, 1, sizeof(block), file) == sizeof(block));
        assert(fwrite(tar->data + offset, 1, n, file) == n);
        offset += n;
    } while (offset < tar->size);
    crc = crc32_bytes(tar->data, tar->size);
    for (int i = 0; i < 4; i++) {
        trailer[i] = (unsigned char)(crc >> (8 * i));
        trailer[4 + i] = (unsigned char)((uint32_t)tar->size >> (8 * i));
    }
    assert(fwrite(trailer, 1, sizeof(trailer), file) == sizeof(trailer));
    fclose(file);
    free(tar->data);
    memset(tar, 0, sizeof(*tar));
}

#define LINUX_TOP "nakagawa-recomp-0.2.0-linux-x64"

/* The release's own entries under LINUX_TOP: its folders, the player (a program unless
   player_mode says otherwise), a file with two dots in its name, and a SHA256SUMS.txt that
   lists both, then extra_line when it is not NULL. */
static void tar_release(TarBuffer *tar, const char *player_mode, const char *extra_line) {
    static const char digest[] =
        "0000000000000000000000000000000000000000000000000000000000000000";
    char sums[1024];
    snprintf(sums, sizeof(sums), "%s  bin/nakagawa_player\n%s *licenses/notes..txt\n%s", digest,
             digest, extra_line ? extra_line : "");
    tar_entry(tar, LINUX_TOP "/", '5', "0000755", NULL, NULL);
    tar_entry(tar, LINUX_TOP "/bin/", '5', "0000755", NULL, NULL);
    tar_entry(tar, LINUX_TOP "/bin/nakagawa_player", '0', player_mode ? player_mode : "0000755",
              "synthetic player\n", NULL);
    tar_entry(tar, LINUX_TOP "/licenses/", '5', "0000755", NULL, NULL);
    tar_entry(tar, LINUX_TOP "/licenses/notes..txt", '0', "0000644", "synthetic notes\n", NULL);
    tar_entry(tar, LINUX_TOP "/SHA256SUMS.txt", '0', "0000644", sums, NULL);
}

/* Installs in a child whose standard descriptors from first_closed through 2 are closed,
   as a player started without them runs; the test keeps its own output. Exit status: 0
   installed, 1 UPDATE_UNPACK_FAILED, 2 any other refusal, 3 no set-up. */
static int install_with_closed_streams(int first_closed, const char *archive, const char *target,
                                       const char *log) {
    pid_t child;
    int status = 0;
    fflush(stdout);
    fflush(stderr);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        NkUpdateError error;
        /* Descriptors below first_closed stay open, so the layout is the same on every host. */
        for (int fd = STDIN_FILENO; fd < first_closed; fd++) {
            if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd) _exit(3);
        }
        for (int fd = first_closed; fd <= STDERR_FILENO; fd++) (void)close(fd);
        if (install_fixture(archive, target, log, &error)) _exit(0);
        _exit(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 ? 1 : 2);
    }
    assert(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

/* #5152 review: with standard output and error closed, the files the install opens take
   descriptors 1 and 2, the verified snapshot among them. Moving the log onto standard error
   in the child replaced the snapshot before it became tar's standard input, so a valid
   archive failed to install. The same with all three closed. With standard error alone
   closed, the log took 2 and was closed again after the move, so tar's message was lost. */
static bool closed_streams_install(const char *archive, const char *target, const char *staging,
                                   const char *log) {
    char player[NATIVE_TEST_PATH_MAX + 96];
    FILE *file;
    bool ok = true;
    bool logged;
    int code;

    snprintf(player, sizeof(player), "%s/bin/nakagawa_player", target);
    for (int first_closed = STDIN_FILENO; first_closed <= STDOUT_FILENO; first_closed++) {
        code = install_with_closed_streams(first_closed, archive, target, log);
        printf("[UPDATE_CHECK_TEST] install with descriptors %d-2 closed: exit %d\n", first_closed,
               code);
        ok = ok && code == 0 && nk_platform_file_exists(player) && nk_platform_path_missing(staging);
        if (!nk_platform_path_missing(target)) assert(nk_platform_remove_tree(target, NULL));
        if (!nk_platform_path_missing(log)) assert(nk_remove_utf8(log) == 0);
    }

    file = nk_fopen_utf8(archive, "wb");
    assert(file && fputs("synthetic non-archive\n", file) >= 0);
    assert(fclose(file) == 0);
    code = install_with_closed_streams(STDERR_FILENO, archive, target, log);
    file = nk_fopen_utf8(log, "rb");
    logged = file && fgetc(file) != EOF && !ferror(file);
    if (file) fclose(file);
    printf("[UPDATE_CHECK_TEST] unpack failure with descriptor 2 closed: exit %d, log %s\n", code,
           logged ? "holds tar's message" : "empty");
    ok = ok && code == 1 && logged && nk_platform_path_missing(staging) &&
         nk_platform_path_missing(target);
    if (!nk_platform_path_missing(log)) assert(nk_remove_utf8(log) == 0);
    return ok;
}

#define UNPACK_YOURSELF ". You can also unpack the archive yourself."
static bool ends_with(const char *text, const char *end) {
    size_t length = strlen(text), tail = strlen(end);
    return length >= tail && strcmp(text + length - tail, end) == 0;
}

static void test_linux_install_findings(void) {
    const char *root = native_test_get_root();
    char archive[NATIVE_TEST_PATH_MAX + 48];
    char target[NATIVE_TEST_PATH_MAX + 48];
    char staging[NATIVE_TEST_PATH_MAX + 56];
    char log[NATIVE_TEST_PATH_MAX + 48];
    NkUpdateArchiveIdentity identity;
    NkUpdateArchiveIdentity other;
    TarBuffer tar = { NULL, 0, 0 };
    NkUpdateError error;
    FILE *file;
    bool identity_ok, environment_ok, closed_ok, no_log_ok;

    snprintf(archive, sizeof(archive), "%s/verified.tar.gz", root);
    snprintf(target, sizeof(target), "%s/" LINUX_TOP, root);
    snprintf(staging, sizeof(staging), "%s.partial", target);
    snprintf(log, sizeof(log), "%s/install-findings.log", root);

    tar_release(&tar, NULL, NULL);
    tar_write_gzip(&tar, archive);
    assert(fixture_archive_identity(archive, &identity));
    /* Two ordinary release fixtures with the same size and different digests. */
    tar_release(&tar, "0000751", NULL);
    tar_write_gzip(&tar, archive);
    assert(fixture_archive_identity(archive, &other));
    assert(other.size_bytes == identity.size_bytes && strcmp(other.sha256, identity.sha256) != 0);
    /* The same check without an install (#5920) leaves the file alone, right or wrong. */
    assert(nk_update_download_unchanged(archive, &other));
    assert(!nk_update_download_unchanged(archive, &identity) && nk_platform_file_exists(archive));
    identity_ok = !nk_update_install(archive, target, log, &identity, &error) &&
                  strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0 &&
                  strstr(error.message, "Nakagawa deleted it") != NULL &&
                  nk_platform_path_missing(archive) &&
                  nk_platform_path_missing(log) && nk_platform_path_missing(target) &&
                  nk_platform_path_missing(staging);
    /* Gone. */
    identity_ok = identity_ok && !nk_update_install(archive, target, log, &identity, &error) &&
                  strcmp(error.code, "UPDATE_DOWNLOAD_REMOVED") == 0;
    /* Another size. */
    file = nk_fopen_utf8(archive, "wb");
    assert(file && fputs("short", file) >= 0 && fclose(file) == 0);
    identity_ok = identity_ok && !nk_update_install(archive, target, log, &identity, &error) &&
                  strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0 && nk_platform_path_missing(archive);
    /* Not a file: nothing to read, so nothing is said about its bytes. */
    assert(nk_platform_mkdir_p(archive));
    identity_ok = identity_ok && !nk_update_install(archive, target, log, &identity, &error) &&
                  strcmp(error.code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") == 0 &&
                  nk_platform_dir_exists(archive);
    assert(rmdir(archive) == 0);
    /* Changed, in a folder nothing can be deleted from: refused the same way, and not called
       deleted. Root may delete there, so the leg needs another account. */
    if (geteuid() != 0) {
        char kept_folder[NATIVE_TEST_PATH_MAX + 48];
        char kept[NATIVE_TEST_PATH_MAX + 64];
        int folder;
        snprintf(kept_folder, sizeof(kept_folder), "%s/kept", root);
        snprintf(kept, sizeof(kept), "%s/verified.tar.gz", kept_folder);
        assert(nk_platform_mkdir_p(kept_folder));
        tar_release(&tar, "0000751", NULL);
        tar_write_gzip(&tar, kept);
        folder = open(kept_folder, O_RDONLY | O_DIRECTORY);
        assert(folder >= 0 && fchmod(folder, 0555) == 0);
        identity_ok = identity_ok && !nk_update_install(kept, target, log, &identity, &error) &&
                      strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0 &&
                      strstr(error.message, "deleted") == NULL && nk_platform_file_exists(kept);
        assert(fchmod(folder, 0755) == 0 && close(folder) == 0);
        assert(nk_platform_remove_tree(kept_folder, NULL));
    } else {
        printf("[UPDATE_CHECK_TEST] SKIP a changed download that cannot be deleted: running as root\n");
        g_skipped++;
    }
    tar_release(&tar, "0000751", NULL);
    tar_write_gzip(&tar, archive);
    printf("[UPDATE_CHECK_TEST] install archive identity: %s\n", identity_ok ? "PASS" : "FAIL");
    if (!nk_platform_path_missing(target)) assert(nk_platform_remove_tree(target, NULL));
    if (!nk_platform_path_missing(log)) assert(nk_remove_utf8(log) == 0);

    /* Verbosity is harmless. With a controlled PATH, gzip is still found even when
       the player's PATH names a nonexistent directory. */
    {
        const char *tar_options = getenv("TAR_OPTIONS");
        char *saved_options = tar_options ? strdup(tar_options) : NULL;
        const char *path = getenv("PATH");
        char *saved_path = path ? strdup(path) : NULL;
        assert(!tar_options || saved_options);
        assert(!path || saved_path);
        assert(setenv("TAR_OPTIONS", "--verbose", 1) == 0);
        assert(setenv("PATH", "/nonexistent", 1) == 0);
        environment_ok = install_fixture(archive, target, log, &error);
        assert((saved_options ? setenv("TAR_OPTIONS", saved_options, 1)
                              : unsetenv("TAR_OPTIONS")) == 0);
        assert((saved_path ? setenv("PATH", saved_path, 1) : unsetenv("PATH")) == 0);
        free(saved_options);
        free(saved_path);
    }
    file = nk_fopen_utf8(log, "rb");
    environment_ok = environment_ok && file && fgetc(file) == EOF && !ferror(file);
    if (file) fclose(file);
    printf("[UPDATE_CHECK_TEST] install unpack environment: %s\n",
           environment_ok ? "PASS" : "FAIL");
    if (!nk_platform_path_missing(target)) assert(nk_platform_remove_tree(target, NULL));
    if (!nk_platform_path_missing(log)) assert(nk_remove_utf8(log) == 0);

    closed_ok = closed_streams_install(archive, target, staging, log);
    printf("[UPDATE_CHECK_TEST] install with closed standard streams: %s\n",
           closed_ok ? "PASS" : "FAIL");

    /* A verified file can still fail to unpack. Only a retained log may be named. */
    file = nk_fopen_utf8(archive, "wb");
    assert(file && fputs("synthetic non-archive\n", file) >= 0);
    assert(fclose(file) == 0);
    no_log_ok = !install_fixture(archive, target, NULL, &error) &&
                strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 &&
                strstr(error.message, "Couldn't unpack the new version (tar stopped with code ") != NULL &&
                strstr(error.message, "). You can also unpack the archive yourself.") != NULL &&
                strstr(error.message, "details") == NULL;
    no_log_ok = !install_fixture(archive, target, "", &error) &&
                strstr(error.message, "). You can also unpack the archive yourself.") != NULL &&
                strstr(error.message, "details") == NULL && no_log_ok;
    no_log_ok = !install_fixture(archive, target, log, &error) &&
                strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 &&
                strstr(error.message, log) != NULL && nk_platform_file_exists(log) &&
                ends_with(error.message, UNPACK_YOURSELF) &&
                nk_platform_path_missing(staging) && nk_platform_path_missing(target) && no_log_ok;
    /* A log path longer than the 300 bytes the message shows: the next step is still whole.
       Failing-before: with a log the message ended after its path. */
    {
        char folder[NATIVE_TEST_PATH_MAX + 200];
        char long_log[NATIVE_TEST_PATH_MAX + 400];
        char name[161];
        memset(name, 'n', sizeof(name) - 1u);
        name[sizeof(name) - 1u] = '\0';
        snprintf(folder, sizeof(folder), "%s/%s", root, name);
        snprintf(long_log, sizeof(long_log), "%s/%s", folder, name);
        assert(strlen(long_log) > 300u);
        assert(nk_platform_mkdir_p(folder));
        no_log_ok = !install_fixture(archive, target, long_log, &error) &&
                    strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 &&
                    strncmp(strstr(error.message, root) ? strstr(error.message, root) : "",
                            long_log, 300u) == 0 &&
                    ends_with(error.message, UNPACK_YOURSELF) && no_log_ok;
        assert(nk_platform_remove_tree(folder, NULL));
    }
    printf("[UPDATE_CHECK_TEST] install unpack log messages: %s\n", no_log_ok ? "PASS" : "FAIL");
    assert(nk_remove_utf8(archive) == 0);
    if (!nk_platform_path_missing(log)) assert(nk_remove_utf8(log) == 0);
    fflush(stdout);
    assert(identity_ok && environment_ok && closed_ok && no_log_ok);
}

/* An install that must be refused: error code, a word the message names, nothing installed
   and nothing left in staging. */
static void expect_refused(const char *archive, const char *target, const char *staging,
                           const char *log_path, const char *code, const char *named) {
    NkUpdateError error;
    assert(!install_fixture(archive, target, log_path, &error));
    if (strcmp(error.code, code) != 0 || (named && !strstr(error.message, named))) {
        printf("[UPDATE_CHECK_TEST] unexpected refusal: %s: %s (wanted %s naming %s)\n",
               error.code, error.message, code, named ? named : "-");
        fflush(stdout);
        assert(0);
    }
    assert(nk_platform_path_missing(target));
    assert(nk_platform_path_missing(staging));
}

/* A ".." member: GNU tar refuses it itself (UPDATE_UNPACK_FAILED); a tar that strips it
   instead leaves it beside the release's folder, which the check refuses. */
static void expect_dots_refused(const char *archive, const char *target, const char *staging,
                                const char *log_path) {
    NkUpdateError error;
    assert(!install_fixture(archive, target, log_path, &error));
    printf("[UPDATE_CHECK_TEST] \"..\" member: %s\n", error.code);
    assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 ||
           (strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0 &&
            strstr(error.message, "escape.txt") != NULL));
    assert(nk_platform_path_missing(target));
    assert(nk_platform_path_missing(staging));
}

/* Writes text to one of this process's /proc files; false when the kernel refuses. */
static bool write_proc_file(const char *path, const char *text) {
    int fd = open(path, O_WRONLY);
    bool ok;
    if (fd < 0) return false;
    ok = write(fd, text, strlen(text)) == (ssize_t)strlen(text);
    close(fd);
    return ok;
}

/* #5102 review: Nakagawa run as root. A child becomes root of a user namespace of its own (its
   real user mapped to 0) and installs a release whose player is setuid and whose files belong
   to user 1234. Run as root, GNU tar would keep the setuid bit and try to give the files to
   1234 (which fails in the namespace, so the install would stop): with --no-same-owner and
   --no-same-permissions the install succeeds, the player keeps its execute bit, loses its
   setuid bit and belongs to the user who installed it. NOT_RUN where the host gives no user
   namespace. */
static void test_linux_install_as_root(const char *archive, const char *target,
                                       const char *log_path) {
    TarBuffer tar = { NULL, 0, 0 };
    pid_t child;
    int status = 0;
    g_tar_owner = "0002322"; /* 1234 */
    tar_release(&tar, "0004755", NULL);
    g_tar_owner = "0000000";
    tar_write_gzip(&tar, archive);
    fflush(stdout);
    child = fork();
    assert(child >= 0);
    if (child == 0) {
        char map[64];
        char player[NATIVE_TEST_PATH_MAX + 96];
        unsigned uid = (unsigned)getuid();
        unsigned gid = (unsigned)getgid();
        struct stat st;
        NkUpdateError error;
        if (unshare(CLONE_NEWUSER) != 0) _exit(77);
        snprintf(map, sizeof(map), "0 %u 1\n", uid);
        if (!write_proc_file("/proc/self/uid_map", map)) _exit(77);
        (void)write_proc_file("/proc/self/setgroups", "deny\n");
        snprintf(map, sizeof(map), "0 %u 1\n", gid);
        if (!write_proc_file("/proc/self/gid_map", map) || getuid() != 0) _exit(77);
        if (!install_fixture(archive, target, log_path, &error)) {
            printf("[UPDATE_CHECK_TEST] as root: %s: %s\n", error.code, error.message);
            fflush(stdout);
            _exit(1);
        }
        snprintf(player, sizeof(player), "%s/bin/nakagawa_player", target);
        if (stat(player, &st) != 0) _exit(2);
        if ((st.st_mode & (S_ISUID | S_ISGID)) != 0 || (st.st_mode & S_IXUSR) == 0) _exit(3);
        if (st.st_uid != 0) _exit(4);
        _exit(0);
    }
    assert(waitpid(child, &status, 0) == child);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 77) {
        printf("[UPDATE_CHECK_TEST] NOT_RUN: install as root: this host gives no user namespace\n");
        assert(nk_platform_path_missing(target));
        return;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        printf("[UPDATE_CHECK_TEST] install as root failed (status %d)\n", status);
        fflush(stdout);
        assert(0);
    }
    assert(nk_platform_remove_tree(target, NULL));
    printf("[UPDATE_CHECK_TEST] install as root: PASS\n");
}

/* #5102: Install on Linux unpacks the verified .tar.gz with the system's tar beside the
   running copy, exactly as Windows unpacks its ZIP. Failing-before: nk_update_install
   answered UPDATE_PLATFORM_UNSUPPORTED on Linux. */
static void test_linux_install(void) {
    const char *root = native_test_get_root();
    char archive[NATIVE_TEST_PATH_MAX + 64];
    char target[NATIVE_TEST_PATH_MAX + 64];
    char staging[NATIVE_TEST_PATH_MAX + 72];
    char log_path[NATIVE_TEST_PATH_MAX + 32];
    char path[NATIVE_TEST_PATH_MAX + 128];
    TarBuffer tar = { NULL, 0, 0 };
    NkUpdateError error;
    struct stat st;
    snprintf(archive, sizeof(archive), "%s/" LINUX_TOP ".tar.gz", root);
    snprintf(target, sizeof(target), "%s/" LINUX_TOP, root);
    snprintf(staging, sizeof(staging), "%s.partial", target);
    snprintf(log_path, sizeof(log_path), "%s/install-linux.log", root);

    /* The release: its folder becomes the new version's, with every file, the player still
       a program, and no staging folder or mark left. */
    tar_release(&tar, NULL, NULL);
    tar_write_gzip(&tar, archive);
    memset(&error, 'x', sizeof(error));
    if (!install_fixture(archive, target, log_path, &error)) {
        printf("[UPDATE_CHECK_TEST] linux install failed: %s: %s\n", error.code, error.message);
        fflush(stdout);
        assert(0);
    }
    assert(error.code[0] == '\0');
    snprintf(path, sizeof(path), "%s/bin/nakagawa_player", target);
    assert(stat(path, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & S_IXUSR) != 0);
    snprintf(path, sizeof(path), "%s/licenses/notes..txt", target);
    assert(nk_platform_file_exists(path));
    snprintf(path, sizeof(path), "%s/%s", target, NK_UPDATE_STAGING_MARK);
    assert(nk_platform_path_missing(path));
    snprintf(path, sizeof(path), "%s/" LINUX_TOP, target);
    assert(nk_platform_path_missing(path));
    assert(nk_platform_path_missing(staging));
    /* An existing folder is never written into. */
    assert(!install_fixture(archive, target, log_path, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_EXISTS") == 0);
    assert(nk_platform_remove_tree(target, NULL));

    /* A listed file the archive left out, checked before the folder takes its name. */
    tar_release(&tar, NULL,
                "0000000000000000000000000000000000000000000000000000000000000000"
                "  bin/libSDL3.so.0\n");
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                   "bin/libSDL3.so.0");

    /* A component of dots alone in the list is refused as a name, never read as a path. */
    tar_release(&tar, NULL,
                "0000000000000000000000000000000000000000000000000000000000000000"
                "  licenses/../SHA256SUMS.txt\n");
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                   "licenses/../SHA256SUMS.txt");

    /* The player without its execute bit cannot start: refused. */
    tar_release(&tar, "0000644", NULL);
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                   "bin/nakagawa_player");

    /* A second entry beside the release's one folder. */
    tar_release(&tar, NULL, NULL);
    tar_entry(&tar, "other.txt", '0', "0000644", "not the release\n", NULL);
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE", "other.txt");

    /* The Windows ZIP's layout, with no folder of its own: its first entry is foreign. */
    tar_entry(&tar, "SHA256SUMS.txt", '0', "0000644", "x\n", NULL);
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                   "SHA256SUMS.txt");

    /* An empty archive has no file list. */
    tar_write_gzip(&tar, archive);
    expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                   "SHA256SUMS.txt");

    /* Hostile entries; nothing is ever written outside staging. GNU tar (1.35 here) skips a
       member whose name holds a ".." component and exits 2 (UPDATE_UNPACK_FAILED); it strips
       a leading "/" and unpacks the rest inside staging, beside the release's folder, where
       the check finds it. A tar that strips ".." instead lands it there too. */
    {
        char outside[NATIVE_TEST_PATH_MAX + 32];
        char canary[NATIVE_TEST_PATH_MAX + 32];
        char keep[NATIVE_TEST_PATH_MAX + 48];
        char member[NATIVE_TEST_PATH_MAX + 64];
        snprintf(canary, sizeof(canary), "%s/canary", root);
        snprintf(keep, sizeof(keep), "%s/keep.txt", canary);
        assert(nk_platform_mkdir_p(canary));
        write_file(keep);

        /* A ".." member aimed at staging's parent. */
        snprintf(outside, sizeof(outside), "%s/escape.txt", root);
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, "../escape.txt", '0', "0000644", "escaped\n", NULL);
        tar_write_gzip(&tar, archive);
        expect_dots_refused(archive, target, staging, log_path);
        assert(nk_platform_path_missing(outside));
        /* The same through the release's own folder. */
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/bin/../../escape.txt", '0', "0000644", "escaped\n", NULL);
        tar_write_gzip(&tar, archive);
        expect_dots_refused(archive, target, staging, log_path);
        assert(nk_platform_path_missing(outside));

        /* An absolute name, aimed at the test's own folder. */
        snprintf(outside, sizeof(outside), "%s/absolute.txt", root);
        snprintf(member, sizeof(member), "%s", outside);
        assert(member[0] == '/');
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, member, '0', "0000644", "absolute\n", NULL);
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE", NULL);
        assert(nk_platform_path_missing(outside));

        /* A symbolic link inside the release's folder, to a folder outside it: refused,
           removed as itself, and its target keeps its files. */
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/bin/elsewhere", '2', "0000777", NULL, canary);
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                       LINUX_TOP "/bin/elsewhere");
        assert(nk_platform_file_exists(keep));
        /* A relative link with "..", and one that stays inside: neither is a release's. */
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/up", '2', "0000777", NULL, "../..");
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                       LINUX_TOP "/up");
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/bin/player", '2', "0000777", NULL, "nakagawa_player");
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE",
                       LINUX_TOP "/bin/player");

        /* A file written through a link to a folder outside: tar makes such a link only
           after every other entry, so the write fails and nothing lands in the target. */
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/through", '2', "0000777", NULL, canary);
        tar_entry(&tar, LINUX_TOP "/through/pwned.txt", '0', "0000644", "pwned\n", NULL);
        tar_write_gzip(&tar, archive);
        if (install_fixture(archive, target, log_path, &error)) {
            printf("[UPDATE_CHECK_TEST] through a link: installed without the link\n");
            assert(nk_platform_remove_tree(target, NULL));
        } else {
            printf("[UPDATE_CHECK_TEST] through a link: %s\n", error.code);
            assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 ||
                   strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0);
        }
        snprintf(path, sizeof(path), "%s/pwned.txt", canary);
        assert(nk_platform_path_missing(path));
        assert(nk_platform_path_missing(target));
        assert(nk_platform_path_missing(staging));
        assert(nk_platform_file_exists(keep));

        /* A hard link: a second name of one of the release's files. */
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, LINUX_TOP "/bin/again", '1', "0000755", NULL,
                  LINUX_TOP "/bin/nakagawa_player");
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE", LINUX_TOP "/bin/");

        assert(nk_platform_remove_tree(canary, NULL));
    }

    /* #5102 review: nesting. A release nests far less than 32 levels; the walk takes 31
       folders under the release's folder and refuses the 32nd, naming it. */
    {
        char deep[512];
        char named[512];
        size_t used = (size_t)snprintf(deep, sizeof(deep), "%s", LINUX_TOP);
        for (int level = 0; level < 31; level++) {
            used += (size_t)snprintf(deep + used, sizeof(deep) - used, "/d");
        }
        snprintf(deep + used, sizeof(deep) - used, "/deep.txt");
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, deep, '0', "0000644", "deep\n", NULL);
        tar_write_gzip(&tar, archive);
        if (!install_fixture(archive, target, log_path, &error)) {
            printf("[UPDATE_CHECK_TEST] 31 folders deep: %s: %s\n", error.code, error.message);
            fflush(stdout);
            assert(0);
        }
        assert(nk_platform_remove_tree(target, NULL));
        snprintf(named, sizeof(named), "%.*s/d", (int)used, deep);
        used += (size_t)snprintf(deep + used, sizeof(deep) - used, "/d");
        snprintf(deep + used, sizeof(deep) - used, "/deep.txt");
        tar_release(&tar, NULL, NULL);
        tar_entry(&tar, deep, '0', "0000644", "deep\n", NULL);
        tar_write_gzip(&tar, archive);
        expect_refused(archive, target, staging, log_path, "UPDATE_INSTALL_INCOMPLETE", named);
    }

    /* #5102 review: a relative archive path with a colon before its first "/" is read as this
       computer's file, not as host:file: it installs. */
    {
        char cwd[NATIVE_TEST_PATH_MAX];
        char colon_archive[NATIVE_TEST_PATH_MAX + 64];
        bool installed;
        snprintf(colon_archive, sizeof(colon_archive), "%s/nakagawa:release.tar.gz", root);
        tar_release(&tar, NULL, NULL);
        tar_write_gzip(&tar, colon_archive);
        assert(getcwd(cwd, sizeof(cwd)) != NULL);
        assert(chdir(root) == 0);
        installed = install_fixture("nakagawa:release.tar.gz", target, log_path, &error);
        assert(chdir(cwd) == 0);
        if (!installed) {
            printf("[UPDATE_CHECK_TEST] colon name: %s: %s\n", error.code, error.message);
            fflush(stdout);
            assert(0);
        }
        snprintf(path, sizeof(path), "%s/bin/nakagawa_player", target);
        assert(nk_platform_file_exists(path));
        assert(nk_platform_remove_tree(target, NULL));
        assert(nk_remove_utf8(colon_archive) == 0);
    }

    test_linux_install_as_root(archive, target, log_path);
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] linux install: PASS\n");
}
#endif

/* #5211: with the native transport the caller's cancel reaches the request. Run only where no
   libcurl can be used, so nothing is sent whatever this finds: a canceled request is refused
   as canceled, before the missing libcurl is, and only then does the page say canceled. */
static void test_native_cancel_reaches_the_request(void) {
    PackageHttpOptions options = { NULL, package_http_cancel_create() };
    TestSigner signer = test_key(TEST_SIGNER_LABEL);
    NkUpdateRelease release = synthetic_release();
    PageCancel page = { true, 0 };
    NkUpdateCheckResult result;
    NkUpdateError error;
    char zip[64];
    assert(package_http_curl_system() == NULL);
    assert(options.cancel != NULL);
    assert(!nk_update_check(NULL, NULL, &options, "0.1.0", &result, &error));
    assert(strcmp(error.code, "UPDATE_TRANSPORT_MISSING") == 0);
    package_http_cancel(options.cancel);
    assert(!nk_update_check(NULL, NULL, &options, "0.1.0", &result, &error));
    assert(strcmp(error.code, "UPDATE_OFFLINE") == 0);
    assert(!nk_update_download(NULL, &options, &release, &signer.keys, "unused", page_progress,
                               &page, zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_DOWNLOAD_CANCELLED") == 0 && page.asked == 1);
    package_http_cancel_destroy(options.cancel);
}

#ifdef NK_TEST_CURL_ORIGIN
static const char k_curl_candidate[] = "/lib/libcurl.so.4";
static const char k_curl_system_target[] = "/usr/lib/libcurl.so.4.8.0";
static bool g_check_curl_origin;
static char g_curl_symlink[NATIVE_TEST_PATH_MAX + 32];
static unsigned g_curl_candidate_resolutions;
static unsigned g_curl_open_attempts;
static char g_curl_open_path[NATIVE_TEST_PATH_MAX];

bool __real_nk_platform_real_path(const char *path, char *out, size_t cap);
void *__real_dlopen(const char *path, int flags);

bool __wrap_nk_platform_real_path(const char *path, char *out, size_t cap) {
    if (!g_check_curl_origin) return __real_nk_platform_real_path(path, out, cap);
    if (strcmp(path, k_curl_candidate) != 0) return false;
    ++g_curl_candidate_resolutions;
    if (g_curl_symlink[0]) {
        assert(__real_nk_platform_real_path(g_curl_symlink, out, cap));
        return true;
    }
    assert(sizeof(k_curl_system_target) <= cap);
    memcpy(out, k_curl_system_target, sizeof(k_curl_system_target));
    return true;
}

void *__wrap_dlopen(const char *path, int flags) {
    if (!g_check_curl_origin) return __real_dlopen(path, flags);
    ++g_curl_open_attempts;
    assert(path && strlen(path) < sizeof(g_curl_open_path));
    strcpy(g_curl_open_path, path);
    return NULL;
}

static void test_curl_resolved_origin(const char *origin) {
    bool outside = strcmp(origin, "outside") == 0;
    assert(outside || strcmp(origin, "system") == 0);
    if (outside) {
        char target[NATIVE_TEST_PATH_MAX + 32];
        FILE *file;
        native_test_create_root("update-curl-origin");
        snprintf(target, sizeof(target), "%s/plain-file", native_test_get_root());
        snprintf(g_curl_symlink, sizeof(g_curl_symlink), "%s/soname-link", native_test_get_root());
        file = fopen(target, "wb");
        assert(file && fclose(file) == 0);
        assert(symlink("plain-file", g_curl_symlink) == 0);
    }
    /* Substitute only the candidate's resolution. Capture all load attempts before
       the system loader runs, so the same check is safe on the uncorrected code. */
    g_check_curl_origin = true;
    assert(package_http_curl_system() == NULL);
    if (outside) {
        assert(g_curl_open_attempts == 0 && "non-system libcurl reached dlopen");
    } else {
        assert(g_curl_open_attempts == 1 && strcmp(g_curl_open_path, k_curl_system_target) == 0 &&
               "only the canonical system filename may reach dlopen");
    }
    assert(g_curl_candidate_resolutions == 1);
    assert(package_builder_native_transport() != NULL && !package_builder_can_download());
    if (outside) {
        NkUpdateCheckResult result;
        NkUpdateError error;
        assert(!nk_update_check(NULL, NULL, NULL, "0.1.0", &result, &error));
        assert(strcmp(error.code, "UPDATE_TRANSPORT_MISSING") == 0);
        /* The one code has two cards. Nothing is beside the executable here, so the card must
           not ask for a file there to be removed (#5380). */
        assert(strcmp(error.title, "libcurl is missing or too old") == 0);
        assert(strstr(error.message, "beside the executable") == NULL);
        test_native_cancel_reaches_the_request();
    }
    printf("[UPDATE_CHECK_TEST] resolved libcurl origin (%s): PASS\n", origin);
}
#endif

int main(int argc, char **argv) {
#ifdef NK_TEST_CURL_ORIGIN
    if (argc == 3 && strcmp(argv[1], "--curl-origin") == 0) {
        test_curl_resolved_origin(argv[2]);
        return 0;
    }
#endif
    if (argc == 2 && strcmp(argv[1], "--refuse-local-curl") == 0) {
        NkUpdateCheckResult result;
        NkUpdateError error;
        /* Assert first so a regression that selects the real library cannot send a request. */
        assert(package_http_curl_system() == NULL);
        assert(!package_builder_can_download());
        assert(!nk_update_check(NULL, NULL, NULL, "0.1.0", &result, &error));
        assert(strcmp(error.code, "UPDATE_TRANSPORT_MISSING") == 0);
        assert(strstr(error.title, "libcurl beside Nakagawa") != NULL);
        test_native_cancel_reaches_the_request();
        printf("[UPDATE_CHECK_TEST] local libcurl refused before loading: PASS\n");
        return 0;
    }
    if (argc == 2 && strcmp(argv[1], "--require-system-curl") == 0) {
        assert(package_http_curl_system() != NULL);
        printf("[UPDATE_CHECK_TEST] system libcurl loaded: PASS\n");
        return 0;
    }
    native_test_create_root("update-check");
    native_test_isolate_user_data_roots();
#if defined(__linux__) && !defined(__ANDROID__)
    if (argc == 2 && strcmp(argv[1], "--install-findings") == 0) {
        test_linux_install_findings();
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    test_versions();
    test_recorded_release_list();
    test_synthetic_release_lists();
    test_release_targets();
    test_installed_apks_go();
    test_nightly_versions();
    test_short_notes();
    test_checksums();
    test_signatures();
    test_check_failures();
    test_download();
    test_published_release();
    test_download_hash();
    test_redirect_rule();
    test_linux_transport();
    test_install_folder();
    test_interrupted_install_staging();
    test_android_install_outcomes();
    test_move_staging_waits();
#if defined(_WIN32) || defined(_WIN64)
    test_install_listed_names();
    test_install_path_past_the_system_limit();
    test_install_checks_the_zip_again();
    test_install_unpack_failures();
#endif
    test_unpack_argv();
#if defined(__linux__) && !defined(__ANDROID__)
    test_linux_install_findings();
    test_linux_install();
#endif
    free_minisig2_cache();
    if (g_skipped) {
        printf("[UPDATE_CHECK_TEST] all others: PASS, %d case(s) SKIPPED\n", g_skipped);
        return 77;
    }
    printf("[UPDATE_CHECK_TEST] all: PASS\n");
    return 0;
}
