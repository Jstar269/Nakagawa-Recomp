/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NAKAGAWA_INPUT_SETTINGS_H
#define NAKAGAWA_INPUT_SETTINGS_H

#include "nk_input_profile.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define INPUT_SETTINGS_CAPTURE_TIMEOUT_MS 5000
#define INPUT_SETTINGS_MAX_CONFLICTS 32

/**
 * Control items editable in the UI: the 14 digital PSP buttons, the analog stick
 * (its controller stick and calibration), and the stick's four keyboard keys (#1299).
 */
typedef enum {
    INPUT_CONTROL_BTN_SELECT = 0,
    INPUT_CONTROL_BTN_START,
    INPUT_CONTROL_BTN_UP,
    INPUT_CONTROL_BTN_RIGHT,
    INPUT_CONTROL_BTN_DOWN,
    INPUT_CONTROL_BTN_LEFT,
    INPUT_CONTROL_BTN_LTRIGGER,
    INPUT_CONTROL_BTN_RTRIGGER,
    INPUT_CONTROL_BTN_TRIANGLE,
    INPUT_CONTROL_BTN_CIRCLE,
    INPUT_CONTROL_BTN_CROSS,
    INPUT_CONTROL_BTN_SQUARE,
    INPUT_CONTROL_BTN_HOME,
    INPUT_CONTROL_BTN_HOLD,
    INPUT_CONTROL_DIGITAL_COUNT = 14,
    INPUT_CONTROL_ANALOG_STICK = 14,
    INPUT_CONTROL_STICK_UP = 15,   /* the stick's keyboard keys, NkPspStickDir order */
    INPUT_CONTROL_STICK_DOWN,
    INPUT_CONTROL_STICK_LEFT,
    INPUT_CONTROL_STICK_RIGHT,
    INPUT_CONTROL_TOTAL_COUNT = 19
} InputControlIndex;

/**
 * The device whose bindings the Controls page shows and edits (#1299).
 */
typedef enum {
    INPUT_DEVICE_CONTROLLER = 0,
    INPUT_DEVICE_KEYBOARD
} InputSettingsDevice;

/**
 * A detected duplicate binding conflict between two PSP controls.
 */
typedef struct {
    int control_a; /* InputControlIndex (0..13) */
    int control_b; /* InputControlIndex (0..13) */
    NkBindingSource source;
    char description[160];
} InputBindingConflict;

/**
 * Stages for guided analog calibration (#357).
 */
typedef enum {
    CALIBRATION_STAGE_INACTIVE = 0,
    CALIBRATION_STAGE_REST,      /* "Leave everything at rest" (sample resting values ~1 s) */
    CALIBRATION_STAGE_EXTREMES,  /* "Press each trigger fully / move stick in circles" (sample extremes) */
    CALIBRATION_STAGE_RESULT     /* Show result, let user accept or cancel */
} GuidedCalibrationStage;

/**
 * Guided calibration session state (#357).
 */
typedef struct {
    GuidedCalibrationStage stage;
    int elapsed_ms;
    int duration_ms; /* duration for rest sampling, default 1000 ms */

    /* Sampled resting values */
    int16_t sampled_rest_x;
    int16_t sampled_rest_y;
    int16_t sampled_rest_lt;
    int16_t sampled_rest_rt;
    int sample_count;
    int32_t rest_x_acc;
    int32_t rest_y_acc;
    int32_t rest_lt_acc;
    int32_t rest_rt_acc;

    /* Sampled extreme values */
    int16_t sampled_min_x;
    int16_t sampled_max_x;
    int16_t sampled_min_y;
    int16_t sampled_max_y;
    int16_t sampled_max_lt;
    int16_t sampled_max_rt;

    /* Computed candidate calibration ready to accept */
    int16_t result_rest_x;
    int16_t result_min_x;
    int16_t result_max_x;
    int16_t result_rest_y;
    int16_t result_min_y;
    int16_t result_max_y;
    int16_t result_trigger_rest;
    int16_t result_trigger_extreme;
} GuidedCalibrationState;

/* Whose names a pad's inputs are given, in the binding words and on a pill: the
 * pad's family, as its south button's label tells them apart. */
typedef enum {
    INPUT_PAD_NAMES_NEUTRAL = 0,
    INPUT_PAD_NAMES_A_SOUTH,    /* A on the south button */
    INPUT_PAD_NAMES_A_EAST,     /* A on the east button */
    INPUT_PAD_NAMES_SHAPES,     /* a cross on the south button */
    INPUT_PAD_NAMES_COUNT
} InputPadNames;

/**
 * Setting up a controller SDL has no layout for (#2576): the Controls page asks for each of its
 * buttons, triggers and sticks in turn, tells from the joystick's own numbered buttons, hats and
 * axes which one was used, and writes one mapping line (nk_pad_mappings_save).
 *
 * A step's input counts once it is let go, so a button that also moves an axis, or a trigger that
 * also presses a button, is told apart by everything it did. An axis is read against where it
 * rests: a trigger may rest at an end, and a stick may rest beside its middle.
 *
 * Once the bottom and the right button are answered, holding the bottom one for NK_PAD_HOLD_MS
 * skips a step and holding the right one cancels, so the controller alone can finish and leave it.
 */
#define INPUT_PAD_SETUP_MAX_AXES 32
#define INPUT_PAD_SETUP_MAX_BUTTONS 128
#define INPUT_PAD_SETUP_MAX_HATS 8
/* Nothing pressed for this long ends it: the controller may be out of reach. */
#define INPUT_PAD_SETUP_IDLE_MS 60000

typedef enum {
    INPUT_PAD_SETUP_OFF = 0,
    INPUT_PAD_SETUP_REST,       /* "leave it alone": where each axis rests */
    INPUT_PAD_SETUP_LISTEN,     /* waiting for the step's input */
    INPUT_PAD_SETUP_LET_GO,     /* something was used: waiting until it is let go */
    INPUT_PAD_SETUP_DONE,       /* every step is answered: the line can be written */
    INPUT_PAD_SETUP_TIMED_OUT
} InputPadSetupStage;

/* What the steps ask for, in order. The first two can't be skipped: without them the menus could
 * neither be used nor left with the controller. */
typedef enum {
    INPUT_PAD_STEP_SOUTH = 0,
    INPUT_PAD_STEP_EAST,
    INPUT_PAD_STEP_WEST,
    INPUT_PAD_STEP_NORTH,
    INPUT_PAD_STEP_DPAD_UP,
    INPUT_PAD_STEP_DPAD_DOWN,
    INPUT_PAD_STEP_DPAD_LEFT,
    INPUT_PAD_STEP_DPAD_RIGHT,
    INPUT_PAD_STEP_LEFT_SHOULDER,
    INPUT_PAD_STEP_RIGHT_SHOULDER,
    INPUT_PAD_STEP_LEFT_TRIGGER,
    INPUT_PAD_STEP_RIGHT_TRIGGER,
    INPUT_PAD_STEP_BACK,
    INPUT_PAD_STEP_START,
    INPUT_PAD_STEP_LEFT_X,          /* the left stick to the right */
    INPUT_PAD_STEP_LEFT_Y,          /* the left stick down */
    INPUT_PAD_STEP_RIGHT_X,
    INPUT_PAD_STEP_RIGHT_Y,
    INPUT_PAD_STEP_LEFT_STICK,      /* the left stick pressed in */
    INPUT_PAD_STEP_RIGHT_STICK,
    INPUT_PAD_STEP_GUIDE,
    INPUT_PAD_STEP_COUNT
} InputPadStep;

/* Why the last input was not taken. */
typedef enum {
    INPUT_PAD_SETUP_NOTE_NONE = 0,
    INPUT_PAD_SETUP_NOTE_TAKEN,     /* another step has it */
    INPUT_PAD_SETUP_NOTE_NO_STICK   /* a button, where a stick was asked for */
} InputPadSetupNote;

typedef enum {
    INPUT_PAD_SOURCE_NONE = 0,      /* skipped */
    INPUT_PAD_SOURCE_BUTTON,        /* bN */
    INPUT_PAD_SOURCE_HAT,           /* hN.bit */
    INPUT_PAD_SOURCE_AXIS,          /* aN: the whole axis */
    INPUT_PAD_SOURCE_AXIS_INVERTED, /* aN~ */
    INPUT_PAD_SOURCE_AXIS_PLUS,     /* +aN: from the middle up */
    INPUT_PAD_SOURCE_AXIS_MINUS     /* -aN: from the middle down */
} InputPadSourceKind;

typedef struct {
    InputPadSourceKind kind;
    int index;
    int hat_bit;                    /* 1 up, 2 right, 4 down, 8 left */
} InputPadSource;

typedef enum {
    INPUT_PAD_SETUP_OFFER_NONE = 0,
    INPUT_PAD_SETUP_OFFER_NEW,      /* a joystick with no known layout is connected */
    INPUT_PAD_SETUP_OFFER_AGAIN     /* the controller in use was set up here */
} InputPadSetupOffer;

typedef struct {
    InputPadSetupStage stage;
    int step;                       /* InputPadStep */
    int stage_ms;                   /* in this stage */
    int still_ms;                   /* since an axis last moved */
    int idle_ms;                    /* since the last input that was taken */
    int rest_tries;
    int axis_count, button_count, hat_count;
    int16_t axis[INPUT_PAD_SETUP_MAX_AXES];
    int16_t axis_rest[INPUT_PAD_SETUP_MAX_AXES];
    int16_t axis_low[INPUT_PAD_SETUP_MAX_AXES];     /* since the rest was read */
    int16_t axis_high[INPUT_PAD_SETUP_MAX_AXES];
    int16_t axis_still[INPUT_PAD_SETUP_MAX_AXES];   /* where it was when still_ms began */
    bool axis_restless[INPUT_PAD_SETUP_MAX_AXES];   /* never rests (a motion sensor): unused */
    bool button[INPUT_PAD_SETUP_MAX_BUTTONS];
    bool button_rest[INPUT_PAD_SETUP_MAX_BUTTONS];
    uint8_t hat[INPUT_PAD_SETUP_MAX_HATS];
    uint8_t hat_rest[INPUT_PAD_SETUP_MAX_HATS];
    int used_button;                /* the first one this step pressed, or -1 */
    int used_hat;                   /* the first hat this step moved, or -1, and to where */
    int used_hat_bit;
    int held_step;                  /* the button held down now, SOUTH to skip or EAST to cancel, or -1 */
    int held_ms;
    bool skipped;                   /* by holding: the next step listens once it is let go */
    bool known;                     /* SDL has a layout for it already: it works in the menus */
    InputPadSource source[INPUT_PAD_STEP_COUNT];
    InputPadSetupNote note;
    char guid[40];
    char name[64];
} InputPadSetup;

/**
 * In-memory controller settings editing state (SDL-free, unit-testable).
 *
 * `file` is the whole persisted profile document: the global mapping plus the
 * optional per-title entries (#520). `profile` is the mapping the user is
 * editing right now, which is either the global one (`editing_disc_id` empty) or
 * the per-title entry named by `editing_disc_id`. Editing a per-title mapping
 * therefore never touches the global one.
 */
typedef struct {
    NkInputProfileFile file;
    NkInputProfile profile;
    char profile_path[NK_MAX_PATH];
    char editing_disc_id[NK_MAX_DISC_ID_LEN];
    char load_diagnostic[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    char save_diagnostic[NK_INPUT_DIAGNOSTIC_MAX_LEN];
    bool loaded_from_file;
    bool has_load_diagnostic;
    bool has_save_diagnostic;
    /* The file at profile_path could not be read (has_load_diagnostic), so its mappings
     * are not in `file`: the first save into it moves it to "<file>.unreadable.bak"
     * instead of writing over it, and refuses when it cannot. */
    bool keep_unreadable;

    /* Conflict tracking */
    InputBindingConflict conflicts[INPUT_SETTINGS_MAX_CONFLICTS];
    int conflict_count;

    /* Capture state: a capture binds the device being edited */
    bool capturing;
    int capture_control; /* a control the device being edited can bind */
    int capture_elapsed_ms;
    int capture_timeout_ms;
    InputSettingsDevice device;
    /* What the last binding did, in plain words, or empty: an input taken from
     * another control (note_control, which now has the input this one had), or
     * why an input, or a game's own mapping, was refused (note_error). */
    char note[160];
    bool note_error;
    int note_control; /* the other control the last binding changed, or -1 */
    /* The mapping changed since it was last written: input_settings_save_if_dirty
     * writes it, so every change persists without a Save step (#1299). */
    bool dirty;
    /* The last write failed, so the file on disk is behind the mapping:
     * input_settings_flush writes it again (leaving the page, closing). */
    bool unsaved;
    /* Back was pressed once with the mapping unsaved: the page stayed to say so,
     * and the next Back leaves without saving. Any change or write clears it. */
    bool leave_unsaved;
    /* The Controls page shows the mouse aiming settings in place of the keyboard keys
     * (#1791): input_settings_open_aim to input_settings_close_aim. */
    bool aim_open;
    bool touch_open;
    /* It shows the second stick's buttons (#1791), opened from the controller buttons or, over
     * aim_open, from the mouse aiming settings. */
    bool second_stick_open;

    /* The connected pad's family, whose words the binding words and notes use
     * (input_settings_set_pad_names): neutral until the Controls page sets it. */
    InputPadNames pad_names;

    /* Guided calibration state (#357) */
    GuidedCalibrationState calib;
    /* Setting up a controller SDL has no layout for (#2576), and whether one is connected or
     * the controller in use was set up here and can be set up again. */
    InputPadSetup pad_setup;
    InputPadSetupOffer pad_setup_offer;
} InputSettingsState;

/**
 * @brief Initialize input settings state to safe defaults.
 */
void input_settings_init(InputSettingsState *state);

/**
 * @brief Load profile from disk.
 *
 * If custom_path is NULL or empty, resolves the standard profile path via nk_input_profile_resolve_path.
 * If file does not exist, resets to defaults and returns NK_OK.
 * If file is corrupt or invalid, resets to defaults, records diagnostic, and returns error code.
 */
NkResult input_settings_load(InputSettingsState *state, const char *custom_path);

/**
 * @brief Save profile to disk atomically (write to .tmp then rename).
 *
 * If custom_path is NULL or empty, uses state->profile_path. The mapping being
 * edited is written back into its slot first, so per-title entries survive a
 * save of the global mapping and vice versa.
 */
NkResult input_settings_save(InputSettingsState *state, const char *custom_path);

/**
 * @brief Choose which mapping is being edited: the global one, or a disc's own.
 *
 * disc_id NULL or empty selects the global mapping. A disc that has no entry yet
 * gets one seeded from the global mapping, so switching to a title always lands
 * on an editable copy rather than an empty state. Any in-flight capture or
 * calibration is cancelled, because it belonged to the previous scope.
 * @return false for an unusable disc ID or a full per-title table; the previous
 *         scope is kept in that case.
 */
bool input_settings_set_scope(InputSettingsState *state, const char *disc_id);

/* The page opens for the selected game: on its own mapping if it has one, otherwise on the
   global one, never on the game edited before (#5587). Creates no mapping. */
void input_settings_open_for_disc(InputSettingsState *state, const char *disc_id);

/**
 * @brief Switch between the global mapping and `disc_id`'s own mapping.
 *
 * Leaving a per-title scope for the global one drops that disc's entry, so a
 * disc the user put back on the global mapping really launches on it. Another
 * disc's mapping being edited is left as it is, and `disc_id`'s own opens.
 * @return true when the scope changed; false when the switch was refused, and then
 *         `note` says why: the per-title table is full, or the disc ID is unusable.
 */
bool input_settings_toggle_scope(InputSettingsState *state, const char *disc_id);

/* Shows the global mapping to look at or change, or from there `disc_id`'s own again. Unlike
   input_settings_toggle_scope it neither drops nor makes a mapping, so `disc_id` still launches
   on its own (#5648). False when there is no other mapping to show. */
bool input_settings_show_other_mapping(InputSettingsState *state, const char *disc_id);

/* Whether as many games have their own mapping as the document holds (NK_INPUT_MAX_PER_TITLE). */
bool input_settings_title_mappings_full(const InputSettingsState *state);

/* Drops the own mapping of `disc_id`, a game no longer in the library, so another game can
   have one. False when it has none, or when it is the mapping being edited. */
bool input_settings_drop_title_mapping(InputSettingsState *state, const char *disc_id);

/* Toggle the on-screen pad in the mapping being edited. */
void input_settings_toggle_touch_pad(InputSettingsState *state);

/**
 * @brief True when the state is editing a per-disc mapping rather than the
 * global one.
 */
bool input_settings_is_title_scope(const InputSettingsState *state);

/**
 * @brief True when the document already carries a per-disc mapping for
 * `disc_id`, which is what makes a launched disc use its own mapping.
 */
bool input_settings_has_title_mapping(const InputSettingsState *state, const char *disc_id);

/**
 * @brief Human-readable scope of the mapping being edited: "Global mapping" or
 * the disc ID of the per-title mapping.
 */
const char *input_settings_scope_label(const InputSettingsState *state);

/**
 * @brief Effective mapping for `disc_id` in the loaded document, without
 * changing which mapping is being edited.
 */
const NkInputProfile *input_settings_resolve_for_disc(
    const InputSettingsState *state,
    const char *disc_id,
    char *diag_buf,
    size_t diag_buf_sz
);

/* Whether the profile file on disk has a newer schema than the global mapping needs: another
 * mapping turns the touch pad off or uses the second stick, or an earlier player wrote every file
 * that way. False when the
 * file did not load, since its mapping is then not the one held here. */
bool input_settings_file_newer_than_mapping(const InputSettingsState *state);

/**
 * @brief Write the effective mapping for `disc_id` to
 * <config>/input_profiles/<disc_id>.json and report the path.
 *
 * This is the file the player hands the launched runtime as NK_INPUT_PROFILE,
 * so a per-title mapping reaches the child exactly like the global one does.
 * Atomic (temp file plus rename); an unsafe disc ID, an unwritable directory or
 * a refused mapping is an error with a diagnostic, never a partial file.
 */
NkResult input_settings_write_disc_profile(
    const InputSettingsState *state,
    const char *disc_id,
    char *out_path,
    size_t out_path_sz,
    char *diag_buf,
    size_t diag_buf_sz
);

/* For a game built before the second stick (#1791), which refuses a profile that uses it and
 * would start on the default keys and buttons: writes disc_id's mapping of the profile at
 * `profile_path`, without the second stick, to the file above. A mouse that presses its buttons is
 * off there: that game knows only a mouse that moves the PSP stick. NK_OK with `out_path` empty when
 * that mapping does not use it. Touches files only, so the launch worker may call it. */
NkResult input_settings_write_profile_without_second_stick(
    const char *profile_path,
    const char *disc_id,
    char *out_path,
    size_t out_path_sz,
    char *diag_buf,
    size_t diag_buf_sz
);

/**
 * @brief Reset profile and calibration to defaults.
 */
void input_settings_reset_to_defaults(InputSettingsState *state);

/* Returns the supplied name or a static label. Zero means an unavailable ID.
   An empty result lets the UI choose its localized fallback. */
const char *input_settings_controller_name(const char *name, uint16_t vendor, uint16_t product);

/* XInput's 045e:02ff names a family. Only one SDL pad and one Microsoft entry in
   the complete Windows list let us use the listed product for its label (#4312). */
bool input_settings_needs_pad_model(const char *name, uint16_t vendor, uint16_t product);
uint16_t input_settings_listed_product(uint16_t vendor, uint16_t product,
                                       const uint16_t *vendors, const uint16_t *products,
                                       size_t listed, size_t pads);

/**
 * @brief Get human-readable display name for a control index (InputControlIndex).
 */
const char *input_settings_control_name(int control_idx);

/**
 * @brief True for a control that has keyboard keys: a PSP button or one of the
 * stick's four directions.
 */
bool input_settings_control_has_keys(int control_idx);

/**
 * @brief True for a control the device being edited can bind: on the keyboard a
 * control with keys, on the controller a PSP button (the stick is chosen with
 * input_settings_set_stick).
 */
bool input_settings_control_bindable(const InputSettingsState *state, int control_idx);

/**
 * The most characters a default binding's words take, and any one input's: what the Controls
 * page's binding button shows whole (PLAYER_UI_CONTROLLER_BINDING_CHARS in player_ui_nk.h).
 * Two inputs the user binds to one control may be longer; the button then ends them with "...".
 */
#define INPUT_SETTINGS_BINDING_TEXT_MAX 20

/**
 * @brief Format current host binding for a control index into a human-readable string,
 * in the words of the pad family `state->pad_names` names.
 */
void input_settings_format_binding(const InputSettingsState *state, int control_idx, char *buf, size_t buf_sz);

/**
 * @brief Name pad inputs, in the binding words and the notes, the way pads of `names`
 * print them (#4987): Cross on a PlayStation-type pad, A on an Xbox-type one. A value
 * past the families is an unknown pad. A conflict already found is described again in
 * the new words.
 */
void input_settings_set_pad_names(InputSettingsState *state, InputPadNames names);

/**
 * @brief A pad button's name in the binding words' terms (#5091): the label the pad of
 * `state->pad_names` prints on it ("Cross", "LB", "Right paddle 1"), never its profile name.
 */
const char *input_settings_pad_button_name(const InputSettingsState *state, int button);

/**
 * @brief Start a "press a button to bind" capture for a control the device being
 * edited can bind (input_settings_control_bindable): a controller button, or a key.
 */
bool input_settings_start_capture(InputSettingsState *state, int control_idx);

/**
 * @brief Cancel an active capture without modifying bindings.
 */
void input_settings_cancel_capture(InputSettingsState *state);

/* A sentence for the Controls page's status line about a change that is no binding, until the
 * next change. */
void input_settings_set_note(InputSettingsState *state, const char *note);

/**
 * @brief Check if capture is currently active.
 */
bool input_settings_is_capturing(const InputSettingsState *state);

/**
 * @brief Get control index being captured, or -1 if not capturing.
 */
int input_settings_get_capture_control(const InputSettingsState *state);

/**
 * @brief Get remaining milliseconds before capture timeout.
 */
int input_settings_get_capture_remaining_ms(const InputSettingsState *state);

/**
 * @brief Advance capture timer. If capture_elapsed_ms >= capture_timeout_ms, cancels capture.
 * @return true if still capturing, false if not capturing or just timed out.
 */
bool input_settings_update_capture(InputSettingsState *state, int delta_ms);

/**
 * @brief Supply a binding source to the active capture, assigning it and ending capture.
 * @return true if successfully assigned, false if not capturing, capturing a key,
 *         or invalid source.
 */
bool input_settings_feed_capture_source(InputSettingsState *state, NkBindingSource source);

/**
 * @brief Make `source` a digital control's (0..13) controller binding.
 *
 * A source another PSP button already uses moves here, and that button takes
 * the one this control had in its place (none, when it had none): the mapping
 * never holds one input twice, so every change can be saved, and `note` names
 * the other button. A NK_BINDING_NONE source unbinds the control. The Guide
 * button is refused with a note: the window keeps it for the pause menu. One
 * an older mapping gave this control is dropped, never handed to the other.
 */
bool input_settings_assign_binding(InputSettingsState *state, int control_idx, NkBindingSource source);

/**
 * @brief Re-scan profile for duplicate host bindings and update conflict records.
 */
void input_settings_refresh_conflicts(InputSettingsState *state);

/**
 * @brief Check if any binding conflicts exist.
 */
bool input_settings_has_conflicts(const InputSettingsState *state);

/**
 * @brief Get total number of detected binding conflicts.
 */
int input_settings_get_conflict_count(const InputSettingsState *state);

/**
 * @brief Check if a specific control is involved in a conflict.
 */
bool input_settings_is_control_conflicted(const InputSettingsState *state, int control_idx);

/**
 * @brief Get first conflict description string in plain words, or empty string if none.
 */
const char *input_settings_get_conflict_summary(const InputSettingsState *state);

/**
 * @brief Choose the device whose bindings are shown and edited. Cancels a capture.
 */
void input_settings_set_device(InputSettingsState *state, InputSettingsDevice device);

/**
 * @brief Name of a bindable host key in plain words ("X", "Left Shift", "Enter"),
 * by its position on a US keyboard; "None" for NK_HOST_KEY_NONE or a key that
 * cannot be bound.
 */
void input_settings_format_key(int key, char *buf, size_t buf_sz);

/**
 * @brief Format a PSP control's keyboard keys: "Enter", "Space / X", "Shift" for both shift keys, or "None".
 */
void input_settings_format_key_binding(const InputSettingsState *state, int control_idx,
                                       char *buf, size_t buf_sz);

/* The prompt glyph beside a binding on the Controls page (#1299): the host input it
 * shows, as the kinds of glyph the UI draws, and the legend printed on a keycap or a
 * pill. Face buttons go by position, the way the prompt bar draws them. */
typedef enum {
    INPUT_GLYPH_NONE = 0,       /* unbound: no glyph */
    INPUT_GLYPH_FACE_SOUTH,
    INPUT_GLYPH_FACE_EAST,
    INPUT_GLYPH_FACE_WEST,
    INPUT_GLYPH_FACE_NORTH,
    INPUT_GLYPH_SHOULDER_LEFT,
    INPUT_GLYPH_SHOULDER_RIGHT,
    INPUT_GLYPH_PAD_START,      /* the pad's menu button */
    INPUT_GLYPH_DPAD,           /* one of the D-pad's directions */
    INPUT_GLYPH_PAD_LEGEND,     /* any other pad input: a pill with .legend */
    INPUT_GLYPH_ARROW_KEY,      /* one of the arrow keys */
    INPUT_GLYPH_KEY             /* any other key: a keycap with .legend */
} InputGlyphKind;

typedef struct {
    InputGlyphKind kind;
    char legend[8];             /* PAD_LEGEND and KEY: "LT", "SHIFT"; otherwise empty */
} InputBindingGlyph;

/**
 * @brief The glyph of a digital control's (0..13) keyboard key: its first key, or its
 * second when it has only that. A keycap carries the key's printed legend in caps
 * ("X", "SHIFT", "ENTER"), the same for a key's left and right or keypad copy.
 */
void input_settings_key_glyph(const InputSettingsState *state, int control_idx,
                              InputBindingGlyph *out);

/**
 * @brief The glyph of a digital control's (0..13) controller binding: its first
 * source, or its second when it has only that. A pad input with no glyph of its own
 * (a trigger, a stick, Back, Guide) gets a pill named the way `names` names it.
 */
void input_settings_pad_glyph(const InputSettingsState *state, int control_idx,
                              InputPadNames names, InputBindingGlyph *out);

/**
 * @brief Make `key` the keyboard key of a control with keys, keeping its second key.
 *
 * A key another control already uses moves here, and that control takes the key
 * this one had in its place (no key, when it had none), so one key never drives
 * two controls (the profile refuses that) and the change can always be saved;
 * `note` names the other control. A key that cannot be bound (Esc, the function
 * keys) is refused: the mapping is left as it was and `note` says why.
 */
bool input_settings_assign_key(InputSettingsState *state, int control_idx, int key);

/**
 * @brief Supply the pressed key (a USB HID usage, as SDL_Scancode) to an active
 * keyboard capture, ending it. Returns true when the key was assigned.
 */
bool input_settings_feed_capture_key(InputSettingsState *state, int key);

/**
 * @brief Reset the bindings of the device being edited to defaults, keeping the
 * other device's: the keyboard keys (buttons and stick) and the mouse aiming
 * settings, or the controller mapping, calibration and second stick.
 */
void input_settings_reset_device_to_defaults(InputSettingsState *state);

/**
 * @brief Drive the PSP stick with the controller's right stick (true) or its left
 * stick (false), both axes, keeping their calibration.
 */
void input_settings_set_stick(InputSettingsState *state, bool right);

/**
 * @brief True when the PSP stick follows the controller's right stick.
 */
bool input_settings_stick_is_right(const InputSettingsState *state);

/**
 * @brief Write the mapping when it changed since it was last written, unless a
 * capture or calibration is still running (it is written once that ends).
 *
 * The write is input_settings_save's; a failed write leaves save_diagnostic set
 * and is not retried until the next change. NK_OK when nothing needed writing.
 */
NkResult input_settings_save_if_dirty(InputSettingsState *state);

/**
 * @brief Write everything not yet on disk now: a change still waiting, or one whose
 * write failed. A capture or calibration still running is cancelled first: only a
 * finished binding is kept. Called when the Controls page closes and when the player
 * does, so no binding is lost to a quit that comes in the same moment.
 */
NkResult input_settings_flush(InputSettingsState *state);

/**
 * @brief Leaving the Controls page, whichever way: input_settings_flush, and whether to go.
 * @return false once when the write failed, so the page stays to say so; leaving again
 *         without a change goes without saving.
 */
bool input_settings_leave(InputSettingsState *state);

/**
 * @brief Adjust inner deadzone within validated bounds [0, 32766].
 * @param axis_idx NK_PSP_AXIS_ANALOG_X or NK_PSP_AXIS_ANALOG_Y, or -1 for both.
 * @param delta change in value (positive or negative).
 */
bool input_settings_adjust_deadzone(InputSettingsState *state, int axis_idx, int32_t delta);

/**
 * @brief Set inner deadzone directly, clamped to [0, 32766].
 */
bool input_settings_set_deadzone(InputSettingsState *state, int axis_idx, int32_t value);

/**
 * @brief Adjust trigger threshold within validated bounds [0, 32767].
 */
bool input_settings_adjust_trigger_threshold(InputSettingsState *state, int32_t delta);

/**
 * @brief Set trigger threshold directly, clamped to [0, 32767].
 */
bool input_settings_set_trigger_threshold(InputSettingsState *state, int32_t value);

/**
 * @brief Toggle axis inversion for NK_PSP_AXIS_ANALOG_X or NK_PSP_AXIS_ANALOG_Y.
 */
bool input_settings_toggle_axis_inversion(InputSettingsState *state, int axis_idx);

/**
 * @brief Mouse aiming (#1791): turn mouse movement into the analog nub on or off.
 */
bool input_settings_set_aim_mouse(InputSettingsState *state, bool enabled);

/**
 * @brief Change the aim sensitivity (percent), clamped to
 * [NK_AIM_SENSITIVITY_MIN, NK_AIM_SENSITIVITY_MAX]; `delta` may be negative.
 */
bool input_settings_adjust_aim_sensitivity(InputSettingsState *state, int32_t delta);

/**
 * @brief Flip the aim's horizontal or vertical direction (axis NK_PSP_AXIS_ANALOG_X or _Y).
 */
bool input_settings_toggle_aim_invert(InputSettingsState *state, int axis_idx);

/**
 * @brief Change the aim smoothing (percent of the last poll's movement kept), clamped to
 * [0, NK_AIM_SMOOTHING_MAX]; `delta` may be negative.
 */
bool input_settings_adjust_aim_smoothing(InputSettingsState *state, int32_t delta);

/* The Controls page's steps for the aim speed (percent): every 10 from 10 to 200, then every
 * 50 to NK_AIM_SENSITIVITY_MAX. */
#define INPUT_AIM_SPEED_FINE_STEP 10
#define INPUT_AIM_SPEED_COARSE_STEP 50
#define INPUT_AIM_SPEED_COARSE_FROM 200
/* and for the smoothing (percent): every 5 from 0 to NK_AIM_SMOOTHING_MAX. */
#define INPUT_AIM_SMOOTHING_STEP 5

/**
 * @brief Move the aim speed to the page's next step up (`direction` > 0) or down.
 *
 * A value between two steps, as a hand-edited profile may hold, moves to the nearest step
 * in that direction, so the steps never drift off their grid. Nothing changes at the top
 * step, at the lowest step, or going down from a value under the lowest step.
 *
 * @return true when the speed changed.
 */
bool input_settings_step_aim_sensitivity(InputSettingsState *state, int direction);

/**
 * @brief Move the aim smoothing to the page's next step up (`direction` > 0) or down, the
 * same way.
 *
 * @return true when the smoothing changed.
 */
bool input_settings_step_aim_smoothing(InputSettingsState *state, int direction);

/**
 * @brief Show the mouse aiming settings on the Controls page (#1791). A wait for a key
 * stops. Choosing a device and input_settings_flush (leaving the page) close them again.
 */
void input_settings_open_aim(InputSettingsState *state);

/**
 * @brief Return from the mouse aiming settings to the keyboard keys.
 */
void input_settings_close_aim(InputSettingsState *state);

/**
 * @brief True while the Controls page shows the mouse aiming settings.
 */
bool input_settings_aim_is_open(const InputSettingsState *state);

/* The second stick (#1791). True when one of its directions has a button. */
bool input_settings_second_stick_on(const InputSettingsState *state);

/* The next (`step` > 0) or previous button for a direction: none, the D-pad, then the rest,
 * round and round. HOME and HOLD are not offered. */
bool input_settings_step_second_stick_button(InputSettingsState *state, NkPspStickDir dir, int step);

/* The words of a direction's button, or NULL when it has none. */
const char *input_settings_second_stick_button(const InputSettingsState *state, NkPspStickDir dir);

/* The page's steps for the dead zone and for the point a direction presses at: 5% each, the
 * dead zone from 10%, so a stick that doesn't rest quite in the middle still lets go, and always
 * below the press point, which goes to 70% (NK_SECOND_STICK_THRESHOLD_MAX). False at an end. */
#define INPUT_SECOND_STICK_STEP_PERCENT 5
#define INPUT_SECOND_STICK_DEADZONE_MIN_PERCENT 10
#define INPUT_SECOND_STICK_THRESHOLD_MAX_PERCENT 70
bool input_settings_step_second_stick_deadzone(InputSettingsState *state, int step);
bool input_settings_step_second_stick_threshold(InputSettingsState *state, int step);

/* The mouse presses the second stick's buttons, or moves the PSP stick. With no button chosen
 * yet, the buttons open to choose them. */
void input_settings_toggle_aim_second_stick(InputSettingsState *state);

/* The second stick's buttons on the Controls page, over what they were opened from. */
void input_settings_open_second_stick(InputSettingsState *state);
void input_settings_close_second_stick(InputSettingsState *state);
bool input_settings_second_stick_is_open(const InputSettingsState *state);

/**
 * @brief Start guided calibration workflow for analog stick and triggers (#357).
 */
bool input_settings_start_calibration(InputSettingsState *state);

/**
 * @brief Cancel active guided calibration without modifying profile.
 */
void input_settings_cancel_calibration(InputSettingsState *state);

/**
 * @brief Check if guided calibration is currently active.
 */
bool input_settings_is_calibrating(const InputSettingsState *state);

/**
 * @brief True while the page reads the sticks itself: a control waits for its button or key, or
 * the calibration takes its samples. A stick then moves nothing on the page.
 */
bool input_settings_reads_sticks(const InputSettingsState *state);

/**
 * @brief The live value of the controller stick that drives the PSP stick.
 * @param psp_axis NK_PSP_AXIS_ANALOG_X or NK_PSP_AXIS_ANALOG_Y.
 */
int16_t input_settings_stick_value(const InputSettingsState *state, int psp_axis,
                                   const int16_t host_axes[NK_HOST_AXIS_COUNT]);

/**
 * @brief Get current stage of guided calibration.
 */
GuidedCalibrationStage input_settings_get_calibration_stage(const InputSettingsState *state);

/**
 * @brief Advance calibration timer and sample live host axes.
 * @param delta_ms Elapsed time in milliseconds.
 * @param host_axes Array of current host axis values.
 * @return true if still calibrating, false if inactive.
 */
bool input_settings_update_calibration(InputSettingsState *state, int delta_ms, const int16_t host_axes[NK_HOST_AXIS_COUNT]);

/**
 * @brief Finish extremes sampling stage and transition to result review stage.
 */
bool input_settings_finish_calibration_extremes(InputSettingsState *state);

/**
 * @brief Accept calibration results and apply them to the profile.
 */
bool input_settings_accept_calibration(InputSettingsState *state);

/* Starts setting up the joystick with this SDL GUID, name and number of inputs, which ends a
 * capture or a calibration. False without a GUID or with nothing to press. */
bool input_settings_pad_setup_start(InputSettingsState *state, const char *guid, const char *name,
                                    int axes, int buttons, int hats);
void input_settings_pad_setup_cancel(InputSettingsState *state);
/* While its page is up: from the start until it is cancelled, the result included. */
bool input_settings_pad_setup_active(const InputSettingsState *state);
/* The joystick's inputs as SDL reports them: at the start each axis's value, then every change. */
void input_settings_pad_setup_axis(InputSettingsState *state, int axis, int16_t value);
void input_settings_pad_setup_button(InputSettingsState *state, int button, bool down);
void input_settings_pad_setup_hat(InputSettingsState *state, int hat, uint8_t value);
/* Time passing, once a frame. */
void input_settings_pad_setup_tick(InputSettingsState *state, int delta_ms);
bool input_settings_pad_setup_can_skip(const InputSettingsState *state);
/* The controller has no such input: on to the next step. */
bool input_settings_pad_setup_skip(InputSettingsState *state);
/* Once every step is answered, the mapping line for SDL's platform name, in the format of
 * SDL_AddGamepadMapping. False before that, or when it does not fit. */
bool input_settings_pad_setup_line(const InputSettingsState *state, const char *platform,
                                   char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* NAKAGAWA_INPUT_SETTINGS_H */
