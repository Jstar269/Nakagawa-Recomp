/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Opt-in Steam artwork from SteamGridDB (steam_art.h, #2810). */

#include "steam_art.h"

#include "../ui/nk_ui_text.h"
#include "nk_json.h"
#include "nk_psp_keystore.h"   /* nk_secure_zero */
#include "nk_shared_helpers.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define NK_STEAM_ART_READ_CHUNK 16384u

/* What each slot asks the service for. The path names, the comma-separated filters and the sizes
   are those of the service's own open-source client and Steam plugin (SteamGridDB/node-steamgriddb,
   SteamGridDB/decky-steamgriddb); a logo and an icon have no fixed size. */
typedef struct {
    NkSteamGridSlot slot;
    const char *path;
    const char *dimensions;
} SteamArtKind;

static const SteamArtKind k_kinds[] = {
    {NK_STEAM_GRID_SLOT_PORTRAIT, "grids", "600x900"},
    {NK_STEAM_GRID_SLOT_WIDE, "grids", "460x215,920x430"},
    {NK_STEAM_GRID_SLOT_HERO, "heroes", "1920x620,3840x1240,1600x650"},
    {NK_STEAM_GRID_SLOT_LOGO, "logos", NULL},
    {NK_STEAM_GRID_SLOT_ICON, "icons", NULL}
};

static const SteamArtKind *kind_of(NkSteamGridSlot slot) {
    for (size_t i = 0u; i < sizeof(k_kinds) / sizeof(k_kinds[0]); ++i) {
        if (k_kinds[i].slot == slot) return &k_kinds[i];
    }
    return NULL;
}

const char *nk_steam_art_status_name(NkSteamArtStatus status) {
    switch (status) {
    case NK_STEAM_ART_OK: return "ok";
    case NK_STEAM_ART_OFF: return "off";
    case NK_STEAM_ART_NO_KEY: return "no key";
    case NK_STEAM_ART_NO_TEXT: return "no text";
    case NK_STEAM_ART_NOTHING_FOUND: return "nothing found";
    case NK_STEAM_ART_KEY_REFUSED: return "key refused";
    case NK_STEAM_ART_REFUSED: return "refused";
    case NK_STEAM_ART_TOO_MANY: return "too many";
    case NK_STEAM_ART_SERVICE_ERROR: return "service error";
    case NK_STEAM_ART_NOT_REACHED: return "not reached";
    case NK_STEAM_ART_NO_CLIENT: return "no client";
    case NK_STEAM_ART_OTHER_HOST: return "other host";
    case NK_STEAM_ART_BAD_ANSWER: return "bad answer";
    case NK_STEAM_ART_CUT_SHORT: return "cut short";
    case NK_STEAM_ART_PICTURE_GONE: return "picture gone";
    case NK_STEAM_ART_NOT_PNG: return "not png";
    case NK_STEAM_ART_TOO_LARGE: return "too large";
    case NK_STEAM_ART_NO_MEMORY: return "no memory";
    case NK_STEAM_ART_CANCELLED: return "cancelled";
    }
    return "unknown";
}

const char *nk_steam_art_status_text(NkSteamArtStatus status) {
    switch (status) {
    case NK_STEAM_ART_OFF: return NK_UI_STR(STEAM_ART_OFF);
    case NK_STEAM_ART_NO_KEY: return NK_UI_STR(STEAM_ART_NO_KEY);
    case NK_STEAM_ART_NO_TEXT: return NK_UI_STR(STEAM_ART_NO_TEXT);
    case NK_STEAM_ART_NOTHING_FOUND: return NK_UI_STR(STEAM_ART_NOTHING_FOUND);
    case NK_STEAM_ART_KEY_REFUSED: return NK_UI_STR(STEAM_ART_KEY_REFUSED);
    case NK_STEAM_ART_REFUSED: return NK_UI_STR(STEAM_ART_REFUSED);
    case NK_STEAM_ART_TOO_MANY: return NK_UI_STR(STEAM_ART_TOO_MANY);
    case NK_STEAM_ART_SERVICE_ERROR: return NK_UI_STR(STEAM_ART_SERVICE_ERROR);
    case NK_STEAM_ART_NOT_REACHED: return NK_UI_STR(STEAM_ART_NOT_REACHED);
    case NK_STEAM_ART_NO_CLIENT: return NK_UI_STR(STEAM_ART_NO_CLIENT);
    case NK_STEAM_ART_OTHER_HOST: return NK_UI_STR(STEAM_ART_OTHER_HOST);
    case NK_STEAM_ART_BAD_ANSWER: return NK_UI_STR(STEAM_ART_BAD_ANSWER);
    case NK_STEAM_ART_CUT_SHORT: return NK_UI_STR(STEAM_ART_CUT_SHORT);
    case NK_STEAM_ART_PICTURE_GONE: return NK_UI_STR(STEAM_ART_PICTURE_GONE);
    case NK_STEAM_ART_NOT_PNG: return NK_UI_STR(STEAM_ART_NOT_PNG);
    case NK_STEAM_ART_TOO_LARGE: return NK_UI_STR(STEAM_ART_TOO_LARGE);
    case NK_STEAM_ART_NO_MEMORY: return NK_UI_STR(STEAM_ART_NO_MEMORY);
    case NK_STEAM_ART_OK:
    case NK_STEAM_ART_CANCELLED: break;
    }
    return "";
}

bool nk_steam_art_native_get(void *options, const char *url, const char *allowed_host,
                             const char *key, PackageHttpResponse *response) {
    if (response) memset(response, 0, sizeof(*response));
    if (!url || !allowed_host || !response) return false;
    if (strcmp(allowed_host, NK_STEAM_ART_API_HOST) == 0) {
        return package_builder_native_transport_get_with_key(options, url, NK_STEAM_ART_API_HOST,
                                                             key, response);
    }
    if (key || strcmp(allowed_host, NK_STEAM_ART_IMAGE_HOST) != 0) return false;
    return package_builder_native_transport_request(options, url, NK_STEAM_ART_IMAGE_HOST, "GET",
                                                    NULL, NULL, 0u, response);
}

bool nk_steam_art_key_ok(const char *key) {
    size_t length = 0u;
    if (!key) return false;
    for (; key[length]; ++length) {
        const unsigned char c = (unsigned char)key[length];
        if (length >= NK_STEAM_ART_KEY_MAX || c <= 0x20u || c >= 0x7Fu) return false;
    }
    return length > 0u;
}

/* Text with more in it than spaces and dots: "." and ".." would name another path. */
static bool text_ok(const char *text) {
    size_t length;
    bool some = false;
    if (!text) return false;
    length = strlen(text);
    if (length >= NK_STEAM_ART_TEXT_MAX ||
        !nk_json_validate_utf8((const uint8_t *)text, length)) return false;
    for (size_t i = 0u; i < length; ++i) {
        const unsigned char c = (unsigned char)text[i];
        if (c < 0x20u || c == 0x7Fu) return false;
        if (c != ' ' && c != '.') some = true;
    }
    return some;
}

bool nk_steam_art_search_url(const char *text, char *out, size_t cap) {
    static const char k_prefix[] = NK_STEAM_ART_API_URL_PREFIX "search/autocomplete/";
    static const char k_hex[] = "0123456789ABCDEF";
    size_t used = sizeof(k_prefix) - 1u;
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    if (!text_ok(text) || used >= cap) return false;
    memcpy(out, k_prefix, used);
    for (const unsigned char *c = (const unsigned char *)text; *c; ++c) {
        const bool plain = (*c >= 'A' && *c <= 'Z') || (*c >= 'a' && *c <= 'z') ||
                           (*c >= '0' && *c <= '9') || *c == '-' || *c == '_' || *c == '.' ||
                           *c == '~';
        if (used + (plain ? 1u : 3u) >= cap) {
            out[0] = '\0';
            return false;
        }
        if (plain) {
            out[used++] = (char)*c;
        } else {
            out[used++] = '%';
            out[used++] = k_hex[*c >> 4];
            out[used++] = k_hex[*c & 0x0Fu];
        }
    }
    out[used] = '\0';
    return true;
}

bool nk_steam_art_list_url(NkSteamGridSlot slot, uint64_t game_id, char *out, size_t cap) {
    const SteamArtKind *kind = kind_of(slot);
    int n;
    if (!out || cap == 0u) return false;
    out[0] = '\0';
    if (!kind || game_id == 0u) return false;
    n = snprintf(out, cap,
                 NK_STEAM_ART_API_URL_PREFIX
                 "%s/game/%llu?mimes=image/png&types=static&nsfw=false&humor=false%s%s",
                 kind->path, (unsigned long long)game_id, kind->dimensions ? "&dimensions=" : "",
                 kind->dimensions ? kind->dimensions : "");
    if (n < 0 || (size_t)n >= cap) {
        out[0] = '\0';
        return false;
    }
    return true;
}

/* ---- One request ---- */

static NkSteamArtStatus status_for_http(int http_status, bool picture) {
    if (http_status >= 300 && http_status < 400) return NK_STEAM_ART_OTHER_HOST;
    switch (http_status) {
    case 401: return NK_STEAM_ART_KEY_REFUSED;
    case 403: return NK_STEAM_ART_REFUSED;
    case 404: return picture ? NK_STEAM_ART_PICTURE_GONE : NK_STEAM_ART_NOTHING_FOUND;
    case 429: return NK_STEAM_ART_TOO_MANY;
    default: return NK_STEAM_ART_SERVICE_ERROR;
    }
}

/* Reads the whole body of one GET, at most `max` bytes, into a new buffer. */
static NkSteamArtStatus get_body(NkSteamArtGet get, void *context, const char *url,
                                 const char *host, const char *key, size_t max,
                                 NkSteamArtCancelFn cancelled, void *cancel_context,
                                 uint8_t **out, size_t *out_size) {
    const bool picture = strcmp(host, NK_STEAM_ART_IMAGE_HOST) == 0;
    PackageHttpResponse response;
    NkSteamArtStatus status = NK_STEAM_ART_OK;
    uint8_t *body = NULL;
    size_t used = 0u;
    size_t capacity = 65536u;
    *out = NULL;
    *out_size = 0u;
    if (!package_builder_url_allowed(url, host)) return NK_STEAM_ART_OTHER_HOST;
    if (cancelled && cancelled(cancel_context)) return NK_STEAM_ART_CANCELLED;
    memset(&response, 0, sizeof(response));
    if (!get(context, url, host, key, &response)) {
        if (cancelled && cancelled(cancel_context)) return NK_STEAM_ART_CANCELLED;
        if (response.refused) return NK_STEAM_ART_NO_CLIENT;
        return response.http_status ? status_for_http(response.http_status, picture)
                                    : NK_STEAM_ART_NOT_REACHED;
    }
    if (!response.final_url || !package_builder_url_allowed(response.final_url, host)) {
        status = NK_STEAM_ART_OTHER_HOST;
    } else if (response.http_status != 200) {
        status = status_for_http(response.http_status, picture);
    } else if (response.has_content_length && response.content_length > max) {
        status = NK_STEAM_ART_TOO_LARGE;
    } else if (!response.read) {
        status = NK_STEAM_ART_NOT_REACHED;
    } else if (!(body = (uint8_t *)malloc(capacity))) {
        status = NK_STEAM_ART_NO_MEMORY;
    }
    while (status == NK_STEAM_ART_OK) {
        uint8_t chunk[NK_STEAM_ART_READ_CHUNK];
        size_t got = 0u;
        const bool read = response.read(response.context, chunk, sizeof(chunk), &got);
        if (cancelled && cancelled(cancel_context)) {
            status = NK_STEAM_ART_CANCELLED;
        } else if (!read) {
            status = NK_STEAM_ART_CUT_SHORT;
        } else if (got == 0u) {
            break;
        } else if (got > sizeof(chunk) || got > max - used) {
            status = NK_STEAM_ART_TOO_LARGE;
        } else {
            if (used + got > capacity) {
                size_t grown = capacity;
                uint8_t *bigger;
                while (grown < used + got) grown *= 2u;   /* max is a few megabytes */
                bigger = (uint8_t *)realloc(body, grown);
                if (!bigger) {
                    status = NK_STEAM_ART_NO_MEMORY;
                    break;
                }
                body = bigger;
                capacity = grown;
            }
            memcpy(body + used, chunk, got);
            used += got;
        }
    }
    if (status == NK_STEAM_ART_OK && response.has_content_length &&
        (uint64_t)used != response.content_length) {
        status = NK_STEAM_ART_CUT_SHORT;
    }
    if (response.close) response.close(response.context);
    if (status != NK_STEAM_ART_OK) {
        free(body);
        return status;
    }
    *out = body;
    *out_size = used;
    return NK_STEAM_ART_OK;
}

/* A name from an answer, as a line on the page: control characters become spaces, and a long one
   is cut at a whole character. */
static void copy_name(char *out, size_t cap, const char *text) {
    const unsigned char *in = (const unsigned char *)(text ? text : "");
    size_t left = strlen((const char *)in);
    size_t used = 0u;
    while (left > 0u) {
        size_t length = nk_utf8_char_len(in, left, NK_UTF8_REJECT_C1);
        const bool shown = length > 0u && !(length == 1u && (*in < 0x20u || *in == 0x7Fu));
        if (length == 0u) length = 1u;
        if (used + (shown ? length : 1u) >= cap) break;
        if (shown) {
            memcpy(out + used, in, length);
            used += length;
        } else {
            out[used++] = ' ';
        }
        in += length;
        left -= length;
    }
    out[used] = '\0';
}

/* The year of a time in seconds since 1970, or 0 when it is missing or no plausible release. */
static int year_of(const NkJsonNode *node) {
    int64_t seconds = 0;
    int year = 1970;
    if (!nk_json_get_int64(node, &seconds) || seconds <= 0 || seconds > INT64_C(4102444800)) return 0;
    for (int64_t days = seconds / 86400;; ++year) {
        const int length = (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0)) ? 366 : 365;
        if (days < length) return year;
        days -= length;
    }
}

static bool is_true(const NkJsonNode *object, const char *name) {
    bool value = false;
    const NkJsonNode *node = nk_json_obj_get(object, name);
    return node && nk_json_get_bool(node, &value) && value;
}

static bool read_game(const NkJsonNode *entry, NkSteamArtGame *game) {
    int64_t id = 0;
    memset(game, 0, sizeof(*game));
    if (!nk_json_is_object(entry) || !nk_json_get_int64(nk_json_obj_get(entry, "id"), &id) ||
        id <= 0 || !nk_json_is_string(nk_json_obj_get(entry, "name"))) return false;
    game->id = (uint64_t)id;
    copy_name(game->name, sizeof(game->name), nk_json_get_string(nk_json_obj_get(entry, "name")));
    game->year = year_of(nk_json_obj_get(entry, "release_date"));
    return game->name[0] != '\0';
}

/* `other_host` is set when the entry was fine but for its address. */
static bool read_picture(const NkJsonNode *entry, NkSteamArtPicture *picture, bool *other_host) {
    const NkJsonNode *url;
    const NkJsonNode *mime;
    const NkJsonNode *author;
    const char *address;
    memset(picture, 0, sizeof(*picture));
    if (!nk_json_is_object(entry)) return false;
    url = nk_json_obj_get(entry, "url");
    mime = nk_json_obj_get(entry, "mime");
    author = nk_json_obj_get(entry, "author");
    if (!nk_json_is_string(url) ||
        !nk_json_get_uint32(nk_json_obj_get(entry, "width"), &picture->width) ||
        !nk_json_get_uint32(nk_json_obj_get(entry, "height"), &picture->height) ||
        picture->width == 0u || picture->height == 0u) return false;
    /* The request asked for none of these; an answer that has them anyway is not shown. */
    if (is_true(entry, "nsfw") || is_true(entry, "humor") ||
        (nk_json_is_string(mime) && strcmp(nk_json_get_string(mime), "image/png") != 0)) {
        return false;
    }
    address = nk_json_get_string(url);
    if (strlen(address) >= sizeof(picture->url) ||
        !package_builder_url_allowed(address, NK_STEAM_ART_IMAGE_HOST)) {
        *other_host = true;
        return false;
    }
    snprintf(picture->url, sizeof(picture->url), "%s", address);
    if (nk_json_is_object(author) && nk_json_is_string(nk_json_obj_get(author, "name"))) {
        copy_name(picture->author, sizeof(picture->author),
                  nk_json_get_string(nk_json_obj_get(author, "name")));
    }
    return true;
}

static NkSteamArtStatus read_answer(NkSteamArtTask *task, const uint8_t *body, size_t size) {
    char error[128];
    NkSteamArtStatus status = NK_STEAM_ART_BAD_ANSWER;
    bool other_host = false;
    NkJsonNode *root = nk_json_parse((const char *)body, size, error, sizeof(error));
    const NkJsonNode *data = nk_json_is_object(root) ? nk_json_obj_get(root, "data") : NULL;
    if (data && nk_json_is_array(data) && is_true(root, "success")) {
        const size_t count = nk_json_array_count(data);
        for (size_t i = 0u; i < count; ++i) {
            const NkJsonNode *entry = nk_json_array_get(data, i);
            if (task->work == NK_STEAM_ART_WORK_SEARCH) {
                if (task->game_count == NK_STEAM_ART_GAMES_MAX) break;
                if (read_game(entry, &task->games[task->game_count])) task->game_count++;
            } else {
                if (task->picture_count == NK_STEAM_ART_PICTURES_MAX) break;
                if (read_picture(entry, &task->pictures[task->picture_count], &other_host)) {
                    task->picture_count++;
                }
            }
        }
        status = task->game_count + task->picture_count > 0u ? NK_STEAM_ART_OK
                 : other_host ? NK_STEAM_ART_OTHER_HOST
                              : NK_STEAM_ART_NOTHING_FOUND;
    }
    nk_json_free(root);
    return status;
}

/* The picture at the size the page shows it, whole and never enlarged. */
static bool make_preview(NkUiImage *image) {
    const uint32_t longest = image->width > image->height ? image->width : image->height;
    NkUiImage small;
    if (longest <= NK_STEAM_ART_PREVIEW_SIDE) return true;
    memset(&small, 0, sizeof(small));
    small.width = (uint32_t)((uint64_t)image->width * NK_STEAM_ART_PREVIEW_SIDE / longest);
    small.height = (uint32_t)((uint64_t)image->height * NK_STEAM_ART_PREVIEW_SIDE / longest);
    if (small.width == 0u) small.width = 1u;
    if (small.height == 0u) small.height = 1u;
    small.rgba_pm = (uint8_t *)malloc((size_t)small.width * small.height * 4u);
    if (!small.rgba_pm ||
        !nk_ui_image_resample(image, small.width, small.height, small.rgba_pm)) {
        free(small.rgba_pm);
        return false;
    }
    small.serial = nk_ui_image_new_serial();
    nk_ui_image_free(image);
    *image = small;
    return true;
}

static uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The bytes decide what the picture is, not its address or what the answer called it. */
static NkSteamArtStatus read_png(NkSteamArtTask *task, uint8_t *body, size_t size) {
    static const uint8_t k_signature[8] = {0x89u, 'P', 'N', 'G', 0x0Du, 0x0Au, 0x1Au, 0x0Au};
    NkUiImageLimits limits;
    uint32_t width;
    uint32_t height;
    if (size < sizeof(k_signature) || memcmp(body, k_signature, sizeof(k_signature)) != 0) {
        return NK_STEAM_ART_NOT_PNG;
    }
    if (size >= 24u) {
        width = be32(body + 16);
        height = be32(body + 20);
        if (width > 4096u || height > 4096u ||
            (uint64_t)width * height > NK_STEAM_ART_MAX_PIXELS) return NK_STEAM_ART_TOO_LARGE;
    }
    if (nk_steam_grid_check_picture(body, size) != NK_STEAM_OK) return NK_STEAM_ART_CUT_SHORT;
    limits.max_bytes = NK_STEAM_GRID_PICTURE_MAX_BYTES;
    limits.max_width = 4096u;
    limits.max_height = 4096u;
    if (nk_ui_image_decode_png(body, size, &limits, &task->preview) != NK_UI_IMAGE_OK) {
        return NK_STEAM_ART_CUT_SHORT;
    }
    task->png_width = task->preview.width;
    task->png_height = task->preview.height;
    if (!make_preview(&task->preview)) {
        nk_ui_image_free(&task->preview);
        return NK_STEAM_ART_NO_MEMORY;
    }
    return NK_STEAM_ART_OK;
}

void nk_steam_art_task_run(NkSteamArtTask *task, NkSteamArtGet get, void *context,
                           NkSteamArtCancelFn cancelled, void *cancel_context) {
    const bool picture = task && task->work == NK_STEAM_ART_WORK_PICTURE;
    uint8_t *body = NULL;
    size_t size = 0u;
    if (!task) return;
    if (!get) {
        task->status = NK_STEAM_ART_NO_CLIENT;
    } else if (!picture && !nk_steam_art_key_ok(task->key)) {
        task->status = NK_STEAM_ART_NO_KEY;
    } else {
        /* The key belongs to the API host; the picture's host never sees it. */
        task->status = get_body(get, context, task->url,
                                picture ? NK_STEAM_ART_IMAGE_HOST : NK_STEAM_ART_API_HOST,
                                picture ? NULL : task->key,
                                picture ? NK_STEAM_GRID_PICTURE_MAX_BYTES
                                        : NK_STEAM_ART_JSON_MAX_BYTES,
                                cancelled, cancel_context, &body, &size);
    }
    nk_secure_zero(task->key, sizeof(task->key));
    if (task->status == NK_STEAM_ART_OK) {
        task->status = picture ? read_png(task, body, size) : read_answer(task, body, size);
    }
    if (picture && task->status == NK_STEAM_ART_OK) {
        task->png = body;
        task->png_size = size;
        body = NULL;
    }
    free(body);
}

void nk_steam_art_task_clear(NkSteamArtTask *task) {
    if (!task) return;
    nk_secure_zero(task->key, sizeof(task->key));
    free(task->png);
    task->png = NULL;
    task->png_size = 0u;
    nk_ui_image_free(&task->preview);
}

/* ---- The page ---- */

/* A press is taken while nothing is on its way, or only a request already cancelled: the next one
   then waits for that to come back (nk_steam_art_page_take). */
static bool page_free(const NkSteamArtPage *page) {
    return page && page->open && page->wanted == NK_STEAM_ART_WORK_NONE &&
           (page->busy == NK_STEAM_ART_WORK_NONE || page->cancel);
}

bool nk_steam_art_page_waiting(const NkSteamArtPage *page) {
    return page && page->open && !page_free(page);
}

void nk_steam_art_page_open(NkSteamArtPage *page, const char *title, const char *disc_id) {
    if (!page) return;
    /* A request an earlier page left behind still has to come back and be dropped, and its
       picture is freed by nk_steam_art_page_tidy. */
    page->open = true;
    page->stage = NK_STEAM_ART_STAGE_ASK;
    copy_name(page->title, sizeof(page->title), title);
    copy_name(page->disc_id, sizeof(page->disc_id), disc_id);
    memcpy(page->text, page->title, sizeof(page->text));
    page->slot = NK_STEAM_GRID_SLOT_PORTRAIT;
    page->wanted = NK_STEAM_ART_WORK_NONE;
    page->status = NK_STEAM_ART_OK;
    page->game_count = page->picture_count = 0u;
    page->game = page->picture = 0u;
}

void nk_steam_art_page_close(NkSteamArtPage *page) {
    if (!page) return;
    page->open = false;
    page->stage = NK_STEAM_ART_STAGE_ASK;
    page->wanted = NK_STEAM_ART_WORK_NONE;
    if (page->busy != NK_STEAM_ART_WORK_NONE) page->cancel = true;
}

void nk_steam_art_page_set_text(NkSteamArtPage *page, const char *text) {
    if (!page_free(page)) return;
    copy_name(page->text, sizeof(page->text), text);
    page->status = NK_STEAM_ART_OK;
}

void nk_steam_art_page_set_slot(NkSteamArtPage *page, NkSteamGridSlot slot) {
    if (page_free(page) && kind_of(slot)) page->slot = slot;
}

void nk_steam_art_page_search(NkSteamArtPage *page) {
    if (page_free(page) && page->stage == NK_STEAM_ART_STAGE_ASK) {
        page->wanted = NK_STEAM_ART_WORK_SEARCH;
    }
}

void nk_steam_art_page_pick_game(NkSteamArtPage *page, size_t row) {
    if (!page_free(page) || page->stage != NK_STEAM_ART_STAGE_GAMES || row >= page->game_count) {
        return;
    }
    page->game = row;
    page->wanted = NK_STEAM_ART_WORK_LIST;
}

void nk_steam_art_page_pick_picture(NkSteamArtPage *page, size_t row) {
    if (!page_free(page) || page->stage != NK_STEAM_ART_STAGE_PICTURES ||
        row >= page->picture_count) {
        return;
    }
    page->picture = row;
    page->wanted = NK_STEAM_ART_WORK_PICTURE;
}

bool nk_steam_art_page_back(NkSteamArtPage *page) {
    if (!page || !page->open) return false;
    if (nk_steam_art_page_waiting(page)) {
        page->wanted = NK_STEAM_ART_WORK_NONE;
        if (page->busy != NK_STEAM_ART_WORK_NONE) page->cancel = true;
        return true;
    }
    page->status = NK_STEAM_ART_OK;
    if (page->stage == NK_STEAM_ART_STAGE_ASK) return false;
    page->stage = (NkSteamArtStage)(page->stage - 1);
    return true;
}

bool nk_steam_art_page_take(NkSteamArtPage *page, bool enabled, const char *key,
                            NkSteamArtTask *task) {
    NkSteamArtWork work;
    bool ready = false;
    if (!page || !task || !page->open || page->wanted == NK_STEAM_ART_WORK_NONE ||
        page->busy != NK_STEAM_ART_WORK_NONE) return false;
    work = page->wanted;
    page->wanted = NK_STEAM_ART_WORK_NONE;
    memset(task, 0, sizeof(*task));
    if (!enabled) {
        page->status = NK_STEAM_ART_OFF;
        return false;
    }
    if (!nk_steam_art_key_ok(key)) {
        page->status = NK_STEAM_ART_NO_KEY;
        return false;
    }
    switch (work) {
    case NK_STEAM_ART_WORK_SEARCH:
        ready = nk_steam_art_search_url(page->text, task->url, sizeof(task->url));
        break;
    case NK_STEAM_ART_WORK_LIST:
        ready = page->game < page->game_count &&
                nk_steam_art_list_url(page->slot, page->games[page->game].id, task->url,
                                      sizeof(task->url));
        break;
    case NK_STEAM_ART_WORK_PICTURE:
        ready = page->picture < page->picture_count;
        if (ready) memcpy(task->url, page->pictures[page->picture].url, sizeof(task->url));
        break;
    case NK_STEAM_ART_WORK_NONE: break;
    }
    if (!ready) {
        page->status = NK_STEAM_ART_NO_TEXT;
        return false;
    }
    task->work = work;
    if (work != NK_STEAM_ART_WORK_PICTURE) snprintf(task->key, sizeof(task->key), "%s", key);
    page->busy = work;
    page->cancel = false;
    page->status = NK_STEAM_ART_OK;
    return true;
}

static void page_drop_picture(NkSteamArtPage *page) {
    free(page->png);
    page->png = NULL;
    page->png_size = 0u;
    nk_ui_image_free(&page->preview);
}

void nk_steam_art_page_finish(NkSteamArtPage *page, NkSteamArtTask *task) {
    if (!page || !task) return;
    if (page->open && !page->cancel && page->busy == task->work) {
        page->status = task->status;
        if (task->status == NK_STEAM_ART_OK) {
            switch (task->work) {
            case NK_STEAM_ART_WORK_SEARCH:
                memcpy(page->games, task->games, sizeof(page->games));
                page->game_count = task->game_count;
                page->stage = NK_STEAM_ART_STAGE_GAMES;
                break;
            case NK_STEAM_ART_WORK_LIST:
                memcpy(page->pictures, task->pictures, sizeof(page->pictures));
                page->picture_count = task->picture_count;
                page->stage = NK_STEAM_ART_STAGE_PICTURES;
                break;
            case NK_STEAM_ART_WORK_PICTURE:
                page_drop_picture(page);
                page->png = task->png;
                page->png_size = task->png_size;
                page->png_width = task->png_width;
                page->png_height = task->png_height;
                page->preview = task->preview;
                task->png = NULL;
                memset(&task->preview, 0, sizeof(task->preview));
                page->stage = NK_STEAM_ART_STAGE_PICTURE;
                break;
            case NK_STEAM_ART_WORK_NONE: break;
            }
        }
    }
    page->busy = NK_STEAM_ART_WORK_NONE;
    page->cancel = false;
    nk_steam_art_task_clear(task);
}

void nk_steam_art_page_tidy(NkSteamArtPage *page) {
    if (page && (!page->open || page->stage != NK_STEAM_ART_STAGE_PICTURE)) {
        page_drop_picture(page);
    }
}
