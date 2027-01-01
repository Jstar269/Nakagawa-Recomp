/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Stop game: the same question quitting with a game running asks, in a flow
   card. KEEP PLAYING holds focus first; STOP GAME is the danger button. Below it,
   the question Back asks at the library: leave full screen, quit or CANCEL; and
   the questions before a build from the Android inbox is added and before an online game starts
   while a newer version is out; and the one question about newer versions (#5840). */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <stdio.h>

PlayerUiAction player_ui_screen_stop(NkUi *ui, const PlayerUiStopModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(STOP_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(STOP_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(STOP_KEEP_PLAYING)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char text[320];
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    inner = scr_question_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 560.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(STOP_ACTION), theme->warning);
    (void)snprintf(text, sizeof(text), NK_UI_STR(STOP_QUESTION_FORMAT),
                   safe_text(model->title, NK_UI_STR(STOP_UNTITLED_GAME)));
    scr_flow_title(ui, text);
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    NK_UI_STR(STOP_CONSEQUENCE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    static const ScrAnswer answers[] = {
        {PLAYER_UI_ID_STOP_KEEP, NK_UI_STR(STOP_KEEP_PLAYING), 0u},
        {PLAYER_UI_ID_STOP_CONFIRM, NK_UI_STR(STOP_ACTION), NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL}
    };
    const int answer = scr_answers(ui, answers, 2u, inner);
    if (answer == 1) result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
    if (answer == 2) result = action(PLAYER_UI_ACTION_PRIMARY, model->title_index, PLAYER_UI_PRIMARY_STOP_GAME);
    scr_question_end(ui, prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_leave(NkUi *ui, const PlayerUiLeaveModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(STOP_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(STOP_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(LEAVE_CANCEL)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    inner = scr_question_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 560.0f);
    if (inner <= 0.0f) return result;
    scr_flow_title(ui, NK_UI_STR(LEAVE_QUESTION));
    if (model->running_game != NULL) {
        nk_ui_text_role(ui, FLOW_ID_LEAD, model->running_game, NK_UI_TYPE_BODY_S, theme->warning);
    }
    ScrAnswer answers[3];
    PlayerUiActionKind kinds[3];
    size_t count = 0u;
    answers[count] = (ScrAnswer){PLAYER_UI_ID_LEAVE_CANCEL, NK_UI_STR(LEAVE_CANCEL), 0u};
    kinds[count++] = PLAYER_UI_ACTION_BACK;
    if (model->full_screen) {
        answers[count] = (ScrAnswer){PLAYER_UI_ID_LEAVE_FULL_SCREEN, NK_UI_STR(LEAVE_FULL_SCREEN), 0u};
        kinds[count++] = PLAYER_UI_ACTION_LEAVE_FULL_SCREEN;
    }
    answers[count] = (ScrAnswer){PLAYER_UI_ID_LEAVE_QUIT, NK_UI_STR(LEAVE_QUIT), NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL};
    kinds[count++] = PLAYER_UI_ACTION_QUIT;
    const int answer = scr_answers(ui, answers, count, inner);
    if (answer != 0) result = action(kinds[answer - 1], 0u, PLAYER_UI_PRIMARY_NONE);
    scr_question_end(ui, prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_add_build(NkUi *ui, const PlayerUiAddBuildModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(STOP_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(STOP_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(ADD_BUILD_CANCEL)}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    if (ui == NULL || model == NULL) return result;
    inner = scr_question_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 560.0f);
    if (inner <= 0.0f) return result;
    scr_flow_title(ui, NK_UI_STR(ADD_BUILD_QUESTION));
    nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(ADD_BUILD_BODY), NK_UI_TYPE_BODY_S,
                    nk_ui_theme(ui)->paper);
    static const ScrAnswer answers[] = {
        {PLAYER_UI_ID_ADD_BUILD_CANCEL, NK_UI_STR(ADD_BUILD_CANCEL), 0u},
        {PLAYER_UI_ID_ADD_BUILD_ADD, NK_UI_STR(ADD_BUILD_ADD), NK_UI_BUTTON_NOT_DEFAULT}
    };
    const int answer = scr_answers(ui, answers, 2u, inner);
    if (answer != 0) {
        result = action(PLAYER_UI_ACTION_ADD_BUILD, 0u, PLAYER_UI_PRIMARY_NONE);
        result.choice_index = answer - 1;
    }
    scr_question_end(ui, prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_update_question(NkUi *ui,
                                                const PlayerUiUpdateQuestionModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(STOP_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(STOP_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(UPDATE_QUESTION_NO)}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    if (ui == NULL || model == NULL) return result;
    inner = scr_question_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 560.0f);
    if (inner <= 0.0f) return result;
    scr_flow_title(ui, NK_UI_STR(UPDATE_QUESTION_TITLE));
    nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(UPDATE_QUESTION_BODY), NK_UI_TYPE_BODY_S,
                    nk_ui_theme(ui)->paper);
    static const ScrAnswer answers[] = {
        {PLAYER_UI_ID_UPDATE_QUESTION_YES, NK_UI_STR(UPDATE_QUESTION_YES), NK_UI_BUTTON_PRIMARY},
        {PLAYER_UI_ID_UPDATE_QUESTION_NO, NK_UI_STR(UPDATE_QUESTION_NO), NK_UI_BUTTON_NOT_DEFAULT}
    };
    const int answer = scr_answers(ui, answers, 2u, inner);
    if (answer != 0) {
        result = action(PLAYER_UI_ACTION_UPDATE_QUESTION, 0u, PLAYER_UI_PRIMARY_NONE);
        result.choice_index = answer == 1;
    }
    scr_question_end(ui, prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_online_update(NkUi *ui, const PlayerUiOnlineUpdateModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(STOP_PROMPT_MOVE)},
        {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(STOP_PROMPT_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(ONLINE_UPDATE_CANCEL)}
    };
    static const ScrAnswer answers[] = {
        {PLAYER_UI_ID_ONLINE_UPDATE_UPDATE, NK_UI_STR(ONLINE_UPDATE_UPDATE),
         NK_UI_BUTTON_PRIMARY | NK_UI_BUTTON_FINAL},
        {PLAYER_UI_ID_ONLINE_UPDATE_PLAY, NK_UI_STR(ONLINE_UPDATE_PLAY), NK_UI_BUTTON_NOT_DEFAULT}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    char title[96];
    float inner;
    if (ui == NULL || model == NULL) return result;
    inner = scr_question_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 560.0f);
    if (inner <= 0.0f) return result;
    (void)snprintf(title, sizeof(title), NK_UI_STR(ONLINE_UPDATE_TITLE_FORMAT),
                   safe_text(model->version, ""));
    scr_flow_title(ui, nk_ui_frame_text(ui, title));
    nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(ONLINE_UPDATE_BODY), NK_UI_TYPE_BODY_S,
                    nk_ui_theme(ui)->paper);
    const int answer = scr_answers(ui, answers, 2u, inner);
    if (answer != 0) {
        result = action(PLAYER_UI_ACTION_ONLINE_UPDATE, 0u, PLAYER_UI_PRIMARY_NONE);
        result.choice_index = answer;
    }
    scr_question_end(ui, prompts, 3u);
    return result;
}

/* Between the bars and not on the card: the bottom bar's prompts are buttons on a touch screen. */
bool player_ui_beside_flow_card(const NkUi *ui, float x, float y) {
    NkUiRect body, card;
    if (ui == NULL || !nk_ui_element_rect(ui, FLOW_ID_BODY, &body) ||
        !(nk_ui_element_rect(ui, FLOW_ID_FRAME, &card) ||
          nk_ui_element_rect(ui, FLOW_ID_CARD, &card))) return false;
    return x >= body.x && x < body.x + body.w && y >= body.y && y < body.y + body.h &&
           !(x >= card.x && x < card.x + card.w && y >= card.y && y < card.y + card.h);
}
