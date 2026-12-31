/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The rows and boxes the setup wizard and Settings share: a dark inset panel, a
   setting's "Name: value" button with the sentence beside it, and the check
   columns. They draw with the setup wizard's ids (the WIZARD screen byte in
   nk_ui.h), so the panel keeps its id wherever it is used. The nickname editor
   that the first launch and Settings share (#2197) is a one-card flow page
   with the FLOW screen's ids, and the on-screen keyboard (ui_keyboard.h). */

#include "player_ui_nk.h"
#include "nk_adhoc_relay.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"
#include "ui_keyboard.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define WIZ_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_WIZARD, (offset))
#define WIZ_ID_BOX WIZ_ID(0x000010u)

/* The width a column of check rows takes: its design width, or the widest of
   its entries (the status words in caps, or the names) in `role` when a larger
   text size makes one wider. */
float scr_check_column_width(NkUi *ui, const PlayerUiCheckRow *checks, size_t count,
                                bool status, NkUiTypeRole role, const char *fallback,
                                float design) {
    NkUiTextStyle style = nk_ui_type(role, 0u);
    float width = design;
    for (size_t i = 0u; checks != NULL && i < count; ++i) {
        const char *text = status ? nk_ui_caps(ui, safe_text(checks[i].status, fallback))
                                  : safe_text(checks[i].name, fallback);
        float need = ceilf(nk_ui_text_width(ui, text, &style));
        if (need > width) width = need;
    }
    return width;
}

/* A dark inset panel for the step's facts. Returns true when opened. */
bool scr_wizard_box_begin(NkUi *ui, uint32_t edge) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 6.0f);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    if (edge != 0u) style.border_rgba = edge;
    box.padding_top = box.padding_bottom = 14.0f;
    box.padding_left = box.padding_right = 16.0f;
    return nk_ui_begin_container(ui, WIZ_ID_BOX, &box, &style);
}

/* The button column of a setting row, and the least room its sentence keeps
   beside it before the sentences move under the buttons. */
#define WIZARD_VALUE_CELL 220.0f
#define WIZARD_VALUE_SENTENCE_MIN 260.0f

/* Whether nk_ui_text_clamp cut `text` short to give `shown`. */
static bool text_was_cut(const char *shown, const char *text) {
    static const char ellipsis[] = NK_UI_STR(FORM_ELLIPSIS);
    size_t n = sizeof(ellipsis) - 1u;
    size_t shown_length = strlen(shown);
    size_t text_length = strlen(text);
    return shown_length >= n && memcmp(shown + shown_length - n, ellipsis, n) == 0 &&
           !(text_length >= n && memcmp(text + text_length - n, ellipsis, n) == 0);
}

/* A setting button's label, "name: value", whole. A label wider than the row's `width`
   ends in an ellipsis, cut whole characters at a time by nk_ui_text_clamp in the button's type, so the button never outgrows its row. The column
   and the button take the same label. Returns `out` or frame storage. */
static const char *scr_wizard_label(NkUi *ui, char *out, size_t cap, const char *name,
                                    const char *value, float width) {
    NkUiTextStyle style;
    float pad;
    (void)snprintf(out, cap, NK_UI_STR(FORM_NAME_VALUE_FORMAT), name, value);
    if (!(width > 0.0f) || nk_ui_button_width(ui, out, 0u) <= width) return out;
    pad = nk_ui_button_width(ui, "", 0u);
    style = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    return nk_ui_text_clamp(ui, out, &style, width - pad, 1);
}

/* The column a group of rows `width` px across shares: the design's 220 px, or
   as wide as the widest label when that is wider. The buttons line up. At text
   sizes above design, or at design size when Enhanced opts in, a sentence with
   too little room or clipped after two lines makes every sentence go under its
   button at full width. */
WizardColumn scr_wizard_column(NkUi *ui, const WizardRow *rows, size_t count, float width,
                              bool stack_at_design_size) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    WizardColumn column = {WIZARD_VALUE_CELL, false, false, 0u};
    char label[SCR_WIZARD_LABEL_MAX];
    float room;
    for (size_t i = 0u; i < count; ++i) {
        float need = nk_ui_button_width(
            ui, scr_wizard_label(ui, label, sizeof(label), rows[i].name, rows[i].value, width),
            0u);
        if (strcmp(rows[i].value, NK_UI_STR(FORM_ON)) == 0 ||
            strcmp(rows[i].value, NK_UI_STR(FORM_OFF)) == 0) {
            float toggle = nk_ui_toggle_width(ui, label);
            if (toggle > need) need = toggle;
        }
        if (need > column.cell) column.cell = need;
    }
    if (!stack_at_design_size && !(nk_ui_text_scale(ui) > 1.0f)) return column;
    room = width - column.cell - NK_UI_SPACE_4;
    column.stacked = room < WIZARD_VALUE_SENTENCE_MIN;
    for (size_t i = 0u; i < count && !column.stacked; ++i) {
        column.stacked = text_was_cut(nk_ui_text_clamp(ui, rows[i].sentence, &text, room, 2),
                                      rows[i].sentence);
    }
    return column;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Whether a setting row's button label or its sentence was cut short, each time that changes
   for the row (by its text id), so a test can see that a row shows whole at a window size. */
static void scr_wizard_report_cut(NkUiId text_id, const char *name, bool label_cut,
                                  bool sentence_cut) {
    static struct {
        NkUiId id;
        int state;
    } reported[64];
    static size_t used;
    const int state = (label_cut ? 1 : 0) | (sentence_cut ? 2 : 0);
    size_t i = 0u;
    while (i < used && reported[i].id != text_id) i++;
    if (i < used && reported[i].state == state) return;
    if (i == used) {
        if (used == sizeof reported / sizeof reported[0]) return;
        reported[used++].id = text_id;
    }
    reported[i].state = state;
    printf("[PLAYER_UI_TEST] next_ui_wizard_row id=%08x label_cut=%d sentence_cut=%d name=%s\n",
           (unsigned)text_id, label_cut ? 1 : 0, sentence_cut ? 1 : 0, safe_text(name, ""));
}
#endif

/* As scr_wizard_value, with the button's NK_UI_BUTTON_DISABLED or NK_UI_BUTTON_FINAL; a disabled
   row cannot be focused and its words are dim, sentence included. */
static bool scr_wizard_row(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                           const char *value, const char *sentence, bool on, uint32_t state,
                           float width, const WizardColumn *column) {
    const bool disabled = (state & NK_UI_BUTTON_DISABLED) != 0u;
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, disabled ? theme->dim : theme->muted);
    bool toggle = value == NULL;
    if (toggle) value = on ? NK_UI_STR(FORM_ON) : NK_UI_STR(FORM_OFF);
    WizardColumn own;
    char buffer[SCR_WIZARD_LABEL_MAX];
    const char *label;
    float room;
    bool pressed = false;
    if (column == NULL) {
        WizardRow self = {name, value, sentence};
        own = scr_wizard_column(ui, &self, 1u, width, false);
        column = &own;
    }
    label = scr_wizard_label(ui, buffer, sizeof(buffer), name, value, width);
    room = width - column->cell - NK_UI_SPACE_4;
    if (column->stacked) {
        /* The sentence sits close under its own button, and the next row's
           button further off, so each pair reads as one. */
        row = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), NK_UI_SPACE_1);
        row.padding_bottom = NK_UI_SPACE_3;
        room = width;
    }
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, text_id, &row, NULL)) return false;
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(column->cell), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, text_id + 1u, &cell, NULL)) {
            uint32_t flags = NK_UI_BUTTON_GROW | state;
            pressed = toggle ? nk_ui_toggle_between(ui, id, label, on, flags, 0u, column->down)
                             : nk_ui_button_between(ui, id, label, flags, 0u, column->down);
            access_row(ui, id, name, toggle ? NULL : value, NULL);
            nk_ui_end_container(ui);
        }
    }
    /* Under its button the sentence has the full width and wraps whole: the rows stack so
       that no sentence is cut, and it says what the setting does nowhere else. Beside it, a
       column marked whole does the same and its row grows; any other keeps to two lines. */
    {
        const char *shown =
            column->stacked || column->whole
                ? sentence : nk_ui_text_clamp(ui, sentence, &text, room, 2);
        nk_ui_text(ui, text_id + 2u, shown, &text);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        scr_wizard_report_cut(text_id, name, text_was_cut(label, buffer),
                              shown != sentence && text_was_cut(shown, safe_text(sentence, "")));
#endif
    }
    nk_ui_end_container(ui);
    return pressed;
}

bool scr_wizard_value_state(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                               const char *value, const char *sentence, bool on, bool disabled, bool final,
                               float width, const WizardColumn *column) {
    return scr_wizard_row(ui, id, text_id, name, value, sentence, on,
                          (disabled ? NK_UI_BUTTON_DISABLED : 0u) |
                          (final ? NK_UI_BUTTON_FINAL : 0u), width, column);
}

/* A named value and its explanation. A NULL value denotes a binary switch. */
bool scr_wizard_value(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                         const char *value, const char *sentence, bool on, float width,
                         const WizardColumn *column) {
    return scr_wizard_row(ui, id, text_id, name, value, sentence, on, NK_UI_BUTTON_ROW, width, column);
}

bool scr_wizard_switch(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                          const char *sentence, bool on, float width,
                          const WizardColumn *column) {
    return scr_wizard_value(ui, id, text_id, name, NULL, sentence, on, width, column);
}

bool scr_wizard_online_switch(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                              const char *sentence, bool on, bool turn_on_connects, float width,
                              const WizardColumn *column) {
    return scr_wizard_row(ui, id, text_id, name, NULL, sentence, on,
                          (on == turn_on_connects) ? 0u : NK_UI_BUTTON_FINAL, width, column);
}

bool player_ui_nickname_accepts(uint32_t codepoint, void *user) {
    /* The rule takes a character anywhere in a nickname exactly when it takes it
       after a letter: nk_nickname_valid checks each character alone, then the
       length, and refuses a name made only of spaces. The letter is what lets a
       space through here; Done checks the whole name. */
    char bytes[6] = {'x'};
    (void)user;
    return codepoint != 0u && ui_keyboard_utf8(codepoint, bytes + 1) > 0u &&
           nk_nickname_valid(bytes);
}

/* The port offset (#1139): decimal digits only; Done checks the range. */
bool player_ui_port_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return codepoint >= '0' && codepoint <= '9';
}

bool player_ui_server_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return (codepoint >= 'a' && codepoint <= 'z') || (codepoint >= 'A' && codepoint <= 'Z') ||
           (codepoint >= '0' && codepoint <= '9') || codepoint == '.' || codepoint == '-' ||
           codepoint == ':' || codepoint == ',';
}

bool player_ui_ra_username_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return codepoint > 0x20u && codepoint < 0x7Fu;
}

bool player_ui_steam_key_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return codepoint > 0x20u && codepoint < 0x7Fu;
}

bool player_ui_ra_password_accepts(uint32_t codepoint, void *user) {
    (void)user;
    return codepoint >= 0x20u && codepoint != 0x7Fu && !(codepoint >= 0x80u && codepoint < 0xA0u);
}

void player_ui_sign_in_wipe(PlayerUiSignInForm *form) {
    volatile unsigned char *bytes = (volatile unsigned char *)form;
    if (form == NULL) return;
    for (size_t i = 0u; i < sizeof(*form); ++i) bytes[i] = 0u;
}

static void sign_in_wipe_bytes(char *text, size_t cap) {
    volatile char *bytes = text;
    for (size_t i = 0u; i < cap; ++i) bytes[i] = '\0';
}

/* The text's length, never reading past cap bytes (strnlen is POSIX, not C11). */
static size_t sign_in_length(const char *text, size_t cap) {
    size_t length = 0u;
    while (length < cap && text[length] != '\0') length++;
    return length;
}

bool player_ui_sign_in_take(PlayerUiSignInForm *form, char *username, size_t username_cap,
                            char *password, size_t password_cap) {
    size_t user_len;
    size_t pass_len;
    bool ok;
    if (form == NULL) return false;
    user_len = sign_in_length(form->username, sizeof(form->username));
    pass_len = sign_in_length(form->password, sizeof(form->password));
    ok = username != NULL && password != NULL && user_len > 0u && pass_len > 0u &&
         user_len < sizeof(form->username) && pass_len < sizeof(form->password) &&
         user_len < username_cap && pass_len < password_cap;
    if (ok) {
        memcpy(username, form->username, user_len + 1u);
        memcpy(password, form->password, pass_len + 1u);
    }
    sign_in_wipe_bytes(form->password, sizeof(form->password));
    return ok;
}

size_t player_ui_sign_in_password_chars(const PlayerUiSignInForm *form) {
    size_t count = 0u;
    if (form == NULL) return 0u;
    for (size_t i = 0u; i < sizeof(form->password) && form->password[i] != '\0'; ++i) {
        if (((unsigned char)form->password[i] & 0xC0u) != 0x80u) count++;
    }
    return count;
}

/* The nickname / server editor (#2197, #1139): the box with what is typed (the value in use,
   dimmed, while nothing is), how many bytes it uses, why the last Done was refused (or that the
   last paste left something out), then the
   on-screen keyboard with Done and Skip (first launch) or Cancel (Settings). A physical keyboard
   also types into the box (player_ui_nk.c); Back is Skip or Cancel. */
PlayerUiAction player_ui_screen_nickname(NkUi *ui, const PlayerUiNicknameModel *model) {
    static const NkUiPromptItem prompts_first[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(FORM_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(FORM_TYPE)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(FORM_DELETE)}, {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(FORM_DONE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(FORM_SKIP)}
    };
    static const NkUiPromptItem prompts_settings[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(FORM_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(FORM_TYPE)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(FORM_DELETE)}, {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(FORM_DONE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(FORM_CANCEL)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    char scratch[PLAYER_UI_RA_PASSWORD_MAX + 1u];
    UiKeyboard empty;
    UiKeyboard *keyboard;
    UiKeyboardView view;
    const char *typed;
    float inner;
    if (ui == NULL || model == NULL) return result;
    /* A password or a key is drawn as stars only. */
    const bool secret = model->ra_password_mode || model->steam_key_mode;
    keyboard = model->keyboard;
    if (keyboard == NULL || keyboard->text == NULL) {
        /* Nothing to type into: the keys show, and what they type is dropped. */
        scratch[0] = '\0';
        ui_keyboard_init(&empty, scratch,
                         model->ra_password_mode ? PLAYER_UI_RA_PASSWORD_MAX
                         : model->steam_key_mode ? NK_STEAM_ART_KEY_MAX
                         : model->steam_text_mode ? NK_STEAM_ART_TEXT_MAX - 1u
                         : model->ra_username_mode ? PLAYER_UI_RA_USERNAME_MAX
                         : model->port_mode ? 5u
                         : model->server_mode ? NK_ADHOC_SERVER_MAX_LEN : NK_NICKNAME_MAX_BYTES,
                         model->ra_password_mode || model->steam_text_mode
                             ? player_ui_ra_password_accepts
                         : model->steam_key_mode ? player_ui_steam_key_accepts
                         : model->ra_username_mode ? player_ui_ra_username_accepts
                         : model->port_mode ? player_ui_port_accepts
                         : model->server_mode ? player_ui_server_accepts
                                              : player_ui_nickname_accepts,
                         NULL);
        keyboard = &empty;
    }
    theme = nk_ui_theme(ui);
    typed = keyboard->text;
    /* As wide as its text is large: a reason or help takes no more lines then, and the keys below
       it keep their room. */
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                                  model->logical_height > 80.0f ? model->logical_height : 800.0f,
                                  640.0f * nk_ui_text_scale(ui));
    if (inner <= 0.0f) return result;
    /* At Larger text, put the eyebrow beside the title so the first line of help
       still fits above the keyboard and a refusal (#4817). */
    const NkUiLayout intro = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
    NkUiLayout heading = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_DIALOG_GAP);
    heading.align_y = NK_UI_ALIGN_CENTER;
    const bool compact = nk_ui_text_scale(ui) > 1.25f &&
                         nk_ui_begin_container(ui, FLOW_ID_FIT, &intro, NULL);
    const bool row = compact && nk_ui_begin_container(ui, FLOW_ID_ROWS, &heading, NULL);
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND,
                     model->cheat_search ? NK_UI_STR(TITLE_CHEATS)
                     : model->ra_username_mode || model->ra_password_mode ? NK_UI_STR(FORM_RETROACHIEVEMENTS)
                     : model->steam_key_mode || model->steam_text_mode ? NK_UI_STR(STEAM_ART_TITLE)
                     : model->local_play_mode ? NK_UI_STR(FORM_LOCAL_PLAY)
                     : model->server_mode || model->port_mode ? NK_UI_STR(SETTINGS_ONLINE_PLAY) : NK_UI_STR(FORM_NICKNAME),
                     theme->info);
    nk_ui_text_role(ui, FLOW_ID_TITLE,
                    model->cheat_search ? NK_UI_STR(STEAM_ART_SEARCH)
                    : model->ra_username_mode ? NK_UI_STR(FORM_USERNAME)
                    : model->ra_password_mode ? NK_UI_STR(FORM_PASSWORD)
                    : model->steam_key_mode ? NK_UI_STR(SETTINGS_STEAM_ART_KEY)
                    : model->steam_text_mode ? NK_UI_STR(STEAM_ART_TEXT)
                    : model->port_mode ? NK_UI_STR(FORM_PORT_OFFSET)
                    : model->local_play_mode ? NK_UI_STR(FORM_HOST_ADDRESS)
                    : model->server_mode
                        ? NK_UI_STR(FORM_OTHER_SERVER)
                        : model->first_launch ? NK_UI_STR(FORM_CHOOSE_A_NICKNAME)
                            : NK_UI_STR(FORM_CHANGE_YOUR_NICKNAME),
                    NK_UI_TYPE_TITLE, theme->paper);
    if (row) nk_ui_end_container(ui);
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    model->cheat_search ? NK_UI_STR(REMOVE_CHEATS_HELP)
                    : model->ra_username_mode
                        ? NK_UI_STR(FORM_USERNAME_HELP)
                    : model->ra_password_mode
                        ? NK_UI_STR(FORM_PASSWORD_HELP)
                    : model->steam_key_mode ? NK_UI_STR(FORM_STEAM_KEY_HELP)
                    : model->steam_text_mode ? NK_UI_STR(FORM_STEAM_TEXT_HELP)
                    : model->port_mode
                        ? NK_UI_STR(FORM_PORT_OFFSET_HELP)
                        : model->local_play_mode
                        ? NK_UI_STR(FORM_HOST_ADDRESS_HELP)
                        : model->server_mode
                        ? NK_UI_STR(FORM_SERVER_ADDRESS_HELP)
                        : model->first_launch
                        ? NK_UI_STR(FORM_NICKNAME_FIRST_LAUNCH_HELP)
                        : NK_UI_STR(FORM_NICKNAME_EDIT_HELP),
                    NK_UI_TYPE_BODY_S, theme->muted);
    if (compact) nk_ui_end_container(ui);
    /* What is typed, why Done was refused and the keys stay together in view; the help above them
       scrolls. */
    const bool foot = scr_flow_foot(ui);
    const NkUiLayout entry = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                         NK_UI_SPACE_1);
    const bool entry_open = nk_ui_begin_container(ui, FLOW_ID_NICKNAME_ENTRY, &entry, NULL);
    {
        NkUiLayout field = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(),
                                       sizing_fixed(NK_UI_CONTROL_HEIGHT), 0.0f);
        NkUiStyle style;
        memset(&style, 0, sizeof(style));
        style.fill_rgba = theme->surface_high;
        style.border_rgba = theme->line_strong;
        style.border_width = NK_UI_BORDER_HAIRLINE;
        style.corner_radius = NK_UI_RADIUS_CONTROL;
        field.align_y = NK_UI_ALIGN_CENTER;
        field.padding_left = NK_UI_SPACE_4;
        field.padding_right = NK_UI_SPACE_4;
        if (nk_ui_begin_container(ui, FLOW_ID_NICKNAME_FIELD, &field, &style)) {
            char shown[PLAYER_UI_RA_PASSWORD_MAX + 2u];
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY,
                                            typed[0] != '\0' ? theme->paper : theme->muted);
            text.wrap = false;
            if (typed[0] != '\0' && secret) {
                /* One star for each character; the secret itself is never drawn. */
                size_t stars = 0u;
                for (size_t i = 0u; typed[i] != '\0' && stars + 2u < sizeof(shown); ++i) {
                    if (((unsigned char)typed[i] & 0xC0u) != 0x80u) shown[stars++] = '*';
                }
                shown[stars++] = '|';
                shown[stars] = '\0';
            } else if (typed[0] != '\0') {
                (void)snprintf(shown, sizeof(shown), NK_UI_STR(FORM_EDITOR_CURSOR_FORMAT), typed);
            } else {
                (void)snprintf(shown, sizeof(shown), "%s",
                               safe_text(model->current,
                                         model->cheat_search ? NK_UI_STR(WIZARD_NAME)
                                         : model->ra_password_mode ? NK_UI_STR(FORM_TYPE_YOUR_PASSWORD)
                                         : model->ra_username_mode ? NK_UI_STR(FORM_TYPE_YOUR_USERNAME)
                                         : model->steam_key_mode ? NK_UI_STR(FORM_STEAM_KEY_TYPE)
                                         : model->steam_text_mode ? NK_UI_STR(FORM_STEAM_TEXT_TYPE)
                                         : model->port_mode ? "10000"
                                         : model->local_play_mode ? "192.168.1.20"
                                         : model->server_mode ? NK_ADHOC_DEFAULT_SERVER
                                                              : NK_NICKNAME_DEFAULT));
            }
            nk_ui_text(ui, FLOW_ID_NICKNAME_TEXT,
                       nk_ui_text_clamp(ui, shown, &text, inner - 2.0f * NK_UI_SPACE_4, 1),
                       &text);
            nk_ui_end_container(ui);
        }
    }
    if (!secret && !(model->refused && (model->server_mode || model->port_mode))) {
        /* The count, in the warning colour once the text is full. A password has none: its
           stars already show how long it is. Nor has a refused address or port, whose length is not
           why: at larger text the reason needs the room. */
        char count[32];
        bool full = strlen(typed) >= keyboard->cap;
        (void)ui_keyboard_count_text(keyboard, count, sizeof(count));
        nk_ui_text_role(ui, FLOW_ID_NICKNAME_COUNT, count, NK_UI_TYPE_CAPTION,
                        full ? theme->warning : theme->muted);
    }
    if (model->refused) {
        char server_note[320];
        /* A refused server says why first, by name; the server in use stays. */
        (void)snprintf(server_note, sizeof(server_note), NK_UI_STR(FORM_ADDRESS_REFUSED_FORMAT),
                       model->refused_reason ? model->refused_reason
                                             : NK_UI_STR(FORM_IT_IS_NOT_A_SERVER_ADDRESS));
        nk_ui_text_role(ui, FLOW_ID_NICKNAME_NOTE,
                        model->port_mode
                            ? NK_UI_STR(FORM_PORT_OFFSET_REFUSED)
                        : model->server_mode
                            ? nk_ui_frame_text(ui, server_note)
                            : NK_UI_STR(FORM_NICKNAME_REFUSED),
                        NK_UI_TYPE_BODY_S, theme->warning);
    } else if (model->paste != UI_KEYBOARD_PASTE_WHOLE) {
        /* A paste that was cut or refused says so (#4542), never what was pasted. */
        nk_ui_text_role(ui, FLOW_ID_NICKNAME_NOTE,
                        model->paste == UI_KEYBOARD_PASTE_PART
                            ? NK_UI_STR(SHARED_KEYBOARD_PASTE_PART)
                            : NK_UI_STR(SHARED_KEYBOARD_PASTE_NOTHING),
                        NK_UI_TYPE_BODY_S, theme->warning);
    }
    if (entry_open) nk_ui_end_container(ui);
    memset(&view, 0, sizeof(view));
    view.key_base = PLAYER_UI_ID_NICKNAME_KEY_BASE;
    view.part_base = FLOW_ID_NICKNAME_KEYS;
    view.done_id = PLAYER_UI_ID_NICKNAME_SAVE;
    view.cancel_id = PLAYER_UI_ID_NICKNAME_SKIP;
    view.done_label = NK_UI_STR(FORM_DONE);
    view.cancel_label = model->first_launch ? NK_UI_STR(FORM_SKIP) : NK_UI_STR(FORM_CANCEL);
    switch (ui_keyboard_draw(ui, keyboard, &view)) {
    case UI_KEYBOARD_DONE:
        result = action(PLAYER_UI_ACTION_NICKNAME, 0u,
                        (PlayerUiPrimaryAction)PLAYER_UI_NICKNAME_SAVE);
        break;
    case UI_KEYBOARD_CANCEL:
        result = action(PLAYER_UI_ACTION_NICKNAME, 0u,
                        (PlayerUiPrimaryAction)PLAYER_UI_NICKNAME_SKIP);
        break;
    case UI_KEYBOARD_EDITED:
        result = action(PLAYER_UI_ACTION_NICKNAME, 0u,
                        (PlayerUiPrimaryAction)PLAYER_UI_NICKNAME_EDITED);
        break;
    case UI_KEYBOARD_PASTE:
        result = action(PLAYER_UI_ACTION_NICKNAME, 0u,
                        (PlayerUiPrimaryAction)PLAYER_UI_NICKNAME_PASTE);
        break;
    case UI_KEYBOARD_NONE:
    default:
        break;
    }
    if (foot) nk_ui_end_container(ui);
    scr_flow_end(ui, "", model->first_launch ? prompts_first : prompts_settings,
                 sizeof(prompts_first) / sizeof(prompts_first[0]));
    return result;
}

NkUiTextStyle scr_type(int font, int size, uint32_t color) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, color);
    text.font = font;
    text.size_px = size;
    text.line_height = ceilf(size * 1.2f);
    return text;
}

/* The small signs use the same 24-unit drawing grid. */
#define STROKE(x,y,w,h) {NK_UI_SHAPE_RECT, 0, .85f, 0, {x,y,w,h}}
#define RING(x,y,r) {NK_UI_SHAPE_RING, 0, 0, 0, {x,y,r,1.8f}}
#define DOT(x,y) {NK_UI_SHAPE_CIRCLE, 0, 0, 0, {x,y,2}}
#define QUAD(...) {NK_UI_SHAPE_POLY, 0, 0, 4, {__VA_ARGS__}}
#define CHEVRON(a,b) QUAD(a,4, a+1.4f,5.4f, b+1.4f,12, b-1.4f,12), \
                      QUAD(b-1.4f,12, b+1.4f,12, a+1.4f,18.6f, a,20)
#define FRAME(x,y,w,h) STROKE(x,y,w,1.8f), STROKE(x,y+h-1.8f,w,1.8f), \
                       STROKE(x,y,1.8f,h), STROKE(x+w-1.8f,y,1.8f,h)
static const NkUiShape signs[][14] = {
    [SCR_BACK] = {QUAD(15,4,16.4f,5.4f,10,12,7.2f,12), QUAD(7.2f,12,10,12,16.4f,18.6f,15,20)},
    [SCR_NEXT] = {CHEVRON(8,15)},
    [SCR_PLAY] = {{NK_UI_SHAPE_POLY, 0, 0, 3, {5,2,22,12,5,22}}},
    [SCR_MORE] = {DOT(4,12), DOT(12,12), DOT(20,12)},
    [SCR_FIND] = {RING(10,10,9), QUAD(14,15.5f,15.5f,14,22,20.5f,20.5f,22)},
    [SCR_ADD] = {STROKE(2,11,20,2), STROKE(11,2,2,20)},
    [SCR_SETTINGS] = {RING(12,12,9), RING(12,12,4), STROKE(11,0,2,4), STROKE(11,20,2,4), STROKE(0,11,4,2), STROKE(20,11,4,2),
                      DOT(5,5), DOT(19,5), DOT(5,19), DOT(19,19)},
    [SCR_MENU] = {STROKE(2,4,20,2), STROKE(2,11,20,2), STROKE(2,18,20,2)},
    [SCR_LIST] = {STROKE(7,4,15,2), STROKE(7,11,15,2), STROKE(7,18,15,2),
                  STROKE(2,4,2,2), STROKE(2,11,2,2), STROKE(2,18,2,2)},
    [SCR_GRID] = {STROKE(2,2,8,8), STROKE(14,2,8,8), STROKE(2,14,8,8), STROKE(14,14,8,8)},
    [SCR_SORT] = {STROKE(5,3,2,17), QUAD(1,15,2,14,7,19,6,21), QUAD(6,21,5,19,10,14,11,15),
                  STROKE(11,4,11,2), STROKE(11,10,8,2), STROKE(11,16,5,2)},
    [SCR_FILTER] = {STROKE(2,6,20,1.8f), DOT(16,7), STROKE(2,16,20,1.8f), DOT(8,17)},
    [SCR_BOX] = {QUAD(2,6,12,1,12,3,2,8), QUAD(12,1,22,6,22,8,12,3),
                 QUAD(2,6,12,11,12,13,2,8), QUAD(12,11,22,6,22,8,12,13),
                 QUAD(2,16,12,21,12,23,2,18), QUAD(12,21,22,16,22,18,12,23),
                 STROKE(2,6,1.8f,12), STROKE(20.2f,6,1.8f,12), STROKE(11,11,2,11)},
    [SCR_INFO] = {RING(12,12,11), STROKE(11,10,2,8), STROKE(11,6,2,2)},
    [SCR_SOUND] = {QUAD(2,9,12,3,12,21,2,15), STROKE(15,8,2,8), STROKE(20,5,2,14)},
    [SCR_MUTE] = {QUAD(2,9,12,3,12,21,2,15), QUAD(14,9,16,7,23,15,21,17), QUAD(14,15,21,7,23,9,16,17)},
    [SCR_DEVICE] = {FRAME(5,1,14,22), STROKE(10,18,4,2)},
    [SCR_SAVE] = {FRAME(3,2,18,20), STROKE(8,3,2,5), STROKE(14,3,2,5), FRAME(7,12,10,9)},
    [SCR_PAD] = {STROKE(6,5,12,2), QUAD(5,5,7,6,3,19,1,19), QUAD(17,6,19,5,23,19,21,19),
                 QUAD(1,19,3,20,8,16,7,14), QUAD(16,16,17,14,23,19,21,20), STROKE(7,14,10,2),
                 STROKE(6,10,5,1.5f), STROKE(8,8,1.5f,5), DOT(15,11), DOT(18,9)},
    [SCR_CUP] = {FRAME(6,2,12,12), STROKE(11,14,2,6), STROKE(6,20,12,2),
                 FRAME(1,4,6,6), FRAME(17,4,6,6)},
    [SCR_GAMES] = {FRAME(3,3,12,18), STROKE(7,7,4,1.8f), STROKE(7,16,4,1.8f),
                   STROKE(18,3,3,1.8f), STROKE(19,3,1.8f,18), STROKE(18,19,3,1.8f)},
    [SCR_ACCESS] = {RING(12,4,3), QUAD(2,7,12,9,12,11,2,9), QUAD(12,9,22,7,22,9,12,11),
                    STROKE(11,9,2,6), QUAD(11,14,13,15,7,23,5,22), QUAD(11,15,13,14,19,22,17,23)},
    [SCR_GLOBE] = {RING(12,12,11), STROKE(2,11,20,2), QUAD(8,12,11,2,13,2,10,12),
                   QUAD(8,12,10,12,13,22,11,22), QUAD(14,12,11,2,13,2,16,12), QUAD(14,12,16,12,13,22,11,22)}
};
#undef FRAME
#undef CHEVRON
#undef QUAD
#undef STROKE
#undef DOT
#undef RING

NkUiShapeArt scr_symbol_art(ScrSymbol symbol) {
    NkUiShapeArt art = {0, 0, 24, 24, signs[symbol], 0};
    while (art.count < 14 && art.shapes[art.count].kind) ++art.count;
    return art;
}

void scr_symbol(NkUi *ui, NkUiId id, ScrSymbol symbol, float size, uint32_t color) {
    if (symbol == SCR_NONE) return;
    if (symbol == SCR_SPACE) {
        nk_ui_spacer(ui, id, sizing_fixed(size), sizing_fixed(1));
        return;
    }
    NkUiShapeArt art = scr_symbol_art(symbol);
    nk_ui_symbol(ui, id, &art, size, color);
}

void scr_brand(NkUi *ui, NkUiId id, const NkUiPageSize *page, bool word, bool light) {
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), 10);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, nk_ui_child_id(id, 1), &row, NULL)) return;
    nk_ui_symbol(ui, nk_ui_child_id(id, 2), nk_ui_art_n1_mark(), fmaxf(30, 30 * page->base),
                 light ? NK_UI_MARK_INK : 0);
    if (word) {
        NkUiTextStyle style = scr_type(NK_UI_FONT_DISPLAY_BOLD, page->portrait && page->large ?
                                      16 : (int)roundf(19 * page->base), nk_ui_theme(ui)->paper);
        style.letter_spacing = .03f * style.size_px;
        nk_ui_text(ui, nk_ui_child_id(id, 6), NK_UI_STR(SHARED_LAUNCHER_WORDMARK), &style);
    }
    nk_ui_end_container(ui);
}

void scr_rule(NkUi *ui, NkUiId id, bool vertical, uint32_t color) {
    NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, vertical ? sizing_fixed(1) : sizing_grow(),
                                  vertical ? sizing_grow() : sizing_fixed(1), 0);
    NkUiStyle style = {.fill_rgba = color};
    if (nk_ui_begin_container(ui, id, &line, &style)) nk_ui_end_container(ui);
}

void scr_name(NkUi *ui, NkUiId id, const char *name, float width, int size, int least,
              uint32_t color, bool centered) {
    NkUiTextStyle text = scr_type(NK_UI_FONT_DISPLAY_BOLD, size, color);
    float measured = nk_ui_text_width(ui, name, &text);
    if (measured > width - 1 && size > least) {
        size = (int)fmaxf(least, floorf(size * (width - 5) / fmaxf(measured, 1)));
        text.size_px = size;
        while (size > least && nk_ui_text_width(ui, name, &text) > width - 1)
            text.size_px = --size;
    }
    text.line_height = ceilf(1.1f * size);
    text.center = centered;
    nk_ui_text(ui, id, nk_ui_text_break(ui, name, &text, width), &text);
}

bool scr_command(NkUi *ui, NkUiId id, const NkUiPageSize *p, ScrSymbol symbol,
                 const char *name, float width, uint32_t flags, bool tool) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool primary = (flags & NK_UI_BUTTON_PRIMARY) != 0;
    bool disabled = (flags & NK_UI_BUTTON_DISABLED) != 0;
    bool labeled = name && *name;
    float em = p->body * nk_ui_text_scale(ui);
    float sign = tool ? 21 : fminf(24, em * 1.05f);
    float gap = symbol && labeled ? 9 : 0;
    float h = fmaxf(p->target, em * (tool ? 1.35f : NK_UI_COMMAND_HEIGHT_EM));
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, width > 0 ? sizing_fixed(width) : sizing_fit(),
                                 sizing_fixed(roundf(h)), gap);
    row.align_x = row.align_y = NK_UI_ALIGN_CENTER;
    NkUiTextStyle text = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body, nk_ui_theme(ui)->paper);
    if (width <= 0) row.padding_left = row.padding_right = tool ? 8 : em;
    else if (labeled) {
        float content = nk_ui_text_width(ui, name, &text) + gap + (symbol ? sign : 0);
        row.padding_left = row.padding_right = floorf(fmaxf(0, (width - content - 2) / 2));
    }
    nk_ui_register_button(ui, id, flags);
    bool hot = nk_ui_hovered(ui, id);
    NkUiStyle style = {.corner_radius = NK_UI_PAGE_RADIUS, .transition = NK_UI_TRANSITION_COLOR,
                       .transition_s = NK_UI_MOTION_FAST};
    style.fill_rgba = disabled ? theme->surface_raised :
                      primary ? (hot ? theme->accent_hover : theme->accent_dark) :
                      hot ? theme->surface_high : tool ? 0 : NK_UI_ACTION_FILL;
    if (!tool && !primary) {
        style.border_width = 1;
        style.border_rgba = NK_UI_ACTION_EDGE;
        if (theme->ink == 0xffffffff) {
            style.border_rgba = theme->line_strong;
            if (!hot && !disabled) style.fill_rgba = theme->surface;
        }
    }
    if (nk_ui_pressed(ui, id)) style.fill_rgba = primary ? theme->accent_pressed : theme->pressed;
    uint32_t ink = disabled ? theme->muted : nk_ui_button_text_rgba(ui, flags);
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (nk_ui_button_focused(ui, id)) nk_ui_focus_ring(ui, id, style.corner_radius);
    if (symbol != SCR_NEXT) scr_symbol(ui, nk_ui_child_id(id, 1), symbol, sign, ink);
    if (labeled) {
        text.rgba = ink;
        float room = width - (symbol ? sign + gap : 0) - 8;
        nk_ui_text(ui, nk_ui_child_id(id, 2),
                   width > 0 ? nk_ui_text_clamp(ui, name, &text, fmaxf(1,room), 1) : name, &text);
        nk_ui_access_set(ui, id, name);
    }
    if (symbol == SCR_NEXT) scr_symbol(ui, nk_ui_child_id(id, 1), symbol, sign, ink);
    nk_ui_end_container(ui);
    return !disabled && nk_ui_take_activation(ui, id);
}

bool scr_row(NkUi *ui, NkUiId id, const NkUiPageSize *p, const char *label,
             const char *hint, const char *value, float width, ScrRowEnd end_kind, uint32_t flags,
             ScrSymbol icon) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    float em = p->body * nk_ui_text_scale(ui);
    float gap = .75f * em;
    NkUiTextStyle name = scr_type(NK_UI_FONT_BODY_SEMIBOLD, p->body,
                                  nk_ui_button_text_rgba(ui, flags));
    NkUiTextStyle help = scr_type(NK_UI_FONT_BODY, p->caption, theme->muted);
    NkUiTextStyle end = scr_type(NK_UI_FONT_BODY_MEDIUM, p->body - 1, theme->muted);
    bool destination = end_kind == SCR_LINK;
    bool toggle = end_kind == SCR_ON || end_kind == SCR_OFF;
    float tail = toggle ? nk_ui_toggle_width(ui, value) :
                 value ? ceilf(nk_ui_text_width(ui, value, &end)) + 2 : 0;
    float room = width - 16 - (destination ? em + gap : 0);
    if (icon) room -= 20 + gap;
    bool stack = value && !toggle && room - tail - gap < 13 * em;
    if (tail && !stack) room -= tail + gap;
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width), sizing_fit(), gap);
    row.align_y = NK_UI_ALIGN_CENTER;
    row.height.min = fmaxf(p->target, 54 * p->base);
    row.padding_top = row.padding_bottom = .72f * em;
    row.padding_left = row.padding_right = 8;
    nk_ui_register_button(ui, id, flags);
    bool active = nk_ui_button_focused(ui, id) && !nk_ui_touch_input(ui);
    NkUiStyle style = {.corner_radius = 7, .transition = NK_UI_TRANSITION_COLOR,
                       .transition_s = NK_UI_MOTION_FAST};
    if (active || end_kind == SCR_SELECTED || nk_ui_hovered(ui, id)) style.fill_rgba = theme->surface_high;
    if (nk_ui_pressed(ui, id)) style.fill_rgba = theme->pressed;
    if (!nk_ui_begin_container(ui, id, &row, &style)) return false;
    if (active) nk_ui_focus_ring(ui, id, 7);
    if (icon) scr_symbol(ui, nk_ui_child_id(id, 8), icon, 20, theme->accent_dark);
    NkUiLayout column = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(room), sizing_fit(), em * .25f);
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1), &column, NULL)) {
        nk_ui_text(ui, nk_ui_child_id(id, 2), nk_ui_text_break(ui, label, &name, room), &name);
        if (hint && *hint)
            nk_ui_text(ui, nk_ui_child_id(id, 3), nk_ui_text_break(ui, hint, &help, room), &help);
        if (stack) nk_ui_text(ui, nk_ui_child_id(id, 4), nk_ui_text_break(ui, value, &end, room), &end);
        nk_ui_end_container(ui);
    }
    if (toggle) {
        /* Reserve both words' width so changing state never shifts the track. */
        NkUiLayout slot = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(tail), sizing_fit(), 0);
        slot.align_x = NK_UI_ALIGN_END;
        if (nk_ui_begin_container(ui, nk_ui_child_id(id, 9), &slot, NULL)) {
            nk_ui_toggle_content(ui, id, value, end_kind == SCR_ON, (flags & NK_UI_BUTTON_DISABLED) != 0);
            nk_ui_end_container(ui);
        }
    } else if (value && !stack)
        nk_ui_text(ui, nk_ui_child_id(id, 4), value, &end);
    if (destination) scr_symbol(ui, nk_ui_child_id(id, 5), SCR_NEXT, em, theme->muted);
    access_row(ui, id, label, value, NULL);
    nk_ui_end_container(ui);
    scr_rule(ui, nk_ui_child_id(id, 7), false, theme->line);
    return !(flags & NK_UI_BUTTON_DISABLED) && nk_ui_take_activation(ui, id);
}

static bool mast_tool(NkUi *ui, NkUiId id, const NkUiPageSize *p, ScrSymbol symbol,
                      const char *name, bool label) {
    uint32_t flags = NK_UI_BUTTON_NOT_DEFAULT;
    if (id == PLAYER_UI_ID_TAB_SETTINGS) flags |= NK_UI_BUTTON_ROW;
    bool hit = scr_command(ui, id, p, symbol, label ? name : NULL,
                           label ? 0 : p->target, flags, true);
    nk_ui_access_set(ui, id, name);
    return hit;
}

PlayerUiActionKind scr_mast(NkUi *ui, NkUiId id, const NkUiPageSize *p, float width,
                            PlayerUiRoute route, bool games, bool light, int music) {
    bool home = route == PLAYER_UI_ROUTE_LIBRARY;
    bool title = route == PLAYER_UI_ROUTE_TITLE;
    float room = width / nk_ui_text_scale(ui);
    bool compact = p->portrait || room < 770;
    NkUiBarStatus *bar = nk_ui_bar_status(ui);
    float brand_room = width - (bar->build ? NK_UI_CONTROL_HEIGHT : 0);
    bool word = home ? brand_room >= 355 && brand_room > 265 * nk_ui_text_scale(ui) :
                       !title && room >= 800;
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(p->bar-1),
                                 compact ? 4 : 10);
    row.align_y = NK_UI_ALIGN_CENTER;
    row.padding_left = row.padding_right = p->inset;
    PlayerUiActionKind result = PLAYER_UI_ACTION_NONE;
    if (!nk_ui_begin_container(ui, id, &row, NULL)) return result;
    scr_brand(ui, id, p, word, light);
    if (!home) {
        if (mast_tool(ui, PLAYER_UI_ID_TAB_LIBRARY, p, SCR_BACK, NK_UI_STR(SHARED_NAV_LIBRARY),
                      room > 310)) result = PLAYER_UI_ACTION_OPEN_LIBRARY;
        if (!title && room > 455 &&
            mast_tool(ui, PLAYER_UI_ID_TAB_SETTINGS, p, SCR_NONE, NK_UI_STR(SHARED_NAV_SETTINGS), true))
            result = PLAYER_UI_ACTION_OPEN_SETTINGS;
        if (!title && room > 455) nk_ui_access_tab(ui, PLAYER_UI_ID_TAB_SETTINGS, true);
    }
    if (title && music >= 0 && room >= 270) {
        if (mast_tool(ui, PLAYER_UI_ID_GAME_MUSIC, p, music ? SCR_SOUND : SCR_MUTE,
                      NK_UI_STR(SETTINGS_GAME_PAGE_MUSIC), false)) result = PLAYER_UI_ACTION_SETTINGS;
        nk_ui_access_switch(ui, PLAYER_UI_ID_GAME_MUSIC, music != 0);
    }
    if (!title) nk_ui_spacer(ui, nk_ui_child_id(id, 4), sizing_grow(), sizing_fixed(1));
    if (home && games && !p->portrait &&
        mast_tool(ui, PLAYER_UI_ID_LIBRARY_FIND, p, SCR_FIND, NK_UI_STR(LIBRARY_FIND), !compact))
        result = PLAYER_UI_ACTION_FIND_OPEN;
    if (bar->build) {
        char progress[96] = "";
        if (!compact && bar->progress >= 0 && !title && room > 885)
            snprintf(progress, sizeof(progress), NK_UI_STR(LIBRARY_SETTING_UP), bar->progress);
        else if (!compact) snprintf(progress, sizeof(progress), "%s", NK_UI_STR(LIBRARY_ACTIVITY));
        nk_ui_bar_build(ui, bar, progress);
    }
    if (home && games && !p->portrait) {
        if (mast_tool(ui, PLAYER_UI_ID_LIBRARY_ADD, p, SCR_ADD, NK_UI_STR(LIBRARY_ADD_GAME),
                      !compact)) result = PLAYER_UI_ACTION_ADD_DISC;
        nk_ui_access_add(ui, PLAYER_UI_ID_LIBRARY_ADD, NK_UI_STR(COLLECTION_SOURCE));
    }
    if (title && p->portrait)
        nk_ui_spacer(ui, nk_ui_child_id(id, 4), sizing_grow(), sizing_fixed(1));
    if ((home || title) && p->portrait) {
        if (mast_tool(ui, PLAYER_UI_ID_LIBRARY_MENU, p, SCR_MENU, NK_UI_STR(LIBRARY_PAGE_MENU), false))
            result = PLAYER_UI_ACTION_LIBRARY_MENU;
    } else if (home || title) {
        if (mast_tool(ui, PLAYER_UI_ID_TAB_SETTINGS, p, SCR_SETTINGS,
                      NK_UI_STR(SHARED_NAV_SETTINGS), false)) result = PLAYER_UI_ACTION_OPEN_SETTINGS;
    } else if (mast_tool(ui, PLAYER_UI_ID_TAB_ABOUT, p, SCR_INFO, NK_UI_STR(SHARED_NAV_ABOUT), false))
        result = PLAYER_UI_ACTION_OPEN_ABOUT;
    nk_ui_end_container(ui);
    if (!title) scr_rule(ui, nk_ui_child_id(id, 5), false, nk_ui_theme(ui)->line);
    if (nk_ui_take_event(ui, NK_UI_EV_MENU, NULL)) result = PLAYER_UI_ACTION_OPEN_SETTINGS;
    NkUiNavDir dir;
    if (!title && nk_ui_take_event(ui, NK_UI_EV_TAB, &dir)) {
        if (home && dir == NK_UI_DIR_RIGHT) result = PLAYER_UI_ACTION_OPEN_ABOUT;
        if (!home && dir == NK_UI_DIR_LEFT) result = PLAYER_UI_ACTION_OPEN_ABOUT;
    }
    return result;
}

PlayerUiActionKind scr_menu_links(NkUi *ui, const NkUiPageSize *p, float width) {
    PlayerUiActionKind result = PLAYER_UI_ACTION_NONE;
    if (scr_row(ui, PLAYER_UI_ID_TAB_SETTINGS, p, NK_UI_STR(SHARED_NAV_SETTINGS),
                NULL, NULL, width, SCR_LINK, 0, SCR_SETTINGS))
        result = PLAYER_UI_ACTION_OPEN_SETTINGS;
    if (scr_row(ui, PLAYER_UI_ID_TAB_ABOUT, p, NK_UI_STR(SHARED_NAV_ABOUT),
                NULL, NULL, width, SCR_LINK, 0, SCR_INFO))
        result = PLAYER_UI_ACTION_OPEN_ABOUT;
    return result;
}
