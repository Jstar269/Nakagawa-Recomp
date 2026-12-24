/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Opt-in Steam artwork from SteamGridDB for a game's Add to Steam shortcut (issue #2810).
 *
 * Off by default: no request is made unless the user turned "Get Steam artwork from SteamGridDB"
 * on and entered their own API key. Then every request follows one press:
 *   1. Search     GET https://www.steamgriddb.com/api/v2/search/autocomplete/<the text shown>
 *   2. a game     GET https://www.steamgriddb.com/api/v2/<kind>/game/<its number>?<fixed filters>
 *   3. a picture  GET https://cdn2.steamgriddb.com/... , the address the answer gave for it
 * The key goes with 1 and 2 only. Thumbnails are never loaded: the picture the player picks is
 * loaded once, shown, and written to Steam's folder only on the next press.
 *
 * Every answer is untrusted: sizes are capped, a redirect or an address on another host is
 * refused, the JSON is read by nk_json, and a picture must be one whole PNG (the one format this
 * project decodes) within a pixel cap before it is decoded.
 *
 * This module draws nothing, starts no thread and writes no file. */

#ifndef NK_STEAM_ART_H
#define NK_STEAM_ART_H

#include "../ui/nk_ui_image.h"
#include "nk_steam_shortcuts.h"
#include "package_builder.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The only two hosts; docs/SETUP.md "Network use" and tools/test_prereq_fetcher.py mirror them. */
#define NK_STEAM_ART_API_HOST "www.steamgriddb.com"
#define NK_STEAM_ART_IMAGE_HOST "cdn2.steamgriddb.com"
#define NK_STEAM_ART_API_URL_PREFIX "https://" NK_STEAM_ART_API_HOST "/api/v2/"
#define NK_STEAM_ART_USER_AGENT "NakagawaRecomp/SteamArtwork"

#define NK_STEAM_ART_JSON_MAX_BYTES (1024u * 1024u)
#define NK_STEAM_ART_MAX_PIXELS (8u * 1024u * 1024u)
#define NK_STEAM_ART_PREVIEW_SIDE 320u
#define NK_STEAM_ART_KEY_MAX PACKAGE_HTTP_KEY_MAX
#define NK_STEAM_ART_TEXT_MAX 128u     /* the search text, in bytes */
#define NK_STEAM_ART_URL_MAX 512u
#define NK_STEAM_ART_GAMES_MAX 10u     /* the most of an answer the page lists */
#define NK_STEAM_ART_PICTURES_MAX 12u

typedef enum {
    NK_STEAM_ART_OK = 0,
    NK_STEAM_ART_OFF,              /* the setting is off: nothing was sent */
    NK_STEAM_ART_NO_KEY,           /* no key: nothing was sent */
    NK_STEAM_ART_NO_TEXT,          /* nothing to search for: nothing was sent */
    NK_STEAM_ART_NOTHING_FOUND,    /* an empty answer, or 404 */
    NK_STEAM_ART_KEY_REFUSED,      /* 401 */
    NK_STEAM_ART_REFUSED,          /* 403 */
    NK_STEAM_ART_TOO_MANY,         /* 429 */
    NK_STEAM_ART_SERVICE_ERROR,    /* any other status */
    NK_STEAM_ART_NOT_REACHED,      /* no answer */
    NK_STEAM_ART_NO_CLIENT,        /* this device has no HTTPS client to use */
    NK_STEAM_ART_OTHER_HOST,       /* a redirect, or only addresses on another host */
    NK_STEAM_ART_BAD_ANSWER,       /* not the JSON this module reads */
    NK_STEAM_ART_CUT_SHORT,        /* fewer bytes than announced, or a PNG with no end */
    NK_STEAM_ART_PICTURE_GONE,     /* 404 for the picture itself */
    NK_STEAM_ART_NOT_PNG,
    NK_STEAM_ART_TOO_LARGE,        /* over a byte, side or pixel cap */
    NK_STEAM_ART_NO_MEMORY,
    NK_STEAM_ART_CANCELLED
} NkSteamArtStatus;

/* A stable name for a log, and the one sentence the page shows ("" for OK and CANCELLED). */
const char *nk_steam_art_status_name(NkSteamArtStatus status);
const char *nk_steam_art_status_text(NkSteamArtStatus status);

/* One GET that follows no redirect and hands back whatever status answered. `key` is NULL, or the
 * key for this one request to `allowed_host`. Tests give their own. */
typedef bool (*NkSteamArtGet)(void *context, const char *url, const char *allowed_host,
                              const char *key, PackageHttpResponse *response);
/* The native one; its context is a PackageHttpOptions. It sends the key to
 * NK_STEAM_ART_API_HOST only and refuses any other pairing. */
bool nk_steam_art_native_get(void *options, const char *url, const char *allowed_host,
                             const char *key, PackageHttpResponse *response);

typedef bool (*NkSteamArtCancelFn)(void *context);

typedef struct {
    uint64_t id;
    char name[NK_STEAM_ART_TEXT_MAX];
    int year;                      /* 0 when the answer gives none */
} NkSteamArtGame;

typedef struct {
    char url[NK_STEAM_ART_URL_MAX];
    char author[64];               /* "" when the answer gives none */
    uint32_t width;
    uint32_t height;
} NkSteamArtPicture;

/* A key as one Authorization header can carry it. */
bool nk_steam_art_key_ok(const char *key);
/* The address of a search for exactly `text`, percent-encoded. False for blank text, a control
 * byte, invalid UTF-8 or text over the cap. */
bool nk_steam_art_search_url(const char *text, char *out, size_t cap);
/* The address of the list of `slot`'s pictures for a game: still PNGs of the slot's own shape,
 * with adult and joke pictures left out. */
bool nk_steam_art_list_url(NkSteamGridSlot slot, uint64_t game_id, char *out, size_t cap);

/* ---- One request: what a worker thread runs ---- */

typedef enum {
    NK_STEAM_ART_WORK_NONE = 0,
    NK_STEAM_ART_WORK_SEARCH,
    NK_STEAM_ART_WORK_LIST,
    NK_STEAM_ART_WORK_PICTURE
} NkSteamArtWork;

typedef struct {
    /* What to ask for. */
    NkSteamArtWork work;
    char url[NK_STEAM_ART_URL_MAX];
    char key[NK_STEAM_ART_KEY_MAX + 1u];
    /* What came back. */
    NkSteamArtStatus status;
    NkSteamArtGame games[NK_STEAM_ART_GAMES_MAX];
    size_t game_count;
    NkSteamArtPicture pictures[NK_STEAM_ART_PICTURES_MAX];
    size_t picture_count;
    uint8_t *png;                  /* the picture as it arrived */
    size_t png_size;
    uint32_t png_width;
    uint32_t png_height;
    NkUiImage preview;             /* the same, at most NK_STEAM_ART_PREVIEW_SIDE a side */
} NkSteamArtTask;

/* Makes the task's one request and reads its answer. The key is wiped before it returns. */
void nk_steam_art_task_run(NkSteamArtTask *task, NkSteamArtGet get, void *context,
                           NkSteamArtCancelFn cancelled, void *cancel_context);
/* Frees the picture and wipes the key. */
void nk_steam_art_task_clear(NkSteamArtTask *task);

/* ---- The Find artwork page ---- */

typedef enum {
    NK_STEAM_ART_STAGE_ASK = 0,    /* the text to send and the kind of picture */
    NK_STEAM_ART_STAGE_GAMES,
    NK_STEAM_ART_STAGE_PICTURES,
    NK_STEAM_ART_STAGE_PICTURE     /* the picked picture, loaded and shown */
} NkSteamArtStage;

/* The page asks for work; the owner of the worker starts it (nk_steam_art_page_take) and hands
 * the finished task back (nk_steam_art_page_finish). Both, and nk_steam_art_page_tidy, are called
 * between frames, so a picture on screen is never freed while it is being drawn. */
typedef struct {
    bool open;
    NkSteamArtStage stage;
    char title[NK_STEAM_ART_TEXT_MAX];
    char disc_id[16];
    char text[NK_STEAM_ART_TEXT_MAX];   /* what Search sends */
    NkSteamGridSlot slot;
    NkSteamArtWork wanted;         /* asked for, not started */
    NkSteamArtWork busy;           /* on its way */
    bool cancel;                   /* the request on its way is no longer wanted */
    NkSteamArtStatus status;       /* what the last request came to */
    NkSteamArtGame games[NK_STEAM_ART_GAMES_MAX];
    size_t game_count;
    size_t game;
    NkSteamArtPicture pictures[NK_STEAM_ART_PICTURES_MAX];
    size_t picture_count;
    size_t picture;
    uint8_t *png;
    size_t png_size;
    uint32_t png_width;
    uint32_t png_height;
    NkUiImage preview;
} NkSteamArtPage;

/* Opens on the game's title and the portrait picture. Sends nothing. */
void nk_steam_art_page_open(NkSteamArtPage *page, const char *title, const char *disc_id);
void nk_steam_art_page_close(NkSteamArtPage *page);
/* Whether a request the page still wants is waiting or on its way. */
bool nk_steam_art_page_waiting(const NkSteamArtPage *page);
/* Each is one press; none is taken while a request is on its way. */
void nk_steam_art_page_set_text(NkSteamArtPage *page, const char *text);
void nk_steam_art_page_set_slot(NkSteamArtPage *page, NkSteamGridSlot slot);
void nk_steam_art_page_search(NkSteamArtPage *page);
void nk_steam_art_page_pick_game(NkSteamArtPage *page, size_t row);
void nk_steam_art_page_pick_picture(NkSteamArtPage *page, size_t row);
/* Cancels the request on its way, else goes back one stage. False on the first stage: the page
 * itself closes. */
bool nk_steam_art_page_back(NkSteamArtPage *page);

/* Turns the wanted work into a task. False when there is none, or when the setting is off, the
 * key is missing or the text is blank: `page->status` then says so, and nothing may be sent. */
bool nk_steam_art_page_take(NkSteamArtPage *page, bool enabled, const char *key,
                            NkSteamArtTask *task);
/* Takes the task's answer over, or drops it when the page closed or cancelled. */
void nk_steam_art_page_finish(NkSteamArtPage *page, NkSteamArtTask *task);
/* Frees a picture the page no longer shows. */
void nk_steam_art_page_tidy(NkSteamArtPage *page);

#ifdef __cplusplus
}
#endif

#endif /* NK_STEAM_ART_H */
