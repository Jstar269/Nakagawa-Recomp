/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Remove from library (#1304): the game, what Nakagawa built for it with
   sizes, the promise about the disc image, and two boxes that stay off until
   the user ticks them: the saves, and the decrypted files and disc copy
   (#2003). Cancel holds focus first. While the removal runs, how far it is (#5531). When the
   saves could not be backed up, it asks whether to delete them anyway (#5807).

   Saves (#1883), Add to Steam (#2152) and Cheats (#2639), the title page's other
   dialogs, are here too: player_ui_screen_saves, player_ui_screen_steam and
   player_ui_screen_cheats, and Build for Android (#3956), player_ui_screen_android. */

#include "player_ui_nk.h"
#include "nk_ui_text.h"
#include "nk_ui_widgets.h"
#include "scr_shared.h"

#include <math.h>
#include <stdio.h>

/* A size, or that it is still being measured. */
static const char *remove_size(char out[32], const PlayerUiRemoveModel *model,
                               unsigned long long bytes) {
    if (model->measuring) return NK_UI_STR(REMOVE_MEASURING);
    if (model->sizes_unknown) return NK_UI_STR(WIZARD_DISC_ID_UNKNOWN);
    scr_flow_bytes(out, 32u, bytes);
    return out;
}

/* The line under a choice: its size, then what ticking it means. The size is not on the
   button, which so says the same before and after the sizes are known. */
static const char *remove_choice_note(NkUi *ui, const PlayerUiRemoveModel *model,
                                      unsigned long long bytes, const char *note) {
    char size[32];
    char text[320];
    (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SIZE_NOTE_FORMAT),
                   remove_size(size, model, bytes), note);
    return nk_ui_frame_text(ui, text);
}

/* The card while the removal runs (#5531): what goes, how far it is, and both buttons off. */
static void remove_running(NkUi *ui, const PlayerUiRemoveModel *model, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    char text[320];
    (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_RUNNING_FORMAT),
                   safe_text(model->title, NK_UI_STR(REMOVE_GAME_FALLBACK)));
    scr_flow_title(ui, text, inner);
    nk_ui_text_role(ui, FLOW_ID_LEAD, safe_text(model->progress, NK_UI_STR(REMOVE_RUNNING_START)),
                    NK_UI_TYPE_BODY, theme->paper);
    nk_ui_text_role(ui, FLOW_ID_DETAILS, NK_UI_STR(REMOVE_RUNNING_NOTE), NK_UI_TYPE_BODY_S,
                    theme->muted);
    const bool foot = scr_flow_foot(ui);
    if (foot && nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        (void)nk_ui_button(ui, PLAYER_UI_ID_REMOVE_CANCEL, NK_UI_STR(REMOVE_CANCEL),
                           NK_UI_BUTTON_DISABLED);
        (void)nk_ui_button(ui, PLAYER_UI_ID_REMOVE_CONFIRM, NK_UI_STR(REMOVE_CONFIRM),
                           NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL | NK_UI_BUTTON_DISABLED);
        nk_ui_end_container(ui);
    }
    if (foot) nk_ui_end_container(ui);
    scr_flow_end(ui, "", NULL, 0u);
}

static PlayerUiPrimaryAction remove_also(const PlayerUiRemoveModel *model, unsigned with) {
    if (model->delete_saves) with |= PLAYER_UI_REMOVE_ALSO_SAVES;
    if (model->delete_disc_copy && model->has_disc_copy && !model->files_shared) {
        with |= PLAYER_UI_REMOVE_ALSO_DISC_COPY;
    }
    return (PlayerUiPrimaryAction)with;
}

/* The saves could not be backed up before the removal (#5807): whether to delete them anyway.
   Back, the button or the press, returns to the dialog with its boxes as they were. */
static PlayerUiAction remove_no_backup(NkUi *ui, const PlayerUiRemoveModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *remove = NK_UI_STR(REMOVE_NO_BACKUP_DELETE);
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    NkUiFlowRow flow;
    float inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                                 model->logical_height > 80.0f ? model->logical_height : 800.0f,
                                 640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(REMOVE_HEADING), theme->warning);
    nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(REMOVE_NO_BACKUP_TITLE), NK_UI_TYPE_TITLE,
                    theme->paper);
    if (model->no_backup[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_DETAILS, model->no_backup, NK_UI_TYPE_BODY_S, theme->muted);
    }
    nk_ui_text_role(ui, FLOW_ID_MESSAGE, NK_UI_STR(REMOVE_NO_BACKUP_ASK), NK_UI_TYPE_BODY,
                    theme->paper);
    if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
        if (nk_ui_button(ui, PLAYER_UI_ID_REMOVE_NO_BACKUP_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
            result = action(PLAYER_UI_ACTION_REMOVE_NO_BACKUP_BACK, model->title_index,
                            PLAYER_UI_PRIMARY_NONE);
        }
        nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, remove, NK_UI_BUTTON_DANGER));
        /* It can't be undone, so it takes no press in the question's first second (#4318). */
        if (nk_ui_button(ui, PLAYER_UI_ID_REMOVE_NO_BACKUP_DELETE, remove,
                         NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL)) {
            result = action(PLAYER_UI_ACTION_REMOVE_CONFIRM, model->title_index,
                            remove_also(model, PLAYER_UI_REMOVE_WITHOUT_BACKUP));
        }
        nk_ui_flow_end(ui, &flow);
    }
    if (result.kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = action(PLAYER_UI_ACTION_REMOVE_NO_BACKUP_BACK, model->title_index,
                        PLAYER_UI_PRIMARY_NONE);
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

PlayerUiAction player_ui_screen_remove(NkUi *ui, const PlayerUiRemoveModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_CANCEL)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char text[320];
    char size[32];
    unsigned long long total = 0ull;
    size_t shown;
    if (ui == NULL || model == NULL) return result;
    if (model->no_backup != NULL && !model->removing) return remove_no_backup(ui, model);
    theme = nk_ui_theme(ui);
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                       model->logical_height > 80.0f ? model->logical_height : 800.0f, 640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_TRIANGLE, NK_UI_STR(REMOVE_HEADING), theme->warning);
    if (model->removing) {
        remove_running(ui, model, inner);
        return result;
    }
    (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_CONFIRM_FORMAT), safe_text(model->title, NK_UI_STR(REMOVE_GAME_FALLBACK)));
    scr_flow_title(ui, text, inner);
    /* Another image has this disc ID (#4415): which one leaves the library. */
    if (model->image_label != NULL && model->image_label[0] != '\0') {
        char image_text[NK_MAX_PATH + sizeof(NK_UI_STR(REMOVE_IMAGE_FORMAT))];
        NkUiTextStyle image = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
        (void)snprintf(image_text, sizeof(image_text), NK_UI_STR(REMOVE_IMAGE_FORMAT), model->image_label);
        nk_ui_text(ui, nk_ui_child_id(FLOW_ID_TITLE, 1u),
                   nk_ui_text_break_path(ui, image_text, &image, inner), &image);
    }
    shown = model->items != NULL ? model->item_count : 0u;
    if (shown > PLAYER_UI_REMOVE_ITEM_CAP) shown = PLAYER_UI_REMOVE_ITEM_CAP;
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    model->files_shared
                        ? NK_UI_STR(REMOVE_SHARED_BUILD_NOTE)
                    : shown > 0u
                        ? NK_UI_STR(REMOVE_DELETE_BUILD_NOTE)
                        : NK_UI_STR(REMOVE_NO_BUILD_NOTE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    if (shown > 0u) {
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        rows.padding_top = rows.padding_bottom = 10.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            for (size_t i = 0u; i < shown; ++i) {
                NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                total += model->items[i].bytes;
                if (nk_ui_begin_container(ui, (NkUiId)(FLOW_ID_ITEMS + (NkUiId)i), &line,
                                          NULL)) {
                    nk_ui_text_role(ui, (NkUiId)(FLOW_ID_ITEMS + 0x10u + (NkUiId)i),
                                    safe_text(model->items[i].label, NK_UI_STR(REMOVE_BUILT_FILES)),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                    nk_ui_spacer(ui, (NkUiId)(FLOW_ID_ITEMS + 0x20u + (NkUiId)i),
                                 sizing_grow(), sizing_fixed(1.0f));
                    nk_ui_text_role(ui, (NkUiId)(FLOW_ID_ITEMS + 0x30u + (NkUiId)i),
                                    nk_ui_frame_text(ui, remove_size(size, model,
                                                                     model->items[i].bytes)),
                                    NK_UI_TYPE_DATA, theme->muted);
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
    }
    /* What Remove frees: the built files listed, the imported disc copies named below, and
       the decrypted files and disc copy while their box is ticked. Saves are backed up
       before they go, so they free nothing. */
    total += model->imported_bytes;
    if (model->delete_disc_copy && model->has_disc_copy && !model->files_shared) {
        total += model->disc_copy_bytes;
    }
    if (!model->sizes_unknown && (shown > 0u || total > 0ull)) {
        /* The line keeps its place while the sizes are measured, so nothing moves. */
        scr_flow_bytes(size, sizeof(size), total);
        if (model->measuring) (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(REMOVE_MEASURING));
        else (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_FREED_SPACE_FORMAT), size);
        nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_LABEL_S,
                        theme->warning);
    }
    /* A warning only when a disc image goes: the ticked copy, or an imported disc listed below. */
    bool deletes_disc = model->delete_disc_copy && model->has_disc_copy && !model->files_shared;
    for (size_t i = 0; i < sizeof(model->imported_discs) / sizeof(model->imported_discs[0]); i++) {
        if (model->imported_discs[i] && *model->imported_discs[i]) deletes_disc = true;
    }
    nk_ui_text_role(ui, FLOW_ID_DETAILS,
                    deletes_disc ? NK_UI_STR(REMOVE_DISC_DELETED)
                                 : FLOW_MARK_CHECK NK_UI_STR(REMOVE_DISC_UNTOUCHED),
                    NK_UI_TYPE_BODY_S, deletes_disc ? theme->warning : theme->ready);
    for (size_t i = 0; i < sizeof(model->imported_discs) / sizeof(model->imported_discs[0]); i++) {
        if (!model->imported_discs[i] || !*model->imported_discs[i]) continue;
        NkUiTextStyle disc = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
        snprintf(text, sizeof(text), NK_UI_STR(REMOVE_IMPORTED_DISC_FORMAT), model->imported_discs[i]);
        nk_ui_text(ui, (NkUiId)(FLOW_ID_ITEMS + 0x40u + (NkUiId)i),
                   nk_ui_text_break(ui, text, &disc, inner), &disc);
    }
    if (model->has_saves) {
        (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_INCLUDE_SAVES_FORMAT),
                       model->delete_saves ? FLOW_MARK_CHECK : "");
        if (scr_choice_button(ui, PLAYER_UI_ID_REMOVE_SAVES, text, inner, 0u)) {
            result = action(PLAYER_UI_ACTION_REMOVE_TOGGLE_SAVES, model->title_index,
                            PLAYER_UI_PRIMARY_NONE);
        }
        nk_ui_text_role(ui, FLOW_ID_MESSAGE,
                        remove_choice_note(ui, model, model->saves_bytes,
                                           model->delete_saves
                                               ? NK_UI_STR(REMOVE_DELETE_SAVES_NOTE)
                                               : NK_UI_STR(REMOVE_KEEP_SAVES_NOTE)),
                        NK_UI_TYPE_BODY_S, model->delete_saves ? theme->error : theme->muted);
    } else if (!model->files_shared) {
        nk_ui_text_role(ui, FLOW_ID_MESSAGE, NK_UI_STR(REMOVE_NO_SAVES_NOTE), NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    if (model->has_disc_copy && !model->files_shared) {
        (void)snprintf(text, sizeof(text),
                       NK_UI_STR(REMOVE_INCLUDE_DISC_COPY_FORMAT),
                       model->delete_disc_copy ? FLOW_MARK_CHECK : "");
        if (scr_choice_button(ui, PLAYER_UI_ID_REMOVE_DISC_COPY, text, inner, 0u)) {
            result = action(PLAYER_UI_ACTION_REMOVE_TOGGLE_DISC_COPY, model->title_index,
                            PLAYER_UI_PRIMARY_NONE);
        }
        nk_ui_text_role(ui, FLOW_ID_NOTICE,
                        remove_choice_note(ui, model, model->disc_copy_bytes,
                                           model->delete_disc_copy
                                               ? NK_UI_STR(REMOVE_DELETE_DISC_COPY_NOTE)
                                               : NK_UI_STR(REMOVE_KEEP_DISC_COPY_NOTE)),
                        NK_UI_TYPE_BODY_S,
                        model->delete_disc_copy ? theme->error : theme->muted);
    }
    if (model->wait != NULL) {
        nk_ui_text_role(ui, nk_ui_child_id(FLOW_ID_ACTIONS, 1u), model->wait, NK_UI_TYPE_BODY_S,
                        theme->warning);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_REMOVE_CANCEL, NK_UI_STR(REMOVE_CANCEL), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index,
                                PLAYER_UI_PRIMARY_NONE);
            }
            if (nk_ui_button(ui, PLAYER_UI_ID_REMOVE_CONFIRM, NK_UI_STR(REMOVE_CONFIRM),
                             NK_UI_BUTTON_DANGER | NK_UI_BUTTON_FINAL |
                                 (model->wait != NULL ? NK_UI_BUTTON_DISABLED : 0u))) {
                result = action(PLAYER_UI_ACTION_REMOVE_CONFIRM, model->title_index,
                                remove_also(model, 0u));
            }
            nk_ui_end_container(ui);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    scr_question_end(ui, prompts, 3u);
    return result;
}

/* The card while saves are copied: what is copied, how far it is, and Cancel, which Back answers
   too. */
static void saves_copying(NkUi *ui, const PlayerUiSavesModel *model, float inner,
                              PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    const bool copying = model->copy_percent >= 0;
    char percent[16];
    nk_ui_text_role(ui, FLOW_ID_MESSAGE,
                    model->copy_stopping ? NK_UI_STR(TITLE_SAVES_MOVE_CANCELLING)
                                             : NK_UI_STR(TITLE_SAVES_MOVE_HEADING),
                    NK_UI_TYPE_BODY, theme->paper);
    if (model->copy_name != NULL && model->copy_name[0] != '\0')
        nk_ui_text_role(ui, FLOW_ID_DETAILS, model->copy_name, NK_UI_TYPE_BODY_S, theme->muted);
    if (copying) {
        (void)snprintf(percent, sizeof(percent), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT),
                       model->copy_percent);
        nk_ui_text_role(ui, FLOW_ID_TOTAL, nk_ui_frame_text(ui, percent), NK_UI_TYPE_DATA,
                        theme->paper);
    }
    nk_ui_progress_bar(ui, FLOW_ID_BAR, inner,
                       copying ? (float)model->copy_percent / 100.0f : -1.0f, model->now_s);
    if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
        if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_CANCEL, NK_UI_STR(REMOVE_CANCEL),
                         model->copy_stopping ? NK_UI_BUTTON_DISABLED : 0u)) {
            *result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                             (PlayerUiPrimaryAction)PLAYER_UI_SAVES_CANCEL);
        }
        nk_ui_end_container(ui);
    }
    if (result->kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        *result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                         (PlayerUiPrimaryAction)PLAYER_UI_SAVES_CANCEL);
    }
}

/* Saves (#1883): what the title's saves are, Back up saves, Add a save and Open
   save folder, the backups a page at a time with a Restore on each, and the
   question Restore and a replacing Add ask first, which holds the card until it
   is answered (Cancel holds its focus). A game that runs keeps every change off.
   On a READY shared stick (#2744) it lists the game's saves there and asks before
   adding a save whose name is not the game's. A save the last run could not use
   has Set this save aside, which asks first (#4850). */
PlayerUiAction player_ui_screen_saves(NkUi *ui, const PlayerUiSavesModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    char text[320];
    char size[32];
    size_t shown;
    size_t reach;
    bool explained;
    bool blocked;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    explained = model->blocked != NULL && model->blocked[0] != '\0';
    blocked = explained || model->unusable;
    shown = model->rows != NULL ? model->row_count : 0u;
    if (shown > PLAYER_UI_SAVES_ROW_CAP) shown = PLAYER_UI_SAVES_ROW_CAP;
    /* The pages reach only the backups listed: Older stops at the last of them. */
    reach = model->listed != 0u && model->listed < model->total ? model->listed : model->total;
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                           model->logical_height > 80.0f ? model->logical_height : 800.0f,
                           640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(REMOVE_SAVES_HEADING), theme->accent_dark);
    scr_flow_title(ui, safe_text(model->title, NK_UI_STR(REMOVE_SAVES_GAME_FALLBACK)), inner);
    if (model->saves_part_unread) {
        (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(REMOVE_SAVES_PART_UNREAD));
    } else if (model->has_saves) {
        scr_flow_bytes(size, sizeof(size), model->saves_bytes);
        (void)snprintf(text, sizeof(text),
                       NK_UI_STR(REMOVE_SAVES_USAGE_FORMAT),
                       size);
    } else {
        (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_EMPTY_FORMAT),
                       model->saves_unsure ? NK_UI_STR(REMOVE_SAVES_EMPTY_UNSURE)
                                           : NK_UI_STR(REMOVE_SAVES_EMPTY));
    }
    /* With a problem reading them, or saves that can't be used, the line below says so: that is
       not "no saves". */
    if (!model->unusable && !model->reading && (model->has_saves || model->saves_part_unread ||
                             model->units_problem == NULL || model->units_problem[0] == '\0')) {
        nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    if (explained) {
        nk_ui_text_role(ui, FLOW_ID_NOTICE, model->blocked, NK_UI_TYPE_BODY_S, theme->warning);
    }
    const bool copying = model->ask == PLAYER_UI_SAVES_ASK_COPYING;
    if (copying || (model->ask != PLAYER_UI_SAVES_ASK_NONE && !blocked)) {
        const char *confirm = NK_UI_STR(REMOVE_SAVES_REPLACE);
        const char *note = NK_UI_STR(REMOVE_SAVES_REPLACE_NOTE);
        uint32_t style = NK_UI_BUTTON_DANGER;
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        if (model->ask == PLAYER_UI_SAVES_COPYING) {
            saves_copying(ui, model, inner, &result);
            scr_flow_end(ui, "", prompts, 3u);
            return result;
        }
        if (model->ask == PLAYER_UI_SAVES_ASK_RESTORE) {
            const char *when = model->ask_row < shown
                ? safe_text(model->rows[model->ask_row].when, NK_UI_STR(REMOVE_SAVES_BACKUP_FALLBACK))
                : NK_UI_STR(REMOVE_SAVES_BACKUP_FALLBACK);
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_RESTORE_FORMAT), when);
            confirm = NK_UI_STR(REMOVE_SAVES_RESTORE);
            note = NK_UI_STR(REMOVE_SAVES_RESTORE_NOTE);
            style = NK_UI_BUTTON_PRIMARY;
        } else if (model->ask == PLAYER_UI_SAVES_ASK_BRING_IN) {
            if (model->bring_in_question != NULL && model->bring_in_question[0] != '\0')
                (void)snprintf(text, sizeof(text), "%s", model->bring_in_question);
            else
                (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_BRING_IN_ASK),
                               safe_text(model->bring_in_name, ""));
            confirm = NK_UI_STR(REMOVE_SAVES_BRING_IN);
            note = model->bring_in_note;
            style = NK_UI_BUTTON_PRIMARY;
        } else if (model->ask == PLAYER_UI_SAVES_ASK_OTHER_NAME) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_OTHER_NAME_FORMAT),
                           safe_text(model->ask_name, NK_UI_STR(REMOVE_SAVES_OTHER_NAME_FALLBACK)));
            confirm = NK_UI_STR(REMOVE_SAVES_OTHER_NAME_ADD);
            note = NK_UI_STR(REMOVE_SAVES_OTHER_NAME_NOTE);
            style = NK_UI_BUTTON_PRIMARY;
        } else if (model->ask == PLAYER_UI_SAVES_ASK_ASIDE) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_ASIDE_ASK_FORMAT),
                           safe_text(model->ask_name, ""));
            confirm = NK_UI_STR(REMOVE_SAVES_ASIDE_CONFIRM);
            note = NK_UI_STR(REMOVE_SAVES_ASIDE_ASK_NOTE);
            style = NK_UI_BUTTON_PRIMARY;
        } else if (copying) {
            (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(REMOVE_SAVES_COPYING));
            note = NK_UI_STR(REMOVE_SAVES_COPYING_NOTE);
        } else {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_REPLACE_FORMAT),
                           safe_text(model->ask_name, NK_UI_STR(REMOVE_SAVES_REPLACE_FALLBACK)));
        }
        nk_ui_text_role(ui, FLOW_ID_MESSAGE, nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_DETAILS, note, NK_UI_TYPE_BODY_S, theme->muted);
        if (copying && model->copy_preparing) {
            if (model->copy_percent > 0) {
                (void)snprintf(text, sizeof(text), NK_UI_STR(SETTINGS_LEVEL_PERCENT_FORMAT),
                               model->copy_percent);
                nk_ui_text_role(ui, FLOW_ID_TOTAL, nk_ui_frame_text(ui, text), NK_UI_TYPE_DATA,
                                theme->paper);
            }
            nk_ui_progress_bar(ui, FLOW_ID_BAR, inner,
                               model->copy_percent > 0 ? (float)model->copy_percent / 100.0f : -1.0f,
                               model->now_s);
        }
        if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
            if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_CANCEL,
                             copying ? NK_UI_STR(REMOVE_SAVES_COPY_STOP) : NK_UI_STR(REMOVE_CANCEL), 0u)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_CANCEL);
            }
            if (!copying && nk_ui_button(ui, PLAYER_UI_ID_SAVES_CONFIRM, confirm, style)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_CONFIRM);
            }
            nk_ui_end_container(ui);
        }
        /* Back (B or Esc) answers the question with Cancel and keeps the card:
           player_ui_nk.c gives Back to the screen while a question is up. */
        if (result.kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
            result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                            (PlayerUiPrimaryAction)PLAYER_UI_SAVES_CANCEL);
        }
        scr_flow_end(ui, "", prompts, 3u);
        return result;
    }
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        NkUiFlowRow flow;
        uint32_t change = blocked ? NK_UI_BUTTON_DISABLED : 0u;
        uint32_t back_up = model->has_saves && !blocked ? NK_UI_BUTTON_PRIMARY
                                                        : NK_UI_BUTTON_DISABLED;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            if (model->bring_in_name != NULL) {
                const char *label = NK_UI_STR(REMOVE_SAVES_BRING_IN);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, change));
                if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_BRING_IN, label, change)) {
                    result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_SAVES_BRING_IN);
                }
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_SAVES_BACK_UP), back_up));
            if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_BACK_UP, NK_UI_STR(REMOVE_SAVES_BACK_UP), back_up)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_BACK_UP);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_SAVES_ADD), change));
            if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_ADD, NK_UI_STR(REMOVE_SAVES_ADD), change)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_ADD);
            }
            /* Android keeps saves in app-private storage: a copy goes out instead (#4495). */
            if (model->host == NK_HOST_ANDROID) {
                const char *label = NK_UI_STR(REMOVE_SAVES_COPY_OUT);
                uint32_t copy_out = model->has_saves && !blocked ? 0u : NK_UI_BUTTON_DISABLED;
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, copy_out));
                if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_COPY_OUT, label, copy_out)) {
                    result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_SAVES_COPY_OUT);
                }
            } else {
                const char *label = NK_UI_STR(REMOVE_SAVES_OPEN_FOLDER);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_OPEN_FOLDER, label, 0u)) {
                    result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_SAVES_OPEN_FOLDER);
                }
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_SAVES_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index,
                                PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
    }
    if (model->bring_in_problem != NULL && model->bring_in_problem[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_DETAILS, model->bring_in_problem, NK_UI_TYPE_BODY_S, theme->warning);
    }
    /* The saves the last run could not use, each with its own button. */
    if (model->refused != NULL && model->refused_count > 0u) {
        const size_t refused = model->refused_count < PLAYER_UI_SAVES_UNIT_CAP
                                   ? model->refused_count : PLAYER_UI_SAVES_UNIT_CAP;
        nk_ui_text_role(ui, FLOW_ID_ASIDE,
                        refused + model->refused_more == 1u
                            ? NK_UI_STR(REMOVE_SAVES_ASIDE_NOTE)
                            : NK_UI_STR(REMOVE_SAVES_ASIDE_NOTE_MANY),
                        NK_UI_TYPE_BODY_S, theme->warning);
        for (size_t i = 0u; i < refused; ++i) {
            const NkUiId row = FLOW_ID_ASIDE + 4u * (NkUiId)(i + 1u);
            NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                          NK_UI_SPACE_3);
            line.align_y = NK_UI_ALIGN_CENTER;
            if (nk_ui_begin_container(ui, row, &line, NULL)) {
                nk_ui_text_role(ui, row + 1u, safe_text(model->refused[i], ""),
                                NK_UI_TYPE_BODY_S, theme->paper);
                nk_ui_spacer(ui, row + 2u, sizing_grow(), sizing_fixed(1.0f));
                if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_SAVES_ASIDE_BASE + (NkUiId)i),
                                 NK_UI_STR(REMOVE_SAVES_ASIDE),
                                 NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                     (blocked ? NK_UI_BUTTON_DISABLED : 0u))) {
                    result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                    (PlayerUiPrimaryAction)(PLAYER_UI_SAVES_ASIDE_BASE + (int)i));
                }
                nk_ui_end_container(ui);
            }
        }
        if (model->refused_more > 0u) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_UNITS_MORE_FORMAT),
                           (unsigned long)model->refused_more);
            nk_ui_text_role(ui, FLOW_ID_ASIDE + 1u, nk_ui_frame_text(ui, text),
                            NK_UI_TYPE_BODY_S, theme->muted);
        }
    }
    /* A READY shared stick: the game's saves there, then how many belong to no game. */
    if (model->units != NULL) {
        size_t units = model->unit_count < PLAYER_UI_SAVES_UNIT_CAP ? model->unit_count
                                                                    : PLAYER_UI_SAVES_UNIT_CAP;
        for (size_t i = 0u; i < units; ++i) {
            nk_ui_text_role(ui, FLOW_ID_LOG + (NkUiId)i, safe_text(model->units[i], ""),
                            NK_UI_TYPE_BODY_S, theme->paper);
        }
        if (model->units_more > 0u) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_UNITS_MORE_FORMAT),
                           (unsigned long)model->units_more);
            nk_ui_text_role(ui, FLOW_ID_LOG + (NkUiId)PLAYER_UI_SAVES_UNIT_CAP,
                            nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY_S, theme->muted);
        }
    }
    /* The game's kept copies, under a short heading. */
    if (model->kept != NULL && model->kept_count + model->kept_more > 0u) {
        size_t kept = model->kept_count < PLAYER_UI_SAVES_UNIT_CAP ? model->kept_count
                                                                   : PLAYER_UI_SAVES_UNIT_CAP;
        const NkUiId first = FLOW_ID_LOG + (NkUiId)PLAYER_UI_SAVES_UNIT_CAP + 1u;
        nk_ui_text_role(ui, first, NK_UI_STR(REMOVE_SAVES_KEPT_HEADING), NK_UI_TYPE_LABEL_S,
                        theme->muted);
        for (size_t i = 0u; i < kept; ++i) {
            nk_ui_text_role(ui, first + 1u + (NkUiId)i, safe_text(model->kept[i], ""),
                            NK_UI_TYPE_BODY_S, theme->paper);
        }
        if (model->kept_more > 0u) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_UNITS_MORE_FORMAT),
                           (unsigned long)model->kept_more);
            nk_ui_text_role(ui, first + 1u + (NkUiId)PLAYER_UI_SAVES_UNIT_CAP,
                            nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY_S, theme->muted);
        }
    }
    if (model->units_note != NULL && model->units_note[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 1u, model->units_note, NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    if (model->stick_usage != NULL && model->stick_usage[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 3u, model->stick_usage, NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    if (model->stick_low != NULL && model->stick_low[0] != '\0') {
        NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 4u,
                        nk_ui_text_break(ui, model->stick_low, &body, inner), NK_UI_TYPE_BODY_S,
                        theme->warning);
    }
    if (model->units_problem != NULL && model->units_problem[0] != '\0') {
        NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->warning);
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 2u, nk_ui_text_break(ui, model->units_problem, &body, inner),
                        NK_UI_TYPE_BODY_S, theme->warning);
    }
    if (model->status != NULL && model->status[0] != '\0') {
        const uint32_t color = note_rgba(theme, model->status_kind);
        NkUiTextStyle status = nk_ui_type(NK_UI_TYPE_BODY_S, color);
        nk_ui_text_role(ui, FLOW_ID_STATUS, nk_ui_text_break(ui, model->status, &status, inner),
                        NK_UI_TYPE_BODY_S, color);
    }
    if (model->reading) {
        /* Whether there are backups is not known yet. */
    } else if (model->total == 0u) {
        if (!model->backups_unread)
            nk_ui_text_role(ui, FLOW_ID_TOTAL, NK_UI_STR(REMOVE_SAVES_NO_BACKUPS),
                            NK_UI_TYPE_LABEL_S, theme->muted);
    } else {
        if (shown > 0u) {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_BACKUPS_PAGE_FORMAT),
                           (unsigned long)(model->first_row + 1u),
                           (unsigned long)(model->first_row + shown),
                           (unsigned long)model->total);
            if (reach < model->total) {
                size_t used = strlen(text);
                (void)snprintf(text + used, sizeof(text) - used, NK_UI_STR(REMOVE_SAVES_BACKUPS_LIMIT_FORMAT),
                               (unsigned long)reach);
            }
        } else {
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_BACKUPS_COUNT_FORMAT), (unsigned long)model->total);
        }
        nk_ui_text_role(ui, FLOW_ID_TOTAL, text, NK_UI_TYPE_LABEL_S,
                        theme->muted);
    }
    if (!model->reading && model->backups_unread) {
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 5u, NK_UI_STR(REMOVE_SAVES_BACKUPS_UNREAD), NK_UI_TYPE_BODY_S,
                        theme->warning);
    }
    if (shown > 0u) {
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        rows.padding_top = rows.padding_bottom = 8.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            for (size_t i = 0u; i < shown; ++i) {
                NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(),
                                              NK_UI_SPACE_3);
                line.align_y = NK_UI_ALIGN_CENTER;
                if (inner < 560 * nk_ui_text_scale(ui)) {
                    line.direction = NK_UI_LAYOUT_COLUMN;
                    line.align_y = NK_UI_ALIGN_START;
                    line.gap = NK_UI_SPACE_1;
                }
                if (nk_ui_begin_container(ui, (NkUiId)(FLOW_ID_ITEMS + (NkUiId)i), &line,
                                          NULL)) {
                    nk_ui_text_role(ui, (NkUiId)(FLOW_ID_ITEMS + 0x10u + (NkUiId)i),
                                    safe_text(model->rows[i].when, NK_UI_STR(REMOVE_SAVES_BACKUP_ROW_FALLBACK)),
                                    NK_UI_TYPE_BODY_S, theme->paper);
                    nk_ui_text_role(ui, (NkUiId)(FLOW_ID_ITEMS + 0x20u + (NkUiId)i),
                                    safe_text(model->rows[i].detail, ""), NK_UI_TYPE_DATA,
                                    theme->muted);
                    nk_ui_spacer(ui, (NkUiId)(FLOW_ID_ITEMS + 0x30u + (NkUiId)i),
                                 sizing_grow(), sizing_fixed(1.0f));
                    if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_SAVES_RESTORE_BASE + (NkUiId)i),
                                     NK_UI_STR(REMOVE_SAVES_RESTORE), NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                                    (blocked ? NK_UI_BUTTON_DISABLED : 0u))) {
                        result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                        (PlayerUiPrimaryAction)(PLAYER_UI_SAVES_RESTORE_BASE +
                                                                (int)i));
                    }
                    access_row(ui, (NkUiId)(PLAYER_UI_ID_SAVES_RESTORE_BASE + (NkUiId)i),
                               safe_text(model->rows[i].when, NK_UI_STR(REMOVE_SAVES_BACKUP_ROW_FALLBACK)),
                               model->rows[i].detail, NK_UI_STR(REMOVE_SAVES_RESTORE));
                    nk_ui_end_container(ui);
                }
            }
            nk_ui_end_container(ui);
        }
    }
    if (model->first_row > 0u || model->first_row + shown < reach) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, FLOW_ID_REPORT_ROW, &row, NULL)) {
            if (model->first_row > 0u &&
                nk_ui_button(ui, PLAYER_UI_ID_SAVES_NEWER, NK_UI_STR(REMOVE_SAVES_NEWER),
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_NEWER);
            }
            if (model->first_row + shown < reach &&
                nk_ui_button(ui, PLAYER_UI_ID_SAVES_OLDER, NK_UI_STR(REMOVE_SAVES_OLDER),
                             NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT)) {
                result = action(PLAYER_UI_ACTION_SAVES, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_SAVES_OLDER);
            }
            nk_ui_end_container(ui);
        }
    }
    /* A Back given to the screen after its question closed (a game started)
       still closes the card, as the Back button does. */
    if (result.kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

/* Add to Steam (#2152): what the shortcut starts and what Nakagawa changes, the account when
   Steam has several, then Add to Steam and Back, and what the last add did. Add to Steam
   holds focus first: it only adds, after a backup. */
PlayerUiAction player_ui_screen_steam(NkUi *ui, const PlayerUiSteamModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    bool blocked;
    size_t accounts;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    blocked = model->blocked != NULL && model->blocked[0] != '\0';
    accounts = model->accounts != NULL ? model->account_count : 0u;
    if (accounts > PLAYER_UI_STEAM_ACCOUNT_CAP) accounts = PLAYER_UI_STEAM_ACCOUNT_CAP;
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                           model->logical_height > 80.0f ? model->logical_height : 800.0f,
                           640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(REMOVE_STEAM_ADD), theme->accent_dark);
    scr_flow_title(ui, safe_text(model->title, NK_UI_STR(REMOVE_SAVES_GAME_FALLBACK)), inner);
    nk_ui_text_role(ui, FLOW_ID_LEAD,
                    NK_UI_STR(REMOVE_STEAM_ADD_NOTE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    if (blocked) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        nk_ui_text_role(ui, FLOW_ID_NOTICE, model->blocked, NK_UI_TYPE_BODY_S, theme->warning);
        if (scr_flow_foot(ui)) {
            if (nk_ui_begin_container(ui, FLOW_ID_ACTIONS, &row, NULL)) {
                if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                    result = action(PLAYER_UI_ACTION_BACK, model->title_index,
                                    PLAYER_UI_PRIMARY_NONE);
                }
                nk_ui_end_container(ui);
            }
            nk_ui_end_container(ui); /* the foot */
        }
        scr_flow_end(ui, "", prompts, 3u);
        return result;
    }
    {
        /* What the shortcut starts, and the account it goes to. */
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        rows.padding_top = rows.padding_bottom = 8.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            nk_ui_text_role(ui, FLOW_ID_ITEMS, NK_UI_STR(REMOVE_STEAM_STARTS), NK_UI_TYPE_LABEL_S,
                            theme->muted);
            /* A folder in the command can be wider than the box: it breaks across lines. */
            NkUiTextStyle command = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
            command.wrap = true;
            nk_ui_text(ui, FLOW_ID_ITEMS + 1u,
                       nk_ui_text_break(ui, safe_text(model->command, ""), &command,
                                        inner - rows.padding_left - rows.padding_right), &command);
            if (accounts == 1u) {
                nk_ui_text_role(ui, FLOW_ID_ITEMS + 2u, NK_UI_STR(REMOVE_STEAM_ACCOUNT),
                                NK_UI_TYPE_LABEL_S, theme->muted);
                nk_ui_text_role(ui, FLOW_ID_ITEMS + 3u, safe_text(model->accounts[0], ""),
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_end_container(ui);
        }
    }
    if (accounts > 1u) {
        /* Several accounts have signed in on this PC: the user picks one. The chosen one
           says Chosen, so colour is not the only sign. */
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        NkUiFlowRow flow;
        nk_ui_text_role(ui, FLOW_ID_TOTAL, NK_UI_STR(REMOVE_STEAM_CHOOSE_ACCOUNT),
                        NK_UI_TYPE_LABEL_S, theme->muted);
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_REPORT_ROW, &row, inner)) {
            for (size_t i = 0u; i < accounts; ++i) {
                char label[96];
                uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                 (i == model->chosen ? NK_UI_BUTTON_PRIMARY : 0u);
                (void)snprintf(label, sizeof(label), NK_UI_STR(REMOVE_STEAM_ACCOUNT_LABEL_FORMAT),
                               i == model->chosen ? NK_UI_STR(REMOVE_STEAM_CHOSEN_PREFIX) : "",
                               safe_text(model->accounts[i], NK_UI_STR(REMOVE_STEAM_ACCOUNT)));
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, flags));
                if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_STEAM_ACCOUNT_BASE + (NkUiId)i),
                                 nk_ui_frame_text(ui, label), flags)) {
                    result = action(PLAYER_UI_ACTION_STEAM, model->title_index,
                                    (PlayerUiPrimaryAction)(PLAYER_UI_STEAM_ACCOUNT_BASE +
                                                            (int)i));
                }
            }
            nk_ui_flow_end(ui, &flow);
        }
    }
    nk_ui_text_role(ui, FLOW_ID_DETAILS,
                    model->portable
                        ? NK_UI_STR(REMOVE_STEAM_PORTABLE_NOTE)
                        : NK_UI_STR(REMOVE_STEAM_EXIT_NOTE),
                    NK_UI_TYPE_BODY_S, theme->muted);
    if (model->achievements) {
        nk_ui_text_role(ui, FLOW_ID_NOTICE, NK_UI_STR(REMOVE_STEAM_ACHIEVEMENTS_NOTE),
                        NK_UI_TYPE_BODY_S, theme->warning);
    }
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        NkUiFlowRow flow;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow,
                            nk_ui_button_width(ui, NK_UI_STR(REMOVE_STEAM_ADD), NK_UI_BUTTON_PRIMARY));
            if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ADD, NK_UI_STR(REMOVE_STEAM_ADD),
                             NK_UI_BUTTON_PRIMARY)) {
                result = action(PLAYER_UI_ACTION_STEAM, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_STEAM_ADD);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(STEAM_ART_FIND), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_FIND_ART, NK_UI_STR(STEAM_ART_FIND), 0u)) {
                result = action(PLAYER_UI_ACTION_STEAM, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_STEAM_FIND_ART);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index,
                                PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        /* What the last add did, under the button that did it. */
        if (model->status != NULL && model->status[0] != '\0') {
            const NkUiTextStyle status = nk_ui_type(NK_UI_TYPE_BODY_S,
                                                    note_rgba(theme, model->status_kind));
            nk_ui_text(ui, FLOW_ID_STATUS, nk_ui_text_break(ui, model->status, &status, inner),
                       &status);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

/* Find artwork (#2810): one stage of the page at a time. */
static const struct {
    NkSteamGridSlot slot;
    const char *label;
} k_steam_art_kinds[PLAYER_UI_STEAM_ART_KINDS] = {
    {NK_STEAM_GRID_SLOT_PORTRAIT, NK_UI_STR(STEAM_ART_KIND_PORTRAIT)},
    {NK_STEAM_GRID_SLOT_WIDE, NK_UI_STR(STEAM_ART_KIND_WIDE)},
    {NK_STEAM_GRID_SLOT_HERO, NK_UI_STR(STEAM_ART_KIND_HERO)},
    {NK_STEAM_GRID_SLOT_LOGO, NK_UI_STR(STEAM_ART_KIND_LOGO)},
    {NK_STEAM_GRID_SLOT_ICON, NK_UI_STR(STEAM_ART_KIND_ICON)}
};

NkSteamGridSlot player_ui_steam_art_kind(size_t place) {
    return k_steam_art_kinds[place < PLAYER_UI_STEAM_ART_KINDS ? place : 0u].slot;
}

NkUiId player_ui_steam_art_focus(const NkSteamArtPage *page, bool ask_replace) {
    if (page == NULL || page->wanted != NK_STEAM_ART_WORK_NONE ||
        (page->busy != NK_STEAM_ART_WORK_NONE && !page->cancel)) return PLAYER_UI_ID_STEAM_ART_BACK;
    switch (page->stage) {
    case NK_STEAM_ART_STAGE_GAMES:
        return (NkUiId)(PLAYER_UI_ID_STEAM_ART_ROW_BASE + (NkUiId)page->game);
    case NK_STEAM_ART_STAGE_PICTURES:
        return (NkUiId)(PLAYER_UI_ID_STEAM_ART_ROW_BASE + (NkUiId)page->picture);
    case NK_STEAM_ART_STAGE_PICTURE:
        return ask_replace ? PLAYER_UI_ID_STEAM_ART_KEEP : PLAYER_UI_ID_STEAM_ART_USE_PICTURE;
    case NK_STEAM_ART_STAGE_ASK: break;
    }
    return PLAYER_UI_ID_STEAM_ART_SEARCH;
}

static PlayerUiAction steam_art_op(const PlayerUiSteamArtModel *model, unsigned op) {
    return action(PLAYER_UI_ACTION_STEAM_ART, model->title_index, (PlayerUiPrimaryAction)op);
}

/* The text Search sends, whole, and the kind of picture. */
static void steam_art_ask(NkUi *ui, const PlayerUiSteamArtModel *model, float inner,
                          PlayerUiAction *result) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkSteamArtPage *page = model->page;
    const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 6.0f);
    NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    NkUiFlowRow flow;
    rows.padding_top = rows.padding_bottom = 8.0f;
    rows.padding_left = rows.padding_right = 14.0f;
    if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
        nk_ui_text_role(ui, FLOW_ID_ITEMS, NK_UI_STR(STEAM_ART_TEXT),
                        NK_UI_TYPE_LABEL_S, theme->muted);
        nk_ui_text_role(ui, FLOW_ID_ITEMS + 1u,
                        nk_ui_text_break(ui, safe_text(page->text, ""), &body, inner - 28.0f),
                        NK_UI_TYPE_BODY, theme->paper);
        nk_ui_text_role(ui, FLOW_ID_ITEMS + 2u, NK_UI_STR(STEAM_ART_TEXT_HINT),
                        NK_UI_TYPE_CAPTION, theme->muted);
        nk_ui_end_container(ui);
    }
    if (nk_ui_flow_begin(ui, &flow, FLOW_ID_REPORT_ROW, &row, inner)) {
        static const struct {
            NkUiId id;
            const char *label;
            unsigned op;
        } k_texts[] = {
            {PLAYER_UI_ID_STEAM_ART_TEXT, NK_UI_STR(STEAM_ART_CHANGE),
             PLAYER_UI_STEAM_ART_EDIT_TEXT},
            {PLAYER_UI_ID_STEAM_ART_USE_TITLE, NK_UI_STR(STEAM_ART_USE_TITLE),
             PLAYER_UI_STEAM_ART_USE_TITLE},
            {PLAYER_UI_ID_STEAM_ART_USE_DISC_ID, NK_UI_STR(STEAM_ART_USE_DISC_ID),
             PLAYER_UI_STEAM_ART_USE_DISC_ID}
        };
        for (size_t i = 0u; i < sizeof(k_texts) / sizeof(k_texts[0]); ++i) {
            const uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT;
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, k_texts[i].label, flags));
            if (nk_ui_button(ui, k_texts[i].id, k_texts[i].label, flags)) {
                *result = steam_art_op(model, k_texts[i].op);
            }
        }
        nk_ui_flow_end(ui, &flow);
    }
    nk_ui_text_role(ui, FLOW_ID_TOTAL, NK_UI_STR(STEAM_ART_KIND),
                    NK_UI_TYPE_LABEL_S, theme->muted);
    if (nk_ui_flow_begin(ui, &flow, FLOW_ID_DETAILS, &row, inner)) {
        for (size_t i = 0u; i < PLAYER_UI_STEAM_ART_KINDS; ++i) {
            const bool chosen = k_steam_art_kinds[i].slot == page->slot;
            const uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT |
                                   (chosen ? NK_UI_BUTTON_PRIMARY : 0u);
            char label[64];
            (void)snprintf(label, sizeof(label), "%s%s",
                           chosen ? NK_UI_STR(REMOVE_STEAM_CHOSEN_PREFIX) : "",
                           k_steam_art_kinds[i].label);
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, flags));
            if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_STEAM_ART_KIND_BASE + (NkUiId)i),
                             nk_ui_frame_text(ui, label), flags)) {
                *result = steam_art_op(model, PLAYER_UI_STEAM_ART_KIND_BASE + (unsigned)i);
            }
        }
        nk_ui_flow_end(ui, &flow);
    }
}

/* The games or the pictures found, one button a row. The card scrolls when they do not fit. */
static void steam_art_rows(NkUi *ui, const PlayerUiSteamArtModel *model, float inner,
                           PlayerUiAction *result) {
    const NkSteamArtPage *page = model->page;
    const bool games = page->stage == NK_STEAM_ART_STAGE_GAMES;
    const size_t count = games ? page->game_count : page->picture_count;
    NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 6.0f);
    if (!nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, NULL)) return;
    for (size_t i = 0u; i < count; ++i) {
        const uint32_t flags = NK_UI_BUTTON_SMALL | NK_UI_BUTTON_NOT_DEFAULT;
        NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_BODY_S, nk_ui_theme(ui)->paper);
        char label[NK_STEAM_ART_TEXT_MAX + 48u];
        style.wrap = false;
        if (games && page->games[i].year > 0) {
            (void)snprintf(label, sizeof(label), NK_UI_STR(STEAM_ART_GAME_YEAR_FORMAT),
                           page->games[i].name, page->games[i].year);
        } else if (games) {
            (void)snprintf(label, sizeof(label), "%s", page->games[i].name);
        } else if (page->pictures[i].author[0] != '\0') {
            (void)snprintf(label, sizeof(label), NK_UI_STR(STEAM_ART_PICTURE_BY_FORMAT),
                           (unsigned)(i + 1u), (unsigned)page->pictures[i].width,
                           (unsigned)page->pictures[i].height, page->pictures[i].author);
        } else {
            (void)snprintf(label, sizeof(label), NK_UI_STR(STEAM_ART_PICTURE_FORMAT),
                           (unsigned)(i + 1u), (unsigned)page->pictures[i].width,
                           (unsigned)page->pictures[i].height);
        }
        if (nk_ui_button(ui, (NkUiId)(PLAYER_UI_ID_STEAM_ART_ROW_BASE + (NkUiId)i),
                         nk_ui_text_clamp(ui, label, &style, inner - 64.0f, 1), flags)) {
            *result = steam_art_op(model, (games ? PLAYER_UI_STEAM_ART_GAME_BASE
                                                 : PLAYER_UI_STEAM_ART_PICTURE_BASE) +
                                              (unsigned)i);
        }
    }
    nk_ui_end_container(ui);
}

/* The picked picture, whole, with its real size and its author. */
static void steam_art_picture(NkUi *ui, const PlayerUiSteamArtModel *model) {
    const NkSteamArtPage *page = model->page;
    const NkUiTheme *theme = nk_ui_theme(ui);
    const char *author = page->picture < page->picture_count
                             ? page->pictures[page->picture].author : "";
    /* Short enough that the buttons under it stay in a small window. */
    const float side = model->logical_height > 700.0f ? 260.0f : 150.0f;
    char line[128];
    if (page->preview.rgba_pm != NULL) {
        NkUiImageArt art;
        memset(&art, 0, sizeof(art));
        art.contain = &page->preview;
        art.contain_scale = 1.0f;
        (void)nk_ui_image_art(ui, FLOW_ID_MESSAGE, sizing_grow(), sizing_fixed(side), &art);
    }
    if (author[0] != '\0') {
        (void)snprintf(line, sizeof(line), NK_UI_STR(STEAM_ART_SIZE_BY_FORMAT),
                       (unsigned)page->png_width, (unsigned)page->png_height, author);
    } else {
        (void)snprintf(line, sizeof(line), NK_UI_STR(STEAM_ART_SIZE_FORMAT),
                       (unsigned)page->png_width, (unsigned)page->png_height);
    }
    nk_ui_text_role(ui, FLOW_ID_DETAILS, line, NK_UI_TYPE_CAPTION, theme->muted);
}

PlayerUiAction player_ui_screen_steam_art(NkUi *ui, const PlayerUiSteamArtModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    const NkUiTheme *theme;
    const NkSteamArtPage *page;
    float inner;
    bool waiting;
    if (ui == NULL || model == NULL || model->page == NULL) return result;
    theme = nk_ui_theme(ui);
    page = model->page;
    waiting = page->wanted != NK_STEAM_ART_WORK_NONE ||
              (page->busy != NK_STEAM_ART_WORK_NONE && !page->cancel);
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                                  model->logical_height > 80.0f ? model->logical_height : 800.0f,
                                  640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(STEAM_ART_TITLE), theme->accent_dark);
    nk_ui_text_role(ui, FLOW_ID_TITLE, safe_text(model->title, NK_UI_STR(REMOVE_SAVES_GAME_FALLBACK)),
                    NK_UI_TYPE_TITLE, theme->paper);
    if (waiting) {
        const NkSteamArtWork work =
            page->wanted != NK_STEAM_ART_WORK_NONE ? page->wanted : page->busy;
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        work == NK_STEAM_ART_WORK_PICTURE ? NK_UI_STR(STEAM_ART_LOADING)
                                                          : NK_UI_STR(STEAM_ART_SEARCHING),
                        NK_UI_TYPE_BODY_S, theme->muted);
    } else if (page->stage == NK_STEAM_ART_STAGE_ASK) {
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(STEAM_ART_ASK_LEAD), NK_UI_TYPE_BODY_S,
                        theme->muted);
        steam_art_ask(ui, model, inner, &result);
    } else if (page->stage == NK_STEAM_ART_STAGE_PICTURE) {
        steam_art_picture(ui, model);
        if (model->ask_replace) {
            nk_ui_text_role(ui, FLOW_ID_NOTICE, NK_UI_STR(STEAM_ART_REPLACE_QUESTION),
                            NK_UI_TYPE_BODY, theme->paper);
        }
    } else {
        nk_ui_text_role(ui, FLOW_ID_LEAD,
                        page->stage == NK_STEAM_ART_STAGE_GAMES ? NK_UI_STR(STEAM_ART_GAMES_LEAD)
                                                                : NK_UI_STR(STEAM_ART_PICTURES_LEAD),
                        NK_UI_TYPE_BODY_S, theme->muted);
        steam_art_rows(ui, model, inner, &result);
    }
    if (!waiting && model->note != NULL && model->note[0] != '\0') {
        const NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_BODY_S, 0u);
        nk_ui_text_role(ui, FLOW_ID_STATUS, nk_ui_text_break(ui, model->note, &style, inner),
                        NK_UI_TYPE_BODY_S, note_rgba(theme, model->note_kind));
    }
    /* The buttons stay in view under a long list (#4817). */
    if (scr_flow_foot(ui)) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            const bool picture = !waiting && page->stage == NK_STEAM_ART_STAGE_PICTURE;
            const char *label = NULL;
            NkUiId id = 0u;
            unsigned op = PLAYER_UI_STEAM_ART_NONE;
            if (picture && model->ask_replace) {
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(STEAM_ART_KEEP),
                                                              NK_UI_BUTTON_PRIMARY));
                if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_KEEP, NK_UI_STR(STEAM_ART_KEEP),
                                 NK_UI_BUTTON_PRIMARY)) {
                    result = steam_art_op(model, PLAYER_UI_STEAM_ART_KEEP);
                }
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(STEAM_ART_REPLACE), 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_REPLACE, NK_UI_STR(STEAM_ART_REPLACE),
                                 NK_UI_BUTTON_NOT_DEFAULT)) {
                    result = steam_art_op(model, PLAYER_UI_STEAM_ART_REPLACE);
                }
            } else {
                if (picture) {
                    id = PLAYER_UI_ID_STEAM_ART_USE_PICTURE;
                    label = NK_UI_STR(STEAM_ART_USE_PICTURE);
                    op = PLAYER_UI_STEAM_ART_USE_PICTURE;
                } else if (!waiting && page->stage == NK_STEAM_ART_STAGE_ASK) {
                    id = PLAYER_UI_ID_STEAM_ART_SEARCH;
                    label = NK_UI_STR(STEAM_ART_SEARCH);
                    op = PLAYER_UI_STEAM_ART_SEARCH;
                }
                if (label != NULL) {
                    nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, NK_UI_BUTTON_PRIMARY));
                    if (nk_ui_button(ui, id, label, NK_UI_BUTTON_PRIMARY)) {
                        result = steam_art_op(model, op);
                    }
                }
                label = waiting ? NK_UI_STR(STEAM_ART_CANCEL) : NK_UI_STR(STEAM_ART_BACK);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, label, 0u));
                if (nk_ui_button(ui, PLAYER_UI_ID_STEAM_ART_BACK, label, 0u)) {
                    result = action(PLAYER_UI_ACTION_BACK, model->title_index,
                                    PLAYER_UI_PRIMARY_NONE);
                }
            }
            nk_ui_flow_end(ui, &flow);
        }
        nk_ui_end_container(ui); /* the foot */
    }
    /* Back goes back one stage, cancels a request, or keeps the picture that is there: the host
       hands it to this page instead of closing the page. */
    if (nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = !waiting && page->stage == NK_STEAM_ART_STAGE_PICTURE && model->ask_replace
                     ? steam_art_op(model, PLAYER_UI_STEAM_ART_KEEP)
                     : action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

NkUiId player_ui_android_focus_for(PlayerUiAndroidStage stage) {
    switch (stage) {
    case PLAYER_UI_ANDROID_READY: return PLAYER_UI_ID_ANDROID_OPEN_FOLDER;
    case PLAYER_UI_ANDROID_NDK_MISSING: return PLAYER_UI_ID_ANDROID_CHECK_AGAIN;
    case PLAYER_UI_ANDROID_BUILDING: return PLAYER_UI_ID_ANDROID_BACK;
    case PLAYER_UI_ANDROID_FAILED:
    case PLAYER_UI_ANDROID_CHOOSE:
    default: return PLAYER_UI_ID_ANDROID_BUILD;
    }
}

/* The result card once built (#5359): Open folder first, the three steps to the phone, and
   behind Show more the export's folder, which can be long. The folder is a path whose folder
   names may hold spaces, so it breaks after separators and never at a space, which keeps every
   character visible (nk_ui_text_break_path), and wraps at the room the card has. `width` is
   the dialog card's inner width; the card's own 14 px padding leaves `width - 28` for its
   text. */
static void android_ready_card(NkUi *ui, const NkUiTheme *theme, const PlayerUiAndroidModel *model,
                               PlayerUiAction *result, float width) {
    static const char *const steps[] = {
        NK_UI_STR(REMOVE_ANDROID_STEP_COPY), NK_UI_STR(REMOVE_ANDROID_STEP_OPEN),
        NK_UI_STR(REMOVE_ANDROID_STEP_IMPORT)
    };
    static const NkUiId step_ids[] = {FLOW_ID_DETAILS + 3u, FLOW_ID_DETAILS + 5u,
                                      FLOW_ID_DETAILS + 6u};
    NkUiLayout card = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(width), sizing_fit(), 6.0f);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    NkUiTextStyle folder = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
    float text_width = width - 2.0f * 14.0f;
    if (text_width < 120.0f) text_width = 120.0f;
    folder.wrap = true;
    card.padding_top = card.padding_bottom = 10.0f;
    card.padding_left = card.padding_right = 14.0f;
    if (nk_ui_begin_container(ui, FLOW_ID_DETAILS, &card, &style)) {
        const char *more = model->more ? NK_UI_STR(REMOVE_ANDROID_SHOW_LESS)
                                       : NK_UI_STR(REMOVE_ANDROID_SHOW_MORE);
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        nk_ui_text_role(ui, FLOW_ID_DETAILS + 1u, NK_UI_STR(REMOVE_ANDROID_READY),
                        NK_UI_TYPE_LABEL_S, note_rgba(theme, PLAYER_UI_NOTE_DONE));
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_DETAILS + 4u, &row, text_width)) {
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_ANDROID_OPEN_FOLDER),
                                                          NK_UI_BUTTON_PRIMARY));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_OPEN_FOLDER,
                             NK_UI_STR(REMOVE_ANDROID_OPEN_FOLDER), NK_UI_BUTTON_PRIMARY)) {
                *result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                 (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_OPEN_FOLDER);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, more, NK_UI_BUTTON_NOT_DEFAULT));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_MORE, more, NK_UI_BUTTON_NOT_DEFAULT)) {
                *result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                 (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_MORE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        for (size_t i = 0u; i < sizeof(steps) / sizeof(steps[0]); ++i) {
            nk_ui_text_role(ui, step_ids[i], steps[i], NK_UI_TYPE_BODY_S, theme->paper);
        }
        if (model->more) {
            nk_ui_text_role(ui, FLOW_ID_DETAILS + 7u, NK_UI_STR(REMOVE_ANDROID_FOLDER),
                            NK_UI_TYPE_BODY_S, theme->muted);
            nk_ui_text(ui, FLOW_ID_DETAILS + 2u,
                       nk_ui_text_break_path(ui, safe_text(model->folder, ""), &folder, text_width),
                       &folder);
        }
        nk_ui_end_container(ui);
    }
}

/* Build for Android (#3956, Experimental): what it makes and that nothing is sent, the APK
   chosen with Choose APK, then Build and Back. While it builds, what it is doing and Stop
   build; once built, a card leading the dialog with Open folder and how to copy the export to
   the phone; after a failure, what the build said and where its log is. Without the NDK, one
   screen says how to install it, with Check again and Back. Build holds focus once an APK is
   chosen, Choose APK before that. */
PlayerUiAction player_ui_screen_android(NkUi *ui, const PlayerUiAndroidModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    float inner;
    bool has_apk;
    bool building;
    bool blocked;
    char text[1024];
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    has_apk = model->apk_name != NULL && model->apk_name[0] != '\0';
    building = model->stage == PLAYER_UI_ANDROID_BUILDING;
    blocked = model->blocked != NULL && model->blocked[0] != '\0';
    inner = scr_flow_begin_footed(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                                  model->logical_height > 80.0f ? model->logical_height : 800.0f,
                                  640.0f);
    if (inner <= 0.0f) return result;
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(REMOVE_ANDROID_HEADING), theme->accent_dark);
    if (model->stage == PLAYER_UI_ANDROID_NDK_MISSING) {
        /* The one plain screen for a missing or wrong NDK: what is needed, that Nakagawa
           does not download it, and where to get it. */
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        NkUiFlowRow flow;
        nk_ui_text_role(ui, FLOW_ID_TITLE, NK_UI_STR(REMOVE_ANDROID_NDK_HEADING), NK_UI_TYPE_TITLE,
                        theme->paper);
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(REMOVE_ANDROID_NDK_NOTE), NK_UI_TYPE_BODY_S,
                        theme->paper);
        rows.padding_top = rows.padding_bottom = 8.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            nk_ui_text_role(ui, FLOW_ID_ITEMS, NK_UI_STR(REMOVE_ANDROID_NDK_STEPS),
                            NK_UI_TYPE_BODY_S, theme->paper);
            nk_ui_end_container(ui);
        }
        /* Check again starts the build, so it waits for another build as Build does. */
        const uint32_t check_flags = blocked ? NK_UI_BUTTON_DISABLED : NK_UI_BUTTON_PRIMARY;
        if (blocked) {
            nk_ui_text_role(ui, FLOW_ID_NOTICE, model->blocked, NK_UI_TYPE_BODY_S, theme->warning);
        }
        const bool foot = scr_flow_foot(ui);
        if (foot && nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_ANDROID_CHECK_AGAIN),
                                                          check_flags));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_CHECK_AGAIN,
                             NK_UI_STR(REMOVE_ANDROID_CHECK_AGAIN), check_flags)) {
                result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_CHECK_AGAIN);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
        if (foot) nk_ui_end_container(ui);
        scr_flow_end(ui, "", prompts, 3u);
        return result;
    }
    scr_flow_title(ui, safe_text(model->title, NK_UI_STR(REMOVE_SAVES_GAME_FALLBACK)), inner);
    if (model->stage == PLAYER_UI_ANDROID_READY) {
        /* Once built, the result card leads, so its copy steps are on screen at the largest
           text size too; what Build does is no longer the news. */
        android_ready_card(ui, theme, model, &result, inner);
    } else {
        nk_ui_text_role(ui, FLOW_ID_LEAD, NK_UI_STR(REMOVE_ANDROID_NOTE), NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    {
        /* The APK the game is built for: its file name, or how to choose one. A long file
           name breaks after its separators at the card's own width, and wraps. */
        NkUiLayout rows = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(inner), sizing_fit(), 4.0f);
        NkUiStyle style = scr_flow_box_style(theme, theme->surface);
        NkUiTextStyle apk = nk_ui_type(NK_UI_TYPE_DATA, theme->paper);
        float text_width = inner - 2.0f * 14.0f;
        if (text_width < 120.0f) text_width = 120.0f;
        apk.wrap = true;
        rows.padding_top = rows.padding_bottom = 8.0f;
        rows.padding_left = rows.padding_right = 14.0f;
        if (nk_ui_begin_container(ui, FLOW_ID_ROWS, &rows, &style)) {
            nk_ui_text_role(ui, FLOW_ID_ITEMS, NK_UI_STR(REMOVE_ANDROID_APK),
                            NK_UI_TYPE_LABEL_S, theme->muted);
            if (has_apk) {
                nk_ui_text(ui, FLOW_ID_ITEMS + 1u,
                           nk_ui_text_break(ui, model->apk_name, &apk, text_width), &apk);
            } else {
                nk_ui_text_role(ui, FLOW_ID_ITEMS + 1u, NK_UI_STR(REMOVE_ANDROID_APK_NONE),
                                NK_UI_TYPE_BODY_S, theme->paper);
            }
            nk_ui_end_container(ui);
        }
    }
    if (blocked && !building) {
        nk_ui_text_role(ui, FLOW_ID_NOTICE, model->blocked, NK_UI_TYPE_BODY_S, theme->warning);
    } else if (model->replaces_other_image && !building) {
        nk_ui_text_role(ui, FLOW_ID_NOTICE, NK_UI_STR(REMOVE_ANDROID_REPLACES), NK_UI_TYPE_BODY_S,
                        theme->warning);
    }
    /* What the build said can be long, so it scrolls with the card. */
    if (model->stage == PLAYER_UI_ANDROID_FAILED) {
        (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_ANDROID_FAILED_FORMAT),
                       safe_text(model->problem, ""));
        nk_ui_text_role(ui, FLOW_ID_STATUS, nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY_S,
                        note_rgba(theme, PLAYER_UI_NOTE_WARNING));
        if (model->log_path != NULL && model->log_path[0] != '\0') {
            /* The path breaks across lines, so the log's own name is always there. */
            const NkUiTextStyle log = nk_ui_type(NK_UI_TYPE_BODY_S, theme->muted);
            (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_ANDROID_LOG_FORMAT),
                           model->log_path);
            nk_ui_text(ui, FLOW_ID_DETAILS, nk_ui_text_break(ui, text, &log, inner), &log);
        }
    }
    const bool foot = scr_flow_foot(ui);
    if (foot) {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(),
                                     NK_UI_SPACE_3);
        NkUiFlowRow flow;
        const char *build_label = model->stage == PLAYER_UI_ANDROID_READY
            ? NK_UI_STR(REMOVE_ANDROID_BUILD_AGAIN) : NK_UI_STR(REMOVE_ANDROID_BUILD);
        /* Choose APK is the first focus until there is an APK, then Build is. */
        uint32_t choose_flags = building ? NK_UI_BUTTON_DISABLED
                              : has_apk ? NK_UI_BUTTON_NOT_DEFAULT : NK_UI_BUTTON_PRIMARY;
        /* Once built, the next step is the card's, so Build again is a plain button. */
        uint32_t build_flags = !has_apk || blocked ? NK_UI_BUTTON_DISABLED
                             : model->stage == PLAYER_UI_ANDROID_READY ? 0u
                                                                       : NK_UI_BUTTON_PRIMARY;
        /* Stop build, a DANGER button, is never the first focus: Back is, while it builds. */
        const uint32_t stop_flags = NK_UI_BUTTON_DANGER;
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow,
                            nk_ui_button_width(ui, NK_UI_STR(REMOVE_ANDROID_CHOOSE), choose_flags));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_CHOOSE, NK_UI_STR(REMOVE_ANDROID_CHOOSE),
                             choose_flags)) {
                result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_CHOOSE_APK);
            }
            if (building) {
                nk_ui_flow_item(ui, &flow,
                                nk_ui_button_width(ui, NK_UI_STR(REMOVE_ANDROID_STOP), stop_flags));
                if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_STOP, NK_UI_STR(REMOVE_ANDROID_STOP),
                                 stop_flags)) {
                    result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_STOP);
                }
            } else {
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, build_label, build_flags));
                if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_BUILD, build_label, build_flags)) {
                    result = action(PLAYER_UI_ACTION_ANDROID, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_ANDROID_OP_BUILD);
                }
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_ANDROID_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
    }
    if (building) {
        const char *doing = safe_text(model->progress, "");
        /* Before the build's first report there is nothing to say yet but the note. */
        if (doing[0] != '\0') {
            if (model->parts_total > 0u) {
                (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_ANDROID_BUILDING_PARTS_FORMAT),
                               doing, model->parts_done, model->parts_total);
            } else {
                (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_ANDROID_BUILDING_FORMAT),
                               doing);
            }
            nk_ui_text_role(ui, FLOW_ID_STATUS, nk_ui_frame_text(ui, text), NK_UI_TYPE_BODY_S,
                            theme->paper);
        }
        nk_ui_text_role(ui, FLOW_ID_DETAILS, NK_UI_STR(REMOVE_ANDROID_BUILDING_NOTE),
                        NK_UI_TYPE_BODY_S, theme->muted);
    }
    if (foot) nk_ui_end_container(ui);
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}

/* `limit` moved back while the byte there continues a UTF-8 sequence, so text[0..limit) ends
   on a character boundary. Requires limit <= strlen(text). */
static size_t cheats_utf8_floor(const char *text, size_t limit) {
    while (limit > 0u && ((unsigned char)text[limit] & 0xC0u) == 0x80u) limit--;
    return limit;
}

bool player_ui_cheats_lead(char *out, size_t out_size, const char *path, bool has_file,
                           NkHostKind host) {
    static const char ellipsis[] = NK_UI_STR(FORM_ELLIPSIS);
    const size_t mark = sizeof(ellipsis) - 1u;
    char name[PLAYER_UI_CHEATS_NAME_SHOWN];
    const char *base;
    size_t length;
    bool whole = true;
    int written;
    if (out == NULL || out_size == 0u) return false;
    out[0] = '\0';
    if (path == NULL || path[0] == '\0') return true;
    base = path;
    for (const char *p = path; *p != '\0'; ++p) {
        if (*p == '/' || *p == '\\') base = p + 1;
    }
    length = strlen(base);
    if (length < sizeof(name)) {
        memcpy(name, base, length + 1u);
    } else {
        /* The end keeps half the room, so the extension shows; the start keeps the rest. */
        size_t tail = (sizeof(name) - 1u - mark) / 2u;
        size_t head = cheats_utf8_floor(base, sizeof(name) - 1u - mark - tail);
        size_t from = length - tail;
        while (from < length && ((unsigned char)base[from] & 0xC0u) == 0x80u) from++;
        memcpy(name, base, head);
        memcpy(name + head, ellipsis, mark);
        memcpy(name + head + mark, base + from, length - from + 1u);
        whole = false;
    }
    if (!has_file && host == NK_HOST_ANDROID) {
        written = snprintf(out, out_size, "%s", NK_UI_STR(ADAPTER_CHEATS_NO_FILE_ANDROID));
        whole = true;  /* No file name in this sentence. */
    } else {
        written = has_file ? snprintf(out, out_size, NK_UI_STR(ADAPTER_CHEATS_LEAD_OWN_FORMAT), name)
                           : snprintf(out, out_size, NK_UI_STR(ADAPTER_CHEATS_NO_FILE_FORMAT), name);
    }
    if (written < 0) {
        out[0] = '\0';
        return false;
    }
    if ((size_t)written >= out_size) {
        size_t keep;
        if (out_size <= mark) {
            out[0] = '\0';
            return false;
        }
        keep = cheats_utf8_floor(out, out_size - 1u - mark);
        memcpy(out + keep, ellipsis, mark + 1u);
        return false;
    }
    return whole;
}

static const char *cheat_state(const PlayerUiCheatsRow *row) {
    if (row->refused_line)
        return row->on ? NK_UI_STR(ADAPTER_CHEATS_ROW_ON_CANNOT_RUN) : NK_UI_STR(ADAPTER_CHEATS_ROW_CANNOT_RUN);
    return row->on ? NK_UI_STR(ADAPTER_CHEATS_ROW_ON) : NK_UI_STR(ADAPTER_CHEATS_ROW_OFF);
}

static void cheat_details(NkUi *ui, const PlayerUiCheatsRow *row, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    char text[384];
    scr_flow_title(ui, row->name, inner);
    nk_ui_text_role(ui, FLOW_ID_MESSAGE, cheat_state(row), NK_UI_TYPE_BODY,
                    row->refused_line ? theme->warning : theme->paper);
    if (row->note && *row->note)
        nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_text_break(ui, row->note, &body, inner),
                        NK_UI_TYPE_BODY_S, theme->paper);
    if (row->refused_line)
        snprintf(text, sizeof(text), NK_UI_STR(ADAPTER_CHEATS_ROW_REASON_FORMAT),
                 (unsigned long)row->refused_line, row->reason);
    else if (row->max_bytes == 1)
        snprintf(text, sizeof(text), "%s", NK_UI_STR(REMOVE_CHEATS_BYTE));
    else
        snprintf(text, sizeof(text), NK_UI_STR(REMOVE_CHEATS_BYTES), (unsigned long)row->max_bytes);
    nk_ui_text_role(ui, FLOW_ID_NOTICE, nk_ui_text_break(ui, text, &body, inner),
                    NK_UI_TYPE_BODY_S, row->refused_line ? theme->warning : theme->muted);
}

/* Keep a neighbour at each edge for the next D-pad move. Clay clips those rows
   and scrolls the one that takes focus into view. Spacers stand in for the rest. */
static unsigned cheat_list(NkUi *ui, const PlayerUiCheatsModel *model, float inner) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    const NkUiTextStyle body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    const NkUiTextStyle caption = nk_ui_type(NK_UI_TYPE_CAPTION, theme->warning);
    const float gap = NK_UI_SPACE_2;
    const char *info = NK_UI_STR(REMOVE_CHEATS_INFO);
    const float room = inner - 6 * gap - nk_ui_toggle_width(ui, NULL) - nk_ui_button_width(ui, info, 0);
    const bool narrow = room < nk_ui_text_width(ui, NK_UI_STR(ADAPTER_CHEATS_ROW_ON_CANNOT_RUN), &caption);
    const float words = nk_ui_line_height(ui, &body) + nk_ui_line_height(ui, &caption);
    const float height = (narrow ? words + gap + NK_UI_CONTROL_HEIGHT : fmaxf(NK_UI_CONTROL_HEIGHT, words)) + gap;
    NkUiLayout list = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0);
    NkUiStyle style = scr_flow_box_style(theme, theme->surface);
    NkUiScrollState state;
    float offset = 0, view = model->logical_height;
    unsigned op = PLAYER_UI_CHEATS_NONE;
    list.scroll = list.scroll_bar = true;
    list.padding_left = list.padding_right = 2 * gap;
    list.padding_top = list.padding_bottom = gap;
    list.height.min = (model->row_count > 1 ? 2 : 1) * height + 2 * gap;
    list.height.max = scr_flow_text_max(ui, FLOW_ID_ROWS, model->logical_height, NK_UI_TYPE_BODY_S);
    if (list.height.max > 0) list.height.max = fmaxf(list.height.min, list.height.max);
    if (nk_ui_scroll_state(ui, FLOW_ID_ROWS, &state)) {
        NkUiNavDir page;
        view = state.viewport;
        offset = state.offset;
        /* Page through the header before the rows, and back in the opposite order. */
        NkUiScrollState card = {0};
        (void)nk_ui_scroll_state(ui, FLOW_ID_CARD, &card);
        float top = card.offset;
        while (nk_ui_take_event(ui, NK_UI_EV_PAGE, &page)) {
            const float step = fmaxf(height, view - height);
            if (page == NK_UI_DIR_RIGHT) {
                if (top < card.max_offset) top = fminf(card.max_offset, top + card.viewport);
                else offset = fminf(state.max_offset, offset + step);
            } else if (offset > 0) {
                offset = fmaxf(0, offset - step);
            } else {
                top = fmaxf(0, top - card.viewport);
            }
        }
        if (top != card.offset) nk_ui_scroll_to(ui, FLOW_ID_CARD, top);
        if (offset != state.offset) nk_ui_scroll_to(ui, FLOW_ID_ROWS, offset);
    } else {
        /* Back from details can reopen the list far below its first row. */
        NkUiId focus = nk_ui_focused(ui);
        if (focus >= PLAYER_UI_ID_CHEATS_INFO_BASE && focus - PLAYER_UI_ID_CHEATS_INFO_BASE < model->row_count)
            offset = (focus - PLAYER_UI_ID_CHEATS_INFO_BASE) * height;
    }
    size_t first = (size_t)fmaxf(0, floorf((offset - gap) / height) - 1);
    size_t end = (size_t)ceilf((offset + view) / height) + 1;
    if (end > model->row_count) end = model->row_count;
    if (first >= end) first = end > 1 ? end - 2 : 0;
    if (!nk_ui_begin_container(ui, FLOW_ID_ROWS, &list, &style)) return op;
    if (first) nk_ui_spacer(ui, FLOW_ID_ROWS + 1u, sizing_grow(), sizing_fixed(first * height));
    for (size_t i = first; i < end; ++i) {
        const PlayerUiCheatsRow *row = &model->rows[i];
        const NkUiId toggle = PLAYER_UI_ID_CHEATS_ROW_BASE + row->index;
        const NkUiId details = PLAYER_UI_ID_CHEATS_INFO_BASE + (NkUiId)i;
        NkUiLayout line = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fixed(height), gap);
        NkUiLayout label = layout_make(NK_UI_LAYOUT_COLUMN, sizing_grow(), sizing_fit(), 0);
        line.align_y = NK_UI_ALIGN_CENTER;
        if (narrow) line.direction = NK_UI_LAYOUT_COLUMN;
        if (!nk_ui_begin_container(ui, nk_ui_child_id(details, 1), &line, NULL)) continue;
        if (nk_ui_begin_container(ui, nk_ui_child_id(details, 2), &label, NULL)) {
            const float width = narrow ? inner - 4 * gap : room;
            nk_ui_text(ui, nk_ui_child_id(details, 3), nk_ui_text_clamp(ui, row->name, &body, width, 1), &body);
            if (row->refused_line)
                nk_ui_text(ui, nk_ui_child_id(details, 4), cheat_state(row), &caption);
            nk_ui_end_container(ui);
        }
        NkUiLayout controls = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), gap);
        const bool grouped = narrow && nk_ui_begin_container(ui, nk_ui_child_id(details, 5), &controls, NULL);
        uint32_t flags = NK_UI_BUTTON_NOT_DEFAULT;
        if (!row->on && row->refused_line) flags |= NK_UI_BUTTON_DISABLED;
        if (nk_ui_toggle(ui, toggle, NULL, row->on, flags)) op = PLAYER_UI_CHEATS_ROW_BASE + row->index;
        access_row(ui, toggle, row->name, cheat_state(row), NULL);
        if (nk_ui_button(ui, details, info, NK_UI_BUTTON_NOT_DEFAULT)) op = PLAYER_UI_CHEATS_INFO_BASE + (unsigned)i;
        access_row(ui, details, row->name, cheat_state(row), NK_UI_STR(BUILD_SHOW_DETAILS));
        if (grouped) nk_ui_end_container(ui);
        nk_ui_end_container(ui);
    }
    if (end < model->row_count)
        nk_ui_spacer(ui, FLOW_ID_ROWS + 2u, sizing_grow(), sizing_fixed((model->row_count - end) * height));
    nk_ui_end_container(ui);
    return op;
}

PlayerUiAction player_ui_screen_cheats(NkUi *ui, const PlayerUiCheatsModel *model) {
    static const NkUiPromptItem prompts[] = {
        {NK_UI_PROMPT_ACT_MOVE, NK_UI_STR(REMOVE_MOVE)}, {NK_UI_PROMPT_ACT_CONFIRM, NK_UI_STR(REMOVE_SELECT)},
        {NK_UI_PROMPT_ACT_BACK, NK_UI_STR(REMOVE_BACK)}
    };
    const NkUiTheme *theme;
    PlayerUiAction result = action(PLAYER_UI_ACTION_NONE, 0u, PLAYER_UI_PRIMARY_NONE);
    NkUiTextStyle body;
    float inner;
    if (ui == NULL || model == NULL) return result;
    theme = nk_ui_theme(ui);
    inner = scr_flow_begin(ui, model->logical_width > 80.0f ? model->logical_width : 1280.0f,
                           model->logical_height > 80.0f ? model->logical_height : 800.0f, 720.0f);
    if (inner <= 0.0f) return result;
    body = nk_ui_type(NK_UI_TYPE_BODY_S, theme->paper);
    const bool details = model->details && model->details <= model->row_count;
    const bool fit = !details && model->row_count && scr_flow_fit_begin(ui, FLOW_ID_ROWS, model->logical_height);
    scr_flow_eyebrow(ui, FLOW_MARK_DIAMOND, NK_UI_STR(REMOVE_CHEATS_HEADING), theme->accent_dark);
    if (details) {
        cheat_details(ui, &model->rows[model->details - 1], inner);
        if (nk_ui_button(ui, PLAYER_UI_ID_CHEATS_BACK, NK_UI_STR(REMOVE_BACK), 0u) ||
            nk_ui_take_event(ui, NK_UI_EV_BACK, NULL))
            result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
        scr_flow_end(ui, "", prompts, 3u);
        return result;
    }
    scr_flow_title(ui, safe_text(model->title, NK_UI_STR(REMOVE_SAVES_GAME_FALLBACK)), inner);
    if (model->total) {
        const bool filtered = model->query && *model->query;
        NkUiLayout search = layout_make(NK_UI_LAYOUT_ROW, sizing_grow(), sizing_fit(), NK_UI_SPACE_3);
        if (nk_ui_begin_container(ui, FLOW_ID_REPORT_ROW, &search, NULL)) {
            const char *clear = NK_UI_STR(LIBRARY_CLEAR);
            const float room = inner - nk_ui_button_width(ui, "", 0) -
                               (filtered ? nk_ui_button_width(ui, clear, 0) + NK_UI_SPACE_3 : 0);
            const char *label = safe_text(model->query, NK_UI_STR(STEAM_ART_SEARCH));
            NkUiTextStyle style = nk_ui_type(NK_UI_TYPE_LABEL, theme->paper);
            if (nk_ui_button(ui, PLAYER_UI_ID_CHEATS_SEARCH, nk_ui_text_clamp(ui, label, &style, room, 1),
                             NK_UI_BUTTON_GROW | NK_UI_BUTTON_NOT_DEFAULT))
                result = action(PLAYER_UI_ACTION_CHEATS, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_CHEATS_SEARCH);
            if (filtered && nk_ui_button(ui, PLAYER_UI_ID_CHEATS_CLEAR, clear, NK_UI_BUTTON_NOT_DEFAULT))
                result = action(PLAYER_UI_ACTION_CHEATS, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_CHEATS_CLEAR);
            nk_ui_end_container(ui);
        }
    }
    if (model->lead != NULL && model->lead[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_LEAD, nk_ui_text_break(ui, model->lead, &body, inner), NK_UI_TYPE_BODY_S,
                        theme->muted);
    }
    if (model->problem != NULL && model->problem[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_NOTICE, nk_ui_text_break(ui, model->problem, &body, inner),
                        NK_UI_TYPE_BODY_S, theme->warning);
    }
    if (model->note != NULL && model->note[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_MESSAGE, nk_ui_text_break(ui, model->note, &body, inner), NK_UI_TYPE_BODY_S,
                        note_rgba(theme, model->note_kind));
    }
    {
        NkUiLayout row = layout_make(NK_UI_LAYOUT_ROW, sizing_fit(), sizing_fit(), NK_UI_SPACE_3);
        NkUiFlowRow flow;
        const char *label = model->switch_on ? NK_UI_STR(REMOVE_CHEATS_SWITCH_ON) : NK_UI_STR(REMOVE_CHEATS_SWITCH_OFF);
        if (nk_ui_flow_begin(ui, &flow, FLOW_ID_ACTIONS, &row, inner)) {
            nk_ui_flow_item(ui, &flow, nk_ui_toggle_width(ui, label));
            if (nk_ui_toggle(ui, PLAYER_UI_ID_CHEATS_SWITCH, label, model->switch_on, 0u)) {
                result = action(PLAYER_UI_ACTION_CHEATS, model->title_index,
                                (PlayerUiPrimaryAction)PLAYER_UI_CHEATS_SWITCH);
            }
            if (model->total) {
                const char *off = NK_UI_STR(REMOVE_CHEATS_ALL_OFF);
                nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, off, 0));
                if (nk_ui_button(ui, PLAYER_UI_ID_CHEATS_ALL_OFF, off, NK_UI_BUTTON_NOT_DEFAULT))
                    result = action(PLAYER_UI_ACTION_CHEATS, model->title_index,
                                    (PlayerUiPrimaryAction)PLAYER_UI_CHEATS_ALL_OFF);
                nk_ui_focus_changes(ui, PLAYER_UI_ID_CHEATS_ALL_OFF);
            }
            nk_ui_flow_item(ui, &flow, nk_ui_button_width(ui, NK_UI_STR(REMOVE_BACK), 0u));
            if (nk_ui_button(ui, PLAYER_UI_ID_CHEATS_BACK, NK_UI_STR(REMOVE_BACK), 0u)) {
                result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
            }
            nk_ui_flow_end(ui, &flow);
        }
    }
    if (model->status != NULL && model->status[0] != '\0') {
        nk_ui_text_role(ui, FLOW_ID_STATUS, nk_ui_text_break(ui, model->status, &body, inner), NK_UI_TYPE_BODY_S,
                        note_rgba(theme, model->status_kind));
    }
    if (model->total) {
        if (model->row_count) {
            unsigned op = cheat_list(ui, model, inner);
            if (op) result = action(PLAYER_UI_ACTION_CHEATS, model->title_index, (PlayerUiPrimaryAction)op);
        } else {
            nk_ui_text_role(ui, FLOW_ID_TOTAL, NK_UI_STR(REMOVE_CHEATS_EMPTY), NK_UI_TYPE_BODY_S, theme->muted);
        }
    }
    if (fit) nk_ui_end_container(ui);
    if (result.kind == PLAYER_UI_ACTION_NONE && nk_ui_take_event(ui, NK_UI_EV_BACK, NULL)) {
        result = action(PLAYER_UI_ACTION_BACK, model->title_index, PLAYER_UI_PRIMARY_NONE);
    }
    scr_flow_end(ui, "", prompts, 3u);
    return result;
}
