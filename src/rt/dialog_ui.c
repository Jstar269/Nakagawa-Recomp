/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * dialog_ui.c - when a system dialog waits on a person, the save list chooser and the session
 * that routes input to the open dialog (contract in dialog_ui.h). Pure C: no window, no SDL.
 *
 * Adapted in part from pataport (https://github.com/AlessioGiacobbe/pataport,
 * GPL-3.0-or-later), revision 8c47d59a93d52e25e4611635311ae8b0e7428bd5,
 * src/rt/msgdialog_overlay.c by Danilo Civati: the instance and session
 * structure (reset, open, press, pad; a session returned to idle with its held pad state
 * kept), and savelist_overlay_pad's button table and rising-edge line, which follow
 * msgdialog_overlay_pad. Modified for Nakagawa Recomp, November 2026: the list's rows, cursor
 * and questions, one press per pad sample and the cancel rule are new here.
 */
#include "dialog_ui.h"

#include <stdio.h>
#include <string.h>

/* PSPSDK psputility_msgdialog.h option bits, as msgdialog_overlay_open reads them. */
#define DIALOG_UI_OPTION_YESNO      0x10u
#define DIALOG_UI_OPTION_DEFAULT_NO 0x100u

/* ---- the save list chooser ---------------------------------------------------------------- */

void savelist_overlay_reset(SaveListOverlay *l) {
    memset(l, 0, sizeof *l);
}

void savelist_overlay_open(SaveListOverlay *l, SaveListMode mode, const SaveListEntry *rows,
                           int count, int focus) {
    /* The held pad state survives an open, as the message dialog's does: a button already
     * down does not act on the new request. */
    const uint32_t held = l->pad_prev;
    savelist_overlay_reset(l);
    l->pad_prev = held;
    if (!rows || count <= 0) return;
    if (count > SAVELIST_ROWS_MAX) count = SAVELIST_ROWS_MAX;
    for (int i = 0; i < count; i++) {
        l->rows[i] = rows[i];
        l->rows[i].name[SAVELIST_NAME_MAX - 1] = '\0';
        l->rows[i].title[SAVELIST_TITLE_MAX - 1] = '\0';
        l->rows[i].when[SAVELIST_WHEN_MAX - 1] = '\0';
        l->rows[i].exists = rows[i].exists != 0;
    }
    l->mode = mode;
    l->count = count;
    l->cursor = focus < 0 ? 0 : focus >= count ? count - 1 : focus;
    l->status = SAVELIST_OVERLAY_OPEN;
}

/* The question a choice must pass first, or NULL when Cross chooses at once: loading changes
 * nothing on the Memory Stick, and neither does saving to a row that holds no save. */
static const char *savelist_question(const SaveListOverlay *l) {
    if (l->mode == SAVELIST_MODE_DELETE) return "Delete this save data?";
    if (l->mode == SAVELIST_MODE_SAVE && l->rows[l->cursor].exists)
        return "Overwrite this save data?";
    return NULL;
}

static void savelist_ask(SaveListOverlay *l, const char *question) {
    uint16_t text[64];
    size_t n = 0;
    while (question[n] && n + 1u < sizeof text / sizeof text[0]) {
        text[n] = (uint16_t)(unsigned char)question[n];
        n++;
    }
    text[n] = 0;
    msgdialog_overlay_reset(&l->confirm);
    msgdialog_overlay_open(&l->confirm, text, 0, 0u,
                           DIALOG_UI_OPTION_YESNO | DIALOG_UI_OPTION_DEFAULT_NO);
    l->status = SAVELIST_OVERLAY_CONFIRM;
}

int savelist_overlay_press(SaveListOverlay *l, MsgDialogKey key) {
    if (l->status == SAVELIST_OVERLAY_CONFIRM) {
        const int changed = msgdialog_overlay_press(&l->confirm, key);
        const int answer = msgdialog_overlay_answer(&l->confirm);
        if (answer) {
            msgdialog_overlay_reset(&l->confirm);
            /* Yes carries the choice out; No (and Circle) returns to the rows. */
            l->status = answer == 1 ? SAVELIST_OVERLAY_CHOSEN : SAVELIST_OVERLAY_OPEN;
        }
        return changed;
    }
    if (l->status != SAVELIST_OVERLAY_OPEN) return 0;
    switch (key) {
    case MSGDIALOG_KEY_UP:
        if (l->cursor <= 0) return 0;
        l->cursor--;
        l->scrolled = 0;
        return 1;
    case MSGDIALOG_KEY_DOWN:
        if (l->cursor + 1 >= l->count) return 0;
        l->cursor++;
        l->scrolled = 0;
        return 1;
    case MSGDIALOG_KEY_SELECT: {
        const char *question = savelist_question(l);
        if (question) savelist_ask(l, question);
        else l->status = SAVELIST_OVERLAY_CHOSEN;
        return 1;
    }
    case MSGDIALOG_KEY_CANCEL:
        l->status = SAVELIST_OVERLAY_CANCELLED;
        return 1;
    case MSGDIALOG_KEY_LEFT:
    case MSGDIALOG_KEY_RIGHT:
        return 0;
    }
    return 0;
}

void savelist_overlay_scroll(SaveListOverlay *l, int first) {
    if (l->status != SAVELIST_OVERLAY_OPEN) return;
    l->scrolled = 1;
    l->first = first;
    l->first = savelist_first_row(l);
    if (l->cursor < l->first) l->cursor = l->first;
    if (l->cursor >= l->first + SAVELIST_PAGE_ROWS) l->cursor = l->first + SAVELIST_PAGE_ROWS - 1;
}

static int savelist_waiting(const SaveListOverlay *l) {
    return l->status == SAVELIST_OVERLAY_OPEN || l->status == SAVELIST_OVERLAY_CONFIRM;
}

void savelist_overlay_pad(SaveListOverlay *l, uint32_t scripted, uint32_t pulses) {
    static const struct { uint32_t bit; MsgDialogKey key; } map[] = {
        { MSGDIALOG_BTN_UP,     MSGDIALOG_KEY_UP },
        { MSGDIALOG_BTN_DOWN,   MSGDIALOG_KEY_DOWN },
        { MSGDIALOG_BTN_LEFT,   MSGDIALOG_KEY_LEFT },
        { MSGDIALOG_BTN_RIGHT,  MSGDIALOG_KEY_RIGHT },
        { MSGDIALOG_BTN_CROSS,  MSGDIALOG_KEY_SELECT },
        { MSGDIALOG_BTN_CIRCLE, MSGDIALOG_KEY_CANCEL },
    };
    const uint32_t rising = (scripted & ~l->pad_prev) | pulses;
    l->pad_prev = scripted;
    if (!savelist_waiting(l)) return;
    for (size_t k = 0; k < sizeof map / sizeof map[0]; k++) {
        if (!(rising & map[k].bit)) continue;
        /* One sample is one step: the press that opens the question does not also answer it,
         * and the press that answers it does not also act on the rows. */
        (void)savelist_overlay_press(l, map[k].key);
        return;
    }
}

int savelist_overlay_result(const SaveListOverlay *l, int *row) {
    if (l->status == SAVELIST_OVERLAY_CANCELLED) return 2;
    if (l->status != SAVELIST_OVERLAY_CHOSEN) return 0;
    if (row) *row = l->cursor;
    return 1;
}

/* ---- session --------------------------------------------------------------------------------
 * One list per process, beside the one message dialog (msgdialog_overlay.c). The utility slot
 * lets one dialog run at a time, and the two open calls below refuse each other as well, so
 * one press can never answer both. Scheduler thread only. */

static SaveListOverlay s_list;
static int s_msg_no_cancel;      /* the open message dialog refuses Circle */
static int s_msg_shown;          /* the current Yes/No question was presented whole */
static uint32_t s_unseen_msg_pad; /* held before presentation, until released */
static int s_draw_failed;        /* a present failed to draw an open dialog (#3507) */
static uint64_t s_question;      /* sr_dialog_ui_question while a dialog waits */
static int s_confirm_shown;      /* 1 once the current SAVELIST_OVERLAY_CONFIRM was presented */

static void list_idle(void) {
    const uint32_t held = s_list.pad_prev;
    savelist_overlay_reset(&s_list);
    s_list.pad_prev = held;
    s_confirm_shown = 0;
}

int sr_dialog_ui_msg_open(const uint16_t *text, int error_mode, uint32_t error_code,
                          uint32_t options, int no_cancel) {
    if (s_draw_failed) return 0;
    if (s_list.status != SAVELIST_OVERLAY_IDLE) return 0;
    if (!sr_msgdialog_overlay_open_request(text, error_mode, error_code, options)) return 0;
    s_msg_no_cancel = no_cancel != 0;
    s_msg_shown = 0;
    s_question++;
    return 1;
}

int sr_savelist_overlay_open_request(SaveListMode mode, const SaveListEntry *rows, int count,
                                     int focus) {
    if (s_draw_failed) return 0;
    if (!sr_msgdialog_overlay_host()) return 0;
    if (s_list.status != SAVELIST_OVERLAY_IDLE || sr_msgdialog_overlay_active()) return 0;
    s_confirm_shown = 0;
    savelist_overlay_open(&s_list, mode, rows, count, focus);
    s_question++;
    return s_list.status == SAVELIST_OVERLAY_OPEN;
}

int sr_savelist_overlay_poll(char *name, int cap) {
    int row = 0;
    const int result = savelist_overlay_result(&s_list, &row);
    if (!result) return 0;
    if (result == 1 && name && cap > 0) snprintf(name, (size_t)cap, "%s", s_list.rows[row].name);
    list_idle();
    return result;
}

void sr_savelist_overlay_abandon(void) { list_idle(); }

int sr_savelist_overlay_active(void) { return savelist_waiting(&s_list); }

const SaveListOverlay *sr_savelist_overlay_view(void) { return &s_list; }

int sr_dialog_ui_active(void) {
    return sr_msgdialog_overlay_active() || sr_savelist_overlay_active();
}

int sr_dialog_ui_msg_awaiting_draw(void) {
    return !s_msg_shown && sr_msgdialog_overlay_active() && sr_msgdialog_overlay_view()->yesno;
}

/* Apply one key to the session's save list. A destructive confirmation (Overwrite / Delete) must
 * be presented at least once before Yes (or moving to Yes) can be accepted, so a burst of queued
 * events cannot commit a delete or overwrite before the confirmation was ever shown (#3507). */
static void savelist_session_press(MsgDialogKey key) {
    if (s_list.status == SAVELIST_OVERLAY_CONFIRM && !s_confirm_shown &&
        key != MSGDIALOG_KEY_CANCEL)
        return;
    const SaveListStatus before = s_list.status;
    (void)savelist_overlay_press(&s_list, key);
    if (s_list.status != before) s_question++;
    if (s_list.status != SAVELIST_OVERLAY_CONFIRM || before != SAVELIST_OVERLAY_CONFIRM)
        s_confirm_shown = 0;
}

void sr_dialog_ui_pad(uint32_t scripted, uint32_t pulses) {
    static const struct { uint32_t bit; MsgDialogKey key; } map[] = {
        { MSGDIALOG_BTN_UP,     MSGDIALOG_KEY_UP },
        { MSGDIALOG_BTN_DOWN,   MSGDIALOG_KEY_DOWN },
        { MSGDIALOG_BTN_LEFT,   MSGDIALOG_KEY_LEFT },
        { MSGDIALOG_BTN_RIGHT,  MSGDIALOG_KEY_RIGHT },
        { MSGDIALOG_BTN_CROSS,  MSGDIALOG_KEY_SELECT },
        { MSGDIALOG_BTN_CIRCLE, MSGDIALOG_KEY_CANCEL },
    };
    /* A message dialog that refuses Circle never sees it. Its held state then does not carry
     * Circle either, so a Circle held from before that dialog until after the next one opens
     * reads as a new press there; a person lets go long before. */
    const uint32_t keep = sr_msgdialog_overlay_active() && s_msg_no_cancel
                              ? ~(uint32_t)MSGDIALOG_BTN_CIRCLE : ~(uint32_t)0;
    const int unseen = sr_dialog_ui_msg_awaiting_draw();
    s_unseen_msg_pad = unseen ? scripted : s_unseen_msg_pad & scripted;
    sr_msgdialog_overlay_pad_feed(scripted & keep & ~s_unseen_msg_pad, unseen ? 0u : pulses & keep);
    const uint32_t rising = (scripted & ~s_list.pad_prev) | pulses;
    s_list.pad_prev = scripted;
    if (!savelist_waiting(&s_list)) return;
    for (size_t k = 0; k < sizeof map / sizeof map[0]; k++) {
        if (!(rising & map[k].bit)) continue;
        savelist_session_press(map[k].key);
        return;
    }
}

void sr_dialog_ui_key(MsgDialogKey key) {
    if (sr_msgdialog_overlay_active()) {
        if (sr_dialog_ui_msg_awaiting_draw() || (key == MSGDIALOG_KEY_CANCEL && s_msg_no_cancel)) return;
        sr_msgdialog_overlay_key(key);
        return;
    }
    savelist_session_press(key);
}

uint64_t sr_dialog_ui_question(void) { return sr_dialog_ui_active() ? s_question : 0u; }

void sr_dialog_ui_tap(uint64_t question, int target) {
    if (!sr_dialog_ui_active() || question != s_question || target < 0) return;
    if (!sr_msgdialog_overlay_active() && s_list.status == SAVELIST_OVERLAY_OPEN) {
        const int row = target - DIALOG_TAP_ROW;
        if (row < 0 || row >= s_list.count) return;
        /* The rows stay where the person sees them: a No comes back to the same picture. */
        s_list.first = savelist_first_row(&s_list);
        s_list.scrolled = 1;
        s_list.cursor = row;
        sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
        return;
    }
    /* A question or a message: its cursor goes to the button tapped, then takes it. Both keys
     * pass the session's rules, so neither acts before the question was presented. */
    const MsgDialogOverlay *d = sr_msgdialog_overlay_active() ? sr_msgdialog_overlay_view()
                                                             : &s_list.confirm;
    if (target > (d->yesno ? DIALOG_TAP_NO : DIALOG_TAP_YES)) return;
    if (d->cursor != target)
        sr_dialog_ui_key(target == DIALOG_TAP_NO ? MSGDIALOG_KEY_RIGHT : MSGDIALOG_KEY_LEFT);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
}

void sr_dialog_ui_scroll(uint64_t question, int first) {
    if (sr_savelist_overlay_active() && question == s_question) savelist_overlay_scroll(&s_list, first);
}

void sr_dialog_ui_drawn(int drawn) {
    if (drawn) {
        if (sr_msgdialog_overlay_active()) s_msg_shown = 1;
        if (s_list.status == SAVELIST_OVERLAY_CONFIRM) s_confirm_shown = 1;
        return;
    }
    sr_dialog_ui_abandon("the in-game UI pass drew no dialog");
}

void sr_dialog_ui_abandon(const char *why) {
    const int had_msg = sr_msgdialog_overlay_active();
    const int had_list = sr_savelist_overlay_active();
    if (had_msg) {
        if (sr_msgdialog_overlay_view()->yesno && !s_msg_no_cancel) {
            /* Hand Update the same buttonPressed value as Circle. This host fallback has
             * no PSP measurement (#3714). */
            sr_msgdialog_overlay_key(MSGDIALOG_KEY_CANCEL);
            fprintf(stderr, "sceUtilityMsgDialog: presenter failed; answered NO as Circle (UNMEASURED)\n");
        } else {
            sr_msgdialog_overlay_abandon();
        }
        s_msg_no_cancel = 0;
    }
    if (had_list) sr_savelist_overlay_abandon();
    if (!s_draw_failed) {
        s_draw_failed = 1;
        if (had_msg || had_list) {
            fprintf(stderr, "DIALOG_UI: %s; abandoning the open %s and answering later dialogs at once\n",
                    why, had_msg && had_list ? "message dialog and save list"
                    : had_list              ? "save list" : "message dialog");
        } else {
            fprintf(stderr, "DIALOG_UI: %s; answering dialogs at once\n", why);
        }
    }
}

int sr_dialog_ui_draw_failed(void) { return s_draw_failed; }

#if defined(SR_DIALOG_UI_SELFTEST) || defined(SR_HLE_THREAD_SELFTEST)
void sr_dialog_ui_reset_draw_failed(void) {
    s_draw_failed = 0;
    s_msg_shown = 0;
    s_unseen_msg_pad = 0;
    s_confirm_shown = 0;
}
#endif
