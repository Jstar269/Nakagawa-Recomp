/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* SDL_Renderer backend for nk_ui (lane C3b).

   One draw list, drawn with SDL_RenderGeometryRaw and the premultiplied blend
   mode. Rectangles, borders and rounded-corner fans are the list's own
   triangles. Text commands are shaped and rasterised here through the host's
   NkUiTextBackend into a per-scale glyph atlas: pages of 1024 x 1024 premultiplied
   white RGBA (the "A8 expanded" form the architecture calls for, since
   SDL_Renderer has no single-channel texture). Scissors become the renderer clip
   rectangle, intersected when nested. Image commands (NK_UI_CUSTOM_IMAGE) draw a
   texture uploaded once per NkUiImage.serial (and per drawn size when the image is
   shrunk, which is area-averaged on the CPU first, because SDL_Renderer has no
   mipmaps) and kept in a small least recently used cache.

   Compiled only with NK_UI_WITH_SDL; otherwise every entry is a stub. */

#include "nk_ui_sdlr.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ---- draw arithmetic (no SDL; exposed for the selftest) ---- */

bool nk_ui_sdlr_image_upload_size(uint32_t image_w, uint32_t image_h, const int bounds[4],
                                  int *out_w, int *out_h) {
    int64_t box_w;
    int64_t box_h;
    int width;
    int height;
    if (bounds == NULL || out_w == NULL || out_h == NULL || image_w == 0u || image_h == 0u ||
        image_w > (uint32_t)INT_MAX || image_h > (uint32_t)INT_MAX ||
        bounds[2] <= bounds[0] || bounds[3] <= bounds[1]) {
        return false;
    }
    /* Shrunk by more than a quarter: upload an area-averaged copy at the drawn
       size, so a 64 px glyph drawn at 24 px does not alias. Only a shrinking
       axis takes the drawn size; one drawn larger keeps the image's own, so the
       copy is never bigger than the image and the linear filter stretches it.
       The extents are 64-bit, so a box side past INT_MAX / 5 cannot overflow. */
    width = (int)image_w;
    height = (int)image_h;
    box_w = (int64_t)bounds[2] - (int64_t)bounds[0];
    box_h = (int64_t)bounds[3] - (int64_t)bounds[1];
    if (box_w * 5 < (int64_t)width * 4 || box_h * 5 < (int64_t)height * 4) {
        if (box_w < (int64_t)width) {
            width = (int)box_w;
        }
        if (box_h < (int64_t)height) {
            height = (int)box_h;
        }
    }
    *out_w = width;
    *out_h = height;
    return true;
}

#if !defined(NK_UI_WITH_SDL)

bool nk_ui_sdlr_available(void) {
    return false;
}

NkUiSdlr *nk_ui_sdlr_create(struct SDL_Renderer *renderer, const NkUiTextBackend *text) {
    (void)renderer;
    (void)text;
    return NULL;
}

void nk_ui_sdlr_destroy(NkUiSdlr *renderer) {
    (void)renderer;
}

void nk_ui_sdlr_set_scale(NkUiSdlr *renderer, float density) {
    (void)renderer;
    (void)density;
}

void nk_ui_sdlr_reset(NkUiSdlr *renderer) {
    (void)renderer;
}

bool nk_ui_sdlr_render(NkUiSdlr *renderer, const NkUiDrawList *list) {
    (void)renderer;
    (void)list;
    return false;
}

bool nk_ui_sdlr_render_timed(NkUiSdlr *renderer, const NkUiDrawList *list, uint64_t *waves_ns) {
    (void)waves_ns;
    return nk_ui_sdlr_render(renderer, list);
}

bool nk_ui_sdlr_has_page(const NkUiSdlr *r) {
    (void)r;
    return false;
}

bool nk_ui_sdlr_launcher(NkUiSdlr *r, const NkUiDrawList *list, bool dialog, uint64_t *waves_ns) {
    (void)dialog;
    return nk_ui_sdlr_render_timed(r, list, waves_ns);
}

bool nk_ui_sdlr_render_changes(NkUiSdlr *renderer, const NkUiDrawList *list) {
    (void)renderer;
    (void)list;
    return false;
}

void nk_ui_sdlr_get_stats(const NkUiSdlr *renderer, NkUiSdlrStats *out) {
    (void)renderer;
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
}

#else /* NK_UI_WITH_SDL */

#include <SDL3/SDL.h>

#include "nk_ui_waves.h"

#include <math.h>

#define NK_UI_SDLR_PAGE_SIZE 1024
#define NK_UI_SDLR_MAX_PAGES 8
#define NK_UI_SDLR_PAD 1
/* The whole target, then every scissor a draw list may nest (NK_UI_DRAW_CLIP_DEPTH). */
#define NK_UI_SDLR_CLIP_DEPTH ((int)NK_UI_DRAW_CLIP_DEPTH + 1)
#define NK_UI_SDLR_MAX_GLYPHS_PER_RUN 8192
/* The waves are soft, so they render on the CPU at a third of the element's
   size (at most 480 px wide) and are scaled up with a linear filter. */
#define NK_UI_SDLR_WAVES_DIVISOR 3
#define NK_UI_SDLR_WAVES_MAX_W 480
/* A box far taller than wide keeps its height in bounds too; 4096 px is more
   than any real window needs at a third of its size. */
#define NK_UI_SDLR_WAVES_MAX_H 4096
/* Image textures kept alive: a library page of disc art, the title's picture
   and every prompt glyph set fit with room to spare. */
#define NK_UI_SDLR_IMAGE_CACHE 64
/* Larger images are left out (nk_ui decoders cap them far lower). */
#define NK_UI_SDLR_IMAGE_MAX_SIDE 8192
/* nk_ui_sdlr_render_changes: the areas drawn again apart from each other, and the most
   command pairs compared one by one (beyond it every command that is left counts as changed). */
#define NK_UI_SDLR_MAX_CHANGES 8
#define NK_UI_SDLR_MAX_PAIRS (1024u * 1024u)

typedef struct {
    int font;
    int px;
    uint32_t glyph;
    int page;       /* -1: blank or larger than a page, nothing to draw */
    int x;
    int y;
    int w;
    int h;
    int bearing_x;
    int bearing_y;
} NkUiSdlrEntry;

typedef struct {
    SDL_Texture *texture;
    int cursor_x;
    int cursor_y;
    int row_height;
} NkUiSdlrPage;

typedef struct {
    float x;
    float y;
    SDL_FColor color;
    float u;
    float v;
} NkUiSdlrQuadVertex;

typedef struct {
    uint64_t serial;      /* 0: free */
    int width;            /* the texture's size: the image's own, or a shrunk copy's */
    int height;
    uint64_t last_used;   /* render count when last drawn */
    SDL_Texture *texture;
} NkUiSdlrImageEntry;

/* One command of the list a kept target shows, and the pixels it can touch. */
typedef struct {
    uint64_t digest;
    NkUiPixelRect box;
} NkUiSdlrKept;

struct NkUiSdlr {
    SDL_Renderer *renderer;
    bool software;
    NkUiTextBackend text;
    int page_size;
    int max_texture_side; /* the renderer's texture limit, 0 when it names none */
    float density;
    NkUiSdlrPage pages[NK_UI_SDLR_MAX_PAGES];
    int page_count;
    NkUiSdlrEntry *entries;
    size_t entry_count;
    size_t entry_capacity;
    int32_t *table;
    size_t table_capacity;
    SDL_FColor *colors;       /* per-render conversion of the list's vertex colours */
    size_t color_capacity;
    NkUiGlyph *glyphs;
    size_t glyph_capacity;
    NkUiSdlrQuadVertex *quad_vertices;
    int *quad_indices;
    size_t quad_capacity;     /* glyphs the two arrays hold */
    uint32_t *upload;
    size_t upload_capacity;
    SDL_Texture *page;
    bool page_ready;
    SDL_Texture *waves_texture;
    uint8_t *waves_pixels;
    int waves_w;
    int waves_h;
    bool waves_valid;
    uint64_t *waves_ns;
    NkUiWavesCommand waves_last;
    NkUiSdlrImageEntry images[NK_UI_SDLR_IMAGE_CACHE];
    SDL_FColor *outside;       /* 2.0 throughout, one for each vertex (nk_ui_sdlr_box) */
    uint64_t render_count;
    const NkUiPixelRect *area; /* the part of the target being drawn, NULL for all of it */
    NkUiSdlrKept *kept;        /* what a kept target shows (nk_ui_sdlr_render_changes) */
    uint32_t kept_count;
    uint32_t kept_capacity;
    NkUiSdlrKept *incoming;    /* the same for the list being drawn; swapped when it is */
    uint32_t incoming_capacity;
    bool kept_valid;
    bool left_out;             /* a draw went without an image, a text or a glyph that failed */
    int kept_w;
    int kept_h;
    NkUiSdlrStats stats;
};

bool nk_ui_sdlr_available(void) {
    return true;
}

/* ---- atlas ---- */

static uint32_t nk_ui_sdlr_hash(int font, int px, uint32_t glyph) {
    uint32_t h = 2166136261u;
    h = (h ^ (uint32_t)font) * 16777619u;
    h = (h ^ (uint32_t)px) * 16777619u;
    h = (h ^ glyph) * 16777619u;
    h ^= h >> 15;
    return h;
}

static void nk_ui_sdlr_drop_atlas(NkUiSdlr *r) {
    int i;
    for (i = 0; i < r->page_count; ++i) {
        if (r->pages[i].texture != NULL) {
            SDL_DestroyTexture(r->pages[i].texture);
        }
    }
    memset(r->pages, 0, sizeof(r->pages));
    r->page_count = 0;
    r->entry_count = 0;
    if (r->table != NULL) {
        size_t i2;
        for (i2 = 0; i2 < r->table_capacity; ++i2) {
            r->table[i2] = -1;
        }
    }
}

static bool nk_ui_sdlr_table_grow(NkUiSdlr *r) {
    size_t capacity = r->table_capacity == 0 ? 512u : r->table_capacity * 2u;
    int32_t *table = (int32_t *)malloc(capacity * sizeof(*table));
    size_t i;
    if (table == NULL) {
        return false;
    }
    for (i = 0; i < capacity; ++i) {
        table[i] = -1;
    }
    for (i = 0; i < r->entry_count; ++i) {
        size_t slot = nk_ui_sdlr_hash(r->entries[i].font, r->entries[i].px,
                                      r->entries[i].glyph) & (capacity - 1u);
        while (table[slot] >= 0) {
            slot = (slot + 1u) & (capacity - 1u);
        }
        table[slot] = (int32_t)i;
    }
    free(r->table);
    r->table = table;
    r->table_capacity = capacity;
    return true;
}

static NkUiSdlrEntry *nk_ui_sdlr_find(NkUiSdlr *r, int font, int px, uint32_t glyph) {
    size_t slot;
    if (r->table_capacity == 0) {
        return NULL;
    }
    slot = nk_ui_sdlr_hash(font, px, glyph) & (r->table_capacity - 1u);
    while (r->table[slot] >= 0) {
        NkUiSdlrEntry *entry = &r->entries[r->table[slot]];
        if (entry->font == font && entry->px == px && entry->glyph == glyph) {
            return entry;
        }
        slot = (slot + 1u) & (r->table_capacity - 1u);
    }
    return NULL;
}

static NkUiSdlrEntry *nk_ui_sdlr_add_entry(NkUiSdlr *r, int font, int px, uint32_t glyph) {
    NkUiSdlrEntry *entry;
    size_t slot;
    if ((r->entry_count + 1u) * 2u > r->table_capacity && !nk_ui_sdlr_table_grow(r)) {
        return NULL;
    }
    if (r->entry_count == r->entry_capacity) {
        size_t capacity = r->entry_capacity == 0 ? 256u : r->entry_capacity * 2u;
        NkUiSdlrEntry *grown = (NkUiSdlrEntry *)realloc(r->entries,
                                                        capacity * sizeof(*grown));
        if (grown == NULL) {
            return NULL;
        }
        r->entries = grown;
        r->entry_capacity = capacity;
    }
    entry = &r->entries[r->entry_count];
    memset(entry, 0, sizeof(*entry));
    entry->font = font;
    entry->px = px;
    entry->glyph = glyph;
    entry->page = -1;
    slot = nk_ui_sdlr_hash(font, px, glyph) & (r->table_capacity - 1u);
    while (r->table[slot] >= 0) {
        slot = (slot + 1u) & (r->table_capacity - 1u);
    }
    r->table[slot] = (int32_t)r->entry_count;
    ++r->entry_count;
    return entry;
}

/* Finds room for a w x h cell (padding included) and returns its page; -1 when
   the cell is larger than a page, -2 at the page limit (the caller must rebuild
   the atlas), -3 when SDL cannot create a new page. A new page is added when the
   current one is full. */
static int nk_ui_sdlr_place(NkUiSdlr *r, int w, int h, int *x, int *y) {
    int cell_w = w + NK_UI_SDLR_PAD;
    int cell_h = h + NK_UI_SDLR_PAD;
    int attempt;
    if (cell_w > r->page_size || cell_h > r->page_size) {
        return -1;
    }
    for (attempt = 0; attempt < 2; ++attempt) {
        if (r->page_count > 0) {
            NkUiSdlrPage *page = &r->pages[r->page_count - 1];
            if (page->cursor_x + cell_w > r->page_size) {
                page->cursor_x = 0;
                page->cursor_y += page->row_height;
                page->row_height = 0;
            }
            if (page->cursor_y + cell_h <= r->page_size) {
                *x = page->cursor_x;
                *y = page->cursor_y;
                page->cursor_x += cell_w;
                if (cell_h > page->row_height) {
                    page->row_height = cell_h;
                }
                return r->page_count - 1;
            }
        }
        if (r->page_count == NK_UI_SDLR_MAX_PAGES) {
            return -2;
        }
        {
            NkUiSdlrPage *page = &r->pages[r->page_count];
            page->texture = SDL_CreateTexture(r->renderer, SDL_PIXELFORMAT_RGBA32,
                                              SDL_TEXTUREACCESS_STATIC,
                                              r->page_size, r->page_size);
            if (page->texture == NULL) {
                return -3;
            }
            SDL_SetTextureBlendMode(page->texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            SDL_SetTextureScaleMode(page->texture, SDL_SCALEMODE_NEAREST);
            page->cursor_x = 0;
            page->cursor_y = 0;
            page->row_height = 0;
            ++r->page_count;
        }
    }
    return -1;
}

static bool nk_ui_sdlr_upload(NkUiSdlr *r, int page, int x, int y,
                              const NkUiGlyphBitmap *bitmap) {
    size_t count = (size_t)bitmap->width * (size_t)bitmap->height;
    SDL_Rect rect;
    int row;
    int col;
    if (count > r->upload_capacity) {
        uint32_t *grown = (uint32_t *)realloc(r->upload, count * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        r->upload = grown;
        r->upload_capacity = count;
    }
    for (row = 0; row < bitmap->height; ++row) {
        const uint8_t *source = bitmap->pixels + (size_t)row * (size_t)bitmap->pitch;
        for (col = 0; col < bitmap->width; ++col) {
            uint32_t a = source[col];
            /* Premultiplied white: every channel equals the coverage. */
            r->upload[(size_t)row * (size_t)bitmap->width + (size_t)col] =
                a | (a << 8) | (a << 16) | (a << 24);
        }
    }
    rect.x = x;
    rect.y = y;
    rect.w = bitmap->width;
    rect.h = bitmap->height;
    if (!SDL_UpdateTexture(r->pages[page].texture, &rect, r->upload,
                           bitmap->width * (int)sizeof(uint32_t))) {
        return false;
    }
    ++r->stats.atlas_uploads;
    return true;
}

static bool nk_ui_sdlr_flush_quads(NkUiSdlr *r, int page, int quads);

/* Returns the cached entry for a glyph, rasterising and uploading it on first
   use. `pending_page` and `pending_quads` describe geometry the caller has built
   but not drawn; it is flushed before an atlas rebuild invalidates its texture.
   A glyph the text backend could not draw is left out and not cached, so the next
   render tries it again. Returns NULL only on allocation or backend failure (the
   flush's included). */
static const NkUiSdlrEntry *nk_ui_sdlr_glyph(NkUiSdlr *r, int font, int px, uint32_t glyph,
                                             int *pending_page, int *pending_quads) {
    static const NkUiSdlrEntry left_out = {.page = -1};
    NkUiSdlrEntry *entry = nk_ui_sdlr_find(r, font, px, glyph);
    NkUiGlyphBitmap bitmap;
    int page;
    int x = 0;
    int y = 0;
    if (entry != NULL) {
        return entry;
    }
    memset(&bitmap, 0, sizeof(bitmap));
    if (!r->text.raster(r->text.user, font, px, glyph, &bitmap)) {
        r->left_out = true;
        return &left_out;
    }
    if (bitmap.pixels == NULL || bitmap.width <= 0 || bitmap.height <= 0 ||
        bitmap.pitch < bitmap.width) {
        /* Blank glyphs are remembered, so they cost one call. */
        return nk_ui_sdlr_add_entry(r, font, px, glyph);
    }
    page = nk_ui_sdlr_place(r, bitmap.width, bitmap.height, &x, &y);
    if (page == -2) {
        /* Atlas full: draw what is queued, drop every page, start again. */
        if (!nk_ui_sdlr_flush_quads(r, *pending_page, *pending_quads)) {
            return NULL;
        }
        *pending_quads = 0;
        ++r->stats.atlas_rebuilds;
        nk_ui_sdlr_drop_atlas(r);
        page = nk_ui_sdlr_place(r, bitmap.width, bitmap.height, &x, &y);
        /* The raster result may have been overwritten by the flush's text calls
           only if the backend shares scratch; flush draws no text, so it holds. */
    }
    /* A page SDL could not create or a bitmap it could not take is a failed
       render, not a blank glyph: nothing is cached, so the next render tries
       again. */
    if (page == -3 || (page >= 0 && !nk_ui_sdlr_upload(r, page, x, y, &bitmap))) {
        return NULL;
    }
    entry = nk_ui_sdlr_add_entry(r, font, px, glyph);
    if (entry == NULL) {
        return NULL;
    }
    if (page < 0) {
        return entry; /* too large for any page: skipped, cached */
    }
    entry->page = page;
    entry->x = x;
    entry->y = y;
    entry->w = bitmap.width;
    entry->h = bitmap.height;
    entry->bearing_x = bitmap.bearing_x;
    entry->bearing_y = bitmap.bearing_y;
    return entry;
}

/* ---- drawing ---- */

typedef struct {
    NkUiPixelRect stack[NK_UI_SDLR_CLIP_DEPTH];
    int depth;
    bool empty;
} NkUiSdlrClip;

static NkUiPixelRect nk_ui_sdlr_clip_current(const NkUiSdlrClip *clip) {
    return clip->stack[clip->depth - 1];
}

static void nk_ui_sdlr_apply_clip(NkUiSdlr *r, NkUiSdlrClip *clip) {
    NkUiPixelRect rect = nk_ui_sdlr_clip_current(clip);
    SDL_Rect sdl_rect;
    clip->empty = rect.x1 <= rect.x0 || rect.y1 <= rect.y0;
    if (clip->empty) {
        return;
    }
    sdl_rect.x = rect.x0;
    sdl_rect.y = rect.y0;
    sdl_rect.w = rect.x1 - rect.x0;
    sdl_rect.h = rect.y1 - rect.y0;
    SDL_SetRenderClipRect(r->renderer, &sdl_rect);
}

/* Back to the open scissor's clip, or with no scissor open to the area being drawn, or none. */
static void nk_ui_sdlr_restore_clip(NkUiSdlr *r, NkUiSdlrClip *clip) {
    if (clip->depth == 1 && r->area == NULL) {
        SDL_SetRenderClipRect(r->renderer, NULL);
        clip->empty = false;
    } else {
        nk_ui_sdlr_apply_clip(r, clip);
    }
}

/* Clips the renderer to a text, waves or image command's own clip (its bounds
   inside every open scissor, nk_ui_draw.h), as the Vulkan backend scissors each
   draw: ink past the bounds, such as a label wider than its box, is cut alike.
   False when the clip is empty and the command draws nothing. Rectangles and
   borders keep the scissor's clip, since their geometry lies within their
   bounds, so neighbours still draw as one batch. */
static bool nk_ui_sdlr_clip_command(NkUiSdlr *r, const NkUiDrawCmd *cmd) {
    SDL_Rect rect;
    int x1 = cmd->clip[2];
    int y1 = cmd->clip[3];
    rect.x = cmd->clip[0];
    rect.y = cmd->clip[1];
    if (r->area != NULL) {
        rect.x = SDL_max(rect.x, r->area->x0);
        rect.y = SDL_max(rect.y, r->area->y0);
        x1 = SDL_min(x1, r->area->x1);
        y1 = SDL_min(y1, r->area->y1);
    }
    if ((int64_t)x1 - rect.x > INT_MAX || (int64_t)y1 - rect.y > INT_MAX) {
        SDL_Rect view;
        if (!SDL_GetRenderViewport(r->renderer, &view)) {
            return false;
        }
        rect.x = SDL_max(rect.x, 0);
        rect.y = SDL_max(rect.y, 0);
        x1 = SDL_min(x1, view.w);
        y1 = SDL_min(y1, view.h);
    }
    if (x1 <= rect.x || y1 <= rect.y) {
        return false;
    }
    rect.w = x1 - rect.x;
    rect.h = y1 - rect.y;
    SDL_SetRenderClipRect(r->renderer, &rect);
    return true;
}

static SDL_FColor nk_ui_sdlr_color(uint32_t rgba_pm) {
    SDL_FColor color;
    color.r = (float)((rgba_pm >> 24) & 0xFFu) / 255.0f;
    color.g = (float)((rgba_pm >> 16) & 0xFFu) / 255.0f;
    color.b = (float)((rgba_pm >> 8) & 0xFFu) / 255.0f;
    color.a = (float)(rgba_pm & 0xFFu) / 255.0f;
    return color;
}

/* False when SDL refuses the geometry. */
static bool nk_ui_sdlr_flush_quads(NkUiSdlr *r, int page, int quads) {
    const NkUiSdlrQuadVertex *v = r->quad_vertices;
    if (quads <= 0 || page < 0 || page >= r->page_count) {
        return true;
    }
    return SDL_RenderGeometryRaw(r->renderer, r->pages[page].texture,
                                 &v->x, (int)sizeof(*v), &v->color, (int)sizeof(*v),
                                 &v->u, (int)sizeof(*v), quads * 4,
                                 r->quad_indices, quads * 6, (int)sizeof(int));
}

static bool nk_ui_sdlr_reserve_quads(NkUiSdlr *r, size_t glyphs) {
    size_t i;
    if (glyphs <= r->quad_capacity) {
        return true;
    }
    {
        NkUiSdlrQuadVertex *vertices = (NkUiSdlrQuadVertex *)realloc(
            r->quad_vertices, glyphs * 4u * sizeof(*vertices));
        int *indices;
        if (vertices == NULL) {
            return false;
        }
        r->quad_vertices = vertices;
        indices = (int *)realloc(r->quad_indices, glyphs * 6u * sizeof(*indices));
        if (indices == NULL) {
            return false;
        }
        r->quad_indices = indices;
    }
    for (i = 0; i < glyphs; ++i) {
        int base = (int)(i * 4u);
        int *index = r->quad_indices + i * 6u;
        index[0] = base;
        index[1] = base + 1;
        index[2] = base + 2;
        index[3] = base;
        index[4] = base + 2;
        index[5] = base + 3;
    }
    r->quad_capacity = glyphs;
    return true;
}

static int nk_ui_sdlr_round(float value) {
    return (int)floorf(value + 0.5f);
}

static bool nk_ui_sdlr_draw_text(NkUiSdlr *r, const NkUiDrawCmd *cmd) {
    const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
    NkUiTextSize size;
    SDL_FColor color;
    size_t needed;
    int count;
    int i;
    int origin_x;
    int baseline_y;
    int pending_page = -1;
    int pending_quads = 0;
    if (run == NULL || run->text == NULL || run->length == 0 || run->size_px <= 0 ||
        r->text.shape == NULL || r->text.raster == NULL) {
        return true;
    }
    needed = run->length < NK_UI_SDLR_MAX_GLYPHS_PER_RUN ? run->length : NK_UI_SDLR_MAX_GLYPHS_PER_RUN;
    if (needed > r->glyph_capacity) {
        NkUiGlyph *grown = (NkUiGlyph *)realloc(r->glyphs, needed * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        r->glyphs = grown;
        r->glyph_capacity = needed;
    }
    if (!nk_ui_sdlr_reserve_quads(r, needed)) {
        return false;
    }
    count = r->text.shape(r->text.user, run->font, run->size_px, run->text, run->length,
                          r->glyphs, (int)needed);
    if (count <= 0) {
        if (count < 0) {
            r->left_out = true; /* it could not be laid out */
        }
        return true;
    }
    if ((size_t)count > needed) {
        count = (int)needed; /* never read past the glyphs the buffer holds */
    }
    memset(&size, 0, sizeof(size));
    if (r->text.measure != NULL) {
        size = r->text.measure(r->text.user, run->font, run->size_px, run->text, run->length);
        if (run->center && !(size.width > 0.0f)) {
            r->left_out = true;
            return true; /* it has glyphs, so measuring failed: its place is not known */
        }
    }
    /* Centre the face's line box in the command's bounds (CSS half-leading),
       then snap: the baseline is a whole pixel row. */
    origin_x = cmd->bounds[0];
    if (run->center) {
        origin_x += nk_ui_sdlr_round(((float)(cmd->bounds[2] - cmd->bounds[0]) -
                                      size.width) * 0.5f);
    }
    baseline_y = cmd->bounds[1] +
                 nk_ui_sdlr_round(((float)(cmd->bounds[3] - cmd->bounds[1]) - size.height) * 0.5f) +
                 nk_ui_sdlr_round(size.baseline);
    color = nk_ui_sdlr_color(cmd->rgba_pm);
    for (i = 0; i < count; ++i) {
        const NkUiGlyph *glyph = &r->glyphs[i];
        const NkUiSdlrEntry *entry = nk_ui_sdlr_glyph(r, run->font, run->size_px, glyph->glyph,
                                                      &pending_page, &pending_quads);
        NkUiSdlrQuadVertex *quad;
        float x0;
        float y0;
        float x1;
        float y1;
        float u0;
        float v0;
        float u1;
        float v1;
        float inverse;
        int k;
        if (entry == NULL) {
            nk_ui_sdlr_flush_quads(r, pending_page, pending_quads);
            return false;
        }
        if (entry->page < 0) {
            continue;
        }
        if (pending_quads > 0 && entry->page != pending_page) {
            if (!nk_ui_sdlr_flush_quads(r, pending_page, pending_quads)) {
                return false;
            }
            pending_quads = 0;
        }
        pending_page = entry->page;
        x0 = (float)(origin_x +
                     nk_ui_sdlr_round(glyph->x + run->letter_spacing * (float)glyph->text_index) +
                     entry->bearing_x);
        y0 = (float)(baseline_y + nk_ui_sdlr_round(glyph->y) - entry->bearing_y);
        x1 = x0 + (float)entry->w;
        y1 = y0 + (float)entry->h;
        inverse = 1.0f / (float)r->page_size;
        u0 = (float)entry->x * inverse;
        v0 = (float)entry->y * inverse;
        u1 = (float)(entry->x + entry->w) * inverse;
        v1 = (float)(entry->y + entry->h) * inverse;
        quad = r->quad_vertices + (size_t)pending_quads * 4u;
        quad[0].x = x0; quad[0].y = y0; quad[0].u = u0; quad[0].v = v0;
        quad[1].x = x1; quad[1].y = y0; quad[1].u = u1; quad[1].v = v0;
        quad[2].x = x1; quad[2].y = y1; quad[2].u = u1; quad[2].v = v1;
        quad[3].x = x0; quad[3].y = y1; quad[3].u = u0; quad[3].v = v1;
        for (k = 0; k < 4; ++k) {
            quad[k].color = color;
        }
        ++pending_quads;
        ++r->stats.glyphs_drawn;
    }
    if (!nk_ui_sdlr_flush_quads(r, pending_page, pending_quads)) {
        return false;
    }
    ++r->stats.text_runs_drawn;
    return true;
}

/* ---- public ---- */

NkUiSdlr *nk_ui_sdlr_create(struct SDL_Renderer *renderer, const NkUiTextBackend *text) {
    NkUiSdlr *r;
    SDL_PropertiesID props;
    Sint64 max_texture;
    const char *driver;
    if (renderer == NULL) {
        return NULL;
    }
    r = (NkUiSdlr *)calloc(1, sizeof(*r));
    if (r == NULL) {
        return NULL;
    }
    r->renderer = renderer;
    driver = SDL_GetRendererName(renderer);
    r->software = driver != NULL && strcmp(driver, "software") == 0;
    if (text != NULL) {
        r->text = *text;
    }
    r->density = 0.0f;
    r->page_size = NK_UI_SDLR_PAGE_SIZE;
    props = SDL_GetRendererProperties(renderer);
    max_texture = props != 0 ? SDL_GetNumberProperty(props,
                                  SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, 0) : 0;
    if (max_texture > 0 && max_texture < r->page_size) {
        r->page_size = (int)max_texture;
    }
    if (max_texture > 0 && max_texture <= INT_MAX) {
        r->max_texture_side = (int)max_texture;
    }
    return r;
}

void nk_ui_sdlr_destroy(NkUiSdlr *r) {
    if (r == NULL) {
        return;
    }
    if (r->page) SDL_DestroyTexture(r->page);
    nk_ui_sdlr_drop_atlas(r);
    free(r->entries);
    free(r->table);
    free(r->colors);
    free(r->outside);
    free(r->glyphs);
    free(r->quad_vertices);
    free(r->quad_indices);
    free(r->upload);
    if (r->waves_texture != NULL) {
        SDL_DestroyTexture(r->waves_texture);
    }
    for (size_t i = 0; i < NK_UI_SDLR_IMAGE_CACHE; ++i) {
        if (r->images[i].texture != NULL) {
            SDL_DestroyTexture(r->images[i].texture);
        }
    }
    free(r->waves_pixels);
    free(r->kept);
    free(r->incoming);
    free(r);
}

void nk_ui_sdlr_set_scale(NkUiSdlr *r, float density) {
    if (r == NULL || !(density > 0.0f) || !isfinite(density) || density == r->density) {
        return;
    }
    if (r->page_count > 0 || r->entry_count > 0) {
        ++r->stats.atlas_rebuilds;
    }
    nk_ui_sdlr_drop_atlas(r);
    r->density = density;
    r->kept_valid = false;
}

void nk_ui_sdlr_reset(NkUiSdlr *r) {
    size_t i;
    if (r == NULL) {
        return;
    }
    if (r->page) SDL_DestroyTexture(r->page);
    r->page = NULL;
    r->page_ready = false;
    /* After a device reset the old textures are gone; the next render rebuilds what
       it draws. Destroying a lost texture only releases SDL's own record of it. */
    nk_ui_sdlr_drop_atlas(r);
    if (r->waves_texture != NULL) {
        SDL_DestroyTexture(r->waves_texture);
        r->waves_texture = NULL;
    }
    r->waves_w = 0;
    r->waves_h = 0;
    r->waves_valid = false;
    for (i = 0; i < NK_UI_SDLR_IMAGE_CACHE; ++i) {
        if (r->images[i].texture != NULL) {
            SDL_DestroyTexture(r->images[i].texture);
        }
    }
    memset(r->images, 0, sizeof(r->images));
    r->kept_valid = false;
    ++r->stats.device_resets;
}

void nk_ui_sdlr_get_stats(const NkUiSdlr *r, NkUiSdlrStats *out) {
    if (out == NULL) {
        return;
    }
    if (r == NULL) {
        memset(out, 0, sizeof(*out));
        return;
    }
    *out = r->stats;
    out->atlas_pages = (uint32_t)r->page_count;
    out->atlas_glyphs = (uint32_t)r->entry_count;
}

/* SDL's software renderer can scale the whole box into a temporary surface
   before clipping it, even if only a few pixels will be visible (#3538).
   SDL_BlitSurfaceUncheckedScaled accepts at most UINT16_MAX pixels per side.
   For boxes that need clipping, also bound the temporary surface to 256 MiB of RGBA
   pixels, or two viewports for targets that are already that large. Keep the
   original SDL draw within those limits, preserving its sampling exactly.
   A nonempty crop requests a one-to-one copy of the visible pixels instead. */
static bool nk_ui_sdlr_texture_box(NkUiSdlr *r, const NkUiDrawCmd *cmd, SDL_Rect *crop) {
    const int *box = cmd->bounds;
    const int *clip = cmd->clip;
    int64_t w = (int64_t)box[2] - box[0];
    int64_t h = (int64_t)box[3] - box[1];
    SDL_Rect view;
    int x0;
    int y0;
    int x1;
    int y1;
    int64_t budget;
    const int64_t min_budget = INT64_C(64) * 1024 * 1024;
    *crop = (SDL_Rect){0, 0, 0, 0};
    if (w <= 0 || h <= 0) {
        return false;
    }
    if (!SDL_GetRenderViewport(r->renderer, &view) || view.w <= 0 || view.h <= 0) {
        return true;
    }
    x0 = SDL_max(0, SDL_max(box[0], clip[0]));
    y0 = SDL_max(0, SDL_max(box[1], clip[1]));
    x1 = SDL_min(view.w, SDL_min(box[2], clip[2]));
    y1 = SDL_min(view.h, SDL_min(box[3], clip[3]));
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }
    budget = SDL_max(min_budget, 2 * (int64_t)view.w * view.h);
    if (r->software && (w > UINT16_MAX || h > UINT16_MAX || w > budget / h)) {
        *crop = (SDL_Rect){x0, y0, x1 - x0, y1 - y0};
    }
    return true;
}

static double nk_ui_sdlr_sample_coordinate(double pixel, double step, int texels) {
    double coord = pixel * step - 0.5;
    return SDL_clamp(coord, 0.0, (double)(texels - 1));
}

/* Sample the original box at device pixel centers. SDL's software renderer
   truncates fractional source rects and UVs to integer texels, which changes
   the phase when a texture is cropped. A viewport-sized texture keeps both
   the original filter phase and the texels on both sides of each crop edge. */
static SDL_Texture *nk_ui_sdlr_sample_texture(NkUiSdlr *r, const uint8_t *source, int w, int h,
                                              const int box[4], const SDL_Rect *crop) {
    double step_x = w / ((double)box[2] - box[0]);
    double step_y = h / ((double)box[3] - box[1]);
    SDL_Texture *texture = SDL_CreateTexture(r->renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STREAMING, crop->w, crop->h);
    void *pixels;
    int pitch;
    if (texture == NULL) {
        return NULL;
    }
    if (!SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED) ||
        !SDL_LockTexture(texture, NULL, &pixels, &pitch)) {
        SDL_DestroyTexture(texture);
        return NULL;
    }
    for (int y = 0; y < crop->h; ++y) {
        double sy = nk_ui_sdlr_sample_coordinate(crop->y + y + 0.5 - box[1], step_y, h);
        int y0 = (int)sy;
        int y1 = SDL_min(y0 + 1, h - 1);
        double fy = sy - y0;
        const uint8_t *top = source + (size_t)y0 * (size_t)w * 4u;
        const uint8_t *bottom = source + (size_t)y1 * (size_t)w * 4u;
        uint8_t *out = (uint8_t *)pixels + (size_t)y * (size_t)pitch;
        for (int x = 0; x < crop->w; ++x, out += 4) {
            double sx = nk_ui_sdlr_sample_coordinate(crop->x + x + 0.5 - box[0], step_x, w);
            int x0 = (int)sx * 4;
            int x1 = SDL_min((int)sx + 1, w - 1) * 4;
            double fx = sx - (int)sx;
            for (int c = 0; c < 4; ++c) {
                double a = top[x0 + c] + fx * (top[x1 + c] - top[x0 + c]);
                double b = bottom[x0 + c] + fx * (bottom[x1 + c] - bottom[x0 + c]);
                out[c] = (uint8_t)(a + fy * (b - a) + 0.5);
            }
        }
    }
    SDL_UnlockTexture(texture);
    return texture;
}

/* Uncut images are uploaded on first use. A sampled crop is specific to this
   draw and always transient. A full cache gives up the entry drawn longest ago; one drawn in this render is never evicted, so an
   image beyond that is uploaded for this draw only (*transient is set). */
static SDL_Texture *nk_ui_sdlr_image_texture(NkUiSdlr *r, const NkUiImage *image,
                                             int width, int height, const int bounds[4],
                                             const SDL_Rect *crop, bool *transient) {
    NkUiSdlrImageEntry *slot = NULL;
    SDL_Texture *texture;
    uint8_t *shrunk = NULL;
    const uint8_t *pixels = image->rgba_pm;
    size_t i;
    *transient = crop->w > 0;
    if (!*transient) {
        for (i = 0; i < NK_UI_SDLR_IMAGE_CACHE; ++i) {
            if (r->images[i].serial == image->serial && r->images[i].texture != NULL &&
                r->images[i].width == width && r->images[i].height == height) {
                r->images[i].last_used = r->render_count;
                return r->images[i].texture;
            }
        }
        for (i = 0; i < NK_UI_SDLR_IMAGE_CACHE; ++i) {
            NkUiSdlrImageEntry *entry = &r->images[i];
            if (entry->texture == NULL) {
                slot = entry;
                break;
            }
            if (entry->last_used != r->render_count &&
                (slot == NULL || entry->last_used < slot->last_used)) {
                slot = entry;
            }
        }
    }
    if (width != (int)image->width || height != (int)image->height) {
        shrunk = (uint8_t *)malloc((size_t)width * (size_t)height * 4u);
        if (shrunk == NULL ||
            !nk_ui_image_resample(image, (uint32_t)width, (uint32_t)height, shrunk)) {
            free(shrunk);
            return NULL;
        }
        pixels = shrunk;
    }
    if (*transient) {
        texture = nk_ui_sdlr_sample_texture(r, pixels, width, height, bounds, crop);
    } else {
        texture = SDL_CreateTexture(r->renderer, SDL_PIXELFORMAT_RGBA32,
                                    SDL_TEXTUREACCESS_STATIC, width, height);
        if (texture != NULL) {
            SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
            SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR);
            if (!SDL_UpdateTexture(texture, NULL, pixels, width * 4)) {
                SDL_DestroyTexture(texture);
                texture = NULL;
            }
        }
    }
    free(shrunk);
    if (texture == NULL) {
        return NULL;
    }
    ++r->stats.image_uploads;
    if (slot == NULL) {
        *transient = true;
        return texture;
    }
    if (slot->texture != NULL) {
        SDL_DestroyTexture(slot->texture);
    }
    slot->serial = image->serial;
    slot->width = width;
    slot->height = height;
    slot->last_used = r->render_count;
    slot->texture = texture;
    return texture;
}

static bool nk_ui_sdlr_draw_image(NkUiSdlr *r, const NkUiDrawCmd *cmd) {
    const NkUiImage *image = (const NkUiImage *)cmd->custom;
    static const int indices[6] = {0, 1, 2, 0, 2, 3};
    NkUiSdlrQuadVertex q[4];
    SDL_Rect crop;
    SDL_Texture *texture;
    SDL_FColor color;
    bool transient = false;
    bool drawn;
    int width;
    int height;
    float x0;
    float y0;
    float x1;
    float y1;
    int k;
    if (image == NULL || image->rgba_pm == NULL ||
        image->width > (uint32_t)NK_UI_SDLR_IMAGE_MAX_SIDE ||
        image->height > (uint32_t)NK_UI_SDLR_IMAGE_MAX_SIDE ||
        !nk_ui_sdlr_image_upload_size(image->width, image->height, cmd->bounds, &width, &height)) {
        return true;
    }
    if (!nk_ui_sdlr_texture_box(r, cmd, &crop)) {
        return true; /* nothing of it is on the target */
    }
    texture = nk_ui_sdlr_image_texture(r, image, width, height, cmd->bounds, &crop, &transient);
    if (texture == NULL) {
        ++r->stats.images_failed;
        r->left_out = true;
        return true; /* an image that cannot upload is left out, never fatal */
    }
    x0 = (float)(crop.w > 0 ? crop.x : cmd->bounds[0]);
    y0 = (float)(crop.w > 0 ? crop.y : cmd->bounds[1]);
    x1 = (float)(crop.w > 0 ? crop.x + crop.w : cmd->bounds[2]);
    y1 = (float)(crop.w > 0 ? crop.y + crop.h : cmd->bounds[3]);
    color = nk_ui_sdlr_color(cmd->rgba_pm);
    q[0].x = x0; q[0].y = y0; q[0].u = 0.0f; q[0].v = 0.0f;
    q[1].x = x1; q[1].y = y0; q[1].u = 1.0f; q[1].v = 0.0f;
    q[2].x = x1; q[2].y = y1; q[2].u = 1.0f; q[2].v = 1.0f;
    q[3].x = x0; q[3].y = y1; q[3].u = 0.0f; q[3].v = 1.0f;
    for (k = 0; k < 4; ++k) {
        q[k].color = color;
    }
    drawn = SDL_RenderGeometryRaw(r->renderer, texture, &q[0].x, (int)sizeof(q[0]),
                                  &q[0].color, (int)sizeof(q[0]), &q[0].u, (int)sizeof(q[0]),
                                  4, indices, 6, (int)sizeof(int));
    if (transient) {
        SDL_DestroyTexture(texture);
    }
    if (!drawn) {
        return false; /* SDL refused the geometry: the frame is not drawn */
    }
    ++r->stats.images_drawn;
    return true;
}

/* Draws one waves command: the frame is re-rendered only when its phases, size
   or palette changed, so a held-still frame costs one textured quad. */
static bool nk_ui_sdlr_draw_waves(NkUiSdlr *r, const NkUiDrawCmd *cmd) {
    const NkUiWavesCommand *command = (const NkUiWavesCommand *)cmd->custom;
    int64_t bw = (int64_t)cmd->bounds[2] - cmd->bounds[0];
    int64_t bh = (int64_t)cmd->bounds[3] - cmd->bounds[1];
    int w;
    int h;
    SDL_FRect dst;
    SDL_Rect crop;
    if (command == NULL || bw <= 0 || bh <= 0) {
        return true;
    }
    if (!nk_ui_sdlr_texture_box(r, cmd, &crop)) {
        return true; /* nothing of it is on the target */
    }
    w = (int)SDL_min((bw + NK_UI_SDLR_WAVES_DIVISOR - 1) / NK_UI_SDLR_WAVES_DIVISOR,
                     NK_UI_SDLR_WAVES_MAX_W);
    h = (int)SDL_min(bh * w / bw, NK_UI_SDLR_WAVES_MAX_H);
    if (r->max_texture_side > 0 && h > r->max_texture_side) {
        h = r->max_texture_side;
    }
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (r->waves_texture == NULL || r->waves_w != w || r->waves_h != h) {
        uint8_t *pixels;
        if (r->waves_texture != NULL) {
            SDL_DestroyTexture(r->waves_texture);
            r->waves_texture = NULL;
        }
        pixels = (uint8_t *)realloc(r->waves_pixels, (size_t)w * (size_t)h * 4u);
        if (pixels == NULL) {
            return false;
        }
        r->waves_pixels = pixels;
        r->waves_texture = SDL_CreateTexture(r->renderer, SDL_PIXELFORMAT_RGBA32,
                                             SDL_TEXTUREACCESS_STATIC, w, h);
        if (r->waves_texture == NULL) {
            return false;
        }
        SDL_SetTextureBlendMode(r->waves_texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
        SDL_SetTextureScaleMode(r->waves_texture, SDL_SCALEMODE_LINEAR);
        r->waves_w = w;
        r->waves_h = h;
        r->waves_valid = false;
    }
    if (!r->waves_valid || memcmp(&r->waves_last, command, sizeof(*command)) != 0) {
        uint64_t start = r->waves_ns ? SDL_GetTicksNS() : 0;
        bool rendered = nk_ui_waves_render_command(command, (uint32_t)w, (uint32_t)h,
                                                   r->waves_pixels, (size_t)w * 4u);
        if (r->waves_ns) *r->waves_ns += SDL_GetTicksNS() - start;
        if (!rendered || !SDL_UpdateTexture(r->waves_texture, NULL, r->waves_pixels, w * 4)) {
            return false;
        }
        r->waves_last = *command;
        r->waves_valid = true;
        ++r->stats.waves_rendered;
    }
    ++r->stats.waves_drawn;
    if (crop.w > 0) {
        SDL_Texture *texture = nk_ui_sdlr_sample_texture(r, r->waves_pixels, w, h,
                                                         cmd->bounds, &crop);
        bool drawn;
        if (texture == NULL) {
            return false;
        }
        dst = (SDL_FRect){(float)crop.x, (float)crop.y, (float)crop.w, (float)crop.h};
        drawn = SDL_RenderTexture(r->renderer, texture, NULL, &dst);
        SDL_DestroyTexture(texture);
        return drawn;
    }
    dst = (SDL_FRect){(float)cmd->bounds[0], (float)cmd->bounds[1], (float)bw, (float)bh};
    return SDL_RenderTexture(r->renderer, r->waves_texture, NULL, &dst);
}

/* A list the SDL renderer can draw: well formed (nk_ui_draw_list_valid, the
   check the Vulkan backend makes too), and with vertex and index counts that
   fit SDL_RenderGeometryRaw's int counts. */
static bool nk_ui_sdlr_list_valid(const NkUiDrawList *list) {
    return list->nv <= (uint32_t)INT_MAX && list->ni <= (uint32_t)INT_MAX &&
           nk_ui_draw_list_valid(list);
}

/* False when SDL refuses the geometry. */
static bool nk_ui_sdlr_draw_triangles(NkUiSdlr *r, const NkUiDrawList *list,
                                      uint32_t first, uint32_t count) {
    if (count == 0) {
        return true;
    }
    return SDL_RenderGeometryRaw(r->renderer, NULL,
                                 &list->v[0].x, (int)sizeof(NkUiVertex),
                                 r->colors, (int)sizeof(SDL_FColor),
                                 r->software ? &r->outside[0].r : &list->v[0].u,
                                 r->software ? (int)sizeof(SDL_FColor) : (int)sizeof(NkUiVertex),
                                 (int)list->nv, list->idx + first, (int)count,
                                 (int)sizeof(uint32_t));
}

/* SDL's software renderer draws two triangles that make an upright box of one colour as a filled
   box. It sets SDL_BLENDMODE_BLEND for it and keeps that to the end of the call, so the box and
   everything after it, the soft edges of rounded shapes too, have their premultiplied colours
   multiplied by their alpha again. And it looks for boxes with the wrong stride in the texture
   coordinates, so whether it finds one depends on unrelated vertices (SDL 3.4.18,
   SDL_SW_RenderGeometryRaw; #5474). The same shape so came out darker in some lists than in
   others. A command that is a box is drawn here instead, in the blend mode set. SDL finds none in
   the rest, such as in a thin corner: it takes a box only when its texture coordinates are 0 to 1,
   and the ones it gets (NkUiSdlr.outside) are all 2. It uses them for nothing else, as there is no
   texture, and reads the same ones with either stride. */
static bool nk_ui_sdlr_box(const NkUiDrawList *list, const NkUiDrawCmd *cmd, SDL_FRect *box) {
    const uint32_t *idx = list->idx + cmd->first;
    const NkUiVertex *a;
    const NkUiVertex *b;
    const NkUiVertex *c;
    const NkUiVertex *d;
    if (cmd->count != 6u || idx[3] != idx[0] || idx[4] != idx[2]) {
        return false;
    }
    a = &list->v[idx[0]];
    b = &list->v[idx[1]];
    c = &list->v[idx[2]];
    d = &list->v[idx[5]];
    if (b->x != c->x || b->y != a->y || d->x != a->x || d->y != c->y || c->x < a->x ||
        c->y < a->y || b->rgba_pm != a->rgba_pm || c->rgba_pm != a->rgba_pm ||
        d->rgba_pm != a->rgba_pm) {
        return false;
    }
    box->x = a->x;
    box->y = a->y;
    box->w = c->x - a->x;
    box->h = c->y - a->y;
    return true;
}

static bool nk_ui_sdlr_draw_box(NkUiSdlr *r, const SDL_FRect *box, const SDL_FColor *color) {
    if (box->w == 0.0f || box->h == 0.0f) {
        return true; /* SDL would draw it one pixel wide */
    }
    return SDL_SetRenderDrawColorFloat(r->renderer, color->r, color->g, color->b, color->a) &&
           SDL_RenderFillRect(r->renderer, box);
}

/* Checks a list and readies its vertex colours; false when it cannot be drawn. */
static bool nk_ui_sdlr_begin(NkUiSdlr *r, const NkUiDrawList *list) {
    uint32_t i;
    if (r == NULL || list == NULL || !nk_ui_sdlr_list_valid(list)) {
        return false;
    }
    ++r->render_count;
    if (list->nv > r->color_capacity) {
        SDL_FColor *grown = (SDL_FColor *)realloc(r->colors, list->nv * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        r->colors = grown;
        grown = (SDL_FColor *)realloc(r->outside, list->nv * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        r->outside = grown;
        for (i = 0; i < list->nv; ++i) {
            const SDL_FColor two = {2.0f, 2.0f, 2.0f, 2.0f};
            r->outside[i] = two;
        }
        r->color_capacity = list->nv;
    }
    for (i = 0; i < list->nv; ++i) {
        r->colors[i] = nk_ui_sdlr_color(list->v[i].rgba_pm);
    }
    return true;
}

static bool nk_ui_sdlr_meet(const NkUiPixelRect *a, const NkUiPixelRect *b) {
    return a->x0 < b->x1 && b->x0 < a->x1 && a->y0 < b->y1 && b->y0 < a->y1;
}

/* Draws a list nk_ui_sdlr_begin accepted: all of it, or with an area only the pixels inside it,
   for which `boxes` says what each command can touch. */
static bool nk_ui_sdlr_draw(NkUiSdlr *r, const NkUiDrawList *list, const NkUiPixelRect *area,
                            const NkUiSdlrKept *boxes) {
    NkUiSdlrClip clip;
    SDL_Rect previous_clip;
    SDL_BlendMode previous_blend = SDL_BLENDMODE_NONE;
    SDL_FColor previous_color = {0.0f, 0.0f, 0.0f, 0.0f};
    SDL_FRect box;
    bool had_clip;
    bool ok = true;
    uint32_t batch_first = 0;
    uint32_t batch_count = 0;
    uint32_t i;
    had_clip = SDL_RenderClipEnabled(r->renderer);
    memset(&previous_clip, 0, sizeof(previous_clip));
    if (had_clip) {
        SDL_GetRenderClipRect(r->renderer, &previous_clip);
    }
    SDL_GetRenderDrawBlendMode(r->renderer, &previous_blend);
    SDL_GetRenderDrawColorFloat(r->renderer, &previous_color.r, &previous_color.g,
                                &previous_color.b, &previous_color.a);
    SDL_SetRenderDrawBlendMode(r->renderer, SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    memset(&clip, 0, sizeof(clip));
    clip.depth = 1;
    clip.stack[0].x0 = INT_MIN / 2;
    clip.stack[0].y0 = INT_MIN / 2;
    clip.stack[0].x1 = INT_MAX / 2;
    clip.stack[0].y1 = INT_MAX / 2;
    r->area = area;
    if (area != NULL) {
        clip.stack[0] = *area;
    }
    nk_ui_sdlr_restore_clip(r, &clip);

    for (i = 0; i < list->ncmd && ok; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        bool geometry = cmd->kind == NK_UI_DRAW_RECTANGLE || cmd->kind == NK_UI_DRAW_BORDER;
        if (area != NULL && cmd->kind != NK_UI_DRAW_SCISSOR_START &&
            cmd->kind != NK_UI_DRAW_SCISSOR_END && !nk_ui_sdlr_meet(&boxes[i].box, area)) {
            continue;
        }
        if (geometry && !clip.empty && r->software && nk_ui_sdlr_box(list, cmd, &box)) {
            ok = nk_ui_sdlr_draw_triangles(r, list, batch_first, batch_count) &&
                 nk_ui_sdlr_draw_box(r, &box, &r->colors[list->idx[cmd->first]]);
            batch_count = 0;
            continue;
        }
        if (geometry && !clip.empty) {
            /* Commands append their indices in order, so neighbours batch. */
            if (batch_count > 0 && cmd->first == batch_first + batch_count) {
                batch_count += cmd->count;
            } else {
                ok = nk_ui_sdlr_draw_triangles(r, list, batch_first, batch_count);
                batch_first = cmd->first;
                batch_count = cmd->count;
            }
            continue;
        }
        ok = nk_ui_sdlr_draw_triangles(r, list, batch_first, batch_count);
        batch_count = 0;
        if (!ok) {
            break;
        }
        switch (cmd->kind) {
        case NK_UI_DRAW_RECTANGLE:
        case NK_UI_DRAW_BORDER:
            break; /* clipped away */
        case NK_UI_DRAW_TEXT:
            if (!clip.empty && nk_ui_sdlr_clip_command(r, cmd)) {
                ok = nk_ui_sdlr_draw_text(r, cmd);
                nk_ui_sdlr_restore_clip(r, &clip);
            }
            break;
        case NK_UI_DRAW_SCISSOR_START:
            if (clip.depth < NK_UI_SDLR_CLIP_DEPTH) {
                NkUiPixelRect parent = nk_ui_sdlr_clip_current(&clip);
                NkUiPixelRect next;
                next.x0 = cmd->clip[0] > parent.x0 ? cmd->clip[0] : parent.x0;
                next.y0 = cmd->clip[1] > parent.y0 ? cmd->clip[1] : parent.y0;
                next.x1 = cmd->clip[2] < parent.x1 ? cmd->clip[2] : parent.x1;
                next.y1 = cmd->clip[3] < parent.y1 ? cmd->clip[3] : parent.y1;
                clip.stack[clip.depth++] = next;
                nk_ui_sdlr_apply_clip(r, &clip);
            } else {
                ok = false; /* nesting deeper than any real screen */
            }
            break;
        case NK_UI_DRAW_SCISSOR_END:
            if (clip.depth > 1) {
                --clip.depth;
                nk_ui_sdlr_restore_clip(r, &clip);
            }
            break;
        case NK_UI_DRAW_CUSTOM:
            if (cmd->custom_kind == NK_UI_CUSTOM_WAVES) {
                if (!clip.empty && nk_ui_sdlr_clip_command(r, cmd)) {
                    ok = nk_ui_sdlr_draw_waves(r, cmd);
                    nk_ui_sdlr_restore_clip(r, &clip);
                }
            } else if (cmd->custom_kind == NK_UI_CUSTOM_IMAGE) {
                if (!clip.empty && nk_ui_sdlr_clip_command(r, cmd)) {
                    ok = nk_ui_sdlr_draw_image(r, cmd);
                    nk_ui_sdlr_restore_clip(r, &clip);
                }
            } else {
                ++r->stats.custom_skipped;
            }
            break;
        default:
            ++r->stats.custom_skipped;
            break;
        }
    }
    if (ok && !nk_ui_sdlr_draw_triangles(r, list, batch_first, batch_count)) {
        ok = false;
    }

    r->area = NULL;
    SDL_SetRenderDrawBlendMode(r->renderer, previous_blend);
    SDL_SetRenderDrawColorFloat(r->renderer, previous_color.r, previous_color.g, previous_color.b,
                                previous_color.a);
    SDL_SetRenderClipRect(r->renderer, had_clip ? &previous_clip : NULL);
    return ok;
}

bool nk_ui_sdlr_render(NkUiSdlr *r, const NkUiDrawList *list) {
    return nk_ui_sdlr_begin(r, list) && nk_ui_sdlr_draw(r, list, NULL, NULL);
}

bool nk_ui_sdlr_render_timed(NkUiSdlr *r, const NkUiDrawList *list, uint64_t *waves_ns) {
    if (!r) return false;
    r->waves_ns = waves_ns;
    bool ok = nk_ui_sdlr_render(r, list);
    r->waves_ns = NULL;
    return ok;
}

bool nk_ui_sdlr_has_page(const NkUiSdlr *r) {
    return r && r->page_ready;
}

/* Only called on presents. Keep one target at the safe viewport's pixel size.
   SDL restores the window's viewport on switching back. A resize while a
   question is open scales the still, never the question or its hit boxes. */
bool nk_ui_sdlr_launcher(NkUiSdlr *r, const NkUiDrawList *list, bool dialog, uint64_t *waves_ns) {
    SDL_Rect view;
    if (!r || !SDL_GetRenderViewport(r->renderer, &view)) return false;
    SDL_FRect dst = {0, 0, (float)view.w, (float)view.h};
    if (dialog) {
        if (r->page_ready && !SDL_RenderTexture(r->renderer, r->page, NULL, &dst)) return false;
        return nk_ui_sdlr_render_timed(r, list, waves_ns);
    }
    r->page_ready = false;
    if (r->page && (r->page->w != view.w || r->page->h != view.h)) {
        SDL_DestroyTexture(r->page);
        r->page = NULL;
    }
    if (!r->page)
        r->page = SDL_CreateTexture(r->renderer, SDL_PIXELFORMAT_RGBA8888,
                                    SDL_TEXTUREACCESS_TARGET, view.w, view.h);
    /* A renderer without a usable target still has the ordinary solid background. */
    if (!r->page || !SDL_SetRenderTarget(r->renderer, r->page))
        return nk_ui_sdlr_render_timed(r, list, waves_ns);
    bool ok = SDL_RenderClear(r->renderer) && nk_ui_sdlr_render_timed(r, list, waves_ns);
    if (!SDL_SetRenderTarget(r->renderer, NULL) || !ok) return false;
    r->page_ready = SDL_RenderTexture(r->renderer, r->page, NULL, &dst);
    return r->page_ready;
}

/* ---- a kept target ---- */

static bool nk_ui_sdlr_rect_empty(const NkUiPixelRect *rect) {
    return rect->x1 <= rect->x0 || rect->y1 <= rect->y0;
}

static NkUiPixelRect nk_ui_sdlr_rect_union(const NkUiPixelRect *a, const NkUiPixelRect *b) {
    NkUiPixelRect both;
    both.x0 = SDL_min(a->x0, b->x0);
    both.y0 = SDL_min(a->y0, b->y0);
    both.x1 = SDL_max(a->x1, b->x1);
    both.y1 = SDL_max(a->y1, b->y1);
    return both;
}

/* A coordinate as a pixel of a target `limit` wide, moved `margin` pixels outwards first. */
static int nk_ui_sdlr_edge(float at, int margin, int limit) {
    float pixel = (margin < 0 ? floorf(at) : ceilf(at)) + (float)margin;
    if (!(pixel > 0.0f)) return 0;
    return pixel < (float)limit ? (int)pixel : limit;
}

/* The part of a command's clip on a w x h target. */
static NkUiPixelRect nk_ui_sdlr_clip_box(const NkUiDrawCmd *cmd, int w, int h) {
    NkUiPixelRect box;
    box.x0 = SDL_clamp(cmd->clip[0], 0, w);
    box.y0 = SDL_clamp(cmd->clip[1], 0, h);
    box.x1 = SDL_clamp(cmd->clip[2], 0, w);
    box.y1 = SDL_clamp(cmd->clip[3], 0, h);
    return box;
}

/* The pixels a rectangle or border can touch: its vertices' box, with a pixel for the rounding,
   inside the open scissor. Its own clip does not cut it (nk_ui_sdlr_clip_command). */
static NkUiPixelRect nk_ui_sdlr_geometry_box(const NkUiDrawList *list, const NkUiDrawCmd *cmd,
                                             const NkUiPixelRect *scissor, int w, int h) {
    NkUiPixelRect box = {0, 0, 0, 0};
    uint32_t i;
    for (i = 0; i < cmd->count; ++i) {
        const NkUiVertex *v = &list->v[list->idx[cmd->first + i]];
        NkUiPixelRect at;
        at.x0 = nk_ui_sdlr_edge(v->x, -1, w);
        at.y0 = nk_ui_sdlr_edge(v->y, -1, h);
        at.x1 = nk_ui_sdlr_edge(v->x, 1, w);
        at.y1 = nk_ui_sdlr_edge(v->y, 1, h);
        box = i == 0 ? at : nk_ui_sdlr_rect_union(&box, &at);
    }
    box.x0 = SDL_max(box.x0, scissor->x0);
    box.y0 = SDL_max(box.y0, scissor->y0);
    box.x1 = SDL_min(box.x1, scissor->x1);
    box.y1 = SDL_min(box.y1, scissor->y1);
    return box;
}

/* What each command of a list is and the pixels of a w x h target it can touch. */
static void nk_ui_sdlr_describe(const NkUiDrawList *list, NkUiSdlrKept *out, int w, int h) {
    NkUiPixelRect scissors[NK_UI_DRAW_CLIP_DEPTH + 1u] = {{0, 0, 0, 0}};
    uint32_t depth = 0;
    uint32_t i;
    scissors[0].x1 = w;
    scissors[0].y1 = h;
    for (i = 0; i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        const NkUiPixelRect none = {0, 0, 0, 0};
        out[i].digest = nk_ui_draw_command_digest(list, i);
        out[i].box = none;
        if (cmd->kind == NK_UI_DRAW_SCISSOR_START) {
            /* Its clip is its scissor inside those around it, and a valid list nests no deeper. */
            scissors[++depth] = nk_ui_sdlr_clip_box(cmd, w, h);
        } else if (cmd->kind == NK_UI_DRAW_SCISSOR_END) {
            --depth;
        } else if (cmd->kind == NK_UI_DRAW_RECTANGLE || cmd->kind == NK_UI_DRAW_BORDER) {
            out[i].box = nk_ui_sdlr_geometry_box(list, cmd, &scissors[depth], w, h);
        } else {
            out[i].box = nk_ui_sdlr_clip_box(cmd, w, h);
        }
    }
}

/* Adds an area to draw again. Areas that meet become one, and so do the last two when there
   are too many. */
static void nk_ui_sdlr_add_change(NkUiPixelRect *areas, int *count, NkUiPixelRect add) {
    int i = 0;
    if (nk_ui_sdlr_rect_empty(&add)) {
        return;
    }
    while (i < *count) {
        if (nk_ui_sdlr_meet(&areas[i], &add) ||
            (*count == NK_UI_SDLR_MAX_CHANGES && i == *count - 1)) {
            add = nk_ui_sdlr_rect_union(&areas[i], &add);
            areas[i] = areas[--*count];
            i = 0;
        } else {
            ++i;
        }
    }
    areas[(*count)++] = add;
}

/* Whether two commands draw the same pixels. The digest is not enough: a rounded shape's soft
   edge lies a pixel outside its bounds, so when only the scissor beside it moves, its clip and
   so its digest stay, and only its box tells (#5496). */
static bool nk_ui_sdlr_same(const NkUiSdlrKept *a, const NkUiSdlrKept *b) {
    return a->digest == b->digest && a->box.x0 == b->box.x0 && a->box.y0 == b->box.y0 &&
           a->box.x1 == b->box.x1 && a->box.y1 == b->box.y1;
}

/* The areas in which two lists can draw different pixels. A pixel shows the commands that touch
   it, in order, so the commands of a longest common subsequence change nothing: only the boxes
   of the others count, the old one and the new. False when out of memory.

   What else a pixel depends on: the scale, the target's size and SDL's textures (a new one of
   either, or a device reset, draws everything); an image's pixels (new ones have a new serial,
   which the digest has); the draw color and the blend mode (each draw sets its own, and SDL finds
   no box to change them by, nk_ui_sdlr_box); an image, a text or a glyph left out for want of memory
   (NkUiSdlr.left_out: the next call draws everything); and the area drawn, whose edges are whole
   pixels, with a box a pixel wider than its vertices for those that are not. SDL cuts triangles,
   and since 3.4.0 scaled textures, to it exactly; SDL 3.2 rounds a scaled texture's cut. The
   renderer's own viewport, scale and color scale belong to the host, which leaves them alone. */
static bool nk_ui_sdlr_changes(const NkUiSdlrKept *old, uint32_t n, const NkUiSdlrKept *now,
                               uint32_t m, NkUiPixelRect *areas, int *count) {
    uint16_t *length;
    uint32_t i;
    uint32_t j;
    while (n > 0 && m > 0 && nk_ui_sdlr_same(old, now)) {
        ++old; ++now; --n; --m;
    }
    while (n > 0 && m > 0 && nk_ui_sdlr_same(&old[n - 1], &now[m - 1])) {
        --n; --m;
    }
    if (n == 0 || m == 0 || n >= UINT16_MAX || m >= UINT16_MAX ||
        n + 1u > NK_UI_SDLR_MAX_PAIRS / (m + 1u)) {
        for (i = 0; i < n; ++i) nk_ui_sdlr_add_change(areas, count, old[i].box);
        for (j = 0; j < m; ++j) nk_ui_sdlr_add_change(areas, count, now[j].box);
        return true;
    }
    /* length[i][j]: the longest common subsequence of old from i on and now from j on. */
    length = (uint16_t *)calloc((size_t)(n + 1u) * (m + 1u), sizeof(*length));
    if (length == NULL) {
        return false;
    }
#define NK_UI_SDLR_LENGTH(row, column) length[(size_t)(row) * (m + 1u) + (column)]
    for (i = n; i-- > 0;) {
        for (j = m; j-- > 0;) {
            NK_UI_SDLR_LENGTH(i, j) = nk_ui_sdlr_same(&old[i], &now[j])
                ? (uint16_t)(NK_UI_SDLR_LENGTH(i + 1u, j + 1u) + 1u)
                : SDL_max(NK_UI_SDLR_LENGTH(i + 1u, j), NK_UI_SDLR_LENGTH(i, j + 1u));
        }
    }
    i = 0;
    j = 0;
    while (i < n || j < m) {
        if (i < n && j < m && nk_ui_sdlr_same(&old[i], &now[j])) {
            ++i; ++j;
        } else if (j == m ||
                   (i < n && NK_UI_SDLR_LENGTH(i + 1u, j) >= NK_UI_SDLR_LENGTH(i, j + 1u))) {
            nk_ui_sdlr_add_change(areas, count, old[i++].box);
        } else {
            nk_ui_sdlr_add_change(areas, count, now[j++].box);
        }
    }
#undef NK_UI_SDLR_LENGTH
    free(length);
    return true;
}

static bool nk_ui_sdlr_clear_area(NkUiSdlr *r, const NkUiPixelRect *area) {
    SDL_FRect rect = {(float)area->x0, (float)area->y0, (float)(area->x1 - area->x0),
                      (float)(area->y1 - area->y0)};
    SDL_BlendMode blend = SDL_BLENDMODE_NONE;
    SDL_FColor color = {0.0f, 0.0f, 0.0f, 0.0f};
    SDL_Rect clip = {0, 0, 0, 0};
    bool clipped = SDL_RenderClipEnabled(r->renderer);
    bool ok;
    if (clipped) SDL_GetRenderClipRect(r->renderer, &clip);
    SDL_GetRenderDrawBlendMode(r->renderer, &blend);
    SDL_GetRenderDrawColorFloat(r->renderer, &color.r, &color.g, &color.b, &color.a);
    SDL_SetRenderClipRect(r->renderer, NULL);
    ok = SDL_SetRenderDrawBlendMode(r->renderer, SDL_BLENDMODE_NONE) &&
         SDL_SetRenderDrawColor(r->renderer, 0, 0, 0, 0) &&
         SDL_RenderFillRect(r->renderer, &rect);
    SDL_SetRenderDrawColorFloat(r->renderer, color.r, color.g, color.b, color.a);
    SDL_SetRenderDrawBlendMode(r->renderer, blend);
    SDL_SetRenderClipRect(r->renderer, clipped ? &clip : NULL);
    return ok;
}

bool nk_ui_sdlr_render_changes(NkUiSdlr *r, const NkUiDrawList *list) {
    NkUiPixelRect areas[NK_UI_SDLR_MAX_CHANGES];
    NkUiPixelRect all = {0, 0, 0, 0};
    NkUiSdlrKept *drawn;
    uint32_t capacity;
    int count = 0;
    int k;
    bool same;
    if (r == NULL) {
        return false;
    }
    same = r->kept_valid;
    r->kept_valid = false; /* until every pixel below is drawn */
    r->stats.changes_px = 0;
    if (!SDL_GetRenderOutputSize(r->renderer, &all.x1, &all.y1) || !nk_ui_sdlr_begin(r, list)) {
        return false;
    }
    if (list->ncmd > r->incoming_capacity) {
        NkUiSdlrKept *grown = (NkUiSdlrKept *)realloc(r->incoming, list->ncmd * sizeof(*grown));
        if (grown == NULL) {
            return false;
        }
        r->incoming = grown;
        r->incoming_capacity = list->ncmd;
    }
    nk_ui_sdlr_describe(list, r->incoming, all.x1, all.y1);
    if (same && r->kept_w == all.x1 && r->kept_h == all.y1) {
        if (!nk_ui_sdlr_changes(r->kept, r->kept_count, r->incoming, list->ncmd, areas, &count)) {
            return false;
        }
    } else {
        nk_ui_sdlr_add_change(areas, &count, all);
    }
    r->left_out = false;
    for (k = 0; k < count; ++k) {
        if (!nk_ui_sdlr_clear_area(r, &areas[k]) ||
            !nk_ui_sdlr_draw(r, list, &areas[k], r->incoming)) {
            return false;
        }
        r->stats.changes_px += (uint64_t)(areas[k].x1 - areas[k].x0) *
                               (uint64_t)(areas[k].y1 - areas[k].y0);
    }
    drawn = r->incoming;
    capacity = r->incoming_capacity;
    r->incoming = r->kept;
    r->incoming_capacity = r->kept_capacity;
    r->kept = drawn;
    r->kept_capacity = capacity;
    r->kept_count = list->ncmd;
    r->kept_w = all.x1;
    r->kept_h = all.y1;
    r->kept_valid = !r->left_out; /* else the next call draws everything, to try again */
    return true;
}

#endif /* NK_UI_WITH_SDL */
