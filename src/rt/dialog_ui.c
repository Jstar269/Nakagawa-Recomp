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
#include "../ui/nk_ui_text.h"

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
    if (l->mode == SAVELIST_MODE_DELETE) return NK_UI_STR(RUNTIME_SAVES_ASK_DELETE);
    if (l->mode == SAVELIST_MODE_SAVE && l->rows[l->cursor].exists)
        return NK_UI_STR(RUNTIME_SAVES_ASK_OVERWRITE);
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
    const int rows = savelist_page_rows(l);
    if (first > l->count - rows) first = l->count - rows;
    if (first < 0) first = 0;
    l->scrolled = 1;
    l->first = first;
    if (l->cursor < first) l->cursor = first;
    if (l->cursor >= first + rows) l->cursor = first + rows - 1;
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
static int s_msg_shown;          /* the current message was presented whole */
static int s_msg_progress;       /* the open message only reports: it has no button (#3387) */
static uint32_t s_unseen_msg_pad; /* held before presentation, until released */
static int s_draw_failed;        /* a present failed to draw an open dialog (#3507) */
static uint64_t s_question;      /* sr_dialog_ui_question while a dialog waits */
static int s_list_shown;         /* the list's rows or its question, whichever is up, was presented */
static int s_shown_choice;       /* dialog_choice() at the last present that drew the dialog */
static int s_shown_top;          /* dialog_top() at that present */
static int s_on_window;          /* the window still shows a dialog, open or not */

/* What the open dialog marks: a message's or a question's button, or the list's row. */
static int dialog_choice(void) {
    if (sr_msgdialog_overlay_active()) return sr_msgdialog_overlay_view()->cursor;
    return s_list.status == SAVELIST_OVERLAY_CONFIRM ? s_list.confirm.cursor : s_list.cursor;
}

/* The open message's lines (#5931), and the hold that keeps them moving. */
#define SCROLL_HOLD_DELAY 20     /* vblanks a direction is held before it repeats */
#define SCROLL_HOLD_STEP  5      /* vblanks between its repeats */
#define SCROLL_STICK      64     /* counts from the middle that move the text */
static DialogUiLines s_msg_lines;
static int s_msg_top;            /* the first line to show */
static int s_msg_end_shown;      /* the message's last line was presented */
static int s_hold_dir;           /* -1 up, 1 down, 0 neither */
static int s_hold_count;         /* vblanks it was held */
static int s_hold_ready;         /* nothing was held at some vblank since the message opened */

static void list_idle(void) {
    const uint32_t held = s_list.pad_prev;
    savelist_overlay_reset(&s_list);
    s_list.pad_prev = held;
    s_list_shown = 0;
}

int sr_dialog_ui_msg_open(const uint16_t *text, int error_mode, uint32_t error_code,
                          uint32_t options, int no_cancel) {
    if (s_draw_failed) return 0;
    if (s_list.status != SAVELIST_OVERLAY_IDLE) return 0;
    if (!sr_msgdialog_overlay_open_request(text, error_mode, error_code, options)) return 0;
    s_msg_no_cancel = no_cancel != 0;
    s_msg_shown = 0;
    s_msg_progress = 0;
    memset(&s_msg_lines, 0, sizeof s_msg_lines);
    s_msg_top = s_msg_end_shown = 0;
    s_hold_dir = s_hold_count = s_hold_ready = 0;
    s_question++;
    return 1;
}

int sr_dialog_ui_progress_only(void) { return s_msg_progress && sr_msgdialog_overlay_active(); }

void sr_dialog_ui_progress(const char *line, unsigned percent) {
    uint16_t text[MSGDIALOG_TEXT_MAX];
    size_t n = 0;
    if (!sr_msgdialog_overlay_active()) return;
    while (*line && n < MSGDIALOG_TEXT_MAX - 24) text[n++] = (unsigned char)*line++;
    text[n++] = '\n';
    text[n++] = '[';
    for (unsigned i = 0; i < 20; i++) text[n++] = (i + 1) * 5 <= percent ? '#' : '-';
    text[n++] = ']';
    text[n] = 0;
    s_msg_progress = 1;
    if (!memcmp(text, sr_msgdialog_overlay_view()->text, (n + 1) * sizeof text[0])) return;
    sr_msgdialog_overlay_abandon();   /* keeps the held pad */
    (void)sr_msgdialog_overlay_open_request(text, 0, 0u, 0u);
    s_msg_shown = 0;
}

int sr_savelist_overlay_open_request(SaveListMode mode, const SaveListEntry *rows, int count,
                                     int focus) {
    if (s_draw_failed) return 0;
    if (!sr_msgdialog_overlay_host()) return 0;
    if (s_list.status != SAVELIST_OVERLAY_IDLE || sr_msgdialog_overlay_active()) return 0;
    s_list_shown = 0;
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

static int msg_question_unseen(void) {
    return !s_msg_shown && sr_msgdialog_overlay_active() && sr_msgdialog_overlay_view()->yesno;
}

int sr_dialog_ui_msg_awaiting_draw(void) {
    return msg_question_unseen() || (s_list.status == SAVELIST_OVERLAY_CONFIRM && !s_list_shown);
}

/* Where the open dialog starts: the first line of a message that scrolls (#5931), or the list's
 * top row, which a finger moves without the cursor (#5933). */
static int dialog_top(void) {
    if (sr_msgdialog_overlay_active()) return s_msg_top;
    return s_list.status == SAVELIST_OVERLAY_OPEN ? savelist_first_row(&s_list) : 0;
}

int sr_dialog_ui_awaiting_draw(void) {
    if (!sr_dialog_ui_active()) return s_on_window;
    if (!(sr_msgdialog_overlay_active() ? s_msg_shown : s_list_shown)) return 1;
    return dialog_choice() != s_shown_choice || dialog_top() != s_shown_top;
}

void sr_dialog_ui_msg_lines(const DialogUiLines *lines) {
    if (!sr_msgdialog_overlay_active()) {
        if (s_list.status == SAVELIST_OVERLAY_OPEN && lines->shown > 0) s_list.page = lines->shown;
        return;
    }
    s_msg_lines = *lines;
    if (lines->first + lines->shown >= lines->total) s_msg_end_shown = 1;
    /* The window may have grown: fewer lines are left to scroll. */
    const int last = lines->total - lines->shown;
    if (s_msg_top > last) s_msg_top = last > 0 ? last : 0;
}

int sr_dialog_ui_msg_top(void) { return s_msg_top; }

int sr_dialog_ui_msg_scrolls(void) {
    return sr_msgdialog_overlay_active() && s_msg_lines.shown < s_msg_lines.total;
}

static void msg_scroll(int by) {
    const int last = s_msg_lines.total - s_msg_lines.shown;
    s_msg_top += by;
    if (s_msg_top > last) s_msg_top = last;
    if (s_msg_top < 0) s_msg_top = 0;
}

/* Move a scrolling message on by a panel, one line kept in view, while its end was not shown yet.
 * Several presses before the next frame move on once: no line is passed over unseen. Returns 0
 * when there is nothing left to show first. */
static int msg_read_on(void) {
    if (!sr_dialog_ui_msg_scrolls() || s_msg_end_shown) return 0;
    if (s_msg_top == s_msg_lines.first) msg_scroll(s_msg_lines.shown > 1 ? s_msg_lines.shown - 1 : 1);
    return 1;
}

/* A key a scrolling message takes for itself: Up and Down, and Cross on Yes before the end was
 * shown, which moves on. Returns 1 when it took the key. */
static int msg_scroll_key(MsgDialogKey key) {
    if (!sr_dialog_ui_msg_scrolls()) return 0;
    if (key == MSGDIALOG_KEY_UP || key == MSGDIALOG_KEY_DOWN) {
        msg_scroll(key == MSGDIALOG_KEY_UP ? -1 : 1);
        return 1;
    }
    const MsgDialogOverlay *d = sr_msgdialog_overlay_view();
    return key == MSGDIALOG_KEY_SELECT && d->yesno && d->cursor == 0 && msg_read_on();
}

void sr_dialog_ui_scroll_held(uint32_t held, uint8_t stick_y) {
    const int up = (held & MSGDIALOG_BTN_UP) || stick_y < 128 - SCROLL_STICK;
    const int down = (held & MSGDIALOG_BTN_DOWN) || stick_y > 128 + SCROLL_STICK;
    const int dir = down - up;
    if (!sr_dialog_ui_msg_scrolls()) return;
    if (!dir) s_hold_ready = 1;
    if (dir != s_hold_dir) {
        s_hold_dir = dir;
        s_hold_count = 0;
        /* A button's own press moved the text already (sr_dialog_ui_pad). */
        if (dir && s_hold_ready && !(held & (MSGDIALOG_BTN_UP | MSGDIALOG_BTN_DOWN))) msg_scroll(dir);
        return;
    }
    if (!dir || !s_hold_ready) return;
    s_hold_count++;
    if (s_hold_count >= SCROLL_HOLD_DELAY && (s_hold_count - SCROLL_HOLD_DELAY) % SCROLL_HOLD_STEP == 0)
        msg_scroll(dir);
}

/* Apply one key to the session's save list. A destructive confirmation (Overwrite / Delete) must
 * be presented at least once before Yes (or moving to Yes) can be accepted, so a burst of queued
 * events cannot commit a delete or overwrite before the confirmation was ever shown (#3507). */
static void savelist_session_press(MsgDialogKey key) {
    if (s_list.status == SAVELIST_OVERLAY_CONFIRM && !s_list_shown &&
        key != MSGDIALOG_KEY_CANCEL)
        return;
    const SaveListStatus before = s_list.status;
    (void)savelist_overlay_press(&s_list, key);
    if (s_list.status != before) {
        s_question++;
        s_list_shown = 0;
    }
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
    const int unseen = msg_question_unseen() || sr_dialog_ui_progress_only();
    s_unseen_msg_pad = unseen ? scripted : s_unseen_msg_pad & scripted;
    if (!unseen && sr_dialog_ui_msg_scrolls()) {
        /* The buttons the scrolling takes never reach the message dialog, not even as held ones:
         * a Cross that moved the text on must not answer when the end comes into view. */
        const uint32_t was = sr_msgdialog_overlay_view()->pad_prev;
        const uint32_t down = (scripted & ~was & ~s_unseen_msg_pad) | pulses;
        uint32_t taken = MSGDIALOG_BTN_UP | MSGDIALOG_BTN_DOWN;
        if (down & MSGDIALOG_BTN_UP) (void)msg_scroll_key(MSGDIALOG_KEY_UP);
        if (down & MSGDIALOG_BTN_DOWN) (void)msg_scroll_key(MSGDIALOG_KEY_DOWN);
        if (down & MSGDIALOG_BTN_CROSS) {
            /* Left or Right in the same sample may move to Yes: the Cross waits for its own. */
            if ((down & (MSGDIALOG_BTN_LEFT | MSGDIALOG_BTN_RIGHT)) ? !s_msg_end_shown
                                                                   : msg_scroll_key(MSGDIALOG_KEY_SELECT))
                taken |= MSGDIALOG_BTN_CROSS;
        }
        s_unseen_msg_pad |= scripted & taken;
        pulses &= ~taken;
    }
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
        if (msg_question_unseen() || sr_dialog_ui_progress_only() ||
            (key == MSGDIALOG_KEY_CANCEL && s_msg_no_cancel)) return;
        if (!msg_scroll_key(key)) sr_msgdialog_overlay_key(key);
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
    /* OK moves a long message on to its end first, as Yes does (#6014). */
    if (sr_msgdialog_overlay_active() && !d->yesno && msg_read_on()) return;
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
}

void sr_dialog_ui_scroll(uint64_t question, int first) {
    if (question != s_question) return;
    if (sr_msgdialog_overlay_active()) {
        if (sr_dialog_ui_msg_scrolls()) msg_scroll(first - s_msg_top);
    } else if (sr_savelist_overlay_active()) {
        savelist_overlay_scroll(&s_list, first);
    }
}

void sr_dialog_ui_drawn(int drawn) {
    if (drawn) {
        if (sr_msgdialog_overlay_active()) s_msg_shown = 1;
        if (sr_savelist_overlay_active()) s_list_shown = 1;
        s_shown_choice = dialog_choice();
        s_shown_top = dialog_top();
        s_on_window = sr_dialog_ui_active();
        return;
    }
    sr_dialog_ui_abandon("the in-game UI pass drew no dialog");
}

void sr_dialog_ui_shown_whole(void) {
    if (sr_msgdialog_overlay_active()) {
        memset(&s_msg_lines, 0, sizeof s_msg_lines);
        s_msg_top = 0;
        s_msg_end_shown = 1;
    }
    sr_dialog_ui_drawn(1);
}

void sr_dialog_ui_unshown(const char *why) {
    const int had_msg = sr_msgdialog_overlay_active();
    const int had_list = sr_savelist_overlay_active();
    if (!had_msg && !had_list) return;
    if (had_msg && sr_msgdialog_overlay_view()->yesno) {
        /* Nobody saw the whole question, so nobody said Yes: No, the button Circle gives, also
         * where the title does not take Circle. This host fallback has no PSP measurement
         * (#3714, #5899). */
        sr_msgdialog_overlay_key(MSGDIALOG_KEY_CANCEL);
        fprintf(stderr, "sceUtilityMsgDialog: question not shown whole; answered NO (UNMEASURED)\n");
    } else if (had_msg) {
        sr_msgdialog_overlay_abandon();
    }
    if (had_msg) s_msg_no_cancel = 0;
    if (had_list) sr_savelist_overlay_abandon();
    s_on_window = 1;   /* the present drew a part of it: the next one takes that off */
    fprintf(stderr, "DIALOG_UI: %s; closing this %s alone, later dialogs are shown\n", why,
            had_list ? "save list" : "message dialog");
}

void sr_dialog_ui_abandon(const char *why) {
    const int had_msg = sr_msgdialog_overlay_active();
    const int had_list = sr_savelist_overlay_active();
    if (had_msg) {
        /* The next Update finds no answer and gives the unshown one (hle_utility.c,
         * msg_dialog_unshown_answer), as for a dialog that never opened. */
        sr_msgdialog_overlay_abandon();
        s_msg_no_cancel = 0;
    }
    if (had_list) sr_savelist_overlay_abandon();
    s_on_window = 0;   /* the failed present replaced it, or no present can */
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

int sr_dialog_ui_host_undrawn(int person) {
    if (dialog_ui_path(getenv("SR_DIALOG_UI"), person, dialog_ui_window_hidden_env(),
                       dialog_ui_automation_env(), 0) == DIALOG_UI_UNSHOWN)
        sr_dialog_ui_abandon("this device cannot draw dialogs");
    return 0;
}

#if defined(SR_DIALOG_UI_SELFTEST) || defined(SR_HLE_THREAD_SELFTEST)
void sr_dialog_ui_reset_draw_failed(void) {
    s_draw_failed = 0;
    s_msg_shown = 0;
    s_unseen_msg_pad = 0;
    s_list_shown = 0;
    s_on_window = 0;
}
#endif
