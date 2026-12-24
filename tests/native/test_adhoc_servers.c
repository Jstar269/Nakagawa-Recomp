/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Unit tests for the Online play server list (src/player/adhoc_servers.c, #1139). Every download
 * goes to an in-memory fake transport written from the list's public form (PPSSPP's
 * assets/adhoc-servers.json); the route test talks to a server of its own on the loopback address
 * (127.0.0.1, a port the system picks). No test here touches the internet (AGENTS.md section 5). */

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

#include "adhoc_servers.h"
#include "native_test_isolation.h"
#include "nk_platform.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_failures;
#define CHECK(cond, ...)                                                  \
    do {                                                                  \
        if (!(cond)) {                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);          \
            fprintf(stderr, __VA_ARGS__);                                 \
            fputc('\n', stderr);                                          \
            g_failures++;                                                 \
        }                                                                 \
    } while (0)

typedef struct {
    const char *body;
    size_t size;
    bool reachable;
    const char *refused;     /* with reachable false: why nothing was sent, or NULL */
    int http_status;         /* with reachable false: the HTTP error the host answered with, or 0 */
    const char *failure;     /* with reachable false: the client's own reason, or NULL */
    bool has_content_length;
    uint64_t declared_length;
    bool fail_read;
    const char *final_url;   /* NULL: the request URL */
    size_t chunk;            /* bytes per read; 0 = as many as asked */
} FakeAnswer;

typedef struct {
    FakeAnswer answer;
    int opens;
    int closes;
    char url[256];
    char hosts[256];
    size_t offset;
} FakeNet;

static bool fake_read(void *context, unsigned char *buffer, size_t capacity, size_t *got) {
    FakeNet *net = (FakeNet *)context;
    if (net->answer.fail_read) return false;
    size_t left = net->answer.size - net->offset;
    size_t count = left < capacity ? left : capacity;
    if (net->answer.chunk && count > net->answer.chunk) count = net->answer.chunk;
    if (count) memcpy(buffer, net->answer.body + net->offset, count);
    net->offset += count;
    *got = count;
    return true;
}

static void fake_close(void *context) { ((FakeNet *)context)->closes++; }

static bool fake_open(void *context, const char *url, const char *allowed_hosts,
                      PackageHttpResponse *response) {
    FakeNet *net = (FakeNet *)context;
    net->opens++;
    snprintf(net->url, sizeof(net->url), "%s", url);
    snprintf(net->hosts, sizeof(net->hosts), "%s", allowed_hosts);
    if (!net->answer.reachable) {
        response->refused = net->answer.refused;
        response->http_status = net->answer.http_status;
        response->failure = net->answer.failure;
        return false;
    }
    net->offset = 0u;
    response->final_url = net->answer.final_url ? net->answer.final_url : url;
    response->has_content_length = net->answer.has_content_length;
    response->content_length = net->answer.declared_length;
    response->context = net;
    response->read = fake_read;
    response->close = fake_close;
    return true;
}

typedef struct {
    char lines[96][256];
    size_t count;
} LogSink;

static void sink(void *context, const char *line) {
    LogSink *log = (LogSink *)context;
    if (log->count < sizeof(log->lines) / sizeof(log->lines[0]))
        snprintf(log->lines[log->count++], sizeof(log->lines[0]), "%s", line);
}

static bool logged(const LogSink *log, const char *needle) {
    for (size_t i = 0; i < log->count; i++)
        if (strstr(log->lines[i], needle)) return true;
    return false;
}

static const char k_two[] =
    "{\"servers\":[{\"name\":\"Socom Adhoc Server\",\"host\":\"socom.cc\",\"discord\":\"https://x.invalid/a\","
    "\"web\":\"https://x.invalid/w\",\"location\":\"France\",\"location-emoji\":\"\\ud83c\\uddeb\\ud83c\\uddf7\","
    "\"description\":\"d\",\"data_mode\":\"AemuPostoffice\",\"status_xml\":\"https://x.invalid/s.xml\","
    "\"icon\":\"/favicon.ico\"},"
    "{\"name\":\"S\\u00e3o\",\"host\":\"185.183.157.234\",\"location\":\"Germany\",\"data_mode\":\"AemuPostoffice\"}]}";

static FakeNet net_with(const char *body, size_t size) {
    FakeNet net;
    memset(&net, 0, sizeof(net));
    net.answer.body = body;
    net.answer.size = size;
    net.answer.reachable = true;
    return net;
}

static void test_fetch_waits_for_online_play(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    FakeNet net = net_with(k_two, sizeof(k_two) - 1u);
    CHECK(nk_adhoc_list_fetch(fake_open, &net, false, &list, sink, &log) == NK_ADHOC_LIST_OFF &&
              net.opens == 0 && list.count == 0u,
          "with Online play off nothing is fetched (opens=%d)", net.opens);
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) == NK_ADHOC_LIST_OK &&
              net.opens == 1 && net.closes == 1,
          "with Online play on the list is fetched once and closed");
    CHECK(strcmp(net.url, "https://metadata.ppsspp.org/adhoc-servers.json") == 0 &&
              strcmp(net.hosts, "metadata.ppsspp.org") == 0,
          "the one URL is PPSSPP's list over HTTPS, and only its host is allowed (%s, %s)", net.url,
          net.hosts);
    CHECK(list.count == 2u && strcmp(list.entries[0].host, "socom.cc") == 0 &&
              strcmp(list.entries[0].name, "Socom Adhoc Server") == 0 &&
              strcmp(list.entries[0].location, "France") == 0 &&
              strcmp(list.entries[1].host, "185.183.157.234") == 0 &&
              strcmp(list.entries[1].name, "S\xc3\xa3o") == 0,
          "both entries are read with their name, host and place");
}

/* #4954: the card and the picker name the list's host only where there is a transport: one given,
   else the native one, as the fetch picks it. */
static void test_downloadable_needs_a_transport(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    const bool native = package_builder_native_transport() != NULL;
    CHECK(nk_adhoc_list_has_transport(fake_open, NULL), "a transport given can download the list");
    CHECK(nk_adhoc_list_has_transport(NULL, fake_open), "so can the native one");
    CHECK(!nk_adhoc_list_has_transport(NULL, NULL), "with neither, nothing can");
    CHECK(nk_adhoc_list_downloadable(fake_open), "the player passes on a transport given");
    CHECK(nk_adhoc_list_downloadable(NULL) == native, "and else asks its own (%d)", native);
    if (!native) {
        CHECK(nk_adhoc_list_fetch(NULL, NULL, true, &list, sink, &log) ==
                      NK_ADHOC_LIST_UNSUPPORTED && list.count == 0u,
              "a build without a transport, the one that says so on the card, fetches nothing");
    }
}

static void test_fetch_refusals(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    FakeNet net = net_with(k_two, sizeof(k_two) - 1u);
    net.answer.reachable = false;
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) == NK_ADHOC_LIST_UNREACHABLE &&
              logged(&log, "the request to " NK_ADHOC_LIST_HOST " failed"),
          "an unreachable list host is a named state");
    {
        /* #5446: a transport with no libcurl to use sends nothing, so the picker says what is wrong
           on this device and never blames the list's host. #5451: every other failure has one
           sentence that is true for each, and the log line says which it was. */
        static const char kNotDownloaded[] =
            "Live list unavailable: the list couldn't be downloaded.";
        static const struct {
            const char *refused;
            int http_status;
            const char *failure;
            NkAdhocListStatus status;
            const char *said;
            const char *line; /* the end of the one log line */
        } cases[] = {
            {PACKAGE_HTTP_REFUSED_NO_CLIENT, 0, NULL, NK_ADHOC_LIST_NO_CLIENT,
             "Live list unavailable: Nakagawa couldn't load this device's libcurl. Install it from "
             "your system's packages, then restart Nakagawa.",
             "nothing was sent: " PACKAGE_HTTP_REFUSED_NO_CLIENT},
            {PACKAGE_HTTP_REFUSED_LOCAL_CURL, 0, NULL, NK_ADHOC_LIST_LOCAL_CURL,
             "Live list unavailable: a libcurl file is beside the Nakagawa executable. Remove it, "
             "then restart Nakagawa.",
             "nothing was sent: " PACKAGE_HTTP_REFUSED_LOCAL_CURL},
            {"refused: another reason", 0, NULL, NK_ADHOC_LIST_UNREACHABLE, kNotDownloaded,
             "nothing was sent: refused: another reason"},
            {NULL, 404, NULL, NK_ADHOC_LIST_UNREACHABLE, kNotDownloaded,
             ": " NK_ADHOC_LIST_HOST " answered HTTP 404"},
            {NULL, 500, NULL, NK_ADHOC_LIST_UNREACHABLE, kNotDownloaded,
             ": " NK_ADHOC_LIST_HOST " answered HTTP 500"},
            {NULL, 0, "SSL certificate problem: certificate has expired", NK_ADHOC_LIST_UNREACHABLE,
             kNotDownloaded,
             ": the request to " NK_ADHOC_LIST_HOST
             " failed: SSL certificate problem: certificate has expired"},
            {NULL, 0, NULL, NK_ADHOC_LIST_UNREACHABLE, kNotDownloaded,
             ": the request to " NK_ADHOC_LIST_HOST " failed"},
        };
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            LogSink said = {0};
            size_t line_len, end_len = strlen(cases[i].line);
            net = net_with(k_two, sizeof(k_two) - 1u);
            net.answer.reachable = false;
            net.answer.refused = cases[i].refused;
            net.answer.http_status = cases[i].http_status;
            net.answer.failure = cases[i].failure;
            memset(&list, 0x5a, sizeof(list)); /* a refusal must clear it */
            const NkAdhocListStatus got =
                nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &said);
            const char *text = nk_adhoc_list_status_text(got);
            CHECK(got == cases[i].status && list.count == 0u && net.closes == 0,
                  "refusal %zu: status %d (wanted %d), %zu servers kept", i, (int)got,
                  (int)cases[i].status, list.count);
            CHECK(strcmp(text, cases[i].said) == 0, "refusal %zu: the picker says \"%s\"", i, text);
            CHECK(strlen(text) < 160u, "refusal %zu: the sentence fits the player's buffer", i);
            line_len = strlen(said.lines[0]);
            CHECK(said.count == 1u && line_len > end_len &&
                      strcmp(said.lines[0] + line_len - end_len, cases[i].line) == 0,
                  "refusal %zu: the log says what happened: \"%s\" (wanted \"...%s\")", i,
                  said.lines[0], cases[i].line);
        }
    }
    net = net_with(k_two, sizeof(k_two) - 1u);
    net.answer.final_url = "https://evil.invalid/adhoc-servers.json";
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) ==
                  NK_ADHOC_LIST_REDIRECT_REFUSED && net.closes == 1 && list.count == 0u,
          "an answer from another host is refused");
    net = net_with(k_two, sizeof(k_two) - 1u);
    net.answer.final_url = "http://metadata.ppsspp.org/adhoc-servers.json";
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) ==
              NK_ADHOC_LIST_REDIRECT_REFUSED,
          "an answer over plain HTTP is refused");
    net = net_with(k_two, sizeof(k_two) - 1u);
    net.answer.has_content_length = true;
    net.answer.declared_length = NK_ADHOC_LIST_MAX_BYTES + 1u;
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) == NK_ADHOC_LIST_TOO_LARGE,
          "a list announced over 64 KiB is refused before reading");
    char *big = (char *)malloc(NK_ADHOC_LIST_MAX_BYTES + 100u);
    if (big) {
        memset(big, ' ', NK_ADHOC_LIST_MAX_BYTES + 100u);
        net = net_with(big, NK_ADHOC_LIST_MAX_BYTES + 100u);
        net.answer.chunk = 1000u;
        CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) ==
                      NK_ADHOC_LIST_TOO_LARGE && net.closes == 1,
              "a list that grows past 64 KiB without a length is refused while reading");
        free(big);
    }
    net = net_with(k_two, sizeof(k_two) - 1u);
    net.answer.fail_read = true;
    CHECK(nk_adhoc_list_fetch(fake_open, &net, true, &list, sink, &log) == NK_ADHOC_LIST_UNREACHABLE,
          "a failed read is a named state");
    for (int s = NK_ADHOC_LIST_OK; s <= NK_ADHOC_LIST_NO_MEMORY; s++) {
        const char *text = nk_adhoc_list_status_text((NkAdhocListStatus)s);
        CHECK(text && text[0], "status %d has a sentence", s);
    }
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
   player sends for the list, nothing else) and follows redirects by the player's own rule,
   package_http_open_following (the rule its WinHTTP transport keeps, #4776): within the allowed
   host only, and a redirect to another host comes back unfollowed, naming that host, for the code
   under test to refuse. The server is pumped from the client's own reads, so no thread, sleep or
   fixed port is needed. The Content-Type header is sent as a real server sends it, and nothing
   passes it on: the player's transport does not read it either, so the bytes decide. */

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
    char requests[6][512];           /* the request text the server read, per connection */
    char location[512];              /* the last answer's Location header */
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
   (package_http_open_following) over lb_get_once, with the client name nk_adhoc_list_fetch gives
   the native transport (NK_ADHOC_LIST_USER_AGENT). A host that does not answer, or any status but
   200 or a redirect, is a failed request. */
static bool lb_open(void *context, const char *url, const char *allowed_hosts,
                    PackageHttpResponse *response) {
    const PackageHttpOptions options = {NK_ADHOC_LIST_USER_AGENT, NULL};
    return package_http_open_following(lb_get_once, context, &options, url, allowed_hosts,
                                       response);
}

/* The route the server list takes, end to end on loopback (#4757): with Online play on the player
   asks PPSSPP's list host for one file, over a real TCP connection to a server this test runs on
   127.0.0.1 (the player's own transport is HTTPS-only with no host override, so lb_open above stands
   in for it), reads it as untrusted input and keeps the relay servers. With it off nothing connects.
   The fixture is written for the test in the shape of the real list: pretty-printed with Windows
   line endings, extra fields the player never reads (icon, web page, status page), lobby-only and
   hidden entries that must be skipped, and a body of about 60 KiB, just under the cap, that arrives
   over many reads. The Content-Type is sent as the real host sends it, and a label that does not
   match the bytes changes nothing: the player's transport does not read the header, so the bytes
   decide (a page labelled application/json is refused, a list labelled text/html is read). A
   redirect within the list's host is followed; one to another host is not. Each
   failure leaves no server in the result and a named status, and the picker's status line then
   says the status's sentence (nk_adhoc_list_status_text: player_online_play_list_poll shows it as
   it is, over the copy shipped with Nakagawa, which the picker loads after any failure, by design).
   The consent the download waits for is the player's (test_next_ui_online_play_list_entry_needs_its_card
   in test_player_ui.py); here Online play off is shown to connect to nothing. */
#define ROUTE_LIST_ENTRIES 40u

static size_t route_list_text(char *out, size_t capacity, size_t *relay_count) {
    char blurb[1201];
    size_t used = (size_t)snprintf(out, capacity, "{\r\n  \"servers\": [\r\n");
    /* What a relay says about itself: long enough that 40 of them nearly fill the cap. */
    for (size_t i = 0u; i < sizeof(blurb) - 1u; i++) blurb[i] = (char)("abcdefghi jklmnop qrstuvwxyz "[i % 29u]);
    blurb[sizeof(blurb) - 1u] = '\0';
    *relay_count = 0u;
    for (size_t i = 0u; i < ROUTE_LIST_ENTRIES; i++) {
        const bool lobby_only = i % 10u == 9u;
        const bool hidden = i % 10u == 4u;
        int n = snprintf(out + used, capacity - used,
                         "    {\r\n"
                         "      \"name\": \"Test Relay %02u\",\r\n"
                         "      \"host\": \"relay-%02u.example.org\",\r\n"
                         "      \"location\": \"Testland\",\r\n"
                         "      \"location-emoji\": \"\\ud83c\\uddeb\\ud83c\\uddf7\",\r\n"
                         "      \"description\": \"%.1200s\",\r\n"
                         "      \"data_mode\": \"%s\",\r\n"
                         "      \"hidden\": %s,\r\n"
                         "      \"web\": \"https://www.example.org/relay-%02u\",\r\n"
                         "      \"status_xml\": \"https://www.example.org/status-%02u.xml\",\r\n"
                         "      \"icon\": \"/icons/relay-%02u.png\"\r\n"
                         "    }%s\r\n",
                         (unsigned)i, (unsigned)i,
                         blurb,
                         lobby_only ? "P2P" : "AemuPostoffice", hidden ? "true" : "false",
                         (unsigned)i, (unsigned)i, (unsigned)i,
                         i + 1u < ROUTE_LIST_ENTRIES ? "," : "");
        used += (size_t)n;
        if (!lobby_only && !hidden) (*relay_count)++;
    }
    used += (size_t)snprintf(out + used, capacity - used, "  ]\r\n}\r\n");
    return used;
}

static void test_route_over_loopback(void) {
    static char list_text[NK_ADHOC_LIST_MAX_BYTES + 1u];
    static char too_big[NK_ADHOC_LIST_MAX_BYTES + 4096u];
    static const char kExpectedRequest[] =
        "GET /adhoc-servers.json HTTP/1.1\r\nHost: " NK_ADHOC_LIST_HOST
        "\r\nUser-Agent: " NK_ADHOC_LIST_USER_AGENT "\r\nConnection: close\r\n\r\n";
    static const unsigned char kHtml[] = "<html><body>Service unavailable</body></html>";
    size_t relays = 0u;
    const size_t size = route_list_text(list_text, sizeof(list_text), &relays);
    NkAdhocServerList list;
    LogSink log = {0};
    LbServer srv;
    const LbReply good[1] = {{200, NULL, "application/json", (const unsigned char *)list_text, size, -1}};

    CHECK(size > 50000u && size < NK_ADHOC_LIST_MAX_BYTES,
          "the fixture is a list just under the cap (%lu bytes)", (unsigned long)size);

    /* Online play off: the server is up and nothing reaches it. */
    lb_start(&srv, good, 1u);
    CHECK(nk_adhoc_list_fetch(lb_open, &srv, false, &list, sink, &log) == NK_ADHOC_LIST_OFF &&
              srv.served == 0u && list.count == 0u,
          "with Online play off nothing connects (%lu connections)", (unsigned long)srv.served);
    lb_finish(&srv);

    /* On: one request naming the list's host, the one path and the player's client name, then the
       relay entries in order. */
    lb_start(&srv, good, 1u);
    CHECK(nk_adhoc_list_fetch(lb_open, &srv, true, &list, sink, &log) == NK_ADHOC_LIST_OK,
          "the list over a real connection is read");
    CHECK(srv.served == 1u && strcmp(srv.requests[0], kExpectedRequest) == 0,
          "the request names the host, the one path and the client name and nothing else: %s",
          srv.requests[0]);
    CHECK(list.count == relays && list.dropped == ROUTE_LIST_ENTRIES - relays &&
              strcmp(list.entries[0].host, "relay-00.example.org") == 0 &&
              strcmp(list.entries[0].name, "Test Relay 00") == 0 &&
              strcmp(list.entries[0].location, "Testland") == 0 &&
              strcmp(list.entries[relays - 1u].host, "relay-38.example.org") == 0,
          "the relay entries are kept in order, the lobby-only and hidden ones skipped "
          "(%lu kept, %lu dropped)", (unsigned long)list.count, (unsigned long)list.dropped);
    CHECK(srv.responses_closed == 1, "the answer is closed");
    lb_finish(&srv);

    /* The same list labelled as a web page is read all the same: the bytes are what is checked. */
    {
        const LbReply as_page[1] = {{200, NULL, "text/html", (const unsigned char *)list_text, size, -1}};
        lb_start(&srv, as_page, 1u);
        CHECK(nk_adhoc_list_fetch(lb_open, &srv, true, &list, sink, &log) == NK_ADHOC_LIST_OK &&
                  srv.served == 1u && list.count == relays,
              "a list labelled text/html is read (%lu servers kept)", (unsigned long)list.count);
        lb_finish(&srv);
    }

    /* A redirect within the list's host is followed: the second request is the same but for the
       path, and the list comes from there. */
    {
        static const char kMoved[] = "https://" NK_ADHOC_LIST_HOST "/mirror/adhoc-servers.json";
        static const char kExpectedSecond[] =
            "GET /mirror/adhoc-servers.json HTTP/1.1\r\nHost: " NK_ADHOC_LIST_HOST
            "\r\nUser-Agent: " NK_ADHOC_LIST_USER_AGENT "\r\nConnection: close\r\n\r\n";
        const LbReply moved[2] = {
            {302, kMoved, "text/plain", NULL, 0u, -1},
            {200, NULL, "application/json", (const unsigned char *)list_text, size, -1}};
        lb_start(&srv, moved, 2u);
        CHECK(nk_adhoc_list_fetch(lb_open, &srv, true, &list, sink, &log) == NK_ADHOC_LIST_OK &&
                  list.count == relays,
              "a redirect within the host is followed and the list read (%lu servers kept)",
              (unsigned long)list.count);
        CHECK(srv.served == 2u && strcmp(srv.requests[0], kExpectedRequest) == 0 &&
                  strcmp(srv.requests[1], kExpectedSecond) == 0,
              "the redirect is followed with the same request to the new path: %s", srv.requests[1]);
        CHECK(srv.responses_closed == 2, "both answers are closed (%d)", srv.responses_closed);
        lb_finish(&srv);
    }

    /* Each failure keeps nothing from the answer, names what went wrong, and gives the picker the
       sentence it shows. */
    {
        static const char kElsewhere[] = "https://relays.evil.example/adhoc-servers.json";
        static const char kNotDownloaded[] =
            "Live list unavailable: the list couldn't be downloaded.";
        static const char kUnreadable[] = "Live list refused: it can't be read.";
        static const char kTooLarge[] = "Live list refused: the list is too large.";
        static const char kElsewhereSaid[] = "Live list refused: it was sent from another host.";
        const LbReply cut[1] = {{200, NULL, "application/json", (const unsigned char *)list_text,
                                 size / 2u, (long)size}};
        const LbReply page_as_list[1] = {{200, NULL, "application/json", kHtml, sizeof(kHtml) - 1u, -1}};
        const LbReply over_declared[1] = {
            {200, NULL, "application/json", NULL, 0u, (long)NK_ADHOC_LIST_MAX_BYTES + 1L}};
        const LbReply over_streamed[1] = {
            {200, NULL, "application/json", (const unsigned char *)too_big, sizeof(too_big), -2}};
        const LbReply elsewhere[2] = {
            {302, kElsewhere, "text/plain", NULL, 0u, -1},
            {200, NULL, "application/json", (const unsigned char *)list_text, size, -1}};
        const LbReply gone[1] = {{404, NULL, "text/html", kHtml, sizeof(kHtml) - 1u, -1}};
        struct {
            const char *name;
            const LbReply *replies;
            size_t count;
            bool listening;
            NkAdhocListStatus status;
            size_t requests;
            const char *said;
        } cases[] = {
            {"host unreachable", good, 1u, false, NK_ADHOC_LIST_UNREACHABLE, 0u, kNotDownloaded},
            {"answer cut short", cut, 1u, true, NK_ADHOC_LIST_MALFORMED, 1u, kUnreadable},
            {"a page labelled as a list", page_as_list, 1u, true, NK_ADHOC_LIST_MALFORMED, 1u,
             kUnreadable},
            {"announced over the cap", over_declared, 1u, true, NK_ADHOC_LIST_TOO_LARGE, 1u, kTooLarge},
            {"grows over the cap", over_streamed, 1u, true, NK_ADHOC_LIST_TOO_LARGE, 1u, kTooLarge},
            /* Not followed: as the player's own transport does, the redirect comes back naming the
               other host, which the list refuses, and no request goes there. */
            {"redirect to another host", elsewhere, 2u, true, NK_ADHOC_LIST_REDIRECT_REFUSED, 1u,
             kElsewhereSaid},
            {"no such file", gone, 1u, true, NK_ADHOC_LIST_UNREACHABLE, 1u, kNotDownloaded},
        };
        memset(too_big, ' ', sizeof(too_big));
        for (size_t i = 0u; i < sizeof(cases) / sizeof(cases[0]); i++) {
            NkAdhocListStatus status;
            memset(&list, 0x5a, sizeof(list)); /* a result a failure must clear, not keep */
            lb_start(&srv, cases[i].replies, cases[i].count);
            if (!cases[i].listening) lb_stop_listening(&srv);
            status = nk_adhoc_list_fetch(lb_open, &srv, true, &list, sink, &log);
            CHECK(status == cases[i].status && srv.served == cases[i].requests &&
                      list.count == 0u,
                  "%s: status %d (wanted %d), %lu requests (wanted %lu), %lu servers kept",
                  cases[i].name, (int)status, (int)cases[i].status, (unsigned long)srv.served,
                  (unsigned long)cases[i].requests, (unsigned long)list.count);
            CHECK(strcmp(nk_adhoc_list_status_text(status), cases[i].said) == 0,
                  "%s: the picker says \"%s\"", cases[i].name, nk_adhoc_list_status_text(status));
            if (cases[i].listening) {
                CHECK(strcmp(srv.requests[0], kExpectedRequest) == 0,
                      "%s: the request is the same one", cases[i].name);
                CHECK(srv.responses_closed == 1, "%s: the one answer opened is closed (%d)",
                      cases[i].name, srv.responses_closed);
                CHECK(srv.requests[1][0] == '\0', "%s: no second request was sent: %s",
                      cases[i].name, srv.requests[1]);
            }
            lb_finish(&srv);
        }
        /* The last answer was the 404: the log has its status (#5451). */
        CHECK(log.count > 0u && strstr(log.lines[log.count - 1u], "answered HTTP 404") != NULL,
              "the log gives the HTTP status: %s", log.count ? log.lines[log.count - 1u] : "");
    }
}

static void test_hostile_entries(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    static const char text[] =
        "{\"servers\":["
        "{\"host\":\"good.example\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"bad host\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"a.example\",\"name\":\"tab\\there\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"b.example\",\"name\":\"evil\\u202egnp.exe\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"c.example\",\"hidden\":true,\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"d.example\",\"data_mode\":\"P2P\"},"
        "{\"host\":\"e.example\"},"
        "{\"host\":\"good.example\",\"data_mode\":\"AemuPostoffice\"},"
        "\"not an object\","
        "{\"host\":7,\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"f.example\",\"name\":\"0123456789012345678901234567890123456789012345678901234567890123456789\","
        "\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"g.example\",\"location\":[1],\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"h.example\",\"name\":\"ok \\u0085 c1\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"1.2.3\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"i.example:27312\",\"data_mode\":\"AemuPostoffice\"},"
        "{\"host\":\"j.example\",\"hidden\":\"yes\",\"data_mode\":\"AemuPostoffice\"}"
        "]}";
    CHECK(nk_adhoc_list_parse(text, sizeof(text) - 1u, &list, sink, &log) == NK_ADHOC_LIST_OK &&
              list.count == 1u && strcmp(list.entries[0].host, "good.example") == 0 &&
              strcmp(list.entries[0].name, "good.example") == 0 && list.dropped == 15u,
          "only the one clean relay entry is kept (count=%zu dropped=%zu)", list.count, list.dropped);
    CHECK(logged(&log, "entry 1 dropped: it has no valid host name") &&
              logged(&log, "entry 2 dropped: it holds a control character") &&
              logged(&log, "entry 3 dropped: it holds a bidirectional mark") &&
              logged(&log, "entry 4 dropped: it is marked hidden") &&
              logged(&log, "entry 5 dropped: it is a lobby-only (P2P) server") &&
              logged(&log, "entry 6 dropped: it is a lobby-only (P2P) server") &&
              logged(&log, "entry 7 dropped: it repeats an earlier host") &&
              logged(&log, "entry 8 dropped: it is not an object") &&
              logged(&log, "entry 10 dropped: it is too long") &&
              logged(&log, "entry 11 dropped: it has a name, location or data_mode") &&
              logged(&log, "entry 12 dropped: it holds a control character") &&
              logged(&log, "entry 13 dropped: it has no valid host name") &&
              logged(&log, "entry 14 dropped: it has no valid host name") &&
              logged(&log, "entry 15 dropped: it has a hidden flag"),
          "each dropped entry is named with its reason");
}

static void test_whole_list_refusals(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    static const char nul[] =
        "{\"servers\":[{\"host\":\"socom.cc\",\"name\":\"a\\u0000b\",\"data_mode\":\"AemuPostoffice\"}]}";
    CHECK(nk_adhoc_list_parse(nul, sizeof(nul) - 1u, &list, sink, &log) == NK_ADHOC_LIST_MALFORMED &&
              list.count == 0u,
          "a string holding \\u0000 refuses the list");
    static const char bad_utf8[] = "{\"servers\":[{\"host\":\"socom.cc\",\"name\":\"\xff\"}]}";
    CHECK(nk_adhoc_list_parse(bad_utf8, sizeof(bad_utf8) - 1u, &list, sink, &log) ==
              NK_ADHOC_LIST_MALFORMED,
          "a list that is not UTF-8 is refused");
    static const char no_array[] = "{\"servers\":{}}";
    CHECK(nk_adhoc_list_parse(no_array, sizeof(no_array) - 1u, &list, sink, &log) ==
              NK_ADHOC_LIST_MALFORMED,
          "a list without a servers array is refused");
    static const char trailing[] = "{\"servers\":[]} x";
    CHECK(nk_adhoc_list_parse(trailing, sizeof(trailing) - 1u, &list, sink, &log) ==
              NK_ADHOC_LIST_MALFORMED,
          "text after the JSON value is refused");
    static const char empty[] = "{\"servers\":[]}";
    CHECK(nk_adhoc_list_parse(empty, sizeof(empty) - 1u, &list, sink, &log) == NK_ADHOC_LIST_EMPTY,
          "an empty list is a named state");
    char deep[400];
    size_t n = 0u;
    for (int i = 0; i < 150; i++) deep[n++] = '[';
    for (int i = 0; i < 150; i++) deep[n++] = ']';
    deep[n] = '\0';
    CHECK(nk_adhoc_list_parse(deep, n, &list, sink, &log) == NK_ADHOC_LIST_MALFORMED,
          "deep nesting is refused by the parser's depth limit");
    /* Seventy entries: the first 64 are read, the rest dropped by count. */
    size_t cap = 70u * 64u + 32u;
    char *many = (char *)malloc(cap);
    if (many) {
        size_t used = (size_t)snprintf(many, cap, "{\"servers\":[");
        for (int i = 0; i < 70; i++) {
            used += (size_t)snprintf(many + used, cap - used,
                                     "%s{\"host\":\"h%d.example\",\"data_mode\":\"AemuPostoffice\"}",
                                     i ? "," : "", i);
        }
        used += (size_t)snprintf(many + used, cap - used, "]}");
        CHECK(nk_adhoc_list_parse(many, used, &list, sink, &log) == NK_ADHOC_LIST_OK &&
                  list.count == NK_ADHOC_LIST_MAX_ENTRIES && list.dropped == 6u &&
                  logged(&log, "entries 64 to 69 dropped: past the 64-entry cap"),
              "entries past the cap are dropped by count (count=%zu)", list.count);
        free(many);
    }
}

static void test_shipped_copy(void) {
    NkAdhocServerList list;
    LogSink log = {0};
    CHECK(nk_adhoc_list_load_shipped(&list, sink, &log) == NK_ADHOC_LIST_OK && list.count == 22u &&
              list.dropped == 0u,
          "the shipped copy reads cleanly: 22 relay servers (count=%zu dropped=%zu)", list.count,
          list.dropped);
    for (size_t p = 0; p < nk_adhoc_server_preset_count(); p++) {
        bool found = false;
        for (size_t i = 0; i < list.count; i++)
            if (strcmp(list.entries[i].host, nk_adhoc_server_preset(p)->host) == 0) found = true;
        CHECK(found, "preset %s is also in the shipped copy", nk_adhoc_server_preset(p)->host);
    }
    CHECK(strcmp(list.entries[0].host, NK_ADHOC_DEFAULT_SERVER) == 0,
          "the shipped copy starts with the default server");
}

static int hex_digit_value(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* ---- console ID (New console ID) ------------------------------------------------------------ */

static const char k_registry_good[] =
    "{\n  \"schema\": \"nakagawa-sceReg-overlay\",\n  \"schema_version\": 1,\n"
    "  \"categories\": [\n    \"/CONFIG/SYSTEM\"\n  ],\n  \"keys\": [\n"
    "    {\"path\": \"/CONFIG/SYSTEM\", \"name\": \"owner_name\", \"type\": \"str\", "
    "\"value_hex\": \"506c6179657200\"}\n  ],\n"
    "  \"console\": {\"wlan_mac_hex\": \"A4A1B2C3D4E5\", \"open_psid_hex\": "
    "\"00112233445566778899aabbccddeeff\", \"wlan_switch\": 1}\n}\n";

static bool write_file(const char *path, const char *data, size_t len) {
    FILE *f = fopen(path, "wb");
    bool ok = f != NULL && fwrite(data, 1u, len, f) == len;
    if (f && fclose(f) != 0) ok = false;
    return ok;
}

static char *read_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    char *buf = NULL;
    long size;
    *len = 0u;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (size = ftell(f)) >= 0 && fseek(f, 0, SEEK_SET) == 0) {
        buf = (char *)malloc((size_t)size + 1u);
        if (buf && fread(buf, 1u, (size_t)size, f) == (size_t)size) {
            buf[size] = '\0';
            *len = (size_t)size;
        } else {
            free(buf);
            buf = NULL;
        }
    }
    fclose(f);
    return buf;
}

/* The file must read back byte for byte as written: a refusal leaves it alone. */
static bool file_is(const char *path, const char *data, size_t len) {
    size_t got = 0u;
    char *now = read_file(path, &got);
    bool same = now != NULL && got == len && memcmp(now, data, len) == 0;
    free(now);
    return same;
}

static void test_console_id(void) {
    char root[NATIVE_TEST_PATH_MAX], dir[NATIVE_TEST_PATH_MAX + 16], path[NATIVE_TEST_PATH_MAX + 32];
    char hex[NK_CONSOLE_ID_HEX_LEN + 1u], fresh[NK_CONSOLE_ID_HEX_LEN + 1u], shown[32];
    const char sep = nk_platform_path_separator();
    snprintf(root, sizeof(root), "%s", native_test_get_root());
    snprintf(dir, sizeof(dir), "%s%cregistry", root, sep);
    CHECK(nk_adhoc_console_registry_path(root, path, sizeof(path)) &&
              strstr(path, "registry") != NULL && strstr(path, "system.json") != NULL,
          "the registry path is <root>/registry/system.json (%s)", path);
    CHECK(!nk_adhoc_console_registry_path("", shown, sizeof(shown)) && shown[0] == '\0' &&
              !nk_adhoc_console_registry_path(root, shown, 8u),
          "an empty root or a short buffer gives no path");

    /* No file yet: the runtime makes the ID the first time a game asks. */
    CHECK(nk_adhoc_console_id_read(path, hex) == NK_CONSOLE_ID_NONE && hex[0] == '\0' &&
              nk_adhoc_console_id_renew(path, fresh) == NK_CONSOLE_ID_NONE && fresh[0] == '\0' &&
              !nk_platform_file_exists(path),
          "with no file, nothing is read and nothing is written");
    CHECK(nk_platform_mkdir_p_private(dir), "the registry folder is made");
    static const char no_console[] = "{\n  \"schema\": \"nakagawa-sceReg-overlay\",\n  \"keys\": []\n}\n";
    CHECK(write_file(path, no_console, sizeof(no_console) - 1u) &&
              nk_adhoc_console_id_read(path, hex) == NK_CONSOLE_ID_NONE &&
              nk_adhoc_console_id_renew(path, fresh) == NK_CONSOLE_ID_NONE &&
              file_is(path, no_console, sizeof(no_console) - 1u),
          "a file without a console object has no ID yet and is left alone");

    /* The form the runtime writes: read, then replaced in place. */
    CHECK(write_file(path, k_registry_good, sizeof(k_registry_good) - 1u) &&
              nk_adhoc_console_id_read(path, hex) == NK_CONSOLE_ID_OK &&
              strcmp(hex, "a4a1b2c3d4e5") == 0,
          "the console ID is read as lower-case hex (%s)", hex);
    CHECK(nk_adhoc_console_id_display(hex, shown, sizeof(shown)) &&
              strcmp(shown, "a4:a1:b2:c3:d4:e5") == 0 &&
              !nk_adhoc_console_id_display("a4a1b2c3d4", shown, sizeof(shown)) &&
              !nk_adhoc_console_id_display("02a1b2c3d4zz", shown, sizeof(shown)),
          "the ID shows as six octets, and only a 12-digit one does");
    CHECK(nk_adhoc_console_id_renew(path, fresh) == NK_CONSOLE_ID_OK &&
              strlen(fresh) == NK_CONSOLE_ID_HEX_LEN && strcmp(fresh, hex) != 0,
          "New console ID makes a different one (%s)", fresh);
    {
        size_t len = 0u;
        char *now = read_file(path, &len);
        const char *at = strstr(k_registry_good, "A4A1B2C3D4E5");
        const size_t off = (size_t)(at - k_registry_good);
        bool rest_same = now != NULL && len == sizeof(k_registry_good) - 1u &&
                         memcmp(now, k_registry_good, off) == 0 &&
                         memcmp(now + off, fresh, NK_CONSOLE_ID_HEX_LEN) == 0 &&
                         memcmp(now + off + NK_CONSOLE_ID_HEX_LEN, at + NK_CONSOLE_ID_HEX_LEN,
                                len - off - NK_CONSOLE_ID_HEX_LEN) == 0;
        CHECK(rest_same, "only the 12 digits change; the OpenPSID and every other byte stay");
        CHECK((hex_digit_value(fresh[1]) & 0x3) == 0,
              "the new ID's first octet has its two low bits clear, as the runtime makes it");
        free(now);
    }
    {
        char again[NK_CONSOLE_ID_HEX_LEN + 1u], leftover[NATIVE_TEST_PATH_MAX + 40];
        snprintf(leftover, sizeof(leftover), "%s.new", path);
        CHECK(nk_adhoc_console_id_read(path, again) == NK_CONSOLE_ID_OK &&
                  strcmp(again, fresh) == 0 && !nk_platform_file_exists(leftover),
              "the file reads back with the new ID and no temporary file is left");
    }

    /* Anything but the runtime's own form is left exactly as it is. */
    static const char twice[] =
        "{\"console\": {\"wlan_mac_hex\": \"a4a1b2c3d4e5\", \"open_psid_hex\": "
        "\"00112233445566778899aabbccddeeff\"}, \"copy\": {\"wlan_mac_hex\": \"a4a1b2c3d4e5\"}}";
    static const char odd_mac[] =
        "{\"console\": {\"wlan_mac_hex\": \"03a1b2c3d4e5\", \"open_psid_hex\": "
        "\"00112233445566778899aabbccddeeff\"}}";
    static const char zero_psid[] =
        "{\"console\": {\"wlan_mac_hex\": \"a4a1b2c3d4e5\", \"open_psid_hex\": "
        "\"00000000000000000000000000000000\"}}";
    static const char short_mac[] =
        "{\"console\": {\"wlan_mac_hex\": \"a4a1b2c3d4\", \"open_psid_hex\": "
        "\"00112233445566778899aabbccddeeff\"}}";
    static const char not_json[] = "{\"console\": {\"wlan_mac_hex\": \"a4a1b2c3d4e5\",";
    static const char escaped_key[] =
        "{\"console\": {\"wlan_mac_he\\u0078\": \"a4a1b2c3d4e5\", \"open_psid_hex\": "
        "\"00112233445566778899aabbccddeeff\"}}";
    const struct {
        const char *text;
        size_t len;
        const char *what;
    } bad[] = {
        {twice, sizeof(twice) - 1u, "a second wlan_mac_hex key"},
        {odd_mac, sizeof(odd_mac) - 1u, "a multicast first octet"},
        {zero_psid, sizeof(zero_psid) - 1u, "an all-zero OpenPSID"},
        {short_mac, sizeof(short_mac) - 1u, "a short ID"},
        {not_json, sizeof(not_json) - 1u, "text that is not JSON"},
        {escaped_key, sizeof(escaped_key) - 1u, "the key written with an escape"},
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const NkConsoleIdStatus renew = write_file(path, bad[i].text, bad[i].len)
            ? nk_adhoc_console_id_renew(path, fresh) : NK_CONSOLE_ID_OK;
        CHECK(renew == NK_CONSOLE_ID_UNEXPECTED && fresh[0] == '\0' &&
                  file_is(path, bad[i].text, bad[i].len),
              "%s is refused as unexpected and the file is left alone", bad[i].what);
    }
    {
        const size_t big = 1024u * 1024u + 1u;
        char *huge = (char *)malloc(big);
        if (huge) {
            memset(huge, ' ', big);
            huge[0] = '{';
            huge[big - 1u] = '}';
            CHECK(write_file(path, huge, big) &&
                      nk_adhoc_console_id_renew(path, fresh) == NK_CONSOLE_ID_UNREADABLE &&
                      nk_adhoc_console_id_read(path, hex) == NK_CONSOLE_ID_UNREADABLE,
                  "a file over 1 MiB is not read");
            free(huge);
        }
    }
    for (int s = NK_CONSOLE_ID_OK; s <= NK_CONSOLE_ID_WRITE_FAILED; s++) {
        const char *text = nk_adhoc_console_id_status_text((NkConsoleIdStatus)s);
        CHECK(text && text[0], "console ID status %d has a sentence", s);
    }
    (void)nk_remove_utf8(path);
}

/* ---- the player count (#5842): made-up status files only ----------------------------------- */

#define XML_HEAD "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n" \
                 "<?xml-stylesheet type=\"text/xsl\" href=\"status.xsl\"?>\n"
static const char k_status_xml[] = XML_HEAD
    "<prometheus usercount=\"12\">\n"
    "\t<game name=\"Everybody&apos;s Tennis\" usercount=\"3\">\n"
    "\t\t<group name=\"ROOM&lt;1\" usercount=\"2\">\n"
    "\t\t\t<user>SECRETNICK \xE3\x81</user>\n\t\t\t<user></user>\n\t\t</group>\n"
    "\t\t<group name=\"Groupless\" usercount=\"1\" />\n\t</game>\n"
    "\t<game name=\"ULUS10100\" usercount=\"4\">\n\t</game>\n"
    "\t<game name=\"Some Racing Game\" usercount=\"5\">\n\t</game>\n"
    "\t<game name=\"ULES00001\" usercount=\"0\"/>\n"
    "</prometheus>";
static const char k_status_json[] =
    "{\"name\":\"S\",\"games\":["
    "{\"name\":\"Any\",\"usercount\":\"7\",\"game_ids\":[\"UCES01420\",\"UCUS98701\",\"x\"],"
    "\"groups\":[{\"name\":\"R\",\"usercount\":7,\"users\":[{\"name\":\"SECRETNICK \xE3\x81\"}]}]},"
    "{\"name\":\"Other\",\"usercount\":2,\"game_ids\":[\"ULUS10100\"],\"groups\":[]},"
    "{\"name\":\"ULJM05800\",\"usercount\":1}]}";

static NkAdhocStatusResult parse_text(NkAdhocStatusFormat format, const char *text,
                                      NkAdhocStatusReport *out) {
    return nk_adhoc_status_parse(format, text, strlen(text), out);
}

static NkAdhocPlayers playing(const NkAdhocStatusReport *report, const char *disc, uint32_t *n) {
    return nk_adhoc_status_players(report, disc, n);
}

static void test_status_reads_both_forms(void) {
    NkAdhocStatusReport report;
    uint32_t n = 0u;
    CHECK(parse_text(NK_ADHOC_STATUS_XML, k_status_xml, &report) == NK_ADHOC_STATUS_OK &&
              report.players == 12u && report.unplaced == 1u,
          "the XML form counts every game, known or not (%u)", report.players);
    CHECK(playing(&report, "UCUS98701", &n) == NK_ADHOC_PLAYERS_SOME && n == 3u,
          "a name in the title table is its game (%u)", n);
    CHECK(playing(&report, "UCES01420", &n) == NK_ADHOC_PLAYERS_SOME && n == 3u,
          "and every region of it");
    CHECK(playing(&report, "ULUS10100", &n) == NK_ADHOC_PLAYERS_SOME && n == 4u,
          "a game the server has no name for stands as its disc ID");
    CHECK(playing(&report, "ULUS99999", &n) == NK_ADHOC_PLAYERS_UNKNOWN && n == 0u,
          "with a name that can't be placed, nobody is said to play no other game");
    for (size_t i = 0; i < report.count; i++)
        CHECK(!strstr(report.games[i].disc_id, "SECRET"), "no name leaves the reader");
    nk_adhoc_status_report_free(&report);

    CHECK(parse_text(NK_ADHOC_STATUS_JSON, k_status_json, &report) == NK_ADHOC_STATUS_OK &&
              report.players == 10u && report.unplaced == 0u,
          "the JSON form takes a count as a string or a number (%u)", report.players);
    CHECK(playing(&report, "UCUS98701", &n) == NK_ADHOC_PLAYERS_SOME && n == 7u,
          "a game that lists two of its regions counts once (%u)", n);
    CHECK(playing(&report, "ULJM05800", &n) == NK_ADHOC_PLAYERS_SOME && n == 1u,
          "a JSON game without IDs is read by its name");
    CHECK(playing(&report, "ULUS99999", &n) == NK_ADHOC_PLAYERS_NOBODY,
          "with every game placed, nobody plays one that is not there");
    nk_adhoc_status_report_free(&report);

    CHECK(parse_text(NK_ADHOC_STATUS_XML, "<prometheus usercount=\"2\"><game name=\"Some Racer\" "
                                          "usercount=\"2\"></game></prometheus>", &report) ==
                  NK_ADHOC_STATUS_OK &&
              playing(&report, "UCUS98701", &n) == NK_ADHOC_PLAYERS_NOBODY,
          "an unplaced name that is nothing like the game's leaves nobody playing it");
    nk_adhoc_status_report_free(&report);
    CHECK(parse_text(NK_ADHOC_STATUS_XML, "<prometheus usercount=\"2\"><game name=\"Hot Shots "
                                          "TENNIS\" usercount=\"2\"></game></prometheus>", &report) ==
                  NK_ADHOC_STATUS_OK &&
              playing(&report, "UCUS98701", &n) == NK_ADHOC_PLAYERS_UNKNOWN,
          "a name that may be the game's settles nothing");
    nk_adhoc_status_report_free(&report);
    CHECK(parse_text(NK_ADHOC_STATUS_XML, "<prometheus usercount=\"0\"/>", &report) ==
                  NK_ADHOC_STATUS_OK && report.players == 0u, "an empty XML server is 0 players");
    CHECK(parse_text(NK_ADHOC_STATUS_JSON, "{\"games\":[]}", &report) == NK_ADHOC_STATUS_OK &&
              report.players == 0u, "an empty JSON server is 0 players");
}

static void test_status_refusals(void) {
#define XML_GAME(count) "<prometheus usercount=\"1\"><game name=\"A\" usercount=\"" count \
                        "\"></game></prometheus>"
#define JSON_GAME(count) "{\"games\":[{\"name\":\"A\",\"usercount\":" count "}]}"
    static const struct {
        NkAdhocStatusFormat format;
        const char *text;
    } bad[] = {
        {NK_ADHOC_STATUS_XML, ""}, {NK_ADHOC_STATUS_XML, "hello"},
        {NK_ADHOC_STATUS_XML, "{\"games\":[]}"}, {NK_ADHOC_STATUS_XML, "<html></html>"},
        {NK_ADHOC_STATUS_XML, XML_GAME("-1")}, {NK_ADHOC_STATUS_XML, XML_GAME("+1")},
        {NK_ADHOC_STATUS_XML, XML_GAME("1.5")}, {NK_ADHOC_STATUS_XML, XML_GAME("")},
        {NK_ADHOC_STATUS_XML, XML_GAME("many")}, {NK_ADHOC_STATUS_XML, XML_GAME("1000001")},
        {NK_ADHOC_STATUS_XML, XML_GAME("99999999999999999999")},
        {NK_ADHOC_STATUS_XML, "<prometheus><game name=\"A\" usercount=\"1\"/></prometheus>"},
        {NK_ADHOC_STATUS_XML, "<prometheus usercount=\"1\"><game usercount=\"1\"/></prometheus>"},
        {NK_ADHOC_STATUS_XML, "<prometheus usercount=\"1\"><game name=\"A\"/></prometheus>"},
        {NK_ADHOC_STATUS_XML, "<prometheus usercount=\"1\" usercount=\"2\"/>"},
        {NK_ADHOC_STATUS_XML, "<prometheus usercount=\"1\"><user>a</user></prometheus>"},
        {NK_ADHOC_STATUS_XML, "<prometheus usercount=\"1\"/><prometheus usercount=\"1\"/>"},
        {NK_ADHOC_STATUS_XML, "<!DOCTYPE a [<!ENTITY b \"c\">]><prometheus usercount=\"1\"/>"},
        {NK_ADHOC_STATUS_JSON, ""}, {NK_ADHOC_STATUS_JSON, "[]"}, {NK_ADHOC_STATUS_JSON, "{}"},
        {NK_ADHOC_STATUS_JSON, "{\"games\":{}}"}, {NK_ADHOC_STATUS_JSON, "{\"games\":[1]}"},
        {NK_ADHOC_STATUS_JSON, JSON_GAME("-1")}, {NK_ADHOC_STATUS_JSON, JSON_GAME("\"-1\"")},
        {NK_ADHOC_STATUS_JSON, JSON_GAME("1.5")}, {NK_ADHOC_STATUS_JSON, JSON_GAME("\" 1\"")},
        {NK_ADHOC_STATUS_JSON, JSON_GAME("true")}, {NK_ADHOC_STATUS_JSON, JSON_GAME("null")},
        {NK_ADHOC_STATUS_JSON, JSON_GAME("[1]")}, {NK_ADHOC_STATUS_JSON, JSON_GAME("1000001")},
        {NK_ADHOC_STATUS_JSON, "{\"games\":[{\"name\":\"A\"}]}"},
        {NK_ADHOC_STATUS_JSON, "{\"games\":[{\"name\":1,\"usercount\":1}]}"},
        {NK_ADHOC_STATUS_JSON, "{\"games\":[{\"name\":\"A\",\"usercount\":1,\"game_ids\":\"B\"}]}"},
        {NK_ADHOC_STATUS_JSON, "{\"games\":[{\"name\":\"A\",\"usercount\":1,\"game_ids\":[1]}]}"},
        {NK_ADHOC_STATUS_JSON, "{\"games\":[{\"name\":\"A\",\"usercount\":1,\"groups\":3}]}"},
        {NK_ADHOC_STATUS_NONE, "{\"games\":[]}"},
    };
#undef XML_GAME
#undef JSON_GAME
    NkAdhocStatusReport report;
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        const NkAdhocStatusResult got = parse_text(bad[i].format, bad[i].text, &report);
        CHECK(got == NK_ADHOC_STATUS_MALFORMED && report.players == 0u && report.games == NULL,
              "file %zu is refused whole (%s): %s", i, nk_adhoc_status_result_name(got),
              bad[i].text);
    }
    /* Cut off anywhere, neither form is read; a copy of the exact size shows a read past it. */
    for (int form = 0; form < 2; form++) {
        const char *text = form ? k_status_json : k_status_xml;
        const size_t whole = strlen(text);
        for (size_t len = 0; len < whole; len++) {
            char *cut = (char *)malloc(len ? len : 1u);
            if (!cut) break;
            memcpy(cut, text, len);
            const NkAdhocStatusResult got = nk_adhoc_status_parse(
                form ? NK_ADHOC_STATUS_JSON : NK_ADHOC_STATUS_XML, cut, len, &report);
            CHECK(got == NK_ADHOC_STATUS_MALFORMED && report.games == NULL,
                  "form %d cut to %zu bytes is refused", form, len);
            free(cut);
        }
    }
}

/* `games` games of one player each, in either form. */
static char *many_games(bool json, size_t games, size_t *len) {
    const size_t cap = games * 64u + 128u;
    char *text = (char *)malloc(cap);
    size_t used = 0u;
    if (!text) exit(1);
    used += (size_t)snprintf(text, cap, "%s", json ? "{\"games\":["
                                                   : "<prometheus usercount=\"1\">");
    for (size_t i = 0; i < games; i++) {
        used += (size_t)snprintf(text + used, cap - used,
                                 json ? "%s{\"name\":\"\",\"usercount\":1,\"game_ids\":[\"ULUS%05zu\"]}"
                                      : "%s<game name=\"ULUS%05zu\" usercount=\"1\"/>",
                                 json && i ? "," : "", i);
    }
    used += (size_t)snprintf(text + used, cap - used, "%s", json ? "]}" : "</prometheus>");
    *len = used;
    return text;
}

static void test_status_size_limits(void) {
    NkAdhocStatusReport report;
    uint32_t n = 0u;
    for (int json = 0; json < 2; json++) {
        const NkAdhocStatusFormat format = json ? NK_ADHOC_STATUS_JSON : NK_ADHOC_STATUS_XML;
        size_t len = 0u;
        char *text = many_games(json != 0, 8000u, &len);
        CHECK(nk_adhoc_status_parse(format, text, len, &report) == NK_ADHOC_STATUS_OK &&
                  report.players == 8000u && playing(&report, "ULUS07999", &n) ==
                  NK_ADHOC_PLAYERS_SOME && n == 1u,
              "thousands of games are read (form %d, %zu bytes)", json, len);
        nk_adhoc_status_report_free(&report);
        free(text);
        text = many_games(json != 0, NK_ADHOC_STATUS_MAX_GAMES + 1u, &len);
        CHECK(nk_adhoc_status_parse(format, text, len, &report) == NK_ADHOC_STATUS_TOO_LARGE &&
                  report.games == NULL, "one game over the cap is refused (form %d)", json);
        free(text);
    }
    char *huge = (char *)malloc(NK_ADHOC_STATUS_MAX_BYTES + 1u);
    if (!huge) exit(1);
    memset(huge, ' ', NK_ADHOC_STATUS_MAX_BYTES + 1u);
    CHECK(nk_adhoc_status_parse(NK_ADHOC_STATUS_XML, huge, NK_ADHOC_STATUS_MAX_BYTES + 1u,
                                &report) == NK_ADHOC_STATUS_TOO_LARGE,
          "a file over the size cap is refused");
    CHECK(parse_text(NK_ADHOC_STATUS_JSON,
                     "{\"games\":[{\"name\":\"A\",\"usercount\":900000},"
                     "{\"name\":\"B\",\"usercount\":900000}]}", &report) ==
              NK_ADHOC_STATUS_MALFORMED, "an absurd sum is refused");
    free(huge);
}

static void test_status_addresses(void) {
    static const char *const refused[] = {
        "http://a.example/data.json", "https://a.example:8443/d", "https://u@a.example/d",
        "https:///d", "https://a.example/a b", "https://a.example/#x", "https://127.0.0.1/d",
        "https://10.1.2.3/d", "https://192.168.1.4/d", "https://172.16.0.1/d", "https://169.254.1.1/",
        "https://0.0.0.0/", "https://224.0.0.1/", "https://100.64.0.1/", "ftp://a.example/", "",
    };
    static const char *const shipped[] = {"socom.cc", "relay.arenaanywhere.site", "psp.mgn.pub",
                                          "132.226.189.224", "brazil-01.sprawl-relay.link"};
    NkAdhocServerList list;
    NkAdhocStatusSource source;
    LogSink log = {0};
    char host[64];
    for (size_t i = 0; i < sizeof(refused) / sizeof(refused[0]); i++)
        CHECK(!nk_adhoc_status_url_ok(refused[i], NULL, 0u), "never asked: %s", refused[i]);
    CHECK(!nk_adhoc_status_url_ok(NULL, NULL, 0u), "nor is no address");
    CHECK(nk_adhoc_status_url_ok("https://s.example?format=aemu", host, sizeof(host)) &&
              strcmp(host, "s.example") == 0, "a query straight after the host is an address");
    for (size_t i = 0; i < sizeof(shipped) / sizeof(shipped[0]); i++)
        CHECK(nk_adhoc_status_source_for(shipped[i], NULL, &source) &&
                  nk_adhoc_status_url_ok(source.url, NULL, 0u),
              "%s has a shipped address that may be asked", shipped[i]);
    CHECK(!nk_adhoc_status_source_for("socom.cc:1,2", NULL, &source) &&
              !nk_adhoc_status_source_for("elsewhere.example", NULL, &source) &&
              source.format == NK_ADHOC_STATUS_NONE,
          "a server with its own ports, or an unknown one, has none");
    CHECK(nk_adhoc_list_parse(k_two, sizeof(k_two) - 1u, &list, sink, &log) == NK_ADHOC_LIST_OK &&
              nk_adhoc_status_source_for("socom.cc", &list, &source) &&
              strcmp(source.url, "https://x.invalid/s.xml") == 0 &&
              source.format == NK_ADHOC_STATUS_XML,
          "the downloaded list's address goes before the shipped one");
    static const char plain[] =
        "{\"servers\":[{\"host\":\"a.example\",\"data_mode\":\"AemuPostoffice\","
        "\"status_data_json\":\"http://a.example/data.json\",\"status_xml\":7}]}";
    CHECK(nk_adhoc_list_parse(plain, sizeof(plain) - 1u, &list, sink, &log) == NK_ADHOC_LIST_OK &&
              list.count == 1u && list.entries[0].status.format == NK_ADHOC_STATUS_NONE,
          "a server with a plain HTTP address stays in the list, and is not asked");
}

/* A clock the slow server moves: every read takes a second. */
typedef struct {
    FakeNet *net;
    uint64_t limit_reads;
} SlowServer;

static bool slow_keep_going(void *context) {
    const SlowServer *slow = (const SlowServer *)context;
    return slow->net->offset < slow->limit_reads;
}

static void test_status_fetch(void) {
    NkAdhocStatusSource source = {NK_ADHOC_STATUS_XML, "https://s.example/status.xml"};
    NkAdhocStatusSource none = {NK_ADHOC_STATUS_NONE, ""};
    NkAdhocStatusReport report;
    FakeNet net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
#define FETCH(on, src) nk_adhoc_status_fetch(fake_open, &net, NULL, on, src, NULL, NULL, &report)
    CHECK(FETCH(false, &source) == NK_ADHOC_STATUS_OFF && net.opens == 0,
          "with Online play off nothing is asked");
    CHECK(FETCH(true, &none) == NK_ADHOC_STATUS_NO_ADDRESS && net.opens == 0,
          "a server without an address is not asked");
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_OK && report.players == 12u && net.opens == 1 &&
              net.closes == 1 && strcmp(net.url, source.url) == 0 &&
              strcmp(net.hosts, "s.example") == 0,
          "one GET, to the server's own host only (%s)", net.hosts);
    nk_adhoc_status_report_free(&report);
    net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
    net.answer.final_url = "https://evil.invalid/status.xml";
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_REDIRECTED && net.closes == 1,
          "an answer from another host is refused");
    net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
    net.answer.has_content_length = true;
    net.answer.declared_length = NK_ADHOC_STATUS_MAX_BYTES + 1u;
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_TOO_LARGE && net.offset == 0u && net.closes == 1,
          "a file announced over the cap is refused unread");
    net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
    net.answer.fail_read = true;
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_UNREACHABLE && net.closes == 1,
          "a failed read is no answer");
    net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
    net.answer.reachable = false;
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_UNREACHABLE, "nor is a server that is down");
    char *big = (char *)malloc(NK_ADHOC_STATUS_MAX_BYTES + 100u);
    if (!big) exit(1);
    memset(big, ' ', NK_ADHOC_STATUS_MAX_BYTES + 100u);
    net = net_with(big, NK_ADHOC_STATUS_MAX_BYTES + 100u);
    CHECK(FETCH(true, &source) == NK_ADHOC_STATUS_TOO_LARGE && net.closes == 1,
          "a file that grows past the cap is refused while reading");
    free(big);
#undef FETCH
    /* A server that sends a byte at a time is left once its time is over. */
    net = net_with(k_status_xml, sizeof(k_status_xml) - 1u);
    net.answer.chunk = 1u;
    SlowServer slow = {&net, 8u};
    CHECK(nk_adhoc_status_fetch(fake_open, &net, NULL, true, &source, slow_keep_going, &slow,
                                &report) == NK_ADHOC_STATUS_STOPPED &&
              net.offset == 8u && net.closes == 1 && report.games == NULL,
          "a slow server is left after its time (%zu bytes)", net.offset);
}

static void answer(NkAdhocCountBoard *board, const char *url, uint32_t tennis, uint64_t now) {
    NkAdhocStatusReport report;
    char text[256];
    snprintf(text, sizeof(text), "{\"games\":[{\"name\":\"A\",\"usercount\":%u,\"game_ids\":"
                                 "[\"UCUS98701\"]},{\"name\":\"B\",\"usercount\":5,\"game_ids\":"
                                 "[\"ULUS10100\"]}]}", tennis);
    CHECK(parse_text(NK_ADHOC_STATUS_JSON, text, &report) == NK_ADHOC_STATUS_OK, "fixture");
    nk_adhoc_counts_answer(board, url, NK_ADHOC_STATUS_OK, &report, now);
}

static size_t ask_due(NkAdhocCountBoard *board, uint64_t now, bool game_page) {
    size_t due[8];
    const size_t n = nk_adhoc_counts_due(board, now, game_page, due, 8u);
    for (size_t i = 0; i < n; i++) {
        board->servers[due[i]].asked = true;
        board->servers[due[i]].next_ms = now + NK_ADHOC_STATUS_INTERVAL_MS;
    }
    return n;
}

static void test_status_board(void) {
    static NkAdhocCountBoard board;
    static const char list_json[] =
        "{\"servers\":["
        "{\"host\":\"a.example\",\"data_mode\":\"AemuPostoffice\",\"status_data_json\":\"https://a.example/d\"},"
        "{\"host\":\"b.example\",\"data_mode\":\"AemuPostoffice\",\"status_data_json\":\"https://b.example/d\"},"
        "{\"host\":\"c.example\",\"data_mode\":\"AemuPostoffice\",\"status_data_json\":\"https://b.example/d\"},"
        "{\"host\":\"d.example\",\"data_mode\":\"AemuPostoffice\"}]}";
    static NkAdhocServerList list;
    LogSink log = {0};
    NkAdhocStatusReport empty = {0};
    NkAdhocGamePlayers view;
    uint32_t total = 0u;
    const uint64_t t = 1000u, wait = 5u * 60u * 1000u;
    CHECK(nk_adhoc_list_parse(list_json, sizeof(list_json) - 1u, &list, sink, &log) ==
              NK_ADHOC_LIST_OK, "fixture");
    nk_adhoc_counts_set_servers(&board, "a.example", &list);
    CHECK(board.count == 2u && strcmp(board.servers[0].host, "a.example") == 0,
          "the selected server is first, and one status address is held once (%zu)", board.count);
    CHECK(ask_due(&board, t, false) == 1u && board.servers[0].asked && !board.servers[1].asked,
          "the library asks the selected server only");
    CHECK(ask_due(&board, t, true) == 1u && board.servers[1].asked,
          "a game's page asks the list's others too");
    CHECK(ask_due(&board, t + wait - 1u, true) == 0u, "no server is asked twice in five minutes");
    view = nk_adhoc_counts_game(&board, "UCUS98701", t);
    CHECK(!nk_adhoc_counts_total(&board, t, &total) && view.state == NK_ADHOC_PLAYERS_UNKNOWN &&
              !view.unavailable, "while they are asked, nothing is said");
    answer(&board, "https://a.example/d", 0u, t);
    view = nk_adhoc_counts_game(&board, "UCUS98701", t);
    CHECK(nk_adhoc_counts_total(&board, t, &total) && total == 5u &&
              view.state == NK_ADHOC_PLAYERS_UNKNOWN,
          "the total is there; nobody is not said while the other still answers");
    answer(&board, "https://b.example/d", 3u, t);
    view = nk_adhoc_counts_game(&board, "UCES01420", t);
    CHECK(view.state == NK_ADHOC_PLAYERS_SOME && view.players == 3u && view.most_host &&
              strcmp(view.most_host, "b.example") == 0, "the players, and where they are");
    answer(&board, "https://a.example/d", 3u, t);
    view = nk_adhoc_counts_game(&board, "UCUS98701", t);
    CHECK(view.players == 6u && !view.most_host, "no switch is offered to a server with no more");
    answer(&board, "https://a.example/d", 0u, t);
    answer(&board, "https://b.example/d", 0u, t);
    view = nk_adhoc_counts_game(&board, "UCUS98701", t);
    CHECK(view.state == NK_ADHOC_PLAYERS_NOBODY && !view.unavailable, "nobody, on both");

    /* A server that stops answering keeps its last count for a while, and is left alone for ten
       minutes. */
    nk_adhoc_counts_answer(&board, "https://a.example/d", NK_ADHOC_STATUS_UNREACHABLE, &empty, t);
    CHECK(nk_adhoc_counts_total(&board, t + NK_ADHOC_STATUS_KEEP_MS - 1u, &total),
          "the last count is kept for a while");
    view = nk_adhoc_counts_game(&board, "UCUS98701", t + NK_ADHOC_STATUS_KEEP_MS);
    CHECK(!nk_adhoc_counts_total(&board, t + NK_ADHOC_STATUS_KEEP_MS, &total) && view.unavailable,
          "and then there is none");
    CHECK(ask_due(&board, t + 2u * wait - 1u, false) == 0u && ask_due(&board, t + 2u * wait, false) == 1u,
          "after a failed answer a server waits ten minutes");
    nk_adhoc_counts_set_servers(&board, "elsewhere.example", NULL);
    view = nk_adhoc_counts_game(&board, "UCUS98701", t);
    CHECK(board.count == 1u && view.unavailable && ask_due(&board, t + 2u * wait, true) == 0u,
          "a server that publishes no count has none, and is not asked");
    nk_adhoc_counts_set_servers(&board, "a.example", &list);
    CHECK(ask_due(&board, t + 2u * wait + 1u, false) == 0u,
          "picking a server again does not ask it again early");
    nk_adhoc_counts_clear(&board);
    CHECK(!nk_adhoc_counts_total(&board, t, &total) && ask_due(&board, t + 2u * wait + 1u, false) == 0u &&
              ask_due(&board, t + 3u * wait, true) == 2u,
          "neither does turning Online play off and on");
    nk_adhoc_counts_not_asked(&board, "https://b.example/d");
    CHECK(ask_due(&board, t + 3u * wait, true) == 1u, "a server left out of its turn is due again");
    CHECK(nk_adhoc_game_plays_online("UCJS10101") && !nk_adhoc_game_plays_online("ULUS10100"),
          "only the title table's games are known to meet online");
    nk_adhoc_counts_clear(&board);
}

int main(void) {
    native_test_create_root("test_adhoc_servers");
    test_fetch_waits_for_online_play();
    test_downloadable_needs_a_transport();
    test_fetch_refusals();
    test_route_over_loopback();
    test_hostile_entries();
    test_whole_list_refusals();
    test_shipped_copy();
    test_status_reads_both_forms();
    test_status_refusals();
    test_status_size_limits();
    test_status_addresses();
    test_status_fetch();
    test_status_board();
    test_console_id();
    if (g_failures) {
        fprintf(stderr, "test_adhoc_servers: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("test_adhoc_servers: PASS\n");
    return 0;
}
