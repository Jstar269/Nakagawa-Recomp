/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#define _POSIX_C_SOURCE 200809L

#include "nk_input_profile.h"
#include "nk_json.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_user_data_schema.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* -----------------------------------------------------------------------------
 * String Helpers
 * -------------------------------------------------------------------------- */

static void diag_set(char *buf, size_t sz, const char *fmt, ...) {
    if (!buf || sz == 0) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sz, fmt, ap);
    va_end(ap);
}

/* Match whole family labels only. A custom SDL mapping can name a more specific pad. */
static bool controller_name_is_generic(const char *name) {
    static const char *const generic[] = {
        "Controller", "Gamepad", "Generic Controller", "Generic Gamepad", "USB Gamepad",
        "Wireless Controller", "Pro Controller", "PS4 Controller", "PS5 Controller",
        "Xbox Controller", "Xbox One Wireless Controller",
        "Xbox Wireless Controller", "Xbox One Controller", "Xbox One Game Controller",
        "Xbox Elite Wireless Controller"
    };
    if (!name || !name[0]) return true;
    for (size_t i = 0; i < sizeof(generic) / sizeof(*generic); ++i)
        if (strcmp(name, generic[i]) == 0) return true;
    return false;
}

bool nk_pad_needs_model(const char *name, uint16_t vendor, uint16_t product) {
    return vendor == 0x045e && product == 0x02ff && controller_name_is_generic(name);
}

uint16_t nk_pad_listed_product(uint16_t vendor, uint16_t product,
                               const uint16_t *vendors, const uint16_t *products,
                               size_t listed, size_t pads) {
    if (!nk_pad_needs_model(NULL, vendor, product) || pads != 1 || !vendors || !products)
        return product;
    uint16_t found = 0;
    for (size_t i = 0; i < listed; ++i) {
        if (!vendors[i] || !products[i]) return product;
        if (vendors[i] != vendor) continue;
        if (found) return product;
        found = products[i];
    }
    return found ? found : product;
}

const char *nk_pad_model_name(const char *name, uint16_t vendor, uint16_t product) {
    /* IDs from SDL release-3.4.22, src/joystick/controller_list.h.
       No Elite ID distinguishes Core. XInput's 045e:02ff identifies no model. */
    static const struct {
        uint16_t vendor, product;
        const char *model;
    } models[] = {
        {0x045e, 0x0b00, "Xbox Elite Series 2"},
        {0x045e, 0x0b05, "Xbox Elite Series 2"},
        {0x045e, 0x0b22, "Xbox Elite Series 2"},
        {0x045e, 0x0b12, "Xbox Series Controller"},
        {0x045e, 0x0b13, "Xbox Series Controller"},
        {0x054c, 0x05c4, "DualShock 4"},
        {0x054c, 0x09cc, "DualShock 4"},
        {0x054c, 0x0ba0, "DualShock 4"},   /* through Sony's USB wireless adapter */
        {0x054c, 0x0ce6, "DualSense"},
        {0x054c, 0x0df2, "DualSense Edge"},
        {0x057e, 0x2009, "Nintendo Switch Pro Controller"}
    };
    if (!controller_name_is_generic(name)) return name;
    for (size_t i = 0; i < sizeof(models) / sizeof(*models); ++i)
        if (vendor == models[i].vendor && product == models[i].product) return models[i].model;
    return name ? name : "";
}

/* A pad can report any bytes as its name. Control characters, bytes that are not UTF-8 and blanks
   at the ends are left out, so a name can't write a line of its own into the log. */
static void copy_pad_name(char *out, size_t size, const char *name) {
    size_t left = strlen(name), used = 0, end = 0;
    while (left) {
        const unsigned char *at = (const unsigned char *)name;
        size_t width = nk_utf8_char_len(at, left, NK_UTF8_REJECT_C1);
        const bool shown = width && *at >= 0x20u && *at != 0x7fu && (used || *at != ' ');
        if (!width) width = 1;
        if (shown) {
            if (used + width >= size) break;
            memcpy(out + used, name, width);
            used += width;
            if (*at != ' ') end = used;
        }
        name += width;
        left -= width;
    }
    out[end] = '\0';
}

/* Two names are the same when they look the same, so each is cleaned before it is compared. */
static const char *pad_label(const NkPadIdentity *pad, char *buf, size_t size) {
    copy_pad_name(buf, size, pad->name ? pad->name : "");
    return nk_pad_model_name(buf, pad->vendor, pad->product);
}

void nk_pad_display_name(NkPadIdentity pad, const NkPadIdentity *peers, size_t count,
                         const char *fallback, char *out, size_t size) {
    char own[NK_PAD_LABEL_SIZE], other[NK_PAD_LABEL_SIZE];
    const char *name = pad_label(&pad, own, sizeof(own));
    size_t number = 1;
    bool duplicate = false;
    for (size_t i = 0; i < count; ++i) {
        if (peers[i].id == pad.id || strcmp(name, pad_label(&peers[i], other, sizeof(other))) != 0) continue;
        duplicate = true;
        if (peers[i].id < pad.id) ++number;
    }
    int prefix = duplicate ? snprintf(out, size, "#%zu ", number) : 0;
    if (prefix < 0 || (size_t)prefix >= size) return;
    copy_pad_name(out + prefix, size - prefix, duplicate && !name[0] ? fallback : name);
}

/* -----------------------------------------------------------------------------
 * Name Registries
 * -------------------------------------------------------------------------- */

static const struct {
    NkPspButton btn;
    const char *name;
    uint32_t mask;
} kPspButtons[] = {
    { NK_PSP_BTN_SELECT,   "select",   0x0001 },
    { NK_PSP_BTN_START,    "start",    0x0008 },
    { NK_PSP_BTN_UP,       "up",       0x0010 },
    { NK_PSP_BTN_RIGHT,    "right",    0x0020 },
    { NK_PSP_BTN_DOWN,     "down",     0x0040 },
    { NK_PSP_BTN_LEFT,     "left",     0x0080 },
    { NK_PSP_BTN_LTRIGGER, "ltrigger", 0x0100 },
    { NK_PSP_BTN_RTRIGGER, "rtrigger", 0x0200 },
    { NK_PSP_BTN_TRIANGLE, "triangle", 0x1000 },
    { NK_PSP_BTN_CIRCLE,   "circle",   0x2000 },
    { NK_PSP_BTN_CROSS,    "cross",    0x4000 },
    { NK_PSP_BTN_SQUARE,   "square",   0x8000 },
    { NK_PSP_BTN_HOME,     "home",     0x010000 },
    { NK_PSP_BTN_HOLD,     "hold",     0x020000 }
};

static const struct {
    NkPspStickDir dir;
    const char *name;
} kPspStickDirs[] = {
    { NK_PSP_STICK_UP,    "stick_up" },
    { NK_PSP_STICK_DOWN,  "stick_down" },
    { NK_PSP_STICK_LEFT,  "stick_left" },
    { NK_PSP_STICK_RIGHT, "stick_right" }
};

/* The keyboard controls are the 14 buttons followed by the 4 stick directions. A key
 * drives at most one of them, so validation and the JSON parser number them in one
 * space: 0..NK_PSP_BTN_COUNT-1 are buttons, then the stick directions. */
#define NK_KEY_CONTROL_COUNT (NK_PSP_BTN_COUNT + NK_PSP_STICK_DIR_COUNT)

static const NkKeyBinding *key_control_binding(const NkInputProfile *profile, int control) {
    return control < NK_PSP_BTN_COUNT ? &profile->psp_keys[control]
                                      : &profile->stick_keys[control - NK_PSP_BTN_COUNT];
}

static const char *key_control_name(int control) {
    return control < NK_PSP_BTN_COUNT
               ? nk_psp_button_name((NkPspButton)control)
               : nk_psp_stick_dir_name((NkPspStickDir)(control - NK_PSP_BTN_COUNT));
}

static const struct {
    NkPspAxis axis;
    const char *name;
} kPspAxes[] = {
    { NK_PSP_AXIS_ANALOG_X, "analog_x" },
    { NK_PSP_AXIS_ANALOG_Y, "analog_y" }
};

static const struct {
    NkHostGamepadButton btn;
    const char *name;
} kHostButtons[] = {
    { NK_HOST_BUTTON_SOUTH,          "south" },
    { NK_HOST_BUTTON_EAST,           "east" },
    { NK_HOST_BUTTON_WEST,           "west" },
    { NK_HOST_BUTTON_NORTH,          "north" },
    { NK_HOST_BUTTON_BACK,           "back" },
    { NK_HOST_BUTTON_GUIDE,          "guide" },
    { NK_HOST_BUTTON_START,          "start" },
    { NK_HOST_BUTTON_LEFT_STICK,     "left_stick" },
    { NK_HOST_BUTTON_RIGHT_STICK,    "right_stick" },
    { NK_HOST_BUTTON_LEFT_SHOULDER,  "left_shoulder" },
    { NK_HOST_BUTTON_RIGHT_SHOULDER, "right_shoulder" },
    { NK_HOST_BUTTON_DPAD_UP,        "dpad_up" },
    { NK_HOST_BUTTON_DPAD_DOWN,      "dpad_down" },
    { NK_HOST_BUTTON_DPAD_LEFT,      "dpad_left" },
    { NK_HOST_BUTTON_DPAD_RIGHT,     "dpad_right" },
    { NK_HOST_BUTTON_MISC1,          "misc1" },
    { NK_HOST_BUTTON_RIGHT_PADDLE1,  "right_paddle1" },
    { NK_HOST_BUTTON_LEFT_PADDLE1,   "left_paddle1" },
    { NK_HOST_BUTTON_RIGHT_PADDLE2,  "right_paddle2" },
    { NK_HOST_BUTTON_LEFT_PADDLE2,   "left_paddle2" },
    { NK_HOST_BUTTON_TOUCHPAD,       "touchpad" }
};

static const struct {
    NkHostGamepadAxis axis;
    const char *name;
} kHostAxes[] = {
    { NK_HOST_AXIS_LEFTX,         "leftx" },
    { NK_HOST_AXIS_LEFTY,         "lefty" },
    { NK_HOST_AXIS_RIGHTX,        "rightx" },
    { NK_HOST_AXIS_RIGHTY,        "righty" },
    { NK_HOST_AXIS_LEFT_TRIGGER,  "left_trigger" },
    { NK_HOST_AXIS_RIGHT_TRIGGER, "right_trigger" }
};

static const struct {
    NkNavAction action;
    const char *name;
} kNavActions[] = {
    { NK_NAV_ACTION_CONFIRM,   "confirm" },
    { NK_NAV_ACTION_CANCEL,    "cancel" },
    { NK_NAV_ACTION_UP,        "up" },
    { NK_NAV_ACTION_DOWN,      "down" },
    { NK_NAV_ACTION_LEFT,      "left" },
    { NK_NAV_ACTION_RIGHT,     "right" },
    { NK_NAV_ACTION_PAGE_PREV, "page_prev" },
    { NK_NAV_ACTION_PAGE_NEXT, "page_next" },
    { NK_NAV_ACTION_MENU,      "menu" }
};

/* Bindable host keys by USB HID keyboard usage ID (HID Usage Tables, Keyboard/Keypad
 * page 0x07), which SDL_Scancode shares. Escape (41) and the function keys are absent
 * on purpose: the runtime keeps Escape and F1 for its pause and F3 for its HUD, and a key that is
 * not in this table cannot be bound. */
static const struct {
    int key;
    const char *name;
} kHostKeys[] = {
    { 4, "a" },  { 5, "b" },  { 6, "c" },  { 7, "d" },  { 8, "e" },  { 9, "f" },
    { 10, "g" }, { 11, "h" }, { 12, "i" }, { 13, "j" }, { 14, "k" }, { 15, "l" },
    { 16, "m" }, { 17, "n" }, { 18, "o" }, { 19, "p" }, { 20, "q" }, { 21, "r" },
    { 22, "s" }, { 23, "t" }, { 24, "u" }, { 25, "v" }, { 26, "w" }, { 27, "x" },
    { 28, "y" }, { 29, "z" },
    { 30, "1" }, { 31, "2" }, { 32, "3" }, { 33, "4" }, { 34, "5" },
    { 35, "6" }, { 36, "7" }, { 37, "8" }, { 38, "9" }, { 39, "0" },
    { 40, "return" },
    { 42, "backspace" },
    { 43, "tab" },
    { 44, "space" },
    { 45, "minus" },
    { 46, "equals" },
    { 47, "leftbracket" },
    { 48, "rightbracket" },
    { 49, "backslash" },
    { 51, "semicolon" },
    { 52, "apostrophe" },
    { 53, "grave" },
    { 54, "comma" },
    { 55, "period" },
    { 56, "slash" },
    { 73, "insert" },
    { 74, "home" },
    { 75, "pageup" },
    { 76, "delete" },
    { 77, "end" },
    { 78, "pagedown" },
    { 79, "right" },
    { 80, "left" },
    { 81, "down" },
    { 82, "up" },
    { 84, "kp_divide" },
    { 85, "kp_multiply" },
    { 86, "kp_minus" },
    { 87, "kp_plus" },
    { 88, "kp_enter" },
    { 89, "kp_1" }, { 90, "kp_2" }, { 91, "kp_3" }, { 92, "kp_4" }, { 93, "kp_5" },
    { 94, "kp_6" }, { 95, "kp_7" }, { 96, "kp_8" }, { 97, "kp_9" }, { 98, "kp_0" },
    { 99, "kp_period" },
    { 224, "lctrl" },
    { 225, "lshift" },
    { 226, "lalt" },
    { 228, "rctrl" },
    { 229, "rshift" },
    { 230, "ralt" },
    /* The mouse buttons (#1791, schema 6), past the keyboard's codes. */
    { NK_HOST_KEY_MOUSE_LEFT,   "mouse:left" },
    { NK_HOST_KEY_MOUSE_MIDDLE, "mouse:middle" },
    { NK_HOST_KEY_MOUSE_RIGHT,  "mouse:right" },
    { NK_HOST_KEY_MOUSE_X1,     "mouse:x1" },
    { NK_HOST_KEY_MOUSE_X2,     "mouse:x2" }
};

uint32_t nk_psp_button_bitmask(NkPspButton btn) {
    if ((int)btn >= 0 && (int)btn < NK_PSP_BTN_COUNT) {
        return kPspButtons[btn].mask;
    }
    return 0;
}

const char *nk_psp_button_name(NkPspButton btn) {
    if ((int)btn >= 0 && (int)btn < NK_PSP_BTN_COUNT) {
        return kPspButtons[btn].name;
    }
    return "unknown";
}

/* The second_stick object's direction members, by NkPspStickDir. */
static const char *const kSecondStickMembers[NK_PSP_STICK_DIR_COUNT] = {
    [NK_PSP_STICK_UP] = "up", [NK_PSP_STICK_DOWN] = "down",
    [NK_PSP_STICK_LEFT] = "left", [NK_PSP_STICK_RIGHT] = "right",
};

NkPspButton nk_psp_button_from_name(const char *name) {
    if (!name) return (NkPspButton)-1;
    for (size_t i = 0; i < sizeof(kPspButtons) / sizeof(kPspButtons[0]); i++) {
        if (nk_ascii_casecmp(name, kPspButtons[i].name) == 0) {
            return kPspButtons[i].btn;
        }
    }
    return (NkPspButton)-1;
}

const char *nk_psp_stick_dir_name(NkPspStickDir dir) {
    if ((int)dir >= 0 && (int)dir < NK_PSP_STICK_DIR_COUNT) {
        return kPspStickDirs[dir].name;
    }
    return "unknown";
}

NkPspStickDir nk_psp_stick_dir_from_name(const char *name) {
    if (!name) return (NkPspStickDir)-1;
    for (size_t i = 0; i < sizeof(kPspStickDirs) / sizeof(kPspStickDirs[0]); i++) {
        if (nk_ascii_casecmp(name, kPspStickDirs[i].name) == 0) {
            return kPspStickDirs[i].dir;
        }
    }
    return (NkPspStickDir)-1;
}

const char *nk_psp_axis_name(NkPspAxis axis) {
    if ((int)axis >= 0 && (int)axis < NK_PSP_AXIS_COUNT) {
        return kPspAxes[axis].name;
    }
    return "unknown";
}

const char *nk_host_button_name(NkHostGamepadButton btn) {
    for (size_t i = 0; i < sizeof(kHostButtons) / sizeof(kHostButtons[0]); i++) {
        if (kHostButtons[i].btn == btn) return kHostButtons[i].name;
    }
    return "unknown";
}

NkHostGamepadButton nk_host_button_from_name(const char *name) {
    if (!name) return NK_HOST_BUTTON_INVALID;
    for (size_t i = 0; i < sizeof(kHostButtons) / sizeof(kHostButtons[0]); i++) {
        if (nk_ascii_casecmp(name, kHostButtons[i].name) == 0) {
            return kHostButtons[i].btn;
        }
    }
    return NK_HOST_BUTTON_INVALID;
}

const char *nk_host_axis_name(NkHostGamepadAxis axis) {
    for (size_t i = 0; i < sizeof(kHostAxes) / sizeof(kHostAxes[0]); i++) {
        if (kHostAxes[i].axis == axis) return kHostAxes[i].name;
    }
    return "unknown";
}

NkHostGamepadAxis nk_host_axis_from_name(const char *name) {
    if (!name) return NK_HOST_AXIS_INVALID;
    for (size_t i = 0; i < sizeof(kHostAxes) / sizeof(kHostAxes[0]); i++) {
        if (nk_ascii_casecmp(name, kHostAxes[i].name) == 0) {
            return kHostAxes[i].axis;
        }
    }
    return NK_HOST_AXIS_INVALID;
}

const char *nk_nav_action_name(NkNavAction action) {
    if ((int)action >= 0 && (int)action < NK_NAV_ACTION_COUNT) {
        return kNavActions[action].name;
    }
    return "unknown";
}

NkNavAction nk_nav_action_from_name(const char *name) {
    if (!name) return (NkNavAction)-1;
    for (size_t i = 0; i < sizeof(kNavActions) / sizeof(kNavActions[0]); i++) {
        if (nk_ascii_casecmp(name, kNavActions[i].name) == 0) {
            return kNavActions[i].action;
        }
    }
    return (NkNavAction)-1;
}

const char *nk_host_key_name(int key) {
    if (key == NK_HOST_KEY_NONE) return NULL;
    for (size_t i = 0; i < sizeof(kHostKeys) / sizeof(kHostKeys[0]); i++) {
        if (kHostKeys[i].key == key) return kHostKeys[i].name;
    }
    return NULL;
}

/* Key names in plain words where the profile's own name is not one already. */
static const struct {
    const char *name;
    const char *words;
} kKeyWords[] = {
    { "return", "Enter" },          { "backspace", "Backspace" },   { "tab", "Tab" },
    { "space", "Space" },           { "minus", "-" },               { "equals", "=" },
    { "leftbracket", "[" },         { "rightbracket", "]" },        { "backslash", "\\" },
    { "semicolon", ";" },           { "apostrophe", "'" },          { "grave", "`" },
    { "comma", "," },               { "period", "." },              { "slash", "/" },
    { "insert", "Insert" },         { "home", "Home" },             { "pageup", "Page Up" },
    { "delete", "Delete" },         { "end", "End" },               { "pagedown", "Page Down" },
    { "right", "Right Arrow" },     { "left", "Left Arrow" },       { "down", "Down Arrow" },
    { "up", "Up Arrow" },           { "kp_divide", "Keypad /" },    { "kp_multiply", "Keypad *" },
    { "kp_minus", "Keypad -" },     { "kp_plus", "Keypad +" },      { "kp_enter", "Keypad Enter" },
    { "kp_period", "Keypad ." },    { "lctrl", "Left Ctrl" },       { "lshift", "Left Shift" },
    { "lalt", "Left Alt" },         { "rctrl", "Right Ctrl" },      { "rshift", "Right Shift" },
    { "ralt", "Right Alt" },        { "mouse:left", "Left Click" }, { "mouse:middle", "Middle Click" },
    { "mouse:right", "Right Click" }, { "mouse:x1", "Mouse 4" },    { "mouse:x2", "Mouse 5" }
};

void nk_host_key_words(int key, char *buf, size_t buf_sz) {
    const char *name = nk_host_key_name(key);
    if (!buf || buf_sz == 0) return;
    if (!name) {
        snprintf(buf, buf_sz, "None");
        return;
    }
    for (size_t i = 0; i < sizeof(kKeyWords) / sizeof(kKeyWords[0]); i++) {
        if (strcmp(name, kKeyWords[i].name) == 0) {
            snprintf(buf, buf_sz, "%s", kKeyWords[i].words);
            return;
        }
    }
    /* What is left is a letter or digit, on the main keys or the keypad. */
    if (strncmp(name, "kp_", 3) == 0) {
        snprintf(buf, buf_sz, "Keypad %s", name + 3);
    } else if (name[0] >= 'a' && name[0] <= 'z' && name[1] == '\0') {
        snprintf(buf, buf_sz, "%c", name[0] - 'a' + 'A');
    } else {
        snprintf(buf, buf_sz, "%s", name);
    }
}

bool nk_host_key_is_mouse(int key) {
    return key >= NK_HOST_KEY_MOUSE_FIRST && key < NK_HOST_KEY_MOUSE_FIRST + NK_HOST_KEY_MOUSE_COUNT;
}

int nk_host_key_from_name(const char *name) {
    if (!name) return NK_HOST_KEY_NONE;
    for (size_t i = 0; i < sizeof(kHostKeys) / sizeof(kHostKeys[0]); i++) {
        if (nk_ascii_casecmp(name, kHostKeys[i].name) == 0) return kHostKeys[i].key;
    }
    return NK_HOST_KEY_NONE;
}

/* -----------------------------------------------------------------------------
 * Transforms
 * -------------------------------------------------------------------------- */

uint8_t nk_input_profile_transform_axis_calibrated(
    int16_t raw_axis,
    int16_t deadzone_inner,
    int16_t deadzone_outer,
    bool inverted,
    int16_t rest,
    int16_t min_val,
    int16_t max_val
) {
    int32_t val = (int32_t)raw_axis;
    if (min_val < max_val && rest >= min_val && rest <= max_val) {
        if (val > (int32_t)rest) {
            if ((int32_t)max_val > (int32_t)rest) {
                int32_t span = (int32_t)max_val - (int32_t)rest;
                val = ((val - (int32_t)rest) * 32767) / span;
                if (val > 32767) val = 32767;
                if (val < 0) val = 0;
            } else {
                val = 32767;
            }
        } else if (val < (int32_t)rest) {
            if ((int32_t)rest > (int32_t)min_val) {
                int32_t span = (int32_t)rest - (int32_t)min_val;
                val = ((val - (int32_t)rest) * 32768) / span;
                if (val < -32768) val = -32768;
                if (val > 0) val = 0;
            } else {
                val = -32768;
            }
        } else {
            val = 0;
        }
    }

    if (inverted) {
        val = -val;
        if (val > 32767) val = 32767;
        if (val < -32768) val = -32768;
    }

    if (val >= -deadzone_inner && val <= deadzone_inner) {
        return 128;
    }

    if (deadzone_outer > 0) {
        int32_t outer_threshold = 32767 - (int32_t)deadzone_outer;
        if (val >= outer_threshold) {
            val = 32767;
        } else if (val <= -outer_threshold) {
            val = -32768;
        }
    }

    return nk_input_profile_axis_byte(val);
}

uint8_t nk_input_profile_transform_axis(
    int16_t raw_axis,
    int16_t deadzone_inner,
    int16_t deadzone_outer,
    bool inverted
) {
    return nk_input_profile_transform_axis_calibrated(
        raw_axis, deadzone_inner, deadzone_outer, inverted, 0, -32768, 32767);
}

bool nk_input_profile_eval_trigger_calibrated(
    int16_t raw_trigger,
    int16_t trigger_threshold,
    int16_t trigger_rest,
    int16_t trigger_extreme
) {
    if (trigger_extreme <= trigger_rest) {
        return raw_trigger > trigger_threshold;
    }
    int32_t raw = (int32_t)raw_trigger;
    if (raw <= (int32_t)trigger_rest) {
        return false;
    }
    int32_t span = (int32_t)trigger_extreme - (int32_t)trigger_rest;
    int32_t normalized = ((raw - (int32_t)trigger_rest) * 32767) / span;
    if (normalized > 32767) normalized = 32767;
    return normalized > (int32_t)trigger_threshold;
}

bool nk_input_profile_eval_trigger(int16_t raw_trigger, int16_t trigger_threshold) {
    return nk_input_profile_eval_trigger_calibrated(raw_trigger, trigger_threshold, 0, 32767);
}

/* -----------------------------------------------------------------------------
 * Profile Default Initialization
 * -------------------------------------------------------------------------- */

/* The default key of each stick direction, the I/J/K/L diamond. None of them is a
 * default button key, so the default profile validates; a schema 3 file that binds
 * one of them to a button keeps its button (migrate_stick_keys). */
static int default_stick_key(NkPspStickDir dir) {
    static const char *const kNames[NK_PSP_STICK_DIR_COUNT] = { "i", "k", "j", "l" };
    return nk_host_key_from_name(kNames[dir]);
}

void nk_input_profile_init_default(NkInputProfile *profile) {
    if (!profile) return;
    memset(profile, 0, sizeof(*profile));

    profile->schema_version = NK_INPUT_PROFILE_SCHEMA_VERSION;
    snprintf(profile->guid, sizeof(profile->guid), "default");
    snprintf(profile->name_hint, sizeof(profile->name_hint), "Standard Gamepad");
    profile->trigger_threshold = NK_INPUT_DEFAULT_TRIGGER_THRESHOLD;
    profile->trigger_rest = 0;
    profile->trigger_extreme = 32767;

    /* Axes: Left Stick X/Y */
    profile->axes[NK_PSP_AXIS_ANALOG_X].host_axis = NK_HOST_AXIS_LEFTX;
    profile->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = NK_INPUT_DEFAULT_DEADZONE_INNER;
    profile->axes[NK_PSP_AXIS_ANALOG_X].deadzone_outer = NK_INPUT_DEFAULT_DEADZONE_OUTER;
    profile->axes[NK_PSP_AXIS_ANALOG_X].inverted = false;
    profile->axes[NK_PSP_AXIS_ANALOG_X].rest = 0;
    profile->axes[NK_PSP_AXIS_ANALOG_X].min_val = -32768;
    profile->axes[NK_PSP_AXIS_ANALOG_X].max_val = 32767;

    profile->axes[NK_PSP_AXIS_ANALOG_Y].host_axis = NK_HOST_AXIS_LEFTY;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner = NK_INPUT_DEFAULT_DEADZONE_INNER;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].deadzone_outer = NK_INPUT_DEFAULT_DEADZONE_OUTER;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].inverted = false;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].rest = 0;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].min_val = -32768;
    profile->axes[NK_PSP_AXIS_ANALOG_Y].max_val = 32767;

    /* PSP buttons: the pad map of src/rt/gpu_sdl3vk/sdl3vk.c. */
    profile->psp_buttons[NK_PSP_BTN_SELECT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_SELECT].primary.index = NK_HOST_BUTTON_BACK;

    profile->psp_buttons[NK_PSP_BTN_START].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_START].primary.index = NK_HOST_BUTTON_START;

    profile->psp_buttons[NK_PSP_BTN_UP].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_UP].primary.index = NK_HOST_BUTTON_DPAD_UP;

    profile->psp_buttons[NK_PSP_BTN_RIGHT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_RIGHT].primary.index = NK_HOST_BUTTON_DPAD_RIGHT;

    profile->psp_buttons[NK_PSP_BTN_DOWN].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_DOWN].primary.index = NK_HOST_BUTTON_DPAD_DOWN;

    profile->psp_buttons[NK_PSP_BTN_LEFT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_LEFT].primary.index = NK_HOST_BUTTON_DPAD_LEFT;

    profile->psp_buttons[NK_PSP_BTN_LTRIGGER].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_LTRIGGER].primary.index = NK_HOST_BUTTON_LEFT_SHOULDER;
    profile->psp_buttons[NK_PSP_BTN_LTRIGGER].secondary.type = NK_BINDING_HOST_TRIGGER;
    profile->psp_buttons[NK_PSP_BTN_LTRIGGER].secondary.index = NK_HOST_AXIS_LEFT_TRIGGER;

    profile->psp_buttons[NK_PSP_BTN_RTRIGGER].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_RTRIGGER].primary.index = NK_HOST_BUTTON_RIGHT_SHOULDER;
    profile->psp_buttons[NK_PSP_BTN_RTRIGGER].secondary.type = NK_BINDING_HOST_TRIGGER;
    profile->psp_buttons[NK_PSP_BTN_RTRIGGER].secondary.index = NK_HOST_AXIS_RIGHT_TRIGGER;

    profile->psp_buttons[NK_PSP_BTN_TRIANGLE].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_TRIANGLE].primary.index = NK_HOST_BUTTON_NORTH;

    profile->psp_buttons[NK_PSP_BTN_CIRCLE].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_CIRCLE].primary.index = NK_HOST_BUTTON_EAST;

    profile->psp_buttons[NK_PSP_BTN_CROSS].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_SOUTH;

    profile->psp_buttons[NK_PSP_BTN_SQUARE].primary.type = NK_BINDING_HOST_BUTTON;
    profile->psp_buttons[NK_PSP_BTN_SQUARE].primary.index = NK_HOST_BUTTON_WEST;

    /* HOME stays unbound by default: the pre-profile runtime never mapped the host GUIDE
     * button, and the default must reproduce that mapping exactly. Guide itself is the pause
     * button, and the Controls page refuses it for any PSP button. */
    profile->psp_buttons[NK_PSP_BTN_HOME].primary.type = NK_BINDING_NONE;

    profile->psp_buttons[NK_PSP_BTN_HOLD].primary.type = NK_BINDING_NONE;

    /* Keyboard keys: the map the runtime hard-coded before schema 3 (src/rt/gui.c
     * read_keys, src/rt/gpu_sdl3vk/sdl3vk.c poll_input). HOME and HOLD stay unbound. */
    profile->psp_keys[NK_PSP_BTN_SELECT].primary   = nk_host_key_from_name("lshift");
    profile->psp_keys[NK_PSP_BTN_SELECT].secondary = nk_host_key_from_name("rshift");
    profile->psp_keys[NK_PSP_BTN_START].primary    = nk_host_key_from_name("return");
    profile->psp_keys[NK_PSP_BTN_UP].primary       = nk_host_key_from_name("up");
    profile->psp_keys[NK_PSP_BTN_RIGHT].primary    = nk_host_key_from_name("right");
    profile->psp_keys[NK_PSP_BTN_DOWN].primary     = nk_host_key_from_name("down");
    profile->psp_keys[NK_PSP_BTN_LEFT].primary     = nk_host_key_from_name("left");
    profile->psp_keys[NK_PSP_BTN_LTRIGGER].primary = nk_host_key_from_name("q");
    profile->psp_keys[NK_PSP_BTN_RTRIGGER].primary = nk_host_key_from_name("w");
    profile->psp_keys[NK_PSP_BTN_TRIANGLE].primary = nk_host_key_from_name("s");
    profile->psp_keys[NK_PSP_BTN_CIRCLE].primary   = nk_host_key_from_name("z");
    profile->psp_keys[NK_PSP_BTN_CROSS].primary    = nk_host_key_from_name("x");
    profile->psp_keys[NK_PSP_BTN_SQUARE].primary   = nk_host_key_from_name("a");

    /* The analog stick from the keyboard (schema 4): I up, K down, J left, L right. */
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        profile->stick_keys[d].primary = default_stick_key((NkPspStickDir)d);
    }

    /* Mouse aiming (schema 5) is off; the other values are what turning it on starts from. */
    profile->aim.mouse = false;
    profile->aim.sensitivity = NK_AIM_SENSITIVITY_DEFAULT;
    profile->aim.invert_x = false;
    profile->aim.invert_y = false;
    profile->aim.smoothing = 0;
    nk_input_profile_clear_second_stick(profile);

    /* Navigation bindings matching player/main.c */
    profile->nav_bindings[NK_NAV_ACTION_CONFIRM].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_CONFIRM].primary.index = NK_HOST_BUTTON_SOUTH;

    profile->nav_bindings[NK_NAV_ACTION_CANCEL].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_CANCEL].primary.index = NK_HOST_BUTTON_EAST;

    profile->nav_bindings[NK_NAV_ACTION_UP].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_UP].primary.index = NK_HOST_BUTTON_DPAD_UP;

    profile->nav_bindings[NK_NAV_ACTION_DOWN].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_DOWN].primary.index = NK_HOST_BUTTON_DPAD_DOWN;

    profile->nav_bindings[NK_NAV_ACTION_LEFT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_LEFT].primary.index = NK_HOST_BUTTON_DPAD_LEFT;

    profile->nav_bindings[NK_NAV_ACTION_RIGHT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_RIGHT].primary.index = NK_HOST_BUTTON_DPAD_RIGHT;

    profile->nav_bindings[NK_NAV_ACTION_PAGE_PREV].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_PAGE_PREV].primary.index = NK_HOST_BUTTON_LEFT_SHOULDER;

    profile->nav_bindings[NK_NAV_ACTION_PAGE_NEXT].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_PAGE_NEXT].primary.index = NK_HOST_BUTTON_RIGHT_SHOULDER;

    profile->nav_bindings[NK_NAV_ACTION_MENU].primary.type = NK_BINDING_HOST_BUTTON;
    profile->nav_bindings[NK_NAV_ACTION_MENU].primary.index = NK_HOST_BUTTON_START;
}

/* -----------------------------------------------------------------------------
 * Profile Validation & Conflict Detection
 * -------------------------------------------------------------------------- */

/* Refuse a binding whose host index is outside the host device, before the
 * conflict pass runs: an out-of-range index handed in by a caller (the player,
 * a future writer) fails closed naming the field. Left to the conflict pass, it
 * would be reported as a conflict on an "unknown" button or axis in place of
 * the diagnostic that names the field. */
static bool check_binding_index_range(
    const NkBindingSource *src,
    const char *owner_kind,
    int owner_idx,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!src || src->type == NK_BINDING_NONE) return true;
    if (src->type == NK_BINDING_HOST_BUTTON) {
        if (src->index < 0 || src->index >= NK_HOST_BUTTON_COUNT) {
            diag_set(diag_buf, diag_buf_sz,
                     "%s %d binds host button index %d, out of range [0, %d]",
                     owner_kind, owner_idx, src->index, NK_HOST_BUTTON_COUNT - 1);
            return false;
        }
        return true;
    }
    if (src->index < 0 || src->index >= NK_HOST_AXIS_COUNT) {
        diag_set(diag_buf, diag_buf_sz,
                 "%s %d binds host axis index %d, out of range [0, %d]",
                 owner_kind, owner_idx, src->index, NK_HOST_AXIS_COUNT - 1);
        return false;
    }
    return true;
}

static bool check_source_conflict(
    const NkBindingSource *src,
    int owner_idx,
    int button_owners[NK_HOST_BUTTON_COUNT],
    int trigger_owners[NK_HOST_AXIS_COUNT],
    int axis_pos_owners[NK_HOST_AXIS_COUNT],
    int axis_neg_owners[NK_HOST_AXIS_COUNT],
    int *out_conflict_owner,
    const char **out_kind,
    const char **out_name
) {
    if (!src || src->type == NK_BINDING_NONE) return true;

    if (src->type == NK_BINDING_HOST_BUTTON) {
        if (src->index < 0 || src->index >= NK_HOST_BUTTON_COUNT) {
            /* Unreachable: nk_input_profile_validate range-checks every binding
             * index before this conflict pass, and names the offending field
             * there. The guard stays, but never hands the caller's %s
             * arguments a NULL, which is what the diagnostic below formats. */
            *out_conflict_owner = owner_idx;
            *out_kind = "button";
            *out_name = nk_host_button_name(NK_HOST_BUTTON_INVALID);
            return false;
        }
        if (button_owners[src->index] != -1 && button_owners[src->index] != owner_idx) {
            *out_conflict_owner = button_owners[src->index];
            *out_kind = "button";
            *out_name = nk_host_button_name((NkHostGamepadButton)src->index);
            return false;
        }
        button_owners[src->index] = owner_idx;
    } else if (src->type == NK_BINDING_HOST_TRIGGER) {
        if (src->index < 0 || src->index >= NK_HOST_AXIS_COUNT) {
            *out_conflict_owner = owner_idx;
            *out_kind = "trigger";
            *out_name = nk_host_axis_name(NK_HOST_AXIS_INVALID);
            return false;
        }
        if (trigger_owners[src->index] != -1 && trigger_owners[src->index] != owner_idx) {
            *out_conflict_owner = trigger_owners[src->index];
            *out_kind = "trigger";
            *out_name = nk_host_axis_name((NkHostGamepadAxis)src->index);
            return false;
        }
        trigger_owners[src->index] = owner_idx;
    } else if (src->type == NK_BINDING_HOST_AXIS_POS) {
        if (src->index < 0 || src->index >= NK_HOST_AXIS_COUNT) {
            *out_conflict_owner = owner_idx;
            *out_kind = "axis_pos";
            *out_name = nk_host_axis_name(NK_HOST_AXIS_INVALID);
            return false;
        }
        if (axis_pos_owners[src->index] != -1 && axis_pos_owners[src->index] != owner_idx) {
            *out_conflict_owner = axis_pos_owners[src->index];
            *out_kind = "axis_pos";
            *out_name = nk_host_axis_name((NkHostGamepadAxis)src->index);
            return false;
        }
        axis_pos_owners[src->index] = owner_idx;
    } else if (src->type == NK_BINDING_HOST_AXIS_NEG) {
        if (src->index < 0 || src->index >= NK_HOST_AXIS_COUNT) {
            *out_conflict_owner = owner_idx;
            *out_kind = "axis_neg";
            *out_name = nk_host_axis_name(NK_HOST_AXIS_INVALID);
            return false;
        }
        if (axis_neg_owners[src->index] != -1 && axis_neg_owners[src->index] != owner_idx) {
            *out_conflict_owner = axis_neg_owners[src->index];
            *out_kind = "axis_neg";
            *out_name = nk_host_axis_name((NkHostGamepadAxis)src->index);
            return false;
        }
        axis_neg_owners[src->index] = owner_idx;
    }
    return true;
}

static const char *const touch_keys[] = {"touch_sideways", "touch_upright"};

NkResult nk_input_profile_validate(
    const NkInputProfile *profile,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!profile) {
        diag_set(diag_buf, diag_buf_sz, "profile pointer is null");
        return NK_ERROR_GENERIC;
    }

    if (profile->schema_version != NK_INPUT_PROFILE_SCHEMA_VERSION) {
        if (profile->schema_version > NK_INPUT_PROFILE_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "unsupported future schema_version %d (current version is %d)",
                     profile->schema_version, NK_INPUT_PROFILE_SCHEMA_VERSION);
        } else {
            diag_set(diag_buf, diag_buf_sz,
                     "unsupported or invalid schema_version %d (expected %d)",
                     profile->schema_version, NK_INPUT_PROFILE_SCHEMA_VERSION);
        }
        return NK_ERROR_GENERIC;
    }

    for (int side = 0; side < 2; ++side) {
        for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i) {
            const NkTouchButton b = profile->touch[side].button[i];
            if (b.size && (b.size < NK_TOUCH_MIN_SIZE || b.size > NK_TOUCH_MAX_SIZE ||
                           b.x < 0 || b.x > 1000 || b.y < 0 || b.y > 1000)) {
                diag_set(diag_buf, diag_buf_sz, "invalid %s button %d", touch_keys[side], i);
                return NK_ERROR_GENERIC;
            }
        }
    }

    if (profile->guid[0] == '\0') {
        diag_set(diag_buf, diag_buf_sz, "device GUID is required");
        return NK_ERROR_GENERIC;
    }

    if (profile->trigger_threshold < 0) {
        diag_set(diag_buf, diag_buf_sz,
                 "trigger_threshold %d out of range [0, 32767]",
                 profile->trigger_threshold);
        return NK_ERROR_GENERIC;
    }

    if (profile->trigger_rest >= profile->trigger_extreme) {
        diag_set(diag_buf, diag_buf_sz,
                 "trigger_rest (%d) must be less than trigger_extreme (%d)",
                 profile->trigger_rest, profile->trigger_extreme);
        return NK_ERROR_GENERIC;
    }

    /* Validate axes */
    for (int i = 0; i < NK_PSP_AXIS_COUNT; i++) {
        const NkAxisCalibration *ax = &profile->axes[i];
        if (ax->host_axis < 0 || ax->host_axis >= NK_HOST_AXIS_COUNT) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' has invalid host axis index %d",
                     nk_psp_axis_name((NkPspAxis)i), ax->host_axis);
            return NK_ERROR_GENERIC;
        }
        if (ax->deadzone_inner < 0) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' deadzone_inner %d out of range [0, 32767]",
                     nk_psp_axis_name((NkPspAxis)i), ax->deadzone_inner);
            return NK_ERROR_GENERIC;
        }
        if (ax->deadzone_outer < 0) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' deadzone_outer %d out of range [0, 32767]",
                     nk_psp_axis_name((NkPspAxis)i), ax->deadzone_outer);
            return NK_ERROR_GENERIC;
        }
        if ((int32_t)ax->deadzone_inner + (int32_t)ax->deadzone_outer >= 32767) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' combined deadzones (%d + %d) out of range (< 32767)",
                     nk_psp_axis_name((NkPspAxis)i), ax->deadzone_inner, ax->deadzone_outer);
            return NK_ERROR_GENERIC;
        }
        if (ax->min_val >= ax->max_val) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' min_val (%d) must be less than max_val (%d)",
                     nk_psp_axis_name((NkPspAxis)i), ax->min_val, ax->max_val);
            return NK_ERROR_GENERIC;
        }
        if (ax->rest < ax->min_val || ax->rest > ax->max_val) {
            diag_set(diag_buf, diag_buf_sz,
                     "axis '%s' rest (%d) out of range [%d, %d]",
                     nk_psp_axis_name((NkPspAxis)i), ax->rest, ax->min_val, ax->max_val);
            return NK_ERROR_GENERIC;
        }
    }

    if (profile->axes[NK_PSP_AXIS_ANALOG_X].host_axis == profile->axes[NK_PSP_AXIS_ANALOG_Y].host_axis) {
        diag_set(diag_buf, diag_buf_sz,
                 "conflicting axis binding: host axis '%s' is bound to both 'analog_x' and 'analog_y'",
                 nk_host_axis_name(profile->axes[NK_PSP_AXIS_ANALOG_X].host_axis));
        return NK_ERROR_GENERIC;
    }

    /* Host binding indices are range-checked before the conflict pass. */
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        if (!check_binding_index_range(&profile->psp_buttons[i].primary, "PSP button", i,
                                       diag_buf, diag_buf_sz) ||
            !check_binding_index_range(&profile->psp_buttons[i].secondary, "PSP button", i,
                                       diag_buf, diag_buf_sz)) {
            return NK_ERROR_GENERIC;
        }
    }
    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        if (!check_binding_index_range(&profile->nav_bindings[i].primary, "navigation action", i,
                                       diag_buf, diag_buf_sz) ||
            !check_binding_index_range(&profile->nav_bindings[i].secondary, "navigation action", i,
                                       diag_buf, diag_buf_sz)) {
            return NK_ERROR_GENERIC;
        }
    }

    /* Conflict detection across PSP digital buttons */
    int button_owners[NK_HOST_BUTTON_COUNT];
    int trigger_owners[NK_HOST_AXIS_COUNT];
    int axis_pos_owners[NK_HOST_AXIS_COUNT];
    int axis_neg_owners[NK_HOST_AXIS_COUNT];
    for (int i = 0; i < NK_HOST_BUTTON_COUNT; i++) button_owners[i] = -1;
    for (int i = 0; i < NK_HOST_AXIS_COUNT; i++) {
        trigger_owners[i] = -1;
        axis_pos_owners[i] = -1;
        axis_neg_owners[i] = -1;
    }

    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        int conflict_owner = -1;
        const char *kind = NULL;
        const char *name = NULL;

        if (!check_source_conflict(&profile->psp_buttons[i].primary, i,
                                   button_owners, trigger_owners, axis_pos_owners, axis_neg_owners,
                                   &conflict_owner, &kind, &name)) {
            diag_set(diag_buf, diag_buf_sz,
                     "conflicting binding: host %s '%s' is bound to both '%s' and '%s'",
                     kind, name,
                     nk_psp_button_name((NkPspButton)conflict_owner),
                     nk_psp_button_name((NkPspButton)i));
            return NK_ERROR_GENERIC;
        }

        if (!check_source_conflict(&profile->psp_buttons[i].secondary, i,
                                   button_owners, trigger_owners, axis_pos_owners, axis_neg_owners,
                                   &conflict_owner, &kind, &name)) {
            diag_set(diag_buf, diag_buf_sz,
                     "conflicting binding: host %s '%s' is bound to both '%s' and '%s'",
                     kind, name,
                     nk_psp_button_name((NkPspButton)conflict_owner),
                     nk_psp_button_name((NkPspButton)i));
            return NK_ERROR_GENERIC;
        }
    }

    /* Conflict detection across Navigation bindings */
    for (int i = 0; i < NK_HOST_BUTTON_COUNT; i++) button_owners[i] = -1;
    for (int i = 0; i < NK_HOST_AXIS_COUNT; i++) {
        trigger_owners[i] = -1;
        axis_pos_owners[i] = -1;
        axis_neg_owners[i] = -1;
    }

    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        int conflict_owner = -1;
        const char *kind = NULL;
        const char *name = NULL;

        if (!check_source_conflict(&profile->nav_bindings[i].primary, i,
                                   button_owners, trigger_owners, axis_pos_owners, axis_neg_owners,
                                   &conflict_owner, &kind, &name)) {
            diag_set(diag_buf, diag_buf_sz,
                     "conflicting navigation binding: host %s '%s' is bound to both '%s' and '%s'",
                     kind, name,
                     nk_nav_action_name((NkNavAction)conflict_owner),
                     nk_nav_action_name((NkNavAction)i));
            return NK_ERROR_GENERIC;
        }

        if (!check_source_conflict(&profile->nav_bindings[i].secondary, i,
                                   button_owners, trigger_owners, axis_pos_owners, axis_neg_owners,
                                   &conflict_owner, &kind, &name)) {
            diag_set(diag_buf, diag_buf_sz,
                     "conflicting navigation binding: host %s '%s' is bound to both '%s' and '%s'",
                     kind, name,
                     nk_nav_action_name((NkNavAction)conflict_owner),
                     nk_nav_action_name((NkNavAction)i));
            return NK_ERROR_GENERIC;
        }
    }

    if (profile->aim.sensitivity < NK_AIM_SENSITIVITY_MIN ||
        profile->aim.sensitivity > NK_AIM_SENSITIVITY_MAX) {
        diag_set(diag_buf, diag_buf_sz, "aim sensitivity %d out of range [%d, %d]",
                 profile->aim.sensitivity, NK_AIM_SENSITIVITY_MIN, NK_AIM_SENSITIVITY_MAX);
        return NK_ERROR_GENERIC;
    }
    if (profile->aim.smoothing > NK_AIM_SMOOTHING_MAX) {
        diag_set(diag_buf, diag_buf_sz, "aim smoothing %d out of range [0, %d]",
                 profile->aim.smoothing, NK_AIM_SMOOTHING_MAX);
        return NK_ERROR_GENERIC;
    }

    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        const int control = profile->second_stick.control[d];
        if (control != 0 && !nk_second_stick_can_press((NkPspButton)(control - 1))) {
            diag_set(diag_buf, diag_buf_sz, "second_stick '%s' names no PSP button it can press",
                     kSecondStickMembers[d]);
            return NK_ERROR_GENERIC;
        }
    }
    if (profile->second_stick.threshold > NK_SECOND_STICK_THRESHOLD_MAX) {
        diag_set(diag_buf, diag_buf_sz, "second_stick threshold %d is over %d",
                 profile->second_stick.threshold, NK_SECOND_STICK_THRESHOLD_MAX);
        return NK_ERROR_GENERIC;
    }
    if (profile->second_stick.deadzone < 0 || profile->second_stick.threshold < 1 ||
        profile->second_stick.deadzone >= profile->second_stick.threshold) {
        diag_set(diag_buf, diag_buf_sz,
                 "second_stick deadzone %d must be 0 or more and below the threshold %d",
                 profile->second_stick.deadzone, profile->second_stick.threshold);
        return NK_ERROR_GENERIC;
    }

    /* Keyboard keys: each must be a bindable key, and one key drives at most one
     * control across the PSP buttons and the stick directions (a control may list the
     * same key in both slots). */
    int key_owners[NK_HOST_KEY_LIMIT];
    for (int k = 0; k < NK_HOST_KEY_LIMIT; k++) key_owners[k] = -1;
    for (int i = 0; i < NK_KEY_CONTROL_COUNT; i++) {
        const NkKeyBinding *binding = key_control_binding(profile, i);
        const int slots[2] = { binding->primary, binding->secondary };
        for (int s = 0; s < 2; s++) {
            int key = slots[s];
            if (key == NK_HOST_KEY_NONE) continue;
            if (key < 0 || key >= NK_HOST_KEY_LIMIT || !nk_host_key_name(key)) {
                diag_set(diag_buf, diag_buf_sz,
                         "PSP %s '%s' binds host key code %d, which is not a bindable key",
                         i < NK_PSP_BTN_COUNT ? "button" : "stick direction",
                         key_control_name(i), key);
                return NK_ERROR_GENERIC;
            }
            if (key_owners[key] != -1 && key_owners[key] != i) {
                diag_set(diag_buf, diag_buf_sz,
                         "conflicting keyboard binding: host key '%s' is bound to both '%s' and '%s'",
                         nk_host_key_name(key),
                         key_control_name(key_owners[key]),
                         key_control_name(i));
                return NK_ERROR_GENERIC;
            }
            key_owners[key] = i;
        }
    }

    return NK_OK;
}

/* -----------------------------------------------------------------------------
 * JSON Serialization & Deserialization
 * -------------------------------------------------------------------------- */

static bool parse_binding_source_str(
    const char *str,
    NkBindingSource *out_src,
    char *diag_buf,
    size_t diag_buf_sz
) {
    out_src->threshold = 0;
    if (!str || !*str || nk_ascii_casecmp(str, "none") == 0) {
        out_src->type = NK_BINDING_NONE;
        out_src->index = 0;
        return true;
    }
    /* Reserved for #1791 (mouse movement as a source): refused by name, never read as
       something else. */
    if (strncmp(str, "mouse:", 6) == 0) {
        diag_set(diag_buf, diag_buf_sz,
                 "mouse source '%s' is not supported by this version of Nakagawa", str);
        return false;
    }
    /* A stick direction may carry its own threshold: "+rightx@20000". */
    if (str[0] == '+' || str[0] == '-') {
        const char *at = strchr(str, '@');
        if (at != NULL) {
            char name[32];
            char *end = NULL;
            long value = strtol(at + 1, &end, 10);
            size_t length = (size_t)(at - (str + 1));
            if (length == 0 || length >= sizeof(name) || end == at + 1 || *end != '\0' ||
                value < 1 || value > 32767) {
                diag_set(diag_buf, diag_buf_sz,
                         "binding '%s' needs a threshold from 1 to 32767 after '@'", str);
                return false;
            }
            memcpy(name, str + 1, length);
            name[length] = '\0';
            NkHostGamepadAxis ax = nk_host_axis_from_name(name);
            if (ax == NK_HOST_AXIS_INVALID) {
                diag_set(diag_buf, diag_buf_sz, "unknown host axis '%s'", name);
                return false;
            }
            out_src->type = str[0] == '+' ? NK_BINDING_HOST_AXIS_POS : NK_BINDING_HOST_AXIS_NEG;
            out_src->index = (int)ax;
            out_src->threshold = (int16_t)value;
            return true;
        }
    }

    /* Check prefix "button:" or "axis:" */
    if (strncmp(str, "button:", 7) == 0) {
        NkHostGamepadButton btn = nk_host_button_from_name(str + 7);
        if (btn == NK_HOST_BUTTON_INVALID) {
            diag_set(diag_buf, diag_buf_sz, "unknown host button '%s'", str + 7);
            return false;
        }
        out_src->type = NK_BINDING_HOST_BUTTON;
        out_src->index = (int)btn;
        return true;
    }

    if (strncmp(str, "trigger:", 8) == 0) {
        NkHostGamepadAxis ax = nk_host_axis_from_name(str + 8);
        if (ax == NK_HOST_AXIS_INVALID) {
            diag_set(diag_buf, diag_buf_sz, "unknown host axis '%s'", str + 8);
            return false;
        }
        out_src->type = NK_BINDING_HOST_TRIGGER;
        out_src->index = (int)ax;
        return true;
    }

    if (str[0] == '+') {
        NkHostGamepadAxis ax = nk_host_axis_from_name(str + 1);
        if (ax == NK_HOST_AXIS_INVALID) {
            diag_set(diag_buf, diag_buf_sz, "unknown host axis '%s'", str + 1);
            return false;
        }
        out_src->type = NK_BINDING_HOST_AXIS_POS;
        out_src->index = (int)ax;
        return true;
    }

    if (str[0] == '-') {
        NkHostGamepadAxis ax = nk_host_axis_from_name(str + 1);
        if (ax == NK_HOST_AXIS_INVALID) {
            diag_set(diag_buf, diag_buf_sz, "unknown host axis '%s'", str + 1);
            return false;
        }
        out_src->type = NK_BINDING_HOST_AXIS_NEG;
        out_src->index = (int)ax;
        return true;
    }

    /* Direct button check */
    NkHostGamepadButton btn = nk_host_button_from_name(str);
    if (btn != NK_HOST_BUTTON_INVALID) {
        out_src->type = NK_BINDING_HOST_BUTTON;
        out_src->index = (int)btn;
        return true;
    }

    /* Direct axis trigger check */
    NkHostGamepadAxis ax = nk_host_axis_from_name(str);
    if (ax == NK_HOST_AXIS_LEFT_TRIGGER || ax == NK_HOST_AXIS_RIGHT_TRIGGER) {
        out_src->type = NK_BINDING_HOST_TRIGGER;
        out_src->index = (int)ax;
        return true;
    }

    diag_set(diag_buf, diag_buf_sz, "unrecognized host input identifier '%s'", str);
    return false;
}

static void format_binding_source(const NkBindingSource *src, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    if (!src || src->type == NK_BINDING_NONE) {
        snprintf(out, out_sz, "none");
        return;
    }
    switch (src->type) {
    case NK_BINDING_HOST_BUTTON:
        snprintf(out, out_sz, "%s", nk_host_button_name((NkHostGamepadButton)src->index));
        break;
    case NK_BINDING_HOST_TRIGGER:
        /* The bare name reads back as a trigger only for the two trigger axes
           (parse_binding_source_str), so any other axis keeps its "trigger:" prefix. */
        if (src->index == NK_HOST_AXIS_LEFT_TRIGGER || src->index == NK_HOST_AXIS_RIGHT_TRIGGER) {
            snprintf(out, out_sz, "%s", nk_host_axis_name((NkHostGamepadAxis)src->index));
        } else {
            snprintf(out, out_sz, "trigger:%s", nk_host_axis_name((NkHostGamepadAxis)src->index));
        }
        break;
    case NK_BINDING_HOST_AXIS_POS:
    case NK_BINDING_HOST_AXIS_NEG:
        if (src->threshold > 0) {
            snprintf(out, out_sz, "%c%s@%d", src->type == NK_BINDING_HOST_AXIS_POS ? '+' : '-',
                     nk_host_axis_name((NkHostGamepadAxis)src->index), (int)src->threshold);
        } else {
            snprintf(out, out_sz, "%c%s", src->type == NK_BINDING_HOST_AXIS_POS ? '+' : '-',
                     nk_host_axis_name((NkHostGamepadAxis)src->index));
        }
        break;
    default:
        snprintf(out, out_sz, "none");
        break;
    }
}

static inline void json_free(JsonNode *node) {
    nk_json_free(node);
}

static inline JsonNode *obj_get(const JsonNode *obj, const char *key) {
    return nk_json_obj_get(obj, key);
}

/* -----------------------------------------------------------------------------
 * Parse JSON into NkInputProfile
 * -------------------------------------------------------------------------- */

static bool parse_axis_node(
    const JsonNode *node,
    NkAxisCalibration *out_axis,
    const char *axis_name,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!node || node->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' definition must be an object", axis_name);
        return false;
    }

    JsonNode *ha = obj_get(node, "host_axis");
    if (!ha || ha->type != JSON_STRING) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' missing 'host_axis' string", axis_name);
        return false;
    }
    NkHostGamepadAxis axis_idx = nk_host_axis_from_name(ha->u.str_val);
    if (axis_idx == NK_HOST_AXIS_INVALID) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' unknown host axis '%s'", axis_name, ha->u.str_val);
        return false;
    }
    out_axis->host_axis = axis_idx;

    JsonNode *dz_in = obj_get(node, "deadzone_inner");
    if (!dz_in || dz_in->type != JSON_NUMBER) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' missing 'deadzone_inner' number", axis_name);
        return false;
    }
    if (dz_in->u.num.num_val < 0 || dz_in->u.num.num_val > 32767) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' deadzone_inner %.0f out of range [0, 32767]",
                 axis_name, dz_in->u.num.num_val);
        return false;
    }
    out_axis->deadzone_inner = (int16_t)dz_in->u.num.num_val;

    JsonNode *dz_out = obj_get(node, "deadzone_outer");
    if (dz_out) {
        if (dz_out->type != JSON_NUMBER || dz_out->u.num.num_val < 0 || dz_out->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "axis '%s' deadzone_outer out of range [0, 32767]", axis_name);
            return false;
        }
        out_axis->deadzone_outer = (int16_t)dz_out->u.num.num_val;
    } else {
        out_axis->deadzone_outer = 0;
    }

    if ((int32_t)out_axis->deadzone_inner + (int32_t)out_axis->deadzone_outer >= 32767) {
        diag_set(diag_buf, diag_buf_sz, "axis '%s' combined deadzones (%d + %d) out of range (< 32767)",
                 axis_name, out_axis->deadzone_inner, out_axis->deadzone_outer);
        return false;
    }

    JsonNode *inv = obj_get(node, "inverted");
    if (inv) {
        if (inv->type != JSON_BOOL) {
            diag_set(diag_buf, diag_buf_sz, "axis '%s' 'inverted' must be boolean", axis_name);
            return false;
        }
        out_axis->inverted = inv->u.bool_val;
    } else {
        out_axis->inverted = false;
    }

    JsonNode *rest_n = obj_get(node, "rest");
    if (rest_n) {
        if (rest_n->type != JSON_NUMBER || rest_n->u.num.num_val < -32768 || rest_n->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "axis '%s' rest out of range [-32768, 32767]", axis_name);
            return false;
        }
        out_axis->rest = (int16_t)rest_n->u.num.num_val;
    } else {
        out_axis->rest = 0;
    }

    JsonNode *min_n = obj_get(node, "min_val");
    if (min_n) {
        if (min_n->type != JSON_NUMBER || min_n->u.num.num_val < -32768 || min_n->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "axis '%s' min_val out of range [-32768, 32767]", axis_name);
            return false;
        }
        out_axis->min_val = (int16_t)min_n->u.num.num_val;
    } else {
        out_axis->min_val = -32768;
    }

    JsonNode *max_n = obj_get(node, "max_val");
    if (max_n) {
        if (max_n->type != JSON_NUMBER || max_n->u.num.num_val < -32768 || max_n->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "axis '%s' max_val out of range [-32768, 32767]", axis_name);
            return false;
        }
        out_axis->max_val = (int16_t)max_n->u.num.num_val;
    } else {
        out_axis->max_val = 32767;
    }
    return true;
}

static bool parse_binding_node(
    const JsonNode *node,
    NkDigitalBinding *out_binding,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!node) return false;
    out_binding->primary.type = NK_BINDING_NONE;
    out_binding->secondary.type = NK_BINDING_NONE;

    if (node->type == JSON_STRING) {
        if (node->u.str_val[0] == '\0') {
            diag_set(diag_buf, diag_buf_sz,
                     "binding is an empty string; write \"none\" to leave a control unbound");
            return false;
        }
        return parse_binding_source_str(node->u.str_val, &out_binding->primary, diag_buf, diag_buf_sz);
    }

    if (node->type == JSON_OBJECT) {
        JsonNode *pri = obj_get(node, "primary");
        JsonNode *sec = obj_get(node, "secondary");
        /* An entry that names a control but not what it binds would otherwise
         * load as a control the guest can never press, with no diagnostic:
         * a mapping the player cannot see is indistinguishable from a frozen
         * game. "none" is how a control is deliberately left unbound. */
        if (!pri && !sec) {
            diag_set(diag_buf, diag_buf_sz,
                     "binding object names neither 'primary' nor 'secondary'; "
                     "write \"none\" to leave a control unbound");
            return false;
        }
        if (pri) {
            if (pri->type != JSON_STRING) {
                diag_set(diag_buf, diag_buf_sz, "binding 'primary' must be string");
                return false;
            }
            if (pri->u.str_val[0] == '\0') {
                diag_set(diag_buf, diag_buf_sz,
                         "binding 'primary' is an empty string; write \"none\" to leave a control unbound");
                return false;
            }
            if (!parse_binding_source_str(pri->u.str_val, &out_binding->primary, diag_buf, diag_buf_sz)) {
                return false;
            }
        }
        if (sec) {
            if (sec->type != JSON_STRING) {
                diag_set(diag_buf, diag_buf_sz, "binding 'secondary' must be string");
                return false;
            }
            if (sec->u.str_val[0] == '\0') {
                diag_set(diag_buf, diag_buf_sz,
                         "binding 'secondary' is an empty string; write \"none\" to leave a control unbound");
                return false;
            }
            if (!parse_binding_source_str(sec->u.str_val, &out_binding->secondary, diag_buf, diag_buf_sz)) {
                return false;
            }
        }
        return true;
    }

    diag_set(diag_buf, diag_buf_sz, "binding must be a string or object");
    return false;
}

/* One keyboard slot: a bindable key name, or "none". */
static bool parse_key_slot(
    const JsonNode *node,
    const char *slot,
    const char *control,
    int *out_key,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (node->type != JSON_STRING) {
        diag_set(diag_buf, diag_buf_sz, "keyboard binding '%s' for '%s' must be a string",
                 slot, control);
        return false;
    }
    if (node->u.str_val[0] == '\0') {
        diag_set(diag_buf, diag_buf_sz,
                 "keyboard binding '%s' for '%s' is an empty string; write \"none\" to leave a "
                 "control unbound", slot, control);
        return false;
    }
    if (nk_ascii_casecmp(node->u.str_val, "none") == 0) {
        *out_key = NK_HOST_KEY_NONE;
        return true;
    }
    int key = nk_host_key_from_name(node->u.str_val);
    if (key == NK_HOST_KEY_NONE) {
        diag_set(diag_buf, diag_buf_sz, "unknown host key '%s' for '%s'",
                 node->u.str_val, control);
        return false;
    }
    *out_key = key;
    return true;
}

/* The optional keyboard_bindings list (schema 3; stick directions from schema 4).
 * Like psp_bindings, a present list replaces the defaults and a control it does not
 * name is unbound, stick directions included. `doc_version` is the document's
 * schema_version: a stick entry in an older document is refused. */
static bool parse_keyboard_bindings(
    const JsonNode *kb,
    int doc_version,
    NkInputProfile *out,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (kb->type != JSON_ARRAY) {
        diag_set(diag_buf, diag_buf_sz, "'keyboard_bindings' must be an array");
        return false;
    }
    bool bound[NK_KEY_CONTROL_COUNT];
    memset(bound, 0, sizeof(bound));
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        out->psp_keys[i].primary = NK_HOST_KEY_NONE;
        out->psp_keys[i].secondary = NK_HOST_KEY_NONE;
    }
    for (int i = 0; i < NK_PSP_STICK_DIR_COUNT; i++) {
        out->stick_keys[i].primary = NK_HOST_KEY_NONE;
        out->stick_keys[i].secondary = NK_HOST_KEY_NONE;
    }
    for (size_t i = 0; i < kb->u.arr.count; i++) {
        const JsonNode *item = kb->u.arr.items[i];
        if (!item || item->type != JSON_OBJECT) {
            diag_set(diag_buf, diag_buf_sz, "keyboard_bindings entry %zu must be an object", i);
            return false;
        }
        JsonNode *ctrl = obj_get(item, "control");
        if (!ctrl || ctrl->type != JSON_STRING) {
            diag_set(diag_buf, diag_buf_sz, "keyboard_bindings entry %zu missing 'control' name", i);
            return false;
        }
        /* A button name, else a stick direction; `control` numbers both together. */
        NkKeyBinding *target = NULL;
        int control = -1;
        NkPspButton btn = nk_psp_button_from_name(ctrl->u.str_val);
        if ((int)btn >= 0 && (int)btn < NK_PSP_BTN_COUNT) {
            control = (int)btn;
            target = &out->psp_keys[btn];
        } else {
            NkPspStickDir dir = nk_psp_stick_dir_from_name(ctrl->u.str_val);
            if ((int)dir >= 0 && (int)dir < NK_PSP_STICK_DIR_COUNT) {
                if (doc_version < NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION) {
                    diag_set(diag_buf, diag_buf_sz,
                             "schema_version %d cannot carry stick keys (introduced in %d)",
                             doc_version, NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION);
                    return false;
                }
                control = NK_PSP_BTN_COUNT + (int)dir;
                target = &out->stick_keys[dir];
            }
        }
        if (!target) {
            diag_set(diag_buf, diag_buf_sz, "unknown PSP control '%s' in keyboard_bindings",
                     ctrl->u.str_val);
            return false;
        }
        if (bound[control]) {
            diag_set(diag_buf, diag_buf_sz, "duplicate keyboard binding for control '%s'",
                     ctrl->u.str_val);
            return false;
        }
        bound[control] = true;

        JsonNode *pri = obj_get(item, "primary");
        JsonNode *sec = obj_get(item, "secondary");
        if (!pri && !sec) {
            diag_set(diag_buf, diag_buf_sz,
                     "keyboard binding for '%s' names neither 'primary' nor 'secondary'; "
                     "write \"none\" to leave a control unbound", ctrl->u.str_val);
            return false;
        }
        if (pri && !parse_key_slot(pri, "primary", ctrl->u.str_val,
                                   &target->primary, diag_buf, diag_buf_sz)) {
            return false;
        }
        if (sec && !parse_key_slot(sec, "secondary", ctrl->u.str_val,
                                   &target->secondary, diag_buf, diag_buf_sz)) {
            return false;
        }
        if (doc_version < NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION &&
            (nk_host_key_is_mouse(target->primary) || nk_host_key_is_mouse(target->secondary))) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry mouse buttons (introduced in %d)",
                     doc_version, NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION);
            return false;
        }
    }
    return true;
}

/* True when `key` drives any PSP button of `profile` (either slot). */
static bool key_drives_button(const NkInputProfile *profile, int key) {
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        if (profile->psp_keys[i].primary == key || profile->psp_keys[i].secondary == key) {
            return true;
        }
    }
    return false;
}

/* Schema 3 -> 4: a schema 3 mapping that has a keyboard_bindings list names no stick
 * directions, so each gets its default key (default_stick_key) -- except a default
 * the mapping already binds to a PSP button, which the direction leaves unbound. The
 * button keys of the file are never changed, and the migrated mapping always
 * validates. */
static void migrate_stick_keys(NkInputProfile *profile) {
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        int key = default_stick_key((NkPspStickDir)d);
        profile->stick_keys[d].primary = key_drives_button(profile, key) ? NK_HOST_KEY_NONE : key;
        profile->stick_keys[d].secondary = NK_HOST_KEY_NONE;
    }
}

/**
 * Parse one mapping (device identity, calibration, PSP bindings, navigation
 * bindings, keyboard bindings) out of a JSON object and validate it. Shared by
 * the document's global mapping and by every per-title entry, so a per-title
 * mapping is held to exactly the same rules as the global one. Any failure
 * leaves `out` at the safe default mapping.
 */
/* The optional "aim" object. Every member is optional and keeps its default when
 * absent; a member of the wrong type or outside its range refuses the mapping, and an
 * unknown member is refused by name rather than ignored. */
static bool parse_aim_bool(const JsonNode *aim, const char *key, bool *out,
                           char *diag_buf, size_t diag_buf_sz) {
    JsonNode *n = obj_get(aim, key);
    if (!n) return true;
    if (n->type != JSON_BOOL) {
        diag_set(diag_buf, diag_buf_sz, "aim '%s' must be boolean", key);
        return false;
    }
    *out = n->u.bool_val;
    return true;
}

static bool parse_aim_whole(const JsonNode *aim, const char *key, int lo, int hi, int *out,
                            char *diag_buf, size_t diag_buf_sz) {
    JsonNode *n = obj_get(aim, key);
    if (!n) return true;
    if (n->type != JSON_NUMBER || n->u.num.num_val < lo || n->u.num.num_val > hi ||
        !n->u.num.is_integer) {
        diag_set(diag_buf, diag_buf_sz, "aim '%s' must be a whole number from %d to %d",
                 key, lo, hi);
        return false;
    }
    *out = (int)n->u.num.num_val;
    return true;
}

static bool parse_aim_node(const JsonNode *aim, int doc_version, NkAimConfig *out,
                           char *diag_buf, size_t diag_buf_sz) {
    if (aim->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "'aim' must be an object");
        return false;
    }
    for (size_t i = 0; i < aim->u.obj.count; i++) {
        const char *key = aim->u.obj.members[i].key;
        if (strcmp(key, "mouse") != 0 && strcmp(key, "sensitivity") != 0 &&
            strcmp(key, "invert_x") != 0 && strcmp(key, "invert_y") != 0 &&
            strcmp(key, "smoothing") != 0 &&
            (strcmp(key, "second_stick") != 0 ||
             doc_version < NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION)) {
            diag_set(diag_buf, diag_buf_sz, "unknown aim member '%s'", key);
            return false;
        }
    }
    int sensitivity = out->sensitivity;
    int smoothing = out->smoothing;
    if (!parse_aim_bool(aim, "mouse", &out->mouse, diag_buf, diag_buf_sz) ||
        !parse_aim_bool(aim, "second_stick", &out->second_stick, diag_buf, diag_buf_sz) ||
        !parse_aim_bool(aim, "invert_x", &out->invert_x, diag_buf, diag_buf_sz) ||
        !parse_aim_bool(aim, "invert_y", &out->invert_y, diag_buf, diag_buf_sz) ||
        !parse_aim_whole(aim, "sensitivity", NK_AIM_SENSITIVITY_MIN, NK_AIM_SENSITIVITY_MAX,
                         &sensitivity, diag_buf, diag_buf_sz) ||
        !parse_aim_whole(aim, "smoothing", 0, NK_AIM_SMOOTHING_MAX, &smoothing,
                         diag_buf, diag_buf_sz)) {
        return false;
    }
    out->sensitivity = (int16_t)sensitivity;
    out->smoothing = (uint8_t)smoothing;
    return true;
}

/* The optional "second_stick" object (schema 8): a PSP button's name or "none" for each of
 * "up", "down", "left" and "right", and the whole numbers "deadzone" and "threshold". A member
 * left out keeps its default; nk_input_profile_validate checks the values together. */
static bool parse_second_stick_node(const JsonNode *node, NkSecondStick *out,
                                    char *diag_buf, size_t diag_buf_sz) {
    if (node->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "'second_stick' must be an object");
        return false;
    }
    for (size_t i = 0; i < node->u.obj.count; i++) {
        const char *key = node->u.obj.members[i].key;
        const JsonNode *value = node->u.obj.members[i].val;
        int dir = 0;
        while (dir < NK_PSP_STICK_DIR_COUNT && strcmp(key, kSecondStickMembers[dir]) != 0) dir++;
        if (dir < NK_PSP_STICK_DIR_COUNT) {
            if (!value || value->type != JSON_STRING) {
                diag_set(diag_buf, diag_buf_sz, "second_stick '%s' must be a string", key);
                return false;
            }
            const int btn = (int)nk_psp_button_from_name(value->u.str_val);
            if (nk_ascii_casecmp(value->u.str_val, "none") != 0 &&
                (btn < 0 || !nk_second_stick_can_press((NkPspButton)btn))) {
                diag_set(diag_buf, diag_buf_sz, "second_stick '%s' can't press '%s'", key,
                         value->u.str_val);
                return false;
            }
            out->control[dir] = (uint8_t)(btn < 0 ? 0 : btn + 1);
        } else if (strcmp(key, "deadzone") == 0 || strcmp(key, "threshold") == 0) {
            if (!value || value->type != JSON_NUMBER || !value->u.num.is_integer ||
                value->u.num.num_val < 0 || value->u.num.num_val > 32767) {
                diag_set(diag_buf, diag_buf_sz,
                         "second_stick '%s' must be a whole number from 0 to 32767", key);
                return false;
            }
            *(key[0] == 'd' ? &out->deadzone : &out->threshold) = (int16_t)value->u.num.num_val;
        } else {
            diag_set(diag_buf, diag_buf_sz, "unknown second_stick member '%s'", key);
            return false;
        }
    }
    if (out->threshold > NK_SECOND_STICK_THRESHOLD_MAX && out->deadzone < out->threshold) {
        out->threshold = NK_SECOND_STICK_THRESHOLD_MAX;
        if (out->deadzone > NK_SECOND_STICK_DEADZONE_MAX) out->deadzone = NK_SECOND_STICK_DEADZONE_MAX;
    }
    return true;
}

/* Copy a decoded JSON string into a fixed field. nk_json validated it as UTF-8, so a value
 * longer than the field is cut before the character that does not fit, never inside it: a
 * cut sequence would make the next save invalid UTF-8, which the loader refuses whole. */
static void copy_utf8_bounded(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= dst_sz) {
        n = dst_sz - 1;
        while (n > 0 && ((unsigned char)src[n] & 0xC0u) == 0x80u) n--;
    }
    if (n > 0) memcpy(dst, src, n);
    dst[n] = '\0';
}

/* Only edited buttons are stored, each as [zone, x, y, size]. */
static bool parse_touch_layout(const JsonNode *list, NkTouchLayout *layout) {
    if (list->type != JSON_ARRAY || list->u.arr.count > NK_TOUCH_ZONE_PAUSE) return false;
    for (size_t i = 0; i < list->u.arr.count; ++i) {
        const JsonNode *row = list->u.arr.items[i];
        int v[4];
        if (row->type != JSON_ARRAY || row->u.arr.count != 4) return false;
        for (int j = 0; j < 4; ++j) {
            const JsonNode *n = row->u.arr.items[j];
            if (n->type != JSON_NUMBER || !n->u.num.is_integer ||
                n->u.num.num_val < 0 || n->u.num.num_val > 1000) return false;
            v[j] = (int)n->u.num.num_val;
        }
        if (v[0] >= NK_TOUCH_ZONE_PAUSE || layout->button[v[0]].size || !v[3]) return false;
        layout->button[v[0]] = (NkTouchButton){v[1], v[2], v[3]};
    }
    return true;
}

static bool parse_mapping_node(
    const JsonNode *node,
    int doc_version,
    NkInputProfile *out,
    char *diag_buf,
    size_t diag_buf_sz
) {
    nk_input_profile_init_default(out);

    /* Device Identity */
    JsonNode *dev = obj_get(node, "device");
    if (!dev || dev->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "missing 'device' object");
        nk_input_profile_init_default(out);
        return false;
    }
    JsonNode *guid = obj_get(dev, "guid");
    if (!guid || guid->type != JSON_STRING || guid->u.str_val[0] == '\0') {
        diag_set(diag_buf, diag_buf_sz, "device missing non-empty 'guid' string");
        nk_input_profile_init_default(out);
        return false;
    }
    copy_utf8_bounded(out->guid, sizeof(out->guid), guid->u.str_val);

    JsonNode *name = obj_get(dev, "name_hint");
    if (name && name->type == JSON_STRING) {
        copy_utf8_bounded(out->name_hint, sizeof(out->name_hint), name->u.str_val);
    } else {
        snprintf(out->name_hint, sizeof(out->name_hint), "Generic Controller");
    }

    /* Calibration */
    JsonNode *cal = obj_get(node, "calibration");
    if (!cal || cal->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "missing 'calibration' object");
        nk_input_profile_init_default(out);
        return false;
    }

    JsonNode *tt = obj_get(cal, "trigger_threshold");
    if (!tt || tt->type != JSON_NUMBER) {
        diag_set(diag_buf, diag_buf_sz, "calibration missing 'trigger_threshold'");
        nk_input_profile_init_default(out);
        return false;
    }
    if (tt->u.num.num_val < 0 || tt->u.num.num_val > 32767) {
        diag_set(diag_buf, diag_buf_sz, "trigger_threshold %.0f out of range [0, 32767]", tt->u.num.num_val);
        nk_input_profile_init_default(out);
        return false;
    }
    out->trigger_threshold = (int16_t)tt->u.num.num_val;

    JsonNode *tr_rest = obj_get(cal, "trigger_rest");
    if (tr_rest) {
        if (tr_rest->type != JSON_NUMBER || tr_rest->u.num.num_val < -32768 || tr_rest->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "trigger_rest out of range [-32768, 32767]");
            nk_input_profile_init_default(out);
            return false;
        }
        out->trigger_rest = (int16_t)tr_rest->u.num.num_val;
    } else {
        out->trigger_rest = 0;
    }

    JsonNode *tr_ext = obj_get(cal, "trigger_extreme");
    if (tr_ext) {
        if (tr_ext->type != JSON_NUMBER || tr_ext->u.num.num_val < -32768 || tr_ext->u.num.num_val > 32767) {
            diag_set(diag_buf, diag_buf_sz, "trigger_extreme out of range [-32768, 32767]");
            nk_input_profile_init_default(out);
            return false;
        }
        out->trigger_extreme = (int16_t)tr_ext->u.num.num_val;
    } else {
        out->trigger_extreme = 32767;
    }

    JsonNode *ax_x = obj_get(cal, "analog_x");
    if (!parse_axis_node(ax_x, &out->axes[NK_PSP_AXIS_ANALOG_X], "analog_x", diag_buf, diag_buf_sz)) {
        nk_input_profile_init_default(out);
        return false;
    }

    JsonNode *ax_y = obj_get(cal, "analog_y");
    if (!parse_axis_node(ax_y, &out->axes[NK_PSP_AXIS_ANALOG_Y], "analog_y", diag_buf, diag_buf_sz)) {
        nk_input_profile_init_default(out);
        return false;
    }

    /* PSP Bindings */
    JsonNode *pb = obj_get(node, "psp_bindings");
    if (!pb || pb->type != JSON_ARRAY) {
        diag_set(diag_buf, diag_buf_sz, "missing 'psp_bindings' array");
        nk_input_profile_init_default(out);
        return false;
    }

    bool bound_psp[NK_PSP_BTN_COUNT];
    memset(bound_psp, 0, sizeof(bound_psp));
    /* Clear default buttons before applying file's bindings */
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        out->psp_buttons[i].primary.type = NK_BINDING_NONE;
        out->psp_buttons[i].secondary.type = NK_BINDING_NONE;
    }

    for (size_t i = 0; i < pb->u.arr.count; i++) {
        const JsonNode *item = pb->u.arr.items[i];
        if (!item || item->type != JSON_OBJECT) {
            diag_set(diag_buf, diag_buf_sz, "psp_bindings entry %zu must be an object", i);
            nk_input_profile_init_default(out);
            return false;
        }

        JsonNode *ctrl = obj_get(item, "control");
        if (!ctrl || ctrl->type != JSON_STRING) {
            diag_set(diag_buf, diag_buf_sz, "psp_bindings entry %zu missing 'control' name", i);
            nk_input_profile_init_default(out);
            return false;
        }

        NkPspButton btn = nk_psp_button_from_name(ctrl->u.str_val);
        if ((int)btn < 0 || (int)btn >= NK_PSP_BTN_COUNT) {
            diag_set(diag_buf, diag_buf_sz, "unknown PSP control '%s'", ctrl->u.str_val);
            nk_input_profile_init_default(out);
            return false;
        }

        if (bound_psp[btn]) {
            diag_set(diag_buf, diag_buf_sz, "duplicate binding for control '%s'", ctrl->u.str_val);
            nk_input_profile_init_default(out);
            return false;
        }
        bound_psp[btn] = true;

        if (!parse_binding_node(item, &out->psp_buttons[btn], diag_buf, diag_buf_sz)) {
            nk_input_profile_init_default(out);
            return false;
        }
    }

    /* Navigation Bindings */
    JsonNode *nb = obj_get(node, "navigation_bindings");
    if (!nb || nb->type != JSON_ARRAY) {
        diag_set(diag_buf, diag_buf_sz, "missing 'navigation_bindings' array");
        nk_input_profile_init_default(out);
        return false;
    }

    bool bound_nav[NK_NAV_ACTION_COUNT];
    memset(bound_nav, 0, sizeof(bound_nav));
    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        out->nav_bindings[i].primary.type = NK_BINDING_NONE;
        out->nav_bindings[i].secondary.type = NK_BINDING_NONE;
    }

    for (size_t i = 0; i < nb->u.arr.count; i++) {
        const JsonNode *item = nb->u.arr.items[i];
        if (!item || item->type != JSON_OBJECT) {
            diag_set(diag_buf, diag_buf_sz, "navigation_bindings entry %zu must be an object", i);
            nk_input_profile_init_default(out);
            return false;
        }

        JsonNode *act = obj_get(item, "action");
        if (!act || act->type != JSON_STRING) {
            diag_set(diag_buf, diag_buf_sz, "navigation_bindings entry %zu missing 'action' name", i);
            nk_input_profile_init_default(out);
            return false;
        }

        NkNavAction action = nk_nav_action_from_name(act->u.str_val);
        if ((int)action < 0 || (int)action >= NK_NAV_ACTION_COUNT) {
            diag_set(diag_buf, diag_buf_sz, "unknown navigation action '%s'", act->u.str_val);
            nk_input_profile_init_default(out);
            return false;
        }

        if (bound_nav[action]) {
            diag_set(diag_buf, diag_buf_sz, "duplicate binding for navigation action '%s'", act->u.str_val);
            nk_input_profile_init_default(out);
            return false;
        }
        bound_nav[action] = true;

        if (!parse_binding_node(item, &out->nav_bindings[action], diag_buf, diag_buf_sz)) {
            nk_input_profile_init_default(out);
            return false;
        }
    }

    /* Keyboard Bindings (schema 3, stick directions from schema 4). Absent: the default
     * keys stay, so a schema 1 or 2 file keeps the keyboard map it always had, and a
     * mapping with no list gets the default stick keys too. */
    JsonNode *kb = obj_get(node, "keyboard_bindings");
    if (kb) {
        if (doc_version < NK_INPUT_PROFILE_KEYBOARD_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry keyboard_bindings (introduced in %d)",
                     doc_version, NK_INPUT_PROFILE_KEYBOARD_SCHEMA_VERSION);
            nk_input_profile_init_default(out);
            return false;
        }
        if (!parse_keyboard_bindings(kb, doc_version, out, diag_buf, diag_buf_sz)) {
            nk_input_profile_init_default(out);
            return false;
        }
        if (doc_version < NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION) {
            migrate_stick_keys(out);
        }
    }

    /* Mouse aiming (schema 5). Absent: aiming stays off. */
    JsonNode *aim = obj_get(node, "aim");
    if (aim) {
        if (doc_version < NK_INPUT_PROFILE_AIM_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry aim (introduced in %d)",
                     doc_version, NK_INPUT_PROFILE_AIM_SCHEMA_VERSION);
            nk_input_profile_init_default(out);
            return false;
        }
        if (!parse_aim_node(aim, doc_version, &out->aim, diag_buf, diag_buf_sz)) {
            nk_input_profile_init_default(out);
            return false;
        }
    }

    /* The second stick (schema 8). Absent: it presses nothing. */
    JsonNode *second = obj_get(node, "second_stick");
    if (second) {
        if (doc_version < NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry second_stick (introduced in %d)",
                     doc_version, NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION);
            nk_input_profile_init_default(out);
            return false;
        }
        if (!parse_second_stick_node(second, &out->second_stick, diag_buf, diag_buf_sz)) {
            nk_input_profile_init_default(out);
            return false;
        }
    }

    /* The Android touch pad (schema 7, #4239). Absent: the pad stays on. */
    JsonNode *touch_pad = obj_get(node, "touch_pad");
    if (touch_pad) {
        if (doc_version < NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry touch_pad (introduced in %d)",
                     doc_version, NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION);
            nk_input_profile_init_default(out);
            return false;
        }
        if (touch_pad->type != JSON_BOOL) {
            diag_set(diag_buf, diag_buf_sz, "touch_pad must be a boolean");
            nk_input_profile_init_default(out);
            return false;
        }
        out->touch_pad_off = !touch_pad->u.bool_val;
    }
    for (int side = 0; side < 2; ++side) {
        const JsonNode *list = obj_get(node, touch_keys[side]);
        if (list && !parse_touch_layout(list, &out->touch[side])) {
            diag_set(diag_buf, diag_buf_sz, "invalid %s layout", touch_keys[side]);
            nk_input_profile_init_default(out);
            return false;
        }
    }

    /* Final validation pass (checks range, deadzone sum, and conflicting bindings) */
    if (nk_input_profile_validate(out, diag_buf, diag_buf_sz) != NK_OK) {
        nk_input_profile_init_default(out);
        return false;
    }

    return true;
}

void nk_input_profile_file_init_default(NkInputProfileFile *doc) {
    if (!doc) return;
    memset(doc, 0, sizeof(*doc));
    doc->schema_version = NK_INPUT_PROFILE_SCHEMA_VERSION;
    nk_input_profile_init_default(&doc->global);
    doc->title_count = 0;
}

bool nk_input_profile_disc_id_safe(const char *disc_id) {
    if (!disc_id || !disc_id[0]) return false;
    size_t len = strlen(disc_id);
    if (len >= NK_MAX_DISC_ID_LEN) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)disc_id[i];
        bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                  (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
        if (!ok) return false;
    }
    /* A name made only of dots names "." or "..", never a file of its own. */
    if (strcmp(disc_id, ".") == 0 || strcmp(disc_id, "..") == 0) return false;
    /* Windows drops a trailing dot, so "X." would alias "X". */
    if (disc_id[len - 1] == '.') return false;
    /* Windows reserves device names regardless of extension ("NUL", "com1.json"). */
    char stem[NK_MAX_DISC_ID_LEN];
    size_t stem_len = strcspn(disc_id, ".");
    memcpy(stem, disc_id, stem_len);
    stem[stem_len] = '\0';
    static const char * const reserved[] = {"CON", "PRN", "AUX", "NUL", NULL};
    for (size_t i = 0; reserved[i]; i++) {
        if (nk_ascii_casecmp(stem, reserved[i]) == 0) return false;
    }
    if (stem_len == 4 && stem[3] >= '1' && stem[3] <= '9') {
        char device[4] = {stem[0], stem[1], stem[2], '\0'};
        if (nk_ascii_casecmp(device, "COM") == 0 ||
            nk_ascii_casecmp(device, "LPT") == 0) return false;
    }
    return true;
}

int nk_input_profile_file_find_title(const NkInputProfileFile *doc, const char *disc_id) {
    if (!doc || !disc_id || !disc_id[0]) return -1;
    for (int i = 0; i < doc->title_count; i++) {
        if (nk_ascii_casecmp(doc->title_disc_id[i], disc_id) == 0) return i;
    }
    return -1;
}

/**
 * Effective mapping for `disc_id`: its own entry, else the global one.
 *
 * An entry that fails validation is reported through `diag_buf` and the global
 * mapping is returned instead, because a partially applied per-title mapping
 * would hand the guest buttons the screen does not show. Returns NULL only for
 * a null document.
 */
const NkInputProfile *nk_input_profile_file_resolve(
    const NkInputProfileFile *doc,
    const char *disc_id,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!doc) return NULL;
    if (!disc_id || !disc_id[0]) return &doc->global;

    int idx = nk_input_profile_file_find_title(doc, disc_id);
    if (idx < 0) return &doc->global;

    char entry_diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    if (nk_input_profile_validate(&doc->title[idx], entry_diag, sizeof(entry_diag)) != NK_OK) {
        diag_set(diag_buf, diag_buf_sz,
                 "per-title input profile for '%s' is invalid (%s); using the global mapping",
                 doc->title_disc_id[idx], entry_diag);
        return &doc->global;
    }
    return &doc->title[idx];
}

NkResult nk_input_profile_file_set_title(
    NkInputProfileFile *doc,
    const char *disc_id,
    const NkInputProfile *mapping,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!doc || !mapping) {
        diag_set(diag_buf, diag_buf_sz, "null profile document or mapping");
        return NK_ERROR_GENERIC;
    }
    if (!nk_input_profile_disc_id_safe(disc_id)) {
        diag_set(diag_buf, diag_buf_sz,
                 "disc ID '%s' is missing or not usable as a per-title profile name",
                 disc_id ? disc_id : "");
        return NK_ERROR_GENERIC;
    }

    NkInputProfile candidate = *mapping;
    candidate.schema_version = NK_INPUT_PROFILE_SCHEMA_VERSION;
    if (nk_input_profile_validate(&candidate, diag_buf, diag_buf_sz) != NK_OK) {
        return NK_ERROR_GENERIC;
    }

    int idx = nk_input_profile_file_find_title(doc, disc_id);
    if (idx < 0) {
        if (doc->title_count >= NK_INPUT_MAX_PER_TITLE) {
            diag_set(diag_buf, diag_buf_sz,
                     "per-title input profile table is full (%d entries); refusing to drop a disc mapping",
                     NK_INPUT_MAX_PER_TITLE);
            return NK_ERROR_GENERIC;
        }
        idx = doc->title_count++;
        snprintf(doc->title_disc_id[idx], sizeof(doc->title_disc_id[idx]), "%s", disc_id);
    }
    doc->title[idx] = candidate;
    return NK_OK;
}

bool nk_input_profile_file_remove_title(NkInputProfileFile *doc, const char *disc_id) {
    int idx = nk_input_profile_file_find_title(doc, disc_id);
    if (idx < 0) return false;
    for (int i = idx; i + 1 < doc->title_count; i++) {
        memmove(doc->title_disc_id[i], doc->title_disc_id[i + 1], sizeof(doc->title_disc_id[i]));
        doc->title[i] = doc->title[i + 1];
    }
    doc->title_count--;
    memset(&doc->title[doc->title_count], 0, sizeof(doc->title[0]));
    doc->title_disc_id[doc->title_count][0] = '\0';
    return true;
}

NkResult nk_input_profile_file_parse_json(
    NkInputProfileFile *doc,
    const char *json_str,
    size_t json_len,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!doc) return NK_ERROR_GENERIC;

    nk_input_profile_file_init_default(doc);

    if (!json_str || json_len == 0) {
        diag_set(diag_buf, diag_buf_sz, "empty JSON input");
        return NK_ERROR_GENERIC;
    }

    JsonNode *root = nk_json_parse(json_str, json_len, diag_buf, diag_buf_sz);
    if (!root) {
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }

    if (root->type != JSON_OBJECT) {
        diag_set(diag_buf, diag_buf_sz, "root JSON node must be an object");
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }

    /* 1. schema_version. Each older version migrates forward in memory, one step
     *    at a time, as the members it could not carry are read:
     *      v1 -> v2: no per_title map, so every disc uses the global mapping;
     *      v2 -> v3: no keyboard_bindings, so each mapping keeps the default keys;
     *      v3 -> v4: no stick directions in keyboard_bindings, so each mapping that has
     *      a keyboard_bindings list gets the default stick keys (I, K, J, L), except
     *      that a default key the mapping already binds to a PSP button leaves that
     *      direction unbound. The button keys of the file are never changed, and the
     *      migrated mapping always validates (migrate_stick_keys). A mapping with no
     *      keyboard_bindings list keeps every default key, stick included;
     *      v4 -> v5: no aim member, so mouse aiming stays off;
     *      v5 -> v6: no mouse buttons in keyboard_bindings, so nothing changes.
     *    v0.0.1 wrote version 3. The file on disk is rewritten only by the next
     *    save, which keeps the original as <file>.v<n>.bak first. A future version
     *    is never downgraded: it is refused with NK_ERROR_NEWER_SCHEMA, and the
     *    writer will not replace it (nk_user_data_schema.h). */
    JsonNode *sv = obj_get(root, "schema_version");
    if (!sv || sv->type != JSON_NUMBER) {
        diag_set(diag_buf, diag_buf_sz, "missing or non-numeric schema_version");
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }
    /* The version is a whole number, compared as the parsed double before it
     * becomes an int: 6.9 is not version 6, and a value past the int range
     * (1e12) is a newer schema, not an undefined conversion. Every double of
     * magnitude 2^53 or more is whole; below that the int64 round trip is exact. */
    double version_value = sv->u.num.num_val;
    bool version_finite = version_value == version_value && version_value - version_value == 0.0;
    bool version_whole = version_finite &&
        (version_value >= 9007199254740992.0 || version_value <= -9007199254740992.0 ||
         version_value == (double)(int64_t)version_value);
    if (!version_whole) {
        diag_set(diag_buf, diag_buf_sz, "schema_version must be a whole number");
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }
    if (version_value > (double)NK_INPUT_PROFILE_SCHEMA_VERSION) {
        diag_set(diag_buf, diag_buf_sz,
                 "unsupported future schema_version %.0f (current version is %d): a newer "
                 "Nakagawa saved this profile; it is kept as it is and changes here are "
                 "not saved", version_value, NK_INPUT_PROFILE_SCHEMA_VERSION);
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_NEWER_SCHEMA;
    }
    if (version_value < (double)NK_INPUT_PROFILE_MIN_SCHEMA_VERSION) {
        diag_set(diag_buf, diag_buf_sz,
                 "unsupported schema_version %.0f (supported versions are %d to %d)",
                 version_value, NK_INPUT_PROFILE_MIN_SCHEMA_VERSION,
                 NK_INPUT_PROFILE_SCHEMA_VERSION);
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }
    int ver = (int)version_value;

    /* 2. The global mapping every disc inherits. */
    if (!parse_mapping_node(root, ver, &doc->global, diag_buf, diag_buf_sz)) {
        char detail[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        snprintf(detail, sizeof(detail), "%s", diag_buf ? diag_buf : "");
        diag_set(diag_buf, diag_buf_sz, "global mapping: %s", detail);
        json_free(root);
        nk_input_profile_file_init_default(doc);
        return NK_ERROR_GENERIC;
    }

    /* 3. Optional per-title map (schema 2 and later). An invalid entry refuses the whole
     *    document rather than leaving one disc half-mapped. */
    JsonNode *pt = obj_get(root, "per_title");
    if (pt) {
        if (ver < NK_INPUT_PROFILE_PER_TITLE_SCHEMA_VERSION) {
            diag_set(diag_buf, diag_buf_sz,
                     "schema_version %d cannot carry a per_title map (introduced in %d)",
                     ver, NK_INPUT_PROFILE_PER_TITLE_SCHEMA_VERSION);
            json_free(root);
            nk_input_profile_file_init_default(doc);
            return NK_ERROR_GENERIC;
        }
        if (pt->type != JSON_ARRAY) {
            diag_set(diag_buf, diag_buf_sz, "'per_title' must be an array");
            json_free(root);
            nk_input_profile_file_init_default(doc);
            return NK_ERROR_GENERIC;
        }
        for (size_t i = 0; i < pt->u.arr.count; i++) {
            const JsonNode *item = pt->u.arr.items[i];
            if (!item || item->type != JSON_OBJECT) {
                diag_set(diag_buf, diag_buf_sz, "per_title entry %zu must be an object", i);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }
            if (doc->title_count >= NK_INPUT_MAX_PER_TITLE) {
                diag_set(diag_buf, diag_buf_sz,
                         "per_title holds more than %d entries; refusing to drop a disc mapping",
                         NK_INPUT_MAX_PER_TITLE);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }

            JsonNode *did = obj_get(item, "disc_id");
            if (!did || did->type != JSON_STRING ||
                !nk_input_profile_disc_id_safe(did->u.str_val)) {
                diag_set(diag_buf, diag_buf_sz,
                         "per_title entry %zu missing a usable 'disc_id' string", i);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }
            if (nk_input_profile_file_find_title(doc, did->u.str_val) >= 0) {
                diag_set(diag_buf, diag_buf_sz,
                         "duplicate per_title entry for disc '%s'", did->u.str_val);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }

            JsonNode *prof = obj_get(item, "profile");
            if (!prof || prof->type != JSON_OBJECT) {
                diag_set(diag_buf, diag_buf_sz,
                         "per_title entry for '%s' missing 'profile' object", did->u.str_val);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }

            NkInputProfile entry;
            char entry_diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
            if (!parse_mapping_node(prof, ver, &entry, entry_diag, sizeof(entry_diag))) {
                diag_set(diag_buf, diag_buf_sz,
                         "per-title mapping for '%s': %s", did->u.str_val, entry_diag);
                json_free(root);
                nk_input_profile_file_init_default(doc);
                return NK_ERROR_GENERIC;
            }

            int slot = doc->title_count++;
            snprintf(doc->title_disc_id[slot], sizeof(doc->title_disc_id[slot]), "%s",
                     did->u.str_val);
            doc->title[slot] = entry;
        }
    }

    json_free(root);
    return NK_OK;
}

NkResult nk_input_profile_parse_json(
    NkInputProfile *out_profile,
    const char *json_str,
    size_t json_len,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!out_profile) return NK_ERROR_GENERIC;

    NkInputProfileFile doc;
    NkResult res = nk_input_profile_file_parse_json(&doc, json_str, json_len,
                                                    diag_buf, diag_buf_sz);
    *out_profile = doc.global;
    return res;
}

/* -----------------------------------------------------------------------------
 * File Load and Atomic Save
 * -------------------------------------------------------------------------- */

/* Every byte below 0x20 is escaped, with the short form where JSON has one and \u00XX
 * otherwise, so the loader (which refuses raw control bytes) reads back what it decoded.
 * The worst case is six output bytes per input byte, and callers size dst for it with
 * NK_JSON_ESCAPED_SIZE. A value that would not fit stops after the last whole escape,
 * never inside one. */
#define NK_JSON_ESCAPED_SIZE(n) ((size_t)(n) * 6u + 1u)
static void escape_json(const char *src, char *dst, size_t dst_sz) {
    static const char hex[] = "0123456789abcdef";
    if (!dst || dst_sz == 0) return;
    size_t d = 0;
    for (size_t s = 0; src && src[s]; s++) {
        unsigned char c = (unsigned char)src[s];
        char esc[6];
        size_t n = 0;
        if (c == '"' || c == '\\') {
            esc[n++] = '\\'; esc[n++] = (char)c;
        } else if (c == '\n') {
            esc[n++] = '\\'; esc[n++] = 'n';
        } else if (c == '\r') {
            esc[n++] = '\\'; esc[n++] = 'r';
        } else if (c == '\t') {
            esc[n++] = '\\'; esc[n++] = 't';
        } else if (c == '\b') {
            esc[n++] = '\\'; esc[n++] = 'b';
        } else if (c == '\f') {
            esc[n++] = '\\'; esc[n++] = 'f';
        } else if (c < 0x20u) {
            esc[n++] = '\\'; esc[n++] = 'u'; esc[n++] = '0'; esc[n++] = '0';
            esc[n++] = hex[c >> 4]; esc[n++] = hex[c & 0x0fu];
        } else {
            esc[n++] = (char)c;
        }
        if (d + n >= dst_sz) break;
        memcpy(dst + d, esc, n);
        d += n;
    }
    dst[d] = '\0';
}

static void write_mapping_body(FILE *f, const NkInputProfile *profile, int indent) {
    char pad[16];
    char pad2[20];
    int width = indent < 14 ? indent : 14;
    memset(pad, ' ', (size_t)width);
    pad[width] = '\0';
    snprintf(pad2, sizeof(pad2), "%s  ", pad);

    char esc_guid[NK_JSON_ESCAPED_SIZE(NK_INPUT_GUID_MAX_LEN)];
    char esc_name[NK_JSON_ESCAPED_SIZE(NK_INPUT_NAME_HINT_MAX_LEN)];
    escape_json(profile->guid, esc_guid, sizeof(esc_guid));
    escape_json(profile->name_hint, esc_name, sizeof(esc_name));

    fprintf(f, "%s\"device\": {\n", pad);
    fprintf(f, "%s\"guid\": \"%s\",\n", pad2, esc_guid);
    fprintf(f, "%s\"name_hint\": \"%s\"\n", pad2, esc_name);
    fprintf(f, "%s},\n", pad);
    fprintf(f, "%s\"calibration\": {\n", pad);
    fprintf(f, "%s\"trigger_threshold\": %d,\n", pad2, profile->trigger_threshold);
    fprintf(f, "%s\"trigger_rest\": %d,\n", pad2, profile->trigger_rest);
    fprintf(f, "%s\"trigger_extreme\": %d,\n", pad2, profile->trigger_extreme);

    for (int i = 0; i < NK_PSP_AXIS_COUNT; i++) {
        const NkAxisCalibration *ax = &profile->axes[i];
        fprintf(f, "%s\"%s\": {\n", pad2, nk_psp_axis_name((NkPspAxis)i));
        fprintf(f, "%s  \"host_axis\": \"%s\",\n", pad2, nk_host_axis_name(ax->host_axis));
        fprintf(f, "%s  \"deadzone_inner\": %d,\n", pad2, ax->deadzone_inner);
        fprintf(f, "%s  \"deadzone_outer\": %d,\n", pad2, ax->deadzone_outer);
        fprintf(f, "%s  \"inverted\": %s,\n", pad2, ax->inverted ? "true" : "false");
        fprintf(f, "%s  \"rest\": %d,\n", pad2, ax->rest);
        fprintf(f, "%s  \"min_val\": %d,\n", pad2, ax->min_val);
        fprintf(f, "%s  \"max_val\": %d\n", pad2, ax->max_val);
        fprintf(f, "%s}%s\n", pad2, (i < NK_PSP_AXIS_COUNT - 1) ? "," : "");
    }
    fprintf(f, "%s},\n", pad);

    /* PSP bindings */
    fprintf(f, "%s\"psp_bindings\": [\n", pad);
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        char pri_str[64], sec_str[64];
        format_binding_source(&profile->psp_buttons[i].primary, pri_str, sizeof(pri_str));
        format_binding_source(&profile->psp_buttons[i].secondary, sec_str, sizeof(sec_str));

        fprintf(f, "%s{\n", pad2);
        fprintf(f, "%s  \"control\": \"%s\",\n", pad2, nk_psp_button_name((NkPspButton)i));
        fprintf(f, "%s  \"primary\": \"%s\"", pad2, pri_str);
        if (profile->psp_buttons[i].secondary.type != NK_BINDING_NONE) {
            fprintf(f, ",\n%s  \"secondary\": \"%s\"\n", pad2, sec_str);
        } else {
            fprintf(f, "\n");
        }
        fprintf(f, "%s}%s\n", pad2, (i < NK_PSP_BTN_COUNT - 1) ? "," : "");
    }
    fprintf(f, "%s],\n", pad);

    /* Navigation bindings */
    fprintf(f, "%s\"navigation_bindings\": [\n", pad);
    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        char pri_str[64], sec_str[64];
        format_binding_source(&profile->nav_bindings[i].primary, pri_str, sizeof(pri_str));
        format_binding_source(&profile->nav_bindings[i].secondary, sec_str, sizeof(sec_str));

        fprintf(f, "%s{\n", pad2);
        fprintf(f, "%s  \"action\": \"%s\",\n", pad2, nk_nav_action_name((NkNavAction)i));
        fprintf(f, "%s  \"primary\": \"%s\"", pad2, pri_str);
        if (profile->nav_bindings[i].secondary.type != NK_BINDING_NONE) {
            fprintf(f, ",\n%s  \"secondary\": \"%s\"\n", pad2, sec_str);
        } else {
            fprintf(f, "\n");
        }
        fprintf(f, "%s}%s\n", pad2, (i < NK_NAV_ACTION_COUNT - 1) ? "," : "");
    }
    fprintf(f, "%s],\n", pad);

    /* Keyboard bindings (schema 3, stick directions from schema 4): every control is
     * written, the 14 buttons then the 4 stick directions, "none" when unbound. */
    fprintf(f, "%s\"keyboard_bindings\": [\n", pad);
    for (int i = 0; i < NK_KEY_CONTROL_COUNT; i++) {
        const NkKeyBinding *binding = key_control_binding(profile, i);
        const char *pri = nk_host_key_name(binding->primary);
        const char *sec = nk_host_key_name(binding->secondary);
        fprintf(f, "%s{\n", pad2);
        fprintf(f, "%s  \"control\": \"%s\",\n", pad2, key_control_name(i));
        fprintf(f, "%s  \"primary\": \"%s\"", pad2, pri ? pri : "none");
        if (sec) {
            fprintf(f, ",\n%s  \"secondary\": \"%s\"\n", pad2, sec);
        } else {
            fprintf(f, "\n");
        }
        fprintf(f, "%s}%s\n", pad2, (i < NK_KEY_CONTROL_COUNT - 1) ? "," : "");
    }
    fprintf(f, "%s],\n", pad);

    if (profile->touch_pad_off) fprintf(f, "%s\"touch_pad\": false,\n", pad);
    for (int side = 0; side < 2; ++side) {
        bool started = false;
        for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i) {
            const NkTouchButton b = profile->touch[side].button[i];
            if (!b.size) continue;
            if (!started) fprintf(f, "%s\"%s\": [", pad, touch_keys[side]);
            fprintf(f, "%s[%d, %d, %d, %d]", started ? ", " : "", i, b.x, b.y, b.size);
            started = true;
        }
        if (started) fprintf(f, "],\n");
    }

    /* The second stick (schema 8), only in a document that uses it. */
    if (nk_input_profile_uses_second_stick(profile)) {
        fprintf(f, "%s\"second_stick\": {\n", pad);
        for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
            const int control = profile->second_stick.control[d];
            fprintf(f, "%s\"%s\": \"%s\",\n", pad2, kSecondStickMembers[d],
                    control ? nk_psp_button_name((NkPspButton)(control - 1)) : "none");
        }
        fprintf(f, "%s\"deadzone\": %d,\n", pad2, profile->second_stick.deadzone);
        fprintf(f, "%s\"threshold\": %d\n", pad2, profile->second_stick.threshold);
        fprintf(f, "%s},\n", pad);
    }

    /* Mouse aiming (schema 5). */
    fprintf(f, "%s\"aim\": {\n", pad);
    if (profile->aim.second_stick) fprintf(f, "%s\"second_stick\": true,\n", pad2);
    fprintf(f, "%s\"mouse\": %s,\n", pad2, profile->aim.mouse ? "true" : "false");
    fprintf(f, "%s\"sensitivity\": %d,\n", pad2, profile->aim.sensitivity);
    fprintf(f, "%s\"invert_x\": %s,\n", pad2, profile->aim.invert_x ? "true" : "false");
    fprintf(f, "%s\"invert_y\": %s,\n", pad2, profile->aim.invert_y ? "true" : "false");
    fprintf(f, "%s\"smoothing\": %d\n", pad2, profile->aim.smoothing);
    fprintf(f, "%s}\n", pad);
}

int nk_input_profile_needs_schema(const NkInputProfile *profile) {
    if (nk_input_profile_uses_second_stick(profile)) return NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION;
    return profile && profile->touch_pad_off ? NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION
                                             : NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION;
}

int nk_input_profile_file_needs_schema(const NkInputProfileFile *doc) {
    int needs = nk_input_profile_needs_schema(doc ? &doc->global : NULL);
    for (int i = 0; doc && i < doc->title_count; i++) {
        const int title = nk_input_profile_needs_schema(&doc->title[i]);
        if (title > needs) needs = title;
    }
    return needs;
}

/**
 * Write `doc` to disk atomically: a temporary file beside the target is fully
 * written and flushed, then renamed over it. An interrupted write therefore
 * leaves the previous file exactly as it was, and a refused document is never
 * written at all.
 */
static NkResult profile_document_write(
    const NkInputProfileFile *doc,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!doc || !file_path || !*file_path) {
        diag_set(diag_buf, diag_buf_sz, "invalid profile or file path");
        return NK_ERROR_GENERIC;
    }

    if (nk_input_profile_validate(&doc->global, diag_buf, diag_buf_sz) != NK_OK) {
        return NK_ERROR_GENERIC;
    }
    for (int i = 0; i < doc->title_count; i++) {
        char entry_diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        if (nk_input_profile_validate(&doc->title[i], entry_diag, sizeof(entry_diag)) != NK_OK) {
            diag_set(diag_buf, diag_buf_sz, "per-title mapping for '%s': %s",
                     doc->title_disc_id[i], entry_diag);
            return NK_ERROR_GENERIC;
        }
    }

    /* A profile a newer player saved is never replaced, and an older one is kept
       as <file>.v<n>.bak before this one replaces it (nk_user_data_schema.h). A file of a
       schema this build reads is not a newer player's, also when this document needs less. */
    if (strlen(file_path) >= NK_MAX_PATH) return NK_ERROR_PATH_TOO_LONG;
    const int schema = nk_input_profile_file_needs_schema(doc);
    long found_version = nk_user_data_file_version(file_path, NK_INPUT_PROFILE_MAX_FILE_BYTES);
    const long replaces = found_version > schema &&
                          found_version <= NK_INPUT_PROFILE_SCHEMA_VERSION ? found_version : schema;
    NkResult guard = nk_user_data_prepare_replace(file_path, replaces,
                                                  NK_INPUT_PROFILE_MAX_FILE_BYTES,
                                                  &found_version);
    if (guard == NK_ERROR_NEWER_SCHEMA) {
        diag_set(diag_buf, diag_buf_sz,
                 "not saved: a newer Nakagawa saved this profile (schema_version %ld; this "
                 "one writes %d), and it is kept as it is", found_version,
                 NK_INPUT_PROFILE_SCHEMA_VERSION);
        return guard;
    }
    if (guard != NK_OK && (found_version == NK_USER_DATA_VERSION_IO_FAILED ||
                           found_version == NK_USER_DATA_VERSION_OVERSIZE)) {
        diag_set(diag_buf, diag_buf_sz,
                 "not saved: the existing profile could not be read to check its "
                 "schema_version, and it is kept as it is");
        return guard;
    }
    if (guard != NK_OK) {
        diag_set(diag_buf, diag_buf_sz,
                 "not saved: the schema_version %ld profile could not be copied to its "
                 ".v%ld.bak backup first", found_version, found_version);
        return guard;
    }

    char tmp_path[NK_MAX_PATH + 8];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", file_path);

    FILE *f = nk_fopen_utf8(tmp_path, "wb");
    if (!f) {
        diag_set(diag_buf, diag_buf_sz, "failed to open temporary file '%s' for writing", tmp_path);
        return NK_ERROR_IO;
    }

    fprintf(f, "{\n");
    fprintf(f, "  \"schema_version\": %d,\n", schema);
    write_mapping_body(f, &doc->global, 2);
    fprintf(f, ",\n");
    fprintf(f, "  \"per_title\": [\n");
    for (int i = 0; i < doc->title_count; i++) {
        char esc_disc[NK_JSON_ESCAPED_SIZE(NK_MAX_DISC_ID_LEN)];
        escape_json(doc->title_disc_id[i], esc_disc, sizeof(esc_disc));
        fprintf(f, "    {\n");
        fprintf(f, "      \"disc_id\": \"%s\",\n", esc_disc);
        fprintf(f, "      \"profile\": {\n");
        write_mapping_body(f, &doc->title[i], 8);
        fprintf(f, "      }\n");
        fprintf(f, "    }%s\n", (i < doc->title_count - 1) ? "," : "");
    }
    fprintf(f, "  ]\n");
    fprintf(f, "}\n");

    /* As in nk_library.c: the file takes the old one's place only once every byte is written and
       on disk. The last flush alone also succeeds after a lost write in the middle (#5588). */
    bool written_whole = !ferror(f) && nk_platform_sync_file(f);
    if (fclose(f) != 0) written_whole = false;
    if (!written_whole) {
        nk_remove_utf8(tmp_path);
        diag_set(diag_buf, diag_buf_sz, "failed to write temporary profile file '%s'", tmp_path);
        return NK_ERROR_IO;
    }

    if (nk_rename_utf8(tmp_path, file_path) != 0) {
        nk_remove_utf8(tmp_path);
        diag_set(diag_buf, diag_buf_sz, "atomic rename failed from '%s' to '%s'", tmp_path, file_path);
        return NK_ERROR_IO;
    }

    return NK_OK;
}

NkResult nk_input_profile_file_save(
    const NkInputProfileFile *doc,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!doc) {
        if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
        diag_set(diag_buf, diag_buf_sz, "null profile document");
        return NK_ERROR_GENERIC;
    }
    return profile_document_write(doc, file_path, diag_buf, diag_buf_sz);
}

NkResult nk_input_profile_save(
    const NkInputProfile *profile,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!profile) {
        diag_set(diag_buf, diag_buf_sz, "invalid profile or file path");
        return NK_ERROR_GENERIC;
    }

    /* The single-profile entry point keeps its v1 meaning: the global mapping,
     * written at the current schema version with no per-title entries. */
    NkInputProfileFile doc;
    nk_input_profile_file_init_default(&doc);
    doc.global = *profile;
    return profile_document_write(&doc, file_path, diag_buf, diag_buf_sz);
}

NkResult nk_input_profile_file_load(
    NkInputProfileFile *doc,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!doc) return NK_ERROR_GENERIC;

    nk_input_profile_file_init_default(doc);

    if (!file_path || !*file_path) {
        diag_set(diag_buf, diag_buf_sz, "file path is null or empty");
        return NK_ERROR_GENERIC;
    }

    /* Not found only when the system says the name is missing: a name it will not show, or
       one that is no file, fails as a file that cannot be opened does. */
    const bool there = nk_platform_file_exists(file_path);
    if (!there && nk_platform_path_missing(file_path)) {
        diag_set(diag_buf, diag_buf_sz, "input profile file not found: '%s'", file_path);
        return NK_ERROR_FILE_NOT_FOUND;
    }

    FILE *f = there ? nk_fopen_utf8(file_path, "rb") : NULL;
    if (!f) {
        diag_set(diag_buf, diag_buf_sz, "failed to open profile file '%s'", file_path);
        return NK_ERROR_IO;
    }

    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);

    if (sz <= 0 || sz > NK_INPUT_PROFILE_MAX_FILE_BYTES) {
        fclose(f);
        diag_set(diag_buf, diag_buf_sz, "profile file size %ld is invalid or exceeds 1 MB", sz);
        return NK_ERROR_IO;
    }

    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        diag_set(diag_buf, diag_buf_sz, "out of memory allocating file buffer");
        return NK_ERROR_OUT_OF_MEMORY;
    }

    size_t read_bytes = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[read_bytes] = '\0';

    NkResult res = nk_input_profile_file_parse_json(doc, buf, read_bytes, diag_buf, diag_buf_sz);
    free(buf);
    return res;
}

NkResult nk_input_profile_load(
    NkInputProfile *out_profile,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (!out_profile) return NK_ERROR_GENERIC;

    NkInputProfileFile doc;
    NkResult res = nk_input_profile_file_load(&doc, file_path, diag_buf, diag_buf_sz);
    *out_profile = doc.global;
    return res;
}

NkResult nk_input_profile_resolve_path(char *out_path, size_t out_path_sz) {
    if (!out_path || out_path_sz == 0) return NK_ERROR_GENERIC;
    out_path[0] = '\0';

    const char *env_path = getenv("NK_INPUT_PROFILE");
    if (!env_path || !env_path[0]) {
        env_path = getenv("SR_INPUT_PROFILE");
    }

    if (env_path && env_path[0]) {
        if (strlen(env_path) >= out_path_sz) return NK_ERROR_GENERIC;
        strncpy(out_path, env_path, out_path_sz - 1);
        out_path[out_path_sz - 1] = '\0';
        return NK_OK;
    }

    char config_dir[1024] = {0};
    if (nk_platform_get_path(NK_PATH_CONFIG, config_dir, sizeof(config_dir))) {
        char sep = nk_platform_path_separator();
        int n = snprintf(out_path, out_path_sz, "%s%cinput_profile.json", config_dir, sep);
        if (n < 0 || (size_t)n >= out_path_sz) return NK_ERROR_GENERIC;
        return NK_OK;
    }

    return NK_ERROR_GENERIC;
}

bool nk_input_profile_padscript_active(void) {
    const char *sp = getenv("SR_PADSCRIPT");
    return sp && sp[0] != '\0';
}

/* -----------------------------------------------------------------------------
 * Runtime Evaluation Helpers
 * -------------------------------------------------------------------------- */

static bool eval_source(
    const NkBindingSource *src,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT],
    int16_t trigger_threshold,
    int16_t trigger_rest,
    int16_t trigger_extreme
) {
    if (!src || src->type == NK_BINDING_NONE) return false;
    switch (src->type) {
    case NK_BINDING_HOST_BUTTON:
        if (host_buttons && src->index >= 0 && src->index < NK_HOST_BUTTON_COUNT) {
            return host_buttons[src->index];
        }
        break;
    case NK_BINDING_HOST_TRIGGER:
        if (host_axes && src->index >= 0 && src->index < NK_HOST_AXIS_COUNT) {
            return nk_input_profile_eval_trigger_calibrated(
                host_axes[src->index], trigger_threshold, trigger_rest, trigger_extreme);
        }
        break;
    case NK_BINDING_HOST_AXIS_POS:
        if (host_axes && src->index >= 0 && src->index < NK_HOST_AXIS_COUNT) {
            return host_axes[src->index] > (src->threshold > 0 ? src->threshold
                                                               : trigger_threshold);
        }
        break;
    case NK_BINDING_HOST_AXIS_NEG:
        if (host_axes && src->index >= 0 && src->index < NK_HOST_AXIS_COUNT) {
            return host_axes[src->index] < -(src->threshold > 0 ? src->threshold
                                                                : trigger_threshold);
        }
        break;
    default:
        break;
    }
    return false;
}

uint32_t nk_input_profile_eval_buttons(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT]
) {
    if (!profile) return 0;
    uint32_t mask = 0;
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        const NkDigitalBinding *b = &profile->psp_buttons[i];
        bool pressed = false;
        if (eval_source(&b->primary, host_buttons, host_axes,
                        profile->trigger_threshold, profile->trigger_rest, profile->trigger_extreme)) {
            pressed = true;
        } else if (eval_source(&b->secondary, host_buttons, host_axes,
                               profile->trigger_threshold, profile->trigger_rest, profile->trigger_extreme)) {
            pressed = true;
        }
        if (pressed) {
            mask |= nk_psp_button_bitmask((NkPspButton)i);
        }
    }
    return mask;
}

void nk_input_profile_eval_analog(
    const NkInputProfile *profile,
    const int16_t host_axes[NK_HOST_AXIS_COUNT],
    uint8_t *out_lx,
    uint8_t *out_ly
) {
    if (out_lx) *out_lx = 128;
    if (out_ly) *out_ly = 128;
    if (!profile || !host_axes) return;

    int ax_idx = profile->axes[NK_PSP_AXIS_ANALOG_X].host_axis;
    if (ax_idx >= 0 && ax_idx < NK_HOST_AXIS_COUNT && out_lx) {
        *out_lx = nk_input_profile_transform_axis_calibrated(
            host_axes[ax_idx],
            profile->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner,
            profile->axes[NK_PSP_AXIS_ANALOG_X].deadzone_outer,
            profile->axes[NK_PSP_AXIS_ANALOG_X].inverted,
            profile->axes[NK_PSP_AXIS_ANALOG_X].rest,
            profile->axes[NK_PSP_AXIS_ANALOG_X].min_val,
            profile->axes[NK_PSP_AXIS_ANALOG_X].max_val
        );
    }

    int ay_idx = profile->axes[NK_PSP_AXIS_ANALOG_Y].host_axis;
    if (ay_idx >= 0 && ay_idx < NK_HOST_AXIS_COUNT && out_ly) {
        *out_ly = nk_input_profile_transform_axis_calibrated(
            host_axes[ay_idx],
            profile->axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner,
            profile->axes[NK_PSP_AXIS_ANALOG_Y].deadzone_outer,
            profile->axes[NK_PSP_AXIS_ANALOG_Y].inverted,
            profile->axes[NK_PSP_AXIS_ANALOG_Y].rest,
            profile->axes[NK_PSP_AXIS_ANALOG_Y].min_val,
            profile->axes[NK_PSP_AXIS_ANALOG_Y].max_val
        );
    }
}

uint32_t nk_input_profile_eval_keys(
    const NkInputProfile *profile,
    const bool *key_down,
    int key_count
) {
    if (!profile || !key_down || key_count <= 0) return 0;
    uint32_t mask = 0;
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        int pri = profile->psp_keys[i].primary;
        int sec = profile->psp_keys[i].secondary;
        if ((pri > NK_HOST_KEY_NONE && pri < key_count && key_down[pri]) ||
            (sec > NK_HOST_KEY_NONE && sec < key_count && key_down[sec])) {
            mask |= nk_psp_button_bitmask((NkPspButton)i);
        }
    }
    return mask;
}

/* True while a bound key of `binding` is held. */
static bool key_binding_held(const NkKeyBinding *binding, const bool *key_down, int key_count) {
    const int slots[2] = { binding->primary, binding->secondary };
    for (int s = 0; s < 2; s++) {
        if (slots[s] > NK_HOST_KEY_NONE && slots[s] < key_count && key_down[slots[s]]) return true;
    }
    return false;
}

bool nk_input_profile_eval_key_analog(
    const NkInputProfile *profile,
    const bool *key_down,
    int key_count,
    uint8_t *lx,
    uint8_t *ly
) {
    if (!profile || !key_down || key_count <= 0) return false;
    bool moved = false;
    if (lx) {
        bool left = key_binding_held(&profile->stick_keys[NK_PSP_STICK_LEFT], key_down, key_count);
        bool right = key_binding_held(&profile->stick_keys[NK_PSP_STICK_RIGHT], key_down, key_count);
        if (left != right) {
            *lx = right ? 255 : 0;
            moved = true;
        }
    }
    if (ly) {
        bool up = key_binding_held(&profile->stick_keys[NK_PSP_STICK_UP], key_down, key_count);
        bool down = key_binding_held(&profile->stick_keys[NK_PSP_STICK_DOWN], key_down, key_count);
        if (up != down) {
            *ly = down ? 255 : 0;
            moved = true;
        }
    }
    return moved;
}

uint32_t nk_input_profile_key_buttons(const NkInputProfile *profile, int key) {
    if (!profile || key <= NK_HOST_KEY_NONE) return 0;
    uint32_t mask = 0;
    for (int i = 0; i < NK_PSP_BTN_COUNT; i++) {
        if (profile->psp_keys[i].primary == key || profile->psp_keys[i].secondary == key) {
            mask |= nk_psp_button_bitmask((NkPspButton)i);
        }
    }
    return mask;
}

bool nk_second_stick_can_press(NkPspButton btn) {
    return (int)btn >= 0 && (int)btn < NK_PSP_BTN_COUNT && btn != NK_PSP_BTN_HOME &&
           btn != NK_PSP_BTN_HOLD;
}

bool nk_second_stick_has_button(const NkSecondStick *second) {
    for (int d = 0; second && d < NK_PSP_STICK_DIR_COUNT; d++) {
        if (second->control[d]) return true;
    }
    return false;
}

void nk_input_profile_clear_second_stick(NkInputProfile *profile) {
    if (!profile) return;
    profile->aim.second_stick = false;
    memset(&profile->second_stick, 0, sizeof(profile->second_stick));
    profile->second_stick.deadzone = NK_SECOND_STICK_DEFAULT_DEADZONE;
    profile->second_stick.threshold = NK_SECOND_STICK_DEFAULT_THRESHOLD;
}

bool nk_input_profile_uses_second_stick(const NkInputProfile *profile) {
    if (!profile) return false;
    const NkSecondStick *second = &profile->second_stick;
    return nk_second_stick_has_button(second) || profile->aim.second_stick || second->deadzone != NK_SECOND_STICK_DEFAULT_DEADZONE ||
           second->threshold != NK_SECOND_STICK_DEFAULT_THRESHOLD;
}

void nk_second_stick_axes(const NkInputProfile *profile, NkHostGamepadAxis *x, NkHostGamepadAxis *y) {
    bool nub_on_right = false;
    for (int i = 0; profile && i < NK_PSP_AXIS_COUNT; i++) {
        if (profile->axes[i].host_axis == NK_HOST_AXIS_RIGHTX ||
            profile->axes[i].host_axis == NK_HOST_AXIS_RIGHTY) nub_on_right = true;
    }
    if (x) *x = nub_on_right ? NK_HOST_AXIS_LEFTX : NK_HOST_AXIS_RIGHTX;
    if (y) *y = nub_on_right ? NK_HOST_AXIS_LEFTY : NK_HOST_AXIS_RIGHTY;
}

void nk_second_stick_state_reset(NkSecondStickState *state) {
    if (!state) return;
    state->held = 0u;
    state->wait_centre = true;
}

uint32_t nk_second_stick_buttons(const NkSecondStick *cfg, NkSecondStickState *state, int32_t x,
                                 int32_t y, uint32_t others) {
    static const uint32_t opposites[2] = {NK_PSP_BTN_LEFT_BIT | NK_PSP_BTN_RIGHT_BIT,
                                          NK_PSP_BTN_UP_BIT | NK_PSP_BTN_DOWN_BIT};
    if (!cfg || !state) return 0u;
    const int32_t travel[NK_PSP_STICK_DIR_COUNT] = {
        [NK_PSP_STICK_UP] = -y, [NK_PSP_STICK_DOWN] = y,
        [NK_PSP_STICK_LEFT] = -x, [NK_PSP_STICK_RIGHT] = x,
    };
    uint32_t buttons = 0u;
    bool centred = true;
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        if (travel[d] > cfg->deadzone) centred = false;
    }
    if (centred) state->wait_centre = false;
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        const uint8_t bit = (uint8_t)(1u << d);
        const int32_t past = state->held & bit ? cfg->deadzone : cfg->threshold;
        if (state->wait_centre || travel[d] <= past) {
            state->held &= (uint8_t)~bit;
            continue;
        }
        state->held |= bit;
        if (cfg->control[d]) buttons |= nk_psp_button_bitmask((NkPspButton)(cfg->control[d] - 1));
    }
    for (int i = 0; i < 2; i++) {
        if (((buttons | others) & opposites[i]) == opposites[i]) buttons &= ~opposites[i];
    }
    return buttons;
}

uint32_t nk_input_profile_eval_navigation(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT]
) {
    if (!profile) return 0;
    uint32_t mask = 0;
    for (int i = 0; i < NK_NAV_ACTION_COUNT; i++) {
        const NkDigitalBinding *b = &profile->nav_bindings[i];
        bool active = false;
        if (eval_source(&b->primary, host_buttons, host_axes,
                        profile->trigger_threshold, profile->trigger_rest, profile->trigger_extreme)) {
            active = true;
        } else if (eval_source(&b->secondary, host_buttons, host_axes,
                               profile->trigger_threshold, profile->trigger_rest, profile->trigger_extreme)) {
            active = true;
        }
        if (active) {
            mask |= (1u << i);
        }
    }
    return mask;
}

/* -----------------------------------------------------------------------------
 * Overlay input gate (#1159)
 * -------------------------------------------------------------------------- */

#define NK_INPUT_GATE_STICK_CENTRE 128u

void nk_input_gate_init(NkInputGate *gate) {
    if (!gate) return;
    gate->claimed = false;
    gate->hidden = 0u;
    gate->stick_hidden = false;
}

void nk_input_gate_claim(NkInputGate *gate) {
    if (!gate) return;
    gate->claimed = true;
    gate->hidden = 0u;
    gate->stick_hidden = false;
}

void nk_input_gate_release(NkInputGate *gate, uint32_t held, uint8_t lx, uint8_t ly) {
    if (!gate || !gate->claimed) return;
    gate->claimed = false;
    gate->hidden = held;
    gate->stick_hidden = lx != NK_INPUT_GATE_STICK_CENTRE || ly != NK_INPUT_GATE_STICK_CENTRE;
}

void nk_input_gate_apply(NkInputGate *gate, uint32_t *held, uint32_t *pressed,
                         uint8_t *lx, uint8_t *ly) {
    if (!gate) return;
    if (gate->claimed) {
        if (held) *held = 0u;
        if (pressed) *pressed = 0u;
        if (lx) *lx = NK_INPUT_GATE_STICK_CENTRE;
        if (ly) *ly = NK_INPUT_GATE_STICK_CENTRE;
        return;
    }
    if (held) {
        /* A hidden button shows again once it is up, or once it went down anew. */
        gate->hidden &= *held & ~(pressed ? *pressed : 0u);
        *held &= ~gate->hidden;
    }
    if (pressed) *pressed &= ~gate->hidden;
    if (gate->stick_hidden && lx && ly && *lx == NK_INPUT_GATE_STICK_CENTRE &&
        *ly == NK_INPUT_GATE_STICK_CENTRE) {
        gate->stick_hidden = false;
    }
    if (gate->stick_hidden) {
        if (lx) *lx = NK_INPUT_GATE_STICK_CENTRE;
        if (ly) *ly = NK_INPUT_GATE_STICK_CENTRE;
    }
}

/* -----------------------------------------------------------------------------
 * Mouse aiming (#1791)
 * -------------------------------------------------------------------------- */

void nk_aim_state_reset(NkAimState *state) {
    if (state) memset(state, 0, sizeof(*state));
}

/* One axis: smooth the poll's counts, then scale to a deflection from the centre. */
static int aim_axis_deflection(const NkAimConfig *cfg, int32_t *carry, int32_t counts,
                               bool invert) {
    const int64_t fresh = (int64_t)counts * 256;
    const int64_t keep = cfg->smoothing;
    int64_t smoothed = (fresh * (100 - keep) + (int64_t)*carry * keep) / 100;
    if (smoothed > INT32_MAX) smoothed = INT32_MAX;
    if (smoothed < INT32_MIN) smoothed = INT32_MIN;
    *carry = (int32_t)smoothed;

    int64_t d = smoothed * cfg->sensitivity * 127 / (256LL * 100 * NK_AIM_FULL_DEFLECTION_COUNTS);
    if (d > 127) d = 127;
    if (d < -127) d = -127;
    return invert ? -(int)d : (int)d;
}

bool nk_aim_apply(const NkAimConfig *cfg, NkAimState *state, int32_t dx, int32_t dy,
                  uint8_t *lx, uint8_t *ly) {
    if (!state) return false;
    if (!cfg || !cfg->mouse || cfg->sensitivity < NK_AIM_SENSITIVITY_MIN ||
        cfg->sensitivity > NK_AIM_SENSITIVITY_MAX || cfg->smoothing > NK_AIM_SMOOTHING_MAX) {
        nk_aim_state_reset(state);
        return false;
    }
    const int x = aim_axis_deflection(cfg, &state->sx, dx, cfg->invert_x);
    const int y = aim_axis_deflection(cfg, &state->sy, dy, cfg->invert_y);
    bool moved = false;
    if (x != 0 && lx) { *lx = (uint8_t)(128 + x); moved = true; }
    if (y != 0 && ly) { *ly = (uint8_t)(128 + y); moved = true; }
    return moved;
}

/* ---- touch controls (#3444 stage 5, #360) --------------------------------- */

/* The layout is nk_touch_zones (nk_input_profile.h), in window heights: a pad whose area is the
 * whole window, one high and `shape.aspect` wide. */
static void touch_zones_for(NkTouchShape shape, const NkTouchLayout *layout,
                            NkTouchZone z[NK_TOUCH_ZONE_COUNT]) {
    const NkTouchArea unit = {0.0f, 0.0f, shape.aspect, 1.0f,
                              shape.height_mm > 0.0f ? 1.0f / shape.height_mm : 0.0f};
    nk_touch_layout_zones(&unit, layout, z);
}

static NkTouchShape touch_shape(NkTouchShape shape) {
    if (!(shape.aspect > 0.0f)) shape.aspect = NK_TOUCH_DEFAULT_ASPECT;
    return shape;
}

static bool touch_in_circle(float x, float y, float cx, float cy, float r) {
    const float dx = x - cx;
    const float dy = y - cy;
    return dx * dx + dy * dy <= r * r;
}

/* Whether a point lies in a zone, its rectangle or its disc, edges included, or no more than
 * `slack` outside it. A zone at the screen's edge ends there only up to rounding: R's x + w can
 * come out a hair short of the right edge, where a finger in the last column is (#5951). A
 * rectangle therefore takes a hundredth of a pixel more on each side (`edge`, in window heights),
 * far less than any gap between zones. */
static bool touch_in_zone(const NkTouchZone *z, float x, float y, float slack) {
    const float edge = slack + 1.0e-5f;
    if (z->round) return touch_in_circle(x, y, z->cx, z->cy, z->r + slack);
    return x >= z->x - edge && x <= z->x + z->w + edge && y >= z->y - edge &&
           y <= z->y + z->h + edge;
}

/* The zone a finger at a point `x` window heights from the left edge holds, when it held `held`
 * before: the button or the D-pad under it, else the one it held while it is only a little
 * outside; NK_TOUCH_ZONE_COUNT for none. */
static int touch_zone_at(const NkTouchZone z[NK_TOUCH_ZONE_COUNT], float x, float y, int held) {
    for (int i = NK_TOUCH_ZONE_L; i <= NK_TOUCH_ZONE_DPAD; i++) {
        if (touch_in_zone(&z[i], x, y, 0.0f)) return i;
    }
    if (held != NK_TOUCH_ZONE_COUNT && touch_in_zone(&z[held], x, y, z[held].slack)) return held;
    return NK_TOUCH_ZONE_COUNT;
}

/* What a finger there presses: L, R, Select, Start and the face buttons their own; the D-pad's
 * eight sectors of 45 degrees one direction or, on a diagonal, two. */
static uint32_t touch_zone_buttons(const NkTouchZone *q, int zone, float x, float y) {
    if (zone != NK_TOUCH_ZONE_DPAD) return q->buttons;
    if (touch_in_circle(x, y, q->cx, q->cy, q->dead_r)) return 0;
    const float dx = x - q->cx;
    const float dy = y - q->cy;
    const float adx = dx < 0.0f ? -dx : dx;
    const float ady = dy < 0.0f ? -dy : dy;
    uint32_t bits = 0;
    /* tan(22.5 degrees) is about 0.4142. */
    if (adx * 0.4142f <= ady) bits |= dy < 0.0f ? NK_PSP_BTN_UP_BIT : NK_PSP_BTN_DOWN_BIT;
    if (ady * 0.4142f <= adx) bits |= dx < 0.0f ? NK_PSP_BTN_LEFT_BIT : NK_PSP_BTN_RIGHT_BIT;
    return bits;
}

/* Whether a finger that lands here takes the stick: in its zone, or near it and clear of every
 * other zone and the room round that zone. */
static bool touch_lands_on_stick(const NkTouchZone z[NK_TOUCH_ZONE_COUNT], float x, float y) {
    const NkTouchZone *stick = &z[NK_TOUCH_ZONE_STICK];
    if (touch_in_zone(stick, x, y, 0.0f)) return true;
    if (!touch_in_zone(stick, x, y, stick->slack)) return false;
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) {
        if (i != NK_TOUCH_ZONE_STICK && touch_in_zone(&z[i], x, y, z[i].slack)) return false;
    }
    return true;
}

/* One stick axis: a drag of the radius from the stick's centre is full deflection, and a longer
 * one stays there. A stick centred close to the screen's edge, `room` away on that side, is
 * fully pushed before the finger runs off the glass. Only the axis towards that edge is shortened,
 * so a slanted drag there leans towards the edge. 128 is the middle, so the low side has one step
 * more. */
static uint8_t touch_stick_byte(float delta, float radius, float room) {
    float travel = room - 0.2f * radius;
    if (travel > radius) travel = radius;
    if (travel < 0.35f * radius) travel = 0.35f * radius;
    float norm = delta / travel;
    if (norm < -1.0f) norm = -1.0f;
    if (norm > 1.0f) norm = 1.0f;
    const float v = norm >= 0.0f ? 128.0f + norm * 127.0f : 128.0f + norm * 128.0f;
    return (uint8_t)(int)(v + 0.5f);
}

void nk_touch_controls_init(NkTouchControls *tc) {
    if (!tc) return;
    memset(tc, 0, sizeof(*tc));
}

static int touch_find_slot(const NkTouchControls *tc, int64_t finger_id) {
    for (int i = 0; i < NK_TOUCH_MAX_FINGERS; i++) {
        if (tc->fingers[i].active && tc->fingers[i].finger_id == finger_id) return i;
    }
    return -1;
}

static bool touch_stick_claimed(const NkTouchControls *tc) {
    for (int i = 0; i < NK_TOUCH_MAX_FINGERS; i++) {
        if (tc->fingers[i].active && tc->fingers[i].is_stick) return true;
    }
    return false;
}

/* What a finger at (x, y), in window heights, holds: the stick, whose centre it draws along past
 * the rim, or a button. The rim is where either axis is fully pushed, and the centre moves on the
 * line to the finger, so the direction stays the finger's, but for a centre so close to the screen's
 * edge that touch_stick_byte shortens the way there. */
static void touch_place(NkTouchFinger *f, const NkTouchZone z[NK_TOUCH_ZONE_COUNT], float x, float y,
                        float aspect) {
    if (!f->is_stick) {
        f->zone = touch_zone_at(z, x, y, f->zone);
        f->buttons = f->zone == NK_TOUCH_ZONE_COUNT ? 0u : touch_zone_buttons(&z[f->zone], f->zone, x, y);
        return;
    }
    const float r = z[NK_TOUCH_ZONE_STICK].r;
    const float dx = x - f->cx, dy = y - f->cy;
    const float adx = dx < 0.0f ? -dx : dx, ady = dy < 0.0f ? -dy : dy;
    const float reach = adx > ady ? adx : ady;
    if (reach > r) {
        f->cx = x - dx * r / reach;
        f->cy = y - dy * r / reach;
    }
    f->lx = touch_stick_byte(x - f->cx, r, x < f->cx ? f->cx : aspect - f->cx);
    f->ly = touch_stick_byte(y - f->cy, r, y < f->cy ? f->cy : 1.0f - f->cy);
}

bool nk_touch_controls_finger_down(NkTouchControls *tc, int64_t finger_id, float x, float y,
                                   NkTouchShape shape) {
    if (!tc) return false;
    /* A finger already down lost its UP. It starts over in its own slot, which is let go
     * first so that it does not count as the stick finger it may have been. */
    int slot = touch_find_slot(tc, finger_id);
    if (slot >= 0) {
        tc->fingers[slot].active = false;
    } else {
        for (int i = 0; i < NK_TOUCH_MAX_FINGERS && slot < 0; i++) {
            if (!tc->fingers[i].active) slot = i;
        }
        if (slot < 0) return false;   /* every slot has a finger: this one is ignored */
    }
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    shape = touch_shape(shape);
    touch_zones_for(shape, tc->layout, z);
    x *= shape.aspect;
    /* Leave the slot free so a slide from Pause cannot press a game button. */
    if (touch_in_zone(&z[NK_TOUCH_ZONE_PAUSE], x, y, 0.0f)) return true;
    NkTouchFinger *f = &tc->fingers[slot];
    f->finger_id = finger_id;
    f->is_stick = !touch_stick_claimed(tc) && touch_lands_on_stick(z, x, y);
    f->zone = NK_TOUCH_ZONE_COUNT;
    f->buttons = 0u;
    f->cx = x;
    f->cy = y;
    f->lx = f->ly = 128;
    touch_place(f, z, x, y, shape.aspect);
    f->active = true;
    return false;
}

void nk_touch_controls_finger_motion(NkTouchControls *tc, int64_t finger_id, float x, float y,
                                     NkTouchShape shape) {
    if (!tc) return;
    const int slot = touch_find_slot(tc, finger_id);
    if (slot < 0) return;
    NkTouchZone z[NK_TOUCH_ZONE_COUNT];
    shape = touch_shape(shape);
    touch_zones_for(shape, tc->layout, z);
    touch_place(&tc->fingers[slot], z, x * shape.aspect, y, shape.aspect);
}

void nk_touch_controls_finger_up(NkTouchControls *tc, int64_t finger_id) {
    if (!tc) return;
    const int slot = touch_find_slot(tc, finger_id);
    if (slot >= 0) tc->fingers[slot].active = false;
}

void nk_touch_controls_sample(const NkTouchControls *tc, uint32_t *out_buttons,
                              uint8_t *out_lx, uint8_t *out_ly) {
    uint32_t buttons = 0;
    uint8_t lx = 128;
    uint8_t ly = 128;
    if (tc) {
        for (int i = 0; i < NK_TOUCH_MAX_FINGERS; i++) {
            const NkTouchFinger *f = &tc->fingers[i];
            if (!f->active) continue;
            buttons |= f->buttons;
            if (f->is_stick) {
                lx = f->lx;
                ly = f->ly;
            }
        }
    }
    if (out_buttons) *out_buttons = buttons;
    if (out_lx) *out_lx = lx;
    if (out_ly) *out_ly = ly;
}

bool nk_touch_controls_stick_centre(const NkTouchControls *tc, float *cx, float *cy) {
    for (int i = 0; tc && i < NK_TOUCH_MAX_FINGERS; i++) {
        const NkTouchFinger *f = &tc->fingers[i];
        if (!f->active || !f->is_stick) continue;
        *cx = f->cx;
        *cy = f->cy;
        return true;
    }
    return false;
}

/* -----------------------------------------------------------------------------
 * Controllers SDL has no layout for (#2576)
 * -------------------------------------------------------------------------- */

NkResult nk_pad_mappings_path(char *out_path, size_t out_path_sz) {
    char config_dir[1024] = {0};
    if (!out_path || out_path_sz == 0) return NK_ERROR_GENERIC;
    out_path[0] = '\0';
    if (!nk_platform_get_path(NK_PATH_CONFIG, config_dir, sizeof(config_dir))) return NK_ERROR_GENERIC;
    int n = snprintf(out_path, out_path_sz, "%s%c%s", config_dir, nk_platform_path_separator(),
                     NK_PAD_MAPPINGS_FILE);
    if (n < 0 || (size_t)n >= out_path_sz) {
        out_path[0] = '\0';
        return NK_ERROR_GENERIC;
    }
    return NK_OK;
}

typedef struct {
    const char *text;   /* not terminated */
    size_t len;
} PadSpan;

/* The next line at *pos, without its line end; *pos moves past that end. */
static PadSpan pad_next_line(const char *text, size_t len, size_t *pos) {
    PadSpan line = {text + *pos, 0u};
    const char *end = memchr(line.text, '\n', len - *pos);
    line.len = end ? (size_t)(end - line.text) : len - *pos;
    *pos += line.len + (end ? 1u : 0u);
    if (line.len > 0u && line.text[line.len - 1u] == '\r') line.len--;
    return line;
}

/* The comma-separated field at *pos; false past the last one. */
static bool pad_next_field(PadSpan line, size_t *pos, PadSpan *field) {
    if (*pos >= line.len) return false;
    field->text = line.text + *pos;
    const char *end = memchr(field->text, ',', line.len - *pos);
    field->len = end ? (size_t)(end - field->text) : line.len - *pos;
    *pos += field->len + 1u;
    return true;
}

static bool pad_span_is(PadSpan span, const char *word) {
    return span.len == strlen(word) && memcmp(span.text, word, span.len) == 0;
}

/* A mapping's parts: its GUID, its name, and the platform it is for, empty for any. False for a
 * blank line, a comment and a line with no GUID or name. */
static bool pad_line_parts(PadSpan line, PadSpan *guid, PadSpan *platform) {
    size_t pos = 0u;
    PadSpan name, field;
    platform->text = line.text;
    platform->len = 0u;
    if (line.len == 0u || line.text[0] == '#') return false;
    if (!pad_next_field(line, &pos, guid) || guid->len == 0u) return false;
    if (!pad_next_field(line, &pos, &name)) return false;
    while (pad_next_field(line, &pos, &field)) {
        static const char kPlatform[] = "platform:";
        const size_t key = sizeof(kPlatform) - 1u;
        if (field.len > key && memcmp(field.text, kPlatform, key) == 0) {
            platform->text = field.text + key;
            platform->len = field.len - key;
        }
    }
    return true;
}

/* SDL calls the Mac "macOS"; mapping files write its older name, "Mac OS X". */
static bool pad_platform_matches(PadSpan platform, const char *wanted) {
    return platform.len == 0u || !wanted || pad_span_is(platform, wanted) ||
           (strcmp(wanted, "macOS") == 0 && pad_span_is(platform, "Mac OS X"));
}

static bool pad_guid_equal(PadSpan a, PadSpan b) {
    if (a.len != b.len) return false;
    for (size_t i = 0; i < a.len; i++) {
        if (tolower((unsigned char)a.text[i]) != tolower((unsigned char)b.text[i])) return false;
    }
    return true;
}

/* The whole file, which the caller frees. NK_ERROR_FILE_NOT_FOUND when there is none. */
static NkResult pad_mappings_read(const char *path, char **out, size_t *out_len, const char **why) {
    *out = NULL;
    *out_len = 0u;
    *why = "it could not be read";
    if (!path || !path[0]) return NK_ERROR_GENERIC;
    FILE *f = nk_platform_open_regular_file(path);
    if (!f) {
        if (!nk_platform_file_exists(path) && !nk_platform_dir_exists(path)) {
            return NK_ERROR_FILE_NOT_FOUND;
        }
        *why = "it is no ordinary file, or could not be opened";
        return NK_ERROR_IO;
    }
    size_t cap = 4096u;
    size_t len = 0u;
    char *text = malloc(cap);
    NkResult result = text ? NK_OK : NK_ERROR_OUT_OF_MEMORY;
    while (result == NK_OK) {
        len += fread(text + len, 1u, cap - len, f);
        if (len > (size_t)NK_PAD_MAPPINGS_MAX_BYTES) {
            *why = "it is larger than 4 MB";
            result = NK_ERROR_IO;
            break;
        }
        if (len < cap) break;
        const size_t more_cap = cap * 2u;
        char *more = realloc(text, more_cap);
        if (!more) {
            *why = "there is not enough memory";
            result = NK_ERROR_OUT_OF_MEMORY;
            break;
        }
        text = more;
        cap = more_cap;
    }
    if (result == NK_OK && ferror(f)) result = NK_ERROR_IO;
    fclose(f);
    if (result != NK_OK) {
        free(text);
        return result;
    }
    *out = text;
    *out_len = len;
    return NK_OK;
}

int nk_pad_mappings_load(const char *path, const char *platform, NkPadMappingAdd add, void *user,
                         FILE *log, const char *log_prefix) {
    char *text;
    size_t len;
    const char *why;
    int taken = 0;
    int refused = 0;
    if (!add) return -1;
    if (!log_prefix) log_prefix = "";
    const NkResult read = pad_mappings_read(path, &text, &len, &why);
    if (read == NK_ERROR_FILE_NOT_FOUND) return 0;
    if (read != NK_OK) {
        if (log) fprintf(log, "%s" NK_PAD_MAPPINGS_FILE " is not used: %s\n", log_prefix, why);
        return -1;
    }
    size_t pos = len >= 3u && memcmp(text, "\xEF\xBB\xBF", 3u) == 0 ? 3u : 0u;
    for (int number = 1; pos < len; number++) {
        PadSpan line = pad_next_line(text, len, &pos);
        PadSpan guid, line_platform;
        const char *error = NULL;
        if (line.len == 0u || line.text[0] == '#') continue;
        if (!pad_line_parts(line, &guid, &line_platform)) {
            error = "no GUID and name";
        } else if (!pad_platform_matches(line_platform, platform)) {
            continue;
        } else if (line.len >= NK_PAD_MAPPING_LINE_MAX) {
            error = "too long";
        } else if (memchr(line.text, '\0', line.len)) {
            error = "not text";
        } else {
            char copy[NK_PAD_MAPPING_LINE_MAX];
            memcpy(copy, line.text, line.len);
            copy[line.len] = '\0';
            error = add(user, copy);
            if (!error) taken++;
        }
        if (error && refused++ < NK_PAD_MAPPINGS_REFUSALS_NAMED && log) {
            /* SDL's reason can quote the line, which may hold anything. */
            char reason[161];
            size_t n = 0u;
            for (; error[n] && n + 1u < sizeof(reason); n++) {
                const unsigned char c = (unsigned char)error[n];
                reason[n] = c < 0x20u || c > 0x7Eu ? '?' : (char)c;
            }
            reason[n] = '\0';
            fprintf(log, "%s" NK_PAD_MAPPINGS_FILE " line %d is not used: %s\n", log_prefix,
                    number, reason);
        }
    }
    if (refused > NK_PAD_MAPPINGS_REFUSALS_NAMED && log) {
        fprintf(log, "%s" NK_PAD_MAPPINGS_FILE ": %d more lines are not used\n", log_prefix,
                refused - NK_PAD_MAPPINGS_REFUSALS_NAMED);
    }
    free(text);
    return taken;
}

static bool pad_same_mapping(PadSpan line, PadSpan guid, PadSpan platform) {
    PadSpan line_guid, line_platform;
    return pad_line_parts(line, &line_guid, &line_platform) && pad_guid_equal(line_guid, guid) &&
           (line_platform.len == 0u || platform.len == 0u ||
            (line_platform.len == platform.len &&
             memcmp(line_platform.text, platform.text, platform.len) == 0));
}

char *nk_pad_mappings_replace(const char *text, size_t text_len, const char *line, size_t *out_len) {
    PadSpan added = {line, line ? strlen(line) : 0u};
    PadSpan guid, platform;
    if ((!text && text_len > 0u) || !out_len || !line || strpbrk(line, "\r\n") ||
        !pad_line_parts(added, &guid, &platform)) {
        return NULL;
    }
    /* The added line, the end of an unfinished last line, and its own: "\r\n" twice at most. */
    char *out = malloc(text_len + added.len + 5u);
    size_t used = 0u;
    bool placed = false;
    const char *end = text_len > 0u && memchr(text, '\r', text_len) ? "\r\n" : "\n";
    if (!out) return NULL;
    size_t pos = text_len >= 3u && memcmp(text, "\xEF\xBB\xBF", 3u) == 0 ? 3u : 0u;
    if (pos > 0u) memcpy(out, text, pos);
    used = pos;
    while (pos < text_len) {
        const size_t start = pos;
        const PadSpan old = pad_next_line(text, text_len, &pos);
        if (pad_same_mapping(old, guid, platform)) {
            if (placed) continue;   /* a second line of the same controller goes */
            memcpy(out + used, added.text, added.len);
            used += added.len;
            memcpy(out + used, old.text + old.len, pos - start - old.len);   /* its line end */
            used += pos - start - old.len;
            placed = true;
        } else {
            memcpy(out + used, text + start, pos - start);
            used += pos - start;
        }
    }
    if (!placed) {
        if (used > 0u && text[text_len - 1u] != '\n' && !(text_len == 3u && used == 3u)) {
            memcpy(out + used, end, strlen(end));
            used += strlen(end);
        }
        memcpy(out + used, added.text, added.len);
        used += added.len;
        memcpy(out + used, end, strlen(end));
        used += strlen(end);
    }
    *out_len = used;
    return out;
}

NkResult nk_pad_mappings_save(const char *path, const char *line, char *diag_buf,
                              size_t diag_buf_sz) {
    char *text;
    size_t len;
    const char *why;
    char tmp_path[NK_MAX_PATH + 8];
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    NkResult result = pad_mappings_read(path, &text, &len, &why);
    if (result != NK_OK && result != NK_ERROR_FILE_NOT_FOUND) {
        diag_set(diag_buf, diag_buf_sz, "%s", why);
        return result;
    }
    size_t out_len = 0u;
    char *out = nk_pad_mappings_replace(text, len, line, &out_len);
    free(text);
    if (!out || out_len > (size_t)NK_PAD_MAPPINGS_MAX_BYTES) {
        diag_set(diag_buf, diag_buf_sz, "%s", out ? "it would be larger than 4 MB"
                                                  : "the layout could not be written down");
        free(out);
        return NK_ERROR_GENERIC;
    }
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    FILE *f = n > 0 && (size_t)n < sizeof(tmp_path) ? nk_fopen_utf8(tmp_path, "wb") : NULL;
    if (!f) {
        free(out);
        diag_set(diag_buf, diag_buf_sz, "the folder cannot be written to");
        return NK_ERROR_IO;
    }
    bool whole = fwrite(out, 1u, out_len, f) == out_len && nk_platform_sync_file(f);
    if (fclose(f) != 0) whole = false;
    free(out);
    if (!whole || nk_rename_utf8(tmp_path, path) != 0) {
        nk_remove_utf8(tmp_path);
        diag_set(diag_buf, diag_buf_sz, "it could not be written");
        return NK_ERROR_IO;
    }
    return NK_OK;
}

bool nk_pad_mappings_has(const char *path, const char *guid, const char *platform) {
    char *text;
    size_t len;
    const char *why;
    bool found = false;
    if (!guid || !guid[0] || pad_mappings_read(path, &text, &len, &why) != NK_OK) return false;
    const PadSpan wanted = {guid, strlen(guid)};
    size_t pos = len >= 3u && memcmp(text, "\xEF\xBB\xBF", 3u) == 0 ? 3u : 0u;
    while (pos < len && !found) {
        PadSpan line_guid, line_platform;
        const PadSpan line = pad_next_line(text, len, &pos);
        found = pad_line_parts(line, &line_guid, &line_platform) &&
                pad_guid_equal(line_guid, wanted) && pad_platform_matches(line_platform, platform);
    }
    free(text);
    return found;
}
