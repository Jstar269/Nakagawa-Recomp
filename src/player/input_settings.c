/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "input_settings.h"
#include "nk_platform.h"
#include "nk_shared_helpers.h"
#include "nk_user_data_schema.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *kControlDisplayNames[INPUT_CONTROL_TOTAL_COUNT] = {
    "Select",
    "Start",
    "D-pad up",
    "D-pad right",
    "D-pad down",
    "D-pad left",
    "L trigger (L1)",
    "R trigger (R1)",
    "Triangle",
    "Circle",
    "Cross",
    "Square",
    "Home",
    "Hold",
    "Analog stick",
    "Stick up",
    "Stick down",
    "Stick left",
    "Stick right"
};

/* The two family names measured on Windows (#4312) and SDL 3.4.22's Bluetooth mapping. */
static bool controller_name_is_generic(const char *name) {
    return !name || !name[0] || strcmp(name, "Xbox One Controller") == 0 ||
           strcmp(name, "Xbox One Game Controller") == 0 ||
           strcmp(name, "Xbox Elite Wireless Controller") == 0;
}

bool input_settings_needs_pad_model(const char *name, uint16_t vendor, uint16_t product) {
    return vendor == 0x045e && product == 0x02ff && controller_name_is_generic(name);
}

uint16_t input_settings_listed_product(uint16_t vendor, uint16_t product,
                                       const uint16_t *vendors, const uint16_t *products,
                                       size_t listed, size_t pads) {
    if (!input_settings_needs_pad_model(NULL, vendor, product) || pads != 1 || !vendors || !products)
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

const char *input_settings_controller_name(const char *name, uint16_t vendor, uint16_t product) {
    if (!controller_name_is_generic(name)) return name;

    /* SDL 3.4.22 controller_list.h identifies these Microsoft products as
       Elite Series 2 (USB, Bluetooth and BLE). The IDs do not distinguish Core. */
    if (vendor == 0x045e && (product == 0x0b00 || product == 0x0b05 || product == 0x0b22)) {
        return "Xbox Elite Series 2";
    }
    return name ? name : "";
}

const char *input_settings_control_name(int control_idx) {
    if (control_idx >= 0 && control_idx < INPUT_CONTROL_TOTAL_COUNT) {
        return kControlDisplayNames[control_idx];
    }
    return "Unknown Control";
}

bool input_settings_control_has_keys(int control_idx) {
    return (control_idx >= 0 && control_idx < INPUT_CONTROL_DIGITAL_COUNT) ||
           (control_idx >= INPUT_CONTROL_STICK_UP && control_idx <= INPUT_CONTROL_STICK_RIGHT);
}

bool input_settings_control_bindable(const InputSettingsState *state, int control_idx) {
    if (!state) return false;
    if (state->device == INPUT_DEVICE_KEYBOARD) return input_settings_control_has_keys(control_idx);
    return control_idx >= 0 && control_idx < INPUT_CONTROL_DIGITAL_COUNT;
}

/* The keyboard keys of a control that has them: a PSP button's, or a stick
   direction's (InputControlIndex keeps NkPspStickDir's order). */
static NkKeyBinding *control_keys(NkInputProfile *profile, int control_idx) {
    if (!input_settings_control_has_keys(control_idx)) return NULL;
    if (control_idx < INPUT_CONTROL_DIGITAL_COUNT) return &profile->psp_keys[control_idx];
    return &profile->stick_keys[control_idx - INPUT_CONTROL_STICK_UP];
}

static const NkKeyBinding *control_keys_const(const NkInputProfile *profile, int control_idx) {
    return control_keys((NkInputProfile *)profile, control_idx);
}

/* A host input by the label the connected pad prints on it, the name the pause menu's
   Controls table gives it (src/rt/overlay/overlay_controls.c) for that pad's family
   (#4987): Cross on a PlayStation-type pad, A on an Xbox-type one and B on a
   Switch-type one for the same south button. A pad of no known family gets the label
   with its other common name in brackets. Each is short enough that a control's two
   inputs together fit its button on the Controls page (INPUT_SETTINGS_BINDING_TEXT_MAX).
   Every button the profile knows has a row: none is shown by its profile name. */
static const char *const kPadButtonWords[NK_HOST_BUTTON_COUNT][INPUT_PAD_NAMES_COUNT] = {
    /*                                  neutral              A south           A east               shapes */
    [NK_HOST_BUTTON_SOUTH]          = {"A (Cross)",         "A",              "B",                 "Cross"},
    [NK_HOST_BUTTON_EAST]           = {"B (Circle)",        "B",              "A",                 "Circle"},
    [NK_HOST_BUTTON_WEST]           = {"X (Square)",        "X",              "Y",                 "Square"},
    [NK_HOST_BUTTON_NORTH]          = {"Y (Triangle)",      "Y",              "X",                 "Triangle"},
    [NK_HOST_BUTTON_BACK]           = {"Back (Select)",     "View",           "Minus",             "Create"},
    [NK_HOST_BUTTON_GUIDE]          = {"Guide (Home)",      "Guide",          "Home",              "PS button"},
    [NK_HOST_BUTTON_START]          = {"Start",             "Menu",           "Plus",              "Options"},
    [NK_HOST_BUTTON_LEFT_STICK]     = {"Left stick click",  "LS",             "Left stick click",  "L3"},
    [NK_HOST_BUTTON_RIGHT_STICK]    = {"Right stick click", "RS",             "Right stick click", "R3"},
    [NK_HOST_BUTTON_LEFT_SHOULDER]  = {"LB (L1)",           "LB",             "L",                 "L1"},
    [NK_HOST_BUTTON_RIGHT_SHOULDER] = {"RB (R1)",           "RB",             "R",                 "R1"},
    [NK_HOST_BUTTON_DPAD_UP]        = {"D-pad up",          "D-pad up",       "D-pad up",          "D-pad up"},
    [NK_HOST_BUTTON_DPAD_DOWN]      = {"D-pad down",        "D-pad down",     "D-pad down",        "D-pad down"},
    [NK_HOST_BUTTON_DPAD_LEFT]      = {"D-pad left",        "D-pad left",     "D-pad left",        "D-pad left"},
    [NK_HOST_BUTTON_DPAD_RIGHT]     = {"D-pad right",       "D-pad right",    "D-pad right",       "D-pad right"},
    [NK_HOST_BUTTON_MISC1]          = {"Misc button",       "Share",          "Capture",           "Mic"},
    /* The paddles have one name on every pad, numbered as SDL numbers them (#5091). */
    [NK_HOST_BUTTON_RIGHT_PADDLE1]  = {"Right paddle 1",    "Right paddle 1", "Right paddle 1",    "Right paddle 1"},
    [NK_HOST_BUTTON_LEFT_PADDLE1]   = {"Left paddle 1",     "Left paddle 1",  "Left paddle 1",     "Left paddle 1"},
    [NK_HOST_BUTTON_RIGHT_PADDLE2]  = {"Right paddle 2",    "Right paddle 2", "Right paddle 2",    "Right paddle 2"},
    [NK_HOST_BUTTON_LEFT_PADDLE2]   = {"Left paddle 2",     "Left paddle 2",  "Left paddle 2",     "Left paddle 2"},
    [NK_HOST_BUTTON_TOUCHPAD]       = {"Touchpad",          "Touchpad",       "Touchpad",          "Touchpad"}
};

static const char *const kPadTriggerWords[2][INPUT_PAD_NAMES_COUNT] = {
    {"LT (L2)", "LT", "ZL", "L2"},
    {"RT (R2)", "RT", "ZR", "R2"}
};

static const char *friendly_host_button_name(NkHostGamepadButton btn, InputPadNames names) {
    if ((int)btn >= 0 && (int)btn < NK_HOST_BUTTON_COUNT && kPadButtonWords[btn][names]) {
        return kPadButtonWords[btn][names];
    }
    return nk_host_button_name(btn);
}

static const char *friendly_host_axis_name(NkHostGamepadAxis axis, InputPadNames names) {
    switch (axis) {
    case NK_HOST_AXIS_LEFTX:         return "Left stick X";
    case NK_HOST_AXIS_LEFTY:         return "Left stick Y";
    case NK_HOST_AXIS_RIGHTX:        return "Right stick X";
    case NK_HOST_AXIS_RIGHTY:        return "Right stick Y";
    case NK_HOST_AXIS_LEFT_TRIGGER:  return kPadTriggerWords[0][names];
    case NK_HOST_AXIS_RIGHT_TRIGGER: return kPadTriggerWords[1][names];
    default:                         return nk_host_axis_name(axis);
    }
}

static void format_single_source(const NkBindingSource *src, InputPadNames names, char *buf,
                                 size_t buf_sz) {
    if (!buf || buf_sz == 0) return;
    buf[0] = '\0';
    if (!src || src->type == NK_BINDING_NONE) {
        snprintf(buf, buf_sz, "None (Unbound)");
        return;
    }
    switch (src->type) {
    case NK_BINDING_HOST_BUTTON:
        snprintf(buf, buf_sz, "%s", friendly_host_button_name((NkHostGamepadButton)src->index, names));
        break;
    case NK_BINDING_HOST_TRIGGER:
        snprintf(buf, buf_sz, "%s", friendly_host_axis_name((NkHostGamepadAxis)src->index, names));
        break;
    case NK_BINDING_HOST_AXIS_POS:
        snprintf(buf, buf_sz, "%s +", friendly_host_axis_name((NkHostGamepadAxis)src->index, names));
        break;
    case NK_BINDING_HOST_AXIS_NEG:
        snprintf(buf, buf_sz, "%s -", friendly_host_axis_name((NkHostGamepadAxis)src->index, names));
        break;
    default:
        snprintf(buf, buf_sz, "Unknown");
        break;
    }
}

void input_settings_format_binding(const InputSettingsState *state, int control_idx, char *buf, size_t buf_sz) {
    if (!buf || buf_sz == 0) return;
    buf[0] = '\0';
    if (!state || control_idx < 0 || control_idx >= INPUT_CONTROL_TOTAL_COUNT) {
        snprintf(buf, buf_sz, "None");
        return;
    }

    if (control_idx == INPUT_CONTROL_ANALOG_STICK) {
        int dz_x = state->profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner;
        bool inv_x = state->profile.axes[NK_PSP_AXIS_ANALOG_X].inverted;
        bool inv_y = state->profile.axes[NK_PSP_AXIS_ANALOG_Y].inverted;
        snprintf(buf, buf_sz, "Left stick (DZ: %d%s%s)",
                 dz_x,
                 inv_x ? ", Invert X" : "",
                 inv_y ? ", Invert Y" : "");
        return;
    }
    /* The stick's four directions have keyboard keys only (input_settings_format_key_binding):
       no controller input of their own, and no psp_buttons entry to read. */
    if (control_idx >= INPUT_CONTROL_DIGITAL_COUNT) {
        snprintf(buf, buf_sz, "None");
        return;
    }

    const NkDigitalBinding *bind = &state->profile.psp_buttons[control_idx];
    char primary_str[96] = {0};
    format_single_source(&bind->primary, state->pad_names, primary_str, sizeof(primary_str));

    if (bind->secondary.type != NK_BINDING_NONE) {
        char sec_str[96] = {0};
        format_single_source(&bind->secondary, state->pad_names, sec_str, sizeof(sec_str));
        snprintf(buf, buf_sz, "%s / %s", primary_str, sec_str);
    } else {
        snprintf(buf, buf_sz, "%s", primary_str);
    }
}

void input_settings_set_pad_names(InputSettingsState *state, InputPadNames names) {
    if (!state) return;
    if ((unsigned)names >= (unsigned)INPUT_PAD_NAMES_COUNT) names = INPUT_PAD_NAMES_NEUTRAL;
    if (state->pad_names == names) return;
    state->pad_names = names;
    /* A conflict's description holds the input's words from when it was found. */
    input_settings_refresh_conflicts(state);
}

const char *input_settings_pad_button_name(const InputSettingsState *state, int button) {
    return friendly_host_button_name((NkHostGamepadButton)button,
                                     state ? state->pad_names : INPUT_PAD_NAMES_NEUTRAL);
}

void input_settings_format_key(int key, char *buf, size_t buf_sz) {
    nk_host_key_words(key, buf, buf_sz);
}

/* A left-right pair of one modifier (Left Shift and Right Shift) reads as the modifier alone:
   either key works, and the binding stays short enough for its button. */
static const char *input_settings_key_pair_word(int a, int b) {
    static const struct {
        const char *left;
        const char *right;
        const char *word;
    } kPairs[] = {
        { "lshift", "rshift", "Shift" }, { "lctrl", "rctrl", "Ctrl" }, { "lalt", "ralt", "Alt" }
    };
    const char *first = nk_host_key_name(a);
    const char *second = nk_host_key_name(b);
    if (!first || !second) return NULL;
    for (size_t i = 0; i < sizeof(kPairs) / sizeof(kPairs[0]); i++) {
        if ((strcmp(first, kPairs[i].left) == 0 && strcmp(second, kPairs[i].right) == 0) ||
            (strcmp(first, kPairs[i].right) == 0 && strcmp(second, kPairs[i].left) == 0)) {
            return kPairs[i].word;
        }
    }
    return NULL;
}

void input_settings_format_key_binding(const InputSettingsState *state, int control_idx,
                                       char *buf, size_t buf_sz) {
    char primary[32];
    char secondary[32];
    if (!buf || buf_sz == 0) return;
    const NkKeyBinding *keys = state ? control_keys_const(&state->profile, control_idx) : NULL;
    if (!keys) {
        snprintf(buf, buf_sz, "None");
        return;
    }
    const char *pair = input_settings_key_pair_word(keys->primary, keys->secondary);
    if (pair) {
        snprintf(buf, buf_sz, "%s", pair);
        return;
    }
    input_settings_format_key(keys->primary, primary, sizeof(primary));
    if (keys->secondary != NK_HOST_KEY_NONE && keys->secondary != keys->primary) {
        input_settings_format_key(keys->secondary, secondary, sizeof(secondary));
        if (keys->primary == NK_HOST_KEY_NONE) {
            snprintf(buf, buf_sz, "%s", secondary);
        } else {
            snprintf(buf, buf_sz, "%s / %s", primary, secondary);
        }
    } else {
        snprintf(buf, buf_sz, "%s", primary);
    }
}

/* Keycap legends where a key's name in words is longer than what its key prints. */
static const struct {
    const char *words;
    const char *legend;
} kKeyLegends[] = {
    { "Left Shift", "SHIFT" }, { "Right Shift", "SHIFT" }, { "Left Ctrl", "CTRL" },
    { "Right Ctrl", "CTRL" },  { "Left Alt", "ALT" },      { "Right Alt", "ALT" },
    { "Backspace", "BKSP" },   { "Insert", "INS" },        { "Delete", "DEL" },
    { "Page Up", "PG UP" },    { "Page Down", "PG DN" },
    /* The mouse buttons (#1791); "Mouse 4" and "Mouse 5" fit as they are. */
    { "Left Click", "L CLICK" }, { "Middle Click", "M CLICK" }, { "Right Click", "R CLICK" }
};

/* The pills of the pad inputs with no glyph of their own, per InputPadNames. */
enum { PILL_BACK, PILL_GUIDE, PILL_LEFT_STICK, PILL_RIGHT_STICK, PILL_LEFT_TILT,
       PILL_RIGHT_TILT, PILL_LEFT_TRIGGER, PILL_RIGHT_TRIGGER, PILL_COUNT };
static const char *const kPadPills[PILL_COUNT][INPUT_PAD_NAMES_COUNT] = {
    /* neutral   A south   A east   shapes */
    { "BACK",    "VIEW",   "-",     "CREATE" },
    { "HOME",    "GUIDE",  "HOME",  "HOME" },
    { "LS",      "LS",     "LS",    "L3" },   /* a stick pressed in */
    { "RS",      "RS",     "RS",    "R3" },
    { "LS",      "LS",     "LS",    "LS" },   /* a stick pushed one way */
    { "RS",      "RS",     "RS",    "RS" },
    { "LT",      "LT",     "ZL",    "L2" },
    { "RT",      "RT",     "ZR",    "R2" }
};

static void glyph_set_legend(InputBindingGlyph *out, InputGlyphKind kind, const char *text) {
    size_t i;
    out->kind = kind;
    for (i = 0; text[i] != '\0' && i + 1u < sizeof(out->legend); i++) {
        char c = text[i];
        out->legend[i] = (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
    }
    out->legend[i] = '\0';
}

void input_settings_key_glyph(const InputSettingsState *state, int control_idx,
                              InputBindingGlyph *out) {
    char words[32];
    const char *text = words;
    const char *name;
    int key;
    const NkKeyBinding *keys;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    keys = state ? control_keys_const(&state->profile, control_idx) : NULL;
    if (!keys) return;
    key = keys->primary;
    if (key == NK_HOST_KEY_NONE) key = keys->secondary;
    name = nk_host_key_name(key);
    if (!name) return;
    if (strcmp(name, "up") == 0 || strcmp(name, "down") == 0 || strcmp(name, "left") == 0 ||
        strcmp(name, "right") == 0) {
        out->kind = INPUT_GLYPH_ARROW_KEY;
        return;
    }
    input_settings_format_key(key, words, sizeof(words));
    /* A keypad key prints what its copy on the main keys prints. */
    if (strncmp(text, "Keypad ", 7) == 0) text += 7;
    for (size_t i = 0; i < sizeof(kKeyLegends) / sizeof(kKeyLegends[0]); i++) {
        if (strcmp(text, kKeyLegends[i].words) == 0) {
            text = kKeyLegends[i].legend;
            break;
        }
    }
    glyph_set_legend(out, INPUT_GLYPH_KEY, text);
}

/* A trigger or stick axis, as its pill. */
static int axis_pill(int axis) {
    switch (axis) {
    case NK_HOST_AXIS_LEFTX:
    case NK_HOST_AXIS_LEFTY:         return PILL_LEFT_TILT;
    case NK_HOST_AXIS_RIGHTX:
    case NK_HOST_AXIS_RIGHTY:        return PILL_RIGHT_TILT;
    case NK_HOST_AXIS_LEFT_TRIGGER:  return PILL_LEFT_TRIGGER;
    case NK_HOST_AXIS_RIGHT_TRIGGER: return PILL_RIGHT_TRIGGER;
    default:                         return -1;
    }
}

void input_settings_pad_glyph(const InputSettingsState *state, int control_idx,
                              InputPadNames names, InputBindingGlyph *out) {
    const NkBindingSource *src;
    const char *extra = NULL;
    int pill = -1;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!state || control_idx < 0 || control_idx >= INPUT_CONTROL_DIGITAL_COUNT) return;
    if ((unsigned)names >= (unsigned)INPUT_PAD_NAMES_COUNT) names = INPUT_PAD_NAMES_NEUTRAL;
    src = &state->profile.psp_buttons[control_idx].primary;
    if (src->type == NK_BINDING_NONE) src = &state->profile.psp_buttons[control_idx].secondary;
    switch (src->type) {
    case NK_BINDING_HOST_BUTTON:
        switch (src->index) {
        case NK_HOST_BUTTON_SOUTH:          out->kind = INPUT_GLYPH_FACE_SOUTH; return;
        case NK_HOST_BUTTON_EAST:           out->kind = INPUT_GLYPH_FACE_EAST; return;
        case NK_HOST_BUTTON_WEST:           out->kind = INPUT_GLYPH_FACE_WEST; return;
        case NK_HOST_BUTTON_NORTH:          out->kind = INPUT_GLYPH_FACE_NORTH; return;
        case NK_HOST_BUTTON_LEFT_SHOULDER:  out->kind = INPUT_GLYPH_SHOULDER_LEFT; return;
        case NK_HOST_BUTTON_RIGHT_SHOULDER: out->kind = INPUT_GLYPH_SHOULDER_RIGHT; return;
        case NK_HOST_BUTTON_START:          out->kind = INPUT_GLYPH_PAD_START; return;
        case NK_HOST_BUTTON_DPAD_UP:
        case NK_HOST_BUTTON_DPAD_DOWN:
        case NK_HOST_BUTTON_DPAD_LEFT:
        case NK_HOST_BUTTON_DPAD_RIGHT:     out->kind = INPUT_GLYPH_DPAD; return;
        case NK_HOST_BUTTON_BACK:           pill = PILL_BACK; break;
        case NK_HOST_BUTTON_GUIDE:          pill = PILL_GUIDE; break;
        case NK_HOST_BUTTON_LEFT_STICK:     pill = PILL_LEFT_STICK; break;
        case NK_HOST_BUTTON_RIGHT_STICK:    pill = PILL_RIGHT_STICK; break;
        /* The extra buttons have one name on every pad: the paddles are numbered
           as SDL describes them. */
        case NK_HOST_BUTTON_MISC1:          extra = "EXTRA"; break;
        case NK_HOST_BUTTON_RIGHT_PADDLE1:  extra = "P1"; break;
        case NK_HOST_BUTTON_RIGHT_PADDLE2:  extra = "P2"; break;
        case NK_HOST_BUTTON_LEFT_PADDLE1:   extra = "P3"; break;
        case NK_HOST_BUTTON_LEFT_PADDLE2:   extra = "P4"; break;
        case NK_HOST_BUTTON_TOUCHPAD:       extra = "TOUCH"; break;
        default:                            return;
        }
        break;
    case NK_BINDING_HOST_TRIGGER:
    case NK_BINDING_HOST_AXIS_POS:
    case NK_BINDING_HOST_AXIS_NEG:
        pill = axis_pill(src->index);
        break;
    default:
        return;
    }
    if (pill >= 0) extra = kPadPills[pill][names];
    if (extra) glyph_set_legend(out, INPUT_GLYPH_PAD_LEGEND, extra);
}

/* The mappings a player without a controls file has. A TV has no touch screen, so the on-screen
 * touch pad starts off there (#5109); the Controls page turns it on, and a saved file decides
 * from then on. */
static void default_mappings(NkInputProfileFile *file) {
    nk_input_profile_file_init_default(file);
    file->global.touch_pad_off = nk_platform_device_form() == NK_DEVICE_TV;
}

void input_settings_init(InputSettingsState *state) {
    if (!state) return;
    memset(state, 0, sizeof(*state));
    default_mappings(&state->file);
    state->profile = state->file.global;
    state->profile_path[0] = '\0';
    nk_input_profile_resolve_path(state->profile_path, sizeof(state->profile_path));
    state->capture_control = -1;
    state->capture_timeout_ms = INPUT_SETTINGS_CAPTURE_TIMEOUT_MS;
    state->note_control = -1;
    input_settings_refresh_conflicts(state);
}

static void clear_note(InputSettingsState *state) {
    state->note[0] = '\0';
    state->note_error = false;
    state->note_control = -1;
}

/* Copy the mapping being edited back into the document slot it belongs to, so a
 * save writes the user's edits to the right mapping and leaves the others be. */
static bool store_current_scope(InputSettingsState *state) {
    if (!state) return false;
    if (!state->editing_disc_id[0]) {
        state->file.global = state->profile;
        return true;
    }
    /* A per-title entry the document refuses is not stored, so a save would write
       the old one: say so, and keep it unsaved, rather than report it saved. */
    if (nk_input_profile_file_set_title(&state->file, state->editing_disc_id, &state->profile,
                                        state->save_diagnostic,
                                        sizeof(state->save_diagnostic)) != NK_OK) {
        state->has_save_diagnostic = true;
        state->unsaved = true;
        return false;
    }
    return true;
}

void input_settings_reset_to_defaults(InputSettingsState *state) {
    if (!state) return;
    nk_input_profile_init_default(&state->profile);
    state->capturing = false;
    state->capture_control = -1;
    state->capture_elapsed_ms = 0;
    clear_note(state);
    state->save_diagnostic[0] = '\0';
    state->has_save_diagnostic = false;
    (void)store_current_scope(state);
    input_settings_refresh_conflicts(state);
    state->dirty = true;
}

void input_settings_reset_device_to_defaults(InputSettingsState *state) {
    if (!state) return;
    if (state->device == INPUT_DEVICE_KEYBOARD) {
        NkInputProfile defaults;
        nk_input_profile_init_default(&defaults);
        memcpy(state->profile.psp_keys, defaults.psp_keys, sizeof(state->profile.psp_keys));
        memcpy(state->profile.stick_keys, defaults.stick_keys,
               sizeof(state->profile.stick_keys));
        /* Mouse aiming is the keyboard and mouse's (#1791): off again, at the default speed. */
        state->profile.aim = defaults.aim;
        input_settings_cancel_capture(state);
        state->save_diagnostic[0] = '\0';
        state->has_save_diagnostic = false;
        (void)store_current_scope(state);
        state->dirty = true;
        return;
    }
    /* The controller's defaults leave the keyboard keys and the mouse aiming settings as
       the user set them, and the Android touch pad (#4239), which is no device's mapping:
       the keyboard's reset above leaves it too. */
    NkKeyBinding keys[NK_PSP_BTN_COUNT];
    NkKeyBinding stick[NK_PSP_STICK_DIR_COUNT];
    NkAimConfig aim = state->profile.aim;
    bool touch_pad_off = state->profile.touch_pad_off;
    NkTouchLayout touch[2];
    memcpy(touch, state->profile.touch, sizeof(touch));
    memcpy(keys, state->profile.psp_keys, sizeof(keys));
    memcpy(stick, state->profile.stick_keys, sizeof(stick));
    input_settings_reset_to_defaults(state);
    memcpy(state->profile.psp_keys, keys, sizeof(keys));
    memcpy(state->profile.stick_keys, stick, sizeof(stick));
    state->profile.aim = aim;
    state->profile.touch_pad_off = touch_pad_off;
    memcpy(state->profile.touch, touch, sizeof(touch));
    (void)store_current_scope(state);
}

void input_settings_set_stick(InputSettingsState *state, bool right) {
    if (!state) return;
    state->profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis = right ? NK_HOST_AXIS_RIGHTX
                                                                : NK_HOST_AXIS_LEFTX;
    state->profile.axes[NK_PSP_AXIS_ANALOG_Y].host_axis = right ? NK_HOST_AXIS_RIGHTY
                                                                : NK_HOST_AXIS_LEFTY;
    (void)store_current_scope(state);
    state->dirty = true;
}

bool input_settings_stick_is_right(const InputSettingsState *state) {
    return state && state->profile.axes[NK_PSP_AXIS_ANALOG_X].host_axis == NK_HOST_AXIS_RIGHTX &&
           state->profile.axes[NK_PSP_AXIS_ANALOG_Y].host_axis == NK_HOST_AXIS_RIGHTY;
}

void input_settings_set_device(InputSettingsState *state, InputSettingsDevice device) {
    if (!state) return;
    if (device != INPUT_DEVICE_KEYBOARD) device = INPUT_DEVICE_CONTROLLER;
    input_settings_cancel_capture(state);
    state->aim_open = false;
    state->touch_open = false;
    state->second_stick_open = false;
    state->device = device;
}

/* What the other control was left with after a binding took its input: "PSP Circle now
   uses Z, not X." (it took this control's input), "PSP Circle keeps Left Shift, not X."
   (this control had none to give, and it has another), or "PSP Circle lost X and
   has no key now: choose one." The control is named as the PSP's, since a PlayStation-type
   pad has a Circle of its own. A control left with nothing is the one thing to fix, so
   that note reads as an error. */
static void note_moved(InputSettingsState *state, const char *taken, int other,
                       const char *given, const char *kept, const char *nothing) {
    const char *name = input_settings_control_name(other);
    /* Format the two binding labels before clipping the displayed note. */
    char message[2u * sizeof(state->note)];
    state->note_error = false;
    if (given) {
        snprintf(message, sizeof(message), "PSP %s now uses %s, not %s.", name, given, taken);
    } else if (kept) {
        snprintf(message, sizeof(message), "PSP %s keeps %s, not %s.", name, kept, taken);
    } else {
        snprintf(message, sizeof(message), "PSP %s lost %s and has %s now: choose one.",
                 name, taken, nothing);
        state->note_error = true;
    }
    nk_shared_text_copy(state->note, sizeof(state->note), message, NK_SHARED_TEXT_COPY_TRUNCATE);
    state->note_control = other;
}

bool input_settings_assign_key(InputSettingsState *state, int control_idx, int key) {
    char words[32];
    char left_with[32];
    NkKeyBinding *keys;
    if (!state) return false;
    keys = control_keys(&state->profile, control_idx);
    if (!keys) return false;
    clear_note(state);
    if (key <= NK_HOST_KEY_NONE || key >= NK_HOST_KEY_LIMIT || !nk_host_key_name(key)) {
        snprintf(state->note, sizeof(state->note),
                 "That key can't be used for a PSP control. Choose another key.");
        state->note_error = true;
        return false;
    }
    if (keys->primary == key) return true;
    int previous = keys->primary;
    input_settings_format_key(key, words, sizeof(words));
    for (int i = 0; i < INPUT_CONTROL_TOTAL_COUNT; i++) {
        NkKeyBinding *other = i == control_idx ? NULL : control_keys(&state->profile, i);
        if (!other || (other->primary != key && other->secondary != key)) continue;
        /* The other control takes this one's key in the slot the key leaves; a
           control may list one key in both slots, and then both leave. */
        if (other->primary == key) {
            other->primary = previous;
            if (other->secondary == key) other->secondary = NK_HOST_KEY_NONE;
        } else {
            other->secondary = previous;
        }
        int kept = other->primary != NK_HOST_KEY_NONE ? other->primary : other->secondary;
        if (previous != NK_HOST_KEY_NONE) {
            input_settings_format_key(previous, left_with, sizeof(left_with));
            note_moved(state, words, i, left_with, NULL, "no key");
        } else if (kept != NK_HOST_KEY_NONE) {
            input_settings_format_key(kept, left_with, sizeof(left_with));
            note_moved(state, words, i, NULL, left_with, "no key");
        } else {
            note_moved(state, words, i, NULL, NULL, "no key");
        }
        break;
    }
    /* A key that was this control's second key swaps with its first. */
    if (keys->secondary == key) keys->secondary = previous;
    keys->primary = key;
    (void)store_current_scope(state);
    state->dirty = true;
    return true;
}

bool input_settings_feed_capture_key(InputSettingsState *state, int key) {
    if (!state || !state->capturing || state->device != INPUT_DEVICE_KEYBOARD) return false;
    int c = state->capture_control;
    input_settings_cancel_capture(state);
    return input_settings_assign_key(state, c, key);
}

bool input_settings_is_title_scope(const InputSettingsState *state) {
    return state && state->editing_disc_id[0] != '\0';
}

bool input_settings_has_title_mapping(const InputSettingsState *state, const char *disc_id) {
    if (!state || !disc_id || !disc_id[0]) return false;
    return nk_input_profile_file_find_title(&state->file, disc_id) >= 0;
}

const char *input_settings_scope_label(const InputSettingsState *state) {
    if (!state) return "Global mapping";
    if (!state->editing_disc_id[0]) return "Global mapping";
    return state->editing_disc_id;
}

const NkInputProfile *input_settings_resolve_for_disc(
    const InputSettingsState *state,
    const char *disc_id,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!state) {
        if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
        return NULL;
    }
    return nk_input_profile_file_resolve(&state->file, disc_id, diag_buf, diag_buf_sz);
}

bool input_settings_set_scope(InputSettingsState *state, const char *disc_id) {
    if (!state) return false;
    /* Edits made in the scope being left are kept, so switching back and forth
     * between the global mapping and a disc's own mapping never loses work. */
    (void)store_current_scope(state);
    if (!disc_id || !disc_id[0]) {
        state->profile = state->file.global;
        state->editing_disc_id[0] = '\0';
        input_settings_cancel_capture(state);
        input_settings_cancel_calibration(state);
        input_settings_refresh_conflicts(state);
        return true;
    }

    if (!nk_input_profile_disc_id_safe(disc_id)) return false;

    /* A disc that has no entry yet starts from a copy of the global mapping, so
     * the first edit in a per-title scope changes only what the user changed. */
    if (nk_input_profile_file_find_title(&state->file, disc_id) < 0) {
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        if (nk_input_profile_file_set_title(&state->file, disc_id, &state->file.global,
                                            diag, sizeof(diag)) != NK_OK) {
            return false;
        }
    }
    int idx = nk_input_profile_file_find_title(&state->file, disc_id);
    if (idx < 0) return false;
    state->profile = state->file.title[idx];
    snprintf(state->editing_disc_id, sizeof(state->editing_disc_id), "%s", disc_id);
    input_settings_cancel_capture(state);
    input_settings_cancel_calibration(state);
    input_settings_refresh_conflicts(state);
    return true;
}

void input_settings_open_for_disc(InputSettingsState *state, const char *disc_id) {
    (void)input_settings_set_scope(state, input_settings_has_title_mapping(state, disc_id) ? disc_id : NULL);
}

bool input_settings_toggle_scope(InputSettingsState *state, const char *disc_id) {
    if (!state) return false;
    if (input_settings_is_title_scope(state) && disc_id && strcmp(state->editing_disc_id, disc_id) == 0) {
        /* Choosing the global mapping for this disc drops its own entry, so the
         * next launch really does run the global profile instead of a custom
         * mapping the user just said they no longer want. */
        char leaving[NK_MAX_DISC_ID_LEN];
        snprintf(leaving, sizeof(leaving), "%s", state->editing_disc_id);
        if (!input_settings_set_scope(state, NULL)) return false;
        if (!nk_input_profile_file_remove_title(&state->file, leaving)) return false;
        state->dirty = true;
        return true;
    }
    if (!input_settings_set_scope(state, disc_id)) {
        clear_note(state);
        if (input_settings_title_mappings_full(state) &&
            nk_input_profile_disc_id_safe(disc_id) &&
            !input_settings_has_title_mapping(state, disc_id)) {
            snprintf(state->note, sizeof(state->note),
                     "Only %d games can have their own mapping. "
                     "Set one back to global.", NK_INPUT_MAX_PER_TITLE);
        } else {
            snprintf(state->note, sizeof(state->note),
                     "This game can't have its own mapping. It uses the global one.");
        }
        state->note_error = true;
        return false;
    }
    /* A disc that had no entry has one now, seeded from the global mapping. */
    state->dirty = true;
    return true;
}

bool input_settings_file_newer_than_mapping(const InputSettingsState *state) {
    if (!state || !state->profile_path[0] || state->has_load_diagnostic) return false;
    return nk_user_data_file_version(state->profile_path, NK_INPUT_PROFILE_MAX_FILE_BYTES) >
           nk_input_profile_needs_schema(&state->file.global);
}

/* Writes `mapping` as <config>/input_profiles/<disc_id>.json. */
static NkResult write_disc_profile(const NkInputProfile *mapping, const char *disc_id,
                                   char *out_path, size_t out_path_sz,
                                   char *diag_buf, size_t diag_buf_sz) {
    char config_dir[1024] = {0};
    if (!nk_platform_get_path(NK_PATH_CONFIG, config_dir, sizeof(config_dir))) {
        snprintf(diag_buf, diag_buf_sz, "per-user config directory is unavailable");
        return NK_ERROR_IO;
    }
    char sep = nk_platform_path_separator();
    char dir[sizeof(config_dir) + 32];
    int written = snprintf(dir, sizeof(dir), "%s%c%s", config_dir, sep, "input_profiles");
    if (written <= 0 || (size_t)written >= sizeof(dir)) {
        snprintf(diag_buf, diag_buf_sz, "per-title profile path is too long");
        return NK_ERROR_IO;
    }
    if (!nk_platform_dir_exists(dir) && !nk_platform_mkdir_p(dir)) {
        snprintf(diag_buf, diag_buf_sz, "could not create '%s'", dir);
        return NK_ERROR_IO;
    }

    written = snprintf(out_path, out_path_sz, "%s%c%s.json", dir, sep, disc_id);
    if (written <= 0 || (size_t)written >= out_path_sz) {
        out_path[0] = '\0';
        snprintf(diag_buf, diag_buf_sz, "per-title profile path is too long");
        return NK_ERROR_IO;
    }

    return nk_input_profile_save(mapping, out_path, diag_buf, diag_buf_sz);
}

bool input_settings_show_other_mapping(InputSettingsState *state, const char *disc_id) {
    if (input_settings_is_title_scope(state)) return input_settings_set_scope(state, NULL);
    if (!input_settings_has_title_mapping(state, disc_id)) return false;
    return input_settings_set_scope(state, disc_id);
}

bool input_settings_title_mappings_full(const InputSettingsState *state) {
    return state && state->file.title_count >= NK_INPUT_MAX_PER_TITLE;
}

bool input_settings_drop_title_mapping(InputSettingsState *state, const char *disc_id) {
    if (!state || !disc_id || !disc_id[0]) return false;
    /* The next change would store the mapping being edited again. */
    if (nk_ascii_casecmp(state->editing_disc_id, disc_id) == 0) return false;
    if (!nk_input_profile_file_remove_title(&state->file, disc_id)) return false;
    state->dirty = true;
    return true;
}

NkResult input_settings_write_disc_profile(
    const InputSettingsState *state,
    const char *disc_id,
    char *out_path,
    size_t out_path_sz,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (diag_buf && diag_buf_sz > 0) diag_buf[0] = '\0';
    if (out_path && out_path_sz > 0) out_path[0] = '\0';
    if (!state || !out_path || out_path_sz == 0) return NK_ERROR_GENERIC;
    if (!nk_input_profile_disc_id_safe(disc_id)) {
        snprintf(diag_buf, diag_buf_sz,
                 "disc ID '%s' cannot name a per-title profile file",
                 disc_id ? disc_id : "");
        return NK_ERROR_GENERIC;
    }

    const NkInputProfile *effective =
        nk_input_profile_file_resolve(&state->file, disc_id, diag_buf, diag_buf_sz);
    if (!effective) {
        snprintf(diag_buf, diag_buf_sz, "no input profile document is loaded");
        return NK_ERROR_GENERIC;
    }

    return write_disc_profile(effective, disc_id, out_path, out_path_sz, diag_buf, diag_buf_sz);
}

NkResult input_settings_write_profile_without_second_stick(
    const char *profile_path,
    const char *disc_id,
    char *out_path,
    size_t out_path_sz,
    char *diag_buf,
    size_t diag_buf_sz
) {
    if (!profile_path || !out_path || out_path_sz == 0) return NK_ERROR_GENERIC;
    out_path[0] = '\0';
    if (!nk_input_profile_disc_id_safe(disc_id)) {
        snprintf(diag_buf, diag_buf_sz, "disc ID '%s' cannot name a per-title profile file",
                 disc_id ? disc_id : "");
        return NK_ERROR_GENERIC;
    }
    NkInputProfileFile *doc = (NkInputProfileFile *)malloc(sizeof(*doc));
    if (!doc) {
        snprintf(diag_buf, diag_buf_sz, "out of memory");
        return NK_ERROR_GENERIC;
    }
    NkResult res = nk_input_profile_file_load(doc, profile_path, diag_buf, diag_buf_sz);
    if (res == NK_ERROR_FILE_NOT_FOUND) {   /* nothing was ever saved: the defaults */
        free(doc);
        return NK_OK;
    }
    const NkInputProfile *effective =
        res == NK_OK ? nk_input_profile_file_resolve(doc, disc_id, diag_buf, diag_buf_sz) : NULL;
    if (effective && nk_input_profile_uses_second_stick(effective)) {
        NkInputProfile plain = *effective;
        if (plain.aim.second_stick) plain.aim.mouse = false;
        nk_input_profile_clear_second_stick(&plain);
        res = write_disc_profile(&plain, disc_id, out_path, out_path_sz, diag_buf, diag_buf_sz);
    }
    free(doc);
    return res;
}

static bool sources_equal(const NkBindingSource *a, const NkBindingSource *b) {
    if (!a || !b) return false;
    if (a->type == NK_BINDING_NONE || b->type == NK_BINDING_NONE) return false;
    return (a->type == b->type && a->index == b->index);
}

/* One conflict entry: `source` drives both control a and control b. */
static void add_conflict(InputSettingsState *state, int a, int b, const NkBindingSource *source) {
    if (state->conflict_count >= INPUT_SETTINGS_MAX_CONFLICTS) return;
    InputBindingConflict *c = &state->conflicts[state->conflict_count++];
    c->control_a = a;
    c->control_b = b;
    c->source = *source;
    char src_name[96] = {0};
    format_single_source(source, state->pad_names, src_name, sizeof(src_name));
    snprintf(c->description, sizeof(c->description),
             "Conflict: PSP %s and %s both use %s",
             input_settings_control_name(a),
             input_settings_control_name(b),
             src_name);
}

void input_settings_refresh_conflicts(InputSettingsState *state) {
    if (!state) return;
    state->conflict_count = 0;

    /* Each pair once: either input of one control against either input of the other. */
    for (int i = 0; i < INPUT_CONTROL_DIGITAL_COUNT; i++) {
        for (int j = i + 1; j < INPUT_CONTROL_DIGITAL_COUNT; j++) {
            const NkDigitalBinding *b_i = &state->profile.psp_buttons[i];
            const NkDigitalBinding *b_j = &state->profile.psp_buttons[j];

            if (sources_equal(&b_i->primary, &b_j->primary) ||
                sources_equal(&b_i->primary, &b_j->secondary)) {
                add_conflict(state, i, j, &b_i->primary);
            }
            if (sources_equal(&b_i->secondary, &b_j->primary) ||
                sources_equal(&b_i->secondary, &b_j->secondary)) {
                add_conflict(state, i, j, &b_i->secondary);
            }
        }
    }
}

bool input_settings_has_conflicts(const InputSettingsState *state) {
    return state && state->conflict_count > 0;
}

int input_settings_get_conflict_count(const InputSettingsState *state) {
    return state ? state->conflict_count : 0;
}

bool input_settings_is_control_conflicted(const InputSettingsState *state, int control_idx) {
    if (!state || control_idx < 0 || control_idx >= INPUT_CONTROL_DIGITAL_COUNT) return false;
    for (int i = 0; i < state->conflict_count; i++) {
        if (state->conflicts[i].control_a == control_idx || state->conflicts[i].control_b == control_idx) {
            return true;
        }
    }
    return false;
}

const char *input_settings_get_conflict_summary(const InputSettingsState *state) {
    if (!state || state->conflict_count == 0) return "";
    return state->conflicts[0].description;
}

NkResult input_settings_load(InputSettingsState *state, const char *custom_path) {
    if (!state) return NK_ERROR_GENERIC;
    input_settings_init(state);

    const char *load_path = custom_path;
    if (!load_path || !load_path[0]) {
        if (nk_input_profile_resolve_path(state->profile_path, sizeof(state->profile_path)) != NK_OK) {
            return NK_OK;
        }
        load_path = state->profile_path;
    } else {
        strncpy(state->profile_path, load_path, sizeof(state->profile_path) - 1);
        state->profile_path[sizeof(state->profile_path) - 1] = '\0';
    }

    /* No controls file yet only when the system says the name is missing. One it will not
       show (access refused, a link that leads nowhere) may hold the player's mappings: the
       load below fails for it, and it is not saved over. */
    if (!nk_platform_file_exists(load_path) && nk_platform_path_missing(load_path)) {
        state->loaded_from_file = false;
        state->has_load_diagnostic = false;
        state->load_diagnostic[0] = '\0';
        input_settings_refresh_conflicts(state);
        return NK_OK;
    }

    state->loaded_from_file = true;
    NkResult res = nk_input_profile_file_load(&state->file, load_path,
                                              state->load_diagnostic,
                                              sizeof(state->load_diagnostic));
    if (res != NK_OK) {
        default_mappings(&state->file);
        state->has_load_diagnostic = true;
        /* A newer player's file is never replaced (the writer refuses it); any other
           file that did not load is kept before the defaults are first saved over it. */
        state->keep_unreadable = res != NK_ERROR_NEWER_SCHEMA;
    } else {
        state->has_load_diagnostic = false;
    }
    /* A load returns editing to the global mapping: the document it just read
     * is the authority for what exists, and the per-title scopes are reachable
     * again through input_settings_set_scope. */
    state->editing_disc_id[0] = '\0';
    state->profile = state->file.global;
    input_settings_refresh_conflicts(state);
    return res;
}

/* Moves the profile file the load could not read to "<file>.unreadable.bak" (replacing an
 * older one), so the save that follows does not destroy the mappings it holds: one typo
 * or one refused per-title entry is all it takes to refuse a whole document. The
 * Controls page says where the file went. False when the file is there and could not
 * be moved. */
static bool keep_unreadable_profile(InputSettingsState *state, const char *path) {
    /* Only a file is moved aside. What the system will not show, or what is no file (a link
       that leads nowhere), is not Nakagawa's to move: it stays, and nothing is saved. */
    const bool is_file = nk_platform_file_exists(path);
    if (!is_file && nk_platform_path_missing(path)) {
        state->keep_unreadable = false;
        return true;
    }
    /* Leave files outside the reader's bound in place for the save guard. */
    if (nk_platform_get_file_size(path) > NK_INPUT_PROFILE_MAX_FILE_BYTES) return true;
    char aside[NK_MAX_PATH + 32];
    int written = snprintf(aside, sizeof(aside), "%s.unreadable.bak", path);
    if (!is_file || written <= 0 || (size_t)written >= sizeof(aside) ||
        nk_rename_utf8(path, aside) != 0) {
        snprintf(state->save_diagnostic, sizeof(state->save_diagnostic),
                 "not saved: the controls file that could not be read could not be kept "
                 "as its .unreadable.bak copy first, so it is left as it is");
        return false;
    }
    state->keep_unreadable = false;
    const char *name = aside;
    for (const char *p = aside; *p; ++p) {
        if (*p == '/' || *p == '\\') name = p + 1;
    }
    /* After the reason the load gave, cut short if the two do not fit. */
    state->load_diagnostic[sizeof(state->load_diagnostic) - 1u] = '\0';
    size_t used = strlen(state->load_diagnostic);
    snprintf(state->load_diagnostic + used, sizeof(state->load_diagnostic) - used,
             "%sThe file that could not be read was kept as %s.", used ? ". " : "", name);
    state->has_load_diagnostic = true;
    return true;
}

NkResult input_settings_save(InputSettingsState *state, const char *custom_path) {
    if (!state) return NK_ERROR_GENERIC;
    const char *save_path = custom_path;
    if (!save_path || !save_path[0]) {
        if (!state->profile_path[0]) {
            if (nk_input_profile_resolve_path(state->profile_path, sizeof(state->profile_path)) != NK_OK) {
                snprintf(state->save_diagnostic, sizeof(state->save_diagnostic), "unable to resolve profile save path");
                state->has_save_diagnostic = true;
                return NK_ERROR_GENERIC;
            }
        }
        save_path = state->profile_path;
    }

    state->save_diagnostic[0] = '\0';
    state->has_save_diagnostic = false;

    /* The whole document is written, so entries for other discs are preserved. A
       mapping the document refuses is not written over the old one as if saved. */
    if (!store_current_scope(state)) {
        state->dirty = false;
        state->leave_unsaved = false;
        return NK_ERROR_GENERIC;
    }
    if (state->keep_unreadable && strcmp(save_path, state->profile_path) == 0 &&
        !keep_unreadable_profile(state, save_path)) {
        state->has_save_diagnostic = true;
        state->dirty = false;
        state->unsaved = true;
        state->leave_unsaved = false;
        return NK_ERROR_IO;
    }
    NkResult res = nk_input_profile_file_save(&state->file, save_path,
                                              state->save_diagnostic,
                                              sizeof(state->save_diagnostic));
    if (res != NK_OK) {
        state->has_save_diagnostic = true;
    }
    /* Written, or refused with its reason shown: a refusal is not retried every
       frame, but the next change, leaving the page or closing writes again. */
    state->dirty = false;
    state->unsaved = res != NK_OK;
    state->leave_unsaved = false;
    return res;
}

NkResult input_settings_flush(InputSettingsState *state) {
    if (!state) return NK_ERROR_GENERIC;
    if (state->capturing) input_settings_cancel_capture(state);
    if (input_settings_is_calibrating(state)) input_settings_cancel_calibration(state);
    /* The page opens on the mapping the next time, not on the mouse aiming settings. */
    state->aim_open = false;
    state->touch_open = false;
    state->second_stick_open = false;
    if (!state->dirty && !state->unsaved) return NK_OK;
    return input_settings_save(state, NULL);
}

bool input_settings_leave(InputSettingsState *state) {
    if (!state) return true;
    bool leave_anyway = state->leave_unsaved;   /* the write clears it */
    state->leave_unsaved = input_settings_flush(state) != NK_OK && !leave_anyway;
    return !state->leave_unsaved;
}

NkResult input_settings_save_if_dirty(InputSettingsState *state) {
    if (!state || !state->dirty) return NK_OK;
    /* A capture or a calibration still running may change the mapping again. */
    if (state->capturing || input_settings_is_calibrating(state)) return NK_OK;
    return input_settings_save(state, NULL);
}

bool input_settings_start_capture(InputSettingsState *state, int control_idx) {
    if (!input_settings_control_bindable(state, control_idx)) return false;
    state->capturing = true;
    state->capture_control = control_idx;
    state->capture_elapsed_ms = 0;
    state->capture_timeout_ms = INPUT_SETTINGS_CAPTURE_TIMEOUT_MS;
    clear_note(state);
    return true;
}

void input_settings_cancel_capture(InputSettingsState *state) {
    if (!state) return;
    state->capturing = false;
    state->capture_control = -1;
    state->capture_elapsed_ms = 0;
    clear_note(state);
}

void input_settings_set_note(InputSettingsState *state, const char *note) {
    if (!state) return;
    clear_note(state);
    nk_shared_text_copy(state->note, sizeof(state->note), note ? note : "",
                        NK_SHARED_TEXT_COPY_TRUNCATE);
}

bool input_settings_is_capturing(const InputSettingsState *state) {
    return state && state->capturing;
}

int input_settings_get_capture_control(const InputSettingsState *state) {
    return (state && state->capturing) ? state->capture_control : -1;
}

int input_settings_get_capture_remaining_ms(const InputSettingsState *state) {
    if (!state || !state->capturing) return 0;
    int rem = state->capture_timeout_ms - state->capture_elapsed_ms;
    return (rem > 0) ? rem : 0;
}

bool input_settings_update_capture(InputSettingsState *state, int delta_ms) {
    if (!state || !state->capturing) return false;
    state->capture_elapsed_ms += delta_ms;
    if (state->capture_elapsed_ms >= state->capture_timeout_ms) {
        state->capturing = false;
        state->capture_control = -1;
        state->capture_elapsed_ms = 0;
        return false;
    }
    return true;
}

bool input_settings_feed_capture_source(InputSettingsState *state, NkBindingSource source) {
    /* A key capture waits for a key; a controller input is not one. */
    if (!state || !state->capturing || state->device != INPUT_DEVICE_CONTROLLER) return false;
    int c = state->capture_control;
    state->capturing = false;
    state->capture_control = -1;
    state->capture_elapsed_ms = 0;
    return input_settings_assign_binding(state, c, source);
}

static bool source_is_guide(const NkBindingSource *source) {
    return source->type == NK_BINDING_HOST_BUTTON && source->index == NK_HOST_BUTTON_GUIDE;
}

bool input_settings_assign_binding(InputSettingsState *state, int control_idx, NkBindingSource source) {
    char words[96];
    char left_with[96];
    if (!state || control_idx < 0 || control_idx >= INPUT_CONTROL_DIGITAL_COUNT) return false;
    NkDigitalBinding *bind = &state->profile.psp_buttons[control_idx];
    clear_note(state);
    if (source.type != NK_BINDING_NONE) {
        /* SDL numbers buttons past the profile's (MISC2 to MISC6 on some pads), and the
           profile refuses to save an index outside its own range (nk_input_profile_validate):
           such an input is refused here, before anything is moved. */
        const int limit = source.type == NK_BINDING_HOST_BUTTON ? NK_HOST_BUTTON_COUNT
                                                                : NK_HOST_AXIS_COUNT;
        if (source.index < 0 || source.index >= limit) {
            snprintf(state->note, sizeof(state->note),
                     "That input can't be used for a PSP button. Choose another one.");
            state->note_error = true;
            return false;
        }
        /* The window takes Guide as the pause button and never hands it to the game
           (sdl3vk.c), so a PSP button bound to it would never fire. */
        if (source_is_guide(&source)) {
            snprintf(state->note, sizeof(state->note),
                     "That button opens the pause menu. Choose another one.");
            state->note_error = true;
            return false;
        }
    }
    if (source.type != NK_BINDING_NONE && sources_equal(&bind->primary, &source)) return true;
    NkBindingSource previous = bind->primary;
    /* A mapping saved before Guide was refused can hold it: it is dropped here, never
       given to another button in a swap (#5417). */
    if (source_is_guide(&previous)) previous = (NkBindingSource){ NK_BINDING_NONE, 0, 0 };
    if (source.type != NK_BINDING_NONE) {
        format_single_source(&source, state->pad_names, words, sizeof(words));
        for (int i = 0; i < INPUT_CONTROL_DIGITAL_COUNT; i++) {
            NkDigitalBinding *other = &state->profile.psp_buttons[i];
            if (i == control_idx ||
                (!sources_equal(&other->primary, &source) &&
                 !sources_equal(&other->secondary, &source))) {
                continue;
            }
            /* The other button takes this one's input in the slot the input leaves;
               an input listed in both its slots leaves both. */
            if (sources_equal(&other->primary, &source)) {
                other->primary = previous;
                if (sources_equal(&other->secondary, &source)) {
                    other->secondary.type = NK_BINDING_NONE;
                    other->secondary.index = 0;
                }
            } else {
                other->secondary = previous;
            }
            const NkBindingSource *kept = other->primary.type != NK_BINDING_NONE
                ? &other->primary : &other->secondary;
            if (previous.type != NK_BINDING_NONE) {
                format_single_source(&previous, state->pad_names, left_with, sizeof(left_with));
                note_moved(state, words, i, left_with, NULL, "no button");
            } else if (kept->type != NK_BINDING_NONE) {
                format_single_source(kept, state->pad_names, left_with, sizeof(left_with));
                note_moved(state, words, i, NULL, left_with, "no button");
            } else {
                note_moved(state, words, i, NULL, NULL, "no button");
            }
            break;
        }
        /* An input that was this button's second one swaps with its first. */
        if (sources_equal(&bind->secondary, &source)) bind->secondary = previous;
    }
    bind->primary = source;
    input_settings_refresh_conflicts(state);
    (void)store_current_scope(state);
    state->dirty = true;
    return true;
}

/* The one writer of an axis's inner deadzone, with its bounds: 0 up to what the outer
   deadzone leaves. `amount` is added to each axis's own value when relative, else it is the
   value; axis_idx < 0 means every axis. */
static bool apply_deadzone(InputSettingsState *state, int axis_idx, bool relative, int32_t amount) {
    if (!state) return false;
    int start = (axis_idx < 0) ? 0 : axis_idx;
    int end = (axis_idx < 0) ? NK_PSP_AXIS_COUNT - 1 : axis_idx;
    if (start < 0 || end >= NK_PSP_AXIS_COUNT) return false;

    for (int i = start; i <= end; i++) {
        int32_t val = relative ? (int32_t)state->profile.axes[i].deadzone_inner + amount : amount;
        int32_t max_allowed = 32766 - state->profile.axes[i].deadzone_outer;
        if (max_allowed < 0) max_allowed = 0;
        if (val < 0) val = 0;
        if (val > max_allowed) val = max_allowed;
        state->profile.axes[i].deadzone_inner = (int16_t)val;
    }
    state->dirty = true;
    return true;
}

bool input_settings_adjust_deadzone(InputSettingsState *state, int axis_idx, int32_t delta) {
    return apply_deadzone(state, axis_idx, true, delta);
}

bool input_settings_set_deadzone(InputSettingsState *state, int axis_idx, int32_t value) {
    return apply_deadzone(state, axis_idx, false, value);
}

bool input_settings_set_trigger_threshold(InputSettingsState *state, int32_t value) {
    if (!state) return false;
    int32_t val = value;
    if (val < 0) val = 0;
    if (val > 32767) val = 32767;
    state->profile.trigger_threshold = (int16_t)val;
    state->dirty = true;
    return true;
}

bool input_settings_adjust_trigger_threshold(InputSettingsState *state, int32_t delta) {
    if (!state) return false;
    return input_settings_set_trigger_threshold(
        state, (int32_t)state->profile.trigger_threshold + delta);
}

bool input_settings_toggle_axis_inversion(InputSettingsState *state, int axis_idx) {
    if (!state) return false;
    if (axis_idx < 0 || axis_idx >= NK_PSP_AXIS_COUNT) return false;
    state->profile.axes[axis_idx].inverted = !state->profile.axes[axis_idx].inverted;
    state->dirty = true;
    return true;
}

void input_settings_toggle_touch_pad(InputSettingsState *state) {
    if (!state) return;
    state->profile.touch_pad_off = !state->profile.touch_pad_off;
    (void)store_current_scope(state);
    state->dirty = true;
}

bool input_settings_set_aim_mouse(InputSettingsState *state, bool enabled) {
    if (!state) return false;
    state->profile.aim.mouse = enabled;
    state->dirty = true;
    return true;
}

bool input_settings_adjust_aim_sensitivity(InputSettingsState *state, int32_t delta) {
    if (!state) return false;
    int32_t val = (int32_t)state->profile.aim.sensitivity + delta;
    if (val < NK_AIM_SENSITIVITY_MIN) val = NK_AIM_SENSITIVITY_MIN;
    if (val > NK_AIM_SENSITIVITY_MAX) val = NK_AIM_SENSITIVITY_MAX;
    state->profile.aim.sensitivity = (int16_t)val;
    state->dirty = true;
    return true;
}

bool input_settings_toggle_aim_invert(InputSettingsState *state, int axis_idx) {
    if (!state) return false;
    if (axis_idx == NK_PSP_AXIS_ANALOG_X) state->profile.aim.invert_x = !state->profile.aim.invert_x;
    else if (axis_idx == NK_PSP_AXIS_ANALOG_Y) state->profile.aim.invert_y = !state->profile.aim.invert_y;
    else return false;
    state->dirty = true;
    return true;
}

bool input_settings_adjust_aim_smoothing(InputSettingsState *state, int32_t delta) {
    if (!state) return false;
    int32_t val = (int32_t)state->profile.aim.smoothing + delta;
    if (val < 0) val = 0;
    if (val > NK_AIM_SMOOTHING_MAX) val = NK_AIM_SMOOTHING_MAX;
    state->profile.aim.smoothing = (uint8_t)val;
    state->dirty = true;
    return true;
}

bool input_settings_step_aim_sensitivity(InputSettingsState *state, int direction) {
    if (!state) return false;
    const int32_t now = state->profile.aim.sensitivity;
    int32_t next = now;
    if (direction > 0) {
        const int32_t step = now < INPUT_AIM_SPEED_COARSE_FROM ? INPUT_AIM_SPEED_FINE_STEP
                                                               : INPUT_AIM_SPEED_COARSE_STEP;
        /* A value under the lowest step (a hand-edited 1 to 9) steps up to it. */
        next = now < INPUT_AIM_SPEED_FINE_STEP ? INPUT_AIM_SPEED_FINE_STEP
                                               : (now / step + 1) * step;
        if (next > NK_AIM_SENSITIVITY_MAX) next = NK_AIM_SENSITIVITY_MAX;
    } else if (now > INPUT_AIM_SPEED_FINE_STEP) {
        const int32_t step = now <= INPUT_AIM_SPEED_COARSE_FROM ? INPUT_AIM_SPEED_FINE_STEP
                                                                : INPUT_AIM_SPEED_COARSE_STEP;
        next = ((now - 1) / step) * step;
    }
    /* The one writer of the value, with its bounds. */
    return next != now && input_settings_adjust_aim_sensitivity(state, next - now);
}

bool input_settings_step_aim_smoothing(InputSettingsState *state, int direction) {
    if (!state) return false;
    const int32_t now = state->profile.aim.smoothing;
    int32_t next = now;
    if (direction > 0) {
        next = (now / INPUT_AIM_SMOOTHING_STEP + 1) * INPUT_AIM_SMOOTHING_STEP;
        if (next > NK_AIM_SMOOTHING_MAX) next = NK_AIM_SMOOTHING_MAX;
    } else if (now > 0) {
        next = ((now - 1) / INPUT_AIM_SMOOTHING_STEP) * INPUT_AIM_SMOOTHING_STEP;
    }
    return next != now && input_settings_adjust_aim_smoothing(state, next - now);
}

void input_settings_open_aim(InputSettingsState *state) {
    if (!state) return;
    input_settings_cancel_capture(state);
    state->aim_open = true;
}

void input_settings_close_aim(InputSettingsState *state) {
    if (state) state->aim_open = false;
}

bool input_settings_aim_is_open(const InputSettingsState *state) {
    return state != NULL && state->aim_open;
}

/* A direction's button is one of these, in this order, after none. */
static const uint8_t k_second_stick_buttons[] = {
    NK_PSP_BTN_UP, NK_PSP_BTN_DOWN, NK_PSP_BTN_LEFT, NK_PSP_BTN_RIGHT,
    NK_PSP_BTN_CROSS, NK_PSP_BTN_CIRCLE, NK_PSP_BTN_SQUARE, NK_PSP_BTN_TRIANGLE,
    NK_PSP_BTN_LTRIGGER, NK_PSP_BTN_RTRIGGER, NK_PSP_BTN_START, NK_PSP_BTN_SELECT
};

bool input_settings_second_stick_on(const InputSettingsState *state) {
    return state && nk_second_stick_has_button(&state->profile.second_stick);
}

bool input_settings_step_second_stick_button(InputSettingsState *state, NkPspStickDir dir, int step) {
    const int count = (int)sizeof(k_second_stick_buttons) + 1;
    int at = 0;
    if (!state || (int)dir < 0 || (int)dir >= NK_PSP_STICK_DIR_COUNT || step == 0) return false;
    uint8_t *control = &state->profile.second_stick.control[dir];
    /* 0 is none, and i + 1 the list's button i. */
    while (*control && at + 1 < count && *control != k_second_stick_buttons[at++] + 1) {}
    at = (at + (step > 0 ? 1 : count - 1)) % count;
    *control = (uint8_t)(at == 0 ? 0 : k_second_stick_buttons[at - 1] + 1);
    state->dirty = true;
    return true;
}

const char *input_settings_second_stick_button(const InputSettingsState *state, NkPspStickDir dir) {
    if (!state || (int)dir < 0 || (int)dir >= NK_PSP_STICK_DIR_COUNT ||
        !state->profile.second_stick.control[dir]) return NULL;
    return input_settings_control_name(state->profile.second_stick.control[dir] - 1);
}

/* The next multiple of the step above or below `value`, in percent of the stick's travel. */
static bool step_second_stick_travel(InputSettingsState *state, int16_t *value, int step, int lowest,
                                     int highest) {
    const int size = INPUT_SECOND_STICK_STEP_PERCENT;
    const int now = *value * 100 / 32767;
    int next = step > 0 ? (now / size + 1) * size : (now + size - 1) / size * size - size;
    if (next < lowest || next > highest || step == 0) return false;
    *value = (int16_t)((next * 32767 + 99) / 100);
    state->dirty = true;
    return true;
}

bool input_settings_step_second_stick_deadzone(InputSettingsState *state, int step) {
    if (!state) return false;
    return step_second_stick_travel(state, &state->profile.second_stick.deadzone, step,
                                    INPUT_SECOND_STICK_DEADZONE_MIN_PERCENT,
                                    (state->profile.second_stick.threshold - 1) * 100 / 32767 -
                                        INPUT_SECOND_STICK_STEP_PERCENT + 1);
}

bool input_settings_step_second_stick_threshold(InputSettingsState *state, int step) {
    if (!state) return false;
    return step_second_stick_travel(state, &state->profile.second_stick.threshold, step,
                                    state->profile.second_stick.deadzone * 100 / 32767 + 1,
                                    INPUT_SECOND_STICK_THRESHOLD_MAX_PERCENT);
}

void input_settings_toggle_aim_second_stick(InputSettingsState *state) {
    if (!state) return;
    state->profile.aim.second_stick = !state->profile.aim.second_stick;
    state->dirty = true;
    if (state->profile.aim.second_stick && !input_settings_second_stick_on(state)) {
        input_settings_open_second_stick(state);
    }
}

void input_settings_open_second_stick(InputSettingsState *state) {
    if (!state) return;
    input_settings_cancel_capture(state);
    state->second_stick_open = true;
}

void input_settings_close_second_stick(InputSettingsState *state) {
    if (state) state->second_stick_open = false;
}

bool input_settings_second_stick_is_open(const InputSettingsState *state) {
    return state != NULL && state->second_stick_open;
}

bool input_settings_start_calibration(InputSettingsState *state) {
    if (!state) return false;
    memset(&state->calib, 0, sizeof(state->calib));
    state->calib.stage = CALIBRATION_STAGE_REST;
    state->calib.duration_ms = 1000;
    return true;
}

void input_settings_cancel_calibration(InputSettingsState *state) {
    if (!state) return;
    memset(&state->calib, 0, sizeof(state->calib));
    state->calib.stage = CALIBRATION_STAGE_INACTIVE;
}

bool input_settings_is_calibrating(const InputSettingsState *state) {
    return state && state->calib.stage != CALIBRATION_STAGE_INACTIVE;
}

bool input_settings_reads_sticks(const InputSettingsState *state) {
    return state && (state->capturing || state->calib.stage == CALIBRATION_STAGE_REST ||
                     state->calib.stage == CALIBRATION_STAGE_EXTREMES);
}

int16_t input_settings_stick_value(const InputSettingsState *state, int psp_axis,
                                   const int16_t host_axes[NK_HOST_AXIS_COUNT]) {
    if (!state || !host_axes || psp_axis < 0 || psp_axis >= NK_PSP_AXIS_COUNT) return 0;
    int axis = state->profile.axes[psp_axis].host_axis;
    return axis >= 0 && axis < NK_HOST_AXIS_COUNT ? host_axes[axis] : 0;
}

GuidedCalibrationStage input_settings_get_calibration_stage(const InputSettingsState *state) {
    return state ? state->calib.stage : CALIBRATION_STAGE_INACTIVE;
}

bool input_settings_update_calibration(InputSettingsState *state, int delta_ms, const int16_t host_axes[NK_HOST_AXIS_COUNT]) {
    if (!state || state->calib.stage == CALIBRATION_STAGE_INACTIVE) return false;

    int16_t cur_x = input_settings_stick_value(state, NK_PSP_AXIS_ANALOG_X, host_axes);
    int16_t cur_y = input_settings_stick_value(state, NK_PSP_AXIS_ANALOG_Y, host_axes);
    int16_t cur_lt = (host_axes && NK_HOST_AXIS_LEFT_TRIGGER < NK_HOST_AXIS_COUNT) ? host_axes[NK_HOST_AXIS_LEFT_TRIGGER] : 0;
    int16_t cur_rt = (host_axes && NK_HOST_AXIS_RIGHT_TRIGGER < NK_HOST_AXIS_COUNT) ? host_axes[NK_HOST_AXIS_RIGHT_TRIGGER] : 0;

    if (state->calib.stage == CALIBRATION_STAGE_REST) {
        state->calib.rest_x_acc += cur_x;
        state->calib.rest_y_acc += cur_y;
        state->calib.rest_lt_acc += cur_lt;
        state->calib.rest_rt_acc += cur_rt;
        state->calib.sample_count++;
        state->calib.elapsed_ms += delta_ms;

        if (state->calib.elapsed_ms >= state->calib.duration_ms) {
            if (state->calib.sample_count > 0) {
                state->calib.sampled_rest_x = (int16_t)(state->calib.rest_x_acc / state->calib.sample_count);
                state->calib.sampled_rest_y = (int16_t)(state->calib.rest_y_acc / state->calib.sample_count);
                state->calib.sampled_rest_lt = (int16_t)(state->calib.rest_lt_acc / state->calib.sample_count);
                state->calib.sampled_rest_rt = (int16_t)(state->calib.rest_rt_acc / state->calib.sample_count);
            } else {
                state->calib.sampled_rest_x = cur_x;
                state->calib.sampled_rest_y = cur_y;
                state->calib.sampled_rest_lt = cur_lt;
                state->calib.sampled_rest_rt = cur_rt;
            }

            state->calib.sampled_min_x = state->calib.sampled_rest_x;
            state->calib.sampled_max_x = state->calib.sampled_rest_x;
            state->calib.sampled_min_y = state->calib.sampled_rest_y;
            state->calib.sampled_max_y = state->calib.sampled_rest_y;
            state->calib.sampled_max_lt = state->calib.sampled_rest_lt;
            state->calib.sampled_max_rt = state->calib.sampled_rest_rt;

            state->calib.stage = CALIBRATION_STAGE_EXTREMES;
            state->calib.elapsed_ms = 0;
        }
        return true;
    }

    if (state->calib.stage == CALIBRATION_STAGE_EXTREMES) {
        state->calib.elapsed_ms += delta_ms;
        if (cur_x < state->calib.sampled_min_x) state->calib.sampled_min_x = cur_x;
        if (cur_x > state->calib.sampled_max_x) state->calib.sampled_max_x = cur_x;
        if (cur_y < state->calib.sampled_min_y) state->calib.sampled_min_y = cur_y;
        if (cur_y > state->calib.sampled_max_y) state->calib.sampled_max_y = cur_y;
        if (cur_lt > state->calib.sampled_max_lt) state->calib.sampled_max_lt = cur_lt;
        if (cur_rt > state->calib.sampled_max_rt) state->calib.sampled_max_rt = cur_rt;
        return true;
    }

    return true;
}

bool input_settings_finish_calibration_extremes(InputSettingsState *state) {
    if (!state || state->calib.stage != CALIBRATION_STAGE_EXTREMES) return false;

    state->calib.result_rest_x = state->calib.sampled_rest_x;
    state->calib.result_min_x = (state->calib.sampled_min_x < state->calib.result_rest_x - 4000)
                                ? state->calib.sampled_min_x : -32768;
    state->calib.result_max_x = (state->calib.sampled_max_x > state->calib.result_rest_x + 4000)
                                ? state->calib.sampled_max_x : 32767;

    state->calib.result_rest_y = state->calib.sampled_rest_y;
    state->calib.result_min_y = (state->calib.sampled_min_y < state->calib.result_rest_y - 4000)
                                ? state->calib.sampled_min_y : -32768;
    state->calib.result_max_y = (state->calib.sampled_max_y > state->calib.result_rest_y + 4000)
                                ? state->calib.sampled_max_y : 32767;

    int16_t rest_trig = (state->calib.sampled_rest_lt > state->calib.sampled_rest_rt)
                        ? state->calib.sampled_rest_lt : state->calib.sampled_rest_rt;
    int16_t ext_trig = (state->calib.sampled_max_lt > state->calib.sampled_max_rt)
                       ? state->calib.sampled_max_lt : state->calib.sampled_max_rt;

    if (ext_trig <= rest_trig + 1000) {
        ext_trig = 32767;
        if (rest_trig >= ext_trig) rest_trig = 0;
    }

    state->calib.result_trigger_rest = rest_trig;
    state->calib.result_trigger_extreme = ext_trig;

    state->calib.stage = CALIBRATION_STAGE_RESULT;
    return true;
}

bool input_settings_accept_calibration(InputSettingsState *state) {
    if (!state || state->calib.stage != CALIBRATION_STAGE_RESULT) return false;

    state->profile.axes[NK_PSP_AXIS_ANALOG_X].rest = state->calib.result_rest_x;
    state->profile.axes[NK_PSP_AXIS_ANALOG_X].min_val = state->calib.result_min_x;
    state->profile.axes[NK_PSP_AXIS_ANALOG_X].max_val = state->calib.result_max_x;

    state->profile.axes[NK_PSP_AXIS_ANALOG_Y].rest = state->calib.result_rest_y;
    state->profile.axes[NK_PSP_AXIS_ANALOG_Y].min_val = state->calib.result_min_y;
    state->profile.axes[NK_PSP_AXIS_ANALOG_Y].max_val = state->calib.result_max_y;

    state->profile.trigger_rest = state->calib.result_trigger_rest;
    state->profile.trigger_extreme = state->calib.result_trigger_extreme;

    memset(&state->calib, 0, sizeof(state->calib));
    state->calib.stage = CALIBRATION_STAGE_INACTIVE;
    state->dirty = true;
    return true;
}

/* -----------------------------------------------------------------------------
 * Setting up a controller SDL has no layout for (#2576)
 * -------------------------------------------------------------------------- */

#define PAD_SETUP_REST_MS 1000      /* how long the controller is left alone at the start */
#define PAD_SETUP_REST_TRIES 4      /* then an axis that still moves is one that never rests */
#define PAD_SETUP_STILL_MS 150      /* how long the axes are still before the next step listens */
#define PAD_SETUP_STILL_MAX_MS 2000
#define PAD_SETUP_MOVED 8000        /* past a resting stick's drift and jitter */
#define PAD_SETUP_JITTER 2500
#define PAD_SETUP_USED 16384        /* half of a stick's way: it was pushed */
#define PAD_SETUP_END 24576         /* past this an axis rests at its end, as many triggers do */

typedef enum { PAD_STEP_BUTTON, PAD_STEP_TRIGGER, PAD_STEP_STICK } PadStepKind;

/* Each step's field name in SDL's mapping format. */
static const struct { const char *field; PadStepKind kind; } kPadSteps[INPUT_PAD_STEP_COUNT] = {
    [INPUT_PAD_STEP_SOUTH] = {"a", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_EAST] = {"b", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_WEST] = {"x", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_NORTH] = {"y", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_DPAD_UP] = {"dpup", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_DPAD_DOWN] = {"dpdown", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_DPAD_LEFT] = {"dpleft", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_DPAD_RIGHT] = {"dpright", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_LEFT_SHOULDER] = {"leftshoulder", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_RIGHT_SHOULDER] = {"rightshoulder", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_LEFT_TRIGGER] = {"lefttrigger", PAD_STEP_TRIGGER},
    [INPUT_PAD_STEP_RIGHT_TRIGGER] = {"righttrigger", PAD_STEP_TRIGGER},
    [INPUT_PAD_STEP_BACK] = {"back", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_START] = {"start", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_LEFT_X] = {"leftx", PAD_STEP_STICK},
    [INPUT_PAD_STEP_LEFT_Y] = {"lefty", PAD_STEP_STICK},
    [INPUT_PAD_STEP_RIGHT_X] = {"rightx", PAD_STEP_STICK},
    [INPUT_PAD_STEP_RIGHT_Y] = {"righty", PAD_STEP_STICK},
    [INPUT_PAD_STEP_LEFT_STICK] = {"leftstick", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_RIGHT_STICK] = {"rightstick", PAD_STEP_BUTTON},
    [INPUT_PAD_STEP_GUIDE] = {"guide", PAD_STEP_BUTTON}
};

static int pad_setup_abs(int value) { return value < 0 ? -value : value; }

/* What is down now is where the next step starts from. */
static void pad_setup_read_rest(InputPadSetup *setup) {
    for (int i = 0; i < setup->axis_count; i++) {
        setup->axis_rest[i] = setup->axis_low[i] = setup->axis_high[i] = setup->axis[i];
    }
    memcpy(setup->button_rest, setup->button, sizeof(setup->button_rest));
    memcpy(setup->hat_rest, setup->hat, sizeof(setup->hat_rest));
    setup->used_button = -1;
    setup->used_hat = -1;
    setup->used_hat_bit = 0;
}

static void pad_setup_enter(InputPadSetup *setup, InputPadSetupStage stage) {
    setup->stage = stage;
    setup->stage_ms = 0;
    setup->still_ms = 0;
    setup->held_step = -1;
    setup->held_ms = 0;
    memcpy(setup->axis_still, setup->axis, sizeof(setup->axis_still));
}

/* How far an axis has been from its rest in this step, signed. */
static int pad_setup_push(const InputPadSetup *setup, int axis) {
    const int up = setup->axis_high[axis] - setup->axis_rest[axis];
    const int down = setup->axis_low[axis] - setup->axis_rest[axis];
    return up >= -down ? up : down;
}

/* SDL may report an axis as 0 until it first moves. A trigger that rests at an end then seems to
 * rest in the middle, goes to one end, then the other, and stays at the first. */
static bool pad_setup_rests_at_end(const InputPadSetup *setup, int axis) {
    const int value = setup->axis[axis];
    return pad_setup_abs(setup->axis_rest[axis]) < PAD_SETUP_END &&
           setup->axis_low[axis] <= -PAD_SETUP_END && setup->axis_high[axis] >= PAD_SETUP_END &&
           pad_setup_abs(value) >= 32767 - PAD_SETUP_JITTER;
}

static bool pad_setup_let_go(const InputPadSetup *setup) {
    if (setup->used_button >= 0 &&
        setup->button[setup->used_button] != setup->button_rest[setup->used_button]) {
        return false;
    }
    if (setup->used_hat >= 0 && setup->hat[setup->used_hat] != setup->hat_rest[setup->used_hat]) {
        return false;
    }
    for (int i = 0; i < setup->axis_count; i++) {
        const int push = pad_setup_abs(pad_setup_push(setup, i));
        if (setup->axis_restless[i] || push < PAD_SETUP_USED) continue;
        if (pad_setup_abs(setup->axis[i] - setup->axis_rest[i]) * 2 >= push &&
            !pad_setup_rests_at_end(setup, i)) {
            return false;
        }
    }
    return true;
}

static bool pad_source_overlaps(const InputPadSource *a, const InputPadSource *b) {
    if (a->kind == INPUT_PAD_SOURCE_NONE || b->kind == INPUT_PAD_SOURCE_NONE ||
        a->index != b->index) {
        return false;
    }
    if (a->kind == INPUT_PAD_SOURCE_BUTTON || b->kind == INPUT_PAD_SOURCE_BUTTON) {
        return a->kind == b->kind;
    }
    if (a->kind == INPUT_PAD_SOURCE_HAT || b->kind == INPUT_PAD_SOURCE_HAT) {
        return a->kind == b->kind && a->hat_bit == b->hat_bit;
    }
    /* The two halves of one axis are two inputs: two triggers, or a D-pad's left and right. */
    return !((a->kind == INPUT_PAD_SOURCE_AXIS_PLUS && b->kind == INPUT_PAD_SOURCE_AXIS_MINUS) ||
             (a->kind == INPUT_PAD_SOURCE_AXIS_MINUS && b->kind == INPUT_PAD_SOURCE_AXIS_PLUS));
}

static bool pad_setup_taken(const InputPadSetup *setup, const InputPadSource *source) {
    for (int i = 0; i < setup->step; i++) {
        if (pad_source_overlaps(&setup->source[i], source)) return true;
    }
    return false;
}

static InputPadSource pad_setup_axis_source(const InputPadSetup *setup, int axis, PadStepKind kind) {
    InputPadSource source = {INPUT_PAD_SOURCE_AXIS, axis, 0};
    const int push = pad_setup_push(setup, axis);
    int rest = setup->axis_rest[axis];
    if (kind == PAD_STEP_STICK) {
        /* Asked to go right or down, which is up in SDL's numbers. */
        if (push < 0) source.kind = INPUT_PAD_SOURCE_AXIS_INVERTED;
        return source;
    }
    if (pad_setup_rests_at_end(setup, axis)) rest = setup->axis[axis];
    if (rest >= PAD_SETUP_END) {
        source.kind = INPUT_PAD_SOURCE_AXIS_INVERTED;
    } else if (rest > -PAD_SETUP_END) {
        source.kind = push > 0 ? INPUT_PAD_SOURCE_AXIS_PLUS : INPUT_PAD_SOURCE_AXIS_MINUS;
    }
    return source;
}

/* The axis this step pushed furthest that no other step has, else any it pushed; -1 for none. */
static int pad_setup_pushed_axis(const InputPadSetup *setup, PadStepKind kind) {
    int best = -1, best_push = 0;
    bool best_free = false;
    for (int i = 0; i < setup->axis_count; i++) {
        const int push = pad_setup_abs(pad_setup_push(setup, i));
        if (setup->axis_restless[i] || push < PAD_SETUP_USED) continue;
        const InputPadSource source = pad_setup_axis_source(setup, i, kind);
        const bool is_free = !pad_setup_taken(setup, &source);
        if (best < 0 || (is_free && !best_free) || (is_free == best_free && push > best_push)) {
            best = i;
            best_push = push;
            best_free = is_free;
        }
    }
    return best;
}

/* What the step's press and release came to: a button, a hat, or an axis; a trigger's axis before
 * the button it also presses, since only the axis says how far it is pulled. */
static InputPadSource pad_setup_found(const InputPadSetup *setup) {
    const PadStepKind kind = kPadSteps[setup->step].kind;
    const int axis = pad_setup_pushed_axis(setup, kind);
    InputPadSource source = {INPUT_PAD_SOURCE_NONE, 0, 0};
    if (axis >= 0 && kind != PAD_STEP_BUTTON) return pad_setup_axis_source(setup, axis, kind);
    if (kind == PAD_STEP_STICK) return source;
    if (setup->used_button >= 0) {
        source.kind = INPUT_PAD_SOURCE_BUTTON;
        source.index = setup->used_button;
    } else if (setup->used_hat >= 0) {
        source.kind = INPUT_PAD_SOURCE_HAT;
        source.index = setup->used_hat;
        source.hat_bit = setup->used_hat_bit;
    } else if (axis >= 0) {
        source = pad_setup_axis_source(setup, axis, kind);
    }
    return source;
}

static void pad_setup_listen_or_end(InputPadSetup *setup) {
    setup->skipped = false;
    pad_setup_read_rest(setup);
    pad_setup_enter(setup, setup->step >= INPUT_PAD_STEP_COUNT ? INPUT_PAD_SETUP_DONE
                                                              : INPUT_PAD_SETUP_LISTEN);
}

static void pad_setup_count_step(InputPadSetup *setup) {
    setup->note = INPUT_PAD_SETUP_NOTE_NONE;
    setup->idle_ms = 0;
    setup->step++;
}

static void pad_setup_next_step(InputPadSetup *setup) {
    pad_setup_count_step(setup);
    pad_setup_listen_or_end(setup);
}

/* Whether the input a step was answered with is down, and was not when this step began. */
static bool pad_setup_is_down(const InputPadSetup *setup, InputPadStep step) {
    const InputPadSource *source = &setup->source[step];
    const int i = source->index;
    if (source->kind == INPUT_PAD_SOURCE_NONE) return false;
    if (source->kind == INPUT_PAD_SOURCE_BUTTON) return setup->button[i] && !setup->button_rest[i];
    if (source->kind == INPUT_PAD_SOURCE_HAT) {
        return (setup->hat[i] & source->hat_bit) != 0 && (setup->hat_rest[i] & source->hat_bit) == 0;
    }
    const int push = setup->axis[i] - setup->axis_rest[i];
    if (setup->axis_restless[i] || pad_setup_abs(push) < PAD_SETUP_USED) return false;
    return source->kind == INPUT_PAD_SOURCE_AXIS_PLUS ? push > 0
         : source->kind == INPUT_PAD_SOURCE_AXIS_MINUS ? push < 0 : true;
}

/* The bottom or the right button held alone, once both are answered: the step it was held for long
 * enough, or -1. */
static int pad_setup_tick_hold(InputPadSetup *setup, int delta_ms) {
    int held = -1;
    if (setup->step > INPUT_PAD_STEP_EAST && !setup->skipped) {
        const bool south = pad_setup_is_down(setup, INPUT_PAD_STEP_SOUTH);
        const bool east = pad_setup_is_down(setup, INPUT_PAD_STEP_EAST);
        if (south != east) held = south ? INPUT_PAD_STEP_SOUTH : INPUT_PAD_STEP_EAST;
    }
    setup->held_ms = held == setup->held_step ? setup->held_ms + delta_ms : 0;
    setup->held_step = held;
    return held >= 0 && setup->held_ms >= (int)NK_PAD_HOLD_MS ? held : -1;
}

bool input_settings_pad_setup_start(InputSettingsState *state, const char *guid, const char *name,
                                    int axes, int buttons, int hats) {
    if (!state || !guid || !guid[0] || strlen(guid) >= sizeof(state->pad_setup.guid) ||
        strpbrk(guid, ",\r\n") || (axes <= 0 && buttons <= 0 && hats <= 0)) {
        return false;
    }
    input_settings_cancel_capture(state);
    input_settings_cancel_calibration(state);
    InputPadSetup *setup = &state->pad_setup;
    memset(setup, 0, sizeof(*setup));
    setup->axis_count = axes < 0 ? 0 : axes > INPUT_PAD_SETUP_MAX_AXES ? INPUT_PAD_SETUP_MAX_AXES : axes;
    setup->button_count = buttons < 0 ? 0
        : buttons > INPUT_PAD_SETUP_MAX_BUTTONS ? INPUT_PAD_SETUP_MAX_BUTTONS : buttons;
    setup->hat_count = hats < 0 ? 0 : hats > INPUT_PAD_SETUP_MAX_HATS ? INPUT_PAD_SETUP_MAX_HATS : hats;
    snprintf(setup->guid, sizeof(setup->guid), "%s", guid);
    nk_shared_text_copy(setup->name, sizeof(setup->name), name ? name : "",
                        NK_SHARED_TEXT_COPY_TRUNCATE);
    pad_setup_read_rest(setup);
    pad_setup_enter(setup, INPUT_PAD_SETUP_REST);
    return true;
}

void input_settings_pad_setup_cancel(InputSettingsState *state) {
    if (state) memset(&state->pad_setup, 0, sizeof(state->pad_setup));
}

bool input_settings_pad_setup_active(const InputSettingsState *state) {
    return state && state->pad_setup.stage != INPUT_PAD_SETUP_OFF;
}

static bool pad_setup_hears(const InputPadSetup *setup) {
    return setup->stage == INPUT_PAD_SETUP_REST || setup->stage == INPUT_PAD_SETUP_LISTEN ||
           setup->stage == INPUT_PAD_SETUP_LET_GO;
}

static void pad_setup_used(InputPadSetup *setup) {
    if (setup->stage == INPUT_PAD_SETUP_LISTEN) pad_setup_enter(setup, INPUT_PAD_SETUP_LET_GO);
}

void input_settings_pad_setup_axis(InputSettingsState *state, int axis, int16_t value) {
    if (!state || axis < 0 || axis >= state->pad_setup.axis_count ||
        !pad_setup_hears(&state->pad_setup)) {
        return;
    }
    InputPadSetup *setup = &state->pad_setup;
    setup->axis[axis] = value;
    if (setup->stage == INPUT_PAD_SETUP_REST && setup->stage_ms == 0) {
        /* Where it is as this begins, not a move there from 0. */
        setup->axis_low[axis] = setup->axis_high[axis] = setup->axis_still[axis] = value;
        return;
    }
    if (value < setup->axis_low[axis]) setup->axis_low[axis] = value;
    if (value > setup->axis_high[axis]) setup->axis_high[axis] = value;
    if (setup->axis_restless[axis]) return;
    if (pad_setup_abs(value - setup->axis_still[axis]) > PAD_SETUP_JITTER) {
        setup->still_ms = 0;
        setup->axis_still[axis] = value;
    }
    if (pad_setup_abs(pad_setup_push(setup, axis)) >= PAD_SETUP_USED) pad_setup_used(setup);
}

void input_settings_pad_setup_button(InputSettingsState *state, int button, bool down) {
    if (!state || button < 0 || button >= state->pad_setup.button_count ||
        !pad_setup_hears(&state->pad_setup)) {
        return;
    }
    InputPadSetup *setup = &state->pad_setup;
    setup->button[button] = down;
    if (setup->stage == INPUT_PAD_SETUP_REST || !down || setup->button_rest[button]) {
        /* Held since before the step: letting it go is no press, and its next press is one. */
        if (!down) setup->button_rest[button] = false;
        return;
    }
    if (setup->used_button < 0) setup->used_button = button;
    pad_setup_used(setup);
}

void input_settings_pad_setup_hat(InputSettingsState *state, int hat, uint8_t value) {
    if (!state || hat < 0 || hat >= state->pad_setup.hat_count ||
        !pad_setup_hears(&state->pad_setup)) {
        return;
    }
    InputPadSetup *setup = &state->pad_setup;
    setup->hat[hat] = value;
    if (setup->stage == INPUT_PAD_SETUP_REST || value == 0u) {
        if (value == 0u) setup->hat_rest[hat] = 0u;
        return;
    }
    /* The first direction: one pushed on into a corner still means the one it began with. */
    if (setup->used_hat < 0 && setup->hat_rest[hat] == 0u) {
        for (int bit = 1; bit <= 8; bit <<= 1) {
            if (value == bit) {
                setup->used_hat = hat;
                setup->used_hat_bit = bit;
                pad_setup_used(setup);
            }
        }
    }
}

/* The rest stage: every axis is where it rests once none has moved for a second. */
static void pad_setup_tick_rest(InputPadSetup *setup) {
    bool moved = false;
    if (setup->stage_ms < PAD_SETUP_REST_MS) return;
    for (int i = 0; i < setup->axis_count; i++) {
        if (setup->axis_high[i] - setup->axis_low[i] <= PAD_SETUP_MOVED) continue;
        moved = true;
        if (setup->rest_tries + 1 >= PAD_SETUP_REST_TRIES) setup->axis_restless[i] = true;
    }
    pad_setup_read_rest(setup);
    if (moved && ++setup->rest_tries < PAD_SETUP_REST_TRIES) {
        pad_setup_enter(setup, INPUT_PAD_SETUP_REST);
        return;
    }
    pad_setup_enter(setup, INPUT_PAD_SETUP_LISTEN);
}

/* The input was used: once it is let go and the axes are still, it is the step's answer. */
static void pad_setup_tick_let_go(InputPadSetup *setup) {
    if (!pad_setup_let_go(setup)) {
        setup->stage_ms = 0;
        return;
    }
    if (setup->still_ms < PAD_SETUP_STILL_MS && setup->stage_ms < PAD_SETUP_STILL_MAX_MS) return;
    if (setup->skipped) {
        pad_setup_listen_or_end(setup);
        return;
    }
    const InputPadSource source = pad_setup_found(setup);
    if (source.kind != INPUT_PAD_SOURCE_NONE && !pad_setup_taken(setup, &source)) {
        setup->source[setup->step] = source;
        pad_setup_next_step(setup);
        return;
    }
    setup->note = source.kind == INPUT_PAD_SOURCE_NONE ? INPUT_PAD_SETUP_NOTE_NO_STICK
                                                       : INPUT_PAD_SETUP_NOTE_TAKEN;
    setup->idle_ms = 0;
    pad_setup_read_rest(setup);
    pad_setup_enter(setup, INPUT_PAD_SETUP_LISTEN);
}

void input_settings_pad_setup_tick(InputSettingsState *state, int delta_ms) {
    if (!state || delta_ms <= 0 || !pad_setup_hears(&state->pad_setup)) return;
    InputPadSetup *setup = &state->pad_setup;
    setup->stage_ms += delta_ms;
    setup->still_ms += delta_ms;
    setup->idle_ms += delta_ms;
    if (setup->stage == INPUT_PAD_SETUP_REST) pad_setup_tick_rest(setup);
    else if (setup->stage == INPUT_PAD_SETUP_LET_GO) {
        const int held = pad_setup_tick_hold(setup, delta_ms);
        if (held == INPUT_PAD_STEP_EAST) {
            input_settings_pad_setup_cancel(state);
            return;
        }
        if (held == INPUT_PAD_STEP_SOUTH) {
            pad_setup_count_step(setup);
            setup->held_step = -1;
            setup->skipped = true;
        }
        pad_setup_tick_let_go(setup);
    }
    if (pad_setup_hears(setup) && setup->idle_ms >= INPUT_PAD_SETUP_IDLE_MS) {
        pad_setup_enter(setup, INPUT_PAD_SETUP_TIMED_OUT);
    }
}

bool input_settings_pad_setup_can_skip(const InputSettingsState *state) {
    return state && (state->pad_setup.stage == INPUT_PAD_SETUP_LISTEN ||
                     state->pad_setup.stage == INPUT_PAD_SETUP_LET_GO) &&
           state->pad_setup.step > INPUT_PAD_STEP_EAST &&
           state->pad_setup.step < INPUT_PAD_STEP_COUNT;
}

bool input_settings_pad_setup_skip(InputSettingsState *state) {
    if (!input_settings_pad_setup_can_skip(state)) return false;
    pad_setup_next_step(&state->pad_setup);
    return true;
}

/* A name for the line: SDL's fields end at commas, and lines at line ends. */
static void pad_setup_line_name(const char *name, char *out, size_t out_size) {
    size_t n = 0u;
    for (; *name && n + 1u < out_size; name++) {
        const unsigned char c = (unsigned char)*name;
        const char kept = c < 0x20u || c == 0x7Fu || c == ',' ? ' ' : (char)c;
        if (kept == ' ' && (n == 0u || out[n - 1u] == ' ')) continue;
        out[n++] = kept;
    }
    while (n > 0u && out[n - 1u] == ' ') n--;
    out[n] = '\0';
    if (n == 0u) snprintf(out, out_size, "Controller");
}

bool input_settings_pad_setup_line(const InputSettingsState *state, const char *platform,
                                   char *out, size_t out_size) {
    char name[sizeof(state->pad_setup.name)];
    if (!state || !out || out_size == 0u) return false;
    out[0] = '\0';
    const InputPadSetup *setup = &state->pad_setup;
    if (setup->stage != INPUT_PAD_SETUP_DONE || !platform || !platform[0]) return false;
    pad_setup_line_name(setup->name, name, sizeof(name));
    int n = snprintf(out, out_size, "%s,%s,", setup->guid, name);
    for (int i = 0; i < INPUT_PAD_STEP_COUNT && n >= 0 && (size_t)n < out_size; i++) {
        const InputPadSource *source = &setup->source[i];
        const char *field = kPadSteps[i].field;
        char *at = out + n;
        const size_t room = out_size - (size_t)n;
        int wrote = 0;
        switch (source->kind) {
        case INPUT_PAD_SOURCE_BUTTON:
            wrote = snprintf(at, room, "%s:b%d,", field, source->index); break;
        case INPUT_PAD_SOURCE_HAT:
            wrote = snprintf(at, room, "%s:h%d.%d,", field, source->index, source->hat_bit); break;
        case INPUT_PAD_SOURCE_AXIS:
            wrote = snprintf(at, room, "%s:a%d,", field, source->index); break;
        case INPUT_PAD_SOURCE_AXIS_INVERTED:
            wrote = snprintf(at, room, "%s:a%d~,", field, source->index); break;
        case INPUT_PAD_SOURCE_AXIS_PLUS:
            wrote = snprintf(at, room, "%s:+a%d,", field, source->index); break;
        case INPUT_PAD_SOURCE_AXIS_MINUS:
            wrote = snprintf(at, room, "%s:-a%d,", field, source->index); break;
        case INPUT_PAD_SOURCE_NONE:
        default: break;
        }
        n += wrote;
    }
    if (n >= 0 && (size_t)n < out_size) {
        n += snprintf(out + n, out_size - (size_t)n, "platform:%s,", platform);
    }
    if (n < 0 || (size_t)n >= out_size) {
        out[0] = '\0';
        return false;
    }
    return true;
}
