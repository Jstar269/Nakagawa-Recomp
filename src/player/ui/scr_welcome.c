/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "scr_shared.h"

#include <math.h>

#define WELCOME_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_WELCOME, (offset))
#define WELCOME_MARK WELCOME_ID(0x000002u)
#define WELCOME_ID_ROW WELCOME_ID(0x000008u)
#define WELCOME_ID_ROW_SPAN 4u
#define WELCOME_ID_CHOICE WELCOME_ID(0x000010u)
#define WELCOME_ID_CHOICE_SPAN 4u

PlayerOpening player_ui_start(bool direct, bool named, bool window, bool games, bool saved,
                              bool nickname) {
    PlayerOpening opening = {0};
    opening.start = window && !direct && !named;
    opening.welcome = opening.start && !games && !saved && !nickname;
    return opening;
}

bool player_ui_skip_start(PlayerOpening *opening) {
    if (!opening->start) return false;
    opening->start = false;
    return true;
}

/* Invert the time coordinate of cubic-bezier(a,0,b,1). */
static float ease(double time, float a, float b) {
    if (time <= 0 || time >= 1) return time <= 0 ? 0 : 1;
    float lo = 0, hi = 1;
    while (hi - lo > 0.000001f) {
        float t = (lo + hi) / 2, u = 1 - t;
        float x = t * (3 * u * (u * a + t * b) + t * t);
        if (x < time) lo = t;
        else hi = t;
    }
    return hi * hi * (3 - 2 * hi);
}

static NkUiRect mark_box(float w, float h, bool start) {
    float size = h * (start ? 0.26f : 0.21f);
    return (NkUiRect){(w - size) / 2, h * (start ? 0.46f : 0.26f) - size / 2, size, size};
}

void player_ui_opening_frame(PlayerOpening *o, NkUi *ui, NkUiScale scale, double now,
                             bool reduce, int destination) {
    float w = scale.logical_w, h = scale.logical_h;
    double tick = floor(now / NK_UI_MOTION_WAVE_FRAME);
    if (destination != PLAYER_OPEN_LIBRARY) o->start = false;
    if (o->start && !o->loading && (reduce || (o->drawn && now >= o->since + 1.0)))
        o->start = false;
    int page = o->start ? PLAYER_OPEN_START :
               o->welcome && destination == PLAYER_OPEN_LIBRARY ? PLAYER_OPEN_WELCOME : destination;
    bool change = o->drawn && o->page != page;
    if (change || !o->drawn) {
        o->from = o->page;
        o->page = page;
        o->since = now;
        o->moving = change && page != PLAYER_OPEN_OTHER &&
            (o->from == PLAYER_OPEN_START || o->from == PLAYER_OPEN_WELCOME ||
             o->from >= PLAYER_OPEN_SETUP);
    }
    float target = page == PLAYER_OPEN_WELCOME || (page == PLAYER_OPEN_START && o->welcome);
    if (page >= PLAYER_OPEN_SETUP)
        target = 1 - (float)(player_ui_wizard_chip(page - PLAYER_OPEN_SETUP) + 1) /
                         PLAYER_UI_WIZARD_ROUTE_STEPS;
    if (!o->drawn || reduce) o->level = target;
    else if (!change && tick > o->tick && o->level != target) {
        o->level = target + (o->level - target) * powf(0.93f, (float)(tick - o->tick));
        if (fabsf(o->level - target) < 0.00001f) o->level = target;
    }
    o->tick = tick;
    o->drawn = true;
    bool steps = o->from >= PLAYER_OPEN_SETUP;
    double duration = steps ? (page == PLAYER_OPEN_LIBRARY ? 0.45 : 0.6) : 0.65;
    if (reduce || now >= o->since + duration) o->moving = false;
    NkUiPage in = {0, 0, 1, 1, 0, 0}, out = in;
    float glide = 1;
    bool start = o->from == PLAYER_OPEN_START;
    NkUiRect from = mark_box(w, h, start);
    if (o->moving) {
        double elapsed = now - o->since;
        in.alpha = (float)fmin(1, elapsed / 0.45);
        out.alpha = 1 - in.alpha;
        if (steps && page == PLAYER_OPEN_LIBRARY) {
            out.mark = nk_ui_child_id(FLOW_ID_HEADER_MARK, 2u);
            in.mark = nk_ui_child_id(NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, 0x10u), 2u);
            if (change) (void)nk_ui_element_rect(ui, out.mark, &from);
            glide = ease(elapsed / duration, 0.4f, 0.2f);
        } else if (!steps) {
            NkUiId top = page >= PLAYER_OPEN_SETUP ? FLOW_ID_HEADER_MARK : NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, 0x10u);
            in.mark = page == PLAYER_OPEN_WELCOME ? WELCOME_MARK : nk_ui_child_id(top, 2u);
            out.mark = WELCOME_MARK;
            glide = ease(elapsed / 0.65, 0.4f, 0.2f);
        }
        if (page >= PLAYER_OPEN_SETUP) {
            float slide = ease(elapsed / 0.6, 0.2f, 0.1f);
            float width = steps && page < o->from ? -w : w;
            in.x = width * 0.4f * (1 - slide);
            out.x = -width * 0.3f * slide;
            in.divider = FLOW_ID_WAVES; /* the background stays, the panel slides */
            if (steps) out.divider = in.divider;
        } else if (start && page == PLAYER_OPEN_LIBRARY) {
            in.y = h * 0.05f * (1 - in.alpha);
        } else if (!start && !steps) {
            out.zoom += 0.04f * in.alpha;
            out.x = w * (1 - out.zoom) / 2;
            out.y = h * (1 - out.zoom) / 2;
        }
    }
    nk_ui_pages(ui, change, out, in, from, glide, o->level);
}

static void welcome_line(NkUi *ui, NkUiId id, const char *text, NkUiTextStyle style,
                         float size, float w) {
    float tracking = style.letter_spacing / style.size_px;
    style.wrap = false;
    style.size_px = (int)(size / nk_ui_text_scale(ui));
    do {
        style.letter_spacing = tracking * style.size_px;
        style.line_height = (float)style.size_px;
        if (nk_ui_text_width(ui, text, &style) <= w * 0.96f) break;
    } while (--style.size_px > 1);
    nk_ui_text(ui, id, text, &style);
}

PlayerUiAction player_ui_screen_welcome(NkUi *ui, float w, float h, bool start, bool performance,
                                        const PlayerUiTitle *titles, size_t count) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0, PLAYER_UI_PRIMARY_NONE);
    NkUiRect mark = mark_box(w, h, start);
    NkUiLayout page = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    page.align_x = NK_UI_ALIGN_CENTER;
    page.padding_top = mark.y;
    if (performance)
        nk_ui_page_background(ui, WELCOME_ID(1u), (NkUiRect){0, 0, w, h}, theme->surface, NULL, false);
    else
        (void)nk_ui_waves_element(ui, WELCOME_ID(1u), (NkUiRect){0, 0, w, h}, 0);
    if (!nk_ui_begin_container(ui, WELCOME_ID(3u), &page, NULL)) return result;
    nk_ui_shapes(ui, WELCOME_MARK, sizing_fixed(mark.w), sizing_fixed(mark.h), nk_ui_art_n1_mark());
    page.padding_top = (start ? 0.66f : 0.42f) * h - mark.y - mark.h;
    page.gap = fminf(16, h * 0.025f);
    page.scroll = !start;
    /* Sizes follow the page up to what a desktop monitor needs. */
    if (nk_ui_begin_container(ui, WELCOME_ID(4u), &page, NULL)) {
        if (start) {
            welcome_line(ui, WELCOME_ID(5u), NK_UI_STR(SHARED_LAUNCHER_WORDMARK),
                         nk_ui_type(NK_UI_TYPE_WORDMARK, theme->paper), fminf(fminf(h * 0.09f, w * 0.052f), 64), w);
        } else {
            NkUiTextStyle heading = nk_ui_type(NK_UI_TYPE_DISPLAY, theme->paper);
            heading.font = NK_UI_FONT_DISPLAY;
            heading.letter_spacing = 0;
            welcome_line(ui, WELCOME_ID(6u), NK_UI_STR(WELCOME_HEADING), heading,
                         fminf(fminf(h * 0.12f, w * 0.07f), 84), w);
            welcome_line(ui, WELCOME_ID(7u), NK_UI_STR(ABOUT_INTRO),
                         nk_ui_type(NK_UI_TYPE_BODY_L, theme->welcome_intro),
                         fminf(fminf(h * 0.065f, w * 0.036f), 40), w);
            const char *labels[] = {NK_UI_STR(WELCOME_ADD), NK_UI_STR(WELCOME_DEMO), NK_UI_STR(WELCOME_LOOK),
                                    NK_UI_STR(COLLECTION_FOLDER)};
            /* The demo row uses title order, outside the sorted grid. A demo whose package
               check still runs holds the button's place, so nothing moves under a finger. */
            size_t demo = count;
            for (size_t i = 0; i < count; i++) {
                if (!titles[i].is_demo) continue;
                if (titles[i].primary_action_enabled && titles[i].primary_action == PLAYER_UI_PRIMARY_PLAY) {
                    demo = i;
                    break;
                }
                if (demo == count && titles[i].package_state == PLAYER_UI_PACKAGE_CHECKING) demo = i;
            }
            int choices = demo < count ? 4 : 3;
            int order[] = {3, 0, demo < count ? 1 : 2, 2};
            uint32_t flags = NK_UI_BUTTON_WELCOME;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_4);
            row.padding_top = h * 0.045f;
            float width = (choices - 1) * row.gap;
            for (int i = 0; i < choices; i++)
                width += nk_ui_button_width(ui, labels[order[i]], flags | (i == 0 ? NK_UI_BUTTON_PRIMARY : 0));
            float pair = nk_ui_button_width(ui, labels[3], flags | NK_UI_BUTTON_PRIMARY) +
                         nk_ui_button_width(ui, labels[0], flags) + row.gap;
            int columns = width < w - 32 ? choices : pair < w - 32 ? 2 : 1;
            if (columns == 1) {
                row.width = sizing_fixed(w - 40);
                flags |= NK_UI_BUTTON_GROW;
            }
            for (int first = 0; first < choices; first += columns) {
                if (!nk_ui_begin_container(ui, WELCOME_ID_ROW + first, &row, NULL)) continue;
                for (int j = first; j < first + columns && j < choices; j++) {
                    int i = order[j];
                    if (nk_ui_button(ui, WELCOME_ID_CHOICE + i, labels[i],
                                     flags | (i == 3 ? NK_UI_BUTTON_PRIMARY : 0))) {
                        result.kind = PLAYER_UI_ACTION_WELCOME;
                        result.choice_index = i;
                        if (i == 1) result.title_index = demo;
                    }
                }
                nk_ui_end_container(ui);
                row.padding_top = 0;
            }
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return result;
}
