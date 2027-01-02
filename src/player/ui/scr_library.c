/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Library: Add in the top bar, a grid or list with the demos below,
   and a fixed launch bar for the selected game. The empty library starts
   the setup wizard or accepts a disc image directly. Sizes and colours come from the design
   system (nk_ui_theme.h, docs/PLAYER_UI_DESIGN.md). */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define LIBRARY_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, (offset))
#define LIBRARY_ID_DOCK LIBRARY_ID(0x000200u)
#define LIBRARY_ID_TOOLS LIBRARY_ID(0x000210u)
#define LIBRARY_ID_BEFORE LIBRARY_ID(0x000220u)
#define LIBRARY_ID_AFTER LIBRARY_ID(0x000221u)
#define LIBRARY_ID_ROOT LIBRARY_ID(0x000001u)
#define LIBRARY_ID_TOP LIBRARY_ID(0x000010u)
#define LIBRARY_ID_BODY LIBRARY_ID(0x000020u)
#define LIBRARY_ID_HEAD LIBRARY_ID(0x000021u)
#define LIBRARY_ID_HEADING LIBRARY_ID(0x000022u)
#define LIBRARY_ID_COUNT LIBRARY_ID(0x000023u)
#define LIBRARY_ID_COUNT_TEXT LIBRARY_ID(0x000123u)
#define LIBRARY_ID_HEAD_SPACER LIBRARY_ID(0x000024u)
#define LIBRARY_ID_PAGER LIBRARY_ID(0x000025u)
#define LIBRARY_ID_PAGE_LABEL LIBRARY_ID(0x000007u)
#define LIBRARY_ID_GRID LIBRARY_ID(0x000030u)
#define LIBRARY_ID_IMAGE_PREVIEW LIBRARY_ID(0x000031u)
#define LIBRARY_ID_ROW_BASE LIBRARY_ID(0x000100u)
#define LIBRARY_ID_ROW_BASE_SPAN 0x20u
/* Disc verification on the library: an added image's check, its progress and
   Cancel, or a check that could not finish and Hide, in the heading row. A
   card's Verified retail, Unlisted copy or Unknown dump is its badge. */
#define LIBRARY_ID_VERIFY LIBRARY_ID(0x000400u)
#define LIBRARY_ID_VERIFY_SPAN 0x100u
#define LIBRARY_ID_VERIFY_TEXT ((NkUiId)(LIBRARY_ID_VERIFY + 1u))
#define LIBRARY_ID_PROMPTS LIBRARY_ID(0x000040u)
#define LIBRARY_ID_WAVES LIBRARY_ID(0x000050u)
#define LIBRARY_ID_BACKDROP LIBRARY_ID(0x000051u)
#define LIBRARY_ID_EMPTY LIBRARY_ID(0x000005u)
#define LIBRARY_ID_EMPTY_ICON LIBRARY_ID(0x000060u)
#define LIBRARY_ID_EMPTY_ART LIBRARY_ID(0x000160u)
#define LIBRARY_ID_EMPTY_TITLE LIBRARY_ID(0x000004u)
#define LIBRARY_ID_EMPTY_TEXT LIBRARY_ID(0x000006u)
#define LIBRARY_ID_EMPTY_WRAP LIBRARY_ID(0x000061u)
#define LIBRARY_ID_EMPTY_ACTIONS LIBRARY_ID(0x000062u)
#define LIBRARY_ID_EMPTY_NOTE LIBRARY_ID(0x000063u)
#define LIBRARY_ID_EMPTY_ACTIONS_ROW LIBRARY_ID(0x000064u)
#define LIBRARY_ID_DEMOS LIBRARY_ID(0x000070u)
#define LIBRARY_ID_DEMOS_LABEL LIBRARY_ID(0x000071u)
#define LIBRARY_ID_DEMOS_EYEBROW LIBRARY_ID(0x000072u)
#define LIBRARY_ID_DEMOS_LEAD LIBRARY_ID(0x000073u)
#define LIBRARY_ID_DEMOS_ROW_BASE LIBRARY_ID(0x000080u)
#define LIBRARY_ID_DEMOS_ROW_BASE_SPAN 0x10u
#define LIBRARY_ID_DEMOS_SPACERS LIBRARY_ID(0x0000C0u)
#define LIBRARY_ID_DEMOS_SPACERS_SPAN 0x10u
#define LIBRARY_ID_FIND LIBRARY_ID(0x000090u)
#define LIBRARY_ID_FIND_FIELD LIBRARY_ID(0x000091u)
#define LIBRARY_ID_FIND_BOX LIBRARY_ID(0x000191u)
#define LIBRARY_ID_FIND_TEXT LIBRARY_ID(0x000092u)
#define LIBRARY_ID_FIND_NOTE LIBRARY_ID(0x000093u) /* a paste that left something out */
#define LIBRARY_ID_FIND_ROW_BASE LIBRARY_ID(0x0000A0u)
#define LIBRARY_ID_FIND_ROW_BASE_SPAN 0x10u
#define LIBRARY_ID_NO_MATCH LIBRARY_ID(0x0000B0u)
#define LIBRARY_ID_REBUILD LIBRARY_ID(0x000008u)
#define LIBRARY_ID_REBUILD_TEXT LIBRARY_ID(0x000009u)

/* One row of the TEST THIS DEVICE section: the section's name and one line about it
   in the first column, then a compact card per demo, each one grid column wide.
   72 px at the design text size; library_demo_row_height grows it with the text. */
#define LIBRARY_DEMO_ROW_HEIGHT 72.0f
#define LIBRARY_DEMO_ART_WIDTH 72.0f
/* The first-start card at the design text size, and its side padding (nk_ui_card_begin). */
#define LIBRARY_EMPTY_CARD_WIDTH 640.0f
#define LIBRARY_EMPTY_CARD_PAD_X (2.0f * NK_UI_SPACE_5)
#define LIBRARY_EMPTY_ICON_SIZE 56.0f
/* The LIBRARY heading's line height (NK_UI_TYPE_DISPLAY), reserved when working
   out how much room is left for the grid or the empty card. */
#define LIBRARY_HEADING_ROW_HEIGHT NK_UI_CONTROL_HEIGHT_SMALL /* its FIND, SORT and pager buttons */
/* The library notice under the heading (two NK_UI_TYPE_BODY lines) and its gap. */
#define LIBRARY_ID_NOTICE LIBRARY_ID(0x000026u)
#define LIBRARY_ID_PLAYERS LIBRARY_ID(0x000027u) /* how many people play online */
#define LIBRARY_ID_PLAYERS_TEXT LIBRARY_ID(0x000028u)
#define LIBRARY_NOTICE_ROW_HEIGHT (44.0f + NK_UI_SPACE_4)

/* The library's side margin. Past LIBRARY_MAX_WIDTH of content the margins
   grow, so a wide window centres the heading, the grid and TEST THIS DEVICE in one
   column, as Settings centres its cards, instead of leaving them at the left
   edge with the rest of the window empty. */
#define LIBRARY_MAX_WIDTH 1600.0f

static float library_gutter(float width) {
    float gutter = width < NK_UI_NARROW_WIDTH ? NK_UI_GUTTER_NARROW : NK_UI_GUTTER;
    float centred = (float)(int)((width - LIBRARY_MAX_WIDTH) * 0.5f);
    return centred > gutter ? centred : gutter;
}

/* Text sizes: the cards hold the same words at every text size, so the
   narrowest card grows with the text and fewer columns fit; the card body, the
   heading row and a demo row are as tall as their text makes them. */
static float library_line(NkUiTypeRole role, float text_scale) {
    NkUiTextStyle style = nk_ui_type(role, 0u);
    return nk_ui_line_height_at(&style, text_scale);
}

/* The heading row: its small buttons, or the LIBRARY heading when that is taller. */
static float library_heading_row_height(float text_scale) {
    float heading = library_line(NK_UI_TYPE_DISPLAY, text_scale);
    return heading > LIBRARY_HEADING_ROW_HEIGHT ? heading : LIBRARY_HEADING_ROW_HEIGHT;
}

/* A demo card: two lines of its name and its status line, with a little room. */
static float library_demo_row_height(float text_scale) {
    float content = 2.0f * library_line(NK_UI_TYPE_TILE_TITLE, text_scale) + NK_UI_SPACE_1 +
                    library_line(NK_UI_TYPE_LABEL_S, text_scale) + 2.0f * NK_UI_SPACE_1;
    return content > LIBRARY_DEMO_ROW_HEIGHT ? content : LIBRARY_DEMO_ROW_HEIGHT;
}

/* A control nk_ui_small_height high whose text is in `role`: above the design text
   size it grows to that text's line box (nk_ui_line_box). */
static float library_small_control(NkUiTypeRole role, float text_scale, bool touch) {
    float height = touch ? NK_UI_CONTROL_HEIGHT : NK_UI_CONTROL_HEIGHT_SMALL;
    if (text_scale > 1.0f) {
        float need = ceilf(library_line(role, text_scale) * 1.5f);
        if (need > height) height = need;
    }
    return height;
}

/* The find box, with the gap above: the field, as tall as a key, and the shared keyboard
   4 px under it (ui_keyboard_draw: its character rows and the Shift row, 4 px apart, the
   last row 4 px lower). A character key has BODY text; the Shift row's buttons are small
   buttons, with LABEL_S text (nk_ui_button_configuration). The box is worked out the way
   it is drawn at every text size: at 100% text it is 282 px, so a row of cards still fits
   under it at 1280 x 720. */
static float library_find_height(float text_scale, bool touch) {
    float key = library_small_control(NK_UI_TYPE_BODY, text_scale, touch);
    float shift = library_small_control(NK_UI_TYPE_LABEL_S, text_scale, touch);
    return NK_UI_SPACE_4 + key + NK_UI_SPACE_1 +
           (float)UI_KEYBOARD_CHAR_ROWS * (key + NK_UI_SPACE_1) + shift + NK_UI_SPACE_1;
}

static float library_tile_width(float width, size_t columns) {
    float available = width - 2.0f * library_gutter(width);
    float tile;
    if (columns == 0u) columns = 1u;
    tile = (available - NK_UI_TILE_GAP * (float)(columns - 1u)) / (float)columns;
    if (tile < 150.0f) tile = 150.0f;
    /* Whole logical pixels, so every card in a row has the same width. */
    return (float)(int)tile;
}

/* Demo cards per TEST THIS DEVICE row: the first column holds the section's name. */
static size_t library_demos_per_row(size_t columns) {
    return columns > 1u ? columns - 1u : 1u;
}

static size_t library_demo_rows(size_t demo_count, size_t columns) {
    size_t per_row = library_demos_per_row(columns);
    return demo_count == 0u ? 0u : (demo_count + per_row - 1u) / per_row;
}

/* The section's height, with the gap above it; 0 without demos. */
static float library_demos_height(size_t demo_count, size_t columns, float text_scale) {
    size_t rows = library_demo_rows(demo_count, columns);
    if (rows == 0u) return 0.0f;
    return NK_UI_SPACE_4 + (float)rows * library_demo_row_height(text_scale) +
           (float)(rows - 1u) * NK_UI_TILE_ROW_GAP;
}

/* Page keys use a stable number of slots. Scrolling uses the measured
   heights of the rows, including the ones outside the art window. */
typedef struct {
    size_t columns, rows;
    float cell, art, height, gap, row_gap, available;
    bool centered, icons_only;
} Shelf;

/* How much larger than a 1280 x 800 window this one is, 1 at least. Pictures grow with it, whatever
   the display's scale: a 4K screen at 150% has 2560 x 1440 to fill. */
static float library_growth(float w, float h, bool portrait) {
    return portrait ? 1 : fmaxf(1, fminf(w / 1280, h / 800));
}

static Shelf library_shelf(float w, float h, float z, bool finding, bool list, size_t games,
                           int icon_size, bool touch) {
    NkUiPageSize p = nk_ui_page(w, h, z);
    Shelf s = {0};
    float room = w - 2 * p.inset;
    /* A long shelf shares the room between larger pictures and more of them. */
    const float grow = list ? 1 : powf(library_growth(w, h, p.portrait), .75f);
    p.tile_pitch *= grow;
    s.columns = (size_t)fmaxf(2, roundf(room / p.tile_pitch));
    /* Save a third row when one extra column still leaves room for a title. */
    if (!finding && z == 1 && games > 2*s.columns && games <= 2*(s.columns + 1) &&
        room / (s.columns + 1) >= NK_UI_TILE_MIN_PITCH) ++s.columns;
    if (p.large && z <= 1.5f && w >= 950 && s.columns < 5) s.columns = 5;
    if (z > 1.5f && h <= 600) s.columns = (size_t)fmaxf(1, floorf(room / (p.tile_pitch + 2*p.target)));
    if (p.portrait) s.columns = w / z < 250 ? 1 : 2;
    if (list) s.columns = 1;
    s.gap = p.column_gap;
    s.row_gap = list ? 0 : p.row_gap;
    s.cell = floorf((room + s.gap) / s.columns - s.gap);
    float head = fmaxf(p.target, ceilf(ceilf(p.heading * 1.2f) * z));
    float top = p.portrait ? 8 : h <= 600 ? 4 : roundf(18 * p.base) + 4;
    float available = h - p.bar - top - head - 22 -
                      (finding ? library_find_height(z, touch) - NK_UI_SPACE_4 + 12 + NK_UI_PROMPT_BAR_HEIGHT : p.launch);
    float caption = list ? ceilf(57*z + 8) : nk_ui_tile_body_height(z);
    float art = floorf(fminf(list ? 88 : NK_UI_TILE_MAX_ART * grow, s.cell) / NK_UI_TILE_ASPECT);
    float least = caption + (list ? 0 : finding ? art : floorf(art * (p.large ? .55f : p.base > 1 ? .94f : .8f)));
    s.rows = (size_t)fmaxf(1, floorf((available + s.row_gap) / (least + s.row_gap)));
    if (!list && !finding && z <= 1.5f && w >= 940 && available > 278 && s.rows < 2) s.rows = 2;
    s.art = list ? art : fminf(art, fmaxf(z > 1.5f ? art : finding ? 62 : 30, floorf((available + s.row_gap) / s.rows -
                                                    s.row_gap) - caption));
    /* On short screens at double type leave room for the pad prompts
       and three lines of text. Longer rows scroll. */
    if (!list && !finding && z > 1.5f && h <= 600)
        s.art = fminf(s.art, fmaxf(36, available - NK_UI_PROMPT_BAR_HEIGHT - 9 -
                                  3*library_line(NK_UI_TYPE_TILE_TITLE, z)));
    s.available = available;
    if (!list && icon_size) {
        /* At 1080p fit fifteen icons across. Scale up beyond HD to keep the
           visible rows in the art cache. On short screens Large already
           shrinks to fit the names, so take Medium halfway from there. */
        float scale = fmaxf(1, fmaxf(w / 1920, h / 1080));
        s.icons_only = icon_size == 2;
        s.gap = s.row_gap = NK_UI_SPACE_3 * scale;
        float pitch = (w < 1140 && !p.portrait ? 106 : 116) * scale;
        size_t across = (size_t)fmaxf(1, floorf((room + s.gap) / pitch));
        float small = fminf(58 * scale, fmaxf(54 * scale, floorf(.8f * s.art)));
        s.columns = s.icons_only ? across : (s.columns + across) / 2;
        s.cell = floorf((room + s.gap) / s.columns - s.gap);
        float height = s.icons_only ? small : floorf((s.art + small) / 2);
        s.art = fmaxf(p.target, fminf(height, floorf(s.cell / NK_UI_TILE_ASPECT)));
        s.height = s.art + (s.icons_only ? 0 : caption);
        s.rows = (size_t)fmaxf(1, floorf((available + s.row_gap) / (s.height + s.row_gap)));
        return s;
    }
    s.height = caption + (list ? 0 : s.art);
    return s;
}

size_t player_ui_library_grid_size(float w, float h, bool finding, size_t demos,
                                   float z, bool compact, size_t *columns, float *height) {
    (void)demos; /* demos follow the shelf and scroll with it */
    (void)compact;
    Shelf s = library_shelf(w > 80 ? w : 1280, h > 80 ? h : 800, z, finding, false, 0, 0, false);
    if (columns) *columns = s.columns;
    if (height) *height = s.height;
    return s.columns * s.rows;
}

static Shelf library_layout(NkUi *ui, const PlayerUiLibraryModel *model, size_t games) {
    NkUiPageSize p = nk_ui_page(model->logical_width, model->logical_height, nk_ui_text_scale(ui));
    Shelf s = library_shelf(model->logical_width, model->logical_height, nk_ui_text_scale(ui),
                            model->find_open, model->list, model->game_total ? model->game_total : games,
                            model->icon_size, nk_ui_touch_input(ui));
    if (model->performance && games > s.columns * s.rows) {
        if (p.portrait || model->find_open ||
            (model->logical_width - 2*p.inset) / nk_ui_text_scale(ui) < 580)
            s = library_shelf(model->logical_width, model->logical_height - p.target, nk_ui_text_scale(ui),
                              model->find_open, model->list, games, model->icon_size, nk_ui_touch_input(ui));
    }
    if (games == 1 && !model->find_open && !model->list) s.icons_only = true;
    if (model->icon_size && !model->list) {
        s.centered = games <= s.columns;
        return s;
    }
    const size_t all = model->game_total > games ? model->game_total : games;
    if (!games || model->find_open || model->list) return s;
    const float limit = floorf(NK_UI_TILE_DOUBLE_HEIGHT *
                               library_growth(model->logical_width, model->logical_height, p.portrait));
    const float caption = nk_ui_tile_body_height(nk_ui_text_scale(ui));
    float available = s.available;
    if (model->update_notice && *model->update_notice) available -= LIBRARY_NOTICE_ROW_HEIGHT;
    if (!p.portrait && !nk_ui_touch_input(ui) && nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS)
        available -= NK_UI_PROMPT_BAR_HEIGHT;
    if (all <= 8) {
        /* One row up to four games, then two balanced rows. A narrower
           window keeps as many columns as the regular shelf can hold. */
        float room = model->logical_width - 2*p.inset;
        size_t across = games <= 4 ? games : (games + 1)/2;
        if (s.columns > across) s.columns = across;
        size_t rows = (games + s.columns - 1)/s.columns;
        s.available = available;
        float space = s.available/rows - s.row_gap - caption;
        s.centered = true;
        if (!p.portrait) s.gap = roundf(32*p.base);
        float cell = floorf((room + s.gap)/s.columns - s.gap);
        s.art = fminf(limit, floorf(fminf(cell/NK_UI_TILE_ASPECT, fmaxf(s.art, space))));
        s.cell = fminf(cell, fmaxf(s.cell, floorf(s.art*NK_UI_TILE_ASPECT)));
        s.height = s.art + caption;
        if (space >= s.art) s.rows = rows;
    } else if (!p.portrait) {
        /* The largest pictures with which the whole library still shows at once. A filter keeps
           their size. A library too large for that has the regular shelf, and scrolls. */
        const float room = model->logical_width - 2*p.inset;
        const size_t most = s.columns;
        for (size_t across = most; across; --across) {
            const size_t rows = (all + across - 1)/across;
            const float cell = (room + s.gap)/across - s.gap;
            const float art = floorf(fminf(limit, fminf(cell/NK_UI_TILE_ASPECT,
                                                         available/rows - s.row_gap - caption)));
            if (art <= s.art) continue;
            s.art = art;
            s.columns = across;
            s.rows = rows;
        }
        if (s.columns != most || s.height != s.art + caption) {
            s.cell = fminf(floorf((room + s.gap)/s.columns - s.gap), ceilf(s.art*NK_UI_TILE_ASPECT));
            if (s.columns > 1) s.gap = floorf((room - s.columns*s.cell)/(s.columns - 1));
            s.height = s.art + caption;
            s.available = available;
        }
    }
    return s;
}

/* Keep one measurement per game, in display order. The same allocation
   holds the top of each row and the end of the grid. An entry owns its
   name because the host can edit or reorder the library in place. */
typedef struct {
    float top, caption;
    bool label;
    char name[NK_MAX_TITLE_LEN];
} ShelfEntry;

typedef struct {
    size_t capacity;
    float cell, art, scale, density;
    bool list;
    ShelfEntry entry[];
} ShelfRows;

static void library_free_rows(void *rows) { free(rows); }

static ShelfEntry *library_rows(NkUi *ui, const PlayerUiLibraryModel *m, Shelf s, size_t games) {
    ShelfRows *rows = nk_ui_screen_cache_of(ui, library_free_rows);
    if (!games) return NULL;
    if (!rows || rows->capacity < games) {
        if (games > NK_MAX_GAMES ||
            !(rows = calloc(1, sizeof(*rows) + (games + 1) * sizeof(ShelfEntry)))) {
            nk_ui_report_screen_cache_error(ui);
            return NULL;
        }
        rows->capacity = games;
        nk_ui_set_screen_cache(ui, rows, library_free_rows);
    }
    if (rows->cell != s.cell || rows->art != s.art || rows->list != m->list ||
        rows->scale != nk_ui_text_scale(ui) || rows->density != nk_ui_density(ui)) {
        rows->cell = s.cell;
        rows->art = s.art;
        rows->list = m->list;
        rows->scale = nk_ui_text_scale(ui);
        rows->density = nk_ui_density(ui);
        memset(rows->entry, 0, rows->capacity * sizeof(ShelfEntry));
    }
    float tallest = 0;
    size_t next = 0;
    for (size_t i = 0; i < games; ++i) {
        if (!m->grid) while (next < m->title_count && m->titles[next].is_demo) ++next;
        size_t index = m->grid ? player_ui_library_grid_title(m, i) : next++;
        if (index >= m->title_count) return NULL;
        const char *name = safe_text(m->titles[index].title, NK_UI_STR(LIBRARY_UNTITLED_GAME));
        bool label = m->image_labels && m->image_labels[index] && *m->image_labels[index];
        ShelfEntry *e = &rows->entry[i];
        if (!s.icons_only && (e->label != label || strcmp(e->name, name))) {
            NkUiTileSpec tile = {.title = name, .width = s.cell, .art_height = s.art,
                                 .list = m->list, .art_key = label ? "" : NULL};
            e->caption = nk_ui_tile_caption_height(ui, &tile);
            e->label = label;
            snprintf(e->name, sizeof(e->name), "%s", name);
        }
        tallest = fmaxf(tallest, e->caption);
        if ((i + 1) % s.columns == 0 || i + 1 == games) {
            size_t row = i / s.columns;
            float height = s.icons_only ? s.art : m->list ? fmaxf(s.height, tallest + 16) :
                           s.art + 9 + tallest;
            rows->entry[row + 1].top = rows->entry[row].top + height + s.row_gap;
            tallest = 0;
        }
    }
    return rows->entry;
}

/* How far the notice and the Find box push the games down in the page that scrolls. */
static float library_above(NkUi *ui) {
    static const NkUiId parts[] = {FLOW_ID_IMPORT, LIBRARY_ID_VERIFY, LIBRARY_ID_REBUILD, LIBRARY_ID_FIND};
    NkUiRect grid, part;
    if (!nk_ui_element_rect(ui, LIBRARY_ID_GRID, &grid)) return 0;
    float top = grid.y;
    for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i)
        if (nk_ui_element_rect(ui, parts[i], &part)) top = fminf(top, part.y);
    return grid.y - top;
}

static void library_scroll_to(NkUi *ui, const ShelfEntry *entry, size_t row, float above) {
    nk_ui_scroll_to(ui, LIBRARY_ID_BODY, row ? entry[row].top + above : 0);
}

/* A game with the focus is always drawn, at least in part on the screen, and so is the next row each
   way, for a move to find. When the player scrolls away from it, a game in the middle of the screen takes the focus: the toolkit
   would pull the page back to the nearest. When the window or the text size changes, the page goes
   to it. Returns whether `offset`, which counts from the first row, changed. */
static bool library_keep_focus(NkUi *ui, const PlayerUiLibraryModel *model, Shelf s, const ShelfEntry *entry,
                               size_t rows, float above, float *offset) {
    const NkUiId focus = nk_ui_focused(ui);
    if (focus < PLAYER_UI_ID_LIBRARY_ITEM(0) || focus - PLAYER_UI_ID_LIBRARY_ITEM(0) >= model->title_count)
        return false;
    const size_t games = player_ui_library_grid_count(model);
    size_t at = player_ui_library_grid_position(model, focus - PLAYER_UI_ID_LIBRARY_ITEM(0));
    if (at >= games) return false;
    const size_t line = at / s.columns, from = model->first / s.columns, to = from + model->visible / s.columns;
    /* One row is drawn above the screen, and two are below it. */
    if (line >= from + (from > 0) && line + 2 * (to < rows) < to) return false;
    if (!scr_scrolled_away(ui, LIBRARY_ID_BODY, focus)) {
        *offset = entry[line].top;
        library_scroll_to(ui, entry, line, above);
        nk_ui_focus_on_page(ui, focus);
        return true;
    }
    size_t row = model->first_visible / s.columns;
    while (row + 1 < rows && entry[row + 1].top <= *offset + s.available / 2) ++row;
    at = row * s.columns + at % s.columns;
    nk_ui_focus_scrolled(ui, PLAYER_UI_ID_LIBRARY_ITEM(player_ui_library_grid_title(model, at < games ? at : games - 1)));
    return false;
}

void player_ui_library_window(NkUi *ui, PlayerUiLibraryModel *model, bool jump) {
    size_t games = player_ui_library_grid_count(model);
    Shelf s = library_layout(ui, model, games);
    ShelfEntry *entry = library_rows(ui, model, s, games);
    model->columns = s.columns;
    model->card_height = s.height;
    model->page_size = s.rows * s.columns;
    model->first = model->page_index * model->page_size;
    model->first_visible = model->first;
    model->visible = model->page_size;
    if (!model->performance && entry) {
        NkUiScrollState scroll = {0};
        nk_ui_scroll_state(ui, LIBRARY_ID_BODY, &scroll);
        const float above = library_above(ui), shown = fmaxf(s.available, scroll.viewport);
        float offset = scroll.offset - above;
        size_t row = jump ? model->page_index * s.rows : 0;
        /* At End, the last page may have only one game. Include the rows
           above it that the scroll container will pull into view. */
        size_t rows = (games + s.columns - 1) / s.columns;
        if (jump) {
            if (row >= rows) row = rows - 1;
            while (row && entry[rows].top - entry[row].top < s.available) --row;
            library_scroll_to(ui, entry, row, above);
            offset = entry[row].top;
        }
        do {
            for (row = 0; row + 1 < rows && entry[row + 1].top <= offset;) ++row;
            model->first_visible = row * s.columns;
            model->first = (row > 0 ? row - 1 : 0) * s.columns;
            size_t end = row + s.rows;
            while (end < rows && entry[end].top < fmaxf(offset, 0) + shown) ++end;
            model->visible = (end - row + 3) * s.columns;
        } while (!jump && library_keep_focus(ui, model, s, entry, rows, above, &offset));
    } else if (jump) {
        nk_ui_scroll_to(ui, LIBRARY_ID_BODY, 0);
    }
}

size_t player_ui_library_page_size_with_demos(float logical_width, float logical_height,
                                              size_t demo_count, size_t *columns_out) {
    return player_ui_library_grid_size(logical_width, logical_height, false, demo_count, 1.0f,
                                       false, columns_out, NULL);
}

size_t player_ui_library_page_size_finding(float logical_width, float logical_height,
                                           size_t *columns_out) {
    return player_ui_library_grid_size(logical_width, logical_height, true, 0u, 1.0f,
                                       false, columns_out, NULL);
}

size_t player_ui_library_page_size_at(float logical_width, float logical_height,
                                      float text_scale, bool finding, size_t demo_count,
                                      size_t *columns_out) {
    return player_ui_library_grid_size(logical_width, logical_height, finding, finding ? 0u : demo_count,
                                       text_scale > 0.0f ? text_scale : 1.0f, false, columns_out, NULL);
}

size_t player_ui_library_page_size(float logical_width, float logical_height,
                                   size_t *columns_out) {
    return player_ui_library_page_size_with_demos(logical_width, logical_height, 0u,
                                                  columns_out);
}

size_t player_ui_library_demo_count(const PlayerUiTitle *titles, size_t count) {
    size_t demos = 0u;
    for (size_t i = 0u; titles != NULL && i < count; ++i) {
        if (titles[i].is_demo) ++demos;
    }
    return demos;
}

bool player_ui_library_right_edge(const NkUi *ui, float *right) {
    static const NkUiId parts[] = {LIBRARY_ID_ROOT, LIBRARY_ID_BODY, LIBRARY_ID_EMPTY};
    bool found = false;
    for (size_t i = 0u; i < sizeof(parts) / sizeof(parts[0]); ++i) {
        NkUiRect rect;
        if (!nk_ui_element_rect(ui, parts[i], &rect)) continue;
        if (!found || rect.x + rect.w > *right) *right = rect.x + rect.w;
        found = true;
    }
    return found;
}

/* Base status before launch, package check and rebuild notices take precedence. */
void player_ui_library_status(PlayerUiTitle *title, const NkUiTheme *theme, bool package_ready,
                              bool unrecorded, bool seen_boot) {
    if (package_ready) {
        title->library_status = NK_UI_STR(ADAPTER_LIBRARY_READY);
        title->status_marker = "●";
        title->status_rgba = nk_ui_theme_n1()->ready;
    } else if (unrecorded) {
        title->library_status = seen_boot ? NK_UI_STR(ADAPTER_COMPAT_EXPERIMENTAL)
                                          : NK_UI_STR(ADAPTER_COMPAT_UNTESTED);
        title->status_marker = seen_boot ? "◆" : "?";
        title->status_rgba = seen_boot ? nk_ui_theme_n1()->info : theme->muted;
    } else {
        title->library_status = NK_UI_STR(ADAPTER_LIBRARY_NEEDS_SETUP);
        title->status_marker = "▲";
        title->status_rgba = nk_ui_theme_n1()->warning;
    }
}

/* SFO gives the position, but no set ID. Require a unique pair with the
   same title, disc ID prefix and version. Leave ambiguous copies separate. */
int player_ui_other_disc(const NkGameEntry *games, size_t count, size_t index) {
    const NkGameEntry *game = &games[index];
    if (!game->disc_number || !game->title_name[0] || game->is_showcase_package) return -1;
    int other = -1;
    for (size_t i = 0; i < count; ++i) {
        const NkGameEntry *candidate = &games[i];
        if (i == index || !candidate->disc_number || candidate->is_showcase_package ||
            strcmp(game->title_name, candidate->title_name) ||
            strncmp(game->disc_id, candidate->disc_id, 4) ||
            strcmp(game->disc_version, candidate->disc_version)) continue;
        if (other >= 0 || candidate->disc_number == game->disc_number) return -1;
        other = (int)i;
    }
    return other;
}

size_t player_ui_library_group(const NkGameEntry *games, size_t count, const bool *matches,
                               size_t *grid, size_t *total) {
    size_t n = 0;
    *total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (games[i].is_showcase_package) continue;
        int first = games[i].disc_number == 2 ? player_ui_other_disc(games, count, i) : -1;
        if (first < 0) ++*total;
        /* Find by the second ID and filters that match only disc two still work. */
        if (matches[i] && (first < 0 || !matches[first])) grid[n++] = i;
    }
    return n;
}

size_t player_ui_library_grid_count(const PlayerUiLibraryModel *model) {
    if (model == NULL || model->titles == NULL) return 0u;
    if (model->grid != NULL) return model->grid_count;
    return model->title_count - player_ui_library_demo_count(model->titles, model->title_count);
}

size_t player_ui_library_grid_title(const PlayerUiLibraryModel *model, size_t position) {
    if (model == NULL || model->titles == NULL) return 0u;
    if (model->grid != NULL) {
        return position < model->grid_count && model->grid[position] < model->title_count
            ? model->grid[position] : model->title_count;
    }
    for (size_t i = 0u; i < model->title_count; ++i) {
        if (model->titles[i].is_demo) continue;
        if (position == 0u) return i;
        --position;
    }
    return model->title_count;
}

size_t player_ui_library_grid_position(const PlayerUiLibraryModel *model, size_t index) {
    size_t position = 0u;
    if (model == NULL || model->titles == NULL) return 0u;
    if (index >= model->title_count) return model->title_count;
    if (model->grid != NULL) {
        for (; position < model->grid_count; ++position) {
            if (model->grid[position] == index) return position;
        }
        return model->title_count;
    }
    if (model->titles[index].is_demo) return model->title_count;
    for (size_t i = 0u; i < index; ++i) {
        if (!model->titles[i].is_demo) ++position;
    }
    return position;
}

static void library_prompts(NkUi *ui, bool has_titles, bool finding) {
    static const NkUiPromptItem with_titles[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(LIBRARY_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(LIBRARY_OPEN)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(LIBRARY_FIND)},
        {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(LIBRARY_SETTINGS)}
    };
    /* The find box's keyboard shortcuts, as the nickname editor names them. */
    static const NkUiPromptItem find[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(LIBRARY_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(LIBRARY_SELECT)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(LIBRARY_DELETE)},
        {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(LIBRARY_DONE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(LIBRARY_CLEAR)}
    };
    static const NkUiPromptItem empty[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(LIBRARY_SELECT)},
        {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(LIBRARY_SETTINGS)}
    };
    if (finding) {
        nk_ui_prompt_bar(ui, LIBRARY_ID_PROMPTS, "", find, sizeof(find) / sizeof(find[0]));
        return;
    }
    nk_ui_prompt_bar(ui, LIBRARY_ID_PROMPTS, "",
                     has_titles ? with_titles : empty,
                     has_titles ? sizeof(with_titles) / sizeof(with_titles[0])
                                : sizeof(empty) / sizeof(empty[0]));
}

bool player_ui_find_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return codepoint >= 0x20u && codepoint != 0x7Fu && !(codepoint >= 0x80u && codepoint < 0xA0u);
}

/* The find box: what is typed, and the shared on-screen keyboard (#2206) for a
   controller or the mouse, the nickname editor's, with its Done and Cancel. A
   hardware keyboard types straight into it, through the same filter and cap. `pad`
   holds the pad's shortcuts, taken before the top bar could take L / R or Start. */
static PlayerUiAction library_find_box(NkUi *ui, const PlayerUiLibraryModel *model,
                                       const UiKeyboardPad *pad) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                    NK_UI_SPACE_1);
    if (!nk_ui_begin_container(ui, LIBRARY_ID_FIND, &layout, NULL)) return result;
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                     NK_UI_SPACE_3);
        row.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, LIBRARY_ID_FIND_FIELD, &row, NULL)) {
            const char *query = safe_text(model->find_query, "");
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY,
                                            query[0] != '\0' ? theme->paper : theme->muted);
            /* A key's height (ui_keyboard.c's keys), at every text size. */
            NkUiLayout field = layout_make(
                NK_UI_LAYOUT_ROW, sizing_grow(),
                sizing_fixed(nk_ui_line_box(ui, nk_ui_small_height(ui), &text)), 0.0f);
            NkUiStyle style;
            memset(&style, 0, sizeof(style));
            style.fill_rgba = theme->surface_high;
            style.border_rgba = theme->line_strong;
            style.border_width = NK_UI_BORDER_HAIRLINE;
            style.corner_radius = NK_UI_RADIUS_CONTROL;
            field.align_y = NK_UI_ALIGN_CENTER;
            field.padding_left = NK_UI_SPACE_4;
            field.padding_right = NK_UI_SPACE_4;
            if (nk_ui_begin_container(ui, LIBRARY_ID_FIND_BOX, &field, &style)) {
                char shown[96];
                text.wrap = false;
                if (query[0] != '\0') {
                    (void)snprintf(shown, sizeof(shown), NK_UI_STR(LIBRARY_FIND_EDIT_FORMAT), query);
                } else {
                    (void)snprintf(shown, sizeof(shown), NK_UI_STR(LIBRARY_FIND_PLACEHOLDER));
                }
                /* Keep the editing end visible, including a complete final
                   UTF-8 character, when the input is wider than the box. */
                const char *tail = shown;
                float room = model->logical_width - 2 * nk_ui_page(model->logical_width,
                    model->logical_height, nk_ui_text_scale(ui)).inset - 2 * NK_UI_SPACE_4;
                while (*tail && nk_ui_text_width(ui, tail, &text) > room) {
                    ++tail;
                    while (((unsigned char)*tail & 0xc0) == 0x80) ++tail;
                }
                nk_ui_text(ui, LIBRARY_ID_FIND_TEXT, tail, &text);
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
    }
    if (model->find_paste != UI_KEYBOARD_PASTE_WHOLE) {
        /* A paste that was cut or refused says so (#4542), until the next edit. */
        nk_ui_text_role(ui, LIBRARY_ID_FIND_NOTE,
                        model->find_paste == UI_KEYBOARD_PASTE_PART
                            ? NK_UI_STR(SHARED_KEYBOARD_PASTE_PART)
                            : NK_UI_STR(SHARED_KEYBOARD_PASTE_NOTHING),
                        NK_UI_TYPE_CAPTION, theme->warning);
    }
    if (model->find_keyboard != NULL) {
        UiKeyboardView view;
        memset(&view, 0, sizeof(view));
        view.key_base = PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE;
        view.part_base = LIBRARY_ID_FIND_ROW_BASE;
        view.done_id = PLAYER_UI_ID_LIBRARY_FIND_DONE;
        view.cancel_id = PLAYER_UI_ID_LIBRARY_FIND_CANCEL;
        view.pad = pad;
        view.compact = model->logical_height <= 600;
        switch (ui_keyboard_draw(ui, model->find_keyboard, &view)) {
        case UI_KEYBOARD_EDITED:
            result = action(PLAYER_UI_ACTION_FIND_KEY, PLAYER_UI_FIND_EDITED,
                            PLAYER_UI_PRIMARY_NONE);
            break;
        case UI_KEYBOARD_DONE:
            result = action(PLAYER_UI_ACTION_FIND_KEY, PLAYER_UI_FIND_DONE,
                            PLAYER_UI_PRIMARY_NONE);
            break;
        case UI_KEYBOARD_CANCEL:
            result = action(PLAYER_UI_ACTION_FIND_KEY, PLAYER_UI_FIND_CANCEL,
                            PLAYER_UI_PRIMARY_NONE);
            break;
        case UI_KEYBOARD_PASTE:
            result = action(PLAYER_UI_ACTION_FIND_KEY, PLAYER_UI_FIND_PASTE,
                            PLAYER_UI_PRIMARY_NONE);
            break;
        default:
            break;
        }
    }
    nk_ui_end_container(ui);
    return result;
}

/* The first-start card grows with the text, as the grid's cards do, so its two buttons stay
   beside each other; it stops at the page's own width. */
static float library_empty_card_width(NkUi *ui, float content_width) {
    float scale = nk_ui_text_scale(ui);
    float width = LIBRARY_EMPTY_CARD_WIDTH * (scale > 1.0f ? scale : 1.0f);
    /* At larger type use spare width before spending a second row above the demos. */
    if (scale > 1) {
        float actions = nk_ui_button_width(ui, NK_UI_STR(LIBRARY_START_SETUP),
                                            NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_LARGE) +
                        NK_UI_SPACE_3 + nk_ui_button_width(ui, NK_UI_STR(COLLECTION_SOURCE),
                                            NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT);
        width = fmaxf(width, actions + LIBRARY_EMPTY_CARD_PAD_X);
    }
    return width < content_width ? width : content_width;
}

/* The lines `text` takes when it wraps at `width`, and at most 8. The layout keeps the space
   after a line's last word on that line, and the clamp does not count it. */
static float library_text_lines(NkUi *ui, const char *text, const NkUiTextStyle *style, float width) {
    int lines = 1;
    width -= nk_ui_text_width(ui, " ", style);
    while (lines < 8 && strcmp(nk_ui_text_clamp(ui, text, style, width, lines), text) != 0) ++lines;
    return (float)lines;
}

static const char *library_empty_help(const PlayerUiLibraryModel *model) {
    return model->build_unavailable ? NK_UI_STR(LIBRARY_EMPTY_SETUP_HELP_DEVICE)
                                    : NK_UI_STR(LIBRARY_EMPTY_SETUP_HELP);
}

/* Its height with the icon: the texts' lines and the buttons, in two rows where they do not
   fit in one. */
static float library_empty_card_height(NkUi *ui, float card_width,
                                       const PlayerUiLibraryModel *model) {
    const float scale = nk_ui_text_scale(ui);
    const float buttons = nk_ui_button_width(ui, NK_UI_STR(LIBRARY_START_SETUP),
                                             NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_LARGE) +
                          NK_UI_SPACE_3 +
                          nk_ui_button_width(ui, NK_UI_STR(COLLECTION_SOURCE),
                                             NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT);
    const float inner = card_width - LIBRARY_EMPTY_CARD_PAD_X;
    const float rows = buttons > inner ? 2.0f : 1.0f;
    const NkUiTextStyle help = nk_ui_type(NK_UI_TYPE_BODY, 0u);
    float height = 2.0f * NK_UI_SPACE_4 + 2.0f + LIBRARY_EMPTY_ICON_SIZE + NK_UI_SPACE_4 +
                   library_line(NK_UI_TYPE_TITLE, scale) + NK_UI_SPACE_4 +
                   library_text_lines(ui, library_empty_help(model), &help, inner) *
                       library_line(NK_UI_TYPE_BODY, scale) + NK_UI_SPACE_4 +
                   NK_UI_SPACE_2 + rows * NK_UI_CONTROL_HEIGHT_LARGE +
                   (rows - 1.0f) * NK_UI_SPACE_3;
    if (player_ui_host_is_pc(model->host)) height += NK_UI_SPACE_4 + library_line(NK_UI_TYPE_CAPTION, scale);
    return height;
}

/* The empty library: one card that says what to do, with the one action. It
   leaves out its icon when `room`, its height above TEST THIS DEVICE, is too low for it. */
static PlayerUiAction library_empty(NkUi *ui, float content_width, float room,
                                    const PlayerUiLibraryModel *model) {
    const bool pc = player_ui_host_is_pc(model->host);
    const float card_width = library_empty_card_width(ui, content_width);
    const bool with_icon = room >= library_empty_card_height(ui, card_width, model) +
                           (nk_ui_text_scale(ui) >= 1.4f ? NK_UI_SPACE_4 : 0);
    static const NkUiShape disc[] = {
        {NK_UI_SHAPE_CIRCLE, 0x6B9FF0FFu, 0.0f, 0u, {32.0f, 32.0f, 16.5f}},
        {NK_UI_SHAPE_CIRCLE, 0x18202BFFu, 0.0f, 0u, {32.0f, 32.0f, 13.5f}},
        {NK_UI_SHAPE_CIRCLE, 0x6B9FF0FFu, 0.0f, 0u, {32.0f, 32.0f, 4.0f}}
    };
    static const NkUiShapeArt disc_art = {0.0f, 0.0f, 64.0f, 64.0f, disc, 3u};
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkUiLayout wrap = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    wrap.align_x = NK_UI_ALIGN_CENTER;
    wrap.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, LIBRARY_ID_EMPTY_WRAP, &wrap, NULL)) {
        return result;
    }
    if (nk_ui_card_begin(ui, LIBRARY_ID_EMPTY, sizing_fixed(card_width), sizing_fit(),
                         nk_ui_text_scale(ui) > 1 ? NK_UI_SPACE_2 : NK_UI_SPACE_4)) {
        NkUiLayout icon = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(LIBRARY_EMPTY_ICON_SIZE),
                                      sizing_fixed(LIBRARY_EMPTY_ICON_SIZE), 0.0f);
        NkUiStyle icon_style;
        memset(&icon_style, 0, sizeof(icon_style));
        icon_style.fill_rgba = theme->surface_high;
        icon_style.border_rgba = theme->line_strong;
        icon_style.border_width = 2.0f;
        icon_style.corner_radius = NK_UI_RADIUS_DIALOG;
        if (with_icon &&
            nk_ui_begin_container(ui, LIBRARY_ID_EMPTY_ICON, &icon, &icon_style)) {
            nk_ui_shapes(ui, LIBRARY_ID_EMPTY_ART, sizing_grow(), sizing_grow(), &disc_art);
            nk_ui_end_container(ui);
        }
        nk_ui_text_role(ui, LIBRARY_ID_EMPTY_TITLE, NK_UI_STR(LIBRARY_EMPTY_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, LIBRARY_ID_EMPTY_TEXT,
                        library_empty_help(model), NK_UI_TYPE_BODY, theme->muted);
        {
            /* In a language with longer words the second button can take a row of its own. */
            const uint32_t start = NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_LARGE;
            /* Not a default: START SETUP WIZARD is the one default action. */
            const uint32_t choose = NK_UI_BUTTON_LARGE | NK_UI_BUTTON_NOT_DEFAULT;
            NkUiLayout actions = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fit(), sizing_fit(),
                                             NK_UI_SPACE_3);
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            NkUiFlowRow flow;
            actions.padding_top = NK_UI_SPACE_2;
            row.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, LIBRARY_ID_EMPTY_ACTIONS, &actions, NULL)) {
                if (nk_ui_flow_begin(ui, &flow, LIBRARY_ID_EMPTY_ACTIONS_ROW, &row,
                                     card_width - LIBRARY_EMPTY_CARD_PAD_X)) {
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(LIBRARY_START_SETUP), start));
                    if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD, NK_UI_STR(LIBRARY_START_SETUP),
                                     start)) {
                        result = action(PLAYER_UI_ACTION_START_WIZARD, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(COLLECTION_SOURCE), choose));
                    if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_EMPTY_ADD, NK_UI_STR(COLLECTION_SOURCE),
                                     choose)) {
                        result = action(PLAYER_UI_ACTION_ADD_DISC, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_flow_end(ui, &flow);
                }
                nk_ui_end_container(ui);
            }
        }
        /* Only a PC's window takes a dropped disc image. */
        if (pc) {
            nk_ui_text_role(ui, LIBRARY_ID_EMPTY_NOTE,
                            NK_UI_STR(LIBRARY_DROP_DISC_HINT),
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return result;
}

/* A compact, focusable card for one demo: its project picture, its name (two
   lines at most) and its status. It is never the screen's default focus. */
static bool library_demo_card(NkUi *ui, NkUiId id, const PlayerUiTitle *title, float width) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiShapeArt *picture = nk_ui_art_picture((NkUiArtKind)title->art_kind);
    float row_height = library_demo_row_height(nk_ui_text_scale(ui));
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width),
                                    sizing_fixed(row_height), 0.0f);
    NkUiStyle style;
    bool focused;
    bool activated;
    char meta[96];
    if (picture == NULL) picture = nk_ui_art_n1_mark();
    nk_ui_register_button(ui, id, NK_UI_BUTTON_NOT_DEFAULT);
    focused = nk_ui_button_focused(ui, id);
    memset(&style, 0, sizeof(style));
    style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed :
                      nk_ui_hovered(ui, id) ? theme->surface_high : theme->surface_raised;
    style.border_rgba = focused || nk_ui_hovered(ui, id) ? theme->line_strong : theme->line;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_TILE;
    if (!nk_ui_begin_container(ui, id, &layout, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_TILE);
    activated = nk_ui_take_activation(ui, id);
    access_row(ui, id, safe_text(title->title, NK_UI_STR(LIBRARY_DEMO_FALLBACK)),
               title->library_status,
               title->render_notice != NULL && title->render_notice[0] != '\0'
                   ? NK_UI_STR(LIBRARY_GRAPHICS_NOTE) : NULL);
    {
        /* The art panel, flush with the card's left edge. */
        NkUiLayout art = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(LIBRARY_DEMO_ART_WIDTH),
                                     sizing_grow(), 0.0f);
        NkUiStyle art_style;
        float picture_box = LIBRARY_DEMO_ART_WIDTH - 2.0f * NK_UI_SPACE_2;
        /* The picture keeps its size in a row a larger text size makes taller. */
        float picture_h = LIBRARY_DEMO_ROW_HEIGHT - 2.0f * NK_UI_SPACE_2;
        float picture_w = picture_h * picture->view_w / picture->view_h;
        if (picture_w > picture_box) {
            picture_w = picture_box;
            picture_h = picture_w * picture->view_h / picture->view_w;
        }
        art.align_x = NK_UI_ALIGN_CENTER;
        art.align_y = NK_UI_ALIGN_CENTER;
        memset(&art_style, 0, sizeof(art_style));
        art_style.fill_rgba = nk_ui_art_tint(title->disc_id);
        art_style.corner_radius = NK_UI_RADIUS_TILE;
        art_style.square_corners = NK_UI_CORNER_SQUARE_TR | NK_UI_CORNER_SQUARE_BR;
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1u), &art, &art_style)) {
            nk_ui_shapes(ui, nk_ui_child_id(id, 2u), sizing_fixed(picture_w),
                         sizing_fixed(picture_h), picture);
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiLayout body = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(),
                                      NK_UI_SPACE_1);
        float text_width = width - LIBRARY_DEMO_ART_WIDTH - 2.0f * NK_UI_SPACE_3;
        body.padding_left = NK_UI_SPACE_3;
        body.padding_right = NK_UI_SPACE_3;
        body.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 3u), &body, NULL)) {
            NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_TILE_TITLE, theme->paper);
            const char *status_word = nk_ui_caps(ui, safe_text(title->library_status, ""));
            nk_ui_text(ui, nk_ui_child_id(id, 4u),
                       nk_ui_text_clamp(ui, safe_text(title->title, NK_UI_STR(LIBRARY_DEMO_FALLBACK)), &name,
                                        text_width, 2), &name);
            if (title->status_marker != NULL && title->status_marker[0] != '\0') {
                (void)snprintf(meta, sizeof(meta), NK_UI_STR(LIBRARY_MARKED_STATUS_FORMAT), title->status_marker, status_word);
            } else {
                (void)snprintf(meta, sizeof(meta), NK_UI_STR(LIBRARY_STATUS_FORMAT), status_word);
            }
            if (title->render_notice != NULL && title->render_notice[0] != '\0') {
                /* The latest launch left a render notice (#2151): its status line also names
                   a GRAPHICS NOTE, a word in the render notice's brand blue, and the title
                   page holds the full text. The line keeps its height, so the card keeps
                   its size. */
                NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_2);
                if (nk_ui_begin_container(ui, nk_ui_child_id(id, 7u), &line, NULL)) {
                    nk_ui_text_role(ui, nk_ui_child_id(id, 5u), meta, NK_UI_TYPE_LABEL_S,
                                    title->status_rgba != 0u ? title->status_rgba : theme->muted);
                    nk_ui_text_role(ui, nk_ui_child_id(id, 6u),
                                    nk_ui_caps(ui, NK_UI_STR(LIBRARY_GRAPHICS_NOTE)),
                                    NK_UI_TYPE_LABEL_S, theme->accent_dark);
                    nk_ui_end_container(ui);
                }
            } else {
                nk_ui_text_role(ui, nk_ui_child_id(id, 5u), meta, NK_UI_TYPE_LABEL_S,
                                title->status_rgba != 0u ? title->status_rgba : theme->muted);
            }
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
    return activated;
}

/* TEST THIS DEVICE: the demos that come with Nakagawa, apart from the user's own
   games. Each opens its title page, where it plays like any other title. */
static PlayerUiAction library_demos(NkUi *ui, const PlayerUiLibraryModel *model,
                                    float width, size_t columns) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    size_t per_row = library_demos_per_row(columns);
    size_t demo_count = player_ui_library_demo_count(model->titles, model->title_count);
    size_t rows = library_demo_rows(demo_count, columns);
    float cell = library_tile_width(width, columns);
    bool upright = width < 600;
    float label_width = cell;
    if (nk_ui_bar_status(ui)->compact && demo_count && demo_count <= per_row) {
        label_width = 168.0f;
        cell = floorf((width - 2 * library_gutter(width) - label_width) / demo_count) - NK_UI_TILE_GAP;
    }
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                    NK_UI_TILE_ROW_GAP);
    size_t next = 0u;
    if (rows == 0u || !nk_ui_begin_container(ui, LIBRARY_ID_DEMOS, &layout, NULL)) {
        return result;
    }
    if (upright) {
        nk_ui_text_role(ui, LIBRARY_ID_DEMOS_EYEBROW, NK_UI_STR(LIBRARY_DEMOS_HEADING),
                        NK_UI_TYPE_HEADING, theme->paper);
        nk_ui_text_role(ui, LIBRARY_ID_DEMOS_LEAD, NK_UI_STR(LIBRARY_DEMOS_HELP),
                        NK_UI_TYPE_CAPTION, theme->muted);
        cell = width - 2 * nk_ui_page(width, model->logical_height, nk_ui_text_scale(ui)).inset;
        rows = demo_count;
        per_row = 1;
    }
    for (size_t row = 0u; row < rows; ++row) {
        NkUiLayout row_layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                            sizing_fixed(library_demo_row_height(
                                                nk_ui_text_scale(ui))),
                                            NK_UI_TILE_GAP);
        if (!nk_ui_begin_container(ui, (NkUiId)(LIBRARY_ID_DEMOS_ROW_BASE + row),
                                   &row_layout, NULL)) {
            continue;
        }
        if (!upright && row == 0u) {
            NkUiLayout label = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(label_width),
                                           sizing_grow(), NK_UI_SPACE_1);
            label.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, LIBRARY_ID_DEMOS_LABEL, &label, NULL)) {
                NkUiTextStyle lead = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                if (nk_ui_bar_status(ui)->compact) {
                    nk_ui_text_role(ui, LIBRARY_ID_DEMOS_EYEBROW, NK_UI_STR(LIBRARY_DEMOS_HEADING),
                                    NK_UI_TYPE_TILE_TITLE, theme->paper);
                } else {
                    nk_ui_eyebrow(ui, LIBRARY_ID_DEMOS_EYEBROW, NK_UI_STR(LIBRARY_DEMOS_HEADING));
                    nk_ui_text(ui, LIBRARY_ID_DEMOS_LEAD,
                               nk_ui_text_clamp(ui,
                                                NK_UI_STR(LIBRARY_DEMOS_HELP),
                                                &lead, cell, 2),
                               &lead);
                }
                nk_ui_end_container(ui);
            }
        } else if (!upright) {
            nk_ui_spacer(ui, (NkUiId)(LIBRARY_ID_DEMOS_SPACERS + row),
                         sizing_fixed(cell), sizing_fixed(1.0f));
        }
        for (size_t placed = 0u; placed < per_row && next < model->title_count; ++next) {
            if (!model->titles[next].is_demo) continue;
            if (library_demo_card(ui, PLAYER_UI_ID_LIBRARY_ITEM(next), &model->titles[next],
                                  cell)) {
                result = action(PLAYER_UI_ACTION_OPEN_TITLE, next, PLAYER_UI_PRIMARY_NONE);
            }
            ++placed;
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return result;
}

/* The library stores local wall time. Use calendar days, never a 24-hour
   subtraction across a daylight saving change. Sorting keeps the original. */
static int month_days(int year, int month) {
    static const int days[] = {31,28,31,30,31,30,31,31,30,31,30,31};
    return days[month-1] + (month == 2 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
}

static bool format_date(NkUi *ui, const char *stamp, char *out, size_t cap, const char *seconds,
                        bool in_sentence) {
    static const char *const months[] = {
        NK_UI_STR(DATE_JANUARY), NK_UI_STR(DATE_FEBRUARY), NK_UI_STR(DATE_MARCH),
        NK_UI_STR(DATE_APRIL), NK_UI_STR(DATE_MAY), NK_UI_STR(DATE_JUNE),
        NK_UI_STR(DATE_JULY), NK_UI_STR(DATE_AUGUST), NK_UI_STR(DATE_SEPTEMBER),
        NK_UI_STR(DATE_OCTOBER), NK_UI_STR(DATE_NOVEMBER), NK_UI_STR(DATE_DECEMBER)
    };
    const NkUiBarStatus *now = nk_ui_bar_status(ui);
    int y, m, d, hour = 0, minute = 0;
    size_t len = stamp ? strlen(stamp) : 0;
    if ((len != 10 && len != 16) || stamp[4] != '-' || stamp[7] != '-' ||
        (len == 16 && (stamp[10] != ' ' || stamp[13] != ':'))) return false;
    for (size_t i = 0; i < len; ++i)
        if (i != 4 && i != 7 && i != 10 && i != 13 && (stamp[i] < '0' || stamp[i] > '9')) return false;
    if (sscanf(stamp, "%4d-%2d-%2d", &y, &m, &d) != 3 ||
        !y || !m || m > 12 || !d || d > month_days(y, m)) return false;
    if (len == 16 && (sscanf(stamp + 11, "%2d:%2d", &hour, &minute) != 2 ||
                      hour > 23 || minute > 59)) return false;
    bool today = y == now->year && m == now->month && d == now->day;
    bool yesterday = now->day == 1 ?
        d == month_days(y, m) && y + (m == 12) == now->year && m % 12 + 1 == now->month :
        y == now->year && m == now->month && d + 1 == now->day;
    char day[64];
    if (today || yesterday) {
        const char *relative = in_sentence
            ? (today ? NK_UI_STR(DATE_IN_SENTENCE_TODAY) : NK_UI_STR(DATE_IN_SENTENCE_YESTERDAY))
            : (today ? NK_UI_STR(DATE_THIS_DAY) : NK_UI_STR(DATE_PREVIOUS_DAY));
        snprintf(day, sizeof(day), "%s", relative);
    } else if (y == now->year) {
        snprintf(day, sizeof(day), NK_UI_STR(DATE_DAY), months[m - 1], d);
    } else {
        snprintf(day, sizeof(day), NK_UI_STR(OLDER_SAVES_DATE_FORMAT), months[m - 1], d, y);
    }
    if (len == 16 && (today || yesterday || seconds)) {
        char clock[32];
        int h = now->twelve_hour ? (hour + 11) % 12 + 1 : hour;
        /* Keep backup times distinct even when two copies share a minute. */
        if (seconds) {
            snprintf(clock, sizeof(clock), !now->twelve_hour ? NK_UI_STR(DATE_SECONDS_24) :
                     hour < 12 ? NK_UI_STR(DATE_SECONDS_AM) : NK_UI_STR(DATE_SECONDS_PM),
                     h, minute, seconds);
        } else {
            snprintf(clock, sizeof(clock), !now->twelve_hour ? NK_UI_STR(SHARED_CLOCK_24) :
                     hour < 12 ? NK_UI_STR(SHARED_CLOCK_AM) : NK_UI_STR(SHARED_CLOCK_PM), h, minute);
        }
        snprintf(out, cap, NK_UI_STR(DATE_WITH_CLOCK), day, clock);
    } else {
        snprintf(out, cap, "%s", day);
    }
    return true;
}

bool scr_local_date(NkUi *ui, const char *stamp, char *out, size_t cap, const char *seconds) {
    return format_date(ui, stamp, out, cap, seconds, false);
}

const char *scr_date_label(NkUi *ui, const char *stamp) {
    char text[96];
    /* Disc-list headers may append a time with hyphens. A version without
       a calendar date remains a version. Never show malformed timestamps. */
    char minute[17];
    if (stamp && strlen(stamp) == 19 && stamp[10] == ' ' &&
        (stamp[13] == '-' || stamp[13] == ':') && stamp[16] == stamp[13] &&
        stamp[17] >= '0' && stamp[17] <= '5' && stamp[18] >= '0' && stamp[18] <= '9') {
        memcpy(minute, stamp, 16);
        minute[13] = ':';
        minute[16] = 0;
        return scr_local_date(ui, minute, text, sizeof(text), NULL) ? nk_ui_frame_text(ui, text) :
               NK_UI_STR(DATE_UNKNOWN);
    }
    if (scr_local_date(ui, stamp, text, sizeof(text), NULL)) return nk_ui_frame_text(ui, text);
    if (stamp && strlen(stamp) >= 10 && stamp[4] == '-' && stamp[7] == '-')
        return NK_UI_STR(DATE_UNKNOWN);
    return safe_text(stamp, NK_UI_STR(DATE_UNKNOWN));
}

bool scr_last_played(NkUi *ui, const char *stamp, char *out, size_t cap) {
    char date[96];
    if (!format_date(ui, stamp, date, sizeof(date), NULL, true)) return false;
    snprintf(out, cap, NK_UI_STR(LIBRARY_LAST_PLAYED), date);
    return true;
}

/* Play is the existing checked action, including the old-build question.
   Every other state opens the game, where checks and recovery are explained. */
static PlayerUiAction library_launch(NkUi *ui, const PlayerUiLibraryModel *model,
                                     const NkUiPageSize *p, size_t index, bool solo) {
    const PlayerUiTitle *game = &model->titles[index];
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, index, PLAYER_UI_PRIMARY_NONE);
    float room = model->logical_width - 2*p->inset;
    float z = nk_ui_text_scale(ui);
    bool stack = solo || (p->portrait && (p->large || room < 310));
    bool play = game->primary_action_enabled && game->primary_action == PLAYER_UI_PRIMARY_PLAY;
    bool setup = game->primary_action == PLAYER_UI_PRIMARY_BUILD;
    const char *verb = play ? NK_UI_STR(WIZARD_PLAY) : setup ? NK_UI_STR(LIBRARY_SET_UP) :
                       NK_UI_STR(LIBRARY_OPEN);
    const char *name = safe_text(game->title, NK_UI_STR(LIBRARY_UNTITLED_GAME));
    float gap = p->portrait ? 6 : 12;
    float primary = p->portrait && setup ? 104*z : p->play_width;
    float secondary = p->more_width;
    if (p->portrait && stack) {
        NkUiTextStyle label = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, theme->paper);
        if (room - primary - gap >= nk_ui_text_width(ui, NK_UI_STR(LIBRARY_GAME_PAGE), &label) + 48)
            secondary = room - primary - gap;
    }
    if (!p->portrait && (z > 1.5f || primary + secondary + gap + 180 > room)) secondary = p->target;
    float buttons = primary + secondary + gap;
    char last[128];
    const char *status = safe_text(game->library_status, game->disc_id);
    if (game->setting_up && game->setup_percent >= 0) {
        snprintf(last, sizeof(last), NK_UI_STR(LIBRARY_SETTING_UP), game->setup_percent);
        status = last;
    } else if (play && scr_last_played(ui, game->last_played, last, sizeof(last))) {
        status = last;
    } else if (play || game->older_save_detail) status = game->disc_id;
    NkUiLayout dock = layout_make(stack ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
        sizing_grow(), solo ? sizing_fit() : sizing_fixed(p->launch), p->portrait ? 8 : 20);
    dock.align_y = NK_UI_ALIGN_CENTER;
    if (solo) dock.align_x = NK_UI_ALIGN_CENTER;
    if (!solo) dock.padding_left = dock.padding_right = p->inset;
    NkUiStyle fill = {.fill_rgba = solo ? 0 : NK_UI_DOCK_COLOR};
    if (!solo) scr_rule(ui, nk_ui_child_id(LIBRARY_ID_DOCK, 1), false, theme->line);
    if (!nk_ui_begin_container(ui, LIBRARY_ID_DOCK, &dock, &fill)) return result;
    float text_w = stack ? room : room - buttons - dock.gap;
    NkUiLayout text = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(fmaxf(1,text_w)), sizing_fit(), 5);
    if (solo) text.align_x = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, nk_ui_child_id(LIBRARY_ID_DOCK, 2), &text, NULL)) {
        NkUiTextStyle line = scr_type(NK_UI_FONT_BODY, p->portrait || z > 1.5f ? p->caption : p->body, theme->muted);
        int least = 14;
        if (!solo) {
            /* Keep the actions on screen. Give a wrapped name the space
               normally used for the date before fitting this second copy
               more tightly. The caption in the shelf stays at full size. */
            float available = p->launch - 12;
            if (stack) available -= dock.gap + roundf(fmaxf(p->target, p->body*z*NK_UI_COMMAND_HEIGHT_EM));
            for (;;) {
                NkUiTextStyle label = scr_type(NK_UI_FONT_DISPLAY_BOLD, least, theme->paper);
                label.line_height = ceilf(1.1f*least);
                int lines = nk_ui_text_wrap(ui, name, &label, text_w, NULL);
                float height = lines*nk_ui_line_height(ui, &label);
                if (lines == 1 || height <= available || least <= 9) {
                    int details = status && z > 1.5f && p->portrait ?
                                  nk_ui_text_wrap(ui, status, &line, text_w, NULL) : 1;
                    if (height + text.gap + fminf(details, 2)*nk_ui_line_height(ui, &line) > available)
                        status = NULL;
                    break;
                }
                --least;
            }
        }
        scr_name(ui, nk_ui_child_id(LIBRARY_ID_DOCK, 3), name, text_w,
                 solo ? (p->portrait ? 30 : 44) : p->name, least, theme->paper, solo);
        if (status && *status) {
            line.center = solo;
            nk_ui_text(ui, nk_ui_child_id(LIBRARY_ID_DOCK, 4),
                       nk_ui_text_clamp(ui, status, &line, text_w, z > 1.5f && p->portrait ? 2 : 1), &line);
        }
        nk_ui_end_container(ui);
    }
    NkUiLayout actions = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), gap);
    actions.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, nk_ui_child_id(LIBRARY_ID_DOCK, 5), &actions, NULL)) {
        bool launch = scr_command(ui, PLAYER_UI_ID_LIBRARY_PLAY, p,
                                  play ? SCR_PLAY : setup ? SCR_BOX : SCR_NONE, verb, primary,
                                  NK_UI_BUTTON_PRIMARY, false);
        nk_ui_access_add(ui, PLAYER_UI_ID_LIBRARY_PLAY, name);
        bool small = secondary == p->target;
        bool open = scr_command(ui, PLAYER_UI_ID_LIBRARY_OPEN, p, small ? SCR_MORE : SCR_NEXT,
                                small ? NULL : NK_UI_STR(LIBRARY_GAME_PAGE), secondary, 0, small);
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_OPEN, NK_UI_STR(LIBRARY_GAME_PAGE));
        nk_ui_access_add(ui, PLAYER_UI_ID_LIBRARY_OPEN, name);
        launch |= nk_ui_take_event(ui, NK_UI_EV_DETAILS, NULL);
        if (launch && play) result = action(PLAYER_UI_ACTION_PRIMARY, index, PLAYER_UI_PRIMARY_PLAY);
        else if (open || launch) result.kind = PLAYER_UI_ACTION_OPEN_TITLE;
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    return result;
}

/* A path can differ beyond the tile's text width. Show it whole for the card under
   the pointer or with keyboard/controller focus, without moving its hit target. */
static void library_image_preview(NkUi *ui, const char *path, float width, float height,
                                  float gutter) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const float card_width = width - 2.0f * gutter;
    NkUiLayout layer = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fixed(height), 0.0f);
    NkUiLayout card = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(card_width), sizing_fit(), 0.0f);
    NkUiStyle box = {0};
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    layer.align_x = NK_UI_ALIGN_CENTER;
    layer.align_y = NK_UI_ALIGN_END;
    layer.padding_bottom = NK_UI_PROMPT_BAR_HEIGHT + NK_UI_SPACE_3;
    card.padding_left = card.padding_right = NK_UI_SPACE_4;
    card.padding_top = card.padding_bottom = NK_UI_SPACE_2;
    box.fill_rgba = theme->surface_raised;
    box.border_rgba = theme->line_strong;
    box.border_width = NK_UI_BORDER_HAIRLINE;
    box.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!nk_ui_begin_overlay(ui, LIBRARY_ID_IMAGE_PREVIEW, &layer, NULL, 12)) return;
    if (nk_ui_begin_container(ui, nk_ui_child_id(LIBRARY_ID_IMAGE_PREVIEW, 1u), &card, &box)) {
        nk_ui_text(ui, nk_ui_child_id(LIBRARY_ID_IMAGE_PREVIEW, 2u),
                   nk_ui_text_break_path(ui, path, &text, card_width - 2.0f * NK_UI_SPACE_4), &text);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

NkUiId player_ui_library_find_box(void) { return LIBRARY_ID_FIND_BOX; }

static const char *const filter_names[] = {
    NK_UI_STR(SETTINGS_ALL_GAMES), NK_UI_STR(TITLE_READY),
    NK_UI_STR(ADAPTER_LIBRARY_NEEDS_SETUP), NK_UI_STR(LIBRARY_ACE_GAMES)
};

bool player_ui_library_matches(const PlayerUiTitle *game, PlayerUiFilter filter) {
    switch (filter) {
        case PLAYER_UI_SHOW_READY:
            return game->primary_action_enabled && game->primary_action == PLAYER_UI_PRIMARY_PLAY;
        case PLAYER_UI_SHOW_SETUP:
            return game->primary_action == PLAYER_UI_PRIMARY_BUILD ||
                   game->package_state == PLAYER_UI_PACKAGE_MISSING;
        case PLAYER_UI_SHOW_ACE:
            return game->play_badge && !strcmp(game->play_badge, NK_UI_STR(ADAPTER_MODE_ACE));
        default: return true;
    }
}

static PlayerUiAction library_filters(NkUi *ui, const PlayerUiLibraryModel *m,
                                       const NkUiPageSize *p) {
    PlayerUiAction result = {0};
    float pad = p->portrait ? p->inset : 32;
    float room = p->panel - 2 * pad;
    NkUiLayout panel = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(p->panel), sizing_grow(), 0);
    panel.scroll = panel.scroll_bar = true;
    panel.padding_left = panel.padding_right = pad;
    panel.padding_top = panel.padding_bottom = p->gap;
    NkUiStyle fill = {.fill_rgba = nk_ui_theme(ui)->surface};
    if (!nk_ui_begin_container(ui, LIBRARY_ID_BODY, &panel, &fill)) return result;
    if (scr_command(ui, PLAYER_UI_ID_LIBRARY_FILTER, p, SCR_BACK, NK_UI_STR(LIBRARY_FILTER),
                    0, 0, true)) result.kind = PLAYER_UI_ACTION_LIBRARY_FILTER;
    for (int i = 0; i < PLAYER_UI_SHOW_COUNT; ++i) {
        bool selected = i == (int)m->filter;
        if (scr_row(ui, PLAYER_UI_ID_LIBRARY_SHOW + i, p, filter_names[i], NULL,
                    selected ? NK_UI_STR(LIBRARY_SELECTED) : NULL, room,
                    selected ? SCR_SELECTED : SCR_VALUE, 0, SCR_NONE)) {
            result.kind = PLAYER_UI_ACTION_LIBRARY_SHOW;
            result.choice_index = i;
        }
    }
    if (m->sort_label && scr_row(ui, PLAYER_UI_ID_LIBRARY_SORT, p, NK_UI_STR(LIBRARY_SORT),
                                 NULL, m->sort_label, room, SCR_VALUE, 0, SCR_NONE))
        result.kind = PLAYER_UI_ACTION_CYCLE_SORT;
    if (scr_row(ui, PLAYER_UI_ID_LIBRARY_VIEW, p,
                m->list ? NK_UI_STR(LIBRARY_VIEW_GRID) : NK_UI_STR(LIBRARY_VIEW_LIST),
                NULL, NULL, room, SCR_VALUE, 0, SCR_NONE)) result.kind = PLAYER_UI_ACTION_LIBRARY_VIEW;
    nk_ui_end_container(ui);
    return result;
}

static PlayerUiAction library_heading(NkUi *ui, const PlayerUiLibraryModel *m,
                                      const NkUiPageSize *p, size_t games) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0, PLAYER_UI_PRIMARY_NONE);
    const uint32_t tool = NK_UI_BUTTON_NOT_DEFAULT;
    float width = m->logical_width - 2 * p->inset;
    float room = width / nk_ui_text_scale(ui);
    bool phone = p->portrait;
    bool paged = m->performance && games > m->page_size;
    bool many = (m->game_total ? m->game_total : games) > 3 || m->filter;
    bool view = (many || games) && !m->find_open && (!phone || room >= 370);
    char count[128];
    if (m->find_open) {
        snprintf(count, sizeof(count), NK_UI_STR(LIBRARY_FILTERED_TITLE_COUNT), games,
                 m->game_total, m->game_total == 1 ? "" : NK_UI_STR(LIBRARY_TITLE_PLURAL_SUFFIX));
    } else if (games || m->filter) snprintf(count, sizeof(count), NK_UI_STR(LIBRARY_COUNT), games);
    else snprintf(count, sizeof(count), "%s", NK_UI_STR(LIBRARY_NO_GAMES));
    NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), phone ? 4 : 12);
    head.align_y = NK_UI_ALIGN_CENTER;
    head.padding_left = head.padding_right = p->inset;
    head.padding_top = phone ? 8 : m->logical_height <= 600 ? 4 : roundf(18 * p->base);
    head.padding_bottom = phone || m->logical_height <= 600 ? 0 : 4;
    head.height.min = fmaxf(p->target, ceilf(ceilf(p->heading * 1.2f) * nk_ui_text_scale(ui))) +
                      head.padding_top + head.padding_bottom;
    if (!nk_ui_begin_container(ui, LIBRARY_ID_HEAD, &head, NULL)) return result;
    bool tight = phone && (room < 345 || games >= 100 || m->filter || !games);
    NkUiLayout words = layout_make(tight ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                   sizing_fit(), sizing_fit(), tight ? 0 : phone ? 6 : 12);
    words.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, LIBRARY_ID_COUNT, &words, NULL)) {
        if (!m->find_open || room > 570) {
            const char *name = m->filter ? filter_names[m->filter] : NK_UI_STR(SHARED_NAV_LIBRARY);
            NkUiTextStyle title = scr_type(NK_UI_FONT_DISPLAY_BOLD, tight ? 21 : p->heading, theme->paper);
            float available = width - (3 + view) * (p->target + head.gap);
            if (phone && m->filter)
                scr_name(ui, LIBRARY_ID_HEADING, name, available, 21, 14, theme->paper, false);
            else nk_ui_text(ui, LIBRARY_ID_HEADING, name, &title);
        }
        NkUiTextStyle number = scr_type(NK_UI_FONT_MONO_MEDIUM, tight || m->find_open ? 13 : 17,
                                        theme->muted);
        nk_ui_text(ui, LIBRARY_ID_COUNT_TEXT, count, &number);
        nk_ui_end_container(ui);
    }
    if (m->online_players && !m->find_open && room >= 900) {
        char players[96];
        if (m->online_nakagawa >= PLAYER_UI_NAKAGAWA_PLAYERS_MIN)
            snprintf(players, sizeof(players), NK_UI_STR(LIBRARY_PLAYERS_NAKAGAWA_FORMAT),
                     m->online_players, m->online_nakagawa);
        else snprintf(players, sizeof(players), NK_UI_STR(LIBRARY_PLAYERS_FORMAT), m->online_players);
        nk_ui_text_role(ui, LIBRARY_ID_PLAYERS_TEXT, players, NK_UI_TYPE_CAPTION, theme->muted);
    }
    nk_ui_spacer(ui, LIBRARY_ID_HEAD_SPACER, sizing_grow(), sizing_fixed(1));
    if (phone && games && !m->find_open) {
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_FIND, p, SCR_FIND, NULL, p->target, tool, true))
            result.kind = PLAYER_UI_ACTION_FIND_OPEN;
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_FIND, NK_UI_STR(LIBRARY_FIND));
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_ADD, p, SCR_ADD, NULL, p->target, tool, true))
            result.kind = PLAYER_UI_ACTION_ADD_DISC;
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_ADD, NK_UI_STR(COLLECTION_SOURCE));
    }
    if (many && m->sort_label && !phone && !paged) {
        bool label = !phone && room > 615 && !paged;
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_SORT, p, SCR_SORT, label ? m->sort_label : NULL,
                        label ? 0 : p->target, tool, true)) result.kind = PLAYER_UI_ACTION_CYCLE_SORT;
        access_row(ui, PLAYER_UI_ID_LIBRARY_SORT, NK_UI_STR(LIBRARY_SORT), m->sort_label, NULL);
    }
    if (many && m->sort_label) {
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_FILTER, p, SCR_FILTER, NULL, p->target, tool, true))
            result.kind = PLAYER_UI_ACTION_LIBRARY_FILTER;
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_FILTER, NK_UI_STR(LIBRARY_FILTER));
    }
    if (view) {
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_VIEW, p, m->list ? SCR_GRID : SCR_LIST,
                        NULL, p->target, tool, true)) result.kind = PLAYER_UI_ACTION_LIBRARY_VIEW;
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_VIEW,
                         m->list ? NK_UI_STR(LIBRARY_VIEW_GRID) : NK_UI_STR(LIBRARY_VIEW_LIST));
    }
    bool inline_pager = paged && !phone && room >= 580 && !m->find_open;
    if (!inline_pager) nk_ui_end_container(ui);
    if (paged) {
        NkUiLayout pager = layout_make(NK_UI_LAYOUT_ROW, inline_pager ? sizing_fit() : sizing_grow(),
                                        sizing_fit(), 4);
        pager.align_x = pager.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, LIBRARY_ID_PAGER, &pager, NULL)) {
            size_t first = m->page_index * m->page_size, last = first + m->page_size;
            if (scr_command(ui, PLAYER_UI_ID_LIBRARY_PAGE_PREVIOUS, p, SCR_BACK, NULL, p->target,
                            tool | (first ? 0 : NK_UI_BUTTON_DISABLED), true))
                result.kind = PLAYER_UI_ACTION_PAGE_PREVIOUS;
            nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_PAGE_PREVIOUS, NK_UI_STR(LIBRARY_PREVIOUS));
            snprintf(count, sizeof(count), NK_UI_STR(LIBRARY_RANGE), first+1, last < games ? last : games, games);
            NkUiTextStyle range = scr_type(NK_UI_FONT_BODY, p->caption, theme->muted);
            range.wrap = false;
            nk_ui_text(ui, LIBRARY_ID_PAGE_LABEL, count, &range);
            if (scr_command(ui, PLAYER_UI_ID_LIBRARY_PAGE_NEXT, p, SCR_NEXT, NULL, p->target,
                            tool | (last < games ? 0 : NK_UI_BUTTON_DISABLED), true))
                result.kind = PLAYER_UI_ACTION_PAGE_NEXT;
            nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_PAGE_NEXT, NK_UI_STR(LIBRARY_NEXT));
            nk_ui_end_container(ui);
        }
    }
    if (inline_pager) nk_ui_end_container(ui);
    return result;
}

static PlayerUiActionKind library_menu(NkUi *ui, const PlayerUiLibraryModel *m,
                                        const NkUiPageSize *p, float room, bool games) {
    PlayerUiActionKind result = PLAYER_UI_ACTION_NONE;
    NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(p->bar), 10);
    head.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, LIBRARY_ID_TOP, &head, NULL)) {
        if (scr_command(ui, PLAYER_UI_ID_LIBRARY_MENU, p, SCR_BACK, NULL, p->target, 0, true))
            result = PLAYER_UI_ACTION_LIBRARY_MENU;
        nk_ui_access_set(ui, PLAYER_UI_ID_LIBRARY_MENU, NK_UI_STR(LIBRARY_CLOSE_MENU));
        scr_name(ui, LIBRARY_ID_HEADING, NK_UI_STR(LIBRARY_PAGE_MENU),
                 room - p->target - 64, 24, 14, nk_ui_theme(ui)->paper, false);
        nk_ui_spacer(ui, LIBRARY_ID_HEAD_SPACER, sizing_grow(), sizing_fixed(1));
        scr_brand(ui, LIBRARY_ID_TOP, p, false, false);
        nk_ui_end_container(ui);
    }
    scr_rule(ui, LIBRARY_ID_HEAD, false, nk_ui_theme(ui)->line);
    if (games && !m->find_open && scr_row(ui, PLAYER_UI_ID_LIBRARY_FIND, p, NK_UI_STR(LIBRARY_FIND),
                                          NULL, NULL, room, SCR_LINK, 0, SCR_FIND))
        result = PLAYER_UI_ACTION_FIND_OPEN;
    if (scr_row(ui, PLAYER_UI_ID_LIBRARY_ADD, p, NK_UI_STR(LIBRARY_ADD_GAME),
                NULL, NULL, room, SCR_LINK, 0, SCR_ADD))
        result = PLAYER_UI_ACTION_ADD_DISC;
    if (games && scr_row(ui, PLAYER_UI_ID_LIBRARY_VIEW, p,
                         m->list ? NK_UI_STR(LIBRARY_VIEW_GRID) : NK_UI_STR(LIBRARY_VIEW_LIST),
                         NULL, NULL, room, SCR_VALUE, 0, m->list ? SCR_GRID : SCR_LIST))
        result = PLAYER_UI_ACTION_LIBRARY_VIEW;
    PlayerUiActionKind link = scr_menu_links(ui, p, room);
    return link ? link : result;
}

/* Only one message owns the strip. On a narrow screen wrap whole
   actions, never a clipped hit target or a second message. */
static bool notice_button(NkUi *ui, NkUiFlowRow *flow, NkUiId id, const char *label) {
    uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT;
    nk_ui_flow_item(ui, flow, nk_ui_button_width(ui, label, flags));
    return nk_ui_button(ui, id, label, flags);
}

static bool library_notice(NkUi *ui, const PlayerUiLibraryModel *m, float room, PlayerUiAction *out) {
    if (m->import_line) {
        if (scr_import_line(ui, m->import_line, room))
            *out = action(PLAYER_UI_ACTION_CANCEL_IMPORT, 0, PLAYER_UI_PRIMARY_NONE);
        return false;
    }
    bool verify = m->verify_notice && *m->verify_notice;
    bool rebuild = m->rebuild_notice && *m->rebuild_notice;
    bool warning = m->library_notice && *m->library_notice;
    bool update = !m->find_open && m->update_notice && *m->update_notice;
    size_t count = m->notice_count ? m->notice_count : (size_t)(verify + rebuild + warning + update);
    if (!count) return false;
    verify = verify && m->notice_index == 0;
    rebuild = rebuild && m->notice_index == (size_t)(m->verify_notice && *m->verify_notice);
    const char *message = verify ? m->verify_notice : rebuild ? m->rebuild_notice :
                          update && m->notice_index == count - 1 ? NULL : m->library_notice;
    NkUiFlowRow flow;
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_2);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_flow_begin(ui, &flow, verify ? LIBRARY_ID_VERIFY : LIBRARY_ID_REBUILD, &row, room))
        return false;
    if (message && *message) {
        const NkUiTheme *theme = nk_ui_theme(ui);
        NkUiTypeRole role = rebuild && nk_ui_text_scale(ui) > 1.5f && room < 1000
            ? NK_UI_TYPE_FOOTNOTE : NK_UI_TYPE_BODY_S;
        NkUiTextStyle text = nk_ui_type(role, verify && m->verify_offers_cancel ?
                                        theme->muted : theme->warning);
        NkUiId id = verify ? LIBRARY_ID_VERIFY_TEXT : rebuild ? LIBRARY_ID_REBUILD_TEXT : LIBRARY_ID_NOTICE;
        float width = fminf(room, ceilf(nk_ui_text_width(ui, message, &text)) + 1);
        nk_ui_flow_item(ui, &flow, width);
        NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), 0);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1), &column, NULL)) {
            nk_ui_text(ui, id, nk_ui_text_break(ui, message, &text, width), &text);
            nk_ui_end_container(ui);
        }
        if (verify) {
            bool cancel = m->verify_offers_cancel;
            if (notice_button(ui, &flow, cancel ? PLAYER_UI_ID_DISC_VERIFY_CANCEL : PLAYER_UI_ID_DISC_VERIFY_HIDE,
                              cancel ? NK_UI_STR(LIBRARY_CANCEL) : NK_UI_STR(LIBRARY_HIDE)))
                *out = action(PLAYER_UI_ACTION_DISC_VERIFY, 0, (PlayerUiPrimaryAction)
                              (cancel ? PLAYER_UI_DISC_VERIFY_CANCEL : PLAYER_UI_DISC_VERIFY_HIDE));
        } else if (rebuild) {
            if (m->rebuild_notice_offers_all) {
                if (notice_button(ui, &flow, PLAYER_UI_ID_LIBRARY_REBUILD_ALL, NK_UI_STR(LIBRARY_REBUILD_ALL)))
                    *out = action(PLAYER_UI_ACTION_REBUILD, 0, (PlayerUiPrimaryAction)PLAYER_UI_REBUILD_ALL);
                if (notice_button(ui, &flow, PLAYER_UI_ID_LIBRARY_REBUILD_HIDE, NK_UI_STR(LIBRARY_HIDE)))
                    *out = action(PLAYER_UI_ACTION_REBUILD, 0, (PlayerUiPrimaryAction)PLAYER_UI_REBUILD_HIDE_BANNER);
            }
            if (m->rebuild_notice_offers_queue &&
                notice_button(ui, &flow, PLAYER_UI_ID_LIBRARY_QUEUE, NK_UI_STR(LIBRARY_QUEUE)))
                *out = action(PLAYER_UI_ACTION_QUEUE, 0, (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_OPEN);
        }
    } else if (update && notice_button(ui, &flow, PLAYER_UI_ID_LIBRARY_UPDATE_NOTICE, m->update_notice)) {
        *out = action(PLAYER_UI_ACTION_SETTINGS, 0, (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_OPEN_UPDATES);
    }
    if (count > 1) {
        char next[64];
        if (room < 500 * nk_ui_text_scale(ui))
            snprintf(next, sizeof(next), "%s", NK_UI_STR(LIBRARY_NEXT_SHORT));
        else
            snprintf(next, sizeof(next), NK_UI_STR(LIBRARY_NEXT_NOTICE), m->notice_index + 1, count);
        if (notice_button(ui, &flow, PLAYER_UI_ID_LIBRARY_NOTICE, next))
            out->kind = PLAYER_UI_ACTION_LIBRARY_NOTICE;
    }
    nk_ui_flow_end(ui, &flow);
    return true;
}

PlayerUiAction player_ui_screen_library(NkUi *ui, const PlayerUiLibraryModel *model) {
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0, PLAYER_UI_PRIMARY_NONE);
    if (!ui || !model) return result;
    PlayerUiLibraryModel view = *model;
    if (view.logical_width <= 80) view.logical_width = 1280;
    if (view.logical_height <= 80) view.logical_height = 800;
    if (!view.visible || !nk_ui_screen_cache_of(ui, library_free_rows))
        player_ui_library_window(ui, &view, false);
    model = &view;
    float width = model->logical_width, height = model->logical_height;
    float z = nk_ui_text_scale(ui);
    NkUiPageSize p = nk_ui_page(width, height, z);
    const NkUiTheme *theme = nk_ui_theme(ui);
    float gutter = p.inset, room = width - 2*gutter;
    size_t demo_count = player_ui_library_demo_count(model->titles, model->title_count);
    size_t game_count = player_ui_library_grid_count(model);
    bool has_games = game_count > 0 || model->find_open || model->filter;
    bool solo = game_count == 1 && !model->find_open && !model->list;
    bool prompts = !p.portrait && !nk_ui_touch_input(ui) &&
                   (model->find_open || !game_count || nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS);
    float footer = prompts ? NK_UI_PROMPT_BAR_HEIGHT : 0;
    size_t columns = model->columns;
    size_t selected = model->selected_index;
    if (player_ui_library_grid_position(model, selected) >= model->title_count)
        selected = player_ui_library_grid_title(model, 0);
    const char *hovered_image = NULL, *focused_image = NULL;
    bool hovered_title = false;
    float pointer_x, pointer_y;
    bool pointing = nk_ui_pointer_at(ui, &pointer_x, &pointer_y);
    UiKeyboardPad find_pad = {0};
    nk_ui_page_background(ui, LIBRARY_ID_WAVES, (NkUiRect){0,0,width,height}, theme->surface,
                          NULL, !model->performance);
    if (model->list && model->backdrop)
        (void)nk_ui_backdrop(ui, LIBRARY_ID_BACKDROP, (NkUiRect){0,0,width,height},
                             model->backdrop, model->backdrop_shown);
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0);
    if (!nk_ui_begin_container(ui, LIBRARY_ID_ROOT, &layout, NULL)) return result;
    if (model->filters) {
        result = library_filters(ui, model, &p);
        nk_ui_end_container(ui);
        return result;
    }
    if (model->menu) {
        layout.padding_left = layout.padding_right = gutter;
        layout.scroll = true;
        if (nk_ui_begin_container(ui, LIBRARY_ID_BODY, &layout, NULL)) {
            result.kind = library_menu(ui, model, &p, room, has_games);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
        return result;
    }
    if (model->find_open && model->find_keyboard) ui_keyboard_take_pad(ui, &find_pad);
    result.kind = scr_mast(ui, LIBRARY_ID_TOP, &p, width, PLAYER_UI_ROUTE_LIBRARY,
                           has_games && !model->find_open, false, -1);
    PlayerUiAction heading = library_heading(ui, model, &p, game_count);
    if (heading.kind != PLAYER_UI_ACTION_NONE) result = heading;
    layout.padding_left = layout.padding_right = gutter;
    layout.padding_top = layout.padding_bottom = has_games ? 11 : 0;
    if (!has_games && p.portrait) layout.padding_bottom = p.gap;
    layout.gap = !has_games && p.large ? 6 : 12;
    layout.scroll = layout.scroll_bar = true;
    if (nk_ui_begin_container(ui, LIBRARY_ID_BODY, &layout, NULL)) {
        bool has_notice = library_notice(ui, model, room, &result);
        if (model->find_open) {
            PlayerUiAction key = library_find_box(ui, model, &find_pad);
            if (key.kind != PLAYER_UI_ACTION_NONE) result = key;
        }
        if (model->find_open && game_count == 0u) {
            char none[160];
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
            (void)snprintf(none, sizeof(none), NK_UI_STR(LIBRARY_FIND_NO_MATCH_FORMAT),
                           safe_text(model->find_query, ""));
            nk_ui_text(ui, LIBRARY_ID_NO_MATCH, nk_ui_text_clamp(ui, none, &text,
                                                              width - 2.0f * gutter, 1),
                       &text);
        } else if (!game_count && model->filter) {
            if (scr_row(ui, PLAYER_UI_ID_LIBRARY_SHOW, &p, NK_UI_STR(SETTINGS_ALL_GAMES),
                        NK_UI_STR(LIBRARY_MATCH_NONE), NULL, room, SCR_VALUE, 0, SCR_NONE))
                result.kind = PLAYER_UI_ACTION_LIBRARY_SHOW, result.choice_index = 0;
        } else if (!has_games) {
            /* Reserve the wrapped warning's real height, including at large type. */
            float notice_height = has_notice ? LIBRARY_NOTICE_ROW_HEIGHT : 0;
            if (has_notice && model->library_notice) {
                NkUiTextStyle note = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
                notice_height = fmaxf(notice_height, library_text_lines(ui, model->library_notice,
                                       &note, room) * nk_ui_line_height(ui, &note) + layout.gap);
            }
            float room = height - p.bar - footer -
                         NK_UI_BODY_PAD_TOP - NK_UI_BODY_PAD_BOTTOM -
                         library_heading_row_height(nk_ui_text_scale(ui)) - NK_UI_SPACE_4 -
                         notice_height -
                         (model->import_line != NULL ? LIBRARY_NOTICE_ROW_HEIGHT : 0.0f) -
                         library_demos_height(demo_count, columns, nk_ui_text_scale(ui));
            PlayerUiAction empty = library_empty(ui, width - 2.0f * gutter, room, model);
            if (empty.kind != PLAYER_UI_ACTION_NONE) result = empty;
        } else {
            Shelf s = library_layout(ui, model, game_count);
            const ShelfRows *rows = nk_ui_screen_cache_of(ui, library_free_rows);
            if (!rows || rows->capacity < game_count) {
                nk_ui_end_container(ui);
                nk_ui_end_container(ui);
                return result;
            }
            const ShelfEntry *entry = rows->entry;
            size_t start = model->first;
            size_t visible = start < game_count ? game_count - start : 0;
            if (visible > model->visible) visible = model->visible;
            layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0);
            size_t total = (game_count + columns - 1) / columns;
            if (s.centered && (solo || entry[total].top <= s.available + s.row_gap)) {
                layout.height = sizing_grow();
                layout.align_y = NK_UI_ALIGN_CENTER;
                layout.gap = solo ? 20 : 0;
            }
            if (nk_ui_begin_container(ui, LIBRARY_ID_GRID, &layout, NULL)) {
                if (start && visible && !model->performance)
                    nk_ui_spacer(ui, LIBRARY_ID_BEFORE, sizing_grow(), sizing_fixed(entry[start/columns].top));
                for (size_t row = 0; row * columns < visible; ++row) {
                    size_t at = start / columns + row;
                    float pitch = entry[at + 1].top - entry[at].top;
                    NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                                  sizing_fixed(pitch), s.gap);
                    if (s.centered) line.align_x = NK_UI_ALIGN_CENTER;
                    if (!nk_ui_begin_container(ui, LIBRARY_ID_ROW_BASE + (NkUiId)row, &line, NULL))
                        continue;
                    for (size_t col = 0; col < columns; ++col) {
                        size_t local = row * columns + col;
                        if (local >= visible) break;
                        size_t index = player_ui_library_grid_title(model, start + local);
                        if (index >= model->title_count) continue;
                        const PlayerUiTitle *title = &model->titles[index];
                        NkUiId id = PLAYER_UI_ID_LIBRARY_ITEM(index);
                        NkUiTileSpec tile = {0};
                        tile.title = safe_text(title->title, NK_UI_STR(LIBRARY_UNTITLED_GAME));
                        tile.disc_id = title->disc_id;
                        tile.status_word = title->library_status;
                        tile.badge = title->badge;
                        tile.badge_right = title->play_badge;
                        if (title->older_save_detail && *title->older_save_detail)
                            tile.note_badge = NK_UI_STR(ADAPTER_LIBRARY_OLDER_SAVE);
                        else if (title->render_notice && *title->render_notice)
                            tile.note_badge = NK_UI_STR(LIBRARY_GRAPHICS_NOTE);
                        tile.art = (NkUiArtKind)title->art_kind;
                        bool moving = model->moving_icon && index == model->selected_index;
                        tile.icon = moving ? model->moving_icon : title->icon;
                        if (title->own_settings) tile.mark = scr_symbol_art(SCR_SETTINGS);
                        tile.grey = moving ? NULL : title->grey;
                        tile.needs_setup = title->primary_action == PLAYER_UI_PRIMARY_BUILD ||
                                           title->package_state == PLAYER_UI_PACKAGE_MISSING;
                        tile.building = title->setting_up;
                        tile.percent = title->setup_percent;
                        tile.width = s.cell;
                        tile.height = pitch - s.row_gap;
                        tile.art_height = s.art;
                        tile.list = model->list;
                        tile.solo = s.icons_only;
                        if (model->image_labels && model->image_labels[index] && *model->image_labels[index]) {
                            tile.art_key = safe_text(title->disc_id, "");
                            tile.disc_id = model->image_labels[index];
                        }
                        if (nk_ui_tile(ui, id, &tile))
                            result = action(PLAYER_UI_ACTION_OPEN_TITLE, index, PLAYER_UI_PRIMARY_NONE);
                        if (title->own_settings) nk_ui_access_add(ui, id, NK_UI_STR(PREF_OWN));
                        if (nk_ui_button_focused(ui, id)) {
                            if (!pointing && !nk_ui_touch_input(ui)) selected = index;
                            if (tile.art_key) focused_image = tile.disc_id;
                        }
                        if (nk_ui_hovered(ui, id)) {
                            hovered_title = true;
                            hovered_image = tile.art_key ? tile.disc_id : NULL;
                            if (!nk_ui_touch_input(ui)) selected = index;
                        }
                    }
                    nk_ui_end_container(ui);
                }
                if (start + visible < game_count && !model->performance) {
                    nk_ui_spacer(ui, LIBRARY_ID_AFTER, sizing_grow(),
                                 sizing_fixed(entry[total].top - entry[(start + visible)/columns].top));
                }
                if (solo && selected < model->title_count) {
                    PlayerUiAction go = library_launch(ui, model, &p, selected, true);
                    if (go.kind != PLAYER_UI_ACTION_NONE) result = go;
                }
                nk_ui_end_container(ui);
            }
        }
        if (!model->find_open && demo_count) {
            size_t cells = p.portrait ? 2 : width < 1150 ? 3 : 4;
            PlayerUiAction demo = library_demos(ui, model, width, cells);
            if (demo.kind != PLAYER_UI_ACTION_NONE) result = demo;
        }
        nk_ui_end_container(ui);
    }
    if (hovered_title && result.kind == PLAYER_UI_ACTION_NONE)
        result.title_index = selected;
    else if (result.kind == PLAYER_UI_ACTION_NONE) result.title_index = SIZE_MAX;
    if (game_count && !model->find_open && !solo && selected < model->title_count) {
        PlayerUiAction go = library_launch(ui, model, &p, selected, false);
        if (go.kind != PLAYER_UI_ACTION_NONE) result = go;
    }
    if (prompts) library_prompts(ui, has_games, model->find_open);
    const char *image = hovered_title ? hovered_image : focused_image;
    if (image && !model->find_open) library_image_preview(ui, image, width, height, gutter);
    nk_ui_end_container(ui);
    return result;
}
