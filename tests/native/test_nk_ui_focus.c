/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* Focus graph, input model, prompt glyph and SDL translation tests for nk_ui.

   The default run is SDL-free and needs no Clay, font or GPU. The SDL translation
   leg runs with --sdl-input: it exits 77 (SKIP) with a named reason when the test
   was built without SDL3, and runs the translation checks when built with
   -DNK_UI_WITH_SDL3. Pass --print to dump the prompt glyph goldens. */

#include "nk_ui.h"
#include "nk_ui_assets.h"
#include "nk_ui_draw.h"
#include "nk_ui_focus.h"
#include "nk_ui_input.h"
#include "nk_ui_theme.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef NK_UI_WITH_SDL3
#include <SDL3/SDL.h>
#endif

size_t nk_ui_dump_draw_list(const NkUiDrawList *list, char *out, size_t cap);

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL (line %d): %s\n", __LINE__, message); \
        return 0; \
    } \
} while (0)

/* ------------------------------------------------------------------ */
/* Focus graph                                                          */
/* ------------------------------------------------------------------ */

static void reg(NkUiFocusGraph *g, NkUiId id, float x, float y, float w, float h,
                uint32_t flags, uint32_t scope, NkUiId scroller) {
    NkUiFocusEntry e;
    e.id = id;
    e.rect.x = x;
    e.rect.y = y;
    e.rect.w = w;
    e.rect.h = h;
    e.flags = flags;
    e.scope = scope;
    e.scroller = scroller;
    e.up = 0u;
    e.down = 0u;
    e.left = 0u;
    e.right = 0u;
    if (!nk_ui_focus_register(g, &e)) {
        fprintf(stderr, "register failed for id %u\n", (unsigned)id);
        exit(2);
    }
}

/* ids 1..count in rows of `cols`; cells are 100x100 with a 10 pixel gap. */
static void grid(NkUiFocusGraph *g, int cols, int count, uint32_t flags, uint32_t scope) {
    int i;
    for (i = 0; i < count; ++i) {
        reg(g, (NkUiId)(i + 1), (float)((i % cols) * 110), (float)((i / cols) * 110),
            100.0f, 100.0f, flags, scope, 0u);
    }
}

/* A destructive entry is never a scope's first focus: with nothing else
   enabled the scope has no focus, and a move lands on it. A DEFAULT entry
   still wins over an earlier plain one. */
static int test_no_default_entry(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    nk_ui_focus_begin_frame(g);
    reg(g, 7u, 0.0f, 0.0f, 100.0f, 40.0f, NK_UI_FOCUS_NO_DEFAULT, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 0u, "a destructive-only scope starts with no focus");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 7u, "a move from no focus reaches it");
    nk_ui_focus_begin_frame(g);
    reg(g, 7u, 0.0f, 0.0f, 100.0f, 40.0f, NK_UI_FOCUS_NO_DEFAULT, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 7u, "once moved to, it keeps focus");
    nk_ui_focus_graph_destroy(g);

    g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    nk_ui_focus_begin_frame(g);
    reg(g, 1u, 0.0f, 0.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 2u, 0.0f, 50.0f, 100.0f, 40.0f, NK_UI_FOCUS_DEFAULT, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 3u, 0.0f, 100.0f, 100.0f, 40.0f, NK_UI_FOCUS_NO_DEFAULT, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 2u, "the DEFAULT entry is the first focus");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_grid(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    nk_ui_focus_begin_frame(g);
    grid(g, 3, 9, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 1u, "focus starts on the first entry");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2u, "right from 1 reaches 2");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 3u, "right from 2 reaches 3");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u, "right edge does not wrap");
    CHECK(nk_ui_focus_current(g) == 3u, "a failed move keeps focus");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 6u, "down from 3 reaches 6");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 9u, "down from 6 reaches 9");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 0u, "bottom edge does not wrap");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 8u, "left from 9 reaches 8");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 5u, "up from 8 reaches 5");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 2u, "up from 5 reaches 2 (not a diagonal)");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 0u, "top edge does not wrap");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_NONE) == 0u, "no direction no move");
    CHECK(nk_ui_focus_directional(NULL, 0, 5u, NK_UI_DIR_UP) == 5u, "stateless pick on NULL");
    /* #6330. A short action between two wide rows, across the page from
       their centres, still has to be visited on the way down and back. */
    nk_ui_focus_begin_frame(g);
    reg(g, 1, 0, 0, 900, 48, 0, NK_UI_SCOPE_ROOT, 0);
    reg(g, 2, 10, 60, 130, 48, 0, NK_UI_SCOPE_ROOT, 0);
    reg(g, 3, 0, 120, 900, 48, 0, NK_UI_SCOPE_ROOT, 0);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1) && nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2 &&
          nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 3 && nk_ui_focus_move(g, NK_UI_DIR_UP) == 2 &&
          nk_ui_focus_move(g, NK_UI_DIR_UP) == 1, "a wide row cannot bypass a shorter action");
    nk_ui_focus_begin_frame(g);
    reg(g, 1, 90, 0, 236, 44, 0, NK_UI_SCOPE_ROOT, 77);
    reg(g, 2, 0, 60, 236, 44, 0, NK_UI_SCOPE_ROOT, 77);
    reg(g, 3, 248, 60, 76, 44, 0, NK_UI_SCOPE_ROOT, 77);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 2) && nk_ui_focus_move(g, NK_UI_DIR_UP) == 1 &&
          nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2, "return to the button under the centre");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A control that owns left and right (a segmented control, a slider) in the middle
   of a 3x3 grid: left and right never leave it, up and down still do. */
static int test_owns_horizontal(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    int i;
    CHECK(g != NULL, "create graph");
    nk_ui_focus_begin_frame(g);
    for (i = 0; i < 9; ++i) {
        reg(g, (NkUiId)(i + 1), (float)((i % 3) * 110), (float)((i / 3) * 110), 100.0f, 100.0f,
            i == 4 ? NK_UI_FOCUS_OWNS_HORIZONTAL : 0u, NK_UI_SCOPE_ROOT, 0u);
    }
    nk_ui_focus_end_frame(g);
    CHECK(!nk_ui_focus_owns_horizontal(g), "a plain entry does not own left and right");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2u, "right from 1 reaches 2");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 5u, "down from 2 reaches the owning entry");
    CHECK(nk_ui_focus_owns_horizontal(g), "the focused entry owns left and right");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u, "right stays with the owning entry");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 0u, "left stays with the owning entry");
    CHECK(nk_ui_focus_current(g) == 5u, "focus is still on the owning entry");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 8u, "down still leaves it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 5u, "up comes back to it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 2u, "up still leaves it");
    CHECK(nk_ui_focus_owns_horizontal(NULL) == false, "a NULL graph owns nothing");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A frame of a 200 px page under a tab (1): a button (2), then a 500 px list to read (3), the
   page's last entry. */
static void read_list_frame(NkUiFocusGraph *g, float *scroll_y) {
    NkUiFocusScroller page = {400u, {0.0f, 50.0f, 300.0f, 200.0f}, 0.0f, 0.0f, 300.0f, 560.0f, 0u};
    NkUiFocusScrollRequest request;
    while (nk_ui_focus_take_scroll(g, &request)) *scroll_y = request.scroll_y;
    page.scroll_y = *scroll_y;
    nk_ui_focus_begin_frame(g);
    (void)nk_ui_focus_register_scroller(g, &page);
    reg(g, 1u, 0.0f, 0.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 2u, 0.0f, 50.0f - *scroll_y, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
    reg(g, 3u, 0.0f, 110.0f - *scroll_y, 300.0f, 500.0f,
        NK_UI_FOCUS_READS | NK_UI_FOCUS_OWNS_HORIZONTAL | NK_UI_FOCUS_NO_DEFAULT,
        NK_UI_SCOPE_ROOT, 400u);
    nk_ui_focus_end_frame(g);
}

/* A header (1), a list of ten rows (11 to 20, 40 px each) in a 200 px panel, and a footer (2). The
   wheel or the stick scrolled the focused row out of the panel, or half out: a move goes on in the
   list. It went to the header, which then lay under the row, or to the footer. */
static int test_move_from_out_of_view(void) {
    static const struct { NkUiId from; float scroll_y; NkUiNavDir dir; NkUiId to; const char *what; } moves[] = {
        {12u, 110.0f, NK_UI_DIR_DOWN, 13u, "Down from a row above the panel"},
        {12u, 70.0f, NK_UI_DIR_DOWN, 13u, "Down from a row half above it"},
        {17u, 20.0f, NK_UI_DIR_UP, 16u, "Up from a row below the panel"},
        {16u, 20.0f, NK_UI_DIR_UP, 15u, "Up from a row half below it"},
        {11u, 0.0f, NK_UI_DIR_UP, 1u, "Up from the first row still reaches the header"},
        {20u, 200.0f, NK_UI_DIR_DOWN, 2u, "Down from the last row still reaches the footer"}
    };
    size_t i, row;
    for (i = 0u; i < sizeof(moves) / sizeof(moves[0]); ++i) {
        NkUiFocusScroller list = {400u, {0.0f, 50.0f, 300.0f, 200.0f}, 0.0f, 0.0f, 300.0f, 400.0f, 0u};
        NkUiFocusGraph *g = nk_ui_focus_graph_create();
        CHECK(g != NULL, "create graph");
        list.scroll_y = moves[i].scroll_y;
        nk_ui_focus_begin_frame(g);
        (void)nk_ui_focus_register_scroller(g, &list);
        reg(g, 1u, 0.0f, 0.0f, 300.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
        for (row = 0u; row < 10u; ++row)
            reg(g, 11u + (NkUiId)row, 0.0f, 50.0f + 40.0f * (float)row - list.scroll_y, 300.0f, 40.0f, 0u,
                NK_UI_SCOPE_ROOT, 400u);
        reg(g, 2u, 0.0f, 260.0f, 300.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
        CHECK(nk_ui_focus_set(g, moves[i].from), "focus the row");
        nk_ui_focus_end_frame(g);
        CHECK(nk_ui_focus_move(g, moves[i].dir) == moves[i].to, moves[i].what);
        nk_ui_focus_graph_destroy(g);
    }
    return 1;
}

/* A list to read taller than its page (#5916): Down lands on its top, scrolls it a step at a
   time and rests at its end when nothing follows; Up reads back and leaves it at its top. No
   sideways move and no pointer press lands on it. */
static int test_list_to_read(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    float scroll = 0.0f, before;
    int moves;
    CHECK(g != NULL, "create graph");
    read_list_frame(g, &scroll);
    CHECK(nk_ui_focus_current(g) == 1u, "the first control has the focus");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u, "right does not land on the list");
    CHECK(!nk_ui_focus_accepts_pointer(g, 3u) && nk_ui_focus_accepts_pointer(g, 2u),
          "a pointer presses the button, never the list");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2u, "down reaches the button");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 3u, "and then the list");
    read_list_frame(g, &scroll);
    CHECK(scroll == 60.0f, "the list shows from its top");
    for (moves = 0; moves < 20; ++moves) {
        before = scroll;
        CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 0u && nk_ui_focus_current(g) == 3u,
              "down stays on the list");
        read_list_frame(g, &scroll);
        CHECK(scroll >= before && scroll - before <= 72.0f, "and reads one step on");
    }
    CHECK(scroll == 360.0f, "until its end shows, and rests there");
    for (moves = 0; moves < 20 && nk_ui_focus_current(g) == 3u; ++moves) {
        (void)nk_ui_focus_move(g, NK_UI_DIR_UP);
        read_list_frame(g, &scroll);
    }
    CHECK(moves == 6 && nk_ui_focus_current(g) == 2u && scroll == 0.0f,
          "up reads back in as many steps and leaves the list at its top");
    NkUiFocusScroller shelf = {400u, {0, 0, 300, 200}, 0, 0, 300, 400, 0};
    NkUiFocusScrollRequest request;
    nk_ui_focus_begin_frame(g);
    (void)nk_ui_focus_register_scroller(g, &shelf);
    reg(g, 1, 0, 0, 140, 240, 0, NK_UI_SCOPE_ROOT, 400);
    reg(g, 2, 160, 0, 140, 240, 0, NK_UI_SCOPE_ROOT, 400);
    reg(g, 3, 0, 250, 140, 150, 0, NK_UI_SCOPE_ROOT, 400);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1) && !nk_ui_focus_move(g, NK_UI_DIR_DOWN) &&
          nk_ui_focus_take_scroll(g, &request) && request.scroll_y == 40 &&
          nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2, "read a tall caption and move across its row");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* Rebuild after each press, including those that only scroll the caption. */
static int test_tall_button_between_bars(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScroller page = {10, {0, 60, 100, 100}, 0, 0, 100, 320, 0};
    NkUiFocusScrollRequest request;
    CHECK(g, "create graph");
    for (int step = 0; step <= 14; ++step) {
        while (nk_ui_focus_take_scroll(g, &request)) page.scroll_y = request.scroll_y;
        nk_ui_focus_begin_frame(g);
        CHECK(nk_ui_focus_register_scroller(g, &page), "register the short viewport");
        reg(g, 1, 0, 0, 100, 40, 0, 0, 0);
        reg(g, 2, 0, 60 - page.scroll_y, 100, 320, 0, 0, 10);
        reg(g, 3, 0, 180, 100, 40, 0, 0, 0);
        nk_ui_focus_end_frame(g);
        NkUiId expected = step == 0 || step >= 13 ? 1 : step == 6 || step == 7 ? 3 : 2;
        if (nk_ui_focus_current(g) != expected)
            fprintf(stderr, "Step %d at %.0f expected %u got %u\n", step, page.scroll_y, expected, nk_ui_focus_current(g));
        CHECK(nk_ui_focus_current(g) == expected, "visit header, tall button, footer and back in order");
        if (step == 5) CHECK(page.scroll_y == 220, "read to the foot before leaving");
        if (step == 12) CHECK(page.scroll_y == 0, "read back to the top before leaving");
        (void)nk_ui_focus_move(g, step < 7 ? NK_UI_DIR_DOWN : NK_UI_DIR_UP);
    }
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_diagonal_panels(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScroller a = {10, {0, 0, 100, 100}, 0, 0, 100, 100, 0};
    NkUiFocusScroller b = {11, {110, 120, 100, 100}, 0, 0, 100, 100, 0};
    CHECK(g, "create graph");
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &a) && nk_ui_focus_register_scroller(g, &b),
          "register two offset panels");
    reg(g, 1, 0, 0, 100, 40, NK_UI_FOCUS_ROW_MEMBER, 0, 10);
    reg(g, 2, 110, 120, 100, 40, NK_UI_FOCUS_ROW_MEMBER, 0, 11);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2 && nk_ui_focus_move(g, NK_UI_DIR_UP) == 1,
          "vertical moves connect panels entirely above and below one another");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A compact dialog's switch can extend behind the fixed buttons.
   Also try a body that shows only text. */
static int test_dialog_body_between_bars(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScroller body = {10, {0, 60, 300, 100}, 0, 0, 300, 360, 0};
    CHECK(g, "create graph");
    const float positions[] = {144, 244, 32, -68};
    for (size_t i = 0; i < sizeof(positions) / sizeof(positions[0]); ++i) {
        body.scroll_y = i < 2 ? 0 : 260;
        nk_ui_focus_begin_frame(g);
        CHECK(nk_ui_focus_register_scroller(g, &body), "register the dialog body");
        reg(g, 1, 210, 6, 80, 44, 0, 0, 0);
        reg(g, 2, 0, positions[i], 80, 44, 0, 0, 10);
        reg(g, 3, 210, 170, 80, 44, 0, 0, 0);
        nk_ui_focus_end_frame(g);
        CHECK(nk_ui_focus_set(g, 1) && nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2,
              "Down from the header visits the body before the footer");
        CHECK(nk_ui_focus_set(g, 3) && nk_ui_focus_move(g, NK_UI_DIR_UP) == 2,
              "Up from the footer visits the body before the header");
    }
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_partly_visible_child(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScroller outer = {10, {0, 100, 200, 200}, 0, 100, 200, 400, 0};
    NkUiFocusScroller inner = {11, {0, 0, 200, 150}, 0, 0, 200, 150, 10};
    CHECK(g, "create graph");
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &outer) && nk_ui_focus_register_scroller(g, &inner),
          "register nested panels");
    reg(g, 1, 0, 40, 80, 40, 0, 0, 0);
    reg(g, 2, 110, 10, 80, 100, 0, 0, 11);
    reg(g, 3, 0, 120, 80, 40, 0, 0, 10);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 3) && nk_ui_focus_move(g, NK_UI_DIR_UP) == 2,
          "visit the partly visible nested row before the fixed header");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A page of option rows under a tab strip (Settings > Enhanced): each row owns left and
   right and holds pointer-only choices, and the rows beside the strip name its active tab.
   Ids: 1 the play mode row; 11 to 14 the tabs, 11 active; 21 and 22 the rows, with the
   choices 31 to 33 and 41 to 42 inside them; 50 Back, a small button under the left end. */
static void reg_between(NkUiFocusGraph *g, NkUiId id, float x, float y, float w, float h,
                        uint32_t flags, NkUiId up, NkUiId down) {
    NkUiFocusEntry e;
    e.id = id;
    e.rect.x = x;
    e.rect.y = y;
    e.rect.w = w;
    e.rect.h = h;
    e.flags = flags;
    e.scope = NK_UI_SCOPE_ROOT;
    e.scroller = 0u;
    e.up = up;
    e.down = down;
    e.left = 0u;
    e.right = 0u;
    if (!nk_ui_focus_register(g, &e)) {
        fprintf(stderr, "register failed for id %u\n", (unsigned)id);
        exit(2);
    }
}

static void rows_and_tabs_frame(NkUiFocusGraph *g, bool named) {
    int i;
    nk_ui_focus_begin_frame(g);
    reg_between(g, 1u, 0.0f, 0.0f, 600.0f, 44.0f, NK_UI_FOCUS_OWNS_HORIZONTAL, 0u,
                named ? 11u : 0u);
    for (i = 0; i < 4; ++i) {
        reg(g, (NkUiId)(11 + i), (float)(i * 110), 60.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT,
            0u);
    }
    reg_between(g, 21u, 0.0f, 110.0f, 600.0f, 44.0f, NK_UI_FOCUS_OWNS_HORIZONTAL,
                named ? 11u : 0u, 0u);
    for (i = 0; i < 3; ++i) {
        reg(g, (NkUiId)(31 + i), 420.0f + (float)(i * 60), 115.0f, 50.0f, 34.0f,
            NK_UI_FOCUS_POINTER_ONLY, NK_UI_SCOPE_ROOT, 0u);
    }
    reg(g, 22u, 0.0f, 160.0f, 600.0f, 44.0f, NK_UI_FOCUS_OWNS_HORIZONTAL, NK_UI_SCOPE_ROOT, 0u);
    for (i = 0; i < 2; ++i) {
        reg(g, (NkUiId)(41 + i), 480.0f + (float)(i * 60), 165.0f, 50.0f, 34.0f,
            NK_UI_FOCUS_POINTER_ONLY, NK_UI_SCOPE_ROOT, 0u);
    }
    reg_between(g, 50u, 0.0f, 230.0f, 100.0f, 44.0f, 0u, named ? 22u : 0u, 0u);
    nk_ui_focus_end_frame(g);
}

/* Two columns of rows, as on Settings (#4530): the right column's second name wraps, so its
   rows sit lower than the left column's. Ids 1 to 3 on the left, 11 to 13 on the right; 12 is
   the tall row. Left and right stay in their row (ROW_MEMBER). 3 is disabled when asked. */
static void beside_frame(NkUiFocusGraph *g, bool named, bool disabled, uint32_t owns) {
    nk_ui_focus_begin_frame(g);
    reg(g, 1u, 0.0f, 0.0f, 200.0f, 34.0f, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 2u, 0.0f, 42.0f, 200.0f, 34.0f, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 3u, 0.0f, 84.0f, 200.0f, 34.0f,
        NK_UI_FOCUS_ROW_MEMBER | owns | (disabled ? NK_UI_FOCUS_DISABLED : 0u), NK_UI_SCOPE_ROOT, 0u);
    reg(g, 11u, 300.0f, 0.0f, 200.0f, 34.0f, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 12u, 300.0f, 42.0f, 200.0f, 59.0f, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 13u, 300.0f, 109.0f, 200.0f, 34.0f, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT, 0u);
    if (named) {
        for (NkUiId row = 1u; row <= 3u; ++row) {
            if (!nk_ui_focus_link_beside(g, row, 0u, row + 10u) ||
                !nk_ui_focus_link_beside(g, row + 10u, row, 0u)) {
                fprintf(stderr, "link failed for row %u\n", (unsigned)row);
                exit(2);
            }
        }
    }
    nk_ui_focus_end_frame(g);
}

static int test_named_beside(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    beside_frame(g, false, false, 0u);
    CHECK(nk_ui_focus_set(g, 3u) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 12u,
          "by position, right from the third row lands on the tall second row beside it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 2u, "and left from that row is the second row");
    beside_frame(g, true, false, 0u);
    CHECK(nk_ui_focus_set(g, 3u) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 13u,
          "a named right neighbour wins: the third row beside");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 3u, "a named left neighbour comes back");
    CHECK(nk_ui_focus_set(g, 12u) && nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 2u &&
              nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 12u,
          "the second rows pair up the same way");
    CHECK(nk_ui_focus_set(g, 11u) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u,
          "a link left at 0 moves by position: nothing right of the right column");
    beside_frame(g, true, true, 0u);
    CHECK(nk_ui_focus_set(g, 13u) && nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 0u,
          "a disabled named neighbour is passed over, and position finds no other in the row");
    beside_frame(g, true, false, NK_UI_FOCUS_OWNS_HORIZONTAL);
    CHECK(nk_ui_focus_set(g, 3u) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u,
          "a control that owns left and right keeps them, whatever it names");
    CHECK(!nk_ui_focus_link_beside(g, 99u, 1u, 2u) && !nk_ui_focus_link_beside(NULL, 1u, 0u, 0u),
          "only a registered entry takes links");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_pointer_only_and_named_neighbours(void) {
    static const NkUiId tab_order[] = {11u, 12u, 13u, 14u, 21u, 22u, 50u, 1u};
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    size_t i;
    CHECK(g != NULL, "create graph");
    /* A pointer-only entry is never the first focus, even when it is drawn first. */
    nk_ui_focus_begin_frame(g);
    reg(g, 31u, 0.0f, 0.0f, 50.0f, 34.0f, NK_UI_FOCUS_POINTER_ONLY, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 21u, 0.0f, 50.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 21u, "first focus passes over a pointer-only entry");
    nk_ui_focus_graph_destroy(g);

    /* Position alone enters the nearest tab. Back must visit both rows
       before returning to the tabs, even without named neighbours. */
    g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    rows_and_tabs_frame(g, false);
    CHECK(nk_ui_focus_current(g) == 1u, "focus starts on the first row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 13u, "by position, down picks the nearest tab");
    CHECK(nk_ui_focus_set(g, 50u), "focus Back");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 22u &&
          nk_ui_focus_move(g, NK_UI_DIR_UP) == 21u, "up from Back visits both rows");
    nk_ui_focus_graph_destroy(g);

    g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    rows_and_tabs_frame(g, true);
    CHECK(nk_ui_focus_current(g) == 1u, "focus starts on the first row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 11u, "down enters the strip at the named tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 12u, "right reaches the next tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 13u, "and the one after it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 12u, "left comes back along the strip");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 21u,
          "down from a tab reaches the first row, not a choice inside it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u && nk_ui_focus_current(g) == 21u,
          "right stays with the row: its choices are not focus stops");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 22u, "down reaches the next row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 50u, "down from the last row reaches Back");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 22u, "up from Back reaches the row it names");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 21u, "up reaches the first row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 11u, "up from the first row reaches the named tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 1u, "up from the strip reaches the row above");
    /* Tab passes over every choice and still stops on every tab. */
    for (i = 0; i < sizeof(tab_order) / sizeof(tab_order[0]); ++i) {
        CHECK(nk_ui_focus_cycle(g, false) == tab_order[i], "Tab follows the rows and tabs");
    }
    CHECK(nk_ui_focus_cycle(g, true) == 50u, "Shift+Tab wraps to Back");
    CHECK(nk_ui_focus_cycle(g, true) == 22u, "Shift+Tab passes over the choices");
    /* A pointer press still focuses a choice, and the keys then leave it for a row. */
    CHECK(nk_ui_focus_accepts_pointer(g, 32u), "a pointer can press a choice");
    CHECK(nk_ui_focus_set(g, 32u) && nk_ui_focus_current(g) == 32u, "a press focuses the choice");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 22u, "down from a pressed choice reaches a row");
    CHECK(nk_ui_focus_set(g, 32u), "focus the choice again");
    CHECK(nk_ui_focus_cycle(g, false) == 22u, "Tab from a pressed choice reaches the next row");
    /* A row its scroll container clips away whole is not a target from outside the
       container: with the list (scroller 90) scrolled down, row 21 lies behind the play
       mode row and row 22 behind the strip, and the moves outside the list pass them by. */
    nk_ui_focus_begin_frame(g);
    {
        NkUiFocusScroller list;
        list.id = 90u;
        list.viewport = (NkUiRect){0.0f, 110.0f, 600.0f, 94.0f};
        list.scroll_x = 0.0f;
        list.scroll_y = 100.0f;
        list.content_w = 600.0f;
        list.content_h = 194.0f;
        list.parent = 0u;
        CHECK(nk_ui_focus_register_scroller(g, &list), "register the list");
    }
    reg(g, 1u, 0.0f, 0.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    for (i = 0; i < 4; ++i) {
        reg(g, (NkUiId)(11 + i), (float)(i * 110), 60.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT,
            0u);
    }
    reg(g, 21u, 0.0f, 10.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    reg(g, 22u, 0.0f, 60.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    reg(g, 23u, 0.0f, 110.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    reg(g, 24u, 0.0f, 160.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    reg(g, 50u, 0.0f, 230.0f, 100.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1u), "focus the play mode row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 13u, "down passes the row hidden behind it");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 14u, "right along the strip passes row 22");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 1u, "up from the strip passes the hidden rows");
    CHECK(nk_ui_focus_set(g, 13u), "focus a tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 23u, "down from the strip takes a row on screen");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 22u, "inside the list, up reaches a hidden row");
    /* A named neighbour that is missing is ignored: the move is by position. */
    nk_ui_focus_begin_frame(g);
    reg_between(g, 1u, 0.0f, 0.0f, 600.0f, 44.0f, 0u, 0u, 99u);
    reg(g, 21u, 0.0f, 110.0f, 600.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1u), "focus the row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 21u, "a missing named neighbour falls back");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A page that scrolls (scroller 200, 300 high, 500 of content) holding a tab, a list that
   scrolls inside it (scroller 90, 100 high, six rows of 50) and a Back button under the list,
   as the page and the list are scrolled. `nested` tells the graph the list sits in the page. */
static void nested_frame(NkUiFocusGraph *g, float page_scroll, float list_scroll, bool nested) {
    NkUiFocusScroller page;
    NkUiFocusScroller list;
    int i;
    nk_ui_focus_begin_frame(g);
    page.id = 200u;
    page.viewport = (NkUiRect){0.0f, 0.0f, 600.0f, 300.0f};
    page.scroll_x = 0.0f;
    page.scroll_y = page_scroll;
    page.content_w = 600.0f;
    page.content_h = 500.0f;
    page.parent = 0u;
    list.id = 90u;
    list.viewport = (NkUiRect){0.0f, 70.0f - page_scroll, 600.0f, 100.0f};
    list.scroll_x = 0.0f;
    list.scroll_y = list_scroll;
    list.content_w = 600.0f;
    list.content_h = 300.0f;
    list.parent = nested ? 200u : 0u;
    if (!nk_ui_focus_register_scroller(g, &page) || !nk_ui_focus_register_scroller(g, &list)) {
        exit(2);
    }
    reg(g, 11u, 0.0f, 20.0f - page_scroll, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 200u);
    for (i = 0; i < 6; ++i) {
        reg(g, (NkUiId)(21 + i), 0.0f, 70.0f - page_scroll + (float)(i * 50) - list_scroll,
            600.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    }
    reg(g, 50u, 0.0f, 340.0f - page_scroll, 100.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 200u);
    nk_ui_focus_end_frame(g);
}

/* nk_ui_focus_place callbacks: the page of nested_frame scrolled to 200, after its content
   grew to 640 and pushed Back down to 280, its last 24 px under the page's edge. */
static bool grown_rect(void *user, NkUiId id, NkUiRect *rect) {
    (void)user;
    if (id == 200u) {
        *rect = (NkUiRect){0.0f, 0.0f, 600.0f, 300.0f};
        return true;
    }
    if (id != 50u) return false;
    *rect = (NkUiRect){0.0f, 280.0f, 100.0f, 44.0f};
    return true;
}

static bool grown_scroll(void *user, NkUiId id, float *scroll_y, float *content_h) {
    (void)user;
    if (id != 200u) return false;
    *scroll_y = 200.0f;
    *content_h = 640.0f;
    return true;
}

/* A list that scrolls inside a page that scrolls (Settings > Enhanced at Larger text, review
   of #2644). A control in the list is inside the page too: it reaches a control the page has
   out of view. Focus is brought into view through both containers. And where the layout
   that follows a focus change moves the focused control, it is brought into view again. */
static int test_nested_scrollers(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    /* The list at its end: its last row is on screen, Back is under the page's edge. */
    nested_frame(g, 0.0f, 200.0f, false);
    CHECK(nk_ui_focus_set(g, 26u), "focus the last row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 0u && nk_ui_focus_current(g) == 26u,
          "from a container that is not in the page, Back out of view is no target");
    nested_frame(g, 0.0f, 200.0f, true);
    CHECK(nk_ui_focus_current(g) == 26u, "focus stays on the last row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 50u,
          "down from the last row of a list in the page reaches Back, out of view");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u && r.scroll_y == 84.0f,
          "and the page scrolls Back into view");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "one scroll shows Back");
    CHECK(nk_ui_focus_set(g, 11u), "focus the tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 25u,
          "from the page, a row the list has out of view is still no target");
    /* The page scrolled 100: the list's top 30 px, and its first row with them, are above
       the page's edge. */
    nested_frame(g, 100.0f, 0.0f, true);
    CHECK(nk_ui_focus_set(g, 21u), "focus the first row");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u && r.scroll_y == 70.0f,
          "a row its list shows whole is brought into view by the page");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "the list need not move");
    /* The list scrolled too: the row needs both, its own container first. */
    nested_frame(g, 100.0f, 100.0f, true);
    CHECK(nk_ui_focus_set(g, 24u), "focus a row on screen");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "which needs no scroll");
    CHECK(nk_ui_focus_set(g, 21u), "focus the first row, out of the list and of the page");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 90u && r.scroll_y == 0.0f,
          "the list scrolls the row in");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u && r.scroll_y == 70.0f,
          "then the page scrolls to where the list shows it");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "two scrolls show the row");
    CHECK(nk_ui_focus_scroll_into_view(g, 21u, &r) && r.scroller == 90u,
          "asked about one container, the answer is the row's own");
    /* Back is whole when focus moves to it; the layout that follows moves it. */
    nested_frame(g, 200.0f, 200.0f, true);
    CHECK(nk_ui_focus_set(g, 50u), "focus Back, on screen");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "which needs no scroll");
    nk_ui_focus_place(g, grown_rect, grown_scroll, NULL);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u && r.scroll_y == 224.0f,
          "the layout after the move put Back under the edge: it is brought into view");
    nk_ui_focus_place(g, grown_rect, grown_scroll, NULL);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 224.0f,
          "and the layout after that is judged once more");
    nk_ui_focus_place(g, grown_rect, grown_scroll, NULL);
    CHECK(!nk_ui_focus_take_scroll(g, &r),
          "later layouts leave the page where the user scrolls it");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A pointer held on a row the page's edge cuts moves nothing, now or in the layouts after it;
   the release brings the row into view. */
static int test_hold_scrolls_at_the_release(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    int frame;
    CHECK(g != NULL, "create graph");
    nested_frame(g, 100.0f, 0.0f, true);
    CHECK(!nk_ui_focus_hold(g, 999u), "nothing to hold");
    CHECK(nk_ui_focus_set(g, 24u) && nk_ui_focus_hold(g, 21u) && nk_ui_focus_current(g) == 21u,
          "the press focuses the first row, its top cut by the page");
    for (frame = 0; frame < 4; ++frame) {
        CHECK(!nk_ui_focus_take_scroll(g, &r), "and scrolls nothing while it is held");
        nested_frame(g, 100.0f, 0.0f, true);
    }
    CHECK(nk_ui_focus_press(g, 21u) && nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u &&
              r.scroll_y == 70.0f,
          "the release shows the row whole");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A page body (scroller 400, 200 high, 900 of content) under a tab (50), laid out scrolled by
   scroll_y: a title that takes no focus, `head` high, then buttons 51 to 53, 100 apart. */
static void headed_page(NkUiFocusGraph *g, float scroll_y, float head) {
    NkUiFocusScroller page = {400u, {0.0f, 100.0f, 400.0f, 200.0f}, 0.0f, scroll_y, 400.0f,
                              900.0f, 0u};
    int i;
    nk_ui_focus_begin_frame(g);
    if (!nk_ui_focus_register_scroller(g, &page)) {
        exit(2);
    }
    reg(g, 50u, 0.0f, 0.0f, 100.0f, 10.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    for (i = 0; i < 3; ++i) {
        reg(g, (NkUiId)(51 + i), 0.0f, 100.0f + head + 100.0f * (float)i - scroll_y, 200.0f, 40.0f,
            0u, NK_UI_SCOPE_ROOT, 400u);
    }
    nk_ui_focus_end_frame(g);
}

/* #5337: what lies above a page's first control takes no focus, so a move there shows it. */
static int test_move_to_the_first_control_shows_the_top(void) {
    NkUiFocusScrollRequest r;
    NkUiId around[4];
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    headed_page(g, 250.0f, 120.0f);
    CHECK(nk_ui_focus_containers(g, 52u, around, 4u) == 1u && around[0] == 400u &&
              nk_ui_focus_containers(g, 50u, around, 4u) == 0u,
          "a control names the containers around it");
    CHECK(nk_ui_focus_set(g, 53u), "focus the last button");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 52u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y > 200.0f && r.scroll_y <= 220.0f,
          "a control with another above it scrolls by the least it takes");
    headed_page(g, 210.0f, 120.0f);
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 51u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroller == 400u && r.scroll_y == 0.0f,
          "a move to the first control scrolls the page to its top");
    CHECK(nk_ui_focus_set(g, 52u) && nk_ui_focus_cycle(g, true) == 51u &&
              nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 0.0f,
          "Shift+Tab to the first control scrolls the page to its top");
    CHECK(nk_ui_focus_set(g, 51u) && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y > 100.0f && r.scroll_y <= 120.0f,
          "a press on the first control scrolls no further than it takes");

    /* A title taller than the room above the control: the control wins, then Up shows the top. */
    headed_page(g, 400.0f, 300.0f);
    CHECK(nk_ui_focus_set(g, 52u), "a tall title");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 51u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y > 280.0f && r.scroll_y <= 300.0f,
          "a first control that does not fit with the top is shown itself");
    headed_page(g, 300.0f, 300.0f);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 50u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroller == 400u && r.scroll_y == 0.0f && !nk_ui_focus_take_scroll(g, &r),
          "Up out of the page scrolls it to its top");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* The next layout of headed_page's body, not scrolled yet, for nk_ui_focus_place. */
static bool headed_rect(void *user, NkUiId id, NkUiRect *rect) {
    const float *at = (const float *)user; /* the scroll and the title's height */
    if (id == 400u) {
        *rect = (NkUiRect){0.0f, 100.0f, 400.0f, 200.0f};
    } else if (id >= 51u && id <= 53u) {
        *rect = (NkUiRect){0.0f, 100.0f + at[1] + 100.0f * (float)(id - 51u) - at[0], 200.0f,
                           40.0f};
    } else {
        *rect = (NkUiRect){0.0f, 0.0f, 100.0f, 10.0f};
    }
    return true;
}

static bool headed_scroll(void *user, NkUiId id, float *scroll_y, float *content_h) {
    const float *at = (const float *)user;
    (void)id;
    *scroll_y = at[0];
    *content_h = 900.0f;
    return true;
}

/* #5337: the layouts after a move keep to what the move asked for: the page's top. */
static int test_the_layouts_after_a_move_keep_the_top(void) {
    float at[2] = {210.0f, 120.0f};
    NkUiFocusScrollRequest r;
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    headed_page(g, at[0], at[1]);
    CHECK(nk_ui_focus_set(g, 52u) && nk_ui_focus_move(g, NK_UI_DIR_UP) == 51u,
          "move to the first control");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    nk_ui_focus_place(g, headed_rect, headed_scroll, at);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 0.0f,
          "the layout after the move still asks for the top");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* #5337: the stick scrolled the focused control away: a move or Tab with nowhere to go brings
   it back, and moves nothing when it is in view. */
static int test_a_move_with_nowhere_to_go_shows_the_focus(void) {
    static const NkUiNavDir dirs[3] = {NK_UI_DIR_DOWN, NK_UI_DIR_LEFT, NK_UI_DIR_RIGHT};
    NkUiFocusScroller page = {400u, {0.0f, 40.0f, 400.0f, 200.0f}, 0.0f, 0.0f, 400.0f, 900.0f,
                              0u};
    NkUiFocusScrollRequest r;
    size_t i;
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph");
    headed_page(g, 0.0f, 120.0f);
    CHECK(nk_ui_focus_set(g, 53u), "focus the last button");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    for (i = 0u; i < 3u; ++i) {
        CHECK(nk_ui_focus_move(g, dirs[i]) == 0u && nk_ui_focus_current(g) == 53u &&
                  nk_ui_focus_take_scroll(g, &r) && r.scroller == 400u && r.scroll_y >= 160.0f,
              "a move with nothing there brings the focused control back into view");
    }
    headed_page(g, 200.0f, 120.0f);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 0u && !nk_ui_focus_take_scroll(g, &r),
          "and scrolls nothing when it is in view");
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &page), "register the page");
    reg(g, 53u, 0.0f, 640.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_cycle(g, false) == 0u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y >= 440.0f,
          "Tab on the only control brings it back into view");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* #5337: Up on a page's first control with nothing above it: focus stays, the top shows. */
static int test_up_with_nothing_above_shows_the_top(void) {
    NkUiFocusScroller page = {400u, {0.0f, 40.0f, 400.0f, 200.0f}, 0.0f, 300.0f, 400.0f, 900.0f,
                              0u};
    NkUiFocusScrollRequest r;
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create the graph");
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &page), "register the page");
    reg(g, 51u, 0.0f, 50.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
    reg(g, 52u, 0.0f, 150.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 51u), "focus the first control");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 0u && nk_ui_focus_current(g) == 51u &&
              nk_ui_focus_take_scroll(g, &r) && r.scroller == 400u && r.scroll_y == 0.0f,
          "Up with nothing above scrolls the page to its top and keeps the focus");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 0u && !nk_ui_focus_take_scroll(g, &r),
          "a left move with nothing there scrolls nothing");
    /* Up pressed again before the layouts after the last move are done: they do not pull the
       page back down to a control that does not fit with its top. */
    {
        float at[2] = {300.0f, 300.0f};
        nk_ui_focus_begin_frame(g);
        CHECK(nk_ui_focus_register_scroller(g, &page), "register the page again");
        reg(g, 51u, 0.0f, 40.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
        reg(g, 52u, 0.0f, 140.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 400u);
        nk_ui_focus_end_frame(g);
        CHECK(nk_ui_focus_set(g, 52u) && nk_ui_focus_move(g, NK_UI_DIR_UP) == 51u &&
                  nk_ui_focus_move(g, NK_UI_DIR_UP) == 0u && nk_ui_focus_take_scroll(g, &r) &&
                  r.scroll_y == 0.0f,
              "two quick Up presses show the top");
        at[0] = 0.0f;
        nk_ui_focus_place(g, headed_rect, headed_scroll, at);
        CHECK(!nk_ui_focus_take_scroll(g, &r), "and the next layout leaves it there");
    }
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A page body that scrolls (scroller 300) under a top bar, holding one control, a button
   far down its text (the About page's Third-party notices at Larger text). With the body
   scrolled to text and the button out of view, the body shows none of its controls: Down from
   the top bar still lands on the button, and the body scrolls it into view (audit 2026-11-17,
   F-f3ac8b3e: the move found no target and did nothing). */
static void body_frame(NkUiFocusGraph *g, float body_scroll, bool second_control) {
    NkUiFocusScroller body;
    nk_ui_focus_begin_frame(g);
    body.id = 300u;
    body.viewport = (NkUiRect){0.0f, 60.0f, 600.0f, 240.0f};
    body.scroll_x = 0.0f;
    body.scroll_y = body_scroll;
    body.content_w = 600.0f;
    body.content_h = 900.0f;
    body.parent = 0u;
    if (!nk_ui_focus_register_scroller(g, &body)) {
        exit(2);
    }
    reg(g, 1u, 0.0f, 0.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 31u, 0.0f, 60.0f + 700.0f - body_scroll, 200.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 300u);
    if (second_control) {
        reg(g, 32u, 0.0f, 60.0f + 100.0f - body_scroll, 200.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT,
            300u);
    }
    nk_ui_focus_end_frame(g);
}

static int test_scroller_showing_no_control(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    body_frame(g, 0.0f, false);
    CHECK(nk_ui_focus_set(g, 1u), "focus the top bar's tab");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 31u,
          "down from the top bar reaches the body's one control, out of view");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 300u && r.scroll_y > 0.0f,
          "and the body scrolls it into view");
    /* With a control of the body on screen, the clipped one stays no target from outside. */
    body_frame(g, 0.0f, true);
    CHECK(nk_ui_focus_set(g, 1u), "focus the tab again");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 32u,
          "down takes the control the body shows");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A list (scroller 90) nested in a page body (scroller 200) under a top bar, with the body
   scrolled so the whole list is above its edge while the list itself shows its first rows,
   and a Back button the body shows (Settings > Enhanced at Larger text in a small window).
   The rows lie in their own list's view but not on screen: from the top bar, outside both
   containers, Up finds no target, as a row only the list clips would not be one (audit
   2026-11-17, F-142b3475: only the row's own container was checked, and Up jumped to a row
   the body had out of view). From inside the body or the list, the rows are reached and
   scrolled into view as before. */
static void nested_hidden_frame(NkUiFocusGraph *g, bool back) {
    NkUiFocusScroller body;
    NkUiFocusScroller list;
    nk_ui_focus_begin_frame(g);
    body.id = 200u;
    body.viewport = (NkUiRect){0.0f, 60.0f, 600.0f, 300.0f};
    body.scroll_x = 0.0f;
    body.scroll_y = 300.0f;
    body.content_w = 600.0f;
    body.content_h = 800.0f;
    body.parent = 0u;
    list.id = 90u;
    list.viewport = (NkUiRect){0.0f, -240.0f, 600.0f, 100.0f};
    list.scroll_x = 0.0f;
    list.scroll_y = 0.0f;
    list.content_w = 600.0f;
    list.content_h = 300.0f;
    list.parent = 200u;
    if (!nk_ui_focus_register_scroller(g, &body) || !nk_ui_focus_register_scroller(g, &list)) {
        exit(2);
    }
    reg(g, 1u, 0.0f, 0.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 21u, 0.0f, -240.0f, 600.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    reg(g, 22u, 0.0f, -190.0f, 600.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 90u);
    if (back) {
        reg(g, 50u, 0.0f, 160.0f, 100.0f, 44.0f, 0u, NK_UI_SCOPE_ROOT, 200u);
    }
    nk_ui_focus_end_frame(g);
}

static int test_nested_scroller_hides_its_list(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    nested_hidden_frame(g, true);
    CHECK(nk_ui_focus_set(g, 1u), "focus the top bar");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 0u && nk_ui_focus_current(g) == 1u,
          "from outside both containers, a row the body has out of view is no target");
    CHECK(nk_ui_focus_set(g, 50u), "focus Back, in the body");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 1u,
          "up from Back, in the body, reaches the top bar, the nearer control");
    nk_ui_focus_graph_destroy(g);
    g = nk_ui_focus_graph_create();
    CHECK(g != NULL, "create graph again");
    /* The body shows none of its controls: its clipped ones are targets, and the one a move
       lands on is brought into view. */
    nested_hidden_frame(g, false);
    CHECK(nk_ui_focus_set(g, 1u), "focus the top bar again");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 22u,
          "with nothing of the body on screen, up reaches the nearer row");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 200u,
          "and the body scrolls it into view");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_ragged_row(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusEntry list[3];
    CHECK(g != NULL, "create graph");
    /* Seven tiles in rows of three: the last row holds one tile under column 0. */
    nk_ui_focus_begin_frame(g);
    grid(g, 3, 7, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 6u), "focus tile 6 (row 1, column 2)");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 7u, "down from the last column lands on the ragged tile");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 4u, "up from the ragged tile returns to column 0");
    CHECK(nk_ui_focus_set(g, 5u), "focus tile 5");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 7u, "down from the middle column lands on the ragged tile");

    /* Eight tiles: the last row has two. Column 2 chooses the nearer one. */
    nk_ui_focus_begin_frame(g);
    grid(g, 3, 8, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 6u), "focus tile 6");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 8u, "down picks the nearer tile of a short row");

    /* Tiles that are ROW_MEMBER never leave the row sideways. */
    nk_ui_focus_begin_frame(g);
    grid(g, 3, 7, NK_UI_FOCUS_ROW_MEMBER, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 7u), "focus the ragged tile");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 0u, "row end: right fails instead of jumping up a row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 0u, "row end: left fails");
    CHECK(nk_ui_focus_current(g) == 7u, "focus stays");

    /* Staggered rows with no overlap still connect when nothing better exists. */
    list[0].id = 1u; list[0].rect = (NkUiRect){0.0f, 0.0f, 100.0f, 30.0f};
    list[1].id = 2u; list[1].rect = (NkUiRect){150.0f, 40.0f, 100.0f, 30.0f};
    list[2].id = 3u; list[2].rect = (NkUiRect){150.0f, 0.0f, 100.0f, 30.0f};
    list[0].flags = list[1].flags = list[2].flags = 0u;
    list[0].scope = list[1].scope = list[2].scope = 0u;
    list[0].scroller = list[1].scroller = list[2].scroller = 0u;
    list[0].up = list[1].up = list[2].up = 0u;
    list[0].down = list[1].down = list[2].down = 0u;
    list[0].left = list[1].left = list[2].left = 0u;
    list[0].right = list[1].right = list[2].right = 0u;
    CHECK(nk_ui_focus_directional(list, 3, 1u, NK_UI_DIR_RIGHT) == 3u,
          "an overlapping row beats a staggered one");
    CHECK(nk_ui_focus_directional(list, 2, 1u, NK_UI_DIR_RIGHT) == 2u,
          "a staggered tile is reachable when it is the only candidate");

    /* A card's actions: a primary button and a second button on one row, and a link
       under the primary one whose centre is a few pixels to the right of the
       primary's centre. Right from the primary reaches the second button, not the
       link below it. */
    list[0].id = 1u; list[0].rect = (NkUiRect){228.0f, 435.0f, 157.0f, 45.0f};
    list[1].id = 2u; list[1].rect = (NkUiRect){397.0f, 435.0f, 133.0f, 45.0f};
    list[2].id = 3u; list[2].rect = (NkUiRect){228.0f, 493.0f, 165.0f, 45.0f};
    CHECK(nk_ui_focus_directional(list, 3, 1u, NK_UI_DIR_RIGHT) == 2u,
          "right from a button skips a wider control under it");
    CHECK(nk_ui_focus_directional(list, 3, 1u, NK_UI_DIR_DOWN) == 3u,
          "down from the button still reaches the control under it");
    CHECK(nk_ui_focus_directional(list, 3, 3u, NK_UI_DIR_RIGHT) == 2u,
          "right from a control under a button still reaches the next row's button");
    /* #6330: a list scrolled behind two tabs. Only the bottom of its first
       visible row shows, below the tabs. Its centre is between theirs. */
    NkUiFocusScroller panel = {10u, {0, 50, 200, 100}, 0, 30, 200, 300, 0u};
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &panel), "register the list below the tabs");
    reg(g, 1u, 10, 0, 80, 40, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 2u, 110, 0, 80, 40, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 3u, 0, 20, 200, 40, 0u, NK_UI_SCOPE_ROOT, 10u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1u) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2u &&
              nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 1u,
          "the clipped part of a row cannot take a sideways move between tabs");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 3u, "Down still reaches the visible row");
    panel.viewport.w = panel.content_w = 300;
    nk_ui_focus_begin_frame(g);
    CHECK(nk_ui_focus_register_scroller(g, &panel), "register a wider list");
    reg(g, 1, 10, 0, 80, 40, 0, 0, 0);
    reg(g, 2, 200, 0, 80, 40, 0, 0, 0);
    reg(g, 3, 100, 20, 20, 40, 0, 0, 10);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_set(g, 1) && nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2 &&
          nk_ui_focus_move(g, NK_UI_DIR_LEFT) == 1, "a narrow clipped button cannot steal a tab move");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* Ten 300x100 rows in a 300x200 scroller with 1000 of content, scrolled by scroll_y. */
static void list_frame(NkUiFocusGraph *g, float scroll_y) {
    NkUiFocusScroller s;
    int i;
    nk_ui_focus_begin_frame(g);
    s.id = 100u;
    s.viewport = (NkUiRect){0.0f, 0.0f, 300.0f, 200.0f};
    s.scroll_x = 0.0f;
    s.scroll_y = scroll_y;
    s.content_w = 300.0f;
    s.content_h = 1000.0f;
    s.parent = 0u;
    if (!nk_ui_focus_register_scroller(g, &s)) {
        exit(2);
    }
    for (i = 0; i < 10; ++i) {
        reg(g, (NkUiId)(i + 1), 0.0f, (float)(i * 100) - scroll_y, 300.0f, 100.0f, 0u,
            NK_UI_SCOPE_ROOT, 100u);
    }
    nk_ui_focus_end_frame(g);
}

/* nk_ui_focus_place callbacks: the list as drawn 150 px down, row 3 unplaced. */
static bool placed_rect(void *user, NkUiId id, NkUiRect *rect) {
    (void)user;
    if (id == 100u) {
        *rect = (NkUiRect){0.0f, 0.0f, 300.0f, 200.0f};
        return true;
    }
    if (id == 3u || id < 1u || id > 10u) return false;
    *rect = (NkUiRect){0.0f, (float)((int)id - 1) * 100.0f - 150.0f, 300.0f, 100.0f};
    return true;
}

static bool placed_scroll(void *user, NkUiId id, float *scroll_y, float *content_h) {
    (void)user;
    if (id != 100u) return false;
    *scroll_y = 150.0f;
    *content_h = 1000.0f;
    return true;
}

/* Registered with the frame before's layout, the graph takes the layout just
   drawn: moves before the next frame judge rows where the user sees them. */
static int test_place_follows_the_layout(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    list_frame(g, 0.0f);
    nk_ui_focus_place(g, placed_rect, placed_scroll, NULL);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2u, "down to row 2");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 100.0f,
          "row 2, half above the drawn list, scrolls back into view");
    CHECK(nk_ui_focus_scroll_into_view(g, 3u, &r) && r.scroll_y == 250.0f,
          "row 3, which the layout did not place, keeps its registered rect");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* One frame of list_frame's rows as nk_ui runs it: the list opened (and registered) with the
   scroll g_shift_laid, which its layout uses, and every row from g_shift_from on pushed
   g_shift down its content (a card appeared above them, or a control moved to another row of
   the page). After the layout the list reports g_shift_now: a scroll asked for while the
   frame was built (a Page key's) reaches the layout only on the next frame. */
static float g_shift_laid;
static float g_shift_now;
static float g_shift;
static int g_shift_from;

static bool shifted_rect(void *user, NkUiId id, NkUiRect *rect) {
    (void)user;
    if (id == 100u) {
        *rect = (NkUiRect){0.0f, 0.0f, 300.0f, 200.0f};
        return true;
    }
    if (id < 1u || id > 10u) return false;
    *rect = (NkUiRect){0.0f, (float)((int)id - 1) * 100.0f - g_shift_laid +
                                 ((int)id >= g_shift_from ? g_shift : 0.0f),
                       300.0f, 100.0f};
    return true;
}

static bool shifted_scroll(void *user, NkUiId id, float *scroll_y, float *content_h) {
    (void)user;
    if (id != 100u) return false;
    *scroll_y = g_shift_now;
    *content_h = 1000.0f + g_shift;
    return true;
}

static void shifted_frame(NkUiFocusGraph *g, float laid, float now, float shift, int from) {
    NkUiFocusScroller s;
    NkUiRect row;
    int i;
    g_shift_laid = laid;
    g_shift_now = now;
    g_shift = shift;
    g_shift_from = from;
    nk_ui_focus_begin_frame(g);
    s.id = 100u;
    s.viewport = (NkUiRect){0.0f, 0.0f, 300.0f, 200.0f};
    s.scroll_x = 0.0f;
    s.scroll_y = laid;
    s.content_w = 300.0f;
    s.content_h = 1000.0f + shift;
    s.parent = 0u;
    if (!nk_ui_focus_register_scroller(g, &s)) {
        exit(2);
    }
    for (i = 0; i < 10; ++i) {
        (void)shifted_rect(NULL, (NkUiId)(i + 1), &row);
        reg(g, (NkUiId)(i + 1), row.x, row.y, row.w, row.h, 0u, NK_UI_SCOPE_ROOT, 100u);
    }
    nk_ui_focus_end_frame(g);
    nk_ui_focus_place(g, shifted_rect, shifted_scroll, NULL);
}

static void shifted_layout(NkUiFocusGraph *g, float scroll_y, float shift, int from) {
    shifted_frame(g, scroll_y, scroll_y, shift, from);
}

/* #4505 review: long after focus last moved, the page changes shape under the focused control
   on its own (a library refresh moved Play mode to another row; a card appeared above it). A
   control the screen showed whole, moved out of view by that layout, is brought into view
   again; nothing moves for a scroll alone, for a move that keeps it in view, or for a control
   the user had scrolled away from. Focus never changes. */
static int test_place_follows_a_moved_focus(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    list_frame(g, 300.0f);
    CHECK(nk_ui_focus_set(g, 4u), "focus row 4, at the top of the list");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "which is in view");
    shifted_layout(g, 300.0f, 0.0f, 1);
    shifted_layout(g, 300.0f, 0.0f, 1);
    shifted_layout(g, 300.0f, 0.0f, 1);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "layouts that keep it in place ask for nothing");
    /* A card 250 tall appears above rows 3 on: row 4 is now 550..650 of the content, below
       the list's 300..500. */
    shifted_layout(g, 300.0f, 250.0f, 3);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 100u && r.scroll_y == 450.0f,
          "row 4, pushed under the list's edge, is brought into view");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "by one scroll");
    CHECK(nk_ui_focus_current(g) == 4u, "focus stays on row 4");
    shifted_layout(g, 450.0f, 250.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "the scroll shows it: nothing more");
    /* The card goes again: row 4 moves up the content to 300..400, above the list's 450. */
    shifted_layout(g, 450.0f, 0.0f, 3);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 300.0f,
          "row 4, moved above the list's top, is brought into view");
    shifted_layout(g, 300.0f, 0.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "and is shown");
    /* A move that keeps it whole asks for nothing. */
    shifted_layout(g, 300.0f, 50.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "row 4 moved 50 and is still whole");
    /* A Page key scrolls the list to 600 while the frame is built: that frame's layout still
       has the list at 300, the next one at 600, with row 4 above its top (the Online play
       card's Page Up, test_player_screens.c). */
    shifted_frame(g, 300.0f, 600.0f, 50.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "a scroll asked for during the frame is no move");
    shifted_layout(g, 600.0f, 50.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "the list stays where the Page key scrolled it");
    shifted_layout(g, 300.0f, 50.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "scrolled back, row 4 is whole again");
    /* The user scrolls row 4 out of view: a scroll alone is no move. */
    shifted_layout(g, 700.0f, 50.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "the list stays where the user scrolled it");
    /* Moved while out of view, it stays out of view. */
    shifted_layout(g, 700.0f, 0.0f, 3);
    CHECK(!nk_ui_focus_take_scroll(g, &r),
          "a control the user scrolled away from is not brought back by a later layout");
    CHECK(nk_ui_focus_current(g) == 4u, "focus never moved");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* #4521: a card's buttons bring the card into view with them. The page (300) is 200 px tall
   and scrolled to 400 of its 1000; the card (500) starts above the page's edge and its two
   buttons (501, 502) are on screen. Card and button edges are in the page's viewport. An
   inner list (301), when it is there, is taller than the page and holds the buttons. */
typedef struct {
    float card_top, card_bottom;
    float button_top, button_h;
    bool inner;
    float view_h;   /* the page's height on the window */
    float list_top; /* the inner list's */
} ContextPage;

static const ContextPage k_context_page = {-100.0f, 60.0f, 20.0f, 40.0f, false,
                                           200.0f, -100.0f};
static ContextPage g_context_page;

static bool context_rect(void *user, NkUiId id, NkUiRect *rect) {
    const ContextPage *p = &g_context_page;
    (void)user;
    switch (id) {
        case 300u: *rect = (NkUiRect){0.0f, 0.0f, 600.0f, p->view_h}; return true;
        case 301u: *rect = (NkUiRect){0.0f, p->list_top, 600.0f, 400.0f}; return p->inner;
        case 500u: *rect = (NkUiRect){0.0f, p->card_top, 600.0f, p->card_bottom - p->card_top}; return true;
        case 501u: *rect = (NkUiRect){10.0f, p->button_top, 150.0f, p->button_h}; return true;
        case 502u: *rect = (NkUiRect){170.0f, p->button_top, 150.0f, p->button_h}; return true;
        case 503u: *rect = (NkUiRect){10.0f, 150.0f, 150.0f, 40.0f}; return true;
        default: return false;
    }
}

static bool context_scroll(void *user, NkUiId id, float *scroll_y, float *content_h) {
    (void)user;
    if (id != 300u && id != 301u) return false;
    *scroll_y = id == 300u ? 400.0f : 0.0f;
    *content_h = id == 300u ? 1000.0f : 400.0f;
    return true;
}

static void context_frame(NkUiFocusGraph *g, bool named) {
    const ContextPage *p = &g_context_page;
    NkUiFocusScroller page = {300u, {0.0f, 0.0f, 600.0f, p->view_h}, 0.0f, 400.0f, 600.0f, 1000.0f, 0u};
    NkUiFocusScroller list = {301u, {0.0f, p->list_top, 600.0f, 400.0f}, 0.0f, 0.0f, 600.0f, 400.0f, 300u};
    NkUiId in = p->inner ? 301u : 300u;
    nk_ui_focus_begin_frame(g);
    (void)nk_ui_focus_register_scroller(g, &page);
    if (p->inner) (void)nk_ui_focus_register_scroller(g, &list);
    reg(g, 501u, 10.0f, p->button_top, 150.0f, p->button_h, NK_UI_FOCUS_DEFAULT, NK_UI_SCOPE_ROOT, in);
    reg(g, 502u, 170.0f, p->button_top, 150.0f, p->button_h, 0u, NK_UI_SCOPE_ROOT, in);
    reg(g, 503u, 10.0f, 150.0f, 150.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 300u);
    if (named) {
        (void)nk_ui_focus_reveal_with(g, 501u, 500u);
        (void)nk_ui_focus_reveal_with(g, 502u, 500u);
    }
    nk_ui_focus_place(g, context_rect, context_scroll, NULL);
    nk_ui_focus_end_frame(g);
}

/* Lays out `page`, moves focus from the control under the card to its first button and returns
   where that scrolls the page: -1 for no scroll. */
static float context_move(NkUiFocusGraph *g, ContextPage page, bool named) {
    NkUiFocusScrollRequest r;
    float to = -1.0f;
    g_context_page = page;
    context_frame(g, named);
    if (!nk_ui_focus_set(g, 503u) || nk_ui_focus_move(g, NK_UI_DIR_UP) != 501u) return -2.0f;
    while (nk_ui_focus_take_scroll(g, &r)) {
        if (r.scroller == 300u) to = r.scroll_y;
    }
    return to;
}

static int test_focus_shows_its_context(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    ContextPage page = k_context_page;
    CHECK(g != NULL, "create graph");
    CHECK(context_move(g, page, true) == 300.0f, "the page scrolls up to the card's top");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 502u &&
              nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 300.0f,
          "the second button shows the card too");
    CHECK(context_move(g, page, false) == -1.0f,
          "a frame that names no context, after one that did, needs no scroll");
    /* A card taller than the page: the button stays whole with as much of the card above it
       as fits, its foot at the page's edge, room for the ring included. */
    page.card_top = -400.0f;
    CHECK(context_move(g, page, true) == 260.0f,
          "a tall card shows its last 200 px, the button among them");
    nk_ui_focus_set_reveal_margin(g, 5.0f);
    CHECK(context_move(g, page, true) == 265.0f, "a tall card leaves room for the ring");
    nk_ui_focus_set_reveal_margin(g, 0.0f);
    page.card_top = -80.0f;
    page.card_bottom = 240.0f;
    CHECK(context_move(g, page, true) == 320.0f, "the card's part below the button gives way first");
    page.card_top = -400.0f;
    page.card_bottom = 270.0f;
    page.button_h = 250.0f;
    CHECK(context_move(g, page, true) == 420.0f, "a button taller than the page shows its top");
    /* In a list taller than the page around it, the page still shows the button whole. */
    page = k_context_page;
    page.inner = true;
    page.button_top = 180.0f;
    page.card_bottom = 220.0f;
    g_context_page = page;
    context_frame(g, true);
    CHECK(nk_ui_focus_set(g, 501u) && nk_ui_focus_take_scroll(g, &r) && r.scroller == 300u &&
              r.scroll_y == 420.0f,
          "a nested list's button is whole in the page around the list");
    CHECK(!nk_ui_focus_reveal_with(g, 999u, 500u) && !nk_ui_focus_reveal_with(g, 501u, 501u),
          "a context needs a registered entry other than itself");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A press must not scroll the card into view: the button would leave the held pointer and the
   release would land elsewhere. A control whole in view counts as shown, whatever its card. */
static int test_press_leaves_the_context(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    int frame;
    CHECK(g != NULL, "create graph");
    g_context_page = k_context_page;
    context_frame(g, true);
    CHECK(nk_ui_focus_press(g, 502u) && nk_ui_focus_current(g) == 502u, "a press focuses the button");
    for (frame = 0; frame < 4; ++frame) {
        CHECK(!nk_ui_focus_take_scroll(g, &r), "a press on a button in view scrolls nothing");
        context_frame(g, true);
    }
    /* The page grows by 220 px above the button, which the last frame showed whole: the page
       scrolls by as much, so the button is where the pointer is (#4833). */
    g_context_page.card_top += 220.0f;
    g_context_page.card_bottom += 220.0f;
    g_context_page.button_top += 220.0f;
    context_frame(g, true);
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 300u && r.scroll_y == 620.0f,
          "a pressed button that was in view stays where it was on screen");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* #4833: Back at the foot of a page, whole in view with its ring past the edge. A press, and
   the release that follows, scroll nothing; a key that brings focus there shows the ring. A
   button the edge cuts is brought into view by a press as before. */
static int test_press_at_the_foot_moves_nothing(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    int frame;
    CHECK(g != NULL, "create graph");
    nk_ui_focus_set_reveal_margin(g, 6.0f);
    g_context_page = k_context_page;
    g_context_page.button_top = 160.0f; /* to 200, the page's edge */
    context_frame(g, false);
    for (int press = 0; press < 2; ++press) {
        CHECK(nk_ui_focus_press(g, 502u) && nk_ui_focus_current(g) == 502u, "press Back");
        for (frame = 0; frame < 3; ++frame) {
            CHECK(!nk_ui_focus_take_scroll(g, &r), "a press on a control whole in view moves nothing");
            context_frame(g, false);
        }
    }
    CHECK(nk_ui_focus_set(g, 502u) && !nk_ui_focus_take_scroll(g, &r),
          "nor does the page setting the focus where the press put it");
    CHECK(nk_ui_focus_cycle(g, true) == 501u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y == 406.0f,
          "a key's move shows the control with its ring");
    g_context_page.button_top = 170.0f;
    context_frame(g, false);
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    CHECK(nk_ui_focus_press(g, 502u) && nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 416.0f,
          "a press on a control the edge cuts still brings it into view");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A window or text size change: the view gets shorter in the same layout that moves the pressed
   button in its content. Held where it was, the button would be past the edge, so it is
   brought into view; where it still fits there, it is only held. The same with the button in
   an inner list that moves with it. */
static int test_press_stays_in_a_shrinking_view(void) {
    for (int inner = 0; inner < 2; ++inner) {
        static const struct { float view_h, to; } views[] = {{100.0f, 500.0f}, {190.0f, 410.0f}};
        for (size_t v = 0u; v < sizeof(views) / sizeof(views[0]); ++v) {
            NkUiFocusGraph *g = nk_ui_focus_graph_create();
            NkUiFocusScrollRequest r;
            float to = -1.0f;
            CHECK(g != NULL, "create graph");
            g_context_page = k_context_page;
            g_context_page.inner = inner != 0;
            g_context_page.button_top = 150.0f;
            context_frame(g, false);
            CHECK(nk_ui_focus_press(g, 502u), "press the button");
            for (int frame = 0; frame < 4; ++frame) {
                CHECK(!nk_ui_focus_take_scroll(g, &r), "a press on a button in view scrolls nothing");
                context_frame(g, false);
            }
            g_context_page.view_h = views[v].view_h;
            g_context_page.button_top += 10.0f;
            g_context_page.list_top += 10.0f;
            context_frame(g, false);
            while (nk_ui_focus_take_scroll(g, &r)) {
                if (r.scroller == 300u) to = r.scroll_y;
            }
            CHECK(to == views[v].to, "the pressed button is held, and whole in the shorter view");
            nk_ui_focus_graph_destroy(g);
        }
    }
    return 1;
}

/* #4817: a page that opens stays at its top wherever its first focus is, until the player
   moves; one they return to shows the control they left it by. */
static int test_a_page_opens_at_its_top(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    list_frame(g, 0.0f);
    nk_ui_focus_open_page(g);
    CHECK(nk_ui_focus_set(g, 4u), "the page gives its first focus to row 4, below the edge");
    for (int frame = 0; frame < 5; ++frame) {
        CHECK(!nk_ui_focus_take_scroll(g, &r), "the page stays at its top");
        list_frame(g, 0.0f);
    }
    CHECK(nk_ui_focus_current(g) == 4u, "row 4 has the focus");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 3u && nk_ui_focus_take_scroll(g, &r) &&
              r.scroll_y > 0.0f, "the player's move scrolls to where it lands");
    list_frame(g, 0.0f);
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    nk_ui_focus_open_page(g);
    CHECK(nk_ui_focus_set(g, 4u) && !nk_ui_focus_take_scroll(g, &r), "another page opens");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 3u && nk_ui_focus_take_scroll(g, &r),
          "a move in the page's first frames scrolls too");
    nk_ui_focus_open_page(g);
    nk_ui_focus_page_returns(g);
    CHECK(nk_ui_focus_set(g, 4u) && nk_ui_focus_take_scroll(g, &r) && r.scroll_y > 0.0f,
          "a page the player returns to shows the control they left it by");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* Rows (1 to 4, 40 px each, 10 px apart) in a card's scrolling body (100), 100 px tall, over
   the card's own button (9) right under it: row 3 is cut at the body's edge and lies further
   down the window than the button. */
static void footed_frame(NkUiFocusGraph *g, float scroll_y) {
    NkUiFocusScroller body = {100u, {0.0f, 0.0f, 400.0f, 100.0f}, 0.0f, scroll_y, 400.0f, 200.0f, 0u};
    nk_ui_focus_begin_frame(g);
    (void)nk_ui_focus_register_scroller(g, &body);
    for (NkUiId id = 1u; id <= 4u; ++id) {
        reg(g, id, 0.0f, 50.0f * (float)(id - 1u) - scroll_y, 200.0f, 40.0f,
            id == 1u ? NK_UI_FOCUS_DEFAULT : 0u, NK_UI_SCOPE_ROOT, 100u);
    }
    reg(g, 9u, 0.0f, 96.0f, 200.0f, 40.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
}

static int test_down_takes_the_rows_before_the_foot(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    float scroll = 0.0f;
    CHECK(g != NULL, "create graph");
    footed_frame(g, scroll);
    for (NkUiId want = 2u; want <= 4u; ++want) {
        CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == want, "Down takes each row in turn");
        while (nk_ui_focus_take_scroll(g, &r)) scroll = r.scroll_y;
        footed_frame(g, scroll);
    }
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 9u, "then the button under the card's body");
    footed_frame(g, scroll);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 4u, "and Up comes back to the last row");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_scroll_into_view(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    list_frame(g, 0.0f);
    CHECK(nk_ui_focus_current(g) == 1u, "list starts on the first row");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2u, "down to row 2");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "a row that fits needs no scroll");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 3u, "down to row 3 (below the viewport)");
    CHECK(nk_ui_focus_take_scroll(g, &r), "row 3 asks for a scroll");
    CHECK(r.scroller == 100u && r.scroll_y == 100.0f && r.scroll_x == 0.0f,
          "minimal scroll brings row 3's bottom to the viewport bottom");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "a request is taken once");

    list_frame(g, 100.0f);
    CHECK(nk_ui_focus_current(g) == 3u, "focus survives a scrolled frame");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 4u, "down to row 4");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 200.0f, "scrolls one more row");

    CHECK(nk_ui_focus_scroll_into_view(g, 10u, &r), "row 10 is out of view");
    CHECK(r.scroll_y == 800.0f, "row 10 scroll lands on the content end (content 1000 less viewport 200)");

    list_frame(g, 800.0f);
    CHECK(nk_ui_focus_set(g, 10u), "focus row 10");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 9u, "up to row 9");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "row 9 is visible");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 8u, "up to row 8");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 700.0f, "scrolls up by the hidden part");

    list_frame(g, 0.0f);
    CHECK(nk_ui_focus_accepts_pointer(g, 2u), "a pointer may reach row 2");
    CHECK(!nk_ui_focus_accepts_pointer(g, 99u), "nor an id the frame did not register");
    CHECK(nk_ui_focus_current(g) != 2u, "asking does not move focus");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* With a reveal margin (nk_ui's focus ring reaches outside its control), a scroll into view
   shows that much around the entry too, and no more than the content holds. */
static int test_scroll_into_view_shows_the_ring(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    nk_ui_focus_set_reveal_margin(g, 8.0f);
    list_frame(g, 0.0f);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 2u, "down to row 2");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 8.0f,
          "row 2 ends at the viewport's bottom: the list scrolls on by the ring's reach");
    list_frame(g, 8.0f);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_UP) == 1u, "up to row 1");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 0.0f,
          "row 1's ring above the content's top: the list stops at its top");
    CHECK(nk_ui_focus_scroll_into_view(g, 10u, &r) && r.scroll_y == 800.0f,
          "row 10: the list stops at the content's end");
    nk_ui_focus_set_reveal_margin(g, -1.0f);
    list_frame(g, 0.0f);
    CHECK(nk_ui_focus_set(g, 2u), "focus row 2");
    CHECK(!nk_ui_focus_scroll_into_view(g, 2u, &r), "a negative margin is no margin");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_dialog_trap_and_scope_memory(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    int i;
    int steps;
    NkUiNavDir dirs[4] = {NK_UI_DIR_UP, NK_UI_DIR_DOWN, NK_UI_DIR_LEFT, NK_UI_DIR_RIGHT};
    CHECK(g != NULL, "create graph");
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_RIGHT) == 2u, "root: right");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 4u, "root: down to the last tile");
    CHECK(nk_ui_focus_active_scope(g) == NK_UI_SCOPE_ROOT, "root is the active scope");

    /* A dialog opens over the same screen area. */
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    reg(g, 10u, 20.0f, 20.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_DIALOG, 0u);
    reg(g, 11u, 130.0f, 20.0f, 100.0f, 40.0f, NK_UI_FOCUS_DEFAULT, NK_UI_SCOPE_DIALOG, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_active_scope(g) == NK_UI_SCOPE_DIALOG, "the dialog is the top scope");
    CHECK(nk_ui_focus_current(g) == 11u, "focus enters the dialog on its DEFAULT entry");
    CHECK(nk_ui_focus_remembered(g, NK_UI_SCOPE_ROOT) == 4u, "root remembers where it was");
    CHECK(!nk_ui_focus_set(g, 1u), "a trapped scope refuses focus on a root entry");
    for (steps = 0; steps < 12; ++steps) {
        for (i = 0; i < 4; ++i) {
            (void)nk_ui_focus_move(g, dirs[i]);
            CHECK(nk_ui_focus_current(g) == 10u || nk_ui_focus_current(g) == 11u,
                  "directional moves never leave the dialog");
        }
        (void)nk_ui_focus_cycle(g, (steps & 1) != 0);
        CHECK(nk_ui_focus_current(g) == 10u || nk_ui_focus_current(g) == 11u,
              "Tab never leaves the dialog");
    }
    CHECK(!nk_ui_focus_accepts_pointer(g, 1u), "root entries do not take the pointer under a dialog");
    CHECK(nk_ui_focus_accepts_pointer(g, 10u), "dialog entries do");

    /* Back closes the dialog: focus returns to where it came from. */
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 4u, "closing the dialog restores the root focus");
    CHECK(nk_ui_focus_remembered(g, NK_UI_SCOPE_DIALOG) == 0u, "a closed scope forgets its focus");

    /* Reopened, it starts fresh on its DEFAULT entry. */
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    reg(g, 10u, 20.0f, 20.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_DIALOG, 0u);
    reg(g, 11u, 130.0f, 20.0f, 100.0f, 40.0f, NK_UI_FOCUS_DEFAULT, NK_UI_SCOPE_DIALOG, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 11u, "a reopened dialog starts on its DEFAULT entry");

    /* A stack: root, then overlay, then drawer. Each returns to its own memory. */
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 4u, "back on root");
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    reg(g, 20u, 300.0f, 0.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    reg(g, 21u, 300.0f, 50.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 20u, "overlay opens on its first entry");
    CHECK(nk_ui_focus_move(g, NK_UI_DIR_DOWN) == 21u, "overlay: down");
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    reg(g, 20u, 300.0f, 0.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    reg(g, 21u, 300.0f, 50.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    reg(g, 30u, 400.0f, 0.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_DRAWER, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 30u, "drawer opens above the overlay");
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    reg(g, 20u, 300.0f, 0.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    reg(g, 21u, 300.0f, 50.0f, 80.0f, 40.0f, 0u, NK_UI_SCOPE_OVERLAY, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 21u, "closing the drawer returns to the overlay's entry");
    nk_ui_focus_begin_frame(g);
    grid(g, 2, 4, 0u, NK_UI_SCOPE_ROOT);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 4u, "closing the overlay returns to the root's entry");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

static int test_tab_cycle_and_repair(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusEntry bad;
    CHECK(g != NULL, "create graph");
    /* Declaration order differs from screen order on purpose. */
    nk_ui_focus_begin_frame(g);
    reg(g, 5u, 300.0f, 300.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 1u, 0.0f, 0.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 7u, 100.0f, 0.0f, 50.0f, 50.0f, NK_UI_FOCUS_DISABLED, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 9u, 0.0f, 100.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 3u, 100.0f, 100.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 5u, "focus starts on the first declared entry");
    CHECK(nk_ui_focus_cycle(g, false) == 1u, "Tab: 5 -> 1");
    CHECK(nk_ui_focus_cycle(g, false) == 9u, "Tab skips the disabled 7");
    CHECK(nk_ui_focus_cycle(g, false) == 3u, "Tab: 9 -> 3");
    CHECK(nk_ui_focus_cycle(g, false) == 5u, "Tab wraps");
    CHECK(nk_ui_focus_cycle(g, true) == 3u, "Shift+Tab wraps backwards");
    CHECK(nk_ui_focus_cycle(g, true) == 9u, "Shift+Tab: 3 -> 9");
    CHECK(!nk_ui_focus_set(g, 7u), "a disabled entry cannot be focused");
    CHECK(!nk_ui_focus_accepts_pointer(g, 7u), "nor take the pointer");

    /* The focused entry disappears: focus falls back to a live one. */
    nk_ui_focus_begin_frame(g);
    reg(g, 5u, 300.0f, 300.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 1u, 0.0f, 0.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 5u, "a vanished focus falls back to the first entry");

    /* The focused entry becomes disabled. */
    nk_ui_focus_begin_frame(g);
    reg(g, 5u, 300.0f, 300.0f, 50.0f, 50.0f, NK_UI_FOCUS_DISABLED, NK_UI_SCOPE_ROOT, 0u);
    reg(g, 1u, 0.0f, 0.0f, 50.0f, 50.0f, 0u, NK_UI_SCOPE_ROOT, 0u);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 1u, "a disabled focus moves to an enabled entry");
    CHECK(nk_ui_focus_cycle(g, false) == 0u, "Tab with one enabled entry changes nothing");

    /* Empty frame: nothing to focus. */
    nk_ui_focus_begin_frame(g);
    nk_ui_focus_end_frame(g);
    CHECK(nk_ui_focus_current(g) == 0u && nk_ui_focus_active_scope(g) == -1,
          "an empty frame clears focus");

    /* Registration validation. */
    nk_ui_focus_begin_frame(g);
    memset(&bad, 0, sizeof(bad));
    CHECK(!nk_ui_focus_register(g, &bad), "id 0 is rejected");
    bad.id = 1u; bad.rect.w = -1.0f;
    CHECK(!nk_ui_focus_register(g, &bad), "negative size is rejected");
    bad.rect.w = NAN;
    CHECK(!nk_ui_focus_register(g, &bad), "NaN size is rejected");
    bad.rect.w = 10.0f; bad.scope = NK_UI_FOCUS_MAX_SCOPES;
    CHECK(!nk_ui_focus_register(g, &bad), "scope out of range is rejected");
    bad.scope = 0u;
    CHECK(nk_ui_focus_register(g, &bad), "a valid entry registers");
    CHECK(!nk_ui_focus_register(g, &bad), "a duplicate id is rejected");
    CHECK(!nk_ui_focus_register(NULL, &bad) && !nk_ui_focus_register(g, NULL), "NULL arguments are rejected");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* list_frame's ten rows scrolled by scroll_y, with row `gone` left out (0: none), row `off`
   disabled, row `dflt` the DEFAULT entry and row 1 destructive (NO_DEFAULT), and, when
   `dialog`, a dialog's two buttons over it. */
static void repair_frame(NkUiFocusGraph *g, float scroll_y, NkUiId gone, NkUiId off,
                         NkUiId dflt, bool dialog) {
    NkUiFocusScroller s;
    int i;
    nk_ui_focus_begin_frame(g);
    s.id = 100u;
    s.viewport = (NkUiRect){0.0f, 0.0f, 300.0f, 200.0f};
    s.scroll_x = 0.0f;
    s.scroll_y = scroll_y;
    s.content_w = 300.0f;
    s.content_h = 1000.0f;
    s.parent = 0u;
    if (!nk_ui_focus_register_scroller(g, &s)) {
        exit(2);
    }
    for (i = 1; i <= 10; ++i) {
        uint32_t flags = (i == 1 ? NK_UI_FOCUS_NO_DEFAULT : 0u) |
                         ((NkUiId)i == off ? NK_UI_FOCUS_DISABLED : 0u) |
                         ((NkUiId)i == dflt ? NK_UI_FOCUS_DEFAULT : 0u);
        if ((NkUiId)i == gone) continue;
        reg(g, (NkUiId)i, 0.0f, (float)((i - 1) * 100) - scroll_y, 300.0f, 100.0f, flags,
            NK_UI_SCOPE_ROOT, 100u);
    }
    if (dialog) {
        reg(g, 50u, 20.0f, 20.0f, 100.0f, 40.0f, NK_UI_FOCUS_DEFAULT, NK_UI_SCOPE_DIALOG, 0u);
        reg(g, 51u, 130.0f, 20.0f, 100.0f, 40.0f, 0u, NK_UI_SCOPE_DIALOG, 0u);
    }
    nk_ui_focus_end_frame(g);
}

/* #4505 review: a card replaced or removed under the focused control, or the control turned
   off, with no input. Focus falls back to the nearest control
   (test_stand_in_changes_nothing) and that control is brought into view, as a move would bring
   it: the Ace offer replaced the Fonts card and focus sat on SAVES under the prompt bar. A
   scope a closed dialog hands back, or one entered afresh, keeps its scroll. */
static int test_repair_brings_the_stand_in_into_view(void) {
    NkUiFocusGraph *g = nk_ui_focus_graph_create();
    NkUiFocusScrollRequest r;
    CHECK(g != NULL, "create graph");
    repair_frame(g, 0.0f, 0u, 0u, 8u, false);
    CHECK(nk_ui_focus_set(g, 2u), "focus row 2, in view");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    repair_frame(g, 0.0f, 0u, 0u, 8u, false);
    CHECK(nk_ui_focus_current(g) == 2u && !nk_ui_focus_take_scroll(g, &r), "nothing moves");
    /* Row 2's card goes: focus falls back to its neighbour, row 3 (200..300), out of view; not
       to row 1, which is destructive, nor to the DEFAULT row 8 further off (#5914). */
    repair_frame(g, 0.0f, 2u, 0u, 8u, false);
    CHECK(nk_ui_focus_current(g) == 3u, "a vanished focus falls back to the nearest entry");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroller == 100u && r.scroll_y == 100.0f,
          "the stand-in is brought into view");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "by one scroll");
    repair_frame(g, 100.0f, 2u, 0u, 8u, false);
    CHECK(nk_ui_focus_current(g) == 3u && !nk_ui_focus_take_scroll(g, &r), "and stays put");
    /* Row 3 turns off while the list is scrolled away from it: row 2 and row 4 are as near, and
       row 2 comes first, above the list's top. */
    repair_frame(g, 600.0f, 0u, 3u, 0u, false);
    CHECK(nk_ui_focus_current(g) == 2u, "a disabled focus falls back to its neighbour");
    CHECK(nk_ui_focus_take_scroll(g, &r) && r.scroll_y == 100.0f,
          "the stand-in for a disabled control is brought into view");
    /* The user scrolls away from row 2, opens a dialog and closes it: the root scope gets
       its remembered row back and the list stays where the user left it. */
    repair_frame(g, 700.0f, 0u, 0u, 0u, false);
    CHECK(!nk_ui_focus_take_scroll(g, &r), "a scroll alone asks for nothing");
    repair_frame(g, 700.0f, 0u, 0u, 0u, true);
    CHECK(nk_ui_focus_current(g) == 50u, "the dialog takes focus");
    while (nk_ui_focus_take_scroll(g, &r)) {
    }
    repair_frame(g, 700.0f, 0u, 0u, 0u, false);
    CHECK(nk_ui_focus_current(g) == 2u, "the closed dialog hands back row 2");
    CHECK(!nk_ui_focus_take_scroll(g, &r), "and the list keeps the user's scroll");
    /* A scope entered afresh (nk_ui_focus(ui, 0)) keeps its scroll too. */
    nk_ui_focus_clear(g);
    repair_frame(g, 700.0f, 0u, 0u, 3u, false);
    CHECK(nk_ui_focus_current(g) == 3u && !nk_ui_focus_take_scroll(g, &r),
          "a scope entered afresh asks for no scroll");
    nk_ui_focus_graph_destroy(g);
    return 1;
}

/* A page of rows 100 px apart, 1 up, in scroller 100 (`list` false: in none), row i with
   flags[i - 1], or missing where that is STAND_IN_GONE. */
#define STAND_IN_GONE (1u << 31)
static void stand_in_frame(NkUiFocusGraph *g, const uint32_t *flags, size_t count, bool list) {
    size_t i;
    nk_ui_focus_begin_frame(g);
    if (list) {
        NkUiFocusScroller s;
        memset(&s, 0, sizeof(s));
        s.id = 100u;
        s.viewport = (NkUiRect){0.0f, 0.0f, 300.0f, 1000.0f};
        s.content_w = 300.0f;
        s.content_h = 1000.0f;
        if (!nk_ui_focus_register_scroller(g, &s)) exit(2);
    }
    for (i = 0; i < count; ++i) {
        if (flags[i] == STAND_IN_GONE) continue;
        reg(g, (NkUiId)(i + 1u), 0.0f, (float)i * 100.0f, 300.0f, 50.0f, flags[i],
            NK_UI_SCOPE_ROOT, list ? 100u : 0u);
    }
    nk_ui_focus_end_frame(g);
}

/* #5914: when the focused control goes or turns off, one more press must not change a setting
   the player did not choose. Its stand-in is the nearest control of the page that changes
   nothing. A page that is another one starts on its own DEFAULT. */
static int test_stand_in_changes_nothing(void) {
    enum { SET = NK_UI_FOCUS_CHANGES, DFLT = NK_UI_FOCUS_DEFAULT, OFF = NK_UI_FOCUS_DISABLED,
           LATER = NK_UI_FOCUS_NOT_FIRST, RISK = NK_UI_FOCUS_NO_DEFAULT };
    static const struct {
        uint32_t flags[6];
        NkUiId expect;
        const char *what;
    } cases[] = {
        {{DFLT | SET, 0u, 0u, STAND_IN_GONE, SET, 0u}, 3u, "the row over it"},
        {{DFLT | SET, 0u, SET, STAND_IN_GONE, SET, 0u}, 2u, "past the switches beside it"},
        {{DFLT, 0u, RISK, STAND_IN_GONE, LATER, 0u}, 2u, "past what is never a first focus"},
        {{DFLT | SET, SET, 0u, OFF, SET, SET}, 3u, "the same when it turns off"},
        {{DFLT | SET, SET, SET, OFF, LATER, SET}, 5u, "one that is no first focus before a switch"},
        {{DFLT | SET, SET, SET, OFF, SET, SET}, 1u, "the page's DEFAULT when all are switches"},
        {{DFLT, STAND_IN_GONE, STAND_IN_GONE, STAND_IN_GONE, SET, LATER}, 1u,
         "the only one left that changes nothing"}
    };
    static const uint32_t before[6] = {DFLT, 0u, 0u, 0u, 0u, 0u};
    static const uint32_t other[8] = {STAND_IN_GONE, STAND_IN_GONE, STAND_IN_GONE, STAND_IN_GONE,
                                      STAND_IN_GONE, STAND_IN_GONE, 0u, DFLT | SET};
    static const uint32_t card[5] = {STAND_IN_GONE, DFLT, STAND_IN_GONE, STAND_IN_GONE, 0u};
    size_t i;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        NkUiFocusGraph *g = nk_ui_focus_graph_create();
        CHECK(g != NULL, "create graph");
        stand_in_frame(g, before, 6u, true);
        CHECK(nk_ui_focus_set(g, 4u), "focus row 4");
        stand_in_frame(g, before, 6u, true);
        stand_in_frame(g, cases[i].flags, 6u, true);
        CHECK(nk_ui_focus_current(g) == cases[i].expect, cases[i].what);
        nk_ui_focus_graph_destroy(g);
    }
    {
        /* Another page in the same container: none of the old page's controls is on it. */
        NkUiFocusGraph *g = nk_ui_focus_graph_create();
        CHECK(g != NULL, "create graph");
        stand_in_frame(g, before, 6u, true);
        CHECK(nk_ui_focus_set(g, 4u), "focus row 4");
        stand_in_frame(g, before, 6u, true);
        stand_in_frame(g, other, 8u, true);
        CHECK(nk_ui_focus_current(g) == 8u, "another page starts on its DEFAULT");
        nk_ui_focus_graph_destroy(g);
        /* A card in the same container with a button or two of that page: another page too. */
        g = nk_ui_focus_graph_create();
        CHECK(g != NULL, "create graph");
        stand_in_frame(g, before, 6u, true);
        CHECK(nk_ui_focus_set(g, 4u), "focus row 4");
        stand_in_frame(g, before, 6u, true);
        stand_in_frame(g, card, 5u, true);
        CHECK(nk_ui_focus_current(g) == 2u, "and so does a card");
        nk_ui_focus_graph_destroy(g);
    }
    {
        /* Outside any scroll container a control that turns off has a neighbour too. */
        NkUiFocusGraph *g = nk_ui_focus_graph_create();
        CHECK(g != NULL, "create graph");
        stand_in_frame(g, before, 6u, false);
        CHECK(nk_ui_focus_set(g, 4u), "focus row 4");
        stand_in_frame(g, before, 6u, false);
        stand_in_frame(g, cases[3].flags, 6u, false);
        CHECK(nk_ui_focus_current(g) == 3u, "the nearest with no container");
        CHECK(nk_ui_focus_mark_changes(g, 3u) && !nk_ui_focus_mark_changes(g, 99u) &&
                  !nk_ui_focus_mark_changes(NULL, 3u),
              "only a registered control is marked");
        nk_ui_focus_graph_destroy(g);
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Input model                                                          */
/* ------------------------------------------------------------------ */

static int test_repeat_timing(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    NkUiEvent poll[16];
    NkUiRepeatConfig cfg = nk_ui_repeat_config_default();
    double wake = 0.0;
    size_t n;
    int rate;
    static const struct { NkUiRepeatRate rate; double interval; } rates[] = {
        {NK_UI_REPEAT_SLOW, 0.110}, {NK_UI_REPEAT_NORMAL, 0.070}, {NK_UI_REPEAT_FAST, 0.045}
    };
    CHECK(cfg.initial_delay_ms == 400u && cfg.slow_ms == 110u && cfg.normal_ms == 70u &&
          cfg.fast_ms == 45u, "default repeat timings");
    CHECK(nk_ui_repeat_interval_ms(&cfg, NK_UI_REPEAT_SLOW) == 110u &&
          nk_ui_repeat_interval_ms(&cfg, NK_UI_REPEAT_NORMAL) == 70u &&
          nk_ui_repeat_interval_ms(&cfg, NK_UI_REPEAT_FAST) == 45u &&
          nk_ui_repeat_interval_ms(NULL, NK_UI_REPEAT_NORMAL) == 70u, "interval per rate");

    for (rate = 0; rate < 3; ++rate) {
        double t0 = 10.0;
        double interval = rates[rate].interval;
        int k;
        nk_ui_input_init(&in);
        nk_ui_input_set_repeat_rate(&in, rates[rate].rate);
        CHECK(!nk_ui_input_next_wake(&in, &wake), "nothing held, nothing to wake for");
        n = nk_ui_input_button(&in, NK_UI_BTN_RIGHT, true, 7, NK_UI_PAD_NEUTRAL, t0, ev, 4);
        CHECK(n == 2 && ev[0].type == NK_UI_EV_DEVICE && ev[1].type == NK_UI_EV_NAV &&
              ev[1].dir == NK_UI_DIR_RIGHT && ev[1].down && !ev[1].repeat,
              "the first press is immediate (after the device change)");
        CHECK(nk_ui_input_next_wake(&in, &wake) && fabs(wake - (t0 + 0.4)) < 1e-9,
              "the first repeat waits 400 ms");
        CHECK(nk_ui_input_poll(&in, t0 + 0.399, poll, 16) == 0u, "no repeat before the delay");
        n = nk_ui_input_poll(&in, t0 + 0.400, poll, 16);
        CHECK(n == 1 && poll[0].type == NK_UI_EV_NAV && poll[0].repeat && poll[0].down &&
              poll[0].dir == NK_UI_DIR_RIGHT && poll[0].device == 7, "first repeat at 400 ms");
        CHECK(nk_ui_input_poll(&in, t0 + 0.400 + interval - 0.001, poll, 16) == 0u,
              "nothing between repeats");
        for (k = 2; k <= 5; ++k) {
            n = nk_ui_input_poll(&in, t0 + 0.400 + interval * (double)(k - 1) + 1e-9, poll, 16);
            CHECK(n == 1, "one repeat per interval");
        }
        /* A frame that arrives two intervals late delivers both repeats. */
        n = nk_ui_input_poll(&in, t0 + 0.400 + interval * 6.0 + 1e-6, poll, 16);
        CHECK(n == 2, "a late frame catches up the repeats it owes");
        n = nk_ui_input_button(&in, NK_UI_BTN_RIGHT, false, 7, NK_UI_PAD_NEUTRAL, t0 + 2.0, ev, 4);
        CHECK(n == 0u, "a direction release reports nothing");
        CHECK(!nk_ui_input_next_wake(&in, &wake), "release stops the repeat");
        CHECK(nk_ui_input_poll(&in, t0 + 9.0, poll, 16) == 0u, "no repeat after release");
    }

    /* A long stall is coalesced rather than replayed. */
    nk_ui_input_init(&in);
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 0, NK_UI_PAD_KEYBOARD, 0.0, ev, 4);
    n = nk_ui_input_poll(&in, 60.0, poll, 16);
    CHECK(n > 0u && n <= 8u, "a stall delivers a bounded burst");
    CHECK(nk_ui_input_next_wake(&in, &wake) && wake > 60.0, "and the schedule jumps ahead");
    CHECK(nk_ui_input_poll(&in, 60.0, poll, 16) == 0u, "nothing is owed right after");

    /* Two directions: the latest repeats; letting it go resumes the other after a new delay. */
    nk_ui_input_init(&in);
    (void)nk_ui_input_button(&in, NK_UI_BTN_RIGHT, true, 0, NK_UI_PAD_KEYBOARD, 0.0, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 0, NK_UI_PAD_KEYBOARD, 0.1, ev, 4);
    n = nk_ui_input_poll(&in, 0.5, poll, 16);
    CHECK(n == 1 && poll[0].dir == NK_UI_DIR_DOWN, "the newest held direction repeats");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, 0, NK_UI_PAD_KEYBOARD, 0.6, ev, 4);
    CHECK(nk_ui_input_poll(&in, 0.7, poll, 16) == 0u, "the older direction restarts its delay");
    n = nk_ui_input_poll(&in, 1.0, poll, 16);
    CHECK(n == 1 && poll[0].dir == NK_UI_DIR_RIGHT, "and then repeats");
    nk_ui_input_reset(&in);
    CHECK(!nk_ui_input_next_wake(&in, &wake), "reset drops every repeat");
    return 1;
}

/* A direction is one hold however many devices press it: the first press steps,
   the others add nothing, and it lets go only after its last holder. */
static int test_direction_holders(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    NkUiEvent poll[16];
    double wake = 0.0;
    size_t n;
    size_t k;

    /* The D-pad and the stick of one pad pushing the same way. */
    nk_ui_input_init(&in);
    n = nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 7, NK_UI_PAD_NEUTRAL, 0.0, ev, 4);
    CHECK(n == 2 && ev[1].type == NK_UI_EV_NAV && ev[1].dir == NK_UI_DIR_DOWN,
          "holders: the D-pad press steps down");
    n = nk_ui_input_stick(&in, 0.0f, 0.9f, 7, NK_UI_PAD_NEUTRAL, 0.3, ev, 4);
    for (k = 0; k < n; ++k) {
        CHECK(ev[k].type != NK_UI_EV_NAV, "holders: the stick joining a held D-pad does not step again");
    }
    CHECK(nk_ui_input_next_wake(&in, &wake) && fabs(wake - 0.4) < 1e-9,
          "holders: the stick joining does not restart the repeat delay");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, 7, NK_UI_PAD_NEUTRAL, 0.35, ev, 4);
    n = nk_ui_input_poll(&in, 0.4, poll, 16);
    CHECK(n == 1 && poll[0].dir == NK_UI_DIR_DOWN && poll[0].repeat,
          "holders: the stick still holds the repeat after the D-pad lets go");
    (void)nk_ui_input_stick(&in, 0.0f, 0.0f, 7, NK_UI_PAD_NEUTRAL, 0.45, ev, 4);
    CHECK(!nk_ui_input_next_wake(&in, &wake), "holders: the last holder letting go stops it");

    /* The keyboard and a pad holding the same direction. */
    nk_ui_input_init(&in);
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 0.0, ev, 4);
    n = nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 7, NK_UI_PAD_LETTERS_A_SOUTH, 0.1, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_DEVICE && ev[0].device == 7,
          "holders: a second device's press names the device but does not step");
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "holders: the prompts follow the pad that joined");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, 9, NK_UI_PAD_NEUTRAL, 0.15, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 0.2, ev, 4);
    CHECK(nk_ui_input_next_wake(&in, &wake) && fabs(wake - 0.4) < 1e-9,
          "holders: the keyboard letting go leaves the pad's hold and its repeat");
    n = nk_ui_input_poll(&in, 0.4, poll, 16);
    CHECK(n == 1 && poll[0].dir == NK_UI_DIR_DOWN, "holders: the pad keeps repeating");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 7, NK_UI_PAD_LETTERS_A_SOUTH, 0.45, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, 7, NK_UI_PAD_LETTERS_A_SOUTH, 0.5, ev, 4);
    CHECK(!nk_ui_input_next_wake(&in, &wake),
          "holders: a repeated press does not count twice, so one release ends it");
    return 1;
}

static int test_stick_hysteresis(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    size_t n;
    nk_ui_input_init(&in);
    CHECK(nk_ui_input_stick(&in, 0.49f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.0, ev, 4) == 0u,
          "below 0.5 nothing engages");
    CHECK(!in.have_device, "drift below the threshold is not device activity");
    n = nk_ui_input_stick(&in, 0.50f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.0, ev, 4);
    CHECK(n == 2 && ev[0].type == NK_UI_EV_DEVICE && ev[1].type == NK_UI_EV_NAV &&
          ev[1].dir == NK_UI_DIR_RIGHT, "0.5 engages right");
    CHECK(nk_ui_input_stick(&in, 0.40f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.1, ev, 4) == 0u,
          "between 0.35 and 0.5 the direction holds");
    CHECK(nk_ui_input_stick(&in, 1.0f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.1, ev, 4) == 0u,
          "a deeper push does not re-fire");
    CHECK(nk_ui_input_stick(&in, 0.34f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.2, ev, 4) == 0u,
          "below 0.35 it releases (no event)");
    CHECK(in.stick_dir == NK_UI_DIR_NONE, "stick state is neutral");
    CHECK(nk_ui_input_stick(&in, 0.40f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.3, ev, 4) == 0u,
          "0.40 does not re-engage after a release");
    n = nk_ui_input_stick(&in, 0.0f, 0.9f, 3, NK_UI_PAD_NEUTRAL, 0.4, ev, 4);
    CHECK(n == 1 && ev[0].dir == NK_UI_DIR_DOWN, "y positive is down (same device, no new device event)");
    n = nk_ui_input_stick(&in, 0.0f, -0.2f, 3, NK_UI_PAD_NEUTRAL, 0.5, ev, 4);
    CHECK(n == 0u, "released");
    n = nk_ui_input_stick(&in, -0.8f, 0.7f, 3, NK_UI_PAD_NEUTRAL, 0.6, ev, 4);
    CHECK(n == 1 && ev[0].dir == NK_UI_DIR_LEFT, "the stronger axis wins a diagonal");
    n = nk_ui_input_stick(&in, 0.0f, 0.9f, 3, NK_UI_PAD_NEUTRAL, 0.7, ev, 4);
    CHECK(n == 1 && ev[0].dir == NK_UI_DIR_DOWN, "swinging to another axis switches at once");
    CHECK(nk_ui_input_stick(&in, NAN, 0.0f, 3, NK_UI_PAD_NEUTRAL, 0.8, ev, 4) == 0u,
          "non-finite input is ignored");
    return 1;
}

/* #5915: while a page reads the sticks itself they press nothing and are still followed; the
   d-pad works as always, and a stick held through it moves again only once pushed anew. */
static int test_held_sticks_press_nothing(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    double wake;
    nk_ui_input_init(&in);
    (void)nk_ui_input_stick(&in, 0.0f, 1.0f, 3, NK_UI_PAD_NEUTRAL, 0.0, ev, 4);
    CHECK(nk_ui_input_next_wake(&in, &wake), "hold: a stick held down repeats");
    nk_ui_input_hold_sticks(&in, true, 0.1);
    CHECK(!nk_ui_input_next_wake(&in, &wake) && nk_ui_input_poll(&in, 9.0, ev, 4) == 0u,
          "hold: its repeat ends when the hold begins");
    CHECK(nk_ui_input_stick(&in, 1.0f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 9.1, ev, 4) == 0u &&
              nk_ui_input_scroll(&in, 1.0f, 3, NK_UI_PAD_NEUTRAL, ev, 4) == 0u,
          "hold: a turned stick presses and scrolls nothing");
    CHECK(nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, 3, NK_UI_PAD_NEUTRAL, 9.2, ev, 4) == 1u &&
              ev[0].type == NK_UI_EV_NAV, "hold: the d-pad still moves");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, 3, NK_UI_PAD_NEUTRAL, 9.3, ev, 4);
    nk_ui_input_hold_sticks(&in, false, 9.4);
    CHECK(nk_ui_input_stick(&in, 0.9f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 9.5, ev, 4) == 0u &&
              !nk_ui_input_next_wake(&in, &wake), "hold: a stick still held afterwards rests");
    (void)nk_ui_input_stick(&in, 0.0f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 9.6, ev, 4);
    CHECK(nk_ui_input_stick(&in, 0.9f, 0.0f, 3, NK_UI_PAD_NEUTRAL, 9.7, ev, 4) == 1u &&
              ev[0].dir == NK_UI_DIR_RIGHT, "hold: let go and pushed again, it moves");
    return 1;
}

/* One glyph set from the active device: keyboard and mouse until a pad connects
   or is used, the pad's set while it is the active device, and back to the
   keyboard when it disconnects. Pointer motion alone never switches. */
static int test_prompt_style_follows_device(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    nk_ui_input_init(&in);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS && !nk_ui_input_pad_connected(&in),
          "no pad: keyboard and mouse glyphs");
    CHECK(nk_ui_input_pad_prompt_style(&in) == NK_UI_PROMPT_NEUTRAL &&
              nk_ui_input_pad_prompt_style(NULL) == NK_UI_PROMPT_NEUTRAL,
          "no pad: controller bindings are shown by position");
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_SOUTH, true, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH && nk_ui_input_pad_connected(&in),
          "a pad that connects switches the glyphs at once");
    (void)nk_ui_input_pointer(&in, 10.0f, 10.0f, false, ev, 4);
    (void)nk_ui_input_pointer(&in, 20.0f, 30.0f, false, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "pointer motion alone keeps the controller glyphs");
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 1.0, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, false, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 1.1, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS,
          "a key press makes the keyboard the active device");
    CHECK(nk_ui_input_pad_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "with the keyboard active, controller bindings keep the connected pad's set (#1299)");
    (void)nk_ui_input_button(&in, NK_UI_BTN_BACK, true, 7, NK_UI_PAD_LETTERS_A_SOUTH, 2.0, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "a pad button switches back to the pad's glyphs");
    (void)nk_ui_input_pointer(&in, 20.0f, 30.0f, true, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS, "a click is mouse activity");
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_NEUTRAL, true, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_NEUTRAL, "a second pad takes over when it connects");
    CHECK(nk_ui_input_pad_prompt_style(&in) == NK_UI_PROMPT_NEUTRAL,
          "the newest pad names the controller bindings");
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_NEUTRAL, false, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "when the active pad leaves, the pad still connected is used");
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_SOUTH, false, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS && !nk_ui_input_pad_connected(&in),
          "with every pad gone the keyboard and mouse glyphs return");
    CHECK(nk_ui_input_pad_prompt_style(&in) == NK_UI_PROMPT_NEUTRAL,
          "with every pad gone controller bindings are shown by position again");
    /* #5091: the pad every page names a controller's buttons for. Two pads with the keyboard
       used last: the one connected last. The pad used last gone: the newest still there. */
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_SOUTH, true, ev, 4);
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_SHAPES, true, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 3.0, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, false, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 3.1, ev, 4);
    CHECK(nk_ui_input_pad_family(&in) == NK_UI_PAD_SHAPES &&
              nk_ui_input_pad_prompt_style(&in) == NK_UI_PROMPT_SHAPES,
          "two pads, the keyboard last: the pad connected last is the one named");
    (void)nk_ui_input_button(&in, NK_UI_BTN_UP, true, 7, NK_UI_PAD_LETTERS_A_SOUTH, 3.2, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_UP, false, 7, NK_UI_PAD_LETTERS_A_SOUTH, 3.3, ev, 4);
    CHECK(nk_ui_input_pad_family(&in) == NK_UI_PAD_LETTERS_A_SOUTH,
          "two pads, the older one used last: it is the one named");
    (void)nk_ui_input_button(&in, NK_UI_BTN_UP, true, 9, NK_UI_PAD_SHAPES, 4.0, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_UP, false, 9, NK_UI_PAD_SHAPES, 4.1, ev, 4);
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_SHAPES, false, ev, 4);
    CHECK(nk_ui_input_pad_family(&in) == NK_UI_PAD_LETTERS_A_SOUTH,
          "the pad used last gone, the newest pad still there is the one named");
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_SOUTH, false, ev, 4);
    CHECK(nk_ui_input_pad_family(&in) == NK_UI_PAD_NEUTRAL &&
              nk_ui_input_pad_family(NULL) == NK_UI_PAD_NEUTRAL,
          "with no pad, no pad family is named");
    /* #5109: a handheld's own buttons lead before any input, and again with every pad gone, but
       a key or a connected pad decides as on any device.
       Failing before: the keyboard's glyphs led on every device (pad_first did not exist). */
    nk_ui_input_init(&in);
    in.pad_first = true;
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "a handheld with no input yet names its controller's buttons");
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 5.0, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS,
          "a key pressed on a handheld switches to the keyboard's glyphs");
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_SHAPES, true, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_SHAPES,
          "a pad connected to a handheld names its own buttons");
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_EAST, true, ev, 4);
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_EAST, false, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_SHAPES,
          "the pad used last gone, a pad still connected leads before a handheld's own buttons");
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_SHAPES, false, ev, 4);
    CHECK(nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "with that pad gone a handheld's own buttons lead again");
    return 1;
}

/* Touch is the last-used input among touch, keys, the mouse and pads: a tap makes it active,
   and the next key, click, wheel notch or pad press ends it. The system's Back leaves the
   active input as it is. */
static int test_touch_input(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    size_t n;
    nk_ui_input_init(&in);
    CHECK(!nk_ui_input_touch_active(&in) && !nk_ui_input_touch_active(NULL),
          "no input yet: not touch");
    n = nk_ui_input_touch(&in, 40.0f, 50.0f, true, ev, 4);
    CHECK(n >= 1u && ev[n - 1u].type == NK_UI_EV_POINTER && ev[n - 1u].down &&
              ev[n - 1u].x == 40.0f && ev[n - 1u].y == 50.0f,
          "a tap is the pointer event a click makes");
    (void)nk_ui_input_touch(&in, 40.0f, 50.0f, false, ev, 4);
    CHECK(nk_ui_input_touch_active(&in) && nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS,
          "a tap makes touch the active input");
    (void)nk_ui_input_pointer(&in, 60.0f, 70.0f, false, ev, 4);
    CHECK(nk_ui_input_touch_active(&in), "pointer motion alone keeps touch");
    n = nk_ui_input_system_back(&in, true, 1.0, ev, 4);
    CHECK(n == 1u && ev[0].type == NK_UI_EV_BACK && ev[0].down && nk_ui_input_touch_active(&in),
          "the system's Back goes back and keeps touch");
    CHECK(nk_ui_input_system_back(&in, true, 1.05, ev, 4) == 0u,
          "a second press of a held system Back is ignored");
    CHECK(nk_ui_input_system_back(&in, false, 1.1, ev, 4) == 0u, "its release is silent");
    n = nk_ui_input_button(&in, NK_UI_BTN_DOWN, true, NK_UI_DEVICE_KEYBOARD_MOUSE,
                           NK_UI_PAD_KEYBOARD, 2.0, ev, 4);
    CHECK(n == 2u && ev[0].type == NK_UI_EV_DEVICE && ev[0].pad_family == NK_UI_PAD_KEYBOARD &&
              ev[1].type == NK_UI_EV_NAV && !nk_ui_input_touch_active(&in),
          "a key ends touch, and its device is announced again");
    (void)nk_ui_input_button(&in, NK_UI_BTN_DOWN, false, NK_UI_DEVICE_KEYBOARD_MOUSE,
                             NK_UI_PAD_KEYBOARD, 2.1, ev, 4);
    /* #4629: a press the host answers itself (Esc leaving Settings, Start in the library)
       ends touch too, and makes no action. */
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    n = nk_ui_input_host_press(&in, NK_UI_DEVICE_KEYBOARD_MOUSE, NK_UI_PAD_KEYBOARD, ev, 4);
    CHECK(n == 1u && ev[0].type == NK_UI_EV_DEVICE && ev[0].pad_family == NK_UI_PAD_KEYBOARD &&
              !nk_ui_input_touch_active(&in) && !in.down[NK_UI_BTN_BACK],
          "a key the host answers itself ends touch, with no action");
    CHECK(nk_ui_input_host_press(&in, NK_UI_DEVICE_KEYBOARD_MOUSE, NK_UI_PAD_KEYBOARD, ev, 4) ==
              0u,
          "a second one from the same keyboard announces nothing");
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    n = nk_ui_input_host_press(&in, 5, NK_UI_PAD_LETTERS_A_SOUTH, ev, 4);
    CHECK(n == 1u && ev[0].device == 5 && !nk_ui_input_touch_active(&in) &&
              nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "a pad button the host answers itself ends touch and shows the pad's glyphs");
    CHECK(nk_ui_input_host_press(NULL, 5, NK_UI_PAD_LETTERS_A_SOUTH, ev, 4) == 0u,
          "no input model, nothing written");
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    (void)nk_ui_input_pointer(&in, 10.0f, 10.0f, true, ev, 4);
    CHECK(!nk_ui_input_touch_active(&in), "a mouse click ends touch");
    (void)nk_ui_input_pointer(&in, 10.0f, 10.0f, false, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    (void)nk_ui_input_wheel(&in, 10.0f, 10.0f, NK_UI_DIR_DOWN, ev, 4);
    CHECK(!nk_ui_input_touch_active(&in), "a wheel notch ends touch");
    (void)nk_ui_input_device_change(&in, 7, NK_UI_PAD_LETTERS_A_SOUTH, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    CHECK(nk_ui_input_touch_active(&in) && nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_KEYCAPS,
          "a tap takes over from a built-in pad that was connected first");
    n = nk_ui_input_system_back(&in, true, 3.0, ev, 4);
    (void)nk_ui_input_system_back(&in, false, 3.1, ev, 4);
    CHECK(n == 1u && ev[0].type == NK_UI_EV_BACK && nk_ui_input_touch_active(&in),
          "the system's Back keeps touch with a pad connected");
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, 7, NK_UI_PAD_LETTERS_A_SOUTH, 4.0, ev, 4);
    (void)nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, false, 7, NK_UI_PAD_LETTERS_A_SOUTH, 4.1, ev, 4);
    CHECK(!nk_ui_input_touch_active(&in) &&
              nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "a pad press ends touch and shows the pad's glyphs");
    n = nk_ui_input_system_back(&in, true, 5.0, ev, 4);
    (void)nk_ui_input_system_back(&in, false, 5.1, ev, 4);
    CHECK(n == 1u && ev[0].device == 7 &&
              nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_LETTERS_A_SOUTH,
          "the system's Back after a pad press keeps the pad's glyphs");
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, true, ev, 4);
    (void)nk_ui_input_touch(&in, 10.0f, 10.0f, false, ev, 4);
    (void)nk_ui_input_device_change(&in, 9, NK_UI_PAD_SHAPES, true, ev, 4);
    CHECK(!nk_ui_input_touch_active(&in) && nk_ui_input_prompt_style(&in) == NK_UI_PROMPT_SHAPES,
          "a pad that connects ends touch, as it switches the glyphs");
    return 1;
}

static int test_event_construction(void) {
    NkUiInput in;
    NkUiEvent ev[NK_UI_INPUT_MAX_EVENTS];
    size_t n;
    nk_ui_input_init(&in);
    CHECK(nk_ui_input_last_family(&in) == NK_UI_PAD_NEUTRAL, "default family");
    n = nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, 0, NK_UI_PAD_KEYBOARD, 1.0, ev, 4);
    CHECK(n == 2 && ev[0].type == NK_UI_EV_DEVICE && ev[0].pad_family == NK_UI_PAD_KEYBOARD &&
          ev[1].type == NK_UI_EV_ACTIVATE && ev[1].down && !ev[1].repeat,
          "a first press announces the device, then activates");
    CHECK(nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, true, 0, NK_UI_PAD_KEYBOARD, 1.1, ev, 4) == 0u,
          "an OS repeat of a held button is ignored");
    n = nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, false, 0, NK_UI_PAD_KEYBOARD, 1.2, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_ACTIVATE && !ev[0].down, "Confirm release is reported");
    CHECK(nk_ui_input_button(&in, NK_UI_BTN_CONFIRM, false, 0, NK_UI_PAD_KEYBOARD, 1.3, ev, 4) == 0u,
          "a release without a press is ignored");
    n = nk_ui_input_button(&in, NK_UI_BTN_BACK, true, 0, NK_UI_PAD_KEYBOARD, 2.0, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_BACK && ev[0].down, "Back press, same device");
    CHECK(nk_ui_input_button(&in, NK_UI_BTN_BACK, false, 0, NK_UI_PAD_KEYBOARD, 2.1, ev, 4) == 0u,
          "Back release is silent");
    n = nk_ui_input_button(&in, NK_UI_BTN_OPTIONS, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.0, ev, 4);
    CHECK(n == 2 && ev[0].type == NK_UI_EV_DEVICE && ev[0].device == 4 &&
          ev[0].pad_family == NK_UI_PAD_LETTERS_A_EAST && ev[1].type == NK_UI_EV_OPTIONS,
          "a different pad announces itself");
    CHECK(nk_ui_input_last_family(&in) == NK_UI_PAD_LETTERS_A_EAST && nk_ui_input_last_device(&in) == 4,
          "the last device drives Match input");
    n = nk_ui_input_button(&in, NK_UI_BTN_DETAILS, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.1, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_DETAILS, "Details");
    n = nk_ui_input_button(&in, NK_UI_BTN_TAB_PREV, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.2, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_TAB && ev[0].dir == NK_UI_DIR_LEFT, "Tab previous is TAB/left");
    n = nk_ui_input_button(&in, NK_UI_BTN_TAB_NEXT, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.3, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_TAB && ev[0].dir == NK_UI_DIR_RIGHT, "Tab next is TAB/right");
    n = nk_ui_input_button(&in, NK_UI_BTN_MENU, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.4, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_MENU, "Menu");
    n = nk_ui_input_button(&in, NK_UI_BTN_CYCLE_PREV, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.5, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_CYCLE && ev[0].dir == NK_UI_DIR_LEFT, "Shift+Tab is CYCLE/left");
    n = nk_ui_input_button(&in, NK_UI_BTN_CYCLE_NEXT, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.6, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_CYCLE && ev[0].dir == NK_UI_DIR_RIGHT, "Tab is CYCLE/right");
    n = nk_ui_input_button(&in, NK_UI_BTN_PAGE_PREV, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.7, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_PAGE && ev[0].dir == NK_UI_DIR_LEFT, "Page previous is PAGE/left");
    n = nk_ui_input_button(&in, NK_UI_BTN_PAGE_NEXT, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.8, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_PAGE && ev[0].dir == NK_UI_DIR_RIGHT, "Page next is PAGE/right");
    n = nk_ui_input_button(&in, NK_UI_BTN_FIRST, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.9, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_EDGE && ev[0].dir == NK_UI_DIR_UP, "First is EDGE/up");
    n = nk_ui_input_button(&in, NK_UI_BTN_LAST, true, 4, NK_UI_PAD_LETTERS_A_EAST, 3.95, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_EDGE && ev[0].dir == NK_UI_DIR_DOWN, "Last is EDGE/down");
    CHECK(nk_ui_input_button(&in, (NkUiInputButton)99, true, 0, NK_UI_PAD_NEUTRAL, 0.0, ev, 4) == 0u,
          "an unknown button is ignored");
    CHECK(nk_ui_input_button(&in, NK_UI_BTN_BACK, true, 4, NK_UI_PAD_NEUTRAL, 4.0, ev, 0) == 0u,
          "a zero-capacity output writes nothing");

    /* Pointer: a click takes over Match input; hover is a position change only,
       so a nudged mouse never overrides a controller's glyphs. */
    nk_ui_input_init(&in);
    n = nk_ui_input_pointer(&in, 10.0f, 20.0f, false, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_POINTER && ev[0].x == 10.0f && ev[0].y == 20.0f &&
          !ev[0].down, "pointer motion is a position change only");
    CHECK(nk_ui_input_pointer(&in, 10.0f, 20.0f, false, ev, 4) == 0u, "an unchanged pointer is silent");
    n = nk_ui_input_pointer(&in, 10.0f, 20.0f, true, ev, 4);
    CHECK(n == 2 && ev[0].type == NK_UI_EV_DEVICE && ev[0].pad_family == NK_UI_PAD_KEYBOARD &&
          ev[1].down, "a click announces the keyboard/mouse device and is reported");
    n = nk_ui_input_wheel(&in, 10.0f, 20.0f, NK_UI_DIR_DOWN, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_WHEEL && ev[0].dir == NK_UI_DIR_DOWN &&
          ev[0].x == 10.0f && ev[0].y == 20.0f, "wheel notch at the pointer");
    CHECK(nk_ui_input_wheel(&in, 0.0f, 0.0f, NK_UI_DIR_NONE, ev, 4) == 0u, "a wheel needs a direction");
    n = nk_ui_input_text(&in, 0x3042u, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_TEXT && ev[0].codepoint == 0x3042u, "text input");
    n = nk_ui_input_device_change(&in, 9, NK_UI_PAD_LETTERS_A_SOUTH, true, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_DEVICE && ev[0].down && ev[0].device == 9, "pad connected");
    n = nk_ui_input_device_change(&in, 9, NK_UI_PAD_LETTERS_A_SOUTH, false, ev, 4);
    CHECK(n == 1 && ev[0].type == NK_UI_EV_DEVICE && !ev[0].down, "pad disconnected");
    return 1;
}

static int test_utf8(void) {
    const char text[] = "a\xC3\xA9\xE3\x81\x82\xF0\x9F\x98\x80\xFF" "z";
    const char *p = text;
    const char *end = text + sizeof(text) - 1;
    CHECK(nk_ui_utf8_next(&p, end) == 'a', "ascii");
    CHECK(nk_ui_utf8_next(&p, end) == 0xE9u, "two bytes");
    CHECK(nk_ui_utf8_next(&p, end) == 0x3042u, "three bytes");
    CHECK(nk_ui_utf8_next(&p, end) == 0x1F600u, "four bytes");
    CHECK(nk_ui_utf8_next(&p, end) == 0xFFFDu, "an invalid lead byte is replaced");
    CHECK(nk_ui_utf8_next(&p, end) == 'z', "decoding resumes after it");
    CHECK(nk_ui_utf8_next(&p, end) == 0u, "end of input");
    {
        const char truncated[] = "\xE3\x81";
        const char *q = truncated;
        CHECK(nk_ui_utf8_next(&q, truncated + 2) == 0xFFFDu && q == truncated + 1,
              "a truncated sequence is replaced and consumes one byte");
        CHECK(nk_ui_utf8_next(&q, truncated + 2) == 0xFFFDu, "so does the stray continuation");
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Prompts                                                              */
/* ------------------------------------------------------------------ */

static int test_label_table(void) {
    int label;
    CHECK(nk_ui_pad_family_for_south_label(NK_UI_LABEL_A) == NK_UI_PAD_LETTERS_A_SOUTH,
          "A on south: letters, A south");
    CHECK(nk_ui_pad_family_for_south_label(NK_UI_LABEL_B) == NK_UI_PAD_LETTERS_A_EAST,
          "B on south: letters, A east");
    CHECK(nk_ui_pad_family_for_south_label(NK_UI_LABEL_CROSS) == NK_UI_PAD_SHAPES,
          "a cross on south: shapes");
    for (label = 0; label <= NK_UI_LABEL_COUNT; ++label) {
        if (label == NK_UI_LABEL_A || label == NK_UI_LABEL_B || label == NK_UI_LABEL_CROSS) {
            continue;
        }
        CHECK(nk_ui_pad_family_for_south_label((NkUiButtonLabel)label) == NK_UI_PAD_NEUTRAL,
              "every other label, and unknown values, get the neutral set");
    }
    CHECK(nk_ui_pad_family_for_south_label((NkUiButtonLabel)-5) == NK_UI_PAD_NEUTRAL,
          "a negative value is unknown");
    CHECK(nk_ui_prompt_style_for_family(NK_UI_PAD_NEUTRAL) == NK_UI_PROMPT_NEUTRAL &&
          nk_ui_prompt_style_for_family(NK_UI_PAD_LETTERS_A_SOUTH) == NK_UI_PROMPT_LETTERS_A_SOUTH &&
          nk_ui_prompt_style_for_family(NK_UI_PAD_LETTERS_A_EAST) == NK_UI_PROMPT_LETTERS_A_EAST &&
          nk_ui_prompt_style_for_family(NK_UI_PAD_KEYBOARD) == NK_UI_PROMPT_KEYCAPS &&
          nk_ui_prompt_style_for_family(NK_UI_PAD_SHAPES) == NK_UI_PROMPT_SHAPES &&
          nk_ui_prompt_style_for_family((NkUiPadFamily)99) == NK_UI_PROMPT_NEUTRAL,
          "family to style");
    /* Confirm is positional south in every set. */
    CHECK(strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_CONFIRM), "A") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_BACK), "B") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_OPTIONS), "X") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_DETAILS), "Y") == 0,
          "letters, A south");
    CHECK(strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_CONFIRM), "B") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_BACK), "A") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_OPTIONS), "Y") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_DETAILS), "X") == 0,
          "letters, A east: the printed letters swap, the positions do not");
    CHECK(nk_ui_prompt_text(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM) == NULL &&
          nk_ui_prompt_text(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_MOVE) == NULL,
          "the neutral set is pure geometry");
    CHECK(strcmp(nk_ui_prompt_text(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM), "ENTER") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_BACK), "ESC") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_OPTIONS), "SPACE") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_TAB_PREV), "Q") == 0 &&
          strcmp(nk_ui_prompt_text(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_TAB_NEXT), "E") == 0,
          "keycaps");
    CHECK(nk_ui_prompt_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, 20.0f) >
              nk_ui_prompt_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_TAB_NEXT, 20.0f) &&
          nk_ui_prompt_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_TAB_NEXT, 20.0f) == 20.0f &&
          nk_ui_prompt_width(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM, 20.0f) == 20.0f &&
          nk_ui_prompt_width(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_TAB_NEXT, 20.0f) == 32.0f &&
          nk_ui_prompt_width(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM, 0.0f) == 0.0f,
          "glyph widths");
    return 1;
}

static const char *const g_style_names[NK_UI_PROMPT_STYLE_COUNT] = {
    "neutral", "letters-a-south", "letters-a-east", "keycaps", "shapes"
};
static const char *const g_action_names[NK_UI_PROMPT_ACT_COUNT] = {
    "confirm", "back", "options", "details", "tab-prev", "tab-next", "menu", "move"
};

static NkUiPromptSpec spec_for(NkUiPromptStyle style, NkUiPromptAction action) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    NkUiPromptSpec s;
    s.style = style;
    s.action = action;
    s.fg_rgba = theme->paper;
    s.dim_rgba = theme->muted;
    s.face_rgba = theme->surface_high;
    s.font = 0;
    s.image = NULL;
    s.label = NULL;
    return s;
}

static int dump_prompt(NkUiPromptStyle style, NkUiPromptAction action, float height,
                       float density, char *out, size_t cap) {
    NkUiDrawBuffer buffer;
    NkUiPromptSpec spec = spec_for(style, action);
    NkUiRect rect;
    int ok;
    memset(&buffer, 0, sizeof(buffer));
    rect.x = 10.0f;
    rect.y = 4.0f;
    rect.h = height;
    rect.w = nk_ui_prompt_width(style, action, height);
    ok = nk_ui_prompt_draw(&buffer, &spec, rect, density, 0xC4u);
    if (ok) {
        (void)nk_ui_dump_draw_list(&buffer.list, out, cap);
    }
    nk_ui_draw_buffer_destroy(&buffer);
    return ok;
}

/* Each glyph must stay inside its box at every supported density. */
static int test_prompt_bounds(void) {
    static const float densities[4] = {1.0f, 1.25f, 1.5f, 2.0f};
    int style;
    int action;
    int d;
    for (style = 0; style < (int)NK_UI_PROMPT_STYLE_COUNT; ++style) {
        for (action = 0; action < NK_UI_PROMPT_ACT_COUNT; ++action) {
            for (d = 0; d < 4; ++d) {
                NkUiDrawBuffer buffer;
                NkUiPromptSpec spec = spec_for((NkUiPromptStyle)style, (NkUiPromptAction)action);
                NkUiRect rect;
                NkUiPixelRect box;
                uint32_t i;
                int texts = 0;
                memset(&buffer, 0, sizeof(buffer));
                rect.x = 10.0f; rect.y = 4.0f; rect.h = 24.0f;
                rect.w = nk_ui_prompt_width(spec.style, spec.action, rect.h);
                CHECK(nk_ui_prompt_draw(&buffer, &spec, rect, densities[d], 5u), "glyph draws");
                CHECK(buffer.list.ncmd > 0u, "a glyph emits geometry");
                box = nk_ui_round_rect(rect, densities[d]);
                for (i = 0; i < buffer.list.ncmd; ++i) {
                    const NkUiDrawCmd *c = &buffer.list.cmd[i];
                    CHECK(c->bounds[0] >= box.x0 && c->bounds[1] >= box.y0 &&
                          c->bounds[2] <= box.x1 && c->bounds[3] <= box.y1,
                          "glyph geometry stays inside its box");
                    CHECK(c->kind == NK_UI_DRAW_RECTANGLE || c->kind == NK_UI_DRAW_TEXT,
                          "a glyph is rectangles and text only");
                    if (c->kind == NK_UI_DRAW_TEXT) {
                        ++texts;
                    }
                }
                CHECK((nk_ui_prompt_text(spec.style, spec.action) != NULL) == (texts == 1),
                      "text appears exactly when the table says the glyph has a label");
                nk_ui_draw_buffer_destroy(&buffer);
            }
        }
    }
    {
        NkUiDrawBuffer buffer;
        NkUiPromptSpec spec = spec_for(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM);
        NkUiRect rect = {0.0f, 0.0f, 20.0f, 20.0f};
        memset(&buffer, 0, sizeof(buffer));
        CHECK(!nk_ui_prompt_draw(NULL, &spec, rect, 1.0f, 1u), "NULL buffer");
        CHECK(!nk_ui_prompt_draw(&buffer, NULL, rect, 1.0f, 1u), "NULL spec");
        CHECK(!nk_ui_prompt_draw(&buffer, &spec, rect, 0.0f, 1u), "zero density");
        rect.w = 0.0f;
        CHECK(nk_ui_prompt_draw(&buffer, &spec, rect, 1.0f, 1u) && buffer.list.ncmd == 0u,
              "an empty rect draws nothing and does not fail the frame");
        rect.w = 20.0f;
        spec.action = NK_UI_PROMPT_ACT_COUNT;
        CHECK(!nk_ui_prompt_draw(&buffer, &spec, rect, 1.0f, 1u), "unknown action");
        nk_ui_draw_buffer_destroy(&buffer);
    }
    return 1;
}

/* Without its pictures a PlayStation-type pad still shows its own face buttons
   (#5092): cross, circle, square and triangle, each its own drawing and none of
   them the neutral set's position dots. */
static int test_prompt_shapes_fallback(void) {
    static const NkUiPromptAction faces[4] = {
        NK_UI_PROMPT_ACT_CONFIRM, NK_UI_PROMPT_ACT_BACK, NK_UI_PROMPT_ACT_OPTIONS,
        NK_UI_PROMPT_ACT_DETAILS
    };
    static const float densities[2] = {1.0f, 2.0f};
    static char shapes[4][4096];
    static char dots[4096];
    int d;
    int i;
    int j;
    for (d = 0; d < 2; ++d) {
        for (i = 0; i < 4; ++i) {
            CHECK(dump_prompt(NK_UI_PROMPT_SHAPES, faces[i], 24.0f, densities[d], shapes[i],
                              sizeof(shapes[i])) &&
                      dump_prompt(NK_UI_PROMPT_NEUTRAL, faces[i], 24.0f, densities[d], dots,
                                  sizeof(dots)),
                  "shape and dot glyphs draw");
            CHECK(strcmp(shapes[i], dots) != 0,
                  "a PlayStation-type face button is its shape, not the position dots");
            CHECK(strstr(shapes[i], "B5C5DA") == NULL && strstr(shapes[i], "21354DFF") != NULL &&
                      strstr(shapes[i], "F5F8FFFF") != NULL,
                  "a shape is drawn in the foreground on the button face, with no muted dots");
        }
        for (i = 0; i < 4; ++i) {
            for (j = i + 1; j < 4; ++j) {
                CHECK(strcmp(shapes[i], shapes[j]) != 0,
                      "cross, circle, square and triangle are four different glyphs");
            }
        }
    }
    return 1;
}

/* A binding's glyph (#1299): its label replaces the action's own text, keycaps and
   shoulder pills grow with it, and the glyph stays inside its box. */
static int test_prompt_labels(void) {
    static const struct {
        NkUiPromptStyle style;
        NkUiPromptAction action;
        const char *label;
        float width;
    } cases[] = {
        {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, "X", 20.0f},
        {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, "SHIFT", 38.0f},
        {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_TAB_PREV, "LT", 32.0f},
        {NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_TAB_NEXT, "ZR", 32.0f},
        {NK_UI_PROMPT_SHAPES, NK_UI_PROMPT_ACT_TAB_PREV, "CREATE", 43.6f}
    };
    static const float densities[2] = {1.0f, 1.5f};
    static char dump[4096];
    char quoted[16];
    size_t i;
    int d;
    for (i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        float width = nk_ui_prompt_label_width(cases[i].style, cases[i].action, cases[i].label,
                                               20.0f);
        CHECK(fabsf(width - cases[i].width) < 0.01f, "a labelled glyph is as wide as its label");
        for (d = 0; d < 2; ++d) {
            NkUiDrawBuffer buffer;
            NkUiPromptSpec spec = spec_for(cases[i].style, cases[i].action);
            NkUiRect rect = {10.0f, 4.0f, 0.0f, 20.0f};
            NkUiPixelRect box;
            uint32_t c;
            int texts = 0;
            memset(&buffer, 0, sizeof(buffer));
            rect.w = width;
            spec.label = cases[i].label;
            CHECK(nk_ui_prompt_draw(&buffer, &spec, rect, densities[d], 7u), "labelled glyph draws");
            box = nk_ui_round_rect(rect, densities[d]);
            for (c = 0; c < buffer.list.ncmd; ++c) {
                const NkUiDrawCmd *cmd = &buffer.list.cmd[c];
                CHECK(cmd->bounds[0] >= box.x0 && cmd->bounds[1] >= box.y0 &&
                          cmd->bounds[2] <= box.x1 && cmd->bounds[3] <= box.y1,
                      "a labelled glyph stays inside its box");
                if (cmd->kind == NK_UI_DRAW_TEXT) ++texts;
            }
            (void)nk_ui_dump_draw_list(&buffer.list, dump, sizeof(dump));
            (void)snprintf(quoted, sizeof(quoted), "\"%s\"", cases[i].label);
            CHECK(texts == 1 && strstr(dump, quoted) != NULL,
                  "the label is the one text the glyph draws");
            nk_ui_draw_buffer_destroy(&buffer);
        }
    }
    CHECK(nk_ui_prompt_label_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, NULL, 20.0f) ==
              nk_ui_prompt_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, 20.0f) &&
              nk_ui_prompt_label_width(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_TAB_PREV, NULL,
                                       20.0f) == 32.0f &&
              nk_ui_prompt_label_width(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_MOVE, "UP",
                                       20.0f) == 30.0f,
          "without a label the action's width; the arrow cluster keeps its own");
    return 1;
}

/* The Kenney glyph sets: one embedded, decodable image per action for every
   style but NEUTRAL, white (so the tint is the colour), confirm positional,
   and drawn as one tinted image inside the glyph box at every density. */
static int test_prompt_images(void) {
    static const float densities[4] = {1.0f, 1.25f, 1.5f, 2.0f};
    static NkUiPromptImages images;
    const NkUiTheme *theme = nk_ui_theme_n1();
    int style;
    int action;
    int d;
    CHECK(strcmp(nk_ui_prompt_asset_name(NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_CONFIRM),
                 "input-prompts/xbox_button_a.png") == 0 &&
          strcmp(nk_ui_prompt_asset_name(NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_CONFIRM),
                 "input-prompts/switch_button_b.png") == 0 &&
          strcmp(nk_ui_prompt_asset_name(NK_UI_PROMPT_SHAPES, NK_UI_PROMPT_ACT_BACK),
                 "input-prompts/playstation_button_circle.png") == 0 &&
          strcmp(nk_ui_prompt_asset_name(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM),
                 "input-prompts/kbd_enter.png") == 0 &&
          strcmp(nk_ui_prompt_asset_name(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_MOVE),
                 "input-prompts/kbd_arrows.png") == 0,
          "confirm is the south button, so A east shows B; Enter and the arrows on a keyboard");
    CHECK(nk_ui_prompt_asset_name(NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_COUNT) == NULL &&
          nk_ui_prompt_asset_name(NK_UI_PROMPT_STYLE_COUNT, NK_UI_PROMPT_ACT_CONFIRM) == NULL,
          "out-of-range names");
    CHECK(nk_ui_prompt_images_load(&images) ==
              (size_t)(NK_UI_PROMPT_STYLE_COUNT - 1) * NK_UI_PROMPT_ACT_COUNT,
          "every glyph but the neutral set decodes");
    for (style = 0; style < (int)NK_UI_PROMPT_STYLE_COUNT; ++style) {
        for (action = 0; action < NK_UI_PROMPT_ACT_COUNT; ++action) {
            const NkUiImage *image = &images.image[style][action];
            const char *name = nk_ui_prompt_asset_name((NkUiPromptStyle)style,
                                                       (NkUiPromptAction)action);
            size_t i;
            if (style == NK_UI_PROMPT_NEUTRAL) {
                CHECK(name == NULL && image->rgba_pm == NULL, "the neutral set keeps its dots");
                continue;
            }
            CHECK(name != NULL && nk_ui_embedded_asset(name) != NULL && image->rgba_pm != NULL &&
                  image->width == 64u && image->height == 64u, "glyph decoded at 64 x 64");
            for (i = 0; i < (size_t)image->width * image->height; ++i) {
                const uint8_t *p = image->rgba_pm + i * 4u;
                CHECK(p[0] == p[3] && p[1] == p[3] && p[2] == p[3],
                      "glyphs are white, so the tint alone sets their colour");
            }
            for (d = 0; d < 4; ++d) {
                NkUiDrawBuffer buffer;
                NkUiPromptSpec spec = spec_for((NkUiPromptStyle)style, (NkUiPromptAction)action);
                NkUiRect rect = {10.0f, 4.0f, 24.0f, 24.0f};
                NkUiPixelRect box;
                const NkUiDrawCmd *c;
                memset(&buffer, 0, sizeof(buffer));
                spec.image = image;
                CHECK(nk_ui_prompt_draw(&buffer, &spec, rect, densities[d], 6u), "image glyph draws");
                CHECK(buffer.list.ncmd == 1u, "an image glyph is one command");
                c = &buffer.list.cmd[0];
                box = nk_ui_round_rect(rect, densities[d]);
                CHECK(c->kind == NK_UI_DRAW_CUSTOM && c->custom_kind == NK_UI_CUSTOM_IMAGE &&
                      c->custom == image, "the glyph is the image");
                CHECK(c->bounds[0] >= box.x0 && c->bounds[1] >= box.y0 &&
                      c->bounds[2] <= box.x1 && c->bounds[3] <= box.y1 &&
                      c->bounds[2] - c->bounds[0] == box.x1 - box.x0,
                      "the square glyph fills its square box");
                CHECK(c->rgba_pm == theme->paper, "tinted with the opaque foreground colour");
                nk_ui_draw_buffer_destroy(&buffer);
            }
        }
    }
    nk_ui_prompt_images_free(&images);
    CHECK(images.image[NK_UI_PROMPT_KEYCAPS][0].rgba_pm == NULL, "free releases every glyph");
    return 1;
}

/* Golden draw lists: "<element> <kind> x0 y0 x1 y1 premultiplied-rgba "text"". */
typedef struct {
    NkUiPromptStyle style;
    NkUiPromptAction action;
    float height;
    float density;
} GlyphCase;

static const GlyphCase g_glyph_cases[] = {
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_BACK, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_OPTIONS, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_DETAILS, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM, 24.0f, 2.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_TAB_NEXT, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_MENU, 24.0f, 1.0f},
    {NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_MOVE, 24.0f, 1.0f},
    {NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_CONFIRM, 24.0f, 1.0f},
    {NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_BACK, 24.0f, 1.5f},
    {NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_CONFIRM, 24.0f, 1.0f},
    {NK_UI_PROMPT_LETTERS_A_EAST, NK_UI_PROMPT_ACT_BACK, 24.0f, 1.5f},
    {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_MOVE, 24.0f, 1.0f},
    {NK_UI_PROMPT_LETTERS_A_SOUTH, NK_UI_PROMPT_ACT_MOVE, 24.0f, 1.0f},
    {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_CONFIRM, 24.0f, 1.0f},
    {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_BACK, 24.0f, 2.0f},
    {NK_UI_PROMPT_KEYCAPS, NK_UI_PROMPT_ACT_TAB_NEXT, 24.0f, 1.0f}
};

/*GOLDEN-BEGIN*/
/* Golden draw lists for the prompt glyphs. Regenerate with --print and review the diff.
   Colors are the N1 tokens: paper F5F8FF, muted B5C5DA, surface-high 21354D. */
static const char g_glyph_golden[] =
    "# neutral confirm h=24 density=1.00\n"
    "000000C4 RECT 10 4 34 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 5 33 27 21354DFF \"\"\n"
    "000000C4 RECT 19 6 25 12 B5C5DAFF \"\"\n"
    "000000C4 RECT 26 13 32 19 B5C5DAFF \"\"\n"
    "000000C4 RECT 19 20 25 26 F5F8FFFF \"\"\n"
    "000000C4 RECT 12 13 18 19 B5C5DAFF \"\"\n"
    "# neutral back h=24 density=1.00\n"
    "000000C4 RECT 10 4 34 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 5 33 27 21354DFF \"\"\n"
    "000000C4 RECT 19 6 25 12 B5C5DAFF \"\"\n"
    "000000C4 RECT 26 13 32 19 F5F8FFFF \"\"\n"
    "000000C4 RECT 19 20 25 26 B5C5DAFF \"\"\n"
    "000000C4 RECT 12 13 18 19 B5C5DAFF \"\"\n"
    "# neutral options h=24 density=1.00\n"
    "000000C4 RECT 10 4 34 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 5 33 27 21354DFF \"\"\n"
    "000000C4 RECT 19 6 25 12 B5C5DAFF \"\"\n"
    "000000C4 RECT 26 13 32 19 B5C5DAFF \"\"\n"
    "000000C4 RECT 19 20 25 26 B5C5DAFF \"\"\n"
    "000000C4 RECT 12 13 18 19 F5F8FFFF \"\"\n"
    "# neutral details h=24 density=1.00\n"
    "000000C4 RECT 10 4 34 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 5 33 27 21354DFF \"\"\n"
    "000000C4 RECT 19 6 25 12 F5F8FFFF \"\"\n"
    "000000C4 RECT 26 13 32 19 B5C5DAFF \"\"\n"
    "000000C4 RECT 19 20 25 26 B5C5DAFF \"\"\n"
    "000000C4 RECT 12 13 18 19 B5C5DAFF \"\"\n"
    "# neutral confirm h=24 density=2.00\n"
    "000000C4 RECT 20 8 68 56 B5C5DAFF \"\"\n"
    "000000C4 RECT 21 9 67 55 21354DFF \"\"\n"
    "000000C4 RECT 37 11 51 25 B5C5DAFF \"\"\n"
    "000000C4 RECT 51 25 65 39 B5C5DAFF \"\"\n"
    "000000C4 RECT 37 39 51 53 F5F8FFFF \"\"\n"
    "000000C4 RECT 23 25 37 39 B5C5DAFF \"\"\n"
    "# neutral tab-next h=24 density=1.00\n"
    "000000C4 RECT 10 4 48 28 21354DFF \"\"\n"
    "000000C4 TEXT 10 4 48 28 F5F8FFFF \"R\"\n"
    "# neutral menu h=24 density=1.00\n"
    "000000C4 RECT 12 6 32 26 21354DFF \"\"\n"
    "000000C4 RECT 16 11 28 13 F5F8FFFF \"\"\n"
    "000000C4 RECT 16 15 28 17 F5F8FFFF \"\"\n"
    "000000C4 RECT 16 19 28 21 F5F8FFFF \"\"\n"
    "# neutral move h=24 density=1.00\n"
    "000000C4 RECT 10 12 34 20 B5C5DAFF \"\"\n"
    "000000C4 RECT 18 4 26 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 13 33 19 21354DFF \"\"\n"
    "000000C4 RECT 19 5 25 27 21354DFF \"\"\n"
    "000000C4 RECT 18 4 26 10 F5F8FFFF \"\"\n"
    "000000C4 RECT 28 12 34 20 F5F8FFFF \"\"\n"
    "000000C4 RECT 18 22 26 28 F5F8FFFF \"\"\n"
    "000000C4 RECT 10 12 16 20 F5F8FFFF \"\"\n"
    "# letters-a-south confirm h=24 density=1.00\n"
    "000000C4 RECT 12 6 32 26 21354DFF \"\"\n"
    "000000C4 TEXT 12 6 32 26 F5F8FFFF \"A\"\n"
    "# letters-a-south back h=24 density=1.50\n"
    "000000C4 RECT 17 8 49 40 21354DFF \"\"\n"
    "000000C4 TEXT 17 8 49 40 F5F8FFFF \"B\"\n"
    "# letters-a-east confirm h=24 density=1.00\n"
    "000000C4 RECT 12 6 32 26 21354DFF \"\"\n"
    "000000C4 TEXT 12 6 32 26 F5F8FFFF \"B\"\n"
    "# letters-a-east back h=24 density=1.50\n"
    "000000C4 RECT 17 8 49 40 21354DFF \"\"\n"
    "000000C4 TEXT 17 8 49 40 F5F8FFFF \"A\"\n"
    "# keycaps move h=24 density=1.00\n"
    "000000C4 RECT 23 5 33 15 B5C5DAFF \"\"\n"
    "000000C4 RECT 23 5 33 14 21354DFF \"\"\n"
    "000000C4 RECT 25 6 31 12 F5F8FFFF \"\"\n"
    "000000C4 RECT 11 17 21 27 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 17 21 26 21354DFF \"\"\n"
    "000000C4 RECT 13 18 18 25 F5F8FFFF \"\"\n"
    "000000C4 RECT 23 17 33 27 B5C5DAFF \"\"\n"
    "000000C4 RECT 23 17 33 26 21354DFF \"\"\n"
    "000000C4 RECT 25 19 31 25 F5F8FFFF \"\"\n"
    "000000C4 RECT 35 17 45 27 B5C5DAFF \"\"\n"
    "000000C4 RECT 35 17 45 26 21354DFF \"\"\n"
    "000000C4 RECT 38 18 43 25 F5F8FFFF \"\"\n"
    "# letters-a-south move h=24 density=1.00\n"
    "000000C4 RECT 10 12 34 20 B5C5DAFF \"\"\n"
    "000000C4 RECT 18 4 26 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 11 13 33 19 21354DFF \"\"\n"
    "000000C4 RECT 19 5 25 27 21354DFF \"\"\n"
    "000000C4 RECT 18 4 26 10 F5F8FFFF \"\"\n"
    "000000C4 RECT 28 12 34 20 F5F8FFFF \"\"\n"
    "000000C4 RECT 18 22 26 28 F5F8FFFF \"\"\n"
    "000000C4 RECT 10 12 16 20 F5F8FFFF \"\"\n"
    "# keycaps confirm h=24 density=1.00\n"
    "000000C4 RECT 10 4 56 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 10 4 56 25 21354DFF \"\"\n"
    "000000C4 TEXT 10 4 56 25 F5F8FFFF \"ENTER\"\n"
    "# keycaps back h=24 density=2.00\n"
    "000000C4 RECT 20 8 84 56 B5C5DAFF \"\"\n"
    "000000C4 RECT 20 8 84 50 21354DFF \"\"\n"
    "000000C4 TEXT 20 8 84 50 F5F8FFFF \"ESC\"\n"
    "# keycaps tab-next h=24 density=1.00\n"
    "000000C4 RECT 10 4 34 28 B5C5DAFF \"\"\n"
    "000000C4 RECT 10 4 34 25 21354DFF \"\"\n"
    "000000C4 TEXT 10 4 34 25 F5F8FFFF \"E\"\n";
/*GOLDEN-END*/

static int build_glyph_goldens(char *out, size_t cap) {
    size_t used = 0u;
    size_t i;
    out[0] = '\0';
    for (i = 0; i < sizeof(g_glyph_cases) / sizeof(g_glyph_cases[0]); ++i) {
        const GlyphCase *c = &g_glyph_cases[i];
        char body[4096];
        int n;
        if (!dump_prompt(c->style, c->action, c->height, c->density, body, sizeof(body))) {
            return 0;
        }
        n = snprintf(out + used, cap - used, "# %s %s h=%.0f density=%.2f\n%s",
                     g_style_names[c->style], g_action_names[c->action],
                     (double)c->height, (double)c->density, body);
        if (n < 0 || (size_t)n >= cap - used) {
            return 0;
        }
        used += (size_t)n;
    }
    return 1;
}

static int test_glyph_goldens(void) {
    static char actual[65536];
    CHECK(build_glyph_goldens(actual, sizeof(actual)), "build glyph goldens");
    if (strcmp(actual, g_glyph_golden) != 0) {
        fprintf(stderr, "glyph golden mismatch; run with --print and review the diff\n");
        fputs(actual, stderr);
        return 0;
    }
    return 1;
}

/* #2576: with confirm on the pad's east button, each prompt names the button that does it now,
   by what the pad prints there; keys, and every other action, keep theirs. */
static int test_prompts_with_confirm_on_the_east_button(void) {
    static const struct { NkUiPromptStyle style; const char *confirm; const char *back; } cases[] = {
        {NK_UI_PROMPT_LETTERS_A_SOUTH, "input-prompts/xbox_button_b.png",
         "input-prompts/xbox_button_a.png"},
        {NK_UI_PROMPT_LETTERS_A_EAST, "input-prompts/switch_button_a.png",
         "input-prompts/switch_button_b.png"},
        {NK_UI_PROMPT_SHAPES, "input-prompts/playstation_button_circle.png",
         "input-prompts/playstation_button_cross.png"},
        {NK_UI_PROMPT_KEYCAPS, "input-prompts/kbd_enter.png", "input-prompts/kbd_escape.png"},
    };
    size_t i;
    int action;
    for (i = 0u; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const NkUiPromptStyle style = cases[i].style;
        const char *confirm = nk_ui_prompt_asset_name(
            style, nk_ui_prompt_face(style, NK_UI_PROMPT_ACT_CONFIRM, true));
        const char *back = nk_ui_prompt_asset_name(
            style, nk_ui_prompt_face(style, NK_UI_PROMPT_ACT_BACK, true));
        CHECK(strcmp(confirm, cases[i].confirm) == 0 && strcmp(back, cases[i].back) == 0,
              "the prompts follow the swap");
    }
    CHECK(nk_ui_prompt_face(NK_UI_PROMPT_NEUTRAL, NK_UI_PROMPT_ACT_CONFIRM, true) ==
              NK_UI_PROMPT_ACT_BACK, "an unknown pad's dots mark the east button");
    for (action = 0; action < NK_UI_PROMPT_ACT_COUNT; ++action) {
        CHECK(nk_ui_prompt_face(NK_UI_PROMPT_SHAPES, (NkUiPromptAction)action, false) ==
                  (NkUiPromptAction)action, "without the swap a prompt is its own button");
        CHECK(action <= NK_UI_PROMPT_ACT_BACK ||
              nk_ui_prompt_face(NK_UI_PROMPT_SHAPES, (NkUiPromptAction)action, true) ==
                  (NkUiPromptAction)action, "the swap moves Confirm and Back only");
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* SDL translation                                                      */
/* ------------------------------------------------------------------ */

#ifdef NK_UI_WITH_SDL3

static NkUiEvent g_out[NK_UI_INPUT_MAX_EVENTS];

static SDL_Event key_event(SDL_Keycode key, bool down, bool repeat, SDL_Keymod mod) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    e.key.key = key;
    e.key.down = down;
    e.key.repeat = repeat;
    e.key.mod = mod;
    return e;
}

static SDL_Event pad_button(Uint8 button, bool down) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.which = 41;
    e.gbutton.button = button;
    e.gbutton.down = down;
    return e;
}

static size_t tr(NkUiSdlInput *s, const SDL_Event *e, double t) {
    return nk_ui_sdl_input_translate(s, (const union SDL_Event *)e, t, g_out, NK_UI_INPUT_MAX_EVENTS);
}

/* #2576: the confirm button setting. East confirms and south goes back; keys, the system's Back
   and a remote's OK key stay; and the press that changed the setting counts once. */
static int test_sdl_confirm_button(void) {
    NkUiSdlInput s;
    SDL_Event e;
    size_t n;
    nk_ui_sdl_input_init(&s);
    CHECK(!s.input.confirm_east && !nk_ui_sdl_input_confirm_east(&s), "south confirms by default");

    /* South confirms, and the page it confirms on makes east the confirm button. */
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
    n = tr(&s, &e, 1.0);
    CHECK(n == 2u && g_out[1].type == NK_UI_EV_ACTIVATE && g_out[1].down, "south confirms");
    n = nk_ui_input_set_confirm_east(&s.input, true, g_out, NK_UI_INPUT_MAX_EVENTS);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_ACTIVATE && !g_out[0].down && g_out[0].device == 41,
          "the change lets go of the press that made it");
    CHECK(nk_ui_input_set_confirm_east(&s.input, true, g_out, NK_UI_INPUT_MAX_EVENTS) == 0u,
          "the same choice again changes nothing");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(tr(&s, &e, 1.1) == 0u, "its release is neither a Back nor a second Confirm");

    e = pad_button(SDL_GAMEPAD_BUTTON_EAST, true);
    n = tr(&s, &e, 1.2);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_ACTIVATE && g_out[0].down, "east confirms now");
    e = pad_button(SDL_GAMEPAD_BUTTON_EAST, false);
    n = tr(&s, &e, 1.3);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_ACTIVATE && !g_out[0].down, "and lets go");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
    n = tr(&s, &e, 1.4);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_BACK, "south goes back now");
    CHECK(nk_ui_sdl_input_face(&s, 41u, SDL_GAMEPAD_BUTTON_SOUTH) == SDL_GAMEPAD_BUTTON_EAST &&
              nk_ui_sdl_input_face(&s, 41u, SDL_GAMEPAD_BUTTON_EAST) == SDL_GAMEPAD_BUTTON_SOUTH &&
              nk_ui_sdl_input_face(&s, 41u, SDL_GAMEPAD_BUTTON_WEST) == SDL_GAMEPAD_BUTTON_WEST,
          "a host reads the two buttons the same way");

    /* Changed back with Back held: the held button confirms nothing, and works anew. */
    CHECK(nk_ui_input_set_confirm_east(&s.input, false, g_out, NK_UI_INPUT_MAX_EVENTS) == 0u,
          "a held Back has no release to tell");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, false);
    CHECK(tr(&s, &e, 1.5) == 0u, "its release confirms nothing");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
    n = tr(&s, &e, 1.6);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_ACTIVATE, "south confirms again at its next press");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, false);
    (void)tr(&s, &e, 1.7);

    /* The keyboard and the system's Back are no pad. */
    e = key_event(SDLK_RETURN, true, false, 0);
    (void)tr(&s, &e, 2.0);
    CHECK(nk_ui_input_set_confirm_east(&s.input, true, g_out, NK_UI_INPUT_MAX_EVENTS) == 1u &&
              !g_out[0].down, "an Enter that made the change is let go too");
    e = key_event(SDLK_RETURN, false, false, 0);
    CHECK(tr(&s, &e, 2.05) == 0u, "and its release is no press");
    e = key_event(SDLK_RETURN, true, false, 0);
    n = tr(&s, &e, 2.1);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_ACTIVATE && g_out[0].down, "Enter still confirms");
    e = key_event(SDLK_RETURN, false, false, 0);
    (void)tr(&s, &e, 2.15);
    e = key_event(SDLK_ESCAPE, true, false, 0);
    n = tr(&s, &e, 2.2);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_BACK, "Esc still goes back");
    e = key_event(SDLK_ESCAPE, false, false, 0);
    (void)tr(&s, &e, 2.3);
    e = key_event(SDLK_AC_BACK, true, false, 0);
    n = tr(&s, &e, 2.4);
    CHECK(n == 1u && g_out[0].type == NK_UI_EV_BACK, "so does the system's Back");
    e = key_event(SDLK_AC_BACK, false, false, 0);
    (void)tr(&s, &e, 2.5);

    /* A remote, which SDL reports as a pad with no stick and no hat, and a pad beside it. */
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("SKIP the remote's OK key: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return 1;
    }
    {
        SDL_VirtualJoystickDesc desc;
        SDL_JoystickID remote;
        SDL_JoystickID full;
        SDL_Gamepad *remote_pad;
        SDL_Gamepad *full_pad;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
        desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1u;
        desc.name = "Focus test remote";
        remote = SDL_AttachVirtualJoystick(&desc);
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
        desc.name = "Focus test pad";
        full = SDL_AttachVirtualJoystick(&desc);
        remote_pad = remote != 0u ? SDL_OpenGamepad(remote) : NULL;
        full_pad = full != 0u ? SDL_OpenGamepad(full) : NULL;
        CHECK(remote_pad != NULL && full_pad != NULL, "two virtual pads");
        e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
        e.gbutton.which = remote;
        n = tr(&s, &e, 3.0);
        CHECK(n == 2u && g_out[1].type == NK_UI_EV_ACTIVATE, "a remote's OK key still confirms");
        CHECK(!nk_ui_sdl_input_confirm_east(&s), "and the prompts show its own keys");
        e.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
        e.gbutton.down = false;
        (void)tr(&s, &e, 3.1);
        e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
        e.gbutton.which = full;
        n = tr(&s, &e, 3.2);
        CHECK(n == 2u && g_out[1].type == NK_UI_EV_BACK, "an open controller follows the choice");
        CHECK(nk_ui_sdl_input_confirm_east(&s), "and so do its prompts");
        SDL_CloseGamepad(remote_pad);
        SDL_CloseGamepad(full_pad);
        SDL_DetachVirtualJoystick(remote);
        SDL_DetachVirtualJoystick(full);
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    return 1;
}

static int test_sdl_translation(void) {
    NkUiSdlInput s;
    SDL_Event e;
    size_t n;
    int label;
    CHECK(nk_ui_sdl_input_available(), "built with SDL3");
    nk_ui_sdl_input_init(&s);

    /* The label table, through the real SDL enum. */
    CHECK(nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_A) == NK_UI_LABEL_A &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_B) == NK_UI_LABEL_B &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_X) == NK_UI_LABEL_X &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_Y) == NK_UI_LABEL_Y &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_CROSS) == NK_UI_LABEL_CROSS &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_CIRCLE) == NK_UI_LABEL_CIRCLE &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_SQUARE) == NK_UI_LABEL_SQUARE &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE) == NK_UI_LABEL_TRIANGLE &&
          nk_ui_sdl_button_label(SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN) == NK_UI_LABEL_UNKNOWN &&
          nk_ui_sdl_button_label(12345) == NK_UI_LABEL_UNKNOWN, "SDL label conversion");
    for (label = SDL_GAMEPAD_BUTTON_LABEL_UNKNOWN; label <= SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE; ++label) {
        NkUiPadFamily family = nk_ui_pad_family_for_south_label(nk_ui_sdl_button_label(label));
        if (label == SDL_GAMEPAD_BUTTON_LABEL_A) {
            CHECK(family == NK_UI_PAD_LETTERS_A_SOUTH, "SDL label A -> letters, A south");
        } else if (label == SDL_GAMEPAD_BUTTON_LABEL_B) {
            CHECK(family == NK_UI_PAD_LETTERS_A_EAST, "SDL label B -> letters, A east");
        } else if (label == SDL_GAMEPAD_BUTTON_LABEL_CROSS) {
            CHECK(family == NK_UI_PAD_SHAPES, "SDL label cross -> shapes");
        } else {
            CHECK(family == NK_UI_PAD_NEUTRAL, "every other SDL label -> neutral");
        }
    }

    /* Keyboard. */
    e = key_event(SDLK_RETURN, true, false, 0);
    n = tr(&s, &e, 1.0);
    CHECK(n == 2 && g_out[0].type == NK_UI_EV_DEVICE && g_out[0].pad_family == NK_UI_PAD_KEYBOARD &&
          g_out[1].type == NK_UI_EV_ACTIVATE && g_out[1].down, "Enter activates");
    e = key_event(SDLK_RETURN, true, true, 0);
    CHECK(tr(&s, &e, 1.1) == 0u, "an OS key repeat is dropped");
    e = key_event(SDLK_RETURN, false, false, 0);
    n = tr(&s, &e, 1.2);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_ACTIVATE && !g_out[0].down, "Enter release");
    e = key_event(SDLK_RETURN, true, false, SDL_KMOD_LALT);
    CHECK(tr(&s, &e, 1.3) == 0u, "Alt+Enter stays with the host (fullscreen)");
    e = key_event(SDLK_F11, true, false, 0);
    CHECK(tr(&s, &e, 1.4) == 0u, "F11 stays with the host");
    e = key_event(SDLK_ESCAPE, true, false, 0);
    n = tr(&s, &e, 1.5);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK, "Esc goes back");
    e = key_event(SDLK_ESCAPE, false, false, 0);
    (void)tr(&s, &e, 1.6);
    e = key_event(SDLK_SPACE, true, false, 0);
    n = tr(&s, &e, 1.7);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_OPTIONS, "Space opens options");
    e = key_event(SDLK_SPACE, false, false, 0);
    (void)tr(&s, &e, 1.71);
    e = key_event(SDLK_Q, true, false, 0);
    n = tr(&s, &e, 1.8);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_TAB && g_out[0].dir == NK_UI_DIR_LEFT, "Q switches tab left");
    e = key_event(SDLK_Q, false, false, 0);
    (void)tr(&s, &e, 1.81);
    e = key_event(SDLK_E, true, false, 0);
    n = tr(&s, &e, 1.9);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_TAB && g_out[0].dir == NK_UI_DIR_RIGHT, "E switches tab right");
    e = key_event(SDLK_E, false, false, 0);
    (void)tr(&s, &e, 1.91);
    e = key_event(SDLK_TAB, true, false, 0);
    n = tr(&s, &e, 2.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_CYCLE && g_out[0].dir == NK_UI_DIR_RIGHT, "Tab cycles forward");
    e = key_event(SDLK_TAB, false, false, 0);
    (void)tr(&s, &e, 2.05);
    e = key_event(SDLK_TAB, true, false, SDL_KMOD_LSHIFT);
    n = tr(&s, &e, 2.1);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_CYCLE && g_out[0].dir == NK_UI_DIR_LEFT, "Shift+Tab cycles back");
    e = key_event(SDLK_TAB, false, false, 0);
    (void)tr(&s, &e, 2.15);
    e = key_event(SDLK_DOWN, true, false, 0);
    n = tr(&s, &e, 3.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_NAV && g_out[0].dir == NK_UI_DIR_DOWN && !g_out[0].repeat,
          "arrow keys navigate");
    n = nk_ui_input_poll(&s.input, 3.4, g_out, NK_UI_INPUT_MAX_EVENTS);
    CHECK(n == 1 && g_out[0].repeat && g_out[0].dir == NK_UI_DIR_DOWN, "held arrow repeats from the injected clock");
    e = key_event(SDLK_DOWN, false, false, 0);
    (void)tr(&s, &e, 3.5);
    CHECK(nk_ui_input_poll(&s.input, 9.0, g_out, NK_UI_INPUT_MAX_EVENTS) == 0u, "key release stops it");
    e = key_event(SDLK_PAGEDOWN, true, false, 0);
    n = tr(&s, &e, 3.6);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_PAGE && g_out[0].dir == NK_UI_DIR_RIGHT,
          "Page Down is the next page");
    e = key_event(SDLK_PAGEDOWN, false, false, 0);
    (void)tr(&s, &e, 3.61);
    e = key_event(SDLK_PAGEUP, true, false, 0);
    n = tr(&s, &e, 3.7);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_PAGE && g_out[0].dir == NK_UI_DIR_LEFT,
          "Page Up is the previous page");
    e = key_event(SDLK_PAGEUP, false, false, 0);
    (void)tr(&s, &e, 3.71);
    e = key_event(SDLK_HOME, true, false, 0);
    n = tr(&s, &e, 3.72);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_EDGE && g_out[0].dir == NK_UI_DIR_UP,
          "Home goes to the first item");
    e = key_event(SDLK_HOME, false, false, 0);
    (void)tr(&s, &e, 3.73);
    e = key_event(SDLK_END, true, false, 0);
    n = tr(&s, &e, 3.74);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_EDGE && g_out[0].dir == NK_UI_DIR_DOWN,
          "End goes to the last item");
    e = key_event(SDLK_END, false, false, 0);
    (void)tr(&s, &e, 3.75);
    e = key_event(SDLK_BACKSPACE, true, false, 0);
    n = tr(&s, &e, 3.76);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK, "Backspace is Back, as Esc is");
    e = key_event(SDLK_BACKSPACE, false, false, 0);
    (void)tr(&s, &e, 3.77);
    {
        SDL_Event x1;
        memset(&x1, 0, sizeof(x1));
        x1.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        x1.button.button = SDL_BUTTON_X1;
        x1.button.down = true;
        n = tr(&s, &x1, 3.78);
        CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK, "the mouse's back button is Back");
        x1.type = SDL_EVENT_MOUSE_BUTTON_UP;
        x1.button.down = false;
        (void)tr(&s, &x1, 3.79);
    }
    e = key_event(SDLK_AC_BACK, true, false, 0);
    n = tr(&s, &e, 3.8);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK && g_out[0].down,
          "Android's back button (SDLK_AC_BACK) is Back");
    e = key_event(SDLK_AC_BACK, false, false, 0);
    (void)tr(&s, &e, 3.81);
    e = key_event(SDLK_ESCAPE, true, false, 0);
    e.key.scancode = SDL_SCANCODE_AC_BACK;
    n = tr(&s, &e, 3.82);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK, "so is that key after the host names it Esc");
    e = key_event(SDLK_ESCAPE, false, false, 0);
    e.key.scancode = SDL_SCANCODE_AC_BACK;
    (void)tr(&s, &e, 3.83);
    {
        /* SDL reports a tap as the left button of its touch mouse, a pen as its pen mouse. */
        static const SDL_MouseID kTouchMice[2] = {SDL_TOUCH_MOUSEID, SDL_PEN_MOUSEID};
        size_t m;
        for (m = 0u; m < 2u; ++m) {
            SDL_Event tap;
            CHECK(!nk_ui_input_touch_active(&s.input), "a key ended touch");
            memset(&tap, 0, sizeof(tap));
            tap.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
            tap.button.which = kTouchMice[m];
            tap.button.button = SDL_BUTTON_LEFT;
            tap.button.down = true;
            tap.button.x = 30.0f;
            tap.button.y = 40.0f;
            n = tr(&s, &tap, 3.84 + 0.01 * (double)m);
            CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_POINTER && g_out[n - 1].down,
                  "a tap presses the pointer");
            tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
            tap.button.down = false;
            n = tr(&s, &tap, 3.845 + 0.01 * (double)m);
            CHECK(n && g_out[n - 1].finger == (m == 0), "only a pen can hover after release");
            CHECK(nk_ui_input_touch_active(&s.input), "a tap or a pen press is touch input");
            e = key_event(SDLK_AC_BACK, true, false, 0);
            (void)tr(&s, &e, 3.846 + 0.01 * (double)m);
            e = key_event(SDLK_AC_BACK, false, false, 0);
            (void)tr(&s, &e, 3.847 + 0.01 * (double)m);
            CHECK(nk_ui_input_touch_active(&s.input), "Android's back button keeps touch");
            e = key_event(SDLK_SPACE, true, false, 0);
            (void)tr(&s, &e, 3.848 + 0.01 * (double)m);
            e = key_event(SDLK_SPACE, false, false, 0);
            (void)tr(&s, &e, 3.849 + 0.01 * (double)m);
        }
    }
    {
        /* SDL 3.4.22 SDL_SendTouch sends mouse-up before FINGER_CANCELED (#6188). */
        SDL_Event tap = {0}, finger = {0};
        tap.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        tap.button.which = SDL_TOUCH_MOUSEID;
        tap.button.button = SDL_BUTTON_LEFT;
        tap.button.down = true;
        (void)tr(&s, &tap, 3.86);
        finger.type = SDL_EVENT_FINGER_DOWN;
        finger.tfinger.fingerID = 1;
        (void)tr(&s, &finger, 3.86);
        finger.tfinger.fingerID = 2;
        (void)tr(&s, &finger, 3.86);
        finger.type = SDL_EVENT_FINGER_CANCELED;
        CHECK(tr(&s, &finger, 3.86) == 0 && s.input.pointer_down, "second finger leaves the press alone");
        tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
        tap.button.down = false;
        CHECK(tr(&s, &tap, 3.86) == 0, "wait for the finger that owns the press");
        finger.tfinger.fingerID = 1;
        n = tr(&s, &finger, 3.86);
        CHECK(n && g_out[n - 1].cancelled && !s.input.pointer_down && !s.input.have_pointer,
              "cancel leaves no pointer");
    }
    {
        /* #4629: a press the player answers itself, before the UI sees it, ends touch. */
        SDL_Event tap;
        memset(&tap, 0, sizeof(tap));
        tap.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        tap.button.which = SDL_TOUCH_MOUSEID;
        tap.button.button = SDL_BUTTON_LEFT;
        tap.button.down = true;
        (void)tr(&s, &tap, 3.9);
        tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
        tap.button.down = false;
        (void)tr(&s, &tap, 3.91);
        e = key_event(SDLK_ESCAPE, true, false, 0);
        e.key.scancode = SDL_SCANCODE_AC_BACK;
        CHECK(nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                         NK_UI_INPUT_MAX_EVENTS) == 0u &&
                  nk_ui_input_touch_active(&s.input),
              "the system's Back the host answers keeps touch");
        e = key_event(SDLK_AC_BACK, true, false, 0);
        e.key.scancode = SDL_SCANCODE_UNKNOWN;
        CHECK(nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                         NK_UI_INPUT_MAX_EVENTS) == 0u &&
                  nk_ui_input_touch_active(&s.input),
              "the system's Back known by its key alone keeps touch");
        e = key_event(SDLK_ESCAPE, true, true, 0);
        CHECK(nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                         NK_UI_INPUT_MAX_EVENTS) == 0u &&
                  nk_ui_input_touch_active(&s.input),
              "an OS key repeat is no press");
        e = key_event(SDLK_ESCAPE, false, false, 0);
        CHECK(nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                         NK_UI_INPUT_MAX_EVENTS) == 0u &&
                  nk_ui_input_touch_active(&s.input),
              "a release is no press");
        e = key_event(SDLK_ESCAPE, true, false, 0);
        e.key.scancode = SDL_SCANCODE_ESCAPE;
        n = nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                       NK_UI_INPUT_MAX_EVENTS);
        CHECK(n == 1u && g_out[0].type == NK_UI_EV_DEVICE && !nk_ui_input_touch_active(&s.input),
              "Esc the host answers itself ends touch, with no Back");
        tap.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        tap.button.down = true;
        (void)tr(&s, &tap, 3.93);
        tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
        tap.button.down = false;
        (void)tr(&s, &tap, 3.94);
        e = pad_button(SDL_GAMEPAD_BUTTON_START, false);
        CHECK(nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                         NK_UI_INPUT_MAX_EVENTS) == 0u &&
                  nk_ui_input_touch_active(&s.input),
              "a pad button's release is no press");
        e = pad_button(SDL_GAMEPAD_BUTTON_START, true);
        n = nk_ui_sdl_input_host_press(&s, (const union SDL_Event *)&e, g_out,
                                       NK_UI_INPUT_MAX_EVENTS);
        CHECK(n == 1u && g_out[0].type == NK_UI_EV_DEVICE && g_out[0].device == 41 &&
                  !nk_ui_input_touch_active(&s.input),
              "Start the host answers itself ends touch");
        e = key_event(SDLK_ESCAPE, true, false, 0);
        (void)tr(&s, &e, 3.95);
        e = key_event(SDLK_ESCAPE, false, false, 0);
        (void)tr(&s, &e, 3.96);
    }
    e = key_event(SDLK_Z, true, false, 0);
    CHECK(tr(&s, &e, 4.0) == 0u, "an unmapped key is ignored");

    /* Gamepad: with no open pad the south label is unknown, so the family is neutral. */
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, true);
    n = tr(&s, &e, 5.0);
    CHECK(n == 2 && g_out[0].type == NK_UI_EV_DEVICE && g_out[0].device == 41 &&
          g_out[0].pad_family == NK_UI_PAD_NEUTRAL && g_out[1].type == NK_UI_EV_ACTIVATE,
          "south confirms, neutral family for an unknown label");
    e = pad_button(SDL_GAMEPAD_BUTTON_SOUTH, false);
    (void)tr(&s, &e, 5.1);
    e = pad_button(SDL_GAMEPAD_BUTTON_EAST, true);
    n = tr(&s, &e, 5.2);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_BACK, "east goes back");
    e = pad_button(SDL_GAMEPAD_BUTTON_WEST, true);
    n = tr(&s, &e, 5.3);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_OPTIONS, "west is options");
    e = pad_button(SDL_GAMEPAD_BUTTON_NORTH, true);
    n = tr(&s, &e, 5.4);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_DETAILS, "north is details");
    e = pad_button(SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, true);
    n = tr(&s, &e, 5.5);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_TAB && g_out[0].dir == NK_UI_DIR_LEFT, "left shoulder");
    e = pad_button(SDL_GAMEPAD_BUTTON_START, true);
    n = tr(&s, &e, 5.6);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_MENU, "start is the menu");
    e = pad_button(SDL_GAMEPAD_BUTTON_GUIDE, true);
    CHECK(tr(&s, &e, 5.7) == 0u, "Guide is not a UI button");
    e = pad_button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, true);
    n = tr(&s, &e, 6.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_NAV && g_out[0].dir == NK_UI_DIR_RIGHT, "d-pad right");
    e = pad_button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT, false);
    (void)tr(&s, &e, 6.1);

    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    e.gaxis.which = 41;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTX;
    e.gaxis.value = 20000;
    n = tr(&s, &e, 7.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_NAV && g_out[0].dir == NK_UI_DIR_RIGHT, "stick right past 0.5");
    e.gaxis.value = 5000;
    CHECK(tr(&s, &e, 7.1) == 0u, "stick back inside the dead zone releases");
    /* The triggers turn pages: a press past 0.5, held until below 0.35. */
    e.gaxis.axis = SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
    e.gaxis.value = 30000;
    n = tr(&s, &e, 7.2);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_PAGE && g_out[0].dir == NK_UI_DIR_RIGHT &&
          g_out[0].down, "right trigger is the next page");
    e.gaxis.value = 13000;
    CHECK(tr(&s, &e, 7.21) == 0u, "a trigger eased back above the release point stays held");
    e.gaxis.value = 30000;
    CHECK(tr(&s, &e, 7.22) == 0u, "pressing a held trigger again turns no page");
    e.gaxis.value = 2000;
    CHECK(tr(&s, &e, 7.23) == 0u, "a released trigger is silent");
    e.gaxis.value = 20000;
    n = tr(&s, &e, 7.24);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_PAGE && g_out[0].dir == NK_UI_DIR_RIGHT,
          "the next press past 0.5 turns the page again");
    e.gaxis.value = 0;
    (void)tr(&s, &e, 7.25);
    e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
    e.gaxis.value = 32767;
    n = tr(&s, &e, 7.26);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_PAGE && g_out[0].dir == NK_UI_DIR_LEFT,
          "left trigger is the previous page");
    e.gaxis.value = 0;
    (void)tr(&s, &e, 7.27);

    /* Hot-plug through SDL's own events: a pad that connects switches the whole
       prompt bar to controller glyphs, and its removal switches back. */
    {
        NkUiSdlInput plug;
        nk_ui_sdl_input_init(&plug);
        CHECK(nk_ui_input_prompt_style(&plug.input) == NK_UI_PROMPT_KEYCAPS,
              "no pad at start: keyboard and mouse glyphs");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_ADDED;
        e.gdevice.which = 31;
        (void)tr(&plug, &e, 7.5);
        CHECK(nk_ui_input_prompt_style(&plug.input) != NK_UI_PROMPT_KEYCAPS &&
              nk_ui_input_pad_connected(&plug.input),
              "SDL_EVENT_GAMEPAD_ADDED switches to controller glyphs");
        e.type = SDL_EVENT_GAMEPAD_REMOVED;
        (void)tr(&plug, &e, 7.6);
        CHECK(nk_ui_input_prompt_style(&plug.input) == NK_UI_PROMPT_KEYCAPS &&
              !nk_ui_input_pad_connected(&plug.input),
              "SDL_EVENT_GAMEPAD_REMOVED switches back to keyboard and mouse");
    }

    /* Two pads: the stick and each trigger belong to the pad that pressed them, so a
       resting second pad's jitter neither releases nor re-presses the first pad's hold. */
    {
        NkUiSdlInput two;
        double wake;
        nk_ui_sdl_input_init(&two);
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        e.gaxis.which = 41;
        e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTX;
        e.gaxis.value = 32000;
        n = tr(&two, &e, 20.0);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_NAV && g_out[n - 1].dir == NK_UI_DIR_RIGHT,
              "two pads: pad 41 holds the stick right");
        e.gaxis.which = 52;
        e.gaxis.value = 600;
        CHECK(tr(&two, &e, 20.05) == 0u && nk_ui_input_next_wake(&two.input, &wake),
              "two pads: a resting pad's stick jitter keeps the held direction repeating");
        e.gaxis.which = 41;
        e.gaxis.value = 31000;
        CHECK(tr(&two, &e, 20.1) == 0u,
              "two pads: the holding pad's next axis event presses nothing new");
        e.gaxis.value = 0;
        (void)tr(&two, &e, 20.15);
        CHECK(!nk_ui_input_next_wake(&two.input, &wake),
              "two pads: the holding pad lets the stick go and the repeat stops");
        e.gaxis.axis = SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        e.gaxis.value = 30000;
        n = tr(&two, &e, 20.2);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_PAGE && g_out[n - 1].dir == NK_UI_DIR_RIGHT,
              "two pads: pad 41 presses the right trigger");
        e.gaxis.which = 52;
        e.gaxis.value = 0;
        CHECK(tr(&two, &e, 20.25) == 0u, "two pads: a resting pad's trigger is silent");
        e.gaxis.which = 41;
        e.gaxis.value = 30000;
        CHECK(tr(&two, &e, 20.3) == 0u,
              "two pads: the held trigger turns no second page after the other pad's event");
    }

    /* A pad removed while it holds the stick or a trigger releases them even when
       another device was used last and SDL sends no recentering events first. */
    {
        NkUiSdlInput gone;
        double wake;
        nk_ui_sdl_input_init(&gone);
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        e.gaxis.which = 41;
        e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTX;
        e.gaxis.value = 32000;
        n = tr(&gone, &e, 30.0);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_NAV && g_out[n - 1].dir == NK_UI_DIR_RIGHT,
              "removal: pad 41 holds the stick right");
        e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
        n = tr(&gone, &e, 30.01);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_PAGE, "removal: pad 41 holds the left trigger");
        e = key_event(SDLK_D, true, false, SDL_KMOD_NONE);
        (void)tr(&gone, &e, 30.1);
        CHECK(nk_ui_input_last_device(&gone.input) != 41, "removal: the keyboard was used last");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_REMOVED;
        e.gdevice.which = 41;
        (void)tr(&gone, &e, 30.2);
        CHECK(!nk_ui_input_next_wake(&gone.input, &wake) &&
              nk_ui_input_poll(&gone.input, 40.0, g_out, NK_UI_INPUT_MAX_EVENTS) == 0u,
              "removal: no repeat survives the pad that held the stick");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        e.gaxis.which = 52;
        e.gaxis.axis = SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
        e.gaxis.value = 32000;
        n = tr(&gone, &e, 40.1);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_PAGE && g_out[n - 1].dir == NK_UI_DIR_LEFT,
              "removal: the removed pad's trigger no longer holds the page button down");
    }
    {
        /* A removed pad lets go of its D-pad even when another device was used last. */
        NkUiSdlInput gone;
        double wake;
        nk_ui_sdl_input_init(&gone);
        e = pad_button(SDL_GAMEPAD_BUTTON_DPAD_DOWN, true);
        n = tr(&gone, &e, 50.0);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_NAV && g_out[n - 1].dir == NK_UI_DIR_DOWN,
              "removal: pad 41 holds the D-pad down");
        e = key_event(SDLK_D, true, false, SDL_KMOD_NONE);
        (void)tr(&gone, &e, 50.1);
        CHECK(nk_ui_input_last_device(&gone.input) != 41, "removal: the keyboard was used last");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_REMOVED;
        e.gdevice.which = 41;
        (void)tr(&gone, &e, 50.2);
        CHECK(!nk_ui_input_next_wake(&gone.input, &wake),
              "removal: no repeat survives the pad that held the D-pad");
    }
    {
        /* And of a button (#5408): the first press of it on another pad counts. A button the
           keyboard holds stays held. */
        NkUiSdlInput gone;
        nk_ui_sdl_input_init(&gone);
        e = pad_button(SDL_GAMEPAD_BUTTON_WEST, true);
        n = tr(&gone, &e, 60.0);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_OPTIONS, "removal: pad 41 holds a button");
        e = key_event(SDLK_RETURN, true, false, SDL_KMOD_NONE);
        n = tr(&gone, &e, 60.1);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_ACTIVATE, "removal: the keyboard holds Enter");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_REMOVED;
        e.gdevice.which = 41;
        (void)tr(&gone, &e, 60.2);
        e = pad_button(SDL_GAMEPAD_BUTTON_WEST, true);
        e.gbutton.which = 52;
        n = tr(&gone, &e, 60.3);
        CHECK(n >= 1 && g_out[n - 1].type == NK_UI_EV_OPTIONS,
              "removal: a button the pad held can be pressed on another pad");
        e = key_event(SDLK_RETURN, false, false, SDL_KMOD_NONE);
        n = tr(&gone, &e, 60.4);
        CHECK(n == 1 && g_out[0].type == NK_UI_EV_ACTIVATE && !g_out[0].down,
              "removal: the keyboard still held Enter");
    }

    /* #5337: the right stick scrolls by how far it is pushed, and belongs to the pad that
       pushed it until it comes back to rest or that pad goes. */
    {
        NkUiSdlInput stick;
        nk_ui_sdl_input_init(&stick);
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        e.gaxis.which = 41;
        e.gaxis.axis = SDL_GAMEPAD_AXIS_RIGHTY;
        e.gaxis.value = 6000;
        CHECK(tr(&stick, &e, 60.0) == 0u && nk_ui_input_last_device(&stick.input) != 41,
              "right stick: its drift at rest is nothing, and no pad in use");
        e.gaxis.value = -32768;
        n = tr(&stick, &e, 60.1);
        CHECK(n >= 1u && g_out[n - 1u].type == NK_UI_EV_SCROLL && g_out[n - 1u].y == -1.0f &&
                  g_out[n - 1u].device == 41 && nk_ui_input_last_device(&stick.input) == 41,
              "right stick: pushed all the way up");
        CHECK(tr(&stick, &e, 60.2) == 0u, "right stick: an unchanged push is no news");
        e.gaxis.which = 52;
        e.gaxis.value = 0;
        CHECK(tr(&stick, &e, 60.3) == 0u, "right stick: a resting second pad stops nothing");
        e.gaxis.which = 41;
        e.gaxis.value = 19661;
        n = tr(&stick, &e, 60.4);
        CHECK(n == 1u && g_out[0].y > 0.49f && g_out[0].y < 0.51f,
              "right stick: a part push counts from the edge of the dead zone");
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_GAMEPAD_REMOVED;
        e.gdevice.which = 41;
        n = tr(&stick, &e, 60.5);
        CHECK(n >= 1u && g_out[0].type == NK_UI_EV_SCROLL && g_out[0].y == 0.0f,
              "right stick: a pad pulled out while pushing it stops the scrolling");
    }

    /* Mouse and wheel, scaled into logical pixels. */
    nk_ui_sdl_input_set_event_scale(&s, 0.5f);
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.x = 200.0f;
    e.motion.y = 100.0f;
    n = tr(&s, &e, 8.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_POINTER && g_out[0].x == 100.0f &&
          g_out[0].y == 50.0f && !g_out[0].down, "mouse motion in logical pixels");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.button = SDL_BUTTON_LEFT;
    e.button.down = true;
    e.button.x = 200.0f;
    e.button.y = 100.0f;
    n = tr(&s, &e, 8.1);
    CHECK(n == 2 && g_out[0].type == NK_UI_EV_DEVICE && g_out[0].pad_family == NK_UI_PAD_KEYBOARD &&
          g_out[1].type == NK_UI_EV_POINTER && g_out[1].down,
          "a left click announces the keyboard and mouse, then presses");
    e.button.button = SDL_BUTTON_RIGHT;
    CHECK(tr(&s, &e, 8.2) == 0u, "other buttons are ignored");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_WINDOW_MOUSE_LEAVE;
    n = tr(&s, &e, 8.21);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_POINTER_LEAVE, "the pointer leaving the window says so");
    CHECK(tr(&s, &e, 8.22) == 0u, "once");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.x = 200.0f;
    e.motion.y = 100.0f;
    n = tr(&s, &e, 8.23);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_POINTER, "the pointer coming back gives its place");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.y = 0.5f;
    e.wheel.mouse_x = 200.0f;
    e.wheel.mouse_y = 100.0f;
    CHECK(tr(&s, &e, 8.3) == 0u, "half a notch waits");
    n = tr(&s, &e, 8.4);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_WHEEL && g_out[0].dir == NK_UI_DIR_UP &&
          g_out[0].x == 100.0f && g_out[0].y == 50.0f, "the second half completes a notch");
    e.wheel.y = -2.0f;
    n = tr(&s, &e, 8.5);
    CHECK(n == 2 && g_out[0].dir == NK_UI_DIR_DOWN && g_out[1].dir == NK_UI_DIR_DOWN,
          "two notches down");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.x = 1.0f;
    e.wheel.direction = SDL_MOUSEWHEEL_FLIPPED;
    n = tr(&s, &e, 8.6);
    CHECK(n == 1 && g_out[0].dir == NK_UI_DIR_LEFT, "flipped wheels reverse");

    /* A UI drawn inside the window's safe area (#3215): every position is taken from that
       area's corner, then scaled, for the mouse, a tap and the wheel alike. */
    nk_ui_sdl_input_set_event_origin(&s, 40.0f, 30.0f);
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_MOTION;
    e.motion.x = 260.0f;
    e.motion.y = 150.0f;
    n = tr(&s, &e, 8.7);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_POINTER && g_out[0].x == 110.0f &&
          g_out[0].y == 60.0f, "mouse motion from the safe area's corner");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.which = SDL_TOUCH_MOUSEID;
    e.button.button = SDL_BUTTON_LEFT;
    e.button.down = true;
    e.button.x = 60.0f;
    e.button.y = 50.0f;
    n = tr(&s, &e, 8.71);
    CHECK(n >= 1 && g_out[n - 1u].type == NK_UI_EV_POINTER && g_out[n - 1u].x == 10.0f &&
          g_out[n - 1u].y == 10.0f, "a tap from the safe area's corner");
    e.button.down = false;
    (void)tr(&s, &e, 8.72);
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_MOUSE_WHEEL;
    e.wheel.y = 1.0f;
    e.wheel.mouse_x = 40.0f;
    e.wheel.mouse_y = 30.0f;
    n = tr(&s, &e, 8.73);
    /* After the tap, the wheel first says the mouse is the input again. */
    CHECK(n >= 1 && g_out[n - 1u].type == NK_UI_EV_WHEEL && g_out[n - 1u].x == 0.0f &&
          g_out[n - 1u].y == 0.0f, "the wheel from the safe area's corner");
    nk_ui_sdl_input_set_event_origin(&s, NAN, INFINITY);
    CHECK(s.event_origin_x == 0.0f && s.event_origin_y == 0.0f, "a non-finite corner resets to 0");

    /* Text. */
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_TEXT_INPUT;
    e.text.text = "\xC3\xA9!";
    n = tr(&s, &e, 9.0);
    CHECK(n == 2 && g_out[0].type == NK_UI_EV_TEXT && g_out[0].codepoint == 0xE9u &&
          g_out[1].codepoint == '!', "UTF-8 text becomes code points");

    /* Pad removal. */
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_GAMEPAD_REMOVED;
    e.gdevice.which = 41;
    n = tr(&s, &e, 10.0);
    CHECK(n == 1 && g_out[0].type == NK_UI_EV_DEVICE && !g_out[0].down && g_out[0].device == 41,
          "pad removal is reported");
    CHECK(tr(&s, NULL, 10.0) == 0u, "NULL event");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_QUIT;
    CHECK(tr(&s, &e, 10.1) == 0u, "unrelated events are ignored");
    return 1;
}

#endif /* NK_UI_WITH_SDL3 */

static int run_sdl_leg(void) {
#ifdef NK_UI_WITH_SDL3
    if (!test_sdl_translation() || !test_sdl_confirm_button()) {
        return 1;
    }
    puts("nk_ui SDL input translation passed");
    return 0;
#else
    fprintf(stderr, "SKIP: SDL3 is not available to this build (compiled without "
            "-DNK_UI_WITH_SDL3), so the SDL_Event translation in nk_ui_sdl_input.c "
            "was not exercised\n");
    return 77;
#endif
}

int main(int argc, char **argv) {
    int i;
    for (i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--sdl-input") == 0) {
            return run_sdl_leg();
        }
        if (strcmp(argv[i], "--print") == 0) {
            static char actual[65536];
            if (!build_glyph_goldens(actual, sizeof(actual))) {
                return 1;
            }
            fputs(actual, stdout);
            return 0;
        }
    }
    int tall = test_tall_button_between_bars();
    int diagonal = test_diagonal_panels();
    int nested = test_partly_visible_child();
    if (!test_grid() || !test_no_default_entry() || !test_owns_horizontal() ||
        !test_list_to_read() ||
        !test_move_from_out_of_view() ||
        !test_pointer_only_and_named_neighbours() || !test_named_beside() ||
        !test_ragged_row() || !tall || !diagonal || !nested || !test_dialog_body_between_bars() ||
        !test_scroll_into_view() || !test_scroll_into_view_shows_the_ring() ||
        !test_focus_shows_its_context() || !test_press_leaves_the_context() ||
        !test_press_at_the_foot_moves_nothing() ||
        !test_press_stays_in_a_shrinking_view() || !test_a_page_opens_at_its_top() ||
        !test_down_takes_the_rows_before_the_foot() ||
        !test_place_follows_the_layout() || !test_place_follows_a_moved_focus() ||
        !test_nested_scrollers() || !test_hold_scrolls_at_the_release() ||
        !test_scroller_showing_no_control() ||
        !test_move_to_the_first_control_shows_the_top() ||
        !test_up_with_nothing_above_shows_the_top() ||
        !test_the_layouts_after_a_move_keep_the_top() ||
        !test_a_move_with_nowhere_to_go_shows_the_focus() ||
        !test_nested_scroller_hides_its_list() || !test_dialog_trap_and_scope_memory() || !test_tab_cycle_and_repair() ||
        !test_repair_brings_the_stand_in_into_view() ||
        !test_stand_in_changes_nothing() ||
        !test_repeat_timing() || !test_direction_holders() || !test_stick_hysteresis() ||
        !test_held_sticks_press_nothing() ||
        !test_event_construction() ||
        !test_prompt_style_follows_device() || !test_touch_input() ||
        !test_utf8() || !test_label_table() || !test_prompt_bounds() ||
        !test_prompt_shapes_fallback() || !test_prompt_labels() || !test_prompt_images() ||
        !test_prompts_with_confirm_on_the_east_button() || !test_glyph_goldens()) {
        return 1;
    }
    puts("nk_ui focus graph, input model, label table, prompt glyph goldens and images passed");
    return 0;
}
