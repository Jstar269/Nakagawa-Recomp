/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The overlay's dialogs, in the error-dialog form (docs/PLAYER_UI_DESIGN.md, Error
   dialogs): a status eyebrow, a title that says what happened, what to do, and the
   buttons with the recommended action first. Quit asks before ending the run and
   refuses while the game is saving; a lost controller pauses the game and says so. In a room
   the game goes on (model->running, #5853), and the words say that it runs. */

#include "nk_overlay.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"

#include <stdio.h>
#include <string.h>

#define DIALOG_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, (offset))
#define DIALOG_ID_EYEBROW DIALOG_ID(0x004001u)
#define DIALOG_ID_TITLE DIALOG_ID(0x004002u)
#define DIALOG_ID_BODY DIALOG_ID(0x004003u)
#define DIALOG_ID_ACTIONS DIALOG_ID(0x004004u)

#define DIALOG_MARK_TRIANGLE "\xE2\x96\xB2"
#define DIALOG_MARK_DOT "\xE2\x97\x8F"

static const NkUiPromptItem k_dialog_prompts[] = {
    {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(OVERLAY_PROMPT_MOVE)},
    {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(OVERLAY_PROMPT_SELECT)},
    {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(OVERLAY_PROMPT_BACK)}
};

static void dialog_text(NkUi *ui, const char *title, const char *body, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle title_style = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
    NkUiTextStyle body_style = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
    title_style.wrap = true;
    body_style.wrap = true;
    nk_ui_text(ui, DIALOG_ID_TITLE, nk_ui_text_clamp(ui, title, &title_style, inner, 2),
               &title_style);
    nk_ui_text(ui, DIALOG_ID_BODY, body, &body_style);
}

/* The buttons, in the card's foot: in view under words that scroll. */
static bool actions_begin(NkUi *ui, const NkOverlayModel *model) {
    NkUiLayout row = nk_overlay_layout(NK_UI_LAYOUT_ROW, nk_overlay_fit(), nk_overlay_fit(),
                                       NK_UI_SPACE_3);
    if (!nk_overlay_page_foot(ui, model)) return false;
    row.padding_top = NK_UI_SPACE_1;
    if (nk_ui_begin_container(ui, DIALOG_ID_ACTIONS, &row, NULL)) return true;
    nk_ui_end_container(ui);
    return false;
}

static void actions_end(NkUi *ui) {
    nk_ui_end_container(ui); /* the row */
    nk_ui_end_container(ui); /* the foot */
}

NkOverlayAction nk_overlay_page_quit(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    float inner = nk_overlay_page_begin_footed(ui, model, 560.0f);
    bool go_back = false;
    if (inner <= 0.0f) return result;
    if (model->saving) {
        /* Ending the run now would cut the save off part-way. */
        nk_overlay_eyebrow(ui, DIALOG_ID_EYEBROW, DIALOG_MARK_TRIANGLE, NK_UI_STR(OVERLAY_QUIT_SAVING_EYEBROW),
                           theme->warning);
        dialog_text(ui, NK_UI_STR(OVERLAY_QUIT_SAVING_TITLE), NK_OVERLAY_STR(model, OVERLAY_QUIT_SAVING_BODY),
                    inner);
        if (actions_begin(ui, model)) {
            if (nk_ui_button(ui, NK_OVERLAY_ID_RESUME, NK_OVERLAY_STR(model, OVERLAY_BUTTON_RESUME),
                             NK_UI_BUTTON_PRIMARY)) {
                result = nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0);
            }
            if (nk_ui_button(ui, NK_OVERLAY_ID_QUIT_STAY, NK_UI_STR(OVERLAY_BUTTON_BACK), 0u)) go_back = true;
            actions_end(ui);
        }
    } else {
        char title[192];
        /* Below the PSP's height, keep the question and save warning above the buttons. */
        const bool compact = model->logical_height > 0.0f && model->logical_height < 272.0f;
        const NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_TITLE, theme->paper);
        if (model->title_name != NULL && model->title_name[0] != '\0') {
            (void)snprintf(title, sizeof(title), NK_UI_STR(OVERLAY_QUIT_TITLE_NAMED), model->title_name);
        } else title[0] = '\0';
        if (!compact)
            nk_overlay_eyebrow(ui, DIALOG_ID_EYEBROW, DIALOG_MARK_TRIANGLE, NK_UI_STR(OVERLAY_QUIT_EYEBROW),
                               theme->warning);
        const bool named = title[0] && (!compact || nk_ui_text_width(ui, title, &style) <= inner);
        dialog_text(ui, named ? title : NK_UI_STR(OVERLAY_QUIT_TITLE), NK_UI_STR(OVERLAY_QUIT_BODY), inner);
        if (actions_begin(ui, model)) {
            if (nk_ui_button(ui, NK_OVERLAY_ID_QUIT_STAY, NK_UI_STR(OVERLAY_QUIT_STAY), NK_UI_BUTTON_PRIMARY)) {
                result = nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0);
            }
            if (nk_ui_button(ui, NK_OVERLAY_ID_QUIT_CONFIRM, NK_UI_STR(OVERLAY_QUIT_CONFIRM),
                             NK_UI_BUTTON_DANGER | NK_UI_BUTTON_NOT_DEFAULT)) {
                result = nk_overlay_action(NK_OVERLAY_ACT_QUIT, 0);
            }
            actions_end(ui);
        }
    }
    if (go_back || (result.kind == NK_OVERLAY_ACT_NONE &&
                    nk_ui_take_event(ui, NK_UI_EV_BACK, NULL))) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_QUIT);
    }
    nk_overlay_page_end(ui, "", k_dialog_prompts,
                        sizeof(k_dialog_prompts) / sizeof(k_dialog_prompts[0]));
    return result;
}

NkOverlayAction nk_overlay_page_pad_lost(NkUi *ui, NkOverlayState *state,
                                         const NkOverlayModel *model) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkOverlayAction result = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    float inner = nk_overlay_page_begin_footed(ui, model, 560.0f);
    if (inner <= 0.0f) return result;
    if (model->pad_connected) {
        nk_overlay_eyebrow(ui, DIALOG_ID_EYEBROW, DIALOG_MARK_DOT,
                           NK_OVERLAY_STR(model, OVERLAY_PAD_CONNECTED_EYEBROW), theme->ready);
        dialog_text(ui, NK_UI_STR(OVERLAY_PAD_CONNECTED_TITLE), NK_OVERLAY_STR(model, OVERLAY_PAD_CONNECTED_BODY),
                    inner);
    } else {
        nk_overlay_eyebrow(ui, DIALOG_ID_EYEBROW, DIALOG_MARK_TRIANGLE,
                           NK_OVERLAY_STR(model, OVERLAY_PAD_LOST_EYEBROW), theme->warning);
        dialog_text(ui, NK_UI_STR(OVERLAY_PAD_LOST_TITLE), NK_OVERLAY_STR(model, OVERLAY_PAD_LOST_BODY), inner);
    }
    if (actions_begin(ui, model)) {
        if (nk_ui_button(ui, NK_OVERLAY_ID_PAD_RESUME, NK_OVERLAY_STR(model, OVERLAY_BUTTON_RESUME),
                         NK_UI_BUTTON_PRIMARY)) {
            result = nk_overlay_action(NK_OVERLAY_ACT_RESUME, 0);
        }
        if (nk_ui_button(ui, NK_OVERLAY_ID_PAD_MENU, NK_OVERLAY_STR(model, OVERLAY_PAD_LOST_MENU), 0u)) {
            nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
        }
        actions_end(ui);
    }
    /* Back goes to the menu, never into the game: a paused game stays paused. */
    if (result.kind == NK_OVERLAY_ACT_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        nk_overlay_go(state, NK_OVERLAY_SCREEN_MENU, 0u);
    }
    nk_overlay_page_end(ui, "", k_dialog_prompts,
                        sizeof(k_dialog_prompts) / sizeof(k_dialog_prompts[0]));
    return result;
}
