/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace_ui_selftest.c - Ace Mode's in-game UI (ace_ui.c), with synthetic frames only.
 *
 *   layout  CPU only: the readout, the launch notice and the keyboard at the overlay's window
 *           sizes and two ultrawide windows: every element inside the window and its 16 px safe
 *           area, the two chips apart, the keyboard under them; an empty frame draws nothing.
 *           The render notice (#2151) at those sizes and at small and scaled windows: at the
 *           bottom left, inside the safe area, its words inside it, under the top chips, and
 *           out of the keyboard's way; alone in an authentic run's frame it is wanted.
 *           The launch notice with every part on (ace_every_part_line, so a part added to the
 *           key table is in it): at every window and display scale every word of every part
 *           is drawn, whole items on each line, inside the chip and the safe area, with no
 *           ellipsis; the keyboard or a list past the chip's lines ends in "and N more".
 *           Online play's refusal, a message of three lines, in the launcher's fonts: every
 *           word of it in the toast, on two lines over the keyboard and the save list, and the
 *           keyboard or a dialog whole under it.
 *           The slowed-logic warning at every one of those windows and scales: under the
 *           readout, left-aligned with it and apart from it (it once sat under the readout's
 *           chip), its words whole, clear of the launch notice, the keyboard and the render
 *           notice; alone, in the top-left corner.
 *           The message dialog and the save list (#3389) at those windows and scales: the panel
 *           in the middle of the window inside the safe area, the message's lines and the
 *           buttons inside it, Yes beside No, at most ACE_UI_DIALOG_LINES lines with every
 *           character of a message that has no spaces kept; the list's rows under one another
 *           inside the panel, the cursor's row among them wherever the cursor is; a title too
 *           long for its row drawn as a whole-character prefix and the three bytes of an
 *           ellipsis, nothing else; a list whose question is up shows the question; a closed
 *           dialog draws nothing. Long and empty messages (#5931): 12 lines show whole, 60 lines
 *           and a long text without spaces scroll with every character shown once on the way,
 *           a question without text shows its two buttons, and with every chip on the question
 *           and its buttons keep their place while the chips give way.
 *   gpu     on a headless Vulkan device: the pass loads an image cleared to one colour, draws
 *           the chips and the keyboard over it, and leaves every other pixel as it was. The
 *           image is written to <dir>/ace_ui_selftest.ppm for review. Then the render notice
 *           alone, as an authentic run draws it: its chip at the bottom left and every other
 *           pixel the frame's (<dir>/ace_ui_selftest_notice.ppm). Then the readout with the
 *           slowed-logic warning under it (<dir>/ace_ui_selftest_logic.ppm). Then the launch notice with
 *           every part on (<dir>/ace_ui_selftest_every_part.ppm). Then the player's notification
 *           toast (an achievement unlocked) at 1280x720 and 960x540, each at 100% and 150%
 *           display scale (<dir>/ace_ui_selftest_toast_<w>x<h>_<scale>.ppm). Then the message
 *           dialog, an error dialog, the save list and its delete question, each over the dimmed
 *           frame (<dir>/ace_ui_selftest_dialog_<name>.ppm). Exit 77 without Vulkan.
 *
 * Built twice. With ACE_UI_SELFTEST_S1 it is linked from ace_ui.c, osk_overlay.c, the dialogs'
 * models (msgdialog_overlay.c, dialog_ui.c), nk_ui and its
 * Vulkan backend alone: a reference from the UI pass to anything of the runtime fails that link
 * (invariant S1). The build that runs adds ace.c, which only this test's every-part cells read.
 * With --fonts <player folder> and SDL3_ttf the GPU frames and the every-part layout use the
 * launcher's fonts as well as block glyphs.
 */
#define VK_NO_PROTOTYPES 1
#include "ace_ui.h"
#if !defined(ACE_UI_SELFTEST_S1)
#include "../ace.h"
#include "../nk_port.h"
#endif

#include "../../core/nk_shared_helpers.h" /* the words of the toast over a refused room */
#include "nk_ui_draw.h"
#include "nk_ui_theme.h"
#include "nk_ui_image.h"
#if defined(NK_UI_WITH_SDL_TTF)
#include "backend/nk_ui_sdlr.h"
#endif

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int s_fail;

#define CHECK(cond, ...) do { \
        if (!(cond)) { s_fail++; fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
                       fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } \
    } while (0)

/* ---- a block-glyph text backend: 8 px advance, 16 px line ---------------------------------- */

static uint8_t s_glyph[16 * 8];

static NkUiTextSize text_measure(void *user, int font, int px, const char *s, size_t n) {
    NkUiTextSize size;
    (void)user; (void)font; (void)s;
    size.width = (float)n * (float)px * 0.55f;
    size.height = (float)px * 1.25f;
    size.baseline = (float)px;
    return size;
}

static int text_shape(void *user, int font, int px, const char *s, size_t n, NkUiGlyph *out, int max) {
    int i;
    (void)user; (void)font;
    for (i = 0; i < max && (size_t)i < n; ++i) {
        memset(&out[i], 0, sizeof(out[i]));
        out[i].glyph = (uint8_t)s[i];
        out[i].codepoint = (uint8_t)s[i];
        out[i].text_index = (uint32_t)i;
        out[i].x = (float)i * (float)px * 0.55f;
        out[i].advance_x = (float)px * 0.55f;
    }
    return i;
}

static bool text_raster(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    (void)user; (void)font; (void)px;
    memset(out, 0, sizeof(*out));
    if (glyph == ' ') return false;
    memset(s_glyph, 0xFF, sizeof(s_glyph));
    out->pixels = s_glyph;
    out->width = 6;
    out->height = 10;
    out->pitch = 8;
    out->bearing_y = 10;
    out->advance_x = 7.0f;
    return true;
}

static const NkUiTextBackend k_blocks = {NULL, text_measure, text_shape, text_raster, NULL};

/* The block glyphs with one character the text engine cannot rasterise (#3507), and, with
 * s_refused_box, without the box that stands for such a character (its first byte, as this
 * backend shapes a glyph a byte). */
static char s_refused;
static int s_refused_box;
static bool text_raster_refusing(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    if (glyph == (uint32_t)(unsigned char)s_refused || (s_refused_box && glyph == 0xE2u)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return text_raster(user, font, px, glyph, out);
}
static const NkUiTextBackend k_blocks_refusing = {NULL, text_measure, text_shape, text_raster_refusing, NULL};

/* The same glyphs measured as a shaping font measures: a run shaped whole comes out wider than
 * its words measured one by one (here a twelfth of the type size for every eight bytes of a run).
 * A line the layout engine wrapped is sized from its words, so the backend's clip to the run's
 * box would cut its end; the render notice's lines must each be one run, measured whole. */
static NkUiTextSize text_measure_shaped(void *user, int font, int px, const char *s, size_t n) {
    NkUiTextSize size = text_measure(user, font, px, s, n);
    size.width += (float)(n / 8u) * (float)px / 12.0f;
    return size;
}

static const NkUiTextBackend k_shaped = {NULL, text_measure_shaped, text_shape, text_raster, NULL};

/* ---- frames ---------------------------------------------------------------------------------- */

static OskOverlay s_keyboard;

static void keyboard_open(void) {
    static const uint16_t desc[] = {'Y','o','u','r',' ','n','a','m','e',0};
    static const uint16_t initial[] = {'A','c','e',0};
    osk_overlay_reset(&s_keyboard);
    osk_overlay_open(&s_keyboard, desc, initial, 16, 0u);
}

/* The render notice as gui.c words it (render_notice_words, #2151): the longer of its two texts. */
static const char k_host_head[] = "Drawn in software";
static const char k_host_words[] =
    "The GPU renderer did not start, so the game is drawn in software and may run "
    "slower. Updating the graphics driver may help.";
static const char k_host_hint[] = "Esc or Guide opens the menu and hides this";

static AceUiFrame frame_full(int w, int h, float scale) {
    AceUiFrame f;
    memset(&f, 0, sizeof(f));
    f.pixel_w = w;
    f.pixel_h = h;
    f.display_scale = scale;
    f.now_s = 1.0;
    f.reduce_motion = 1;
    f.notice_head = "Enhanced";
    f.notice ="16x filtering \xC2\xB7 crisp keyboard \xC2\xB7 speed readout";
    f.notice_alpha = 1.0f;
    f.readout = "\xE2\x96\xB2 87%  26 FPS  DEVICE LIMITED";
    f.readout_warning = 1;
    f.keyboard = &s_keyboard;
    return f;
}

/* The union of the bounds of every command an element drew, in device px; 0 when it drew none. */
static int element_bounds(const NkUiDrawList *list, NkUiId id, int out[4]) {
    int found = 0;
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->element_id != id || c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END)
            continue;
        if (!found) { memcpy(out, c->bounds, sizeof(int) * 4u); found = 1; continue; }
        if (c->bounds[0] < out[0]) out[0] = c->bounds[0];
        if (c->bounds[1] < out[1]) out[1] = c->bounds[1];
        if (c->bounds[2] > out[2]) out[2] = c->bounds[2];
        if (c->bounds[3] > out[3]) out[3] = c->bounds[3];
    }
    return found;
}

static const NkUiDrawList *build(NkUi *ui, const AceUiFrame *f, float *density) {
    NkUiViewport vp;
    ace_ui_viewport(f, &vp);
    *density = nk_ui_scale_for_viewport(&vp).density;
    nk_ui_set_viewport(ui, &vp);
    nk_ui_begin(ui, f->now_s);
    ace_ui_layout(ui, f);
    return nk_ui_end(ui);
}

/* A chip's words as the list draws them, from the `count` line ids at `first`: the union of
 * their lines' bounds, the lines joined by single spaces (a no-break space read as a space), and
 * how many lines there are. Every line must be a run no wider, measured whole by `text`, than the
 * box it is clipped to, under the line before it. */
static int chip_words(const NkUiDrawList *list, NkUiId first, int count, const char *what,
                      const NkUiTextBackend *text, int bounds[4], char *joined, size_t cap, int w, int h) {
    int lines = 0;
    size_t used = 0;
    joined[0] = '\0';
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id < first || c->element_id >= first + (NkUiId)count)
            continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        const float whole = text->measure(text->user, run->font, run->size_px, run->text, run->length).width;
        CHECK(whole <= (float)(c->bounds[2] - c->bounds[0]) + 1.0f,
              "%dx%d: line %d of the %s is %.1f px shaped whole in a %d px box: its end "
              "would be clipped", w, h, lines, what, (double)whole, c->bounds[2] - c->bounds[0]);
        CHECK(!lines || c->bounds[1] >= bounds[3], "%dx%d: line %d of the %s overlaps the line above",
              w, h, lines, what);
        if (!lines) memcpy(bounds, c->bounds, sizeof(int) * 4u);
        if (c->bounds[0] < bounds[0]) bounds[0] = c->bounds[0];
        if (c->bounds[1] < bounds[1]) bounds[1] = c->bounds[1];
        if (c->bounds[2] > bounds[2]) bounds[2] = c->bounds[2];
        if (c->bounds[3] > bounds[3]) bounds[3] = c->bounds[3];
        if (lines && used + 1u < cap) joined[used++] = ' ';
        for (size_t k = 0; k < run->length && used + 1u < cap; k++) {
            if ((unsigned char)run->text[k] == 0xC2u && k + 1u < run->length &&
                (unsigned char)run->text[k + 1u] == 0xA0u) {
                joined[used++] = ' ';
                k++;
            } else {
                joined[used++] = run->text[k];
            }
        }
        joined[used] = '\0';
        lines++;
    }
    return lines;
}

static int host_words(const NkUiDrawList *list, int bounds[4], char *joined, size_t cap, int w, int h) {
    return chip_words(list, ACE_UI_ID_HOST_NOTICE_TEXT, ACE_UI_HOST_NOTICE_LINES, "render notice",
                      &k_shaped, bounds, joined, cap, w, h);
}

/* ---- layout ---------------------------------------------------------------------------------- */

/* Check against the painter's own key caps, including the five double-width
 * actions. Padding belongs to no key, even at a fractional display scale. */
static void check_keyboard_hits(const NkUiDrawList *list, int w, int h) {
    OskHitMap hits;
    ace_ui_keyboard_hits(&hits, list, w, h);
    OskCell cells[OSK_OVERLAY_CELLS];
    const int n = osk_overlay_cells(&s_keyboard, cells, OSK_OVERLAY_CELLS);
    int wide = 0;
    for (int i = 0; i < n; i++) {
        int r[4];
        const int found = element_bounds(list, ACE_UI_ID_KEYBOARD_KEYS + 2u * (NkUiId)i, r);
        CHECK(found, "%dx%d: missing key %d", w, h, i);
        if (!found) continue;
        const double x = (r[0] + r[2]) * 0.5, y = (r[1] + r[3]) * 0.5;
        CHECK(osk_hit_cell(&hits, x, y) == i && osk_hit_cell(&hits, r[0], r[1]) == i &&
              osk_hit_cell(&hits, r[2] - 0.25, r[3] - 0.25) == i,
              "%dx%d: centre or inside edge missed key %d", w, h, i);
        CHECK(osk_hit_cell(&hits, r[0] - 0.25, y) == -1 && osk_hit_cell(&hits, r[2], y) == -1 &&
              osk_hit_cell(&hits, x, r[1] - 0.25) == -1 && osk_hit_cell(&hits, x, r[3]) == -1,
              "%dx%d: padding around key %d registered a tap", w, h, i);
        if (cells[i].span > 1) {
            wide++;
            CHECK(osk_hit_cell(&hits, (r[0] + x) * 0.5, y) == i &&
                  osk_hit_cell(&hits, (r[2] + x) * 0.5, y) == i,
                  "%dx%d: a half of wide key %d was missed", w, h, i);
        }
    }
    CHECK(n == OSK_OVERLAY_CELLS && wide == 5, "%dx%d: incomplete keyboard", w, h);
}

static void check_key_clipping(void) {
    const NkUiId base = ACE_UI_ID_KEYBOARD_KEYS;
    NkUiDrawCmd cmd[] = {
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = base, .count = 6,
          .bounds = {-10, -8, 32, 40}, .clip = {-4, 5, 28, 38} },
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = base + 2, .count = 6,
          .bounds = {32, 0, 48, 12}, .clip = {32, 0, 48, 12} },
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = base + 4, .count = 6,
          .bounds = {0, 0, 20, 10}, .clip = {3, 0, 3, 10} },
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = base + 1, .count = 6, .clip = {0, 0, 30, 30} },
        { .kind = NK_UI_DRAW_BORDER, .element_id = base + 6, .count = 6, .clip = {0, 0, 30, 30} },
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = ACE_UI_ID_NOTICE, .count = 6, .clip = {0, 0, 30, 30} },
        { .kind = NK_UI_DRAW_RECTANGLE, .element_id = base + 8, .clip = {0, 0, 30, 30} }
    };
    const NkUiDrawList list = { .cmd = cmd, .ncmd = sizeof(cmd) / sizeof(cmd[0]) };
    OskHitMap hits, expected = { .cell = {{0, 5, 28, 30}} };
    memset(&hits, 1, sizeof(hits));
    ace_ui_keyboard_hits(&hits, &list, 30, 30);
    CHECK(memcmp(&hits, &expected, sizeof(hits)) == 0, "key clips, framebuffer or unrelated draws");
    AceUiFrame f = frame_full(30, 30, 1.0f);
    f.keyboard_hits = &hits;
    CHECK(!ace_ui_record(NULL, NULL, &f, NULL, NULL) && osk_hit_cell(&hits, 12, 12) == -1,
          "a failed recording left a stale key");
    DialogHitMap dialog = { .question = 5, .rows = 9, .button = {{0, 0, 30, 30}} };
    f.dialog_hits = &dialog;
    CHECK(!ace_ui_record(NULL, NULL, &f, NULL, NULL) && !dialog.question && !dialog.rows &&
          dialog_hit_target(&dialog, 12, 12) == DIALOG_TAP_NONE, "a failed recording left a stale button");
}

static void cell_layout(void) {
    check_key_clipping();
    static const struct { int w, h; float scale; } sizes[] = {
        /* the overlay's three, a 1x and a 2x game window, 720p, and two ultrawide windows */
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f},
        {960, 544, 1.0f}, {1280, 720, 1.0f}, {2560, 1080, 1.0f}, {5120, 1440, 2.0f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_blocks;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create");
    if (!ui) return;
    keyboard_open();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        AceUiFrame f = frame_full(sizes[s].w, sizes[s].h, sizes[s].scale);
        float density = 1.0f;
        const NkUiDrawList *list = build(ui, &f, &density);
        CHECK(list != NULL, "%dx%d: the frame was dropped", f.pixel_w, f.pixel_h);
        if (!list) continue;
        int readout[4] = { 0, 0, 0, 0 }, notice[4] = { 0, 0, 0, 0 }, keys[4] = { 0, 0, 0, 0 };
        int safe = (int)(16.0f * density) - 1;
        const int has_readout = element_bounds(list, ACE_UI_ID_READOUT, readout);
        const int has_notice = element_bounds(list, ACE_UI_ID_NOTICE, notice);
        const int has_keys = element_bounds(list, ACE_UI_ID_KEYBOARD, keys);
        CHECK(has_readout, "%dx%d: no readout", f.pixel_w, f.pixel_h);
        CHECK(has_notice, "%dx%d: no notice", f.pixel_w, f.pixel_h);
        CHECK(has_keys, "%dx%d: no keyboard", f.pixel_w, f.pixel_h);
        check_keyboard_hits(list, f.pixel_w, f.pixel_h);
        /* No element draws outside the window. */
        for (uint32_t i = 0; i < list->ncmd; i++) {
            const NkUiDrawCmd *c = &list->cmd[i];
            if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
            CHECK(c->bounds[0] >= 0 && c->bounds[1] >= 0 && c->bounds[2] <= f.pixel_w &&
                  c->bounds[3] <= f.pixel_h, "%dx%d: command %u outside the window", f.pixel_w,
                  f.pixel_h, i);
        }
        /* The checks below compare the three rectangles: without one of them they have nothing to read. */
        if (!has_readout || !has_notice || !has_keys) continue;
        const int *rects[3] = { readout, notice, keys };
        for (int r = 0; r < 3; r++) {
            CHECK(rects[r][0] >= safe && rects[r][1] >= safe && rects[r][2] <= f.pixel_w - safe &&
                  rects[r][3] <= f.pixel_h - safe,
                  "%dx%d: element %d (%d,%d)-(%d,%d) leaves the safe area", f.pixel_w, f.pixel_h, r,
                  rects[r][0], rects[r][1], rects[r][2], rects[r][3]);
        }
        CHECK(readout[2] < notice[0], "%dx%d: the chips overlap", f.pixel_w, f.pixel_h);
        CHECK(readout[0] < f.pixel_w / 2 && notice[2] > f.pixel_w / 2,
              "%dx%d: readout top left, notice top right", f.pixel_w, f.pixel_h);
        CHECK(keys[1] >= readout[3] && keys[1] >= notice[3], "%dx%d: the keyboard covers a chip",
              f.pixel_w, f.pixel_h);
    }
    /* The render notice (#2151) at the sizes above and at small and scaled windows (a 1x game
     * window at 200% and 150% display scale, a window smaller than the game's, a tall one): at
     * the bottom left, inside the safe area, under the top chips, its words wrapped inside it;
     * the open keyboard takes its place. It is laid out twice: beside Ace Mode's chips, and
     * alone, as an authentic run's frame holds it. */
    static const struct { int w, h; float scale; } host_sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f},
        {960, 544, 1.0f}, {1280, 720, 1.0f}, {2560, 1080, 1.0f}, {5120, 1440, 2.0f},
        {480, 272, 2.0f}, {720, 408, 1.5f}, {320, 180, 1.0f}, {640, 1136, 1.0f},
        {3840, 2160, 2.0f},
    };
    config.text = &k_shaped;
    NkUi *shaped = nk_ui_create(&config);
    CHECK(shaped != NULL, "nk_ui_create (shaped text)");
    for (size_t s = 0; shaped && s < sizeof(host_sizes) / sizeof(host_sizes[0]); s++) {
        for (int alone = 0; alone < 2; alone++) {
            AceUiFrame f = frame_full(host_sizes[s].w, host_sizes[s].h, host_sizes[s].scale);
            f.keyboard = NULL;
            if (alone) {
                f.readout = NULL;
                f.notice = NULL;
            }
            f.host_notice_head = k_host_head;
            f.host_notice = k_host_words;
            f.host_notice_hint = k_host_hint;
            float density = 1.0f;
            const NkUiDrawList *list = build(shaped, &f, &density);
            CHECK(list != NULL, "%dx%d host: the frame was dropped", f.pixel_w, f.pixel_h);
            if (!list) continue;
            int readout[4] = {0, 0, 0, 0}, notice[4] = {0, 0, 0, 0}, host[4] = {0, 0, 0, 0},
                head[4] = {0, 0, 0, 0}, text[4] = {0, 0, 0, 0}, hint[4] = {0, 0, 0, 0};
            char joined[512];
            int safe = (int)(16.0f * density) - 1;
            CHECK(element_bounds(list, ACE_UI_ID_HOST_NOTICE, host), "%dx%d: no render notice",
                  f.pixel_w, f.pixel_h);
            const int lines = host_words(list, text, joined, sizeof(joined), f.pixel_w, f.pixel_h);
            CHECK(element_bounds(list, ACE_UI_ID_HOST_NOTICE_HEAD, head) && lines >= 1 &&
                  element_bounds(list, ACE_UI_ID_HOST_NOTICE_HINT, hint),
                  "%dx%d: the render notice lacks its heading, words or hint", f.pixel_w, f.pixel_h);
            /* Every word is there, on two or three lines: nothing was cut or ended in an ellipsis. */
            CHECK(lines >= 2 && lines <= ACE_UI_HOST_NOTICE_LINES && strcmp(joined, k_host_words) == 0,
                  "%dx%d: the render notice's %d line(s) read \"%s\"", f.pixel_w, f.pixel_h, lines,
                  joined);
            CHECK(host[0] >= safe && host[1] >= safe && host[2] <= f.pixel_w - safe &&
                  host[3] <= f.pixel_h - safe, "%dx%d: the render notice (%d,%d)-(%d,%d) leaves the "
                  "safe area", f.pixel_w, f.pixel_h, host[0], host[1], host[2], host[3]);
            CHECK(host[0] < f.pixel_w / 2 && host[3] > f.pixel_h / 2 && host[3] >= f.pixel_h - safe - 4,
                  "%dx%d: the render notice is not at the bottom left", f.pixel_w, f.pixel_h);
            CHECK(head[0] >= host[0] && head[2] <= host[2] && head[1] >= host[1] &&
                  text[0] >= host[0] && text[2] <= host[2] && text[1] >= head[3] &&
                  hint[0] >= host[0] && hint[2] <= host[2] && hint[1] >= text[3] && hint[3] <= host[3],
                  "%dx%d: the heading, words and hint are not one under the other inside the render "
                  "notice", f.pixel_w, f.pixel_h);
            if (alone) {
                CHECK(!element_bounds(list, ACE_UI_ID_READOUT, readout) &&
                      !element_bounds(list, ACE_UI_ID_NOTICE, notice),
                      "%dx%d: an authentic frame drew an Ace chip", f.pixel_w, f.pixel_h);
            } else {
                CHECK(element_bounds(list, ACE_UI_ID_READOUT, readout) &&
                      element_bounds(list, ACE_UI_ID_NOTICE, notice), "%dx%d host: no top chips",
                      f.pixel_w, f.pixel_h);
                CHECK(host[1] >= readout[3] && host[1] >= notice[3],
                      "%dx%d: the render notice covers a chip", f.pixel_w, f.pixel_h);
            }
            for (uint32_t i = 0; i < list->ncmd; i++) {
                const NkUiDrawCmd *c = &list->cmd[i];
                if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
                CHECK(c->bounds[0] >= 0 && c->bounds[1] >= 0 && c->bounds[2] <= f.pixel_w &&
                      c->bounds[3] <= f.pixel_h, "%dx%d host: command %u outside the window",
                      f.pixel_w, f.pixel_h, i);
            }
            f.keyboard = &s_keyboard;
            list = build(shaped, &f, &density);
            CHECK(list && !element_bounds(list, ACE_UI_ID_HOST_NOTICE, host) &&
                  element_bounds(list, ACE_UI_ID_KEYBOARD, host),
                  "%dx%d: the render notice did not step aside for the keyboard", f.pixel_w, f.pixel_h);
        }
    }
    /* Words too long for three lines end in an ellipsis on the third; nothing spills out. */
    if (shaped) {
        static const char k_long[] =
            "one two three four five six seven eight nine ten eleven twelve thirteen fourteen "
            "fifteen sixteen seventeen eighteen nineteen twenty twenty-one twenty-two twenty-three "
            "twenty-four twenty-five twenty-six twenty-seven twenty-eight twenty-nine thirty "
            "thirty-one thirty-two thirty-three thirty-four thirty-five thirty-six thirty-seven";
        AceUiFrame f = frame_full(960, 544, 1.0f);
        f.keyboard = NULL;
        f.host_notice_head = k_host_head;
        f.host_notice = k_long;
        f.host_notice_hint = k_host_hint;
        float density = 1.0f;
        int host[4] = {0, 0, 0, 0}, text[4] = {0, 0, 0, 0};
        char joined[512];
        const NkUiDrawList *list = build(shaped, &f, &density);
        CHECK(list && element_bounds(list, ACE_UI_ID_HOST_NOTICE, host), "long words: no render notice");
        if (list) {
            const int lines = host_words(list, text, joined, sizeof(joined), f.pixel_w, f.pixel_h);
            const size_t n = strlen(joined);
            CHECK(lines == ACE_UI_HOST_NOTICE_LINES && n > 3u && strcmp(joined + n - 3u, "\xE2\x80\xA6") == 0 &&
                  strncmp(joined, k_long, n - 3u) == 0,
                  "long words: %d line(s) read \"%s\"", lines, joined);
            CHECK(text[0] >= host[0] && text[2] <= host[2] && text[3] <= host[3],
                  "long words: the lines leave the render notice");
        }
        nk_ui_destroy(shaped);
    }
    /* Nothing to show: no frame is wanted, and a hidden notice draws nothing. */
    AceUiFrame empty;
    memset(&empty, 0, sizeof(empty));
    empty.pixel_w = 960;
    empty.pixel_h = 544;
    empty.display_scale = 1.0f;
    CHECK(!ace_ui_frame_wants(&empty), "an empty frame is wanted");
    empty.notice = "16x filtering";
    empty.notice_alpha = 0.0f;
    CHECK(!ace_ui_frame_wants(&empty), "a faded-out notice is wanted");
    empty.notice_alpha = 0.5f;
    CHECK(ace_ui_frame_wants(&empty), "a notice half faded in is not wanted");
    osk_overlay_reset(&s_keyboard);
    AceUiFrame closed = frame_full(960, 544, 1.0f);
    closed.readout = NULL;
    closed.notice = NULL;
    CHECK(!ace_ui_frame_wants(&closed), "a closed keyboard is wanted");
    /* An authentic run's frame holds the render notice alone: wanted then, and only then. */
    empty.notice = NULL;
    empty.host_notice_head = k_host_head;
    empty.host_notice_hint = k_host_hint;
    CHECK(!ace_ui_frame_wants(&empty), "a render notice with no words is wanted");
    empty.host_notice = "";
    CHECK(!ace_ui_frame_wants(&empty), "an empty render notice is wanted");
    empty.host_notice = k_host_words;
    CHECK(ace_ui_frame_wants(&empty), "the render notice alone is not wanted");
    empty.host_notice = NULL;
    empty.host_toast_head = "Host notification";
    empty.host_toast = "Achievement unlocked: Five";
    empty.host_toast_alpha = 1.0f;
    CHECK(ace_ui_frame_wants(&empty), "a host notification toast is not wanted");
    AceUiFrame toast = frame_full(960, 544, 1.0f);
    toast.readout = NULL;
    toast.notice = NULL;
    toast.keyboard = NULL;
    toast.host_toast_head = "Host notification";
    toast.host_toast = "Achievement unlocked: Five";
    toast.host_toast_alpha = 1.0f;
    float toast_density = 1.0f;
    const NkUiDrawList *toast_list = build(ui, &toast, &toast_density);
    int toast_bounds[4];
    CHECK(toast_list && element_bounds(toast_list, ACE_UI_ID_HOST_TOAST, toast_bounds) &&
              toast_bounds[0] >= 0 && toast_bounds[2] <= toast.pixel_w &&
              toast_bounds[1] >= 0 && toast_bounds[3] <= toast.pixel_h,
          "a host notification toast is drawn within the game window");
    nk_ui_destroy(ui);
}

/* ---- the slowed-logic warning under the readout ------------------------------------------------ */

static const char k_logic[] = "60 FPS logic: 52/60 - SLOWED";

static int rects_meet(const int a[4], const int b[4]) {
    return a[0] < b[2] && b[0] < a[2] && a[1] < b[3] && b[1] < a[3];
}

/* One frame's warning: its chip at the top left inside the safe area, under the readout when one
 * shows and left-aligned with it, its words whole inside it, and clear of every other element. */
static void logic_check(const NkUiDrawList *list, const AceUiFrame *f, float density, const char *what) {
    const int w = f->pixel_w, h = f->pixel_h;
    const double scale = (double)f->display_scale;
    const int safe = (int)(16.0f * density) - 1;
    int logic[4], words[4], other[4];
    CHECK(element_bounds(list, ACE_UI_ID_LOGIC, logic) && element_bounds(list, ACE_UI_ID_LOGIC_TEXT, words),
          "%s %dx%d@%.2f: no slowed-logic warning", what, w, h, scale);
    if (!element_bounds(list, ACE_UI_ID_LOGIC, logic) || !element_bounds(list, ACE_UI_ID_LOGIC_TEXT, words))
        return;
    CHECK(logic[0] >= safe && logic[1] >= safe && logic[2] <= w - safe && logic[3] <= h - safe &&
          logic[0] < w / 2, "%s %dx%d@%.2f: the warning (%d,%d)-(%d,%d) is not at the left inside the safe area",
          what, w, h, scale, logic[0], logic[1], logic[2], logic[3]);
    CHECK(words[0] >= logic[0] && words[1] >= logic[1] && words[2] <= logic[2] && words[3] <= logic[3],
          "%s %dx%d@%.2f: the warning's words leave its chip", what, w, h, scale);
    int runs = 0;
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id != ACE_UI_ID_LOGIC_TEXT) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        char read[sizeof(k_logic) + 16];
        size_t used = 0;
        for (size_t k = 0; k < run->length && used + 1u < sizeof(read); k++) {
            const int nbsp = (unsigned char)run->text[k] == 0xC2u && k + 1u < run->length &&
                             (unsigned char)run->text[k + 1u] == 0xA0u;
            read[used++] = nbsp ? ' ' : run->text[k];
            k += (size_t)nbsp;
        }
        read[used] = '\0';
        CHECK(strcmp(read, k_logic) == 0, "%s %dx%d@%.2f: the warning reads \"%s\"", what, w, h, scale, read);
        runs++;
    }
    CHECK(runs == 1, "%s %dx%d@%.2f: the warning is %d runs", what, w, h, scale, runs);
    if (f->readout) {
        /* The bug: the warning drawn where the readout is, under its chip. */
        CHECK(element_bounds(list, ACE_UI_ID_READOUT, other) && !rects_meet(logic, other) &&
              logic[1] >= other[3] && logic[0] == other[0],
              "%s %dx%d@%.2f: the warning (%d,%d)-(%d,%d) is not under the readout (%d,%d)-(%d,%d)", what, w, h,
              scale, logic[0], logic[1], logic[2], logic[3], other[0], other[1], other[2], other[3]);
    } else {
        CHECK(logic[0] <= safe + 2 && logic[1] <= safe + 2, "%s %dx%d@%.2f: alone, the warning (%d,%d) is not "
              "in the top-left corner", what, w, h, scale, logic[0], logic[1]);
    }
    static const NkUiId others[] = { ACE_UI_ID_NOTICE, ACE_UI_ID_KEYBOARD, ACE_UI_ID_HOST_NOTICE };
    static const char *const names[] = { "launch notice", "keyboard", "render notice" };
    for (size_t o = 0; o < sizeof(others) / sizeof(others[0]); o++)
        if (element_bounds(list, others[o], other))
            CHECK(!rects_meet(logic, other), "%s %dx%d@%.2f: the warning (%d,%d)-(%d,%d) meets the %s "
                  "(%d,%d)-(%d,%d)", what, w, h, scale, logic[0], logic[1], logic[2], logic[3], names[o],
                  other[0], other[1], other[2], other[3]);
    if (element_bounds(list, ACE_UI_ID_KEYBOARD, other))
        CHECK(other[1] >= logic[3], "%s %dx%d@%.2f: the keyboard covers the warning", what, w, h, scale);
    if (element_bounds(list, ACE_UI_ID_HOST_NOTICE, other))
        CHECK(other[1] >= logic[3], "%s %dx%d@%.2f: the render notice covers the warning", what, w, h, scale);
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
        CHECK(c->bounds[0] >= 0 && c->bounds[1] >= 0 && c->bounds[2] <= w && c->bounds[3] <= h,
              "%s %dx%d@%.2f: command %u outside the window", what, w, h, scale, i);
    }
}

/* Every window and display scale the cells here use, each with the warning beside the readout
 * and the launch notice, over the keyboard, over the render notice, and alone. */
static void cell_logic_notice(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f}, {960, 544, 1.0f},
        {1280, 720, 1.0f}, {2560, 1080, 1.0f}, {5120, 1440, 2.0f}, {480, 272, 2.0f}, {720, 408, 1.5f},
        {320, 180, 1.0f}, {640, 1136, 1.0f}, {3840, 2160, 2.0f},
        {960, 540, 1.0f}, {960, 540, 1.25f}, {960, 540, 1.5f}, {960, 540, 2.0f},
        {1280, 720, 1.25f}, {1280, 720, 1.5f}, {1280, 720, 2.0f},
        {1920, 1080, 1.0f}, {1920, 1080, 1.25f}, {1920, 1080, 1.5f}, {1920, 1080, 2.0f},
    };
    static const char *const variants[] = { "with the keyboard", "over the render notice", "with the chips",
                                            "alone" };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (warning)");
    if (!ui) return;
    keyboard_open();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (size_t v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
            AceUiFrame f = frame_full(sizes[s].w, sizes[s].h, sizes[s].scale);
            f.logic_notice = k_logic;
            if (v != 0) f.keyboard = NULL;
            if (v == 1) {
                f.host_notice_head = k_host_head;
                f.host_notice = k_host_words;
                f.host_notice_hint = k_host_hint;
            }
            if (v == 3) {
                f.readout = NULL;
                f.notice = NULL;
            }
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            CHECK(list != NULL, "warning %s %dx%d: the frame was dropped", variants[v], f.pixel_w, f.pixel_h);
            if (list) logic_check(list, &f, density, variants[v]);
        }
    }
    AceUiFrame alone;
    memset(&alone, 0, sizeof(alone));
    alone.pixel_w = 960;
    alone.pixel_h = 544;
    alone.display_scale = 1.0f;
    alone.logic_notice = k_logic;
    CHECK(ace_ui_frame_wants(&alone), "the warning alone is not wanted");
    alone.logic_notice = "";
    CHECK(!ace_ui_frame_wants(&alone), "an empty warning is wanted");
    osk_overlay_reset(&s_keyboard);
    nk_ui_destroy(ui);
}

/* ---- the cheats marker under the readout and the warning (#2639) ------------------------------- */

static const char k_cheats[] = "Cheats on: 2 (1 refused)";

/* One frame's marker: its chip at the top left inside the safe area, last in that column and
 * left-aligned with what is above it, its words whole and exact inside it, clear of every other
 * element. */
static void cheats_check(const NkUiDrawList *list, const AceUiFrame *f, float density, const char *what) {
    const int w = f->pixel_w, h = f->pixel_h;
    const double scale = (double)f->display_scale;
    const int safe = (int)(16.0f * density) - 1;
    int chip[4], words[4], other[4];
    int found = element_bounds(list, ACE_UI_ID_CHEATS, chip) && element_bounds(list, ACE_UI_ID_CHEATS_TEXT, words);
    CHECK(found, "%s %dx%d@%.2f: no cheats marker", what, w, h, scale);
    if (!found) return;
    CHECK(chip[0] >= safe && chip[1] >= safe && chip[2] <= w - safe && chip[3] <= h - safe && chip[0] < w / 2,
          "%s %dx%d@%.2f: the marker (%d,%d)-(%d,%d) is not at the left inside the safe area", what, w, h, scale,
          chip[0], chip[1], chip[2], chip[3]);
    CHECK(words[0] >= chip[0] && words[1] >= chip[1] && words[2] <= chip[2] && words[3] <= chip[3],
          "%s %dx%d@%.2f: the marker's words leave its chip", what, w, h, scale);
    int runs = 0;
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id != ACE_UI_ID_CHEATS_TEXT) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        char read[sizeof(k_cheats) + 16];
        size_t used = 0;
        for (size_t k = 0; k < run->length && used + 1u < sizeof(read); k++) {
            const int nbsp = (unsigned char)run->text[k] == 0xC2u && k + 1u < run->length &&
                             (unsigned char)run->text[k + 1u] == 0xA0u;
            read[used++] = nbsp ? ' ' : run->text[k];
            k += (size_t)nbsp;
        }
        read[used] = '\0';
        CHECK(strcmp(read, k_cheats) == 0, "%s %dx%d@%.2f: the marker reads \"%s\"", what, w, h, scale, read);
        runs++;
    }
    CHECK(runs == 1, "%s %dx%d@%.2f: the marker is %d runs", what, w, h, scale, runs);
    static const NkUiId above[] = { ACE_UI_ID_READOUT, ACE_UI_ID_LOGIC };
    static const char *const above_names[] = { "readout", "slowed-logic warning" };
    int any_above = 0;
    for (size_t o = 0; o < sizeof(above) / sizeof(above[0]); o++) {
        if (!element_bounds(list, above[o], other)) continue;
        any_above = 1;
        CHECK(!rects_meet(chip, other) && chip[1] >= other[3] && chip[0] == other[0],
              "%s %dx%d@%.2f: the marker (%d,%d)-(%d,%d) is not under the %s (%d,%d)-(%d,%d)", what, w, h, scale,
              chip[0], chip[1], chip[2], chip[3], above_names[o], other[0], other[1], other[2], other[3]);
    }
    if (!any_above)
        CHECK(chip[0] <= safe + 2 && chip[1] <= safe + 2, "%s %dx%d@%.2f: alone, the marker (%d,%d) is not in "
              "the top-left corner", what, w, h, scale, chip[0], chip[1]);
    static const NkUiId others[] = { ACE_UI_ID_NOTICE, ACE_UI_ID_KEYBOARD, ACE_UI_ID_HOST_NOTICE };
    static const char *const names[] = { "launch notice", "keyboard", "render notice" };
    for (size_t o = 0; o < sizeof(others) / sizeof(others[0]); o++)
        if (element_bounds(list, others[o], other))
            CHECK(!rects_meet(chip, other), "%s %dx%d@%.2f: the marker (%d,%d)-(%d,%d) meets the %s "
                  "(%d,%d)-(%d,%d)", what, w, h, scale, chip[0], chip[1], chip[2], chip[3], names[o],
                  other[0], other[1], other[2], other[3]);
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
        CHECK(c->bounds[0] >= 0 && c->bounds[1] >= 0 && c->bounds[2] <= w && c->bounds[3] <= h,
              "%s %dx%d@%.2f: command %u outside the window", what, w, h, scale, i);
    }
}

/* The marker in an authentic run (alone, and over the render notice) and in an Ace run (under
 * the readout and the warning, beside the launch notice, over the keyboard), at every window
 * and display scale the cells here use. A frame without it draws no marker. */
static void cell_cheats_marker(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f}, {960, 544, 1.0f},
        {1280, 720, 1.0f}, {2560, 1080, 1.0f}, {5120, 1440, 2.0f}, {480, 272, 2.0f}, {720, 408, 1.5f},
        {320, 180, 1.0f}, {640, 1136, 1.0f}, {3840, 2160, 2.0f},
        {960, 540, 1.25f}, {1280, 720, 1.5f}, {1920, 1080, 1.0f}, {1920, 1080, 2.0f},
    };
    static const char *const variants[] = { "alone", "over the render notice", "with the chips",
                                            "under the warning, with the keyboard" };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (cheats marker)");
    if (!ui) return;
    keyboard_open();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (size_t v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
            AceUiFrame f = frame_full(sizes[s].w, sizes[s].h, sizes[s].scale);
            f.cheats_marker = k_cheats;
            if (v != 3) f.keyboard = NULL;
            if (v == 3) f.logic_notice = k_logic;
            if (v <= 1) {
                f.readout = NULL;
                f.notice = NULL;
            }
            if (v == 1) {
                f.host_notice_head = k_host_head;
                f.host_notice = k_host_words;
                f.host_notice_hint = k_host_hint;
            }
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            CHECK(list != NULL, "marker %s %dx%d: the frame was dropped", variants[v], f.pixel_w, f.pixel_h);
            if (list) cheats_check(list, &f, density, variants[v]);
            /* The same frame without cheats draws no marker. */
            f.cheats_marker = NULL;
            list = build(ui, &f, &density);
            if (list) {
                int chip[4];
                CHECK(!element_bounds(list, ACE_UI_ID_CHEATS, chip) &&
                      !element_bounds(list, ACE_UI_ID_CHEATS_TEXT, chip),
                      "marker %s %dx%d: a run without cheats draws the marker", variants[v], f.pixel_w, f.pixel_h);
            }
        }
    }
    AceUiFrame alone;
    memset(&alone, 0, sizeof(alone));
    alone.pixel_w = 960;
    alone.pixel_h = 544;
    alone.display_scale = 1.0f;
    alone.cheats_marker = k_cheats;
    CHECK(ace_ui_frame_wants(&alone), "the cheats marker alone is not wanted");
    alone.cheats_marker = "";
    CHECK(!ace_ui_frame_wants(&alone), "an empty cheats marker is wanted");
    osk_overlay_reset(&s_keyboard);
    nk_ui_destroy(ui);
}

/* ---- the movie caption (#3401): one chip at the bottom centre, above the render notice --------- */
static const char k_caption[] = "The first line of a synthetic caption\nand a second line that is long enough to "
                                "wrap between its words in a small window";
static void cell_caption(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {960, 544, 1.0f}, {480, 272, 1.0f}, {320, 180, 1.0f}, {640, 1136, 1.0f}, {1920, 1080, 1.5f},
        {2560, 1080, 1.0f}, {5120, 1440, 2.0f}, {3840, 2160, 2.0f}, {480, 272, 2.0f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (caption)");
    if (!ui) return;
    keyboard_open();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (int v = 0; v < 3; v++) {        /* alone, over the render notice, with the keyboard open */
            AceUiFrame f = frame_full(sizes[s].w, sizes[s].h, sizes[s].scale);
            f.caption = k_caption;
            if (v != 2) f.keyboard = NULL;
            if (v == 1) {
                f.host_notice_head = k_host_head;
                f.host_notice = k_host_words;
                f.host_notice_hint = k_host_hint;
            }
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            int chip[4], words[4], other[4];
            CHECK(list != NULL, "caption %d %dx%d: the frame was dropped", v, f.pixel_w, f.pixel_h);
            if (!list) continue;
            const int found = element_bounds(list, ACE_UI_ID_CAPTION, chip);
            CHECK(found == (v != 2), "caption %d %dx%d: found=%d", v, f.pixel_w, f.pixel_h, found);
            if (!found) continue;
            const int safe = (int)(16.0f * density) - 1, off = chip[0] + chip[2] - f.pixel_w;
            CHECK(chip[0] >= safe && chip[1] >= safe && chip[2] <= f.pixel_w - safe && chip[3] <= f.pixel_h - safe &&
                      off >= -2 && off <= 2 && (v == 1 || chip[3] >= f.pixel_h - safe - 3),
                  "caption %d %dx%d: (%d,%d)-(%d,%d) is not at the bottom centre inside the safe area", v,
                  f.pixel_w, f.pixel_h, chip[0], chip[1], chip[2], chip[3]);
            int lines = 0;
            for (int i = 0; i < ACE_UI_CAPTION_LINES; i++) {
                if (!element_bounds(list, ACE_UI_ID_CAPTION_TEXT + (NkUiId)i, words)) break;
                CHECK(words[0] >= chip[0] && words[1] >= chip[1] && words[2] <= chip[2] && words[3] <= chip[3],
                      "caption %d %dx%d: line %d leaves its chip", v, f.pixel_w, f.pixel_h, i);
                lines++;
            }
            CHECK(lines >= 2, "caption %d %dx%d: %d lines", v, f.pixel_w, f.pixel_h, lines);
            if (v == 1)
                CHECK(element_bounds(list, ACE_UI_ID_HOST_NOTICE, other) && chip[3] <= other[1],
                      "caption %dx%d: it is not above the render notice", f.pixel_w, f.pixel_h);
        }
    }
    AceUiFrame alone;
    memset(&alone, 0, sizeof(alone));
    alone.pixel_w = 960;
    alone.pixel_h = 544;
    alone.display_scale = 1.0f;
    alone.caption = k_caption;
    CHECK(ace_ui_frame_wants(&alone), "a caption alone is not wanted");
    alone.caption = NULL;
    CHECK(!ace_ui_frame_wants(&alone), "a frame without a caption is wanted");
    osk_overlay_reset(&s_keyboard);
    nk_ui_destroy(ui);
}

/* ---- the message dialog and the save list (#3389): synthetic messages and rows ---------------- */

static MsgDialogOverlay s_dialog;
static SaveListOverlay s_save_list;

static void dialog_open_text(const char *utf8_ascii, uint32_t options) {
    uint16_t units[MSGDIALOG_TEXT_MAX];
    int n = 0;
    while (utf8_ascii[n] && n < MSGDIALOG_TEXT_MAX - 1) {
        units[n] = (uint16_t)(unsigned char)utf8_ascii[n];
        n++;
    }
    units[n] = 0;
    msgdialog_overlay_reset(&s_dialog);
    msgdialog_overlay_open(&s_dialog, units, 0, 0u, options);
}

/* `count` rows; every third one holds no save yet, as a LISTSAVE list may. */
static void save_list_open_rows(SaveListMode mode, int count, int cursor) {
    static SaveListEntry rows[SAVELIST_ROWS_MAX];
    memset(rows, 0, sizeof(rows));
    for (int i = 0; i < count && i < SAVELIST_ROWS_MAX; i++) {
        snprintf(rows[i].name, sizeof(rows[i].name), "SLOT%02d", i + 1);
        rows[i].exists = mode != SAVELIST_MODE_SAVE || i % 3 != 2;
        if (!rows[i].exists) continue;
        snprintf(rows[i].title, sizeof(rows[i].title), "Synthetic save %d: the long road to the open", i + 1);
        snprintf(rows[i].when, sizeof(rows[i].when), "2026-11-%02d 21:%02d", 1 + i % 28, i % 60);
    }
    savelist_overlay_reset(&s_save_list);
    savelist_overlay_open(&s_save_list, mode, rows, count, cursor);
}

static AceUiFrame frame_modal(int w, int h, float scale) {
    AceUiFrame f;
    memset(&f, 0, sizeof(f));
    f.pixel_w = w;
    f.pixel_h = h;
    f.display_scale = scale;
    f.now_s = 1.0;
    f.reduce_motion = 1;
    return f;
}

/* `inner` lies inside `outer`, with one device px of rounding. */
static int modal_inside(const int inner[4], const int outer[4]) {
    return inner[0] >= outer[0] - 1 && inner[1] >= outer[1] - 1 && inner[2] <= outer[2] + 1 &&
           inner[3] <= outer[3] + 1;
}

/* The panel: drawn, inside the safe area, and in the middle of the window's width. */
static int modal_panel(const NkUiDrawList *list, NkUiId id, const AceUiFrame *f, float density,
                       int panel[4], const char *what) {
    const int safe = (int)(16.0f * density + 0.5f);
    const int window[4] = {safe, safe, f->pixel_w - safe, f->pixel_h - safe};
    if (!element_bounds(list, id, panel)) {
        CHECK(0, "%s at %dx%d@%.2f: the panel was not drawn", what, f->pixel_w, f->pixel_h, f->display_scale);
        return 0;
    }
    CHECK(modal_inside(panel, window), "%s at %dx%d@%.2f: the panel [%d,%d,%d,%d] leaves the safe area",
          what, f->pixel_w, f->pixel_h, f->display_scale, panel[0], panel[1], panel[2], panel[3]);
    const int left = panel[0], right = f->pixel_w - panel[2];
    CHECK(left - right <= 2 && right - left <= 2, "%s at %dx%d@%.2f: the panel is not centred (%d, %d)",
          what, f->pixel_w, f->pixel_h, f->display_scale, left, right);
    return 1;
}

/* `box` is where `target` can be tapped, up to its edges and no further. */
static void dialog_target_check(const DialogHitMap *hits, const int box[4], int target, const char *what) {
    const double x = (box[0] + box[2]) * 0.5, y = (box[1] + box[3]) * 0.5;
    CHECK(dialog_hit_target(hits, x, y) == target && dialog_hit_target(hits, box[0], box[1]) == target &&
          dialog_hit_target(hits, box[2] - 0.25, box[3] - 0.25) == target,
          "%s: the middle or an inside edge misses target %d", what, target);
    CHECK(dialog_hit_target(hits, box[0] - 0.25, y) != target && dialog_hit_target(hits, box[2], y) != target &&
          dialog_hit_target(hits, x, box[1] - 0.25) != target && dialog_hit_target(hits, x, box[3]) != target,
          "%s: a tap beside target %d takes it", what, target);
}

static void dialog_check(NkUi *ui, const AceUiFrame *f, const char *what) {
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, f, &density);
    const MsgDialogOverlay *d = f->dialog ? f->dialog : &f->save_list->confirm;
    int panel[4], box[4], other[4];
    CHECK(ace_ui_frame_wants(f), "%s: an open dialog is not wanted", what);
    if (!modal_panel(list, ACE_UI_ID_DIALOG, f, density, panel, what)) return;
    int lines = 0;
    const int words = d->error_mode || d->len > 0;
    for (int line = 0; line < ACE_UI_DIALOG_LINES + 1; line++) {
        if (!element_bounds(list, ACE_UI_ID_DIALOG_TEXT + (NkUiId)line, box)) continue;
        lines++;
        CHECK(line < ACE_UI_DIALOG_LINES, "%s: the message has more than %d lines", what, ACE_UI_DIALOG_LINES);
        CHECK(modal_inside(box, panel), "%s at %dx%d@%.2f: message line %d [%d,%d,%d,%d] leaves the panel "
              "[%d,%d,%d,%d]", what, f->pixel_w, f->pixel_h, f->display_scale, line, box[0], box[1], box[2],
              box[3], panel[0], panel[1], panel[2], panel[3]);
    }
    CHECK((lines >= 1) == words, "%s: the dialog has %d message lines", what, lines);
    CHECK(element_bounds(list, ACE_UI_ID_DIALOG_BUTTON, box) && modal_inside(box, panel),
          "%s at %dx%d@%.2f: the first button is not inside the panel", what, f->pixel_w, f->pixel_h,
          f->display_scale);
    const int second = element_bounds(list, ACE_UI_ID_DIALOG_BUTTON + 2u, other);
    CHECK(second == (d->yesno != 0), "%s: %s", what,
          d->yesno ? "a yes/no dialog has no second button" : "an OK dialog has a second button");
    if (second)
        CHECK(modal_inside(other, panel) && other[0] >= box[2],
              "%s at %dx%d@%.2f: No [%d,%d] is not beside Yes [%d,%d] inside the panel", what, f->pixel_w,
              f->pixel_h, f->display_scale, other[0], other[2], box[0], box[2]);
    /* What a finger can tap (#5933): each button, and nothing else in the window. */
    DialogHitMap hits;
    ace_ui_dialog_hits(&hits, list, f->pixel_w, f->pixel_h, NULL, NULL);
    CHECK(hits.rows == 0, "%s: a question gave rows to tap", what);
    dialog_target_check(&hits, box, DIALOG_TAP_YES, what);
    if (second) dialog_target_check(&hits, other, DIALOG_TAP_NO, what);
    CHECK(dialog_hit_target(&hits, panel[0] + 2, panel[1] + 2) == DIALOG_TAP_NONE &&
          dialog_hit_target(&hits, 1, 1) == DIALOG_TAP_NONE &&
          (second || dialog_hit_target(&hits, box[2] + 20, (box[1] + box[3]) / 2) == DIALOG_TAP_NONE),
          "%s: a tap beside the buttons is taken", what);
    /* The controls line gives way to a message that then shows whole, in a window under 100 px. */
    const int no_hint = f->pixel_h < 100 && !element_bounds(list, ACE_UI_ID_DIALOG_HINT, other) &&
                        !element_bounds(list, ACE_UI_ID_DIALOG_MORE, other);
    CHECK(no_hint || (element_bounds(list, ACE_UI_ID_DIALOG_HINT, box) && modal_inside(box, panel)),
          "%s at %dx%d@%.2f: the controls line [%d,%d,%d,%d] is not inside the panel [%d,%d,%d,%d]", what,
          f->pixel_w, f->pixel_h, f->display_scale, box[0], box[1], box[2], box[3], panel[0], panel[1],
          panel[2], panel[3]);
}

static void save_list_check(NkUi *ui, const AceUiFrame *f, const char *what) {
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, f, &density);
    const SaveListOverlay *l = f->save_list;
    int panel[4], row[4], before[4] = {0, 0, 0, 0};
    CHECK(ace_ui_frame_wants(f), "%s: an open list is not wanted", what);
    if (!modal_panel(list, ACE_UI_ID_SAVE_LIST, f, density, panel, what)) return;
    const int want = l->count < ACE_UI_SAVE_LIST_ROWS ? l->count : ACE_UI_SAVE_LIST_ROWS;
    int shown = 0;
    DialogHitMap hits;
    ace_ui_dialog_hits(&hits, list, f->pixel_w, f->pixel_h, l, NULL);
    CHECK(hits.rows == l->count && dialog_hit_target(&hits, panel[0] + 2, panel[1] + 2) == DIALOG_TAP_NONE,
          "%s: the list's size or a tap on its heading is wrong", what);
    for (int i = 0; i < ACE_UI_SAVE_LIST_ROWS + 1; i++) {
        if (!element_bounds(list, ACE_UI_ID_SAVE_LIST_ROWS + (NkUiId)(4 * i), row)) continue;
        CHECK(modal_inside(row, panel), "%s at %dx%d@%.2f: row %d [%d,%d,%d,%d] leaves the panel", what,
              f->pixel_w, f->pixel_h, f->display_scale, i, row[0], row[1], row[2], row[3]);
        CHECK(!shown || row[1] >= before[3], "%s at %dx%d@%.2f: row %d is not under the row before it",
              what, f->pixel_w, f->pixel_h, f->display_scale, i);
        dialog_target_check(&hits, row, DIALOG_TAP_ROW + savelist_first_row_of(l, hits.shown) + i, what);
        memcpy(before, row, sizeof(before));
        shown++;
    }
    /* Every row the list may show, except where a small window or the chips leave it fewer. */
    const int chips = f->readout || f->logic_notice || f->cheats_marker || f->notice || f->host_toast;
    const int least = !chips && f->pixel_h >= 100       ? want
                      : want < ACE_UI_SAVE_LIST_ROWS_MIN ? want : ACE_UI_SAVE_LIST_ROWS_MIN;
    CHECK(shown >= least && shown <= want, "%s at %dx%d@%.2f: %d rows are shown, not %d to %d", what,
          f->pixel_w, f->pixel_h, f->display_scale, shown, least, want);
    CHECK(hits.shown == shown, "%s: %d rows can be tapped, %d are shown", what, hits.shown, shown);
    /* The window of rows follows the cursor: its row is one of those shown. */
    int marked = 0;
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        char name[48];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id < ACE_UI_ID_SAVE_LIST_ROWS ||
            c->element_id >= ACE_UI_ID_SAVE_LIST_ROWS + 4u * ACE_UI_SAVE_LIST_ROWS ||
            (c->element_id - ACE_UI_ID_SAVE_LIST_ROWS) % 4u != 1u) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        snprintf(name, sizeof(name), "Synthetic\xC2\xA0save\xC2\xA0%d:", l->cursor + 1);
        marked |= strncmp(run->text, name, strlen(name)) == 0;
    }
    CHECK(marked || strncmp(l->rows[l->cursor].title, "Synthetic save ", 15u) != 0,
          "%s: the cursor's row %d is not among the rows shown", what, l->cursor);
    const int first = savelist_first_row_of(l, hits.shown);
    CHECK(l->cursor >= first && l->cursor < first + hits.shown, "%s: the cursor's row %d is outside the rows shown",
          what, l->cursor);
    CHECK(element_bounds(list, ACE_UI_ID_SAVE_LIST_HEAD, row) && modal_inside(row, panel) &&
          element_bounds(list, ACE_UI_ID_SAVE_LIST_HINT, row) && modal_inside(row, panel),
          "%s at %dx%d@%.2f: the heading or the controls line is not inside the panel", what, f->pixel_w,
          f->pixel_h, f->display_scale);
    CHECK(!element_bounds(list, ACE_UI_ID_DIALOG, row), "%s: the question shows while the rows do", what);
}

static const char k_dialog_long[] =
    "The save data could not be loaded because it is damaged. Do you want to delete the damaged "
    "save data and start again from the beginning of the first course? Progress made since the "
    "last save will be lost and cannot be recovered afterwards.\nThis cannot be undone.";
/* No spaces: every character must still be shown, on as many lines as it needs. */
static const char k_dialog_unbroken[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZABCDEFGHIJKLMNOPQRSTUVWXYZ";

/* Sixty short lines, twelve longer ones, and a Japanese text with no spaces: UTF-8, opened as a
 * title's message is (hle_utility.c). */
static char s_lines_60[512], s_lines_12[512], s_kana[512];
static void dialog_long_texts(void) {
    s_lines_60[0] = s_lines_12[0] = s_kana[0] = '\0';
    for (int i = 1; i <= 60; i++)
        snprintf(s_lines_60 + strlen(s_lines_60), 16u, "Row %02d%s", i, i < 60 ? "\n" : "");
    for (int i = 1; i <= 12; i++)
        snprintf(s_lines_12 + strlen(s_lines_12), 40u, "Rule %02d of this game%s", i, i < 12 ? "\n" : "");
    /* 160 characters, three bytes each: U+3042 to U+3090. */
    for (int i = 0; i < 160; i++) {
        const unsigned cp = 0x3042u + (unsigned)(i % 79);
        const char c[4] = {(char)0xE3, (char)(0x80u | ((cp >> 6) & 0x3Fu)), (char)(0x80u | (cp & 0x3Fu)), 0};
        strcat(s_kana, c);
    }
}

static void dialog_open_utf8(const char *utf8, uint32_t options) {
    uint16_t units[MSGDIALOG_TEXT_MAX];
    int n = 0;
    while (*utf8 && n < MSGDIALOG_TEXT_MAX - 1) {
        const unsigned char *b = (const unsigned char *)utf8;
        if (b[0] < 0x80u) { units[n++] = b[0]; utf8 += 1; continue; }
        units[n++] = (uint16_t)(((b[0] & 0x0Fu) << 12) | ((b[1] & 0x3Fu) << 6) | (b[2] & 0x3Fu));
        utf8 += 3;
    }
    units[n] = 0;
    msgdialog_overlay_reset(&s_dialog);
    msgdialog_overlay_open(&s_dialog, units, 0, 0u, options);
}

/* `text` without the spaces and line breaks a wrap may take out or put in. */
static size_t solid(const char *text, size_t n, char *out, size_t used, size_t cap) {
    for (size_t i = 0; i < n && used + 1u < cap; i++) {
        if (text[i] == ' ' || text[i] == '\n') continue;
        if ((unsigned char)text[i] == 0xC2u && i + 1u < n && (unsigned char)text[i + 1u] == 0xA0u) { i++; continue; }
        out[used++] = text[i];
    }
    out[used] = '\0';
    return used;
}

/* Read a message from its first line to its end, one panel of lines at a time. Every panel is
 * checked like any other dialog's, its text is never smaller than the controls line's, and the
 * line that says more follows is there exactly while it is true. Returns the panels it took. */
static int dialog_read(NkUi *ui, AceUiFrame *f, const char *text, const char *what) {
    static char want[MSGDIALOG_TEXT_MAX * 3], got[MSGDIALOG_TEXT_MAX * 3];
    size_t used = 0;
    int panels = 0;
    (void)solid(text, strlen(text), want, 0u, sizeof(want));
    got[0] = '\0';
    f->dialog_top = 0;
    for (; panels < 100; panels++) {
        float density = 1.0f;
        int lines = 0;
        const char *more = "";
        char said[64];
        dialog_check(ui, f, what);
        const size_t before = used;
        const NkUiDrawList *list = build(ui, f, &density);
        for (uint32_t i = 0; i < list->ncmd; i++) {
            const NkUiDrawCmd *c = &list->cmd[i];
            if (c->kind != NK_UI_DRAW_TEXT) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
            if (c->element_id == ACE_UI_ID_DIALOG_MORE) {
                snprintf(said, sizeof(said), "%.*s", (int)run->length, run->text);
                more = said;
            }
            if (c->element_id < ACE_UI_ID_DIALOG_TEXT ||
                c->element_id >= ACE_UI_ID_DIALOG_TEXT + ACE_UI_DIALOG_LINES) continue;
            CHECK((float)run->size_px >= 13.0f * density - 1.0f, "%s at %dx%d@%.2f: the text is %d px, too "
                  "small to read", what, f->pixel_w, f->pixel_h, f->display_scale, run->size_px);
            used = solid(run->text, run->length, got, used, sizeof(got));
            lines++;
        }
        const int all = strcmp(got, want) == 0;
        CHECK((strstr(more, "below") != NULL) == !all && (strstr(more, "bove") != NULL) == (panels > 0),
              "%s at %dx%d@%.2f, panel %d: it says \"%s\"", what, f->pixel_w, f->pixel_h, f->display_scale,
              panels, more);
        if (all) { panels++; break; }
        /* The last step may overlap: step so that the panel after it starts where this one ended. */
        const int next = f->dialog_top + lines;
        f->dialog_top = next + lines;
        list = build(ui, f, &density);
        /* When a whole panel no longer follows, read the rest line by line. */
        f->dialog_top = next;
        list = build(ui, f, &density);
        char first[256] = "";
        for (uint32_t i = 0; i < list->ncmd; i++)
            if (list->cmd[i].kind == NK_UI_DRAW_TEXT && list->cmd[i].element_id == ACE_UI_ID_DIALOG_TEXT) {
                const NkUiTextRun *run = (const NkUiTextRun *)list->cmd[i].custom;
                (void)solid(run->text, run->length, first, 0u, sizeof(first));
            }
        /* Drop from `got` what this last panel repeats. */
        while (used > before && strncmp(want + used, first, strlen(first)) != 0) used--;
        got[used] = '\0';
    }
    CHECK(strcmp(got, want) == 0, "%s at %dx%d@%.2f: %zu of its %zu characters can be read", what,
          f->pixel_w, f->pixel_h, f->display_scale, strlen(got), strlen(want));
    f->dialog_top = 0;
    return panels;
}

/* Where a finger drags a long message (#6014): the panel over its buttons, a line at a time.
 * MUTANT: the lines' distance is left at 0 -- no line is that far under the last one. */
static void dialog_drag_check(NkUi *ui, const AceUiFrame *f, int total, const char *what) {
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, f, &density);
    int panel[4], button[4], box[4], before[4] = {0, 0, 0, 0}, shown = 0;
    if (!modal_panel(list, ACE_UI_ID_DIALOG, f, density, panel, what)) return;
    CHECK(element_bounds(list, ACE_UI_ID_DIALOG_BUTTON, button), "%s: no button", what);
    while (shown < ACE_UI_DIALOG_LINES && element_bounds(list, ACE_UI_ID_DIALOG_TEXT + (NkUiId)shown, box))
        shown++;
    const DialogUiLines lines = { f->dialog_top, shown, total };
    DialogHitMap hits;
    ace_ui_dialog_hits(&hits, list, f->pixel_w, f->pixel_h, NULL, &lines);
    CHECK(shown > 0 && hits.rows == total && hits.first == f->dialog_top && hits.shown == shown,
          "%s at %dx%d@%.2f: a finger drags %d of %d from %d", what, f->pixel_w, f->pixel_h,
          f->display_scale, hits.shown, hits.rows, hits.first);
    CHECK(hits.text[0] == panel[0] && hits.text[2] == panel[2] && hits.text[1] == panel[1] &&
              hits.text[3] == button[1],
          "%s at %dx%d@%.2f: the text to drag is [%d,%d,%d,%d]", what, f->pixel_w, f->pixel_h,
          f->display_scale, hits.text[0], hits.text[1], hits.text[2], hits.text[3]);
    for (int i = 0; i < shown; i++) {
        (void)element_bounds(list, ACE_UI_ID_DIALOG_TEXT + (NkUiId)i, box);
        CHECK(box[1] >= hits.text[1] && box[3] <= hits.text[3] &&
                  (!i || fabsf((float)(box[1] - before[1]) - hits.line) <= 1.0f),
              "%s at %dx%d@%.2f: line %d is not %.2f px under the last one, on the text to drag", what,
              f->pixel_w, f->pixel_h, f->display_scale, i, (double)hits.line);
        memcpy(before, box, sizeof(before));
    }
    const DialogUiLines whole = { 0, shown, shown };
    ace_ui_dialog_hits(&hits, list, f->pixel_w, f->pixel_h, NULL, &whole);
    CHECK(!hits.rows && hits.text[2] == 0, "%s: a message that shows whole can be dragged", what);
}

/* A character the fonts cannot draw is shown as a box, in a question, in the save a list question
 * is about and in a list's rows, so the dialog is read and answered instead of hidden. Without
 * the box the words stay as they are (and the present says the question was not shown whole).
 * MUTANT: with_boxes copies its text unchanged -- the runs keep the refused letter. */
static const char *run_text(const NkUiDrawList *list, NkUiId id, char *out, size_t cap) {
    out[0] = '\0';
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id != id) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        snprintf(out, cap, "%.*s", (int)run->length, run->text);
    }
    return out;
}

static void cell_dialog_boxes(void) {
    static const char box[] = "\xE2\x96\xA1";
    NkUiConfig config;
    char got[256], want[64];
    float density = 1.0f;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_blocks_refusing;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (boxes)");
    if (!ui) return;
    AceUiFrame f = frame_modal(1280, 720, 1.0f);
    for (int without_box = 0; without_box < 2; without_box++) {
        s_refused = 'D';
        s_refused_box = without_box;
        CHECK(!nk_ui_text_covers(ui, NK_UI_FONT_BODY, 'D') && nk_ui_text_covers(ui, NK_UI_FONT_BODY, 'e') &&
              nk_ui_text_covers(ui, NK_UI_FONT_BODY, 0x25A1u) == !without_box,
              "the text backend covers the refused letter, or not the others");
        dialog_open_utf8("Delete it? Do.", 0x10u);
        f.dialog = &s_dialog;
        f.save_list = NULL;
        snprintf(want, sizeof(want), "%selete\xC2\xA0it?\xC2\xA0%so.", without_box ? "D" : box, without_box ? "D" : box);
        (void)run_text(build(ui, &f, &density), ACE_UI_ID_DIALOG_TEXT, got, sizeof(got));
        CHECK(strcmp(got, want) == 0, "a question with a letter the fonts lack reads \"%s\"", got);
        /* The save a list question is about, and the rows. */
        s_refused = 'y';
        save_list_open_rows(SAVELIST_MODE_DELETE, 3, 0);
        f.dialog = NULL;
        f.save_list = &s_save_list;
        snprintf(want, sizeof(want), "S%snthetic", without_box ? "y" : box);
        (void)run_text(build(ui, &f, &density), ACE_UI_ID_SAVE_LIST_ROWS + 1u, got, sizeof(got));
        CHECK(strncmp(got, want, strlen(want)) == 0, "a save's title with a letter the fonts lack reads \"%s\"", got);
        (void)savelist_overlay_press(&s_save_list, MSGDIALOG_KEY_SELECT);
        (void)run_text(build(ui, &f, &density), ACE_UI_ID_DIALOG_HEAD, got, sizeof(got));
        CHECK(strncmp(got, want, strlen(want)) == 0, "the save a question is about reads \"%s\"", got);
    }
    /* A zero-width space and a word joiner the fonts lack are left out, not drawn as boxes (this
     * backend refuses their first byte, and the box's with it). */
    s_refused = (char)0xE2;
    s_refused_box = 0;
    dialog_open_utf8("A\xE2\x80\x8B" "B\xE2\x81\xA0" "C?", 0x10u);
    f.dialog = &s_dialog;
    f.save_list = NULL;
    (void)run_text(build(ui, &f, &density), ACE_UI_ID_DIALOG_TEXT, got, sizeof(got));
    CHECK(strcmp(got, "ABC?") == 0, "a question with marks that draw nothing reads \"%s\"", got);
    s_refused = 0;
    s_refused_box = 0;
    msgdialog_overlay_reset(&s_dialog);
    savelist_overlay_reset(&s_save_list);
    nk_ui_destroy(ui);
}

/* #5931: long and empty messages, in the smallest windows and at 100% and 150% display scale.
 * MUTANT: ACE_UI_DIALOG_LINES 10 -- the 12 lines scroll.
 * MUTANT: message_break cuts instead of breaking between characters -- the kana lose text.
 * MUTANT: the chips keep their room under a message -- the buttons leave the window. */
static void cell_dialog_long(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {160, 90, 1.0f}, {320, 180, 1.0f}, {480, 272, 1.0f}, {480, 272, 1.5f}, {960, 544, 1.0f},
        {960, 544, 1.5f}, {1280, 720, 1.0f}, {1280, 720, 1.5f}, {640, 1136, 1.0f}, {3840, 2160, 1.5f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (long dialogs)");
    if (!ui) return;
    dialog_long_texts();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (int chips = 0; chips < 2; chips++) {
            AceUiFrame f = frame_modal(sizes[s].w, sizes[s].h, sizes[s].scale);
            const int tiny = sizes[s].h < 100;   /* below the density floor the room itself shrinks */
            f.dialog = &s_dialog;
            if (chips) {
                f.readout = "100%  30 FPS";
                f.logic_notice = "60 FPS logic: 52/s - SLOWED";
                f.cheats_marker = k_cheats;
                f.notice = "one \xC2\xB7 two \xC2\xB7 three \xC2\xB7 four";
                f.notice_alpha = 1.0f;
            }
            dialog_open_utf8(s_lines_12, 0x10u);
            const int twelve = dialog_read(ui, &f, s_lines_12, "a question of 12 lines");
            CHECK(tiny || twelve == 1, "a question of 12 lines at %dx%d@%.2f takes %d panels", sizes[s].w,
                  sizes[s].h, sizes[s].scale, twelve);
            dialog_open_utf8(s_lines_60, 0x110u);
            CHECK(dialog_read(ui, &f, s_lines_60, "a question of 60 lines") > 1, "60 lines fit one panel");
            dialog_open_utf8(s_lines_60, 0u);
            (void)dialog_read(ui, &f, s_lines_60, "a notice of 60 lines");
            for (f.dialog_top = 0; f.dialog_top <= 7; f.dialog_top += 7)
                dialog_drag_check(ui, &f, 60, "a long message to drag");
            f.dialog_top = 0;
            dialog_open_utf8(s_kana, 0x10u);
            (void)dialog_read(ui, &f, s_kana, "a Japanese question without spaces");
            dialog_open_utf8("", 0x10u);
            dialog_check(ui, &f, "a question without text");
            dialog_open_utf8("Delete it?", 0x10u);
            dialog_check(ui, &f, "an ordinary question after them");
            float density = 1.0f;
            int box[4];
            const NkUiDrawList *list = build(ui, &f, &density);
            CHECK(tiny || element_bounds(list, ACE_UI_ID_CHEATS, box) == chips,
                  "%dx%d@%.2f: the cheats marker is not over a short question", sizes[s].w, sizes[s].h,
                  sizes[s].scale);
        }
    }
    msgdialog_overlay_reset(&s_dialog);
    nk_ui_destroy(ui);
}

/* A save list or a message under every mix of the chips at the top: the panel stays inside the
 * safe area, the list shows its cursor's row, its heading and its controls, and a chip that shows
 * stands clear of the panel. A toast shows over a list wherever the smallest layout has its room.
 * MUTANT: the chips' room is not taken from the list's rows -- the panel leaves the safe area.
 * MUTANT: the toast keeps its place over a long message -- so does its panel. */
static void cell_dialog_chips(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {160, 90, 1.0f}, {320, 180, 1.0f}, {480, 272, 1.0f}, {640, 360, 1.0f}, {960, 544, 1.0f},
        {960, 544, 2.0f}, {1280, 720, 1.0f}, {1280, 720, 2.0f}, {640, 1136, 1.0f}, {1920, 1080, 1.5f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (dialogs under chips)");
    if (!ui) return;
    dialog_long_texts();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        for (unsigned mix = 0; mix < 32u; mix++) {
            AceUiFrame f = frame_modal(sizes[s].w, sizes[s].h, sizes[s].scale);
            if (mix & 1u) f.readout = "100%  30 FPS";
            if (mix & 2u) f.logic_notice = "60 FPS logic: 52/s - SLOWED";
            if (mix & 4u) f.cheats_marker = k_cheats;
            if (mix & 8u) {
                f.notice = "one \xC2\xB7 two \xC2\xB7 three \xC2\xB7 four";
                f.notice_alpha = 1.0f;
            }
            if (mix & 16u) {
                f.host_toast_head = "Achievement unlocked";
                f.host_toast = "A synthetic title that is long enough to take more than one line of it";
                f.host_toast_detail = "25 points";
                f.host_toast_alpha = 1.0f;
            }
            int toast_shown = -1;
            f.host_toast_shown = &toast_shown;
            for (int k = 0; k < 4; k++) {
                char what[96];
                float density = 1.0f;
                int panel[4], chip[4];
                snprintf(what, sizeof(what), "%s under chips %u", k < 3 ? "a save list" : "12 lines", mix);
                f.dialog = NULL;
                f.save_list = NULL;
                if (k < 3) {
                    save_list_open_rows(SAVELIST_MODE_LOAD, k == 0 ? 1 : k == 1 ? 6 : 99, k == 1 ? 5 : k * 25);
                    if (k == 0) s_save_list.cursor = 0;
                    f.save_list = &s_save_list;
                    save_list_check(ui, &f, what);
                } else {
                    dialog_open_utf8(s_lines_12, 0x10u);
                    f.dialog = &s_dialog;
                    dialog_check(ui, &f, what);
                }
                const NkUiDrawList *list = build(ui, &f, &density);
                if (!element_bounds(list, k < 3 ? ACE_UI_ID_SAVE_LIST : ACE_UI_ID_DIALOG, panel)) continue;
                static const NkUiId chips[] = { ACE_UI_ID_READOUT, ACE_UI_ID_LOGIC, ACE_UI_ID_CHEATS,
                                                ACE_UI_ID_NOTICE, ACE_UI_ID_HOST_TOAST };
                for (size_t c = 0; c < sizeof(chips) / sizeof(chips[0]); c++)
                    CHECK(!element_bounds(list, chips[c], chip) || chip[3] <= panel[1] + 1,
                          "%s at %dx%d@%.2f: chip %zu (to %d) covers the panel (from %d)", what, sizes[s].w,
                          sizes[s].h, sizes[s].scale, c, chip[3], panel[1]);
                CHECK(k == 3 || sizes[s].h < 100 || !(mix & 16u) ||
                          element_bounds(list, ACE_UI_ID_HOST_TOAST, chip),
                      "%s at %dx%d@%.2f: the toast does not show", what, sizes[s].w, sizes[s].h, sizes[s].scale);
                CHECK(toast_shown == element_bounds(list, ACE_UI_ID_HOST_TOAST, chip),
                      "%s at %dx%d@%.2f: the toast is reported %s", what, sizes[s].w, sizes[s].h, sizes[s].scale,
                      toast_shown ? "shown, and it is not there" : "not shown, and it is there");
            }
        }
    }
    savelist_overlay_reset(&s_save_list);
    msgdialog_overlay_reset(&s_dialog);
    nk_ui_destroy(ui);
}

static void cell_dialogs(void) {
    static const struct { int w, h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f}, {960, 544, 1.0f},
        {1280, 720, 1.0f}, {2560, 1080, 1.0f}, {5120, 1440, 2.0f}, {480, 272, 2.0f}, {720, 408, 1.5f},
        {320, 180, 1.0f}, {640, 1136, 1.0f}, {3840, 2160, 2.0f}, {1920, 1080, 1.0f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_shaped;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (dialogs)");
    if (!ui) return;
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        AceUiFrame f = frame_modal(sizes[s].w, sizes[s].h, sizes[s].scale);
        CHECK(!ace_ui_frame_wants(&f), "a frame with no dialog is wanted");
        msgdialog_overlay_reset(&s_dialog);
        f.dialog = &s_dialog;
        CHECK(!ace_ui_frame_wants(&f), "a closed dialog is wanted");

        dialog_open_text(k_dialog_long, 0x110u);
        dialog_check(ui, &f, "a long yes/no question");
        dialog_open_text("Saved.", 0u);
        dialog_check(ui, &f, "an OK dialog");
        msgdialog_overlay_reset(&s_dialog);
        msgdialog_overlay_open(&s_dialog, NULL, 1, 0x80110327u, 0u);
        dialog_check(ui, &f, "an error dialog");
        /* The chips of an Ace run above it do not push the panel out of the window. */
        dialog_open_text(k_dialog_long, 0x10u);
        f.readout = "100%  30 FPS";
        f.cheats_marker = k_cheats;
        dialog_check(ui, &f, "a question under the chips");
        f.readout = NULL;
        f.cheats_marker = NULL;

        /* A message with no spaces is broken between characters: nothing is cut. */
        dialog_open_text(k_dialog_unbroken, 0u);
        {
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            size_t drawn = 0;
            for (uint32_t i = 0; i < list->ncmd; i++) {
                const NkUiDrawCmd *c = &list->cmd[i];
                if (c->kind != NK_UI_DRAW_TEXT || c->element_id < ACE_UI_ID_DIALOG_TEXT ||
                    c->element_id >= ACE_UI_ID_DIALOG_TEXT + ACE_UI_DIALOG_LINES) continue;
                drawn += ((const NkUiTextRun *)c->custom)->length;
            }
            CHECK(drawn == sizeof(k_dialog_unbroken) - 1u,
                  "a message with no spaces at %dx%d@%.2f: %zu of its %zu characters are drawn", sizes[s].w,
                  sizes[s].h, sizes[s].scale, drawn, sizeof(k_dialog_unbroken) - 1u);
        }
        f.dialog = NULL;

        /* The list: fewer rows than the window shows, and more, with the cursor at each end and
         * in the middle. */
        static const struct { int count, cursor; } lists[] = { {1, 0}, {3, 2}, {12, 0}, {12, 7}, {12, 11}, {99, 98} };
        for (size_t k = 0; k < sizeof(lists) / sizeof(lists[0]); k++) {
            save_list_open_rows(k % 2 ? SAVELIST_MODE_SAVE : SAVELIST_MODE_LOAD, lists[k].count, lists[k].cursor);
            f.save_list = &s_save_list;
            save_list_check(ui, &f, "the save list");
        }
        /* Dragged by a finger, every one of twenty saves is on some page and can be tapped, also
         * where a small window shows fewer rows: the list hears how many, as from a present. */
        {
            unsigned reached = 0;
            save_list_open_rows(SAVELIST_MODE_LOAD, 20, 0);
            float page_density = 1.0f;
            DialogHitMap page;
            ace_ui_dialog_hits(&page, build(ui, &f, &page_density), f.pixel_w, f.pixel_h, &s_save_list, NULL);
            s_save_list.page = page.shown;
            for (int first = 0; first < 20 && page.shown; first += page.shown) {
                savelist_overlay_scroll(&s_save_list, first);
                save_list_check(ui, &f, "a list a finger scrolled");
                float density = 1.0f;
                DialogHitMap hits;
                ace_ui_dialog_hits(&hits, build(ui, &f, &density), f.pixel_w, f.pixel_h, &s_save_list, NULL);
                for (int r = 0; r < hits.shown; r++)
                    reached |= 1u << (dialog_hit_target(&hits, (hits.row[r][0] + hits.row[r][2]) / 2,
                                                        (hits.row[r][1] + hits.row[r][3]) / 2) - DIALOG_TAP_ROW);
            }
            CHECK(reached == 0xFFFFFu, "the rows reached on the pages of %d rows are 0x%X", page.shown, reached);
        }
        /* A title too long for its row is cut between characters and ends in an ellipsis. The
         * bytes drawn are checked one by one: a wrong ellipsis literal once drew three stray
         * characters there, which a measurement in block glyphs does not see. */
        for (int t = 0; t < 2; t++) {
            static const char long_ascii[] =
                "A synthetic save title far too long for its row at any window this test lays out, "
                "so it is always cut short";
            static const char long_kana[] =
                "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A"
                "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A"
                "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A"
                "\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88\xE3\x81\x8A";
            const char *title = t ? long_kana : long_ascii;
            SaveListEntry row;
            memset(&row, 0, sizeof(row));
            snprintf(row.name, sizeof(row.name), "SLOT01");
            snprintf(row.title, sizeof(row.title), "%s", title);
            snprintf(row.when, sizeof(row.when), "2026-11-30 21:05");
            row.exists = 1;
            CHECK(strlen(row.title) == strlen(title), "the long title does not fit the row's field");
            savelist_overlay_reset(&s_save_list);
            savelist_overlay_open(&s_save_list, SAVELIST_MODE_LOAD, &row, 1, 0);
            f.save_list = &s_save_list;
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            const NkUiTextRun *run = NULL;
            for (uint32_t i = 0; i < list->ncmd; i++)
                if (list->cmd[i].kind == NK_UI_DRAW_TEXT &&
                    list->cmd[i].element_id == ACE_UI_ID_SAVE_LIST_ROWS + 1u)
                    run = (const NkUiTextRun *)list->cmd[i].custom;
            CHECK(run != NULL, "the long title was not drawn");
            if (!run) continue;
            const unsigned char *b = (const unsigned char *)run->text;
            const size_t n = run->length;
            CHECK(n > 3u && b[n - 3u] == 0xE2u && b[n - 2u] == 0x80u && b[n - 1u] == 0xA6u,
                  "a cut title at %dx%d@%.2f does not end in the three bytes of U+2026", sizes[s].w,
                  sizes[s].h, sizes[s].scale);
            if (n <= 3u) continue;
            /* Before the ellipsis: a prefix of the title, each space drawn as a no-break space. */
            size_t at = 0;
            int prefix = 1;
            for (size_t k = 0; k + 3u < n && prefix; k++) {
                const unsigned char want = (unsigned char)title[at];
                if (want == ' ') {
                    prefix = b[k] == 0xC2u && k + 4u < n && b[k + 1u] == 0xA0u;
                    k++;
                } else {
                    prefix = want != 0u && b[k] == want;
                }
                at++;
            }
            CHECK(prefix, "a cut title at %dx%d@%.2f draws bytes that are not the title's", sizes[s].w,
                  sizes[s].h, sizes[s].scale);
            CHECK(at > 0u && title[at] != 0 && ((unsigned char)title[at] & 0xC0u) != 0x80u,
                  "a cut title at %dx%d@%.2f is not cut between characters (%zu of %zu bytes kept)",
                  sizes[s].w, sizes[s].h, sizes[s].scale, at, strlen(title));
            save_list_check(ui, &f, "a list with a title too long for its row");
        }
        /* Its delete question replaces the rows while it is up. */
        save_list_open_rows(SAVELIST_MODE_DELETE, 12, 4);
        (void)savelist_overlay_press(&s_save_list, MSGDIALOG_KEY_SELECT);
        CHECK(s_save_list.status == SAVELIST_OVERLAY_CONFIRM, "the delete question did not open");
        dialog_check(ui, &f, "the delete question");
        {
            float density = 1.0f;
            int box[4];
            const NkUiDrawList *list = build(ui, &f, &density);
            CHECK(!element_bounds(list, ACE_UI_ID_SAVE_LIST, box), "the rows show under the delete question");
            CHECK(element_bounds(list, ACE_UI_ID_DIALOG_HEAD, box), "the delete question does not name its save");
        }
        savelist_overlay_reset(&s_save_list);
        CHECK(!ace_ui_frame_wants(&f), "a closed list is wanted");
    }
    nk_ui_destroy(ui);
}

/* ---- the on-screen touch pad (#4211) --------------------------------------------------------
 * The pad's views: phones in landscape with no strips, with a display cutout's strip and with
 * the system's gesture strips; a 16:9 window; and a small one, where the layout is the smallest
 * one and drawn smaller, both of no known size; and screens whose size on the glass moves the pad
 * (#5859): a small phone, a foldable open, a 13-inch tablet and a nearly square handheld. */
typedef struct {
    int w, h;
    float scale;
    NkTouchArea area;
    const char *name;
} TouchPadCase;

/* What nk_touch_per_mm gives for a display scale, as a constant. */
#define PER_MM(scale) ((scale) * 160.0f / 25.4f)
static const TouchPadCase k_touch_pad_cases[] = {
    {2400, 1080, 2.75f, {0.0f, 0.0f, 2400.0f, 1080.0f, PER_MM(2.75f)}, "phone"},
    {2400, 1080, 2.75f, {110.0f, 0.0f, 2290.0f, 1080.0f, PER_MM(2.75f)}, "phone_cutout"},
    {2340, 1080, 2.5f, {0.0f, 0.0f, 2244.0f, 1017.0f, PER_MM(2.5f)}, "phone_gestures"},
    {1920, 1080, 1.0f, {48.0f, 24.0f, 1824.0f, 984.0f, 0.0f}, "wide_strips"},
    {960, 544, 1.0f, {0.0f, 0.0f, 960.0f, 544.0f, 0.0f}, "small"},
    {1136, 640, 2.0f, {0.0f, 0.0f, 1136.0f, 640.0f, PER_MM(2.0f)}, "small_phone"},
    {2152, 2076, 2.4375f, {0.0f, 130.0f, 2152.0f, 1946.0f, PER_MM(2.4375f)}, "foldable_open"},
    {2880, 1920, 2.0f, {0.0f, 48.0f, 2880.0f, 1824.0f, PER_MM(2.0f)}, "tablet"},
    {1240, 1080, 2.5f, {0.0f, 0.0f, 1240.0f, 1080.0f, PER_MM(2.5f)}, "handheld_square"},
};

static AceUiFrame frame_touch_pad(const TouchPadCase *c, NkTouchPadView *view, uint32_t pressed,
                                  uint8_t lx, uint8_t ly) {
    AceUiFrame f;
    memset(&f, 0, sizeof(f));
    memset(view, 0, sizeof(*view));
    view->area = c->area;
    view->pressed = pressed;
    view->lx = lx;
    view->ly = ly;
    f.pixel_w = c->w;
    f.pixel_h = c->h;
    f.display_scale = c->scale;
    f.now_s = 1.0;
    f.reduce_motion = 1;
    f.touch_pad = view;
    return f;
}

/* The words on L, R, Select and Start (#4211), as a text backend it wraps is asked to measure
 * them: the largest type size, in device px, each was measured at. */
static const char *const k_touch_label_words[4] = {"L", "R", "SELECT", "START"};
static const int k_touch_label_zones[4] = {NK_TOUCH_ZONE_L, NK_TOUCH_ZONE_R, NK_TOUCH_ZONE_SELECT,
                                           NK_TOUCH_ZONE_START};
typedef struct {
    const NkUiTextBackend *inner;
    int px[4];
} TouchLabelProbe;

static NkUiTextSize touch_label_measure(void *user, int font, int px, const char *s, size_t n) {
    TouchLabelProbe *p = (TouchLabelProbe *)user;
    for (int i = 0; i < 4; i++)
        if (strlen(k_touch_label_words[i]) == n && memcmp(s, k_touch_label_words[i], n) == 0 &&
            px > p->px[i])
            p->px[i] = px;
    return p->inner->measure(p->inner->user, font, px, s, n);
}

static int touch_label_shape(void *user, int font, int px, const char *s, size_t n,
                             NkUiGlyph *out, int max) {
    const TouchLabelProbe *p = (const TouchLabelProbe *)user;
    return p->inner->shape(p->inner->user, font, px, s, n, out, max);
}

static bool touch_label_raster(void *user, int font, int px, uint32_t glyph,
                               NkUiGlyphBitmap *out) {
    const TouchLabelProbe *p = (const TouchLabelProbe *)user;
    return p->inner->raster(p->inner->user, font, px, glyph, out);
}

/* The words' fit, laid out by `text` for case c: L and R are set at 0.36 to 0.44 of their
 * button's height (the owner asked for about 40 %); Select and Start at a quarter more than the
 * overlay's label type (NK_UI_TYPE_LABEL), within 1.2 and 1.3 times it at the case's density;
 * and each lies inside its zone with at least a twentieth of the zone's width and of its height
 * spare on each side. `report` prints each word's size and room. */
static void touch_pad_label_fit(const NkUiTextBackend *text, const TouchPadCase *c,
                                const char *what, int report) {
    TouchLabelProbe probe;
    NkUiTextBackend probing = {&probe, touch_label_measure, touch_label_shape, touch_label_raster, NULL};
    NkUiConfig config;
    NkTouchPadView view;
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    memset(&probe, 0, sizeof(probe));
    probe.inner = text;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &probing;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "%s: the label probe could not be made", what);
    if (!ui) return;
    AceUiFrame f = frame_touch_pad(c, &view, 0u, 128, 128);
    nk_touch_zones(&view.area, z);
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, &f, &density);
    const float label_px = (float)nk_ui_type(NK_UI_TYPE_LABEL, 0u).size_px * density;
    for (int i = 0; list && i < 4; i++) {
        const NkTouchZone *q = &z[k_touch_label_zones[i]];
        int words[4] = {0, 0, 0, 0};
        const NkUiId id = ACE_UI_ID_TOUCH_PAD_LABEL + (NkUiId)(4 * k_touch_label_zones[i]) + 2u;
        if (i < 2)
            CHECK((float)probe.px[i] >= 0.36f * q->h && (float)probe.px[i] <= 0.44f * q->h,
                  "%s: %s is set at %d px, expected about 40 %% of its %.1f px high button",
                  what, k_touch_label_words[i], probe.px[i], (double)q->h);
        else
            CHECK(probe.px[i] >= (int)(1.2f * label_px) &&
                      probe.px[i] <= (int)(1.3f * label_px + 0.5f),
                  "%s: %s is set at %d px, expected a quarter more than the label type's %.1f px",
                  what, k_touch_label_words[i], probe.px[i], (double)label_px);
        CHECK(element_bounds(list, id, words), "%s: %s has no words", what, k_touch_label_words[i]);
        const float mx = 0.05f * q->w, my = 0.05f * q->h;
        const float left = (float)words[0] - q->x, right = q->x + q->w - (float)words[2];
        const float top = (float)words[1] - q->y, bottom = q->y + q->h - (float)words[3];
        CHECK(left >= mx && right >= mx && top >= my && bottom >= my,
              "%s: %s's words %d,%d-%d,%d leave %.1f/%.1f/%.1f/%.1f px of its zone %.1f,%.1f "
              "%.1fx%.1f, expected at least %.1f across and %.1f down", what,
              k_touch_label_words[i], words[0], words[1], words[2], words[3], (double)left,
              (double)right, (double)top, (double)bottom, (double)q->x, (double)q->y,
              (double)q->w, (double)q->h, (double)mx, (double)my);
        if (report)
            printf("ace-ui-selftest: %s %s %d px (label type %.1f px), %dx%d in its %.0fx%.0f zone, "
                   "room %.0f/%.0f/%.0f/%.0f px\n", what, k_touch_label_words[i], probe.px[i],
                   (double)label_px, words[2] - words[0], words[3] - words[1], (double)q->w,
                   (double)q->h, (double)left, (double)right, (double)top, (double)bottom);
    }
    nk_ui_destroy(ui);
}

/* The face buttons' symbols and the D-pad's arrows (#4211): each symbol's (for the D-pad, each
 * arrow's) larger side, over its zone's radius, as drawn at the owner's first look review;
 * now 1.12 to 1.3 times that, every point of it inside 0.9 of the zone's radius. */
static const struct {
    int zone;
    float reviewed;
} k_touch_symbols[] = {
    {NK_TOUCH_ZONE_TRIANGLE, 1.015f},
    {NK_TOUCH_ZONE_CIRCLE, 0.950f},
    {NK_TOUCH_ZONE_CROSS, 0.798f},
    {NK_TOUCH_ZONE_SQUARE, 0.720f},
    {NK_TOUCH_ZONE_DPAD, 0.400f},
};

static void touch_pad_symbols(const TouchPadCase *c, const NkTouchZone *z, const NkUiShape *shapes,
                              size_t n) {
    for (size_t k = 0; k < sizeof(k_touch_symbols) / sizeof(k_touch_symbols[0]); k++) {
        const NkTouchZone *q = &z[k_touch_symbols[k].zone];
        const int per_shape = k_touch_symbols[k].zone == NK_TOUCH_ZONE_DPAD;
        float box[4] = {1e9f, 1e9f, -1e9f, -1e9f}, side = 0.0f, reach = 0.0f;
        int found = 0;
        /* Past the grounds, every shape but the stick's knob (the last) whose middle is in q. */
        for (size_t i = NK_TOUCH_ZONE_COUNT; i + 1u < n; i++) {
            const NkUiShape *s = &shapes[i];
            float pts[16][2];
            unsigned np = 0;
            if (s->kind == NK_UI_SHAPE_RECT) {
                const float r4[4][2] = {{s->v[0], s->v[1]}, {s->v[0] + s->v[2], s->v[1]},
                                        {s->v[0], s->v[1] + s->v[3]},
                                        {s->v[0] + s->v[2], s->v[1] + s->v[3]}};
                memcpy(pts, r4, sizeof(r4));
                np = 4u;
            } else if (s->kind == NK_UI_SHAPE_POLY) {
                for (np = 0; np < s->count && np < 8u; np++) {
                    pts[np][0] = s->v[2 * np];
                    pts[np][1] = s->v[2 * np + 1];
                }
            }
            if (np == 0u) continue;
            float mid[2] = {0.0f, 0.0f}, own[4] = {1e9f, 1e9f, -1e9f, -1e9f};
            for (unsigned p = 0; p < np; p++) {
                mid[0] += pts[p][0] / (float)np;
                mid[1] += pts[p][1] / (float)np;
            }
            if (hypotf(mid[0] - q->cx, mid[1] - q->cy) > q->r) continue;
            found = 1;
            for (unsigned p = 0; p < np; p++) {
                const float d = hypotf(pts[p][0] - q->cx, pts[p][1] - q->cy);
                if (d > reach) reach = d;
                own[0] = fminf(own[0], pts[p][0]);
                own[1] = fminf(own[1], pts[p][1]);
                own[2] = fmaxf(own[2], pts[p][0]);
                own[3] = fmaxf(own[3], pts[p][1]);
            }
            if (per_shape) side = fmaxf(side, fmaxf(own[2] - own[0], own[3] - own[1]));
            box[0] = fminf(box[0], own[0]);
            box[1] = fminf(box[1], own[1]);
            box[2] = fmaxf(box[2], own[2]);
            box[3] = fmaxf(box[3], own[3]);
        }
        if (!per_shape) side = fmaxf(box[2] - box[0], box[3] - box[1]);
        const float size = side / q->r, grow = size / k_touch_symbols[k].reviewed;
        CHECK(found && grow >= 1.12f && grow <= 1.3f,
              "%s: zone %d's symbol is %.3f of its radius, %.3f times its reviewed %.3f, expected "
              "1.12 to 1.3 times", c->name, k_touch_symbols[k].zone, (double)size, (double)grow,
              (double)k_touch_symbols[k].reviewed);
        CHECK(reach <= 0.9f * q->r, "%s: zone %d's symbol reaches %.3f of its radius", c->name,
              k_touch_symbols[k].zone, (double)(reach / q->r));
    }
}

/* Layout: a frame with only the pad is wanted; every zone's ground is exactly the zone fingers
 * press (nk_touch_zones, the mapping's table); the shapes stop at the room they are given; and
 * laid out, the pad's art draws over exactly the zones' extent in the image's pixels (the view
 * box is the image), with each zone's words inside it. */
static void cell_touch_pad(void) {
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &k_blocks;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "touch pad: nk_ui_create failed");
    for (size_t k = 0; k < sizeof(k_touch_pad_cases) / sizeof(k_touch_pad_cases[0]); k++) {
        const TouchPadCase *c = &k_touch_pad_cases[k];
        NkTouchPadView view;
        AceUiFrame f = frame_touch_pad(c, &view, 0u, 128, 128);
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        NkUiShape shapes[ACE_UI_TOUCH_PAD_SHAPES];
        NkTouchLayout layout = {0};
        layout.button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){500, 500, 150};
        view.layout = &layout;
        nk_touch_layout_zones(&view.area, view.layout, z);
        const NkUiShape *cross = &shapes[NK_TOUCH_ZONE_CROSS];
        CHECK(ace_ui_touch_pad_shapes(&view, shapes, ACE_UI_TOUCH_PAD_SHAPES) > NK_TOUCH_ZONE_CROSS &&
              cross->v[0] == z[NK_TOUCH_ZONE_CROSS].cx && cross->v[1] == z[NK_TOUCH_ZONE_CROSS].cy &&
              cross->v[2] == z[NK_TOUCH_ZONE_CROSS].r, "%s: custom Cross missed its zone", c->name);
        view.layout = NULL;
        nk_touch_zones(&view.area, z);
        CHECK(ace_ui_frame_wants(&f), "%s: a frame with only the touch pad is not wanted", c->name);
        const size_t n = ace_ui_touch_pad_shapes(&view, shapes, ACE_UI_TOUCH_PAD_SHAPES);
        CHECK(n > (size_t)NK_TOUCH_ZONE_COUNT && n <= ACE_UI_TOUCH_PAD_SHAPES,
              "%s: the pad has %u shapes", c->name, (unsigned)n);
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT && (size_t)i < n; i++) {
            const NkUiShape *s = &shapes[i];
            if (z[i].round) {
                CHECK(s->kind == NK_UI_SHAPE_CIRCLE && s->v[0] == z[i].cx && s->v[1] == z[i].cy &&
                      s->v[2] == z[i].r,
                      "%s: zone %d is drawn as kind %d at %.2f,%.2f r %.2f, pressed as a disc at "
                      "%.2f,%.2f r %.2f", c->name, i, (int)s->kind, (double)s->v[0], (double)s->v[1],
                      (double)s->v[2], (double)z[i].cx, (double)z[i].cy, (double)z[i].r);
            } else {
                CHECK(s->kind == NK_UI_SHAPE_RECT && s->v[0] == z[i].x && s->v[1] == z[i].y &&
                      s->v[2] == z[i].w && s->v[3] == z[i].h,
                      "%s: zone %d is drawn as kind %d at %.2f,%.2f %.2fx%.2f, pressed as the "
                      "rectangle %.2f,%.2f %.2fx%.2f", c->name, i, (int)s->kind, (double)s->v[0],
                      (double)s->v[1], (double)s->v[2], (double)s->v[3], (double)z[i].x,
                      (double)z[i].y, (double)z[i].w, (double)z[i].h);
            }
        }
        /* The extent of every zone, in the image's pixels. */
        float ext[4] = {z[0].x, z[0].y, z[0].x + z[0].w, z[0].y + z[0].h};
        for (int i = 1; i < NK_TOUCH_ZONE_COUNT; i++) {
            if (z[i].x < ext[0]) ext[0] = z[i].x;
            if (z[i].y < ext[1]) ext[1] = z[i].y;
            if (z[i].x + z[i].w > ext[2]) ext[2] = z[i].x + z[i].w;
            if (z[i].y + z[i].h > ext[3]) ext[3] = z[i].y + z[i].h;
        }
        float density = 1.0f;
        const NkUiDrawList *list = ui ? build(ui, &f, &density) : NULL;
        int art[4] = {0, 0, 0, 0};
        CHECK(list != NULL && element_bounds(list, ACE_UI_ID_TOUCH_PAD_ART, art),
              "%s: the pad's art drew nothing", c->name);
        CHECK(art[0] >= (int)ext[0] - 1 && art[0] <= (int)ext[0] + 1 &&
              art[1] >= (int)ext[1] - 1 && art[1] <= (int)ext[1] + 1 &&
              art[2] >= (int)(ext[2] + 0.5f) - 1 && art[2] <= (int)(ext[2] + 0.5f) + 1 &&
              art[3] >= (int)(ext[3] + 0.5f) - 1 && art[3] <= (int)(ext[3] + 0.5f) + 1,
              "%s: the pad's art covers %d,%d-%d,%d, its zones %.1f,%.1f-%.1f,%.1f", c->name, art[0],
              art[1], art[2], art[3], (double)ext[0], (double)ext[1], (double)ext[2], (double)ext[3]);
        /* Two upright bars level with the shoulders identify Pause, even on the smallest pad. */
        const float middle = z[NK_TOUCH_ZONE_PAUSE].cx;
        int bars = 0;
        for (size_t i = NK_TOUCH_ZONE_COUNT; i < n; i++) {
            const NkUiShape *s = &shapes[i];
            if (s->kind != NK_UI_SHAPE_RECT || s->v[3] <= s->v[2]) continue;
            if (s->v[1] < z[NK_TOUCH_ZONE_L].cy && s->v[1] + s->v[3] > z[NK_TOUCH_ZONE_L].cy &&
                fabsf(s->v[0] - middle) < z[NK_TOUCH_ZONE_PAUSE].r)
                bars |= s->v[0] + s->v[2] < middle ? 1 : s->v[0] > middle ? 2 : 0;
        }
        CHECK(bars == 3, "%s: Pause is missing its two bars", c->name);
        CHECK(!strcmp(c->name, "tablet") || !strcmp(c->name, "foldable_open") ||
                  fabsf(middle - (c->area.x + 0.5f * c->area.w)) < 0.01f,
              "%s: Pause is not midway between L and R", c->name);
        touch_pad_symbols(c, z, shapes, n);
        /* A held stick is drawn round the thumb (#5858), its knob in it; no other shape moves. */
        {
            NkUiShape moved[ACE_UI_TOUCH_PAD_SHAPES];
            const NkTouchZone *q = &z[NK_TOUCH_ZONE_STICK];
            view.stick_down = true;
            view.stick_x = q->cx + 0.7f * q->r;
            view.stick_y = q->cy - 0.4f * q->r;
            const size_t m = ace_ui_touch_pad_shapes(&view, moved, ACE_UI_TOUCH_PAD_SHAPES);
            CHECK(m == n, "%s: a held stick changes the number of shapes", c->name);
            for (size_t i = 0; i < n && m == n; i++) {
                const int stick = i == (size_t)NK_TOUCH_ZONE_STICK || i + 1u == n;
                const float x = stick ? view.stick_x : shapes[i].v[0];
                const float y = stick ? view.stick_y : shapes[i].v[1];
                CHECK(fabsf(moved[i].v[0] - x) < 0.01f && fabsf(moved[i].v[1] - y) < 0.01f &&
                          moved[i].v[2] == shapes[i].v[2],
                      "%s: with the stick held at %.1f,%.1f shape %u is at %.1f,%.1f", c->name,
                      (double)view.stick_x, (double)view.stick_y, (unsigned)i, (double)moved[i].v[0],
                      (double)moved[i].v[1]);
            }
            view.stick_down = false;
        }
        touch_pad_label_fit(&k_blocks, c, c->name, 0);
        static const int named[] = {NK_TOUCH_ZONE_L, NK_TOUCH_ZONE_R, NK_TOUCH_ZONE_SELECT,
                                    NK_TOUCH_ZONE_START};
        for (size_t i = 0; list && i < sizeof(named) / sizeof(named[0]); i++) {
            const NkTouchZone *q = &z[named[i]];
            int words[4] = {0, 0, 0, 0};
            const NkUiId id = ACE_UI_ID_TOUCH_PAD_LABEL + (NkUiId)(4 * named[i]) + 2u;
            CHECK(element_bounds(list, id, words), "%s: zone %d has no words", c->name, named[i]);
            CHECK(words[0] >= (int)q->x - 1 && words[1] >= (int)q->y - 1 &&
                  words[2] <= (int)(q->x + q->w) + 1 && words[3] <= (int)(q->y + q->h) + 1,
                  "%s: zone %d's words %d,%d-%d,%d lie outside it (%.1f,%.1f %.1fx%.1f)", c->name,
                  named[i], words[0], words[1], words[2], words[3], (double)q->x, (double)q->y,
                  (double)q->w, (double)q->h);
        }
    }
    /* No view: no shapes; room for five: five written and nothing past them. */
    {
        NkTouchPadView view;
        NkUiShape shapes[8];
        AceUiFrame f = frame_touch_pad(&k_touch_pad_cases[0], &view, 0u, 128, 128);
        memset(shapes, 0x5A, sizeof(shapes));
        CHECK(ace_ui_touch_pad_shapes(NULL, shapes, 8u) == 0u, "no view gave shapes");
        CHECK(ace_ui_touch_pad_shapes(&view, shapes, 5u) == 5u, "room for five did not give five");
        const unsigned char *rest = (const unsigned char *)&shapes[5];
        int untouched = 1;
        for (size_t i = 0; i < sizeof(shapes) - 5u * sizeof(shapes[0]); i++)
            if (rest[i] != 0x5A) untouched = 0;
        CHECK(untouched, "room for five: a shape was written past them");
        f.touch_pad = NULL;
        CHECK(!ace_ui_frame_wants(&f), "a frame with nothing on it is wanted");
    }
    nk_ui_destroy(ui);
}

/* ---- the notes beside the touch pad (#5939) -------------------------------------------------- */

static const TouchPadCase k_note_cases[] = {
    {1280, 720, 2.0f, {.x = 0.0f, .y = 0.0f, .w = 1280.0f, .h = 720.0f}, "small phone"},
    {2400, 1080, 2.75f, {.x = 110.0f, .y = 0.0f, .w = 2290.0f, .h = 1080.0f}, "phone, camera left"},
    {2400, 1080, 2.75f, {.x = 0.0f, .y = 0.0f, .w = 2290.0f, .h = 1080.0f}, "phone, camera right"},
    {2208, 1840, 2.625f, {.x = 0.0f, .y = 0.0f, .w = 2208.0f, .h = 1840.0f}, "foldable"},
    {2560, 1600, 2.0f, {.x = 0.0f, .y = 0.0f, .w = 2560.0f, .h = 1600.0f}, "tablet"},
};

static const struct { NkUiId id; const char *name; } k_notes[] = {
    {ACE_UI_ID_READOUT, "readout"}, {ACE_UI_ID_LOGIC, "slowed-logic warning"},
    {ACE_UI_ID_CHEATS, "cheats marker"}, {ACE_UI_ID_NOTICE, "launch notice"},
    {ACE_UI_ID_HOST_TOAST, "toast"}, {ACE_UI_ID_HOST_NOTICE, "render notice"},
    {ACE_UI_ID_CAPTION, "movie caption"},
};
#define NOTE_COUNT (sizeof(k_notes) / sizeof(k_notes[0]))
#define NOTE_TOP_CHIPS 0x07u
#define NOTE_ALL_TOAST 0x37u    /* everything that can show at once: the toast takes the launch notice's place */
#define NOTE_ALL_LAUNCH 0x2Fu
#define NOTE_CAPTION_OVER_HOST 0x60u
static const char k_pad_caption[] = "A short line of a caption\nand the other half of it.";

/* The notes in `mask` (bits of k_notes), at the longest their texts get. */
static AceUiFrame frame_notes(const TouchPadCase *c, NkTouchPadView *view, unsigned mask) {
    AceUiFrame f = frame_touch_pad(c, view, 0u, 128, 128);
    if (mask & 1u) f.readout = "\xE2\x96\xB2 87%  26 FPS  DEVICE LIMITED";
    if (mask & 2u) f.logic_notice = k_logic;
    if (mask & 4u) f.cheats_marker = k_cheats;
    if (mask & 8u) {
        f.notice_head = "Enhanced";
        f.notice = "16x filtering \xC2\xB7 crisp keyboard \xC2\xB7 speed readout \xC2\xB7 smooth motion";
        f.notice_alpha = 1.0f;
    }
    if (mask & 16u) {
        f.host_toast_head = "Achievement unlocked";
        f.host_toast = "Finish the first cup without a single retry";
        f.host_toast_detail = "25 points";
        f.host_toast_unlock = 1;
        f.host_toast_alpha = 1.0f;
    }
    if (mask & 32u) {
        f.host_notice_head = k_host_head;
        f.host_notice = k_host_words;
        f.host_notice_hint = k_host_hint;
    }
    if (mask & 64u) f.caption = k_pad_caption;
    return f;
}

static const NkUiDrawList *build_at_text_size(NkUi *ui, const AceUiFrame *f, int pct) {
    NkUiViewport vp;
    ace_ui_viewport(f, &vp);
    vp.text_size_pct = pct;
    nk_ui_set_viewport(ui, &vp);
    nk_ui_begin(ui, f->now_s);
    ace_ui_layout(ui, f);
    return nk_ui_end(ui);
}

/* Whether any run of the list ends in an ellipsis: words that do not show. */
static int notes_cut(const NkUiDrawList *list) {
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        if (run->length >= 3u && memcmp(run->text + run->length - 3u, "\xE2\x80\xA6", 3u) == 0) return 1;
    }
    return 0;
}

/* Each note of the mask is drawn, whole, inside the pad's area, and meets no zone and no other
 * note. `crowded`: more than fits beside the zones, so a note may lie over them. */
static void notes_check(NkUi *ui, const TouchPadCase *c, unsigned mask, int pct, int crowded) {
    NkTouchPadView view;
    AceUiFrame f = frame_notes(c, &view, mask);
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    int box[NOTE_COUNT][4];
    nk_touch_zones(&view.area, z);
    const NkUiDrawList *list = build_at_text_size(ui, &f, pct);
    CHECK(list != NULL, "%s, notes 0x%x at %d %%: the frame was dropped", c->name, mask, pct);
    if (!list) return;
    CHECK(crowded || !notes_cut(list), "%s, notes 0x%x at %d %%: words are cut", c->name, mask, pct);
    for (size_t n = 0; n < NOTE_COUNT; n++) {
        if (!(mask & (1u << n))) continue;
        const int found = element_bounds(list, k_notes[n].id, box[n]);
        const int *b = box[n];
        CHECK(found, "%s, notes 0x%x at %d %%: no %s", c->name, mask, pct, k_notes[n].name);
        if (!found) return;
        CHECK((float)b[0] >= c->area.x && (float)b[1] >= c->area.y &&
              (float)b[2] <= c->area.x + c->area.w && (float)b[3] <= c->area.y + c->area.h,
              "%s, notes 0x%x at %d %%: the %s (%d,%d)-(%d,%d) leaves the pad's area", c->name, mask,
              pct, k_notes[n].name, b[0], b[1], b[2], b[3]);
        if (crowded) continue;
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++)
            CHECK((float)b[0] >= z[i].x + z[i].w || (float)b[2] <= z[i].x ||
                  (float)b[1] >= z[i].y + z[i].h || (float)b[3] <= z[i].y,
                  "%s, notes 0x%x at %d %%: the %s (%d,%d)-(%d,%d) meets zone %d (%.0f,%.0f)-(%.0f,%.0f)",
                  c->name, mask, pct, k_notes[n].name, b[0], b[1], b[2], b[3], i, (double)z[i].x,
                  (double)z[i].y, (double)(z[i].x + z[i].w), (double)(z[i].y + z[i].h));
        for (size_t m = 0; m < n; m++)
            if (mask & (1u << m))
                CHECK(!rects_meet(b, box[m]), "%s, notes 0x%x at %d %%: the %s and the %s overlap",
                      c->name, mask, pct, k_notes[n].name, k_notes[m].name);
    }
}

static void notes_beside_touch_pad(const NkUiTextBackend *text) {
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = text;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "notes: nk_ui_create failed");
    if (!ui) return;
    for (size_t k = 0; k < sizeof(k_note_cases) / sizeof(k_note_cases[0]); k++) {
        const TouchPadCase *c = &k_note_cases[k];
        const int small = k == 0, tablet = k + 1u == sizeof(k_note_cases) / sizeof(k_note_cases[0]);
        for (int pct = 100; pct <= 150; pct += 50) {
            for (size_t n = 0; n < NOTE_COUNT; n++) notes_check(ui, c, 1u << n, pct, 0);
            notes_check(ui, c, NOTE_TOP_CHIPS, pct, 0);
            /* Together they are one column where a place takes it: on a phone, at 100 %. */
            if (k == 1 && pct == 100) {
                NkTouchPadView view;
                AceUiFrame f = frame_notes(c, &view, NOTE_TOP_CHIPS);
                int b[3][4] = {{0}};
                const NkUiDrawList *list = build_at_text_size(ui, &f, pct);
                for (int n = 0; list && n < 3; n++) (void)element_bounds(list, k_notes[n].id, b[n]);
                CHECK(b[0][0] == b[1][0] && b[1][0] == b[2][0] && b[1][1] > b[0][3] && b[2][1] > b[1][3],
                      "%s: the chips at %d,%d %d,%d and %d,%d are not a column", c->name, b[0][0], b[0][1],
                      b[1][0], b[1][1], b[2][0], b[2][1]);
            }
            /* Everything at once: at 150 % too much for all but a tablet, and with a toast for a
             * small phone at any size. */
            const int crowded = pct > 100 && !tablet;
            /* MUTANT: pad_notes leaves the caption out -- no movie caption. */
            notes_check(ui, c, NOTE_CAPTION_OVER_HOST, pct, crowded);
            notes_check(ui, c, NOTE_ALL_TOAST, pct, crowded || small);
            notes_check(ui, c, NOTE_ALL_LAUNCH, pct, crowded);
        }
    }
    /* No place beside the zones: the note is over the picture's top middle, whole. */
    {
        static const TouchPadCase tiny = {640, 420, 1.0f, {.x = 0.0f, .y = 0.0f, .w = 640.0f, .h = 420.0f},
                                          "tiny"};
        NkTouchPadView view;
        AceUiFrame f = frame_notes(&tiny, &view, 32u);
        int b[4] = {0, 0, 0, 0};
        const NkUiDrawList *list = build_at_text_size(ui, &f, 150);
        CHECK(list && element_bounds(list, ACE_UI_ID_HOST_NOTICE, b), "tiny: no render notice");
        CHECK(b[1] <= 20 && abs(b[0] + b[2] - 640) <= 3 && !notes_cut(list),
              "tiny: the render notice (%d,%d)-(%d,%d) is not whole at the top middle", b[0], b[1],
              b[2], b[3]);
    }
    /* Without the pad the notes are where they were: the corners. */
    {
        NkTouchPadView view;
        AceUiFrame f = frame_notes(&k_note_cases[1], &view, 0x31u);
        int left[4] = {0, 0, 0, 0}, right[4] = {0, 0, 0, 0}, foot[4] = {0, 0, 0, 0};
        float density = 1.0f;
        f.touch_pad = NULL;
        const NkUiDrawList *list = build(ui, &f, &density);
        const int edge = (int)(16.0f * density + 0.5f);
        CHECK(list && element_bounds(list, ACE_UI_ID_READOUT, left) &&
              element_bounds(list, ACE_UI_ID_HOST_TOAST, right) &&
              element_bounds(list, ACE_UI_ID_HOST_NOTICE, foot), "no pad: a note is missing");
        CHECK(abs(left[0] - edge) <= 1 && abs(left[1] - edge) <= 1 &&
              abs(right[2] - (2400 - edge)) <= 1 && abs(right[1] - edge) <= 1 &&
              abs(foot[0] - edge) <= 1 && abs(foot[3] - (1080 - edge)) <= 1,
              "no pad: the readout (%d,%d), the toast (%d,%d) or the render notice (%d,%d) left its corner",
              left[0], left[1], right[2], right[1], foot[0], foot[3]);
    }
    nk_ui_destroy(ui);
}

/* The places kept between presents: the second present of the same notes measures only what drawing
 * them needs, and a present that differs in one thing is drawn as one laid out anew. */
static unsigned s_measured;
static NkUiTextSize text_measure_counted(void *user, int font, int px, const char *s, size_t n) {
    s_measured++;
    return text_measure_shaped(user, font, px, s, n);
}

static const NkUiDrawList *build_kept(NkUi *ui, AceUiNotes *notes, const AceUiFrame *f) {
    NkUiViewport vp;
    ace_ui_viewport(f, &vp);
    nk_ui_set_viewport(ui, &vp);
    nk_ui_begin(ui, f->now_s);
    ace_ui_layout_kept(ui, notes, f);
    return nk_ui_end(ui);
}

static void cell_notes_kept(void) {
    static const NkUiTextBackend counted = {NULL, text_measure_counted, text_shape, text_raster, NULL};
    static const char *const k_changes[] = {
        "nothing", "readout", "logic", "cheats", "host head", "host words", "host hint", "toast head", "toast",
        "toast detail", "no toast", "launch head", "launch words", "camera side", "window", "density", "fade",
        "size on the glass", "movie caption"};
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &counted;
    NkUi *ui = nk_ui_create(&config), *anew = nk_ui_create(&config);
    AceUiNotes *notes = ace_ui_notes_create();
    CHECK(ui && anew && notes, "kept notes: nothing to lay out with");
    if (!ui || !anew || !notes) return;
    for (int launch = 0; launch < 2; launch++) {
        for (size_t c = 0; c < sizeof(k_changes) / sizeof(k_changes[0]); c++) {
            TouchPadCase at = k_note_cases[1];
            const unsigned mask = launch ? NOTE_ALL_LAUNCH : NOTE_ALL_TOAST;
            NkTouchPadView view;
            AceUiFrame f = frame_notes(&at, &view, mask);
            s_measured = 0;
            CHECK(build_kept(ui, notes, &f) != NULL, "kept notes: the frame was dropped");
            const unsigned first = s_measured;
            if (c == 13) at.area.x = 0.0f;
            if (c == 14) { at.w = 2208; at.h = 1840; at.area.w = 2098.0f; at.area.h = 1840.0f; }
            if (c == 15) at.scale = 2.0f;
            if (c == 17) at.area.per_mm = PER_MM(1.5f);   /* the pad is smaller and sits lower (#5859) */
            f = frame_notes(&at, &view, mask);
            if (c == 1) f.readout = "100%";
            if (c == 2) f.logic_notice = "Slow";
            if (c == 3) f.cheats_marker = NULL;
            if (c == 4) f.host_notice_head = NULL;
            if (c == 5) f.host_notice = "Short.";
            if (c == 6) f.host_notice_hint = NULL;
            if (c == 7) f.host_toast_head = NULL;
            if (c == 8) f.host_toast = "Done";
            if (c == 9) f.host_toast_detail = NULL;
            if (c == 10) f.host_toast_alpha = 0.0f;
            if (c == 11) f.notice_head = "A heading that is wider than each of the lines of the list";
            if (c == 12) f.notice = "16x filtering";
            if (c == 16) f.notice_alpha = f.host_toast_alpha = 0.5f;
            if (c == 18) f.caption = k_pad_caption;
            s_measured = 0;
            const NkUiDrawList *kept = build_kept(ui, notes, &f);
            const unsigned again = s_measured;
            const NkUiDrawList *fresh = build_kept(anew, NULL, &f);
            CHECK(kept && fresh, "kept notes, %s: the frame was dropped", k_changes[c]);
            if (!kept || !fresh) continue;
            if (c == 0 || c == 16)
                CHECK(again * 2u < first, "kept notes, %s: %u measurements, %u for the first present", k_changes[c],
                      again, first);
            int same = kept->ncmd == fresh->ncmd;
            for (uint32_t i = 0; same && i < kept->ncmd; i++)
                same = kept->cmd[i].element_id == fresh->cmd[i].element_id &&
                       memcmp(kept->cmd[i].bounds, fresh->cmd[i].bounds, sizeof(kept->cmd[i].bounds)) == 0;
            CHECK(same, "kept notes, another %s (%s): not as laid out anew", k_changes[c], launch ? "launch notice" : "toast");
        }
    }
    ace_ui_notes_destroy(notes);
    nk_ui_destroy(anew);
    nk_ui_destroy(ui);
}

/* ---- gpu ------------------------------------------------------------------------------------- */

typedef struct {
    PFN_vkGetInstanceProcAddr gipa;
    VkInstance instance;
    VkPhysicalDevice physical;
    VkDevice device;
    uint32_t family;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cb;
    VkFence fence;
    VkImage image;
    VkDeviceMemory image_memory;
    VkBuffer readback;
    VkDeviceMemory readback_memory;
    void *pixels;
} Gpu;

static Gpu g;

#define GPU_FN(name) static PFN_vk##name name
GPU_FN(CreateInstance); GPU_FN(DestroyInstance); GPU_FN(EnumeratePhysicalDevices);
GPU_FN(GetPhysicalDeviceQueueFamilyProperties); GPU_FN(GetPhysicalDeviceMemoryProperties);
GPU_FN(CreateDevice); GPU_FN(DestroyDevice); GPU_FN(GetDeviceProcAddr); GPU_FN(GetDeviceQueue);
GPU_FN(CreateCommandPool); GPU_FN(DestroyCommandPool); GPU_FN(AllocateCommandBuffers);
GPU_FN(CreateFence); GPU_FN(DestroyFence); GPU_FN(WaitForFences); GPU_FN(ResetFences);
GPU_FN(CreateImage); GPU_FN(DestroyImage); GPU_FN(GetImageMemoryRequirements);
GPU_FN(CreateBuffer); GPU_FN(DestroyBuffer); GPU_FN(GetBufferMemoryRequirements);
GPU_FN(AllocateMemory); GPU_FN(FreeMemory); GPU_FN(BindImageMemory); GPU_FN(BindBufferMemory);
GPU_FN(MapMemory); GPU_FN(BeginCommandBuffer); GPU_FN(EndCommandBuffer); GPU_FN(ResetCommandBuffer);
GPU_FN(CmdPipelineBarrier); GPU_FN(CmdClearColorImage); GPU_FN(CmdCopyImageToBuffer);
GPU_FN(QueueSubmit); GPU_FN(DeviceWaitIdle);
#undef GPU_FN

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    GetPhysicalDeviceMemoryProperties(g.physical, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static int gpu_open(char *why, size_t cap, int w, int h) {
#if defined(_WIN32)
    HMODULE lib = LoadLibraryA("vulkan-1.dll");
    if (lib) g.gipa = (PFN_vkGetInstanceProcAddr)(void (*)(void))GetProcAddress(lib, "vkGetInstanceProcAddr");
#elif defined(__APPLE__)
    static const char *const candidates[] = {
        "libvulkan.1.dylib",
        "libvulkan.dylib",
        "/opt/homebrew/lib/libvulkan.1.dylib",
        "/usr/local/lib/libvulkan.1.dylib",
        "libMoltenVK.dylib",
        "/opt/homebrew/lib/libMoltenVK.dylib",
    };
    void *lib = NULL;
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]) && !lib; i++)
        lib = dlopen(candidates[i], RTLD_NOW | RTLD_LOCAL);
    if (lib) *(void **)&g.gipa = dlsym(lib, "vkGetInstanceProcAddr");
#else
    void *lib = dlopen("libvulkan.so.1", RTLD_NOW | RTLD_LOCAL);
    if (lib) *(void **)&g.gipa = dlsym(lib, "vkGetInstanceProcAddr");
#endif
    if (!g.gipa) { snprintf(why, cap, "no Vulkan loader"); return 0; }
    CreateInstance = (PFN_vkCreateInstance)g.gipa(VK_NULL_HANDLE, "vkCreateInstance");
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "ace_ui_selftest", 1, NULL, 0,
                              VK_API_VERSION_1_1 };
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof(ici));
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
#if defined(__APPLE__)
    /* Only macOS asks for portability drivers (MoltenVK is one); elsewhere it could list a translation
     * driver next to the real one (#3390). */
    PFN_vkEnumerateInstanceExtensionProperties enum_inst_ext =
        (PFN_vkEnumerateInstanceExtensionProperties)g.gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties");
    const char *inst_ext[1];
    if (enum_inst_ext) {
        uint32_t nx = 0;
        VkExtensionProperties *xs = NULL;
        if (enum_inst_ext(NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
            (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
            if (enum_inst_ext(NULL, &nx, xs) == VK_SUCCESS) {
                for (uint32_t i = 0; i < nx; i++) {
                    if (strcmp(xs[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                        inst_ext[0] = "VK_KHR_portability_enumeration";
                        ici.enabledExtensionCount = 1;
                        ici.ppEnabledExtensionNames = inst_ext;
                        ici.flags |= (VkInstanceCreateFlags)0x00000001u;
                        break;
                    }
                }
            }
            free(xs);
        }
    }
#endif
    if (!CreateInstance || CreateInstance(&ici, NULL, &g.instance) != VK_SUCCESS) {
        snprintf(why, cap, "no usable Vulkan driver");
        return 0;
    }
#define INST(name) name = (PFN_vk##name)g.gipa(g.instance, "vk" #name)
    INST(DestroyInstance); INST(EnumeratePhysicalDevices); INST(GetPhysicalDeviceQueueFamilyProperties);
    INST(GetPhysicalDeviceMemoryProperties); INST(CreateDevice); INST(GetDeviceProcAddr);
#undef INST
    VkPhysicalDevice devs[8];
    uint32_t nd = 8;
    if (EnumeratePhysicalDevices(g.instance, &nd, devs) < VK_SUCCESS || nd == 0) {
        snprintf(why, cap, "no Vulkan device");
        return 0;
    }
    for (uint32_t d = 0; d < nd && !g.physical; d++) {
        VkQueueFamilyProperties qf[16];
        uint32_t nq = 16;
        GetPhysicalDeviceQueueFamilyProperties(devs[d], &nq, qf);
        for (uint32_t q = 0; q < nq; q++)
            if (qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) { g.physical = devs[d]; g.family = q; break; }
    }
    if (!g.physical) { snprintf(why, cap, "no graphics queue"); return 0; }
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof(qci));
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = g.family;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *dev_ext[1];
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof(dci));
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    {
        PFN_vkEnumerateDeviceExtensionProperties enum_dev_ext =
            (PFN_vkEnumerateDeviceExtensionProperties)g.gipa(g.instance, "vkEnumerateDeviceExtensionProperties");
        if (enum_dev_ext) {
            uint32_t nx = 0;
            VkExtensionProperties *xs = NULL;
            if (enum_dev_ext(g.physical, NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
                (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
                if (enum_dev_ext(g.physical, NULL, &nx, xs) == VK_SUCCESS) {
                    for (uint32_t i = 0; i < nx; i++) {
                        if (strcmp(xs[i].extensionName, "VK_KHR_portability_subset") == 0) {
                            dev_ext[0] = "VK_KHR_portability_subset";
                            dci.enabledExtensionCount = 1;
                            dci.ppEnabledExtensionNames = dev_ext;
                            break;
                        }
                    }
                }
                free(xs);
            }
        }
    }
    if (CreateDevice(g.physical, &dci, NULL, &g.device) != VK_SUCCESS) {
        /* A device with the queue is there, and could not be made: a failure, not a skip. */
        snprintf(why, cap, "vkCreateDevice failed");
        return -1;
    }
#define DEV(name) name = (PFN_vk##name)GetDeviceProcAddr(g.device, "vk" #name)
    DEV(DestroyDevice); DEV(GetDeviceQueue); DEV(CreateCommandPool); DEV(DestroyCommandPool);
    DEV(AllocateCommandBuffers); DEV(CreateFence); DEV(DestroyFence); DEV(WaitForFences);
    DEV(ResetFences); DEV(CreateImage); DEV(DestroyImage); DEV(GetImageMemoryRequirements);
    DEV(CreateBuffer); DEV(DestroyBuffer); DEV(GetBufferMemoryRequirements); DEV(AllocateMemory);
    DEV(FreeMemory); DEV(BindImageMemory); DEV(BindBufferMemory); DEV(MapMemory);
    DEV(BeginCommandBuffer); DEV(EndCommandBuffer); DEV(ResetCommandBuffer); DEV(CmdPipelineBarrier);
    DEV(CmdClearColorImage); DEV(CmdCopyImageToBuffer); DEV(QueueSubmit); DEV(DeviceWaitIdle);
#undef DEV
    GetDeviceQueue(g.device, g.family, 0, &g.queue);
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, NULL,
                                    VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, g.family };
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
                                        VK_NULL_HANDLE, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkFenceCreateInfo fci = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, NULL, 0 };
    if (CreateCommandPool(g.device, &pci, NULL, &g.pool) != VK_SUCCESS) return -1;
    cai.commandPool = g.pool;
    if (AllocateCommandBuffers(g.device, &cai, &g.cb) != VK_SUCCESS ||
        CreateFence(g.device, &fci, NULL, &g.fence) != VK_SUCCESS) return -1;
    /* The stand-in swapchain image: the formats and usage the presenter's images have. */
    VkImageCreateInfo ii;
    memset(&ii, 0, sizeof(ii));
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = VK_FORMAT_B8G8R8A8_UNORM;
    ii.extent.width = (uint32_t)w;
    ii.extent.height = (uint32_t)h;
    ii.extent.depth = 1;
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    VkMemoryRequirements mr;
    if (CreateImage(g.device, &ii, NULL, &g.image) != VK_SUCCESS) return -1;
    GetImageMemoryRequirements(g.device, g.image, &mr);
    VkMemoryAllocateInfo mai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
                                 memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) };
    if (mai.memoryTypeIndex == UINT32_MAX || AllocateMemory(g.device, &mai, NULL, &g.image_memory) != VK_SUCCESS ||
        BindImageMemory(g.device, g.image, g.image_memory, 0) != VK_SUCCESS) return -1;
    VkBufferCreateInfo bi;
    memset(&bi, 0, sizeof(bi));
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (CreateBuffer(g.device, &bi, NULL, &g.readback) != VK_SUCCESS) return -1;
    GetBufferMemoryRequirements(g.device, g.readback, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX || AllocateMemory(g.device, &mai, NULL, &g.readback_memory) != VK_SUCCESS ||
        BindBufferMemory(g.device, g.readback, g.readback_memory, 0) != VK_SUCCESS ||
        MapMemory(g.device, g.readback_memory, 0, VK_WHOLE_SIZE, 0, &g.pixels) != VK_SUCCESS) return -1;
    return 1;
}

static void gpu_close(void) {
    if (g.device) {
        DeviceWaitIdle(g.device);
        if (g.readback) DestroyBuffer(g.device, g.readback, NULL);
        if (g.readback_memory) FreeMemory(g.device, g.readback_memory, NULL);
        if (g.image) DestroyImage(g.device, g.image, NULL);
        if (g.image_memory) FreeMemory(g.device, g.image_memory, NULL);
        if (g.fence) DestroyFence(g.device, g.fence, NULL);
        if (g.pool) DestroyCommandPool(g.device, g.pool, NULL);
        DestroyDevice(g.device, NULL);
    }
    if (g.instance) DestroyInstance(g.instance, NULL);
    /* Closed twice, or opened again at another size, it starts from nothing. */
    memset(&g, 0, sizeof(g));
}

static void barrier(VkImageLayout from, VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                    VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage) {
    VkImageMemoryBarrier b;
    memset(&b, 0, sizeof(b));
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = src;
    b.dstAccessMask = dst;
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = g.image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    CmdPipelineBarrier(g.cb, src_stage, dst_stage, 0, 0, NULL, 0, NULL, 1, &b);
}

/* What the last present says became of its open dialog (ace_ui_record, #3507, #5931). */
static DialogUiReport s_dialog_report;
/* A list of another AceUi's, recorded after the pass in the same present, as the menu over a running
 * game is (#5853), and whether it drew. NULL: none. */
static AceUi *s_over_ui;
static const NkUiDrawList *s_over_list;
static float s_over_density;
static int s_over_drew;

/* One present: clear to the "game frame" colour, the pass, read back. Returns the pass's result. */
static int present(AceUi *ui, const AceUiFrame *f, int w, int h, uint32_t slot) {
    VkCommandBufferBeginInfo bbi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, NULL,
                                     VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, NULL };
    ResetCommandBuffer(g.cb, 0);
    BeginCommandBuffer(g.cb, &bbi);
    barrier(VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue frame_colour = {{0.25f, 0.5f, 0.75f, 1.0f}};
    VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    CmdClearColorImage(g.cb, g.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &frame_colour, 1, &rng);
    VkImage images[1] = { g.image };
    AceUiTarget t;
    memset(&t, 0, sizeof(t));
    t.cmd = g.cb;
    t.frame_slot = slot;
    t.format = VK_FORMAT_B8G8R8A8_UNORM;
    t.extent.width = (uint32_t)w;
    t.extent.height = (uint32_t)h;
    t.images = images;
    t.image_count = 1;
    t.image_index = 0;
    t.swapchain_gen = 1;
    int drew = ace_ui_record(ui, &t, f, &s_dialog_report, NULL);
    s_over_drew = s_over_ui ? ace_ui_record_list(s_over_ui, &t, s_over_list, s_over_density) : 0;
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy c;
    memset(&c, 0, sizeof(c));
    c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    c.imageSubresource.layerCount = 1;
    c.imageExtent.width = (uint32_t)w;
    c.imageExtent.height = (uint32_t)h;
    c.imageExtent.depth = 1;
    CmdCopyImageToBuffer(g.cb, g.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g.readback, 1, &c);
    EndCommandBuffer(g.cb);
    VkSubmitInfo si;
    memset(&si, 0, sizeof(si));
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &g.cb;
    ResetFences(g.device, 1, &g.fence);
    if (QueueSubmit(g.queue, 1, &si, g.fence) != VK_SUCCESS) return -1;
    WaitForFences(g.device, 1, &g.fence, VK_TRUE, UINT64_MAX);
    return drew;
}

static uint32_t pixel(int w, int x, int y) {
    const uint8_t *p = (const uint8_t *)g.pixels + ((size_t)y * (size_t)w + (size_t)x) * 4u;
    return ((uint32_t)p[2] << 16) | ((uint32_t)p[1] << 8) | p[0];   /* BGRA -> 0xRRGGBB */
}

/* Whether the clear colour read back is the UNORM8 value of {0.25, 0.5, 0.75}, within one level for
 * the device's rounding. */
static int is_frame_colour(uint32_t c) {
    static const int want[3] = { 64, 128, 191 };   /* 0.25, 0.5 and 0.75 of 255, R G B */
    for (int k = 0; k < 3; k++) {
        const int got = (int)((c >> (16 - 8 * k)) & 0xFFu);
        if (got < want[k] - 1 || got > want[k] + 1) return 0;
    }
    return 1;
}

/* Every pixel of the read-back image that no command of frame f's draw list covers is the game
 * frame's colour: the pass drew nowhere else. The list is laid out again here, with the pass's text
 * backend, and a command covers its bounds. */
static void check_outside(const NkUiTextBackend *text, const AceUiFrame *f, int w, int h, uint32_t frame_colour,
                          const char *what) {
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = text;
    NkUi *probe = nk_ui_create(&config);
    float density = 1.0f;
    const NkUiDrawList *list = probe ? build(probe, f, &density) : NULL;
    unsigned char *covered = (unsigned char *)calloc((size_t)w * (size_t)h, 1u);
    CHECK(list != NULL && covered != NULL, "%s: the frame could not be laid out to check the pixels outside it", what);
    if (list && covered) {
        for (uint32_t i = 0; i < list->ncmd; i++) {
            const NkUiDrawCmd *c = &list->cmd[i];
            if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
            const int x0 = c->bounds[0] < 0 ? 0 : c->bounds[0], y0 = c->bounds[1] < 0 ? 0 : c->bounds[1];
            const int x1 = c->bounds[2] > w ? w : c->bounds[2], y1 = c->bounds[3] > h ? h : c->bounds[3];
            for (int y = y0; y < y1; y++)
                if (x1 > x0) memset(covered + (size_t)y * (size_t)w + (size_t)x0, 1, (size_t)(x1 - x0));
        }
        unsigned changed = 0;
        int first_x = -1, first_y = -1;
        uint32_t first = 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (covered[(size_t)y * (size_t)w + (size_t)x] || pixel(w, x, y) == frame_colour) continue;
                if (!changed) { first_x = x; first_y = y; first = pixel(w, x, y); }
                changed++;
            }
        CHECK(changed == 0, "%s: %u pixel(s) outside every element changed, the first at (%d,%d) is %06x, "
              "not %06x", what, changed, first_x, first_y, first, frame_colour);
    }
    free(covered);
    nk_ui_destroy(probe);
}

static void write_ppm(const char *path, int w, int h) {
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c = pixel(w, x, y);
            unsigned char rgb[3] = { (unsigned char)(c >> 16), (unsigned char)(c >> 8), (unsigned char)c };
            fwrite(rgb, 1, 3, f);
        }
    fclose(f);
}

#if defined(NK_UI_WITH_SDL_TTF)
/* Set when the SDL3_ttf library could not be loaded at run time: the font legs are a named SKIP
 * (exit 77), never a silent pass. */
static int s_fonts_skipped;

/* The launcher's fonts from a player folder, as the overlay host registers them. Without the
 * SDL3_ttf library the font legs skip by name; with it, a font that does not load from the folder
 * the run was given is a failure. */
static NkUiTtf *fonts_open(const char *root) {
    NkUiTtf *ttf = nk_ui_ttf_create(NULL, 0);
    if (!ttf) {
        if (!s_fonts_skipped)
            printf("SKIP ace-ui-selftest fonts: the SDL3_ttf library could not be loaded (%s); the launcher's "
                   "fonts were not laid out or drawn\n", nk_ui_ttf_last_error());
        s_fonts_skipped = 1;
        return NULL;
    }
    for (int font = 0; font < NK_UI_FONT_COUNT; font++) {
        char path[1024];
        snprintf(path, sizeof(path), "%s/%s", root, nk_ui_font_path(font));
        if (!nk_ui_ttf_add_font(ttf, font, path)) {
            CHECK(0, "the launcher's font %s could not be loaded (%s)", path, nk_ui_ttf_last_error());
            nk_ui_ttf_destroy(ttf);
            return NULL;
        }
    }
    for (int font = 0; font < NK_UI_FONT_COUNT; font++) {
        if (font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN) continue;
        if (font != NK_UI_FONT_BODY) (void)nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_BODY);
        (void)nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_CJK);
        (void)nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_KOREAN);
    }
    return ttf;
}
#endif

static int box_inside(const int inner[4], const int outer[4]) {
    return inner[0] >= outer[0] && inner[1] >= outer[1] && inner[2] <= outer[2] &&
           inner[3] <= outer[3];
}

/* With the block glyphs, whose runs are wider than any font's here, and the launcher's fonts. */
static void cell_notes_beside_touch_pad(const char *fonts_root) {
    notes_beside_touch_pad(&k_shaped);
#if defined(NK_UI_WITH_SDL_TTF)
    NkUiTtf *ttf = fonts_root ? fonts_open(fonts_root) : NULL;
    if (ttf) {
        NkUiTextBackend ttf_text = nk_ui_ttf_backend(ttf);
        notes_beside_touch_pad(&ttf_text);
        nk_ui_ttf_destroy(ttf);
    }
#else
    (void)fonts_root;
#endif
}

#if !defined(ACE_UI_SELFTEST_S1)
/* ---- the launch notice with every part on ---------------------------------------------------- */

static const char k_join[] = " \xC2\xB7 ";

/* What a run shows with every part on, from the parser's key table (ace_every_part_line): the
 * longest list of parts this build can put in the notice. */
static char s_every[ACE_WORDS_MAX];

static int every_part_words(void) {
    char line[ACE_SPEC_MAX];
    size_t n = 0;
    if (ace_every_part_line(line, sizeof(line)) && ace_init_spec(line, NULL) == 1)
        n = ace_feature_words(s_every, sizeof(s_every));
    (void)ace_init_spec("off", NULL);
    return n > 0;
}

/* The items in the first `length` bytes of a list. */
static int list_items(const char *list, size_t length) {
    int items = length ? 1 : 0;
    for (const char *s = list; (s = strstr(s, k_join)) != NULL && s < list + length; s += strlen(k_join))
        items++;
    return items;
}

/* Whether `shown` is `all` shortened by the rule: its first items, each whole, then "and N more"
 * for the N it leaves out. */
static int ends_counted(const char *shown, const char *all) {
    const char *tail = NULL;
    int more = 0, used = 0;
    for (const char *s = shown; (s = strstr(s, "and ")) != NULL; s++) tail = s;
    if (!tail || sscanf(tail, "and %d more%n", &more, &used) != 1 || !used || tail[used] != '\0' || more < 1)
        return 0;
    size_t kept = (size_t)(tail - shown);
    if (kept) {
        if (kept < strlen(k_join) || strncmp(tail - strlen(k_join), k_join, strlen(k_join)) != 0) return 0;
        kept -= strlen(k_join);
        if (strncmp(shown, all, kept) != 0 || strncmp(all + kept, k_join, strlen(k_join)) != 0) return 0;
    }
    return list_items(all, kept) + more == list_items(all, strlen(all));
}

/* Block glyphs measured as a font measures a list: by the character, half the type size each,
 * so a no-break space or a dot is as wide as one letter and not two (k_shaped counts bytes, which
 * makes a list of short items half as wide again as the launcher's fonts make it), and a run
 * shaped whole is wider than its items measured one by one, as above. */
static NkUiTextSize text_measure_chars(void *user, int font, int px, const char *s, size_t n) {
    NkUiTextSize size = text_measure(user, font, px, s, n);
    size_t chars = 0;
    for (size_t i = 0; i < n; i++) chars += ((unsigned char)s[i] & 0xC0u) != 0x80u;
    size.width = (float)chars * (float)px * 0.5f + (float)(chars / 8u) * (float)px / 12.0f;
    return size;
}

static const NkUiTextBackend k_chars = {NULL, text_measure_chars, text_shape, text_raster, NULL};

static AceUiFrame frame_notice(int w, int h, float scale, const char *words) {
    AceUiFrame f = frame_full(w, h, scale);
    f.notice_head = "Ace";
    f.notice = words;
    f.readout = "100%  60 FPS";
    f.readout_warning = 0;
    f.keyboard = NULL;
    return f;
}

/* One frame's launch notice: its chip inside the safe area and clear of the readout, the render
 * notice and the keyboard; every line inside the chip and unclipped, whole items on each (a line
 * never starts with the dot, and ends with it while lines follow), nothing ending in an ellipsis,
 * nothing outside the window. Returns the lines and what they read. */
static int notice_lines(NkUi *ui, const NkUiTextBackend *text, const AceUiFrame *f, const char *what,
                        char *joined, size_t cap) {
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, f, &density);
    const int w = f->pixel_w, h = f->pixel_h;
    const double scale = (double)f->display_scale;
    joined[0] = '\0';
    CHECK(list != NULL, "%s %dx%d@%.2f: the frame was dropped", what, w, h, scale);
    if (!list) return 0;
    int notice[4] = {0, 0, 0, 0}, words[4] = {0, 0, 0, 0}, other[4];
    const int safe = (int)(16.0f * density) - 1;
    const int lines = chip_words(list, ACE_UI_ID_NOTICE_TEXT, ACE_UI_NOTICE_LINES, "launch notice", text,
                                 words, joined, cap, w, h);
    CHECK(element_bounds(list, ACE_UI_ID_NOTICE, notice) && lines >= 1, "%s %dx%d@%.2f: no launch notice",
          what, w, h, scale);
    CHECK(notice[0] >= safe && notice[1] >= safe && notice[2] <= w - safe && notice[3] <= h - safe,
          "%s %dx%d@%.2f: the launch notice (%d,%d)-(%d,%d) leaves the safe area", what, w, h, scale,
          notice[0], notice[1], notice[2], notice[3]);
    CHECK(words[0] >= notice[0] && words[1] >= notice[1] && words[2] <= notice[2] && words[3] <= notice[3],
          "%s %dx%d@%.2f: the words (%d,%d)-(%d,%d) leave the launch notice (%d,%d)-(%d,%d)", what, w, h,
          scale, words[0], words[1], words[2], words[3], notice[0], notice[1], notice[2], notice[3]);
    CHECK(strstr(joined, "\xE2\x80\xA6") == NULL, "%s %dx%d@%.2f: the launch notice ends in an ellipsis: \"%s\"",
          what, w, h, scale, joined);
    int line = 0;
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind == NK_UI_DRAW_SCISSOR_START || c->kind == NK_UI_DRAW_SCISSOR_END) continue;
        CHECK(c->bounds[0] >= 0 && c->bounds[1] >= 0 && c->bounds[2] <= w && c->bounds[3] <= h,
              "%s %dx%d@%.2f: command %u outside the window", what, w, h, scale, i);
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id < ACE_UI_ID_NOTICE_TEXT ||
            c->element_id >= ACE_UI_ID_NOTICE_TEXT + ACE_UI_NOTICE_LINES) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        const int dot_first = run->length >= 2u && memcmp(run->text, "\xC2\xB7", 2u) == 0;
        const int dot_last = run->length >= 2u && memcmp(run->text + run->length - 2u, "\xC2\xB7", 2u) == 0;
        line++;
        CHECK(c->clip[0] <= c->bounds[0] && c->clip[1] <= c->bounds[1] && c->clip[2] >= c->bounds[2] &&
              c->clip[3] >= c->bounds[3], "%s %dx%d@%.2f: line %d of the launch notice is clipped", what, w,
              h, scale, line);
        CHECK(!dot_first && dot_last == (line < lines),
              "%s %dx%d@%.2f: line %d of %d of the launch notice splits an item: \"%.*s\"", what, w, h, scale,
              line, lines, (int)run->length, run->text);
    }
    if (f->readout)
        CHECK(element_bounds(list, ACE_UI_ID_READOUT, other) && other[2] < notice[0] && other[0] >= safe,
              "%s %dx%d@%.2f: the launch notice and the readout overlap", what, w, h, scale);
    if (f->host_notice)
        CHECK(element_bounds(list, ACE_UI_ID_HOST_NOTICE, other) && other[1] >= notice[3] &&
              other[3] <= h - safe, "%s %dx%d@%.2f: the launch notice (to y %d) and the render notice "
              "(%d to %d) do not both fit", what, w, h, scale, notice[3], other[1], other[3]);
    if (f->keyboard)
        CHECK(element_bounds(list, ACE_UI_ID_KEYBOARD, other) && other[1] >= notice[3] &&
              other[3] <= h - safe, "%s %dx%d@%.2f: the launch notice (to y %d) and the keyboard (%d to "
              "%d) do not both fit", what, w, h, scale, notice[3], other[1], other[3]);
    return lines;
}

/* The launch notice with the longest list this build can show, with `text` for its fonts. */
static void notice_every_part(const NkUiTextBackend *text, const char *fonts) {
    static const struct { int w, h; float scale; } sizes[] = {
        /* the default window, 720p and 1080p at each display scale the chip follows */
        {960, 540, 1.0f}, {960, 540, 1.25f}, {960, 540, 1.5f}, {960, 540, 2.0f},
        {1280, 720, 1.0f}, {1280, 720, 1.25f}, {1280, 720, 1.5f}, {1280, 720, 2.0f},
        {1920, 1080, 1.0f}, {1920, 1080, 1.25f}, {1920, 1080, 1.5f}, {1920, 1080, 2.0f},
        /* and the windows the other cells use, the smallest and the widest among them */
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {480, 272, 1.0f}, {960, 544, 1.0f},
        {2560, 1080, 1.0f}, {5120, 1440, 2.0f}, {480, 272, 2.0f}, {720, 408, 1.5f}, {320, 180, 1.0f},
        {640, 1136, 1.0f}, {3840, 2160, 2.0f},
    };
    /* More items than the chip's lines hold in any but the widest windows. */
    static char many[1024];
    size_t used = 0;
    for (int i = 1; i <= 90 && used + 16u < sizeof(many); i++)
        used += (size_t)snprintf(many + used, sizeof(many) - used, "%spart %02d", i > 1 ? k_join : "", i);
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = text;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (%s)", fonts);
    if (!ui) return;
    keyboard_open();
    int most = 0, counted = 0;
    static char joined[2 * ACE_WORDS_MAX + sizeof(many)];
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const int w = sizes[s].w, h = sizes[s].h;
        const double scale = (double)sizes[s].scale;
        /* Every word of every part, beside the readout: nothing cut, counted or left out. */
        AceUiFrame f = frame_notice(w, h, sizes[s].scale, s_every);
        NkUiViewport vp;
        ace_ui_viewport(&f, &vp);
        const int allowed = nk_ui_scale_for_viewport(&vp).logical_h < ACE_UI_NOTICE_LOW_H ? ACE_UI_NOTICE_LINES_LOW
                                                                                        : ACE_UI_NOTICE_LINES;
        int lines = notice_lines(ui, text, &f, fonts, joined, sizeof(joined));
        CHECK(lines <= allowed && strcmp(joined, s_every) == 0,
              "%s %dx%d@%.2f: every part on reads, on %d line(s), \"%s\"; the parts are \"%s\"", fonts, w, h,
              scale, lines, joined, s_every);
        if (lines > most) most = lines;
        /* The same over the render notice (#2151): both whole, one under the other. */
        f.host_notice_head = k_host_head;
        f.host_notice = k_host_words;
        f.host_notice_hint = k_host_hint;
        (void)notice_lines(ui, text, &f, fonts, joined, sizeof(joined));
        CHECK(strcmp(joined, s_every) == 0, "%s %dx%d@%.2f: over the render notice every part on reads \"%s\"",
              fonts, w, h, scale, joined);
        /* The keyboard leaves one line: the list fits it, or its first items and the count. */
        f = frame_notice(w, h, sizes[s].scale, s_every);
        f.keyboard = &s_keyboard;
        lines = notice_lines(ui, text, &f, fonts, joined, sizeof(joined));
        CHECK(lines == 1 && (strcmp(joined, s_every) == 0 || ends_counted(joined, s_every)),
              "%s %dx%d@%.2f: beside the keyboard every part on reads, on %d line(s), \"%s\"", fonts, w, h,
              scale, lines, joined);
        /* A list past the chip's lines keeps them all and counts what it leaves out; a chip
         * that tall still leaves the render notice its place. */
        f = frame_notice(w, h, sizes[s].scale, many);
        f.host_notice_head = k_host_head;
        f.host_notice = k_host_words;
        f.host_notice_hint = k_host_hint;
        lines = notice_lines(ui, text, &f, fonts, joined, sizeof(joined));
        const int cut = strcmp(joined, many) != 0;
        CHECK(lines <= allowed && (!cut || (lines == allowed && ends_counted(joined, many))),
              "%s %dx%d@%.2f: 90 parts read, on %d line(s), \"%s\"", fonts, w, h, scale, lines, joined);
        counted += cut;
    }
    CHECK(counted > 0, "%s: no window was too small for 90 parts, so the count was never drawn", fonts);
    /* A list that fits one line is the one run it always was. */
    static const char k_one[] = "16x\xC2\xA0" "filtering\xC2\xA0\xC2\xB7\xC2\xA0" "crisp\xC2\xA0keyboard"
                                "\xC2\xA0\xC2\xB7\xC2\xA0speed\xC2\xA0readout";
    AceUiFrame f = frame_full(1280, 720, 1.0f);
    f.keyboard = NULL;
    float density = 1.0f;
    const NkUiDrawList *list = build(ui, &f, &density);
    int runs = 0;
    for (uint32_t i = 0; list && i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_TEXT || c->element_id < ACE_UI_ID_NOTICE_TEXT ||
            c->element_id >= ACE_UI_ID_NOTICE_TEXT + ACE_UI_NOTICE_LINES) continue;
        const NkUiTextRun *run = (const NkUiTextRun *)c->custom;
        runs++;
        CHECK(c->element_id == ACE_UI_ID_NOTICE_TEXT && run->length == strlen(k_one) &&
              memcmp(run->text, k_one, run->length) == 0, "%s: a short list reads \"%.*s\"", fonts,
              (int)run->length, run->text);
    }
    CHECK(runs == 1, "%s: a short list is %d runs, not one", fonts, runs);
    printf("ace-ui-selftest: every part on (%d parts, %zu bytes) takes at most %d of %d lines with %s\n",
           list_items(s_every, strlen(s_every)), strlen(s_every) + 1u, most, ACE_UI_NOTICE_LINES, fonts);
    nk_ui_destroy(ui);
}

static void cell_notice_every_part(const char *fonts_root) {
    CHECK(every_part_words(), "every part on is not a run this build takes");
    if (!s_every[0]) return;
    notice_every_part(&k_chars, "block glyphs");
#if defined(NK_UI_WITH_SDL_TTF)
    if (fonts_root) {
        NkUiTtf *ttf = fonts_open(fonts_root);
        if (ttf) {
            NkUiTextBackend ttf_text = nk_ui_ttf_backend(ttf);
            notice_every_part(&ttf_text, "the launcher's fonts");
            nk_ui_ttf_destroy(ttf);
        }
    }
#else
    (void)fonts_root;
#endif
}
/* Online play's refusal (ace.h), a message that takes three lines, in the launcher's fonts
 * at small and large windows: the player reads every word of it, over a game's dialog too. Over the
 * keyboard and the save list the toast has two lines, and the keyboard and the dialog stay whole
 * under it, inside the safe area.
 * MUTANT: ACE_UI_HOST_TOAST_LINES 2 -- the message ends in an ellipsis.
 * MUTANT: three lines over the keyboard -- a small window's keyboard leaves the safe area. */
#if defined(NK_UI_WITH_SDL_TTF)
static void toast_online_refusal(const NkUiTextBackend *text, const char *refusal) {
    static const struct { int w, h; float scale; } sizes[] = {
        {480, 272, 1.0f}, {640, 480, 1.0f}, {640, 480, 1.5f}, {960, 544, 1.0f}, {960, 544, 1.5f},
        {1280, 720, 1.0f}, {1280, 720, 1.5f}, {1920, 1080, 1.0f}, {1920, 1080, 1.5f},
        {3840, 2160, 1.0f}, {3840, 2160, 1.5f},
    };
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = text;
    NkUi *ui = nk_ui_create(&config);
    CHECK(ui != NULL, "nk_ui_create (the online refusal)");
    if (!ui) return;
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const int w = sizes[s].w, h = sizes[s].h;
        const double scale = (double)sizes[s].scale;
        for (int under = 0; under < 4; under++) {
            static const char *const k_under[] = {"alone", "over the keyboard", "over a dialog",
                                               "over the save list"};
            AceUiFrame f = frame_modal(w, h, sizes[s].scale);
            f.host_toast_head = ACE_ONLINE_REFUSED_HEAD;
            f.host_toast = refusal;
            f.host_toast_alpha = 1.0f;
            keyboard_open();
            dialog_open_text("Save the game?", 0x10u);
            if (under == 1) f.keyboard = &s_keyboard;
            if (under == 2) f.dialog = &s_dialog;
            save_list_open_rows(SAVELIST_MODE_LOAD, 12, 0);
            if (under == 3) f.save_list = &s_save_list;
            float density = 1.0f;
            const NkUiDrawList *list = build(ui, &f, &density);
            const int safe = (int)(16.0f * density) - 1;
            int chip[4] = {0, 0, 0, 0}, words[4] = {0, 0, 0, 0}, other[4] = {0, 0, 0, 0};
            char head[64] = "", joined[sizeof ACE_ONLINE_REFUSED_TEXT + 8u] = "";   /* the longer of the two */
            CHECK(list && element_bounds(list, ACE_UI_ID_HOST_TOAST, chip) && chip[0] >= safe &&
                      chip[1] >= safe && chip[2] <= w - safe && chip[3] <= h - safe,
                  "%dx%d@%.2f: the online refusal %s leaves the safe area: %d,%d-%d,%d", w, h, scale,
                  k_under[under], chip[0], chip[1], chip[2], chip[3]);
            if (!list) continue;
            (void)chip_words(list, ACE_UI_ID_HOST_TOAST_HEAD, 1, "online refusal's head", text, words, head,
                             sizeof head, w, h);
            const int lines = chip_words(list, ACE_UI_ID_HOST_TOAST_TEXT, ACE_UI_HOST_TOAST_LINES,
                                         "online refusal", text, words, joined, sizeof joined, w, h);
            const int whole = strcmp(joined, refusal) == 0;
            CHECK(strcmp(head, ACE_ONLINE_REFUSED_HEAD) == 0 && box_inside(words, chip) &&
                      (under == 1 || under == 3 ? lines == ACE_UI_HOST_TOAST_LINES_SHORT : whole),
                  "%dx%d@%.2f: the online refusal %s reads \"%s\" over \"%s\" on %d line(s)", w, h, scale,
                  k_under[under], head, joined, lines);
            if (under != 1 && under != 2) continue;
            CHECK(element_bounds(list, under == 1 ? ACE_UI_ID_KEYBOARD : ACE_UI_ID_DIALOG, other) &&
                      other[1] >= chip[3] && other[3] <= h - safe,
                  "%dx%d@%.2f: the online refusal (to y %d) %s, which is at %d to %d", w, h, scale, chip[3],
                  k_under[under], other[1], other[3]);
        }
    }
    nk_ui_destroy(ui);
}
#endif

static void cell_toast_online_refusal(const char *fonts_root) {
#if defined(NK_UI_WITH_SDL_TTF)
    NkUiTtf *ttf = fonts_root ? fonts_open(fonts_root) : NULL;
    if (ttf) {
        NkUiTextBackend text = nk_ui_ttf_backend(ttf);
        toast_online_refusal(&text, ACE_ONLINE_REFUSED_TEXT);
        toast_online_refusal(&text, NK_PORT_ONLINE_REFUSED_TEXT);   /* a port's own code (#3400) */
        nk_ui_ttf_destroy(ttf);
    }
#else
    (void)fonts_root;
#endif
}
#endif /* !ACE_UI_SELFTEST_S1 */

/* The toast the runtime makes of the player's unlock message (src/rt/gui.c): the eyebrow, the
 * achievement's title (the longest in the launcher's sample set, so it takes both lines), and its
 * points. */
static const char k_toast_words[] = "Champion of the Hot Shots Cup, Undefeated on Every Surface";
static const char k_toast_head[] = "Achievement unlocked";
static const char k_toast_detail[] = "50 points";
/* The toast of a completed set: the game's title, with the drawn trophy. */
static const char k_toast_completed_words[] = "Hot Shots Tennis: Get a Grip";
static const char k_toast_completed_head[] = "Set completed";
static const char k_toast_completed_detail[] = "Every achievement unlocked";
/* A loaded set (nk_guest_memory_notification_set_loaded, gui.c's gui_host_toast_begin). */
static const char k_toast_loaded_words[] = "Hot Shots Tennis: Get a Grip";
static const char k_toast_loaded_head[] = "Achievements active";
static const char k_toast_loaded_detail[] = "3 of 20 unlocked";

/* A project-drawn sample badge, 64 x 64 (no RetroAchievements picture): a teal tile with a gold
 * disc in a darker ring. Its centre is the gold, which the picture check below reads back. */
#define TOAST_BADGE_SIDE 64u
static const uint8_t k_toast_badge_gold[3] = {0xF2u, 0xC1u, 0x4Eu};
static uint8_t s_toast_badge_pixels[TOAST_BADGE_SIDE * TOAST_BADGE_SIDE * 4u];
static NkUiImage s_toast_badge;

static const NkUiImage *toast_badge(void) {
    if (s_toast_badge.rgba_pm) return &s_toast_badge;
    for (uint32_t y = 0; y < TOAST_BADGE_SIDE; y++)
        for (uint32_t x = 0; x < TOAST_BADGE_SIDE; x++) {
            const float dx = (float)x + 0.5f - 32.0f, dy = (float)y + 0.5f - 32.0f;
            const float d2 = dx * dx + dy * dy;
            uint8_t *p = &s_toast_badge_pixels[(y * TOAST_BADGE_SIDE + x) * 4u];
            const uint8_t *c;
            static const uint8_t teal[3] = {0x1Fu, 0x6Fu, 0x8Bu};
            static const uint8_t ring[3] = {0x12u, 0x3Fu, 0x50u};
            c = d2 <= 18.0f * 18.0f ? k_toast_badge_gold : d2 <= 22.0f * 22.0f ? ring : teal;
            p[0] = c[0];
            p[1] = c[1];
            p[2] = c[2];
            p[3] = 0xFFu;
        }
    s_toast_badge.width = TOAST_BADGE_SIDE;
    s_toast_badge.height = TOAST_BADGE_SIDE;
    s_toast_badge.rgba_pm = s_toast_badge_pixels;
    s_toast_badge.serial = nk_ui_image_new_serial();
    return &s_toast_badge;
}

static int near_colour(uint32_t c, const uint8_t want[3], int within) {
    for (int k = 0; k < 3; k++) {
        const int got = (int)((c >> (16 - 8 * k)) & 0xFFu);
        if (got < (int)want[k] - within || got > (int)want[k] + within) return 0;
    }
    return 1;
}

/* One picture of the achievement toast alone, with the sample badge (variant 1), the drawn
 * trophy (variant 0), a completed set's toast with the drawn trophy (variant 2), or a loaded
 * set's (variant 3), or the runtime's message that a Local play room refused this console (variant 4,
 * no detail line): drawn inside the window and its safe area at the toast's fixed width, the accent edge
 * at its left, the icon slot inside it, every word of the eyebrow, the title (on at most two
 * lines) and the points whole and unclipped, the badge's own pixels in the slot, and nothing else
 * of the frame changed. Written to
 * <dir>/ace_ui_selftest_toast[_drawn|_completed|_loaded|_same_id]_<w>x<h>_<scale %>.ppm. */
static void toast_picture_one(AceUi *ui, const NkUiTextBackend *text, int w, int h, float scale,
                              uint32_t frame_colour, const char *dir, int variant) {
    const int badge = variant == 1;
    const char *const want_head = variant == 2   ? k_toast_completed_head
                                  : variant == 3 ? k_toast_loaded_head
                                  : variant == 4 ? NK_LOCAL_PLAY_SAME_ID_HEAD
                                                 : k_toast_head;
    const char *const want_words = variant == 2   ? k_toast_completed_words
                                   : variant == 3 ? k_toast_loaded_words
                                   : variant == 4 ? NK_LOCAL_PLAY_SAME_ID_TEXT
                                                  : k_toast_words;
    const char *const want_detail = variant == 2   ? k_toast_completed_detail
                                    : variant == 3 ? k_toast_loaded_detail
                                    : variant == 4 ? ""
                                                   : k_toast_detail;
    AceUiFrame tf;
    memset(&tf, 0, sizeof(tf));
    tf.pixel_w = w;
    tf.pixel_h = h;
    tf.display_scale = scale;
    tf.now_s = 1.0;
    tf.reduce_motion = 1;
    tf.host_toast_head = want_head;
    tf.host_toast = want_words;
    tf.host_toast_detail = want_detail;
    tf.host_toast_badge = badge ? toast_badge() : NULL;
    tf.host_toast_unlock = variant != 4;
    tf.host_toast_alpha = 1.0f;
    const char *kind = badge ? "badge"
                       : variant == 2 ? "completed set"
                       : variant == 3 ? "loaded set"
                       : variant == 4 ? "room refused"
                                      : "drawn trophy";
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = text;
    NkUi *probe = nk_ui_create(&config);
    float density = 1.0f;
    const NkUiDrawList *list = probe ? build(probe, &tf, &density) : NULL;
    int chip[4], edge[4], slot[4], icon[4];
    const int laid_out = list && element_bounds(list, ACE_UI_ID_HOST_TOAST, chip);
    CHECK(laid_out, "the toast (%s) at %dx%d, %.0f%% did not lay out", kind, w, h, scale * 100.0f);
    if (laid_out) {
        const float logical_w = (float)w / density;
        const float want_w = (logical_w - 32.0f < ACE_UI_HOST_TOAST_WIDTH ? logical_w - 32.0f
                                                                          : ACE_UI_HOST_TOAST_WIDTH) *
                             density;
        CHECK((float)(chip[2] - chip[0]) >= want_w - 2.0f &&
                  (float)(chip[2] - chip[0]) <= want_w + 2.0f,
              "the toast at %dx%d, %.0f%% is %d px wide, not its fixed %.0f", w, h,
              scale * 100.0f, chip[2] - chip[0], (double)want_w);
        CHECK(element_bounds(list, ACE_UI_ID_HOST_TOAST_EDGE, edge) && box_inside(edge, chip) &&
                  edge[0] - chip[0] <= 2 && edge[3] - edge[1] >= (chip[3] - chip[1]) - 4,
              "the toast at %dx%d, %.0f%% has no accent edge down its left side", w, h,
              scale * 100.0f);
        CHECK(element_bounds(list, ACE_UI_ID_HOST_TOAST_SLOT, slot) && box_inside(slot, chip) &&
                  element_bounds(list, ACE_UI_ID_HOST_TOAST_ICON, icon) && box_inside(icon, slot),
              "the toast (%s) at %dx%d, %.0f%% has no icon slot holding its icon", kind, w, h,
              scale * 100.0f);
        /* Every word of the eyebrow, the title and the points shows, unclipped and not shortened. */
        int head_box[4], text_box[4], detail_box[4];
        char head[64], words[128], detail[80];
        CHECK(chip_words(list, ACE_UI_ID_HOST_TOAST_HEAD, 1, "toast eyebrow", text, head_box,
                         head, sizeof head, w, h) == 1 &&
                  strcmp(head, want_head) == 0 && box_inside(head_box, chip),
              "the toast at %dx%d, %.0f%% has the eyebrow \"%s\", not \"%s\"", w, h,
              scale * 100.0f, head, want_head);
        const int lines = chip_words(list, ACE_UI_ID_HOST_TOAST_TEXT, ACE_UI_HOST_TOAST_LINES,
                                     "toast title", text, text_box, words, sizeof words, w, h);
        CHECK(lines >= 1 && lines <= ACE_UI_HOST_TOAST_LINES && strcmp(words, want_words) == 0 &&
                  box_inside(text_box, chip) && text_box[1] >= head_box[3],
              "the toast at %dx%d, %.0f%% reads \"%s\" on %d line(s), not the whole title under "
              "the eyebrow", w, h, scale * 100.0f, words, lines);
        if (want_detail[0])
            CHECK(chip_words(list, ACE_UI_ID_HOST_TOAST_DETAIL, 1, "toast points", text, detail_box,
                             detail, sizeof detail, w, h) == 1 &&
                      strcmp(detail, want_detail) == 0 &&
                      box_inside(detail_box, chip) && detail_box[1] >= text_box[3],
                  "the toast at %dx%d, %.0f%% reads \"%s\" under the title, not \"%s\"", w, h,
                  scale * 100.0f, detail, want_detail);
        CHECK(slot[2] <= head_box[0] && slot[2] <= text_box[0] &&
                  (!want_detail[0] || slot[2] <= detail_box[0]),
              "the toast at %dx%d, %.0f%%: the words overlap the icon slot", w, h, scale * 100.0f);
        CHECK(chip[0] >= 16 && chip[1] >= 16 && chip[2] <= w - 16 && chip[3] <= h - 16,
              "the toast at %dx%d, %.0f%% leaves the safe area: %d,%d-%d,%d", w, h,
              scale * 100.0f, chip[0], chip[1], chip[2], chip[3]);
        CHECK(present(ui, &tf, w, h, 0) == 1, "the toast did not draw");
        CHECK(pixel(w, chip[0] + 1, (chip[1] + chip[3]) / 2) != frame_colour,
              "no toast chip where it was laid out");
        const uint32_t middle = pixel(w, (icon[0] + icon[2]) / 2, (icon[1] + icon[3]) / 2);
        if (badge)
            CHECK(near_colour(middle, k_toast_badge_gold, 3),
                  "the toast at %dx%d, %.0f%% does not show the badge in its slot (0x%06X)", w, h,
                  scale * 100.0f, middle);
        else
            CHECK(middle != frame_colour && !near_colour(middle, k_toast_badge_gold, 3),
                  "the toast at %dx%d, %.0f%% does not draw its trophy in the slot (0x%06X)", w,
                  h, scale * 100.0f, middle);
        CHECK(pixel(w, chip[0] - 8, (chip[1] + chip[3]) / 2) == frame_colour &&
                  pixel(w, w / 2, h - 24) == frame_colour && pixel(w, 8, 8) == frame_colour,
              "the toast changed the frame outside its chip");
        check_outside(text, &tf, w, h, frame_colour, "the toast");
        char path[600];
        snprintf(path, sizeof(path), "%s%sace_ui_selftest_toast%s_%dx%d_%d.ppm", dir ? dir : "",
                 dir ? "/" : "",
                 badge ? "" : variant == 2 ? "_completed" : variant == 3 ? "_loaded"
                             : variant == 4 ? "_same_id" : "_drawn", w, h,
                 (int)(scale * 100.0f + 0.5f));
        write_ppm(path, w, h);
        printf("ace-ui-selftest: the toast (%s) written to %s\n", kind, path);
    }
    nk_ui_destroy(probe);
}

static void toast_picture(AceUi *ui, const NkUiTextBackend *text, int w, int h, float scale,
                          uint32_t frame_colour, const char *dir) {
    toast_picture_one(ui, text, w, h, scale, frame_colour, dir, 1);
    toast_picture_one(ui, text, w, h, scale, frame_colour, dir, 0);
    toast_picture_one(ui, text, w, h, scale, frame_colour, dir, 2);
    toast_picture_one(ui, text, w, h, scale, frame_colour, dir, 3);
    toast_picture_one(ui, text, w, h, scale, frame_colour, dir, 4);
}

/* The toast in a 960x540 window, on a device of that size. */
static void cell_gpu_toast_small(const char *dir, const NkUiTextBackend *text) {
    const int w = 960, h = 540;
    char why[128] = "";
    if (gpu_open(why, sizeof(why), w, h) <= 0) {
        gpu_close();
        printf("ace-ui-selftest: the 960x540 toast SKIP (%s)\n", why);
        return;
    }
    AceUiInit init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = g.gipa;
    init.instance = g.instance;
    init.physical_device = g.physical;
    init.device = g.device;
    init.queue = g.queue;
    init.queue_family = g.family;
    init.frames_in_flight = 1;
    init.text = text;
    char error[256];
    AceUi *ui = ace_ui_create(&init, error, sizeof(error));
    CHECK(ui != NULL, "ace_ui_create at 960x540: %s", error);
    if (ui) {
        AceUiFrame empty;
        memset(&empty, 0, sizeof(empty));
        empty.pixel_w = w;
        empty.pixel_h = h;
        empty.display_scale = 1.0f;
        CHECK(present(ui, &empty, w, h, 0) == 0, "an empty 960x540 frame drew");
        const uint32_t frame_colour = pixel(w, w / 2, h / 2);
        for (int s = 0; s < 2; s++) toast_picture(ui, text, w, h, s ? 1.5f : 1.0f, frame_colour, dir);
        ace_ui_destroy(ui);
    }
    gpu_close();
}

/* Whether the pixel at (x, y) is inside the image and still the frame's colour; -1 off the
 * image. */
static int touch_pad_frame_at(int w, int h, float x, float y, uint32_t frame_colour) {
    const int px = (int)x, py = (int)y;
    if (x < 0.0f || y < 0.0f || px >= w || py >= h) return -1;
    return pixel(w, px, py) == frame_colour;
}

/* The pad drawn on a device of each case's size, over the cleared frame: every zone's ground
 * covers the frame two pixels inside each edge (the disc's rim, the rectangle's sides) and
 * leaves it alone two pixels outside, a strip outside the area is the frame's, and nothing is
 * drawn outside the list's commands. Then, at the phone's size, with Cross, Up and Start held
 * and the stick pushed up and right, drawn under a thumb that landed beside its middle (#5858).
 * Each picture is written to
 * <dir>/ace_ui_selftest_touch_<case>.ppm for review. */
static void touch_pad_picture(AceUi *ui, const NkUiTextBackend *text, const TouchPadCase *c,
                              uint32_t pressed, uint8_t lx, uint8_t ly, const char *suffix,
                              uint32_t frame_colour, const char *dir) {
    const int w = c->w, h = c->h;
    NkTouchPadView view;
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    AceUiFrame f = frame_touch_pad(c, &view, pressed, lx, ly);
    nk_touch_zones(&view.area, z);
    if (lx != 128 || ly != 128) {
        NkTouchZone *q = &z[NK_TOUCH_ZONE_STICK];
        q->cx += 0.9f * q->r;
        q->cy += 0.2f * q->r;
        view.stick_down = true;
        view.stick_x = q->cx;
        view.stick_y = q->cy;
    }
    CHECK(present(ui, &f, w, h, 0) == 1, "%s%s: the touch pad did not draw", c->name, suffix);
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
        const NkTouchZone *q = &z[i];
        float in[4][2], out[4][2];
        if (q->round) {
            const float a = q->r - 2.0f, b = q->r + 2.0f;
            const float pin[4][2] = {{q->cx - a, q->cy}, {q->cx + a, q->cy}, {q->cx, q->cy - a},
                                     {q->cx, q->cy + a}};
            const float pout[4][2] = {{q->cx - b, q->cy}, {q->cx + b, q->cy}, {q->cx, q->cy - b},
                                      {q->cx, q->cy + b}};
            memcpy(in, pin, sizeof(in));
            memcpy(out, pout, sizeof(out));
        } else {
            const float pin[4][2] = {{q->x + 2.0f, q->cy}, {q->x + q->w - 2.0f, q->cy},
                                     {q->cx, q->y + 2.0f}, {q->cx, q->y + q->h - 2.0f}};
            const float pout[4][2] = {{q->x - 2.0f, q->cy}, {q->x + q->w + 2.0f, q->cy},
                                      {q->cx, q->y - 2.0f}, {q->cx, q->y + q->h + 2.0f}};
            memcpy(in, pin, sizeof(in));
            memcpy(out, pout, sizeof(out));
        }
        for (int e = 0; e < 4; e++) {
            CHECK(touch_pad_frame_at(w, h, in[e][0], in[e][1], frame_colour) == 0,
                  "%s%s: zone %d is not drawn two pixels inside its edge at %.1f,%.1f (%06x)",
                  c->name, suffix, i, (double)in[e][0], (double)in[e][1],
                  pixel(w, (int)in[e][0], (int)in[e][1]));
            CHECK(touch_pad_frame_at(w, h, out[e][0], out[e][1], frame_colour) != 0,
                  "%s%s: zone %d is drawn two pixels outside its edge at %.1f,%.1f (%06x)",
                  c->name, suffix, i, (double)out[e][0], (double)out[e][1],
                  pixel(w, (int)out[e][0], (int)out[e][1]));
        }
    }
    /* The strips outside the area stay the game's: beside L and below Start. */
    if (c->area.x >= 4.0f)
        CHECK(touch_pad_frame_at(w, h, c->area.x * 0.5f, z[NK_TOUCH_ZONE_L].cy, frame_colour) == 1,
              "%s%s: the strip left of the area is drawn on", c->name, suffix);
    if (c->area.y + c->area.h <= (float)h - 4.0f)
        CHECK(touch_pad_frame_at(w, h, z[NK_TOUCH_ZONE_START].cx,
                                 (c->area.y + c->area.h + (float)h) * 0.5f, frame_colour) == 1,
              "%s%s: the strip under the area is drawn on", c->name, suffix);
    /* The middle of the window, between the zones, is the game's. */
    CHECK(touch_pad_frame_at(w, h, (float)w * 0.5f, (float)h * 0.45f, frame_colour) == 1,
          "%s%s: the middle of the window is drawn on", c->name, suffix);
    check_outside(text, &f, w, h, frame_colour, c->name);
    if (!suffix[0]) touch_pad_label_fit(text, c, c->name, 1);
    char path[600];
    snprintf(path, sizeof(path), "%s%sace_ui_selftest_touch_%s%s.ppm", dir ? dir : "",
             dir ? "/" : "", c->name, suffix);
    write_ppm(path, w, h);
    printf("ace-ui-selftest: touch pad written to %s\n", path);
}

static void cell_gpu_touch_pad(const char *dir, const NkUiTextBackend *text) {
    for (size_t k = 0; k < sizeof(k_touch_pad_cases) / sizeof(k_touch_pad_cases[0]); k++) {
        const TouchPadCase *c = &k_touch_pad_cases[k];
        char why[128] = "";
        if (gpu_open(why, sizeof(why), c->w, c->h) <= 0) {
            gpu_close();
            printf("ace-ui-selftest: the %s touch pad SKIP (%s)\n", c->name, why);
            continue;
        }
        AceUiInit init;
        memset(&init, 0, sizeof(init));
        init.get_instance_proc_addr = g.gipa;
        init.instance = g.instance;
        init.physical_device = g.physical;
        init.device = g.device;
        init.queue = g.queue;
        init.queue_family = g.family;
        init.frames_in_flight = 1;
        init.text = text;
        char error[256];
        AceUi *ui = ace_ui_create(&init, error, sizeof(error));
        CHECK(ui != NULL, "ace_ui_create for the %s touch pad: %s", c->name, error);
        if (ui) {
            AceUiFrame empty;
            memset(&empty, 0, sizeof(empty));
            empty.pixel_w = c->w;
            empty.pixel_h = c->h;
            empty.display_scale = c->scale;
            CHECK(present(ui, &empty, c->w, c->h, 0) == 0, "an empty %s frame drew", c->name);
            const uint32_t frame_colour = pixel(c->w, c->w / 2, c->h / 2);
            touch_pad_picture(ui, text, c, 0u, 128, 128, "", frame_colour, dir);
            if (k == 0)
                touch_pad_picture(ui, text, c,
                                  NK_PSP_BTN_CROSS_BIT | NK_PSP_BTN_UP_BIT | NK_PSP_BTN_START_BIT,
                                  220, 40, "_held", frame_colour, dir);
            if (k == 1) {
                NkTouchPadView view;
                AceUiFrame f = frame_notes(c, &view, NOTE_ALL_TOAST);
                char path[600];
                CHECK(present(ui, &f, c->w, c->h, 0) == 1, "the notes beside the pad did not draw");
                check_outside(text, &f, c->w, c->h, frame_colour, "notes beside the pad");
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_touch_notes.ppm", dir ? dir : "", dir ? "/" : "");
                write_ppm(path, c->w, c->h);
                printf("ace-ui-selftest: the notes beside the touch pad written to %s\n", path);
            }
            ace_ui_destroy(ui);
        }
        gpu_close();
    }
}

static int cell_gpu(const char *dir, const char *fonts_root) {
    const int w = 1280, h = 720;
    char why[128] = "";
    int opened = gpu_open(why, sizeof(why), w, h);
    if (opened <= 0) {
        gpu_close();
        if (opened == 0) {
            printf("ace-ui-selftest: gpu SKIP (%s)\n", why);
            return 77;
        }
        CHECK(0, "the headless device could not be set up (%s)", why[0] ? why : "no reason given");
        return 1;
    }
    const NkUiTextBackend *text = &k_blocks;
#if defined(NK_UI_WITH_SDL_TTF)
    NkUiTtf *ttf = NULL;
    NkUiTextBackend ttf_text;
    if (fonts_root) {
        ttf = fonts_open(fonts_root);
        if (ttf) { ttf_text = nk_ui_ttf_backend(ttf); text = &ttf_text; }
    }
#else
    (void)fonts_root;
#endif
    AceUiInit init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = g.gipa;
    init.instance = g.instance;
    init.physical_device = g.physical;
    init.device = g.device;
    init.queue = g.queue;
    init.queue_family = g.family;
    init.frames_in_flight = 1;
    init.text = text;
    char error[256];
    AceUi *ui = ace_ui_create(&init, error, sizeof(error));
    CHECK(ui != NULL, "ace_ui_create: %s", error);
    if (ui) {
        AceUiFrame empty;
        memset(&empty, 0, sizeof(empty));
        empty.pixel_w = w;
        empty.pixel_h = h;
        empty.display_scale = 1.0f;
        CHECK(present(ui, &empty, w, h, 0) == 0, "an empty frame drew");
        /* The clear colour as this device stores it, from a frame the pass left alone. */
        const uint32_t frame_colour = pixel(w, w / 2, h / 2);
        CHECK(is_frame_colour(frame_colour), "the cleared frame reads %06x, not {0.25, 0.5, 0.75}", frame_colour);
        CHECK(pixel(w, 22, 22) == frame_colour && pixel(w, w - 22, 22) == frame_colour &&
              pixel(w, w / 2, h - 60) == frame_colour, "an empty frame changed the image");
        check_outside(text, &empty, w, h, frame_colour, "an empty frame");
        keyboard_open();
        AceUiFrame f = frame_full(w, h, 1.0f);
        OskHitMap hits;
        memset(&hits, 0, sizeof(hits));
        f.keyboard_hits = &hits;
        CHECK(present(ui, &f, w, h, 0) == 1, "the full frame did not draw");
        for (int i = 0; i < OSK_OVERLAY_CELLS; i++) {
            const int *r = hits.cell[i];
            CHECK(r[0] < r[2] && r[1] < r[3] && osk_hit_cell(&hits, r[0], r[1]) == i,
                  "record did not return key %d", i);
        }
        /* The game frame shows between the chips and above the keyboard. */
        CHECK(pixel(w, w / 2, 40) == frame_colour, "the frame between the chips changed: %06x",
              pixel(w, w / 2, 40));
        CHECK(pixel(w, w / 2, h / 4) == frame_colour, "the frame above the keyboard changed: %06x",
              pixel(w, w / 2, h / 4));
        /* Each chip and the keyboard covered the frame where it stands. */
        CHECK(pixel(w, 22, 22) != frame_colour, "no readout chip at the top left");
        CHECK(pixel(w, w - 22, 22) != frame_colour, "no notice chip at the top right");
        CHECK(pixel(w, w / 2, h - 60) != frame_colour, "no keyboard at the foot of the window");
        /* The 16 px safe area stays the game's. */
        CHECK(pixel(w, 8, 8) == frame_colour && pixel(w, w - 8, h - 8) == frame_colour,
              "the safe area changed");
        check_outside(text, &f, w, h, frame_colour, "the full frame");
        char path[600];
        snprintf(path, sizeof(path), "%s%sace_ui_selftest.ppm", dir ? dir : "", dir ? "/" : "");
        write_ppm(path, w, h);
        printf("ace-ui-selftest: gpu frame written to %s\n", path);
        /* The menu over a running game (#5853): a list laid out elsewhere, drawn by an AceUi of its
         * own over the first one's frame. Here it is the render notice's chip over the readout's
         * present: both show, the same list again for the next present too, and no list draws nothing. */
        {
            AceUiFrame under, over;
            memset(&under, 0, sizeof(under));
            under.pixel_w = w;
            under.pixel_h = h;
            under.display_scale = 1.0f;
            over = under;
            under.readout = "100%  30 FPS";
            over.host_notice_head = k_host_head;
            over.host_notice = k_host_words;
            NkUiConfig config;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_OVERLAY;
            config.text = text;
            NkUi *pages = nk_ui_create(&config);
            s_over_ui = ace_ui_create(&init, error, sizeof(error));
            CHECK(pages && s_over_ui, "the menu's own UI: %s", error);
            if (pages && s_over_ui) {
                s_over_list = NULL;
                CHECK(present(ui, &under, w, h, 0) == 1 && !s_over_drew, "no list drew something");
                CHECK(pixel(w, 24, h - 24) == frame_colour, "no list changed the image");
                s_over_list = build(pages, &over, &s_over_density);
                for (int again = 0; again < 2; again++) {
                    CHECK(present(ui, &under, w, h, 0) == 1 && s_over_drew == 1,
                          "the list did not draw over the in-game UI (present %d)", again);
                    CHECK(pixel(w, 22, 22) != frame_colour && pixel(w, 24, h - 24) != frame_colour,
                          "the present lacks the in-game UI or the list over it (present %d)", again);
                    CHECK(pixel(w, w / 2, h / 2) == frame_colour, "the list changed the frame outside it");
                }
            }
            ace_ui_destroy(s_over_ui);
            s_over_ui = NULL;
            s_over_list = NULL;
            nk_ui_destroy(pages);
        }
        /* An authentic run's render notice alone (#2151): its chip covers the bottom left; the
         * rest of the frame, the top corners and the safe area stay the game's. Hidden again,
         * the pass draws nothing and the frame is the game's everywhere. */
        AceUiFrame host;
        memset(&host, 0, sizeof(host));
        host.pixel_w = w;
        host.pixel_h = h;
        host.display_scale = 1.0f;
        host.host_notice_head = k_host_head;
        host.host_notice = k_host_words;
        host.host_notice_hint = k_host_hint;
        host.keyboard_hits = &hits;
        CHECK(present(ui, &host, w, h, 0) == 1, "the render notice did not draw");
        const OskHitMap no_keys = {0};
        CHECK(memcmp(&hits, &no_keys, sizeof(hits)) == 0, "a render notice left stale keyboard hits");
        CHECK(pixel(w, 24, h - 24) != frame_colour, "no render notice at the bottom left");
        CHECK(pixel(w, 22, 22) == frame_colour && pixel(w, w - 22, 22) == frame_colour &&
              pixel(w, w / 2, h / 2) == frame_colour && pixel(w, w - 24, h - 24) == frame_colour,
              "the render notice changed the frame outside its chip");
        CHECK(pixel(w, 8, h - 8) == frame_colour && pixel(w, 8, 8) == frame_colour,
              "the render notice changed the safe area");
        check_outside(text, &host, w, h, frame_colour, "the render notice");
        snprintf(path, sizeof(path), "%s%sace_ui_selftest_notice.ppm", dir ? dir : "", dir ? "/" : "");
        write_ppm(path, w, h);
        printf("ace-ui-selftest: render notice frame written to %s\n", path);
        host.host_notice = NULL;
        CHECK(present(ui, &host, w, h, 0) == 0, "a hidden render notice drew");
        CHECK(pixel(w, 24, h - 24) == frame_colour, "a hidden render notice left its chip");
        check_outside(text, &host, w, h, frame_colour, "a hidden render notice");
        /* The slowed-logic warning under the readout: two chips, one under the other, with the
         * frame showing in the gap between them and beside the warning. */
        {
            AceUiFrame lf = frame_full(w, h, 1.0f);
            lf.keyboard = NULL;
            lf.logic_notice = k_logic;
            NkUiConfig config;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_OVERLAY;
            config.text = text;
            NkUi *probe = nk_ui_create(&config);
            float density = 1.0f;
            const NkUiDrawList *list = probe ? build(probe, &lf, &density) : NULL;
            int readout[4], logic[4];
            CHECK(list && element_bounds(list, ACE_UI_ID_READOUT, readout) &&
                  element_bounds(list, ACE_UI_ID_LOGIC, logic), "the warning frame did not lay out");
            if (list && element_bounds(list, ACE_UI_ID_READOUT, readout) &&
                element_bounds(list, ACE_UI_ID_LOGIC, logic)) {
                CHECK(present(ui, &lf, w, h, 0) == 1, "the warning frame did not draw");
                const int x = readout[0] + 4, gap_y = (readout[3] + logic[1]) / 2;
                CHECK(logic[1] > readout[3] + 1, "the warning is not apart from the readout");
                CHECK(pixel(w, x, (readout[1] + readout[3]) / 2) != frame_colour &&
                      pixel(w, x, (logic[1] + logic[3]) / 2) != frame_colour,
                      "no readout and warning chips at the top left");
                CHECK(pixel(w, x, gap_y) == frame_colour && pixel(w, logic[2] + 4, (logic[1] + logic[3]) / 2) ==
                      frame_colour, "the frame does not show between and beside the two chips");
                check_outside(text, &lf, w, h, frame_colour, "the warning under the readout");
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_logic.ppm", dir ? dir : "", dir ? "/" : "");
                write_ppm(path, w, h);
                printf("ace-ui-selftest: the warning under the readout written to %s\n", path);
            }
            nk_ui_destroy(probe);
        }
        /* A movie caption: its chip is drawn, and every pixel outside it stays the frame's. */
        {
            AceUiFrame cf;
            memset(&cf, 0, sizeof(cf));
            cf.pixel_w = w;
            cf.pixel_h = h;
            cf.display_scale = 1.0f;
            cf.now_s = 1.0;
            cf.caption = k_caption;
            NkUiConfig config;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_OVERLAY;
            config.text = text;
            NkUi *probe = nk_ui_create(&config);
            float density = 1.0f;
            const NkUiDrawList *list = probe ? build(probe, &cf, &density) : NULL;
            int chip[4] = {0, 0, 0, 0};
            const int laid = list && element_bounds(list, ACE_UI_ID_CAPTION, chip);
            CHECK(laid && present(ui, &cf, w, h, 0) == 1, "the caption frame did not draw");
            if (laid) {
                int outside = 0;
                for (int y = 0; y < h; y++)
                    for (int x = 0; x < w; x++)
                        outside += (x < chip[0] - 1 || x > chip[2] || y < chip[1] - 1 || y > chip[3]) &&
                                   pixel(w, x, y) != frame_colour;
                CHECK(outside == 0 && pixel(w, chip[0] + 6, (chip[1] + chip[3]) / 2) != frame_colour,
                      "the caption changed %d pixels outside its chip", outside);
                cf.caption = NULL;
                CHECK(present(ui, &cf, w, h, 0) == 0, "a frame without a caption drew the UI pass");
            }
            nk_ui_destroy(probe);
        }
        /* The cheats marker of an authentic run (#2639): alone at the top left, drawn through
         * the same pass, with the game's frame untouched beside and under it. */
        {
            AceUiFrame cf;
            memset(&cf, 0, sizeof(cf));
            cf.pixel_w = w;
            cf.pixel_h = h;
            cf.display_scale = 1.0f;
            cf.now_s = 1.0;
            cf.reduce_motion = 1;
            cf.cheats_marker = k_cheats;
            NkUiConfig config;
            memset(&config, 0, sizeof(config));
            config.host = NK_UI_HOST_OVERLAY;
            config.text = text;
            NkUi *probe = nk_ui_create(&config);
            float density = 1.0f;
            const NkUiDrawList *list = probe ? build(probe, &cf, &density) : NULL;
            int chip[4];
            CHECK(list && element_bounds(list, ACE_UI_ID_CHEATS, chip), "the cheats marker frame did not lay out");
            if (list && element_bounds(list, ACE_UI_ID_CHEATS, chip)) {
                CHECK(present(ui, &cf, w, h, 0) == 1, "the cheats marker frame did not draw");
                CHECK(pixel(w, chip[0] + 4, (chip[1] + chip[3]) / 2) != frame_colour,
                      "no cheats marker chip at the top left");
                CHECK(pixel(w, chip[2] + 4, (chip[1] + chip[3]) / 2) == frame_colour &&
                      pixel(w, chip[0] + 4, chip[3] + 4) == frame_colour && pixel(w, w / 2, h / 2) == frame_colour,
                      "the frame does not show beside and under the cheats marker");
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_cheats.ppm", dir ? dir : "", dir ? "/" : "");
                write_ppm(path, w, h);
                printf("ace-ui-selftest: the cheats marker written to %s\n", path);
                cf.cheats_marker = NULL;
                CHECK(present(ui, &cf, w, h, 0) == 0, "a run without cheats drew the UI pass");
            }
            nk_ui_destroy(probe);
        }
        /* The player's notification toast (an achievement unlocked, #1316) at 100% and 150%
         * display scale: its chip at the window's right, the rest of the frame the game's. */
        for (int s = 0; s < 2; s++) toast_picture(ui, text, w, h, s ? 1.5f : 1.0f, frame_colour, dir);
        /* The message dialog, an error dialog, the save list and its delete question (#3389):
         * each dims the whole frame and stands in the middle of it. */
        {
            static const char *const names[] = { "question", "error", "list", "delete" };
            for (int k = 0; k < 4; k++) {
                AceUiFrame modal = frame_modal(w, h, 1.0f);
                if (k == 0) {
                    dialog_open_text("Do you want to overwrite the save data in this slot?\nThe data it "
                                     "holds will be lost.", 0x110u);
                    modal.dialog = &s_dialog;
                } else if (k == 1) {
                    msgdialog_overlay_reset(&s_dialog);
                    msgdialog_overlay_open(&s_dialog, NULL, 1, 0x80110327u, 0u);
                    modal.dialog = &s_dialog;
                } else {
                    save_list_open_rows(k == 2 ? SAVELIST_MODE_SAVE : SAVELIST_MODE_DELETE, 12, 4);
                    if (k == 3) (void)savelist_overlay_press(&s_save_list, MSGDIALOG_KEY_SELECT);
                    modal.save_list = &s_save_list;
                }
                CHECK(present(ui, &modal, w, h, 0) == 1, "the %s dialog did not draw", names[k]);
                /* With every glyph rasterised, the panel, and for the delete question the save,
                 * every line and both labels, count as shown (#3507): the question is unlocked. */
                CHECK(s_dialog_report.result == DIALOG_UI_DRAWN, "the %s dialog drew but did not count as shown", names[k]);
                CHECK(pixel(w, 8, 8) != frame_colour && pixel(w, w - 8, h - 8) != frame_colour,
                      "the %s dialog: the frame around it is not dimmed", names[k]);
                CHECK(pixel(w, w / 2 - 250, h / 2) != pixel(w, 8, 8),
                      "the %s dialog: no panel in the middle of the window", names[k]);
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_dialog_%s.ppm", dir ? dir : "",
                         dir ? "/" : "", names[k]);
                write_ppm(path, w, h);
                printf("ace-ui-selftest: the %s dialog written to %s\n", names[k], path);
            }
            msgdialog_overlay_reset(&s_dialog);
            savelist_overlay_reset(&s_save_list);
        }
        /* Long and empty questions (#5931), each followed by an ordinary question and a save list
         * the same UI still shows. Only the window without room for the buttons shows none, and
         * says that it is the question's. A target that cannot be drawn into is the display's. */
        {
            static const struct { const char *name; const char *text; int w, h; float scale; DialogUiResult result; } cases[] = {
                { "12_lines", s_lines_12, 1280, 720, 1.0f, DIALOG_UI_DRAWN },
                { "60_lines", s_lines_60, 1280, 720, 1.0f, DIALOG_UI_DRAWN },
                { "60_lines_150", s_lines_60, 1280, 720, 1.5f, DIALOG_UI_DRAWN },
                { "60_lines_small", s_lines_60, 480, 272, 1.0f, DIALOG_UI_DRAWN },
                { "kana_150", s_kana, 960, 544, 1.5f, DIALOG_UI_DRAWN },
                { "no_text", "", 1280, 720, 1.0f, DIALOG_UI_DRAWN },
                { "smallest", s_lines_12, 160, 90, 1.0f, DIALOG_UI_DRAWN },
                { "no_room", "Delete it?", 48, 24, 1.0f, DIALOG_UI_NO_ROOM },
                { "narrow", "Delete it?", 30, 200, 1.0f, DIALOG_UI_NO_ROOM },
                { "blank_lines", "\nA\n\nB\n\nC?", 100, 60, 1.0f, DIALOG_UI_DRAWN },
            };
            dialog_long_texts();
            for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
                AceUiFrame modal = frame_modal(cases[c].w, cases[c].h, cases[c].scale);
                modal.dialog = &s_dialog;
                modal.cheats_marker = k_cheats;
                modal.readout = "100%  30 FPS";
                dialog_open_utf8(cases[c].text, 0x10u);
                CHECK(present(ui, &modal, cases[c].w, cases[c].h, 0) == 1, "%s did not draw", cases[c].name);
                CHECK(s_dialog_report.result == cases[c].result, "%s reports %d", cases[c].name,
                      (int)s_dialog_report.result);
                CHECK(strncmp(cases[c].name, "60", 2u) != 0 ||
                          (s_dialog_report.lines.total == 60 && s_dialog_report.lines.shown < 60),
                      "%s shows %d of %d lines", cases[c].name, s_dialog_report.lines.shown,
                      s_dialog_report.lines.total);
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_dialog_%s.ppm", dir ? dir : "",
                         dir ? "/" : "", cases[c].name);
                write_ppm(path, cases[c].w, cases[c].h);
                AceUiFrame after = frame_modal(w, h, 1.0f);
                dialog_open_utf8("Delete it?", 0x10u);
                after.dialog = &s_dialog;
                CHECK(present(ui, &after, w, h, 0) == 1 && s_dialog_report.result == DIALOG_UI_DRAWN,
                      "the question after %s is not shown", cases[c].name);
                save_list_open_rows(SAVELIST_MODE_LOAD, 12, 4);
                after.dialog = NULL;
                after.save_list = &s_save_list;
                CHECK(present(ui, &after, w, h, 0) == 1 && s_dialog_report.result == DIALOG_UI_DRAWN,
                      "the save list after %s is not shown", cases[c].name);
            }
            /* A list and a notice in a window with no room for their panel: theirs alone. */
            for (int k = 0; k < 2; k++) {
                AceUiFrame small = frame_modal(48, 24, 1.0f);
                save_list_open_rows(SAVELIST_MODE_LOAD, 6, 5);
                dialog_open_utf8(s_lines_60, 0u);
                if (k) small.dialog = &s_dialog;
                else small.save_list = &s_save_list;
                (void)present(ui, &small, 48, 24, 0);
                CHECK(s_dialog_report.result == DIALOG_UI_NO_ROOM, "%s in a 48x24 window reports %d",
                      k ? "a notice" : "a save list", (int)s_dialog_report.result);
            }
            AceUiFrame modal = frame_modal(w, h, 1.0f);
            dialog_open_utf8("", 0x10u);
            modal.dialog = &s_dialog;
            AceUiTarget none;
            memset(&none, 0, sizeof(none));
            none.cmd = g.cb;
            s_dialog_report.result = DIALOG_UI_DRAWN;
            CHECK(ace_ui_record(ui, &none, &modal, &s_dialog_report, NULL) == 0 &&
                      s_dialog_report.result == DIALOG_UI_FAILED, "a target with no image is not a failed draw");
            msgdialog_overlay_reset(&s_dialog);
            savelist_overlay_reset(&s_save_list);
        }
        /* The delete question with one character the text engine cannot draw (#3507). In the
         * question (D) or the save it is about (S) a box stands for it and the question is shown.
         * Without the box as well (d, s) the question is unread, so the present draws but does
         * not count as showing it. A glyph missing from the controls hint (C) does not matter.
         * Each case has its own UI, so no glyph a case cached answers for the next. */
        {
            /* A label that cannot be drawn is the display's failure, for every question has it;
             * a character of the question or the save's title is this question's alone (#5931).
             * MUTANT: result FAILED for a missing glyph of the question -- d and s fail.
             * MUTANT: with_boxes copies its text unchanged -- D and S are not shown. */
            static const struct { char refused; int no_box; DialogUiResult result; } cases[] = {
                { 'D', 0, DIALOG_UI_DRAWN }, { 'S', 0, DIALOG_UI_DRAWN },
                { 'D', 1, DIALOG_UI_NO_GLYPH }, { 'S', 1, DIALOG_UI_NO_GLYPH },
                { 'Y', 0, DIALOG_UI_FAILED }, { 'N', 0, DIALOG_UI_FAILED }, { 'C', 0, DIALOG_UI_DRAWN },
            };
            AceUiInit refusing = init;
            refusing.text = &k_blocks_refusing;
            for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
                char error_refusing[256];
                s_refused = cases[c].refused;
                s_refused_box = cases[c].no_box;
                AceUi *probe = ace_ui_create(&refusing, error_refusing, sizeof(error_refusing));
                CHECK(probe != NULL, "ace_ui_create without '%c': %s", cases[c].refused, error_refusing);
                if (!probe) continue;
                AceUiFrame modal = frame_modal(w, h, 1.0f);
                save_list_open_rows(SAVELIST_MODE_DELETE, 12, 4);
                (void)savelist_overlay_press(&s_save_list, MSGDIALOG_KEY_SELECT);
                modal.save_list = &s_save_list;
                CHECK(present(probe, &modal, w, h, 0) == 1, "the delete question without '%c' drew nothing",
                      cases[c].refused);
                CHECK(s_dialog_report.result == cases[c].result, "the delete question without '%c'%s reports %d",
                      cases[c].refused, cases[c].no_box ? " or the box" : "", (int)s_dialog_report.result);
                if (c == 0) {
                    snprintf(path, sizeof(path), "%s%sace_ui_selftest_dialog_box.ppm", dir ? dir : "",
                             dir ? "/" : "");
                    write_ppm(path, w, h);
                    /* A long question whose "More below" cannot be drawn is not shown whole. */
                    s_refused = 'M';
                    AceUi *more = ace_ui_create(&refusing, error_refusing, sizeof(error_refusing));
                    modal.save_list = NULL;
                    modal.dialog = &s_dialog;
                    dialog_open_utf8(s_lines_60, 0x10u);
                    CHECK(more && present(more, &modal, w, h, 0) == 1 &&
                              s_dialog_report.result == DIALOG_UI_NO_GLYPH,
                          "a long question without its \"More below\" reports %d", (int)s_dialog_report.result);
                    ace_ui_destroy(more);
                    msgdialog_overlay_reset(&s_dialog);
                }
                ace_ui_destroy(probe);
                savelist_overlay_reset(&s_save_list);
            }
            s_refused = 0;
            s_refused_box = 0;
        }
#if defined(NK_UI_WITH_SDL_TTF)
        /* In the launcher's fonts: a Korean question is drawn in Hangul, from the Korean face
         * after the Japanese one, and a character no bundled font has (Devanagari) as a box. Both
         * are shown and can be answered. */
        if (ttf) {
            static const char hangul[] = "\xEC\xA0\x80\xEC\x9E\xA5\xED\x95\x98\xEC\x8B\x9C\xEA\xB2\xA0"
                                         "\xEC\x8A\xB5\xEB\x8B\x88\xEA\xB9\x8C?";   /* "Save?" */
            static const char devanagari[] = "\xE0\xA4\x95\xE0\xA4\xAF\xE0\xA4\xBE?";
            NkUiGlyph glyphs[16];
            const int count = ttf_text.shape(ttf_text.user, NK_UI_FONT_BODY, 16, hangul, sizeof(hangul) - 2u,
                                             glyphs, 16);
            int korean = count == 8;
            for (int i = 0; i < count && i < 16; i++)
                korean = korean && (glyphs[i].glyph >> 24) == 2u && (glyphs[i].glyph & 0x00FFFFFFu) != 0u;
            CHECK(korean, "the Hangul of a question is not drawn from the Korean face (%d glyphs)", count);
            CHECK(ttf_text.covers(ttf_text.user, NK_UI_FONT_BODY, 0xC800u) &&
                  ttf_text.covers(ttf_text.user, NK_UI_FONT_BODY, 0x25A1u) &&
                  !ttf_text.covers(ttf_text.user, NK_UI_FONT_BODY, 0x0915u),
                  "the fonts' own account of Hangul, the box and a Devanagari letter is wrong");
            static const struct { const char *name, *text; } scripts[] = {
                { "hangul", hangul }, { "no_font", devanagari },
            };
            for (size_t k = 0; k < sizeof(scripts) / sizeof(scripts[0]); k++) {
                AceUiFrame modal = frame_modal(w, h, 1.0f);
                modal.dialog = &s_dialog;
                dialog_open_utf8(scripts[k].text, 0x10u);
                CHECK(present(ui, &modal, w, h, 0) == 1 && s_dialog_report.result == DIALOG_UI_DRAWN,
                      "the %s question is not shown (%d)", scripts[k].name, (int)s_dialog_report.result);
                snprintf(path, sizeof(path), "%s%sace_ui_selftest_dialog_%s.ppm", dir ? dir : "",
                         dir ? "/" : "", scripts[k].name);
                write_ppm(path, w, h);
            }
            msgdialog_overlay_reset(&s_dialog);
        }
#endif
#if !defined(ACE_UI_SELFTEST_S1)
        /* The launch notice with every part on: its chip grows down from the top right, and the
         * frame beside it, under it and in the safe area stays the game's. */
        if (s_every[0]) {
            AceUiFrame every = frame_notice(w, h, 1.0f, s_every);
            CHECK(present(ui, &every, w, h, 0) == 1, "the launch notice with every part on did not draw");
            CHECK(pixel(w, w - 22, 22) != frame_colour, "every part on: no notice chip at the top right");
            CHECK(pixel(w, w / 2 - 40, 40) == frame_colour && pixel(w, w - 22, h / 2) == frame_colour &&
                  pixel(w, w - 8, 8) == frame_colour && pixel(w, 8, h - 8) == frame_colour,
                  "every part on: the notice changed the frame outside its chip");
            check_outside(text, &every, w, h, frame_colour, "every part on");
            snprintf(path, sizeof(path), "%s%sace_ui_selftest_every_part.ppm", dir ? dir : "", dir ? "/" : "");
            write_ppm(path, w, h);
            printf("ace-ui-selftest: every part on written to %s\n", path);
        }
#endif
        ace_ui_destroy(ui);
    }
    gpu_close();
    cell_gpu_toast_small(dir, text);
    cell_gpu_touch_pad(dir, text);
#if defined(NK_UI_WITH_SDL_TTF)
    nk_ui_ttf_destroy(ttf);
#endif
    return 0;
}

int main(int argc, char **argv) {
    const char *dir = NULL, *fonts = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--fonts") == 0 && i + 1 < argc) fonts = argv[++i];
        else dir = argv[i];
    }
    cell_layout();
    cell_logic_notice();
    cell_cheats_marker();
    cell_caption();
    cell_dialogs();
    cell_dialog_long();
    cell_dialog_boxes();
    cell_dialog_chips();
    cell_touch_pad();
    cell_notes_beside_touch_pad(fonts);
    cell_notes_kept();
#if !defined(ACE_UI_SELFTEST_S1)
    cell_notice_every_part(fonts);
    cell_toast_online_refusal(fonts);
#endif
    int gpu = cell_gpu(dir, fonts);
    if (s_fail) {
        fprintf(stderr, "ace-ui-selftest: %d check(s) FAILED\n", s_fail);
        return 1;
    }
    if (gpu == 77) {
        /* The layout passed; the GPU leg did not run. 77 keeps that visible. */
        printf("ace-ui-selftest: layout PASS; gpu SKIP\n");
        return 77;
    }
#if defined(NK_UI_WITH_SDL_TTF)
    if (s_fonts_skipped) {
        /* Everything else passed; the launcher's fonts were not laid out or drawn. */
        printf("ace-ui-selftest: layout and gpu PASS with block glyphs; the launcher's fonts SKIP\n");
        return 77;
    }
#endif
    printf("ace-ui-selftest: PASS (layout, gpu)\n");
    return 0;
}
