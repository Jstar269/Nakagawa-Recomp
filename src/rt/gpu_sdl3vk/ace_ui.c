/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * ace_ui.c - Ace Mode's in-game UI pass (contract in ace_ui.h).
 */
/* Every Vulkan call goes through a loaded pointer: no prototype, no loader dependency. */
#define VK_NO_PROTOTYPES 1
#define NK_UI_WITH_VULKAN 1
#include "ace_ui.h"

#include "nk_ui_draw.h"
#include "nk_ui_text.h"
#include "nk_ui_theme.h"
#include "nk_ui_widgets.h"
#include "backend/nk_ui_vk.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ACE_UI_MAX_IMAGES 8u

struct AceUi {
    AceUiInit init;
    NkUi *ui;
    NkUiVk *vk;
    VkFormat format;                         /* the render pass's and the backend's */
    VkRenderPass pass;
    uint64_t gen;                            /* the swapchain the views below were made for */
    int have_gen;
    uint32_t image_count;
    VkExtent2D extent;
    VkImageView views[ACE_UI_MAX_IMAGES];
    VkFramebuffer fbs[ACE_UI_MAX_IMAGES];
    PFN_vkCreateRenderPass CreateRenderPass;
    PFN_vkDestroyRenderPass DestroyRenderPass;
    PFN_vkCreateImageView CreateImageView;
    PFN_vkDestroyImageView DestroyImageView;
    PFN_vkCreateFramebuffer CreateFramebuffer;
    PFN_vkDestroyFramebuffer DestroyFramebuffer;
    PFN_vkCmdBeginRenderPass CmdBeginRenderPass;
    PFN_vkCmdEndRenderPass CmdEndRenderPass;
    PFN_vkQueueWaitIdle QueueWaitIdle;
};

static void set_error(char *out, size_t size, const char *text) {
    if (out && size) snprintf(out, size, "%s", text);
}

/* ---- layout ------------------------------------------------------------------------------- */

static NkUiSizing sizing(NkUiSizeKind kind, float value) {
    NkUiSizing s;
    memset(&s, 0, sizeof(s));
    s.kind = kind;
    s.value = value;
    return s;
}

static NkUiLayout layout(NkUiLayoutDirection direction, NkUiSizing w, NkUiSizing h, float gap) {
    NkUiLayout l;
    memset(&l, 0, sizeof(l));
    l.direction = direction;
    l.width = w;
    l.height = h;
    l.gap = gap;
    return l;
}

/* 0xRRGGBBAA with its alpha scaled by `a` (0 to 1). */
static uint32_t faded(uint32_t rgba, float a) {
    uint32_t alpha = rgba & 0xFFu;
    if (a < 0.0f) a = 0.0f;
    if (a > 1.0f) a = 1.0f;
    return (rgba & 0xFFFFFF00u) | (uint32_t)((float)alpha * a + 0.5f);
}

/* Every run here is one line. Clay sizes a run's box from its words measured one by one, which
 * can come out a pixel or two narrower than the run shaped whole, and the Vulkan backend clips a
 * run to its box; so each run is laid out with its spaces made no-break spaces, which keeps it
 * one slice, measured and drawn alike (as the launcher keeps a folder path on one line). */
static void no_break(const char *text, size_t length, char *buf, size_t cap) {
    size_t used = 0;
    for (size_t i = 0; i < length && text[i] && used + 3u < cap; i++) {
        if (text[i] == ' ') {
            buf[used++] = (char)0xC2;
            buf[used++] = (char)0xA0;
        } else {
            buf[used++] = text[i];
        }
    }
    buf[used] = '\0';
}

static const char *one_line(NkUi *ui, const char *text) {
    char buf[1024];
    no_break(text, strlen(text), buf, sizeof(buf));
    return nk_ui_frame_text(ui, buf);
}

/* The most whole words from the start of `text` that fit `width` as one such run: their length
 * in bytes, at least the first word (a word wider than the line is the caller's to cut). */
static size_t line_of_words(const NkUi *ui, const char *text, const NkUiTextStyle *style, float width) {
    char buf[1024];
    size_t fit = 0, end = 0;
    while (text[end]) {
        while (text[end] && text[end] != ' ') end++;
        no_break(text, end, buf, sizeof(buf));
        if (fit && nk_ui_text_width(ui, buf, style) > width) break;
        fit = end;
        while (text[end] == ' ') end++;
    }
    return fit;
}

/* One line of wrapped words from *rest, as a run measured whole: a line the layout engine
 * wrapped is sized from its words measured one by one, so it could lose its end to the clip
 * (above). The whole words that fit `width`; on the last line, an ellipsis after them when words
 * are left over. Moves *rest past what it took. */
static const char *words_line(NkUi *ui, const char **rest, const NkUiTextStyle *style, float width,
                              int last) {
    static const char ellipsis[] = "\xE2\x80\xA6";
    char run[1024];
    const char *text = *rest;
    size_t length = line_of_words(ui, text, style, width);
    const char *after = text + length;
    while (after[0] == ' ') after++;
    const int cut = last && after[0];
    if (cut) length = line_of_words(ui, text, style, width - nk_ui_text_width(ui, ellipsis, style));
    no_break(text, length, run, sizeof(run) - sizeof(ellipsis));
    if (cut) strcat(run, ellipsis);
    *rest = cut ? "" : after;
    /* A single word wider than the line is shortened like any other run. */
    if (nk_ui_text_width(ui, run, style) > width)
        return one_line(ui, nk_ui_text_clamp(ui, run, style, width, 1));
    return nk_ui_frame_text(ui, run);
}

/* A chip: surface_high with a line_strong edge, or paper on it with a strong edge in high
 * contrast; the edge is part of the shape, never the only cue. */
static NkUiStyle chip_style(const NkUiTheme *theme, int high_contrast, float a) {
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    style.fill_rgba = faded(theme->surface_high, a);
    style.border_rgba = faded(high_contrast ? theme->paper : theme->line_strong, a);
    style.border_width = high_contrast ? 2.0f : NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_CHIP;
    return style;
}

/* UTF-16 units to UTF-8, a lone surrogate as U+FFFD; returns bytes written. */
static size_t utf8_of(const uint16_t *units, int count, char *out, size_t cap) {
    size_t used = 0;
    if (!cap) return 0;
    for (int i = 0; i < count && units[i]; i++) {
        uint32_t cp = units[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < count &&
            units[i + 1] >= 0xDC00u && units[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (units[i + 1] - 0xDC00u);
            i++;
        } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        char b[4];
        size_t n;
        if (cp < 0x80u) { b[0] = (char)cp; n = 1; }
        else if (cp < 0x800u) { b[0] = (char)(0xC0u | (cp >> 6)); b[1] = (char)(0x80u | (cp & 0x3Fu)); n = 2; }
        else if (cp < 0x10000u) {
            b[0] = (char)(0xE0u | (cp >> 12)); b[1] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            b[2] = (char)(0x80u | (cp & 0x3Fu)); n = 3;
        } else {
            b[0] = (char)(0xF0u | (cp >> 18)); b[1] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            b[2] = (char)(0x80u | ((cp >> 6) & 0x3Fu)); b[3] = (char)(0x80u | (cp & 0x3Fu)); n = 4;
        }
        if (used + n + 1u > cap) break;
        memcpy(out + used, b, n);
        used += n;
    }
    out[used] = '\0';
    return used;
}

static const char *cell_label(const OskCell *c, char ch[2]) {
    switch (c->kind) {
    case OSK_CELL_CHAR: ch[0] = c->ch; ch[1] = '\0'; return ch;
    case OSK_CELL_SPACE: return NK_UI_STR(RUNTIME_KEYBOARD_SPACE);
    case OSK_CELL_BKSP: return NK_UI_STR(RUNTIME_KEYBOARD_BKSP);
    case OSK_CELL_CASE: return NK_UI_STR(RUNTIME_KEYBOARD_CASE);
    case OSK_CELL_CANCEL: return NK_UI_STR(RUNTIME_KEYBOARD_CANCEL);
    case OSK_CELL_OK: return NK_UI_STR(RUNTIME_KEYBOARD_OK);
    default: return "";
    }
}

/* The keyboard: the guest's description, the text with its caret, the grid and the controls,
 * in one panel at the foot of the window. Input still reaches it the way it does today (the
 * pad and the keyboard through the session API); this only draws it. */
static void keyboard_layout(NkUi *ui, const NkUiTheme *theme, const OskOverlay *o,
                            float logical_w, float logical_h, int high_contrast) {
    float panel_w = logical_w - 2.0f * NK_UI_SPACE_4;
    if (panel_w > 720.0f) panel_w = 720.0f;
    float inner = panel_w - 2.0f * NK_UI_SPACE_4;
    float unit = inner / 10.0f;
    /* Seven rows, the text around them and the chips above fit the window: the keys shrink
     * before anything is cut off. Outside the rows the panel takes about 144 px (its padding,
     * the description, the field, the hint and their gaps) and the chips about 62. */
    float key_h = (logical_h - 2.0f * NK_UI_SPACE_4 - 62.0f - 144.0f) / (float)OSK_OVERLAY_ROWS;
    if (key_h > 34.0f) key_h = 34.0f;
    if (key_h < 14.0f) key_h = 14.0f;
    NkUiLayout panel = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, panel_w),
                              sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_2);
    panel.padding_left = panel.padding_right = NK_UI_SPACE_4;
    panel.padding_top = panel.padding_bottom = NK_UI_SPACE_3;
    NkUiStyle panel_style;
    memset(&panel_style, 0, sizeof(panel_style));
    panel_style.fill_rgba = faded(theme->surface_raised, 0.94f);
    panel_style.border_rgba = high_contrast ? theme->paper : theme->line_strong;
    panel_style.border_width = high_contrast ? 2.0f : NK_UI_BORDER_HAIRLINE;
    panel_style.corner_radius = NK_UI_RADIUS_TILE;
    if (!nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD, &panel, &panel_style)) return;

    char text[OSK_OVERLAY_TEXT_MAX * 4 + 4];
    NkUiTextStyle desc_style = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
    desc_style.wrap = false;
    (void)utf8_of(o->desc, OSK_OVERLAY_DESC_MAX, text, sizeof(text));
    if (text[0])
        nk_ui_text(ui, ACE_UI_ID_KEYBOARD_DESC,
                   one_line(ui, nk_ui_text_clamp(ui, text, &desc_style, inner, 1)), &desc_style);

    NkUiLayout field = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                              sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
    field.padding_left = field.padding_right = NK_UI_SPACE_3;
    field.padding_top = field.padding_bottom = NK_UI_SPACE_2;
    NkUiStyle field_style;
    memset(&field_style, 0, sizeof(field_style));
    field_style.fill_rgba = theme->surface;
    field_style.border_rgba = high_contrast ? theme->paper : theme->line_strong;
    field_style.border_width = NK_UI_BORDER_HAIRLINE;
    field_style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD_FIELD, &field, &field_style)) {
        size_t n = utf8_of(o->text, o->len, text, sizeof(text) - 2u);
        text[n] = '_';                       /* the caret, where the next character goes */
        text[n + 1u] = '\0';
        NkUiTextStyle field_text = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
        field_text.wrap = false;
        /* The end of the text is what the person is typing: a long one keeps its end. */
        const char *shown = text;
        while (shown[0] && nk_ui_text_width(ui, shown, &field_text) > inner - 2.0f * NK_UI_SPACE_3) {
            shown++;
            while (((unsigned char)shown[0] & 0xC0u) == 0x80u) shown++;
        }
        nk_ui_text(ui, ACE_UI_ID_KEYBOARD_TEXT, one_line(ui, shown), &field_text);
        nk_ui_end_container(ui);
    }

    OskCell cells[OSK_OVERLAY_CELLS];
    int n = osk_overlay_cells(o, cells, OSK_OVERLAY_CELLS);
    NkUiLayout grid = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_GROW, 0.0f),
                             sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
    int grid_open = nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD_GRID, &grid, NULL);
    for (int row = 0; grid_open && row < OSK_OVERLAY_ROWS; row++) {
        NkUiLayout line = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                 sizing(NK_UI_SIZE_FIXED, key_h), 0.0f);
        if (!nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD_ROWS + (NkUiId)row, &line, NULL)) continue;
        for (int i = 0; i < n; i++) {
            const OskCell *c = &cells[i];
            if (c->row != row) continue;
            NkUiLayout key = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, unit * (float)c->span),
                                    sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
            key.padding_left = key.padding_right = 2.0f;
            key.padding_top = key.padding_bottom = 2.0f;
            if (!nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD_KEYS + (NkUiId)(2 * i) + 0x1000u,
                                       &key, NULL)) {
                continue;
            }
            NkUiLayout cap = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                    sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
            cap.align_x = NK_UI_ALIGN_CENTER;
            cap.align_y = NK_UI_ALIGN_CENTER;
            NkUiStyle cap_style;
            memset(&cap_style, 0, sizeof(cap_style));
            cap_style.corner_radius = NK_UI_RADIUS_CHIP;
            uint32_t label_rgba = theme->paper;
            if (c->highlight) {
                cap_style.fill_rgba = theme->accent_dark;
                cap_style.border_rgba = high_contrast ? theme->paper : theme->focus;
                cap_style.border_width = high_contrast ? 2.0f : NK_UI_BORDER_HAIRLINE;
                label_rgba = theme->ink;
            } else if (c->enabled) {
                cap_style.fill_rgba = theme->surface_high;
                cap_style.border_rgba = theme->line_strong;
                cap_style.border_width = NK_UI_BORDER_HAIRLINE;
            } else {
                cap_style.fill_rgba = theme->surface;
                label_rgba = theme->dim;
            }
            if (nk_ui_begin_container(ui, ACE_UI_ID_KEYBOARD_KEYS + (NkUiId)(2 * i), &cap, &cap_style)) {
                char ch[2];
                NkUiTextStyle label = nk_ui_type(c->kind == OSK_CELL_CHAR ? NK_UI_TYPE_DATA
                                                                         : NK_UI_TYPE_LABEL_S,
                                                 label_rgba);
                label.wrap = false;
                nk_ui_text(ui, ACE_UI_ID_KEYBOARD_KEYS + (NkUiId)(2 * i + 1), cell_label(c, ch), &label);
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    if (grid_open) nk_ui_end_container(ui);
    NkUiTextStyle hint = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    hint.wrap = false;
    nk_ui_text(ui, ACE_UI_ID_KEYBOARD_HINT,
               one_line(ui, nk_ui_text_clamp(ui, NK_UI_STR(RUNTIME_KEYBOARD_HINT),
                                             &hint, inner, 1)),
               &hint);
    nk_ui_end_container(ui);
}

/* The render notice (#2151): one chip at the bottom left, its heading in the warning colour, the
 * words wrapped to at most three lines, and the way to hide it. It does not fade: it stays until
 * the person hides it. */
static void host_notice_layout(NkUi *ui, const NkUiTheme *theme, const AceUiFrame *f,
                               float logical_w) {
    float chip_w = logical_w - 2.0f * NK_UI_SPACE_4;
    if (chip_w > 440.0f) chip_w = 440.0f;
    const float inner = chip_w - 2.0f * NK_UI_SPACE_3;
    NkUiLayout fill = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                             sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
    if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_FILL, &fill, NULL)) nk_ui_end_container(ui);
    NkUiLayout row = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                            sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
    row.align_x = NK_UI_ALIGN_START;
    if (!nk_ui_begin_container(ui, ACE_UI_ID_HOST_ROW, &row, NULL)) return;
    NkUiLayout chip = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, chip_w),
                             sizing(NK_UI_SIZE_FIT, 0.0f), 2.0f);
    chip.padding_left = chip.padding_right = NK_UI_SPACE_3;
    chip.padding_top = chip.padding_bottom = NK_UI_SPACE_2;
    NkUiStyle style = chip_style(theme, f->high_contrast, 1.0f);
    if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_NOTICE, &chip, &style)) {
        NkUiTextStyle head = nk_ui_type(NK_UI_TYPE_LABEL_S, theme->warning);
        NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_CAPTION, theme->paper);
        NkUiTextStyle hint = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
        head.wrap = false;
        words.wrap = false;
        hint.wrap = false;
        if (f->host_notice_head && f->host_notice_head[0])
            nk_ui_text(ui, ACE_UI_ID_HOST_NOTICE_HEAD,
                       one_line(ui, nk_ui_text_clamp(ui, f->host_notice_head, &head, inner, 1)), &head);
        const char *rest = f->host_notice;
        for (int line = 0; line < ACE_UI_HOST_NOTICE_LINES && rest[0]; line++)
            nk_ui_text(ui, ACE_UI_ID_HOST_NOTICE_TEXT + (NkUiId)line,
                       words_line(ui, &rest, &words, inner, line + 1 == ACE_UI_HOST_NOTICE_LINES),
                       &words);
        if (f->host_notice_hint && f->host_notice_hint[0])
            nk_ui_text(ui, ACE_UI_ID_HOST_NOTICE_HINT,
                       one_line(ui, nk_ui_text_clamp(ui, f->host_notice_hint, &hint, inner, 1)), &hint);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* The toast's glyphs when it has no badge picture, drawn from the UI's own shapes in a 48 x 48
 * box as the launcher's achievement card draws them (src/player/ui/scr_title.c): a filled
 * trophy for an unlock and an exclamation mark in a ring for any other message. A ring is a
 * filled circle with the slot's fill inside it. Static: nk_ui_shapes keeps the pointer until the
 * frame is drawn; the colours are set each frame. */
static NkUiShape s_toast_trophy[] = {
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {12.5f, 17.0f, 5.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {12.5f, 17.0f, 3.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {35.5f, 17.0f, 5.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {35.5f, 17.0f, 3.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {13.0f, 8.0f, 22.0f, 4.0f}},
    {NK_UI_SHAPE_POLY, 0u, 0.0f, 4u, {14.5f, 11.0f, 33.5f, 11.0f, 32.0f, 24.0f, 16.0f, 24.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 23.5f, 8.0f}},
    {NK_UI_SHAPE_RECT, 0u, 0.0f, 0u, {22.0f, 30.0f, 4.0f, 6.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {16.5f, 35.5f, 15.0f, 4.0f}},
    {NK_UI_SHAPE_RECT, 0u, 1.5f, 0u, {14.0f, 39.0f, 20.0f, 3.5f}},
};
static const int s_toast_trophy_ground[] = {0, 1, 0, 1, 0, 0, 0, 0, 0, 0};
static NkUiShape s_toast_mark[] = {
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 24.0f, 15.0f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 24.0f, 12.5f}},
    {NK_UI_SHAPE_RECT, 0u, 1.4f, 0u, {22.6f, 15.0f, 2.8f, 11.5f}},
    {NK_UI_SHAPE_CIRCLE, 0u, 0.0f, 0u, {24.0f, 31.5f, 1.9f}},
};
static const int s_toast_mark_ground[] = {0, 1, 0, 0};

/* The toast: a fixed width (ACE_UI_HOST_TOAST_WIDTH, less where the window is narrower), at the
 * top right where it always stood, on the chip's opaque dark fill so it reads over a bright game
 * frame, with an accent edge down its left side. The icon slot, then the eyebrow in the accent,
 * the title in the strong style on at most `lines` lines (an ellipsis ends a longer one), and
 * the detail in the dim style. It fades out with host_toast_alpha. */
static void host_toast_layout(NkUi *ui, const NkUiTheme *theme, const AceUiFrame *f,
                              float logical_w, int lines) {
    const float a = f->host_toast_alpha;
    const float edge = 4.0f;
    float chip_w = logical_w - 2.0f * NK_UI_SPACE_4;
    if (chip_w > ACE_UI_HOST_TOAST_WIDTH) chip_w = ACE_UI_HOST_TOAST_WIDTH;
    const float side = ACE_UI_HOST_TOAST_ICON;
    const float inner = chip_w - edge - side - 2.0f * NK_UI_SPACE_3 - NK_UI_SPACE_3;
    NkUiLayout row = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                            sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
    row.align_x = NK_UI_ALIGN_END;
    if (!nk_ui_begin_container(ui, ACE_UI_ID_HOST_TOAST_ROW, &row, NULL)) return;
    NkUiLayout chip = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, chip_w),
                             sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_3);
    chip.padding_right = NK_UI_SPACE_3;
    chip.align_y = NK_UI_ALIGN_CENTER;
    NkUiStyle style = chip_style(theme, f->high_contrast, a);
    if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_TOAST, &chip, &style)) {
        /* The accent edge, as tall as the toast. */
        NkUiLayout bar = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, edge),
                                sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
        NkUiStyle accent;
        memset(&accent, 0, sizeof(accent));
        accent.fill_rgba = faded(theme->accent_dark, a);
        accent.corner_radius = NK_UI_RADIUS_CHIP;
        accent.square_corners = NK_UI_CORNER_SQUARE_TR | NK_UI_CORNER_SQUARE_BR;
        if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_TOAST_EDGE, &bar, &accent))
            nk_ui_end_container(ui);
        /* The icon slot: the badge, or the drawn glyph. */
        NkUiLayout slot = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, side),
                                 sizing(NK_UI_SIZE_FIXED, side), 0.0f);
        slot.align_x = NK_UI_ALIGN_CENTER;
        slot.align_y = NK_UI_ALIGN_CENTER;
        NkUiStyle frame;
        memset(&frame, 0, sizeof(frame));
        frame.fill_rgba = faded(theme->surface_raised, a);
        frame.border_rgba = faded(f->host_toast_unlock ? theme->accent_dark : theme->line_strong, a);
        frame.border_width = f->host_toast_unlock ? 2.0f : NK_UI_BORDER_HAIRLINE;
        frame.corner_radius = NK_UI_RADIUS_CONTROL;
        /* The slot sits inside the toast's vertical padding. */
        NkUiLayout pad = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIT, 0.0f),
                                sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
        pad.padding_top = pad.padding_bottom = NK_UI_SPACE_3;
        if (nk_ui_begin_container(ui, nk_ui_child_id(ACE_UI_ID_HOST_TOAST_SLOT, 1u), &pad, NULL)) {
            if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_TOAST_SLOT, &slot, &frame)) {
                if (f->host_toast_badge) {
                    NkUiImageArt art;
                    memset(&art, 0, sizeof(art));
                    art.contain = f->host_toast_badge;
                    art.contain_scale = 1.0f;
                    (void)nk_ui_image_art(ui, ACE_UI_ID_HOST_TOAST_ICON,
                                          sizing(NK_UI_SIZE_FIXED, side - 8.0f),
                                          sizing(NK_UI_SIZE_FIXED, side - 8.0f), &art);
                } else {
                    NkUiShape *shapes = f->host_toast_unlock ? s_toast_trophy : s_toast_mark;
                    const int *ground = f->host_toast_unlock ? s_toast_trophy_ground
                                                             : s_toast_mark_ground;
                    const size_t count = f->host_toast_unlock
                                             ? sizeof(s_toast_trophy) / sizeof(s_toast_trophy[0])
                                             : sizeof(s_toast_mark) / sizeof(s_toast_mark[0]);
                    const uint32_t ink = f->host_toast_unlock ? theme->accent_dark : theme->muted;
                    for (size_t i = 0; i < count; i++)
                        shapes[i].rgba = faded(ground[i] ? theme->surface_raised : ink, a);
                    NkUiShapeArt art;
                    memset(&art, 0, sizeof(art));
                    art.view_w = 48.0f;
                    art.view_h = 48.0f;
                    art.shapes = shapes;
                    art.count = count;
                    (void)nk_ui_shapes(ui, ACE_UI_ID_HOST_TOAST_ICON,
                                       sizing(NK_UI_SIZE_FIXED, side - 6.0f),
                                       sizing(NK_UI_SIZE_FIXED, side - 6.0f), &art);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        NkUiLayout column = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, inner),
                                   sizing(NK_UI_SIZE_FIT, 0.0f), 2.0f);
        column.padding_top = column.padding_bottom = NK_UI_SPACE_3;
        if (nk_ui_begin_container(ui, ACE_UI_ID_HOST_TOAST_WORDS, &column, NULL)) {
            NkUiTextStyle head = nk_ui_type(NK_UI_TYPE_LABEL_S, faded(theme->accent_dark, a));
            NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_TILE_TITLE, faded(theme->paper, a));
            NkUiTextStyle detail = nk_ui_type(NK_UI_TYPE_CAPTION, faded(theme->muted, a));
            head.wrap = false;
            words.wrap = false;
            detail.wrap = false;
            if (f->host_toast_head && f->host_toast_head[0])
                nk_ui_text(ui, ACE_UI_ID_HOST_TOAST_HEAD,
                           one_line(ui, nk_ui_text_clamp(ui, f->host_toast_head, &head, inner, 1)),
                           &head);
            const char *rest = f->host_toast;
            for (int line = 0; line < lines && rest && rest[0]; line++)
                nk_ui_text(ui, ACE_UI_ID_HOST_TOAST_TEXT + (NkUiId)line,
                           words_line(ui, &rest, &words, inner, line + 1 == lines), &words);
            if (f->host_toast_detail && f->host_toast_detail[0])
                nk_ui_text(ui, ACE_UI_ID_HOST_TOAST_DETAIL,
                           one_line(ui, nk_ui_text_clamp(ui, f->host_toast_detail, &detail,
                                                         inner, 1)),
                           &detail);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* ---- the message dialog and the save list (#3389) -------------------------------------------- */

static int dialog_open(const AceUiFrame *f) {
    return f->dialog && f->dialog->status == MSGDIALOG_OVERLAY_OPEN;
}

static int save_list_open(const AceUiFrame *f) {
    return f->save_list && (f->save_list->status == SAVELIST_OVERLAY_OPEN ||
                            f->save_list->status == SAVELIST_OVERLAY_CONFIRM);
}

/* ---- a character no UI font has ---------------------------------------------------------------
 * A dialog's words are the game's and a save's title is the save's, in whatever script it was
 * written. A character the UI fonts cannot draw would be left out, and a question with a
 * character left out counts as not shown (dialog_track). So each one is shown as a box, U+25A1,
 * and named once a run on stderr: the person reads the rest and answers. A font set without the
 * box draws the words as they are, and the present's verdict says what became of them. A
 * character that draws nothing by its nature (zero width, a direction or format mark, a
 * variation selector) is left out instead: a box there would show something the text has not. */
#define ACE_UI_BOX "\xE2\x96\xA1"

static void box_said(uint32_t codepoint) {
    static uint32_t said[32];
    static unsigned count;
    for (unsigned i = 0; i < count; i++)
        if (said[i] == codepoint) return;
    if (count == sizeof(said) / sizeof(said[0])) return;
    said[count++] = codepoint;
    fprintf(stderr, "DIALOG_UI: no UI font has U+%04X; a box is shown in its place\n", (unsigned)codepoint);
}

static int char_draws_nothing(uint32_t cp) {
    return (cp >= 0x200Bu && cp <= 0x200Fu) || (cp >= 0x202Au && cp <= 0x202Eu) ||
           (cp >= 0x2060u && cp <= 0x206Fu) || cp == 0xFEFFu || cp == 0x00ADu ||
           (cp >= 0xFE00u && cp <= 0xFE0Fu) || (cp >= 0xE0100u && cp <= 0xE01EFu);
}

/* `in` into `out` (at most cap bytes with its terminator), a box for each character `font` and
 * its fallbacks cannot draw. Spaces, line ends and malformed bytes pass as they are. */
static void with_boxes(const NkUi *ui, int font, const char *in, char *out, size_t cap) {
    const unsigned char *s = (const unsigned char *)in;
    size_t used = 0;
    int box = -1;                        /* whether the fonts have the box; -1 before it is asked */
    if (!cap) return;
    while (*s) {
        size_t n = *s < 0x80u ? 1u : (*s & 0xE0u) == 0xC0u ? 2u : (*s & 0xF0u) == 0xE0u ? 3u
                 : (*s & 0xF8u) == 0xF0u ? 4u : 1u;
        uint32_t cp = n == 1u ? *s : *s & (0xFFu >> (n + 1u));
        for (size_t k = 1; k < n; k++) {
            if ((s[k] & 0xC0u) != 0x80u) { n = 1u; cp = 0u; break; }
            cp = (cp << 6) | (s[k] & 0x3Fu);
        }
        const char *put = (const char *)s;
        size_t put_n = n;
        if (cp > 0x20u && cp != 0x7Fu && cp != 0xA0u && cp != 0x3000u && !nk_ui_text_covers(ui, font, cp)) {
            if (char_draws_nothing(cp)) {
                s += n;
                continue;
            }
            if (box < 0) box = nk_ui_text_covers(ui, font, 0x25A1u);
            if (box) {
                put = ACE_UI_BOX;
                put_n = sizeof(ACE_UI_BOX) - 1u;
                box_said(cp);
            }
        }
        if (used + put_n >= cap) break;
        memcpy(out + used, put, put_n);
        used += put_n;
        s += n;
    }
    out[used] = '\0';
}

/* The first line of `text`, as a run measured whole, into `run`: the whole words that fit
 * `width`, up to a newline. A word wider than the line (text with no spaces, such as Japanese) is
 * broken between characters instead of being cut, the place found by halving. Returns the text
 * after the line. */
static const char *message_break(const NkUi *ui, const char *text, const NkUiTextStyle *style,
                                 float width, char *run, size_t cap) {
    char para[1024];
    size_t end = 0;
    while (text[end] && text[end] != '\n') end++;
    size_t n = end < sizeof(para) / 3u ? end : sizeof(para) / 3u;   /* no_break may triple a byte */
    while (n < end && n > 0 && ((unsigned char)text[n] & 0xC0u) == 0x80u) n--;
    memcpy(para, text, n);
    para[n] = '\0';
    size_t fit = line_of_words(ui, para, style, width);
    no_break(para, fit, run, cap);
    if (fit && nk_ui_text_width(ui, run, style) > width) {
        uint16_t ends[sizeof(para) / 3u + 1u];   /* the end of each character, in bytes */
        size_t count = 0, i = 0;
        while (i < fit) {
            i++;
            while (i < fit && ((unsigned char)para[i] & 0xC0u) == 0x80u) i++;
            ends[count++] = (uint16_t)i;
        }
        size_t low = 1, high = count;            /* at least one character, whatever its width */
        while (low < high) {
            const size_t mid = (low + high + 1u) / 2u;
            no_break(para, ends[mid - 1u], run, cap);
            if (nk_ui_text_width(ui, run, style) <= width) low = mid;
            else high = mid - 1u;
        }
        fit = ends[low - 1u];
        no_break(para, fit, run, cap);
    }
    const char *after = text + fit;
    while (after[0] == ' ') after++;
    if (after == text + end && after[0] == '\n') after++;
    /* An empty line keeps its height: a no-break space. */
    if (!run[0] && cap > 2u) memcpy(run, "\xC2\xA0", 3u);
    return after;
}

/* How many lines `text` wraps to, counted no further than `limit`. */
static int message_lines(const NkUi *ui, const char *text, const NkUiTextStyle *style, float width,
                         int limit) {
    char run[1024];
    int lines = 0;
    while (text[0] && lines < limit) {
        text = message_break(ui, text, style, width, run, sizeof(run));
        lines++;
    }
    return lines;
}

/* The modal panel both dialogs share: raised, with a strong edge, as wide as the window allows. */
static int dialog_panel_begin(NkUi *ui, const NkUiTheme *theme, NkUiId id, float panel_w,
                              int high_contrast) {
    NkUiLayout panel = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, panel_w),
                              sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_2);
    panel.padding_left = panel.padding_right = NK_UI_SPACE_5;
    panel.padding_top = panel.padding_bottom = NK_UI_SPACE_4;
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    style.fill_rgba = theme->surface_raised;
    style.border_rgba = high_contrast ? theme->paper : theme->line_strong;
    style.border_width = high_contrast ? 2.0f : NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_DIALOG;
    return nk_ui_begin_container(ui, id, &panel, &style);
}

static float dialog_panel_width(float logical_w) {
    float panel_w = logical_w - 2.0f * NK_UI_SPACE_4;
    return panel_w > 560.0f ? 560.0f : panel_w;
}

/* `text` as one run no wider than `width`, measured as it is drawn (its spaces no-break): cut
 * at a character, with an ellipsis, when it is wider. The longest prefix that fits is found by
 * halving, so a row costs a handful of measurements a frame. */
static const char *fit_line(NkUi *ui, const char *text, const NkUiTextStyle *style, float width) {
    static const char ellipsis[] = "\xE2\x80\xA6";
    char run[1024];
    size_t ends[160];                    /* the end of each character, in bytes */
    size_t count = 0, n = 0;
    while (text[n] && count < sizeof(ends) / sizeof(ends[0])) {
        n++;
        while (((unsigned char)text[n] & 0xC0u) == 0x80u) n++;
        ends[count++] = n;
    }
    no_break(text, n, run, sizeof(run) - sizeof(ellipsis));
    if (!text[n] && nk_ui_text_width(ui, run, style) <= width) return nk_ui_frame_text(ui, run);
    size_t low = 0, high = count;        /* characters kept before the ellipsis */
    while (low < high) {
        const size_t mid = (low + high + 1u) / 2u;
        no_break(text, ends[mid - 1u], run, sizeof(run) - sizeof(ellipsis));
        strcat(run, ellipsis);
        if (nk_ui_text_width(ui, run, style) <= width) low = mid;
        else high = mid - 1u;
    }
    no_break(text, low ? ends[low - 1u] : 0u, run, sizeof(run) - sizeof(ellipsis));
    strcat(run, ellipsis);
    return nk_ui_frame_text(ui, run);
}

#define DIALOG_BUTTON_W 120.0f
#define DIALOG_BUTTON_H 36.0f

/* The open message dialog: the title's message, or the save list's overwrite or delete question,
 * with the save it is about as its heading. NULL when neither is up. */
static const char *save_list_title(const SaveListEntry *e);
static const MsgDialogOverlay *dialog_of(const AceUiFrame *f, const char **head) {
    *head = NULL;
    if (dialog_open(f)) return f->dialog;
    if (!save_list_open(f) || f->save_list->status != SAVELIST_OVERLAY_CONFIRM) return NULL;
    *head = save_list_title(&f->save_list->rows[f->save_list->cursor]);
    return &f->save_list->confirm;
}

/* How the message dialog is laid out: all of it is known before anything is drawn, so the
 * buttons always have their room and the chips above know what is left for them. */
typedef struct {
    char text[MSGDIALOG_TEXT_MAX * 3 + 4];
    NkUiTextStyle words;
    float gap;                   /* between the message's lines */
    DialogUiLines lines;         /* none for a question without text */
    int hint;                    /* the controls line has room */
    int whole;                   /* the message shows whole, or can be scrolled to its end */
    uint32_t blank;              /* the shown lines that hold no character, one bit each */
    float height;                /* the panel's */
} DialogPlan;

/* The largest text the whole message fits the window in: the body size, then without the space
 * between its lines, then smaller down to the size of the controls line. A message too long for
 * that scrolls at the smallest size, with a line under it that says more follows. Only the
 * title's own message scrolls (dialog_ui.h). */
static void dialog_plan(const NkUi *ui, const NkUiTheme *theme, const MsgDialogOverlay *d,
                        const char *head, int top, int scrolls, float panel_w, float logical_h,
                        DialogPlan *plan) {
    static const struct { NkUiTypeRole role; float gap; int hint; } sizes[] = {
        { NK_UI_TYPE_BODY, NK_UI_SPACE_2, 1 }, { NK_UI_TYPE_BODY, 0.0f, 1 },
        { NK_UI_TYPE_BODY_S, 0.0f, 1 }, { NK_UI_TYPE_CAPTION, 0.0f, 1 }, { NK_UI_TYPE_CAPTION, 0.0f, 0 },
    };
    const int count = (int)(sizeof(sizes) / sizeof(sizes[0]));
    const float inner = panel_w - 2.0f * NK_UI_SPACE_5;
    const float room = logical_h - 2.0f * NK_UI_SPACE_4;
    /* Yes and No stand side by side in the window. A button outside it leaves no trace in the
     * draw list, so the plan is what says that they had no room. */
    const int wide = !d->yesno || 2.0f * DIALOG_BUTTON_W + NK_UI_SPACE_3 <= panel_w + 2.0f * NK_UI_SPACE_4;
    const float caption_h = nk_ui_type(NK_UI_TYPE_CAPTION, 0u).line_height + NK_UI_SPACE_2;
    /* The panel's padding, the buttons with the space over them, and the heading. */
    float fixed = 2.0f * NK_UI_SPACE_4 + NK_UI_SPACE_2 + DIALOG_BUTTON_H;
    if (head && head[0]) fixed += nk_ui_type(NK_UI_TYPE_LABEL_S, 0u).line_height + NK_UI_SPACE_2;
    memset(plan, 0, sizeof(*plan));
    if (d->error_mode)
        snprintf(plan->text, sizeof(plan->text), NK_UI_STR(RUNTIME_DIALOG_ERROR), (unsigned)d->error_code);
    else {
        char words[sizeof(plan->text)];
        (void)utf8_of(d->text, d->len, words, sizeof(words));
        with_boxes(ui, nk_ui_type(NK_UI_TYPE_BODY, 0u).font, words, plan->text, sizeof(plan->text));
    }
    for (int i = 0; i <= count; i++) {
        const int scroll = i == count;           /* nothing showed it whole */
        const int s = scroll ? count - 2 : i;
        plan->words = nk_ui_type(sizes[s].role, theme->paper);
        plan->words.wrap = false;
        plan->gap = sizes[s].gap;
        plan->hint = sizes[s].hint;
        const float line_h = plan->words.line_height + plan->gap;
        float used = fixed + (plan->hint ? caption_h : 0.0f);
        if (!plan->text[0]) {
            plan->height = used;
            plan->whole = wide && used <= room;
            if (used <= room || i + 1 >= count) return;
            continue;
        }
        used += NK_UI_SPACE_2 - plan->gap;
        if (scroll) used += caption_h;           /* the line that says more follows */
        if (scroll && used + 3.0f * line_h > room) {
            used -= caption_h;
            plan->hint = 0;
        }
        int fits = (int)floorf((room - used) / line_h);
        if (fits > ACE_UI_DIALOG_LINES) fits = ACE_UI_DIALOG_LINES;
        plan->lines.total = message_lines(ui, plan->text, &plan->words, inner,
                                          scroll ? MSGDIALOG_TEXT_MAX : fits + 1);
        if (!scroll && plan->lines.total > fits) continue;
        plan->lines.shown = scroll ? (fits > 0 ? fits : 1) : plan->lines.total;
        plan->whole = wide && (!scroll || (scrolls && fits > 0));
        if (scroll) {
            const int last = plan->lines.total - plan->lines.shown;
            plan->lines.first = top < 0 ? 0 : top > last ? last : top;
        }
        plan->height = used + (float)plan->lines.shown * line_h;
        return;
    }
}

/* The message dialog: an optional heading (the save a question is about), the message as planned
 * above, OK alone or Yes and No with the cursor's highlighted, and the controls. An error dialog
 * shows its code; a question the title gave no text shows its buttons. */
static void dialog_layout(NkUi *ui, const NkUiTheme *theme, const MsgDialogOverlay *d,
                          const char *head, DialogPlan *plan, float panel_w, int high_contrast) {
    const float inner = panel_w - 2.0f * NK_UI_SPACE_5;
    if (!dialog_panel_begin(ui, theme, ACE_UI_ID_DIALOG, panel_w, high_contrast)) return;

    if (head && head[0]) {
        NkUiTextStyle head_style = nk_ui_type(NK_UI_TYPE_LABEL_S, theme->muted);
        char words[SAVELIST_TITLE_MAX * 3];
        head_style.wrap = false;
        with_boxes(ui, head_style.font, head, words, sizeof(words));
        nk_ui_text(ui, ACE_UI_ID_DIALOG_HEAD,
                   one_line(ui, nk_ui_text_clamp(ui, words, &head_style, inner, 1)), &head_style);
    }
    const DialogUiLines *lines = &plan->lines;
    const int scrolls = lines->shown < lines->total;
    NkUiLayout column = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_GROW, 0.0f),
                               sizing(NK_UI_SIZE_FIT, 0.0f), plan->gap);
    if (lines->shown && nk_ui_begin_container(ui, ACE_UI_ID_DIALOG_WORDS, &column, NULL)) {
        const char *rest = plan->text;
        char run[1024];
        for (int line = 0; line < lines->first + lines->shown && rest[0]; line++) {
            rest = message_break(ui, rest, &plan->words, inner, run, sizeof(run));
            if (line < lines->first) continue;
            const char *c = run;
            while (strncmp(c, "\xC2\xA0", 2u) == 0) c += 2;
            if (!c[0]) plan->blank |= 1u << (line - lines->first);
            nk_ui_text(ui, ACE_UI_ID_DIALOG_TEXT + (NkUiId)(line - lines->first),
                       nk_ui_frame_text(ui, run), &plan->words);
        }
        nk_ui_end_container(ui);
    }
    if (scrolls) {
        const int above = lines->first > 0, below = lines->first + lines->shown < lines->total;
        NkUiTextStyle more = nk_ui_type(NK_UI_TYPE_CAPTION, theme->focus);
        more.wrap = false;
        nk_ui_text(ui, ACE_UI_ID_DIALOG_MORE,
                   one_line(ui, above && below ? NK_UI_STR(RUNTIME_DIALOG_MORE_BOTH)
                                : below        ? NK_UI_STR(RUNTIME_DIALOG_MORE_BELOW)
                                               : NK_UI_STR(RUNTIME_DIALOG_MORE_ABOVE)), &more);
    }

    NkUiLayout buttons = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_3);
    buttons.align_x = NK_UI_ALIGN_CENTER;
    buttons.padding_top = NK_UI_SPACE_2;
    if (nk_ui_begin_container(ui, ACE_UI_ID_DIALOG_BUTTONS, &buttons, NULL)) {
        static const char *const yes_no[] = { NK_UI_STR(RUNTIME_DIALOG_YES), NK_UI_STR(RUNTIME_DIALOG_NO) };
        const int count = d->yesno ? 2 : 1;
        for (int i = 0; i < count; i++) {
            NkUiLayout cap = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, DIALOG_BUTTON_W),
                                    sizing(NK_UI_SIZE_FIXED, DIALOG_BUTTON_H), 0.0f);
            cap.align_x = NK_UI_ALIGN_CENTER;
            cap.align_y = NK_UI_ALIGN_CENTER;
            NkUiStyle cap_style;
            memset(&cap_style, 0, sizeof(cap_style));
            cap_style.corner_radius = NK_UI_RADIUS_CONTROL;
            uint32_t label_rgba = theme->paper;
            if (d->cursor == i) {
                /* The cursor: the accent fill with dark text, and an edge, never colour alone. */
                cap_style.fill_rgba = theme->accent_dark;
                cap_style.border_rgba = high_contrast ? theme->paper : theme->focus;
                cap_style.border_width = 2.0f;
                label_rgba = theme->ink;
            } else {
                cap_style.fill_rgba = theme->surface_high;
                cap_style.border_rgba = theme->line_strong;
                cap_style.border_width = NK_UI_BORDER_HAIRLINE;
            }
            if (!nk_ui_begin_container(ui, ACE_UI_ID_DIALOG_BUTTON + (NkUiId)(2 * i), &cap, &cap_style))
                continue;
            NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL, label_rgba);
            label.wrap = false;
            nk_ui_text(ui, ACE_UI_ID_DIALOG_BUTTON + (NkUiId)(2 * i + 1),
                       d->yesno ? yes_no[i] : NK_UI_STR(RUNTIME_DIALOG_OK),
                       &label);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    NkUiTextStyle hint = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    hint.wrap = false;
    char controls[128];
    snprintf(controls, sizeof(controls), "%s%s", scrolls ? NK_UI_STR(RUNTIME_DIALOG_HINT_SCROLL) : "",
             d->yesno ? NK_UI_STR(RUNTIME_DIALOG_HINT_CHOOSE) : NK_UI_STR(RUNTIME_DIALOG_HINT));
    if (plan->hint)
        nk_ui_text(ui, ACE_UI_ID_DIALOG_HINT,
                   fit_line(ui, controls, &hint, inner), &hint);
    nk_ui_end_container(ui);
}

/* The row's words (savelist_entry_words), with this UI's for a row with no save and for a save
 * with no name. */
static const char *save_list_title(const SaveListEntry *e) {
    return savelist_entry_words(e, NK_UI_STR(RUNTIME_SAVES_EMPTY), NK_UI_STR(RUNTIME_SAVES_SAVE));
}

#define SAVE_LIST_ROW_H 34.0f

/* The save list's panel with `rows` rows: its padding, heading, count, rows and controls line. */
static float save_list_height(int rows) {
    return 2.0f * NK_UI_SPACE_4 + nk_ui_type(NK_UI_TYPE_HEADING, 0u).line_height + NK_UI_SPACE_2 +
           2.0f * nk_ui_type(NK_UI_TYPE_CAPTION, 0u).line_height + NK_UI_SPACE_2 +
           (float)rows * (SAVE_LIST_ROW_H + NK_UI_SPACE_2);
}

/* The save list: what choosing a row does, where the cursor is among the rows, the rows around
 * the cursor (`rows` at most, what the window has room for; the window follows the cursor) and the controls. */
static void save_list_layout(NkUi *ui, const NkUiTheme *theme, const SaveListOverlay *l,
                             int rows, float logical_w, int high_contrast) {
    static const char *const heads[] = { NK_UI_STR(RUNTIME_SAVES_LOAD), NK_UI_STR(RUNTIME_SAVES_SAVE),
                                         NK_UI_STR(RUNTIME_SAVES_DELETE) };
    const float panel_w = dialog_panel_width(logical_w);
    const float inner = panel_w - 2.0f * NK_UI_SPACE_5;
    if (!dialog_panel_begin(ui, theme, ACE_UI_ID_SAVE_LIST, panel_w, high_contrast)) return;

    NkUiTextStyle head = nk_ui_type(NK_UI_TYPE_HEADING, theme->paper);
    head.wrap = false;
    nk_ui_text(ui, ACE_UI_ID_SAVE_LIST_HEAD,
               one_line(ui, heads[l->mode <= SAVELIST_MODE_DELETE ? l->mode : SAVELIST_MODE_LOAD]), &head);
    char count[32];
    snprintf(count, sizeof(count), NK_UI_STR(RUNTIME_SAVES_POSITION), l->cursor + 1, l->count);
    NkUiTextStyle count_style = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    count_style.wrap = false;
    nk_ui_text(ui, ACE_UI_ID_SAVE_LIST_COUNT, one_line(ui, count), &count_style);

    const int first = savelist_first_row_of(l, rows);   /* or where a finger scrolled to */
    for (int shown = 0; shown < rows && first + shown < l->count; shown++) {
        const SaveListEntry *e = &l->rows[first + shown];
        const int at_cursor = first + shown == l->cursor;
        NkUiLayout row = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                sizing(NK_UI_SIZE_FIXED, SAVE_LIST_ROW_H), 0.0f);
        row.padding_left = row.padding_right = NK_UI_SPACE_3;
        row.align_y = NK_UI_ALIGN_CENTER;
        NkUiStyle row_style;
        memset(&row_style, 0, sizeof(row_style));
        row_style.corner_radius = NK_UI_RADIUS_CONTROL;
        uint32_t title_rgba = e->exists ? theme->paper : theme->muted;
        uint32_t when_rgba = theme->muted;
        if (at_cursor) {
            row_style.fill_rgba = theme->accent_dark;
            row_style.border_rgba = high_contrast ? theme->paper : theme->focus;
            row_style.border_width = 2.0f;
            title_rgba = when_rgba = theme->ink;
        } else {
            row_style.fill_rgba = theme->surface_high;
            row_style.border_rgba = theme->line_strong;
            row_style.border_width = NK_UI_BORDER_HAIRLINE;
        }
        const NkUiId id = ACE_UI_ID_SAVE_LIST_ROWS + (NkUiId)(4 * shown);
        if (!nk_ui_begin_container(ui, id, &row, &row_style)) continue;
        NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_BODY, title_rgba);
        NkUiTextStyle when = nk_ui_type(NK_UI_TYPE_DATA, when_rgba);
        title.wrap = false;
        when.wrap = false;
        /* The date keeps its width at the row's end; the title takes the rest and is cut with
         * an ellipsis when it is longer. Both are measured as the runs that are drawn. */
        const char *when_run = e->when[0] ? one_line(ui, e->when) : "";
        const float when_w = when_run[0] ? nk_ui_text_width(ui, when_run, &when) + NK_UI_SPACE_3 : 0.0f;
        const float title_w = inner - 2.0f * NK_UI_SPACE_3 - when_w - 2.0f;
        NkUiLayout title_box = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                      sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
        if (nk_ui_begin_container(ui, id + 3u, &title_box, NULL)) {
            char words[SAVELIST_TITLE_MAX * 3];
            with_boxes(ui, title.font, save_list_title(e), words, sizeof(words));
            nk_ui_text(ui, id + 1u, fit_line(ui, words, &title, title_w), &title);
            nk_ui_end_container(ui);
        }
        if (when_run[0]) nk_ui_text(ui, id + 2u, when_run, &when);
        nk_ui_end_container(ui);
    }
    NkUiTextStyle hint = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    hint.wrap = false;
    nk_ui_text(ui, ACE_UI_ID_SAVE_LIST_HINT,
               one_line(ui, nk_ui_text_clamp(ui, NK_UI_STR(RUNTIME_SAVES_HINT),
                                             &hint, inner, 1)),
               &hint);
    nk_ui_end_container(ui);
}

void ace_ui_viewport(const AceUiFrame *f, NkUiViewport *vp) {
    memset(vp, 0, sizeof(*vp));
    if (!f) return;
    vp->pixel_w = f->pixel_w;
    vp->pixel_h = f->pixel_h;
    vp->display_scale = f->display_scale > 0.0f ? f->display_scale : 1.0f;
    vp->text_size_pct = 100;
    vp->min_logical_w = ACE_UI_MIN_LOGICAL_W;
    vp->min_logical_h = ACE_UI_MIN_LOGICAL_H;
}

#ifdef SR_GUI_DIALOG_RENDER_SELFTEST
/* Omit only the confirmation panel, while the real renderer still draws the scrim. */
static int s_test_scrim_only;
void ace_ui_test_scrim_only(int enabled) { s_test_scrim_only = enabled; }
#endif

/* ---- the on-screen touch pad (#4211) ------------------------------------------------------ */

/* The pad's colours, 0xRRGGBBAA: a zone's ground, translucent so the game shows through it, and
 * brighter while a finger holds it; the symbols and words over it; and the face buttons'
 * symbols in the PSP's own colours. */
#define TOUCH_PAD_GROUND 0xFFFFFF2Eu
#define TOUCH_PAD_GROUND_HELD 0xFFFFFF6Bu
#define TOUCH_PAD_INK 0xFFFFFFB8u
#define TOUCH_PAD_INK_HELD 0xFFFFFFF2u
#define TOUCH_PAD_TRIANGLE 0x4CD9A6D9u
#define TOUCH_PAD_CIRCLE 0xF2667FD9u
#define TOUCH_PAD_CROSS 0x80A6F2D9u
#define TOUCH_PAD_SQUARE 0xE699D1D9u
/* Segments of a drawn ring. */
#define TOUCH_PAD_RING_SEGMENTS 20
/* How much larger than first drawn the face buttons' symbols and the D-pad's arrows are, each
 * about its own middle (the owner's look review, #4211): a little larger, stroke and all. */
#define TOUCH_PAD_SYMBOL_SCALE 1.15f

typedef struct {
    NkUiShape *out;
    size_t n, max;
} TouchPadShapes;

static void pad_add(TouchPadShapes *s, const NkUiShape *shape) {
    if (s->n < s->max) s->out[s->n] = *shape;
    s->n++;
}

static void pad_disc(TouchPadShapes *s, uint32_t rgba, float cx, float cy, float r) {
    NkUiShape shape;
    memset(&shape, 0, sizeof(shape));
    shape.kind = NK_UI_SHAPE_CIRCLE;
    shape.rgba = rgba;
    shape.v[0] = cx;
    shape.v[1] = cy;
    shape.v[2] = r;
    pad_add(s, &shape);
}

static void pad_rect(TouchPadShapes *s, uint32_t rgba, float x, float y, float w, float h) {
    NkUiShape shape;
    memset(&shape, 0, sizeof(shape));
    shape.kind = NK_UI_SHAPE_RECT;
    shape.rgba = rgba;
    shape.v[0] = x;
    shape.v[1] = y;
    shape.v[2] = w;
    shape.v[3] = h;
    pad_add(s, &shape);
}

static void pad_poly(TouchPadShapes *s, uint32_t rgba, const float *xy, unsigned count) {
    NkUiShape shape;
    memset(&shape, 0, sizeof(shape));
    shape.kind = NK_UI_SHAPE_POLY;
    shape.rgba = rgba;
    shape.count = count;
    memcpy(shape.v, xy, sizeof(float) * 2u * count);
    pad_add(s, &shape);
}

/* A stroke `t` wide from (x0, y0) to (x1, y1), as one convex quad. */
static void pad_bar(TouchPadShapes *s, uint32_t rgba, float x0, float y0, float x1, float y1,
                    float t) {
    const float dx = x1 - x0, dy = y1 - y0;
    const float len = sqrtf(dx * dx + dy * dy);
    if (len <= 0.0f) return;
    const float nx = -dy / len * t * 0.5f, ny = dx / len * t * 0.5f;
    const float xy[8] = {x0 + nx, y0 + ny, x1 + nx, y1 + ny, x1 - nx, y1 - ny, x0 - nx, y0 - ny};
    pad_poly(s, rgba, xy, 4u);
}

/* A ring of radius r (to the middle of its stroke) and stroke t, from quads. */
static void pad_ring(TouchPadShapes *s, uint32_t rgba, float cx, float cy, float r, float t) {
    const float step = 6.28318531f / (float)TOUCH_PAD_RING_SEGMENTS;
    const float outer = r + t * 0.5f, inner = r - t * 0.5f;
    for (int i = 0; i < TOUCH_PAD_RING_SEGMENTS; i++) {
        const float a0 = step * (float)i, a1 = step * (float)(i + 1);
        const float xy[8] = {cx + outer * cosf(a0), cy + outer * sinf(a0),
                             cx + outer * cosf(a1), cy + outer * sinf(a1),
                             cx + inner * cosf(a1), cy + inner * sinf(a1),
                             cx + inner * cosf(a0), cy + inner * sinf(a0)};
        pad_poly(s, rgba, xy, 4u);
    }
}

/* One of the D-pad's arrows, pointing (ux, uy) away from its middle: TOUCH_PAD_SYMBOL_SCALE
 * times its first size about its own middle, which stays where it was. */
static void pad_arrow(TouchPadShapes *s, uint32_t rgba, const NkTouchZone *z, float ux, float uy) {
    const float k = TOUCH_PAD_SYMBOL_SCALE;
    const float mid = (0.84f + 2.0f * 0.52f) / 3.0f * z->r;
    const float tip = mid + k * (0.84f * z->r - mid), base = mid + k * (0.52f * z->r - mid);
    const float half = k * 0.2f * z->r;
    const float xy[6] = {z->cx + ux * tip, z->cy + uy * tip,
                         z->cx + ux * base - uy * half, z->cy + uy * base + ux * half,
                         z->cx + ux * base + uy * half, z->cy + uy * base - ux * half};
    pad_poly(s, rgba, xy, 3u);
}

/* One stick byte as a deflection from -1 to 1 (128 is the middle). */
static float pad_stick_axis(uint8_t v) {
    return v >= 128 ? (float)(v - 128) / 127.0f : (float)((int)v - 128) / 128.0f;
}

size_t ace_ui_touch_pad_shapes(const NkTouchPadView *view, NkUiShape *out, size_t max) {
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    TouchPadShapes s;
    if (!view || !out) return 0;
    s.out = out;
    s.n = 0;
    s.max = max;
    nk_touch_zones(&view->area, z);
    const int stick_held = view->lx != 128 || view->ly != 128;
    /* Every zone's ground first, in zone order: exactly what fingers press. */
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
        const NkTouchZone *q = &z[i];
        const int held = i == NK_TOUCH_ZONE_STICK ? stick_held : (view->pressed & q->buttons) != 0u;
        const uint32_t ground = held ? TOUCH_PAD_GROUND_HELD : TOUCH_PAD_GROUND;
        if (q->round) pad_disc(&s, ground, q->cx, q->cy, q->r);
        else pad_rect(&s, ground, q->x, q->y, q->w, q->h);
    }
    /* The face buttons' symbols, each TOUCH_PAD_SYMBOL_SCALE times its first size about its
     * zone's middle. */
    const float k = TOUCH_PAD_SYMBOL_SCALE;
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_TRIANGLE];
        const float t = k * 0.11f * q->r;
        const uint32_t ink = (view->pressed & q->buttons) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_TRIANGLE;
        const float ax = q->cx, ay = q->cy - k * 0.5f * q->r;
        const float bx = q->cx - k * 0.46f * q->r, by = q->cy + k * 0.3f * q->r;
        const float cx = q->cx + k * 0.46f * q->r, cy = q->cy + k * 0.3f * q->r;
        pad_bar(&s, ink, ax, ay, bx, by, t);
        pad_bar(&s, ink, bx, by, cx, cy, t);
        pad_bar(&s, ink, cx, cy, ax, ay, t);
    }
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_CIRCLE];
        const uint32_t ink = (view->pressed & q->buttons) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_CIRCLE;
        pad_ring(&s, ink, q->cx, q->cy, k * 0.42f * q->r, k * 0.11f * q->r);
    }
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_CROSS];
        const uint32_t ink = (view->pressed & q->buttons) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_CROSS;
        const float e = k * 0.36f * q->r, t = k * 0.11f * q->r;
        pad_bar(&s, ink, q->cx - e, q->cy - e, q->cx + e, q->cy + e, t);
        pad_bar(&s, ink, q->cx - e, q->cy + e, q->cx + e, q->cy - e, t);
    }
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_SQUARE];
        const uint32_t ink = (view->pressed & q->buttons) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_SQUARE;
        const float e = k * 0.36f * q->r, t = k * 0.11f * q->r;
        pad_rect(&s, ink, q->cx - e, q->cy - e, 2.0f * e, t);
        pad_rect(&s, ink, q->cx - e, q->cy + e - t, 2.0f * e, t);
        pad_rect(&s, ink, q->cx - e, q->cy - e + t, t, 2.0f * e - 2.0f * t);
        pad_rect(&s, ink, q->cx + e - t, q->cy - e + t, t, 2.0f * e - 2.0f * t);
    }
    /* The D-pad's arrows, each brighter while its direction is held. */
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_DPAD];
        const uint32_t p = view->pressed;
        pad_arrow(&s, (p & NK_PSP_BTN_UP_BIT) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_INK, q, 0.0f, -1.0f);
        pad_arrow(&s, (p & NK_PSP_BTN_DOWN_BIT) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_INK, q, 0.0f, 1.0f);
        pad_arrow(&s, (p & NK_PSP_BTN_LEFT_BIT) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_INK, q, -1.0f, 0.0f);
        pad_arrow(&s, (p & NK_PSP_BTN_RIGHT_BIT) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_INK, q, 1.0f, 0.0f);
    }
    /* Pause opens the host menu on touch-down, so it has no held state. */
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_PAUSE];
        const float bar = 0.25f * q->r;
        pad_rect(&s, TOUCH_PAD_INK, q->cx - 1.5f * bar, q->cy - 2 * bar, bar, 4 * bar);
        pad_rect(&s, TOUCH_PAD_INK, q->cx + 0.5f * bar, q->cy - 2 * bar, bar, 4 * bar);
    }
    /* The stick's knob, moved as far as the stick is: a full deflection puts its edge on the
     * zone's rim. */
    {
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_STICK];
        const float knob = 0.45f * q->r, reach = q->r - knob;
        pad_disc(&s, stick_held ? TOUCH_PAD_INK : TOUCH_PAD_GROUND_HELD,
                 q->cx + pad_stick_axis(view->lx) * reach, q->cy + pad_stick_axis(view->ly) * reach,
                 knob);
    }
    return s.n < s.max ? s.n : s.max;
}

/* The words on L, R, Select and Start, each centred in its zone: a layer over the whole window
 * whose padding puts a box of the zone's size where the zone is. They are the overlay's label
 * type (NK_UI_TYPE_LABEL) at size_px logical px, its tracking scaled with it (the owner's look
 * reviews, #4211); every case the selftest draws, the smallest included, keeps them inside
 * their zones with room to spare. */
static void touch_pad_label(NkUi *ui, const NkTouchZone *q, int zone, const char *words,
                            uint32_t rgba, int size_px, float logical_w, float logical_h,
                            float density) {
    NkUiLayout layer = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, logical_w),
                              sizing(NK_UI_SIZE_FIXED, logical_h), 0.0f);
    layer.padding_left = q->x / density;
    layer.padding_top = q->y / density;
    NkUiLayout box = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIXED, q->w / density),
                            sizing(NK_UI_SIZE_FIXED, q->h / density), 0.0f);
    box.align_x = NK_UI_ALIGN_CENTER;
    box.align_y = NK_UI_ALIGN_CENTER;
    const NkUiId id = ACE_UI_ID_TOUCH_PAD_LABEL + (NkUiId)(4 * zone);
    if (!nk_ui_begin_overlay(ui, id, &layer, NULL, 4)) return;
    if (nk_ui_begin_container(ui, id + 1u, &box, NULL)) {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL, rgba);
        const float grow = (float)size_px / (float)text.size_px;
        text.size_px = size_px;
        text.letter_spacing *= grow;
        text.wrap = false;
        nk_ui_text(ui, id + 2u, words, &text);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* The pad over the whole window: its shapes in one layer whose view box is the image, so a
 * shape's pixel is the image's, then the words on the zones that have them. */
static void touch_pad_layout(NkUi *ui, const AceUiFrame *f, const NkUiScale *scale) {
    static NkUiShape shapes[ACE_UI_TOUCH_PAD_SHAPES];
    const NkTouchPadView *view = f->touch_pad;
    const size_t count = ace_ui_touch_pad_shapes(view, shapes, ACE_UI_TOUCH_PAD_SHAPES);
    if (count == 0u || scale->logical_w <= 0.0f || f->pixel_w <= 0 || f->pixel_h <= 0) return;
    const float density = (float)f->pixel_w / scale->logical_w;
    NkUiLayout layer = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, scale->logical_w),
                              sizing(NK_UI_SIZE_FIXED, scale->logical_h), 0.0f);
    NkUiShapeArt art;
    memset(&art, 0, sizeof(art));
    art.view_w = (float)f->pixel_w;
    art.view_h = (float)f->pixel_h;
    art.shapes = shapes;
    art.count = count;
    if (nk_ui_begin_overlay(ui, ACE_UI_ID_TOUCH_PAD, &layer, NULL, 3)) {
        (void)nk_ui_shapes(ui, ACE_UI_ID_TOUCH_PAD_ART, sizing(NK_UI_SIZE_FIXED, scale->logical_w),
                           sizing(NK_UI_SIZE_FIXED, scale->logical_h), &art);
        nk_ui_end_container(ui);
    }
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    nk_touch_zones(&view->area, z);
    static const struct {
        int zone;
        const char *words;
    } labels[] = {
        {NK_TOUCH_ZONE_L, NK_UI_STR(RUNTIME_TOUCH_L)},
        {NK_TOUCH_ZONE_R, NK_UI_STR(RUNTIME_TOUCH_R)},
        {NK_TOUCH_ZONE_SELECT, NK_UI_STR(RUNTIME_TOUCH_SELECT)},
        {NK_TOUCH_ZONE_START, NK_UI_STR(RUNTIME_TOUCH_START)},
    };
    for (size_t i = 0; i < sizeof(labels) / sizeof(labels[0]); i++) {
        const NkTouchZone *q = &z[labels[i].zone];
        const uint32_t ink = (view->pressed & q->buttons) ? TOUCH_PAD_INK_HELD : TOUCH_PAD_INK;
        /* L and R, single letters in a large button, are sized from it; Select and Start keep
         * the label size. */
        int size_px = ACE_UI_TOUCH_PAD_LABEL_PX;
        if (labels[i].zone == NK_TOUCH_ZONE_L || labels[i].zone == NK_TOUCH_ZONE_R) {
            const int shoulder_px = (int)(ACE_UI_TOUCH_PAD_SHOULDER_TYPE * q->h / density + 0.5f);
            if (shoulder_px > size_px) size_px = shoulder_px;
        }
        touch_pad_label(ui, q, labels[i].zone, labels[i].words, ink, size_px, scale->logical_w,
                        scale->logical_h, density);
    }
}

/* The most room the toast takes: its icon slot, or its eyebrow, `lines` title lines and detail. */
static float host_toast_height(int lines) {
    const float words = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u).line_height + 2.0f +
                        (float)lines *
                            (nk_ui_type(NK_UI_TYPE_TILE_TITLE, 0u).line_height + 2.0f) +
                        nk_ui_type(NK_UI_TYPE_CAPTION, 0u).line_height;
    return 2.0f * NK_UI_SPACE_3 + (words > ACE_UI_HOST_TOAST_ICON ? words : ACE_UI_HOST_TOAST_ICON);
}

/* The launch notice's room, its list wrapped to `width` as it is drawn. */
static float notice_height(NkUi *ui, const AceUiFrame *f, float width) {
    const NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_CAPTION, 0u);
    const char *rest = f->notice;
    float height = 2.0f * NK_UI_SPACE_2 + nk_ui_type(NK_UI_TYPE_LABEL_S, 0u).line_height;
    for (int line = 0; line < ACE_UI_NOTICE_LINES && rest[0]; line++) {
        (void)nk_ui_list_line(ui, &rest, &words, width, line + 1 == ACE_UI_NOTICE_LINES);
        height += words.line_height + 2.0f;
    }
    return height;
}

/* Lays the frame out. `plan` is the message dialog's (dialog_plan); it is left alone when none
 * is up. */
static void ace_ui_layout_frame(NkUi *ui, const AceUiFrame *f, DialogPlan *plan) {
    if (!ui || !f) return;
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiViewport vp;
    ace_ui_viewport(f, &vp);
    NkUiScale scale = nk_ui_scale_for_viewport(&vp);
    NkUiLayout root = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIXED, scale.logical_w),
                             sizing(NK_UI_SIZE_FIXED, scale.logical_h), 0.0f);
    /* The 16 px safe area, as the overlay keeps it. */
    root.padding_left = root.padding_right = root.padding_top = root.padding_bottom = NK_UI_SPACE_4;
    root.align_x = NK_UI_ALIGN_CENTER;
    /* A system dialog is modal: the frame under it is dimmed, as the pause overlay dims it. */
    const int modal = dialog_open(f) || save_list_open(f);
    NkUiStyle scrim;
    memset(&scrim, 0, sizeof(scrim));
    scrim.fill_rgba = theme->scrim;
    if (!nk_ui_begin_container(ui, ACE_UI_ID_ROOT, &root, modal ? &scrim : NULL)) return;
    /* The touch pad floats over the whole window, so it moves nothing else. */
    if (f->touch_pad) touch_pad_layout(ui, f, &scale);

    int show_readout = f->readout && f->readout[0];
    int show_logic = f->logic_notice && f->logic_notice[0];
    int show_cheats = f->cheats_marker && f->cheats_marker[0];
    int show_notice = f->notice && f->notice[0] && f->notice_alpha > 0.0f;
    int show_toast = f->host_toast && f->host_toast[0] && f->host_toast_alpha > 0.0f;
    const int keyboard_open = f->keyboard && f->keyboard->status == OSK_OVERLAY_OPEN;
    const char *dialog_head = NULL;
    const MsgDialogOverlay *dialog = dialog_of(f, &dialog_head);
    const int toast_lines = keyboard_open || save_list_open(f) ? ACE_UI_HOST_TOAST_LINES_SHORT
                                                               : ACE_UI_HOST_TOAST_LINES;
    int list_rows = 0;
    if (modal) {
        /* The question and its buttons, and the save list, come first (#5931): a chip shows only
         * in the room the panel leaves over it, the cheats marker before the warning and the
         * readout. A list keeps ACE_UI_SAVE_LIST_ROWS_MIN rows from the chips, then fills the
         * room they leave: it scrolls, and a chip does not. */
        const float whole = scale.logical_h - 2.0f * NK_UI_SPACE_4;
        float room;
        if (dialog) {
            dialog_plan(ui, theme, dialog, dialog_head, f->dialog_top, dialog_open(f),
                        dialog_panel_width(scale.logical_w), scale.logical_h, plan);
            room = whole - plan->height;
        } else {
            const int least = f->save_list->count < ACE_UI_SAVE_LIST_ROWS_MIN ? f->save_list->count
                                                                             : ACE_UI_SAVE_LIST_ROWS_MIN;
            room = whole - save_list_height(least);
        }
        const float chip_h = nk_ui_type(NK_UI_TYPE_DATA, 0u).line_height + 2.0f * (NK_UI_SPACE_1 + 2.0f);
        float left_h = 0.0f;
        int *const left_chips[] = { &show_cheats, &show_logic, &show_readout };
        for (size_t i = 0; i < sizeof(left_chips) / sizeof(left_chips[0]); i++) {
            if (!*left_chips[i]) continue;
            const float with = left_h + (left_h > 0.0f ? NK_UI_SPACE_2 : 0.0f) + chip_h;
            if (with <= room) left_h = with;
            else *left_chips[i] = 0;
        }
        float right_h = 0.0f;
        if (show_toast) {
            right_h = host_toast_height(toast_lines);
            if (right_h > room) show_toast = 0;
        }
        if (show_notice && !show_toast) {
            right_h = notice_height(ui, f, (scale.logical_w - 2.0f * NK_UI_SPACE_4) * 0.5f);
            if (right_h > room) show_notice = 0;
        }
        if (!show_toast && !show_notice) right_h = 0.0f;
        if (!dialog) {
            const float left = whole - (left_h > right_h ? left_h : right_h) - save_list_height(0);
            list_rows = (int)floorf(left / (SAVE_LIST_ROW_H + NK_UI_SPACE_2));
            if (list_rows > ACE_UI_SAVE_LIST_ROWS) list_rows = ACE_UI_SAVE_LIST_ROWS;
            if (list_rows < 1) list_rows = 1;
        }
    }
    NkUiLayout top = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                            sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_3);
    top.align_y = NK_UI_ALIGN_START;
    if ((show_readout || show_logic || show_cheats || show_notice || show_toast) &&
        nk_ui_begin_container(ui, ACE_UI_ID_TOP, &top, NULL)) {
        float room = scale.logical_w - 2.0f * NK_UI_SPACE_4;
        /* The top left is one column: the readout, then the slowed-logic warning under it, so
         * the two never share the corner (the presenter used to copy its own warning box there,
         * where the readout's chip, drawn after it, hid it), then the cheats marker. */
        NkUiLayout left = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIT, 0.0f),
                                 sizing(NK_UI_SIZE_FIT, 0.0f), NK_UI_SPACE_2);
        left.align_x = NK_UI_ALIGN_START;
        if ((show_readout || show_logic || show_cheats) &&
            nk_ui_begin_container(ui, ACE_UI_ID_TOP_LEFT, &left, NULL)) {
            NkUiLayout chip = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_FIT, 0.0f),
                                     sizing(NK_UI_SIZE_FIT, 0.0f), 0.0f);
            chip.padding_left = chip.padding_right = NK_UI_SPACE_2 + 2.0f;
            chip.padding_top = chip.padding_bottom = NK_UI_SPACE_1 + 2.0f;
            NkUiStyle style = chip_style(theme, f->high_contrast, 1.0f);
            if (show_readout && nk_ui_begin_container(ui, ACE_UI_ID_READOUT, &chip, &style)) {
                NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA,
                                                f->readout_warning ? theme->warning : theme->paper);
                text.wrap = false;
                nk_ui_text(ui, ACE_UI_ID_READOUT_TEXT,
                           one_line(ui, nk_ui_text_clamp(ui, f->readout, &text, room * 0.5f, 1)),
                           &text);
                nk_ui_end_container(ui);
            }
            if (show_logic && nk_ui_begin_container(ui, ACE_UI_ID_LOGIC, &chip, &style)) {
                NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA, theme->error);
                text.wrap = false;
                nk_ui_text(ui, ACE_UI_ID_LOGIC_TEXT,
                           one_line(ui, nk_ui_text_clamp(ui, f->logic_notice, &text, room * 0.5f, 1)),
                           &text);
                nk_ui_end_container(ui);
            }
            if (show_cheats && nk_ui_begin_container(ui, ACE_UI_ID_CHEATS, &chip, &style)) {
                NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                text.wrap = false;
                nk_ui_text(ui, ACE_UI_ID_CHEATS_TEXT,
                           one_line(ui, nk_ui_text_clamp(ui, f->cheats_marker, &text, room * 0.5f, 1)),
                           &text);
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        NkUiLayout spacer = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                   sizing(NK_UI_SIZE_FIXED, 1.0f), 0.0f);
        if (nk_ui_begin_container(ui, ACE_UI_ID_SPACER, &spacer, NULL)) nk_ui_end_container(ui);
        if (show_toast) {
            host_toast_layout(ui, theme, f, scale.logical_w, toast_lines);
        } else if (show_notice) {
            NkUiLayout chip = layout(NK_UI_LAYOUT_COLUMN, sizing(NK_UI_SIZE_FIT, 0.0f),
                                     sizing(NK_UI_SIZE_FIT, 0.0f), 2.0f);
            chip.padding_left = chip.padding_right = NK_UI_SPACE_3;
            chip.padding_top = chip.padding_bottom = NK_UI_SPACE_2;
            NkUiStyle style = chip_style(theme, f->high_contrast, f->notice_alpha);
            if (nk_ui_begin_container(ui, ACE_UI_ID_NOTICE, &chip, &style)) {
                NkUiTextStyle head = nk_ui_type(NK_UI_TYPE_LABEL_S,
                                                faded(theme->accent_dark, f->notice_alpha));
                NkUiTextStyle words = nk_ui_type(NK_UI_TYPE_CAPTION,
                                                 faded(theme->paper, f->notice_alpha));
                head.wrap = false;
                words.wrap = false;
                nk_ui_text(ui, ACE_UI_ID_NOTICE_HEAD,
                           one_line(ui, f->notice_head ? f->notice_head : NK_UI_STR(RUNTIME_TIER_ENHANCED)), &head);
                /* The words are a list: it wraps between its items onto as many lines as it
                 * needs, and past the lines the chip may take it counts the rest ("and N more")
                 * instead of cutting them. The keyboard leaves the chips one line's room. */
                const int lines = keyboard_open ? 1 : ACE_UI_NOTICE_LINES;
                const char *rest = f->notice;
                for (int line = 0; line < lines && rest[0]; line++)
                    nk_ui_text(ui, ACE_UI_ID_NOTICE_TEXT + (NkUiId)line,
                               nk_ui_list_line(ui, &rest, &words, room * 0.5f, line + 1 == lines),
                               &words);
                nk_ui_end_container(ui);
            }
        }
        nk_ui_end_container(ui);
    }
    if (modal) {
        /* The panel sits in the middle of the room under the chips; the render notice steps
         * aside, as it does for the keyboard. The utility slot runs one dialog at a time. */
        NkUiLayout fill = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                 sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
        if (nk_ui_begin_container(ui, ACE_UI_ID_DIALOG_FILL_TOP, &fill, NULL)) nk_ui_end_container(ui);
        if (dialog) {
#ifdef SR_GUI_DIALOG_RENDER_SELFTEST
            if (!s_test_scrim_only || dialog_open(f))
#endif
            dialog_layout(ui, theme, dialog, dialog_head, plan, dialog_panel_width(scale.logical_w),
                          f->high_contrast);
        } else {
            save_list_layout(ui, theme, f->save_list, list_rows, scale.logical_w, f->high_contrast);
        }
        if (nk_ui_begin_container(ui, ACE_UI_ID_DIALOG_FILL_BOTTOM, &fill, NULL)) nk_ui_end_container(ui);
    } else if (keyboard_open) {
        NkUiLayout fill = layout(NK_UI_LAYOUT_ROW, sizing(NK_UI_SIZE_GROW, 0.0f),
                                 sizing(NK_UI_SIZE_GROW, 0.0f), 0.0f);
        if (nk_ui_begin_container(ui, ACE_UI_ID_FILL, &fill, NULL)) nk_ui_end_container(ui);
        keyboard_layout(ui, theme, f->keyboard, scale.logical_w, scale.logical_h, f->high_contrast);
    } else if (f->host_notice && f->host_notice[0]) {
        host_notice_layout(ui, theme, f, scale.logical_w);
    }
    nk_ui_end_container(ui);
}

void ace_ui_layout(NkUi *ui, const AceUiFrame *f) {
    DialogPlan plan;
    ace_ui_layout_frame(ui, f, &plan);
}

int ace_ui_frame_wants(const AceUiFrame *f) {
    if (!f || f->pixel_w <= 0 || f->pixel_h <= 0) return 0;
    return (f->readout && f->readout[0]) ||
           (f->logic_notice && f->logic_notice[0]) ||
           (f->cheats_marker && f->cheats_marker[0]) ||
           (f->notice && f->notice[0] && f->notice_alpha > 0.0f) ||
           (f->host_toast && f->host_toast[0] && f->host_toast_alpha > 0.0f) ||
           (f->keyboard && f->keyboard->status == OSK_OVERLAY_OPEN) ||
           dialog_open(f) || save_list_open(f) ||
           (f->host_notice && f->host_notice[0]) || f->touch_pad != NULL;
}

/* ---- Vulkan ------------------------------------------------------------------------------- */

static void drop_targets(AceUi *ui) {
    for (uint32_t i = 0; i < ACE_UI_MAX_IMAGES; i++) {
        if (ui->fbs[i]) ui->DestroyFramebuffer(ui->init.device, ui->fbs[i], NULL);
        if (ui->views[i]) ui->DestroyImageView(ui->init.device, ui->views[i], NULL);
        ui->fbs[i] = VK_NULL_HANDLE;
        ui->views[i] = VK_NULL_HANDLE;
    }
    ui->image_count = 0;
    ui->have_gen = 0;
}

static void drop_pass(AceUi *ui) {
    drop_targets(ui);
    nk_ui_vk_destroy(ui->vk);
    ui->vk = NULL;
    if (ui->pass) ui->DestroyRenderPass(ui->init.device, ui->pass, NULL);
    ui->pass = VK_NULL_HANDLE;
    ui->format = VK_FORMAT_UNDEFINED;
}

/* One pass that loads the image the presenter blitted, draws over it and leaves it as it found
 * it, in TRANSFER_DST_OPTIMAL, for the presenter's own barrier to PRESENT_SRC. */
static int ensure_pass(AceUi *ui, VkFormat format) {
    if (ui->pass && ui->format == format) return 1;
    if (ui->pass) {
        (void)ui->QueueWaitIdle(ui->init.queue);
        drop_pass(ui);
    }
    VkAttachmentDescription color;
    memset(&color, 0, sizeof(color));
    color.format = format;
    color.samples = VK_SAMPLE_COUNT_1_BIT;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    color.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    color.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sub;
    memset(&sub, 0, sizeof(sub));
    sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sub.colorAttachmentCount = 1;
    sub.pColorAttachments = &ref;
    VkSubpassDependency deps[2];
    memset(deps, 0, sizeof(deps));
    /* After the blit and the HUD copy into the image... */
    deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
    deps[0].dstSubpass = 0;
    deps[0].srcStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[0].srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    /* ...and before the presenter's transfer-stage barrier to PRESENT_SRC. */
    deps[1].srcSubpass = 0;
    deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
    deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    deps[1].dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
    deps[1].dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    VkRenderPassCreateInfo rpci;
    memset(&rpci, 0, sizeof(rpci));
    rpci.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpci.attachmentCount = 1;
    rpci.pAttachments = &color;
    rpci.subpassCount = 1;
    rpci.pSubpasses = &sub;
    rpci.dependencyCount = 2;
    rpci.pDependencies = deps;
    if (ui->CreateRenderPass(ui->init.device, &rpci, NULL, &ui->pass) != VK_SUCCESS) {
        ui->pass = VK_NULL_HANDLE;
        return 0;
    }
    NkUiVkInit vi;
    memset(&vi, 0, sizeof(vi));
    vi.get_instance_proc_addr = ui->init.get_instance_proc_addr;
    vi.instance = ui->init.instance;
    vi.physical_device = ui->init.physical_device;
    vi.device = ui->init.device;
    vi.queue_family = ui->init.queue_family;
    vi.queue = ui->init.queue;
    vi.render_pass = ui->pass;
    vi.subpass = 0;
    vi.frames_in_flight = ui->init.frames_in_flight;
    vi.text = ui->init.text;
    ui->vk = nk_ui_vk_create(&vi);
    if (!ui->vk) {
        ui->DestroyRenderPass(ui->init.device, ui->pass, NULL);
        ui->pass = VK_NULL_HANDLE;
        return 0;
    }
    ui->format = format;
    return 1;
}

/* A view and a framebuffer per swapchain image. The presenter waits for every frame before it
 * remakes its swapchain, so the old ones are idle when the generation changes. */
static int ensure_targets(AceUi *ui, const AceUiTarget *t) {
    if (ui->have_gen && ui->gen == t->swapchain_gen && ui->image_count == t->image_count &&
        ui->extent.width == t->extent.width && ui->extent.height == t->extent.height) {
        return 1;
    }
    drop_targets(ui);
    if (t->image_count == 0 || t->image_count > ACE_UI_MAX_IMAGES) return 0;
    for (uint32_t i = 0; i < t->image_count; i++) {
        VkImageViewCreateInfo ivci;
        memset(&ivci, 0, sizeof(ivci));
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = t->images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = t->format;
        ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ivci.subresourceRange.levelCount = 1;
        ivci.subresourceRange.layerCount = 1;
        if (ui->CreateImageView(ui->init.device, &ivci, NULL, &ui->views[i]) != VK_SUCCESS) {
            ui->views[i] = VK_NULL_HANDLE;
            drop_targets(ui);
            return 0;
        }
        VkFramebufferCreateInfo fci;
        memset(&fci, 0, sizeof(fci));
        fci.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fci.renderPass = ui->pass;
        fci.attachmentCount = 1;
        fci.pAttachments = &ui->views[i];
        fci.width = t->extent.width;
        fci.height = t->extent.height;
        fci.layers = 1;
        if (ui->CreateFramebuffer(ui->init.device, &fci, NULL, &ui->fbs[i]) != VK_SUCCESS) {
            ui->fbs[i] = VK_NULL_HANDLE;
            drop_targets(ui);
            return 0;
        }
    }
    ui->image_count = t->image_count;
    ui->extent = t->extent;
    ui->gen = t->swapchain_gen;
    ui->have_gen = 1;
    return 1;
}

AceUi *ace_ui_create(const AceUiInit *init, char *error, size_t error_size) {
    if (!init || !init->get_instance_proc_addr || !init->instance || !init->device ||
        !init->queue || !init->text || init->frames_in_flight == 0 ||
        init->frames_in_flight > NK_UI_VK_MAX_FRAMES) {
        set_error(error, error_size, "incomplete Vulkan handles");
        return NULL;
    }
    if (!nk_ui_vk_available()) {
        set_error(error, error_size, "this runtime was built without the nk_ui Vulkan backend");
        return NULL;
    }
    AceUi *ui = (AceUi *)calloc(1, sizeof(*ui));
    if (!ui) {
        set_error(error, error_size, "out of memory");
        return NULL;
    }
    ui->init = *init;
    PFN_vkGetDeviceProcAddr gdpa =
        (PFN_vkGetDeviceProcAddr)init->get_instance_proc_addr(init->instance, "vkGetDeviceProcAddr");
    if (gdpa) {
#define ACE_UI_LOAD(name) ui->name = (PFN_vk##name)gdpa(init->device, "vk" #name)
        ACE_UI_LOAD(CreateRenderPass);
        ACE_UI_LOAD(DestroyRenderPass);
        ACE_UI_LOAD(CreateImageView);
        ACE_UI_LOAD(DestroyImageView);
        ACE_UI_LOAD(CreateFramebuffer);
        ACE_UI_LOAD(DestroyFramebuffer);
        ACE_UI_LOAD(CmdBeginRenderPass);
        ACE_UI_LOAD(CmdEndRenderPass);
        ACE_UI_LOAD(QueueWaitIdle);
#undef ACE_UI_LOAD
    }
    if (!gdpa || !ui->CreateRenderPass || !ui->DestroyRenderPass || !ui->CreateImageView ||
        !ui->DestroyImageView || !ui->CreateFramebuffer || !ui->DestroyFramebuffer ||
        !ui->CmdBeginRenderPass || !ui->CmdEndRenderPass || !ui->QueueWaitIdle) {
        set_error(error, error_size, "a Vulkan function could not be loaded");
        free(ui);
        return NULL;
    }
    NkUiConfig config;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = init->text;
    ui->ui = nk_ui_create(&config);
    if (!ui->ui) {
        set_error(error, error_size, "the UI layout core could not be created");
        free(ui);
        return NULL;
    }
    if (error && error_size) error[0] = '\0';
    return ui;
}

void ace_ui_destroy(AceUi *ui) {
    if (!ui) return;
    if (ui->pass || ui->image_count) (void)ui->QueueWaitIdle(ui->init.queue);
    drop_pass(ui);
    nk_ui_destroy(ui->ui);
    free(ui);
}

/* What a present must draw to count as showing the open dialog. OK-only notices and save lists
 * count when their panels draw. Yes/No messages (#3714) and save-list confirmations (#3507) need
 * both labels and every line shown of the question, with no character omitted by a missing glyph;
 * a message that scrolls also needs the line that says so, and a save-list confirmation the
 * save's title. A question the title gave no text has only its labels (#5931). The scrim, panel
 * and hint do not count. The labels come first: `labels` is their bits in
 * NkUiVkDrawResult.required_whole, or 0 for a notice or a list. */
#if ACE_UI_DIALOG_LINES > NK_UI_VK_TRACK_MAX || NK_UI_VK_TRACK_MAX < 5
#error "a question's lines and labels must fit one NkUiVkTrack"
#endif
static void dialog_track(const AceUiFrame *f, const DialogPlan *plan, NkUiVkTrack *track,
                         uint32_t *labels) {
    const char *head = NULL;
    const MsgDialogOverlay *q = dialog_of(f, &head);
    memset(track, 0, sizeof(*track));
    *labels = 0u;
    if (q && q->yesno) {
        *labels = 3u;
        track->required[track->required_count++] = ACE_UI_ID_DIALOG_BUTTON + 1u;
        track->required[track->required_count++] = ACE_UI_ID_DIALOG_BUTTON + 3u;
        if (head) track->required[track->required_count++] = ACE_UI_ID_DIALOG_HEAD;
        if (plan->lines.shown < plan->lines.total)
            track->required[track->required_count++] = ACE_UI_ID_DIALOG_MORE;
        /* The first line with a character is required, and each one after it that is drawn. A
         * blank line has nothing to see; in a tiny window it has no pixels either. */
        int need = 1;
        for (int line = 0; line < plan->lines.shown; line++) {
            if (plan->blank & (1u << line)) continue;
            const NkUiId id = ACE_UI_ID_DIALOG_TEXT + (NkUiId)line;
            if (need) track->required[track->required_count++] = id;
            else track->optional[track->optional_count++] = id;
            need = 0;
        }
    } else if (q) {
        track->required[track->required_count++] = ACE_UI_ID_DIALOG;
    } else if (save_list_open(f)) {
        track->required[track->required_count++] = ACE_UI_ID_SAVE_LIST;
    }
}

/* Whether the panel of a list or a notice, the one element tracked for it, lies inside the image. */
static int panel_in_view(const NkUiDrawList *list, const NkUiVkTrack *track, int width, int height) {
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->element_id == track->required[0] &&
            (c->bounds[0] < 0 || c->bounds[1] < 0 || c->bounds[2] > width || c->bounds[3] > height))
            return 0;
    }
    return 1;
}

/* Each command's clip is its bounds intersected with all enclosing scissors,
 * already in device pixels. Clamp it to the framebuffer as the Vulkan pass does.
 * Returns 0 when nothing of it is left. */
static int hit_rect(const NkUiDrawCmd *c, int width, int height, int r[4]) {
    const int x0 = c->clip[0] < 0 ? 0 : c->clip[0];
    const int y0 = c->clip[1] < 0 ? 0 : c->clip[1];
    const int x1 = c->clip[2] > width ? width : c->clip[2];
    const int y1 = c->clip[3] > height ? height : c->clip[3];
    if (x0 >= x1 || y0 >= y1) return 0;
    r[0] = x0; r[1] = y0; r[2] = x1; r[3] = y1;
    return 1;
}

/* Only the cap fills count, never their labels, borders or padded containers. */
void ace_ui_keyboard_hits(OskHitMap *hits, const NkUiDrawList *list, int width, int height) {
    memset(hits, 0, sizeof(*hits));
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_RECTANGLE || !c->count || c->element_id < ACE_UI_ID_KEYBOARD_KEYS)
            continue;
        const uint32_t offset = c->element_id - ACE_UI_ID_KEYBOARD_KEYS;
        if (offset >= 2u * OSK_OVERLAY_CELLS || (offset & 1u)) continue;
        (void)hit_rect(c, width, height, hits->cell[offset / 2u]);
    }
}

/* The fills of the buttons and the rows, never their labels or borders. */
void ace_ui_dialog_hits(DialogHitMap *hits, const NkUiDrawList *list, int width, int height,
                        const SaveListOverlay *rows) {
    memset(hits, 0, sizeof(*hits));
    for (uint32_t i = 0; i < list->ncmd; i++) {
        const NkUiDrawCmd *c = &list->cmd[i];
        if (c->kind != NK_UI_DRAW_RECTANGLE || !c->count) continue;
        for (int b = 0; b < 2; b++)
            if (c->element_id == ACE_UI_ID_DIALOG_BUTTON + (NkUiId)(2 * b))
                (void)hit_rect(c, width, height, hits->button[b]);
        for (int r = 0; r < SAVELIST_PAGE_ROWS; r++)
            if (c->element_id == ACE_UI_ID_SAVE_LIST_ROWS + (NkUiId)(4 * r)) {
                (void)hit_rect(c, width, height, hits->row[r]);
                if (hits->shown <= r) hits->shown = r + 1;
            }
    }
    if (rows && rows->status == SAVELIST_OVERLAY_OPEN) {
        hits->rows = rows->count;
        hits->first = savelist_first_row_of(rows, hits->shown);
    }
}

int ace_ui_record(AceUi *ui, const AceUiTarget *t, const AceUiFrame *f,
                  DialogUiReport *dialog, int *notice_drawn) {
    if (f && f->keyboard_hits) memset(f->keyboard_hits, 0, sizeof(*f->keyboard_hits));
    if (f && f->dialog_hits) memset(f->dialog_hits, 0, sizeof(*f->dialog_hits));
    if (dialog) memset(dialog, 0, sizeof(*dialog));   /* DIALOG_UI_FAILED until it drew */
    if (notice_drawn) *notice_drawn = 0;
    if (!ui || !t || !t->cmd || !f || !ace_ui_frame_wants(f)) return 0;
    if (t->image_index >= t->image_count || t->frame_slot >= ui->init.frames_in_flight) return 0;
    if (!ensure_pass(ui, t->format) || !ensure_targets(ui, t)) return 0;
    AceUiFrame frame = *f;
    frame.pixel_w = (int)t->extent.width;
    frame.pixel_h = (int)t->extent.height;
    NkUiViewport vp;
    ace_ui_viewport(&frame, &vp);
    NkUiScale scale = nk_ui_scale_for_viewport(&vp);
    NkUiPrefs prefs;
    memset(&prefs, 0, sizeof(prefs));
    prefs.reduce_motion = f->reduce_motion != 0;
    prefs.high_contrast_focus = f->high_contrast != 0;
    nk_ui_set_prefs(ui->ui, &prefs);
    nk_ui_set_viewport(ui->ui, &vp);
    nk_ui_vk_set_scale(ui->vk, scale.density);
    nk_ui_begin(ui->ui, f->now_s);
    DialogPlan plan;
    memset(&plan, 0, sizeof(plan));
    ace_ui_layout_frame(ui->ui, &frame, &plan);
    const NkUiDrawList *list = nk_ui_end(ui->ui);
    if (!list) return 0;
    struct VkCommandBuffer_T *cmd = (struct VkCommandBuffer_T *)t->cmd;
    NkUiVkTrack track;
    uint32_t labels;
    dialog_track(f, &plan, &track, &labels);
    const int track_notice = notice_drawn && !track.required_count && f->host_notice && f->host_notice[0];
    if (track_notice) {
        track.required[track.required_count++] = ACE_UI_ID_HOST_NOTICE_TEXT;
        if (f->host_notice_head && f->host_notice_head[0])
            track.required[track.required_count++] = ACE_UI_ID_HOST_NOTICE_HEAD;
        if (f->host_notice_hint && f->host_notice_hint[0])
            track.required[track.required_count++] = ACE_UI_ID_HOST_NOTICE_HINT;
        for (NkUiId line = 1; line < ACE_UI_HOST_NOTICE_LINES; ++line)
            track.optional[track.optional_count++] = ACE_UI_ID_HOST_NOTICE_TEXT + line;
    }
    if (!nk_ui_vk_prepare_tracked(ui->vk, list, cmd, t->frame_slot, &track)) return 0;
    VkRenderPassBeginInfo rbi;
    memset(&rbi, 0, sizeof(rbi));
    rbi.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
    rbi.renderPass = ui->pass;
    rbi.framebuffer = ui->fbs[t->image_index];
    rbi.renderArea.extent = t->extent;
    NkUiVkDrawResult result;
    ui->CmdBeginRenderPass(t->cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
    const int rendered = nk_ui_vk_render_tracked(ui->vk, list, cmd, t->extent.width, t->extent.height,
                                                  &result);
    ui->CmdEndRenderPass(t->cmd);
    if (rendered && result.any && f->keyboard_hits && f->keyboard &&
        f->keyboard->status == OSK_OVERLAY_OPEN) {
        ace_ui_keyboard_hits(f->keyboard_hits, list, frame.pixel_w, frame.pixel_h);
        f->keyboard_hits->field = f->keyboard->field;
    }
    if (dialog && !track_notice && rendered) {
        /* With both labels drawn the display and its fonts work, so what a question lacks is its
         * own. Without them, or with nothing drawn, nothing shows that a later one would do better. */
        dialog->lines = plan.lines;
        if (labels && !plan.whole)
            dialog->result = DIALOG_UI_NO_ROOM;
        else if (result.tracked)
            dialog->result = DIALOG_UI_DRAWN;
        else if (labels && (result.required_whole & labels) == labels)
            dialog->result = DIALOG_UI_NO_GLYPH;
        /* A list's or a notice's panel that reaches past the window lost an edge there: the
         * window is too small for this one, and the display works. */
        else if (!labels && result.any && !panel_in_view(list, &track, frame.pixel_w, frame.pixel_h))
            dialog->result = DIALOG_UI_NO_ROOM;
    }
    /* Nothing can be tapped on a dialog that did not draw whole. */
    if (dialog && dialog->result == DIALOG_UI_DRAWN) {
        DialogHitMap hits;
        ace_ui_dialog_hits(&hits, list, frame.pixel_w, frame.pixel_h, dialog_open(f) ? NULL : f->save_list);
        if (hits.rows) dialog->lines = (DialogUiLines){ hits.first, hits.shown, hits.rows };
        if (f->dialog_hits) *f->dialog_hits = hits;
    }
    if (notice_drawn) *notice_drawn = track_notice && result.tracked;
    return result.any;
}
