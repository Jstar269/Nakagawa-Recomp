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

/* What becomes of a dialog in this kind of run. */
typedef enum {
    DIALOG_UI_AT_ONCE,   /* nobody is asked: the default answer, at the first Update */
    DIALOG_UI_WINDOW,    /* the window shows it and waits */
    DIALOG_UI_UNSHOWN    /* a person sits at a window that cannot draw it: a question gets No (#5899) */
} DialogUiPath;

/* `can_draw`: the presenter draws dialogs (the GDI window does not). SR_DIALOG_UI=1 in a run without
 * a person asks for the dialogs, not for another answer where nothing can draw them. */
static inline DialogUiPath dialog_ui_path(const char *setting, int interactive, int window_hidden,
                                          int automation, int can_draw) {
    if (!dialog_ui_wanted(setting, interactive, window_hidden, automation)) return DIALOG_UI_AT_ONCE;
    if (can_draw) return DIALOG_UI_WINDOW;
    return dialog_ui_wanted(NULL, interactive, window_hidden, automation) ? DIALOG_UI_UNSHOWN
                                                                          : DIALOG_UI_AT_ONCE;
}

/* ---- the save list chooser: instance API, no host dependency ---------------------------- */

#define SAVELIST_ROWS_MAX  99    /* a saveNameList holds at most this many rows (savedata.c) */
#define SAVELIST_NAME_MAX  24    /* a saveName is at most 20 bytes */
#define SAVELIST_TITLE_MAX 128   /* PARAM.SFO SAVEDATA_TITLE: UTF-8, NUL-terminated */
#define SAVELIST_WHEN_MAX  20    /* "2026-11-30 21:05" */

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

/* Feed the pad every vblank, as msgdialog_overlay_pad: every rising edge applies one key. */
void savelist_overlay_pad(SaveListOverlay *l, uint32_t scripted, uint32_t pulses);

/* 0 while the request is not settled; 1 when a row was chosen (its index in *row when row is
 * not NULL); 2 when the person cancelled. */
int savelist_overlay_result(const SaveListOverlay *l, int *row);

/* ---- session API: the process-wide dialogs ----------------------------------------------- */

/* Open the message dialog for a title's message (sr_msgdialog_overlay_open_request), with the
 * caller's rule for Circle: `no_cancel` set, Circle and Esc do nothing and the person must
 * choose a button. Returns 1 when the request was opened. */
int sr_dialog_ui_msg_open(const uint16_t *text, int error_mode, uint32_t error_code,
                          uint32_t options, int no_cancel);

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
 * rows or its question was not presented yet, its cursor moved since, or a dialog that closed is
 * still on screen. The display then shows the current picture again (hle_display.c), because the
 * title may show no new one while it waits. A moved cursor does not hold input back: only a
 * question's first presentation does (sr_dialog_ui_msg_awaiting_draw). */
int sr_dialog_ui_awaiting_draw(void);

/* Pad and keyboard input for whichever dialog is open. The pad is fed every vblank, open or
 * not, so both sessions keep their held state current. */
void sr_dialog_ui_pad(uint32_t scripted, uint32_t pulses);
void sr_dialog_ui_key(MsgDialogKey key);

/* Report whether a present drew and presented the open dialog (f.dialog or f.save_list in gui.c,
 * ace_ui_record + sdl3vk present; #3507). On a failed draw (drawn == 0): abandons any open message
 * dialog and save list at once so the pad returns to the title and the pause is no longer refused,
 * marks dialog drawing unavailable for the rest of the run so later dialogs answer at once, and
 * logs the failure once by name. On a successful presentation (drawn != 0), marks the open
 * message, list or list question as presented as it stands, so a question may take Yes; with
 * none open, that the window no longer shows one. */
void sr_dialog_ui_drawn(int drawn);
/* The present drew, but not the whole of the open dialog (a message longer than the panel, an
 * empty one, or buttons outside a small window). Closes that dialog as a failed draw does, since
 * nothing is confirmed unseen, and leaves the later dialogs to be shown. */
void sr_dialog_ui_not_whole(void);
/* Latch the reason the host cannot show dialogs and abandon any open dialog. */
void sr_dialog_ui_abandon(const char *why);

/* 1 once a present failed to draw an open dialog in this run. */
int sr_dialog_ui_draw_failed(void);

#if defined(SR_DIALOG_UI_SELFTEST) || defined(SR_HLE_THREAD_SELFTEST)
/* Reset the draw-failed latch for tests that run multiple scenarios in one process. */
void sr_dialog_ui_reset_draw_failed(void);
#endif

#endif /* SR_DIALOG_UI_H */
