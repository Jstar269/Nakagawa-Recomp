/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_UI_INPUT_H
#define NK_UI_INPUT_H

/* Unified input model, SDL translation entry points and prompt glyphs.

   This header holds three things that share the same logical-button vocabulary:
   1. the SDL-free input model (nk_ui_input.c): repeat timing, stick hysteresis,
      last-device tracking and NkUiEvent construction;
   2. the prompt glyphs (nk_ui_prompts.c): the label-to-glyph-set table, the
      geometry of the project-drawn prompt styles, and the embedded Kenney glyph
      images a host may use instead, drawn with the draw list;
   3. the SDL translation (nk_ui_sdl_input.c), declared here with forward
      declarations only so this header includes no SDL header. Without
      NK_UI_WITH_SDL3 the translation compiles to inert stubs and
      nk_ui_sdl_input_available() returns false.

   Time is always injected as seconds (double) so tests are deterministic. */

#include "nk_ui.h"
#include "nk_ui_draw.h"

/* ------------------------------------------------------------------ */
/* Repeat timing                                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint32_t initial_delay_ms;
    uint32_t slow_ms;
    uint32_t normal_ms;
    uint32_t fast_ms;
} NkUiRepeatConfig;

/* 400 ms before the first repeat, then 110, 70 or 45 ms for Slow, Normal or Fast. */
NkUiRepeatConfig nk_ui_repeat_config_default(void);
uint32_t nk_ui_repeat_interval_ms(const NkUiRepeatConfig *config, NkUiRepeatRate rate);

/* ------------------------------------------------------------------ */
/* Input model                                                          */
/* ------------------------------------------------------------------ */

/* Logical buttons every device maps onto. On a pad they are positions, whatever it prints on
   them: Confirm is SOUTH and Back is EAST, or the other way round with
   nk_ui_input_set_confirm_east; Options is WEST and Details is NORTH. */
typedef enum {
    NK_UI_BTN_UP = 0,
    NK_UI_BTN_DOWN,
    NK_UI_BTN_LEFT,
    NK_UI_BTN_RIGHT,
    NK_UI_BTN_CONFIRM,
    NK_UI_BTN_BACK,
    NK_UI_BTN_OPTIONS,
    NK_UI_BTN_DETAILS,
    NK_UI_BTN_TAB_PREV,
    NK_UI_BTN_TAB_NEXT,
    NK_UI_BTN_MENU,
    NK_UI_BTN_CYCLE_NEXT,
    NK_UI_BTN_CYCLE_PREV,
    NK_UI_BTN_PAGE_PREV,   /* Page Up, the pad's left trigger */
    NK_UI_BTN_PAGE_NEXT,   /* Page Down, the pad's right trigger */
    NK_UI_BTN_FIRST,       /* Home */
    NK_UI_BTN_LAST,        /* End */
    NK_UI_BTN_COUNT
} NkUiInputButton;

/* The keyboard and mouse share this device id; pads use their own nonzero id. */
#define NK_UI_DEVICE_KEYBOARD_MOUSE 0

/* Pads the input layer tracks as connected, for the prompt-glyph choice. */
#define NK_UI_INPUT_MAX_PADS 8

/* Devices that can hold one direction button at once: the keyboard and every
   tracked pad. */
#define NK_UI_INPUT_DIR_HOLDERS (NK_UI_INPUT_MAX_PADS + 1)

/* Large enough for one call: a device change plus the action, or a stick that
   releases one direction and presses another. */
#define NK_UI_INPUT_MAX_EVENTS 4

/* Stick thresholds: a direction engages at 0.5 and releases below 0.35. */
#define NK_UI_STICK_ENGAGE 0.5f
#define NK_UI_STICK_RELEASE 0.35f
/* The right stick scrolls past this much push: past the drift of a stick at rest. */
#define NK_UI_STICK_SCROLL_DEAD 0.2f

typedef struct {
    NkUiRepeatConfig config;
    NkUiRepeatRate rate;
    bool down[NK_UI_BTN_COUNT];
    int down_device[NK_UI_BTN_COUNT]; /* while down: the device that pressed it */
    /* Who holds each direction (UP, DOWN, LEFT, RIGHT): the devices whose key or
       D-pad button is down, and the stick. A direction is one logical hold: it
       presses when its first holder goes down and lets go after its last. */
    int dir_button_holders[4][NK_UI_INPUT_DIR_HOLDERS];
    size_t dir_button_holder_count[4];
    bool dir_stick_held[4];
    uint32_t dir_seq[4];       /* press order of the held directions */
    uint32_t seq;
    NkUiNavDir stick_dir;
    bool sticks_held;          /* nk_ui_input_hold_sticks */
    float scroll_push;         /* the right stick past its dead zone, and the pad holding it */
    int scroll_device;
    bool repeating;
    NkUiNavDir repeat_dir;
    double next_repeat_s;
    int repeat_device;
    NkUiPadFamily repeat_family;
    bool have_device;
    /* Set by the owner after nk_ui_input_init: this device has a controller built in (#5109),
       so with no input used yet and no pad reported the prompts name its buttons. */
    bool pad_first;
    int last_device;
    NkUiPadFamily last_family;
    bool have_pointer;
    float pointer_x;
    float pointer_y;
    bool pointer_down;
    /* The last press was a finger or a pen on the screen (nk_ui_input_touch). Touch shares
       the keyboard and mouse device; a key, a click, the wheel or a pad clears it. */
    bool touch;
    int pad_ids[NK_UI_INPUT_MAX_PADS];       /* connected pads, oldest first */
    NkUiPadFamily pad_families[NK_UI_INPUT_MAX_PADS];
    size_t pad_count;
    bool confirm_east;         /* a pad's east button confirms and its south one goes back */
} NkUiInput;

void nk_ui_input_init(NkUiInput *input);
void nk_ui_input_set_repeat_rate(NkUiInput *input, NkUiRepeatRate rate);
/* Releases everything held (focus loss, pad removed): no stale repeat survives. */
void nk_ui_input_reset(NkUiInput *input);
/* Which face button of a pad confirms in Nakagawa's own menus: south (false, the default) or
   east; the other one goes back (#2576). Keys, the system's Back and a remote's keys stay as
   they are. When the choice changes, a Confirm or Back held down is let go: a pad's button does
   the other job from now on, so the release still to come must not end, and a stuck press must
   not swallow, a press made after the change. Writes the NK_UI_EV_ACTIVATE release of a held
   Confirm. */
size_t nk_ui_input_set_confirm_east(NkUiInput *input, bool east, NkUiEvent *out, size_t cap);

/* Every function below writes at most `cap` events to `out` and returns the count.
   Presses carry down=true. Releases are reported only for NK_UI_EV_ACTIVATE (down=false),
   for pressed-state drawing; the other events are press-only. A press of a button that
   is already down (an OS key repeat) is ignored: repeats come from nk_ui_input_poll.
   A direction is held per device: a second device or the stick pressing a direction
   already held only notes that device, and the direction lets go after its last holder. */
size_t nk_ui_input_button(NkUiInput *input, NkUiInputButton button, bool down,
                          int device, NkUiPadFamily family, double now_s,
                          NkUiEvent *out, size_t cap);
/* Analog stick, x right and y down, each in [-1, 1]. Becomes up/down/left/right
   presses and releases with hysteresis. Drift below the engage threshold never
   counts as device activity. */
size_t nk_ui_input_stick(NkUiInput *input, float x, float y, int device,
                         NkUiPadFamily family, double now_s,
                         NkUiEvent *out, size_t cap);
/* While `hold` is true the page reads the sticks itself: they press no direction and start no
   scroll, but are still followed, so one let go meanwhile is known to be let go. A direction
   the stick held when the hold began ends there, and comes back only when the stick is pushed
   again. Buttons and keys work as always. */
void nk_ui_input_hold_sticks(NkUiInput *input, bool hold, double now_s);
/* The right stick's vertical axis, down positive, in [-1, 1]: emits NK_UI_EV_SCROLL when the
   push past NK_UI_STICK_SCROLL_DEAD changes, scaled so it starts from 0 there. The stick
   leaving its rest makes its pad the active input. While one pad holds it, another pad's
   stick is ignored. */
size_t nk_ui_input_scroll(NkUiInput *input, float y, int device, NkUiPadFamily family,
                          NkUiEvent *out, size_t cap);
/* Pointer position in LOGICAL UI pixels. A position change emits NK_UI_EV_POINTER; so
   does a button change. down is the current primary-button state, so a press is the
   event whose down is true while the previous event's was false. Hover never focuses. */
size_t nk_ui_input_pointer(NkUiInput *input, float x, float y, bool down,
                           NkUiEvent *out, size_t cap);
/* A finger press or release at x, y (logical px): the NK_UI_EV_POINTER a click
   makes, and touch becomes the active input (nk_ui_input_touch_active). */
size_t nk_ui_input_touch(NkUiInput *input, float x, float y, bool down,
                         NkUiEvent *out, size_t cap);
/* A pen uses touch prompts too, but can hover after release. */
size_t nk_ui_input_pen(NkUiInput *input, float x, float y, bool down,
                       NkUiEvent *out, size_t cap);
/* The system's Back (Android's back button or gesture): NK_UI_EV_BACK on the press, from
   the input that is active, which stays active, so Back after a tap keeps the touch
   prompts and Back after a pad press keeps the pad's. */
size_t nk_ui_input_system_back(NkUiInput *input, bool down, double now_s,
                               NkUiEvent *out, size_t cap);
/* A key or pad press the host answered itself, before the UI saw it (a shortcut, or a Back
   the host takes to leave a page): its device becomes the active input, as any press makes it,
   so touch ends. Emits NK_UI_EV_DEVICE when the active input changed, and no action. */
size_t nk_ui_input_host_press(NkUiInput *input, int device, NkUiPadFamily family,
                              NkUiEvent *out, size_t cap);
/* The pointer left the window: emits NK_UI_EV_POINTER_LEAVE once, until the pointer
   comes back with a position. */
size_t nk_ui_input_pointer_leave(NkUiInput *input, NkUiEvent *out, size_t cap);
/* One wheel notch at the pointer: dir is the scroll direction (UP, DOWN, LEFT or RIGHT). */
size_t nk_ui_input_wheel(NkUiInput *input, float x, float y, NkUiNavDir dir,
                         NkUiEvent *out, size_t cap);
size_t nk_ui_input_text(NkUiInput *input, uint32_t codepoint, NkUiEvent *out, size_t cap);
/* A device appeared (down=true) or went away (down=false) without any input. */
size_t nk_ui_input_device_change(NkUiInput *input, int device, NkUiPadFamily family,
                                 bool connected, NkUiEvent *out, size_t cap);
/* Repeat events that are due at now_s (NK_UI_EV_NAV with repeat=true). Call once per
   frame; a long stall coalesces instead of flooding. */
size_t nk_ui_input_poll(NkUiInput *input, double now_s, NkUiEvent *out, size_t cap);
/* The held direction repeats no more until it is pressed again: another page took the place
   of the one it was pressed on. */
void nk_ui_input_end_repeat(NkUiInput *input);
/* When the next repeat is due; false when nothing is held. */
bool nk_ui_input_next_wake(const NkUiInput *input, double *at_s);

NkUiPadFamily nk_ui_input_last_family(const NkUiInput *input);
int nk_ui_input_last_device(const NkUiInput *input);

/* The one glyph set the whole UI shows, from the active input device:
   - the device last used (a key, a click, the wheel, a pad button or stick);
     a pad that connects counts as used, so connecting one switches at once;
   - with no device used yet, or after the last-used pad disconnects: the most
     recently connected pad still present, else the keyboard and mouse (with
     pad_first, the letter buttons a handheld has built in).
   Pointer motion alone never switches, so a nudged mouse does not override a
   controller. Keyboard and mouse give NK_UI_PROMPT_KEYCAPS; a pad gives its
   family's set (nk_ui_prompt_style_for_family). */
NkUiPromptStyle nk_ui_input_prompt_style(const NkUiInput *input);
/* A touch was the last press, made where this model did not see it: the game had the input until
   the pause menu opened. No event. */
void nk_ui_input_touched_elsewhere(NkUiInput *input);
/* True while a touch was the last press: the prompt bar draws its actions as buttons to
   tap (NkUiPrefs.touch). nk_ui_input_prompt_style then gives NK_UI_PROMPT_KEYCAPS, the
   keyboard and mouse set the next key would use. */
bool nk_ui_input_touch_active(const NkUiInput *input);
/* True while at least one pad is connected. */
bool nk_ui_input_pad_connected(const NkUiInput *input);
/* The glyph set of the pad the user would pick up, for showing controller bindings
   while the keyboard is the active device (#1299): the last-used device's set when it
   was a pad, else the most recently connected pad's, else NK_UI_PROMPT_NEUTRAL. Never
   NK_UI_PROMPT_KEYCAPS. */
NkUiPromptStyle nk_ui_input_pad_prompt_style(const NkUiInput *input);
/* The family of the pad that set comes from, which the launcher's and the pause menu's
   Controls pages both name buttons for (#5091): never NK_UI_PAD_KEYBOARD. */
NkUiPadFamily nk_ui_input_pad_family(const NkUiInput *input);

/* Decodes one UTF-8 code point from *cursor (advancing it). Returns 0 at end of input;
   a malformed sequence yields U+FFFD and advances one byte. */
uint32_t nk_ui_utf8_next(const char **cursor, const char *end);

/* ------------------------------------------------------------------ */
/* Prompt glyphs                                                        */
/* ------------------------------------------------------------------ */

/* What a pad prints on its south button, in the project's own neutral vocabulary.
   The SDL layer converts SDL_GetGamepadButtonLabel(pad, SOUTH) into this. */
typedef enum {
    NK_UI_LABEL_UNKNOWN = 0,
    NK_UI_LABEL_A,
    NK_UI_LABEL_B,
    NK_UI_LABEL_X,
    NK_UI_LABEL_Y,
    NK_UI_LABEL_CROSS,
    NK_UI_LABEL_CIRCLE,
    NK_UI_LABEL_SQUARE,
    NK_UI_LABEL_TRIANGLE,
    NK_UI_LABEL_COUNT
} NkUiButtonLabel;

/* The label-to-glyph-set table: A on the south button means "letters, A south"; B on
   the south button means "letters, A east"; a cross means "shapes"; anything else,
   including unknown, gets the neutral position set. Pad names are never matched. */
NkUiPadFamily nk_ui_pad_family_for_south_label(NkUiButtonLabel label);
/* A family picks its default prompt style (the "Match input" behaviour). */
NkUiPromptStyle nk_ui_prompt_style_for_family(NkUiPadFamily family);

typedef enum {
    NK_UI_PROMPT_ACT_CONFIRM = 0,
    NK_UI_PROMPT_ACT_BACK,
    NK_UI_PROMPT_ACT_OPTIONS,
    NK_UI_PROMPT_ACT_DETAILS,
    NK_UI_PROMPT_ACT_TAB_PREV,
    NK_UI_PROMPT_ACT_TAB_NEXT,
    NK_UI_PROMPT_ACT_MENU,
    NK_UI_PROMPT_ACT_MOVE,   /* the D-pad cross, in every style */
    NK_UI_PROMPT_ACT_COUNT
} NkUiPromptAction;

/* The action whose glyph is the button that does `action` now: with confirm on the pad's east
   button (NkUiPrefs.confirm_east) CONFIRM and BACK change places, in every style but the
   keyboard's. */
NkUiPromptAction nk_ui_prompt_face(NkUiPromptStyle style, NkUiPromptAction action,
                                   bool confirm_east);

/* The text drawn inside the glyph (a letter or a key name), or NULL when the glyph is
   pure geometry. The strings are static. */
const char *nk_ui_prompt_text(NkUiPromptStyle style, NkUiPromptAction action);
/* Width of the glyph for a given height. Keycaps grow with their label. */
float nk_ui_prompt_width(NkUiPromptStyle style, NkUiPromptAction action, float height);
/* Width of the glyph with `label` drawn in place of its own text (NULL: the same as
   nk_ui_prompt_width). Keycaps grow with the label, and so do shoulder pills. */
float nk_ui_prompt_label_width(NkUiPromptStyle style, NkUiPromptAction action,
                               const char *label, float height);

typedef struct {
    NkUiPromptStyle style;
    NkUiPromptAction action;
    uint32_t fg_rgba;     /* active dot, label text, cross, menu bars; image tint */
    uint32_t dim_rgba;    /* inactive dots, keycap edge */
    uint32_t face_rgba;   /* letter circle, keycap face, pill */
    int font;             /* font index for the label text */
    const NkUiImage *image; /* when set, drawn tinted instead of the geometry */
    const char *label;    /* when set, drawn in place of nk_ui_prompt_text: a key's legend
                             on a keycap, a pad button's name on a pill (#1299) */
} NkUiPromptSpec;

/* The embedded Kenney glyph (nk_ui_assets.h name, "input-prompts/<file>.png")
   for a style and action, or NULL for NK_UI_PROMPT_NEUTRAL, which keeps its
   project-drawn dots. CONFIRM is the south button and BACK the east one, so a pad
   with A east shows B for CONFIRM; nk_ui_prompt_face gives the button to ask for. */
const char *nk_ui_prompt_asset_name(NkUiPromptStyle style, NkUiPromptAction action);

/* Every glyph image a host can hand nk_ui_set_prompt_images. */
typedef struct NkUiPromptImages {
    NkUiImage image[NK_UI_PROMPT_STYLE_COUNT][NK_UI_PROMPT_ACT_COUNT];
} NkUiPromptImages;

/* Decodes every embedded prompt glyph into *set. Returns how many decoded; a
   glyph that fails stays empty, and its prompt keeps the geometric form. */
size_t nk_ui_prompt_images_load(NkUiPromptImages *set);
void nk_ui_prompt_images_free(NkUiPromptImages *set);

/* Draws one glyph into the buffer, fitted into rect (logical UI pixels, whole-pixel
   rounded through density like every other primitive). An empty rect draws nothing
   and returns true. Returns false when the buffer could not grow, or for a call no
   frame can make: a NULL buffer or spec, a density that is not finite and positive,
   a rect that is not finite, or an action out of range. */
bool nk_ui_prompt_draw(NkUiDrawBuffer *buffer, const NkUiPromptSpec *spec,
                       NkUiRect rect, float density, uint32_t element_id);

/* ------------------------------------------------------------------ */
/* SDL translation                                                      */
/* ------------------------------------------------------------------ */

/* The launcher and pause menu share the same display label. Only a connected
   pad in use asks Windows for a model. Tests can restrict the list to virtual pads. */
struct SDL_Gamepad;
typedef bool (*NkUiPadAllowed)(uint32_t id);
void nk_ui_sdl_pad_name(struct SDL_Gamepad *gamepad, NkUiPadAllowed allowed,
                        bool *retry, char *out, size_t size);

union SDL_Event;

typedef struct {
    NkUiInput input;
    float event_scale;        /* window-event units to logical UI pixels */
    float event_origin_x;     /* where the UI starts in the window, in window-event units */
    float event_origin_y;
    float stick_x;            /* the left stick of stick_device */
    float stick_y;
    int stick_device;         /* the pad whose stick values these are; it owns a held direction */
    bool trigger_down[2];     /* left, right: pressed past the stick thresholds */
    int trigger_device[2];    /* the pad holding each trigger while trigger_down is set */
    bool finger_down;
    uint64_t touch_id;
    uint64_t finger_id;
    float wheel_acc_x;
    float wheel_acc_y;
} NkUiSdlInput;

/* True when the library was built against SDL3 (NK_UI_WITH_SDL3). */
bool nk_ui_sdl_input_available(void);
void nk_ui_sdl_input_init(NkUiSdlInput *state);
/* Multiplier from SDL mouse/wheel coordinates to logical UI pixels: the window pixel
   density divided by NkUiScale.density. Values that are not finite and positive reset to 1. */
void nk_ui_sdl_input_set_event_scale(NkUiSdlInput *state, float scale);
/* Where the UI's top-left corner is in the window, in SDL mouse/wheel coordinates (0, 0
   until set): a host that draws the UI inside the window's safe area (system bars, gesture
   areas, a display cutout) sets that area's corner, which is taken off every position
   before event_scale. Values that are not finite reset to 0. */
void nk_ui_sdl_input_set_event_origin(NkUiSdlInput *state, float x, float y);
/* Converts an SDL_GetGamepadButtonLabel value (an SDL_GamepadButtonLabel) to the
   project vocabulary. Unknown values give NK_UI_LABEL_UNKNOWN. */
NkUiButtonLabel nk_ui_sdl_button_label(int sdl_gamepad_button_label);
/* The face button whose job `sdl_button` (an SDL_GamepadButton) of the pad `which` does in the
   menus: SOUTH confirms and EAST goes back, so with confirm on the east button the two change
   places (nk_ui_input_set_confirm_east). Any other button is itself, and so are the two of a
   remote, which SDL reports as a pad with no sticks and no hat. For a host that answers a button
   before the UI sees it. */
int nk_ui_sdl_input_face(const NkUiSdlInput *state, uint32_t which, int sdl_button);
/* NkUiPrefs.confirm_east for the device in use: the choice, unless a remote is that device. */
bool nk_ui_sdl_input_confirm_east(const NkUiSdlInput *state);
/* Translates one SDL_Event. Returns the number of events written to out (zero for an
   event this layer does not use, an OS key repeat, or the fullscreen keys F11 and
   Alt+Enter, which stay with the host). Without SDL3 it always returns zero. */
size_t nk_ui_sdl_input_translate(NkUiSdlInput *state, const union SDL_Event *event,
                                 double now_s, NkUiEvent *out, size_t cap);
/* nk_ui_input_host_press for an SDL key or pad button press the host answers itself (#4629):
   a key down from the keyboard, a pad button down from its pad. A repeat, a release, the
   system's Back (SDL_SCANCODE_AC_BACK, which keeps the active input) and any other event
   write nothing. Without SDL3 it always returns zero. */
size_t nk_ui_sdl_input_host_press(NkUiSdlInput *state, const union SDL_Event *event,
                                  NkUiEvent *out, size_t cap);

#endif /* NK_UI_INPUT_H */
