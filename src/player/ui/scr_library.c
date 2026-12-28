/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Library: top bar, the LIBRARY heading with its count, a grid of game cards
   ending in the add card (or, with no games yet, the card that starts the setup
   wizard), the TEST THIS PC row with the demos that come with Nakagawa, and the
   prompt bar, over the launcher waves. Sizes and colours come from the design
   system (nk_ui_theme.h, docs/PLAYER_UI_DESIGN.md). */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <stdio.h>
#include <math.h>
#include <string.h>

#define LIBRARY_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_LIBRARY, (offset))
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

/* One row of the TEST THIS PC section: the section's name and one line about it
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
   grow, so a wide window centres the heading, the grid and TEST THIS PC in one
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

/* A control NK_UI_CONTROL_HEIGHT_SMALL high whose text is in `role`: above the design text
   size it grows to that text's line box (nk_ui_line_box). */
static float library_small_control(NkUiTypeRole role, float text_scale) {
    float height = NK_UI_CONTROL_HEIGHT_SMALL;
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
static float library_find_height(float text_scale) {
    float key = library_small_control(NK_UI_TYPE_BODY, text_scale);
    float shift = library_small_control(NK_UI_TYPE_LABEL_S, text_scale);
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

static float library_tile_height(float tile_width, float text_scale) {
    return (float)(int)(tile_width * NK_UI_TILE_ART_RATIO + 0.5f) +
           nk_ui_tile_body_height(text_scale);
}

static size_t library_columns(float width, float text_scale, float minimum) {
    float available = width - 2.0f * library_gutter(width);
    float tile_min = text_scale > 1.0f ? minimum * text_scale : minimum;
    size_t columns = (size_t)((available + NK_UI_TILE_GAP) / (tile_min + NK_UI_TILE_GAP));
    if (columns < 1u) columns = 1u;
    if (columns > NK_UI_TILE_MAX_COLUMNS) columns = NK_UI_TILE_MAX_COLUMNS;
    return columns;
}

/* Demo cards per TEST THIS PC row: the first column holds the section's name. */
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

/* Cards that fit the grid under the heading, with TEST THIS PC under it, or
   with the find box over it. */
size_t player_ui_library_grid_size(float logical_width, float logical_height, bool finding,
                                   size_t demo_count, float text_scale, bool compact,
                                   size_t *columns_out, float *card_height) {
    float width = logical_width > 80.0f ? logical_width : 1280.0f;
    float height = logical_height > 80.0f ? logical_height : 800.0f;
    float minimum = compact && width * 3 > height * 4 ? 196.0f : NK_UI_TILE_MIN_WIDTH;
    size_t columns = library_columns(width, text_scale, minimum);
    float grid_height;
    float tile_height;
    size_t rows;
    if (card_height) *card_height = 0;
    /* Leave two places for the demos at the largest text size. */
    if (compact && columns < 3u) columns = 3u;
    tile_height = library_tile_height(library_tile_width(width, columns), text_scale);
    /* Window minus the bars, the body padding, the heading row and the TEST THIS
       PC section under the grid, or the find box over it. */
    grid_height = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT -
                  NK_UI_BODY_PAD_TOP - NK_UI_BODY_PAD_BOTTOM -
                  library_heading_row_height(text_scale) - NK_UI_SPACE_4 -
                  (finding ? library_find_height(text_scale)
                           : library_demos_height(demo_count, columns, text_scale));
    rows = grid_height > tile_height
        ? (size_t)((grid_height + NK_UI_TILE_ROW_GAP) / (tile_height + NK_UI_TILE_ROW_GAP))
        : 1u;
    if (rows < 1u) rows = 1u;
    if (compact) {
        float pair = floorf((grid_height - NK_UI_TILE_ROW_GAP) / 2.0f);
        float least = nk_ui_tile_body_height(text_scale) - library_line(NK_UI_TYPE_TILE_TITLE, text_scale)
                      + NK_UI_SPACE_6; /* 40 px of art, 16 less padding */
        rows = pair >= least ? 2u : 1u;
        if (card_height) *card_height = rows == 2u ? pair : fmaxf(least, fminf(tile_height, grid_height));
    }
    if (columns_out != NULL) *columns_out = columns;
    return columns * rows;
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
                sizing_fixed(nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT_SMALL, &text)), 0.0f);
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
                nk_ui_text(ui, LIBRARY_ID_FIND_TEXT, shown, &text);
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
                          nk_ui_button_width(ui, NK_UI_STR(LIBRARY_CHOOSE_DISC),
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
   leaves out its icon when `room`, its height above TEST THIS PC, is too low for it. */
static PlayerUiAction library_empty(NkUi *ui, float content_width, float room,
                                    const PlayerUiLibraryModel *model) {
    const bool pc = player_ui_host_is_pc(model->host);
    const float card_width = library_empty_card_width(ui, content_width);
    const bool with_icon = room >= library_empty_card_height(ui, card_width, model);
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
                         NK_UI_SPACE_4)) {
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
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(LIBRARY_CHOOSE_DISC), choose));
                    if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_EMPTY_ADD, NK_UI_STR(LIBRARY_CHOOSE_DISC),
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

/* TEST THIS PC: the demos that come with Nakagawa, apart from the user's own
   games. Each opens its title page, where it plays like any other title. */
static PlayerUiAction library_demos(NkUi *ui, const PlayerUiLibraryModel *model,
                                    float width, size_t columns) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    size_t per_row = library_demos_per_row(columns);
    size_t demo_count = player_ui_library_demo_count(model->titles, model->title_count);
    size_t rows = library_demo_rows(demo_count, columns);
    float cell = library_tile_width(width, columns);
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
    for (size_t row = 0u; row < rows; ++row) {
        NkUiLayout row_layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                            sizing_fixed(library_demo_row_height(
                                                nk_ui_text_scale(ui))),
                                            NK_UI_TILE_GAP);
        if (!nk_ui_begin_container(ui, (NkUiId)(LIBRARY_ID_DEMOS_ROW_BASE + row),
                                   &row_layout, NULL)) {
            continue;
        }
        if (row == 0u) {
            NkUiLayout label = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(label_width),
                                           sizing_grow(), NK_UI_SPACE_1);
            label.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, LIBRARY_ID_DEMOS_LABEL, &label, NULL)) {
                NkUiTextStyle lead = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                if (nk_ui_bar_status(ui)->compact) {
                    nk_ui_text_role(ui, LIBRARY_ID_DEMOS_EYEBROW, NK_UI_STR(LIBRARY_DEMOS_HEADING_DEVICE),
                                    NK_UI_TYPE_TILE_TITLE, theme->paper);
                } else {
                    nk_ui_eyebrow(ui, LIBRARY_ID_DEMOS_EYEBROW,
                                  nk_device_is_pc(model->host, model->form)
                                      ? NK_UI_STR(LIBRARY_DEMOS_HEADING)
                                      : NK_UI_STR(LIBRARY_DEMOS_HEADING_DEVICE));
                    nk_ui_text(ui, LIBRARY_ID_DEMOS_LEAD,
                               nk_ui_text_clamp(ui,
                                                NK_UI_STR(LIBRARY_DEMOS_HELP),
                                                &lead, cell, 2),
                               &lead);
                }
                nk_ui_end_container(ui);
            }
        } else {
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

/* The width of the heading row: LIBRARY when asked for, and everything beside it (the count, how many
   people play online when `players` is not NULL, FIND, SORT, the update notice, the rebuild line and
   the pager). */
static float library_heading_row_width(NkUi *ui, const PlayerUiLibraryModel *model,
                                       const char *count_text, bool has_games, size_t page_count,
                                       bool with_heading, const char *players) {
    NkUiTextStyle heading = nk_ui_type(NK_UI_TYPE_DISPLAY, 0u);
    NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, 0u);
    NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
    uint32_t small = NK_UI_BUTTON_SMALL;
    /* The heading, the count and the spacer, with the gaps after them. */
    float used = nk_ui_text_width(ui, count_text, &caption) + NK_UI_SPACE_4;
    if (with_heading) used += nk_ui_text_width(ui, NK_UI_STR(LIBRARY_HEADING), &heading) + NK_UI_SPACE_4;
    if (players != NULL) used += nk_ui_text_width(ui, players, &caption) + NK_UI_SPACE_4;
    if (has_games && !model->find_open) {
        used += NK_UI_SPACE_4 + nk_ui_button_width(ui, NK_UI_STR(LIBRARY_FIND), small);
    }
    if (has_games && model->sort_label != NULL) {
        char sort[64];
        (void)snprintf(sort, sizeof(sort), NK_UI_STR(LIBRARY_SORT_FORMAT), model->sort_label);
        used += NK_UI_SPACE_4 + nk_ui_button_width(ui, sort, small);
    }
    if (model->update_notice != NULL) {
        used += NK_UI_SPACE_4 + nk_ui_button_width(ui, model->update_notice, small);
    }
    if (model->verify_notice != NULL && model->verify_notice[0] != '\0') {
        caption.wrap = false;
        used += NK_UI_SPACE_4 + nk_ui_text_width(ui, model->verify_notice, &caption) +
                NK_UI_SPACE_3 +
                nk_ui_button_width(ui, model->verify_offers_cancel ? NK_UI_STR(LIBRARY_CANCEL) : NK_UI_STR(LIBRARY_HIDE), small);
    }
    if (model->rebuild_notice != NULL && model->rebuild_notice[0] != '\0') {
        caption.wrap = false;
        used += NK_UI_SPACE_4 + nk_ui_text_width(ui, model->rebuild_notice, &caption);
        if (model->rebuild_notice_offers_all) {
            used += 2.0f * NK_UI_SPACE_3 + nk_ui_button_width(ui, NK_UI_STR(LIBRARY_REBUILD_ALL), small) +
                    nk_ui_button_width(ui, NK_UI_STR(LIBRARY_HIDE), small);
        }
        if (model->rebuild_notice_offers_queue) {
            used += NK_UI_SPACE_3 + nk_ui_button_width(ui, NK_UI_STR(LIBRARY_QUEUE), small);
        }
    }
    if (page_count > 1u) {
        used += NK_UI_SPACE_4 + nk_ui_button_width(ui, NK_UI_STR(LIBRARY_PREVIOUS), small) + NK_UI_SPACE_3 +
                nk_ui_text_width(ui, nk_ui_caps(ui, safe_text(model->page_label, NK_UI_STR(LIBRARY_MORE_TITLES))),
                                 &label) +
                NK_UI_SPACE_3 + nk_ui_button_width(ui, NK_UI_STR(LIBRARY_NEXT), small);
    }
    return used;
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

PlayerUiAction player_ui_screen_library(NkUi *ui,
                                        const PlayerUiLibraryModel *model) {
    const NkUiTheme *theme;
    NkUiLayout layout;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float width;
    float height;
    float gutter;
    size_t demo_count;
    size_t game_count;
    bool has_games;
    bool hovered_title = false;
    const char *hovered_image = NULL;
    const char *focused_image = NULL;
    UiKeyboardPad find_pad;
    memset(&find_pad, 0, sizeof(find_pad));
    if (ui == NULL || model == NULL) {
        return result;
    }
    theme = nk_ui_theme(ui);
    width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    gutter = library_gutter(width);
    /* The user's own games fill the grid; the demos that come with Nakagawa sit
       apart, under TEST THIS PC. */
    demo_count = model->titles != NULL
        ? player_ui_library_demo_count(model->titles, model->title_count) : 0u;
    game_count = player_ui_library_grid_count(model);
    /* While finding, the grid shows the matches, even none. */
    has_games = game_count > 0u || model->find_open;

    (void)nk_ui_waves_element(ui, LIBRARY_ID_WAVES, (NkUiRect){0.0f, 0.0f, width, height}, 0u);
    if (model->backdrop != NULL) {
        (void)nk_ui_backdrop(ui, LIBRARY_ID_BACKDROP, (NkUiRect){0.0f, 0.0f, width, height},
                             model->backdrop, model->backdrop_shown);
    }
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0.0f);
    if (!nk_ui_begin_container(ui, LIBRARY_ID_ROOT, &layout, NULL)) {
        return result;
    }
    /* While the find box's keyboard is up, its pad shortcuts are taken before the top
       bar is drawn: L / R is Shift, not the next tab, and Start is Done, not Settings. */
    if (model->find_open && model->find_keyboard != NULL) {
        ui_keyboard_take_pad(ui, &find_pad);
    }
    {
        PlayerUiActionKind tab = player_ui_top_bar(ui, LIBRARY_ID_TOP, PLAYER_UI_ROUTE_LIBRARY);
        if (tab != PLAYER_UI_ACTION_NONE) result = action(tab, 0u, PLAYER_UI_PRIMARY_NONE);
    }

    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), NK_UI_SPACE_4);
    layout.padding_top = NK_UI_BODY_PAD_TOP;
    layout.padding_bottom = NK_UI_BODY_PAD_BOTTOM;
    layout.padding_left = gutter;
    layout.padding_right = gutter;
    /* A page holds as many cards as fit at the text size, at least one row. In a
       window too short for even that, the body scrolls instead of pushing the
       prompt bar off the window, at any text size (the other pages do the same:
       SCR_PAGE_BODY_SCROLLS in scr_shared.h). */
    layout.scroll = true;
    layout.scroll_bar = true;
    if (nk_ui_begin_container(ui, LIBRARY_ID_BODY, &layout, NULL)) {
        size_t columns = model->columns > 0u ? model->columns : 1u;
        size_t page_size;
        /* The add card ends the grid, so it counts as one more item to page; the
           find box's matches have none. */
        size_t item_count = model->find_open ? game_count : has_games ? game_count + 1u : 0u;
        size_t page_count;
        size_t start;
        size_t visible;
        float tile_width;
        float tile_height;
        char count_text[96];

        if (columns > NK_UI_TILE_MAX_COLUMNS) columns = NK_UI_TILE_MAX_COLUMNS;
        page_size = model->page_size > 0u ? model->page_size : columns * 2u;
        if (page_size < columns) page_size = columns;
        page_count = item_count == 0u ? 1u : (item_count + page_size - 1u) / page_size;

        if (model->find_open) {
            (void)snprintf(count_text, sizeof(count_text), NK_UI_STR(LIBRARY_FILTERED_TITLE_COUNT), game_count,
                           model->game_total, model->game_total == 1u ? "" : NK_UI_STR(LIBRARY_TITLE_PLURAL_SUFFIX));
        } else if (has_games) {
            (void)snprintf(count_text, sizeof(count_text), NK_UI_STR(LIBRARY_TITLE_COUNT),
                           game_count, game_count == 1u ? "" : NK_UI_STR(LIBRARY_TITLE_PLURAL_SUFFIX));
        } else {
            (void)snprintf(count_text, sizeof(count_text), NK_UI_STR(LIBRARY_NO_GAMES));
        }
        /* Heading row: the screen name, its count, and the pager when needed. */
        layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
        /* The heading's height also where it is left out, so that no card moves with it. */
        layout.height.min = library_heading_row_height(nk_ui_text_scale(ui));
        layout.align_y = NK_UI_ALIGN_END;
        if (nk_ui_begin_container(ui, LIBRARY_ID_HEAD, &layout, NULL)) {
            const float room = width - 2.0f * gutter;
            char players[96];
            /* How many people play online now (#5842). It stands beside the count and takes no
               height, so no card moves when the server answers; without room for it, a game's page
               still says how many play that game. */
            bool with_players = model->online_players > 0u && !model->find_open;
            if (with_players && model->online_nakagawa >= PLAYER_UI_NAKAGAWA_PLAYERS_MIN) {
                (void)snprintf(players, sizeof(players), NK_UI_STR(LIBRARY_PLAYERS_NAKAGAWA_FORMAT),
                               model->online_players, model->online_nakagawa);
            } else {
                (void)snprintf(players, sizeof(players), NK_UI_STR(LIBRARY_PLAYERS_FORMAT),
                               model->online_players);
            }
            with_players = with_players &&
                library_heading_row_width(ui, model, count_text, has_games, page_count, false,
                                          players) <= room;
            /* The LIBRARY tab names the page too, so when the row's controls and
               the heading do not fit across it (a larger text size), the heading
               is left out, as Settings leaves its own out of a short window. */
            if (library_heading_row_width(ui, model, count_text, has_games, page_count, true,
                                          with_players ? players : NULL) <= room) {
                nk_ui_text_role(ui, LIBRARY_ID_HEADING, NK_UI_STR(LIBRARY_HEADING), NK_UI_TYPE_DISPLAY,
                                theme->paper);
            }
            {
                NkUiLayout count_box = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(),
                                                   sizing_fit(), 0.0f);
                count_box.padding_bottom = 3.0f;
                if ((!nk_ui_bar_status(ui)->compact ||
                     library_heading_row_width(ui, model, count_text, has_games, page_count,
                                               false, NULL) <= room) &&
                    nk_ui_begin_container(ui, LIBRARY_ID_COUNT, &count_box, NULL)) {
                    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                    text.wrap = false;
                    nk_ui_text(ui, LIBRARY_ID_COUNT_TEXT, count_text, &text);
                    nk_ui_end_container(ui);
                }
                if (with_players && nk_ui_begin_container(ui, LIBRARY_ID_PLAYERS, &count_box, NULL)) {
                    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->paper);
                    text.wrap = false;
                    nk_ui_text(ui, LIBRARY_ID_PLAYERS_TEXT, players, &text);
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_spacer(ui, LIBRARY_ID_HEAD_SPACER, sizing_grow(), sizing_fixed(1.0f));
            if (has_games && !model->find_open &&
                nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_FIND, NK_UI_STR(LIBRARY_FIND),
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_FIND_OPEN, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (has_games && model->sort_label != NULL) {
                char sort[64];
                (void)snprintf(sort, sizeof(sort), NK_UI_STR(LIBRARY_SORT_FORMAT), model->sort_label);
                if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_SORT, sort,
                                 NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                    result = action(PLAYER_UI_ACTION_CYCLE_SORT, 0u, PLAYER_UI_PRIMARY_NONE);
                }
            }
            /* The check at start found a newer version: one quiet button, never a
               screen of its own, and never the default focus: that stays on the
               first card. */
            if (model->update_notice != NULL &&
                nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_UPDATE_NOTICE, model->update_notice,
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                result.kind = PLAYER_UI_ACTION_SETTINGS;
                result.primary = (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_OPEN_UPDATES;
            }
            /* An added image's disc check: its progress with Cancel, or one
               that could not finish with Hide. Never the default focus: that
               stays on the first card. */
            if (model->verify_notice != NULL && model->verify_notice[0] != '\0') {
                NkUiLayout notice = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                                NK_UI_SPACE_3);
                notice.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, LIBRARY_ID_VERIFY, &notice, NULL)) {
                    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION,
                                                    model->verify_offers_cancel ? theme->muted
                                                                                : theme->warning);
                    text.wrap = false;
                    nk_ui_text(ui, LIBRARY_ID_VERIFY_TEXT, model->verify_notice, &text);
                    if (model->verify_offers_cancel) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_DISC_VERIFY_CANCEL, NK_UI_STR(LIBRARY_CANCEL),
                                         NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result.kind = PLAYER_UI_ACTION_DISC_VERIFY;
                            result.primary = (PlayerUiPrimaryAction)PLAYER_UI_DISC_VERIFY_CANCEL;
                        }
                    } else if (nk_ui_button(ui, PLAYER_UI_ID_DISC_VERIFY_HIDE, NK_UI_STR(LIBRARY_HIDE),
                                            NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                        result.kind = PLAYER_UI_ACTION_DISC_VERIFY;
                        result.primary = (PlayerUiPrimaryAction)PLAYER_UI_DISC_VERIFY_HIDE;
                    }
                    nk_ui_end_container(ui);
                }
            }
            /* Games an older Nakagawa built: one line with Rebuild all and
               Hide, or the build queue's count while it runs, with Queue,
               which opens it. Never the default focus: that stays on the
               first card. */
            if (model->rebuild_notice != NULL && model->rebuild_notice[0] != '\0') {
                NkUiLayout notice = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                                NK_UI_SPACE_3);
                notice.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, LIBRARY_ID_REBUILD, &notice, NULL)) {
                    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->warning);
                    text.wrap = false;
                    nk_ui_text(ui, LIBRARY_ID_REBUILD_TEXT, model->rebuild_notice, &text);
                    if (model->rebuild_notice_offers_all) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_REBUILD_ALL, NK_UI_STR(LIBRARY_REBUILD_ALL),
                                         NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result.kind = PLAYER_UI_ACTION_REBUILD;
                            result.primary = (PlayerUiPrimaryAction)PLAYER_UI_REBUILD_ALL;
                        }
                        if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_REBUILD_HIDE, NK_UI_STR(LIBRARY_HIDE),
                                         NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result.kind = PLAYER_UI_ACTION_REBUILD;
                            result.primary = (PlayerUiPrimaryAction)PLAYER_UI_REBUILD_HIDE_BANNER;
                        }
                    }
                    if (model->rebuild_notice_offers_queue) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_QUEUE, NK_UI_STR(LIBRARY_QUEUE),
                                         NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                            result.kind = PLAYER_UI_ACTION_QUEUE;
                            result.primary = (PlayerUiPrimaryAction)PLAYER_UI_QUEUE_OPEN;
                        }
                    }
                    nk_ui_end_container(ui);
                }
            }
            if (page_count > 1u) {
                NkUiLayout pager = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                               NK_UI_SPACE_3);
                pager.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_begin_container(ui, LIBRARY_ID_PAGER, &pager, NULL)) {
                    /* Neither is the screen's default focus: that is the
                       first card. */
                    if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_PAGE_PREVIOUS, NK_UI_STR(LIBRARY_PREVIOUS),
                                     NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                     (model->page_index == 0u ? NK_UI_BUTTON_DISABLED : 0u))) {
                        result = action(PLAYER_UI_ACTION_PAGE_PREVIOUS, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    if (!nk_ui_bar_status(ui)->compact ||
                        library_heading_row_width(ui, model, count_text, has_games, page_count,
                                                  false, NULL) <= room)
                        nk_ui_text_role(ui, LIBRARY_ID_PAGE_LABEL,
                                    nk_ui_caps(ui, safe_text(model->page_label, NK_UI_STR(LIBRARY_MORE_TITLES))),
                                    NK_UI_TYPE_LABEL_S, theme->muted);
                    if (nk_ui_button(ui, PLAYER_UI_ID_LIBRARY_PAGE_NEXT, NK_UI_STR(LIBRARY_NEXT),
                                     NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                     (model->page_index + 1u >= page_count
                                          ? NK_UI_BUTTON_DISABLED : 0u))) {
                        result = action(PLAYER_UI_ACTION_PAGE_NEXT, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }

        /* A library.json a newer Nakagawa saved is kept as it is, not shown as an
           empty library without a word: the notice says why no games are listed. */
        bool has_notice = model->library_notice != NULL && model->library_notice[0] != '\0';
        if (scr_import_line(ui, model->import_line, width - 2.0f * gutter)) {
            result = action(PLAYER_UI_ACTION_CANCEL_IMPORT, 0u, PLAYER_UI_PRIMARY_NONE);
        }
        if (has_notice) {
            /* A file name in it may have no space to wrap at (a dragged file the command line
               named), so a word wider than the page breaks rather than widen the page. */
            NkUiTextStyle notice = nk_ui_type(NK_UI_TYPE_BODY, theme->warning);
            nk_ui_text(ui, LIBRARY_ID_NOTICE,
                       nk_ui_text_break(ui, model->library_notice, &notice,
                                        width - 2.0f * gutter),
                       &notice);
        }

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
        } else if (!has_games) {
            /* Room for the card under the heading, above TEST THIS PC. */
            float room = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT -
                         NK_UI_BODY_PAD_TOP - NK_UI_BODY_PAD_BOTTOM -
                         library_heading_row_height(nk_ui_text_scale(ui)) - NK_UI_SPACE_4 -
                         (has_notice ? LIBRARY_NOTICE_ROW_HEIGHT : 0.0f) -
                         (model->import_line != NULL ? LIBRARY_NOTICE_ROW_HEIGHT : 0.0f) -
                         library_demos_height(demo_count, columns, nk_ui_text_scale(ui));
            PlayerUiAction empty = library_empty(ui, width - 2.0f * gutter, room, model);
            if (empty.kind != PLAYER_UI_ACTION_NONE) result = empty;
        } else {
            start = model->page_index > SIZE_MAX / page_size
                ? item_count : model->page_index * page_size;
            if (start > item_count) start = item_count;
            visible = item_count - start;
            if (visible > page_size) visible = page_size;
            tile_width = library_tile_width(width, columns);
            tile_height = model->card_height > 0 ? model->card_height :
                          library_tile_height(tile_width, nk_ui_text_scale(ui));
            layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                 NK_UI_TILE_ROW_GAP);
            if (nk_ui_begin_container(ui, LIBRARY_ID_GRID, &layout, NULL)) {
                size_t rows = (visible + columns - 1u) / columns;
                for (size_t row = 0u; row < rows; ++row) {
                    NkUiLayout row_layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                                        sizing_fit(), NK_UI_TILE_GAP);
                    if (!nk_ui_begin_container(ui, (NkUiId)(LIBRARY_ID_ROW_BASE + row),
                                               &row_layout, NULL)) {
                        continue;
                    }
                    for (size_t col = 0u; col < columns; ++col) {
                        size_t local = row * columns + col;
                        size_t index;
                        if (local >= visible) break;
                        index = start + local < game_count
                            ? player_ui_library_grid_title(model, start + local)
                            : model->title_count;
                        if (index < model->title_count) {
                            const PlayerUiTitle *title = &model->titles[index];
                            NkUiTileSpec tile;
                            memset(&tile, 0, sizeof(tile));
                            tile.title = safe_text(title->title, NK_UI_STR(LIBRARY_UNTITLED_GAME));
                            tile.disc_id = title->disc_id;
                            tile.status_marker = title->status_marker;
                            tile.status_word = safe_text(title->library_status, "");
                            tile.status_rgba = title->status_rgba;
                            tile.badge = title->art_kind != NK_UI_ART_NONE && title->badge == NULL
                                ? NK_UI_STR(LIBRARY_SHOWCASE_BADGE) : title->badge;
                            /* Enhanced or Ace is in effect for the title (#2055). */
                            tile.badge_right = title->play_badge;
                            /* The latest launch left a render notice (#2151): a badge names
                               it, and the title page holds the full text. */
                            if (title->render_notice != NULL && title->render_notice[0] != '\0') {
                                tile.note_badge = NK_UI_STR(LIBRARY_GRAPHICS_NOTE);
                            }
                            tile.art = title->cover != NULL ? NK_UI_ART_NONE
                                                            : (NkUiArtKind)title->art_kind;
                            tile.icon = title->cover != NULL ? title->cover : title->icon;
                            tile.width = tile_width;
                            tile.height = model->card_height;
                            /* Another card has this disc ID (#4415): this one names its file
                               where the shared disc ID would be, and keeps the disc's art tint. */
                            if (model->image_labels != NULL && model->image_labels[index] != NULL &&
                                model->image_labels[index][0] != '\0') {
                                tile.art_key = title->disc_id;
                                tile.disc_id = model->image_labels[index];
                            }
                            NkUiId id = PLAYER_UI_ID_LIBRARY_ITEM(index);
                            if (nk_ui_tile(ui, id, &tile)) {
                                result = action(PLAYER_UI_ACTION_OPEN_TITLE, index,
                                                PLAYER_UI_PRIMARY_NONE);
                            }
                            if (nk_ui_hovered(ui, id)) {
                                hovered_title = true;
                                hovered_image = tile.art_key ? tile.disc_id : NULL;
                            }
                            if (nk_ui_button_focused(ui, id) && tile.art_key) {
                                focused_image = tile.disc_id;
                            }
                        } else if (nk_ui_add_tile(ui, PLAYER_UI_ID_LIBRARY_ADD,
                                                  NK_UI_STR(LIBRARY_ADD_DISC_TITLE),
                                                  NK_UI_STR(LIBRARY_ADD_DISC_ACTION),
                                                  tile_width, tile_height)) {
                            result = action(PLAYER_UI_ACTION_ADD_DISC, 0u, PLAYER_UI_PRIMARY_NONE);
                        }
                    }
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
        }
        if (!model->find_open) {
            PlayerUiAction demo = library_demos(ui, model, width, columns);
            if (demo.kind != PLAYER_UI_ACTION_NONE) result = demo;
        }
        nk_ui_end_container(ui);
    }
    library_prompts(ui, has_games, model->find_open);
    const char *image = hovered_title ? hovered_image : focused_image;
    if (image && !model->find_open) library_image_preview(ui, image, width, height, gutter);
    nk_ui_end_container(ui);
    return result;
}
