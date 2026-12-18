/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Unit tests for the cheat database download and import (src/player/cheat_db.c, #2639).
 * Every HTTP exchange goes through an in-memory fake transport; no test here touches the
 * internet (AGENTS.md section 5), and the database is a synthetic one written here. The Cheats
 * panel's list and its saved choices (cheat_db.h) are tested here too, on synthetic files. */

#if !defined(_WIN32) && !defined(_WIN64)
#define _POSIX_C_SOURCE 200809L
#endif

#include "cheat_db.h"
#include "nk_cheats.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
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

#define COMMIT "0123456789abcdef0123456789abcdef01234567"
#define DB_URL "https://raw.githubusercontent.com/someone/some-db/" COMMIT "/cheat.db"

typedef struct {
    const char *url;
    const char *body;
    size_t size;
    bool reachable;
    int http_status;
    bool has_content_length;
    uint64_t declared_length;
    const char *final_url;
} FakeAnswer;

typedef struct {
    FakeAnswer answers[4];
    size_t answer_count;
    char requested[8][NK_CHEAT_DB_URL_MAX];
    char hosts[8][64];
    size_t request_count;
    const FakeAnswer *open;
    size_t offset;
    int closes;
} FakeNet;

static bool fake_read(void *context, unsigned char *buffer, size_t capacity, size_t *read) {
    FakeNet *net = (FakeNet *)context;
    size_t left = net->open->size - net->offset;
    size_t count = left < capacity ? left : capacity;
    if (count > 1000u) count = 1000u;   /* short reads, as a network gives */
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
    assert(net->request_count < 8u);
    snprintf(net->requested[net->request_count], sizeof(net->requested[0]), "%s", url);
    snprintf(net->hosts[net->request_count], sizeof(net->hosts[0]), "%s", allowed_hosts);
    net->request_count++;
    for (size_t i = 0u; i < net->answer_count; i++) {
        const FakeAnswer *answer = &net->answers[i];
        if (strcmp(answer->url, url) != 0) continue;
        if (!answer->reachable) return false;
        net->open = answer;
        net->offset = 0u;
        memset(response, 0, sizeof(*response));
        response->final_url = answer->final_url ? answer->final_url : answer->url;
        response->has_content_length = answer->has_content_length;
        response->content_length = answer->declared_length;
        response->http_status = answer->http_status;
        response->context = net;
        response->read = fake_read;
        response->close = fake_close;
        return true;
    }
    return false;
}

static FakeAnswer *add_answer(FakeNet *net, const char *url, const char *body, size_t size) {
    FakeAnswer *answer = &net->answers[net->answer_count++];
    memset(answer, 0, sizeof(*answer));
    answer->url = url;
    answer->body = body;
    answer->size = size;
    answer->reachable = true;
    answer->http_status = 200;
    answer->has_content_length = true;
    answer->declared_length = size;
    return answer;
}

static const char kDatabase[] =
    "// a synthetic database\n"
    ">>>Start Of CWCheat Database<<<\n"
    "_S TEST-00001\n"
    "_G Fixture One\n"
    "_C0 Infinite fixture\n"
    "_L 0x20001000 0x00000063\n"
    "_C0 Another\n"
    "_L 0x00001004 0x00000001\n"
    "_S TEST-00002\n"
    "_G Fixture Two\n"
    "_C0 Third\n"
    "_L 0x10002000 0x0000FFFF\n";

static void hex_of(const uint8_t digest[32], char out[65]) {
    static const char digits[] = "0123456789abcdef";
    for (size_t i = 0u; i < 32u; i++) {
        out[2u * i] = digits[digest[i] >> 4];
        out[2u * i + 1u] = digits[digest[i] & 15u];
    }
    out[64] = '\0';
}

static void sha256_hex(const char *text, size_t size, char out[65]) {
    NkSha256 sha;
    uint8_t digest[32];
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, (const uint8_t *)text, size);
    nk_sha256_finish(&sha, digest);
    hex_of(digest, out);
}

static size_t make_list(char *out, size_t out_size, const char *url, const char *commit,
                        unsigned long long size, const char *sha) {
    int n = snprintf(out, out_size,
                     "{\"format\": \"nakagawa-cheat-db-sources\", \"schema_version\": 1, \"sources\": [{"
                     "\"id\": \"fixture-db\", \"name\": \"Fixture DB\", \"maintainer\": \"Someone\", "
                     "\"licence\": \"No licence stated\", \"homepage\": \"https://example.invalid/db\", "
                     "\"commit\": \"%s\", \"url\": \"%s\", \"size\": %llu, \"sha256\": \"%s\"}]}",
                     commit, url, size, sha);
    assert(n > 0 && (size_t)n < out_size);
    return (size_t)n;
}

static char *read_all(const char *path, size_t *size) {
    FILE *f = nk_fopen_utf8(path, "rb");
    char *data;
    if (!f) return NULL;
    data = (char *)malloc(1u << 16);
    assert(data);
    *size = fread(data, 1u, (1u << 16) - 1u, f);
    data[*size] = '\0';
    fclose(f);
    return data;
}

static NkCheatDbSource fixture_source(void) {
    NkCheatDbSources sources;
    char list[2048];
    char sha[65];
    size_t n;
    sha256_hex(kDatabase, sizeof(kDatabase) - 1u, sha);
    n = make_list(list, sizeof(list), DB_URL, COMMIT, sizeof(kDatabase) - 1u, sha);
    assert(nk_cheat_db_parse_sources(list, n, &sources, NULL, 0u) == NK_CHEAT_DB_OK);
    assert(sources.count == 1u);
    return sources.sources[0];
}

/* The repository's own list is valid, pins one commit by its 40 digits, and names its source,
 * maintainer and licence as the UI shows them. */
static void test_repository_list(void) {
    NkCheatDbSources sources;
    char error[256];
    size_t size = 0u;
    char *text = read_all("assets/cheat_db_sources.json", &size);
    assert(text != NULL);
    assert(nk_cheat_db_parse_sources(text, size, &sources, error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(sources.count == 1u);
    assert(strcmp(sources.sources[0].name, "CWCheat-Database-Plus") == 0);
    assert(strcmp(sources.sources[0].maintainer, "Saramagrean") == 0);
    assert(strcmp(sources.sources[0].licence, "No licence stated") == 0);
    assert(strncmp(sources.sources[0].url, "https://" NK_CHEAT_DB_HOST "/Saramagrean/",
                   strlen("https://" NK_CHEAT_DB_HOST "/Saramagrean/")) == 0);
    assert(strstr(sources.sources[0].url, sources.sources[0].commit) != NULL);
    assert(sources.sources[0].size > 0u && sources.sources[0].size <= NK_CHEATS_MAX_FILE_BYTES);
    free(text);
}

static void test_list_refusals(void) {
    NkCheatDbSources sources;
    char list[2048];
    char error[256];
    char sha[65];
    size_t n;
    memset(sha, 'a', 64u);
    sha[64] = '\0';
    /* A moving branch, another host, a commit the URL does not carry, a path that climbs, a
     * size past the reader's cap, a short hash: each refused, and nothing is kept. */
    static const struct { const char *url; const char *commit; unsigned long long size; } bad[] = {
        {"https://raw.githubusercontent.com/someone/some-db/refs/heads/master/cheat.db", COMMIT, 10u},
        {"https://example.com/someone/some-db/" COMMIT "/cheat.db", COMMIT, 10u},
        {"http://raw.githubusercontent.com/someone/some-db/" COMMIT "/cheat.db", COMMIT, 10u},
        {DB_URL, "1123456789abcdef0123456789abcdef01234567", 10u},
        {"https://raw.githubusercontent.com/someone/some-db/" COMMIT "/../cheat.db", COMMIT, 10u},
        {"https://raw.githubusercontent.com/someone/some-db/" COMMIT "/cheat.db?x=1", COMMIT, 10u},
        {"https://raw.githubusercontent.com@evil.example/a/b/" COMMIT "/cheat.db", COMMIT, 10u},
        {DB_URL, COMMIT, 0u},
        {DB_URL, COMMIT, (unsigned long long)NK_CHEATS_MAX_FILE_BYTES + 1u},
    };
    for (size_t i = 0u; i < sizeof(bad) / sizeof(bad[0]); i++) {
        n = make_list(list, sizeof(list), bad[i].url, bad[i].commit, bad[i].size, sha);
        assert(nk_cheat_db_parse_sources(list, n, &sources, error, sizeof(error)) ==
               NK_CHEAT_DB_LIST_INVALID);
        assert(sources.count == 0u);
        assert(strstr(error, "CHEAT_DB_LIST_INVALID") != NULL);
    }
    n = make_list(list, sizeof(list), DB_URL, COMMIT, 10u, "ABCDEF");
    assert(nk_cheat_db_parse_sources(list, n, &sources, error, sizeof(error)) == NK_CHEAT_DB_LIST_INVALID);
    {
        static const char newer[] =
            "{\"format\": \"nakagawa-cheat-db-sources\", \"schema_version\": 2, \"sources\": []}";
        assert(nk_cheat_db_parse_sources(newer, sizeof(newer) - 1u, &sources, error, sizeof(error)) ==
               NK_CHEAT_DB_LIST_VERSION);
        assert(strstr(error, "CHEAT_DB_LIST_VERSION") != NULL);
    }
    {
        static const char other[] = "{\"format\": \"something-else\", \"schema_version\": 1}";
        static const char broken[] = "{\"format\": ";
        assert(nk_cheat_db_parse_sources(other, sizeof(other) - 1u, &sources, NULL, 0u) ==
               NK_CHEAT_DB_LIST_INVALID);
        assert(nk_cheat_db_parse_sources(broken, sizeof(broken) - 1u, &sources, NULL, 0u) ==
               NK_CHEAT_DB_LIST_INVALID);
    }
    {
        char *big = (char *)malloc(NK_CHEAT_DB_SOURCES_MAX_BYTES + 2u);
        assert(big);
        memset(big, ' ', NK_CHEAT_DB_SOURCES_MAX_BYTES + 1u);
        big[0] = '{';
        big[NK_CHEAT_DB_SOURCES_MAX_BYTES] = '}';
        assert(nk_cheat_db_parse_sources(big, NK_CHEAT_DB_SOURCES_MAX_BYTES + 1u, &sources, NULL, 0u) ==
               NK_CHEAT_DB_TOO_LARGE);
        free(big);
    }
}

static void test_check_text(void) {
    NkCheatDbCounts counts;
    char error[256];
    assert(nk_cheat_db_check_text(kDatabase, sizeof(kDatabase) - 1u, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 3u);
    {
        /* A cheat outside every _S section would apply to every game: refused by name. */
        static const char loose[] = "_C1 Everywhere\n_L 0x20001000 0x00000001\n_S TEST-00001\n_C0 x\n";
        assert(nk_cheat_db_check_text(loose, sizeof(loose) - 1u, &counts, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_A_DATABASE);
        assert(strstr(error, "every game") != NULL);
    }
    {
        static const char starts_on[] =
            "\xef\xbb\xbf_S TEST-00001\n_C0 First game\n"
            "_S TEST-00002\n\t_C3 Enabled elsewhere\n_L 0x20001000 0x00000001\n";
        assert(nk_cheat_db_check_text(starts_on, sizeof(starts_on) - 1u, &counts, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_A_DATABASE);
        assert(strstr(error, "must start off") != NULL);
    }
    {
        static const char empty[] = "just some text\nwith no codes\n";
        assert(nk_cheat_db_check_text(empty, sizeof(empty) - 1u, &counts, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_A_DATABASE);
        assert(counts.games == 0u && counts.cheats == 0u);
    }
    assert(nk_cheat_db_check_text("x", (size_t)NK_CHEATS_MAX_FILE_BYTES + 1u, &counts, error,
                                  sizeof(error)) == NK_CHEAT_DB_TOO_LARGE);
}

/* A database is read with every cheat off (#4755): the state character of a cheat line is never a
 * reason to refuse the file, whatever it is, and nothing else about the file changes. */
static void test_turn_off(void) {
    NkCheatDbCounts counts;
    char error[256];
    char text[] =
        "\xef\xbb\xbf_S TEST-00001\r\n_C1 On\r\n_L 0x20001000 0x00000001\r\n"
        "\t_C3 Indented\n_C0 Already off\n_C9\n_Cx Not a state\n_C1name\n  _CO\t\tLetter O\n"
        "  _C1  \t\n"
        "_S TEST-00002\n_C1 Another game's\n_L 0x20001000 0x00000001\n";
    static const char expected[] =
        "\xef\xbb\xbf_S TEST-00001\r\n_C0 On\r\n_L 0x20001000 0x00000001\r\n"
        "\t_C0 Indented\n_C0 Already off\n_C9\n_C0 Not a state\n_C0name\n  _C0\t\tLetter O\n"
        "  _C1  \t\n"
        "_S TEST-00002\n_C0 Another game's\n_L 0x20001000 0x00000001\n";
    assert(nk_cheat_db_turn_off(NULL, 0u) == 0u);
    /* A _C line shorter than five characters starts no cheat in the reader, so it is left as it is. */
    assert(nk_cheat_db_turn_off(text, sizeof(text) - 1u) == 6u);
    assert(strcmp(text, expected) == 0);
    assert(nk_cheat_db_turn_off(text, sizeof(text) - 1u) == 0u);
    assert(nk_cheat_db_check_text(text, sizeof(text) - 1u, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 7u);
}

/* The number a person reads is the games that have cheats: a game named by two sections is one, a
 * section with no cheat is none, and the cheat count is every cheat line. */
static void test_game_count(void) {
    static const char text[] =
        "_S TEST-00001\n_C0 A\n_L 0x20001000 0x00000001\n"
        "_S TEST-00002\n_G Empty section\n"
        "_S test00001\n_C0 B\n_L 0x20001000 0x00000001\n"
        "_S TEST-00003\n_C0 C\n_C0 D\n";
    static const char empty_after[] =
        "_S TEST-00001\n_C0 A\n_L 0x20001000 0x00000001\n_S TEST-00002\n";
    static const char only_empty[] = "_S TEST-00001\n_G Nothing here\n_S TEST-00002\n";
    NkCheatDbCounts counts;
    char error[256];
    assert(nk_cheat_db_check_text(text, sizeof(text) - 1u, &counts, error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 4u);
    assert(nk_cheat_db_check_text(empty_after, sizeof(empty_after) - 1u, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_OK);
    assert(counts.games == 1u && counts.cheats == 1u);
    assert(nk_cheat_db_check_text(only_empty, sizeof(only_empty) - 1u, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_NOT_A_DATABASE);
}

/* The page's words: the result in plain terms, the status's name left for the detail. */
static void test_result_text(void) {
    NkCheatDbCounts counts = {1234u, 5000u};
    char line[160];
    nk_cheat_db_result_text(NK_CHEAT_DB_OK, &counts, line, sizeof(line));
    assert(strcmp(line, "Cheats added for 1,234 games. All start off.") == 0);
    counts.games = 12u;
    nk_cheat_db_result_text(NK_CHEAT_DB_OK, &counts, line, sizeof(line));
    assert(strcmp(line, "Cheats added for 12 games. All start off.") == 0);
    counts.games = 1000000u;
    nk_cheat_db_result_text(NK_CHEAT_DB_OK, &counts, line, sizeof(line));
    assert(strcmp(line, "Cheats added for 1,000,000 games. All start off.") == 0);
    counts.games = 1u;
    nk_cheat_db_result_text(NK_CHEAT_DB_OK, &counts, line, sizeof(line));
    assert(strcmp(line, "Cheats added for 1 game. All start off.") == 0);
    nk_cheat_db_result_text(NK_CHEAT_DB_NOT_A_DATABASE, NULL, line, sizeof(line));
    assert(strcmp(line, "That file isn't a cheat database. Nothing was changed.") == 0);
    /* Every refusal says nothing was changed and names no code. */
    for (int status = (int)NK_CHEAT_DB_BAD_ARGUMENT; status <= (int)NK_CHEAT_DB_OUT_OF_MEMORY; status++) {
        nk_cheat_db_result_text((NkCheatDbStatus)status, NULL, line, sizeof(line));
        assert(strstr(line, "Nothing was changed.") != NULL);
        assert(strstr(line, "CHEAT_DB") == NULL);
    }
}

static void test_fetch_sources(void) {
    FakeNet net;
    NkCheatDbSources sources;
    char list[2048];
    char error[256];
    char sha[65];
    size_t n;
    sha256_hex(kDatabase, sizeof(kDatabase) - 1u, sha);
    n = make_list(list, sizeof(list), DB_URL, COMMIT, sizeof(kDatabase) - 1u, sha);
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_CHEAT_DB_SOURCES_URL, list, n);
    assert(nk_cheat_db_fetch_sources(fake_open, &net, &sources, error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(sources.count == 1u && strcmp(sources.sources[0].name, "Fixture DB") == 0);
    /* The one request goes to the project's list on the one allowed host. */
    assert(net.request_count == 1u);
    assert(strcmp(net.requested[0], NK_CHEAT_DB_SOURCES_URL) == 0);
    assert(strcmp(net.hosts[0], NK_CHEAT_DB_HOST) == 0);
    assert(net.closes == 1);

    /* An answer redirected to another host is refused, whatever the transport did. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_CHEAT_DB_SOURCES_URL, list, n)->final_url = "https://example.com/list.json";
    assert(nk_cheat_db_fetch_sources(fake_open, &net, &sources, error, sizeof(error)) ==
           NK_CHEAT_DB_REDIRECT_REFUSED);
    assert(net.closes == 1);
    /* No answer, and an answer that is not 200. */
    memset(&net, 0, sizeof(net));
    assert(nk_cheat_db_fetch_sources(fake_open, &net, &sources, error, sizeof(error)) ==
           NK_CHEAT_DB_NOT_REACHED);
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_CHEAT_DB_SOURCES_URL, "gone", 4u)->http_status = 404;
    assert(nk_cheat_db_fetch_sources(fake_open, &net, &sources, error, sizeof(error)) ==
           NK_CHEAT_DB_HTTP_STATUS);
    assert(strstr(error, "404") != NULL);
    /* No transport: nothing is fetched at all. */
    assert(nk_cheat_db_fetch_sources(NULL, NULL, &sources, error, sizeof(error)) ==
           NK_CHEAT_DB_BAD_ARGUMENT);
}

typedef struct {
    FakeNet *net;
    const char *destination;
    bool written;
} CompetingInstall;

static bool install_during_download(void *context) {
    CompetingInstall *install = (CompetingInstall *)context;
    if (!install->written && install->net->request_count == 1u) {
        FILE *file = nk_fopen_utf8(install->destination, "wb");
        assert(file && fputs("another install", file) >= 0);
        assert(fclose(file) == 0);
        install->written = true;
    }
    return false;
}

static void test_download(const char *root) {
    FakeNet net;
    NkCheatDbSource source = fixture_source();
    NkCheatDbCounts counts;
    char error[256];
    char dest[NK_MAX_PATH];
    char *written;
    size_t size;
    const size_t db_size = sizeof(kDatabase) - 1u;
    assert(nk_cheat_db_path(root, dest, sizeof(dest)));
    assert(strstr(dest, "cheats") != NULL && strstr(dest, NK_CHEAT_DB_FILE_NAME) != NULL);

    memset(&net, 0, sizeof(net));
    add_answer(&net, DB_URL, kDatabase, db_size);
    assert(nk_cheat_db_download(fake_open, &net, &source, dest, false, NULL, NULL, &counts,
                                error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 3u);
    assert(net.request_count == 1u && strcmp(net.requested[0], DB_URL) == 0);
    assert(strcmp(net.hosts[0], NK_CHEAT_DB_HOST) == 0);
    written = read_all(dest, &size);
    assert(written && size == db_size && memcmp(written, kDatabase, db_size) == 0);
    free(written);

    /* It is there now: without the confirmation nothing is requested or replaced. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, DB_URL, kDatabase, db_size);
    assert(nk_cheat_db_download(fake_open, &net, &source, dest, false, NULL, NULL, &counts,
                                error, sizeof(error)) == NK_CHEAT_DB_EXISTS);
    assert(net.request_count == 0u);
    assert(strstr(error, "CHEAT_DB_EXISTS") != NULL);

    {
        /* A body of the pinned size whose bytes differ: refused by name, the file kept. */
        char *tampered = (char *)malloc(db_size);
        assert(tampered);
        memcpy(tampered, kDatabase, db_size);
        tampered[db_size - 2u] = 'E';
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, tampered, db_size);
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_HASH_MISMATCH);
        assert(strstr(error, "CHEAT_DB_HASH_MISMATCH") != NULL);
        free(tampered);
    }
    {
        /* Longer and shorter than the pin, declared or not. */
        static char longer[sizeof(kDatabase) + 8u];
        memcpy(longer, kDatabase, db_size);
        memcpy(longer + db_size, "_C0 more", 8u);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, longer, db_size + 8u);
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_SIZE_MISMATCH);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, longer, db_size + 8u)->has_content_length = false;
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_SIZE_MISMATCH);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, kDatabase, db_size - 5u)->has_content_length = false;
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_SIZE_MISMATCH);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, kDatabase, db_size - 5u)->declared_length = db_size;
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_TRUNCATED);
    }
    /* Every refusal above left the first download in place. */
    written = read_all(dest, &size);
    assert(written && size == db_size && memcmp(written, kDatabase, db_size) == 0);
    free(written);
    /* With the confirmation it is replaced. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, DB_URL, kDatabase, db_size);
    assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(remove(dest) == 0);

    /* A database that appears after the start check still needs replacement consent. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, DB_URL, kDatabase, db_size);
    CompetingInstall install = {&net, dest, false};
    assert(nk_cheat_db_download(fake_open, &net, &source, dest, false,
                                install_during_download, &install, &counts,
                                error, sizeof(error)) == NK_CHEAT_DB_EXISTS);
    assert(install.written);
    written = read_all(dest, &size);
    assert(written && strcmp(written, "another install") == 0);
    free(written);
    assert(remove(dest) == 0);
}

static void test_import(const char *root) {
    NkCheatDbCounts counts;
    char error[256];
    char dest[NK_MAX_PATH];
    char mine[NK_MAX_PATH + 16];
    FILE *f;
    char *written;
    size_t size;
    assert(nk_cheat_db_path(root, dest, sizeof(dest)));
    snprintf(mine, sizeof(mine), "%s%cmine.db", root, nk_platform_path_separator());
    f = nk_fopen_utf8(mine, "wb");
    assert(f && fwrite(kDatabase, 1u, sizeof(kDatabase) - 1u, f) == sizeof(kDatabase) - 1u);
    assert(fclose(f) == 0);
    assert(nk_cheat_db_import_file(mine, dest, false, &counts, error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 3u);
    written = read_all(dest, &size);
    assert(written && size == sizeof(kDatabase) - 1u);
    free(written);
    assert(nk_cheat_db_import_file(mine, dest, false, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_EXISTS);
    /* A file that is not a database replaces nothing, even with the confirmation. */
    f = nk_fopen_utf8(mine, "wb");
    assert(f && fputs("_C1 loose\n_L 0x20001000 0x00000001\n", f) >= 0);
    assert(fclose(f) == 0);
    assert(nk_cheat_db_import_file(mine, dest, true, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_NOT_A_DATABASE);
    written = read_all(dest, &size);
    assert(written && size == sizeof(kDatabase) - 1u && memcmp(written, kDatabase, size) == 0);
    free(written);
    assert(nk_cheat_db_import_file("no-such-file.db", dest, true, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_IO_ERROR);
    assert(remove(mine) == 0 && remove(dest) == 0);
}

static void put_text(const char *path, const char *text) {
    FILE *f = nk_fopen_utf8(path, "wb");
    assert(f && fwrite(text, 1u, strlen(text), f) == strlen(text));
    assert(fclose(f) == 0);
}

static NkCheatState panel_state(const NkCheatPanel *panel, size_t index) {
    NkCheatInfo info;
    assert(nk_cheats_info(panel->set, index, &info));
    return info.state;
}

/* #4755: the database the player offers has cheats marked _C1, and the first release of this
 * route refused the whole file for it. Reading a database imports every cheat as off, so the
 * file is accepted, and what lands on disk and what a game then reads has nothing enabled. */
static NkCheatDbSource source_for(const char *text, size_t size) {
    NkCheatDbSources sources;
    char list[2048];
    char sha[65];
    size_t n;
    sha256_hex(text, size, sha);
    n = make_list(list, sizeof(list), DB_URL, COMMIT, size, sha);
    assert(nk_cheat_db_parse_sources(list, n, &sources, NULL, 0u) == NK_CHEAT_DB_OK);
    return sources.sources[0];
}

static void test_enabled_cheats_start_off(const char *root) {
    static const char enabled_database[] =
        "_S TEST-00006\n"
        "_G A synthetic game\n"
        "_C1 Starts on in the source\n"
        "_L 0x00001004 0x00000004\n"
        "_C0 Starts off in the source\n"
        "_L 0x00001008 0x00000008\n"
        "_C3 Also enabled\n"
        "_L 0x0000100C 0x0000000C\n"
        "_S TEST-00007\n"
        "_C1 Another game's\n"
        "_L 0x00001005 0x00000005\n";
    const size_t size = sizeof(enabled_database) - 1u;
    FakeNet net;
    NkCheatDbSource source = source_for(enabled_database, size);
    NkCheatDbCounts counts;
    NkCheatPanel panel;
    char error[256];
    char dest[NK_MAX_PATH];
    char mine[NK_MAX_PATH + 16];
    char *written;
    size_t written_size;
    assert(nk_cheat_db_path(root, dest, sizeof(dest)));
    snprintf(mine, sizeof(mine), "%s%cenabled.db", root, nk_platform_path_separator());

    /* The download: pinned bytes with enabled cheats are accepted and written with all of them off. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, DB_URL, enabled_database, size);
    assert(nk_cheat_db_download(fake_open, &net, &source, dest, false, NULL, NULL, &counts,
                                error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 4u);
    written = read_all(dest, &written_size);
    assert(written && written_size == size);
    assert(strstr(written, "_C1") == NULL && strstr(written, "_C3") == NULL);
    assert(strstr(written, "_C0 Starts on in the source\n") != NULL);
    assert(strstr(written, "_C0 Also enabled\n") != NULL);
    free(written);
    /* What a game reads from it: every cheat off, none on without the person's own choice. */
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.database && panel.count == 3u && !panel.chosen);
    for (size_t i = 0u; i < panel.count; i++) {
        assert(panel.on[i] == 0u && panel_state(&panel, i) == NK_CHEAT_OFF);
    }
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, root, "TEST00007"));
    assert(panel.count == 1u && panel.on[0] == 0u && panel_state(&panel, 0u) == NK_CHEAT_OFF);
    nk_cheat_panel_close(&panel);
    {
        /* The page's first line: installed, and the day it was written. */
        char day[16];
        assert(nk_cheat_db_installed_on(dest, day, sizeof(day)));
        assert(strlen(day) == 10u && day[4] == '-' && day[7] == '-');
        assert(strncmp(day, "20", 2u) == 0);
    }
    assert(remove(dest) == 0);
    {
        char day[16];
        assert(!nk_cheat_db_installed_on(dest, day, sizeof(day)) && day[0] == '\0');
    }

    /* The import: the same file picked from disk. */
    {
        FILE *f = nk_fopen_utf8(mine, "wb");
        assert(f && fwrite(enabled_database, 1u, size, f) == size);
        assert(fclose(f) == 0);
    }
    assert(nk_cheat_db_import_file(mine, dest, false, &counts, error, sizeof(error)) == NK_CHEAT_DB_OK);
    assert(counts.games == 2u && counts.cheats == 4u);
    written = read_all(dest, &written_size);
    assert(written && written_size == size && strstr(written, "_C1") == NULL &&
           strstr(written, "_C3") == NULL);
    free(written);

    /* A refusal leaves the installed database as it was, byte for byte: a file that is not a
       database, a cheat outside every game even when it is the only enabled one, and a
       download that is not the pinned file. */
    {
        static const char not_a_database[] = "_C1 loose\n_L 0x20001000 0x00000001\n";
        static const char outside_a_game[] =
            "_C1 Everywhere\n_L 0x20001000 0x00000001\n_S TEST-00001\n_C0 x\n_L 0x00001000 0x00000001\n";
        char *kept = read_all(dest, &written_size);
        const size_t kept_size = written_size;
        FILE *f;
        assert(kept);
        f = nk_fopen_utf8(mine, "wb");
        assert(f && fputs(not_a_database, f) >= 0);
        assert(fclose(f) == 0);
        assert(nk_cheat_db_import_file(mine, dest, true, &counts, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_A_DATABASE);
        /* A cheat outside every game stays refused once it is turned off too: it would still
           apply to every game. */
        f = nk_fopen_utf8(mine, "wb");
        assert(f && fputs(outside_a_game, f) >= 0);
        assert(fclose(f) == 0);
        assert(nk_cheat_db_import_file(mine, dest, true, &counts, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_A_DATABASE);
        assert(strstr(error, "every game") != NULL);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, enabled_database, size - 3u);
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_SIZE_MISMATCH);
        memset(&net, 0, sizeof(net));
        add_answer(&net, DB_URL, enabled_database, size - 3u)->declared_length = size;
        assert(nk_cheat_db_download(fake_open, &net, &source, dest, true, NULL, NULL, &counts,
                                    error, sizeof(error)) == NK_CHEAT_DB_TRUNCATED);
        written = read_all(dest, &written_size);
        assert(written && written_size == kept_size && memcmp(written, kept, kept_size) == 0);
        free(written);
        free(kept);
    }
    assert(remove(mine) == 0 && remove(dest) == 0);
}

/* The state character is never a reason to refuse a database (#4755): the offered one has "_CO",
 * a letter O, where "_C0" was meant. Every route reads every cheat as off, in what is written and
 * in what a game then reads. */
static void test_state_character_is_never_a_reason(const char *root) {
    static const char database[] =
        "_S TEST-00006\n_G One\n"
        "_CO Letter O typo\n_L 0x00001004 0x00000004\n"
        "_C1 Mixed on\n_L 0x00001008 0x00000008\n"
        "_C0 Mixed off\n_L 0x0000100C 0x0000000C\n"
        "_S TEST-00009\n_G Empty section\n"
        "_S test-00006\n_G One again\n_C2 Second section\n_L 0x00001010 0x00000010\n"
        "_S TEST-00007\n_C0Oops no separator\n_L 0x00001005 0x00000005\n";
    static const char outside[] = "_CO loose\n_L 0x20001000 0x00000001\n_S TEST-00001\n_C0 x\n_L 0x00001000 0x00000001\n";
    const size_t size = sizeof(database) - 1u;
    NkCheatDbCounts counts;
    NkCheatPanel panel;
    NkCheatDbSource source = source_for(database, size);
    FakeNet net;
    char error[256];
    char dest[NK_MAX_PATH];
    char mine[NK_MAX_PATH + 16];
    char *written;
    size_t written_size;
    uint32_t on, refused;
    assert(nk_cheat_db_path(root, dest, sizeof(dest)));
    snprintf(mine, sizeof(mine), "%s%ctypo.db", root, nk_platform_path_separator());
    put_text(mine, database);
    for (int route = 0; route < 2; route++) {
        if (route == 0) {
            assert(nk_cheat_db_import_file(mine, dest, false, &counts, error, sizeof(error)) ==
                   NK_CHEAT_DB_OK);
        } else {
            memset(&net, 0, sizeof(net));
            add_answer(&net, DB_URL, database, size);
            assert(nk_cheat_db_download(fake_open, &net, &source, dest, false, NULL, NULL, &counts,
                                        error, sizeof(error)) == NK_CHEAT_DB_OK);
        }
        /* Two games have cheats (one is named by two sections, one section has none); five cheats. */
        assert(counts.games == 2u && counts.cheats == 5u);
        written = read_all(dest, &written_size);
        assert(written && written_size == size);
        assert(strstr(written, "_CO") == NULL && strstr(written, "_C1") == NULL &&
               strstr(written, "_C2") == NULL);
        assert(strstr(written, "_C0 Letter O typo\n") != NULL && strstr(written, "_C0 Second section\n") != NULL);
        free(written);
        assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
        assert(panel.count == 4u && !panel.chosen);
        for (size_t i = 0u; i < panel.count; i++) {
            assert(panel.on[i] == 0u && panel_state(&panel, i) == NK_CHEAT_OFF);
        }
        nk_cheat_panel_close(&panel);
        /* No blank after the state character: the reader keeps the line as a cheat that cannot run
           and never applies, so nothing of it starts on. */
        assert(nk_cheat_panel_open(&panel, root, "TEST00007"));
        assert(panel.count == 1u && panel_state(&panel, 0u) == NK_CHEAT_REFUSED);
        nk_cheat_panel_counts(&panel, &on, &refused);
        assert(on == 0u);
        nk_cheat_panel_close(&panel);
        assert(remove(dest) == 0);
    }
    /* A cheat outside every game is still refused whatever its state character is. */
    put_text(mine, outside);
    assert(nk_cheat_db_import_file(mine, dest, false, &counts, error, sizeof(error)) ==
           NK_CHEAT_DB_NOT_A_DATABASE);
    assert(!nk_platform_file_exists(dest));
    assert(remove(mine) == 0);
}

/* The Cheats panel (cheat_db.h): the list a launch would read for one game, one cheat turned on
 * and off, the choices file beside the user's cheat file, and every way the list or a choice
 * can be refused. The cheat files are synthetic, written here for made-up disc IDs. */
static void test_panel(const char *root) {
    static const char own_file[] =
        "_S TEST-00006\n"
        "_G A synthetic game\n"
        "_C0 First\n"
        "_L 0x00001000 0x00000001\n"
        "_C1 Second, on in the file\n"
        "_L 0x10001002 0x00000002\n"
        "_C0 Third, cannot run\n"
        "_L 0xB0000000 0x00000000\n";          /* code type 0xB: refused by name */
    static const char database_file[] =
        "_S TEST-00006\n"
        "_C0 From the database\n"
        "_L 0x00001004 0x00000004\n"
        "_S TEST-00007\n"
        "_C0 Another game's\n"
        "_L 0x00001005 0x00000005\n";
    const char sep = nk_platform_path_separator();
    NkCheatPanel panel;
    NkCheatInfo info;
    char cheats_dir[NK_MAX_PATH];
    char own[NK_MAX_PATH + 32];
    char database[NK_MAX_PATH];
    char error[384];
    char *before;
    char *choices;
    size_t before_size, choices_size;
    uint32_t on, refused;
    assert(snprintf(cheats_dir, sizeof(cheats_dir), "%s%ccheats", root, sep) < (int)sizeof(cheats_dir));
    assert(snprintf(own, sizeof(own), "%s%cTEST00006.ini", cheats_dir, sep) < (int)sizeof(own));
    assert(nk_cheat_db_path(root, database, sizeof(database)));
    assert(nk_platform_mkdir_p(cheats_dir));

    /* Without a data folder or a PSP disc ID there is no list to open. The player passes the
       disc ID as PARAM.SFO and the library spell it, TEST00006; the database's section
       spelling with a hyphen is not a disc ID. */
    assert(!nk_cheat_panel_open(&panel, "", "TEST00006") && !panel.set && panel.file[0] == '\0');
    assert(!nk_cheat_panel_open(&panel, root, "") && !panel.set);
    assert(!nk_cheat_panel_open(&panel, root, "TEST-00006") && !panel.set);
    nk_cheat_panel_close(&panel);

    /* A game with no cheat file: an empty list, and where its own file would go. */
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(!panel.has_file && !panel.set && panel.count == 0u && !panel.database && panel.problem[0] == '\0');
    assert(strcmp(panel.file, own) == 0);
    assert(!nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)) && strstr(error, "not in the list"));
    nk_cheat_panel_close(&panel);

    /* A database alone: this disc's section, every cheat off, and one turned on by a choice.
       The database is not rewritten. */
    put_text(database, database_file);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.has_file && panel.database && panel.count == 1u && !panel.chosen && panel.on[0] == 0u);
    assert(strcmp(panel.file, database) == 0);
    assert(!nk_platform_file_exists(panel.choices));
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)) && error[0] == '\0');
    assert(panel.chosen && panel.on[0] == 1u && panel_state(&panel, 0u) == NK_CHEAT_ON);
    nk_cheat_panel_counts(&panel, &on, &refused);
    assert(on == 1u && refused == 0u);
    before = read_all(database, &before_size);
    assert(before && before_size == sizeof(database_file) - 1u && memcmp(before, database_file, before_size) == 0);
    free(before);
    nk_cheat_panel_close(&panel);
    /* The choice is remembered: a panel opened again reads it. */
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.chosen && panel.count == 1u && panel.on[0] == 1u);
    /* Another game has no choices of its own, and its cheats stay off. */
    {
        NkCheatPanel other;
        assert(nk_cheat_panel_open(&other, root, "TEST00007"));
        assert(other.count == 1u && !other.chosen && other.on[0] == 0u);
        assert(strcmp(other.choices, panel.choices) != 0);
        nk_cheat_panel_close(&other);
    }
    assert(nk_cheat_panel_set(&panel, 0u, false, error, sizeof(error)) && panel.on[0] == 0u && panel.chosen);
    nk_cheat_panel_close(&panel);

    /* The game's own file wins over the database. Its _C lines decide until a choice is made,
       and the choices saved for the database's cheat name no cheat here. */
    put_text(own, own_file);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.has_file && !panel.database && strcmp(panel.file, own) == 0 && panel.count == 3u);
    assert(panel.chosen && panel.on[0] == 0u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(!panel.chosen && panel.on[0] == 0u && panel.on[1] == 1u && panel.on[2] == 0u);
    nk_cheat_panel_counts(&panel, &on, &refused);
    assert(on == 1u && refused == 0u);

    /* A cheat that cannot run is named, with its line, and is never turned on; nothing is
       written for the attempt. */
    assert(nk_cheats_info(panel.set, 2u, &info) && info.state == NK_CHEAT_OFF && info.refused_line == 8u &&
           strstr(info.reason, "0xB") != NULL);
    assert(!nk_cheat_panel_set(&panel, 2u, true, error, sizeof(error)));
    assert(strstr(error, "cannot run") && strstr(error, "line 8") && strstr(error, "0xB"));
    assert(panel.on[2] == 0u && !panel.chosen && !nk_platform_file_exists(panel.choices));
    assert(!nk_cheat_panel_set(&panel, 3u, true, error, sizeof(error)) && strstr(error, "not in the list"));

    /* Turning the first on keeps the second as the file had it, and the user's file is as it
       was, byte for byte. */
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)));
    assert(panel.chosen && panel.on[0] == 1u && panel.on[1] == 1u && panel.on[2] == 0u);
    assert(nk_cheat_panel_set(&panel, 1u, false, error, sizeof(error)));
    assert(panel.on[0] == 1u && panel.on[1] == 0u && panel_state(&panel, 1u) == NK_CHEAT_OFF);
    before = read_all(own, &before_size);
    assert(before && before_size == sizeof(own_file) - 1u && memcmp(before, own_file, before_size) == 0);
    free(before);
    choices = read_all(panel.choices, &choices_size);
    assert(choices && strstr(choices, NK_CHEATS_CHOICES_HEADER "\n") != NULL && strstr(choices, " First\n") != NULL &&
           strstr(choices, "Second") == NULL);
    free(choices);
    nk_cheat_panel_close(&panel);

    /* Choices that are not a text this version reads: the panel says so, shows the file's own
       list, and the next change saves choices that load again. */
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    put_text(panel.choices, "nakagawa-cheat-choices 9\non 0000000000000000\n");
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(strstr(panel.problem, "cannot be used") && strstr(panel.problem, "applies no cheats"));
    assert(!panel.chosen && panel.count == 3u && panel.on[1] == 1u);
    assert(nk_cheat_panel_set(&panel, 1u, false, error, sizeof(error)));
    assert(panel.problem[0] == '\0' && panel.chosen && panel.on[0] == 0u && panel.on[1] == 0u);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    assert(remove(own) == 0 && remove(database) == 0);
}

int main(void) {
    char root[NK_MAX_PATH];
    native_test_create_root("test_cheat_db");
    native_test_capture_real_config_probe();
    native_test_isolate_user_data_roots();
    native_test_assert_cache_root_isolated();
    native_test_assert_config_root_isolated();
    snprintf(root, sizeof(root), "%s", native_test_get_root());
    assert(nk_platform_mkdir_p(root));
    test_repository_list();
    test_list_refusals();
    test_check_text();
    test_turn_off();
    test_game_count();
    test_result_text();
    test_fetch_sources();
    test_download(root);
    test_import(root);
    test_enabled_cheats_start_off(root);
    test_state_character_is_never_a_reason(root);
    test_panel(root);
    printf("test_cheat_db: all passed\n");
    return 0;
}
