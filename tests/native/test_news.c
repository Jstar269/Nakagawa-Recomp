/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "news.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REQUIRE(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "[NEWS_TEST] %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

#define NEWS_HEAD "{\"format\":\"nakagawa-news\",\"schema_version\":1,\"items\":["
#define NEWS_ITEM "{\"kind\":\"news\",\"date\":\"2024-02-29\",\"title\":\"Hello\",\"text\":\"Project news.\"}"
#define NEWS_FEED(item) NEWS_HEAD item "]}"
#define NEWS_PREFIX "{\"date\":\"2026-12-18\",\"title\":\"Hello\",\"text\":\"Project news.\""
#define NEWS_LINK(url) NEWS_FEED(NEWS_PREFIX ",\"link\":\"" url "\"}")
#define REPO_URL "https://github.com/Jstar269/nakagawa-recomp"
#define BODY_LIMIT (16u * 1024u)
#define REPEAT_10(s) s s s s s s s s s s
#define REPEAT_100(s) REPEAT_10(REPEAT_10(s))

static const char valid_feed[] = NEWS_FEED(NEWS_ITEM);
static const char empty_feed[] = NEWS_FEED("");

static void require_result(const char *name, NkNewsStatus actual, NkNewsStatus expected,
                           const char *error) {
    if (actual != expected) {
        fprintf(stderr, "[NEWS_TEST] %s expected %s, got %s (%s)\n", name,
                nk_news_status_name(expected), nk_news_status_name(actual), error);
        exit(1);
    }
}

static void reject(const char *name, const char *text, size_t size, NkNewsStatus wanted) {
    NkNewsFeed out;
    unsigned char before[sizeof(out)];
    char error[128] = "";

    memset(&out, 0xa5, sizeof(out));
    memcpy(before, &out, sizeof(out));
    require_result(name, nk_news_parse(text, size, &out, error, sizeof(error)), wanted, error);
    REQUIRE(error[0] != '\0');
    REQUIRE(memcmp(&out, before, sizeof(out)) == 0);
}

static void test_parse(void) {
    static const struct {
        const char *name;
        const char *text;
        NkNewsStatus status;
    } invalid[] = {
        {"wrong format", "{\"format\":\"news\",\"schema_version\":1,\"items\":[]}", NK_NEWS_INVALID},
        {"missing format", "{\"schema_version\":1,\"items\":[]}", NK_NEWS_INVALID},
        {"schema 0", "{\"format\":\"nakagawa-news\",\"schema_version\":0,\"items\":[]}", NK_NEWS_VERSION},
        {"schema 2", "{\"format\":\"nakagawa-news\",\"schema_version\":2,\"items\":[]}", NK_NEWS_VERSION},
        {"noninteger schema", "{\"format\":\"nakagawa-news\",\"schema_version\":1.5,\"items\":[]}", NK_NEWS_INVALID},
        {"missing schema", "{\"format\":\"nakagawa-news\",\"items\":[]}", NK_NEWS_INVALID},
        {"missing items", "{\"format\":\"nakagawa-news\",\"schema_version\":1}", NK_NEWS_INVALID},
        {"wrong items type", "{\"format\":\"nakagawa-news\",\"schema_version\":1,\"items\":{}}", NK_NEWS_INVALID},
        {"wrong item type", NEWS_FEED("null"), NK_NEWS_INVALID},
        {"wrong kind type", NEWS_FEED(NEWS_PREFIX ",\"kind\":true}"), NK_NEWS_INVALID},
        {"missing date", NEWS_FEED("{\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"missing title", NEWS_FEED("{\"date\":\"2026-12-18\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"missing text", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\"}"), NK_NEWS_INVALID},
        {"empty date", NEWS_FEED("{\"date\":\"\",\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"empty title", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"empty text", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"\"}"), NK_NEWS_INVALID},
        {"long title", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"" REPEAT_100("T") "\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"long text", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"" REPEAT_100("abc") "\"}"), NK_NEWS_INVALID},
        {"February 30", NEWS_FEED("{\"date\":\"2026-02-30\",\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"month 13", NEWS_FEED("{\"date\":\"2026-13-01\",\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"short date", NEWS_FEED("{\"date\":\"2026-1-1\",\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"nonleap February 29", NEWS_FEED("{\"date\":\"2026-02-29\",\"title\":\"T\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"bad UTF-8", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"\xc0\xaf\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"escaped control", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"Hello\\n\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"Unicode control", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"Hello\\u0085\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"escaped NUL", NEWS_FEED(NEWS_PREFIX ",\"link\":\"" REPO_URL "\\u0000later\"}"), NK_NEWS_INVALID},
        {"empty link", NEWS_LINK(""), NK_NEWS_INVALID},
        {"wrong link type", NEWS_FEED(NEWS_PREFIX ",\"link\":false}"), NK_NEWS_INVALID},
        {"wrong link host", NEWS_LINK("https://example.invalid/Jstar269/nakagawa-recomp"), NK_NEWS_INVALID},
        {"HTTP link", NEWS_LINK("http://github.com/Jstar269/nakagawa-recomp"), NK_NEWS_INVALID},
        {"link userinfo", NEWS_LINK("https://github.com@evil.example/Jstar269/nakagawa-recomp"), NK_NEWS_INVALID},
        {"link at sign", NEWS_LINK(REPO_URL "/@user"), NK_NEWS_INVALID},
        {"look-alike host", NEWS_LINK("https://github.com.evil.example/Jstar269/nakagawa-recomp"), NK_NEWS_INVALID},
        {"other repo", NEWS_LINK("https://github.com/Jstar269/nakagawa-recomp-extra"), NK_NEWS_INVALID},
        {"parent path", NEWS_LINK(REPO_URL "/../another-repo"), NK_NEWS_INVALID},
        {"encoded parent path", NEWS_LINK(REPO_URL "/.%2E/another-repo"), NK_NEWS_INVALID},
        {"link space", NEWS_LINK(REPO_URL "/release notes"), NK_NEWS_INVALID},
        {"link Unicode whitespace", NEWS_LINK(REPO_URL "/release\\u00a0notes"), NK_NEWS_INVALID},
        {"link backslash", NEWS_LINK(REPO_URL "/releases\\\\tag"), NK_NEWS_INVALID},
        {"long link", NEWS_LINK(REPO_URL "/" REPEAT_100("ab")), NK_NEWS_INVALID},
        {"deep JSON", NEWS_FEED(NEWS_PREFIX ",\"extra\":[[[[[[[[[[[[[[[[[[[[0]]]]]]]]]]]]]]]]]]]]}"), NK_NEWS_INVALID},
        {"duplicate key", NEWS_FEED(NEWS_PREFIX ",\"title\":\"Other\"}"), NK_NEWS_INVALID},
        {"bad sixth item", NEWS_FEED(NEWS_ITEM "," NEWS_ITEM "," NEWS_ITEM "," NEWS_ITEM "," NEWS_ITEM ",{}"), NK_NEWS_INVALID},
        /* #5061: a version past 64 bits is invalid, not a newer version. */
        {"schema overflow", "{\"format\":\"nakagawa-news\",\"schema_version\":99999999999999999999,\"items\":[]}", NK_NEWS_INVALID},
        {"schema negative overflow", "{\"format\":\"nakagawa-news\",\"schema_version\":-99999999999999999999,\"items\":[]}", NK_NEWS_INVALID},
        /* #5061: invisible format characters, escaped and as raw UTF-8. */
        {"escaped right-to-left override", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"Hello\\u202e\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"escaped left-to-right embedding", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"\\u202aS\"}"), NK_NEWS_INVALID},
        {"escaped isolate", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"S\\u2066\"}"), NK_NEWS_INVALID},
        {"escaped pop isolate", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"S\\u2069\"}"), NK_NEWS_INVALID},
        {"escaped zero-width space", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"He\\u200bllo\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"escaped byte-order mark", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"\\ufeffHello\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"raw right-to-left override", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"Hello\xe2\x80\xae\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"raw first isolate", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"\xe2\x81\xa8S\"}"), NK_NEWS_INVALID},
        {"raw zero-width space", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"He\xe2\x80\x8bllo\",\"text\":\"S\"}"), NK_NEWS_INVALID},
        {"raw byte-order mark", NEWS_FEED("{\"date\":\"2026-12-18\",\"title\":\"T\",\"text\":\"\xef\xbb\xbfS\"}"), NK_NEWS_INVALID},
    };
    char padded[BODY_LIMIT + 1u];
    char error[128] = "";
    NkNewsFeed out;
    const char mixed[] =
        "{\"format\":\"nakagawa-news\",\"schema_version\":1,\"extra\":{\"note\":null},\"items\":["
        "{\"kind\":\"other\"},"
        "{\"date\":\"2000-02-29\",\"title\":\"Caf\xc3\xa9\",\"text\":\"Literal <p> text\",\"extra\":true,"
        "\"link\":\"https://github.com/JSTAR269/NAKAGAWA-RECOMP/releases\"}]}";
    const char many[] = NEWS_FEED(
        NEWS_ITEM "," NEWS_ITEM "," NEWS_ITEM "," NEWS_ITEM ","
        "{\"date\":\"2026-12-18\",\"title\":\"Fifth\",\"text\":\"In file order.\"},"
        "{\"date\":\"2026-12-19\",\"title\":\"Sixth\",\"text\":\"Do not keep this.\"}");
    const char embedded_nul[] = NEWS_FEED(NEWS_PREFIX ",\"extra\":\"before\0after\"}");

    REQUIRE(nk_news_parse(valid_feed, sizeof(valid_feed) - 1u, &out, error, sizeof(error)) == NK_NEWS_OK);
    {
        /* The neighbours of the refused characters stay: a hyphen (U+2010), an en dash (U+2013)
           and superscript zero (U+2070), raw and escaped (#5061). */
        static const char neighbours[] = NEWS_FEED(
            "{\"date\":\"2026-12-18\",\"title\":\"A\xe2\x80\x90" "B\xe2\x80\x93" "C\",\"text\":\"x\xe2\x81\xb0 \\u2013 \\u2070\"}");
        NkNewsFeed kept;
        REQUIRE(nk_news_parse(neighbours, sizeof(neighbours) - 1u, &kept, error, sizeof(error)) ==
                NK_NEWS_OK);
        REQUIRE(kept.count == 1u);
    }
    REQUIRE(out.count == 1u && strcmp(out.items[0].date, "2024-02-29") == 0);
    REQUIRE(strcmp(out.items[0].title, "Hello") == 0);
    REQUIRE(strcmp(out.items[0].text, "Project news.") == 0 && out.items[0].link[0] == '\0');
    REQUIRE(nk_news_parse(empty_feed, sizeof(empty_feed) - 1u, &out, error, sizeof(error)) == NK_NEWS_OK);
    REQUIRE(out.count == 0u);
    REQUIRE(nk_news_parse(mixed, sizeof(mixed) - 1u, &out, error, sizeof(error)) == NK_NEWS_OK);
    REQUIRE(out.count == 1u && strcmp(out.items[0].title, "Caf\xc3\xa9") == 0);
    REQUIRE(strcmp(out.items[0].text, "Literal <p> text") == 0);
    REQUIRE(strcmp(out.items[0].link, "https://github.com/JSTAR269/NAKAGAWA-RECOMP/releases") == 0);
    REQUIRE(nk_news_link_allowed(REPO_URL));
    REQUIRE(!nk_news_link_allowed(REPO_URL "?tab=readme"));
    REQUIRE(nk_news_parse(many, sizeof(many) - 1u, &out, error, sizeof(error)) == NK_NEWS_OK);
    REQUIRE(out.count == 5u && strcmp(out.items[4].title, "Fifth") == 0);
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        reject(invalid[i].name, invalid[i].text, strlen(invalid[i].text), invalid[i].status);
    }
    reject("embedded NUL", embedded_nul, sizeof(embedded_nul) - 1u, NK_NEWS_INVALID);
    reject("truncated JSON", valid_feed, sizeof(valid_feed) - 2u, NK_NEWS_INVALID);
    memset(padded, ' ', sizeof(padded));
    memcpy(padded, valid_feed, sizeof(valid_feed) - 1u);
    REQUIRE(nk_news_parse(padded, BODY_LIMIT, &out, error, sizeof(error)) == NK_NEWS_OK);
    reject("16 KiB + 1 parse body", padded, sizeof(padded), NK_NEWS_TOO_LARGE);
    puts("[NEWS_TEST] parser: PASS");
}

static void test_shipped_feed(void) {
    char buffer[BODY_LIMIT + 1u];
    char error[128] = "";
    NkNewsFeed out;
    FILE *file = fopen("assets/news.json", "rb");
    size_t size;
    REQUIRE(file != NULL);
    size = fread(buffer, 1, sizeof(buffer), file);
    REQUIRE(!ferror(file));
    REQUIRE(fclose(file) == 0);
    require_result("assets/news.json", nk_news_parse(buffer, size, &out, error, sizeof(error)),
                   NK_NEWS_OK, error);
    puts("[NEWS_TEST] assets/news.json: PASS");
}

#ifdef _WIN32
typedef SOCKET TestSocket;
#define BAD_SOCKET INVALID_SOCKET
#define test_socket_close closesocket
#else
typedef int TestSocket;
#define BAD_SOCKET (-1)
#define test_socket_close close
#endif

/* The fixture maps the logical HTTPS endpoint to a literal loopback address.
 * It sends and receives HTTP on TCP, then supplies the same decoded response
 * fields as the production transport. It never resolves a name or follows a
 * Location header. */
typedef struct {
    PackageHttpOptions options;
    const char *headers;
    const char *body;
    size_t body_size;
    const char *final_url_override;
    unsigned char reply[BODY_LIMIT + 2048u];
    size_t reply_size;
    size_t body_pos;
    size_t body_end;
    size_t read_calls;
    size_t close_calls;
    char request[512];
    char final_url[512];
} Loopback;

static void set_receive_timeout(TestSocket sock) {
#ifdef _WIN32
    DWORD timeout = 2000u;
#else
    struct timeval timeout = {2, 0};
#endif
    REQUIRE(setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&timeout, sizeof(timeout)) == 0);
}

static void send_all(TestSocket sock, const char *bytes, size_t size) {
    while (size > 0u) {
        int sent = (int)send(sock, bytes, (int)size, 0);
        REQUIRE(sent > 0);
        bytes += sent;
        size -= (size_t)sent;
    }
}

static void exchange(Loopback *lb, const char *request) {
    TestSocket listener;
    TestSocket client;
    TestSocket server;
    struct sockaddr_in addr = {0};
    socklen_t addr_size = (socklen_t)sizeof(addr);
    size_t request_size = 0u;

    listener = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(listener != BAD_SOCKET);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    REQUIRE(bind(listener, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    REQUIRE(listen(listener, 1) == 0);
    REQUIRE(getsockname(listener, (struct sockaddr *)&addr, &addr_size) == 0);
    client = socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(client != BAD_SOCKET);
    REQUIRE(connect(client, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    server = accept(listener, NULL, NULL);
    REQUIRE(server != BAD_SOCKET);
    REQUIRE(test_socket_close(listener) == 0);
    set_receive_timeout(server);
    set_receive_timeout(client);

    send_all(client, request, strlen(request));
    while (!strstr(lb->request, "\r\n\r\n")) {
        int got;
        REQUIRE(request_size + 1u < sizeof(lb->request));
        got = (int)recv(server, lb->request + request_size,
                         (int)(sizeof(lb->request) - 1u - request_size), 0);
        REQUIRE(got > 0);
        request_size += (size_t)got;
        lb->request[request_size] = '\0';
    }
    if (lb->headers) send_all(server, lb->headers, strlen(lb->headers));
    if (lb->body_size) send_all(server, lb->body, lb->body_size);
    REQUIRE(test_socket_close(server) == 0);
    for (;;) {
        int got;
        REQUIRE(lb->reply_size + 1u < sizeof(lb->reply));
        got = (int)recv(client, (char *)lb->reply + lb->reply_size,
                         (int)(sizeof(lb->reply) - 1u - lb->reply_size), 0);
        REQUIRE(got >= 0);
        if (got == 0) break;
        lb->reply_size += (size_t)got;
    }
    lb->reply[lb->reply_size] = '\0';
    REQUIRE(test_socket_close(client) == 0);
}

static void decode_chunks(Loopback *lb) {
    char *begin = (char *)lb->reply + lb->body_pos;
    char *raw_end = (char *)lb->reply + lb->reply_size;
    char *cursor = begin;
    char *decoded_end = begin;
    for (;;) {
        char *line_end;
        unsigned long len = strtoul(cursor, &line_end, 16);
        REQUIRE(line_end > cursor && raw_end - line_end >= 4);
        REQUIRE(memcmp(line_end, "\r\n", 2u) == 0);
        cursor = line_end + 2;
        REQUIRE(len <= (size_t)(raw_end - cursor - 2));
        REQUIRE(memcmp(cursor + len, "\r\n", 2u) == 0);
        if (len == 0u) {
            REQUIRE(cursor + 2 == raw_end);
            break;
        }
        memmove(decoded_end, cursor, len);
        decoded_end += len;
        cursor += len + 2u;
    }
    lb->body_end = (size_t)(decoded_end - (char *)lb->reply);
}

static bool loopback_read(void *context, unsigned char *buffer, size_t capacity, size_t *got) {
    Loopback *lb = context;
    size_t remaining = lb->body_end - lb->body_pos;
    lb->read_calls++;
    *got = remaining < capacity ? remaining : capacity;
    memcpy(buffer, lb->reply + lb->body_pos, *got);
    lb->body_pos += *got;
    return true;
}

static void loopback_close(void *context) {
    Loopback *lb = context;
    lb->close_calls++;
}

static bool loopback_open(void *context, const char *url, const char *allowed_hosts,
                          PackageHttpResponse *response) {
    static const char host[] = "raw.githubusercontent.com";
    static const char url_prefix[] = "https://raw.githubusercontent.com";
    static const char location_header[] = "\r\nLocation: ";
    static const char length_header[] = "\r\nContent-Length: ";
    Loopback *lb = context;
    char request[512];
    const char *wire = (const char *)lb->reply;
    const char *end;
    const char *location;
    const char *length;
    int n;

    REQUIRE(strcmp(allowed_hosts, host) == 0);
    REQUIRE(strncmp(url, url_prefix, sizeof(url_prefix) - 1u) == 0);
    REQUIRE(url[sizeof(url_prefix) - 1u] == '/');
    n = snprintf(request, sizeof(request),
                 "GET %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\nConnection: close\r\n\r\n",
                 url + sizeof(url_prefix) - 1u, host, lb->options.user_agent);
    REQUIRE(n > 0 && (size_t)n < sizeof(request));
    exchange(lb, request);
    if (lb->reply_size == 0u) return false;

    REQUIRE(strncmp(wire, "HTTP/1.1 ", 9u) == 0);
    end = strstr(wire, "\r\n\r\n");
    REQUIRE(end != NULL);
    location = strstr(wire, location_header);
    length = strstr(wire, length_header);
    lb->body_pos = (size_t)(end + 4 - wire);
    lb->body_end = lb->reply_size;
    if (strstr(wire, "\r\nTransfer-Encoding: chunked\r\n")) decode_chunks(lb);
    if (lb->final_url_override) {
        response->final_url = lb->final_url_override;
    } else if (location && location < end) {
        const char *value = location + sizeof(location_header) - 1u;
        size_t size = strcspn(value, "\r\n");
        REQUIRE(size < sizeof(lb->final_url));
        memcpy(lb->final_url, value, size);
        lb->final_url[size] = '\0';
        response->final_url = lb->final_url;
    } else {
        response->final_url = url;
    }
    response->http_status = atoi(wire + 9);
    response->has_content_length = length && length < end;
    response->content_length =
        response->has_content_length ? strtoull(length + sizeof(length_header) - 1u, NULL, 10) : 0u;
    response->context = lb;
    response->read = loopback_read;
    response->close = loopback_close;
    return true;
}

static void check_route(const char *name, Loopback *lb, NkNewsStatus expected) {
    const char request[] =
        "GET /Jstar269/nakagawa-recomp/main/assets/news.json HTTP/1.1\r\n"
        "Host: raw.githubusercontent.com\r\n"
        "User-Agent: NakagawaRecomp/News\r\n"
        "Connection: close\r\n\r\n";
    NkNewsFeed out;
    unsigned char before[sizeof(out)];
    char error[128] = "";

    memset(&out, 0xa5, sizeof(out));
    memcpy(before, &out, sizeof(out));
    lb->options.user_agent = NK_NEWS_USER_AGENT;
    require_result(name, nk_news_fetch(loopback_open, lb, &out, error, sizeof(error)), expected, error);
    REQUIRE(strcmp(lb->request, request) == 0);
    REQUIRE(lb->close_calls == (lb->headers ? 1u : 0u));
    if (expected == NK_NEWS_OK) {
        REQUIRE(out.count == 1u && strcmp(out.items[0].title, "Hello") == 0);
    } else {
        REQUIRE(error[0] != '\0');
        REQUIRE(memcmp(&out, before, sizeof(out)) == 0);
    }
}

static void test_route_over_loopback(void) {
    static const char other_url[] = "https://outside.example/news.json";
    char ok_headers[128];
    char oversized_headers[128];
    char early_headers[128];
    char chunked[BODY_LIMIT + 128u];
    const size_t padding = BODY_LIMIT + 32u - (sizeof(valid_feed) - 1u);
    size_t chunked_size;
    Loopback lb;
    int n;
#ifdef _WIN32
    WSADATA wsa;
    REQUIRE(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
#endif

    n = snprintf(ok_headers, sizeof(ok_headers),
                 "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(valid_feed) - 1u);
    REQUIRE(n > 0 && (size_t)n < sizeof(ok_headers));
    n = snprintf(oversized_headers, sizeof(oversized_headers),
                 "HTTP/1.1 200 OK\r\nContent-Length: %u\r\n\r\n", BODY_LIMIT + 1u);
    REQUIRE(n > 0 && (size_t)n < sizeof(oversized_headers));
    n = snprintf(early_headers, sizeof(early_headers),
                 "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\n\r\n", sizeof(valid_feed));
    REQUIRE(n > 0 && (size_t)n < sizeof(early_headers));

    lb = (Loopback){.headers = ok_headers, .body = valid_feed, .body_size = sizeof(valid_feed) - 1u};
    check_route("200 OK", &lb, NK_NEWS_OK);
    REQUIRE(lb.read_calls > 0u);
    lb = (Loopback){.headers = "HTTP/1.1 302 Found\r\nLocation: https://outside.example/news.json\r\n\r\n"};
    check_route("redirect to another host", &lb, NK_NEWS_REDIRECT_REFUSED);
    REQUIRE(lb.read_calls == 0u);
    lb = (Loopback){.headers = "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\n\r\n"};
    check_route("HTTP 404", &lb, NK_NEWS_HTTP_STATUS);
    REQUIRE(lb.read_calls == 0u);
    lb = (Loopback){.headers = "HTTP/1.1 500 Server Error\r\nContent-Length: 0\r\n\r\n"};
    check_route("HTTP 500", &lb, NK_NEWS_HTTP_STATUS);
    REQUIRE(lb.read_calls == 0u);
    lb = (Loopback){.headers = oversized_headers};
    check_route("declared 16 KiB + 1", &lb, NK_NEWS_TOO_LARGE);
    REQUIRE(lb.read_calls == 0u);

    /* Valid JSON plus padding, across two HTTP chunks. Its decoded body is
     * over the cap and has no Content-Length header. Leave enough bytes to
     * detect reading on after the cap, even if parsing also enforces it. */
    n = snprintf(chunked, sizeof(chunked), "%zx\r\n%s\r\n%zx\r\n",
                 sizeof(valid_feed) - 1u, valid_feed, padding);
    REQUIRE(n > 0 && (size_t)n < sizeof(chunked));
    chunked_size = (size_t)n;
    REQUIRE(chunked_size + padding + 7u < sizeof(chunked));
    memset(chunked + chunked_size, ' ', padding);
    chunked_size += padding;
    memcpy(chunked + chunked_size, "\r\n0\r\n\r\n", 7u);
    chunked_size += 7u;
    lb = (Loopback){.headers = "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n",
                    .body = chunked, .body_size = chunked_size};
    check_route("oversized chunked body", &lb, NK_NEWS_TOO_LARGE);
    REQUIRE(lb.read_calls > 0u);
    REQUIRE(lb.body_end - lb.body_pos >= 31u);
    lb = (Loopback){.headers = early_headers, .body = valid_feed, .body_size = sizeof(valid_feed) - 1u};
    check_route("body stops early", &lb, NK_NEWS_TRUNCATED);
    REQUIRE(lb.read_calls > 0u);
    lb = (Loopback){0};
    check_route("no answer", &lb, NK_NEWS_NOT_REACHED);
    lb = (Loopback){.headers = ok_headers, .body = valid_feed, .body_size = sizeof(valid_feed) - 1u,
                    .final_url_override = other_url};
    check_route("wrong final_url on HTTP 200", &lb, NK_NEWS_REDIRECT_REFUSED);
    REQUIRE(lb.read_calls == 0u);
#ifdef _WIN32
    REQUIRE(WSACleanup() == 0);
#endif
    puts("[NEWS_TEST] route_over_loopback: PASS");
}

int main(void) {
    test_parse();
    test_shipped_feed();
    test_route_over_loopback();
    puts("[NEWS_TEST] PASS");
    return 0;
}
