/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Games an older Nakagawa built: the once-per-update prompt (Rebuild all,
   Later) or, with a title, the reminder a launch shows (Rebuild now, Play
   anyway). The rebuild is the primary choice and holds focus first; Back is
   the second choice, so nothing is rebuilt by accident. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

PlayerUiAction player_ui_screen_rebuild(NkUi *ui, const PlayerUiRebuildModel *model) {
    static const NkUiPromptItem prompts_update[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REBUILD_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REBUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REBUILD_LATER)}
    };
    static const NkUiPromptItem prompts_launch[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REBUILD_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REBUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REBUILD_PLAY_ANYWAY)}
    };
    static const NkUiPromptItem prompts_page[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REBUILD_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REBUILD_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REBUILD_CANCEL)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    bool launch;
    float inner;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    launch = model->title != NULL;
    bool page = model->origin != PLAYER_UI_REBUILD_NONE;
    PlayerUiRebuildOp primary = page ? model->origin
        : launch ? PLAYER_UI_REBUILD_NOW : PLAYER_UI_REBUILD_ALL;
    PlayerUiRebuildOp back = page ? PLAYER_UI_REBUILD_NONE
        : launch ? PLAYER_UI_REBUILD_PLAY_ANYWAY : PLAYER_UI_REBUILD_LATER;
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(REBUILD_OLDER_BUILD), theme->info);
    nk_ui_text_role(ui, FLOW_ID_TITLE,
                    launch ? nk_ui_frame_text(ui, model->title) : NK_UI_STR(REBUILD_REBUILD_YOUR_GAMES),
                    NK_UI_TYPE_TITLE, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_LEAD, safe_text(model->text, ""), NK_UI_TYPE_BODY_S,
                    theme->muted);
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        row.padding_top = NK_UI_SPACE_1;
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            /* With another old version offered below, "Rebuild all" would promise more than
               this button queues: each game's current version only (#5053). */
            if (nk_ui_button(ui, PLAYER_UI_ID_REBUILD_PRIMARY,
                             launch ? NK_UI_STR(REBUILD_REBUILD_NOW)
                             : model->offer_others ? NK_UI_STR(REBUILD_REBUILD_CURRENT)
                                                   : NK_UI_STR(REBUILD_REBUILD_ALL),
                             NK_UI_BUTTON_PRIMARY)) {
                result = action(PLAYER_UI_ACTION_REBUILD, 0u,
                                (PlayerUiPrimaryAction)primary);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_REBUILD_SECOND,
                             page ? NK_UI_STR(REBUILD_CANCEL) :
                             launch ? NK_UI_STR(REBUILD_PLAY_ANYWAY) : NK_UI_STR(REBUILD_LATER),
                             NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_REBUILD, 0u, (PlayerUiPrimaryAction)back);
            }
            nk_ui_end_container(ui);
        }
    }
    if (model->offer_others &&
        nk_ui_button(ui, PLAYER_UI_ID_REBUILD_OTHERS,
                     launch ? NK_UI_STR(REBUILD_INCLUDE) : NK_UI_STR(REBUILD_INCLUDE_ALL),
                     NK_UI_BUTTON_NOT_DEFAULT)) {
        result = action(PLAYER_UI_ACTION_REBUILD, 0u, (PlayerUiPrimaryAction)primary);
        result.choice_index = 1;
    }
    if (result.kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = action(PLAYER_UI_ACTION_REBUILD, 0u, (PlayerUiPrimaryAction)back);
    }
    scr_flow_end(ui, "", page ? prompts_page : launch ? prompts_launch : prompts_update, 3u);
    return result;
}
