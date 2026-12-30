/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "scr_shared.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"

#define NEWS_ID(offset) NK_UI_ID(NK_UI_ID_SCREEN_ABOUT, (offset))
#define NEWS_ID_CARD NEWS_ID(0x000700u)
#define NEWS_ID_HEADING NEWS_ID(0x000701u)
#define NEWS_ID_STATUS NEWS_ID(0x000702u)
/* Each item has a row, a date, a title and a body. */
#define NEWS_ID_ROW NEWS_ID(0x000710u)
#define NEWS_ID_ROW_SPAN 12u
#define NEWS_ROW_PARTS 4u

PlayerUiAction player_ui_news_card(NkUi *ui, const PlayerUiAboutModel *model, float width) {
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkNewsFeed *feed = model->news_feed;
    const float text_width = width - 2.0f * NK_UI_SPACE_5; /* card's horizontal padding */
    const bool loading = model->news_state == NK_NEWS_LOADING;
    const char *status = NULL;

    if (!nk_ui_card_begin(ui, NEWS_ID_CARD, sizing_grow(), sizing_fit(), NK_UI_SPACE_4)) {
        return result;
    }
    nk_ui_eyebrow(ui, NEWS_ID_HEADING, NK_UI_STR(ABOUT_NEWS));
    for (size_t i = 0u;
         feed != NULL && i < feed->count && i < PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE_SPAN; ++i) {
        const NkNewsItem *item = &feed->items[i];
        const NkUiId row_id = NEWS_ID_ROW + (NkUiId)i * NEWS_ROW_PARTS;
        const NkUiLayout row = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_2);
        if (nk_ui_begin_container(ui, row_id, &row, NULL)) {
            const NkUiTextStyle title = nk_ui_type(NK_UI_TYPE_HEADING, theme->paper);
            const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
            nk_ui_text_role(ui, row_id + 1u, scr_date_label(ui, item->date), NK_UI_TYPE_CAPTION, theme->muted);
            nk_ui_text(ui, row_id + 2u, nk_ui_text_break(ui, item->title, &title, text_width),
                       &title);
            nk_ui_text(ui, row_id + 3u, nk_ui_text_break(ui, item->text, &body, text_width),
                       &body);
            if (item->link[0] != '\0' &&
                nk_ui_button(ui, PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE + (NkUiId)i,
                             NK_UI_STR(ABOUT_NEWS_READ_MORE), 0u)) {
                result = action(PLAYER_UI_ACTION_SETTINGS, 0u,
                                (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_OPEN_NEWS_LINK);
                result.choice_index = (int)i;
            }
            access_row(ui, PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE + (NkUiId)i, item->title, NULL,
                       NK_UI_STR(ABOUT_NEWS_READ_MORE));
            nk_ui_end_container(ui);
        }
    }
    if (model->go_offline) {
        status = NK_UI_STR(SHARED_OFFLINE_REASON);
    } else if (loading) {
        status = NK_UI_STR(ABOUT_NEWS_LOADING);
    } else if (model->news_state == NK_NEWS_FAILED) {
        status = safe_text(model->news_error, NK_UI_STR(ABOUT_NEWS_FAILED));
    } else if (model->news_state == NK_NEWS_READY && (feed == NULL || feed->count == 0u)) {
        status = NK_UI_STR(ABOUT_NEWS_EMPTY);
    }
    if (status != NULL) {
        nk_ui_text_role(ui, NEWS_ID_STATUS, status, NK_UI_TYPE_CAPTION, theme->muted);
    }
    if (nk_ui_button(ui, PLAYER_UI_ID_ABOUT_NEWS_REFRESH, NK_UI_STR(ABOUT_NEWS_REFRESH),
                     (loading ? NK_UI_BUTTON_BUSY : 0u) |
                     (model->go_offline ? NK_UI_BUTTON_DISABLED : 0u))) {
        result = action(PLAYER_UI_ACTION_SETTINGS, 0u,
                        (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_REFRESH_NEWS);
    }
    nk_ui_end_container(ui);
    return result;
}
