/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Settings: one page of named rows, each with its value on the button that changes it, in
   two cards: what a game uses the next time it starts, and the launcher and sound. Its
   pages (online and developer options, third-party notices, build tools and cache,
   removing the build tools) are dialog cards like the rest of the flow. Every change is
   saved as it is made. */

#include "player_ui_nk.h"
#include "player_state.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <float.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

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
#define SET_ID_RAIL SET_ID(0x000027u)
#define SET_ID_RAIL_ROW SET_ID(0x000028u) /* +0..3 for narrow 2x4 grid */
#define SET_ID_RAIL_ROW_SPAN 4u
#define SET_ID_PANEL SET_ID(0x00002Cu)
#define SET_ID_PANEL_HEAD SET_ID(0x00002Du)
#define SET_ID_PROMPTS SET_ID(0x000040u)
#define SET_ID_WAVES SET_ID(0x000050u)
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

static const char *settings_on_off(bool on) {
    return on ? NK_UI_STR(SETTINGS_ON) : NK_UI_STR(SETTINGS_OFF);
}

/* A named row with its value on the button beside it. Returns true when the
   button is activated. */
static bool settings_row(NkUi *ui, uint32_t k, NkUiId button, const char *name,
                         const char *value, bool on, float name_width) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    NkUiId base = (NkUiId)(SET_ID_ROWS + k * 4u);
    bool pressed = false;
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return false;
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
    pressed = nk_ui_button(ui, button, value,
                           NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW |
                               (on ? NK_UI_BUTTON_PRIMARY : 0u));
    nk_ui_end_container(ui);
    return pressed;
}

/* A named level with a - and a + either side of it. */
static void settings_level_row(NkUi *ui, uint32_t k, const char *name, const char *value, NkUiId down,
                               NkUiId up, NkUiId text_id, PlayerUiSettingsOp down_op,
                               PlayerUiSettingsOp up_op, float name_width,
                               PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    NkUiId base = (NkUiId)(SET_ID_ROWS + k * 4u);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return;
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(name_width), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text_role(ui, base + 2u, name, NK_UI_TYPE_BODY, theme->paper);
            nk_ui_end_container(ui);
        }
        if (nk_ui_button(ui, down, NK_UI_STR(SETTINGS_DECREASE), NK_UI_BUTTON_SMALL)) *result = settings_op(down_op);
        {
            NkUiTextStyle vs = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
            float vw = nk_ui_text_width(ui, value, &vs) + 12.0f;
            if (vw < 52.0f) vw = 52.0f;
            cell.width = sizing_fixed(vw);
            cell.align_x = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, base + 3u, &cell, NULL)) {
                nk_ui_text_role(ui, text_id, value, NK_UI_TYPE_DATA, theme->paper);
                nk_ui_end_container(ui);
            }
        }
        if (nk_ui_button(ui, up, NK_UI_STR(SETTINGS_INCREASE), NK_UI_BUTTON_SMALL)) *result = settings_op(up_op);
    }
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

static const char *settings_credential_store(const PlayerUiSettingsModel *model) {
    if (model != NULL && model->credential_store_name != NULL &&
        model->credential_store_name[0] != '\0') {
        return model->credential_store_name;
    }
    return model != NULL && model->host == NK_HOST_WINDOWS
        ? NK_UI_STR(SETTINGS_CREDENTIAL_STORE_WINDOWS)
        : NK_UI_STR(SETTINGS_CREDENTIAL_STORE_GENERIC);
}

static void settings_online_rows(NkUi *ui, const PlayerUiSettingsModel *model, float width,
                                 float inner_width, PlayerUiAction *result) {
    const char *online_play_value = safe_text(model->online_play_row_value, NK_UI_STR(SETTINGS_OFF));
    const char *online_play_sentence = SCR_ONLINE_PLAY_ROW_SENTENCE;
    bool online_play_host_in_sentence = false;
    bool discord_row = model->discord_available || model->discord_presence;
    const char *discord_sentence = model->discord_available
        ? SCR_DISCORD_SENTENCE : SCR_DISCORD_STORED_ON_SENTENCE;
    char unavailable_buf[256];
    const char *ach_unavailable;
    static const char k_cover_art_sentence[] = NK_UI_STR(SETTINGS_COVER_ART_EXPLANATION);
    WizardRow rows[8];
    size_t row_count = 0u;
    WizardColumn column;

    (void)snprintf(unavailable_buf, sizeof(unavailable_buf),
                   NK_UI_STR(SHARED_ACHIEVEMENTS_CREDENTIALS_UNAVAILABLE_FORMAT),
                   settings_credential_store(model));
    ach_unavailable = nk_ui_frame_text(ui, unavailable_buf);

    if (model->online_play && model->online_play_server && model->online_play_server[0]) {
        char label[320];
        (void)snprintf(label, sizeof(label), NK_UI_STR(FORM_NAME_VALUE_FORMAT),
                       NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value);
        if (nk_ui_button_width(ui, label, 0u) > inner_width * 0.5f) {
            char sentence[512];
            const NkUiTextStyle sentence_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
            (void)snprintf(sentence, sizeof(sentence),
                           NK_UI_STR(SETTINGS_ONLINE_PLAY_ON_WITH_HOST_FORMAT),
                           model->online_play_server, SCR_ONLINE_PLAY_ROW_SENTENCE);
            online_play_value = NK_UI_STR(SETTINGS_ON);
            online_play_sentence = nk_ui_text_break(ui, sentence, &sentence_style, inner_width);
            online_play_host_in_sentence = true;
        }
    }

    if (model->online_mode) {
        rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_ONLINE_MODE), NK_UI_STR(SETTINGS_ON),
                                        SCR_ONLINE_STORED_ON_SENTENCE};
    }
    rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value,
                                    online_play_sentence};
    rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_DOWNLOAD_COVER_ART),
                                    settings_on_off(model->download_cover_art),
                                    k_cover_art_sentence};
    rows[row_count++] = (WizardRow){
        NK_UI_STR(SETTINGS_ACHIEVEMENTS),
        model->achievements_available || model->achievements_enabled
            ? settings_on_off(model->achievements_enabled) : NK_UI_STR(SETTINGS_UNAVAILABLE),
        model->achievements_available ? SCR_ACHIEVEMENTS_SENTENCE : ach_unavailable};
    if (model->achievements_enabled) {
        rows[row_count++] = (WizardRow){
            SCR_ACHIEVEMENTS_ACCOUNT_NAME,
            model->achievements_signed_in
                ? safe_text(model->achievements_account, NK_UI_STR(SETTINGS_SIGNED_IN))
                : NK_UI_STR(SETTINGS_SIGN_IN),
            safe_text(model->achievements_status,
                      model->achievements_signed_in
                          ? NK_UI_STR(SETTINGS_SIGNED_IN_STATUS)
                          : NK_UI_STR(SETTINGS_SIGN_IN_TO_CONNECT))};
    }
    if (discord_row) {
        rows[row_count++] = (WizardRow){NK_UI_STR(SETTINGS_DISCORD_STATUS),
                                        settings_on_off(model->discord_presence),
                                        discord_sentence};
    }
    column = scr_wizard_column(ui, rows, row_count, inner_width,
                               model->achievements_enabled || online_play_host_in_sentence ||
                                   width < 1000.0f);
    if (online_play_host_in_sentence || width < 1000.0f) column.stacked = true;

    if (model->online_mode &&
        scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_ONLINE_MODE, SET_ID_TEXT + 0x80u,
                          NK_UI_STR(SETTINGS_ONLINE_MODE), SCR_ONLINE_STORED_ON_SENTENCE, true,
                          inner_width, &column)) {
        *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_ONLINE);
    }
    if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_ONLINE_PLAY, SET_ID_TEXT + 0xA8u,
                         NK_UI_STR(SETTINGS_ONLINE_PLAY), online_play_value, online_play_sentence,
                         model->online_play, inner_width, &column)) {
        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY);
    }
    if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_COVER_ART, SET_ID_TEXT + 0xB8u,
                          NK_UI_STR(SETTINGS_DOWNLOAD_COVER_ART), k_cover_art_sentence,
                          model->download_cover_art, inner_width, &column)) {
        *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_COVER_ART);
    }
    if (model->achievements_available || model->achievements_enabled) {
        if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS, SET_ID_TEXT + 0xF0u,
                              NK_UI_STR(SETTINGS_ACHIEVEMENTS), SCR_ACHIEVEMENTS_SENTENCE,
                              model->achievements_enabled, inner_width, &column)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS);
        }
    } else {
        (void)scr_wizard_value_state(
            ui, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS, SET_ID_TEXT + 0xF0u,
            NK_UI_STR(SETTINGS_ACHIEVEMENTS), NK_UI_STR(SETTINGS_UNAVAILABLE),
            ach_unavailable, false, true, inner_width, &column);
    }
    if (model->achievements_enabled &&
        scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT,
                         SET_ID_TEXT + 0xF4u, SCR_ACHIEVEMENTS_ACCOUNT_NAME,
                         model->achievements_signed_in
                             ? safe_text(model->achievements_account, NK_UI_STR(SETTINGS_SIGNED_IN))
                             : NK_UI_STR(SETTINGS_SIGN_IN),
                         safe_text(model->achievements_status,
                                   model->achievements_signed_in
                                       ? NK_UI_STR(SETTINGS_SIGNED_IN_STATUS)
                                       : NK_UI_STR(SETTINGS_SIGN_IN_TO_CONNECT)),
                         model->achievements_signed_in, inner_width, &column)) {
        *result = settings_op(model->achievements_signed_in
                                  ? PLAYER_UI_SETTINGS_SIGN_OUT_ACHIEVEMENTS
                                  : PLAYER_UI_SETTINGS_SIGN_IN_ACHIEVEMENTS);
    }
    if (discord_row &&
        scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_DISCORD, SET_ID_TEXT + 0xB0u,
                          NK_UI_STR(SETTINGS_DISCORD_STATUS), discord_sentence,
                          model->discord_presence, inner_width, &column)) {
        *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_DISCORD);
    }
}

static void settings_category_panel(NkUi *ui, const PlayerUiSettingsModel *model,
                                    PlayerUiSettingsCategory cat, float width, float panel_w,
                                    PlayerUiAction *result) {
    static const char *const k_cat_names[PLAYER_UI_SETTINGS_CAT_COUNT] = {
        NK_UI_STR(SETTINGS_CAT_DISPLAY),
        NK_UI_STR(SETTINGS_CAT_SOUND),
        NK_UI_STR(SETTINGS_CAT_CONTROLS),
        NK_UI_STR(SETTINGS_CAT_ACCESSIBILITY),
        NK_UI_STR(SETTINGS_CAT_GAME_DEFAULTS),
        NK_UI_STR(SETTINGS_CAT_ONLINE),
        NK_UI_STR(SETTINGS_CAT_STORAGE),
        NK_UI_STR(SETTINGS_CAT_SUPPORT)
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool pc = player_ui_host_is_pc(model->host);
    const float inner_w = panel_w - 40.0f;
    float name_width = inner_w * 0.44f;
    char line[256];
    if (name_width > 240.0f) name_width = 240.0f;
    if (name_width < 120.0f) name_width = 120.0f;

    if (!nk_ui_card_begin(ui, SET_ID_PANEL, sizing_grow(), sizing_fit(), NK_UI_SPACE_3)) return;
    {
        NkUiLayout head = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
        head.align_y = NK_UI_ALIGN_CENTER;
        if (nk_ui_begin_container(ui, SET_ID_PANEL_HEAD, &head, NULL)) {
            nk_ui_eyebrow(ui, SET_ID_TEXT + 0x10u, k_cat_names[cat]);
            if (cat == PLAYER_UI_SETTINGS_CAT_DISPLAY ||
                cat == PLAYER_UI_SETTINGS_CAT_GAME_DEFAULTS) {
                nk_ui_spacer(ui, SET_ID_TEXT + 0x15u, sizing_grow(), sizing_fixed(1.0f));
                nk_ui_text_role(ui, SET_ID_TEXT + 1u,
                                NK_UI_STR(SETTINGS_SETTINGS_APPLY_ON_NEXT_GAME),
                                NK_UI_TYPE_CAPTION, theme->muted);
            }
            nk_ui_end_container(ui);
        }
    }

    switch (cat) {
    case PLAYER_UI_SETTINGS_CAT_DISPLAY: {
        char advisory[sizeof(NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_WHOLE_HZ_FORMAT)) +
                      sizeof(NK_UI_STR(SETTINGS_DISPLAY_RATE_WARNING_FRACTIONAL_HZ_FORMAT)) +
                      DBL_MAX_10_EXP + 4u];
        player_ui_refresh_advisory_text(model->display_refresh_hz, advisory, sizeof(advisory));
        if (settings_row(ui, 0u, PLAYER_UI_ID_SETTINGS_RESOLUTION, NK_UI_STR(SETTINGS_RESOLUTION),
                         safe_text(model->resolution, NK_UI_STR(SETTINGS_DEFAULT_RESOLUTION)),
                         false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_RESOLUTION);
        }
        if (settings_row(ui, 4u, PLAYER_UI_ID_SETTINGS_SCALING, NK_UI_STR(SETTINGS_SCALING),
                         safe_text(model->scaling, NK_UI_STR(SETTINGS_SHARP)), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_SCALING);
        }
        if (settings_row(ui, 2u, PLAYER_UI_ID_SETTINGS_VSYNC, NK_UI_STR(SETTINGS_VSYNC),
                         settings_on_off(model->vsync), model->vsync, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_VSYNC);
        }
        if (advisory[0] != '\0') {
            nk_ui_text_role(ui, SET_ID_TEXT + 2u, nk_ui_frame_text(ui, advisory),
                            NK_UI_TYPE_BODY_S, theme->warning);
        }
        if (settings_row(ui, 3u, PLAYER_UI_ID_SETTINGS_FULLSCREEN,
                         NK_UI_STR(SETTINGS_GAME_FULLSCREEN),
                         settings_on_off(model->fullscreen), model->fullscreen, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN);
        }
        if (pc) {
            char fs_label[96];
            (void)snprintf(fs_label, sizeof(fs_label),
                           NK_UI_STR(SETTINGS_LAUNCHER_FULLSCREEN_KEY_FORMAT),
                           NK_UI_STR(SETTINGS_KEY_F11));
            if (settings_row(ui, 6u, PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN,
                             nk_ui_frame_text(ui, fs_label),
                             settings_on_off(model->launcher_fullscreen),
                             model->launcher_fullscreen, name_width)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_FULLSCREEN);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_CAT_SOUND: {
        char volume[16];
        snprintf(volume, sizeof(volume), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT), model->volume);
        settings_level_row(ui, 5u, NK_UI_STR(SETTINGS_GAME_VOLUME), volume,
                           PLAYER_UI_ID_SETTINGS_VOLUME_DOWN, PLAYER_UI_ID_SETTINGS_VOLUME_UP,
                           SET_ID_TEXT + 0x11u, PLAYER_UI_SETTINGS_VOLUME_DOWN,
                           PLAYER_UI_SETTINGS_VOLUME_UP, name_width, result);
        snprintf(volume, sizeof(volume), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT),
                 model->music_volume);
        settings_level_row(ui, 15u, NK_UI_STR(SETTINGS_MUSIC_VOLUME), volume,
                           PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_DOWN,
                           PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_UP, SET_ID_TEXT + 0x12u,
                           PLAYER_UI_SETTINGS_MUSIC_VOLUME_DOWN,
                           PLAYER_UI_SETTINGS_MUSIC_VOLUME_UP, name_width, result);
        if (settings_row(ui, 8u, PLAYER_UI_ID_SETTINGS_UI_SOUNDS, NK_UI_STR(SETTINGS_MENU_SOUNDS),
                         settings_on_off(model->ui_sounds), model->ui_sounds, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_UI_SOUNDS);
        }
        if (settings_row(ui, 14u, PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC,
                         NK_UI_STR(SETTINGS_LAUNCHER_MUSIC),
                         model->launcher_music_value != NULL
                             ? model->launcher_music_value
                             : settings_on_off(model->launcher_music),
                         model->launcher_music, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_MUSIC);
        }
        if (settings_row(ui, 16u, PLAYER_UI_ID_SETTINGS_GAME_MUSIC,
                         NK_UI_STR(SETTINGS_GAME_PAGE_MUSIC),
                         settings_on_off(model->game_music), model->game_music, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC);
        }
        break;
    }
    case PLAYER_UI_SETTINGS_CAT_CONTROLS: {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
        (void)snprintf(line, sizeof(line), NK_UI_STR(SETTINGS_CONTROLLER_FORMAT),
                       safe_text(model->controller_line, NK_UI_STR(SETTINGS_KEYBOARD_AND_MOUSE)));
        nk_ui_text(ui, SET_ID_TEXT + 0x21u, nk_ui_frame_text(ui, line), &text);
        if (settings_row(ui, 9u, PLAYER_UI_ID_SETTINGS_CONTROLLER, NK_UI_STR(SETTINGS_CONTROLS),
                         NK_UI_STR(SETTINGS_CONTROLLER_AND_KEYBOARD), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_CONTROLLER);
        }
        break;
    }
    case PLAYER_UI_SETTINGS_CAT_ACCESSIBILITY:
        if (settings_row(ui, 7u, PLAYER_UI_ID_SETTINGS_ACCESSIBILITY,
                         NK_UI_STR(SETTINGS_ACCESSIBILITY),
                         NK_UI_STR(SETTINGS_SIZE_CONTRAST_MOTION), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ACCESSIBILITY);
        }
        break;
    case PLAYER_UI_SETTINGS_CAT_GAME_DEFAULTS: {
        char count[32];
        if (settings_row(ui, 12u, PLAYER_UI_ID_SETTINGS_ACE_OPEN, NK_UI_STR(SETTINGS_PLAY_MODE),
                         model->enhanced_library_on ? NK_UI_STR(SETTINGS_ENHANCED_OPTIONS)
                                                    : NK_UI_STR(SETTINGS_AUTHENTIC_OPTIONS),
                         model->enhanced_library_on, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_ACE);
        }
        if (settings_row(ui, 18u, PLAYER_UI_ID_SETTINGS_CHEATS, NK_UI_STR(SETTINGS_CHEATS),
                         settings_on_off(model->cheats), model->cheats, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_CHEATS);
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0x24u, NK_UI_STR(SETTINGS_CHEATS_EXPLANATION),
                        NK_UI_TYPE_CAPTION, theme->muted);
        if (settings_row(ui, 19u, PLAYER_UI_ID_SETTINGS_CHEAT_DB, NK_UI_STR(SETTINGS_CHEAT_DB),
                         NK_UI_STR(LIBRARY_OPEN), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_CHEAT_DB);
        }
        if (settings_row(ui, 20u, PLAYER_UI_ID_SETTINGS_NICKNAME, NK_UI_STR(SETTINGS_NICKNAME),
                         safe_text(model->nickname, NK_NICKNAME_DEFAULT), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_EDIT_NICKNAME);
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0x25u, SCR_NICKNAME_SENTENCE,
                        NK_UI_TYPE_CAPTION, theme->muted);
        (void)snprintf(count, sizeof(count), NK_UI_STR(SETTINGS_SAVE_BACKUPS_KEEP_FORMAT),
                       model->save_backup_keep);
        settings_level_row(ui, 17u, NK_UI_STR(SETTINGS_SAVE_BACKUPS),
                           model->save_backup_keep > 0 ? nk_ui_frame_text(ui, count)
                                                       : settings_on_off(false),
                           PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_DOWN,
                           PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP, SET_ID_TEXT + 0x13u,
                           PLAYER_UI_SETTINGS_SAVE_BACKUPS_DOWN,
                           PLAYER_UI_SETTINGS_SAVE_BACKUPS_UP, name_width, result);
        break;
    }
    case PLAYER_UI_SETTINGS_CAT_ONLINE:
        nk_ui_text_role(ui, SET_ID_TEXT + 0x26u, NK_UI_STR(SETTINGS_ONLINE_LEAD),
                        NK_UI_TYPE_BODY_S, theme->muted);
        settings_online_rows(ui, model, width, inner_w > 120.0f ? inner_w : 400.0f, result);
        break;
    case PLAYER_UI_SETTINGS_CAT_STORAGE:
        if (model->saves_folder != NULL && model->saves_folder[0] != '\0') {
            char saves[600];
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            (void)snprintf(saves, sizeof(saves), NK_UI_STR(SETTINGS_SAVES_FORMAT),
                           model->saves_folder);
            nk_ui_text(ui, SET_ID_TEXT + 0x22u,
                       nk_ui_text_clamp(ui, saves, &text, inner_w, 1), &text);
        }
        if (model->data_root_line != NULL && model->data_root_line[0] != '\0') {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_text(ui, SET_ID_TEXT + 0x23u,
                       nk_ui_text_clamp(ui, model->data_root_line, &text, inner_w, 1), &text);
        }
        if (pc) {
            if (settings_row(ui, 21u, PLAYER_UI_ID_SETTINGS_OPEN_DATA_FOLDER,
                             NK_UI_STR(SETTINGS_OPEN_DATA_FOLDER), NK_UI_STR(LIBRARY_OPEN),
                             false, name_width)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER);
            }
            if (settings_row(ui, 22u, PLAYER_UI_ID_SETTINGS_OPEN_LOGS,
                             NK_UI_STR(SETTINGS_OPEN_LOGS), NK_UI_STR(LIBRARY_OPEN),
                             false, name_width)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_LOGS);
            }
        }
        if (settings_row(ui, 23u, PLAYER_UI_ID_SETTINGS_BUILD_CACHE,
                         NK_UI_STR(SETTINGS_BUILD_TOOLS_AND_CACHE), NK_UI_STR(LIBRARY_OPEN),
                         false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE);
        }
        if (settings_row(ui, 24u, PLAYER_UI_ID_SETTINGS_FONTS, NK_UI_STR(SETTINGS_PSP_FONTS),
                         NK_UI_STR(LIBRARY_OPEN), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_FONTS);
        }
        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_FACTORY_RESET,
                         NK_UI_STR(SETTINGS_FACTORY_RESET),
                         NK_UI_BUTTON_SMALL | NK_UI_BUTTON_DANGER)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_FACTORY_RESET);
        }
        break;
    case PLAYER_UI_SETTINGS_CAT_SUPPORT:
    default:
        if (settings_row(ui, 10u, PLAYER_UI_ID_SETTINGS_UPDATES, NK_UI_STR(SETTINGS_UPDATES),
                         NK_UI_STR(SETTINGS_CHECK_FOR_UPDATES), false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_CHECK_UPDATES);
        }
        if (settings_row(ui, 25u, PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT,
                         NK_UI_STR(SETTINGS_PROBLEM_REPORT), NK_UI_STR(LIBRARY_OPEN),
                         false, name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT);
        }
        if (settings_row(ui, 26u, PLAYER_UI_ID_SETTINGS_DEVELOPER,
                         NK_UI_STR(SETTINGS_DEVELOPER_MODE),
                         settings_on_off(model->developer_mode), model->developer_mode,
                         name_width)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_DEVELOPER);
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0x27u, WIZARD_DEVELOPER_SENTENCE,
                        NK_UI_TYPE_CAPTION, theme->muted);
        if (model->developer_mode) {
            char devlog_label[96];
            if (pc) {
                (void)snprintf(devlog_label, sizeof(devlog_label),
                               NK_UI_STR(SETTINGS_OPEN_DEVELOPER_LOG_KEY_FORMAT),
                               NK_UI_STR(SETTINGS_KEY_F12));
            } else {
                (void)snprintf(devlog_label, sizeof(devlog_label), "%s",
                               NK_UI_STR(SETTINGS_OPEN_DEVELOPER_LOG));
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG,
                             nk_ui_frame_text(ui, devlog_label), NK_UI_BUTTON_SMALL)) {
                *result = settings_op(PLAYER_UI_SETTINGS_OPEN_DEVELOPER_LOG);
            }
        }
        break;
    }
    nk_ui_end_container(ui);
}

static void settings_main(NkUi *ui, const PlayerUiSettingsModel *model, float width,
                          float height, PlayerUiAction *result) {
    static const char *const k_cats[PLAYER_UI_SETTINGS_CAT_COUNT] = {
        NK_UI_STR(SETTINGS_CAT_DISPLAY),
        NK_UI_STR(SETTINGS_CAT_SOUND),
        NK_UI_STR(SETTINGS_CAT_CONTROLS),
        NK_UI_STR(SETTINGS_CAT_ACCESSIBILITY),
        NK_UI_STR(SETTINGS_CAT_GAME_DEFAULTS),
        NK_UI_STR(SETTINGS_CAT_ONLINE),
        NK_UI_STR(SETTINGS_CAT_STORAGE),
        NK_UI_STR(SETTINGS_CAT_SUPPORT)
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool narrow = width < 1000.0f;
    float gutter = width < NK_UI_NARROW_WIDTH ? NK_UI_GUTTER_NARROW : NK_UI_GUTTER;
    float column = width - 2.0f * gutter;
    PlayerUiSettingsCategory active = model->category < PLAYER_UI_SETTINGS_CAT_COUNT
        ? model->category : PLAYER_UI_SETTINGS_CAT_DISPLAY;
    NkUiLayout layout;
    if (column > 1040.0f) column = 1040.0f;
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_fit(), NK_UI_SPACE_4);
    if (!nk_ui_begin_container(ui, SET_ID_COLUMN, &layout, NULL)) return;
    {
        NkUiLayout head = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                      NK_UI_SPACE_1);
        bool has_notice = model->notice != NULL && model->notice[0] != '\0';
        if ((height >= 680.0f || has_notice) && nk_ui_begin_container(ui, SET_ID_HEAD, &head, NULL)) {
            if (height >= 680.0f) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0u, NK_UI_STR(SETTINGS_TITLE), NK_UI_TYPE_DISPLAY,
                                theme->paper);
            }
            if (has_notice) {
                nk_ui_text_role(ui, SET_ID_TEXT + 3u, model->notice, NK_UI_TYPE_BODY_S,
                                theme->warning);
            }
            nk_ui_end_container(ui);
        }
    }

    if (narrow && !model->narrow_category_open) {
        /* Narrow (< 1000 px): 2x4 category grid so all 8 categories fit inside 960x540 even at
           150% text scale with >= 44 px touch targets; choosing one drills into its panel. */
        layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), NK_UI_SPACE_2);
        if (nk_ui_begin_container(ui, SET_ID_RAIL, &layout, NULL)) {
            for (unsigned row_i = 0u; row_i < 4u; ++row_i) {
                NkUiLayout r = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                           NK_UI_SPACE_2);
                if (nk_ui_begin_container(ui, (NkUiId)(SET_ID_RAIL_ROW + row_i), &r, NULL)) {
                    for (unsigned col_i = 0u; col_i < 2u; ++col_i) {
                        unsigned idx = row_i * 2u + col_i;
                        uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW |
                                         (idx == (unsigned)active ? NK_UI_BUTTON_PRIMARY : 0u);
                        if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_SETTINGS_CAT_BASE + idx),
                                         k_cats[idx], flags)) {
                            if (model->category_chosen != NULL) {
                                *model->category_chosen = (PlayerUiSettingsCategory)idx;
                            }
                            if (model->narrow_category_open_out != NULL) {
                                *model->narrow_category_open_out = true;
                            }
                        }
                    }
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
    } else if (narrow && model->narrow_category_open) {
        settings_category_panel(ui, model, active, width, column, result);
        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CAT_BACK, NK_UI_STR(SETTINGS_BACK),
                         NK_UI_BUTTON_SMALL)) {
            if (model->narrow_category_open_out != NULL) {
                *model->narrow_category_open_out = false;
            }
        }
    } else {
        /* Wide (>= 1000 px): left 8-category rail + right active category panel. */
        float rail_w = 210.0f;
        for (unsigned idx = 0u; idx < (unsigned)PLAYER_UI_SETTINGS_CAT_COUNT; ++idx) {
            float need = nk_ui_button_width(ui, k_cats[idx], NK_UI_BUTTON_SMALL) + 12.0f;
            if (need > rail_w) rail_w = need;
        }
        if (rail_w > column * 0.32f) rail_w = column * 0.32f;
        layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
        if (nk_ui_begin_container(ui, SET_ID_CARDS, &layout, NULL)) {
            NkUiLayout rail = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(rail_w), sizing_fit(),
                                          NK_UI_SPACE_1);
            if (nk_ui_begin_container(ui, SET_ID_RAIL, &rail, NULL)) {
                for (unsigned idx = 0u; idx < (unsigned)PLAYER_UI_SETTINGS_CAT_COUNT; ++idx) {
                    uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW |
                                     (idx == (unsigned)active ? NK_UI_BUTTON_PRIMARY : 0u);
                    if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_SETTINGS_CAT_BASE + idx),
                                     k_cats[idx], flags)) {
                        if (model->category_chosen != NULL) {
                            *model->category_chosen = (PlayerUiSettingsCategory)idx;
                        }
                    }
                }
                nk_ui_end_container(ui);
            }
            settings_category_panel(ui, model, active, width, column - rail_w - NK_UI_SPACE_4,
                                    result);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* Settings > Problem report (#1849): what the bundle would hold, then one click to write
   it on this PC. Nothing is uploaded; the page says the issue tracker is public. */
static void settings_problem_report(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                                    PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool pc = player_ui_host_is_pc(model->host);
    PlayerUiReportStep step = model->report_step;
    bool busy = step == PLAYER_UI_REPORT_PREVIEWING || step == PLAYER_UI_REPORT_CREATING;
    bool show_box = step == PLAYER_UI_REPORT_NO_PYTHON || step == PLAYER_UI_REPORT_FAILED ||
                    step == PLAYER_UI_REPORT_DONE ||
                    (model->report_details_open && model->report_line_count > 0u);
    const char *lead;
    uint32_t lead_rgba = theme->muted;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_CAT_SUPPORT), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_PROBLEM_REPORT), NK_UI_TYPE_TITLE, theme->paper);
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
    nk_ui_text_role(ui, FLOW_ID_LEAD, lead, NK_UI_TYPE_BODY_S, lead_rgba);
    {
        NkUiFlowRow act_flow;
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_flow_begin(ui, &act_flow, FLOW_ID_ACTIONS, &row, inner)) {
            if (step == PLAYER_UI_REPORT_PREVIEWED || step == PLAYER_UI_REPORT_FAILED ||
                step == PLAYER_UI_REPORT_DONE) {
                const char *lbl = step == PLAYER_UI_REPORT_DONE
                    ? NK_UI_STR(SETTINGS_CREATE_AGAIN) : NK_UI_STR(SETTINGS_CREATE_THE_REPORT);
                uint32_t flags = step == PLAYER_UI_REPORT_PREVIEWED ? NK_UI_BUTTON_PRIMARY : 0u;
                nk_ui_flow_item(ui, &act_flow, nk_ui_button_width(ui, lbl, flags));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_CREATE, lbl, flags)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_CREATE_REPORT);
                }
            }
            if (step == PLAYER_UI_REPORT_DONE && pc) {
                nk_ui_flow_item(ui, &act_flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                                   NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_REPORT_FOLDER);
                }
            }
            if (model->report_line_count > 0u) {
                char det_label[64];
                size_t total = model->report_file_total > model->report_line_count
                    ? model->report_file_total : model->report_line_count;
                if (model->report_details_open) {
                    (void)snprintf(det_label, sizeof(det_label), "%s",
                                   NK_UI_STR(SETTINGS_REPORT_HIDE_INSIDE));
                } else {
                    (void)snprintf(det_label, sizeof(det_label),
                                   NK_UI_STR(SETTINGS_REPORT_WHATS_INSIDE_FORMAT), total);
                }
                nk_ui_flow_item(ui, &act_flow, nk_ui_button_width(ui, det_label, 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_REPORT_DETAILS, nk_ui_frame_text(ui, det_label),
                                 0u)) {
                    if (model->report_details_open_out != NULL) {
                        *model->report_details_open_out = !model->report_details_open;
                    }
                }
            }
            {
                uint32_t back_flags = (busy || step == PLAYER_UI_REPORT_NO_PYTHON ||
                                       (step == PLAYER_UI_REPORT_DONE && !pc))
                    ? NK_UI_BUTTON_PRIMARY : 0u;
                nk_ui_flow_item(ui, &act_flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK), back_flags));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                 back_flags)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
            }
            nk_ui_flow_end(ui, &act_flow);
        }
    }
    if (show_box && scr_wizard_box_begin(ui, 0u)) {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
        if (step == PLAYER_UI_REPORT_NO_PYTHON) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x300u, safe_text(model->report_command, ""),
                            NK_UI_TYPE_DATA, theme->paper);
        } else if (step == PLAYER_UI_REPORT_FAILED) {
            nk_ui_text(ui, SET_ID_TEXT + 0x300u,
                       nk_ui_text_clamp(ui, safe_text(model->report_message, ""), &text,
                                        inner - 32.0f, 3), &text);
        } else if (step == PLAYER_UI_REPORT_DONE) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x300u, safe_text(model->report_path, ""),
                            NK_UI_TYPE_DATA, theme->paper);
        }
        if (model->report_details_open && model->report_line_count > 0u) {
            size_t shown = model->report_line_count < PLAYER_UI_REPORT_SHOWN
                ? model->report_line_count : PLAYER_UI_REPORT_SHOWN;
            size_t more = player_ui_report_more_count(model);
            bool one_col = inner < 640.0f;
            nk_ui_text_role(ui, SET_ID_TEXT + 0x301u,
                            step == PLAYER_UI_REPORT_DONE ? NK_UI_STR(SETTINGS_THE_ZIP_HOLDS)
                                : NK_UI_STR(SETTINGS_THE_ZIP_WOULD_HOLD),
                            NK_UI_TYPE_BODY_S, theme->muted);
            if (one_col) {
                NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 2.0f);
                list.height.max = 180.0f;
                list.scroll = true;
                if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x310u, &list, NULL)) {
                    for (size_t item = 0u; item < shown; ++item) {
                        nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0x320u + (NkUiId)item),
                                        safe_text(model->report_lines[item], ""),
                                        NK_UI_TYPE_CAPTION, theme->muted);
                    }
                    nk_ui_end_container(ui);
                }
            } else {
                float column = (inner - 32.0f - NK_UI_SPACE_4) / 2.0f;
                NkUiLayout cols = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_4);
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
            }
            if (more > 0u) {
                char more_text[48];
                (void)snprintf(more_text, sizeof(more_text), NK_UI_STR(SETTINGS_REPORT_MORE_FORMAT), more);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x302u, nk_ui_frame_text(ui, more_text),
                                NK_UI_TYPE_CAPTION, theme->muted);
            }
        }
        nk_ui_end_container(ui);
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

/* Preserve the shipped English layout. Longer translations can wrap inside the
   card and extend its vertical scroll range. */
static void settings_update_text(NkUi *ui, NkUiId id, const char *content, NkUiTextStyle style,
                                  float width) {
    if (!NK_UI_ALTERNATE_CATALOG || nk_ui_text_width(ui, content, &style) <= width) {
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

/* Settings > Updates: one card that says where the check is, with the next step
   first. Nothing here reaches the network on its own: every button is a click. */
static void settings_updates(NkUi *ui, const PlayerUiSettingsModel *model, float inner,
                             PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    PlayerUiUpdateStep step = model->update_step;
    const char *version = safe_text(model->update_version, "");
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
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_AVAILABLE_FORMAT), version);
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_UPDATE_DOWNLOADING:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_DOWNLOADING_FORMAT), version);
            break;
        case PLAYER_UI_UPDATE_DOWNLOADED:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_VERIFIED_FORMAT), version);
            lead_rgba = theme->ready;
            break;
        case PLAYER_UI_UPDATE_INSTALLING:
            (void)snprintf(lead, sizeof(lead), NK_UI_STR(SETTINGS_UPDATE_INSTALLING_FORMAT), version);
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
                if (model->update_page_url && model->update_page_url[0]) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0xD5u, model->update_page_url,
                                    NK_UI_TYPE_CAPTION, theme->dim);
                }
                if (!model->update_has_zip) {
                    (void)snprintf(line, sizeof(line),
                                   NK_UI_STR(SETTINGS_UPDATE_NO_WINDOWS_DOWNLOAD));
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
                                   NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_INSTRUCTIONS_FORMAT),
                                   safe_text(model->update_zip_name, NK_UI_STR(SETTINGS_THE_WINDOWS_ZIP)), a);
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
                char summary[sizeof(folder) + sizeof(NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_FORMAT))];
                settings_shorten_words(ui, safe_text(model->update_folder, NK_UI_STR(SETTINGS_THE_DOWNLOADS_FOLDER)),
                                       folder, sizeof(folder), 72u);
                (void)snprintf(summary, sizeof(summary),
                               NK_UI_STR(SETTINGS_UPDATE_DOWNLOAD_COMPLETE_FORMAT), folder);
                nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                           nk_ui_text_clamp(ui, summary, &text, inner - 32.0f, 4), &text);
                break;
            }
            case PLAYER_UI_UPDATE_INSTALLED: {
                char folder[600];
                char summary[sizeof(folder) + sizeof(NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_FORMAT))];
                settings_shorten_words(ui, safe_text(model->update_folder, NK_UI_STR(SETTINGS_A_NEW_FOLDER)), folder,
                                       sizeof(folder), 72u);
                (void)snprintf(summary, sizeof(summary),
                               NK_UI_STR(SETTINGS_UPDATE_INSTALL_COMPLETE_FORMAT), folder);
                nk_ui_text(ui, SET_ID_TEXT + 0xD2u,
                           nk_ui_text_clamp(ui, summary, &text, inner - 32.0f, 5), &text);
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
        if (!busy &&
            scr_wizard_switch(ui, PLAYER_UI_ID_UPDATE_AT_START, SET_ID_TEXT + 0xE0u,
                          NK_UI_STR(SETTINGS_CHECK_AT_START),
                          NK_UI_STR(SETTINGS_UPDATE_CHECK_AT_START_EXPLANATION),
                          model->check_updates_at_start, inner - 32.0f, NULL)) {
            *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_UPDATE_AT_START);
        }
        nk_ui_end_container(ui);
    }
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            switch (step) {
                case PLAYER_UI_UPDATE_AVAILABLE:
                    if (model->update_can_download &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_DOWNLOAD, NK_UI_STR(SETTINGS_DOWNLOAD),
                                     NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_DOWNLOAD_UPDATE);
                    }
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_PAGE, NK_UI_STR(SETTINGS_OPEN_RELEASE_PAGE),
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
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_INSTALL, NK_UI_STR(SETTINGS_INSTALL),
                                     NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_INSTALL_UPDATE);
                    }
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                case PLAYER_UI_UPDATE_INSTALLED:
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER),
                                     NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                case PLAYER_UI_UPDATE_IDLE:
                case PLAYER_UI_UPDATE_CURRENT:
                case PLAYER_UI_UPDATE_FAILED:
                    if (nk_ui_button(ui, PLAYER_UI_ID_UPDATE_CHECK,
                                     step == PLAYER_UI_UPDATE_IDLE ? NK_UI_STR(SETTINGS_CHECK_FOR_UPDATES)
                                                                   : NK_UI_STR(SETTINGS_CHECK_AGAIN),
                                     NK_UI_BUTTON_PRIMARY)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_CHECK_UPDATES);
                    }
                    /* A refused download still has its release page, where the
                       user can download it by hand. */
                    if (step == PLAYER_UI_UPDATE_FAILED &&
                        model->update_failed_step == PLAYER_UI_UPDATE_DOWNLOADING &&
                        model->update_page_url && model->update_page_url[0] &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_PAGE, NK_UI_STR(SETTINGS_OPEN_RELEASE_PAGE), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE);
                    }
                    /* A failed install leaves the checked ZIP to unpack by hand. */
                    if (step == PLAYER_UI_UPDATE_FAILED &&
                        model->update_failed_step == PLAYER_UI_UPDATE_INSTALLING &&
                        model->update_folder && model->update_folder[0] &&
                        nk_ui_button(ui, PLAYER_UI_ID_UPDATE_FOLDER, NK_UI_STR(SETTINGS_OPEN_FOLDER), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER);
                    }
                    break;
                default:
                    break;
            }
            if (step != PLAYER_UI_UPDATE_DOWNLOADING &&
                nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                             busy ? NK_UI_BUTTON_PRIMARY : 0u)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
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
        nk_ui_end_container(ui);
    }
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                *result = settings_op(PLAYER_UI_SETTINGS_BACK);
            }
            nk_ui_end_container(ui);
        }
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

/* Opens one option row, the focus stop: its name, and its tag beside the name, on the left. The
   caller adds the value on the right and closes the row. A blank row is in the list and in the
   walk with nothing drawn in it (settings_enhanced_row_blank). */
static bool settings_enhanced_row_begin(NkUi *ui, NkUiId id, const char *name, const char *tag,
                                        bool dimmed, uint32_t flags, float name_limit,
                                        NkUiId up, NkUiId down, bool blank) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool focused = nk_ui_button_focused(ui, id);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                 sizing_fixed(settings_enhanced_row_height(ui)), NK_UI_SPACE_3);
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
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (focused) nk_ui_focus_ring(ui, id, NK_UI_RADIUS_CONTROL);
    if (!blank) {
        nk_ui_text(ui, nk_ui_child_id(id, 2u),
                   nk_ui_text_clamp(ui, safe_text(name, ""), &name_style, name_limit, 1),
                   &name_style);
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
                                       bool blank, int *step, bool *activated) {
    bool focused;
    int keys;
    *step = 0;
    *activated = false;
    if (!settings_enhanced_row_begin(ui, id, name, NULL, false, NK_UI_BUTTON_OWNS_HORIZONTAL,
                                     width - box_width - 3.0f * NK_UI_SPACE_3, up, down,
                                     blank)) {
        return false;
    }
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

/* A part's row: its name, its tag, and every value it can take, the current one marked. When
   the values do not fit beside the name (a larger text size), or the part has more of them
   than PLAYER_ENHANCED_PART_MAX_CHOICES, the row shows "< value >" instead. Returns whether
   the row has focus. */
static bool settings_enhanced_part_row(NkUi *ui, const PlayerUiSettingsModel *model,
                                       const PlayerUiEnhancedRow *row, float width, NkUiId up,
                                       bool blank, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const bool title = model->enhanced_title != NULL;
    const int choice_count = row->label_count + (title ? 1 : 0);
    const int unavailable = row->unavailable_label > 0
        ? row->unavailable_label - 1 + (title ? 1 : 0) : -1;
    const bool boxed = choice_count <= PLAYER_ENHANCED_PART_MAX_CHOICES;
    const NkUiId id = PLAYER_UI_ID_ENHANCED_PART(row->part);
    const char *labels[PLAYER_ENHANCED_PART_MAX_CHOICES];
    NkUiTextStyle name_style = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    NkUiTextStyle tag_style = nk_ui_type(NK_UI_TYPE_LABEL_S, theme->muted);
    float inner = width - 2.0f * NK_UI_SPACE_3;
    float choices_width = 0.0f;
    float tag_width = row->tag != NULL
        ? ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, row->tag), &tag_style)) + 20.0f + NK_UI_SPACE_3
        : 0.0f;
    float name_width = ceilf(nk_ui_text_width(ui, safe_text(row->name, ""), &name_style));
    int selected = row->selected_index;
    int step = 0;
    int picked = -1;
    bool focused = false;
    bool activated = false;
    bool compact;
    if (choice_count <= 0) return false;
    if (selected < 0 || selected >= choice_count) selected = 0;
    if (boxed) {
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
    if (!settings_enhanced_row_begin(ui, id, row->name, row->tag, row->disabled,
                                     NK_UI_BUTTON_OWNS_HORIZONTAL,
                                     inner - NK_UI_SPACE_3 - tag_width - choices_width, up, 0u,
                                     blank)) {
        return false;
    }
    if (blank) {
        /* nothing: see settings_enhanced_row_blank */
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
                                         const char *value, const char *action, float width,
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
    if (!settings_enhanced_row_begin(ui, id, name, NULL, false, 0u, name_width + 1.0f, up, 0u,
                                     blank)) {
        return false;
    }
    focused = nk_ui_button_focused(ui, id);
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
    const char *scope;     /* on a game's page, whose value it is; NULL for none */
    bool value_muted;      /* the library's value on a game's page, or a dimmed row's */
} SettingsEnhancedDetail;

/* A thin thumb beside a list (or the panel's column) that scrolls: where the window on its
   content is. `id` is the track's, the thumb's ids its children. */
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
   so a line carries over; the wheel and a drag scroll it as any scroll container. Focus stays
   on the row: the panel is read, never focused. */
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
    if (offset < 0.0f) offset = 0.0f;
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
        if (detail->tag != NULL || detail->scope != NULL) {
            /* The tags wrap onto a second row where both do not fit (a larger text size). */
            const char *tags[2] = {detail->tag, detail->scope};
            NkUiTextStyle label = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_2);
            NkUiFlowRow flow;
            if (nk_ui_flow_begin(ui, &flow, SET_ID_TEXT + 0x708u, &row, column)) {
                for (int i = 0; i < 2; ++i) {
                    if (tags[i] == NULL) continue;
                    /* nk_ui_tag: its caps and 10 px either side. */
                    nk_ui_flow_item(ui, &flow,
                                    ceilf(nk_ui_text_width(ui, nk_ui_caps(ui, tags[i]), &label)) +
                                        20.0f);
                    nk_ui_tag(ui, SET_ID_TEXT + 0x704u + (uint32_t)i, tags[i]);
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

static void settings_enhanced_row_detail(SettingsEnhancedDetail *detail,
                                         const PlayerUiEnhancedRow *row, bool title,
                                         bool focused) {
    memset(detail, 0, sizeof(*detail));
    detail->focused = focused;
    detail->name = row->name;
    detail->value = row->value;
    detail->sentence = row->sentence;
    detail->note = row->disabled ? row->disabled_reason : NULL;
    detail->tag = row->tag;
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
   boundary that row is drawn blank, unless it has focus (it is about to scroll in). A list the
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

static bool settings_enhanced_row_blank(NkUi *ui, const SettingsEnhancedWindow *window,
                                        int place, NkUiId id) {
    return window->at_rest && !nk_ui_button_focused(ui, id) &&
           (place == window->first - 1 || place == window->first + window->count);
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
    const float row_height = settings_enhanced_row_height(ui);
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
                     2.0f * NK_UI_SPACE_3 + (i > 0 ? NK_UI_SPACE_1 : 0.0f);
        }
        if (inner - detail_width - NK_UI_SPACE_4 < strip) {
            detail_width = floorf(inner - NK_UI_SPACE_4 - strip);
        }
        if (detail_width < floorf(inner * 0.24f)) detail_width = floorf(inner * 0.24f);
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
        first_row = PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE;
    }
    ++tab_rows[PLAYER_UI_ENHANCED_GROUP_MOTION];
    if (model->texpack_row) {
        tab_rows[PLAYER_UI_ENHANCED_GROUP_PICTURE] += model->texpack_chosen ? 2 : 1;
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
                                    ENHANCED_PAGE_GAP : 0.0f) +
                      4.0f * ENHANCED_PAGE_GAP + ENHANCED_BOX_TOP + ENHANCED_BOX_PAD +
                      2.0f * row_height + ENHANCED_TABS_HEIGHT + 1.0f + 4.0f * ENHANCED_BOX_GAP +
                      2.0f * ENHANCED_LIST_PAD +
                      nk_ui_line_box(ui, NK_UI_CONTROL_HEIGHT, &label);
        /* The last row has no divider under it. */
        visible_rows = (int)floorf((page_room - fixed + 1.0f) / pitch);
        if (visible_rows > most_rows) visible_rows = most_rows;
        if (visible_rows < 2) visible_rows = most_rows < 2 ? most_rows : 2;
    }
    page = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), ENHANCED_PAGE_GAP);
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
                                               0u, 0u, false, &step, &activated)) {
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
                                               row_width, box_width, 0u, active_tab_id, false,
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
                            if ((int)row->group != active_group) continue;
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_part_row(
                                ui, model, row, row_width,
                                placed.listed == 0 ? active_tab_id : 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id),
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
                                settings_enhanced_row_blank(ui, &window, placed.listed, id),
                                &step, &activated);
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
                            model->texpack_row) {
                            const char *pack = safe_text(model->texpack_value, NK_UI_STR(SETTINGS_NONE));
                            NkUiId id = PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE;
                            bool focused;
                            settings_enhanced_list_divider(ui, &placed);
                            focused = settings_enhanced_action_row(
                                ui, id, NK_UI_STR(SETTINGS_TEXTURE_PACK_FOLDER), model->texpack_value,
                                    NK_UI_STR(SETTINGS_CHOOSE),
                                row_width, placed.listed == 0 ? active_tab_id : 0u,
                                settings_enhanced_row_blank(ui, &window, placed.listed, id),
                                result, PLAYER_UI_SETTINGS_CHOOSE_TEXPACK);
                            if (focused) {
                                settings_enhanced_control_detail(&detail, NK_UI_STR(SETTINGS_TEXTURE_PACK_FOLDER),
                                                                 pack, model->texpack_sentence,
                                                                 NULL, NK_UI_STR(SETTINGS_THIS_GAME));
                                have_detail = true;
                            }
                            settings_enhanced_list_added(&placed, id, focused);
                            if (model->texpack_chosen) {
                                id = PLAYER_UI_ID_SETTINGS_TEXPACK_REMOVE;
                                settings_enhanced_list_divider(ui, &placed);
                                focused = settings_enhanced_action_row(
                                    ui, id, NK_UI_STR(SETTINGS_REMOVE_TEXTURE_PACK), NULL,
                                        NK_UI_STR(SETTINGS_REMOVE), row_width, 0u,
                                    settings_enhanced_row_blank(ui, &window, placed.listed, id),
                                    result, PLAYER_UI_SETTINGS_REMOVE_TEXPACK);
                                if (focused) {
                                    settings_enhanced_control_detail(
                                        &detail, NK_UI_STR(SETTINGS_REMOVE_TEXTURE_PACK), pack,
                                        NK_UI_STR(SETTINGS_TEXTURE_PACK_REMOVAL_EXPLANATION),
                                        NULL, NK_UI_STR(SETTINGS_THIS_GAME));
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
           that the list stays where the wheel or a drag puts it, focused row or not. */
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
            /* A frame before the list's first layout knows no offset and does not count. */
            if (s_enhanced_pad.frames > 0 && nk_ui_scroll_state(ui, list_id, &state)) {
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
    /* As deep as a focus ring reaches outside its row, so the ring of the row above or
       below (past the 1 px divider) never crosses this row's lines. */
    row.padding_top = row.padding_bottom = NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (!blank) {
        style.fill_rgba = nk_ui_pressed(ui, id) ? theme->pressed
                          : focused || nk_ui_hovered(ui, id) ? theme->surface_high : 0u;
    }
    nk_ui_register_button_between(ui, id, 0u, up, down);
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
   server, the list's): its neighbours, named, because a move by position skips a row the list
   has scrolled out of view. 0 past either end: by position (Back below). */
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

/* At rest the list's top edge lies on an item's top: an item the edge would cut is drawn blank
   (settings_online_play_cut), which would leave a gap there. Once the wheel, a drag or focus
   has moved the list, it is moved on to the nearest item boundary: up to show the cut item
   whole, unless that would push the focused control past the foot, else down past it. Scrolled
   to its end it stays there, where the last item rests whole on the foot. `items` are the ids
   of everything the list holds, in any order. */
static void settings_online_play_snap(NkUi *ui, const NkUiId *items, size_t count) {
    const NkUiId focused = nk_ui_focused(ui);
    NkUiScrollState state;
    NkUiRect view;
    NkUiRect rect;
    NkUiRect mark;
    float top;
    float offset;
    if (s_online_play_row.frames > 0 || nk_ui_scroll_in_motion(ui) ||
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

/* The consent card is taller than the window at the smallest window or a larger text size, and
   its focus starts on its buttons at the foot. Page Up and Page Down (the pad's triggers) scroll
   it a view less one line, so its first lines and the server's name can be read by keyboard or
   controller before choosing; the wheel, a drag and touch scroll it as any card does. Returns
   whether the card scrolls, so it can say how. */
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
    if (fabsf(offset - start) >= 0.5f) nk_ui_scroll_to(ui, scroller, offset);
    return known && state.max_offset > 0.5f;
}

static bool settings_online_play_card_scroll(NkUi *ui) {
    return settings_card_scroll(ui, FLOW_ID_CARD);
}

/* The most a consent card's scrolling text may take: what the card, at most the room between
   the bars (scr_flow_begin), leaves after its fixed lines and buttons, as the last layout
   measured them (the card's content less the text's own height). Before a first layout, half
   the card; never under three lines, so a window too small for that scrolls the card too. */
static float settings_consent_text_max(NkUi *ui, NkUiId text, float height) {
    const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    const float least = 3.0f * nk_ui_line_height(ui, &body);
    const float card = height - NK_UI_TOP_BAR_HEIGHT - NK_UI_PROMPT_BAR_HEIGHT -
                       2.0f * NK_UI_SPACE_4;
    NkUiScrollState card_state;
    NkUiScrollState text_state;
    float room = card * 0.5f;
    if (nk_ui_scroll_state(ui, FLOW_ID_CARD, &card_state) &&
        nk_ui_scroll_state(ui, text, &text_state)) {
        room = card - (card_state.viewport + card_state.max_offset - text_state.viewport);
    }
    return room > least ? floorf(room) : least;
}

static void settings_dialog(NkUi *ui, const PlayerUiSettingsModel *model, float width,
                            float height, PlayerUiAction *result) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK_TO_SETTINGS)}
    };
    static const NkUiPromptItem enhanced_prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)}, {NK_UI_PROMPT_ACT_TAB_PREV, NK_UI_STR(SETTINGS_PREV_TAB)},
        {NK_UI_PROMPT_ACT_TAB_NEXT, NK_UI_STR(SETTINGS_NEXT_TAB)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_CHANGE_VALUE)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_BACK)}
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    float inner = scr_flow_begin(ui, width, height,
                                 model->page == PLAYER_UI_SETTINGS_PAGE_ACE ? 1120.0f
                                 /* The picker: its hint on one line under the intro. */
                                 : model->page == PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS
                                     ? 840.0f
                                     : 760.0f);
    if (inner <= 0.0f) return;
    switch (model->page) {
    case PLAYER_UI_SETTINGS_PAGE_ONLINE:
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_SECTION), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_TITLE), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_ONLINE_LEAD), NK_UI_TYPE_BODY_S,
                        theme->muted);
        if (scr_wizard_box_begin(ui, 0u)) {
            settings_online_rows(ui, model, width, inner - 32.0f, result);
            nk_ui_end_container(ui);
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    case PLAYER_UI_SETTINGS_PAGE_CHEAT_DB:
    case PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM: {
        const bool confirm = model->page == PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM;
        const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
        const float text_width = inner - 2.0f * NK_UI_SPACE_4;
        const char *cheat_title = NK_UI_STR(SETTINGS_CHEAT_DB);
        if (confirm) {
            cheat_title = model->cheat_db_import
                ? NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT_CONFIRM_TITLE)
                : (model->cheat_db_replace
                       ? NK_UI_STR(SETTINGS_CHEAT_DB_REPLACE_CONFIRM_TITLE)
                       : NK_UI_STR(SETTINGS_CHEAT_DB_DOWNLOAD_CONFIRM_TITLE));
        }
        nk_ui_text_role(ui, FLOW_ID_TITLE, cheat_title, NK_UI_TYPE_TITLE,
                        theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            if (!confirm) {
                const char *lead = model->cheat_db_download_available
                    ? NK_UI_STR(SETTINGS_CHEAT_DB_DOWNLOAD_LEAD) : NK_UI_STR(SETTINGS_CHEAT_DB_OFFLINE);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x7D0u,
                                nk_ui_text_break(ui, lead, &body, text_width),
                                NK_UI_TYPE_BODY_S, theme->paper);
                if (model->cheat_db_status && model->cheat_db_status[0]) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x7D1u,
                                    nk_ui_text_break(ui, model->cheat_db_status, &body, text_width),
                                    NK_UI_TYPE_BODY_S, theme->paper);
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
        NkUiLayout actions = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fit(), sizing_fit(), NK_UI_SPACE_2);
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
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_FETCH_CHEAT_DB_SOURCES);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_CHEAT_DB_IMPORT,
                                 NK_UI_STR(SETTINGS_CHEAT_DB_IMPORT), 0u)) {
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
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_PLAY),
                        NK_UI_TYPE_TITLE, theme->paper);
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
            nk_ui_text_role(ui, SET_ID_TEXT + 0x614u, console_line, NK_UI_TYPE_BODY_S,
                            theme->muted);
            if (model->online_play_console_note && model->online_play_console_note[0]) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x615u, model->online_play_console_note,
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_text_role(ui, SET_ID_TEXT + 0x60Cu,
                            safe_text(model->online_play_status,
                                      NK_UI_STR(SETTINGS_ONLINE_PLAY_OFF_STATUS)),
                            NK_UI_TYPE_BODY_S,
                            model->online_play ? theme->ready : theme->muted);
            nk_ui_end_container(ui);
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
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
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD: {
        /* The consent card (owner's wording of 2026-11-19 and 2026-11-20): it names the exact
           server each time, and it is the only way Online play turns on. */
        char server_line[NK_ADHOC_SERVER_MAX_LEN +
                         sizeof(NK_UI_STR(SETTINGS_ONLINE_CONSENT_EXACT_HOST_AND_PORTS_FORMAT)) + 10u];
        char nickname_line[160];
        const char *server = safe_text(model->online_play_card_server, NK_ADHOC_DEFAULT_SERVER);
        const bool scrolls = settings_online_play_card_scroll(ui);
        const NkUiTextStyle eyebrow_style = nk_ui_type(NK_UI_TYPE_EYEBROW, 0u);
        const NkUiTextStyle line_style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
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
        /* The login sends the console nickname, the registry's owner_name: this setting unless
           a game saved its own there (hle_network.c adhoc_fill_nickname). */
        snprintf(nickname_line, sizeof(nickname_line),
                 NK_UI_STR(SETTINGS_ONLINE_CONSENT_NICKNAME_FORMAT),
                 safe_text(model->nickname, NK_NICKNAME_DEFAULT));
        /* The eyebrow names the server where it fits on its one line; a host too long for it
           (a player's own) is named whole in the card's first line, broken inside the host
           where it is wider than the box. */
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND,
                         nk_ui_text_width(ui, nk_ui_caps(ui, server), &eyebrow_style) +
                                 2.0f * NK_UI_SPACE_5 <= inner
                             ? server : NK_UI_STR(SETTINGS_ONLINE_PLAY),
                         theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ONLINE_CONSENT_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_ONLINE_CONSENT_LEAD),
                        NK_UI_TYPE_BODY_S, theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x780u,
                            nk_ui_text_break(ui, server_line, &line_style, inner - 32.0f),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x781u, NK_UI_STR(SETTINGS_ONLINE_CONSENT_DATA_HEADING),
                            NK_UI_TYPE_BODY, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x782u, nickname_line, NK_UI_TYPE_BODY_S,
                            theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x783u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_GAME_ID),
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
            nk_ui_text_role(ui, SET_ID_TEXT + 0x789u,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_PUBLIC_STATUS),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Au,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_PLAINTEXT),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Fu,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_SERVER_LIST_FETCH),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Bu,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_UNSHARED_DATA),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Cu,
                            NK_UI_STR(SETTINGS_ONLINE_CONSENT_OPT_IN),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_end_container(ui);
        }
        if (scrolls) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0x78Du,
                            NK_UI_STR(SETTINGS_CONSENT_SCROLL_HINT),
                            NK_UI_TYPE_CAPTION, theme->muted);
        }
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_TURN_ON, NK_UI_STR(SETTINGS_TURN_ON),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW, NK_UI_STR(SETTINGS_NOT_NOW), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_ONLINE_PLAY_CHANGE_SERVER, NK_UI_STR(SETTINGS_CHANGE_SERVER),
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
        text_box.height.max = settings_consent_text_max(ui, consent_text, height);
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
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_ACHIEVEMENTS_CONSENT_TITLE),
                        NK_UI_TYPE_TITLE, theme->paper);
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
        {
            char sign_in_lead[512];
            (void)snprintf(sign_in_lead, sizeof(sign_in_lead),
                           NK_UI_STR(SETTINGS_ACHIEVEMENTS_SIGN_IN_LEAD_FORMAT),
                           settings_credential_store(model));
            nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_frame_text(ui, sign_in_lead),
                            NK_UI_TYPE_BODY_S, theme->paper);
        }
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
        {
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
        }
        memset(stars, 0, sizeof(stars));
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
        NkUiId order[PLAYER_UI_ONLINE_PLAY_SERVERS_MAX + 1u];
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
        if (list_room < 2.0f * ENHANCED_LIST_PAD + 2.0f * settings_online_play_row_height(ui) +
                            nk_ui_line_height(ui, &eyebrow)) {
            list_room = 0.0f;
        }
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
            if (pass == 0) order[order_count++] = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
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
            NkUiId items[PLAYER_UI_ONLINE_PLAY_SERVERS_MAX + 12u];
            size_t item_count = 0u;
            items[item_count++] = SET_ID_ONLINE_PLAY_OWN_LINE;
            if (model->online_play) {
                items[item_count++] = SET_ID_ONLINE_PLAY_HEADING + 2u;
                items[item_count++] = SET_ID_TEXT + 0x7F4u;
                if (any_listed) items[item_count++] = SET_ID_TEXT + 0x7F5u;
            } else {
                items[item_count++] = SET_ID_ONLINE_PLAY_OFF_LINE;
            }
            for (size_t i = 0u; i < order_count; ++i) {
                if (order[i] != PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER) {
                    items[item_count++] = order[i];
                }
            }
            settings_online_play_snap(ui, items, item_count);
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
                                                  NK_UI_FOCUS_RING_GAP + NK_UI_FOCUS_RING_WIDTH,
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
                                 model->online_play_list_busy ? NK_UI_BUTTON_DISABLED : 0u)) {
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
    case PLAYER_UI_SETTINGS_PAGE_ACE:
        settings_ace(ui, model, inner, height, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_NOTICES: {
        size_t tool_count = model->tool_count < PLAYER_UI_SETTINGS_TOOLS
            ? model->tool_count : PLAYER_UI_SETTINGS_TOOLS;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SHARED_NAV_ABOUT), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_LICENSES_TITLE), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_NOTICES_LICENCE_SUMMARY),
                        NK_UI_TYPE_BODY_S, theme->paper);
        if (scr_wizard_box_begin(ui, 0u)) {
            if (tool_count == 0u) {
                nk_ui_text_role(ui, SET_ID_TEXT + 0x9Fu,
                                NK_UI_STR(SETTINGS_NOTICES_NO_DOWNLOADED_TOOLS),
                                NK_UI_TYPE_BODY_S, theme->muted);
            } else {
                char heading[96];
                struct { char lic[32]; size_t count; } tallies[PLAYER_UI_SETTINGS_TOOLS];
                size_t tally_count = 0u;
                size_t other_count = 0u;
                if (tool_count == 1u) {
                    (void)snprintf(heading, sizeof(heading), "%s",
                                   NK_UI_STR(SETTINGS_NOTICES_TOOLS_SINGLE));
                } else {
                    (void)snprintf(heading, sizeof(heading),
                                   NK_UI_STR(SETTINGS_NOTICES_TOOLS_COUNT_FORMAT), tool_count);
                }
                nk_ui_text_role(ui, SET_ID_TEXT + 0x9Eu, nk_ui_frame_text(ui, heading),
                                NK_UI_TYPE_BODY_S, theme->paper);
                for (size_t i = 0u; i < tool_count; ++i) {
                    const char *entry = safe_text(model->tools[i], "");
                    const char *sep = strstr(entry, " \xC2\xB7 ");
                    const char *lic = sep != NULL ? sep + 4 : entry;
                    bool compound = strstr(lic, " AND ") != NULL || strstr(lic, " OR ") != NULL ||
                                    strstr(lic, " WITH ") != NULL || strlen(lic) >= 28u ||
                                    lic[0] == '\0';
                    if (compound) {
                        ++other_count;
                    } else {
                        size_t found = tally_count;
                        for (size_t t = 0u; t < tally_count; ++t) {
                            if (strcmp(tallies[t].lic, lic) == 0) {
                                found = t;
                                break;
                            }
                        }
                        if (found < tally_count) {
                            ++tallies[found].count;
                        } else if (tally_count < PLAYER_UI_SETTINGS_TOOLS) {
                            (void)snprintf(tallies[tally_count].lic,
                                           sizeof(tallies[tally_count].lic), "%s", lic);
                            tallies[tally_count].count = 1u;
                            ++tally_count;
                        } else {
                            ++other_count;
                        }
                    }
                }
                /* Sort tallies descending by count, emit up to 3 simple chips and fold any
                   remaining / compound expressions into Compound / other. */
                for (size_t i = 0u; i < tally_count; ++i) {
                    for (size_t j = i + 1u; j < tally_count; ++j) {
                        if (tallies[j].count > tallies[i].count) {
                            char tmp_lic[32];
                            size_t tmp_n = tallies[i].count;
                            memcpy(tmp_lic, tallies[i].lic, sizeof(tmp_lic));
                            memcpy(tallies[i].lic, tallies[j].lic, sizeof(tmp_lic));
                            tallies[i].count = tallies[j].count;
                            memcpy(tallies[j].lic, tmp_lic, sizeof(tmp_lic));
                            tallies[j].count = tmp_n;
                        }
                    }
                }
                {
                    size_t shown_chips = tally_count < 3u ? tally_count : 3u;
                    NkUiFlowRow chips_flow;
                    NkUiLayout chip_row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                                      NK_UI_SPACE_2);
                    for (size_t i = shown_chips; i < tally_count; ++i) {
                        other_count += tallies[i].count;
                    }
                    if (nk_ui_flow_begin(ui, &chips_flow, SET_ID_TEXT + 0x9Du, &chip_row,
                                         inner - 32.0f)) {
                        for (size_t i = 0u; i < shown_chips; ++i) {
                            char chip[64];
                            (void)snprintf(chip, sizeof(chip),
                                           NK_UI_STR(SETTINGS_NOTICES_CHIP_FORMAT),
                                           tallies[i].lic, tallies[i].count);
                            nk_ui_flow_item(ui, &chips_flow, 160.0f);
                            nk_ui_tag(ui, (NkUiId)(SET_ID_TEXT + 0x90u + (NkUiId)i),
                                      nk_ui_frame_text(ui, chip));
                        }
                        if (other_count > 0u) {
                            char other[64];
                            (void)snprintf(other, sizeof(other),
                                           NK_UI_STR(SETTINGS_NOTICES_OTHER_COUNT_FORMAT),
                                           other_count);
                            nk_ui_flow_item(ui, &chips_flow, 180.0f);
                            nk_ui_tag(ui, SET_ID_TEXT + 0x95u, nk_ui_frame_text(ui, other));
                        }
                        nk_ui_flow_end(ui, &chips_flow);
                    }
                }
                if (model->notices_all_open) {
                    NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                                  NK_UI_SPACE_2);
                    NkUiTextStyle lic_style = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
                    list.height.max = 200.0f;
                    list.scroll = true;
                    list.padding_top = NK_UI_SPACE_2;
                    if (nk_ui_begin_container(ui, SET_ID_TEXT + 0x9Cu, &list, NULL)) {
                        for (size_t i = 0u; i < tool_count; ++i) {
                            const char *entry = safe_text(model->tools[i], "");
                            const char *sep = strstr(entry, " \xC2\xB7 ");
                            if (sep != NULL) {
                                char name_ver[160];
                                size_t nlen = (size_t)(sep - entry);
                                if (nlen >= sizeof(name_ver)) nlen = sizeof(name_ver) - 1u;
                                memcpy(name_ver, entry, nlen);
                                name_ver[nlen] = '\0';
                                nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0x100u + (NkUiId)(i * 2u)),
                                                nk_ui_frame_text(ui, name_ver),
                                                NK_UI_TYPE_BODY_S, theme->paper);
                                nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0x101u + (NkUiId)(i * 2u)),
                                                nk_ui_text_break(ui, sep + 4, &lic_style,
                                                                 inner - 48.0f),
                                                NK_UI_TYPE_CAPTION, theme->muted);
                            } else {
                                nk_ui_text_role(ui, (NkUiId)(SET_ID_TEXT + 0x100u + (NkUiId)(i * 2u)),
                                                nk_ui_text_break(ui, entry, &lic_style,
                                                                 inner - 48.0f),
                                                NK_UI_TYPE_BODY_S, theme->paper);
                            }
                        }
                        nk_ui_end_container(ui);
                    }
                }
            }
            nk_ui_end_container(ui);
        }
        {
            NkUiFlowRow act_flow;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &act_flow, FLOW_ID_ACTIONS, &row, inner)) {
                if (tool_count > 0u) {
                    char toggle_label[64];
                    if (model->notices_all_open) {
                        (void)snprintf(toggle_label, sizeof(toggle_label), "%s",
                                       NK_UI_STR(SETTINGS_NOTICES_HIDE_ALL));
                    } else if (tool_count == 1u) {
                        (void)snprintf(toggle_label, sizeof(toggle_label), "%s",
                                       NK_UI_STR(SETTINGS_NOTICES_SEE_ALL_SINGLE));
                    } else {
                        (void)snprintf(toggle_label, sizeof(toggle_label),
                                       NK_UI_STR(SETTINGS_NOTICES_SEE_ALL_FORMAT), tool_count);
                    }
                    nk_ui_flow_item(ui, &act_flow, nk_ui_button_width(ui, toggle_label, 0u));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_NOTICES_TOGGLE,
                                     nk_ui_frame_text(ui, toggle_label), 0u)) {
                        if (model->notices_all_open_out != NULL) {
                            *model->notices_all_open_out = !model->notices_all_open;
                        }
                    }
                    nk_ui_flow_item(ui, &act_flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_OPEN_LICENCE_TEXTS), 0u));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_LICENSE_TEXTS,
                                     NK_UI_STR(SETTINGS_OPEN_LICENCE_TEXTS), 0u)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS);
                    }
                }
                nk_ui_flow_item(ui, &act_flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK),
                                                   NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_flow_end(ui, &act_flow);
            }
        }
        nk_ui_text_role(ui, SET_ID_TEXT + 0xF0u,
                        NK_UI_STR(SHARED_TRADEMARK_NOTICE),
                        NK_UI_TYPE_CAPTION, theme->muted);
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE: {
        /* #1306: Build group + On this device aligned 3-row storage box. */
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_CAT_STORAGE), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_BUILD_TOOLS_AND_CACHE), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(SETTINGS_BUILD_CACHE_LEAD),
                        NK_UI_TYPE_BODY_S, theme->muted);
        nk_ui_eyebrow(ui, SET_ID_TEXT + 0xC9u, NK_UI_STR(SETTINGS_BUILD_CACHE_GROUP_BUILD));
        if (scr_wizard_box_begin(ui, 0u)) {
            const WizardRow rows[] = {
                {NK_UI_STR(SETTINGS_SHARE_LIBRARIES), settings_on_off(model->share_system_libraries),
                 NK_UI_STR(SETTINGS_BUILD_CACHE_SHARE_LIBRARIES_EXPLANATION)},
                {NK_UI_STR(SETTINGS_BUILD_SPEED), safe_text(model->build_speed, NK_UI_STR(SETTINGS_BALANCED)),
                 safe_text(model->build_speed_sentence, "")}
            };
            WizardColumn column = scr_wizard_column(ui, rows, sizeof(rows) / sizeof(rows[0]),
                                                    inner - 32.0f, false);
            if (scr_wizard_switch(ui, PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES, SET_ID_TEXT + 0xC0u,
                              rows[0].name, rows[0].sentence,
                              model->share_system_libraries, inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_TOGGLE_SHARE_LIBRARIES);
            }
            if (scr_wizard_value(ui, PLAYER_UI_ID_SETTINGS_BUILD_SPEED, SET_ID_TEXT + 0xC4u,
                                 rows[1].name, rows[1].value, rows[1].sentence, false,
                                 inner - 32.0f, &column)) {
                *result = settings_op(PLAYER_UI_SETTINGS_CYCLE_BUILD_SPEED);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_eyebrow(ui, SET_ID_TEXT + 0xCAu, NK_UI_STR(SETTINGS_BUILD_CACHE_GROUP_STORAGE));
        {
            NkUiLayout sbox = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_2);
            NkUiStyle sstyle;
            memset(&sstyle, 0, sizeof(sstyle));
            sstyle.fill_rgba = theme->surface;
            sstyle.border_rgba = theme->line_strong;
            sstyle.border_width = NK_UI_BORDER_HAIRLINE;
            sstyle.corner_radius = NK_UI_RADIUS_CONTROL;
            sbox.padding_top = sbox.padding_bottom = NK_UI_SPACE_3;
            sbox.padding_left = sbox.padding_right = NK_UI_SPACE_4;
            if (nk_ui_begin_container(ui, SET_ID_TEXT + 0xCBu, &sbox, &sstyle)) {
                const struct {
                    const char *name;
                    const char *size;
                    NkUiId btn_id;
                    const char *verb;
                    PlayerUiSettingsOp op;
                } storage_rows[3] = {
                    {NK_UI_STR(SETTINGS_STORAGE_COMPILED_CACHE),
                     safe_text(model->shared_library_cache_size, NK_UI_STR(SETTINGS_SIZE_UNKNOWN)),
                     PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES, NK_UI_STR(SETTINGS_ACTION_CLEAR),
                     PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES},
                    {NK_UI_STR(SETTINGS_STORAGE_BUILD_TOOLS),
                     safe_text(model->build_tools_size, NK_UI_STR(SETTINGS_SIZE_UNKNOWN)),
                     PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS, NK_UI_STR(SETTINGS_ACTION_REMOVE),
                     PLAYER_UI_SETTINGS_OPEN_REMOVE_TOOLS},
                    {NK_UI_STR(SETTINGS_STORAGE_COVER_ART),
                     safe_text(model->cover_art_cache_size, NK_UI_STR(SETTINGS_SIZE_UNKNOWN)),
                     PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART,
                     model->download_cover_art ? NK_UI_STR(SETTINGS_ACTION_CLEAR_AND_REFRESH)
                                               : NK_UI_STR(SETTINGS_ACTION_CLEAR),
                     PLAYER_UI_SETTINGS_REFRESH_COVER_ART}
                };
                for (size_t i = 0u; i < 3u; ++i) {
                    NkUiLayout srow = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                                  NK_UI_SPACE_3);
                    NkUiId base = (NkUiId)(SET_ID_TEXT + 0xD0u + (NkUiId)(i * 4u));
                    srow.align_y = NK_UI_ALIGN_CENTER;
                    if (nk_ui_begin_container(ui, base, &srow, NULL)) {
                        nk_ui_text_role(ui, base + 1u, storage_rows[i].name, NK_UI_TYPE_BODY_S,
                                        theme->paper);
                        nk_ui_spacer(ui, base + 2u, sizing_grow(), sizing_fixed(1.0f));
                        nk_ui_text_role(ui, base + 3u, storage_rows[i].size, NK_UI_TYPE_DATA,
                                        theme->muted);
                        if (nk_ui_button(ui, storage_rows[i].btn_id, storage_rows[i].verb,
                                         NK_UI_BUTTON_SMALL)) {
                            *result = settings_op(storage_rows[i].op);
                        }
                        nk_ui_end_container(ui);
                    }
                }
                nk_ui_end_container(ui);
            }
        }
        if (model->notice != NULL && model->notice[0] != '\0') {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
            nk_ui_text(ui, SET_ID_TEXT + 0xCCu,
                       nk_ui_text_clamp(ui, model->notice, &text, inner - 32.0f, 2), &text);
        }
        {
            NkUiFlowRow act_flow;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &act_flow, FLOW_ID_ACTIONS, &row, inner)) {
                nk_ui_flow_item(ui, &act_flow,
                                nk_ui_button_width(ui, NK_UI_STR(ABOUT_NOTICES), 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_NOTICES, NK_UI_STR(ABOUT_NOTICES), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_OPEN_NOTICES);
                }
                nk_ui_flow_item(ui, &act_flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK),
                                                   NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_flow_end(ui, &act_flow);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_UPDATES:
        settings_updates(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT:
        settings_problem_report(ui, model, inner, result);
        break;
    case PLAYER_UI_SETTINGS_PAGE_FONTS: {
        const bool pc = player_ui_host_is_pc(model->host);
        unsigned own_count = model->font_own_count;
        char state_buf[128];
        const char *state_line;
        if (own_count == 0u && model->fonts_all_own) {
            own_count = 18u;
        }
        if (model->font_summary != NULL && model->font_summary[0] != '\0') {
            state_line = model->font_summary;
        } else if (own_count >= 18u) {
            state_line = NK_UI_STR(SETTINGS_PSP_FONTS_STATE_ALL);
        } else if (own_count > 0u) {
            (void)snprintf(state_buf, sizeof(state_buf),
                           NK_UI_STR(SETTINGS_PSP_FONTS_STATE_SOME_FORMAT), own_count);
            state_line = nk_ui_frame_text(ui, state_buf);
        } else {
            state_line = NK_UI_STR(SETTINGS_PSP_FONTS_STATE_NONE);
        }
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(SETTINGS_CAT_STORAGE), theme->accent_dark);
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_PSP_FONTS), NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_PSP_FONTS_LEAD),
                        NK_UI_TYPE_BODY_S, theme->muted);
        nk_ui_text_role(ui, SET_ID_TEXT + 0xDDu, state_line, NK_UI_TYPE_BODY_S,
                        own_count >= 18u ? theme->ready : theme->paper);
        if (model->font_message != NULL && model->font_message[0] != '\0') {
            nk_ui_text_role(ui, SET_ID_TEXT + 0xDCu, model->font_message, NK_UI_TYPE_CAPTION,
                            note_rgba(theme, model->font_message_kind));
        }
        /* Primary import slot: Get fonts from my PSP on PC, Choose font files on devices. */
        if (pc) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_PSP_FONTS,
                             NK_UI_STR(SETTINGS_GET_FONTS_FROM_MY_PSP),
                             NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_LARGE)) {
                *result = settings_op(PLAYER_UI_SETTINGS_PSP_FONTS);
            }
        } else {
            if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_IMPORT_FONTS,
                             NK_UI_STR(SETTINGS_CHOOSE_FONT_FILES),
                             NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_LARGE)) {
                *result = settings_op(PLAYER_UI_SETTINGS_IMPORT_FONTS);
            }
        }
        nk_ui_eyebrow(ui, SET_ID_TEXT + 0xD8u, NK_UI_STR(SETTINGS_PSP_FONTS_OTHER_WAYS));
        {
            NkUiFlowRow other_flow;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_2);
            if (nk_ui_flow_begin(ui, &other_flow, SET_ID_TEXT + 0xD9u, &row, inner)) {
                const char *guide_lbl = model->fonts_guide_open
                    ? NK_UI_STR(SETTINGS_PSP_FONTS_HIDE_GUIDE)
                    : NK_UI_STR(SETTINGS_PSP_FONTS_COPY_GUIDE);
                if (pc) {
                    nk_ui_flow_item(ui, &other_flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_CHOOSE_FONT_FILES),
                                                       NK_UI_BUTTON_SMALL));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_IMPORT_FONTS,
                                     NK_UI_STR(SETTINGS_CHOOSE_FONT_FILES), NK_UI_BUTTON_SMALL)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_IMPORT_FONTS);
                    }
                }
                nk_ui_flow_item(ui, &other_flow,
                                nk_ui_button_width(ui, guide_lbl, NK_UI_BUTTON_SMALL));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_FONTS_GUIDE, guide_lbl,
                                 NK_UI_BUTTON_SMALL)) {
                    if (model->fonts_guide_open_out != NULL) {
                        *model->fonts_guide_open_out = !model->fonts_guide_open;
                    }
                }
                if (own_count > 0u) {
                    nk_ui_flow_item(ui, &other_flow,
                                    nk_ui_button_width(ui, NK_UI_STR(SETTINGS_REMOVE_IMPORTED_FONTS),
                                                       NK_UI_BUTTON_SMALL));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_REMOVE_FONTS,
                                     NK_UI_STR(SETTINGS_REMOVE_IMPORTED_FONTS),
                                     NK_UI_BUTTON_SMALL)) {
                        *result = settings_op(PLAYER_UI_SETTINGS_REMOVE_FONTS);
                    }
                }
                nk_ui_flow_end(ui, &other_flow);
            }
        }
        if (model->fonts_guide_open && scr_wizard_box_begin(ui, 0u)) {
            nk_ui_text_role(ui, SET_ID_TEXT + 0xDAu,
                            pc ? NK_UI_STR(SETTINGS_PSP_FONTS_GUIDE_PC)
                               : NK_UI_STR(SETTINGS_PSP_FONTS_GUIDE_DEVICE),
                            NK_UI_TYPE_BODY_S, theme->muted);
            nk_ui_end_container(ui);
        }
        {
            NkUiFlowRow foot_flow;
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            char files_lbl[64];
            if (model->fonts_details_open) {
                (void)snprintf(files_lbl, sizeof(files_lbl), "%s",
                               NK_UI_STR(SETTINGS_PSP_FONTS_HIDE_FILES));
            } else {
                (void)snprintf(files_lbl, sizeof(files_lbl),
                               NK_UI_STR(SETTINGS_PSP_FONTS_FILES_FORMAT), own_count);
            }
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_flow_begin(ui, &foot_flow, FLOW_ID_ACTIONS, &row, inner)) {
                nk_ui_flow_item(ui, &foot_flow,
                                nk_ui_button_width(ui, files_lbl, NK_UI_BUTTON_SMALL));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_FONTS_FILES,
                                 nk_ui_frame_text(ui, files_lbl), NK_UI_BUTTON_SMALL)) {
                    if (model->fonts_details_open_out != NULL) {
                        *model->fonts_details_open_out = !model->fonts_details_open;
                    }
                }
                nk_ui_flow_item(ui, &foot_flow,
                                nk_ui_button_width(ui, NK_UI_STR(SETTINGS_BACK), 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_BACK), 0u)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                }
                nk_ui_flow_end(ui, &foot_flow);
            }
        }
        if (model->fonts_details_open && model->font_line_count > 0u) {
            /* Single-column structured list: [Group · Filename] left, [Original / Substitute]
               right. Zero nk_ui_text_clamp truncation at 1280x800 and 960x540 150%. */
            NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_1);
            NkUiStyle lstyle;
            memset(&lstyle, 0, sizeof(lstyle));
            lstyle.fill_rgba = theme->surface;
            lstyle.border_rgba = theme->line_strong;
            lstyle.border_width = NK_UI_BORDER_HAIRLINE;
            lstyle.corner_radius = NK_UI_RADIUS_CONTROL;
            list.padding_top = list.padding_bottom = NK_UI_SPACE_2;
            list.padding_left = list.padding_right = NK_UI_SPACE_3;
            if (nk_ui_begin_container(ui, SET_ID_TEXT + 0xD0u, &list, &lstyle)) {
                /* Show Japanese and Korean first, then Latin 1..16, matching the spec so the
                   two slots with rare-character caveats are immediately visible on expand. */
                size_t order[18];
                size_t order_count = 0u;
                size_t total_items = model->font_line_count < 18u ? model->font_line_count : 18u;
                for (size_t i = 0u; i < total_items; ++i) {
                    const char *raw = safe_text(model->font_lines[i], "");
                    if (strncmp(raw, "Japanese", 8u) == 0) order[order_count++] = i;
                }
                for (size_t i = 0u; i < total_items; ++i) {
                    const char *raw = safe_text(model->font_lines[i], "");
                    if (strncmp(raw, "Korean", 6u) == 0) order[order_count++] = i;
                }
                for (size_t i = 0u; i < total_items; ++i) {
                    const char *raw = safe_text(model->font_lines[i], "");
                    if (strncmp(raw, "Japanese", 8u) != 0 && strncmp(raw, "Korean", 6u) != 0) {
                        order[order_count++] = i;
                    }
                }
                for (size_t idx = 0u; idx < order_count; ++idx) {
                    size_t item = order[idx];
                    const char *raw = safe_text(model->font_lines[item], "");
                    bool original = strstr(raw, "your PSP") != NULL ||
                                    strstr(raw, "exact ") != NULL ||
                                    strstr(raw, "Original") != NULL;
                    char left[64];
                    NkUiLayout r = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                               NK_UI_SPACE_2);
                    NkUiId base = (NkUiId)(SET_ID_TEXT + 0x400u + (NkUiId)(idx * 4u));
                    if (strncmp(raw, "Japanese", 8u) == 0) {
                        (void)snprintf(left, sizeof(left), "%s",
                                       NK_UI_STR(SETTINGS_FONTS_SLOT_JAPANESE));
                    } else if (strncmp(raw, "Korean", 6u) == 0) {
                        (void)snprintf(left, sizeof(left), "%s",
                                       NK_UI_STR(SETTINGS_FONTS_SLOT_KOREAN));
                    } else if (strncmp(raw, "Latin ", 6u) == 0) {
                        int n = 0;
                        if (sscanf(raw + 6, "%d", &n) == 1 && n >= 1 && n <= 16) {
                            (void)snprintf(left, sizeof(left),
                                           NK_UI_STR(SETTINGS_FONTS_SLOT_LATIN_FORMAT), n, n - 1);
                        } else {
                            (void)snprintf(left, sizeof(left), "%s", raw);
                        }
                    } else {
                        (void)snprintf(left, sizeof(left), "%s", raw);
                    }
                    r.align_y = NK_UI_ALIGN_CENTER;
                    if (nk_ui_begin_container(ui, base, &r, NULL)) {
                        NkUiTextStyle ls = nk_ui_type(NK_UI_TYPE_CAPTION, theme->paper);
                        NkUiTextStyle rs = nk_ui_type(NK_UI_TYPE_CAPTION,
                                                      original ? theme->ready : theme->muted);
                        ls.wrap = false;
                        rs.wrap = false;
                        nk_ui_text(ui, base + 1u, nk_ui_frame_text(ui, left), &ls);
                        nk_ui_spacer(ui, base + 2u, sizing_grow(), sizing_fixed(1.0f));
                        nk_ui_text(ui, base + 3u,
                                   original ? NK_UI_STR(SETTINGS_PSP_FONTS_ORIGINAL)
                                            : NK_UI_STR(SETTINGS_PSP_FONTS_SUBSTITUTE),
                                   &rs);
                        nk_ui_end_container(ui);
                    }
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    case PLAYER_UI_SETTINGS_PAGE_FACTORY_RESET: {
        const bool pc = player_ui_host_is_pc(model->host);
        const bool has_data = model->reset_folder_count > 0u;
        const bool step2 = has_data && model->reset_step2;
        if (!step2) {
            scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_FACTORY_RESET),
                             theme->warning);
            nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_FACTORY_RESET_TITLE),
                            NK_UI_TYPE_TITLE, theme->paper);
            if (!has_data) {
                if (scr_wizard_box_begin(ui, 0u)) {
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x200u,
                                    NK_UI_STR(SETTINGS_FACTORY_RESET_NO_USER_DATA),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                    nk_ui_end_container(ui);
                }
                {
                    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                                 NK_UI_SPACE_3);
                    row.padding_top = NK_UI_SPACE_1;
                    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK,
                                         NK_UI_STR(SETTINGS_BACK), NK_UI_BUTTON_PRIMARY)) {
                            *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                        }
                        nk_ui_end_container(ui);
                    }
                }
            } else {
                const bool backup_selected = !model->reset_without_backup;
                char backup_label[160];
                char delete_label[160];
                (void)snprintf(backup_label, sizeof(backup_label), "%s%s",
                               backup_selected ? NK_UI_STR(REMOVE_STEAM_CHOSEN_PREFIX) : "",
                               NK_UI_STR(SETTINGS_RESET_CHOICE_BACKUP));
                (void)snprintf(delete_label, sizeof(delete_label), "%s%s",
                               !backup_selected ? NK_UI_STR(REMOVE_STEAM_CHOSEN_PREFIX) : "",
                               NK_UI_STR(SETTINGS_RESET_CHOICE_DELETE));
                nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_FACTORY_RESET_LEAD),
                                NK_UI_TYPE_BODY, theme->muted);
                if (scr_wizard_box_begin(ui, 0u)) {
                    NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_RESET_CHOICE_BACKUP,
                                     nk_ui_frame_text(ui, backup_label),
                                     NK_UI_BUTTON_GROW | NK_UI_BUTTON_NOT_DEFAULT |
                                         (backup_selected ? NK_UI_BUTTON_PRIMARY : 0u))) {
                        if (model->reset_without_backup_out != NULL) {
                            *model->reset_without_backup_out = false;
                        }
                    }
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x200u,
                                    NK_UI_STR(SETTINGS_FACTORY_RESET_BACKUP_FOLDERS),
                                    NK_UI_TYPE_BODY_S, theme->muted);
                    for (size_t i = 0u;
                         i < model->reset_folder_count && i < PLAYER_UI_RESET_FOLDERS; ++i) {
                        /* The folders differ at their ends (config, data, cache,
                           saves), so a long one keeps its end and loses its middle. */
                        char folder[600];
                        settings_shorten_words(ui, safe_text(model->reset_folders[i], ""), folder,
                                               sizeof(folder), 72u);
                        nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0x201u + (NkUiId)i),
                                   nk_ui_text_clamp(ui, folder, &data, inner - 32.0f, 1), &data);
                    }
                    if (pc) {
                        nk_ui_text_role(ui, SET_ID_TEXT + 0x20Fu,
                                        NK_UI_STR(SETTINGS_FACTORY_RESET_UNDO),
                                        NK_UI_TYPE_CAPTION, theme->muted);
                    }
                    nk_ui_divider(ui, SET_ID_TEXT + 0x210u, true);
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_RESET_CHOICE_DELETE,
                                     nk_ui_frame_text(ui, delete_label),
                                     NK_UI_BUTTON_GROW | NK_UI_BUTTON_NOT_DEFAULT |
                                         (!backup_selected ? NK_UI_BUTTON_PRIMARY : 0u))) {
                        if (model->reset_without_backup_out != NULL) {
                            *model->reset_without_backup_out = true;
                        }
                    }
                    nk_ui_text_role(ui, SET_ID_TEXT + 0x211u,
                                    NK_UI_STR(SETTINGS_RESET_CHOICE_DELETE_DESC),
                                    NK_UI_TYPE_CAPTION, theme->muted);
                    nk_ui_end_container(ui);
                }
                {
                    NkUiFlowRow flow;
                    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                                 NK_UI_SPACE_3);
                    const char *keep_text = NK_UI_STR(SETTINGS_KEEP_EVERYTHING);
                    const char *next_text = backup_selected
                        ? NK_UI_STR(SETTINGS_RESET_ACTION_BACKUP)
                        : NK_UI_STR(SETTINGS_RESET_ACTION_NEXT_DELETE);
                    const uint32_t next_flags = backup_selected
                        ? NK_UI_BUTTON_NOT_DEFAULT
                        : (NK_UI_BUTTON_DANGER | NK_UI_BUTTON_NOT_DEFAULT);
                    row.padding_top = NK_UI_SPACE_1;
                    if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
                        nk_ui_flow_item(ui, &flow,
                                        nk_ui_button_width(ui, keep_text, NK_UI_BUTTON_PRIMARY));
                        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, keep_text,
                                         NK_UI_BUTTON_PRIMARY)) {
                            *result = settings_op(PLAYER_UI_SETTINGS_BACK);
                        }
                        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, next_text, next_flags));
                        if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONFIRM_RESET, next_text,
                                         next_flags)) {
                            if (backup_selected) {
                                *result = settings_op(PLAYER_UI_SETTINGS_FACTORY_RESET);
                            } else {
                                if (model->reset_step2_out != NULL) *model->reset_step2_out = true;
                                if (model->reset_delete_logs_and_discs_out != NULL) {
                                    *model->reset_delete_logs_and_discs_out = false;
                                }
                                nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_RESET_DELETE_CANCEL);
                            }
                        }
                        nk_ui_flow_end(ui, &flow);
                    }
                }
            }
        } else {
            char toggle_label[160];
            (void)snprintf(toggle_label, sizeof(toggle_label), NK_UI_STR(FORM_NAME_VALUE_FORMAT),
                           NK_UI_STR(SETTINGS_RESET_DELETE_LOGS_DISCS),
                           settings_on_off(model->reset_delete_logs_and_discs));
            scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(SETTINGS_RESET_DELETE_EYEBROW),
                             theme->warning);
            nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(SETTINGS_RESET_DELETE_TITLE),
                            NK_UI_TYPE_TITLE, theme->paper);
            nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(SETTINGS_RESET_DELETE_LEAD),
                            NK_UI_TYPE_BODY, theme->muted);
            if (scr_wizard_box_begin(ui, 0u)) {
                NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                nk_ui_text_role(ui, SET_ID_TEXT + 0x220u,
                                NK_UI_STR(SETTINGS_RESET_DELETE_FOLDERS_HEADING),
                                NK_UI_TYPE_BODY_S, theme->muted);
                for (size_t i = 0u;
                     i < model->reset_folder_count && i < PLAYER_UI_RESET_FOLDERS; ++i) {
                    char folder[600];
                    settings_shorten_words(ui, safe_text(model->reset_folders[i], ""), folder,
                                           sizeof(folder), 72u);
                    nk_ui_text(ui, (NkUiId)(SET_ID_TEXT + 0x221u + (NkUiId)i),
                               nk_ui_text_clamp(ui, folder, &data, inner - 32.0f, 1), &data);
                }
                nk_ui_divider(ui, SET_ID_TEXT + 0x22Fu, true);
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_RESET_DELETE_LOGS_DISCS,
                                 nk_ui_frame_text(ui, toggle_label),
                                 NK_UI_BUTTON_GROW | NK_UI_BUTTON_NOT_DEFAULT |
                                     (model->reset_delete_logs_and_discs ? NK_UI_BUTTON_PRIMARY
                                                                         : 0u))) {
                    if (model->reset_delete_logs_and_discs_out != NULL) {
                        *model->reset_delete_logs_and_discs_out =
                            !model->reset_delete_logs_and_discs;
                    }
                }
                nk_ui_text_role(ui, SET_ID_TEXT + 0x230u,
                                NK_UI_STR(SETTINGS_RESET_DELETE_LOGS_DISCS_NOTE),
                                NK_UI_TYPE_CAPTION, theme->muted);
                nk_ui_end_container(ui);
            }
            {
                NkUiFlowRow flow;
                NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                             NK_UI_SPACE_3);
                const char *cancel_text = NK_UI_STR(SETTINGS_CANCEL);
                const char *del_text = NK_UI_STR(SETTINGS_RESET_DELETE_CONFIRM);
                const uint32_t del_flags = NK_UI_BUTTON_DANGER | NK_UI_BUTTON_NOT_DEFAULT;
                row.padding_top = NK_UI_SPACE_1;
                if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
                    nk_ui_flow_item(ui, &flow,
                                    nk_ui_button_width(ui, cancel_text, NK_UI_BUTTON_PRIMARY));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_RESET_DELETE_CANCEL, cancel_text,
                                     NK_UI_BUTTON_PRIMARY)) {
                        if (model->reset_step2_out != NULL) *model->reset_step2_out = false;
                        if (model->reset_delete_logs_and_discs_out != NULL) {
                            *model->reset_delete_logs_and_discs_out = false;
                        }
                        nk_ui_focus(ui, PLAYER_UI_ID_SETTINGS_BACK);
                    }
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, del_text, del_flags));
                    if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_RESET_CONFIRM_DELETE, del_text,
                                     del_flags)) {
                        *result = settings_op(model->reset_delete_logs_and_discs
                                                  ? PLAYER_UI_SETTINGS_FACTORY_RESET_DELETE_ALL
                                                  : PLAYER_UI_SETTINGS_FACTORY_RESET_DELETE);
                    }
                    nk_ui_flow_end(ui, &flow);
                }
            }
        }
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
        {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.padding_top = NK_UI_SPACE_1;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_BACK, NK_UI_STR(SETTINGS_KEEP_THEM),
                                 NK_UI_BUTTON_PRIMARY)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_KEEP_TOOLS);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_SETTINGS_CONFIRM_REMOVE, NK_UI_STR(SETTINGS_REMOVE_TOOLS),
                                 NK_UI_BUTTON_DANGER)) {
                    *result = settings_op(PLAYER_UI_SETTINGS_REMOVE_TOOLS);
                }
                nk_ui_end_container(ui);
            }
        }
        break;
    }
    if (model->page == PLAYER_UI_SETTINGS_PAGE_ACE) {
        scr_flow_end(ui, "", enhanced_prompts,
                     sizeof(enhanced_prompts) / sizeof(enhanced_prompts[0]));
    } else if (model->page == PLAYER_UI_SETTINGS_PAGE_FACTORY_RESET) {
        static const NkUiPromptItem reset_prompts[] = {
            {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(SETTINGS_MOVE)},
            {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(SETTINGS_SELECT)},
            {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(SETTINGS_CANCEL)}
        };
        scr_flow_end(ui, "", reset_prompts, sizeof(reset_prompts) / sizeof(reset_prompts[0]));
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
    float width;
    float height;
    if (ui == NULL || model == NULL) return result;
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
    layout.padding_top = height >= 680.0f ? NK_UI_SPACE_7 : NK_UI_SPACE_4;
    layout.scroll = SCR_PAGE_BODY_SCROLLS;
    if (nk_ui_begin_container(ui, SET_ID_BODY, &layout, NULL)) {
        settings_main(ui, model, width, height, &result);
        nk_ui_end_container(ui);
    }
    nk_ui_prompt_bar(ui, SET_ID_PROMPTS, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    nk_ui_end_container(ui);
    return result;
}
