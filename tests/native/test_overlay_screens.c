/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The in-game overlay's pages (#1159, C9c) on the SDL-free nk_ui core: page flow,
   focus, the actions each control returns, the layout at every supported window
   size, the developer pages and their gate (#314), and draw-list goldens
   (tests/fixtures/nk_ui/overlay.golden). Synthetic models only: no game, no SDL, no fonts.
   Run with --write-goldens after an intended change and say in the pull request why
   the golden moved. */

/* ace.c is included below and calls setenv (ace_lite_setenv): glibc hides it under strict C99 unless a
 * POSIX feature level is selected before the first system header, and the guard inside ace.c is too late
 * once this file has already pulled the headers in. */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "nk_overlay.h"
#include "../../src/rt/ace.h" /* every part on, for the pause caption; ace.c is included at the end */
#include "nk_ui_draw.h"
#include "nk_ui_text.h"
#include "nk_ui_theme.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(NK_UI_SCREEN_CAPTURE)
#include <SDL3/SDL.h>
#include "backend/nk_ui_sdlr.h"
#include "nk_ui_input.h"
#endif

#define DUMP_CAP 1048576u
#define CASE_DUMP_CAP 131072u
/* frame_has_text reads a whole frame: a Settings page with every row passes CASE_DUMP_CAP. */
#define TEXT_DUMP_CAP 262144u
#define GOLDEN_PATH "tests/fixtures/nk_ui/overlay.golden"

static bool list_shows_whole(const NkUiDrawList *list, NkUiId id, int top, int bottom);

static int failures;
static const uint8_t k_test_glyph_pixel = 0xFFu;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", message, __FILE__, __LINE__); \
        ++failures; \
    } \
} while (0)

/* Every frame these tests draw is checked for an id two elements share (the id
   scheme in nk_ui.h): Clay reports each as DUPLICATE_ID, laying the second out
   empty, and the run fails naming it. */
static void fail_on_duplicate_id(void *user, const NkUiLayoutError *error) {
    (void)user;
    if (strcmp(error->kind, "DUPLICATE_ID") != 0) return;
    fprintf(stderr, "FAIL: two elements share an id in one frame: %.*s\n",
            (int)(error->text_length > 300u ? 300u : error->text_length), error->text);
    ++failures;
}

static NkUi *screen_ui_create(NkUiConfig *config) {
    if (config->report_error == NULL) config->report_error = fail_on_duplicate_id;
    return nk_ui_create(config);
}

static bool test_raster(void *user, int font, int px, uint32_t glyph, NkUiGlyphBitmap *out) {
    (void)user;
    (void)font;
    (void)glyph;
    if (out == NULL || px <= 0) return false;
    memset(out, 0, sizeof(*out));
    out->pixels = &k_test_glyph_pixel;
    out->width = 1;
    out->height = 1;
    out->pitch = 1;
    out->bearing_y = 1;
    out->advance_x = (float)px * 0.5f;
    return true;
}

static NkUiTextBackend g_text;
static NkOverlayVram synthetic_vram(void);
static NkOverlayProfile synthetic_profile(void);

static NkUi *overlay_ui(int width, int height, float display_scale) {
    NkUiConfig config;
    NkUi *ui;
    NkUiViewport viewport = {width, height, display_scale, 0, 100, 0.0f, 0.0f};
    g_text = nk_ui_text_fixed();
    g_text.raster = test_raster;
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &g_text;
    ui = screen_ui_create(&config);
    if (ui != NULL) {
        /* The goldens are stills at a clock that never moves, where a
           transition would stay at its first frame: they cut motion, as
           Reduce motion does. test_nk_ui_core covers the motion itself. */
        NkUiPrefs prefs;
        memset(&prefs, 0, sizeof(prefs));
        prefs.reduce_motion = true;
        nk_ui_set_prefs(ui, &prefs);
        nk_ui_set_viewport(ui, &viewport);
    }
    return ui;
}

static const NkOverlayControlRow k_controls[] = {
    {"D-pad", "Arrow keys", "D-pad"},
    {"Analog stick", "", "Left stick"},
    {"Cross", "X", "A (south)"},
    {"Circle", "Z", "B (east)"},
    {"Square", "A", "X (west)"},
    {"Triangle", "S", "Y (north)"},
    {"L", "Q", "Left shoulder"},
    {"R", "W", "Right shoulder"},
    {"Start", "Enter", "Start"},
    {"Select", "Shift", "Back"}
};

static NkOverlayModel base_model(float width, float height) {
    NkOverlayModel model;
    memset(&model, 0, sizeof(model));
    model.logical_width = width;
    model.logical_height = height;
    model.title_name = "Synthetic Showcase Scene";
    model.disc_id = "TEST00007";
    model.scaling = NK_OVERLAY_SCALING_SHARP;
    model.pad_connected = true;
    model.controls = k_controls;
    model.control_count = sizeof(k_controls) / sizeof(k_controls[0]);
    return model;
}

static void push(NkUi *ui, NkUiEventType type, NkUiNavDir dir) {
    NkUiEvent event;
    memset(&event, 0, sizeof(event));
    event.type = type;
    event.dir = dir;
    event.down = true;
    nk_ui_push_event(ui, &event);
}

/* The time of the frames frame_with draws. */
static double g_frame_now_s;

/* One frame, after `type` (when not -1) was queued. */
static NkOverlayAction frame_with(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model,
                                  int type, NkUiNavDir dir) {
    NkOverlayAction action;
    if (type >= 0) push(ui, (NkUiEventType)type, dir);
    nk_ui_begin(ui, g_frame_now_s);
    action = nk_overlay_frame(ui, state, model);
    CHECK(nk_ui_end(ui) != NULL, "an overlay frame completes");
    return action;
}

/* Focus moves use the rects laid out one frame earlier, so a page that just
   appeared needs two frames before directions find their targets (the host builds
   them back to back after a page change). */
static NkOverlayAction settle(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model) {
    (void)frame_with(ui, state, model, -1, NK_UI_DIR_NONE);
    return frame_with(ui, state, model, -1, NK_UI_DIR_NONE);
}

static bool list_has(const NkUiDrawList *list, NkUiId id) {
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        if (list->cmd[i].element_id == id) return true;
    }
    return false;
}

static bool frame_has(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model, NkUiId id) {
    const NkUiDrawList *list;
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    list = nk_ui_end(ui);
    return list_has(list, id);
}

static bool frame_has_text(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model,
                           const char *needle) {
    static char dump[TEXT_DUMP_CAP];
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    if (nk_ui_end(ui) == NULL) return false;
    (void)nk_ui_dump(ui, dump, sizeof(dump));
    return strstr(dump, needle) != NULL;
}

static bool cheat_row(size_t index, NkCheatInfo *row) {
    *row = (NkCheatInfo){.name = index ? "Code" : "Coins", .refused_line = index ? 7 : 0,
                        .reason = index ? "writes into translated code" : ""};
    return true;
}

static bool held_cheat_row(size_t index, NkCheatInfo *row) {
    (void)index;
    *row = (NkCheatInfo){.name = "Coins", .state = NK_CHEAT_ON, .held = true, .held_line = 4,
                         .reason = "its pointer leads to 0x00000008, outside user memory"};
    return true;
}

#ifdef NK_PORT_MENU
static const NkPortPage port_page = {
    .name = "sample", .title = "Pictures", .heading = NK_PORT_ACCENT, .count = 5,
    .rows = {
        {.kind = NK_PORT_TEXT, .label = "This port"},
        {.kind = NK_PORT_TOGGLE, .label = "Stars"},
        {.kind = NK_PORT_CHOICE, .label = "Sky", .count = 2, .choices = {"Day", "Night"}},
        {.kind = NK_PORT_NUMBER, .label = "Clouds", .min = -2, .max = 2, .step = 2},
        {.kind = NK_PORT_ACTION, .label = "Quit to library"}
    }
};

static void test_port_menu(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280, 800);
    NkOverlayState state;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_PORT), "no empty port entry");
    model.pages = &port_page;
    model.page_count = 1;
    model.running = true;
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_PORT), "no port over a running game");
    model.running = false;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_PORT);
    (void)settle(ui, &state, &model);
    CHECK(frame_has_text(ui, &state, &model, "NAKAGAWA RECOMP") &&
          frame_has_text(ui, &state, &model, "PORT: SAMPLE"), "the menu names both");
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    (void)settle(ui, &state, &model);
    CHECK(state.screen == NK_OVERLAY_SCREEN_PORT_LIST, "the port opens its index");
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    (void)settle(ui, &state, &model);
    CHECK(state.screen == NK_OVERLAY_SCREEN_PORT && frame_has_text(ui, &state, &model, "Day"),
          "the page shows its choice");
    for (int finger = 0; finger <= 1; ++finger) {
        NkUiRect box = {0};
        CHECK(nk_ui_element_rect(ui, NK_OVERLAY_ID_PORT_ROW + 1, &box), "switch has a hit box");
        NkUiEvent tap = {.type = NK_UI_EV_POINTER, .x = box.x + box.w / 2, .y = box.y + box.h / 2,
                         .down = true, .finger = finger != 0};
        nk_ui_push_event(ui, &tap);
        (void)frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
        tap.down = false;
        nk_ui_push_event(ui, &tap);
        NkOverlayAction a = frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
        CHECK(a.kind == NK_OVERLAY_ACT_PORT && a.value == 1, "mouse and touch activate the switch");
    }
    for (int row = 1; row < 5; ++row) {
        NkOverlayAction a = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
        CHECK(a.kind == NK_OVERLAY_ACT_PORT && a.value == row, "even the same words cannot press Quit");
        a = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
        CHECK(a.kind == (row == 4 ? NK_OVERLAY_ACT_NONE : NK_OVERLAY_ACT_PORT_RIGHT), "step or action");
        (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    }
    for (int i = 0; i < 2; ++i) {
        (void)frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
        (void)settle(ui, &state, &model);
    }
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_PORT, "Back restores focus");
    nk_ui_destroy(ui);
}
#endif

static void test_menu(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    CHECK(ui != NULL, "overlay context");
    if (ui == NULL) return;
    memset(&state, 0, sizeof(state));
    action = settle(ui, &state, &model);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "a closed overlay draws nothing and asks nothing");
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    CHECK(state.open && state.screen == NK_OVERLAY_SCREEN_MENU, "Esc, F1 or Guide opens the menu");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME, "RESUME is the menu's default focus");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "Confirm on RESUME resumes");
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "Back on the menu resumes");
    action = frame_with(ui, &state, &model, NK_UI_EV_MENU, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "F1 or Start on the menu resumes");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_SETTINGS, "down moves from RESUME to SETTINGS");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_QUIT, "QUIT TO LIBRARY is the last menu entry");
    model.title_name = NULL;
    CHECK(frame_has_text(ui, &state, &model, "\"Paused\""), "an unnamed game's menu says Paused");
    model.running = model.invite = true;
    CHECK(!frame_has_text(ui, &state, &model, "Your name in the link"), "no name for the default");
    model.invite_name = "Kai";
    CHECK(frame_has_text(ui, &state, &model, "Your name in the link: Kai"), "room menu names the sender");
    model.invite_name = NULL;
    model.running = model.invite = false;
    model.cheat_count = 2;
    model.cheat_info = cheat_row;
    model.can_mark = true;
    for (int i = 0; i < 2; ++i) {
        const NkUiId entry = i ? NK_OVERLAY_ID_MARK : NK_OVERLAY_ID_CHEATS;
        CHECK(frame_has(ui, &state, &model, entry), "Cheats and the problem mark stand in the menu together");
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, entry);
        (void)settle(ui, &state, &model);
        (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
        CHECK(state.screen == (i ? NK_OVERLAY_SCREEN_MARK : NK_OVERLAY_SCREEN_CHEATS),
              "each of the two entries opens its own page");
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, 0u);
        (void)settle(ui, &state, &model);
    }
    model.can_mark = false;
    CHECK(frame_has(ui, &state, &model, NK_OVERLAY_ID_CHEATS), "a loaded file adds Cheats");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_CHEATS);
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    (void)settle(ui, &state, &model);
    CHECK(frame_has_text(ui, &state, &model, "Coins"), "pause lists the first cheat");
    CHECK(frame_has_text(ui, &state, &model, "CHEATS (EXPERIMENTAL) 1 OF 2"), "pause labels experimental cheats");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_TOGGLE_CHEAT && action.value == 0, "live change");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(frame_has_text(ui, &state, &model, "Line 7 of the file writes"), "code refusal details");
    model.cheat_info = held_cheat_row;
    CHECK(frame_has_text(ui, &state, &model, "Line 4: its pointer leads to"), "a hold's cause reads as a sentence");
    nk_overlay_close(&state);
    CHECK(!state.open, "closing clears the overlay");
    nk_ui_destroy(ui);
}

static void test_settings(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_SETTINGS,
          "SETTINGS opens the settings page");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_SCALING, "the scaling row is the default focus");

    /* Left and right belong to the segmented control: they change the value and
       focus stays on the row. */
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_SCALING && action.value == NK_OVERLAY_SCALING_INTEGER,
          "right on Sharp selects Integer");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_SCALING, "right keeps focus on the scaling row");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "left on the first option changes nothing");
    model.scaling = NK_OVERLAY_SCALING_SMOOTH;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "right on the last option changes nothing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_SCALING && action.value == NK_OVERLAY_SCALING_INTEGER,
          "left on Smooth selects Integer");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_SCALING && action.value == NK_OVERLAY_SCALING_SHARP,
          "Confirm steps the scaling on, wrapping to Sharp");

    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_HUD, "down moves to the HUD row");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_HUD && action.value == 1, "Confirm turns the HUD on");
    model.hud_on = true;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "right on a HUD that is on changes nothing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_HUD && action.value == 0, "left turns the HUD off");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_HUD, "left keeps focus on the HUD row");

    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "Back on settings returns to the menu, not the game");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_SETTINGS, "the menu comes back focused on SETTINGS");
    nk_ui_destroy(ui);
}

/* Ace Mode (src/rt/ace.h): the menu's caption says it is on, and the Settings page offers the
   speed readout as a live switch; an authentic run (a zeroed model) shows neither. The pages
   still fit every window with both. */
static void test_ace(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    memset(&state, 0, sizeof(state));
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    CHECK(!frame_has_text(ui, &state, &model, "Enhanced") &&
              !frame_has_text(ui, &state, &model, "Ace Mode"),
          "an Authentic run's menu says nothing of Enhanced or Ace");
    model.ace_caption = "Enhanced: 16x filtering \xC2\xB7 crisp keyboard";
    CHECK(frame_has_text(ui, &state, &model, "Enhanced: 16x filtering"),
          "an Enhanced run's menu names the mode and what it does");
    state.screen = NK_OVERLAY_SCREEN_SETTINGS;
    model.ace_readout = 0;
    CHECK(!frame_has_text(ui, &state, &model, "Speed readout"),
          "without the in-game UI there is no readout row");
    model.ace_readout = 1;
    CHECK(frame_has_text(ui, &state, &model, "Speed readout"), "an Ace run offers the readout");
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_READOUT, "down from the HUD row reaches the readout");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_READOUT && action.value == 1,
          "Confirm turns the readout on");
    model.ace_readout = 2;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_READOUT && action.value == 0, "left turns it off");
    nk_ui_destroy(ui);
    /* The render scale's row (ge_gpu.h, #3391): none in an authentic run (a zeroed model); in an
       Enhanced or Ace run left and right step along 1x to 4x and stop at the ends, Confirm wraps,
       and a refused change says what to do in place of the description. */
    ui = overlay_ui(1280, 800, 1.0f);
    if (ui == NULL) return;
    model = base_model(1280.0f, 800.0f);
    memset(&state, 0, sizeof(state));
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    state.screen = NK_OVERLAY_SCREEN_SETTINGS;
    CHECK(!frame_has_text(ui, &state, &model, NK_UI_EN_OVERLAY_SETTINGS_RENDER_SCALE),
          "an authentic run has no render scale row");
    model.render_scale = 2;
    CHECK(frame_has_text(ui, &state, &model, NK_UI_EN_OVERLAY_SETTINGS_RENDER_SCALE) &&
              frame_has_text(ui, &state, &model, "Higher looks sharper but needs a faster graphics card.") &&
              !frame_has_text(ui, &state, &model, "for this game."),
          "an Enhanced run offers the render scale, and does not say it is saved where it is not");
    model.render_scale_saved = true;
    CHECK(frame_has_text(ui, &state, &model, "for this game."), "the row says when the launcher keeps it");
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RENDER_SCALE, "down from Game scaling reaches the render scale");
    {
        static const struct { int scale; NkUiEventType event; NkUiNavDir dir; int want; } steps[] = {
            {2, NK_UI_EV_NAV, NK_UI_DIR_RIGHT, 3}, {2, NK_UI_EV_NAV, NK_UI_DIR_LEFT, 1},
            {1, NK_UI_EV_NAV, NK_UI_DIR_LEFT, 0},  {4, NK_UI_EV_NAV, NK_UI_DIR_RIGHT, 0},
            {3, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE, 4}, {4, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE, 1},
        };
        for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
            model.render_scale = steps[i].scale;
            (void)settle(ui, &state, &model);
            action = frame_with(ui, &state, &model, steps[i].event, steps[i].dir);
            CHECK(steps[i].want ? action.kind == NK_OVERLAY_ACT_SET_RENDER_SCALE && action.value == steps[i].want
                                : action.kind == NK_OVERLAY_ACT_NONE,
                  "a step names the scale it goes to, and there is none past 1x or 4x");
        }
    }
    model.render_scale_note = "Couldn't change it. Try a lower scale.";
    CHECK(frame_has_text(ui, &state, &model, "Couldn't change it. Try a lower scale.") &&
              !frame_has_text(ui, &state, &model, "Higher looks sharper"),
          "a refused change says what to do on the row");
    nk_ui_destroy(ui);
    /* The texture dump's row (ge_gpu.h): none in an authentic run (a zeroed model), a switch in an
       Enhanced or Ace run, and the reason a start was refused in place of its description. */
    ui = overlay_ui(1280, 800, 1.0f);
    if (ui == NULL) return;
    model = base_model(1280.0f, 800.0f);
    memset(&state, 0, sizeof(state));
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    state.screen = NK_OVERLAY_SCREEN_SETTINGS;
    CHECK(!frame_has_text(ui, &state, &model, "Dump textures"),
          "an authentic run has no texture dump row");
    model.texdump = 1;
    CHECK(frame_has_text(ui, &state, &model, "Dump textures") &&
              frame_has_text(ui, &state, &model, "Saves the textures the game draws"),
          "an Enhanced run offers the texture dump");
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_TEXDUMP, "down from the HUD row reaches the dump row");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_TEXDUMP && action.value == 1,
          "Confirm starts the dump");
    model.texdump = 2;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_TEXDUMP && action.value == 0, "left stops it");
    model.texdump = 1;
    model.texdump_note = "Not started: the dump folder could not be made.";
    CHECK(frame_has_text(ui, &state, &model, "Not started: the dump folder could not be made.") &&
              !frame_has_text(ui, &state, &model, "Saves the textures the game draws"),
          "a refused start says why on the row");
    /* On: the files saved; a stop of the whole dump (budget, file limit, a failed write) says why;
       addresses that change every frame are counted. Off again, the plain description. */
    model.texdump_note = NULL;
    model.texdump = 2;
    model.texdump_saved = 540u;
    {
        char saving[160];
        (void)snprintf(saving, sizeof(saving), NK_UI_EN_OVERLAY_SETTINGS_TEXDUMP_SAVING, 540ull,
                       NK_UI_EN_OVERLAY_SETTINGS_TEXDUMP_FILES);
        CHECK(frame_has_text(ui, &state, &model, saving),
              "the row counts the files saved while the dump is on");
    }
    model.texdump_saved = 1u;
    CHECK(frame_has_text(ui, &state, &model, "On: 1 file saved"), "one file is a file");
    model.texdump_saved = 540u;
    model.texdump_changing = 2u;
    CHECK(frame_has_text(ui, &state, &model, "540 files saved. Stopped for 2 textures that change every frame."),
          "the row says it stopped saving textures that change every frame");
    {
        static const char *const stops[] = { "the run's dump budget is used up",
                                             "the run's file limit is reached",
                                             "a file could not be written" };
        for (size_t i = 0; i < sizeof(stops) / sizeof(stops[0]); ++i) {
            char want[160];
            model.texdump_stopped = stops[i];
            snprintf(want, sizeof want, "Stopped: %s. 540 files saved.", stops[i]);
            CHECK(frame_has_text(ui, &state, &model, want), "a stopped dump says why on the row");
        }
    }
    model.texdump = 1;
    CHECK(frame_has_text(ui, &state, &model, "Saves the textures the game draws") &&
              !frame_has_text(ui, &state, &model, "Stopped:"),
          "off, the row shows its plain description");
    nk_ui_destroy(ui);
    /* Both at every window size. */
    {
        static const struct { int w; int h; float scale; } sizes[] = {
            {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}
        };
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            NkUi *fit = overlay_ui(sizes[s].w, sizes[s].h, sizes[s].scale);
            NkOverlayModel full = base_model((float)sizes[s].w / sizes[s].scale,
                                             (float)sizes[s].h / sizes[s].scale);
            if (fit == NULL) continue;
            full.ace_caption = "Enhanced: 16x filtering \xC2\xB7 crisp keyboard \xC2\xB7 speed readout";
            full.ace_readout = 2;
            for (int screen = NK_OVERLAY_SCREEN_MENU; screen <= NK_OVERLAY_SCREEN_SETTINGS; ++screen) {
                NkOverlayState st;
                const NkUiDrawList *list;
                bool inside = true;
                memset(&st, 0, sizeof(st));
                nk_overlay_open(&st, NK_OVERLAY_OPEN_USER);
                st.screen = (NkOverlayScreen)screen;
                nk_ui_begin(fit, 0.0);
                (void)nk_overlay_frame(fit, &st, &full);
                list = nk_ui_end(fit);
                for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                    const NkUiDrawCmd *cmd = &list->cmd[i];
                    if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END)
                        continue;
                    if (cmd->bounds[0] < 0 || cmd->bounds[1] < 0 || cmd->bounds[2] > sizes[s].w ||
                        cmd->bounds[3] > sizes[s].h) {
                        inside = false;
                    }
                }
                CHECK(list != NULL && inside, "the Ace caption and readout row fit every window");
            }
            nk_ui_destroy(fit);
        }
    }
}

/* The display rows (#2002): Fullscreen and Frame pacing, offered only when the host fills
   them in (a zeroed model keeps the page as it was). Fullscreen leads and takes the first
   focus; both are driven from the keyboard or a controller alone; the page with every row
   fits every window. */
static void test_display_rows(void) {
    const NkUiTheme *theme = nk_ui_theme_n1();
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    memset(&state, 0, sizeof(state));
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    state.screen = NK_OVERLAY_SCREEN_SETTINGS;
    CHECK(!frame_has_text(ui, &state, &model, "Fullscreen"),
          "a host that cannot change the window's mode gets no Fullscreen row");
    CHECK(!frame_has_text(ui, &state, &model, "Frame pacing"),
          "a cap that is neither choice gets no Frame pacing row");
    model.fullscreen = 1;
    model.pacing = 1 + NK_OVERLAY_PACING_PSP;
    CHECK(frame_has_text(ui, &state, &model, "Fullscreen"), "the page offers Fullscreen");
    CHECK(frame_has_text(ui, &state, &model, "Frame pacing"), "the page offers Frame pacing");
    CHECK(frame_has_text(ui, &state, &model, "PSP timing") &&
          frame_has_text(ui, &state, &model, "No extra cap"),
          "Frame pacing names the launcher's two choices");
    nk_ui_destroy(ui);

    /* As a person gets there: the menu, then SETTINGS. */
    ui = overlay_ui(1280, 800, 1.0f);
    if (ui == NULL) return;
    memset(&state, 0, sizeof(state));
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(state.screen == NK_OVERLAY_SCREEN_SETTINGS, "SETTINGS opens the settings page");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_FULLSCREEN, "Fullscreen is the first row and the default focus");

    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_FULLSCREEN && action.value == 1,
          "Confirm on a windowed game asks for fullscreen");
    model.fullscreen = 2;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "right on a fullscreen game changes nothing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_FULLSCREEN && action.value == 0,
          "left puts the game back in its window");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_FULLSCREEN, "left keeps focus on the Fullscreen row");

    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_SCALING, "down from Fullscreen reaches Game scaling");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_PACING, "down from Game scaling reaches Frame pacing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "left on PSP timing changes nothing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_PACING && action.value == NK_OVERLAY_PACING_UNCAPPED,
          "right on PSP timing selects No extra cap");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_PACING, "right keeps focus on the Frame pacing row");
    model.pacing = 1 + NK_OVERLAY_PACING_UNCAPPED;
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "right on No extra cap changes nothing");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_PACING && action.value == NK_OVERLAY_PACING_PSP,
          "Confirm on No extra cap wraps to PSP timing");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_SET_PACING && action.value == NK_OVERLAY_PACING_PSP,
          "left on No extra cap selects PSP timing");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_HUD, "down from Frame pacing reaches the HUD row");
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "Back from the display rows returns to the menu");
    nk_ui_destroy(ui);

    {
        static const struct { int w; int h; float scale; bool running; } sizes[] = {
            {960, 600, 1.0f, false}, {1280, 800, 1.0f, false}, {1920, 1200, 1.5f, false},
            {960, 600, 1.0f, true}, {1280, 800, 1.0f, true}, {1920, 1200, 1.5f, true}
        };
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
            NkUi *fit = overlay_ui(sizes[s].w, sizes[s].h, sizes[s].scale);
            NkOverlayModel full = base_model((float)sizes[s].w / sizes[s].scale,
                                             (float)sizes[s].h / sizes[s].scale);
            NkOverlayState st;
            const NkUiDrawList *list;
            bool inside = true;
            bool clear = true;
            bool found_card = false;
            int bar_top = sizes[s].h - (int)(NK_UI_PROMPT_BAR_HEIGHT * sizes[s].scale + 0.5f);
            int edge = (int)(NK_UI_SAFE_AREA_MIN * sizes[s].scale + 0.5f);
            if (fit == NULL) continue;
            full.running = sizes[s].running;   /* the same rows in a room (#5853) */
            full.fullscreen = 2;
            full.pacing = 1 + NK_OVERLAY_PACING_UNCAPPED;
            full.render_scale = 4;
            full.render_scale_saved = true;
            full.ace_readout = 2;
            full.texdump = 2;
            /* The longest description the row can show while on. */
            full.texdump_saved = 1000000u;
            full.texdump_stopped = "the run's dump budget is used up";
            memset(&st, 0, sizeof(st));
            nk_overlay_open(&st, NK_OVERLAY_OPEN_USER);
            st.screen = NK_OVERLAY_SCREEN_SETTINGS;
            nk_ui_begin(fit, 0.0);
            (void)nk_overlay_frame(fit, &st, &full);
            list = nk_ui_end(fit);
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END)
                    continue;
                if (cmd->bounds[0] < 0 || cmd->bounds[1] < 0 || cmd->bounds[2] > sizes[s].w ||
                    cmd->bounds[3] > sizes[s].h) {
                    inside = false;
                }
                /* The card (the one strong-edged border, as test_fits_every_window finds it)
                   stays inside the safe area and above the prompt bar. */
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > sizes[s].w / 4) {
                    found_card = true;
                    if (cmd->bounds[0] < edge || cmd->bounds[1] < edge ||
                        cmd->bounds[2] > sizes[s].w - edge || cmd->bounds[3] > bar_top) {
                        clear = false;
                    }
                }
            }
            if (!inside || !found_card || !clear)
                fprintf(stderr, "  Settings with every row at %dx%d: inside=%d card=%d clear=%d\n",
                        sizes[s].w, sizes[s].h, inside, found_card, clear);
            CHECK(list != NULL && inside, "every Settings row fits every window");
            CHECK(found_card && clear,
                  "the Settings card with every row stays clear of the edges and the prompt bar");
            /* The card scrolls when its rows do not fit, so fitting the card is not enough: the
               last row, Dump textures, is drawn whole, uncut by the card's scroll and above the
               prompt bar, as the page opens. */
            {
                /* overlay_quick.c part_id(5, 1) and (5, 2): the row's label and description. */
                const NkUiId dump_label = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x002100u + 5u * 0x40u + 1u);
                const NkUiId dump_text = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x002100u + 5u * 0x40u + 2u);
                CHECK(list != NULL && list_shows_whole(list, dump_label, edge, bar_top) &&
                          list_shows_whole(list, dump_text, edge, bar_top),
                      "the Dump textures row is shown whole on every window as the Settings page opens");
            }
            nk_ui_destroy(fit);
        }
    }
    {
        /* A window too low for every row, at 150%: the page scrolls, and the row that has the focus is
           whole, its longest description too, over a paused game and over a running one. */
        static const char refused[] = NK_UI_EN_OVERLAY_SETTINGS_RENDER_SCALE_FAILED;
        for (int round = 0; round < 4; ++round) {
            const float scale = 1.5f;
            const int w = 1280, h = 720;
            const int edge = (int)(NK_UI_SAFE_AREA_MIN * scale + 0.5f);
            const int bar_top = h - (int)(NK_UI_PROMPT_BAR_HEIGHT * scale + 0.5f);
            const bool dump = round >= 2;
            const NkUiId focus = dump ? NK_OVERLAY_ID_TEXDUMP : NK_OVERLAY_ID_RENDER_SCALE;
            /* overlay_quick.c part_id(row, 1) and (row, 2): the row's label and description. */
            const NkUiId label = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x002100u + (dump ? 5u : 6u) * 0x40u + 1u);
            NkUi *low = overlay_ui(w, h, scale);
            NkOverlayModel full = base_model((float)w / scale, (float)h / scale);
            NkOverlayState st;
            const NkUiDrawList *list = NULL;
            if (low == NULL) continue;
            full.running = round % 2 != 0;
            full.fullscreen = full.pacing = full.ace_readout = full.texdump = 2;
            full.render_scale = 4;
            full.render_scale_saved = true;
            full.render_scale_note = full.running ? refused : NULL;
            full.texdump_saved = 1000000u;
            full.texdump_stopped = "the run's dump budget is used up";
            memset(&st, 0, sizeof(st));
            nk_overlay_open(&st, NK_OVERLAY_OPEN_USER);
            nk_overlay_go(&st, NK_OVERLAY_SCREEN_SETTINGS, focus);
            for (int frame = 0; frame < 6; ++frame) {
                nk_ui_begin(low, (double)frame);
                (void)nk_overlay_frame(low, &st, &full);
                list = nk_ui_end(low);
            }
            CHECK(list != NULL && nk_ui_focused(low) == focus &&
                      list_shows_whole(list, label, edge, bar_top) &&
                      list_shows_whole(list, label + 1u, edge, bar_top),
                  "the row with the focus is whole in a low window at 150%");
            CHECK(dump || frame_has_text(low, &st, &full, full.running ? refused : "Saved for this game."),
                  "its description is not cut");
            nk_ui_destroy(low);
        }
    }
}

static void test_controls(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
    CHECK(frame_has_text(ui, &state, &model, "\"Right shoulder\""),
          "the controls page lists the bindings it is given");
    CHECK(frame_has_text(ui, &state, &model, "\"\xE2\x80\x94\""),
          "an unbound control shows a dash");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_CONTROLS_BACK, "BACK is the controls page's focus");
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "Back on controls returns to the menu");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_CONTROLS, "the menu comes back focused on CONTROLS");
    model.control_count = 0u;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
    CHECK(frame_has_text(ui, &state, &model, "No controls are mapped"),
          "an empty map says so instead of drawing an empty table");
    nk_ui_destroy(ui);
}

/* The union of element `id`'s draw commands of `kind` in `list`. */
static bool list_union(const NkUiDrawList *list, NkUiId id, int kind, int out[4]) {
    bool found = false;
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id != id || (int)cmd->kind != kind) continue;
        if (!found) {
            for (int k = 0; k < 4; ++k) out[k] = cmd->bounds[k];
        } else {
            if (cmd->bounds[0] < out[0]) out[0] = cmd->bounds[0];
            if (cmd->bounds[1] < out[1]) out[1] = cmd->bounds[1];
            if (cmd->bounds[2] > out[2]) out[2] = cmd->bounds[2];
            if (cmd->bounds[3] > out[3]) out[3] = cmd->bounds[3];
        }
        found = true;
    }
    return found;
}

/* A remapped profile's long bindings stay in their cells: the keyboard and controller
   text of every row goes on in the next line, whole, and never runs into the
   next column or past the card, in the one-table layout and in the two tables a short
   window splits the list into. */
static void test_controls_long_bindings_fit_their_cells(void) {
    static const char *const keyboard = "Right Ctrl / Left Click / Left Arrow / Down Arrow / "
                                        "Right Alt / Page Down / Backspace / Up Arrow";
    static const char *const controller = "Left paddle 1 / Left paddle 2 / Right shoulder / "
                                          "Left shoulder / Right stick press";
    static NkOverlayControlRow rows[10];
    char what[192];
    static const int sizes[2][2] = {{1280, 800}, {960, 600}};
    const NkUiId table = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x003010u);
    const NkUiId card_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x000003u);
    for (size_t r = 0; r < 10u; ++r) {
        rows[r].psp = k_controls[r].psp;
        rows[r].keyboard = keyboard;
        rows[r].controller = controller;
    }
    for (int s = 0; s < 2; ++s) {
        NkUi *ui = overlay_ui(sizes[s][0], sizes[s][1], 1.0f);
        NkOverlayModel model = base_model((float)sizes[s][0], (float)sizes[s][1]);
        NkOverlayState state;
        const NkUiDrawList *list;
        static char dump[TEXT_DUMP_CAP];
        bool split = s == 1;
        size_t first = split ? 5u : 10u;
        int card[4] = {0, 0, 0, 0}; /* stays zero if the card is missing; that CHECK fails */
        if (ui == NULL) return;
        model.controls = rows;
        model.control_count = 10u;
        nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
        (void)settle(ui, &state, &model);
        nk_ui_begin(ui, 0.0);
        (void)nk_overlay_frame(ui, &state, &model);
        list = nk_ui_end(ui);
        snprintf(what, sizeof what, "%dx%d: the controls card is drawn", sizes[s][0], sizes[s][1]);
        CHECK(list_union(list, card_id, NK_UI_DRAW_RECTANGLE, card), what);
        for (size_t t = 0; t < (split ? 2u : 1u); ++t) {
            const NkUiId base = (NkUiId)(table + (NkUiId)t * 0x100u);
            size_t count = t == 0u ? first : 10u - first;
            for (size_t i = 1u; i <= count; ++i) {
                const NkUiId row_id = (NkUiId)(base + 1u + (NkUiId)i * 8u);
                int keys[4];
                int pad[4];
                int edge = card[2] - (int)NK_UI_DIALOG_PAD_RIGHT;
                int next[4];
                bool have = list_union(list, (NkUiId)(row_id + 5u), NK_UI_DRAW_TEXT, keys) &&
                            list_union(list, (NkUiId)(row_id + 6u), NK_UI_DRAW_TEXT, pad);
                snprintf(what, sizeof what, "%dx%d table %zu row %zu: both binding cells are drawn",
                         sizes[s][0], sizes[s][1], t, i);
                CHECK(have, what);
                if (!have) continue;
                if (split && t == 0u &&
                    list_union(list, (NkUiId)(table + 0x100u + 1u + (NkUiId)i * 8u + 4u),
                               NK_UI_DRAW_TEXT, next)) {
                    edge = next[0];
                }
                snprintf(what, sizeof what, "%dx%d table %zu row %zu: the keyboard text (right %d) "
                         "stays left of the controller column (left %d)", sizes[s][0], sizes[s][1],
                         t, i, keys[2], pad[0]);
                CHECK(keys[2] <= pad[0], what);
                snprintf(what, sizeof what, "%dx%d table %zu row %zu: the controller text (right %d) "
                         "stays inside its table (edge %d)", sizes[s][0], sizes[s][1], t, i, pad[2], edge);
                CHECK(pad[2] <= edge, what);
            }
        }
        (void)nk_ui_dump(ui, dump, sizeof(dump));
        snprintf(what, sizeof what, "%dx%d: a binding too long for one line is there to its end",
                 sizes[s][0], sizes[s][1]);
        CHECK(strstr(dump, "Right Ctrl") != NULL && strstr(dump, "\xE2\x80\xA6") == NULL &&
                  strstr(dump, "Arrow\"") != NULL && strstr(dump, "press\"") != NULL, what);
        nk_ui_destroy(ui);
    }
}

static void test_quit(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_ui_focus(ui, NK_OVERLAY_ID_QUIT);
    (void)settle(ui, &state, &model);
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_QUIT,
          "QUIT TO LIBRARY asks first");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_QUIT_STAY,
          "the quit dialog starts on KEEP PLAYING, never on the destructive action");
    CHECK(frame_has_text(ui, &state, &model, "Quit Synthetic Showcase Scene?"),
          "the quit dialog names the game");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "KEEP PLAYING resumes");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_QUIT_CONFIRM, "right reaches QUIT TO LIBRARY");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_QUIT,
          "a press in the question's first second does not quit: what is not saved is lost");
    g_frame_now_s = 1.5;
    (void)settle(ui, &state, &model);
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_QUIT, "confirming quits");
    g_frame_now_s = 0.0;
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "Back on the quit dialog keeps the game paused, on the menu");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_QUIT, "the menu comes back focused on QUIT");

    /* While the game saves, the dialog offers no way to quit. */
    model.saving = true;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_QUIT, 0u);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_QUIT_CONFIRM),
          "no quit button while the game is saving");
    CHECK(frame_has_text(ui, &state, &model, "The game is saving"), "the saving dialog says why");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME, "the saving dialog starts on RESUME");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "RESUME lets the save finish");
    for (int i = 0; i < 4; ++i) {
        action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
        CHECK(action.kind != NK_OVERLAY_ACT_QUIT, "nothing on the saving dialog quits");
        action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
        CHECK(action.kind != NK_OVERLAY_ACT_QUIT, "nothing on the saving dialog quits");
        if (state.screen != NK_OVERLAY_SCREEN_QUIT) break;
    }
    nk_ui_destroy(ui);
}

/* #3404: "Mark a problem here" asks what went wrong and hands the host one mark of that kind.
   The page says "marked" only once the host wrote it. */
static void test_mark_a_problem(void) {
    for (int kind = 0; kind < NK_OVERLAY_MARK_COUNT; ++kind) {
        for (int written = 0; written < 2; ++written) {
            NkUi *ui = overlay_ui(1280, 800, 1.0f);
            NkOverlayModel model = base_model(1280.0f, 800.0f);
            NkOverlayState state;
            NkOverlayAction action;
            int marks = 0;
            if (ui == NULL) return;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_MARK),
                  "no report can list a mark: the menu has no entry for one");
            model.can_mark = true;
            nk_ui_focus(ui, NK_OVERLAY_ID_MARK);
            (void)settle(ui, &state, &model);
            CHECK(frame_has_text(ui, &state, &model, "MARK A PROBLEM HERE"), "the menu offers a mark");
            action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MARK,
                  "the entry asks what went wrong first");
            (void)settle(ui, &state, &model);
            CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_MARK_KIND, "the page starts on its first choice");
            if (kind & 1) (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
            if (kind & 2) (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
            CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_MARK_KIND + (NkUiId)kind,
                  "the directions reach every choice");
            action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            CHECK(action.kind == NK_OVERLAY_ACT_MARK_PROBLEM && action.value == kind,
                  "a choice asks the host for a mark of its kind");
            model.mark_written = written != 0;
            for (int i = 0; i < 4; ++i) {
                if (frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE).kind == NK_OVERLAY_ACT_MARK_PROBLEM)
                    ++marks;
            }
            CHECK(marks == 0, "one choice is one mark");
            CHECK(frame_has_text(ui, &state, &model, "This moment is marked") == (written != 0) &&
                      frame_has_text(ui, &state, &model, "This moment isn't marked") == (written == 0),
                  "the page says what the host did");
            CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_MARK_RESUME, "RESUME has the focus then");
            action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "and resumes");
            action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
            CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
                  "Back keeps the game paused, on the menu");
            (void)settle(ui, &state, &model);
            CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_MARK, "the menu comes back focused on the entry");
            (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
            CHECK(frame_has_text(ui, &state, &model, "What went wrong?"), "a second mark asks again");
            model.can_mark = false;
            (void)frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
            CHECK(state.screen == NK_OVERLAY_SCREEN_MENU, "the page is never up without its entry");
            nk_ui_destroy(ui);
        }
    }
}

static void test_pad_lost(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    model.pad_connected = false;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_PAD_LOST);
    CHECK(state.screen == NK_OVERLAY_SCREEN_PAD_LOST, "a lost controller opens its dialog");
    CHECK(frame_has_text(ui, &state, &model, "CONTROLLER DISCONNECTED"),
          "the dialog says the controller went away");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_PAD_RESUME, "the dialog starts on RESUME");
    model.pad_connected = true;
    CHECK(frame_has_text(ui, &state, &model, "CONTROLLER CONNECTED"),
          "a reconnected controller changes the dialog");
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "Back keeps the game paused: it goes to the menu");
    nk_overlay_open(&state, NK_OVERLAY_OPEN_PAD_LOST);
    (void)settle(ui, &state, &model);
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "RESUME on the dialog resumes");
    action = frame_with(ui, &state, &model, NK_UI_EV_MENU, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "F1 or Start resumes from the dialog too");
    nk_ui_destroy(ui);
}

/* The colour of the first command that fills the whole w x h window, 0 for none. */
static uint32_t whole_window_fill(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model, int w,
                                  int h) {
    const NkUiDrawList *list;
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    list = nk_ui_end(ui);
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->kind == NK_UI_DRAW_RECTANGLE && cmd->bounds[0] <= 0 && cmd->bounds[1] <= 0 &&
            cmd->bounds[2] >= w && cmd->bounds[3] >= h) {
            return cmd->rgba_pm;
        }
    }
    return 0u;
}

/* Host policy from #6066. Each call samples sr_net_rooms_over on the menu's clock. */
static void test_rooms_over(void) {
    uint64_t deadline = 0;
    CHECK(nk_overlay_rooms_over(&deadline, true, 0), "offline play can pause at once");
    CHECK(!nk_overlay_rooms_over(&deadline, false, 0), "the menu opens over a running game");
    CHECK(!nk_overlay_rooms_over(&deadline, true, 1000000000ull), "Term leaves the menu running");
    CHECK(!nk_overlay_rooms_over(&deadline, false, 1300000000ull), "Init after 0.3 s cancels the pause");
    CHECK(!nk_overlay_rooms_over(&deadline, false, 3100000000ull), "the next room keeps running");
    CHECK(!nk_overlay_rooms_over(&deadline, true, 4000000000ull) &&
          !nk_overlay_rooms_over(&deadline, true, 5999000000ull) &&
          nk_overlay_rooms_over(&deadline, true, 6000000000ull), "Term alone allows a pause after two seconds");
}

/* In a room the game goes on behind the menu (#5853): no page says it is paused, each lays the
   scrim over the moving picture itself, and the VRAM viewer, which needs a paused game, is off with
   the reason. The paused pages keep their words and their lists (the goldens). */
static void test_running_game(void) {
    static const NkOverlayScreen screens[] = {
        NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_SCREEN_CONTROLS,
        NK_OVERLAY_SCREEN_QUIT, NK_OVERLAY_SCREEN_PAD_LOST, NK_OVERLAY_SCREEN_PROFILE,
        /* Mark a problem: the question, and its answer with the mark written and not. */
        NK_OVERLAY_SCREEN_MARK, NK_OVERLAY_SCREEN_MARK
    };
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayVram vram = synthetic_vram();
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    model.developer = true;
    model.vram = &vram;
    for (size_t i = 0; i < sizeof(screens) / sizeof(screens[0]); ++i) {
        for (int variant = 0; variant < 2; ++variant) {
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            state.screen = screens[i];
            state.marked = i + 1u == sizeof(screens) / sizeof(screens[0]);
            model.can_mark = true;
            model.mark_written = variant != 0;
            model.saving = model.pad_connected = variant != 0;
            model.title_name = variant != 0 ? "Synthetic Showcase Scene" : NULL;
            model.running = false;
            CHECK(whole_window_fill(ui, &state, &model, 1280, 800) == 0u,
                  "a paused page leaves the scrim to the presenter");
            model.running = true;
            CHECK(whole_window_fill(ui, &state, &model, 1280, 800) != 0u,
                  "a page over a running game draws the scrim");
            CHECK(!frame_has_text(ui, &state, &model, "PAUSE") &&
                      !frame_has_text(ui, &state, &model, "ause") &&
                      !frame_has_text(ui, &state, &model, "RESUME") &&
                      !frame_has_text(ui, &state, &model, "Resume"),
                  "no page over a running game speaks of a pause");
            CHECK(screens[i] == NK_OVERLAY_SCREEN_QUIT ||
                      frame_has_text(ui, &state, &model, "GAME STILL RUNNING"),
                  "the page says that the game runs");
        }
    }
    model.saving = false;
    model.pad_connected = true;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    CHECK(frame_has_text(ui, &state, &model, NK_UI_EN_OVERLAY_MENU_HINT_RUNNING), "the menu says why");
    CHECK(frame_has_text(ui, &state, &model, "NOT IN A ROOM"), "the VRAM viewer's entry says why it is off");
    (void)settle(ui, &state, &model);
    nk_ui_focus(ui, NK_OVERLAY_ID_VRAM);
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(state.screen == NK_OVERLAY_SCREEN_MENU, "the VRAM viewer does not open over a running game");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_VRAM_SOURCE) &&
              state.screen == NK_OVERLAY_SCREEN_MENU,
          "the VRAM page is not drawn over a running game");
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME, "the menu starts on BACK TO GAME");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_RESUME, "BACK TO GAME closes the menu");
    nk_ui_destroy(ui);
}

/* The bounds of the first command of `kind` that `id` drew this frame; false when none did. */
static bool frame_bounds(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model, NkUiId id,
                         int kind, int out[4]) {
    const NkUiDrawList *list;
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    list = nk_ui_end(ui);
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id != id || (int)cmd->kind != kind) continue;
        for (int k = 0; k < 4; ++k) out[k] = (int)cmd->bounds[k];
        return true;
    }
    return false;
}

/* Element `id`'s fill and text in `list`, drawn whole: each clip is its bounds
   (no scroll container or window edge cuts it), between top and bottom. Its
   borders are not counted: a focused control's ring is drawn outside it. */
static bool list_shows_whole(const NkUiDrawList *list, NkUiId id, int top, int bottom) {
    bool found = false;
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id != id ||
            (cmd->kind != NK_UI_DRAW_RECTANGLE && cmd->kind != NK_UI_DRAW_TEXT)) {
            continue;
        }
        if (cmd->clip[0] != cmd->bounds[0] || cmd->clip[1] != cmd->bounds[1] ||
            cmd->clip[2] != cmd->bounds[2] || cmd->clip[3] != cmd->bounds[3] ||
            cmd->bounds[1] < top || cmd->bounds[3] > bottom) {
            return false;
        }
        found = true;
    }
    return found;
}

/* The pause menu in the default game window (960 x 544) and at the PSP's own
   480 x 272. The menu used to keep its 1280 x 800 spacing there: taller than the
   window, its card was centred past both edges, so the game's name was cut at
   the top, Quit to library at the bottom, and the card covered the prompt bar.
   Now its spacing and buttons follow the window: at 960 x 544 every entry shows
   whole with no scrolling, developer entries included; at 480 x 272 the card
   stops above the prompt bar and scrolls, with RESUME shown and focused and
   each entry brought into view as focus reaches it. */
static void test_menu_fits_small_windows(void) {
    static const struct { int w; int h; bool all_whole; } sizes[] = {
        {960, 544, true}, {480, 272, false}
    };
    static const NkUiId entries[] = {
        NK_OVERLAY_ID_RESUME, NK_OVERLAY_ID_SETTINGS, NK_OVERLAY_ID_CONTROLS, NK_OVERLAY_ID_MARK,
        NK_OVERLAY_ID_VRAM, NK_OVERLAY_ID_PROFILE, NK_OVERLAY_ID_QUIT
    };
    const NkUiId title_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x001002u);  /* MENU_ID_TITLE */
    const NkUiId prompts_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x000004u); /* OVERLAY_ID_PROMPTS */
    const NkUiTheme *theme = nk_ui_theme_n1();
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        for (int developer = 0; developer < 2; ++developer) {
            NkUi *ui = overlay_ui(sizes[s].w, sizes[s].h, 1.0f);
            NkOverlayModel model = base_model((float)sizes[s].w, (float)sizes[s].h);
            NkOverlayState state;
            const NkUiDrawList *list;
            int bar_top = sizes[s].h - (int)NK_UI_PROMPT_BAR_HEIGHT;
            int edge = (int)NK_UI_SAFE_AREA_MIN;
            int card_top = -1;
            int card_bottom = -1;
            bool inside = true;
            char label[128];
            if (ui == NULL) continue;
            model.title_name = "Synthetic Showcase Scene: A Rather Long Name for the Pause Card";
            model.ace_caption = "Enhanced: 16x filtering \xC2\xB7 crisp keyboard";
            model.developer = developer != 0;
            model.can_mark = true;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            (void)settle(ui, &state, &model);
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_SCISSOR_START ||
                    cmd->kind == NK_UI_DRAW_SCISSOR_END) {
                    continue;
                }
                if (cmd->clip[0] < 0 || cmd->clip[1] < 0 || cmd->clip[2] > sizes[s].w ||
                    cmd->clip[3] > sizes[s].h) {
                    inside = false;
                }
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > sizes[s].w / 4) {
                    /* Its edges, as shown: the card spans the highest to the lowest (the
                       entries' own borders are inside it, cut by its scroll clip). */
                    if (card_top < 0 || cmd->clip[1] < card_top) card_top = cmd->clip[1];
                    if (cmd->clip[3] > card_bottom) card_bottom = cmd->clip[3];
                }
            }
            (void)snprintf(label, sizeof(label), "pause menu at %dx%d%s", sizes[s].w,
                           sizes[s].h, developer ? " in developer mode" : "");
            if (card_top >= 0) {
                fprintf(stderr, "  %s: card %d..%d, prompt bar at %d\n", label, card_top,
                        card_bottom, bar_top);
            }
            CHECK(list != NULL && inside, label);
            CHECK(card_top >= edge && card_bottom >= 0 && card_bottom <= bar_top,
                  "the pause card stays inside the window and above the prompt bar");
            CHECK(list_shows_whole(list, title_id, card_top, card_bottom),
                  "the game's name shows whole at the top of the pause card");
            CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME &&
                      list_shows_whole(list, NK_OVERLAY_ID_RESUME, card_top, card_bottom),
                  "RESUME shows whole and has the focus in a small game window");
            CHECK(list_shows_whole(list, prompts_id, bar_top, sizes[s].h),
                  "the prompt bar shows whole under the pause card");
            for (size_t e = 0u; e < sizeof(entries) / sizeof(entries[0]); ++e) {
                bool listed = developer || (entries[e] != NK_OVERLAY_ID_VRAM &&
                                            entries[e] != NK_OVERLAY_ID_PROFILE);
                if (!listed) continue;
                if (sizes[s].all_whole) {
                    CHECK(list_shows_whole(list, entries[e], card_top, card_bottom),
                          "every pause entry shows whole at 960 x 544 with no scrolling");
                } else if (entries[e] != NK_OVERLAY_ID_RESUME) {
                    const NkUiDrawList *moved;
                    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
                    nk_ui_begin(ui, 0.0);
                    (void)nk_overlay_frame(ui, &state, &model);
                    moved = nk_ui_end(ui);
                    CHECK(nk_ui_focused(ui) == entries[e] &&
                              list_shows_whole(moved, entries[e], card_top, card_bottom),
                          "at 480 x 272 each pause entry scrolls into view as focus reaches it");
                }
            }
            nk_ui_destroy(ui);
        }
    }
}

/* The pause menu at every game-window height from the PSP's 272 to 800 (every 8 px, 960
   wide, with and without the developer entries): the card stays above the prompt bar with
   the game's name and RESUME whole and RESUME focused, and a card with nothing to scroll
   shows every entry whole. A drift between the menu's height estimate and the dialog's
   real spacing shows here as a cut entry. */
static void test_menu_height_sweep(void) {
    static const NkUiId entries[] = {
        NK_OVERLAY_ID_RESUME, NK_OVERLAY_ID_SETTINGS, NK_OVERLAY_ID_CONTROLS, NK_OVERLAY_ID_MARK,
        NK_OVERLAY_ID_VRAM, NK_OVERLAY_ID_PROFILE, NK_OVERLAY_ID_QUIT
    };
    const NkUiId title_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x001002u); /* MENU_ID_TITLE */
    const NkUiId card_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x000003u);  /* OVERLAY_ID_CARD */
    const NkUiTheme *theme = nk_ui_theme_n1();
    /* A taller window never scrolls a menu that a lower one showed whole: the menu goes from its
       compact card to the full one only where the full one fits, every entry counted. */
    bool shown_whole[2] = {false, false};
    for (int height = 272; height <= 800; height += 8) {
        for (int developer = 0; developer < 2; ++developer) {
            NkUi *ui = overlay_ui(960, height, 1.0f);
            NkOverlayModel model = base_model(960.0f, (float)height);
            NkOverlayState state;
            NkUiScrollState scroll;
            const NkUiDrawList *list;
            int bar_top = height - (int)NK_UI_PROMPT_BAR_HEIGHT;
            int card_top = -1;
            int card_bottom = -1;
            bool scrolls;
            bool ok = true;
            if (ui == NULL) continue;
            model.title_name = "Synthetic Showcase Scene: A Rather Long Name for the Pause Card";
            model.ace_caption = "Enhanced: 16x filtering \xC2\xB7 crisp keyboard";
            model.developer = developer != 0;
            model.can_mark = true;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            (void)settle(ui, &state, &model);
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > 240) {
                    if (card_top < 0 || cmd->clip[1] < card_top) card_top = cmd->clip[1];
                    if (cmd->clip[3] > card_bottom) card_bottom = cmd->clip[3];
                }
            }
            scrolls = nk_ui_scroll_state(ui, card_id, &scroll) && scroll.max_offset > 0.0f;
            ok = list != NULL && card_top >= (int)NK_UI_SAFE_AREA_MIN && card_bottom <= bar_top &&
                 list_shows_whole(list, title_id, card_top, card_bottom) &&
                 nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME &&
                 list_shows_whole(list, NK_OVERLAY_ID_RESUME, card_top, card_bottom);
            for (size_t e = 0u; ok && !scrolls && e < sizeof(entries) / sizeof(entries[0]); ++e) {
                if (!developer && (entries[e] == NK_OVERLAY_ID_VRAM ||
                                   entries[e] == NK_OVERLAY_ID_PROFILE)) {
                    continue;
                }
                ok = list_shows_whole(list, entries[e], card_top, card_bottom);
            }
            if (!ok) {
                fprintf(stderr, "  pause menu at 960x%d%s: card %d..%d, bar %d, %s\n", height,
                        developer ? " (developer)" : "", card_top, card_bottom, bar_top,
                        scrolls ? "scrolls" : "does not scroll");
            }
            CHECK(ok, "the pause menu fits, or scrolls with RESUME shown, at every height");
            CHECK(!(scrolls && shown_whole[developer]), "a taller window keeps the whole menu in view");
            shown_whole[developer] = shown_whole[developer] || !scrolls;
            nk_ui_destroy(ui);
        }
    }
}

/* The pause caption of a run with every part on (ace_every_part_line, so a part added to ace.c's
   key table is in it), worded as gui.c words it; false when this build takes no such run. */
static bool every_part_caption(char *out, size_t cap) {
    char line[ACE_SPEC_MAX];
    char words[ACE_WORDS_MAX];
    size_t length = 0u;
    out[0] = '\0';
    if (ace_every_part_line(line, sizeof(line)) != 0u && ace_init_spec(line, NULL) == 1) {
        length = ace_feature_words(words, sizeof(words));
        if (length != 0u) (void)snprintf(out, cap, "%s: %s", ace_tier_name(), words);
    }
    (void)ace_init_spec("off", NULL);
    return length != 0u;
}

/* Whether `shown` is the list `all` shortened by the caption's rule: its first items, each
   whole, then "and N more" for the N it leaves out. */
static bool list_ends_counted(const char *shown, const char *all) {
    static const char join[] = " \xC2\xB7 ";
    const size_t join_length = sizeof(join) - 1u;
    const char *tail = NULL;
    size_t kept;
    int more = 0;
    int used = 0;
    int kept_items = 0;
    int items = 1;
    for (const char *s = shown; (s = strstr(s, "and ")) != NULL; ++s) tail = s;
    if (tail == NULL || sscanf(tail, "and %d more%n", &more, &used) != 1 || used == 0 ||
        tail[used] != '\0' || more < 1) {
        return false;
    }
    kept = (size_t)(tail - shown);
    if (kept != 0u) {
        if (kept < join_length || strncmp(tail - join_length, join, join_length) != 0) return false;
        kept -= join_length;
        if (strncmp(shown, all, kept) != 0 || strncmp(all + kept, join, join_length) != 0) return false;
        kept_items = 1;
    }
    for (const char *s = all; (s = strstr(s, join)) != NULL; s += join_length) {
        ++items;
        if (s < all + kept) ++kept_items;
    }
    return kept_items + more == items;
}

/* The caption's lines as the card draws them (MENU_ID_ACE_LINE + line), joined by single spaces
   with a no-break space read as a space; -1 when a line is cut by the card's clip or lies outside
   top..bottom, else how many lines there are. */
static int caption_lines(const NkUiDrawList *list, int top, int bottom, char *joined, size_t cap) {
    const NkUiId first = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x001040u); /* MENU_ID_ACE_LINE */
    size_t used = 0u;
    int lines = 0;
    joined[0] = '\0';
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        const NkUiTextRun *run;
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id < first || cmd->element_id >= first + 32u) {
            continue;
        }
        if (cmd->clip[0] != cmd->bounds[0] || cmd->clip[1] != cmd->bounds[1] ||
            cmd->clip[2] != cmd->bounds[2] || cmd->clip[3] != cmd->bounds[3] ||
            cmd->bounds[1] < top || cmd->bounds[3] > bottom) {
            return -1;
        }
        run = (const NkUiTextRun *)cmd->custom;
        if (lines != 0 && used + 1u < cap) joined[used++] = ' ';
        for (size_t k = 0u; k < run->length && used + 1u < cap; ++k) {
            if ((unsigned char)run->text[k] == 0xC2u && k + 1u < run->length &&
                (unsigned char)run->text[k + 1u] == 0xA0u) {
                joined[used++] = ' ';
                ++k;
            } else {
                joined[used++] = run->text[k];
            }
        }
        joined[used] = '\0';
        ++lines;
    }
    return lines;
}

/* The pause menu's caption with every part on. It used to be one line that ended in an
   ellipsis after the first few parts. At the capture sizes, the default game window, 720p and
   1080p it lists every part, whole items on each line, inside the card; at every game-window
   height from 272 to 800 it lists every part or, in a card too short, its first parts and
   "and N more", and the game's name and RESUME stay whole with RESUME focused. */
static void test_ace_caption_every_part(void) {
    static const struct { int w; int h; float scale; } sizes[] = {
        {1080, 2400, 3.0f}, {1800, 1900, 2.0f},
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {960, 544, 1.0f}, {960, 540, 1.0f},
        {1280, 720, 1.0f}, {1280, 720, 1.25f}, {1920, 1080, 1.0f}, {1920, 1080, 1.5f}
    };
    static char caption[ACE_WORDS_MAX + 40];
    static char joined[2 * sizeof(caption)];
    const NkUiId title_id = NK_UI_ID(NK_UI_ID_SCREEN_OVERLAY, 0x001002u); /* MENU_ID_TITLE */
    const NkUiTheme *theme = nk_ui_theme_n1();
    int counted = 0;
    CHECK(every_part_caption(caption, sizeof(caption)), "every part on is a run with words");
    if (caption[0] == '\0') return;
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]) + (800u - 272u) / 8u + 1u; ++s) {
        const bool sweep = s >= sizeof(sizes) / sizeof(sizes[0]);
        const int w = sweep ? 960 : sizes[s].w;
        const int h = sweep ? 272 + 8 * (int)(s - sizeof(sizes) / sizeof(sizes[0])) : sizes[s].h;
        const float scale = sweep ? 1.0f : sizes[s].scale;
        for (int developer = 0; developer < 2; ++developer) {
            NkUi *ui = overlay_ui(w, h, scale);
            NkOverlayModel model = base_model((float)w / scale, (float)h / scale);
            NkOverlayState state;
            const NkUiDrawList *list;
            int bar_top = h - (int)(NK_UI_PROMPT_BAR_HEIGHT * scale);
            int card_top = -1;
            int card_bottom = -1;
            int lines;
            bool inside = true;
            bool whole;
            if (ui == NULL) continue;
            model.title_name = "Synthetic Showcase Scene: A Rather Long Name for the Pause Card";
            model.ace_caption = caption;
            model.developer = developer != 0;
            model.can_mark = true;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            (void)settle(ui, &state, &model);
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END) continue;
                if (cmd->clip[0] < 0 || cmd->clip[1] < 0 || cmd->clip[2] > w || cmd->clip[3] > h) {
                    inside = false;
                }
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > (int)(240.0f * scale)) {
                    if (card_top < 0 || cmd->clip[1] < card_top) card_top = cmd->clip[1];
                    if (cmd->clip[3] > card_bottom) card_bottom = cmd->clip[3];
                }
            }
            lines = caption_lines(list, card_top, card_bottom, joined, sizeof(joined));
            whole = strcmp(joined, caption) == 0;
            if (!whole) ++counted;
            if (list == NULL || !inside || card_top < (int)NK_UI_SAFE_AREA_MIN || card_bottom > bar_top ||
                !list_shows_whole(list, title_id, card_top, card_bottom) ||
                nk_ui_focused(ui) != NK_OVERLAY_ID_RESUME ||
                !list_shows_whole(list, NK_OVERLAY_ID_RESUME, card_top, card_bottom) || lines < 1 ||
                strstr(joined, "\xE2\x80\xA6") != NULL ||
                !(whole || list_ends_counted(joined, caption)) || (!whole && !sweep) ||
                (!whole && h >= 544)) {
                fprintf(stderr, "  every part on at %dx%d@%.2f%s: card %d..%d, bar %d, %d line(s): \"%s\"\n",
                        w, h, (double)scale, developer ? " (developer)" : "", card_top, card_bottom,
                        bar_top, lines, joined);
                CHECK(false, "the pause caption lists every part, or counts the rest, with the game's "
                             "name and RESUME whole");
            }
            nk_ui_destroy(ui);
        }
    }
    CHECK(counted > 0, "no window was too short for every part, so the count was never drawn");
}

/* Every page at the design's three capture sizes: nothing drawn outside the window,
   nothing under the prompt bar but the bar, and the card clear of the edges. */
static void test_fits_every_window(void) {
    static const struct { int w; int h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}
    };
    const NkUiTheme *theme = nk_ui_theme_n1();
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        NkUi *ui = overlay_ui(sizes[s].w, sizes[s].h, sizes[s].scale);
        NkOverlayModel model = base_model((float)sizes[s].w / sizes[s].scale,
                                          (float)sizes[s].h / sizes[s].scale);
        int bar_top = sizes[s].h - (int)(NK_UI_PROMPT_BAR_HEIGHT * sizes[s].scale + 0.5f);
        int edge = (int)(NK_UI_SAFE_AREA_MIN * sizes[s].scale + 0.5f);
        if (ui == NULL) continue;
        model.can_mark = true;
        for (int page = 0; page < 2 * NK_OVERLAY_SCREEN_COUNT; ++page) {
            const int screen = page / 2, running = page % 2;
            NkOverlayState state;
            const NkUiDrawList *list;
            char label[96];
            bool inside = true;
            bool clear = true;
            bool found_card = false;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            state.screen = (NkOverlayScreen)screen;
            model.saving = screen == NK_OVERLAY_SCREEN_QUIT && s == 0u;
            model.running = running != 0;
            model.cheat_count = screen == NK_OVERLAY_SCREEN_CHEATS ? 2 : 0;
            model.cheat_info = cheat_row;
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            CHECK(list != NULL, "every page completes at every window size");
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END) {
                    continue;
                }
                if (cmd->bounds[0] < 0 || cmd->bounds[1] < 0 ||
                    cmd->bounds[2] > sizes[s].w || cmd->bounds[3] > sizes[s].h) {
                    inside = false;
                }
                /* The card: the one strong-edged border. */
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > sizes[s].w / 4) {
                    found_card = true;
                    if (cmd->bounds[0] < edge || cmd->bounds[1] < edge ||
                        cmd->bounds[2] > sizes[s].w - edge || cmd->bounds[3] > bar_top) {
                        clear = false;
                    }
                }
            }
            (void)snprintf(label, sizeof(label), "page %d at %dx%d", screen, sizes[s].w,
                           sizes[s].h);
            if (!inside) fprintf(stderr, "  %s draws outside the window\n", label);
            if (!found_card) fprintf(stderr, "  %s has no card\n", label);
            if (!clear) fprintf(stderr, "  %s card reaches an edge or the prompt bar\n", label);
            CHECK(inside && found_card && clear, "every page fits every supported window");
        }
        nk_ui_destroy(ui);
    }
}

/* ---- A 960 x 544 window at 100, 150 and 200 % (#6056) --------------------------------- */

#define READ_IDS_MAX 256u

typedef struct {
    NkUiId id[READ_IDS_MAX];
    bool shown[READ_IDS_MAX];
    size_t count;
} TextIds;

static const NkUiDrawList *draw_page(NkUi *ui, NkOverlayState *state, const NkOverlayModel *model,
                                     int type, NkUiNavDir dir) {
    if (type >= 0) push(ui, (NkUiEventType)type, dir);
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    return nk_ui_end(ui);
}

/* The lines of text on the page, by their elements; the prompt bar is not part of it. */
static void text_ids(const NkUiDrawList *list, int bar_top, TextIds *out) {
    memset(out, 0, sizeof(*out));
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        size_t at = 0u;
        if (cmd->kind != NK_UI_DRAW_TEXT || cmd->bounds[1] >= bar_top) continue;
        while (at < out->count && out->id[at] != cmd->element_id) ++at;
        if (at == out->count && out->count < READ_IDS_MAX) out->id[out->count++] = cmd->element_id;
    }
}

/* Marks the texts `list` shows whole: no edge of the card or the window cuts one, and none runs
   into the card's padding. */
static void mark_shown(const NkUiDrawList *list, int bar_top, int right, TextIds *ids) {
    for (size_t t = 0u; t < ids->count; ++t) {
        int text[4];
        if (!ids->shown[t] && list_shows_whole(list, ids->id[t], 0, bar_top) &&
            list_union(list, ids->id[t], NK_UI_DRAW_TEXT, text)) {
            ids->shown[t] = text[2] <= right;
        }
    }
}

/* The right edge of what a page's card holds: the card less its padding. */
static int content_right(const NkUiDrawList *list, float scale) {
    int card[4] = {0, 0, 0, 0};
    (void)list_union(list, NK_OVERLAY_ID(0x000003u), NK_UI_DRAW_RECTANGLE, card);
    return card[2] - (int)(NK_UI_DIALOG_PAD_RIGHT * scale);
}

/* One page as a person with four arrows and no wheel, stick or pointer meets it: from the
   opening picture down to the end and back up, the control in focus is whole in every picture, every
   text was whole in one of them, and none ends in an ellipsis. */
static void check_page_reachable(float scale, NkOverlayScreen screen, bool running, bool pad,
                                 const NkOverlayControlRow *controls, const char *title) {
    const int w = 960, h = 544;
    const int bar_top = h - (int)(NK_UI_PROMPT_BAR_HEIGHT * scale + 0.5f);
    static char dump[TEXT_DUMP_CAP];
    const NkOverlayVram vram = synthetic_vram();
    const NkOverlayProfile profile = synthetic_profile();
    NkUi *tall = overlay_ui((int)((float)w / scale), 2000, 1.0f);
    NkUi *ui = overlay_ui(w, h, scale);
    NkOverlayModel model = base_model((float)w / scale, 2000.0f);
    NkOverlayState state;
    TextIds ids;
    char what[200];
    bool top_again;
    if (ui == NULL || tall == NULL) {
        CHECK(false, "the pages' contexts open");
        return;
    }
#ifdef NK_PORT_MENU
    if (screen == NK_OVERLAY_SCREEN_PORT_LIST || screen == NK_OVERLAY_SCREEN_PORT) {
        model.pages = &port_page;
        model.page_count = 1;
    }
#endif
    model.title_name = title;
    model.developer = true;
    model.running = running;
    model.pad_connected = pad;
    model.controls = controls;
    model.vram = &vram;
    model.profile = &profile;
    model.fullscreen = 1;
    model.pacing = 1 + NK_OVERLAY_PACING_PSP;
    model.render_scale = 2;
    model.render_scale_saved = true;
    model.ace_readout = model.texdump = 1;
    /* What the page says, from a window of the same width with room for all of it (and, at 100 %,
       with the Controls page's two tables). */
    if (scale == 1.0f) model.logical_height = 719.0f;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, screen, 0u);
    (void)settle(tall, &state, &model);
    text_ids(draw_page(tall, &state, &model, -1, NK_UI_DIR_NONE), 2000 - 56, &ids);
    nk_ui_destroy(tall);
    CHECK(ids.count > 3u && ids.count < READ_IDS_MAX, "the page has text to look for");

    model.logical_height = (float)h / scale;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, screen, 0u);
    (void)settle(ui, &state, &model);
    for (int step = 0; step < 160; ++step) {
        const NkUiNavDir dir = step < 80 ? NK_UI_DIR_DOWN : NK_UI_DIR_UP;
        const NkUiDrawList *list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
        const int right = content_right(list, scale);
        int focus[4] = {0, 0, 0, 0};
        (void)nk_ui_dump(ui, dump, sizeof(dump));
        snprintf(what, sizeof(what), "960x544 at %d %%, page %d%s%s, step %d", (int)(scale * 100.0f),
                 (int)screen, running ? " over a running game" : "", pad ? "" : ", no pad", step);
        if (strstr(dump, "\xE2\x80\xA6") != NULL) {
            fprintf(stderr, "  %s: a text is cut with an ellipsis\n", what);
            CHECK(false, "no page cuts its words");
            break;
        }
        (void)list_union(list, nk_ui_focused(ui), NK_UI_DRAW_RECTANGLE, focus);
        if (nk_ui_focused(ui) == 0u || focus[2] > right ||
            !list_shows_whole(list, nk_ui_focused(ui), 0, bar_top)) {
            fprintf(stderr, "  %s: the control in focus (%08X) is cut\n", what,
                    (unsigned)nk_ui_focused(ui));
            CHECK(false, "the control in focus is whole");
            break;
        }
        mark_shown(list, bar_top, right, &ids);
        (void)draw_page(ui, &state, &model, NK_UI_EV_NAV, dir);
        (void)draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
    }
    top_again = ids.count > 0u &&
                list_shows_whole(draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE), ids.id[0], 0, bar_top);
    if (!top_again) fprintf(stderr, "  %s: up does not come back to the page's first line\n", what);
    CHECK(top_again, "up comes back to the top of the page");
    for (size_t t = 0u; t < ids.count; ++t) {
        /* A tight card's Controls page leaves its title to the line above it. */
        if (ids.shown[t] || (scale == 2.0f && ids.id[t] == NK_OVERLAY_ID(0x003002u))) continue;
        fprintf(stderr, "  %s: text %08X is never whole\n", what, (unsigned)ids.id[t]);
        CHECK(false, "every text can be read with up and down alone");
    }
    nk_ui_destroy(ui);
}

static void test_pages_at_225_percent(void) {
    const float scale = 2.25f;
    const int bar = 544 - (int)(NK_UI_PROMPT_BAR_HEIGHT * scale);
    const NkOverlayVram vram = synthetic_vram();
    NkUi *ui = overlay_ui(960, 544, scale);
    NkOverlayModel model = base_model(960.0f / scale, 544.0f / scale);
    NkOverlayState state;
    const NkUiDrawList *list;
    const NkUiId source = NK_OVERLAY_ID(0x006102u);
    int row[4], value[4];
    CHECK(ui != NULL, "the 225 percent window opens");
    if (ui == NULL) return;
    model.developer = true;
    model.vram = &vram;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, NK_OVERLAY_ID_VRAM_SOURCE);
    (void)settle(ui, &state, &model);
    list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_SOURCE &&
          list_union(list, NK_OVERLAY_ID_VRAM_SOURCE, NK_UI_DRAW_RECTANGLE, row) &&
          list_union(list, source, NK_UI_DRAW_TEXT, value) && list_shows_whole(list, source, 0, bar) &&
          value[3] - value[1] > nk_ui_type(NK_UI_TYPE_DATA, 0u).line_height * scale &&
          value[0] >= row[0] && value[1] >= row[1] && value[2] <= row[2] && value[3] <= row[3],
          "Display framebuffer and its arrows fit the focused row");
    model.title_name = "Synthetic Showcase Scene With A Very Long Game Name";
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_QUIT, NK_OVERLAY_ID_QUIT_STAY);
    (void)settle(ui, &state, &model);
    list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(list_shows_whole(list, NK_OVERLAY_ID(0x004002u), 0, bar) &&
          list_shows_whole(list, NK_OVERLAY_ID(0x004003u), 0, bar) &&
          list_shows_whole(list, NK_OVERLAY_ID_QUIT_STAY, 0, bar) &&
          list_shows_whole(list, NK_OVERLAY_ID_QUIT_CONFIRM, 0, bar) &&
          frame_has_text(ui, &state, &model, NK_UI_STR(OVERLAY_QUIT_BODY)),
          "the quit warning and both choices show without scrolling");
    nk_ui_destroy(ui);
}

static void test_a_small_window_reaches_everything(void) {
    static const float scales[] = {1.0f, 1.5f, 2.0f};
    static NkOverlayControlRow remapped[10];
    for (size_t r = 0u; r < 10u; ++r) {
        remapped[r] = k_controls[r];
        remapped[r].keyboard = "Right Ctrl / Left Click / Page Down";
        remapped[r].controller = "Left paddle 1 / Right shoulder";
    }
    for (size_t s = 0u; s < sizeof(scales) / sizeof(scales[0]); ++s) {
        for (int page = 0; page < 4 * NK_OVERLAY_SCREEN_COUNT; ++page) {
            const bool running = page % 2 != 0, pad = page / 2 % 2 == 0;
            const NkOverlayScreen screen = (NkOverlayScreen)(page / 4);
            if (screen == NK_OVERLAY_SCREEN_VRAM && running) continue; /* off over a running game */
            check_page_reachable(scales[s], screen, running, pad, k_controls, "Synthetic Showcase Scene");
        }
        check_page_reachable(scales[s], NK_OVERLAY_SCREEN_CONTROLS, false, true, remapped,
                             "Synthetic Showcase Scene");
        check_page_reachable(scales[s], NK_OVERLAY_SCREEN_QUIT, false, true, k_controls,
                             "Synthetic Showcase Scene: A Rather Long Name");
    }
}

/* The Controls page's two tables stand side by side only where each binding has room: at 200 % the
   right one ran out of the card, its controller column never to be seen. */
static void test_controls_tables_side_by_side_need_room(void) {
    static const struct { int w; int h; float scale; bool split; } sizes[] = {
        {1280, 800, 1.0f, false}, {960, 600, 1.0f, true}, {960, 544, 1.0f, true},
        {960, 544, 1.5f, false}, {960, 544, 2.0f, false}, {760, 600, 1.0f, false}
    };
    for (size_t s = 0u; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        NkUi *ui = overlay_ui(sizes[s].w, sizes[s].h, sizes[s].scale);
        NkOverlayModel model = base_model((float)sizes[s].w / sizes[s].scale,
                                          (float)sizes[s].h / sizes[s].scale);
        NkOverlayState state;
        const NkUiDrawList *list;
        NkUiRect second;
        char what[96];
        if (ui == NULL) return;
        nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
        (void)settle(ui, &state, &model);
        list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
        snprintf(what, sizeof(what), "%dx%d at %d %%: %s", sizes[s].w, sizes[s].h,
                 (int)(sizes[s].scale * 100.0f), sizes[s].split ? "two tables" : "one table");
        CHECK(list != NULL && nk_ui_element_rect(ui, NK_OVERLAY_ID(0x003110u), &second) == sizes[s].split,
              what);
        nk_ui_destroy(ui);
    }
}

/* An explanation in Settings beside its control was a column 120 px wide there, a few words on each
   of many lines. In a narrow card it has the row's whole width. */
static void test_settings_explanations_have_the_row(void) {
    static const float scales[] = {1.5f, 2.0f};
    for (size_t s = 0u; s < sizeof(scales) / sizeof(scales[0]); ++s) {
        NkUi *ui = overlay_ui(960, 544, scales[s]);
        NkOverlayModel model = base_model(960.0f / scales[s], 544.0f / scales[s]);
        NkOverlayState state;
        const NkUiDrawList *list;
        int row[4] = {0, 0, 0, 0}, words[4] = {0, 0, 0, 0};
        if (ui == NULL) return;
        nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, 0u);
        (void)settle(ui, &state, &model);
        list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
        CHECK(list_union(list, NK_OVERLAY_ID_SCALING, NK_UI_DRAW_RECTANGLE, row) &&
                  list_union(list, NK_OVERLAY_ID(0x002102u), NK_UI_DRAW_TEXT, words) &&
                  4 * (words[2] - words[0]) > 3 * (row[2] - row[0]),
              "an explanation runs across its row");
        nk_ui_destroy(ui);
    }
}

/* "Your controller disconnected" is what a person sees without having asked for it: at 200 % the whole
   card shows at once, words and both buttons, with nothing to scroll. */
static void test_the_controller_dialog_shows_whole(void) {
    static const NkUiId parts[] = {
        NK_OVERLAY_ID(0x004001u), NK_OVERLAY_ID(0x004002u), NK_OVERLAY_ID(0x004003u),
        NK_OVERLAY_ID_PAD_RESUME, NK_OVERLAY_ID_PAD_MENU
    };
    for (int pad = 0; pad < 4; ++pad) {
        NkUi *ui = overlay_ui(960, 544, 2.0f);
        NkOverlayModel model = base_model(480.0f, 272.0f);
        NkOverlayState state;
        const NkUiDrawList *list;
        if (ui == NULL) return;
        model.pad_connected = pad % 2 != 0;
        model.running = pad / 2 != 0;
        nk_overlay_open(&state, NK_OVERLAY_OPEN_PAD_LOST);
        (void)settle(ui, &state, &model);
        list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
        for (size_t i = 0u; i < sizeof(parts) / sizeof(parts[0]); ++i) {
            CHECK(list_shows_whole(list, parts[i], 0, 432), "the controller dialog is whole at once");
        }
        nk_ui_destroy(ui);
    }
}

/* Up and down scroll only when no control lies that way: a move to one that is in view already leaves
   the page where it is. */
static void test_a_move_to_a_control_in_view_scrolls_nothing(void) {
    static const NkUiNavDir moves[] = {NK_UI_DIR_DOWN, NK_UI_DIR_DOWN, NK_UI_DIR_UP, NK_UI_DIR_UP};
    static const NkUiId reached[] = {NK_OVERLAY_ID_SETTINGS, NK_OVERLAY_ID_CONTROLS,
                                     NK_OVERLAY_ID_SETTINGS, NK_OVERLAY_ID_RESUME};
    NkUi *ui = overlay_ui(960, 544, 1.5f);
    NkOverlayModel model = base_model(640.0f, 544.0f / 1.5f);
    NkOverlayState state;
    NkUiScrollState scroll;
    if (ui == NULL) return;
    model.developer = true;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    (void)settle(ui, &state, &model);
    for (size_t i = 0u; i < sizeof(moves) / sizeof(moves[0]); ++i) {
        (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, moves[i]);
        (void)settle(ui, &state, &model);
        CHECK(nk_ui_focused(ui) == reached[i] && nk_ui_scroll_state(ui, NK_OVERLAY_ID(0x000003u), &scroll) &&
                  scroll.max_offset > 0.0f && scroll.offset == 0.0f,
              "a move to a control in view scrolls nothing");
    }
    nk_ui_destroy(ui);
}

/* Every page is the same card, so one that scrolled left the next one scrolled as far: after
   Back from the end of Controls the menu's first picture was an empty card. */
static void test_a_page_opens_at_its_top(void) {
    NkUi *ui = overlay_ui(960, 544, 2.0f);
    NkOverlayModel model = base_model(480.0f, 272.0f);
    NkOverlayState state;
    const NkUiDrawList *list;
    if (ui == NULL) return;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, 0u);
    (void)settle(ui, &state, &model);
    for (int i = 0; i < 8; ++i) (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)settle(ui, &state, &model);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID(0x002001u)) ||
              !list_shows_whole(draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE),
                                NK_OVERLAY_ID(0x002001u), 0, 432),
          "Settings is scrolled away from its first line");
    CHECK(frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE).kind == NK_OVERLAY_ACT_NONE &&
              state.screen == NK_OVERLAY_SCREEN_MENU, "Back goes to the menu");
    list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(list_shows_whole(list, NK_OVERLAY_ID(0x001002u), 0, 432) &&
              list_shows_whole(list, NK_OVERLAY_ID_RESUME, 0, 432),
          "the menu's first picture has its name and its first entry");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_QUIT);
    (void)settle(ui, &state, &model);
    CHECK(list_shows_whole(draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE), NK_OVERLAY_ID_QUIT, 0, 432),
          "and a focus given back below the edge is scrolled to");
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    list = draw_page(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(list_shows_whole(list, NK_OVERLAY_ID(0x001002u), 0, 432),
          "the next pause opens at the top as well");
    nk_ui_destroy(ui);
}

/* A runtime window has no minimum size, so its logical width can fall just past the 80 px
   floor nk_overlay_page_begin falls back below. There the card's inner width is at most zero,
   and a page that took that as "nothing was opened" left the page frame open: every frame
   failed, nothing drew over the paused game and Back did nothing. Every page still completes. */
static void test_narrow_window_pages_complete(void) {
    for (int width = 81; width <= 90; ++width) {
        NkUi *ui = overlay_ui(width, 600, 1.0f);
        NkOverlayModel model = base_model((float)width, 600.0f);
        if (ui == NULL) continue;
        model.can_mark = true;
        for (int screen = 0; screen < NK_OVERLAY_SCREEN_COUNT; ++screen) {
            NkOverlayState state;
            const NkUiDrawList *list;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            state.screen = (NkOverlayScreen)screen;
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            if (list == NULL) fprintf(stderr, "  page %d at logical width %d fails\n", screen, width);
            CHECK(list != NULL, "every page completes in a window just past the width floor");
        }
        nk_ui_destroy(ui);
    }
}

/* ---- Developer pages (#314) ---------------------------------------------------------- */

static uint8_t g_pixels[4u * 4u * 4u];
static NkUiImage g_image = {4u, 4u, g_pixels, 1u};

static NkOverlayVram synthetic_vram(void) {
    NkOverlayVram vram;
    static const NkOverlayVramSurface display = {0x04000000u, 512u, 480u, 272u, 3u};
    static const NkOverlayVramSurface draw = {0x04088000u, 512u, 480u, 272u, 0u};
    static const NkOverlayVramSurface depth = {0x04110000u, 512u, 480u, 272u,
                                               NK_OVERLAY_VRAM_DEPTH16};
    static const NkOverlayVramSurface texture = {0x08A00000u, 128u, 128u, 64u, 5u};
    memset(&vram, 0, sizeof(vram));
    vram.sources[NK_OVERLAY_VRAM_DISPLAY] = display;
    vram.sources[NK_OVERLAY_VRAM_DRAW] = draw;
    vram.sources[NK_OVERLAY_VRAM_DEPTH] = depth;
    vram.sources[NK_OVERLAY_VRAM_TEXTURE] = texture;
    vram.present[NK_OVERLAY_VRAM_DISPLAY] = true;
    vram.present[NK_OVERLAY_VRAM_DRAW] = true;
    vram.present[NK_OVERLAY_VRAM_DEPTH] = true;
    vram.present[NK_OVERLAY_VRAM_TEXTURE] = true;
    vram.texture_swizzled = true;
    vram.image = &g_image;
    return vram;
}

/* Two SR_VRAMDUMP captures as the host records them: at VBLANK 120 the display scans out
   0x04000000 and a linear 5650 texture is bound in VRAM; at VBLANK 240 the buffers have
   flipped and no depth buffer or texture is named. */
static const NkOverlayVramCapture g_captures[2] = {
    {120u,
     {{0x04000000u, 512u, 480u, 272u, 3u}, {0x04088000u, 512u, 480u, 272u, 3u},
      {0x04110000u, 512u, 480u, 272u, NK_OVERLAY_VRAM_DEPTH16},
      {0x04150000u, 64u, 64u, 32u, 0u}},
     {true, true, true, true}, false},
    {240u,
     {{0x04088000u, 512u, 480u, 272u, 3u}, {0x04000000u, 512u, 480u, 272u, 3u},
      {0u, 0u, 0u, 0u, 0u}, {0u, 0u, 0u, 0u, 0u}},
     {true, true, false, false}, false}
};

static NkOverlayProfile synthetic_profile(void) {
    NkOverlayProfile profile;
    static const NkOverlayProfileRow rows[] = {
        {"Frame", "30.0 game fps  16.7 ms per present"},
        {"Guest/host", "cpu 60%  ge wait 10%  present 5%  idle 25%"},
        {"Residency", "aot 55%  interpreter 3%"},
        {"Transitions", "12 to interpreter  11 to aot"},
        {"Scheduler", "run 30%  ready 10%  blocked 50%  idle 10%"},
        {"GE CPU", "3.1 ms  812 gpu draws"},
        {"Vulkan", "submit 0.4 wait 5.2 pipeline 0.0 readback 0.1 ms"},
        {"Audio", "2 underruns"},
        {"To interpreter", "0x08804120 x3 stale-block"},
        {"Back to AOT", "0x08804130 x3 call-return"}
    };
    memset(&profile, 0, sizeof(profile));
    profile.row_count = sizeof(rows) / sizeof(rows[0]);
    memcpy(profile.rows, rows, sizeof(rows));
    for (size_t i = 0; i < 12u; ++i) {
        profile.bars[i][NK_OVERLAY_PROFILE_CPU] = 0.5f + 0.02f * (float)i;
        profile.bars[i][NK_OVERLAY_PROFILE_GE_WAIT] = 0.1f;
        profile.bars[i][NK_OVERLAY_PROFILE_PRESENT] = 0.05f;
        profile.bars[i][NK_OVERLAY_PROFILE_IDLE] = 0.3f - 0.02f * (float)i;
    }
    profile.bar_count = 12u;
    profile.note = "Counters of the last closed second; top PCs cover the whole run.";
    return profile;
}

/* Without developer mode neither page exists: the menu does not offer them, and a state
   that names one draws the menu instead. With it, the menu offers both. */
static void test_developer_gate(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayVram vram = synthetic_vram();
    NkOverlayProfile profile = synthetic_profile();
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    model.vram = &vram;
    model.profile = &profile;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    (void)settle(ui, &state, &model);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_VRAM) &&
          !frame_has(ui, &state, &model, NK_OVERLAY_ID_PROFILE),
          "gate: without developer mode the menu offers no developer page");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_VRAM_SOURCE) &&
          state.screen == NK_OVERLAY_SCREEN_MENU,
          "gate: the VRAM page is not drawn without developer mode");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_PROFILE, 0u);
    CHECK(!frame_has(ui, &state, &model, NK_OVERLAY_ID_PROFILE_BACK) &&
          state.screen == NK_OVERLAY_SCREEN_MENU,
          "gate: the Profile page is not drawn without developer mode");
    CHECK(!state.vram.chosen, "gate: the VRAM viewer never ran without developer mode");

    model.developer = true;
    CHECK(frame_has(ui, &state, &model, NK_OVERLAY_ID_VRAM) &&
          frame_has(ui, &state, &model, NK_OVERLAY_ID_PROFILE),
          "gate: developer mode offers the VRAM viewer and the profile");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_RESUME, "gate: RESUME stays the menu's default");
    nk_ui_focus(ui, NK_OVERLAY_ID_VRAM);
    (void)settle(ui, &state, &model);
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_VRAM,
          "gate: VRAM VIEWER opens its page");
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_PROFILE);
    (void)settle(ui, &state, &model);
    (void)frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(state.screen == NK_OVERLAY_SCREEN_PROFILE, "gate: PROFILE opens its page");
    CHECK(frame_has_text(ui, &state, &model, "0x08804120 x3 stale-block"),
          "profile: the page shows the rows it is given");
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "profile: Back returns to the menu");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_PROFILE, "profile: the menu comes back on PROFILE");
    {
        /* Audit 2026-11-17: parts that add up to 1 but round up one by one (14 + 14 + 14 + 7
           of 48 px) stay inside the 48 px bar; so do parts that add up to more than 1. */
        static const float shares[2][NK_OVERLAY_PROFILE_PART_COUNT] = {
            {0.2813f, 0.2813f, 0.2813f, 0.1561f}, {0.9f, 0.5f, 0.3f, 0.2f}
        };
        for (int s = 0; s < 2; ++s) {
            int total = 0;
            memcpy(profile.bars[0], shares[s], sizeof(shares[s]));
            nk_overlay_go(&state, NK_OVERLAY_SCREEN_PROFILE, 0u);
            (void)settle(ui, &state, &model);
            for (int p = 0; p < NK_OVERLAY_PROFILE_PART_COUNT; ++p) {
                int piece[4];
                if (frame_bounds(ui, &state, &model, NK_OVERLAY_ID(0x007201u + (uint32_t)p),
                                 NK_UI_DRAW_RECTANGLE, piece)) {
                    total += piece[3] - piece[1];
                }
            }
            CHECK(total == 48, "profile: a bar's stacked parts fill its 48 px and stay inside it");
        }
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_ID_PROFILE);
    }
    model.profile = NULL;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_PROFILE, 0u);
    CHECK(frame_has_text(ui, &state, &model, NK_UI_EN_OVERLAY_PROFILE_EMPTY),
          "profile: no counters yet says so");
    nk_ui_destroy(ui);
}

/* The viewer starts on the display framebuffer and asks for it to be decoded; each row
   moves the window and asks again. */
static void test_vram_page(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayVram vram = synthetic_vram();
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    model.developer = true;
    model.vram = &vram;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
    action = frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW, "vram: the first frame asks for a decode");
    CHECK(state.vram.source == NK_OVERLAY_VRAM_DISPLAY && state.vram.view.addr == 0x04000000u &&
          state.vram.view.format == 3u && state.vram.view.width == 480u,
          "vram: the viewer starts on the display framebuffer");
    action = settle(ui, &state, &model);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE, "vram: an unchanged window asks nothing");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_SOURCE, "vram: SOURCE is the page's default");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.source == NK_OVERLAY_VRAM_DRAW &&
          state.vram.view.addr == 0x04088000u && state.vram.view.format == 0u,
          "vram: right on SOURCE moves to the draw framebuffer");
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_SOURCE, "vram: right keeps focus on the row");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_TEXTURE && state.vram.view.addr == 0x08A00000u &&
          state.vram.view.format == 5u,
          "vram: the texture keeps its own address and format for the texture decoder");
    CHECK(frame_has_text(ui, &state, &model, "128 \xC3\x97 64 px, swizzled"),
          "vram: the texture's size and swizzle are shown");
    vram.present[NK_OVERLAY_VRAM_DISPLAY] = false;
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_DRAW,
          "vram: a source the GE state does not name is skipped");
    vram.present[NK_OVERLAY_VRAM_DISPLAY] = true;

    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_ADDRESS, "vram: down reaches ADDRESS");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.source == NK_OVERLAY_VRAM_CUSTOM &&
          state.vram.view.addr == 0x04088000u + 512u * 272u * 2u,
          "vram: right on ADDRESS steps one window and leaves the source");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(state.vram.view.addr == 0x04088000u, "vram: left steps back");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.view.stride == 480u &&
          state.vram.view.width == 480u, "vram: left on STRIDE takes 32 pixels off");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_FORMAT, "vram: down reaches FORMAT");
    action = frame_with(ui, &state, &model, NK_UI_EV_ACTIVATE, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.view.format == 1u,
          "vram: Confirm on FORMAT steps 5650 to 5551");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(state.vram.view.format == NK_OVERLAY_VRAM_DEPTH16, "vram: left from 5650 wraps to DEPTH16");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_DISPLAY,
          "vram: SOURCE from a moved window goes back to the display framebuffer");
    model.vram = NULL;
    CHECK(frame_has_text(ui, &state, &model, "Nothing to show"),
          "vram: no host data shows an empty picture, not a stale one");
    {
        /* Design pass (#314): the empty picture's words sit in the middle of the box, and the
           window's size lines up with the rows' labels. */
        int box[4], words[4], label[4], size[4];
        CHECK(frame_bounds(ui, &state, &model, NK_OVERLAY_ID(0x006004u), NK_UI_DRAW_RECTANGLE,
                           box) &&
                  frame_bounds(ui, &state, &model, NK_OVERLAY_ID(0x006006u), NK_UI_DRAW_TEXT,
                               words) &&
                  abs((words[0] + words[2]) - (box[0] + box[2])) <= 2 &&
                  abs((words[1] + words[3]) - (box[1] + box[3])) <= 2,
              "vram: an empty picture centres its words in the box");
        nk_ui_begin(ui, 0.0);
        (void)nk_overlay_frame(ui, &state, &model);
        const NkUiDrawList *draw = nk_ui_end(ui);
        bool muted = false;
        for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
            const NkUiDrawCmd *cmd = &draw->cmd[i];
            if (cmd->element_id == NK_OVERLAY_ID(0x006006u) && cmd->kind == NK_UI_DRAW_TEXT)
                muted = cmd->rgba_pm == nk_ui_theme(ui)->muted;
        }
        CHECK(muted, "vram: the empty picture uses muted text");
        model.vram = &vram;
        CHECK(frame_bounds(ui, &state, &model, NK_OVERLAY_ID(0x006101u), NK_UI_DRAW_TEXT, label) &&
                  frame_bounds(ui, &state, &model, NK_OVERLAY_ID(0x006008u), NK_UI_DRAW_TEXT,
                               size) &&
                  size[0] == label[0],
              "vram: the window's size starts where the rows' labels start");
    }
    model.vram = &vram;
    action = frame_with(ui, &state, &model, NK_UI_EV_BACK, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_NONE && state.screen == NK_OVERLAY_SCREEN_MENU,
          "vram: Back returns to the menu");
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    CHECK(!state.vram.chosen, "vram: a new pause starts the viewer afresh");
    /* Audit 2026-11-17: when the GE state names only the bound texture, the first entry lands
       on it and keeps its own main-RAM address, CLUT8 format and size, as choosing it through
       the Source row does; it is not clamped into a VRAM window. */
    vram.present[NK_OVERLAY_VRAM_DISPLAY] = false;
    vram.present[NK_OVERLAY_VRAM_DRAW] = false;
    vram.present[NK_OVERLAY_VRAM_DEPTH] = false;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
    action = frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.source == NK_OVERLAY_VRAM_TEXTURE &&
              state.vram.view.addr == 0x08A00000u && state.vram.view.format == 5u &&
              state.vram.view.width == 128u && state.vram.view.height == 64u,
          "vram: a first entry on the texture keeps its own address, format and size");
    nk_ui_destroy(ui);
}

/* With SR_VRAMDUMP captures the page gains a Capture row, first: each step moves to the next
   capture (or back to VRAM now) and asks for a decode, the sources become that capture's,
   and a moved window stays where it is. Without captures there is no such row. */
static void test_vram_captures(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayVram vram = synthetic_vram();
    NkOverlayState state;
    NkOverlayAction action;
    if (ui == NULL) return;
    model.developer = true;
    model.vram = &vram;
    vram.captures = g_captures;
    vram.capture_count = 2u;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
    action = frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 0 &&
          state.vram.source == NK_OVERLAY_VRAM_DISPLAY && state.vram.view.addr == 0x04000000u,
          "capture: the viewer starts on VRAM now");
    (void)settle(ui, &state, &model);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_CAPTURE,
          "capture: the Capture row comes first when captures exist");
    CHECK(frame_has_text(ui, &state, &model, "Live") &&
              frame_has_text(ui, &state, &model, "as the game would read it"),
          "capture: VRAM now reads Live, with the live footnote");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 1 &&
              state.vram.source == NK_OVERLAY_VRAM_DISPLAY &&
              state.vram.view.addr == 0x04000000u,
          "capture: right on CAPTURE moves to the first capture, on the same source");
    CHECK(frame_has_text(ui, &state, &model, "VBLANK 120") &&
              frame_has_text(ui, &state, &model, "captured at that frame"),
          "capture: the row names the capture's VBLANK, and the footnote says it is captured");
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 2 &&
              state.vram.view.addr == 0x04088000u,
          "capture: the next capture's display framebuffer is its own");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_SOURCE, "capture: down reaches SOURCE");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_DRAW && state.vram.view.addr == 0x04000000u,
          "capture: SOURCE lists the capture's draw framebuffer");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_DISPLAY,
          "capture: sources the capture does not name are skipped, though named now");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(state.vram.capture == 1, "capture: left steps back a capture");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_LEFT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_TEXTURE && state.vram.view.addr == 0x04150000u &&
              state.vram.view.format == 0u && state.vram.view.width == 64u,
          "capture: the capture's texture is the one bound at its present");
    CHECK(frame_has_text(ui, &state, &model, "64 \xC3\x97 32 px") &&
              !frame_has_text(ui, &state, &model, "swizzled"),
          "capture: the texture's swizzle is the capture's, not the live one");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 2 &&
              state.vram.source == NK_OVERLAY_VRAM_DISPLAY &&
              state.vram.view.addr == 0x04088000u,
          "capture: a capture without the texture falls back to its first source");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.capture == 0 && state.vram.view.addr == 0x04000000u &&
              frame_has_text(ui, &state, &model, "Live"),
          "capture: past the last capture comes VRAM now again");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_DOWN);
    CHECK(nk_ui_focused(ui) == NK_OVERLAY_ID_VRAM_ADDRESS, "capture: down twice reaches ADDRESS");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(state.vram.source == NK_OVERLAY_VRAM_CUSTOM &&
              state.vram.view.addr == 0x04000000u + 512u * 272u * 4u,
          "capture: ADDRESS moves the window");
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    (void)frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_UP);
    action = frame_with(ui, &state, &model, NK_UI_EV_NAV, NK_UI_DIR_RIGHT);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 1 &&
              state.vram.source == NK_OVERLAY_VRAM_CUSTOM &&
              state.vram.view.addr == 0x04000000u + 512u * 272u * 4u,
          "capture: a moved window stays where it is in the capture");
    vram.capture_count = 0u;
    action = frame_with(ui, &state, &model, -1, NK_UI_DIR_NONE);
    CHECK(action.kind == NK_OVERLAY_ACT_VRAM_VIEW && state.vram.capture == 0 &&
              state.vram.source == NK_OVERLAY_VRAM_DISPLAY &&
              !frame_has(ui, &state, &model, NK_OVERLAY_ID_VRAM_CAPTURE),
          "capture: a capture the host no longer offers starts the viewer again on VRAM now");
    nk_ui_destroy(ui);
}

/* The window always stays inside the 2 MiB of VRAM. */
static void test_vram_clamp(void) {
    const uint32_t end = NK_OVERLAY_VRAM_BASE + NK_OVERLAY_VRAM_SIZE;
    static const NkOverlayVramSurface uncached = {0x44000000u, 512u, 480u, 272u, 3u};
    static const NkOverlayVramSurface mirror = {0x04201000u, 512u, 480u, 272u, 0u};
    static const NkOverlayVramSurface ram = {0x08800000u, 512u, 480u, 272u, 0u};
    static const NkOverlayVramSurface huge = {0x04000003u, 4096u, 9000u, 9000u, 7u};
    static const NkOverlayVramSurface empty = {0x04000000u, 0u, 0u, 0u, 2u};
    static const NkOverlayVramSurface start = {0x04000000u, 512u, 480u, 272u, 0u};
    NkOverlayVramSurface v;
    v = uncached;
    nk_overlay_vram_clamp(&v);
    CHECK(v.addr == 0x04000000u && v.height == 272u, "clamp: the uncached view folds onto VRAM");
    v = mirror;
    nk_overlay_vram_clamp(&v);
    CHECK(v.addr == 0x04001000u, "clamp: a mirror folds onto VRAM");
    v = ram;
    nk_overlay_vram_clamp(&v);
    CHECK(v.addr == NK_OVERLAY_VRAM_BASE, "clamp: an address outside VRAM goes to its base");
    v = huge;
    nk_overlay_vram_clamp(&v);
    CHECK(v.addr == 0x04000002u && v.format == 0u && v.stride == NK_OVERLAY_VRAM_MAX_STRIDE &&
          v.width == NK_OVERLAY_VRAM_MAX_SIDE && v.height == NK_OVERLAY_VRAM_MAX_SIDE,
          "clamp: alignment, format and size limits");
    v = start;
    v.format = 3u;
    v.addr = end - 512u * 100u * 4u;
    nk_overlay_vram_clamp(&v);
    CHECK(v.height == 100u, "clamp: the height shrinks to the rows left");
    v = start;
    v.format = 3u;
    v.addr = end - 8u;
    nk_overlay_vram_clamp(&v);
    CHECK(v.height == 1u && v.width == 2u, "clamp: one short row near the end");
    CHECK(v.addr + ((v.height - 1u) * v.stride + v.width) * 4u <= end,
          "clamp: the last pixel is inside VRAM");
    v = empty;
    nk_overlay_vram_clamp(&v);
    CHECK(v.stride == 1u && v.width == 1u && v.height == 1u, "clamp: never an empty window");

    v = start;
    nk_overlay_vram_step(&v, -1);
    CHECK(v.addr == 0x04000000u, "step: back from the base stays at the base");
    for (int i = 0; i < 40; ++i) nk_overlay_vram_step(&v, 1);
    CHECK(v.addr == end - 512u * 272u * 2u && v.height == 272u,
          "step: forward stops at the last whole window");
    nk_overlay_vram_step(&v, -1);
    CHECK(v.addr == end - 2u * 512u * 272u * 2u, "step: back one window from the last");
    CHECK(strcmp(nk_overlay_vram_format_name(NK_OVERLAY_VRAM_DEPTH16), "DEPTH16") == 0 &&
          strcmp(nk_overlay_vram_format_name(5u), "CLUT8") == 0 &&
          strcmp(nk_overlay_vram_format_name(99u), "UNKNOWN") == 0, "format names");
    CHECK(nk_overlay_vram_bpp(3u) == 4u && nk_overlay_vram_bpp(0u) == 2u &&
          nk_overlay_vram_bpp(NK_OVERLAY_VRAM_DEPTH16) == 2u, "bytes per pixel");
}

/* The developer pages fit every supported window too. */
static void test_developer_pages_fit(void) {
    static const struct { int w; int h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}
    };
    static const NkOverlayScreen screens[] = {
        NK_OVERLAY_SCREEN_MENU, NK_OVERLAY_SCREEN_VRAM, NK_OVERLAY_SCREEN_PROFILE
    };
    const NkUiTheme *theme = nk_ui_theme_n1();
    NkOverlayVram vram = synthetic_vram();
    NkOverlayProfile profile = synthetic_profile();
    profile.bar_count = NK_OVERLAY_PROFILE_BARS;
    /* Every row a run can have, SR_PROFILE's hot blocks included, and their longer note. */
    while (profile.row_count < NK_OVERLAY_PROFILE_ROWS) {
        profile.rows[profile.row_count].label = "Hot block 3";
        profile.rows[profile.row_count++].value = "0x08804120  100.0% of block entries";
    }
    profile.note = "The last closed second; the transition PCs and hot blocks cover the whole run. "
                   "Hot blocks are counted by entries, not by time.";
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        NkUi *ui = overlay_ui(sizes[s].w, sizes[s].h, sizes[s].scale);
        NkOverlayModel model = base_model((float)sizes[s].w / sizes[s].scale,
                                          (float)sizes[s].h / sizes[s].scale);
        int bar_top = sizes[s].h - (int)(NK_UI_PROMPT_BAR_HEIGHT * sizes[s].scale + 0.5f);
        int edge = (int)(NK_UI_SAFE_AREA_MIN * sizes[s].scale + 0.5f);
        if (ui == NULL) continue;
        model.developer = true;
        model.vram = &vram;
        model.profile = &profile;
        for (size_t k = 0; k < sizeof(screens) / sizeof(screens[0]); ++k) {
            NkOverlayState state;
            const NkUiDrawList *list;
            bool inside = true;
            bool clear = true;
            bool found_card = false;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            state.screen = screens[k];
            nk_ui_begin(ui, 0.0);
            (void)nk_overlay_frame(ui, &state, &model);
            list = nk_ui_end(ui);
            CHECK(list != NULL, "every developer page completes at every window size");
            for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
                const NkUiDrawCmd *cmd = &list->cmd[i];
                if (cmd->kind == NK_UI_DRAW_SCISSOR_START || cmd->kind == NK_UI_DRAW_SCISSOR_END) {
                    continue;
                }
                if (cmd->bounds[0] < 0 || cmd->bounds[1] < 0 ||
                    cmd->bounds[2] > sizes[s].w || cmd->bounds[3] > sizes[s].h) {
                    if (inside) {
                        fprintf(stderr, "  element 0x%08X draws at %d,%d-%d,%d\n",
                                (unsigned)cmd->element_id, cmd->bounds[0], cmd->bounds[1],
                                cmd->bounds[2], cmd->bounds[3]);
                    }
                    inside = false;
                }
                if (cmd->kind == NK_UI_DRAW_BORDER && cmd->rgba_pm == theme->line_strong &&
                    cmd->bounds[2] - cmd->bounds[0] > sizes[s].w / 4) {
                    found_card = true;
                    if (cmd->bounds[0] < edge || cmd->bounds[1] < edge ||
                        cmd->bounds[2] > sizes[s].w - edge || cmd->bounds[3] > bar_top) {
                        clear = false;
                    }
                }
            }
            if (!inside || !found_card || !clear) {
                fprintf(stderr, "  developer page %d at %dx%d: inside=%d card=%d clear=%d\n",
                        (int)screens[k], sizes[s].w, sizes[s].h, inside, found_card, clear);
            }
            CHECK(inside && found_card && clear, "every developer page fits every supported window");
        }
        nk_ui_destroy(ui);
    }
}

static void bind(NkInputProfile *profile, NkPspButton button, NkBindingSourceType type, int index,
                 NkBindingSourceType secondary_type, int secondary_index) {
    profile->psp_buttons[button].primary.type = type;
    profile->psp_buttons[button].primary.index = index;
    profile->psp_buttons[button].secondary.type = secondary_type;
    profile->psp_buttons[button].secondary.index = secondary_index;
}

static const NkOverlayControlRow *row_for(const NkOverlayControls *controls, const char *psp) {
    size_t i;
    for (i = 0; i < controls->count; ++i) {
        if (strcmp(controls->rows[i].psp, psp) == 0) return &controls->rows[i];
    }
    return NULL;
}

static bool row_is(const NkOverlayControls *controls, const char *psp, const char *keyboard,
                   const char *controller) {
    const NkOverlayControlRow *row = row_for(controls, psp);
    if (row == NULL) return false;
    if (strcmp(row->keyboard, keyboard) != 0 || strcmp(row->controller, controller) != 0) {
        fprintf(stderr, "  %s: keyboard \"%s\", controller \"%s\"\n", psp, row->keyboard,
                row->controller);
        return false;
    }
    return true;
}

/* The rows come from the mapping in force, and the controller's buttons are named
   for the pad's family. */
static void key(NkInputProfile *profile, NkPspButton button, const char *primary,
                const char *secondary) {
    profile->psp_keys[button].primary =
        primary != NULL ? nk_host_key_from_name(primary) : NK_HOST_KEY_NONE;
    profile->psp_keys[button].secondary =
        secondary != NULL ? nk_host_key_from_name(secondary) : NK_HOST_KEY_NONE;
}

static void test_describe_controls(void) {
    NkInputProfile profile;
    static NkOverlayControls controls;
    memset(&profile, 0, sizeof(profile));
    profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis = NK_HOST_AXIS_LEFTX;
    profile.axes[NK_PSP_AXIS_ANALOG_Y].host_axis = NK_HOST_AXIS_LEFTY;
    bind(&profile, NK_PSP_BTN_CROSS, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_SOUTH, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_CIRCLE, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_EAST, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_SQUARE, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_WEST, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_TRIANGLE, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_NORTH, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_LTRIGGER, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_SHOULDER,
         NK_BINDING_HOST_TRIGGER, NK_HOST_AXIS_LEFT_TRIGGER);
    bind(&profile, NK_PSP_BTN_START, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_START, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_SELECT, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_BACK, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_UP, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_DPAD_UP, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_DOWN, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_DPAD_DOWN, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_LEFT, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_DPAD_LEFT, NK_BINDING_NONE, 0);
    bind(&profile, NK_PSP_BTN_RIGHT, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_DPAD_RIGHT,
         NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_LEFTX);
    /* The keyboard column reads the profile's keys: the window's defaults here. */
    key(&profile, NK_PSP_BTN_START, "return", NULL);
    key(&profile, NK_PSP_BTN_SELECT, "lshift", "rshift");
    key(&profile, NK_PSP_BTN_CROSS, "x", NULL);
    key(&profile, NK_PSP_BTN_CIRCLE, "z", NULL);
    key(&profile, NK_PSP_BTN_SQUARE, "a", NULL);
    key(&profile, NK_PSP_BTN_TRIANGLE, "s", NULL);
    key(&profile, NK_PSP_BTN_LTRIGGER, "q", NULL);
    key(&profile, NK_PSP_BTN_RTRIGGER, "w", NULL);
    key(&profile, NK_PSP_BTN_UP, "up", NULL);
    key(&profile, NK_PSP_BTN_DOWN, "down", NULL);
    key(&profile, NK_PSP_BTN_LEFT, "left", NULL);
    key(&profile, NK_PSP_BTN_RIGHT, "right", NULL);

    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(controls.count == 10u, "describe: one row per PSP control");
    CHECK(row_is(&controls, "D-pad", "Arrow keys", "D-pad / Left stick"),
          "describe: the four arrows are named once; a stick binding joins the D-pad");
    CHECK(row_is(&controls, "Analog stick", "", "Left stick"),
          "describe: the stick follows the profile's axes and has no key");
    CHECK(row_is(&controls, "Cross", "X", "A"), "describe: Xbox-style south is A");
    CHECK(row_is(&controls, "L", "Q", "LB / LT"), "describe: primary then secondary");
    CHECK(row_is(&controls, "R", "W", ""), "describe: an unbound control is empty");
    CHECK(row_is(&controls, "Select", "Shift", "View"), "describe: Xbox-style back is View");

    /* The second stick's buttons (#1791): the stick joins the rows it presses. */
    profile.second_stick.control[NK_PSP_STICK_UP] = NK_PSP_BTN_CROSS + 1;
    profile.second_stick.control[NK_PSP_STICK_LEFT] = NK_PSP_BTN_LEFT + 1;
    profile.second_stick.control[NK_PSP_STICK_RIGHT] = NK_PSP_BTN_RIGHT + 1;
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "Cross", "X", "A / Right stick") &&
              row_is(&controls, "D-pad", "Arrow keys", "D-pad / Left stick / Right stick") &&
              row_is(&controls, "R", "W", ""),
          "describe: the second stick is named once in each row it presses");
    /* With the PSP stick on the right one the second is the left one. */
    {
        NkInputProfile swapped = profile;
        swapped.axes[NK_PSP_AXIS_ANALOG_X].host_axis = NK_HOST_AXIS_RIGHTX;
        swapped.axes[NK_PSP_AXIS_ANALOG_Y].host_axis = NK_HOST_AXIS_RIGHTY;
        nk_overlay_describe_controls(&controls, &swapped, NK_UI_PAD_LETTERS_A_SOUTH);
        CHECK(row_is(&controls, "Cross", "X", "A / Left stick") &&
                  row_is(&controls, "Analog stick", "", "Right stick"),
              "describe: with the two sticks swapped the second one is the left stick");
    }
    memset(profile.second_stick.control, 0, sizeof(profile.second_stick.control));

    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_SHAPES);
    CHECK(row_is(&controls, "Cross", "X", "Cross"), "describe: a PlayStation-style pad says Cross");
    CHECK(row_is(&controls, "L", "Q", "L1 / L2"), "describe: PlayStation shoulder and trigger");
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_EAST);
    CHECK(row_is(&controls, "Cross", "X", "B"), "describe: a Switch-style pad's south is B");
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_NEUTRAL);
    CHECK(row_is(&controls, "Circle", "Z", "East button"), "describe: an unknown pad names the position");

    bind(&profile, NK_PSP_BTN_CROSS, NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_EAST, NK_BINDING_NONE, 0);
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "Cross", "X", "B"), "describe: a remapped button shows the new binding");
    key(&profile, NK_PSP_BTN_CROSS, "space", "x");
    key(&profile, NK_PSP_BTN_RTRIGGER, "e", NULL);
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "Cross", "Space / X", "B"),
          "describe: a remapped key shows the profile's keys, primary then secondary");
    CHECK(row_is(&controls, "R", "E", ""), "describe: a newly bound key appears");
    key(&profile, NK_PSP_BTN_DOWN, "s", NULL);
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "D-pad", "Up Arrow / Right Arrow / S / Left Arrow", "D-pad / Left stick"),
          "describe: three arrows and another key are each named");
    nk_overlay_describe_controls(&controls, NULL, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "Cross", "X", ""),
          "describe: no profile is the window's default keyboard and no pad binding");
    CHECK(row_is(&controls, "Select", "Shift", ""), "describe: both shift keys read Shift");

    /* A mouse button (#1791) is named like a key, in its slot's order. */
    key(&profile, NK_PSP_BTN_CROSS, "mouse:left", "x");
    key(&profile, NK_PSP_BTN_RTRIGGER, NULL, "mouse:x1");
    nk_overlay_describe_controls(&controls, &profile, NK_UI_PAD_LETTERS_A_SOUTH);
    CHECK(row_is(&controls, "Cross", "Left Click / X", "B"),
          "describe: a click is named in words beside the key");
    CHECK(row_is(&controls, "R", "Mouse 4", ""), "describe: a side button alone is named");
}

static bool append_text(char *out, size_t cap, size_t *used, const char *text, size_t length) {
    if (length > cap || *used > cap - length) return false;
    memcpy(out + *used, text, length);
    *used += length;
    return true;
}

static bool append_case(char *out, size_t cap, size_t *used, const char *name, NkUi *ui,
                        NkOverlayState *state, const NkOverlayModel *model) {
    static char dump[CASE_DUMP_CAP];
    size_t dumped;
    int written = snprintf(dump, sizeof(dump), "--- %s ---\n", name);
    if (written < 0 || (size_t)written >= sizeof(dump) ||
        !append_text(out, cap, used, dump, (size_t)written)) {
        return false;
    }
    /* Two frames: the first settles focus on the page, the second is dumped. */
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    if (nk_ui_end(ui) == NULL) return false;
    nk_ui_begin(ui, 0.0);
    (void)nk_overlay_frame(ui, state, model);
    if (nk_ui_end(ui) == NULL) return false;
    /* nk_ui_dump returns the length it needed: a cut dump is refused before it is read. */
    dumped = nk_ui_dump(ui, dump, sizeof(dump));
    if (dumped >= sizeof(dump)) {
        fprintf(stderr, "FAIL: the %s dump needs %zu bytes, past its %zu-byte buffer\n", name, dumped,
                sizeof(dump));
        return false;
    }
    while (dumped > 0u && (dump[dumped - 1u] == '\n' || dump[dumped - 1u] == '\r')) --dumped;
    return append_text(out, cap, used, dump, dumped) && append_text(out, cap, used, "\n", 1u);
}

static bool build_golden(char *out, size_t cap, size_t *used) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    NkUi *small = overlay_ui(960, 600, 1.0f);
    NkOverlayModel model = base_model(1280.0f, 800.0f);
    NkOverlayModel narrow = base_model(960.0f, 600.0f);
    NkOverlayState state;
    bool ok = ui != NULL && small != NULL;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    ok = ok && append_case(out, cap, used, "menu", ui, &state, &model);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, 0u);
    ok = ok && append_case(out, cap, used, "settings-scaling-focused", ui, &state, &model);
    model.scaling = NK_OVERLAY_SCALING_SMOOTH;
    model.hud_on = true;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_HUD);
    ok = ok && append_case(out, cap, used, "settings-smooth-hud-on", ui, &state, &model);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
    ok = ok && append_case(out, cap, used, "controls", ui, &state, &model);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
    ok = ok && append_case(out, cap, used, "controls-960x600", small, &state, &narrow);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_QUIT, 0u);
    ok = ok && append_case(out, cap, used, "quit", ui, &state, &model);
    model.saving = true;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_QUIT, 0u);
    ok = ok && append_case(out, cap, used, "quit-while-saving", ui, &state, &model);
    model.pad_connected = false;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_PAD_LOST);
    ok = ok && append_case(out, cap, used, "pad-lost", ui, &state, &model);
    model.pad_connected = true;
    ok = ok && append_case(out, cap, used, "pad-reconnected", ui, &state, &model);
    {
        /* The developer pages (#314), appended so the cases above keep their bytes. */
        NkOverlayVram vram = synthetic_vram();
        NkOverlayProfile profile = synthetic_profile();
        model.developer = true;
        model.vram = &vram;
        model.profile = &profile;
        nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
        ok = ok && append_case(out, cap, used, "menu-developer", ui, &state, &model);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
        ok = ok && append_case(out, cap, used, "vram-display", ui, &state, &model);
        state.vram.source = NK_OVERLAY_VRAM_TEXTURE;
        state.vram.view = vram.sources[NK_OVERLAY_VRAM_TEXTURE];
        vram.note = "The texture is in main RAM; shown through the texture decoder.";
        ok = ok && append_case(out, cap, used, "vram-texture", ui, &state, &model);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_PROFILE, 0u);
        ok = ok && append_case(out, cap, used, "profile", ui, &state, &model);
        model.vram = NULL;
        model.profile = NULL;
    }
    /* The display rows (#2002), appended so the cases above keep their bytes. */
    model.developer = false;
    model.scaling = NK_OVERLAY_SCALING_SHARP;
    model.hud_on = false;
    model.fullscreen = 2;
    model.pacing = 1 + NK_OVERLAY_PACING_PSP;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_FULLSCREEN);
    ok = ok && append_case(out, cap, used, "settings-display-rows", ui, &state, &model);
    narrow.fullscreen = 1;
    narrow.pacing = 1 + NK_OVERLAY_PACING_UNCAPPED;
    narrow.ace_readout = 2;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_FULLSCREEN);
    ok = ok && append_case(out, cap, used, "settings-display-rows-960x600", small, &state, &narrow);
    {
        /* A keyboard-and-mouse mapping (#1791), described from the profile the window maps
           through, appended so the cases above keep their bytes: the clicks are named the
           way the keyboard column names keys. */
        static NkOverlayControls mouse_controls;
        NkInputProfile mouse_profile;
        nk_input_profile_init_default(&mouse_profile);
        mouse_profile.psp_keys[NK_PSP_BTN_CROSS].primary = NK_HOST_KEY_MOUSE_LEFT;
        mouse_profile.psp_keys[NK_PSP_BTN_CROSS].secondary = nk_host_key_from_name("x");
        mouse_profile.psp_keys[NK_PSP_BTN_RTRIGGER].primary = NK_HOST_KEY_MOUSE_RIGHT;
        mouse_profile.psp_keys[NK_PSP_BTN_TRIANGLE].secondary = NK_HOST_KEY_MOUSE_X2;
        nk_overlay_describe_controls(&mouse_controls, &mouse_profile, NK_UI_PAD_LETTERS_A_SOUTH);
        NkOverlayModel mouse_model = base_model(1280.0f, 800.0f);
        mouse_model.controls = mouse_controls.rows;
        mouse_model.control_count = mouse_controls.count;
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_CONTROLS, 0u);
        ok = ok && append_case(out, cap, used, "controls-mouse-buttons", ui, &state, &mouse_model);
        /* The VRAM viewer on a SR_VRAMDUMP capture (#314), appended so the cases above keep
           their bytes. */
        NkOverlayVram vram = synthetic_vram();
        model.developer = true;
        model.vram = &vram;
        vram.captures = g_captures;
        vram.capture_count = sizeof(g_captures) / sizeof(g_captures[0]);
        nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
        nk_overlay_go(&state, NK_OVERLAY_SCREEN_VRAM, 0u);
        state.vram.chosen = true;
        state.vram.capture = 1;
        state.vram.source = NK_OVERLAY_VRAM_DISPLAY;
        state.vram.view = g_captures[0].sources[NK_OVERLAY_VRAM_DISPLAY];
        ok = ok && append_case(out, cap, used, "vram-capture", ui, &state, &model);
        model.vram = NULL;
        model.developer = false;
    }
    /* The Dump textures row (#1880), on and focused with files saved, at both window sizes,
       appended so the cases above keep their bytes. */
    model.texdump = 2;
    model.texdump_saved = 540u;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_TEXDUMP);
    ok = ok && append_case(out, cap, used, "settings-texdump-on", ui, &state, &model);
    narrow.texdump = 2;
    narrow.texdump_saved = 540u;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_TEXDUMP);
    ok = ok && append_case(out, cap, used, "settings-texdump-on-960x600", small, &state, &narrow);
    /* The Render scale row (#3391) beside every other row of an Enhanced run, focused. */
    model.render_scale = narrow.render_scale = 2;
    model.render_scale_saved = narrow.render_scale_saved = true;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_RENDER_SCALE);
    ok = ok && append_case(out, cap, used, "settings-render-scale", ui, &state, &model);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_SETTINGS, NK_OVERLAY_ID_RENDER_SCALE);
    ok = ok && append_case(out, cap, used, "settings-render-scale-960x600", small, &state, &narrow);
    /* Mark a problem (#3404): its menu entry, its page and what it says after, appended so the
       cases above keep their bytes. */
    model.can_mark = true;
    model.mark_written = true;
    nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
    ok = ok && append_case(out, cap, used, "menu-mark", ui, &state, &model);
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MARK, 0u);
    ok = ok && append_case(out, cap, used, "mark", ui, &state, &model);
    state.marked = true;
    nk_overlay_go(&state, NK_OVERLAY_SCREEN_MARK, NK_OVERLAY_ID_MARK_RESUME);
    ok = ok && append_case(out, cap, used, "mark-written", ui, &state, &model);
    nk_ui_destroy(ui);
    nk_ui_destroy(small);
    return ok;
}

static bool write_golden(const char *path, const char *contents, size_t size) {
    FILE *file = fopen(path, "wb");
    bool ok;
    if (file == NULL) return false;
    ok = fwrite(contents, 1u, size, file) == size;
    if (fclose(file) != 0) ok = false;
    return ok;
}

static void compare_golden(const char *path, const char *actual, size_t actual_size) {
    static char expected[DUMP_CAP];
    FILE *file = fopen(path, "rb");
    size_t expected_size;
    size_t mismatch = 0u;
    if (file == NULL) {
        fprintf(stderr, "FAIL: could not read overlay golden %s\n", path);
        ++failures;
        return;
    }
    expected_size = fread(expected, 1u, sizeof(expected), file);
    fclose(file);
    if (expected_size == actual_size && memcmp(expected, actual, actual_size) == 0) return;
    while (mismatch < expected_size && mismatch < actual_size &&
           expected[mismatch] == actual[mismatch]) {
        ++mismatch;
    }
    fprintf(stderr, "FAIL: %s dump changed at byte %zu (expected=%zu actual=%zu)\n",
            path, mismatch, expected_size, actual_size);
    ++failures;
}

#if defined(NK_UI_SCREEN_CAPTURE) && defined(NK_UI_WITH_SDL) && \
    defined(NK_UI_WITH_SDL_TTF)
/* Every overlay page at the design's three capture sizes, drawn by the
   SDL_Renderer backend with the bundled fonts and the Kenney glyphs, over a
   dark frame standing in for the game, saved as
   <directory>/overlay-<page>-<w>x<h>.bmp for review by eye; then the pause menu
   of a run with every part on (overlay-menu-every-part-<w>x<h>.bmp). */
static int capture_overlay(const char *directory) {
    static const char *const names[NK_OVERLAY_SCREEN_COUNT] = {
        "menu", "settings", "controls", "quit", "pad-lost", "vram", "profile", "mark", "cheats"
    };
    static const struct { int w; int h; float scale; } sizes[] = {
        {960, 600, 1.0f}, {1280, 800, 1.0f}, {1920, 1200, 1.5f}, {960, 544, 1.0f}, {960, 544, 1.5f},
        {960, 544, 2.0f}
    };
    static NkUiPromptImages prompt_images;
    static char every_part[ACE_WORDS_MAX + 40];
    NkUiTtf *ttf = NULL;
    NkUiTextBackend text;
    bool ok = false;
    const char separator =
#if defined(_WIN32) || defined(_WIN64)
        '\\';
#else
        '/';
#endif
    if (SDL_Init(SDL_INIT_VIDEO) == false) {
        fprintf(stderr, "SKIP: SDL video is unavailable for overlay captures: %s\n",
                SDL_GetError());
        return 77;
    }
    ttf = nk_ui_ttf_create(NULL, 0u);
    if (ttf == NULL) {
        fprintf(stderr, "SKIP: SDL3_ttf is unavailable for overlay captures: %s\n",
                nk_ui_ttf_last_error());
        SDL_Quit();
        return 77;
    }
    for (int i = 0; i < NK_UI_FONT_COUNT; ++i) {
        if (!nk_ui_ttf_add_font(ttf, i, nk_ui_font_path(i))) goto done;
    }
    for (int i = 0; i < NK_UI_FONT_COUNT; ++i) {
        if (i == NK_UI_FONT_CJK || i == NK_UI_FONT_KOREAN) continue;
        if (i != NK_UI_FONT_BODY && !nk_ui_ttf_set_fallback(ttf, i, NK_UI_FONT_BODY)) goto done;
        if (!nk_ui_ttf_set_fallback(ttf, i, NK_UI_FONT_CJK)) goto done;
        if (!nk_ui_ttf_set_fallback(ttf, i, NK_UI_FONT_KOREAN)) goto done;
    }
    text = nk_ui_ttf_backend(ttf);
    if (nk_ui_prompt_images_load(&prompt_images) == 0u) goto done;
    if (!every_part_caption(every_part, sizeof(every_part))) goto done;
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); ++s) {
        SDL_Surface *surface = SDL_CreateSurface(sizes[s].w, sizes[s].h, SDL_PIXELFORMAT_RGBA32);
        SDL_Renderer *renderer = surface != NULL ? SDL_CreateSoftwareRenderer(surface) : NULL;
        NkUiSdlr *backend = renderer != NULL ? nk_ui_sdlr_create(renderer, &text) : NULL;
        NkUiConfig config;
        NkUi *ui = NULL;
        NkUiViewport viewport = {sizes[s].w, sizes[s].h, sizes[s].scale, 0, 100, 0.0f, 0.0f};
        NkUiPrefs prefs;
        NkOverlayModel model = base_model((float)sizes[s].w / sizes[s].scale,
                                          (float)sizes[s].h / sizes[s].scale);
        const NkOverlayVram vram = synthetic_vram();
        const NkOverlayProfile profile = synthetic_profile();
        bool size_ok = backend != NULL;
        memset(&config, 0, sizeof(config));
        config.host = NK_UI_HOST_OVERLAY;
        config.text = &text;
        if (size_ok) ui = screen_ui_create(&config);
        size_ok = size_ok && ui != NULL;
        if (size_ok) {
            /* As the overlay host draws it: motion cut, keyboard prompts. */
            memset(&prefs, 0, sizeof(prefs));
            prefs.prompt_style = NK_UI_PROMPT_KEYCAPS;
            prefs.reduce_motion = true;
            nk_ui_set_prefs(ui, &prefs);
            nk_ui_set_viewport(ui, &viewport);
            nk_ui_set_prompt_images(ui, &prompt_images);
            nk_ui_sdlr_set_scale(backend, nk_ui_scale_for_viewport(&viewport).density);
        }
        /* One capture past the pages: the menu as a player sees it with every part on. */
        for (int screen = 0; size_ok && screen <= NK_OVERLAY_SCREEN_COUNT; ++screen) {
            const bool every = screen == NK_OVERLAY_SCREEN_COUNT;
            NkOverlayState state;
            const NkUiDrawList *list = NULL;
            char path[4096];
            int written = snprintf(path, sizeof(path), "%s%coverlay-%s-%dx%d@%d.bmp", directory,
                                   separator, every ? "menu-every-part" : names[screen],
                                   sizes[s].w, sizes[s].h, (int)(sizes[s].scale * 100.0f + 0.5f));
            model.developer = !every;
            model.cheat_count = screen == NK_OVERLAY_SCREEN_CHEATS ? 2 : 0;
            model.cheat_info = cheat_row;
            /* The settings page with every row an Enhanced run has. */
            model.fullscreen = 1;
            model.pacing = 1 + NK_OVERLAY_PACING_PSP;
            model.render_scale = 2;
            model.render_scale_saved = true;
            model.ace_readout = model.texdump = 1;
            model.ace_caption = every ? every_part : NULL;
            model.pad_connected = screen != NK_OVERLAY_SCREEN_PAD_LOST;
            /* The developer pages with what a run gives them. */
            model.vram = &vram;
            model.profile = &profile;
            model.can_mark = true;
            nk_overlay_open(&state, NK_OVERLAY_OPEN_USER);
            state.screen = every ? NK_OVERLAY_SCREEN_MENU : (NkOverlayScreen)screen;
            /* Twice: the focus graph places what the first frame laid out. */
            for (int frame = 0; frame < 2; ++frame) {
                nk_ui_begin(ui, 37.0);
                (void)nk_overlay_frame(ui, &state, &model);
                list = nk_ui_end(ui);
            }
            size_ok = written > 0 && (size_t)written < sizeof(path) && list != NULL &&
                      SDL_SetRenderDrawColor(renderer, 24u, 32u, 44u, 255u) &&
                      SDL_RenderClear(renderer) && nk_ui_sdlr_render(backend, list);
            if (size_ok) {
                SDL_RenderPresent(renderer);
                size_ok = SDL_SaveBMP(surface, path);
            }
        }
        nk_ui_sdlr_destroy(backend);
        nk_ui_destroy(ui);
        if (renderer != NULL) SDL_DestroyRenderer(renderer);
        if (surface != NULL) SDL_DestroySurface(surface);
        if (!size_ok) goto done;
    }
    ok = true;
done:
    if (!ok && SDL_GetError()[0] != '\0') {
        fprintf(stderr, "FAIL: overlay capture failed: %s\n", SDL_GetError());
    }
    nk_ui_prompt_images_free(&prompt_images);
    nk_ui_ttf_destroy(ttf);
    SDL_Quit();
    if (!ok) return 1;
    printf("overlay captures saved in %s\n", directory);
    return 0;
}
#else
static int capture_overlay(const char *directory) {
    (void)directory;
    puts("SKIP: overlay captures need SDL3 and SDL3_ttf headers");
    return 77;
}
#endif

static bool utf8_whole(const char *text, size_t length) {
    size_t i = 0u;
    while (i < length) {
        unsigned char c = (unsigned char)text[i];
        size_t need = c < 0x80u ? 0u : (c & 0xE0u) == 0xC0u ? 1u : (c & 0xF0u) == 0xE0u ? 2u :
                      (c & 0xF8u) == 0xF0u ? 3u : 4u;
        if (need == 4u || length - i - 1u < need) return false;
        for (size_t k = 1u; k <= need; ++k) {
            if (((unsigned char)text[i + k] & 0xC0u) != 0x80u) return false;
        }
        i += need + 1u;
    }
    return true;
}

/* Every byte the eyebrow `id` draws, joined, in `out`; its length, or -1 when none is drawn. */
static int eyebrow_drawn(NkUi *ui, NkUiId id, const char *marker, const char *text, char *out,
                         size_t cap) {
    const NkUiDrawList *list;
    size_t used = 0u;
    bool found = false;
    nk_ui_begin(ui, 0.0);
    nk_overlay_eyebrow(ui, id, marker, text, nk_ui_theme(ui)->muted);
    list = nk_ui_end(ui);
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiTextRun *run;
        if (list->cmd[i].element_id != id || list->cmd[i].kind != NK_UI_DRAW_TEXT) continue;
        run = (const NkUiTextRun *)list->cmd[i].custom;
        for (size_t k = 0u; k < run->length && used + 1u < cap; ++k) out[used++] = run->text[k];
        found = true;
    }
    out[used] = '\0';
    return found ? (int)used : -1;
}

/* Audit 2026-11-17: an eyebrow longer than its 159 bytes is cut on a whole UTF-8 sequence, and
   a marker of any length is cut to the line, never past it. */
static void test_eyebrow_cut(void) {
    NkUi *ui = overlay_ui(1280, 800, 1.0f);
    const NkUiId id = NK_OVERLAY_ID(0x00F001u);
    char text[256];
    char marker[200];
    char drawn[512];
    size_t at = 0u;
    int length;
    if (ui == NULL) return;
    /* "ab" and then two-byte letters: the 155 bytes left after the marker end inside one. */
    text[at++] = 'a';
    text[at++] = 'b';
    while (at + 2u < sizeof(text)) {
        text[at++] = (char)0xC3;
        text[at++] = (char)0xA9;
    }
    text[at] = '\0';
    length = eyebrow_drawn(ui, id, "\xE2\x96\xB8", text, drawn, sizeof(drawn));
    CHECK(length > 0 && length <= 159 && utf8_whole(drawn, (size_t)length),
          "eyebrow: a long text is cut on a whole UTF-8 sequence");
    memset(marker, 'x', sizeof(marker) - 1u);
    marker[sizeof(marker) - 1u] = '\0';
    length = eyebrow_drawn(ui, id, marker, "MARK", drawn, sizeof(drawn));
    CHECK(length > 0 && length <= 159, "eyebrow: a marker longer than the line is cut to it");
    nk_ui_destroy(ui);
}

int main(int argc, char **argv) {
    static char golden[DUMP_CAP];
    size_t golden_size = 0u;
    bool write = argc > 1 && strcmp(argv[1], "--write-goldens") == 0;
    const char *capture_dir = NULL;
    bool built;
    int capture_result = 0;
    for (int i = 1; i < argc; ++i) {
        if (strncmp(argv[i], "--capture-dir=", 14u) == 0) {
            capture_dir = argv[i] + 14u;
        }
    }
    test_menu();
#ifdef NK_PORT_MENU
    test_port_menu();
#endif
    test_settings();
    test_ace();
    test_display_rows();
    test_controls();
    test_controls_long_bindings_fit_their_cells();
    test_quit();
    test_mark_a_problem();
    test_pad_lost();
    test_rooms_over();
    test_running_game();
    test_pages_at_225_percent();
    test_fits_every_window();
    test_narrow_window_pages_complete();
    test_a_small_window_reaches_everything();
    test_controls_tables_side_by_side_need_room();
    test_settings_explanations_have_the_row();
    test_the_controller_dialog_shows_whole();
    test_a_move_to_a_control_in_view_scrolls_nothing();
    test_a_page_opens_at_its_top();
    test_menu_fits_small_windows();
    test_menu_height_sweep();
    test_ace_caption_every_part();
    test_developer_gate();
    test_vram_page();
    test_vram_captures();
    test_vram_clamp();
    test_developer_pages_fit();
    test_describe_controls();
    test_eyebrow_cut();
    built = build_golden(golden, sizeof(golden), &golden_size);
    CHECK(built, "build the overlay golden");
    if (write) {
        /* A failed build or check leaves the tracked golden as it was, not cut short. */
        if (built && failures == 0) {
            CHECK(write_golden(GOLDEN_PATH, golden, golden_size), "write the overlay golden");
        } else {
            fprintf(stderr, "overlay screens: %s not written: the checks above failed\n",
                    GOLDEN_PATH);
        }
    } else {
        compare_golden(GOLDEN_PATH, golden, golden_size);
    }
    if (capture_dir != NULL && failures == 0) {
        capture_result = capture_overlay(capture_dir);
        if (capture_result != 0 && capture_result != 77) ++failures;
    }
    if (failures != 0) {
        fprintf(stderr, "overlay screens: %d failure(s)\n", failures);
        return 1;
    }
    /* Captures were asked for and none were made: a SKIP, not a PASS. */
    if (capture_result == 77) {
        printf("overlay screens: SKIP (the checks passed; captures were not made)\n");
        return 77;
    }
    printf("overlay screens: PASS\n");
    return 0;
}

/* Ace Mode's launch line and words (pure C), for test_ace_caption_every_part: included last so
   nothing it brings in reaches the tests above. On Windows it includes <windows.h>, kept lean:
   the socket headers declare a bind() of their own. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include "../../src/rt/ace.c"
