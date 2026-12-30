/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* nk_ui SDL_Renderer backend and SDL3_ttf text engine (lane C3b), "Layer 2" of the
   nk_ui test plan: the software renderer into an in-memory surface, probed pixel by
   pixel at 1x, 1.25x and 2x. Snapshots are written as BMPs for review and are never
   compared byte for byte, because the SDL3 and FreeType builds float.

   Exit 77 means SKIP, with the reason on stdout: the build lacked the SDL3 or
   SDL3_ttf headers, the SDL3_ttf shared library cannot be loaded, or a fixture font
   is missing. Run from the repository root. */

#include "nk_ui.h"
#include "nk_ui_draw.h"
#include "nk_ui_image.h"
#include "nk_ui_theme.h"
#include "nk_ui_waves.h"
#include "backend/nk_ui_sdlr.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#define EXIT_SKIP 77

#if !defined(NK_UI_WITH_SDL) || !defined(NK_UI_WITH_SDL_TTF)

int main(void) {
    printf("SKIP nk_ui_sdlr: SDL3 and SDL3_ttf headers were not available at build time "
           "(NK_UI_WITH_SDL and NK_UI_WITH_SDL_TTF not defined)\n");
    return EXIT_SKIP;
}

#else

/* The recipe renames SDL_LoadFunction, so nk_ui_ttf.c resolves SDL3_ttf through
   nk_test_load_function below. Here it is SDL's own. */
#undef SDL_LoadFunction
#include <SDL3/SDL.h>
#include <SDL3_ttf/SDL_ttf.h>

#include <limits.h>
#include <math.h>

#if defined(_WIN32)
#include <windows.h>
#endif

static int g_failures = 0;

#define CHECK(condition, message) \
    do { \
        if (!(condition)) { \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            ++g_failures; \
            return 0; \
        } \
    } while (0)

#define GUDEA_PATH "tests/fixtures/fonts/gudea/Gudea-Regular.ttf"
#define MPLUS_PATH "tests/fixtures/fonts/mplus1p/MPLUS1p-Regular.ttf"
#define GOWUN_PATH "tests/fixtures/fonts/gowundodum/GowunDodum-Regular.ttf"

/* Hosts the same two faces nk_ui labels will use: font 0 is the Latin body face
   with the Japanese face as its per-glyph fallback, font 1 is the Japanese face. */
static NkUiTtf *g_ttf;

static const char kJapaneseTitle[] = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E"
                                     "\xE3\x81\xAE"
                                     "\xE3\x82\xBF\xE3\x82\xA4\xE3\x83\x88\xE3\x83\xAB";
static const uint32_t kJapaneseCodepoints[] = {0x65E5u, 0x672Cu, 0x8A9Eu, 0x306Eu,
                                               0x30BFu, 0x30A4u, 0x30C8u, 0x30EBu};

static bool file_exists(const char *path) {
    FILE *file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    fclose(file);
    return true;
}

/* ---- text engine ---- */

static int test_ttf_measure_and_kerning(void) {
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiTextSize a16 = text.measure(text.user, 0, 16, "A", 1);
    NkUiTextSize a32 = text.measure(text.user, 0, 32, "A", 1);
    NkUiTextSize v32 = text.measure(text.user, 0, 32, "V", 1);
    NkUiTextSize av32 = text.measure(text.user, 0, 32, "AV", 2);
    NkUiTextSize empty = text.measure(text.user, 0, 32, "", 0);
    NkUiGlyph glyphs[8];
    int count;
    CHECK(a16.width > 0.0f && a32.width > a16.width, "advance grows with the pixel size");
    CHECK(a32.height > 0.0f && a32.baseline > 0.0f && a32.baseline < a32.height,
          "line height and baseline are sane");
    CHECK(empty.width == 0.0f && empty.height == a32.height,
          "an empty string has no width and the face's line height");
    CHECK(av32.width < a32.width + v32.width,
          "the AV pair is kerned: shaped width is under the sum of the advances");
    count = text.shape(text.user, 0, 32, "AV", 2, glyphs, 8);
    CHECK(count == 2, "two glyphs for AV");
    CHECK(glyphs[1].x < a32.width, "the kerned V starts before the end of A's advance");
    CHECK(glyphs[0].codepoint == 'A' && glyphs[1].codepoint == 'V', "codepoints follow the text");
    CHECK(glyphs[0].x < glyphs[1].x, "glyphs advance left to right");
    CHECK(glyphs[0].advance_x > 0.0f && glyphs[1].advance_x > 0.0f, "advances are positive");
    CHECK(text.shape(text.user, 0, 32, "AV", 2, glyphs, 1) == 1, "shape honours max");
    CHECK(text.shape(text.user, 0, 32, "", 0, glyphs, 8) == 0, "shape of empty is empty");
    CHECK(text.shape(text.user, 5, 32, "A", 1, glyphs, 8) == 0, "unregistered font shapes nothing");
    return 1;
}

static int test_ttf_japanese_shaping(void) {
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiGlyph glyphs[16];
    NkUiGlyphBitmap bitmap;
    NkUiTextSize size;
    int count;
    int i;
    /* The body face has no kana or kanji; every one of these glyphs must come from
       the fallback face (depth 1), with a real glyph index. */
    count = text.shape(text.user, 0, 24, kJapaneseTitle, sizeof(kJapaneseTitle) - 1u, glyphs, 16);
    CHECK(count == 8, "one glyph per Japanese character");
    for (i = 0; i < count; ++i) {
        CHECK(glyphs[i].codepoint == kJapaneseCodepoints[i], "codepoint order matches the title");
        CHECK((glyphs[i].glyph >> 24) == 1u, "Japanese glyphs come from the fallback face");
        CHECK((glyphs[i].glyph & 0x00FFFFFFu) != 0u, "no .notdef glyph in the title");
        if (i > 0) {
            CHECK(glyphs[i].x > glyphs[i - 1].x, "Japanese glyphs advance left to right");
        }
        memset(&bitmap, 0, sizeof(bitmap));
        CHECK(text.raster(text.user, 0, 24, glyphs[i].glyph, &bitmap), "rasterise a Japanese glyph");
        CHECK(bitmap.width > 0 && bitmap.height > 0 && bitmap.pixels != NULL &&
              bitmap.pitch >= bitmap.width, "a Japanese glyph has a coverage bitmap");
        CHECK(bitmap.bearing_y == bitmap.height && bitmap.bearing_x == 0,
              "bitmap origin convention");
    }
    size = text.measure(text.user, 0, 24, kJapaneseTitle, sizeof(kJapaneseTitle) - 1u);
    CHECK(fabsf(size.width - 8.0f * 24.0f) <= 16.0f,
          "eight full-width characters measure about eight ems");
    /* The Japanese face alone agrees with the fallback path. */
    count = text.shape(text.user, 1, 24, kJapaneseTitle, sizeof(kJapaneseTitle) - 1u, glyphs, 16);
    CHECK(count == 8 && (glyphs[0].glyph >> 24) == 0u, "the Japanese face is depth 0 for itself");
    /* Mixed Latin and Japanese: the Latin letters stay in the body face. */
    count = text.shape(text.user, 0, 24, "A\xE6\x97\xA5\xE6\x9C\xAC V", 9, glyphs, 16);
    CHECK(count == 4, "A, two kanji and V (the space draws nothing)");
    CHECK((glyphs[0].glyph >> 24) == 0u && (glyphs[1].glyph >> 24) == 1u &&
          (glyphs[2].glyph >> 24) == 1u && (glyphs[3].glyph >> 24) == 0u,
          "per-glyph fallback depths for mixed text");
    CHECK(glyphs[3].codepoint == 'V', "V keeps its codepoint after wide glyphs");
    CHECK(glyphs[0].text_index == 0u && glyphs[1].text_index == 1u &&
              glyphs[2].text_index == 2u && glyphs[3].text_index == 4u,
          "text_index counts characters, the space that draws no glyph included");
    CHECK(!text.raster(text.user, 0, 24, (3u << 24) | 5u, &bitmap),
          "a fallback depth the font does not have is refused");
    return 1;
}

/* The SDL3_ttf calls whose failure the text backend must report (#5507): each is SDL3_ttf's own
   until a test names it in g_ttf_fails. */
typedef enum {
    TTF_FAILS_NONE,
    TTF_FAILS_OPEN_FONT,
    TTF_FAILS_CREATE_TEXT,
    TTF_FAILS_UPDATE_TEXT,
    TTF_FAILS_GLYPH_IMAGE
} TtfFailure;
static TtfFailure g_ttf_fails;
static TTF_Font *(SDLCALL *g_ttf_open_font)(SDL_IOStream *, bool, float);
static TTF_Text *(SDLCALL *g_ttf_create_text)(TTF_TextEngine *, TTF_Font *, const char *, size_t);
static bool (SDLCALL *g_ttf_update_text)(TTF_Text *);
static SDL_Surface *(SDLCALL *g_ttf_glyph_image)(TTF_Font *, Uint32, TTF_ImageType *);

static TTF_Font *SDLCALL ttf_open_font(SDL_IOStream *stream, bool closeio, float px) {
    if (g_ttf_fails == TTF_FAILS_OPEN_FONT) {
        if (closeio) (void)SDL_CloseIO(stream);
        return NULL;
    }
    return g_ttf_open_font(stream, closeio, px);
}

static TTF_Text *SDLCALL ttf_create_text(TTF_TextEngine *engine, TTF_Font *font, const char *text,
                                         size_t length) {
    return g_ttf_fails == TTF_FAILS_CREATE_TEXT ? NULL : g_ttf_create_text(engine, font, text, length);
}

static bool SDLCALL ttf_update_text(TTF_Text *text) {
    /* Laid out, then refused: operations that came with a failure are not a text's glyphs. */
    return g_ttf_update_text(text) && g_ttf_fails != TTF_FAILS_UPDATE_TEXT;
}

static SDL_Surface *SDLCALL ttf_glyph_image(TTF_Font *font, Uint32 glyph, TTF_ImageType *type) {
    return g_ttf_fails == TTF_FAILS_GLYPH_IMAGE ? NULL : g_ttf_glyph_image(font, glyph, type);
}

SDL_FunctionPointer SDLCALL nk_test_load_function(SDL_SharedObject *library, const char *name);
SDL_FunctionPointer SDLCALL nk_test_load_function(SDL_SharedObject *library, const char *name) {
    SDL_FunctionPointer real = SDL_LoadFunction(library, name);
#define FAILABLE(symbol, kept, stand_in) \
    if (real != NULL && strcmp(name, symbol) == 0) { \
        memcpy(&kept, &real, sizeof(kept)); \
        return (SDL_FunctionPointer)stand_in; \
    }
    FAILABLE("TTF_OpenFontIO", g_ttf_open_font, ttf_open_font)
    FAILABLE("TTF_CreateText", g_ttf_create_text, ttf_create_text)
    FAILABLE("TTF_UpdateText", g_ttf_update_text, ttf_update_text)
    FAILABLE("TTF_GetGlyphImageForIndex", g_ttf_glyph_image, ttf_glyph_image)
#undef FAILABLE
    return real;
}

static int test_ttf_failures_are_reported(void) {
    /* A text SDL3_ttf could not lay out shapes to a negative number and a glyph it could not draw
       fails to raster, so the renderer tries both again; each works once SDL3_ttf does (#5507). */
    static const TtfFailure shape_failures[] = {TTF_FAILS_OPEN_FONT, TTF_FAILS_CREATE_TEXT,
                                                TTF_FAILS_UPDATE_TEXT};
    NkUiTtf *ttf = nk_ui_ttf_create(NULL, 0);
    NkUiTextBackend text = nk_ui_ttf_backend(ttf);
    NkUiGlyph glyphs[16];
    NkUiGlyphBitmap bitmap;
    size_t i;
    int failed[3] = {0, 0, 0};
    int after[3] = {0, 0, 0};
    bool drawn = true;
    bool drawn_after = false;
    bool ready = ttf != NULL && nk_ui_ttf_add_font(ttf, 0, GUDEA_PATH);
    for (i = 0; ready && i < 3u; ++i) {
        g_ttf_fails = shape_failures[i];
        failed[i] = text.shape(text.user, 0, 24, "Play", 4, glyphs, 16);
        g_ttf_fails = TTF_FAILS_NONE;
        after[i] = text.shape(text.user, 0, 24, "Play", 4, glyphs, 16);
    }
    if (ready && after[2] == 4) {
        g_ttf_fails = TTF_FAILS_GLYPH_IMAGE;
        drawn = text.raster(text.user, 0, 24, glyphs[0].glyph, &bitmap);
        g_ttf_fails = TTF_FAILS_NONE;
        drawn_after = text.raster(text.user, 0, 24, glyphs[0].glyph, &bitmap) && bitmap.width > 0;
    }
    nk_ui_ttf_destroy(ttf);
    CHECK(ready, "a second SDL3_ttf backend with one font");
    CHECK(failed[0] < 0 && after[0] == 4, "a font that did not open is a failure, then a text");
    CHECK(failed[1] < 0 && after[1] == 4, "a text that was not made is a failure, then a text");
    CHECK(failed[2] < 0 && after[2] == 4, "a text that was not laid out is a failure, then a text");
    CHECK(!drawn && drawn_after, "a glyph without an image is a failure, not blank, then a glyph");
    return 1;
}

/* #4027: a fallback registered with nk_ui_ttf_add_font_deferred is read only when a text first
   needs one of its characters, and that text already measures, shapes and rasterises exactly as
   with the fallback read at start-up: no frame draws it with a missing glyph. A second deferred
   fallback after it (the Korean face) is not read for a text the first one draws whole, and is
   read for the first text with a character only it has. */
static int test_ttf_deferred_fallback(void) {
    NkUiTtf *lazy = nk_ui_ttf_create(NULL, 0);
    NkUiTextBackend eager_text = nk_ui_ttf_backend(g_ttf);
    NkUiTextBackend lazy_text;
    NkUiGlyph eager[16];
    NkUiGlyph glyphs[16];
    NkUiGlyphBitmap bitmap;
    NkUiTextSize eager_size;
    NkUiTextSize size;
    size_t latin_bytes;
    SDL_PathInfo japanese;
    int eager_count;
    int count;
    int i;
    int ok = 0;
    CHECK(lazy != NULL, "a second SDL3_ttf backend");
    if (nk_ui_ttf_add_font_deferred(lazy, 1, "no-such-font.ttf")) {
        printf("FAIL a deferred font that is not there fails at registration\n");
        goto done;
    }
    if (!nk_ui_ttf_add_font(lazy, 0, GUDEA_PATH) ||
        !nk_ui_ttf_add_font_deferred(lazy, 1, MPLUS_PATH) || !nk_ui_ttf_set_fallback(lazy, 0, 1) ||
        !nk_ui_ttf_add_font_deferred(lazy, 2, GOWUN_PATH) || !nk_ui_ttf_set_fallback(lazy, 0, 2)) {
        printf("FAIL registering the deferred fixture fonts: %s\n", nk_ui_ttf_last_error());
        goto done;
    }
    lazy_text = nk_ui_ttf_backend(lazy);
    latin_bytes = nk_ui_ttf_loaded_bytes(lazy);
    if (latin_bytes == 0u || latin_bytes >= nk_ui_ttf_loaded_bytes(g_ttf)) {
        printf("FAIL only the Latin face is read at registration (%zu bytes, %zu with both)\n",
               latin_bytes, nk_ui_ttf_loaded_bytes(g_ttf));
        goto done;
    }
    /* Latin text, control characters included, never reads the Japanese face. */
    size = lazy_text.measure(lazy_text.user, 0, 24, "Play\tagain\n", 11);
    count = lazy_text.shape(lazy_text.user, 0, 24, "Play again", 10, glyphs, 16);
    if (size.width <= 0.0f || count != 9 || nk_ui_ttf_loaded_bytes(lazy) != latin_bytes) {
        printf("FAIL Latin text left the Japanese face unread (width %.1f, %d glyphs, %zu bytes)\n",
               (double)size.width, count, nk_ui_ttf_loaded_bytes(lazy));
        goto done;
    }
    /* The first Japanese text measures as it would with the face read at start-up. */
    eager_size = eager_text.measure(eager_text.user, 0, 24, kJapaneseTitle, sizeof(kJapaneseTitle) - 1u);
    size = lazy_text.measure(lazy_text.user, 0, 24, kJapaneseTitle, sizeof(kJapaneseTitle) - 1u);
    if (size.width != eager_size.width || size.height != eager_size.height ||
        size.baseline != eager_size.baseline) {
        printf("FAIL the first Japanese measure matches the eager one (%.1f against %.1f)\n",
               (double)size.width, (double)eager_size.width);
        goto done;
    }
    if (!SDL_GetPathInfo(MPLUS_PATH, &japanese) ||
        nk_ui_ttf_loaded_bytes(lazy) != latin_bytes + (size_t)japanese.size) {
        printf("FAIL the Japanese face was read for the text that needed it (%zu bytes, %zu + %llu)\n",
               nk_ui_ttf_loaded_bytes(lazy), latin_bytes, (unsigned long long)japanese.size);
        goto done;
    }
    /* Same glyphs, depths, positions and bitmaps as the eager chain, mixed text included. */
    {
        static const char *const texts[] = {kJapaneseTitle, "A\xE6\x97\xA5\xE6\x9C\xAC V", "Play again"};
        size_t t;
        for (t = 0; t < sizeof(texts) / sizeof(texts[0]); ++t) {
            unsigned char first[4096];
            size_t first_bytes;
            eager_count = eager_text.shape(eager_text.user, 0, 24, texts[t], strlen(texts[t]), eager, 16);
            count = lazy_text.shape(lazy_text.user, 0, 24, texts[t], strlen(texts[t]), glyphs, 16);
            if (count != eager_count || count <= 0) {
                printf("FAIL text %zu shapes to %d glyphs, %d eagerly\n", t, count, eager_count);
                goto done;
            }
            for (i = 0; i < count; ++i) {
                if (glyphs[i].glyph != eager[i].glyph || glyphs[i].x != eager[i].x ||
                    glyphs[i].y != eager[i].y || glyphs[i].advance_x != eager[i].advance_x ||
                    glyphs[i].codepoint != eager[i].codepoint ||
                    glyphs[i].text_index != eager[i].text_index) {
                    printf("FAIL text %zu glyph %d differs from the eager chain\n", t, i);
                    goto done;
                }
                memset(&bitmap, 0, sizeof(bitmap));
                if (!eager_text.raster(eager_text.user, 0, 24, eager[i].glyph, &bitmap) ||
                    (size_t)bitmap.height * (size_t)bitmap.pitch > sizeof(first)) {
                    printf("FAIL rasterising text %zu glyph %d eagerly\n", t, i);
                    goto done;
                }
                first_bytes = (size_t)bitmap.height * (size_t)bitmap.pitch;
                memcpy(first, bitmap.pixels, first_bytes);
                {
                    NkUiGlyphBitmap eager_bitmap = bitmap;
                    memset(&bitmap, 0, sizeof(bitmap));
                    if (!lazy_text.raster(lazy_text.user, 0, 24, glyphs[i].glyph, &bitmap) ||
                        bitmap.width != eager_bitmap.width || bitmap.height != eager_bitmap.height ||
                        bitmap.pitch != eager_bitmap.pitch ||
                        memcmp(bitmap.pixels, first, first_bytes) != 0) {
                        printf("FAIL text %zu glyph %d rasterises unlike the eager chain\n", t, i);
                        goto done;
                    }
                }
            }
        }
    }
    /* All of that left the Korean face unread; the first Hangul reads it and draws from it.
       MUTANT: nk_ui_ttf_need_text reads every deferred fallback at once -- the Japanese text
       above already read the Korean face. */
    {
        static const char hangul[] = "\xEC\xA0\x80\xEC\x9E\xA5"; /* U+C800 U+C7A5 */
        SDL_PathInfo korean;
        const size_t before = nk_ui_ttf_loaded_bytes(lazy);
        count = lazy_text.shape(lazy_text.user, 0, 24, hangul, sizeof(hangul) - 1u, glyphs, 16);
        if (before != latin_bytes + (size_t)japanese.size || !SDL_GetPathInfo(GOWUN_PATH, &korean) ||
            nk_ui_ttf_loaded_bytes(lazy) != before + (size_t)korean.size || count != 2 ||
            (glyphs[0].glyph >> 24) != 2u || (glyphs[1].glyph >> 24) != 2u) {
            printf("FAIL the Korean face is read for the first Hangul alone (%zu bytes before, %zu "
                   "after, %d glyphs)\n", before, nk_ui_ttf_loaded_bytes(lazy), count);
            goto done;
        }
    }
    ok = 1;
done:
    if (!ok) ++g_failures;
    nk_ui_ttf_destroy(lazy);
    return ok;
}

/* ---- rendering ---- */

typedef struct {
    SDL_Surface *surface;
    SDL_Renderer *renderer;
} Target;

static bool target_open(Target *target, int w, int h) {
    memset(target, 0, sizeof(*target));
    target->surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
    if (target->surface == NULL) {
        return false;
    }
    target->renderer = SDL_CreateSoftwareRenderer(target->surface);
    if (target->renderer == NULL) {
        SDL_DestroySurface(target->surface);
        target->surface = NULL;
        return false;
    }
    return true;
}

static void target_close(Target *target) {
    if (target->renderer != NULL) {
        SDL_DestroyRenderer(target->renderer);
    }
    if (target->surface != NULL) {
        SDL_DestroySurface(target->surface);
    }
    memset(target, 0, sizeof(*target));
}

static void target_clear(Target *target, uint32_t rgba) {
    SDL_SetRenderDrawBlendMode(target->renderer, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(target->renderer, (Uint8)(rgba >> 24), (Uint8)(rgba >> 16),
                           (Uint8)(rgba >> 8), (Uint8)rgba);
    SDL_RenderClear(target->renderer);
}

/* Reads one pixel as 0xRRGGBBAA after flushing pending renderer work. */
static uint32_t target_pixel(Target *target, int x, int y) {
    const uint8_t *p;
    SDL_FlushRenderer(target->renderer);
    p = (const uint8_t *)target->surface->pixels + (size_t)y * (size_t)target->surface->pitch +
        (size_t)x * 4u;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static uint64_t target_hash(Target *target) {
    const uint8_t *p;
    uint64_t h = 1469598103934665603ull;
    size_t y;
    SDL_FlushRenderer(target->renderer);
    for (y = 0; y < (size_t)target->surface->h; ++y) {
        size_t x;
        p = (const uint8_t *)target->surface->pixels + y * (size_t)target->surface->pitch;
        for (x = 0; x < (size_t)target->surface->w * 4u; ++x) {
            h = (h ^ p[x]) * 1099511628211ull;
        }
    }
    return h;
}

static int color_close(uint32_t a, uint32_t b, int tolerance) {
    int shift;
    for (shift = 24; shift >= 8; shift -= 8) {
        int ca = (int)((a >> shift) & 0xFFu);
        int cb = (int)((b >> shift) & 0xFFu);
        if (ca - cb > tolerance || cb - ca > tolerance) {
            return 0;
        }
    }
    return 1;
}

static void save_snapshot(Target *target, const char *name) {
    char path[256];
    SDL_FlushRenderer(target->renderer);
    snprintf(path, sizeof(path), "%s/nk_ui_sdlr_%s.bmp", SR_SELFTEST_BUILD_ROOT, name);
    if (!SDL_SaveBMP(target->surface, path)) {
        printf("note: could not write %s: %s\n", path, SDL_GetError());
    }
}

/* Builds the synthetic screen: a panel with a title, a Japanese title, a card that
   stands in for the focus ring (3 px accent border; the real ring is lane C4's), a
   kerning sample and a primary button. */
static const NkUiDrawList *build_screen(NkUi *ui, int pixel_w, int pixel_h, int scale_pct) {
    NkUiViewport viewport;
    NkUiLayout root;
    NkUiLayout card;
    NkUiLayout row;
    NkUiStyle root_style;
    NkUiStyle card_style;
    const NkUiTheme *theme = nk_ui_theme_n1();
    memset(&viewport, 0, sizeof(viewport));
    viewport.pixel_w = pixel_w;
    viewport.pixel_h = pixel_h;
    viewport.display_scale = 1.0f;
    viewport.ui_scale_pct = scale_pct;
    viewport.text_size_pct = 100;
    nk_ui_set_viewport(ui, &viewport);
    memset(&root, 0, sizeof(root));
    root.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    root.height = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    root.direction = NK_UI_LAYOUT_COLUMN;
    root.gap = 10.0f;
    root.padding_left = root.padding_top = root.padding_right = root.padding_bottom = 16.0f;
    memset(&root_style, 0, sizeof(root_style));
    root_style.fill_rgba = theme->surface;
    memset(&card, 0, sizeof(card));
    card.width = (NkUiSizing){NK_UI_SIZE_FIXED, 200.0f, 0.0f, 0.0f};
    card.height = (NkUiSizing){NK_UI_SIZE_FIXED, 48.0f, 0.0f, 0.0f};
    card.direction = NK_UI_LAYOUT_ROW;
    card.padding_left = card.padding_top = card.padding_right = card.padding_bottom = 8.0f;
    memset(&card_style, 0, sizeof(card_style));
    card_style.fill_rgba = theme->surface_raised;
    card_style.border_rgba = theme->accent_dark;
    card_style.border_width = 3.0f;
    card_style.corner_radius = 6.0f;
    memset(&row, 0, sizeof(row));
    row.width = (NkUiSizing){NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    row.height = (NkUiSizing){NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    row.direction = NK_UI_LAYOUT_ROW;
    nk_ui_begin(ui, 37.0);
    if (!nk_ui_begin_container(ui, 1u, &root, &root_style)) {
        return NULL;
    }
    nk_ui_label(ui, 2u, "Nakagawa Recomp", 0, 28);
    nk_ui_label(ui, 3u, kJapaneseTitle, 0, 20);
    if (nk_ui_begin_container(ui, 4u, &card, &card_style)) {
        nk_ui_label(ui, 5u, "AVAT To", 0, 18);
        nk_ui_end_container(ui);
    }
    if (nk_ui_begin_container(ui, 6u, &row, NULL)) {
        (void)nk_ui_button(ui, 7u, "PLAY", NK_UI_BUTTON_PRIMARY);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return nk_ui_end(ui);
}

typedef struct {
    int min_x;
    int min_y;
    int max_x;
    int max_y;
    int pixels;
} Ink;

/* Pixels in `box` that differ from `background` by more than `threshold`. */
static Ink measure_ink(Target *target, const int box[4], uint32_t background, int threshold) {
    Ink ink = {INT_MAX, INT_MAX, -1, -1, 0};
    int x;
    int y;
    for (y = box[1]; y < box[3]; ++y) {
        for (x = box[0]; x < box[2]; ++x) {
            if (x < 0 || y < 0 || x >= target->surface->w || y >= target->surface->h) {
                continue;
            }
            if (!color_close(target_pixel(target, x, y), background, threshold)) {
                ++ink.pixels;
                if (x < ink.min_x) ink.min_x = x;
                if (y < ink.min_y) ink.min_y = y;
                if (x > ink.max_x) ink.max_x = x;
                if (y > ink.max_y) ink.max_y = y;
            }
        }
    }
    return ink;
}

typedef struct {
    int ink_height_of_title;   /* first (28 px) label's ink height, for scale checks */
} ScaleResult;

static int probe_frame(Target *target, const NkUiDrawList *list, uint32_t page, ScaleResult *result,
                       const char *label) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    uint32_t i;
    int texts = 0;
    int accent_strips = 0;
    for (i = 0; i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->accent_dark &&
            cmd->bounds[2] - cmd->bounds[0] != cmd->bounds[3] - cmd->bounds[1]) {
            /* The focus-style border is opaque accent along its straight strips
               (the square commands are its antialiased corner arcs). */
            int cx = (cmd->bounds[0] + cmd->bounds[2]) / 2;
            int cy = (cmd->bounds[1] + cmd->bounds[3]) / 2;
            CHECK(color_close(target_pixel(target, cx, cy), theme->accent_dark, 1),
                  "border strip centre is the accent colour");
            ++accent_strips;
        } else if (cmd->kind == NK_UI_DRAW_TEXT) {
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            int box[4];
            int slack;
            Ink inside;
            Ink around;
            uint32_t bg = page;
            CHECK(run != NULL && run->length > 0, "text command carries its run");
            slack = run->size_px / 6 > 3 ? run->size_px / 6 : 3;
            /* The background under a label: the panel, the card, or the button. */
            if (strncmp(run->text, "AVAT", 4) == 0) {
                bg = theme->surface_raised;
            } else if (strncmp(run->text, "PLAY", 4) == 0) {
                bg = theme->accent_dark;
            }
            box[0] = cmd->bounds[0];
            box[1] = cmd->bounds[1];
            box[2] = cmd->bounds[2];
            box[3] = cmd->bounds[3];
            inside = measure_ink(target, box, bg, 40);
            if (inside.pixels < (int)run->length * 3) {
                fprintf(stderr, "%s: '%.*s' has %d ink pixels in [%d,%d,%d,%d], fg %08x bg %08x\n",
                        label, (int)run->length, run->text, inside.pixels, box[0], box[1], box[2],
                        box[3], (unsigned)cmd->rgba_pm, (unsigned)bg);
            }
            CHECK(inside.pixels >= (int)run->length * 3, "text pixels exist inside the text rect");
            box[0] -= slack;
            box[1] -= slack;
            box[2] += slack;
            box[3] += slack;
            around = measure_ink(target, box, bg, 40);
            CHECK(around.min_x >= cmd->bounds[0] - 3 && around.max_x <= cmd->bounds[2] + 3,
                  "text ink stays within the rect horizontally");
            CHECK(around.min_y >= cmd->bounds[1] - slack && around.max_y <= cmd->bounds[3] + slack,
                  "text ink stays near the rect vertically");
            if (strncmp(run->text, "Nakagawa", 8) == 0) {
                result->ink_height_of_title = inside.max_y - inside.min_y + 1;
            }
            ++texts;
        }
    }
    CHECK(accent_strips >= 4, "the accent border draws as straight strips");
    CHECK(texts == 4, "four text commands in the screen");
    return 1;
}

static int test_snapshots_and_atlas(void) {
    static const struct {
        int pct;
        float density;
        const char *name;
    } scales[] = {{100, 1.0f, "1x"}, {125, 1.25f, "1_25x"}, {200, 2.0f, "2x"}};
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiConfig config;
    NkUi *ui;
    NkUiSdlrStats stats;
    int title_height[3] = {0, 0, 0};
    size_t s;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = nk_ui_create(&config);
    CHECK(ui != NULL, "create the ui with the SDL3_ttf backend");
    for (s = 0; s < 3u; ++s) {
        Target target;
        NkUiSdlr *backend;
        const NkUiDrawList *list;
        ScaleResult result = {0};
        uint64_t first_hash;
        uint32_t uploads;
        int w = (int)floorf(360.0f * scales[s].density + 0.5f);
        int h = (int)floorf(220.0f * scales[s].density + 0.5f);
        CHECK(target_open(&target, w, h), "open a software render target");
        backend = nk_ui_sdlr_create(target.renderer, &text);
        CHECK(backend != NULL, "create the SDL renderer backend");
        nk_ui_sdlr_set_scale(backend, scales[s].density);
        list = build_screen(ui, w, h, scales[s].pct);
        CHECK(list != NULL, "build the synthetic screen");
        target_clear(&target, nk_ui_theme_n1()->surface);
        CHECK(nk_ui_sdlr_render(backend, list), "render the list");
        CHECK(probe_frame(&target, list, nk_ui_theme_n1()->surface, &result, scales[s].name),
              "probes pass");
        title_height[s] = result.ink_height_of_title;
        save_snapshot(&target, scales[s].name);
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.atlas_pages == 1u && stats.atlas_glyphs > 10u && stats.atlas_uploads > 10u,
              "the first frame fills one atlas page");
        CHECK(stats.text_runs_drawn == 4u && stats.glyphs_drawn > 10u, "all text runs were drawn");
        first_hash = target_hash(&target);
        uploads = stats.atlas_uploads;
        /* Same list, same scale: pure cache hits and identical pixels. */
        target_clear(&target, nk_ui_theme_n1()->surface);
        CHECK(nk_ui_sdlr_render(backend, list), "render the list again");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.atlas_uploads == uploads && stats.atlas_rebuilds == 0u,
              "a second frame uploads nothing and rebuilds nothing");
        CHECK(target_hash(&target) == first_hash, "rendering is deterministic");
        nk_ui_sdlr_destroy(backend);
        target_close(&target);
    }
    CHECK(title_height[0] > 10, "the 1x title has visible ink");
    CHECK(title_height[1] >= title_height[0] && title_height[2] > title_height[1],
          "ink height grows with the scale");
    CHECK(title_height[2] >= title_height[0] * 2 - 4 && title_height[2] <= title_height[0] * 2 + 6,
          "2x ink is about twice the 1x height");
    nk_ui_destroy(ui);
    return 1;
}

static int test_atlas_rebuild_on_scale_change(void) {
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiConfig config;
    NkUi *ui;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    const NkUiDrawList *list;
    uint32_t glyphs_at_1x;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = nk_ui_create(&config);
    CHECK(ui != NULL, "create the ui");
    CHECK(target_open(&target, 720, 440), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    nk_ui_sdlr_set_scale(backend, 1.0f);
    list = build_screen(ui, 360, 220, 100);
    CHECK(list != NULL && nk_ui_sdlr_render(backend, list), "render at 1x");
    nk_ui_sdlr_get_stats(backend, &stats);
    glyphs_at_1x = stats.atlas_glyphs;
    CHECK(stats.atlas_pages == 1u && glyphs_at_1x > 10u && stats.atlas_rebuilds == 0u,
          "1x populates one page without a rebuild");
    nk_ui_sdlr_set_scale(backend, 1.0f);
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 1u && stats.atlas_rebuilds == 0u,
          "an unchanged scale keeps the atlas");
    nk_ui_sdlr_set_scale(backend, 2.0f);
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 0u && stats.atlas_glyphs == 0u && stats.atlas_rebuilds == 1u,
          "a scale change drops every page");
    list = build_screen(ui, 720, 440, 200);
    target_clear(&target, nk_ui_theme_n1()->surface);
    CHECK(list != NULL && nk_ui_sdlr_render(backend, list), "render at 2x");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 1u && stats.atlas_glyphs > 10u,
          "the atlas is rebuilt lazily at the new size");
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    nk_ui_destroy(ui);
    return 1;
}

/* SDL_EVENT_RENDER_DEVICE_RESET loses every texture the renderer made (a D3D device
   removed by a driver reset or update): nk_ui_sdlr_reset drops the atlas pages and
   glyph entries, the cached image textures and the waves texture, so the next render
   uploads each of them again instead of drawing from a lost texture. */
static int test_device_reset_recreates_textures(void) {
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiConfig config;
    NkUi *ui;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats before;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiWavesCommand waves;
    NkUiWavePalette palette;
    NkUiImage image;
    uint8_t pixels[4u * 4u * 4u];
    const NkUiDrawList *list;
    memset(&config, 0, sizeof(config));
    memset(&buffer, 0, sizeof(buffer));
    memset(pixels, 0xFF, sizeof(pixels));
    image.width = 4u;
    image.height = 4u;
    image.rgba_pm = pixels;
    image.serial = 0x5EED0101ull;
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &text;
    ui = nk_ui_create(&config);
    CHECK(ui != NULL, "create the ui");
    CHECK(target_open(&target, 360, 220), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    nk_ui_sdlr_set_scale(backend, 1.0f);
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 64.0f, 64.0f, &palette, &waves);
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves,
                                (NkUiPixelRect){0, 100, 64, 164}, 1u), "waves command");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){300, 0, 316, 16}, 0xFFFFFFFFu, 2u),
          "image command");
    /* Two frames: the second draws everything from the textures the first made. */
    for (int frame = 0; frame < 2; ++frame) {
        list = build_screen(ui, 360, 220, 100);
        CHECK(list != NULL && nk_ui_sdlr_render(backend, list), "render the text frame");
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the waves and image frame");
    }
    nk_ui_sdlr_get_stats(backend, &before);
    CHECK(before.atlas_pages == 1u && before.atlas_glyphs > 10u && before.atlas_uploads > 10u &&
          before.image_uploads == 1u && before.waves_rendered == 1u && before.device_resets == 0u,
          "a repeated frame reuses its glyph, image and waves textures");

    nk_ui_sdlr_reset(backend);
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 0u && stats.atlas_glyphs == 0u && stats.device_resets == 1u &&
          stats.atlas_rebuilds == before.atlas_rebuilds,
          "a reset drops the atlas, and it is not counted as a scale rebuild");

    list = build_screen(ui, 360, 220, 100);
    target_clear(&target, 0x000000FFu);
    CHECK(list != NULL && nk_ui_sdlr_render(backend, list), "render the text frame after the reset");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the waves and image after the reset");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 1u && stats.atlas_glyphs == before.atlas_glyphs &&
          stats.atlas_uploads > before.atlas_uploads,
          "every glyph is uploaded into a new page");
    CHECK(stats.image_uploads == before.image_uploads + 1u, "the image is uploaded again");
    CHECK(stats.waves_rendered == before.waves_rendered + 1u,
          "the unchanged waves frame is rendered into a new texture");
    CHECK(target_pixel(&target, 308, 8) == 0xFFFFFFFFu, "the image draws from its new texture");
    nk_ui_sdlr_reset(NULL);   /* a NULL backend is ignored */
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    nk_ui_destroy(ui);
    return 1;
}

static int test_atlas_page_overflow(void) {
    /* A glyph the size of a quarter page, in many distinct pixel sizes, forces the
       atlas past its page limit; the backend must rebuild instead of failing. */
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiPixelRect bounds = {0, 0, 800, 480};
    int px;
    int runs = 0;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 800, 480), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    for (px = 300; px < 420; px += 3) {
        CHECK(nk_ui_draw_add_text(&buffer, bounds,
                                  "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E", 9, 0, px,
                                  0xFFFFFFFFu, 1u), "queue a large text run");
        ++runs;
    }
    target_clear(&target, 0x000000FFu);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render past the page limit");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_rebuilds >= 1u, "the atlas rebuilt when it ran out of pages");
    CHECK(stats.atlas_pages <= 8u && stats.text_runs_drawn == (uint32_t)runs,
          "every run was still drawn");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_scissor_and_custom(void) {
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiWavesCommand waves;
    NkUiWavePalette palette;
    const uint32_t red = 0xFF0000FFu;
    const uint32_t blue = 0x0000FFFFu;
    const uint32_t black = 0x000000FFu;
    memset(&buffer, 0, sizeof(buffer));
    memset(&waves, 0, sizeof(waves));
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 32.0f, 32.0f, &palette, &waves);
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create a backend with no text backend");
    CHECK(nk_ui_draw_add_scissor(&buffer, true, (NkUiPixelRect){10, 10, 30, 30}, 1u), "scissor on");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){0.0f, 0.0f, 64.0f, 64.0f}, 1.0f, 0.0f, red, 2u),
          "clipped red rect");
    CHECK(nk_ui_draw_add_scissor(&buffer, false, (NkUiPixelRect){10, 10, 30, 30}, 1u), "scissor off");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){40.0f, 40.0f, 10.0f, 10.0f}, 1.0f, 0.0f, blue, 3u),
          "unclipped blue rect");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 20, 20}, "A", 1, 0, 16, 0xFFFFFFFFu, 4u),
          "text with a backend that cannot draw it");
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves, (NkUiPixelRect){48, 0, 64, 16}, 5u),
          "waves custom command");
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_NONE + 7u, &waves, (NkUiPixelRect){0, 0, 4, 4}, 6u),
          "unknown custom command");
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the scissor list");
    CHECK(target_pixel(&target, 20, 20) == red, "inside the scissor is drawn");
    CHECK(target_pixel(&target, 5, 5) == black, "outside the scissor is clipped");
    CHECK(target_pixel(&target, 30, 20) == black && target_pixel(&target, 20, 30) == black,
          "the scissor's far edges are exclusive");
    CHECK(target_pixel(&target, 45, 45) == blue, "drawing after the scissor ends is unclipped");
    CHECK(target_pixel(&target, 2, 2) == black, "no text without a text backend");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.custom_skipped == 1u, "an unknown custom command is skipped and counted");
    CHECK(stats.waves_drawn == 1u && stats.waves_rendered == 1u,
          "the waves command is drawn through the CPU reference");
    CHECK(!SDL_RenderClipEnabled(target.renderer), "the renderer's clip state is restored");
    CHECK(!nk_ui_sdlr_render(backend, NULL) && !nk_ui_sdlr_render(NULL, &buffer.list),
          "NULL arguments are refused");
    nk_ui_draw_buffer_destroy(&buffer);
    /* As deep as a draw list may nest its scissors: every one applies (the stack
       held one fewer, so the deepest list failed to draw). */
    memset(&buffer, 0, sizeof(buffer));
    for (int depth = 0; depth < (int)NK_UI_DRAW_CLIP_DEPTH; ++depth) {
        CHECK(nk_ui_draw_add_scissor(&buffer, true, (NkUiPixelRect){depth, 0, 64, 64}, 7u),
              "nest a scissor");
    }
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){0.0f, 0.0f, 64.0f, 64.0f}, 1.0f, 0.0f, red, 8u),
          "a rect inside every scissor");
    for (int depth = 0; depth < (int)NK_UI_DRAW_CLIP_DEPTH; ++depth) {
        CHECK(nk_ui_draw_add_scissor(&buffer, false, (NkUiPixelRect){0, 0, 64, 64}, 7u),
              "close a scissor");
    }
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render scissors nested as deep as allowed");
    CHECK(target_pixel(&target, (int)NK_UI_DRAW_CLIP_DEPTH - 2, 20) == black &&
              target_pixel(&target, (int)NK_UI_DRAW_CLIP_DEPTH, 20) == red,
          "the deepest scissor clips");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_rounded_corner_fringe(void) {
    Target target;
    NkUiSdlr *backend;
    NkUiDrawBuffer buffer;
    uint32_t corner;
    uint32_t center;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){8.0f, 8.0f, 48.0f, 48.0f}, 1.0f, 12.0f,
                              0xFFFFFFFFu, 1u), "rounded white rect");
    target_clear(&target, 0x000000FFu);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the rounded rect");
    center = target_pixel(&target, 32, 32);
    corner = target_pixel(&target, 8, 8);
    CHECK(center == 0xFFFFFFFFu, "the middle is solid");
    CHECK(corner == 0x000000FFu, "the cut corner stays background");
    /* The fringe fades from white to black without a colour halo. (11.5, 11.5) is
       12.02 px from the corner's centre (20, 20): inside the fringe band from 11.5
       to 12.5 px, so the pixel is a grey strictly between background and white. */
    {
        uint32_t edge = target_pixel(&target, 11, 11);
        int r = (int)(edge >> 24);
        CHECK(r > 0 && r < 255, "the curve is antialiased");
        CHECK(((edge >> 16) & 0xFFu) == (uint32_t)r && ((edge >> 8) & 0xFFu) == (uint32_t)r,
              "fringe pixels stay neutral grey: premultiplied blending, no colour halo");
    }
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_rounded_border_and_waves(void) {
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiWavesCommand waves;
    NkUiWavePalette palette;
    const float radii[4] = {12.0f, 12.0f, 12.0f, 12.0f};
    uint32_t brightest = 0u;
    int y;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    /* A rounded 3 px border: straight runs between the corners, a quarter ring
       at each corner, and the inside left alone. */
    CHECK(nk_ui_draw_add_border_corners(&buffer, (NkUiRect){8.0f, 8.0f, 48.0f, 48.0f}, 1.0f,
                                        3.0f, radii, 0xFFFFFFFFu, 1u),
          "rounded white border");
    target_clear(&target, 0x000000FFu);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the rounded border");
    CHECK(target_pixel(&target, 32, 9) == 0xFFFFFFFFu, "the top run is solid");
    CHECK(target_pixel(&target, 9, 32) == 0xFFFFFFFFu, "the left run is solid");
    CHECK(target_pixel(&target, 32, 32) == 0x000000FFu, "the inside stays clear");
    CHECK(target_pixel(&target, 8, 8) == 0x000000FFu, "the cut corner stays background");
    CHECK(target_pixel(&target, 12, 12) != 0x000000FFu, "the corner ring is drawn");
    nk_ui_draw_buffer_reset(&buffer);

    /* The waves: drawn through the CPU reference, brightest in the lower part,
       capped, and not re-rendered for an unchanged command. */
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 64.0f, 64.0f, &palette, &waves);
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves,
                                (NkUiPixelRect){0, 0, 64, 64}, 2u), "waves command");
    target_clear(&target, 0x000000FFu);
    uint64_t wave_ns = 0;
    CHECK(nk_ui_sdlr_render_timed(backend, &buffer.list, &wave_ns), "render the waves");
    uint64_t first_ns = wave_ns;
    CHECK(nk_ui_sdlr_render_timed(backend, &buffer.list, &wave_ns), "render the same waves again");
    CHECK(first_ns > 0 && wave_ns == first_ns, "only a fresh wave picture takes CPU time");
    for (y = 0; y < 64; ++y) {
        uint32_t pixel = target_pixel(&target, 32, y);
        if ((pixel >> 16 & 0xFFu) > (brightest >> 16 & 0xFFu)) brightest = pixel;
    }
    CHECK(((brightest >> 16) & 0xFFu) > 0u, "the waves add light over the background");
    CHECK(((brightest >> 16) & 0xFFu) < 0x60u, "the waves stay dim (alpha cap)");
    CHECK(target_pixel(&target, 32, 1) == 0x000000FFu, "the top of the window stays clear");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.waves_drawn == 2u && stats.waves_rendered == 1u,
          "an unchanged waves command reuses its texture");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* An image command: the texture is uploaded once and reused, the tint
   multiplies the texels, a scissor crops it, and a stale serial uploads again. */
static int test_image_commands(void) {
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiImage image;
    uint8_t pixels[4u * 4u * 4u];
    const uint32_t black = 0x000000FFu;
    size_t i;
    memset(&buffer, 0, sizeof(buffer));
    /* A 4 x 4 opaque white image, premultiplied, so the tint is the colour. */
    for (i = 0; i < sizeof(pixels); ++i) {
        pixels[i] = 0xFFu;
    }
    image.width = 4u;
    image.height = 4u;
    image.rgba_pm = pixels;
    image.serial = 0x5EED0001ull;
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create a backend");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){0, 0, 16, 16}, 0xFFFFFFFFu, 1u),
          "untinted image");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){20, 0, 36, 16}, 0x00FF00FFu, 2u),
          "green-tinted image");
    CHECK(nk_ui_draw_add_scissor(&buffer, true, (NkUiPixelRect){40, 0, 48, 8}, 3u), "scissor on");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){40, 0, 56, 16}, 0xFFFFFFFFu, 4u),
          "cropped image");
    CHECK(nk_ui_draw_add_scissor(&buffer, false, (NkUiPixelRect){40, 0, 48, 8}, 3u), "scissor off");
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the image list");
    CHECK(target_pixel(&target, 8, 8) == 0xFFFFFFFFu, "the image is drawn as it is");
    CHECK(target_pixel(&target, 28, 8) == 0x00FF00FFu, "the tint multiplies the texels");
    CHECK(target_pixel(&target, 44, 4) == 0xFFFFFFFFu && target_pixel(&target, 44, 12) == black &&
          target_pixel(&target, 52, 4) == black, "the scissor crops the image");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.images_drawn == 3u && stats.image_uploads == 1u && stats.images_failed == 0u,
          "one upload serves every draw of the same image");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render again");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.images_drawn == 6u && stats.image_uploads == 1u, "the texture is cached across renders");
    image.serial = 0x5EED0002ull;
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render with a new serial");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.image_uploads == 2u, "a new serial is a new texture");
    nk_ui_draw_buffer_destroy(&buffer);
    {
        /* A 64 x 64 image drawn at 24 px is uploaded once as an area-averaged
           24 px copy; at 48 px it gets its own copy. */
        static uint8_t big[64u * 64u * 4u];
        NkUiImage glyph;
        memset(big, 0xFF, sizeof(big));
        glyph.width = 64u;
        glyph.height = 64u;
        glyph.rgba_pm = big;
        glyph.serial = 0x5EED0003ull;
        memset(&buffer, 0, sizeof(buffer));
        CHECK(nk_ui_draw_add_image(&buffer, &glyph, (NkUiPixelRect){0, 20, 24, 44}, 0xFFFFFFFFu, 5u) &&
              nk_ui_draw_add_image(&buffer, &glyph, (NkUiPixelRect){30, 20, 54, 44}, 0xFFFFFFFFu, 6u),
              "two shrunk draws");
        target_clear(&target, black);
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the shrunk glyphs");
        CHECK(target_pixel(&target, 12, 32) == 0xFFFFFFFFu, "the shrunk copy is drawn");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.image_uploads == 3u, "one shrunk copy serves both 24 px draws");
        nk_ui_draw_buffer_destroy(&buffer);
        memset(&buffer, 0, sizeof(buffer));
        CHECK(nk_ui_draw_add_image(&buffer, &glyph, (NkUiPixelRect){0, 0, 48, 48}, 0xFFFFFFFFu, 7u),
              "a 48 px draw");
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render at 48 px");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.image_uploads == 4u, "another size is another copy");
        nk_ui_draw_buffer_destroy(&buffer);
    }
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* SDL's allocator, wrapped so a test can make every allocation of a page's size
   fail (a texture SDL cannot create) and then let them through again. Each call
   goes to SDL's own functions, so memory allocated before the wrap frees alike.

   The wrap also refuses, always, any one allocation past OVERSIZE_ALLOCATION and
   counts it, and main fails the test that asked by name. Nothing these tests draw
   needs that much; a request past it is a draw handed to SDL bigger than its
   target, like the 500,000,000 px box that asked SDL's software renderer for
   128 GB (#3538). Refusing it here keeps such a request from ever reaching a host
   whose kernel would commit it, where it was killed instead (exit 137). */
static int test_translucent_boxes_keep_their_colour(void) {
    /* A translucent rectangle, border and rounded rectangle have the colour asked for, whatever
       is drawn before them. SDL's software renderer multiplied a box's colour by its alpha once
       more, or not, by where its vertices stood in the list, and then that of every shape after
       it in the same call (#5474). */
    Target target;
    NkUiSdlr *backend;
    int before;
    CHECK(target_open(&target, 64, 32), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    for (before = 0; before < 8; ++before) {
        NkUiDrawBuffer buffer;
        int i;
        memset(&buffer, 0, sizeof(buffer));
        for (i = 0; i < before; ++i) {
            CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){40.0f, 4.0f, 20.0f, 20.0f}, 1.0f,
                                      i % 2 ? 5.0f : 0.0f, 0x204060FFu, 1u), "something else");
        }
        CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){4.0f, 4.0f, 10.0f, 10.0f}, 1.0f, 0.0f,
                                  0xC0804080u, 2u) &&
                  nk_ui_draw_add_border(&buffer, (NkUiRect){20.0f, 4.0f, 12.0f, 12.0f}, 1.0f, 3.0f,
                                        0xC0804080u, 3u) &&
                  nk_ui_draw_add_rect(&buffer, (NkUiRect){4.0f, 18.0f, 30.0f, 12.0f}, 1.0f, 4.0f,
                                      0xC0804080u, 4u), "a translucent box, border and pill");
        target_clear(&target, 0x000000FFu);
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the list");
        CHECK(color_close(target_pixel(&target, 8, 8), 0x604020FFu, 1) &&
                  color_close(target_pixel(&target, 21, 10), 0x604020FFu, 1) &&
                  color_close(target_pixel(&target, 18, 24), 0x604020FFu, 1),
              "a translucent shape has its own colour");
        nk_ui_draw_buffer_destroy(&buffer);
    }
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_soft_edges_keep_their_colour(void) {
    /* One colour on an empty target: a soft edge is that colour times its own alpha, whatever the
       radius, width and scale. In the corners of thin borders SDL's software renderer found
       boxes, and drew the edges after one with their alpha applied twice, and with gaps. */
    static const float densities[] = {1.0f, 1.5f, 2.0f, 2.625f};
    Target target;
    NkUiSdlr *backend;
    size_t d;
    int radius;
    int width;
    CHECK(target_open(&target, 200, 96), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    for (d = 0; d < sizeof(densities) / sizeof(densities[0]); ++d) {
        for (radius = 1; radius <= 14; ++radius) {
            for (width = 0; width <= 4; ++width) {   /* 0: a filled rectangle */
                const float corners[4] = {(float)radius, (float)radius, (float)radius, (float)radius};
                const NkUiRect rect = {3.0f, 3.0f, 60.0f, 30.0f};
                NkUiDrawBuffer buffer;
                bool added;
                int x;
                int y;
                memset(&buffer, 0, sizeof(buffer));
                added = width == 0 ? nk_ui_draw_add_rect(&buffer, rect, densities[d], (float)radius,
                                                         0xFFFFFFFFu, 1u)
                                   : nk_ui_draw_add_border_corners(&buffer, rect, densities[d],
                                                                   (float)width, corners,
                                                                   0xFFFFFFFFu, 1u);
                CHECK(added, "queue a rounded shape");
                target_clear(&target, 0u);
                CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render it");
                for (y = 0; y < target.surface->h; ++y) {
                    for (x = 0; x < target.surface->w; ++x) {
                        const uint32_t p = target_pixel(&target, x, y);
                        const int alpha = (int)(p & 0xFFu);
                        const int shade = (int)(p >> 24);
                        if (shade - alpha > 3 || alpha - shade > 3) {
                            printf("FAIL scale %.3f radius %d width %d: pixel %d,%d is %08x\n",
                                   (double)densities[d], radius, width, x, y, p);
                            ++g_failures;
                            return 0;
                        }
                    }
                }
                nk_ui_draw_buffer_destroy(&buffer);
            }
        }
    }
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* ---- a kept target (#5041) ---- */

typedef struct {
    NkUiDrawBuffer buffer;
    NkUiWavesCommand waves;
    NkUiImage image;
    uint8_t pixels[6u * 6u * 4u];
    uint32_t random;
} ChangeScene;

static int scene_pick(ChangeScene *scene, int count) {
    scene->random = scene->random * 1664525u + 1013904223u;
    return (int)((scene->random >> 16) % (uint32_t)count);
}

/* One page of about 40 commands, of every kind a page has. Each slot keeps its command
   between steps unless this step picks it to move, recolour or leave out. */
static bool scene_build(ChangeScene *scene, uint8_t state[40]) {
    static const char *const words[] = {"Resume", "Settings", "Controls", "Quit to Library"};
    bool ok = true;
    int i;
    nk_ui_draw_buffer_reset(&scene->buffer);
    for (i = 0; i < 40 && ok; ++i) {
        const int v = state[i];
        const int x = 8 + (i % 5) * 60 + v % 7;
        const int y = 6 + (i / 5) * 27 + v % 5;
        const NkUiRect rect = {(float)x + 0.25f * (float)(v % 4), (float)y, 52.0f, 21.0f};
        const NkUiPixelRect box = {x, y, x + 52, y + 21};
        const uint32_t rgba = 0x3060C000u + ((uint32_t)v * 0x050301u << 8) + (v % 3 ? 0xFFu : 0x70u);
        if (v % 11 == 10) continue;
        switch (i % 8) {
        case 0:
            ok = nk_ui_draw_add_rect(&scene->buffer, rect, 1.0f, 6.0f, rgba, 1u);
            break;
        case 1:
            ok = nk_ui_draw_add_border(&scene->buffer, rect, 1.25f, 2.0f, rgba, 2u);
            break;
        case 2:
        case 5:
            ok = nk_ui_draw_add_text(&scene->buffer, box, words[v % 4], strlen(words[v % 4]), 0,
                                     16, rgba | 0xFFu, 3u);
            break;
        case 3:
            scene->image.serial = 0x5EED5041ull;
            ok = nk_ui_draw_add_image(&scene->buffer, &scene->image,
                                      (NkUiPixelRect){x, y, x + 41, y + 17}, 0xFFFFFFFFu, 4u);
            break;
        case 4:
            ok = nk_ui_draw_add_custom(&scene->buffer, NK_UI_CUSTOM_WAVES, &scene->waves, box, 5u);
            break;
        case 6:
            ok = nk_ui_draw_add_scissor(&scene->buffer, true, box, 6u) &&
                 nk_ui_draw_add_rect(&scene->buffer, (NkUiRect){0.0f, 0.0f, 320.0f, 240.0f}, 1.0f,
                                     0.0f, rgba, 7u) &&
                 nk_ui_draw_add_text(&scene->buffer, (NkUiPixelRect){x + 20, y, x + 90, y + 40},
                                     "Clipped", 7u, 0, 18, 0xFFFFFFFFu, 8u) &&
                 nk_ui_draw_add_scissor(&scene->buffer, false, box, 6u);
            break;
        default:
            ok = nk_ui_draw_add_rect(&scene->buffer,
                                     (NkUiRect){(float)x, (float)y - 12.0f, 80.0f, 40.0f}, 1.0f,
                                     10.0f, rgba, 9u);
            break;
        }
    }
    return ok;
}

static int test_changes_leave_the_pixels_of_a_whole_draw(void) {
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    NkUiWavePalette palette;
    ChangeScene scene;
    Target kept, whole;
    NkUiSdlr *kept_backend, *whole_backend;
    NkUiSdlrStats stats;
    uint8_t state[40];
    uint64_t drawn = 0u;
    int step;
    memset(&scene, 0, sizeof(scene));
    memset(state, 0, sizeof(state));
    scene.random = 5041u;
    for (step = 0; step < (int)sizeof(scene.pixels); ++step) {
        scene.pixels[step] = (uint8_t)(step % 4 == 3 ? 255 : (step * 37) % 256);
    }
    scene.image.width = 6u;
    scene.image.height = 6u;
    scene.image.rgba_pm = scene.pixels;
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 52.0f, 21.0f, &palette, &scene.waves);
    CHECK(target_open(&kept, 320, 240) && target_open(&whole, 320, 240), "open the targets");
    kept_backend = nk_ui_sdlr_create(kept.renderer, &text);
    whole_backend = nk_ui_sdlr_create(whole.renderer, &text);
    CHECK(kept_backend != NULL && whole_backend != NULL, "create the backends");
    /* What was on the target before the first call is not the backend's: it goes. */
    target_clear(&kept, 0xFF00FFFFu);
    for (step = 0; step < 400; ++step) {
        const int changed = step == 0 ? 0 : 1 + scene_pick(&scene, step % 50 == 49 ? 40 : 3);
        int i;
        for (i = 0; i < changed; ++i) state[scene_pick(&scene, 40)] = (uint8_t)scene_pick(&scene, 250);
        CHECK(scene_build(&scene, state), "build the page");
        CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw the changes");
        target_clear(&whole, 0u);
        CHECK(nk_ui_sdlr_render(whole_backend, &scene.buffer.list), "draw the whole page");
        if (target_hash(&kept) != target_hash(&whole)) {
            printf("FAIL step %d: the changes leave other pixels than a whole draw\n", step);
            save_snapshot(&kept, "changes");
            save_snapshot(&whole, "whole");
            ++g_failures;
            return 0;
        }
        nk_ui_sdlr_get_stats(kept_backend, &stats);
        if (step == 0) CHECK(stats.changes_px == 320u * 240u, "the first call draws everything");
        if (step > 0) drawn += stats.changes_px;
    }
    printf("note: %d changed pages drew %.1f %% of their pixels\n", step - 1,
           100.0 * (double)drawn / ((double)(step - 1) * 320.0 * 240.0));
    CHECK(drawn < (uint64_t)(step - 1) * 320u * 240u / 3u, "a small change draws a small part");
    CHECK(!SDL_RenderClipEnabled(kept.renderer), "the renderer's clip state is restored");

    CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw the same page");
    nk_ui_sdlr_get_stats(kept_backend, &stats);
    CHECK(stats.changes_px == 0u, "the same page draws nothing");
    nk_ui_sdlr_reset(kept_backend);
    CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw after a reset");
    nk_ui_sdlr_get_stats(kept_backend, &stats);
    CHECK(stats.changes_px == 320u * 240u, "a reset draws everything again");
    nk_ui_sdlr_set_scale(kept_backend, 2.0f);
    CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw at a new scale");
    nk_ui_sdlr_get_stats(kept_backend, &stats);
    CHECK(stats.changes_px == 320u * 240u, "a new scale draws everything again");
    /* A list that cannot be drawn leaves the target unknown, so the next one draws it all. */
    CHECK(!nk_ui_sdlr_render_changes(kept_backend, NULL), "no list is refused");
    CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw after a failure");
    nk_ui_sdlr_get_stats(kept_backend, &stats);
    CHECK(stats.changes_px == 320u * 240u, "a failure draws everything again");
    /* An empty page clears what the last one showed. */
    nk_ui_draw_buffer_reset(&scene.buffer);
    CHECK(nk_ui_sdlr_render_changes(kept_backend, &scene.buffer.list), "draw an empty page");
    target_clear(&whole, 0u);
    CHECK(target_hash(&kept) == target_hash(&whole), "an empty page leaves nothing");
    nk_ui_draw_buffer_destroy(&scene.buffer);
    nk_ui_sdlr_destroy(kept_backend);
    nk_ui_sdlr_destroy(whole_backend);
    target_close(&kept);
    target_close(&whole);
    return 1;
}

/* Draws `first` and then `second` on a kept target, and `second` alone on another: the second
   call must leave the pixels of the whole draw. */
static bool second_page_matches(const NkUiDrawList *first, const NkUiDrawList *second) {
    Target kept, whole;
    NkUiSdlr *kept_backend, *whole_backend;
    bool same = false;
    if (target_open(&kept, 200, 200) && target_open(&whole, 200, 200)) {
        kept_backend = nk_ui_sdlr_create(kept.renderer, NULL);
        whole_backend = nk_ui_sdlr_create(whole.renderer, NULL);
        target_clear(&whole, 0u);
        same = nk_ui_sdlr_render_changes(kept_backend, first) &&
               nk_ui_sdlr_render_changes(kept_backend, second) &&
               nk_ui_sdlr_render(whole_backend, second) && target_hash(&kept) == target_hash(&whole);
        nk_ui_sdlr_destroy(kept_backend);
        nk_ui_sdlr_destroy(whole_backend);
        target_close(&kept);
        target_close(&whole);
    }
    return same;
}

/* Pages of the same boxes in which one thing alone differs. */
enum { SAME_RADIUS, SAME_BORDER, SAME_SCISSOR, SAME_SOFT_EDGE, SAME_SOFT_BORDER, SAME_IMAGE_GAP, SAME_KINDS };

static bool same_box_page(NkUiDrawBuffer *buffer, int kind, bool second, const NkUiImage *image) {
    const NkUiRect rect = {20.0f, 20.0f, 120.0f, 90.0f};
    const NkUiPixelRect tall = {0, 60, 200, 150};
    const NkUiPixelRect scissor = {30, 30, second ? 80 : 130, 100};
    const NkUiPixelRect flush = {second ? 10 : 20, 10, 190, 190};
    const float corners[4] = {10.0f, 10.0f, 10.0f, 10.0f};
    memset(buffer, 0, sizeof(*buffer));
    switch (kind) {
    case SAME_RADIUS:
        return nk_ui_draw_add_rect(buffer, rect, 1.0f, second ? 24.0f : 6.0f, 0x6B9FF0FFu, 1u);
    case SAME_BORDER:   /* only the corners change with the width, inside boxes of their own */
        return nk_ui_draw_add_border_corners(buffer, rect, 1.0f, second ? 5.0f : 2.0f, corners,
                                             0x6B9FF0FFu, 1u);
    case SAME_SCISSOR:
        return nk_ui_draw_add_scissor(buffer, true, scissor, 1u) &&
               nk_ui_draw_add_rect(buffer, rect, 1.0f, 0.0f, 0x6B9FF0FFu, 2u) &&
               nk_ui_draw_add_scissor(buffer, false, scissor, 1u);
    case SAME_SOFT_EDGE:   /* the scissor lies along the shape's left side, then lets its soft edge show */
    case SAME_SOFT_BORDER:
        return nk_ui_draw_add_scissor(buffer, true, flush, 1u) &&
               (kind == SAME_SOFT_EDGE
                    ? nk_ui_draw_add_rect(buffer, rect, 1.0f, 6.0f, 0x6B9FF0FFu, 2u)
                    : nk_ui_draw_add_border_corners(buffer, rect, 1.0f, 2.0f, corners, 0x6B9FF0FFu, 2u)) &&
               nk_ui_draw_add_scissor(buffer, false, flush, 1u);
    default:
        /* The image lies above its scissor, so its clip ends before it starts (y 60 to 50), and
           the rectangle that changes spans the gap. */
        return nk_ui_draw_add_rect(buffer, (NkUiRect){20.0f, 10.0f, 60.0f, 180.0f}, 1.0f, 0.0f,
                                   second ? 0xC08040FFu : 0x4080C0FFu, 1u) &&
               nk_ui_draw_add_scissor(buffer, true, tall, 2u) &&
               nk_ui_draw_add_image(buffer, image, (NkUiPixelRect){10, 20, 120, 50}, 0xFFFFFFFFu, 3u) &&
               nk_ui_draw_add_scissor(buffer, false, tall, 2u);
    }
}

static int test_one_change_in_the_same_box_is_drawn(void) {
    uint8_t pixels[4u * 4u * 4u];
    NkUiImage image;
    int kind;
    memset(pixels, 0xFF, sizeof(pixels));
    memset(&image, 0, sizeof(image));
    image.width = image.height = 4u;
    image.rgba_pm = pixels;
    image.serial = 0x5EED5496ull;
    for (kind = 0; kind < SAME_KINDS; ++kind) {
        NkUiDrawBuffer first, second;
        bool same;
        CHECK(same_box_page(&first, kind, false, &image) &&
                  same_box_page(&second, kind, true, &image), "build the pages");
        same = second_page_matches(&first.list, &second.list) &&
               second_page_matches(&second.list, &first.list);
        if (kind == SAME_SCISSOR) {   /* the box tells here too, so the digest is asked itself */
            same = same && nk_ui_draw_command_digest(&first.list, 1u) !=
                               nk_ui_draw_command_digest(&second.list, 1u);
        }
        nk_ui_draw_buffer_destroy(&first);
        nk_ui_draw_buffer_destroy(&second);
        if (!same) {
            printf("FAIL page %d: a change in the same box is not drawn\n", kind);
            ++g_failures;
            return 0;
        }
    }
    return 1;
}

static int test_shapes_are_drawn_in_order(void) {
    /* A plain box is drawn apart from the triangles before it: it still covers them, and the
       rounded shape after it covers the box. */
    Target target;
    NkUiSdlr *backend;
    NkUiDrawBuffer buffer;
    SDL_FColor color = {0.0f, 0.0f, 0.0f, 0.0f};
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){4.0f, 4.0f, 56.0f, 56.0f}, 1.0f, 8.0f, 0xFF0000FFu, 1u) &&
              nk_ui_draw_add_rect(&buffer, (NkUiRect){12.0f, 12.0f, 40.0f, 40.0f}, 1.0f, 0.0f, 0x00FF00FFu, 2u) &&
              nk_ui_draw_add_rect(&buffer, (NkUiRect){20.0f, 20.0f, 24.0f, 24.0f}, 1.0f, 8.0f, 0x0000FFFFu, 3u),
          "a box between two rounded shapes");
    target_clear(&target, 0u);
    CHECK(SDL_SetRenderDrawColorFloat(target.renderer, 0.25f, 0.5f, 0.75f, 1.0f), "set a draw color");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render them");
    CHECK(target_pixel(&target, 8, 32) == 0xFF0000FFu && target_pixel(&target, 14, 32) == 0x00FF00FFu &&
              target_pixel(&target, 32, 32) == 0x0000FFFFu, "each shape covers those before it");
    CHECK(SDL_GetRenderDrawColorFloat(target.renderer, &color.r, &color.g, &color.b, &color.a) &&
              color.r == 0.25f && color.g == 0.5f && color.b == 0.75f && color.a == 1.0f,
          "the renderer's draw color is restored");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

#define LARGE_ALLOCATION ((size_t)1024u * 1024u)
#define OVERSIZE_ALLOCATION ((size_t)256u * 1024u * 1024u)
static bool g_fail_large_allocations;
static size_t g_allocations;     /* SDL allocations asked for, ever */
static size_t g_fail_allocation; /* the one of them that fails; 0: none */
static size_t g_oversize_requests;
static size_t g_oversize_largest;
static SDL_malloc_func g_sdl_malloc;
static SDL_calloc_func g_sdl_calloc;
static SDL_realloc_func g_sdl_realloc;
static SDL_free_func g_sdl_free;

/* True (and counted) when one allocation of count x size bytes is past the ceiling. */
static bool oversize(size_t count, size_t size) {
    if (size != 0u && count > OVERSIZE_ALLOCATION / size) {
        ++g_oversize_requests;
        if (count > SIZE_MAX / size) {
            g_oversize_largest = SIZE_MAX;
        } else if (count * size > g_oversize_largest) {
            g_oversize_largest = count * size;
        }
        return true;
    }
    return false;
}

static bool allocation_fails(void) {
    return ++g_allocations == g_fail_allocation;
}

static void *SDLCALL test_malloc(size_t size) {
    if (oversize(1u, size) || allocation_fails()) {
        return NULL;
    }
    return g_fail_large_allocations && size >= LARGE_ALLOCATION ? NULL : g_sdl_malloc(size);
}

static void *SDLCALL test_calloc(size_t count, size_t size) {
    if (oversize(count, size) || allocation_fails()) {
        return NULL;
    }
    return g_fail_large_allocations && size != 0u && count >= LARGE_ALLOCATION / size
        ? NULL : g_sdl_calloc(count, size);
}

static void *SDLCALL test_realloc(void *memory, size_t size) {
    if (oversize(1u, size) || allocation_fails()) {
        return NULL;
    }
    return g_fail_large_allocations && size >= LARGE_ALLOCATION ? NULL : g_sdl_realloc(memory, size);
}

static void SDLCALL test_free(void *memory) {
    g_sdl_free(memory);
}

static bool wrap_sdl_allocator(void) {
    SDL_GetOriginalMemoryFunctions(&g_sdl_malloc, &g_sdl_calloc, &g_sdl_realloc, &g_sdl_free);
    return g_sdl_malloc != NULL && g_sdl_calloc != NULL && g_sdl_realloc != NULL &&
           g_sdl_free != NULL &&
           SDL_SetMemoryFunctions(test_malloc, test_calloc, test_realloc, test_free);
}

/* The face the last glyph of an A and a Japanese character comes from: 0 when no fallback had
   the character, -1 when the text did not lay out. */
static int title_face(NkUiTtf *ttf, int px) {
    static const char title[] = "A\xE6\x97\xA5";
    NkUiTextBackend text = nk_ui_ttf_backend(ttf);
    NkUiGlyph glyphs[4];
    int count = text.shape(text.user, 0, px, title, sizeof(title) - 1u, glyphs, 4);
    return count > 0 ? (int)(glyphs[count - 1].glyph >> 24) : -1;
}

/* Opens new sizes, failing one SDL allocation of each, a later one each time, until the title's
   last glyph comes from `face`. Measuring no text opens a size and lays nothing out, so only
   the opening fails. Returns that size, or 0. */
static int lose_a_fallback(NkUiTtf *ttf, int face) {
    NkUiTextBackend text = nk_ui_ttf_backend(ttf);
    int px;
    for (px = 10; px < 200; ++px) {
        g_fail_allocation = g_allocations + (size_t)(px - 9);
        (void)text.measure(text.user, 0, px, "", 0);
        g_fail_allocation = 0u;
        if (title_face(ttf, px) == face) {
            return px;
        }
    }
    return 0;
}

/* SDL allocations 1000 layouts of the title take: a try to open a font takes at least one more. */
static size_t title_allocations(NkUiTtf *ttf) {
    size_t before;
    int i;
    (void)title_face(ttf, 24);
    before = g_allocations;
    for (i = 0; i < 1000; ++i) {
        (void)title_face(ttf, 24);
    }
    return g_allocations - before;
}

/* A fallback that could not be opened or read once is there again some seconds later, in its
   place in the chain; one that never opens is not tried with every text. */
static int test_ttf_failed_fallback_is_tried_again(void) {
    static const char moved[] = SR_SELFTEST_BUILD_ROOT "/retry-font.ttf";
    enum { ALONE, FIRST, UNREAD, BROKEN, NONE, CHAINS };
    NkUiTtf *ttf[CHAINS];
    size_t unread_bytes = 0u;
    size_t broken = 0u;
    size_t none = 0u;
    int alone_px = 0;
    int first_px = 0;
    int unread = -1;
    int back[3] = {-1, -1, -1};
    bool ready = SDL_CopyFile(MPLUS_PATH, moved);
    int i;
    for (i = 0; i < CHAINS; ++i) {
        ttf[i] = nk_ui_ttf_create(NULL, 0);
        ready = ready && ttf[i] != NULL && nk_ui_ttf_add_font(ttf[i], 0, GUDEA_PATH);
    }
    ready = ready && nk_ui_ttf_add_font(ttf[ALONE], 1, MPLUS_PATH) &&
            nk_ui_ttf_add_font(ttf[FIRST], 1, MPLUS_PATH) &&
            nk_ui_ttf_add_font(ttf[FIRST], 2, MPLUS_PATH) &&
            nk_ui_ttf_add_font_deferred(ttf[UNREAD], 1, moved) &&
            nk_ui_ttf_add_font(ttf[BROKEN], 1, "README.md") &&
            nk_ui_ttf_set_fallback(ttf[ALONE], 0, 1) && nk_ui_ttf_set_fallback(ttf[FIRST], 0, 1) &&
            nk_ui_ttf_set_fallback(ttf[FIRST], 0, 2) && nk_ui_ttf_set_fallback(ttf[UNREAD], 0, 1) &&
            nk_ui_ttf_set_fallback(ttf[BROKEN], 0, 1) && SDL_RemovePath(moved);
    if (ready) {
        broken = title_allocations(ttf[BROKEN]);
        none = title_allocations(ttf[NONE]);
        alone_px = lose_a_fallback(ttf[ALONE], 0);
        first_px = lose_a_fallback(ttf[FIRST], 2);
        unread = title_face(ttf[UNREAD], 24);
        ready = SDL_CopyFile(MPLUS_PATH, moved);
        unread_bytes = nk_ui_ttf_loaded_bytes(ttf[UNREAD]);
        SDL_Delay(2200);
        back[0] = title_face(ttf[ALONE], alone_px);
        back[1] = title_face(ttf[FIRST], first_px);
        back[2] = title_face(ttf[UNREAD], 24);
        ready = ready && nk_ui_ttf_loaded_bytes(ttf[UNREAD]) > unread_bytes;
    }
    for (i = 0; i < CHAINS; ++i) {
        nk_ui_ttf_destroy(ttf[i]);
    }
    (void)SDL_RemovePath(moved);
    CHECK(broken < none + 500u, "a font that never opens is not tried with every text");
    CHECK(alone_px != 0 && first_px != 0, "one failed allocation loses the first fallback");
    CHECK(unread == 0, "a deferred font that is gone leaves its characters missing");
    CHECK(back[0] == 1, "the fallback that did not open is there again");
    CHECK(back[1] == 1, "and comes before the ones after it");
    CHECK(back[2] == 1, "the deferred font that could not be read is there again");
    CHECK(ready, "register the fonts, and read the deferred one late");
    return 1;
}

static int test_atlas_page_failure_is_reported(void) {
    /* An atlas page SDL cannot create fails the render, and the glyphs it was for
       are not remembered as blank: the next render rasterises and draws them. */
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    const int box[4] = {0, 0, 160, 60};
    const uint32_t black = 0x000000FFu;
    bool rendered;
    Ink ink;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 160, 60), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 160, 60}, "Hi", 2, 0, 32,
                              0xFFFFFFFFu, 1u), "queue a text run");
    target_clear(&target, black);
    g_fail_large_allocations = true;
    rendered = nk_ui_sdlr_render(backend, &buffer.list);
    g_fail_large_allocations = false;
    CHECK(!rendered, "a page SDL cannot create fails the render");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_pages == 0u && stats.atlas_glyphs == 0u,
          "the failed glyph is not cached as blank");
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "the next render succeeds");
    nk_ui_sdlr_get_stats(backend, &stats);
    ink = measure_ink(&target, box, black, 40);
    CHECK(stats.atlas_pages == 1u && stats.glyphs_drawn == 2u && ink.pixels > 0,
          "the glyphs are drawn once a page can be created");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* The rightmost ink column of `text` drawn with `spacing` px of letter spacing. */
static int spaced_ink_right(Target *target, NkUiSdlr *backend, const char *text, float spacing) {
    NkUiDrawBuffer buffer;
    const int box[4] = {0, 0, 300, 60};
    const uint32_t black = 0x000000FFu;
    Ink ink;
    memset(&buffer, 0, sizeof(buffer));
    if (!nk_ui_draw_add_text_spaced(&buffer, (NkUiPixelRect){4, 0, 300, 60}, text, strlen(text),
                                    0, 32, spacing, 0xFFFFFFFFu, 1u)) {
        return -1;
    }
    target_clear(target, black);
    if (!nk_ui_sdlr_render(backend, &buffer.list)) {
        nk_ui_draw_buffer_destroy(&buffer);
        return -1;
    }
    ink = measure_ink(target, box, black, 40);
    nk_ui_draw_buffer_destroy(&buffer);
    return ink.max_x;
}

static int test_letter_spacing_counts_characters(void) {
    /* Layout reserves one gap after every character, spaces too (nk_ui_clay.c),
       so a glyph after a space sits two gaps in, though the space draws no glyph. */
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    Target target;
    NkUiSdlr *backend;
    int plain;
    int spaced;
    CHECK(target_open(&target, 300, 60), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    plain = spaced_ink_right(&target, backend, "A B", 0.0f);
    spaced = spaced_ink_right(&target, backend, "A B", 8.0f);
    CHECK(plain > 0 && spaced > 0, "both runs draw");
    CHECK(spaced - plain >= 15 && spaced - plain <= 17,
          "B moves two gaps (A and the space), not one per drawn glyph");
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_command_clip_bounds_text(void) {
    /* A label wider and taller than its box is cut at the box, as every backend
       clips a command to its clip (nk_ui_draw.h), with no scissor open. */
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    Target target;
    NkUiSdlr *backend;
    NkUiDrawBuffer buffer;
    const int inside[4] = {10, 10, 40, 30};
    const int right[4] = {40, 0, 200, 80};
    const int below[4] = {0, 30, 40, 80};
    const uint32_t black = 0x000000FFu;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 200, 80), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){10, 10, 40, 30}, "WWWWgy", 6, 0, 32,
                              0xFFFFFFFFu, 1u), "queue an overhanging label");
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the label");
    CHECK(measure_ink(&target, inside, black, 40).pixels > 0, "the label draws inside its box");
    CHECK(measure_ink(&target, right, black, 40).pixels == 0 &&
              measure_ink(&target, below, black, 40).pixels == 0,
          "no ink outside the command's clip");
    CHECK(!SDL_RenderClipEnabled(target.renderer), "the renderer's clip state is restored");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* A text backend that writes at most `max` glyphs but, once g_shape_overstates
   is set, returns three more than it wrote (a "size needed" convention). Its
   glyphs are 2 x 2 squares 4 px apart. */
static bool g_shape_overstates;

static int overstating_shape(void *user, int font, int px, const char *s, size_t n,
                             NkUiGlyph *out, int max) {
    int i;
    (void)user;
    (void)font;
    (void)px;
    (void)s;
    for (i = 0; i < max && (size_t)i < n; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].glyph = 1u;
        out[i].codepoint = 'x';
        out[i].x = (float)(i * 4);
        out[i].advance_x = 4.0f;
        out[i].text_index = (uint32_t)i;
    }
    return g_shape_overstates ? i + 3 : i;
}

static bool square_raster(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    static const uint8_t ink[4] = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
    (void)user;
    (void)font;
    (void)px;
    (void)glyph;
    memset(out, 0, sizeof(*out));
    out->pixels = ink;
    out->width = 2;
    out->height = 2;
    out->pitch = 2;
    out->bearing_y = 2;
    out->advance_x = 4.0f;
    return true;
}

static int test_shape_count_is_clamped(void) {
    /* A shaper that reports more glyphs than the room it was given draws only
       the glyphs that fit: the renderer never reads past its glyph buffer. A
       longer run first leaves the buffers bigger than the short run needs, so
       an unclamped count reads stale glyphs instead of past the allocation. */
    NkUiTextBackend text;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    uint32_t drawn;
    memset(&text, 0, sizeof(text));
    text.shape = overstating_shape;
    text.raster = square_raster;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 64, 16}, "xxxxxxxxxx", 10, 0, 8,
                              0xFFFFFFFFu, 1u), "queue a ten-glyph run");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the long run");
    nk_ui_sdlr_get_stats(backend, &stats);
    drawn = stats.glyphs_drawn;
    CHECK(drawn == 10u, "an honest shaper draws every glyph");
    nk_ui_draw_buffer_reset(&buffer);
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 64, 16}, "xx", 2, 0, 8,
                              0xFFFFFFFFu, 2u), "queue a two-glyph run");
    g_shape_overstates = true;
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the short run");
    g_shape_overstates = false;
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.glyphs_drawn - drawn == 2u, "only the two glyphs the shaper wrote are drawn");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_image_shrinks_per_axis(void) {
    /* An image drawn narrower than itself but far taller is shrunk across only:
       the texture is never taller than the image, so a tall box needs no texture
       past the renderer's limit. Box sides past INT_MAX / 5 compare without
       overflowing and are drawn at the image's own size
       (test_image_upload_size_arithmetic checks that size directly). The wide box
       is cut to the target before SDL sees it: uncut, SDL's software renderer
       asked for a 500,000,000 x 64 buffer, 128 GB, and the allocator wrap fails
       this test by name (#3538). */
    static uint8_t big[64u * 64u * 4u];
    NkUiImage image = {64u, 64u, big, 0x5EED0101ull};
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    const uint32_t black = 0x000000FFu;
    bool rendered;
    memset(big, 0xFF, sizeof(big));
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 64), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){0, 0, 30, 40000}, 0xFFFFFFFFu, 1u),
          "a narrow, very tall image box");
    target_clear(&target, black);
    /* The software renderer sets no texture limit, so large allocations stand
       in for one: a 30 x 40000 texture needs megabytes, a 30 x 64 one does not. */
    g_fail_large_allocations = true;
    rendered = nk_ui_sdlr_render(backend, &buffer.list);
    g_fail_large_allocations = false;
    CHECK(rendered, "render the tall image");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.images_failed == 0u && stats.images_drawn == 1u, "the tall image is drawn");
    CHECK(target_pixel(&target, 10, 32) == 0xFFFFFFFFu && target_pixel(&target, 40, 32) == black,
          "it fills its box and nothing beside it");
    nk_ui_draw_buffer_reset(&buffer);
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){0, 0, 500000000, 64}, 0xFFFFFFFFu,
                               2u), "an image box wider than INT_MAX / 5");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the wide image");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.images_failed == 0u && stats.images_drawn == 2u, "the wide image is drawn");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_tall_waves_fit_the_renderer(void) {
    /* Waves in a box far taller than wide get a texture of bounded height; the
       linear scale-up covers the rest. The software renderer sets no texture
       limit, so large allocations stand in for one (a 1 x 333333 texture needs
       over a megabyte). */
    NkUiWavesCommand waves;
    NkUiWavePalette palette;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    bool rendered;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 3.0f, 1000000.0f, &palette, &waves);
    CHECK(target_open(&target, 16, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves,
                                (NkUiPixelRect){0, 0, 3, 1000000}, 1u), "a 3 px wide waves box");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){8.0f, 8.0f, 4.0f, 4.0f}, 1.0f, 0.0f,
                              0xFF0000FFu, 2u), "a rectangle after the waves");
    target_clear(&target, 0x000000FFu);
    g_fail_large_allocations = true;
    rendered = nk_ui_sdlr_render(backend, &buffer.list);
    g_fail_large_allocations = false;
    CHECK(rendered, "render the tall waves");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.waves_drawn == 1u, "the tall waves are drawn");
    CHECK(target_pixel(&target, 9, 9) == 0xFF0000FFu, "and so is what follows them");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

/* ---- draws bigger than the target (#3538) ---- */

static int test_image_upload_size_arithmetic(void) {
    /* The upload size, checked without a renderer. The box is measured in 64
       bits: at 500,000,000 x 60 a 32-bit `box_w * 5` wraps negative, and the
       60 px side, shrunk by less than a quarter, would be shrunk anyway. */
    int w = 0;
    int h = 0;
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){0, 0, 64, 64}, &w, &h) &&
          w == 64 && h == 64, "an image drawn at its own size keeps it");
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){0, 0, 24, 24}, &w, &h) &&
          w == 24 && h == 24, "shrunk by more than a quarter, it takes the drawn size");
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){0, 0, 60, 60}, &w, &h) &&
          w == 64 && h == 64, "shrunk by less than a quarter, it keeps its own size");
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){0, 0, 30, 40000}, &w, &h) &&
          w == 30 && h == 64, "a narrow, very tall box shrinks it across only");
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){0, 0, 500000000, 60}, &w, &h) &&
          w == 64 && h == 64, "a side past INT_MAX / 5 compares without overflowing");
    CHECK(nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){INT_MIN, 0, INT_MAX, 60}, &w, &h) &&
          w == 64 && h == 64, "so does a side spanning the whole int range");
    CHECK(!nk_ui_sdlr_image_upload_size(64u, 64u, (const int[4]){10, 0, 10, 64}, &w, &h) &&
          !nk_ui_sdlr_image_upload_size(0u, 64u, (const int[4]){0, 0, 64, 64}, &w, &h) &&
          !nk_ui_sdlr_image_upload_size(64u, 64u, NULL, &w, &h),
          "an empty box, an empty image and no box are refused");
    return 1;
}

/* The uncut SDL copy is the pixel reference for sizes SDL can scale safely.
   Also check against bilinear sampling at each destination pixel center. */
static double sample_channel(const uint8_t *pixels, int w, int h, double x, double y,
                             int channel) {
    x = fmin(fmax(x, 0.0), (double)(w - 1));
    y = fmin(fmax(y, 0.0), (double)(h - 1));
    int x0 = (int)x;
    int y0 = (int)y;
    int x1 = x0 + (x0 < w - 1);
    int y1 = y0 + (y0 < h - 1);
    const uint8_t *top = pixels + ((size_t)y0 * (size_t)w * 4u) + channel;
    const uint8_t *bottom = pixels + ((size_t)y1 * (size_t)w * 4u) + channel;
    double a = top[x0 * 4] + (x - x0) * (top[x1 * 4] - top[x0 * 4]);
    double b = bottom[x0 * 4] + (x - x0) * (bottom[x1 * 4] - bottom[x0 * 4]);
    return a + (y - y0) * (b - a);
}

static bool draw_uncut_image(SDL_Renderer *renderer, SDL_Texture *texture, const SDL_FRect *dst) {
    const float x1 = dst->x + dst->w;
    const float y1 = dst->y + dst->h;
    const SDL_Vertex quad[4] = {
        {{dst->x, dst->y}, {1, 1, 1, 1}, {0, 0}},
        {{x1, dst->y},     {1, 1, 1, 1}, {1, 0}},
        {{x1, y1},         {1, 1, 1, 1}, {1, 1}},
        {{dst->x, y1},     {1, 1, 1, 1}, {0, 1}},
    };
    const int indices[6] = {0, 1, 2, 0, 2, 3};
    return SDL_RenderGeometry(renderer, texture, quad, 4, indices, 6);
}

static int check_uncut_pixels(const char *name, int tw, int th, NkUiPixelRect box,
                              int w, int h, const NkUiWavesCommand *waves) {
    static uint8_t pixels[480u * 272u * 4u];
    uint8_t reduced[64u * 64u * 4u];
    const uint8_t *source = pixels;
    const uint32_t black = 0x000000FFu;
    NkUiImage image = {(uint32_t)w, (uint32_t)h, pixels, 0u};
    NkUiDrawBuffer buffer = {0};
    SDL_FRect dst = {(float)box.x0, (float)box.y0, (float)(box.x1 - box.x0),
                     (float)(box.y1 - box.y0)};
    Target actual;
    Target reference;
    NkUiSdlr *backend;
    SDL_Texture *texture;
    double error[2][3] = {{0}};
    double max_error[2] = {0};
    int max_delta = 0;
    unsigned differing = 0;
    unsigned drawn = 0;
    if (waves != NULL) {
        CHECK(nk_ui_waves_render_command(waves, image.width, image.height, pixels,
                                         (size_t)w * 4u), "generate the uncut waves texture");
    } else {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                uint8_t *p = pixels + ((size_t)y * (size_t)w + (size_t)x) * 4u;
                p[0] = (uint8_t)(4 * (63 - abs(x % 126 - 63)));
                p[1] = (uint8_t)(4 * (63 - abs(y % 126 - 63)));
                p[2] = 92u;
                p[3] = 255u;
            }
        }
    }
    CHECK(target_open(&actual, tw, th) && target_open(&reference, tw, th), "open software targets");
    backend = nk_ui_sdlr_create(actual.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    if (waves != NULL) {
        CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, waves, box, 1u), "queue waves");
    } else {
        CHECK(nk_ui_draw_add_image(&buffer, &image, box, 0xFFFFFFFFu, 1u), "queue an image");
    }
    target_clear(&actual, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render through the public draw list");
    if (waves == NULL) {
        const int bounds[4] = {box.x0, box.y0, box.x1, box.y1};
        CHECK(nk_ui_sdlr_image_upload_size(image.width, image.height, bounds, &w, &h),
              "get the size of the source texture");
        if (w != (int)image.width || h != (int)image.height) {
            CHECK((size_t)w * (size_t)h * 4u <= sizeof(reduced) &&
                  nk_ui_image_resample(&image, (uint32_t)w, (uint32_t)h, reduced),
                  "area-average the shrinking axis for the reference");
            source = reduced;
        }
    }
    target_clear(&reference, black);
    texture = SDL_CreateTexture(reference.renderer, SDL_PIXELFORMAT_RGBA32,
                                SDL_TEXTUREACCESS_STATIC, w, h);
    CHECK(texture != NULL && SDL_UpdateTexture(texture, NULL, source, w * 4) &&
          SDL_SetTextureScaleMode(texture, SDL_SCALEMODE_LINEAR) &&
          SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_BLEND_PREMULTIPLIED),
          "upload the reference texture");
    CHECK(waves != NULL ? SDL_RenderTexture(reference.renderer, texture, NULL, &dst)
                        : draw_uncut_image(reference.renderer, texture, &dst),
          "render the uncut reference");
    CHECK(SDL_FlushRenderer(actual.renderer) && SDL_FlushRenderer(reference.renderer),
          "flush the software targets");
    for (int y = 0; y < th; ++y) {
        const uint8_t *a = (const uint8_t *)actual.surface->pixels + (size_t)y * actual.surface->pitch;
        const uint8_t *b = (const uint8_t *)reference.surface->pixels + (size_t)y * reference.surface->pitch;
        for (int x = 0; x < tw; ++x, a += 4, b += 4) {
            differing += memcmp(a, b, 4u) != 0;
            if (x < box.x0 || x >= box.x1 || y < box.y0 || y >= box.y1) {
                continue;
            }
            ++drawn;
            for (int c = 0; c < 3; ++c) {
                int delta = abs(a[c] - b[c]);
                double sx = (x + 0.5 - box.x0) * w / dst.w - 0.5;
                double sy = (y + 0.5 - box.y0) * h / dst.h - 0.5;
                double expected = sample_channel(source, w, h, sx, sy, c);
                double ref_error = fabs(b[c] - expected);
                double actual_error = fabs(a[c] - expected);
                error[0][c] += ref_error;
                error[1][c] += actual_error;
                max_error[0] = fmax(max_error[0], ref_error);
                max_error[1] = fmax(max_error[1], actual_error);
                if (delta > max_delta) max_delta = delta;
            }
        }
    }
    printf("mapping %s: %u/%u pixels differ; mean error %.3f / %.3f %s; "
           "max channel error %.3f / %.3f (uncut / public); max difference %d\n",
           name, differing, drawn,
           fmax(error[0][0], fmax(error[0][1], error[0][2])) / drawn / (waves ? 1.0 : 4.0),
           fmax(error[1][0], fmax(error[1][1], error[1][2])) / drawn / (waves ? 1.0 : 4.0),
           waves ? "channel levels" : "texels", max_error[0], max_error[1], max_delta);
    SDL_DestroyTexture(texture);
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&reference);
    target_close(&actual);
    CHECK(differing == 0u, "every pixel matches the uncut draw, including the cropped edges");
    return 1;
}

static int test_image_preserves_uncut_pixels(void) {
    int ok = 1;
    ok &= check_uncut_pixels("image control", 64, 64, (NkUiPixelRect){0, 0, 64, 64}, 64, 64, NULL);
    ok &= check_uncut_pixels("image 64x64 A", 64, 64, (NkUiPixelRect){-37, -11, 101, 90}, 64, 64, NULL);
    ok &= check_uncut_pixels("image 64x64 B", 64, 64, (NkUiPixelRect){-300, 10, 70, 50}, 64, 64, NULL);
    ok &= check_uncut_pixels("image 61x47", 61, 47, (NkUiPixelRect){-50, -50, 111, 97}, 64, 64, NULL);
    ok &= check_uncut_pixels("image 64x64 C", 64, 64, (NkUiPixelRect){-400, -333, 371, 440}, 64, 64, NULL);
    ok &= check_uncut_pixels("backdrop 1280x720", 1280, 720, (NkUiPixelRect){0, -3, 1280, 722}, 480, 272, NULL);
    ok &= check_uncut_pixels("backdrop 1366x768", 1366, 768, (NkUiPixelRect){0, -3, 1366, 771}, 480, 272, NULL);
    return ok;
}

static int test_waves_preserve_uncut_pixels(void) {
    NkUiWavePalette palette;
    NkUiWavesCommand waves;
    int ok = 1;
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 48.0f, 32.0f, &palette, &waves);
    ok &= check_uncut_pixels("waves control", 48, 32, (NkUiPixelRect){0, 0, 48, 32}, 16, 10, &waves);
    nk_ui_waves_command(37.0, 300.0f, 32.0f, &palette, &waves);
    ok &= check_uncut_pixels("waves 48x32", 48, 32, (NkUiPixelRect){-100, 0, 200, 32}, 100, 10, &waves);
    return ok;
}

static int test_oversized_image_is_cut_to_the_target(void) {
    /* The first box exceeds the scaled-surface budget even though each side
       fits SDL's scaler. The second spans the whole int range on one axis.
       Sample every pixel, including the last column and row of an inset viewport. */
    static const NkUiPixelRect boxes[] = {
        {-16000, -17000, 17000, 16000},
        {INT_MIN, -40000, INT_MAX, 40000},
    };
    static uint8_t pixels[64u * 64u * 4u];
    NkUiImage image = {64u, 64u, pixels, 0x5EED0201ull};
    const uint32_t black = 0x000000FFu;
    const SDL_Rect view = {8, 7, 64, 47};
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer = {0};
    unsigned mismatches = 0;
    for (int y = 0; y < 64; ++y) {
        for (int x = 0; x < 64; ++x) {
            uint8_t *p = pixels + (y * 64 + x) * 4;
            p[0] = (uint8_t)(4 * x);
            p[1] = (uint8_t)(4 * y);
            p[2] = 92u;
            p[3] = 255u;
        }
    }
    CHECK(target_open(&target, 80, 70), "open a software target");
    CHECK(SDL_SetRenderViewport(target.renderer, &view), "inset the renderer's viewport");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    for (size_t i = 0; i < sizeof(boxes) / sizeof(boxes[0]); ++i) {
        NkUiPixelRect box = boxes[i];
        unsigned wrong = 0;
        double max_error = 0.0;
        nk_ui_draw_buffer_reset(&buffer);
        CHECK(nk_ui_draw_add_image(&buffer, &image, box, 0xFFFFFFFFu, 2u),
              "queue the oversized image");
        target_clear(&target, black);
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the oversized image");
        for (int y = 0; y < target.surface->h; ++y) {
            for (int x = 0; x < target.surface->w; ++x) {
                uint32_t p = target_pixel(&target, x, y);
                int vx = x - view.x;
                int vy = y - view.y;
                if (vx < 0 || vx >= view.w || vy < 0 || vy >= view.h) {
                    wrong += p != black;
                } else {
                    double sx = (vx + 0.5 - box.x0) * 64.0 / ((double)box.x1 - box.x0) - 0.5;
                    double sy = (vy + 0.5 - box.y0) * 64.0 / ((double)box.y1 - box.y0) - 0.5;
                    double error = fmax(fabs((double)(p >> 24) - sx * 4.0),
                                        fabs((double)((p >> 16) & 255u) - sy * 4.0));
                    max_error = fmax(max_error, error);
                    wrong += error > 0.5 || (p & 0xFFFFu) != 0x5CFFu;
                }
            }
        }
        printf("mapping oversized image %zu: %u/%d incorrect; max ramp error %.3f channel levels\n",
               i + 1u, wrong, target.surface->w * target.surface->h, max_error);
        mismatches += wrong;
    }
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.images_drawn == 2u && stats.images_failed == 0u, "both images are drawn");
    nk_ui_draw_buffer_reset(&buffer);
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){100, 0, 500000000, 64}, 0xFFFFFFFFu,
                               3u), "queue an oversized image entirely outside the viewport");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the offscreen list");
    {
        NkUiSdlrStats after;
        nk_ui_sdlr_get_stats(backend, &after);
        CHECK(after.images_drawn == stats.images_drawn && after.image_uploads == stats.image_uploads &&
              after.images_failed == 0u, "the offscreen image is neither drawn nor uploaded");
    }
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    CHECK(mismatches == 0u, "every visible pixel matches the original mapping to the nearest byte");
    return 1;
}

static int test_oversized_waves_are_cut_to_the_target(void) {
    /* Waves in a box far longer than the target are cut to it like images.
       Uncut, SDL's software renderer would first scale them into a
       3 x 300,000,000 buffer, 3.6 GB (#3538). */
    NkUiWavesCommand waves;
    NkUiWavePalette palette;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(nk_ui_waves_palette(0u, &palette), "base wave palette");
    nk_ui_waves_command(37.0, 3.0f, 300000000.0f, &palette, &waves);
    CHECK(target_open(&target, 16, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves,
                                (NkUiPixelRect){0, 0, 3, 300000000}, 1u), "a very tall waves box");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){8.0f, 8.0f, 4.0f, 4.0f}, 1.0f, 0.0f,
                              0xFF0000FFu, 2u), "a rectangle after the waves");
    target_clear(&target, 0x000000FFu);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the tall waves");
    CHECK(target_pixel(&target, 9, 9) == 0xFF0000FFu, "what follows them is drawn");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.waves_drawn == 1u, "the tall waves are drawn");
    nk_ui_draw_buffer_reset(&buffer);
    CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves,
                                (NkUiPixelRect){0, 100, 3, 300000000}, 3u),
          "a very tall waves box below the target");
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render it");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.waves_drawn == 1u, "nothing of it is on the target, so it is not drawn");
    {
        /* The viewport is less than a texel wide in each axis. It straddles
           rows 10 and 11 of the pattern, where the ribbons change sharply. */
        static uint8_t pixels[480u * 16u * 4u];
        const NkUiPixelRect box = {0, -6812500, 300000000, 3187500};
        unsigned wrong = 0;
        double max_error = 0.0;
        nk_ui_draw_buffer_reset(&buffer);
        nk_ui_waves_command(37.0, 300000000.0f, 10000000.0f, &palette, &waves);
        CHECK(nk_ui_waves_render_command(&waves, 480u, 16u, pixels, 480u * 4u),
              "generate the uncropped waves pattern");
        CHECK(nk_ui_draw_add_custom(&buffer, NK_UI_CUSTOM_WAVES, &waves, box, 4u),
              "queue the oversized pattern");
        target_clear(&target, 0x000000FFu);
        CHECK(nk_ui_sdlr_render(backend, &buffer.list), "render the oversized pattern");
        for (int y = 0; y < 16; ++y) {
            for (int x = 0; x < 16; ++x) {
                uint32_t p = target_pixel(&target, x, y);
                double sx = (x + 0.5) * 480.0 / 300000000.0 - 0.5;
                double sy = (y + 0.5 - box.y0) * 16.0 / 10000000.0 - 0.5;
                double error = 0.0;
                for (int c = 0; c < 3; ++c) {
                    double want = sample_channel(pixels, 480, 16, sx, sy, c);
                    error = fmax(error, fabs((double)((p >> (24 - c * 8)) & 255u) - want));
                }
                max_error = fmax(max_error, error);
                wrong += error > 0.5 || (p & 255u) != 255u;
            }
        }
        printf("mapping oversized waves: %u/256 incorrect; max error %.3f channel levels\n",
               wrong, max_error);
        CHECK(wrong == 0u, "the entire visible waves pattern matches bilinear sampling");
    }
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_unbalanced_scissor_end_is_malformed(void) {
    /* A scissor end with none open is a malformed list, as in the Vulkan
       backend: render refuses it before drawing anything. The draw buffer never
       emits one, so the list is a balanced one with its start removed. */
    Target target;
    NkUiSdlr *backend;
    NkUiDrawBuffer buffer;
    NkUiDrawCmd commands[2];
    NkUiDrawList list;
    const uint32_t black = 0x000000FFu;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 16, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_rect(&buffer, (NkUiRect){0.0f, 0.0f, 16.0f, 16.0f}, 1.0f, 0.0f,
                              0xFF0000FFu, 1u), "a rectangle");
    CHECK(nk_ui_draw_add_scissor(&buffer, true, (NkUiPixelRect){0, 0, 16, 16}, 2u) &&
              nk_ui_draw_add_scissor(&buffer, false, (NkUiPixelRect){0, 0, 16, 16}, 2u),
          "a scissor start and end");
    CHECK(buffer.list.ncmd == 3u && buffer.list.cmd[1].kind == NK_UI_DRAW_SCISSOR_START,
          "the rectangle, then the scissor");
    commands[0] = buffer.list.cmd[0];
    commands[1] = buffer.list.cmd[2];
    list = buffer.list;
    list.cmd = commands;
    list.ncmd = 2u;
    target_clear(&target, black);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "the balanced list renders");
    target_clear(&target, black);
    CHECK(!nk_ui_sdlr_render(backend, &list), "the unbalanced list is refused");
    CHECK(target_pixel(&target, 8, 8) == black, "and nothing of it is drawn");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_an_image_left_out_is_tried_again(void) {
    /* An image that cannot upload is left out of the frame. A kept target must not take that
       frame for drawn: the same page again draws the image. */
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    NkUiImage image;
    uint8_t *pixels = (uint8_t *)malloc(600u * 600u * 4u);
    bool drawn;
    CHECK(pixels != NULL, "the image's pixels");
    memset(pixels, 0xFF, 600u * 600u * 4u);
    memset(&image, 0, sizeof(image));
    memset(&buffer, 0, sizeof(buffer));
    image.width = image.height = 600u;
    image.rgba_pm = pixels;
    image.serial = 0x5EED5497ull;
    CHECK(target_open(&target, 600, 600), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_image(&buffer, &image, (NkUiPixelRect){0, 0, 600, 600}, 0xFFFFFFFFu, 1u),
          "queue the image");
    g_fail_large_allocations = true;
    drawn = nk_ui_sdlr_render_changes(backend, &buffer.list);
    g_fail_large_allocations = false;
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(drawn && stats.images_failed == 1u && target_pixel(&target, 300, 300) == 0u,
          "the frame is drawn without the image");
    CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "draw the same page again");
    CHECK(target_pixel(&target, 300, 300) == 0xFFFFFFFFu, "the image is there");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    free(pixels);
    return 1;
}

static bool g_shape_fails;

static int failing_shape(void *user, int font, int px, const char *s, size_t n, NkUiGlyph *out,
                         int max) {
    return g_shape_fails ? -1 : overstating_shape(user, font, px, s, n, out, max);
}

static int test_a_text_left_out_is_tried_again(void) {
    /* The same for a text that could not be laid out. */
    NkUiTextBackend text;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    memset(&text, 0, sizeof(text));
    text.shape = failing_shape;
    text.raster = square_raster;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 64, 16}, "xxxx", 4, 0, 8, 0xFFFFFFFFu, 1u),
          "queue a text");
    g_shape_fails = true;
    CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "the frame is drawn without the text");
    g_shape_fails = false;
    CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "draw the same page again");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.glyphs_drawn == 4u, "the text is there");
    CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "and once more");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.glyphs_drawn == 4u && stats.changes_px == 0u, "a page that is whole is kept");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_a_text_without_glyphs_is_drawn_once(void) {
    /* Ideographic spaces and tabs lay out to no glyphs. Nothing failed, so the page is whole: the
       same page draws nothing, and a page with one other box draws that box (#5507). */
    static const char *const blanks[] = {"\xE3\x80\x80\xE3\x80\x80\xE3\x80\x80", " ", "\t"};
    NkUiTextBackend text = nk_ui_ttf_backend(g_ttf);
    size_t t;
    for (t = 0; t < sizeof(blanks) / sizeof(blanks[0]); ++t) {
        Target target;
        NkUiSdlr *backend;
        NkUiSdlrStats stats;
        NkUiDrawBuffer buffer;
        NkUiGlyph glyphs[8];
        int page;
        CHECK(text.shape(text.user, 0, 16, blanks[t], strlen(blanks[t]), glyphs, 8) == 0,
              "a blank text shapes to no glyphs, which is no failure");
        memset(&buffer, 0, sizeof(buffer));
        CHECK(target_open(&target, 400, 300), "open a render target");
        backend = nk_ui_sdlr_create(target.renderer, &text);
        CHECK(backend != NULL, "create the backend");
        for (page = 0; page < 3; ++page) {
            nk_ui_draw_buffer_reset(&buffer);
            CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){20, 20, 200, 44}, blanks[t],
                                      strlen(blanks[t]), 0, 16, 0xFFFFFFFFu, 1u) &&
                      nk_ui_draw_add_rect(&buffer, (NkUiRect){40.0f, 100.0f, 20.0f, 10.0f}, 1.0f,
                                          0.0f, page == 2 ? 0xFF0000FFu : 0x00FF00FFu, 2u),
                  "queue a blank text and a box");
            CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "draw the page");
            nk_ui_sdlr_get_stats(backend, &stats);
            if (page == 0) CHECK(stats.changes_px == 400u * 300u, "the first call draws everything");
            if (page == 1) CHECK(stats.changes_px == 0u, "the same page draws nothing");
            if (page == 2) CHECK(stats.changes_px == 22u * 12u, "another box draws only the box");
        }
        nk_ui_draw_buffer_destroy(&buffer);
        nk_ui_sdlr_destroy(backend);
        target_close(&target);
    }
    CHECK(text.shape(text.user, 0, 16, "A", 1, NULL, 8) == 0, "no room for glyphs is no failure");
    return 1;
}

static bool g_raster_fails;
static bool g_measure_fails;

static bool failing_raster(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    return !g_raster_fails && square_raster(user, font, px, glyph, out);
}

static bool blank_raster(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    (void)user;
    (void)font;
    (void)px;
    (void)glyph;
    memset(out, 0, sizeof(*out));
    return true;
}

static NkUiTextSize failing_measure(void *user, int font, int px, const char *s, size_t n) {
    NkUiTextSize size = {0.0f, 8.0f, 8.0f};
    (void)user;
    (void)font;
    (void)px;
    (void)s;
    if (!g_measure_fails) size.width = (float)n * 4.0f;
    return size;
}

static int test_a_glyph_left_out_is_tried_again(void) {
    /* A glyph that could not be drawn is no blank one: neither a kept target nor a full draw
       remembers it. One that is blank is remembered, and leaves the page whole (#5507). */
    NkUiTextBackend text;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    int kept;
    memset(&text, 0, sizeof(text));
    text.shape = failing_shape;
    text.raster = failing_raster;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 16), "open a render target");
    CHECK(nk_ui_draw_add_text(&buffer, (NkUiPixelRect){0, 0, 64, 16}, "xxxx", 4, 0, 8, 0xFFFFFFFFu, 1u),
          "queue a text");
    for (kept = 0; kept < 2; ++kept) {
        bool (*draw)(NkUiSdlr *, const NkUiDrawList *) =
            kept ? nk_ui_sdlr_render_changes : nk_ui_sdlr_render;
        backend = nk_ui_sdlr_create(target.renderer, &text);
        CHECK(backend != NULL, "create the backend");
        g_raster_fails = true;
        CHECK(draw(backend, &buffer.list), "the frame is drawn without the glyphs");
        g_raster_fails = false;
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.glyphs_drawn == 0u && stats.atlas_glyphs == 0u, "no glyph is taken for blank");
        CHECK(draw(backend, &buffer.list), "draw the same page again");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.glyphs_drawn == 4u, "the glyphs are there");
        nk_ui_sdlr_destroy(backend);
    }
    text.raster = blank_raster;
    backend = nk_ui_sdlr_create(target.renderer, &text);
    CHECK(backend != NULL, "create the backend");
    CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list) &&
              nk_ui_sdlr_render_changes(backend, &buffer.list), "draw a page of blank glyphs twice");
    nk_ui_sdlr_get_stats(backend, &stats);
    CHECK(stats.atlas_glyphs == 1u && stats.changes_px == 0u, "a blank glyph leaves the page whole");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

static int test_a_centered_text_waits_for_its_width(void) {
    /* Without its width a centered text has no place: it is left out, never drawn half a text to
       the right and kept there (#5507). One that is not centered needs no width. */
    NkUiTextBackend text;
    Target target;
    NkUiSdlr *backend;
    NkUiSdlrStats stats;
    NkUiDrawBuffer buffer;
    int centered;
    memset(&text, 0, sizeof(text));
    text.measure = failing_measure;
    text.shape = failing_shape;
    text.raster = square_raster;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 64, 16), "open a render target");
    for (centered = 0; centered < 2; ++centered) {
        const NkUiPixelRect box = {0, 0, 64, 16};
        nk_ui_draw_buffer_reset(&buffer);
        CHECK(centered ? nk_ui_draw_add_text_centered(&buffer, box, "xxxx", 4, 0, 8, 0xFFFFFFFFu, 1u)
                       : nk_ui_draw_add_text(&buffer, box, "xxxx", 4, 0, 8, 0xFFFFFFFFu, 1u),
              "queue a text");
        backend = nk_ui_sdlr_create(target.renderer, &text);
        CHECK(backend != NULL, "create the backend");
        g_measure_fails = true;
        CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "draw without a width");
        g_measure_fails = false;
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.glyphs_drawn == (centered ? 0u : 4u), "only a centered text is left out");
        CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "draw the same page again");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.glyphs_drawn == 4u, "the text is there");
        CHECK(target_pixel(&target, centered ? 24 : 0, 10) == 0xFFFFFFFFu, "and in its place");
        CHECK(nk_ui_sdlr_render_changes(backend, &buffer.list), "and once more");
        nk_ui_sdlr_get_stats(backend, &stats);
        CHECK(stats.changes_px == 0u, "a page that is whole is kept");
        nk_ui_sdlr_destroy(backend);
    }
    nk_ui_draw_buffer_destroy(&buffer);
    target_close(&target);
    return 1;
}

static int test_geometry_failure_fails_the_render(void) {
    /* Geometry SDL cannot queue (here for want of memory) fails the render
       rather than reporting a frame that is missing it. */
    Target target;
    NkUiSdlr *backend;
    NkUiDrawBuffer buffer;
    bool rendered;
    int i;
    memset(&buffer, 0, sizeof(buffer));
    CHECK(target_open(&target, 16, 16), "open a render target");
    backend = nk_ui_sdlr_create(target.renderer, NULL);
    CHECK(backend != NULL, "create the backend");
    /* Enough neighbouring rounded rectangles that their one batch needs over a
       megabyte of SDL vertex data. */
    for (i = 0; i < 1000; ++i) {
        if (!nk_ui_draw_add_rect(&buffer, (NkUiRect){0.0f, 0.0f, 16.0f, 16.0f}, 1.0f, 4.0f,
                                 0xFF0000FFu, 1u)) {
            break;
        }
    }
    CHECK(i == 1000, "queue the rectangles");
    target_clear(&target, 0x000000FFu);
    g_fail_large_allocations = true;
    rendered = nk_ui_sdlr_render(backend, &buffer.list);
    g_fail_large_allocations = false;
    CHECK(!rendered, "geometry SDL refused fails the render");
    target_clear(&target, 0x000000FFu);
    CHECK(nk_ui_sdlr_render(backend, &buffer.list), "the next render succeeds");
    CHECK(target_pixel(&target, 8, 8) == 0xFF0000FFu, "and draws the rectangles");
    nk_ui_draw_buffer_destroy(&buffer);
    nk_ui_sdlr_destroy(backend);
    target_close(&target);
    return 1;
}

#if defined(_WIN32)
/* The SDL3_ttf.dll path in the folder of module (NULL: this executable), or "" when that
   folder cannot be named. */
static void ttf_beside_module(HMODULE module, char out[MAX_PATH + 32]) {
    DWORD n = GetModuleFileNameA(module, out, MAX_PATH);
    char *slash = n > 0 && n < MAX_PATH ? strrchr(out, '\\') : NULL;
    if (slash != NULL) {
        snprintf(slash + 1, (size_t)(MAX_PATH + 32) - (size_t)(slash + 1 - out), "SDL3_ttf.dll");
    } else {
        out[0] = '\0';
    }
}

/* A copy of SDL3_ttf.dll in the current folder (here a file that is no library at all) is
   never the one nk_ui_ttf_create loads: its Windows default is a full path, beside the
   executable or beside the SDL3.dll in use. A bare name would reach the current folder
   before PATH. The process first limits its library search as the player and title
   executables do, so the real SDL3_ttf.dll beside SDL3.dll must still load with its own
   imports from that folder. 1 passes, 0 fails, -1 when no SDL3_ttf.dll is in either default
   place (main's SKIP). */
static int planted_ttf_in_current_folder_is_ignored(void) {
    char temp[MAX_PATH], folder[MAX_PATH + 64], planted[MAX_PATH + 96], previous[MAX_PATH];
    char loaded[MAX_PATH] = "", reason[256], beside_sdl[MAX_PATH + 32] = "";
    char beside_exe[MAX_PATH + 32] = "";
    HMODULE module;
    NkUiTtf *ttf;
    FILE *file;
    DWORD length = GetTempPathA(MAX_PATH, temp);
    if (!SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_DEFAULT_DIRS)) {
        printf("FAIL cannot limit the library search as the player does (error %lu)\n",
               (unsigned long)GetLastError());
        return 0;
    }
    /* The two default places nk_ui_ttf_create tries: beside this executable, then beside
       the SDL3.dll in use. */
    ttf_beside_module(NULL, beside_exe);
    module = GetModuleHandleA("SDL3.dll");
    if (module != NULL) ttf_beside_module(module, beside_sdl);
    if (length == 0 || length >= MAX_PATH ||
        GetCurrentDirectoryA(MAX_PATH, previous) == 0) {
        printf("FAIL the planted-library check cannot name its folders\n");
        return 0;
    }
    snprintf(folder, sizeof(folder), "%snk_ttf_plant_%lu", temp,
             (unsigned long)GetCurrentProcessId());
    snprintf(planted, sizeof(planted), "%s\\SDL3_ttf.dll", folder);
    (void)CreateDirectoryA(folder, NULL);
    file = fopen(planted, "wb");
    if (file == NULL) {
        printf("FAIL cannot plant %s\n", planted);
        RemoveDirectoryA(folder);
        return 0;
    }
    fputs("MZ planted by test_nk_ui_sdlr: not a library\n", file);
    fclose(file);
    if (!SetCurrentDirectoryA(folder)) {
        printf("FAIL cannot enter %s\n", folder);
        DeleteFileA(planted);
        RemoveDirectoryA(folder);
        return 0;
    }
    ttf = nk_ui_ttf_create(NULL, 0);
    snprintf(reason, sizeof(reason), "%s", nk_ui_ttf_last_error());
    module = GetModuleHandleA("SDL3_ttf.dll");
    if (module != NULL) (void)GetModuleFileNameA(module, loaded, MAX_PATH);
    if (ttf != NULL) nk_ui_ttf_destroy(ttf);
    (void)SetCurrentDirectoryA(previous);
    DeleteFileA(planted);
    RemoveDirectoryA(folder);
    if (ttf == NULL) {
        const char *present = NULL;
        if (beside_exe[0] != '\0' && GetFileAttributesA(beside_exe) != INVALID_FILE_ATTRIBUTES) {
            present = beside_exe;
        } else if (beside_sdl[0] != '\0' &&
                   GetFileAttributesA(beside_sdl) != INVALID_FILE_ATTRIBUTES) {
            present = beside_sdl;
        }
        if (present == NULL) return -1;
        printf("FAIL %s exists but SDL3_ttf did not load with the library search limited "
               "(a planted copy taken instead, or its imports not found): %s\n", present, reason);
        return 0;
    }
    if (_strnicmp(loaded, folder, strlen(folder)) == 0) {
        printf("FAIL the SDL3_ttf.dll planted in the current folder was loaded: %s\n", loaded);
        return 0;
    }
    printf("PASS planted SDL3_ttf.dll in the current folder ignored (loaded %s)\n", loaded);
    return 1;
}
#endif

#if !defined(_WIN32)
/* Where nk_ui_ttf_create looks by default (#306): the soname beside the executable, then the
   bare soname. The folder SDL reports counts only as an absolute path; Android reports "./",
   the current folder, which must never come first. */
static int test_default_candidates_are_beside_the_executable_then_the_soname(void) {
    char out[NK_UI_TTF_CANDIDATE_MAX][NK_UI_TTF_CANDIDATE_LEN];
    size_t n = nk_ui_ttf_default_candidates("/opt/nk/bin/", out);
    CHECK(n == 2u, "an absolute folder gives two candidates");
    CHECK(strstr(out[0], "/opt/nk/bin/") == out[0] && strlen(out[0]) > strlen("/opt/nk/bin/"),
          "the first candidate is the soname in that folder");
    CHECK(strchr(out[1], '/') == NULL && strcmp(out[1], out[0] + strlen("/opt/nk/bin/")) == 0,
          "the second is the bare soname the dynamic linker searches for");
    n = nk_ui_ttf_default_candidates("./", out);
    CHECK(n == 1u && strchr(out[0], '/') == NULL, "a relative folder (Android) gives only the soname");
    n = nk_ui_ttf_default_candidates("", out);
    CHECK(n == 1u && strchr(out[0], '/') == NULL, "an empty folder gives only the soname");
    n = nk_ui_ttf_default_candidates(NULL, out);
    CHECK(n == 1u && strchr(out[0], '/') == NULL, "no folder gives only the soname");
    return 1;
}
#endif

static int test_availability(void) {
    CHECK(nk_ui_sdlr_available() && nk_ui_ttf_available(), "this build includes both halves");
    CHECK(nk_ui_sdlr_create(NULL, NULL) == NULL, "no renderer, no backend");
    CHECK(!nk_ui_ttf_add_font(NULL, 0, GUDEA_PATH), "add_font on NULL is refused");
    return 1;
}

int main(void) {
    static const char *const fixtures[] = {GUDEA_PATH, MPLUS_PATH};
    size_t i;
    int passed = 0;
    int total = 0;
    if (!wrap_sdl_allocator()) {
        printf("FAIL wrapping SDL's allocator: %s\n", SDL_GetError());
        return 1;
    }
    for (i = 0; i < sizeof(fixtures) / sizeof(fixtures[0]); ++i) {
        if (!file_exists(fixtures[i])) {
            printf("FAIL fixture font %s is missing (run from the repository root)\n", fixtures[i]);
            return 1;
        }
    }
#if defined(_WIN32)
    {
        int planted = planted_ttf_in_current_folder_is_ignored();
        if (planted == 0) return 1;
        if (planted < 0) {
            printf("SKIP planted-library check: no SDL3_ttf.dll beside this executable or "
                   "beside SDL3.dll\n");
        }
    }
#endif
#if !defined(_WIN32)
    /* No library is needed for this one, so it runs before the SKIP below. */
    if (!test_default_candidates_are_beside_the_executable_then_the_soname()) return 1;
    printf("PASS test_default_candidates_are_beside_the_executable_then_the_soname\n");
#endif
    /* Nor for the draw arithmetic. */
    if (!test_image_upload_size_arithmetic()) return 1;
    printf("PASS test_image_upload_size_arithmetic\n");
    g_ttf = nk_ui_ttf_create(NULL, 0);
    if (g_ttf == NULL) {
        printf("SKIP nk_ui_sdlr: SDL3_ttf is not usable here: %s\n", nk_ui_ttf_last_error());
        return EXIT_SKIP;
    }
    /* Use the Latin fixture for the current button label face too. */
    if (!nk_ui_ttf_add_font(g_ttf, 0, GUDEA_PATH) || !nk_ui_ttf_add_font(g_ttf, 1, MPLUS_PATH) ||
        !nk_ui_ttf_add_font(g_ttf, nk_ui_type(NK_UI_TYPE_LABEL, 0u).font, GUDEA_PATH) ||
        !nk_ui_ttf_set_fallback(g_ttf, 0, 1)) {
        printf("FAIL registering fixture fonts: %s\n", nk_ui_ttf_last_error());
        nk_ui_ttf_destroy(g_ttf);
        return 1;
    }
    /* A test that asked SDL for one allocation past the ceiling fails by name,
       whatever it checked itself (see OVERSIZE_ALLOCATION). */
#define RUN(test) \
    do { \
        size_t oversize_before = g_oversize_requests; \
        int ok; \
        g_oversize_largest = 0u; \
        ok = test(); \
        ++total; \
        if (g_oversize_requests != oversize_before) { \
            printf("FAIL %s: SDL was asked for %zu bytes in one allocation, past the %zu-byte " \
                   "ceiling: a draw bigger than its target (#3538)\n", \
                   #test, g_oversize_largest, OVERSIZE_ALLOCATION); \
            ++g_failures; \
        } else if (ok) { \
            ++passed; \
            printf("PASS %s\n", #test); \
        } \
    } while (0)
    RUN(test_availability);
    RUN(test_image_commands);
    RUN(test_ttf_measure_and_kerning);
    RUN(test_ttf_japanese_shaping);
    RUN(test_ttf_failed_fallback_is_tried_again);
    RUN(test_ttf_deferred_fallback);
    RUN(test_ttf_failures_are_reported);
    RUN(test_scissor_and_custom);
    RUN(test_rounded_corner_fringe);
    RUN(test_rounded_border_and_waves);
    RUN(test_snapshots_and_atlas);
    RUN(test_atlas_rebuild_on_scale_change);
    RUN(test_device_reset_recreates_textures);
    RUN(test_atlas_page_overflow);
    RUN(test_atlas_page_failure_is_reported);
    RUN(test_letter_spacing_counts_characters);
    RUN(test_command_clip_bounds_text);
    RUN(test_shape_count_is_clamped);
    RUN(test_image_shrinks_per_axis);
    RUN(test_tall_waves_fit_the_renderer);
    RUN(test_image_preserves_uncut_pixels);
    RUN(test_waves_preserve_uncut_pixels);
    RUN(test_oversized_image_is_cut_to_the_target);
    RUN(test_oversized_waves_are_cut_to_the_target);
    RUN(test_unbalanced_scissor_end_is_malformed);
    RUN(test_geometry_failure_fails_the_render);
    RUN(test_translucent_boxes_keep_their_colour);
    RUN(test_soft_edges_keep_their_colour);
    RUN(test_shapes_are_drawn_in_order);
    RUN(test_one_change_in_the_same_box_is_drawn);
    RUN(test_an_image_left_out_is_tried_again);
    RUN(test_a_text_left_out_is_tried_again);
    RUN(test_a_text_without_glyphs_is_drawn_once);
    RUN(test_a_glyph_left_out_is_tried_again);
    RUN(test_a_centered_text_waits_for_its_width);
    RUN(test_changes_leave_the_pixels_of_a_whole_draw);
#undef RUN
    nk_ui_ttf_destroy(g_ttf);
    if (g_oversize_requests != 0u && g_failures == 0) {
        printf("FAIL SDL was asked %zu time(s), outside any test, for one allocation past the "
               "%zu-byte ceiling\n", g_oversize_requests, OVERSIZE_ALLOCATION);
        ++g_failures;
    }
    printf("nk_ui_sdlr: %d of %d tests passed\n", passed, total);
    return g_failures == 0 && passed == total ? 0 : 1;
}

#endif
