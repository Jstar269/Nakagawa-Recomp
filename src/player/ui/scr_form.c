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
   ends in an ellipsis, cut whole characters at a time by nk_ui_text_clamp (in the
   button's capitals, which it draws), so the button never outgrows its row. The column
   and the button take the same label. Returns `out` or frame storage. */
static const char *scr_wizard_label(NkUi *ui, char *out, size_t cap, const char *name,
                                    const char *value, float width) {
    NkUiTextStyle style;
    float pad;
    (void)snprintf(out, cap, NK_UI_STR(FORM_NAME_VALUE_FORMAT), name, value);
    if (!(width > 0.0f) || nk_ui_button_width(ui, out, 0u) <= width) return out;
    pad = nk_ui_button_width(ui, "", 0u);
    style = nk_ui_type(NK_UI_TYPE_LABEL, 0u);
    return nk_ui_text_clamp(ui, nk_ui_caps(ui, out), &style, width - pad, 1);
}

/* The column a group of rows `width` px across shares: the design's 220 px, or
   as wide as the widest label when that is wider. The buttons line up. At text
   sizes above design, or at design size when Enhanced opts in, a sentence with
   too little room or clipped after two lines makes every sentence go under its
   button at full width. */
WizardColumn scr_wizard_column(NkUi *ui, const WizardRow *rows, size_t count, float width,
                              bool stack_at_design_size) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    WizardColumn column = {WIZARD_VALUE_CELL, false, 0u};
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

/* A named value and its explanation. A NULL value denotes a binary switch. */
bool scr_wizard_value(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                         const char *value, const char *sentence, bool on, float width,
                         const WizardColumn *column) {
    return scr_wizard_value_state(ui, id, text_id, name, value, sentence, on, false, width, column);
}

/* As scr_wizard_value; a disabled row cannot be focused and its words are dim, sentence included. */
bool scr_wizard_value_state(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                               const char *value, const char *sentence, bool on, bool disabled,
                               float width, const WizardColumn *column) {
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
            uint32_t flags = NK_UI_BUTTON_GROW | (disabled ? NK_UI_BUTTON_DISABLED : 0u);
            pressed = toggle ? nk_ui_toggle_between(ui, id, label, on, flags, 0u, column->down)
                             : nk_ui_button_between(ui, id, label, flags, 0u, column->down);
            access_row(ui, id, name, toggle ? NULL : value, NULL);
            nk_ui_end_container(ui);
        }
    }
    /* Under its button the sentence has the full width and wraps whole: the rows stack so
       that no sentence is cut, and it says what the setting does nowhere else. */
    {
        const char *shown =
            column->stacked ? sentence : nk_ui_text_clamp(ui, sentence, &text, room, 2);
        nk_ui_text(ui, text_id + 2u, shown, &text);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        scr_wizard_report_cut(text_id, name, text_was_cut(label, buffer),
                              shown != sentence && text_was_cut(shown, safe_text(sentence, "")));
#endif
    }
    nk_ui_end_container(ui);
    return pressed;
}

bool scr_wizard_switch(NkUi *ui, NkUiId id, NkUiId text_id, const char *name,
                          const char *sentence, bool on, float width,
                          const WizardColumn *column) {
    return scr_wizard_value(ui, id, text_id, name, NULL, sentence, on, width, column);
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
    const NkUiPromptItem prompts_first[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(FORM_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(FORM_TYPE)},
        {NK_UI_PROMPT_ACT_OPTIONS, NK_UI_STR(FORM_DELETE)}, {NK_UI_PROMPT_ACT_MENU, NK_UI_STR(FORM_DONE)},
        {NK_UI_PROMPT_ACT_BACK, model && model->language ? NK_UI_STR(WIZARD_BACK) : NK_UI_STR(FORM_SKIP)}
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
    if (model->language) scr_wizard_steps(ui, 3, model->omitted, inner);
    else scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND,
                     model->ra_username_mode || model->ra_password_mode ? NK_UI_STR(FORM_RETROACHIEVEMENTS)
                     : model->steam_key_mode || model->steam_text_mode ? NK_UI_STR(STEAM_ART_TITLE)
                     : model->local_play_mode ? NK_UI_STR(FORM_LOCAL_PLAY)
                     : model->server_mode || model->port_mode ? NK_UI_STR(FORM_ONLINE_PLAY) : NK_UI_STR(FORM_NICKNAME),
                     theme->info);
    nk_ui_text_role(ui, FLOW_ID_TITLE,
                    model->ra_username_mode ? NK_UI_STR(FORM_USERNAME)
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
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    model->ra_username_mode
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
                                         model->ra_password_mode ? NK_UI_STR(FORM_TYPE_YOUR_PASSWORD)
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
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_2);
    row.align_y = NK_UI_ALIGN_CENTER;
    bool controls = model->language && nk_ui_begin_container(ui, WIZ_ID(0x700u), &row, NULL);
    float room = inner;
    if (!secret && !(model->refused && (model->server_mode || model->port_mode))) {
        /* The count, in the warning colour once the text is full. A password has none: its
           stars already show how long it is. Nor has a refused address or port, whose length is not
           why: at larger text the reason needs the room. */
        char count[32];
        bool full = strlen(typed) >= keyboard->cap;
        (void)ui_keyboard_count_text(keyboard, count, sizeof(count));
        if (controls) {
            NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            room -= nk_ui_text_width(ui, count, &style) + NK_UI_SPACE_2;
        }
        nk_ui_text_role(ui, FLOW_ID_NICKNAME_COUNT, count, NK_UI_TYPE_CAPTION,
                        full ? theme->warning : theme->muted);
    }
    if (controls) {
        char label[SCR_WIZARD_LABEL_MAX];
        room -= nk_ui_button_width(ui, NK_UI_STR(WIZARD_BACK), 0) + NK_UI_SPACE_2;
        if (nk_ui_button(ui, PLAYER_UI_ID_LANGUAGE,
                         scr_wizard_label(ui, label, sizeof(label), NK_UI_STR(GAME_LANGUAGE),
                                          model->language, room), NK_UI_BUTTON_GROW))
            result = action(PLAYER_UI_ACTION_SETTINGS, 0, (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_LANGUAGE);
        if (nk_ui_button(ui, PLAYER_UI_ID_WIZARD_BACK, NK_UI_STR(WIZARD_BACK), 0) ||
            nk_ui_take_event(ui, NK_UI_EV_BACK, NULL))
            result = action(PLAYER_UI_ACTION_WIZARD, 0, (PlayerUiPrimaryAction)PLAYER_UI_WIZARD_BACK);
        nk_ui_end_container(ui);
    }
    if (model->refused) {
        char server_note[320];
        /* A refused server says why first, by name; the server in use stays. */
        if (model->local_play_mode) {
            (void)snprintf(server_note, sizeof(server_note),
                           NK_UI_STR(FORM_HOST_ADDRESS_REFUSED_FORMAT),
                           model->refused_reason ? model->refused_reason
                                                 : NK_UI_STR(FORM_IT_IS_NOT_A_SERVER_ADDRESS));
        } else {
            (void)snprintf(server_note, sizeof(server_note),
                           NK_UI_STR(FORM_SERVER_ADDRESS_REFUSED_FORMAT),
                           model->refused_reason ? model->refused_reason
                                                 : NK_UI_STR(FORM_IT_IS_NOT_A_SERVER_ADDRESS));
        }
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

WizardColumn scr_online_developer_column(NkUi *ui, bool developer, float width) {
    const WizardRow rows[] = {
        {NK_UI_STR(FORM_DEVELOPER_MODE), developer ? NK_UI_STR(FORM_ON) : NK_UI_STR(FORM_OFF),
            WIZARD_DEVELOPER_SENTENCE}
    };
    return scr_wizard_column(ui, rows, 1u, width, false);
}
