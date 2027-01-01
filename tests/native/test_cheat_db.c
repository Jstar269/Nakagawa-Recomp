/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Unit tests for the cheat database download and import (src/player/cheat_db.c, #2639).
 * Most HTTP exchanges go through an in-memory fake transport. The route test near the end talks to
 * a server of its own on the loopback address (127.0.0.1, a port the system picks). No test here
 * touches the internet (AGENTS.md section 5), and every database is a synthetic one written here.
 * The Cheats panel's list and its saved choices (cheat_db.h) are tested here too, on synthetic
 * files. */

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
#  include <sys/socket.h>
#  include <unistd.h>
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
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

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
    /* #5244: an answer a transport followed to another address on the same host is taken. */
    memset(&net, 0, sizeof(net));
    add_answer(&net, NK_CHEAT_DB_SOURCES_URL, list, n)->final_url =
        "https://" NK_CHEAT_DB_HOST "/Jstar269/nakagawa-recomp/main/assets/moved_sources.json";
    assert(nk_cheat_db_fetch_sources(fake_open, &net, &sources, error, sizeof(error)) ==
           NK_CHEAT_DB_OK);
    assert(sources.count == 1u && net.closes == 1);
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
    static const char twice_file[] =
        "_S TEST-00006\n"
        "_C1 Listed twice\n"
        "_L 0x00001000 0x00000001\n"
        "_C0 Another\n"
        "_L 0x00001006 0x00000006\n"
        "_C0 Listed twice\n"
        "_L 0x00001000 0x00000001\n";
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

    /* #6282 and nk_cheats.h. CWCheat offsets start at 0x08800000. */
    put_text(own, "_S TEST-00006\n_C1 Last byte\n_L 0x043fffff 0x00000001\n"
                  "_C1 Past RAM\n_L 0x04400000 0x00000001\n");
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel_state(&panel, 0) == NK_CHEAT_REFUSED);
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open_for_arena(&panel, root, "TEST00006", 0x0cc00000u));
    assert(panel_state(&panel, 0) == NK_CHEAT_ON && panel_state(&panel, 1) == NK_CHEAT_REFUSED);
    nk_cheat_panel_close(&panel);
    assert(remove(own) == 0);

    /* A copy placed on disk skips the import step. It still needs an explicit choice (#2639). */
    put_text(database, own_file);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.database && panel.count == 3u && panel.on[1] == 0u);
    assert(panel_state(&panel, 1u) == NK_CHEAT_OFF && !panel.chosen);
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

    /* The game's own file wins over the database. Its _C lines decide until a choice is made in
       it: the choices saved for the database's list are not this list's (#5897). */
    put_text(own, own_file);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.has_file && !panel.database && strcmp(panel.file, own) == 0 && panel.count == 3u);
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
    assert(strstr(panel.problem, "saved choices") && strstr(panel.problem, "applies no cheats"));
    assert(!panel.chosen && panel.count == 3u && panel.on[1] == 1u);
    assert(nk_cheat_panel_set(&panel, 1u, false, error, sizeof(error)));
    assert(panel.problem[0] == '\0' && panel.chosen && panel.on[0] == 0u && panel.on[1] == 0u);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);

    /* A cheat the file lists twice is one choice: either row turns both on and off. A choice that
       cannot be saved (a folder stands where its file goes) leaves each row as it was. */
    put_text(own, twice_file);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.count == 3u && panel.on[0] == 1u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(nk_platform_mkdir_p(panel.choices));
    assert(!nk_cheat_panel_all_off(&panel, error, sizeof(error)) && strstr(error, "could not be saved"));
    assert(panel.on[0] == 1u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(!nk_cheat_panel_set(&panel, 2u, true, error, sizeof(error)) && strstr(error, "could not be saved"));
    assert(panel.on[0] == 1u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(nk_platform_remove_tree(panel.choices, NULL));
    assert(nk_cheat_panel_set(&panel, 0u, false, error, sizeof(error)));
    assert(panel.on[0] == 0u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(nk_cheat_panel_set(&panel, 2u, true, error, sizeof(error)));
    assert(panel.on[0] == 1u && panel.on[1] == 0u && panel.on[2] == 1u);
    assert(nk_cheat_panel_set(&panel, 2u, false, error, sizeof(error)));
    assert(panel.on[0] == 0u && panel.on[1] == 0u && panel.on[2] == 0u);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    /* Synthetic CWCheat text (src/core/nk_cheats.h). The notes describe the file's
       entries. The write limit comes from the reader, with no game or PSP involved. */
    put_text(own, "_C1 Counter\n// Keeps the counter full.\n_L 0x10001000 0x00000001\n"
                  "_C1 Timer\n# Stops the timer.\n_L 0x00001002 0x00000002\n"
                  "_C1 Refused\n_L 0xB0000000 0x00000000\n");
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(nk_cheats_info(panel.set, 0, &info) && !strcmp(info.note, "Keeps the counter full.") && info.max_bytes == 2);
    assert(nk_cheats_info(panel.set, 1, &info) && !strcmp(info.note, "Stops the timer.") && info.max_bytes == 1);
    assert(nk_cheats_info(panel.set, 2, &info) && !*info.note && info.state == NK_CHEAT_REFUSED);
    nk_cheat_panel_counts(&panel, &on, &refused);
    assert(on == 2 && refused == 1);
    assert(nk_cheat_panel_all_off(&panel, error, sizeof(error)));
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.chosen && panel.count == 3 && !panel.on[0] && !panel.on[1] && !panel.on[2]);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    assert(remove(own) == 0);
    /* The database's list is back, with its own choices: its one cheat was turned off. */
    assert(nk_cheat_panel_open(&panel, root, "TEST00006"));
    assert(panel.database && panel.chosen && panel.count == 1u && panel.on[0] == 0u);
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    assert(remove(database) == 0);
}

/* Opens the game's list and checks which file it is and which cheats are on, one letter for
 * each cheat of the file: '1' on, '0' off. */
static void expect_panel(NkCheatPanel *panel, const char *root, bool database, const char *on) {
    assert(nk_cheat_panel_open(panel, root, "TEST00006"));
    assert(panel->database == database && panel->problem[0] == '\0' && panel->count == strlen(on));
    for (size_t i = 0u; i < panel->count; i++) {
        assert(panel->on[i] == (on[i] == '1' ? 1u : 0u));
        assert(panel_state(panel, i) == (on[i] == '1' ? NK_CHEAT_ON : NK_CHEAT_OFF));
    }
}

/* The database's list and the game's own file keep their choices apart (#5897): a change in one
 * leaves the other's alone, in both directions, also for a cheat that stands in both, and the one
 * choices file older versions wrote for both lists is read as before and lost by neither. */
static void test_panel_keeps_the_lists_apart(const char *root) {
    static const char database_file[] =
        "_S TEST-00006\n"
        "_C0 Only in the database\n"
        "_L 0x00001000 0x00000001\n"
        "_C0 Same name\n"
        "_L 0x00001001 0x00000002\n"
        "_C0 Same name and code\n"
        "_L 0x00001002 0x00000003\n";
    static const char own_file[] =
        "_S TEST-00006\n"
        "_C0 Only in my file\n"
        "_L 0x00001003 0x00000004\n"
        "_C0 Same name\n"
        "_L 0x00001004 0x00000005\n"
        "_C0 Same name and code\n"
        "_L 0x00001002 0x00000003\n";
    const char sep = nk_platform_path_separator();
    NkCheatPanel panel;
    char own[NK_MAX_PATH + 32], older[NK_MAX_PATH + 32], blocked[NK_MAX_PATH];
    char database[NK_MAX_PATH];
    char error[384];
    char *before, *after;
    size_t before_size, after_size;
    assert(snprintf(own, sizeof(own), "%s%ccheats%cTEST00006.ini", root, sep, sep) < (int)sizeof(own));
    assert(snprintf(older, sizeof(older), "%s%ccheats%cTEST00006.choices", root, sep, sep) < (int)sizeof(older));
    assert(nk_cheat_db_path(root, database, sizeof(database)));

    /* Two cheats of the database on; then an own file, whose list has none of them on. */
    put_text(database, database_file);
    expect_panel(&panel, root, true, "000");
    assert(nk_cheat_panel_set(&panel, 1u, true, error, sizeof(error)));
    assert(nk_cheat_panel_set(&panel, 2u, true, error, sizeof(error)));
    nk_cheat_panel_close(&panel);
    put_text(own, own_file);
    expect_panel(&panel, root, false, "000");
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)));
    nk_cheat_panel_close(&panel);
    expect_panel(&panel, root, false, "100");
    nk_cheat_panel_close(&panel);

    /* The own file is gone: the database's two are still on. A change here, and the own file's
       choice is there again when the file is. */
    assert(remove(own) == 0);
    expect_panel(&panel, root, true, "011");
    assert(nk_cheat_panel_set(&panel, 2u, false, error, sizeof(error)));
    nk_cheat_panel_close(&panel);
    put_text(own, own_file);
    expect_panel(&panel, root, false, "100");
    /* The cheat with the same name and code is on in this list alone. */
    assert(nk_cheat_panel_set(&panel, 2u, true, error, sizeof(error)));

    /* A choice that cannot be saved (a folder stands where the file goes) leaves the switch and
       both lists' choices as they were. */
    snprintf(blocked, sizeof(blocked), "%s", panel.choices);
    before = read_all(blocked, &before_size);
    assert(before && remove(blocked) == 0 && nk_platform_mkdir_p(blocked));
    assert(!nk_cheat_panel_set(&panel, 1u, true, error, sizeof(error)) && strstr(error, "could not be saved"));
    assert(panel.on[0] == 1u && panel.on[1] == 0u && panel.on[2] == 1u);
    nk_cheat_panel_close(&panel);
    assert(nk_platform_remove_empty_dir(blocked));
    put_text(blocked, before);
    free(before);
    expect_panel(&panel, root, false, "101");
    nk_cheat_panel_close(&panel);
    assert(remove(own) == 0);
    expect_panel(&panel, root, true, "010");

    /* The database lost a cheat that was on: the file holds only the list's own cheats after the
       next change, so it cannot grow from one database to the next. */
    nk_cheat_panel_close(&panel);
    put_text(database, "_S TEST-00006\n_C0 A new one\n_L 0x00001006 0x00000006\n");
    expect_panel(&panel, root, true, "0");
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)));
    after = read_all(panel.choices, &after_size);
    assert(after && strstr(after, " A new one\n") && !strstr(after, "Same name"));
    free(after);

    /* The file older versions shared between the lists: the text both versions write, under the
       older name. Each list reads it while it has no file of its own, a change in one list
       leaves it for the other, and nothing writes it again. */
    assert(remove(panel.choices) == 0 && remove(blocked) == 0);
    nk_cheat_panel_close(&panel);
    put_text(database, database_file);
    expect_panel(&panel, root, true, "000");
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)));
    assert(nk_cheat_panel_set(&panel, 1u, true, error, sizeof(error)));
    assert(rename(panel.choices, older) == 0);
    nk_cheat_panel_close(&panel);
    before = read_all(older, &before_size);
    assert(before);
    expect_panel(&panel, root, true, "110");
    nk_cheat_panel_close(&panel);
    put_text(own, own_file);
    expect_panel(&panel, root, false, "000");
    assert(panel.chosen);
    assert(nk_cheat_panel_set(&panel, 0u, true, error, sizeof(error)));
    nk_cheat_panel_close(&panel);
    expect_panel(&panel, root, false, "100");
    assert(remove(panel.choices) == 0);
    nk_cheat_panel_close(&panel);
    assert(remove(own) == 0);
    expect_panel(&panel, root, true, "110");
    assert(nk_cheat_panel_set(&panel, 0u, false, error, sizeof(error)));
    after = read_all(older, &after_size);
    assert(after && after_size == before_size && memcmp(after, before, before_size) == 0);
    free(after);
    free(before);
    nk_cheat_panel_close(&panel);
    expect_panel(&panel, root, true, "010");
    assert(remove(panel.choices) == 0 && remove(older) == 0);
    nk_cheat_panel_close(&panel);
    assert(remove(database) == 0);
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
   The route test below sends the player's own requests over a real TCP connection to a server
   that lives in this process and listens on 127.0.0.1 at a port the system picks, so nothing
   leaves the machine. Every https:// host the code under test names is mapped to that one server;
   the server records the request it was sent and answers from a table written for the test. The
   transport keeps the rules of the one the Cheat database page uses (player_cheat_db_native_get in
   src/player/main.c, over package_builder_native_transport_get_following): a GET with the host and
   the page's client name, a redirect within the host followed, one to another host handed back
   unfollowed for cheat_db.c to refuse (#5244). The server is pumped from the client's own reads, so no thread,
   sleep or fixed port is needed. */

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
    char requests[4][512];           /* the request text the server read, per connection */
    char location[512];              /* the Location header of the answer being read */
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

/* One GET over a real connection to the test's server, with the host and the client name and
   nothing more. False, with nothing open, when the host does not answer (the server stopped
   listening) or the connection ends before the answer's headers do. */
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
                                    "Connection: close\r\n\r\n",
                                    path, host, user_agent);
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

/* The stand-in for the page's transport, refused before sending for any host but
   NK_CHEAT_DB_HOST, as player_cheat_db_native_get does: the native sender's rule
   (package_http_open_following_any) over lb_get_once, with the client name the page's job gives
   its transport. */
static bool lb_open(void *context, const char *url, const char *allowed_host,
                    PackageHttpResponse *response) {
    const PackageHttpOptions options = {NK_CHEAT_DB_USER_AGENT, NULL};
    if (!allowed_host || strcmp(allowed_host, NK_CHEAT_DB_HOST) != 0) {
        memset(response, 0, sizeof(*response));
        return false;
    }
    return package_http_open_following_any(lb_get_once, context, &options, url, allowed_host,
                                           response);
}

/* The route the Cheat database page's two buttons take, end to end on loopback (#4757): the list
   of sources is fetched, then the database it names is downloaded, checked against the list's
   pinned size and SHA-256, read, turned off, and installed as cheats/cheat.db, all over a real
   TCP connection with the page's own transport rules (lb_open above). The fixtures are written for
   the test in the shape of what the page really offers (#4755), not copied from it:
   - the list as the repository keeps it (assets/cheat_db_sources.json): pretty-printed, one
     source pinned to a commit;
   - a database about as large as the one the list names (more than 9 MB, so it arrives over
     more than a hundred reads), with Windows line endings, cheats that start enabled ("_C1"), one marked
     with a letter O ("_CO"), games that have a section and no cheat, and one game named by two
     sections;
   - both served as text/plain, as raw.githubusercontent.com labels them.
   Each failure runs with that database installed, which must stay byte for byte as it was, and
   gives the sentence the page shows (nk_cheat_db_result_text): the host unreachable, a 404, a
   redirect to another host (refused by name: no second request goes anywhere), a download cut short,
   one that announces or sends more than the pinned size, a page where the database should be, and
   a file of the pinned size that is not the pinned file. The page has no switch: nothing is
   requested until a button is pressed, and the second button asks before it replaces a database
   (test_next_ui_cheat_database_two_step_consent in test_player_ui.py). Here a replace that was not
   confirmed is shown to send nothing. */
#define ROUTE_DB_MIN_BYTES (9u * 1024u * 1024u)
#define ROUTE_COMMIT "89abcdef0123456789abcdef0123456789abcdef"
#define ROUTE_DB_URL NK_CHEAT_DB_URL_PREFIX "example-keeper/example-cheat-db/" ROUTE_COMMIT "/cheat.db"

typedef struct {
    char *served;            /* the bytes the server sends */
    char *installed;         /* the same with every cheat off: what must land on disk */
    size_t size;
    uint32_t games;          /* games with at least one cheat, each counted once */
    uint32_t cheats;
    uint32_t empty_games;
    uint32_t enabled;        /* cheats whose state character was not '0' */
} RouteDatabase;

/* Appends to both copies, what the server sends and what must land on disk. */
static void route_append(RouteDatabase *db, size_t capacity, const char *format, ...) {
    va_list args;
    int n;
    va_start(args, format);
    n = vsnprintf(db->served + db->size, capacity - db->size, format, args);
    va_end(args);
    assert(n > 0 && (size_t)n < capacity - db->size);
    memcpy(db->installed + db->size, db->served + db->size, (size_t)n);
    db->size += (size_t)n;
}

/* One cheat: its _C line with the state character given (the installed copy has '0'), then one
   to four code lines. */
static void route_cheat(RouteDatabase *db, size_t capacity, char state, uint32_t game,
                        uint32_t index) {
    const size_t at = db->size;
    const uint32_t lines = 1u + (game + index) % 4u;
    route_append(db, capacity, "_C%c Synthetic cheat %u for game %u\r\n", state,
                 (unsigned)index + 1u, (unsigned)game);
    db->installed[at + 2u] = '0';
    if (state != '0') db->enabled++;
    for (uint32_t l = 0u; l < lines; l++) {
        route_append(db, capacity, "_L 0x2%07X 0x%08X\r\n",
                     (unsigned)(0x10000u + ((game * 64u + index * 16u + l * 4u) & 0xFFFFCu)),
                     (unsigned)(game * 2654435761u + index));
    }
    db->cheats++;
}

static void route_database(RouteDatabase *db) {
    const size_t capacity = ROUTE_DB_MIN_BYTES + 4096u;
    uint32_t game = 0u;
    memset(db, 0, sizeof(*db));
    db->served = (char *)malloc(capacity);
    db->installed = (char *)malloc(capacity);
    assert(db->served && db->installed);
    route_append(db, capacity, "// A synthetic CWCheat database written for this test\r\n");
    while (db->size < ROUTE_DB_MIN_BYTES) {
        game++;
        route_append(db, capacity, "_S ULUS-%05u\r\n_G Synthetic Game %u\r\n", (unsigned)game,
                     (unsigned)game);
        if (game % 9u == 0u) {
            db->empty_games++; /* a game with a section and no cheat */
            continue;
        }
        for (uint32_t c = 0u, count = 1u + game % 6u; c < count; c++) {
            const char state = game == 5u && c == 0u ? 'O' : (game + c) % 4u == 0u ? '1' : '0';
            route_cheat(db, capacity, state, game, c);
        }
        db->games++;
    }
    /* The first game again, under a second section: one game, one more cheat. */
    route_append(db, capacity, "_S ULUS-00001\r\n_G Synthetic Game 1\r\n");
    route_cheat(db, capacity, '1', 1u, 9u);
}

/* The list as the repository keeps it, naming the one database. */
static size_t route_list(char *out, size_t capacity, const RouteDatabase *db) {
    char sha[65];
    int n;
    sha256_hex(db->served, db->size, sha);
    n = snprintf(out, capacity,
                 "{\n"
                 "  \"format\": \"nakagawa-cheat-db-sources\",\n"
                 "  \"schema_version\": 1,\n"
                 "  \"sources\": [\n"
                 "    {\n"
                 "      \"id\": \"example-cheat-db\",\n"
                 "      \"name\": \"Example Cheat Database\",\n"
                 "      \"maintainer\": \"Example Keeper\",\n"
                 "      \"licence\": \"No licence stated\",\n"
                 "      \"homepage\": \"https://example.invalid/example-cheat-db\",\n"
                 "      \"commit\": \"" ROUTE_COMMIT "\",\n"
                 "      \"url\": \"" ROUTE_DB_URL "\",\n"
                 "      \"size\": %lu,\n"
                 "      \"sha256\": \"%s\"\n"
                 "    }\n"
                 "  ]\n"
                 "}\n",
                 (unsigned long)db->size, sha);
    assert(n > 0 && (size_t)n < capacity);
    return (size_t)n;
}

static bool route_file_is(const char *path, const char *bytes, size_t size) {
    FILE *f = nk_fopen_utf8(path, "rb");
    char block[65536];
    size_t at = 0u, got;
    bool same = f != NULL;
    while (same && (got = fread(block, 1u, sizeof(block), f)) > 0u) {
        same = at + got <= size && memcmp(block, bytes + at, got) == 0;
        at += got;
    }
    if (f) fclose(f);
    return same && at == size;
}

static void test_route_over_loopback(const char *root) {
    static char list_text[4096];
    static const unsigned char kPage[] =
        "<!DOCTYPE html><html><body><h1>Rate limited</h1></body></html>";
    static const char kExpectedListRequest[] =
        "GET /Jstar269/nakagawa-recomp/main/assets/cheat_db_sources.json HTTP/1.1\r\nHost: "
        NK_CHEAT_DB_HOST "\r\nUser-Agent: " NK_CHEAT_DB_USER_AGENT "\r\nConnection: close\r\n\r\n";
    static const char kExpectedDbRequest[] =
        "GET /example-keeper/example-cheat-db/" ROUTE_COMMIT "/cheat.db HTTP/1.1\r\nHost: "
        NK_CHEAT_DB_HOST "\r\nUser-Agent: " NK_CHEAT_DB_USER_AGENT "\r\nConnection: close\r\n\r\n";
    static const char kMovedList[] = "https://" NK_CHEAT_DB_HOST "/moved/sources.json";
    static const char kMovedDb[] = "https://" NK_CHEAT_DB_HOST "/moved/cheat.db";
    static const char kExpectedMovedList[] =
        "GET /moved/sources.json HTTP/1.1\r\nHost: "
        NK_CHEAT_DB_HOST "\r\nUser-Agent: " NK_CHEAT_DB_USER_AGENT "\r\nConnection: close\r\n\r\n";
    static const char kExpectedMovedDb[] =
        "GET /moved/cheat.db HTTP/1.1\r\nHost: "
        NK_CHEAT_DB_HOST "\r\nUser-Agent: " NK_CHEAT_DB_USER_AGENT "\r\nConnection: close\r\n\r\n";
    static const char kNotReached[] = "Couldn't download from GitHub. Nothing was changed.";
    static const char kNotExpected[] =
        "The download wasn't the file the source list names. Nothing was changed.";
    RouteDatabase db;
    NkCheatDbSources sources;
    NkCheatDbCounts counts;
    NkCheatPanel panel;
    LbServer srv;
    char data_root[NK_MAX_PATH];
    char dest[NK_MAX_PATH];
    char error[256];
    char said[192];
    char want[192];
    size_t list_size;

    route_database(&db);
    list_size = route_list(list_text, sizeof(list_text), &db);
    assert(db.size > ROUTE_DB_MIN_BYTES && db.size < NK_CHEATS_MAX_FILE_BYTES);
    assert(db.games > 20000u && db.empty_games > 2000u && db.enabled > 20000u);
    snprintf(data_root, sizeof(data_root), "%s%croute", root, nk_platform_path_separator());
    assert(nk_platform_mkdir_p(data_root));
    assert(nk_cheat_db_path(data_root, dest, sizeof(dest)));

    /* First button: one request for the project's list on the one host, read as the page shows
       it. */
    {
        const LbReply list[1] = {{200, NULL, "text/plain; charset=utf-8",
                                  (const unsigned char *)list_text, list_size, -1}};
        NkCheatDbStatus status;
        lb_start(&srv, list, 1u);
        status = nk_cheat_db_fetch_sources(lb_open, &srv, &sources, error, sizeof(error));
        if (status != NK_CHEAT_DB_OK) {
            printf("[CHEAT_DB_TEST] route list: %s\n", error);
            fflush(stdout); /* before the assert ends the run */
        }
        assert(status == NK_CHEAT_DB_OK);
        assert(srv.served == 1u && strcmp(srv.requests[0], kExpectedListRequest) == 0);
        assert(srv.responses_closed == 1);
        assert(sources.count == 1u && strcmp(sources.sources[0].name, "Example Cheat Database") == 0 &&
               strcmp(sources.sources[0].maintainer, "Example Keeper") == 0 &&
               strcmp(sources.sources[0].licence, "No licence stated") == 0 &&
               strcmp(sources.sources[0].url, ROUTE_DB_URL) == 0 && sources.sources[0].size == db.size);
        lb_finish(&srv);
    }

    /* Second button: the database, over many reads, installed with every cheat off and
       nothing else changed (the Windows line endings stay), and the page's sentence. */
    {
        const LbReply database[1] = {{200, NULL, "text/plain; charset=utf-8",
                                      (const unsigned char *)db.served, db.size, -1}};
        NkCheatDbStatus status;
        lb_start(&srv, database, 1u);
        status = nk_cheat_db_download(lb_open, &srv, &sources.sources[0], dest, false, NULL, NULL,
                                      &counts, error, sizeof(error));
        if (status != NK_CHEAT_DB_OK) {
            printf("[CHEAT_DB_TEST] route download: %s\n", error);
            fflush(stdout); /* before the assert ends the run */
        }
        assert(status == NK_CHEAT_DB_OK);
        assert(srv.served == 1u && strcmp(srv.requests[0], kExpectedDbRequest) == 0);
        assert(srv.responses_closed == 1);
        printf("[CHEAT_DB_TEST] route: %lu bytes, %u games (%u with no cheat), %u cheats, %u enabled "
               "in the source\n", (unsigned long)db.size, (unsigned)db.games,
               (unsigned)db.empty_games, (unsigned)db.cheats, (unsigned)db.enabled);
        assert(counts.games == db.games && counts.cheats == db.cheats);
        assert(route_file_is(dest, db.installed, db.size));
        lb_finish(&srv);
        nk_cheat_db_result_text(NK_CHEAT_DB_OK, &counts, said, sizeof(said));
        {
            char digits[16], grouped[24];
            size_t length, at = 0u;
            snprintf(digits, sizeof(digits), "%u", (unsigned)db.games);
            length = strlen(digits);
            for (size_t i = 0u; i < length; i++) {
                if (i > 0u && (length - i) % 3u == 0u) grouped[at++] = ',';
                grouped[at++] = digits[i];
            }
            grouped[at] = '\0';
            snprintf(want, sizeof(want), "Cheats added for %s games. All start off.", grouped);
        }
        assert(strcmp(said, want) == 0);
    }

    /* What a game then reads: a game whose cheats started enabled has them all off, the one with
       the letter O too, the game named by two sections lists the cheats of both, and a game with
       a section and no cheat lists none. */
    assert(nk_cheat_panel_open(&panel, data_root, "ULUS00004"));
    assert(panel.database && panel.count == 5u && !panel.chosen);
    for (size_t i = 0u; i < panel.count; i++) assert(panel.on[i] == 0u);
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, data_root, "ULUS00005"));
    assert(panel.count == 6u && panel.on[0] == 0u);
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, data_root, "ULUS00001"));
    assert(panel.count == 3u && panel.on[0] == 0u && panel.on[1] == 0u && panel.on[2] == 0u);
    nk_cheat_panel_close(&panel);
    assert(nk_cheat_panel_open(&panel, data_root, "ULUS00009"));
    assert(panel.database && panel.count == 0u);
    nk_cheat_panel_close(&panel);

    /* Not confirmed: with a database there, the second button sends nothing. */
    {
        const LbReply database[1] = {{200, NULL, "text/plain; charset=utf-8",
                                      (const unsigned char *)db.served, db.size, -1}};
        lb_start(&srv, database, 1u);
        assert(nk_cheat_db_download(lb_open, &srv, &sources.sources[0], dest, false, NULL, NULL,
                                    &counts, error, sizeof(error)) == NK_CHEAT_DB_EXISTS);
        assert(srv.served == 0u);
        nk_cheat_db_result_text(NK_CHEAT_DB_EXISTS, &counts, said, sizeof(said));
        assert(strcmp(said, "A cheat database is already there. Nothing was changed.") == 0);
        lb_finish(&srv);
    }

    /* #5244: a list or a database that moved within the host still arrives. The second request is
       the same but for its path, and the database is still checked against its pin. */
    {
        const LbReply list[2] = {{301, kMovedList, "text/html", NULL, 0u, -1},
                                 {200, NULL, "text/plain; charset=utf-8",
                                  (const unsigned char *)list_text, list_size, -1}};
        const LbReply database[2] = {{302, kMovedDb, "text/html", NULL, 0u, -1},
                                     {200, NULL, "text/plain; charset=utf-8",
                                      (const unsigned char *)db.served, db.size, -1}};
        NkCheatDbSources moved;
        lb_start(&srv, list, 2u);
        assert(nk_cheat_db_fetch_sources(lb_open, &srv, &moved, error, sizeof(error)) ==
               NK_CHEAT_DB_OK);
        assert(moved.count == 1u && strcmp(moved.sources[0].url, ROUTE_DB_URL) == 0);
        assert(srv.served == 2u && strcmp(srv.requests[0], kExpectedListRequest) == 0 &&
               strcmp(srv.requests[1], kExpectedMovedList) == 0);
        assert(srv.responses_closed == 2);
        lb_finish(&srv);
        assert(remove(dest) == 0);
        lb_start(&srv, database, 2u);
        assert(nk_cheat_db_download(lb_open, &srv, &sources.sources[0], dest, false, NULL, NULL,
                                    &counts, error, sizeof(error)) == NK_CHEAT_DB_OK);
        assert(srv.served == 2u && strcmp(srv.requests[0], kExpectedDbRequest) == 0 &&
               strcmp(srv.requests[1], kExpectedMovedDb) == 0);
        assert(srv.responses_closed == 2);
        assert(route_file_is(dest, db.installed, db.size));
        lb_finish(&srv);
    }

    /* Each refusal, confirmed to replace: the installed database stays byte for byte, the page
       says why, and one request at most was sent. */
    {
        static const char kElsewhere[] =
            "https://objects.example.invalid/example-cheat-db/" ROUTE_COMMIT "/cheat.db";
        char *other = (char *)malloc(db.size);
        assert(other);
        memcpy(other, db.served, db.size);
        other[db.size / 2u] = other[db.size / 2u] == '7' ? '8' : '7';
        const LbReply database[1] = {{200, NULL, "text/plain; charset=utf-8",
                                      (const unsigned char *)db.served, db.size, -1}};
        const LbReply gone[1] = {{404, NULL, "text/plain; charset=utf-8",
                                  (const unsigned char *)"404: Not Found", 14u, -1}};
        const LbReply elsewhere[2] = {
            {302, kElsewhere, "text/html", NULL, 0u, -1},
            {200, NULL, "text/plain", (const unsigned char *)db.served, db.size, -1}};
        const LbReply cut[1] = {{200, NULL, "text/plain; charset=utf-8",
                                 (const unsigned char *)db.served, db.size / 3u, (long)db.size}};
        const LbReply announced[1] = {{200, NULL, "text/plain; charset=utf-8",
                                       (const unsigned char *)db.served, db.size,
                                       (long)db.size + 1L}};
        const LbReply grows[1] = {{200, NULL, "text/plain; charset=utf-8",
                                   (const unsigned char *)db.served, db.size, -2}};
        const LbReply page[1] = {{200, NULL, "text/plain; charset=utf-8", kPage,
                                  sizeof(kPage) - 1u, -1}};
        const LbReply not_pinned[1] = {{200, NULL, "text/plain; charset=utf-8",
                                        (const unsigned char *)other, db.size, -1}};
        const LbReply wrong_type[] = {{200, NULL, "text/html",
                                       (const unsigned char *)db.served, db.size, -1}};
        NkCheatDbSource shorter = sources.sources[0];
        struct {
            const char *name;
            const LbReply *replies;
            size_t count;
            bool listening;
            const NkCheatDbSource *source;
            NkCheatDbStatus status;
            size_t requests;
            const char *said;
        } cases[] = {
            {"host unreachable", database, 1u, false, &sources.sources[0], NK_CHEAT_DB_NOT_REACHED,
             0u, kNotReached},
            {"no such file", gone, 1u, true, &sources.sources[0], NK_CHEAT_DB_HTTP_STATUS, 1u,
             kNotReached},
            {"wrong type", wrong_type, 1u, true, &sources.sources[0], NK_CHEAT_DB_NOT_A_DATABASE,
             1u, "That file isn't a cheat database. Nothing was changed."},
            {"redirect to another host", elsewhere, 2u, true, &sources.sources[0],
             NK_CHEAT_DB_REDIRECT_REFUSED, 1u, kNotReached},
            {"cut short", cut, 1u, true, &sources.sources[0], NK_CHEAT_DB_TRUNCATED, 1u,
             "The download stopped early. Nothing was changed."},
            {"announces more than the pinned size", announced, 1u, true, &sources.sources[0],
             NK_CHEAT_DB_SIZE_MISMATCH, 1u, kNotExpected},
            /* The list pins one byte less, and the answer says nothing of its length. */
            {"sends more than the pinned size", grows, 1u, true, &shorter,
             NK_CHEAT_DB_SIZE_MISMATCH, 1u, kNotExpected},
            {"a page where the database should be", page, 1u, true, &sources.sources[0],
             NK_CHEAT_DB_SIZE_MISMATCH, 1u, kNotExpected},
            {"the pinned size, not the pinned file", not_pinned, 1u, true, &sources.sources[0],
             NK_CHEAT_DB_HASH_MISMATCH, 1u, kNotExpected},
        };
        shorter.size = db.size - 1u;
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            NkCheatDbStatus status;
            lb_start(&srv, cases[i].replies, cases[i].count);
            if (!cases[i].listening) lb_stop_listening(&srv);
            status = nk_cheat_db_download(lb_open, &srv,
                                          cases[i].source, dest, true, NULL, NULL, &counts, error,
                                          sizeof(error));
            nk_cheat_db_result_text(status, &counts, said, sizeof(said));
            printf("[CHEAT_DB_TEST] route %s: %s (%s), %lu request(s); the page says \"%s\"\n",
                   cases[i].name, nk_cheat_db_status_name(status), error,
                   (unsigned long)srv.served, said);
            assert(status == cases[i].status && srv.served == cases[i].requests);
            assert(strcmp(said, cases[i].said) == 0);
            if (cases[i].listening) {
                assert(strcmp(srv.requests[0], kExpectedDbRequest) == 0);
                assert(srv.responses_closed == 1);
                assert(srv.requests[1][0] == '\0');
            }
            assert(route_file_is(dest, db.installed, db.size));
            lb_finish(&srv);
        }
        free(other);
    }

    /* The first button's refusals: nothing is read from a list that cannot be used. */
    {
        const LbReply page[1] = {{200, NULL, "text/plain; charset=utf-8", kPage,
                                  sizeof(kPage) - 1u, -1}};
        lb_start(&srv, page, 1u);
        assert(nk_cheat_db_fetch_sources(lb_open, &srv, &sources, error, sizeof(error)) ==
               NK_CHEAT_DB_LIST_INVALID);
        assert(srv.served == 1u && strcmp(srv.requests[0], kExpectedListRequest) == 0 &&
               srv.responses_closed == 1);
        nk_cheat_db_result_text(NK_CHEAT_DB_LIST_INVALID, &counts, said, sizeof(said));
        assert(strcmp(said, "The list of sources can't be used. Nothing was changed.") == 0);
        lb_finish(&srv);
        {
            const LbReply elsewhere[2] = {
                {301, "https://example.com/list.json", "text/html", NULL, 0u, -1},
                {200, NULL, "text/plain", (const unsigned char *)list_text, list_size, -1}};
            lb_start(&srv, elsewhere, 2u);
            assert(nk_cheat_db_fetch_sources(lb_open, &srv, &sources, error, sizeof(error)) ==
                   NK_CHEAT_DB_REDIRECT_REFUSED);
            assert(srv.served == 1u && srv.responses_closed == 1);
            lb_finish(&srv);
        }
        lb_start(&srv, page, 1u);
        lb_stop_listening(&srv);
        assert(nk_cheat_db_fetch_sources(lb_open, &srv, &sources, error, sizeof(error)) ==
               NK_CHEAT_DB_NOT_REACHED);
        assert(srv.served == 0u);
        lb_finish(&srv);
    }
    assert(route_file_is(dest, db.installed, db.size));
    assert(remove(dest) == 0);
    free(db.served);
    free(db.installed);
    printf("[CHEAT_DB_TEST] route over loopback: PASS\n");
}

#if defined(__linux__) && !defined(__ANDROID__)
/* #5557: the Linux sender turned the page's kind of request (a redirect followed, any other answer
   handed back) away before anything was sent, so the download never worked there. A request that
   was cancelled first names the cancel only when the sender takes it, and sends nothing. */
static void test_native_sender_takes_the_page_request(void) {
    PackageHttpCancel *cancel = package_http_cancel_create();
    PackageHttpOptions options = {NK_CHEAT_DB_USER_AGENT, cancel};
    PackageHttpResponse response;
    assert(cancel != NULL);
    package_http_cancel(cancel);
    assert(!package_builder_native_transport_get_following(&options, NK_CHEAT_DB_SOURCES_URL,
                                                           NK_CHEAT_DB_HOST, &response));
    assert(response.refused &&
           strcmp(response.refused, "refused: the request was canceled") == 0);
    assert(!response.context && !response.read && !response.close && response.http_status == 0);
    package_http_cancel_destroy(cancel);
    printf("native sender takes the page's request: ok\n");
}
#endif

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
    test_panel_keeps_the_lists_apart(root);
    test_route_over_loopback(root);
#if defined(__linux__) && !defined(__ANDROID__)
    test_native_sender_takes_the_page_request();
#endif
    printf("test_cheat_db: all passed\n");
    return 0;
}
