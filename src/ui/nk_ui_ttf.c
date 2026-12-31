/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* SDL3_ttf text backend for nk_ui (lane C3b).

   SDL3_ttf is loaded at run time (SDL_LoadObject), so this file needs the
   SDL3_ttf headers to compile but no import library: on a host without the
   shared library nk_ui_ttf_create fails and the caller decides. The player's
   launcher cannot start without it.
   Shaping goes through a custom TTF_TextEngine whose CreateText callback copies
   the draw operations SDL3_ttf computed with HarfBuzz (clusters, kerning and
   per-glyph font fallback); rasterising uses TTF_GetGlyphImageForIndex.

   Compiled only with NK_UI_WITH_SDL_TTF; otherwise every entry is a stub. */

#include "backend/nk_ui_sdlr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_nk_ui_ttf_error[256] = "";

static void nk_ui_ttf_set_error(const char *message) {
    snprintf(g_nk_ui_ttf_error, sizeof(g_nk_ui_ttf_error), "%s",
             message != NULL ? message : "");
}

const char *nk_ui_ttf_last_error(void) {
    return g_nk_ui_ttf_error;
}

#if !defined(NK_UI_WITH_SDL_TTF)

bool nk_ui_ttf_available(void) {
    return false;
}

NkUiTtf *nk_ui_ttf_create(const char *const *library_paths, size_t count) {
    (void)library_paths;
    (void)count;
    nk_ui_ttf_set_error("built without SDL3_ttf headers (NK_UI_WITH_SDL_TTF not defined)");
    return NULL;
}

void nk_ui_ttf_destroy(NkUiTtf *ttf) {
    (void)ttf;
}

bool nk_ui_ttf_add_font(NkUiTtf *ttf, int font, const char *path) {
    (void)ttf;
    (void)font;
    (void)path;
    return false;
}

bool nk_ui_ttf_add_font_deferred(NkUiTtf *ttf, int font, const char *path) {
    (void)ttf;
    (void)font;
    (void)path;
    return false;
}

bool nk_ui_ttf_set_fallback(NkUiTtf *ttf, int font, int fallback) {
    (void)ttf;
    (void)font;
    (void)fallback;
    return false;
}

size_t nk_ui_ttf_loaded_bytes(const NkUiTtf *ttf) {
    (void)ttf;
    return 0u;
}

NkUiTextBackend nk_ui_ttf_backend(NkUiTtf *ttf) {
    NkUiTextBackend none;
    (void)ttf;
    memset(&none, 0, sizeof(none));
    return none;
}

#else /* NK_UI_WITH_SDL_TTF */

#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>
#include <SDL3_ttf/SDL_textengine.h>
#ifdef SR_SDL3VK
#include "sr_coro.h"
#endif

#define NK_UI_TTF_MAX_FONTS 9
#define NK_UI_TTF_MAX_FALLBACKS 3
#define NK_UI_TTF_MAX_DEFERRED 4   /* copies of one deferred font (nk_ui_ttf_add_font_deferred) */
#define NK_UI_TTF_MAX_FACES (1 + NK_UI_TTF_MAX_FALLBACKS)
#define NK_UI_TTF_COVERS_PX 16 /* the size a font is opened at to ask what it has */
#define NK_UI_TTF_MAX_INSTANCES 32
#define NK_UI_TTF_MAX_PX 512
#define NK_UI_TTF_MAX_STRING (1u << 20)
#define NK_UI_TTF_MAX_FONT_FILE (64u * 1024u * 1024u)
/* A font that could not be read or opened is tried again after the first of these waits, then
   after twice the last one each time, up to the second. */
#define NK_UI_TTF_RETRY_MS 2000u
#define NK_UI_TTF_RETRY_MAX_MS 256000u

/* Every SDL3_ttf entry point used, resolved from the shared library. */
#define NK_UI_TTF_FUNCTIONS(X) \
    X(bool, TTF_Init, (void)) \
    X(void, TTF_Quit, (void)) \
    X(TTF_Font *, TTF_OpenFontIO, (SDL_IOStream *, bool, float)) \
    X(void, TTF_CloseFont, (TTF_Font *)) \
    X(void, TTF_SetFontHinting, (TTF_Font *, TTF_HintingFlags)) \
    X(bool, TTF_AddFallbackFont, (TTF_Font *, TTF_Font *)) \
    X(void, TTF_ClearFallbackFonts, (TTF_Font *)) \
    X(bool, TTF_FontHasGlyph, (TTF_Font *, Uint32)) \
    X(int, TTF_GetFontHeight, (const TTF_Font *)) \
    X(int, TTF_GetFontAscent, (const TTF_Font *)) \
    X(bool, TTF_GetStringSize, (TTF_Font *, const char *, size_t, int *, int *)) \
    X(TTF_Text *, TTF_CreateText, (TTF_TextEngine *, TTF_Font *, const char *, size_t)) \
    X(bool, TTF_UpdateText, (TTF_Text *)) \
    X(void, TTF_DestroyText, (TTF_Text *)) \
    X(SDL_Surface *, TTF_GetGlyphImageForIndex, (TTF_Font *, Uint32, TTF_ImageType *))

typedef struct {
#define NK_UI_TTF_MEMBER(ret, name, args) ret (SDLCALL *name) args;
    NK_UI_TTF_FUNCTIONS(NK_UI_TTF_MEMBER)
#undef NK_UI_TTF_MEMBER
} NkUiTtfApi;

/* When something that failed is tried again. */
typedef struct {
    Uint64 wait; /* the wait now running, in ms; 0 when nothing failed */
    Uint64 at;   /* the SDL_GetTicks time it ends */
} NkUiTtfRetry;

typedef struct {
    bool used;
    unsigned char *data; /* from SDL_LoadFile; freed with SDL_free */
    size_t size;
    /* A font registered with nk_ui_ttf_add_font_deferred and not read yet: the paths of its
       copies (SDL_strdup) in the order they are tried, none once one is read.
       `deferred_failed` is set when no copy could be read. */
    char *deferred_paths[NK_UI_TTF_MAX_DEFERRED];
    int deferred_count;
    bool deferred_failed;
    int fallback[NK_UI_TTF_MAX_FALLBACKS];
    int fallback_count;
    NkUiTtfRetry retry; /* of a deferred font whose read failed (nk_ui_ttf_allow_deferred) */
} NkUiTtfFile;

/* One pixel size of one font, with its fallback faces already linked. face[0] is the
   font's own face and face[1 + i] its fallback i, NULL while that fallback is deferred
   and unread (or could not be opened), so a glyph's depth never depends on which
   fallbacks are open. */
typedef struct {
    bool used;
    int font;
    int px;
    uint32_t stamp;
    TTF_Font *face[NK_UI_TTF_MAX_FACES];
    int face_count;
    int ascent;
    int height;
    NkUiTtfRetry retry; /* of the fallbacks that were read but could not be opened */
} NkUiTtfInstance;

struct NkUiTtf {
    SDL_SharedObject *library;
    NkUiTtfApi api;
    bool inited;
    NkUiTtfFile files[NK_UI_TTF_MAX_FONTS];
    NkUiTtfInstance instances[NK_UI_TTF_MAX_INSTANCES];
    uint32_t clock;
    TTF_TextEngine engine;
    TTF_DrawOperation *ops;   /* copy of the last laid-out text's operations */
    int op_count;
    int op_capacity;
    unsigned char *bitmap;    /* A8 scratch handed out by raster() */
    size_t bitmap_capacity;
    size_t loaded_bytes;      /* font file bytes read so far (nk_ui_ttf_loaded_bytes) */
};

bool nk_ui_ttf_available(void) {
    return true;
}

static bool nk_ui_ttf_load_symbols(NkUiTtf *ttf, SDL_SharedObject *library,
                                   char *error, size_t error_size) {
#define NK_UI_TTF_RESOLVE(ret, name, args) \
    ttf->api.name = (ret (SDLCALL *) args)SDL_LoadFunction(library, #name); \
    if (ttf->api.name == NULL) { \
        snprintf(error, error_size, "SDL3_ttf is missing %s", #name); \
        return false; \
    }
    NK_UI_TTF_FUNCTIONS(NK_UI_TTF_RESOLVE)
#undef NK_UI_TTF_RESOLVE
    return true;
}

static bool nk_ui_ttf_engine_create(void *userdata, TTF_Text *text) {
    NkUiTtf *ttf = (NkUiTtf *)userdata;
    const TTF_TextData *data = text->internal;
    int count = data->num_ops;
    if (count < 0) {
        return false;
    }
    if (count > ttf->op_capacity) {
        TTF_DrawOperation *grown = (TTF_DrawOperation *)realloc(
            ttf->ops, (size_t)count * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        ttf->ops = grown;
        ttf->op_capacity = count;
    }
    if (count > 0) {
        memcpy(ttf->ops, data->ops, (size_t)count * sizeof(*ttf->ops));
    }
    ttf->op_count = count;
    ((TTF_Text *)text)->internal->engine_text = ttf;
    return true;
}

static void nk_ui_ttf_engine_destroy(void *userdata, TTF_Text *text) {
    (void)userdata;
    (void)text;
}

static bool nk_ui_ttf_retry_due(const NkUiTtfRetry *retry) {
    return retry->wait != 0u && SDL_GetTicks() >= retry->at;
}

static void nk_ui_ttf_retry_later(NkUiTtfRetry *retry) {
    retry->wait = retry->wait == 0u ? NK_UI_TTF_RETRY_MS : retry->wait * 2u;
    if (retry->wait > NK_UI_TTF_RETRY_MAX_MS) {
        retry->wait = NK_UI_TTF_RETRY_MAX_MS;
    }
    retry->at = SDL_GetTicks() + retry->wait;
}

static void nk_ui_ttf_close_instance(NkUiTtf *ttf, NkUiTtfInstance *instance) {
    int i;
    if (!instance->used) {
        return;
    }
    ttf->api.TTF_ClearFallbackFonts(instance->face[0]);
    for (i = 0; i < instance->face_count; ++i) {
        if (instance->face[i] != NULL) {
            ttf->api.TTF_CloseFont(instance->face[i]);
        }
    }
    memset(instance, 0, sizeof(*instance));
}

static void nk_ui_ttf_drop_deferred(NkUiTtfFile *file) {
    int i;
    for (i = 0; i < file->deferred_count; ++i) {
        SDL_free(file->deferred_paths[i]);
        file->deferred_paths[i] = NULL;
    }
    file->deferred_count = 0;
}

static TTF_Font *nk_ui_ttf_open_face(NkUiTtf *ttf, const NkUiTtfFile *file, int px);

/* SDL may ask Java for the storage folder or the APK assets, even on a failed open or lookup.
   A title can first need a font while drawing on a guest coroutine (#360). */
#ifdef SR_SDL3VK
typedef struct {
    const char *path;
    SDL_PathInfo *info;
    bool found;
} NkUiFontLookup;

static void nk_ui_ttf_look_on_thread(void *arg) {
    NkUiFontLookup *look = arg;
    look->found = SDL_GetPathInfo(look->path, look->info);
}

static bool nk_ui_ttf_path_info(const char *path, SDL_PathInfo *info) {
    NkUiFontLookup look = { path, info, false };
    sr_coro_call_on_thread_stack(nk_ui_ttf_look_on_thread, &look);
    return look.found;
}

typedef struct {
    const char *path;
    size_t *size;
    void *data;
} NkUiFontRead;

static void nk_ui_ttf_read_on_thread(void *arg) {
    NkUiFontRead *read = arg;
    read->data = SDL_LoadFile(read->path, read->size);
}

static void *nk_ui_ttf_load_file(const char *path, size_t *size) {
    NkUiFontRead read = { path, size, NULL };
    sr_coro_call_on_thread_stack(nk_ui_ttf_read_on_thread, &read);
    return read.data;
}
#else
#define nk_ui_ttf_path_info SDL_GetPathInfo
#define nk_ui_ttf_load_file SDL_LoadFile
#endif

/* Reads one copy of a deferred font into `file`. False, with nothing kept, when it cannot be
   read or SDL3_ttf cannot open what was read. */
static bool nk_ui_ttf_read_copy(NkUiTtf *ttf, NkUiTtfFile *file, const char *path) {
    TTF_Font *face = NULL;
    file->data = (unsigned char *)nk_ui_ttf_load_file(path, &file->size);
    if (file->data != NULL && file->size > 0 && file->size <= NK_UI_TTF_MAX_FONT_FILE) {
        face = nk_ui_ttf_open_face(ttf, file, 16);
    }
    if (face == NULL) {
        SDL_free(file->data);
        file->data = NULL;
        file->size = 0;
        return false;
    }
    ttf->api.TTF_CloseFont(face);
    return true;
}

/* Reads a font registered with nk_ui_ttf_add_font_deferred, then drops every instance whose
   chain holds it, so the next use links its face. A copy that cannot be read now (removed,
   locked or damaged after start-up) is reported by name and the next folder's copy is tried
   (#5934). If no copy can be read, the font waits before another try; until then characters
   only it has draw as missing. */
static bool nk_ui_ttf_read_deferred(NkUiTtf *ttf, int font) {
    NkUiTtfFile *file = &ttf->files[font];
    int i;
    int f;
    if (file->deferred_count == 0) {
        return file->data != NULL;
    }
    if (file->deferred_failed) {
        return false;
    }
    for (i = 0; i < file->deferred_count; ++i) {
        char reason[200];
        if (nk_ui_ttf_read_copy(ttf, file, file->deferred_paths[i])) {
            break;
        }
        snprintf(reason, sizeof(reason), "cannot read font %s", file->deferred_paths[i]);
        nk_ui_ttf_set_error(reason);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "NK_UI_FONT_UNREADABLE: %s", reason);
    }
    if (file->data == NULL) {
        file->deferred_failed = true;
        return false;
    }
    nk_ui_ttf_drop_deferred(file);
    ttf->loaded_bytes += file->size;
    for (i = 0; i < NK_UI_TTF_MAX_INSTANCES; ++i) {
        const NkUiTtfInstance *instance = &ttf->instances[i];
        bool holds = instance->used && instance->font == font;
        if (!instance->used) {
            continue;
        }
        for (f = 0; f < ttf->files[instance->font].fallback_count && !holds; ++f) {
            holds = ttf->files[instance->font].fallback[f] == font;
        }
        if (holds) {
            nk_ui_ttf_close_instance(ttf, &ttf->instances[i]);
        }
    }
    return true;
}

/* nk_ui_ttf_read_deferred refuses a font once its read failed. This lifts the refusal when the
   font's wait is over, so a file another program held for a moment is read after all. */
static void nk_ui_ttf_allow_deferred(NkUiTtfFile *file) {
    if (!file->deferred_failed) {
        return;
    }
    if (file->retry.wait == 0u) {
        nk_ui_ttf_retry_later(&file->retry);
    } else if (nk_ui_ttf_retry_due(&file->retry)) {
        file->deferred_failed = false;
        nk_ui_ttf_retry_later(&file->retry);
    }
}

static TTF_Font *nk_ui_ttf_open_face(NkUiTtf *ttf, const NkUiTtfFile *file, int px) {
    SDL_IOStream *stream = SDL_IOFromConstMem(file->data, file->size);
    TTF_Font *face;
    if (stream == NULL) {
        return NULL;
    }
    face = ttf->api.TTF_OpenFontIO(stream, true, (float)px);
    if (face != NULL) {
        ttf->api.TTF_SetFontHinting(face, TTF_HINTING_LIGHT);
    }
    return face;
}

/* Opens one size of a font with its fallbacks into `instance`, which is empty. A fallback that
   cannot be opened now is left out, and `retry` says when to try again. False, with `instance`
   empty, when the font itself does not open. */
static bool nk_ui_ttf_open_instance(NkUiTtf *ttf, NkUiTtfInstance *instance, int font, int px) {
    const NkUiTtfFile *file = &ttf->files[font];
    int i;
    instance->face[0] = nk_ui_ttf_open_face(ttf, file, px);
    if (instance->face[0] == NULL) {
        return false;
    }
    instance->face_count = 1 + file->fallback_count;
    instance->used = true;
    instance->font = font;
    instance->px = px;
    for (i = 0; i < file->fallback_count; ++i) {
        const NkUiTtfFile *fallback = &ttf->files[file->fallback[i]];
        TTF_Font *face;
        if (fallback->data == NULL) {
            continue; /* deferred and not read yet (nk_ui_ttf_need_text) */
        }
        face = nk_ui_ttf_open_face(ttf, fallback, px);
        if (face != NULL && !ttf->api.TTF_AddFallbackFont(instance->face[0], face)) {
            ttf->api.TTF_CloseFont(face);
            face = NULL;
        }
        instance->face[1 + i] = face;
        if (face == NULL && instance->retry.wait == 0u) {
            nk_ui_ttf_retry_later(&instance->retry);
        }
    }
    instance->ascent = ttf->api.TTF_GetFontAscent(instance->face[0]);
    instance->height = ttf->api.TTF_GetFontHeight(instance->face[0]);
    return true;
}

static int nk_ui_ttf_open_faces(const NkUiTtfInstance *instance) {
    int count = 0;
    int i;
    for (i = 0; i < instance->face_count; ++i) {
        count += instance->face[i] != NULL;
    }
    return count;
}

/* Tries the fallbacks `instance` lacks again. The size is opened anew beside it and takes its
   place only when it has more of them: SDL3_ttf keeps the last texts a font laid out, and
   linking a fallback to an open font would leave those texts without it. */
static void nk_ui_ttf_reopen_instance(NkUiTtf *ttf, NkUiTtfInstance *instance) {
    NkUiTtfInstance fresh;
    nk_ui_ttf_retry_later(&instance->retry);
    memset(&fresh, 0, sizeof(fresh));
    if (!nk_ui_ttf_open_instance(ttf, &fresh, instance->font, instance->px)) {
        return;
    }
    if (nk_ui_ttf_open_faces(&fresh) > nk_ui_ttf_open_faces(instance)) {
        fresh.stamp = instance->stamp;
        nk_ui_ttf_close_instance(ttf, instance);
        *instance = fresh;
    } else {
        nk_ui_ttf_close_instance(ttf, &fresh);
    }
}

static NkUiTtfInstance *nk_ui_ttf_instance(NkUiTtf *ttf, int font, int px) {
    NkUiTtfInstance *slot = NULL;
    int i;
    if (ttf == NULL || font < 0 || font >= NK_UI_TTF_MAX_FONTS ||
        !ttf->files[font].used || px < 1 || px > NK_UI_TTF_MAX_PX) {
        return NULL;
    }
    nk_ui_ttf_allow_deferred(&ttf->files[font]);
    /* A deferred font asked for as itself is read now. */
    if (ttf->files[font].data == NULL && !nk_ui_ttf_read_deferred(ttf, font)) {
        return NULL;
    }
    for (i = 0; i < NK_UI_TTF_MAX_INSTANCES; ++i) {
        NkUiTtfInstance *candidate = &ttf->instances[i];
        if (candidate->used && candidate->font == font && candidate->px == px) {
            candidate->stamp = ++ttf->clock;
            if (nk_ui_ttf_retry_due(&candidate->retry)) {
                nk_ui_ttf_reopen_instance(ttf, candidate);
            }
            return candidate;
        }
    }
    for (i = 0; i < NK_UI_TTF_MAX_INSTANCES; ++i) {
        NkUiTtfInstance *candidate = &ttf->instances[i];
        if (!candidate->used) {
            slot = candidate;
            break;
        }
        if (slot == NULL || candidate->stamp < slot->stamp) {
            slot = candidate;
        }
    }
    nk_ui_ttf_close_instance(ttf, slot);
    if (!nk_ui_ttf_open_instance(ttf, slot, font, px)) {
        return NULL;
    }
    slot->stamp = ++ttf->clock;
    return slot;
}

static bool nk_ui_ttf_need_text(NkUiTtf *ttf, const NkUiTtfInstance *instance,
                                const char *text, size_t length);

static NkUiTextSize nk_ui_ttf_measure(void *user, int font, int px,
                                      const char *text, size_t length) {
    NkUiTtf *ttf = (NkUiTtf *)user;
    NkUiTextSize size = {0.0f, 0.0f, 0.0f};
    NkUiTtfInstance *instance = nk_ui_ttf_instance(ttf, font, px);
    int width = 0;
    int height = 0;
    while (instance != NULL && text != NULL && length <= NK_UI_TTF_MAX_STRING &&
           nk_ui_ttf_need_text(ttf, instance, text, length)) {
        instance = nk_ui_ttf_instance(ttf, font, px);
    }
    if (instance == NULL) {
        return size;
    }
    size.height = (float)instance->height;
    size.baseline = (float)instance->ascent;
    /* A length of 0 means "NUL-terminated" to SDL3_ttf, so empty is handled here. */
    if (text != NULL && length > 0 && length <= NK_UI_TTF_MAX_STRING &&
        ttf->api.TTF_GetStringSize(instance->face[0], text, length, &width, &height) &&
        width > 0) {
        size.width = (float)width;
    }
    return size;
}

static uint32_t nk_ui_ttf_decode(const char *text, size_t length, size_t at) {
    const unsigned char *s = (const unsigned char *)text;
    unsigned lead;
    size_t need;
    uint32_t cp;
    size_t i;
    if (at >= length) {
        return 0u;
    }
    lead = s[at];
    if (lead < 0x80u) {
        return lead;
    }
    if ((lead & 0xE0u) == 0xC0u) {
        need = 1u;
        cp = lead & 0x1Fu;
    } else if ((lead & 0xF0u) == 0xE0u) {
        need = 2u;
        cp = lead & 0x0Fu;
    } else if ((lead & 0xF8u) == 0xF0u) {
        need = 3u;
        cp = lead & 0x07u;
    } else {
        return 0xFFFDu;
    }
    if (length - at <= need) {
        return 0xFFFDu;
    }
    for (i = 1; i <= need; ++i) {
        if ((s[at + i] & 0xC0u) != 0x80u) {
            return 0xFFFDu;
        }
        cp = (cp << 6) | (s[at + i] & 0x3Fu);
    }
    return cp;
}

static int nk_ui_ttf_face_depth(const NkUiTtfInstance *instance, const TTF_Font *face) {
    int i;
    for (i = 0; i < instance->face_count; ++i) {
        if (instance->face[i] != NULL && instance->face[i] == face) {
            return i;
        }
    }
    return -1;
}

/* Whether a face already open in `instance` has `cp`. */
static bool nk_ui_ttf_open_faces_have(NkUiTtf *ttf, const NkUiTtfInstance *instance, uint32_t cp) {
    int i;
    for (i = 0; i < instance->face_count; ++i) {
        if (instance->face[i] != NULL && ttf->api.TTF_FontHasGlyph(instance->face[i], cp)) {
            return true;
        }
    }
    return false;
}

/* A deferred fallback (nk_ui_ttf_add_font_deferred) is read the first time a text needs it: when
   the text holds a character that no face already open in its chain has. This runs before that
   text is measured or shaped, so the text is laid out and drawn with the fallback from its first
   frame, never first with a missing glyph. Control characters, which no face draws, never ask
   for one. True when a fallback was read: the caller's instance was dropped and is to be looked
   up again. One fallback is read a call, the first of the chain that is still deferred, and the
   caller asks again with the new instance: a text the Japanese face draws whole never reads the
   Korean one after it. Once every deferred fallback of the chain is read (or failed), this
   costs one pass over the chain. */
static bool nk_ui_ttf_need_text(NkUiTtf *ttf, const NkUiTtfInstance *instance,
                                const char *text, size_t length) {
    const NkUiTtfFile *file = &ttf->files[instance->font];
    const unsigned char *s = (const unsigned char *)text;
    bool pending = false;
    bool needed = false;
    size_t at = 0u;
    int i;
    for (i = 0; i < file->fallback_count; ++i) {
        nk_ui_ttf_allow_deferred(&ttf->files[file->fallback[i]]);
    }
    for (i = 0; i < file->fallback_count; ++i) {
        const NkUiTtfFile *fallback = &ttf->files[file->fallback[i]];
        pending = pending || (fallback->deferred_count > 0 && !fallback->deferred_failed);
    }
    if (!pending) {
        return false;
    }
    while (at < length && !needed) {
        uint32_t cp = nk_ui_ttf_decode(text, length, at);
        size_t step = 1u;
        if (s[at] >= 0xC0u) {
            /* A well-formed sequence's length; a broken one goes on from its next byte. */
            size_t want = (s[at] & 0xE0u) == 0xC0u ? 2u : (s[at] & 0xF0u) == 0xE0u ? 3u
                        : (s[at] & 0xF8u) == 0xF0u ? 4u : 1u;
            size_t k;
            step = want <= length - at ? want : 1u;
            for (k = 1u; k < step; ++k) {
                if ((s[at + k] & 0xC0u) != 0x80u) {
                    step = 1u;
                }
            }
        }
        at += step;
        if (cp < 0x20u || (cp >= 0x7Fu && cp < 0xA0u)) {
            continue;
        }
        needed = !nk_ui_ttf_open_faces_have(ttf, instance, cp);
    }
    if (!needed) {
        return false;
    }
    /* Reading drops `instance`; `file` is the font's registration, which stays. */
    for (i = 0; i < file->fallback_count; ++i) {
        const NkUiTtfFile *fallback = &ttf->files[file->fallback[i]];
        if (fallback->deferred_count > 0 && !fallback->deferred_failed) {
            if (nk_ui_ttf_read_deferred(ttf, file->fallback[i])) return true;
            nk_ui_ttf_allow_deferred(&ttf->files[file->fallback[i]]);
        }
    }
    return false;
}

/* Whether a font could be opened at this size later when it cannot now: it is registered, the
   size is one it can have, and its file was not refused for good (nk_ui_ttf_read_deferred). */
static bool nk_ui_ttf_may_open(const NkUiTtf *ttf, int font, int px) {
    return font >= 0 && font < NK_UI_TTF_MAX_FONTS && ttf->files[font].used &&
           !ttf->files[font].deferred_failed && px >= 1 && px <= NK_UI_TTF_MAX_PX;
}

static int nk_ui_ttf_shape(void *user, int font, int px, const char *text, size_t length,
                           NkUiGlyph *out, int max) {
    NkUiTtf *ttf = (NkUiTtf *)user;
    NkUiTtfInstance *instance;
    TTF_Text *laid_out;
    int count = 0;
    int i;
    int total_width = 0;
    bool laid;
    size_t counted_to = 0u; /* text[0, counted_to) holds `counted` characters */
    uint32_t counted = 0u;
    if (ttf == NULL || text == NULL || out == NULL || max <= 0 || length == 0 ||
        length > NK_UI_TTF_MAX_STRING) {
        return 0;
    }
    instance = nk_ui_ttf_instance(ttf, font, px);
    while (instance != NULL && nk_ui_ttf_need_text(ttf, instance, text, length)) {
        instance = nk_ui_ttf_instance(ttf, font, px);
    }
    if (instance == NULL) {
        return nk_ui_ttf_may_open(ttf, font, px) ? -1 : 0;
    }
    ttf->op_count = 0;
    laid_out = ttf->api.TTF_CreateText(&ttf->engine, instance->face[0], text, length);
    if (laid_out == NULL) {
        return -1;
    }
    /* UpdateText lays the text out and calls nk_ui_ttf_engine_create. */
    laid = ttf->api.TTF_UpdateText(laid_out);
    if (laid) {
        total_width = laid_out->internal != NULL ? laid_out->internal->w : 0;
    } else {
        ttf->op_count = 0;
    }
    for (i = 0; i < ttf->op_count && count < max; ++i) {
        const TTF_CopyOperation *op;
        int depth;
        if (ttf->ops[i].cmd != TTF_DRAW_COMMAND_COPY) {
            continue;
        }
        op = &ttf->ops[i].copy;
        depth = nk_ui_ttf_face_depth(instance, op->glyph_font);
        if (depth < 0 || op->dst.w <= 0 || op->dst.h <= 0 ||
            op->glyph_index > 0x00FFFFFFu) {
            continue;
        }
        out[count].glyph = ((uint32_t)depth << 24) | op->glyph_index;
        out[count].codepoint = nk_ui_ttf_decode(
            text, length, op->text_offset >= 0 ? (size_t)op->text_offset : length);
        out[count].x = (float)op->dst.x;
        out[count].y = (float)(op->dst.y + op->dst.h - instance->ascent);
        out[count].advance_x = 0.0f;
        out[count].advance_y = 0.0f;
        {
            /* Characters before this glyph's text, counted as layout counts them
               (every byte that is not a UTF-8 continuation byte). Spaces draw no
               glyph and a ligature draws several characters as one, so the glyph
               index is not this count. */
            size_t at = op->text_offset >= 0 && (size_t)op->text_offset < length
                            ? (size_t)op->text_offset : length;
            if (at < counted_to) {
                counted_to = 0u;
                counted = 0u;
            }
            for (; counted_to < at; ++counted_to) {
                if (((unsigned char)text[counted_to] & 0xC0u) != 0x80u) ++counted;
            }
            out[count].text_index = counted;
        }
        ++count;
    }
    for (i = 0; i < count; ++i) {
        float next = i + 1 < count ? out[i + 1].x : (float)total_width;
        out[i].advance_x = next > out[i].x ? next - out[i].x : 0.0f;
    }
    ttf->api.TTF_DestroyText(laid_out);
    return laid ? count : -1;
}

static bool nk_ui_ttf_raster(void *user, int font, int px, uint32_t glyph,
                             NkUiGlyphBitmap *out) {
    NkUiTtf *ttf = (NkUiTtf *)user;
    NkUiTtfInstance *instance;
    SDL_Surface *image;
    SDL_Surface *argb = NULL;
    TTF_ImageType type = TTF_IMAGE_INVALID;
    size_t depth = (size_t)(glyph >> 24);
    size_t bytes;
    int x;
    int y;
    if (out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    instance = nk_ui_ttf_instance(ttf, font, px);
    if (instance == NULL || depth >= (size_t)instance->face_count ||
        instance->face[depth] == NULL) {
        return false;
    }
    image = ttf->api.TTF_GetGlyphImageForIndex(instance->face[depth],
                                               glyph & 0x00FFFFFFu, &type);
    if (image == NULL) {
        return false;
    }
    if (image->w <= 0 || image->h <= 0) {
        SDL_DestroySurface(image);
        return true; /* a blank glyph */
    }
    if (image->format != SDL_PIXELFORMAT_ARGB8888) {
        argb = SDL_ConvertSurface(image, SDL_PIXELFORMAT_ARGB8888);
        SDL_DestroySurface(image);
        image = argb;
        if (image == NULL) {
            return false;
        }
    }
    bytes = (size_t)image->w * (size_t)image->h;
    if (bytes > ttf->bitmap_capacity) {
        unsigned char *grown = (unsigned char *)realloc(ttf->bitmap, bytes);
        if (grown == NULL) {
            SDL_DestroySurface(image);
            return false;
        }
        ttf->bitmap = grown;
        ttf->bitmap_capacity = bytes;
    }
    for (y = 0; y < image->h; ++y) {
        const Uint32 *row = (const Uint32 *)((const unsigned char *)image->pixels +
                                             (size_t)y * (size_t)image->pitch);
        for (x = 0; x < image->w; ++x) {
            ttf->bitmap[(size_t)y * (size_t)image->w + (size_t)x] =
                (unsigned char)(row[x] >> 24);
        }
    }
    out->pixels = ttf->bitmap;
    out->width = image->w;
    out->height = image->h;
    out->pitch = image->w;
    out->bearing_x = 0;
    out->bearing_y = image->h;
    out->advance_x = (float)image->w;
    out->advance_y = 0.0f;
    SDL_DestroySurface(image);
    return true;
}

static void nk_ui_ttf_clear_library(NkUiTtf *ttf) {
    if (ttf->library != NULL) {
        SDL_UnloadObject(ttf->library);
        ttf->library = NULL;
    }
    memset(&ttf->api, 0, sizeof(ttf->api));
}

#define NK_UI_TTF_DEFAULT_MAX 2u
#define NK_UI_TTF_PATH_MAX 1024u

/* The host's default candidates and loader: the only host branch in this file (the UI
   library links no platform layer). */
#if defined(_WIN32)
#include <windows.h>

/* Windows: the fallback SDL3_ttf.dll by full path, never by bare name, which the loader's
   legacy search would also look for in the current folder and on PATH. First beside this
   executable, where packages stage it (tools/stage_runtime_dlls.py), then beside the
   SDL3.dll this process already runs, the same folder in a package and the toolchain's bin
   folder in a development build. */
static size_t nk_ui_ttf_default_paths(char out[NK_UI_TTF_DEFAULT_MAX][NK_UI_TTF_PATH_MAX]) {
    size_t n = 0;
    const char *base = SDL_GetBasePath();
    HMODULE sdl = GetModuleHandleW(L"SDL3.dll");
    if (base != NULL && base[0] != '\0') {
        int written = snprintf(out[n], NK_UI_TTF_PATH_MAX, "%sSDL3_ttf.dll", base);
        if (written > 0 && (size_t)written < NK_UI_TTF_PATH_MAX) ++n;
    }
    if (sdl != NULL) {
        wchar_t wide[NK_UI_TTF_PATH_MAX];
        char folder[NK_UI_TTF_PATH_MAX];
        DWORD length = GetModuleFileNameW(sdl, wide, NK_UI_TTF_PATH_MAX);
        wchar_t *slash = length > 0 && length < NK_UI_TTF_PATH_MAX ? wcsrchr(wide, L'\\') : NULL;
        if (slash != NULL) {
            int bytes;
            slash[1] = L'\0';
            bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide, -1, folder,
                                        (int)sizeof(folder), NULL, NULL);
            if (bytes > 0) {
                int written = snprintf(out[n], NK_UI_TTF_PATH_MAX, "%sSDL3_ttf.dll", folder);
                if (written > 0 && (size_t)written < NK_UI_TTF_PATH_MAX &&
                    (n == 0 || SDL_strcasecmp(out[0], out[n]) != 0)) {
                    ++n;
                }
            }
        }
    }
    return n;
}

/* The player and title executables limit their run-time library search to their own folder,
   System32 and folders added with AddDllDirectory (nk_platform_harden_library_search). There
   a DLL loaded by full path gets its own imports from those folders only, not from the folder
   it is in, and SDL3_ttf.dll imports FreeType and HarfBuzz from beside itself. So the
   candidate's folder is added for the length of the load. A relative candidate gets no folder
   (AddDllDirectory takes absolute paths only); a process that never limited its search is
   not affected by the added folder. */
static SDL_SharedObject *nk_ui_ttf_load_object(const char *candidate) {
    wchar_t folder[NK_UI_TTF_PATH_MAX];
    DLL_DIRECTORY_COOKIE cookie = NULL;
    SDL_SharedObject *library;
    int chars = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, candidate, -1, folder,
                                    (int)NK_UI_TTF_PATH_MAX);
    if (chars > 0) {
        wchar_t *slash = NULL;
        wchar_t *p;
        for (p = folder; *p != L'\0'; ++p) {
            if (*p == L'/') *p = L'\\';
            if (*p == L'\\') slash = p;
        }
        if (slash != NULL) {
            *slash = L'\0';
            cookie = AddDllDirectory(folder);
        }
    }
    library = SDL_LoadObject(candidate);
    if (cookie != NULL) (void)RemoveDllDirectory(cookie);
    return library;
}
#elif defined(__APPLE__)
#define NK_UI_TTF_SONAME "libSDL3_ttf.0.dylib"
#define NK_UI_TTF_EXTRA_DEFAULTS \
    "libSDL3_ttf.dylib", \
    "/opt/homebrew/lib/libSDL3_ttf.0.dylib", \
    "/opt/homebrew/lib/libSDL3_ttf.dylib", \
    "/usr/local/lib/libSDL3_ttf.0.dylib"
#elif defined(__ANDROID__)
#define NK_UI_TTF_SONAME "libSDL3_ttf.so"   /* APK libraries carry no version */
#else
#define NK_UI_TTF_SONAME "libSDL3_ttf.so.0"
#endif

#if defined(NK_UI_TTF_SONAME)
/* Elsewhere the library's soname, found by the dynamic linker's own search. The file
   beside this executable comes first, as on Windows: an install carries SDL3_ttf in
   its bin/ folder, and a run path in the executable cannot reach it, because SDL3's
   dlopen searches the run path of SDL3 itself, not the program's. A copy that is not there
   falls through to the system's. The folder counts only when it is an absolute path: on
   Android SDL reports "./", which is the current folder, never a place that holds the
   program's own libraries (they load by soname from the APK). */
size_t nk_ui_ttf_default_candidates(const char *base,
                                    char out[NK_UI_TTF_CANDIDATE_MAX][NK_UI_TTF_CANDIDATE_LEN]) {
    size_t n = 0;
    if (base != NULL && base[0] == '/') {
        int written = snprintf(out[n], NK_UI_TTF_CANDIDATE_LEN, "%s%s", base, NK_UI_TTF_SONAME);
        if (written > 0 && (size_t)written < NK_UI_TTF_CANDIDATE_LEN) ++n;
    }
    snprintf(out[n], NK_UI_TTF_CANDIDATE_LEN, "%s", NK_UI_TTF_SONAME);
    return n + 1u;
}

static size_t nk_ui_ttf_default_paths(char out[NK_UI_TTF_DEFAULT_MAX][NK_UI_TTF_PATH_MAX]) {
    return nk_ui_ttf_default_candidates(SDL_GetBasePath(), out);
}

static SDL_SharedObject *nk_ui_ttf_load_object(const char *candidate) {
    return SDL_LoadObject(candidate);
}
#endif

NkUiTtf *nk_ui_ttf_create(const char *const *library_paths, size_t count) {
    char defaults[NK_UI_TTF_DEFAULT_MAX][NK_UI_TTF_PATH_MAX];
    const size_t default_count = nk_ui_ttf_default_paths(defaults);
    NkUiTtf *ttf;
    size_t i;
    /* Room for a full candidate path and SDL's message; nk_ui_ttf_set_error keeps the start. */
    char reason[1400] = "";
    nk_ui_ttf_set_error("");
    ttf = (NkUiTtf *)calloc(1, sizeof(*ttf));
    if (ttf == NULL) {
        nk_ui_ttf_set_error("out of memory");
        return NULL;
    }
    for (i = 0; i < count + default_count && ttf->library == NULL; ++i) {
        const char *candidate = i < count ? (library_paths != NULL ? library_paths[i] : NULL)
                                          : defaults[i - count];
        SDL_SharedObject *library;
        if (candidate == NULL || candidate[0] == '\0') {
            continue;
        }
        library = nk_ui_ttf_load_object(candidate);
        if (library == NULL) {
            snprintf(reason, sizeof(reason), "cannot load %s: %s", candidate, SDL_GetError());
            continue;
        }
        if (!nk_ui_ttf_load_symbols(ttf, library, reason, sizeof(reason))) {
            SDL_UnloadObject(library);
            continue;
        }
        ttf->library = library;
    }
#if defined(NK_UI_TTF_EXTRA_DEFAULTS)
    if (ttf->library == NULL) {
        static const char *const extras[] = { NK_UI_TTF_EXTRA_DEFAULTS };
        for (i = 0; i < sizeof(extras) / sizeof(extras[0]) && ttf->library == NULL; ++i) {
            SDL_SharedObject *library = nk_ui_ttf_load_object(extras[i]);
            if (library == NULL) {
                snprintf(reason, sizeof(reason), "cannot load %s: %s", extras[i], SDL_GetError());
                continue;
            }
            if (!nk_ui_ttf_load_symbols(ttf, library, reason, sizeof(reason))) {
                SDL_UnloadObject(library);
                continue;
            }
            ttf->library = library;
        }
    }
#endif
    if (ttf->library == NULL) {
        nk_ui_ttf_set_error(reason[0] != '\0' ? reason : "SDL3_ttf library not found");
        free(ttf);
        return NULL;
    }
    if (!ttf->api.TTF_Init()) {
        snprintf(reason, sizeof(reason), "TTF_Init failed: %s", SDL_GetError());
        nk_ui_ttf_set_error(reason);
        nk_ui_ttf_clear_library(ttf);
        free(ttf);
        return NULL;
    }
    ttf->inited = true;
    SDL_INIT_INTERFACE(&ttf->engine);
    ttf->engine.userdata = ttf;
    ttf->engine.CreateText = nk_ui_ttf_engine_create;
    ttf->engine.DestroyText = nk_ui_ttf_engine_destroy;
    return ttf;
}

void nk_ui_ttf_destroy(NkUiTtf *ttf) {
    int i;
    if (ttf == NULL) {
        return;
    }
    for (i = 0; i < NK_UI_TTF_MAX_INSTANCES; ++i) {
        nk_ui_ttf_close_instance(ttf, &ttf->instances[i]);
    }
    for (i = 0; i < NK_UI_TTF_MAX_FONTS; ++i) {
        SDL_free(ttf->files[i].data);
        nk_ui_ttf_drop_deferred(&ttf->files[i]);
    }
    if (ttf->inited) {
        ttf->api.TTF_Quit();
    }
    nk_ui_ttf_clear_library(ttf);
    free(ttf->ops);
    free(ttf->bitmap);
    free(ttf);
}

bool nk_ui_ttf_add_font(NkUiTtf *ttf, int font, const char *path) {
    size_t size = 0;
    void *data;
    if (ttf == NULL || path == NULL || font < 0 || font >= NK_UI_TTF_MAX_FONTS ||
        ttf->files[font].used) {
        return false;
    }
    data = nk_ui_ttf_load_file(path, &size);
    if (data == NULL || size == 0 || size > NK_UI_TTF_MAX_FONT_FILE) {
        char reason[200];
        snprintf(reason, sizeof(reason), "cannot read font %s", path);
        nk_ui_ttf_set_error(reason);
        SDL_free(data);
        return false;
    }
    /* Keep SDL_LoadFile's buffer itself: SDL owns it, so destroy frees it with
       SDL_free, and no second copy can fail after the file was read. */
    ttf->files[font].data = (unsigned char *)data;
    ttf->files[font].size = size;
    ttf->files[font].used = true;
    ttf->loaded_bytes += size;
    return true;
}

bool nk_ui_ttf_add_font_deferred(NkUiTtf *ttf, int font, const char *path) {
    SDL_PathInfo info;
    NkUiTtfFile *file;
    char *copy;
    if (ttf == NULL || path == NULL || font < 0 || font >= NK_UI_TTF_MAX_FONTS) {
        return false;
    }
    file = &ttf->files[font];
    /* Another copy of a font still waiting to be read is taken; one that is read is not. */
    if (file->used && (file->deferred_count == 0 || file->deferred_failed ||
                       file->deferred_count >= NK_UI_TTF_MAX_DEFERRED)) {
        return false;
    }
    /* Checked now as nk_ui_ttf_add_font would read it, so a missing, empty or oversized file
       still fails at start-up rather than on first use. */
    if (!nk_ui_ttf_path_info(path, &info) || info.type != SDL_PATHTYPE_FILE || info.size == 0 ||
        info.size > NK_UI_TTF_MAX_FONT_FILE) {
        char reason[200];
        snprintf(reason, sizeof(reason), "cannot read font %s", path);
        nk_ui_ttf_set_error(reason);
        return false;
    }
    copy = SDL_strdup(path);
    if (copy == NULL) {
        nk_ui_ttf_set_error("out of memory");
        return false;
    }
    file->deferred_paths[file->deferred_count++] = copy;
    file->used = true;
    return true;
}

size_t nk_ui_ttf_loaded_bytes(const NkUiTtf *ttf) {
    return ttf != NULL ? ttf->loaded_bytes : 0u;
}

bool nk_ui_ttf_set_fallback(NkUiTtf *ttf, int font, int fallback) {
    NkUiTtfFile *file;
    int i;
    if (ttf == NULL || font < 0 || font >= NK_UI_TTF_MAX_FONTS || fallback < 0 ||
        fallback >= NK_UI_TTF_MAX_FONTS || font == fallback ||
        !ttf->files[font].used || !ttf->files[fallback].used) {
        return false;
    }
    file = &ttf->files[font];
    if (file->fallback_count >= NK_UI_TTF_MAX_FALLBACKS) {
        return false;
    }
    for (i = 0; i < file->fallback_count; ++i) {
        if (file->fallback[i] == fallback) {
            return true;
        }
    }
    file->fallback[file->fallback_count++] = fallback;
    /* Instances already built keep their old chain; drop them so the next use
       builds the new one. */
    for (i = 0; i < NK_UI_TTF_MAX_INSTANCES; ++i) {
        if (ttf->instances[i].used && ttf->instances[i].font == font) {
            nk_ui_ttf_close_instance(ttf, &ttf->instances[i]);
        }
    }
    return true;
}

/* Whether a face of the font's chain has the character, with the deferred fallbacks it needs
   read first, as a text holding it reads them. SDL3_ttf draws the first face's own stand-in
   for a character none has, so shaping cannot tell. */
static bool nk_ui_ttf_covers(void *user, int font, uint32_t codepoint) {
    NkUiTtf *ttf = (NkUiTtf *)user;
    NkUiTtfInstance *instance;
    char utf8[4];
    size_t length;
    if (ttf == NULL || codepoint > 0x10FFFFu) {
        return false;
    }
    if (codepoint < 0x80u) {
        utf8[0] = (char)codepoint;
        length = 1u;
    } else if (codepoint < 0x800u) {
        utf8[0] = (char)(0xC0u | (codepoint >> 6));
        utf8[1] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 2u;
    } else if (codepoint < 0x10000u) {
        utf8[0] = (char)(0xE0u | (codepoint >> 12));
        utf8[1] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
        utf8[2] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 3u;
    } else {
        utf8[0] = (char)(0xF0u | (codepoint >> 18));
        utf8[1] = (char)(0x80u | ((codepoint >> 12) & 0x3Fu));
        utf8[2] = (char)(0x80u | ((codepoint >> 6) & 0x3Fu));
        utf8[3] = (char)(0x80u | (codepoint & 0x3Fu));
        length = 4u;
    }
    instance = nk_ui_ttf_instance(ttf, font, NK_UI_TTF_COVERS_PX);
    while (instance != NULL && nk_ui_ttf_need_text(ttf, instance, utf8, length)) {
        instance = nk_ui_ttf_instance(ttf, font, NK_UI_TTF_COVERS_PX);
    }
    return instance != NULL && nk_ui_ttf_open_faces_have(ttf, instance, codepoint);
}

NkUiTextBackend nk_ui_ttf_backend(NkUiTtf *ttf) {
    NkUiTextBackend backend;
    memset(&backend, 0, sizeof(backend));
    backend.user = ttf;
    backend.measure = nk_ui_ttf_measure;
    backend.shape = nk_ui_ttf_shape;
    backend.raster = nk_ui_ttf_raster;
    backend.covers = nk_ui_ttf_covers;
    return backend;
}

#endif /* NK_UI_WITH_SDL_TTF */

const char *const *nk_ui_ttf_symbols(void) {
#ifdef NK_UI_WITH_SDL_TTF
#define NK_UI_TTF_NAME(ret, name, args) #name,
    static const char *const names[] = { NK_UI_TTF_FUNCTIONS(NK_UI_TTF_NAME) NULL };
#undef NK_UI_TTF_NAME
    return names;
#else
    return NULL;
#endif
}
