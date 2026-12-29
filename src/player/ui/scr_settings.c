/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Settings: one page of named rows, each with its value on the button that changes it, in
   two cards: what a game uses the next time it starts, and the launcher and sound. Its
   pages (online and developer options, third-party notices, build tools and cache,
   removing the build tools) are dialog cards like the rest of the flow. Every change is
   saved as it is made. */

#include "player_ui_nk.h"
#include "nk_adhoc_lan_host.h"
#include "player_state.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define SET_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, (offset))
#define SET_ID_ROOT SET_ID(0x000001u)
#define SET_ID_TOP SET_ID(0x000010u)
#define SET_ID_BODY SET_ID(0x000020u)
#define SET_ID_COLUMN SET_ID(0x000021u)
#define SET_ID_HEAD SET_ID(0x000022u)
#define SET_ID_CARDS SET_ID(0x000023u)
#define SET_ID_GAME SET_ID(0x000024u)
#define SET_ID_LAUNCHER SET_ID(0x000025u)
#define SET_ID_ACTIONS SET_ID(0x000026u)
#define SET_ID_PROMPTS SET_ID(0x000040u)
#define SET_ID_WAVES SET_ID(0x000050u)
#define SET_ID_HELP SET_ID(0x000060u)
#define SET_ID_HELP_EDGE SET_ID(0x000061u)
#define SET_ID_HELP_COLUMN SET_ID(0x000062u)
#define SET_ID_ROWS SET_ID(0x000100u)
#define SET_ID_ROWS_SPAN 0x100u
#define SET_ID_TEXT SET_ID(0x001000u)
#define SET_ID_TEXT_SPAN 0x1000u

static PlayerUiAction settings_op(PlayerUiSettingsOp op) {
    PlayerUiAction result;
    result.kind = PLAYER_UI_ACTION_SETTINGS;
    result.primary = (PlayerUiPrimaryAction)op;
    result.title_index = 0u;
    result.choice_index = -1;
    return result;
}

/* Keep each size next to the action that changes it. An unfinished or
   incomplete measurement must never look like an empty folder. */
/* A size line with its button at the right edge. `up` and `down` name where an up or a down move
   from the button lands (0: the nearest that way): a button at the edge overlaps no column of
   the rows above, so by position alone Up and Down pass it by (#4764). While the button has to
   wait, `wait` says what for in place of the size, broken to a card `width` wide, so the page
   keeps its height; else it is NULL (#5921). */
static bool settings_storage_row(NkUi *ui, NkUiId row_id, NkUiId id, const char *format,
                                 const char *size, const char *button, uint32_t flags, NkUiId up,
                                 NkUiId down, const char *wait, float width) {
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    bool activated = false;
    row.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_begin_container(ui, row_id, &row, NULL)) {
        char line[128];
        flags |= NK_UI_BUTTON_SMALL | (wait != NULL ? NK_UI_BUTTON_DISABLED : 0u);
        if (wait != NULL) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->warning);
            nk_ui_text(ui, row_id + 1u,
                       nk_ui_text_break(ui, wait, &text, width - nk_ui_button_width(ui, button, flags) -
                                                             2.0f * NK_UI_SPACE_3), &text);
        } else {
            (void)snprintf(line, sizeof(line), format,
                           safe_text(size, NK_UI_STR(SETTINGS_UNKNOWN)));
            nk_ui_text_role(ui, row_id + 1u, nk_ui_frame_text(ui, line),
                            NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->muted);
        }
        nk_ui_spacer(ui, row_id + 2u, sizing_grow(), sizing_fixed(1.0f));
        activated = nk_ui_button_between(ui, id, button, flags, up, down);
        access_row(ui, id, wait != NULL ? wait : line, NULL, button);
        nk_ui_end_container(ui);
    }
    return activated;
}

static const char *settings_on_off(bool on) {
    return on ? NK_UI_STR(SETTINGS_ON) : NK_UI_STR(SETTINGS_OFF);
}

/* An online feature's value while Go offline is on: what the player chose shows as Offline, and
   comes back with the switch (#4959). */
static const char *settings_online_state(const PlayerUiSettingsModel *model, bool on) {
    return on && model->go_offline ? NK_UI_STR(SHARED_OFFLINE) : settings_on_off(on);
}

/* A switch of an online feature. While Go offline is on it cannot be changed. One that connects
   with no further question waits a moment before it turns on (scr_wizard_online_switch); one that
   opens a card, or connects to nothing on the internet, does not. */
static bool settings_online_switch(NkUi *ui, const PlayerUiSettingsModel *model, NkUiId id,
                                   NkUiId text_id, const char *name, const char *sentence, bool on,
                                   bool connects, float width, const WizardColumn *column) {
    if (!model->go_offline)
        return connects ? scr_wizard_online_switch(ui, id, text_id, name, sentence, on, true, width, column)
                        : scr_wizard_switch(ui, id, text_id, name, sentence, on, width, column);
    (void)scr_wizard_value_state(ui, id, text_id, name, settings_online_state(model, on), sentence,
                                 false, true, false, width, column);
    return false;
}

/* The main page's rows: what they share, and what the line above the prompt bar says about
   one of them (#4546). Every row gives its own sentence, so no row can go without one. */
typedef struct {
    float row_width;
    float name_width;
    float help_width;       /* the line's own width */
    float help_height;      /* its tallest sentence, which it keeps room for */
    const char *pointed;    /* the sentence of the row under the pointer, or under a finger */
    const char *focused;    /* and of the row with focus */
} SettingsRows;

/* The row last touched. A finger leaves no pointer behind and shows no focus, so its sentence
   stays until another row is touched or the player leaves the page. The page is drawn from one thread. */
static struct {
    const NkUi *ui;
    const char *sentence;
} s_settings_touched;

static float settings_enhanced_text_height(NkUi *ui, const char *text, NkUiTypeRole role,
                                           float width);

/* Notes row `row`, whose control has focus or was just used: which sentence shows, and the room
   the tallest one needs. */
static void settings_row_help(NkUi *ui, SettingsRows *rows, NkUiId row, const char *sentence,
                              bool focused, bool used) {
    const float height = settings_enhanced_text_height(ui, sentence, NK_UI_TYPE_BODY_S,
                                                       rows->help_width);
    /* Half the gap to the next row belongs to each, so the line does not flicker between them. */
    const float slack = NK_UI_SPACE_2 * 0.5f;
    NkUiRect at;
    NkUiRect page;
    float x;
    float y;
    if (height > rows->help_height) rows->help_height = height;
    if (focused) rows->focused = sentence;
    if (nk_ui_pointer_at(ui, &x, &y) && nk_ui_element_rect(ui, row, &at) &&
        nk_ui_element_rect(ui, SET_ID_BODY, &page) && y >= page.y && y < page.y + page.h &&
        x >= at.x && x < at.x + at.w && y >= at.y - slack && y < at.y + at.h + slack) {
        rows->pointed = sentence;
        used = true;
    }
    if (used) {
        s_settings_touched.ui = ui;
        s_settings_touched.sentence = sentence;
    }
}

/* The line above the prompt bar: one sentence about the row the player is at. A pointer that
   moved since the last key or pad press says which row that is, else focus does. It is as tall
   as its tallest sentence whichever shows, so the page above never moves. */
static void settings_help_line(NkUi *ui, const SettingsRows *rows) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *sentence = rows->pointed != NULL ? rows->pointed : rows->focused;
    NkUiLayout strip = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                   sizing_fixed(rows->help_height + 2.0f * NK_UI_SPACE_1), 0.0f);
    NkUiLayout text = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(rows->help_width), sizing_fit(),
                                  0.0f);
    NkUiStyle style;
    if (nk_ui_touch_input(ui) && rows->pointed == NULL) {
        sentence = s_settings_touched.ui == ui ? s_settings_touched.sentence : NULL;
    }
    memset(&style, 0, sizeof(style));
    style.fill_rgba = theme->surface_raised;
    strip.align_x = NK_UI_ALIGN_CENTER;
    strip.padding_top = NK_UI_SPACE_1;
    nk_ui_divider(ui, SET_ID_HELP_EDGE, true);
    if (!nk_ui_begin_container(ui, SET_ID_HELP, &strip, &style)) return;
    if (nk_ui_begin_container(ui, SET_ID_HELP_COLUMN, &text, NULL)) {
        if (sentence != NULL) {
            nk_ui_text_role(ui, PLAYER_UI_ID_SETTINGS_HELP, sentence, NK_UI_TYPE_BODY_S, theme->muted);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* A row's value while Performance mode (#5339) holds it: the player's own choice, marked. */
static const char *settings_held(NkUi *ui, const char *choice) {
    char text[96];
    (void)snprintf(text, sizeof(text), NK_UI_STR(SETTINGS_PERFORMANCE_HELD_FORMAT), choice);
    return nk_ui_frame_text(ui, text);
}

/* NULL selects a switch. Launcher music can also name an audio problem
   in its state label, and a switch Performance mode holds says so in its. Other values open a page or cycle through choices.
   A switch takes the small button's box, so the page keeps its rows. */
static bool settings_row(NkUi *ui, uint32_t k, NkUiId button, const char *name,
                         const char *sentence, const char *value, bool on, SettingsRows *rows) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    NkUiId base = (NkUiId)(SET_ID_ROWS + k * 4u);
    float name_width = rows->name_width;
    bool pressed = false;
    row.align_y = NK_UI_ALIGN_CENTER;
    if (nk_ui_bar_status(ui)->compact && value != NULL && nk_ui_text_scale(ui) > 1.0f) {
        row.direction = NK_UI_LAYOUT_COLUMN;
        name_width = rows->row_width;
    }
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return false;
    if (value == NULL) {
        /* A switch leaves most of its cell empty: a name too long for the names' column takes
           that room before it wraps onto a second line. */
        const NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_BODY, 0u);
        const float need = ceilf(nk_ui_text_width(ui, name, &style));
        if (need > name_width &&
            need <= rows->row_width - NK_UI_SPACE_3 - nk_ui_toggle_width(ui, NULL)) {
            name_width = need;
        }
    }
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(name_width), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text_role(ui, base + 2u, name, NK_UI_TYPE_BODY, theme->paper);
            nk_ui_end_container(ui);
        }
    }
    /* Left and Right stay in the row, so Right from a GAME row reaches the
       LAUNCHER AND SOUND row beside it (Controls among them), not the top bar. */
    uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW;
    pressed = value == NULL || button == PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC ||
                      button == PLAYER_UI_ID_SETTINGS_UI_SOUNDS ||
                      button == PLAYER_UI_ID_SETTINGS_GAME_MUSIC
        ? nk_ui_toggle(ui, button, value, on, flags)
        : nk_ui_button(ui, button, value, flags);
    settings_row_help(ui, rows, base, sentence, nk_ui_button_focused(ui, button), pressed);
    access_row(ui, button, name, value, NULL);
    if (button == PLAYER_UI_ID_SETTINGS_RESOLUTION || button == PLAYER_UI_ID_SETTINGS_SCALING) {
        nk_ui_focus_changes(ui, button);   /* a press steps the value; the others open a page */
    }
    nk_ui_end_container(ui);
    return pressed;
}

/* A named level with a - and a + either side of it. */
static void settings_level_row(NkUi *ui, uint32_t k, const char *name, const char *sentence,
                               const char *value, NkUiId down, NkUiId up, NkUiId text_id,
                               PlayerUiSettingsOp down_op, PlayerUiSettingsOp up_op,
                               SettingsRows *rows, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    NkUiId base = (NkUiId)(SET_ID_ROWS + k * 4u);
    bool lowered = false;
    bool raised = false;
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return;
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(rows->name_width), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text_role(ui, base + 2u, name, NK_UI_TYPE_BODY, theme->paper);
            nk_ui_end_container(ui);
        }
        lowered = nk_ui_button(ui, down, NK_UI_STR(SETTINGS_DECREASE), NK_UI_BUTTON_SMALL);
        if (lowered) *result = settings_op(down_op);
        access_row(ui, down, name, value, NK_UI_STR(SHARED_ACCESS_DECREASE));
        cell.width = sizing_fixed(52.0f);
        cell.align_x = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, base + 3u, &cell, NULL)) {
            nk_ui_text_role(ui, text_id, value, NK_UI_TYPE_DATA, theme->paper);
            nk_ui_end_container(ui);
        }
        raised = nk_ui_button(ui, up, NK_UI_STR(SETTINGS_INCREASE), NK_UI_BUTTON_SMALL);
        if (raised) *result = settings_op(up_op);
        access_row(ui, up, name, value, NK_UI_STR(SHARED_ACCESS_INCREASE));
        nk_ui_focus_changes(ui, down);
        nk_ui_focus_changes(ui, up);
    }
    settings_row_help(ui, rows, base, sentence,
                      nk_ui_button_focused(ui, down) || nk_ui_button_focused(ui, up),
                      lowered || raised);
    nk_ui_end_container(ui);
}

/* The game's frames come at 60 Hz (the PSP's 59.94 Hz): a display shows them evenly only when
   its rate is a whole multiple of that. Half a hertz covers the 59.94 family and the rounding
   displays report, and is far from the nearest uneven rate (75, 90, 144, 165). */
#define REFRESH_TOLERANCE_HZ 0.5
#define REFRESH_TITLE_HZ 60.0
#define REFRESH_TITLE_NTSC_HZ (60000.0 / 1001.0)

static bool refresh_is_multiple_of(double hz, double base) {
    double n = floor(hz / base + 0.5);
    return n >= 1.0 && fabs(hz - n * base) <= REFRESH_TOLERANCE_HZ;
}

size_t player_ui_report_more_count(const PlayerUiSettingsModel *model) {
    if (!model || model->report_line_count == 0u) return 0u;
    size_t shown = model->report_line_count < PLAYER_UI_REPORT_SHOWN
        ? model->report_line_count : PLAYER_UI_REPORT_SHOWN;
    /* A model that names no total (the screen snapshot fixtures) counts its lines. */
    size_t total = model->report_file_total > model->report_line_count
        ? model->report_file_total : model->report_line_count;
    return total - shown;
}

PlayerUiRefreshAdvice player_ui_refresh_advice(double refresh_hz) {
    if (!(refresh_hz > 0.0) || !isfinite(refresh_hz)) return PLAYER_UI_REFRESH_SILENT;
    if (refresh_is_multiple_of(refresh_hz, REFRESH_TITLE_HZ) ||
        refresh_is_multiple_of(refresh_hz, REFRESH_TITLE_NTSC_HZ)) {
        return PLAYER_UI_REFRESH_SILENT;
    }
    return PLAYER_UI_REFRESH_ADVISORY;
}

void player_ui_refresh_advisory_text(double refresh_hz, char *out, size_t out_size) {
    if (out == NULL || out_size == 0u) return;
    out[0] = '\0';
    if (player_ui_refresh_advice(refresh_hz) != PLAYER_UI_REFRESH_ADVISORY) return;
    if (fabs(refresh_hz - floor(refresh_hz + 0.5)) < 0.005) {
        (void)snprintf(out, out_size,
                       NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_WHOLE_HZ_FORMAT),
                       refresh_hz);
    } else {
        (void)snprintf(out, out_size,
                       NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_FRACTIONAL_HZ_FORMAT),
                       refresh_hz);
    }
}

/* The SETTINGS tab names the page, so a short window drops the heading, and half the space above
   it, to keep every row on screen; the display rate's advice needs that room sooner. */
static bool settings_main_heading(const PlayerUiSettingsModel *model, float height) {
    return height >= (player_ui_refresh_advice(model->display_refresh_hz) == PLAYER_UI_REFRESH_ADVISORY
                          ? 780.0f : 680.0f);
}

static void settings_main(NkUi *ui, const PlayerUiSettingsModel *model, float width,
                          float height, SettingsRows *rows, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool pc = player_ui_host_is_pc(model->host);
    const bool launcher = pc || model->launcher_fullscreen_choice;
    const bool status = model->host == NK_HOST_ANDROID && (model->has_second_screen || model->second_screen);
    float column = width - 2.0f * (width < 900.0f ? NK_UI_GUTTER_NARROW : NK_UI_GUTTER);
    float card;
    float name_width;
    char line[192];
    NkUiLayout layout;
    const char *resolution = safe_text(model->resolution, NK_UI_STR(SETTINGS_DEFAULT_RESOLUTION));
    const char *held_on = model->performance_mode ? settings_held(ui, settings_on_off(true)) : NULL;
    /* The first resolution is the one Performance mode uses, so it has nothing to hold there. */
    if (model->performance_mode && !model->resolution_native) resolution = settings_held(ui, resolution);
    if (column > 1040.0f) column = 1040.0f;
    card = (column - NK_UI_SPACE_4) * 0.5f;
    {
        /* The names take what the widest value button leaves, at least its
           design 190 px; at a larger text size the names wrap instead. */
        const char *values[] = {
            resolution, safe_text(model->scaling,
                NK_UI_STR(SETTINGS_SHARP)),
            NK_UI_STR(SETTINGS_SIZE_CONTRAST_MOTION),
            NK_UI_STR(SETTINGS_CONTROLLER_AND_KEYBOARD), NK_UI_STR(SETTINGS_CHECK_FOR_UPDATES),
            NK_UI_STR(SETTINGS_OFF), NK_UI_STR(SETTINGS_OFF_OPTIONS)
        };
        float buttons = 190.0f;
        for (size_t i = 0u; i < sizeof(values) / sizeof(values[0]); ++i) {
            float need = nk_ui_button_width(ui, values[i], NK_UI_BUTTON_SMALL);
            if (need > buttons) buttons = need;
        }
        name_width = card - 40.0f - NK_UI_SPACE_3 - buttons;
    }
    if (name_width > 200.0f) name_width = 200.0f;
    if (name_width < 110.0f) name_width = 110.0f;
    rows->name_width = name_width;
    rows->row_width = card - 40.0f;
    rows->help_width = column;
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_fit(), NK_UI_SPACE_4);
    if (!nk_ui_begin_container(ui, SET_ID_COLUMN, &layout, NULL)) return;
    {
        NkUiLayout head = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                      NK_UI_SPACE_1);
        /* A fixed-point double needs at most DBL_MAX_10_EXP + 1 digits, plus the decimal
           point and two fractional digits. Allow either translated sentence in full. */
        char advisory[sizeof(NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_WHOLE_HZ_FORMAT)) +
                      sizeof(NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_FRACTIONAL_HZ_FORMAT)) +
                      DBL_MAX_10_EXP + 4u];
        player_ui_refresh_advisory_text(model->display_refresh_hz, advisory, sizeof(advisory));
        if (nk_ui_begin_container(ui, SET_ID_HEAD, &head, NULL)) {
            if (settings_main_heading(model, height)) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0u, NK_UI_STR(SETTINGS_TITLE), NK_UI_TYPE_DISPLAY,
                                theme->paper);
            }
            /* A notice (a failed save) comes first, then the page's own line. The graphics
               preset's note (#2150) is on Settings > Enhanced, with the preset's row. */
            bool has_notice = model->notice != NULL && model->notice[0] != '\0';
            nk_ui_text_role(ui, SET_ID_TEXT + 1u,
                            has_notice ? model->notice
                                       : NK_UI_STR(SETTINGS_SETTINGS_APPLY_ON_NEXT_GAME),
                            NK_UI_TYPE_BODY_S,
                            has_notice ? theme->warning : theme->muted);
            if (model->performance_mode && !has_notice) {
                nk_ui_text_role(ui, SET_ID_TEXT + 3u, NK_UI_STR(SETTINGS_PERFORMANCE_HELD_LINE),
                                NK_UI_TYPE_BODY_S, theme->muted);
            }
            if (advisory[0] != '\0') {
                nk_ui_text_role(ui, SET_ID_TEXT + 2u, advisory, NK_UI_TYPE_BODY_S,
                                theme->warning);
            }
            nk_ui_end_container(ui);
        }
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
    if (nk_ui_begin_container(ui, SET_ID_CARDS, &layout, NULL)) {
        if (nk_ui_card_begin(ui, SET_ID_GAME, sizing_fixed(card), sizing_grow(), NK_UI_SPACE_2)) {
            nk_ui_eyebrow(ui, SET_ID_TEXT + 0x10u, NK_UI_STR(SETTINGS_GAME));
            if (settings_row(ui, 0u, PLAYER_UI_ID_SETTINGS_RESOLUTION, NK_UI_STR(SETTINGS_RESOLUTION),
                             NK_UI_STR(SETTINGS_HELP_RESOLUTION), resolution, false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_RESOLUTION);
            }
            if (settings_row(ui, 2u, PLAYER_UI_ID_SETTINGS_VSYNC, NK_UI_STR(SETTINGS_VSYNC),
                             NK_UI_STR(SETTINGS_HELP_VSYNC),
                             NULL, model->vsync, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_VSYNC);
            }
            if (pc &&
                settings_row(ui, 3u, PLAYER_UI_ID_SETTINGS_FULLSCREEN, NK_UI_STR(SETTINGS_GAME_FULLSCREEN),
                             NK_UI_STR(SETTINGS_HELP_GAME_FULLSCREEN),
                             NULL, model->fullscreen, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN);
            }
            if (settings_row(ui, 4u, PLAYER_UI_ID_SETTINGS_SCALING, NK_UI_STR(SETTINGS_SCALING),
                             NK_UI_STR(SETTINGS_HELP_SCALING),
                             safe_text(model->scaling, NK_UI_STR(SETTINGS_SHARP)), false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_SCALING);
            }
            /* The play mode (#2055): one row that opens Settings > Enhanced, where the
               library's default and each part are (#2007). */
            if (settings_row(ui, 12u, PLAYER_UI_ID_SETTINGS_ACE_OPEN, NK_UI_STR(SETTINGS_PLAY_MODE),
                             /* The approved sentence of the library's mode (#6091). */
                             model->enhanced_library_on ? NK_UI_STR(ADAPTER_MODE_ENHANCED_DESCRIPTION)
                                                        : NK_UI_STR(ADAPTER_TITLE_AUTHENTIC_DESCRIPTION),
                             model->enhanced_library_on ? NK_UI_STR(SETTINGS_ENHANCED_OPTIONS)
                                                        : NK_UI_STR(SETTINGS_AUTHENTIC_OPTIONS),
                             false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ACE);
            }
            char count[16];
            snprintf(count, sizeof(count), "%d", model->save_backup_keep);
            settings_level_row(ui, 17u, NK_UI_STR(SETTINGS_SAVE_BACKUPS),
                               NK_UI_STR(SETTINGS_HELP_SAVE_BACKUPS),
                               model->save_backup_keep ? count : settings_on_off(false),
                               PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_DOWN,
                               PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP, SET_ID_TEXT + 0x13u,
                               PLAYER_UI_SETTINGS_SAVE_BACKUPS_DOWN,
                               PLAYER_UI_SETTINGS_SAVE_BACKUPS_UP, rows, result);
            /* These three last, so the rows above keep their places beside the other card's (#5339). */
            if (settings_row(ui, 18u, PLAYER_UI_ID_SETTINGS_PERFORMANCE, NK_UI_STR(SETTINGS_PERFORMANCE),
                             NK_UI_STR(SETTINGS_PERFORMANCE_SENTENCE),
                             model->performance_mode ? NK_UI_STR(SETTINGS_ON_OPTIONS)
                                                     : NK_UI_STR(SETTINGS_OFF_OPTIONS),
                             false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_PERFORMANCE);
            }
            /* Not on Android, which pauses a game by itself when the app is left. */
            if (pc &&
                settings_row(ui, 19u, PLAYER_UI_ID_SETTINGS_PAUSE_IN_BACKGROUND,
                             NK_UI_STR(SETTINGS_PAUSE_IN_BACKGROUND),
                             NK_UI_STR(SETTINGS_HELP_PAUSE_IN_BACKGROUND), NULL,
                             model->pause_in_background, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_PAUSE_IN_BACKGROUND);
            }
            if (status && settings_row(ui, 19u, PLAYER_UI_ID_SETTINGS_SECOND_SCREEN,
                                       NK_UI_STR(SETTINGS_SECOND_SCREEN), NK_UI_STR(SETTINGS_HELP_SECOND_SCREEN),
                                       NULL, model->second_screen, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_SECOND_SCREEN);
            }
            if (settings_row(ui, 20u, PLAYER_UI_ID_LANGUAGE, NK_UI_STR(GAME_LANGUAGE),
                             NK_UI_STR(GAME_LANGUAGE_SENTENCE),
                             safe_text(model->language, NK_UI_STR(SETTINGS_AUTOMATIC)), false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_LANGUAGE);
            }
            nk_ui_end_container(ui);
        }
        if (nk_ui_card_begin(ui, SET_ID_LAUNCHER, sizing_fixed(card), sizing_grow(),
                             NK_UI_SPACE_2)) {
            nk_ui_eyebrow(ui, SET_ID_TEXT + 0x20u, NK_UI_STR(SETTINGS_LAUNCHER_AND_SOUND));
            char volume[16];
            snprintf(volume, sizeof(volume), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT), model->volume);
            settings_level_row(ui, 5u, NK_UI_STR(SETTINGS_GAME_VOLUME),
                               NK_UI_STR(SETTINGS_HELP_GAME_VOLUME), volume,
                               PLAYER_UI_ID_SETTINGS_VOLUME_DOWN, PLAYER_UI_ID_SETTINGS_VOLUME_UP,
                               SET_ID_TEXT + 0x11u, PLAYER_UI_SETTINGS_VOLUME_DOWN,
                               PLAYER_UI_SETTINGS_VOLUME_UP, rows, result);
            if (launcher &&
                settings_row(ui, 6u, PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN,
                             pc ? NK_UI_STR(SETTINGS_LAUNCHER_FULLSCREEN_F11)
                                : NK_UI_STR(SETTINGS_LAUNCHER_FULLSCREEN),
                             NK_UI_STR(SETTINGS_HELP_LAUNCHER_FULLSCREEN), NULL,
                             model->launcher_fullscreen, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_FULLSCREEN);
            }
            if (settings_row(ui, 7u, PLAYER_UI_ID_SETTINGS_ACCESSIBILITY, NK_UI_STR(SETTINGS_ACCESSIBILITY),
                             NK_UI_STR(SETTINGS_HELP_ACCESSIBILITY),
                             NK_UI_STR(SETTINGS_SIZE_CONTRAST_MOTION), false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ACCESSIBILITY);
            }
            if (settings_row(ui, 8u, PLAYER_UI_ID_SETTINGS_UI_SOUNDS, NK_UI_STR(SETTINGS_MENU_SOUNDS),
                             NK_UI_STR(SETTINGS_HELP_MENU_SOUNDS),
                             model->ui_sounds ? held_on : NULL, model->ui_sounds, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_UI_SOUNDS);
            }
            if (settings_row(ui, 9u, PLAYER_UI_ID_SETTINGS_CONTROLLER, NK_UI_STR(SETTINGS_CONTROLS),
                             NK_UI_STR(SETTINGS_HELP_CONTROLS),
                             NK_UI_STR(SETTINGS_CONTROLLER_AND_KEYBOARD), false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_CONTROLLER);
            }
            if (settings_row(ui, 10u, PLAYER_UI_ID_SETTINGS_UPDATES, NK_UI_STR(SETTINGS_UPDATES),
                             model->update_check_available ? NK_UI_STR(SETTINGS_HELP_UPDATES)
                                                           : NK_UI_STR(UPDATE_CHECK_UNSUPPORTED_BODY),
                             model->update_check_available ? NK_UI_STR(SETTINGS_CHECK_FOR_UPDATES)
                                                           : NK_UI_STR(SETTINGS_UNAVAILABLE), false, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CHECK_UPDATES);
            }
            /* Launcher music (#2207), at the card's end so the rows above keep their
               places beside the GAME rows. Its level is its own, as the menu sounds'
               is: Game volume is the game's. */
            if (settings_row(ui, 14u, PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC, NK_UI_STR(SETTINGS_LAUNCHER_MUSIC),
                             NK_UI_STR(SETTINGS_HELP_LAUNCHER_MUSIC),
                             model->launcher_music && held_on != NULL ? held_on
                                                                      : model->launcher_music_value,
                             model->launcher_music, rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_MUSIC);
            }
            snprintf(volume, sizeof(volume), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT),
                     model->music_volume);
            settings_level_row(ui, 15u, NK_UI_STR(SETTINGS_MUSIC_VOLUME),
                               NK_UI_STR(SETTINGS_HELP_MUSIC_VOLUME), volume,
                               PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_DOWN,
                               PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_UP, SET_ID_TEXT + 0x12u,
                               PLAYER_UI_SETTINGS_MUSIC_VOLUME_DOWN,
                               PLAYER_UI_SETTINGS_MUSIC_VOLUME_UP, rows, result);
            /* A game's own startup clip on its page (SND0.AT3), at the Music volume. */
            if (settings_row(ui, 16u, PLAYER_UI_ID_SETTINGS_GAME_MUSIC, NK_UI_STR(SETTINGS_GAME_PAGE_MUSIC),
                             NK_UI_STR(SETTINGS_HELP_GAME_PAGE_MUSIC),
                             model->game_music ? held_on : NULL, model->game_music,
                             rows)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC);
            }
            {
                NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_CONTROLLER_FORMAT),
                               safe_text(model->controller_line, NK_UI_STR(SETTINGS_KEYBOARD_AND_MOUSE)));
                nk_ui_text(ui, SET_ID_TEXT + 0x21u,
                           nk_ui_text_clamp(ui, line, &text, card - 40.0f, 1), &text);
                if (pc && model->saves_folder != NULL && model->saves_folder[0] != '\0') {
                    char saves[600];
                    text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                    /* A no-break space keeps the folder on the line, so a long
                       one is cut short rather than dropped. */
                    (void)snprintf(saves, sizeof(saves), NK_UI_STR(SETTINGS_SAVES_FORMAT),
                                   model->saves_folder);
                    nk_ui_text(ui, SET_ID_TEXT + 0x22u,
                               nk_ui_text_clamp(ui, saves, &text, card - 40.0f, 1), &text);
                }
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    {
        /* Left and Right go to the row beside in the other card. A name that wraps at a
           larger text size sets the two cards' rows unevenly, so position alone could pick
           the row above or below; and a named row is taken even while the page has it
           scrolled away, so a move never leaves the cards for the top bar. */
        const NkUiId beside[][2] = {
            {PLAYER_UI_ID_SETTINGS_RESOLUTION, PLAYER_UI_ID_SETTINGS_VOLUME_DOWN},
            {PLAYER_UI_ID_SETTINGS_VSYNC, launcher ? PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN : 0u},
            {pc ? PLAYER_UI_ID_SETTINGS_FULLSCREEN : 0u, PLAYER_UI_ID_SETTINGS_ACCESSIBILITY},
            {PLAYER_UI_ID_SETTINGS_SCALING, PLAYER_UI_ID_SETTINGS_UI_SOUNDS},
            {PLAYER_UI_ID_SETTINGS_ACE_OPEN, PLAYER_UI_ID_SETTINGS_CONTROLLER},
            {PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP, PLAYER_UI_ID_SETTINGS_UPDATES},
            {PLAYER_UI_ID_SETTINGS_PERFORMANCE, PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC},
            {pc ? PLAYER_UI_ID_SETTINGS_PAUSE_IN_BACKGROUND : status ? PLAYER_UI_ID_SETTINGS_SECOND_SCREEN : 0u,
             PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_DOWN},
            {PLAYER_UI_ID_LANGUAGE, PLAYER_UI_ID_SETTINGS_GAME_MUSIC},
        };
        size_t rows = sizeof(beside) / sizeof(beside[0]);
        for (size_t i = 0u, j = 0u; i < rows && j < rows; ++i, ++j) {
            while (i < rows && !beside[i][0]) ++i;
            while (j < rows && !beside[j][1]) ++j;
            if (i == rows || j == rows) break;
            nk_ui_focus_beside(ui, beside[i][0], 0u, beside[j][1]);
            nk_ui_focus_beside(ui, beside[j][1], beside[i][0], 0u);
        }
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    {
        /* One row at the design text size; a larger one wraps it. */
        static const struct {
            NkUiId id;
            const char *label;
            uint32_t flags;
            PlayerUiSettingsOp op;
        } actions[] = {
            {PLAYER_UI_ID_SETTINGS_DONE, NK_UI_STR(SETTINGS_DONE), NK_UI_BUTTON_PRIMARY, PLAYER_UI_SETTINGS_DONE},
            {PLAYER_UI_ID_SETTINGS_ONLINE, NK_UI_STR(SETTINGS_ONLINE_AND_DEVELOPER), 0u,
             PLAYER_UI_SETTINGS_OPEN_ONLINE},
            {PLAYER_UI_ID_SETTINGS_NOTICES, NK_UI_STR(SETTINGS_THIRD_PARTY_NOTICES), 0u,
             PLAYER_UI_SETTINGS_OPEN_NOTICES},
            {PLAYER_UI_ID_SETTINGS_BUILD_CACHE, NK_UI_STR(SETTINGS_BUILD_TOOLS_AND_CACHE), 0u,
             PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE},
            {PLAYER_UI_ID_SETTINGS_FONTS, NK_UI_STR(SETTINGS_PSP_FONTS), 0u, PLAYER_UI_SETTINGS_OPEN_FONTS},
            {PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT, NK_UI_STR(SETTINGS_PROBLEM_REPORT), 0u,
             PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT},
            {PLAYER_UI_ID_SETTINGS_OPEN_DATA_FOLDER, NK_UI_STR(SETTINGS_OPEN_DATA_FOLDER), 0u,
             PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER},
            {PLAYER_UI_ID_SETTINGS_OPEN_LOGS, NK_UI_STR(SETTINGS_OPEN_LOGS), 0u, PLAYER_UI_SETTINGS_OPEN_LOGS},
            {PLAYER_UI_ID_SETTINGS_MOVE_SHOW, NK_UI_STR(TITLE_SAVES), 0u, PLAYER_UI_SETTINGS_MOVE_SHOW},
            {PLAYER_UI_ID_SETTINGS_FACTORY_RESET, NK_UI_STR(SETTINGS_FACTORY_RESET), NK_UI_BUTTON_DANGER,
             PLAYER_UI_SETTINGS_OPEN_FACTORY_RESET},
        };
        NkUiFlowRow flow;
        if (nk_ui_flow_begin(ui, &flow, SET_ID_ACTIONS, &layout, column)) {
            for (size_t i = 0u; i < sizeof(actions) / sizeof(actions[0]); ++i) {
                if (actions[i].op == PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE &&
                    model->build_unavailable) continue;
                /* A device has no file manager that opens the app's own folders (#5924). */
                if ((actions[i].op == PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER ||
                     actions[i].op == PLAYER_UI_SETTINGS_OPEN_LOGS) &&
                    !player_ui_host_is_pc(model->host)) continue;
                nk_ui_flow_item(ui, &flow,
                                nk_ui_button_width(ui, actions[i].label, actions[i].flags));
                /* Up from the first line of buttons, where one sits under the GAME card, is that
                   card's last row: by position alone the small - above it, nearer to the
                   button's middle, would win over the full-width button. */
                NkUiRect first, own, game;
                const bool under_game =
                    nk_ui_element_rect(ui, actions[0].id, &first) &&
                    nk_ui_element_rect(ui, actions[i].id, &own) &&
                    nk_ui_element_rect(ui, SET_ID_GAME, &game) && fabsf(own.y - first.y) < 1.0f &&
                    own.x + own.w * 0.5f < game.x + game.w;
                /* Left and Right stay on this row: the cards' last rows end just above it. */
                if (nk_ui_button_between(ui, actions[i].id, actions[i].label,
                                         actions[i].flags | NK_UI_BUTTON_ROW,
                                         under_game ? PLAYER_UI_ID_LANGUAGE : 0u, 0u)) {
                    *result = settings_op(actions[i].op);
                }
            }
            nk_ui_flow_end(ui, &flow);
        }
    }
    nk_ui_end_container(ui);
}

/* Settings > Problem report on Android. The ZIP is written by a Python tool the app does not have,
   so the page offers what the error card does: Copy details, with the log's newest lines, which it
   shows first so that they can be read before they are shared. */
static void settings_problem_report_device(NkUi *ui, const PlayerUiSettingsModel *model,
                                           float inner, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_REPORT_DEVICE_LEAD), NK_UI_TYPE_BODY_S,
                    theme->muted);
    if (scr_wizard_box_begin(ui, 0u)) {
        NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
        for (size_t i = 0u; i < model->report_line_count && i < PLAYER_UI_REPORT_LOG_LINES; ++i) {
            nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0x320u + (NkUiId)i),
                       nk_ui_text_clamp(ui, safe_text(model->report_lines[i], ""), &data,
                                        inner - 32.0f, 1), &data);
        }
        if (model->report_line_count == 0u) {
            nk_ui_text(ui, SET_ID_TEXT + 0x300u, NK_UI_STR(DEVLOG_NO_ENTRIES), &data);
        }
        nk_ui_end_container(ui);
    }
    if (!scr_flow_foot(ui)) return;
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_COPY,
                         model->report_copied ? NK_UI_STR(ERROR_DETAILS_COPIED)
                                              : NK_UI_STR(ERROR_COPY_DETAILS), NK_UI_BUTTON_PRIMARY)) {
            *result = settings_op(PLAYER_UI_SETTINGS_COPY_REPORT);
        }
        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), 0u)) {
            *result = settings_op(PLAYER_UI_SETTINGS_BACK);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui); /* the foot */
}

/* "Game: <name>" or "Next: <name>" on one line. */
static void settings_report_game_line(NkUi *ui, NkUiId id, const char *format, const char *game,
                                      uint32_t rgba, float inner) {
    char line[192];
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, rgba);
    if (!game || !game[0]) return;
    (void)snprintf(line, sizeof(line), format, game);
    nk_ui_text(ui, id, nk_ui_text_clamp(ui, line, &text, inner, 1), &text);
}

/* Settings > Problem report (#1849): what the bundle would hold, then one click to write
   it on this PC. Nothing is uploaded; the page says the issue tracker is public. */
static void settings_problem_report(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                                    PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiReportStep step = model->report_step;
    bool busy = step == PLAYER_UI_REPORT_PREVIEWING || step == PLAYER_UI_REPORT_CREATING;
    const char *lead;
    uint32_t lead_rgba = theme->muted;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_PROBLEM_REPORT), NK_UI_TYPE_TITLE, theme->paper);
    if (!player_ui_host_is_pc(model->host)) {
        settings_problem_report_device(ui, model, inner, result);
        return;
    }
    switch (step) {
        case PLAYER_UI_REPORT_PREVIEWING:
            lead = NK_UI_STR(SETTINGS_REPORT_LISTING);
            break;
        case PLAYER_UI_REPORT_CREATING:
            lead = NK_UI_STR(SETTINGS_REPORT_WRITING);
            break;
        case PLAYER_UI_REPORT_DONE:
            lead = NK_UI_STR(SETTINGS_REPORT_WRITTEN);
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_REPORT_FAILED:
            lead = NK_UI_STR(SETTINGS_REPORT_WRITE_FAILED);
            lead_rgba = theme->warning;
            break;
        case PLAYER_UI_REPORT_NO_PYTHON:
            lead = NK_UI_STR(SETTINGS_REPORT_NO_PYTHON);
            lead_rgba = theme->warning;
            break;
        case PLAYER_UI_REPORT_PREVIEWED:
        case PLAYER_UI_REPORT_IDLE:
        default:
            lead = NK_UI_STR(SETTINGS_REPORT_LEAD);
            break;
    }
    settings_report_game_line(ui, SET_ID_TEXT + 0x303u, NK_UI_STR(SETTINGS_REPORT_GAME_FORMAT),
                              model->report_game, theme->paper, inner);
    nk_ui_text_role(ui, FLOW_ID_LEAD, lead, NK_UI_TYPE_BODY_S, lead_rgba);
    settings_report_game_line(ui, SET_ID_TEXT + 0x304u, NK_UI_STR(SETTINGS_REPORT_NEXT_FORMAT),
                              model->report_next_game, theme->muted, inner);
    if (scr_wizard_box_begin(ui, 0u)) {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
        if (step == PLAYER_UI_REPORT_NO_PYTHON) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x300u, safe_text(model->report_command, ""),
                            NK_UI_TYPE_DATA, theme->paper);
        } else if (step == PLAYER_UI_REPORT_FAILED) {
            nk_ui_text(ui, SET_ID_TEXT + 0x300u,
                       nk_ui_text_clamp(ui, safe_text(model->report_message, ""), &text,
                                        inner - 32.0f, 3), &text);
        } else if (step == PLAYER_UI_REPORT_DONE) {
            /* Whole, across lines: its end is the ZIP's own name. */
            NkUiTextStyle path = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
            path.wrap = true;
            nk_ui_text(ui, SET_ID_TEXT + 0x300u,
                       nk_ui_text_break_path(ui, safe_text(model->report_path, ""), &path,
                                             inner - 32.0f), &path);
        }
        if (model->report_line_count > 0u) {
            size_t shown = model->report_line_count < PLAYER_UI_REPORT_SHOWN
                ? model->report_line_count : PLAYER_UI_REPORT_SHOWN;
            size_t more = player_ui_report_more_count(model);
            float column = (inner - 32.0f - NK_UI_SPACE_4) / 2.0f;
            NkUiLayout cols = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_4);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x301u,
                            step == PLAYER_UI_REPORT_DONE ? NK_UI_STR(SETTINGS_THE_ZIP_HOLDS)
                                : NK_UI_STR(SETTINGS_THE_ZIP_WOULD_HOLD),
                            NK_UI_TYPE_BODY_S, theme->muted);
            if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x310u, &cols, NULL)) {
                for (size_t c = 0u; c < 2u; ++c) {
                    NkUiLayout col = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column),
                                                 sizing_fit(), 2.0f);
                    if (!nk_ui_begin_container(ui, (NkUiId)(SET_ID_TEXT + 0x311u + (NkUiId)c),
                                               &col, NULL)) {
                        continue;
                    }
                    for (size_t r = 0u; r < 8u; ++r) {
                        size_t item = c * 8u + r;
                        if (item >= shown) break;
                        nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0x320u + (NkUiId)item),
                                   nk_ui_text_clamp(ui, safe_text(model->report_lines[item], ""),
                                                    &text, column, 1), &text);
                    }
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            if (more > 0u) {
                char more_text[48];
                (void)snprintf(more_text, sizeof(more_text), NK_UI_STR(SETTINGS_REPORT_MORE_FORMAT), more);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x302u, more_text, NK_UI_TYPE_CAPTION,
                                theme->muted);
            }
        }
        nk_ui_end_container(ui);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        row.padding_top = NK_UI_SPACE_1;
        /* Four buttons after a report with another one waiting: larger text needs a second row. */
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            if (step == PLAYER_UI_REPORT_PREVIEWED || step == PLAYER_UI_REPORT_FAILED ||
                step == PLAYER_UI_REPORT_DONE) {
                const char *create = step == PLAYER_UI_REPORT_DONE
                    ? NK_UI_STR(SETTINGS_CREATE_AGAIN) : NK_UI_STR(SETTINGS_CREATE_THE_REPORT);
                uint32_t look = step == PLAYER_UI_REPORT_PREVIEWED ? NK_UI_BUTTON_PRIMARY : 0u;
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, create, look));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_CREATE, create, look)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CREATE_REPORT);
                }
            }
            if (step == PLAYER_UI_REPORT_DONE) {
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                                              NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_REPORT_FOLDER);
                }
            }
            if (!busy && model->report_next_game) {
                nk_ui_flow_item(ui, &flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_REPORT_NEXT), 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_NEXT, NK_UI_STR(SETTINGS_REPORT_NEXT), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_NEXT_REPORT);
                }
            }
            {
                uint32_t look = busy || step == PLAYER_UI_REPORT_NO_PYTHON ? NK_UI_BUTTON_PRIMARY : 0u;
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK), look));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), look)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
            }
            nk_ui_flow_end(ui, &flow);
        }
        nk_ui_end_container(ui); /* the foot */
    }
}

/* Text only wraps at spaces, so a folder path is one word that would run out of
   the card. Each word longer than max_word bytes keeps its start and its end
   (the folder's own name) around "...", both cut at a character boundary. The
   host's display rule (the profile folder as "~") runs first, on the whole
   text: a cut made before it could keep part of the user name, which the
   draw-time rule can then no longer match. The result is never longer than the
   text, so a buffer that holds the text holds it whole. */
static void settings_shorten_words(NkUi *ui, const char *in, char *out, size_t cap,
                                   size_t max_word) {
    size_t used = 0u;
    if (cap == 0u) return;
    in = nk_ui_frame_text(ui, in);
    while (*in != '\0' && used + 1u < cap) {
        size_t word = strcspn(in, " ");
        if (word > max_word) {
            size_t head = 12u;
            size_t tail = max_word - head - 3u;
            while (head > 0u && ((unsigned char)in[head] & 0xC0u) == 0x80u) --head;
            while (tail > 0u && ((unsigned char)in[word - tail] & 0xC0u) == 0x80u) --tail;
            (void)snprintf(out + used, cap - used, NK_UI_STR(SETTINGS_PATH_ELLIPSIS_FORMAT), (int)head, in, (int)tail,
                           in + word - tail);
        } else {
            (void)snprintf(out + used, cap - used, "%.*s", (int)word, in);
        }
        used += strlen(out + used);
        in += word;
        while (*in == ' ' && used + 1u < cap) out[used++] = *in++;
        out[used] = '\0';
    }
    out[used < cap ? used : cap - 1u] = '\0';
}

/* The folders a factory reset moves or deletes. They differ at their ends (config,
   data, cache, saves), so a long one keeps its end and loses its middle. */
static void settings_reset_folders(NkUi *ui, const PlayerUiSettingsModel *model, float inner) {
    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, nk_ui_theme(ui)->paper);
    data.wrap = true;
    for (size_t i = 0u; i < model->reset_folder_count && i < PLAYER_UI_RESET_FOLDERS; ++i) {
        /* Whole, across lines: folders that look alike can differ anywhere, and these are the
           ones the reset moves or deletes. */
        nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0x201u + (NkUiId)i),
                   nk_ui_text_break_path(ui, safe_text(model->reset_folders[i], ""), &data,
                                         inner - 32.0f), &data);
    }
}

/* A line that fits keeps its place. A longer one (a translation, a larger text size) wraps
   inside the card and extends its vertical scroll range. */
static void settings_update_text(NkUi *ui, NkUiId id, const char *content, NkUiTextStyle style,
                                  float width) {
    if (nk_ui_text_width(ui, content, &style) <= width) {
        nk_ui_text(ui, id, content, &style);
        return;
    }
    NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), 0.0f);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 0u), &box, NULL)) {
        style.wrap = true;
        nk_ui_text(ui, id, nk_ui_text_break(ui, content, &style, width), &style);
        nk_ui_end_container(ui);
    }
}

/* A portable copy, or one started with --user-data-root, keeps its library, saves and
   settings where a new version started from its own folder doesn't look (#4583). */
static bool settings_update_data_stays(const PlayerUiSettingsModel *model) {
    return model->update_data_folder != NULL && model->update_data_folder[0] != '\0';
}

/* A --user-data-root folder under the user's own folder is shown from "~" (the display
   rule keeps the user name off the page), which no command line reads: the note then
   says what to type in its place, so the whole folder can be given again (#4583). */
static void settings_update_tilde_note(const PlayerUiSettingsModel *model, char *text, size_t cap) {
    size_t used = strlen(text);
    if (!model->update_data_portable && model->update_data_folder[0] == '~' && used < cap) {
        (void)snprintf(text + used, cap - used, "%s", NK_UI_STR(SETTINGS_UPDATE_TILDE_IS_HOME));
    }
}

/* The folder as the notes write it inside --user-data-root="..." (#4583): with no separator
   before the closing quote, which Windows reads as an escaped quote, so the player would get
   a folder ending in a quote. A drive root keeps its separator, a backslash doubled ("C:\\"),
   as a bare "C:" is the current folder on that drive: the Steam launch options' rule
   (player_state.c). */
static void settings_update_root_option(const char *folder, char *out, size_t cap) {
    size_t length;
    (void)snprintf(out, cap, "%s", folder);
    length = strlen(out);
    while (length > 1u && (out[length - 1u] == '\\' || out[length - 1u] == '/')) out[--length] = '\0';
    if (length == 2u && out[1] == ':' && (folder[2] == '\\' || folder[2] == '/')) {
        (void)snprintf(out + 2, cap - 2u, "%s", folder[2] == '\\' ? "\\\\" : "/");
    }
}

/* Settings > Updates: one card that says where the check is, with the next step
   first. Nothing here reaches the network on its own: every button is a click. */
static void settings_updates(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                             PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiUpdateStep step = model->update_step;
    const char *version = safe_text(model->update_version, "");
    /* Android installs through its own installer: no folder to open, nothing unpacked. */
    const bool device = !player_ui_host_is_pc(model->host);
    const bool retry_install = device && step == PLAYER_UI_UPDATE_DOWNLOADED &&
                               model->update_error_title && model->update_error_title[0];
    const bool asks = step == PLAYER_UI_UPDATE_AVAILABLE && model->update_charge_question;
    bool busy = step == PLAYER_UI_UPDATE_CHECKING || step == PLAYER_UI_UPDATE_DOWNLOADING ||
                step == PLAYER_UI_UPDATE_INSTALLING;
    char lead[192];
    char line[800];
    char a[32];
    char b[32];
    uint32_t lead_rgba = theme->muted;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_UPDATES), NK_UI_TYPE_TITLE, theme->paper);
    switch (step) {
        case PLAYER_UI_UPDATE_CHECKING:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_CHECKING));
            break;
        case PLAYER_UI_UPDATE_CURRENT:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_ALREADY_LATEST));
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_UPDATE_AVAILABLE:
            if (asks) {
                (void)snprintf(lead, sizeof(lead), "%s", NK_UI_STR(SETTINGS_UPDATE_CHARGE_QUESTION));
                lead_rgba = theme->warning;
                break;
            }
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_AVAILABLE_FORMAT), version);
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_UPDATE_DOWNLOADING:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_DOWNLOADING_FORMAT), version);
            break;
        case PLAYER_UI_UPDATE_DOWNLOADED:
            if (retry_install) {
                (void)snprintf(lead, sizeof(lead), "%s", model->update_error_title);
                lead_rgba = theme->warning;
            } else {
                (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_VERIFIED_FORMAT), version);
                lead_rgba = theme->ready;
            }
            break;
        case PLAYER_UI_UPDATE_INSTALLING:
            (void)snprintf(lead, sizeof(lead),
                           device ? NK_UI_STR(SETTINGS_UPDATE_INSTALLING_DEVICE_FORMAT)
                                  : NK_UI_STR(SETTINGS_UPDATE_INSTALLING_FORMAT),
                           version);
            break;
        case PLAYER_UI_UPDATE_INSTALLED:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_INSTALLED_FORMAT), version);
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_UPDATE_FAILED:
            (void)snprintf(lead, sizeof(lead), "%s",
                           safe_text(model->update_error_title, NK_UI_STR(SETTINGS_SOMETHING_WENT_WRONG)));
            lead_rgba = theme->warning;
            break;
        case PLAYER_UI_UPDATE_IDLE:
        default:
            (void)snprintf(lead, sizeof(lead),
                           NK_UI_STR(SETTINGS_UPDATE_LEAD));
            break;
    }
    /* Where the next step would connect (#4959). An update already here can still be installed. */
    const uint32_t connects = model->go_offline ? NK_UI_BUTTON_DISABLED : 0u;
    const bool install_again = step == PLAYER_UI_UPDATE_FAILED &&
        model->update_failed_step == PLAYER_UI_UPDATE_INSTALLING &&
        model->update_folder && model->update_folder[0];
    if (model->go_offline && !busy && step != PLAYER_UI_UPDATE_DOWNLOADED &&
        step != PLAYER_UI_UPDATE_INSTALLED && !install_again) {
        (void)snprintf(lead, sizeof(lead), "%s", NK_UI_STR(SHARED_OFFLINE_REASON));
        lead_rgba = theme->warning;
    }
    if (model->update_install_wait && (step == PLAYER_UI_UPDATE_DOWNLOADED || install_again)) {
        (void)snprintf(lead, sizeof(lead), "%s", model->update_install_wait);
        lead_rgba = theme->warning;
    }
    const uint32_t installs = NK_UI_BUTTON_PRIMARY |
                              (model->update_install_wait ? NK_UI_BUTTON_DISABLED : 0u);
    if (!model->update_check_available && (step == PLAYER_UI_UPDATE_IDLE ||
        (step == PLAYER_UI_UPDATE_FAILED && model->update_failed_step == PLAYER_UI_UPDATE_CHECKING))) {
        snprintf(lead, sizeof(lead), "%s", NK_UI_STR(UPDATE_CHECK_UNSUPPORTED_BODY));
        lead_rgba = theme->warning;
    }
    nk_ui_text_role(ui, FLOW_ID_LEAD, lead, NK_UI_TYPE_BODY_S, lead_rgba);
    if (scr_wizard_box_begin(ui, 0u)) {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
        const float text_width = inner - 32.0f; /* the box's two 16 px side pads */
        if (version[0] != '\0') {
            const char *published = safe_text(model->update_published, "");
            char about[48] = "";
            if (model->update_prerelease && published[0] != '\0') {
                (void)snprintf(about, sizeof(about), NK_UI_STR(SETTINGS_UPDATE_PRERELEASE_DATE_FORMAT), published);
            } else if (model->update_prerelease) {
                (void)snprintf(about, sizeof(about), NK_UI_STR(SETTINGS_UPDATE_PRERELEASE));
            } else if (published[0] != '\0') {
                (void)snprintf(about, sizeof(about), NK_UI_STR(SETTINGS_UPDATE_DATE_FORMAT), published);
            }
            (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_UPDATE_CURRENT_AND_LATEST_FORMAT),
                           safe_text(model->current_version, NK_UI_STR(SETTINGS_UNKNOWN)), version, about);
        } else {
            (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_UPDATE_CURRENT_VERSION_FORMAT),
                           safe_text(model->current_version, NK_UI_STR(SETTINGS_UNKNOWN)));
        }
        settings_update_text(ui, SET_ID_TEXT + 0xD0u, line, nk_ui_type(NK_UI_TYPE_DATA, theme->paper),
                             text_width);
        switch (step) {
            case PLAYER_UI_UPDATE_AVAILABLE:
                if (model->update_notes && model->update_notes[0]) {
                    nk_ui_text(ui, SET_ID_TEXT + 0xD1u,
                               nk_ui_text_clamp(ui, model->update_notes, &text, inner - 32.0f, 4),
                               &text);
                }
                if (!model->update_distrusted && model->update_page_url && model->update_page_url[0]) {
                    if (nk_ui_bar_status(ui)->compact)
                        settings_update_text(ui, SET_ID_TEXT + 0xD5u, model->update_page_url,
                                             nk_ui_type(NK_UI_TYPE_CAPTION, theme->dim), text_width);
                    else nk_ui_text_role(ui, SET_ID_TEXT + 0xD5u, model->update_page_url,
                                         NK_UI_TYPE_CAPTION, theme->dim);
                }
                if (!model->update_has_zip) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_NO_DOWNLOAD));
                } else if (model->update_installed_by_setup) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_INSTALLER_INSTRUCTIONS));
                } else if (model->update_unverifiable) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_NO_SIGNATURE_SUPPORT));
                } else if (model->update_unsigned) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_UNSIGNED));
                } else if (!model->update_can_download) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_RELEASE_PAGE_INSTRUCTIONS));
                } else {
                    scr_flow_bytes(a, sizeof(a), model->update_zip_bytes);
                    (void)snprintf(line, sizeof(line),
                                   model->update_download_only
                                       ? NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_ONLY_INSTRUCTIONS_FORMAT)
                                       : NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_INSTRUCTIONS_FORMAT),
                                   safe_text(model->update_zip_name, NK_UI_STR(SETTINGS_THE_DOWNLOAD)), a);
                }
                settings_update_text(ui, SET_ID_TEXT + 0xD2u, line, text, text_width);
                break;
            case PLAYER_UI_UPDATE_DOWNLOADING:
                nk_ui_progress_bar(ui, SET_ID_TEXT + 0xD3u, inner - 32.0f,
                                   model->update_zip_bytes > 0ull
                                       ? (float)((double)model->update_received_bytes /
                                                 (double)model->update_zip_bytes)
                                       : -1.0f,
                                   0.0);
                scr_flow_bytes(a, sizeof(a), model->update_received_bytes);
                scr_flow_bytes(b, sizeof(b), model->update_zip_bytes);
                (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_UPDATE_PROGRESS_FORMAT), a, b);
                nk_ui_text_role(ui, SET_ID_TEXT + 0xD4u, line, NK_UI_TYPE_DATA, theme->muted);
                break;
            case PLAYER_UI_UPDATE_DOWNLOADED: {
                /* Holds any folder whole (NK_MAX_PATH): a shorter buffer cut the
                   folder's own name off its end with no mark. */
                char folder[600];
                char summary[sizeof(folder) + sizeof(NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_FORMAT)) +
                             sizeof(NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_LINUX_FORMAT)) +
                             sizeof(NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_ONLY_COMPLETE_FORMAT))];
                settings_shorten_words(ui, safe_text(model->update_folder, NK_UI_STR(SETTINGS_THE_DOWNLOADS_FOLDER)),
                                       folder, sizeof(folder), 72u);
                if (device) {
                    (void)snprintf(summary, sizeof(summary), "%s", retry_install
                                   ? safe_text(model->update_error_message, "")
                                   : NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_DEVICE));
                } else {
                    /* Install has not yet run on a real Linux desktop: Experimental there (#5102). */
                    (void)snprintf(summary, sizeof(summary),
                                   model->update_download_only
                                       ? NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_ONLY_COMPLETE_FORMAT)
                                   : model->host == NK_HOST_LINUX
                                       ? NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_LINUX_FORMAT)
                                       : NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_FORMAT),
                                   folder);
                }
                nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                           nk_ui_text_clamp(ui, summary, &text, inner - 32.0f, 4), &text);
                /* The notes below are about Install: without it the player unpacks by hand. */
                if (!model->update_download_only && settings_update_data_stays(model)) {
                    /* Before Install: where the data is and what to do after it, whole. The
                       folder is never shortened: a path wider than the card breaks across
                       lines (nk_ui_text_break), as the player needs all of it to find the
                       data or to type it after --user-data-root (#4583). */
                    const char *data = model->update_data_folder;
                    char option[NK_MAX_PATH + 2u];
                    char note[2u * NK_MAX_PATH + sizeof(NK_UI_STR(SETTINGS_UPDATE_PORTABLE_DATA_FORMAT)) +
                              sizeof(NK_UI_STR(SETTINGS_UPDATE_DATA_ROOT_FORMAT)) +
                              sizeof(NK_UI_STR(SETTINGS_UPDATE_TILDE_IS_HOME))];
                    NkUiTextStyle step = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
                    if (model->update_data_portable) {
                        (void)snprintf(note, sizeof(note), NK_UI_STR(SETTINGS_UPDATE_PORTABLE_DATA_FORMAT),
                                       data);
                    } else {
                        settings_update_root_option(data, option, sizeof(option));
                        (void)snprintf(note, sizeof(note), NK_UI_STR(SETTINGS_UPDATE_DATA_ROOT_FORMAT), data,
                                       option);
                        settings_update_tilde_note(model, note, sizeof(note));
                    }
                    nk_ui_text(ui, SET_ID_TEXT + 0xD6u, nk_ui_text_break(ui, note, &step, inner - 32.0f),
                               &step);
                }
                break;
            }
            case PLAYER_UI_UPDATE_INSTALLED: {
                /* The new version's player, as this host names it in the release folder. */
                const char *program = model->host == NK_HOST_WINDOWS
                                          ? NK_UI_STR(SETTINGS_UPDATE_PLAYER_PROGRAM)
                                          : NK_UI_STR(SETTINGS_UPDATE_PLAYER_PROGRAM_LINUX);
                if (device) {
                    nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                               nk_ui_text_clamp(ui, NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_DEVICE), &text,
                                                inner - 32.0f, 5),
                               &text);
                } else if (settings_update_data_stays(model)) {
                    /* After Install: the step that brings the data along, in place of the
                       per-user copy's "carry over". Both folders whole, never shortened:
                       a path wider than the card breaks across lines (#4583). */
                    const char *folder = safe_text(model->update_folder, NK_UI_STR(SETTINGS_A_NEW_FOLDER));
                    char steps[2u * NK_MAX_PATH +
                               sizeof(NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_PORTABLE_FORMAT)) +
                               sizeof(NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_DATA_ROOT_FORMAT)) +
                               sizeof(NK_UI_STR(SETTINGS_UPDATE_PLAYER_PROGRAM)) +
                               sizeof(NK_UI_STR(SETTINGS_UPDATE_TILDE_IS_HOME))];
                    NkUiTextStyle step = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
                    char option[NK_MAX_PATH + 2u];
                    settings_update_root_option(model->update_data_folder, option, sizeof(option));
                    if (model->update_data_portable) {
                        (void)snprintf(steps, sizeof(steps),
                                       NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_PORTABLE_FORMAT), folder,
                                       model->update_data_folder, program);
                    } else {
                        (void)snprintf(steps, sizeof(steps),
                                       NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_DATA_ROOT_FORMAT), folder,
                                       program, option);
                    }
                    settings_update_tilde_note(model, steps, sizeof(steps));
                    nk_ui_text(ui, SET_ID_TEXT + 0xD2u, nk_ui_text_break(ui, steps, &step, inner - 32.0f),
                               &step);
                } else {
                    char folder[600];
                    char summary[sizeof(folder) + sizeof(NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_FORMAT)) +
                                 sizeof(NK_UI_STR(SETTINGS_UPDATE_PLAYER_PROGRAM))];
                    settings_shorten_words(ui, safe_text(model->update_folder, NK_UI_STR(SETTINGS_A_NEW_FOLDER)),
                                           folder, sizeof(folder), 72u);
                    (void)snprintf(summary, sizeof(summary),
                                   NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_FORMAT), folder, program);
                    nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                               nk_ui_text_clamp(ui, summary, &text, inner - 32.0f, 5), &text);
                }
                break;
            }
            case PLAYER_UI_UPDATE_FAILED:
                text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
                settings_shorten_words(ui, safe_text(model->update_error_message, ""), line,
                                       sizeof(line), 72u);
                nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                           nk_ui_text_clamp(ui, line, &text, inner - 32.0f, 5), &text);
                break;
            default:
                break;
        }
        if (model->update_check_available && !busy && !asks &&
            scr_wizard_switch(ui, PLAYER_UI_ID_UPDATE_AT_START, SET_ID_TEXT + 0xE0u,
                          NK_UI_STR(SETTINGS_CHECK_AT_START),
                          NK_UI_STR(SETTINGS_UPDATE_CHECK_AT_START_EXPLANATION),
                          model->check_updates_at_start, inner - 32.0f, NULL)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_UPDATE_AT_START);
        }
        nk_ui_end_container(ui);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            switch (step) {
                case PLAYER_UI_UPDATE_AVAILABLE:
                    if (model->update_can_download &&
                        /* The question's Download is a button of its own, so NK_UI_BUTTON_FINAL's
                           second starts with the question: a double click doesn't answer it. */
                        nk_ui_button(ui, asks ? PLAYER_UI_ID_UPDATE_DOWNLOAD_ANYWAY : PLAYER_UI_ID_UPDATE_DOWNLOAD,
                                     NK_UI_STR(SETTINGS_DOWNLOAD),
                                     NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL | connects)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_DOWNLOAD_UPDATE);
                    }
                    if (asks) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_CANCEL, NK_UI_STR(SETTINGS_CANCEL), 0u)) {
                            *result = settings_op(PLAYER_UI_SETTINGS_CANCEL_UPDATE);
                        }
                        break;
                    }
                    if (!model->update_distrusted &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_PAGE, NK_UI_STR(SETTINGS_OPEN_RELEASE_PAGE),
                                     model->update_can_download ? 0u : NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE);
                    }
                    break;
                case PLAYER_UI_UPDATE_DOWNLOADING:
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_CANCEL, NK_UI_STR(SETTINGS_CANCEL), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_CANCEL_UPDATE);
                    }
                    break;
                case PLAYER_UI_UPDATE_DOWNLOADED:
                    /* Where Install is not offered, the checked file's folder is the next step. */
                    if (!model->update_download_only &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_INSTALL, NK_UI_STR(SETTINGS_INSTALL),
                                     installs)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_INSTALL_UPDATE);
                    }
                    if (!device &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                     model->update_download_only ? NK_UI_BUTTON_PRIMARY : 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                case PLAYER_UI_UPDATE_INSTALLED:
                    if (!device &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                     NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                case PLAYER_UI_UPDATE_IDLE:
                case PLAYER_UI_UPDATE_CURRENT:
                case PLAYER_UI_UPDATE_FAILED: {
                    /* A failed install leaves the checked ZIP, to install again or to
                       unpack by hand. */
                    if (install_again &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_INSTALL, NK_UI_STR(SETTINGS_INSTALL),
                                     installs)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_INSTALL_UPDATE);
                    }
                    if (model->update_check_available &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_CHECK,
                                     step == PLAYER_UI_UPDATE_IDLE ? NK_UI_STR(SETTINGS_CHECK_FOR_UPDATES)
                                                                   : NK_UI_STR(SETTINGS_CHECK_AGAIN),
                                     (install_again ? 0u : NK_UI_BUTTON_PRIMARY) | connects)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_CHECK_UPDATES);
                    }
                    /* A refused download still has its release page, where the
                       user can download it by hand, unless its files were refused. On a
                       device a refused install says to get it from that page too. */
                    if (step == PLAYER_UI_UPDATE_FAILED && !model->update_distrusted &&
                        (model->update_failed_step == PLAYER_UI_UPDATE_DOWNLOADING ||
                         (device && model->update_failed_step == PLAYER_UI_UPDATE_INSTALLING)) &&
                        model->update_page_url && model->update_page_url[0] &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_PAGE, NK_UI_STR(SETTINGS_OPEN_RELEASE_PAGE), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE);
                    }
                    /* A device has no folder to open: Android keeps the APK itself. */
                    if (install_again && !device &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                }
                default:
                    break;
            }
            if (step != PLAYER_UI_UPDATE_DOWNLOADING && !asks &&
                nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                             busy ? NK_UI_BUTTON_PRIMARY : 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
}

/* Settings > Accessibility: the interface size, the text size, the
   high-contrast focus ring and Reduce motion. Each button steps through its
   values; Automatic follows the system, and the sentence says what the system
   asks for now. */
static void settings_accessibility(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                                   PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *system = safe_text(model->system_name, NK_UI_STR(SETTINGS_YOUR_SYSTEM));
    char interface_line[256];
    char contrast_line[256];
    char motion_line[256];
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ACCESSIBILITY), NK_UI_TYPE_TITLE, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    NK_UI_STR(SETTINGS_ACCESSIBILITY_LEAD),
                    NK_UI_TYPE_BODY_S, theme->muted);
    (void)snprintf(interface_line, sizeof(interface_line),
                   NK_UI_STR(SETTINGS_ACCESSIBILITY_SCALE_FORMAT),
                   system, model->system_scale_pct);
    (void)snprintf(contrast_line, sizeof(contrast_line),
                   NK_UI_STR(SETTINGS_ACCESSIBILITY_CONTRAST_FORMAT),
                   system, model->system_high_contrast ? NK_UI_STR(SETTINGS_ON_LOWERCASE)
                                                       : NK_UI_STR(SETTINGS_OFF_LOWERCASE));
    (void)snprintf(motion_line, sizeof(motion_line),
                   NK_UI_STR(SETTINGS_ACCESSIBILITY_MOTION_FORMAT),
                   system, model->system_reduced_motion ? NK_UI_STR(SETTINGS_OFF_LOWERCASE)
                                                        : NK_UI_STR(SETTINGS_ON_LOWERCASE));
    if (model->performance_mode) {
        (void)snprintf(motion_line, sizeof(motion_line), "%s",
                       NK_UI_STR(SETTINGS_PERFORMANCE_MOTION_SENTENCE));
    }
    if (scr_wizard_box_begin(ui, 0u)) {
        const WizardRow rows[] = {
            {NK_UI_STR(SETTINGS_INTERFACE), safe_text(model->interface_size, NK_UI_STR(SETTINGS_AUTOMATIC)),
                interface_line},
            {NK_UI_STR(SETTINGS_TEXT_SIZE), safe_text(model->text_size, NK_UI_STR(SETTINGS_STANDARD)),
             NK_UI_STR(SETTINGS_ACCESSIBILITY_TEXT_SIZE_EXPLANATION)},
            {NK_UI_STR(SETTINGS_CONTRAST), safe_text(model->high_contrast_choice, NK_UI_STR(SETTINGS_AUTOMATIC)),
                contrast_line},
            {NK_UI_STR(SETTINGS_MOTION), safe_text(model->reduce_motion_choice, NK_UI_STR(SETTINGS_AUTOMATIC)),
                motion_line},
            {NK_UI_STR(SETTINGS_THEME), safe_text(model->launcher_theme, NK_UI_STR(SETTINGS_STANDARD)),
             NK_UI_STR(SETTINGS_ACCESSIBILITY_THEME_EXPLANATION)}
        };
        /* The theme row is there once a second theme is offered (launcher_themes.h). */
        const size_t row_count = model->launcher_theme != NULL ? 5u : 4u;
        /* The buttons line up on one column at every text size. */
        WizardColumn column = scr_wizard_column(ui, rows, row_count, inner - 32.0f, false);
        if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE, SET_ID_TEXT + 0x300u,
                         rows[0].name, rows[0].value, rows[0].sentence, false, inner - 32.0f,
                         &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_INTERFACE_SIZE);
        }
        if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_TEXT_SIZE, SET_ID_TEXT + 0x30Cu,
                         rows[1].name, rows[1].value, rows[1].sentence, false, inner - 32.0f,
                         &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_TEXT_SIZE);
        }
        if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_HIGH_CONTRAST, SET_ID_TEXT + 0x304u,
                         rows[2].name, rows[2].value, rows[2].sentence, model->high_contrast,
                         inner - 32.0f, &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_HIGH_CONTRAST);
        }
        if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_REDUCE_MOTION, SET_ID_TEXT + 0x308u,
                         rows[3].name, rows[3].value, rows[3].sentence, model->reduce_motion,
                         inner - 32.0f, &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_REDUCE_MOTION);
        }
        if (row_count > 4u &&
            scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_LAUNCHER_THEME, SET_ID_TEXT + 0x3E0u,
                             rows[4].name, rows[4].value, rows[4].sentence, false, inner - 32.0f,
                             &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_LAUNCHER_THEME);
        }
        /* A press on any of them steps its value. */
        nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE);
        nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_TEXT_SIZE);
        nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_HIGH_CONTRAST);
        nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_REDUCE_MOTION);
        nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_LAUNCHER_THEME);
        nk_ui_end_container(ui);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
}

/* Settings > Performance mode (#5339): the switch, then everything it turns off, by what that
   saves. */
static void settings_performance(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                                 PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const float width = inner - 32.0f;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_PERFORMANCE), NK_UI_TYPE_TITLE, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_PERFORMANCE_LEAD), NK_UI_TYPE_BODY_S,
                    theme->muted);
    if (scr_wizard_box_begin(ui, 0u)) {
        const WizardRow row = {NK_UI_STR(SETTINGS_PERFORMANCE), settings_on_off(model->performance_mode),
                               NK_UI_STR(SETTINGS_PERFORMANCE_SENTENCE)};
        const WizardColumn column = scr_wizard_column(ui, &row, 1u, width, false);
        if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_PERFORMANCE_TOGGLE, SET_ID_TEXT + 0x320u,
                              row.name, row.sentence, model->performance_mode, width, &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_PERFORMANCE);
        }
        char graphics[320];
        const struct { const char *saves; const char *items; } list[] = {
            {NK_UI_STR(SETTINGS_PERFORMANCE_GPU), graphics},
            {NK_UI_STR(SETTINGS_PERFORMANCE_GPU_MEMORY), safe_text(model->performance_gpu_memory, "")},
            {NK_UI_STR(SETTINGS_PERFORMANCE_CPU), safe_text(model->performance_cpu, "")},
            {NK_UI_STR(SETTINGS_PERFORMANCE_LAUNCHER), NK_UI_STR(SETTINGS_PERFORMANCE_LAUNCHER_ITEMS)}
        };
        (void)snprintf(graphics, sizeof(graphics), NK_UI_STR(SETTINGS_PERFORMANCE_GPU_ITEMS_FORMAT),
                       safe_text(model->performance_gpu, ""));
        nk_ui_eyebrow(ui, SET_ID_TEXT + 0x330u, NK_UI_STR(SETTINGS_PERFORMANCE_LIST));
        for (size_t i = 0u; i < sizeof(list) / sizeof(list[0]); ++i) {
            const NkUiId id = SET_ID_TEXT + 0x331u + (NkUiId)(3u * i);
            NkUiLayout item = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
            if (!nk_ui_begin_container(ui, id, &item, NULL)) continue;
            nk_ui_text_role(ui, id + 1u, list[i].saves, NK_UI_TYPE_BODY, theme->paper);
            nk_ui_text_role(ui, id + 2u, nk_ui_frame_text(ui, list[i].items), NK_UI_TYPE_BODY_S,
                            theme->muted);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_text_role(ui, SET_ID_TEXT + 0x340u, NK_UI_STR(SETTINGS_PERFORMANCE_ACE_NOTE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
}

/* Settings > Enhanced (#2055; src/rt/ace.h): the global graphics preset and the play mode above
   six category tabs, the active tab's options as one compact row each, and one panel for the
   focused option's name, value, help and caveats. The library's page sets the defaults; a
   title's page sets that game's choices, where a part on Library default follows the library.
   A row is one focus stop: Left and Right step its value, the select button takes the next
   one, and a pointer picks any value. A row that cannot apply stays in the walk, dimmed and
   inert, so the panel can say why. The rows and the two pinned controls keep the shared
   PLAYER_UI_ID_* ids; the ids below are the page's own parts. */
#define SET_ID_ONLINE_ROWS SET_ID(0x000560u) /* the Online page's scrolling rows */
#define SET_ID_ENHANCED_TABS SET_ID(0x000520u)
#define SET_ID_ENHANCED_TABS_SPAN 0x10u
#define SET_ID_ENHANCED_PAGE SET_ID(0x000540u)
#define SET_ID_ENHANCED_MAIN SET_ID(0x000541u)
#define SET_ID_ENHANCED_LEFT SET_ID(0x000542u)
#define SET_ID_ENHANCED_PINNED SET_ID(0x000543u)
#define SET_ID_ENHANCED_LIST_ROW SET_ID(0x000544u)
#define SET_ID_ENHANCED_SCROLLBAR SET_ID(0x000545u)
#define SET_ID_ENHANCED_LIST SET_ID(0x000550u)       /* + the tab: one scroll position each */
#define SET_ID_ENHANCED_LIST_SPAN 0x08u
/* A part's values as pointer targets: part p's choice c, eight choices a part (the library's
   choice on a game's page included). A part with more shows "< value >" instead, which has no
   choice ids (settings_enhanced_part_row). */
#define PLAYER_ENHANCED_PART_MAX_CHOICES 8
#define SET_ID_ENHANCED_CHOICES(part, choice)                                               \
    SET_ID(0x000600u + (uint32_t)(part) * (4u * (uint32_t)PLAYER_ENHANCED_PART_MAX_CHOICES) + \
           (uint32_t)(choice) * 4u)
#define SET_ID_ENHANCED_DETAIL PLAYER_UI_ID_ENHANCED_DETAIL     /* SET_ID(0x000B00u) */
#define SET_ID_ENHANCED_DETAIL_BODY PLAYER_UI_ID_ENHANCED_DETAIL_BODY
#define SET_ID_ENHANCED_DETAIL_TRACK SET_ID(0x000B02u)
typedef char settings_enhanced_detail_ids_are_the_screens[
    PLAYER_UI_ID_ENHANCED_DETAIL == SET_ID(0x000B00u) &&
    PLAYER_UI_ID_ENHANCED_DETAIL_BODY == SET_ID(0x000B01u) ? 1 : -1];
#define SET_ID_ENHANCED_DIVIDER SET_ID(0x000D00u)    /* + the row's place in its list */
#define SET_ID_ENHANCED_DIVIDER_SPAN 0x40u
typedef char settings_enhanced_tabs_have_lists[
    PLAYER_UI_ENHANCED_GROUP_COUNT <= SET_ID_ENHANCED_LIST_SPAN ? 1 : -1];
typedef char settings_enhanced_choice_ids_end_before_the_panel[
    0x000600u + PLAYER_UI_ENHANCED_ROWS * 4u * PLAYER_ENHANCED_PART_MAX_CHOICES <= 0x000B00u
        ? 1 : -1];
typedef char settings_enhanced_rows_have_dividers[
    PLAYER_UI_ENHANCED_ROWS + 3 <= SET_ID_ENHANCED_DIVIDER_SPAN ? 1 : -1];

#define ENHANCED_BOX_PAD 8.0f        /* inside the list box */
#define ENHANCED_BOX_TOP 12.0f       /* above its first row: room for that row's focus ring */
#define ENHANCED_BOX_GAP 2.0f        /* between the pinned rows, the tabs and the list */
#define ENHANCED_PAGE_GAP 14.0f      /* between the page's parts, as in the card */
/* Inside the scrolling list, around its rows: room for a row's focus ring, the high-contrast
   one included, which the list would clip. */
#define ENHANCED_LIST_PAD 8.0f

/* The card's own padding above and below the page: nk_ui_dialog_begin_scroll's, inside the
   room scr_flow_begin gives the card between the bars. */
#define ENHANCED_CARD_PAD (NK_UI_DIALOG_PAD_TOP + NK_UI_DIALOG_PAD_BOTTOM)

#define ENHANCED_SCROLLBAR_ROOM 8.0f /* right of the list, kept on every tab so rows line up */
#define ENHANCED_TABS_HEIGHT 44.0f
#define ENHANCED_STEP_ARROW 28.0f
#define ENHANCED_CHIP_GAP 4.0f

/* A row and its value box keep the design system's target sizes (44 and 34 px) and grow with
   the text size. */
static float settings_enhanced_row_height(const NkUi *ui) {
    NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_BODY, 0u);
    return nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT, &name);
}

static float settings_enhanced_value_height(const NkUi *ui) {
    NkUiTextStyle value = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    return nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT_SMALL, &value);
}

static float settings_enhanced_chip_width(const NkUi *ui, const char *label) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    float width = ceilf(nk_ui_text_width(ui, label, &text)) + 2.0f * NK_UI_SPACE_3;
    return width < NK_UI_CONTROL_HEIGHT ? NK_UI_CONTROL_HEIGHT : width;
}

/* How wide a "< value >" box is for the widest of these values, so stepping never resizes it. */
static float settings_enhanced_stepper_width(const NkUi *ui, const char *const *values, int count,
                                             const char *extra) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    float widest = extra != NULL ? nk_ui_text_width(ui, extra, &text) : 0.0f;
    for (int i = 0; i < count; ++i) {
        float width = values[i] != NULL ? nk_ui_text_width(ui, values[i], &text) : 0.0f;
        if (width > widest) widest = width;
    }
    return ceilf(widest) + 2.0f * ENHANCED_STEP_ARROW + 2.0f * NK_UI_SPACE_2;
}

/* Opens one option row, the focus stop: its name, and its tags beside the name (an Experimental
   part's "Experimental", then a condition such as "Ace only"), on the left. The caller adds the
   value on the right and closes the row. A blank row is in the list and in the walk with nothing
   drawn in it (settings_enhanced_row_blank). */
static bool settings_enhanced_row_begin(NkUi *ui, NkUiId id, const char *name, const char *tag,
                                        bool experimental, bool dimmed, uint32_t flags,
                                        float name_limit,
                                        NkUiId up, NkUiId down, bool blank, float height) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool focused = nk_ui_button_focused(ui, id);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                 sizing_fixed(height), NK_UI_SPACE_3);
    NkUiStyle style;
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, dimmed ? theme->muted : theme->paper);
    memset(&style, 0, sizeof(style));
    row.align_y = NK_UI_ALIGN_CENTER;
    row.padding_left = row.padding_right = NK_UI_SPACE_3;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed
                      : focused || nk_ui_hovered(ui, id) ? theme->surface_high : 0u;
    name_style.wrap = false;
    if (name_limit < 40.0f) name_limit = 40.0f;
    nk_ui_register_button_between(ui, id, flags, up, down);
    /* The whole name, and in a blank row too: focus can stand on it. */
    nk_ui_access_set(ui, id, name);
    if (experimental) nk_ui_access_add(ui, id, NK_UI_STR(ADAPTER_EXPERIMENTAL));
    nk_ui_access_add(ui, id, tag);
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    if (!blank) {
        nk_ui_text(ui, nk_ui_child_id(id, 2u),
                   nk_ui_text_clamp(ui, safe_text(name, ""), &name_style, name_limit, 1),
                   &name_style);
        if (experimental) nk_ui_tag(ui, nk_ui_child_id(id, 9u), NK_UI_STR(ADAPTER_EXPERIMENTAL));
        if (tag != NULL) nk_ui_tag(ui, nk_ui_child_id(id, 3u), tag);
    }
    nk_ui_spacer(ui, nk_ui_child_id(id, 1u), sizing_grow(), sizing_fixed(1.0f));
    return true;
}

/* One arrow of a "< value >" box: a pointer target when the row can change. */
static bool settings_enhanced_arrow(NkUi *ui, NkUiId id, const char *mark, bool live) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(ENHANCED_STEP_ARROW),
                                  sizing_grow(), 0.0f);
    NkUiStyle style;
    bool hovered = live && nk_ui_hovered(ui, id);
    bool clicked = false;
    memset(&style, 0, sizeof(style));
    cell.align_x = NK_UI_ALIGN_CENTER;
    cell.align_y = NK_UI_ALIGN_CENTER;
    style.corner_radius = NK_UI_RADIUS_CONTROL - 1.0f;
    if (live) {
        nk_ui_register_button(ui, id, NK_UI_BUTTON_POINTER_ONLY);
        style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed
                          : hovered ? theme->surface_high : 0u;
    }
    if (nk_ui_begin_container(ui, id, &cell, &style)) {
        nk_ui_text_role(ui, nk_ui_child_id(id, 1u), mark, NK_UI_TYPE_LABEL,
                        !live ? theme->dim : hovered ? theme->paper : theme->muted);
        nk_ui_end_container(ui);
    }
    if (live) clicked = nk_ui_take_activation(ui, id);
    return clicked;
}

/* A row's value as "< value >" in its own box, the row's part 4. Returns -1 or 1 when the
   pointer clicked an arrow; the keys go to the row. */
static int settings_enhanced_stepper(NkUi *ui, NkUiId row_id, const char *value, float width,
                                     bool dimmed, bool value_muted) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiId prev = nk_ui_child_id(row_id, 5u);
    NkUiId next = nk_ui_child_id(row_id, 6u);
    bool row_focused = nk_ui_button_focused(ui, row_id) || nk_ui_button_focused(ui, prev) ||
                       nk_ui_button_focused(ui, next);
    NkUiLayout box = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width),
                                 sizing_fixed(settings_enhanced_value_height(ui)), 0.0f);
    NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    NkUiStyle style;
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL,
                                    dimmed || value_muted ? theme->muted : theme->paper);
    int step = 0;
    memset(&style, 0, sizeof(style));
    box.align_y = NK_UI_ALIGN_CENTER;
    cell.align_x = NK_UI_ALIGN_CENTER;
    cell.align_y = NK_UI_ALIGN_CENTER;
    style.fill_rgba = theme->surface;
    style.border_rgba = row_focused && !dimmed ? theme->accent_dark : theme->line_strong;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!nk_ui_begin_container(ui, nk_ui_child_id(row_id, 4u), &box, &style)) return 0;
    if (settings_enhanced_arrow(ui, prev, NK_UI_STR(SETTINGS_PREVIOUS_VALUE), !dimmed)) step = -1;
    if (nk_ui_begin_container(ui, nk_ui_child_id(row_id, 7u), &cell, NULL)) {
        nk_ui_text(ui, nk_ui_child_id(row_id, 8u),
                   nk_ui_text_clamp(ui, safe_text(value, ""), &text,
                                    width - 2.0f * ENHANCED_STEP_ARROW - NK_UI_SPACE_2, 1),
                   &text);
        nk_ui_end_container(ui);
    }
    if (settings_enhanced_arrow(ui, next, NK_UI_STR(SETTINGS_NEXT_VALUE), !dimmed)) step = 1;
    nk_ui_end_container(ui);
    /* The keys stay with the row: a clicked arrow hands focus back to it. */
    if (nk_ui_button_focused(ui, prev) || nk_ui_button_focused(ui, next)) nk_ui_focus(ui, row_id);
    return step;
}

/* What the keys did to the row `id`: -1 or 1 for Left and Right on the focused row, and
   whether the select button, or a click on the row itself, asked for the next value. A press
   is the row's when the row had the focus as it was made (nk_ui_take_activation), so a row
   takes its press even when a move queued after it has taken the focus on in the same
   frame. */
static int settings_enhanced_row_keys(NkUi *ui, NkUiId id, bool *activated) {
    NkUiNavDir direction = NK_UI_DIR_NONE;
    *activated = false;
    if (nk_ui_button_focused(ui, id) && nk_ui_take_event(ui, NK_UI_EV_NAV, &direction)) {
        return direction == NK_UI_DIR_LEFT ? -1 : direction == NK_UI_DIR_RIGHT ? 1 : 0;
    }
    *activated = nk_ui_take_activation(ui, id);
    return 0;
}

/* A pinned row or Frame pacing: a name and "< value >". Sets *step to -1 or 1 for Left, Right
   or a clicked arrow, and *activated for the select button; returns whether it has focus. */
static bool settings_enhanced_step_row(NkUi *ui, NkUiId id, const char *name, const char *value,
                                       float width, float box_width, NkUiId up, NkUiId down,
                                       bool blank, float height, int *step, bool *activated) {
    bool focused;
    int keys;
    *step = 0;
    *activated = false;
    if (!settings_enhanced_row_begin(ui, id, name, NULL, false, false,
                                     NK_UI_BUTTON_OWNS_HORIZONTAL,
                                     width - box_width - 3.0f * NK_UI_SPACE_3, up, down,
                                     blank, height)) {
        return false;
    }
    nk_ui_access_add(ui, id, value);
    if (!blank) *step = settings_enhanced_stepper(ui, id, value, box_width, false, false);
    nk_ui_end_container(ui);
    focused = nk_ui_button_focused(ui, id);
    keys = settings_enhanced_row_keys(ui, id, activated);
    if (keys != 0) *step = keys;
    return focused;
}

/* One value of a part, in its own box. A pointer picks it; the keys go to its row. `on` is
   whether the row's value is other than Off: the accent marks a value that is on or chosen
   (16x, On), and a selected Off is marked as the library's value is, by the raised box with
   an edge that stands 3:1 or more from the list and from the box (selected_neutral_edge),
   and by primary text, so a tab of options that are off is not a column of accent boxes. A
   dimmed row's mark has a weaker edge (selected_neutral_edge_dimmed, still 3:1 from the
   list), so that an inert row does not look as live as the rows around it. */
static bool settings_enhanced_chip(NkUi *ui, NkUiId id, const char *label, bool selected,
                                   bool inherited, bool dimmed, bool on) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool live = !dimmed;
    bool hovered = live && nk_ui_hovered(ui, id);
    bool lit = selected && on && !inherited && !dimmed;
    NkUiLayout chip = layout_make(NK_UI_LAYOUT_ROW,
                                  sizing_fixed(settings_enhanced_chip_width(ui, label)),
                                  sizing_fixed(settings_enhanced_value_height(ui)), 0.0f);
    NkUiStyle style;
    /* Ink on the accent fill, as a primary button; a selected Off, the library's value and a
       dimmed row's value are marked by a raised box and never by the accent. */
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL,
                                    lit ? theme->ink
                                    : selected || hovered ? theme->paper
                                    : dimmed ? theme->dim : theme->muted);
    memset(&style, 0, sizeof(style));
    chip.align_x = NK_UI_ALIGN_CENTER;
    chip.align_y = NK_UI_ALIGN_CENTER;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    style.fill_rgba = lit ? (live && nk_ui_pressed(ui, id) ? theme->accent_pressed
                             : hovered ? theme->accent_hover : theme->accent_dark)
                      : live && nk_ui_pressed(ui, id) ? theme->pressed
                      : selected || hovered ? theme->surface_high : theme->surface;
    style.border_rgba = lit ? style.fill_rgba
                        : !selected ? theme->line
                        : dimmed ? theme->selected_neutral_edge_dimmed
                                 : theme->selected_neutral_edge;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    if (selected && dimmed) text.rgba = theme->muted;
    if (selected && inherited && !dimmed) text.rgba = theme->muted;
    /* A dimmed choice stays inert, but its hit box keeps a click from stepping
       the row behind it. It is not part of the keyboard focus order. */
    nk_ui_register_button(ui, id, NK_UI_BUTTON_POINTER_ONLY);
    if (nk_ui_begin_container(ui, id, &chip, &style)) {
        nk_ui_text(ui, nk_ui_child_id(id, 1u), label, &text);
        nk_ui_end_container(ui);
    }
    const bool activated = nk_ui_take_activation(ui, id);
    return live && activated;
}

static void settings_enhanced_choice_action(PlayerUiAction *result, int part, bool title,
                                            int choice) {
    *result = settings_op(PLAYER_UI_SETTINGS_SET_ENHANCED_PART);
    result->title_index = (size_t)part;
    result->choice_index = title ? choice - 1 : choice;
}

/* A part's value `choice` in words: on a game's page the library's choice comes first. */
static const char *settings_enhanced_part_label(const PlayerUiEnhancedRow *row, bool title,
                                                int choice) {
    return title && choice == 0 ? safe_text(row->library_value, NK_UI_STR(SETTINGS_LIBRARY))
                                : safe_text(row->labels[choice - (title ? 1 : 0)], NK_UI_STR(SETTINGS_OFF));
}

/* The room a row's tags take beside its name (settings_enhanced_row_begin): each tag, its caps
   and 10 px either side as nk_ui_tag draws it, and the gap before it. The tags are never cut;
   the name gives up the room. */
static float settings_enhanced_tags_width(NkUi *ui, const char *tag, bool experimental) {
    const char *tags[2] = {experimental ? NK_UI_STR(ADAPTER_EXPERIMENTAL) : NULL, tag};
    NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
    float width = 0.0f;
    for (int i = 0; i < 2; ++i) {
        if (tags[i] == NULL) continue;
        width += ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, tags[i]), &style)) + 20.0f +
                 NK_UI_SPACE_3;
    }
    return width;
}

/* A part's row: name, tags, then a switch or a list of choices. When
   the values do not fit beside the name (a larger text size), or the part has more of them
   than PLAYER_ENHANCED_PART_MAX_CHOICES, the row shows "< value >" instead. Returns whether
   the row has focus. */
static bool settings_enhanced_part_row(NkUi *ui, const PlayerUiSettingsModel *model,
                                       const PlayerUiEnhancedRow *row, float width, float height, NkUiId up,
                                       bool blank, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool title = model->enhanced_title != NULL && row->part < PLAYER_PART_COUNT;
    const int choice_count = row->label_count + (title ? 1 : 0);
    const int unavailable = row->unavailable_label > 0
        ? row->unavailable_label - 1 + (title ? 1 : 0) : -1;
    /* A title adds Library. FSR 1 / Off also has two choices but names a method. */
    const bool toggle = choice_count == 2 && !title && row->part != PLAYER_PART_UPSCALE;
    const bool boxed = choice_count <= PLAYER_ENHANCED_PART_MAX_CHOICES;
    const NkUiId id = PLAYER_UI_ID_ENHANCED_PART(row->part);
    const char *labels[PLAYER_ENHANCED_PART_MAX_CHOICES];
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    float inner = width - 2.0f * NK_UI_SPACE_3;
    float choices_width = 0.0f;
    float tag_width = settings_enhanced_tags_width(ui, row->tag, row->experimental);
    float name_width = ceilf(nk_ui_text_width(ui, safe_text(row->name, ""), &name_style));
    int selected = row->selected_index;
    int step = 0;
    int picked = -1;
    bool focused = false;
    bool activated = false;
    bool compact;
    if (choice_count <= 0) return false;
    if (selected < 0 || selected >= choice_count) selected = 0;
    if (toggle) {
        choices_width = nk_ui_toggle_width(ui, NULL);
        compact = false;
    } else if (boxed) {
        for (int choice = 0; choice < choice_count; ++choice) {
            labels[choice] = settings_enhanced_part_label(row, title, choice);
            choices_width += settings_enhanced_chip_width(ui, labels[choice]);
        }
        choices_width += ENHANCED_CHIP_GAP * (float)(choice_count - 1);
        compact = name_width + NK_UI_SPACE_3 + tag_width + choices_width > inner;
        if (compact) {
            choices_width = settings_enhanced_stepper_width(ui, labels, choice_count, NULL);
        }
    } else {
        /* More values than value boxes: the box is as wide as the widest of them. */
        compact = true;
        choices_width = 0.0f;
        for (int choice = 0; choice < choice_count; ++choice) {
            const char *label = settings_enhanced_part_label(row, title, choice);
            float one = settings_enhanced_stepper_width(ui, &label, 1, NULL);
            if (one > choices_width) choices_width = one;
        }
    }
    if (compact && choices_width > inner * 0.6f) choices_width = inner * 0.6f;
    if (!settings_enhanced_row_begin(ui, id, row->name, row->tag, row->experimental,
                                     row->disabled, NK_UI_BUTTON_OWNS_HORIZONTAL,
                                     inner - NK_UI_SPACE_3 - tag_width - choices_width, up, 0u,
                                     blank, height)) {
        return false;
    }
    if (toggle) {
        nk_ui_access_switch(ui, id, row->stored_on);
    } else {
        nk_ui_access_add(ui, id, settings_enhanced_part_label(row, title, selected));
    }
    if (row->disabled) {
        nk_ui_access_dim(ui, id);
        nk_ui_access_add(ui, id, row->disabled_reason);
    }
    if (blank) {
        /* nothing: see settings_enhanced_row_blank */
    } else if (toggle) {
        nk_ui_toggle_content(ui, id, NULL, row->stored_on, row->disabled);
    } else if (compact) {
        step = settings_enhanced_stepper(ui, id, settings_enhanced_part_label(row, title, selected),
                                         choices_width, row->disabled, title && selected == 0);
    } else {
        NkUiLayout choices = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         ENHANCED_CHIP_GAP);
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 4u), &choices, NULL)) {
            for (int choice = 0; choice < choice_count; ++choice) {
                NkUiId chip = SET_ID_ENHANCED_CHOICES(row->part, choice);
                if (settings_enhanced_chip(ui, chip, labels[choice], choice == selected,
                                           title && choice == 0,
                                           row->disabled || choice == unavailable, row->on)) {
                    picked = choice;
                }
                /* The keys stay with the row: a clicked value hands focus back to it. */
                if (nk_ui_button_focused(ui, chip)) nk_ui_focus(ui, id);
            }
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
    focused = nk_ui_button_focused(ui, id);
    {
        int keys = settings_enhanced_row_keys(ui, id, &activated);
        if (keys != 0) step = keys;
    }
    if (row->disabled) return focused;
    if (picked >= 0) {
        settings_enhanced_choice_action(result, row->part, title, picked);
    } else if (step != 0) {
        int choice = (selected + step + choice_count) % choice_count;
        if (choice == unavailable) choice = (choice + step + choice_count) % choice_count;
        settings_enhanced_choice_action(result, row->part, title, choice);
    } else if (activated) {
        *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART);
        result->title_index = (size_t)row->part;
    }
    return focused;
}

/* A game's texture pack rows: the name, what is chosen, and the action in its own box. */
static bool settings_enhanced_action_row(NkUi *ui, NkUiId id, const char *name,
                                         const char *value, const char *action, float width, float height,
                                         NkUiId up, bool blank, PlayerUiAction *result,
                                         PlayerUiSettingsOp op) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    NkUiTextStyle value_text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    NkUiTextStyle action_text = nk_ui_type(NK_UI_TYPE_LABEL, theme->paper);
    NkUiLayout button = layout_make(NK_UI_LAYOUT_ROW,
                                    sizing_fixed(settings_enhanced_chip_width(ui, action)),
                                    sizing_fixed(settings_enhanced_value_height(ui)), 0.0f);
    NkUiStyle button_style;
    float inner = width - 2.0f * NK_UI_SPACE_3;
    float name_width = ceilf(nk_ui_text_width(ui, name, &name_style));
    float value_room = inner - name_width - settings_enhanced_chip_width(ui, action) -
                       2.0f * NK_UI_SPACE_3;
    bool focused;
    memset(&button_style, 0, sizeof(button_style));
    value_text.wrap = false;
    button.align_x = NK_UI_ALIGN_CENTER;
    button.align_y = NK_UI_ALIGN_CENTER;
    if (!settings_enhanced_row_begin(ui, id, name, NULL, false, false,
                                     op == PLAYER_UI_SETTINGS_REMOVE_TEXPACK ? NK_UI_BUTTON_FINAL : 0u,
                                     name_width + 1.0f,
                                     up, 0u, blank, height)) {
        return false;
    }
    focused = nk_ui_button_focused(ui, id);
    nk_ui_access_add(ui, id, value);
    nk_ui_access_add(ui, id, action);
    if (blank) {
        nk_ui_end_container(ui);
        if (nk_ui_take_activation(ui, id)) *result = settings_op(op);
        return focused;
    }
    if (value != NULL && value[0] != '\0' && value_room >= 60.0f) {
        /* The whole value is in the panel; here it is cut to the room the row has. */
        nk_ui_text(ui, nk_ui_child_id(id, 4u),
                   nk_ui_text_clamp(ui, value, &value_text, value_room, 1), &value_text);
    }
    button_style.fill_rgba = theme->surface;
    button_style.border_rgba = focused ? theme->accent_dark : theme->line_strong;
    button_style.border_width = NK_UI_BORDER_HAIRLINE;
    button_style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 5u), &button, &button_style)) {
        nk_ui_text(ui, nk_ui_child_id(id, 6u), action, &action_text);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
    if (nk_ui_take_activation(ui, id)) *result = settings_op(op);
    return focused;
}

/* What the panel says about one control. */
typedef struct {
    bool focused;          /* it is the focused control, not the tab's first one */
    const char *name;
    const char *value;
    const char *sentence;
    const char *note;      /* why the row is dimmed, or the preset's note; NULL for none */
    const char *tag;       /* the row's tag ("Ace only"); NULL for none */
    bool experimental;     /* an Experimental part: the panel tags it "Experimental" too */
    const char *scope;     /* on a game's page, whose value it is; NULL for none */
    bool value_muted;      /* the library's value on a game's page, or a dimmed row's */
} SettingsEnhancedDetail;

/* A thin thumb beside a list (or the panel's column) that scrolls: where the window on its
   content is. `id` is the track's, the thumb's ids its children. */
/* Measure a byte slice of a licence document line at the active text scale. */
static float settings_license_doc_measure_slice(const NkUi *ui, const NkUiTextStyle *style,
                                                const char *s, size_t n) {
    char buf[2048];
    if (n == 0u) return 0.0f;
    if (n >= sizeof(buf)) n = sizeof(buf) - 1u;
    memcpy(buf, s, n);
    buf[n] = '\0';
    return nk_ui_text_width(ui, buf, style);
}

/* Advance one wrapped visual row from line[seg..len) using the active font metrics.
   Returns the byte length of this row (without any consumed break space) and stores
   the start offset of the next row in *out_next_seg. */
static size_t settings_license_doc_wrap_next(const NkUi *ui, const NkUiTextStyle *style,
                                             float max_width, const char *line, size_t len,
                                             size_t seg, size_t *out_next_seg) {
    enum { MAX_SLICE = 2047u };
    size_t rem = len - seg;
    size_t end;
    size_t fits;
    size_t over;
    if (rem <= (size_t)MAX_SLICE &&
        settings_license_doc_measure_slice(ui, style, line + seg, rem) <= max_width) {
        *out_next_seg = len;
        return rem;
    }
    end = rem <= (size_t)MAX_SLICE ? len : seg + (size_t)MAX_SLICE;
    while (end > seg && (((unsigned char)line[end]) & 0xC0u) == 0x80u) --end;
    if (end == seg) {
        end = seg + 1u;
        while (end < len && (((unsigned char)line[end]) & 0xC0u) == 0x80u) ++end;
    }
    fits = seg;
    over = end;
    for (;;) {
        size_t mid = fits + (over - fits) / 2u;
        while (mid > fits && (((unsigned char)line[mid]) & 0xC0u) == 0x80u) --mid;
        if (mid == fits) {
            mid = fits + 1u;
            while (mid < over && (((unsigned char)line[mid]) & 0xC0u) == 0x80u) ++mid;
            if (mid >= over) break;
        }
        if (settings_license_doc_measure_slice(ui, style, line + seg, mid - seg) <= max_width) {
            fits = mid;
        } else {
            over = mid;
        }
    }
    if (over == end &&
        settings_license_doc_measure_slice(ui, style, line + seg, end - seg) <= max_width) {
        fits = end;
    }
    if (fits == seg) {
        fits = seg + 1u;
        while (fits < end && (((unsigned char)line[fits]) & 0xC0u) == 0x80u) ++fits;
    }
    if (fits < len && line[fits] == ' ') {
        *out_next_seg = fits + 1u;
        return fits - seg;
    }
    if (fits < len) {
        size_t break_at = 0u;
        for (size_t at = fits; at > seg + 1u; --at) {
            if (line[at - 1u] == ' ') {
                size_t probe = at - 1u;
                while (probe > seg && line[probe - 1u] == ' ') --probe;
                if (probe > seg) {
                    break_at = at;
                    break;
                }
            }
        }
        if (break_at > 0u) {
            *out_next_seg = break_at;
            return (break_at - 1u) - seg;
        }
        /* No word break fits: prefer a URL/path separator in the second half of the row. */
        {
            size_t cut = fits;
            for (size_t at = fits; at > seg + 1u; --at) {
                char c = line[at - 1u];
                if (c == '/' || c == '\\' || c == '_' || c == '-' || c == '.') {
                    if (2u * (at - seg) >= fits - seg) {
                        cut = at;
                    }
                    break;
                }
            }
            *out_next_seg = cut;
            return cut - seg;
        }
    }
    *out_next_seg = fits;
    return fits - seg;
}

/* Bounded wrapped-row cache for PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC (#4642).
   The loader caps documents at 262,144 bytes (player_app_open_license_document),
   so at most 262,145 visual rows can exist even at 1 byte per row. */
#define SETTINGS_LICENSE_DOC_MAX_ROWS 262145u

typedef struct {
    uint32_t line_index;
    uint32_t offset;
    uint32_t length;
} SettingsLicenseDocRow;

typedef struct {
    bool valid;
    PlayerUiLicenseDoc doc_kind;
    const char *const *lines_ptr;
    size_t line_count;
    const char *first_line_ptr;
    const char *last_line_ptr;
    uint64_t content_hash;
    float text_width;
    float text_scale;
    float density;
    int font;
    int size_px;
    float letter_spacing;
    float line_height;
    float total_height;
    SettingsLicenseDocRow *rows;
    size_t row_count;
    size_t row_cap;
} SettingsLicenseDocCache;

static void settings_license_doc_cache_destroy(void *ptr) {
    SettingsLicenseDocCache *cache = (SettingsLicenseDocCache *)ptr;
    if (cache == NULL) return;
    free(cache->rows);
    free(cache);
}

static uint64_t settings_license_doc_hash(const char *const *lines, size_t count) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < count; ++i) {
        const char *line = lines[i];
        if (line != NULL) {
            for (const unsigned char *p = (const unsigned char *)line; *p != '\0'; ++p) {
                h ^= (uint64_t)(*p);
                h *= 1099511628211ULL;
            }
        }
        h ^= 0xFFu;
        h *= 1099511628211ULL;
    }
    return h;
}

static bool settings_license_doc_cache_push(SettingsLicenseDocCache *cache,
                                            size_t line_index, size_t offset, size_t length) {
    if (cache->row_count >= (size_t)SETTINGS_LICENSE_DOC_MAX_ROWS) {
        return false;
    }
    if (line_index > (size_t)UINT32_MAX || offset > (size_t)UINT32_MAX ||
        length > (size_t)UINT32_MAX) {
        return false;
    }
    if (cache->row_count == cache->row_cap) {
        size_t next_cap = cache->row_cap > 0u ? cache->row_cap * 2u : 256u;
        SettingsLicenseDocRow *grown;
        if (next_cap > (size_t)SETTINGS_LICENSE_DOC_MAX_ROWS) {
            next_cap = (size_t)SETTINGS_LICENSE_DOC_MAX_ROWS;
        }
        if (next_cap <= cache->row_cap ||
            next_cap > SIZE_MAX / sizeof(SettingsLicenseDocRow)) {
            return false;
        }
        grown = (SettingsLicenseDocRow *)realloc(cache->rows,
                                                 next_cap * sizeof(SettingsLicenseDocRow));
        if (grown == NULL) {
            return false;
        }
        cache->rows = grown;
        cache->row_cap = next_cap;
    }
    cache->rows[cache->row_count].line_index = (uint32_t)line_index;
    cache->rows[cache->row_count].offset = (uint32_t)offset;
    cache->rows[cache->row_count].length = (uint32_t)length;
    cache->row_count++;
    return true;
}

static SettingsLicenseDocCache *settings_license_doc_cache_get(
    NkUi *ui, const PlayerUiSettingsModel *model, const NkUiTextStyle *style,
    float text_width, float line_h) {
    size_t logical_count = model->license_doc_lines != NULL ? model->license_doc_line_count : 0u;
    const char *first_line = logical_count > 0u ? model->license_doc_lines[0] : NULL;
    const char *last_line = logical_count > 0u ? model->license_doc_lines[logical_count - 1u] : NULL;
    uint64_t content_hash = logical_count > 0u
        ? settings_license_doc_hash(model->license_doc_lines, logical_count)
        : 0u;
    float text_scale = nk_ui_text_scale(ui);
    float density = nk_ui_density(ui);
    /* Only this viewer's own cache: one another screen set is replaced below, never read. */
    SettingsLicenseDocCache *cache = (SettingsLicenseDocCache *)nk_ui_screen_cache_of(
        ui, settings_license_doc_cache_destroy);
    if (cache != NULL && cache->valid &&
        cache->doc_kind == model->license_doc_kind &&
        cache->lines_ptr == model->license_doc_lines &&
        cache->line_count == logical_count &&
        cache->first_line_ptr == first_line &&
        cache->last_line_ptr == last_line &&
        cache->content_hash == content_hash &&
        cache->text_width == text_width &&
        cache->text_scale == text_scale &&
        cache->density == density &&
        cache->font == style->font &&
        cache->size_px == style->size_px &&
        cache->letter_spacing == style->letter_spacing &&
        cache->line_height == style->line_height) {
        return cache;
    }
    if (cache == NULL) {
        cache = (SettingsLicenseDocCache *)calloc(1u, sizeof(*cache));
        if (cache == NULL) {
            nk_ui_report_screen_cache_error(ui);
            return NULL;
        }
        nk_ui_set_screen_cache(ui, cache, settings_license_doc_cache_destroy);
    }
    cache->valid = false;
    cache->row_count = 0u;
    cache->total_height = 0.0f;
    for (size_t i = 0u; i < logical_count; ++i) {
        const char *line = model->license_doc_lines[i];
        if (line == NULL || line[0] == '\0') {
            if (!settings_license_doc_cache_push(cache, i, 0u, 0u)) {
                free(cache->rows);
                cache->rows = NULL;
                cache->row_cap = 0u;
                cache->row_count = 0u;
                nk_ui_report_screen_cache_error(ui);
                return NULL;
            }
        } else {
            size_t len = strlen(line);
            size_t seg = 0u;
            while (seg < len) {
                size_t next_seg = len;
                size_t take = settings_license_doc_wrap_next(ui, style, text_width, line, len, seg,
                                                             &next_seg);
                if (!settings_license_doc_cache_push(cache, i, seg, take)) {
                    free(cache->rows);
                    cache->rows = NULL;
                    cache->row_cap = 0u;
                    cache->row_count = 0u;
                    nk_ui_report_screen_cache_error(ui);
                    return NULL;
                }
                seg = next_seg;
            }
        }
    }
    cache->doc_kind = model->license_doc_kind;
    cache->lines_ptr = model->license_doc_lines;
    cache->line_count = logical_count;
    cache->first_line_ptr = first_line;
    cache->last_line_ptr = last_line;
    cache->content_hash = content_hash;
    cache->text_width = text_width;
    cache->text_scale = text_scale;
    cache->density = density;
    cache->font = style->font;
    cache->size_px = style->size_px;
    cache->letter_spacing = style->letter_spacing;
    cache->line_height = style->line_height;
    cache->total_height = (float)cache->row_count * line_h;
    cache->valid = true;
    return cache;
}

void player_ui_settings_license_doc_cache_free(NkUi *ui) {
    nk_ui_free_screen_cache_of(ui, settings_license_doc_cache_destroy);
}

static void settings_enhanced_scrollbar(NkUi *ui, NkUiId id, NkUiId list) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout track = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(ENHANCED_SCROLLBAR_ROOM),
                                   sizing_grow(), 0.0f);
    NkUiScrollState state;
    track.align_x = NK_UI_ALIGN_END;
    if (!nk_ui_begin_container(ui, id, &track, NULL)) return;
    if (nk_ui_scroll_state(ui, list, &state) && state.max_offset > 0.5f &&
        state.viewport > 1.0f) {
        float content = state.max_offset + state.viewport;
        float thumb = state.viewport * state.viewport / content;
        float top;
        NkUiStyle fill;
        NkUiLayout bar;
        if (thumb < 24.0f) thumb = 24.0f;
        if (thumb > state.viewport) thumb = state.viewport;
        top = (state.viewport - thumb) * (state.offset / state.max_offset);
        if (top < 0.0f) top = 0.0f;
        if (top > state.viewport - thumb) top = state.viewport - thumb;
        memset(&fill, 0, sizeof(fill));
        fill.fill_rgba = theme->line_strong;
        fill.corner_radius = 2.0f;
        bar = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(4.0f), sizing_fixed(thumb), 0.0f);
        nk_ui_spacer(ui, nk_ui_child_id(id, 1u), sizing_fixed(4.0f), sizing_fixed(top));
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 2u), &bar, &fill)) {
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* What the panel showed last, so that another option's text starts at the panel's top: the
   control with focus and the option's name (a name longer than the copy is told apart by its
   length and its first bytes). The page is drawn from one thread. */
static struct {
    const NkUi *ui;
    NkUiId focused;
    size_t name_length;
    char name[128];
} s_enhanced_detail;

/* Records what the panel shows this frame; true when that is not what it showed last. */
static bool settings_enhanced_detail_changed(NkUi *ui, const SettingsEnhancedDetail *detail) {
    const char *name = safe_text(detail->name, "");
    const size_t length = strlen(name);
    const NkUiId focused = nk_ui_focused(ui);
    const bool changed = s_enhanced_detail.ui != ui || s_enhanced_detail.focused != focused ||
                         s_enhanced_detail.name_length != length ||
                         strncmp(s_enhanced_detail.name, name, sizeof(s_enhanced_detail.name) - 1u) != 0;
    if (changed) {
        s_enhanced_detail.ui = ui;
        s_enhanced_detail.focused = focused;
        s_enhanced_detail.name_length = length;
        snprintf(s_enhanced_detail.name, sizeof(s_enhanced_detail.name), "%s", name);
    }
    return changed;
}

/* Where the panel's column is scrolled this frame. A new option shows from the top. Page Up
   and Page Down (the pad's triggers) move it a column less one line, as on the developer log,
   so a line carries over; the wheel and a drag scroll it as any scroll container. A press
   before the column is first laid out is dropped. Focus stays on the row: the panel is read,
   never focused. */
static void settings_enhanced_detail_scroll(NkUi *ui, const SettingsEnhancedDetail *detail,
                                            float line) {
    const bool fresh = settings_enhanced_detail_changed(ui, detail);
    NkUiScrollState state;
    NkUiNavDir page;
    bool known;
    float offset;
    float start;
    known = nk_ui_scroll_state(ui, SET_ID_ENHANCED_DETAIL_BODY, &state);
    offset = fresh || !known ? 0.0f : state.offset;
    start = offset;
    while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        float step = known && state.viewport > 2.0f * line ? state.viewport - line : line;
        offset += page == NK_UI_DIR_RIGHT ? step : -step;
    }
    if (known && offset > state.max_offset) offset = state.max_offset;
    if (!known || offset < 0.0f) offset = 0.0f;
    if (fresh || fabsf(offset - start) >= 0.5f) {
        nk_ui_scroll_to(ui, SET_ID_ENHANCED_DETAIL_BODY, offset);
    }
}

/* The panel beside the list: the option's name, value and whole description. It is exactly as
   tall as the list box beside it (a percentage of the row they share, so its text never makes
   the row taller), and its text is a column inside it that scrolls where it is taller than
   that, with a thumb at the panel's right edge, as the list has. Every sentence wraps whole at
   its words, and a word wider than the column (a texture pack folder's name, a long compound)
   is broken across lines inside it (nk_ui_text_break), so nothing is cut or drawn past the
   panel. */
static void settings_enhanced_details(NkUi *ui, const SettingsEnhancedDetail *detail,
                                      float width) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout panel = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width), sizing_grow(),
                                   NK_UI_SPACE_1);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_HEADING, theme->paper);
    NkUiTextStyle value = nk_ui_type(NK_UI_TYPE_BODY,
                                     detail->value_muted ? theme->muted : theme->paper);
    NkUiTextStyle sentence = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
    /* The text's column: the panel less its padding, the gap and the thumb's track. The
       thumb sits in the panel's right padding, where the list's sits in its box's. */
    const float column = width - NK_UI_SPACE_4 - ENHANCED_BOX_PAD - NK_UI_SPACE_1 -
                         ENHANCED_SCROLLBAR_ROOM;
    NkUiLayout body = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_grow(),
                                  NK_UI_SPACE_3);
    /* As tall as the row it shares with the list box, which only that box sizes. */
    panel.height.kind = NK_UI_SIZE_PERCENT;
    panel.height.value = 1.0f;
    panel.padding_left = NK_UI_SPACE_4;
    panel.padding_right = ENHANCED_BOX_PAD;
    panel.padding_top = panel.padding_bottom = NK_UI_SPACE_4;
    body.scroll = true;
    settings_enhanced_detail_scroll(ui, detail, nk_ui_line_height(ui, &sentence));
    if (!nk_ui_begin_container(ui, SET_ID_ENHANCED_DETAIL, &panel, &style)) return;
    if (nk_ui_begin_container(ui, SET_ID_ENHANCED_DETAIL_BODY, &body, NULL)) {
        if (detail->focused) nk_ui_eyebrow(ui, SET_ID_TEXT + 0x701u, NK_UI_STR(SETTINGS_FOCUSED_OPTION));
        nk_ui_text(ui, SET_ID_TEXT + 0x702u,
                   nk_ui_text_break(ui, safe_text(detail->name, NK_UI_STR(SETTINGS_ENHANCED)), &name, column),
                   &name);
        if (detail->value != NULL && detail->value[0] != '\0') {
            nk_ui_text(ui, SET_ID_TEXT + 0x703u,
                       nk_ui_text_break(ui, detail->value, &value, column), &value);
        }
        if (detail->experimental || detail->tag != NULL || detail->scope != NULL) {
            /* The tags wrap onto a second row where they do not fit (a larger text size). */
            const char *tags[3] = {detail->experimental ? NK_UI_STR(ADAPTER_EXPERIMENTAL) : NULL,
                                   detail->tag, detail->scope};
            static const uint32_t tag_ids[3] = {0x709u, 0x704u, 0x705u};
            NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_2);
            NkUiFlowRow flow;
            if (nk_ui_flow_begin(ui, &flow, SET_ID_TEXT + 0x708u, &row, column)) {
                for (int i = 0; i < 3; ++i) {
                    if (tags[i] == NULL) continue;
                    /* nk_ui_tag: its caps and 10 px either side. */
                    nk_ui_flow_item(ui, &flow,
                                    ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, tags[i]), &label)) +
                                        20.0f);
                    nk_ui_tag(ui, SET_ID_TEXT + tag_ids[i], tags[i]);
                }
                nk_ui_flow_end(ui, &flow);
            }
        }
        if (detail->sentence != NULL && detail->sentence[0] != '\0') {
            nk_ui_text(ui, SET_ID_TEXT + 0x706u,
                       nk_ui_text_break(ui, detail->sentence, &sentence, column), &sentence);
        }
        if (detail->note != NULL && detail->note[0] != '\0') {
            nk_ui_text(ui, SET_ID_TEXT + 0x707u,
                       nk_ui_text_break(ui, detail->note, &sentence, column), &sentence);
        }
        nk_ui_end_container(ui);
    }
    settings_enhanced_scrollbar(ui, SET_ID_ENHANCED_DETAIL_TRACK, SET_ID_ENHANCED_DETAIL_BODY);
    nk_ui_end_container(ui);
}

/* A texture pack is a folder the player picks, and Android's file picker gives no folder: there
   the page has no Choose, and no Texture pack switch without a pack for it to draw. */
static bool settings_texpack_choosable(const PlayerUiSettingsModel *model) {
    return model->texpack_row && player_ui_host_is_pc(model->host);
}

static bool settings_enhanced_row_visible(const PlayerUiSettingsModel *model, int index) {
    const PlayerUiEnhancedRow *row = &model->enhanced_rows[index];
    if (row->part == PLAYER_PART_TEXPACK) {
        return player_ui_host_is_pc(model->host) || model->texpack_chosen;
    }
    if (row->part != PLAYER_PART_WIDE_SHAPE) return true;
    for (int i = 0; i < model->enhanced_row_count && i < PLAYER_UI_ENHANCED_ROWS; ++i) {
        if (model->enhanced_rows[i].part == PLAYER_PART_WIDE) {
            return model->enhanced_rows[i].on;
        }
    }
    return false;
}

static void settings_enhanced_row_detail(SettingsEnhancedDetail *detail,
                                         const PlayerUiEnhancedRow *row, bool title,
                                         bool focused) {
    memset(detail, 0, sizeof(*detail));
    detail->focused = focused;
    detail->name = row->name;
    detail->value = row->value;
    detail->sentence = row->sentence;
    detail->note = row->part >= PLAYER_PART_COUNT ? NK_UI_STR(ADAPTER_TWEAK_NOTICE)
                   : row->disabled ? row->disabled_reason : NULL;
    detail->tag = row->tag;
    detail->experimental = row->experimental;
    /* Whose value it is; a value the page forces (a dimmed row's Off) is nobody's choice. */
    detail->scope = !title ? NULL
                    : row->inherited ? NK_UI_STR(SETTINGS_LIBRARY_DEFAULT)
                    : row->disabled ? NULL : NK_UI_STR(SETTINGS_THIS_GAME);
    detail->value_muted = row->inherited || row->disabled;
}

/* The panel for a focused row that is not a part's (the pinned rows, Frame pacing and the
   texture pack rows): its name, value, sentence, note (NULL for none) and scope (NULL for
   none). */
static void settings_enhanced_control_detail(SettingsEnhancedDetail *detail, const char *name,
                                             const char *value, const char *sentence,
                                             const char *note, const char *scope) {
    memset(detail, 0, sizeof(*detail));
    detail->focused = true;
    detail->name = name;
    detail->value = value;
    detail->sentence = sentence;
    detail->note = note;
    detail->scope = scope;
}

/* The active tab's list as settings_ace fills it: how many rows it has, the last of them (Up
   from Back lands there) and the focused one's place (-1: none). */
typedef struct {
    int listed;
    int focused_place;
    NkUiId last_row;
} SettingsEnhancedList;

/* The divider above the list's next row; its first row has none. */
static void settings_enhanced_list_divider(NkUi *ui, const SettingsEnhancedList *list) {
    if (list->listed > 0) {
        nk_ui_divider(ui, SET_ID_ENHANCED_DIVIDER + (uint32_t)list->listed, true);
    }
}

/* Counts the row `id` just added to the list, and its place when it has focus. */
static void settings_enhanced_list_added(SettingsEnhancedList *list, NkUiId id, bool focused) {
    if (focused) list->focused_place = list->listed;
    list->last_row = id;
    ++list->listed;
}

/* The row of which list Settings > Enhanced last kept its padding for, and for how many
   frames more: the frame focus enters a row and the frames after it in which the focus graph
   brings it into view again (NK_UI_FOCUS_REVEAL_FRAMES in nk_ui_focus.c). The page is drawn
   from one thread; a frame with no row focused clears it, so a new NkUi starts afresh. */
#define ENHANCED_PAD_FRAMES 3
static struct {
    const NkUi *ui;
    NkUiId list;
    NkUiId row;
    int frames;
} s_enhanced_pad;

/* How tall `text` is wrapped in `width`, for the room the page keeps for its list:
   nk_ui_text_clamp wraps as the layout does, so the first line count at which it gives the
   whole text back is the text's. The whole text is what a clamp to the most lines returns: an
   ellipsis the text has of its own (a game's title can) is not a cut. */
static float settings_enhanced_text_height(NkUi *ui, const char *text, NkUiTypeRole role,
                                           float width) {
    enum { MOST_LINES = 12 };
    NkUiTextStyle style = nk_ui_type(role, 0u);
    const char *whole;
    int lines = 1;
    if (text == NULL || text[0] == '\0') return 0.0f;
    whole = nk_ui_text_clamp(ui, text, &style, width, MOST_LINES);
    while (lines < MOST_LINES &&
           strcmp(nk_ui_text_clamp(ui, text, &style, width, lines), whole) != 0) {
        ++lines;
    }
    return (float)lines * nk_ui_line_height(ui, &style);
}

/* The rows a list at rest shows whole, and whether row `place` is the one just above or just
   below them. The list's padding, there for the focus ring, shows a few pixels of that row: the
   edge of its value boxes, which reads as a drawing fault. So while the list rests on a row
   boundary that row is drawn blank, unless it has focus (it is about to scroll in), itself or on
   a value of its own, which a press focuses before it hands the focus to the row. A list the
   pointer has scrolled between two rows draws every row. */
typedef struct {
    bool at_rest;
    int first;      /* the first whole row */
    int count;      /* how many whole rows */
} SettingsEnhancedWindow;

static SettingsEnhancedWindow settings_enhanced_window(NkUi *ui, NkUiId list, float pitch,
                                                       int count) {
    SettingsEnhancedWindow window = {true, 0, count};
    NkUiScrollState state;
    if (nk_ui_scroll_state(ui, list, &state) && state.max_offset > 0.5f) {
        float rows = state.offset / pitch;
        window.first = (int)floorf(rows + 0.5f);
        window.at_rest = fabsf(rows - (float)window.first) * pitch < 0.75f;
    }
    return window;
}

/* Whether row `id` has focus, or an arrow of its "< value >" or a value box of its `part` has
   (-1: a row that is no part, which has no value boxes). */
static bool settings_enhanced_row_holds_focus(NkUi *ui, NkUiId id, int part) {
    if (nk_ui_button_focused(ui, id) || nk_ui_button_focused(ui, nk_ui_child_id(id, 5u)) ||
        nk_ui_button_focused(ui, nk_ui_child_id(id, 6u))) {
        return true;
    }
    for (int choice = 0; part >= 0 && choice < PLAYER_ENHANCED_PART_MAX_CHOICES; ++choice) {
        if (nk_ui_button_focused(ui, SET_ID_ENHANCED_CHOICES(part, choice))) return true;
    }
    return false;
}

static bool settings_enhanced_row_blank(NkUi *ui, const SettingsEnhancedWindow *window,
                                        int place, NkUiId id, int part) {
    return window->at_rest &&
           (place == window->first - 1 || place == window->first + window->count) &&
           !settings_enhanced_row_holds_focus(ui, id, part);
}

const char *player_ui_enhanced_group_label(PlayerUiEnhancedGroup group) {
    switch (group) {
    case PLAYER_UI_ENHANCED_GROUP_PICTURE: return NK_UI_STR(SETTINGS_PICTURE);
    case PLAYER_UI_ENHANCED_GROUP_MOTION: return NK_UI_STR(SETTINGS_MOTION);
    case PLAYER_UI_ENHANCED_GROUP_SOUND: return NK_UI_STR(SETTINGS_SOUND);
    case PLAYER_UI_ENHANCED_GROUP_CONTROLS: return NK_UI_STR(SETTINGS_CONTROLS);
    case PLAYER_UI_ENHANCED_GROUP_ON_SCREEN: return NK_UI_STR(SETTINGS_ON_SCREEN);
    case PLAYER_UI_ENHANCED_GROUP_ADVANCED: return NK_UI_STR(SETTINGS_ADVANCED);
    default: return "";
    }
}

/* The words the Graphics preset and Frame pacing boxes are sized for, so stepping never
   resizes them: each preset's name (PlayerGraphicsPresetRow.value, "Custom" for none) and
   the longer Frame pacing word. The rows themselves show the model's words (model->preset,
   model->pacing). */
static const char *const k_enhanced_preset_widths[] = {
    [PLAYER_PRESET_CUSTOM] = NK_UI_STR(SETTINGS_PRESET_CUSTOM),
    [PLAYER_PRESET_LOW] = NK_UI_STR(SETTINGS_PRESET_LOW),
    [PLAYER_PRESET_MEDIUM] = NK_UI_STR(SETTINGS_PRESET_MEDIUM),
    [PLAYER_PRESET_HIGH] = NK_UI_STR(SETTINGS_PRESET_HIGH),
    [PLAYER_PRESET_ULTRA] = NK_UI_STR(SETTINGS_PRESET_ULTRA),
    [PLAYER_PRESET_HANDHELD] = NK_UI_STR(SETTINGS_PRESET_HANDHELD)
};
/* A preset added after Handheld fails to compile here until it has its word above. */
typedef char settings_enhanced_preset_widths_name_every_preset[
    sizeof(k_enhanced_preset_widths) / sizeof(k_enhanced_preset_widths[0]) == PLAYER_PRESET_COUNT
        ? 1 : -1];

static void settings_ace(NkUi *ui, const PlayerUiSettingsModel *model, float inner, float height,
                         PlayerUiAction *result) {
    static const NkUiId tab_ids[PLAYER_UI_ENHANCED_GROUP_COUNT] = {
        SET_ID(0x000500u), SET_ID(0x000504u), SET_ID(0x000508u), SET_ID(0x00050Cu),
        SET_ID(0x000510u), SET_ID(0x000514u)
    };
    const char *const mode = safe_text(model->enhanced_mode, NK_UI_STR(ADAPTER_MODE_AUTHENTIC));
    const char *const preset = safe_text(model->preset, NK_UI_STR(SETTINGS_PRESET_CUSTOM));
    const char *const pacing = safe_text(model->pacing, NK_UI_STR(SETTINGS_PACING_PSP_TIMING));
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool title = model->enhanced_title != NULL;
    const bool has_notice = model->notice != NULL && model->notice[0] != '\0';
    /* A switch sits in a row as the value boxes did, so every row keeps one height. */
    const float pinned_height = settings_enhanced_row_height(ui);
    const float row_height = pinned_height;
    const float page_gap = ENHANCED_PAGE_GAP;
    const float pitch = row_height + 1.0f;
    float detail_width;
    float left_width;
    float row_width;
    NkUiSection active_tabs[PLAYER_UI_ENHANCED_GROUP_COUNT];
    SettingsEnhancedDetail detail;
    SettingsEnhancedDetail first_detail;
    SettingsEnhancedWindow window;
    const char *lead;
    char lead_text[256];
    int active_group = model->enhanced_tab;
    int tab_rows[PLAYER_UI_ENHANCED_GROUP_COUNT] = {0};
    int most_rows = 0;
    int visible_rows;
    float box_width;
    float page_room;
    bool have_detail = false;
    bool have_first = false;
    NkUiId active_tab_id;
    NkUiId list_id;
    NkUiId first_row = 0u;
    SettingsEnhancedList placed = {0, -1, 0u};
    NkUiLayout page;
    if (active_group < 0 || active_group >= PLAYER_UI_ENHANCED_GROUP_COUNT) {
        active_group = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    }
    /* The panel has a third of the width, and less where the six tabs need more than the rest
       (a larger text size): the strip is never cut. Rows whose values no longer fit beside the
       name show "< value >" instead. */
    detail_width = floorf(inner * 0.34f);
    {
        NkUiTextStyle tab = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
        float strip = 2.0f * ENHANCED_BOX_PAD + ENHANCED_LIST_PAD + NK_UI_SPACE_2;
        tab.letter_spacing = 1.2f; /* as nk_ui_section_tabs draws its labels */
        for (int i = 0; i < PLAYER_UI_ENHANCED_GROUP_COUNT; ++i) {
            const char *label = player_ui_enhanced_group_label((PlayerUiEnhancedGroup)i);
            strip += ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, label), &tab)) +
                     2.0f * (nk_ui_bar_status(ui)->compact ? NK_UI_SPACE_1 : NK_UI_SPACE_3) +
                     (i > 0 ? NK_UI_SPACE_1 : 0.0f);
        }
        if (inner - detail_width - NK_UI_SPACE_4 < strip) {
            detail_width = floorf(inner - NK_UI_SPACE_4 - strip);
        }
        if (!nk_ui_bar_status(ui)->compact && detail_width < floorf(inner * 0.24f))
            detail_width = floorf(inner * 0.24f);
    }
    left_width = inner - detail_width - NK_UI_SPACE_4;
    row_width = left_width - 2.0f * ENHANCED_BOX_PAD - 2.0f * ENHANCED_LIST_PAD -
                ENHANCED_SCROLLBAR_ROOM;
    active_tab_id = tab_ids[active_group];
    list_id = SET_ID_ENHANCED_LIST + (uint32_t)active_group;
    memset(&detail, 0, sizeof(detail));
    memset(&first_detail, 0, sizeof(first_detail));
    if (title) {
        (void)snprintf(lead_text, sizeof(lead_text),
                       NK_UI_STR(SETTINGS_ENHANCED_TITLE_LEAD_FORMAT),
                       model->enhanced_title);
        lead = nk_ui_frame_text(ui, lead_text);
    } else {
        lead = NK_UI_STR(SETTINGS_ENHANCED_LIBRARY_LEAD);
    }
    /* -1: the mode is none of the list's, a saved Ace whose package has gone. It sits where
       Ace would, after the last mode: Right goes round to the first, Left to the last, as the
       select button steps it (player_app_cycle_title_play_mode). */
    const int mode_index = model->enhanced_mode_index;
    for (int i = 0; i < model->enhanced_row_count && i < PLAYER_UI_ENHANCED_ROWS; ++i) {
        if (!settings_enhanced_row_visible(model, i)) continue;
        int group = (int)model->enhanced_rows[i].group;
        if (group >= 0 && group < PLAYER_UI_ENHANCED_GROUP_COUNT) ++tab_rows[group];
        if (group == active_group && first_row == 0u) {
            first_row = PLAYER_UI_ID_ENHANCED_PART(model->enhanced_rows[i].part);
        }
    }
    /* The row a Down move from the tab strip lands on: the list's first, as its parts come
       before Frame pacing and the texture pack rows. */
    if (first_row == 0u && active_group == PLAYER_UI_ENHANCED_GROUP_MOTION) {
        first_row = PLAYER_UI_ID_SETTINGS_PACING;
    }
    if (first_row == 0u && active_group == PLAYER_UI_ENHANCED_GROUP_PICTURE &&
        model->texpack_row) {
        first_row = settings_texpack_choosable(model) ? PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE
                                                     : PLAYER_UI_ID_SETTINGS_TEXPACK_ZIP;
    }
    ++tab_rows[PLAYER_UI_ENHANCED_GROUP_MOTION];
    if (model->render_scale_value != NULL) ++tab_rows[PLAYER_UI_ENHANCED_GROUP_PICTURE];
    if (model->texpack_row) {
        if (model->enhanced_on) ++tab_rows[PLAYER_UI_ENHANCED_GROUP_PICTURE];
        tab_rows[PLAYER_UI_ENHANCED_GROUP_PICTURE] +=
            (settings_texpack_choosable(model) ? 1 : 0) + 1 + (model->texpack_chosen ? 1 : 0);
    }
    for (int i = 0; i < PLAYER_UI_ENHANCED_GROUP_COUNT; ++i) {
        if (tab_rows[i] > most_rows) most_rows = tab_rows[i];
    }
    /* One width for the three "< value >" boxes that are always that: the widest value. */
    box_width = settings_enhanced_stepper_width(
        ui, k_enhanced_preset_widths,
        (int)(sizeof(k_enhanced_preset_widths) / sizeof(k_enhanced_preset_widths[0])),
        NK_UI_STR(SETTINGS_PACING_NO_EXTRA_CAP));
    {
        float modes = settings_enhanced_stepper_width(ui, model->enhanced_modes,
                                                      model->enhanced_mode_count, NULL);
        if (modes > box_width) box_width = modes;
        if (box_width < 220.0f) box_width = 220.0f;
        if (box_width > row_width * 0.6f) box_width = row_width * 0.6f;
    }
    /* The page fits the room between the bars: its list shows as many whole rows as the rest
       of the page leaves there, the same number on every tab so that changing tabs moves
       nothing, and never more than the longest tab has. A longer tab scrolls inside the list,
       so the panel and Back stay on screen. Where fewer than two rows would be left (a
       larger text size in a small window) the list keeps two and the card scrolls as a whole
       instead. The room is the card's tallest (scr_flow_begin: the window less the two bars
       and the body's padding) less the card's own padding. */
    page_room = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT - 2.0f * NK_UI_SPACE_4 -
                ENHANCED_CARD_PAD;
    {
        NkUiTextStyle eyebrow = nk_ui_type(NK_UI_TYPE_EYEBROW, 0u);
        NkUiTextStyle heading = nk_ui_type(NK_UI_TYPE_TITLE, 0u);
        NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
        /* Everything on the page but the list's rows: the heading, the box around the pinned
           rows, the tabs and the list's own padding, the notice, and Back. */
        float fixed = nk_ui_line_height(ui, &eyebrow) + nk_ui_line_height(ui, &heading) +
                      settings_enhanced_text_height(ui, lead, NK_UI_TYPE_BODY_S, inner) +
                      (has_notice ? settings_enhanced_text_height(ui, model->notice,
                                                                  NK_UI_TYPE_CAPTION, inner) +
                                    page_gap : 0.0f) +
                      4.0f * page_gap + ENHANCED_BOX_TOP + ENHANCED_BOX_PAD +
                      2.0f * pinned_height + ENHANCED_TABS_HEIGHT + 1.0f + 4.0f * ENHANCED_BOX_GAP +
                      2.0f * ENHANCED_LIST_PAD +
                      nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT, &label);
        /* The last row has no divider under it. */
        visible_rows = (int)floorf((page_room - fixed + 1.0f) / pitch);
        if (visible_rows > most_rows) visible_rows = most_rows;
        if (visible_rows < 2) visible_rows = most_rows < 2 ? most_rows : 2;
    }
    page = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), page_gap);
    if (!nk_ui_begin_container(ui, SET_ID_ENHANCED_PAGE, &page, NULL)) return;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, title ? NK_UI_STR(SETTINGS_GAME) : NK_UI_STR(SETTINGS_SECTION),
        theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ENHANCED), NK_UI_TYPE_TITLE, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_LEAD, lead, NK_UI_TYPE_BODY_S, theme->muted);
    {
        NkUiLayout main = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                      NK_UI_SPACE_4);
        NkUiLayout left = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(left_width),
                                      sizing_grow(), ENHANCED_BOX_GAP);
        NkUiLayout pinned = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                        ENHANCED_BOX_GAP);
        NkUiStyle box = scr_flow_box_style(theme, theme->surface);
        left.padding_left = left.padding_right = ENHANCED_BOX_PAD;
        left.padding_top = ENHANCED_BOX_TOP;
        left.padding_bottom = ENHANCED_BOX_PAD;
        pinned.padding_left = ENHANCED_LIST_PAD;
        pinned.padding_right = ENHANCED_LIST_PAD + ENHANCED_SCROLLBAR_ROOM;
        if (!nk_ui_begin_container(ui, SET_ID_ENHANCED_MAIN, &main, NULL)) {
            nk_ui_end_container(ui);
            return;
        }
        if (nk_ui_begin_container(ui, SET_ID_ENHANCED_LEFT, &left, &box)) {
            if (nk_ui_begin_container(ui, SET_ID_ENHANCED_PINNED, &pinned, NULL)) {
                int step = 0;
                bool activated = false;
                if (settings_enhanced_step_row(ui, PLAYER_UI_ID_SETTINGS_PRESET,
                                               NK_UI_STR(SETTINGS_GRAPHICS_PRESET), preset, row_width, box_width,
                                               0u, 0u, false, pinned_height, &step, &activated)) {
                    settings_enhanced_control_detail(
                        &detail, NK_UI_STR(SETTINGS_GRAPHICS_PRESET), preset,
                        NK_UI_STR(SETTINGS_ENHANCED_PRESET_EXPLANATION),
                        model->preset_notice, NULL);
                    have_detail = true;
                }
                if (step != 0 || activated) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_PRESET);
                    result->choice_index = step < 0 ? -1 : 1;
                }
                /* Up and Down between the play mode and the list go by the active tab, which
                   may sit far to one side of these full-width rows. */
                if (settings_enhanced_step_row(ui, PLAYER_UI_ID_SETTINGS_ACE_MODE, NK_UI_STR(SETTINGS_PLAY_MODE),
                                               mode,
                                               row_width, box_width, 0u, active_tab_id, false, pinned_height,
                                               &step, &activated)) {
                    settings_enhanced_control_detail(
                        &detail, NK_UI_STR(SETTINGS_PLAY_MODE), mode,
                        model->enhanced_mode_sentence, NULL, NULL);
                    have_detail = true;
                }
                if (step != 0 && model->enhanced_mode_count > 0) {
                    *result = settings_op(PLAYER_UI_SETTINGS_SET_PLAY_MODE);
                    result->choice_index =
                        mode_index < 0 ? (step > 0 ? 0 : model->enhanced_mode_count - 1)
                                       : (mode_index + step + model->enhanced_mode_count) %
                                             model->enhanced_mode_count;
                } else if (activated) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE);
                }
                nk_ui_end_container(ui);
            }
            for (int i = 0; i < PLAYER_UI_ENHANCED_GROUP_COUNT; ++i) {
                active_tabs[i].label = player_ui_enhanced_group_label((PlayerUiEnhancedGroup)i);
                active_tabs[i].active = i == active_group;
                active_tabs[i].id = tab_ids[i];
                /* Down from the strip enters the list at its top. By position alone a short
                   list loses to Back: a tab sits over Back, far from the middle of a
                   full-width row (two rows at Larger text; review of #2644, N1). A named
                   neighbour is taken whether or not the list has it scrolled out of view. */
                active_tabs[i].down = first_row;
            }
            {
                /* The strip starts where the rows do. */
                NkUiLayout strip = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                               0.0f);
                int chosen = -1;
                strip.padding_left = ENHANCED_LIST_PAD;
                if (nk_ui_begin_container(ui, SET_ID_ENHANCED_TABS + 2u, &strip, NULL)) {
                    chosen = nk_ui_section_tabs(ui, SET_ID_ENHANCED_TABS, active_tabs,
                                                PLAYER_UI_ENHANCED_GROUP_COUNT,
                                                ENHANCED_TABS_HEIGHT);
                    nk_ui_end_container(ui);
                }
                nk_ui_divider(ui, SET_ID_ENHANCED_TABS + 1u, true);
                if (chosen >= 0 && chosen < PLAYER_UI_ENHANCED_GROUP_COUNT) {
                    if (model->enhanced_tab_chosen != NULL) *model->enhanced_tab_chosen = chosen;
                    nk_ui_focus(ui, active_tabs[chosen].id);
                }
            }
            {
                NkUiLayout list_row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                                  0.0f);
                NkUiLayout list = layout_make(
                    NK_UI_LAYOUT_COLUMN, sizing_grow(),
                    sizing_fixed(2.0f * ENHANCED_LIST_PAD + (float)visible_rows * pitch - 1.0f),
                    0.0f);
                list.padding_left = list.padding_right = ENHANCED_LIST_PAD;
                list.padding_top = ENHANCED_LIST_PAD;
                list.padding_bottom = ENHANCED_LIST_PAD;
                list.scroll = true;
                window = settings_enhanced_window(ui, list_id, pitch, visible_rows);
                if (nk_ui_begin_container(ui, SET_ID_ENHANCED_LIST_ROW, &list_row, NULL)) {
                    if (nk_ui_begin_container(ui, list_id, &list, NULL)) {
                        for (int i = 0; i < model->enhanced_row_count &&
                                        i < PLAYER_UI_ENHANCED_ROWS; ++i) {
                            const PlayerUiEnhancedRow *row = &model->enhanced_rows[i];
                            const NkUiId id = PLAYER_UI_ID_ENHANCED_PART(row->part);
                            bool focused;
                            if (!settings_enhanced_row_visible(model, i)) continue;
                            if ((int)row->group != active_group) continue;
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_part_row(
                                ui, model, row, row_width, row_height,
                                placed.listed == 0 ? active_tab_id : 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id,
                                                            (int)row->part),
                                result);
                            if (focused) {
                                settings_enhanced_row_detail(&detail, row, title, true);
                                have_detail = true;
                            }
                            if (!have_first) {
                                settings_enhanced_row_detail(&first_detail, row, title, false);
                                have_first = true;
                            }
                            settings_enhanced_list_added(&placed, id, focused);
                        }
                        if (active_group == PLAYER_UI_ENHANCED_GROUP_MOTION) {
                            const NkUiId id = PLAYER_UI_ID_SETTINGS_PACING;
                            int step = 0;
                            bool activated = false;
                            bool focused;
                            /* The library's frame pacing (fps_cap): one value for every game. */
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_step_row(
                                ui, id, NK_UI_STR(SETTINGS_FRAME_PACING), pacing, row_width, box_width,
                                placed.listed == 0 ? active_tab_id : 0u, 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                row_height, &step, &activated);
                            if (focused) {
                                /* fps_cap is the library's: a game's page says so. */
                                settings_enhanced_control_detail(&detail, NK_UI_STR(SETTINGS_FRAME_PACING), pacing,
                                                                 model->pacing_sentence, NULL,
                                                                 title ? NK_UI_STR(SETTINGS_ALL_GAMES) : NULL);
                                have_detail = true;
                            }
                            if (step != 0 || activated) {
                                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_PACING);
                            }
                            settings_enhanced_list_added(&placed, id, focused);
                        }
                        if (active_group == PLAYER_UI_ENHANCED_GROUP_PICTURE &&
                            model->render_scale_value != NULL) {
                            const NkUiId id = PLAYER_UI_ID_SETTINGS_TITLE_RENDER_SCALE;
                            int step = 0;
                            bool activated = false;
                            bool focused;
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_step_row(
                                ui, id, NK_UI_STR(SETTINGS_TITLE_RENDER_SCALE), model->render_scale_value,
                                row_width, box_width, placed.listed == 0 ? active_tab_id : 0u, 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                row_height, &step, &activated);
                            if (focused) {
                                settings_enhanced_control_detail(
                                    &detail, NK_UI_STR(SETTINGS_TITLE_RENDER_SCALE), model->render_scale_value,
                                    NK_UI_STR(SETTINGS_TITLE_RENDER_SCALE_EXPLANATION),
                                    model->render_scale_note,
                                    NK_UI_STR(SETTINGS_THIS_GAME));
                                have_detail = true;
                            }
                            if (step != 0 || activated) {
                                *result = settings_op(PLAYER_UI_SETTINGS_STEP_RENDER_SCALE);
                                result->choice_index = step < 0 ? -1 : 1;
                            }
                            settings_enhanced_list_added(&placed, id, focused);
                        }
                        if (active_group == PLAYER_UI_ENHANCED_GROUP_PICTURE &&
                            model->texpack_row) {
                            const char *pack = safe_text(model->texpack_value, NK_UI_STR(SETTINGS_NONE));
                            const bool choose = settings_texpack_choosable(model);
                            NkUiId id = PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE;
                            bool focused;
                            if (choose) {
                                settings_enhanced_list_divider(ui, &placed);
                                focused = settings_enhanced_action_row(
                                    ui, id, NK_UI_STR(SETTINGS_TEXTURE_PACK_FOLDER),
                                    model->texpack_value, NK_UI_STR(SETTINGS_CHOOSE),
                                    row_width, row_height, placed.listed == 0 ? active_tab_id : 0u,
                                    settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                    result, PLAYER_UI_SETTINGS_CHOOSE_TEXPACK);
                                if (focused) {
                                    settings_enhanced_control_detail(
                                        &detail, NK_UI_STR(SETTINGS_TEXTURE_PACK_FOLDER), pack,
                                        model->texpack_sentence, NULL, NK_UI_STR(SETTINGS_THIS_GAME));
                                    have_detail = true;
                                }
                                settings_enhanced_list_added(&placed, id, focused);
                            }
                            id = PLAYER_UI_ID_SETTINGS_TEXPACK_ZIP;
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_action_row(
                                ui, id, NK_UI_STR(SETTINGS_TEXTURE_PACK_ZIP),
                                model->texpack_zip_value,
                                model->texpack_zip_busy ? NK_UI_STR(REMOVE_CANCEL)
                                                        : NK_UI_STR(SETTINGS_CHOOSE),
                                row_width, row_height, 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                result, model->texpack_zip_busy
                                            ? PLAYER_UI_SETTINGS_CANCEL_TEXPACK_ZIP
                                            : PLAYER_UI_SETTINGS_ADD_TEXPACK_ZIP);
                            if (focused) {
                                settings_enhanced_control_detail(
                                    &detail, NK_UI_STR(SETTINGS_TEXTURE_PACK_ZIP),
                                    model->texpack_zip_value, model->texpack_zip_sentence, NULL,
                                    model->texpack_zip_busy ? NULL : NK_UI_STR(SETTINGS_THIS_GAME));
                                detail.experimental = true;
                                have_detail = true;
                            }
                            settings_enhanced_list_added(&placed, id, focused);
                            if (model->texpack_chosen) {
                                id = PLAYER_UI_ID_SETTINGS_TEXPACK_REMOVE;
                                settings_enhanced_list_divider(ui, &placed);
                                focused = settings_enhanced_action_row(
                                    ui, id, NK_UI_STR(SETTINGS_REMOVE_TEXTURE_PACK),
                                    choose ? NULL : model->texpack_value, NK_UI_STR(SETTINGS_REMOVE),
                                    row_width, row_height, placed.listed == 0 ? active_tab_id : 0u,
                                    settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                    result, PLAYER_UI_SETTINGS_REMOVE_TEXPACK);
                                nk_ui_focus_changes(ui, id);
                                if (focused) {
                                    settings_enhanced_control_detail(
                                        &detail, NK_UI_STR(SETTINGS_REMOVE_TEXTURE_PACK),
                                        model->texpack_from_zip ? model->texpack_zip_value : pack,
                                        model->texpack_from_zip
                                            ? NK_UI_STR(SETTINGS_TEXTURE_PACK_ZIP_REMOVAL_EXPLANATION)
                                            : NK_UI_STR(SETTINGS_TEXTURE_PACK_REMOVAL_EXPLANATION),
                                        NULL, NK_UI_STR(SETTINGS_THIS_GAME));
                                    have_detail = true;
                                }
                                settings_enhanced_list_added(&placed, id, focused);
                            }
                            if (model->enhanced_on) {
                                id = PLAYER_UI_ID_SETTINGS_MUSIC_PACK;
                                const char *value = model->music_pack ? NK_UI_STR(SETTINGS_ON) : NK_UI_STR(SETTINGS_OFF);
                                settings_enhanced_list_divider(ui, &placed);
                                focused = settings_enhanced_action_row(
                                    ui, id, NK_UI_STR(SETTINGS_MUSIC_PACK), value,
                                    model->music_pack ? NK_UI_STR(SETTINGS_TURN_OFF) : NK_UI_STR(SETTINGS_TURN_ON),
                                    row_width, row_height, 0u,
                                    settings_enhanced_row_blank(ui, &window, placed.listed, id, -1),
                                    result, PLAYER_UI_SETTINGS_TOGGLE_MUSIC_PACK);
                                if (focused) {
                                    settings_enhanced_control_detail(
                                        &detail, NK_UI_STR(SETTINGS_MUSIC_PACK), value,
                                        NK_UI_STR(SETTINGS_MUSIC_PACK_HELP), NULL, NK_UI_STR(SETTINGS_THIS_GAME));
                                    have_detail = true;
                                }
                                settings_enhanced_list_added(&placed, id, focused);
                            }
                        }
                        /* A short tab keeps the list's height. */
                        if (placed.listed < visible_rows) {
                            nk_ui_spacer(
                                ui, nk_ui_child_id(list_id, 1u), sizing_fixed(1.0f),
                                sizing_fixed((float)(visible_rows - placed.listed) * pitch));
                        }
                        nk_ui_end_container(ui);
                    }
                    settings_enhanced_scrollbar(ui, SET_ID_ENHANCED_SCROLLBAR, list_id);
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
        /* The focused row scrolls into view flush with the list's edge, which would cut its
           focus ring there: keep the list's own padding between them. Only in the frames
           just after focus enters the row, as the focus graph brings it into view: after
           that the list stays where the wheel or a drag puts it, focused row or not. A row
           a press gave the focus waits for the release (nk_ui_pointer_held). */
        if (placed.focused_place < 0) {
            s_enhanced_pad.row = 0u;
        } else {
            NkUiScrollState state;
            const NkUiId row = nk_ui_focused(ui);
            memset(&state, 0, sizeof(state));
            if (s_enhanced_pad.ui != ui || s_enhanced_pad.list != list_id ||
                s_enhanced_pad.row != row) {
                s_enhanced_pad.ui = ui;
                s_enhanced_pad.list = list_id;
                s_enhanced_pad.row = row;
                s_enhanced_pad.frames = ENHANCED_PAD_FRAMES;
            }
            if (nk_ui_pointer_held(ui) && nk_ui_scrolled_by_player(ui, list_id)) {
                s_enhanced_pad.frames = 0;
            }
            /* A frame before the list's first layout knows no offset and does not count. */
            if (s_enhanced_pad.frames > 0 && !nk_ui_pointer_held(ui) &&
                nk_ui_scroll_state(ui, list_id, &state)) {
                --s_enhanced_pad.frames;
            } else {
                state.max_offset = 0.0f;
            }
            if (state.max_offset > 0.5f) {
                float top = ENHANCED_LIST_PAD + (float)placed.focused_place * pitch;
                float want = state.offset;
                if (top - want < ENHANCED_LIST_PAD) want = top - ENHANCED_LIST_PAD;
                if (top + row_height - want > state.viewport - ENHANCED_LIST_PAD) {
                    want = top + row_height + ENHANCED_LIST_PAD - state.viewport;
                }
                if (want > state.max_offset) want = state.max_offset;
                if (want < 0.0f) want = 0.0f;
                if (fabsf(want - state.offset) > 0.5f) nk_ui_scroll_to(ui, list_id, want);
            }
        }
        /* With a tab or Back focused the panel shows the tab's first option. */
        settings_enhanced_details(ui, have_detail ? &detail : &first_detail, detail_width);
        nk_ui_end_container(ui);
    }
    if (has_notice) {
        nk_ui_text_role(ui, SET_ID_TEXT + 0x710u, model->notice, NK_UI_TYPE_CAPTION,
                        theme->warning);
    }
    {
        NkUiLayout actions = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &actions, NULL)) {
            /* Up from Back enters the list at its end, whatever tab sits above the button. */
            if (nk_ui_button_between(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                     NK_UI_BUTTON_PRIMARY, placed.last_row, 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* The Online play server picker (#1139): one row per server, the whole row its control: the
   server's name and host on the left, where it comes from and Current on the one in use as
   chips at the right edge. The list scrolls inside the card, beside a thin bar that shows where
   it is, so the heading, the intro and Back stay put. */
#define ONLINE_PLAY_ROW_HEIGHT NK_UI_CONTROL_HEIGHT /* a row's least height: ACCESSIBILITY.md's target */
#define ONLINE_PLAY_CHIP_GAP 6.0f
/* PPSSPP's list's heading: the launcher's gap between blocks above it, the heading-to-text
   gap under it (docs/PLAYER_UI_DESIGN.md spacing scale). */
#define ONLINE_PLAY_SECTION_GAP NK_UI_SPACE_4
#define ONLINE_PLAY_HEADING_GAP NK_UI_SPACE_2
#define ONLINE_PLAY_CHECK NK_UI_STR(SETTINGS_CHECK_MARK)
#define SET_ID_ONLINE_PLAY_LIST_ROW (SET_ID_TEXT + 0x7E0u)
#define SET_ID_ONLINE_PLAY_LIST (SET_ID_TEXT + 0x7E1u)
#define SET_ID_ONLINE_PLAY_TRACK (SET_ID_TEXT + 0x7E2u)
#define SET_ID_ONLINE_PLAY_BOX (SET_ID_TEXT + 0x7E3u)
#define SET_ID_ONLINE_PLAY_HEADING (SET_ID_TEXT + 0x7E4u) /* + 2: PPSSPP's list's heading */
#define SET_ID_ONLINE_PLAY_OWN_DIVIDER (SET_ID_TEXT + 0x7F7u)
#define SET_ID_ONLINE_PLAY_OWN_LINE (SET_ID_TEXT + 0x7E8u)
#define SET_ID_ONLINE_PLAY_OFF_LINE (SET_ID_TEXT + 0x7E9u)
/* How a run of rows lays out: the host beside the name where every row of the run has room
   for both and its chips, else under the name; and where the chips would leave the words less
   than half the row, the chips under the words. */
typedef struct {
    bool beside;
    bool chips_under;
} OnlinePlayRowLayout;

static float settings_online_play_row_height(const NkUi *ui) {
    NkUiTextStyle name = nk_ui_type(NK_UI_TYPE_BODY, 0u);
    return nk_ui_line_box(ui, ONLINE_PLAY_ROW_HEIGHT, &name);
}

/* How wide a row's chips are: `chip`'s (none on the picker today) and Current's. */
static float settings_online_play_chips_width(NkUi *ui, const char *chip, bool current) {
    NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
    float width = 0.0f;
    if (chip != NULL && chip[0] != '\0') {
        width += ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, chip), &label)) + 2.0f * 10.0f;
    }
    if (current) {
        if (width > 0.0f) width += ONLINE_PLAY_CHIP_GAP;
        width += ceilf(nk_ui_text_width(ui, ONLINE_PLAY_CHECK, &label)) + 6.0f +
                 ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, NK_UI_STR(SETTINGS_CURRENT)), &label)) + 2.0f * 10.0f;
    }
    return width;
}

/* A row's mono line: the host, and for a list entry where it is. */
static const char *settings_online_play_host_line(NkUi *ui, const PlayerUiOnlineServer *row) {
    char line[NK_ADHOC_SERVER_MAX_LEN + 160u];
    const char *host = safe_text(row->host, "");
    const char *where = safe_text(row->line, "");
    if (!row->listed || where[0] == '\0') return host;
    (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_SERVER_HOST_LOCATION_FORMAT), host, where);
    return nk_ui_frame_text(ui, line);
}

/* Whether one row has room for its name, its host and its chips side by side. */
static bool settings_online_play_fits_beside(NkUi *ui, const char *name, const char *host,
                                             const char *chip, bool current, float width) {
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, 0u);
    NkUiTextStyle host_style = nk_ui_type(NK_UI_TYPE_DATA, 0u);
    float need = 2.0f * NK_UI_SPACE_3 + ceilf(nk_ui_text_width(ui, name, &name_style)) +
                 NK_UI_SPACE_3 + ceilf(nk_ui_text_width(ui, host, &host_style)) +
                 NK_UI_SPACE_3 + settings_online_play_chips_width(ui, chip, current);
    return need <= width;
}

static OnlinePlayRowLayout settings_online_play_layout(NkUi *ui, bool beside, const char *chip,
                                                       float width) {
    OnlinePlayRowLayout layout = {beside, false};
    float words = width - 2.0f * NK_UI_SPACE_3 - NK_UI_SPACE_3 -
                  settings_online_play_chips_width(ui, chip, true);
    layout.chips_under = !beside && words < 0.5f * (width - 2.0f * NK_UI_SPACE_3);
    return layout;
}

/* Whether the list showed `id` only in part in the last layout, whether or not it has focus;
   *height is its height then. */
static bool settings_online_play_part_shown(NkUi *ui, NkUiId id, float *height) {
    NkUiScrollState state;
    NkUiRect view;
    NkUiRect rect;
    if (!nk_ui_scroll_state(ui, SET_ID_ONLINE_PLAY_LIST, &state) || state.max_offset <= 0.5f ||
        !nk_ui_element_rect(ui, SET_ID_ONLINE_PLAY_LIST, &view) ||
        !nk_ui_element_rect(ui, id, &rect)) {
        return false;
    }
    *height = rect.h;
    return rect.y < view.y - 0.5f || rect.y + rect.h > view.y + view.h + 0.5f;
}

/* Whether `id` is drawn blank at its height (*height), so no line is ever cut at the list's
   edge: the list showed it only in part. A row with focus is drawn: it is being brought into
   view. */
static bool settings_online_play_cut(NkUi *ui, NkUiId id, float *height) {
    return !nk_ui_button_focused(ui, id) && settings_online_play_part_shown(ui, id, height);
}

/* A click on what shows of a row the list cuts (the strip at its edge, drawn blank) focuses the
   row, which then comes into view, and opens nothing: the player has not seen what it names.
   The press already focuses it, so the test is the row's place in the last layout, not whether
   it was drawn blank; a key or a button press (no pointer over the row) is not refused. */
static bool settings_online_play_take(NkUi *ui, NkUiId id) {
    float height = 0.0f;
    const bool hidden = nk_ui_hovered(ui, id) && settings_online_play_part_shown(ui, id, &height);
    return nk_ui_take_activation(ui, id) && !hidden;
}

/* One server: the row is the button. `host` is the mono line (the format to type, muted, on
   the own server's row until one is in use); `chip` says where the server comes from; `note`,
   where not NULL, is a dim line under the name and host inside the row, so the row's focus
   ring goes round it too. Returns true when the row is activated. */
static bool settings_online_play_row(NkUi *ui, NkUiId id, const char *name, const char *host,
                                     const char *note, const char *chip, bool current,
                                     float width, OnlinePlayRowLayout layout, NkUiId up,
                                     NkUiId down) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool focused = nk_ui_button_focused(ui, id);
    const float chips = settings_online_play_chips_width(ui, chip, current);
    const float inside = width - 2.0f * NK_UI_SPACE_3;
    const float words = layout.chips_under || chips <= 0.0f ? inside
                                                             : inside - NK_UI_SPACE_3 - chips;
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    NkUiTextStyle host_style = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
    float blank_height = 0.0f;
    const bool blank = settings_online_play_cut(ui, id, &blank_height);
    const bool has_note = note != NULL && note[0] != '\0';
    /* The name, host and chips on the row's top line (or stacked), and under them, across
       the row's whole width, the note: all inside the row, so its focus ring goes round all. */
    NkUiLayout top = layout_make(layout.chips_under ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                 has_note ? sizing_grow() : sizing_fixed(width),
                                 blank ? sizing_fixed(blank_height) : sizing_fit(),
                                 layout.chips_under ? NK_UI_SPACE_1 : NK_UI_SPACE_3);
    NkUiLayout row = has_note ? layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width),
                                            blank ? sizing_fixed(blank_height) : sizing_fit(),
                                            2.0f)
                              : top;
    NkUiStyle style;
    memset(&style, 0, sizeof(style));
    if (!blank) row.height.min = settings_online_play_row_height(ui);
    row.align_y = NK_UI_ALIGN_CENTER;
    top.align_y = NK_UI_ALIGN_CENTER;
    row.padding_left = row.padding_right = NK_UI_SPACE_3;
    /* With the 1 px divider, as deep as a focus ring and its dark edge reach outside their
       row, so the ring of the row above or below never crosses this row's lines. */
    row.padding_top = row.padding_bottom = NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!blank) {
        style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed
                          : focused || nk_ui_hovered(ui, id) ? theme->surface_high : 0u;
    }
    nk_ui_register_button_between(ui, id, 0u, up, down);
    access_row(ui, id, name, host, chip);
    if (current) nk_ui_access_add(ui, id, NK_UI_STR(SETTINGS_CURRENT));
    nk_ui_access_add(ui, id, note);
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    if (!blank) {
        NkUiLayout text = layout_make(layout.beside ? NK_UI_LAYOUT_ROW : NK_UI_LAYOUT_COLUMN,
                                      layout.beside ? sizing_grow() : sizing_fixed(words),
                                      sizing_fit(), layout.beside ? NK_UI_SPACE_3 : 0.0f);
        const bool top_open =
            has_note && nk_ui_begin_container(ui, nk_ui_child_id(id, 7u), &top, NULL);
        text.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1u), &text, NULL)) {
            nk_ui_text(ui, nk_ui_child_id(id, 2u),
                       nk_ui_text_break(ui, name, &name_style, words), &name_style);
            if (host[0] != '\0') {
                nk_ui_text(ui, nk_ui_child_id(id, 3u),
                           nk_ui_text_break(ui, host, &host_style, words), &host_style);
            }
            nk_ui_end_container(ui);
        }
        if (chips > 0.0f) {
            NkUiLayout tags = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                          ONLINE_PLAY_CHIP_GAP);
            tags.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, nk_ui_child_id(id, 4u), &tags, NULL)) {
                if (chip != NULL && chip[0] != '\0') nk_ui_tag(ui, nk_ui_child_id(id, 5u), chip);
                if (current) {
                    nk_ui_status_pill(ui, nk_ui_child_id(id, 6u), ONLINE_PLAY_CHECK, NK_UI_STR(SETTINGS_CURRENT),
                                      theme->ready);
                }
                nk_ui_end_container(ui);
            }
        }
        if (top_open) {
            NkUiTextStyle note_style = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_end_container(ui);
            nk_ui_text(ui, nk_ui_child_id(id, 8u),
                       nk_ui_text_break(ui, note, &note_style, inside), &note_style);
        }
    }
    nk_ui_end_container(ui);
    return settings_online_play_take(ui, id);
}

/* The own server's Port offset button, beside its row; while the list cuts it, a blank of its
   size that keeps its place in the focus walk. */
static bool settings_online_play_port(NkUi *ui, const char *label, NkUiId up, NkUiId down) {
    const NkUiId id = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT;
    float height = 0.0f;
    NkUiRect rect;
    if (settings_online_play_cut(ui, id, &height) && nk_ui_element_rect(ui, id, &rect)) {
        NkUiLayout blank = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(rect.w),
                                       sizing_fixed(height), 0.0f);
        nk_ui_register_button_between(ui, id, 0u, up, down);
        nk_ui_access_set(ui, id, label);
        if (nk_ui_begin_container(ui, id, &blank, NULL)) nk_ui_end_container(ui);
        return settings_online_play_take(ui, id);
    }
    if (nk_ui_hovered(ui, id) && settings_online_play_part_shown(ui, id, &height)) {
        /* Focused by the press on its cut strip: drawn, coming into view, not yet opened. */
        (void)nk_ui_button_between(ui, id, label, 0u, up, down);
        return false;
    }
    return nk_ui_button_between(ui, id, label, 0u, up, down);
}

/* Where Up and Down from `id` land in the picker's walk `order` (shipped servers, the own
   server, its Port offset, the list's): its neighbours, named, because a move by position
   skips a row the list has scrolled out of view. 0 past either end: by position (Back below). */
static void settings_online_play_links(const NkUiId *order, size_t count, NkUiId id, NkUiId *up,
                                       NkUiId *down) {
    *up = 0u;
    *down = 0u;
    for (size_t k = 0u; k < count; ++k) {
        if (order[k] != id) continue;
        if (k > 0u) *up = order[k - 1u];
        if (k + 1u < count) *down = order[k + 1u];
        return;
    }
}

/* A section heading in the list, or a line of text under one; blank while the list cuts it.
   `top` and `bottom` are its padding; a line a row follows keeps 6 px under it, clear of the
   row's focus ring. */
static void settings_online_play_text(NkUi *ui, NkUiId id, const char *text, NkUiTypeRole role,
                                      uint32_t rgba, float top, float bottom) {
    float height = 0.0f;
    NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), 0.0f);
    if (settings_online_play_cut(ui, id, &height)) {
        nk_ui_spacer(ui, id, sizing_grow(), sizing_fixed(height));
        return;
    }
    line.padding_left = line.padding_right = NK_UI_SPACE_3;
    line.padding_top = top;
    line.padding_bottom = bottom;
    if (nk_ui_begin_container(ui, id, &line, NULL)) {
        nk_ui_text_role(ui, nk_ui_child_id(id, 1u),
                        role == NK_UI_TYPE_EYEBROW ? nk_ui_caps(ui, text) : text, role, rgba);
        nk_ui_end_container(ui);
    }
}

/* The picker control focus last moved to. Focus brings it to the list's edge, where the list
   would cut its focus ring; for the frames just after a move it is brought in by the list's
   padding as well, and never later, so the wheel and a drag still scroll freely. Where the
   list cannot hold two rows (a larger text size in a small window) the card scrolls instead. */
static struct {
    const NkUi *ui;
    NkUiId focused;
    int frames;
} s_online_play_row;

static void settings_online_play_reveal_row(NkUi *ui, size_t count) {
    const NkUiId focused = nk_ui_focused(ui);
    NkUiId scroller = SET_ID_ONLINE_PLAY_LIST;
    float pad = ENHANCED_LIST_PAD;
    NkUiRect view;
    NkUiRect rect;
    NkUiRect first;
    NkUiScrollState state;
    float offset;
    float top;
    if (s_online_play_row.ui != ui || s_online_play_row.focused != focused) {
        s_online_play_row.ui = ui;
        s_online_play_row.focused = focused;
        s_online_play_row.frames = 3;
    }
    if (nk_ui_pointer_held(ui)) {
        /* The row shows once the press lets go, unless that was a drag. */
        if (nk_ui_scrolled_by_player(ui, SET_ID_ONLINE_PLAY_LIST) ||
            nk_ui_scrolled_by_player(ui, FLOW_ID_CARD)) {
            s_online_play_row.frames = 0;
        }
        return;
    }
    if (s_online_play_row.frames <= 0) return;
    --s_online_play_row.frames;
    if (!(focused >= PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE &&
          focused < PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + (NkUiId)count) &&
        focused != PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER &&
        focused != PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT) {
        return;
    }
    if (!nk_ui_scroll_state(ui, scroller, &state) || state.max_offset <= 0.5f) {
        scroller = FLOW_ID_CARD;
        pad = 0.0f;
    }
    if (!nk_ui_element_rect(ui, focused, &rect) || !nk_ui_element_rect(ui, scroller, &view) ||
        !nk_ui_scroll_state(ui, scroller, &state)) {
        return;
    }
    offset = state.offset;
    if (scroller == SET_ID_ONLINE_PLAY_LIST &&
        nk_ui_element_rect(ui, PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE, &first)) {
        /* Where the row lies in the list's content, measured from the list's first row (its
           top is the list's padding): both rects come from the same layout, which may have
           been laid out at another offset than the one now asked for (the focus graph moves
           the list too), so the offset now asked for is only the starting point. */
        const float row_top = pad + (rect.y - first.y);
        const float lowest = row_top + rect.h - (view.h - pad);
        const float highest = row_top - pad;
        if (offset < lowest) offset = lowest;
        if (offset > highest) offset = highest;
    } else {
        if (rect.y + rect.h > view.y + view.h - pad) {
            offset += rect.y + rect.h - (view.y + view.h - pad);
        }
        top = rect.y - (offset - state.offset);
        if (top < view.y + pad) offset -= view.y + pad - top;
    }
    if (offset > state.max_offset) offset = state.max_offset;
    if (offset < 0.0f) offset = 0.0f;
    if (fabsf(offset - state.offset) >= 0.5f) nk_ui_scroll_to(ui, scroller, offset);
}

/* At rest, with no pointer holding it, the list's top edge lies on an item's top: an item the
   edge would cut is drawn blank (settings_online_play_cut), which would leave a gap there. Once
   the wheel, a drag or focus has moved the list, it is moved on to the nearest item boundary: up
   to show the cut item whole, unless that would push the focused control past the foot, else
   down past it. Scrolled to its end it stays there, where the last item rests whole on the foot.
   `items` are the ids of everything the list holds, in any order. */
static void settings_online_play_snap(NkUi *ui, const NkUiId *items, size_t count) {
    const NkUiId focused = nk_ui_focused(ui);
    NkUiScrollState state;
    NkUiRect view;
    NkUiRect rect;
    NkUiRect mark;
    float top;
    float offset;
    if (s_online_play_row.frames > 0 || nk_ui_scroll_in_motion(ui) || nk_ui_pointer_held(ui) ||
        !nk_ui_scroll_state(ui, SET_ID_ONLINE_PLAY_LIST, &state) || state.max_offset <= 0.5f ||
        state.offset >= state.max_offset - 0.5f ||
        !nk_ui_element_rect(ui, SET_ID_ONLINE_PLAY_LIST, &view)) {
        return; /* at the foot the last item rests on the edge: nothing is cut there */
    }
    top = view.y + ENHANCED_LIST_PAD;
    for (size_t i = 0u; i < count; ++i) {
        if (!nk_ui_element_rect(ui, items[i], &rect) || !(rect.y < top - 0.5f) ||
            !(rect.y + rect.h > top + 0.5f)) {
            continue;
        }
        offset = state.offset - (top - rect.y);
        if (nk_ui_element_rect(ui, focused, &mark) && mark.y >= view.y && mark.y < view.y + view.h &&
            mark.y + mark.h + (top - rect.y) > view.y + view.h - ENHANCED_LIST_PAD) {
            /* Never down past an item that holds the focused control (a tall own row with
               Port offset under it): focus put it in view, and there it stays. */
            if (mark.y >= rect.y - 0.5f && mark.y + mark.h <= rect.y + rect.h + 0.5f) return;
            offset = state.offset + (rect.y + rect.h - top);
        }
        if (offset > state.max_offset) offset = state.max_offset;
        if (offset < 0.0f) offset = 0.0f;
        if (fabsf(offset - state.offset) >= 0.5f) nk_ui_scroll_to(ui, SET_ID_ONLINE_PLAY_LIST, offset);
        return;
    }
}

/* The Online play page's lines above its buttons change after a press (New console ID adds a
   notice), which moves the focused button down after focus brought it into view; at a larger
   text size that is past the card's edge. When those lines change, focus is set again on the
   control that has it, which brings it into view where the new layout puts it. */
static struct {
    const NkUi *ui;
    char lines[2048]; /* the lines last drawn, each ended by a 0x1F byte */
} s_online_play_page;

static void settings_online_play_keep_focus_in_view(NkUi *ui, const char *const *lines,
                                                    size_t count) {
    char now[sizeof(s_online_play_page.lines)];
    size_t used = 0u;
    NkUiId focused;
    now[0] = '\0';
    for (size_t i = 0u; i < count && used < sizeof(now); ++i) {
        int wrote = snprintf(now + used, sizeof(now) - used, "%s\x1F", safe_text(lines[i], ""));
        if (wrote < 0) break;
        used += (size_t)wrote;
    }
    if (s_online_play_page.ui == ui && strcmp(s_online_play_page.lines, now) == 0) return;
    focused = nk_ui_focused(ui);
    if (s_online_play_page.ui == ui && focused != 0u) nk_ui_focus(ui, focused);
    s_online_play_page.ui = ui;
    memcpy(s_online_play_page.lines, now, sizeof(now));
}

/* A consent card's text is taller than the room at the smallest window or a larger text size, so
   it scrolls in its own box (`scroller`) between the card's first lines and its buttons: the
   buttons hold the focus, and focus on a control outside the box never moves it (#4756). Page Up
   and Page Down (the pad's triggers) scroll it a view less one line, so all of it can be read by
   keyboard or controller before choosing; the wheel, a drag and touch scroll it as any card does.
   A press before the box is first laid out is dropped: the card opens at its first line.
   Returns whether it scrolls, so the card can say how. */
static bool settings_card_scroll(NkUi *ui, NkUiId scroller) {
    NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    float line = nk_ui_line_height(ui, &body);
    NkUiScrollState state;
    NkUiNavDir page;
    const bool known = nk_ui_scroll_state(ui, scroller, &state);
    float offset = known ? state.offset : 0.0f;
    const float start = offset;
    while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
        float step = known && state.viewport > 2.0f * line ? state.viewport - line : line;
        offset += page == NK_UI_DIR_RIGHT ? step : -step;
    }
    if (known && offset > state.max_offset) offset = state.max_offset;
    if (offset < 0.0f) offset = 0.0f;
    if (known && fabsf(offset - start) >= 0.5f) nk_ui_scroll_to(ui, scroller, offset);
    return known && state.max_offset > 0.5f;
}

/* Local play's consent card (#4085, Experimental), on Online play's card page and built as its
   card is: it names the exact role and address each time, says what the others receive and
   what the network can see, and is the only way Local play turns on. JOIN ANOTHER DEVICE opens
   the address editor; HOST HERE names this device's next home-network address. */
static void settings_local_play_card(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                                     PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiTextStyle line_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    const bool scrolls = settings_card_scroll(ui, FLOW_ID_CARD);
    char data_line[sizeof(NK_UI_STR(SETTINGS_LOCAL_CONSENT_DATA_FORMAT)) +
                   sizeof(NK_UI_STR(SETTINGS_LOCAL_CONSENT_DATA_NO_CROSS_PLAY_FORMAT)) +
                   NK_NICKNAME_MAX_BYTES];
    if (model->cross_play) {
        snprintf(data_line, sizeof(data_line), NK_UI_STR(SETTINGS_LOCAL_CONSENT_DATA_FORMAT),
                 safe_text(model->nickname, NK_NICKNAME_DEFAULT));
    } else {
        snprintf(data_line, sizeof(data_line),
                 NK_UI_STR(SETTINGS_LOCAL_CONSENT_DATA_NO_CROSS_PLAY_FORMAT),
                 safe_text(model->nickname, NK_NICKNAME_DEFAULT));
    }
    if (!model->invite_info) {
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_LOCAL_CONSENT_EYEBROW), theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_LOCAL_PLAY), NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_LOCAL_CONSENT_LEAD), NK_UI_TYPE_BODY_S,
                        theme->paper);
    }
    if (scr_wizard_box_begin(ui, 0u)) {
        if (model->invite_info)
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7B0u,
                            nk_ui_text_break(ui, model->invite_info, &line_style, inner - 32.0f),
                            NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_text_role(ui, SET_ID_TEXT + 0x780u,
                        nk_ui_text_break(ui, safe_text(model->local_play_card_line, ""), &line_style,
                                         inner - 32.0f),
                        NK_UI_TYPE_BODY_S, model->local_play_card_ready ? theme->paper : theme->warning);
        if (!model->invite_info) {
            if (!model->hosting_room) {
                NkUiLayout pick = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x790u, &pick, NULL)) {
                    if (nk_ui_button(ui, PLAYER_UI_ID_LOCAL_PLAY_HOST_HERE, NK_UI_STR(SETTINGS_HOST_HERE),
                                     0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_LOCAL_PLAY_HOST_HERE);
                    }
                    if (nk_ui_button(ui, PLAYER_UI_ID_LOCAL_PLAY_JOIN,
                                     NK_UI_STR(SETTINGS_JOIN_ANOTHER_DEVICE), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_LOCAL_PLAY_JOIN);
                    }
                    nk_ui_end_container(ui);
                }
            }
            const NkLanDiscovery *d = model->discovery;
            nk_ui_text_role(ui, SET_ID_TEXT + 0x791u, NK_UI_STR(SETTINGS_ROOM_CONSENT),
                            NK_UI_TYPE_BODY_S, theme->paper);
            if (nk_ui_button(ui, PLAYER_UI_ID_DISCOVER, model->hosting_room ? NK_UI_STR(SETTINGS_ROOM_SHOW)
                                                                          : NK_UI_STR(SETTINGS_ROOM_FIND),
                             d && d->open ? NK_UI_BUTTON_DISABLED : 0u))
                *result = settings_op(PLAYER_UI_SETTINGS_DISCOVER);
            if (model->discovery_status)
                nk_ui_text_role(ui, SET_ID_TEXT + 0x792u, model->discovery_status, NK_UI_TYPE_BODY_S, theme->info);
            for (unsigned i = 0; d && i < d->count; i++) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x793u + i,
                                nk_ui_text_break(ui, d->rooms[i].label, &line_style, inner - 32.0f),
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (nk_ui_button(ui, PLAYER_UI_ID_ROOM_FIRST + i, d->rooms[i].address, 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_PICK_ROOM);
                    result->choice_index = (int)i;
                }
            }
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0x782u, data_line, NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_text_role(ui, SET_ID_TEXT + 0x787u, NK_UI_STR(SETTINGS_LOCAL_CONSENT_NETWORK),
                        NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_text_role(ui, SET_ID_TEXT + 0x788u, NK_UI_STR(SETTINGS_LOCAL_CONSENT_PAUSE),
                        NK_UI_TYPE_BODY_S, theme->paper);
        if (!model->hosting_room && !model->invite_info)
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Cu,
                        model->local_play_card_already_on ? NK_UI_STR(SETTINGS_LOCAL_CONSENT_ALREADY_ON)
                                                          : NK_UI_STR(SETTINGS_LOCAL_CONSENT_OPT_IN),
                        NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_end_container(ui);
    }
    if (scrolls) {
        nk_ui_text_role(ui, SET_ID_TEXT + 0x78Du, NK_UI_STR(SETTINGS_CONSENT_SCROLL_HINT),
                        NK_UI_TYPE_CAPTION, theme->muted);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (!model->hosting_room &&
                nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
                             model->invite_info ? NK_UI_STR(INVITE_ONCE) : NK_UI_STR(SETTINGS_TURN_ON),
                             (model->invite_info ? NK_UI_BUTTON_NOT_DEFAULT : NK_UI_BUTTON_PRIMARY) |
                                 (model->local_play_card_ready ? 0u : NK_UI_BUTTON_DISABLED))) {
                *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW,
                             model->hosting_room ? NK_UI_STR(SETTINGS_BACK) : NK_UI_STR(SETTINGS_NOT_NOW), 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
}

/* The Online page's focus order, which its rows name themselves because they scroll in a box
   above the buttons under it: the nearest control down the screen can be one of those buttons,
   past rows the box has clipped away, and a move down must reach each row in turn. `after` is
   the control under the last row (Developer log while it shows, else BACK). */
typedef struct {
    NkUiId order[17];   /* all rows, including Room details and Copy invite link */
    size_t count;
    NkUiId after;
} SettingsOnlineNav;

static NkUiId settings_online_down(const SettingsOnlineNav *nav, NkUiId id) {
    for (size_t i = 0u; i < nav->count; ++i) {
        if (nav->order[i] == id) return i + 1u < nav->count ? nav->order[i + 1u] : nav->after;
    }
    return 0u;
}

/* The Online play card leads with the server and who can see you above its list. When even that
   does not fit the window (the smallest window or Larger text), the card would scroll as one
   piece, so those two lines go in the list's box instead, where they are its first lines.
   Decided from the text itself, not from a layout, so the card's first frame has them where
   they stay (#4837): the lines above the list, three of the list's own (the least
   scr_flow_text_max leaves it) and the buttons against the card's room. `above` is what else
   heads the card, the gap under it included. */
static bool settings_online_play_card_compact(NkUi *ui, const char *server_line, float height,
                                              float inner, float above) {
    const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    const NkUiTextStyle eyebrow = nk_ui_type(NK_UI_TYPE_EYEBROW, 0u);
    NkUiLayout button;
    NkUiStyle style;
    float need = ENHANCED_CARD_PAD + above + nk_ui_line_height(ui, &eyebrow) +
                 settings_enhanced_text_height(ui, NK_UI_STR(SETTINGS_ONLINE_PLAY),
                                               NK_UI_TYPE_TITLE, inner) +
                 settings_enhanced_text_height(ui, NK_UI_STR(SETTINGS_ONLINE_CONSENT_LEAD),
                                               NK_UI_TYPE_BODY_S, inner) +
                 settings_enhanced_text_height(ui, server_line, NK_UI_TYPE_BODY_S, inner) +
                 settings_enhanced_text_height(ui, NK_UI_STR(SETTINGS_ONLINE_CONSENT_SEEN_SUMMARY),
                                               NK_UI_TYPE_BODY_S, inner) +
                 3.0f * nk_ui_line_height(ui, &body) + 6.0f * NK_UI_DIALOG_GAP;
    nk_ui_button_configuration(ui, NK_UI_BUTTON_PRIMARY, &button, &style);
    need += NK_UI_SPACE_1 + button.height.value;
    return need > scr_flow_room(height);
}

/* The server the card connects to and who can see you, as the card's second and third lines. */
static void settings_online_play_card_sees(NkUi *ui, const char *server_line,
                                           const NkUiTextStyle *style, float width,
                                           uint32_t color) {
    nk_ui_text_role(ui, SET_ID_TEXT + 0x780u, nk_ui_text_break(ui, server_line, style, width),
                    NK_UI_TYPE_BODY_S, color);
    nk_ui_text_role(ui, SET_ID_TEXT + 0x790u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_SEEN_SUMMARY),
                    NK_UI_TYPE_BODY_S, color);
}

static void settings_dialog(NkUi *ui, const PlayerUiSettingsModel *model, float width,
                            float height, PlayerUiAction *result) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK_TO_SETTINGS)}
    };
    /* Nested pages go back one step (player_go_back). */
    static const NkUiPromptItem step_prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK)}
    };
    static const NkUiPromptItem enhanced_prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_TAB_PREV, NK_UI_STR(SETTINGS_PREV_TAB)},
        {NK_UI_PROMPT_ACT_TAB_NEXT, NK_UI_STR(SETTINGS_NEXT_TAB)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_CHANGE_VALUE)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK)}
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    const float card_width = model->page == PLAYER_UI_SETTINGS_PAGE_ACE ? 1120.0f
        /* Keep the cache sizes beside their actions at Larger text. */
        : model->page == PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE ? 960.0f
        /* The picker: its hint on one line under the intro. */
        : model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS ? 840.0f
        : 760.0f;
    /* The part that scrolls in its own box between the page's title and its buttons. */
    const NkUiId text = model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE ? SET_ID_ONLINE_ROWS
        : model->page == PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD
            ? PLAYER_UI_ID_ACHIEVEMENTS_CONSENT_TEXT
        : model->page == PLAYER_UI_SETTINGS_PAGE_STEAM_ART ? PLAYER_UI_ID_STEAM_ART_CONSENT_TEXT
        : model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD && !model->local_play_card &&
          (!model->invite_info || model->invite_title)
            ? PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT : 0u;
    /* Enhanced, the picker and a licence text size a list of their own to the window; every
       other page keeps its buttons in the card's foot. */
    const bool footed = text == 0u && model->page != PLAYER_UI_SETTINGS_PAGE_ACE &&
                        model->page != PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS &&
                        model->page != PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC;
    float inner = footed ? scr_flow_begin_footed(ui, width, height, card_width)
                         : scr_flow_begin(ui, width, height, card_width);
    if (inner <= 0.0f) return;
    const bool fit = text != 0u && scr_flow_fit_begin(ui, text, height);
    /* A warning about the settings file or the launcher window heads every page while it
       stands, as it heads the main page (#4797). Build tools and cache, Enhanced and the
       server list draw it themselves, among their rows. */
    if (model->notice != NULL && model->notice[0] != '\0' &&
        model->page != PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE &&
        model->page != PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS &&
        model->page != PLAYER_UI_SETTINGS_PAGE_ACE) {
        NkUiTextStyle notice = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
        nk_ui_text(ui, SET_ID_TEXT + 0x9F0u,
                   nk_ui_text_break(ui, model->notice, &notice, inner), &notice);
    }
    switch (model->page) {
    case PLAYER_UI_SETTINGS_PAGE_ONLINE:
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_AND_DEVELOPER_OPTIONS), NK_UI_TYPE_TITLE,
                        theme->paper);
        /* Show the RetroAchievements consent reminder only until the player agrees. */
        const char *online_line = model->go_offline || model->achievements_enabled ? NULL
            : model->achievements_available
            ? NK_UI_STR(SETTINGS_ACHIEVEMENTS_OFF_PENDING_CONSENT)
            : NK_UI_STR(SETTINGS_ONLINE_FEATURES_BELOW);
        if (online_line != NULL) {
            nk_ui_text_role(ui, FLOW_ID_LEAD, online_line, NK_UI_TYPE_BODY_S, theme->warning);
        }
        /* Online play's button reads "On (host)" while the whole host fits on it in half the
           row; a host wider than that moves, whole, to the start of the row's sentence and
           the button reads "On", so no host is cut to an ellipsis (#1139). */
        const char *online_play_value = safe_text(model->online_play_row_value, NK_UI_STR(SETTINGS_OFF));
        const char *online_play_about = safe_text(model->online_play_blocked,
                                                  SCR_ONLINE_PLAY_ROW_SENTENCE);
        const char *online_play_sentence = online_play_about;
        bool online_play_host_in_sentence = false;
        if (model->go_offline) {
            online_play_value = settings_online_state(model, model->online_play);
        } else if (model->online_play && model->online_play_server && model->online_play_server[0]) {
            char label[320];
            (void)snprintf(label, sizeof label, NK_UI_STR(FORM_NAME_VALUE_FORMAT),
                NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value);
            if (nk_ui_button_width(ui, label, 0u) > (inner - 32.0f) * 0.5f) {
                char sentence[512];
                (void)snprintf(sentence, sizeof sentence, NK_UI_STR(SETTINGS_ONLINE_PLAY_ON_WITH_HOST_FORMAT),
                               model->online_play_server, online_play_about);
                const NkUiTextStyle sentence_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
                online_play_value = NK_UI_STR(SETTINGS_ON);
                /* Broken inside the host where it is wider than the row, as the Online play
                   page's server sentence is (nk_ui_text_break); the rows stack below. */
                online_play_sentence = nk_ui_text_break(ui, sentence, &sentence_style,
                                                        inner - 32.0f);
                online_play_host_in_sentence = true;
            }
        }
        /* The rows scroll in their own box between the title and BACK, as a consent card's text
           does (scr_flow_text_max), so BACK stays in the card's foot at every window and
           text size however many rows the page has, and focus on a row scrolls the box, not
           the card. */
        NkUiLayout rows_scroll = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
        rows_scroll.height.max = scr_flow_text_max(ui, SET_ID_ONLINE_ROWS, height,
                                                   NK_UI_TYPE_BODY_S);
        rows_scroll.scroll = true;
        const bool rows_open = nk_ui_begin_container(ui, SET_ID_ONLINE_ROWS, &rows_scroll, NULL);
        if (rows_open && scr_wizard_box_begin(ui, 0u)) {
            /* Discord status shows when this build can show it, or while it is stored On
               (so it can be turned off), as the other stored-On rows do (#2007). */
            bool discord_row = model->discord_available || model->discord_presence;
            const char *discord_sentence = model->discord_available
                ? SCR_DISCORD_SENTENCE : SCR_DISCORD_STORED_ON_SENTENCE;
            /* Show news the same way (#5061): only a build with a news transport offers it. Its
               sentence, then the details line that names the host the opt-in contacts. */
            bool news_row = model->news_available || model->online_news;
            static const char k_news_sentence[] =
                NK_UI_STR(SETTINGS_SHOW_NEWS_SENTENCE) "\n" NK_UI_STR(SETTINGS_SHOW_NEWS_DETAILS);
            const char *news_sentence = model->news_available
                ? k_news_sentence : NK_UI_STR(SETTINGS_SHOW_NEWS_STORED_ON);
            /* Download cover art, offered as Show news is (#5663). Where covers can download,
               Performance mode holds a switch that is On (#5339). */
            bool cover_art_row = model->cover_art_available || model->download_cover_art;
            const char *cover_art_sentence =
                !model->cover_art_available
                    ? NK_UI_STR(SETTINGS_COVER_ART_STORED_ON)
                    : model->performance_mode && model->download_cover_art
                          ? NK_UI_STR(SETTINGS_PERFORMANCE_HELD_SENTENCE)
                          : NK_UI_STR(SETTINGS_COVER_ART_EXPLANATION);
            /* One button column for every row the page shows, so a sentence of any of them
               that would be cut makes them all stack. The Nickname button's value is clamped
               to half the column, so only its name counts for the column's width. */
            /* Cheats (#2639): the user's own CWCheat file; the game marks a run that applies one. */
            static const char k_cheats_sentence[] =
                NK_UI_STR(SETTINGS_CHEATS_EXPLANATION);
            /* Local play (#4085, Experimental): its own switch under Online play's row; Off
               opens its card, as Online play's switch does. */
            const char *local_play_sentence =
                safe_text(model->local_play_sentence, NK_UI_STR(SETTINGS_LOCAL_PLAY_OFF_SENTENCE));
            /* The RetroAchievements row's button says what a press does, so the account's name
               goes to the start of its sentence. */
            const char *account_value = model->achievements_signed_in
                ? NK_UI_STR(SETTINGS_SIGN_OUT) : NK_UI_STR(SETTINGS_SIGN_IN);
            const char *account_sentence =
                safe_text(model->achievements_status,
                          model->achievements_signed_in ? NK_UI_STR(SETTINGS_SIGNED_IN_STATUS)
                                                        : NK_UI_STR(SETTINGS_SIGN_IN_TO_CONNECT));
            if (model->achievements_signed_in && model->achievements_account &&
                model->achievements_account[0]) {
                char sentence[320];
                const NkUiTextStyle sentence_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
                (void)snprintf(sentence, sizeof sentence,
                               NK_UI_STR(SETTINGS_ACHIEVEMENTS_ACCOUNT_FORMAT),
                               model->achievements_account, account_sentence);
                account_sentence = nk_ui_text_break(ui, nk_ui_frame_text(ui, sentence),
                                                    &sentence_style, inner - 32.0f);
            }
            WizardRow rows[12]; /* includes Discord status, Show news and the account row */
            /* Steam artwork (#2810): only where Add to Steam can work, or while it is stored On. */
            const bool steam_art_row = model->steam_art_available || model->steam_art;
            size_t row_count = 0u;
            const char *go_offline_sentence =
                safe_text(model->go_offline_game, NK_UI_STR(SETTINGS_GO_OFFLINE_SENTENCE));
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_GO_OFFLINE),
                                            settings_on_off(model->go_offline), go_offline_sentence};
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_DEVELOPER_MODE),
                                            settings_on_off(model->developer_mode),
                                            WIZARD_DEVELOPER_SENTENCE};
            if (discord_row) {
                rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_DISCORD_STATUS),
                                                settings_online_state(model, model->discord_presence),
                                                discord_sentence};
            }
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_NICKNAME), "", SCR_NICKNAME_SENTENCE};
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value,
                                            online_play_sentence};
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_LOCAL_PLAY),
                                            settings_online_state(model, model->local_play), local_play_sentence};
            if (cover_art_row) {
                rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_DOWNLOAD_COVER_ART),
                                                settings_online_state(model, model->download_cover_art),
                                                cover_art_sentence};
            }
            if (news_row) {
                rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_SHOW_NEWS),
                                                settings_online_state(model, model->online_news), ""};
            }
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_CHEATS), settings_on_off(model->cheats),
                                            k_cheats_sentence};
            /* RetroAchievements (#1316): where it can run it adds a switch, and the
               rows above keep their keyboard order on every platform. */
            rows[row_count++] = (WizardRow){
                NK_UI_STR(SETTINGS_ACHIEVEMENTS),
                model->achievements_available || model->achievements_enabled
                    ? settings_online_state(model, model->achievements_enabled)
                    : NK_UI_STR(SETTINGS_UNAVAILABLE),
                model->achievements_available
                    ? SCR_ACHIEVEMENTS_SENTENCE
                    : SCR_ACHIEVEMENTS_UNAVAILABLE_SENTENCE};
            if (model->achievements_enabled) {
                rows[row_count++] = (WizardRow){SCR_ACHIEVEMENTS_ACCOUNT_NAME, account_value,
                                                account_sentence};
            }
            rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_CHEAT_DB), NK_UI_STR(LIBRARY_OPEN), ""};
            /* The RetroAchievements row's sentence carries the account's name and status, of any
               length; while it shows, a sentence the column would cut goes under its button at
               every text size instead of ending in an ellipsis. */
            WizardColumn column = scr_wizard_column(ui, rows, row_count, inner - 32.0f,
                                                    model->achievements_enabled ||
                                                        online_play_host_in_sentence ||
                                                        model->online_play_blocked != NULL);
            /* "Online play (Experimental)" widens the column too (#5833). Beside it a sentence
               takes a third line rather than lose its end: Discord status ends by saying what
               connects. */
            column.whole = true;
            SettingsOnlineNav nav = {{0u}, 0u, PLAYER_UI_ID_SETTINGS_BACK};
            if (online_play_host_in_sentence) column.stacked = true;
            if (model->developer_mode) nav.after = PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG;
            /* A row that Go offline holds takes no focus. */
            const bool open = !model->go_offline;
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_GO_OFFLINE;
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_DEVELOPER;
            if (discord_row && open) nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_DISCORD;
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_NICKNAME;
            if (open) {
                nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY;
                nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_CROSS_PLAY;
                nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE;
                if (model->copy_home) nav.order[nav.count++] = PLAYER_UI_ID_COPY_INVITE;
                if (model->hosting_room) nav.order[nav.count++] = PLAYER_UI_ID_ROOM_DETAILS;
                if (cover_art_row) nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_COVER_ART;
                if (steam_art_row) nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_STEAM_ART;
                if (news_row) nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_NEWS;
            }
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_CHEATS;
            if (open && (model->achievements_available || model->achievements_enabled)) {
                nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS;
            }
            if (open && model->achievements_enabled) {
                nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT;
            }
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_CHEAT_DB;
            nav.order[nav.count++] = PLAYER_UI_ID_SETTINGS_ONLINE_CHECK;
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_GO_OFFLINE);
            if (scr_wizard_online_switch(ui, PLAYER_UI_ID_SETTINGS_GO_OFFLINE, SET_ID_TEXT + 0xBB8u,
                                         NK_UI_STR(SETTINGS_GO_OFFLINE), go_offline_sentence,
                                         model->go_offline, false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_GO_OFFLINE);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_DEVELOPER);
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_DEVELOPER, SET_ID_TEXT + 0x90u,
                              NK_UI_STR(SETTINGS_DEVELOPER_MODE), WIZARD_DEVELOPER_SENTENCE,
                              model->developer_mode, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_DEVELOPER);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_DISCORD);
            if (discord_row &&
                settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_DISCORD, SET_ID_TEXT + 0xB0u,
                                  NK_UI_STR(SETTINGS_DISCORD_STATUS), discord_sentence, model->discord_presence,
                                  false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_DISCORD);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_NICKNAME);
            {
                /* The console nickname games read (#2197); its button opens the nickname
                   editor. A long one is shortened here. */
                NkUiTextStyle value = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
                if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_NICKNAME, SET_ID_TEXT + 0xB4u,
                                     NK_UI_STR(SETTINGS_NICKNAME),
                                     nk_ui_text_clamp(ui, safe_text(model->nickname,
                                                                    NK_NICKNAME_DEFAULT),
                                                      &value, column.cell * 0.5f, 1),
                                     SCR_NICKNAME_SENTENCE,
                                     false, inner - 32.0f, &column)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_EDIT_NICKNAME);
                }
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY);
            if (scr_wizard_value_state(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY, SET_ID_TEXT + 0xA8u,
                                 NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value, online_play_sentence,
                                 model->online_play && open, !open, false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_CROSS_PLAY);
            {
                /* Whom Online play and Local play let in (#4952). Its long name would widen every
                   row's button column, so it keeps out of that and has the full row, as Show news. */
                char waits[sizeof(NK_UI_STR(SETTINGS_CROSS_PLAY_WAITS_FORMAT)) +
                           sizeof(NK_UI_STR(SETTINGS_CROSS_PLAY_EXPLANATION))];
                (void)snprintf(waits, sizeof(waits), NK_UI_STR(SETTINGS_CROSS_PLAY_WAITS_FORMAT),
                               NK_UI_STR(SETTINGS_CROSS_PLAY_EXPLANATION));
                const WizardRow cross_row = {NK_UI_STR(SETTINGS_CROSS_PLAY),
                                             settings_online_state(model, model->cross_play),
                                             model->cross_play_waits ? waits
                                                                     : NK_UI_STR(SETTINGS_CROSS_PLAY_EXPLANATION)};
                WizardColumn cross = scr_wizard_column(ui, &cross_row, 1u, inner - 32.0f, false);
                if (cross.cell < column.cell) cross.cell = column.cell;
                cross.down = column.down;
                cross.stacked = true;
                if (settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_CROSS_PLAY, SET_ID_TEXT + 0x61Cu,
                                      cross_row.name, cross_row.sentence, model->cross_play,
                                      false, inner - 32.0f, &cross)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_CROSS_PLAY);
                }
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE);
            if (settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE, SET_ID_TEXT + 0x618u,
                                  NK_UI_STR(SETTINGS_LOCAL_PLAY), local_play_sentence,
                                  model->local_play, false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_LOCAL_PLAY);
            }
            if (model->copy_home && open) {
                column.down = settings_online_down(&nav, PLAYER_UI_ID_COPY_INVITE);
                if (scr_wizard_value(ui, PLAYER_UI_ID_COPY_INVITE, SET_ID_TEXT + 0x7A0u,
                                     NK_UI_STR(SETTINGS_LOCAL_PLAY), NK_UI_STR(INVITE_COPY),
                                     NK_UI_STR(INVITE_HOME), false, inner - 32.0f, &column))
                    *result = settings_op(PLAYER_UI_SETTINGS_COPY_HOME);
            }
            if (model->hosting_room) {
                column.down = settings_online_down(&nav, PLAYER_UI_ID_ROOM_DETAILS);
                if (scr_wizard_value(ui, PLAYER_UI_ID_ROOM_DETAILS, SET_ID_TEXT + 0x79Cu,
                                     NK_UI_STR(SETTINGS_LOCAL_PLAY), NK_UI_STR(SETTINGS_ROOM_DETAILS),
                                     "", false, inner - 32.0f, &column))
                    *result = settings_op(PLAYER_UI_SETTINGS_ROOM_DETAILS);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_COVER_ART);
            if (cover_art_row &&
                settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_COVER_ART, SET_ID_TEXT + 0xB8u,
                                  NK_UI_STR(SETTINGS_DOWNLOAD_COVER_ART), cover_art_sentence,
                                  model->download_cover_art, true, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_COVER_ART);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_STEAM_ART);
            if (steam_art_row) {
                /* Its long name would widen every row's button, so it stacks on its own and is
                   not one of the measured rows above. */
                const WizardRow steam_art_only = {NK_UI_STR(SETTINGS_STEAM_ART),
                                                  settings_online_state(model, model->steam_art), ""};
                WizardColumn steam_art = scr_wizard_column(ui, &steam_art_only, 1u,
                                                           inner - 32.0f, false);
                steam_art.stacked = true;
                steam_art.down = column.down;
                if (scr_wizard_value_state(ui, PLAYER_UI_ID_SETTINGS_STEAM_ART, SET_ID_TEXT + 0xBC0u,
                                           steam_art_only.name, steam_art_only.value,
                                           NK_UI_STR(SETTINGS_STEAM_ART_SENTENCE),
                                           model->steam_art && !model->go_offline, model->go_offline,
                                           false, inner - 32.0f, &steam_art)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_STEAM_ART);
                }
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_NEWS);
            if (news_row) {
                /* The consent sentence must always have the full row to wrap. */
                WizardColumn news = column;
                news.stacked = true;
                if (settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_NEWS, SET_ID_TEXT + 0xBB0u,
                                      NK_UI_STR(SETTINGS_SHOW_NEWS), news_sentence,
                                      model->online_news, true, inner - 32.0f, &news)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_NEWS);
                }
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_CHEATS);
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_CHEATS, SET_ID_TEXT + 0xBCu,
                                  NK_UI_STR(SETTINGS_CHEATS), k_cheats_sentence, model->cheats, inner - 32.0f,
                                  &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_CHEATS);
            }
            /* One row: the switch where the feature can run, the reason where it cannot. */
            if (model->achievements_available || model->achievements_enabled) {
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS);
                if (settings_online_switch(ui, model, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS, SET_ID_TEXT + 0xF0u,
                                      NK_UI_STR(SETTINGS_ACHIEVEMENTS),
                                      SCR_ACHIEVEMENTS_SENTENCE,
                                      model->achievements_enabled, false, inner - 32.0f, &column)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS);
                }
            } else {
                (void)scr_wizard_value_state(
                    ui, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS, SET_ID_TEXT + 0xF0u,
                    NK_UI_STR(SETTINGS_ACHIEVEMENTS), NK_UI_STR(SETTINGS_UNAVAILABLE),
                    SCR_ACHIEVEMENTS_UNAVAILABLE_SENTENCE,
                    false, true, false, inner - 32.0f, &column);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT);
            if (model->achievements_enabled &&
                scr_wizard_value_state(ui, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT,
                                 SET_ID_TEXT + 0xF4u, SCR_ACHIEVEMENTS_ACCOUNT_NAME,
                                 account_value, account_sentence, false, model->go_offline,
                                 model->achievements_signed_in && model->achievements_unsent == 0u,
                                 inner - 32.0f,
                                 &column)) {
                *result = settings_op(model->achievements_signed_in
                                          ? PLAYER_UI_SETTINGS_SIGN_OUT_ACHIEVEMENTS
                                          : PLAYER_UI_SETTINGS_SIGN_IN_ACHIEVEMENTS);
            }
            column.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_CHEAT_DB);
            if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_CHEAT_DB, SET_ID_TEXT + 0xF8u,
                                 NK_UI_STR(SETTINGS_CHEAT_DB), NK_UI_STR(LIBRARY_OPEN), "",
                                 false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_CHEAT_DB);
            }
            {
                /* Its name is longer than the others', so it has a width of its own and its
                   sentence under it, and the rows above stay where they are. */
                const WizardRow check_row = {NK_UI_STR(SETTINGS_ONLINE_CHECK),
                                             NK_UI_STR(LIBRARY_OPEN),
                                             NK_UI_STR(SETTINGS_ONLINE_CHECK_SENTENCE)};
                WizardColumn check = scr_wizard_column(ui, &check_row, 1u, inner - 32.0f, false);
                if (check.cell < column.cell) check.cell = column.cell;
                check.stacked = true;
                check.down = settings_online_down(&nav, PLAYER_UI_ID_SETTINGS_ONLINE_CHECK);
                if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_ONLINE_CHECK, SET_ID_TEXT + 0xFCu,
                                     check_row.name, check_row.value, check_row.sentence, false,
                                     inner - 32.0f, &check)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ONLINE_CHECK);
                }
            }
            nk_ui_end_container(ui);
        }
        if (rows_open) nk_ui_end_container(ui); /* SET_ID_ONLINE_ROWS */
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                /* An up move from BACK lands on the last row, though the box has it clipped
                   away below BACK. */
                if (nk_ui_button_between(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                         NK_UI_BUTTON_PRIMARY, PLAYER_UI_ID_SETTINGS_ONLINE_CHECK, 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                if (model->developer_mode &&
                    nk_ui_button_between(ui, PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG,
                                         NK_UI_STR(SETTINGS_OPEN_DEVELOPER_LOG_F12), 0u,
                                         PLAYER_UI_ID_SETTINGS_ONLINE_CHECK, 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_DEVELOPER_LOG);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    case PLAYER_UI_SETTINGS_PAGE_STEAM_ART: {
        /* Steam artwork from SteamGridDB (#2810): the only way it turns on. The text names both
           hosts and everything sent, and scrolls in its own box between the title and the
           buttons, as RetroAchievements' card does. The model has the key's length only. */
        const NkUiId consent_text = PLAYER_UI_ID_STEAM_ART_CONSENT_TEXT;
        const bool scrolls = settings_card_scroll(ui, consent_text);
        const bool has_key = model->steam_art_key_chars > 0u;
        char stars[NK_STEAM_ART_KEY_MAX + 1u];
        size_t star_count = model->steam_art_key_chars;
        NkUiLayout text_box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_DIALOG_GAP);
        static const char *const sends[] = {
            NK_UI_STR(SETTINGS_STEAM_ART_SEND_SEARCH),
            NK_UI_STR(SETTINGS_STEAM_ART_SEND_PICTURE),
            NK_UI_STR(SETTINGS_STEAM_ART_SEND_IP),
            NK_UI_STR(SETTINGS_STEAM_ART_NOT_SENT)
        };
        /* A long key's stars still fit the row. */
        if (star_count > 16u) star_count = 16u;
        memset(stars, '*', star_count);
        stars[star_count] = '\0';
        text_box.height.max = scr_flow_text_max(ui, consent_text, height, NK_UI_TYPE_BODY_S);
        text_box.scroll = true;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_STEAM_ART_SITE), theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(STEAM_ART_TITLE), NK_UI_TYPE_TITLE,
                        theme->paper);
        if (!nk_ui_begin_container(ui, consent_text, &text_box, NULL)) break;
        if (scrolls) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0xBD0u, NK_UI_STR(SETTINGS_CONSENT_SCROLL_HINT),
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        /* With a key, TURN ON can be pressed: then what is sent comes first, so that it is in view
           beside TURN ON at every text size. */
        if (!has_key) {
            nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_STEAM_ART_LEAD), NK_UI_TYPE_BODY_S,
                            theme->paper);
        }
        if (scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0xBD1u, NK_UI_STR(SETTINGS_STEAM_ART_DATA_HEADING),
                            NK_UI_TYPE_BODY, theme->paper);
            for (size_t i = 0u; i < sizeof(sends) / sizeof(sends[0]); ++i) {
                nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0xBD2u + (NkUiId)i), sends[i],
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_end_container(ui);
        }
        if (has_key) {
            nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_STEAM_ART_LEAD), NK_UI_TYPE_BODY_S,
                            theme->paper);
        }
        nk_ui_end_container(ui); /* consent_text */
        {
            /* How to get a key is said until there is one; its room then goes to what is sent. */
            const WizardRow key_row = {NK_UI_STR(SETTINGS_STEAM_ART_KEY),
                                       has_key ? stars : NK_UI_STR(SETTINGS_ENTER),
                                       has_key ? "" : NK_UI_STR(SETTINGS_STEAM_ART_KEY_HINT)};
            WizardColumn column = scr_wizard_column(ui, &key_row, 1u, inner, true);
            if (scr_wizard_value(ui, PLAYER_UI_ID_STEAM_ART_KEY, SET_ID_TEXT + 0xBC8u, key_row.name,
                                 key_row.value, key_row.sentence, false, inner, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_EDIT_STEAM_ART_KEY);
            }
        }
        if (model->steam_art_key_note != NULL && model->steam_art_key_note[0] != '\0') {
            nk_ui_text_role(ui, SET_ID_TEXT + 0xBD8u, model->steam_art_key_note,
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            NkUiFlowRow flow;
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
                const char *leave = model->steam_art ? NK_UI_STR(SETTINGS_BACK)
                                                     : NK_UI_STR(SETTINGS_NOT_NOW);
                if (!model->steam_art) {
                    const uint32_t flags = NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL |
                                           (has_key ? 0u : NK_UI_BUTTON_DISABLED);
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(SETTINGS_TURN_ON), flags));
                    if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_TURN_ON, NK_UI_STR(SETTINGS_TURN_ON),
                                     flags)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_STEAM_ART_TURN_ON);
                    }
                }
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, leave, 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_NOT_NOW, leave, 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                if (model->steam_art) {
                    nk_ui_flow_item(ui, &flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_STEAM_ART_TURN_OFF), 0u));
                    if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_TURN_OFF,
                                     NK_UI_STR(SETTINGS_STEAM_ART_TURN_OFF), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_STEAM_ART_TURN_OFF);
                    }
                }
                if (has_key) {
                    nk_ui_flow_item(ui, &flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_STEAM_ART_REMOVE_KEY),
                                                       NK_UI_BUTTON_FINAL));
                    if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_REMOVE_KEY,
                                     NK_UI_STR(SETTINGS_STEAM_ART_REMOVE_KEY), NK_UI_BUTTON_FINAL)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_STEAM_ART_REMOVE_KEY);
                    }
                }
                nk_ui_flow_end(ui, &flow);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ONLINE_CHECK: {
        /* Check online features (#4759): one line per feature, "Name: state", in its colour,
           with a failure's code small under it. */
        const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
        const NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
        const float text_width = inner - 2.0f * NK_UI_SPACE_4;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_CHECK), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        model->go_offline ? NK_UI_STR(SHARED_OFFLINE_REASON)
                                          : NK_UI_STR(SETTINGS_ONLINE_CHECK_LEAD),
                        NK_UI_TYPE_BODY_S, model->go_offline ? theme->warning : theme->muted);
        if (scr_wizard_box_begin(ui, 0u)) {
            for (size_t i = 0u; i < PLAYER_UI_ONLINE_CHECK_LINES; ++i) {
                const PlayerUiOnlineCheckLine *line = &model->online_check[i];
                const uint32_t color = line->tone == PLAYER_UI_ONLINE_CHECK_GOOD ? theme->ready
                    : line->tone == PLAYER_UI_ONLINE_CHECK_BAD ? theme->error
                    : line->tone == PLAYER_UI_ONLINE_CHECK_PLAIN ? theme->paper : theme->muted;
                char text[256];
                if (line->name == NULL) continue;
                snprintf(text, sizeof(text), NK_UI_STR(FORM_NAME_VALUE_FORMAT), line->name,
                         safe_text(line->text, ""));
                nk_ui_text_role(ui, SET_ID_TEXT + 0xC00u + (NkUiId)i,
                                nk_ui_text_break(ui, text, &body, text_width), NK_UI_TYPE_BODY_S,
                                color);
                if (line->detail && line->detail[0]) {
                    char detail[224];
                    snprintf(detail, sizeof(detail), NK_UI_STR(SETTINGS_CHEAT_DB_DETAIL_FORMAT),
                             line->detail);
                    nk_ui_text_role(ui, SET_ID_TEXT + 0xC10u + (NkUiId)i,
                                    nk_ui_text_break(ui, detail, &caption, text_width),
                                    NK_UI_TYPE_CAPTION, theme->muted);
                }
            }
            nk_ui_end_container(ui);
        }
        NkUiLayout actions = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
        actions.padding_top = NK_UI_SPACE_1;
        if (!scr_flow_foot(ui)) break;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &actions, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_CHECK_START,
                             model->online_check_running ? NK_UI_STR(SETTINGS_CANCEL)
                                                         : NK_UI_STR(SETTINGS_ONLINE_CHECK_START),
                             NK_UI_BUTTON_PRIMARY |
                                 (model->online_check_running ? 0u : NK_UI_BUTTON_FINAL) |
                                 (model->go_offline ? NK_UI_BUTTON_DISABLED : 0u))) {
                *result = settings_op(model->online_check_running
                                          ? PLAYER_UI_SETTINGS_CANCEL_ONLINE_CHECK
                                          : PLAYER_UI_SETTINGS_START_ONLINE_CHECK);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_CHEAT_DB:
    case PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM: {
        const bool confirm = model->page == PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM;
        const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
        const float text_width = inner - 2.0f * NK_UI_SPACE_4;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_CHEAT_DB), NK_UI_TYPE_TITLE,
                        theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            if (!confirm) {
                /* Status first: what is installed, then what the last try did. The result is
                   a line of its own in its colour, its code a small detail under it. */
                const bool has_status = model->cheat_db_status && model->cheat_db_status[0];
                char installed[96];
                if (model->cheat_db_installed && model->cheat_db_installed[0]) {
                    snprintf(installed, sizeof(installed), NK_UI_STR(SETTINGS_CHEAT_DB_INSTALLED_FORMAT),
                             model->cheat_db_installed);
                } else {
                    snprintf(installed, sizeof(installed), "%s", NK_UI_STR(SETTINGS_CHEAT_DB_NOT_INSTALLED));
                }
                nk_ui_text_role(ui, SET_ID_TEXT + 0x7D0u, installed, NK_UI_TYPE_BODY, theme->paper);
                if (has_status) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x7D1u,
                                    nk_ui_text_break(ui, model->cheat_db_status, &body, text_width),
                                    NK_UI_TYPE_BODY_S,
                                    model->cheat_db_busy ? theme->muted
                                    : model->cheat_db_status_ok ? theme->ready : theme->error);
                }
                if (!model->cheat_db_busy && model->cheat_db_detail && model->cheat_db_detail[0]) {
                    char detail[320];
                    const NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                    snprintf(detail, sizeof(detail), NK_UI_STR(SETTINGS_CHEAT_DB_DETAIL_FORMAT),
                             model->cheat_db_detail);
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x7D8u,
                                    nk_ui_text_break(ui, detail, &caption, text_width),
                                    NK_UI_TYPE_CAPTION, theme->muted);
                }
            } else {
                if (model->cheat_db_import) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x7D2u, NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT_CONFIRM),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                } else {
                    char source[256];
                    char maintainer[256];
                    char licence[256];
                    snprintf(source, sizeof(source), NK_UI_STR(SETTINGS_CHEAT_DB_SOURCE_FORMAT),
                             model->cheat_db_source);
                    snprintf(maintainer, sizeof(maintainer), NK_UI_STR(SETTINGS_CHEAT_DB_MAINTAINER_FORMAT),
                             model->cheat_db_maintainer);
                    snprintf(licence, sizeof(licence), NK_UI_STR(SETTINGS_CHEAT_DB_LICENCE_FORMAT),
                             model->cheat_db_licence);
                    const char *lines[] = {source, maintainer, licence};
                    for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
                        nk_ui_text_role(ui, SET_ID_TEXT + 0x7D3u + i,
                                        nk_ui_text_break(ui, lines[i], &body, text_width),
                                        NK_UI_TYPE_BODY_S, theme->paper);
                    }
                }
                nk_ui_text_role(ui, SET_ID_TEXT + 0x7D6u, NK_UI_STR(SETTINGS_CHEAT_DB_RISK),
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (model->cheat_db_replace) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x7D7u, NK_UI_STR(SETTINGS_CHEAT_DB_REPLACE),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                }
            }
            nk_ui_end_container(ui);
        }
        if (!confirm) {
            /* The consent text sits right above the button it is about. */
            nk_ui_text_role(ui, FLOW_ID_LEAD,
                            model->go_offline ? NK_UI_STR(SHARED_OFFLINE_REASON)
                            : model->cheat_db_download_available
                                ? NK_UI_STR(SETTINGS_CHEAT_DB_DOWNLOAD_LEAD)
                                : NK_UI_STR(SETTINGS_CHEAT_DB_OFFLINE),
                            NK_UI_TYPE_BODY_S, theme->muted);
        }
        NkUiLayout actions = layout_make(confirm ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                                         sizing_fit(), sizing_fit(),
                                         confirm ? NK_UI_SPACE_2 : NK_UI_SPACE_3);
        if (!confirm) actions.padding_top = NK_UI_SPACE_1;
        if (!scr_flow_foot(ui)) break;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &actions, NULL)) {
            if (confirm) {
                if (nk_ui_button(ui, PLAYER_UI_ID_CHEAT_DB_CONFIRM,
                                 model->cheat_db_import ? NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT_ACTION)
                                                        : NK_UI_STR(SETTINGS_DOWNLOAD), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CONFIRM_CHEAT_DB);
                }
            } else if (!model->cheat_db_busy) {
                if (model->cheat_db_download_available &&
                    nk_ui_button(ui, PLAYER_UI_ID_CHEAT_DB_DOWNLOAD, NK_UI_STR(SETTINGS_DOWNLOAD),
                                 NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_FETCH_CHEAT_DB_SOURCES);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_CHEAT_DB_IMPORT,
                                 NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT),
                                 model->cheat_db_download_available ? 0u : NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CHOOSE_CHEAT_DB_FILE);
                }
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK,
                             confirm || model->cheat_db_fetching_sources
                                 ? NK_UI_STR(SETTINGS_CANCEL) : NK_UI_STR(SETTINGS_BACK),
                             confirm ? NK_UI_BUTTON_PRIMARY : 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY: {
        /* Online play (#1139): the switch, the server, the console ID and the port offset. The
           switch never turns it on by itself: Off opens the consent card for the server shown. */
        const char *console_line = NK_UI_STR(SETTINGS_ONLINE_PLAY_NO_CONSOLE_ID);
        char console_id_line[160 + sizeof(NK_UI_STR(SETTINGS_ONLINE_PLAY_CONSOLE_ID_FORMAT))];
        const char *switch_sentence = model->online_play ? SCR_ONLINE_PLAY_ON_SENTENCE
                                                         : SCR_ONLINE_PLAY_OFF_SENTENCE;
        const char *server = safe_text(model->online_play_server, NK_ADHOC_DEFAULT_SERVER);
        /* No list names the server (typed in, or from PPSSPP's list while it is not loaded). */
        const char *server_name = safe_text(model->online_play_server_label, NK_UI_STR(SETTINGS_OTHER_SERVER));
        char server_label[SCR_WIZARD_LABEL_MAX];
        char server_sentence[NK_ADHOC_SERVER_MAX_LEN + 192u];
        bool server_fits;
        if (model->online_play_console_id_shown) {
            snprintf(console_id_line, sizeof(console_id_line),
                     NK_UI_STR(SETTINGS_ONLINE_PLAY_CONSOLE_ID_FORMAT),
                     safe_text(model->online_play_console_id, ""));
            console_line = console_id_line;
        }
        /* The host is never cut: on the button while "Server: host" fits the row, else the
           button reads "Server: Choose" and the host leads its sentence, which wraps whole. */
        snprintf(server_label, sizeof(server_label), NK_UI_STR(FORM_NAME_VALUE_FORMAT),
            NK_UI_STR(SETTINGS_SERVER), server);
        server_fits = nk_ui_button_width(ui, server_label, 0u) <= inner - 32.0f;
        if (server_fits) {
            snprintf(server_sentence, sizeof(server_sentence),
                     NK_UI_STR(SETTINGS_ONLINE_PLAY_SERVER_PICK_FORMAT),
                     server_name);
        } else {
            snprintf(server_sentence, sizeof(server_sentence),
                     NK_UI_STR(SETTINGS_ONLINE_PLAY_SERVER_HOST_PICK_FORMAT),
                     server, server_name);
        }
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_PLAY), NK_UI_TYPE_TITLE, theme->paper);
        {
            const char *lines[] = {console_line, model->online_play_console_note,
                                   model->online_play_status, server_sentence};
            settings_online_play_keep_focus_in_view(ui, lines, sizeof(lines) / sizeof(lines[0]));
        }
        nk_ui_text_role(ui, FLOW_ID_LEAD, SCR_ONLINE_PLAY_LEAD, NK_UI_TYPE_BODY_S, theme->muted);
        if (scr_wizard_box_begin(ui, 0u)) {
            WizardRow rows[3] = {
                {NK_UI_STR(SETTINGS_ONLINE_PLAY), settings_on_off(model->online_play), switch_sentence},
                {NK_UI_STR(SETTINGS_SERVER), server_fits ? server : NK_UI_STR(SETTINGS_CHOOSE), server_sentence},
                {NK_UI_STR(SETTINGS_PORT_OFFSET), safe_text(model->online_play_port_offset, "10000"),
                 SCR_ONLINE_PLAY_PORT_SENTENCE}
            };
            /* A sentence two lines cannot hold moves every sentence under its button, at any
               text size; so does a host too long for the button, whose sentence then breaks
               inside the host where it is wider than the row (nk_ui_text_break). */
            WizardColumn column = scr_wizard_column(ui, rows, 3u, inner - 32.0f, true);
            const NkUiTextStyle sentence_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
            if (!server_fits) {
                column.stacked = true;
                rows[1].sentence = nk_ui_text_break(ui, server_sentence, &sentence_style,
                                                    inner - 32.0f);
            }
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_TOGGLE,
                                  SET_ID_TEXT + 0x600u, NK_UI_STR(SETTINGS_ONLINE_PLAY), switch_sentence,
                                  model->online_play, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_ONLINE_PLAY);
            }
            if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PRESET,
                                 SET_ID_TEXT + 0x604u, NK_UI_STR(SETTINGS_SERVER), rows[1].value,
                                 rows[1].sentence, false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY_SERVERS);
            }
            if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT,
                                 SET_ID_TEXT + 0x610u, NK_UI_STR(SETTINGS_PORT_OFFSET),
                                 safe_text(model->online_play_port_offset, "10000"),
                                 SCR_ONLINE_PLAY_PORT_SENTENCE, false, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_COPY_INVITE, NK_UI_STR(INVITE_COPY), 0u))
                *result = settings_op(PLAYER_UI_SETTINGS_COPY_INVITE);
            if (nk_ui_button(ui, PLAYER_UI_ID_PASTE_INVITE, NK_UI_STR(INVITE_PASTE), 0u))
                *result = settings_op(PLAYER_UI_SETTINGS_PASTE_INVITE);
            if (model->portable_windows &&
                nk_ui_button(ui, PLAYER_UI_ID_REGISTER_INVITES,
                             model->handles_invites ? NK_UI_STR(INVITE_REMOVE) : NK_UI_STR(INVITE_REGISTER), 0u))
                *result = settings_op(PLAYER_UI_SETTINGS_REGISTER_INVITES);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x614u, console_line, NK_UI_TYPE_BODY_S,
                            theme->muted);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x60Cu,
                            safe_text(model->online_play_status,
                                      NK_UI_STR(SETTINGS_ONLINE_PLAY_OFF_STATUS)),
                            NK_UI_TYPE_BODY_S,
                            model->online_play_blocked ? theme->warning
                            : model->online_play       ? theme->ready : theme->muted);
            nk_ui_end_container(ui);
        }
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            /* What New console ID did, over its button, where it shows without scrolling. */
            if (model->online_play_console_note && model->online_play_console_note[0]) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x615u, model->online_play_console_note,
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                /* A game keeps the console ID it started with, so the button waits for it to
                   close; with none yet there is nothing to replace. */
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONSOLE_ID, NK_UI_STR(SETTINGS_NEW_CONSOLE_ID),
                                 model->online_play_console_id_shown &&
                                         !model->online_play_console_id_locked
                                     ? 0u : NK_UI_BUTTON_DISABLED)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_NEW_CONSOLE_ID);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD: {
        const bool invite = model->invite_info != NULL;
        if (invite) {
            const NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(INVITE_TITLE), NK_UI_TYPE_TITLE, theme->paper);
            if (model->invite_warning)
                nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_text_break(ui, model->invite_warning, &style, inner),
                                NK_UI_TYPE_BODY_S, theme->warning);
            if (!model->invite_title) {
                nk_ui_text(ui, SET_ID_TEXT + 0x7B0u,
                           nk_ui_text_break(ui, model->invite_info, &style, inner), &style);
                if (scr_flow_foot(ui)) {
                    if (nk_ui_button(ui, PLAYER_UI_ID_INVITE_NO, NK_UI_STR(SETTINGS_NOT_NOW), 0u))
                        *result = settings_op(PLAYER_UI_SETTINGS_INVITE_NO);
                    if (model->invite_yes && nk_ui_button(ui, PLAYER_UI_ID_INVITE_YES,
                            model->invite_yes, NK_UI_BUTTON_NOT_DEFAULT))
                        *result = settings_op(PLAYER_UI_SETTINGS_INVITE_YES);
                    nk_ui_end_container(ui);
                }
                break;
            }
        }
        if (model->local_play_card) {
            settings_local_play_card(ui, model, inner, result);
            break;
        }
        /* The consent card (owner's wording of 2026-11-19 and 2026-11-20): it names the exact
           server each time, and it is the only way Online play turns on. */
        char server_line[NK_ADHOC_SERVER_MAX_LEN +
                         sizeof(NK_UI_STR(SETTINGS_ONLINE_CONSENT_EXACT_HOST_AND_PORTS_FORMAT)) + 10u];
        char nickname_line[160];
        const char *server = safe_text(model->online_play_card_server, NK_ADHOC_DEFAULT_SERVER);
        const NkUiId consent_text = PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT;
        const bool scrolls = settings_card_scroll(ui, consent_text);
        bool compact;
        const NkUiTextStyle eyebrow_style = nk_ui_type(NK_UI_TYPE_EYEBROW, 0u);
        const NkUiTextStyle line_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
        NkUiLayout text_box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_DIALOG_GAP);
        text_box.height.max = scr_flow_text_max(ui, consent_text, height,
                                                NK_UI_TYPE_BODY_S);
        text_box.scroll = true;
        {
            /* Exactly what the runtime contacts: the host and both ports, as the model read
               them with the runtime's own parser (player_ui_nk.c), the defaults written out. */
            const char *host = safe_text(model->online_play_card_host, "");
            if (host[0] != '\0' && model->online_play_card_lobby_port != 0u &&
                model->online_play_card_data_port != 0u) {
                snprintf(server_line, sizeof(server_line),
                         NK_UI_STR(SETTINGS_ONLINE_CONSENT_EXACT_HOST_AND_PORTS_FORMAT),
                         host, model->online_play_card_lobby_port,
                         model->online_play_card_data_port);
            } else {
                snprintf(server_line, sizeof(server_line),
                         NK_UI_STR(SETTINGS_ONLINE_CONSENT_HOST_FORMAT), server);
            }
        }
        /* A standing warning heads the card too (settings_dialog). */
        compact = invite || settings_online_play_card_compact(
            ui, server_line, height, inner,
            model->notice != NULL && model->notice[0] != '\0'
                ? settings_enhanced_text_height(ui, model->notice, NK_UI_TYPE_BODY_S, inner) +
                      NK_UI_DIALOG_GAP
                : 0.0f);
        /* The login sends the console nickname, the registry's owner_name: this setting unless
           a game saved its own there (hle_network.c adhoc_fill_nickname). */
        snprintf(nickname_line, sizeof(nickname_line),
                 NK_UI_STR(SETTINGS_ONLINE_CONSENT_NICKNAME_FORMAT),
                 safe_text(model->nickname, NK_NICKNAME_DEFAULT));
        /* The eyebrow names the server where it fits on its one line; a host too long for it
           (a player's own) is named whole in the card's first line, broken inside the host
           where it is wider than the box. */
        if (!invite) {
            scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND,
                             nk_ui_text_width(ui, nk_ui_caps(ui, server), &eyebrow_style) +
                                     2.0f * NK_UI_SPACE_5 <= inner
                                 ? server : NK_UI_STR(SETTINGS_ONLINE_PLAY),
                             theme->info);
            nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_PLAY), NK_UI_TYPE_TITLE, theme->paper);
            /* The first lines say what TURN ON does, which server and who can see you; the full list
               follows in its own scrolling box (#4756), so these lines and the buttons show without
               scrolling and the focus on a button never moves the text. */
            nk_ui_text_role(ui, FLOW_ID_LEAD,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_LEAD),
                            NK_UI_TYPE_BODY_S, theme->paper);
        }
        if (!compact) {
            settings_online_play_card_sees(ui, server_line, &line_style, inner, theme->paper);
        }
        if (!nk_ui_begin_container(ui, consent_text, &text_box, NULL)) break;
        /* In the box, as on RetroAchievements' card, so it adds nothing to the card's height
           once the box is as small as it may be. */
        if (scrolls) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Du,
                            NK_UI_STR(SETTINGS_CONSENT_SCROLL_HINT),
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        if (scr_wizard_box_begin(ui, 0u)) {
            if (invite)
                nk_ui_text_role(ui, SET_ID_TEXT + 0x7B0u,
                                nk_ui_text_break(ui, model->invite_info, &line_style, inner - 32.0f),
                                NK_UI_TYPE_BODY_S, theme->paper);
            /* Never both (player_app_online_play_turn_on): said first, and only to a player who
               has Local play on (#5842). */
            if (model->local_play) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x795u,
                                NK_UI_STR(SETTINGS_ONLINE_CONSENT_LOCAL_PLAY_ENDS),
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            if (compact) {
                settings_online_play_card_sees(ui, server_line, &line_style, inner - 32.0f,
                                               theme->paper);
            }
            nk_ui_text_role(ui, SET_ID_TEXT + 0x781u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_DATA_HEADING),
                            NK_UI_TYPE_BODY, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x782u, nickname_line, NK_UI_TYPE_BODY_S,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x792u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_NAME_MARK),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x783u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_GAME_ID),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x793u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_BUILD_ID),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Eu,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_ROOM_NAME), NK_UI_TYPE_BODY_S,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x784u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_CONSOLE_ID),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x785u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_MULTIPLAYER_MESSAGES),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x786u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_VISIBILITY_HEADING),
                NK_UI_TYPE_BODY,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x787u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_SERVER_IP_VISIBILITY),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x788u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_PEER_IP_VISIBILITY),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x794u,
                            model->cross_play
                                ? NK_UI_STR(SETTINGS_ONLINE_CONSENT_SAME_GAME)
                                : NK_UI_STR(SETTINGS_ONLINE_CONSENT_SAME_GAME_NO_CROSS_PLAY),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x789u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_PUBLIC_STATUS),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Au,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_PLAINTEXT),
                            NK_UI_TYPE_BODY_S, theme->paper);
            /* The host is named only where the list is downloaded from it (#4954). */
            if (!invite)
                nk_ui_text_role(ui, SET_ID_TEXT + 0x78Fu,
                                model->online_play_list_downloadable
                                    ? NK_UI_STR(SETTINGS_ONLINE_CONSENT_SERVER_LIST_FETCH)
                                    : NK_UI_STR(SETTINGS_ONLINE_CONSENT_SERVER_LIST_SHIPPED),
                                NK_UI_TYPE_BODY_S, theme->paper);
            /* Who is asked: the host on which this card's server publishes its player count. Also
               where this player can't ask now (no libcurl, say): the answer still holds on the
               day it can (#5842). A server that publishes none is not asked. */
            const char *count_host = model->online_play_card_count_host;
            if (count_host != NULL && count_host[0] != '\0') {
                char count_sentence[256];
                snprintf(count_sentence, sizeof(count_sentence),
                         NK_UI_STR(SETTINGS_ONLINE_CONSENT_PLAYER_COUNT), count_host);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x791u, nk_ui_frame_text(ui, count_sentence),
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            if (model->update_check_available) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x796u,
                                NK_UI_STR(SETTINGS_ONLINE_CONSENT_UPDATE_CHECK),
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Bu,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_UNSHARED_DATA),
                            NK_UI_TYPE_BODY_S, theme->paper);
            if (!invite)
                nk_ui_text_role(ui, SET_ID_TEXT + 0x78Cu,
                                model->online_play_card_already_on
                                    ? NK_UI_STR(SETTINGS_ONLINE_CONSENT_ALREADY_ON)
                                    : NK_UI_STR(SETTINGS_ONLINE_CONSENT_OPT_IN),
                                NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* consent_text */
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_TURN_ON,
                                 invite ? NK_UI_STR(INVITE_ONCE) : NK_UI_STR(SETTINGS_TURN_ON),
                                 invite ? NK_UI_BUTTON_NOT_DEFAULT : NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW, NK_UI_STR(SETTINGS_NOT_NOW), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW);
                }
                if (!invite && nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_CHANGE_SERVER, NK_UI_STR(SETTINGS_CHANGE_SERVER),
                                 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_CHANGE_SERVER);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD: {
        /* RetroAchievements' consent card (#1316): the only way the Achievements switch turns
           on. It names both hosts and everything sent (docs/SETUP.md "Network use"); nothing
           is created or sent while it is open. Its text wraps at any window and text size and
           scrolls in its own box, with Page Up and Page Down too, between the title and the
           buttons: AGREE AND TURN ON and NOT NOW always show whole, so neither is chosen
           unseen (the message box it replaced ran its buttons off the screen, and Enter
           agreed). */
        const NkUiId consent_text = PLAYER_UI_ID_ACHIEVEMENTS_CONSENT_TEXT;
        const bool scrolls = settings_card_scroll(ui, consent_text);
        NkUiLayout text_box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_DIALOG_GAP);
        text_box.height.max = scr_flow_text_max(ui, consent_text, height,
                                                NK_UI_TYPE_BODY_S);
        text_box.scroll = true;
        static const char *const sends[] = {
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_USERNAME_TOKEN),
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_PASSWORD),
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_GAME_HASH),
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_UNLOCKS),
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_RICH_PRESENCE),
            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_USER_AGENT)
        };
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, SCR_ACHIEVEMENTS_HOST, theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_RETROACHIEVEMENTS), NK_UI_TYPE_TITLE, theme->paper);
        if (!nk_ui_begin_container(ui, consent_text, &text_box, NULL)) break;
        if (scrolls) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7AEu,
                            NK_UI_STR(SETTINGS_CONSENT_SCROLL_HINT),
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_LEAD),
                        NK_UI_TYPE_BODY_S, theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7A0u,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_DATA_HEADING), NK_UI_TYPE_BODY,
                            theme->paper);
            for (size_t i = 0u; i < sizeof(sends) / sizeof(sends[0]); ++i) {
                nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0x7A1u + (NkUiId)i), sends[i],
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7A8u, NK_UI_STR(SETTINGS_BADGE_PICTURES), NK_UI_TYPE_BODY,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7A9u,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_BADGE_HOST),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7AAu, NK_UI_STR(SETTINGS_CASUAL_MODE_ONLY), NK_UI_TYPE_BODY,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7ABu,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_CHEAT_AND_60FPS_LIMITS),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7ACu,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_UNSHARED_DATA),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7ADu,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_OPT_IN),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* consent_text */
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_AGREE, NK_UI_STR(SETTINGS_AGREE_AND_TURN_ON),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_AGREE);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_NOT_NOW, NK_UI_STR(SETTINGS_NOT_NOW), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_NOT_NOW);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN: {
        /* RetroAchievements' sign-in form (#1316). Username and Password each open the
           on-screen keyboard editor (a physical keyboard types there too); SIGN IN sends them
           once. The model carries the password's length only, never the password. */
        char stars[PLAYER_UI_RA_PASSWORD_MAX + 1u];
        const char *username = safe_text(model->achievements_username, "");
        const size_t star_count = model->achievements_password_chars < sizeof(stars) - 1u
                                      ? model->achievements_password_chars
                                      : sizeof(stars) - 1u;
        const bool ready = username[0] != '\0' && star_count > 0u &&
                           !model->achievements_sign_in_pending;
        memset(stars, '*', star_count);
        stars[star_count] = '\0';
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_RETROACHIEVEMENTS), theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_SIGN_IN), NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_IN_LEAD),
                        NK_UI_TYPE_BODY_S, theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            const WizardRow rows[2] = {
                {NK_UI_STR(SETTINGS_USERNAME), username[0] ? username : NK_UI_STR(SETTINGS_ENTER),
                 NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_IN_USERNAME_HINT)},
                {NK_UI_STR(SETTINGS_PASSWORD), star_count ? stars : NK_UI_STR(SETTINGS_ENTER),
                 NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_IN_PASSWORD_HINT)}
            };
            WizardColumn column = scr_wizard_column(ui, rows, 2u, inner - 32.0f, true);
            if (scr_wizard_value(ui, PLAYER_UI_ID_ACHIEVEMENTS_USERNAME, SET_ID_TEXT + 0x7C0u,
                                 rows[0].name, rows[0].value, rows[0].sentence, false,
                                 inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_USERNAME);
            }
            if (scr_wizard_value(ui, PLAYER_UI_ID_ACHIEVEMENTS_PASSWORD, SET_ID_TEXT + 0x7C4u,
                                 rows[1].name, rows[1].value, rows[1].sentence, false,
                                 inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_PASSWORD);
            }
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7C8u,
                            safe_text(model->achievements_status, NK_UI_STR(SETTINGS_SIGN_IN_TO_CONNECT)),
                            NK_UI_TYPE_BODY_S,
                            model->achievements_sign_in_pending ? theme->info : theme->muted);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x7C9u,
                            NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_IN_ACCOUNT_CREATION),
                            NK_UI_TYPE_BODY_S, theme->muted);
            nk_ui_end_container(ui);
        }
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN, NK_UI_STR(SETTINGS_SIGN_IN),
                                 ready ? NK_UI_BUTTON_PRIMARY
                                       : NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_DISABLED)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN_CANCEL, NK_UI_STR(SETTINGS_CANCEL), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_IN_CANCEL);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        memset(stars, 0, sizeof(stars));
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_OUT: {
        /* Sign out while unlocks are not sent yet (#5595): they are the account's and go with
           it, so the safe answer comes first. The count can reach 0 while the page is open. */
        char lead[160];
        if (model->achievements_unsent > 1u) {
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_OUT_LEAD_FORMAT),
                           (unsigned long)model->achievements_unsent);
        } else {
            (void)snprintf(lead, sizeof(lead), "%s",
                           model->achievements_unsent == 1u
                               ? NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_OUT_LEAD_ONE)
                               : NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_OUT_LEAD_NONE));
        }
        scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_RETROACHIEVEMENTS), theme->warning);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_OUT_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_frame_text(ui, lead), NK_UI_TYPE_BODY,
                        theme->muted);
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_STAY, NK_UI_STR(SETTINGS_STAY_SIGNED_IN),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_STAY);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ACHIEVEMENTS_SIGN_OUT, NK_UI_STR(SETTINGS_SIGN_OUT),
                                 NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_OUT_CONFIRM);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS: {
        /* The server picker: the shipped servers, the player's own, and with Online play on
           PPSSPP's list. Choosing one opens the consent card for it; nothing here connects. */
        size_t count = model->online_play_servers ? model->online_play_server_count : 0u;
        const char *server = safe_text(model->online_play_server, "");
        /* Where PPSSPP's list came from is said once, in its heading, not on each row. */
        const char *list_heading = model->online_play_list_live ? NK_UI_STR(SETTINGS_PPSSPPS_LIST)
                                                                : NK_UI_STR(SETTINGS_PPSSPPS_LIST_SHIPPED_COPY);
        /* The list's panel keeps little padding of its own: the list's, there for the focus
           ring, is the rest. */
        const float row_width = inner - 16.0f - ENHANCED_SCROLLBAR_ROOM -
                                2.0f * ENHANCED_LIST_PAD;
        NkUiLayout box_layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                            0.0f);
        NkUiStyle box_style = scr_flow_box_style(theme, theme->surface);
        const NkUiTextStyle eyebrow = nk_ui_type(NK_UI_TYPE_EYEBROW, 0u);
        const NkUiTextStyle heading = nk_ui_type(NK_UI_TYPE_TITLE, 0u);
        const NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
        const NkUiTextStyle host_line_style = nk_ui_type(NK_UI_TYPE_DATA, 0u);
        char port_label[48];
        bool shipped_beside = true;
        bool listed_beside = true;
        bool own_current;
        const char *own_name;
        bool any_listed = false;
        OnlinePlayRowLayout shipped;
        OnlinePlayRowLayout from_list;
        OnlinePlayRowLayout own;
        NkUiId order[PLAYER_UI_ONLINE_PLAY_SERVERS_MAX + 2u];
        size_t order_count = 0u;
        NkUiId up = 0u;
        NkUiId down = 0u;
        float own_width;
        float port_width;
        /* The list holds what the card leaves between the bars once the heading, the intro and
           its hint, the box's padding and Back are placed, so the card itself does not scroll;
           where that is less than two rows (a larger text size in a small window), the list
           takes its whole height and the card scrolls instead. */
        float list_room = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT -
                          2.0f * NK_UI_SPACE_4 - NK_UI_DIALOG_PAD_TOP - NK_UI_DIALOG_PAD_BOTTOM -
                          nk_ui_line_height(ui, &eyebrow) - nk_ui_line_height(ui, &heading) -
                          settings_enhanced_text_height(ui, SCR_ONLINE_PLAY_SERVERS_LEAD,
                                                        NK_UI_TYPE_BODY_S, inner) -
                          settings_enhanced_text_height(ui, SCR_ONLINE_PLAY_SERVERS_HINT,
                                                        NK_UI_TYPE_BODY_S, inner) -
                          4.0f * NK_UI_DIALOG_GAP - 12.0f - NK_UI_SPACE_1 -
                          nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT, &label) - 1.0f;
        const float list_least = 2.0f * ENHANCED_LIST_PAD +
                                 2.0f * settings_online_play_row_height(ui) +
                                 nk_ui_line_height(ui, &eyebrow);
        /* The warning that heads the card takes its lines from the list, never from Back. Where
           the list would be left with less than two rows, the warning is its first item. */
        const bool has_notice = model->notice != NULL && model->notice[0] != '\0';
        bool notice_listed = false;
        if (has_notice) {
            const float left = list_room - NK_UI_DIALOG_GAP -
                               settings_enhanced_text_height(ui, model->notice, NK_UI_TYPE_BODY_S,
                                                             inner);
            notice_listed = left < list_least && list_room >= list_least;
            if (!notice_listed) list_room = left;
        }
        if (list_room < list_least) list_room = 0.0f;
        if (count > PLAYER_UI_ONLINE_PLAY_SERVERS_MAX) count = PLAYER_UI_ONLINE_PLAY_SERVERS_MAX;
        own_current = model->online_play && server[0] != '\0';
        for (size_t i = 0u; i < count; ++i) {
            const PlayerUiOnlineServer *row = &model->online_play_servers[i];
            const char *host = safe_text(row->host, "");
            if (row->listed && !model->online_play) continue;
            if (strcmp(host, server) == 0) own_current = false;
            if (row->listed) {
                any_listed = true;
                listed_beside = listed_beside &&
                                settings_online_play_fits_beside(
                                    ui, safe_text(row->name, ""),
                                    settings_online_play_host_line(ui, row), NULL,
                                    model->online_play && strcmp(host, server) == 0, row_width);
            } else {
                shipped_beside = shipped_beside &&
                                 settings_online_play_fits_beside(
                                     ui, safe_text(row->name, ""), host, NULL,
                                     model->online_play && strcmp(host, server) == 0, row_width);
            }
        }
        for (int pass = 0; pass < 2; ++pass) {
            for (size_t i = 0u; i < count; ++i) {
                if (model->online_play_servers[i].listed != (pass == 1)) continue;
                if (pass == 1 && !model->online_play) continue;
                order[order_count++] = (NkUiId)(PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + i);
            }
            /* Port offset follows the own row in the walk, beside it or under it (#5052):
               with the own row's neighbours, Up and Down passed it by, and under the row
               Left and Right do not reach it. */
            if (pass == 0) {
                order[order_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
                order[order_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT;
            }
        }
        shipped = settings_online_play_layout(ui, shipped_beside, NULL, row_width);
        from_list = settings_online_play_layout(ui, listed_beside, NULL, row_width);
        (void)snprintf(port_label, sizeof(port_label), NK_UI_STR(SETTINGS_PORT_OFFSET_FORMAT),
                       safe_text(model->online_play_port_offset, "10000"));
        port_width = nk_ui_button_width(ui, port_label, 0u);
        own_width = row_width - NK_UI_SPACE_3 - port_width;
        /* The own row is "Other server" whether it is empty, holds a server typed in, or holds a
           consented server no shown list names (a list entry while the list is not loaded: it
           lasts one session); Current alone says it is the one in use (owner, 2026-11-20). */
        own_name = NK_UI_STR(SETTINGS_OTHER_SERVER);
        /* The port offset beside the own server's row while that leaves the row half the
           width and its host whole on one line, else under it: a long typed host (up to 127
           characters) takes the whole width, so the row stays short enough for the list. */
        if (own_width < 0.5f * row_width ||
            2.0f * NK_UI_SPACE_3 + NK_UI_SPACE_3 +
                    ceilf(nk_ui_text_width(ui, own_current ? server : SCR_ONLINE_PLAY_OWN_FORMAT,
                                           &host_line_style)) +
                    settings_online_play_chips_width(ui, NULL, own_current) >
                own_width) {
            own_width = row_width;
        }
        own = settings_online_play_layout(
            ui, settings_online_play_fits_beside(ui, own_name,
                                                 own_current ? server : SCR_ONLINE_PLAY_OWN_FORMAT,
                                                 NULL, own_current, own_width),
            NULL, own_width);
        box_layout.padding_top = box_layout.padding_bottom = 6.0f;
        box_layout.padding_left = box_layout.padding_right = 8.0f;
        settings_online_play_reveal_row(ui, count);
        {
            NkUiId items[PLAYER_UI_ONLINE_PLAY_SERVERS_MAX + 13u];
            size_t item_count = 0u;
            items[item_count++] = SET_ID_ONLINE_PLAY_OWN_LINE;
            if (notice_listed) items[item_count++] = SET_ID_TEXT + 0x9F0u;
            if (model->online_play) {
                items[item_count++] = SET_ID_ONLINE_PLAY_HEADING + 2u;
                items[item_count++] = SET_ID_TEXT + 0x7F4u;
                if (any_listed) items[item_count++] = SET_ID_TEXT + 0x7F5u;
            } else {
                items[item_count++] = SET_ID_ONLINE_PLAY_OFF_LINE;
            }
            for (size_t i = 0u; i < order_count; ++i) {
                if (order[i] != PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER &&
                    order[i] != PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT) {
                    items[item_count++] = order[i];
                }
            }
            settings_online_play_snap(ui, items, item_count);
        }
        if (has_notice && !notice_listed) {
            const NkUiTextStyle notice = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
            nk_ui_text(ui, SET_ID_TEXT + 0x9F0u,
                       nk_ui_text_break(ui, model->notice, &notice, inner), &notice);
        }
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_ONLINE_PLAY), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_CHOOSE_A_SERVER), NK_UI_TYPE_TITLE, theme->paper);
        /* The intro, and its hint on a line of its own under it, in one block. */
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        SCR_ONLINE_PLAY_SERVERS_LEAD "\n" SCR_ONLINE_PLAY_SERVERS_HINT,
                        NK_UI_TYPE_BODY_S, theme->muted);
        if (nk_ui_begin_container(ui, SET_ID_ONLINE_PLAY_BOX, &box_layout, &box_style)) {
            NkUiLayout list_row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              0.0f);
            NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
            list.padding_left = list.padding_right = ENHANCED_LIST_PAD;
            list.padding_top = list.padding_bottom = ENHANCED_LIST_PAD;
            if (list_room > 0.0f) {
                list.height.max = list_room;
                list.scroll = true;
            }
            if (nk_ui_begin_container(ui, SET_ID_ONLINE_PLAY_LIST_ROW, &list_row, NULL)) {
                if (nk_ui_begin_container(ui, SET_ID_ONLINE_PLAY_LIST, &list, NULL)) {
                    bool first_in_section = true;
                    if (notice_listed) {
                        const NkUiTextStyle notice = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
                        settings_online_play_text(ui, SET_ID_TEXT + 0x9F0u,
                                                  nk_ui_text_break(ui, model->notice, &notice,
                                                                   row_width - 2.0f * NK_UI_SPACE_3),
                                                  NK_UI_TYPE_BODY_S, theme->warning, 0.0f,
                                                  ONLINE_PLAY_HEADING_GAP);
                    }
                    /* No row carries a tag that every row near it would carry too: the
                       shipped servers come first, with no heading or chip, and PPSSPP's list
                       says once, in its heading, where it came from. Only Current marks a row. */
                    for (int pass = 0; pass < 2; ++pass) {
                        /* The shipped servers first; PPSSPP's list after the own server. */
                        if (pass == 1) {
                            if (!model->online_play) break;
                            const bool has_status = model->online_play_list_status &&
                                                    model->online_play_list_status[0] != '\0';
                            /* A new section: the launcher's gap between blocks (16 px,
                               docs/PLAYER_UI_DESIGN.md) above the heading, and its 8 px
                               heading-to-text gap under it; whichever line the first row
                               follows keeps 8 px, clear of the row's 6 px focus ring (owner
                               look note, 2026-11-20). */
                            settings_online_play_text(ui, SET_ID_ONLINE_PLAY_HEADING + 2u,
                                                      list_heading, NK_UI_TYPE_EYEBROW,
                                                      theme->muted, ONLINE_PLAY_SECTION_GAP,
                                                      ONLINE_PLAY_HEADING_GAP);
                            if (has_status) {
                                settings_online_play_text(ui, SET_ID_TEXT + 0x7F4u,
                                                          model->online_play_list_status,
                                                          NK_UI_TYPE_BODY_S, theme->muted, 0.0f,
                                                          ONLINE_PLAY_HEADING_GAP);
                            }
                            first_in_section = true;
                        }
                        for (size_t i = 0u; i < count; ++i) {
                            const PlayerUiOnlineServer *row = &model->online_play_servers[i];
                            const char *host = safe_text(row->host, "");
                            const NkUiId id = (NkUiId)(PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE + i);
                            if (row->listed != (pass == 1)) continue;
                            if (!first_in_section) {
                                nk_ui_divider(ui, (NkUiId)(SET_ID_TEXT + 0x800u + 8u * (NkUiId)i),
                                              true);
                            }
                            first_in_section = false;
                            settings_online_play_links(order, order_count, id, &up, &down);
                            if (settings_online_play_row(
                                    ui, id, safe_text(row->name, ""),
                                    settings_online_play_host_line(ui, row), NULL, NULL,
                                    model->online_play && strcmp(host, server) == 0, row_width,
                                    pass == 1 ? from_list : shipped, up, down)) {
                                *result = settings_op(PLAYER_UI_SETTINGS_PICK_ONLINE_PLAY_SERVER);
                                result->choice_index = (int)i;
                            }
                        }
                        if (pass == 0) {
                            NkUiLayout own_line = layout_make(
                                own_width < row_width ? NK_UI_LAYOUT_ROW : NK_UI_LAYOUT_COLUMN,
                                sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
                            own_line.align_y = NK_UI_ALIGN_CENTER;
                            /* No heading: the row is named Other server already, and its note
                               is its second line, inside the row and its focus ring. */
                            nk_ui_divider(ui, SET_ID_ONLINE_PLAY_OWN_DIVIDER, true);
                            settings_online_play_links(order, order_count,
                                                       PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER,
                                                       &up, &down);
                            if (nk_ui_begin_container(ui, SET_ID_ONLINE_PLAY_OWN_LINE, &own_line,
                                                      NULL)) {
                                if (settings_online_play_row(
                                        ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER, own_name,
                                        own_current ? server : SCR_ONLINE_PLAY_OWN_FORMAT,
                                        SCR_ONLINE_PLAY_OWN_SENTENCE, NULL, own_current,
                                        own_width, own, up, down)) {
                                    *result = settings_op(PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_SERVER);
                                }
                                settings_online_play_links(order, order_count,
                                                           PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT,
                                                           &up, &down);
                                if (settings_online_play_port(ui, port_label, up, down)) {
                                    *result = settings_op(PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT);
                                }
                                nk_ui_end_container(ui);
                            }
                        }
                    }
                    if (model->online_play && any_listed) {
                        /* Clear of the last row's focus ring. */
                        settings_online_play_text(ui, SET_ID_TEXT + 0x7F5u,
                                                  SCR_ONLINE_PLAY_RELAY_ONLY_CAPTION,
                                                  NK_UI_TYPE_CAPTION, theme->muted,
                                                  NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH +
                                                      NK_UI_FOCUS_RING_EDGE,
                                                  0.0f);
                    } else if (!model->online_play) {
                        settings_online_play_text(ui, SET_ID_ONLINE_PLAY_OFF_LINE,
                                                  SCR_ONLINE_PLAY_LIST_OFF_LINE, NK_UI_TYPE_CAPTION,
                                                  theme->muted, NK_UI_SPACE_2, 0.0f);
                    }
                    nk_ui_end_container(ui);
                }
                settings_enhanced_scrollbar(ui, SET_ID_ONLINE_PLAY_TRACK, SET_ID_ONLINE_PLAY_LIST);
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                /* Up from Back enters the list at its end, scrolled out of view or not. */
                if (nk_ui_button_between(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                         NK_UI_BUTTON_PRIMARY,
                                         order_count > 0u ? order[order_count - 1u] : 0u, 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                /* The list downloads only with Online play on. */
                if (model->online_play &&
                    nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_REFRESH, NK_UI_STR(SETTINGS_REFRESH_LIST),
                                 model->online_play_list_busy ? NK_UI_BUTTON_BUSY : 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_REFRESH_ONLINE_PLAY_SERVERS);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ACCESSIBILITY:
        settings_accessibility(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_SAVES: {
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(TITLE_SAVES), NK_UI_TYPE_TITLE, theme->paper);
        NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
        nk_ui_text(ui, FLOW_ID_LEAD, nk_ui_text_break(ui, safe_text(model->move_summary, ""),
                                                      &body, inner), &body);
        const bool show = player_ui_host_is_pc(model->host) && model->sync_folder;
        const bool idle = show && !model->sync_running;
        const bool on = idle && *model->sync_folder;
        const NkSyncPlan *p = model->sync_conflict;
        const bool choose = on && p && p->action == NK_SYNC_CONFLICT;
        if (!model->move_question && show) {
            nk_ui_eyebrow(ui, SET_ID_TEXT + 0x800u, NK_UI_STR(SYNC_TITLE));
            nk_ui_text_role(ui, SET_ID_TEXT + 0x801u, NK_UI_STR(SYNC_ENCRYPTED),
                            NK_UI_TYPE_BODY_S, theme->muted);
            char line[NK_MAX_PATH + NK_SYNC_LABEL + 8];
            snprintf(line, sizeof(line), "%s  %s", model->sync_device, model->sync_folder);
            nk_ui_text(ui, SET_ID_TEXT + 0x802u,
                       nk_ui_text_break(ui, nk_ui_frame_text(ui, line), &body, inner), &body);
            if (*model->sync_status)
                nk_ui_text_role(ui, SET_ID_TEXT + 0x803u, model->sync_status,
                                NK_UI_TYPE_BODY_S, theme->warning);
            if (choose) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x804u, p->save, NK_UI_TYPE_BODY, theme->paper);
                for (unsigned i = 0; i < 2; ++i) {
                    const NkSyncVersion *v = i ? &p->there : &p->here;
                    time_t t = (time_t)v->date;
                    struct tm *utc = gmtime(&t);
                    char date[32] = "?";
                    if (utc) strftime(date, sizeof(date), "%Y-%m-%d %H:%M UTC", utc);
                    snprintf(line, sizeof(line), "%s  %s  %s  %s",
                             i || p->folder_pair ? v->device : NK_UI_STR(SYNC_LOCAL), date, v->title, v->detail);
                    nk_ui_text(ui, SET_ID_TEXT + 0x805u + i,
                               nk_ui_text_break(ui, nk_ui_frame_text(ui, line), &body, inner), &body);
                }
            }
        } else if (model->host == NK_HOST_ANDROID)
            nk_ui_text_role(ui, SET_ID_TEXT + 0x800u, NK_UI_STR(SYNC_ANDROID),
                            NK_UI_TYPE_BODY_S, theme->muted);
        if (model->move_question)
            nk_ui_text_role(ui, FLOW_ID_NOTICE, model->move_question, NK_UI_TYPE_BODY, theme->warning);
        const struct {
            NkUiId id;
            const char *label;
            PlayerUiSettingsOp op;
            bool show;
        } buttons[] = {
            {PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), PLAYER_UI_SETTINGS_BACK, true},
            {PLAYER_UI_ID_SYNC_PICK, NK_UI_STR(SYNC_PICK), PLAYER_UI_SETTINGS_SYNC_PICK, idle},
            {PLAYER_UI_ID_SYNC_OFF, NK_UI_STR(SYNC_OFF), PLAYER_UI_SETTINGS_SYNC_OFF, show && *model->sync_folder},
            {PLAYER_UI_ID_SYNC_NOW, NK_UI_STR(SYNC_NOW), PLAYER_UI_SETTINGS_SYNC_NOW, on},
            {PLAYER_UI_ID_SYNC_HERE, choose && p->folder_pair ? NK_UI_STR(SYNC_FIRST) : NK_UI_STR(SYNC_HERE),
             PLAYER_UI_SETTINGS_SYNC_HERE, choose},
            {PLAYER_UI_ID_SYNC_THERE, choose && p->folder_pair ? NK_UI_STR(SYNC_SECOND) : NK_UI_STR(SYNC_THERE),
             PLAYER_UI_SETTINGS_SYNC_THERE, choose},
            {PLAYER_UI_ID_SYNC_CANCEL, NK_UI_STR(SYNC_CANCEL), PLAYER_UI_SETTINGS_SYNC_CANCEL, show && !idle},
            {PLAYER_UI_ID_SYNC_DEVICE, NK_UI_STR(SYNC_DEVICE), PLAYER_UI_SETTINGS_SYNC_DEVICE, idle},
            {PLAYER_UI_ID_SETTINGS_MOVE_CONFIRM, model->move_confirm, PLAYER_UI_SETTINGS_MOVE_CONFIRM, true},
            {PLAYER_UI_ID_SETTINGS_MOVE_NEXT, NK_UI_STR(LIBRARY_NEXT), PLAYER_UI_SETTINGS_MOVE_NEXT, model->move_next},
            {PLAYER_UI_ID_SETTINGS_MOVE_USE, NK_UI_STR(SETTINGS_MOVE_USE), PLAYER_UI_SETTINGS_MOVE_USE, model->move_use},
            {PLAYER_UI_ID_SETTINGS_MOVE_RESTART, NK_UI_STR(SETTINGS_MOVE_RESTART), PLAYER_UI_SETTINGS_MOVE_RESTART, model->move_restart},
            {PLAYER_UI_ID_SETTINGS_MOVE_REMOVE, NK_UI_STR(SETTINGS_MOVE_REMOVE), PLAYER_UI_SETTINGS_MOVE_REMOVE, model->move_remove}
        };
        if (!scr_flow_foot(ui)) break;
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); ++i) {
                bool confirm = buttons[i].op == PLAYER_UI_SETTINGS_MOVE_CONFIRM;
                if (!buttons[i].show || (i && confirm != (model->move_question != NULL))) continue;
                uint32_t flags = confirm ? NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL : 0u;
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, buttons[i].label, flags));
                if (nk_ui_button(ui, buttons[i].id, buttons[i].label, flags))
                    *result = settings_op(buttons[i].op);
            }
            nk_ui_flow_end(ui, &flow);
        }
        nk_ui_end_container(ui);
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_PERFORMANCE:
        settings_performance(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_ACE:
        settings_ace(ui, model, inner, height, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_NOTICES: {
        static const struct {
            NkUiId id;
            const char *label;
            PlayerUiSettingsOp op;
        } docs[PLAYER_UI_LICENSE_DOC_COUNT] = {
            {PLAYER_UI_ID_SETTINGS_DOC_LICENSE, NK_UI_STR(SETTINGS_DOC_LICENCE),
             PLAYER_UI_SETTINGS_OPEN_DOC_LICENSE},
            {PLAYER_UI_ID_SETTINGS_DOC_NOTICE, NK_UI_STR(SETTINGS_DOC_NOTICES),
             PLAYER_UI_SETTINGS_OPEN_DOC_NOTICE},
            {PLAYER_UI_ID_SETTINGS_DOC_CREDITS, NK_UI_STR(SETTINGS_DOC_CREDITS),
             PLAYER_UI_SETTINGS_OPEN_DOC_CREDITS}
        };
        /* No build tools are downloaded on Android, so the page is only the app's own notices. */
        const bool pc = player_ui_host_is_pc(model->host);
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND,
                         pc ? NK_UI_STR(SETTINGS_THIRD_PARTY_NOTICES) : NK_UI_STR(SETTINGS_SECTION),
                         theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE,
                        pc ? NK_UI_STR(SETTINGS_BUILD_TOOLS_AND_THEIR_LICENCES)
                           : NK_UI_STR(SETTINGS_THIRD_PARTY_NOTICES), NK_UI_TYPE_TITLE, theme->paper);
        if (pc && scr_wizard_box_begin(ui, 0u)) {
            NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
            for (size_t i = 0u; i < model->tool_count && i < PLAYER_UI_SETTINGS_TOOLS; ++i) {
                nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0xA0u + (NkUiId)i),
                           nk_ui_text_clamp(ui, safe_text(model->tools[i], ""), &data,
                                            inner - 32.0f, 1), &data);
            }
            if (model->tools_incomplete || model->tool_count == 0u) {
                const char *message = NK_UI_STR(SETTINGS_NOTICES_NO_DOWNLOADED_TOOLS);
                if (model->tools_incomplete)
                    message = model->host == NK_HOST_WINDOWS ? NK_UI_STR(SETTINGS_NOTICES_TOOLS_INCOMPLETE_NEXT_BUILD)
                                                             : NK_UI_STR(SETTINGS_NOTICES_SYSTEM_TOOLS);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x9Fu, message, NK_UI_TYPE_BODY_S, theme->muted);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_NOTICES_LICENCE_SUMMARY),
                        NK_UI_TYPE_CAPTION, theme->muted);
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            NkUiFlowRow flow;
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
                nk_ui_flow_item(ui, &flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                if (model->tool_count > 0u) {
                    nk_ui_flow_item(ui, &flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_OPEN_LICENCE_TEXTS), 0u));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_LICENSE_TEXTS,
                                     NK_UI_STR(SETTINGS_OPEN_LICENCE_TEXTS), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS);
                    }
                }
                for (size_t i = 0u; i < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++i) {
                    if (!model->bundled_license_docs[i]) continue;
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, docs[i].label, 0u));
                    if (nk_ui_button(ui, docs[i].id, docs[i].label, 0u)) {
                        *result = settings_op(docs[i].op);
                    }
                }
                nk_ui_flow_end(ui, &flow);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC: {
        const NkUiId doc_row_id = SET_ID(0x002000u);
        const NkUiId doc_box_id = SET_ID(0x002001u);
        const NkUiId doc_track_id = SET_ID(0x002002u);
        const NkUiId doc_top_spacer = SET_ID(0x002003u);
        const NkUiId doc_bot_spacer = SET_ID(0x002004u);
        const NkUiId doc_lines_base = SET_ID(0x002100u);
        const char *title = model->license_doc_kind == PLAYER_UI_LICENSE_DOC_NOTICE
            ? NK_UI_STR(SETTINGS_DOC_NOTICES)
            : model->license_doc_kind == PLAYER_UI_LICENSE_DOC_CREDITS
                ? NK_UI_STR(SETTINGS_DOC_CREDITS)
                : NK_UI_STR(SETTINGS_DOC_LICENCE);
        NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        float text_width = inner - NK_UI_SPACE_2 - ENHANCED_SCROLLBAR_ROOM - 28.0f -
                           2.0f * style.border_width;
        float line_h;
        float box_h;
        float end;
        float offset = 0.0f;
        NkUiScrollState scroll;
        NkUiNavDir page_dir;
        SettingsLicenseDocCache *cache;
        size_t total_rows = 0u;
        size_t first;
        size_t last;
        if (text_width < 64.0f) text_width = 64.0f;
        data.line_height = 18.0f;
        line_h = nk_ui_line_height(ui, &data);
        box_h = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT - 220.0f;
        if (box_h < 6.0f * line_h) box_h = 6.0f * line_h;
        if (box_h > 460.0f) box_h = 460.0f;
        cache = settings_license_doc_cache_get(ui, model, &data, text_width, line_h);
        if (cache == NULL) break;
        total_rows = cache->row_count;
        end = cache->total_height > box_h ? cache->total_height - box_h : 0.0f;
        const bool known = nk_ui_scroll_state(ui, doc_box_id, &scroll);
        if (known) offset = scroll.offset;
        while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page_dir)) {
            if (!known) continue; /* pressed before the document showed: it opens at its start */
            offset += page_dir == NK_UI_DIR_RIGHT ? box_h - line_h : line_h - box_h;
            if (offset > end) offset = end;
            if (offset < 0.0f) offset = 0.0f;
            nk_ui_scroll_to(ui, doc_box_id, offset);
        }
        if (nk_ui_scroll_state(ui, doc_box_id, &scroll)) offset = scroll.offset;
        if (offset < 0.0f) offset = 0.0f;
        if (offset > end) offset = end;
        first = (size_t)(offset / line_h);
        last = (size_t)ceilf((offset + box_h) / line_h) + 1u;
        if (first > total_rows) first = total_rows;
        if (last > total_rows) last = total_rows;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_THIRD_PARTY_NOTICES), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, title, NK_UI_TYPE_TITLE, theme->paper);
        {
            NkUiLayout pair = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_2);
            if (nk_ui_begin_container(ui, doc_row_id, &pair, NULL)) {
                NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                             sizing_fixed(box_h + 20.0f), 0.0f);
                box.padding_top = box.padding_bottom = 10.0f;
                box.padding_left = box.padding_right = 14.0f;
                box.scroll = true;
                if (nk_ui_begin_container(ui, doc_box_id, &box, &style)) {
                    nk_ui_spacer(ui, doc_top_spacer, sizing_fixed(1.0f),
                                 sizing_fixed((float)first * line_h));
                    for (size_t row_idx = first; row_idx < last; ++row_idx) {
                        const SettingsLicenseDocRow *row = &cache->rows[row_idx];
                        const char *line = model->license_doc_lines[row->line_index];
                        char row_buf[2048];
                        size_t copy_len = row->length < sizeof(row_buf) - 1u
                            ? (size_t)row->length : sizeof(row_buf) - 1u;
                        if (line == NULL || copy_len == 0u) {
                            nk_ui_text(ui, (NkUiId)(doc_lines_base + (NkUiId)row_idx), " ",
                                       &data);
                        } else {
                            memcpy(row_buf, line + row->offset, copy_len);
                            row_buf[copy_len] = '\0';
                            nk_ui_text(ui, (NkUiId)(doc_lines_base + (NkUiId)row_idx),
                                       row_buf, &data);
                        }
                    }
                    nk_ui_spacer(ui, doc_bot_spacer, sizing_fixed(1.0f),
                                 sizing_fixed((float)(total_rows - last) * line_h));
                    nk_ui_end_container(ui);
                }
                settings_enhanced_scrollbar(ui, doc_track_id, doc_box_id);
                nk_ui_end_container(ui);
            }
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE:
        /* #1306: the shared library switch, its clear button and tool removal. */
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_BUILD_TOOLS_AND_CACHE), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_BUILD_CACHE_LEAD),
                        NK_UI_TYPE_BODY_S, theme->muted);
        if (scr_wizard_box_begin(ui, 0u)) {
            const WizardRow rows[] = {
                {NK_UI_STR(SETTINGS_SHARE_LIBRARIES), settings_on_off(model->share_system_libraries),
                 NK_UI_STR(SETTINGS_BUILD_CACHE_SHARE_LIBRARIES_EXPLANATION)},
                {NK_UI_STR(SETTINGS_BUILD_WHEN_ADDED), settings_on_off(model->build_when_added),
                 NK_UI_STR(SETTINGS_BUILD_WHEN_ADDED_EXPLANATION)},
                {NK_UI_STR(SETTINGS_BUILD_SPEED), safe_text(model->build_speed, NK_UI_STR(SETTINGS_BALANCED)),
                 safe_text(model->build_speed_sentence, "")}
            };
            /* The buttons line up on one column at every text size. */
            WizardColumn column = scr_wizard_column(ui, rows, sizeof(rows) / sizeof(rows[0]),
                                                    inner - 32.0f, false);
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES, SET_ID_TEXT + 0xC0u,
                              rows[0].name, rows[0].sentence,
                              model->share_system_libraries, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_SHARE_LIBRARIES);
            }
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_BUILD_WHEN_ADDED, SET_ID_TEXT + 0xD8u,
                              rows[1].name, rows[1].sentence,
                              model->build_when_added, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_BUILD_WHEN_ADDED);
            }
            /* How much of the PC a game build takes: Background keeps a game smooth. Up and
               Down then walk the three buttons at the right edge in reading order, down to
               Back and up again (#4764). */
            WizardColumn speed_column = column;
            speed_column.down = PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES;
            if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_BUILD_SPEED, SET_ID_TEXT + 0xC4u,
                                 rows[2].name, rows[2].value, rows[2].sentence, false,
                                 inner - 32.0f, &speed_column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_BUILD_SPEED);
            }
            nk_ui_focus_changes(ui, PLAYER_UI_ID_SETTINGS_BUILD_SPEED);
            if (settings_storage_row(ui, SET_ID_TEXT + 0xC8u, PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES,
                                     NK_UI_STR(SETTINGS_SHARED_CACHE_SIZE_FORMAT),
                                     model->shared_cache_size, NK_UI_STR(SETTINGS_CLEAR_SHARED_LIBRARY_CACHE),
                                     NK_UI_BUTTON_FINAL, PLAYER_UI_ID_SETTINGS_BUILD_SPEED,
                                     PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS,
                                     model->build_stopping, inner - 32.0f)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES);
            }
            if (settings_storage_row(ui, SET_ID_TEXT + 0xCDu, PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS,
                                     NK_UI_STR(SETTINGS_TOOLS_SIZE_FORMAT),
                                     model->tools_size, NK_UI_STR(SETTINGS_REMOVE_BUILD_TOOLS), 0u,
                                     PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES,
                                     model->go_offline ? PLAYER_UI_ID_SETTINGS_BACK
                                                       : PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART,
                                     NULL, 0.0f)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_REMOVE_TOOLS);
            }
            if (settings_storage_row(ui, SET_ID_TEXT + 0xD0u, PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART,
                                     NK_UI_STR(SETTINGS_COVER_ART_CACHE_SIZE_FORMAT),
                                     model->cover_art_cache_size, NK_UI_STR(SETTINGS_REFRESH_COVER_ART),
                                     model->go_offline ? NK_UI_BUTTON_DISABLED : 0u,
                                     PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS,
                                     PLAYER_UI_ID_SETTINGS_BACK, NULL, 0.0f)) {
                *result = settings_op(PLAYER_UI_SETTINGS_REFRESH_COVER_ART);
            }
            if (model->notice != NULL && model->notice[0] != '\0') {
                /* Shown whole, never cut: after Remove build tools on a moved tools folder the
                   notice ends with the folder they are still in (#4562), the part the player
                   acts on. A path wider than the card breaks across lines (nk_ui_text_break),
                   and the card scrolls where the notice makes it taller than the window. */
                NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
                nk_ui_text(ui, SET_ID_TEXT + 0xCCu,
                           nk_ui_text_break(ui, model->notice, &text, inner - 32.0f), &text);
            }
            nk_ui_end_container(ui);
        }
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button_between(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                         NK_UI_BUTTON_PRIMARY,
                                         model->go_offline ? PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS
                                                           : PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART,
                                         0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    case PLAYER_UI_SETTINGS_PAGE_UPDATES:
        settings_updates(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT:
        settings_problem_report(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_FONTS: {
        const bool pc = player_ui_host_is_pc(model->host);
        const bool all_own = model->font_own_count >= NK_FONT_PSP_FONT_COUNT;
        char summary[128];
        char source[NK_MAX_TITLE_LEN + 128];
        NkUiTextStyle source_text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
        NkUiLayout front = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                       NK_UI_SPACE_3);
        if (all_own) {
            snprintf(summary, sizeof(summary), "%s", NK_UI_STR(SETTINGS_PSP_FONTS_OWN));
        } else if (model->font_own_count > 0) {
            snprintf(summary, sizeof(summary), NK_UI_STR(SETTINGS_PSP_FONTS_MIXED),
                     model->font_own_count, NK_FONT_PSP_FONT_COUNT);
        } else {
            snprintf(summary, sizeof(summary), "%s", NK_UI_STR(SETTINGS_PSP_FONTS_STAND_INS));
        }
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_PSP_FONTS), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, SET_ID_TEXT + 0xDDu, summary, NK_UI_TYPE_BODY_S,
                        all_own ? theme->ready : theme->warning);
        if (!all_own) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x21Au, NK_UI_STR(SETTINGS_PSP_FONTS_DIFFERENCES),
                            NK_UI_TYPE_BODY_S, theme->muted);
        }
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_PSP_FONTS_EXPERIMENTAL),
                        NK_UI_TYPE_BODY_S, theme->muted);
        if (model->font_disc_title) {
            snprintf(source, sizeof(source), NK_UI_STR(SETTINGS_PSP_FONTS_DISC_FORMAT),
                     model->font_disc_title);
        } else {
            snprintf(source, sizeof(source), "%s", NK_UI_STR(SETTINGS_PSP_FONTS_SELECT_DISC));
        }
        nk_ui_text(ui, SET_ID_TEXT + 0x214u, nk_ui_text_break(ui, source, &source_text, inner),
                   &source_text);
        if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x215u, &front, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_IMPORT_DISC_FONTS,
                             NK_UI_STR(SETTINGS_PSP_FONTS_FROM_DISC),
                             model->font_disc_title ? NK_UI_BUTTON_PRIMARY : NK_UI_BUTTON_DISABLED)) {
                *result = settings_op(PLAYER_UI_SETTINGS_IMPORT_DISC_FONTS);
            }
            nk_ui_end_container(ui);
        }
        if (model->font_message != NULL && model->font_message[0] != '\0') {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION,
                                            note_rgba(theme, model->font_message_kind));
            nk_ui_text(ui, SET_ID_TEXT + 0xDCu,
                       nk_ui_text_break(ui, model->font_message, &text, inner), &text);
        }
        if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x216u, &front, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_FONT_DETAILS,
                             model->font_details ? NK_UI_STR(SETTINGS_PSP_FONTS_HIDE_DETAILS)
                                                 : NK_UI_STR(SETTINGS_PSP_FONTS_SHOW_DETAILS),
                             NK_UI_BUTTON_NOT_DEFAULT)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_FONT_DETAILS);
            }
            nk_ui_end_container(ui);
        }
        if (model->font_details && scr_wizard_box_begin(ui, 0u)) {
            for (size_t item = 0; item < model->font_line_count && item < NK_FONT_PSP_FONT_COUNT;
                 ++item) {
                char filename[16];
                char line[NK_FONT_TEXT_MAX + 20];
                NkUiTextStyle font = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                if (item == 0u) {
                    snprintf(filename, sizeof(filename), "%s", NK_UI_STR(SETTINGS_PSP_FONT_FILE_JAPANESE));
                } else if (item == NK_FONT_PSP_FONT_COUNT - 1u) {
                    snprintf(filename, sizeof(filename), "%s", NK_UI_STR(SETTINGS_PSP_FONT_FILE_KOREAN));
                } else {
                    snprintf(filename, sizeof(filename), NK_UI_STR(SETTINGS_PSP_FONT_FILE_LATIN_FORMAT),
                             (unsigned)(item - 1u));
                }
                snprintf(line, sizeof(line), "%s  %s", filename,
                         safe_text(model->font_lines[item], ""));
                nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0xE0u + (NkUiId)item),
                           nk_ui_text_break(ui, line, &font, inner - 32.0f), &font);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0x217u, NK_UI_STR(SETTINGS_PSP_FONTS_OTHER_WAYS),
                        NK_UI_TYPE_LABEL, theme->paper);
        nk_ui_text_role(ui, SET_ID_TEXT + 0x218u,
                        pc ? NK_UI_STR(SETTINGS_PSP_FONTS_OTHER_PC)
                           : NK_UI_STR(SETTINGS_PSP_FONTS_OTHER_DEVICE),
                        NK_UI_TYPE_BODY_S, theme->muted);
        if (!scr_flow_foot(ui)) break;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &front, NULL)) {
            if (pc && nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_PSP_FONTS,
                                   NK_UI_STR(SETTINGS_GET_FONTS_FROM_MY_PSP),
                                   model->font_disc_title ? 0u : NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_PSP_FONTS);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_IMPORT_FONTS,
                             NK_UI_STR(SETTINGS_CHOOSE_FONT_FILES),
                             pc || model->font_disc_title ? 0u : NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_IMPORT_FONTS);
            }
            nk_ui_end_container(ui);
        }
        if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x219u, &front, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_REMOVE_FONTS,
                             NK_UI_STR(SETTINGS_REMOVE_IMPORTED_FONTS),
                             NK_UI_BUTTON_DANGER |
                                 (model->font_imports_present ? 0u : NK_UI_BUTTON_DISABLED))) {
                *result = settings_op(PLAYER_UI_SETTINGS_REMOVE_FONTS);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_REMOVE_FONTS: {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_REMOVE_IMPORTED_FONTS),
                         theme->warning);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_REMOVE_FONTS_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_REMOVE_FONTS_LEAD),
                        NK_UI_TYPE_BODY, theme->muted);
        if (!scr_flow_foot(ui)) break;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_CANCEL),
                             NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_KEEP_FONTS);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONFIRM_REMOVE,
                             NK_UI_STR(SETTINGS_REMOVE_FONTS),
                             NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CONFIRM_REMOVE_FONTS);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_FACTORY_RESET:
        /* Factory reset: back to a first run, with the user data moved aside
           (player_app_factory_reset), or deleted after the second question. */
        scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_FACTORY_RESET), theme->warning);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_FACTORY_RESET_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_FACTORY_RESET_LEAD),
                        NK_UI_TYPE_BODY, theme->muted);
        if (scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x200u,
                            model->reset_folder_count > 0u
                                ? NK_UI_STR(SETTINGS_FACTORY_RESET_BACKUP_FOLDERS)
                                : NK_UI_STR(SETTINGS_FACTORY_RESET_NO_USER_DATA),
                            NK_UI_TYPE_BODY_S, theme->muted);
            settings_reset_folders(ui, model, inner);
            if (model->reset_folder_count > 0u) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x20Fu,
                                NK_UI_STR(SETTINGS_FACTORY_RESET_UNDO),
                                NK_UI_TYPE_CAPTION, theme->muted);
            }
            nk_ui_end_container(ui);
        }
        if (model->build_stopping != NULL || model->reset_waiting) {
            nk_ui_text_role(ui, FLOW_ID_NOTICE,
                            model->build_stopping != NULL
                                ? model->build_stopping
                                : NK_UI_STR(SETTINGS_FACTORY_RESET_WAITING),
                            NK_UI_TYPE_BODY_S, theme->warning);
        }
        if (scr_flow_foot(ui)) {
            static const struct {
                NkUiId id;
                const char *label;
                uint32_t flags;
                PlayerUiSettingsOp op;
            } actions[] = {
                {PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_KEEP_EVERYTHING),
                 NK_UI_BUTTON_PRIMARY, PLAYER_UI_SETTINGS_BACK},
                {PLAYER_UI_ID_SETTINGS_CONFIRM_RESET, NK_UI_STR(SETTINGS_FACTORY_RESET_BACKUP),
                 NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL, PLAYER_UI_SETTINGS_FACTORY_RESET},
                {PLAYER_UI_ID_SETTINGS_FACTORY_DELETE, NK_UI_STR(SETTINGS_FACTORY_DELETE_OPEN),
                 NK_UI_BUTTON_DANGER, PLAYER_UI_SETTINGS_OPEN_FACTORY_DELETE}
            };
            size_t shown = model->reset_folder_count > 0u ? sizeof(actions) / sizeof(actions[0]) : 1u;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            NkUiFlowRow flow;
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
                /* While a reset waits for the launcher's own work, or a cancelled build stops,
                   neither reset can be asked for. */
                const uint32_t waits = model->build_stopping != NULL || model->reset_waiting
                                           ? NK_UI_BUTTON_DISABLED : 0u;
                for (size_t i = 0u; i < shown; ++i) {
                    const uint32_t flags = actions[i].flags | (i > 0u ? waits : 0u);
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, actions[i].label, flags));
                    if (nk_ui_button(ui, actions[i].id, actions[i].label, flags))
                        *result = settings_op(actions[i].op);
                }
                nk_ui_flow_end(ui, &flow);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    case PLAYER_UI_SETTINGS_PAGE_FACTORY_DELETE: {
        /* The second question (#4318): what is lost, that it cannot be undone and the space
           it frees. Back holds the focus. */
        char text[160];
        scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_FACTORY_RESET), theme->warning);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_FACTORY_DELETE_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_FACTORY_DELETE_LEAD),
                        NK_UI_TYPE_BODY, theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x200u, NK_UI_STR(SETTINGS_FACTORY_DELETE_FOLDERS),
                            NK_UI_TYPE_BODY_S, theme->muted);
            settings_reset_folders(ui, model, inner);
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_FREED_SPACE_FORMAT),
                           safe_text(model->factory_delete_size, NK_UI_STR(SETTINGS_UNKNOWN)));
            nk_ui_text_role(ui, FLOW_ID_TOTAL, nk_ui_caps(ui, text), NK_UI_TYPE_LABEL_S,
                            theme->warning);
            nk_ui_end_container(ui);
        }
        (void)snprintf(text, sizeof(text), NK_UI_STR(SETTINGS_FACTORY_DELETE_EXTRA_FORMAT),
                       model->factory_delete_extra ? FLOW_MARK_CHECK : "",
                       safe_text(model->factory_delete_extra_size, NK_UI_STR(SETTINGS_UNKNOWN)));
        if (scr_choice_button(ui, PLAYER_UI_ID_SETTINGS_DELETE_EXTRA, text, inner))
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_FACTORY_DELETE_EXTRA);
        nk_ui_text_role(ui, FLOW_ID_NOTICE,
                        model->factory_delete_extra ? NK_UI_STR(SETTINGS_FACTORY_DELETE_EXTRA_ON)
                                                    : NK_UI_STR(SETTINGS_FACTORY_DELETE_EXTRA_OFF),
                        NK_UI_TYPE_BODY_S,
                        model->factory_delete_extra ? theme->error : theme->muted);
        /* As the first question: a pressed Delete everything waits for the launcher's own
           work, and says so while its button is off. */
        const bool waits = model->build_stopping != NULL || model->reset_waiting;
        if (waits) {
            nk_ui_text_role(ui, FLOW_ID_MESSAGE,
                            model->build_stopping != NULL
                                ? model->build_stopping
                                : NK_UI_STR(SETTINGS_FACTORY_RESET_WAITING),
                            NK_UI_TYPE_BODY_S, theme->warning);
        }
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (!scr_flow_foot(ui)) break;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                             NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONFIRM_DELETE,
                             NK_UI_STR(SETTINGS_FACTORY_DELETE),
                             NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL |
                                 (waits ? NK_UI_BUTTON_DISABLED : 0u))) {
                *result = settings_op(PLAYER_UI_SETTINGS_FACTORY_DELETE);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_REMOVE_TOOLS:
    default:
        scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_REMOVE_BUILD_TOOLS), theme->warning);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_REMOVE_TOOLS_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_REMOVE_TOOLS_LEAD),
                        NK_UI_TYPE_BODY, theme->muted);
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_KEEP_THEM),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_KEEP_TOOLS);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONFIRM_REMOVE, NK_UI_STR(SETTINGS_REMOVE_TOOLS),
                                 NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_REMOVE_TOOLS);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        break;
    }
    if (fit) nk_ui_end_container(ui);
    if (model->page == PLAYER_UI_SETTINGS_PAGE_ACE) {
        scr_flow_end(ui, "", enhanced_prompts,
                     sizeof(enhanced_prompts) / sizeof(enhanced_prompts[0]));
    } else if (model->notices_from_about ||
               (model->page == PLAYER_UI_SETTINGS_PAGE_FONTS && model->fonts_from_title) ||
               model->page == PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC ||
               model->page == PLAYER_UI_SETTINGS_PAGE_REMOVE_TOOLS ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_CHECK ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS ||
               model->page == PLAYER_UI_SETTINGS_PAGE_STEAM_ART ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN ||
               model->page == PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_OUT ||
               model->page == PLAYER_UI_SETTINGS_PAGE_CHEAT_DB ||
               model->page == PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM ||
               model->page == PLAYER_UI_SETTINGS_PAGE_FACTORY_DELETE) {
        scr_flow_end(ui, "", step_prompts, sizeof(step_prompts) / sizeof(step_prompts[0]));
    } else if (model->page == PLAYER_UI_SETTINGS_PAGE_REMOVE_FONTS || model->update_charge_question) {
        /* Back cancels the question and stays on the page. */
        const NkUiPromptItem question[] = {
            prompts[0], prompts[1], {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_CANCEL)}};
        scr_flow_end(ui, "", question, sizeof(question) / sizeof(question[0]));
    } else {
        scr_flow_end(ui, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    }
}

PlayerUiAction player_ui_screen_settings(NkUi *ui, const PlayerUiSettingsModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK)}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkUiLayout layout;
    SettingsRows rows;
    float width;
    float height;
    if (ui == NULL || model == NULL) return result;
    if (model->page != PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC) {
        player_ui_settings_license_doc_cache_free(ui);
    }
    width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    if (model->page != PLAYER_UI_SETTINGS_PAGE_MAIN) {
        settings_dialog(ui, model, width, height, &result);
        return result;
    }
    (void)nk_ui_waves_element(ui, SET_ID_WAVES, (NkUiRect){0.0f, 0.0f, width, height}, 0u);
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0.0f);
    if (!nk_ui_begin_container(ui, SET_ID_ROOT, &layout, NULL)) return result;
    {
        PlayerUiActionKind tab = player_ui_top_bar(ui, SET_ID_TOP, PLAYER_UI_ROUTE_SETTINGS);
        if (tab != PLAYER_UI_ACTION_NONE) result = action(tab, 0u, PLAYER_UI_PRIMARY_NONE);
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    layout.padding_top = settings_main_heading(model, height) ? NK_UI_SPACE_7 : NK_UI_SPACE_4;
    /* Room for the last buttons' focus ring at the page's end. */
    layout.padding_bottom = NK_UI_FOCUS_RING_OUTSET;
    layout.scroll = SCR_PAGE_BODY_SCROLLS;
    layout.scroll_bar = SCR_PAGE_BODY_SCROLLS;
    memset(&rows, 0, sizeof(rows));
    if (nk_ui_begin_container(ui, SET_ID_BODY, &layout, NULL)) {
        /* Keys, a pad or the mouse ended touch, or the player has just come to this page: what
           was touched before says nothing now. */
        if (!nk_ui_touch_input(ui) || nk_ui_appeared(ui, SET_ID_BODY)) {
            s_settings_touched.sentence = NULL;
        }
        settings_main(ui, model, width, height, &rows, &result);
        nk_ui_end_container(ui);
    }
    settings_help_line(ui, &rows);
    nk_ui_prompt_bar(ui, SET_ID_PROMPTS, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    nk_ui_end_container(ui);
    return result;
}
