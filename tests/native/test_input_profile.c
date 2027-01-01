/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L   /* symlink with -std=c99 */
#endif

#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* This profile-only native test links the PGF core object without the GE runtime. */
volatile int g_sr_vram_read_pending;
void sr_ge_vram_read_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_prepare(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_ge_vram_write_commit(uint32_t address, uint32_t bytes) {
    (void)address; (void)bytes;
}
void sr_oor(uint32_t address, uint32_t value, int store) {
    (void)address; (void)value; (void)store;
    abort();
}

#include "nk_input_profile.h"
#include "nk_platform.h"
#include "nk_user_data_schema.h"

/* Scratch root for the files this test writes: the checkout's build/ by default, or
 * the BUILD_ROOT the Makefile passes as -DSR_SELFTEST_BUILD_ROOT, so a scratch run never
 * touches the checkout. */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif

#if defined(_WIN32) || defined(_WIN64)
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

/* The stick byte for a host axis value outside every dead zone, computed independently of
 * nk_input_profile_axis_byte, in floating point: 128 + round(x * 127 / 32767) for x >= 0,
 * 256 minus the byte of -x for x in -32767..-1, and 0 for -32768. */
static uint8_t stick_reference_byte(int x) {
    if (x == -32768) return 0;
    const int k = (int)((x < 0 ? -x : x) * 127.0 / 32767.0 + 0.5);
    return (uint8_t)(x < 0 ? 128 - k : 128 + k);
}

/* -----------------------------------------------------------------------------
 * Subtest 1: Default Profile Equals Current Runtime Mapping
 * -------------------------------------------------------------------------- */

static void test_default_equals_current_mapping(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 1: Default equals current runtime mapping...\n");

    NkInputProfile profile;
    nk_input_profile_init_default(&profile);

    assert(profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(profile.trigger_threshold == 8192);
    assert(profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 7849);
    assert(profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_outer == 0);
    assert(!profile.axes[NK_PSP_AXIS_ANALOG_X].inverted);
    assert(profile.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner == 7849);
    assert(profile.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_outer == 0);
    assert(!profile.axes[NK_PSP_AXIS_ANALOG_Y].inverted);

    /* Test all 12 digital buttons from sdl3vk.c lines 503-514 */
    static const struct {
        NkHostGamepadButton host_btn;
        uint32_t expected_psp_bit;
        const char *name;
    } kButtons[] = {
        { NK_HOST_BUTTON_SOUTH,          0x4000, "CROSS" },
        { NK_HOST_BUTTON_EAST,           0x2000, "CIRCLE" },
        { NK_HOST_BUTTON_WEST,           0x8000, "SQUARE" },
        { NK_HOST_BUTTON_NORTH,          0x1000, "TRIANGLE" },
        { NK_HOST_BUTTON_START,          0x0008, "START" },
        { NK_HOST_BUTTON_BACK,           0x0001, "SELECT" },
        { NK_HOST_BUTTON_LEFT_SHOULDER,  0x0100, "LTRIGGER (button)" },
        { NK_HOST_BUTTON_RIGHT_SHOULDER, 0x0200, "RTRIGGER (button)" },
        { NK_HOST_BUTTON_DPAD_UP,        0x0010, "UP" },
        { NK_HOST_BUTTON_DPAD_DOWN,      0x0040, "DOWN" },
        { NK_HOST_BUTTON_DPAD_LEFT,      0x0080, "LEFT" },
        { NK_HOST_BUTTON_DPAD_RIGHT,     0x0020, "RIGHT" }
    };

    for (size_t i = 0; i < sizeof(kButtons) / sizeof(kButtons[0]); i++) {
        bool host_buttons[NK_HOST_BUTTON_COUNT];
        int16_t host_axes[NK_HOST_AXIS_COUNT];
        memset(host_buttons, 0, sizeof(host_buttons));
        memset(host_axes, 0, sizeof(host_axes));

        host_buttons[kButtons[i].host_btn] = true;
        uint32_t psp_mask = nk_input_profile_eval_buttons(&profile, host_buttons, host_axes);
        assert(psp_mask == kButtons[i].expected_psp_bit);
    }

    /* Test trigger axes as L/R buttons (sdl3vk.c lines 516-517) */
    {
        bool host_buttons[NK_HOST_BUTTON_COUNT];
        int16_t host_axes[NK_HOST_AXIS_COUNT];
        memset(host_buttons, 0, sizeof(host_buttons));
        memset(host_axes, 0, sizeof(host_axes));

        /* Left trigger below threshold */
        host_axes[NK_HOST_AXIS_LEFT_TRIGGER] = 8192;
        assert((nk_input_profile_eval_buttons(&profile, host_buttons, host_axes) & 0x0100) == 0);

        /* Left trigger above threshold */
        host_axes[NK_HOST_AXIS_LEFT_TRIGGER] = 8193;
        assert((nk_input_profile_eval_buttons(&profile, host_buttons, host_axes) & 0x0100) == 0x0100);

        /* Right trigger below threshold */
        host_axes[NK_HOST_AXIS_LEFT_TRIGGER] = 0;
        host_axes[NK_HOST_AXIS_RIGHT_TRIGGER] = 8192;
        assert((nk_input_profile_eval_buttons(&profile, host_buttons, host_axes) & 0x0200) == 0);

        /* Right trigger above threshold */
        host_axes[NK_HOST_AXIS_RIGHT_TRIGGER] = 8193;
        assert((nk_input_profile_eval_buttons(&profile, host_buttons, host_axes) & 0x0200) == 0x0200);
    }

    /* Test analog axes transform across the full 16-bit domain: 128 inside the dead zone,
       symmetric rounding around 128 outside it (stick_reference_byte). */
    for (int ax = -32768; ax <= 32767; ax++) {
        uint8_t expected = 128;
        if (ax < -7849 || ax > 7849) {
            expected = stick_reference_byte(ax);
        }
        uint8_t actual = nk_input_profile_transform_axis((int16_t)ax, 7849, 0, false);
        assert(actual == expected);
    }

    /* Test eval_analog helper */
    {
        int16_t host_axes[NK_HOST_AXIS_COUNT];
        memset(host_axes, 0, sizeof(host_axes));
        host_axes[NK_HOST_AXIS_LEFTX] = 16000;
        host_axes[NK_HOST_AXIS_LEFTY] = -16000;

        uint8_t lx = 0, ly = 0;
        nk_input_profile_eval_analog(&profile, host_axes, &lx, &ly);

        uint8_t exp_lx = stick_reference_byte(16000);
        uint8_t exp_ly = stick_reference_byte(-16000);
        assert(exp_lx == 190 && exp_ly == 66);
        assert(lx == exp_lx);
        assert(ly == exp_ly);
    }

    /* Test player navigation bindings matching player/main.c */
    {
        bool host_buttons[NK_HOST_BUTTON_COUNT];
        int16_t host_axes[NK_HOST_AXIS_COUNT];
        memset(host_buttons, 0, sizeof(host_buttons));
        memset(host_axes, 0, sizeof(host_axes));

        host_buttons[NK_HOST_BUTTON_SOUTH] = true;
        uint32_t nav = nk_input_profile_eval_navigation(&profile, host_buttons, host_axes);
        assert(nav & (1u << NK_NAV_ACTION_CONFIRM));

        host_buttons[NK_HOST_BUTTON_SOUTH] = false;
        host_buttons[NK_HOST_BUTTON_EAST] = true;
        nav = nk_input_profile_eval_navigation(&profile, host_buttons, host_axes);
        assert(nav & (1u << NK_NAV_ACTION_CANCEL));

        host_buttons[NK_HOST_BUTTON_EAST] = false;
        host_buttons[NK_HOST_BUTTON_START] = true;
        nav = nk_input_profile_eval_navigation(&profile, host_buttons, host_axes);
        assert(nav & (1u << NK_NAV_ACTION_MENU));
    }

    printf("[INPUT_PROFILE_TEST] Subtest 1 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 2: Deadzone and Inversion Transform Vectors
 * -------------------------------------------------------------------------- */

static void test_deadzone_and_inversion_vectors(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 2: Deadzone and inversion transform vectors...\n");

    /* Centre vectors */
    assert(nk_input_profile_transform_axis(0, 5000, 0, false) == 128);
    assert(nk_input_profile_transform_axis(0, 5000, 0, true) == 128);

    /* Deadzone edge vectors */
    assert(nk_input_profile_transform_axis(5000, 5000, 0, false) == 128);
    assert(nk_input_profile_transform_axis(-5000, 5000, 0, false) == 128);
    assert(nk_input_profile_transform_axis(5001, 5000, 0, false) > 128);
    assert(nk_input_profile_transform_axis(-5001, 5000, 0, false) < 128);

    /* Extreme limits */
    assert(nk_input_profile_transform_axis(32767, 5000, 0, false) == 255);
    assert(nk_input_profile_transform_axis(-32768, 5000, 0, false) == 0);

    /* Inversion vectors. An inverted full push is -32767, which gives 1: only -32768 gives 0. */
    assert(nk_input_profile_transform_axis(32767, 5000, 0, true) == 1);
    assert(nk_input_profile_transform_axis(-32768, 5000, 0, true) == 255);
    assert(nk_input_profile_transform_axis(5001, 5000, 0, true) < 128);
    assert(nk_input_profile_transform_axis(-5001, 5000, 0, true) > 128);
    assert(nk_input_profile_transform_axis(3000, 5000, 0, true) == 128);

    /* Outer deadzone saturation vectors */
    int16_t inner = 2000;
    int16_t outer = 4000;
    /* Beyond 32767 - 4000 = 28767, value saturates to 255 */
    assert(nk_input_profile_transform_axis(28767, inner, outer, false) == 255);
    assert(nk_input_profile_transform_axis(30000, inner, outer, false) == 255);
    assert(nk_input_profile_transform_axis(28766, inner, outer, false) < 255);

    /* Negative outer deadzone saturation: below -28767 */
    assert(nk_input_profile_transform_axis(-28767, inner, outer, false) == 0);
    assert(nk_input_profile_transform_axis(-30000, inner, outer, false) == 0);
    assert(nk_input_profile_transform_axis(-28766, inner, outer, false) > 0);

    /* Outer deadzone with inversion */
    assert(nk_input_profile_transform_axis(28767, inner, outer, true) == 0);
    assert(nk_input_profile_transform_axis(-28767, inner, outer, true) == 255);

    /* Trigger threshold vectors */
    assert(!nk_input_profile_eval_trigger(8192, 8192));
    assert(nk_input_profile_eval_trigger(8193, 8192));
    assert(!nk_input_profile_eval_trigger(0, 8192));
    assert(nk_input_profile_eval_trigger(32767, 8192));
    assert(!nk_input_profile_eval_trigger(-1000, 8192));

    printf("[INPUT_PROFILE_TEST] Subtest 2 PASSED!\n");
}

/* The stick byte map is symmetric around 128 (audit F-4b9e3c3e): with no dead zone, every
 * value from -129 to 129 gives 128, +32767 gives 255, -32768 gives 0, and f(-x) = 256 - f(x)
 * for x in 1..32767,
 * through the profile's transform and through the shared map alike. Against the truncating map
 * it replaced, ((x + 32768) * 255 / 65535), no byte is lower, a positive value's byte is at most
 * one unit higher and a negative value's at most two. */
static void test_stick_byte_rounding_is_symmetric(void) {
    printf("[INPUT_PROFILE_TEST] Stick byte map: symmetric rounding around 128...\n");
    static const struct { int raw; uint8_t byte; } pinned[] = {
        {0, 128}, {1, 128}, {-1, 128}, {129, 128}, {-129, 128}, {130, 129}, {-130, 127},
        {16000, 190}, {-16000, 66}, {32767, 255}, {-32767, 1}, {-32768, 0},
    };
    for (size_t i = 0; i < sizeof(pinned) / sizeof(pinned[0]); i++) {
        const uint8_t got = nk_input_profile_transform_axis((int16_t)pinned[i].raw, 0, 0, false);
        if (got != pinned[i].byte) {
            printf("FAIL stick byte raw=%d got=%u want=%u\n", pinned[i].raw, got, pinned[i].byte);
        }
        assert(got == pinned[i].byte);
    }
    for (int x = -32768; x <= 32767; x++) {
        const uint8_t got = nk_input_profile_transform_axis((int16_t)x, 0, 0, false);
        const uint8_t want = stick_reference_byte(x);
        if (got != want || nk_input_profile_axis_byte(x) != want) {
            printf("FAIL stick byte raw=%d got=%u shared=%u want=%u\n", x, got,
                   nk_input_profile_axis_byte(x), want);
        }
        assert(got == want && nk_input_profile_axis_byte(x) == want);
        if (x >= 1) {
            const uint8_t mirror = nk_input_profile_transform_axis((int16_t)-x, 0, 0, false);
            if (mirror != 256 - got) {
                printf("FAIL stick byte symmetry x=%d f(x)=%u f(-x)=%u\n", x, got, mirror);
            }
            assert(mirror == 256 - got);
        }
        /* The truncating map sat about half a step low, so no byte is lower than it was, and
           none is more than two units higher (two only on the negative side). */
        const int truncated = (x + 32768) * 255 / 65535;
        const int moved = (int)got - truncated;
        assert(moved >= 0 && moved <= (x < 0 ? 2 : 1));
    }
    /* Inversion mirrors the raw value first: an inverted +1 is still at rest, and an inverted
       -32768 (32767 after the clamp) is 255. */
    assert(nk_input_profile_transform_axis(1, 0, 0, true) == 128);
    assert(nk_input_profile_transform_axis(-1, 0, 0, true) == 128);
    assert(nk_input_profile_transform_axis(-32768, 0, 0, true) == 255);
    /* Out-of-range values read as the nearest end. */
    assert(nk_input_profile_axis_byte(40000) == 255 && nk_input_profile_axis_byte(-40000) == 0);
    printf("[INPUT_PROFILE_TEST] Stick byte map PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 3: Strict-Load Failures Reset to Defaults With Actionable Diagnostic
 * -------------------------------------------------------------------------- */

static void test_strict_load_failures(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 3: Strict-load failures reset to defaults with diagnostic...\n");

    char diag[256];
    NkInputProfile profile;

    /* 1. Malformed JSON */
    const char *bad_json = "{ \"schema_version\": 1, \"device\": { bad_syntax ";
    NkResult res = nk_input_profile_parse_json(&profile, bad_json, strlen(bad_json), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(diag[0] != '\0');
    assert(strstr(diag, "malformed JSON") != NULL || strstr(diag, "offset") != NULL);
    assert(profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(profile.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);

    /* 2. Out of range trigger threshold */
    const char *bad_threshold =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 40000,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, bad_threshold, strlen(bad_threshold), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "trigger_threshold") != NULL && strstr(diag, "out of range") != NULL);
    assert(profile.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);

    /* 3. Out of range deadzone */
    const char *bad_deadzone =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 50000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, bad_deadzone, strlen(bad_deadzone), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "deadzone_inner") != NULL && strstr(diag, "out of range") != NULL);
    assert(profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);

    /* 4. Combined deadzone sum out of range */
    const char *bad_deadzone_sum =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 20000, \"deadzone_outer\": 20000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, bad_deadzone_sum, strlen(bad_deadzone_sum), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "combined deadzones") != NULL);

    /* 5. Unknown PSP control */
    const char *bad_control =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [ { \"control\": \"hyper_turbo_button\", \"primary\": \"south\" } ],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, bad_control, strlen(bad_control), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "unknown PSP control") != NULL);

    /* 6. Unknown navigation action */
    const char *bad_nav =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [ { \"action\": \"somersault\", \"primary\": \"south\" } ]\n"
        "}";
    res = nk_input_profile_parse_json(&profile, bad_nav, strlen(bad_nav), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "unknown navigation action") != NULL);

    /* 7. Duplicate binding for same control */
    const char *dup_control =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [\n"
        "    { \"control\": \"cross\", \"primary\": \"south\" },\n"
        "    { \"control\": \"cross\", \"primary\": \"east\" }\n"
        "  ],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, dup_control, strlen(dup_control), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "duplicate binding") != NULL && strstr(diag, "cross") != NULL);

    /* 8. Duplicate binding for same navigation action */
    const char *dup_nav =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [\n"
        "    { \"action\": \"confirm\", \"primary\": \"south\" },\n"
        "    { \"action\": \"confirm\", \"primary\": \"east\" }\n"
        "  ]\n"
        "}";
    res = nk_input_profile_parse_json(&profile, dup_nav, strlen(dup_nav), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "duplicate binding") != NULL && strstr(diag, "confirm") != NULL);

    /* 9. Hostile input: duplicate JSON object key rejected by shared parser */
    const char *dup_json_key =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    res = nk_input_profile_parse_json(&profile, dup_json_key, strlen(dup_json_key), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "duplicate JSON object key") != NULL);

    /* 10. Hostile input: JSON nesting exceeds maximum depth */
    const char *deep_nest =
        "[[[[[[[[[[[[[[[[[[[[{\"schema_version\":1}]]]]]]]]]]]]]]]]]]]]";
    res = nk_input_profile_parse_json(&profile, deep_nest, strlen(deep_nest), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "nesting exceeds maximum depth") != NULL);

    /* 11. Hostile input: invalid UTF-8 sequence */
    const char invalid_utf8[] = "{\"schema_version\": 1, \"device\": { \"guid\": \"\xFF\xFE\", \"name_hint\": \"bad\" }}";
    res = nk_input_profile_parse_json(&profile, invalid_utf8, sizeof(invalid_utf8) - 1, diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "UTF-8") != NULL);

    printf("[INPUT_PROFILE_TEST] Subtest 3 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 4: Future Version Refused Without Downgrade
 * -------------------------------------------------------------------------- */

static void test_future_version_refused(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 4: Future version refused without downgrade...\n");

    char diag[256];
    NkInputProfile profile;

    /* One past the current version: the next schema this build cannot know. */
    const int future_version = NK_INPUT_PROFILE_SCHEMA_VERSION + 1;
    char future_json[512];
    snprintf(future_json, sizeof(future_json),
        "{\n"
        "  \"schema_version\": %d,\n"
        "  \"device\": { \"guid\": \"guid_future\", \"name_hint\": \"Future Controller\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": []\n"
        "}", future_version);
    char future_diag[64], future_field[64];
    snprintf(future_diag, sizeof(future_diag), "unsupported future schema_version %d", future_version);
    snprintf(future_field, sizeof(future_field), "\"schema_version\": %d", future_version);

    NkResult res = nk_input_profile_parse_json(&profile, future_json, strlen(future_json), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, future_diag) != NULL);
    /* Safe defaults fallback */
    assert(profile.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(profile.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);

    /* Write future file to disk and verify loading from disk does not downgrade or overwrite it */
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/test_future_profile.json";
    FILE *f = fopen(file_path, "wb");
    assert(f != NULL);
    fputs(future_json, f);
    fclose(f);

    res = nk_input_profile_load(&profile, file_path, diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, future_diag) != NULL);

    /* Verify the file on disk is still the future version and has not been overwritten */
    f = fopen(file_path, "rb");
    assert(f != NULL);
    char readback[512];
    size_t rb_bytes = fread(readback, 1, sizeof(readback) - 1, f);
    fclose(f);
    readback[rb_bytes] = '\0';
    assert(strstr(readback, future_field) != NULL);

    remove(file_path);

    /* schema_version is a whole number compared before any int conversion:
     * 6.9 is refused rather than read as 6, and 1e12 (past the int range) is a
     * newer schema rather than an undefined cast to a negative version. */
    {
        const char *fraction_json = "{ \"schema_version\": 6.9 }";
        res = nk_input_profile_parse_json(&profile, fraction_json, strlen(fraction_json),
                                          diag, sizeof(diag));
        assert(res == NK_ERROR_GENERIC);
        assert(strstr(diag, "schema_version must be a whole number") != NULL);

        const char *huge_json = "{ \"schema_version\": 1e12 }";
        res = nk_input_profile_parse_json(&profile, huge_json, strlen(huge_json),
                                          diag, sizeof(diag));
        assert(res == NK_ERROR_NEWER_SCHEMA);
        assert(strstr(diag, "unsupported future schema_version 1000000000000") != NULL);

        const char *negative_json = "{ \"schema_version\": -1e12 }";
        res = nk_input_profile_parse_json(&profile, negative_json, strlen(negative_json),
                                          diag, sizeof(diag));
        assert(res == NK_ERROR_GENERIC);
        assert(strstr(diag, "unsupported schema_version -1000000000000") != NULL);
    }
    printf("[INPUT_PROFILE_TEST] Subtest 4 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 5: Conflict Detection
 * -------------------------------------------------------------------------- */

static void test_conflict_detection(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 5: Conflict detection...\n");

    char diag[256];
    NkInputProfile profile;

    /* 1. Conflicting PSP button binding (both CROSS and CIRCLE bound to SOUTH) */
    const char *conflict_psp =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [\n"
        "    { \"control\": \"cross\", \"primary\": \"south\" },\n"
        "    { \"control\": \"circle\", \"primary\": \"south\" }\n"
        "  ],\n"
        "  \"navigation_bindings\": []\n"
        "}";
    NkResult res = nk_input_profile_parse_json(&profile, conflict_psp, strlen(conflict_psp), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "conflicting binding") != NULL);
    assert(strstr(diag, "south") != NULL);

    /* 2. Conflicting navigation binding (both CONFIRM and CANCEL bound to SOUTH) */
    const char *conflict_nav =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"guid1\", \"name_hint\": \"name1\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [\n"
        "    { \"action\": \"confirm\", \"primary\": \"south\" },\n"
        "    { \"action\": \"cancel\", \"primary\": \"south\" }\n"
        "  ]\n"
        "}";
    res = nk_input_profile_parse_json(&profile, conflict_nav, strlen(conflict_nav), diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "conflicting navigation binding") != NULL);
    assert(strstr(diag, "south") != NULL);

    /* 3. In-memory validation conflict detection */
    nk_input_profile_init_default(&profile);
    profile.psp_buttons[NK_PSP_BTN_CIRCLE].primary = profile.psp_buttons[NK_PSP_BTN_CROSS].primary;
    res = nk_input_profile_validate(&profile, diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "conflicting binding") != NULL);

    /* 4. Axis conflict detection (both analog stick axes mapped to same host axis) */
    nk_input_profile_init_default(&profile);
    profile.axes[NK_PSP_AXIS_ANALOG_Y].host_axis = profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis;
    res = nk_input_profile_validate(&profile, diag, sizeof(diag));
    assert(res != NK_OK);
    assert(strstr(diag, "conflicting axis binding") != NULL);

    printf("[INPUT_PROFILE_TEST] Subtest 5 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 6: Save and Load Round-Trip With Atomic Persistence
 * -------------------------------------------------------------------------- */

static void test_save_load_round_trip(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 6: Save/load round trip with atomic replacement...\n");

    const char *file_path = SR_SELFTEST_BUILD_ROOT "/test_saved_profile.json";
    char diag[256];

    NkInputProfile original;
    nk_input_profile_init_default(&original);

    /* Customize the profile */
    snprintf(original.guid, sizeof(original.guid), "030000005e0400008e02000000007200");
    snprintf(original.name_hint, sizeof(original.name_hint), "Customized Xbox Elite Pad");
    original.trigger_threshold = 12345;

    original.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 5500;
    original.axes[NK_PSP_AXIS_ANALOG_X].deadzone_outer = 1500;
    original.axes[NK_PSP_AXIS_ANALOG_X].inverted = true;

    original.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner = 6500;
    original.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_outer = 2000;
    original.axes[NK_PSP_AXIS_ANALOG_Y].inverted = false;

    /* Save to file */
    NkResult save_res = nk_input_profile_save(&original, file_path, diag, sizeof(diag));
    assert(save_res == NK_OK);
    assert(nk_platform_file_exists(file_path));

    /* Load back */
    NkInputProfile loaded;
    NkResult load_res = nk_input_profile_load(&loaded, file_path, diag, sizeof(diag));
    assert(load_res == NK_OK);

    /* Assert field-by-field equality */
    assert(loaded.schema_version == original.schema_version);
    assert(strcmp(loaded.guid, original.guid) == 0);
    assert(strcmp(loaded.name_hint, original.name_hint) == 0);
    assert(loaded.trigger_threshold == original.trigger_threshold);

    for (int i = 0; i < NK_PSP_AXIS_COUNT; i++) {
        assert(loaded.axes[i].host_axis == original.axes[i].host_axis);
        assert(loaded.axes[i].deadzone_inner == original.axes[i].deadzone_inner);
        assert(loaded.axes[i].deadzone_outer == original.axes[i].deadzone_outer);
        assert(loaded.axes[i].inverted == original.axes[i].inverted);
    }

    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        assert(loaded.psp_buttons[i].primary.type == original.psp_buttons[i].primary.type);
        assert(loaded.psp_buttons[i].primary.index == original.psp_buttons[i].primary.index);
        assert(loaded.psp_buttons[i].secondary.type == original.psp_buttons[i].secondary.type);
        assert(loaded.psp_buttons[i].secondary.index == original.psp_buttons[i].secondary.index);
    }

    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        assert(loaded.nav_bindings[i].primary.type == original.nav_bindings[i].primary.type);
        assert(loaded.nav_bindings[i].primary.index == original.nav_bindings[i].primary.index);
        assert(loaded.nav_bindings[i].secondary.type == original.nav_bindings[i].secondary.type);
        assert(loaded.nav_bindings[i].secondary.index == original.nav_bindings[i].secondary.index);
    }

    /* Test atomic overwrite on existing file */
    original.trigger_threshold = 9999;
    save_res = nk_input_profile_save(&original, file_path, diag, sizeof(diag));
    assert(save_res == NK_OK);

    load_res = nk_input_profile_load(&loaded, file_path, diag, sizeof(diag));
    assert(load_res == NK_OK);
    assert(loaded.trigger_threshold == 9999);

    remove(file_path);
    printf("[INPUT_PROFILE_TEST] Subtest 6 PASSED!\n");
}

#if defined(_WIN32) || defined(_WIN64)
/* #5588: a write lost in the middle, with the last one succeeding, left an incomplete file in the
 * good one's place. A lock on one byte near the end of the first 4 KiB refuses every whole buffer
 * and lets the short last one through. */
static void test_a_write_lost_in_the_middle_keeps_the_file(void) {
    printf("[INPUT_PROFILE_TEST] A write lost in the middle keeps the old file...\n");
    const char *path = SR_SELFTEST_BUILD_ROOT "/input_profile_lost_write_test.json";
    const char *tmp = SR_SELFTEST_BUILD_ROOT "/input_profile_lost_write_test.json.tmp";
    char diag[256];
    static NkInputProfileFile doc, loaded;
    nk_input_profile_file_init_default(&doc);
    assert(nk_input_profile_file_set_title(&doc, "TEST80001", &doc.global, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
    FILE *f = fopen(path, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long size = ftell(f);
    assert(fclose(f) == 0);
    assert(size > 4096 && size % 4096 > 0 && size % 4096 < 4000);

    HANDLE held = CreateFileA(tmp, GENERIC_READ | GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    assert(held != INVALID_HANDLE_VALUE && LockFile(held, 4000, 0, 1, 0));
    doc.global.trigger_threshold = 9999;
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_ERROR_IO);
    assert(strstr(diag, "failed to write temporary profile file"));
    assert(UnlockFile(held, 4000, 0, 1, 0) && CloseHandle(held));

    assert(!nk_platform_file_exists(tmp));
    assert(nk_input_profile_file_load(&loaded, path, diag, sizeof(diag)) == NK_OK);
    assert(loaded.title_count == 1 && loaded.global.trigger_threshold != 9999);
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
    remove(path);
}
#endif

/* -----------------------------------------------------------------------------
 * Subtest 7: Per-Title Map, Selection, and Global Fallback
 * -------------------------------------------------------------------------- */

static void test_per_title_selection_and_fallback(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 7: per-title map, selection and fallback...\n");

    char diag[256];
    NkInputProfileFile doc;
    nk_input_profile_file_init_default(&doc);
    assert(doc.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(doc.title_count == 0);

    /* The global mapping: CROSS on the host south button. */
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_HOST_BUTTON);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);

    /* A disc's own mapping starts as a validated copy, then differs. The host
     * buttons it takes are ones the global mapping leaves free, because a
     * mapping that double-binds a host button is refused, not silently kept. */
    NkInputProfile tennis;
    nk_input_profile_init_default(&tennis);
    tennis.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_GUIDE;
    tennis.axes[NK_PSP_AXIS_ANALOG_Y].inverted = true;
    assert(nk_input_profile_file_set_title(&doc, "UCUS98701", &tennis, diag, sizeof(diag)) == NK_OK);
    assert(doc.title_count == 1);
    assert(strcmp(doc.title_disc_id[0], "UCUS98701") == 0);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);

    /* A second disc gets its own entry: two mappings in one document. */
    NkInputProfile boxing;
    nk_input_profile_init_default(&boxing);
    boxing.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_LEFT_STICK;
    assert(nk_input_profile_file_set_title(&doc, "TEST80001", &boxing, diag, sizeof(diag)) == NK_OK);
    assert(doc.title_count == 2);

    /* Saving and reloading preserves both entries and the global mapping. */
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/test_per_title_profile.json";
    assert(nk_input_profile_file_save(&doc, file_path, diag, sizeof(diag)) == NK_OK);
    assert(nk_platform_file_exists(file_path));

    NkInputProfileFile loaded;
    assert(nk_input_profile_file_load(&loaded, file_path, diag, sizeof(diag)) == NK_OK);
    assert(loaded.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(loaded.title_count == 2);
    assert(nk_input_profile_file_find_title(&loaded, "UCUS98701") == 0);
    assert(nk_input_profile_file_find_title(&loaded, "TEST80001") == 1);
    assert(nk_input_profile_file_find_title(&loaded, "ULES99999") == -1);
    assert(loaded.title[0].psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_GUIDE);
    assert(loaded.title[0].axes[NK_PSP_AXIS_ANALOG_Y].inverted);
    assert(loaded.title[1].psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_LEFT_STICK);
    assert(loaded.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);

    /* Selection: a disc with an entry gets it, any other disc gets the global
     * mapping, and the case of a disc ID does not decide. */
    char resolve_diag[256];
    const NkInputProfile *resolved =
        nk_input_profile_file_resolve(&loaded, "UCUS98701", resolve_diag, sizeof(resolve_diag));
    assert(resolved == &loaded.title[0]);
    assert(resolve_diag[0] == '\0');
    resolved = nk_input_profile_file_resolve(&loaded, "ucus98701", resolve_diag, sizeof(resolve_diag));
    assert(resolved == &loaded.title[0]);
    resolved = nk_input_profile_file_resolve(&loaded, "ULES99999", resolve_diag, sizeof(resolve_diag));
    assert(resolved == &loaded.global);
    assert(resolve_diag[0] == '\0');
    resolved = nk_input_profile_file_resolve(&loaded, NULL, resolve_diag, sizeof(resolve_diag));
    assert(resolved == &loaded.global);

    /* The resolved entries really do hand the guest different buttons. */
    bool host_buttons[NK_HOST_BUTTON_COUNT];
    int16_t host_axes[NK_HOST_AXIS_COUNT];
    memset(host_buttons, 0, sizeof(host_buttons));
    memset(host_axes, 0, sizeof(host_axes));
    host_buttons[NK_HOST_BUTTON_LEFT_STICK] = true;
    assert(nk_input_profile_eval_buttons(resolved /* TEST80001 */, host_buttons, host_axes) == 0);
    host_buttons[NK_HOST_BUTTON_LEFT_STICK] = false;
    host_buttons[NK_HOST_BUTTON_GUIDE] = true;
    assert(nk_input_profile_eval_buttons(&loaded.global, host_buttons, host_axes) == 0);
    resolved = nk_input_profile_file_resolve(&loaded, "UCUS98701", resolve_diag, sizeof(resolve_diag));
    assert(nk_input_profile_eval_buttons(resolved, host_buttons, host_axes) == NK_PSP_BTN_CROSS_BIT);
    host_buttons[NK_HOST_BUTTON_GUIDE] = false;
    resolved = nk_input_profile_file_resolve(&loaded, "TEST80001", resolve_diag, sizeof(resolve_diag));
    assert(nk_input_profile_eval_buttons(resolved, host_buttons, host_axes) == 0);
    host_buttons[NK_HOST_BUTTON_LEFT_STICK] = true;
    assert(nk_input_profile_eval_buttons(resolved, host_buttons, host_axes) == NK_PSP_BTN_CROSS_BIT);

    /* Removing an entry returns that disc to the global mapping. */
    assert(nk_input_profile_file_remove_title(&loaded, "UCUS98701"));
    assert(loaded.title_count == 1);
    resolved = nk_input_profile_file_resolve(&loaded, "UCUS98701", resolve_diag, sizeof(resolve_diag));
    assert(resolved == &loaded.global);
    assert(!nk_input_profile_file_remove_title(&loaded, "UCUS98701"));

    remove(file_path);
    printf("[INPUT_PROFILE_TEST] Subtest 7 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 8: Schema 1 Files Still Load (Migration)
 * -------------------------------------------------------------------------- */

static void test_schema_one_migration(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 8: schema 1 file migrates without loss...\n");

    const char *v1_json =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"v1_guid\", \"name_hint\": \"Schema One Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 4096,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 3000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 3000 }\n"
        "  },\n"
        "  \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"west\" } ],\n"
        "  \"navigation_bindings\": [ { \"action\": \"confirm\", \"primary\": \"south\" } ]\n"
        "}";

    char diag[256];
    NkInputProfileFile doc;
    assert(nk_input_profile_file_parse_json(&doc, v1_json, strlen(v1_json),
                                            diag, sizeof(diag)) == NK_OK);
    /* Migrated: the current schema, no per-title entries, same mapping. */
    assert(doc.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(doc.title_count == 0);
    assert(strcmp(doc.global.guid, "v1_guid") == 0);
    assert(strcmp(doc.global.name_hint, "Schema One Pad") == 0);
    assert(doc.global.trigger_threshold == 4096);
    assert(doc.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 3000);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_WEST);
    assert(doc.global.nav_bindings[NK_NAV_ACTION_CONFIRM].primary.index == NK_HOST_BUTTON_SOUTH);
    assert(doc.global.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);

    /* A per_title map cannot be smuggled into a schema 1 document. */
    const char *v1_with_titles =
        "{\n"
        "  \"schema_version\": 1,\n"
        "  \"device\": { \"guid\": \"v1_guid\", \"name_hint\": \"Schema One Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 4096,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 3000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 3000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [],\n"
        "  \"per_title\": []\n"
        "}";
    assert(nk_input_profile_file_parse_json(&doc, v1_with_titles, strlen(v1_with_titles),
                                            diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "cannot carry a per_title map") != NULL);

    /* Re-saving a migrated document writes the current schema. */
    const char *migrated_path = SR_SELFTEST_BUILD_ROOT "/test_migrated_profile.json";
    assert(nk_input_profile_file_save(&doc, NULL, diag, sizeof(diag)) != NK_OK); /* no path */
    assert(nk_input_profile_file_parse_json(&doc, v1_json, strlen(v1_json),
                                            diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_save(&doc, migrated_path, diag, sizeof(diag)) == NK_OK);

    FILE *f = fopen(migrated_path, "rb");
    assert(f != NULL);
    char readback[16384];
    size_t rb = fread(readback, 1, sizeof(readback) - 1, f);
    fclose(f);
    readback[rb] = '\0';
    assert(strstr(readback, "\"schema_version\": 6") != NULL);
    assert(strstr(readback, "\"per_title\"") != NULL);

    NkInputProfileFile reloaded;
    assert(nk_input_profile_file_load(&reloaded, migrated_path, diag, sizeof(diag)) == NK_OK);
    assert(reloaded.title_count == 0);
    assert(reloaded.global.trigger_threshold == 4096);
    remove(migrated_path);

    printf("[INPUT_PROFILE_TEST] Subtest 8 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 9: Invalid Per-Title Entries Fail Closed
 * -------------------------------------------------------------------------- */

static void test_per_title_fail_closed(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 9: invalid per-title entries fail closed...\n");

    char diag[256];
    NkInputProfileFile doc;

    /* An entry whose bindings conflict with each other is refused, and the whole
     * document falls back to defaults rather than applying half of it. */
    const char *conflicting_entry =
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [],\n"
        "  \"per_title\": [\n"
        "    {\n"
        "      \"disc_id\": \"UCUS98701\",\n"
        "      \"profile\": {\n"
        "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "        \"calibration\": {\n"
        "          \"trigger_threshold\": 8192,\n"
        "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "        },\n"
        "        \"psp_bindings\": [\n"
        "          { \"control\": \"cross\", \"primary\": \"south\" },\n"
        "          { \"control\": \"circle\", \"primary\": \"south\" }\n"
        "        ],\n"
        "        \"navigation_bindings\": []\n"
        "      }\n"
        "    }\n"
        "  ]\n"
        "}";
    assert(nk_input_profile_file_parse_json(&doc, conflicting_entry, strlen(conflicting_entry),
                                            diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "UCUS98701") != NULL);
    assert(strstr(diag, "conflicting binding") != NULL);
    assert(doc.title_count == 0);
    assert(doc.global.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);
    assert(strcmp(doc.global.guid, "default") == 0);

    /* An out-of-range value inside an entry refuses the document the same way. */
    const char *out_of_range_entry =
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [],\n"
        "  \"per_title\": [\n"
        "    {\n"
        "      \"disc_id\": \"TEST80001\",\n"
        "      \"profile\": {\n"
        "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "        \"calibration\": {\n"
        "          \"trigger_threshold\": 99999,\n"
        "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "        },\n"
        "        \"psp_bindings\": [],\n"
        "        \"navigation_bindings\": []\n"
        "      }\n"
        "    }\n"
        "  ]\n"
        "}";
    assert(nk_input_profile_file_parse_json(&doc, out_of_range_entry, strlen(out_of_range_entry),
                                            diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "TEST80001") != NULL);
    assert(strstr(diag, "trigger_threshold") != NULL);
    assert(doc.title_count == 0);

    /* A disc ID that could name a file outside the profile directory is refused
     * before it ever reaches the filesystem. */
    const char *unsafe_disc =
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [],\n"
        "  \"per_title\": [\n"
        "    { \"disc_id\": \"../escape\", \"profile\": {\n"
        "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "        \"calibration\": {\n"
        "          \"trigger_threshold\": 8192,\n"
        "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "        },\n"
        "        \"psp_bindings\": [],\n"
        "        \"navigation_bindings\": [] } }\n"
        "  ]\n"
        "}";
    assert(nk_input_profile_file_parse_json(&doc, unsafe_disc, strlen(unsafe_disc),
                                            diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "disc_id") != NULL);
    assert(doc.title_count == 0);
    assert(!nk_input_profile_disc_id_safe("../escape"));
    assert(!nk_input_profile_disc_id_safe(""));
    assert(!nk_input_profile_disc_id_safe(".."));
    assert(nk_input_profile_disc_id_safe("UCUS98701"));
    assert(!nk_input_profile_disc_id_safe("NUL"));
    assert(!nk_input_profile_disc_id_safe("con.json"));
    assert(!nk_input_profile_disc_id_safe("Com1"));
    assert(!nk_input_profile_disc_id_safe("LPT9.x"));
    assert(!nk_input_profile_disc_id_safe("UCUS98701."));
    assert(nk_input_profile_disc_id_safe("COM10"));
    assert(nk_input_profile_disc_id_safe("CONSOLE"));
    assert(nk_input_profile_disc_id_safe("TEST00006"));

    /* Two entries for the same disc are ambiguous, so the document is refused. */
    const char *duplicate_disc =
        "{\n"
        "  \"schema_version\": 2,\n"
        "  \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "  \"calibration\": {\n"
        "    \"trigger_threshold\": 8192,\n"
        "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "  },\n"
        "  \"psp_bindings\": [],\n"
        "  \"navigation_bindings\": [],\n"
        "  \"per_title\": [\n"
        "    { \"disc_id\": \"UCUS98701\", \"profile\": {\n"
        "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "        \"calibration\": {\n"
        "          \"trigger_threshold\": 8192,\n"
        "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "        },\n"
        "        \"psp_bindings\": [],\n"
        "        \"navigation_bindings\": [] } },\n"
        "    { \"disc_id\": \"ucus98701\", \"profile\": {\n"
        "        \"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" },\n"
        "        \"calibration\": {\n"
        "          \"trigger_threshold\": 8192,\n"
        "          \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
        "          \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
        "        },\n"
        "        \"psp_bindings\": [],\n"
        "        \"navigation_bindings\": [] } }\n"
        "  ]\n"
        "}";
    assert(nk_input_profile_file_parse_json(&doc, duplicate_disc, strlen(duplicate_disc),
                                            diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "duplicate per_title entry") != NULL);
    assert(doc.title_count == 0);

    /* Storing an invalid mapping into a document is refused, and the document
     * keeps exactly the entries it had. */
    nk_input_profile_file_init_default(&doc);
    NkInputProfile good;
    nk_input_profile_init_default(&good);
    good.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_GUIDE;
    assert(nk_input_profile_file_set_title(&doc, "UCUS98701", &good, diag, sizeof(diag)) == NK_OK);
    NkInputProfile bad = good;
    bad.psp_buttons[NK_PSP_BTN_CIRCLE] = bad.psp_buttons[NK_PSP_BTN_CROSS];
    assert(nk_input_profile_file_set_title(&doc, "TEST80001", &bad, diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "conflicting binding") != NULL);
    assert(doc.title_count == 1);
    assert(nk_input_profile_file_find_title(&doc, "TEST80001") == -1);
    assert(nk_input_profile_file_set_title(&doc, "ULUS/10041", &good, diag, sizeof(diag)) != NK_OK);
    assert(doc.title_count == 1);

    /* The table is bounded: a full document refuses another disc rather than
     * dropping one silently. */
    for (int i = 0; doc.title_count < NK_INPUT_MAX_PER_TITLE; i++) {
        char disc_id[NK_MAX_DISC_ID_LEN];
        snprintf(disc_id, sizeof(disc_id), "FILL%05d", i);
        assert(nk_input_profile_file_set_title(&doc, disc_id, &good, diag, sizeof(diag)) == NK_OK);
    }
    assert(doc.title_count == NK_INPUT_MAX_PER_TITLE);
    assert(nk_input_profile_file_set_title(&doc, "ONET00TOOMANY", &good, diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "table is full") != NULL);
    assert(doc.title_count == NK_INPUT_MAX_PER_TITLE);
    assert(nk_input_profile_file_find_title(&doc, "UCUS98701") == 0);

    /* A save with an invalid in-memory entry never replaces the file on disk. */
    const char *keep_path = SR_SELFTEST_BUILD_ROOT "/test_per_title_keep.json";
    assert(nk_input_profile_file_save(&doc, keep_path, diag, sizeof(diag)) == NK_OK);
    doc.title[1].psp_buttons[NK_PSP_BTN_CIRCLE] = doc.title[1].psp_buttons[NK_PSP_BTN_CROSS];
    assert(nk_input_profile_file_save(&doc, keep_path, diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "per-title mapping") != NULL);
    NkInputProfileFile on_disk;
    assert(nk_input_profile_file_load(&on_disk, keep_path, diag, sizeof(diag)) == NK_OK);
    assert(on_disk.title_count == NK_INPUT_MAX_PER_TITLE);
    remove(keep_path);

    printf("[INPUT_PROFILE_TEST] Subtest 9 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 10: Hostile Profile Documents Fail Closed
 * ------------------------------------------------------------------------- */

/* The members every hostile case below starts from: a document the parser
 * really accepts. A case replaces exactly one member, so the difference between
 * an accepted document and a refused one is only the thing under test. */
static const char *const kSeedDevice =
    "\"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\" }";
static const char *const kSeedCalibration =
    "\"calibration\": {\n"
    "    \"trigger_threshold\": 8192,\n"
    "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
    "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
    "  }";
static const char *const kSeedPspBindings =
    "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ]";
static const char *const kSeedNavBindings =
    "\"navigation_bindings\": [ { \"action\": \"confirm\", \"primary\": \"button:south\" } ]";
/* The mapping object a per_title entry carries. */
static const char *const kSeedEntryProfile =
    "{ \"device\": { \"guid\": \"guid1\", \"name_hint\": \"Pad\" },\n"
    "  \"calibration\": {\n"
    "    \"trigger_threshold\": 8192,\n"
    "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
    "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
    "  },\n"
    "  \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
    "  \"navigation_bindings\": [ { \"action\": \"confirm\", \"primary\": \"button:south\" } ]\n"
    "}";

/* Scratch for documents built on the fly. The biggest case builds a one-line
 * document of 200 KiB with an over-long field inside it, so this is sized for
 * both, and s_hostile_big adds the 1 MiB size-cap case the loader refuses. */
static char s_hostile_doc[512 * 1024];
static char s_hostile_big[1024 * 1024 + 64];

static void fill_repeat(char *dst, size_t dst_sz, char c, size_t count) {
    if (count > dst_sz - 1) count = dst_sz - 1;
    memset(dst, c, count);
    dst[count] = '\0';
}

/* Build the seed document with the named members replaced; NULL keeps the
 * seed's member, so a case shows only what it attacks. */
static size_t render_doc(char *out, size_t out_sz, const char *device,
                         const char *calibration, const char *psp_bindings,
                         const char *nav_bindings) {
    int n = snprintf(out, out_sz,
                     "{\n  \"schema_version\": 2,\n  %s,\n  %s,\n  %s,\n  %s\n}",
                     device ? device : kSeedDevice,
                     calibration ? calibration : kSeedCalibration,
                     psp_bindings ? psp_bindings : kSeedPspBindings,
                     nav_bindings ? nav_bindings : kSeedNavBindings);
    assert(n > 0 && (size_t)n < out_sz);
    return (size_t)n;
}

static size_t render_entry(char *out, size_t out_sz, const char *disc_id,
                           const char *profile) {
    int n = snprintf(out, out_sz, "{ \"disc_id\": %s, \"profile\": %s }",
                     disc_id, profile ? profile : kSeedEntryProfile);
    assert(n > 0 && (size_t)n < out_sz);
    return (size_t)n;
}

static size_t render_per_title_doc(char *out, size_t out_sz,
                                   const char *schema_version, const char *entries) {
    int n = snprintf(out, out_sz,
                     "{\n  \"schema_version\": %s,\n  %s,\n  %s,\n  %s,\n  %s,\n"
                     "  \"per_title\": [ %s ]\n}",
                     schema_version, kSeedDevice, kSeedCalibration,
                     kSeedPspBindings, kSeedNavBindings, entries);
    assert(n > 0 && (size_t)n < out_sz);
    return (size_t)n;
}

/* A hostile document must fail closed: the parser's own named error has to name
 * the offending member, and the caller must be left with the safe default
 * mapping and no per-title entry, never a partially applied mapping. */
static void expect_refused(const char *label, const char *json, size_t len,
                           const char *named_error) {
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    NkInputProfileFile doc;

    diag[0] = '\0';
    NkResult res = nk_input_profile_file_parse_json(&doc, json, len, diag, sizeof(diag));
    if (res == NK_OK || diag[0] == '\0' || (named_error && strstr(diag, named_error) == NULL)) {
        printf("  %s: expected a refusal naming '%s', got res=%d diag='%s'\n",
               label, named_error ? named_error : "(any diagnostic)", (int)res, diag);
        assert(0 && "hostile document was not refused with the parser's named error");
    }

    assert(doc.title_count == 0);
    assert(strcmp(doc.global.guid, "default") == 0);
    assert(doc.global.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);
    assert(doc.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == NK_INPUT_DEFAULT_DEADZONE_INNER);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_HOST_BUTTON);
    assert(nk_input_profile_validate(&doc.global, why, sizeof(why)) == NK_OK);
}

/* Whatever a parseable document loads must be a mapping the runtime can use
 * unchanged: every mapping validates, every stored disc ID is one the whitelist
 * accepts, and the per-title table is within its bound. */
static void expect_accepted(const char *label, const char *json, size_t len,
                            NkInputProfileFile *out) {
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];

    diag[0] = '\0';
    NkResult res = nk_input_profile_file_parse_json(out, json, len, diag, sizeof(diag));
    if (res != NK_OK) {
        printf("  %s: expected acceptance, got diag='%s'\n", label, diag);
        assert(0 && "document the parser accepts today was refused");
    }

    assert(nk_input_profile_validate(&out->global, why, sizeof(why)) == NK_OK);
    assert(out->title_count >= 0 && out->title_count <= NK_INPUT_MAX_PER_TITLE);
    for (int i = 0; i < out->title_count; i++) {
        assert(nk_input_profile_disc_id_safe(out->title_disc_id[i]));
        assert(nk_input_profile_validate(&out->title[i], why, sizeof(why)) == NK_OK);
        assert(nk_input_profile_file_find_title(out, out->title_disc_id[i]) == i);
    }
}

static void test_hostile_documents_fail_closed(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 10: hostile documents fail closed with the named error...\n");

    NkInputProfileFile doc;
    char label[64];
    size_t len;

    /* The corpus only means something if the document it is derived from is one
     * the parser accepts: otherwise every refusal below would pass for the
     * wrong reason. */
    len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, NULL, NULL);
    expect_accepted("seed document", s_hostile_doc, len, &doc);
    assert(strcmp(doc.global.guid, "g") == 0);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);

    /* --- Truncated files: never a partial mapping -------------------------- */
    {
        char entries[1024];
        char seed[2048];
        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", NULL);
        size_t seed_len = render_per_title_doc(seed, sizeof(seed), "2", entries);

        /* Every proper prefix of an accepted document is refused, the zero-length
         * one included, and each refusal leaves the default mapping in place. */
        for (size_t cut = 0; cut < seed_len; cut++) {
            char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
            char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
            NkInputProfileFile cut_doc;
            diag[0] = '\0';
            NkResult res = nk_input_profile_file_parse_json(&cut_doc, seed, cut,
                                                            diag, sizeof(diag));
            if (res == NK_OK || diag[0] == '\0') {
                printf("  truncated at %zu of %zu bytes: expected a refusal, got res=%d diag='%s'\n",
                       cut, seed_len, (int)res, diag);
                assert(0 && "a truncated document was not refused");
            }
            assert(cut_doc.title_count == 0);
            assert(strcmp(cut_doc.global.guid, "default") == 0);
            assert(nk_input_profile_validate(&cut_doc.global, why, sizeof(why)) == NK_OK);
        }
        expect_accepted("untruncated per-title document", seed, seed_len, &doc);
        assert(doc.title_count == 1);
        assert(strcmp(doc.title_disc_id[0], "UCUS98701") == 0);
    }

    expect_refused("empty document", "", 0, "empty JSON input");
    expect_refused("whitespace only", "  \n\t\r ", 6, NULL);
    expect_refused("root is an array", "[1,2,3]", 7, "root JSON node must be an object");
    expect_refused("root is a bare number", "42", 2, "root JSON node must be an object");
    expect_refused("trailing garbage after the root", "{\"schema_version\":1} GARBAGE", 27,
                   "Trailing garbage");
    expect_refused("unterminated string", "{\"schema_version\":2,\"device\":{\"guid\":\"g",
                   39, "Unterminated string");
    expect_refused("truncated per_title array", "{\"schema_version\":2,\"per_title\":[", 33, NULL);
    expect_refused("missing schema_version", "{\"device\":{}}", 13,
                   "missing or non-numeric schema_version");

    /* A NUL byte in the file is data, not a terminator: the parser is handed a
     * length, so a raw control character inside a string is refused. */
    {
        const char raw_nul[] = "{\"schema_version\":2,\"device\":{\"guid\":\"g\0h\"}}";
        expect_refused("raw NUL byte inside a string", raw_nul, sizeof(raw_nul) - 1,
                       "Unescaped control character in string");
    }

    /* --- Unknown keys: never acted on -------------------------------------- */
    {
        NkInputProfileFile plain;
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, NULL, NULL);
        expect_accepted("plain document", s_hostile_doc, len, &plain);

        /* An unknown key at any level is ignored, because the format is
         * forward-compatible. What must never happen is an unknown key taking
         * effect: the mapping that loads is bit-for-bit the one the known
         * members describe. */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                         "\"device\": { \"guid\": \"g\", \"name_hint\": \"Pad\", \"vendor\": \"acme\" }",
                         "\"calibration\": { \"trigger_threshold\": 8192, \"future_knob\": 3,"
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\","
                         " \"tertiary\": \"east\" } ]",
                         "\"navigation_bindings\": [ { \"action\": \"confirm\","
                         " \"primary\": \"button:south\", \"extra\": 1 } ]");
        expect_accepted("document with unknown keys", s_hostile_doc, len, &doc);
        assert(memcmp(&plain.global, &doc.global, sizeof(NkInputProfile)) == 0);

        /* A misspelled REQUIRED key is different: the member it stood for is
         * missing, so the document is refused naming that member. */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshhold\": 8192,"
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("misspelled trigger_threshold", s_hostile_doc, len,
                       "calibration missing 'trigger_threshold'");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": 8192,"
                         " \"analog_x\": { \"host_axsi\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("misspelled host_axis", s_hostile_doc, len, "missing 'host_axis' string");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), "\"devise\": { \"guid\": \"g\" }",
                         NULL, NULL, NULL);
        expect_refused("misspelled device object", s_hostile_doc, len, "missing 'device' object");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, NULL,
                         "\"navigation_bindings\": {}");
        expect_refused("navigation_bindings is an object", s_hostile_doc, len,
                       "missing 'navigation_bindings' array");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": 8192,"
                         " \"analog_x\": \"leftx\","
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("analog_x is a string", s_hostile_doc, len,
                       "axis 'analog_x' definition must be an object");

        /* A member of the wrong type is refused where it is required, and falls
         * back to the documented default where the format makes it optional. */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": \"8192\","
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("trigger_threshold is a string", s_hostile_doc, len,
                       "calibration missing 'trigger_threshold'");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": 8192,"
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
                         " \"inverted\": 1 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("inverted is a number", s_hostile_doc, len, "'inverted' must be boolean");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": { \"control\": \"cross\" }", NULL);
        expect_refused("psp_bindings is an object", s_hostile_doc, len,
                       "missing 'psp_bindings' array");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                         "\"device\": { \"guid\": \"g\", \"name_hint\": 42 }", NULL, NULL, NULL);
        expect_accepted("non-string name_hint falls back", s_hostile_doc, len, &doc);
        assert(strcmp(doc.global.name_hint, "Generic Controller") == 0);
    }

    /* --- Duplicate keys at every level ------------------------------------- */
    {
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                         "\"device\": { \"guid\": \"g\", \"guid\": \"g2\" }", NULL, NULL, NULL);
        expect_refused("duplicate guid", s_hostile_doc, len, "duplicate JSON object key");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": 8192,"
                         " \"trigger_threshold\": 9000,"
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("duplicate trigger_threshold", s_hostile_doc, len,
                       "duplicate JSON object key");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                         "\"calibration\": { \"trigger_threshold\": 8192,"
                         " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                         " \"analog_x\": { \"host_axis\": \"rightx\", \"deadzone_inner\": 1000 },"
                         " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
                         NULL, NULL);
        expect_refused("duplicate analog_x", s_hostile_doc, len, "duplicate JSON object key");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\","
                         " \"primary\": \"east\" } ]", NULL);
        expect_refused("duplicate primary in a binding", s_hostile_doc, len,
                       "duplicate JSON object key");

        /* A key that equals a real one only up to an embedded NUL binds
         * nothing: the JSON reader refuses a key holding \u0000 by name
         * (audit 2026-11-17, F-09aceff2), before it could read as "pri". */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\","
                         " \"pri\\u0000mary\": \"south\" } ]", NULL);
        expect_refused("binding key with an embedded NUL", s_hostile_doc, len,
                       "\\u0000 is not supported in a JSON object key");

        {
            char entries[1024];
            (void)render_entry(entries, sizeof(entries),
                               "\"UCUS98701\", \"disc_id\": \"TEST80001\"", NULL);
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            expect_refused("duplicate disc_id in one per_title entry", s_hostile_doc, len,
                           "duplicate JSON object key");
        }
    }

    /* --- Out-of-range axis values ------------------------------------------ */
    {
        static const struct {
            const char *calibration;
            const char *named_error;
        } kAxisCases[] = {
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 32768 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "deadzone_inner" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": -1 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "deadzone_inner" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"deadzone_outer\": -5 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "deadzone_outer" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 20000,"
              " \"deadzone_outer\": 20000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "combined deadzones" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"rest\": 32768 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "rest out of range" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"min_val\": 40000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "min_val out of range" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"max_val\": -40000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "max_val out of range" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"min_val\": 100, \"max_val\": -100 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "must be less than max_val" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000,"
              " \"min_val\": 0, \"max_val\": 100, \"rest\": 5000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "rest (5000) out of range" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"left_z\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "unknown host axis" },
            { "\"calibration\": { \"trigger_threshold\": 8192,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 } }",
              "conflicting axis binding" }
        };
        size_t cases = sizeof(kAxisCases) / sizeof(kAxisCases[0]);
        for (size_t i = 0; i < cases; i++) {
            size_t dlen = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                                     kAxisCases[i].calibration, NULL, NULL);
            snprintf(label, sizeof(label), "axis case %zu", i);
            expect_refused(label, s_hostile_doc, dlen, kAxisCases[i].named_error);
        }

        /* Trigger bounds, including magnitudes that overflow a double to
         * infinity: refused, never cast into the field. */
        static const struct {
            const char *calibration;
            const char *named_error;
        } kTriggerCases[] = {
            { "\"calibration\": { \"trigger_threshold\": 32768,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "trigger_threshold" },
            { "\"calibration\": { \"trigger_threshold\": -1,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "trigger_threshold" },
            { "\"calibration\": { \"trigger_threshold\": 1e999,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "trigger_threshold" },
            { "\"calibration\": { \"trigger_threshold\": -1e999,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "trigger_threshold" },
            { "\"calibration\": { \"trigger_threshold\": 8192, \"trigger_rest\": 40000,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "trigger_rest out of range" },
            { "\"calibration\": { \"trigger_threshold\": 8192, \"trigger_rest\": 30000,"
              " \"trigger_extreme\": 100,"
              " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
              " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } }",
              "must be less than trigger_extreme" }
        };
        cases = sizeof(kTriggerCases) / sizeof(kTriggerCases[0]);
        for (size_t i = 0; i < cases; i++) {
            size_t dlen = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL,
                                     kTriggerCases[i].calibration, NULL, NULL);
            snprintf(label, sizeof(label), "trigger case %zu", i);
            expect_refused(label, s_hostile_doc, dlen, kTriggerCases[i].named_error);
        }
    }

    /* --- Out-of-range button values ---------------------------------------- */
    {
        static const struct {
            bool nav;
            const char *bindings;
            const char *named_error;
        } kBindingCases[] = {
            { false, "\"psp_bindings\": [ { \"control\": \"crossx\", \"primary\": \"south\" } ]",
              "unknown PSP control" },
            { false, "\"psp_bindings\": [ { \"control\": 42, \"primary\": \"south\" } ]",
              "missing 'control' name" },
            { false, "\"psp_bindings\": [ \"cross\" ]",
              "psp_bindings entry 0 must be an object" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": 42 } ]",
              "binding 'primary' must be string" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"secondary\": [ \"south\" ] } ]",
              "binding 'secondary' must be string" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"button:nonexistent\" } ]",
              "unknown host button" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"button:\" } ]",
              "unknown host button" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"trigger:nosuch\" } ]",
              "unknown host axis" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"+nosuch\" } ]",
              "unknown host axis" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"-nosuch\" } ]",
              "unknown host axis" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"hyper_turbo\" } ]",
              "unrecognized host input identifier" },
            { false, "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"button:south\","
                      " \"secondary\": \"button:nowhere\" } ]",
              "unknown host button" },
            { true, "\"navigation_bindings\": [ { \"action\": \"confirmx\", \"primary\": \"south\" } ]",
              "unknown navigation action" },
            { true, "\"navigation_bindings\": [ { \"action\": 7, \"primary\": \"south\" } ]",
              "missing 'action' name" },
            { true, "\"navigation_bindings\": [ { \"action\": \"confirm\", \"primary\": \"nope\" } ]",
              "unrecognized host input identifier" }
        };
        size_t cases = sizeof(kBindingCases) / sizeof(kBindingCases[0]);
        for (size_t i = 0; i < cases; i++) {
            size_t dlen = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                                     kBindingCases[i].nav ? NULL : kBindingCases[i].bindings,
                                     kBindingCases[i].nav ? kBindingCases[i].bindings : NULL);
            snprintf(label, sizeof(label), "binding case %zu", i);
            expect_refused(label, s_hostile_doc, dlen, kBindingCases[i].named_error);
        }
    }

    /* --- Over-long lines and over-long fields ------------------------------ */
    {
        char field[8192];
        char member[8320];

        /* A field far past its fixed buffer is bounded by the field, not
         * refused: guid and name_hint are informational, and the mapping the
         * runtime gets is the one the prefix describes. The invariant that
         * matters is that nothing is written past the field. */
        fill_repeat(field, sizeof(field), 'A', 4096);
        snprintf(member, sizeof(member), "\"device\": { \"guid\": \"%s\", \"name_hint\": \"Pad\" }",
                 field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), member, NULL, NULL, NULL);
        expect_accepted("over-long guid", s_hostile_doc, len, &doc);
        assert(strlen(doc.global.guid) == NK_INPUT_GUID_MAX_LEN - 1);
        assert(doc.global.guid[NK_INPUT_GUID_MAX_LEN - 2] == 'A');

        snprintf(member, sizeof(member),
                 "\"device\": { \"guid\": \"g\", \"name_hint\": \"%s\" }", field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), member, NULL, NULL, NULL);
        expect_accepted("over-long name_hint", s_hostile_doc, len, &doc);
        assert(strlen(doc.global.name_hint) == NK_INPUT_NAME_HINT_MAX_LEN - 1);

        /* With no name_hint the guid is bounded the same way and the hint falls back. */
        snprintf(member, sizeof(member), "\"device\": { \"guid\": \"%s\" }", field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), member, NULL, NULL, NULL);
        expect_accepted("over-long guid with no name_hint", s_hostile_doc, len, &doc);
        assert(strlen(doc.global.guid) == NK_INPUT_GUID_MAX_LEN - 1);
        assert(doc.global.guid[NK_INPUT_GUID_MAX_LEN - 2] == 'A');
        assert(strcmp(doc.global.name_hint, "Generic Controller") == 0);

        /* A field that decides what the parser does is refused instead. */
        snprintf(member, sizeof(member), "\"psp_bindings\": [ { \"control\": \"%s\","
                 " \"primary\": \"south\" } ]", field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, member, NULL);
        expect_refused("over-long control name", s_hostile_doc, len, "unknown PSP control");

        snprintf(member, sizeof(member), "\"psp_bindings\": [ { \"control\": \"cross\","
                 " \"primary\": \"%s\" } ]", field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, member, NULL);
        expect_refused("over-long binding string", s_hostile_doc, len,
                       "unrecognized host input identifier");

        snprintf(member, sizeof(member), "\"psp_bindings\": [ { \"control\": \"cross\","
                 " \"primary\": \"button:%s\" } ]", field);
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, member, NULL);
        expect_refused("over-long host button name", s_hostile_doc, len, "unknown host button");

        /* A disc ID that could name a file is refused, never truncated into one. */
        {
            char entries[8448];
            char disc[8300];
            snprintf(disc, sizeof(disc), "\"%s\"", field);
            (void)render_entry(entries, sizeof(entries), disc, NULL);
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            expect_refused("over-long disc_id", s_hostile_doc, len, "disc_id");
        }

        /* One 200 KiB line, with no line break anywhere in it: a document the
         * parser must still read to the end. */
        {
            static const char head[] =
                "{\"schema_version\":2,\"device\":{\"guid\":\"g\",\"name_hint\":\"";
            static const char tail[] =
                "\"},\"calibration\":{\"trigger_threshold\":8192,"
                "\"analog_x\":{\"host_axis\":\"leftx\",\"deadzone_inner\":1000},"
                "\"analog_y\":{\"host_axis\":\"lefty\",\"deadzone_inner\":1000}},"
                "\"psp_bindings\":[{\"control\":\"cross\",\"primary\":\"south\"}],"
                "\"navigation_bindings\":[{\"action\":\"confirm\",\"primary\":\"button:south\"}]}";
            size_t head_len = sizeof(head) - 1;
            size_t tail_len = sizeof(tail) - 1;
            size_t big_len = 200 * 1024;
            assert(head_len + big_len + tail_len + 1 <= sizeof(s_hostile_doc));
            fill_repeat(s_hostile_big, sizeof(s_hostile_big), 'A', big_len);
            memcpy(s_hostile_doc, head, head_len);
            memcpy(s_hostile_doc + head_len, s_hostile_big, big_len);
            memcpy(s_hostile_doc + head_len + big_len, tail, tail_len);
            len = head_len + big_len + tail_len;
            s_hostile_doc[len] = '\0';
        }
        assert(memchr(s_hostile_doc, '\n', len) == NULL);
        expect_accepted("one 200 KiB line", s_hostile_doc, len, &doc);
        assert(strlen(doc.global.name_hint) == NK_INPUT_NAME_HINT_MAX_LEN - 1);

        /* The same line with a byte before the end turned to junk: refused. */
        s_hostile_doc[len - 2] = '\x01';
        expect_refused("one 200 KiB line with junk near the end", s_hostile_doc, len, NULL);
    }

    /* --- Embedded NULs ------------------------------------------------------ */
    /* A \u0000 escape decodes to a NUL inside a C string, so everything
     * behind it is unreachable. What must never happen is the bytes behind a
     * NUL reaching a file name, a binding or a buffer index. */
    {
        char entries[1024];

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                         "\"device\": { \"guid\": \"a\\u0000b\", \"name_hint\": \"P\\u0000ad\" }",
                         NULL, NULL, NULL);
        expect_accepted("NUL inside an informational field", s_hostile_doc, len, &doc);
        assert(strcmp(doc.global.guid, "a") == 0);
        assert(strcmp(doc.global.name_hint, "P") == 0);

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cro\\u0000ss\","
                         " \"primary\": \"south\" } ]", NULL);
        expect_refused("NUL inside a control name", s_hostile_doc, len,
                       "unknown PSP control 'cro'");

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\","
                         " \"primary\": \"\\u0000south\" } ]", NULL);
        expect_refused("NUL at the head of a binding", s_hostile_doc, len,
                       "binding 'primary' is an empty string");

        /* The bytes behind the NUL never reach the mapping: what binds is the
         * prefix, and the prefix is still a host input in range. */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\","
                         " \"primary\": \"south\\u0000/../../evil\" } ]", NULL);
        expect_accepted("NUL inside a binding string", s_hostile_doc, len, &doc);
        assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_HOST_BUTTON);
        assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);

        /* A disc ID whose usable prefix is a plain name loads as exactly that
         * prefix, and the whole stored ID is one the whitelist accepts. */
        (void)render_entry(entries, sizeof(entries), "\"UCU\\u0000/../../secret\"", NULL);
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_accepted("NUL inside a disc_id", s_hostile_doc, len, &doc);
        assert(doc.title_count == 1);
        assert(strcmp(doc.title_disc_id[0], "UCU") == 0);
        assert(nk_input_profile_disc_id_safe(doc.title_disc_id[0]));
        assert(nk_input_profile_file_find_title(&doc, "UCU") == 0);
        assert(nk_input_profile_file_find_title(&doc, "UCU/../../secret") == -1);

        /* A disc ID whose prefix is itself unsafe is refused outright. */
        (void)render_entry(entries, sizeof(entries), "\"..\\u0000/x\"", NULL);
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("unsafe disc_id prefix before a NUL", s_hostile_doc, len, "disc_id");

        (void)render_entry(entries, sizeof(entries), "\"\\u0000\"", NULL);
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("disc_id that is only a NUL", s_hostile_doc, len, "disc_id");
    }

    /* --- Invalid UTF-8 ------------------------------------------------------ */
    /* RFC 3629 forbids four-byte UTF-8 lead bytes above 0xF4. */
    {
        static const char *const kBadUtf8[] = {
            "\x80",                    /* lone continuation byte */
            "\xC0\x80",                /* overlong NUL */
            "\xC3",                    /* truncated 2-byte sequence */
            "\xE2\x82",                /* truncated 3-byte sequence */
            "\xED\xA0\x80",            /* UTF-16 surrogate half */
            "\xF0\x9F",                /* 4-byte sequence cut short */
            "\xF5\x80\x80\x80",      /* sequence above Unicode maximum */
            "\xF7\xBF\xBF\xBF",      /* highest forbidden four-byte lead */
            "\xFE\xFF"                 /* not a UTF-8 byte at all */
        };
        size_t bad_count = sizeof(kBadUtf8) / sizeof(kBadUtf8[0]);

        for (size_t i = 0; i < bad_count; i++) {
            char member[64];
            char entries[1024];
            size_t n;

            snprintf(member, sizeof(member), "\"device\": { \"guid\": \"g%s\" }", kBadUtf8[i]);
            len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), member, NULL, NULL, NULL);
            snprintf(label, sizeof(label), "invalid UTF-8 %zu in a guid", i);
            expect_refused(label, s_hostile_doc, len, "UTF-8");

            snprintf(member, sizeof(member),
                     "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"%s\" } ]",
                     kBadUtf8[i]);
            len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, member, NULL);
            snprintf(label, sizeof(label), "invalid UTF-8 %zu in a binding", i);
            expect_refused(label, s_hostile_doc, len, "UTF-8");

            n = (size_t)snprintf(entries, sizeof(entries),
                                 "{ \"disc_id\": \"UCU%s\", \"profile\": %s }",
                                 kBadUtf8[i], kSeedEntryProfile);
            assert(n < sizeof(entries));
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            snprintf(label, sizeof(label), "invalid UTF-8 %zu in a disc_id", i);
            expect_refused(label, s_hostile_doc, len, "UTF-8");
        }

        /* A key position, so the refusal cannot depend on where the bad byte is. */
        {
            const char bad_key[] = "{\"schema_version\":2,\"devi\xFF" "ce\":{\"guid\":\"g\"}}";
            expect_refused("invalid UTF-8 in a key", bad_key, sizeof(bad_key) - 1, "UTF-8");
        }

        /* Valid multi-byte text is data, not an attack: it must load, and it
         * must survive a save/load round trip byte for byte. */
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                         "\"device\": { \"guid\": \"g\","                         "\"name_hint\": \"P\xc3" "\xa4" "d \xf0\x9f\x8e\xae\" }",
                         NULL, NULL, NULL);
        expect_accepted("valid multi-byte name_hint", s_hostile_doc, len, &doc);
        assert(strcmp(doc.global.name_hint, "P\xc3" "\xa4" "d \xf0\x9f\x8e\xae") == 0);
        {
            const char *path = SR_SELFTEST_BUILD_ROOT "/test_hostile_utf8.json";
            char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
            assert(nk_input_profile_file_save(&doc, path, why, sizeof(why)) == NK_OK);
            NkInputProfileFile back;
            assert(nk_input_profile_file_load(&back, path, why, sizeof(why)) == NK_OK);
            assert(strcmp(back.global.name_hint, "P\xc3" "\xa4" "d \xf0\x9f\x8e\xae") == 0);
            remove(path);
        }
    }

    /* --- Reserved Windows device names in disc IDs ------------------------ */
    {
        static const char *const kReserved[] = {
            "NUL", "nul", "NUL.json", "nul.txt", "Nul",
            "CON", "con.json", "PRN", "prn.json", "AUX", "aux.json",
            "COM1", "com1.json", "COM2", "COM3", "COM4", "COM5", "COM6",
            "COM7", "COM8", "COM9", "com9.txt",
            "LPT1", "lpt1.json", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6",
            "LPT7", "LPT8", "LPT9", "lpt9.txt"
        };
        static const char *const kAllowed[] = {
            "COM0", "COM10", "LPT0", "LPT10", "CONSOLE", "NULS", "PRINTER",
            "AUXILIARY", "UCUS98701", "TEST.00001", "T-1234_5"
        };
        size_t n_reserved = sizeof(kReserved) / sizeof(kReserved[0]);
        size_t n_allowed = sizeof(kAllowed) / sizeof(kAllowed[0]);
        char entries[1024];
        char disc[64];

        /* A disc ID names a file under the profile directory, so the Windows
         * device names are refused there exactly as they are on the way in
         * through the API. */
        for (size_t i = 0; i < n_reserved; i++) {
            size_t dlen;
            assert(!nk_input_profile_disc_id_safe(kReserved[i]));
            snprintf(disc, sizeof(disc), "\"%s\"", kReserved[i]);
            (void)render_entry(entries, sizeof(entries), disc, NULL);
            dlen = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            snprintf(label, sizeof(label), "reserved disc_id %s", kReserved[i]);
            expect_refused(label, s_hostile_doc, dlen, "disc_id");
        }

        for (size_t i = 0; i < n_allowed; i++) {
            size_t dlen;
            assert(nk_input_profile_disc_id_safe(kAllowed[i]));
            snprintf(disc, sizeof(disc), "\"%s\"", kAllowed[i]);
            (void)render_entry(entries, sizeof(entries), disc, NULL);
            dlen = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            snprintf(label, sizeof(label), "allowed disc_id %s", kAllowed[i]);
            expect_accepted(label, s_hostile_doc, dlen, &doc);
            assert(doc.title_count == 1);
            assert(strcmp(doc.title_disc_id[0], kAllowed[i]) == 0);
        }

        /* Path-shaped and dot-shaped names never reach the filesystem. Each id
         * is the C string the whitelist sees, and the JSON literal the document
         * carries, so a control character is written escaped rather than raw. */
        static const struct {
            const char *id;
            const char *json;
        } kUnsafeIds[] = {
            { ".", "\".\"" },
            { "..", "\"..\"" },
            { "UCUS98701.", "\"UCUS98701.\"" },
            { "a/b", "\"a/b\"" },
            { "a\\b", "\"a\\\\b\"" },
            { "C:evil", "\"C:evil\"" },
            { "UC US", "\"UC US\"" },
            { "uc\tx", "\"uc\\tx\"" },
            { "UCUS98701..", "\"UCUS98701..\"" },
            { "  ", "\"  \"" },
            { "AUX ", "\"AUX \"" },
            { "%2e%2e", "\"%2e%2e\"" }
        };
        size_t n_unsafe = sizeof(kUnsafeIds) / sizeof(kUnsafeIds[0]);
        for (size_t i = 0; i < n_unsafe; i++) {
            size_t dlen;
            assert(!nk_input_profile_disc_id_safe(kUnsafeIds[i].id));
            (void)render_entry(entries, sizeof(entries), kUnsafeIds[i].json, NULL);
            dlen = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            snprintf(label, sizeof(label), "unsafe disc_id %s", kUnsafeIds[i].id);
            expect_refused(label, s_hostile_doc, dlen, "disc_id");
        }

        /* A disc ID one character too long is refused, not truncated into a
         * different disc's file. */
        {
            char longest[NK_MAX_DISC_ID_LEN + 1];
            memset(longest, 'A', sizeof(longest) - 1);
            longest[sizeof(longest) - 1] = '\0';
            assert(strlen(longest) == NK_MAX_DISC_ID_LEN);
            assert(!nk_input_profile_disc_id_safe(longest));
            snprintf(disc, sizeof(disc), "\"%s\"", longest);
            (void)render_entry(entries, sizeof(entries), disc, NULL);
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            expect_refused("disc_id at the length limit", s_hostile_doc, len, "disc_id");

            longest[NK_MAX_DISC_ID_LEN - 1] = '\0';
            assert(nk_input_profile_disc_id_safe(longest));
            snprintf(disc, sizeof(disc), "\"%s\"", longest);
            (void)render_entry(entries, sizeof(entries), disc, NULL);
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            expect_accepted("disc_id just under the length limit", s_hostile_doc, len, &doc);
        }
    }

    /* --- The per-title table's maximum entry count ------------------------- */
    {
        char entries[NK_INPUT_MAX_PER_TITLE * 512];
        char disc[64];
        size_t used = 0;
        int written;

        /* Exactly the bound: every disc keeps its own mapping. */
        for (int i = 0; i < NK_INPUT_MAX_PER_TITLE; i++) {
            char one[512];
            written = snprintf(one, sizeof(one),
                               "%s{ \"disc_id\": \"TITLE%05d\", \"profile\": %s }",
                               i ? ", " : "", i, kSeedEntryProfile);
            assert(written > 0 && (size_t)written < sizeof(one));
            assert(used + (size_t)written < sizeof(entries));
            memcpy(entries + used, one, (size_t)written);
            used += (size_t)written;
        }
        entries[used] = '\0';
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_accepted("per_title at the maximum entry count", s_hostile_doc, len, &doc);
        assert(doc.title_count == NK_INPUT_MAX_PER_TITLE);
        for (int i = 0; i < NK_INPUT_MAX_PER_TITLE; i++) {
            char want[16];
            const NkInputProfile *effective;
            snprintf(want, sizeof(want), "TITLE%05d", i);
            assert(nk_input_profile_file_find_title(&doc, want) == i);
            effective = nk_input_profile_file_resolve(&doc, want, NULL, 0);
            assert(effective == &doc.title[i]);
        }

        /* One entry past the bound refuses the whole document rather than
         * dropping a disc's mapping without saying so. */
        written = snprintf(entries + used, sizeof(entries) - used,
                           ", { \"disc_id\": \"TITLE99999\", \"profile\": %s }",
                           kSeedEntryProfile);
        assert(written > 0);
        used += (size_t)written;
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("per_title one entry past the bound", s_hostile_doc, len, "more than");

        /* A repeated disc is ambiguous even when the table has room. */
        used = 0;
        entries[0] = '\0';
        for (int i = 0; i < 2; i++) {
            written = snprintf(entries + used, sizeof(entries) - used,
                               "%s{ \"disc_id\": \"TITLE00001\", \"profile\": %s }",
                               i ? ", " : "", kSeedEntryProfile);
            assert(written > 0);
            used += (size_t)written;
        }
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("per_title with a repeated disc", s_hostile_doc, len,
                       "duplicate per_title entry");

        /* Structural damage in the array is refused naming the entry. */
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", "\"UCUS98701\"");
        expect_refused("per_title entry is not an object", s_hostile_doc, len,
                       "per_title entry 0 must be an object");

        {
            int n = snprintf(entries, sizeof(entries), "{ \"profile\": %s }",
                             kSeedEntryProfile);
            assert(n > 0 && (size_t)n < sizeof(entries));
            len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
            expect_refused("per_title entry has no disc_id", s_hostile_doc, len, "disc_id");
        }

        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", "\"not an object\"");
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("per_title profile is a string", s_hostile_doc, len,
                       "missing 'profile' object");

        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", "[]");
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
        expect_refused("per_title profile is an array", s_hostile_doc, len,
                       "missing 'profile' object");

        /* A per-title map is a schema 2 member; a schema 1 file cannot carry one. */
        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", NULL);
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "1", entries);
        expect_refused("per_title in a schema 1 document", s_hostile_doc, len,
                       "cannot carry a per_title map");

        (void)disc;
        len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", "");
        assert(len > 0);
        expect_accepted("empty per_title array", s_hostile_doc, len, &doc);
        assert(doc.title_count == 0);

        {
            int n = snprintf(s_hostile_doc, sizeof(s_hostile_doc),
                             "{\n  \"schema_version\": 2,\n  %s,\n  %s,\n  %s,\n  %s,\n"
                             "  \"per_title\": { \"disc_id\": \"UCUS98701\" }\n}",
                             kSeedDevice, kSeedCalibration, kSeedPspBindings, kSeedNavBindings);
            assert(n > 0 && (size_t)n < sizeof(s_hostile_doc));
            expect_refused("per_title is an object", s_hostile_doc, (size_t)n,
                           "'per_title' must be an array");
        }
    }

    printf("[INPUT_PROFILE_TEST] Subtest 10 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 11: Hostile Files On Disk Fail Closed At The Loader
 * ------------------------------------------------------------------------- */

static void write_bytes(const char *path, const void *data, size_t size) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    if (size > 0) {
        assert(fwrite(data, 1, size, f) == size);
    }
    assert(fclose(f) == 0);
}

/* The loader is the boundary a user's file actually crosses, so every refusal
 * has to name itself there and leave the default mapping behind. */
static void expect_load_refused(const char *label, const char *path,
                                const char *named_error) {
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    NkInputProfileFile doc;

    diag[0] = '\0';
    NkResult res = nk_input_profile_file_load(&doc, path, diag, sizeof(diag));
    if (res == NK_OK || diag[0] == '\0' || (named_error && strstr(diag, named_error) == NULL)) {
        printf("  %s: expected a refusal naming '%s', got res=%d diag='%s'\n",
               label, named_error ? named_error : "(any diagnostic)", (int)res, diag);
        assert(0 && "hostile file was not refused by the loader");
    }
    assert(strcmp(doc.global.guid, "default") == 0);
    assert(doc.global.trigger_threshold == NK_INPUT_DEFAULT_TRIGGER_THRESHOLD);
    assert(doc.title_count == 0);
    assert(nk_input_profile_validate(&doc.global, why, sizeof(why)) == NK_OK);
}

static void test_hostile_profile_file_loader(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 11: hostile files on disk fail closed at the loader...\n");

    const char *path = SR_SELFTEST_BUILD_ROOT "/test_hostile_profile.json";
    char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    NkInputProfileFile doc;
    size_t len;

    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT));

    /* A file that is there but empty is not an empty profile: it is refused. */
    write_bytes(path, "", 0);
    expect_load_refused("empty file", path, "is invalid or exceeds 1 MB");

    /* One byte of a document, and the whole document cut in half. */
    write_bytes(path, "{", 1);
    expect_load_refused("one-byte file", path, NULL);

    {
        char seed[2048];
        char entries[1024];
        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", NULL);
        len = render_per_title_doc(seed, sizeof(seed), "2", entries);

        write_bytes(path, seed, len / 2);
        expect_load_refused("file cut in half", path, NULL);

        /* A file whose last byte is a NUL is truncated garbage, not a document. */
        {
            char with_nul[2100];
            assert(len + 1 < sizeof(with_nul));
            memcpy(with_nul, seed, len);
            with_nul[len] = '\0';
            write_bytes(path, with_nul, len + 1);
            expect_load_refused("file with a NUL after the root", path, "Trailing garbage");
        }

        write_bytes(path, seed, len);
        assert(nk_input_profile_file_load(&doc, path, why, sizeof(why)) == NK_OK);
        assert(doc.title_count == 1);
        assert(strcmp(doc.title_disc_id[0], "UCUS98701") == 0);
    }

    /* The size cap: a whole document padded to exactly 1 MiB loads, and the same
     * document one byte longer is refused for its size before anything is parsed. */
    {
        char entries[1024];
        const size_t cap = (size_t)NK_INPUT_PROFILE_MAX_FILE_BYTES;
        size_t doc_len;
        (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"", NULL);
        doc_len = render_per_title_doc(s_hostile_big, sizeof(s_hostile_big), "2", entries);
        assert(doc_len > 0 && doc_len < cap && cap + 1 <= sizeof(s_hostile_big));
        memset(s_hostile_big + doc_len, '\n', cap + 1 - doc_len);
        write_bytes(path, s_hostile_big, cap);
        if (nk_input_profile_file_load(&doc, path, why, sizeof(why)) != NK_OK) {
            printf("  file of exactly 1 MiB: expected it to load, got diag='%s'\n", why);
            assert(0 && "a document of exactly the size cap was refused");
        }
        assert(doc.title_count == 1);
        assert(strcmp(doc.title_disc_id[0], "UCUS98701") == 0);
        write_bytes(path, s_hostile_big, cap + 1);
        expect_load_refused("file one byte past 1 MiB", path, "exceeds 1 MB");
    }
    remove(path);

    /* A path that is a directory, a path that is empty, and a path that is not
     * there at all: each one refuses itself, none of them reads. */
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT "/test_hostile_dir"));
    expect_load_refused("path is a directory", SR_SELFTEST_BUILD_ROOT "/test_hostile_dir", NULL);
    expect_load_refused("empty path", "", "file path is null or empty");

    {
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        diag[0] = '\0';
        NkResult res = nk_input_profile_file_load(&doc, NULL, diag, sizeof(diag));
        assert(res != NK_OK);
        assert(strstr(diag, "file path is null or empty") != NULL);
        assert(strcmp(doc.global.guid, "default") == 0);
    }

    {
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        diag[0] = '\0';
        NkResult res = nk_input_profile_file_load(&doc, SR_SELFTEST_BUILD_ROOT "/test_hostile_absent.json",
                                                  diag, sizeof(diag));
        assert(res == NK_ERROR_FILE_NOT_FOUND);
        assert(strstr(diag, "not found") != NULL);
        assert(strcmp(doc.global.guid, "default") == 0);
    }

    printf("[INPUT_PROFILE_TEST] Subtest 11 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 12: A Control The Document Names But Never Binds
 * ------------------------------------------------------------------------- */

static void test_unbound_control_fails_closed(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 12: a control named but never bound is refused...\n");

    char label[64];
    char entries[1024];
    size_t len;

    /* An entry that names a control but not what it binds used to load as a
     * control the guest can never press, with no diagnostic at all. The screen
     * shows a mapping, the file has a control, and the only symptom is a game
     * that looks frozen. Each shape below used to load; each now fails closed
     * naming the binding that is missing. */
    static const struct {
        const char *bindings;
        const char *named_error;
    } kUnbound[] = {
        { "\"psp_bindings\": [ { \"control\": \"cross\" } ]",
          "neither 'primary' nor 'secondary'" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"prmary\": \"south\" } ]",
          "neither 'primary' nor 'secondary'" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"PRIMARY\": \"south\" } ]",
          "neither 'primary' nor 'secondary'" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"\" } ]",
          "empty string" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"\\u0000south\" } ]",
          "empty string" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"secondary\": \"\" } ]",
          "empty string" },
        { "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": null } ]",
          "must be string" },
        { "\"psp_bindings\": \"south\"",
          "missing 'psp_bindings' array" }
    };
    size_t cases = sizeof(kUnbound) / sizeof(kUnbound[0]);
    for (size_t i = 0; i < cases; i++) {
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         kUnbound[i].bindings, NULL);
        snprintf(label, sizeof(label), "unbound control %zu", i);
        expect_refused(label, s_hostile_doc, len, kUnbound[i].named_error);
    }

    /* The same rule for a navigation action. */
    len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL, NULL,
                     "\"navigation_bindings\": [ { \"action\": \"confirm\" } ]");
    expect_refused("navigation action named but never bound", s_hostile_doc, len,
                   "neither 'primary' nor 'secondary'");

    /* An unbound control inside a per-title entry refuses the whole document,
     * so no disc is left half-mapped. */
    (void)render_entry(entries, sizeof(entries), "\"UCUS98701\"",
                       "{ \"device\": { \"guid\": \"g\" },"
                       " \"calibration\": { \"trigger_threshold\": 8192,"
                       " \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },"
                       " \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 } },"
                       " \"psp_bindings\": [ { \"control\": \"cross\" } ],"
                       " \"navigation_bindings\": [] }");
    len = render_per_title_doc(s_hostile_doc, sizeof(s_hostile_doc), "2", entries);
    expect_refused("unbound control in a per-title entry", s_hostile_doc, len,
                   "per-title mapping for 'UCUS98701'");

    /* "none" is how a control is deliberately left unbound, and it still
     * loads: the document says so instead of leaving it to be guessed. */
    {
        NkInputProfileFile doc;
        char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"none\" } ]",
                         NULL);
        expect_accepted("explicitly unbound control", s_hostile_doc, len, &doc);
        assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_NONE);
        assert(nk_input_profile_validate(&doc.global, why, sizeof(why)) == NK_OK);

        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                         "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\","
                         " \"secondary\": \"none\" } ]", NULL);
        expect_accepted("unbound secondary binding", s_hostile_doc, len, &doc);
        assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);
        assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].secondary.type == NK_BINDING_NONE);
    }

    /* An out-of-range host index in a mapping cannot be written in JSON, but a
     * caller can hand one to the validator (a capture, a future writer, a
     * document round-tripped through memory). It has to be refused naming the
     * field, never indexed with: the conflict pass used to report it as a
     * conflict between two names it did not have. */
    {
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        NkInputProfile prof;
        struct {
            int button;
            int axis;
            NkBindingSourceType type;
            const char *named_error;
        } kBad[] = {
            { NK_HOST_BUTTON_COUNT, 0, NK_BINDING_HOST_BUTTON, "host button index" },
            { -1, 0, NK_BINDING_HOST_BUTTON, "host button index" },
            { 0, NK_HOST_AXIS_COUNT, NK_BINDING_HOST_TRIGGER, "host axis index" },
            { 0, -1, NK_BINDING_HOST_TRIGGER, "host axis index" },
            { 0, 999, NK_BINDING_HOST_AXIS_POS, "host axis index" },
            { 0, 999, NK_BINDING_HOST_AXIS_NEG, "host axis index" }
        };
        size_t n_bad = sizeof(kBad) / sizeof(kBad[0]);

        for (size_t i = 0; i < n_bad; i++) {
            diag[0] = '\0';
            nk_input_profile_init_default(&prof);
            prof.psp_buttons[NK_PSP_BTN_CROSS].primary.type = kBad[i].type;
            prof.psp_buttons[NK_PSP_BTN_CROSS].primary.index =
                kBad[i].button ? kBad[i].button : kBad[i].axis;
            assert(nk_input_profile_validate(&prof, diag, sizeof(diag)) != NK_OK);
            snprintf(label, sizeof(label), "out-of-range index %zu", i);
            if (strstr(diag, "out of range") == NULL ||
                strstr(diag, kBad[i].named_error) == NULL) {
                printf("  %s: diagnostic '%s' does not name the field\n", label, diag);
                assert(0 && "out-of-range binding index was not named");
            }

            /* The same index on a navigation binding. */
            diag[0] = '\0';
            nk_input_profile_init_default(&prof);
            prof.nav_bindings[NK_NAV_ACTION_CONFIRM].secondary.type = kBad[i].type;
            prof.nav_bindings[NK_NAV_ACTION_CONFIRM].secondary.index =
                kBad[i].button ? kBad[i].button : kBad[i].axis;
            assert(nk_input_profile_validate(&prof, diag, sizeof(diag)) != NK_OK);
            assert(strstr(diag, "out of range") != NULL);
        }

        /* A null profile is a caller's error, named rather than read. */
        diag[0] = '\0';
        assert(nk_input_profile_validate(NULL, diag, sizeof(diag)) != NK_OK);
        assert(strstr(diag, "null") != NULL);

        /* An out-of-range mapping is refused on the way into a document too. */
        {
            NkInputProfileFile target;
            nk_input_profile_file_init_default(&target);
            nk_input_profile_init_default(&prof);
            prof.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_COUNT;
            diag[0] = '\0';
            assert(nk_input_profile_file_set_title(&target, "UCUS98701", &prof,
                                                   diag, sizeof(diag)) != NK_OK);
            assert(strstr(diag, "out of range") != NULL);
            assert(target.title_count == 0);

            /* And the document the player is editing keeps its entries. */
        }
    }

    printf("[INPUT_PROFILE_TEST] Subtest 12 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 13: Direct nk_psp_button_bitmask Mapping and Bounds Checking
 * ------------------------------------------------------------------------- */

static void test_psp_button_bitmask(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 13: Direct nk_psp_button_bitmask mapping and bounds checking...\n");

    /* Valid button mappings matching NK_PSP_BTN_*_BIT constants */
    static const struct {
        NkPspButton btn;
        uint32_t expected_mask;
    } kExpectedMasks[] = {
        { NK_PSP_BTN_SELECT,   NK_PSP_BTN_SELECT_BIT },
        { NK_PSP_BTN_START,    NK_PSP_BTN_START_BIT },
        { NK_PSP_BTN_UP,       NK_PSP_BTN_UP_BIT },
        { NK_PSP_BTN_RIGHT,    NK_PSP_BTN_RIGHT_BIT },
        { NK_PSP_BTN_DOWN,     NK_PSP_BTN_DOWN_BIT },
        { NK_PSP_BTN_LEFT,     NK_PSP_BTN_LEFT_BIT },
        { NK_PSP_BTN_LTRIGGER, NK_PSP_BTN_LTRIGGER_BIT },
        { NK_PSP_BTN_RTRIGGER, NK_PSP_BTN_RTRIGGER_BIT },
        { NK_PSP_BTN_TRIANGLE, NK_PSP_BTN_TRIANGLE_BIT },
        { NK_PSP_BTN_CIRCLE,   NK_PSP_BTN_CIRCLE_BIT },
        { NK_PSP_BTN_CROSS,    NK_PSP_BTN_CROSS_BIT },
        { NK_PSP_BTN_SQUARE,   NK_PSP_BTN_SQUARE_BIT },
        { NK_PSP_BTN_HOME,     NK_PSP_BTN_HOME_BIT },
        { NK_PSP_BTN_HOLD,     NK_PSP_BTN_HOLD_BIT }
    };

    size_t count = sizeof(kExpectedMasks) / sizeof(kExpectedMasks[0]);
    assert(count == NK_PSP_BTN_COUNT);

    for (size_t i = 0; i < count; i++) {
        uint32_t mask = nk_psp_button_bitmask(kExpectedMasks[i].btn);
        assert(mask == kExpectedMasks[i].expected_mask);
        assert(mask != 0);
    }

    /* Invalid / Out-of-bounds button inputs must fail closed (return 0) */
    assert(nk_psp_button_bitmask((NkPspButton)-1) == 0);
    assert(nk_psp_button_bitmask((NkPspButton)-100) == 0);
    assert(nk_psp_button_bitmask((NkPspButton)NK_PSP_BTN_COUNT) == 0);
    assert(nk_psp_button_bitmask((NkPspButton)(NK_PSP_BTN_COUNT + 1)) == 0);
    assert(nk_psp_button_bitmask((NkPspButton)1000) == 0);

    printf("[INPUT_PROFILE_TEST] Subtest 13 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 14: Overlay input gate (#1159). The claim hides everything; a button
 * or stick held when it ends stays hidden until let go.
 * -------------------------------------------------------------------------- */

static void gate_sample(NkInputGate *gate, uint32_t held, uint32_t pressed, uint8_t lx, uint8_t ly,
                        uint32_t *out_held, uint32_t *out_pressed, uint8_t *out_lx, uint8_t *out_ly) {
    *out_held = held;
    *out_pressed = pressed;
    *out_lx = lx;
    *out_ly = ly;
    nk_input_gate_apply(gate, out_held, out_pressed, out_lx, out_ly);
}

static void test_overlay_input_gate(void) {
    printf("[INPUT_PROFILE_TEST] Running Subtest 14: Overlay input gate...\n");
    const uint32_t cross = NK_PSP_BTN_CROSS_BIT;
    const uint32_t tri = NK_PSP_BTN_TRIANGLE_BIT;
    const uint32_t start = NK_PSP_BTN_START_BIT;
    NkInputGate gate;
    uint32_t held, pressed;
    uint8_t lx, ly;

    /* Unclaimed and nothing hidden: the sample passes unchanged. */
    nk_input_gate_init(&gate);
    gate_sample(&gate, cross | start, start, 200, 40, &held, &pressed, &lx, &ly);
    assert(held == (cross | start) && pressed == start && lx == 200 && ly == 40);

    /* Claimed: every button reads released and the stick centred. */
    nk_input_gate_claim(&gate);
    gate_sample(&gate, cross | start, start, 255, 0, &held, &pressed, &lx, &ly);
    assert(held == 0u && pressed == 0u && lx == 128 && ly == 128);

    /* Cross and the stick are held when the claim ends: both stay hidden while held. */
    nk_input_gate_release(&gate, cross, 255, 128);
    for (int i = 0; i < 3; i++) {
        gate_sample(&gate, cross, 0u, 255, 128, &held, &pressed, &lx, &ly);
        assert(held == 0u && pressed == 0u && lx == 128 && ly == 128);
    }
    /* A button pressed after the claim shows at once, beside the hidden one. */
    gate_sample(&gate, cross | tri, tri, 255, 128, &held, &pressed, &lx, &ly);
    assert(held == tri && pressed == tri);
    /* Moving the stick without passing the centre keeps it hidden; the centre shows it again. */
    gate_sample(&gate, cross | tri, 0u, 0, 128, &held, &pressed, &lx, &ly);
    assert(held == tri && lx == 128 && ly == 128);
    gate_sample(&gate, cross | tri, 0u, 128, 128, &held, &pressed, &lx, &ly);
    assert(lx == 128 && ly == 128);
    gate_sample(&gate, cross | tri, 0u, 0, 255, &held, &pressed, &lx, &ly);
    assert(lx == 0 && ly == 255);
    /* Cross released: nothing changes for the game, it never saw it down. */
    gate_sample(&gate, tri, 0u, 128, 128, &held, &pressed, &lx, &ly);
    assert(held == tri && pressed == 0u);
    /* Pressed again: now it is a fresh press the game sees. */
    gate_sample(&gate, cross | tri, cross, 128, 128, &held, &pressed, &lx, &ly);
    assert(held == (cross | tri) && pressed == cross);

    /* A release and a press between two samples: the held state never dropped, but the
       press event the host saw after the claim proves the button went up and down. */
    nk_input_gate_claim(&gate);
    nk_input_gate_release(&gate, cross, 128, 128);
    gate_sample(&gate, cross, 0u, 128, 128, &held, &pressed, &lx, &ly);
    assert(held == 0u);
    gate_sample(&gate, cross, cross, 128, 128, &held, &pressed, &lx, &ly);
    assert(held == cross && pressed == cross);

    /* Nothing held when the claim ends: nothing is hidden. */
    nk_input_gate_claim(&gate);
    nk_input_gate_release(&gate, 0u, 128, 128);
    gate_sample(&gate, cross, cross, 10, 20, &held, &pressed, &lx, &ly);
    assert(held == cross && pressed == cross && lx == 10 && ly == 20);

    /* A release without a claim changes nothing. */
    nk_input_gate_init(&gate);
    nk_input_gate_release(&gate, cross, 255, 255);
    gate_sample(&gate, cross, 0u, 255, 255, &held, &pressed, &lx, &ly);
    assert(held == cross && lx == 255 && ly == 255);

    /* The resume sequence end to end (P8): Cross held through the pause, the press that
       chose RESUME, and every sample after it. The game first sees Cross on the sample
       after it was released and pressed again, never before. */
    {
        static const struct { uint32_t held, pressed; } host[] = {
            { cross, cross },  /* pressed before the pause opens */
            { cross, 0u },     /* overlay open: claimed */
            { cross, 0u },     /* overlay open: claimed */
            { cross, 0u },     /* resumed, still held */
            { cross, 0u },
            { 0u, 0u },        /* released */
            { 0u, 0u },
            { cross, cross },  /* pressed again */
        };
        int first_seen = -1;
        nk_input_gate_init(&gate);
        for (int i = 0; i < (int)(sizeof(host) / sizeof(host[0])); i++) {
            if (i == 1) nk_input_gate_claim(&gate);
            if (i == 3) nk_input_gate_release(&gate, host[i].held, 128, 128);
            gate_sample(&gate, host[i].held, host[i].pressed, 128, 128, &held, &pressed, &lx, &ly);
            if (i == 0) {
                assert(held == cross);
                continue;
            }
            if (first_seen < 0 && (held & cross)) first_seen = i;
        }
        assert(first_seen == 7);
    }

    /* NULL pointers are ignored. */
    nk_input_gate_init(NULL);
    nk_input_gate_claim(NULL);
    nk_input_gate_release(NULL, cross, 0, 0);
    nk_input_gate_apply(NULL, &held, &pressed, &lx, &ly);
    nk_input_gate_init(&gate);
    nk_input_gate_apply(&gate, NULL, NULL, NULL, NULL);

    printf("[INPUT_PROFILE_TEST] Subtest 14 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 15: Keyboard Bindings (schema 3, #1299)
 * -------------------------------------------------------------------------- */

/* A mapping document at `version` whose global mapping carries `extra` members. */
static void keyboard_doc(char *out, size_t out_sz, int version, const char *extra) {
    snprintf(out, out_sz,
             "{\n"
             "  \"schema_version\": %d,\n"
             "  \"device\": { \"guid\": \"kb\", \"name_hint\": \"Keyboard Test\" },\n"
             "  \"calibration\": {\n"
             "    \"trigger_threshold\": 8192,\n"
             "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
             "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
             "  },\n"
             "  \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
             "  \"navigation_bindings\": []%s%s\n"
             "}",
             version, extra[0] ? ",\n  " : "", extra);
}

static void keyboard_refused(const char *extra, const char *fragment) {
    char json[2048];
    char diag[256];
    NkInputProfileFile doc;
    keyboard_doc(json, sizeof(json), 3, extra);
    if (nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK ||
        strstr(diag, fragment) == NULL) {
        printf("[INPUT_PROFILE_TEST] keyboard case not refused as expected: %s\n  diag: %s\n",
               extra, diag);
        assert(0);
    }
    /* A refused document leaves the default keys, never a partial set. */
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("x"));
    assert(strcmp(doc.global.guid, "default") == 0);
}

static void test_keyboard_bindings(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 15: keyboard bindings round trip and fail closed...\n");

    /* Defaults equal the map the runtime hard-coded before schema 3
     * (src/rt/gui.c read_keys). */
    static const struct {
        const char *key;
        uint32_t bit;
    } kDefaultKeys[] = {
        { "return", NK_PSP_BTN_START_BIT },    { "lshift", NK_PSP_BTN_SELECT_BIT },
        { "rshift", NK_PSP_BTN_SELECT_BIT },   { "x", NK_PSP_BTN_CROSS_BIT },
        { "z", NK_PSP_BTN_CIRCLE_BIT },        { "a", NK_PSP_BTN_SQUARE_BIT },
        { "s", NK_PSP_BTN_TRIANGLE_BIT },      { "q", NK_PSP_BTN_LTRIGGER_BIT },
        { "w", NK_PSP_BTN_RTRIGGER_BIT },      { "up", NK_PSP_BTN_UP_BIT },
        { "down", NK_PSP_BTN_DOWN_BIT },       { "left", NK_PSP_BTN_LEFT_BIT },
        { "right", NK_PSP_BTN_RIGHT_BIT },
    };
    NkInputProfile def;
    nk_input_profile_init_default(&def);
    assert(nk_input_profile_validate(&def, NULL, 0) == NK_OK);
    uint32_t all_default_bits = 0;
    for (size_t i = 0; i < sizeof(kDefaultKeys) / sizeof(kDefaultKeys[0]); i++) {
        int key = nk_host_key_from_name(kDefaultKeys[i].key);
        assert(key != NK_HOST_KEY_NONE);
        assert(strcmp(nk_host_key_name(key), kDefaultKeys[i].key) == 0);
        bool down[NK_HOST_KEY_LIMIT] = {false};
        down[key] = true;
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_LIMIT) == kDefaultKeys[i].bit);
        assert(nk_input_profile_key_buttons(&def, key) == kDefaultKeys[i].bit);
        all_default_bits |= kDefaultKeys[i].bit;
    }
    /* HOME and HOLD have no default key; nothing else is bound. */
    assert(def.psp_keys[NK_PSP_BTN_HOME].primary == NK_HOST_KEY_NONE);
    assert(def.psp_keys[NK_PSP_BTN_HOLD].primary == NK_HOST_KEY_NONE);
    {
        bool down[NK_HOST_KEY_LIMIT];
        for (int k = 0; k < NK_HOST_KEY_LIMIT; k++) down[k] = true;
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_LIMIT) == all_default_bits);
        assert(nk_input_profile_key_buttons(&def, nk_host_key_from_name("c")) == 0);
    }
    /* Escape and the function keys are the runtime's own and cannot be named. */
    assert(nk_host_key_from_name("escape") == NK_HOST_KEY_NONE);
    assert(nk_host_key_from_name("f1") == NK_HOST_KEY_NONE);
    assert(nk_host_key_name(41) == NULL);

    /* Round trip: a remapped, a two-key and a newly bound control survive save and load. */
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/test_keyboard_profile.json";
    char diag[256];
    NkInputProfile original;
    nk_input_profile_init_default(&original);
    original.psp_keys[NK_PSP_BTN_CROSS].primary = nk_host_key_from_name("c");
    original.psp_keys[NK_PSP_BTN_CROSS].secondary = nk_host_key_from_name("kp_2");
    original.psp_keys[NK_PSP_BTN_SELECT].primary = NK_HOST_KEY_NONE;
    original.psp_keys[NK_PSP_BTN_HOME].primary = nk_host_key_from_name("h");
    assert(nk_input_profile_save(&original, file_path, diag, sizeof(diag)) == NK_OK);

    FILE *f = fopen(file_path, "rb");
    assert(f != NULL);
    char readback[16384];
    size_t rb = fread(readback, 1, sizeof(readback) - 1, f);
    fclose(f);
    readback[rb] = '\0';
    assert(strstr(readback, "\"schema_version\": 6") != NULL);
    assert(strstr(readback, "\"keyboard_bindings\"") != NULL);
    assert(strstr(readback, "\"kp_2\"") != NULL);

    NkInputProfile loaded;
    assert(nk_input_profile_load(&loaded, file_path, diag, sizeof(diag)) == NK_OK);
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        assert(loaded.psp_keys[i].primary == original.psp_keys[i].primary);
        assert(loaded.psp_keys[i].secondary == original.psp_keys[i].secondary);
    }
    {
        bool down[NK_HOST_KEY_LIMIT] = {false};
        down[nk_host_key_from_name("c")] = true;
        assert(nk_input_profile_eval_keys(&loaded, down, NK_HOST_KEY_LIMIT) == NK_PSP_BTN_CROSS_BIT);
        down[nk_host_key_from_name("c")] = false;
        down[nk_host_key_from_name("x")] = true;
        assert(nk_input_profile_eval_keys(&loaded, down, NK_HOST_KEY_LIMIT) == 0);
        assert(nk_input_profile_key_buttons(&loaded, nk_host_key_from_name("h")) == NK_PSP_BTN_HOME_BIT);
        assert(nk_input_profile_key_buttons(&loaded, nk_host_key_from_name("rshift")) ==
               NK_PSP_BTN_SELECT_BIT);
        assert(nk_input_profile_key_buttons(&loaded, nk_host_key_from_name("lshift")) == 0);
    }

    /* A per-title entry carries its own keys through the whole-document path. */
    NkInputProfileFile doc;
    nk_input_profile_file_init_default(&doc);
    NkInputProfile title_map;
    nk_input_profile_init_default(&title_map);
    title_map.psp_keys[NK_PSP_BTN_CIRCLE].primary = nk_host_key_from_name("space");
    assert(nk_input_profile_file_set_title(&doc, "UCUS98701", &title_map, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_save(&doc, file_path, diag, sizeof(diag)) == NK_OK);
    NkInputProfileFile reloaded;
    assert(nk_input_profile_file_load(&reloaded, file_path, diag, sizeof(diag)) == NK_OK);
    assert(reloaded.title_count == 1);
    assert(reloaded.title[0].psp_keys[NK_PSP_BTN_CIRCLE].primary == nk_host_key_from_name("space"));
    assert(reloaded.global.psp_keys[NK_PSP_BTN_CIRCLE].primary == nk_host_key_from_name("z"));
    remove(file_path);

    /* Compatibility: a schema 2 document without keyboard_bindings loads with the
     * default keys, and so does one that keeps its per_title map. */
    char json[2048];
    keyboard_doc(json, sizeof(json), 2, "");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_BUTTON_SOUTH);
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        assert(doc.global.psp_keys[i].primary == def.psp_keys[i].primary);
        assert(doc.global.psp_keys[i].secondary == def.psp_keys[i].secondary);
    }
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);
    keyboard_doc(json, sizeof(json), 2, "\"per_title\": []");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK);
    keyboard_doc(json, sizeof(json), 1, "");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK);
    assert(doc.global.psp_keys[NK_PSP_BTN_START].primary == nk_host_key_from_name("return"));

    /* keyboard_bindings cannot be smuggled into an older schema, where a build that
     * predates them would ignore them without a word. */
    keyboard_doc(json, sizeof(json), 2,
                 "\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" } ]");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "cannot carry keyboard_bindings") != NULL);
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("x"));

    /* A schema 3 list replaces the defaults: a control it does not name is unbound. */
    keyboard_doc(json, sizeof(json), 3,
                 "\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\", "
                 "\"secondary\": \"none\" } ]");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK);
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("c"));
    assert(doc.global.psp_keys[NK_PSP_BTN_START].primary == NK_HOST_KEY_NONE);

    /* Fail closed on every malformed keyboard entry. */
    keyboard_refused("\"keyboard_bindings\": {}", "must be an array");
    keyboard_refused("\"keyboard_bindings\": [ \"cross\" ]", "must be an object");
    keyboard_refused("\"keyboard_bindings\": [ { \"primary\": \"c\" } ]", "missing 'control'");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"analog\", \"primary\": \"c\" } ]",
                     "unknown PSP control 'analog'");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" }, "
                     "{ \"control\": \"cross\", \"primary\": \"v\" } ]",
                     "duplicate keyboard binding for control 'cross'");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\" } ]",
                     "names neither 'primary' nor 'secondary'");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"\" } ]",
                     "empty string");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": 27 } ]",
                     "must be a string");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"escape\" } ]",
                     "unknown host key 'escape'");
    keyboard_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" }, "
                     "{ \"control\": \"circle\", \"secondary\": \"c\" } ]",
                     "conflicting keyboard binding: host key 'c' is bound to both 'circle' and 'cross'");

    /* validate refuses a key code outside the table and a shared key, so neither a caller
     * nor a save can write one. */
    NkInputProfile bad;
    nk_input_profile_init_default(&bad);
    bad.psp_keys[NK_PSP_BTN_HOLD].primary = 41; /* Escape */
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "not a bindable key") != NULL);
    bad.psp_keys[NK_PSP_BTN_HOLD].primary = NK_HOST_KEY_LIMIT;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    bad.psp_keys[NK_PSP_BTN_HOLD].primary = -1;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    bad.psp_keys[NK_PSP_BTN_HOLD].primary = nk_host_key_from_name("x");
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "conflicting keyboard binding") != NULL);
    assert(nk_input_profile_save(&bad, file_path, diag, sizeof(diag)) != NK_OK);
    assert(!nk_platform_file_exists(file_path));
    /* The same key in both slots of one control is not a conflict. */
    bad.psp_keys[NK_PSP_BTN_HOLD].primary = NK_HOST_KEY_NONE;
    bad.psp_keys[NK_PSP_BTN_CROSS].secondary = nk_host_key_from_name("x");
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) == NK_OK);

    printf("[INPUT_PROFILE_TEST] Subtest 15 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Subtest 16: Analog stick keys (schema 4, #1299)
 * -------------------------------------------------------------------------- */

static bool stick_diag_has(const char *diag, const char *fragment) {
    if (strstr(diag, fragment) != NULL) return true;
    printf("[INPUT_PROFILE_TEST] stick case: expected '%s' in diag: %s\n", fragment, diag);
    return false;
}

/* A schema 4 document must parse, then its mapping must validate. */
static void stick_doc_parse_ok(const char *extra, NkInputProfileFile *doc, int version) {
    char json[4096];
    char diag[256];
    keyboard_doc(json, sizeof(json), version, extra);
    if (nk_input_profile_file_parse_json(doc, json, strlen(json), diag, sizeof(diag)) != NK_OK) {
        printf("[INPUT_PROFILE_TEST] stick doc refused: %s\n  diag: %s\n", extra, diag);
        assert(0);
    }
    assert(nk_input_profile_validate(&doc->global, diag, sizeof(diag)) == NK_OK);
}

static void stick_doc_refused(const char *extra, int version, const char *fragment) {
    char json[4096];
    char diag[256];
    NkInputProfileFile doc;
    keyboard_doc(json, sizeof(json), version, extra);
    NkResult res = nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag));
    if (res == NK_OK || !stick_diag_has(diag, fragment)) {
        printf("[INPUT_PROFILE_TEST] stick case not refused as expected: %s\n  diag: %s\n",
               extra, diag);
        assert(0);
    }
    /* A refused document leaves the safe defaults, never a partial set. */
    NkInputProfile def;
    nk_input_profile_init_default(&def);
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);
    assert(memcmp(doc.global.psp_keys, def.psp_keys, sizeof(def.psp_keys)) == 0);
    assert(strcmp(doc.global.guid, "default") == 0);
}

static void test_stick_keys(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 16: analog stick keys (names, defaults, JSON, migration, "
           "validation, evaluation)...\n");
    char diag[256];
    char json[4096];
    NkInputProfileFile doc;
    NkInputProfile def;
    nk_input_profile_init_default(&def);

    /* The schema this adds, and the version it first appears in. */
    assert(NK_INPUT_PROFILE_SCHEMA_VERSION == 8);
    assert(NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION == 4);
    assert(def.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);

    /* Names: stable, case-insensitive, distinct from the button names. */
    static const char *const kDirNames[NK_PSP_STICK_DIR_COUNT] = {
        "stick_up", "stick_down", "stick_left", "stick_right"
    };
    assert(NK_PSP_STICK_DIR_COUNT == 4);
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        assert(strcmp(nk_psp_stick_dir_name((NkPspStickDir)d), kDirNames[d]) == 0);
        assert(nk_psp_stick_dir_from_name(kDirNames[d]) == (NkPspStickDir)d);
        assert(nk_psp_button_from_name(kDirNames[d]) == (NkPspButton)-1);
    }
    assert(nk_psp_stick_dir_from_name("STICK_Right") == NK_PSP_STICK_RIGHT);
    assert(nk_psp_stick_dir_from_name("up") == (NkPspStickDir)-1);
    assert(nk_psp_stick_dir_from_name("stick_") == (NkPspStickDir)-1);
    assert(nk_psp_stick_dir_from_name("") == (NkPspStickDir)-1);
    assert(nk_psp_stick_dir_from_name(NULL) == (NkPspStickDir)-1);
    assert(strcmp(nk_psp_stick_dir_name(NK_PSP_STICK_DIR_COUNT), "unknown") == 0);
    assert(strcmp(nk_psp_stick_dir_name((NkPspStickDir)-1), "unknown") == 0);

    /* Defaults: I up, K down, J left, L right; they validate and collide with no button key. */
    assert(def.stick_keys[NK_PSP_STICK_UP].primary == nk_host_key_from_name("i"));
    assert(def.stick_keys[NK_PSP_STICK_DOWN].primary == nk_host_key_from_name("k"));
    assert(def.stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("j"));
    assert(def.stick_keys[NK_PSP_STICK_RIGHT].primary == nk_host_key_from_name("l"));
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        assert(def.stick_keys[d].primary != NK_HOST_KEY_NONE);
        assert(def.stick_keys[d].secondary == NK_HOST_KEY_NONE);
        assert(nk_input_profile_key_buttons(&def, def.stick_keys[d].primary) == 0);
    }
    assert(nk_input_profile_validate(&def, diag, sizeof(diag)) == NK_OK);
    {
        /* Stick keys are not buttons: holding them presses nothing. */
        bool down[NK_HOST_KEY_LIMIT] = {false};
        for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) down[def.stick_keys[d].primary] = true;
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_LIMIT) == 0);
    }

    /* Round trip: rebound, two-key and unbound stick directions survive save and load, in
     * the global mapping and in a per-title entry, and the file lists the 14 buttons then
     * the 4 stick directions. */
    const char *file_path = SR_SELFTEST_BUILD_ROOT "/test_stick_profile.json";
    NkInputProfile original;
    nk_input_profile_init_default(&original);
    original.stick_keys[NK_PSP_STICK_UP].primary = nk_host_key_from_name("kp_8");
    original.stick_keys[NK_PSP_STICK_UP].secondary = nk_host_key_from_name("t");
    original.stick_keys[NK_PSP_STICK_DOWN].primary = NK_HOST_KEY_NONE;
    original.stick_keys[NK_PSP_STICK_LEFT].primary = nk_host_key_from_name("f");
    original.stick_keys[NK_PSP_STICK_RIGHT].primary = nk_host_key_from_name("h");
    original.stick_keys[NK_PSP_STICK_RIGHT].secondary = nk_host_key_from_name("kp_6");
    assert(nk_input_profile_validate(&original, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_save(&original, file_path, diag, sizeof(diag)) == NK_OK);

    FILE *f = fopen(file_path, "rb");
    assert(f != NULL);
    static char readback[32768];
    size_t rb = fread(readback, 1, sizeof(readback) - 1, f);
    fclose(f);
    readback[rb] = '\0';
    assert(strstr(readback, "\"schema_version\": 6") != NULL);
    {
        /* psp_bindings also names "hold", so look from the keyboard list on. */
        const char *kb = strstr(readback, "\"keyboard_bindings\"");
        assert(kb != NULL);
        const char *hold = strstr(kb, "\"control\": \"hold\"");
        const char *up = strstr(kb, "\"control\": \"stick_up\"");
        const char *down = strstr(kb, "\"control\": \"stick_down\"");
        const char *left = strstr(kb, "\"control\": \"stick_left\"");
        const char *right = strstr(kb, "\"control\": \"stick_right\"");
        assert(hold && up && down && left && right);
        assert(hold < up && up < down && down < left && left < right);
        /* An unbound direction is written as "none", not left out. */
        const char *none = strstr(down, "\"primary\": \"none\"");
        assert(none != NULL && none < left);
        assert(strstr(up, "\"secondary\": \"t\"") != NULL);
    }
    NkInputProfile loaded;
    assert(nk_input_profile_load(&loaded, file_path, diag, sizeof(diag)) == NK_OK);
    assert(memcmp(loaded.stick_keys, original.stick_keys, sizeof(original.stick_keys)) == 0);
    assert(memcmp(loaded.psp_keys, original.psp_keys, sizeof(original.psp_keys)) == 0);
    {
        bool down[NK_HOST_KEY_LIMIT] = {false};
        uint8_t lx = 77, ly = 78;
        down[nk_host_key_from_name("t")] = true; /* the secondary key of stick_up */
        down[nk_host_key_from_name("kp_6")] = true;
        assert(nk_input_profile_eval_key_analog(&loaded, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 255 && ly == 0);
        /* The unbound direction and the old default key do nothing. */
        memset(down, 0, sizeof(down));
        down[nk_host_key_from_name("k")] = true;
        down[nk_host_key_from_name("j")] = true;
        lx = 77; ly = 78;
        assert(!nk_input_profile_eval_key_analog(&loaded, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 77 && ly == 78);
    }

    NkInputProfile title_map;
    nk_input_profile_init_default(&title_map);
    title_map.stick_keys[NK_PSP_STICK_LEFT].primary = nk_host_key_from_name("v");
    nk_input_profile_file_init_default(&doc);
    assert(nk_input_profile_file_set_title(&doc, "UCUS98701", &title_map, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_save(&doc, file_path, diag, sizeof(diag)) == NK_OK);
    NkInputProfileFile reloaded;
    assert(nk_input_profile_file_load(&reloaded, file_path, diag, sizeof(diag)) == NK_OK);
    assert(reloaded.title_count == 1);
    assert(reloaded.title[0].stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("v"));
    assert(reloaded.global.stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("j"));
    remove(file_path);

    /* set_title refuses a mapping whose stick key duplicates a button key. */
    {
        NkInputProfile clash = def;
        clash.stick_keys[NK_PSP_STICK_UP].primary = nk_host_key_from_name("z");
        nk_input_profile_file_init_default(&doc);
        assert(nk_input_profile_file_set_title(&doc, "TEST00005", &clash, diag, sizeof(diag)) != NK_OK);
        assert(stick_diag_has(diag, "'z' is bound to both 'circle' and 'stick_up'"));
        assert(doc.title_count == 0);
    }

    /* Schema 4: a keyboard_bindings list replaces the defaults, so a direction it does not
     * name is unbound; with no list at all, buttons and stick keep their default keys. */
    stick_doc_parse_ok("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" } ]",
                       &doc, 4);
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("c"));
    assert(doc.global.psp_keys[NK_PSP_BTN_START].primary == NK_HOST_KEY_NONE);
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        assert(doc.global.stick_keys[d].primary == NK_HOST_KEY_NONE);
        assert(doc.global.stick_keys[d].secondary == NK_HOST_KEY_NONE);
    }
    stick_doc_parse_ok("\"keyboard_bindings\": [ { \"control\": \"STICK_LEFT\", \"primary\": \"a\", "
                       "\"secondary\": \"kp_4\" }, { \"control\": \"stick_up\", \"primary\": \"none\", "
                       "\"secondary\": \"y\" } ]", &doc, 4);
    assert(doc.global.stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("a"));
    assert(doc.global.stick_keys[NK_PSP_STICK_LEFT].secondary == nk_host_key_from_name("kp_4"));
    assert(doc.global.stick_keys[NK_PSP_STICK_UP].primary == NK_HOST_KEY_NONE);
    assert(doc.global.stick_keys[NK_PSP_STICK_UP].secondary == nk_host_key_from_name("y"));
    assert(doc.global.stick_keys[NK_PSP_STICK_DOWN].primary == NK_HOST_KEY_NONE);
    assert(doc.global.stick_keys[NK_PSP_STICK_RIGHT].primary == NK_HOST_KEY_NONE);
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == NK_HOST_KEY_NONE);
    stick_doc_parse_ok("", &doc, 4);
    assert(memcmp(doc.global.psp_keys, def.psp_keys, sizeof(def.psp_keys)) == 0);
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);

    /* A schema 3 document cannot carry a stick entry: an older build would ignore it. */
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\", \"primary\": \"i\" } ]",
                      3, "schema_version 3 cannot carry stick keys (introduced in 4)");
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" }, "
                      "{ \"control\": \"stick_right\", \"primary\": \"none\" } ]",
                      3, "cannot carry stick keys");
    /* ... and a schema 2 document cannot carry any keyboard list. */
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\", \"primary\": \"i\" } ]",
                      2, "cannot carry keyboard_bindings");
    /* ... nor can one name a direction twice, or bind an unbindable key. */
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\", \"primary\": \"i\" }, "
                      "{ \"control\": \"stick_up\", \"primary\": \"o\" } ]",
                      4, "duplicate keyboard binding for control 'stick_up'");
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\", \"primary\": \"escape\" } ]",
                      4, "unknown host key 'escape' for 'stick_up'");
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\" } ]",
                      4, "names neither 'primary' nor 'secondary'");
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_middle\", \"primary\": \"i\" } ]",
                      4, "unknown PSP control 'stick_middle'");
    /* A stick key that is also a button key is refused in the document, naming both. */
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"x\" }, "
                      "{ \"control\": \"stick_up\", \"primary\": \"x\" } ]",
                      4, "conflicting keyboard binding: host key 'x' is bound to both 'cross' and 'stick_up'");
    stick_doc_refused("\"keyboard_bindings\": [ { \"control\": \"stick_up\", \"primary\": \"i\" }, "
                      "{ \"control\": \"stick_left\", \"secondary\": \"i\" } ]",
                      4, "host key 'i' is bound to both 'stick_up' and 'stick_left'");

    /* Migration v3 -> v4: a schema 3 mapping with a keyboard_bindings list gets the default
     * stick keys, and its button keys do not change. */
    stick_doc_parse_ok("\"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"c\" } ]",
                       &doc, 3);
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("c"));
    assert(doc.global.psp_keys[NK_PSP_BTN_START].primary == NK_HOST_KEY_NONE);
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);
    stick_doc_parse_ok("", &doc, 3); /* no list: every default, stick included */
    assert(memcmp(doc.global.psp_keys, def.psp_keys, sizeof(def.psp_keys)) == 0);
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);

    /* ... except a default stick key the file already binds to a PSP button: that direction
     * stays unbound, in either slot of the button, and the other directions are filled in. */
    stick_doc_parse_ok("\"keyboard_bindings\": [ { \"control\": \"square\", \"primary\": \"j\" }, "
                       "{ \"control\": \"circle\", \"primary\": \"b\", \"secondary\": \"l\" }, "
                       "{ \"control\": \"cross\", \"primary\": \"x\" } ]", &doc, 3);
    assert(doc.global.psp_keys[NK_PSP_BTN_SQUARE].primary == nk_host_key_from_name("j"));
    assert(doc.global.psp_keys[NK_PSP_BTN_CIRCLE].primary == nk_host_key_from_name("b"));
    assert(doc.global.psp_keys[NK_PSP_BTN_CIRCLE].secondary == nk_host_key_from_name("l"));
    assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].primary == nk_host_key_from_name("x"));
    assert(doc.global.stick_keys[NK_PSP_STICK_UP].primary == nk_host_key_from_name("i"));
    assert(doc.global.stick_keys[NK_PSP_STICK_DOWN].primary == nk_host_key_from_name("k"));
    assert(doc.global.stick_keys[NK_PSP_STICK_LEFT].primary == NK_HOST_KEY_NONE);
    assert(doc.global.stick_keys[NK_PSP_STICK_RIGHT].primary == NK_HOST_KEY_NONE);
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        assert(doc.global.stick_keys[d].secondary == NK_HOST_KEY_NONE);
    }
    {
        /* The migrated mapping saves and reloads unchanged at schema 4. */
        assert(nk_input_profile_file_save(&doc, file_path, diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_file_load(&reloaded, file_path, diag, sizeof(diag)) == NK_OK);
        assert(memcmp(reloaded.global.psp_keys, doc.global.psp_keys, sizeof(doc.global.psp_keys)) == 0);
        assert(memcmp(reloaded.global.stick_keys, doc.global.stick_keys,
                      sizeof(doc.global.stick_keys)) == 0);
        remove(file_path);
    }

    /* A schema 3 per-title entry migrates on its own terms, under the same rule. */
    snprintf(json, sizeof(json),
             "{\n"
             "  \"schema_version\": 3,\n"
             "  \"device\": { \"guid\": \"kb\", \"name_hint\": \"Keyboard Test\" },\n"
             "  \"calibration\": {\n"
             "    \"trigger_threshold\": 8192,\n"
             "    \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
             "    \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
             "  },\n"
             "  \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
             "  \"navigation_bindings\": [],\n"
             "  \"keyboard_bindings\": [ { \"control\": \"cross\", \"primary\": \"x\" } ],\n"
             "  \"per_title\": [ { \"disc_id\": \"UCUS98701\", \"profile\": {\n"
             "    \"device\": { \"guid\": \"kb2\", \"name_hint\": \"Keyboard Test 2\" },\n"
             "    \"calibration\": {\n"
             "      \"trigger_threshold\": 8192,\n"
             "      \"analog_x\": { \"host_axis\": \"leftx\", \"deadzone_inner\": 1000 },\n"
             "      \"analog_y\": { \"host_axis\": \"lefty\", \"deadzone_inner\": 1000 }\n"
             "    },\n"
             "    \"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"south\" } ],\n"
             "    \"navigation_bindings\": [],\n"
             "    \"keyboard_bindings\": [ { \"control\": \"triangle\", \"primary\": \"i\" } ]\n"
             "  } } ]\n"
             "}");
    assert(nk_input_profile_file_parse_json(&doc, json, strlen(json), diag, sizeof(diag)) == NK_OK);
    assert(doc.title_count == 1);
    assert(memcmp(doc.global.stick_keys, def.stick_keys, sizeof(def.stick_keys)) == 0);
    assert(doc.title[0].psp_keys[NK_PSP_BTN_TRIANGLE].primary == nk_host_key_from_name("i"));
    assert(doc.title[0].stick_keys[NK_PSP_STICK_UP].primary == NK_HOST_KEY_NONE);
    assert(doc.title[0].stick_keys[NK_PSP_STICK_DOWN].primary == nk_host_key_from_name("k"));
    assert(doc.title[0].stick_keys[NK_PSP_STICK_LEFT].primary == nk_host_key_from_name("j"));
    assert(doc.title[0].stick_keys[NK_PSP_STICK_RIGHT].primary == nk_host_key_from_name("l"));
    assert(nk_input_profile_validate(&doc.title[0], diag, sizeof(diag)) == NK_OK);

    /* Validation: a stick key that duplicates a button key is refused, naming both controls,
     * in either slot; so is a stick key shared by two directions or a code outside the key
     * table; a direction may repeat its own key across its two slots. */
    NkInputProfile bad = def;
    bad.stick_keys[NK_PSP_STICK_UP].primary = nk_host_key_from_name("x");
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(stick_diag_has(diag, "conflicting keyboard binding: host key 'x' is bound to both "
                                "'cross' and 'stick_up'"));
    bad = def;
    bad.stick_keys[NK_PSP_STICK_RIGHT].secondary = nk_host_key_from_name("rshift");
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(stick_diag_has(diag, "host key 'rshift' is bound to both 'select' and 'stick_right'"));
    bad = def;
    bad.stick_keys[NK_PSP_STICK_DOWN].primary = def.stick_keys[NK_PSP_STICK_LEFT].primary;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(stick_diag_has(diag, "host key 'j' is bound to both 'stick_down' and 'stick_left'"));
    assert(nk_input_profile_save(&bad, file_path, diag, sizeof(diag)) != NK_OK);
    assert(!nk_platform_file_exists(file_path));
    bad = def;
    bad.stick_keys[NK_PSP_STICK_LEFT].primary = 41; /* Escape */
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    assert(stick_diag_has(diag, "stick direction 'stick_left' binds host key code 41"));
    assert(stick_diag_has(diag, "not a bindable key"));
    bad.stick_keys[NK_PSP_STICK_LEFT].primary = NK_HOST_KEY_LIMIT;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    bad.stick_keys[NK_PSP_STICK_LEFT].primary = -1;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    bad.stick_keys[NK_PSP_STICK_LEFT].primary = NK_HOST_KEY_NONE;
    bad.stick_keys[NK_PSP_STICK_LEFT].secondary = 41;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) != NK_OK);
    bad = def;
    bad.stick_keys[NK_PSP_STICK_UP].secondary = bad.stick_keys[NK_PSP_STICK_UP].primary;
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) == NK_OK);
    /* Every direction may be unbound. */
    memset(bad.stick_keys, 0, sizeof(bad.stick_keys));
    assert(nk_input_profile_validate(&bad, diag, sizeof(diag)) == NK_OK);

    /* Evaluation: for each axis, exactly one held direction gives full deflection (up and
     * left 0, down and right 255); none or both leaves the value passed in. */
    {
        const int kI = nk_host_key_from_name("i"), kK = nk_host_key_from_name("k");
        const int kJ = nk_host_key_from_name("j"), kL = nk_host_key_from_name("l");
        bool down[NK_HOST_KEY_LIMIT];
        uint8_t lx, ly;

        memset(down, 0, sizeof(down));
        lx = 40; ly = 200; /* a controller's stick, kept while no stick key is held */
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 40 && ly == 200);

        down[kI] = true;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 40 && ly == 0);
        down[kI] = false; down[kK] = true;
        ly = 90;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 40 && ly == 255);
        down[kI] = true; /* up and down together cancel: the input value stays */
        ly = 90;
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 40 && ly == 90);

        memset(down, 0, sizeof(down));
        down[kJ] = true;
        lx = 90;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 0 && ly == 90);
        down[kJ] = false; down[kL] = true;
        lx = 90;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 255 && ly == 90);
        down[kJ] = true; /* left and right together cancel */
        lx = 90;
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 90 && ly == 90);

        /* The axes are independent: a diagonal sets both, a lone axis key leaves the other. */
        memset(down, 0, sizeof(down));
        down[kI] = true; down[kL] = true;
        lx = 1; ly = 2;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 255 && ly == 0);
        down[kJ] = true; /* left cancels right on X; up still drives Y */
        lx = 1; ly = 2;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 1 && ly == 0);

        /* Keys at or beyond key_count read as released. */
        memset(down, 0, sizeof(down));
        down[kI] = true; down[kL] = true;
        lx = 1; ly = 2;
        assert(!nk_input_profile_eval_key_analog(&def, down, kI, &lx, &ly));   /* i == key_count */
        assert(lx == 1 && ly == 2);
        assert(nk_input_profile_eval_key_analog(&def, down, kI + 1, &lx, &ly)); /* i just inside */
        assert(lx == 1 && ly == 0);
        lx = 1; ly = 2;
        assert(nk_input_profile_eval_key_analog(&def, down, kL + 1, &lx, &ly));
        assert(lx == 255 && ly == 0);
        lx = 1; ly = 2;
        assert(!nk_input_profile_eval_key_analog(&def, down, 1, &lx, &ly));
        assert(lx == 1 && ly == 2);

        /* A bound key in either slot drives the direction. */
        NkInputProfile two = def;
        two.stick_keys[NK_PSP_STICK_UP].secondary = nk_host_key_from_name("kp_8");
        memset(down, 0, sizeof(down));
        down[nk_host_key_from_name("kp_8")] = true;
        lx = 5; ly = 6;
        assert(nk_input_profile_eval_key_analog(&two, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 5 && ly == 0);
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));

        /* An unbound direction never fires, even for key code 0. */
        NkInputProfile none = def;
        memset(none.stick_keys, 0, sizeof(none.stick_keys));
        memset(down, 0, sizeof(down));
        down[0] = true; down[kI] = true; down[kJ] = true;
        lx = 5; ly = 6;
        assert(!nk_input_profile_eval_key_analog(&none, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 5 && ly == 6);

        /* NULL arguments: nothing changes and false comes back. A NULL axis pointer is
         * skipped while the other axis still follows its keys. */
        memset(down, 0, sizeof(down));
        down[kI] = true; down[kL] = true;
        lx = 5; ly = 6;
        assert(!nk_input_profile_eval_key_analog(NULL, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(!nk_input_profile_eval_key_analog(&def, NULL, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(!nk_input_profile_eval_key_analog(&def, down, 0, &lx, &ly));
        assert(!nk_input_profile_eval_key_analog(&def, down, -1, &lx, &ly));
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, NULL, NULL));
        assert(lx == 5 && ly == 6);
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, NULL, &ly));
        assert(lx == 5 && ly == 0);
        ly = 6;
        assert(nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, NULL));
        assert(lx == 255 && ly == 6);
    }

    printf("[INPUT_PROFILE_TEST] Subtest 16 PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Main Runner
 * -------------------------------------------------------------------------- */

/* -----------------------------------------------------------------------------
 * Versioned profile files: tests/fixtures/user_data holds profiles that earlier
 * players' own writers wrote (schemas 1, 2, 3, 5 and 6). Each loads, and the
 * first save over an older version keeps the original as <file>.v<n>.bak.
 * -------------------------------------------------------------------------- */

#define VERSIONED_PROFILE_ROOT SR_SELFTEST_BUILD_ROOT "/versioned_input_profile"

static char *versioned_read_contents(const char *path, size_t *length) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    assert(fseek(f, 0, SEEK_END) == 0);
    long size = ftell(f);
    assert(size >= 0);
    rewind(f);
    char *text = (char *)malloc((size_t)size + 1u);
    assert(text != NULL);
    assert(fread(text, 1, (size_t)size, f) == (size_t)size);
    if (length) *length = (size_t)size;
    text[size] = '\0';
    fclose(f);
    return text;
}

static char *versioned_read(const char *path) {
    return versioned_read_contents(path, NULL);
}

static void versioned_write_bytes(const char *path, const char *bytes, size_t size) {
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    assert(fwrite(bytes, 1, size, f) == size);
    assert(fclose(f) == 0);
}

static void versioned_write(const char *path, const char *text) {
    versioned_write_bytes(path, text, strlen(text));
}

static bool versioned_bytes_equal(const char *path, const char *expected, size_t expected_size) {
    size_t size;
    char *bytes = versioned_read_contents(path, &size);
    bool same = bytes && size == expected_size && memcmp(bytes, expected, size) == 0;
    free(bytes);
    return same;
}

/* Loads `fixture` from a copy, checks the mapping it carries, saves over the
 * copy and checks the backup and the reload. */
static void versioned_profile_case(const char *fixture, int version, int title_count) {
    static NkInputProfileFile doc;
    static NkInputProfileFile reloaded;
    char path[512], backup[560], diag[256];
    snprintf(path, sizeof(path), VERSIONED_PROFILE_ROOT "/profile_v%d.json", version);
    snprintf(backup, sizeof(backup), "%s.v%d.bak", path, version);
    size_t original_size;
    char *original = versioned_read_contents(fixture, &original_size);
    assert(original != NULL && "run from the repository root");
    char schema[48];
    snprintf(schema, sizeof(schema), "\"schema_version\": %d,", version);
    assert(strstr(original, schema) != NULL);
    versioned_write_bytes(path, original, original_size);
    remove(backup);

    assert(nk_input_profile_file_load(&doc, path, diag, sizeof(diag)) == NK_OK);
    assert(doc.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
    assert(doc.global.trigger_threshold == 12000);
    assert(doc.title_count == title_count);
    /* Every file older than the touch_pad member keeps the Android touch pad on (#4239). */
    assert(version < NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION);
    assert(!doc.global.touch_pad_off);
    for (int i = 0; i < title_count; i++) assert(!doc.title[i].touch_pad_off);
    if (version >= NK_INPUT_PROFILE_AIM_SCHEMA_VERSION) {
        const bool mouse_buttons = version >= NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION;
        assert(doc.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 3100);
        assert(doc.global.aim.mouse && doc.global.aim.invert_y && doc.global.aim.smoothing == 21);
        assert(doc.global.aim.sensitivity == (mouse_buttons ? 175 : 135));
        assert(strcmp(doc.title_disc_id[0], "TEST80003") == 0);
        assert(doc.title[0].axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner == 3600);
        assert(doc.title[0].aim.mouse && doc.title[0].aim.smoothing == 37);
        if (mouse_buttons) {
            assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].secondary == NK_HOST_KEY_MOUSE_X1);
            assert(doc.title[0].psp_keys[NK_PSP_BTN_CROSS].secondary == NK_HOST_KEY_MOUSE_X2);
            /* Only v0.0.4's file binds a stick direction with a threshold of its own. */
            const NkBindingSource stick = strstr(fixture, "/v0.0.4/")
                ? (NkBindingSource){NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_RIGHTX, 20000}
                : (NkBindingSource){NK_BINDING_NONE, 0, 0};
            const NkBindingSource global = doc.global.psp_buttons[NK_PSP_BTN_SQUARE].secondary;
            const NkBindingSource title = doc.title[0].psp_buttons[NK_PSP_BTN_SQUARE].secondary;
            assert(global.type == stick.type && title.type == stick.type);
            if (stick.type != NK_BINDING_NONE) {
                assert(global.index == stick.index && global.threshold == stick.threshold);
                assert(title.index == stick.index && title.threshold == stick.threshold);
            }
        } else {
            assert(doc.global.psp_keys[NK_PSP_BTN_CROSS].secondary == NK_HOST_KEY_NONE);
            assert(doc.title[0].stick_keys[NK_PSP_STICK_RIGHT].primary == nk_host_key_from_name("o"));
        }
    } else {
        assert(doc.global.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner == 3000);
        if (title_count) {
            assert(strcmp(doc.title_disc_id[0], "TEST80001") == 0);
            assert(doc.title[0].trigger_threshold == 9000);
        }
    }
    /* A file older than keyboard_bindings keeps the default keys. */
    NkInputProfile defaults;
    nk_input_profile_init_default(&defaults);
    if (version < NK_INPUT_PROFILE_KEYBOARD_SCHEMA_VERSION) {
        assert(memcmp(doc.global.psp_keys, defaults.psp_keys, sizeof(defaults.psp_keys)) == 0);
    }
    /* A file older than stick keys gets the default I/J/K/L stick, in the global mapping
     * and in its per-title entry (none of the fixtures binds those keys to a button). */
    if (version < NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION) {
        assert(memcmp(doc.global.stick_keys, defaults.stick_keys, sizeof(defaults.stick_keys)) == 0);
        if (title_count) {
            assert(memcmp(doc.title[0].stick_keys, defaults.stick_keys,
                          sizeof(defaults.stick_keys)) == 0);
        }
    }

    assert(versioned_bytes_equal(path, original, original_size));
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
    /* No fixture turns the touch pad off, so each is written as schema 6 (#5727). */
    if (version < NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION) {
        assert(versioned_bytes_equal(backup, original, original_size));
    } else {
        FILE *none = fopen(backup, "rb");
        assert(none == NULL);
    }
    char *saved = versioned_read(path);
    snprintf(schema, sizeof(schema), "\"schema_version\": %d,",
             NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION);
    assert(saved != NULL && strstr(saved, schema) != NULL);
    free(saved);
    assert(nk_input_profile_file_load(&reloaded, path, diag, sizeof(diag)) == NK_OK);
    assert(memcmp(&reloaded.global, &doc.global, sizeof(doc.global)) == 0);
    assert(reloaded.title_count == doc.title_count);
    for (int i = 0; i < title_count; i++) {
        assert(strcmp(reloaded.title_disc_id[i], doc.title_disc_id[i]) == 0);
        assert(memcmp(&reloaded.title[i], &doc.title[i], sizeof(doc.title[i])) == 0);
    }
    assert(versioned_bytes_equal(fixture, original, original_size));
    free(original);
    remove(backup);
    remove(path);
    printf("[INPUT_PROFILE_TEST] %s: schema %d round-trip PASS\n", fixture, version);
}

/* #1791's ground: a binding source can be a stick direction with its own threshold
 * ("+rightx@20000"), written back the same way, and the mouse prefix that #1791 adds
 * is refused by name until then, never read as something else. */
static bool parse_with_cross(const char *saved, const char *cross, char *diag, size_t diag_sz) {
    static char text[65536];
    const char *at = strstr(saved, "\"+rightx@20000\"");
    NkInputProfile parsed;
    if (at == NULL) return false;
    snprintf(text, sizeof(text), "%.*s\"%s\"%s", (int)(at - saved), saved, cross,
             at + strlen("\"+rightx@20000\""));
    return nk_input_profile_parse_json(&parsed, text, strlen(text), diag, diag_sz) == NK_OK;
}

static void test_source_thresholds(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 17: stick-direction sources with their own threshold...\n");
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_source_thresholds.json";
    static char saved[65536];
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    NkInputProfile profile;
    NkInputProfile reloaded;
    bool buttons[NK_HOST_BUTTON_COUNT];
    int16_t axes[NK_HOST_AXIS_COUNT];
    FILE *file;
    size_t size;
    memset(buttons, 0, sizeof(buttons));
    memset(axes, 0, sizeof(axes));
    nk_input_profile_init_default(&profile);
    profile.psp_buttons[NK_PSP_BTN_CROSS].primary =
        (NkBindingSource){NK_BINDING_HOST_AXIS_POS, NK_HOST_AXIS_RIGHTX, 20000};
    profile.psp_buttons[NK_PSP_BTN_CIRCLE].primary =
        (NkBindingSource){NK_BINDING_HOST_AXIS_NEG, NK_HOST_AXIS_RIGHTY, 0};
    assert(nk_input_profile_validate(&profile, diag, sizeof(diag)) == NK_OK);
    /* Its own threshold, not the profile's: 18000 holds Circle's direction but not Cross's. */
    axes[NK_HOST_AXIS_RIGHTX] = 18000;
    axes[NK_HOST_AXIS_RIGHTY] = -18000;
    uint32_t held = nk_input_profile_eval_buttons(&profile, buttons, axes);
    assert((held & NK_PSP_BTN_CROSS_BIT) == 0 && (held & NK_PSP_BTN_CIRCLE_BIT) != 0);
    axes[NK_HOST_AXIS_RIGHTX] = 21000;
    assert(nk_input_profile_eval_buttons(&profile, buttons, axes) & NK_PSP_BTN_CROSS_BIT);
    /* Written as "+rightx@20000" and read back the same. */
    assert(nk_input_profile_save(&profile, path, diag, sizeof(diag)) == NK_OK);
    file = fopen(path, "rb");
    assert(file != NULL);
    size = fread(saved, 1, sizeof(saved) - 1, file);
    fclose(file);
    saved[size] = '\0';
    assert(strstr(saved, "\"+rightx@20000\"") != NULL && strstr(saved, "\"-righty\"") != NULL);
    assert(nk_input_profile_load(&reloaded, path, diag, sizeof(diag)) == NK_OK);
    assert(reloaded.psp_buttons[NK_PSP_BTN_CROSS].primary.threshold == 20000);
    assert(reloaded.psp_buttons[NK_PSP_BTN_CIRCLE].primary.threshold == 0);
    remove(path);
    /* The mouse is #1791's: refused by name. Out-of-range thresholds are refused too. */
    assert(!parse_with_cross(saved, "mouse:+x@4", diag, sizeof(diag)));
    assert(strstr(diag, "mouse source") != NULL);
    assert(!parse_with_cross(saved, "+rightx@0", diag, sizeof(diag)));
    assert(!parse_with_cross(saved, "+rightx@40000", diag, sizeof(diag)));
    assert(!parse_with_cross(saved, "+nostick@100", diag, sizeof(diag)));
    assert(parse_with_cross(saved, "+leftx@32767", diag, sizeof(diag)));
    printf("[INPUT_PROFILE_TEST] Subtest 17 PASSED!\n");
}

/* #1791 layer 1: mouse aiming. The "aim" member (schema 5) round-trips, older files
 * load with aiming off and cannot carry it, a bad member refuses the mapping, and
 * nk_aim_apply turns mouse counts into a nub deflection. */
static void test_mouse_aim(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 18: mouse aiming (schema 5, #1791)...\n");
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    static char saved[65536];
    static char text[65536];
    NkInputProfile def;
    NkInputProfile profile;
    NkInputProfile parsed;
    nk_input_profile_init_default(&def);

    /* Off by default, with the values turning it on starts from. */
    assert(NK_INPUT_PROFILE_AIM_SCHEMA_VERSION == 5);
    assert(!def.aim.mouse && def.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT);
    assert(!def.aim.invert_x && !def.aim.invert_y && def.aim.smoothing == 0);

    /* Round trip through the file. */
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_mouse_aim.json";
    profile = def;
    profile.aim.mouse = true;
    profile.aim.sensitivity = 250;
    profile.aim.invert_y = true;
    profile.aim.smoothing = 40;
    assert(nk_input_profile_save(&profile, path, diag, sizeof(diag)) == NK_OK);
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t size = fread(saved, 1, sizeof(saved) - 1, file);
    fclose(file);
    saved[size] = '\0';
    assert(strstr(saved, "\"aim\": {") != NULL && strstr(saved, "\"sensitivity\": 250") != NULL);
    assert(nk_input_profile_load(&parsed, path, diag, sizeof(diag)) == NK_OK);
    assert(memcmp(&parsed.aim, &profile.aim, sizeof(profile.aim)) == 0);
    remove(path);

    /* Refused: out of range, wrong type, unknown member. Each leaves the default. */
    int refused = 0;
    static const char *const kFrom[] = {
        "\"sensitivity\": 250", "\"sensitivity\": 250", "\"sensitivity\": 250", "\"sensitivity\": 250",
        "\"smoothing\": 40", "\"smoothing\": 40", "\"mouse\": true", "\"invert_y\": true",
        "\"invert_y\": true", "\"smoothing\": 40",
    };
    static const char *const kTo[] = {
        "\"sensitivity\": 0", "\"sensitivity\": 1001", "\"sensitivity\": 2.5",
        "\"sensitivity\": \"fast\"", "\"smoothing\": 96", "\"smoothing\": -1", "\"mouse\": 1",
        "\"invert_y\": \"yes\"", "\"invert_y\": null", "\"nonsense\": 1,\n \"smoothing\": 40",
    };
    static const char *const kWhy[] = {
        "sensitivity", "sensitivity", "sensitivity", "sensitivity", "smoothing", "smoothing",
        "mouse", "invert_y", "invert_y", "nonsense",
    };
    for (size_t i = 0; i < sizeof(kFrom) / sizeof(kFrom[0]); i++) {
        const char *at = strstr(saved, kFrom[i]);
        assert(at != NULL);
        snprintf(text, sizeof(text), "%.*s%s%s", (int)(at - saved), saved, kTo[i],
                 at + strlen(kFrom[i]));
        assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) !=
               NK_OK);
        assert(strstr(diag, kWhy[i]) != NULL);
        assert(!parsed.aim.mouse && parsed.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT);
        refused++;
    }
    assert(refused == 10);

    /* A schema 4 file cannot carry aim (an older build would ignore it), and one with no
     * aim loads with aiming off. */
    {
        const char *at = strstr(saved, "\"schema_version\": 6");
        assert(at != NULL);
        snprintf(text, sizeof(text), "%.*s\"schema_version\": 4%s", (int)(at - saved), saved,
                 at + strlen("\"schema_version\": 6"));
        assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) !=
               NK_OK);
        assert(strstr(diag, "aim") != NULL);
        const char *aim_at = strstr(text, "\"aim\": {");
        assert(aim_at != NULL);
        char without[65536];
        const char *aim_end = strchr(aim_at, '}');
        assert(aim_end != NULL);
        /* Drop the aim object and the comma before it. */
        const char *comma = aim_at;
        while (*comma != ',') comma--;
        snprintf(without, sizeof(without), "%.*s%s", (int)(comma - text), text, aim_end + 1);
        assert(nk_input_profile_parse_json(&parsed, without, strlen(without), diag,
                                           sizeof(diag)) == NK_OK);
        assert(!parsed.aim.mouse && parsed.aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT);
    }

    /* Aiming off: nothing moves and the smoothing is cleared. */
    NkAimState state = { 123, -456 };
    uint8_t lx = 40, ly = 200;
    assert(!nk_aim_apply(&def.aim, &state, 50, 50, &lx, &ly));
    assert(lx == 40 && ly == 200 && state.sx == 0 && state.sy == 0);
    assert(!nk_aim_apply(NULL, &state, 50, 50, &lx, &ly));
    assert(!nk_aim_apply(&profile.aim, NULL, 50, 50, &lx, &ly));

    /* On: no movement leaves the other source's values; movement replaces them. */
    NkAimConfig cfg = def.aim;
    cfg.mouse = true;
    nk_aim_state_reset(&state);
    lx = 10; ly = 240;
    assert(!nk_aim_apply(&cfg, &state, 0, 0, &lx, &ly));
    assert(lx == 10 && ly == 240);
    /* One count at 100% is 127/16 = 7 units: right and down are positive, as on the PSP. */
    assert(nk_aim_apply(&cfg, &state, 1, 0, &lx, &ly) && lx == 128 + 7 && ly == 240);
    assert(nk_aim_apply(&cfg, &state, 0, -2, &lx, &ly) && ly == 128 - 15);
    /* Full deflection at NK_AIM_FULL_DEFLECTION_COUNTS, clamped past it, centre at 1..255. */
    assert(nk_aim_apply(&cfg, &state, NK_AIM_FULL_DEFLECTION_COUNTS, -9999, &lx, &ly));
    assert(lx == 255 && ly == 1);
    assert(nk_aim_apply(&cfg, &state, -9999, 9999, &lx, &ly) && lx == 1 && ly == 255);
    assert(nk_aim_apply(&cfg, &state, INT32_MAX, INT32_MIN, &lx, &ly) && lx == 255 && ly == 1);
    /* Sensitivity scales it, invert flips it. */
    cfg.sensitivity = 200;
    assert(nk_aim_apply(&cfg, &state, 1, 0, &lx, &ly) && lx == 128 + 15);
    cfg.sensitivity = 50;
    assert(nk_aim_apply(&cfg, &state, 4, 0, &lx, &ly) && lx == 128 + 15);
    cfg.sensitivity = 100;
    cfg.invert_x = true;
    cfg.invert_y = true;
    assert(nk_aim_apply(&cfg, &state, 1, 1, &lx, &ly) && lx == 128 - 7 && ly == 128 - 7);
    cfg.invert_x = cfg.invert_y = false;
    /* Return to centre: the poll after the mouse stops leaves the stick alone, unsmoothed. */
    lx = 128; ly = 128;
    assert(!nk_aim_apply(&cfg, &state, 0, 0, &lx, &ly) && lx == 128 && ly == 128);
    /* Smoothing keeps a share of the last poll and decays to rest by itself. */
    cfg.smoothing = 50;
    nk_aim_state_reset(&state);
    assert(nk_aim_apply(&cfg, &state, 16, 0, &lx, &ly) && lx == 128 + 63);
    int polls = 0;
    lx = 128;
    while (nk_aim_apply(&cfg, &state, 0, 0, &lx, &ly)) {
        assert(lx > 128 && lx < 128 + 63);
        lx = 128;
        assert(++polls < 64);
    }
    assert(polls >= 4);
    /* A NULL output is skipped, not written through. */
    cfg.smoothing = 0;
    nk_aim_state_reset(&state);
    assert(nk_aim_apply(&cfg, &state, 3, 3, NULL, &ly) && ly == 128 + 23);
    assert(!nk_aim_apply(&cfg, &state, 3, 3, NULL, NULL));

    /* The state reset a focus loss or an overlay claim does: smoothing carried from before
     * is gone, so the next poll starts from rest. */
    cfg.smoothing = 50;
    nk_aim_state_reset(&state);
    assert(nk_aim_apply(&cfg, &state, 16, 0, &lx, &ly));
    assert(state.sx != 0);
    nk_aim_state_reset(&state);
    assert(state.sx == 0 && state.sy == 0);
    lx = 128; ly = 128;
    assert(!nk_aim_apply(&cfg, &state, 0, 0, &lx, &ly) && lx == 128 && ly == 128);

    /* Aiming is per title: a disc's own mapping carries its own aim settings, another disc
     * and the global mapping keep theirs, and the settings survive a save and reload. */
    {
        char pt_diag[256];
        NkInputProfileFile doc;
        nk_input_profile_file_init_default(&doc);
        NkInputProfile shooter;
        nk_input_profile_init_default(&shooter);
        shooter.aim.mouse = true;
        shooter.aim.sensitivity = 300;
        shooter.aim.invert_y = true;
        assert(nk_input_profile_file_set_title(&doc, "UCUS98701", &shooter, pt_diag,
                                               sizeof(pt_diag)) == NK_OK);
        const char *pt_path = SR_SELFTEST_BUILD_ROOT "/test_per_title_aim.json";
        assert(nk_input_profile_file_save(&doc, pt_path, pt_diag, sizeof(pt_diag)) == NK_OK);
        NkInputProfileFile back;
        assert(nk_input_profile_file_load(&back, pt_path, pt_diag, sizeof(pt_diag)) == NK_OK);
        const NkInputProfile *mine = nk_input_profile_file_resolve(&back, "UCUS98701", pt_diag,
                                                                   sizeof(pt_diag));
        assert(mine == &back.title[0] && mine->aim.mouse && mine->aim.sensitivity == 300 &&
               mine->aim.invert_y && !mine->aim.invert_x);
        const NkInputProfile *other = nk_input_profile_file_resolve(&back, "ULES99999", pt_diag,
                                                                    sizeof(pt_diag));
        assert(other == &back.global && !other->aim.mouse &&
               other->aim.sensitivity == NK_AIM_SENSITIVITY_DEFAULT);
        remove(pt_path);
    }
    printf("[INPUT_PROFILE_TEST] Subtest 18 PASSED!\n");
}

static void test_mouse_buttons(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 19: mouse buttons as keys (schema 6, #1791)...\n");
    static const struct {
        const char *name;
        int key;
        const char *words;
    } kMouse[NK_HOST_KEY_MOUSE_COUNT] = {
        { "mouse:left", NK_HOST_KEY_MOUSE_LEFT, "Left Click" },
        { "mouse:middle", NK_HOST_KEY_MOUSE_MIDDLE, "Middle Click" },
        { "mouse:right", NK_HOST_KEY_MOUSE_RIGHT, "Right Click" },
        { "mouse:x1", NK_HOST_KEY_MOUSE_X1, "Mouse 4" },
        { "mouse:x2", NK_HOST_KEY_MOUSE_X2, "Mouse 5" },
    };
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char words[32];
    static char saved[65536];
    static char text[65536];
    NkInputProfile def;
    NkInputProfile profile;
    NkInputProfile parsed;
    nk_input_profile_init_default(&def);

    /* Names, words and codes: past every keyboard code, and the last bindable code. */
    assert(NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION == 6);
    assert(NK_HOST_KEY_MOUSE_FIRST == 512);
    assert(NK_HOST_KEY_LIMIT == NK_HOST_KEY_MOUSE_FIRST + NK_HOST_KEY_MOUSE_COUNT);
    for (int i = 0; i < NK_HOST_KEY_MOUSE_COUNT; i++) {
        assert(kMouse[i].key == NK_HOST_KEY_MOUSE_FIRST + i);
        assert(nk_host_key_from_name(kMouse[i].name) == kMouse[i].key);
        assert(strcmp(nk_host_key_name(kMouse[i].key), kMouse[i].name) == 0);
        assert(nk_host_key_is_mouse(kMouse[i].key));
        nk_host_key_words(kMouse[i].key, words, sizeof(words));
        assert(strcmp(words, kMouse[i].words) == 0);
    }
    assert(nk_host_key_from_name("MOUSE:LEFT") == NK_HOST_KEY_MOUSE_LEFT);
    assert(nk_host_key_from_name("mouse:x3") == NK_HOST_KEY_NONE);
    assert(nk_host_key_from_name("mouse") == NK_HOST_KEY_NONE);
    for (int key = 0; key < NK_HOST_KEY_MOUSE_FIRST; key++) assert(!nk_host_key_is_mouse(key));
    assert(!nk_host_key_is_mouse(NK_HOST_KEY_LIMIT));

    /* Off unless bound: no default binds a mouse button, so the default mapping reads the
     * same with every mouse button held as with none, keys held or not. */
    {
        bool down[NK_HOST_KEY_LIMIT] = {false};
        uint8_t lx = 77, ly = 201;
        for (int i = 0; i < NK_HOST_KEY_MOUSE_COUNT; i++) {
            down[NK_HOST_KEY_MOUSE_FIRST + i] = true;
            assert(nk_input_profile_key_buttons(&def, NK_HOST_KEY_MOUSE_FIRST + i) == 0);
        }
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_LIMIT) == 0);
        assert(!nk_input_profile_eval_key_analog(&def, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 77 && ly == 201);
        bool keys_only[NK_HOST_KEY_LIMIT];
        for (int k = 0; k < NK_HOST_KEY_LIMIT; k++) {
            down[k] = true;
            keys_only[k] = k < NK_HOST_KEY_MOUSE_FIRST;
        }
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_LIMIT) ==
               nk_input_profile_eval_keys(&def, keys_only, NK_HOST_KEY_LIMIT));
        /* A host that reports only the keyboard's codes reads every mouse button released. */
        assert(nk_input_profile_eval_keys(&def, down, NK_HOST_KEY_MOUSE_FIRST) ==
               nk_input_profile_eval_keys(&def, keys_only, NK_HOST_KEY_LIMIT));
    }

    /* Bound: a click presses its PSP button, a side button pushes the stick, and a mouse
     * button drives one control only, like any key. */
    profile = def;
    profile.psp_keys[NK_PSP_BTN_CROSS].primary = NK_HOST_KEY_MOUSE_LEFT;
    profile.psp_keys[NK_PSP_BTN_RTRIGGER].secondary = NK_HOST_KEY_MOUSE_RIGHT;
    profile.stick_keys[NK_PSP_STICK_UP].secondary = NK_HOST_KEY_MOUSE_X1;
    assert(nk_input_profile_validate(&profile, diag, sizeof(diag)) == NK_OK);
    {
        bool down[NK_HOST_KEY_LIMIT] = {false};
        uint8_t lx = 128, ly = 128;
        down[NK_HOST_KEY_MOUSE_LEFT] = true;
        assert(nk_input_profile_eval_keys(&profile, down, NK_HOST_KEY_LIMIT) == NK_PSP_BTN_CROSS_BIT);
        assert(nk_input_profile_key_buttons(&profile, NK_HOST_KEY_MOUSE_LEFT) == NK_PSP_BTN_CROSS_BIT);
        assert(nk_input_profile_key_buttons(&profile, NK_HOST_KEY_MOUSE_RIGHT) ==
               NK_PSP_BTN_RTRIGGER_BIT);
        down[NK_HOST_KEY_MOUSE_LEFT] = false;
        down[NK_HOST_KEY_MOUSE_X1] = true;
        assert(nk_input_profile_eval_keys(&profile, down, NK_HOST_KEY_LIMIT) == 0);
        assert(nk_input_profile_eval_key_analog(&profile, down, NK_HOST_KEY_LIMIT, &lx, &ly));
        assert(lx == 128 && ly == 0);
        /* The keyboard key the control already had still works beside the click. */
        down[NK_HOST_KEY_MOUSE_X1] = false;
        down[nk_host_key_from_name("w")] = true;
        assert(nk_input_profile_eval_keys(&profile, down, NK_HOST_KEY_LIMIT) == NK_PSP_BTN_RTRIGGER_BIT);
    }
    /* With clicks bound but none held, every keyboard key reads as it does through a host
     * array that stops at the keyboard's codes. */
    {
        bool merged[NK_HOST_KEY_LIMIT] = {false};
        for (int key = 0; key < NK_HOST_KEY_MOUSE_FIRST; key++) {
            uint8_t a_lx = 128, a_ly = 128, b_lx = 128, b_ly = 128;
            merged[key] = true;
            assert(nk_input_profile_eval_keys(&profile, merged, NK_HOST_KEY_LIMIT) ==
                   nk_input_profile_eval_keys(&profile, merged, NK_HOST_KEY_MOUSE_FIRST));
            (void)nk_input_profile_eval_key_analog(&profile, merged, NK_HOST_KEY_LIMIT, &a_lx, &a_ly);
            (void)nk_input_profile_eval_key_analog(&profile, merged, NK_HOST_KEY_MOUSE_FIRST, &b_lx,
                                                   &b_ly);
            assert(a_lx == b_lx && a_ly == b_ly);
            merged[key] = false;
        }
    }
    {
        NkInputProfile clash = profile;
        clash.psp_keys[NK_PSP_BTN_CIRCLE].secondary = NK_HOST_KEY_MOUSE_LEFT;
        assert(nk_input_profile_validate(&clash, diag, sizeof(diag)) != NK_OK);
        assert(strstr(diag, "'mouse:left'") != NULL);
    }

    /* Round trip through the file, by name. */
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_mouse_buttons.json";
    assert(nk_input_profile_save(&profile, path, diag, sizeof(diag)) == NK_OK);
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t size = fread(saved, 1, sizeof(saved) - 1, file);
    fclose(file);
    saved[size] = '\0';
    remove(path);
    assert(strstr(saved, "\"schema_version\": 6") != NULL);
    assert(strstr(saved, "\"mouse:left\"") != NULL && strstr(saved, "\"mouse:x1\"") != NULL);
    assert(nk_input_profile_parse_json(&parsed, saved, size, diag, sizeof(diag)) == NK_OK);
    assert(memcmp(parsed.psp_keys, profile.psp_keys, sizeof(profile.psp_keys)) == 0);
    assert(memcmp(parsed.stick_keys, profile.stick_keys, sizeof(profile.stick_keys)) == 0);

    /* A schema 5 file cannot name a mouse button: a build that knows none would refuse the
     * whole profile, so the button only exists from the schema that writes it. */
    {
        const char *at = strstr(saved, "\"schema_version\": 6");
        snprintf(text, sizeof(text), "%.*s\"schema_version\": 5%s", (int)(at - saved), saved,
                 at + strlen("\"schema_version\": 6"));
        assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) !=
               NK_OK);
        assert(strstr(diag, "cannot carry mouse buttons (introduced in 6)") != NULL);
    }
    /* A schema 5 file that names no mouse button (aiming on) still loads, as the same
     * mapping the current schema's copy of it is. */
    {
        NkInputProfile five = def;
        NkInputProfile from_six;
        five.aim.mouse = true;
        five.aim.sensitivity = 300;
        assert(nk_input_profile_save(&five, path, diag, sizeof(diag)) == NK_OK);
        file = fopen(path, "rb");
        assert(file != NULL);
        size = fread(saved, 1, sizeof(saved) - 1, file);
        fclose(file);
        saved[size] = '\0';
        remove(path);
        assert(nk_input_profile_parse_json(&from_six, saved, size, diag, sizeof(diag)) == NK_OK);
        const char *at = strstr(saved, "\"schema_version\": 6");
        assert(at != NULL);
        snprintf(text, sizeof(text), "%.*s\"schema_version\": 5%s", (int)(at - saved), saved,
                 at + strlen("\"schema_version\": 6"));
        assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) == NK_OK);
        assert(memcmp(parsed.psp_keys, from_six.psp_keys, sizeof(parsed.psp_keys)) == 0);
        assert(memcmp(parsed.stick_keys, from_six.stick_keys, sizeof(parsed.stick_keys)) == 0);
        assert(memcmp(&parsed.aim, &five.aim, sizeof(parsed.aim)) == 0);
    }
    /* Mouse movement as a pad source stays reserved and refused by name. */
    {
        const char *at = strstr(saved, "\"south\"");
        assert(at != NULL);
        snprintf(text, sizeof(text), "%.*s\"mouse:+x@4\"%s", (int)(at - saved), saved,
                 at + strlen("\"south\""));
        assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) !=
               NK_OK);
        assert(strstr(diag, "mouse source 'mouse:+x@4' is not supported") != NULL);
    }
    printf("[INPUT_PROFILE_TEST] Subtest 19 PASSED!\n");
}

/* Schema 7 (#4239): "touch_pad": false turns the Android touch pad off. It round-trips, a
 * mapping that leaves it on writes no member, a schema 6 file cannot carry it, and (the
 * header's rule) a schema 6 build will not save over a schema 7 file, so it cannot drop it. */
static void test_touch_pad_schema(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 20: the touch pad (schema 7, #4239)...\n");
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_touch_pad.json";
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    static char saved[65536];
    static char text[65536];
    NkInputProfile def;
    NkInputProfile off;
    NkInputProfile parsed;
    nk_input_profile_init_default(&def);
    assert(!def.touch_pad_off);
    assert(nk_input_profile_save(&def, path, diag, sizeof(diag)) == NK_OK);
    char *on_text = versioned_read(path);
    assert(on_text != NULL && strstr(on_text, "\"touch_pad\"") == NULL);
    /* Host layout only (#6169). Older readers skip extra mapping members in schema 6. */
    assert(!strstr(on_text, "touch_sideways") && !strstr(on_text, "touch_upright"));
    const char *binding = strstr(on_text, "\"keyboard_bindings\"");
    assert(binding);
    snprintf(text, sizeof(text), "%.*s\"touch_sideways\": [[5, 480, 600, 125]], %s",
             (int)(binding - on_text), on_text, binding);
    assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_save(&parsed, path, diag, sizeof(diag)) == NK_OK);
    char *custom = versioned_read(path);
    assert(custom && strstr(custom, "\"schema_version\": 6,"));
    assert(strstr(custom, "\"touch_sideways\"") && strstr(custom, "[5, 480, 600, 125]"));
    free(custom);
    snprintf(text, sizeof(text), "%.*s\"touch_upright\": [[5, 480, 600, -1]], %s",
             (int)(binding - on_text), on_text, binding);
    assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "touch_upright"));
    free(on_text);

    off = def;
    off.touch_pad_off = true;
    assert(nk_input_profile_save(&off, path, diag, sizeof(diag)) == NK_OK);
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t size = fread(saved, 1, sizeof(saved) - 1, file);
    fclose(file);
    saved[size] = '\0';
    assert(strstr(saved, "\"schema_version\": 7,") != NULL);
    assert(strstr(saved, "\"touch_pad\": false") != NULL);
    assert(nk_input_profile_load(&parsed, path, diag, sizeof(diag)) == NK_OK);
    assert(parsed.touch_pad_off);
    assert(memcmp(&parsed, &off, sizeof(off)) == 0);

    /* A schema 6 document cannot carry it: an older build would ignore it silently. */
    const char *at = strstr(saved, "\"schema_version\": 7");
    snprintf(text, sizeof(text), "%.*s\"schema_version\": 6%s", (int)(at - saved), saved,
             at + strlen("\"schema_version\": 7"));
    assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, "cannot carry touch_pad (introduced in 7)") != NULL);
    assert(!parsed.touch_pad_off);

    /* A schema 6 build's writer refuses to replace the schema 7 file it cannot read. */
    long found = 0;
    assert(nk_user_data_prepare_replace(path, NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION - 1,
                                        NK_INPUT_PROFILE_MAX_FILE_BYTES, &found) ==
           NK_ERROR_NEWER_SCHEMA);
    assert(found == NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION);
    assert(versioned_bytes_equal(path, saved, size));

    /* #5727: the pad on again, or off for no disc, needs nothing of schema 7. The same file is
     * written as schema 6, which v0.0.3 and v0.0.4 read, over the schema 7 one and with no
     * backup, since nothing is lost. Failing before: every save wrote schema 7. */
    static NkInputProfileFile doc;
    char backup[560];
    snprintf(backup, sizeof(backup), "%s.v7.bak", path);
    remove(backup);
    nk_input_profile_file_init_default(&doc);
    assert(nk_input_profile_file_set_title(&doc, "TEST80001", &def, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_needs_schema(&doc) == 6);
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
    assert(nk_user_data_file_version(path, NK_INPUT_PROFILE_MAX_FILE_BYTES) == 6);
    assert(!nk_platform_file_exists(backup));
    /* One disc's pad off is enough to need schema 7. */
    assert(nk_input_profile_file_set_title(&doc, "TEST80001", &off, diag, sizeof(diag)) == NK_OK);
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
    assert(nk_user_data_file_version(path, NK_INPUT_PROFILE_MAX_FILE_BYTES) == 7);
    snprintf(backup, sizeof(backup), "%s.v6.bak", path);
    remove(backup);
    remove(path);
    printf("[INPUT_PROFILE_TEST] Subtest 20 PASSED!\n");
}

/* #1791 layer 1: the second stick's buttons. The "second_stick" member (schema 8) round-trips,
 * older files load with none and cannot carry it, a bad one refuses the mapping, and
 * nk_second_stick_buttons presses and lets go where it says. */
static void second_stick_refused(const char *saved, const char *from, const char *to, const char *why) {
    static char text[65536];
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    NkInputProfile parsed;
    const char *at = strstr(saved, from);
    assert(at != NULL);
    snprintf(text, sizeof(text), "%.*s%s%s", (int)(at - saved), saved, to, at + strlen(from));
    assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) != NK_OK);
    assert(strstr(diag, why) != NULL);
    assert(!nk_input_profile_uses_second_stick(&parsed));
}

/* The text a save of `profile` writes. */
static void second_stick_text(const NkInputProfile *profile, char *text, size_t text_size) {
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_second_stick_text.json";
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    assert(nk_input_profile_save(profile, path, diag, sizeof(diag)) == NK_OK);
    FILE *file = fopen(path, "rb");
    assert(file != NULL);
    size_t size = fread(text, 1, text_size - 1u, file);
    fclose(file);
    text[size] = '\0';
    remove(path);
}

static void test_second_stick(void) {
    printf("[INPUT_PROFILE_TEST] Subtest 21: the second stick's buttons (schema 8, #1791)...\n");
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    static char saved[65536];
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_second_stick.json";
    NkInputProfile def, profile, parsed;
    nk_input_profile_init_default(&def);

    /* Off by default, and a mapping that does not use it is written as before. */
    assert(NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION == 8);
    assert(!nk_input_profile_uses_second_stick(&def) && !def.aim.second_stick);
    assert(def.second_stick.deadzone == NK_SECOND_STICK_DEFAULT_DEADZONE &&
           def.second_stick.threshold == NK_SECOND_STICK_DEFAULT_THRESHOLD);
    assert(nk_input_profile_save(&def, path, diag, sizeof(diag)) == NK_OK);
    assert(nk_user_data_file_version(path, NK_INPUT_PROFILE_MAX_FILE_BYTES) == 6);
    second_stick_text(&def, saved, sizeof(saved));
    assert(strstr(saved, "second_stick") == NULL);

    /* Each part alone is enough to need the schema, and comes back from the file. */
    for (int part = 0; part < NK_PSP_STICK_DIR_COUNT + 3; part++) {
        profile = def;
        if (part < NK_PSP_STICK_DIR_COUNT) profile.second_stick.control[part] = NK_PSP_BTN_SELECT + 1;
        else if (part == NK_PSP_STICK_DIR_COUNT) profile.second_stick.deadzone = 0;
        else if (part == NK_PSP_STICK_DIR_COUNT + 1) profile.second_stick.threshold = NK_SECOND_STICK_THRESHOLD_MAX;
        else profile.aim.second_stick = true;
        assert(nk_input_profile_save(&profile, path, diag, sizeof(diag)) == NK_OK);
        assert(nk_user_data_file_version(path, NK_INPUT_PROFILE_MAX_FILE_BYTES) == 8);
        assert(nk_input_profile_load(&parsed, path, diag, sizeof(diag)) == NK_OK);
        assert(memcmp(&parsed.second_stick, &profile.second_stick, sizeof(parsed.second_stick)) == 0);
        assert(parsed.aim.second_stick == profile.aim.second_stick);
        nk_input_profile_clear_second_stick(&parsed);
        assert(!nk_input_profile_uses_second_stick(&parsed));
    }
    /* One disc's is enough for the document, and the global mapping does not take it on. */
    {
        static NkInputProfileFile doc;
        nk_input_profile_file_init_default(&doc);
        assert(nk_input_profile_file_set_title(&doc, "TEST80001", &profile, diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_file_needs_schema(&doc) == 8);
        assert(nk_input_profile_needs_schema(&doc.global) == 6);
        assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
        assert(nk_input_profile_file_load(&doc, path, diag, sizeof(diag)) == NK_OK);
        assert(!nk_input_profile_uses_second_stick(&doc.global) &&
               nk_input_profile_uses_second_stick(&doc.title[0]));
    }

    profile.second_stick.control[NK_PSP_STICK_UP] = NK_PSP_BTN_TRIANGLE + 1;
    profile.second_stick.control[NK_PSP_STICK_LEFT] = NK_PSP_BTN_LEFT + 1;
    profile.aim.mouse = true;
    remove(path);
    second_stick_text(&profile, saved, sizeof(saved));
    second_stick_refused(saved, "\"up\": \"triangle\"", "\"up\": \"home\"", "home");
    second_stick_refused(saved, "\"up\": \"triangle\"", "\"up\": \"hold\"", "hold");
    second_stick_refused(saved, "\"up\": \"triangle\"", "\"up\": \"jump\"", "jump");
    second_stick_refused(saved, "\"up\": \"triangle\"", "\"up\": 3", "must be a string");
    second_stick_refused(saved, "\"up\": \"triangle\"", "\"upp\": \"triangle\"", "upp");
    second_stick_refused(saved, "\"deadzone\": 9831", "\"deadzone\": 16384", "below the threshold");
    second_stick_refused(saved, "\"deadzone\": 9831", "\"deadzone\": -1", "deadzone");
    second_stick_refused(saved, "\"threshold\": 16384", "\"threshold\": 40000", "threshold");
    second_stick_refused(saved, "\"threshold\": 16384", "\"threshold\": 1.5", "threshold");
    second_stick_refused(saved, "\"second_stick\": true", "\"second_stick\": 1", "must be boolean");
    /* A press point past the page's furthest is read as that one: at 32767 Right and Down could
     * never press, and a corner would press one way only. The dead zone stays under it. */
    {
        static const struct { int deadzone, threshold, dz, th; } held[] = {
            {9831, 32767, 9831, NK_SECOND_STICK_THRESHOLD_MAX},
            {9831, NK_SECOND_STICK_THRESHOLD_MAX, 9831, NK_SECOND_STICK_THRESHOLD_MAX},
            {30000, 32767, NK_SECOND_STICK_DEADZONE_MAX, NK_SECOND_STICK_THRESHOLD_MAX},
        };
        static char text[65536];
        for (size_t i = 0; i < sizeof(held) / sizeof(held[0]); i++) {
            const char *at = strstr(saved, "\"deadzone\": 9831");
            const char *end = at ? strchr(at, '}') : NULL;
            assert(end != NULL);
            snprintf(text, sizeof(text), "%.*s\"deadzone\": %d, \"threshold\": %d%s", (int)(at - saved), saved,
                     held[i].deadzone, held[i].threshold, end);
            assert(nk_input_profile_parse_json(&parsed, text, strlen(text), diag, sizeof(diag)) == NK_OK);
            assert(parsed.second_stick.deadzone == held[i].dz && parsed.second_stick.threshold == held[i].th);
        }
        parsed.second_stick.threshold = NK_SECOND_STICK_THRESHOLD_MAX + 1;
        assert(nk_input_profile_validate(&parsed, diag, sizeof(diag)) != NK_OK && strstr(diag, "threshold") != NULL);
    }
    profile.aim.second_stick = false;
    second_stick_text(&profile, saved, sizeof(saved));
    second_stick_refused(saved, "\"schema_version\": 8", "\"schema_version\": 7", "cannot carry second_stick");
    {
        /* The mouse's part alone, under the old version. */
        NkInputProfile mouse = def;
        mouse.aim.second_stick = true;
        second_stick_text(&mouse, saved, sizeof(saved));
        char *own = strstr(saved, "\"second_stick\": {");
        assert(own != NULL);
        char *end = strstr(own, "},");
        assert(end != NULL);
        memmove(own, end + 2, strlen(end + 2) + 1u);
        assert(nk_input_profile_parse_json(&parsed, saved, strlen(saved), diag, sizeof(diag)) == NK_OK);
        assert(parsed.aim.second_stick);
        second_stick_refused(saved, "\"schema_version\": 8", "\"schema_version\": 7",
                             "unknown aim member 'second_stick'");
    }

    /* The presses: one per direction, two on a diagonal, none within the dead zone. */
    static const int push[NK_PSP_STICK_DIR_COUNT][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    static const NkPspButton target[NK_PSP_STICK_DIR_COUNT] = {
        NK_PSP_BTN_TRIANGLE, NK_PSP_BTN_CROSS, NK_PSP_BTN_LTRIGGER, NK_PSP_BTN_RTRIGGER};
    NkSecondStick cfg = def.second_stick;
    NkSecondStickState state;
    uint32_t bit[NK_PSP_STICK_DIR_COUNT];
    memset(&state, 0, sizeof(state));
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        assert(nk_second_stick_buttons(&cfg, &state, push[d][0] * 32767, push[d][1] * 32767, 0u) == 0u);
        bit[d] = nk_psp_button_bitmask(target[d]);
    }
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) cfg.control[d] = (uint8_t)(target[d] + 1);
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        const int x = push[d][0], y = push[d][1];
        memset(&state, 0, sizeof(state));
        /* Not at the threshold, but past it; still held down to the dead zone, and let go in it. */
        assert(nk_second_stick_buttons(&cfg, &state, x * 16384, y * 16384, 0u) == 0u);
        assert(nk_second_stick_buttons(&cfg, &state, x * 16385, y * 16385, 0u) == bit[d]);
        assert(nk_second_stick_buttons(&cfg, &state, x * 16000, y * 16000, 0u) == bit[d]);
        assert(nk_second_stick_buttons(&cfg, &state, x * 9832, y * 9832, 0u) == bit[d]);
        assert(nk_second_stick_buttons(&cfg, &state, x * 9831, y * 9831, 0u) == 0u);
        assert(nk_second_stick_buttons(&cfg, &state, x * 16000, y * 16000, 0u) == 0u);
        /* Every neighbour as well, and straight across to the other side. */
        for (int n = 0; n < NK_PSP_STICK_DIR_COUNT; n++) {
            if ((n < 2) == (d < 2)) continue;
            assert(nk_second_stick_buttons(&cfg, &state, (x + push[n][0]) * 23170,
                                           (y + push[n][1]) * 23170, 0u) == (bit[d] | bit[n]));
        }
        assert(nk_second_stick_buttons(&cfg, &state, -x * 32768, -y * 32768, 0u) == bit[d ^ 1]);
    }
    /* A reset lets go, and the push that is still there presses nothing until it was centred. */
    memset(&state, 0, sizeof(state));
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, 0u) == bit[NK_PSP_STICK_RIGHT]);
    nk_second_stick_state_reset(&state);
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, 0u) == 0u);
    assert(nk_second_stick_buttons(&cfg, &state, 0, 32767, 0u) == 0u);
    assert(nk_second_stick_buttons(&cfg, &state, 9831, -9831, 0u) == 0u);
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, 0u) == bit[NK_PSP_STICK_RIGHT]);

    /* The d-pad never says two opposite ways: what is held already wins, and it comes back. */
    cfg.control[NK_PSP_STICK_LEFT] = NK_PSP_BTN_LEFT + 1;
    cfg.control[NK_PSP_STICK_RIGHT] = NK_PSP_BTN_RIGHT + 1;
    cfg.control[NK_PSP_STICK_UP] = NK_PSP_BTN_UP + 1;
    cfg.control[NK_PSP_STICK_DOWN] = NK_PSP_BTN_LEFT + 1;
    memset(&state, 0, sizeof(state));
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, NK_PSP_BTN_LEFT_BIT) == 0u);
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, 0u) == NK_PSP_BTN_RIGHT_BIT);
    assert(nk_second_stick_buttons(&cfg, &state, 32767, 0, NK_PSP_BTN_RIGHT_BIT) == NK_PSP_BTN_RIGHT_BIT);
    assert(nk_second_stick_buttons(&cfg, &state, 23170, -23170, NK_PSP_BTN_LEFT_BIT) == NK_PSP_BTN_UP_BIT);
    assert(nk_second_stick_buttons(&cfg, &state, 23170, -23170, NK_PSP_BTN_DOWN_BIT) == NK_PSP_BTN_RIGHT_BIT);
    assert(nk_second_stick_buttons(&cfg, &state, 23170, 23170, 0u) == 0u);
    assert(nk_second_stick_buttons(NULL, &state, 32767, 0, 0u) == 0u);
    assert(nk_second_stick_buttons(&cfg, NULL, 32767, 0, 0u) == 0u);

    /* The second stick is the one that does not drive the nub. */
    NkHostGamepadAxis ax, ay;
    nk_second_stick_axes(&def, &ax, &ay);
    assert(ax == NK_HOST_AXIS_RIGHTX && ay == NK_HOST_AXIS_RIGHTY);
    profile = def;
    profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis = NK_HOST_AXIS_RIGHTX;
    nk_second_stick_axes(&profile, &ax, &ay);
    assert(ax == NK_HOST_AXIS_LEFTX && ay == NK_HOST_AXIS_LEFTY);
    printf("[INPUT_PROFILE_TEST] Subtest 21 PASSED!\n");
}

static void test_versioned_profile_files(void) {
    printf("[INPUT_PROFILE_TEST] Versioned files: earlier players' profiles load, migrate "
           "and keep a backup; a newer one is kept...\n");
    assert(nk_platform_mkdir_p(VERSIONED_PROFILE_ROOT));
    const char probe[] = "{}\n";
    const char *probe_path = VERSIONED_PROFILE_ROOT "/trailing-nul.json";
    versioned_write_bytes(probe_path, probe, sizeof(probe));
    assert(!versioned_bytes_equal(probe_path, probe, sizeof(probe) - 1u));
    assert(versioned_bytes_equal(probe_path, probe, sizeof(probe)));
    remove(probe_path);
    versioned_profile_case("tests/fixtures/user_data/input_profile_v1.json", 1, 0);
    versioned_profile_case("tests/fixtures/user_data/input_profile_v2.json", 2, 1);
    versioned_profile_case("tests/fixtures/user_data/v0.0.1/input_profile.json", 3, 1);
    versioned_profile_case("tests/fixtures/user_data/v0.0.2/input_profile.json", 5, 1);
    versioned_profile_case("tests/fixtures/user_data/v0.0.3/input_profile.json", 6, 1);
    versioned_profile_case("tests/fixtures/user_data/v0.0.4/input_profile.json", 6, 1);

    /* Schema 5 -> 6 on disk: a schema 5 profile (this writer's output with no mouse button,
     * labelled 5, the members a schema 5 player wrote) loads as the same mapping, and the
     * first save keeps it byte for byte as .v5.bak and writes the current schema. */
    {
        static NkInputProfileFile doc;
        static NkInputProfileFile reloaded;
        char path[512], backup[560], diag[256];
        NkInputProfile five;
        nk_input_profile_init_default(&five);
        five.aim.mouse = true;
        five.aim.sensitivity = 300;
        snprintf(path, sizeof(path), VERSIONED_PROFILE_ROOT "/profile_synthetic_v5.json");
        snprintf(backup, sizeof(backup), "%s.v5.bak", path);
        remove(path);
        remove(backup);
        assert(nk_input_profile_save(&five, path, diag, sizeof(diag)) == NK_OK);
        size_t text_size;
        char *text = versioned_read_contents(path, &text_size);
        assert(text != NULL);
        char *version = strstr(text, "\"schema_version\": 6,");
        assert(version != NULL);
        version[strlen("\"schema_version\": ")] = '5';
        versioned_write_bytes(path, text, text_size);

        assert(nk_input_profile_file_load(&doc, path, diag, sizeof(diag)) == NK_OK);
        assert(doc.schema_version == NK_INPUT_PROFILE_SCHEMA_VERSION);
        assert(memcmp(doc.global.psp_keys, five.psp_keys, sizeof(five.psp_keys)) == 0);
        assert(memcmp(doc.global.stick_keys, five.stick_keys, sizeof(five.stick_keys)) == 0);
        assert(memcmp(&doc.global.aim, &five.aim, sizeof(five.aim)) == 0);

        assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_OK);
        assert(versioned_bytes_equal(backup, text, text_size));
        char *saved = versioned_read(path);
        assert(saved != NULL && strstr(saved, "\"schema_version\": 6,") != NULL);
        assert(nk_input_profile_file_load(&reloaded, path, diag, sizeof(diag)) == NK_OK);
        assert(memcmp(&reloaded.global, &doc.global, sizeof(doc.global)) == 0);
        free(text);
        free(saved);
        remove(backup);
        remove(path);
    }

    /* A newer player's profile is refused by name, and a save leaves it as it is. */
    char newer[160];
    snprintf(newer, sizeof(newer),
             "{\"schema_version\": %d, \"device\": {\"guid\": \"g\", \"name_hint\": \"n\"},"
             " \"a_later_member\": []}\n", NK_INPUT_PROFILE_SCHEMA_VERSION + 1);
    char newer_field[40];
    snprintf(newer_field, sizeof(newer_field), "schema_version %d",
             NK_INPUT_PROFILE_SCHEMA_VERSION + 1);
    const char *path = VERSIONED_PROFILE_ROOT "/profile_newer.json";
    char diag[256];
    static NkInputProfileFile doc;
    versioned_write(path, newer);
    assert(nk_input_profile_file_load(&doc, path, diag, sizeof(diag)) == NK_ERROR_NEWER_SCHEMA);
    assert(strstr(diag, "newer Nakagawa") != NULL);
    nk_input_profile_file_init_default(&doc);
    assert(nk_input_profile_file_save(&doc, path, diag, sizeof(diag)) == NK_ERROR_NEWER_SCHEMA);
    assert(strstr(diag, newer_field) != NULL);
    assert(versioned_bytes_equal(path, newer, strlen(newer)));

    /* A profile that is there but cannot be read is never replaced: its version is
     * unknown and may be a newer player's. No memory to read it into, and (on
     * Windows) a sharing violation on open, stand in for a failed open or read. */
    long found = 0;
    assert(nk_user_data_prepare_replace(path, NK_INPUT_PROFILE_SCHEMA_VERSION,
                                        SIZE_MAX / 2u, &found) == NK_ERROR_IO);
    assert(found == NK_USER_DATA_VERSION_IO_FAILED);
#if defined(_WIN32) || defined(_WIN64)
    HANDLE locked = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, NULL);
    assert(locked != INVALID_HANDLE_VALUE);
    found = 0;
    assert(nk_user_data_prepare_replace(path, NK_INPUT_PROFILE_SCHEMA_VERSION,
                                        NK_INPUT_PROFILE_MAX_FILE_BYTES, &found) ==
           NK_ERROR_IO);
    assert(found == NK_USER_DATA_VERSION_IO_FAILED);
    assert(CloseHandle(locked));
#endif
    assert(versioned_bytes_equal(path, newer, strlen(newer)));
    remove(path);

    /* The reader cannot establish the version. Keep the original at its own path. */
    {
        const char *large_path = VERSIONED_PROFILE_ROOT "/profile_oversize.json";
        const char *large_backup =
            VERSIONED_PROFILE_ROOT "/profile_oversize.json.unreadable.bak";
        size_t padding = (size_t)NK_INPUT_PROFILE_MAX_FILE_BYTES + 64u;
        char *large = (char *)malloc(padding + 128u);
        assert(large != NULL);
        int head = snprintf(large, 128u, "{\"schema_version\": %d, \"padding\": \"",
                            NK_INPUT_PROFILE_SCHEMA_VERSION + 1);
        assert(head > 0 && head < 100);
        memset(large + head, 'x', padding);
        memcpy(large + (size_t)head + padding, "\"}\n", 4u);
        remove(large_backup);
        versioned_write(large_path, large);
        nk_input_profile_file_init_default(&doc);
        assert(nk_input_profile_file_save(&doc, large_path, diag, sizeof(diag)) == NK_ERROR_IO);
        assert(versioned_bytes_equal(large_path, large, strlen(large)));
        assert(!nk_platform_file_exists(large_backup));
        free(large);
        remove(large_backup);
        remove(large_path);
    }
    printf("[INPUT_PROFILE_TEST] Versioned files PASSED!\n");
}

/* -----------------------------------------------------------------------------
 * Every document the loader accepts saves to a file the loader accepts again, with the
 * same mapping: a "trigger:" binding on a stick axis, control characters in guid and
 * name_hint, and a guid or name_hint longer than its field that ends in a multi-byte
 * character. Before, each of these saved a file the next load refused whole, which
 * reset the global and every per-title mapping to the defaults.
 * -------------------------------------------------------------------------- */

static void expect_save_reload(const char *label, const NkInputProfileFile *doc,
                               NkInputProfileFile *back) {
    const char *path = SR_SELFTEST_BUILD_ROOT "/test_saved_strings_read_back.json";
    char why[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    why[0] = '\0';
    assert(nk_input_profile_file_save(doc, path, why, sizeof(why)) == NK_OK);
    why[0] = '\0';
    NkResult res = nk_input_profile_file_load(back, path, why, sizeof(why));
    if (res != NK_OK) {
        printf("  %s: the saved file was refused on reload: %s\n", label, why);
        assert(0 && "a saved profile must load again");
    }
    remove(path);
}

static void test_saved_strings_read_back(void) {
    printf("[INPUT_PROFILE_TEST] Saved bindings and device strings read back...\n");
    NkInputProfileFile doc;
    NkInputProfileFile back;
    size_t len;

    /* A trigger binding on a stick axis keeps its "trigger:" prefix when saved. */
    len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                     "\"psp_bindings\": [ { \"control\": \"cross\", \"primary\": \"trigger:rightx\" } ]",
                     NULL);
    expect_accepted("trigger on a stick axis", s_hostile_doc, len, &doc);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_HOST_TRIGGER);
    assert(doc.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_AXIS_RIGHTX);
    expect_save_reload("trigger on a stick axis", &doc, &back);
    assert(back.global.psp_buttons[NK_PSP_BTN_CROSS].primary.type == NK_BINDING_HOST_TRIGGER);
    assert(back.global.psp_buttons[NK_PSP_BTN_CROSS].primary.index == NK_HOST_AXIS_RIGHTX);
    /* The trigger axes themselves still save as the bare name, which reads back. */
    len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), NULL, NULL,
                     "\"psp_bindings\": [ { \"control\": \"ltrigger\", \"primary\": \"left_trigger\" } ]",
                     NULL);
    expect_accepted("bare trigger axis", s_hostile_doc, len, &doc);
    expect_save_reload("bare trigger axis", &doc, &back);
    assert(back.global.psp_buttons[NK_PSP_BTN_LTRIGGER].primary.type == NK_BINDING_HOST_TRIGGER);
    assert(back.global.psp_buttons[NK_PSP_BTN_LTRIGGER].primary.index == NK_HOST_AXIS_LEFT_TRIGGER);

    /* Control characters the loader decodes from escapes are escaped again. */
    len = render_doc(s_hostile_doc, sizeof(s_hostile_doc),
                     "\"device\": { \"guid\": \"g\\u001fh\", "
                     "\"name_hint\": \"a\\u0001b\\bc\\fd\\u007fe\" }",
                     NULL, NULL, NULL);
    expect_accepted("control characters in device strings", s_hostile_doc, len, &doc);
    assert(strcmp(doc.global.guid, "g\x1fh") == 0);
    assert(strcmp(doc.global.name_hint, "a\x01" "b\bc\fd\x7f" "e") == 0);
    expect_save_reload("control characters in device strings", &doc, &back);
    assert(strcmp(back.global.guid, doc.global.guid) == 0);
    assert(strcmp(back.global.name_hint, doc.global.name_hint) == 0);

    /* A value longer than its field is cut before the character that does not fit. */
    {
        char guid[NK_INPUT_GUID_MAX_LEN + 8];
        char name[NK_INPUT_NAME_HINT_MAX_LEN + 8];
        char device[512];
        fill_repeat(guid, sizeof(guid), 'g', NK_INPUT_GUID_MAX_LEN - 2);
        strcat(guid, "\xe2\x82\xac"); /* ends at byte 65 of a 63-byte field */
        fill_repeat(name, sizeof(name), 'n', NK_INPUT_NAME_HINT_MAX_LEN - 2);
        strcat(name, "\xc3\xa4"); /* ends at byte 128 of a 127-byte field */
        int n = snprintf(device, sizeof(device),
                         "\"device\": { \"guid\": \"%s\", \"name_hint\": \"%s\" }", guid, name);
        assert(n > 0 && (size_t)n < sizeof(device));
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), device, NULL, NULL, NULL);
        expect_accepted("over-long multi-byte device strings", s_hostile_doc, len, &doc);
        assert(strlen(doc.global.guid) == NK_INPUT_GUID_MAX_LEN - 2);
        assert(strspn(doc.global.guid, "g") == NK_INPUT_GUID_MAX_LEN - 2);
        assert(strlen(doc.global.name_hint) == NK_INPUT_NAME_HINT_MAX_LEN - 2);
        assert(strspn(doc.global.name_hint, "n") == NK_INPUT_NAME_HINT_MAX_LEN - 2);
        expect_save_reload("over-long multi-byte device strings", &doc, &back);
        assert(strcmp(back.global.guid, doc.global.guid) == 0);
        assert(strcmp(back.global.name_hint, doc.global.name_hint) == 0);

        /* A whole character that fits is kept. */
        fill_repeat(name, sizeof(name), 'n', NK_INPUT_NAME_HINT_MAX_LEN - 3);
        strcat(name, "\xc3\xa4");
        n = snprintf(device, sizeof(device),
                     "\"device\": { \"guid\": \"g\", \"name_hint\": \"%s\" }", name);
        assert(n > 0 && (size_t)n < sizeof(device));
        len = render_doc(s_hostile_doc, sizeof(s_hostile_doc), device, NULL, NULL, NULL);
        expect_accepted("multi-byte name_hint that fits", s_hostile_doc, len, &doc);
        assert(strcmp(doc.global.name_hint, name) == 0);
    }

    printf("[INPUT_PROFILE_TEST] Saved bindings and device strings read back PASSED!\n");
}

/* Both SDL consumers use this policy, including when scanning surviving devices. */
static void test_pad_selection(void) {
    const NkPadCandidate none = {0};
    const NkPadCandidate remote = {1, 0, 0}, single = {2, 1, 0};
    const NkPadCandidate stick = {3, 2, 0}, hat = {4, 0, 1};
    const NkPadCandidate invalid = {0, 6, 1};
    assert(!nk_pad_is_controller(invalid));
    assert(!nk_pad_should_select(none, invalid));
    assert(nk_pad_should_select(none, remote));
    assert(!nk_pad_should_select(remote, single));
    assert(nk_pad_should_select(single, stick));
    assert(nk_pad_should_select(remote, hat));
    assert(!nk_pad_should_select(remote, invalid));
    assert(!nk_pad_should_select(stick, remote));
    assert(!nk_pad_should_select(hat, stick));
    assert(!nk_pad_should_select(stick, hat));
    assert(!nk_pad_should_select(remote, (NkPadCandidate){remote.id, 2, 0}));

    /* Every controller stays open beside the selected one (#4982); a remote only when it is
     * selected, alone, so a controller still replaces it and no remote plays beside one. */
    assert(nk_pad_should_keep_open(stick, hat));
    assert(nk_pad_should_keep_open(hat, stick));
    assert(nk_pad_should_keep_open(none, stick));
    assert(nk_pad_should_keep_open(remote, stick));
    assert(nk_pad_should_keep_open(none, remote));
    assert(!nk_pad_should_keep_open(stick, remote));
    assert(!nk_pad_should_keep_open(remote, single));
    assert(!nk_pad_should_keep_open(stick, invalid));

    /* A press queued by the remote after the controller took over, closing it, is stale
     * (#4517); a press from any open pad, the selected one or not (#4982), and one that names
     * no device, are not. */
    assert(nk_pad_event_from_closed_pad(false, remote.id));
    assert(!nk_pad_event_from_closed_pad(true, stick.id));
    assert(!nk_pad_event_from_closed_pad(true, hat.id));
    assert(!nk_pad_event_from_closed_pad(false, 0));
    assert(!nk_pad_event_from_closed_pad(true, 0));

    /* A stick or trigger pushed halfway, either way, uses its pad as a press does (#4982);
     * short of halfway, as a resting stick's drift, it does not. */
    assert(nk_pad_axis_claims_use(16384));
    assert(nk_pad_axis_claims_use(-16384));
    assert(nk_pad_axis_claims_use(32767));
    assert(nk_pad_axis_claims_use(-32768));
    assert(!nk_pad_axis_claims_use(16383));
    assert(!nk_pad_axis_claims_use(-16383));
    assert(!nk_pad_axis_claims_use(0));
}

/* ---- <config>/gamecontrollerdb.txt (#2576) ---- */

typedef struct {
    int calls;
    char lines[16][256];
    const char *refuse;   /* a line that has this is refused, as SDL_AddGamepadMapping's -1 is */
} FakePadMappings;

static const char *fake_add_mapping(void *user, const char *line) {
    FakePadMappings *fake = (FakePadMappings *)user;
    if (fake->calls < 16) snprintf(fake->lines[fake->calls], sizeof(fake->lines[0]), "%s", line);
    fake->calls++;
    return fake->refuse && strstr(line, fake->refuse) ? "Couldn't parse\n\x1b[31m it" : NULL;
}

static size_t read_bytes(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "rb");
    assert(f);
    const size_t len = fread(out, 1u, cap - 1u, f);
    assert(fclose(f) == 0);
    out[len] = '\0';
    return len;
}

static int load_mappings(const char *path, FakePadMappings *fake, char *log, size_t log_size) {
    const char *log_path = SR_SELFTEST_BUILD_ROOT "/pad_mappings_test.log";
    FILE *f = fopen(log_path, "wb");
    assert(f);
    fake->calls = 0;
    const int taken = nk_pad_mappings_load(path, "Linux", fake_add_mapping, fake, f, "test: ");
    assert(fclose(f) == 0);
    (void)read_bytes(log_path, log, log_size);
    remove(log_path);
    return taken;
}

#define GUID_A "030000001234000001000000aabbccdd"
#define GUID_B "030000005678000001000000aabbccdd"

/* The file may hold anything: only whole mappings for this platform reach SDL, and the log names
 * what does not. With no file SDL's mapping function is never called. */
static void test_pad_mappings_load(void) {
    static FakePadMappings fake;
    static char log[4096];
    const char *path = SR_SELFTEST_BUILD_ROOT "/gamecontrollerdb_load_test.txt";
    printf("[INPUT_PROFILE_TEST] gamecontrollerdb.txt: what reaches SDL...\n");
    remove(path);
    assert(load_mappings(path, &fake, log, sizeof(log)) == 0);
    assert(fake.calls == 0 && log[0] == '\0');

    static const char text[] =
        "\xEF\xBB\xBF# My controllers\r\n"
        "\r\n"
        GUID_A ",Pad A,a:b0,platform:Linux,\r\n"
        GUID_A ",Pad A,a:b9,platform:Windows,\r\n"
        "just some words\r\n"
        GUID_B ",Pad B,a:b1,\r\n"
        GUID_B ",Refused,a:b2,platform:Linux,\r\n"
        "\0\0\0,\0,\r\n"
        GUID_B ",No line end,a:b3,platform:Linux,";
    write_bytes(path, text, sizeof(text) - 1u);
    fake.refuse = "Refused";
    assert(load_mappings(path, &fake, log, sizeof(log)) == 3);
    assert(fake.calls == 4);
    assert(strcmp(fake.lines[0], GUID_A ",Pad A,a:b0,platform:Linux,") == 0);
    assert(strcmp(fake.lines[1], GUID_B ",Pad B,a:b1,") == 0);
    assert(strcmp(fake.lines[3], GUID_B ",No line end,a:b3,platform:Linux,") == 0);
    assert(strstr(log, "test: gamecontrollerdb.txt line 5 is not used: no GUID and name\n"));
    assert(strstr(log, "test: gamecontrollerdb.txt line 7 is not used: Couldn't parse??[31m it\n"));
    assert(strstr(log, "line 8 is not used: not text\n"));
    assert(!strstr(log, "line 4"));
    fake.refuse = NULL;

    /* A line longer than any mapping, and a file of nothing but bad lines. */
    {
        static char big[NK_PAD_MAPPING_LINE_MAX * 2];
        int n = snprintf(big, sizeof(big), "%s,Long,a:b0,", GUID_A);
        memset(big + n, 'x', NK_PAD_MAPPING_LINE_MAX);
        write_bytes(path, big, (size_t)n + NK_PAD_MAPPING_LINE_MAX);
        assert(load_mappings(path, &fake, log, sizeof(log)) == 0 && fake.calls == 0);
        assert(strstr(log, "line 1 is not used: too long\n"));
        memset(big, '\n', sizeof(big));
        for (size_t i = 0; i < 40u; i += 2u) big[i] = 'z';
        write_bytes(path, big, 40u);
        assert(load_mappings(path, &fake, log, sizeof(log)) == 0 && fake.calls == 0);
        assert(strstr(log, "line 8 is not used") && !strstr(log, "line 9 is not used"));
        assert(strstr(log, "test: gamecontrollerdb.txt: 12 more lines are not used\n"));
    }

    /* Too large to be one, or no file at all: refused whole, by name. */
    {
        FILE *f = fopen(path, "wb");
        assert(f && fseek(f, NK_PAD_MAPPINGS_MAX_BYTES, SEEK_SET) == 0 && fputc('\n', f) == '\n');
        assert(fclose(f) == 0);
        assert(load_mappings(path, &fake, log, sizeof(log)) == -1 && fake.calls == 0);
        assert(strstr(log, "gamecontrollerdb.txt is not used: it is larger than 4 MB\n"));
        char diag[160];
        assert(nk_pad_mappings_save(path, GUID_A ",Pad,a:b0,", diag, sizeof(diag)) != NK_OK);
        assert(strstr(diag, "larger than 4 MB"));
        remove(path);
    }
    assert(load_mappings(SR_SELFTEST_BUILD_ROOT, &fake, log, sizeof(log)) == -1 && fake.calls == 0);
    assert(strstr(log, "gamecontrollerdb.txt is not used: "));
}

/* A controller set up again takes its old line's place; everything else in the file stays, byte
 * for byte. */
static void test_pad_mappings_replace(void) {
    static const struct { const char *text, *line, *expected; } cases[] = {
        {"", GUID_A ",Pad,a:b0,platform:Linux,", GUID_A ",Pad,a:b0,platform:Linux,\n"},
        {"# mine", GUID_A ",Pad,a:b0,", "# mine\n" GUID_A ",Pad,a:b0,\n"},
        /* The same GUID in capitals, its second line, and the lines around them. */
        {"# one\n" "030000001234000001000000AABBCCDD,Old,a:b5,platform:Linux,\n"
         GUID_B ",Other,a:b1,platform:Linux,\n\n" GUID_A ",Older,a:b6,\n# end",
         GUID_A ",Pad,a:b0,platform:Linux,",
         "# one\n" GUID_A ",Pad,a:b0,platform:Linux,\n" GUID_B ",Other,a:b1,platform:Linux,\n\n# end"},
        /* Another platform's line of the same controller, and a comment that quotes it. */
        {"#" GUID_A ",Pad,a:b9,\r\n" GUID_A ",Pad,a:b9,platform:Windows,\r\n",
         GUID_A ",Pad,a:b0,platform:Linux,",
         "#" GUID_A ",Pad,a:b9,\r\n" GUID_A ",Pad,a:b9,platform:Windows,\r\n"
         GUID_A ",Pad,a:b0,platform:Linux,\r\n"},
        {"\xEF\xBB\xBF" GUID_A ",Old,a:b5,platform:Linux,", GUID_A ",Pad,a:b0,platform:Linux,",
         "\xEF\xBB\xBF" GUID_A ",Pad,a:b0,platform:Linux,"},
    };
    printf("[INPUT_PROFILE_TEST] gamecontrollerdb.txt: a controller's line is replaced...\n");
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        size_t len = 0u;
        char *out = nk_pad_mappings_replace(cases[i].text, strlen(cases[i].text), cases[i].line, &len);
        assert(out && len == strlen(cases[i].expected) && memcmp(out, cases[i].expected, len) == 0);
        free(out);
    }
    size_t len = 0u;
    assert(!nk_pad_mappings_replace("", 0u, "", &len) && !nk_pad_mappings_replace("", 0u, "# x", &len));
    assert(!nk_pad_mappings_replace("", 0u, GUID_A ",Two,a:b0,\n" GUID_B ",Lines,", &len));

    const char *path = SR_SELFTEST_BUILD_ROOT "/gamecontrollerdb_save_test.txt";
    char diag[160], text[1024];
    static FakePadMappings fake;
    static char log[1024];
    remove(path);
    assert(!nk_pad_mappings_has(path, GUID_A, "Linux"));
    assert(nk_pad_mappings_save(path, GUID_A ",Pad,a:b0,platform:Linux,", diag, sizeof(diag)) == NK_OK);
    assert(nk_pad_mappings_save(path, GUID_B ",Pad 2,a:b1,platform:Linux,", diag, sizeof(diag)) == NK_OK);
    assert(nk_pad_mappings_save(path, GUID_A ",Pad,a:b7,platform:Linux,", diag, sizeof(diag)) == NK_OK);
    assert(diag[0] == '\0');
    (void)read_bytes(path, text, sizeof(text));
    assert(strcmp(text, GUID_A ",Pad,a:b7,platform:Linux,\n" GUID_B ",Pad 2,a:b1,platform:Linux,\n") == 0);
    assert(nk_pad_mappings_has(path, GUID_A, "Linux") && nk_pad_mappings_has(path, GUID_B, "Linux"));
    assert(!nk_pad_mappings_has(path, GUID_A, "Windows"));
    assert(!nk_pad_mappings_has(path, "0300000099990000010000000000", "Linux"));
    assert(load_mappings(path, &fake, log, sizeof(log)) == 2 && log[0] == '\0');
    assert(!nk_platform_file_exists(SR_SELFTEST_BUILD_ROOT "/gamecontrollerdb_save_test.txt.tmp"));
    remove(path);
    assert(nk_pad_mappings_save(SR_SELFTEST_BUILD_ROOT "/no such folder/x.txt", GUID_A ",Pad,a:b0,",
                                diag, sizeof(diag)) != NK_OK && diag[0] != '\0');
    assert(nk_pad_mappings_path(text, sizeof(text)) == NK_OK &&
           strcmp(text + strlen(text) - strlen("gamecontrollerdb.txt"), "gamecontrollerdb.txt") == 0);
    assert(nk_pad_mappings_path(text, 4u) != NK_OK && text[0] == '\0');

    /* A portable game's startup must not create the host's settings folder (#5866). */
    const char *unused = SR_SELFTEST_BUILD_ROOT "/input-path-probe";
    assert(nk_platform_set_app_data_dir_override(unused));
    assert(nk_pad_mappings_path(text, sizeof(text)) == NK_OK);
    assert(!nk_platform_dir_exists(unused));
    const char *mapping = GUID_A ",Pad,a:b0,platform:Linux,";
    assert(nk_pad_mappings_save(text, mapping, diag, sizeof(diag)) == NK_OK);
    assert(load_mappings(text, &fake, log, sizeof(log)) == 1);
    assert(strcmp(fake.lines[0], mapping) == 0);
    assert(nk_remove_utf8(text) == 0);
#if !defined(_WIN32)
    struct stat made;
    assert(stat(SR_SELFTEST_BUILD_ROOT "/input-path-probe/config", &made) == 0 && (made.st_mode & 077) == 0);
#endif
    assert(nk_platform_remove_empty_dir(SR_SELFTEST_BUILD_ROOT "/input-path-probe/config"));
#if !defined(_WIN32)
    /* The folder may be a link the user made to one of their own. */
    assert(nk_platform_mkdir_p(SR_SELFTEST_BUILD_ROOT "/input-path-probe/own"));
    assert(symlink("own", SR_SELFTEST_BUILD_ROOT "/input-path-probe/config") == 0);
    assert(nk_pad_mappings_save(text, mapping, diag, sizeof(diag)) == NK_OK);
    assert(load_mappings(SR_SELFTEST_BUILD_ROOT "/input-path-probe/own/gamecontrollerdb.txt", &fake,
                         log, sizeof(log)) == 1);
    assert(nk_remove_utf8(text) == 0);
    assert(nk_platform_remove_empty_dir(SR_SELFTEST_BUILD_ROOT "/input-path-probe/own"));
    /* A link to nothing is no folder. */
    assert(nk_pad_mappings_save(text, mapping, diag, sizeof(diag)) == NK_ERROR_IO && diag[0] != '\0');
    assert(unlink(SR_SELFTEST_BUILD_ROOT "/input-path-probe/config") == 0);
#endif
    assert(nk_platform_remove_empty_dir(unused));
    assert(nk_platform_set_app_data_dir_override(NULL));
}

/* B held on the launcher's Controls page: once, after a second, and only from the pad that
 * pressed it. */
static void test_pad_hold(void) {
    NkPadHold hold = {0};
    assert(!nk_pad_hold_due(&hold, 3, 5000));
    nk_pad_hold_press(&hold, 3, 5000);
    assert(!nk_pad_hold_due(&hold, 3, 5000));
    assert(!nk_pad_hold_due(&hold, 3, 5000 + NK_PAD_HOLD_MS - 1));
    assert(nk_pad_hold_due(&hold, 3, 5000 + NK_PAD_HOLD_MS));
    assert(!nk_pad_hold_due(&hold, 3, 5000 + 2 * NK_PAD_HOLD_MS));

    /* Let go in time, and pressed again: the second starts afresh. */
    nk_pad_hold_press(&hold, 3, 10000);
    hold.down = false;
    assert(!nk_pad_hold_due(&hold, 3, 10000 + NK_PAD_HOLD_MS));
    nk_pad_hold_press(&hold, 3, 10900);
    assert(!nk_pad_hold_due(&hold, 3, 10000 + NK_PAD_HOLD_MS));
    assert(nk_pad_hold_due(&hold, 3, 10900 + NK_PAD_HOLD_MS));

    /* The pad goes, or another takes over, while the button is down: no release comes. */
    nk_pad_hold_press(&hold, 3, 20000);
    assert(!nk_pad_hold_due(&hold, 0, 20500));
    assert(!nk_pad_hold_due(&hold, 3, 20000 + NK_PAD_HOLD_MS));
    nk_pad_hold_press(&hold, 3, 30000);
    assert(!nk_pad_hold_due(&hold, 4, 30000 + NK_PAD_HOLD_MS));
    assert(!hold.down);
}

int main(void) {
    /* Unbuffered: a failing case names itself on stdout, and the harness reads
     * that line even when the run aborts on the assert that follows. */
    setbuf(stdout, NULL);

    printf("=================================================================\n");
    printf("Starting Nakagawa Host Input Profile & Calibration Test Suite\n");
    printf("=================================================================\n");

    test_pad_selection();
    test_pad_mappings_load();
    test_pad_mappings_replace();
    test_pad_hold();
    test_default_equals_current_mapping();
    test_deadzone_and_inversion_vectors();
    test_stick_byte_rounding_is_symmetric();
    test_strict_load_failures();
    test_future_version_refused();
    test_conflict_detection();
    test_save_load_round_trip();
#if defined(_WIN32) || defined(_WIN64)
    test_a_write_lost_in_the_middle_keeps_the_file();
#endif
    test_per_title_selection_and_fallback();
    test_schema_one_migration();
    test_per_title_fail_closed();
    test_hostile_documents_fail_closed();
    test_hostile_profile_file_loader();
    test_unbound_control_fails_closed();
    test_psp_button_bitmask();
    test_overlay_input_gate();
    test_keyboard_bindings();
    test_stick_keys();
    test_source_thresholds();
    test_mouse_aim();
    test_mouse_buttons();
    test_touch_pad_schema();
    test_second_stick();
    test_versioned_profile_files();
    test_saved_strings_read_back();

    printf("=================================================================\n");
    printf("ALL HOST INPUT PROFILE TESTS PASSED SUCCESSFULLY!\n");
    printf("=================================================================\n");
    return 0;
}
