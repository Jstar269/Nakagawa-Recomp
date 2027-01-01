/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* About: the page a viewer can read in one look and explain in one sentence: what the
   program is, which build this is, its licence and the notices, the credits, and that the
   project is independent. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <stdio.h>

#define ABOUT_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, (offset))
#define ABOUT_ID_VERSION ABOUT_ID(0x000026u)
#define ABOUT_ID_LEAD ABOUT_ID(0x000027u)
#define ABOUT_ID_NOTICE ABOUT_ID(0x00002Bu)
#define ABOUT_ID_LINK ABOUT_ID(0x00002Cu)
#define ABOUT_ID_BUILD ABOUT_ID(0x00002Du)
#define ABOUT_ID_DATA_ROOT ABOUT_ID(0x00002Fu)
#define ABOUT_ID_LICENCE ABOUT_ID(0x000030u)      /* the licence's heading and lines */
#define ABOUT_ID_LICENCE_SPAN 0x4u
#define ABOUT_ID_CREDITS ABOUT_ID(0x000034u)      /* the credits' heading and last line */
#define ABOUT_ID_CREDITS_SPAN 0x4u
#define ABOUT_ID_CREDIT_LINES ABOUT_ID(0x000038u) /* one line each */

static void about_lines(NkUi *ui, NkUiId base, const char *const *lines, size_t count,
                        NkUiTypeRole role, uint32_t rgba) {
    for (size_t i = 0u; i < count; ++i) {
        nk_ui_text_role(ui, (NkUiId)(base + (NkUiId)i), lines[i], role, rgba);
    }
}

PlayerUiAction player_ui_screen_about(NkUi *ui, const PlayerUiAboutModel *model) {
    static const char *const credits[] = {
        NK_UI_STR(ABOUT_ORIGIN_CREDIT),
        NK_UI_STR(ABOUT_RUNTIME_CREDIT),
        NK_UI_STR(ABOUT_UI_CREDIT)
    };
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(ABOUT_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(ABOUT_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(ABOUT_PROMPT_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                                  model->logical_height > 80.0f ? model->logical_height : 800.0f, 760.0f);
    if (inner <= 0.0f) return result;
    scr_flow_title(ui, NK_UI_STR(ABOUT_TITLE));
    nk_ui_text_role(ui, ABOUT_ID_VERSION, safe_text(model->version_line, "v" NK_PLAYER_VERSION),
                    NK_UI_TYPE_LABEL_L, theme->accent_dark);
    nk_ui_text_role(ui, ABOUT_ID_LEAD, NK_UI_STR(ABOUT_INTRO), NK_UI_TYPE_BODY, theme->paper);
    if (model->news_on) {
        PlayerUiAction news = player_ui_news_card(ui, model, inner);
        if (news.kind != PLAYER_UI_ACTION_NONE) result = news;
    }
    nk_ui_eyebrow(ui, ABOUT_ID_LICENCE, NK_UI_STR(ABOUT_LICENCE_HEADING));
    nk_ui_text_role(ui, ABOUT_ID_LICENCE + 1u, NK_UI_STR(ABOUT_LICENCE_VERSION), NK_UI_TYPE_HEADING,
                    theme->paper);
    nk_ui_text_role(ui, ABOUT_ID_LICENCE + 2u, NK_UI_STR(ABOUT_LICENCE_SUMMARY), NK_UI_TYPE_BODY_S,
                    theme->muted);
    nk_ui_eyebrow(ui, ABOUT_ID_CREDITS, NK_UI_STR(ABOUT_CREDITS_HEADING));
    about_lines(ui, ABOUT_ID_CREDIT_LINES, credits, sizeof(credits) / sizeof(credits[0]),
                NK_UI_TYPE_BODY_S, theme->paper);
    nk_ui_text_role(ui, ABOUT_ID_CREDITS + 1u, NK_UI_STR(ABOUT_CREDITS_FILES), NK_UI_TYPE_BODY_S,
                    theme->muted);
    nk_ui_text_role(ui, ABOUT_ID_NOTICE, NK_UI_STR(ABOUT_TRADEMARK_NOTICE), NK_UI_TYPE_CAPTION,
                    theme->muted);
    nk_ui_text_role(ui, ABOUT_ID_LINK, "github.com/Jstar269/nakagawa-recomp", NK_UI_TYPE_DATA,
                    theme->paper);
    if (model->build_commit != NULL && model->build_commit[0] != '\0') {
        char build[64];
        (void)snprintf(build, sizeof(build), NK_UI_STR(ABOUT_SOURCE_COMMIT_FORMAT), model->build_commit);
        nk_ui_text_role(ui, ABOUT_ID_BUILD, build, NK_UI_TYPE_FOOTNOTE, theme->muted);
    }
    if (model->data_root_line != NULL && model->data_root_line[0] != '\0') {
        nk_ui_text_role(ui, ABOUT_ID_DATA_ROOT, model->data_root_line, NK_UI_TYPE_FOOTNOTE, theme->muted);
    }
    if (scr_flow_foot(ui)) {
        const NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(ABOUT_PROMPT_BACK), NK_UI_BUTTON_PRIMARY));
            if (nk_ui_button(ui, PLAYER_UI_ID_ABOUT_BACK, NK_UI_STR(ABOUT_PROMPT_BACK), NK_UI_BUTTON_PRIMARY)) {
                result = action(PLAYER_UI_ACTION_OPEN_LIBRARY, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(ABOUT_NOTICES), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_ABOUT_NOTICES, NK_UI_STR(ABOUT_NOTICES), 0u)) {
                result = action(PLAYER_UI_ACTION_OPEN_NOTICES, 0u, PLAYER_UI_PRIMARY_NONE);
            }
            /* The hidden credits, once the classic cheat code has been found. */
            if (model->love_all) {
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(ABOUT_LOVE_ALL), 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_ABOUT_LOVE_ALL, NK_UI_STR(ABOUT_LOVE_ALL), 0u)) {
                    result = action(PLAYER_UI_ACTION_OPEN_LOVE_ALL, 0u, PLAYER_UI_PRIMARY_NONE);
                }
            }
            nk_ui_flow_end(ui, &flow);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    scr_flow_end(ui, "", prompts, sizeof(prompts) / sizeof(prompts[0]));
    /* About stands between the library and Settings for the section buttons. */
    NkUiNavDir dir;
    if (nk_ui_take_event(ui, NK_UI_EV_TAB, &dir))
        result = action(dir == NK_UI_DIR_RIGHT ? PLAYER_UI_ACTION_OPEN_SETTINGS : PLAYER_UI_ACTION_OPEN_LIBRARY,
                        0u, PLAYER_UI_PRIMARY_NONE);
    if (nk_ui_take_event(ui, NK_UI_EV_MENU, NULL))
        result = action(PLAYER_UI_ACTION_OPEN_SETTINGS, 0u, PLAYER_UI_PRIMARY_NONE);
    return result;
}
