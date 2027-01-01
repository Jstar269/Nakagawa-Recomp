/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * dialog_ui.h - the system dialogs a person answers in the game window (#3389): when the
 * runtime shows one, the message dialog's cancel rule, and the savedata list chooser.
 *
 * The message dialog's state machine is msgdialog_overlay.c, imported from pataport
 * (src/rt/PROVENANCE.md). This file adds what that import does not carry.
 *
 * Adapted in part from pataport (https://github.com/AlessioGiacobbe/pataport,
 * GPL-3.0-or-later), revision 8c47d59a93d52e25e4611635311ae8b0e7428bd5,
 * src/rt/msgdialog_overlay.h by Danilo Civati: the shape and the names
 * of the instance API (reset, open, press, pad) and of the session API (open request, poll,
 * abandon, active, view), and the rule that the held pad state outlives a request. Modified
 * for Nakagawa Recomp, November 2026: the save list, its questions, the policy and the
 * cancel rule are new here.
 *
 * It adds:
 *
 *   - the policy (dialog_ui_wanted): a dialog waits on a person only when one is at a visible
 *     window. A hidden window (SR_WINDOW_HIDDEN), a headless presenter and an automated run
 *     keep the answer the runtime gave before there was a dialog UI, at once, so no test or
 *     route waits. SR_DIALOG_UI=1 shows the dialogs there too (a pad script then answers them);
 *     SR_DIALOG_UI=0 never shows them.
 *   - the save list chooser (savelist_overlay_*): the rows of a LISTLOAD, LISTSAVE or
 *     LISTDELETE dialog with a cursor. Cross chooses the row, Circle cancels the dialog. A
 *     LISTSAVE onto a row that holds a save and every LISTDELETE first ask "Overwrite?" or
 *     "Delete?" on a message dialog whose cursor starts on No, so nothing is replaced or
 *     deleted by one press.
 *   - the session the runtime uses (sr_dialog_ui_*, sr_savelist_overlay_*): the pad and the
 *     window's keys go to whichever dialog is open. Scheduler thread only, like the keyboard's
 *     session (osk_overlay.h). Nothing here waits, so guest time keeps running under a dialog.
 *
 * Like the keyboard, the instance API is pure C with no host dependency, so it is tested
 * without a window (tests/native/dialog_ui_selftest.c). The presenter only draws the views
 * (gpu_sdl3vk/ace_ui.c).
 */
#ifndef SR_DIALOG_UI_H
#define SR_DIALOG_UI_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "msgdialog_overlay.h"

/* ---- policy ------------------------------------------------------------------------------- */

/* Whether a dialog should wait on a person. `setting` is SR_DIALOG_UI: "0" never, any other
 * value always, unset or empty the default: only with a person at a visible window
 * (`interactive`, gui_interactive), which is not hidden and not driven by automation. The
 * caller still needs a presenter that can draw the dialog. Inline, so the presenter's selftest
 * (gui-present-selftest), which links no dialog code, compiles the rule it wires up. */
static inline int dialog_ui_wanted(const char *setting, int interactive, int window_hidden,
                                   int automation) {
    if (setting && setting[0]) return strcmp(setting, "0") != 0;
    return interactive && !window_hidden && !automation;
}

/* The smallest game window a person can make, in the window's own units: the size of the PSP's
 * picture. Every dialog, save list and keyboard is drawn whole at it, at a size that can be read
 * (ace_ui_selftest). The presenters set it as the window's minimum size; where the system gives
 * a smaller window all the same, the dialogs are drawn smaller, down to the layout's floor. */
#define DIALOG_UI_WINDOW_MIN_W 480
#define DIALOG_UI_WINDOW_MIN_H 272

/* What becomes of a dialog in this kind of run. */
typedef enum {
    DIALOG_UI_AT_ONCE,   /* nobody is asked: the default answer, at the first Update */
    DIALOG_UI_WINDOW,    /* the window shows it and waits */
    DIALOG_UI_UNSHOWN    /* a person sits at a window that cannot draw it: a system message box
                          * asks it, and where none opens a question gets No (#5899) */
} DialogUiPath;

/* `can_draw`: the presenter draws dialogs: the Vulkan window while its renderer works, and the
 * GDI window. SR_DIALOG_UI=1 in a run without a person asks for the dialogs, not for another
 * answer where nothing can draw them. */
static inline DialogUiPath dialog_ui_path(const char *setting, int interactive, int window_hidden,
                                          int automation, int can_draw) {
    if (!dialog_ui_wanted(setting, interactive, window_hidden, automation)) return DIALOG_UI_AT_ONCE;
    if (can_draw) return DIALOG_UI_WINDOW;
    return dialog_ui_wanted(NULL, interactive, window_hidden, automation) ? DIALOG_UI_UNSHOWN
                                                                          : DIALOG_UI_AT_ONCE;
}

/* Whether a system message box may ask a dialog the window cannot draw (gui.c,
 * gui_dialog_box_show): only with a person at a visible window, the default rule. A hidden
 * window, a headless presenter and an automated run never get one, whatever SR_DIALOG_UI says:
 * SR_DIALOG_UI=1 asks for the drawn dialogs, and a box nobody sees would wait for ever. */
static inline int dialog_ui_box_allowed(const char *setting, int interactive, int window_hidden,
                                        int automation) {
    if (setting && setting[0] && strcmp(setting, "0") == 0) return 0;
    return dialog_ui_wanted(NULL, interactive, window_hidden, automation);
}

/* SR_WINDOW_HIDDEN, as the presenters read it: the window was made hidden for a headless route. */
static inline int dialog_ui_window_hidden_env(void) {
    const char *hidden = getenv("SR_WINDOW_HIDDEN");
    return hidden && hidden[0] && strcmp(hidden, "0") != 0;
}

/* A run something other than a person drives: a pad script, a fixed pad pattern, a timed exit,
 * a pause script, or a recording or replay of input. Its dialogs keep the answer given at
 * once, so a route recorded before there was a dialog UI still replays (#3389). A recording a
 * person plays (SR_RECORD_PLAYED, #4969) is theirs to answer. */
static inline int dialog_ui_automation_env(void) {
    const char *played = getenv("SR_RECORD_PLAYED");
    static const char *const names[] = { "SR_PADSCRIPT", "SR_PAD", "SR_EXIT_AT_VBLANK",
                                         "SR_PAUSE_SCRIPT", "SR_RECORD", "SR_REPLAY" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = getenv(names[i]);
        if (played && strcmp(played, "1") == 0 && strcmp(names[i], "SR_RECORD") == 0) continue;
        if (value && value[0]) return 1;
    }
    return 0;
}

/* Whether nobody may be there to answer a system message box (gui.c, gui_dialog_box_allowed), the
 * one place that asks. An automated run (above) is one; so is every run with a variable that
 * ends it by itself, feeds it answers or input, takes its measurements unattended or puts it on
 * the deterministic clock. A box holds the scheduler's thread, so in such a run no timed exit
 * and no watchdog could end it. A drawn dialog does not ask this: it holds nothing, and a person
 * who plays a save state answers it. tools/test_env_registry.py holds the list to the registry.
 *
 * One run with the deterministic clock is watched: the session a person plays and records. The
 * launcher starts it with SR_RECORD, SR_RECORD_PLAYED=1 and SR_DETERMINISTIC_CLOCK=1 together
 * (src/core/nk_launch.c, #4969), so there SR_RECORD_PLAYED=1 decides and the clock does not
 * count. Every other name on the list still does. */
#define DIALOG_UI_UNWATCHED_ENV(X) \
    X("SR_DETERMINISTIC_CLOCK") X("SR_GE_CAPTURE_EXIT") X("SR_HEADLESS") \
    X("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES") X("SR_LOADSTATE") X("SR_NOINPUT") X("SR_OSK_SCRIPT") \
    X("SR_PERF_FRAMES") X("SR_SAVEDATA_LIST_SELECT") X("SR_SAVESTATE_AT") X("SR_VIDEOREC_START") \
    X("SR_WATCHDOG_EXIT")
static inline int dialog_ui_unwatched_env(void) {
#define DIALOG_UI_UNWATCHED_NAME(name) name,
    static const char *const names[] = { DIALOG_UI_UNWATCHED_ENV(DIALOG_UI_UNWATCHED_NAME) };
#undef DIALOG_UI_UNWATCHED_NAME
    const char *record = getenv("SR_RECORD"), *played = getenv("SR_RECORD_PLAYED");
    const int person_records = record && record[0] && played && strcmp(played, "1") == 0;
    if (dialog_ui_automation_env()) return 1;
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        const char *value = getenv(names[i]);
        if (person_records && strcmp(names[i], "SR_DETERMINISTIC_CLOCK") == 0) continue;
        if (value && value[0] && strcmp(value, "0") != 0) return 1;
    }
    return 0;
}

/* gui_dialog_host for a presenter that draws no dialogs and can open no message box (the
 * Nintendo 3DS build): always 0. `person` is 1 while someone holds the device or sits at the
 * window. Then, unless the run is hidden or automated, it first latches that the window cannot
 * show dialogs (sr_dialog_ui_abandon), so a question nobody can see gets No and never the game's
 * default button, a save list is cancelled (hle_utility.c, SAVEDATA_LIST_UNSEEN) and the log
 * names the question, as at a desktop window that cannot draw (#5899). Hidden and automated runs
 * keep the answer given at once. */
int sr_dialog_ui_host_undrawn(int person);

/* ---- the save list chooser: instance API, no host dependency ---------------------------- */

#define SAVELIST_ROWS_MAX  99    /* a saveNameList holds at most this many rows (savedata.c) */
#define SAVELIST_NAME_MAX  24    /* a saveName is at most 20 bytes */
#define SAVELIST_TITLE_MAX 128   /* PARAM.SFO SAVEDATA_TITLE: UTF-8, NUL-terminated */
#define SAVELIST_WHEN_MAX  20    /* "2026-11-30 21:05" */
#define SAVELIST_PAGE_ROWS 6     /* the window shows at most this many rows at once */

typedef enum {
    SAVELIST_MODE_LOAD,     /* LISTLOAD: Cross loads the row */
    SAVELIST_MODE_SAVE,     /* LISTSAVE: Cross saves to the row, after "Overwrite?" on a save */
    SAVELIST_MODE_DELETE    /* LISTDELETE: Cross deletes the row, after "Delete?" */
} SaveListMode;

typedef struct {
    char name[SAVELIST_NAME_MAX];     /* the saveName the row stands for */
    char title[SAVELIST_TITLE_MAX];   /* the save's own title, or "" */
    char when[SAVELIST_WHEN_MAX];     /* when it was saved, or "" */
    int  exists;                      /* 0: a LISTSAVE row with no save yet */
} SaveListEntry;

typedef enum {
    SAVELIST_OVERLAY_IDLE,       /* no request */
    SAVELIST_OVERLAY_OPEN,       /* the person is moving through the rows */
    SAVELIST_OVERLAY_CONFIRM,    /* the overwrite or delete question is up (confirm below) */
    SAVELIST_OVERLAY_CHOSEN,     /* a row was chosen; the next poll hands it over */
    SAVELIST_OVERLAY_CANCELLED   /* the person backed out of the list */
} SaveListStatus;

typedef struct {
    SaveListStatus status;
    SaveListMode   mode;
    int            count;                      /* rows in use */
    int            cursor;                     /* the highlighted row */
    int            scrolled;                   /* a finger put `first` on top (savelist_overlay_scroll) */
    int            first;                      /* the top row while scrolled */
    int            page;                       /* rows the last frame showed at once; 0 before it */
    SaveListEntry  rows[SAVELIST_ROWS_MAX];
    MsgDialogOverlay confirm;                  /* open while status is CONFIRM */
    uint32_t       pad_prev;                   /* scripted pad bits seen by the last feed */
} SaveListOverlay;

/* Clear to IDLE. Every other call requires an instance that was reset or opened before. */
void savelist_overlay_reset(SaveListOverlay *l);

/* Open a request over `count` rows (clamped to SAVELIST_ROWS_MAX) with the cursor on `focus`
 * (clamped to the rows). With no row the request stays IDLE. */
void savelist_overlay_open(SaveListOverlay *l, SaveListMode mode, const SaveListEntry *rows,
                           int count, int focus);

/* Apply one key. Returns 1 when the state changed. Up and Down move the cursor and stop at the
 * ends; Cross chooses, or asks first (above); Circle cancels the list, or answers No to the
 * question, which returns to the rows. */
int savelist_overlay_press(SaveListOverlay *l, MsgDialogKey key);

/* A row's words: the save's own title, else its saveName (a save named by the game name alone
 * has neither, and takes `unnamed`); a row with no save takes `empty`. */
static inline const char *savelist_entry_words(const SaveListEntry *e, const char *empty,
                                               const char *unnamed) {
    if (!e->exists) return empty;
    return e->title[0] ? e->title : e->name[0] ? e->name : unnamed;
}

/* The top row of a frame that shows `rows` rows at once: the one a finger scrolled to, else the
 * one that keeps the cursor in the middle, always within the list and with the cursor in view.
 * Inline, as dialog_ui_wanted is. */
static inline int savelist_first_row_of(const SaveListOverlay *l, int rows) {
    int first = l->scrolled ? l->first : l->cursor - rows / 2;
    if (first > l->cursor) first = l->cursor;
    if (first <= l->cursor - rows) first = l->cursor - rows + 1;
    if (first > l->count - rows) first = l->count - rows;
    return first < 0 ? 0 : first;
}

/* The rows shown at once: fewer than SAVELIST_PAGE_ROWS in a small window. */
static inline int savelist_page_rows(const SaveListOverlay *l) {
    return l->page > 0 ? l->page : SAVELIST_PAGE_ROWS;
}

/* The top row of the last frame. */
static inline int savelist_first_row(const SaveListOverlay *l) {
    return savelist_first_row_of(l, savelist_page_rows(l));
}

/* Put row `first` on top (clamped to the list), as a finger drags it. The cursor moves only as far
 * as it must to stay among the rows shown, so Cross never takes a row nobody sees. Up and Down
 * let the rows follow the cursor again. */
void savelist_overlay_scroll(SaveListOverlay *l, int first);

/* Feed the pad every vblank, as msgdialog_overlay_pad: every rising edge applies one key. */
void savelist_overlay_pad(SaveListOverlay *l, uint32_t scripted, uint32_t pulses);

/* 0 while the request is not settled; 1 when a row was chosen (its index in *row when row is
 * not NULL); 2 when the person cancelled. */
int savelist_overlay_result(const SaveListOverlay *l, int *row);

/* ---- touch: what a finger can tap ---------------------------------------------------------- */

/* A tap's target: a button of a question or message, or DIALOG_TAP_ROW + the row in the list. */
enum { DIALOG_TAP_NONE = -1, DIALOG_TAP_YES = 0 /* or OK */, DIALOG_TAP_NO = 1, DIALOG_TAP_ROW = 2 };

/* Where a drawn frame put them, in the pixels of the image it was drawn on (ace_ui_dialog_hits):
 * left, top, exclusive right, exclusive bottom. A zero rectangle is empty. */
typedef struct DialogHitMap {
    uint64_t question;                 /* sr_dialog_ui_question of the frame; 0 for no dialog */
    int rows;                          /* rows in the whole list, or lines in a message that
                                        * scrolls; 0 for neither */
    int first;                         /* the row row[0] shows, or the first line shown */
    int shown;                         /* rows or lines shown at once */
    int button[2][4];                  /* Yes or OK, No */
    int row[SAVELIST_PAGE_ROWS][4];
    int text[4];                       /* where a drag scrolls a long message: its panel, down to
                                        * the buttons */
    float line;                        /* and how far apart its lines are */
} DialogHitMap;

static inline int dialog_hit_target(const DialogHitMap *h, double x, double y) {
    for (int i = 0; i < 2 + SAVELIST_PAGE_ROWS; i++) {
        const int *r = i < 2 ? h->button[i] : h->row[i - 2];
        if (x >= r[0] && x < r[2] && y >= r[1] && y < r[3])
            return i < 2 ? i : DIALOG_TAP_ROW + h->first + i - 2;
    }
    return DIALOG_TAP_NONE;
}

/* ---- session API: the process-wide dialogs ----------------------------------------------- */

/* Open the message dialog for a title's message (sr_msgdialog_overlay_open_request), with the
 * caller's rule for Circle: `no_cancel` set, Circle and Esc do nothing and the person must
 * choose a button. Returns 1 when the request was opened. */
int sr_dialog_ui_msg_open(const uint16_t *text, int error_mode, uint32_t error_code,
                          uint32_t options, int no_cancel);

/* Turn the open message into a progress window (#3387): `line`, then a bar at `percent`. It has
 * no button, and no press answers it or carries over to the next dialog. */
void sr_dialog_ui_progress(const char *line, unsigned percent);
/* 1 while the open message only shows progress. */
int sr_dialog_ui_progress_only(void);

/* Open the save list. Returns 1 when the request was opened: the message dialog's host is set
 * (sr_msgdialog_overlay_host), no dialog is open and there is a row. */
int sr_savelist_overlay_open_request(SaveListMode mode, const SaveListEntry *rows, int count,
                                     int focus);

/* 0 while the person has not settled the list; then 1 with the chosen row's saveName in `name`
 * (at most cap bytes with its terminator), or 2 when they cancelled. Either closes the request. */
int sr_savelist_overlay_poll(char *name, int cap);

/* Close the list without an answer; a late choice is discarded. */
void sr_savelist_overlay_abandon(void);

/* 1 while the list (or its question) waits for the person. */
int sr_savelist_overlay_active(void);

/* The list as the presenter draws it. */
const SaveListOverlay *sr_savelist_overlay_view(void);

/* 1 while the message dialog or the save list waits for the person. */
int sr_dialog_ui_active(void);

/* A Yes/No message, or the save list's question, is awaiting its first complete presentation. It
 * takes no Yes yet, and input from before that presentation is dropped. */
int sr_dialog_ui_msg_awaiting_draw(void);

/* 1 while the window does not show the dialogs as they stand: a message of any kind, the list's
 * rows or its question was not presented yet, its cursor, a long message's lines or the list's
 * rows moved since, or a dialog that closed is still on screen. The display then shows the
 * current picture again (hle_display.c), because the title may show no new one while it waits. A
 * moved cursor does not hold input back: only a question's first presentation does
 * (sr_dialog_ui_msg_awaiting_draw). */
int sr_dialog_ui_awaiting_draw(void);

/* A message longer than its panel scrolls (#5931). The presenter wraps it, so it says after a
 * present which of its lines were shown; the session keeps the first line to show next. */
typedef struct {
    int first;                   /* the first line shown, from 0 */
    int shown;                   /* lines shown at once */
    int total;                   /* lines the message wraps to; more than `shown` when it scrolls */
} DialogUiLines;

/* What a present did with the open message dialog or save list. FAILED is the display's: the
 * device, the pass, a framebuffer or the fonts did not work, so no later dialog can be shown
 * either. NO_ROOM and NO_GLYPH are this one question's: the display drew, and the next dialog can
 * be shown (#5931). */
typedef enum {
    DIALOG_UI_FAILED = 0,
    DIALOG_UI_DRAWN,
    DIALOG_UI_NO_ROOM,               /* the window is too small for the dialog */
    DIALOG_UI_NO_GLYPH               /* the UI fonts have no picture for one of its characters */
} DialogUiResult;
typedef struct {
    DialogUiResult result;
    DialogUiLines lines;                 /* the message's lines, or the list's rows: which of how
                                          * many were shown */
} DialogUiReport;

/* The open message's lines as the frame about to be acknowledged by sr_dialog_ui_drawn(1) showed
 * them. While it scrolls, Up and Down move the text and Left and Right the cursor; and Yes is
 * taken only once the message's end was shown: until then Cross on Yes moves on to the next
 * lines, one panel for each frame that showed one, so nobody confirms a question whose end they
 * have not seen. A tap on OK moves on the same way (#6014); Cross on OK, No and Circle always
 * answer. For the save list it is the rows shown, which a finger scrolls by. */
void sr_dialog_ui_msg_lines(const DialogUiLines *lines);
/* The message's first line to show. */
int sr_dialog_ui_msg_top(void);
/* 1 while the open message scrolls. */
int sr_dialog_ui_msg_scrolls(void);
/* Feed the held buttons and the left stick's vertical byte (128 is the middle) every vblank: a
 * long message moves with the stick, and keeps moving while the stick, Up or Down is held. What
 * was held when the message opened does nothing until it is let go. */
void sr_dialog_ui_scroll_held(uint32_t held, uint8_t stick_y);

/* Pad and keyboard input for whichever dialog is open. The pad is fed every vblank, open or
 * not, so both sessions keep their held state current. */
void sr_dialog_ui_pad(uint32_t scripted, uint32_t pulses);
void sr_dialog_ui_key(MsgDialogKey key);

/* Which question the person is looking at: a number that changes with every dialog, and each time
 * the save list asks about a row or goes back to its rows. 0 while nothing waits. A touch carries
 * the number of the frame it was made on, so one meant for an earlier picture does nothing. */
uint64_t sr_dialog_ui_question(void);

/* A finger tapped `target` (DIALOG_TAP_*) on `question`: a button gives that answer, a row is
 * chosen as Cross chooses it, so a save that would be overwritten or deleted is still asked about.
 * Like a key, it answers nothing before the question was presented. */
void sr_dialog_ui_tap(uint64_t question, int target);

/* A finger dragged the save list of `question` until row `first` is on top, or its long message
 * until line `first` is (#6014). */
void sr_dialog_ui_scroll(uint64_t question, int first);

/* Report whether a present drew and presented the open dialog (f.dialog or f.save_list in gui.c,
 * ace_ui_record + sdl3vk present; #3507). On a failed draw (drawn == 0): abandons any open message
 * dialog and save list at once so the pad returns to the title and the pause is no longer refused,
 * marks dialog drawing unavailable for the rest of the run so later dialogs answer at once, and
 * logs the failure once by name. On a successful presentation (drawn != 0), marks the open
 * message, list or list question as presented as it stands, so a question may take Yes; with
 * none open, that the window no longer shows one. */
void sr_dialog_ui_drawn(int drawn);
/* The person was shown the open dialog whole some other way than by a frame (the system message
 * box, gui.c): as sr_dialog_ui_drawn(1), and a message that scrolled in the window has no lines
 * left to show, so its Yes is taken. */
void sr_dialog_ui_shown_whole(void);
/* Latch the reason the host cannot show dialogs and abandon any open dialog. */
void sr_dialog_ui_abandon(const char *why);

/* The display works but cannot show the open question whole (`why`): close this one alone and say
 * so once. A question gets No, also where the title does not take Circle, since nobody saw it
 * whole (#5899); a message gets no answer of its own and a list no choice. The next dialog opens
 * as usual (#5931). */
void sr_dialog_ui_unshown(const char *why);

/* 1 once a present failed to draw an open dialog in this run. */
int sr_dialog_ui_draw_failed(void);

#if defined(SR_DIALOG_UI_SELFTEST) || defined(SR_HLE_THREAD_SELFTEST)
/* Reset the draw-failed latch for tests that run multiple scenarios in one process. */
void sr_dialog_ui_reset_draw_failed(void);
#endif

#endif /* SR_DIALOG_UI_H */
