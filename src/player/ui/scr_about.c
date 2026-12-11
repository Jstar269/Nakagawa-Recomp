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
#define ABOUT_ID_SOURCE_TAG ABOUT_ID(0x000030u)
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
    bool narrow;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    width = model->logical_width > 80.0f ? model->logical_width : 1280.0f;
    height = model->logical_height > 80.0f ? model->logical_height : 800.0f;
    narrow = width < 1000.0f;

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
    layout.padding_top = NK_UI_SPACE_6;
    layout.padding_bottom = NK_UI_SPACE_6;
    layout.padding_left = layout.padding_right = width < NK_UI_NARROW_WIDTH
        ? NK_UI_GUTTER_NARROW : NK_UI_GUTTER;
    layout.scroll = SCR_PAGE_BODY_SCROLLS;
    if (nk_ui_begin_container(ui, ABOUT_ID_BODY, &layout, NULL)) {
        float gutter = width < NK_UI_NARROW_WIDTH ? NK_UI_GUTTER_NARROW : NK_UI_GUTTER;
        float column = width - 2.0f * gutter;
        if (column > 880.0f) column = 880.0f;
        layout = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(column), sizing_fit(),
                             NK_UI_SPACE_5);
        if (nk_ui_begin_container(ui, ABOUT_ID_COLUMN, &layout, NULL)) {
            NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                         NK_UI_SPACE_5);
            row.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, ABOUT_ID_HEAD, &row, NULL)) {
                NkUiLayout names = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(),
                                               sizing_fit(), NK_UI_SPACE_1);
                nk_ui_shapes(ui, ABOUT_ID_MARK, sizing_fixed(56.0f), sizing_fixed(56.0f),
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
            row = layout_make(narrow ? NK_UI_LAYOUT_COLUMN : NK_UI_LAYOUT_ROW,
                              sizing_grow(), sizing_fit(), NK_UI_SPACE_4);
            if (nk_ui_begin_container(ui, ABOUT_ID_CARDS, &row, NULL)) {
                /* 300 px wide beside Credits, or full column when stacked below 1000 px. */
                float licence = nk_ui_button_width(ui, NK_UI_STR(ABOUT_NOTICES), 0u) +
                                2.0f * NK_UI_SPACE_5;
                if (licence < 300.0f) licence = 300.0f;
                if (nk_ui_card_begin(ui, ABOUT_ID_LICENSE,
                                     narrow ? sizing_grow() : sizing_fixed(licence),
                                     narrow ? sizing_fit() : sizing_grow(),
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
                if (nk_ui_card_begin(ui, ABOUT_ID_CREDITS, sizing_grow(),
                                     narrow ? sizing_fit() : sizing_grow(),
                                     NK_UI_SPACE_2)) {
                    nk_ui_eyebrow(ui, 0x50000300u, NK_UI_STR(ABOUT_CREDITS_HEADING));
                    about_lines(ui, 0x50000310u, credits,
                                sizeof(credits) / sizeof(credits[0]), NK_UI_TYPE_BODY_S,
                                theme->paper);
                    nk_ui_text_role(ui, 0x500003F0u,
                                    NK_UI_STR(ABOUT_CREDITS_FILES),
                                    NK_UI_TYPE_FOOTNOTE, theme->dim);
                    nk_ui_end_container(ui);
                }
                nk_ui_end_container(ui);
            }
            {
                NkUiFlowRow foot_flow;
                row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
                row.align_y = NK_UI_ALIGN_CENTER;
                if (nk_ui_flow_begin(ui, &foot_flow, ABOUT_ID_FOOT, &row, column)) {
                    NkUiTextStyle tag_s = nk_ui_type(NK_UI_TYPE_EYEBROW, theme->dim);
                    NkUiTextStyle link_s = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
                    tag_s.wrap = false;
                    link_s.wrap = false;
                    nk_ui_flow_item(ui, &foot_flow,
                                    nk_ui_text_width(ui, NK_UI_STR(ABOUT_SOURCE_LABEL), &tag_s));
                    nk_ui_text(ui, ABOUT_ID_SOURCE_TAG, NK_UI_STR(ABOUT_SOURCE_LABEL), &tag_s);
                    nk_ui_flow_item(ui, &foot_flow,
                                    nk_ui_text_width(ui, "github.com/Jstar269/nakagawa-recomp",
                                                     &link_s));
                    nk_ui_text(ui, ABOUT_ID_LINK, "github.com/Jstar269/nakagawa-recomp", &link_s);
                    if (model->build_commit != NULL && model->build_commit[0] != '\0') {
                        char build[64];
                        NkUiTextStyle build_s = nk_ui_type(NK_UI_TYPE_FOOTNOTE, theme->dim);
                        build_s.wrap = false;
                        (void)snprintf(build, sizeof(build), NK_UI_STR(ABOUT_SOURCE_COMMIT_FORMAT),
                                       model->build_commit);
                        nk_ui_flow_item(ui, &foot_flow, nk_ui_text_width(ui, build, &build_s));
                        nk_ui_text(ui, ABOUT_ID_BUILD, nk_ui_frame_text(ui, build), &build_s);
                    }
                    nk_ui_flow_end(ui, &foot_flow);
                }
            }
            nk_ui_text_role(ui, ABOUT_ID_NOTICE,
                            NK_UI_STR(SHARED_TRADEMARK_NOTICE),
                            NK_UI_TYPE_CAPTION, theme->muted);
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
