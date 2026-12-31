/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Controller settings: the PSP buttons in two columns of named rows, each binding on the
   button that rebinds it, beside the stick and trigger card with the live input. The
   mapping being edited is named on the buttons card, so the scope is stated, never
   implied (#520). CONTROLLER and KEYBOARD above the cards choose whose bindings the rows
   show; for the keyboard the stick card holds the stick's four keys and names the keys
   Nakagawa keeps, for the controller it chooses the stick (#1299). Every change is saved
   as it is made. While a guided calibration runs, its step replaces the cards, and so do
   the mouse aiming settings, which MOUSE AIM under the keyboard's stick card opens
   (#1791). Under a top bar with SETTINGS active, as the Settings page. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define PAD_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, (offset))
#define PAD_ID_ROOT PAD_ID(0x000001u)
#define PAD_ID_TOP PAD_ID(0x000010u)
#define PAD_ID_BODY PAD_ID(0x000020u)
#define PAD_ID_COLUMN PAD_ID(0x000021u)
#define PAD_ID_HEAD PAD_ID(0x000022u)
#define PAD_ID_CARDS PAD_ID(0x000023u)
#define PAD_ID_BUTTONS PAD_ID(0x000024u)
#define PAD_ID_STICK PAD_ID(0x000025u)
#define PAD_ID_ACTIONS PAD_ID(0x000026u)
#define PAD_ID_GRID PAD_ID(0x000027u)
#define PAD_ID_GRID_SPAN 0x4u
#define PAD_ID_LIVE PAD_ID(0x000030u)
#define PAD_ID_SPACER PAD_ID(0x000031u)
#define PAD_ID_DEVICE PAD_ID(0x000032u)
#define PAD_ID_DEVICE_BUTTONS PAD_ID(0x000033u)
#define PAD_ID_SETUP_NOTE PAD_ID(0x000039u)
#define PAD_ID_PROMPTS PAD_ID(0x000040u)
#define PAD_ID_WAVES PAD_ID(0x000050u)
#define PAD_ID_ROWS PAD_ID(0x000100u)         /* + control * 4, + 0-2: a binding row's parts */
#define PAD_ID_ROWS_SPAN 0x80u
#define PAD_ID_GLYPH_CELLS PAD_ID(0x000200u)  /* + control: the cell a binding's glyph sits in */
#define PAD_ID_GLYPH_CELLS_SPAN 0x20u
#define PAD_ID_STEPPERS PAD_ID(0x000280u)     /* + k * 4, + 0-2: a stick card row's parts */
#define PAD_ID_STEPPERS_SPAN 0x10u
#define PAD_ID_AIM_ROWS PAD_ID(0x000300u)     /* + k * 4, + 0-3: a mouse aiming row's parts */
#define PAD_ID_AIM_ROWS_SPAN 0x20u
#define PAD_ID_SECOND_POINTS PAD_ID(0x000320u) /* the second stick's two points, side by side */
#define PAD_ID_SECOND_POINTS_SPAN 0x4u
#define PAD_ID_PREVIEW PAD_ID(0x000400u)
#define PAD_ID_ZONE PAD_ID(0x000410u)
#define PAD_ID_ZONE_SPAN 0x10u
#define PAD_ID_STEP PAD_ID(0x000420u)
#define PAD_ID_STEP_SPAN 0x6u
#define PAD_ID_ORIENTATION PAD_ID(0x000430u)
#define PAD_ID_RESIZE PAD_ID(0x000431u)
#define PAD_ID_TEXT PAD_ID(0x001000u)
#define PAD_ID_TEXT_SPAN 0x1000u

static PlayerUiAction controller_op(PlayerUiControllerOp op, size_t control) {
    PlayerUiAction result;
    result.kind = PLAYER_UI_ACTION_CONTROLLER;
    result.primary = (PlayerUiPrimaryAction)op;
    result.title_index = control;
    return result;
}

/* A label cut to the room a small button of `width` has for it. */
static const char *controller_button_label(NkUi *ui, const char *label, float width) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_LABEL_S, 0u);
    return nk_ui_text_clamp(ui, label, &text,
                            width - 2.0f * NK_UI_SPACE_3 - 2.0f, 1);
}

/* The PSP buttons' rows in each of the page's two columns. */
#define PAD_ROWS (PLAYER_UI_CONTROLLER_BUTTONS / 2u)

/* A binding's glyph, centred in a cell as wide as the widest one (CREATE, six letters
   on a pill, is 43.6 px at 20 px tall), so the buttons after it line up. */
#define PAD_GLYPH_HEIGHT 20.0f
#define PAD_GLYPH_CELL 44.0f
static void controller_glyph(NkUi *ui, const PlayerUiControllerModel *model, size_t control) {
    const PlayerUiBindingGlyph *glyph = &model->glyphs[control];
    NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(PAD_GLYPH_CELL), sizing_fit(),
                                  0.0f);
    cell.align_x = NK_UI_ALIGN_CENTER;
    cell.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, (NkUiId)(PAD_ID_GLYPH_CELLS + (NkUiId)control), &cell,
                               NULL)) {
        return;
    }
    if (glyph->shown) {
        (void)nk_ui_prompt_glyph_in(ui, PLAYER_UI_ID_CONTROLLER_GLYPH(control), model->glyph_style,
                                    glyph->action, glyph->label, PAD_GLYPH_HEIGHT);
    }
    nk_ui_end_container(ui);
}

/* A control's name and its end: the longest, "L trigger (L1)", has 14 characters. */
#define PAD_NAME_CAP 64u
/* A name on two lines is a label, not a paragraph: set at 16 px a line, the two are no taller
   than the 34 px button beside them, and at 150 % text a page whose six rows with a name of
   two words all wrap still fits the launcher's 720 px design height. */
#define PAD_NAME_LINE_HEIGHT 16.0f

/* Breaks a control's name into two lines at the space that leaves the longer of them the
   shortest, and returns the width that one needs; a name with no space needs its own width.
   `out` takes the name with its line break; a name too long for it stays on one line. */
static float controller_break_name(NkUi *ui, const char *name, char *out, size_t cap) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    float need = nk_ui_text_width(ui, name, &text);
    size_t best = 0u;
    (void)snprintf(out, cap, "%s", name);
    if (strlen(name) >= cap) return need;
    for (size_t i = 1u; name[i] != '\0'; ++i) {
        float first;
        float rest;
        if (name[i] != ' ' || name[i + 1u] == '\0') continue;
        out[i] = '\0';
        first = nk_ui_text_width(ui, out, &text);
        out[i] = ' ';
        rest = nk_ui_text_width(ui, name + i + 1u, &text);
        if (rest > first) first = rest;
        if (first < need) {
            need = first;
            best = i;
        }
    }
    if (best > 0u) out[best] = '\n';
    return need;
}

/* The width in which every one of `names` shows whole on `lines` lines (1 or 2). */
static float controller_names_width(NkUi *ui, const char *const *names, size_t count, int lines) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    char broken[PAD_NAME_CAP];
    float widest = 0.0f;
    for (size_t i = 0u; i < count; ++i) {
        const char *name = safe_text(names[i], NK_UI_STR(CONTROLLER_BUTTON));
        float need = lines > 1 ? controller_break_name(ui, name, broken, sizeof(broken))
                               : nk_ui_text_width(ui, name, &text);
        if (need > widest) widest = need;
    }
    return ceilf(widest);
}

/* The width the buttons of `count` controls from `first` need to show their bindings, and the
   words a control waiting for an input shows, whole. */
static float controller_bindings_width(NkUi *ui, const PlayerUiControllerModel *model,
                                       size_t first, size_t count) {
    float widest = nk_ui_button_width(ui, model->keyboard ? NK_UI_STR(CONTROLLER_PRESS_A_KEY)
                                                          : NK_UI_STR(CONTROLLER_PRESS_A_BUTTON),
                                      NK_UI_BUTTON_SMALL);
    for (size_t i = first; i < first + count; ++i) {
        float need = nk_ui_button_width(ui, safe_text(model->bindings[i], NK_UI_STR(CONTROLLER_NONE)),
                                        NK_UI_BUTTON_SMALL);
        if (need > widest) widest = need;
    }
    /* controller_button_label keeps 2 px spare beside the padding. */
    return widest + 2.0f;
}

/* Whether a control's name takes a second line in a name column this wide. */
static bool controller_name_wraps(NkUi *ui, const char *name, float name_width) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
    return nk_ui_text_width(ui, safe_text(name, NK_UI_STR(CONTROLLER_BUTTON)), &text) > name_width;
}

/* One PSP control: its name, the glyph of what it is bound to, then its binding in
   words on the button that rebinds it. A name wider than its column wraps onto a second
   line; `two_lines` gives the row that height even when its own name needs one line, so it
   stays level with the row beside it. The control the status note names (it gave
   its input to the last binding) has its name in the note's colour. */
static void controller_row(NkUi *ui, const PlayerUiControllerModel *model, size_t control,
                           const char *name, float name_width, bool two_lines,
                           float button_width, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_2);
    NkUiId base = (NkUiId)(PAD_ID_ROWS + (NkUiId)control * 4u);
    bool capturing = model->capturing == (int)control;
    bool noted = model->noted == (int)control;
    const char *shown = safe_text(name, NK_UI_STR(CONTROLLER_BUTTON));
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S,
                                    model->conflicted[control] || (noted && model->status_error)
                                        ? theme->error
                                        : noted ? theme->accent_dark : theme->paper);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (two_lines) {
        text.line_height = PAD_NAME_LINE_HEIGHT;
        row.height.min = 2.0f * nk_ui_line_height(ui, &text);
    }
    if (two_lines && controller_name_wraps(ui, name, name_width)) {
        char broken[PAD_NAME_CAP];
        if (controller_break_name(ui, shown, broken, sizeof(broken)) <= name_width) {
            shown = nk_ui_frame_text(ui, broken);
        } else {
            shown = nk_ui_text_clamp(ui, shown, &text, name_width, 2);
        }
    } else {
        shown = nk_ui_text_clamp(ui, shown, &text, name_width, 1);
    }
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return;
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(name_width), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text(ui, base + 2u, shown, &text);
            nk_ui_end_container(ui);
        }
    }
    controller_glyph(ui, model, control);
    uint32_t column = control >= PLAYER_UI_CONTROLLER_STICK_KEY
        ? NK_UI_BUTTON_RIGHT_COLUMN : NK_UI_BUTTON_LEFT_COLUMN;
    if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_BUTTON(control),
                     controller_button_label(ui, capturing ? (model->keyboard ? NK_UI_STR(CONTROLLER_PRESS_A_KEY)
                                                                              : NK_UI_STR(CONTROLLER_PRESS_A_BUTTON))
                                                           : safe_text(model->bindings[control],
                                                                       NK_UI_STR(CONTROLLER_NONE)),
                                             button_width),
                     NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | column |
                         (capturing ? NK_UI_BUTTON_PRIMARY : 0u))) {
        *result = controller_op(PLAYER_UI_CONTROLLER_REBIND, control);
    }
    access_row(ui, PLAYER_UI_ID_CONTROLLER_BUTTON(control), name,
               capturing ? (model->keyboard ? NK_UI_STR(CONTROLLER_PRESS_A_KEY)
                                            : NK_UI_STR(CONTROLLER_PRESS_A_BUTTON))
                         : safe_text(model->bindings[control], NK_UI_STR(CONTROLLER_NONE)),
               NULL);
    nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_BUTTON(control));
    nk_ui_end_container(ui);
}

/* The room the - and + steps take after a value in words, with the gaps before them. */
static float controller_steps_width(NkUi *ui) {
    return nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_DECREASE), NK_UI_BUTTON_SMALL) +
           nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_INCREASE), NK_UI_BUTTON_SMALL) +
           2.0f * NK_UI_SPACE_2;
}

/* A value in words with the - and + steps that change it. */
static void controller_stepper(NkUi *ui, uint32_t k, const char *value, float width,
                               NkUiId down, NkUiId up, PlayerUiControllerOp down_op,
                               PlayerUiControllerOp up_op, PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_2);
    NkUiId base = (NkUiId)(PAD_ID_STEPPERS + k * 4u);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return;
    {
        float text_width = width - controller_steps_width(ui);
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), 0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text(ui, base + 2u, nk_ui_text_clamp(ui, safe_text(value, ""), &text,
                                                       text_width, 1), &text);
            nk_ui_end_container(ui);
        }
    }
    uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_RIGHT_COLUMN;
    if (nk_ui_button(ui, down, NK_UI_STR(CONTROLLER_DECREASE), flags)) *result = controller_op(down_op, 0u);
    if (nk_ui_button(ui, up, NK_UI_STR(CONTROLLER_INCREASE), flags)) *result = controller_op(up_op, 0u);
    access_row(ui, down, value, NULL, NK_UI_STR(SHARED_ACCESS_DECREASE));
    access_row(ui, up, value, NULL, NK_UI_STR(SHARED_ACCESS_INCREASE));
    nk_ui_focus_changes(ui, down);
    nk_ui_focus_changes(ui, up);
    nk_ui_end_container(ui);
}

/* Which controller stick drives the PSP stick, named on the button that switches it:
   124 px, or as wide as its longer word at a larger text size. */
#define PAD_STICK_BUTTON_WIDTH 124.0f
static void controller_stick_choice(NkUi *ui, const PlayerUiControllerModel *model, float width,
                                    PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_2);
    NkUiId base = (NkUiId)(PAD_ID_STEPPERS + 2u * 4u);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    float button = PAD_STICK_BUTTON_WIDTH;
    {
        /* controller_button_label keeps 2 px spare beside the padding. */
        float need = nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_RIGHT_STICK), NK_UI_BUTTON_SMALL) + 2.0f;
        if (need > button) button = need;
    }
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, base, &row, NULL)) return;
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), 0.0f);
        if (nk_ui_begin_container(ui, base + 1u, &cell, NULL)) {
            nk_ui_text(ui, base + 2u,
                       nk_ui_text_clamp(ui, NK_UI_STR(CONTROLLER_PSP_STICK), &text, width - button - NK_UI_SPACE_2,
                                        1),
                       &text);
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(button), sizing_fit(),
                                      0.0f);
        if (nk_ui_begin_container(ui, base + 3u, &cell, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_STICK,
                             controller_button_label(ui, model->stick_right ? NK_UI_STR(CONTROLLER_RIGHT_STICK)
                                                                            : NK_UI_STR(CONTROLLER_LEFT_STICK),
                                                     button),
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | NK_UI_BUTTON_RIGHT_COLUMN)) {
                *result = controller_op(PLAYER_UI_CONTROLLER_STICK, 0u);
            }
            access_row(ui, PLAYER_UI_ID_CONTROLLER_STICK, NK_UI_STR(CONTROLLER_PSP_STICK),
                       model->stick_right ? NK_UI_STR(CONTROLLER_RIGHT_STICK)
                                          : NK_UI_STR(CONTROLLER_LEFT_STICK), NULL);
            nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_STICK);
            nk_ui_end_container(ui);
        }
    }
    nk_ui_end_container(ui);
}

/* The width of the live input's triggers line at its longest, both pressed all the way. */
static float controller_triggers_width(NkUi *ui) {
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA, 0u);
    char line[96];
    (void)snprintf(line, sizeof(line), NK_UI_STR(ADAPTER_CONTROL_TRIGGERS_LIVE), 32767, 32767);
    /* The layout's sum of its words may come out a pixel wider than the line. */
    return ceilf(nk_ui_text_width(ui, line, &text)) + 1.0f;
}

/* The live input's lines. With `wrap`, for larger text, the PSP stick's line and that of the
   buttons held may take a second row each; the card is wide enough for the other two
   (controller_columns). The room for both rows is kept free while they are not used, so that
   moving the stick or pressing a button does not move the page. */
#define PAD_LIVE_WRAPPED_LINES 2u
static void controller_live(NkUi *ui, const PlayerUiControllerModel *model, float width,
                            bool wrap) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout lines = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 2.0f);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
    if (wrap) {
        lines.gap = 0.0f;
        lines.height.min = (float)(PLAYER_UI_CONTROLLER_LIVE_LINES + PAD_LIVE_WRAPPED_LINES) *
                           nk_ui_line_height(ui, &text);
    }
    if (!nk_ui_begin_container(ui, PAD_ID_LIVE, &lines, NULL)) return;
    for (size_t i = 0u; i < model->live_count && i < PLAYER_UI_CONTROLLER_LIVE_LINES; ++i) {
        const char *line = safe_text(model->live[i], " ");
        text.wrap = wrap && nk_ui_text_width(ui, line, &text) + 1.0f > width;
        if (text.wrap) {
            /* A row the layout breaks also has to hold the space after its last word, which
               the clamp does not count: without room for it the two rows became three. */
            line = nk_ui_text_clamp(ui, line, &text,
                                    width - nk_ui_text_width(ui, " ", &text) - 1.0f, 2);
        } else {
            line = nk_ui_text_clamp(ui, line, &text, width, 1);
        }
        nk_ui_text(ui, (NkUiId)(PAD_ID_TEXT + 0x40u + (NkUiId)i), line, &text);
    }
    nk_ui_end_container(ui);
}

/* CONTROLLER and KEYBOARD: whose bindings the rows show, the one shown filled. The
   pair is 240 px, or as wide as a larger text size makes its two words. */
#define PAD_DEVICE_WIDTH 240.0f
/* The launcher's smallest logical height (PLAYER_UI_DESIGN_HEIGHT, the viewport's
   min_logical_h): a 960 x 540 window, and every 16:9 one. */
#define PAD_DESIGN_HEIGHT 720.0f
static float controller_device_width(NkUi *ui) {
    /* controller_button_label keeps 2 px spare beside the padding. */
    float each = nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_CONTROLLER), NK_UI_BUTTON_SMALL) + 2.0f;
    float pair = 2.0f * each + NK_UI_SPACE_2;
    return pair > PAD_DEVICE_WIDTH ? pair : PAD_DEVICE_WIDTH;
}

static void controller_device(NkUi *ui, const PlayerUiControllerModel *model,
                              PlayerUiAction *result) {
    float width = controller_device_width(ui);
    NkUiLayout pair = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(width), sizing_fit(),
                                  NK_UI_SPACE_2);
    float each = (width - NK_UI_SPACE_2) * 0.5f;
    uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW;
    if (!nk_ui_begin_container(ui, PAD_ID_DEVICE_BUTTONS, &pair, NULL)) return;
    if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SHOW_PAD,
                     controller_button_label(ui, NK_UI_STR(CONTROLLER_CONTROLLER), each),
                     flags | (model->keyboard ? 0u : NK_UI_BUTTON_PRIMARY))) {
        *result = controller_op(PLAYER_UI_CONTROLLER_SHOW_CONTROLLER, 0u);
    }
    if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SHOW_KEYBOARD,
                     controller_button_label(ui, NK_UI_STR(CONTROLLER_KEYBOARD), each),
                     flags | (model->keyboard ? NK_UI_BUTTON_PRIMARY : 0u))) {
        *result = controller_op(PLAYER_UI_CONTROLLER_SHOW_KEYBOARD, 0u);
    }
    nk_ui_end_container(ui);
}

/* For the keyboard, the stick card holds the stick's four keys, each rebound like a
   button's (#1299), then says which keys stay with Nakagawa. The names have 48 px, or as
   much as the longest needs at a larger text size. */
#define PAD_STICK_NAME_WIDTH 48.0f
static const char *const k_stick_directions[PLAYER_UI_CONTROLLER_STICK_KEYS] = {
    NK_UI_STR(CONTROLLER_UP), NK_UI_STR(CONTROLLER_DOWN),
    NK_UI_STR(CONTROLLER_LEFT), NK_UI_STR(CONTROLLER_RIGHT)
};
static float controller_stick_name_width(NkUi *ui) {
    float need = controller_names_width(ui, k_stick_directions, PLAYER_UI_CONTROLLER_STICK_KEYS, 1);
    return need > PAD_STICK_NAME_WIDTH ? need : PAD_STICK_NAME_WIDTH;
}

static void controller_keyboard_card(NkUi *ui, const PlayerUiControllerModel *model, float card,
                                     PlayerUiAction *result) {
    static const char *const kept[] = {NK_UI_STR(CONTROLLER_PAUSE_KEY_HINT), NK_UI_STR(CONTROLLER_FRAME_RATE_KEY_HINT)};
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
    float inner = card - 2.0f * NK_UI_SPACE_5;
    float name_width = controller_stick_name_width(ui);
    if (!nk_ui_card_begin(ui, PAD_ID_STICK, sizing_fixed(card), sizing_grow(), NK_UI_SPACE_2)) {
        return;
    }
    nk_ui_eyebrow(ui, PAD_ID_TEXT + 0x21u, NK_UI_STR(CONTROLLER_ANALOG_STICK));
    for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_STICK_KEYS; ++i) {
        controller_row(ui, model, PLAYER_UI_CONTROLLER_STICK_KEY + i, k_stick_directions[i],
                       name_width, false,
                       inner - name_width - PAD_GLYPH_CELL - 2.0f * NK_UI_SPACE_2, result);
    }
    nk_ui_eyebrow(ui, PAD_ID_TEXT + 0x20u, NK_UI_STR(CONTROLLER_KEYS_NAKAGAWA_KEEPS));
    for (size_t i = 0u; i < sizeof(kept) / sizeof(kept[0]); ++i) {
        nk_ui_text(ui, (NkUiId)(PAD_ID_TEXT + 0x50u + (NkUiId)i),
                   nk_ui_text_clamp(ui, kept[i], &text, inner, 2), &text);
    }
    nk_ui_end_container(ui);
}

/* The Controls page's columns: the page's own, up to 1120 px at the design text size, the
   stick card, one column of binding rows, and its names. */
#define PAD_COLUMN_WIDTH 1120.0f
#define PAD_NAME_WIDTH 104.0f
typedef struct {
    float column;
    float stick_card;
    float buttons_inner;
    float half;
    float name_width;
    bool wraps[PAD_ROWS]; /* a name in this row, in either column, takes two lines */
    bool any_wraps;
    bool menus_give_way; /* the row under the cards has no room for the menus' button */
} ControllerColumns;

/* A button under the cards. `end`: it stands at the right end. */
typedef struct {
    NkUiId id;
    const char *label;
    PlayerUiControllerOp op;
    bool end;
} ControllerAction;
#define PAD_ACTIONS_MAX 6u

/* The row of buttons under the cards, from left to right. The second stick's button and Back sit at
   its right end, under the stick card, so Down from Calibrate reaches one of them rather than a
   binding in the grid; Left and Right stay in the row. A page at a larger text size is full to its
   last line, so the row can't become two, except on a small screen, whose page scrolls
   (controller_actions_two_rows). The page of a game's own mapping has the most buttons; where they
   don't fit, the menus' button gives way (`menus` false): it is part of no mapping and stands on
   the global mapping's page, which the button beside it opens. */
static size_t controller_action_list(const PlayerUiControllerModel *model, bool menus,
                                     ControllerAction list[PAD_ACTIONS_MAX]) {
    size_t count = 0u;
    list[count++] = (ControllerAction){PLAYER_UI_ID_CONTROLLER_RESET,
                                       NK_UI_STR(CONTROLLER_RESET_TO_DEFAULTS),
                                       PLAYER_UI_CONTROLLER_RESET, false};
    /* For the controller, the button that selects in the launcher and the in-game menu (#2576).
       It is no part of a mapping, so its words name the menus. */
    if (!model->keyboard && menus) {
        list[count++] = (ControllerAction){
            PLAYER_UI_ID_CONTROLLER_CONFIRM,
            model->confirm_east ? NK_UI_STR(CONTROLLER_MENU_SELECT_RIGHT)
                                : NK_UI_STR(CONTROLLER_MENU_SELECT_BOTTOM),
            PLAYER_UI_CONTROLLER_TOGGLE_CONFIRM, false};
    }
    /* With a mapping of the game's own, the other of the two to look at and change (#5648).
       The button keeps its place and the focus on both. */
    if (model->offer_scope && model->has_own) {
        list[count++] = (ControllerAction){
            PLAYER_UI_ID_CONTROLLER_OTHER_MAPPING,
            model->scope_title ? NK_UI_STR(CONTROLLER_EDIT_GLOBAL_MAPPING)
                               : NK_UI_STR(CONTROLLER_EDIT_THIS_GAMES_MAPPING),
            PLAYER_UI_CONTROLLER_SHOW_OTHER_MAPPING, false};
    }
    /* Which one the game uses, offered only with a game selected (#520): to the global one,
       which drops its own, from its own page only. */
    if (model->offer_scope && (model->scope_title || !model->has_own)) {
        list[count++] = (ControllerAction){
            PLAYER_UI_ID_CONTROLLER_SCOPE,
            model->scope_title ? NK_UI_STR(CONTROLLER_USE_THE_GLOBAL_MAPPING)
                               : NK_UI_STR(CONTROLLER_USE_THIS_GAMES_OWN_MAPPING),
            PLAYER_UI_CONTROLLER_TOGGLE_SCOPE, false};
    }
    if (model->keyboard) {
        /* Mouse aiming (#1791) is the keyboard and mouse's: under the stick card, whose stick it
           moves, its button says whether it is on and opens its settings. The card itself has no
           room for it at the largest text size. */
        list[count++] = (ControllerAction){
            PLAYER_UI_ID_CONTROLLER_AIM_OPEN,
            safe_text(model->aim, NK_UI_STR(CONTROLLER_AIM_OFF_LABEL)),
            PLAYER_UI_CONTROLLER_AIM_OPEN, true};
    } else {
        /* The second stick's buttons (#1791) are the controller's, in the same place. */
        list[count++] = (ControllerAction){
            PLAYER_UI_ID_CONTROLLER_SECOND_OPEN,
            safe_text(model->second_stick, NK_UI_STR(CONTROLLER_SECOND_STICK_OFF_LABEL)),
            PLAYER_UI_CONTROLLER_SECOND_OPEN, true};
    }
    list[count++] = (ControllerAction){PLAYER_UI_ID_CONTROLLER_BACK, NK_UI_STR(CONTROLLER_BACK),
                                       PLAYER_UI_CONTROLLER_BACK, true};
    return count;
}

/* A small screen with larger text has the buttons of the row's right end in a row of their own. */
static bool controller_actions_two_rows(NkUi *ui) {
    return nk_ui_bar_status(ui)->compact && nk_ui_text_scale(ui) > 1.0f;
}

/* What the row takes with every word whole, the wider one of two; the spacer between its two
   groups has a gap on both of its sides. */
static float controller_actions_width(NkUi *ui, const PlayerUiControllerModel *model, bool menus) {
    ControllerAction list[PAD_ACTIONS_MAX];
    const size_t count = controller_action_list(model, menus, list);
    const bool two = controller_actions_two_rows(ui);
    float rows[2] = {0.0f, 0.0f};
    for (size_t i = 0u; i < count; ++i) {
        float *row = &rows[two && list[i].end ? 1 : 0];
        *row += nk_ui_button_width(ui, list[i].label, NK_UI_BUTTON_ROW) + (*row > 0.0f ? NK_UI_SPACE_3 : 0.0f);
    }
    if (two) return rows[0] > rows[1] ? rows[0] : rows[1];
    return rows[0] + NK_UI_SPACE_3;
}

/* `room`: the row's width. A row that is full to its end stands closer together. */
static void controller_actions(NkUi *ui, const PlayerUiControllerModel *model, bool menus,
                               float room, PlayerUiAction *result) {
    ControllerAction list[PAD_ACTIONS_MAX];
    const size_t count = controller_action_list(model, menus, list);
    const bool two = controller_actions_two_rows(ui);
    const bool full = controller_actions_width(ui, model, menus) > room;
    bool ended = full && !two; /* no spacer */
    NkUiLayout layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                    full ? NK_UI_SPACE_2 : NK_UI_SPACE_3);
    if (nk_ui_begin_container(ui, PAD_ID_ACTIONS, &layout, NULL)) {
        for (size_t i = 0u; i < count; ++i) {
            if (list[i].end && !ended && two) {
                ended = true;
                nk_ui_end_container(ui);
                if (!nk_ui_begin_container(ui, PAD_ID_SPACER, &layout, NULL)) return;
            } else if (list[i].end && !ended) {
                nk_ui_spacer(ui, PAD_ID_SPACER, sizing_grow(), sizing_fixed(1.0f));
                ended = true;
            }
            NkUiId above = model->keyboard
                ? PLAYER_UI_ID_CONTROLLER_BUTTON(PLAYER_UI_CONTROLLER_STICK_KEY + PLAYER_UI_CONTROLLER_STICK_KEYS - 1)
                : PLAYER_UI_ID_CONTROLLER_CALIBRATE;
            /* When the actions wrap, the last button before the break sits
               under the stick card, unless it is the only one there. The
               second row goes Up by position. */
            bool under_stick = two ? i > 0u && i + 1u < count && !list[i].end && list[i + 1u].end : list[i].end;
            unsigned flags = NK_UI_BUTTON_ROW;
            if (model->second_unavailable && list[i].op == PLAYER_UI_CONTROLLER_SECOND_OPEN)
                flags |= NK_UI_BUTTON_DISABLED;
            if (nk_ui_button_between(ui, list[i].id, list[i].label, flags,
                                     under_stick ? above : 0, 0)) {
                *result = controller_op(list[i].op, 0u);
            }
        }
        nk_ui_end_container(ui);
    }
    nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_RESET);
    nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_CONFIRM);
    nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_OTHER_MAPPING);
    nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_SCOPE);
}

/* Sizes the columns for their words. `room` is the width between the page's gutters. Where
   the names and the bindings do not fit side by side, the page's column first grows into the
   room beside it, then a name wraps onto a second line, so no name is cut and no binding of up
   to PLAYER_UI_CONTROLLER_BINDING_CHARS (#5354). */
static ControllerColumns controller_columns(NkUi *ui, const PlayerUiControllerModel *model,
                                            float room) {
    ControllerColumns c;
    const float beside_words = PAD_GLYPH_CELL + 2.0f * NK_UI_SPACE_2;
    const float names = controller_names_width(ui, model->names, PLAYER_UI_CONTROLLER_BUTTONS, 1);
    const float bindings = controller_bindings_width(ui, model, 0u, PLAYER_UI_CONTROLLER_BUTTONS);
    /* Cards pad 20 px either side; the two columns of rows have 16 px between, as the cards
       have. */
    const float around = 2.0f * NK_UI_SPACE_4 + 2.0f * NK_UI_SPACE_5;
    float whole;
    memset(&c, 0, sizeof(c));
    c.column = room < PAD_COLUMN_WIDTH ? room : PAD_COLUMN_WIDTH;
    c.stick_card = c.column >= 1000.0f ? 320.0f : 260.0f;
    {
        const char *const values[] = {model->deadzone, model->trigger};
        float need = 2.0f * NK_UI_SPACE_5;
        if (model->keyboard) {
            need += controller_stick_name_width(ui) + beside_words +
                    controller_bindings_width(ui, model, PLAYER_UI_CONTROLLER_STICK_KEY,
                                              PLAYER_UI_CONTROLLER_STICK_KEYS);
        } else {
            const float triggers = controller_triggers_width(ui);
            float words = controller_names_width(ui, values, 2u, 1) + controller_steps_width(ui);
            if (words < triggers) words = triggers;
            need += words;
        }
        if (need > c.stick_card) c.stick_card = need;
    }
    whole = 2.0f * (names + beside_words + bindings) + around + c.stick_card;
    if (whole > c.column) c.column = whole < room ? whole : room;
    /* So does the row under the cards, whose words need more than the column at a larger text size
       on the page of a game's own mapping. */
    whole = controller_actions_width(ui, model, true);
    if (whole > room && model->offer_scope && model->has_own && model->scope_title) {
        c.menus_give_way = true;
        whole = controller_actions_width(ui, model, false);
    }
    if (whole > c.column) c.column = whole < room ? whole : room;
    c.buttons_inner = c.column - NK_UI_SPACE_4 - c.stick_card - 2.0f * NK_UI_SPACE_5;
    c.half = (c.buttons_inner - NK_UI_SPACE_4) * 0.5f;
    c.name_width = c.half * 0.36f;
    if (c.name_width > PAD_NAME_WIDTH) c.name_width = PAD_NAME_WIDTH;
    {
        /* What the bindings leave: no wider than the names, and never less than two lines of
           every name take. */
        float left = c.half - beside_words - bindings;
        if (names > c.name_width || left < c.name_width) {
            float two_lines =
                controller_names_width(ui, model->names, PLAYER_UI_CONTROLLER_BUTTONS, 2);
            c.name_width = left < names ? left : names;
            if (c.name_width < two_lines) c.name_width = two_lines;
        }
    }
    for (size_t row = 0u; row < PAD_ROWS; ++row) {
        c.wraps[row] = controller_name_wraps(ui, model->names[row], c.name_width) ||
                       controller_name_wraps(ui, model->names[PAD_ROWS + row], c.name_width);
        if (c.wraps[row]) c.any_wraps = true;
    }
    return c;
}

/* Whether the page has the height for its tall layout: with its heading and wider gaps. */
static bool controller_tall(NkUi *ui, const PlayerUiControllerModel *model,
                            const ControllerColumns *columns, float height) {
    NkUiTextStyle display = nk_ui_type(NK_UI_TYPE_DISPLAY, 0u);
    /* What the tall layout adds to the compact one: the heading, and the wider gaps between
       the column's three parts and between the seven rows of each column of bindings. */
    float extra = nk_ui_line_height(ui, &display) + NK_UI_SPACE_1 +
                  2.0f * (NK_UI_SPACE_4 - NK_UI_SPACE_2) +
                  (float)(PAD_ROWS - 1u) * (NK_UI_SPACE_2 - NK_UI_SPACE_1);
    if (!model->offer_touch_pad && model->setup_offer == NULL && !columns->any_wraps) {
        return height >= 680.0f;
    }
    /* And the wider top margin, which a compact page with wrapped names gives up. */
    if (columns->any_wraps) extra += NK_UI_SPACE_7 - NK_UI_SPACE_4;
    /* The touch pad button, a two-line status and the recovery hint make the head taller than
       on a desktop, and a wrapped name makes its row taller, so 680 px does not hold. The
       compact layout is made to fit the launcher's 720 px design height with them at every
       text size; the tall one is taken only with its own extra height on top of that. */
    return height >= PAD_DESIGN_HEIGHT + extra;
}

static void controller_mapping(NkUi *ui, const PlayerUiControllerModel *model,
                               const ControllerColumns *columns, bool tall,
                               PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    bool show_touch_pad_hint = model->offer_touch_pad && !model->touch_pad_on;
    const float column = columns->column;
    const float stick_card = columns->stick_card;
    const float buttons_inner = columns->buttons_inner;
    const float half = columns->half;
    const float name_width = columns->name_width;
    const char *status = safe_text(model->status, NK_UI_STR(CONTROLLER_REMAP_INSTRUCTIONS));
    if (model->second_unavailable && !model->keyboard && !model->status_error && model->capturing < 0)
        status = NK_UI_STR(GAME_UPDATE_SETTING);
    NkUiTextStyle status_text = nk_ui_type(NK_UI_TYPE_BODY_S,
                                           model->status_error ? theme->error : theme->muted);
    NkUiTextStyle hint_text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
    const char *touch_pad_label = model->touch_pad_on ? NK_UI_STR(CONTROLLER_TOUCH_PAD_ON)
                                                      : NK_UI_STR(CONTROLLER_TOUCH_PAD_OFF);
    float status_width;
    const unsigned device_flags = NK_UI_BUTTON_ROW | (model->offer_touch_pad ? NK_UI_BUTTON_SMALL : 0u);
    /* The status beside the device choices: one line, or two beside the Android touch pad
       button, which takes room from it. Two lines there have about the room one line had
       without the button, so a conflict still names both controls and a key capture still
       says how to stop (#4239). */
    int status_lines = model->offer_touch_pad || model->setup_offer != NULL ? 2 : 1;
    char eyebrow[160];
    NkUiLayout layout;
    status_width = column - controller_device_width(ui) - NK_UI_SPACE_3;
    if (model->offer_touch_pad) {
        status_width -= nk_ui_button_width(ui, touch_pad_label, device_flags) + NK_UI_SPACE_3;
        status_width -= nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_LAYOUT), device_flags) + NK_UI_SPACE_3;
    }
    if (model->setup_offer != NULL) {
        status_width -= nk_ui_button_width(ui, model->setup_offer, device_flags) + NK_UI_SPACE_3;
    }
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_fit(),
                         tall ? NK_UI_SPACE_4 : NK_UI_SPACE_2);
    if (!nk_ui_begin_container(ui, PAD_ID_COLUMN, &layout, NULL)) return;
    {
        NkUiLayout head = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                      NK_UI_SPACE_1);
        if (nk_ui_begin_container(ui, PAD_ID_HEAD, &head, NULL)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                         NK_UI_SPACE_3);
            row.align_y = NK_UI_ALIGN_CENTER;
            /* The SETTINGS tab names the area, so a short window drops the
               heading to keep every row on screen. */
            if (tall) {
                nk_ui_text_role(ui, PAD_ID_TEXT + 0u, NK_UI_STR(CONTROLLER_TITLE), NK_UI_TYPE_DISPLAY,
                                theme->paper);
            }
            if (nk_ui_begin_container(ui, PAD_ID_DEVICE, &row, NULL)) {
                controller_device(ui, model, result);
                /* Keep the touch pad with the device choices so it does not crowd out the
                   mapping actions at large text sizes (#4239). */
                if (model->offer_touch_pad &&
                    nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_TOUCH_PAD, touch_pad_label, device_flags)) {
                    *result = controller_op(PLAYER_UI_CONTROLLER_TOGGLE_TOUCH_PAD, 0u);
                }
                nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_TOUCH_PAD);
                if (model->offer_touch_pad &&
                    nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_LAYOUT, NK_UI_STR(CONTROLLER_LAYOUT),
                                 device_flags)) {
                    *result = controller_op(PLAYER_UI_CONTROLLER_LAYOUT_OPEN, 0u);
                }
                /* A controller SDL has no layout for does nothing until it is set up (#2576), so
                   the offer sits beside the line that says one is connected. */
                if (model->setup_offer != NULL &&
                    nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SETUP, model->setup_offer, device_flags)) {
                    *result = controller_op(PLAYER_UI_CONTROLLER_SETUP_START, 0u);
                }
                nk_ui_text(ui, PAD_ID_TEXT + 1u,
                           nk_ui_text_clamp(ui, status, &status_text, status_width, status_lines),
                           &status_text);
                nk_ui_end_container(ui);
            }
            /* With the Android touch pad off, how to turn it back on from a game (#4239): the
               pause menu has no switch for it. */
            if (show_touch_pad_hint) {
                nk_ui_text(ui, PAD_ID_TEXT + 2u,
                           nk_ui_text_clamp(ui, NK_UI_STR(CONTROLLER_TOUCH_PAD_OFF_HINT),
                                            &hint_text, column, 2),
                           &hint_text);
            }
            nk_ui_end_container(ui);
        }
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
    if (nk_ui_begin_container(ui, PAD_ID_CARDS, &layout, NULL)) {
        if (nk_ui_card_begin(ui, PAD_ID_BUTTONS, sizing_grow(), sizing_grow(), NK_UI_SPACE_2)) {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_EYEBROW,
                                            model->scope_title ? theme->ready : theme->muted);
            (void)snprintf(eyebrow, sizeof(eyebrow), NK_UI_STR(CONTROLLER_MAPPING_SCOPE_FORMAT),
                           model->keyboard ? NK_UI_STR(CONTROLLER_KEYS) : NK_UI_STR(CONTROLLER_BUTTONS),
                           safe_text(model->scope, NK_UI_STR(CONTROLLER_GLOBAL_MAPPING)));
            nk_ui_text(ui, PAD_ID_TEXT + 0x10u,
                       nk_ui_text_clamp(ui, nk_ui_caps(ui, eyebrow), &text, buttons_inner, 1),
                       &text);
            layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
            if (nk_ui_begin_container(ui, PAD_ID_GRID, &layout, NULL)) {
                for (size_t col = 0u; col < 2u; ++col) {
                    NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(half),
                                                  sizing_fit(),
                                                  tall ? NK_UI_SPACE_2 : NK_UI_SPACE_1);
                    if (!nk_ui_begin_container(ui, (NkUiId)(PAD_ID_GRID + 1u + (NkUiId)col),
                                               &list, NULL)) {
                        continue;
                    }
                    for (size_t row = 0u; row < PAD_ROWS; ++row) {
                        size_t control = col * PAD_ROWS + row;
                        controller_row(ui, model, control, model->names[control], name_width,
                                       columns->wraps[row],
                                       half - name_width - PAD_GLYPH_CELL - 2.0f * NK_UI_SPACE_2,
                                       result);
                    }
                    nk_ui_end_container(ui);
                }
                /* Left and Right go to the control beside, never to a nearer button of the row
                   under the cards. */
                for (size_t row = 0u; row < PAD_ROWS; ++row) {
                    nk_ui_focus_beside(ui, PLAYER_UI_ID_CONTROLLER_BUTTON(row), 0u,
                                       PLAYER_UI_ID_CONTROLLER_BUTTON(PAD_ROWS + row));
                    nk_ui_focus_beside(ui, PLAYER_UI_ID_CONTROLLER_BUTTON(PAD_ROWS + row),
                                       PLAYER_UI_ID_CONTROLLER_BUTTON(row), 0u);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        if (model->keyboard) {
            controller_keyboard_card(ui, model, stick_card, result);
        } else if (nk_ui_card_begin(ui, PAD_ID_STICK, sizing_fixed(stick_card), sizing_grow(),
                                    NK_UI_SPACE_2)) {
            float inner = stick_card - 2.0f * NK_UI_SPACE_5;
            nk_ui_eyebrow(ui, PAD_ID_TEXT + 0x20u, NK_UI_STR(CONTROLLER_STICK_AND_TRIGGERS));
            controller_stick_choice(ui, model, inner, result);
            controller_stepper(ui, 0u, model->deadzone, inner,
                               PLAYER_UI_ID_CONTROLLER_DEADZONE_DOWN,
                               PLAYER_UI_ID_CONTROLLER_DEADZONE_UP,
                               PLAYER_UI_CONTROLLER_DEADZONE_DOWN,
                               PLAYER_UI_CONTROLLER_DEADZONE_UP, result);
            controller_stepper(ui, 1u, model->trigger, inner,
                               PLAYER_UI_ID_CONTROLLER_TRIGGER_DOWN,
                               PLAYER_UI_ID_CONTROLLER_TRIGGER_UP,
                               PLAYER_UI_CONTROLLER_TRIGGER_DOWN,
                               PLAYER_UI_CONTROLLER_TRIGGER_UP, result);
            if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_CALIBRATE, NK_UI_STR(CONTROLLER_CALIBRATE_STICK),
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_GROW | NK_UI_BUTTON_RIGHT_COLUMN)) {
                *result = controller_op(PLAYER_UI_CONTROLLER_CALIBRATE, 0u);
            }
            nk_ui_eyebrow(ui, PAD_ID_TEXT + 0x21u, NK_UI_STR(CONTROLLER_LIVE_INPUT));
            controller_live(ui, model, inner, nk_ui_text_scale(ui) > 1.0f);
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    controller_actions(ui, model, !columns->menus_give_way, column, result);
    nk_ui_end_container(ui);
}

/* A mouse aiming row: its control in a cell on the left, then the setting in words. The
   controls are full height (NK_UI_CONTROL_HEIGHT, the smallest pointer target), not the
   cards' small inline ones. The cell is as wide in every row, so the controls read as one
   column, as a Settings page's do, and Up and Down move straight through it: 112 px, or as
   wide as a larger text size makes the switch's longer word or a stepper's two steps. Left
   and Right stay in the row. */
#define PAD_AIM_ROW(k) ((NkUiId)(PAD_ID_AIM_ROWS + (uint32_t)(k) * 4u))
#define PAD_AIM_CELL_WIDTH 112.0f
static float controller_aim_cell_width(NkUi *ui) {
    float word = nk_ui_toggle_width(ui, NULL);
    float steps = 2.0f * nk_ui_button_width(ui, NK_UI_STR(CONTROLLER_INCREASE), 0u) + NK_UI_SPACE_2;
    float cell = PAD_AIM_CELL_WIDTH;
    if (word > cell) cell = word;
    if (steps > cell) cell = steps;
    return cell;
}

/* Opens row k and its control cell. False: nothing is open. */
static bool controller_aim_row_begin(NkUi *ui, uint32_t k, float cell_width) {
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(cell_width), sizing_fit(),
                                  NK_UI_SPACE_2);
    row.align_y = NK_UI_ALIGN_CENTER;
    if (!nk_ui_begin_container(ui, PAD_AIM_ROW(k), &row, NULL)) return false;
    if (!nk_ui_begin_container(ui, PAD_AIM_ROW(k) + 1u, &cell, NULL)) {
        nk_ui_end_container(ui);
        return false;
    }
    return true;
}

/* Closes the control cell, writes the setting's words in the room beside it, and closes
   the row. */
static void controller_aim_row_end(NkUi *ui, uint32_t k, const char *words, float room) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    NkUiLayout cell = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), 0.0f);
    nk_ui_end_container(ui);
    if (nk_ui_begin_container(ui, PAD_AIM_ROW(k) + 2u, &cell, NULL)) {
        nk_ui_text(ui, PAD_AIM_ROW(k) + 3u, nk_ui_text_clamp(ui, words, &text, room, 1), &text);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* The whole control cell changes the switch. */
static void controller_aim_switch(NkUi *ui, uint32_t k, const char *name, bool on, NkUiId id,
                                  PlayerUiControllerOp op, float cell_width, float width,
                                  PlayerUiAction *result) {
    if (!controller_aim_row_begin(ui, k, cell_width)) return;
    if (nk_ui_toggle(ui, id, NULL, on, NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW)) {
        *result = controller_op(op, 0u);
    }
    nk_ui_access_set(ui, id, name);
    controller_aim_row_end(ui, k, name, width - cell_width - NK_UI_SPACE_3);
}

/* The < and > that choose a direction's button (#1791), before "Up: Triangle". */
static void controller_second_button(NkUi *ui, uint32_t dir, const char *value, float cell_width,
                                     float width, PlayerUiAction *result) {
    const NkUiId previous = (NkUiId)(PLAYER_UI_ID_CONTROLLER_SECOND_BUTTONS + dir * 2u);
    const uint32_t flags = NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW;
    if (!controller_aim_row_begin(ui, dir, cell_width)) return;
    if (nk_ui_button(ui, previous, NK_UI_STR(SETTINGS_PREVIOUS_VALUE), flags)) {
        *result = controller_op(PLAYER_UI_CONTROLLER_SECOND_PREVIOUS, dir);
    }
    if (nk_ui_button(ui, previous + 1u, NK_UI_STR(SETTINGS_NEXT_VALUE), flags)) {
        *result = controller_op(PLAYER_UI_CONTROLLER_SECOND_NEXT, dir);
    }
    access_row(ui, previous, value, NULL, NK_UI_STR(LIBRARY_PREVIOUS));
    access_row(ui, previous + 1u, value, NULL, NK_UI_STR(LIBRARY_NEXT));
    nk_ui_focus_changes(ui, previous);
    nk_ui_focus_changes(ui, previous + 1u);
    controller_aim_row_end(ui, dir, value, width - cell_width - NK_UI_SPACE_3);
}

/* A value in words after the - and + steps that change it. */
static void controller_aim_stepper(NkUi *ui, uint32_t k, const char *value, NkUiId down,
                                   NkUiId up, PlayerUiControllerOp down_op,
                                   PlayerUiControllerOp up_op, float cell_width, float width,
                                   PlayerUiAction *result) {
    uint32_t flags = NK_UI_BUTTON_GROW | NK_UI_BUTTON_ROW;
    if (!controller_aim_row_begin(ui, k, cell_width)) return;
    if (nk_ui_button(ui, down, NK_UI_STR(CONTROLLER_DECREASE), flags)) *result = controller_op(down_op, 0u);
    if (nk_ui_button(ui, up, NK_UI_STR(CONTROLLER_INCREASE), flags)) *result = controller_op(up_op, 0u);
    access_row(ui, down, value, NULL, NK_UI_STR(SHARED_ACCESS_DECREASE));
    access_row(ui, up, value, NULL, NK_UI_STR(SHARED_ACCESS_INCREASE));
    nk_ui_focus_changes(ui, down);
    nk_ui_focus_changes(ui, up);
    controller_aim_row_end(ui, k, value, width - cell_width - NK_UI_SPACE_3);
}

/* The mouse aiming settings (#1791), in place of the cards while they are open: the switch,
   the speed and the smoothing in steps, and each direction's inversion, for the mapping the
   eyebrow names. Every change is saved as it is made; Done returns to the keyboard keys. */
static void controller_aim(NkUi *ui, const PlayerUiControllerModel *model, float width,
                           PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    char eyebrow[160];
    float card = width - 2.0f * NK_UI_GUTTER_NARROW;
    float inner;
    NkUiLayout row;
    if (card > 720.0f) card = 720.0f;
    inner = card - 56.0f;
    if (!nk_ui_dialog_begin_scroll(ui, FLOW_ID_CARD, card,
                                   nk_ui_bar_status(ui)->compact ? scr_flow_room(model->logical_height) : 0)) return;
    (void)snprintf(eyebrow, sizeof(eyebrow), NK_UI_STR(CONTROLLER_MOUSE_AIM_SCOPE_FORMAT),
                   safe_text(model->scope, NK_UI_STR(CONTROLLER_GLOBAL_MAPPING)));
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, eyebrow,
                     model->scope_title ? theme->ready : theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(CONTROLLER_AIM_WITH_THE_MOUSE), NK_UI_TYPE_TITLE, theme->paper);
    {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
        nk_ui_text(ui, FLOW_ID_LEAD,
                   nk_ui_text_clamp(ui,
                                    !model->aim_buttons ? NK_UI_STR(CONTROLLER_MOUSE_AIM_LEAD)
                                    : model->aim_no_buttons
                                        ? NK_UI_STR(CONTROLLER_MOUSE_AIM_LEAD_NO_BUTTONS)
                                        : NK_UI_STR(CONTROLLER_MOUSE_AIM_LEAD_BUTTONS),
                                    &text, inner, 3),
                   &text);
    }
    if (scr_wizard_box_begin(ui, 0u)) {
        float rows = inner - 32.0f;
        float cell = controller_aim_cell_width(ui);
        controller_aim_switch(ui, 0u, NK_UI_STR(CONTROLLER_MOUSE_AIM), model->aim_on,
                              PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE,
                              PLAYER_UI_CONTROLLER_AIM_TOGGLE, cell, rows, result);
        controller_aim_stepper(ui, 1u, safe_text(model->aim_speed, NK_UI_STR(CONTROLLER_DEFAULT_AIM_SPEED_LABEL)),
                               PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN,
                               PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP,
                               PLAYER_UI_CONTROLLER_AIM_SPEED_DOWN,
                               PLAYER_UI_CONTROLLER_AIM_SPEED_UP, cell, rows, result);
        controller_aim_stepper(ui, 2u, safe_text(model->aim_smoothing,
            NK_UI_STR(CONTROLLER_DEFAULT_AIM_SMOOTHING_LABEL)),
                               PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN,
                               PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP,
                               PLAYER_UI_CONTROLLER_AIM_SMOOTHING_DOWN,
                               PLAYER_UI_CONTROLLER_AIM_SMOOTHING_UP, cell, rows, result);
        controller_aim_switch(ui, 3u, NK_UI_STR(CONTROLLER_INVERT_LEFT_AND_RIGHT), model->aim_invert_x,
                              PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X,
                              PLAYER_UI_CONTROLLER_AIM_INVERT_X, cell, rows, result);
        controller_aim_switch(ui, 4u, NK_UI_STR(CONTROLLER_INVERT_UP_AND_DOWN), model->aim_invert_y,
                              PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y,
                              PLAYER_UI_CONTROLLER_AIM_INVERT_Y, cell, rows, result);
        nk_ui_end_container(ui);
    }
    row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_AIM_DONE, NK_UI_STR(CONTROLLER_DONE),
                         NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_ROW)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_AIM_DONE, 0u);
        }
        /* What the mouse does, the stick or the second stick's buttons, and which buttons: here
           because a sixth row would not fit a small window at the largest text. */
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_AIM_TARGET,
                         model->aim_buttons ? NK_UI_STR(CONTROLLER_AIM_PRESSES_BUTTONS)
                                            : NK_UI_STR(CONTROLLER_AIM_MOVES_STICK),
                         NK_UI_BUTTON_ROW)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_AIM_TARGET, 0u);
        }
        nk_ui_focus_changes(ui, PLAYER_UI_ID_CONTROLLER_AIM_TARGET);
        if (model->aim_buttons &&
            nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_AIM_BUTTONS,
                         NK_UI_STR(CONTROLLER_AIM_CHOOSE_BUTTONS),
                         NK_UI_BUTTON_ROW | (model->second_unavailable ? NK_UI_BUTTON_DISABLED : 0))) {
            *result = controller_op(PLAYER_UI_CONTROLLER_SECOND_OPEN, 0u);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* The second stick's buttons (#1791), in place of the cards or the mouse aiming settings while
   they are open: one PSP button for each direction, and the two points of the stick's travel.
   Every change is saved as it is made; Done returns to where the page was opened from. */
static void controller_second_stick(NkUi *ui, const PlayerUiControllerModel *model, float width,
                                    PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    char eyebrow[160];
    float card = width - 2.0f * NK_UI_GUTTER_NARROW;
    float inner;
    NkUiLayout row;
    if (card > 720.0f) card = 720.0f;
    inner = card - 56.0f;
    if (!nk_ui_dialog_begin_scroll(ui, FLOW_ID_CARD, card,
                                   nk_ui_bar_status(ui)->compact ? scr_flow_room(model->logical_height) : 0)) return;
    (void)snprintf(eyebrow, sizeof(eyebrow), NK_UI_STR(CONTROLLER_SECOND_STICK_SCOPE_FORMAT),
                   safe_text(model->scope, NK_UI_STR(CONTROLLER_GLOBAL_MAPPING)));
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, eyebrow,
                     model->scope_title ? theme->ready : theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(CONTROLLER_SECOND_STICK_TITLE), NK_UI_TYPE_TITLE,
                    theme->paper);
    {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
        nk_ui_text(ui, FLOW_ID_LEAD,
                   nk_ui_text_clamp(ui,
                                    model->second_stick_for_mouse
                                        ? NK_UI_STR(CONTROLLER_SECOND_STICK_LEAD_MOUSE)
                                        : model->second_stick_left
                                              ? NK_UI_STR(CONTROLLER_SECOND_STICK_LEAD_LEFT)
                                              : NK_UI_STR(CONTROLLER_SECOND_STICK_LEAD_RIGHT),
                                    &text, inner, 3),
                   &text);
    }
    if (scr_wizard_box_begin(ui, 0u)) {
        float rows = inner - 32.0f;
        float cell = controller_aim_cell_width(ui);
        for (uint32_t dir = 0u; dir < PLAYER_UI_CONTROLLER_STICK_KEYS; ++dir) {
            controller_second_button(ui, dir, safe_text(model->second_buttons[dir], ""), cell, rows,
                                     result);
        }
        /* The two points share a row: a sixth would not fit a small window at the largest text. */
        row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, PAD_ID_SECOND_POINTS, &row, NULL)) {
            /* "Presses at 50%" is the longer text: at 150 % it needs 12 more than "Dead zone 30%". */
            float left = (rows - NK_UI_SPACE_3 - 12.0f) / 2.0f;
            float right = left + 12.0f;
            NkUiLayout side = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(left), sizing_fit(), 0.0f);
            if (nk_ui_begin_container(ui, PAD_ID_SECOND_POINTS + 1u, &side, NULL)) {
                controller_aim_stepper(ui, 4u, safe_text(model->second_deadzone, ""),
                                       PLAYER_UI_ID_CONTROLLER_SECOND_DEADZONE_DOWN,
                                       PLAYER_UI_ID_CONTROLLER_SECOND_DEADZONE_UP,
                                       PLAYER_UI_CONTROLLER_SECOND_DEADZONE_DOWN,
                                       PLAYER_UI_CONTROLLER_SECOND_DEADZONE_UP, cell, left, result);
                nk_ui_end_container(ui);
            }
            side.width = sizing_fixed(right);
            if (nk_ui_begin_container(ui, PAD_ID_SECOND_POINTS + 2u, &side, NULL)) {
                controller_aim_stepper(ui, 5u, safe_text(model->second_press, ""),
                                       PLAYER_UI_ID_CONTROLLER_SECOND_PRESS_DOWN,
                                       PLAYER_UI_ID_CONTROLLER_SECOND_PRESS_UP,
                                       PLAYER_UI_CONTROLLER_SECOND_PRESS_DOWN,
                                       PLAYER_UI_CONTROLLER_SECOND_PRESS_UP, cell, right, result);
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SECOND_DONE, NK_UI_STR(CONTROLLER_DONE),
                         NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_ROW)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_SECOND_DONE, 0u);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* Setting up a controller SDL has no layout for (#2576), one input a step: what to press, why the
   last press was not taken, and Skip and Cancel. The controller being set up can't move to them,
   so a line says what skips and cancels. */
static void controller_setup(NkUi *ui, const PlayerUiControllerModel *model, float width,
                             PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
    float card = width - 2.0f * NK_UI_GUTTER_NARROW;
    float inner;
    NkUiLayout row;
    if (card > 720.0f) card = 720.0f;
    inner = card - 56.0f;
    if (!nk_ui_dialog_begin_scroll(ui, FLOW_ID_CARD, card,
                                   nk_ui_bar_status(ui)->compact ? scr_flow_room(model->logical_height) : 0)) return;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, safe_text(model->setup_step, ""), theme->accent_dark);
    {
        NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text(ui, FLOW_ID_TITLE,
                   nk_ui_text_clamp(ui, safe_text(model->setup_title, ""), &title, inner, 2), &title);
    }
    nk_ui_text(ui, FLOW_ID_LEAD,
               nk_ui_text_clamp(ui, safe_text(model->setup_lead, ""), &text, inner, 3), &text);
    nk_ui_progress_bar(ui, FLOW_ID_BAR, inner, model->setup_fraction, 0.0);
    {
        /* The note's line is kept while there is none, so the card does not jump at each press. */
        NkUiTextStyle note = nk_ui_type(NK_UI_TYPE_BODY_S, model->setup_note_error ? theme->error
                                                                                   : theme->ready);
        NkUiLayout line = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                      sizing_fixed(nk_ui_line_height(ui, &note)), 0.0f);
        if (nk_ui_begin_container(ui, PAD_ID_SETUP_NOTE, &line, NULL)) {
            if (model->setup_note != NULL) {
                nk_ui_text(ui, PAD_ID_TEXT + 0x60u,
                           nk_ui_text_clamp(ui, model->setup_note, &note, inner, 1), &note);
            }
            nk_ui_end_container(ui);
        }
    }
    text = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
    nk_ui_text(ui, PAD_ID_TEXT + 0x61u,
               nk_ui_text_clamp(ui, safe_text(model->setup_how_to_stop, ""), &text, inner, 2), &text);
    row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SETUP_CANCEL, NK_UI_STR(CONTROLLER_CANCEL), 0u)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_SETUP_CANCEL, 0u);
        }
        if (model->setup_can_skip &&
            nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_SETUP_SKIP, NK_UI_STR(CONTROLLER_SETUP_SKIP), 0u)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_SETUP_SKIP, 0u);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* A calibration step: what to do, its numbers, and its buttons. */
static void controller_calibration(NkUi *ui, const PlayerUiControllerModel *model, float width,
                                   PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *step;
    const char *title;
    const char *lead;
    const char *primary = NULL;
    PlayerUiControllerOp primary_op = PLAYER_UI_CONTROLLER_NONE;
    float card = width - 2.0f * NK_UI_GUTTER_NARROW;
    float inner;
    NkUiLayout row;
    if (card > 720.0f) card = 720.0f;
    inner = card - 56.0f;
    switch (model->page) {
        case PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_REST:
            step = NK_UI_STR(CONTROLLER_CALIBRATION_REST_STEP);
            title = NK_UI_STR(CONTROLLER_CALIBRATION_REST_TITLE);
            lead = NK_UI_STR(CONTROLLER_CALIBRATION_REST_LEAD);
            break;
        case PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_EXTREMES:
            step = NK_UI_STR(CONTROLLER_CALIBRATION_RANGE_STEP);
            title = NK_UI_STR(CONTROLLER_CALIBRATION_RANGE_TITLE);
            lead = NK_UI_STR(CONTROLLER_CALIBRATION_RANGE_LEAD);
            primary = NK_UI_STR(CONTROLLER_FINISH);
            primary_op = PLAYER_UI_CONTROLLER_CALIBRATION_FINISH;
            break;
        case PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_RESULT:
        default:
            step = NK_UI_STR(CONTROLLER_CALIBRATION_CONFIRM_STEP);
            title = NK_UI_STR(CONTROLLER_CALIBRATION_CONFIRM_TITLE);
            lead = NK_UI_STR(CONTROLLER_CALIBRATION_CONFIRM_LEAD);
            primary = NK_UI_STR(CONTROLLER_ACCEPT);
            primary_op = PLAYER_UI_CONTROLLER_CALIBRATION_ACCEPT;
            break;
    }
    if (!nk_ui_dialog_begin_scroll(ui, FLOW_ID_CARD, card,
                                   nk_ui_bar_status(ui)->compact ? scr_flow_room(model->logical_height) : 0)) return;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, step, theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, title, NK_UI_TYPE_TITLE, theme->paper);
    {
        NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
        nk_ui_text(ui, FLOW_ID_LEAD, nk_ui_text_clamp(ui, lead, &text, inner, 3), &text);
    }
    if (model->page == PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_REST) {
        nk_ui_progress_bar(ui, FLOW_ID_BAR, inner, model->calibration_fraction, 0.0);
    }
    if (scr_wizard_box_begin(ui, 0u)) {
        controller_live(ui, model, inner - 32.0f, false);
        nk_ui_end_container(ui);
    }
    row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (primary != NULL &&
            nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY, primary,
                         NK_UI_BUTTON_PRIMARY)) {
            *result = controller_op(primary_op, 0u);
        }
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL, NK_UI_STR(CONTROLLER_CANCEL),
                         primary == NULL ? NK_UI_BUTTON_PRIMARY : 0u)) {
            *result = controller_op(PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL, 0u);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

static const char *const touch_names[] = {
    NK_UI_STR(OVERLAY_PSP_L), NK_UI_STR(OVERLAY_PSP_R), NK_UI_STR(OVERLAY_PSP_SELECT),
    NK_UI_STR(OVERLAY_PSP_START), NK_UI_STR(OVERLAY_PSP_TRIANGLE), NK_UI_STR(OVERLAY_PSP_CROSS),
    NK_UI_STR(OVERLAY_PSP_SQUARE), NK_UI_STR(OVERLAY_PSP_CIRCLE), NK_UI_STR(OVERLAY_PSP_DPAD),
    NK_UI_STR(OVERLAY_PSP_ANALOG_STICK), NK_UI_STR(BUILD_QUEUE_PAUSE)
};

static void touch_preview_zone(NkUi *ui, int i, const NkTouchZone *z, bool selected) {
    const NkUiId id = PAD_ID_ZONE + (unsigned)i;
    NkUiLayout layer = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), 0);
    layer.padding_left = z->x;
    layer.padding_top = z->y;
    if (!nk_ui_begin_overlay(ui, id, &layer, NULL, selected ? 14 : 13)) return;
    NkUiLayout box;
    NkUiStyle style;
    const unsigned flags = selected ? NK_UI_BUTTON_PRIMARY : 0;
    nk_ui_button_configuration(ui, flags, &box, &style);
    box.padding_left = box.padding_right = 0;
    box.width = sizing_fixed(z->w);
    box.height = sizing_fixed(z->h);
    if (!selected) style.fill_rgba = nk_ui_theme(ui)->surface_high;
    if (z->round) style.corner_radius = NK_UI_RADIUS_PILL;
    if (nk_ui_begin_container(ui, nk_ui_child_id(id, 1u), &box, &style)) {
        if (i >= NK_TOUCH_ZONE_TRIANGLE && i <= NK_TOUCH_ZONE_DPAD) {
            static const NkUiPromptAction glyph[] = {
                NK_UI_PROMPT_ACT_DETAILS, NK_UI_PROMPT_ACT_CONFIRM, NK_UI_PROMPT_ACT_OPTIONS,
                NK_UI_PROMPT_ACT_BACK, NK_UI_PROMPT_ACT_MOVE
            };
            nk_ui_prompt_glyph_in(ui, nk_ui_child_id(id, 2u), NK_UI_PROMPT_SHAPES,
                                  glyph[i - NK_TOUCH_ZONE_TRIANGLE], NULL, z->h * 0.75f);
        } else {
            NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_CAPTION, nk_ui_button_text_rgba(ui, flags));
            const char *name = touch_names[i];
            if (nk_ui_line_height(ui, &text) <= z->h)
                nk_ui_text(ui, nk_ui_child_id(id, 2u),
                           nk_ui_text_clamp(ui, name, &text, z->w - NK_UI_SPACE_2, 1), &text);
        }
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

static NkTouchButton touch_position(const NkTouchArea *area, const NkTouchZone *z, int size) {
    return (NkTouchButton){(int)(1000 * z->cx / area->w + 0.5f),
                           (int)(1000 * z->cy / area->h + 0.5f), size ? size : 100};
}

/* A drag previews the whole change, then writes once on release. The six step buttons
   move and resize the same selection with the keyboard or controller. */
static PlayerUiAction controller_layout(NkUi *ui, const PlayerUiControllerModel *model,
                                         float width, float height) {
    PlayerUiTouchEditor *e = model->editor;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkTouchLayout *saved = &model->touch[e->upright];
    NkTouchLayout preview = *saved;
    const float wide = fmaxf(width, height), short_side = fminf(width, height);
    const float w = e->upright ? short_side : wide;
    const float h = e->upright ? fminf(w * 0.75f, wide - w / NK_TOUCH_DEFAULT_ASPECT) : short_side;
    const float fit = fminf((width - NK_UI_SPACE_7) / w,
                            (height - NK_UI_PROMPT_BAR_HEIGHT - 4 * NK_UI_SPACE_8) / h);
    NkTouchArea area = {0, 0, w * fit, h * fit, model->per_mm * fit};
    NkTouchZone zones[NK_TOUCH_ZONE_COUNT];
    nk_touch_layout_zones(&area, saved, zones);
    float x, y;
    /* A drag is saved on the frame of its lift, when a finger points nowhere any more. A press
       that follows in the same frame starts its drag in the next. */
    const bool lifted = nk_ui_pointer_lift(ui, &x, &y);
    const bool held = nk_ui_pointer_held(ui) && !lifted;
    NkUiRect rect;
    if (nk_ui_element_rect(ui, PAD_ID_PREVIEW, &rect) && (lifted || nk_ui_pointer_at(ui, &x, &y))) {
        x -= rect.x;
        y -= rect.y;
        if (held && !e->held) {
            for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i) {
                const NkTouchZone *z = &zones[i];
                if (x < z->x || x > z->x + z->w || y < z->y || y > z->y + z->h) continue;
                if (z->round && hypotf(x - z->cx, y - z->cy) > z->r) continue;
                e->selected = i;
                e->dragging = true;
                e->start_x = x;
                e->start_y = y;
                e->start = touch_position(&area, z, saved->button[i].size);
                break;
            }
        }
    } else {
        e->dragging = false;
    }
    e->held = held;
    NkTouchButton b = touch_position(&area, &zones[e->selected], saved->button[e->selected].size);
    bool changed = false;
    if (e->dragging) {
        b = e->start;
        if (e->resize) {
            b.size += (int)(200 * (e->start_y - y) / area.h);
        } else {
            b.x += (int)(1000 * (x - e->start_x) / area.w);
            b.y += (int)(1000 * (y - e->start_y) / area.h);
        }
        changed = b.x != e->start.x || b.y != e->start.y || b.size != e->start.size;
        e->dragging = held;
    }
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
    row.align_x = row.align_y = NK_UI_ALIGN_CENTER;
    row.padding_top = row.padding_bottom = NK_UI_SPACE_2;
    const unsigned flags = NK_UI_BUTTON_ROW | NK_UI_BUTTON_SMALL;
    if (nk_ui_begin_container(ui, PAD_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_NEXT, NK_UI_STR(CONTROLLER_LAYOUT_NEXT), flags))
            e->selected = (e->selected + 1) % NK_TOUCH_ZONE_PAUSE;
        static const char *const steps[] = {
            NK_UI_STR(CONTROLLER_LEFT), NK_UI_STR(CONTROLLER_RIGHT), NK_UI_STR(CONTROLLER_UP),
            NK_UI_STR(CONTROLLER_DOWN), NK_UI_STR(CONTROLLER_DECREASE), NK_UI_STR(CONTROLLER_INCREASE)
        };
        for (unsigned i = 0; i < 6; ++i) {
            if (!nk_ui_button(ui, PAD_ID_STEP + i, steps[i], flags)) continue;
            int sign = i % 2 ? 1 : -1;
            if (i < 2) b.x += sign * 10;
            else if (i < 4) b.y += sign * 10;
            else b.size += sign * 5;
            changed = true;
        }
        nk_ui_end_container(ui);
    }
    if (changed) {
        if (b.size < NK_TOUCH_MIN_SIZE) b.size = NK_TOUCH_MIN_SIZE;
        if (b.size > NK_TOUCH_MAX_SIZE) b.size = NK_TOUCH_MAX_SIZE;
        preview.button[e->selected] = b;
        nk_touch_layout_zones(&area, &preview, zones);
        if (!e->dragging) {
            saved->button[e->selected] = touch_position(&area, &zones[e->selected], b.size);
            result = controller_op(PLAYER_UI_CONTROLLER_LAYOUT_CHANGED, 0u);
        }
    }
    char value[128];
    int size = preview.button[e->selected].size;
    snprintf(value, sizeof(value), NK_UI_STR(CONTROLLER_LAYOUT_VALUE), touch_names[e->selected],
             size ? size : 100);
    nk_ui_text_role(ui, PAD_ID_TEXT, value, NK_UI_TYPE_BODY, nk_ui_theme(ui)->paper);
    NkUiLayout pad = layout_make(NK_UI_LAYOUT_ROW, sizing_fixed(area.w), sizing_fixed(area.h), 0);
    NkUiStyle background = {0};
    background.fill_rgba = nk_ui_theme(ui)->surface_raised;
    if (nk_ui_begin_container(ui, PAD_ID_PREVIEW, &pad, &background)) {
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; ++i)
            touch_preview_zone(ui, i, &zones[i], i == e->selected);
        nk_ui_end_container(ui);
    }
    if (nk_ui_begin_container(ui, PAD_ID_DEVICE, &row, NULL)) {
        if (nk_ui_button(ui, PAD_ID_ORIENTATION, e->upright ? NK_UI_STR(CONTROLLER_LAYOUT_UPRIGHT)
                                                           : NK_UI_STR(CONTROLLER_LAYOUT_SIDEWAYS), flags))
            e->upright = !e->upright;
        if (nk_ui_button(ui, PAD_ID_RESIZE, e->resize ? NK_UI_STR(CONTROLLER_LAYOUT_SIZE)
                                                     : NK_UI_STR(CONTROLLER_LAYOUT_MOVE), flags))
            e->resize = !e->resize;
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_RESET, NK_UI_STR(CONTROLLER_LAYOUT_RESET), flags)) {
            memset(saved, 0, sizeof(*saved));
            result = controller_op(PLAYER_UI_CONTROLLER_LAYOUT_CHANGED, 0u);
        }
        if (nk_ui_button(ui, PLAYER_UI_ID_CONTROLLER_BACK, NK_UI_STR(CONTROLLER_DONE), flags))
            result = controller_op(PLAYER_UI_CONTROLLER_LAYOUT_DONE, 0u);
        nk_ui_end_container(ui);
    }
    return result;
}

PlayerUiAction player_ui_screen_controller(NkUi *ui, const PlayerUiControllerModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(CONTROLLER_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_BACK_TO_SETTINGS)}
    };
    /* A pad's buttons are tried on this page, so its Back is held. */
    static const NkUiPromptItem prompts_pad[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(CONTROLLER_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_HOLD_TO_GO_BACK)}
    };
    /* While a control waits: a pad's button is taken as its new one, B among them; the
       keyboard's Esc, or a pad's press where a key is waited for, ends the wait. */
    static const NkUiPromptItem prompts_waiting_pad[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_CHANGE)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_CHANGE)}
    };
    static const NkUiPromptItem prompts_waiting[] = {
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_CANCEL)}
    };
    static const NkUiPromptItem prompts_calibrating[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_SELECT)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_CANCEL)}
    };
    static const NkUiPromptItem prompts_aim[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(CONTROLLER_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_BACK_TO_THE_KEYS)}
    };
    static const NkUiPromptItem prompts_second[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(CONTROLLER_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(CONTROLLER_CHANGE)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(CONTROLLER_BACK_TO_CONTROLS)}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    bool aiming;
    bool second;
    bool calibrating;
    bool pad;
    const NkUiPromptItem *shown = prompts;
    size_t shown_count = 3u;
    bool tall = false;
    ControllerColumns columns;
    NkUiLayout layout;
    float width;
    float height;
    if (ui == NULL || model == NULL) return result;
    width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    memset(&columns, 0, sizeof(columns));
    aiming = model->page == PLAYER_UI_CONTROLLER_PAGE_AIM;
    second = model->page == PLAYER_UI_CONTROLLER_PAGE_SECOND_STICK;
    calibrating = model->page != PLAYER_UI_CONTROLLER_PAGE_MAPPING && !aiming && !second;
    (void)nk_ui_waves_element(ui, PAD_ID_WAVES, (NkUiRect){0.0f, 0.0f, width, height}, 0u);
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0.0f);
    if (model->editor) {
        layout.align_x = NK_UI_ALIGN_CENTER;
        if (!nk_ui_begin_container(ui, PAD_ID_ROOT, &layout, NULL)) return result;
        result = controller_layout(ui, model, width, height);
        nk_ui_spacer(ui, PAD_ID_SPACER, sizing_fixed(1), sizing_grow());
        nk_ui_prompt_bar(ui, PAD_ID_PROMPTS, model->status_error ? model->status : model->scope,
                         prompts_second, 3u);
        nk_ui_end_container(ui);
        return result;
    }
    if (!nk_ui_begin_container(ui, PAD_ID_ROOT, &layout, NULL)) return result;
    {
        PlayerUiActionKind tab = player_ui_top_bar(ui, PAD_ID_TOP, PLAYER_UI_ROUTE_SETTINGS);
        if (tab != PLAYER_UI_ACTION_NONE) result = action(tab, 0u, PLAYER_UI_PRIMARY_NONE);
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    if (calibrating || aiming || second) {
        layout.align_y = NK_UI_ALIGN_CENTER;
        layout.padding_top = layout.padding_bottom = NK_UI_SPACE_4;
    } else {
        layout.scroll = nk_ui_bar_status(ui)->compact;
        columns = controller_columns(ui, model, width - 2.0f * (width < NK_UI_NARROW_WIDTH
                                                                    ? NK_UI_GUTTER_NARROW
                                                                    : NK_UI_GUTTER));
        tall = controller_tall(ui, model, &columns, height);
        /* A short window's margin, that of a page whose wrapped names need the height, and that
           of larger text at the design height, where the rows kept free for the live input
           would leave the buttons at the bottom no margin. */
        layout.padding_top = height < 680.0f || (!tall && columns.any_wraps) ||
                                     (nk_ui_text_scale(ui) > 1.0f &&
                                      height < PAD_DESIGN_HEIGHT + NK_UI_SPACE_4)
                                 ? NK_UI_SPACE_4 : NK_UI_SPACE_7;
    }
    if (nk_ui_begin_container(ui, PAD_ID_BODY, &layout, NULL)) {
        if (aiming) controller_aim(ui, model, width, &result);
        else if (second) controller_second_stick(ui, model, width, &result);
        else if (model->page == PLAYER_UI_CONTROLLER_PAGE_SETUP) controller_setup(ui, model, width, &result);
        else if (calibrating) controller_calibration(ui, model, width, &result);
        else controller_mapping(ui, model, &columns, tall, &result);
        nk_ui_end_container(ui);
    }
    pad = nk_ui_prompt_style(ui) != NK_UI_PROMPT_KEYCAPS && !nk_ui_touch_input(ui);
    if (aiming) {
        shown = prompts_aim;
    } else if (second) {
        shown = prompts_second;
    } else if (calibrating) {
        shown = prompts_calibrating;
        shown_count = 2u;
    } else if (model->capturing >= 0) {
        shown = pad && !model->keyboard ? prompts_waiting_pad : prompts_waiting;
        shown_count = pad && !model->keyboard ? 2u : 1u;
    } else if (pad) {
        shown = prompts_pad;
    }
    nk_ui_prompt_bar(ui, PAD_ID_PROMPTS, "", shown, shown_count);
    nk_ui_end_container(ui);
    return result;
}
