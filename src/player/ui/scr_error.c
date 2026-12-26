/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The error card: what failed, the details and the report. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <math.h>
#include <stdio.h>

/* The Details box holds the whole reason, broken inside any word wider than the box, and scrolls
   in its own box when the card has no room for all of it, as RetroAchievements' consent card does
   its text: Back to library, Try again and Copy details stay on screen below it, and Page Up and
   Page Down (the pad's triggers) scroll it a view less one line (#4662). A card with no Details
   scrolls itself that way, as its sentence can name several folders (#5807). A press before the
   box or card is first laid out is dropped: the card opens at its first line. Returns whether it
   scrolls, so the card can say how. */
static bool error_page_scroll(NkUi *ui, NkUiId scroller, NkUiTypeRole role) {
    const NkUiTextStyle text = nk_ui_type(role, 0u);
    const float line = nk_ui_line_height(ui, &text);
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

/* The most the Details text may take: what the card, at most the room between the bars
   (scr_flow_begin), leaves after its other lines and buttons, as the last layout measured them
   (the card's content, its padding included, less the text's own height). Before a first
   layout, half the card; never under three lines, so a window too small for that scrolls the
   card too. */
static float error_details_max(NkUi *ui, NkUiId text, float height) {
    const NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, 0u);
    const float least = 3.0f * nk_ui_line_height(ui, &data);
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

PlayerUiAction player_ui_screen_error(NkUi *ui, const PlayerUiErrorModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(ERROR_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(ERROR_BACK_TO_LIBRARY)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    float height = model != NULL && model->logical_height > 80.0f ? model->logical_height : 800.0f;
    bool has_details = model != NULL && model->details != NULL && model->details[0] != '\0';
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    /* A details box (a path list, a boundary, a build failure's reason) gets a wider card. */
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       height, has_details ? 880.0f : 700.0f);
    if (inner <= 0.0f) return result;
    if (!has_details) (void)error_page_scroll(ui, FLOW_ID_CARD, NK_UI_TYPE_BODY);
    scr_flow_eyebrow(ui, FLOW_MARK_CROSS, safe_text(model->badge, NK_UI_STR(ERROR_BADGE)), theme->error);
    nk_ui_text_role(ui, FLOW_ID_TITLE, safe_text(model->title, NK_UI_STR(ERROR_TITLE)),
                    NK_UI_TYPE_TITLE, theme->paper);
    if (model->failed_stage != NULL && model->failed_stage[0] != '\0') {
        char stage[96];
        (void)snprintf(stage, sizeof(stage), NK_UI_STR(ERROR_FAILED_STAGE_FORMAT), model->failed_stage);
        nk_ui_status_pill(ui, FLOW_ID_STAGES, FLOW_MARK_TRIANGLE, stage, theme->warning);
    }
    if (model->message != NULL && model->message[0] != '\0') {
        /* The sentence can end with a path, such as the lock file to delete: one wider than the
           card is broken across lines, as in Details below (#5404). */
        const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY, theme->muted);
        nk_ui_text(ui, FLOW_ID_MESSAGE, nk_ui_text_break(ui, model->message, &body, inner), &body);
    }
    if ((model->details != NULL && model->details[0] != '\0') ||
        (model->log_path != NULL && model->log_path[0] != '\0')) {
        NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        box.padding_top = box.padding_bottom = 12.0f;
        box.padding_left = box.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_DETAILS, &box, &style)) {
            NkUiTextStyle data = nk_ui_type(NK_UI_TYPE_DATA, theme->muted);
            data.wrap = true;
            if (model->details != NULL && model->details[0] != '\0') {
                const NkUiId scroller = FLOW_ID_DETAILS + 4u;
                const bool scrolls = error_page_scroll(ui, scroller, NK_UI_TYPE_DATA);
                NkUiLayout text_box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                                  NK_UI_DIALOG_GAP);
                text_box.height.max = error_details_max(ui, scroller, height);
                text_box.scroll = true;
                nk_ui_eyebrow(ui, FLOW_ID_DETAILS + 1u, NK_UI_STR(ERROR_DETAILS));
                if (nk_ui_begin_container(ui, scroller, &text_box, NULL)) {
                    if (scrolls) {
                        nk_ui_text_role(ui, FLOW_ID_DETAILS + 5u,
                                        NK_UI_STR(ERROR_DETAILS_SCROLL_HINT), NK_UI_TYPE_CAPTION,
                                        theme->muted);
                    }
                    nk_ui_text(ui, FLOW_ID_DETAILS + 2u,
                               nk_ui_text_break(ui, model->details, &data, inner - 28.0f), &data);
                    nk_ui_end_container(ui);
                }
            }
            if (model->log_path != NULL && model->log_path[0] != '\0') {
                char log[600];
                (void)snprintf(log, sizeof(log), NK_UI_STR(ERROR_LOG_FILE_FORMAT), model->log_path);
                nk_ui_text(ui, FLOW_ID_DETAILS + 3u,
                           nk_ui_text_clamp(ui, log, &data, inner - 28.0f, 2), &data);
            }
            nk_ui_end_container(ui);
        }
    }
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_ERROR_RECOVER,
                             safe_text(model->recovery_label, NK_UI_STR(ERROR_BACK_TO_LIBRARY)),
                             NK_UI_BUTTON_PRIMARY)) {
                result = action(PLAYER_UI_ACTION_ERROR_RECOVER, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (model->retry_label != NULL && model->retry_label[0] != '\0' &&
                nk_ui_button(ui, PLAYER_UI_ID_ERROR_RETRY, model->retry_label, 0u)) {
                result = action(PLAYER_UI_ACTION_ERROR_RETRY, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (model->copy_available &&
                nk_ui_button(ui, PLAYER_UI_ID_ERROR_COPY,
                             model->copied ? NK_UI_STR(ERROR_DETAILS_COPIED)
                                           : NK_UI_STR(ERROR_COPY_DETAILS), 0u)) {
                result = action(PLAYER_UI_ACTION_ERROR_COPY, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_end_container(ui);
        }
    }
    /* Report this game: links the user's browser opens, on a row of their
       own. A known cause leads with its issue and Report steps back. */
    if (model->report_available) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        row.align_y = NK_UI_ALIGN_CENTER;
        if (model->known_issue != 0u) {
            char known[64];
            (void)snprintf(known, sizeof(known), NK_UI_STR(ERROR_KNOWN_ISSUE_FORMAT),
                           model->known_issue);
            nk_ui_text_role(ui, FLOW_ID_REPORT_TEXT, nk_ui_frame_text(ui, known),
                            NK_UI_TYPE_BODY_S, theme->paper);
        }
        if (nk_ui_begin_container(ui, FLOW_ID_REPORT_ROW, &row, NULL)) {
            if (model->known_issue != 0u) {
                char issue[40];
                (void)snprintf(issue, sizeof(issue), NK_UI_STR(ERROR_VIEW_ISSUE_FORMAT), model->known_issue);
                if (nk_ui_button(ui, PLAYER_UI_ID_ERROR_ISSUE, nk_ui_frame_text(ui, issue), 0u)) {
                    result = action(PLAYER_UI_ACTION_ERROR_KNOWN_ISSUE, 0u,
                                    PLAYER_UI_PRIMARY_NONE);
                }
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_ERROR_REPORT, NK_UI_STR(ERROR_REPORT_GAME),
                             model->known_issue != 0u ? NK_UI_BUTTON_SMALL : 0u)) {
                result = action(PLAYER_UI_ACTION_ERROR_REPORT, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_ERROR_REPORTS, NK_UI_STR(ERROR_EXISTING_REPORTS),
                             NK_UI_BUTTON_SMALL)) {
                result = action(PLAYER_UI_ACTION_ERROR_SEE_REPORTS, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_end_container(ui);
        }
    }
    {
        const char *hint = model->report_available ? NK_UI_STR(ERROR_REPORT_AND_COPY_HINT)
                           : model->copy_available ? NK_UI_STR(ERROR_COPY_HINT)
                                                   : "";
        /* A hint the prompt bar would cut short (a larger text size) wraps on the card under
           the buttons instead, so its whole sentence shows (#5002). */
        if (!nk_ui_prompt_bar_hint_fits(ui, hint, prompts, 2u)) {
            NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->muted);
            caption.wrap = true;
            nk_ui_text(ui, FLOW_ID_DETAILS + 6u, hint, &caption);
            hint = "";
        }
        scr_flow_end(ui, hint, prompts, 2u);
    }
    return result;
}
