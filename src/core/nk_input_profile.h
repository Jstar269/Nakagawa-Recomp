/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_INPUT_PROFILE_H
#define NK_INPUT_PROFILE_H

#include "nk_types.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the supplied name or a static label. Zero means an unavailable ID.
   An empty result lets the UI choose its localized fallback. */
const char *nk_pad_model_name(const char *name, uint16_t vendor, uint16_t product);

/* XInput's 045e:02ff names a family. Only one SDL pad and one Microsoft entry in
   the complete Windows list let us use the listed product for its label (#4312). */
bool nk_pad_needs_model(const char *name, uint16_t vendor, uint16_t product);
uint16_t nk_pad_listed_product(uint16_t vendor, uint16_t product,
                               const uint16_t *vendors, const uint16_t *products,
                               size_t listed, size_t pads);

/* Display only. The SDL instance ID orders peers with the same resolved name. A lone pad with no
   name gives an empty label, and the page shows its own words; two of them are numbered with the
   fallback. Control characters and bytes that are not UTF-8 are left out of a name. */
#define NK_PAD_LABEL_SIZE 64   /* the longest label a page keeps, with its end */
typedef struct NkPadIdentity {
    uint32_t id;
    const char *name;
    uint16_t vendor, product;
} NkPadIdentity;

void nk_pad_display_name(NkPadIdentity pad, const NkPadIdentity *peers, size_t count,
                         const char *fallback, char *out, size_t size);

/* SDL may present a keyboard or TV remote as a gamepad. The selected pad is the one in use: it
 * names the controller in Settings and leads the prompts. Keep the first usable device until a
 * controller can replace a remote, without displacing a peer. */
typedef struct NkPadCandidate {
    uint32_t id;
    int axes;
    int hats;
} NkPadCandidate;

static inline bool nk_pad_is_controller(NkPadCandidate pad) {
    return pad.id != 0 && (pad.axes >= 2 || pad.hats >= 1);
}

static inline bool nk_pad_should_select(NkPadCandidate current, NkPadCandidate candidate) {
    return candidate.id && current.id != candidate.id &&
           (!current.id || (!nk_pad_is_controller(current) && nk_pad_is_controller(candidate)));
}

/* Every connected controller is open and plays, not only the selected one (#4982): a second
 * controller beside the first works too. A remote stays open only while it is the selected
 * pad, so a controller still replaces it (#4287). */
static inline bool nk_pad_should_keep_open(NkPadCandidate current, NkPadCandidate candidate) {
    return nk_pad_is_controller(candidate) || nk_pad_should_select(current, candidate);
}

/* A pad is in use from its press, or from a stick or trigger it pushes halfway (#4982): the
 * point at which the menus take a stick or a trigger as a move (NK_UI_STICK_ENGAGE, half of
 * full travel), so the pad that moves the menus is the pad in use, and a resting stick's drift
 * claims nothing. */
#define NK_PAD_IN_USE_AXIS 16384
static inline bool nk_pad_axis_claims_use(int value) {
    return value >= NK_PAD_IN_USE_AXIS || value <= -NK_PAD_IN_USE_AXIS;
}

/* A button event queued by a device that is not open now (a remote a controller replaced, or a
 * pad that has gone) is stale: the game and the launcher ignore it (#4517). Every controller is
 * open, so a press from one that is not selected is heard (#4982). Id 0 is SDL's "no device",
 * which no real device has, so an event that names none is not stale. */
static inline bool nk_pad_event_from_closed_pad(bool device_open, uint32_t which) {
    return which != 0 && !device_open;
}

/* A pad button that acts only once it has been held: B on the launcher's Controls page. */
#define NK_PAD_HOLD_MS 1000u

typedef struct NkPadHold {
    bool down;
    uint32_t pad;
    uint64_t since_ms;
} NkPadHold;

static inline void nk_pad_hold_press(NkPadHold *hold, uint32_t pad, uint64_t now_ms) {
    hold->down = true;
    hold->pad = pad;
    hold->since_ms = now_ms;
}

/* True once, when the button has been down for NK_PAD_HOLD_MS. The hold ends with the pad: none
 * is left once its pad has gone or another pad is the one in use. */
static inline bool nk_pad_hold_due(NkPadHold *hold, uint32_t selected_id, uint64_t now_ms) {
    if (!hold->down) return false;
    if (hold->pad != 0 && hold->pad != selected_id) {
        hold->down = false;
        return false;
    }
    if (now_ms - hold->since_ms < NK_PAD_HOLD_MS) return false;
    hold->down = false;
    return true;
}

/* Schema 1 was the single global mapping written to <config>/input_profile.json.
 * Schema 2 adds the optional per_title map keyed by disc ID, so one session can
 * give two discs different host mappings without editing a global file (#520).
 * A schema 1 file still loads: it migrates in memory to schema 2 with no
 * per-title entries, so the global mapping keeps working unchanged.
 * Schema 3 adds the optional keyboard_bindings list to every mapping (#1299). A
 * schema 1 or 2 file still loads, with the default keyboard keys, and cannot
 * carry keyboard_bindings: an older build would ignore them silently.
 * Schema 4 adds the analog stick's four directions to keyboard_bindings
 * (controls stick_up, stick_down, stick_left, stick_right). A schema 3 file still
 * loads, with the default stick keys (a default a button key of the file already
 * uses is left unbound), and cannot carry stick entries.
 * Schema 5 adds the optional "aim" member to every mapping: mouse movement as an
 * analog-stick source (#1791). A schema 1 to 4 file still loads with aiming off, and
 * cannot carry an "aim" member: an older build would ignore it silently.
 * Schema 6 lets keyboard_bindings name mouse buttons ("mouse:left" and the rest,
 * NK_HOST_KEY_MOUSE_*), so a keyboard-and-mouse mapping can press a PSP control
 * with a click (#1791). A schema 1 to 5 file still loads unchanged and cannot name
 * a mouse button: a build that knows no mouse buttons refuses the name, and the
 * newer schema_version keeps it from saving over the file.
 * Schema 7 adds the optional "touch_pad" member to every mapping: false turns the Android
 * on-screen touch pad off (#4239). A schema 1 to 6 file still loads with the pad on, and
 * cannot carry "touch_pad": an older build would ignore it silently, and the newer
 * schema_version keeps that build from saving over the file and dropping the choice.
 * Schema 8 adds the optional "second_stick" member to every mapping, and "second_stick" to
 * "aim": the PSP buttons the controller's second stick presses, and whether mouse movement
 * presses them too (#1791). A schema 1 to 7 file still loads with neither, and cannot carry
 * them: a build that knows no second stick refuses the name.
 * A document is written as the lowest schema that says all of it, 6 when it turns no pad off
 * and gives the second stick no button, so a game built by v0.0.3 or v0.0.4 still reads it
 * (#5727): nk_input_profile_file_needs_schema. */
#define NK_INPUT_PROFILE_SCHEMA_VERSION 8
#define NK_INPUT_PROFILE_MIN_SCHEMA_VERSION 1
/* The schema that introduced each optional member. */
#define NK_INPUT_PROFILE_PER_TITLE_SCHEMA_VERSION 2
#define NK_INPUT_PROFILE_KEYBOARD_SCHEMA_VERSION 3
#define NK_INPUT_PROFILE_STICK_KEYS_SCHEMA_VERSION 4 /* first version with stick keys */
#define NK_INPUT_PROFILE_AIM_SCHEMA_VERSION 5 /* first version with the aim member */
#define NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION 6 /* first version with mouse buttons */
#define NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION 7 /* first version with the touch_pad member */
#define NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION 8 /* first version with the second_stick members */
/* The largest profile file the loader reads. A newer schema_version than this
 * build's is refused with NK_ERROR_NEWER_SCHEMA and the save path will not
 * replace it; an older file is kept as <file>.v<n>.bak by the first save. */
#define NK_INPUT_PROFILE_MAX_FILE_BYTES (1024 * 1024)
#define NK_INPUT_GUID_MAX_LEN 64
#define NK_INPUT_NAME_HINT_MAX_LEN 128
#define NK_INPUT_DIAGNOSTIC_MAX_LEN 256
/* Per-title entries a single profile document may carry. Beyond this the
 * document is refused rather than silently dropping a disc's mapping. */
#define NK_INPUT_MAX_PER_TITLE 8

/* Default calibration values matching current runtime (src/rt/gpu_sdl3vk/sdl3vk.c) */
#define NK_INPUT_DEFAULT_DEADZONE_INNER 7849
#define NK_INPUT_DEFAULT_DEADZONE_OUTER 0
#define NK_INPUT_DEFAULT_TRIGGER_THRESHOLD 8192

/**
 * Standard PSP digital buttons (14 total).
 * Bits in SceCtrlData.Buttons, as published to the guest by every producer of pad
 * state in this runtime: both host front-ends (src/rt/gui.c read_keys and
 * src/rt/gpu_sdl3vk/sdl3vk.c) and the scripted-input route language in
 * src/rt/hle.c. One table, because a producer that disagrees with a consumer by one
 * bit does not fail -- it hands the guest a button the screen ignores, which is
 * indistinguishable from a game that has frozen.
 */
#define NK_PSP_BTN_SELECT_BIT    0x000001u
#define NK_PSP_BTN_START_BIT     0x000008u
#define NK_PSP_BTN_UP_BIT        0x000010u
#define NK_PSP_BTN_RIGHT_BIT     0x000020u
#define NK_PSP_BTN_DOWN_BIT      0x000040u
#define NK_PSP_BTN_LEFT_BIT      0x000080u
#define NK_PSP_BTN_LTRIGGER_BIT  0x000100u
#define NK_PSP_BTN_RTRIGGER_BIT  0x000200u
#define NK_PSP_BTN_TRIANGLE_BIT  0x001000u
#define NK_PSP_BTN_CIRCLE_BIT    0x002000u
#define NK_PSP_BTN_CROSS_BIT     0x004000u
#define NK_PSP_BTN_SQUARE_BIT    0x008000u
#define NK_PSP_BTN_HOME_BIT      0x010000u
#define NK_PSP_BTN_HOLD_BIT      0x020000u

typedef enum {
    NK_PSP_BTN_SELECT = 0,
    NK_PSP_BTN_START,
    NK_PSP_BTN_UP,
    NK_PSP_BTN_RIGHT,
    NK_PSP_BTN_DOWN,
    NK_PSP_BTN_LEFT,
    NK_PSP_BTN_LTRIGGER,
    NK_PSP_BTN_RTRIGGER,
    NK_PSP_BTN_TRIANGLE,
    NK_PSP_BTN_CIRCLE,
    NK_PSP_BTN_CROSS,
    NK_PSP_BTN_SQUARE,
    NK_PSP_BTN_HOME,
    NK_PSP_BTN_HOLD,
    NK_PSP_BTN_COUNT /* 14 */
} NkPspButton;

/**
 * The four directions of the analog stick, as keyboard controls. Each is bound to
 * host keys in NkInputProfile.stick_keys, separately from the 14 digital buttons.
 */
typedef enum {
    NK_PSP_STICK_UP = 0,
    NK_PSP_STICK_DOWN,
    NK_PSP_STICK_LEFT,
    NK_PSP_STICK_RIGHT,
    NK_PSP_STICK_DIR_COUNT /* 4 */
} NkPspStickDir;

/**
 * Standard PSP analog stick axes (2 total).
 */
typedef enum {
    NK_PSP_AXIS_ANALOG_X = 0,
    NK_PSP_AXIS_ANALOG_Y,
    NK_PSP_AXIS_COUNT /* 2 */
} NkPspAxis;

/**
 * Host SDL Gamepad buttons.
 * Values match SDL_GamepadButton enum values in SDL3/SDL2 exactly.
 */
typedef enum {
    NK_HOST_BUTTON_INVALID = -1,
    NK_HOST_BUTTON_SOUTH = 0,
    NK_HOST_BUTTON_EAST = 1,
    NK_HOST_BUTTON_WEST = 2,
    NK_HOST_BUTTON_NORTH = 3,
    NK_HOST_BUTTON_BACK = 4,
    NK_HOST_BUTTON_GUIDE = 5,
    NK_HOST_BUTTON_START = 6,
    NK_HOST_BUTTON_LEFT_STICK = 7,
    NK_HOST_BUTTON_RIGHT_STICK = 8,
    NK_HOST_BUTTON_LEFT_SHOULDER = 9,
    NK_HOST_BUTTON_RIGHT_SHOULDER = 10,
    NK_HOST_BUTTON_DPAD_UP = 11,
    NK_HOST_BUTTON_DPAD_DOWN = 12,
    NK_HOST_BUTTON_DPAD_LEFT = 13,
    NK_HOST_BUTTON_DPAD_RIGHT = 14,
    NK_HOST_BUTTON_MISC1 = 15,
    NK_HOST_BUTTON_RIGHT_PADDLE1 = 16,
    NK_HOST_BUTTON_LEFT_PADDLE1 = 17,
    NK_HOST_BUTTON_RIGHT_PADDLE2 = 18,
    NK_HOST_BUTTON_LEFT_PADDLE2 = 19,
    NK_HOST_BUTTON_TOUCHPAD = 20,
    NK_HOST_BUTTON_COUNT
} NkHostGamepadButton;

/**
 * Host SDL Gamepad axes.
 * Values match SDL_GamepadAxis enum values in SDL3/SDL2 exactly.
 */
typedef enum {
    NK_HOST_AXIS_INVALID = -1,
    NK_HOST_AXIS_LEFTX = 0,
    NK_HOST_AXIS_LEFTY = 1,
    NK_HOST_AXIS_RIGHTX = 2,
    NK_HOST_AXIS_RIGHTY = 3,
    NK_HOST_AXIS_LEFT_TRIGGER = 4,
    NK_HOST_AXIS_RIGHT_TRIGGER = 5,
    NK_HOST_AXIS_COUNT
} NkHostGamepadAxis;

/**
 * Host binding source type for digital presses.
 */
typedef enum {
    NK_BINDING_NONE = 0,
    NK_BINDING_HOST_BUTTON,      /* Host gamepad button pressed */
    NK_BINDING_HOST_TRIGGER,     /* Host trigger axis > trigger_threshold */
    NK_BINDING_HOST_AXIS_POS,    /* Host axis positive half > deadzone_inner */
    NK_BINDING_HOST_AXIS_NEG     /* Host axis negative half < -deadzone_inner */
} NkBindingSourceType;

/**
 * A single host binding specification.
 */
typedef struct {
    NkBindingSourceType type;
    int index; /* NkHostGamepadButton or NkHostGamepadAxis */
    /* A stick direction's own threshold (1-32767), or 0 for the profile's
     * trigger_threshold. Written "+rightx@20000". Mouse movement as a direction
     * ("mouse:+x@4") is refused: it presses buttons through the second stick's
     * directions (NkSecondStick, #1791). The mouse buttons are keys
     * (NK_HOST_KEY_MOUSE_*), bound in keyboard_bindings. */
    int16_t threshold;
} NkBindingSource;

/**
 * Binding for a digital action (e.g. PSP button or navigation action).
 * Supports primary binding and optional secondary binding.
 */
typedef struct {
    NkBindingSource primary;
    NkBindingSource secondary;
} NkDigitalBinding;

/**
 * Host keyboard keys, identified by their USB HID keyboard usage ID: the physical
 * key position, independent of the keyboard layout. SDL_Scancode uses the same
 * values, which src/rt/gpu_sdl3vk/sdl3vk.c checks. Only the keys
 * named in the profile's key table can be bound; Escape and the function keys are
 * left out because the runtime keeps them for the pause and its own overlays.
 */
#define NK_HOST_KEY_NONE 0
/* The mouse buttons (#1791) are bound like keys, under codes past the keyboard's
 * 512 usages (SDL_SCANCODE_COUNT, which sdl3vk.c checks), in SDL's button order:
 * left, middle, right and the two side buttons. A host reports them in the same
 * key_down array as the keyboard, at these indices. No default mapping binds one,
 * so a mouse button does nothing until the person binds it. */
#define NK_HOST_KEY_MOUSE_FIRST 512
#define NK_HOST_KEY_MOUSE_LEFT   (NK_HOST_KEY_MOUSE_FIRST + 0)
#define NK_HOST_KEY_MOUSE_MIDDLE (NK_HOST_KEY_MOUSE_FIRST + 1)
#define NK_HOST_KEY_MOUSE_RIGHT  (NK_HOST_KEY_MOUSE_FIRST + 2)
#define NK_HOST_KEY_MOUSE_X1     (NK_HOST_KEY_MOUSE_FIRST + 3) /* side button, "back" */
#define NK_HOST_KEY_MOUSE_X2     (NK_HOST_KEY_MOUSE_FIRST + 4) /* side button, "forward" */
#define NK_HOST_KEY_MOUSE_COUNT 5
#define NK_HOST_KEY_LIMIT (NK_HOST_KEY_MOUSE_FIRST + NK_HOST_KEY_MOUSE_COUNT) /* every bindable code is below this */

/**
 * Keyboard binding for one PSP button or stick direction: up to two host keys,
 * NK_HOST_KEY_NONE when a slot is unbound.
 */
typedef struct {
    int primary;
    int secondary;
} NkKeyBinding;

/**
 * Per-axis calibration for analog sticks.
 */
typedef struct {
    NkHostGamepadAxis host_axis; /* Which host axis drives this PSP axis */
    int16_t deadzone_inner;      /* Inner deadzone (neutral deadband), range [0, 32766] */
    int16_t deadzone_outer;      /* Outer deadzone (edge saturation), range [0, 32766] */
    bool inverted;               /* Invert axis direction */
    int16_t rest;                /* Rest / center offset (default 0) */
    int16_t min_val;             /* Minimum extreme value (default -32768) */
    int16_t max_val;             /* Maximum extreme value (default 32767) */
} NkAxisCalibration;

/**
 * Player navigation actions (for menus, library, settings).
 */
typedef enum {
    NK_NAV_ACTION_CONFIRM = 0,   /* Activate / Select */
    NK_NAV_ACTION_CANCEL,        /* Back / Return */
    NK_NAV_ACTION_UP,            /* Focus up */
    NK_NAV_ACTION_DOWN,          /* Focus down */
    NK_NAV_ACTION_LEFT,          /* Focus left / previous card */
    NK_NAV_ACTION_RIGHT,         /* Focus right / next card */
    NK_NAV_ACTION_PAGE_PREV,     /* Page back in library */
    NK_NAV_ACTION_PAGE_NEXT,     /* Page forward in library */
    NK_NAV_ACTION_MENU,          /* Toggle settings / menu */
    NK_NAV_ACTION_COUNT /* 9 */
} NkNavAction;

/**
 * Mouse aiming (#1791, layer 1): mouse movement drives the PSP analog nub, so a game
 * built around one stick can be aimed with a mouse. It only translates host input into
 * ordinary PSP input, so the game stays authentic, and it is off unless the person
 * turns it on.
 *
 * Each input poll, the mouse movement since the last poll (host counts, raw, with no
 * acceleration) is turned into a nub deflection: NK_AIM_FULL_DEFLECTION_COUNTS counts in
 * one reference poll (1/60 s) at 100% sensitivity push the nub to its edge, and the nub
 * returns to centre when the mouse stops. The host scales the movement by the time since the
 * last nk_aim_apply before it calls it again: the same hand speed gives the same nub at any
 * frame rate. A game may read its input more often than a mouse reports, so the host keeps the
 * last nub until the next call has a whole report to measure. There is no deadzone: one count at
 * 100% is already about 7 of the nub's 127 units. A moving mouse replaces the controller's
 * or keyboard's value on that axis; a still one leaves it alone. Aiming is off under
 * SR_PADSCRIPT, where a script drives the pad.
 */
#define NK_AIM_SENSITIVITY_MIN 1
#define NK_AIM_SENSITIVITY_MAX 1000
#define NK_AIM_SENSITIVITY_DEFAULT 100 /* percent */
#define NK_AIM_SMOOTHING_MAX 95        /* percent of the last poll's movement kept */
#define NK_AIM_FULL_DEFLECTION_COUNTS 16

typedef struct {
    bool mouse;            /* mouse movement drives the nub (default off) */
    int16_t sensitivity;   /* percent, NK_AIM_SENSITIVITY_MIN..MAX (default 100) */
    bool invert_x;
    bool invert_y;         /* mouse up pushes the nub up unless inverted */
    uint8_t smoothing;     /* 0 = raw, up to NK_AIM_SMOOTHING_MAX: share of the last poll kept */
    bool second_stick;     /* the movement presses the second stick's buttons, not the nub (schema 8) */
} NkAimConfig;

/* The smoothing carried from one poll to the next, in 1/256 mouse counts. */
typedef struct {
    int32_t sx;
    int32_t sy;
} NkAimState;

/**
 * The second stick (#1791, layer 1): the controller stick that does not drive the nub presses
 * one PSP button per direction, beside whatever button already presses it. It only makes
 * ordinary PSP presses, so the game stays authentic, and it is off until a direction has a
 * button.
 *
 * A direction presses its button once the stick is pushed past `threshold` that way, and lets
 * go once it is back within `deadzone`, so a stick held near one of them presses once and not
 * again and again. Two neighbouring directions press together on a diagonal. The travel is the
 * raw axis, 0 to 32767.
 */
#define NK_SECOND_STICK_DEFAULT_DEADZONE 9831   /* 30% */
#define NK_SECOND_STICK_DEFAULT_THRESHOLD 16384 /* 50% */
/* The furthest press point, 70%: a stick pushed to a corner reaches about 71% both ways, so every
 * diagonal can press two. A file's higher one is read as this, its dead zone then as 65% at most. */
#define NK_SECOND_STICK_THRESHOLD_MAX 22937
#define NK_SECOND_STICK_DEADZONE_MAX 21299

typedef struct {
    uint8_t control[NK_PSP_STICK_DIR_COUNT]; /* the PSP button + 1 (NkPspButton), 0: none */
    int16_t deadzone;                        /* 0 or more, below the threshold */
    int16_t threshold;                       /* 1 to NK_SECOND_STICK_THRESHOLD_MAX */
} NkSecondStick;

/* What one source (the stick, or the mouse) holds from one poll to the next. */
typedef struct {
    uint8_t held;       /* one bit per NkPspStickDir */
    bool wait_centre;   /* nothing presses until the source was within the dead zone once */
} NkSecondStickState;

/* The order is also the button number in saved layouts. Pause stays fixed. */
typedef enum {
    NK_TOUCH_ZONE_L,
    NK_TOUCH_ZONE_R,
    NK_TOUCH_ZONE_SELECT,
    NK_TOUCH_ZONE_START,
    NK_TOUCH_ZONE_TRIANGLE,
    NK_TOUCH_ZONE_CROSS,
    NK_TOUCH_ZONE_SQUARE,
    NK_TOUCH_ZONE_CIRCLE,
    NK_TOUCH_ZONE_DPAD,
    NK_TOUCH_ZONE_STICK,
    NK_TOUCH_ZONE_PAUSE,
    NK_TOUCH_ZONE_COUNT
} NkTouchZoneId;

enum { NK_TOUCH_MIN_SIZE = 60, NK_TOUCH_MAX_SIZE = 150 };
typedef struct {
    int x, y; /* centre in thousandths of the safe pad area */
    int size; /* percent of the default size, zero keeps the whole default zone */
} NkTouchButton;

typedef struct {
    NkTouchButton button[NK_TOUCH_ZONE_PAUSE];
} NkTouchLayout;

/**
 * Versioned host input profile.
 */
typedef struct {
    int schema_version;
    char guid[NK_INPUT_GUID_MAX_LEN];
    char name_hint[NK_INPUT_NAME_HINT_MAX_LEN];

    int16_t trigger_threshold; /* Threshold for trigger axes to act as digital press */
    int16_t trigger_rest;      /* Resting value when unpressed (default 0) */
    int16_t trigger_extreme;   /* Extreme value when fully pressed (default 32767) */

    NkAxisCalibration axes[NK_PSP_AXIS_COUNT];
    NkDigitalBinding psp_buttons[NK_PSP_BTN_COUNT];
    NkDigitalBinding nav_bindings[NK_NAV_ACTION_COUNT];
    NkKeyBinding psp_keys[NK_PSP_BTN_COUNT]; /* host keyboard keys per PSP button (schema 3) */
    NkKeyBinding stick_keys[NK_PSP_STICK_DIR_COUNT]; /* host keys that push the analog stick (schema 4) */
    NkAimConfig aim; /* mouse aiming (schema 5) */
    bool touch_pad_off; /* the Android on-screen touch pad is off (schema 7; older files: on) */
    NkTouchLayout touch[2]; /* sideways, upright. Older readers skip these optional members. */
    NkSecondStick second_stick; /* the second stick's buttons (schema 8; older files: none) */
} NkInputProfile;

/**
 * A whole versioned input profile document: the global mapping every disc uses
 * unless it names its own, plus the optional per-title map keyed by disc ID
 * (#520). An NkInputProfile stays the "one effective mapping" value type that
 * the runtime, the player UI and the pad evaluation helpers already consume, so
 * adding per-title support does not change what any of them take.
 */
typedef struct {
    int schema_version; /* always the current version once loaded or saved */
    NkInputProfile global;
    char title_disc_id[NK_INPUT_MAX_PER_TITLE][NK_MAX_DISC_ID_LEN];
    NkInputProfile title[NK_INPUT_MAX_PER_TITLE];
    int title_count;
} NkInputProfileFile;

/**
 * @brief The PSP stick byte for a host axis value: the one byte map every module uses.
 *
 * Symmetric rounding around 128: x in 1..32767 gives 128 + round(x * 127 / 32767) and -x
 * gives 256 minus that, so every value from -129 to 129 gives 128, +32767 gives 255 and
 * -32767 gives 1; -32768 alone gives 0. A value below -32768 reads as -32768 and one above
 * 32767 as 32767. x * 127 / 32767 is never n + 1/2 (254 * x is even, an odd multiple of
 * 32767 is odd), so the rounding needs no tie rule.
 */
static inline uint8_t nk_input_profile_axis_byte(int32_t val) {
    if (val <= -32768) return 0;
    if (val > 32767) val = 32767;
    const int32_t mag = val < 0 ? -val : val;
    const int32_t counts = (2 * mag * 127 + 32767) / (2 * 32767);
    return (uint8_t)(val < 0 ? 128 - counts : 128 + counts);
}

/**
 * @brief Transform raw host SDL axis value to PSP analog byte (0..255, centre 128).
 *
 * Mapping Formula:
 * 1. Inversion:
 *      if inverted:
 *          val = -raw_axis (clamped: -32768 becomes 32767)
 *      else:
 *          val = raw_axis
 *
 * 2. Inner Deadzone:
 *      if |val| <= deadzone_inner:
 *          return 128 (PSP neutral / center)
 *
 * 3. Outer Deadzone:
 *      if deadzone_outer > 0:
 *          outer_threshold = 32767 - deadzone_outer
 *          if val >= outer_threshold:
 *              val = 32767
 *          else if val <= -outer_threshold:
 *              val = -32768
 *
 * 4. PSP Byte Mapping:
 *      byte = nk_input_profile_axis_byte(val), symmetric rounding around 128 (below)
 *
 * In the default profile (deadzone_inner = 7849, deadzone_outer = 0, inverted = false),
 * this yields 128 for |raw| <= 7849 and nk_input_profile_axis_byte(raw) for |raw| > 7849.
 * The runtime's src/rt/gpu_sdl3vk/sdl3vk.c maps a gamepad through this function.
 */
uint8_t nk_input_profile_transform_axis(
    int16_t raw_axis,
    int16_t deadzone_inner,
    int16_t deadzone_outer,
    bool inverted
);

/**
 * @brief Transform raw host axis to PSP byte using resting center and measured extremes.
 */
uint8_t nk_input_profile_transform_axis_calibrated(
    int16_t raw_axis,
    int16_t deadzone_inner,
    int16_t deadzone_outer,
    bool inverted,
    int16_t rest,
    int16_t min_val,
    int16_t max_val
);

/**
 * @brief Test whether a raw trigger axis value satisfies the trigger threshold.
 *
 * Formula:
 *      pressed = (raw_trigger > trigger_threshold)
 *
 * With the default threshold of 8192 (matching sdl3vk.c), pulls > 8192 return true.
 */
bool nk_input_profile_eval_trigger(int16_t raw_trigger, int16_t trigger_threshold);

/**
 * @brief Test whether a raw trigger satisfies threshold calibrated against resting/extreme pull.
 */
bool nk_input_profile_eval_trigger_calibrated(
    int16_t raw_trigger,
    int16_t trigger_threshold,
    int16_t trigger_rest,
    int16_t trigger_extreme
);

/**
 * @brief Return standard PSP button bitmask for an enum button.
 */
uint32_t nk_psp_button_bitmask(NkPspButton btn);

/**
 * @brief String names for controls and actions.
 */
const char *nk_psp_button_name(NkPspButton btn);
NkPspButton nk_psp_button_from_name(const char *name);

/* "stick_up", "stick_down", "stick_left", "stick_right"; "unknown" otherwise. */
const char *nk_psp_stick_dir_name(NkPspStickDir dir);
/* Case-insensitive; (NkPspStickDir)-1 when `name` is not a stick direction. */
NkPspStickDir nk_psp_stick_dir_from_name(const char *name);

const char *nk_psp_axis_name(NkPspAxis axis);

const char *nk_host_button_name(NkHostGamepadButton btn);
NkHostGamepadButton nk_host_button_from_name(const char *name);

const char *nk_host_axis_name(NkHostGamepadAxis axis);
NkHostGamepadAxis nk_host_axis_from_name(const char *name);

const char *nk_nav_action_name(NkNavAction action);
NkNavAction nk_nav_action_from_name(const char *name);

/* Name of a bindable host key, or NULL when `key` is not one. */
const char *nk_host_key_name(int key);
/* A bindable host key in plain words, as people see it on the keyboard ("Enter",
   "Left Shift", "Up Arrow", "A") or the mouse ("Left Click", "Mouse 4"); "None" when
   `key` is not one. Truncates to buf_sz. */
void nk_host_key_words(int key, char *buf, size_t buf_sz);
/* Key code for a bindable host key name, or NK_HOST_KEY_NONE when unknown. */
int nk_host_key_from_name(const char *name);
/* True when `key` is one of the mouse buttons (NK_HOST_KEY_MOUSE_*). */
bool nk_host_key_is_mouse(int key);

/**
 * @brief Initialize profile to standard safe defaults matching current runtime.
 */
void nk_input_profile_init_default(NkInputProfile *profile);

/**
 * @brief Validate an input profile for range errors, duplicates, and conflicts.
 *
 * @param profile Profile to validate.
 * @param diag_buf Optional diagnostic message buffer.
 * @param diag_buf_sz Size of diag_buf.
 * @return NK_OK (0) if valid, or NK_ERROR_* (<0) on validation error.
 */
NkResult nk_input_profile_validate(
    const NkInputProfile *profile,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Strictly load an input profile from disk.
 *
 * Fails to safe defaults on unknown version, out-of-range value, duplicate or
 * conflicting binding, or malformed JSON. A future version is never downgraded.
 * A schema 1 file migrates to the current version; any invalid per-title entry
 * refuses the whole document, so a half-applied mapping is never reachable.
 */
NkResult nk_input_profile_load(
    NkInputProfile *out_profile,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Strictly parse an input profile from in-memory JSON text.
 */
NkResult nk_input_profile_parse_json(
    NkInputProfile *out_profile,
    const char *json_str,
    size_t json_len,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Save input profile to disk atomically (write to .tmp then rename).
 */
NkResult nk_input_profile_save(
    const NkInputProfile *profile,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Initialize a whole profile document to the global default mapping.
 */
void nk_input_profile_file_init_default(NkInputProfileFile *doc);

/**
 * @brief Strictly load a whole profile document, per-title map included.
 *
 * Any invalid global mapping or invalid per-title entry refuses the document:
 * the caller receives safe defaults and a diagnostic naming the offending entry,
 * never a partially applied mapping.
 */
NkResult nk_input_profile_file_load(
    NkInputProfileFile *doc,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Strictly parse a whole profile document from in-memory JSON text.
 */
NkResult nk_input_profile_file_parse_json(
    NkInputProfileFile *doc,
    const char *json_str,
    size_t json_len,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * The schema_version a save writes `doc` with (nk_input_profile_needs_schema: one mapping): NK_INPUT_PROFILE_SECOND_STICK_SCHEMA_VERSION when a
 * mapping uses the second stick (nk_input_profile_uses_second_stick), else
 * NK_INPUT_PROFILE_TOUCH_PAD_SCHEMA_VERSION when one turns the touch pad off, else
 * NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION.
 */
int nk_input_profile_file_needs_schema(const NkInputProfileFile *doc);
int nk_input_profile_needs_schema(const NkInputProfile *profile);

/**
 * @brief Save a whole profile document atomically (write to .tmp then rename).
 *
 * Every global mapping and per-title entry is validated first, so a refused
 * document never replaces the file already on disk.
 */
NkResult nk_input_profile_file_save(
    const NkInputProfileFile *doc,
    const char *file_path,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Index of the per-title entry for `disc_id`, or -1 when there is none.
 * Matching is case-insensitive on ASCII, like every other name lookup here.
 */
int nk_input_profile_file_find_title(const NkInputProfileFile *doc, const char *disc_id);

/**
 * @brief Effective mapping for `disc_id`: its own entry, else the global one.
 *
 * An entry that fails validation is reported through `diag_buf` and the global
 * mapping is returned instead, because a partially applied per-title mapping
 * would hand the guest buttons the screen does not show.
 */
const NkInputProfile *nk_input_profile_file_resolve(
    const NkInputProfileFile *doc,
    const char *disc_id,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Store `mapping` as the per-title entry for `disc_id`, creating it when
 * the disc has none. The mapping is validated first and a full document, an
 * unsafe disc ID or an invalid mapping is refused without touching the document.
 */
NkResult nk_input_profile_file_set_title(
    NkInputProfileFile *doc,
    const char *disc_id,
    const NkInputProfile *mapping,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Drop the per-title entry for `disc_id` so the disc uses the global map.
 * @return true when an entry was removed.
 */
bool nk_input_profile_file_remove_title(NkInputProfileFile *doc, const char *disc_id);

/**
 * @brief True when `disc_id` is safe to use as a per-title profile file name.
 *
 * Only ASCII letters, digits, '-', '_' and '.' are accepted, so a disc ID read
 * from an image can never traverse out of the profile directory.
 */
bool nk_input_profile_disc_id_safe(const char *disc_id);

/**
 * @brief Resolve the active input profile file path.
 *
 * Checks NK_INPUT_PROFILE and SR_INPUT_PROFILE environment variables.
 * If unset or empty, resolves <config_dir>/input_profile.json via nk_platform_get_path.
 *
 * @param out_path Buffer to receive resolved null-terminated path.
 * @param out_path_sz Capacity of out_path.
 * @return NK_OK (0) on success, or NK_ERROR_* (<0) on failure.
 */
NkResult nk_input_profile_resolve_path(char *out_path, size_t out_path_sz);

/**
 * @brief Check whether automated deterministic script input is active.
 *
 * When SR_PADSCRIPT is set and non-empty, scripted input takes precedence
 * and host input profiles must not override default input mappings.
 */
bool nk_input_profile_padscript_active(void);

/**
 * @brief Evaluate the 14 PSP digital buttons from host gamepad state.
 */
uint32_t nk_input_profile_eval_buttons(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT]
);

/**
 * @brief Evaluate PSP analog stick (lx, ly) from host gamepad state.
 */
void nk_input_profile_eval_analog(
    const NkInputProfile *profile,
    const int16_t host_axes[NK_HOST_AXIS_COUNT],
    uint8_t *out_lx,
    uint8_t *out_ly
);

/**
 * @brief Evaluate the PSP digital buttons held on the host keyboard.
 *
 * `key_down[k]` is true while host key code `k` is held; codes at or beyond
 * `key_count` read as released.
 */
uint32_t nk_input_profile_eval_keys(
    const NkInputProfile *profile,
    const bool *key_down,
    int key_count
);

/**
 * @brief PSP button bits bound to one host key, for a key-down event.
 *
 * Stick keys are not buttons: they never appear in the bits this returns, nor in
 * nk_input_profile_eval_keys.
 */
uint32_t nk_input_profile_key_buttons(const NkInputProfile *profile, int key);

/**
 * @brief The analog stick from the keyboard.
 *
 * For each axis, when exactly one of its two directions has a key held, that axis
 * goes to full deflection (up and left 0, down and right 255). With neither or both
 * held the axis keeps the value passed in, so a controller's stick still works.
 * `key_down`/`key_count` are as for nk_input_profile_eval_keys: codes at or beyond
 * `key_count` read as released.
 *
 * A NULL `lx` or `ly` is skipped. A NULL profile or `key_down`, or a `key_count`
 * of zero or less, changes nothing and returns false.
 *
 * @return true when a stick key moved an axis.
 */
bool nk_input_profile_eval_key_analog(
    const NkInputProfile *profile,
    const bool *key_down,
    int key_count,
    uint8_t *lx,
    uint8_t *ly
);

/**
 * @brief Clear the smoothing state, for a new run, a focus change or an overlay claim.
 */
void nk_aim_state_reset(NkAimState *state);

/**
 * @brief Turn one poll's mouse movement into the nub position.
 *
 * `dx` and `dy` are the host mouse counts since the last poll (right and down are
 * positive). With mouse aiming off, or with a NULL `cfg` or `state`, nothing changes and
 * the state is cleared. Otherwise each axis the mouse is moving takes the deflection
 * (centre 128, so 1..255) and the other keeps the value passed in. A NULL `lx` or `ly`
 * is skipped.
 *
 * @return true when the mouse moved an axis.
 */
bool nk_aim_apply(
    const NkAimConfig *cfg,
    NkAimState *state,
    int32_t dx,
    int32_t dy,
    uint8_t *lx,
    uint8_t *ly
);

/* Whether a direction of the second stick may press this PSP button: every one but HOME and
 * HOLD, which are the system's. */
bool nk_second_stick_can_press(NkPspButton btn);

/* True when a direction has a button. */
bool nk_second_stick_has_button(const NkSecondStick *second);

/* True when the mapping says anything about the second stick that is not the default, the
 * mouse's use of it included. nk_input_profile_clear_second_stick puts the defaults back. */
bool nk_input_profile_uses_second_stick(const NkInputProfile *profile);
void nk_input_profile_clear_second_stick(NkInputProfile *profile);

/* The host axes of the stick that does not drive the nub: the left one when either of the nub's
 * axes is on the right stick, else the right one. */
void nk_second_stick_axes(const NkInputProfile *profile, NkHostGamepadAxis *x, NkHostGamepadAxis *y);

/* Lets go of everything. Nothing presses again until the source was back in the middle: after a
 * focus loss or another controller, a stick still pushed is no new press. */
void nk_second_stick_state_reset(NkSecondStickState *state);

/**
 * @brief The PSP buttons one poll of the second stick holds.
 *
 * `x` and `y` are the source's travel, -32768 to 32767, right and down positive. `others` are
 * the PSP buttons every other input holds: a PSP's d-pad can't be pressed left and right, or up
 * and down, at once, so a d-pad direction whose opposite is held is left out here. With a NULL
 * `cfg` or `state` nothing is held.
 */
uint32_t nk_second_stick_buttons(
    const NkSecondStick *cfg,
    NkSecondStickState *state,
    int32_t x,
    int32_t y,
    uint32_t others
);

/**
 * @brief Evaluate player navigation actions from host gamepad state.
 */
uint32_t nk_input_profile_eval_navigation(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT]
);

/* -----------------------------------------------------------------------------
 * Overlay input gate (#1159)
 *
 * The in-game overlay claims host input while it has focus: the game then
 * reads every button released and the stick centred. When the claim ends,
 * every button still held and a stick still pushed away from the centre stay
 * hidden from the game until they are let go, so the press that closed the
 * overlay never reaches the game and no button sticks. A hidden button shows
 * again after a release, or after a press event the host saw once the claim
 * ended (only a released button can be pressed again).
 *
 * Buttons are PSP bits (NK_PSP_BTN_*_BIT). `pressed` is the button-down events
 * since the game last sampled, which a host keeps so a press and release
 * between two samples is not lost.
 * -------------------------------------------------------------------------- */

typedef struct {
    bool claimed;
    uint32_t hidden;       /* buttons held when the claim ended, hidden until let go */
    bool stick_hidden;     /* stick off centre when the claim ended, centred until it returns */
} NkInputGate;

void nk_input_gate_init(NkInputGate *gate);
void nk_input_gate_claim(NkInputGate *gate);
/* Ends the claim. `held`, `lx` and `ly` are the host state at that moment. */
void nk_input_gate_release(NkInputGate *gate, uint32_t held, uint8_t lx, uint8_t ly);
/* Filters one host sample in place: what the game may see of it. Any pointer
 * may be NULL; a NULL `held` skips the button update. */
void nk_input_gate_apply(NkInputGate *gate, uint32_t *held, uint32_t *pressed,
                         uint8_t *lx, uint8_t *ly);

/* ---- touch controls (#3444 stage 5, #360) ----------------------------------
 * Maps finger positions in the window's normalised coordinates, [0, 1] x [0, 1]
 * as SDL_EVENT_FINGER_* reports them, to PSP button bits and analog stick bytes
 * (0..255, centre 128) in a landscape layout: L and R in the top corners, the
 * D-pad and the stick on the left, the face buttons on the right, Select and
 * Start either side of the bottom middle.
 *
 * `shape` is the window's width divided by its height, and its height on the
 * glass. Positions are measured in window heights, so every zone keeps its shape
 * in pixels on any screen, and a drag of the same length moves the stick as far
 * along either axis. A window narrower than 4:3 gets a smaller pad, so that no
 * two zones overlap (#5951). The left-hand zones keep their distance from the left edge,
 * the right-hand ones from the right edge. An aspect that is not above 0 stands
 * for the PSP screen's, NK_TOUCH_DEFAULT_ASPECT.
 *
 * The first finger to go down in the stick zone, or beside it and clear of every
 * other zone, is the stick until it lifts, wherever it moves; another finger
 * there presses nothing. The stick is centred where that finger lands, and its
 * centre comes along when the finger goes past the rim, so the stick stays fully
 * pushed that way and a turn back acts at once (#5858). A finger lets go of a
 * button a little outside its edge; one that slides onto another button holds
 * that one instead. Up to
 * NK_TOUCH_MAX_FINGERS fingers are tracked at once, and a further finger is
 * ignored. A DOWN for a finger already down (its UP was lost) starts that
 * finger over. A finger whose UP never comes stays down until the next DOWN
 * with its id or the next nk_touch_controls_init; the caller clears every
 * finger with nk_touch_controls_init whenever the window stops getting the
 * touches, such as on a focus loss.
 * -------------------------------------------------------------------------- */

#define NK_TOUCH_MAX_FINGERS 10
#define NK_TOUCH_DEFAULT_ASPECT (480.0f / 272.0f)

typedef struct {
    float aspect;       /* width divided by height */
    float height_mm;    /* the height on the glass in millimetres, 0 when it is not known */
} NkTouchShape;

typedef struct {
    bool active;
    bool is_stick;
    int64_t finger_id;
    int zone;           /* the zone it holds (NkTouchZoneId), NK_TOUCH_ZONE_COUNT for none */
    uint32_t buttons;
    float cx, cy;       /* the stick finger: the stick's centre, in window heights */
    uint8_t lx, ly;     /* and the stick bytes */
} NkTouchFinger;

typedef struct {
    NkTouchFinger fingers[NK_TOUCH_MAX_FINGERS];
    const NkTouchLayout *layout;
} NkTouchControls;

void nk_touch_controls_init(NkTouchControls *tc);
/* True only for a fresh press on Pause. The host consumes that finger for the menu. */
bool nk_touch_controls_finger_down(NkTouchControls *tc, int64_t finger_id, float x, float y,
                                   NkTouchShape shape);
void nk_touch_controls_finger_motion(NkTouchControls *tc, int64_t finger_id, float x, float y,
                                     NkTouchShape shape);
void nk_touch_controls_finger_up(NkTouchControls *tc, int64_t finger_id);
void nk_touch_controls_sample(const NkTouchControls *tc, uint32_t *out_buttons,
                              uint8_t *out_lx, uint8_t *out_ly);
/* Whether a finger is the stick; then its centre, in window heights from the left and top edges. */
bool nk_touch_controls_stick_centre(const NkTouchControls *tc, float *cx, float *cy);

/* ---- the touch pad's zones (#4211) -------------------------------------------
 * Where each zone of the layout above lies. nk_touch_zones is the one table: the
 * mapping above presses what it says, and a painter draws what it says, so a
 * drawn zone and the place a finger presses it cannot drift apart. It is
 * defined here, inline, so the in-game UI draws from it without linking the
 * core.
 *
 * The pad lies in an area of the window (NkTouchArea, in any unit: the
 * presenter's is the window's pixels), the window less the strips along its
 * edges where a display cutout or the system's own gestures take the touches.
 * The layout is measured in one length, the pad's height: the area's height,
 * held between NK_TOUCH_PAD_MIN_MM and NK_TOUCH_PAD_MAX_MM on the glass when
 * the area says how large it is (#5859). The finger functions above take a finger in the
 * area's own normalised coordinates and the area's shape: nk_touch_area_point gives
 * them for a finger in the window's, so a finger in a strip outside the area
 * presses nothing.
 * -------------------------------------------------------------------------- */

typedef struct {
    float x, y, w, h;
    float per_mm;       /* the area's units in a millimetre of glass, 0 when it is not known */
} NkTouchArea;

/* The pad's height on the glass, in millimetres (#5859). A phone lies between the two, and its pad
 * is as high as its screen. A smaller screen's buttons stop shrinking, and a larger one's stop
 * growing: a face button is 8.4 to 10.8 mm across, the stick 15.7 to 20.2 mm. */
#define NK_TOUCH_PAD_MIN_MM 56.0f
#define NK_TOUCH_PAD_MAX_MM 72.0f
/* Select's and Start's middles are at most this far from the side edge, where a thumb gets to. */
#define NK_TOUCH_MENU_REACH_MM 62.0f
/* From this height on (600 dp, where Android's tablets begin) the middle of the top edge is out of
 * both thumbs' reach, and Pause sits beside L. */
#define NK_TOUCH_TABLET_MM 95.25f
/* What a screen's height can be; a density that gives anything else is not believed. */
#define NK_TOUCH_AREA_MIN_MM 30.0f
#define NK_TOUCH_AREA_MAX_MM 400.0f

/* Pixels in a millimetre at a display scale, where 1 is 160 pixels in an inch: Android's dp, and
 * what SDL gives there as the display's scale. 0, not known, for a scale no screen has. */
static inline float nk_touch_per_mm(float display_scale) {
    return display_scale >= 0.5f && display_scale <= 8.0f ? display_scale * 160.0f / 25.4f : 0.0f;
}

typedef struct {
    bool round;         /* a disc round (cx, cy) of radius r; else the rectangle x, y, w, h */
    uint32_t buttons;   /* what it presses: the D-pad all four directions, the stick and Pause none */
    float x, y, w, h;   /* its bounds; a disc's are its square */
    float cx, cy, r;    /* a disc's middle and radius */
    float dead_r;       /* the D-pad: the disc of this radius in its middle presses nothing */
    float slack;        /* how far past its edge a finger that holds it still does, always short of
                         * the next zone; the stick: how far past its rim a finger may land on it */
} NkTouchZone;

/* What the in-game UI draws the pad from (src/rt/gpu_sdl3vk/ace_ui.h): the area in the image's
 * pixels, the buttons fingers hold, the stick's bytes (128, 128 at rest), and while a finger is
 * the stick its centre in the image's pixels, where the stick is drawn then. */
typedef struct {
    NkTouchArea area;
    const NkTouchLayout *layout;
    uint32_t pressed;
    uint8_t lx, ly;
    bool stick_down;
    float stick_x, stick_y;
} NkTouchPadView;

static inline NkTouchZone nk_touch_zone_disc_(uint32_t buttons, float cx, float cy, float r,
                                              float u) {
    NkTouchZone z;
    z.round = true;
    z.buttons = buttons;
    z.cx = cx;
    z.cy = cy;
    z.r = r * u;
    z.x = cx - z.r;
    z.y = cy - z.r;
    z.w = 2.0f * z.r;
    z.h = 2.0f * z.r;
    z.dead_r = 0.0f;
    z.slack = 0.0f;
    return z;
}

static inline NkTouchZone nk_touch_zone_rect_(uint32_t buttons, float x, float y, float w,
                                              float h) {
    NkTouchZone z;
    z.round = false;
    z.buttons = buttons;
    z.x = x;
    z.y = y;
    z.w = w;
    z.h = h;
    z.cx = x + 0.5f * w;
    z.cy = y + 0.5f * h;
    z.r = 0.0f;
    z.dead_r = 0.0f;
    z.slack = 0.0f;
    return z;
}

/* The zones of a pad in `area`, in its unit. The layout in pad heights, u: L and R this wide from
 * their edge and this tall from the pad's top; the D-pad and the stick placed from the left edge,
 * the face buttons' diamond (each button its arm from the middle) from the right edge; Select and
 * Start from near the middle to far from it on either side. All but L, R and Pause are placed from
 * the pad's bottom edge. An area that is not above 0 high or wide gives the PSP screen's shape at
 * unit height. */
static inline void nk_touch_zones(const NkTouchArea *area, NkTouchZone out[NK_TOUCH_ZONE_COUNT]) {
    const float shoulder_w = 0.30f, shoulder_h = 0.18f;
    const float dpad_x = 0.26f, dpad_y = 0.55f, dpad_r = 0.12f, dpad_dead_r = 0.02f;
    const float stick_x = 0.26f, stick_y = 0.22f, stick_r = 0.14f;
    const float face_x = 0.26f, face_y = 0.44f, face_arm = 0.15f, face_r = 0.075f;
    const float menu_near = 0.04f, menu_far = 0.22f, menu_h = 0.16f;
    const float let_go = 0.03f, stick_land = 0.12f;
    /* The pad fits its area with a gap between any two zones: it is at most this much higher than
     * the area (the D-pad then comes up towards L), and the area at least this many pad heights
     * wide (Select would reach the stick). */
    const float squeeze = 0.90f, narrowest = 1.32f;
    NkTouchArea a = {0.0f, 0.0f, NK_TOUCH_DEFAULT_ASPECT, 1.0f, 0.0f};
    if (area && area->w > 0.0f && area->h > 0.0f) a = *area;
    const float mm = a.per_mm > 0.0f && a.h >= NK_TOUCH_AREA_MIN_MM * a.per_mm &&
                     a.h <= NK_TOUCH_AREA_MAX_MM * a.per_mm ? a.per_mm : 0.0f;
    float u = a.h;
    if (mm > 0.0f && u < NK_TOUCH_PAD_MIN_MM * mm) u = NK_TOUCH_PAD_MIN_MM * mm;
    if (mm > 0.0f && u > NK_TOUCH_PAD_MAX_MM * mm) u = NK_TOUCH_PAD_MAX_MM * mm;
    if (u > a.h / squeeze) u = a.h / squeeze;
    if (u > a.w / narrowest) u = a.w / narrowest;
    /* On a screen higher than the largest pad, the pad sits low, where the hands hold the device,
     * and a little up from the edge for the thumbs. On any other, L and R stay at the top edge. */
    const float spare = mm > 0.0f && a.h > NK_TOUCH_PAD_MAX_MM * mm ? a.h - u : 0.0f;
    const float lift = 0.2f * spare < 0.15f * u ? 0.2f * spare : 0.15f * u;
    const float left = a.x, right = a.x + a.w, middle = a.x + 0.5f * a.w;
    const float top = a.y + spare - lift, bottom = a.y + a.h - lift;
    const float face_cx = right - face_x * u, face_cy = bottom - face_y * u;
    out[NK_TOUCH_ZONE_L] = nk_touch_zone_rect_(NK_PSP_BTN_LTRIGGER_BIT, left, top, shoulder_w * u,
                                               shoulder_h * u);
    out[NK_TOUCH_ZONE_R] = nk_touch_zone_rect_(NK_PSP_BTN_RTRIGGER_BIT, right - shoulder_w * u,
                                               top, shoulder_w * u, shoulder_h * u);
    /* Pause sits between the shoulders, clear of both thumbs and the top edge; on a tablet beside
     * L, with room between them. */
    const float pause_x = mm > 0.0f && a.h >= NK_TOUCH_TABLET_MM * mm ? left + 0.515f * u : middle;
    out[NK_TOUCH_ZONE_PAUSE] = nk_touch_zone_disc_(0u, pause_x, top + 0.5f * shoulder_h * u, 0.065f, u);
    /* Select's and Start's middles, as far from the middle of the area, or nearer the thumbs. */
    const float menu_w = (menu_far - menu_near) * u;
    float menu_x = 0.5f * a.w - 0.5f * (menu_far + menu_near) * u;
    if (mm > 0.0f && menu_x > NK_TOUCH_MENU_REACH_MM * mm) menu_x = NK_TOUCH_MENU_REACH_MM * mm;
    out[NK_TOUCH_ZONE_SELECT] = nk_touch_zone_rect_(NK_PSP_BTN_SELECT_BIT,
                                                    left + menu_x - 0.5f * menu_w,
                                                    bottom - menu_h * u, menu_w, menu_h * u);
    out[NK_TOUCH_ZONE_START] = nk_touch_zone_rect_(NK_PSP_BTN_START_BIT,
                                                   right - menu_x - 0.5f * menu_w,
                                                   bottom - menu_h * u, menu_w, menu_h * u);
    out[NK_TOUCH_ZONE_TRIANGLE] = nk_touch_zone_disc_(NK_PSP_BTN_TRIANGLE_BIT, face_cx,
                                                      face_cy - face_arm * u, face_r, u);
    out[NK_TOUCH_ZONE_CROSS] = nk_touch_zone_disc_(NK_PSP_BTN_CROSS_BIT, face_cx,
                                                   face_cy + face_arm * u, face_r, u);
    out[NK_TOUCH_ZONE_SQUARE] = nk_touch_zone_disc_(NK_PSP_BTN_SQUARE_BIT, face_cx - face_arm * u,
                                                    face_cy, face_r, u);
    out[NK_TOUCH_ZONE_CIRCLE] = nk_touch_zone_disc_(NK_PSP_BTN_CIRCLE_BIT, face_cx + face_arm * u,
                                                    face_cy, face_r, u);
    out[NK_TOUCH_ZONE_DPAD] = nk_touch_zone_disc_(NK_PSP_BTN_UP_BIT | NK_PSP_BTN_DOWN_BIT |
                                                      NK_PSP_BTN_LEFT_BIT | NK_PSP_BTN_RIGHT_BIT,
                                                  left + dpad_x * u, bottom - dpad_y * u, dpad_r, u);
    out[NK_TOUCH_ZONE_DPAD].dead_r = dpad_dead_r * u;
    out[NK_TOUCH_ZONE_STICK] = nk_touch_zone_disc_(0u, left + stick_x * u, bottom - stick_y * u,
                                                   stick_r, u);
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; i++) out[i].slack = let_go * u;
    out[NK_TOUCH_ZONE_PAUSE].slack = 0.0f;   /* a press, never held */
    out[NK_TOUCH_ZONE_STICK].slack = stick_land * u;
}

/* Apply the same limits in the editor, the painter and the finger path. The largest
 * button is 0.45 pad heights wide. There is always room to the right of Pause. */
static inline void nk_touch_apply_layout_(const NkTouchArea *a, const NkTouchLayout *layout,
                                          NkTouchZone out[NK_TOUCH_ZONE_COUNT]) {
    if (!layout || !a || a->w <= 0 || a->h <= 0) return;
    const NkTouchZone *pause = &out[NK_TOUCH_ZONE_PAUSE];
    const float gap = pause->r * 0.2f;
    for (int i = 0; i < NK_TOUCH_ZONE_PAUSE; ++i) {
        const NkTouchButton b = layout->button[i];
        if (!b.size) continue;
        NkTouchZone *z = &out[i];
        const float scale = b.size * 0.01f;
        z->w *= scale;
        z->h *= scale;
        z->r *= scale;
        z->dead_r *= scale;
        z->slack *= scale;
        z->x = a->x + a->w * (b.x * 0.001f) - z->w * 0.5f;
        z->y = a->y + a->h * (b.y * 0.001f) - z->h * 0.5f;
        if (z->x < a->x) z->x = a->x;
        if (z->y < a->y) z->y = a->y;
        if (z->x + z->w > a->x + a->w) z->x = a->x + a->w - z->w;
        if (z->y + z->h > a->y + a->h) z->y = a->y + a->h - z->h;
        const float left = pause->x - gap - z->w, right = pause->x + pause->w + gap;
        if (z->x > left && z->x < right && z->y < pause->y + pause->h + gap &&
            z->y + z->h > pause->y - gap) {
            z->x = left >= a->x && z->x - left < right - z->x ? left : right;
        }
        z->cx = z->x + z->w * 0.5f;
        z->cy = z->y + z->h * 0.5f;
    }
}

static inline void nk_touch_layout_zones(const NkTouchArea *a, const NkTouchLayout *layout,
                                         NkTouchZone out[NK_TOUCH_ZONE_COUNT]) {
    nk_touch_zones(a, out);
    nk_touch_apply_layout_(a, layout, out);
}

/* Android Back exclusions, four pixel coordinates per zone. The default D-pad
 * rim is the furthest in of the old edge controls (0.14 pad heights). Measure
 * from the safe edge, then extend across the gesture strip to the window edge.
 * View.setSystemGestureExclusionRects waives the 200 dp height limit while
 * SDL keeps the navigation bar hidden in sticky immersive mode. */
enum { NK_TOUCH_EDGE_INTS = 4 * NK_TOUCH_ZONE_COUNT };
static inline int nk_touch_edges(const NkTouchArea *a, float w, float h,
                                 const NkTouchLayout layouts[2], int edges[NK_TOUCH_EDGE_INTS]) {
    if (a->w <= 0 || a->h <= 0) return 0;
    NkTouchZone zones[NK_TOUCH_ZONE_COUNT];
    nk_touch_zones(a, zones);
    const float left = zones[NK_TOUCH_ZONE_DPAD].x;
    const float right = a->x + a->w - (left - a->x);
    nk_touch_apply_layout_(a, &layouts[h > w], zones);
    int n = 0;
    for (int i = 0; i < NK_TOUCH_ZONE_COUNT; ++i) {
        const NkTouchZone z = zones[i];
        const float end = z.x + z.w, bottom = z.y + z.h;
        if (z.x > left && end < right) continue;
        /* Round the nonnegative bounds out to whole pixels. */
        edges[n++] = z.x <= left ? 0 : (int)z.x;
        edges[n++] = (int)z.y;
        edges[n++] = end >= right ? (int)w : (int)end + (end > (int)end);
        edges[n++] = (int)bottom + (bottom > (int)bottom);
    }
    return n;
}

/* A finger at (x, y) in the normalised coordinates of a window win_w x win_h (in the area's
 * unit), in the area's normalised coordinates, with the area's shape: what the finger
 * functions above take. A NULL or empty area is the whole window. */
static inline void nk_touch_area_point(const NkTouchArea *area, float win_w, float win_h,
                                       float x, float y, float *out_x, float *out_y,
                                       NkTouchShape *out_shape) {
    NkTouchArea a = {0.0f, 0.0f, win_w, win_h, 0.0f};
    out_shape->aspect = 0.0f;
    out_shape->height_mm = 0.0f;
    if (area && area->w > 0.0f && area->h > 0.0f) a = *area;
    if (a.w <= 0.0f || a.h <= 0.0f) {
        *out_x = x;
        *out_y = y;
        return;
    }
    *out_x = (x * win_w - a.x) / a.w;
    *out_y = (y * win_h - a.y) / a.h;
    out_shape->aspect = a.w / a.h;
    out_shape->height_mm = a.per_mm > 0.0f ? a.h / a.per_mm : 0.0f;
}

/* -----------------------------------------------------------------------------
 * Controllers SDL has no layout for (#2576)
 *
 * <config>/gamecontrollerdb.txt holds one mapping a line in the text format SDL documents for
 * SDL_AddGamepadMapping: "GUID,name,a:b0,...,platform:Windows,". The Controls page writes it, and
 * a person may put lines of their own in it, so it may hold anything. The launcher and the game
 * read it at start, and only when it exists: with no file, SDL's mapping functions are never
 * called. SDL itself is the caller's (nk_input_profile.c knows none).
 * -------------------------------------------------------------------------- */

#define NK_PAD_MAPPINGS_FILE "gamecontrollerdb.txt"
#define NK_PAD_MAPPINGS_MAX_BYTES (4L * 1024L * 1024L)
/* The longest line handed to SDL, with its end. A line of every button and axis is under 700. */
#define NK_PAD_MAPPING_LINE_MAX 2048
/* The refused lines the log names one by one; the rest are counted. */
#define NK_PAD_MAPPINGS_REFUSALS_NAMED 8

/* <config>/gamecontrollerdb.txt. */
NkResult nk_pad_mappings_path(char *out_path, size_t out_path_sz);

/* Gives one line to SDL (SDL_AddGamepadMapping): NULL when it took it, else why not. */
typedef const char *(*NkPadMappingAdd)(void *user, const char *line);

/* Reads the file and gives `add` each mapping for `platform` (SDL_GetPlatform's name) or for no
 * named platform, in the file's order. Blank lines, comments (#) and other platforms' lines are
 * passed over. `log` gets a line, after `log_prefix`, for each line refused here or by SDL, by its
 * number. The count taken; 0, with `add` never called and nothing logged, when there is no file;
 * -1 when the file is too large, no regular file or not readable, which is logged. */
int nk_pad_mappings_load(const char *path, const char *platform, NkPadMappingAdd add, void *user,
                         FILE *log, const char *log_prefix);

/* `text` with `line` in place of the first mapping of the same GUID for the same platform and
 * without any later one, or with `line` at its end. Every other byte stays: comments, other
 * controllers, other platforms and the file's own line ends. NULL when `line` has no GUID or name
 * or memory ran out; the caller frees it. */
char *nk_pad_mappings_replace(const char *text, size_t text_len, const char *line, size_t *out_len);

/* Writes `line` into the file as nk_pad_mappings_replace does. The new file takes the old one's
 * place only once it is whole on disk; a file that cannot be read stays as it is, and `diag_buf`
 * says why. */
NkResult nk_pad_mappings_save(const char *path, const char *line, char *diag_buf,
                              size_t diag_buf_sz);

/* Whether the file has a mapping of this GUID for `platform`: a controller set up here before. */
bool nk_pad_mappings_has(const char *path, const char *guid, const char *platform);

#ifdef __cplusplus
}
#endif

#endif /* NK_INPUT_PROFILE_H */
