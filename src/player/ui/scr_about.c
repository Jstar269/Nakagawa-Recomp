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
#define ABOUT_ID_ROOT ABOUT_ID(0x000001u)
#define ABOUT_ID_TOP ABOUT_ID(0x000010u)
#define ABOUT_ID_BODY ABOUT_ID(0x000020u)
#define ABOUT_ID_COLUMN ABOUT_ID(0x000021u)
#define ABOUT_ID_HEAD ABOUT_ID(0x000022u)
#define ABOUT_ID_MARK ABOUT_ID(0x000023u)
#define ABOUT_ID_NAMES ABOUT_ID(0x000024u)
#define ABOUT_ID_NAME ABOUT_ID(0x000025u)
#define ABOUT_ID_VERSION ABOUT_ID(0x000026u)
#define ABOUT_ID_LEAD ABOUT_ID(0x000027u)
#define ABOUT_ID_CARDS ABOUT_ID(0x000028u)
#define ABOUT_ID_LICENSE ABOUT_ID(0x000029u)
#define ABOUT_ID_CREDITS ABOUT_ID(0x00002Au)
#define ABOUT_ID_NOTICE ABOUT_ID(0x00002Bu)
#define ABOUT_ID_LINK ABOUT_ID(0x00002Cu)
#define ABOUT_ID_BUILD ABOUT_ID(0x00002Du)
#define ABOUT_ID_FOOT ABOUT_ID(0x00002Eu)
#define ABOUT_ID_DATA_ROOT ABOUT_ID(0x00002Fu)
#define ABOUT_ID_PROMPTS ABOUT_ID(0x000040u)
#define ABOUT_ID_WAVES ABOUT_ID(0x000050u)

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
    const NkUiTheme *theme;
    NkUiLayout layout;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float width;
    float height;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;

    (void)nk_ui_waves_element(ui, ABOUT_ID_WAVES, (NkUiRect){0.0f, 0.0f, width, height}, 0u);
    layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_grow(), 0.0f);
    if (!nk_ui_begin_container(ui, ABOUT_ID_ROOT, &layout, NULL)) {
        return result;
    }
    {
        PlayerUiActionKind tab = player_ui_top_bar(ui, ABOUT_ID_TOP, PLAYER_UI_ROUTE_ABOUT);
        if (tab != PLAYER_UI_ACTION_NONE) result = action(tab, 0u, PLAYER_UI_PRIMARY_NONE);
    }
    layout = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_grow(), 0.0f);
    layout.align_x = NK_UI_ALIGN_CENTER;
    layout.padding_top = NK_UI_SPACE_8;
    layout.padding_left = layout.padding_right = NK_UI_GUTTER;
    layout.scroll = SCR_PAGE_BODY_SCROLLS;
    layout.scroll_bar = SCR_PAGE_BODY_SCROLLS;
    if (nk_ui_begin_container(ui, ABOUT_ID_BODY, &layout, NULL)) {
        float column = width - 2.0f * NK_UI_GUTTER;
        if (column > 880.0f) column = 880.0f;
        layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_fit(),
                             NK_UI_SPACE_6);
        if (nk_ui_begin_container(ui, ABOUT_ID_COLUMN, &layout, NULL)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                         NK_UI_SPACE_6);
            row.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, ABOUT_ID_HEAD, &row, NULL)) {
                NkUiLayout names = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                               sizing_fit(), NK_UI_SPACE_2);
                nk_ui_shapes(ui, ABOUT_ID_MARK, sizing_fixed(72.0f), sizing_fixed(72.0f),
                             nk_ui_art_n1_mark());
                if (nk_ui_begin_container(ui, ABOUT_ID_NAMES, &names, NULL)) {
                    nk_ui_text_role(ui, ABOUT_ID_NAME, NK_UI_STR(ABOUT_TITLE), NK_UI_TYPE_DISPLAY_XL,
                                    theme->paper);
                    nk_ui_text_role(ui, ABOUT_ID_VERSION,
                                    safe_text(model->version_line, "v" NK_PLAYER_VERSION),
                                    NK_UI_TYPE_LABEL_L, theme->accent_dark);
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_text_role(ui, ABOUT_ID_LEAD,
                            NK_UI_STR(ABOUT_INTRO),
                            NK_UI_TYPE_BODY_L, theme->muted);
            if (model->news_on) {
                PlayerUiAction news = player_ui_news_card(ui, model, column);
                if (news.kind != PLAYER_UI_ACTION_NONE) result = news;
            }
            row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
            if (nk_ui_begin_container(ui, ABOUT_ID_CARDS, &row, NULL)) {
                /* Each card is as tall as its own words, so neither is left half empty beside the
                   other at any text size. 300 px wide, or wide enough for its button at a
                   larger text size. */
                float licence = nk_ui_button_width(ui, NK_UI_STR(ABOUT_NOTICES), 0u) +
                                2.0f * NK_UI_SPACE_5;
                if (licence < 300.0f) licence = 300.0f;
                if (nk_ui_card_begin(ui, ABOUT_ID_LICENSE, sizing_fixed(licence), sizing_fit(),
                                     NK_UI_SPACE_3)) {
                    nk_ui_eyebrow(ui, 0x50000200u, NK_UI_STR(ABOUT_LICENCE_HEADING));
                    nk_ui_text_role(ui, 0x50000201u, NK_UI_STR(ABOUT_LICENCE_VERSION),
                                    NK_UI_TYPE_HEADING, theme->paper);
                    nk_ui_text_role(ui, 0x50000202u,
                                    NK_UI_STR(ABOUT_LICENCE_SUMMARY),
                                    NK_UI_TYPE_CAPTION, theme->muted);
                    if (nk_ui_button(ui, PLAYER_UI_ID_ABOUT_NOTICES, NK_UI_STR(ABOUT_NOTICES), 0u)) {
                        result = action(PLAYER_UI_ACTION_OPEN_NOTICES, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    /* The hidden credits, once the classic cheat code has been found. */
                    if (model->love_all &&
                        nk_ui_button(ui, PLAYER_UI_ID_ABOUT_LOVE_ALL, NK_UI_STR(ABOUT_LOVE_ALL), 0u)) {
                        result = action(PLAYER_UI_ACTION_OPEN_LOVE_ALL, 0u, PLAYER_UI_PRIMARY_NONE);
                    }
                    nk_ui_end_container(ui);
                }
                if (nk_ui_card_begin(ui, ABOUT_ID_CREDITS, sizing_grow(), sizing_fit(),
                                     NK_UI_SPACE_2)) {
                    nk_ui_eyebrow(ui, 0x50000300u, NK_UI_STR(ABOUT_CREDITS_HEADING));
                    about_lines(ui, 0x50000310u, credits,
                                sizeof(credits) / sizeof(credits[0]), NK_UI_TYPE_BODY_S,
                                theme->paper);
                    nk_ui_text_role(ui, 0x500003F0u,
                                    NK_UI_STR(ABOUT_CREDITS_FILES),
                                    NK_UI_TYPE_FOOTNOTE, theme->muted);
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_text_role(ui, ABOUT_ID_NOTICE,
                            NK_UI_STR(ABOUT_TRADEMARK_NOTICE),
                            NK_UI_TYPE_CAPTION, theme->muted);
            /* The project link and the source commit share one line, so the
               page fits the 1280 x 720 design size. */
            row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_6);
            row.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, ABOUT_ID_FOOT, &row, NULL)) {
                nk_ui_text_role(ui, ABOUT_ID_LINK, "github.com/Jstar269/nakagawa-recomp",
                                NK_UI_TYPE_DATA, theme->paper);
                if (model->build_commit != NULL && model->build_commit[0] != '\0') {
                    char build[64];
                    (void)snprintf(build, sizeof(build), NK_UI_STR(ABOUT_SOURCE_COMMIT_FORMAT),
                                   model->build_commit);
                    nk_ui_text_role(ui, ABOUT_ID_BUILD, build, NK_UI_TYPE_FOOTNOTE, theme->muted);
                }
                nk_ui_end_container(ui);
            }
            if (model->data_root_line != NULL && model->data_root_line[0] != '\0') {
                nk_ui_text_role(ui, ABOUT_ID_DATA_ROOT, model->data_root_line,
                                NK_UI_TYPE_FOOTNOTE, theme->muted);
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui);
    }
    {
        static const NkUiPromptItem prompts[] = {
            {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(ABOUT_PROMPT_MOVE)},
            {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(ABOUT_PROMPT_SELECT)},
            {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(ABOUT_PROMPT_BACK)}
        };
        nk_ui_prompt_bar(ui, ABOUT_ID_PROMPTS, "", prompts,
                         sizeof(prompts) / sizeof(prompts[0]));
    }
    nk_ui_end_container(ui);
    return result;
}
