/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * dialog_ui_selftest.c - the in-window system dialogs' own rules (src/rt/dialog_ui.c, #3389):
 * when a dialog waits on a person (a hidden or automated run never does), the save list
 * chooser (moving, choosing a row, cancelling, the overwrite and delete questions with the
 * cursor on No), one press per pad sample, the message dialog that refuses Circle, and the
 * session the HLE dialogs poll. Pure C with no window, no SDL and no game data, so it runs on
 * every host. Synthetic rows only.
 *
 * Adapted in part from pataport (https://github.com/AlessioGiacobbe/pataport,
 * GPL-3.0-or-later), revision 8c47d59a93d52e25e4611635311ae8b0e7428bd5,
 * tests/native/msgdialog_overlay_selftest.c by Danilo Civati: the CHECK macro, the check and
 * failure counters and the units() helper. Modified for Nakagawa Recomp, November 2026: every
 * case is new here.
 */
#ifndef SR_DIALOG_UI_SELFTEST
#define SR_DIALOG_UI_SELFTEST 1
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* setenv, unsetenv */
#endif
#include "dialog_ui.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_checks;
static int s_failures;

#define CHECK(cond, msg)                                                  \
    do {                                                                  \
        s_checks++;                                                       \
        if (!(cond)) {                                                    \
            s_failures++;                                                 \
            fprintf(stderr, "FAIL: %s (%s:%d)\n", msg, __FILE__, __LINE__); \
        }                                                                 \
    } while (0)

static SaveListEntry s_rows[4];

static void rows_build(void) {
    static const char *const names[] = { "SLOT1", "SLOT2", "SLOT3", "SLOT4" };
    memset(s_rows, 0, sizeof s_rows);
    for (int i = 0; i < 4; i++) {
        snprintf(s_rows[i].name, sizeof s_rows[i].name, "%s", names[i]);
        s_rows[i].exists = i != 3;                 /* SLOT4 holds no save yet */
        if (s_rows[i].exists) {
            snprintf(s_rows[i].title, sizeof s_rows[i].title, "Synthetic save %d", i + 1);
            snprintf(s_rows[i].when, sizeof s_rows[i].when, "2026-11-3%d 12:00", i);
        }
    }
}

static const uint16_t *units(const char *ascii) {
    static uint16_t out[64];
    int n = 0;
    while (ascii[n] && n < 63) {
        out[n] = (uint16_t)(unsigned char)ascii[n];
        n++;
    }
    out[n] = 0;
    return out;
}

static int confirm_says(const SaveListOverlay *l, const char *ascii) {
    const size_t n = strlen(ascii);
    if (l->confirm.len != (int)n) return 0;
    for (size_t i = 0; i < n; i++)
        if (l->confirm.text[i] != (uint16_t)(unsigned char)ascii[i]) return 0;
    return 1;
}

static void test_policy(void) {
    CHECK(dialog_ui_wanted(NULL, 1, 0, 0) == 1, "a person at a visible window answers the dialog");
    CHECK(dialog_ui_wanted(NULL, 1, 1, 0) == 0,
          "a hidden window (SR_WINDOW_HIDDEN) keeps the answer given at once");
    CHECK(dialog_ui_wanted(NULL, 0, 0, 0) == 0, "a headless presenter keeps the answer given at once");
    CHECK(dialog_ui_wanted(NULL, 1, 0, 1) == 0, "an automated run keeps the answer given at once");
    CHECK(dialog_ui_wanted("", 1, 1, 0) == 0, "an empty SR_DIALOG_UI is the default");
    CHECK(dialog_ui_wanted("1", 0, 1, 1) == 1, "SR_DIALOG_UI=1 shows the dialog in a hidden, scripted run");
    CHECK(dialog_ui_wanted("0", 1, 0, 0) == 0, "SR_DIALOG_UI=0 never shows it");

    static const struct {
        const char *setting;
        int interactive, hidden, automation;
        DialogUiPath draws, cannot_draw;
        int box;                         /* a system message box may ask instead (dialog_ui_box_allowed) */
        const char *run;
    } runs[] = {
        { NULL, 1, 0, 0, DIALOG_UI_WINDOW,  DIALOG_UI_UNSHOWN, 1, "path: a person at a visible window" },
        { "1",  1, 0, 0, DIALOG_UI_WINDOW,  DIALOG_UI_UNSHOWN, 1, "path: a person who asked for the dialogs" },
        { "0",  1, 0, 0, DIALOG_UI_AT_ONCE, DIALOG_UI_AT_ONCE, 0, "path: SR_DIALOG_UI=0" },
        { NULL, 1, 1, 0, DIALOG_UI_AT_ONCE, DIALOG_UI_AT_ONCE, 0, "path: a hidden window" },
        { NULL, 0, 0, 0, DIALOG_UI_AT_ONCE, DIALOG_UI_AT_ONCE, 0, "path: a headless presenter" },
        { NULL, 1, 0, 1, DIALOG_UI_AT_ONCE, DIALOG_UI_AT_ONCE, 0, "path: a scripted run" },
        { "1",  1, 1, 0, DIALOG_UI_WINDOW,  DIALOG_UI_AT_ONCE, 0, "path: a hidden window with SR_DIALOG_UI=1" },
        { "1",  0, 0, 0, DIALOG_UI_WINDOW,  DIALOG_UI_AT_ONCE, 0, "path: a headless presenter with SR_DIALOG_UI=1" },
        { "1",  1, 0, 1, DIALOG_UI_WINDOW,  DIALOG_UI_AT_ONCE, 0, "path: a scripted run with SR_DIALOG_UI=1" },
        { "1",  0, 1, 1, DIALOG_UI_WINDOW,  DIALOG_UI_AT_ONCE, 0, "path: a hidden, headless, scripted run with SR_DIALOG_UI=1" },
    };
    for (size_t i = 0; i < sizeof runs / sizeof runs[0]; i++) {
        CHECK(dialog_ui_path(runs[i].setting, runs[i].interactive, runs[i].hidden, runs[i].automation, 1) ==
                  runs[i].draws, runs[i].run);
        CHECK(dialog_ui_path(runs[i].setting, runs[i].interactive, runs[i].hidden, runs[i].automation, 0) ==
                  runs[i].cannot_draw, runs[i].run);
        /* MUTANT: dialog_ui_box_allowed returns dialog_ui_wanted(setting, ...) -- the runs that
         * nobody watches get a box with SR_DIALOG_UI=1. */
        CHECK(dialog_ui_box_allowed(runs[i].setting, runs[i].interactive, runs[i].hidden,
                                    runs[i].automation) == runs[i].box, runs[i].run);
    }
}

static void test_list_moves_and_load(void) {
    SaveListOverlay l;
    int row = -1;
    savelist_overlay_reset(&l);
    CHECK(l.status == SAVELIST_OVERLAY_IDLE && savelist_overlay_result(&l, &row) == 0, "reset: idle");
    savelist_overlay_open(&l, SAVELIST_MODE_LOAD, s_rows, 0, 0);
    CHECK(l.status == SAVELIST_OVERLAY_IDLE, "a list with no row does not open");

    savelist_overlay_open(&l, SAVELIST_MODE_LOAD, s_rows, 3, 1);
    CHECK(l.status == SAVELIST_OVERLAY_OPEN && l.count == 3 && l.cursor == 1,
          "open: the cursor starts on the focus row");
    CHECK(strcmp(l.rows[2].name, "SLOT3") == 0 && strcmp(l.rows[0].title, "Synthetic save 1") == 0,
          "open: the rows are copied");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_UP) == 1 && l.cursor == 0, "Up moves to the row above");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_UP) == 0 && l.cursor == 0, "Up stops at the first row");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_DOWN) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_DOWN) == 1 && l.cursor == 2,
          "Down moves to the last row");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_DOWN) == 0 && l.cursor == 2, "Down stops at the last row");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_LEFT) == 0 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_RIGHT) == 0 && l.status == SAVELIST_OVERLAY_OPEN,
          "Left and Right do nothing in the list");
    CHECK(savelist_overlay_result(&l, &row) == 0, "nothing is chosen while the person moves");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && l.status == SAVELIST_OVERLAY_CHOSEN,
          "LISTLOAD: Cross chooses the row at once");
    CHECK(savelist_overlay_result(&l, &row) == 1 && row == 2, "the chosen row is the cursor's");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_UP) == 0 && l.cursor == 2,
          "a settled list takes no more keys");

    savelist_overlay_open(&l, SAVELIST_MODE_LOAD, s_rows, 3, 99);
    CHECK(l.cursor == 2, "a focus past the rows is clamped to the last row");
    savelist_overlay_open(&l, SAVELIST_MODE_LOAD, s_rows, 3, -4);
    CHECK(l.cursor == 0, "a negative focus is clamped to the first row");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_CANCEL) == 1 && l.status == SAVELIST_OVERLAY_CANCELLED &&
              savelist_overlay_result(&l, &row) == 2,
          "Circle cancels the list");
}

static void test_list_overwrite_and_delete(void) {
    SaveListOverlay l;
    int row = -1;
    savelist_overlay_reset(&l);

    /* LISTSAVE to a row with no save yet changes nothing that exists: no question. */
    savelist_overlay_open(&l, SAVELIST_MODE_SAVE, s_rows, 4, 3);
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && savelist_overlay_result(&l, &row) == 1 &&
              row == 3,
          "LISTSAVE: Cross on an empty row saves there at once");

    /* LISTSAVE onto a save asks first, with the cursor on No. */
    savelist_overlay_open(&l, SAVELIST_MODE_SAVE, s_rows, 4, 0);
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && l.status == SAVELIST_OVERLAY_CONFIRM,
          "LISTSAVE: Cross on a save opens the question");
    CHECK(confirm_says(&l, "Overwrite this save data?") && l.confirm.yesno == 1 && l.confirm.cursor == 1,
          "the overwrite question is yes/no with the cursor on No");
    CHECK(savelist_overlay_result(&l, &row) == 0, "nothing is chosen while the question is up");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && l.status == SAVELIST_OVERLAY_OPEN &&
              savelist_overlay_result(&l, &row) == 0 && l.cursor == 0,
          "Cross on the default No returns to the rows and overwrites nothing");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_CANCEL) == 1 && l.status == SAVELIST_OVERLAY_OPEN,
          "Circle answers the question No and returns to the rows");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_LEFT) == 1 && l.confirm.cursor == 0 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 &&
              savelist_overlay_result(&l, &row) == 1 && row == 0,
          "moving to Yes and pressing Cross confirms the overwrite");

    /* LISTDELETE always asks. */
    savelist_overlay_open(&l, SAVELIST_MODE_DELETE, s_rows, 3, 1);
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && l.status == SAVELIST_OVERLAY_CONFIRM &&
              confirm_says(&l, "Delete this save data?") && l.confirm.cursor == 1,
          "LISTDELETE: Cross opens the delete question with the cursor on No");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 && l.status == SAVELIST_OVERLAY_OPEN &&
              savelist_overlay_result(&l, &row) == 0,
          "LISTDELETE: the default No deletes nothing");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_DOWN) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_RIGHT) == 1 &&
              savelist_overlay_press(&l, MSGDIALOG_KEY_SELECT) == 1 &&
              savelist_overlay_result(&l, &row) == 1 && row == 2,
          "LISTDELETE: Yes deletes the row the cursor was moved to");
    CHECK(savelist_overlay_press(&l, MSGDIALOG_KEY_CANCEL) == 0 && savelist_overlay_result(&l, &row) == 1,
          "a confirmed choice is not cancelled by a later Circle");
}

/* More rows than a saveNameList holds are cut at its limit, and any nonzero exists is one. */
static void test_list_open_limits(void) {
    static SaveListEntry many[SAVELIST_ROWS_MAX + 1];
    static SaveListOverlay l;
    memset(many, 0, sizeof many);
    for (int i = 0; i < SAVELIST_ROWS_MAX + 1; i++)
        snprintf(many[i].name, sizeof many[i].name, "ROW%d", i);
    many[0].exists = 7;
    savelist_overlay_reset(&l);
    savelist_overlay_open(&l, SAVELIST_MODE_SAVE, many, SAVELIST_ROWS_MAX + 1, SAVELIST_ROWS_MAX);
    CHECK(l.status == SAVELIST_OVERLAY_OPEN && l.count == SAVELIST_ROWS_MAX &&
              l.cursor == SAVELIST_ROWS_MAX - 1,
          "a list keeps at most SAVELIST_ROWS_MAX rows, and the focus stays inside them");
    CHECK(l.rows[0].exists == 1 && l.rows[1].exists == 0, "a row's exists is 0 or 1");
}

static void test_list_pad(void) {
    SaveListOverlay l;
    int row = -1;
    savelist_overlay_reset(&l);
    savelist_overlay_open(&l, SAVELIST_MODE_DELETE, s_rows, 3, 0);
    savelist_overlay_pad(&l, MSGDIALOG_BTN_DOWN, 0u);
    CHECK(l.cursor == 1, "pad: a rising Down moves the cursor");
    savelist_overlay_pad(&l, MSGDIALOG_BTN_DOWN, 0u);
    CHECK(l.cursor == 1, "pad: the same held bit does not press again");
    savelist_overlay_pad(&l, 0u, MSGDIALOG_BTN_CROSS);
    CHECK(l.status == SAVELIST_OVERLAY_CONFIRM, "pad: a live Cross opens the question");
    /* Left moves the question's cursor to Yes; a Cross in the same sample must wait. */
    savelist_overlay_pad(&l, 0u, MSGDIALOG_BTN_LEFT | MSGDIALOG_BTN_CROSS);
    CHECK(l.status == SAVELIST_OVERLAY_CONFIRM && l.confirm.cursor == 0 &&
              savelist_overlay_result(&l, &row) == 0,
          "pad: one sample is one step, so one sample cannot move to Yes and confirm it");
    savelist_overlay_pad(&l, 0u, MSGDIALOG_BTN_CROSS);
    CHECK(savelist_overlay_result(&l, &row) == 1 && row == 1, "pad: the next Cross confirms the delete");

    /* A button held when the list opens does not act on it. */
    savelist_overlay_reset(&l);
    savelist_overlay_pad(&l, MSGDIALOG_BTN_CROSS, 0u);
    savelist_overlay_open(&l, SAVELIST_MODE_LOAD, s_rows, 3, 0);
    savelist_overlay_pad(&l, MSGDIALOG_BTN_CROSS, 0u);
    CHECK(l.status == SAVELIST_OVERLAY_OPEN, "pad: a Cross held from before the list does not choose");
    savelist_overlay_pad(&l, 0u, 0u);
    savelist_overlay_pad(&l, MSGDIALOG_BTN_CIRCLE, 0u);
    CHECK(savelist_overlay_result(&l, &row) == 2, "pad: a fresh Circle cancels");
}

/* A finger's taps and drags, as the window hands them over with the question they were made on
 * (#5933). Each acts once: the same tap again is for a question that is gone. */
static void test_touch(void) {
    static SaveListEntry many[20];
    char name[SAVELIST_NAME_MAX] = "";
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_dialog_ui_question() == 0u, "touch: no question while nothing waits");

    /* Yes and No, from either default. */
    for (int k = 0; k < 4; k++) {
        const int target = k & 1;                          /* DIALOG_TAP_YES or DIALOG_TAP_NO */
        CHECK(sr_dialog_ui_msg_open(units("Overwrite?"), 0, 0u, k & 2 ? 0x110u : 0x10u, 1) == 1,
              "touch: the question opens");
        const uint64_t q = sr_dialog_ui_question();
        sr_dialog_ui_tap(q, target);
        CHECK(sr_msgdialog_overlay_active(), "touch: a tap before the first draw answers nothing");
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(q, DIALOG_TAP_NONE);
        sr_dialog_ui_tap(q, DIALOG_TAP_ROW);
        sr_dialog_ui_tap(q - 1u, target);
        CHECK(sr_msgdialog_overlay_active(), "touch: no button, a row or an old question answers nothing");
        sr_dialog_ui_tap(q, target);
        CHECK(sr_msgdialog_overlay_poll() == target + 1, "touch: the button tapped is the answer");
        sr_dialog_ui_tap(q, target);
        CHECK(sr_dialog_ui_msg_open(units("Next?"), 0, 0u, 0x10u, 0) == 1, "touch: the next question opens");
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(q, target);
        CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_question() != q,
              "touch: the last question's tap does not answer the next one");
        sr_msgdialog_overlay_abandon();
    }

    /* OK alone: only OK can be tapped. */
    CHECK(sr_dialog_ui_msg_open(units("Saved."), 0, 0u, 0u, 0) == 1, "touch: a message opens");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_NO);
    CHECK(sr_msgdialog_overlay_active(), "touch: a message with OK alone has no second button");
    sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_YES);
    CHECK(sr_msgdialog_overlay_poll() == 1, "touch: a tap on OK closes the message");

    /* The third save of a list, once. */
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 1, "touch: a list opens");
    uint64_t list = sr_dialog_ui_question();
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_tap(list, DIALOG_TAP_YES);
    sr_dialog_ui_tap(list, DIALOG_TAP_ROW + 3);
    CHECK(sr_savelist_overlay_active(), "touch: a button or a row past the end chooses nothing");
    sr_dialog_ui_tap(list, DIALOG_TAP_ROW + 2);
    sr_dialog_ui_tap(list, DIALOG_TAP_ROW + 1);
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 1 && strcmp(name, "SLOT3") == 0,
          "touch: the third save tapped is the one loaded");

    /* Overwrite and Delete ask, and their Yes counts only once the question was drawn. */
    for (int k = 0; k < 2; k++) {
        CHECK(sr_savelist_overlay_open_request(k ? SAVELIST_MODE_DELETE : SAVELIST_MODE_SAVE, s_rows, 4, 0) == 1,
              "touch: a list that asks opens");
        list = sr_dialog_ui_question();
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(list, DIALOG_TAP_ROW + 2);
        const uint64_t ask = sr_dialog_ui_question();
        CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM && ask != list,
              "touch: a tap on a save asks first");
        sr_dialog_ui_tap(list, DIALOG_TAP_YES);
        sr_dialog_ui_tap(ask, DIALOG_TAP_YES);
        CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM &&
                  sr_savelist_overlay_view()->confirm.cursor == 1,
              "touch: Yes before the question was drawn does nothing");
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(ask, DIALOG_TAP_NO);
        CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_OPEN &&
                  sr_savelist_overlay_view()->cursor == 2,
              "touch: No goes back to the rows");
        sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_ROW + 2);
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_YES);
        CHECK(sr_savelist_overlay_poll(name, sizeof name) == 1 && strcmp(name, "SLOT3") == 0,
              "touch: Yes takes the save tapped");
    }

    /* Twenty saves: a drag reaches every one, and the cursor stays among the rows shown. */
    for (int i = 0; i < 20; i++) {
        snprintf(many[i].name, sizeof many[i].name, "MANY%d", i + 1);
        many[i].exists = 1;
    }
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_SAVE, many, 20, 0) == 1, "touch: a long list opens");
    list = sr_dialog_ui_question();
    const SaveListOverlay *l = sr_savelist_overlay_view();
    sr_dialog_ui_scroll(list + 1u, 5);
    CHECK(savelist_first_row(l) == 0, "touch: a drag on another question moves nothing");
    for (int first = 1; first <= 14; first++) {
        sr_dialog_ui_scroll(list, first);
        CHECK(savelist_first_row(l) == first && l->cursor == first, "touch: the row dragged to the top is there");
    }
    sr_dialog_ui_scroll(list, 99);
    CHECK(savelist_first_row(l) == 14, "touch: the list stops at its last page");
    sr_dialog_ui_scroll(list, 3);
    CHECK(savelist_first_row(l) == 3 && l->cursor == 8, "touch: dragged back, the cursor is on the last row shown");
    sr_dialog_ui_scroll(list, -4);
    CHECK(savelist_first_row(l) == 0 && l->cursor == 5, "touch: the list stops at its first row");
    sr_dialog_ui_scroll(list, 14);
    sr_dialog_ui_tap(list, DIALOG_TAP_ROW + 19);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_NO);
    CHECK(l->status == SAVELIST_OVERLAY_OPEN && savelist_first_row(l) == 14 && l->cursor == 19,
          "touch: No comes back to the same rows");
    sr_dialog_ui_key(MSGDIALOG_KEY_UP);
    CHECK(l->cursor == 18 && savelist_first_row(l) == 14, "touch: Up moves on from the row last tapped");
    sr_dialog_ui_scroll(sr_dialog_ui_question(), 0);
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    CHECK(l->cursor == 6 && savelist_first_row(l) == 3, "touch: after a key the rows follow the cursor again");

    /* A small window shows three rows (#5931): a finger reaches the last three, and the cursor
     * stays among those shown. A frame with fewer rows still shows the cursor's. */
    sr_dialog_ui_msg_lines(&(DialogUiLines){ 5, 3, 20 });
    CHECK(savelist_first_row(l) == 5, "touch: the cursor is in the middle of the three rows shown");
    sr_dialog_ui_scroll(sr_dialog_ui_question(), 99);
    CHECK(savelist_first_row(l) == 17 && l->cursor == 17, "touch: three rows at once reach the list's end");
    sr_dialog_ui_scroll(sr_dialog_ui_question(), 9);
    CHECK(savelist_first_row(l) == 9 && l->cursor == 11, "touch: the cursor is on the last of the three rows");
    CHECK(savelist_first_row_of(l, 2) == 10, "touch: a frame with less room still shows the cursor's row");
    sr_savelist_overlay_abandon();
    sr_msgdialog_overlay_set_host(0);
}

/* A long message by touch (#6014): 30 lines, 12 at once.
 * MUTANT: a drag moves the save list alone -- the message stays on its first line.
 * MUTANT: a tap on OK answers at once -- the message closes with 18 lines unread.
 * MUTANT: a tap on Yes passes over the end -- the question is answered before it was shown. */
static void test_long_touch(void) {
    DialogUiLines lines = { 0, 12, 30 };
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0u, 0) == 1, "long touch: a notice opens");
    uint64_t q = sr_dialog_ui_question();
    sr_dialog_ui_scroll(q, 5);
    CHECK(sr_dialog_ui_msg_top() == 0, "long touch: a drag before a frame showed the text moves nothing");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_scroll(q + 1u, 5);
    CHECK(sr_dialog_ui_msg_top() == 0, "long touch: a drag on another question moves nothing");
    sr_dialog_ui_scroll(q, 5);
    CHECK(sr_dialog_ui_msg_top() == 5, "long touch: a drag moves the text down");
    sr_dialog_ui_scroll(q, 2);
    CHECK(sr_dialog_ui_msg_top() == 2, "long touch: and up");
    sr_dialog_ui_scroll(q, 99);
    CHECK(sr_dialog_ui_msg_top() == 18, "long touch: a drag stops at the last lines");
    sr_dialog_ui_scroll(q, -3);
    CHECK(sr_dialog_ui_msg_top() == 0 && sr_msgdialog_overlay_active(),
          "long touch: a drag stops at the first line and answers nothing");

    /* OK moves on, one panel for each frame, and closes once the end was shown. */
    for (int i = 0; i < 4; i++) sr_dialog_ui_tap(q, DIALOG_TAP_YES);
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 11,
          "long touch: taps on OK move on by one panel, a line kept in view");
    lines.first = 11;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_tap(q, DIALOG_TAP_YES);
    sr_dialog_ui_tap(q, DIALOG_TAP_YES);
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 18,
          "long touch: OK waits until a frame showed the last lines");
    lines.first = 18;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_scroll(q, 0);
    lines.first = 0;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_tap(q, DIALOG_TAP_YES);
    CHECK(sr_msgdialog_overlay_poll() == 1, "long touch: once the end was shown, OK closes from anywhere");

    /* Cross on OK closes at once, as before; the buttons scroll with Up and Down. */
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0u, 0) == 1, "long touch: a notice opens again");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 1, "long touch: Cross on OK closes at once");

    /* Yes, from either default, answers only once the end was shown; No answers at once. */
    for (int k = 0; k < 2; k++) {
        CHECK(sr_dialog_ui_msg_open(units("Long?"), 0, 0u, k ? 0x110u : 0x10u, 0) == 1,
              "long touch: a question opens");
        q = sr_dialog_ui_question();
        lines.first = 0;
        sr_dialog_ui_msg_lines(&lines);
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(q, DIALOG_TAP_YES);
        CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 11, "long touch: Yes moves on first");
        sr_dialog_ui_scroll(q, 18);
        sr_dialog_ui_tap(q, DIALOG_TAP_YES);
        CHECK(sr_msgdialog_overlay_active(), "long touch: a drag to the end is no answer before a frame showed it");
        lines.first = 18;
        sr_dialog_ui_msg_lines(&lines);
        sr_dialog_ui_tap(q, DIALOG_TAP_YES);
        CHECK(sr_msgdialog_overlay_poll() == 1, "long touch: once the end was shown, Yes answers");
        CHECK(sr_dialog_ui_msg_open(units("Long?"), 0, 0u, k ? 0x110u : 0x10u, 0) == 1,
              "long touch: a question opens again");
        lines.first = 0;
        sr_dialog_ui_msg_lines(&lines);
        sr_dialog_ui_drawn(1);
        sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_NO);
        CHECK(sr_msgdialog_overlay_poll() == 2, "long touch: No answers at once");
    }
    sr_msgdialog_overlay_set_host(0);
}

static void test_session(void) {
    char name[SAVELIST_NAME_MAX] = "";
    sr_msgdialog_overlay_abandon();
    sr_savelist_overlay_abandon();
    sr_msgdialog_overlay_set_host(0);
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 0 &&
              !sr_dialog_ui_active(),
          "session: no list without a host");
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 0, "session: a poll without a request answers 0");

    sr_msgdialog_overlay_set_host(1);
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 1) == 1 &&
              sr_savelist_overlay_active() && sr_dialog_ui_active(),
          "session: the list opens with a host");
    CHECK(sr_savelist_overlay_view()->cursor == 1 && sr_savelist_overlay_view()->count == 3,
          "session: the presenter's view is the open list");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 0,
          "session: a second list is refused while one is open");
    CHECK(sr_dialog_ui_msg_open(units("Second"), 0, 0u, 0u, 0) == 0 && !sr_msgdialog_overlay_active(),
          "session: a message dialog is refused while the list is open");
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 0, "session: the poll pends while the person chooses");
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CROSS);
    CHECK(!sr_savelist_overlay_active(), "session: choosing closes the list");
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 1 && strcmp(name, "SLOT3") == 0,
          "session: the poll hands over the chosen saveName");
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 0, "session: the choice is taken once");

    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_DELETE, s_rows, 3, 0) == 1,
          "session: a new list opens after the answer");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_savelist_overlay_active() && sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM,
          "session: the list stays active while its question is up");
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
    name[0] = '\0';
    CHECK(sr_savelist_overlay_poll(name, sizeof name) == 2 && name[0] == '\0',
          "session: Circle twice leaves the question, then the list, and names no row");

    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 1,
          "session: a list opens after a cancel");
    sr_savelist_overlay_abandon();
    CHECK(!sr_dialog_ui_active() && sr_savelist_overlay_poll(name, sizeof name) == 0,
          "session: an abandoned list answers 0");

    /* The message dialog through the session: Circle answers No unless the caller refuses it. */
    CHECK(sr_dialog_ui_msg_open(units("Delete?"), 0, 0u, 0x10u, 0) == 1 && sr_dialog_ui_active(),
          "session: a yes/no message dialog opens");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 0,
          "session: a list is refused while the message dialog is open");
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active(), "session: a held Cross before the first draw writes no answer");
    CHECK(sr_dialog_ui_awaiting_draw() && sr_dialog_ui_msg_awaiting_draw(),
          "session: an undrawn question asks for a present");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw() && !sr_dialog_ui_msg_awaiting_draw(),
          "session: a drawn question asks for no other present");
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active(), "session: Cross held through the first draw still writes no answer");
    sr_dialog_ui_pad(0u, 0u);
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
    CHECK(sr_msgdialog_overlay_poll() == 2, "session: Circle answers No where the dialog allows it");

    CHECK(sr_dialog_ui_msg_open(units("Choose."), 0, 0u, 0x10u, 1) == 1, "session: a no-cancel dialog opens");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CIRCLE, 0u);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CIRCLE);
    CHECK(sr_msgdialog_overlay_active() && sr_msgdialog_overlay_poll() == 0,
          "session: Esc and Circle do nothing on a dialog that refuses cancel");
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_RIGHT);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CROSS);
    CHECK(sr_msgdialog_overlay_poll() == 2, "session: the person still chooses No with the cursor");

    CHECK(sr_dialog_ui_msg_open(units("Again?"), 0, 0u, 0x10u, 0) == 1, "session: the next dialog opens");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CIRCLE);
    CHECK(sr_msgdialog_overlay_poll() == 2, "session: the cancel rule is the open dialog's, not the last one's");

    /* Whatever the window has not shown yet asks for a present (#5907): a message without Yes and
     * No, the list's rows, its question, and the rows again when the question went away. */
    CHECK(sr_dialog_ui_awaiting_draw() && !sr_dialog_ui_msg_awaiting_draw(),
          "session: a drawn dialog that closed asks for one present without it");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: with no dialog open nothing asks for a present");
    CHECK(sr_dialog_ui_msg_open(units("Saved."), 0, 0u, 0u, 0) == 1 && sr_dialog_ui_awaiting_draw() &&
              !sr_dialog_ui_msg_awaiting_draw(),
          "session: an undrawn OK message asks for a present and still takes its OK");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: the drawn OK message asks for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 1, "session: the OK message is confirmed");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_SAVE, s_rows, 3, 0) == 1 &&
              sr_dialog_ui_awaiting_draw() && !sr_dialog_ui_msg_awaiting_draw(),
          "session: the undrawn rows ask for a present");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: the drawn rows ask for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    CHECK(sr_savelist_overlay_view()->cursor == 1 && sr_dialog_ui_awaiting_draw(),
          "session: a move to another row asks for a present");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: the drawn row asks for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_UP);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM &&
              sr_dialog_ui_awaiting_draw() && sr_dialog_ui_msg_awaiting_draw(),
          "session: the Overwrite question over drawn rows asks for its own present");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw() && !sr_dialog_ui_msg_awaiting_draw(),
          "session: the drawn Overwrite question asks for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_LEFT);
    CHECK(sr_savelist_overlay_view()->confirm.cursor == 0 && sr_dialog_ui_awaiting_draw() &&
              !sr_dialog_ui_msg_awaiting_draw(),
          "session: a move to Yes asks for a present and drops no later press");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: the drawn Yes asks for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
    CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_OPEN && sr_dialog_ui_awaiting_draw(),
          "session: the rows are drawn again once the question went away");
    sr_savelist_overlay_abandon();
    CHECK(sr_dialog_ui_awaiting_draw(), "session: an abandoned list leaves the window with one present");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: after it an abandoned list asks for nothing");
    CHECK(sr_dialog_ui_msg_open(units("Unseen."), 0, 0u, 0u, 0) == 1, "session: a message opens");
    sr_msgdialog_overlay_abandon();
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: a message that was never drawn leaves nothing to clear");

    /* A failed draw abandons any open dialog at once and keeps later dialogs from opening (#3507). */
    sr_dialog_ui_reset_draw_failed();
    CHECK(!sr_dialog_ui_draw_failed(), "session: draw-failed starts clear");
    CHECK(sr_dialog_ui_msg_open(units("No cancel"), 0, 0u, 0x10u, 1) == 1 && sr_dialog_ui_active(),
          "session: no-cancel message dialog opens before draw failure");
    sr_dialog_ui_drawn(1);
    CHECK(sr_dialog_ui_active() && !sr_dialog_ui_draw_failed(),
          "session: a successful draw leaves the dialog open");
    sr_dialog_ui_drawn(0);
    CHECK(!sr_dialog_ui_active() && !sr_msgdialog_overlay_active() && sr_dialog_ui_draw_failed() &&
              sr_msgdialog_overlay_poll() == 0,
          "session: a failed draw abandons the open message dialog and latches draw_failed");
    CHECK(sr_dialog_ui_msg_open(units("Later"), 0, 0u, 0u, 0) == 0 && !sr_dialog_ui_active(),
          "session: after a failed draw a later message dialog does not open");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 0 &&
              !sr_dialog_ui_active(),
          "session: after a failed draw a later save list does not open");

    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_DELETE, s_rows, 3, 0) == 1 &&
              sr_savelist_overlay_active(),
          "session: save list opens after draw-failed reset");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM,
          "session: save list enters confirm prompt");
    sr_dialog_ui_drawn(0);
    CHECK(!sr_dialog_ui_active() && !sr_savelist_overlay_active() && sr_dialog_ui_draw_failed() &&
              sr_savelist_overlay_poll(name, sizeof name) == 0,
          "session: a failed draw abandons a save list even while its confirm prompt is up");

    /* A dialog the window could draw but not whole is given up alone: No for a cancellable
     * question whatever its default, no choice for a list, and the next dialogs wait again. */
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_dialog_ui_msg_open(units(""), 0, 0u, 0x10u, 0) == 1, "session: an empty question opens");
    sr_dialog_ui_unshown("selftest: not shown whole");
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_draw_failed() && sr_msgdialog_overlay_poll() == 2,
          "session: a question not shown whole is answered No, with no latch");
    CHECK(sr_dialog_ui_awaiting_draw(), "session: the part of it that was drawn is still on the window");
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "session: one present without it takes that off");
    /* Also where the title does not take Circle: nobody saw it, so nobody said Yes (#5899). */
    CHECK(sr_dialog_ui_msg_open(units("Delete?"), 0, 0u, 0x10u, 1) == 1,
          "session: a question that refuses Circle opens");
    sr_dialog_ui_unshown("selftest: not shown whole");
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_draw_failed() && sr_msgdialog_overlay_poll() == 2,
          "session: it is answered No as well when it is not shown whole");
    CHECK(sr_dialog_ui_msg_open(units("Saved"), 0, 0u, 0u, 0) == 1, "session: a message without a question opens");
    sr_dialog_ui_unshown("selftest: not shown whole");
    CHECK(!sr_dialog_ui_active() && sr_msgdialog_overlay_poll() == 0,
          "session: a message without a question gets no answer of its own");
    CHECK(sr_dialog_ui_msg_open(units("Later"), 0, 0u, 0x10u, 0) == 1 && sr_dialog_ui_active(),
          "session: the next question waits for the person");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_dialog_ui_active(), "session: the next question takes no answer before it is shown");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 1, "session: the person answers the next question");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_DELETE, s_rows, 3, 0) == 1,
          "session: a later save list waits for the person");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_unshown("selftest: not shown whole");
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_draw_failed() &&
              sr_savelist_overlay_poll(name, sizeof name) == 0,
          "session: a confirmation not shown whole chooses nothing, with no latch");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 1,
          "session: the save list after it opens");
    sr_savelist_overlay_abandon();

    /* A burst of keys (Select, Left, Select) before the confirmation frame was ever presented
     * must not commit CHOSEN: a subsequent draw failure must still abandon it (#3507). */
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_DELETE, s_rows, 3, 0) == 1,
          "session: LISTDELETE opens for unshown-confirm burst test");
    sr_dialog_ui_drawn(1); /* presents OPEN, not CONFIRM */
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_key(MSGDIALOG_KEY_LEFT);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_savelist_overlay_active() &&
              sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM &&
              sr_savelist_overlay_view()->confirm.cursor == 1,
          "session: Select/Left/Select before confirm presentation stays on CONFIRM/No");
    sr_dialog_ui_drawn(0);
    CHECK(!sr_savelist_overlay_active() && sr_dialog_ui_draw_failed() &&
              sr_savelist_overlay_poll(name, sizeof name) == 0,
          "session: draw failure after unshown-confirm burst abandons list with no choice");

    /* Once the current confirmation IS presented, Yes is accepted; backing out with Cancel resets
     * presentation state so a fresh confirmation requires its own presentation. */
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_DELETE, s_rows, 3, 0) == 1,
          "session: LISTDELETE opens for presented-confirm test");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_drawn(1); /* presents CONFIRM #1 */
    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL); /* back to OPEN: clears confirm_shown */
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT); /* CONFIRM #2 (not yet presented) */
    sr_dialog_ui_key(MSGDIALOG_KEY_LEFT);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_savelist_overlay_active() &&
              sr_savelist_overlay_view()->status == SAVELIST_OVERLAY_CONFIRM &&
              sr_savelist_overlay_view()->confirm.cursor == 1,
          "session: re-entered confirmation requires its own presentation before accepting Yes");
    sr_dialog_ui_drawn(1); /* presents CONFIRM #2 */
    sr_dialog_ui_key(MSGDIALOG_KEY_LEFT);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(!sr_savelist_overlay_active() && sr_savelist_overlay_poll(name, sizeof name) == 1 &&
              strcmp(name, "SLOT1") == 0,
          "session: after confirmation is presented, Left+Select commits the row");

    sr_dialog_ui_reset_draw_failed();
    sr_msgdialog_overlay_set_host(0);
}

/* After a message that was long, empty or could not be shown, an ordinary question and a save list
 * open and wait as before (#5931). */
static void next_dialogs_wait(const char *after) {
    static const DialogUiLines one = { 0, 1, 1 };
    char what[128];
    snprintf(what, sizeof what, "session: after %s an ordinary question waits for its answer", after);
    CHECK(sr_dialog_ui_msg_open(units("Delete?"), 0, 0u, 0x10u, 0) == 1 && sr_dialog_ui_msg_top() == 0, what);
    sr_dialog_ui_msg_lines(&one);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_pad(0u, 0u);
    CHECK(sr_msgdialog_overlay_poll() == 0 && sr_msgdialog_overlay_active(), what);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CROSS);
    CHECK(sr_msgdialog_overlay_poll() == 1, what);
    snprintf(what, sizeof what, "session: after %s a save list waits for its answer", after);
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, s_rows, 3, 0) == 1, what);
    sr_dialog_ui_drawn(1);
    CHECK(sr_savelist_overlay_poll(NULL, 0) == 0 && sr_savelist_overlay_active(), what);
    sr_savelist_overlay_abandon();
}

/* MUTANT: sr_dialog_ui_unshown sets s_draw_failed -- the next question does not open.
 * MUTANT: Cross on Yes answers before the end was shown -- the burst answers Yes.
 * MUTANT: Cross moves on again before a frame showed the lines -- the burst passes over some.
 * MUTANT: a Cross that moved the text on stays held in the overlay -- it answers at the end. */
static void test_long_messages(void) {
    DialogUiLines lines = { 0, 14, 60 };
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();

    /* 60 lines, 14 at once, the cursor on Yes. */
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0x10u, 0) == 1 && !sr_dialog_ui_msg_scrolls(),
          "long: opens; nothing scrolls before a frame showed it");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(sr_dialog_ui_msg_scrolls() && sr_dialog_ui_msg_top() == 0, "long: scrolls from its first line");
    sr_dialog_ui_key(MSGDIALOG_KEY_UP);
    CHECK(sr_dialog_ui_msg_top() == 0, "long: Up stops at the first line");
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    sr_dialog_ui_pad(MSGDIALOG_BTN_DOWN, 0u);
    sr_dialog_ui_pad(MSGDIALOG_BTN_DOWN, 0u);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_DOWN);
    CHECK(sr_dialog_ui_msg_top() == 3 && sr_msgdialog_overlay_view()->cursor == 0,
          "long: each Down press moves one line and leaves the cursor");
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_RIGHT);
    CHECK(sr_msgdialog_overlay_view()->cursor == 1, "long: Right still moves to No");
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_LEFT | MSGDIALOG_BTN_CROSS);
    CHECK(sr_msgdialog_overlay_active() && sr_msgdialog_overlay_view()->cursor == 0,
          "long: one sample cannot move to Yes and confirm what was not read");
    lines.first = 3;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 16,
          "long: Cross on Yes before the end moves on, one line kept in view");
    for (int i = 0; i < 6; i++) sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 16,
          "long: a burst of Cross passes over no line and answers nothing");
    for (int i = 0; i < 3; i++) {
        lines.first = sr_dialog_ui_msg_top();
        sr_dialog_ui_msg_lines(&lines);
        sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    }
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 46,
          "long: a Cross for each frame reaches the last lines");
    lines.first = 46;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active(), "long: a Cross held until the end came into view does not answer");
    sr_dialog_ui_pad(0u, 0u);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_poll() == 1, "long: once the end was shown, Cross answers Yes");
    sr_dialog_ui_pad(0u, 0u);
    next_dialogs_wait("60 lines");

    /* No and Circle answer without reading on. */
    lines.first = 0;
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0x110u, 0) == 1, "long: default No opens");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 2, "long: Cross on No answers at once");
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0x10u, 0) == 1, "long: opens again");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CIRCLE);
    CHECK(sr_msgdialog_overlay_poll() == 2, "long: Circle answers No at once");

    /* The stick: held from before the message it waits for its middle, then moves at once and
     * repeats while it is held. A held Down only repeats: its press moved the text. */
    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0u, 0) == 1, "long: a notice opens");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    for (int i = 0; i < 40; i++) sr_dialog_ui_scroll_held(0u, 255u);
    CHECK(sr_dialog_ui_msg_top() == 0, "long: a stick held from before the message does nothing");
    sr_dialog_ui_scroll_held(0u, 128u);
    sr_dialog_ui_scroll_held(0u, 255u);
    CHECK(sr_dialog_ui_msg_top() == 1, "long: the stick moves the text");
    for (int i = 0; i < 25; i++) sr_dialog_ui_scroll_held(0u, 255u);
    CHECK(sr_dialog_ui_msg_top() == 3, "long: and keeps moving it while it is held");
    sr_dialog_ui_scroll_held(0u, 128u);
    sr_dialog_ui_scroll_held(0u, 0u);
    CHECK(sr_dialog_ui_msg_top() == 2, "long: the stick moves it up");
    sr_dialog_ui_scroll_held(0u, 140u);
    sr_dialog_ui_scroll_held(MSGDIALOG_BTN_DOWN, 128u);
    CHECK(sr_dialog_ui_msg_top() == 2, "long: a held Down waits for its delay");
    for (int i = 0; i < 20; i++) sr_dialog_ui_scroll_held(MSGDIALOG_BTN_DOWN, 128u);
    CHECK(sr_dialog_ui_msg_top() == 3, "long: then it repeats");
    /* The window grew: everything shows, and the text starts at its first line again. */
    lines = (DialogUiLines){ 0, 60, 60 };
    sr_dialog_ui_msg_lines(&lines);
    CHECK(!sr_dialog_ui_msg_scrolls() && sr_dialog_ui_msg_top() == 0, "long: a larger window ends the scroll");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 1, "long: a notice is confirmed");

    /* 12 lines that show whole, and no text at all: questions like any other. */
    lines = (DialogUiLines){ 0, 12, 12 };
    CHECK(sr_dialog_ui_msg_open(units("Twelve"), 0, 0u, 0x10u, 0) == 1, "12 lines: opens");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    CHECK(sr_msgdialog_overlay_view()->cursor == 1, "12 lines: Down moves the cursor as before");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 2, "12 lines: answered No by the person");
    next_dialogs_wait("12 lines");
    lines = (DialogUiLines){ 0, 0, 0 };
    CHECK(sr_dialog_ui_msg_open(units(""), 0, 0u, 0x10u, 0) == 1, "no text: opens");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(sr_msgdialog_overlay_active(), "no text: waits");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_poll() == 1, "no text: answered by the person");
    next_dialogs_wait("no text");

    /* A question the display cannot show whole is answered No, alone; a list closes without a
     * choice. */
    CHECK(sr_dialog_ui_msg_open(units("Unshown"), 0, 0u, 0x10u, 0) == 1, "unshown: opens");
    sr_dialog_ui_unshown("selftest: no room");
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_draw_failed() && sr_msgdialog_overlay_poll() == 2,
          "unshown: answered No, and the display did not fail");
    next_dialogs_wait("a question that was not shown");
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_SAVE, s_rows, 3, 0) == 1, "unshown: a list opens");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_key(MSGDIALOG_KEY_LEFT);
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_unshown("selftest: a character of the save's title");
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_draw_failed() && sr_savelist_overlay_poll(NULL, 0) == 0,
          "unshown: an overwrite question nobody saw chooses nothing");
    next_dialogs_wait("a list whose question was not shown");

    sr_dialog_ui_reset_draw_failed();
    sr_msgdialog_overlay_set_host(0);
}

/* A long message that scrolls and a list that a finger drags change what the window shows
 * without the cursor moving, so they ask for a present too (#5907 with #5931 and #5933): a title
 * that shows no new picture while it waits would else never show the lines read on to, and Yes
 * waits for the last of them.
 * MUTANT: sr_dialog_ui_awaiting_draw compares the cursor alone -- neither asks for a present. */
static void test_moved_text_is_shown_again(void) {
    static SaveListEntry many[20];
    DialogUiLines lines = { 0, 14, 60 };
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();

    CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0x10u, 0) == 1, "moved: a long question opens");
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "moved: the drawn lines ask for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_DOWN);
    CHECK(sr_dialog_ui_msg_top() == 1 && sr_msgdialog_overlay_view()->cursor == 0 &&
              sr_dialog_ui_awaiting_draw() && !sr_dialog_ui_msg_awaiting_draw(),
          "moved: a line scrolled to asks for a present and holds no input back");
    lines.first = 1;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "moved: the drawn line asks for nothing more");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    CHECK(sr_msgdialog_overlay_active() && sr_dialog_ui_msg_top() == 14 && sr_dialog_ui_awaiting_draw(),
          "moved: Cross on Yes before the end moves on, and the next lines ask for a present");
    lines.first = 14;
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "moved: once they are drawn nothing more is asked");
    for (int i = 0; i < 40; i++) sr_dialog_ui_scroll_held(0u, 128u);
    sr_dialog_ui_scroll_held(0u, 255u);
    CHECK(sr_dialog_ui_msg_top() == 15 && sr_dialog_ui_awaiting_draw(),
          "moved: the stick's line asks for a present");
    /* A larger window shows everything: the lines stand where the frame showed them. */
    lines = (DialogUiLines){ 0, 60, 60 };
    sr_dialog_ui_msg_lines(&lines);
    sr_dialog_ui_drawn(1);
    CHECK(sr_dialog_ui_msg_top() == 0 && !sr_dialog_ui_awaiting_draw(),
          "moved: a frame that showed the whole message leaves nothing to draw");
    sr_msgdialog_overlay_abandon();
    sr_dialog_ui_drawn(1);

    /* Twenty saves: a drag that leaves the cursor on its row still moves the rows. */
    for (int i = 0; i < 20; i++) {
        snprintf(many[i].name, sizeof many[i].name, "MANY%d", i + 1);
        many[i].exists = 1;
    }
    CHECK(sr_savelist_overlay_open_request(SAVELIST_MODE_LOAD, many, 20, 0) == 1, "moved: a long list opens");
    const uint64_t list = sr_dialog_ui_question();
    const SaveListOverlay *l = sr_savelist_overlay_view();
    sr_dialog_ui_scroll(list, 5);
    sr_dialog_ui_msg_lines(&(DialogUiLines){ 5, 6, 20 });
    sr_dialog_ui_drawn(1);
    CHECK(l->cursor == 5 && savelist_first_row(l) == 5 && !sr_dialog_ui_awaiting_draw(),
          "moved: the drawn rows ask for nothing more");
    sr_dialog_ui_scroll(list, 2);
    CHECK(l->cursor == 5 && savelist_first_row(l) == 2 && sr_dialog_ui_awaiting_draw() &&
              !sr_dialog_ui_msg_awaiting_draw(),
          "moved: rows dragged under a cursor that stays ask for a present");
    sr_dialog_ui_msg_lines(&(DialogUiLines){ 2, 6, 20 });
    sr_dialog_ui_drawn(1);
    CHECK(!sr_dialog_ui_awaiting_draw(), "moved: the dragged rows, once drawn, ask for nothing more");
    sr_dialog_ui_scroll(list, 2);
    CHECK(!sr_dialog_ui_awaiting_draw(), "moved: a drag that moves nothing asks for nothing");
    sr_savelist_overlay_abandon();
    sr_dialog_ui_drawn(1);

    sr_dialog_ui_reset_draw_failed();
    sr_msgdialog_overlay_set_host(0);
}

/* What the launcher sets for a session a person plays and records (src/core/nk_launch.c, the
 * block under "Record this run while a person plays it"); tools/test_env_registry.py holds this
 * table to that block. */
static void test_env(const char *name, const char *value);
static const struct { const char *name, *value; } k_launcher_recorded_play[] = {
    { "SR_RECORD", "run.nkrec" },
    { "SR_RECORD_PLAYED", "1" },
    { "SR_DETERMINISTIC_CLOCK", "1" },
    { "SR_REPLAY_CHECKPOINT_EVERY", "3600" },
};

/* A session a person plays and records is watched: it may get the message box, although the
 * launcher puts it on the deterministic clock. The clock without that person, a recording that is
 * not played, and any other unattended variable beside a played recording are still unwatched.
 * MUTANT: dialog_ui_unwatched_env counts the clock in a played recording -- the person who
 * records never gets the box. */
static void test_recorded_play_is_watched(void) {
    static const char *const cleared[] = { "SR_WINDOW_HIDDEN", "SR_DIALOG_UI", "SR_PADSCRIPT", "SR_PAD",
                                           "SR_EXIT_AT_VBLANK", "SR_PAUSE_SCRIPT", "SR_REPLAY",
                                           "SR_WATCHDOG_EXIT", "SR_LOADSTATE", "SR_SAVESTATE_AT" };
    const size_t count = sizeof k_launcher_recorded_play / sizeof k_launcher_recorded_play[0];
    for (size_t i = 0; i < sizeof cleared / sizeof cleared[0]; i++) test_env(cleared[i], NULL);
    for (size_t i = 0; i < count; i++) test_env(k_launcher_recorded_play[i].name, k_launcher_recorded_play[i].value);
    CHECK(!dialog_ui_automation_env() && !dialog_ui_unwatched_env() &&
              dialog_ui_box_allowed(getenv("SR_DIALOG_UI"), 1, dialog_ui_window_hidden_env(),
                                    dialog_ui_unwatched_env()) == 1,
          "recorded play: the launcher's recorded session is a person's and may get the box");
    test_env("SR_WATCHDOG_EXIT", "600");
    CHECK(dialog_ui_unwatched_env(), "recorded play: another unattended variable still refuses the box");
    test_env("SR_WATCHDOG_EXIT", NULL);
    test_env("SR_RECORD_PLAYED", "0");
    CHECK(dialog_ui_unwatched_env(), "recorded play: a recording nobody plays is unwatched");
    test_env("SR_RECORD_PLAYED", "1");
    test_env("SR_RECORD", NULL);
    CHECK(dialog_ui_unwatched_env(), "recorded play: the clock with no recording is unwatched");
    test_env("SR_RECORD_PLAYED", NULL);
    CHECK(dialog_ui_unwatched_env(), "recorded play: the clock alone is unwatched");
    for (size_t i = 0; i < count; i++) test_env(k_launcher_recorded_play[i].name, NULL);
    CHECK(!dialog_ui_unwatched_env(), "recorded play: with nothing set a person's run is watched");
}

/* A long question the window drew while it scrolled, then shown whole some other way (the system
 * message box, after a draw failed): the person read all of it there, so Yes is taken at once,
 * and so is No. Without that word from the box, Cross on Yes only scrolls on, for ever.
 * MUTANT: sr_dialog_ui_shown_whole is sr_dialog_ui_drawn(1) alone -- Yes is never taken. */
static void test_shown_whole_takes_yes(void) {
    const DialogUiLines lines = { 0, 3, 10 };
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();
    for (int answer = 0; answer < 2; answer++) {
        CHECK(sr_dialog_ui_msg_open(units("Long"), 0, 0u, 0x10u, 0) == 1, "whole: the question opens");
        sr_dialog_ui_msg_lines(&lines);
        sr_dialog_ui_drawn(1);
        CHECK(sr_dialog_ui_msg_scrolls(), "whole: it scrolls in the window");
        sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_YES);
        CHECK(sr_msgdialog_overlay_active(), "whole: Yes is not taken before the end was shown");
        sr_dialog_ui_shown_whole();
        CHECK(!sr_dialog_ui_msg_scrolls() && sr_dialog_ui_msg_top() == 0, "whole: nothing is left to scroll");
        sr_dialog_ui_tap(sr_dialog_ui_question(), answer ? DIALOG_TAP_NO : DIALOG_TAP_YES);
        CHECK(!sr_msgdialog_overlay_active() && sr_msgdialog_overlay_poll() == (answer ? 2 : 1),
              "whole: the answer given after the whole text was shown is taken");
    }
}

static void test_env(const char *name, const char *value) {
#ifdef _WIN32
    (void)_putenv_s(name, value ? value : "");
#else
    if (value) (void)setenv(name, value, 1);
    else (void)unsetenv(name);
#endif
}

/* A presenter that draws no dialogs and opens no message box (the Nintendo 3DS build) answers 0
 * for every dialog. With a person holding the device it first latches that dialogs cannot be
 * shown, so the HLE gives a question No (hle-thread-selftest runs that route); a hidden or
 * automated run, a run with nobody there, and SR_DIALOG_UI=0 latch nothing and keep the answer
 * given at once.
 * MUTANT: sr_dialog_ui_host_undrawn never abandons -- a person's unseen question keeps the
 * game's default button. MUTANT: it abandons in every run -- a scripted run answers No. */
static void test_host_that_draws_nothing(void) {
    static const char *const automation[] = { "SR_PADSCRIPT", "SR_PAD", "SR_EXIT_AT_VBLANK",
                                              "SR_PAUSE_SCRIPT", "SR_RECORD", "SR_REPLAY" };
    test_env("SR_WINDOW_HIDDEN", NULL);
    test_env("SR_DIALOG_UI", NULL);
    test_env("SR_RECORD_PLAYED", NULL);
    for (size_t i = 0; i < sizeof automation / sizeof automation[0]; i++) test_env(automation[i], NULL);
    sr_dialog_ui_reset_draw_failed();
    CHECK(sr_dialog_ui_host_undrawn(0) == 0 && !sr_dialog_ui_draw_failed(),
          "undrawn host: nobody at the device latches nothing");
    test_env("SR_WINDOW_HIDDEN", "1");
    CHECK(sr_dialog_ui_host_undrawn(1) == 0 && !sr_dialog_ui_draw_failed(), "undrawn host: a hidden run latches nothing");
    test_env("SR_WINDOW_HIDDEN", NULL);
    test_env("SR_DIALOG_UI", "0");
    CHECK(sr_dialog_ui_host_undrawn(1) == 0 && !sr_dialog_ui_draw_failed(), "undrawn host: SR_DIALOG_UI=0 latches nothing");
    test_env("SR_DIALOG_UI", NULL);
    for (size_t i = 0; i < sizeof automation / sizeof automation[0]; i++) {
        test_env(automation[i], "1");
        CHECK(sr_dialog_ui_host_undrawn(1) == 0 && !sr_dialog_ui_draw_failed(), automation[i]);
        test_env("SR_DIALOG_UI", "1");
        CHECK(sr_dialog_ui_host_undrawn(1) == 0 && !sr_dialog_ui_draw_failed(), automation[i]);
        test_env("SR_DIALOG_UI", NULL);
        test_env(automation[i], NULL);
    }
    CHECK(sr_dialog_ui_host_undrawn(1) == 0 && sr_dialog_ui_draw_failed(),
          "undrawn host: a person's dialogs are latched as not shown, so a question gets No");
    sr_dialog_ui_reset_draw_failed();
    test_env("SR_RECORD", "run.nkrec");
    test_env("SR_RECORD_PLAYED", "1");
    CHECK(sr_dialog_ui_host_undrawn(1) == 0 && sr_dialog_ui_draw_failed(),
          "undrawn host: a recording a person plays is a person's run");
    test_env("SR_RECORD", NULL);
    test_env("SR_RECORD_PLAYED", NULL);
    sr_dialog_ui_reset_draw_failed();
}

#ifdef SR_GDI_DIALOG_SELFTEST
#include "recomp.h"
#include <windows.h>

/* The window runs without a scheduler, cheats or performance counters. */
int g_ace_on, g_timing_package_on, sr_perf_enabled;
void sr_cheats_init(void) {}
void sr_cheats_marker_unavailable(const char *why) { (void)why; }
void sr_perf_shutdown(void) {}
uint64_t sr_perf_now_ns_impl(void) { abort(); }
int sched_auto_load_enabled(void) { return 0; }
void sched_auto_load_host_input(uint32_t buttons, uint8_t lx, uint8_t ly) {
    (void)buttons; (void)lx; (void)ly;
    abort();
}
int sr_exit_request_stop_due(void) { return 1; }

/* #5899. PSPSDK psputility_msgdialog.h gives Yes/No option 0x10 and No button 2.
 * The synthetic game asks before its first framebuffer. The window is host policy.
 * SR_DIALOG_UI=1 shows the question in a hidden window too, and the test then presses the keys
 * itself (tools/test_native_host_backends.py runs that). Without it a person answers.
 * MUTANT: gui_pump draws nothing before the first frame -- the question is never shown. */
static void test_gdi_question(void) {
    char title[64];
    snprintf(title, sizeof title, "Synthetic GDI dialog %lu", (unsigned long)GetCurrentProcessId());
    gui_init(title);
    CHECK(gui_on() && gui_interactive(), "GDI window opened");
    const int host = gui_dialog_host();
    const char *const show = getenv("SR_DIALOG_UI");
    const int typed = show && strcmp(show, "1") == 0;
    if (!typed && (dialog_ui_window_hidden_env() || dialog_ui_automation_env())) {
        CHECK(!host && !sr_dialog_ui_draw_failed(), "unattended GDI keeps the immediate default");
        return;
    }
    sr_msgdialog_overlay_set_host(host);
    CHECK(sr_dialog_ui_msg_open(units("Overwrite?"), 0, 0, 0x10u, 0), "GDI question opened");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    gui_pump();
    CHECK(sr_msgdialog_overlay_active() && !sr_dialog_ui_awaiting_draw(),
          "GDI showed the question before the first frame and ignored early Enter");
    if (typed) {
        const HWND window = FindWindowA("psp_recomp", title);
        CHECK(window && PostMessageW(window, WM_KEYDOWN, VK_RIGHT, 0) &&
                  PostMessageW(window, WM_KEYDOWN, VK_RETURN, 0), "the window took the test's keys");
    }
    while (!s_failures && sr_dialog_ui_active() && !gui_quit_requested()) {
        WaitMessage();
        gui_pump();
    }
    CHECK(sr_msgdialog_overlay_poll() == 2, "the player chose No over the default Yes");
    CHECK(!sr_dialog_ui_awaiting_draw(), "the answered question left the window");
}
#endif

/* A game data install (#3387) shows its progress in the message window: no press answers it, and a
 * button held through it doesn't answer the next question either. */
static void test_progress_takes_no_answer(void) {
    sr_msgdialog_overlay_set_host(1);
    sr_dialog_ui_reset_draw_failed();
    sr_dialog_ui_progress("no window", 5u);
    CHECK(!sr_dialog_ui_active() && !sr_dialog_ui_progress_only(), "progress opens no window by itself");
    CHECK(sr_dialog_ui_msg_open(units("0%"), 0, 0u, 0u, 0) == 1 && !sr_dialog_ui_progress_only(),
          "a plain message has its button");
    sr_dialog_ui_progress("42%", 42u);
    const MsgDialogOverlay *view = sr_msgdialog_overlay_view();
    CHECK(sr_dialog_ui_progress_only() && view->len == 26 && view->text[0] == '4' && view->text[3] == '\n' &&
              view->text[4] == '[' && view->text[12] == '#' && view->text[13] == '-' && view->text[25] == ']',
          "the line and a bar of twenty steps, the eight finished ones full");
    sr_dialog_ui_progress("99%", 99u);
    CHECK(sr_msgdialog_overlay_view()->text[23] == '#' && sr_msgdialog_overlay_view()->text[24] == '-',
          "the last step stays open until the end");
    sr_dialog_ui_progress("42%", 42u);
    view = sr_msgdialog_overlay_view();
    CHECK(sr_dialog_ui_awaiting_draw(), "new progress is drawn");
    sr_dialog_ui_drawn(1);
    sr_dialog_ui_progress("42%", 42u);
    CHECK(!sr_dialog_ui_awaiting_draw(), "the same progress is not drawn again");
    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
    sr_dialog_ui_tap(sr_dialog_ui_question(), DIALOG_TAP_YES);
    sr_dialog_ui_pad(0u, MSGDIALOG_BTN_CROSS);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active() && !sr_msgdialog_overlay_poll(), "no key, tap or button answers it");
    sr_dialog_ui_progress("43%", 43u);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active(), "a held button doesn't answer the next step");
    sr_msgdialog_overlay_abandon();
    CHECK(!sr_dialog_ui_progress_only(), "a closed window shows no progress");
    CHECK(sr_dialog_ui_msg_open(units("Done"), 0, 0u, 0u, 0) == 1 && !sr_dialog_ui_progress_only(),
          "the closing message has its button again");
    sr_dialog_ui_shown_whole();
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_active(), "the button held through the copy doesn't close it");
    sr_dialog_ui_pad(0u, 0u);
    sr_dialog_ui_pad(MSGDIALOG_BTN_CROSS, 0u);
    CHECK(sr_msgdialog_overlay_poll() == 1, "a new press does");
    sr_dialog_ui_pad(0u, 0u);
}

int main(void) {
#ifdef SR_GDI_DIALOG_SELFTEST
    test_gdi_question();
#endif
    rows_build();
    test_policy();
    test_host_that_draws_nothing();
    test_shown_whole_takes_yes();
    test_recorded_play_is_watched();
    test_list_moves_and_load();
    test_list_overwrite_and_delete();
    test_list_open_limits();
    test_list_pad();
    test_touch();
    test_long_touch();
    test_session();
    test_long_messages();
    test_moved_text_is_shown_again();
    test_progress_takes_no_answer();
    printf("dialog-ui-selftest: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
