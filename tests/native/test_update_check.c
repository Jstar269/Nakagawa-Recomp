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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#include <bcrypt.h>   /* the download's SHA-256 before #5102, compared below */
#else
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
        {
            char saved[8] = { 0 };
            FILE *file = nk_fopen_utf8(zip, "rb");
            assert(file && fread(saved, 1, sizeof(saved), file) == 5);
            fclose(file);
            assert(memcmp(saved, "hello", 5) == 0);
        }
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

    /* Bad: a validly signed checksum the body doesn't match. The earlier download
       of the same version is replaced, never trusted, and nothing is left. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, release.checksum_url, wrong, strlen(wrong));
    add_answer(&net, release.signature_url, wrong_sig, strlen(wrong_sig));
    add_answer(&net, release.signature_pq_url, wrong_sig2, strlen(wrong_sig2));
    add_answer(&net, release.zip_url, "hello", 5);
    assert(!nk_update_download(fake_open, &net, &release, &signer.keys, downloads, NULL, NULL,
                               zip, sizeof(zip), NULL, &error));
    assert(strcmp(error.code, "UPDATE_HASH_MISMATCH") == 0);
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
    printf("[UPDATE_CHECK_TEST] download verification: PASS\n");
}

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
    memset(&script, 0, sizeof(script));
    script_hop(&script, 0, NULL, NULL);
    assert(!package_http_open_following(scripted_get_once, &script, NULL, start, UPDATE_HOSTS,
                                        &response));
    assert(script.requests == 1 && script.opened == 0 && script.closed == 0);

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
#else
        assert(!nk_update_install("missing.zip", install, log_path, NULL, &error));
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
        assert(!nk_update_install("missing.zip", target, log_path, NULL, &error));
#if defined(__linux__) && !defined(__ANDROID__)
        assert(strcmp(error.code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") == 0);
#else
        assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
#endif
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
    assert(nk_update_install(archive, target, log_path, NULL, &error));
    assert(error.code[0] == '\0');
    assert(nk_platform_file_exists(notes));
    assert(nk_platform_remove_tree(target, NULL));

    write_release_archive(archive,
                          "0000000000000000000000000000000000000000000000000000000000000000"
                          "  licenses/../SHA256SUMS.txt\r\n");
    assert(!nk_update_install(archive, target, log_path, NULL, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_INCOMPLETE") == 0);
    assert(strstr(error.message, "licenses/../SHA256SUMS.txt") != NULL);
    assert(nk_platform_path_missing(target));

    memset(long_line, 'a', sizeof(long_line));
    memcpy(long_line, "0000000000000000000000000000000000000000000000000000000000000000  ", 66);
    memcpy(long_line + sizeof(long_line) - 3, "\r\n", 3);
    write_release_archive(archive, long_line);
    assert(!nk_update_install(archive, target, log_path, NULL, &error));
    assert(strcmp(error.code, "UPDATE_INSTALL_PATH") == 0);
    assert(strstr(error.message, "too long") != NULL);
    assert(strstr(error.message, "SHA256SUMS.txt") == NULL);
    assert(nk_platform_path_missing(target));
    assert(nk_remove_utf8(archive) == 0);
    printf("[UPDATE_CHECK_TEST] install listed names: PASS\n");
}

static void test_windows_unpack_log(void) {
    char archive[NATIVE_TEST_PATH_MAX + 32];
    char target[NATIVE_TEST_PATH_MAX + 32];
    char log[NATIVE_TEST_PATH_MAX + 32];
    const char *root = native_test_get_root();
    char sep = nk_platform_path_separator();
    NkUpdateError error;
    snprintf(archive, sizeof(archive), "%s%cbroken.zip", root, sep);
    snprintf(target, sizeof(target), "%s%cno-log-install", root, sep);
    snprintf(log, sizeof(log), "%s%cinstall-unpack.log", root, sep);
    write_file(archive);
    assert(!nk_update_install(archive, target, log, NULL, &error));
    assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
    assert(strstr(error.message, log) && strstr(error.message, "Unpack the ZIP yourself."));
    assert(nk_platform_file_exists(log));
    assert(!nk_update_install(archive, target, NULL, NULL, &error));
    assert(strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0);
    assert(strstr(error.message, "while unpacking. Unpack the ZIP yourself."));
    assert(strstr(error.message, "output") == NULL);
    assert(nk_platform_path_missing(target));
    assert(nk_remove_utf8(archive) == 0);
    assert(nk_remove_utf8(log) == 0);
    printf("[UPDATE_CHECK_TEST] Windows unpack log messages: PASS\n");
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
    identity_ok = !nk_update_install(archive, target, log, &identity, &error) &&
                  strcmp(error.code, "UPDATE_INSTALL_ARCHIVE_UNVERIFIED") == 0 &&
                  nk_platform_path_missing(log) && nk_platform_path_missing(target) &&
                  nk_platform_path_missing(staging);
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
                strstr(error.message, "This system's tar stopped with code ") != NULL &&
                strstr(error.message, "while unpacking. Unpack the archive yourself.") != NULL &&
                strstr(error.message, "output") == NULL;
    no_log_ok = !install_fixture(archive, target, "", &error) &&
                strstr(error.message, "while unpacking. Unpack the archive yourself.") != NULL &&
                strstr(error.message, "output") == NULL && no_log_ok;
    no_log_ok = !install_fixture(archive, target, log, &error) &&
                strcmp(error.code, "UPDATE_UNPACK_FAILED") == 0 &&
                strstr(error.message, log) != NULL && nk_platform_file_exists(log) &&
                nk_platform_path_missing(staging) && nk_platform_path_missing(target) && no_log_ok;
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

int main(int argc, char **argv) {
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
    test_nightly_versions();
    test_short_notes();
    test_checksums();
    test_signatures();
    test_check_failures();
    test_download();
    test_download_hash();
    test_redirect_rule();
    test_install_folder();
    test_interrupted_install_staging();
#if defined(_WIN32) || defined(_WIN64)
    test_install_listed_names();
    test_windows_unpack_log();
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
