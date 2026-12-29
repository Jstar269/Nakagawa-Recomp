// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The RetroAchievements bridge (src/core/nk_achievements.c, #1316) on the vendored rcheevos
 * rc_client, against an in-process fake server. The fake answers in the response shapes rcheevos'
 * parsers read (src/rapi/rc_api_user.c, src/rapi/rc_api_runtime.c); the game, achievement and
 * user are synthetic. The route test talks to a server of its own on the loopback address
 * (127.0.0.1, a port the system picks). No test here touches the internet (AGENTS.md section 5). */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* symlink and readlink with -std=c99 */
#endif
#ifdef _WIN32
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

#include "nk_achievements.h"
#include "nk_iso.h"
#include "nk_platform.h"

#include "rc_api_info.h"
#include "rc_api_runtime.h"
#include "rc_api_user.h"
#include "rc_client.h"
#include "rc_consoles.h"
#include "rc_error.h"
#include "rc_version.h"

#include <ctype.h>

/* rhash's MD5, which signs a progress state's DONE chunk; vendored, not a public header. */
#include "../../third_party/rcheevos/src/rhash/md5.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#include <aclapi.h>
#endif

static int g_failures;
/* Cases this host could not run: the guest-memory channel exists only on Windows
 * (nk_platform_guest_memory_channel_create is false elsewhere). Each prints a NOT_RUN line naming
 * itself, and the run then ends in exit 77, which the make recipe reports as SKIP, never in PASS:
 * a case that did not run is not counted as a pass (#4973). */
static int g_not_run;
static void note_no_channel(const char *what) {
    printf("test_nk_achievements: NOT_RUN %s: this host has no guest-memory channel\n", what);
    g_not_run++;
}
#define CHECK(cond, ...)                                                                     \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            g_failures++;                                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                             \
            fprintf(stderr, __VA_ARGS__);                                                    \
            fputc('\n', stderr);                                                             \
        }                                                                                    \
    } while (0)

#define USER_RAM NK_ACH_PSP_USER_RAM_START
#define USER_RAM_SIZE NK_ACH_PSP_USER_RAM_SIZE
#define HASH "0123456789abcdef0123456789abcdef"
#define HASH2 "fedcba9876543210fedcba9876543210"
#define ACH_ADDR 0x00100u           /* user RAM offset the synthetic achievement watches */

#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

static void iso_put_both16(uint8_t *out, uint16_t value) {
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 8);
    out[3] = (uint8_t)value;
}

static void iso_put_both32(uint8_t *out, uint32_t value) {
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
    out[4] = (uint8_t)(value >> 24);
    out[5] = (uint8_t)(value >> 16);
    out[6] = (uint8_t)(value >> 8);
    out[7] = (uint8_t)value;
}

static size_t iso_add_record(uint8_t *directory, size_t offset, const uint8_t *name,
                             uint8_t name_size, uint32_t lba, uint32_t size, bool is_dir) {
    uint8_t *record = directory + offset;
    const size_t record_size = 33u + name_size + (name_size % 2u == 0u ? 1u : 0u);
    memset(record, 0, record_size);
    record[0] = (uint8_t)record_size;
    iso_put_both32(record + 2u, lba);
    iso_put_both32(record + 10u, size);
    record[18] = 126u;
    record[19] = 1u;
    record[20] = 1u;
    record[25] = is_dir ? 2u : 0u;
    iso_put_both16(record + 28u, 1u);
    record[32] = name_size;
    memcpy(record + 33u, name, name_size);
    return offset + record_size;
}

static size_t iso_add_special_record(uint8_t *directory, size_t offset, uint8_t name,
                                    uint32_t lba) {
    return iso_add_record(directory, offset, &name, 1u, lba, 2048u, true);
}

static bool write_synthetic_psp_iso(char *path, size_t path_capacity,
                                    const uint8_t *sfo, size_t sfo_size,
                                    const uint8_t *eboot, size_t eboot_size) {
    enum { SECTOR = 2048, ISO_SECTORS = 25, ROOT_LBA = 20, PSP_LBA = 21,
           SYSDIR_LBA = 22, SFO_LBA = 23, EBOOT_LBA = 24 };
    static const uint8_t dot = 0u;
    static const uint8_t dotdot = 1u;
    static const uint8_t root_name[] = "PSP_GAME";
    static const uint8_t sfo_name[] = "PARAM.SFO;1";
    static const uint8_t sysdir_name[] = "SYSDIR";
    static const uint8_t eboot_name[] = "EBOOT.BIN;1";
    uint8_t disc[ISO_SECTORS * SECTOR];
    memset(disc, 0, sizeof disc);
    if (sfo_size == 0u || sfo_size > UINT32_MAX || eboot_size == 0u || eboot_size > UINT32_MAX)
        return false;

    uint8_t *pvd = disc + 16u * SECTOR;
    pvd[0] = 1u;
    memcpy(pvd + 1u, "CD001", 5u);
    pvd[6] = 1u;
    size_t pvd_record = iso_add_record(pvd, 156u, &dot, 1u, ROOT_LBA, SECTOR, true);
    CHECK(pvd_record == 190u, "PVD root record length %u", (unsigned)pvd_record);

    uint8_t *root = disc + ROOT_LBA * SECTOR;
    size_t at = 0u;
    at = iso_add_special_record(root, at, dot, ROOT_LBA);
    at = iso_add_special_record(root, at, dotdot, ROOT_LBA);
    at = iso_add_record(root, at, root_name, (uint8_t)(sizeof root_name - 1u),
                        PSP_LBA, SECTOR, true);

    uint8_t *psp = disc + PSP_LBA * SECTOR;
    at = 0u;
    at = iso_add_special_record(psp, at, dot, PSP_LBA);
    at = iso_add_special_record(psp, at, dotdot, ROOT_LBA);
    at = iso_add_record(psp, at, sfo_name, (uint8_t)(sizeof sfo_name - 1u),
                        SFO_LBA, (uint32_t)sfo_size, false);
    at = iso_add_record(psp, at, sysdir_name, (uint8_t)(sizeof sysdir_name - 1u),
                        SYSDIR_LBA, SECTOR, true);

    uint8_t *sysdir = disc + SYSDIR_LBA * SECTOR;
    at = 0u;
    at = iso_add_special_record(sysdir, at, dot, SYSDIR_LBA);
    at = iso_add_special_record(sysdir, at, dotdot, PSP_LBA);
    at = iso_add_record(sysdir, at, eboot_name, (uint8_t)(sizeof eboot_name - 1u),
                        EBOOT_LBA, (uint32_t)eboot_size, false);

    memcpy(disc + SFO_LBA * SECTOR, sfo, sfo_size);
    memcpy(disc + EBOOT_LBA * SECTOR, eboot, eboot_size);
#ifdef _WIN32
    const char separator = '\\';
#else
    const char separator = '/';
#endif
    const int path_size = snprintf(path, path_capacity, "%s%c%s", SR_SELFTEST_BUILD_ROOT,
                                   separator, "ra-hash-selftest.iso");
    if (path_size < 0 || (size_t)path_size >= path_capacity) return false;
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    const bool wrote = fwrite(disc, 1u, sizeof disc, file) == sizeof disc;
    const bool closed = fclose(file) == 0;
    return wrote && closed;
}

/* ---- the fake server ------------------------------------------------------------------ */

typedef struct Fake {
    int requests;
    char log[16][512];       /* the post data of each request, in order */
    int award_status;        /* the HTTP status awardachievement answers */
    const char *award_body;  /* its body when not NULL, else k_award */
    const char *refuse_award; /* an award whose post data holds this is answered k_refused, 200 */
    const char *login_user;  /* the account the login answer names when not NULL, else Player */
    int login_status;        /* the HTTP status login2 answers when not 0, else 200 */
    const char *login_body;  /* its body when not NULL */
    const char *sets_body;   /* the achievement sets answered when not NULL, else k_sets */
    const char *session_body; /* the start of session answered when not NULL, else k_session */
    /* A badge GET (logged as "GET <url>") is answered badge_status (200 when 0) with these
     * bytes, or with "Not Found" and 404 when badge is NULL. */
    const uint8_t *badge;
    size_t badge_size;
    int badge_status;
    char login_answer[256];
    /* A transport that answers later, from wherever the test calls the kept done. */
    bool defer;
    NkAchDone deferred_done;
    void *deferred_ctx;
    /* With defer, a transport with one slot, as the player's (src/player/main.c,
     * player_ach_transport): a request that arrives while one is held is answered
     * NK_ACH_HTTP_RETRY at once and never sent. */
    bool one_slot;
    int slot_refusals;
    /* The lock the bridge was given, when the test counts it (lock_enter, lock_leave). */
    int lock_depth;
    int lock_enters;
    int transport_calls_outside_lock;
    bool counts_lock;
} Fake;

static void lock_enter(void *context) {
    Fake *f = (Fake *)context;
    f->lock_depth++;
    f->lock_enters++;
}

static void lock_leave(void *context) { ((Fake *)context)->lock_depth--; }

static const char k_login[] =
    "{\"Success\":true,\"User\":\"Player\",\"Token\":\"TOKEN\",\"Score\":0,"
    "\"SoftcoreScore\":12,\"Messages\":0}";
static const char k_sets[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":5502,\"Title\":\"Kernel\",\"Description\":\"Reads memory outside the span\","
    "\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH000100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00002\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";
static const char k_session[] =
    "{\"Success\":true,\"Unlocks\":[],\"HardcoreUnlocks\":[],\"ServerNow\":1700000000}";
static const char k_award[] =
    "{\"Success\":true,\"Score\":0,\"SoftcoreScore\":17,\"AchievementID\":5501,"
    "\"AchievementsRemaining\":0}";
static const char k_refused[] = "{\"Success\":false,\"Error\":\"Unknown achievement\"}";
static const char k_bad_account[] =
    "{\"Success\":false,\"Error\":\"Invalid user/token combination.\"}";
static const char k_ok[] = "{\"Success\":true}";
/* A set whose second achievement has a trigger rcheevos cannot parse ("X:" is no condition
 * type), and the same set as the server's answer for another console (12). */
static const char k_sets_parse_error[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":5503,\"Title\":\"Unparsable\",\"Description\":\"A trigger with no valid form\","
    "\"Flags\":3,\"Points\":1,\"MemAddr\":\"X:0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00003\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";
static const char k_sets_other_console[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":12,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";

static int starts_with(const char *s, const char *prefix) {
    return s && strncmp(s, prefix, strlen(prefix)) == 0;
}

/* What the server answers post when the fake answers it. */
static NkAchResponse fake_response(Fake *f, const char *post) {
    NkAchResponse r = {k_ok, sizeof k_ok - 1u, 200};
    if (starts_with(post, "r=login2&")) {
        r.body = k_login;
        if (f->login_user) {
            snprintf(f->login_answer, sizeof f->login_answer,
                     "{\"Success\":true,\"User\":\"%s\",\"Token\":\"TOKEN\",\"Score\":0,"
                     "\"SoftcoreScore\":12,\"Messages\":0}", f->login_user);
            r.body = f->login_answer;
        }
        if (f->login_body) r.body = f->login_body;
        if (f->login_status) r.http_status = f->login_status;
        if (f->login_status < 0) r.body = "";
    }
    else if (starts_with(post, "r=achievementsets&")) r.body = f->sets_body ? f->sets_body : k_sets;
    else if (starts_with(post, "r=startsession&"))
        r.body = f->session_body ? f->session_body : k_session;
    else if (starts_with(post, "GET ")) {
        r.body = "Not Found";
        r.body_length = 9u;
        r.http_status = 404;
        if (f->badge) {
            r.body = (const char *)f->badge;
            r.body_length = f->badge_size;
            r.http_status = f->badge_status ? f->badge_status : 200;
        }
        return r;
    }
    else if (starts_with(post, "r=awardachievement&")) {
        r.body = f->award_body ? f->award_body : k_award;
        r.http_status = f->award_status;
        if (f->award_status < 0) r.body = "";
        if (f->refuse_award && strstr(post, f->refuse_award)) {
            r.body = k_refused;
            r.http_status = 200;
        }
    }
    r.body_length = strlen(r.body);
    return r;
}

static void fake_transport(void *ctx, const NkAchRequest *req, NkAchDone done, void *done_ctx) {
    Fake *f = (Fake *)ctx;
    char get[512];
    const char *post = req->post_data ? req->post_data : "";
    if (!req->post_data) {
        /* A GET has no post data: the log keeps its URL. */
        snprintf(get, sizeof get, "GET %s", req->url);
        post = get;
    }
    if (f->defer && f->one_slot && f->deferred_done) {
        const NkAchResponse busy = {NULL, 0u, NK_ACH_HTTP_RETRY};
        f->slot_refusals++;
        done(&busy, done_ctx);
        return;
    }
    if (f->requests < 16) snprintf(f->log[f->requests], sizeof f->log[0], "%s", post);
    f->requests++;
    if (f->counts_lock && f->lock_depth <= 0) f->transport_calls_outside_lock++;
    if (f->defer) {
        f->deferred_done = done;
        f->deferred_ctx = done_ctx;
        return;
    }
    const NkAchResponse r = fake_response(f, post);
    done(&r, done_ctx);
}

/* Answers the request the deferring transport holds, as it would have at once, and frees its
 * slot first, as the player's poll does. False when none is held. */
static bool fake_answer_held(Fake *f) {
    NkAchDone done = f->deferred_done;
    void *done_ctx = f->deferred_ctx;
    if (!done || f->requests < 1 || f->requests > 16) return false;
    f->deferred_done = NULL;
    f->deferred_ctx = NULL;
    const NkAchResponse r = fake_response(f, f->log[f->requests - 1]);
    done(&r, done_ctx);
    return true;
}

static int count_requests(const Fake *f, const char *prefix) {
    int count = 0;
    for (int i = 0; i < f->requests && i < 16; i++)
        if (starts_with(f->log[i], prefix)) count++;
    return count;
}

/* The fake server's answer to one request's post data, logged in order. */
static NkAchResponse fake_answer(Fake *f, const char *post_data) {
    const char *post = post_data ? post_data : "";
    if (f->requests < 16) snprintf(f->log[f->requests], sizeof f->log[0], "%s", post);
    f->requests++;
    return fake_response(f, post);
}

/* A transport that reached no server and says nothing more: done(NULL). */
static void silent_transport(void *ctx, const NkAchRequest *req, NkAchDone done, void *done_ctx) {
    (void)ctx;
    (void)req;
    done(NULL, done_ctx);
}

/* An asynchronous transport written to the header's contract: it keeps the request it was handed,
 * as given, and answers later, from the caller's loop (held_pump). Unlike Deferred below, which
 * copies the post data, it holds the request's own pointers, so a test sees whether they outlive
 * the call, and it answers as the fake server does. */
typedef struct Held {
    Fake fake;
    struct {
        const char *url;
        const char *post_data;
        NkAchDone done;
        void *done_ctx;
    } q[16];
    int queued;
    int answered;
} Held;

static void held_transport(void *ctx, const NkAchRequest *req, NkAchDone done, void *done_ctx) {
    Held *d = (Held *)ctx;
    if (d->queued >= 16) {
        done(NULL, done_ctx);
        return;
    }
    d->q[d->queued].url = req->url;
    d->q[d->queued].post_data = req->post_data;
    d->q[d->queued].done = done;
    d->q[d->queued].done_ctx = done_ctx;
    d->queued++;
}

/* Answers one waiting request, the oldest; false when none waits. */
static int held_answer_one(Held *d) {
    if (d->answered >= d->queued) return 0;
    const int i = d->answered++;
    NkAchResponse r = fake_answer(&d->fake, d->q[i].post_data);
    d->q[i].done(&r, d->q[i].done_ctx);
    return 1;
}

static void held_pump(Held *d) {
    while (held_answer_one(d)) {
    }
}

/* Overwrites the stack below the caller, where a frame that has returned kept its locals. */
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static void scribble_stack(void) {
    volatile unsigned char junk[32768];
    for (size_t i = 0; i < sizeof junk; i++) junk[i] = 0xa5u;
}

static int has_prefix_n(const char *s, const char *prefix) {
    return s && strncmp(s, prefix, strlen(prefix)) == 0;
}

/* A transport that answers later, as NkAchTransport allows ("now or later"): each request waits
 * until the test delivers an answer to it. */
typedef struct Pending {
    NkAchDone done;
    void *done_ctx;
    char post[512];
} Pending;

typedef struct Deferred {
    int count;
    Pending q[8];
} Deferred;

static void deferred_transport(void *ctx, const NkAchRequest *req, NkAchDone done, void *done_ctx) {
    Deferred *d = (Deferred *)ctx;
    if (d->count == 8) {
        NkAchResponse r = {"", 0u, NK_ACH_HTTP_CLIENT_ERROR};
        done(&r, done_ctx);
        return;
    }
    Pending *p = &d->q[d->count++];
    p->done = done;
    p->done_ctx = done_ctx;
    snprintf(p->post, sizeof p->post, "%s", req->post_data ? req->post_data : "");
}

/* Answers the oldest waiting request whose post data starts with prefix with body_length bytes of
 * body. False when none waits. */
static int deliver_n(Deferred *d, const char *prefix, int http_status, const char *body,
                     size_t body_length) {
    for (int i = 0; i < d->count; i++) {
        if (!starts_with(d->q[i].post, prefix)) continue;
        const Pending p = d->q[i];
        memmove(&d->q[i], &d->q[i + 1], (size_t)(d->count - i - 1) * sizeof d->q[0]);
        d->count--;
        NkAchResponse r = {body, body_length, http_status};
        p.done(&r, p.done_ctx);
        return 1;
    }
    return 0;
}

static int deliver(Deferred *d, const char *prefix, int http_status, const char *body) {
    return deliver_n(d, prefix, http_status, body, strlen(body));
}

/* Answers every waiting request as a client error, so nothing is left in flight. */
static void drain(Deferred *d) {
    while (d->count > 0) {
        const Pending p = d->q[0];
        memmove(&d->q[0], &d->q[1], (size_t)(d->count - 1) * sizeof d->q[0]);
        d->count--;
        NkAchResponse r = {"", 0u, NK_ACH_HTTP_CLIENT_ERROR};
        p.done(&r, p.done_ctx);
    }
}

static int count_events(const NkAchEvent *ev, size_t n, NkAchEventKind kind) {
    int c = 0;
    for (size_t i = 0; i < n; i++)
        if (ev[i].kind == kind) c++;
    return c;
}

static char g_log_award[160];
static void RC_CCONV award_log(const char *message, const rc_client_t *client) {
    (void)client;
    if (message && starts_with(message, "Awarded achievement "))
        snprintf(g_log_award, sizeof g_log_award, "%s", message);
}

static int find_request(const Fake *f, const char *prefix) {
    for (int i = 0; i < f->requests && i < 16; i++)
        if (starts_with(f->log[i], prefix)) return i;
    return -1;
}

static size_t take(NkAch *ach, NkAchEvent *ev, size_t max) { return nk_ach_take_events(ach, ev, max); }

static int has_event(const NkAchEvent *ev, size_t n, NkAchEventKind kind) {
    for (size_t i = 0; i < n; i++)
        if (ev[i].kind == kind) return (int)i;
    return -1;
}

/* ---- tests ------------------------------------------------------------------------------ */

static void test_url_gate(void) {
    CHECK(nk_ach_url_allowed("https://retroachievements.org/dorequest.php"), "RA server");
    static const char *refused[] = {
        "http://retroachievements.org/dorequest.php",
        "https://retroachievements.org.example.net/dorequest.php",
        "https://retroachievements.org:8443/dorequest.php",
        "https://user@retroachievements.org/dorequest.php",
        "https://example.net/?https://retroachievements.org/",
        "https://media.retroachievements.org/Badge/00001.png",
        "https://RETROACHIEVEMENTS.ORG/dorequest.php",
        "https://retroachievements.org",
        "",
    };
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++)
        CHECK(!nk_ach_url_allowed(refused[i]), "refuses %s", refused[i]);
    CHECK(!nk_ach_url_allowed(NULL), "refuses NULL");
}

/* #4759: the one request "Check online features" sends: a look-up that names no account, no
 * token and no game of the user's, and what counts as an answer to it. */
static void test_check_request(void) {
    char url[256], post[96], type[64], small[8];
    CHECK(nk_ach_check_request(url, sizeof url, post, sizeof post, type, sizeof type),
          "the check's request is built");
    CHECK(strcmp(url, "https://retroachievements.org/dorequest.php") == 0, "its URL (%s)", url);
    CHECK(strcmp(post, "r=gameid&m=00000000000000000000000000000000") == 0, "its form (%s)", post);
    CHECK(strcmp(type, "application/x-www-form-urlencoded") == 0, "its content type (%s)", type);
    CHECK(!nk_ach_check_request(url, sizeof url, small, sizeof small, type, sizeof type),
          "a form that does not fit is refused");
    static const char none[] = "{\"Success\":true,\"GameID\":0}";
    static const char no[] = "{\"Success\":false,\"Error\":\"Maintenance\"}";
    static const char page[] = "<!DOCTYPE html><title>Sign in to this network</title>";
    CHECK(nk_ach_check_answer_ok(none, sizeof none - 1u, 200), "no such game is an answer");
    CHECK(!nk_ach_check_answer_ok(none, sizeof none - 1u, 503), "an HTTP error is not");
    CHECK(!nk_ach_check_answer_ok(no, sizeof no - 1u, 200), "a refusal is not");
    CHECK(!nk_ach_check_answer_ok(page, sizeof page - 1u, 200), "a web page is not");
    CHECK(!nk_ach_check_answer_ok(NULL, 0u, 200), "nothing is not");
}

static void test_psp_disc_hash(void) {
    static const uint8_t sfo[] = "synthetic PARAM.SFO bytes";
    static const uint8_t eboot[] = "synthetic EBOOT.BIN bytes";
    char path[512] = "";
    char actual[33] = "";
    md5_state_t md5;
    md5_byte_t digest[16];
    static const char hex[] = "0123456789abcdef";
    char expected[33];
    CHECK(write_synthetic_psp_iso(path, sizeof path, sfo, sizeof sfo - 1u,
                                  eboot, sizeof eboot - 1u),
          "write the synthetic PSP ISO fixture");
    if (!path[0]) return;
    md5_init(&md5);
    md5_append(&md5, sfo, (int)(sizeof sfo - 1u));
    md5_append(&md5, eboot, (int)(sizeof eboot - 1u));
    md5_finish(&md5, digest);
    for (size_t i = 0; i < sizeof digest; i++) {
        expected[i * 2u] = hex[digest[i] >> 4];
        expected[i * 2u + 1u] = hex[digest[i] & 15u];
    }
    expected[32] = '\0';
    CHECK(nk_ach_psp_hash_iso(path, actual), "hash the synthetic PSP disc");
    CHECK(strcmp(actual, expected) == 0, "PSP hash order and MD5 (%s != %s)", actual, expected);
}

static void test_memory_map(uint8_t *ram) {
    /* The map the bridge relies on: RA 0..0x03FFFFFF is guest 0x08000000.. in one piece. */
    const rc_memory_regions_t *regions = rc_console_memory_regions(NK_ACH_CONSOLE_PSP);
    CHECK(regions && regions->num_regions == 3u, "the PSP map has three regions");
    if (regions) {
        uint32_t next = 0u;
        for (uint32_t i = 0; i < regions->num_regions; i++) {
            CHECK(regions->region[i].start_address == next, "region %u starts where the last ended", i);
            CHECK(regions->region[i].real_address == 0x08000000u + regions->region[i].start_address,
                  "region %u is guest 0x08000000 + its RA address", i);
            next = regions->region[i].end_address + 1u;
        }
        CHECK(next == 0x04000000u, "the map ends at RA 0x04000000");
    }

    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    uint8_t buf[8];
    ram[ACH_ADDR] = 0x5a;
    CHECK(nk_ach_read_memory(&mem, 0x00800000u + ACH_ADDR, buf, 1u) == 1u && buf[0] == 0x5a,
          "RA 0x00800100 is guest 0x08800100");
    /* Kernel RAM (RA below 0x00800000) and extended RAM are outside this span: nothing read. */
    CHECK(nk_ach_read_memory(&mem, 0x00000000u, buf, 4u) == 0u, "kernel RAM is outside the span");
    CHECK(nk_ach_read_memory(&mem, 0x007ffffcu, buf, 8u) == 0u, "a read starting below the span");
    CHECK(nk_ach_read_memory(&mem, 0x02000000u, buf, 4u) == 0u, "extended RAM is outside the span");
    CHECK(nk_ach_read_memory(&mem, 0x04000000u, buf, 4u) == 0u, "past the map");
    CHECK(nk_ach_read_memory(&mem, 0xfffffffcu, buf, 4u) == 0u, "the top of the address space");
    /* A read that runs off the end of the span stops there. */
    memset(buf, 0xee, sizeof buf);
    ram[USER_RAM_SIZE - 2u] = 1;
    ram[USER_RAM_SIZE - 1u] = 2;
    CHECK(nk_ach_read_memory(&mem, 0x00800000u + USER_RAM_SIZE - 2u, buf, 4u) == 2u &&
              buf[0] == 1 && buf[1] == 2 && buf[2] == 0xee,
          "a read at the end of the span stops at its last byte");
    /* A span shorter than the buffer behind it: a read past the span's end must read nothing even
     * though the bytes there exist. */
    const NkAchMemory small = {ram, USER_RAM, 0x1000u};
    CHECK(nk_ach_read_memory(&small, 0x00800000u + 0x1010u, buf, 4u) == 0u,
          "a read past the span's end reads nothing");
    CHECK(nk_ach_read_memory(&small, 0x00800000u + 0x0ffeu, buf, 4u) == 2u,
          "a read across the span's end stops at it");
    /* The regions are one run of guest memory: a read across RA 0x00800000 (kernel RAM into user
     * RAM) is whole when the span covers both sides. */
    const NkAchMemory across = {ram, 0x087ff000u, 0x2000u};
    ram[0xffeu] = 0x11;
    ram[0x1001u] = 0x44;
    CHECK(nk_ach_read_memory(&across, 0x007ffffeu, buf, 4u) == 4u && buf[0] == 0x11 && buf[3] == 0x44,
          "a read across a region boundary is whole");
    const NkAchMemory top = {ram, 0x0bfff000u, 0x2000u};
    CHECK(nk_ach_read_memory(&top, 0x03fffffeu, buf, 4u) == 2u, "a read stops at the end of the map");
    const NkAchMemory none = {NULL, USER_RAM, USER_RAM_SIZE};
    CHECK(nk_ach_read_memory(&none, 0x00800000u, buf, 1u) == 0u, "no memory, nothing read");
}

/* rc_client pointed at another host: the gate refuses every request before the transport. */
static void test_other_host_is_refused(uint8_t *ram) {
    static const char *hosts[] = {"https://example.net", "http://retroachievements.org",
                                  "https://retroachievements.org.example.net"};
    for (size_t i = 0; i < sizeof hosts / sizeof hosts[0]; i++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
        NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
        CHECK(ach != NULL && nk_ach_rc_client(ach) != NULL, "create");
        if (!ach) return;
        rc_client_set_host(nk_ach_rc_client(ach), hosts[i]);
        CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
        NkAchEvent ev[8];
        const size_t n = take(ach, ev, 8);
        const int failed = has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED);
        CHECK(failed >= 0, "login to %s fails", hosts[i]);
        CHECK(fake.requests == 0, "nothing reached the transport for %s (%d requests)", hosts[i],
              fake.requests);
        if (failed >= 0)
            CHECK(strstr(ev[failed].message, "not a RetroAchievements server") != NULL,
                  "the gate refused %s: %s", hosts[i], ev[failed].message);
        CHECK(!nk_ach_logged_in(ach), "not logged in");
        nk_ach_destroy(ach);
    }
    CHECK(nk_ach_rc_client(NULL) == NULL, "no client without a bridge");
}

/* No transport: rc_client's requests are refused before anything is sent. */
static void test_no_transport_sends_nothing(uint8_t *ram) {
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, NULL, NULL);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(!nk_ach_hardcore(ach), "Casual Mode");
    CHECK(!nk_ach_begin_login(ach, "", "TOKEN"), "an empty name is refused");
    CHECK(!nk_ach_begin_login(ach, "Player", NULL), "a missing token is refused");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    NkAchEvent ev[8];
    const size_t n = take(ach, ev, 8);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) >= 0, "login fails with no transport");
    CHECK(!nk_ach_logged_in(ach), "not logged in");
    nk_ach_destroy(ach);
}

static void test_login_load_unlock(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];

    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int login = has_event(ev, n, NK_ACH_EVENT_LOGIN_OK);
    CHECK(login >= 0, "login succeeds");
    if (login >= 0) CHECK(strcmp(ev[login].title, "Player") == 0, "display name %s", ev[login].title);
    CHECK(nk_ach_logged_in(ach), "logged in");
    const int lr = find_request(&fake, "r=login2&");
    CHECK(lr >= 0 && strstr(fake.log[lr], "u=Player") && strstr(fake.log[lr], "t=TOKEN") &&
              !strstr(fake.log[lr], "p="),
          "login sends the name and token, never a password: %s", lr >= 0 ? fake.log[lr] : "");

    CHECK(!nk_ach_begin_load_game(ach, "0123456789ABCDEF0123456789ABCDEF"), "upper-case hash");
    CHECK(!nk_ach_begin_load_game(ach, "0123"), "short hash");
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int loaded = has_event(ev, n, NK_ACH_EVENT_GAME_LOADED);
    CHECK(loaded >= 0, "game loads");
    if (loaded >= 0)
        CHECK(ev[loaded].id == 1234u && ev[loaded].count == 2u && ev[loaded].points == 0u,
              "game 1234 with two achievements, counted apart from points (id %u, count %u, "
              "points %u)", ev[loaded].id, ev[loaded].count, ev[loaded].points);
    CHECK(nk_ach_game_loaded(ach), "game loaded");
    NkAchAchievement list[4];
    size_t achievement_total = 0u;
    const size_t achievement_count = nk_ach_copy_achievement_list(
        ach, list, sizeof list / sizeof list[0], &achievement_total);
    CHECK(achievement_count == 2u && achievement_total == 2u,
          "the player can copy the core achievement list (%u copied, %u total)",
          (unsigned)achievement_count, (unsigned)achievement_total);
    bool found_five = false;
    for (size_t i = 0u; i < achievement_count; i++)
        if (strcmp(list[i].title, "Five") == 0 && list[i].points == 5u) found_five = true;
    CHECK(found_five, "the core list includes the synthetic achievement title and points");
    /* 5502 reads kernel RAM, outside the span. rc_client reads every address once when it
     * activates the set, turns 5502 off, and the user is told, before GAME_LOADED. */
    const int disabled = has_event(ev, n, NK_ACH_EVENT_DISABLED);
    CHECK(disabled >= 0 && disabled < loaded, "an achievement that cannot read its memory is reported");
    if (disabled >= 0)
        CHECK(ev[disabled].id == 5502u &&
                  strcmp(ev[disabled].message, "its memory cannot be read") == 0,
              "DISABLED names 5502 in the bridge's words, not rc_client's note with the "
              "address (got %u: %s)", ev[disabled].id, ev[disabled].message);
    const int sets = find_request(&fake, "r=achievementsets&");
    CHECK(sets >= 0 && strstr(fake.log[sets], "m=" HASH), "the hash identifies the game");
    const int session = find_request(&fake, "r=startsession&");
    CHECK(session >= 0 && strstr(fake.log[session], "&h=0"), "the session is Casual Mode (h=0): %s",
          session >= 0 ? fake.log[session] : "");

    /* The achievement must be seen false before it can trigger. */
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) < 0, "no unlock while the byte reads 0");
    CHECK(has_event(ev, n, NK_ACH_EVENT_DISABLED) < 0, "an achievement is reported off once");
    CHECK(find_request(&fake, "r=awardachievement&") < 0, "no award request yet");

    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
    CHECK(unlocked >= 0, "the achievement unlocks when guest 0x08800100 reads 5");
    if (unlocked >= 0)
        CHECK(ev[unlocked].id == 5501u && ev[unlocked].points == 5u &&
                  strcmp(ev[unlocked].title, "Five") == 0,
              "unlock 5501 Five 5 (got %u %s %u)", ev[unlocked].id, ev[unlocked].title,
              ev[unlocked].points);
    const int award = find_request(&fake, "r=awardachievement&");
    CHECK(award >= 0 && strstr(fake.log[award], "a=5501") && strstr(fake.log[award], "&h=0"),
          "a Casual Mode award for 5501 is sent: %s", award >= 0 ? fake.log[award] : "");
    CHECK(!nk_ach_hardcore(ach), "still Casual Mode");
    nk_ach_destroy(ach);
}

/* The tag of the fake server's account, as a queue file names it. */
static const char *player_tag(void) {
    static char tag[NK_ACH_ACCOUNT_TAG_SIZE];
    if (!tag[0]) (void)nk_ach_account_tag("Player", tag);
    return tag;
}

/* An award that cannot reach the server stays pending: rc_client reports a disconnect. */
static void test_award_offline_is_pending(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_RETRY;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    nk_ach_begin_login(ach, "Player", "TOKEN");
    nk_ach_begin_load_game(ach, HASH);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) >= 0, "the unlock is still shown");
    CHECK(has_event(ev, n, NK_ACH_EVENT_DISCONNECTED) >= 0, "the award is pending");
    CHECK(has_event(ev, n, NK_ACH_EVENT_SERVER_ERROR) < 0, "a retry is not a server error");

    NkAchPendingUnlock queued;
    memset(&queued, 0, sizeof queued);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "the unlock is in the token-free queue");
    CHECK(nk_ach_copy_pending_unlocks(ach, &queued, 1u) == 1u,
          "copy the owner-persistable unlock record");
    CHECK(queued.achievement_id == 5501u && strcmp(queued.game_hash, HASH) == 0,
          "the queue holds the game hash and achievement id, not a request body");
    nk_ach_destroy(ach);

    Fake online;
    memset(&online, 0, sizeof online);
    online.award_status = 200;
    NkAch *restored = nk_ach_create(&mem, fake_transport, &online);
    CHECK(restored != NULL, "create the restored client");
    if (restored) {
        CHECK(nk_ach_restore_pending_unlock(restored, &queued, player_tag()),
              "restore the owner-persisted unlock record");
        CHECK(nk_ach_begin_login(restored, "Player", "TOKEN"), "restored login starts");
        nk_ach_replay_pending_unlocks(restored, 1000u);
        CHECK(find_request(&online, "r=awardachievement&") >= 0,
              "the restored unlock is submitted through rcheevos' request builder");
        const int award = find_request(&online, "r=awardachievement&");
        CHECK(award >= 0 && strstr(online.log[award], "t=TOKEN") &&
                  strstr(online.log[award], "a=5501") && strstr(online.log[award], "m=" HASH),
              "the replay uses the current OS token and the original game hash");
        CHECK(nk_ach_pending_unlock_count(restored) == 0u,
              "a successful replay removes the stored record");
        NkAchEvent restored_events[NK_ACH_EVENT_QUEUE];
        const size_t restored_count = take(restored, restored_events, NK_ACH_EVENT_QUEUE);
        CHECK(has_event(restored_events, restored_count, NK_ACH_EVENT_RECONNECTED) >= 0,
              "the player is told when the persisted queue is synchronized");
        nk_ach_destroy(restored);
    }
}

static NkAchPendingUnlock saved_unlock(uint32_t id) {
    NkAchPendingUnlock unlock;
    memset(&unlock, 0, sizeof unlock);
    snprintf(unlock.game_hash, sizeof unlock.game_hash, "%s", HASH);
    unlock.achievement_id = id;
    unlock.unlocked_at_utc = 1700000000u;
    return unlock;
}

/* Sign out, then another account signs in: the queue was the first account's, so nothing of it
 * is awarded to the new one. */
static void test_sign_out_discards_saved_unlocks(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()),
          "restore the first account's record");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the first account signs in");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_sign_out(ach) == 1u, "sign-out reports the one record it discarded");
    CHECK(!nk_ach_logged_in(ach), "signed out");
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "sign-out leaves no saved unlock");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) >= 0,
          "the player is told to rewrite the queue file");
    fake.login_user = "Other";
    CHECK(nk_ach_begin_login(ach, "Other", "TOKEN2"), "another account signs in");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    nk_ach_replay_pending_unlocks(ach, 40000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 0,
          "the first account's unlock is not awarded to the next account (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));
    CHECK(nk_ach_sign_out(ach) == 0u, "nothing left to discard");
    CHECK(nk_ach_sign_out(NULL) == 0u, "no bridge, nothing discarded");
    nk_ach_destroy(ach);

    /* The switch turned off (nk_ach_logout) keeps the records: the stored credential stays. */
    NkAch *kept = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(kept != NULL, "create");
    if (!kept) return;
    CHECK(nk_ach_restore_pending_unlock(kept, &saved, player_tag()), "restore");
    nk_ach_logout(kept);
    CHECK(nk_ach_pending_unlock_count(kept) == 1u, "logout keeps the saved unlock");
    nk_ach_destroy(kept);
}

/* An unlock the server refuses by its own error leaves the queue and is reported; the records
 * behind it are still sent. */
static void test_refused_saved_unlock_does_not_hold_the_queue(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.refuse_award = "a=7001&";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    const NkAchPendingUnlock refused = saved_unlock(7001u);
    const NkAchPendingUnlock good = saved_unlock(5501u);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_restore_pending_unlock(ach, &refused, player_tag()) &&
              nk_ach_restore_pending_unlock(ach, &good, player_tag()), "restore two records");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

    nk_ach_replay_pending_unlocks(ach, 1000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 1, "the first record is sent");
    CHECK(nk_ach_pending_unlock_count(ach) == 1u,
          "the refused record left the queue (%u left)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int told = has_event(ev, n, NK_ACH_EVENT_UNLOCK_REFUSED);
    CHECK(told >= 0, "the refusal is reported");
    if (told >= 0)
        CHECK(ev[told].id == 7001u && strcmp(ev[told].message, "Unknown achievement") == 0,
              "UNLOCK_REFUSED names 7001 and the server's error (got %u: %s)", ev[told].id,
              ev[told].message);
    CHECK(has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) >= 0, "the queue file is rewritten");

    nk_ach_replay_pending_unlocks(ach, 1001u);
    const int award = count_requests(&fake, "r=awardachievement&");
    CHECK(award == 2 && strstr(fake.log[fake.requests - 1], "a=5501&") != NULL,
          "the record behind it is sent next, with no 30 s wait (%d award requests)", award);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "the queue is empty");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_RECONNECTED) >= 0, "the player is told the queue is sent");
    nk_ach_replay_pending_unlocks(ach, 40000u);
    nk_ach_replay_pending_unlocks(ach, 80000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 2,
          "the refused unlock is never sent again (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));
    nk_ach_destroy(ach);
}

/* #5693: one game's saved unlocks are dropped unsent and the other game's are sent. One already on
 * its way is left to its answer; with no definite answer the next call drops it. */
static void test_saved_unlocks_of_one_game_are_dropped(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchPendingUnlock first = saved_unlock(7001u);
    NkAchPendingUnlock last = saved_unlock(7002u);
    snprintf(first.game_hash, sizeof first.game_hash, "%s", HASH2);
    snprintf(last.game_hash, sizeof last.game_hash, "%s", HASH2);
    const NkAchPendingUnlock good = saved_unlock(5501u);
    NkAchPendingUnlock left[3];
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_restore_pending_unlock(ach, &first, player_tag()) &&
              nk_ach_restore_pending_unlock(ach, &good, player_tag()) &&
              nk_ach_restore_pending_unlock(ach, &last, player_tag()), "restore three records");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

    CHECK(nk_ach_drop_pending_game(ach, "not a hash") == 0u &&
              nk_ach_drop_pending_game(ach, NULL) == 0u &&
              nk_ach_drop_pending_game(ach, "00112233445566778899aabbccddeeff") == 0u &&
              nk_ach_pending_unlock_count(ach) == 3u, "no such game drops nothing");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) < 0, "and the file is left alone");

    CHECK(nk_ach_drop_pending_game(ach, HASH2) == 2u, "both records of the game go");
    CHECK(nk_ach_copy_pending_unlocks(ach, left, 3u) == 1u && left[0].achievement_id == 5501u &&
              strcmp(left[0].game_hash, HASH) == 0, "the other game's record stays");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) >= 0, "the queue file is rewritten");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    nk_ach_replay_pending_unlocks(ach, 40000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 1 &&
              strstr(fake.log[fake.requests - 1], "a=5501&") != NULL,
          "only the other game's unlock is sent (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));

    CHECK(nk_ach_restore_pending_unlock(ach, &first, player_tag()), "restore one again");
    fake.defer = true;
    nk_ach_replay_pending_unlocks(ach, 80000u);
    NkAchDone done = fake.deferred_done;
    fake.deferred_done = NULL;
    fake.defer = false;
    CHECK(done != NULL, "it is on its way");
    CHECK(nk_ach_drop_pending_game(ach, HASH2) == 0u &&
              nk_ach_pending_unlock_count(ach) == 1u, "one on its way is not called dropped");
    const NkAchResponse busy = {"", 0u, 503};
    if (done) done(&busy, fake.deferred_ctx);
    CHECK(nk_ach_drop_pending_game(ach, HASH2) == 1u &&
              nk_ach_pending_unlock_count(ach) == 0u, "with no definite answer it goes next time");
    nk_ach_destroy(ach);
}

/* The player looks at the records right before each send (#5693), so nk_ach_replay_due has to be
 * true whenever one goes out: at once after a definite answer, and at once when the last answer took
 * longer than the 30 seconds between two tries. */
static void test_saved_unlock_due_whenever_one_is_sent(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    const NkAchPendingUnlock good = saved_unlock(5501u);
    NkAchPendingUnlock wrong = saved_unlock(7001u);
    snprintf(wrong.game_hash, sizeof wrong.game_hash, "%s", HASH2);
    CHECK(!nk_ach_replay_due(NULL, 1000u) && !nk_ach_replay_due(ach, 1000u), "nothing waits");
    CHECK(nk_ach_restore_pending_unlock(ach, &good, player_tag()) &&
              nk_ach_restore_pending_unlock(ach, &wrong, player_tag()), "restore two records");
    CHECK(!nk_ach_replay_due(ach, 1000u), "nobody is signed in");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");

    CHECK(nk_ach_replay_due(ach, 1000u) && nk_ach_replay_due(ach, 1000u) &&
              count_requests(&fake, "r=awardachievement&") == 0, "due, and asking sends nothing");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 1 && nk_ach_replay_due(ach, 1001u),
          "after an award the next record is due at once");
    fake.award_status = 503;
    fake.award_body = "";
    nk_ach_replay_pending_unlocks(ach, 10000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 2 && !nk_ach_replay_due(ach, 39999u) &&
              nk_ach_replay_due(ach, 40000u), "with no definite answer it is due 30 s later");

    fake.defer = true;
    nk_ach_replay_pending_unlocks(ach, 40000u);
    NkAchDone done = fake.deferred_done;
    fake.deferred_done = NULL;
    fake.defer = false;
    CHECK(done != NULL && !nk_ach_replay_due(ach, 85000u), "one on its way: no other is due");
    const NkAchResponse busy = {"", 0u, 503};
    if (done) done(&busy, fake.deferred_ctx);
    CHECK(nk_ach_replay_due(ach, 85000u), "an answer after 45 s: due at once");
    CHECK(nk_ach_drop_pending_game(ach, HASH2) == 1u && !nk_ach_replay_due(ach, 85000u),
          "looked at and dropped, nothing is left to send");
    const int sent = count_requests(&fake, "r=awardachievement&");
    nk_ach_replay_pending_unlocks(ach, 85000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == sent, "and nothing is sent");
    nk_ach_destroy(ach);
}

/* No definite answer: the record waits 30 seconds. A refused account: every record waits for
 * the next sign-in, and nothing is sent until then. */
static void test_saved_unlock_waits_for_the_server_and_the_account(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 503;
    fake.award_body = "";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    nk_ach_replay_pending_unlocks(ach, 30999u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 1 &&
              nk_ach_pending_unlock_count(ach) == 1u,
          "a 503 keeps the record and is not retried inside 30 s");
    nk_ach_replay_pending_unlocks(ach, 31000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 2, "it is retried after 30 s");

    fake.award_status = 401;
    fake.award_body = k_bad_account;
    nk_ach_replay_pending_unlocks(ach, 70000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 3 &&
              nk_ach_pending_unlock_count(ach) == 1u,
          "a refused account keeps the record");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    nk_ach_replay_pending_unlocks(ach, 110000u);
    nk_ach_replay_pending_unlocks(ach, 150000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 3,
          "nothing more is sent until the next sign-in (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCK_REFUSED) < 0, "the record was not dropped");

    fake.award_status = 200;
    fake.award_body = NULL;
    nk_ach_logout(ach);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "ending the session keeps the record");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the next sign-in");
    nk_ach_replay_pending_unlocks(ach, 150001u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 4 &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "the record is sent after the next sign-in");
    nk_ach_destroy(ach);
}

/* ---- the queue's owner ---------------------------------------------------------------- */

/* A queue belongs to one account. Records another account left are never sent with this
 * account's token: they are discarded, and the player is told how many. */
static void test_saved_unlocks_go_only_to_their_account(uint8_t *ram) {
    char player[NK_ACH_ACCOUNT_TAG_SIZE], lower[NK_ACH_ACCOUNT_TAG_SIZE];
    char other[NK_ACH_ACCOUNT_TAG_SIZE], none[NK_ACH_ACCOUNT_TAG_SIZE];
    CHECK(nk_ach_account_tag("Player", player) && nk_ach_account_tag("pLAYER", lower) &&
              nk_ach_account_tag("Other", other), "account tags");
    CHECK(strlen(player) == 32u && strcmp(player, lower) == 0,
          "one account, whatever the case of its name (%s, %s)", player, lower);
    CHECK(strcmp(player, other) != 0, "two accounts, two tags");
    CHECK(strstr(player, "layer") == NULL, "the tag does not spell the name");
    CHECK(!nk_ach_account_tag("", none) && !nk_ach_account_tag(NULL, none), "no name, no tag");

    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.login_user = "Other";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    const NkAchPendingUnlock first = saved_unlock(5501u);
    const NkAchPendingUnlock second = saved_unlock(5502u);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    char owner[NK_ACH_ACCOUNT_TAG_SIZE];
    CHECK(!nk_ach_copy_pending_owner(ach, owner), "an empty queue has no owner");
    CHECK(!nk_ach_restore_pending_unlock(ach, &first, NULL) &&
              !nk_ach_restore_pending_unlock(ach, &first, "Player") &&
              nk_ach_pending_unlock_count(ach) == 0u, "a record needs its owner's tag");
    CHECK(nk_ach_restore_pending_unlock(ach, &first, player), "restore Player's record");
    CHECK(!nk_ach_restore_pending_unlock(ach, &second, other) &&
              nk_ach_pending_unlock_count(ach) == 1u,
          "another account's record does not join Player's queue");
    CHECK(nk_ach_restore_pending_unlock(ach, &second, player), "restore Player's second record");
    CHECK(nk_ach_copy_pending_owner(ach, owner) && strcmp(owner, player) == 0,
          "the queue is Player's");

    /* Other signs in with Player's records still saved (no Sign out came between). */
    CHECK(nk_ach_begin_login(ach, "Other", "TOKEN2"), "Other signs in");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    nk_ach_replay_pending_unlocks(ach, 40000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 0,
          "Player's unlocks are not sent with Other's token (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "they left the queue");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int told = has_event(ev, n, NK_ACH_EVENT_UNLOCKS_DISCARDED);
    CHECK(told >= 0 && has_event(ev, n, NK_ACH_EVENT_LOGIN_OK) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) >= 0,
          "the player is told, and told to rewrite the file");
    if (told >= 0) CHECK(ev[told].count == 2u, "two records discarded (got %u)", ev[told].count);

    /* A record restored while Other is signed in fares the same. */
    CHECK(nk_ach_restore_pending_unlock(ach, &first, player), "a late restore is accepted");
    nk_ach_replay_pending_unlocks(ach, 80000u);
    CHECK(count_requests(&fake, "r=awardachievement&") == 0 &&
              nk_ach_pending_unlock_count(ach) == 0u, "and discarded, unsent");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKS_DISCARDED) >= 0, "and reported");
    nk_ach_destroy(ach);
}

/* ---- the queue file ------------------------------------------------------------------- */

static void queue_path(char *path, size_t path_size, const char *name) {
#ifdef _WIN32
    const char separator = '\\';
#else
    const char separator = '/';
#endif
    snprintf(path, path_size, "%s%c%s", SR_SELFTEST_BUILD_ROOT, separator, name);
}

static bool write_bytes(const char *path, const uint8_t *bytes, size_t size) {
    FILE *file = fopen(path, "wb");
    if (!file) return false;
    const bool wrote = fwrite(bytes, 1u, size, file) == size;
    return fclose(file) == 0 && wrote;
}

static size_t read_bytes(const char *path, uint8_t *out, size_t max) {
    FILE *file = fopen(path, "rb");
    if (!file) return 0u;
    const size_t size = fread(out, 1u, max, file);
    fclose(file);
    return size;
}

static void put_le(uint8_t *out, uint64_t value, unsigned bytes) {
    for (unsigned i = 0u; i < bytes; i++) out[i] = (uint8_t)(value >> (8u * i));
}

/* A version 1 file, as the first, unreleased builds of this feature wrote it: no owner. */
static size_t old_queue_file(uint8_t *out, const NkAchPendingUnlock *records, uint32_t count) {
    memcpy(out, "NKRAQ001", 8u);
    put_le(out + 8u, 1u, 4u);
    put_le(out + 12u, count, 4u);
    for (uint32_t i = 0u; i < count; i++) {
        uint8_t *record = out + 16u + i * 44u;
        memcpy(record, records[i].game_hash, 32u);
        put_le(record + 32u, records[i].achievement_id, 4u);
        put_le(record + 36u, records[i].unlocked_at_utc, 8u);
    }
    return 16u + (size_t)count * 44u;
}

/* A version 2 file of Player's, in the format nk_achievements.h gives. */
static size_t queue_file(uint8_t *out, const NkAchPendingUnlock *records, uint32_t count) {
    memcpy(out, "NKRAQ001", 8u);
    put_le(out + 8u, 2u, 4u);
    put_le(out + 12u, count, 4u);
    memcpy(out + 16u, player_tag(), 32u);
    for (uint32_t i = 0u; i < count; i++) {
        uint8_t *record = out + 48u + i * 44u;
        memcpy(record, records[i].game_hash, 32u);
        put_le(record + 32u, records[i].achievement_id, 4u);
        put_le(record + 36u, records[i].unlocked_at_utc, 8u);
    }
    return 48u + (size_t)count * 44u;
}

static void remove_queue_files(const char *path) {
    char name[NK_MAX_PATH];
    (void)nk_remove_utf8(path);
    snprintf(name, sizeof name, "%s.tmp", path);
    (void)nk_remove_utf8(name);
    snprintf(name, sizeof name, "%s.unreadable", path);
    (void)nk_remove_utf8(name);
    for (unsigned n = 2u; n <= 99u; n++) {
        snprintf(name, sizeof name, "%s.unreadable.%u", path, n);
        (void)nk_remove_utf8(name);
    }
}

/* What one session saves, the next one loads, with its owner; only the owner sends it. */
static void test_queue_file_names_its_account(uint8_t *ram) {
    char path[NK_MAX_PATH];
    queue_path(path, sizeof path, "ra-queue-selftest.bin");
    remove_queue_files(path);
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAchQueueLoad report;
    uint8_t bytes[256];

    NkAch *writer = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(writer != NULL, "create");
    if (!writer) return;
    CHECK(nk_ach_load_queue_file(writer, path, &report) && report.loaded == 0u &&
              !report.unreadable, "no file is an empty queue, not an error");
    CHECK(nk_ach_save_queue_file(writer, path), "save an empty queue");
    CHECK(read_bytes(path, bytes, sizeof bytes) == 48u && bytes[8] == 2u && bytes[12] == 0u &&
              memcmp(bytes + 16u, "00000000000000000000000000000000", 32u) == 0,
          "an empty queue file: version 2, no record, no owner");
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    CHECK(nk_ach_restore_pending_unlock(writer, &saved, player_tag()), "queue one record");
    CHECK(nk_ach_save_queue_file(writer, path), "save it");
    nk_ach_destroy(writer);
    CHECK(read_bytes(path, bytes, sizeof bytes) == 92u && memcmp(bytes, "NKRAQ001", 8u) == 0 &&
              bytes[8] == 2u && bytes[12] == 1u && memcmp(bytes + 16u, player_tag(), 32u) == 0 &&
              memcmp(bytes + 48u, HASH, 32u) == 0 && bytes[80] == 0x7du && bytes[81] == 0x15u,
          "the file: header, the owner's tag, then the record");
    for (size_t i = 0u; i + 6u <= 92u; i++)
        CHECK(memcmp(bytes + i, "Player", 6u) != 0 && memcmp(bytes + i, "TOKEN", 5u) != 0,
              "the file holds neither the account name nor a token");

    NkAch *reader = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(reader != NULL, "create");
    if (!reader) return;
    char owner[NK_ACH_ACCOUNT_TAG_SIZE];
    CHECK(nk_ach_load_queue_file(reader, path, &report) && report.loaded == 1u &&
              !report.unreadable &&
              !report.save_blocked, "the next session loads it");
    CHECK(nk_ach_copy_pending_owner(reader, owner) && strcmp(owner, player_tag()) == 0,
          "with its owner");
    CHECK(!nk_ach_load_queue_file(reader, path, &report) && report.save_blocked,
          "a second load into a queue that holds records is refused");
    CHECK(!nk_ach_save_queue_file(reader, path), "and the file is then left as it is");
    nk_ach_destroy(reader);

    /* Another account's session: the file's records are not sent, and it is told. */
    NkAch *stranger = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(stranger != NULL, "create");
    if (!stranger) return;
    fake.login_user = "Other";
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_load_queue_file(stranger, path, &report) && report.loaded == 1u, "load");
    CHECK(nk_ach_begin_login(stranger, "Other", "TOKEN2"), "Other signs in");
    nk_ach_replay_pending_unlocks(stranger, 1000u);
    size_t n = take(stranger, ev, NK_ACH_EVENT_QUEUE);
    CHECK(count_requests(&fake, "r=awardachievement&") == 0 &&
              has_event(ev, n, NK_ACH_EVENT_UNLOCKS_DISCARDED) >= 0,
          "a queue file of another account is discarded, reported and not sent");
    CHECK(nk_ach_save_queue_file(stranger, path) &&
              read_bytes(path, bytes, sizeof bytes) == 48u, "the file is rewritten empty");
    nk_ach_destroy(stranger);
    remove_queue_files(path);
}

/* RetroAchievements' trigger logic (each achievement's MemAddr, the addresses and conditions it
 * reads) stays in rc_client's memory. With the set loaded, one achievement turned off for
 * reading outside the span and one unlock saved while offline, nothing the bridge hands out
 * names it: no event text, and the unlock queue file, the one file the bridge writes, holds its
 * header and the record (hash, id, time) byte for byte. */
static bool bytes_contain(const uint8_t *bytes, size_t size, const char *text) {
    const size_t length = strlen(text);
    for (size_t i = 0u; length <= size && i <= size - length; i++)
        if (memcmp(bytes + i, text, length) == 0) return true;
    return false;
}

static size_t text_length(const char *text, size_t size) {
    const char *end = (const char *)memchr(text, '\0', size);
    return end ? (size_t)(end - text) : size;
}

static bool names_set_logic(const char *text, size_t size) {
    static const char *const k_logic[] = {"0xH", "800100", "000100", "=5", "MemAddr", "address"};
    for (size_t i = 0u; i < sizeof k_logic / sizeof k_logic[0]; i++)
        if (bytes_contain((const uint8_t *)text, text_length(text, size), k_logic[i])) return true;
    return false;
}

static void test_set_logic_stays_in_memory(uint8_t *ram) {
    char path[NK_MAX_PATH];
    queue_path(path, sizeof path, "ra-queue-logic-selftest.bin");
    remove_queue_files(path);
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_RETRY;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    size_t seen = 0u, named = 0u;
    bool disabled = false, unlocked = false;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    nk_ach_begin_load_game(ach, HASH);
    for (int round = 0; round < 6; round++) {
        if (round == 5) ram[ACH_ADDR] = 5;
        nk_ach_frame(ach);
        const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        for (size_t i = 0u; i < n; i++) {
            seen++;
            if (ev[i].kind == NK_ACH_EVENT_DISABLED && ev[i].id == 5502u) disabled = true;
            if (ev[i].kind == NK_ACH_EVENT_UNLOCKED && ev[i].id == 5501u) unlocked = true;
            if (names_set_logic(ev[i].message, sizeof ev[i].message) ||
                names_set_logic(ev[i].title, sizeof ev[i].title)) {
                named++;
                fprintf(stderr, "  event %u names the set's logic: %s | %s\n",
                        (unsigned)ev[i].kind, ev[i].title, ev[i].message);
            }
        }
    }
    CHECK(disabled && unlocked && seen > 2u, "the set loaded, 5502 was turned off and 5501 "
          "unlocked offline (%u events)", (unsigned)seen);
    CHECK(named == 0u, "no event names the set's trigger logic (%u did)", (unsigned)named);

    NkAchPendingUnlock queued;
    memset(&queued, 0, sizeof queued);
    CHECK(nk_ach_copy_pending_unlocks(ach, &queued, 1u) == 1u && nk_ach_save_queue_file(ach, path),
          "the offline unlock is saved");
    nk_ach_destroy(ach);
    uint8_t bytes[256], expected[256];
    const size_t size = read_bytes(path, bytes, sizeof bytes);
    const size_t expected_size = queue_file(expected, &queued, 1u);
    CHECK(size == expected_size && memcmp(bytes, expected, size) == 0,
          "the file is the queue header and one (hash, id, time) record, nothing more (%u bytes)",
          (unsigned)size);
    CHECK(!bytes_contain(bytes, size, "0xH") && !bytes_contain(bytes, size, "MemAddr"),
          "and holds no trigger text");
    remove_queue_files(path);
}

/* A file in the format of this feature's first, unreleased builds (version 1, no owner) is not a
 * queue this version reads: it is set aside whole, and none of its records is loaded. */
static void test_old_queue_file_is_set_aside(uint8_t *ram) {
    char path[256], aside[NK_MAX_PATH];
    queue_path(path, sizeof path, "ra-queue-old-selftest.bin");
    snprintf(aside, sizeof aside, "%s.unreadable", path);
    remove_queue_files(path);
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    uint8_t bytes[256], read_back[256];
    const size_t size = old_queue_file(bytes, &saved, 1u);
    NkAchQueueLoad report;
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL && write_bytes(path, bytes, size), "a version 1 queue file");
    if (!ach) return;
    CHECK(!nk_ach_load_queue_file(ach, path, &report) && report.unreadable &&
              report.kept_aside && !report.save_blocked && report.loaded == 0u &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "it is not loaded, and is set aside");
    CHECK(!nk_platform_file_exists(path) && read_bytes(aside, read_back, sizeof read_back) == size &&
              memcmp(read_back, bytes, size) == 0, "its bytes are kept under .unreadable");
    nk_ach_destroy(ach);
    remove_queue_files(path);
}

/* A file that cannot be read is kept, never loaded and never overwritten. */
static void test_unreadable_queue_file_is_kept(uint8_t *ram) {
    char path[256], aside[NK_MAX_PATH], aside2[NK_MAX_PATH];
    queue_path(path, sizeof path, "ra-queue-bad-selftest.bin");
    snprintf(aside, sizeof aside, "%s.unreadable", path);
    snprintf(aside2, sizeof aside2, "%s.unreadable.2", path);
    remove_queue_files(path);
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAchQueueLoad report;
    uint8_t bytes[256], read_back[256];
    const NkAchPendingUnlock saved = saved_unlock(5501u);

    /* Cut short: a whole record is missing its last byte. */
    size_t size = queue_file(bytes, &saved, 1u) - 1u;
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL && write_bytes(path, bytes, size), "a damaged queue file");
    if (!ach) return;
    CHECK(!nk_ach_load_queue_file(ach, path, &report) && report.unreadable &&
              report.kept_aside && !report.save_blocked && report.loaded == 0u,
          "a damaged file is not loaded, and is set aside");
    CHECK(!nk_platform_file_exists(path) && read_bytes(aside, read_back, sizeof read_back) == size &&
              memcmp(read_back, bytes, size) == 0, "its bytes are kept under .unreadable");
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()) &&
              nk_ach_save_queue_file(ach, path), "the run goes on with a new file");
    CHECK(read_bytes(aside, read_back, sizeof read_back) == size &&
              memcmp(read_back, bytes, size) == 0, "which leaves the kept file alone");
    nk_ach_destroy(ach);

    /* A later version's file, with one already set aside: it gets the next name. */
    uint8_t later[64];
    memset(later, 0, sizeof later);
    memcpy(later, "NKRAQ001", 8u);
    put_le(later + 8u, 3u, 4u);
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL && write_bytes(path, later, sizeof later), "a later version's file");
    if (!ach) return;
    CHECK(!nk_ach_load_queue_file(ach, path, &report) && report.unreadable &&
              report.kept_aside, "a later version is not read as this one");
    CHECK(read_bytes(aside2, read_back, sizeof read_back) == sizeof later &&
              memcmp(read_back, later, sizeof later) == 0 &&
              read_bytes(aside, read_back, sizeof read_back) == size,
          "it is kept beside the first, which stays");
    nk_ach_destroy(ach);

    /* Every name taken: the file cannot be set aside, so saving is refused and it stays. */
    char name[NK_MAX_PATH];
    for (unsigned n = 3u; n <= 99u; n++) {
        snprintf(name, sizeof name, "%s.unreadable.%u", path, n);
        (void)write_bytes(name, later, 1u);
    }
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL && write_bytes(path, bytes, size), "a damaged queue file");
    if (!ach) return;
    CHECK(!nk_ach_load_queue_file(ach, path, &report) && report.unreadable &&
              !report.kept_aside && report.save_blocked, "it could not be set aside");
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "a record to save");
    CHECK(!nk_ach_save_queue_file(ach, path), "saving is refused for this run");
    CHECK(read_bytes(path, read_back, sizeof read_back) == size &&
              memcmp(read_back, bytes, size) == 0, "the unread file is still there, whole");
    nk_ach_destroy(ach);
    remove_queue_files(path);
}

/* Review of the launcher bundle, finding 12, the same fault here: the load asked only whether a
 * file is there, and "no" also answered a name the system would not show and one that is no
 * file. That read as "no queue", and the next save wrote a new queue in its place: over a link
 * the player had put there, or over unlocks nobody had read. It is left as it is, and nothing
 * is saved over it in this run. */
static void queue_not_shown_case(uint8_t *ram, const char *path, const char *what) {
    char aside[NK_MAX_PATH];
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    NkAchQueueLoad report;
    snprintf(aside, sizeof aside, "%s.unreadable", path);
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "%s", what);
    if (!ach) return;
    CHECK(!nk_ach_load_queue_file(ach, path, &report) && report.unreadable &&
              !report.kept_aside && report.save_blocked && report.loaded == 0u,
          "it is not read as no queue");
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "a record to save");
    CHECK(!nk_ach_save_queue_file(ach, path), "saving is refused for this run");
    CHECK(nk_platform_path_missing(aside), "and nothing was moved aside");
    nk_ach_destroy(ach);
}

static void test_queue_file_that_is_not_shown_is_kept(uint8_t *ram) {
    char path[256];
    queue_path(path, sizeof path, "ra-queue-not-shown-selftest.bin");
    remove_queue_files(path);
    (void)nk_platform_remove_empty_dir(path);

    CHECK(nk_platform_mkdir_p(path), "a folder with the queue's name");
    queue_not_shown_case(ram, path, "a folder has the queue's name");
    CHECK(nk_platform_dir_exists(path) && nk_platform_remove_empty_dir(path),
          "the folder is still there");
#ifndef _WIN32
    char elsewhere[NK_MAX_PATH], target[NK_MAX_PATH];
    snprintf(elsewhere, sizeof elsewhere, "%s.not-plugged-in/unlock-queue.bin", path);
    CHECK(symlink(elsewhere, path) == 0, "a link that leads nowhere");
    queue_not_shown_case(ram, path, "the queue is a link that leads nowhere");
    const ssize_t length = readlink(path, target, sizeof target - 1u);
    CHECK(length > 0 && (size_t)length == strlen(elsewhere) &&
              memcmp(target, elsewhere, (size_t)length) == 0, "the link is still the player's");
    CHECK(unlink(path) == 0, "the link is removed");
#endif
    /* Missing: no queue is no error, and the run's unlocks are saved. */
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    NkAchQueueLoad report;
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "a client");
    if (!ach) return;
    CHECK(nk_ach_load_queue_file(ach, path, &report) && !report.unreadable &&
              !report.save_blocked, "a missing queue is no queue");
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()) &&
              nk_ach_save_queue_file(ach, path) && nk_platform_file_exists(path),
          "and the first save writes one");
    nk_ach_destroy(ach);
    remove_queue_files(path);
}

/* ---- sign-in when the server cannot be reached ------------------------------------------ */

/* A token sign-in the server never answered is due again, with no password asked: after 30
 * seconds, then twice as long each time. An answer from the server, either way, ends it. */
static void test_token_sign_in_is_tried_again_when_the_server_returns(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.login_status = NK_ACH_HTTP_RETRY;
    fake.login_body = "";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(!nk_ach_token_login_due(ach, 500u), "nothing is due before a sign-in failed");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the token sign-in starts");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) < 0 && !nk_ach_logged_in(ach),
          "no connection is not a refused sign-in");
    CHECK(!nk_ach_token_login_due(ach, 1000u), "the wait starts at the first question");
    CHECK(!nk_ach_token_login_due(ach, 30999u), "not due inside 30 s");
    CHECK(nk_ach_token_login_due(ach, 31000u), "due after 30 s");
    CHECK(!nk_ach_token_login_due(ach, 31001u) && !nk_ach_token_login_due(ach, 900000u),
          "due once: the caller signs in again");

    fake.login_status = 503;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the second try");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) >= 0, "a failing server is no answer");
    CHECK(!nk_ach_token_login_due(ach, 40000u) && !nk_ach_token_login_due(ach, 99999u),
          "the second wait is twice the first");
    CHECK(nk_ach_token_login_due(ach, 100000u), "due after 60 s");

    fake.login_status = 0;
    fake.login_body = NULL;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the server is back");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_OK) >= 0 && nk_ach_logged_in(ach),
          "the stored token signs in, with no password");
    CHECK(count_requests(&fake, "r=login2&") == 3, "three sign-in requests in all");
    for (int i = 0; i < fake.requests && i < 16; i++)
        CHECK(strstr(fake.log[i], "p=") == NULL, "no request carried a password");
    CHECK(!nk_ach_token_login_due(ach, 200000u) && !nk_ach_token_login_due(ach, 2000000u),
          "a sign-in that succeeded is not tried again");
    nk_ach_destroy(ach);

    /* The server refused the token: that is an answer, and asking again cannot change it. */
    memset(&fake, 0, sizeof fake);
    fake.login_body = k_bad_account;
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login(ach, "Player", "STALE"), "a stale token");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) < 0, "the token is refused");
    CHECK(!nk_ach_token_login_due(ach, 1000u) && !nk_ach_token_login_due(ach, 100000u),
          "a refused token is not tried again");

    /* A password is never kept, so a password sign-in has nothing to try again with. */
    fake.login_body = "";
    fake.login_status = NK_ACH_HTTP_RETRY;
    CHECK(nk_ach_begin_login_with_password(ach, "Player", "PASSWORD"), "a password sign-in");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) < 0 &&
              !nk_ach_token_login_due(ach, 1000u) && !nk_ach_token_login_due(ach, 100000u),
          "an unreachable password sign-in just fails");

    /* Turning the feature off, or signing out, ends a wait in progress. */
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "unreachable again");
    CHECK(!nk_ach_token_login_due(ach, 1000u), "the wait starts");
    nk_ach_logout(ach);
    CHECK(!nk_ach_token_login_due(ach, 100000u), "off: nothing is tried");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "unreachable once more");
    CHECK(!nk_ach_token_login_due(ach, 1000u), "the wait starts");
    (void)nk_ach_sign_out(ach);
    CHECK(!nk_ach_token_login_due(ach, 100000u), "signed out: nothing is tried");
    nk_ach_destroy(ach);
}

/* ---- two threads ------------------------------------------------------------------------ */

/* Every entry into the bridge is inside the lock it was given, the transport is only ever
 * called there, and a done that arrives later, on any thread, takes the lock itself. */
static void test_every_entry_takes_the_lock(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.counts_lock = true;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchLock lock = {&fake, lock_enter, lock_leave};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_set_lock(ach, &lock);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    NkAchPendingUnlock record;
    NkAchAchievement list[2];
    NkAchQueueLoad report;
    char text[64], tag[NK_ACH_ACCOUNT_TAG_SIZE], path[NK_MAX_PATH];
    size_t total = 0u;
    queue_path(path, sizeof path, "ra-queue-lock-selftest.bin");
    remove_queue_files(path);
    int before = fake.lock_enters;
#define ENTERS(call, what)                                                                   \
    do {                                                                                     \
        before = fake.lock_enters;                                                           \
        call;                                                                                \
        CHECK(fake.lock_enters > before && fake.lock_depth == 0,                             \
              "%s runs inside the lock and leaves it (%d entries, depth %d)", what,           \
              fake.lock_enters - before, fake.lock_depth);                                   \
    } while (0)
    ENTERS(nk_ach_set_memory(ach, &mem), "nk_ach_set_memory");
    ENTERS((void)nk_ach_save_queue_file(ach, path), "nk_ach_save_queue_file");
    ENTERS((void)nk_ach_load_queue_file(ach, path, &report), "nk_ach_load_queue_file");
    ENTERS((void)nk_ach_begin_login(ach, "Player", "TOKEN"), "nk_ach_begin_login");
    ENTERS((void)nk_ach_token_login_due(ach, 1u), "nk_ach_token_login_due");
    ENTERS((void)nk_ach_copy_user_name(ach, text, sizeof text), "nk_ach_copy_user_name");
    ENTERS((void)nk_ach_copy_user_token(ach, text, sizeof text), "nk_ach_copy_user_token");
    ENTERS((void)nk_ach_logged_in(ach), "nk_ach_logged_in");
    ENTERS((void)nk_ach_begin_load_game(ach, HASH), "nk_ach_begin_load_game");
    ENTERS((void)nk_ach_game_loaded(ach), "nk_ach_game_loaded");
    ENTERS((void)nk_ach_hardcore(ach), "nk_ach_hardcore");
    ENTERS(nk_ach_idle(ach), "nk_ach_idle");
    for (int i = 0; i < 4; i++) ENTERS(nk_ach_frame(ach), "nk_ach_frame");
    ENTERS((void)nk_ach_copy_rich_presence(ach, text, sizeof text), "nk_ach_copy_rich_presence");
    ENTERS((void)nk_ach_copy_achievement_list(ach, list, 2u, &total),
           "nk_ach_copy_achievement_list");

    /* The award request leaves from inside nk_ach_frame, and is answered later, outside. */
    fake.defer = true;
    ram[ACH_ADDR] = 5;
    ENTERS(nk_ach_frame(ach), "nk_ach_frame");
    CHECK(fake.deferred_done != NULL && nk_ach_pending_unlock_count(ach) == 1u,
          "the award is on its way");
    const NkAchResponse answer = {k_award, sizeof k_award - 1u, 200};
    NkAchDone done = fake.deferred_done;
    fake.deferred_done = NULL;
    fake.defer = false;
    if (done) ENTERS(done(&answer, fake.deferred_ctx), "the transport's done");
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "the answered award left the queue");

    record = saved_unlock(7001u);
    ENTERS((void)nk_ach_restore_pending_unlock(ach, &record, player_tag()),
           "nk_ach_restore_pending_unlock");
    ENTERS((void)nk_ach_pending_unlock_count(ach), "nk_ach_pending_unlock_count");
    ENTERS((void)nk_ach_copy_pending_unlocks(ach, &record, 1u), "nk_ach_copy_pending_unlocks");
    ENTERS((void)nk_ach_copy_pending_owner(ach, tag), "nk_ach_copy_pending_owner");
    ENTERS((void)nk_ach_drop_pending_game(ach, HASH2), "nk_ach_drop_pending_game");
    ENTERS((void)nk_ach_save_queue_file(ach, path), "nk_ach_save_queue_file");
    fake.defer = true;
    ENTERS(nk_ach_replay_pending_unlocks(ach, 1000u), "nk_ach_replay_pending_unlocks");
    ENTERS((void)nk_ach_replay_due(ach, 1000u), "nk_ach_replay_due");
    done = fake.deferred_done;
    fake.deferred_done = NULL;
    fake.defer = false;
    CHECK(done != NULL, "the saved unlock is on its way");
    if (done) ENTERS(done(&answer, fake.deferred_ctx), "the replay's done");
    ENTERS((void)take(ach, ev, NK_ACH_EVENT_QUEUE), "nk_ach_take_events");
    ENTERS((void)nk_ach_events_dropped(ach), "nk_ach_events_dropped");
    ENTERS((void)nk_ach_begin_login_with_password(ach, "Player", "PASSWORD"),
           "nk_ach_begin_login_with_password");
    ENTERS(nk_ach_logout(ach), "nk_ach_logout");
    ENTERS((void)nk_ach_sign_out(ach), "nk_ach_sign_out");
    ENTERS(nk_ach_destroy(ach), "nk_ach_destroy");
#undef ENTERS
    CHECK(fake.requests > 4 && fake.transport_calls_outside_lock == 0,
          "the transport was always called inside the lock (%d of %d calls were not)",
          fake.transport_calls_outside_lock, fake.requests);
    remove_queue_files(path);
}

/* The last achievement of a set, answered as the server answers it ("AchievementsRemaining":0),
 * which puts rc_client's completed-set notice on the next frame. rcheevos 12.5.0 read through a
 * null pointer when the game was unloaded before that frame (rc_client_unload_game clears
 * client->game, then raises the unloaded game's pending events, and
 * rc_client_raise_mastery_event reads client->game->subsets); the vendored rc_client.c's dated
 * LOCAL DELTA raises it only while a game is loaded. Routes: 0, the answer, then the game is
 * unloaded (nk_ach_unload_game, as the player does when the game exits); 1, the answer, then a
 * logout; 2, a logout, then the answer; 3, the answer, then the player closes; 4, the answer,
 * then a frame, the normal route, which raises the completion once. No route but 4 raises it,
 * neither at once nor on a later frame. */
static void test_last_achievement_answered_as_the_game_ends(uint8_t *ram) {
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchResponse answer = {k_award, sizeof k_award - 1u, 200};
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(strstr(k_award, "\"AchievementsRemaining\":0") != NULL,
          "the server's answer completes the set");
    for (int route = 0; route < 5; route++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        fake.award_status = 200;
        memset(ram, 0, USER_RAM_SIZE);
        NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        nk_ach_begin_login(ach, "Player", "TOKEN");
        nk_ach_begin_load_game(ach, HASH);
        for (int i = 0; i < 4; i++) nk_ach_frame(ach);
        (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
        fake.defer = true;
        ram[ACH_ADDR] = 5;
        nk_ach_frame(ach);
        NkAchDone done = fake.deferred_done;
        CHECK(done != NULL && nk_ach_pending_unlock_count(ach) == 1u,
              "route %d: the last award is on its way", route);
        fake.deferred_done = NULL;
        fake.defer = false;
        if (route == 2) nk_ach_logout(ach);
        if (done) done(&answer, fake.deferred_ctx);
        CHECK(nk_ach_pending_unlock_count(ach) == 0u,
              "route %d: the answered award left the queue", route);
        if (route == 0) nk_ach_unload_game(ach);
        if (route == 1) nk_ach_logout(ach);
        size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        CHECK(has_event(ev, n, NK_ACH_EVENT_SET_COMPLETED) < 0,
              "route %d: the set's completion waits for the next frame", route);
        if (route == 3) {
            nk_ach_destroy(ach);
            continue;
        }
        /* The next frames: the completion is told once with the game still loaded, and never
         * for a game that is gone. */
        int told = 0;
        for (int i = 0; i < 3; i++) {
            nk_ach_frame(ach);
            n = take(ach, ev, NK_ACH_EVENT_QUEUE);
            for (size_t k = 0; k < n; k++) {
                if (ev[k].kind != NK_ACH_EVENT_SET_COMPLETED) continue;
                told++;
                CHECK(ev[k].id == 1111u, "route %d: the completed set is the game's core set "
                      "(AchievementSetId 1111), not %u", route, (unsigned)ev[k].id);
                CHECK(strcmp(ev[k].title, "Synthetic Game") == 0,
                      "route %d: the completion names the game (\"%s\")", route, ev[k].title);
            }
        }
        CHECK(told == (route == 4 ? 1 : 0),
              "route %d: the set's completion was told %d time(s)", route, told);
        nk_ach_destroy(ach);
    }
}

/* ---- rc_client's own retries ------------------------------------------------------------ */

/* rc_client schedules a retry by its clock; the tests turn it by hand. */
static rc_clock_t g_clock_ms;

static rc_clock_t RC_CCONV fake_clock(const rc_client_t *client) {
    (void)client;
    return g_clock_ms;
}

static void use_fake_clock(NkAch *ach) {
    rc_client_set_get_time_millisecs_function(nk_ach_rc_client(ach), fake_clock);
}

static void idle_for(NkAch *ach, rc_clock_t ms) {
    const rc_clock_t end = g_clock_ms + ms;
    while (g_clock_ms < end) {
        g_clock_ms += 500u;
        nk_ach_idle(ach);
    }
}

/* Signs in, loads the synthetic game and earns 5501; the fake answers the award, or keeps its
 * done when defer_award. */
static void earn_five(NkAch *ach, Fake *fake, uint8_t *ram, const char *user, const char *token,
                      const char *hash, bool defer_award) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    memset(ram, 0, USER_RAM_SIZE);
    CHECK(nk_ach_begin_login(ach, user, token) && nk_ach_begin_load_game(ach, hash),
          "%s signs in and loads the game", user);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    fake->defer = defer_award;
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    fake->defer = false;
}

static int awards_sent_as(const Fake *f, const char *user_field) {
    int count = 0;
    for (int i = 0; i < f->requests && i < 16; i++)
        if (starts_with(f->log[i], "r=awardachievement&") && strstr(f->log[i], user_field))
            count++;
    return count;
}

/* An award rc_client could not send waits on its scheduler and is rebuilt, when it fires, from
 * whoever is signed in then. Once its account has ended (Sign out, or the switch turned off and
 * another account signing in), it must never go out under the next account. */
static void test_award_retries_end_with_their_account(uint8_t *ram) {
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    for (int route = 0; route < 2; route++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        fake.award_status = NK_ACH_HTTP_RETRY;
        NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        g_clock_ms = 1000000u;
        use_fake_clock(ach);
        earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, false);
        CHECK(awards_sent_as(&fake, "u=Player&") == 2,
              "route %d: the award and rc_client's first retry found no server (%d)", route,
              awards_sent_as(&fake, "u=Player&"));
        if (route == 0) (void)nk_ach_sign_out(ach);
        else nk_ach_logout(ach);
        fake.award_status = 200;
        fake.login_user = "Other";
        use_fake_clock(ach);
        CHECK(nk_ach_begin_login(ach, "Other", "TOKEN2") && nk_ach_logged_in(ach),
              "route %d: another account signs in", route);
        idle_for(ach, 130000u);
        CHECK(awards_sent_as(&fake, "u=Other&") == 0,
              "route %d: Player's unlock is never sent as Other's (%d award requests as Other)",
              route, awards_sent_as(&fake, "u=Other&"));
        nk_ach_destroy(ach);
    }
}

/* A retry outlives its game: when it is answered after another game started, its own record
 * leaves the queue. */
static void test_award_retry_keeps_its_game(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_RETRY;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, false);
    NkAchPendingUnlock queued;
    CHECK(nk_ach_copy_pending_unlocks(ach, &queued, 1u) == 1u &&
              strcmp(queued.game_hash, HASH) == 0, "the unsent unlock is queued for its game");
    fake.award_status = 200;
    CHECK(nk_ach_begin_load_game(ach, HASH2), "another game starts");
    idle_for(ach, 5000u);
    const int award = fake.requests - 1;
    CHECK(count_requests(&fake, "r=awardachievement&") == 3 && award >= 0 && award < 16 &&
              starts_with(fake.log[award], "r=awardachievement&") &&
              strstr(fake.log[award], "m=" HASH) != NULL,
          "rc_client's retry is sent for the first game (%d award requests)",
          count_requests(&fake, "r=awardachievement&"));
    CHECK(nk_ach_pending_unlock_count(ach) == 0u,
          "the answered retry's record left the queue (%u left)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* The server refuses a live award by its own error: rc_client gives it up, so its record leaves
 * the queue now, reported, instead of being saved and refused again next session. */
static void test_refused_live_award_leaves_the_queue(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.refuse_award = "a=5501&";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, true);
    CHECK(fake.deferred_done != NULL && nk_ach_pending_unlock_count(ach) == 1u,
          "the award is on its way, its record queued");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    const NkAchResponse refused = {k_refused, sizeof k_refused - 1u, 200};
    if (fake.deferred_done) fake.deferred_done(&refused, fake.deferred_ctx);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "the refused unlock left the queue (%u left)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int told = has_event(ev, n, NK_ACH_EVENT_UNLOCK_REFUSED);
    CHECK(told >= 0 && ev[told].id == 5501u && has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) >= 0,
          "the refusal is reported and the queue file rewritten");
    nk_ach_destroy(ach);

    /* Answered before rc_client raised the unlock: no record is made for it. */
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.refuse_award = "a=5501&";
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, false);
    CHECK(count_requests(&fake, "r=awardachievement&") == 1 &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "a refusal answered at once leaves no record (%u queued)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* An award answered after its account signed out does not change what the next account's
 * unlocks do: one it cannot send is still queued. */
static void test_late_answer_after_sign_out_keeps_the_next_unlock(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, true);
    NkAchDone done = fake.deferred_done;
    void *done_ctx = fake.deferred_ctx;
    fake.deferred_done = NULL;
    CHECK(done != NULL, "Player's award is on its way");
    CHECK(nk_ach_sign_out(ach) == 1u, "Player signs out");
    const NkAchResponse answer = {k_award, sizeof k_award - 1u, 200};
    if (done) done(&answer, done_ctx);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "the late answer adds nothing");

    fake.login_user = "Other";
    fake.award_status = NK_ACH_HTTP_RETRY;
    earn_five(ach, &fake, ram, "Other", "TOKEN2", HASH, false);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u,
          "Other's unlock, which found no server, is queued (%u queued)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* The player's transport carries one request at a time. A saved unlock on its way when a game
 * starts must not cost that game its achievement set: rcheevos does not retry a set fetch, so
 * the bridge holds each request until the one before it is answered, in the order they came. */
static void test_requests_wait_for_the_one_transport_slot(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "sign in");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

    fake.defer = true;
    fake.one_slot = true;
    nk_ach_replay_pending_unlocks(ach, 1000u);
    CHECK(fake.deferred_done != NULL && count_requests(&fake, "r=awardachievement&") == 1,
          "the saved unlock holds the slot");
    CHECK(nk_ach_begin_load_game(ach, HASH), "a game starts while it is on its way");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_FAILED) < 0 && fake.slot_refusals == 0,
          "the set fetch waits for the slot instead of failing (%d refused by the busy "
          "transport)", fake.slot_refusals);
    CHECK(count_requests(&fake, "r=achievementsets&") == 0, "nothing else is sent meanwhile");

    for (int answers = 0; answers < 8 && fake_answer_held(&fake); answers++) {}
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(fake.slot_refusals == 0 && nk_ach_pending_unlock_count(ach) == 0u,
          "the unlock was answered and left the queue (%d refused, %u queued)",
          fake.slot_refusals, (unsigned)nk_ach_pending_unlock_count(ach));
    const int award = find_request(&fake, "r=awardachievement&");
    const int sets = find_request(&fake, "r=achievementsets&");
    CHECK(award >= 0 && sets > award, "the set fetch left after the unlock (%d, %d)", award,
          sets);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_GAME_FAILED) < 0,
          "the game's set is loaded");
    fake.defer = false;
    nk_ach_destroy(ach);
}

static int requests_naming_from(const Fake *f, int first, const char *field) {
    int count = 0;
    for (int i = first; i < f->requests && i < 16; i++)
        if (strstr(f->log[i], field)) count++;
    return count;
}

/* Requests still waiting for the one transport slot when the account signs out carry its name
 * and token: none of them is sent once the request holding the slot is answered. Route 0: a set
 * fetch holds the slot and a saved unlock waits; route 1: the other way round. */
static void test_requests_waiting_at_sign_out_are_not_sent(uint8_t *ram) {
    for (int route = 0; route < 2; route++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        fake.award_status = 200;
        memset(ram, 0, USER_RAM_SIZE);
        const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
        NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        NkAchEvent ev[NK_ACH_EVENT_QUEUE];
        const NkAchPendingUnlock saved = saved_unlock(5501u);
        CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore");
        CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "sign in");
        (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

        fake.defer = true;
        fake.one_slot = true;
        if (route == 0) {
            CHECK(nk_ach_begin_load_game(ach, HASH), "route 0: a game starts");
            nk_ach_replay_pending_unlocks(ach, 1000u);
            CHECK(count_requests(&fake, "r=awardachievement&") == 0,
                  "route 0: the saved unlock waits for the slot");
        } else {
            nk_ach_replay_pending_unlocks(ach, 1000u);
            CHECK(nk_ach_begin_load_game(ach, HASH), "route 1: a game starts");
            CHECK(count_requests(&fake, "r=awardachievement&") == 1 &&
                      count_requests(&fake, "r=achievementsets&") == 0,
                  "route 1: the set fetch waits for the slot");
        }
        const int sent = fake.requests;
        CHECK(fake.deferred_done != NULL && sent >= 1, "route %d: one request holds the slot",
              route);
        CHECK(nk_ach_sign_out(ach) == 1u, "route %d: Player signs out", route);
        for (int answers = 0; answers < 8 && fake_answer_held(&fake); answers++) {}
        CHECK(fake.requests == sent && requests_naming_from(&fake, sent, "u=Player&") == 0 &&
                  requests_naming_from(&fake, sent, "t=TOKEN") == 0,
              "route %d: nothing of Player's is sent after the sign-out (%d sent, %d of "
              "Player's)", route, fake.requests - sent,
              requests_naming_from(&fake, sent, "u=Player&"));
        CHECK(fake.slot_refusals == 0, "route %d: the busy transport refused nothing", route);
        fake.defer = false;
        fake.one_slot = false;
        nk_ach_destroy(ach);
    }
}

/* A saved unlock on its way when its account signs out is answered after the next account has
 * signed in and saved an unlock of its own for the same game and achievement. That answer is
 * the old account's: it neither removes the next account's record (route 0, awarded) nor holds
 * its queue back as a refused account (route 1). */
static void test_late_replay_answer_leaves_the_next_account(uint8_t *ram) {
    char other[NK_ACH_ACCOUNT_TAG_SIZE];
    CHECK(nk_ach_account_tag("Other", other), "Other's tag");
    for (int route = 0; route < 2; route++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        fake.award_status = 200;
        fake.login_user = "Other";
        memset(ram, 0, USER_RAM_SIZE);
        const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
        NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        NkAchEvent ev[NK_ACH_EVENT_QUEUE];
        const NkAchPendingUnlock saved = saved_unlock(5501u);
        CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore Player's");
        fake.login_user = NULL;
        CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "Player signs in");
        fake.login_user = "Other";
        fake.defer = true;
        fake.one_slot = true;
        nk_ach_replay_pending_unlocks(ach, 1000u);
        NkAchDone done = fake.deferred_done;
        void *done_ctx = fake.deferred_ctx;
        fake.deferred_done = NULL;
        CHECK(done != NULL && count_requests(&fake, "r=awardachievement&") == 1,
              "route %d: Player's saved unlock is on its way", route);
        CHECK(nk_ach_sign_out(ach) == 1u, "route %d: Player signs out", route);

        fake.defer = false;
        fake.one_slot = false;
        CHECK(nk_ach_restore_pending_unlock(ach, &saved, other), "restore Other's");
        CHECK(nk_ach_begin_login(ach, "Other", "TOKEN2"), "route %d: Other signs in", route);
        (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

        const NkAchResponse awarded = {k_award, sizeof k_award - 1u, 200};
        const NkAchResponse bad_account = {k_bad_account, sizeof k_bad_account - 1u, 401};
        if (done) done(route == 0 ? &awarded : &bad_account, done_ctx);
        size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        CHECK(nk_ach_pending_unlock_count(ach) == 1u,
              "route %d: Other's record is still queued (%u queued)", route,
              (unsigned)nk_ach_pending_unlock_count(ach));
        CHECK(has_event(ev, n, NK_ACH_EVENT_SERVER_ERROR) < 0 &&
                  has_event(ev, n, NK_ACH_EVENT_UNLOCK_REFUSED) < 0 &&
                  has_event(ev, n, NK_ACH_EVENT_QUEUE_CHANGED) < 0,
              "route %d: the late answer tells Other nothing", route);

        const int sent = fake.requests;
        nk_ach_replay_pending_unlocks(ach, 2000u);
        CHECK(requests_naming_from(&fake, sent, "r=awardachievement&") == 1 &&
                  requests_naming_from(&fake, sent, "u=Other&") == 1,
              "route %d: Other's saved unlock is sent with Other's account (%d sent)", route,
              fake.requests - sent);
        CHECK(nk_ach_pending_unlock_count(ach) == 0u, "route %d: and answered", route);
        nk_ach_destroy(ach);
    }
}

/* Turning the feature off while a token sign-in is on its way: rc_client answers it as
 * aborted once the server's reply arrives. A reply that found no server must not arm the token
 * sign-in's retry for a feature that is now off. */
static void test_sign_in_ended_by_logout_is_not_tried_again(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.defer = true;
    fake.login_status = NK_ACH_HTTP_RETRY;
    fake.login_body = "";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "the token sign-in starts");
    CHECK(fake.deferred_done != NULL, "the sign-in is on its way");
    nk_ach_logout(ach);
    CHECK(fake_answer_held(&fake), "the reply, which found no server, arrives after the logout");
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int failed = has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED);
    CHECK(failed >= 0 && has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) < 0 &&
              !nk_ach_logged_in(ach),
          "an aborted sign-in ends as failed, not unreachable (failed at %d)", failed);
    CHECK(!nk_ach_token_login_due(ach, 1000u) && !nk_ach_token_login_due(ach, 100000u) &&
              !nk_ach_token_login_due(ach, 2000000u),
          "an aborted sign-in is not tried again");
    fake.defer = false;
    nk_ach_destroy(ach);
}

/* True when text[0..length) ends on a UTF-8 character boundary: its last lead byte starts a
 * sequence whose continuation bytes are all there. */
static bool utf8_ends_whole(const char *text) {
    const size_t length = strlen(text);
    size_t lead = length;
    while (lead > 0u && ((unsigned char)text[lead - 1u] & 0xC0u) == 0x80u) lead--;
    if (lead == 0u) return length == 0u;
    const unsigned char first = (unsigned char)text[lead - 1u];
    const size_t want = first < 0x80u ? 1u : first >= 0xF0u ? 4u : first >= 0xE0u ? 3u : 2u;
    return length - (lead - 1u) == want;
}

/* RetroAchievements titles are UTF-8. One longer than the bridge's event or list field is cut
 * at a character, never inside one, so the toast and the launcher get valid text. */
static void test_long_titles_are_cut_at_a_character(uint8_t *ram) {
    static char sets[4096];
    char title[64 * 3 + 1] = "";
    char description[80 * 3 + 1] = "";
    for (int i = 0; i < 64; i++) memcpy(title + i * 3, "\xE3\x81\x82", 4u);
    for (int i = 0; i < 80; i++) memcpy(description + i * 3, "\xE3\x81\x84", 4u);
    snprintf(sets, sizeof sets,
             "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
             "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
             "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,"
             "\"Type\":\"core\",\"ImageIconUrl\":\"\",\"Achievements\":["
             "{\"ID\":5501,\"Title\":\"%s\",\"Description\":\"%s\","
             "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
             "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000}"
             "],\"Leaderboards\":[]}]}", title, description);
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.sets_body = sets;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "sign in");
    CHECK(nk_ach_begin_load_game(ach, HASH), "load");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) >= 0, "the set with long titles loads");
    NkAchAchievement list[2];
    size_t total = 0u;
    const size_t count = nk_ach_copy_achievement_list(ach, list, 2u, &total);
    CHECK(count == 1u, "one achievement listed (%u)", (unsigned)count);
    if (count == 1u) {
        CHECK(strlen(list[0].title) > 0u && utf8_ends_whole(list[0].title),
              "the list title ends on a character (%u bytes)", (unsigned)strlen(list[0].title));
        CHECK(strlen(list[0].description) > 0u && utf8_ends_whole(list[0].description),
              "the description ends on a character (%u bytes)",
              (unsigned)strlen(list[0].description));
    }
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
    CHECK(unlocked >= 0, "the achievement unlocks");
    if (unlocked >= 0)
        CHECK(strlen(ev[unlocked].title) > 0u && utf8_ends_whole(ev[unlocked].title),
              "the unlock event's title ends on a character (%u bytes)",
              (unsigned)strlen(ev[unlocked].title));
    nk_ach_destroy(ach);
}

/* ---- frames while the player's own loop stands still -------------------------------------- */

static const char k_sets_hits[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":5601,\"Title\":\"Sixty\",\"Description\":\"The watched byte reads 1 on 60 frames\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=1.60.\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00003\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";

#define CHANNEL_ARENA 0x10000u
#define CHILD_DEADLINE_MS 60000

/* The runtime's side, in a process of its own as in a real launch: for each "<value>x<count>"
 * of the script it writes the watched byte, then publishes that many VBLANKs, waiting on each
 * for the player's acknowledgement. Exit 0 when every VBLANK was acknowledged. */
static int runtime_child(const char *channel_name, const char *script) {
    NkGuestMemoryChannel channel;
    if (!nk_platform_guest_memory_channel_open(&channel, channel_name, CHANNEL_ARENA)) return 4;
    const char *p = script;
    while (*p) {
        char *end = NULL;
        const unsigned long value = strtoul(p, &end, 10);
        if (end == p || *end != 'x') return 5;
        p = end + 1;
        const unsigned long frames = strtoul(p, &end, 10);
        if (end == p) return 5;
        p = *end == ',' ? end + 1 : end;
        for (unsigned long i = 0u; i < frames; i++) {
            channel.arena[ACH_ADDR] = (uint8_t)value;
            if (!nk_platform_guest_memory_channel_sync_vblank(&channel)) return 3;
        }
    }
    nk_platform_guest_memory_channel_close(&channel);
    return 0;
}

typedef struct FrameService {
    NkAch *ach;
    volatile int frames;
} FrameService;

/* What the player's frame service does for each VBLANK (src/player/main.c,
 * player_ach_serve_frame): one evaluation, inside the bridge's lock. */
static void serve_frame(void *context) {
    FrameService *service = (FrameService *)context;
    nk_ach_frame(service->ach);
    service->frames++;
}

/* Runs the runtime's script to its end while this thread, the player's own, does nothing but
 * wait for it: no event is pumped and the bridge is not touched from here. The exit code, or
 * -1 when the runtime was still waiting for an acknowledgement at the deadline. */
static int run_runtime_while_stalled(const char *self, const char *channel_name,
                                     const char *script) {
    const char *argv[5] = {self, "--runtime-child", channel_name, script, NULL};
    NkProcessHandle child;
    memset(&child, 0, sizeof child);
    if (!nk_platform_spawn_process(self, argv, NULL, NULL, NULL, &child)) return -2;
    const int code = nk_platform_wait_process(&child, CHILD_DEADLINE_MS);
    if (nk_platform_is_process_running(&child)) nk_platform_terminate_process(&child);
    nk_platform_close_process(&child);
    return code;
}

/* A modal box or a dragged window stops the player's event loop for as long as it lasts. The
 * game must go on, and the achievements must still see every frame exactly once: the runtime's
 * VBLANKs are served by the channel's own thread. An achievement that needs its byte to read 1
 * on 60 frames counts them: 59 are not enough, and no frame may count twice. */
static void test_frames_are_served_while_the_event_loop_is_stalled(void) {
    char self[NK_MAX_PATH], channel_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    NkGuestMemoryChannel channel;
    snprintf(channel_name, sizeof channel_name, "Local\\NakagawaRecomp.Selftest.GuestMemory.%lu",
             nk_platform_process_id());
    const bool created = nk_platform_guest_memory_channel_create(&channel, channel_name,
                                                                 CHANNEL_ARENA);
#ifdef _WIN32
    CHECK(created, "the guest-memory channel is created");
#endif
    if (!created) {
        note_no_channel("the frame service");
        return;
    }
    CHECK(nk_platform_get_executable_path(self, sizeof self), "this test's own path");
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.sets_body = k_sets_hits;
    fake.counts_lock = true;
    const NkAchMemory mem = {channel.arena, USER_RAM, CHANNEL_ARENA};
    const NkAchLock lock = {&fake, lock_enter, lock_leave};
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    FrameService service = {nk_ach_create(&mem, fake_transport, &fake), 0};
    CHECK(service.ach != NULL, "create");
    if (!service.ach) {
        nk_platform_guest_memory_channel_close(&channel);
        return;
    }
    nk_ach_set_lock(service.ach, &lock);
    CHECK(nk_ach_begin_login(service.ach, "Player", "TOKEN") &&
              nk_ach_begin_load_game(service.ach, HASH), "sign in and load the game");
    size_t n = take(service.ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) >= 0, "the game is loaded");
    CHECK(nk_platform_guest_memory_channel_serving(&channel) == 0, "not served yet");
    CHECK(!nk_platform_guest_memory_channel_runtime_attached(&channel),
          "no runtime has opened the channel yet");
    CHECK(nk_platform_guest_memory_channel_serve(&channel, serve_frame, &service),
          "the frame service starts");
    CHECK(!nk_platform_guest_memory_channel_serve(&channel, serve_frame, &service),
          "one service per channel");
    CHECK(nk_platform_guest_memory_channel_serving(&channel) == 1, "frames are served");

    /* 4 frames reading 0, 59 reading 1, 5 reading 0: one hit short. */
    int code = run_runtime_while_stalled(self, channel_name, "0x4,1x59,0x5");
    CHECK(code == 0, "the runtime got all 68 frames acknowledged while the player's loop stood "
                     "still (exit %d; -1: it was still waiting after %d s)", code,
          CHILD_DEADLINE_MS / 1000);
    CHECK(nk_platform_guest_memory_channel_runtime_attached(&channel),
          "the runtime that opened the channel says so: a runtime that ignores the channel "
          "can be told apart");
    CHECK(service.frames == 68, "each VBLANK was evaluated once (%d evaluations of 68)",
          service.frames);
    n = take(service.ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) < 0 &&
              count_requests(&fake, "r=awardachievement&") == 0,
          "59 frames are not 60: nothing unlocks");

    /* The 60th. */
    code = run_runtime_while_stalled(self, channel_name, "1x1");
    CHECK(code == 0 && service.frames == 69, "one more frame (exit %d, %d evaluations)", code,
          service.frames);
    n = take(service.ach, ev, NK_ACH_EVENT_QUEUE);
    const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
    CHECK(unlocked >= 0 && ev[unlocked].id == 5601u, "the 60th frame unlocks it");
    CHECK(count_requests(&fake, "r=awardachievement&") == 1 &&
              fake.transport_calls_outside_lock == 0,
          "its award left once, from inside the lock (%d requests, %d outside)",
          count_requests(&fake, "r=awardachievement&"), fake.transport_calls_outside_lock);

    nk_platform_guest_memory_channel_stop(&channel);
    nk_platform_guest_memory_channel_close(&channel);
    CHECK(channel.view == NULL && fake.lock_depth == 0,
          "closing waits for the service, which left the lock");
    nk_ach_destroy(service.ach);
}

/* ---- maintainer requirements (#1316, 2026-11-20) and audit F-282bdd0c, F-6c138dc7 ----------- */

/* A set with a delta trigger (5601: the byte was 4 and is now 5) and a hit-count trigger (5602:
 * the byte at 0x110 reads 1 on three frames). */
static const char k_sets_state[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":5601,\"Title\":\"Delta\",\"Description\":\"The byte goes from 4 to 5\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"d0xH800100=4_0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":5602,\"Title\":\"Hits\",\"Description\":\"The byte reads 1 three times\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800110=1.3.\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00002\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";

static NkAch *signed_in_with_set(uint8_t *ram, Fake *fake, const char *sets) {
    memset(fake, 0, sizeof *fake);
    fake->award_status = 200;
    fake->sets_body = sets;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, fake);
    CHECK(ach != NULL, "create");
    if (!ach) return NULL;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach), "signed in");
    CHECK(nk_ach_begin_load_game(ach, HASH) && nk_ach_game_loaded(ach), "set loaded");
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    return ach;
}

static bool unlocked_now(NkAch *ach, uint32_t id) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    for (size_t i = 0; i < n; i++)
        if (ev[i].kind == NK_ACH_EVENT_UNLOCKED && ev[i].id == id) return true;
    return false;
}

static int requests_holding(const Fake *f, const char *text) {
    int count = 0;
    for (int i = 0; i < f->requests && i < 16; i++)
        if (strstr(f->log[i], text)) count++;
    return count;
}

/* Softcore only: hardcore turned on in rc_client by any route is off again before the next frame
 * is evaluated, the unlock is sent as softcore, and a request that would record hardcore play
 * never reaches the transport. */
static void test_hardcore_cannot_be_turned_on(uint8_t *ram) {
    Fake fake;
    NkAch *ach = signed_in_with_set(ram, &fake, NULL);
    if (!ach) return;
    rc_client_t *client = nk_ach_rc_client(ach);
    for (int i = 0; i < 3; i++) nk_ach_frame(ach);
    rc_client_set_hardcore_enabled(client, 1);
    nk_ach_frame(ach);
    CHECK(!nk_ach_hardcore(ach) && !rc_client_get_hardcore_enabled(client),
          "hardcore turned on in rc_client is off again after the next frame");
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    const int award = find_request(&fake, "r=awardachievement&");
    CHECK(award >= 0 && strstr(fake.log[award], "&h=0") != NULL,
          "the unlock is sent as Casual Mode (h=0): %s", award >= 0 ? fake.log[award] : "(none)");

    /* rc_client driven directly, past every bridge entry: its start of session says h=1, and
     * the request gate refuses it. */
    rc_client_set_hardcore_enabled(client, 1);
    const int before = fake.requests;
    (void)rc_client_begin_load_game(client, HASH2, NULL, NULL);
    CHECK(requests_holding(&fake, "&h=1") == 0,
          "no request that records hardcore play reaches the transport (%d sent since)",
          fake.requests - before);
    nk_ach_frame(ach);
    CHECK(!nk_ach_hardcore(ach), "and hardcore is off again");
    nk_ach_destroy(ach);
}

/* The switch off: nothing reaches the transport any more. A request waiting its turn is answered
 * here, rc_client's own retries and a saved unlock stay unsent, and the record stays for later. */
static void test_switched_off_sends_nothing(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "sign in");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_online(ach), "on by default once a transport is given");

    fake.defer = true;
    fake.one_slot = true;
    CHECK(nk_ach_begin_load_game(ach, HASH), "a game starts: its set fetch holds the slot");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    const int sent = fake.requests;
    CHECK(sent >= 1 && fake.deferred_done != NULL, "one request is held (%d sent)", sent);

    nk_ach_set_online(ach, false);
    CHECK(!nk_ach_online(ach), "off");
    (void)fake_answer_held(&fake);
    fake.defer = false;
    fake.one_slot = false;
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    for (int i = 0; i < 4; i++) nk_ach_idle(ach);
    nk_ach_replay_pending_unlocks(ach, 1000000u);
    (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    (void)nk_ach_begin_load_game(ach, HASH);
    CHECK(fake.requests == sent,
          "nothing reaches the transport once the switch is off (%d more)", fake.requests - sent);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "the saved unlock stays for later");

    nk_ach_set_online(ach, true);
    (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    nk_ach_replay_pending_unlocks(ach, 2000000u);
    CHECK(requests_holding(&fake, "r=awardachievement&") >= 1,
          "on again, the saved unlock is sent");
    nk_ach_destroy(ach);
}

/* The user agent RetroAchievements documents: <product>/<numeric version> (<system>) and
 * rc_client's clause, naming this player and nothing else. */
static void test_user_agent_names_this_player(void) {
    char clause[64];
    (void)rc_client_get_user_agent_clause(NULL, clause, sizeof clause);
    char expected[NK_ACH_USER_AGENT_MAX];
    snprintf(expected, sizeof expected, "NakagawaRecomp/0.1.0 (Windows 10.0.26100) %s", clause);
    char ua[NK_ACH_USER_AGENT_MAX];
    CHECK(strncmp(clause, "rcheevos/", 9u) == 0, "rc_client's clause names rcheevos: %s", clause);
    /* The version in the user agent is the vendored one, not a copy that could drift from it. */
    CHECK(strcmp(clause, "rcheevos/" RCHEEVOS_VERSION_STRING) == 0,
          "the clause \"%s\" names the vendored rcheevos " RCHEEVOS_VERSION_STRING, clause);
    CHECK(nk_ach_user_agent("0.1.0-dev", "Windows 10.0.26100", ua, sizeof ua) &&
              strcmp(ua, expected) == 0,
          "the user agent is \"%s\", not \"%s\"", ua, expected);
    snprintf(expected, sizeof expected, "NakagawaRecomp/1.2 %s", clause);
    CHECK(nk_ach_user_agent("1.2", NULL, ua, sizeof ua) && strcmp(ua, expected) == 0,
          "no system part when none is known: \"%s\"", ua);
    static const char *const refused_versions[] = {"", "dev", "v0.1.0", "0..1", ".1", "1.",
                                                   "1.2.3.4.5", "0.1.0dev", "1234567890"};
    for (size_t i = 0; i < sizeof refused_versions / sizeof refused_versions[0]; i++) {
        CHECK(!nk_ach_user_agent(refused_versions[i], "Windows", ua, sizeof ua) && ua[0] == '\0',
              "version \"%s\" has no numeric form and is refused", refused_versions[i]);
    }
    CHECK(!nk_ach_user_agent(NULL, "Windows", ua, sizeof ua), "no version is refused");
    CHECK(!nk_ach_user_agent("0.1.0", "Windows (x64)", ua, sizeof ua),
          "a parenthesis would end the system part early");
    CHECK(!nk_ach_user_agent("0.1.0", "Windows\n", ua, sizeof ua), "a control character");
    CHECK(!nk_ach_user_agent("0.1.0", "Windows", ua, 20u) && ua[0] == '\0', "too small a buffer");
}

/* Overwrites nothing: reads what the frames below the caller left on the stack. Reading it
 * uninitialized is the point; unsigned char has no trap representation, and volatile keeps every
 * read, so the compiler's warning about it is silenced here alone. */
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wuninitialized"
#elif defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wuninitialized"
#pragma GCC diagnostic ignored "-Wmaybe-uninitialized"
#endif
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static int stack_below_holds(const char *needle) {
    volatile unsigned char window[65536];
    const size_t n = strlen(needle);
    for (size_t i = 0; i + n <= sizeof window; i++) {
        size_t k = 0;
        while (k < n && window[i + k] == (unsigned char)needle[k]) k++;
        if (k == n) return 1;
    }
    return 0;
}
#if defined(__clang__)
#pragma clang diagnostic pop
#elif defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/* Audit F-6c138dc7: rc_client builds the sign-in request ("p=<password>") in a buffer on its
 * own stack (rc_client.c, rc_client_begin_login) and frees it without clearing it. The bridge
 * clears it before rc_client returns, so no copy of the password is left behind. */
static void test_password_is_not_left_on_the_stack(uint8_t *ram) {
    static const char password[] = "Synthetic-Pa55word-91827";
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login_with_password(ach, "Player", password), "password sign-in");
    CHECK(requests_holding(&fake, "p=Synthetic-Pa55word-91827") == 1,
          "the sign-in sent the password once");
    CHECK(!stack_below_holds("p=Synthetic-Pa55word-91827"),
          "no copy of the password is left in the stack rc_client used");
    nk_ach_destroy(ach);
}

/* The same for a request the bridge refuses before it is sent: the switch off, no transport, or
 * a host that is not RetroAchievements'. Each refusal clears rc_client's request buffer too. */
static void test_refused_password_is_not_left_on_the_stack(uint8_t *ram) {
    static const char *const passwords[] = {"Offline-Pa55word-40411", "NoTransport-Pa55word-50522",
                                            "OtherHost-Pa55word-60633"};
    for (int route = 0; route < 3; route++) {
        Fake fake;
        memset(&fake, 0, sizeof fake);
        const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
        NkAch *ach = nk_ach_create(&mem, route == 1 ? NULL : fake_transport, &fake);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        if (route == 0) nk_ach_set_online(ach, false);
        if (route == 2) rc_client_set_host(nk_ach_rc_client(ach), "https://example.invalid");
        CHECK(nk_ach_begin_login_with_password(ach, "Player", passwords[route]),
              "route %d: password sign-in", route);
        NkAchEvent ev[8];
        const size_t n = take(ach, ev, 8);
        CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) >= 0 && fake.requests == 0,
              "route %d: the sign-in is refused and nothing is sent (%d requests)", route,
              fake.requests);
        char needle[64];
        snprintf(needle, sizeof needle, "p=%s", passwords[route]);
        CHECK(!stack_below_holds(needle),
              "route %d: no copy of the refused password is left in the stack rc_client used",
              route);
        nk_ach_destroy(ach);
    }
}

/* The game has ended: rc_client's Rich Presence ping, due every two minutes while a game is
 * loaded, must not go out once more after it (nk_ach_unload_game). Frames run after the last
 * ping, so rc_client would send the next one. */
static void test_no_ping_after_the_game_ends(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_begin_load_game(ach, HASH) &&
              nk_ach_game_loaded(ach), "signed in with the set loaded");
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    idle_for(ach, 35000u);
    CHECK(count_requests(&fake, "r=ping&") == 1, "the game's first ping went out (%d)",
          count_requests(&fake, "r=ping&"));
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    nk_ach_unload_game(ach);
    CHECK(!nk_ach_game_loaded(ach), "the game is unloaded");
    const int before = fake.requests;
    idle_for(ach, 130000u);
    CHECK(fake.requests == before,
          "nothing is sent once the game has ended (%d more requests, %d pings in all)",
          fake.requests - before, count_requests(&fake, "r=ping&"));
    CHECK(nk_ach_logged_in(ach), "the account stays signed in");
    nk_ach_destroy(ach);
}

/* More events than the queue holds before the caller collects them: the oldest are dropped, the
 * newest kept, and nk_ach_events_dropped says how many. */
static void test_dropped_events_are_counted(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    char body[96];
    fake.login_body = body;
    const unsigned total = NK_ACH_EVENT_QUEUE + 9u;
    for (unsigned i = 0; i < total; i++) {
        snprintf(body, sizeof body, "{\"Success\":false,\"Error\":\"Refused %u\"}", i);
        (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    }
    CHECK(nk_ach_events_dropped(ach) == 9u, "9 of %u events were dropped (counted %u)", total,
          (unsigned)nk_ach_events_dropped(ach));
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    char first[32], last[32];
    snprintf(first, sizeof first, "Refused %u", 9u);
    snprintf(last, sizeof last, "Refused %u", total - 1u);
    CHECK(n == NK_ACH_EVENT_QUEUE && ev[0].kind == NK_ACH_EVENT_LOGIN_FAILED &&
              strcmp(ev[0].message, first) == 0 && strcmp(ev[n - 1u].message, last) == 0,
          "the newest %u are kept, oldest first (%u taken: \"%s\" .. \"%s\")",
          (unsigned)NK_ACH_EVENT_QUEUE, (unsigned)n, n ? ev[0].message : "",
          n ? ev[n - 1u].message : "");
    nk_ach_destroy(ach);
}

/* Server text reaches the toast, the status line and the game's page only as clean UTF-8: bytes
 * that are not UTF-8 are dropped, C0 and C1 controls and DEL are removed (a tab, line feed or
 * carriage return becomes a space), and so are the bidirectional controls U+202A-202E,
 * U+2066-2069, U+200E, U+200F and U+061C. Other characters stay. */
static const char k_sets_dirty_text[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":6601,\"Title\":\"C0\\u0001a\\u001fb\\u007fc\",\"Description\":\"t\\tn\\nr\\rend\","
    "\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH800100=7\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":6602,\"Title\":\"C1\\u0080a\\u0085b\\u009fc\",\"Description\":\"\","
    "\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH800100=7\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00002\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":6603,\"Title\":\"Bidi\\u202aa\\u202eb\\u2066c\\u2069d\\u200ee\\u200ff\\u061cg\","
    "\"Description\":\"\",\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH800100=7\","
    "\"Author\":\"Synthetic\",\"BadgeName\":\"00003\",\"Created\":1700000000,"
    "\"Modified\":1700000000},"
    "{\"ID\":6604,\"Title\":\"Bad\xff" "a\xc3(b\xe2\x82 c\xed\xa0\x80" "d\xc0\xaf" "e\xf4\x90\x80\x80" "f\","
    "\"Description\":\"\",\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH800100=7\","
    "\"Author\":\"Synthetic\",\"BadgeName\":\"00004\",\"Created\":1700000000,"
    "\"Modified\":1700000000},"
    "{\"ID\":6605,\"Title\":\"Caf\xc3\xa9 \xe2\x9c\x93 \xe6\x97\xa5 \xf0\x9f\x98\x80 \\u202f\","
    "\"Description\":\"\",\"Flags\":3,\"Points\":1,\"MemAddr\":\"0xH800100=7\","
    "\"Author\":\"Synthetic\",\"BadgeName\":\"00005\",\"Created\":1700000000,"
    "\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";

static void test_server_text_is_clean_utf8(uint8_t *ram) {
    Fake fake;
    NkAch *ach = signed_in_with_set(ram, &fake, k_sets_dirty_text);
    if (!ach) return;
    NkAchAchievement list[8];
    size_t total = 0u;
    const size_t n = nk_ach_copy_achievement_list(ach, list, 8u, &total);
    static const char *const titles[] = {
        "C0abc", "C1abc", "Bidiabcdefg", "Bad" "a(b c" "d" "e" "f",
        "Caf\xc3\xa9 \xe2\x9c\x93 \xe6\x97\xa5 \xf0\x9f\x98\x80 \xe2\x80\xaf"};
    static const char *const classes[] = {"C0 controls and DEL", "C1 controls",
                                          "bidirectional controls", "bytes that are not UTF-8",
                                          "valid characters"};
    CHECK(n == 5u, "the five achievements are listed (%u)", (unsigned)n);
    for (size_t k = 0; k < 5u; k++) {
        bool found = false;
        for (size_t i = 0; i < n; i++)
            if (strcmp(list[i].title, titles[k]) == 0) found = true;
        CHECK(found, "%s: a title reads \"%s\"", classes[k], titles[k]);
    }
    bool spaced = false;
    for (size_t i = 0; i < n; i++)
        if (strcmp(list[i].description, "t n r end") == 0) spaced = true;
    CHECK(spaced, "a tab, line feed and carriage return each become a space");
    nk_ach_destroy(ach);

    /* A server's error text reaches an event the same way. */
    memset(&fake, 0, sizeof fake);
    fake.login_body = "{\"Success\":false,\"Error\":\"No\\u202e such\\u0007 user\xff\"}";
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    NkAchEvent ev[8];
    const size_t got = take(ach, ev, 8);
    const int failed = has_event(ev, got, NK_ACH_EVENT_LOGIN_FAILED);
    CHECK(failed >= 0 && strcmp(ev[failed].message, "No such user") == 0,
          "the server's error text is cleaned: \"%s\"", failed >= 0 ? ev[failed].message : "");
    nk_ach_destroy(ach);
}

/* An unlock whose award rc_client gives up because the switch was off (the bridge refuses it,
 * and rcheevos retries no client error) is sent after the next sign-in in the same run, as the
 * documentation says, not only after the next start. */
static void test_unlock_refused_while_off_is_sent_after_sign_in(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_RETRY;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, false);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "the unsent unlock is queued");
    /* The switch off, as the player turns it off: no transport any more, and a logout. */
    nk_ach_set_online(ach, false);
    nk_ach_logout(ach);
    idle_for(ach, 10000u);
    const int awards_before = count_requests(&fake, "r=awardachievement&");
    fake.award_status = 200;
    nk_ach_set_online(ach, true);
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach), "signed in again");
    idle_for(ach, 130000u);
    nk_ach_replay_pending_unlocks(ach, 5000000u);
    CHECK(count_requests(&fake, "r=awardachievement&") > awards_before &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "the unlock is sent after the sign-in and leaves the queue (%d award requests after, "
          "%u queued)", count_requests(&fake, "r=awardachievement&") - awards_before,
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* Review 2026-11-20 (#2847, B): an award rc_client still has scheduled for a retry when the
 * switch goes off is the bridge's to send after the next sign-in (ach_queue_take_over). When the
 * same account signs in again before that retry fires, rc_client must not send it too: exactly
 * one award request for the unlock follows the sign-in. */
static void test_unlock_is_sent_once_after_the_switch_cycles(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_RETRY;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    earn_five(ach, &fake, ram, "Player", "TOKEN", HASH, false);
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "the unsent unlock is queued");
    /* Off and on again at once: rc_client's scheduled retry has not fired. */
    nk_ach_set_online(ach, false);
    nk_ach_logout(ach);
    fake.award_status = 200;
    nk_ach_set_online(ach, true);
    const int awards_before = count_requests(&fake, "r=awardachievement&");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach), "signed in again");
    use_fake_clock(ach);
    nk_ach_replay_pending_unlocks(ach, 5000000u);
    idle_for(ach, 130000u);
    const int awards_after = count_requests(&fake, "r=awardachievement&") - awards_before;
    CHECK(awards_after == 1,
          "exactly one award request for the unlock follows the sign-in (%d)", awards_after);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "the unlock left the queue (%u queued)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* Go offline (#4959) while a game runs: the player stays signed in and the game's set stays loaded.
 * An unlock earned meanwhile is not sent, waits in the queue, and goes out exactly once when the
 * player is online again, with no new sign-in. */
static void test_unlock_earned_offline_is_sent_once_online(uint8_t *ram) {
    Fake fake;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    memset(ram, 0, USER_RAM_SIZE);
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_begin_load_game(ach, HASH),
          "signed in with the set loaded");
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    nk_ach_set_online(ach, false);
    const int before = fake.requests;
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    idle_for(ach, 130000u);
    CHECK(fake.requests == before, "offline: nothing is sent (%d requests)", fake.requests - before);
    CHECK(nk_ach_logged_in(ach) && nk_ach_pending_unlock_count(ach) == 1u,
          "offline: still signed in, and the unlock waits (%u)",
          (unsigned)nk_ach_pending_unlock_count(ach));
    const int awards = count_requests(&fake, "r=awardachievement&");
    nk_ach_set_online(ach, true);
    nk_ach_replay_pending_unlocks(ach, 5000000u);
    idle_for(ach, 130000u);
    nk_ach_replay_pending_unlocks(ach, 6000000u);
    CHECK(count_requests(&fake, "r=awardachievement&") - awards == 1 &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "online again: one award request (%d), and the queue is empty (%u)",
          count_requests(&fake, "r=awardachievement&") - awards,
          (unsigned)nk_ach_pending_unlock_count(ach));
    nk_ach_destroy(ach);
}

/* Review 2026-11-20 (#2847, C): the account name the player shows passes the same filter as
 * other server text, and line and paragraph separators and invisible zero-width characters are
 * cleaned too. Zero-width joiners stay: emoji sequences and several scripts need them. */
static void test_account_name_and_separators_are_clean(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.login_user = "Pla\\u202eyer\\u0007"; /* JSON escapes, as the server writes them */
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach), "signed in");
    char name[64];
    CHECK(nk_ach_copy_user_name(ach, name, sizeof name) && strcmp(name, "Player") == 0,
          "the account name is cleaned: \"%s\"", name);
    nk_ach_destroy(ach);

    memset(&fake, 0, sizeof fake);
    fake.login_body = "{\"Success\":false,\"Error\":\"One\\u2028two\\u2029three "
                      "z\\u200bw\\u2060s\\ufeffp j\\u200dn\\u200cr\"}";
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    NkAchEvent ev[8];
    const size_t got = take(ach, ev, 8);
    const int failed = has_event(ev, got, NK_ACH_EVENT_LOGIN_FAILED);
    CHECK(failed >= 0 &&
              strcmp(ev[failed].message,
                     "One two three zwsp j\xe2\x80\x8dn\xe2\x80\x8cr") == 0,
          "separators become spaces, ZWSP, word joiner and BOM go, joiners stay: \"%s\"",
          failed >= 0 ? ev[failed].message : "");
    nk_ach_destroy(ach);
}

/* Review 2026-11-20 (#2847, C): the account row showed the credential store's name as it was
 * kept, and cut the server's at a byte count. Both pass nk_ach_display_name: cleaned as server
 * text is, at most NK_ACH_DISPLAY_NAME_MAX bytes, cut at a whole character with an ellipsis. */
static void test_display_name_is_clean_and_fits(void) {
    char out[NK_ACH_DISPLAY_NAME_MAX];
    nk_ach_display_name("Pla\xe2\x80\xaeyer\x07", out, sizeof out);
    CHECK(strcmp(out, "Player") == 0, "controls and an override go: \"%s\"", out);
    nk_ach_display_name("One\xe2\x80\xa8two", out, sizeof out);
    CHECK(strcmp(out, "One two") == 0, "a line separator is a space: \"%s\"", out);
    nk_ach_display_name(NULL, out, sizeof out);
    CHECK(out[0] == '\0', "no name is \"\"");

    char name[256];
    size_t at = 0u;
    while (at + 2u < sizeof name) {
        name[at++] = '\xc3';
        name[at++] = '\xa9';
    }
    name[at] = '\0';
    nk_ach_display_name(name, out, sizeof out);
    CHECK(strlen(out) == 63u && utf8_ends_whole(out) &&
              strcmp(out + 60, "\xe2\x80\xa6") == 0 && strncmp(out, name, 60u) == 0,
          "a long name keeps 30 whole characters and an ellipsis (%u bytes)",
          (unsigned)strlen(out));
    char exact[NK_ACH_DISPLAY_NAME_MAX];
    memset(exact, 'a', sizeof exact - 1u);
    exact[sizeof exact - 1u] = '\0';
    nk_ach_display_name(exact, out, sizeof out);
    CHECK(strcmp(out, exact) == 0, "a name that fits is whole, with no ellipsis");
    char wide[200];
    memset(name, 'b', 100u);
    name[100] = '\0';
    nk_ach_display_name(name, wide, sizeof wide);
    CHECK(strlen(wide) == NK_ACH_DISPLAY_NAME_MAX - 1u &&
              strcmp(wide + NK_ACH_DISPLAY_NAME_MAX - 4u, "\xe2\x80\xa6") == 0,
          "a larger buffer still holds at most NK_ACH_DISPLAY_NAME_MAX bytes (%u)",
          (unsigned)strlen(wide));
    char small[8];
    nk_ach_display_name("Abcdefghij", small, sizeof small);
    CHECK(strcmp(small, "Abcd\xe2\x80\xa6") == 0, "a small buffer: \"%s\"", small);
    char tiny[3];
    nk_ach_display_name("Abcdef", tiny, sizeof tiny);
    CHECK(strcmp(tiny, "Ab") == 0, "no room for an ellipsis: \"%s\"", tiny);
}

/* ---- one award request per unlock in a session (review 2026-11-20, #2847) --------------- */

static int pending_awards(const Deferred *d) {
    int count = 0;
    for (int i = 0; i < d->count; i++)
        if (starts_with(d->q[i].post, "r=awardachievement&")) count++;
    return count;
}

/* A saved record of 5501, signed in over the deferred transport: its first send finds the server
 * busy, so it waits 30 s, and meanwhile the game loads with 5501 still locked on the server. */
static NkAch *saved_unlock_then_game(uint8_t *ram, Deferred *d) {
    memset(d, 0, sizeof *d);
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, deferred_transport, d);
    CHECK(ach != NULL, "create");
    if (!ach) return NULL;
    g_clock_ms = 1000000u;
    use_fake_clock(ach);
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "restore 5501");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && deliver(d, "r=login2&", 200, k_login) &&
              nk_ach_logged_in(ach),
          "signed in");
    nk_ach_replay_pending_unlocks(ach, 1000u);
    CHECK(deliver(d, "r=awardachievement&", 503, ""), "the saved unlock is sent; 503");
    CHECK(nk_ach_pending_unlock_count(ach) == 1u, "the record waits");
    CHECK(nk_ach_begin_load_game(ach, HASH) && deliver(d, "r=achievementsets&", 200, k_sets) &&
              deliver(d, "r=startsession&", 200, k_session) && nk_ach_game_loaded(ach),
          "the game loads with 5501 locked");
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    return ach;
}

/* rc_client earns 5501 again and its award request is made. */
static void earn_saved_unlock_again(NkAch *ach, uint8_t *ram) {
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) >= 0, "5501 unlocks in the game");
}

/* No error and no disconnect: rc_client had a definite answer. */
static void check_award_settled(NkAch *ach, const char *route) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_SERVER_ERROR) < 0 &&
              has_event(ev, n, NK_ACH_EVENT_DISCONNECTED) < 0,
          "%s: no server error or disconnect follows", route);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "%s: the record left the queue (%u queued)",
          route, (unsigned)nk_ach_pending_unlock_count(ach));
}

/* The saved record is on its way when rc_client earns the same unlock: rc_client's request is
 * not sent, and gets the server's answer to the saved one. */
static void test_unlock_earned_while_its_record_is_sent_goes_once(uint8_t *ram) {
    Deferred d;
    NkAch *ach = saved_unlock_then_game(ram, &d);
    if (!ach) return;
    nk_ach_replay_pending_unlocks(ach, 31000u);
    CHECK(pending_awards(&d) == 1, "the saved unlock is sent again after 30 s");
    earn_saved_unlock_again(ach, ram);
    CHECK(pending_awards(&d) == 1, "rc_client's award is not sent beside it (%d waiting)",
          pending_awards(&d));
    CHECK(deliver(&d, "r=awardachievement&", 200, k_award), "the server awards the saved one");
    CHECK(pending_awards(&d) == 0, "no second award request follows its answer (%d)",
          pending_awards(&d));
    idle_for(ach, 130000u);
    nk_ach_replay_pending_unlocks(ach, 200000u);
    CHECK(pending_awards(&d) == 0, "and none later: rc_client has its answer (%d)",
          pending_awards(&d));
    check_award_settled(ach, "record first");
    drain(&d);
    nk_ach_destroy(ach);
}

/* rc_client's award is on its way when the saved record's 30 s are up: the record waits for that
 * answer, which settles it, and is not sent. */
static void test_saved_record_waits_for_rc_clients_award(uint8_t *ram) {
    Deferred d;
    NkAch *ach = saved_unlock_then_game(ram, &d);
    if (!ach) return;
    earn_saved_unlock_again(ach, ram);
    CHECK(pending_awards(&d) == 1, "rc_client's award is sent");
    nk_ach_replay_pending_unlocks(ach, 31000u);
    CHECK(deliver(&d, "r=awardachievement&", 200, k_award), "the server awards it");
    CHECK(pending_awards(&d) == 0, "the saved record is not sent after it (%d waiting)",
          pending_awards(&d));
    nk_ach_replay_pending_unlocks(ach, 70000u);
    CHECK(pending_awards(&d) == 0, "nor later (%d)", pending_awards(&d));
    check_award_settled(ach, "rc_client first");
    drain(&d);
    nk_ach_destroy(ach);
}

/* The saved record was awarded before rc_client earned the unlock again in the game it had
 * loaded: rc_client gets that answer, and no request is made. */
static void test_unlock_earned_after_its_record_was_awarded_is_not_sent(uint8_t *ram) {
    Deferred d;
    NkAch *ach = saved_unlock_then_game(ram, &d);
    if (!ach) return;
    nk_ach_replay_pending_unlocks(ach, 31000u);
    CHECK(deliver(&d, "r=awardachievement&", 200, k_award), "the saved unlock is awarded");
    CHECK(nk_ach_pending_unlock_count(ach) == 0u, "its record left the queue");
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    earn_saved_unlock_again(ach, ram);
    CHECK(pending_awards(&d) == 0, "rc_client's award of it is not sent (%d waiting)",
          pending_awards(&d));
    idle_for(ach, 130000u);
    CHECK(pending_awards(&d) == 0, "nor retried (%d)", pending_awards(&d));
    check_award_settled(ach, "record awarded first");
    drain(&d);
    nk_ach_destroy(ach);
}

/* The bridge closes while rc_client's award waits for the saved record's answer: the answer
 * that comes ends both, and nothing more is sent. */
static void test_held_award_ends_with_the_bridge(uint8_t *ram) {
    Deferred d;
    NkAch *ach = saved_unlock_then_game(ram, &d);
    if (!ach) return;
    nk_ach_replay_pending_unlocks(ach, 31000u);
    earn_saved_unlock_again(ach, ram);
    nk_ach_destroy(ach);
    CHECK(deliver(&d, "r=awardachievement&", 200, k_award), "the answer after the close");
    CHECK(pending_awards(&d) == 0, "nothing is sent after it (%d)", pending_awards(&d));
    drain(&d);
}

/* Audit F-282bdd0c: a guest reset. Without nk_ach_reset, the delta trigger kept the 4 it saw
 * before the reset, and the first 5 after it unlocks "Delta" for a change that never happened. */
static void test_reset_forgets_the_old_guest(uint8_t *ram) {
    for (int route = 0; route < 2; route++) {
        Fake fake;
        NkAch *ach = signed_in_with_set(ram, &fake, k_sets_state);
        if (!ach) return;
        for (int i = 0; i < 3; i++) nk_ach_frame(ach);
        ram[ACH_ADDR] = 4;
        nk_ach_frame(ach);
        nk_ach_frame(ach);
        if (route == 1) nk_ach_reset(ach);
        ram[ACH_ADDR] = 5;
        nk_ach_frame(ach);
        const bool unlocked = unlocked_now(ach, 5601u);
        if (route == 0)
            CHECK(unlocked, "control: without a reset the old 4 and the new 5 unlock Delta");
        else
            CHECK(!unlocked, "after nk_ach_reset the old guest's 4 does not unlock Delta");
        nk_ach_destroy(ach);
    }
}

/* Audit F-282bdd0c: a state load. Hit counts saved with a state come back with it: two hits
 * saved, a reset, the state loaded, and one more hit unlocks "Hits"; without the load, the reset
 * trigger waits and nothing unlocks. */
static void test_progress_comes_back_with_a_state(uint8_t *ram) {
    for (int route = 0; route < 2; route++) {
        Fake fake;
        NkAch *ach = signed_in_with_set(ram, &fake, k_sets_state);
        if (!ach) return;
        for (int i = 0; i < 3; i++) nk_ach_frame(ach);
        ram[0x110] = 1;
        nk_ach_frame(ach);
        nk_ach_frame(ach);
        CHECK(!unlocked_now(ach, 5602u), "two hits are not three");
        const size_t size = nk_ach_progress_size(ach);
        uint8_t *state = size ? (uint8_t *)malloc(size) : NULL;
        CHECK(state && nk_ach_serialize_progress(ach, state, size),
              "progress serializes (%u bytes)", (unsigned)size);
        nk_ach_reset(ach);
        if (route == 1)
            CHECK(state && nk_ach_deserialize_progress(ach, state, size), "progress loads");
        nk_ach_frame(ach);
        const bool unlocked = unlocked_now(ach, 5602u);
        if (route == 0)
            CHECK(!unlocked, "control: after a reset alone the trigger starts over");
        else
            CHECK(unlocked, "the loaded state's two hits and one more unlock Hits");
        CHECK(!nk_ach_deserialize_progress(ach, NULL, 0u), "no data is refused");
        free(state);
        nk_ach_destroy(ach);
    }
}

/* "--only <part of a test's name>" runs the tests whose name holds it; no argument runs all. */
#define RUN(test)                                                                            \
    do {                                                                                     \
        if (!only || strstr(#test, only)) test();                                            \
    } while (0)
#define RUN_RAM(test)                                                                        \
    do {                                                                                     \
        if (!only || strstr(#test, only)) test(ram);                                         \
    } while (0)

/* The in-game toast's caption: "RetroAchievements" over an unlock, the player's only message
 * today, and "Host notification" over any other. */
static void test_unlock_toast_is_captioned_retroachievements(void) {
    char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED "%s", "First Steps");
    CHECK(strcmp(toast, "Achievement unlocked: First Steps") == 0,
          "the unlock message reads \"%s\"", toast);
    CHECK(strcmp(nk_guest_memory_notification_caption(toast), "RetroAchievements") == 0,
          "an unlock is captioned RetroAchievements");
    static const char *const others[] = {"Saved progress could not be sent.",
                                         "Achievement unlocked: ", "Achievement unlocked",
                                         "achievement unlocked: First Steps", ""};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        CHECK(strcmp(nk_guest_memory_notification_caption(others[i]), "Host notification") == 0,
              "\"%s\" keeps the caption Host notification", others[i]);
    }
    CHECK(strcmp(nk_guest_memory_notification_caption(NULL), "Host notification") == 0,
          "no message keeps the caption Host notification");

    /* The toast's fields: title, points and badge name, each on its own line. */
    NkGuestUnlockNotice notice;
    CHECK(nk_guest_memory_notification_unlock("Achievement unlocked: First Steps\n25\n00001",
                                              &notice) &&
              strcmp(notice.title, "First Steps") == 0 && notice.has_points &&
              notice.points == 25u && strcmp(notice.badge, "00001") == 0,
          "an unlock reads as title, points and badge (%s, %u, %s)", notice.title, notice.points,
          notice.badge);
    CHECK(nk_guest_memory_notification_unlock("Achievement unlocked: First Steps", &notice) &&
              strcmp(notice.title, "First Steps") == 0 && !notice.has_points &&
              !notice.badge[0],
          "an unlock with no points line has no points and no badge");
    static const char *const badges[] = {"../x", "a/b", "12345678", "a b", ""};
    for (size_t i = 0; i < sizeof badges / sizeof badges[0]; i++) {
        snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED "T\n5\n%s",
                 badges[i]);
        CHECK(nk_guest_memory_notification_unlock(toast, &notice) && !notice.badge[0] &&
                  notice.points == 5u,
              "badge \"%s\" is left out of the toast", badges[i]);
    }
    CHECK(!nk_guest_memory_notification_unlock("Saved progress could not be sent.", &notice) &&
              !nk_guest_memory_notification_unlock("Achievement unlocked: ", &notice),
          "other messages are no unlock");
    /* A title as long as the message holds is cut at a whole character. */
    char longest[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    size_t at = (size_t)snprintf(longest, sizeof longest, NK_GUEST_MEMORY_NOTIFICATION_UNLOCKED);
    while (at + 2u < sizeof longest) {
        longest[at++] = '\xc3';
        longest[at++] = '\xa9';
    }
    longest[at] = '\0';
    CHECK(nk_guest_memory_notification_unlock(longest, &notice) && utf8_ends_whole(notice.title),
          "a long title ends on a whole character (%u bytes)", (unsigned)strlen(notice.title));
}

/* A completed set's message: the game's title after its prefix, captioned RetroAchievements,
 * and no unlock. */
static void test_set_completed_toast_message(void) {
    char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    char title[NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX];
    NkGuestUnlockNotice notice;
    snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED "%s",
             "Synthetic Game");
    CHECK(strcmp(toast, "Set completed: Synthetic Game") == 0, "the message reads \"%s\"", toast);
    CHECK(nk_guest_memory_notification_set_completed(toast, title, sizeof title) &&
              strcmp(title, "Synthetic Game") == 0,
          "a completed set reads as the game's title (%s)", title);
    CHECK(strcmp(nk_guest_memory_notification_caption(toast), "RetroAchievements") == 0,
          "a completed set is captioned RetroAchievements");
    CHECK(!nk_guest_memory_notification_unlock(toast, &notice), "a completed set is no unlock");
    static const char *const others[] = {"Set completed: ", "Set completed", "set completed: X",
                                         "Achievement unlocked: First Steps\n5\n00001", ""};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        CHECK(!nk_guest_memory_notification_set_completed(others[i], title, sizeof title) &&
                  !title[0],
              "\"%s\" is no completed set", others[i]);
    }
    CHECK(!nk_guest_memory_notification_set_completed(NULL, title, sizeof title),
          "no message is no completed set");
    CHECK(nk_guest_memory_notification_set_completed("Set completed: A\nB", title, sizeof title) &&
              strcmp(title, "A") == 0,
          "the title ends at a line feed (%s)", title);
    char longest[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    size_t at = (size_t)snprintf(longest, sizeof longest,
                                 NK_GUEST_MEMORY_NOTIFICATION_SET_COMPLETED);
    while (at + 2u < sizeof longest) {
        longest[at++] = '\xc3';
        longest[at++] = '\xa9';
    }
    longest[at] = '\0';
    char short_title[8];
    CHECK(nk_guest_memory_notification_set_completed(longest, short_title, sizeof short_title) &&
              utf8_ends_whole(short_title) && strlen(short_title) == 6u,
          "a title cut to fit ends on a whole character (%u bytes)",
          (unsigned)strlen(short_title));
}

/* The notice that a game's set has loaded (RetroAchievements asks clients to say when
 * achievements become active): the game's title, then what is unlocked of how many. */
static void test_set_loaded_toast_message(void) {
    char toast[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    snprintf(toast, sizeof toast, NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED "%s\n%u\n%u",
             "Synthetic Game", 3u, 20u);
    CHECK(strcmp(toast, "Set loaded: Synthetic Game\n3\n20") == 0, "the message reads \"%s\"",
          toast);
    NkGuestSetLoadedNotice loaded;
    CHECK(nk_guest_memory_notification_set_loaded(toast, &loaded) &&
              strcmp(loaded.title, "Synthetic Game") == 0 && loaded.unlocked == 3u &&
              loaded.total == 20u,
          "a loaded set reads as its title and counts (%s, %u of %u)", loaded.title,
          (unsigned)loaded.unlocked, (unsigned)loaded.total);
    CHECK(strcmp(nk_guest_memory_notification_caption(toast), "RetroAchievements") == 0,
          "a loaded set is captioned RetroAchievements");
    NkGuestUnlockNotice notice;
    char title[NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX];
    CHECK(!nk_guest_memory_notification_unlock(toast, &notice) &&
              !nk_guest_memory_notification_set_completed(toast, title, sizeof title),
          "a loaded set is neither an unlock nor a completed set");
    CHECK(nk_guest_memory_notification_set_loaded("Set loaded: Empty\n0\n0", &loaded) &&
              loaded.total == 0u && strcmp(loaded.title, "Empty") == 0,
          "a set with no achievements reads too");
    static const char *const others[] = {
        "Set loaded: Game",        "Set loaded: Game\n3",       "Set loaded: \n1\n2",
        "Set loaded: G\n3\n2",     "Set loaded: G\n1\n2\n",     "Set loaded: G\nx\n2",
        "Set loaded: G\n1\n",      "Set loaded: G\n1234567890\n1234567890",
        "set loaded: G\n1\n2",     "Set completed: G",          ""};
    for (size_t i = 0; i < sizeof others / sizeof others[0]; i++) {
        CHECK(!nk_guest_memory_notification_set_loaded(others[i], &loaded) && !loaded.title[0] &&
                  loaded.total == 0u,
              "message %u is no loaded set", (unsigned)i);
    }
    CHECK(!nk_guest_memory_notification_set_loaded(NULL, &loaded), "no message is no loaded set");
    char longest[NK_GUEST_MEMORY_NOTIFICATION_MAX + 16];
    size_t at = (size_t)snprintf(longest, sizeof longest, NK_GUEST_MEMORY_NOTIFICATION_SET_LOADED);
    while (at < NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX + 20u) {
        longest[at++] = '\xc3';
        longest[at++] = '\xa9';
    }
    memcpy(longest + at, "\n1\n2", 5u);
    CHECK(nk_guest_memory_notification_set_loaded(longest, &loaded) &&
              utf8_ends_whole(loaded.title) &&
              strlen(loaded.title) == NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX - 2u,
          "a title cut to fit ends on a whole character (%u bytes)",
          (unsigned)strlen(loaded.title));
}

/* The badge folder's file names (nk_achievement_badge_file_name), which the player writes and
 * the runtime reads: never a Windows device name, and names that differ only in case never
 * share a file on a file system that ignores case. */
static void test_badge_file_names(void) {
    char file[NK_ACH_BADGE_FILE_MAX];
    char other[NK_ACH_BADGE_FILE_MAX];
    CHECK(nk_achievement_badge_file_name("00001", false, file, sizeof file) &&
              strcmp(file, "b00001.png") == 0,
          "a numbered badge's file is %s", file);
    CHECK(nk_achievement_badge_file_name("00001", true, file, sizeof file) &&
              strcmp(file, "b00001-lock.png") == 0,
          "its locked picture's file is %s", file);
    /* The device names, in either case, with and without the lock: the file's own name before
     * its first dot is never one of them. */
    static const char *const reserved[] = {"CON",  "con",  "AUX",  "NUL",  "PRN",  "COM1",
                                           "com9", "COM0", "LPT1", "lpt9", "Con",  "CONIN"};
    static const char *const devices[] = {"con", "aux", "nul", "prn"};
    for (size_t i = 0; i < sizeof reserved / sizeof reserved[0]; i++) {
        for (int locked = 0; locked < 2; locked++) {
            CHECK(nk_achievement_badge_file_name(reserved[i], locked != 0, file, sizeof file),
                  "%s is a badge name", reserved[i]);
            size_t stem = 0u;
            while (file[stem] && file[stem] != '.') stem++;
            char lower[NK_ACH_BADGE_FILE_MAX];
            for (size_t k = 0; k <= stem; k++)
                lower[k] = k < stem ? (char)tolower((unsigned char)file[k]) : '\0';
            bool device = false;
            for (size_t d = 0; d < sizeof devices / sizeof devices[0]; d++)
                device = device || strcmp(lower, devices[d]) == 0;
            device = device || (stem == 4u && (strncmp(lower, "com", 3u) == 0 ||
                                               strncmp(lower, "lpt", 3u) == 0) &&
                                isdigit((unsigned char)lower[3]));
            CHECK(file[0] == 'b' && !device, "%s%s is kept as %s, not a device name",
                  reserved[i], locked ? " (locked)" : "", file);
        }
    }
    /* A pair that differs only in case: two files, even with case folded. */
    CHECK(nk_achievement_badge_file_name("A2b", false, file, sizeof file) &&
              nk_achievement_badge_file_name("a2B", false, other, sizeof other),
          "A2b and a2B are badge names");
    char a[NK_ACH_BADGE_FILE_MAX];
    char b[NK_ACH_BADGE_FILE_MAX];
    for (size_t k = 0; k < sizeof a; k++) {
        a[k] = (char)tolower((unsigned char)file[k]);
        b[k] = (char)tolower((unsigned char)other[k]);
    }
    CHECK(strcmp(a, b) != 0, "A2b (%s) and a2B (%s) are different files with case folded", file,
          other);
    CHECK(strcmp(file, "b_a2b.png") == 0 && strcmp(other, "ba2_b.png") == 0,
          "capitals are marked (%s, %s)", file, other);
    /* A name's own letters never read as a picture's lock mark or another name's capital. */
    CHECK(nk_achievement_badge_file_name("aLock", false, file, sizeof file) &&
              nk_achievement_badge_file_name("a", true, other, sizeof other) &&
              strcmp(file, other) != 0,
          "aLock (%s) and a locked (%s) are different files", file, other);
    static const char *const refused[] = {"", "12345678", "a.b", "a_b", "a/b", "..", "A-1", " "};
    for (size_t i = 0; i < sizeof refused / sizeof refused[0]; i++) {
        CHECK(!nk_achievement_badge_file_name(refused[i], false, file, sizeof file) && !file[0],
              "\"%s\" makes no file name", refused[i]);
    }
    CHECK(!nk_achievement_badge_file_name(NULL, false, file, sizeof file) &&
              !nk_achievement_badge_file_name("1", false, file, 8u),
          "no name, or too small a buffer, makes no file name");
}

/* Two unlocks close together are two toasts: the runtime reads the player's messages one at a
 * time, oldest first, so a second message does not replace the first unseen. */
static void test_notifications_are_read_in_order(void) {
    char channel_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    NkGuestMemoryChannel channel;
    snprintf(channel_name, sizeof channel_name,
             "Local\\NakagawaRecomp.Selftest.GuestMemoryToast.%lu", nk_platform_process_id());
    const bool created = nk_platform_guest_memory_channel_create(&channel, channel_name,
                                                                 CHANNEL_ARENA);
#ifdef _WIN32
    CHECK(created, "the guest-memory channel is created");
#endif
    if (!created) {
        note_no_channel("the notification order");
        return;
    }
    uint32_t seen = 0u;
    char text[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    CHECK(nk_platform_guest_memory_channel_notify(&channel, "Achievement unlocked: First") &&
              nk_platform_guest_memory_channel_notify(&channel, "Achievement unlocked: Second"),
          "two messages in one frame");
    CHECK(nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                             sizeof text) &&
              strcmp(text, "Achievement unlocked: First") == 0,
          "the first is read first (read \"%s\")", text);
    CHECK(nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                             sizeof text) &&
              strcmp(text, "Achievement unlocked: Second") == 0,
          "then the second (read \"%s\")", text);
    CHECK(!nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                              sizeof text),
          "then nothing");

    /* More than the ring holds while the runtime reads none: the newest ones, in order. The
     * oldest slot is the one the player writes next, so a reader that far behind keeps one
     * message fewer than the ring has slots. */
    const unsigned sent = NK_GUEST_MEMORY_NOTIFICATION_RING + 3u;
    for (unsigned i = 0u; i < sent; i++) {
        char message[32];
        snprintf(message, sizeof message, "message %u", i);
        CHECK(nk_platform_guest_memory_channel_notify(&channel, message), "notify %u", i);
    }
    for (unsigned i = sent - (NK_GUEST_MEMORY_NOTIFICATION_RING - 1u); i < sent; i++) {
        char expected[32];
        snprintf(expected, sizeof expected, "message %u", i);
        CHECK(nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                                 sizeof text) &&
                  strcmp(text, expected) == 0,
              "the ring keeps %s (read \"%s\")", expected, text);
    }
    CHECK(!nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                              sizeof text),
          "and nothing after the newest");
    nk_platform_guest_memory_channel_close(&channel);
}

/* The player writes message n + 1 into its ring slot before it publishes n + 1, so while the
 * sequence reads n that slot, the slot of message n + 1 - RING, may be half written. A runtime
 * that fell that far behind starts at the next message: a toast is never part of one message
 * and part of another. */
static void test_a_message_being_written_is_not_read(void) {
    char channel_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    NkGuestMemoryChannel channel;
    snprintf(channel_name, sizeof channel_name,
             "Local\\NakagawaRecomp.Selftest.GuestMemoryTorn.%lu", nk_platform_process_id());
    const bool created = nk_platform_guest_memory_channel_create(&channel, channel_name,
                                                                 CHANNEL_ARENA);
#ifdef _WIN32
    CHECK(created, "the guest-memory channel is created");
#endif
    if (!created) {
        note_no_channel("the message being written");
        return;
    }
    uint32_t seen = 0u;
    char text[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    for (unsigned i = 1u; i <= NK_GUEST_MEMORY_NOTIFICATION_RING; i++) {
        char message[32];
        snprintf(message, sizeof message, "message %u", i);
        CHECK(nk_platform_guest_memory_channel_notify(&channel, message), "notify %u", i);
    }
    /* The player has begun message RING + 1 in the slot of message 1: its first bytes are in,
     * the sequence is not yet raised. */
    memcpy(channel.control->notification_ring[(NK_GUEST_MEMORY_NOTIFICATION_RING + 1u) %
                                              NK_GUEST_MEMORY_NOTIFICATION_RING],
           "TORN", 4u);
    for (unsigned i = 2u; i <= NK_GUEST_MEMORY_NOTIFICATION_RING; i++) {
        char expected[32];
        snprintf(expected, sizeof expected, "message %u", i);
        CHECK(nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                                 sizeof text) &&
                  strcmp(text, expected) == 0,
              "the slot being written is skipped: %s (read \"%s\")", expected, text);
    }
    CHECK(!nk_platform_guest_memory_channel_read_notification(&channel, &seen, text,
                                                              sizeof text),
          "and nothing after the newest");
    nk_platform_guest_memory_channel_close(&channel);
}

#ifdef _WIN32
/* The section is the game's whole memory and its events pace every frame. Only this user's
 * processes at this integrity level or above may open them: the default descriptor's implicit
 * label forbids a lower level only to write. A "<name>.ack" made by another process first would
 * release or stall the runtime's frames, so a name that already exists is refused. */
static void test_channel_objects_belong_to_this_user(void) {
    char channel_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    char ack_name[NK_GUEST_MEMORY_CHANNEL_NAME_MAX + 8u];
    NkGuestMemoryChannel channel;
    snprintf(channel_name, sizeof channel_name,
             "Local\\NakagawaRecomp.Selftest.GuestMemorySecurity.%lu", nk_platform_process_id());
    snprintf(ack_name, sizeof ack_name, "%s.ack", channel_name);
    HANDLE squatter = CreateEventA(NULL, FALSE, FALSE, ack_name);
    CHECK(squatter != NULL, "another process makes the acknowledgement event first");
    bool created = nk_platform_guest_memory_channel_create(&channel, channel_name, CHANNEL_ARENA);
    CHECK(!created, "a channel whose event already exists is refused");
    if (created) nk_platform_guest_memory_channel_close(&channel);
    if (squatter) CloseHandle(squatter);

    created = nk_platform_guest_memory_channel_create(&channel, channel_name, CHANNEL_ARENA);
    CHECK(created, "the channel is created once the name is free");
    if (!created) return;
    HANDLE token = NULL;
    union {
        TOKEN_USER user;
        BYTE bytes[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    } user;
    DWORD got = 0u;
    const bool have_user = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) &&
                           GetTokenInformation(token, TokenUser, &user, sizeof user, &got);
    if (token) CloseHandle(token);
    CHECK(have_user, "this process's user");
    void *objects[4] = {channel.mapping_handle, channel.frame_event, channel.ack_event,
                        channel.stop_event};
    for (unsigned i = 0u; i < 4u && have_user; i++) {
        PSECURITY_DESCRIPTOR descriptor = NULL;
        PACL dacl = NULL, sacl = NULL;
        const DWORD read = GetSecurityInfo((HANDLE)objects[i], SE_KERNEL_OBJECT,
                                           DACL_SECURITY_INFORMATION |
                                               LABEL_SECURITY_INFORMATION,
                                           NULL, NULL, &dacl, &sacl, &descriptor);
        CHECK(read == ERROR_SUCCESS, "object %u: its descriptor is read", i);
        bool no_read_up = false;
        bool user_only = read == ERROR_SUCCESS && dacl && dacl->AceCount > 0u;
        for (DWORD a = 0u; read == ERROR_SUCCESS && sacl && a < sacl->AceCount; a++) {
            void *ace = NULL;
            if (GetAce(sacl, a, &ace) &&
                ((ACE_HEADER *)ace)->AceType == SYSTEM_MANDATORY_LABEL_ACE_TYPE &&
                (((SYSTEM_MANDATORY_LABEL_ACE *)ace)->Mask & SYSTEM_MANDATORY_LABEL_NO_READ_UP))
                no_read_up = true;
        }
        for (DWORD a = 0u; user_only && a < dacl->AceCount; a++) {
            void *ace = NULL;
            if (!GetAce(dacl, a, &ace) ||
                ((ACE_HEADER *)ace)->AceType != ACCESS_ALLOWED_ACE_TYPE ||
                !EqualSid((PSID)&((ACCESS_ALLOWED_ACE *)ace)->SidStart, user.user.User.Sid))
                user_only = false;
        }
        CHECK(no_read_up, "object %u: a lower integrity level cannot read it", i);
        CHECK(user_only, "object %u: only this user's processes may open it", i);
        if (descriptor) LocalFree(descriptor);
    }
    nk_platform_guest_memory_channel_close(&channel);
}
#endif

/* An asynchronous transport keeps the request it was handed until it answers: the strings stay
 * valid after rc_client's server_call has returned and its own request buffer is gone. */
static void test_deferred_transport_request_outlives_the_call(uint8_t *ram) {
    static Held d;
    memset(&d, 0, sizeof d);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, held_transport, &d);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    CHECK(d.queued == 1, "one request waits (%d)", d.queued);
    scribble_stack();
    if (d.queued == 1) {
        CHECK(has_prefix_n(d.q[0].url, "https://retroachievements.org/dorequest.php"),
              "the waiting request's URL is intact after server_call returned");
        CHECK(has_prefix_n(d.q[0].post_data, "r=login2&u=Player&"),
              "the waiting request's post data is intact after server_call returned");
    }
    held_pump(&d);
    NkAchEvent ev[8];
    const size_t n = take(ach, ev, 8);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_OK) >= 0, "the late answer signs in");
    nk_ach_destroy(ach);
}

/* nk_ach_destroy while an unlock is still in flight: the late answer reaches a client that is
 * still whole, and the bridge is freed once it arrives (ASan or a crash shows a use after free). */
static void test_destroy_with_a_request_in_flight(uint8_t *ram) {
    static Held d;
    memset(&d, 0, sizeof d);
    d.fake.award_status = 200;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, held_transport, &d);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    nk_ach_begin_login(ach, "Player", "TOKEN");
    held_pump(&d);
    nk_ach_begin_load_game(ach, HASH);
    held_pump(&d);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_game_loaded(ach), "game loaded");
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    const int waiting = d.queued - d.answered;
    CHECK(waiting == 1 && has_prefix_n(d.q[d.answered].post_data, "r=awardachievement&"),
          "the award waits for its answer (%d waiting)", waiting);
    nk_ach_destroy(ach);
    /* What the heap held for the client is reused before the late answer arrives. */
    void *churn[64];
    for (int i = 0; i < 64; i++) {
        churn[i] = malloc(64u << (i % 8));
        if (churn[i]) memset(churn[i], 0xa5, 64u << (i % 8));
    }
    held_pump(&d);
    for (int i = 0; i < 64; i++) free(churn[i]);
    CHECK(d.answered == d.queued, "every request was answered");
}

/* A transport that reached no server gives no text: the failure still says why. */
static void test_no_server_failures_name_a_reason(uint8_t *ram) {
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];

    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.login_status = NK_ACH_HTTP_CLIENT_ERROR;
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    int failed = has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED);
    CHECK(failed >= 0 && strstr(ev[failed].message, "no response") != NULL,
          "LOGIN_FAILED names the missing answer (got \"%s\")", failed >= 0 ? ev[failed].message : "");
    nk_ach_destroy(ach);

    ach = nk_ach_create(&mem, silent_transport, NULL);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    failed = has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED);
    CHECK(failed >= 0 && strstr(ev[failed].message, "no response") != NULL,
          "done(NULL) names the missing answer (got \"%s\")", failed >= 0 ? ev[failed].message : "");
    nk_ach_destroy(ach);

    memset(&fake, 0, sizeof fake);
    fake.award_status = NK_ACH_HTTP_CLIENT_ERROR;
    memset(ram, 0, USER_RAM_SIZE);
    ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    nk_ach_begin_load_game(ach, HASH);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    failed = has_event(ev, n, NK_ACH_EVENT_SERVER_ERROR);
    CHECK(failed >= 0 && ev[failed].message[0] != '\0',
          "an award that reached no server is a SERVER_ERROR with a reason (got \"%s\")",
          failed >= 0 ? ev[failed].message : "");
    nk_ach_destroy(ach);
}

/* NK_ACH_HTTP_RETRY at a token sign-in ends that sign-in as LOGIN_UNREACHABLE: rc_client
 * retries only unlocks and leaderboard submissions, as the header says, so the caller retries the
 * sign-in when nk_ach_token_login_due says so. */
static void test_retry_at_login_is_not_retried(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.login_status = NK_ACH_HTTP_RETRY;
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    for (int i = 0; i < 8; i++) nk_ach_idle(ach);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE) >= 0 &&
              has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) < 0,
          "a retry at sign-in ends the sign-in as unreachable");
    CHECK(fake.requests == 1, "rc_client did not retry the sign-in (%d requests)", fake.requests);
    CHECK(!nk_ach_logged_in(ach), "not logged in");
    nk_ach_destroy(ach);
}

/* An achievement whose trigger this rcheevos cannot parse is reported off. */
static void test_unparsable_achievement_is_reported(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.sets_body = k_sets_parse_error;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    nk_ach_begin_load_game(ach, HASH);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int loaded = has_event(ev, n, NK_ACH_EVENT_GAME_LOADED);
    CHECK(loaded >= 0, "game loads");
    const int disabled = has_event(ev, n, NK_ACH_EVENT_DISABLED);
    CHECK(disabled >= 0, "the unparsable achievement is reported off");
    if (disabled >= 0)
        CHECK(ev[disabled].id == 5503u &&
                  strcmp(ev[disabled].message, "this version cannot read its definition") == 0,
              "DISABLED names 5503 in the bridge's words (got %u: %s)", ev[disabled].id,
              ev[disabled].message);
    nk_ach_destroy(ach);
}

/* The server's set for this hash is for another console: it is not run on PSP memory. */
static void test_set_for_another_console_is_refused(uint8_t *ram) {
    Fake fake;
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.sets_body = k_sets_other_console;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_begin_login(ach, "Player", "TOKEN");
    nk_ach_begin_load_game(ach, HASH);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) < 0, "a set for console 12 is not loaded");
    const int failed = has_event(ev, n, NK_ACH_EVENT_GAME_FAILED);
    CHECK(failed >= 0 && strstr(ev[failed].message, "console 12") != NULL,
          "GAME_FAILED names the console (got \"%s\")", failed >= 0 ? ev[failed].message : "");
    CHECK(!nk_ach_game_loaded(ach), "no game loaded");
    ram[ACH_ADDR] = 5;
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) < 0, "nothing unlocks");
    CHECK(find_request(&fake, "r=awardachievement&") < 0, "no award is sent");
    nk_ach_destroy(ach);
}

/* A client over the deferred transport, signed in. NULL (with a failure counted) when it cannot be. */
static NkAch *deferred_login(uint8_t *ram, Deferred *d) {
    memset(d, 0, sizeof *d);
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, deferred_transport, d);
    CHECK(ach != NULL, "create");
    if (!ach) return NULL;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    CHECK(deliver(d, "r=login2&", 200, k_login), "the login request waits for its answer");
    CHECK(nk_ach_logged_in(ach), "logged in");
    return ach;
}

/* rcheevos LOCAL DELTA (rc_client_start_session_callback): the set reply names a game but no set,
 * so the load fails while the session request is still out. When that session reply then carries a
 * server error, rc_client_end_load_state frees the abandoned load; upstream at the pin went on to
 * report the error on the freed load, calling its callback a second time and freeing it again. */
static void test_session_error_after_failed_load(uint8_t *ram) {
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    static const char no_sets[] =
        "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
        "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\",\"Sets\":[]}";
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(&d, "r=achievementsets&", 200, no_sets), "the set request waits for its answer");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(count_events(ev, n, NK_ACH_EVENT_GAME_FAILED) == 1, "a reply with no set fails the load once");
    CHECK(deliver(&d, "r=startsession&", 500, "{\"Success\":false,\"Error\":\"Server failure\"}"),
          "the session request was still out when the load failed");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(count_events(ev, n, NK_ACH_EVENT_GAME_FAILED) == 0,
          "the session error is not reported again on the abandoned load (%d GAME_FAILED)",
          count_events(ev, n, NK_ACH_EVENT_GAME_FAILED));
    CHECK(!nk_ach_game_loaded(ach), "no game loaded");
    CHECK(d.count == 0, "nothing left in flight (%d)", d.count);
    nk_ach_destroy(ach);
}

/* Loads the synthetic game over the deferred transport and earns 5501, leaving its award request
 * waiting. False (with a failure counted) when it cannot. */
static int deferred_unlock(NkAch *ach, uint8_t *ram, Deferred *d) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(d, "r=achievementsets&", 200, k_sets), "the set request waits");
    CHECK(deliver(d, "r=startsession&", 200, k_session), "the session request waits");
    CHECK(nk_ach_game_loaded(ach), "game loaded");
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) >= 0, "5501 unlocks");
    for (int i = 0; i < d->count; i++)
        if (starts_with(d->q[i].post, "r=awardachievement&")) return 1;
    CHECK(0, "the award request waits for its answer");
    return 0;
}

/* rcheevos LOCAL DELTA (rc_client_award_achievement_callback): the mastering award's answer
 * arrives after the game was unloaded for the next load. Upstream at the pin walked
 * client->game->subsets with client->game NULL. */
static void test_award_reply_after_unload(uint8_t *ram) {
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    if (deferred_unlock(ach, ram, &d)) {
        /* The next load unloads this game at once and leaves its own set request waiting. */
        CHECK(nk_ach_begin_load_game(ach, "fedcba9876543210fedcba9876543210"), "the next load starts");
        CHECK(!nk_ach_game_loaded(ach), "the game is unloaded");
        CHECK(deliver(&d, "r=awardachievement&", 200, k_award),
              "the award request was still out when the game was unloaded");
        CHECK(!nk_ach_game_loaded(ach), "still no game loaded");
    }
    drain(&d);
    nk_ach_destroy(ach);
}

/* rcheevos LOCAL DELTA (rc_client_award_achievement_callback): when the server awards another
 * achievement, the error names both IDs. Upstream at the pin passed error_message (NULL on this
 * path) for the second %u. */
static void test_award_of_another_id_is_logged(uint8_t *ram) {
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    g_log_award[0] = '\0';
    rc_client_enable_logging(nk_ach_rc_client(ach), RC_CLIENT_LOG_LEVEL_WARN, award_log);
    if (deferred_unlock(ach, ram, &d)) {
        static const char other[] =
            "{\"Success\":true,\"Score\":0,\"SoftcoreScore\":17,\"AchievementID\":9999,"
            "\"AchievementsRemaining\":1}";
        CHECK(deliver(&d, "r=awardachievement&", 200, other), "the award request waits");
        CHECK(strcmp(g_log_award, "Awarded achievement 9999 instead of 5501") == 0,
              "the log names the awarded and the requested achievement: \"%s\"", g_log_award);
    }
    drain(&d);
    nk_ach_destroy(ach);
}

/* The synthetic set with achievement 5501's MemAddr and Author replaced. */
static void sets_with(char *out, size_t size, const char *memaddr, const char *author) {
    snprintf(out, size,
             "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
             "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
             "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":\"Core\",\"Type\":\"core\","
             "\"ImageIconUrl\":\"\",\"Achievements\":["
             "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\","
             "\"Flags\":3,\"Points\":5,\"MemAddr\":%s,\"Author\":%s,"
             "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000}"
             "],\"Leaderboards\":[]}]}",
             memaddr, author);
}

/* rcheevos LOCAL DELTA (rc_json_get_required_string, upstream 8409479c #577): a set whose
 * achievement has "MemAddr": null fails the load. Upstream at the pin took null as a present
 * required string, and activating the set passed the NULL definition to strlen. An achievement
 * whose author is null (a deleted user) still loads, as upstream #577 keeps it. */
static void test_null_required_string(uint8_t *ram) {
    char body[1024];
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    sets_with(body, sizeof body, "null", "\"Synthetic\"");
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(&d, "r=achievementsets&", 200, body), "the set request waits for its answer");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int failed = has_event(ev, n, NK_ACH_EVENT_GAME_FAILED);
    CHECK(failed >= 0, "a set with \"MemAddr\": null fails the load");
    if (failed >= 0)
        CHECK(strstr(ev[failed].message, "MemAddr") != NULL, "the error names MemAddr: %s",
              ev[failed].message);
    CHECK(!nk_ach_game_loaded(ach), "no game loaded");
    drain(&d);
    nk_ach_destroy(ach);

    ach = deferred_login(ram, &d);
    if (!ach) return;
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    sets_with(body, sizeof body, "\"0xH800100=5\"", "null");
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(&d, "r=achievementsets&", 200, body), "the set request waits for its answer");
    CHECK(deliver(&d, "r=startsession&", 200, k_session), "the session request waits");
    CHECK(nk_ach_game_loaded(ach), "an achievement whose author is null still loads");
    drain(&d);
    nk_ach_destroy(ach);
}

/* A client over the deferred transport whose login request waits for its answer. */
static NkAch *deferred_login_waiting(uint8_t *ram, Deferred *d) {
    memset(d, 0, sizeof *d);
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, deferred_transport, d);
    CHECK(ach != NULL, "create");
    if (!ach) return NULL;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "login starts");
    return ach;
}

/* rcheevos LOCAL DELTA (rc_json_parse_field, upstream 8409479c #577): a reply nested deeper than
 * 32 arrays is refused as invalid JSON. Upstream at the pin recursed once per '[' with no limit,
 * so a reply of a million '[' overflowed the native stack. */
static void test_deep_json_is_refused(uint8_t *ram) {
    static const char prefix[] = "{\"Success\":true,\"User\":";
    const size_t depth = (size_t)1u << 20;
    const size_t len = sizeof prefix - 1u + depth;
    char *body = (char *)malloc(len + 1u);
    CHECK(body != NULL, "out of memory");
    if (!body) return;
    memcpy(body, prefix, sizeof prefix - 1u);
    memset(body + sizeof prefix - 1u, '[', depth);
    body[len] = '\0';
    Deferred d;
    NkAch *ach = deferred_login_waiting(ram, &d);
    if (ach) {
        CHECK(deliver_n(&d, "r=login2&", 200, body, len), "the login request waits for its answer");
        NkAchEvent ev[NK_ACH_EVENT_QUEUE];
        const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_FAILED) >= 0, "a reply nested 2^20 deep fails the login");
        CHECK(!nk_ach_logged_in(ach), "not logged in");
        drain(&d);
        nk_ach_destroy(ach);
    }
    free(body);
}

/* rcheevos LOCAL DELTA (rc_json_parse_server_response): an answer with body_length 0 is an empty
 * body whatever its pointer points at. Upstream at the pin read body[0] past the length, so a 504
 * whose zero-length body pointed at a non-NUL byte lost its "Request has timed out." message. */
static void test_empty_body_reads_nothing(uint8_t *ram) {
    static const char after[] = "x";
    Deferred d;
    NkAch *ach = deferred_login_waiting(ram, &d);
    if (!ach) return;
    CHECK(deliver_n(&d, "r=login2&", 504, after, 0u), "the login request waits for its answer");
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    /* A 504 is no answer from the server: the token sign-in is unreachable, not refused. */
    const int failed = has_event(ev, n, NK_ACH_EVENT_LOGIN_UNREACHABLE);
    CHECK(failed >= 0, "a 504 with no body ends the login as unreachable");
    if (failed >= 0)
        CHECK(strstr(ev[failed].message, "Request has timed out.") != NULL,
              "the empty 504 reads as a timeout: \"%s\"", ev[failed].message);
    drain(&d);
    nk_ach_destroy(ach);
}

/* ---- arrays that hold a non-object (rcheevos LOCAL DELTA, upstream c0a3ebdd #553) ---------- */

static rc_api_server_response_t reply(const char *body) {
    rc_api_server_response_t r;
    memset(&r, 0, sizeof r);
    r.body = body;
    r.body_length = strlen(body);
    r.http_status_code = 200;
    return r;
}

#define SETS_HEAD                                                                              \
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"         \
    "\"ImageIconUrl\":\"\",\"Sets\":"
#define SET_HEAD                                                                               \
    "[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":\"Core\",\"Type\":\"core\","        \
    "\"ImageIconUrl\":\"\","
#define ONE_ACH                                                                                \
    "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\",\"Flags\":3," \
    "\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\",\"BadgeName\":\"00001\","  \
    "\"Created\":1700000000,\"Modified\":1700000000}"
#define ONE_LB                                                                                 \
    "{\"ID\":7701,\"Title\":\"Score\",\"Description\":\"The watched byte\","                  \
    "\"Mem\":\"STA:0xH800100=1::CAN:0xH800100=2::SUB:0xH800100=3::VAL:0xH800100\","             \
    "\"Format\":\"VALUE\"}"

/* The rapi parsers count every element of an array, but fill only the objects up to the first
 * entry that is not one. Upstream at the pin returned RC_OK with the rest of the count left as
 * uninitialized memory, which rc_client then read as pointers (rc_client_copy_achievements). Each
 * parser rc_client calls on such a reply now refuses it, with the count cut to what was filled. */
static void test_array_of_primitives_is_refused(void) {
    rc_api_server_response_t r;
    int res;

    rc_api_fetch_game_sets_response_t sets;
    r = reply(SETS_HEAD SET_HEAD "\"Achievements\":[" ONE_ACH "],\"Leaderboards\":[" ONE_LB "]}]}");
    res = rc_api_process_fetch_game_sets_server_response(&sets, &r);
    CHECK(res == RC_OK && sets.num_sets == 1 && sets.sets[0].num_achievements == 1 &&
              sets.sets[0].num_leaderboards == 1,
          "a well-formed set still loads (%d)", res);
    rc_api_destroy_fetch_game_sets_response(&sets);

    r = reply(SETS_HEAD "[1]}");
    res = rc_api_process_fetch_game_sets_server_response(&sets, &r);
    CHECK(res == RC_INVALID_VALUE && sets.num_sets == 0, "\"Sets\":[1] is refused (%d, %u sets)", res,
          (unsigned)sets.num_sets);
    rc_api_destroy_fetch_game_sets_response(&sets);

    r = reply(SETS_HEAD SET_HEAD "\"Achievements\":[" ONE_ACH ",1],\"Leaderboards\":[]}]}");
    res = rc_api_process_fetch_game_sets_server_response(&sets, &r);
    CHECK(res == RC_INVALID_VALUE && sets.sets[0].num_achievements == 1,
          "\"Achievements\":[{...},1] is refused (%d)", res);
    rc_api_destroy_fetch_game_sets_response(&sets);

    r = reply(SETS_HEAD SET_HEAD "\"Achievements\":[],\"Leaderboards\":[" ONE_LB ",1]}]}");
    res = rc_api_process_fetch_game_sets_server_response(&sets, &r);
    CHECK(res == RC_INVALID_VALUE && sets.sets[0].num_leaderboards == 1,
          "\"Leaderboards\":[{...},1] is refused (%d)", res);
    rc_api_destroy_fetch_game_sets_response(&sets);

    rc_api_start_session_response_t session;
    r = reply("{\"Success\":true,\"HardcoreUnlocks\":[111,112,113],"
              "\"Unlocks\":[{\"ID\":114,\"When\":1234567840}],\"ServerNow\":1234577777}");
    res = rc_api_process_start_session_server_response(&session, &r);
    CHECK(res == RC_INVALID_VALUE && session.num_unlocks == 1 && session.num_hardcore_unlocks == 0,
          "\"HardcoreUnlocks\":[111,...] is refused (%d, %u hardcore)", res,
          (unsigned)session.num_hardcore_unlocks);
    rc_api_destroy_start_session_response(&session);

    r = reply("{\"Success\":true,\"Unlocks\":[{\"ID\":114,\"When\":1234567840},7]}");
    res = rc_api_process_start_session_server_response(&session, &r);
    CHECK(res == RC_INVALID_VALUE && session.num_unlocks == 1, "\"Unlocks\":[{...},7] is refused (%d)", res);
    rc_api_destroy_start_session_response(&session);

    rc_api_submit_lboard_entry_response_t lboard;
    r = reply("{\"Success\":true,\"Response\":{\"Score\":5,\"BestScore\":5,"
              "\"RankInfo\":{\"Rank\":1,\"NumEntries\":\"2\"},"
              "\"TopEntries\":[{\"User\":\"Player\",\"Rank\":1,\"Score\":5},1]}}");
    res = rc_api_process_submit_lboard_entry_server_response(&lboard, &r);
    CHECK(res == RC_INVALID_VALUE && lboard.num_top_entries == 1, "\"TopEntries\":[{...},1] is refused (%d)",
          res);
    rc_api_destroy_submit_lboard_entry_response(&lboard);

    rc_api_fetch_followed_users_response_t users;
    r = reply("{\"Success\":true,\"Friends\":[1]}");
    res = rc_api_process_fetch_followed_users_server_response(&users, &r);
    CHECK(res == RC_INVALID_VALUE && users.num_users == 0, "\"Friends\":[1] is refused (%d)", res);
    rc_api_destroy_fetch_followed_users_response(&users);

    rc_api_fetch_games_list_response_t games;
    r = reply("{\"Success\":true,\"Response\":[1]}");
    res = rc_api_process_fetch_games_list_server_response(&games, &r);
    CHECK(res == RC_INVALID_VALUE && games.num_entries == 0, "a games list of [1] is refused (%d)", res);
    rc_api_destroy_fetch_games_list_response(&games);

    rc_api_fetch_game_titles_response_t titles;
    res = rc_api_process_fetch_game_titles_server_response(&titles, &r);
    CHECK(res == RC_INVALID_VALUE && titles.num_entries == 0, "a game title list of [1] is refused (%d)", res);
    rc_api_destroy_fetch_game_titles_response(&titles);

    rc_api_fetch_leaderboard_info_response_t info;
    r = reply("{\"Success\":true,\"LeaderboardData\":{\"LBID\":7701,\"LBFormat\":\"VALUE\","
              "\"LowerIsBetter\":0,\"LBTitle\":\"Score\",\"LBDesc\":\"d\",\"LBMem\":\"m\",\"GameID\":1234,"
              "\"LBAuthor\":\"Synthetic\",\"LBCreated\":\"2023-11-14 22:13:20\","
              "\"LBUpdated\":\"2023-11-14 22:13:20\",\"TotalEntries\":1,\"Entries\":[1]}}");
    res = rc_api_process_fetch_leaderboard_info_server_response(&info, &r);
    CHECK(res == RC_INVALID_VALUE && info.num_entries == 0, "leaderboard \"Entries\":[1] is refused (%d)", res);
    rc_api_destroy_fetch_leaderboard_info_response(&info);

    rc_api_fetch_achievement_info_response_t ach_info;
    r = reply("{\"Success\":true,\"AchievementID\":5501,\"Response\":{\"NumEarned\":1,"
              "\"TotalPlayers\":1,\"GameID\":1234,\"RecentWinner\":[1]}}");
    res = rc_api_process_fetch_achievement_info_server_response(&ach_info, &r);
    CHECK(res == RC_INVALID_VALUE && ach_info.num_recently_awarded == 0,
          "\"RecentWinner\":[1] is refused (%d)", res);
    rc_api_destroy_fetch_achievement_info_response(&ach_info);
}

/* The same through the bridge: a set reply whose achievement array holds a number fails the load
 * by name. Upstream at the pin loaded it and copied the second achievement from uninitialized
 * memory. */
static void test_set_with_primitive_entry_fails_load(uint8_t *ram) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(&d, "r=achievementsets&", 200,
                  SETS_HEAD SET_HEAD "\"Achievements\":[" ONE_ACH ",1],\"Leaderboards\":[]}]}"),
          "the set request waits for its answer");
    const size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_FAILED) >= 0, "a set whose achievements hold a number fails the load");
    CHECK(!nk_ach_game_loaded(ach), "no game loaded");
    drain(&d);
    nk_ach_destroy(ach);
}

/* rcheevos LOCAL DELTA (src/rcheevos/alloc.c): an achievement that watches more distinct addresses
 * than one memref list holds. A list's capacity is 16 bits; upstream at the pin sized the new list
 * to the next power of two, so 32769 to 65536 new memrefs truncated it to 0, and the parse then
 * put every memref in the trigger's buffer past the size it had measured (a heap overflow, which
 * AddressSanitizer reports on the upstream bytes). The set must load and the achievement must
 * still unlock when every watched byte reads 5. */
#define MANY_MEMREFS 40000u
#define MANY_BASE 0x10000u /* user RAM offset of the first watched byte */
static void test_achievement_with_many_memrefs_loads(uint8_t *ram) {
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    static const char ach_head[] =
        "{\"ID\":5501,\"Title\":\"Many\",\"Description\":\"Every watched byte reads 5\",\"Flags\":3,"
        "\"Points\":5,\"MemAddr\":\"";
    static const char ach_tail[] =
        "\",\"Author\":\"Synthetic\",\"BadgeName\":\"00001\",\"Created\":1700000000,"
        "\"Modified\":1700000000}],\"Leaderboards\":[]}]}";
    const size_t cap = sizeof(SETS_HEAD SET_HEAD "\"Achievements\":[") + sizeof ach_head +
                       sizeof ach_tail + (size_t)MANY_MEMREFS * 16u;
    char *body = (char *)malloc(cap);
    CHECK(body != NULL, "out of memory");
    if (!body) return;
    size_t len = (size_t)snprintf(body, cap, "%s%s", SETS_HEAD SET_HEAD "\"Achievements\":[", ach_head);
    for (uint32_t i = 0; i < MANY_MEMREFS; i++)
        len += (size_t)snprintf(body + len, cap - len, "%s0xH%06x=5", i ? "_" : "",
                                (unsigned)(0x800000u + MANY_BASE + i));
    len += (size_t)snprintf(body + len, cap - len, "%s", ach_tail);
    CHECK(len < cap, "the set reply fits its buffer");

    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) {
        free(body);
        return;
    }
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver_n(&d, "r=achievementsets&", 200, body, len), "the set request waits for its answer");
    CHECK(deliver(&d, "r=startsession&", 200, k_session), "the session request waits");
    size_t n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int loaded = has_event(ev, n, NK_ACH_EVENT_GAME_LOADED);
    CHECK(loaded >= 0 && ev[loaded].count == 1u, "the set of one achievement over %u addresses loads",
          MANY_MEMREFS);
    CHECK(has_event(ev, n, NK_ACH_EVENT_DISABLED) < 0, "the achievement is not turned off");

    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(has_event(ev, n, NK_ACH_EVENT_UNLOCKED) < 0, "no unlock while the bytes read 0");
    memset(ram + MANY_BASE, 5, MANY_MEMREFS);
    nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
    CHECK(unlocked >= 0 && ev[unlocked].id == 5501u, "the achievement unlocks when all %u bytes read 5",
          MANY_MEMREFS);
    drain(&d);
    nk_ach_destroy(ach);
    free(body);
}

/* Loads the synthetic set with RichPresencePatch set to script (already escaped for JSON) on a
 * signed-in client over the deferred transport. NULL (with a failure counted) when it does not
 * load. */
static NkAch *load_with_rich_presence(uint8_t *ram, Deferred *d, const char *script) {
    static const char head[] =
        "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
        "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"";
    static const char tail[] =
        "\",\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":\"Core\",\"Type\":\"core\","
        "\"ImageIconUrl\":\"\",\"Achievements\":["
        "{\"ID\":5501,\"Title\":\"Five\",\"Description\":\"The watched byte reads 5\","
        "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
        "\"BadgeName\":\"00001\",\"Created\":1700000000,\"Modified\":1700000000}"
        "],\"Leaderboards\":[]}]}";
    const size_t len = sizeof head - 1u + strlen(script) + sizeof tail - 1u;
    char *body = (char *)malloc(len + 1u);
    CHECK(body != NULL, "out of memory");
    if (!body) return NULL;
    snprintf(body, len + 1u, "%s%s%s", head, script, tail);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    NkAch *ach = deferred_login(ram, d);
    if (ach) {
        (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
        CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
        CHECK(deliver_n(d, "r=achievementsets&", 200, body, len), "the set request waits for its answer");
        CHECK(deliver(d, "r=startsession&", 200, k_session), "the session request waits");
        CHECK(nk_ach_game_loaded(ach), "the set with a rich presence script loads");
        if (!nk_ach_game_loaded(ach)) {
            drain(d);
            nk_ach_destroy(ach);
            ach = NULL;
        }
    }
    free(body);
    return ach;
}

/* rcheevos LOCAL DELTA (rc_evaluate_richpresence_display, upstream cab7f7ff #569): an unknown
 * macro's text is the whole "Name(params)" span, so "[Unknown macro]Name(params)" can be longer
 * than the 256-byte tmp it is formatted into. Upstream at the pin took snprintf's untruncated
 * length as the copy length, so a caller buffer larger than tmp received the stack bytes past tmp
 * and a length longer than the text. */
static void test_long_unknown_macro_is_cut(uint8_t *ram) {
    enum { PARAMS = 600 };
    char script[64 + PARAMS];
    int n = snprintf(script, sizeof script, "Display:\\n@Unknown(");
    memset(script + n, 'p', PARAMS);
    snprintf(script + n + PARAMS, sizeof script - (size_t)n - PARAMS, ")");
    Deferred d;
    NkAch *ach = load_with_rich_presence(ram, &d, script);
    if (!ach) return;
    char message[1024];
    memset(message, 'x', sizeof message);
    const size_t got = rc_client_get_rich_presence_message(nk_ach_rc_client(ach), message, sizeof message);
    CHECK(got == 255u, "the unknown macro's text is cut to 255 chars, got %u", (unsigned)got);
    CHECK(memchr(message, '\0', sizeof message) == message + 255, "the message ends after 255 chars");
    CHECK(starts_with(message, "[Unknown macro]Unknown(ppp"), "the message is the unknown macro: %.32s", message);
    int untouched = 1;
    for (size_t i = 256u; i < sizeof message; i++)
        if (message[i] != 'x') untouched = 0;
    CHECK(untouched, "nothing is written past the cut text (no bytes read past the 256-byte tmp)");
    drain(&d);
    nk_ach_destroy(ach);
}

/* rcheevos LOCAL DELTA (rc_parse_richpresence_lookup, upstream cab7f7ff #569): lookups are
 * normally listed in value order. Upstream at the pin inserted each entry into a plain binary
 * tree from its root, so sorted entries built a list: quadratic time to parse, then a count and a
 * flatten that recursed once per entry: 65536 entries overflowed the 2 MB main-thread stack of a
 * Windows build. The entries are now kept in a sorted array and the balanced tree built from it
 * once. The keys are even, so no two entries merge into one range, and the labels repeat (L0 to
 * L6) so the parser's string table stays small. */
#define SORTED_LOOKUP_ENTRIES (1u << 16)
#define RP_ADDR 0x00200u /* user RAM offset the rich presence reads (32 bits) */
static void test_long_sorted_lookup_loads(uint8_t *ram) {
    static const char head[] = "Lookup:L\\n*=odd\\n";
    static const char tail[] = "\\nDisplay:\\n@L(0xX800200)";
    const size_t cap = sizeof head + sizeof tail + (size_t)SORTED_LOOKUP_ENTRIES * 16u;
    char *script = (char *)malloc(cap);
    CHECK(script != NULL, "out of memory");
    if (!script) return;
    size_t len = (size_t)snprintf(script, cap, "%s", head);
    for (uint32_t i = 0; i < SORTED_LOOKUP_ENTRIES; i++)
        len += (size_t)snprintf(script + len, cap - len, "%u=L%u\\n", (unsigned)(2u * i), (unsigned)(i % 7u));
    len += (size_t)snprintf(script + len, cap - len, "%s", tail);
    CHECK(len < cap, "the script fits its buffer");
    Deferred d;
    NkAch *ach = load_with_rich_presence(ram, &d, script);
    free(script);
    if (!ach) return;
    const uint32_t values[4] = {0u, 80000u, 2u * (SORTED_LOOKUP_ENTRIES - 1u), 80001u};
    for (int i = 0; i < 4; i++) {
        char want[16], message[64];
        ram[RP_ADDR + 0] = (uint8_t)values[i];
        ram[RP_ADDR + 1] = (uint8_t)(values[i] >> 8);
        ram[RP_ADDR + 2] = (uint8_t)(values[i] >> 16);
        ram[RP_ADDR + 3] = (uint8_t)(values[i] >> 24);
        nk_ach_frame(ach);
        if (values[i] & 1u)
            snprintf(want, sizeof want, "odd");
        else
            snprintf(want, sizeof want, "L%u", (unsigned)(values[i] / 2u % 7u));
        rc_client_get_rich_presence_message(nk_ach_rc_client(ach), message, sizeof message);
        CHECK(strcmp(message, want) == 0, "the lookup of %u reads %s, got %s", (unsigned)values[i], want,
              message);
    }
    drain(&d);
    nk_ach_destroy(ach);
}

/* rcheevos LOCAL DELTA (rc_runtime_deserialize_progress_sized, upstream e9a6d580 #554): a chunk's
 * size is checked against the bytes left, so it cannot wrap the 32-bit chunk end back inside the
 * state. Upstream at the pin added the size to the offset unchecked: a DONE chunk whose size wraps
 * passed the bounds test, and its checksum was then read from the 15 bytes past the state's stated
 * size, so a state accepted only by reading past its end loaded as RC_OK. The bytes past the
 * stated size here are that checksum, so the over-read is visible as an accepted state. */
static void test_progress_chunk_cannot_wrap(uint8_t *ram) {
    Deferred d;
    NkAch *ach = deferred_login(ram, &d);
    if (!ach) return;
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    CHECK(deliver(&d, "r=achievementsets&", 200, k_sets), "the set request waits for its answer");
    CHECK(deliver(&d, "r=startsession&", 200, k_session), "the session request waits");
    CHECK(nk_ach_game_loaded(ach), "the game loads");
    /* "RAP\n", an unknown 8-byte chunk "PADD", then DONE whose size 0xFFFFFFF0 wraps the chunk
     * end from 28 back to 12. The stated size, 29, ends one byte into the checksum. */
    static const uint8_t prefix[28] = {
        0x52, 0x41, 0x50, 0x0A, 'P', 'A', 'D', 'D', 8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        'D', 'O', 'N', 'E', 0xF0, 0xFF, 0xFF, 0xFF};
    uint8_t state[28 + 16];
    memcpy(state, prefix, sizeof prefix);
    md5_state_t md5;
    md5_init(&md5);
    md5_append(&md5, state, (int)sizeof prefix);
    md5_finish(&md5, state + sizeof prefix);
    const int result = rc_client_deserialize_progress_sized(nk_ach_rc_client(ach), state, sizeof prefix + 1u);
    CHECK(result == RC_INSUFFICIENT_BUFFER, "a chunk size that wraps past the state's end is refused, got %d",
          result);
    drain(&d);
    nk_ach_destroy(ach);
}

/* Review 2026-11-20 (#2847, A): the answer to a load that is no longer the current one raises
 * nothing. rcheevos calls an abandoned load back RC_ABORTED ("The requested game is no longer
 * active") when game B is loaded over it, and when its session answer arrives after
 * nk_ach_unload_game; the player ends the frames of whatever channel is live on GAME_FAILED, so
 * that answer must not reach it. The transport carries one request at a time, so A's answer
 * comes before B's. Routes:
 *   0: A unloaded while its set is on its way, then B;
 *   1: A unloaded while its session is on its way, then B;
 *   2: B loaded over A while A's set is on its way;
 *   3: A unloaded while its session is on its way, and nothing after (the status line keeps
 *      what it said). */
static void test_stale_load_answer_raises_nothing(uint8_t *ram) {
    for (int route = 0; route < 4; route++) {
        Deferred d;
        NkAch *ach = deferred_login(ram, &d);
        if (!ach) return;
        NkAchEvent ev[NK_ACH_EVENT_QUEUE];
        size_t n = 0u;
        (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
        CHECK(nk_ach_begin_load_game(ach, HASH), "route %d: game A starts loading", route);
        if (route == 1 || route == 3)
            CHECK(deliver(&d, "r=achievementsets&", 200, k_sets), "route %d: A's set arrives", route);
        if (route != 2) nk_ach_unload_game(ach);
        if (route != 3) CHECK(nk_ach_begin_load_game(ach, HASH2), "route %d: game B starts", route);
        n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        int failed = has_event(ev, n, NK_ACH_EVENT_GAME_FAILED);
        CHECK(failed < 0, "route %d: abandoning game A's load raises no GAME_FAILED (\"%s\")",
              route, failed >= 0 ? ev[failed].message : "");
        CHECK(deliver(&d, route == 1 || route == 3 ? "r=startsession&" : "r=achievementsets&", 200,
                      route == 1 || route == 3 ? k_session : k_sets),
              "route %d: game A's last request is answered", route);
        n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        failed = has_event(ev, n, NK_ACH_EVENT_GAME_FAILED);
        CHECK(failed < 0, "route %d: the answer to game A's abandoned load raises no GAME_FAILED "
                          "(\"%s\")", route, failed >= 0 ? ev[failed].message : "");
        CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) < 0,
              "route %d: nor does it load anything", route);
        if (route != 3) {
            CHECK(deliver(&d, "r=achievementsets&", 200, k_sets),
                  "route %d: game B's set request is answered", route);
            CHECK(deliver(&d, "r=startsession&", 200, k_session),
                  "route %d: game B's session starts", route);
            n = take(ach, ev, NK_ACH_EVENT_QUEUE);
            CHECK(has_event(ev, n, NK_ACH_EVENT_GAME_LOADED) >= 0 &&
                      has_event(ev, n, NK_ACH_EVENT_GAME_FAILED) < 0 && nk_ach_game_loaded(ach),
                  "route %d: game B loads", route);
            memset(ram, 0, USER_RAM_SIZE);
            for (int i = 0; i < 4; i++) nk_ach_frame(ach);
            ram[ACH_ADDR] = 5;
            nk_ach_frame(ach);
            n = take(ach, ev, NK_ACH_EVENT_QUEUE);
            const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
            CHECK(unlocked >= 0 && ev[unlocked].id == 5501u,
                  "route %d: game B's frames run and its achievement unlocks", route);
        }
        drain(&d);
        nk_ach_destroy(ach);
    }
}

typedef struct LbEntries {
    int calls;
    int result;
    uint32_t num_entries;
    int32_t user_index;
} LbEntries;

static void RC_CCONV lb_entries_done(int result, const char *error_message, rc_client_leaderboard_entry_list_t *list,
                                     rc_client_t *client, void *userdata) {
    LbEntries *out = (LbEntries *)userdata;
    (void)error_message;
    (void)client;
    out->calls++;
    out->result = result;
    if (list) {
        out->num_entries = list->num_entries;
        out->user_index = list->user_index;
        rc_client_destroy_leaderboard_entry_list(list);
    }
}

/* rcheevos LOCAL DELTA (rc_client_fetch_leaderboard_entries_callback, upstream db8ca2e6 #570):
 * leaderboard entries can be fetched before anyone signs in, and the reply then looks for the
 * signed-in user's entry. Upstream at the pin passed the NULL display name to strlen. */
static void test_leaderboard_entries_without_login(uint8_t *ram) {
    Deferred d;
    memset(&d, 0, sizeof d);
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, deferred_transport, &d);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    static const char lbinfo[] =
        "{\"Success\":true,\"LeaderboardData\":{\"LBID\":7001,\"LBFormat\":\"VALUE\",\"LowerIsBetter\":0,"
        "\"LBTitle\":\"Synthetic Board\",\"LBDesc\":\"A synthetic leaderboard\",\"LBMem\":\"\","
        "\"GameID\":1234,\"LBAuthor\":\"Synthetic\",\"LBCreated\":\"2026-01-01 00:00:00\","
        "\"LBUpdated\":\"2026-01-01 00:00:00\",\"Entries\":[{\"User\":\"Someone\",\"Rank\":1,"
        "\"Index\":1,\"Score\":100,\"DateSubmitted\":1700000000}],\"TotalEntries\":1}}";
    LbEntries out = {0, -1, 0u, 0};
    (void)rc_client_begin_fetch_leaderboard_entries(nk_ach_rc_client(ach), 7001u, 1u, 10u, lb_entries_done, &out);
    CHECK(deliver(&d, "r=lbinfo&", 200, lbinfo), "the leaderboard request waits for its answer");
    CHECK(out.calls == 1 && out.result == RC_OK, "the entries arrive once, got %d call(s), result %d", out.calls,
          out.result);
    CHECK(out.num_entries == 1u && out.user_index == -1,
          "one entry and no signed-in user's entry, got %u entries, user index %d", (unsigned)out.num_entries,
          (int)out.user_index);
    drain(&d);
    nk_ach_destroy(ach);
}

/* ---- badge pictures ------------------------------------------------------------------ */

/* A set of three, the second unlocked at the start of the session: the page lists it first.
 * 6001's badge name is fine and the server names a badge URL on another host for it; 6003's
 * badge name carries path characters. */
static const char k_sets_badges[] =
    "{\"Success\":true,\"GameId\":1234,\"Title\":\"Synthetic Game\",\"ConsoleId\":41,"
    "\"ImageIconUrl\":\"\",\"RichPresenceGameId\":1234,\"RichPresencePatch\":\"\","
    "\"Sets\":[{\"AchievementSetId\":1111,\"GameId\":1234,\"Title\":null,\"Type\":\"core\","
    "\"ImageIconUrl\":\"\",\"Achievements\":["
    "{\"ID\":6001,\"Title\":\"First\",\"Description\":\"Locked one\","
    "\"Flags\":3,\"Points\":5,\"MemAddr\":\"0xH800100=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"00001\",\"BadgeURL\":\"https://example.invalid/b.png\","
    "\"BadgeLockedURL\":\"https://example.invalid/b_lock.png\","
    "\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":6002,\"Title\":\"Second\",\"Description\":\"Unlocked one\","
    "\"Flags\":3,\"Points\":10,\"MemAddr\":\"0xH800101=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"A2b\",\"Created\":1700000000,\"Modified\":1700000000},"
    "{\"ID\":6003,\"Title\":\"Third\",\"Description\":\"Locked two\","
    "\"Flags\":3,\"Points\":25,\"MemAddr\":\"0xH800102=5\",\"Author\":\"Synthetic\","
    "\"BadgeName\":\"../x1\",\"Created\":1700000000,\"Modified\":1700000000}"
    "],\"Leaderboards\":[]}]}";
static const char k_session_one_unlock[] =
    "{\"Success\":true,\"Unlocks\":[{\"ID\":6002,\"When\":1700000000}],\"HardcoreUnlocks\":[],"
    "\"ServerNow\":1700000000}";

static uint32_t png_crc(const uint8_t *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static size_t png_put32(uint8_t *out, size_t at, uint32_t v) {
    out[at] = (uint8_t)(v >> 24);
    out[at + 1] = (uint8_t)(v >> 16);
    out[at + 2] = (uint8_t)(v >> 8);
    out[at + 3] = (uint8_t)v;
    return at + 4u;
}

static size_t png_chunk(uint8_t *out, size_t at, const char *type, const uint8_t *data,
                        size_t n) {
    at = png_put32(out, at, (uint32_t)n);
    const size_t start = at;
    memcpy(out + at, type, 4u);
    at += 4u;
    if (n) memcpy(out + at, data, n);
    at += n;
    return png_put32(out, at, png_crc(out + start, n + 4u));
}

/* A project-made w x h RGBA PNG (one solid colour, stored without compression), for the fake
 * media server: no RetroAchievements picture is used. Returns its size; out holds cap bytes. */
static size_t synthetic_png(uint8_t *out, size_t cap, uint32_t w, uint32_t h) {
    static const uint8_t signature[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n'};
    const size_t raw = (size_t)h * (1u + (size_t)w * 4u);
    if (raw > 65535u || cap < raw + 128u) return 0u;
    uint8_t *idat = (uint8_t *)malloc(raw + 11u);
    if (!idat) return 0u;
    size_t n = 0u;
    idat[n++] = 0x78u;
    idat[n++] = 0x01u;
    idat[n++] = 0x01u; /* the last block, stored */
    idat[n++] = (uint8_t)raw;
    idat[n++] = (uint8_t)(raw >> 8);
    idat[n++] = (uint8_t)~raw;
    idat[n++] = (uint8_t)(~raw >> 8);
    const size_t data = n;
    for (uint32_t y = 0; y < h; y++) {
        idat[n++] = 0u;
        for (uint32_t x = 0; x < w; x++) {
            idat[n++] = 0x2Au;
            idat[n++] = 0x7Fu;
            idat[n++] = 0xD4u;
            idat[n++] = 0xFFu;
        }
    }
    uint32_t a = 1u, b = 0u;
    for (size_t i = data; i < n; i++) {
        a = (a + idat[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    n = png_put32(idat, n, (b << 16) | a);
    uint8_t ihdr[13];
    (void)png_put32(ihdr, 0u, w);
    (void)png_put32(ihdr, 4u, h);
    ihdr[8] = 8u;
    ihdr[9] = 6u;
    ihdr[10] = ihdr[11] = ihdr[12] = 0u;
    memcpy(out, signature, sizeof signature);
    size_t at = png_chunk(out, sizeof signature, "IHDR", ihdr, sizeof ihdr);
    at = png_chunk(out, at, "IDAT", idat, n);
    at = png_chunk(out, at, "IEND", NULL, 0u);
    free(idat);
    return at;
}

static int requests_naming(const Fake *f, const char *text) {
    int count = 0;
    for (int i = 0; i < f->requests && i < 16; i++)
        if (strstr(f->log[i], text)) count++;
    return count;
}

static void test_badge_url_is_rcheevos_media_host_only(void) {
    char url[160];
    CHECK(nk_ach_badge_url("00001", false, url, sizeof url) &&
              strcmp(url, "https://media.retroachievements.org/Badge/00001.png") == 0,
          "the unlocked badge is rcheevos' own media URL: %s", url);
    CHECK(nk_ach_badge_url("A2b", true, url, sizeof url) &&
              strcmp(url, "https://media.retroachievements.org/Badge/A2b_lock.png") == 0,
          "the locked badge is rcheevos' _lock variant: %s", url);
    static const char *const names[] = {"", "../x1", "a/b", "a\\b", "a.b", "12345678", "a b",
                                        "%2e", "\xc3\xa9"};
    for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
        CHECK(!nk_ach_badge_name_ok(names[i]) && !nk_ach_badge_url(names[i], false, url, sizeof url) &&
                  url[0] == '\0',
              "badge name \"%s\" is refused", names[i]);
    CHECK(!nk_ach_badge_url("00001", false, url, 20u), "a URL that does not fit is refused");
    static const char *const urls[] = {
        "http://media.retroachievements.org/Badge/1.png",
        "https://media.retroachievements.org.example/Badge/1.png",
        "https://media.retroachievements.org:443/Badge/1.png",
        "https://user@media.retroachievements.org/Badge/1.png",
        "https://retroachievements.org/Badge/1.png",
        "https://media.retroachievements.org/Badge/../1.png",
        "https://media.retroachievements.org/Badge/1.png?x=1",
        "https://media.retroachievements.org/Badge/1.png/",
        "https://media.retroachievements.org/UserPic/Player.png",
        "https://example.invalid/b.png"};
    for (size_t i = 0; i < sizeof urls / sizeof urls[0]; i++)
        CHECK(!nk_ach_badge_url_allowed(urls[i]), "%s is refused", urls[i]);
    CHECK(!nk_ach_url_allowed("https://media.retroachievements.org/Badge/1.png"),
          "the API gate does not take the media host");
}

/* The set is listed unlocked first, then locked, each in the set's order, with the core set's
 * progress, and a badge is fetched from the media host only, by its name alone. */
static void test_badges_and_list_order(uint8_t *ram) {
    Fake fake;
    uint8_t png[20000];
    const size_t png_size = synthetic_png(png, sizeof png, 64u, 64u);
    CHECK(png_size > 0u && nk_ach_badge_png_ok(png, png_size), "the sample badge is a PNG");
    memset(&fake, 0, sizeof fake);
    fake.award_status = 200;
    fake.sets_body = k_sets_badges;
    fake.session_body = k_session_one_unlock;
    memset(ram, 0, USER_RAM_SIZE);
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    NkAch *ach = nk_ach_create(&mem, fake_transport, &fake);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(!nk_ach_request_badge(ach, "00001", false) && fake.requests == 0,
          "signed out: no badge request is sent");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach), "signed in");
    const int before_game = fake.requests;
    CHECK(!nk_ach_request_badge(ach, "00001", false) && fake.requests == before_game,
          "no game loaded: no badge request is sent");
    CHECK(nk_ach_begin_load_game(ach, HASH) && nk_ach_game_loaded(ach), "set loaded");
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);

    NkAchAchievement list[4];
    size_t total = 0u;
    const size_t n = nk_ach_copy_achievement_list(ach, list, 4u, &total);
    CHECK(n == 3u && total == 3u, "three listed (%u of %u)", (unsigned)n, (unsigned)total);
    if (n == 3u) {
        CHECK(strcmp(list[0].title, "Second") == 0 && list[0].unlocked_softcore &&
                  strcmp(list[1].title, "First") == 0 && !list[1].unlocked_softcore &&
                  strcmp(list[2].title, "Third") == 0 && !list[2].unlocked_softcore,
              "unlocked first, then locked in the set's order: %s %s %s", list[0].title,
              list[1].title, list[2].title);
        CHECK(strcmp(list[0].badge_name, "A2b") == 0 && strcmp(list[1].badge_name, "00001") == 0,
              "badge names are copied (%s, %s)", list[0].badge_name, list[1].badge_name);
        CHECK(list[2].badge_name[0] == '\0', "a badge name with path characters is dropped: %s",
              list[2].badge_name);
    }
    NkAchProgress progress;
    CHECK(nk_ach_copy_progress(ach, &progress) && progress.unlocked == 1u &&
              progress.total == 3u && progress.points_unlocked == 10u &&
              progress.points_total == 40u,
          "progress: %u of %u, %u of %u points", progress.unlocked, progress.total,
          progress.points_unlocked, progress.points_total);

    /* Served: the bytes come out as sent, from the URL rcheevos builds, never the set's
     * BadgeURL on another host. */
    fake.badge = png;
    fake.badge_size = png_size;
    int sent = fake.requests;
    CHECK(nk_ach_request_badge(ach, "00001", true), "a locked badge is asked for");
    CHECK(fake.requests == sent + 1 &&
              strcmp(fake.log[sent], "GET https://media.retroachievements.org/Badge/00001_lock.png") == 0,
          "one GET of the _lock picture, with no post data: %s",
          fake.requests > sent ? fake.log[sent] : "");
    NkAchBadge badge;
    CHECK(nk_ach_take_badge(ach, &badge) && badge.ok && badge.locked &&
              strcmp(badge.name, "00001") == 0 && badge.size == png_size &&
              memcmp(badge.png, png, png_size) == 0,
          "the served picture is handed out whole (%s)", badge.why);
    nk_ach_badge_free(&badge);
    CHECK(!nk_ach_take_badge(ach, &badge), "taken once");
    CHECK(requests_naming(&fake, "example.invalid") == 0, "the set's BadgeURL host is never asked");
    sent = fake.requests;
    CHECK(!nk_ach_request_badge(ach, "../x1", false) && fake.requests == sent,
          "path characters in a badge name: nothing is sent");

    /* Refused answers: each is a failure the page draws its own icon for. */
    static const struct {
        const char *what;
        size_t size;
        int status;
        const char *why;
    } refusals[] = {{"oversized", NK_ACH_BADGE_MAX_BYTES + 1u, 200, "larger"},
                    {"corrupt", 9u, 200, "not a PNG"},
                    {"missing", 0u, 404, "did not send"},
                    {"unreachable", 0u, NK_ACH_HTTP_RETRY, "no answer"}};
    uint8_t *big = (uint8_t *)calloc(1u, NK_ACH_BADGE_MAX_BYTES + 1u);
    CHECK(big != NULL, "memory");
    if (!big) {
        nk_ach_destroy(ach);
        return;
    }
    memcpy(big, png, png_size);
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        fake.badge = refusals[i].size == 9u ? (const uint8_t *)"not a png" : big;
        fake.badge_size = refusals[i].size;
        fake.badge_status = refusals[i].status;
        CHECK(nk_ach_request_badge(ach, "A2b", false), "%s: asked", refusals[i].what);
        CHECK(nk_ach_take_badge(ach, &badge) && !badge.ok && !badge.png &&
                  strstr(badge.why, refusals[i].why) != NULL,
              "%s: refused by name (%s)", refusals[i].what, badge.why);
        nk_ach_badge_free(&badge);
    }
    /* A picture wider than a badge, whole and well formed, is refused from its header. */
    uint8_t wide[40000];
    const size_t wide_size = synthetic_png(wide, sizeof wide, 129u, 8u);
    fake.badge = wide;
    fake.badge_size = wide_size;
    fake.badge_status = 0;
    CHECK(wide_size > 0u && nk_ach_request_badge(ach, "A2b", false) &&
              nk_ach_take_badge(ach, &badge) && !badge.ok,
          "129 pixels wide is refused (%s)", badge.why);
    nk_ach_badge_free(&badge);
    free(big);

    /* One at a time; an answer the switch, the game or the account ended is dropped. */
    fake.badge = png;
    fake.badge_size = png_size;
    fake.defer = true;
    CHECK(nk_ach_request_badge(ach, "A2b", false) && nk_ach_badge_pending(ach), "held");
    sent = fake.requests;
    CHECK(!nk_ach_request_badge(ach, "00001", false) && fake.requests == sent,
          "a second badge waits for the first");
    nk_ach_set_online(ach, false);
    CHECK(!nk_ach_badge_pending(ach), "switched off: the badge is no longer waited for");
    CHECK(fake_answer_held(&fake) && !nk_ach_take_badge(ach, &badge),
          "switched off: the answer on its way is dropped");
    sent = fake.requests;
    CHECK(!nk_ach_request_badge(ach, "A2b", false) && fake.requests == sent,
          "switched off: no badge request is sent");
    nk_ach_set_online(ach, true);
    CHECK(nk_ach_request_badge(ach, "A2b", false), "on again: asked");
    nk_ach_unload_game(ach);
    CHECK(fake_answer_held(&fake) && !nk_ach_take_badge(ach, &badge),
          "the game ended: the answer is dropped");
    CHECK(nk_ach_begin_load_game(ach, HASH), "loaded again");
    while (fake_answer_held(&fake)) {
        /* the set and the start of the session, one at a time */
    }
    (void)take(ach, ev, NK_ACH_EVENT_QUEUE);
    CHECK(nk_ach_game_loaded(ach) && nk_ach_request_badge(ach, "A2b", false), "asked again");
    (void)nk_ach_sign_out(ach);
    CHECK(fake_answer_held(&fake) && !nk_ach_take_badge(ach, &badge),
          "signed out: the answer is dropped");
    sent = fake.requests;
    CHECK(!nk_ach_request_badge(ach, "A2b", false) && fake.requests == sent,
          "signed out: no badge request is sent");
    nk_ach_destroy(ach);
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
 * The route test below sends the bridge's own requests over a real TCP connection to a server
 * that lives in this process and listens on 127.0.0.1 at a port the system picks, so nothing
 * leaves the machine. Both hosts the bridge names (the API host and the badge host) are mapped
 * to that one server; the server records each request it was sent, whole, and answers by a table
 * written for the test. The server is pumped from the client's own reads, so no thread, sleep
 * or fixed port is needed.
 *
 * lb_ach_transport stands in for the player's request leg (player_ach_http_thread_main in
 * src/player/main.c), which sends through WinHTTP, HTTPS only and with no host override (#4760).
 * It keeps that leg's rules, restated here, not shared with it: a POST for rc_client's requests
 * and a GET for a badge, the request's own content type, the client name nk_ach_user_agent
 * builds and no other header of the player's; no redirect is followed, so a redirect comes back
 * as its own status and the other host is never asked; an answer that declares more than the
 * limit (4 MiB, or a badge's size) is refused as NK_ACH_HTTP_CLIENT_ERROR; a host that does not
 * answer, a connection that ends early and a body that outgrows the limit are NK_ACH_HTTP_RETRY.
 * The bridge receives no headers. test_loopback_sign_in covers the player's header checks. */

#define LB_ACH_BODY_MAX (4u * 1024u * 1024u) /* PLAYER_ACH_HTTP_BODY_MAX in src/player/main.c */
#define LB_REQUESTS_MAX 12u

typedef struct {
    int status;                      /* 200, 302, 404 ... */
    const char *location;            /* Location header, or NULL */
    const char *content_type;        /* Content-Type header, or NULL */
    const unsigned char *body;
    size_t body_size;                /* bytes sent after the headers, then the connection ends */
    long declared_length;            /* Content-Length sent: -1 is body_size */
} LbReply;

/* A request whose text holds match is answered reply; the first rule that matches wins, and a
 * request no rule matches is answered 404. */
typedef struct {
    const char *match;
    LbReply reply;
} LbRule;

#define LB_TEXT(type, text) {200, NULL, type, (const unsigned char *)(text), sizeof(text) - 1u, -1}
#define LB_JSON(text) LB_TEXT("application/json", text)

typedef struct {
    LbSock listener;
    unsigned short port;
    const LbRule *rules;
    size_t rule_count;
    size_t asked;                    /* requests the bridge handed the transport */
    size_t served;                   /* connections the server accepted */
    char requests[LB_REQUESTS_MAX][1536]; /* each request the server read: headers and body */
    LbSock client;
    LbSock conn;
    unsigned char *out;
    size_t out_size;
    size_t out_sent;
    char user_agent[NK_ACH_USER_AGENT_MAX];
} LbServer;

#define LB_REQUIRE(cond)                                                              \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "loopback test setup failed at %s:%d: %s\n", __FILE__,    \
                    __LINE__, #cond);                                                 \
            exit(1);                                                                  \
        }                                                                             \
    } while (0)

static void lb_start(LbServer *srv, const LbRule *rules, size_t count) {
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
    srv->rules = rules;
    srv->rule_count = count;
    /* The client name the player builds for its requests, with a made-up version and system. */
    LB_REQUIRE(nk_ach_user_agent("0.1.0-dev", "Loopback 1.0", srv->user_agent,
                                 sizeof(srv->user_agent)));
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
 * the server's side, which is the client's end of file. */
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

/* The value of a header in an HTTP message's head, as a number; false when it has none. */
static bool lb_header_number(const char *head, const char *head_end, const char *name,
                             unsigned long *value) {
    const char *at = strstr(head, name);
    if (!at || at >= head_end) return false;
    *value = strtoul(at + strlen(name), NULL, 10);
    return true;
}

/* The server's half of one exchange: accept, read the request with its body, queue the answer. */
static void lb_serve_one(LbServer *srv) {
    static const LbReply not_found = LB_TEXT("text/plain", "no");
    char request[sizeof(srv->requests[0])];
    size_t used = 0u;
    size_t wanted = 0u; /* the request's whole size, once its headers are read */
    const LbReply *reply = NULL;
    char head[512];
    int head_size;
    time_t deadline = time(NULL) + 10;
    LB_REQUIRE(srv->conn == LB_INVALID);
    srv->conn = accept(srv->listener, NULL, NULL);
    LB_REQUIRE(srv->conn != LB_INVALID);
    lb_nonblocking(srv->conn);
    request[0] = '\0';
    while (wanted == 0u || used < wanted) {
        int n;
        LB_REQUIRE(used + 1u < sizeof(request) && time(NULL) <= deadline);
        n = (int)recv(srv->conn, request + used, (int)(sizeof(request) - 1u - used), 0);
        if (n > 0) {
            const char *end;
            used += (size_t)n;
            request[used] = '\0';
            end = strstr(request, "\r\n\r\n");
            if (wanted == 0u && end != NULL) {
                unsigned long body = 0ul;
                (void)lb_header_number(request, end, "\r\nContent-Length: ", &body);
                wanted = (size_t)(end + 4 - request) + (size_t)body;
                LB_REQUIRE(wanted < sizeof(request));
            }
        } else {
            LB_REQUIRE(n < 0 && lb_would_block());
        }
    }
    if (srv->served < LB_REQUESTS_MAX) memcpy(srv->requests[srv->served], request, used + 1u);
    srv->served++;
    for (size_t i = 0u; i < srv->rule_count && !reply; i++)
        if (strstr(request, srv->rules[i].match)) reply = &srv->rules[i].reply;
    head_size = snprintf(head, sizeof(head), "HTTP/1.1 %d X\r\n",
                         reply ? reply->status : 404);
    if (!reply) reply = &not_found;
    if (reply->content_type) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Content-Type: %s\r\n", reply->content_type);
    }
    if (reply->location) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Location: %s\r\n", reply->location);
    }
    head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                          "Content-Length: %ld\r\n",
                          reply->declared_length == -1 ? (long)reply->body_size
                                                       : reply->declared_length);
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

/* One request of the bridge over a real connection to the test's server, by the rules of the
 * player's request leg (the comment above lists them), answered before it returns. */
static void lb_ach_transport(void *context, const NkAchRequest *request, NkAchDone done,
                             void *done_context) {
    LbServer *srv = (LbServer *)context;
    NkAchResponse answer = {NULL, 0u, NK_ACH_HTTP_CLIENT_ERROR};
    const bool badge = nk_ach_badge_url_allowed(request->url) && !request->post_data;
    const size_t body_max = badge ? NK_ACH_BADGE_MAX_BYTES : LB_ACH_BODY_MAX;
    const size_t post_size = request->post_data ? strlen(request->post_data) : 0u;
    char host[64], path[256], head[1024];
    unsigned char block[4096];
    unsigned char *body = NULL;
    struct sockaddr_in addr;
    size_t used = 0u, size = 0u;
    unsigned long declared = 0ul;
    bool has_declared, complete = false;
    char *end;
    int head_size, status;
    srv->asked++;
    if ((!badge && !nk_ach_url_allowed(request->url)) ||
        !lb_split_url(request->url, host, sizeof(host), path, sizeof(path))) {
        done(&answer, done_context);
        return;
    }
    answer.http_status = NK_ACH_HTTP_RETRY;
    srv->client = socket(AF_INET, SOCK_STREAM, 0);
    LB_REQUIRE(srv->client != LB_INVALID);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(srv->port);
    if (connect(srv->client, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto finished;
    head_size = snprintf(head, sizeof(head), "%s %s HTTP/1.1\r\nHost: %s\r\nUser-Agent: %s\r\n",
                         request->post_data ? "POST" : "GET", path, host, srv->user_agent);
    if (request->content_type) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Content-Type: %s\r\n", request->content_type);
    }
    if (request->post_data) {
        head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                              "Content-Length: %u\r\n", (unsigned)post_size);
    }
    head_size += snprintf(head + head_size, sizeof(head) - (size_t)head_size,
                          "Connection: close\r\n\r\n");
    LB_REQUIRE(head_size > 0 && (size_t)head_size < sizeof(head));
    LB_REQUIRE(send(srv->client, head, head_size, LB_SEND_FLAGS) == head_size);
    if (post_size) {
        LB_REQUIRE(send(srv->client, request->post_data, (int)post_size, LB_SEND_FLAGS) ==
                   (int)post_size);
    }
    lb_nonblocking(srv->client);
    lb_serve_one(srv);
    for (;;) {
        size_t got = 0u;
        block[used] = 0;
        if (used >= 4u && strstr((const char *)block, "\r\n\r\n")) break;
        LB_REQUIRE(used + 1u < sizeof(block));
        if (lb_recv_some(srv, block + used, sizeof(block) - 1u - used, &got) <= 0) goto finished;
        used += got;
    }
    end = strstr((char *)block, "\r\n\r\n") + 4;
    status = atoi((const char *)block + 9);
    has_declared = lb_header_number((const char *)block, end, "\r\nContent-Length: ", &declared);
    if (has_declared && declared > body_max) {
        answer.http_status = NK_ACH_HTTP_CLIENT_ERROR;
        goto finished;
    }
    body = (unsigned char *)malloc(body_max + 1u);
    LB_REQUIRE(body != NULL);
    size = used - (size_t)(end - (char *)block);
    LB_REQUIRE(size <= body_max);
    memcpy(body, end, size);
    for (;;) {
        size_t got = 0u;
        const int state = lb_recv_some(srv, block, sizeof(block), &got);
        if (state < 0) break;
        if (state == 0) {
            complete = !has_declared || size == declared;
            break;
        }
        if (got > body_max - size) break;
        memcpy(body + size, block, got);
        size += got;
    }
    body[size] = '\0';
    answer.body = (const char *)body;
    answer.body_length = size;
    if (complete) answer.http_status = status;

finished:
    lb_drop_connection(srv);
    done(&answer, done_context);
    free(body);
}

/* The names of a recorded request's form fields, in order and joined by commas: what was sent,
 * without the values. Empty for a request with no body. */
static void lb_form_fields(const char *request, char *out, size_t out_size) {
    const char *at = strstr(request, "\r\n\r\n");
    size_t used = 0u;
    out[0] = '\0';
    if (!at) return;
    at += 4;
    while (*at) {
        const char *equals = strchr(at, '=');
        const char *next = strchr(at, '&');
        size_t length = equals && (!next || equals < next) ? (size_t)(equals - at) : strlen(at);
        if (used + length + 2u > out_size) return;
        if (used) out[used++] = ',';
        memcpy(out + used, at, length);
        used += length;
        out[used] = '\0';
        if (!next) return;
        at = next + 1;
    }
}

/* One recorded request, checked whole: its request line, the host it names, the client name,
 * its content type (NULL: none is sent) and the names of its form fields. */
static void lb_check_request(const LbServer *srv, size_t index, const char *what,
                             const char *line, const char *host, const char *content_type,
                             const char *fields) {
    char expected[320], sent[128];
    const char *request = index < srv->served && index < LB_REQUESTS_MAX ? srv->requests[index]
                                                                         : "";
    CHECK(strncmp(request, line, strlen(line)) == 0 && request[strlen(line)] == '\r',
          "%s: the request line is \"%s\": %.80s", what, line, request);
    snprintf(expected, sizeof expected, "\r\nHost: %s\r\n", host);
    CHECK(strstr(request, expected) != NULL, "%s: sent to %s", what, host);
    snprintf(expected, sizeof expected, "\r\nUser-Agent: %s\r\n", srv->user_agent);
    CHECK(strstr(request, expected) != NULL, "%s: names the player (%s)", what, srv->user_agent);
    if (content_type) {
        snprintf(expected, sizeof expected, "\r\nContent-Type: %s\r\n", content_type);
        CHECK(strstr(request, expected) != NULL, "%s: content type %s", what, content_type);
    } else {
        CHECK(strstr(request, "\r\nContent-Type:") == NULL, "%s: no content type", what);
    }
    CHECK(strstr(request, "\r\nCookie:") == NULL && strstr(request, "\r\nAuthorization:") == NULL,
          "%s: no cookie and no authorization header", what);
    lb_form_fields(request, sent, sizeof sent);
    CHECK(strcmp(sent, fields) == 0, "%s: the form fields are \"%s\", nothing more (got \"%s\")",
          what, fields, sent);
}

static size_t lb_requests_holding(const LbServer *srv, size_t first, const char *text) {
    size_t count = 0u;
    for (size_t i = first; i < srv->served && i < LB_REQUESTS_MAX; i++)
        if (strstr(srv->requests[i], text)) count++;
    return count;
}

/* The route a player's achievements take, end to end on loopback (#4757): sign-in with the
 * password once, the game's set, the session, an unlock earned on guest memory and a badge
 * picture, each sent by the bridge and rc_client over a real TCP connection to a server this test
 * runs on 127.0.0.1 (lb_ach_transport above stands in for the player's own request leg). Every
 * request is checked whole against what the consent card and docs/ONLINE_FEATURES.md ("What is
 * sent") name: the host, the path, the client name and the form fields, nothing more. What the
 * page shows afterwards is read back: the account, the list, the progress and the badge.
 *
 * The fixtures are written for the test, in the shapes RetroAchievements answers with (a login2
 * answer with a token, a core set of two achievements, a session with no earlier unlock, an
 * award's answer, a 64 by 64 PNG badge that arrives over several reads), and the failures a
 * route meets: a host that does not answer, an answer cut short, a web page where the answer
 * should be, an answer that declares more than the limit, and a redirect to another host, which
 * is never asked. Each failure runs at the sign-in the player makes when it starts, with an
 * unlock saved by an earlier session in the queue file: the sign-in fails with a reason, and the
 * queue and its file stay byte for byte as they were. The redirect's own body is the short page a
 * server sends with one. The player also rejects a redirect carrying valid login JSON. With
 * the switch off, nothing is handed to the transport and no connection is made.
 *
 * Not here: the consent card, the sign-in page and the sentences the player shows
 * (test_loopback_sign_in in test_player_ui.py), and the player's own HTTP checks,
 * which the transport above only restates. */
static void test_route_over_loopback(uint8_t *ram) {
    static const char k_page[] = "<!DOCTYPE html><html><body>Not here</body></html>";
    static const char k_form[] = "application/x-www-form-urlencoded";
    static const char k_api[] = "POST /dorequest.php HTTP/1.1";
    uint8_t png[20000];
    const size_t png_size = synthetic_png(png, sizeof png, 64u, 64u);
    const LbRule route[] = {
        {"r=login2&", LB_JSON(k_login)},
        {"r=achievementsets&", LB_JSON(k_sets)},
        {"r=startsession&", LB_JSON(k_session)},
        {"r=awardachievement&", LB_JSON(k_award)},
        {"GET /Badge/00001.png ", {200, NULL, "image/png", png, png_size, -1}},
        {"GET /Badge/00002.png ", LB_TEXT("image/png", k_page)},
    };
    const size_t route_count = sizeof route / sizeof route[0];
    const NkAchMemory mem = {ram, USER_RAM, USER_RAM_SIZE};
    const NkAchPendingUnlock saved = saved_unlock(5501u);
    NkAchEvent ev[NK_ACH_EVENT_QUEUE];
    NkAchQueueLoad report;
    LbServer srv;
    char path[NK_MAX_PATH], token[64];
    uint8_t before[256], after[256];
    size_t n;
    CHECK(png_size > 4096u && nk_ach_badge_png_ok(png, png_size),
          "the badge is a PNG longer than one read (%u bytes)", (unsigned)png_size);
    queue_path(path, sizeof path, "ra-route-selftest.bin");
    remove_queue_files(path);
    memset(ram, 0, USER_RAM_SIZE);

    /* The switch off from the start: every way in is tried, and nothing is sent. */
    lb_start(&srv, route, route_count);
    NkAch *ach = nk_ach_create(&mem, lb_ach_transport, &srv);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    nk_ach_set_online(ach, false);
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "an unlock waits");
    (void)nk_ach_begin_login_with_password(ach, "Player", "hunter2");
    (void)nk_ach_begin_login(ach, "Player", "TOKEN");
    (void)nk_ach_begin_load_game(ach, HASH);
    (void)nk_ach_request_badge(ach, "00001", false);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    nk_ach_replay_pending_unlocks(ach, 1000000u);
    CHECK(srv.asked == 0u && srv.served == 0u,
          "off: nothing reaches the transport or the server (%u asked, %u served)",
          (unsigned)srv.asked, (unsigned)srv.served);
    CHECK(!nk_ach_logged_in(ach) && nk_ach_pending_unlock_count(ach) == 1u,
          "off: nobody is signed in and the unlock still waits");
    nk_ach_destroy(ach);
    lb_finish(&srv);

    /* Switched off with an account signed in and a set loaded, when a badge or a saved unlock
     * would otherwise go out: nothing more is sent. */
    lb_start(&srv, route, route_count);
    ach = nk_ach_create(&mem, lb_ach_transport, &srv);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach) &&
              nk_ach_begin_load_game(ach, HASH) && nk_ach_game_loaded(ach) && srv.served == 3u,
          "signed in with the set loaded, by three requests (%u)", (unsigned)srv.served);
    nk_ach_set_online(ach, false);
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()), "an unlock waits");
    CHECK(!nk_ach_request_badge(ach, "00001", false) && !nk_ach_badge_pending(ach),
          "switched off: a badge is refused");
    nk_ach_replay_pending_unlocks(ach, 1000000u);
    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    (void)nk_ach_begin_load_game(ach, HASH);
    CHECK(srv.asked == 3u && srv.served == 3u && nk_ach_pending_unlock_count(ach) == 1u,
          "switched off: nothing more is sent (%u asked, %u served) and the unlock still waits",
          (unsigned)srv.asked, (unsigned)srv.served);
    nk_ach_destroy(ach);
    lb_finish(&srv);

    /* The route, on: sign-in, the set, the session, an unlock, a badge. */
    lb_start(&srv, route, route_count);
    ach = nk_ach_create(&mem, lb_ach_transport, &srv);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_begin_login_with_password(ach, "Player", "hunter2"), "sign-in starts");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int login = has_event(ev, n, NK_ACH_EVENT_LOGIN_OK);
    CHECK(login >= 0 && strcmp(ev[login].title, "Player") == 0 && nk_ach_logged_in(ach),
          "signed in over the connection, as the account the server names");
    CHECK(srv.served == 1u, "sign-in is one request (%u)", (unsigned)srv.served);
    lb_check_request(&srv, 0u, "sign-in", k_api, NK_ACH_HOST, k_form, "r,u,p");
    CHECK(strstr(srv.requests[0], "\r\n\r\nr=login2&u=Player&p=hunter2") != NULL,
          "sign-in sends the name and the password");
    CHECK(nk_ach_copy_user_token(ach, token, sizeof token) && strcmp(token, "TOKEN") == 0,
          "the server's token is the one the player stores");

    CHECK(nk_ach_begin_load_game(ach, HASH), "load starts");
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int loaded = has_event(ev, n, NK_ACH_EVENT_GAME_LOADED);
    CHECK(loaded >= 0 && ev[loaded].id == 1234u && ev[loaded].count == 2u &&
              nk_ach_game_loaded(ach), "the set loads over the connection");
    CHECK(srv.served == 3u, "the set and the session are two requests (%u)",
          (unsigned)srv.served);
    lb_check_request(&srv, 1u, "the set", k_api, NK_ACH_HOST, k_form, "r,u,t,m");
    CHECK(strstr(srv.requests[1], "&t=TOKEN&m=" HASH) != NULL,
          "the set is asked for by the token and the game hash");
    lb_check_request(&srv, 2u, "the session", k_api, NK_ACH_HOST, k_form, "r,u,t,g,h,m,l");
    CHECK(strstr(srv.requests[2], "&g=1234&h=0&m=" HASH "&l=" RCHEEVOS_VERSION_STRING) != NULL,
          "the session names the game, Casual Mode and the rcheevos version");
    NkAchAchievement list[4];
    size_t total = 0u;
    NkAchProgress progress;
    CHECK(nk_ach_copy_achievement_list(ach, list, 4u, &total) == 2u && total == 2u &&
              strcmp(list[0].title, "Five") == 0 && !list[0].unlocked_softcore &&
              strcmp(list[0].badge_name, "00001") == 0,
          "the page lists the set, locked");
    CHECK(nk_ach_copy_progress(ach, &progress) && progress.unlocked == 0u,
          "nothing unlocked yet (%u of %u)", progress.unlocked, progress.total);

    for (int i = 0; i < 4; i++) nk_ach_frame(ach);
    CHECK(srv.served == 3u, "no unlock, no request");
    ram[ACH_ADDR] = 5;
    nk_ach_frame(ach);
    n = take(ach, ev, NK_ACH_EVENT_QUEUE);
    const int unlocked = has_event(ev, n, NK_ACH_EVENT_UNLOCKED);
    CHECK(unlocked >= 0 && ev[unlocked].id == 5501u && strcmp(ev[unlocked].title, "Five") == 0,
          "the achievement unlocks");
    CHECK(has_event(ev, n, NK_ACH_EVENT_DISCONNECTED) < 0 &&
              has_event(ev, n, NK_ACH_EVENT_SERVER_ERROR) < 0 &&
              nk_ach_pending_unlock_count(ach) == 0u,
          "the server took the unlock: nothing waits");
    CHECK(srv.served == 4u, "the unlock is one request (%u)", (unsigned)srv.served);
    lb_check_request(&srv, 3u, "the unlock", k_api, NK_ACH_HOST, k_form, "r,u,t,a,h,m,v");
    CHECK(strstr(srv.requests[3], "&a=5501&h=0&m=" HASH "&v=") != NULL,
          "the unlock names the achievement, Casual Mode and the game hash");
    CHECK(nk_ach_copy_achievement_list(ach, list, 4u, &total) == 2u &&
              strcmp(list[0].title, "Five") == 0 && list[0].unlocked_softcore &&
              nk_ach_copy_progress(ach, &progress) && progress.unlocked == 1u &&
              progress.points_unlocked == 5u,
          "the page shows it unlocked (%u unlocked, %u points)", progress.unlocked,
          progress.points_unlocked);
    CHECK(lb_requests_holding(&srv, 1u, "hunter2") == 0u, "the password went once");

    NkAchBadge badge;
    CHECK(nk_ach_request_badge(ach, "00001", false), "the badge is asked for");
    CHECK(nk_ach_take_badge(ach, &badge) && badge.ok && badge.size == png_size &&
              memcmp(badge.png, png, png_size) == 0,
          "the picture arrives whole over several reads (%s)", badge.why);
    nk_ach_badge_free(&badge);
    CHECK(srv.served == 5u, "the badge is one request (%u)", (unsigned)srv.served);
    lb_check_request(&srv, 4u, "the badge", "GET /Badge/00001.png HTTP/1.1", NK_ACH_BADGE_HOST,
                     NULL, "");
    CHECK(strstr(srv.requests[4], "Player") == NULL && strstr(srv.requests[4], "TOKEN") == NULL,
          "the badge request names neither the account nor its token");
    CHECK(nk_ach_request_badge(ach, "00002", false), "a second badge is asked for");
    CHECK(nk_ach_take_badge(ach, &badge) && !badge.ok && badge.png == NULL && badge.why[0],
          "a web page labelled image/png is no badge (%s)", badge.why);
    nk_ach_badge_free(&badge);
    CHECK(srv.asked == srv.served && srv.served == 6u,
          "six requests in all, each sent once (%u asked, %u served)", (unsigned)srv.asked,
          (unsigned)srv.served);
    nk_ach_destroy(ach);
    lb_finish(&srv);

    /* What an earlier session left: one unlock in the queue file. */
    ach = nk_ach_create(&mem, NULL, NULL);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_restore_pending_unlock(ach, &saved, player_tag()) &&
              nk_ach_save_queue_file(ach, path) &&
              read_bytes(path, before, sizeof before) == 92u, "the queue file holds one unlock");
    nk_ach_destroy(ach);

    static const struct {
        const char *what;
        bool answers;          /* false: the server has stopped listening */
        LbReply reply;         /* what login2 is answered */
        NkAchEventKind kind;
        const char *message;   /* the event's reason holds this */
    } failures[] = {
        {"a host that does not answer", false, LB_JSON(k_login), NK_ACH_EVENT_LOGIN_UNREACHABLE,
         "no response"},
        {"an answer cut short", true,
         {200, NULL, "application/json", (const unsigned char *)k_login, 40u,
          (long)(sizeof k_login - 1u)},
         NK_ACH_EVENT_LOGIN_UNREACHABLE, ""},
        {"a web page", true, LB_TEXT("text/html", k_page), NK_ACH_EVENT_LOGIN_FAILED, ""},
        {"an answer over the limit", true,
         {200, NULL, "application/json", (const unsigned char *)k_login, sizeof k_login - 1u,
          (long)LB_ACH_BODY_MAX + 1L},
         NK_ACH_EVENT_LOGIN_FAILED, "no response"},
        {"a redirect to another host", true,
         {302, "https://example.invalid/dorequest.php", "text/html",
          (const unsigned char *)k_page, sizeof k_page - 1u, -1},
         NK_ACH_EVENT_LOGIN_FAILED, ""},
    };
    for (size_t i = 0u; i < sizeof failures / sizeof failures[0]; i++) {
        const LbRule rule = {"r=login2&", failures[i].reply};
        lb_start(&srv, &rule, 1u);
        if (!failures[i].answers) lb_stop_listening(&srv);
        ach = nk_ach_create(&mem, lb_ach_transport, &srv);
        CHECK(ach != NULL, "create");
        if (!ach) return;
        CHECK(nk_ach_load_queue_file(ach, path, &report) && report.loaded == 1u,
              "%s: the saved unlock is loaded", failures[i].what);
        CHECK(nk_ach_begin_login(ach, "Player", "TOKEN"), "%s: sign-in starts", failures[i].what);
        n = take(ach, ev, NK_ACH_EVENT_QUEUE);
        const int failed = has_event(ev, n, failures[i].kind);
        CHECK(failed >= 0 && ev[failed].message[0] != '\0' &&
                  strstr(ev[failed].message, failures[i].message) != NULL,
              "%s: the sign-in fails with a reason (%s)", failures[i].what,
              failed >= 0 ? ev[failed].message : "no such event");
        CHECK(has_event(ev, n, NK_ACH_EVENT_LOGIN_OK) < 0 && !nk_ach_logged_in(ach),
              "%s: nobody is signed in", failures[i].what);
        CHECK(srv.asked == 1u && srv.served == (failures[i].answers ? 1u : 0u),
              "%s: one request, and no second one anywhere (%u asked, %u served)",
              failures[i].what, (unsigned)srv.asked, (unsigned)srv.served);
        if (failures[i].answers)
            lb_check_request(&srv, 0u, failures[i].what, k_api, NK_ACH_HOST, k_form, "r,u,t");
        nk_ach_replay_pending_unlocks(ach, 1000000u);
        CHECK(srv.asked == 1u && nk_ach_pending_unlock_count(ach) == 1u,
              "%s: the saved unlock is neither sent nor dropped", failures[i].what);
        CHECK(nk_ach_save_queue_file(ach, path) &&
                  read_bytes(path, after, sizeof after) == 92u && memcmp(before, after, 92u) == 0,
              "%s: the queue file is byte for byte as it was", failures[i].what);
        nk_ach_destroy(ach);
        lb_finish(&srv);
    }

    /* Once sign-in succeeds the saved unlock goes to the server and leaves the file. */
    const LbRule restored[] = {
        {"r=login2&", LB_JSON(k_login)},
        {"r=awardachievement&", LB_JSON(k_award)},
    };
    lb_start(&srv, restored, 2u);
    ach = nk_ach_create(&mem, lb_ach_transport, &srv);
    CHECK(ach != NULL, "create");
    if (!ach) return;
    CHECK(nk_ach_load_queue_file(ach, path, &report) && report.loaded == 1u, "load the queue");
    CHECK(nk_ach_begin_login(ach, "Player", "TOKEN") && nk_ach_logged_in(ach),
          "a good answer signs in");
    nk_ach_replay_pending_unlocks(ach, 1000000u);
    CHECK(nk_ach_pending_unlock_count(ach) == 0u && srv.served == 2u,
          "the saved unlock is sent once the server answers (%u requests)",
          (unsigned)srv.served);
    lb_check_request(&srv, 1u, "the saved unlock", k_api, NK_ACH_HOST, k_form,
                     "r,u,t,a,h,m,o,v");
    CHECK(strstr(srv.requests[1], "&a=5501&h=0&m=" HASH "&o=") != NULL,
          "the saved unlock names the achievement, Casual Mode and the game hash");
    CHECK(nk_ach_save_queue_file(ach, path) && read_bytes(path, after, sizeof after) == 48u,
          "and the queue file is empty again");
    nk_ach_destroy(ach);
    lb_finish(&srv);
    remove_queue_files(path);
}

int main(int argc, char **argv) {
    if (argc == 4 && strcmp(argv[1], "--runtime-child") == 0)
        return runtime_child(argv[2], argv[3]);
    const char *only = argc == 3 && strcmp(argv[1], "--only") == 0 ? argv[2] : NULL;
    uint8_t *ram = (uint8_t *)calloc(1u, USER_RAM_SIZE);
    if (!ram) {
        fprintf(stderr, "out of memory\n");
        return 2;
    }
    RUN(test_url_gate);
    RUN(test_check_request);
    RUN(test_psp_disc_hash);
    RUN_RAM(test_memory_map);
    RUN_RAM(test_other_host_is_refused);
    RUN_RAM(test_no_transport_sends_nothing);
    RUN_RAM(test_login_load_unlock);
    RUN_RAM(test_award_offline_is_pending);
    RUN_RAM(test_set_logic_stays_in_memory);
    RUN_RAM(test_sign_out_discards_saved_unlocks);
    RUN_RAM(test_refused_saved_unlock_does_not_hold_the_queue);
    RUN_RAM(test_saved_unlocks_of_one_game_are_dropped);
    RUN_RAM(test_saved_unlock_due_whenever_one_is_sent);
    RUN_RAM(test_saved_unlock_waits_for_the_server_and_the_account);
    RUN_RAM(test_saved_unlocks_go_only_to_their_account);
    RUN_RAM(test_queue_file_names_its_account);
    RUN_RAM(test_old_queue_file_is_set_aside);
    RUN_RAM(test_unreadable_queue_file_is_kept);
    RUN_RAM(test_queue_file_that_is_not_shown_is_kept);
    RUN_RAM(test_token_sign_in_is_tried_again_when_the_server_returns);
    RUN_RAM(test_every_entry_takes_the_lock);
    RUN_RAM(test_last_achievement_answered_as_the_game_ends);
    RUN_RAM(test_award_retries_end_with_their_account);
    RUN_RAM(test_award_retry_keeps_its_game);
    RUN_RAM(test_refused_live_award_leaves_the_queue);
    RUN_RAM(test_late_answer_after_sign_out_keeps_the_next_unlock);
    RUN_RAM(test_requests_wait_for_the_one_transport_slot);
    RUN_RAM(test_requests_waiting_at_sign_out_are_not_sent);
    RUN_RAM(test_late_replay_answer_leaves_the_next_account);
    RUN_RAM(test_sign_in_ended_by_logout_is_not_tried_again);
    RUN_RAM(test_long_titles_are_cut_at_a_character);
    RUN(test_frames_are_served_while_the_event_loop_is_stalled);
    RUN(test_unlock_toast_is_captioned_retroachievements);
    RUN(test_set_completed_toast_message);
    RUN(test_set_loaded_toast_message);
    RUN(test_badge_file_names);
    RUN(test_notifications_are_read_in_order);
    RUN(test_a_message_being_written_is_not_read);
#ifdef _WIN32
    RUN(test_channel_objects_belong_to_this_user);
#endif
    RUN_RAM(test_deferred_transport_request_outlives_the_call);
    RUN_RAM(test_destroy_with_a_request_in_flight);
    RUN_RAM(test_no_server_failures_name_a_reason);
    RUN_RAM(test_retry_at_login_is_not_retried);
    RUN_RAM(test_unparsable_achievement_is_reported);
    RUN_RAM(test_set_for_another_console_is_refused);
    RUN_RAM(test_award_of_another_id_is_logged);
    RUN_RAM(test_session_error_after_failed_load);
    RUN_RAM(test_award_reply_after_unload);
    RUN_RAM(test_null_required_string);
    RUN_RAM(test_empty_body_reads_nothing);
    RUN_RAM(test_deep_json_is_refused);
    RUN(test_array_of_primitives_is_refused);
    RUN_RAM(test_set_with_primitive_entry_fails_load);
    RUN_RAM(test_achievement_with_many_memrefs_loads);
    RUN_RAM(test_long_unknown_macro_is_cut);
    RUN_RAM(test_long_sorted_lookup_loads);
    RUN_RAM(test_progress_chunk_cannot_wrap);
    RUN_RAM(test_hardcore_cannot_be_turned_on);
    RUN_RAM(test_switched_off_sends_nothing);
    RUN(test_user_agent_names_this_player);
    RUN_RAM(test_password_is_not_left_on_the_stack);
    RUN_RAM(test_refused_password_is_not_left_on_the_stack);
    RUN_RAM(test_no_ping_after_the_game_ends);
    RUN_RAM(test_dropped_events_are_counted);
    RUN_RAM(test_server_text_is_clean_utf8);
    RUN_RAM(test_unlock_refused_while_off_is_sent_after_sign_in);
    RUN_RAM(test_unlock_is_sent_once_after_the_switch_cycles);
    RUN_RAM(test_unlock_earned_offline_is_sent_once_online);
    RUN_RAM(test_account_name_and_separators_are_clean);
    RUN(test_display_name_is_clean_and_fits);
    RUN_RAM(test_unlock_earned_while_its_record_is_sent_goes_once);
    RUN_RAM(test_saved_record_waits_for_rc_clients_award);
    RUN_RAM(test_unlock_earned_after_its_record_was_awarded_is_not_sent);
    RUN_RAM(test_held_award_ends_with_the_bridge);
    RUN_RAM(test_stale_load_answer_raises_nothing);
    RUN_RAM(test_reset_forgets_the_old_guest);
    RUN_RAM(test_progress_comes_back_with_a_state);
    RUN_RAM(test_leaderboard_entries_without_login);
    RUN(test_badge_url_is_rcheevos_media_host_only);
    RUN_RAM(test_badges_and_list_order);
    RUN_RAM(test_route_over_loopback);
    free(ram);
    if (g_failures) {
        fprintf(stderr, "test_nk_achievements: %d failure(s)\n", g_failures);
        return 1;
    }
    if (g_not_run) {
        printf("test_nk_achievements: NOT_RUN: %d case(s) could not run on this host (named "
               "above); every case that ran passed\n", g_not_run);
        return 77;
    }
    printf("test_nk_achievements: PASS\n");
    return 0;
}
