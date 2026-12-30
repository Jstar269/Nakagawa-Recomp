/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The build tool download: consent (or, for installed tools found incomplete, the offer to
   download them again), then progress. The progress card also serves a ZIP that unpacks its own
   tools (#4266). */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <stdio.h>
#include <string.h>

PlayerUiAction player_ui_screen_prereq(NkUi *ui, const PlayerUiPrereqModel *model) {
    static const NkUiPromptItem prompts_consent[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(PREREQ_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(PREREQ_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(PREREQ_CANCEL)}
    };
    static const NkUiPromptItem prompts_progress[] = {
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(PREREQ_SELECT)}, {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(PREREQ_CANCEL)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char text[320];
    char a[32];
    char b[32];
    if (ui == NULL || model == NULL) return result;
    if (model->in_progress && model->asking_cancel)
        return scr_cancel_job(ui, model->logical_width, model->logical_height, true);
    theme = nk_ui_theme(ui);
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 820.0f);
    if (inner <= 0.0f) return result;
    if (!model->in_progress) {
        size_t shown = model->item_count;
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, model->repair ? NK_UI_STR(PREREQ_REPAIR_EYEBROW)
                                                              : NK_UI_STR(PREREQ_CONSENT_EYEBROW),
                         theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE,
                        model->repair ? NK_UI_STR(PREREQ_REPAIR_HEADING)
                                      : NK_UI_STR(PREREQ_CONSENT_HEADING),
                        NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        model->repair ? NK_UI_STR(PREREQ_REPAIR_NOTE) : NK_UI_STR(PREREQ_CONSENT_NOTE),
                        NK_UI_TYPE_BODY_S, theme->muted);
        {
            NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0.0f);
            NkUiStyle style = scr_flow_box_style(theme, theme->surface);
            rows.padding_top = rows.padding_bottom = 8.0f;
            rows.padding_left = rows.padding_right = 14.0f;
            if (shown > 9u) shown = 9u;
            if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
                NkUiTextStyle line = nk_ui_type(NK_UI_TYPE_CAPTION, theme->paper);
                line.line_height = 20.0f;
                for (size_t i = 0u; i < shown; ++i) {
                    const PlayerUiPrereqItem *item = &model->items[i];
                    const char *license = item->license != NULL &&
                        strcmp(item->license, "NOASSERTION") == 0
                        ? NK_UI_STR(PREREQ_LICENCE_UNREVIEWED) : safe_text(item->license, "");
                    scr_flow_bytes(a, sizeof(a), item->bytes);
                    (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_COMPONENT_FORMAT),
                                   safe_text(item->name, "?"), safe_text(item->version, ""),
                                   safe_text(item->host, ""), a, license);
                    nk_ui_text(ui, (NkUiId)(FLOW_ID_ROWS + 1u + (NkUiId)i),
                               nk_ui_text_break(ui, text, &line, inner - 28.0f), &line);
                }
                if (model->item_count > shown) {
                    (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_MORE_COMPONENTS_FORMAT), model->item_count - shown);
                    nk_ui_text(ui, FLOW_ID_ROWS_MORE, text, &line);
                }
                nk_ui_end_container(ui);
            }
        }
        scr_flow_bytes(a, sizeof(a), model->total_bytes);
        (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_TOTAL_FORMAT), a, model->item_count);
        if (model->go_offline) {
            nk_ui_text_role(ui, FLOW_ID_STATUS, NK_UI_STR(SHARED_OFFLINE_REASON), NK_UI_TYPE_BODY_S,
                            theme->warning);
        }
        if (scr_flow_foot(ui)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                         NK_UI_SPACE_3);
            /* How much is downloaded stays by the button that agrees to it. */
            nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_BODY_S,
                            theme->warning);
            if (nk_ui_text_scale(ui) * 330 > inner) row.direction = NK_UI_LAYOUT_COLUMN;
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_ACCEPT, NK_UI_STR(PREREQ_DOWNLOAD),
                                 NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL |
                                     (model->go_offline ? NK_UI_BUTTON_DISABLED : 0u))) {
                    result = action(PLAYER_UI_ACTION_PREREQ_ACCEPT, 0u, PLAYER_UI_PRIMARY_NONE);
                }
                if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_CANCEL, NK_UI_STR(PREREQ_CANCEL), 0u)) {
                    result = action(PLAYER_UI_ACTION_PREREQ_CANCEL, 0u, PLAYER_UI_PRIMARY_NONE);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        scr_question_end(ui, prompts_consent, 3u);
        return result;
    }
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(PREREQ_INSTALLING_HEADING), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(PREREQ_INSTALLING_NOTE),
                    NK_UI_TYPE_TITLE, theme->paper);
    if (model->unpacking) {
        (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(PREREQ_UNPACKING));
    } else {
        (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_CURRENT_ITEM_FORMAT),
                       safe_text(model->current_item, NK_UI_STR(PREREQ_STARTING_DOWNLOAD)));
    }
    nk_ui_text_role(ui, FLOW_ID_LEAD, text, NK_UI_TYPE_BODY_S, theme->paper);
    nk_ui_progress_bar(ui, FLOW_ID_BAR, inner,
                       model->total_bytes > 0ull
                           ? (float)((double)model->total_received_bytes /
                                     (double)model->total_bytes) : -1.0f, 0.0);
    scr_flow_bytes(a, sizeof(a), model->total_received_bytes);
    scr_flow_bytes(b, sizeof(b), model->total_bytes);
    (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_PROGRESS_TOTAL_FORMAT), a, b);
    nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_DATA, theme->muted);
    if (!model->unpacking) {
        scr_flow_bytes(a, sizeof(a), model->item_received_bytes);
        scr_flow_bytes(b, sizeof(b), model->item_total_bytes);
        (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_PROGRESS_ITEM_FORMAT), a, b);
        nk_ui_text_role(ui, FLOW_ID_DETAILS, text, NK_UI_TYPE_DATA, theme->dim);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_CANCEL, NK_UI_STR(PREREQ_CANCEL), 0u)) {
                result = action(PLAYER_UI_ACTION_PREREQ_CANCEL, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    scr_flow_end(ui, model->report_only ? "" : NK_UI_STR(PREREQ_INSTALLING_FOOTER),
                 prompts_progress, 2u);
    return result;
}
