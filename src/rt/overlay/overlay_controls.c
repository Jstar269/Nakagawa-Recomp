/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The controls page's rows, described from the mapping in force rather than from a
   copy of it: the input profile the window maps the keyboard and the pad through
   (#357, #520). Controller buttons are named the way the pad's own
   family names them, the rule the prompt bar follows (docs/PLAYER_UI_DESIGN.md,
   prompt glyphs): an Xbox-style pad says A, a Switch-style one B for the same south
   button, a PlayStation-style one Cross, and an unknown pad its position. */

#include "nk_overlay.h"
#include "nk_ui_text.h"

#include <stdio.h>
#include <string.h>

typedef struct {
    const char *psp;
    uint32_t bits;          /* the PSP buttons the row stands for */
    int stick;              /* the analog stick row: bound through the profile's axes */
} ControlsRowSpec;

static const ControlsRowSpec k_rows[] = {
    {NK_UI_STR(OVERLAY_PSP_DPAD),
     NK_PSP_BTN_UP_BIT | NK_PSP_BTN_DOWN_BIT | NK_PSP_BTN_LEFT_BIT | NK_PSP_BTN_RIGHT_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_ANALOG_STICK), 0u, 1},
    {NK_UI_STR(OVERLAY_PSP_CROSS), NK_PSP_BTN_CROSS_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_CIRCLE), NK_PSP_BTN_CIRCLE_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_SQUARE), NK_PSP_BTN_SQUARE_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_TRIANGLE), NK_PSP_BTN_TRIANGLE_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_L), NK_PSP_BTN_LTRIGGER_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_R), NK_PSP_BTN_RTRIGGER_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_START), NK_PSP_BTN_START_BIT, 0},
    {NK_UI_STR(OVERLAY_PSP_SELECT), NK_PSP_BTN_SELECT_BIT, 0}
};

/* Per family: Xbox-style (A south), Switch-style (A east), PlayStation-style,
   then the position names any other pad gets. */
enum { FAMILY_A_SOUTH, FAMILY_A_EAST, FAMILY_SHAPES, FAMILY_NEUTRAL, FAMILY_SETS };

static int family_set(NkUiPadFamily family) {
    switch (family) {
    case NK_UI_PAD_LETTERS_A_SOUTH: return FAMILY_A_SOUTH;
    case NK_UI_PAD_LETTERS_A_EAST: return FAMILY_A_EAST;
    case NK_UI_PAD_SHAPES: return FAMILY_SHAPES;
    default: return FAMILY_NEUTRAL;
    }
}

/* A pad button's name in the catalog (src/ui/nk_ui_text.h). */
#define PAD_NAME(id) NK_UI_STR(OVERLAY_PAD_##id)

static const char *const k_button_names[NK_HOST_BUTTON_COUNT][FAMILY_SETS] = {
    [NK_HOST_BUTTON_SOUTH] = {PAD_NAME(A), PAD_NAME(B), PAD_NAME(CROSS), PAD_NAME(SOUTH)},
    [NK_HOST_BUTTON_EAST] = {PAD_NAME(B), PAD_NAME(A), PAD_NAME(CIRCLE), PAD_NAME(EAST)},
    [NK_HOST_BUTTON_WEST] = {PAD_NAME(X), PAD_NAME(Y), PAD_NAME(SQUARE), PAD_NAME(WEST)},
    [NK_HOST_BUTTON_NORTH] = {PAD_NAME(Y), PAD_NAME(X), PAD_NAME(TRIANGLE), PAD_NAME(NORTH)},
    [NK_HOST_BUTTON_BACK] = {PAD_NAME(VIEW), PAD_NAME(MINUS), PAD_NAME(CREATE), PAD_NAME(BACK)},
    [NK_HOST_BUTTON_GUIDE] = {PAD_NAME(GUIDE), PAD_NAME(HOME), PAD_NAME(PS), PAD_NAME(GUIDE)},
    [NK_HOST_BUTTON_START] = {PAD_NAME(MENU), PAD_NAME(PLUS), PAD_NAME(OPTIONS), PAD_NAME(START)},
    [NK_HOST_BUTTON_LEFT_STICK] = {PAD_NAME(LS), PAD_NAME(LEFT_STICK_PRESS), PAD_NAME(L3), PAD_NAME(LEFT_STICK_PRESS)},
    [NK_HOST_BUTTON_RIGHT_STICK] = {PAD_NAME(RS), PAD_NAME(RIGHT_STICK_PRESS),
                                    PAD_NAME(R3), PAD_NAME(RIGHT_STICK_PRESS)},
    [NK_HOST_BUTTON_LEFT_SHOULDER] = {PAD_NAME(LB), PAD_NAME(L), PAD_NAME(L1), PAD_NAME(LEFT_SHOULDER)},
    [NK_HOST_BUTTON_RIGHT_SHOULDER] = {PAD_NAME(RB), PAD_NAME(R), PAD_NAME(R1), PAD_NAME(RIGHT_SHOULDER)},
    [NK_HOST_BUTTON_DPAD_UP] = {PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD)},
    [NK_HOST_BUTTON_DPAD_DOWN] = {PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD)},
    [NK_HOST_BUTTON_DPAD_LEFT] = {PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD)},
    [NK_HOST_BUTTON_DPAD_RIGHT] = {PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD), PAD_NAME(DPAD)},
    [NK_HOST_BUTTON_MISC1] = {PAD_NAME(SHARE), PAD_NAME(CAPTURE), PAD_NAME(MIC), PAD_NAME(EXTRA)},
    [NK_HOST_BUTTON_RIGHT_PADDLE1] = {PAD_NAME(RIGHT_PADDLE_1), PAD_NAME(RIGHT_PADDLE_1),
                                      PAD_NAME(RIGHT_PADDLE_1), PAD_NAME(RIGHT_PADDLE_1)},
    [NK_HOST_BUTTON_LEFT_PADDLE1] = {PAD_NAME(LEFT_PADDLE_1), PAD_NAME(LEFT_PADDLE_1),
                                     PAD_NAME(LEFT_PADDLE_1), PAD_NAME(LEFT_PADDLE_1)},
    [NK_HOST_BUTTON_RIGHT_PADDLE2] = {PAD_NAME(RIGHT_PADDLE_2), PAD_NAME(RIGHT_PADDLE_2),
                                      PAD_NAME(RIGHT_PADDLE_2), PAD_NAME(RIGHT_PADDLE_2)},
    [NK_HOST_BUTTON_LEFT_PADDLE2] = {PAD_NAME(LEFT_PADDLE_2), PAD_NAME(LEFT_PADDLE_2),
                                     PAD_NAME(LEFT_PADDLE_2), PAD_NAME(LEFT_PADDLE_2)},
    [NK_HOST_BUTTON_TOUCHPAD] = {PAD_NAME(TOUCHPAD), PAD_NAME(TOUCHPAD), PAD_NAME(TOUCHPAD), PAD_NAME(TOUCHPAD)}
};

static const char *const k_trigger_names[2][FAMILY_SETS] = {
    {PAD_NAME(LT), PAD_NAME(ZL), PAD_NAME(L2), PAD_NAME(LEFT_TRIGGER)},
    {PAD_NAME(RT), PAD_NAME(ZR), PAD_NAME(R2), PAD_NAME(RIGHT_TRIGGER)}
};

#undef PAD_NAME

static const char *axis_stick_name(int axis) {
    switch (axis) {
    case NK_HOST_AXIS_LEFTX:
    case NK_HOST_AXIS_LEFTY: return NK_UI_STR(OVERLAY_PAD_LEFT_STICK);
    case NK_HOST_AXIS_RIGHTX:
    case NK_HOST_AXIS_RIGHTY: return NK_UI_STR(OVERLAY_PAD_RIGHT_STICK);
    default: return NULL;
    }
}

static const char *source_name(const NkBindingSource *source, int set) {
    switch (source->type) {
    case NK_BINDING_HOST_BUTTON:
        if (source->index >= 0 && source->index < NK_HOST_BUTTON_COUNT) {
            return k_button_names[source->index][set];
        }
        return NULL;
    case NK_BINDING_HOST_TRIGGER:
        if (source->index == NK_HOST_AXIS_LEFT_TRIGGER) return k_trigger_names[0][set];
        if (source->index == NK_HOST_AXIS_RIGHT_TRIGGER) return k_trigger_names[1][set];
        return NULL;
    case NK_BINDING_HOST_AXIS_POS:
    case NK_BINDING_HOST_AXIS_NEG:
        if (source->index == NK_HOST_AXIS_LEFT_TRIGGER) return k_trigger_names[0][set];
        if (source->index == NK_HOST_AXIS_RIGHT_TRIGGER) return k_trigger_names[1][set];
        return axis_stick_name(source->index);
    default:
        return NULL;
    }
}

/* A row's names, each once, joined with " / ". */
typedef struct {
    const char *names[8];
    size_t count;
} NameList;

static void name_add(NameList *list, const char *name) {
    size_t i;
    if (name == NULL || name[0] == '\0') return;
    for (i = 0; i < list->count; ++i) {
        if (strcmp(list->names[i], name) == 0) return;
    }
    if (list->count < sizeof(list->names) / sizeof(list->names[0])) {
        list->names[list->count++] = name;
    }
}

/* Words for one row's keys, from the profile's key codes. Both keys of a pair
   (Left and Right Shift) read as one word, and the four arrow keys as "Arrow
   keys", so a row stays short enough for the page. */
typedef struct {
    char words[2 * NK_PSP_BTN_COUNT][24];
    size_t count;
} KeyWords;

static bool key_listed(const int *keys, size_t count, int key) {
    size_t i;
    for (i = 0; i < count; ++i) {
        if (keys[i] == key) return true;
    }
    return false;
}

static void key_words_add(KeyWords *words, NameList *list, const char *text) {
    if (words->count >= sizeof(words->words) / sizeof(words->words[0])) return;
    snprintf(words->words[words->count], sizeof(words->words[0]), "%s", text);
    name_add(list, words->words[words->count++]);
}

/* Marks the listed keys in `group` as taken and adds `word` when all of them are listed. */
static void key_group(const int *keys, bool *taken, size_t count, const char *const *group,
                      size_t group_count, const char *word, KeyWords *words, NameList *list) {
    size_t g;
    size_t k;
    for (g = 0; g < group_count; ++g) {
        if (!key_listed(keys, count, nk_host_key_from_name(group[g]))) return;
    }
    for (k = 0; k < count; ++k) {
        for (g = 0; g < group_count; ++g) {
            if (keys[k] == nk_host_key_from_name(group[g])) taken[k] = true;
        }
    }
    key_words_add(words, list, word);
}

/* Adds a binding's keys to the list, each once, in order. */
static void keys_collect(int *keys, size_t *count, const NkKeyBinding *binding) {
    const int slots[2] = {binding->primary, binding->secondary};
    size_t i;
    for (i = 0; i < 2u; ++i) {
        if (nk_host_key_name(slots[i]) != NULL && !key_listed(keys, *count, slots[i])) {
            keys[(*count)++] = slots[i];
        }
    }
}

/* The keys of the PSP buttons in `bits`, or with `stick` the analog stick's four
   keys (#1299), up, down, left and right. */
static void describe_keys(NameList *list, KeyWords *words, const NkInputProfile *profile,
                          uint32_t bits, bool stick) {
    static const char *const k_arrows[] = {"up", "down", "left", "right"};
    static const char *const k_shift[] = {"lshift", "rshift"};
    static const char *const k_ctrl[] = {"lctrl", "rctrl"};
    static const char *const k_alt[] = {"lalt", "ralt"};
    int keys[2 * NK_PSP_BTN_COUNT];
    bool taken[2 * NK_PSP_BTN_COUNT];
    size_t count = 0u;
    size_t i;
    int b;
    if (stick) {
        for (b = 0; b < NK_PSP_STICK_DIR_COUNT; ++b) keys_collect(keys, &count, &profile->stick_keys[b]);
    }
    for (b = 0; b < NK_PSP_BTN_COUNT; ++b) {
        if ((nk_psp_button_bitmask((NkPspButton)b) & bits) == 0u) continue;
        keys_collect(keys, &count, &profile->psp_keys[b]);
    }
    memset(taken, 0, sizeof(taken));
    key_group(keys, taken, count, k_arrows, 4u, NK_UI_STR(OVERLAY_KEYS_ARROWS), words, list);
    key_group(keys, taken, count, k_shift, 2u, NK_UI_STR(OVERLAY_KEYS_SHIFT), words, list);
    key_group(keys, taken, count, k_ctrl, 2u, NK_UI_STR(OVERLAY_KEYS_CTRL), words, list);
    key_group(keys, taken, count, k_alt, 2u, NK_UI_STR(OVERLAY_KEYS_ALT), words, list);
    for (i = 0; i < count; ++i) {
        char text[24];
        if (taken[i]) continue;
        nk_host_key_words(keys[i], text, sizeof(text));
        key_words_add(words, list, text);
    }
}

static const char *names_store(NkOverlayControls *out, const NameList *list) {
    char *start = out->text + out->used;
    size_t room = sizeof(out->text) - out->used;
    size_t length = 0u;
    size_t i;
    if (list->count == 0u || room == 0u) return "";
    for (i = 0; i < list->count; ++i) {
        int written = snprintf(start + length, room - length, "%s%s", i == 0u ? "" : " / ",
                               list->names[i]);
        if (written < 0 || (size_t)written >= room - length) {
            /* Out of room: keep what fits whole. */
            start[length] = '\0';
            break;
        }
        length += (size_t)written;
    }
    out->used += length + 1u;
    return start;
}

void nk_overlay_describe_controls(NkOverlayControls *out, const NkInputProfile *profile,
                                  NkUiPadFamily family) {
    const int set = family_set(family);
    NkInputProfile window_default;
    const NkInputProfile *keymap = profile;
    size_t r;
    if (out == NULL) return;
    if (keymap == NULL) {
        /* No profile: the window maps the keyboard through its defaults. */
        nk_input_profile_init_default(&window_default);
        keymap = &window_default;
    }
    memset(out, 0, sizeof(*out));
    for (r = 0; r < sizeof(k_rows) / sizeof(k_rows[0]) && r < NK_OVERLAY_MAX_CONTROL_ROWS; ++r) {
        const ControlsRowSpec *spec = &k_rows[r];
        NameList keyboard;
        NameList controller;
        KeyWords words;
        memset(&keyboard, 0, sizeof(keyboard));
        memset(&controller, 0, sizeof(controller));
        memset(&words, 0, sizeof(words));
        describe_keys(&keyboard, &words, keymap, spec->bits, spec->stick != 0);
        if (profile != NULL && spec->stick) {
            name_add(&controller, axis_stick_name(profile->axes[NK_PSP_AXIS_ANALOG_X].host_axis));
            name_add(&controller, axis_stick_name(profile->axes[NK_PSP_AXIS_ANALOG_Y].host_axis));
        } else if (profile != NULL) {
            int b;
            for (b = 0; b < NK_PSP_BTN_COUNT; ++b) {
                if ((nk_psp_button_bitmask((NkPspButton)b) & spec->bits) == 0u) continue;
                name_add(&controller, source_name(&profile->psp_buttons[b].primary, set));
                name_add(&controller, source_name(&profile->psp_buttons[b].secondary, set));
            }
            /* The second stick's directions (#1791) press buttons too. */
            for (b = 0; b < NK_PSP_STICK_DIR_COUNT; ++b) {
                const int control = profile->second_stick.control[b];
                NkHostGamepadAxis axis;
                if (control == 0 ||
                    (nk_psp_button_bitmask((NkPspButton)(control - 1)) & spec->bits) == 0u) continue;
                nk_second_stick_axes(profile, &axis, NULL);
                name_add(&controller, axis_stick_name(axis));
            }
        }
        out->rows[r].psp = spec->psp;
        out->rows[r].keyboard = names_store(out, &keyboard);
        out->rows[r].controller = names_store(out, &controller);
    }
    out->count = r;
}
