/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* realpath() is XSI rather than base POSIX: -std=c99 on glibc declares it only with this. */
#ifndef _XOPEN_SOURCE
#define _XOPEN_SOURCE 700
#endif
/* setenv/unsetenv are POSIX: without this, -std=c99 on glibc leaves them undeclared. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "input_settings.h"
#include "nk_input_profile.h"
#include "nk_platform.h"
#include "native_test_isolation.h"

/* The per-run root setup and its recursive cleanup run inside assert(); keep
 * them even in a build that defines NDEBUG (#735). */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* A file in this run's own temporary folder, so that two runs at once in one checkout never share
 * one; the folder goes at exit. The name lives as long as the block that asks for it. */
#define RUN_FILE(leaf) run_file((char[NK_MAX_PATH]){0}, (leaf))
static const char *run_file(char *out, const char *leaf) {
    int written = snprintf(out, NK_MAX_PATH, "%s/%s", native_test_get_root(), leaf);
    assert(written > 0 && written < NK_MAX_PATH);
    return out;
}

#if defined(_WIN32) || defined(_WIN64)
#include <direct.h>
#include <windows.h>
#include <wchar.h>
#define test_rmdir _rmdir
#else
#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define test_rmdir rmdir
#endif

static void test_setenv(const char *name, const char *val) {
    native_test_set_env(name, val);
}

/* Model IDs from SDL release-3.4.22, src/joystick/controller_list.h.
   The Windows family names and XInput placeholder come from #4312. */
static void test_controller_name(void) {
    static const struct {
        const char *reported;
        uint16_t vendor, product;
        const char *expected;
    } cases[] = {
        {"Xbox One Controller", 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"Xbox One Game Controller", 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"Xbox One Controller", 0x045e, 0x0b05, "Xbox Elite Series 2"},
        {"Xbox One Controller", 0x045e, 0x0b22, "Xbox Elite Series 2"},
        {"Xbox Elite Wireless Controller", 0x045e, 0x0b05, "Xbox Elite Series 2"},
        {NULL, 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"", 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"Generic Gamepad", 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"Xbox Wireless Controller", 0x045e, 0x0b00, "Xbox Elite Series 2"},
        {"Xbox One Controller", 0x045e, 0x0b12, "Xbox Series Controller"},
        {"Gamepad", 0x045e, 0x0b13, "Xbox Series Controller"},
        {"Wireless Controller", 0x054c, 0x05c4, "DualShock 4"},
        {"Controller", 0x054c, 0x09cc, "DualShock 4"},
        {"Wireless Controller", 0x054c, 0x0ba0, "DualShock 4"},
        {"Wireless Controller", 0x054c, 0x0ce6, "DualSense"},
        {"PS5 Controller", 0x054c, 0x0df2, "DualSense Edge"},
        {"Pro Controller", 0x057e, 0x2009, "Nintendo Switch Pro Controller"},
        {"Wireless Controller", 0x045e, 0x0ce6, "Wireless Controller"},
        {"Wireless Controller", 0x054c, 0xffff, "Wireless Controller"},
        {"8BitDo Lite 2", 0x057e, 0x2009, "8BitDo Lite 2"},
        /* Keep a specific SDL name even for a recognized pair. */
        {"Xbox One Elite 2 Controller", 0x045e, 0x0b00, "Xbox One Elite 2 Controller"},
        {"Xbox One Controller Custom", 0x045e, 0x0b00, "Xbox One Controller Custom"},
        {"Xbox Elite Wireless Controller Series 2", 0x045e, 0x0b05,
         "Xbox Elite Wireless Controller Series 2"},
        /* The original Elite, another vendor and missing IDs do not identify a Series 2. */
        {"Xbox One Controller", 0x045e, 0x02e3, "Xbox One Controller"},
        {"Xbox One Controller", 0x1234, 0x0b00, "Xbox One Controller"},
        {"Xbox One Controller", 0, 0x0b00, "Xbox One Controller"},
        {"Xbox One Controller", 0x045e, 0, "Xbox One Controller"},
        {"Xbox Elite Wireless Controller", 0x045e, 0x02e3, "Xbox Elite Wireless Controller"},
        {"Xbox Elite Wireless Controller", 0x1234, 0x0b05, "Xbox Elite Wireless Controller"},
        {"Xbox Elite Wireless Controller", 0, 0, "Xbox Elite Wireless Controller"},
        {"Studio Pad", 0, 0, "Studio Pad"},
        /* 02ff stands for any Xbox One pad that comes through XInput, an Elite Series 2 on a
           USB cable among them (#4312): no name may be made from it. */
        {"Xbox One Controller", 0x045e, 0x02ff, "Xbox One Controller"},
        {NULL, 0x045e, 0x02ff, ""},
        {"", 0x045e, 0x02ff, ""},
        /* Unnamed pads use the localized fallback in each UI context. */
        {NULL, 0, 0, ""},
        {"", 0, 0, ""},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const char *name = nk_pad_model_name(cases[i].reported, cases[i].vendor,
                                             cases[i].product);
        assert(strcmp(name, cases[i].expected) == 0);
    }
}

/* #4312, the owner's USB measurement: XInput gave 045e:02ff and Windows.Gaming.Input
   gave 045e:0b00. The other lists are synthetic. */
static void test_controller_name_from_listed_ids(void) {
    static const struct {
        uint16_t vendor, product;
        uint16_t vendors[2], products[2];
        size_t listed, pads;
        uint16_t expected;
    } cases[] = {
        {0x045e, 0x02ff, {0x045e}, {0x0b00}, 1, 1, 0x0b00},
        {0x045e, 0x02ff, {0x054c, 0x045e}, {0x0ce6, 0x0b05}, 2, 1, 0x0b05},
        {0x045e, 0x02ff, {0x045e}, {0x0b12}, 1, 1, 0x0b12},
        {0x045e, 0x02ff, {0x045e}, {0x0b00}, 1, 2, 0x02ff},
        {0x045e, 0x02ff, {0x045e}, {0x0b00}, 1, 0, 0x02ff},
        {0x045e, 0x02ff, {0x045e, 0x045e}, {0x0b00, 0x0b12}, 2, 1, 0x02ff},
        {0x045e, 0x02ff, {0x045e, 0x045e}, {0x0b00, 0x0b00}, 2, 1, 0x02ff},
        {0x045e, 0x02ff, {0}, {0}, 0, 1, 0x02ff},
        {0x045e, 0x02ff, {0x24c6}, {0x543a}, 1, 1, 0x02ff},
        {0x045e, 0x02ff, {0x045e}, {0}, 1, 1, 0x02ff},
        {0x045e, 0x02ff, {0, 0x045e}, {0, 0x0b00}, 2, 1, 0x02ff},
        {0x045e, 0x0b12, {0x045e}, {0x0b00}, 1, 1, 0x0b12},
        {0x045e, 0x0b05, {0x045e}, {0x0b12}, 1, 0, 0x0b05},
        {0x1234, 0x02ff, {0x045e}, {0x0b00}, 1, 1, 0x02ff},
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        uint16_t product = nk_pad_listed_product(
            cases[i].vendor, cases[i].product, cases[i].vendors, cases[i].products,
            cases[i].listed, cases[i].pads);
        assert(product == cases[i].expected);
        const char *name = nk_pad_model_name("Xbox One Controller", cases[i].vendor,
                                             product);
        const char *expected = product == 0x0b12 ? "Xbox Series Controller" :
                               product == 0x0b00 || product == 0x0b05 ? "Xbox Elite Series 2" :
                               "Xbox One Controller";
        assert(strcmp(name, expected) == 0);
    }
    assert(nk_pad_listed_product(0x045e, 0x02ff, NULL, NULL, 1, 1) == 0x02ff);
    assert(!nk_pad_needs_model("Studio Pad", 0x045e, 0x02ff));
    assert(!nk_pad_needs_model("Xbox One Controller", 0x045e, 0x0b12));
    assert(nk_pad_needs_model("Xbox One Controller", 0x045e, 0x02ff));
}

static void test_controller_display_name(void) {
    const NkPadIdentity pads[] = {
        {9, "Xbox One Controller", 0x045e, 0x0b00},
        {3, "Xbox Elite Series 2", 0, 0},
        {2, "Xbox One Controller", 0x045e, 0x02ff},
        {5, NULL, 0, 0}, {6, "", 0, 0}
    };
    const char *expected[] = {"#2 Xbox Elite Series 2", "#1 Xbox Elite Series 2",
                              "Xbox One Controller", "#1 controller", "#2 controller"};
    char label[64];
    for (size_t i = 0; i < sizeof(pads) / sizeof(*pads); ++i) {
        nk_pad_display_name(pads[i], pads, 5, "controller", label, sizeof(label));
        assert(strcmp(label, expected[i]) == 0);
    }
    /* Settings then says that a controller is connected, in its own words. */
    nk_pad_display_name(pads[3], pads, 4, "controller", label, sizeof(label));
    assert(strcmp(label, "") == 0);

    /* A saved binding still works after the model is identified and a peer arrives. */
    const char *path = RUN_FILE("named_pad.json");
    InputSettingsState state, loaded;
    input_settings_init(&state);
    strcpy(state.profile.guid, "030000005e040000000b000000000000");
    strcpy(state.profile.name_hint, pads[0].name);
    state.profile.psp_buttons[NK_PSP_BTN_CROSS].primary =
        (NkBindingSource){NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_MISC1, 0};
    assert(input_settings_save(&state, path) == NK_OK);
    for (size_t count = 1; count <= 2; ++count) {
        nk_pad_display_name(pads[0], pads, count, "controller", label, sizeof(label));
        assert(strcmp(label, count == 1 ? "Xbox Elite Series 2" : expected[0]) == 0);
        assert(input_settings_load(&loaded, path) == NK_OK);
        assert(strcmp(loaded.profile.guid, state.profile.guid) == 0);
        assert(strcmp(loaded.profile.name_hint, "Xbox One Controller") == 0);
        bool buttons[NK_HOST_BUTTON_COUNT] = {[NK_HOST_BUTTON_MISC1] = true};
        int16_t axes[NK_HOST_AXIS_COUNT] = {0};
        assert(nk_input_profile_eval_buttons(&loaded.profile, buttons, axes) == NK_PSP_BTN_CROSS_BIT);
    }
}

/* What a pad can report: no line break or escape code reaches the log, a long name is cut between
   characters, and a name with nothing to show counts as none. */
static void test_controller_display_name_of_odd_names(void) {
    char letters[200], kana[200] = "", label[64];
    memset(letters, 'A', sizeof(letters) - 1u);
    letters[sizeof(letters) - 1u] = '\0';
    for (int i = 0; i < 40; ++i) strcat(kana, "\xE3\x82\xA2");
    const struct { const char *reported, *alone, *second; } cases[] = {
        {"Pad\n[PLAYER] made up", "Pad[PLAYER] made up", "#2 Pad[PLAYER] made up"},
        {"\x1b[31mRed\a pad\x7f", "[31mRed pad", "#2 [31mRed pad"},
        {"a\xFF" "b\xC2\x9B" "c\xC3", "abc", "#2 abc"},
        {"  Studio  Pad \r\n", "Studio  Pad", "#2 Studio  Pad"},
        {"Man\xC3\xA9ttan", "Man\xC3\xA9ttan", "#2 Man\xC3\xA9ttan"},
        {" \t ", "", "#2 controller"},
        {"%s%n #1", "%s%n #1", "#2 %s%n #1"},
        {letters, NULL, NULL},
        {kana, NULL, NULL}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); ++i) {
        const NkPadIdentity pads[] = {{4, cases[i].reported, 1, 1}, {7, cases[i].reported, 1, 1}};
        nk_pad_display_name(pads[1], pads + 1, 1, "controller", label, sizeof(label));
        if (cases[i].alone) assert(strcmp(label, cases[i].alone) == 0);
        else assert(strlen(label) == 63u && strncmp(label, cases[i].reported, 63u) == 0);
        nk_pad_display_name(pads[1], pads, 2, "controller", label, sizeof(label));
        if (cases[i].second) assert(strcmp(label, cases[i].second) == 0);
        else assert(strlen(label) == 63u && strncmp(label, "#2 ", 3u) == 0 &&
                    strncmp(label + 3, cases[i].reported, 60u) == 0);
    }
    /* 62 bytes of room hold 20 characters of three bytes, not a piece of the next. */
    nk_pad_display_name((NkPadIdentity){1, kana, 0, 0}, NULL, 0, "controller", label, 63);
    assert(strlen(label) == 60u);

    /* Names that look the same are the same name, and a name of blanks is no name. */
    const NkPadIdentity alike[][2] = {
        {{4, "Studio Pad", 1, 1}, {7, "Studio\n Pad ", 1, 2}}, {{4, NULL, 1, 1}, {7, " ", 1, 2}},
        {{4, " ", 0x054c, 0x0ce6}, {7, "DualSense", 1, 1}}
    };
    const char *const second[] = {"#2 Studio Pad", "#2 controller", "#2 DualSense"};
    for (size_t i = 0; i < sizeof(alike) / sizeof(*alike); ++i) {
        nk_pad_display_name(alike[i][1], alike[i], 2, "controller", label, sizeof(label));
        assert(strcmp(label, second[i]) == 0);
    }
    /* Too little room for the number itself: nothing is written past the end. */
    for (size_t size = 1; size <= 4; ++size) {
        memset(label, '~', sizeof(label));
        nk_pad_display_name(alike[0][1], alike[0], 2, "controller", label, size);
        assert(strlen(label) == size - 1u && label[size] == '~');
    }
}

/* -----------------------------------------------------------------------------
 * 1. Default Load
 * -------------------------------------------------------------------------- */
static void test_default_load(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 1: Default load when file is missing...\n");

    InputSettingsState state;
    input_settings_init(&state);

    /* Resolved default profile path must live inside temporary test root */
    assert(state.profile_path[0] != '\0');
    assert(native_test_path_within(state.profile_path, native_test_get_root()));
    if (native_test_get_real_config_probe()[0]) {
        assert(!native_test_path_within(state.profile_path, native_test_get_real_config_probe()));
    }

    /* Point to non-existent file */
    NkResult res = input_settings_load(&state, RUN_FILE("nonexistent_profile_12345.json"));
    assert(res == NK_OK);
    assert(!state.loaded_from_file);
    assert(!state.has_load_diagnostic);
    assert(state.load_diagnostic[0] == '\0');
    assert(state.profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(state.profile.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    assert(!input_settings_has_conflicts(&state));

    /* Every control has a name and, in the controller's words, a binding */
    for (int i = 0; i < INPUT_CONTROL_TOTAL_COUNT; i++) {
        const char *name = input_settings_control_name(i);
        assert(name != NULL && strlen(name) > 0);
        char binding_str[128] = {0};
        input_settings_format_binding(&state, i, binding_str, sizeof(binding_str));
        assert(strlen(binding_str) > 0);
    }
    /* Audit 2026-11-17: the stick's four directions have keys only. Failing before: their
     * indices 15-18 read psp_buttons[15..18], past its 14 entries, and printed whatever
     * lay there (the menu navigation bindings). */
    for (int i = INPUT_CONTROL_STICK_UP; i <= INPUT_CONTROL_STICK_RIGHT; i++) {
        char binding_str[128] = {0};
        input_settings_format_binding(&state, i, binding_str, sizeof(binding_str));
        assert(strcmp(binding_str, "None") == 0);
    }

    printf("[INPUT_SETTINGS_TEST] Subtest 1 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 1b. Binding words fit their button
 * The walkthrough saw three Controls-page buttons end in "...": the default L and R
 * read "Left Bumper (LB / L1) / Left Trigger (LT / L2)". Every default binding, in
 * either device's words, and every single input stay within the characters the
 * button shows whole.
 * -------------------------------------------------------------------------- */
static void check_binding_words(const char *what, const char *words) {
    if (strlen(words) > INPUT_SETTINGS_BINDING_TEXT_MAX) {
        printf("[INPUT_SETTINGS_TEST] %s: \"%s\" is %zu characters, more than %d\n", what, words,
               strlen(words), INPUT_SETTINGS_BINDING_TEXT_MAX);
    }
    assert(strlen(words) <= INPUT_SETTINGS_BINDING_TEXT_MAX);
}

static void test_binding_words_fit(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 1b: Binding words fit their button...\n");
    InputSettingsState state;
    char words[128];
    input_settings_init(&state);
    for (int i = 0; i < INPUT_CONTROL_DIGITAL_COUNT; i++) {
        input_settings_format_binding(&state, i, words, sizeof(words));
        check_binding_words(input_settings_control_name(i), words);
        input_settings_format_key_binding(&state, i, words, sizeof(words));
        check_binding_words(input_settings_control_name(i), words);
    }
    NkDigitalBinding *select = &state.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT];
    memset(&select->secondary, 0, sizeof(select->secondary));
    select->secondary.type = NK_BINDING_NONE;
    /* Every pad family's words (#4987), and the default L and R's two inputs in them. */
    for (int names = 0; names < INPUT_PAD_NAMES_COUNT; names++) {
        input_settings_set_pad_names(&state, (InputPadNames)names);
        input_settings_format_binding(&state, INPUT_CONTROL_BTN_LTRIGGER, words, sizeof(words));
        check_binding_words("the default L", words);
        input_settings_format_binding(&state, INPUT_CONTROL_BTN_RTRIGGER, words, sizeof(words));
        check_binding_words("the default R", words);
        for (int button = 0; button < NK_HOST_BUTTON_COUNT; button++) {
            select->primary.type = NK_BINDING_HOST_BUTTON;
            select->primary.index = button;
            input_settings_format_binding(&state, INPUT_CONTROL_BTN_SELECT, words, sizeof(words));
            check_binding_words("a host button", words);
        }
        for (int axis = 0; axis < NK_HOST_AXIS_COUNT; axis++) {
            static const NkBindingSourceType kinds[] = {NK_BINDING_HOST_TRIGGER,
                                                        NK_BINDING_HOST_AXIS_POS,
                                                        NK_BINDING_HOST_AXIS_NEG};
            for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
                select->primary.type = kinds[k];
                select->primary.index = axis;
                input_settings_format_binding(&state, INPUT_CONTROL_BTN_SELECT, words,
                                              sizeof(words));
                check_binding_words("a host axis", words);
            }
        }
    }
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_NEUTRAL);
    /* A mouse button (#1791) alone, and beside Space, either way round. Like two long key
     * names, a click beside a long key ("Middle Click / Page Down") may end in "...". */
    for (int key = NK_HOST_KEY_MOUSE_FIRST; key < NK_HOST_KEY_LIMIT; key++) {
        state.profile.psp_keys[NK_PSP_BTN_CROSS].primary = key;
        state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary = NK_HOST_KEY_NONE;
        input_settings_format_key_binding(&state, INPUT_CONTROL_BTN_CROSS, words, sizeof(words));
        check_binding_words("a mouse button", words);
        state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary = nk_host_key_from_name("space");
        input_settings_format_key_binding(&state, INPUT_CONTROL_BTN_CROSS, words, sizeof(words));
        check_binding_words("a mouse button and a key", words);
        state.profile.psp_keys[NK_PSP_BTN_CROSS].primary = nk_host_key_from_name("space");
        state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary = key;
        input_settings_format_key_binding(&state, INPUT_CONTROL_BTN_CROSS, words, sizeof(words));
        check_binding_words("a key and a mouse button", words);
    }
    printf("[INPUT_SETTINGS_TEST] Subtest 1b PASSED!\n");
}

/* #4987: the binding words name a pad's inputs the way that pad's family does, the
 * names the pause menu's Controls table gives them (src/rt/overlay/overlay_controls.c),
 * and a pad of no known family keeps the label with its other name in brackets.
 * Failing before: every pad read in Xbox words ("A (Cross)", "Back (Select)"). */
static void test_binding_words_follow_the_pad(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 1c: Binding words follow the pad's family...\n");
    static const struct {
        NkBindingSource source;
        const char *words[INPUT_PAD_NAMES_COUNT]; /* neutral, A south, A east, shapes */
    } cases[] = {
#define PAD_BUTTON(id) {NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_##id, 0}
#define PAD_TRIGGER(id) {NK_BINDING_HOST_TRIGGER, NK_HOST_AXIS_##id##_TRIGGER, 0}
#define EVERY_PAD(name) {name, name, name, name}
        {PAD_BUTTON(SOUTH), {"A (Cross)", "A", "B", "Cross"}},
        {PAD_BUTTON(EAST), {"B (Circle)", "B", "A", "Circle"}},
        {PAD_BUTTON(WEST), {"X (Square)", "X", "Y", "Square"}},
        {PAD_BUTTON(NORTH), {"Y (Triangle)", "Y", "X", "Triangle"}},
        {PAD_BUTTON(BACK), {"Back (Select)", "View", "Minus", "Create"}},
        {PAD_BUTTON(GUIDE), {"Guide (Home)", "Guide", "Home", "PS button"}},
        {PAD_BUTTON(START), {"Start", "Menu", "Plus", "Options"}},
        {PAD_BUTTON(LEFT_STICK), {"Left stick click", "LS", "Left stick click", "L3"}},
        {PAD_BUTTON(RIGHT_STICK), {"Right stick click", "RS", "Right stick click", "R3"}},
        {PAD_BUTTON(LEFT_SHOULDER), {"LB (L1)", "LB", "L", "L1"}},
        {PAD_BUTTON(RIGHT_SHOULDER), {"RB (R1)", "RB", "R", "R1"}},
        {PAD_BUTTON(DPAD_UP), EVERY_PAD("D-pad up")},
        {PAD_BUTTON(DPAD_DOWN), EVERY_PAD("D-pad down")},
        {PAD_BUTTON(DPAD_LEFT), EVERY_PAD("D-pad left")},
        {PAD_BUTTON(DPAD_RIGHT), EVERY_PAD("D-pad right")},
        {PAD_BUTTON(MISC1), {"Misc button", "Share", "Capture", "Mic"}},
        {PAD_BUTTON(RIGHT_PADDLE1), EVERY_PAD("Right paddle 1")},
        {PAD_BUTTON(LEFT_PADDLE1), EVERY_PAD("Left paddle 1")},
        {PAD_BUTTON(RIGHT_PADDLE2), EVERY_PAD("Right paddle 2")},
        {PAD_BUTTON(LEFT_PADDLE2), EVERY_PAD("Left paddle 2")},
        {PAD_BUTTON(TOUCHPAD), EVERY_PAD("Touchpad")},
        {PAD_TRIGGER(LEFT), {"LT (L2)", "LT", "ZL", "L2"}},
        {PAD_TRIGGER(RIGHT), {"RT (R2)", "RT", "ZR", "R2"}}
#undef PAD_BUTTON
#undef PAD_TRIGGER
#undef EVERY_PAD
    };
    _Static_assert(sizeof(cases) / sizeof(cases[0]) == NK_HOST_BUTTON_COUNT + 2,
                   "every pad button and both triggers have a row");
    InputSettingsState state;
    char words[128];
    input_settings_init(&state);
    assert(state.pad_names == INPUT_PAD_NAMES_NEUTRAL);
    NkDigitalBinding *bind = &state.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT];
    bind->secondary.type = NK_BINDING_NONE;
    bind->secondary.index = 0;
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        bind->primary = cases[c].source;
        for (int names = 0; names < INPUT_PAD_NAMES_COUNT; names++) {
            input_settings_set_pad_names(&state, (InputPadNames)names);
            input_settings_format_binding(&state, INPUT_CONTROL_BTN_SELECT, words, sizeof(words));
            if (strcmp(words, cases[c].words[names]) != 0) {
                printf("[INPUT_SETTINGS_TEST] pad names %d: \"%s\", expected \"%s\"\n", names,
                       words, cases[c].words[names]);
            }
            assert(strcmp(words, cases[c].words[names]) == 0);
        }
    }
    /* A stick direction on a control, and the stick itself. */
    static const char *const axes[] = {"Left stick X +", "Left stick Y +", "Right stick X +",
                                       "Right stick Y +"};
    for (int axis = NK_HOST_AXIS_LEFTX; axis <= NK_HOST_AXIS_RIGHTY; axis++) {
        bind->primary = (NkBindingSource){NK_BINDING_HOST_AXIS_POS, axis, 0};
        input_settings_format_binding(&state, INPUT_CONTROL_BTN_SELECT, words, sizeof(words));
        assert(strcmp(words, axes[axis - NK_HOST_AXIS_LEFTX]) == 0);
    }
    input_settings_format_binding(&state, INPUT_CONTROL_ANALOG_STICK, words, sizeof(words));
    assert(strncmp(words, "Left stick (DZ: ", 16) == 0);
    /* The default L and R, two inputs each, in the pad's words. */
    input_settings_init(&state);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_SHAPES);
    input_settings_format_binding(&state, INPUT_CONTROL_BTN_LTRIGGER, words, sizeof(words));
    assert(strcmp(words, "L1 / L2") == 0);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_A_EAST);
    input_settings_format_binding(&state, INPUT_CONTROL_BTN_RTRIGGER, words, sizeof(words));
    assert(strcmp(words, "R / ZR") == 0);
    /* A value past the families is an unknown pad. */
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_COUNT);
    assert(state.pad_names == INPUT_PAD_NAMES_NEUTRAL);
    /* The note after a binding names the inputs the same way. */
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_SHAPES);
    NkBindingSource east = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_EAST, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_TRIANGLE, east));
    assert(strcmp(state.note, "PSP Circle now uses Triangle, not Circle.") == 0);
    /* So does the note for a control left with its other input. */
    input_settings_init(&state);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_SHAPES);
    state.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT].primary.type = NK_BINDING_NONE;
    NkBindingSource l1 = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_SHOULDER, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_SELECT, l1));
    assert(strcmp(state.note, "PSP L trigger (L1) keeps L2, not L1.") == 0);
    /* A conflict found before the page named the pad, as a saved mapping's is when it is
     * loaded, is described in the pad's words too, and again when the pad changes. */
    input_settings_init(&state);
    state.profile.psp_buttons[INPUT_CONTROL_BTN_SQUARE].primary =
        state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary;
    input_settings_refresh_conflicts(&state);
    assert(strcmp(input_settings_get_conflict_summary(&state),
                  "Conflict: PSP Cross and Square both use A (Cross)") == 0);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_SHAPES);
    assert(input_settings_get_conflict_count(&state) == 1);
    assert(strcmp(input_settings_get_conflict_summary(&state),
                  "Conflict: PSP Cross and Square both use Cross") == 0);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_A_EAST);
    assert(strcmp(input_settings_get_conflict_summary(&state),
                  "Conflict: PSP Cross and Square both use B") == 0);
    printf("[INPUT_SETTINGS_TEST] Subtest 1c PASSED!\n");
}

/* #5091: Live input names a held button the way the pad prints it, never by its profile
 * name ("south", "left_shoulder"), and so do the binding rows for the paddles. Failing
 * before: the paddles read "right_paddle1" and so on in every family, on the rows and in
 * Live input, which printed every button by its profile name. */
static void test_pad_button_names_are_plain(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 1d: Every pad button has a plain name...\n");
    InputSettingsState state;
    char words[128];
    input_settings_init(&state);
    for (int names = 0; names < INPUT_PAD_NAMES_COUNT; names++) {
        input_settings_set_pad_names(&state, (InputPadNames)names);
        for (int button = 0; button < NK_HOST_BUTTON_COUNT; button++) {
            const char *name = input_settings_pad_button_name(&state, button);
            if (strcmp(name, nk_host_button_name((NkHostGamepadButton)button)) == 0) {
                printf("[INPUT_SETTINGS_TEST] pad names %d: button %d is \"%s\"\n", names, button,
                       name);
            }
            assert(name[0] != '\0');
            assert(strcmp(name, nk_host_button_name((NkHostGamepadButton)button)) != 0);
            assert(strlen(name) <= INPUT_SETTINGS_BINDING_TEXT_MAX);
        }
    }
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_SHAPES);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_SOUTH), "Cross") == 0);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_RIGHT_SHOULDER), "R1") == 0);
    input_settings_set_pad_names(&state, INPUT_PAD_NAMES_A_SOUTH);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_SOUTH), "A") == 0);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_LEFT_SHOULDER), "LB") == 0);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_RIGHT_PADDLE1),
                  "Right paddle 1") == 0);
    assert(strcmp(input_settings_pad_button_name(&state, NK_HOST_BUTTON_LEFT_PADDLE2),
                  "Left paddle 2") == 0);
    /* A paddle on a binding row. */
    NkBindingSource paddle = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_RIGHT_PADDLE2, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_HOLD, paddle));
    input_settings_format_binding(&state, INPUT_CONTROL_BTN_HOLD, words, sizeof(words));
    assert(strcmp(words, "Right paddle 2") == 0);
    /* No state names an unknown pad's buttons. */
    assert(strcmp(input_settings_pad_button_name(NULL, NK_HOST_BUTTON_SOUTH), "A (Cross)") == 0);
    printf("[INPUT_SETTINGS_TEST] Subtest 1d PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 2. Corrupt File -> Defaults + Diagnostic
 * -------------------------------------------------------------------------- */
static void test_corrupt_file_load_diagnostic(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 2: Corrupt file gives defaults + diagnostic...\n");

    const char *corrupt_path = RUN_FILE("test_corrupt_profile.json");
    FILE *f = fopen(corrupt_path, "wb");
    assert(f != NULL);
    fputs("{\n  \"schema_version\": 999,\n  \"invalid\": true\n}\n", f);
    fclose(f);

    InputSettingsState state;
    NkResult res = input_settings_load(&state, corrupt_path);
    assert(res != NK_OK);
    assert(state.loaded_from_file);
    assert(state.has_load_diagnostic);
    assert(strlen(state.load_diagnostic) > 0);
    /* Falls back to safe defaults */
    assert(state.profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    assert(!input_settings_has_conflicts(&state));

    remove(corrupt_path);
    printf("[INPUT_SETTINGS_TEST] Subtest 2 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 3. Bind / Rebind and Capture
 * -------------------------------------------------------------------------- */
static void test_bind_rebind_and_capture(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 3: Bind, rebind, and interactive capture...\n");

    InputSettingsState state;
    input_settings_init(&state);

    /* Direct assign */
    NkBindingSource src_north = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_NORTH, 0 };
    bool ok = input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, src_north);
    assert(ok);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.type == NK_BINDING_HOST_BUTTON);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.index == NK_HOST_BUTTON_NORTH);

    /* Test capture workflow */
    assert(!input_settings_is_capturing(&state));
    ok = input_settings_start_capture(&state, INPUT_CONTROL_BTN_TRIANGLE);
    assert(ok);
    assert(input_settings_is_capturing(&state));
    assert(input_settings_get_capture_control(&state) == INPUT_CONTROL_BTN_TRIANGLE);
    assert(input_settings_get_capture_remaining_ms(&state) == INPUT_SETTINGS_CAPTURE_TIMEOUT_MS);

    /* Advance time */
    bool still_capturing = input_settings_update_capture(&state, 1000);
    assert(still_capturing);
    assert(input_settings_get_capture_remaining_ms(&state) == INPUT_SETTINGS_CAPTURE_TIMEOUT_MS - 1000);

    /* Feed capture input */
    NkBindingSource src_west = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_WEST, 0 };
    ok = input_settings_feed_capture_source(&state, src_west);
    assert(ok);
    assert(!input_settings_is_capturing(&state));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_TRIANGLE].primary.index == NK_HOST_BUTTON_WEST);

    /* Test capture cancel */
    input_settings_start_capture(&state, INPUT_CONTROL_BTN_CIRCLE);
    assert(input_settings_is_capturing(&state));
    input_settings_cancel_capture(&state);
    assert(!input_settings_is_capturing(&state));
    assert(input_settings_get_capture_control(&state) == -1);

    /* Test capture timeout */
    input_settings_start_capture(&state, INPUT_CONTROL_BTN_CIRCLE);
    still_capturing = input_settings_update_capture(&state, 6000);
    assert(!still_capturing);
    assert(!input_settings_is_capturing(&state));

    printf("[INPUT_SETTINGS_TEST] Subtest 3 PASSED!\n");
}

/* Audit 2026-11-17: SDL3 numbers gamepad buttons past NK_HOST_BUTTON_COUNT (MISC2 to MISC6
 * on paddle and third-party pads), and the player hands a captured press over as SDL's raw
 * index. Failing before: the out-of-range button became the control's binding (shown as
 * unknown), the control that held it lost its input, and the profile then refused to save.
 * Now the press is refused with a note and nothing changes. */
static void test_capture_refuses_a_button_outside_the_profile(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest: a captured button outside the profile is refused\n");
    InputSettingsState state;
    input_settings_init(&state);
    const NkDigitalBinding before = state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS];
    const NkInputProfile profile_before = state.profile;
    char diag[256];

    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_CROSS));
    NkBindingSource extra = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_COUNT, 0 };
    assert(!input_settings_feed_capture_source(&state, extra));
    assert(!input_settings_is_capturing(&state));
    assert(memcmp(&state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS], &before,
                  sizeof(before)) == 0);
    assert(memcmp(&state.profile, &profile_before, sizeof(profile_before)) == 0);
    assert(state.note_error && state.note[0] != '\0');
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);

    /* A negative index and an axis past the host's axes are refused the same way. */
    NkBindingSource negative = { NK_BINDING_HOST_BUTTON, -1, 0 };
    assert(!input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, negative));
    NkBindingSource axis = { NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_COUNT, 0 };
    assert(!input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, axis));
    assert(memcmp(&state.profile, &profile_before, sizeof(profile_before)) == 0);

    /* The last button the profile knows still binds. */
    NkBindingSource last = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_COUNT - 1, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, last));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.index ==
           NK_HOST_BUTTON_COUNT - 1);
    assert(!state.note_error);
}

/* #4984: a game never receives the Guide button (the PS button, the Xbox button): the
 * window takes it as the pause button. Failing before: a captured Guide became the
 * control's binding, a PSP button that did nothing and opened the pause menu. Now the
 * press is refused with a note naming why, and the control keeps what it had. */
static void test_capture_refuses_guide(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest: a captured Guide button is refused\n");
    InputSettingsState state;
    input_settings_init(&state);
    const NkInputProfile profile_before = state.profile;
    NkBindingSource guide = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_GUIDE, 0 };

    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_CROSS));
    assert(!input_settings_feed_capture_source(&state, guide));
    assert(!input_settings_is_capturing(&state));
    assert(memcmp(&state.profile, &profile_before, sizeof(profile_before)) == 0);
    assert(!state.dirty);
    assert(state.note_error);
    assert(strcmp(state.note, "That button opens the pause menu. Choose another one.") == 0);

    /* Binding it to HOME, which the default leaves unbound, is refused the same way. */
    assert(!input_settings_assign_binding(&state, INPUT_CONTROL_BTN_HOME, guide));
    assert(memcmp(&state.profile, &profile_before, sizeof(profile_before)) == 0);

    /* The next button the user presses still binds, and clears the note. */
    NkBindingSource touchpad = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_TOUCHPAD, 0 };
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_HOME));
    assert(input_settings_feed_capture_source(&state, touchpad));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary.index ==
           NK_HOST_BUTTON_TOUCHPAD);
    assert(!state.note_error && state.note[0] == '\0');

    /* Guide's number is also the right trigger's: only the button is refused. */
    const NkBindingSource same_number[] = {
        { NK_BINDING_HOST_TRIGGER, NK_HOST_AXIS_RIGHT_TRIGGER, 0 },
        { NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_RIGHT_TRIGGER, 0 },
    };
    assert((int)NK_HOST_AXIS_RIGHT_TRIGGER == (int)NK_HOST_BUTTON_GUIDE);
    for (size_t i = 0; i < sizeof(same_number) / sizeof(same_number[0]); ++i) {
        input_settings_init(&state);
        assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_HOME));
        assert(input_settings_feed_capture_source(&state, same_number[i]));
        assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary.type == same_number[i].type);
        assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary.index ==
               NK_HOST_AXIS_RIGHT_TRIGGER);
        assert(!state.note_error);
    }
}

/* #5417: a mapping saved before Guide was refused can hold it. A swap drops it: the other
 * button is left with nothing, or with its second input, and the note says so. Failing before:
 * Select got HOME's Guide, "PSP Select now uses Guide (Home)", and did nothing in the game. */
static void test_swap_never_hands_over_guide(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest: a swap never gives Guide to another button\n");
    const NkBindingSource guide = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_GUIDE, 0 };
    const NkBindingSource back = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_BACK, 0 };
    const NkBindingSource paddle = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_TOUCHPAD, 0 };
    InputSettingsState state;
    const NkDigitalBinding *home = &state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME];
    NkDigitalBinding *select = &state.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT];

    input_settings_init(&state);
    state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary = guide;
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_HOME));
    assert(input_settings_feed_capture_source(&state, back));
    assert(home->primary.type == NK_BINDING_HOST_BUTTON && home->primary.index == back.index);
    assert(select->primary.type == NK_BINDING_NONE && select->secondary.type == NK_BINDING_NONE);
    assert(state.note_control == INPUT_CONTROL_BTN_SELECT && state.note_error);
    assert(strcmp(state.note, "PSP Select lost Back (Select) and has no button now: choose one.") == 0);

    /* The input leaves the other button's second slot: its first one stays. */
    input_settings_init(&state);
    state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary = guide;
    select->secondary = paddle;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_HOME, paddle));
    assert(select->primary.index == back.index && select->secondary.type == NK_BINDING_NONE);
    assert(state.note_control == INPUT_CONTROL_BTN_SELECT && !state.note_error);
    assert(strstr(state.note, "PSP Select keeps Back (Select)") != NULL);

    /* The button's own second input moves to its first, and Guide goes there too. */
    input_settings_init(&state);
    state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary = guide;
    state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].secondary = paddle;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_HOME, paddle));
    assert(home->primary.index == paddle.index && home->secondary.type == NK_BINDING_NONE);
}

/* -----------------------------------------------------------------------------
 * 4. A taken input swaps, and the note names the other control (#1299)
 * -------------------------------------------------------------------------- */
static void test_conflict_detection(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 4: a taken input swaps, never a conflict...\n");
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    InputSettingsState state;
    input_settings_init(&state);

    /* In the default mapping CROSS = SOUTH and CIRCLE = EAST. Giving CIRCLE the
     * south button moves it there, and CROSS takes CIRCLE's east button: one input
     * never drives two buttons, so the mapping can always be saved. */
    NkBindingSource src_south = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_SOUTH, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CIRCLE, src_south));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CIRCLE].primary.index == NK_HOST_BUTTON_SOUTH);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.index == NK_HOST_BUTTON_EAST);
    assert(!input_settings_has_conflicts(&state));
    assert(state.note_control == INPUT_CONTROL_BTN_CROSS && !state.note_error);
    assert(strcmp(state.note, "PSP Cross now uses B (Circle), not A (Cross).") == 0);
    assert(state.dirty);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    const char *tmp_save = RUN_FILE("test_conflict_save.json");
    assert(input_settings_save(&state, tmp_save) == NK_OK);
    assert(!state.dirty);
    remove(tmp_save);

    /* A button with nothing to give leaves the other with nothing: that is the one
     * thing to fix, and the note says so as an error. */
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_HOME, src_south));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CIRCLE].primary.type == NK_BINDING_NONE);
    assert(state.note_control == INPUT_CONTROL_BTN_CIRCLE && state.note_error);
    assert(strcmp(state.note, "PSP Circle lost A (Cross) and has no button now: choose one.") == 0);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);

    /* A button's own second input swaps with its first. */
    NkBindingSource left_trigger = { NK_BINDING_HOST_TRIGGER, NK_HOST_AXIS_LEFT_TRIGGER, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_LTRIGGER, left_trigger));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_LTRIGGER].primary.type == NK_BINDING_HOST_TRIGGER);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_LTRIGGER].secondary.index ==
           NK_HOST_BUTTON_LEFT_SHOULDER);
    assert(state.note[0] == '\0');

    /* Conflicts written into the mapping some other way are still found and named. */
    state.profile.psp_buttons[INPUT_CONTROL_BTN_SQUARE].primary = src_south;
    input_settings_refresh_conflicts(&state);
    assert(input_settings_has_conflicts(&state));
    assert(input_settings_is_control_conflicted(&state, INPUT_CONTROL_BTN_SQUARE));
    assert(input_settings_is_control_conflicted(&state, INPUT_CONTROL_BTN_HOME));
    assert(!input_settings_is_control_conflicted(&state, INPUT_CONTROL_BTN_TRIANGLE));
    const char *summary = input_settings_get_conflict_summary(&state);
    assert(strstr(summary, "Square") != NULL && strstr(summary, "Home") != NULL);

    /* Audit 2026-11-17: one control's first input as a later control's second input is a
     * conflict too. Failing before: the pair (i's first, j's second) was never compared,
     * so Select's input on Cross's second slot went unmarked. */
    InputSettingsState crossed;
    input_settings_init(&crossed);
    const NkBindingSource select_input =
        crossed.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT].primary;
    assert(select_input.type != NK_BINDING_NONE);
    crossed.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].secondary = select_input;
    input_settings_refresh_conflicts(&crossed);
    assert(input_settings_get_conflict_count(&crossed) == 1);
    assert(input_settings_is_control_conflicted(&crossed, INPUT_CONTROL_BTN_SELECT));
    assert(input_settings_is_control_conflicted(&crossed, INPUT_CONTROL_BTN_CROSS));
    assert(!input_settings_is_control_conflicted(&crossed, INPUT_CONTROL_BTN_CIRCLE));
    summary = input_settings_get_conflict_summary(&crossed);
    assert(strstr(summary, "Select") != NULL && strstr(summary, "Cross") != NULL);

    printf("[INPUT_SETTINGS_TEST] Subtest 4 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 5. Deadzone and Trigger Bounds
 * -------------------------------------------------------------------------- */
static void test_deadzone_and_trigger_bounds(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 5: Deadzone and trigger bounds validation...\n");

    InputSettingsState state;
    input_settings_init(&state);

    /* Deadzone adjustment within bounds */
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 10000);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 10000);

    /* Deadzone clamp at lower bound (0) */
    input_settings_adjust_deadzone(&state, NK_PSP_AXIS_ANALOG_X, -20000);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 0);

    /* Deadzone clamp at upper bound (32766) */
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 50000);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 32766);

    /* Trigger threshold clamp */
    input_settings_set_trigger_threshold(&state, 12000);
    assert(state.profile.trigger_threshold == 12000);

    input_settings_adjust_trigger_threshold(&state, -20000);
    assert(state.profile.trigger_threshold == 0);

    input_settings_set_trigger_threshold(&state, 40000);
    assert(state.profile.trigger_threshold == 32767);

    /* Axis inversion toggle */
    assert(!state.profile.axes[NK_PSP_AXIS_ANALOG_X].inverted);
    input_settings_toggle_axis_inversion(&state, NK_PSP_AXIS_ANALOG_X);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].inverted);
    input_settings_toggle_axis_inversion(&state, NK_PSP_AXIS_ANALOG_X);
    assert(!state.profile.axes[NK_PSP_AXIS_ANALOG_X].inverted);

    printf("[INPUT_SETTINGS_TEST] Subtest 5 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Mouse aiming settings (#1791): bounded, saved with the profile, reset with it.
 * -------------------------------------------------------------------------- */
static void test_mouse_aim_settings(void) {
    printf("[INPUT_SETTINGS_TEST] Mouse aiming settings (#1791)...\n");
    InputSettingsState state;
    input_settings_init(&state);
    char path[512];
    const int written = snprintf(path, sizeof(path), "%s/mouse_aim_profile.json", native_test_get_root());
    assert(written > 0 && (size_t)written < sizeof(path));
    assert(native_test_path_within(path, native_test_get_root()));

    assert(!state.profile.aim.mouse && state.profile.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT);
    assert(input_settings_set_aim_mouse(&state, true) && state.profile.aim.mouse && state.dirty);
    assert(input_settings_adjust_aim_sensitivity(&state, 50) && state.profile.aim.sensitivity == 150);
    assert(input_settings_adjust_aim_sensitivity(&state, -10000) &&
           state.profile.aim.sensitivity == NK_AIM_SENSITIVITY_MIN);
    assert(input_settings_adjust_aim_sensitivity(&state, 100000) &&
           state.profile.aim.sensitivity == NK_AIM_SENSITIVITY_MAX);
    assert(input_settings_adjust_aim_smoothing(&state, 30) && state.profile.aim.smoothing == 30);
    assert(input_settings_adjust_aim_smoothing(&state, 1000) && state.profile.aim.smoothing == NK_AIM_SMOOTHING_MAX);
    assert(input_settings_adjust_aim_smoothing(&state, -1000) && state.profile.aim.smoothing == 0);
    assert(input_settings_toggle_aim_invert(&state, NK_PSP_AXIS_ANALOG_Y) && state.profile.aim.invert_y);
    assert(!state.profile.aim.invert_x);
    assert(!input_settings_toggle_aim_invert(&state, 7));
    assert(!input_settings_set_aim_mouse(NULL, true) && !input_settings_adjust_aim_smoothing(NULL, 1));

    /* Saved with the profile and read back by a new run. */
    assert(input_settings_adjust_aim_sensitivity(&state, -(NK_AIM_SENSITIVITY_MAX - 220)) &&
           state.profile.aim.sensitivity == 220);
    assert(input_settings_save(&state, path) == NK_OK);
    InputSettingsState again;
    input_settings_init(&again);
    assert(input_settings_load(&again, path) == NK_OK);
    assert(again.profile.aim.mouse && again.profile.aim.sensitivity == 220 && again.profile.aim.invert_y &&
           !again.profile.aim.invert_x);

    /* Reset to defaults turns aiming off again. */
    input_settings_reset_to_defaults(&again);
    assert(!again.profile.aim.mouse && again.profile.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT &&
           !again.profile.aim.invert_y);
    printf("[INPUT_SETTINGS_TEST] Mouse aiming settings PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * The Controls page's mouse aiming settings (#1791): its steps stay on their grid,
 * it opens and closes, it is the keyboard and mouse's to reset, and what it sets
 * is what a launched game is handed and what moves that game's stick.
 * -------------------------------------------------------------------------- */
/* The second stick's buttons on the Controls page (#1791). */
static void test_second_stick_page(void) {
    printf("[INPUT_SETTINGS_TEST] Second stick page: choosing, steps, reset, a game's own (#1791)...\n");
    InputSettingsState state;
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char path[512];
    snprintf(path, sizeof(path), "%s/second_stick_profile.json", native_test_get_root());
    remove(path);
    input_settings_init(&state);
    snprintf(state.profile_path, sizeof(state.profile_path), "%s", path);

    /* None at first; > goes through every button a direction may press, once, and round to none. */
    assert(!input_settings_second_stick_on(&state) &&
           input_settings_second_stick_button(&state, NK_PSP_STICK_UP) == NULL);
    uint32_t seen = 0u;
    for (int i = 0; i < NK_PSP_BTN_COUNT - 2; i++) {
        assert(input_settings_step_second_stick_button(&state, NK_PSP_STICK_UP, 1));
        const int control = state.profile.second_stick.control[NK_PSP_STICK_UP];
        assert(control > 0 && nk_second_stick_can_press((NkPspButton)(control - 1)));
        assert((seen & (1u << control)) == 0u);
        seen |= 1u << control;
        assert(strcmp(input_settings_second_stick_button(&state, NK_PSP_STICK_UP),
                      input_settings_control_name(control - 1)) == 0);
        /* < goes back to where it was. */
        assert(input_settings_step_second_stick_button(&state, NK_PSP_STICK_UP, -1) &&
               input_settings_step_second_stick_button(&state, NK_PSP_STICK_UP, 1) &&
               state.profile.second_stick.control[NK_PSP_STICK_UP] == control);
    }
    assert(input_settings_second_stick_on(&state) && state.dirty);
    assert(input_settings_step_second_stick_button(&state, NK_PSP_STICK_UP, 1) &&
           !input_settings_second_stick_on(&state));
    assert(!input_settings_step_second_stick_button(&state, (NkPspStickDir)4, 1) &&
           !input_settings_step_second_stick_button(NULL, NK_PSP_STICK_UP, 1));

    /* The two points, in steps of 5%, never touch, and a corner still presses both ways. */
    assert(NK_SECOND_STICK_THRESHOLD_MAX * 100 / 32767 < 71 &&
           NK_SECOND_STICK_THRESHOLD_MAX == (INPUT_SECOND_STICK_THRESHOLD_MAX_PERCENT * 32767 + 99) / 100);
    int steps = 0;
    while (input_settings_step_second_stick_deadzone(&state, 1)) steps++;
    assert(steps == 3 && state.profile.second_stick.deadzone * 100 / 32767 == 45);
    assert(!input_settings_step_second_stick_threshold(&state, -1));
    while (input_settings_step_second_stick_threshold(&state, 1)) {}
    assert(state.profile.second_stick.threshold * 100 / 32767 == 70 &&
           state.profile.second_stick.threshold < 23170);
    assert(input_settings_step_second_stick_deadzone(&state, 1));
    while (input_settings_step_second_stick_deadzone(&state, -1)) {}
    assert(state.profile.second_stick.deadzone * 100 / 32767 == 10);
    while (input_settings_step_second_stick_threshold(&state, -1)) {}
    assert(state.profile.second_stick.threshold * 100 / 32767 == 15);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    /* Back up the same way, onto the defaults. */
    for (int i = 0; i < 7; i++) assert(input_settings_step_second_stick_threshold(&state, 1));
    for (int i = 0; i < 4; i++) assert(input_settings_step_second_stick_deadzone(&state, 1));
    assert(!nk_input_profile_uses_second_stick(&state.profile));

    /* The mouse on the buttons opens them while none is chosen, and only then. */
    input_settings_open_aim(&state);
    input_settings_toggle_aim_second_stick(&state);
    assert(state.profile.aim.second_stick && input_settings_second_stick_is_open(&state) &&
           input_settings_aim_is_open(&state));
    assert(input_settings_step_second_stick_button(&state, NK_PSP_STICK_LEFT, 1));
    input_settings_close_second_stick(&state);
    assert(!input_settings_second_stick_is_open(&state) && input_settings_aim_is_open(&state));
    input_settings_toggle_aim_second_stick(&state);
    input_settings_toggle_aim_second_stick(&state);
    assert(state.profile.aim.second_stick && !input_settings_second_stick_is_open(&state));

    /* Written with the mapping, and read back by a new run; the page opens on the mapping. */
    input_settings_open_second_stick(&state);
    /* Another device's bindings are another page: the buttons don't stay over them. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(!input_settings_second_stick_is_open(&state) && !input_settings_aim_is_open(&state));
    input_settings_open_second_stick(&state);
    assert(input_settings_flush(&state) == NK_OK && !input_settings_second_stick_is_open(&state));
    InputSettingsState again;
    input_settings_init(&again);
    assert(input_settings_load(&again, path) == NK_OK);
    assert(again.profile.second_stick.control[NK_PSP_STICK_LEFT] == NK_PSP_BTN_UP + 1 &&
           again.profile.aim.second_stick);

    /* One game's own: it starts from the global one, and its changes stay its own. */
    assert(input_settings_set_scope(&again, "TEST00005"));
    assert(input_settings_step_second_stick_button(&again, NK_PSP_STICK_RIGHT, 1));
    assert(input_settings_set_scope(&again, NULL));
    assert(again.profile.second_stick.control[NK_PSP_STICK_RIGHT] == 0);
    assert(input_settings_resolve_for_disc(&again, "TEST00005", diag, sizeof(diag))
               ->second_stick.control[NK_PSP_STICK_RIGHT] == NK_PSP_BTN_UP + 1);

    /* The controller's defaults clear the second stick, the keyboard and mouse's what the mouse
       does; neither touches the other's. */
    input_settings_set_device(&again, INPUT_DEVICE_KEYBOARD);
    input_settings_reset_device_to_defaults(&again);
    assert(!again.profile.aim.second_stick && input_settings_second_stick_on(&again));
    again.profile.aim.second_stick = true;
    input_settings_set_device(&again, INPUT_DEVICE_CONTROLLER);
    input_settings_reset_device_to_defaults(&again);
    assert(again.profile.aim.second_stick && !input_settings_second_stick_on(&again));
    remove(path);
    printf("[INPUT_SETTINGS_TEST] Second stick page PASSED!\n");
}

static void test_mouse_aim_page(void) {
    printf("[INPUT_SETTINGS_TEST] Mouse aiming page: steps, open and close, reset, handoff (#1791)...\n");
    InputSettingsState state;
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char file_path[512];
    snprintf(file_path, sizeof(file_path), "%s/mouse_aim_page_profile.json", native_test_get_root());
    remove(file_path);
    input_settings_init(&state);
    snprintf(state.profile_path, sizeof(state.profile_path), "%s", file_path);

    /* The speed: every 10 up to 200, every 50 from there to the top, and back the same way.
       A step that changes nothing does not mark the mapping changed, so nothing is written. */
    assert(state.profile.aim.sensitivity == 100 && !state.dirty);
    assert(input_settings_step_aim_sensitivity(&state, 1) && state.profile.aim.sensitivity == 110 &&
           state.dirty);
    assert(input_settings_step_aim_sensitivity(&state, -1) && state.profile.aim.sensitivity == 100);
    for (int v = 110; v <= INPUT_AIM_SPEED_COARSE_FROM; v += INPUT_AIM_SPEED_FINE_STEP) {
        assert(input_settings_step_aim_sensitivity(&state, 1) && state.profile.aim.sensitivity == v);
    }
    for (int v = 250; v <= NK_AIM_SENSITIVITY_MAX; v += INPUT_AIM_SPEED_COARSE_STEP) {
        assert(input_settings_step_aim_sensitivity(&state, 1) && state.profile.aim.sensitivity == v);
    }
    state.dirty = false;
    assert(!input_settings_step_aim_sensitivity(&state, 1) &&
           state.profile.aim.sensitivity == NK_AIM_SENSITIVITY_MAX && !state.dirty);
    for (int v = 950; v >= INPUT_AIM_SPEED_COARSE_FROM; v -= INPUT_AIM_SPEED_COARSE_STEP) {
        assert(input_settings_step_aim_sensitivity(&state, -1) && state.profile.aim.sensitivity == v);
    }
    for (int v = 190; v >= INPUT_AIM_SPEED_FINE_STEP; v -= INPUT_AIM_SPEED_FINE_STEP) {
        assert(input_settings_step_aim_sensitivity(&state, -1) && state.profile.aim.sensitivity == v);
    }
    state.dirty = false;
    assert(!input_settings_step_aim_sensitivity(&state, -1) &&
           state.profile.aim.sensitivity == INPUT_AIM_SPEED_FINE_STEP && !state.dirty);
    /* A value between two steps (a hand-edited profile) moves onto the grid in the direction
       pressed; one under the lowest step stays until it is stepped up. */
    static const struct { int from; int direction; int to; } off_grid[] = {
        {203, 1, 250}, {203, -1, 200}, {13, 1, 20}, {13, -1, 10}, {199, 1, 200}, {201, -1, 200},
        {999, 1, 1000}, {999, -1, 950}, {7, 1, 10}, {7, -1, 7}, {1, -1, 1}, {1, 1, 10}
    };
    for (size_t i = 0; i < sizeof(off_grid) / sizeof(off_grid[0]); i++) {
        state.profile.aim.sensitivity = (int16_t)off_grid[i].from;
        bool moved = input_settings_step_aim_sensitivity(&state, off_grid[i].direction);
        assert(state.profile.aim.sensitivity == off_grid[i].to);
        assert(moved == (off_grid[i].from != off_grid[i].to));
    }

    /* The smoothing: every 5 from 0 to NK_AIM_SMOOTHING_MAX. */
    assert(state.profile.aim.smoothing == 0);
    state.dirty = false;
    assert(!input_settings_step_aim_smoothing(&state, -1) && state.profile.aim.smoothing == 0 &&
           !state.dirty);
    for (int v = INPUT_AIM_SMOOTHING_STEP; v <= NK_AIM_SMOOTHING_MAX; v += INPUT_AIM_SMOOTHING_STEP) {
        assert(input_settings_step_aim_smoothing(&state, 1) && state.profile.aim.smoothing == v &&
               state.dirty);
    }
    state.dirty = false;
    assert(!input_settings_step_aim_smoothing(&state, 1) &&
           state.profile.aim.smoothing == NK_AIM_SMOOTHING_MAX && !state.dirty);
    state.profile.aim.smoothing = 93;
    assert(input_settings_step_aim_smoothing(&state, 1) && state.profile.aim.smoothing == 95);
    state.profile.aim.smoothing = 93;
    assert(input_settings_step_aim_smoothing(&state, -1) && state.profile.aim.smoothing == 90);
    state.profile.aim.smoothing = 3;
    assert(input_settings_step_aim_smoothing(&state, -1) && state.profile.aim.smoothing == 0);
    assert(!input_settings_step_aim_sensitivity(NULL, 1) && !input_settings_step_aim_smoothing(NULL, 1));

    /* The page opens from the keyboard keys and stops a wait for a key; Done, choosing a
       device and leaving the Controls page all close it. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(!input_settings_aim_is_open(&state) && !input_settings_aim_is_open(NULL));
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_START) &&
           input_settings_is_capturing(&state));
    input_settings_open_aim(&state);
    assert(input_settings_aim_is_open(&state) && !input_settings_is_capturing(&state));
    input_settings_close_aim(&state);
    assert(!input_settings_aim_is_open(&state));
    input_settings_open_aim(&state);
    input_settings_set_device(&state, INPUT_DEVICE_CONTROLLER);
    assert(!input_settings_aim_is_open(&state));
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    input_settings_open_aim(&state);
    assert(input_settings_flush(&state) == NK_OK && !input_settings_aim_is_open(&state));
    input_settings_open_aim(NULL);
    input_settings_close_aim(NULL);

    /* Reset to defaults: mouse aiming is the keyboard and mouse's. The controller's reset
       leaves it as set, with the keys; the keyboard's turns it off at the default speed and
       leaves the controller's buttons. */
    NkBindingSource left_stick = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_STICK, 0 };
    state.profile.aim.sensitivity = 150;
    state.profile.aim.smoothing = 40;
    assert(input_settings_set_aim_mouse(&state, true));
    assert(input_settings_toggle_aim_invert(&state, NK_PSP_AXIS_ANALOG_X));
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_START, left_stick));
    /* The Android touch pad (#4239) is no device's mapping: neither reset turns it back on. */
    state.profile.touch[1].button[NK_TOUCH_ZONE_R] = (NkTouchButton){800, 300, 120};
    input_settings_toggle_touch_pad(&state);
    assert(state.profile.touch_pad_off);
    input_settings_set_device(&state, INPUT_DEVICE_CONTROLLER);
    input_settings_reset_device_to_defaults(&state);
    assert(state.profile.touch_pad_off && state.file.global.touch_pad_off &&
           "resetting the controller turned the touch pad back on");
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index == NK_HOST_BUTTON_START);
    assert(state.profile.aim.mouse && state.profile.aim.sensitivity == 150 &&
           state.profile.aim.smoothing == 40 && state.profile.aim.invert_x &&
           !state.profile.aim.invert_y);
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_START, left_stick));
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    input_settings_reset_device_to_defaults(&state);
    assert(!state.profile.aim.mouse && state.profile.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT &&
           state.profile.aim.smoothing == 0 && !state.profile.aim.invert_x);
    assert(state.profile.touch_pad_off && "resetting the keyboard turned the touch pad back on");
    assert(state.profile.touch[1].button[NK_TOUCH_ZONE_R].size == 120);
    input_settings_toggle_touch_pad(&state);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index ==
           NK_HOST_BUTTON_LEFT_STICK);

    /* What the page sets reaches a running game. The file a launched game is handed
       (NK_INPUT_PROFILE) is read with the runtime's own loader, and the runtime's own
       nk_aim_apply turns a poll's mouse movement into the stick: off, the stick stays at
       rest; on at 200% with left and right inverted, 4 counts right are half deflection to
       the left (4 * 200% of the 16 counts that are full deflection), where 100% uninverted
       would be a quarter to the right. */
    {
        char handed_path[NK_MAX_PATH] = {0};
        NkInputProfile handed;
        NkAimState aim_state;
        uint8_t lx = 128, ly = 128;
        assert(input_settings_save_if_dirty(&state) == NK_OK && !state.dirty);
        assert(input_settings_write_disc_profile(&state, "UCUS98701", handed_path, sizeof(handed_path),
                                                 diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_load(&handed, handed_path, diag, sizeof(diag)) == NK_OK);
        nk_aim_state_reset(&aim_state);
        assert(!handed.aim.mouse && !nk_aim_apply(&handed.aim, &aim_state, 4, 0, &lx, &ly) &&
               lx == 128 && ly == 128);

        assert(input_settings_set_aim_mouse(&state, true));
        while (state.profile.aim.sensitivity < 200) {
            assert(input_settings_step_aim_sensitivity(&state, 1));
        }
        assert(state.profile.aim.sensitivity == 200);
        assert(input_settings_toggle_aim_invert(&state, NK_PSP_AXIS_ANALOG_X));
        assert(input_settings_save_if_dirty(&state) == NK_OK && !state.dirty);
        assert(input_settings_write_disc_profile(&state, "UCUS98701", handed_path, sizeof(handed_path),
                                                 diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_load(&handed, handed_path, diag, sizeof(diag)) == NK_OK);
        assert(handed.aim.mouse && handed.aim.sensitivity == 200 && handed.aim.invert_x &&
               !handed.aim.invert_y && handed.aim.smoothing == 0);
        nk_aim_state_reset(&aim_state);
        lx = ly = 128;
        assert(nk_aim_apply(&handed.aim, &aim_state, 4, 0, &lx, &ly));
        assert(lx == 128 - 63 && ly == 128);

        /* A game's own mapping carries its own aiming, and the global one keeps its own. */
        assert(input_settings_set_scope(&state, "UCUS98701"));
        assert(state.profile.aim.mouse && state.profile.aim.sensitivity == 200);
        assert(input_settings_set_aim_mouse(&state, false));
        assert(input_settings_save_if_dirty(&state) == NK_OK);
        assert(input_settings_write_disc_profile(&state, "UCUS98701", handed_path, sizeof(handed_path),
                                                 diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_load(&handed, handed_path, diag, sizeof(diag)) == NK_OK);
        assert(!handed.aim.mouse);
        assert(input_settings_set_scope(&state, NULL) && state.profile.aim.mouse);
        remove(handed_path);
    }

    /* A new run reads the saved file back. */
    {
        InputSettingsState again;
        assert(input_settings_load(&again, file_path) == NK_OK && !again.has_load_diagnostic);
        assert(again.profile.aim.mouse && again.profile.aim.sensitivity == 200 &&
               again.profile.aim.invert_x && !input_settings_aim_is_open(&again));
    }
    remove(file_path);
    printf("[INPUT_SETTINGS_TEST] Mouse aiming page PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 6. Reset to Defaults
 * -------------------------------------------------------------------------- */
static void test_reset_to_defaults(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 6: Reset to defaults...\n");

    InputSettingsState state;
    input_settings_init(&state);

    /* Mutate everything */
    NkBindingSource src_none = { NK_BINDING_NONE, 0, 0 };
    input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, src_none);
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 25000);
    input_settings_set_trigger_threshold(&state, 20000);
    input_settings_toggle_axis_inversion(&state, NK_PSP_AXIS_ANALOG_Y);

    /* Reset */
    input_settings_reset_to_defaults(&state);

    assert(state.profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.type == NK_BINDING_HOST_BUTTON);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    assert(state.profile.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);
    assert(!state.profile.axes[NK_PSP_AXIS_ANALOG_Y].inverted);
    assert(!input_settings_has_conflicts(&state));

    printf("[INPUT_SETTINGS_TEST] Subtest 6 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 7. Save / Load Round Trip with Atomic Replace
 * -------------------------------------------------------------------------- */
static void test_save_load_roundtrip(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 7: Save/load round trip...\n");

    const char *tmp_file = RUN_FILE("test_roundtrip_profile.json");
    InputSettingsState state;
    input_settings_init(&state);

    /* Configure customized mapping */
    NkBindingSource src_north = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_NORTH, 0 };
    NkBindingSource src_south = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_SOUTH, 0 };
    /* Swap CROSS and TRIANGLE */
    input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, src_north);
    input_settings_assign_binding(&state, INPUT_CONTROL_BTN_TRIANGLE, src_south);
    input_settings_set_deadzone(&state, -1, 14000);
    input_settings_set_trigger_threshold(&state, 10000);
    assert(!state.profile.touch_pad_off);
    input_settings_toggle_touch_pad(&state);

    NkResult save_res = input_settings_save(&state, tmp_file);
    assert(save_res == NK_OK);
    assert(!state.has_save_diagnostic);
    assert(nk_platform_file_exists(tmp_file));

    /* Load into fresh state */
    InputSettingsState loaded;
    NkResult load_res = input_settings_load(&loaded, tmp_file);
    assert(load_res == NK_OK);
    assert(loaded.loaded_from_file);
    assert(!loaded.has_load_diagnostic);
    assert(!input_settings_has_conflicts(&loaded));

    assert(loaded.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.index == NK_HOST_BUTTON_NORTH);
    assert(loaded.profile.psp_buttons[INPUT_CONTROL_BTN_TRIANGLE].primary.index == NK_HOST_BUTTON_SOUTH);
    assert(loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 14000);
    assert(loaded.profile.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner == 14000);
    assert(loaded.profile.trigger_threshold == 10000);
    assert(loaded.profile.touch_pad_off && "global touch pad Off did not round-trip");

    /* A second save must replace the existing file, not fail on it. */
    input_settings_set_trigger_threshold(&loaded, 12000);
    input_settings_toggle_touch_pad(&loaded);
    assert(input_settings_save(&loaded, tmp_file) == NK_OK);
    InputSettingsState reloaded;
    assert(input_settings_load(&reloaded, tmp_file) == NK_OK);
    assert(reloaded.profile.trigger_threshold == 12000);
    assert(!reloaded.profile.touch_pad_off);

    remove(tmp_file);
    printf("[INPUT_SETTINGS_TEST] Subtest 7 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 8. SR_PADSCRIPT Semantics Untouched
 * -------------------------------------------------------------------------- */
static void test_sr_padscript_semantics_untouched(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 8: SR_PADSCRIPT semantics remain untouched...\n");

    /* Verify nk_input_profile_padscript_active behavior */
    test_setenv("SR_PADSCRIPT", NULL);
    assert(!nk_input_profile_padscript_active());

    test_setenv("SR_PADSCRIPT", "");
    assert(!nk_input_profile_padscript_active());

    test_setenv("SR_PADSCRIPT", "synthetic_script.txt");
    assert(nk_input_profile_padscript_active());

    /* Path resolution helper resolves correctly under environment overrides */
    char path_buf[512] = {0};
    test_setenv("NK_INPUT_PROFILE", RUN_FILE("override_profile.json"));
    NkResult res = nk_input_profile_resolve_path(path_buf, sizeof(path_buf));
    assert(res == NK_OK);
    assert(strcmp(path_buf, RUN_FILE("override_profile.json")) == 0);

    test_setenv("NK_INPUT_PROFILE", NULL);
    test_setenv("SR_PADSCRIPT", NULL);

    /* Path resolution without overrides resolves inside temporary test root */
    res = nk_input_profile_resolve_path(path_buf, sizeof(path_buf));
    assert(res == NK_OK);
    assert(native_test_path_within(path_buf, native_test_get_root()));
    if (native_test_get_real_config_probe()[0]) {
        assert(!native_test_path_within(path_buf, native_test_get_real_config_probe()));
    }

    printf("[INPUT_SETTINGS_TEST] Subtest 8 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 8b. Environment Variable Clearing Consistency
 * -------------------------------------------------------------------------- */
static void test_env_clearing_consistency(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 8b: Environment variable clearing consistency...\n");

    const char *test_var = "NK_TEST_ISOLATION_CLEAR_VAR";
#if defined(_WIN32) || defined(_WIN64)
    WCHAR wvar[NATIVE_TEST_PATH_MAX];
    assert(MultiByteToWideChar(CP_UTF8, 0, test_var, -1, wvar, NATIVE_TEST_PATH_MAX) > 0);
    WCHAR wbuf[64];
#endif

    /* 1. Set variable to a non-empty value */
    native_test_set_env(test_var, "val_active");
    assert(getenv(test_var) != NULL && strcmp(getenv(test_var), "val_active") == 0);
#if defined(_WIN32) || defined(_WIN64)
    SetLastError(0);
    DWORD len = GetEnvironmentVariableW(wvar, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    assert(len > 0 && wcscmp(wbuf, L"val_active") == 0);
#endif

    /* 2. Clear variable with NULL: must be absent via both getenv and GetEnvironmentVariableW */
    native_test_set_env(test_var, NULL);
    assert(getenv(test_var) == NULL);
#if defined(_WIN32) || defined(_WIN64)
    SetLastError(0);
    len = GetEnvironmentVariableW(wvar, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    assert(len == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND);
#endif

    /* 3. Set variable again */
    native_test_set_env(test_var, "val_active_again");
    assert(getenv(test_var) != NULL && strcmp(getenv(test_var), "val_active_again") == 0);
#if defined(_WIN32) || defined(_WIN64)
    SetLastError(0);
    len = GetEnvironmentVariableW(wvar, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    assert(len > 0 && wcscmp(wbuf, L"val_active_again") == 0);
#endif

    /* 4. Clear variable with "": must be absent via both getenv and GetEnvironmentVariableW */
    native_test_set_env(test_var, "");
    assert(getenv(test_var) == NULL);
#if defined(_WIN32) || defined(_WIN64)
    SetLastError(0);
    len = GetEnvironmentVariableW(wvar, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    assert(len == 0 && GetLastError() == ERROR_ENVVAR_NOT_FOUND);
#endif

    printf("[INPUT_SETTINGS_TEST] Subtest 8b PASSED!\n");
}

/* ---- Setting up a controller SDL has no layout for (#2576) ---- */

/* One recorded move of a joystick: 'b' button index down/up, 'h' hat value, 'a' axis value, then
 * how long until the next one. */
typedef struct { char kind; int index; int value; int ms; } PadMove;

static void pad_play(InputSettingsState *state, const PadMove *moves, size_t count) {
    for (size_t i = 0; i < count; i++) {
        const PadMove *m = &moves[i];
        if (m->kind == 'b') input_settings_pad_setup_button(state, m->index, m->value != 0);
        else if (m->kind == 'h') input_settings_pad_setup_hat(state, m->index, (uint8_t)m->value);
        else if (m->kind == 'a') input_settings_pad_setup_axis(state, m->index, (int16_t)m->value);
        for (int t = 0; t < m->ms; t += 16) input_settings_pad_setup_tick(state, 16);
    }
}
#define PAD_PLAY(state, moves) pad_play((state), (moves), sizeof(moves) / sizeof((moves)[0]))
#define PAD_IS(state, step_, kind_, index_) \
    assert((state)->pad_setup.source[step_].kind == INPUT_PAD_SOURCE_##kind_ && \
           (state)->pad_setup.source[step_].index == (index_))

static void pad_wait(InputSettingsState *state, int ms) {
    for (int t = 0; t < ms; t += 16) input_settings_pad_setup_tick(state, 16);
}

static void pad_press(InputSettingsState *state, int button) {
    const int step = state->pad_setup.step;
    const PadMove press[] = {{'b', button, 1, 80}, {'b', button, 0, 200}};
    PAD_PLAY(state, press);
    assert(state->pad_setup.step == step + 1);
}

static void pad_skip_to(InputSettingsState *state, int step) {
    while (state->pad_setup.step < step) assert(input_settings_pad_setup_skip(state));
}

/* A whole controller: a hat for the D-pad, triggers that rest at -1 and also press a button, a
 * stick whose Y runs the other way and that rests off its middle, and a stick click skipped. */
static void test_pad_setup_whole_controller(void) {
    static InputSettingsState state;
    char line[NK_PAD_MAPPING_LINE_MAX];
    input_settings_init(&state);
    printf("[INPUT_SETTINGS_TEST] A controller with no known layout is set up...\n");
    assert(!input_settings_pad_setup_start(&state, "", "Pad", 6, 12, 1));
    assert(!input_settings_pad_setup_start(&state, "0300", "Pad", 0, 0, 0));
    assert(!input_settings_pad_setup_active(&state));
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_CROSS));
    assert(input_settings_pad_setup_start(&state, "030000001234000001000000aabbccdd",
                                          " Odd,\nPad ", 6, 12, 1));
    assert(input_settings_pad_setup_active(&state) && !input_settings_is_capturing(&state));

    /* At rest: the triggers (2 and 5) at an end, a stick 3000 off, jittering. */
    const PadMove rest[] = {{'a', 2, -32768, 0}, {'a', 5, -32768, 0}, {'a', 3, 3000, 500},
                            {'a', 3, 3400, 300}, {'a', 3, 2900, 300}};
    PAD_PLAY(&state, rest);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    assert(state.pad_setup.step == INPUT_PAD_STEP_SOUTH);
    assert(!input_settings_pad_setup_can_skip(&state) && !input_settings_pad_setup_skip(&state));
    assert(!input_settings_pad_setup_line(&state, "Linux", line, sizeof(line)));
    pad_press(&state, 1);
    assert(!input_settings_pad_setup_skip(&state));   /* the button that goes back, too */

    /* The first one again is no answer, and says why. */
    const PadMove again[] = {{'b', 1, 1, 80}, {'b', 1, 0, 200}};
    PAD_PLAY(&state, again);
    assert(state.pad_setup.step == INPUT_PAD_STEP_EAST);
    assert(state.pad_setup.note == INPUT_PAD_SETUP_NOTE_TAKEN);
    pad_press(&state, 2);
    assert(state.pad_setup.note == INPUT_PAD_SETUP_NOTE_NONE);
    pad_press(&state, 0);
    pad_press(&state, 3);
    static const int bits[4] = {1, 4, 8, 2};          /* up, down, left, right */
    for (int i = 0; i < 4; i++) {
        /* Left slides through a corner on its way. */
        const PadMove hat[] = {{'h', 0, bits[i], 60}, {'h', 0, i == 2 ? 9 : bits[i], 30},
                               {'h', 0, 0, 200}};
        PAD_PLAY(&state, hat);
        assert(state.pad_setup.source[INPUT_PAD_STEP_DPAD_UP + i].hat_bit == bits[i]);
    }
    pad_press(&state, 4);
    pad_press(&state, 5);
    /* Each trigger presses its button early on the way down. */
    for (int t = 0; t < 2; t++) {
        const int axis = t ? 5 : 2;
        const PadMove pull[] = {{'a', axis, -20000, 20}, {'b', 6 + t, 1, 0}, {'a', axis, 32767, 60},
                                {'a', axis, -10000, 20}, {'b', 6 + t, 0, 0}, {'a', axis, -32768, 200}};
        PAD_PLAY(&state, pull);
        PAD_IS(&state, INPUT_PAD_STEP_LEFT_TRIGGER + t, AXIS, axis);
    }
    pad_press(&state, 8);
    pad_press(&state, 9);
    assert(state.pad_setup.step == INPUT_PAD_STEP_LEFT_X);
    /* A button is no stick. */
    const PadMove click[] = {{'b', 10, 1, 80}, {'b', 10, 0, 200}};
    PAD_PLAY(&state, click);
    assert(state.pad_setup.step == INPUT_PAD_STEP_LEFT_X);
    assert(state.pad_setup.note == INPUT_PAD_SETUP_NOTE_NO_STICK);
    /* Right, a little down with it, and a bounce past the middle on its way back. */
    const PadMove right[] = {{'a', 0, 18000, 30}, {'a', 1, -17000, 10}, {'a', 0, 32000, 60},
                             {'a', 1, 0, 0}, {'a', 0, -9000, 10}, {'a', 0, 100, 200}};
    PAD_PLAY(&state, right);
    PAD_IS(&state, INPUT_PAD_STEP_LEFT_X, AXIS, 0);
    const PadMove down[] = {{'a', 1, -32768, 100}, {'a', 1, 300, 200}};
    PAD_PLAY(&state, down);
    PAD_IS(&state, INPUT_PAD_STEP_LEFT_Y, AXIS_INVERTED, 1);
    const PadMove right2[] = {{'a', 3, 32767, 100}, {'a', 3, 3000, 200}};
    PAD_PLAY(&state, right2);
    const PadMove down2[] = {{'a', 4, 32767, 100}, {'a', 4, 0, 200}};
    PAD_PLAY(&state, down2);
    pad_press(&state, 10);
    assert(input_settings_pad_setup_can_skip(&state) && input_settings_pad_setup_skip(&state));
    pad_press(&state, 11);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_DONE && input_settings_pad_setup_active(&state));
    assert(!input_settings_pad_setup_can_skip(&state));
    assert(!input_settings_pad_setup_line(&state, "Linux", line, 40u) && line[0] == '\0');
    assert(input_settings_pad_setup_line(&state, "Linux", line, sizeof(line)));
    assert(strcmp(line, "030000001234000001000000aabbccdd,Odd Pad,a:b1,b:b2,x:b0,y:b3,"
                        "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,leftshoulder:b4,"
                        "rightshoulder:b5,lefttrigger:a2,righttrigger:a5,back:b8,start:b9,"
                        "leftx:a0,lefty:a1~,rightx:a3,righty:a4,leftstick:b10,guide:b11,"
                        "platform:Linux,") == 0);
    input_settings_pad_setup_cancel(&state);
    assert(!input_settings_pad_setup_active(&state));
}

/* What an axis can be: a D-pad, a trigger whose rest SDL has not reported yet, one shared by two
 * triggers, one that rests at the top, a button, and one that never rests. */
static void test_pad_setup_axes(void) {
    static InputSettingsState state;
    char line[NK_PAD_MAPPING_LINE_MAX];
    printf("[INPUT_SETTINGS_TEST] The axes of a controller with no known layout...\n");
    input_settings_init(&state);
    assert(input_settings_pad_setup_start(&state, "0300", "", 7, 4, 0));
    /* A motion sensor, which moves for as long as it is watched. */
    for (int i = 0; i < 1000 && state.pad_setup.stage == INPUT_PAD_SETUP_REST; i++) {
        const PadMove sway[] = {{'a', 6, i % 2 ? 9000 : -9000, 16}};
        PAD_PLAY(&state, sway);
    }
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    assert(state.pad_setup.axis_restless[6] && !state.pad_setup.axis_restless[0]);
    const PadMove shake[] = {{'a', 6, 30000, 50}, {'a', 6, -30000, 300}};
    PAD_PLAY(&state, shake);
    assert(state.pad_setup.step == INPUT_PAD_STEP_SOUTH && state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    pad_press(&state, 0);
    /* A button that also moves an axis with how hard it is pressed. */
    const PadMove pressure[] = {{'a', 5, 20000, 10}, {'b', 1, 1, 40}, {'a', 5, 32767, 20},
                                {'b', 1, 0, 0}, {'a', 5, 0, 200}};
    PAD_PLAY(&state, pressure);
    PAD_IS(&state, INPUT_PAD_STEP_EAST, BUTTON, 1);
    pad_skip_to(&state, INPUT_PAD_STEP_DPAD_UP);
    static const int dpad[4][2] = {{1, -32768}, {1, 32767}, {0, -32768}, {0, 32767}};
    for (int i = 0; i < 4; i++) {
        const PadMove push[] = {{'a', dpad[i][0], dpad[i][1], 60}, {'a', dpad[i][0], 0, 200}};
        PAD_PLAY(&state, push);
    }
    PAD_IS(&state, INPUT_PAD_STEP_DPAD_UP, AXIS_MINUS, 1);
    PAD_IS(&state, INPUT_PAD_STEP_DPAD_RIGHT, AXIS_PLUS, 0);
    /* A shoulder reported as an axis, from one end to the other, resting at the top. */
    assert(state.pad_setup.step == INPUT_PAD_STEP_LEFT_SHOULDER);
    const PadMove settle[] = {{'a', 4, 32767, 0}};
    PAD_PLAY(&state, settle);                       /* this counts as a push to the top ... */
    pad_wait(&state, 300);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LET_GO);   /* ... that is not let go */
    const PadMove away[] = {{'a', 4, 0, 200}};
    PAD_PLAY(&state, away);
    PAD_IS(&state, INPUT_PAD_STEP_LEFT_SHOULDER, AXIS_PLUS, 4);
    pad_skip_to(&state, INPUT_PAD_STEP_LEFT_TRIGGER);
    /* SDL said 0 until it moved: it goes to the bottom, all the way up, and back there. */
    const PadMove late[] = {{'a', 2, -32768, 10}, {'a', 2, 0, 10}, {'a', 2, 32767, 60},
                            {'a', 2, -32768, 300}};
    PAD_PLAY(&state, late);
    PAD_IS(&state, INPUT_PAD_STEP_LEFT_TRIGGER, AXIS, 2);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);   /* resting there is no push */
    pad_wait(&state, 500);
    assert(state.pad_setup.step == INPUT_PAD_STEP_RIGHT_TRIGGER);
    const PadMove half[] = {{'a', 3, -32768, 60}, {'a', 3, 0, 200}};
    PAD_PLAY(&state, half);
    PAD_IS(&state, INPUT_PAD_STEP_RIGHT_TRIGGER, AXIS_MINUS, 3);
    pad_skip_to(&state, INPUT_PAD_STEP_LEFT_X);
    /* An axis whose half the D-pad has cannot be a stick as well. */
    const PadMove taken[] = {{'a', 0, 32767, 60}, {'a', 0, 0, 200}};
    PAD_PLAY(&state, taken);
    assert(state.pad_setup.note == INPUT_PAD_SETUP_NOTE_TAKEN);
    pad_skip_to(&state, INPUT_PAD_STEP_GUIDE);
    assert(input_settings_pad_setup_skip(&state));
    assert(input_settings_pad_setup_line(&state, "Windows", line, sizeof(line)));
    assert(strcmp(line, "0300,Controller,a:b0,b:b1,dpup:-a1,dpdown:+a1,dpleft:-a0,dpright:+a0,"
                        "leftshoulder:+a4,lefttrigger:a2,righttrigger:-a3,platform:Windows,") == 0);

    /* An axis that rests at the top is read the other way round. */
    assert(input_settings_pad_setup_start(&state, "0300", "Pad", 1, 2, 0));
    const PadMove top[] = {{'a', 0, 32767, 1100}};
    PAD_PLAY(&state, top);
    pad_press(&state, 0);
    pad_press(&state, 1);
    pad_skip_to(&state, INPUT_PAD_STEP_LEFT_TRIGGER);
    const PadMove pull[] = {{'a', 0, -32768, 60}, {'a', 0, 32767, 200}};
    PAD_PLAY(&state, pull);
    PAD_IS(&state, INPUT_PAD_STEP_LEFT_TRIGGER, AXIS_INVERTED, 0);
}

/* A button held from the start is no press until it is let go and pressed; indexes outside the
 * joystick are nothing; and nobody at the controller ends it. */
static void test_pad_setup_held_and_idle(void) {
    static InputSettingsState state;
    printf("[INPUT_SETTINGS_TEST] A held button, a stray index and a long wait...\n");
    input_settings_init(&state);
    assert(input_settings_pad_setup_start(&state, "0300", "Pad", 400, 400, 400));
    input_settings_pad_setup_button(&state, 3, true);
    pad_wait(&state, 1200);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    input_settings_pad_setup_button(&state, -1, true);
    input_settings_pad_setup_button(&state, 399, true);
    input_settings_pad_setup_axis(&state, 399, 32767);
    input_settings_pad_setup_axis(&state, -1, 32767);
    input_settings_pad_setup_hat(&state, 399, 1u);
    input_settings_pad_setup_hat(&state, -1, 1u);
    input_settings_pad_setup_button(&state, 3, false);
    pad_wait(&state, 400);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN && state.pad_setup.step == 0);
    pad_press(&state, 3);
    pad_wait(&state, INPUT_PAD_SETUP_IDLE_MS - 1000);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    pad_press(&state, 4);                            /* a press starts the wait again */
    pad_wait(&state, INPUT_PAD_SETUP_IDLE_MS - 1000);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_LISTEN);
    pad_wait(&state, 1200);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_TIMED_OUT);
    input_settings_pad_setup_button(&state, 5, true);
    assert(state.pad_setup.stage == INPUT_PAD_SETUP_TIMED_OUT);
    input_settings_pad_setup_cancel(&state);
}

/* #2576: the controller alone skips and cancels once its bottom and right button are answered: held
 * for a second, one skips a step and the other ends the setup. Before that, holding them does
 * nothing and the minute without an answer ends it. Failing before: a controller without a Home
 * button could not finish. */
static void test_pad_setup_hold_skips_and_cancels(void) {
    static InputSettingsState state;
    InputPadSetup *setup = &state.pad_setup;
    printf("[INPUT_SETTINGS_TEST] The bottom button held skips, the right one cancels...\n");
    input_settings_init(&state);
    assert(input_settings_pad_setup_start(&state, "0300", "Pad", 2, 6, 1));
    pad_wait(&state, 1200);
    pad_press(&state, 1);
    /* The right button is not known yet: the bottom one held is only a button already used. */
    input_settings_pad_setup_button(&state, 1, true);
    pad_wait(&state, 3000);
    assert(setup->step == INPUT_PAD_STEP_EAST && setup->held_step == -1);
    input_settings_pad_setup_button(&state, 1, false);
    pad_wait(&state, 200);
    assert(setup->step == INPUT_PAD_STEP_EAST && setup->note == INPUT_PAD_SETUP_NOTE_TAKEN);
    pad_wait(&state, INPUT_PAD_SETUP_IDLE_MS + 100);
    assert(setup->stage == INPUT_PAD_SETUP_TIMED_OUT);

    assert(input_settings_pad_setup_start(&state, "0300", "Pad", 2, 6, 1));
    pad_wait(&state, 1200);
    pad_press(&state, 1);
    pad_press(&state, 2);
    /* Let go too early it is a button already used, as before. */
    input_settings_pad_setup_button(&state, 1, true);
    pad_wait(&state, 800);
    assert(setup->step == INPUT_PAD_STEP_WEST && setup->held_step == INPUT_PAD_STEP_SOUTH);
    input_settings_pad_setup_button(&state, 1, false);
    pad_wait(&state, 200);
    assert(setup->step == INPUT_PAD_STEP_WEST && setup->note == INPUT_PAD_SETUP_NOTE_TAKEN);
    /* Held on, it skips one step only, and letting it go is no answer to the next. */
    input_settings_pad_setup_button(&state, 1, true);
    pad_wait(&state, 5000);
    assert(setup->step == INPUT_PAD_STEP_NORTH && setup->stage == INPUT_PAD_SETUP_LET_GO);
    assert(setup->held_step == -1 && setup->note == INPUT_PAD_SETUP_NOTE_NONE);
    input_settings_pad_setup_button(&state, 1, false);
    pad_wait(&state, 200);
    assert(setup->step == INPUT_PAD_STEP_NORTH && setup->stage == INPUT_PAD_SETUP_LISTEN);
    assert(setup->note == INPUT_PAD_SETUP_NOTE_NONE);
    PAD_IS(&state, INPUT_PAD_STEP_WEST, NONE, 0);
    /* Any other button held is that step's answer. */
    input_settings_pad_setup_button(&state, 3, true);
    pad_wait(&state, 3000);
    assert(setup->step == INPUT_PAD_STEP_NORTH);
    input_settings_pad_setup_button(&state, 3, false);
    pad_wait(&state, 200);
    PAD_IS(&state, INPUT_PAD_STEP_NORTH, BUTTON, 3);
    /* The two together ask for nothing. */
    input_settings_pad_setup_button(&state, 1, true);
    input_settings_pad_setup_button(&state, 2, true);
    pad_wait(&state, 3000);
    assert(setup->step == INPUT_PAD_STEP_DPAD_UP);
    input_settings_pad_setup_button(&state, 1, false);
    input_settings_pad_setup_button(&state, 2, false);
    pad_wait(&state, 200);
    /* The last step skipped: every step is answered once the button is let go. */
    pad_skip_to(&state, INPUT_PAD_STEP_GUIDE);
    input_settings_pad_setup_button(&state, 1, true);
    pad_wait(&state, 1200);
    assert(setup->step == INPUT_PAD_STEP_COUNT && setup->stage == INPUT_PAD_SETUP_LET_GO);
    assert(!input_settings_pad_setup_can_skip(&state) && !input_settings_pad_setup_skip(&state));
    input_settings_pad_setup_button(&state, 1, false);
    pad_wait(&state, 200);
    assert(setup->stage == INPUT_PAD_SETUP_DONE);

    /* The two may be a hat or an axis on an odd controller. */
    assert(input_settings_pad_setup_start(&state, "0300", "Pad", 2, 4, 1));
    pad_wait(&state, 1200);
    const PadMove both[] = {{'a', 0, 32767, 60}, {'a', 0, 0, 200}, {'h', 0, 2, 60}, {'h', 0, 0, 200}};
    PAD_PLAY(&state, both);
    assert(setup->step == INPUT_PAD_STEP_WEST);
    const PadMove skip[] = {{'a', 0, 32767, 1200}, {'a', 0, 0, 200}};
    PAD_PLAY(&state, skip);
    assert(setup->step == INPUT_PAD_STEP_NORTH && setup->stage == INPUT_PAD_SETUP_LISTEN);
    const PadMove other_way[] = {{'a', 0, -32768, 1200}, {'a', 0, 0, 200}};
    PAD_PLAY(&state, other_way);
    PAD_IS(&state, INPUT_PAD_STEP_NORTH, AXIS_MINUS, 0);
    input_settings_pad_setup_hat(&state, 0, 2u);
    pad_wait(&state, 900);
    assert(input_settings_pad_setup_active(&state) && setup->held_step == INPUT_PAD_STEP_EAST);
    pad_wait(&state, 200);
    assert(!input_settings_pad_setup_active(&state));
}

/* -----------------------------------------------------------------------------
 * 9. Guided Calibration and Resting/Extreme Transform Math
 * -------------------------------------------------------------------------- */
static void test_guided_calibration_and_resting_extremes(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 9: Guided calibration and resting/extreme transforms...\n");

    /* 9a. Calibrated Axis Transform Math */
    /* Neutral stick with resting offset 500: at raw 500, output must be exact center 128 */
    uint8_t center_val = nk_input_profile_transform_axis_calibrated(500, 7849, 0, false, 500, -30000, 30000);
    assert(center_val == 128);

    /* Within deadzone around rest (e.g. 500 + 4000 = 4500): still 128 */
    assert(nk_input_profile_transform_axis_calibrated(4500, 7849, 0, false, 500, -30000, 30000) == 128);
    assert(nk_input_profile_transform_axis_calibrated(-3500, 7849, 0, false, 500, -30000, 30000) == 128);

    /* At positive extreme 30000: output must be 255 */
    assert(nk_input_profile_transform_axis_calibrated(30000, 7849, 0, false, 500, -30000, 30000) == 255);
    /* At negative extreme -30000: output must be 0 */
    assert(nk_input_profile_transform_axis_calibrated(-30000, 7849, 0, false, 500, -30000, 30000) == 0);

    /* 9b. Calibrated Trigger Evaluation Math */
    /* Trigger resting at 200, extreme at 30000, threshold at 8192 (~25%) */
    /* At rest (raw 200): not pressed */
    assert(!nk_input_profile_eval_trigger_calibrated(200, 8192, 200, 30000));
    assert(!nk_input_profile_eval_trigger_calibrated(100, 8192, 200, 30000));
    /* Pull 5000 (below threshold): not pressed */
    assert(!nk_input_profile_eval_trigger_calibrated(5000, 8192, 200, 30000));
    /* Pull 15000 (~50%): pressed */
    assert(nk_input_profile_eval_trigger_calibrated(15000, 8192, 200, 30000));
    /* Pull 30000 (100%): pressed */
    assert(nk_input_profile_eval_trigger_calibrated(30000, 8192, 200, 30000));

    /* 9c. Guided Calibration State Machine */
    InputSettingsState state;
    input_settings_init(&state);

    assert(!input_settings_is_calibrating(&state));
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_INACTIVE);

    bool started = input_settings_start_calibration(&state);
    assert(started);
    assert(input_settings_is_calibrating(&state));
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_REST);
    assert(input_settings_reads_sticks(&state));

    /* Advance time during rest stage with host axes at resting drift */
    int16_t rest_axes[NK_HOST_AXIS_COUNT] = {0};
    rest_axes[NK_HOST_AXIS_LEFTX] = 450;
    rest_axes[NK_HOST_AXIS_LEFTY] = -320;
    rest_axes[NK_HOST_AXIS_LEFT_TRIGGER] = 80;
    rest_axes[NK_HOST_AXIS_RIGHT_TRIGGER] = 90;

    /* Tick 500ms -> still in rest */
    input_settings_update_calibration(&state, 500, rest_axes);
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_REST);

    /* Tick remaining 500ms -> should transition to EXTREMES stage */
    input_settings_update_calibration(&state, 500, rest_axes);
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_EXTREMES);

    /* Simulate user moving stick in circles and pulling triggers */
    int16_t move_axes[NK_HOST_AXIS_COUNT] = {0};
    move_axes[NK_HOST_AXIS_LEFTX] = -29500;
    move_axes[NK_HOST_AXIS_LEFTY] = -31000;
    move_axes[NK_HOST_AXIS_LEFT_TRIGGER] = 31200;
    move_axes[NK_HOST_AXIS_RIGHT_TRIGGER] = 30800;
    input_settings_update_calibration(&state, 100, move_axes);

    move_axes[NK_HOST_AXIS_LEFTX] = 30500;
    move_axes[NK_HOST_AXIS_LEFTY] = 29800;
    input_settings_update_calibration(&state, 100, move_axes);

    /* User clicks Finish Sampling */
    bool finished = input_settings_finish_calibration_extremes(&state);
    assert(finished);
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_RESULT);
    assert(!input_settings_reads_sticks(&state));            /* the sticks move the page again */

    /* User clicks Accept */
    bool accepted = input_settings_accept_calibration(&state);
    assert(accepted);
    assert(!input_settings_is_calibrating(&state));
    assert(input_settings_get_calibration_stage(&state) == CALIBRATION_STAGE_INACTIVE);

    /* Verify profile has the calibrated values */
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].rest == 450);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].min_val == -29500);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].max_val == 30500);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_Y].rest == -320);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_Y].min_val == -31000);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_Y].max_val == 29800);
    assert(state.profile.trigger_rest == 90);
    assert(state.profile.trigger_extreme == 31200);

    /* 9d. Save/load round-trip preserves calibrated fields */
    const char *calib_file = RUN_FILE("test_calib_profile.json");
    assert(input_settings_save(&state, calib_file) == NK_OK);

    InputSettingsState loaded;
    assert(input_settings_load(&loaded, calib_file) == NK_OK);
    assert(loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].rest == 450);
    assert(loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].min_val == -29500);
    assert(loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].max_val == 30500);
    assert(loaded.profile.trigger_rest == 90);
    assert(loaded.profile.trigger_extreme == 31200);
    remove(calib_file);

    /* 9e. Backward compatibility: load profile without calibration fields */
    const char *legacy_file = RUN_FILE("test_legacy_profile.json");
    FILE *lf = fopen(legacy_file, "w");
    assert(lf != NULL);
    fputs("{\n"
          "  \"schema_version\": 1,\n"
          "  \"device\": {\n"
          "    \"guid\": \"legacy_test\",\n"
          "    \"name_hint\": \"Legacy Controller\"\n"
          "  },\n"
          "  \"calibration\": {\n"
          "    \"trigger_threshold\": 8192,\n"
          "    \"analog_x\": {\n"
          "      \"host_axis\": \"leftx\",\n"
          "      \"deadzone_inner\": 7849,\n"
          "      \"deadzone_outer\": 0,\n"
          "      \"inverted\": false\n"
          "    },\n"
          "    \"analog_y\": {\n"
          "      \"host_axis\": \"lefty\",\n"
          "      \"deadzone_inner\": 7849,\n"
          "      \"deadzone_outer\": 0,\n"
          "      \"inverted\": false\n"
          "    }\n"
          "  },\n"
          "  \"psp_bindings\": [],\n"
          "  \"navigation_bindings\": []\n"
          "}\n", lf);
    fclose(lf);

    InputSettingsState legacy_loaded;
    assert(input_settings_load(&legacy_loaded, legacy_file) == NK_OK);
    assert(!legacy_loaded.profile.touch_pad_off && "an older mapping must default to On");
    /* Should have defaulted cleanly */
    assert(legacy_loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].rest == 0);
    assert(legacy_loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].min_val == -32768);
    assert(legacy_loaded.profile.axes[NK_PSP_AXIS_ANALOG_X].max_val == 32767);
    assert(legacy_loaded.profile.trigger_rest == 0);
    assert(legacy_loaded.profile.trigger_extreme == 32767);
    remove(legacy_file);

    printf("[INPUT_SETTINGS_TEST] Subtest 9 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 10. Per-Title Mapping Scope, Global Isolation, and Atomic Persistence
 * -------------------------------------------------------------------------- */
static void test_per_title_scope_and_atomic_save(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 10: per-title scope, global isolation, atomic save...\n");

    const char *file_path = RUN_FILE("test_per_title_settings.json");
    remove(file_path);

    /* A fresh state edits the global mapping and owns no per-title entry. */
    InputSettingsState state;
    input_settings_init(&state);
    assert(!input_settings_is_title_scope(&state));
    assert(strcmp(input_settings_scope_label(&state), "Global mapping") == 0);
    assert(state.file.title_count == 0);
    assert(!input_settings_has_title_mapping(&state, "UCUS98701"));

    /* A distinctive global binding to prove the per-title edit cannot touch it. */
    NkBindingSource touchpad;
    touchpad.type = NK_BINDING_HOST_BUTTON;
    touchpad.index = NK_HOST_BUTTON_TOUCHPAD;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, touchpad));
    assert(input_settings_save(&state, file_path) == NK_OK);

    /* Choosing a disc's own mapping seeds it from the global mapping, so the
     * first edit in that scope starts from what the user already had. */
    assert(input_settings_set_scope(&state, "UCUS98701"));
    assert(input_settings_is_title_scope(&state));
    assert(strcmp(input_settings_scope_label(&state), "UCUS98701") == 0);
    assert(input_settings_has_title_mapping(&state, "UCUS98701"));
    assert(state.file.title_count == 1);
    assert(state.profile.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_TOUCHPAD);
    assert(state.file.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_TOUCHPAD);

    /* Editing in the per-title scope changes only that disc. */
    NkBindingSource left_stick;
    left_stick.type = NK_BINDING_HOST_BUTTON;
    left_stick.index = NK_HOST_BUTTON_LEFT_STICK;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, left_stick));
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 5000);
    assert(state.profile.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_LEFT_STICK);
    assert(state.file.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_TOUCHPAD);
    assert(state.file.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);

    /* The global scope still shows the global mapping, unchanged. */
    assert(input_settings_set_scope(&state, NULL));
    assert(!input_settings_is_title_scope(&state));
    assert(state.profile.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_TOUCHPAD);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);

    /* Toggling flips between the two, which is what the library card and
     * Controller Settings do. Going back to the global mapping drops the disc's
     * own entry, so that disc's next launch uses the global profile. */
    assert(input_settings_toggle_scope(&state, "UCUS98701"));
    assert(input_settings_is_title_scope(&state));
    assert(state.profile.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_LEFT_STICK);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 5000);
    assert(input_settings_toggle_scope(&state, "UCUS98701"));
    assert(!input_settings_is_title_scope(&state));
    assert(!input_settings_has_title_mapping(&state, "UCUS98701"));
    assert(state.file.title_count == 0);

    /* The page opens for the selected game (#5587). It used to stay on the game edited before,
     * whose mapping the next edit changed and the toggle deleted. */
    assert(input_settings_toggle_scope(&state, "UCUS98701"));
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 5000);
    input_settings_open_for_disc(&state, "TEST80001");
    assert(!input_settings_is_title_scope(&state) && state.file.title_count == 1);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    input_settings_open_for_disc(&state, "UCUS98701");
    assert(strcmp(state.editing_disc_id, "UCUS98701") == 0);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 5000);
    assert(input_settings_toggle_scope(&state, "TEST80001"));
    assert(strcmp(state.editing_disc_id, "TEST80001") == 0);
    assert(input_settings_has_title_mapping(&state, "UCUS98701"));
    input_settings_open_for_disc(&state, NULL);
    assert(!input_settings_is_title_scope(&state));
    input_settings_open_for_disc(&state, "UCUS98701");
    assert(input_settings_toggle_scope(&state, "UCUS98701"));
    input_settings_open_for_disc(&state, "TEST80001");
    assert(input_settings_toggle_scope(&state, "TEST80001"));
    assert(!input_settings_is_title_scope(&state) && state.file.title_count == 0);

    /* A disc ID that cannot name a file is refused and the scope is kept. */
    assert(!input_settings_set_scope(&state, "../escape"));
    assert(!input_settings_is_title_scope(&state));
    assert(!input_settings_toggle_scope(&state, "../escape"));
    assert(state.note_error && strcmp(state.note, "This game can't have its own mapping. "
                                                  "It uses the global one.") == 0);

    /* One game more than the document holds is refused with the reason (#5589): the button
     * used to do nothing and say nothing. The reason goes once the page opens again. */
    {
        InputSettingsState full;
        char id[NK_MAX_DISC_ID_LEN];
        input_settings_init(&full);
        for (int i = 0; i < NK_INPUT_MAX_PER_TITLE; i++) {
            assert(!input_settings_title_mappings_full(&full));
            snprintf(id, sizeof(id), "TEST9000%d", i);
            assert(input_settings_toggle_scope(&full, id) && full.note[0] == '\0');
        }
        assert(input_settings_title_mappings_full(&full));
        input_settings_open_for_disc(&full, "TEST80001");
        full.dirty = false;
        assert(!input_settings_toggle_scope(&full, "TEST80001"));
        assert(!input_settings_is_title_scope(&full) && !full.dirty);
        assert(full.file.title_count == NK_INPUT_MAX_PER_TITLE);
        assert(full.note_error && full.note_control == -1);
        assert(strcmp(full.note, "Only 8 games can have their own mapping. "
                                 "Set one back to global.") == 0);
        input_settings_open_for_disc(&full, "TEST80001");
        assert(full.note[0] == '\0');
        /* Dropping one makes room; the mapping being edited is not dropped. */
        input_settings_open_for_disc(&full, "TEST90001");
        assert(!input_settings_drop_title_mapping(&full, "TEST90001"));
        assert(!input_settings_drop_title_mapping(&full, "TEST80001"));
        assert(input_settings_drop_title_mapping(&full, "TEST90000") && full.dirty);
        assert(input_settings_toggle_scope(&full, "TEST80001"));
        assert(strcmp(full.editing_disc_id, "TEST80001") == 0 && full.note[0] == '\0');

        /* The global mapping can be looked at and changed from a game with its own, which
         * keeps it (#5648): the only way there used to be to drop the game's own. */
        input_settings_set_deadzone(&full, NK_PSP_AXIS_ANALOG_X, 5000);
        assert(input_settings_show_other_mapping(&full, "TEST80001"));
        assert(!input_settings_is_title_scope(&full));
        assert(full.file.title_count == NK_INPUT_MAX_PER_TITLE);
        input_settings_set_deadzone(&full, NK_PSP_AXIS_ANALOG_X, 6000);
        assert(input_settings_show_other_mapping(&full, "TEST80001"));
        assert(strcmp(full.editing_disc_id, "TEST80001") == 0);
        assert(full.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 5000);
        assert(full.file.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 6000);
        /* A game without its own has no other mapping to show, and none is made. */
        assert(input_settings_show_other_mapping(&full, "TEST80001"));
        assert(!input_settings_show_other_mapping(&full, "TEST90000"));
        assert(!input_settings_show_other_mapping(&full, NULL));
        assert(!input_settings_is_title_scope(&full));
        assert(full.file.title_count == NK_INPUT_MAX_PER_TITLE);
    }

    /* Saving writes both mappings: the global one the user edited before, and
     * the per-title one edited after. */
    assert(input_settings_set_scope(&state, "UCUS98701"));
    NkBindingSource rebind;
    rebind.type = NK_BINDING_HOST_BUTTON;
    rebind.index = NK_HOST_BUTTON_LEFT_STICK;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_CROSS, rebind));
    input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 5000);
    input_settings_toggle_touch_pad(&state);
    state.profile.touch[0].button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){500, 500, 150};
    state.profile.touch[1].button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){400, 300, 80};
    assert(input_settings_save(&state, file_path) == NK_OK);
    assert(input_settings_save(&state, file_path) == NK_OK); /* atomic overwrite */

    InputSettingsState reloaded;
    assert(input_settings_load(&reloaded, file_path) == NK_OK);
    assert(reloaded.file.title_count == 1);
    assert(reloaded.file.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_TOUCHPAD);
    assert(reloaded.file.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    const NkInputProfile *resolved =
        input_settings_resolve_for_disc(&reloaded, "UCUS98701", diag, sizeof(diag));
    assert(resolved != NULL);
    assert(resolved->psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_LEFT_STICK);
    assert(resolved->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 5000);
    assert(resolved->touch_pad_off && "this game's touch pad Off did not round-trip");
    assert(resolved->touch[0].button[NK_TOUCH_ZONE_CROSS].size == 150);
    assert(resolved->touch[1].button[NK_TOUCH_ZONE_CROSS].x == 400);
    resolved = input_settings_resolve_for_disc(&reloaded, "TEST80001", diag, sizeof(diag));
    assert(resolved == &reloaded.file.global);
    assert(!resolved->touch_pad_off && "another game must keep the global On");
    assert(!resolved->touch[0].button[NK_TOUCH_ZONE_CROSS].size);

    /* An interrupted write leaves the previous file intact: the temporary file
     * cannot be opened, so the rename never happens and the saved document on
     * disk is still the one that was there. */
    /* Sized for an absolute BUILD_ROOT: a scratch path is much longer than the default. */
    char blocker[NATIVE_TEST_PATH_MAX];
    int blocker_len = snprintf(blocker, sizeof(blocker), "%s.tmp", file_path);
    assert(blocker_len > 0 && (size_t)blocker_len < sizeof(blocker));
#if defined(_WIN32) || defined(_WIN64)
    assert(CreateDirectoryA(blocker, NULL) != 0);
#else
    assert(mkdir(blocker, 0777) == 0);
#endif
    assert(input_settings_set_scope(&state, "UCUS98701"));
    state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 1234;
    assert(input_settings_save(&state, file_path) != NK_OK);
    assert(state.has_save_diagnostic);
    assert(state.save_diagnostic[0] != '\0');
    InputSettingsState after_failed;
    assert(input_settings_load(&after_failed, file_path) == NK_OK);
    assert(after_failed.file.title[0].axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 5000);
#if defined(_WIN32) || defined(_WIN64)
    assert(RemoveDirectoryA(blocker) != 0);
#else
    assert(rmdir(blocker) == 0);
#endif
    assert(input_settings_save(&state, file_path) == NK_OK);
    assert(input_settings_load(&after_failed, file_path) == NK_OK);
    assert(after_failed.file.title[0].axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 1234);

    /* The file the launched runtime is handed carries the effective mapping for
     * that disc and nothing else. */
    char path[NK_MAX_PATH] = {0};
    assert(input_settings_write_disc_profile(&after_failed, "UCUS98701", path, sizeof(path),
                                             diag, sizeof(diag)) == NK_OK);
    assert(strstr(path, "UCUS98701") != NULL);
    assert(native_test_path_within(path, native_test_get_root()));
    if (native_test_get_real_config_probe()[0]) {
        assert(!native_test_path_within(path, native_test_get_real_config_probe()));
    }
    native_test_assert_real_config_untouched();
    NkInputProfile handed;
    assert(nk_input_profile_load(&handed, path, diag, sizeof(diag)) == NK_OK);
    assert(handed.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_LEFT_STICK);
    assert(handed.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 1234);
    assert(handed.touch_pad_off && "the file handed to the runtime must carry this game's Off");
    assert(handed.touch[1].button[NK_TOUCH_ZONE_CROSS].size == 80);
    assert(handed.touch[0].button[NK_TOUCH_ZONE_CROSS].y == 500);
    assert(input_settings_set_scope(&reloaded, "UCUS98701"));
    reloaded.profile.touch[1] = (NkTouchLayout){0};
    assert(input_settings_save(&reloaded, file_path) == NK_OK);
    assert(input_settings_load(&reloaded, file_path) == NK_OK);
    resolved = input_settings_resolve_for_disc(&reloaded, "UCUS98701", diag, sizeof(diag));
    assert(resolved && !resolved->touch[1].button[NK_TOUCH_ZONE_CROSS].size);
    assert(resolved->touch[0].button[NK_TOUCH_ZONE_CROSS].size == 150 && resolved->touch_pad_off);

    /* An unsafe disc ID never produces a path at all. */
    char bad_path[NK_MAX_PATH];
    bad_path[0] = 'x';
    assert(input_settings_write_disc_profile(&after_failed, "../escape", bad_path, sizeof(bad_path),
                                             diag, sizeof(diag)) != NK_OK);
    assert(bad_path[0] == '\0');
    assert(strstr(diag, "disc ID") != NULL);

    /* A config directory that cannot hold the file is an error with a reason,
     * not a silently global launch. Point the per-user config location at a
     * regular file so creating the profile directory cannot succeed. */
    {
#if defined(__APPLE__)
#define NK_TEST_USER_ROOT_ENV "HOME"
#else
#define NK_TEST_USER_ROOT_ENV "XDG_DATA_HOME"
#endif
        const char *blocker_file = RUN_FILE("test_config_blocker");
        FILE *bf = fopen(blocker_file, "wb");
        assert(bf != NULL);
        fputs("not a directory\n", bf);
        fclose(bf);
        /* The variable the host's per-user config folder is under: Android roots every
         * per-user folder at NK_ANDROID_DATA_DIR and has no XDG folders. */
#if defined(_WIN32) || defined(_WIN64)
        const char *config_root_env = "LOCALAPPDATA";
#elif defined(__ANDROID__)
        const char *config_root_env = "NK_ANDROID_DATA_DIR";
#else
        /* Every other POSIX host keeps config under the unified root (#324): the data
           base (XDG_DATA_HOME on Linux, HOME on macOS) is what a regular file blocks. */
        const char *config_root_env = NK_TEST_USER_ROOT_ENV;
#endif
        const char *saved = getenv(config_root_env);
        char saved_copy[1024];
        if (saved) snprintf(saved_copy, sizeof(saved_copy), "%s", saved);
#if defined(_WIN32) || defined(_WIN64) || defined(__ANDROID__)
        test_setenv(config_root_env, blocker_file);
#else
        /* An absolute path: a relative XDG value is ignored, as the XDG spec says (#324). */
        static char blocker_absolute[4096];
        assert(realpath(blocker_file, blocker_absolute) != NULL);
        test_setenv(config_root_env, blocker_absolute);
#endif
        char blocked_path[NK_MAX_PATH];
        blocked_path[0] = 'x';
        assert(input_settings_write_disc_profile(&after_failed, "UCUS98701", blocked_path,
                                                 sizeof(blocked_path), diag, sizeof(diag)) != NK_OK);
        assert(blocked_path[0] == '\0');
        assert(diag[0] != '\0');
        test_setenv(config_root_env, saved ? saved_copy : NULL);
        remove(blocker_file);
        native_test_assert_config_root_isolated();
        native_test_assert_real_config_untouched();
    }

    /* The document the player writes is bounded: a full table refuses another
     * disc rather than dropping one. */
    int fill_count = 0;
    for (; after_failed.file.title_count < NK_INPUT_MAX_PER_TITLE; fill_count++) {
        char disc_id[NK_MAX_DISC_ID_LEN];
        snprintf(disc_id, sizeof(disc_id), "FILL%05d", fill_count);
        assert(input_settings_set_scope(&after_failed, disc_id));
    }
    {
        /* The refusal changes nothing: the table keeps every disc it held, and
         * the scope being edited stays the one chosen last. */
        char scope_before[sizeof(after_failed.editing_disc_id)];
        const bool title_scope_before = input_settings_is_title_scope(&after_failed);
        snprintf(scope_before, sizeof(scope_before), "%s", after_failed.editing_disc_id);
        assert(title_scope_before && scope_before[0] != '\0');
        assert(!input_settings_set_scope(&after_failed, "ONET00TOOMANY"));
        assert(after_failed.file.title_count == NK_INPUT_MAX_PER_TITLE);
        assert(input_settings_is_title_scope(&after_failed) == title_scope_before);
        assert(strcmp(after_failed.editing_disc_id, scope_before) == 0);
        assert(nk_input_profile_file_find_title(&after_failed.file, "ONET00TOOMANY") < 0);
        for (int i = 0; i < fill_count; i++) {
            char disc_id[NK_MAX_DISC_ID_LEN];
            snprintf(disc_id, sizeof(disc_id), "FILL%05d", i);
            assert(nk_input_profile_file_find_title(&after_failed.file, disc_id) >= 0);
        }
    }

    remove(path);
    remove(file_path);
    native_test_assert_real_config_untouched();
    printf("[INPUT_SETTINGS_TEST] Subtest 10 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 11. Hostile Profile Files Through The Player Loader
 * -------------------------------------------------------------------------- */
static void test_hostile_profile_files(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 11: hostile files leave the player at defaults...\n");

    /* A file the user can edit is a file the user can break. Every shape here
     * has to leave the settings screen on the safe default mapping with the
     * diagnostic on screen, never with half a mapping the pad cannot see. */
    static const char *const kHostileFiles[] = {
        "",                                                                     /* empty */
        "   \n",                                                                /* blank */
        "{",                                                                    /* cut short */
        "{\"schema_version\": 2, \"device\": {\"guid\": \"g\"},",                  /* cut mid-object */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\"},"
        "\"calibration\":{\"trigger_threshold\":8192,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[{\"control\":\"cross\"}],\"navigation_bindings\":[]}", /* unbound control */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\"},"
        "\"calibration\":{\"trigger_threshold\":99999,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[],\"navigation_bindings\":[]}",                       /* out of range */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\xFF\"},"
        "\"calibration\":{\"trigger_threshold\":8192,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[],\"navigation_bindings\":[]}",                       /* invalid UTF-8 */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\"},"
        "\"calibration\":{\"trigger_threshold\":8192,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[],\"navigation_bindings\":[],"
        "\"per_title\":[{\"disc_id\":\"NUL\",\"profile\":{}}]}",                  /* reserved name */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\"},"
        "\"calibration\":{\"trigger_threshold\":8192,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[],\"navigation_bindings\":[],"
        "\"per_title\":[{\"disc_id\":\"../../escape\",\"profile\":{}}]}",         /* traversal */
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\"},"
        "\"calibration\":{\"trigger_threshold\":8192,"
        "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
        "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
        "\"psp_bindings\":[],\"navigation_bindings\":[]} TRAILING",               /* garbage */
    };
    static const char kRawNulFile[] =
        "{\"schema_version\":2,\"device\":{\"guid\":\"g\0h\"}}";
    size_t hostile_count = sizeof(kHostileFiles) / sizeof(kHostileFiles[0]);
    const char *path = RUN_FILE("test_hostile_settings.json");


    for (size_t i = 0; i < hostile_count; i++) {
        InputSettingsState state;
        FILE *f = fopen(path, "wb");
        assert(f != NULL);
        assert(fwrite(kHostileFiles[i], 1, strlen(kHostileFiles[i]), f) ==
               strlen(kHostileFiles[i]));
        assert(fclose(f) == 0);

        NkResult res = input_settings_load(&state, path);
        if (res == NK_OK || !state.has_load_diagnostic || state.load_diagnostic[0] == '\0') {
            printf("  hostile file %zu: expected a refusal with a diagnostic, got res=%d\n",
                   i, (int)res);
            assert(0 && "hostile profile file was not refused with a diagnostic");
        }
        assert(state.loaded_from_file);
        assert(state.profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
        assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner ==
               NK_INPUT_DEFAULT_DEADZONE_INNER);
        assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_CROSS].primary.type !=
               NK_BINDING_NONE);
        assert(state.file.title_count == 0);
        assert(state.editing_disc_id[0] == '\0');
        assert(!input_settings_is_title_scope(&state));
        assert(!input_settings_has_conflicts(&state));
        /* A refused document leaves the player usable: a save from here writes
         * the defaults, and that file loads back. */
        if (i == 0 || i == 2) {
            assert(input_settings_save(&state, path) == NK_OK);
            assert(!state.has_save_diagnostic);
            char aside[NK_MAX_PATH + 32];
            snprintf(aside, sizeof(aside), "%s.unreadable.bak", path);
            assert(nk_platform_file_exists(aside));
            assert(remove(aside) == 0);
            InputSettingsState reloaded;
            assert(input_settings_load(&reloaded, path) == NK_OK);
            assert(!reloaded.has_load_diagnostic);
            assert(reloaded.file.title_count == 0);
        }
    }

    /* A NUL byte inside the file is data, not an end of file: the whole document,
     * the bytes after the NUL included, reaches the parser, which refuses the raw
     * control character inside the string. A loader that stopped at the NUL would
     * report the truncated document's unterminated string instead. */
    {
        InputSettingsState state;
        const size_t raw_nul_size = sizeof(kRawNulFile) - 1u;
        FILE *f = fopen(path, "wb");
        assert(f != NULL);
        assert(fwrite(kRawNulFile, 1, raw_nul_size, f) == raw_nul_size);
        assert(fclose(f) == 0);
        assert(input_settings_load(&state, path) != NK_OK);
        assert(state.has_load_diagnostic);
        if (strstr(state.load_diagnostic, "Unescaped control character") == NULL) {
            printf("  raw NUL file: unexpected diagnostic: %s\n", state.load_diagnostic);
            assert(0 && "a raw NUL inside the file was not refused as a control character");
        }
        assert(state.file.title_count == 0);
    }

    /* A disc ID the whitelist refuses never becomes a file name: the write is
     * refused before the profile directory is touched. */
    {
        static const char *const kUnusableIds[] = {
            "", "..", "../escape", "a/b", "NUL", "nul.json", "COM1", "LPT9", "AUX"
        };
        size_t n_ids = sizeof(kUnusableIds) / sizeof(kUnusableIds[0]);
        for (size_t i = 0; i < n_ids; i++) {
            InputSettingsState state;
            char out_path[NK_MAX_PATH];
            char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
            input_settings_init(&state);
            out_path[0] = 'X';
            diag[0] = '\0';
            assert(input_settings_write_disc_profile(&state, kUnusableIds[i], out_path,
                                                    sizeof(out_path), diag, sizeof(diag)) != NK_OK);
            assert(out_path[0] == '\0');
            assert(strstr(diag, "disc ID") != NULL);
        }
    }

    remove(path);
    printf("[INPUT_SETTINGS_TEST] Subtest 11 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 11b. A profile that does not load is kept, never written over (audit 2026-11-17)
 * A JSON typo in a current-version file left the player on the defaults, and the first
 * edit saved them over the file: the global mapping and every per-title one were gone,
 * with no backup. Failing before: no .unreadable.bak existed after that save.
 * -------------------------------------------------------------------------- */
static size_t read_whole_file(const char *path, char *buf, size_t cap) {
    FILE *f = fopen(path, "rb");
    assert(f != NULL);
    size_t n = fread(buf, 1, cap, f);
    assert(fclose(f) == 0);
    return n;
}

static void test_unreadable_profile_is_kept(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 11b: an unreadable profile is kept before a save...\n");
    const char *path = RUN_FILE("test_unreadable_kept.json");
    char aside[NK_MAX_PATH + 32];
    snprintf(aside, sizeof(aside), "%s.unreadable.bak", path);
    (void)remove(aside);

    /* A saved mapping of the user's, then its closing brace lost. */
    InputSettingsState first;
    input_settings_init(&first);
    assert(input_settings_set_deadzone(&first, NK_PSP_AXIS_ANALOG_X, 12345));
    assert(input_settings_save(&first, path) == NK_OK);
    static char broken[65536];
    size_t broken_len = read_whole_file(path, broken, sizeof(broken));
    assert(broken_len > 2 && broken_len < sizeof(broken));
    while (broken_len > 0 && broken[broken_len - 1] != '}') broken_len--;
    assert(broken_len > 0);
    broken_len--;
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(broken, 1, broken_len, f) == broken_len);
    assert(fclose(f) == 0);

    /* The aside name is taken by a folder: the save is refused and the file stays. */
    {
        InputSettingsState blocked;
        assert(input_settings_load(&blocked, path) != NK_OK);
        assert(blocked.has_load_diagnostic && blocked.keep_unreadable);
#if defined(_WIN32) || defined(_WIN64)
        assert(CreateDirectoryA(aside, NULL) != 0);
#else
        assert(mkdir(aside, 0777) == 0);
#endif
        assert(input_settings_set_deadzone(&blocked, NK_PSP_AXIS_ANALOG_X, 2000));
        assert(input_settings_save_if_dirty(&blocked) != NK_OK);
        assert(blocked.has_save_diagnostic && blocked.unsaved);
        assert(strstr(blocked.save_diagnostic, "unreadable.bak") != NULL);
        static char after[65536];
        assert(read_whole_file(path, after, sizeof(after)) == broken_len);
        assert(memcmp(after, broken, broken_len) == 0);
        assert(test_rmdir(aside) == 0);
    }

    /* The first edit's save moves the file aside, then writes the mapping. */
    InputSettingsState state;
    assert(input_settings_load(&state, path) != NK_OK);
    assert(state.has_load_diagnostic && state.keep_unreadable);
    assert(input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 2000));
    assert(input_settings_save_if_dirty(&state) == NK_OK);
    assert(!state.has_save_diagnostic && !state.keep_unreadable);
    assert(nk_platform_file_exists(aside));
    static char kept[65536];
    assert(read_whole_file(aside, kept, sizeof(kept)) == broken_len);
    assert(memcmp(kept, broken, broken_len) == 0);
    /* The Controls page says where it went. */
    assert(state.has_load_diagnostic);
    assert(strstr(state.load_diagnostic, "test_unreadable_kept.json.unreadable.bak") != NULL);

    InputSettingsState reloaded;
    assert(input_settings_load(&reloaded, path) == NK_OK && !reloaded.keep_unreadable);
    assert(reloaded.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 2000);

    /* Later saves write as usual and leave nothing more aside. */
    assert(remove(aside) == 0);
    assert(input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 3000));
    assert(input_settings_save_if_dirty(&state) == NK_OK);
    assert(!nk_platform_file_exists(aside));

    remove(path);
    /* The Controls recovery path must not move an oversized profile out of the way. */
    FILE *large = fopen(path, "wb");
    assert(large && fseek(large, NK_INPUT_PROFILE_MAX_FILE_BYTES, SEEK_SET) == 0);
    assert(fputc('X', large) == 'X' && fclose(large) == 0);
    assert(input_settings_load(&state, path) != NK_OK);
    assert(input_settings_set_deadzone(&state, NK_PSP_AXIS_ANALOG_X, 3000));
    assert(input_settings_save_if_dirty(&state) == NK_ERROR_IO);
    assert(state.unsaved && !nk_platform_file_exists(aside));
    assert(nk_platform_get_file_size(path) == NK_INPUT_PROFILE_MAX_FILE_BYTES + 1);
    assert(remove(path) == 0);
    printf("[INPUT_SETTINGS_TEST] Subtest 11b PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 12. Keyboard keys on the Controls page (#1299)
 * -------------------------------------------------------------------------- */
static void test_keyboard_keys(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 12: keyboard keys listed, rebound, refused, reset, saved...\n");

    /* The profile's default keys (nk_input_profile_init_default) in the page's words. */
    static const char *const expected[INPUT_CONTROL_DIGITAL_COUNT] = {
        "Shift", "Enter", "Up Arrow", "Right Arrow", "Down Arrow",
        "Left Arrow", "Q", "W", "S", "Z", "X", "A", "None", "None"
    };
    const char *file_path = RUN_FILE("test_keyboard_keys_profile.json");
    const int key_c = nk_host_key_from_name("c");
    const int key_x = nk_host_key_from_name("x");
    char buf[64];
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    InputSettingsState state;
    remove(file_path);
    input_settings_init(&state);
    assert(state.device == INPUT_DEVICE_CONTROLLER);

    /* Every PSP button is listed with the key the profile gives it. */
    for (int i = 0; i < INPUT_CONTROL_DIGITAL_COUNT; i++) {
        input_settings_format_key_binding(&state, i, buf, sizeof(buf));
        if (strcmp(buf, expected[i]) != 0) {
            printf("[INPUT_SETTINGS_TEST] %s shows '%s', expected '%s'\n",
                   input_settings_control_name(i), buf, expected[i]);
        }
        assert(strcmp(buf, expected[i]) == 0);
    }
    state.profile.psp_keys[NK_PSP_BTN_HOME].primary = nk_host_key_from_name("kp_5");
    input_settings_format_key_binding(&state, INPUT_CONTROL_BTN_HOME, buf, sizeof(buf));
    assert(strcmp(buf, "Keypad 5") == 0);
    state.profile.psp_keys[NK_PSP_BTN_HOME].primary = NK_HOST_KEY_NONE;

    /* On the keyboard page a chosen button waits for a key, and the key pressed is
     * its key; a controller input does not answer the wait. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_START));
    NkBindingSource south = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_SOUTH, 0 };
    assert(!input_settings_feed_capture_source(&state, south));
    assert(input_settings_is_capturing(&state));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index == NK_HOST_BUTTON_START);
    assert(input_settings_feed_capture_key(&state, key_c));
    assert(!input_settings_is_capturing(&state));
    assert(state.profile.psp_keys[NK_PSP_BTN_START].primary == key_c);
    assert(state.note[0] == '\0');

    /* A key another button uses moves here, and that button takes this one's key:
     * nothing is lost, and the page names the button that changed. */
    assert(input_settings_start_capture(&state, INPUT_CONTROL_BTN_START));
    assert(input_settings_feed_capture_key(&state, key_x));
    assert(!input_settings_is_capturing(&state));
    assert(state.profile.psp_keys[NK_PSP_BTN_START].primary == key_x);
    assert(state.profile.psp_keys[NK_PSP_BTN_CROSS].primary == key_c);
    assert(strcmp(state.note, "PSP Cross now uses C, not X.") == 0);
    assert(state.note_control == INPUT_CONTROL_BTN_CROSS && !state.note_error);
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_START, key_c));
    assert(state.profile.psp_keys[NK_PSP_BTN_CROSS].primary == key_x);
    /* A button's second key counts too: it takes the key's place there. */
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE,
                                     nk_host_key_from_name("rshift")));
    assert(state.profile.psp_keys[NK_PSP_BTN_SELECT].secondary == nk_host_key_from_name("z"));
    assert(strcmp(state.note, "PSP Select now uses Z, not Right Shift.") == 0);
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE, nk_host_key_from_name("z")));
    assert(state.profile.psp_keys[NK_PSP_BTN_SELECT].secondary == nk_host_key_from_name("rshift"));
    /* Escape, F1 and codes past the key table cannot be bound at all. */
    assert(!input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE, 41));
    assert(!input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE, 58));
    assert(!input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE, NK_HOST_KEY_LIMIT));
    assert(strstr(state.note, "can't be used") != NULL && state.note_error);
    assert(state.profile.psp_keys[NK_PSP_BTN_CIRCLE].primary == nk_host_key_from_name("z"));
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);

    /* Reset to defaults resets only the device shown. */
    NkBindingSource left_stick = { NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_STICK, 0 };
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_START, left_stick));
    input_settings_reset_device_to_defaults(&state);
    assert(state.profile.psp_keys[NK_PSP_BTN_START].primary == nk_host_key_from_name("return"));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index ==
           NK_HOST_BUTTON_LEFT_STICK);
    assert(state.note[0] == '\0');
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_START, key_c));
    input_settings_set_device(&state, INPUT_DEVICE_CONTROLLER);
    input_settings_reset_device_to_defaults(&state);
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index == NK_HOST_BUTTON_START);
    assert(state.profile.psp_keys[NK_PSP_BTN_START].primary == key_c);

    /* The key is saved with the mapping and loaded back. */
    assert(input_settings_save(&state, file_path) == NK_OK);
    InputSettingsState loaded;
    assert(input_settings_load(&loaded, file_path) == NK_OK);
    assert(!loaded.has_load_diagnostic);
    input_settings_format_key_binding(&loaded, INPUT_CONTROL_BTN_START, buf, sizeof(buf));
    assert(strcmp(buf, "C") == 0);

    /* A game's own keys reach the file the launched game is handed (NK_INPUT_PROFILE). */
    assert(input_settings_set_scope(&loaded, "UCUS98701"));
    input_settings_set_device(&loaded, INPUT_DEVICE_KEYBOARD);
    assert(input_settings_assign_key(&loaded, INPUT_CONTROL_BTN_HOME, nk_host_key_from_name("h")));
    assert(input_settings_save(&loaded, file_path) == NK_OK);
    char path[NK_MAX_PATH] = {0};
    assert(input_settings_write_disc_profile(&loaded, "UCUS98701", path, sizeof(path),
                                             diag, sizeof(diag)) == NK_OK);
    assert(native_test_path_within(path, native_test_get_root()));
    NkInputProfile handed;
    assert(nk_input_profile_load(&handed, path, diag, sizeof(diag)) == NK_OK);
    assert(handed.psp_keys[NK_PSP_BTN_START].primary == key_c);
    assert(handed.psp_keys[NK_PSP_BTN_HOME].primary == nk_host_key_from_name("h"));

    remove(path);
    remove(file_path);
    printf("[INPUT_SETTINGS_TEST] Subtest 12 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 12b. The stick's keys, the controller's stick, and saving as you go (#1299)
 * -------------------------------------------------------------------------- */
static void test_stick_keys_and_saving(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 12b: stick keys, stick choice, saved as made...\n");
    static const char *const expected[4] = {"I", "K", "J", "L"};
    const char *file_path = RUN_FILE("test_stick_keys_profile.json");
    char buf[64];
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    InputBindingGlyph glyph;
    InputSettingsState state;
    remove(file_path);
    input_settings_init(&state);
    strcpy(state.profile_path, file_path);

    /* The stick's four keys are controls of their own, on the keyboard only. */
    for (int d = 0; d < 4; d++) {
        int control = INPUT_CONTROL_STICK_UP + d;
        assert(input_settings_control_has_keys(control));
        assert(!input_settings_control_bindable(&state, control));
        input_settings_format_key_binding(&state, control, buf, sizeof(buf));
        assert(strcmp(buf, expected[d]) == 0);
        input_settings_key_glyph(&state, control, &glyph);
        assert(glyph.kind == INPUT_GLYPH_KEY && strcmp(glyph.legend, expected[d]) == 0);
    }
    assert(!input_settings_control_has_keys(INPUT_CONTROL_ANALOG_STICK));
    assert(!input_settings_start_capture(&state, INPUT_CONTROL_STICK_UP));
    {
        /* Every control's name, in the pause menu's sentence case. */
        static const char *const names[] = {
            "Select", "Start", "D-pad up", "D-pad right", "D-pad down", "D-pad left",
            "L trigger (L1)", "R trigger (R1)", "Triangle", "Circle", "Cross", "Square",
            "Home", "Hold", "Analog stick", "Stick up", "Stick down", "Stick left", "Stick right"
        };
        assert(sizeof(names) / sizeof(names[0]) == INPUT_CONTROL_TOTAL_COUNT);
        for (int i = 0; i < INPUT_CONTROL_TOTAL_COUNT; ++i) {
            assert(strcmp(input_settings_control_name(i), names[i]) == 0);
        }
    }

    /* On the keyboard a stick key is captured like a button's, and a key a button uses
     * swaps with it. Nothing is written while the wait runs; the change is written
     * once it ends. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(input_settings_start_capture(&state, INPUT_CONTROL_STICK_UP));
    assert(input_settings_save_if_dirty(&state) == NK_OK && !nk_platform_file_exists(file_path));
    assert(input_settings_feed_capture_key(&state, nk_host_key_from_name("w")));
    assert(state.profile.stick_keys[NK_PSP_STICK_UP].primary == nk_host_key_from_name("w"));
    assert(state.profile.psp_keys[NK_PSP_BTN_RTRIGGER].primary == nk_host_key_from_name("i"));
    assert(strcmp(state.note, "PSP R trigger (R1) now uses I, not W.") == 0);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    assert(state.dirty);
    assert(input_settings_save_if_dirty(&state) == NK_OK);
    assert(!state.dirty && nk_platform_file_exists(file_path));
    assert(input_settings_save_if_dirty(&state) == NK_OK);

    InputSettingsState loaded;
    assert(input_settings_load(&loaded, file_path) == NK_OK && !loaded.has_load_diagnostic);
    assert(loaded.profile.stick_keys[NK_PSP_STICK_UP].primary == nk_host_key_from_name("w"));
    assert(loaded.profile.psp_keys[NK_PSP_BTN_RTRIGGER].primary == nk_host_key_from_name("i"));

    /* The keyboard's reset brings the stick keys back too, and is saved. */
    input_settings_reset_device_to_defaults(&state);
    assert(state.profile.stick_keys[NK_PSP_STICK_UP].primary == nk_host_key_from_name("i"));
    assert(state.profile.psp_keys[NK_PSP_BTN_RTRIGGER].primary == nk_host_key_from_name("w"));
    assert(state.dirty && input_settings_save_if_dirty(&state) == NK_OK);

    /* The controller chooses the stick that drives the PSP stick; its calibration
     * stays. The controller's reset puts the left stick back and keeps the keys. */
    input_settings_set_device(&state, INPUT_DEVICE_CONTROLLER);
    assert(!input_settings_stick_is_right(&state));
    state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 9000;
    input_settings_set_stick(&state, true);
    assert(input_settings_stick_is_right(&state));
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis == NK_HOST_AXIS_RIGHTX);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_Y].host_axis == NK_HOST_AXIS_RIGHTY);
    assert(state.profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 9000);
    assert(state.dirty && input_settings_save_if_dirty(&state) == NK_OK);
    assert(input_settings_load(&loaded, file_path) == NK_OK);
    assert(input_settings_stick_is_right(&loaded));
    state.profile.stick_keys[NK_PSP_STICK_LEFT].primary = nk_host_key_from_name("h");
    input_settings_reset_device_to_defaults(&state);
    assert(!input_settings_stick_is_right(&state));
    assert(state.profile.stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("h"));

    /* A refused write (the folder it names is a file) is reported, and not retried
     * until the next change. */
    FILE *blocker = fopen(file_path, "wb");
    assert(blocker != NULL);
    fclose(blocker);
    snprintf(state.profile_path, sizeof(state.profile_path), "%s/profile.json", file_path);
    input_settings_set_stick(&state, true);
    assert(input_settings_save_if_dirty(&state) != NK_OK);
    assert(!state.dirty && state.has_save_diagnostic && state.save_diagnostic[0] != '\0');
    assert(state.unsaved);
    assert(input_settings_save_if_dirty(&state) == NK_OK);   /* not retried every frame */
    /* A swap after a failed write still fails, and says so; the flush that leaving the
     * page or closing does writes it once the folder can be written. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_START, nk_host_key_from_name("x")));
    assert(state.note[0] != '\0' && input_settings_save_if_dirty(&state) != NK_OK);
    assert(state.has_save_diagnostic && state.unsaved);
    /* Leaving stays once to say so (#5915), then goes; a change makes it stay once more. */
    assert(!input_settings_leave(&state) && state.leave_unsaved && state.has_save_diagnostic);
    assert(input_settings_leave(&state) && !state.leave_unsaved && state.unsaved);
    input_settings_set_stick(&state, true);
    assert(!input_settings_leave(&state) && input_settings_leave(&state));
    remove(file_path);
    snprintf(state.profile_path, sizeof(state.profile_path), "%s", file_path);
    assert(input_settings_start_capture(&state, INPUT_CONTROL_STICK_UP));
    assert(input_settings_flush(&state) == NK_OK);
    assert(!state.unsaved && !state.has_save_diagnostic && !input_settings_is_capturing(&state));
    assert(input_settings_load(&loaded, file_path) == NK_OK);
    assert(loaded.profile.psp_keys[NK_PSP_BTN_START].primary == nk_host_key_from_name("x"));
    assert(input_settings_stick_is_right(&loaded));
    assert(input_settings_flush(&state) == NK_OK);           /* nothing left to write */
    assert(input_settings_leave(&state) && !state.leave_unsaved);

    remove(file_path);
    printf("[INPUT_SETTINGS_TEST] Subtest 12b PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 12c. A key listed in both of a control's slots moves whole, and a per-title
 *      mapping the document refuses is reported, not saved as if it were (review)
 * -------------------------------------------------------------------------- */
static void test_per_title_rebind_persists(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 12c: per-title rebinds persist or say why not...\n");
    const char *file_path = RUN_FILE("test_per_title_rebind_profile.json");
    const int key_x = nk_host_key_from_name("x");
    const int key_c = nk_host_key_from_name("c");
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    InputSettingsState state;
    InputSettingsState loaded;
    remove(file_path);
    input_settings_init(&state);
    snprintf(state.profile_path, sizeof(state.profile_path), "%s", file_path);
    assert(input_settings_set_scope(&state, "TEST00005"));
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    /* Cross lists X in both slots, which the profile allows. */
    state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary = key_x;
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_START, key_x));
    assert(state.profile.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("return"));
    assert(state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary == NK_HOST_KEY_NONE);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    assert(input_settings_save_if_dirty(&state) == NK_OK && !state.has_save_diagnostic);
    assert(input_settings_load(&loaded, file_path) == NK_OK);
    assert(input_settings_set_scope(&loaded, "TEST00005"));
    assert(loaded.profile.psp_keys[NK_PSP_BTN_START].primary == key_x);

    /* The controller likewise: a button listed in both slots leaves both. */
    input_settings_set_device(&state, INPUT_DEVICE_CONTROLLER);
    NkBindingSource north = {NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_NORTH, 0};
    state.profile.psp_buttons[INPUT_CONTROL_BTN_TRIANGLE].secondary = north;
    assert(input_settings_assign_binding(&state, INPUT_CONTROL_BTN_SQUARE, north));
    assert(state.profile.psp_buttons[INPUT_CONTROL_BTN_TRIANGLE].secondary.type == NK_BINDING_NONE);
    assert(nk_input_profile_validate(&state.profile, diag, sizeof(diag)) == NK_OK);
    assert(input_settings_save_if_dirty(&state) == NK_OK);

    /* A per-title mapping the document refuses is not written over the old one as if
     * saved: the save fails, says why, and the mapping stays unsaved. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    state.profile.psp_keys[NK_PSP_BTN_SQUARE].secondary = key_c;
    state.profile.psp_keys[NK_PSP_BTN_CIRCLE].secondary = key_c;   /* one key, two controls */
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_HOME, nk_host_key_from_name("h")));
    assert(state.has_save_diagnostic && state.unsaved);
    assert(input_settings_save_if_dirty(&state) != NK_OK);
    assert(state.has_save_diagnostic && state.unsaved && state.save_diagnostic[0] != '\0');
    assert(input_settings_load(&loaded, file_path) == NK_OK);
    assert(input_settings_set_scope(&loaded, "TEST00005"));
    assert(loaded.profile.psp_keys[NK_PSP_BTN_HOME].primary == NK_HOST_KEY_NONE);

    remove(file_path);
    printf("[INPUT_SETTINGS_TEST] Subtest 12c PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * 13. The prompt glyph beside each binding on the Controls page (#1299)
 * -------------------------------------------------------------------------- */
static void expect_glyph(const InputBindingGlyph *glyph, InputGlyphKind kind, const char *legend,
                         const char *what) {
    if (glyph->kind != kind || strcmp(glyph->legend, legend) != 0) {
        printf("[INPUT_SETTINGS_TEST] %s: glyph %d '%s', expected %d '%s'\n", what,
               (int)glyph->kind, glyph->legend, (int)kind, legend);
    }
    assert(glyph->kind == kind && strcmp(glyph->legend, legend) == 0);
}

static void test_binding_glyphs(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 13: a glyph for every binding, keyboard and controller...\n");

    /* The default keys: keycaps with the legend the key prints, the arrows as arrows. */
    static const struct { InputGlyphKind kind; const char *legend; } keys[INPUT_CONTROL_DIGITAL_COUNT] = {
        {INPUT_GLYPH_KEY, "SHIFT"}, {INPUT_GLYPH_KEY, "ENTER"}, {INPUT_GLYPH_ARROW_KEY, ""},
        {INPUT_GLYPH_ARROW_KEY, ""}, {INPUT_GLYPH_ARROW_KEY, ""}, {INPUT_GLYPH_ARROW_KEY, ""},
        {INPUT_GLYPH_KEY, "Q"}, {INPUT_GLYPH_KEY, "W"}, {INPUT_GLYPH_KEY, "S"},
        {INPUT_GLYPH_KEY, "Z"}, {INPUT_GLYPH_KEY, "X"}, {INPUT_GLYPH_KEY, "A"},
        {INPUT_GLYPH_NONE, ""}, {INPUT_GLYPH_NONE, ""}
    };
    /* The default controller mapping: face buttons by position, Back named the way an
     * Xbox-style pad (A south) names it; Home is unbound (Guide pauses the game). */
    static const struct { InputGlyphKind kind; const char *legend; } pad[INPUT_CONTROL_DIGITAL_COUNT] = {
        {INPUT_GLYPH_PAD_LEGEND, "VIEW"}, {INPUT_GLYPH_PAD_START, ""}, {INPUT_GLYPH_DPAD, ""},
        {INPUT_GLYPH_DPAD, ""}, {INPUT_GLYPH_DPAD, ""}, {INPUT_GLYPH_DPAD, ""},
        {INPUT_GLYPH_SHOULDER_LEFT, ""}, {INPUT_GLYPH_SHOULDER_RIGHT, ""},
        {INPUT_GLYPH_FACE_NORTH, ""}, {INPUT_GLYPH_FACE_EAST, ""}, {INPUT_GLYPH_FACE_SOUTH, ""},
        {INPUT_GLYPH_FACE_WEST, ""}, {INPUT_GLYPH_NONE, ""}, {INPUT_GLYPH_NONE, ""}
    };
    InputSettingsState state;
    InputBindingGlyph glyph;
    input_settings_init(&state);
    for (int i = 0; i < INPUT_CONTROL_DIGITAL_COUNT; i++) {
        input_settings_key_glyph(&state, i, &glyph);
        expect_glyph(&glyph, keys[i].kind, keys[i].legend, input_settings_control_name(i));
        input_settings_pad_glyph(&state, i, INPUT_PAD_NAMES_A_SOUTH, &glyph);
        expect_glyph(&glyph, pad[i].kind, pad[i].legend, input_settings_control_name(i));
    }

    /* A keycap prints what the key prints: one legend for a key's left and right and
     * its keypad copy, short forms for the long names; a second key alone is shown. */
    static const struct { const char *name; const char *legend; } legends[] = {
        {"rshift", "SHIFT"}, {"lctrl", "CTRL"}, {"ralt", "ALT"}, {"backspace", "BKSP"},
        {"pagedown", "PG DN"}, {"delete", "DEL"}, {"kp_enter", "ENTER"}, {"kp_5", "5"},
        {"kp_divide", "/"}, {"space", "SPACE"}, {"semicolon", ";"}, {"7", "7"},
        /* The mouse buttons (#1791). */
        {"mouse:left", "L CLICK"}, {"mouse:middle", "M CLICK"}, {"mouse:right", "R CLICK"},
        {"mouse:x1", "MOUSE 4"}, {"mouse:x2", "MOUSE 5"}
    };
    for (size_t i = 0; i < sizeof(legends) / sizeof(legends[0]); i++) {
        state.profile.psp_keys[NK_PSP_BTN_HOME].primary = nk_host_key_from_name(legends[i].name);
        assert(state.profile.psp_keys[NK_PSP_BTN_HOME].primary != NK_HOST_KEY_NONE);
        input_settings_key_glyph(&state, INPUT_CONTROL_BTN_HOME, &glyph);
        expect_glyph(&glyph, INPUT_GLYPH_KEY, legends[i].legend, legends[i].name);
    }
    state.profile.psp_keys[NK_PSP_BTN_SELECT].primary = NK_HOST_KEY_NONE;
    input_settings_key_glyph(&state, INPUT_CONTROL_BTN_SELECT, &glyph);
    expect_glyph(&glyph, INPUT_GLYPH_KEY, "SHIFT", "Select's second key alone");

    /* A rebound key changes the glyph with the words. */
    input_settings_set_device(&state, INPUT_DEVICE_KEYBOARD);
    assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_START, nk_host_key_from_name("c")));
    input_settings_key_glyph(&state, INPUT_CONTROL_BTN_START, &glyph);
    expect_glyph(&glyph, INPUT_GLYPH_KEY, "C", "Start after rebinding to C");
    /* A mouse button is a key of the mapping (#1791): it binds, reads and moves like one. */
    {
        char words[64];
        assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_CROSS, NK_HOST_KEY_MOUSE_LEFT));
        input_settings_format_key_binding(&state, INPUT_CONTROL_BTN_CROSS, words, sizeof(words));
        assert(strcmp(words, "Left Click") == 0);
        input_settings_key_glyph(&state, INPUT_CONTROL_BTN_CROSS, &glyph);
        expect_glyph(&glyph, INPUT_GLYPH_KEY, "L CLICK", "Cross after binding the left button");
        assert(input_settings_assign_key(&state, INPUT_CONTROL_BTN_CIRCLE, NK_HOST_KEY_MOUSE_LEFT));
        assert(state.profile.psp_keys[NK_PSP_BTN_CIRCLE].primary == NK_HOST_KEY_MOUSE_LEFT);
        assert(state.profile.psp_keys[NK_PSP_BTN_CROSS].primary != NK_HOST_KEY_MOUSE_LEFT &&
               state.profile.psp_keys[NK_PSP_BTN_CROSS].secondary != NK_HOST_KEY_MOUSE_LEFT);
        assert(nk_input_profile_validate(&state.profile, NULL, 0) == NK_OK);
    }

    /* A pad input with no glyph of its own is named the way the pad's family names it. */
    static const struct { NkBindingSource source; const char *legends[INPUT_PAD_NAMES_COUNT]; } pills[] = {
        {{NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_BACK, 0}, {"BACK", "VIEW", "-", "CREATE"}},
        {{NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_GUIDE, 0}, {"HOME", "GUIDE", "HOME", "HOME"}},
        {{NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_STICK, 0}, {"LS", "LS", "LS", "L3"}},
        {{NK_BINDING_HOST_TRIGGER, NK_HOST_AXIS_LEFT_TRIGGER, 0}, {"LT", "LT", "ZL", "L2"}},
        {{NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_RIGHT_TRIGGER, 0}, {"RT", "RT", "ZR", "R2"}},
        {{NK_BINDING_HOST_AXIS_NEG, NK_HOST_AXIS_RIGHTY, 0}, {"RS", "RS", "RS", "RS"}},
        {{NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_LEFT_PADDLE1, 0}, {"P3", "P3", "P3", "P3"}}
    };
    for (size_t i = 0; i < sizeof(pills) / sizeof(pills[0]); i++) {
        state.profile.psp_buttons[INPUT_CONTROL_BTN_HOME].primary = pills[i].source;
        for (int names = 0; names < INPUT_PAD_NAMES_COUNT; names++) {
            input_settings_pad_glyph(&state, INPUT_CONTROL_BTN_HOME, (InputPadNames)names, &glyph);
            expect_glyph(&glyph, INPUT_GLYPH_PAD_LEGEND, pills[i].legends[names], "a pad pill");
        }
    }
    /* A control with only a second source shows it; one with none shows no glyph. */
    state.profile.psp_buttons[INPUT_CONTROL_BTN_HOLD].secondary =
        (NkBindingSource){NK_BINDING_HOST_BUTTON, NK_HOST_BUTTON_WEST, 0};
    input_settings_pad_glyph(&state, INPUT_CONTROL_BTN_HOLD, INPUT_PAD_NAMES_NEUTRAL, &glyph);
    expect_glyph(&glyph, INPUT_GLYPH_FACE_WEST, "", "Hold's second source alone");
    input_settings_pad_glyph(&state, INPUT_CONTROL_ANALOG_STICK, INPUT_PAD_NAMES_NEUTRAL, &glyph);
    expect_glyph(&glyph, INPUT_GLYPH_NONE, "", "the stick is not a digital control");
    input_settings_key_glyph(NULL, 0, &glyph);
    expect_glyph(&glyph, INPUT_GLYPH_NONE, "", "no state");
    printf("[INPUT_SETTINGS_TEST] Subtest 13 PASSED!\n");
}

/* This test links no maths library. */
static float touch_abs(float v) { return v < 0.0f ? -v : v; }
static float touch_min(float a, float b) { return a < b ? a : b; }
static float touch_max(float a, float b) { return a > b ? a : b; }
static float touch_length(float x, float y) {
    const float sq = x * x + y * y;
    float r = touch_abs(x) + touch_abs(y);
    for (int i = 0; r > 0.0f && i < 20; i++) r = 0.5f * (r + sq / r);
    return r;
}

/* A point of the touch layout (nk_input_profile.h) in a window's normalised coordinates, for a
 * window of shape `s`: `h` window heights from its left edge, its right edge or its
 * middle. */
static float touch_from_left(NkTouchShape s, float h) { return h / s.aspect; }
static float touch_from_right(NkTouchShape s, float h) { return 1.0f - h / s.aspect; }
static float touch_from_middle(NkTouchShape s, float h) { return 0.5f + h / s.aspect; }

static void touch_expect(const NkTouchControls *tc, uint32_t buttons, uint8_t lx, uint8_t ly,
                         const char *what) {
    uint32_t b = 0xFFFFFFFFu;
    uint8_t x = 0, y = 0;
    nk_touch_controls_sample(tc, &b, &x, &y);
    if (b != buttons || x != lx || y != ly) {
        printf("[INPUT_SETTINGS_TEST] touch: %s: got 0x%x %u,%u, expected 0x%x %u,%u\n", what,
               (unsigned)b, (unsigned)x, (unsigned)y, (unsigned)buttons, (unsigned)lx, (unsigned)ly);
    }
    assert(b == buttons && x == lx && y == ly);
}

static void test_touch_controls(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 14: touch-to-PSP controls mapping (#3444 stage 5)\n");
    NkTouchControls tc;
    /* A 16:9 window, the PSP screen's shape, and a 2400 x 1080 phone in landscape, none with a
     * known size on the glass. */
    const NkTouchShape wide = {1920.0f / 1080.0f, 0.0f}, psp = {480.0f / 272.0f, 0.0f};
    const NkTouchShape phone = {2400.0f / 1080.0f, 0.0f}, no_shape = {0.0f, 0.0f};
    const uint32_t cross = NK_PSP_BTN_CROSS_BIT, circle = NK_PSP_BTN_CIRCLE_BIT;
    const uint32_t triangle = NK_PSP_BTN_TRIANGLE_BIT;

    nk_touch_controls_init(&tc);
    touch_expect(&tc, 0u, 128, 128, "no finger");
    /* No controls at all: nothing is written, and the sample is the idle one. */
    nk_touch_controls_init(NULL);
    nk_touch_controls_finger_down(NULL, 1, 0.5f, 0.5f, wide);
    nk_touch_controls_finger_motion(NULL, 1, 0.5f, 0.5f, wide);
    nk_touch_controls_finger_up(NULL, 1);
    touch_expect(NULL, 0u, 128, 128, "no controls");

    /* Each zone at its middle, and the D-pad's eight sectors, on a 16:9 window. */
    struct { float x; float y; uint32_t bit; const char *name; } cases[] = {
        { touch_from_left(wide, 0.15f), 0.09f, NK_PSP_BTN_LTRIGGER_BIT, "L" },
        { touch_from_right(wide, 0.15f), 0.09f, NK_PSP_BTN_RTRIGGER_BIT, "R" },
        { touch_from_middle(wide, -0.13f), 0.91f, NK_PSP_BTN_SELECT_BIT, "Select" },
        { touch_from_middle(wide, 0.13f), 0.91f, NK_PSP_BTN_START_BIT, "Start" },
        { touch_from_right(wide, 0.26f), 0.41f, triangle, "Triangle" },
        { touch_from_right(wide, 0.11f), 0.56f, circle, "Circle" },
        { touch_from_right(wide, 0.26f), 0.71f, cross, "Cross" },
        { touch_from_right(wide, 0.41f), 0.56f, NK_PSP_BTN_SQUARE_BIT, "Square" },
        { touch_from_left(wide, 0.26f), 0.37f, NK_PSP_BTN_UP_BIT, "D-pad up" },
        { touch_from_left(wide, 0.26f), 0.53f, NK_PSP_BTN_DOWN_BIT, "D-pad down" },
        { touch_from_left(wide, 0.18f), 0.45f, NK_PSP_BTN_LEFT_BIT, "D-pad left" },
        { touch_from_left(wide, 0.34f), 0.45f, NK_PSP_BTN_RIGHT_BIT, "D-pad right" },
        { touch_from_left(wide, 0.32f), 0.39f, NK_PSP_BTN_UP_BIT | NK_PSP_BTN_RIGHT_BIT, "D-pad up-right" },
        { touch_from_left(wide, 0.20f), 0.51f, NK_PSP_BTN_DOWN_BIT | NK_PSP_BTN_LEFT_BIT, "D-pad down-left" },
        /* 20 degrees off up is still up; 25 degrees is the diagonal (the border is 22.5). */
        { touch_from_left(wide, 0.26f + 0.0364f), 0.35f, NK_PSP_BTN_UP_BIT, "D-pad 20 degrees" },
        { touch_from_left(wide, 0.26f + 0.0466f), 0.35f, NK_PSP_BTN_UP_BIT | NK_PSP_BTN_RIGHT_BIT, "D-pad 25 degrees" },
        { touch_from_left(wide, 0.26f), 0.45f, 0u, "D-pad middle" },
        { 0.50f, 0.50f, 0u, "the screen's middle" },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        nk_touch_controls_finger_down(&tc, 100 + (int64_t)i, cases[i].x, cases[i].y, wide);
        touch_expect(&tc, cases[i].bit, 128, 128, cases[i].name);
        nk_touch_controls_finger_up(&tc, 100 + (int64_t)i);
        touch_expect(&tc, 0u, 128, 128, "after the UP");
    }

    /* The stick: 0.4 of the zone's radius (0.14 heights) is 179 right and 77 left (128 is
     * the middle, and the low side has one step more), and a drag past the rim stays at the
     * edge. A stick finger dragged over another zone still presses nothing. */
    {
        const float sx = 0.26f, sy = 0.78f, d = 0.4f * 0.14f;
        nk_touch_controls_finger_down(&tc, 1, touch_from_left(wide, sx), sy, wide);
        touch_expect(&tc, 0u, 128, 128, "stick finger at the middle");
        nk_touch_controls_finger_motion(&tc, 1, touch_from_left(wide, sx + d), sy + d, wide);
        touch_expect(&tc, 0u, 179, 179, "stick 0.4 right and down");
        nk_touch_controls_finger_motion(&tc, 1, touch_from_left(wide, sx - d), sy - d, wide);
        touch_expect(&tc, 0u, 77, 77, "stick 0.4 left and up");
        /* Up into the D-pad's zone: the stick is pushed up, and no D-pad button is pressed. */
        nk_touch_controls_finger_motion(&tc, 1, touch_from_left(wide, sx), 0.39f, wide);
        touch_expect(&tc, 0u, 128, 0, "stick dragged up over the D-pad");
        nk_touch_controls_finger_up(&tc, 1);
        touch_expect(&tc, 0u, 128, 128, "stick finger lifted");
    }

    /* The stick starts under the thumb (#5858): wherever it lands in the stick's zone or beside it
     * is the middle. Past the rim the centre comes along, so the stick stays fully pushed that way
     * and keeps the thumb's direction, and a turn back acts at once, not after the way back to
     * where the thumb landed. Lifted, the next thumb starts anew. */
    {
        const float r = 0.14f;
        const float lands[][2] = {{0.26f, 0.78f}, {0.36f, 0.72f}, {0.17f, 0.85f}, {0.49f, 0.80f},
                                  {0.44f, 0.93f}, {0.42f, 0.62f}};
        float cx = 0.0f, cy = 0.0f;
        for (size_t i = 0; i < sizeof(lands) / sizeof(lands[0]); i++) {
            const float x = lands[i][0], y = lands[i][1];
            assert(!nk_touch_controls_stick_centre(&tc, &cx, &cy));
            nk_touch_controls_finger_down(&tc, 6, touch_from_left(wide, x), y, wide);
            touch_expect(&tc, 0u, 128, 128, "a thumb that lands off the stick's middle");
            assert(nk_touch_controls_stick_centre(&tc, &cx, &cy));
            assert(touch_abs(cx - x) < 0.001f && touch_abs(cy - y) < 0.001f);
            nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, x + 0.4f * r), y, wide);
            touch_expect(&tc, 0u, 179, 128, "0.4 of the way to the rim");
            nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, x + 3.0f * r), y, wide);
            touch_expect(&tc, 0u, 255, 128, "far past the rim");
            assert(nk_touch_controls_stick_centre(&tc, &cx, &cy));
            assert(touch_abs(cx - (x + 2.0f * r)) < 0.001f && touch_abs(cy - y) < 0.001f);
            nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, x + 2.6f * r), y, wide);
            touch_expect(&tc, 0u, 204, 128, "a turn back of 0.4 radii");
            nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, x + r), y, wide);
            touch_expect(&tc, 0u, 0, 128, "a turn back past the rim on the other side");
            nk_touch_controls_finger_up(&tc, 6);
            touch_expect(&tc, 0u, 128, 128, "the thumb lifted");
        }
        /* Direction: three right and one and a half up stays two to one, the longer axis full. */
        nk_touch_controls_finger_down(&tc, 6, touch_from_left(wide, 0.26f), 0.78f, wide);
        nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, 0.26f + 3.0f * r), 0.78f - 1.5f * r, wide);
        touch_expect(&tc, 0u, 255, 64, "a slide past the rim keeps its direction");
        /* Another finger presses and lifts meanwhile: the stick stays as it is. */
        nk_touch_controls_finger_down(&tc, 7, touch_from_right(wide, 0.26f), 0.71f, wide);
        touch_expect(&tc, cross, 255, 64, "Cross with the stick held past its rim");
        nk_touch_controls_finger_down(&tc, 8, touch_from_left(wide, 0.26f), 0.78f, wide);
        touch_expect(&tc, cross, 255, 64, "a second finger where the stick was");
        nk_touch_controls_finger_up(&tc, 7);
        touch_expect(&tc, 0u, 255, 64, "Cross lifted, the stick still held");
        nk_touch_controls_init(&tc);
        /* The same with the longer way up: one and a half right and three up. */
        nk_touch_controls_finger_down(&tc, 6, touch_from_left(wide, 0.26f), 0.78f, wide);
        nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, 0.26f + 1.5f * r), 0.78f - 3.0f * r, wide);
        touch_expect(&tc, 0u, 192, 0, "a slide past the rim, longer up than right, keeps its direction");
        nk_touch_controls_init(&tc);
        /* A thumb that lands close to the screen's edge still gets the stick fully pushed that
         * way before it runs off the glass, and past the edge of the zone's room it is no stick. */
        nk_touch_controls_finger_down(&tc, 6, touch_from_left(wide, 0.10f), 0.90f, wide);
        touch_expect(&tc, 0u, 128, 128, "a thumb near the corner");
        nk_touch_controls_finger_motion(&tc, 6, touch_from_left(wide, 0.02f), 0.98f, wide);
        touch_expect(&tc, 0u, 0, 255, "a push into the corner");
        nk_touch_controls_init(&tc);
        const float beside[][2] = {{0.54f, 0.78f}, {0.45f, 0.58f}, {0.26f, 0.60f}, {0.26f, 0.585f}};
        for (size_t i = 0; i < sizeof(beside) / sizeof(beside[0]); i++) {
            nk_touch_controls_finger_down(&tc, 6, touch_from_left(wide, beside[i][0]), beside[i][1], wide);
            /* 0.60 is in the free strip under the D-pad: the last point is beside the D-pad. */
            assert(nk_touch_controls_stick_centre(&tc, &cx, &cy) == (i == 2));
            nk_touch_controls_init(&tc);
        }
    }

    /* A finger lets go of a button only a little outside its edge (#5858): 0.02 heights outside it
     * holds, 0.04 it does not, and back at 0.02 it still does not, as a finger that lands there
     * presses nothing. One that slides to the next face button holds that one as soon as it is on
     * it. The D-pad, whose middle stays, does the same. */
    {
        const float cx = 0.26f, cy = 0.71f, r = 0.075f;
        for (int side = 0; side < 4; side++) {
            const float ux = side == 0 ? 1.0f : side == 1 ? -1.0f : 0.0f;
            const float uy = side == 2 ? 1.0f : side == 3 ? -1.0f : 0.0f;
            nk_touch_controls_finger_down(&tc, 9, touch_from_right(wide, cx + ux * (r - 0.01f)),
                                          cy + uy * (r - 0.01f), wide);
            touch_expect(&tc, cross, 128, 128, "at Cross's edge");
            nk_touch_controls_finger_motion(&tc, 9, touch_from_right(wide, cx + ux * (r + 0.02f)),
                                            cy + uy * (r + 0.02f), wide);
            touch_expect(&tc, cross, 128, 128, "a small movement over Cross's edge");
            nk_touch_controls_finger_motion(&tc, 9, touch_from_right(wide, cx + ux * (r + 0.04f)),
                                            cy + uy * (r + 0.04f), wide);
            touch_expect(&tc, 0u, 128, 128, "well off Cross");
            nk_touch_controls_finger_motion(&tc, 9, touch_from_right(wide, cx + ux * (r + 0.02f)),
                                            cy + uy * (r + 0.02f), wide);
            touch_expect(&tc, 0u, 128, 128, "back beside Cross, let go before");
            nk_touch_controls_finger_up(&tc, 9);
        }
        nk_touch_controls_finger_down(&tc, 9, touch_from_right(wide, 0.26f), 0.71f, wide);
        /* From Cross to Circle, 0.212 apart: 0.10 along only Cross, 0.14 along only Circle. */
        nk_touch_controls_finger_motion(&tc, 9, touch_from_right(wide, 0.26f - 0.0707f), 0.71f - 0.0707f, wide);
        touch_expect(&tc, cross, 128, 128, "on the way from Cross to Circle");
        nk_touch_controls_finger_motion(&tc, 9, touch_from_right(wide, 0.26f - 0.099f), 0.71f - 0.099f, wide);
        touch_expect(&tc, circle, 128, 128, "slid from Cross onto Circle");
        nk_touch_controls_finger_up(&tc, 9);
        nk_touch_controls_finger_down(&tc, 9, touch_from_left(wide, 0.37f), 0.45f, wide);
        nk_touch_controls_finger_motion(&tc, 9, touch_from_left(wide, 0.40f), 0.45f, wide);
        touch_expect(&tc, NK_PSP_BTN_RIGHT_BIT, 128, 128, "a small movement over the D-pad's edge");
        nk_touch_controls_finger_motion(&tc, 9, touch_from_left(wide, 0.42f), 0.45f, wide);
        touch_expect(&tc, 0u, 128, 128, "well off the D-pad");
        nk_touch_controls_init(&tc);
    }

    /* The window's shape (S1): on a 2400 x 1080 phone a 45-degree drag is 45 degrees on the
     * stick, the right-hand zones stay at their distance from the right edge, and a zone is
     * round in pixels. */
    {
        const float d = 0.4f * 0.14f;   /* in heights: 60.48 px each way on 1080 px */
        nk_touch_controls_finger_down(&tc, 2, touch_from_left(phone, 0.26f), 0.78f, phone);
        nk_touch_controls_finger_motion(&tc, 2, touch_from_left(phone, 0.26f + d), 0.78f - d, phone);
        touch_expect(&tc, 0u, 179, 77, "a 45-degree drag on 2400 x 1080");
        nk_touch_controls_finger_up(&tc, 2);
        nk_touch_controls_finger_down(&tc, 3, touch_from_right(phone, 0.26f), 0.71f, phone);
        touch_expect(&tc, cross, 128, 128, "Cross on 2400 x 1080");
        nk_touch_controls_finger_up(&tc, 3);
        /* 100 px left of Cross's middle is past its 81 px radius. */
        nk_touch_controls_finger_down(&tc, 4, touch_from_right(phone, 0.26f) - 100.0f / 2400.0f,
                                      0.71f, phone);
        touch_expect(&tc, 0u, 128, 128, "100 px left of Cross on 2400 x 1080");
        nk_touch_controls_finger_up(&tc, 4);
        /* An aspect that is not above 0 is the PSP screen's. */
        nk_touch_controls_finger_down(&tc, 5, touch_from_right(psp, 0.26f), 0.71f, no_shape);
        touch_expect(&tc, cross, 128, 128, "Cross with no aspect");
        nk_touch_controls_finger_up(&tc, 5);
    }

    /* Several fingers at once: the stick, Cross and R; then the Cross finger slides off. */
    nk_touch_controls_finger_down(&tc, 10, touch_from_left(wide, 0.26f), 0.78f, wide);
    nk_touch_controls_finger_down(&tc, 11, touch_from_right(wide, 0.26f), 0.71f, wide);
    nk_touch_controls_finger_down(&tc, 12, touch_from_right(wide, 0.15f), 0.09f, wide);
    nk_touch_controls_finger_motion(&tc, 10, touch_from_left(wide, 0.56f), 0.48f, wide);
    touch_expect(&tc, cross | NK_PSP_BTN_RTRIGGER_BIT, 255, 0, "stick, Cross and R together");
    nk_touch_controls_finger_motion(&tc, 11, 0.50f, 0.50f, wide);
    touch_expect(&tc, NK_PSP_BTN_RTRIGGER_BIT, 255, 0, "the Cross finger slid off");
    nk_touch_controls_init(&tc);
    touch_expect(&tc, 0u, 128, 128, "init lets go of every finger");

    /* A second finger in the stick zone is not the stick and presses nothing; once the stick
     * finger lifts, the next finger to go down there is the stick. */
    {
        const float d = 0.4f * 0.14f;
        nk_touch_controls_finger_down(&tc, 20, touch_from_left(wide, 0.26f), 0.78f, wide);
        nk_touch_controls_finger_motion(&tc, 20, touch_from_left(wide, 0.26f + d), 0.78f, wide);
        nk_touch_controls_finger_down(&tc, 21, touch_from_left(wide, 0.26f - d), 0.78f, wide);
        touch_expect(&tc, 0u, 179, 128, "a second finger in the stick zone");
        nk_touch_controls_finger_motion(&tc, 21, touch_from_left(wide, 0.26f - 2.0f * d), 0.78f, wide);
        touch_expect(&tc, 0u, 179, 128, "the second finger moved");
        nk_touch_controls_finger_up(&tc, 20);
        touch_expect(&tc, 0u, 128, 128, "the stick finger lifted, the second still down");
        nk_touch_controls_finger_down(&tc, 22, touch_from_left(wide, 0.26f - d), 0.78f, wide);
        touch_expect(&tc, 0u, 128, 128, "a new finger takes the free stick");
        nk_touch_controls_finger_motion(&tc, 22, touch_from_left(wide, 0.26f - 2.0f * d), 0.78f, wide);
        touch_expect(&tc, 0u, 77, 128, "the new stick finger moved");
        nk_touch_controls_init(&tc);
    }

    /* A stick finger whose id goes down again (its UP was lost) is the stick again (W3), and
     * a button finger's DOWN anew presses only what is under it now. */
    {
        const float d = 0.4f * 0.14f;
        nk_touch_controls_finger_down(&tc, 30, touch_from_left(wide, 0.26f), 0.78f, wide);
        nk_touch_controls_finger_motion(&tc, 30, touch_from_left(wide, 0.26f + d), 0.78f, wide);
        touch_expect(&tc, 0u, 179, 128, "stick finger before its DOWN anew");
        nk_touch_controls_finger_down(&tc, 30, touch_from_left(wide, 0.26f - d), 0.78f, wide);
        touch_expect(&tc, 0u, 128, 128, "stick finger after its DOWN anew");
        nk_touch_controls_finger_motion(&tc, 30, touch_from_left(wide, 0.26f - 2.0f * d), 0.78f, wide);
        touch_expect(&tc, 0u, 77, 128, "that finger moved");
        nk_touch_controls_finger_down(&tc, 31, touch_from_right(wide, 0.26f), 0.71f, wide);
        nk_touch_controls_finger_down(&tc, 31, touch_from_right(wide, 0.11f), 0.56f, wide);
        touch_expect(&tc, circle, 77, 128, "a Cross finger down anew on Circle");
        nk_touch_controls_init(&tc);
    }

    /* Ten fingers are tracked; an eleventh is ignored and takes no finger's slot, and its UP
     * lets go of nothing. Once a finger lifts, a new one is tracked again. */
    {
        nk_touch_controls_finger_down(&tc, 40, touch_from_right(wide, 0.26f), 0.71f, wide);
        for (int64_t id = 41; id < 49; id++) {
            nk_touch_controls_finger_down(&tc, id, 0.50f, 0.50f, wide);
        }
        nk_touch_controls_finger_down(&tc, 49, touch_from_right(wide, 0.11f), 0.56f, wide);
        touch_expect(&tc, cross | circle, 128, 128, "ten fingers");
        nk_touch_controls_finger_down(&tc, 50, touch_from_right(wide, 0.26f), 0.41f, wide);
        touch_expect(&tc, cross | circle, 128, 128, "an eleventh finger");
        nk_touch_controls_finger_motion(&tc, 50, touch_from_right(wide, 0.41f), 0.56f, wide);
        nk_touch_controls_finger_up(&tc, 50);
        touch_expect(&tc, cross | circle, 128, 128, "the eleventh finger moved and lifted");
        nk_touch_controls_finger_up(&tc, 40);
        touch_expect(&tc, circle, 128, 128, "the Cross finger lifted");
        nk_touch_controls_finger_down(&tc, 51, touch_from_right(wide, 0.26f), 0.41f, wide);
        touch_expect(&tc, circle | triangle, 128, 128, "a finger after one lifted");
        nk_touch_controls_init(&tc);
    }
    printf("[INPUT_SETTINGS_TEST] Subtest 14 PASSED!\n");
}

/* One finger put down alone at pixel (px, py) of a ww x wh window whose pad lies in `area`, as
 * the presenter routes it (nk_touch_area_point), and what it gives. */
static void touch_probe(const NkTouchArea *area, float ww, float wh, float px, float py,
                        uint32_t *buttons, uint8_t *lx, uint8_t *ly) {
    NkTouchControls tc;
    float x = 0.0f, y = 0.0f;
    NkTouchShape shape;
    nk_touch_controls_init(&tc);
    nk_touch_area_point(area, ww, wh, px / ww, py / wh, &x, &y, &shape);
    nk_touch_controls_finger_down(&tc, 1, x, y, shape);
    nk_touch_controls_sample(&tc, buttons, lx, ly);
}

/* Whether that finger is the stick; it presses nothing, and the stick is centred under it. */
static bool touch_probe_stick(const NkTouchArea *area, float ww, float wh, float px, float py) {
    NkTouchControls tc;
    float x = 0.0f, y = 0.0f, cx = 0.0f, cy = 0.0f;
    NkTouchShape shape;
    nk_touch_controls_init(&tc);
    nk_touch_area_point(area, ww, wh, px / ww, py / wh, &x, &y, &shape);
    nk_touch_controls_finger_down(&tc, 1, x, y, shape);
    touch_expect(&tc, 0u, 128, 128, "a finger on or beside the stick");
    if (!nk_touch_controls_stick_centre(&tc, &cx, &cy)) return false;
    assert(touch_abs(area->x + cx * area->h - px) < 0.5f && touch_abs(area->y + cy * area->h - py) < 0.5f);
    return true;
}

static void touch_probe_expect(const NkTouchArea *area, float ww, float wh, float px, float py,
                               uint32_t want, uint32_t mask, const char *what, int zone) {
    uint32_t b = 0;
    uint8_t lx = 0, ly = 0;
    if (px < 0.0f || py < 0.0f || px > ww || py > wh) return;   /* off the window: no finger */
    touch_probe(area, ww, wh, px, py, &b, &lx, &ly);
    if ((b & mask) != want) {
        printf("[INPUT_SETTINGS_TEST] touch zones: %.0fx%.0f area %.1f,%.1f %.1fx%.1f zone %d %s "
               "at %.2f,%.2f: got 0x%x, expected 0x%x of 0x%x\n", ww, wh, area->x, area->y,
               area->w, area->h, zone, what, px, py, (unsigned)b, (unsigned)want, (unsigned)mask);
    }
    assert((b & mask) == want);
}

/* Two zone tables field by field (a struct's padding is not compared). */
static bool touch_zones_equal(const NkTouchZone *a, const NkTouchZone *b) {
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
        if (a[i].round != b[i].round || a[i].buttons != b[i].buttons || a[i].x != b[i].x ||
            a[i].y != b[i].y || a[i].w != b[i].w || a[i].h != b[i].h || a[i].cx != b[i].cx ||
            a[i].cy != b[i].cy || a[i].r != b[i].r || a[i].dead_r != b[i].dead_r ||
            a[i].slack != b[i].slack)
            return false;
    }
    return true;
}

/* Whether two zones overlap or come within `margin` of each other. */
static bool touch_zones_meet(const NkTouchZone *a, const NkTouchZone *b, float margin) {
    float dx, dy, reach = margin;
    if (a->round && b->round) {
        dx = a->cx - b->cx;
        dy = a->cy - b->cy;
        reach += a->r + b->r;
    } else if (!a->round && !b->round) {
        return a->x < b->x + b->w + margin && b->x < a->x + a->w + margin &&
               a->y < b->y + b->h + margin && b->y < a->y + a->h + margin;
    } else {
        /* From the disc's middle to the nearest point of the rectangle. */
        const NkTouchZone *disc = a->round ? a : b, *rect = a->round ? b : a;
        dx = disc->cx < rect->x ? rect->x - disc->cx
                                : disc->cx > rect->x + rect->w ? disc->cx - rect->x - rect->w : 0.0f;
        dy = disc->cy < rect->y ? rect->y - disc->cy
                                : disc->cy > rect->y + rect->h ? disc->cy - rect->y - rect->h : 0.0f;
        reach += disc->r;
    }
    return dx * dx + dy * dy <= reach * reach;
}

/* The screen's edge and its shape (#5951). A finger in the last column or row (a coordinate of
 * exactly 0 or 1) presses the zone there, and one that rolls out to the edge keeps it. No two
 * zones overlap in a window of any shape, so Select is Select in each of its corners. */
static void touch_edges_and_shapes(void) {
    static const float sizes[][2] = {
        {1920.0f, 1080.0f}, {2560.0f, 1440.0f}, {1280.0f, 720.0f}, {1280.0f, 800.0f},
        {2560.0f, 1600.0f}, {1920.0f, 1200.0f}, {2400.0f, 1080.0f}, {2340.0f, 1080.0f},
        {2152.0f, 2076.0f}, {2208.0f, 1840.0f}, {2048.0f, 1536.0f}, {480.0f, 272.0f},
        {1080.0f, 1080.0f}, {1080.0f, 2400.0f},
    };
    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const float w = sizes[s][0], h = sizes[s][1];
        const NkTouchShape shape = {w / h, 0.0f};
        const NkTouchArea whole = {0.0f, 0.0f, w, h, 0.0f};
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        nk_touch_zones(&whole, z);
        const float ly = z[NK_TOUCH_ZONE_L].cy / h;
        const float lx = z[NK_TOUCH_ZONE_L].cx / w, rx = z[NK_TOUCH_ZONE_R].cx / w;
        const float sel = z[NK_TOUCH_ZONE_SELECT].cx / w, sta = z[NK_TOUCH_ZONE_START].cx / w;
        const struct { float x, y, from_x, from_y; uint32_t bit; const char *name; } at[] = {
            {1.0f, ly, rx, ly, NK_PSP_BTN_RTRIGGER_BIT, "R at the right edge"},
            {1.0f, 0.0f, rx, ly, NK_PSP_BTN_RTRIGGER_BIT, "R in the corner"},
            {rx, 0.0f, rx, ly, NK_PSP_BTN_RTRIGGER_BIT, "R at the top edge"},
            {0.0f, ly, lx, ly, NK_PSP_BTN_LTRIGGER_BIT, "L at the left edge"},
            {0.0f, 0.0f, lx, ly, NK_PSP_BTN_LTRIGGER_BIT, "L in the corner"},
            {lx, 0.0f, lx, ly, NK_PSP_BTN_LTRIGGER_BIT, "L at the top edge"},
            {sel, 1.0f, sel, z[NK_TOUCH_ZONE_SELECT].cy / h, NK_PSP_BTN_SELECT_BIT, "Select at the bottom edge"},
            {sta, 1.0f, sta, z[NK_TOUCH_ZONE_START].cy / h, NK_PSP_BTN_START_BIT, "Start at the bottom edge"},
        };
        for (size_t i = 0; i < sizeof(at) / sizeof(at[0]); i++) {
            NkTouchControls tc;
            nk_touch_controls_init(&tc);
            nk_touch_controls_finger_down(&tc, 1, at[i].x, at[i].y, shape);
            touch_expect(&tc, at[i].bit, 128, 128, at[i].name);
            nk_touch_controls_finger_down(&tc, 1, at[i].from_x, at[i].from_y, shape);
            touch_expect(&tc, at[i].bit, 128, 128, at[i].name);
            nk_touch_controls_finger_motion(&tc, 1, at[i].x, at[i].y, shape);
            touch_expect(&tc, at[i].bit, 128, 128, at[i].name);
        }
        /* Select, half a pixel inside each of its corners. */
        const NkTouchZone *q = &z[NK_TOUCH_ZONE_SELECT];
        for (int c = 0; c < 4; c++) {
            const float px = (c & 1) ? q->x + q->w - 0.5f : q->x + 0.5f;
            const float py = (c & 2) ? q->y + q->h - 0.5f : q->y + 0.5f;
            touch_probe_expect(&whole, w, h, px, py, NK_PSP_BTN_SELECT_BIT, 0xFFFFFFFFu,
                               "a corner of Select", NK_TOUCH_ZONE_SELECT);
        }
        /* The stick, on a pad of any size: a drag of its radius is full deflection, and it is
         * pressed in the middle of where it is drawn. */
        q = &z[NK_TOUCH_ZONE_STICK];
        NkTouchControls tc;
        nk_touch_controls_init(&tc);
        nk_touch_controls_finger_down(&tc, 1, q->cx / w, q->cy / h, shape);
        touch_expect(&tc, 0u, 128, 128, "the stick's middle");
        nk_touch_controls_finger_motion(&tc, 1, (q->cx + 0.4f * q->r) / w, (q->cy - 0.4f * q->r) / h, shape);
        touch_expect(&tc, 0u, 179, 77, "0.4 of the stick's radius");
        nk_touch_controls_finger_motion(&tc, 1, (q->cx + 1.01f * q->r) / w, q->cy / h, shape);
        touch_expect(&tc, 0u, 255, 128, "the stick's rim");
    }
    /* The right edge of an area that ends there, with a cutout on the left. */
    {
        const NkTouchArea area = {110.0f, 0.0f, 1810.0f, 1080.0f, 0.0f};
        touch_probe_expect(&area, 1920.0f, 1080.0f, 1920.0f, 90.0f, NK_PSP_BTN_RTRIGGER_BIT,
                           0xFFFFFFFFu, "R at the right edge beside a cutout", NK_TOUCH_ZONE_R);
    }
    /* Every shape from a phone held upright to a very wide one, in steps of 0.01. */
    for (int k = 40; k <= 300; k++) {
        const NkTouchArea unit = {0.0f, 0.0f, (float)k / 100.0f, 1.0f, 0.0f};
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        nk_touch_zones(&unit, z);
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
            assert(z[i].x >= -1.0e-5f && z[i].y >= -1.0e-5f && z[i].x + z[i].w <= unit.w + 1.0e-5f &&
                   z[i].y + z[i].h <= 1.0f + 1.0e-5f);
            for (int j = i + 1; j < NK_TOUCH_ZONE_COUNT; j++) {
                const bool meet = touch_zones_meet(&z[i], &z[j], 0.001f);
                if (meet) {
                    printf("[INPUT_SETTINGS_TEST] touch zones %d and %d overlap at aspect %.2f\n",
                           i, j, (double)unit.w);
                }
                assert(!meet);
            }
        }
    }
}

/* Subtest 15 (#4211): every zone nk_touch_zones gives a painter, in a window's pixels, is pressed
 * exactly where it is drawn. For phones, a 16:9 screen, the PSP's shape and a 16:10 one, each
 * with no insets and with a display cutout or the system's gesture strips along its edges, a
 * finger half a pixel inside each edge of a zone presses it and one half a pixel outside does
 * not; the D-pad's sectors and dead middle, the stick and a finger in a strip outside the area
 * are checked the same way. */
static void test_touch_zones(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 15: touch zones are pressed where they are drawn (#4211)\n");
    static const struct {
        float w, h, left, top, right, bottom;
    } screens[] = {
        {2400.0f, 1080.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {2400.0f, 1080.0f, 110.0f, 0.0f, 0.0f, 0.0f},     /* a cutout on the left */
        {2340.0f, 1080.0f, 0.0f, 0.0f, 96.0f, 63.0f},     /* a cutout right, gestures below */
        {1920.0f, 1080.0f, 48.0f, 24.0f, 48.0f, 72.0f},   /* gesture strips on every side */
        {1920.0f, 1080.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {480.0f, 272.0f, 0.0f, 0.0f, 0.0f, 0.0f},
        {1280.0f, 800.0f, 0.0f, 40.0f, 0.0f, 0.0f},
    };
    const uint32_t dpad = NK_PSP_BTN_UP_BIT | NK_PSP_BTN_DOWN_BIT | NK_PSP_BTN_LEFT_BIT |
                          NK_PSP_BTN_RIGHT_BIT;
    for (size_t s = 0; s < sizeof(screens) / sizeof(screens[0]); s++) {
        const float ww = screens[s].w, wh = screens[s].h;
        const NkTouchArea area = {screens[s].left, screens[s].top,
                                  ww - screens[s].left - screens[s].right,
                                  wh - screens[s].top - screens[s].bottom, 0.0f};
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        nk_touch_zones(&area, z);
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
            const NkTouchZone *q = &z[i];
            /* Every zone lies in the area. */
            assert(q->x >= area.x - 0.01f && q->y >= area.y - 0.01f &&
                   q->x + q->w <= area.x + area.w + 0.01f && q->y + q->h <= area.y + area.h + 0.01f);
            if (i == NK_TOUCH_ZONE_STICK || i == NK_TOUCH_ZONE_DPAD) continue;
            const uint32_t m = q->buttons;
            if (q->round) {
                const float in = q->r - 0.5f, out = q->r + 0.5f;
                touch_probe_expect(&area, ww, wh, q->cx, q->cy, m, m, "middle", i);
                touch_probe_expect(&area, ww, wh, q->cx - in, q->cy, m, m, "inside left", i);
                touch_probe_expect(&area, ww, wh, q->cx + in, q->cy, m, m, "inside right", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->cy - in, m, m, "inside top", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->cy + in, m, m, "inside bottom", i);
                touch_probe_expect(&area, ww, wh, q->cx - out, q->cy, 0u, m, "outside left", i);
                touch_probe_expect(&area, ww, wh, q->cx + out, q->cy, 0u, m, "outside right", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->cy - out, 0u, m, "outside top", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->cy + out, 0u, m, "outside bottom", i);
            } else {
                touch_probe_expect(&area, ww, wh, q->cx, q->cy, m, m, "middle", i);
                touch_probe_expect(&area, ww, wh, q->x + 0.5f, q->cy, m, m, "inside left", i);
                touch_probe_expect(&area, ww, wh, q->x + q->w - 0.5f, q->cy, m, m, "inside right", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->y + 0.5f, m, m, "inside top", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->y + q->h - 0.5f, m, m, "inside bottom", i);
                touch_probe_expect(&area, ww, wh, q->x - 0.5f, q->cy, 0u, m, "outside left", i);
                touch_probe_expect(&area, ww, wh, q->x + q->w + 0.5f, q->cy, 0u, m, "outside right", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->y - 0.5f, 0u, m, "outside top", i);
                touch_probe_expect(&area, ww, wh, q->cx, q->y + q->h + 0.5f, 0u, m, "outside bottom", i);
            }
        }
        /* The D-pad: its dead middle, a direction near each edge, a diagonal, and nothing past
         * its rim. */
        {
            const NkTouchZone *q = &z[NK_TOUCH_ZONE_DPAD];
            const float in = q->r - 0.5f, out = q->r + 0.5f;
            assert(q->dead_r > 0.0f && q->dead_r < q->r);
            touch_probe_expect(&area, ww, wh, q->cx, q->cy, 0u, dpad, "dead middle", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx, q->cy - in, NK_PSP_BTN_UP_BIT, dpad, "up", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx, q->cy + in, NK_PSP_BTN_DOWN_BIT, dpad, "down", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx - in, q->cy, NK_PSP_BTN_LEFT_BIT, dpad, "left", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx + in, q->cy, NK_PSP_BTN_RIGHT_BIT, dpad, "right", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx + 0.5f * q->r, q->cy + 0.5f * q->r,
                               NK_PSP_BTN_RIGHT_BIT | NK_PSP_BTN_DOWN_BIT, dpad, "down right", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx, q->cy - out, 0u, dpad, "past the top", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx - out, q->cy, 0u, dpad, "past the left", NK_TOUCH_ZONE_DPAD);
            touch_probe_expect(&area, ww, wh, q->cx + out, q->cy, 0u, dpad, "past the right", NK_TOUCH_ZONE_DPAD);
        }
        /* The stick: a finger inside its rim, or as far outside as its slack, is the stick, centred
         * there (#5858); one half a pixel further out is not. */
        {
            const NkTouchZone *q = &z[NK_TOUCH_ZONE_STICK];
            assert(touch_probe_stick(&area, ww, wh, q->cx + q->r - 0.5f, q->cy));
            assert(touch_probe_stick(&area, ww, wh, q->cx, q->cy - q->r + 0.5f));
            assert(touch_probe_stick(&area, ww, wh, q->cx + q->r + q->slack - 0.5f, q->cy));
            assert(!touch_probe_stick(&area, ww, wh, q->cx + q->r + q->slack + 0.5f, q->cy));
            assert(!touch_probe_stick(&area, ww, wh, z[NK_TOUCH_ZONE_DPAD].cx,
                                      z[NK_TOUCH_ZONE_DPAD].cy + z[NK_TOUCH_ZONE_DPAD].r + 0.5f));
        }
        /* A finger in a strip outside the area, beside a zone at that edge, presses nothing. */
        if (area.x > 1.0f) {
            uint32_t b = 1u;
            uint8_t lx = 0, ly = 0;
            touch_probe(&area, ww, wh, area.x * 0.5f, z[NK_TOUCH_ZONE_L].cy, &b, &lx, &ly);
            assert(b == 0u && lx == 128 && ly == 128);
        }
        if (area.y + area.h < wh - 1.0f) {
            uint32_t b = 1u;
            uint8_t lx = 0, ly = 0;
            touch_probe(&area, ww, wh, z[NK_TOUCH_ZONE_START].cx, (area.y + area.h + wh) * 0.5f,
                        &b, &lx, &ly);
            assert(b == 0u);
        }
    }
    /* With no area, or an empty one, the pad is the whole window: the zones the window-height
     * layout gives, as before areas. */
    {
        NkTouchZone whole[NK_TOUCH_ZONE_COUNT], none[NK_TOUCH_ZONE_COUNT];
        const NkTouchArea psp = {0.0f, 0.0f, NK_TOUCH_DEFAULT_ASPECT, 1.0f, 0.0f};
        const NkTouchArea empty = {5.0f, 5.0f, 0.0f, 10.0f, 0.0f};
        float x = 0.0f, y = 0.0f;
        NkTouchShape shape;
        nk_touch_zones(&psp, whole);
        nk_touch_zones(NULL, none);
        assert(touch_zones_equal(whole, none));
        nk_touch_zones(&empty, none);
        assert(touch_zones_equal(whole, none));
        nk_touch_area_point(NULL, 1920.0f, 1080.0f, 0.25f, 0.75f, &x, &y, &shape);
        assert(x == 0.25f && y == 0.75f && shape.aspect == 1920.0f / 1080.0f && shape.height_mm == 0.0f);
    }
    touch_edges_and_shapes();
    printf("[INPUT_SETTINGS_TEST] Subtest 15 PASSED!\n");
}

/* The gap between two zones on the glass's plane, below 0 where they overlap. */
static float touch_zone_gap(const NkTouchZone *a, const NkTouchZone *b) {
    const float ax = a->round ? 0.0f : 0.5f * a->w, ay = a->round ? 0.0f : 0.5f * a->h;
    const float bx = b->round ? 0.0f : 0.5f * b->w, by = b->round ? 0.0f : 0.5f * b->h;
    const float dx = touch_abs(a->cx - b->cx) - ax - bx, dy = touch_abs(a->cy - b->cy) - ay - by;
    const float ox = dx > 0.0f ? dx : 0.0f, oy = dy > 0.0f ? dy : 0.0f;
    const float apart = dx < 0.0f && dy < 0.0f ? (dx > dy ? dx : dy) : touch_length(ox, oy);
    return apart - (a->round ? a->r : 0.0f) - (b->round ? b->r : 0.0f);
}

/* Subtest 16 (#5859): the pad fits the thumbs on screens of every size. The thumb of a hand that
 * holds the device lies at the side edge, 45 mm above the bottom one or half way up a lower
 * screen. From there the furthest point of the stick, the D-pad, the face buttons, L and R is at
 * most 55 mm away, and the middle of Select and Start at most 70 mm; Pause is there too on a
 * tablet. Every zone lies in the area, so none under a cutout, and any two are 1.5 mm apart. */
static void test_touch_sizes(void) {
    printf("[INPUT_SETTINGS_TEST] Subtest 16: touch controls fit the thumbs on every screen (#5859)\n");
    static const struct {
        const char *name;
        float w, h, left, top, right, bottom, scale;
        float unit_mm;   /* the pad's height the screen gives, in millimetres */
    } screens[] = {
        {"a very small phone, 45 mm high", 1136.0f, 640.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2.2578f, 50.0f},
        {"a small phone", 1136.0f, 640.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2.0f, 56.0f},
        {"a small phone, cutout", 1280.0f, 720.0f, 60.0f, 0.0f, 0.0f, 0.0f, 2.2f, 56.0f},
        {"a phone", 2400.0f, 1080.0f, 110.0f, 0.0f, 0.0f, 0.0f, 2.75f, 62.35f},
        {"a large phone", 3120.0f, 1440.0f, 120.0f, 0.0f, 0.0f, 0.0f, 3.5f, 65.31f},
        {"a foldable, closed", 2364.0f, 1080.0f, 100.0f, 0.0f, 0.0f, 0.0f, 2.4375f, 70.34f},
        {"a foldable, open", 2152.0f, 2076.0f, 0.0f, 130.0f, 0.0f, 0.0f, 2.4375f, 72.0f},
        {"a 13-inch tablet", 2880.0f, 1920.0f, 0.0f, 48.0f, 0.0f, 48.0f, 2.0f, 72.0f},
        {"a handheld, nearly square", 1240.0f, 1080.0f, 0.0f, 0.0f, 0.0f, 0.0f, 2.5f, 59.65f},
        {"a handheld, square", 720.0f, 720.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.625f, 53.29f},
    };
    for (size_t s = 0; s < sizeof(screens) / sizeof(screens[0]); s++) {
        const float mm = nk_touch_per_mm(screens[s].scale);
        const NkTouchArea area = {screens[s].left, screens[s].top,
                                  screens[s].w - screens[s].left - screens[s].right,
                                  screens[s].h - screens[s].top - screens[s].bottom, mm};
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        nk_touch_zones(&area, z);
        /* Host controls only (#6169), using the same safe areas as #5859. */
        NkTouchLayout layout = {0};
        NkTouchZone edited[NK_TOUCH_ZONE_COUNT];
        nk_touch_layout_zones(&area, &layout, edited);
        assert(touch_zones_equal(z, edited));
        const NkTouchZone *pause = &z[NK_TOUCH_ZONE_PAUSE];
        const NkTouchButton places[] = {
            {0, 0, 150}, {1000, 1000, 150},
            {(int)(1000 * (pause->cx - area.x) / area.w),
             (int)(1000 * (pause->cy - area.y) / area.h), 150}
        };
        for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i) {
            for (size_t p = 0; p < sizeof(places) / sizeof(places[0]); ++p) {
                layout.button[i] = places[p];
                nk_touch_layout_zones(&area, &layout, edited);
                const NkTouchZone q = edited[i];
                assert(q.x >= area.x - 0.01f && q.y >= area.y - 0.01f &&
                       q.x + q.w <= area.x + area.w + 0.01f && q.y + q.h <= area.y + area.h + 0.01f);
                assert(!touch_zones_meet(&q, pause, 0.0f));
                assert(touch_abs(q.w - 1.5f * z[i].w) < 0.01f);
            }
            layout.button[i] = (NkTouchButton){0};
        }
        layout.button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){500, 500, 150};
        nk_touch_layout_zones(&area, &layout, edited);
        const NkTouchZone cross = edited[NK_TOUCH_ZONE_CROSS];
        NkTouchShape shape = {area.w / area.h, area.h / mm};
        NkTouchControls tc = {0};
        tc.layout = &layout;
        nk_touch_controls_finger_down(&tc, 1, 0.5f + 0.9f * cross.r / area.w, 0.5f, shape);
        touch_expect(&tc, NK_PSP_BTN_CROSS_BIT, 128, 128, "enlarged Cross");
        nk_touch_controls_finger_motion(&tc, 1, (z[NK_TOUCH_ZONE_CROSS].cx - area.x) / area.w,
                                        (z[NK_TOUCH_ZONE_CROSS].cy - area.y) / area.h, shape);
        touch_expect(&tc, 0, 128, 128, "old place of Cross");
        const float unit = z[NK_TOUCH_ZONE_CROSS].r / 0.075f / mm;
        const float up = 45.0f * mm < 0.5f * area.h ? 45.0f * mm : 0.5f * area.h;
        const float thumb_y = area.y + area.h - up;
        float furthest = 0.0f, menu = 0.0f, gap = 1e9f;
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
            const NkTouchZone *q = &z[i];
            assert(q->x >= area.x - 0.01f && q->y >= area.y - 0.01f &&
                   q->x + q->w <= area.x + area.w + 0.01f && q->y + q->h <= area.y + area.h + 0.01f);
            for (int k = i + 1; k < NK_TOUCH_ZONE_COUNT; k++)
                gap = touch_min(gap, touch_zone_gap(q, &z[k]) / mm);
            /* The hand on the zone's side; how far in the zone's middle lies from its edge. */
            const float in = touch_min(q->cx - area.x, area.x + area.w - q->cx);
            const float away = touch_length(in, q->cy - thumb_y);
            const bool is_menu = i == NK_TOUCH_ZONE_SELECT || i == NK_TOUCH_ZONE_START;
            if (is_menu) menu = touch_max(menu, away / mm);
            else if (i != NK_TOUCH_ZONE_PAUSE || area.h >= NK_TOUCH_TABLET_MM * mm)
                furthest = touch_max(furthest, (q->round ? away + q->r
                                                     : touch_length(in + 0.5f * q->w,
                                                              touch_abs(q->cy - thumb_y) + 0.5f * q->h)) / mm);
        }
        printf("[INPUT_SETTINGS_TEST] %s: pad %.1f mm high, thumbs reach %.1f mm (Select and Start "
               "%.1f), smallest gap %.1f mm\n", screens[s].name, unit, furthest, menu, gap);
        assert(touch_abs(unit - screens[s].unit_mm) < 0.1f);
        assert(furthest <= 55.0f && menu <= 70.0f && gap >= 1.5f);
        /* A finger that holds a zone lets go before it is on another. */
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
            for (int k = 0; i != NK_TOUCH_ZONE_STICK && k < NK_TOUCH_ZONE_COUNT; k++)
                assert(i == k || touch_zone_gap(&z[i], &z[k]) > z[i].slack);
        }
        /* Pressed where drawn at every size: a finger on each zone's middle, the pad's own shape. */
        for (int i = NK_TOUCH_ZONE_L; i <= NK_TOUCH_ZONE_CIRCLE; i++) {
            if (i == NK_TOUCH_ZONE_DPAD) continue;
            touch_probe_expect(&area, screens[s].w, screens[s].h, z[i].cx, z[i].cy, z[i].buttons,
                               0xFFFFFFFFu, "middle", i);
        }
    }

    /* A phone's pad is as high as its screen, so knowing the size changes nothing: every zone stays
     * within a pixel. Without a density, or with one no screen has, it is the screen's share too. */
    {
        const NkTouchArea shares = {110.0f, 0.0f, 2290.0f, 1080.0f, 0.0f};
        NkTouchArea known = shares;
        NkTouchZone was[NK_TOUCH_ZONE_COUNT], now[NK_TOUCH_ZONE_COUNT];
        known.per_mm = nk_touch_per_mm(2.75f);
        nk_touch_zones(&shares, was);
        nk_touch_zones(&known, now);
        for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++)
            assert(touch_abs(was[i].x - now[i].x) < 1.0f && touch_abs(was[i].y - now[i].y) < 1.0f &&
                   touch_abs(was[i].w - now[i].w) < 1.0f && touch_abs(was[i].h - now[i].h) < 1.0f);
        /* The shares themselves: Cross on that phone, as it was before sizes. */
        assert(touch_abs(was[NK_TOUCH_ZONE_CROSS].cx - (2400.0f - 0.26f * 1080.0f)) < 0.5f &&
               touch_abs(was[NK_TOUCH_ZONE_CROSS].cy - 0.71f * 1080.0f) < 0.5f &&
               touch_abs(was[NK_TOUCH_ZONE_CROSS].r - 81.0f) < 0.5f);
        assert(nk_touch_per_mm(0.0f) == 0.0f && nk_touch_per_mm(-1.0f) == 0.0f &&
               nk_touch_per_mm(100.0f) == 0.0f && nk_touch_per_mm(0.1f) == 0.0f);
        /* 1080 pixels at scale 8 would be 21 mm high: not believed. */
        known.per_mm = nk_touch_per_mm(8.0f);
        nk_touch_zones(&known, now);
        assert(touch_zones_equal(was, now));
    }
    printf("[INPUT_SETTINGS_TEST] Subtest 16 PASSED!\n");
}

/* Host input only (#6169). Android View.setSystemGestureExclusionRects takes
 * window rectangles here, including the gesture strip outside the safe area. */
static void test_touch_edges(void) {
    const NkTouchArea wide = {30, 20, 1000, 500, 0}, tall = {30, 900, 680, 500, 0};
    NkTouchLayout layout[2] = {0};
    int edges[NK_TOUCH_EDGE_INTS];
    /* The five original spans, in order, rounded out to whole pixels. */
    const int original[] = {
        0, 20, 180, 110,  880, 20, 1080, 110,  937, 262, 1080, 338,
        0, 185, 220, 305,  0, 340, 230, 480
    };
    assert(nk_touch_edges(&wide, 1080, 600, layout, edges) == 20);
    assert(!memcmp(edges, original, sizeof original));
    layout[0].button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){100, 500, 100};
    assert(nk_touch_edges(&wide, 1080, 600, layout, edges) == 24);
    assert(edges[8] == 0 && edges[9] == 232 && edges[10] == 168 && edges[11] == 308);
    layout[0].button[NK_TOUCH_ZONE_CIRCLE] = (NkTouchButton){500, 500, 150};
    assert(nk_touch_edges(&wide, 1080, 600, layout, edges) == 20);
    assert(edges[8] == 0 && edges[9] == 232);

    /* Only the larger Square reaches the right margin. Its centre does not move. */
    layout[1].button[NK_TOUCH_ZONE_SQUARE] = (NkTouchButton){830, 500, 100};
    assert(nk_touch_edges(&tall, 740, 1500, layout, edges) == 20);
    layout[1].button[NK_TOUCH_ZONE_SQUARE].size = 150;
    assert(nk_touch_edges(&tall, 740, 1500, layout, edges) == 24);
    assert(edges[8] == 538 && edges[9] == 1093 && edges[10] == 740 && edges[11] == 1207);
    layout[1].button[NK_TOUCH_ZONE_L] = (NkTouchButton){500, 500, 150};
    assert(nk_touch_edges(&tall, 740, 1500, layout, edges) == 20);
    for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i)
        layout[1].button[i] = (NkTouchButton){0, 500, 150};
    assert(nk_touch_edges(&tall, 740, 1500, layout, edges) == 4 * NK_TOUCH_ZONE_PAUSE);
    const NkTouchArea hidden = {0};
    assert(!nk_touch_edges(&hidden, 740, 1500, layout, edges));
}

int main(void) {
    /* Unbuffered: a failing case names itself on stdout, and the harness reads
     * that line even when the run aborts on the assert that follows. */
    setbuf(stdout, NULL);

    native_test_capture_real_config_probe();
    native_test_create_root("input-settings");
    native_test_isolate_user_data_roots();
    native_test_assert_config_root_isolated();
    native_test_assert_real_config_untouched();

    printf("=================================================================\n");
    printf("Starting Nakagawa Native Player Input Settings Test Suite\n");
    printf("=================================================================\n");

    test_controller_name();
    test_controller_name_from_listed_ids();
    test_controller_display_name();
    test_controller_display_name_of_odd_names();
    test_default_load();
    test_binding_words_fit();
    test_binding_words_follow_the_pad();
    test_pad_button_names_are_plain();
    test_corrupt_file_load_diagnostic();
    test_bind_rebind_and_capture();
    test_capture_refuses_a_button_outside_the_profile();
    test_capture_refuses_guide();
    test_swap_never_hands_over_guide();
    test_conflict_detection();
    test_deadzone_and_trigger_bounds();
    test_reset_to_defaults();
    test_mouse_aim_settings();
    test_mouse_aim_page();
    test_second_stick_page();
    test_save_load_roundtrip();
    test_sr_padscript_semantics_untouched();
    test_env_clearing_consistency();
    test_guided_calibration_and_resting_extremes();
    test_pad_setup_whole_controller();
    test_pad_setup_axes();
    test_pad_setup_held_and_idle();
    test_pad_setup_hold_skips_and_cancels();
    test_per_title_scope_and_atomic_save();
    test_hostile_profile_files();
    test_unreadable_profile_is_kept();
    test_keyboard_keys();
    test_stick_keys_and_saving();
    test_per_title_rebind_persists();
    test_binding_glyphs();
    test_touch_controls();
    test_touch_zones();
    test_touch_sizes();
    test_touch_edges();

    native_test_assert_real_config_untouched();

    printf("=================================================================\n");
    printf("ALL INPUT SETTINGS TESTS PASSED SUCCESSFULLY!\n");
    printf("=================================================================\n");
    return 0;
}
