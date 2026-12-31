/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The player's component set, drawn from the design-system tokens. Layout is
   plain Clay rows and columns; the focus ring is drawn by the core outside the
   focused element, so a control never changes size when focus moves. */

#include "nk_ui_widgets.h"
#include "nk_ui_text.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#ifdef NK_UI_PSEUDO_LAYOUT_TEST
void nk_ui_pseudo_buffer_truncated(const char *source);
#endif

static NkUiSizing nk_ui_fixed(float value) {
    NkUiSizing sizing = {NK_UI_SIZE_FIXED, value, 0.0f, 0.0f};
    return sizing;
}

static NkUiSizing nk_ui_fit(void) {
    NkUiSizing sizing = {NK_UI_SIZE_FIT, 0.0f, 0.0f, 0.0f};
    return sizing;
}

static NkUiSizing nk_ui_grow(void) {
    NkUiSizing sizing = {NK_UI_SIZE_GROW, 0.0f, 0.0f, 0.0f};
    return sizing;
}

static NkUiLayout nk_ui_row(NkUiSizing width, NkUiSizing height, float gap) {
    NkUiLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    layout.direction = NK_UI_LAYOUT_ROW;
    layout.gap = gap;
    layout.align_y = NK_UI_ALIGN_CENTER;
    return layout;
}

static NkUiLayout nk_ui_column(NkUiSizing width, NkUiSizing height, float gap) {
    NkUiLayout layout;
    memset(&layout, 0, sizeof(layout));
    layout.width = width;
    layout.height = height;
    layout.direction = NK_UI_LAYOUT_COLUMN;
    layout.gap = gap;
    return layout;
}

static void nk_ui_pad(NkUiLayout *layout, float top, float right, float bottom, float left) {
    layout->padding_top = top;
    layout->padding_right = right;
    layout->padding_bottom = bottom;
    layout->padding_left = left;
}

static NkUiStyle nk_ui_fill(uint32_t fill, uint32_t border, float radius) {
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    style.fill_rgba = fill;
    style.border_rgba = border;
    style.border_width = border != 0u ? NK_UI_BORDER_HAIRLINE : 0.0f;
    style.corner_radius = radius;
    return style;
}

/* A control's hover, press and focus fills ease into each other over
   NK_UI_MOTION_FAST instead of cutting. */
static void nk_ui_ease_fills(NkUiStyle *style) {
    style->transition = NK_UI_TRANSITION_COLOR;
    style->transition_s = (float)NK_UI_MOTION_FAST;
}

NkUiId nk_ui_child_id(NkUiId id, uint32_t k) {
    uint32_t hash = (uint32_t)id * 2654435761u;
    hash ^= (k + 1u) * 0x9E3779B9u;
    hash ^= hash >> 15;
    return (NkUiId)(0x80000000u | (hash & 0x7FFFFFFFu));
}

/* ---- Text --------------------------------------------------------------------- */

const char *nk_ui_caps(NkUi *ui, const char *text) {
    char buffer[256];
    size_t i;
    if (text == NULL) {
        return "";
    }
    for (i = 0; text[i] != '\0' && i + 1u < sizeof(buffer); ++i) {
        unsigned char c = (unsigned char)text[i];
        buffer[i] = c < 0x80u ? (char)toupper(c) : (char)c;
    }
    if (text[i] != '\0') {
#ifdef NK_UI_PSEUDO_LAYOUT_TEST
        nk_ui_pseudo_buffer_truncated(text);
#endif
        /* Cut before a whole UTF-8 sequence, never inside one: step back over the
           continuation bytes (at most three) to the lead byte they follow. */
        size_t back = 0u;
        while (i > 0u && back < 3u && ((unsigned char)text[i] & 0xC0u) == 0x80u) {
            --i;
            ++back;
        }
    }
    buffer[i] = '\0';
    return nk_ui_frame_text(ui, buffer);
}

void nk_ui_text_role(NkUi *ui, NkUiId id, const char *text, NkUiTypeRole role,
                     uint32_t rgba) {
    NkUiTextStyle style = nk_ui_type(role, rgba);
    nk_ui_text(ui, id, text, &style);
}

void nk_ui_eyebrow(NkUi *ui, NkUiId id, const char *text) {
    nk_ui_text_role(ui, id, nk_ui_caps(ui, text), NK_UI_TYPE_EYEBROW,
                    nk_ui_theme(ui)->muted);
}

/* ---- Buttons ---------------------------------------------------------------------- */

bool nk_ui_button(NkUi *ui, NkUiId id, const char *label, uint32_t flags) {
    return nk_ui_button_between(ui, id, label, flags, 0u, 0u);
}

bool nk_ui_button_between(NkUi *ui, NkUiId id, const char *label, uint32_t flags, NkUiId up,
                          NkUiId down) {
    NkUiLayout layout;
    NkUiStyle style;
    NkUiTextStyle text;
    const NkUiTheme *theme;
    bool focused;
    bool activated;
    bool busy;
    if (ui == NULL || label == NULL) {
        return false;
    }
    theme = nk_ui_theme(ui);
    busy = (flags & NK_UI_BUTTON_BUSY) != 0u;
    if (busy) flags |= NK_UI_BUTTON_NOT_DEFAULT;
    nk_ui_register_button_between(ui, id, flags, up, down);
    if (busy) {
        /* Taken and dropped: the press belongs to no other control. */
        (void)nk_ui_take_activation(ui, id);
        flags |= NK_UI_BUTTON_DISABLED;
    }
    nk_ui_button_configuration(ui, flags, &layout, &style);
    focused = nk_ui_button_focused(ui, id);
    if ((flags & NK_UI_BUTTON_DISABLED) == 0u) {
        bool primary = (flags & NK_UI_BUTTON_PRIMARY) != 0u;
        if (nk_ui_pressed(ui, id)) {
            style.fill_rgba = primary ? theme->accent_pressed :
                              (flags & NK_UI_BUTTON_DANGER) != 0u ? theme->pressed_danger :
                              theme->pressed;
        } else if (primary) {
            if (nk_ui_hovered(ui, id)) style.fill_rgba = theme->accent_hover;
        } else if (focused || nk_ui_hovered(ui, id)) {
            style.fill_rgba = theme->surface_high;
        }
        if (primary) style.border_rgba = style.fill_rgba;
        nk_ui_ease_fills(&style);
    }
    if (!nk_ui_begin_container(ui, id, &layout, &style)) {
        return false;
    }
    if (focused) {
        nk_ui_focus_ring(ui, id, style.corner_radius);
    }
    activated = (flags & NK_UI_BUTTON_DISABLED) == 0u && nk_ui_take_activation(ui, id);
    text = nk_ui_type(nk_ui_button_role(flags), nk_ui_button_text_rgba(ui, flags));
    nk_ui_access_set(ui, id, label); /* in its own case: a screen reader may spell out capitals */
    nk_ui_text(ui, id, label, &text);
    nk_ui_end_container(ui);
    return activated;
}

float nk_ui_toggle_width(NkUi *ui, const char *label) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
    const char *word = label ? nk_ui_caps(ui, label) : NK_UI_STR(OVERLAY_SETTINGS_TOGGLE_OFF);
    return ceilf(nk_ui_text_width(ui, word, &text)) + NK_UI_SPACE_2 + NK_UI_TOGGLE_WIDTH + 2 * NK_UI_SPACE_1;
}

bool nk_ui_toggle(NkUi *ui, NkUiId id, const char *label, bool on, uint32_t flags) {
    return nk_ui_toggle_between(ui, id, label, on, flags, 0u, 0u);
}

bool nk_ui_toggle_between(NkUi *ui, NkUiId id, const char *label, bool on, uint32_t flags,
                          NkUiId up, NkUiId down) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool disabled = (flags & NK_UI_BUTTON_DISABLED) != 0u;
    bool focused = nk_ui_button_focused(ui, id);
    NkUiSizing width = (flags & NK_UI_BUTTON_GROW) ? nk_ui_grow()
                                                  : nk_ui_fixed(nk_ui_toggle_width(ui, label));
    /* A switch takes the place of a button: it keeps that button's height (from the same
       flags, the label's line box included), so no row grows when one replaces one. Its
       width is its own (the word and the track), not the button's: where a row of controls
       wraps (the game page's 60 FPS switch), the screen names the switch's Left and Right. */
    NkUiLayout button;
    NkUiStyle look;
    nk_ui_register_button_between(ui, id, flags, up, down);
    nk_ui_button_configuration(ui, flags, &button, &look);
    NkUiLayout box = nk_ui_row(width, nk_ui_fixed(button.height.value), 0.0f);
    NkUiStyle style = nk_ui_fill(disabled ? 0u : nk_ui_pressed(ui, id) ? theme->pressed
                                  : focused || nk_ui_hovered(ui, id) ? theme->surface_high : 0u,
                                  0u, NK_UI_RADIUS_CONTROL);
    box.align_x = NK_UI_ALIGN_END;
    box.padding_right = NK_UI_SPACE_1;
    nk_ui_focus_changes(ui, id);
    if (!nk_ui_begin_container(ui, id, &box, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    nk_ui_toggle_content(ui, id, label, on, disabled);
    nk_ui_end_container(ui);
    return !disabled && nk_ui_take_activation(ui, id);
}

float nk_ui_button_width(NkUi *ui, const char *label, uint32_t flags) {
    NkUiLayout layout;
    NkUiStyle style;
    NkUiTextStyle text;
    if (ui == NULL || label == NULL) {
        return 0.0f;
    }
    nk_ui_button_configuration(ui, flags, &layout, &style);
    text = nk_ui_type(nk_ui_button_role(flags), 0u);
    return ceilf(nk_ui_text_width(ui, label, &text)) + layout.padding_left +
           layout.padding_right;
}

/* ---- Wrapping rows ---------------------------------------------------------------- */

bool nk_ui_flow_begin(NkUi *ui, NkUiFlowRow *flow, NkUiId id, const NkUiLayout *row,
                      float width) {
    if (flow == NULL) {
        return false;
    }
    memset(flow, 0, sizeof(*flow));
    if (ui == NULL || row == NULL) {
        return false;
    }
    flow->id = id;
    flow->layout = *row;
    flow->width = width - row->padding_left - row->padding_right;
    flow->used = -1.0f;
    flow->open = nk_ui_begin_container(ui, id, row, NULL);
    flow->rows = flow->open ? 1u : 0u;
    return flow->open;
}

void nk_ui_flow_item(NkUi *ui, NkUiFlowRow *flow, float item_width) {
    if (ui == NULL || flow == NULL || flow->rows == 0u) {
        return;
    }
    if (flow->used >= 0.0f && flow->used + flow->layout.gap + item_width > flow->width) {
        if (flow->open) {
            nk_ui_end_container(ui);
        }
        flow->open = nk_ui_begin_container(ui, nk_ui_child_id(flow->id, flow->rows),
                                           &flow->layout, NULL);
        ++flow->rows;
        flow->used = -1.0f;
    }
    flow->used = flow->used < 0.0f ? item_width : flow->used + flow->layout.gap + item_width;
}

void nk_ui_flow_end(NkUi *ui, NkUiFlowRow *flow) {
    if (ui != NULL && flow != NULL && flow->open) {
        nk_ui_end_container(ui);
        flow->open = false;
    }
}

/* ---- Containers --------------------------------------------------------------------- */

bool nk_ui_card_begin(NkUi *ui, NkUiId id, NkUiSizing width, NkUiSizing height,
                      float gap) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_column(width, height, gap);
    NkUiStyle style = nk_ui_fill(theme->surface_raised, theme->line, NK_UI_RADIUS_TILE);
    nk_ui_pad(&layout, NK_UI_SPACE_4, NK_UI_SPACE_5, NK_UI_SPACE_4 + 2.0f, NK_UI_SPACE_5);
    return nk_ui_begin_container(ui, id, &layout, &style);
}

void nk_ui_divider(NkUi *ui, NkUiId id, bool horizontal) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = horizontal ? nk_ui_row(nk_ui_grow(), nk_ui_fixed(1.0f), 0.0f)
                                   : nk_ui_row(nk_ui_fixed(1.0f), nk_ui_grow(), 0.0f);
    NkUiStyle style = nk_ui_fill(theme->line, 0u, 0.0f);
    if (nk_ui_begin_container(ui, id, &layout, &style)) {
        nk_ui_end_container(ui);
    }
}

/* ---- Chips ------------------------------------------------------------------------- */

/* A chip's height around one line of `role` at the current text size. */
static float nk_ui_chip_height(const NkUi *ui, float height, NkUiTypeRole role) {
    NkUiTextStyle text = nk_ui_type(role, 0u);
    return nk_ui_line_box(ui, height, &text);
}

void nk_ui_status_pill(NkUi *ui, NkUiId id, const char *marker, const char *word,
                       uint32_t rgba) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_fit(),
                                  nk_ui_fixed(nk_ui_chip_height(ui, NK_UI_CHIP_HEIGHT,
                                                                NK_UI_TYPE_LABEL_S)),
                                  6.0f);
    NkUiStyle style = nk_ui_fill(theme->surface_high, theme->line_strong, NK_UI_RADIUS_CHIP);
    nk_ui_pad(&layout, 0.0f, 10.0f, 0.0f, 10.0f);
    if (!nk_ui_begin_container(ui, id, &layout, &style)) {
        return;
    }
    if (marker != NULL && marker[0] != '\0') {
        nk_ui_text_role(ui, nk_ui_child_id(id, 1u), marker, NK_UI_TYPE_LABEL_S, rgba);
    }
    nk_ui_text_role(ui, nk_ui_child_id(id, 2u), nk_ui_caps(ui, word), NK_UI_TYPE_LABEL_S,
                    rgba);
    nk_ui_end_container(ui);
}

void nk_ui_tag(NkUi *ui, NkUiId id, const char *text) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_fit(),
                                  nk_ui_fixed(nk_ui_chip_height(ui, NK_UI_CHIP_HEIGHT,
                                                                NK_UI_TYPE_LABEL_S)),
                                  0.0f);
    NkUiStyle style = nk_ui_fill(theme->surface_high, theme->line_strong, NK_UI_RADIUS_CHIP);
    nk_ui_pad(&layout, 0.0f, 10.0f, 0.0f, 10.0f);
    if (nk_ui_begin_container(ui, id, &layout, &style)) {
        nk_ui_text_role(ui, nk_ui_child_id(id, 1u), nk_ui_caps(ui, text),
                        NK_UI_TYPE_LABEL_S, theme->muted);
        nk_ui_end_container(ui);
    }
}

/* A badge's side padding, and its width around `text` at the current text size. */
#define NK_UI_BADGE_PAD 7.0f

static float nk_ui_badge_width(NkUi *ui, const char *text) {
    const NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_MICRO, 0u);
    return ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, text), &style)) + 2.0f * NK_UI_BADGE_PAD;
}

void nk_ui_badge(NkUi *ui, NkUiId id, const char *text) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_fit(),
                                  nk_ui_fixed(nk_ui_chip_height(ui, NK_UI_BADGE_HEIGHT,
                                                                NK_UI_TYPE_MICRO)),
                                  0.0f);
    NkUiStyle style = nk_ui_fill(theme->art_scrim, 0u, NK_UI_RADIUS_CHIP);
    nk_ui_pad(&layout, 0.0f, NK_UI_BADGE_PAD, 0.0f, NK_UI_BADGE_PAD);
    if (nk_ui_begin_container(ui, id, &layout, &style)) {
        nk_ui_text_role(ui, nk_ui_child_id(id, 1u), nk_ui_caps(ui, text), NK_UI_TYPE_MICRO,
                        theme->paper);
        nk_ui_end_container(ui);
    }
}

/* ---- Art --------------------------------------------------------------------------- */

#define NK_UI_ACCENT_RGBA 0x6B9FF0FFu
#define NK_UI_PAPER_RGBA 0xF5F7FAFFu

/* The installed application icon retains the geometry of the packaged icon. */
static const NkUiShape g_n1_mark[] = {
    {NK_UI_SHAPE_RECT, NK_UI_ACCENT_RGBA, 0.0f, 0u, {34.0f, 34.0f, 46.0f, 62.8f}},
    {NK_UI_SHAPE_RECT, NK_UI_ACCENT_RGBA, 0.0f, 0u, {34.0f, 104.0f, 46.0f, 29.2f}},
    {NK_UI_SHAPE_RECT, NK_UI_ACCENT_RGBA, 0.0f, 0u, {34.0f, 140.4f, 46.0f, 29.2f}},
    {NK_UI_SHAPE_RECT, NK_UI_ACCENT_RGBA, 0.0f, 0u, {34.0f, 176.8f, 46.0f, 29.2f}},
    {NK_UI_SHAPE_POLY, NK_UI_PAPER_RGBA, 0.0f, 5u,
     {34.0f, 34.0f, 88.0f, 34.0f, 206.0f, 195.1f, 206.0f, 206.0f, 160.0f, 206.0f}},
    {NK_UI_SHAPE_RECT, NK_UI_PAPER_RGBA, 0.0f, 0u, {160.0f, 34.0f, 46.0f, 172.0f}}
};

static const NkUiShapeArt g_n1_mark_art = {
    34.0f, 34.0f, 172.0f, 172.0f, g_n1_mark, sizeof(g_n1_mark) / sizeof(g_n1_mark[0])
};

/* The 3D showcase demo's lit cube, as an isometric block. */
static const NkUiShape g_showcase_scene[] = {
    {NK_UI_SHAPE_POLY, NK_UI_ACCENT_RGBA, 0.0f, 4u,
     {60.0f, 14.0f, 104.0f, 38.0f, 60.0f, 62.0f, 16.0f, 38.0f}},
    {NK_UI_SHAPE_POLY, 0x3DD6C6FFu, 0.0f, 4u,
     {16.0f, 38.0f, 60.0f, 62.0f, 60.0f, 108.0f, 16.0f, 84.0f}},
    {NK_UI_SHAPE_POLY, 0x8B7CFFFFu, 0.0f, 4u,
     {104.0f, 38.0f, 60.0f, 62.0f, 60.0f, 108.0f, 104.0f, 84.0f}}
};

#define NK_UI_BRICK(x, y, c) {NK_UI_SHAPE_RECT, c, 0.0f, 0u, {x, y, 40.0f, 12.0f}}
/* The Breakout showcase demo: three brick rows, the ball and the paddle. */
static const NkUiShape g_showcase_breakout[] = {
    NK_UI_BRICK(10.0f, 10.0f, 0xFF5A5FFFu), NK_UI_BRICK(55.0f, 10.0f, 0xFF5A5FFFu),
    NK_UI_BRICK(100.0f, 10.0f, 0xFF5A5FFFu), NK_UI_BRICK(145.0f, 10.0f, 0xFF5A5FFFu),
    NK_UI_BRICK(10.0f, 26.0f, NK_UI_ACCENT_RGBA), NK_UI_BRICK(55.0f, 26.0f, NK_UI_ACCENT_RGBA),
    NK_UI_BRICK(100.0f, 26.0f, NK_UI_ACCENT_RGBA), NK_UI_BRICK(145.0f, 26.0f, NK_UI_ACCENT_RGBA),
    NK_UI_BRICK(10.0f, 42.0f, 0x3DD6C6FFu), NK_UI_BRICK(55.0f, 42.0f, 0x3DD6C6FFu),
    NK_UI_BRICK(145.0f, 42.0f, 0x3DD6C6FFu),
    {NK_UI_SHAPE_CIRCLE, NK_UI_PAPER_RGBA, 0.0f, 0u, {122.0f, 78.0f, 5.0f}},
    {NK_UI_SHAPE_RECT, NK_UI_PAPER_RGBA, 3.5f, 0u, {88.0f, 104.0f, 48.0f, 7.0f}}
};
#undef NK_UI_BRICK

static const NkUiShapeArt g_showcase_scene_art = {
    0.0f, 0.0f, 120.0f, 120.0f, g_showcase_scene,
    sizeof(g_showcase_scene) / sizeof(g_showcase_scene[0])
};

static const NkUiShapeArt g_showcase_breakout_art = {
    0.0f, 0.0f, 200.0f, 120.0f, g_showcase_breakout,
    sizeof(g_showcase_breakout) / sizeof(g_showcase_breakout[0])
};

const NkUiShapeArt *nk_ui_art_n1_mark(void) {
    static const NkUiShape mark[] = {
        {NK_UI_SHAPE_POLY, NK_UI_MARK_PAPER, 0, 4, {0,0,10,0,32,32,23,32}},
        {NK_UI_SHAPE_RECT, NK_UI_MARK_PAPER, 0, 0, {23,0,9,32}},
        {NK_UI_SHAPE_POLY, NK_UI_MARK_MINT, 0, 3, {0,5,9,17,0,17}},
        {NK_UI_SHAPE_RECT, NK_UI_MARK_MINT, 0, 0, {0,20,9,5}},
        {NK_UI_SHAPE_RECT, NK_UI_MARK_MINT, 0, 0, {0,28,9,4}}
    };
    static const NkUiShapeArt art = {0, 0, 32, 32, mark, 5};
    return &art;
}

/* ---- App icon ---------------------------------------------------------------------- */
/* Keep these in step with TILE_RGB, CORNER_FRACTION, INSET_FRACTION and CORNER_SAMPLES in
   tools/make_app_icon.py; tools/test_app_icon.py compares them. */
#define NK_UI_APP_ICON_TILE_RGB 0x10151Cu
#define NK_UI_APP_ICON_CORNER 0.18
#define NK_UI_APP_ICON_INSET 0.16
#define NK_UI_APP_ICON_CORNER_SAMPLES 16

typedef struct {
    double x;
    double y;
} NkUiIconPoint;

/* Each clip against one pixel edge adds at most one vertex. */
#define NK_UI_ICON_CLIP_POINTS (NK_UI_SHAPE_MAX_POINTS + 4u)

static unsigned nk_ui_icon_clip(const NkUiIconPoint *in, unsigned count, int axis,
                                double bound, int keep_above, NkUiIconPoint *out) {
    unsigned n = 0u;
    for (unsigned i = 0u; i < count; ++i) {
        NkUiIconPoint a = in[i];
        NkUiIconPoint b = in[(i + 1u) % count];
        double av = axis == 0 ? a.x : a.y;
        double bv = axis == 0 ? b.x : b.y;
        int a_in = keep_above ? av >= bound : av <= bound;
        int b_in = keep_above ? bv >= bound : bv <= bound;
        if (a_in) out[n++] = a;
        if (a_in != b_in) {
            double t = (bound - av) / (bv - av);
            NkUiIconPoint p = {a.x + t * (b.x - a.x), a.y + t * (b.y - a.y)};
            out[n++] = p;
        }
    }
    return n;
}

/* Exact area of the convex polygon inside pixel (px, py). */
static double nk_ui_icon_coverage(const NkUiIconPoint *poly, unsigned count, int px, int py) {
    NkUiIconPoint a[NK_UI_ICON_CLIP_POINTS];
    NkUiIconPoint b[NK_UI_ICON_CLIP_POINTS];
    unsigned n = nk_ui_icon_clip(poly, count, 0, (double)px, 1, a);
    if (n != 0u) n = nk_ui_icon_clip(a, n, 0, (double)(px + 1), 0, b);
    if (n != 0u) n = nk_ui_icon_clip(b, n, 1, (double)py, 1, a);
    if (n != 0u) n = nk_ui_icon_clip(a, n, 1, (double)(py + 1), 0, b);
    if (n < 3u) return 0.0;
    double total = 0.0;
    for (unsigned i = 0u; i < n; ++i) {
        NkUiIconPoint p = b[i];
        NkUiIconPoint q = b[(i + 1u) % n];
        total += p.x * q.y - q.x * p.y;
    }
    return (total < 0.0 ? -total : total) * 0.5;
}

static double nk_ui_icon_tile_coverage(int size, int px, int py) {
    double radius = size * NK_UI_APP_ICON_CORNER;
    int near_x = px < radius || px + 1 > size - radius;
    int near_y = py < radius || py + 1 > size - radius;
    if (!(near_x && near_y)) return 1.0;
    double cx = px < radius ? radius : size - radius;
    double cy = py < radius ? radius : size - radius;
    int inside = 0;
    for (int sy = 0; sy < NK_UI_APP_ICON_CORNER_SAMPLES; ++sy) {
        double y = py + (sy + 0.5) / NK_UI_APP_ICON_CORNER_SAMPLES;
        for (int sx = 0; sx < NK_UI_APP_ICON_CORNER_SAMPLES; ++sx) {
            double x = px + (sx + 0.5) / NK_UI_APP_ICON_CORNER_SAMPLES;
            double dx = (x < radius || x > size - radius) ? x - cx : 0.0;
            double dy = (y < radius || y > size - radius) ? y - cy : 0.0;
            if (dx * dx + dy * dy <= radius * radius) ++inside;
        }
    }
    return (double)inside / (NK_UI_APP_ICON_CORNER_SAMPLES * NK_UI_APP_ICON_CORNER_SAMPLES);
}

static unsigned char nk_ui_icon_byte(double value) {
    int v = (int)(value * 255.0 + 0.5);
    return (unsigned char)(v < 0 ? 0 : v > 255 ? 255 : v);
}

bool nk_ui_app_icon_rgba(int size, unsigned char *rgba, size_t stride) {
    if (rgba == NULL || size < NK_UI_APP_ICON_MIN || size > NK_UI_APP_ICON_MAX ||
        stride < (size_t)size * 4u) {
        return false;
    }
    const NkUiShapeArt *art = &g_n1_mark_art;
    NkUiIconPoint polys[sizeof(g_n1_mark) / sizeof(g_n1_mark[0])][NK_UI_SHAPE_MAX_POINTS];
    unsigned counts[sizeof(g_n1_mark) / sizeof(g_n1_mark[0])];
    double inset = size * NK_UI_APP_ICON_INSET;
    double extent = art->view_w > art->view_h ? art->view_w : art->view_h;
    double scale = (size - 2.0 * inset) / extent;
    for (size_t s = 0u; s < art->count; ++s) {
        const NkUiShape *shape = &art->shapes[s];
        NkUiIconPoint *poly = polys[s];
        if (shape->kind == NK_UI_SHAPE_RECT) {
            double x = shape->v[0], y = shape->v[1];
            double w = shape->v[2], h = shape->v[3];
            NkUiIconPoint corners[4] = {{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}};
            memcpy(poly, corners, sizeof(corners));
            counts[s] = 4u;
        } else {
            for (unsigned i = 0u; i < shape->count; ++i) {
                poly[i].x = shape->v[2u * i];
                poly[i].y = shape->v[2u * i + 1u];
            }
            counts[s] = shape->count;
        }
        for (unsigned i = 0u; i < counts[s]; ++i) {
            poly[i].x = inset + (poly[i].x - art->view_x) * scale;
            poly[i].y = inset + (poly[i].y - art->view_y) * scale;
        }
    }
    const double tile[3] = {((NK_UI_APP_ICON_TILE_RGB >> 16) & 0xFFu) / 255.0,
                            ((NK_UI_APP_ICON_TILE_RGB >> 8) & 0xFFu) / 255.0,
                            (NK_UI_APP_ICON_TILE_RGB & 0xFFu) / 255.0};
    for (int py = 0; py < size; ++py) {
        unsigned char *row = rgba + (size_t)py * stride;
        for (int px = 0; px < size; ++px) {
            double alpha = nk_ui_icon_tile_coverage(size, px, py);
            double c[3] = {tile[0] * alpha, tile[1] * alpha, tile[2] * alpha};
            for (size_t s = 0u; s < art->count; ++s) {
                double cover = nk_ui_icon_coverage(polys[s], counts[s], px, py);
                if (cover <= 0.0) continue;
                uint32_t fill = art->shapes[s].rgba;
                for (int k = 0; k < 3; ++k) {
                    double channel = ((fill >> (24 - 8 * k)) & 0xFFu) / 255.0;
                    c[k] = channel * cover + c[k] * (1.0 - cover);
                }
                alpha = cover + alpha * (1.0 - cover);
            }
            for (int k = 0; k < 3; ++k) {
                row[px * 4 + k] = nk_ui_icon_byte(alpha > 0.0 ? c[k] / alpha : c[k]);
            }
            row[px * 4 + 3] = nk_ui_icon_byte(alpha);
        }
    }
    return true;
}

const NkUiShapeArt *nk_ui_art_picture(NkUiArtKind kind) {
    switch (kind) {
    case NK_UI_ART_SHOWCASE_SCENE: return &g_showcase_scene_art;
    case NK_UI_ART_SHOWCASE_BREAKOUT: return &g_showcase_breakout_art;
    case NK_UI_ART_NONE:
    default: return NULL;
    }
}

uint32_t nk_ui_art_tint(const char *key) {
    static const uint32_t tints[] = {0x161C24FFu, 0x16324AFFu, 0x1A1F2EFFu, 0x12202AFFu};
    uint32_t hash = 2166136261u;
    if (key == NULL) {
        return tints[0];
    }
    while (*key != '\0') {
        hash ^= (unsigned char)*key++;
        hash *= 16777619u;
    }
    return tints[hash % (sizeof(tints) / sizeof(tints[0]))];
}

static uint32_t nk_ui_art_fill(NkUiArtKind art, const char *key) {
    if (art == NK_UI_ART_SHOWCASE_SCENE) return 0x0E1A2BFFu;
    if (art == NK_UI_ART_SHOWCASE_BREAKOUT) return 0x14101FFFu;
    return nk_ui_art_tint(key);
}

/* The art itself, centred in a growing area: the disc's own picture or icon
   when the host read them, else the project picture at `scale` of the area's
   height, else a labelled placeholder box. */
static void nk_ui_art_content(NkUi *ui, NkUiId id, NkUiArtKind art, const NkUiImage *icon,
                              const NkUiImage *disc_picture, float area_h, float scale,
                              const char *placeholder) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiShapeArt *picture = nk_ui_art_picture(art);
    NkUiLayout layout = nk_ui_row(nk_ui_grow(), nk_ui_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, id, &layout, NULL)) {
        return;
    }
    if ((icon != NULL && icon->rgba_pm != NULL) ||
        (disc_picture != NULL && disc_picture->rgba_pm != NULL)) {
        NkUiImageArt image;
        image.cover = disc_picture != NULL && disc_picture->rgba_pm != NULL ? disc_picture : NULL;
        image.contain = image.cover == NULL ? icon : NULL;
        image.contain_scale = scale;
        nk_ui_image_art(ui, nk_ui_child_id(id, 4u), nk_ui_grow(), nk_ui_grow(), &image);
    } else if (picture != NULL) {
        float h = area_h * scale;
        float w = h * picture->view_w / picture->view_h;
        nk_ui_shapes(ui, nk_ui_child_id(id, 1u), nk_ui_fixed(w), nk_ui_fixed(h), picture);
    } else if (area_h >= 54.0f || !nk_ui_bar_status(ui)->compact) {
        NkUiLayout box = nk_ui_row(nk_ui_fit(), nk_ui_fixed(54.0f), 0.0f);
        NkUiStyle style = nk_ui_fill(0u, theme->placeholder, 6.0f);
        nk_ui_pad(&box, 0.0f, 14.0f, 0.0f, 14.0f);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2u), &box, &style)) {
            nk_ui_text_role(ui, nk_ui_child_id(id, 3u), placeholder, NK_UI_TYPE_MICRO,
                            theme->muted);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* ---- Game card ------------------------------------------------------------------- */

float nk_ui_tile_body_height(float text_scale) {
    NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TILE_TITLE, 0);
    return 9 + NK_UI_TILE_TITLE_LINES * nk_ui_line_height_at(&title, text_scale);
}

static float tile_caption_room(NkUi *ui, const NkUiTileSpec *tile, float image) {
    if (tile->list) return tile->width - image - 12;
    return nk_ui_text_scale(ui) >= 1.5f ? tile->width : image;
}

static float tile_caption(NkUi *ui, NkUiId id, const NkUiTileSpec *tile, float room) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *name = tile->title && *tile->title ? tile->title : NK_UI_STR(SHARED_DISC_TILE_UNTITLED);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_TILE_TITLE, tile->muted_title ? theme->muted : theme->paper);
    const char *colon = strstr(name, ": ");
    char split[512];
    if (colon && !tile->list && nk_ui_text_scale(ui) <= 1.5f && strlen(name) < sizeof(split) &&
        nk_ui_text_width(ui, name, &text) > room) {
        strcpy(split, name);
        split[colon - name + 1] = '\n';
        name = split;
    }
    const char *wrapped = NULL;
    int lines = nk_ui_text_wrap(ui, name, &text, room, id ? &wrapped : NULL);
    float height = lines * nk_ui_line_height(ui, &text);
    if (id) nk_ui_text(ui, nk_ui_child_id(id, 6), wrapped, &text);
    if (tile->art_key) {
        NkUiTextStyle file = nk_ui_type(NK_UI_TYPE_CAPTION, theme->paper);
        height += nk_ui_line_height(ui, &file);
        if (id) nk_ui_text(ui, nk_ui_child_id(id, 10),
                           nk_ui_text_clamp(ui, tile->disc_id, &file, room, 1), &file);
    }
    return height;
}

float nk_ui_tile_caption_height(NkUi *ui, const NkUiTileSpec *tile) {
    float image = fminf(tile->width, floorf(tile->art_height * NK_UI_TILE_ASPECT));
    return tile_caption(ui, 0, tile, tile_caption_room(ui, tile, image));
}

bool nk_ui_tile(NkUi *ui, NkUiId id, const NkUiTileSpec *tile) {
    if (!ui || !tile) return false;
    const NkUiTheme *theme = nk_ui_theme(ui);
    float h = tile->art_height > 0 ? tile->art_height : floorf(tile->width / NK_UI_TILE_ASPECT);
    float width = fminf(tile->width, floorf(h * NK_UI_TILE_ASPECT));
    float height = tile->height > 0 ? tile->height : h + nk_ui_tile_body_height(nk_ui_text_scale(ui));
    NkUiLayout card = tile->list ? nk_ui_row(nk_ui_fixed(tile->width), nk_ui_fixed(height), 12)
                                 : nk_ui_column(nk_ui_fixed(tile->width), nk_ui_fixed(height), 0);
    if (!tile->list && (tile->solo || nk_ui_text_scale(ui) < 1.5f)) card.align_x = NK_UI_ALIGN_CENTER;
    nk_ui_register_button(ui, id, 0);
    NkUiStyle style = nk_ui_fill(nk_ui_pressed(ui, id) ? theme->pressed :
                                 nk_ui_hovered(ui, id) ? theme->surface_high : 0, 0, NK_UI_ICON_RADIUS);
    /* Clay has 200 transitions. An icon-only window can contain more tiles. */
    if (!tile->solo) nk_ui_ease_fills(&style);
    if (!nk_ui_begin_container(ui, id, &card, &style)) return false;
    if (nk_ui_button_focused(ui, id)) nk_ui_focus_ring(ui, id, NK_UI_ICON_RADIUS);
    nk_ui_access_set(ui, id, tile->title);
    nk_ui_access_add(ui, id, tile->status_word);
    nk_ui_access_add(ui, id, tile->note_badge);
    nk_ui_access_add(ui, id, tile->badge_right);
    nk_ui_access_add(ui, id, tile->badge);
    nk_ui_access_add(ui, id, tile->disc_id);
    NkUiLayout image = nk_ui_column(nk_ui_fixed(width), nk_ui_fixed(h), 0);
    image.align_x = image.align_y = NK_UI_ALIGN_CENTER;
    if (!tile->icon && tile->art == NK_UI_ART_NONE) {
        image.padding_bottom = tile->note_badge ? nk_ui_chip_height(ui, NK_UI_BADGE_HEIGHT,
                               NK_UI_TYPE_MICRO) : tile->needs_setup && !tile->building ? 21 : 0;
    }
    style = nk_ui_fill(tile->icon ? 0 : nk_ui_art_fill(tile->art, tile->art_key ?
                       tile->art_key : tile->disc_id), 0, NK_UI_ICON_RADIUS);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1), &image, &style)) {
        if (tile->icon) {
            nk_ui_disc_icon(ui, nk_ui_child_id(id, 3), width, h, tile->icon,
                            tile->grey, tile->building ? tile->percent : 0);
        } else if (tile->art != NK_UI_ART_NONE) {
            nk_ui_art_content(ui, nk_ui_child_id(id, 3), tile->art, NULL, NULL, h, .9f, NULL);
        } else if (tile->title) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_TILE_TITLE, theme->paper);
            text.center = true;
            float room = h - image.padding_bottom;
            int lines = (int)fmaxf(1, fminf(3, floorf(room / nk_ui_line_height(ui, &text))));
            nk_ui_text(ui, nk_ui_child_id(id, 3),
                       nk_ui_text_clamp(ui, tile->title, &text, width - NK_UI_SPACE_1, lines), &text);
        }
        if (tile->mark.count) {
            NkUiLayout corner = nk_ui_row(nk_ui_fixed(width), nk_ui_fixed(h), 0);
            corner.align_x = NK_UI_ALIGN_END;
            corner.align_y = NK_UI_ALIGN_START;
            if (nk_ui_begin_decoration(ui, nk_ui_child_id(id, 19), &corner)) {
                NkUiLayout badge = nk_ui_row(nk_ui_fixed(24), nk_ui_fixed(24), 0);
                badge.align_x = badge.align_y = NK_UI_ALIGN_CENTER;
                style = nk_ui_fill(theme->art_scrim, 0, NK_UI_RADIUS_CONTROL);
                if (nk_ui_begin_container(ui, nk_ui_child_id(id, 18), &badge, &style)) {
                    nk_ui_symbol(ui, nk_ui_child_id(id, 20), &tile->mark, 18, theme->paper);
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
        }
        if (tile->note_badge || (tile->needs_setup && !tile->building)) {
            NkUiLayout tags = nk_ui_row(nk_ui_fixed(width), nk_ui_fixed(h), 3);
            tags.align_y = NK_UI_ALIGN_END;
            if (nk_ui_begin_decoration(ui, nk_ui_child_id(id, 11), &tags)) {
                if (tile->note_badge) {
                    nk_ui_badge(ui, nk_ui_child_id(id, 14), tile->note_badge);
                    if (tile->badge_right && nk_ui_badge_width(ui, tile->note_badge) + 3 +
                        nk_ui_badge_width(ui, tile->badge_right) <= width)
                        nk_ui_badge(ui, nk_ui_child_id(id, 13), tile->badge_right);
                } else {
                    static const NkUiShape box[] = {
                        {NK_UI_SHAPE_POLY, 0xffffffff, 0, 4, {1,4,7,1,13,4,7,7}},
                        {NK_UI_SHAPE_POLY, 0xffffffff, 0, 4, {1,5,6.5f,8,6.5f,14,1,11}},
                        {NK_UI_SHAPE_POLY, 0xffffffff, 0, 4, {13,5,7.5f,8,7.5f,14,13,11}}
                    };
                    static const NkUiShapeArt parcel = {0,0,14,14,box,3};
                    NkUiLayout badge = nk_ui_row(nk_ui_fixed(27), nk_ui_fixed(21), 0);
                    badge.align_x = badge.align_y = NK_UI_ALIGN_CENTER;
                    style = nk_ui_fill(theme->art_scrim, 0, 6);
                    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2), &badge, &style)) {
                        nk_ui_symbol(ui, nk_ui_child_id(id, 12), &parcel, 13, theme->paper);
                        nk_ui_end_container(ui);
                    }
                }
                nk_ui_end_container(ui);
            }
        }
        nk_ui_end_container(ui);
    }
    float room = tile_caption_room(ui, tile, width);
    if (!tile->list && tile->building) {
        int percent = tile->percent < 0 ? 0 : tile->percent > 100 ? 100 : tile->percent;
        nk_ui_spacer(ui, nk_ui_child_id(id, 15), nk_ui_fixed(1), nk_ui_fixed(2));
        NkUiLayout rail = nk_ui_row(nk_ui_fixed(width), nk_ui_fixed(3), 0);
        style = nk_ui_fill(NK_UI_SETUP_RAIL, 0, 2);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 16), &rail, &style)) {
            rail.width = nk_ui_fixed(width * percent / 100);
            style.fill_rgba = theme->accent_dark;
            if (percent && nk_ui_begin_container(ui, nk_ui_child_id(id, 17), &rail, &style))
                nk_ui_end_container(ui);
            nk_ui_end_container(ui);
        }
    }
    NkUiLayout body = nk_ui_column(nk_ui_fixed(room), nk_ui_fit(), 0);
    if (!tile->list) body.padding_top = tile->building ? 3 : 8;
    if (!tile->solo && nk_ui_begin_container(ui, nk_ui_child_id(id, 4), &body, NULL)) {
        tile_caption(ui, id, tile, room);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return nk_ui_take_activation(ui, id);
}

void nk_ui_hero(NkUi *ui, NkUiId id, NkUiArtKind art, const char *art_key,
                const NkUiImage *icon, const NkUiImage *picture,
                float width, const char *caption, const char *size_note) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    float height = (float)(int)(width * NK_UI_HERO_ASPECT + 0.5f);
    float caption_h = nk_ui_chip_height(ui, NK_UI_BADGE_HEIGHT, NK_UI_TYPE_MICRO);
    NkUiLayout layout = nk_ui_column(nk_ui_fixed(width), nk_ui_fixed(height), NK_UI_SPACE_2);
    NkUiStyle style = nk_ui_fill(nk_ui_art_fill(art, art_key), 0u, NK_UI_RADIUS_TILE);
    nk_ui_pad(&layout, NK_UI_SPACE_3, NK_UI_SPACE_3, NK_UI_SPACE_3, NK_UI_SPACE_3);
    if (!nk_ui_begin_container(ui, id, &layout, &style)) {
        return;
    }
    nk_ui_art_content(ui, nk_ui_child_id(id, 1u), art, icon, picture,
                      height - NK_UI_SPACE_3 * 2.0f - caption_h - NK_UI_SPACE_2,
                      0.78f, NK_UI_STR(SHARED_DISC_ART_PLACEHOLDER));
    layout = nk_ui_row(nk_ui_grow(), nk_ui_fixed(caption_h), NK_UI_SPACE_2);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2u), &layout, NULL)) {
        if (caption != NULL && caption[0] != '\0') {
            nk_ui_badge(ui, nk_ui_child_id(id, 3u), caption);
        }
        nk_ui_spacer(ui, nk_ui_child_id(id, 4u), nk_ui_grow(), nk_ui_fixed(1.0f));
        NkUiTextStyle note = nk_ui_type(NK_UI_TYPE_MICRO, 0u);
        if (size_note != NULL && size_note[0] != '\0' &&
            (!nk_ui_bar_status(ui)->compact || !caption || nk_ui_badge_width(ui, caption) + nk_ui_text_width(ui, size_note, &note) +
                         2 * (NK_UI_SPACE_3 + NK_UI_SPACE_2) <= width)) {
            nk_ui_text_role(ui, nk_ui_child_id(id, 5u), size_note, NK_UI_TYPE_MICRO,
                            theme->art_label);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* ---- Bars -------------------------------------------------------------------------- */

static int section_tabs(NkUi *ui, NkUiId id, const NkUiSection *sections, size_t count,
                        float height, NkUiTypeRole role, float pad) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_grow(), nk_ui_fixed(height), NK_UI_SPACE_1);
    NkUiId sections_id = nk_ui_child_id(id, 4u);
    size_t i;
    int chosen = -1;
    int active = -1;
    layout.align_y = NK_UI_ALIGN_START;
    if (!nk_ui_begin_container(ui, sections_id, &layout, NULL)) return -1;
    for (i = 0u; sections != NULL && i < count; ++i) {
        NkUiLayout tab = nk_ui_column(nk_ui_fit(), nk_ui_grow(), 0.0f);
        NkUiId tab_id = nk_ui_child_id(id, 16u + (uint32_t)i * 4u);
        NkUiId label_id = sections[i].id != 0u ? sections[i].id : nk_ui_child_id(tab_id, 2u);
        NkUiStyle label_style;
        bool focused = false;
        bool hovered = false;
        tab.align_x = NK_UI_ALIGN_CENTER;
        if (sections[i].active) active = (int)i;
        memset(&label_style, 0, sizeof(label_style));
        label_style.corner_radius = NK_UI_RADIUS_CONTROL;
        if (sections[i].id != 0u) {
            nk_ui_register_button_between(ui, label_id, NK_UI_BUTTON_NOT_DEFAULT, 0u,
                                          sections[i].down);
            /* Scrolling content can lie behind the strip. Stay on the
               tabs while there is a neighbour in that direction. */
            nk_ui_focus_beside(ui, label_id, i ? sections[i - 1].id : 0,
                               i + 1 < count ? sections[i + 1].id : 0);
            focused = nk_ui_button_focused(ui, label_id);
            hovered = nk_ui_hovered(ui, label_id);
            label_style.fill_rgba = nk_ui_pressed(ui, label_id) ? theme->pressed :
                                    focused || hovered ? theme->surface_high : 0u;
            nk_ui_ease_fills(&label_style);
            nk_ui_access_tab(ui, label_id, sections[i].active);
            nk_ui_access_set(ui, label_id, sections[i].label);
        }
        if (!nk_ui_begin_container(ui, tab_id, &tab, NULL)) continue;
        nk_ui_spacer(ui, nk_ui_child_id(tab_id, 1u), nk_ui_fixed(1.0f), nk_ui_grow());
        {
            NkUiTextStyle text = nk_ui_type(role,
                                            sections[i].active || focused || hovered
                                                ? theme->paper : theme->muted);
            NkUiLayout label = nk_ui_row(nk_ui_fit(),
                                         nk_ui_fixed(nk_ui_line_box(ui, 34.0f, &text)), 0.0f);
            nk_ui_pad(&label, 0.0f, pad, 0.0f, pad);
            label.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, label_id, &label, &label_style)) {
                if (focused) nk_ui_focus_ring(ui, label_id, NK_UI_RADIUS_CONTROL);
                if (sections[i].id != 0u && nk_ui_take_activation(ui, label_id)) {
                    chosen = (int)i;
                }
                nk_ui_text(ui, nk_ui_child_id(tab_id, 3u),
                           sections[i].label, &text);
                nk_ui_end_container(ui);
            }
        }
        nk_ui_spacer(ui, nk_ui_child_id(tab_id, 4u), nk_ui_fixed(1.0f), nk_ui_grow());
        {
            NkUiLayout rule = nk_ui_row(nk_ui_grow(), nk_ui_fixed(3.0f), 0.0f);
            if (nk_ui_begin_container(ui, nk_ui_child_id(tab_id, 5u), &rule, NULL)) {
                if (sections[i].active) {
                    NkUiLayout bar = nk_ui_row(nk_ui_grow(), nk_ui_grow(), 0.0f);
                    NkUiStyle fill = nk_ui_fill(theme->accent_dark, 0u, 0.0f);
                    fill.transition = NK_UI_TRANSITION_BOX;
                    fill.transition_s = (float)NK_UI_MOTION_BASE;
                    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 9u), &bar, &fill)) {
                        nk_ui_end_container(ui);
                    }
                }
                nk_ui_end_container(ui);
            }
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    if (chosen < 0 && active >= 0) {
        NkUiNavDir dir = NK_UI_DIR_NONE;
        if (nk_ui_take_event(ui, NK_UI_EV_TAB, &dir)) {
            int step = dir == NK_UI_DIR_LEFT ? -1 : 1;
            int next = active + step;
            while (next >= 0 && next < (int)count && sections[next].id == 0u) next += step;
            if (next >= 0 && next < (int)count) chosen = next;
        }
    }
    return chosen;
}

int nk_ui_section_tabs(NkUi *ui, NkUiId id, const NkUiSection *sections, size_t count,
                       float height) {
    return section_tabs(ui, id, sections, count, height, NK_UI_TYPE_LABEL,
                        nk_ui_bar_status(ui)->compact ? NK_UI_SPACE_1 : NK_UI_SPACE_3);
}

/* The input chip names the pad the way a player would: by the family its button
   labels follow, never by the glyph set's internal name. */
const char *nk_ui_input_label(NkUiPromptStyle style) {
    switch (style) {
    case NK_UI_PROMPT_KEYCAPS: return NK_UI_STR(SHARED_INPUT_KEYBOARD_MOUSE);
    case NK_UI_PROMPT_LETTERS_A_SOUTH: return NK_UI_STR(SHARED_INPUT_XBOX_CONTROLLER);
    case NK_UI_PROMPT_LETTERS_A_EAST: return NK_UI_STR(SHARED_INPUT_NINTENDO_CONTROLLER);
    case NK_UI_PROMPT_SHAPES: return NK_UI_STR(SHARED_INPUT_PLAYSTATION_CONTROLLER);
    case NK_UI_PROMPT_NEUTRAL:
    default: return NK_UI_STR(SHARED_INPUT_CONTROLLER);
    }
}

const char *nk_ui_input_chip_label(const NkUi *ui) {
    return nk_ui_touch_input(ui) ? NK_UI_STR(SHARED_INPUT_TOUCH)
                                 : nk_ui_input_label(nk_ui_prompt_style(ui));
}

/* In touch mode a prompt is a button to tap, except Confirm and Move: a tap on the
   control itself is its confirm, and touch moves no focus. */
static bool nk_ui_prompt_tappable(NkUiPromptAction action) {
    return action != NK_UI_PROMPT_ACT_CONFIRM && action != NK_UI_PROMPT_ACT_MOVE;
}

void nk_ui_bar_build(NkUi *ui, NkUiBarStatus *bar, const char *percent) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiId id = bar->build;
    NkUiLayout row = nk_ui_row(nk_ui_fit(), nk_ui_fixed(NK_UI_CONTROL_HEIGHT), 10);
    row.width.min = NK_UI_CONTROL_HEIGHT;
    row.align_x = NK_UI_ALIGN_CENTER;
    NkUiShapeArt art = {0, 0, 28, 28, bar->ring, sizeof(bar->ring) / sizeof(bar->ring[0])};
    nk_ui_register_button(ui, id, NK_UI_BUTTON_NOT_DEFAULT);
    if (!nk_ui_begin_container(ui, id, &row, NULL)) return;
    bar->open_queue = nk_ui_take_activation(ui, id);
    nk_ui_access_set(ui, id, NK_UI_STR(LIBRARY_QUEUE));
    if (*percent) nk_ui_access_add(ui, id, percent);
    if (nk_ui_button_focused(ui, id)) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    for (size_t i = 0; i < art.count; ++i) {
        float angle = 6.2831853f * i / art.count;
        bool lit = bar->progress >= 0 && i * 100 < (size_t)bar->progress * art.count;
        bar->ring[i] = (NkUiShape){NK_UI_SHAPE_CIRCLE, lit ? theme->accent_dark : theme->line_strong,
                                   0, 0, {14 + 12 * sinf(angle), 14 - 12 * cosf(angle), 2}};
    }
    nk_ui_shapes(ui, nk_ui_child_id(id, 1), nk_ui_fixed(20), nk_ui_fixed(20), &art);
    if (*percent) {
        NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_BODY, theme->accent_dark);
        label.font = NK_UI_FONT_BODY_SEMIBOLD;
        nk_ui_text(ui, nk_ui_child_id(id, 2), percent, &label);
    }
    nk_ui_end_container(ui);
}

static void bar_battery(NkUi *ui, NkUiId id, NkUiBarStatus *bar, const char *percent) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = nk_ui_row(nk_ui_fit(), nk_ui_fit(), NK_UI_SPACE_1);
    if (!nk_ui_begin_container(ui, id, &row, NULL)) return;
    uint32_t ink = bar->charging ? theme->ready : theme->paper;
    NkUiShapeArt art = {0, 0, 28, 16, bar->cell, 3};
    bar->cell[0] = (NkUiShape){NK_UI_SHAPE_RECT, ink, 3, 0, {0, 0, 24, 16}};
    bar->cell[1] = (NkUiShape){NK_UI_SHAPE_RECT, ink, 1, 0, {25, 5, 3, 6}};
    bar->cell[2] = (NkUiShape){NK_UI_SHAPE_RECT, theme->surface, 1, 0, {2, 2, 20, 12}};
    if (bar->charging) {
        bar->cell[art.count++] = (NkUiShape){NK_UI_SHAPE_POLY, ink, 0, 3, {14, 2, 8, 9, 13, 9}};
        bar->cell[art.count++] = (NkUiShape){NK_UI_SHAPE_POLY, ink, 0, 3, {10, 14, 16, 7, 11, 7}};
    } else if (bar->charge > 0) {
        bar->cell[art.count++] = (NkUiShape){NK_UI_SHAPE_RECT, ink, 0, 0, {3, 3, 18 * bar->charge / 100.0f, 10}};
    }
    nk_ui_shapes(ui, nk_ui_child_id(id, 1), nk_ui_fixed(28), nk_ui_fixed(16), &art);
    if (*percent) nk_ui_text_role(ui, nk_ui_child_id(id, 2), percent, NK_UI_TYPE_LABEL_L, theme->paper);
    nk_ui_end_container(ui);
}

int nk_ui_top_bar(NkUi *ui, NkUiId id, const NkUiSection *sections, size_t count,
                  const char *input_label, bool input_active) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_grow(), nk_ui_fixed(NK_UI_TOP_BAR_HEIGHT - 1.0f),
                                  NK_UI_SPACE_6);
    NkUiBarStatus *bar = nk_ui_bar_status(ui);
    bool wide = nk_ui_layout_width(ui) >= 1200;
    bool name = true, clock = bar->compact && bar->clock[0];
    float mark = 28, pad = NK_UI_SPACE_3;
    NkUiTypeRole tab = NK_UI_TYPE_LABEL, brand = NK_UI_TYPE_WORDMARK;
    char build[16] = "", battery[16] = "";
    if (bar->build && bar->progress >= 0)
        snprintf(build, sizeof(build), NK_UI_STR(ADAPTER_INTERFACE_SIZE_PERCENT), bar->progress);
    if (bar->compact) {
        tab = wide ? NK_UI_TYPE_TAB_WIDE : NK_UI_TYPE_TAB;
        brand = wide ? NK_UI_TYPE_BRAND_WIDE : NK_UI_TYPE_BRAND;
        mark = wide ? 34 : 30;
        pad = wide ? 26 : 22;
        layout.gap = NK_UI_SPACE_4;
        NkUiTextStyle label = nk_ui_type(tab, 0), word = nk_ui_type(brand, 0);
        NkUiTextStyle number = nk_ui_type(NK_UI_TYPE_LABEL_L, 0);
        float room = nk_ui_layout_width(ui) - 2 * NK_UI_GUTTER - mark - layout.gap;
        for (size_t i = 0; i < count; ++i)
            room -= ceilf(nk_ui_text_width(ui, sections[i].label, &label)) +
                    2 * pad + (i ? NK_UI_SPACE_1 : 0);
        if (bar->build) room -= layout.gap + 28 + NK_UI_SPACE_1 + nk_ui_text_width(ui, build, &number);
        if (bar->battery) {
            room -= layout.gap + 28;
            if (bar->charge >= 0)
                snprintf(battery, sizeof(battery), NK_UI_STR(ADAPTER_INTERFACE_SIZE_PERCENT), bar->charge);
        }
        float charge = *battery ? NK_UI_SPACE_1 + ceilf(nk_ui_text_width(ui, battery, &number)) : 0;
        float time = clock ? layout.gap + ceilf(nk_ui_text_width(ui, bar->clock, &number)) : 0;
        name = room >= charge + time + NK_UI_SPACE_3 +
                       ceilf(nk_ui_text_width(ui, NK_UI_STR(SHARED_LAUNCHER_WORDMARK), &word));
        if (room < charge + time) clock = false;
        if (room < charge) battery[0] = 0;
        if (room < 0 && count) {
            pad = floorf(pad + room / (2 * count));
            if (pad < 0) {
                tab = NK_UI_TYPE_LABEL;
                pad = NK_UI_SPACE_1;
            }
        }
    }
    nk_ui_pad(&layout, 0.0f, NK_UI_GUTTER, 0.0f, NK_UI_GUTTER);
    if (!nk_ui_begin_container(ui, id, &layout, NULL)) {
        return -1;
    }
    /* Brand: the N1 mark and the wordmark. */
    layout = nk_ui_row(nk_ui_fit(), nk_ui_fit(), NK_UI_SPACE_3);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1u), &layout, NULL)) {
        nk_ui_shapes(ui, nk_ui_child_id(id, 2u), nk_ui_fixed(mark), nk_ui_fixed(mark),
                     nk_ui_art_n1_mark());
        if (name) nk_ui_text_role(ui, nk_ui_child_id(id, 3u), NK_UI_STR(SHARED_LAUNCHER_WORDMARK),
                                  brand, theme->paper);
        nk_ui_end_container(ui);
    }
    int chosen = section_tabs(ui, id, sections, count, NK_UI_TOP_BAR_HEIGHT - 1.0f, tab, pad);
    if (bar->build) nk_ui_bar_build(ui, bar, build);
    if (bar->compact && (bar->battery || clock)) {
        layout = nk_ui_row(nk_ui_fit(), nk_ui_fit(), NK_UI_SPACE_4);
        nk_ui_pad(&layout, 0.0f, 0.0f, 3.0f, 0.0f); /* level with the tabs, which stand on their line */
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 12), &layout, NULL)) {
            if (bar->battery) bar_battery(ui, nk_ui_child_id(id, 10), bar, battery);
            if (clock) nk_ui_text_role(ui, nk_ui_child_id(id, 11), bar->clock, NK_UI_TYPE_LABEL_L, theme->paper);
            nk_ui_end_container(ui);
        }
    }
    if (!bar->compact && input_label && *input_label) {
        NkUiTextStyle input = nk_ui_type(NK_UI_TYPE_LABEL, input_active ? theme->paper : theme->muted);
        nk_ui_text(ui, nk_ui_child_id(id, 7u), input_label, &input);
    }
    nk_ui_end_container(ui);
    nk_ui_divider(ui, nk_ui_child_id(id, 8u), true);
    return chosen;
}

/* The room the prompt bar's hint has: the window less its gutters and the prompts. */
static float nk_ui_prompt_hint_room(NkUi *ui, const NkUiPromptItem *items, size_t count) {
    NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    const bool touch = nk_ui_touch_input(ui);
    const uint32_t tap_flags = NK_UI_BUTTON_NOT_DEFAULT | NK_UI_BUTTON_POINTER_ONLY;
    float room = nk_ui_layout_width(ui) - 2.0f * NK_UI_GUTTER;
    bool first = true;
    size_t i;
    for (i = 0; items != NULL && i < count; ++i) {
        if (touch && !nk_ui_prompt_tappable(items[i].action)) continue;
        room -= (first ? NK_UI_SPACE_5 : 18.0f) +
                (touch ? nk_ui_button_width(ui, items[i].label, tap_flags)
                       : nk_ui_prompt_glyph_size(ui, items[i].action, NK_UI_GLYPH_SIZE) +
                             NK_UI_SPACE_2 +
                             nk_ui_text_width(ui, items[i].label, &label));
        first = false;
    }
    return room > 1.0f ? room : 1.0f;
}

bool nk_ui_prompt_bar_hint_fits(NkUi *ui, const char *hint, const NkUiPromptItem *items,
                                size_t count) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, 0u);
    if (ui == NULL || hint == NULL || hint[0] == '\0') return true;
    text.wrap = false;
    return nk_ui_text_width(ui, hint, &text) <= nk_ui_prompt_hint_room(ui, items, count);
}

void nk_ui_prompt_bar(NkUi *ui, NkUiId id, const char *hint,
                      const NkUiPromptItem *items, size_t count) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout layout = nk_ui_row(nk_ui_grow(), nk_ui_fixed(NK_UI_PROMPT_BAR_HEIGHT - 1.0f),
                                  NK_UI_SPACE_5);
    NkUiStyle style = nk_ui_fill(theme->surface_raised, 0u, 0.0f);
    const bool touch = nk_ui_touch_input(ui);
    const uint32_t tap_flags = NK_UI_BUTTON_NOT_DEFAULT | NK_UI_BUTTON_POINTER_ONLY;
    size_t i;
    nk_ui_divider(ui, nk_ui_child_id(id, 1u), true);
    nk_ui_pad(&layout, 0.0f, NK_UI_GUTTER, 0.0f, NK_UI_GUTTER);
    if (!nk_ui_begin_container(ui, id, &layout, &style)) {
        return;
    }
    {
        NkUiLayout hint_box = nk_ui_row(nk_ui_grow(), nk_ui_fit(), 0.0f);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2u), &hint_box, NULL)) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            text.wrap = false;
            if (hint != NULL && hint[0] != '\0') {
                /* The hint is one line in the room the prompts leave across the
                   window; at a larger text size it ends in an ellipsis there
                   instead of running under them. */
                nk_ui_text(ui, nk_ui_child_id(id, 3u),
                           nk_ui_text_clamp(ui, hint, &text,
                                            nk_ui_prompt_hint_room(ui, items, count), 1),
                           &text);
            }
            nk_ui_end_container(ui);
        }
    }
    layout = nk_ui_row(nk_ui_fit(), nk_ui_fit(), 18.0f);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 4u), &layout, NULL)) {
        for (i = 0; items != NULL && i < count; ++i) {
            NkUiId item = nk_ui_child_id(id, 16u + (uint32_t)i * 4u);
            NkUiLayout row = nk_ui_row(nk_ui_fit(), nk_ui_fit(), NK_UI_SPACE_2);
            if (touch) {
                if (nk_ui_prompt_tappable(items[i].action) &&
                    nk_ui_button(ui, item, items[i].label, tap_flags)) {
                    nk_ui_prompt_tap(ui, items[i].action);
                }
                continue;
            }
            if (!nk_ui_begin_container(ui, item, &row, NULL)) {
                continue;
            }
            nk_ui_prompt_glyph(ui, nk_ui_child_id(item, 1u), items[i].action,
                               NK_UI_GLYPH_SIZE);
            nk_ui_text_role(ui, nk_ui_child_id(item, 2u), items[i].label,
                            NK_UI_TYPE_LABEL, theme->paper);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* ---- Dialogs and progress ------------------------------------------------------ */

bool nk_ui_dialog_begin(NkUi *ui, NkUiId id, float width) {
    return nk_ui_dialog_begin_scroll(ui, id, width, 0.0f);
}

NkUiDialogSpace nk_ui_dialog_space(float max_height) {
    static const NkUiDialogSpace usual = {NK_UI_DIALOG_PAD_TOP, NK_UI_DIALOG_PAD_BOTTOM,
                                          NK_UI_DIALOG_GAP};
    static const NkUiDialogSpace tight = {14.0f, 12.0f, NK_UI_FOCUS_RING_OUTSET};
    return max_height > 0.0f && max_height < NK_UI_DIALOG_TIGHT_BELOW ? tight : usual;
}

bool nk_ui_dialog_begin_scroll(NkUi *ui, NkUiId id, float width, float max_height) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiDialogSpace space = nk_ui_dialog_space(max_height);
    NkUiLayout layout = nk_ui_column(nk_ui_fixed(width), nk_ui_fit(), space.gap);
    NkUiStyle style = nk_ui_fill(theme->surface_raised, theme->line_strong, NK_UI_RADIUS_DIALOG);
    nk_ui_pad(&layout, space.top, NK_UI_DIALOG_PAD_RIGHT, space.bottom, NK_UI_DIALOG_PAD_LEFT);
    if (max_height > 0.0f) {
        layout.height.max = max_height;
        layout.scroll = true;
        layout.scroll_bar = true;
    }
    return nk_ui_begin_modal(ui, id, &layout, &style);
}

/* The part of the gap between a card's text and its foot that scrolls with the text: room for
   the ring of a control that ends it. The rest is the foot's, so text the edge cuts keeps off
   the buttons. */
#define DIALOG_FOOT_GAP_IN NK_UI_FOCUS_RING_OUTSET

bool nk_ui_dialog_begin_footed(NkUi *ui, NkUiId id, NkUiId body, float width, float max_height) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout card = nk_ui_column(nk_ui_fixed(width), nk_ui_fit(), 0.0f);
    const NkUiDialogSpace space = nk_ui_text_scale(ui) > 1.5f
        ? (NkUiDialogSpace){10, 10, NK_UI_FOCUS_RING_OUTSET} : nk_ui_dialog_space(max_height);
    NkUiLayout layout = nk_ui_column(nk_ui_grow(), nk_ui_fit(), space.gap);
    NkUiStyle style = nk_ui_fill(theme->surface_raised, theme->line_strong, NK_UI_RADIUS_DIALOG);
    card.height.max = max_height;
    if (!nk_ui_begin_modal(ui, id, &card, &style)) {
        return false;
    }
    nk_ui_pad(&layout, space.top, NK_UI_DIALOG_PAD_RIGHT, DIALOG_FOOT_GAP_IN,
              NK_UI_DIALOG_PAD_LEFT);
    layout.scroll = true;
    layout.scroll_bar = true;
    if (!nk_ui_begin_container(ui, body, &layout, NULL)) {
        nk_ui_end_container(ui);
        return false;
    }
    return true;
}

bool nk_ui_dialog_foot(NkUi *ui, NkUiId id, float max_height) {
    const NkUiDialogSpace space = nk_ui_text_scale(ui) > 1.5f
        ? (NkUiDialogSpace){10, 10, NK_UI_FOCUS_RING_OUTSET} : nk_ui_dialog_space(max_height);
    NkUiLayout layout = nk_ui_column(nk_ui_grow(), nk_ui_fit(), space.gap);
    nk_ui_end_container(ui); /* the body */
    nk_ui_pad(&layout, space.gap - DIALOG_FOOT_GAP_IN, NK_UI_DIALOG_PAD_RIGHT, space.bottom,
              NK_UI_DIALOG_PAD_LEFT);
    return nk_ui_begin_container(ui, id, &layout, NULL);
}

float nk_ui_progress_sweep_offset(float travel, double phase_s) {
    /* Out and back every 2.4 s, eased at both ends, so the segment never
       jumps from the right edge to the left. */
    double cycle;
    double t;
    double tri;
    if (!(travel > 0.0f) || !(phase_s > 0.0)) return 0.0f;
    cycle = phase_s / 2.4;
    t = cycle - (double)(long long)cycle;
    tri = t < 0.5 ? t * 2.0 : (1.0 - t) * 2.0;
    return (float)(tri * tri * (3.0 - 2.0 * tri)) * travel;
}

void nk_ui_progress_bar(NkUi *ui, NkUiId id, float width, float fraction, double phase_s) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout track = nk_ui_row(nk_ui_fixed(width), nk_ui_fixed(6.0f), 0.0f);
    NkUiStyle rest = nk_ui_fill(theme->line_strong, 0u, 3.0f);
    float start = 0.0f;
    float span;
    track.align_y = NK_UI_ALIGN_START;
    if (!nk_ui_begin_container(ui, id, &track, &rest)) {
        return;
    }
    if (fraction >= 0.0f) {
        span = width * (fraction > 1.0f ? 1.0f : fraction);
    } else {
        span = width * 0.32f;
        start = nk_ui_progress_sweep_offset(width - span, phase_s);
    }
    if (start > 0.0f) {
        nk_ui_spacer(ui, nk_ui_child_id(id, 1u), nk_ui_fixed(start), nk_ui_fixed(6.0f));
    }
    if (span > 0.0f) {
        NkUiLayout fill = nk_ui_row(nk_ui_fixed(span), nk_ui_fixed(6.0f), 0.0f);
        NkUiStyle accent = nk_ui_fill(theme->accent_dark, 0u, 3.0f);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2u), &fill, &accent)) {
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}
