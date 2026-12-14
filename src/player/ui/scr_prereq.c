/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The one-time build tool download: consent, then progress. */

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
    theme = nk_ui_theme(ui);
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 820.0f);
    if (inner <= 0.0f) return result;
    if (!model->in_progress) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        char details_label[64];
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(PREREQ_EYEBROW), theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE,
                        NK_UI_STR(PREREQ_CONSENT_HEADING),
                        NK_UI_TYPE_TITLE, theme->paper);
        scr_flow_bytes(a, sizeof(a), model->total_bytes);
        (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_TOTAL_BYTES_FORMAT), a);
        nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_BODY_L, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        NK_UI_STR(PREREQ_CONSENT_NOTE),
                        NK_UI_TYPE_BODY_S, theme->muted);
        if (model->details_open) {
            (void)snprintf(details_label, sizeof(details_label), "%s",
                           NK_UI_STR(PREREQ_HIDE_DETAILS));
        } else {
            (void)snprintf(details_label, sizeof(details_label),
                           NK_UI_STR(PREREQ_DETAILS_COUNT_FORMAT), model->item_count);
        }
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            uint32_t dl_flags = NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_NOT_DEFAULT;
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(PREREQ_DOWNLOAD), dl_flags));
            if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_ACCEPT, NK_UI_STR(PREREQ_DOWNLOAD),
                             dl_flags)) {
                result = action(PLAYER_UI_ACTION_PREREQ_ACCEPT, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            if (model->item_count > 0u) {
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, details_label,
                                                              NK_UI_BUTTON_NOT_DEFAULT));
                if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_DETAILS, details_label,
                                 NK_UI_BUTTON_NOT_DEFAULT)) {
                    result = action(PLAYER_UI_ACTION_PREREQ_TOGGLE_DETAILS, 0u,
                                    PLAYER_UI_PRIMARY_NONE);
                }
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(PREREQ_CANCEL), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_CANCEL, NK_UI_STR(PREREQ_CANCEL), 0u)) {
                result = action(PLAYER_UI_ACTION_PREREQ_CANCEL, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        if (model->details_open && model->item_count > 0u) {
            NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                          model->item_count > 6u ? sizing_fixed(220.0f) : sizing_fit(),
                                          4.0f);
            NkUiStyle style = scr_flow_box_style(theme, theme->surface);
            rows.padding_top = rows.padding_bottom = 8.0f;
            rows.padding_left = rows.padding_right = 14.0f;
            rows.scroll = model->item_count > 6u;
            if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
                NkUiTextStyle line = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                line.line_height = 20.0f;
                line.wrap = true;
                for (size_t i = 0u; i < model->item_count; ++i) {
                    const PlayerUiPrereqItem *item = &model->items[i];
                    const char *license = item->license != NULL &&
                        strcmp(item->license, "NOASSERTION") == 0
                        ? NK_UI_STR(PREREQ_LICENCE_UNREVIEWED) : safe_text(item->license, "");
                    scr_flow_bytes(a, sizeof(a), item->bytes);
                    (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_COMPONENT_FORMAT),
                                   safe_text(item->name, "?"), safe_text(item->version, ""),
                                   safe_text(item->host, ""), a, license);
                    nk_ui_text(ui, (NkUiId)(FLOW_ID(0x001000u) + (NkUiId)i),
                               nk_ui_frame_text(ui, text), &line);
                }
                nk_ui_end_container(ui);
            }
        }
        scr_flow_end(ui, "", prompts_consent, 3u);
        return result;
    }
    {
        const char *heading = NK_UI_STR(PREREQ_DOWNLOADING_HEADING);
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        const char *details_label = model->details_open ? NK_UI_STR(PREREQ_HIDE_DETAILS)
                                                        : NK_UI_STR(PREREQ_DETAILS);
        if (model->phase == PLAYER_UI_PREREQ_PHASE_CHECKING) {
            heading = NK_UI_STR(PREREQ_CHECKING_HEADING);
        } else if (model->phase == PLAYER_UI_PREREQ_PHASE_INSTALLING) {
            heading = NK_UI_STR(PREREQ_INSTALLING_FILES_HEADING);
        }
        scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(PREREQ_EYEBROW), theme->info);
        nk_ui_text_role(ui, FLOW_ID_TITLE, heading, NK_UI_TYPE_TITLE, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(PREREQ_INSTALLING_FOOTER),
                        NK_UI_TYPE_BODY_S, theme->paper);
        nk_ui_progress_bar(ui, FLOW_ID_BAR, inner,
                           model->total_bytes > 0ull
                               ? (float)((double)model->total_received_bytes /
                                         (double)model->total_bytes) : -1.0f, 0.0);
        scr_flow_bytes(a, sizeof(a), model->total_received_bytes);
        scr_flow_bytes(b, sizeof(b), model->total_bytes);
        (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_PROGRESS_TOTAL_FORMAT), a, b);
        nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_DATA, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_NOTICE, NK_UI_STR(PREREQ_INSTALLING_NOTE),
                        NK_UI_TYPE_CAPTION, theme->muted);
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(PREREQ_CANCEL_DOWNLOAD), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_CANCEL,
                             NK_UI_STR(PREREQ_CANCEL_DOWNLOAD), 0u)) {
                result = action(PLAYER_UI_ACTION_PREREQ_CANCEL, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, details_label,
                                                          NK_UI_BUTTON_NOT_DEFAULT));
            if (nk_ui_button(ui, PLAYER_UI_ID_PREREQ_DETAILS, details_label,
                             NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_PREREQ_TOGGLE_DETAILS, 0u,
                                PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        if (model->details_open) {
            NkUiLayout box = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
            NkUiStyle style = scr_flow_box_style(theme, theme->surface);
            box.padding_top = box.padding_bottom = 8.0f;
            box.padding_left = box.padding_right = 14.0f;
            if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &box, &style)) {
                scr_flow_bytes(a, sizeof(a), model->item_received_bytes);
                scr_flow_bytes(b, sizeof(b), model->item_total_bytes);
                (void)snprintf(text, sizeof(text), NK_UI_STR(PREREQ_DETAIL_ITEM_FORMAT),
                               safe_text(model->current_item, NK_UI_STR(PREREQ_STARTING_DOWNLOAD)),
                               a, b);
                nk_ui_text_role(ui, FLOW_ID_DETAILS, text, NK_UI_TYPE_DATA, theme->muted);
                nk_ui_end_container(ui);
            }
        }
    }
    scr_flow_end(ui, "", prompts_progress, 2u);
    return result;
}
