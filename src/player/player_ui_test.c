/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The UI regression tests' scripted-event harness (player_ui_test.h). It moved
 * here from main.c unchanged; only the UI-test player build compiles it. */

#include "player_ui_test.h"

#ifdef NK_PLAYER_UI_REGRESSION_TEST

#include "package_builder.h"
#include "player_host.h"
#include "nk_achievements.h"
#include "nk_ui_image.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

unsigned g_ui_test_package_status_thread_create_attempts;
const PlayerUiNk *g_ui_test_next_ui;
unsigned g_ui_test_fail_package_status_thread_create_on_attempts[
    UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURES];
unsigned g_ui_test_fail_package_status_thread_create_count;
static char s_ui_test_fail_package_status_thread_create_for[
    UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURE_TITLES][MAX_DISC_ID_LEN];
unsigned
    g_ui_test_fail_package_status_thread_create_for_counts[
        UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURE_TITLES];
static unsigned s_ui_test_fail_package_status_thread_create_for_count;
bool g_ui_test_waiting_for_package_failure;
char g_ui_test_wait_package_failure_disc[MAX_DISC_ID_LEN];
unsigned g_ui_test_wait_package_failure_target;

/* A search is an inspecting view with at least one selectable game already
   published. Scripts can cancel it without guessing a disk speed. */
#define UI_TEST_SEARCH_VISIBLE (UINT64_C(1) << 63)

/* A view's name is the one the frame record prints (player_ui_test_view_name),
   so every view a record can report can be waited for or asserted. */
static bool player_ui_test_parse_views(char *names, uint64_t *mask) {
    if (!names || !names[0] || !mask) return false;
    uint64_t parsed_mask = 0;
    char *name = names;
    while (name) {
        char *next = strchr(name, '|');
        if (next) *next++ = '\0';
        if (!name[0]) return false;
        if (!strcmp(name, "searching")) {
            parsed_mask |= UI_TEST_SEARCH_VISIBLE;
            name = next;
            continue;
        }
        bool found = false;
        for (int view = VIEW_LIBRARY; view <= VIEW_ONLINE_CHECK; view++) {
            if (strcmp(name, player_ui_test_view_name((PlayerView)view)) == 0) {
                if ((unsigned)view >= 64) return false;
                parsed_mask |= UINT64_C(1) << (unsigned)view;
                found = true;
                break;
            }
        }
        if (!found) return false;
        name = next;
    }
    *mask = parsed_mask;
    return parsed_mask != 0;
}

/* A scripted event's view mask: the low half in windowID, the high half in data1. */
static void player_ui_test_put_views(SDL_Event *event, uint64_t mask) {
    event->user.windowID = (Uint32)mask;
    event->user.data1 = (void *)(uintptr_t)(Uint32)(mask >> 32);
}

static uint64_t player_ui_test_get_views(const SDL_Event *event) {
    return (uint64_t)event->user.windowID |
           (uint64_t)(Uint32)(uintptr_t)event->user.data1 << 32;
}

static uint64_t player_ui_test_view_bit(PlayerView view) {
    return (unsigned)view < 64u ? UINT64_C(1) << (unsigned)view : 0u;
}

static uint64_t player_ui_test_visible_views(const PlayerApp *app) {
    uint64_t views = player_ui_test_view_bit(app->active_view);
    if (app->active_view == VIEW_INSPECTING && app->collection.phase == PLAYER_COLLECTION_LOOKING &&
        app->collection.found) views |= UI_TEST_SEARCH_VISIBLE;
    return views;
}

bool player_ui_test_parse_positive_u64(const char *text, uint64_t *value) {
    /* Digits only: strtoull alone would skip leading space and take a sign, so
       " -1" would wrap to 2^64-1 and "+5" read as 5. */
    if (!text || text[0] < '0' || text[0] > '9' || !value) return false;
    char *end = NULL;
    unsigned long long parsed = strtoull(text, &end, 10);
    if (end == text || !end || *end != '\0' || parsed == 0) return false;
    *value = (uint64_t)parsed;
    return true;
}

static bool player_ui_test_parse_package_status(
    const char *text, NkRuntimePackageStatus *out_status) {
    if (!text || !out_status) return false;
    if (strcmp(text, "OK") == 0) {
        *out_status = NK_RUNTIME_PACKAGE_OK;
    } else if (strcmp(text, "MISSING") == 0) {
        *out_status = NK_RUNTIME_PACKAGE_MISSING;
    } else if (strcmp(text, "INCOMPATIBLE") == 0) {
        *out_status = NK_RUNTIME_PACKAGE_INCOMPATIBLE;
    } else if (strcmp(text, "STALE") == 0) {
        *out_status = NK_RUNTIME_PACKAGE_STALE;
    } else if (strcmp(text, "UNKNOWN") == 0) {
        *out_status = NK_RUNTIME_PACKAGE_UNKNOWN;
    } else {
        return false;
    }
    return true;
}

/* The name each update phase has in the "update=" lines and WAIT_UPDATE steps. */
static bool s_ui_test_update_next;   /* NK_UI_TEST_UPDATE_NEXT_DIR answers from here on */

static const char *player_update_phase_name(PlayerUpdatePhase phase) {
    switch (phase) {
        case PLAYER_UPDATE_CHECKING: return "checking";
        case PLAYER_UPDATE_CURRENT: return "current";
        case PLAYER_UPDATE_AVAILABLE: return "available";
        case PLAYER_UPDATE_DOWNLOADING: return "downloading";
        case PLAYER_UPDATE_DOWNLOADED: return "downloaded";
        case PLAYER_UPDATE_INSTALLING: return "installing";
        case PLAYER_UPDATE_INSTALLED: return "installed";
        case PLAYER_UPDATE_FAILED: return "failed";
        case PLAYER_UPDATE_IDLE:
        default: return "idle";
    }
}

static bool player_ui_test_parse_update_phase(const char *text, PlayerUpdatePhase *out_phase) {
    for (int phase = PLAYER_UPDATE_IDLE; phase <= PLAYER_UPDATE_FAILED; ++phase) {
        if (strcmp(text, player_update_phase_name((PlayerUpdatePhase)phase)) == 0) {
            *out_phase = (PlayerUpdatePhase)phase;
            return true;
        }
    }
    return false;
}

bool player_ui_test_parse_fail_attempts(const char *text) {
    if (!text || !text[0]) return false;
    char copy[128];
    if (strlen(text) >= sizeof(copy)) return false;
    snprintf(copy, sizeof(copy), "%s", text);
    unsigned count = 0;
    char *item = copy;
    while (item) {
        char *next = strchr(item, ',');
        if (next) *next++ = '\0';
        uint64_t attempt = 0;
        if (!player_ui_test_parse_positive_u64(item, &attempt) ||
            attempt > UINT_MAX ||
            count >= UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURES) {
            return false;
        }
        g_ui_test_fail_package_status_thread_create_on_attempts[count++] =
            (unsigned)attempt;
        item = next;
    }
    g_ui_test_fail_package_status_thread_create_count = count;
    return count > 0;
}

bool player_ui_test_parse_fail_titles(const char *text) {
    if (!text || !text[0]) return false;
    char copy[512];
    if (strlen(text) >= sizeof(copy)) return false;
    snprintf(copy, sizeof(copy), "%s", text);
    unsigned count = 0;
    char *item = copy;
    while (item) {
        char *next = strchr(item, ',');
        if (next) *next++ = '\0';
        if (!item[0] || strlen(item) >= MAX_DISC_ID_LEN ||
            count >= UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURE_TITLES) {
            return false;
        }
        snprintf(s_ui_test_fail_package_status_thread_create_for[count++],
                 MAX_DISC_ID_LEN, "%.*s", MAX_DISC_ID_LEN - 1, item);
        item = next;
    }
    s_ui_test_fail_package_status_thread_create_for_count = count;
    return count > 0;
}

bool player_ui_test_fail_thread_create_for_game(
    const GameRecord *game) {
    if (!game) return false;
    for (unsigned i = 0;
         i < s_ui_test_fail_package_status_thread_create_for_count; i++) {
        if (strcmp(game->disc_id,
                   s_ui_test_fail_package_status_thread_create_for[i]) == 0) {
            return true;
        }
    }
    return false;
}

int player_ui_test_fail_title_index(const char *disc_id) {
    if (!disc_id) return -1;
    for (unsigned i = 0;
         i < s_ui_test_fail_package_status_thread_create_for_count; i++) {
        if (strcmp(disc_id,
                   s_ui_test_fail_package_status_thread_create_for[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* The scripted pointer position, so a scripted click lands where it moved. */
static float s_ui_test_mouse_x;
static float s_ui_test_mouse_y;
/* The token just parsed is a key or pad press that stays down (_HOLD, _REPEAT): no release follows. */
static bool s_ui_test_hold_key;

/* WAIT_MUSIC's state names, in PlayerUiMusicState order. */
static int player_ui_test_music_state(const char *name) {
    static const char *const names[] = {"off", "loading", "playing", "fading_out", "paused",
                                        "stopped", "missing", "damaged", "no_device"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(name, names[i]) == 0) return (int)i;
    }
    return -1;
}

/* PICK_FILE=<path>: the file the next host picker returns, and whether the script has
   reached it. PICK_FILES=<path>|<path>...: the files it returns when the user picked
   several, in that order (s_ui_test_pick then holds them one after another, each ended by
   a NUL). PICK_FAIL=<reason>: the picker could not open, with SDL's error set to <reason>
   (a count of -1). The main thread is the one that set the harness up. */
#define UI_TEST_PICK_MAX 8
static char s_ui_test_pick[1024];
static int s_ui_test_pick_count;
static bool s_ui_test_pick_pending;
/* PICK_HOLD: the next picker request stays open while the player goes on, as a host dialog does.
   PICK_HELD=<n>:<path>|<n>:<path>...: held request n (0 is the first) is answered with that path,
   or cancelled with an empty one, in the order given and before the player takes any of them.
   PICK_HELD_WITH_INPUT= does so in the frame of the input event after it, and
   PICK_HELD_AT_ONCE= answers from threads that run at the same time. */
typedef struct UiTestPickCall {
    SDL_DialogFileCallback callback;
    void *userdata;
    const char *path;      /* PICK_HELD's answer; the queued pick does not use it */
} UiTestPickCall;
#define UI_TEST_PICK_HELD_MAX 2
enum { UI_TEST_PICK_HELD_IN_ORDER, UI_TEST_PICK_HELD_INPUT, UI_TEST_PICK_HELD_AT_ONCE };
static UiTestPickCall s_ui_test_held_picks[UI_TEST_PICK_HELD_MAX];
static int s_ui_test_held_pick_count;
static bool s_ui_test_pick_hold;
static char s_ui_test_held_answers[1024];
static bool player_ui_test_answer_held_picks(bool at_once);
/* The picker on screen, from player_ui_test_open_picker until the script answers it. */
static UiTestPickCall s_ui_test_open_picker;
static bool s_ui_test_open_picker_is_disc;
/* CONTENT_RELEASE=<document>: the one to release, or empty for the hold on all of them. */
static char s_ui_test_release[64];
static SDL_AtomicInt s_ui_test_cheat_db_background;
static SDL_AtomicInt s_ui_test_ach_form;   /* sign-in form: +1 when it shows, +1 when it is left */
static SDL_ThreadID s_ui_test_main_thread;
/* ENHANCEMENT_ARRIVES=<disc ID>: the title whose declaration appears, and whether it has
   (a disc check held for it waits on that). */
static char s_ui_test_arrival_disc[MAX_DISC_ID_LEN];
static SDL_AtomicInt s_ui_test_enhancement_arrived;
/* Frames ended while a game starts (player_ui_test_slow_start). */
static SDL_AtomicInt s_ui_test_start_frames;
/* The library frames that showed a disc check running, which NK_UI_TEST_DISC_CHECK_HOLD_MS=shown
   waits for, and whether that wait ran out. */
static SDL_AtomicInt s_ui_test_disc_check_frames;
static SDL_AtomicInt s_ui_test_disc_check_unseen;
static SDL_AtomicInt s_ui_test_removal_released;
static SDL_AtomicInt s_ui_test_build_disc_released;
static SDL_AtomicInt s_ui_test_hold_released;

/* Whether the script still holds what started at `start`. */
static bool player_ui_test_hold_waits(uint64_t start) {
    if (SDL_GetAtomicInt(&s_ui_test_hold_released)) return false;
    if (SDL_GetTicks() - start < 20000u) return true;
    fprintf(stderr, "[PLAYER_UI_TEST] a hold ended after 20 s without RELEASE_HOLD\n");
    return false;
}

/* CLIPBOARD_HEX=<bytes in hex>: what the launcher's paste reads (#4542) in place of the
   system clipboard, so a run never reads or changes the clipboard of the person running
   it. The bytes are any at all (a ';', a line break, a cut-off UTF-8 character), and are
   never printed. Empty until a script sets it: then a paste finds no text. */
static char s_ui_test_clipboard[512];
static bool s_ui_test_clipboard_set;

/* player_ui_nk.c's clipboard in a UI regression run: an SDL_malloc'd copy the caller wipes
   and frees, as it does SDL_GetClipboardText's, or NULL while the script has set none. */
char *player_ui_test_clipboard_text(void);
char *player_ui_test_clipboard_text(void) {
    return s_ui_test_clipboard_set ? SDL_strdup(s_ui_test_clipboard) : NULL;
}

/* VIRTUAL_PAD=1 connects SDL's own virtual controller, which the launcher opens as it does a
   real one, and VIRTUAL_PAD=0 unplugs it. While it is connected the script's PAD_ steps are
   its own: its sticks and triggers really move, so the live input the Controls page reads is
   theirs too. */
static SDL_JoystickID s_ui_test_pad;

static bool player_ui_test_virtual_pad(bool connect) {
    if (!connect) {
        SDL_JoystickID id = s_ui_test_pad;
        s_ui_test_pad = 0;
        return id != 0 && SDL_DetachVirtualJoystick(id);
    }
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1u;
    desc.name = "UI test controller";
    /* The run's hidden window never has the focus SDL wants for a controller's input. */
    (void)SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (s_ui_test_pad == 0) s_ui_test_pad = SDL_AttachVirtualJoystick(&desc);
    return s_ui_test_pad != 0;
}

/* Makes a scripted pad event the virtual controller's, when one is connected. */
static void player_ui_test_from_virtual_pad(SDL_Event *event) {
    if (s_ui_test_pad == 0) return;
    if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || event->type == SDL_EVENT_GAMEPAD_BUTTON_UP) {
        event->gbutton.which = s_ui_test_pad;
    } else if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
        const bool trigger = event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
                             event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        event->gaxis.which = s_ui_test_pad;
        /* A trigger rests at its axis's lowest value. */
        (void)SDL_SetJoystickVirtualAxis(SDL_GetJoystickFromID(s_ui_test_pad), event->gaxis.axis,
                                         (Sint16)(trigger ? event->gaxis.value * 2 - 32768
                                                          : event->gaxis.value));
    }
}

static int player_ui_test_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A joystick SDL has no layout for (#2576): JOY_PLUG=1 plugs it in, JOY_PLUG=0 pulls it out,
   JOY_DOWN=<button>, JOY_UP=<button>, JOY_HAT=<value> and JOY_AXIS=<axis>:<value> move it.
   JOY_PLUG=2 plugs in one whose axis has moved each time SDL looks. Its
   shape is an old USB pad's: 6 axes, 12 buttons, a hat. False for a bad step. */
static void SDLCALL player_ui_test_joystick_trembles(void *userdata) {
    static Sint16 at;
    at = at == 0 ? 300 : 0;
    (void)SDL_SetJoystickVirtualAxis(*(SDL_Joystick **)userdata, 0, at);
}

static bool player_ui_test_joystick_step(const char *step) {
    static SDL_JoystickID id;
    static SDL_Joystick *joystick;
    int index = 0;
    int value = 0;
    if (strcmp(step, "PLUG=1") == 0 || strcmp(step, "PLUG=2") == 0) {
        SDL_VirtualJoystickDesc desc;
        if (joystick) return false;
        /* A headless test window never has the focus. */
        (void)SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_UNKNOWN;
        desc.vendor_id = 0x1234;
        desc.product_id = 0x5678;
        desc.naxes = 6;
        desc.nbuttons = 12;
        desc.nhats = 1;
        desc.name = "Player UI test joystick";
        if (strcmp(step, "PLUG=2") == 0) {
            desc.userdata = &joystick;
            desc.Update = player_ui_test_joystick_trembles;
        }
        id = SDL_AttachVirtualJoystick(&desc);
        joystick = id ? SDL_OpenJoystick(id) : NULL;
        return joystick != NULL;
    }
    if (!joystick) return false;
    if (strcmp(step, "PLUG=0") == 0) {
        SDL_CloseJoystick(joystick);
        joystick = NULL;
        return SDL_DetachVirtualJoystick(id);
    }
    if (sscanf(step, "DOWN=%d", &index) == 1) return SDL_SetJoystickVirtualButton(joystick, index, true);
    if (sscanf(step, "UP=%d", &index) == 1) return SDL_SetJoystickVirtualButton(joystick, index, false);
    if (sscanf(step, "HAT=%d", &value) == 1) return SDL_SetJoystickVirtualHat(joystick, 0, (Uint8)value);
    if (sscanf(step, "AXIS=%d:%d", &index, &value) == 2) {
        return SDL_SetJoystickVirtualAxis(joystick, index, (Sint16)value);
    }
    return false;
}

/* SDL virtual gamepads a script attaches (#4980, #4982), in slots 1 to UI_TEST_VPAD_SLOTS: a
   DualSense, an Xbox pad, a TV remote or an Xbox Elite pad, told apart by SDL by their USB IDs
   and, for the remote, by having no stick. NK_UI_TEST_VPADS=<kind>[,<kind>...] attaches some
   before the launcher chooses its pad, as pads connected when the player starts. In a UI-test
   run the player opens only a script's own devices, which are SDL's virtual ones (these,
   VIRTUAL_PAD's and JOY_PLUG's: player_ui_test_pad_allowed), so a real controller plugged into
   the PC never reaches a test. */
#define UI_TEST_VPAD_SLOTS 4
enum {
    UI_TEST_VPAD_ATTACH = 1,
    UI_TEST_VPAD_DETACH,
    UI_TEST_VPAD_DOWN,
    UI_TEST_VPAD_UP,
    UI_TEST_VPAD_AXIS
};
static const char *const k_ui_test_vpad_kinds[] = {"dualsense", "xbox", "remote", "elite", "xinput"};
static SDL_JoystickID s_ui_test_vpad_id[UI_TEST_VPAD_SLOTS + 1];
static SDL_Joystick *s_ui_test_vpad_joy[UI_TEST_VPAD_SLOTS + 1];
static bool s_ui_test_vpads_used;

bool player_ui_test_pad_allowed(SDL_JoystickID id) {
    return id != 0 && SDL_IsJoystickVirtual(id);
}

static int player_ui_test_vpad_kind(const char *name) {
    for (size_t i = 0; i < sizeof(k_ui_test_vpad_kinds) / sizeof(k_ui_test_vpad_kinds[0]); ++i) {
        if (strcmp(name, k_ui_test_vpad_kinds[i]) == 0) return (int)i;
    }
    return -1;
}

/* The pad actions of one VPAD_ step, run together before SDL's next event pump: so a press and
   a pad's arrival can be queued in the order a test needs (player_ui_test_run_vpad). */
#define UI_TEST_VPAD_STEP_OPS 4
typedef struct { int op; int slot; int arg; int value; } PlayerUiTestVpadOp;
static PlayerUiTestVpadOp s_ui_test_vpad_ops[UI_TEST_VPAD_STEP_OPS];
static int s_ui_test_vpad_op_count;

/* One action: <op>=<slot>, <op>=<slot>:<word> or AXIS=<slot>:<axis>:<value>, the slot one digit
   from 1 to UI_TEST_VPAD_SLOTS. */
static bool player_ui_test_parse_vpad_op(const char *spec, PlayerUiTestVpadOp *out) {
    static const struct { const char *name; int op; bool word; } ops[] = {
        {"ATTACH=", UI_TEST_VPAD_ATTACH, true}, {"DETACH=", UI_TEST_VPAD_DETACH, false},
        {"DOWN=", UI_TEST_VPAD_DOWN, true}, {"UP=", UI_TEST_VPAD_UP, true},
        {"AXIS=", UI_TEST_VPAD_AXIS, true},
    };
    memset(out, 0, sizeof(*out));
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); ++i) {
        size_t length = strlen(ops[i].name);
        const char *value = spec + length;
        if (strncmp(spec, ops[i].name, length) != 0) continue;
        if (value[0] < '1' || value[0] > '0' + UI_TEST_VPAD_SLOTS) return false;
        out->op = ops[i].op;
        out->slot = value[0] - '0';
        if (!ops[i].word) return value[1] == '\0';
        if (value[1] != ':') return false;
        if (ops[i].op == UI_TEST_VPAD_ATTACH) {
            out->arg = player_ui_test_vpad_kind(value + 2);
            return out->arg >= 0;
        }
        if (ops[i].op == UI_TEST_VPAD_AXIS) {
            /* SDL's own axis names (leftx, lefty, rightx, ...) and a value from -32768 to
               32767. */
            char axis[32];
            const char *colon = strchr(value + 2, ':');
            char *end = NULL;
            long level;
            if (colon == NULL || (size_t)(colon - (value + 2)) >= sizeof(axis)) return false;
            memcpy(axis, value + 2, (size_t)(colon - (value + 2)));
            axis[colon - (value + 2)] = '\0';
            out->arg = (int)SDL_GetGamepadAxisFromString(axis);
            level = strtol(colon + 1, &end, 10);
            out->value = (int)level;
            return out->arg != (int)SDL_GAMEPAD_AXIS_INVALID && end != colon + 1 && *end == '\0' &&
                   level >= -32768 && level <= 32767;
        }
        /* SDL's own button names: a (south), b, x, y, start, dpup and the rest. */
        out->arg = (int)SDL_GetGamepadButtonFromString(value + 2);
        return out->arg != (int)SDL_GAMEPAD_BUTTON_INVALID;
    }
    return false;
}

/* VPAD_<action>[+<action>...]: up to UI_TEST_VPAD_STEP_OPS actions in one step. */
static int player_ui_test_parse_vpad(char *spec, SDL_Event *event) {
    int count = 0;
    for (char *action = spec; action != NULL; ++count) {
        char *next = strchr(action, '+');
        if (next != NULL) *next++ = '\0';
        if (count == UI_TEST_VPAD_STEP_OPS ||
            !player_ui_test_parse_vpad_op(action, &s_ui_test_vpad_ops[count])) return -1;
        action = next;
    }
    s_ui_test_vpad_op_count = count;
    event->type = SDL_EVENT_USER;
    event->user.code = PLAYER_UI_TEST_ACTION_VPAD;
    return 1;
}

static bool player_ui_test_vpad_attach(int slot, int kind) {
    static const struct { const char *name; Uint16 vendor; Uint16 product; bool stick; } pads[] = {
        {"Nakagawa test DualSense", 0x054c, 0x0ce6, true},
        {"Nakagawa test Xbox pad", 0x045e, 0x0b12, true},
        {"Nakagawa test remote", 0x0000, 0x0000, false},
        /* SDL's family name for an Elite Series 2 on Bluetooth LE (#4481). */
        {"Xbox Elite Wireless Controller", 0x045e, 0x0b22, true},
        {"Xbox One Controller", 0x045e, 0x02ff, true},
    };
    SDL_VirtualJoystickDesc desc;
    if (s_ui_test_vpad_id[slot] != 0 || kind < 0 || kind >= (int)(sizeof(pads) / sizeof(pads[0])))
        return false;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = pads[kind].vendor;
    desc.product_id = pads[kind].product;
    desc.naxes = pads[kind].stick ? SDL_GAMEPAD_AXIS_COUNT : 0;
    desc.axis_mask = pads[kind].stick ? (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u : 0u;
    /* Physical button i is SDL_GamepadButton i under this mask. */
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1u;
    desc.name = pads[kind].name;
    /* SDL drops joystick input while no window of the app has focus, and a headless test
       window never has it: the test's pads play as they would in a focused window. */
    if (!s_ui_test_vpads_used) SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    s_ui_test_vpads_used = true;
    s_ui_test_vpad_id[slot] = SDL_AttachVirtualJoystick(&desc);
    if (s_ui_test_vpad_id[slot] == 0) return false;
    s_ui_test_vpad_joy[slot] = SDL_OpenJoystick(s_ui_test_vpad_id[slot]);
    return s_ui_test_vpad_joy[slot] != NULL;
}

/* The pads as the launcher sees them, each time that changes: which slots it has open, the
   controller Settings names (spaces as underscores), and the prompt glyphs it draws. */
static void player_ui_test_report_pads(int frame_number, const PlayerApp *app) {
    static const char *const styles[NK_UI_PROMPT_STYLE_COUNT] = {
        "neutral", "letters_a_south", "letters_a_east", "keycaps", "shapes"};
    static char last[256];
    char line[sizeof(last)];
    char open[UI_TEST_VPAD_SLOTS + 2];
    char name[sizeof(app->settings.controller_name)];
    size_t used = 0;
    int style = g_ui_test_next_ui != NULL ? player_ui_nk_test_prompt_style(g_ui_test_next_ui) : -1;
    if (!s_ui_test_vpads_used) return;
    for (int slot = 1; slot <= UI_TEST_VPAD_SLOTS; ++slot) {
        if (s_ui_test_vpad_id[slot] != 0 && SDL_GetGamepadFromID(s_ui_test_vpad_id[slot]) != NULL)
            open[used++] = (char)('0' + slot);
    }
    if (used == 0) open[used++] = '-';
    open[used] = '\0';
    snprintf(name, sizeof(name), "%s",
             app->settings.controller_name[0] ? app->settings.controller_name : "none");
    for (char *c = name; *c; ++c) {
        if (*c == ' ') *c = '_';
    }
    snprintf(line, sizeof(line), "open=%s connected=%d controller=%s prompts=%s", open,
             app->settings.controller_connected ? 1 : 0, name,
             style >= 0 && style < NK_UI_PROMPT_STYLE_COUNT ? styles[style] : "none");
    if (strcmp(line, last) != 0) {
        memcpy(last, line, strlen(line) + 1u);
        printf("[PLAYER_UI_TEST] pads frame=%d %s\n", frame_number, line);
    }
}

/* One VPAD_ step's actions, in order. A button set down here reaches the launcher at SDL's next
   event pump, as a press does: a press and its release are separate steps so the press is not
   lost between them. */
static bool player_ui_test_run_vpad(void) {
    for (int i = 0; i < s_ui_test_vpad_op_count; ++i) {
        const PlayerUiTestVpadOp *step = &s_ui_test_vpad_ops[i];
        bool ok = true;
        switch (step->op) {
        case UI_TEST_VPAD_ATTACH:
            ok = player_ui_test_vpad_attach(step->slot, step->arg);
            break;
        case UI_TEST_VPAD_DETACH:
            ok = s_ui_test_vpad_id[step->slot] != 0;
            if (s_ui_test_vpad_joy[step->slot] != NULL) SDL_CloseJoystick(s_ui_test_vpad_joy[step->slot]);
            if (ok) ok = SDL_DetachVirtualJoystick(s_ui_test_vpad_id[step->slot]);
            s_ui_test_vpad_joy[step->slot] = NULL;
            s_ui_test_vpad_id[step->slot] = 0;
            break;
        case UI_TEST_VPAD_DOWN:
        case UI_TEST_VPAD_UP:
            ok = s_ui_test_vpad_joy[step->slot] != NULL &&
                 SDL_SetJoystickVirtualButton(s_ui_test_vpad_joy[step->slot], step->arg,
                                              step->op == UI_TEST_VPAD_DOWN);
            break;
        case UI_TEST_VPAD_AXIS:
            ok = s_ui_test_vpad_joy[step->slot] != NULL &&
                 SDL_SetJoystickVirtualAxis(s_ui_test_vpad_joy[step->slot], step->arg,
                                            (Sint16)step->value);
            break;
        default:
            ok = false;
            break;
        }
        if (!ok) {
            fprintf(stderr, "[PLAYER_UI_TEST] vpad action %d slot %d failed: %s\n", step->op,
                    step->slot, SDL_GetError());
            return false;
        }
    }
    return true;
}

void player_ui_test_attach_start_pads(const PlayerUiTest *t) {
    char kinds[64];
    const char *list = getenv("NK_UI_TEST_VPADS");
    int slot = 1;
    if (!t->mode || list == NULL || strlen(list) >= sizeof(kinds)) return;
    memcpy(kinds, list, strlen(list) + 1u);
    for (char *kind = strtok(kinds, ","); kind != NULL && slot <= UI_TEST_VPAD_SLOTS;
         kind = strtok(NULL, ","), ++slot) {
        if (!player_ui_test_vpad_attach(slot, player_ui_test_vpad_kind(kind)))
            fprintf(stderr, "[PLAYER_UI_TEST] start pad %s in slot %d failed: %s\n", kind, slot,
                    SDL_GetError());
    }
}

int player_ui_test_next_event(const char *script, size_t *cursor,
                                    SDL_Event *event) {
    if (!script || !cursor || !event) return -1;
    size_t length = strlen(script);
    while (*cursor < length && script[*cursor] == ';') (*cursor)++;
    if (*cursor >= length) return 0;

    size_t start = *cursor;
    while (*cursor < length && script[*cursor] != ';') (*cursor)++;
    size_t token_length = *cursor - start;
    if (token_length == 0 || token_length >= 1024) return -1;
    char token[1024];
    memcpy(token, script + start, token_length);
    token[token_length] = '\0';
    memset(event, 0, sizeof(*event));
    s_ui_test_hold_key = false;

    if (strcmp(token, "QUIT") == 0) {
        event->type = SDL_EVENT_QUIT;
        return 1;
    }
    if (strcmp(token, "CLOSE") == 0) {
        event->type = SDL_EVENT_WINDOW_CLOSE_REQUESTED;
        return 1;
    }
    if (strcmp(token, "RELEASE_REMOVAL") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_RELEASE_REMOVAL;
        return 1;
    }
    if (strcmp(token, "RELEASE_BUILD_DISC") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_RELEASE_BUILD_DISC;
        return 1;
    }
    if (strcmp(token, "RELEASE_HOLD") == 0) {   /* player_ui_test_hold_worker */
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_RELEASE_HOLD;
        return 1;
    }
    /* WAIT_MS=<ms>: at least that long, and until the launcher's own work has caught up
       (player_ui_test_wait_ms_late). WAIT_ONLY_MS=<ms>: that long and no longer. It is for a step
       that must come while such work runs, or before something that time ends. */
    const bool only_time = strncmp(token, "WAIT_ONLY_MS=", 13) == 0;
    if (only_time || strncmp(token, "WAIT_MS=", 8) == 0) {
        uint64_t duration = 0;
        if (!player_ui_test_parse_positive_u64(token + (only_time ? 13 : 8), &duration) ||
            duration > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_MS;
        event->user.windowID = (Uint32)duration;
        event->user.timestamp = only_time;
        return 1;
    }
    if (strncmp(token, "JOY_", 4) == 0) {
        /* SDL reports the change at its next pump: the step ends after it. */
        if (!player_ui_test_joystick_step(token + 4)) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_MS;
        event->user.windowID = 60u;
        return 1;
    }
    /* WAIT_LAID_OUT=<timeout ms>: until a frame drawn after this step leaves the
       next UI's focus graph laid out, so a move or Tab that follows runs in its
       own frame instead of waiting one with the input after it. Work on the saves
       ends first: a script that ends during it cancels it. */
    if (strncmp(token, "WAIT_LAID_OUT=", 14) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 14, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_LAID_OUT;
        event->user.timestamp = timeout;
        return 1;
    }
    /* WAIT_READY=<timeout ms>: until a frame drawn after this step is laid out and every
       NK_UI_BUTTON_FINAL button it drew takes a press begun now. On a busy computer a fixed wait
       can end while a slow frame still dates the next press inside the first second. */
    if (strncmp(token, "WAIT_READY=", 11) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 11, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_READY;
        event->user.timestamp = timeout;
        return 1;
    }
    /* KEY_DOWN_TO/PAD_DOWN_TO/KEY_UP_TO/KEY_TAB_TO=<control id>,<most presses>: one press a
       laid-out frame until that control has the focus. A new row does not change
       the test; without the control in reach the run fails by name. Tab passes every control;
       Down passes by one that stands beside another. */
    static const struct { const char *prefix, *press, *name; } walks[] = {
        {"KEY_DOWN_TO=", "KEY_DOWN", "key_down_to"},
        {"PAD_DOWN_TO=", "PAD_DPAD_DOWN", "pad_down_to"},
        {"KEY_UP_TO=", "KEY_UP", "key_up_to"},
        {"KEY_TAB_TO=", "KEY_TAB", "key_tab_to"},
    };
    for (size_t i = 0; i < sizeof(walks) / sizeof(walks[0]); ++i) {
        size_t prefix = strlen(walks[i].prefix);
        if (strncmp(token, walks[i].prefix, prefix) != 0) continue;
        char *comma = strchr(token + prefix, ',');
        uint64_t id = 0, most = 0;
        if (!comma) return -1;
        *comma = '\0';
        if (!player_ui_test_parse_positive_u64(token + prefix, &id) || id > UINT32_MAX ||
            !player_ui_test_parse_positive_u64(comma + 1, &most) || most > 64u) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WALK_TO;
        event->user.windowID = (Uint32)id;
        event->user.timestamp = most;
        event->user.data1 = (void *)walks[i].press;
        event->user.data2 = (void *)walks[i].name;
        return 1;
    }
    /* WAIT_DISC_CHECK=<timeout ms>: until no disc check runs or waits, and a frame drawn after
       the last one ended is laid out, so the check's library synchronization has been read
       and drawn. The check hashes the image on a worker; a fixed wait raced a slow one. */
    if (strncmp(token, "WAIT_DISC_CHECK=", 16) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 16, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_DISC_CHECK;
        event->user.timestamp = timeout;
        return 1;
    }
    /* WAIT_COVER_ART=<timeout ms>: until the disc checks have ended and what follows them for
       covers has too: any download, the icons and covers of the discs on screen, a refresh of the
       cache and its size on Build tools and cache (#6028). Then a cover that should be there is
       drawn, and one that must not be fetched was not. */
    if (strncmp(token, "WAIT_COVER_ART=", 15) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 15, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_COVER_ART;
        event->user.timestamp = timeout;
        return 1;
    }
    /* WAIT_SAVES_COPY=<timeout ms>: until a copy of saves stands at its first block, where
       NK_UI_TEST_SAVES_HOLD_MS holds it. A slow disk took over 300 ms to get there. */
    if (strncmp(token, "WAIT_SAVES_COPY=", 16) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 16, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_SAVES_COPY;
        event->user.timestamp = timeout;
        return 1;
    }
    /* WAIT_ONLINE_CHECK=<timeout ms>: after CHECK NOW, until every line of Check online features
       has its answer and a frame drawn after the last one is laid out. How long a server takes
       to refuse differs by system: Windows needs two seconds for a closed port on this PC. */
    if (strncmp(token, "WAIT_ONLINE_CHECK=", 18) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 18, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_ONLINE_CHECK;
        event->user.timestamp = timeout;
        return 1;
    }
    /* PRESENT_FAILS=<n>: SDL refuses to present the next n frames the launcher draws, as a
       window's frame can be refused (player_ui_nk_present); 0 ends the refusals. */
    if (strncmp(token, "PRESENT_FAILS=", 14) == 0) {
        uint64_t count = 0;
        if (strcmp(token + 14, "0") != 0 &&
            (!player_ui_test_parse_positive_u64(token + 14, &count) || count > UINT32_MAX)) {
            return -1;
        }
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PRESENT_FAILS;
        event->user.windowID = (Uint32)count;
        return 1;
    }
    /* WAIT_OUTDATED_SCAN=<timeout ms>: until the scan for games an older Nakagawa built has
       been applied, with none still running or asked for. The scan hashes the source tree
       on a worker, so it takes as long as the machine does; a fixed wait raced it. */
    if (strncmp(token, "WAIT_OUTDATED_SCAN=", 19) == 0) {
        uint64_t timeout = 0;
        if (!player_ui_test_parse_positive_u64(token + 19, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_OUTDATED_SCAN;
        event->user.timestamp = timeout;
        return 1;
    }
    /* WAIT_MUSIC=<state>,<timeout ms>: until the launcher music is in that state
       (player_ui_music_state_name). */
    if (strncmp(token, "WAIT_MUSIC=", 11) == 0) {
        char *comma = strchr(token + 11, ',');
        uint64_t timeout = 0;
        int state;
        if (!comma) return -1;
        *comma = '\0';
        state = player_ui_test_music_state(token + 11);
        if (state < 0 || !player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_MUSIC;
        event->user.windowID = (Uint32)state;
        event->user.timestamp = timeout;
        return 1;
    }
    /* The launcher window losing or getting back input focus, as SDL reports it. */
    if (strcmp(token, "FOCUS_LOST") == 0 || strcmp(token, "FOCUS_GAINED") == 0) {
        event->type = strcmp(token, "FOCUS_LOST") == 0 ? SDL_EVENT_WINDOW_FOCUS_LOST
                                                       : SDL_EVENT_WINDOW_FOCUS_GAINED;
        return 1;
    }
    /* The window shown again over what covered it, or moved to a display of another
       scale, as SDL reports it: the launcher reads nothing new, but presents (#4027). */
    if (strcmp(token, "WINDOW_EXPOSED") == 0) {
        event->type = SDL_EVENT_WINDOW_EXPOSED;
        return 1;
    }
    /* An expose pushed from outside the event pump, as Windows' move loop sends one while
       it holds the window (#4308): the window must present a frame before the pump runs. */
    if (strcmp(token, "MODAL_EXPOSE") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_MODAL_EXPOSE;
        return 1;
    }
    if (strcmp(token, "MODAL_EXPOSE_AFTER_RIGHT") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RIGHT;
        return 1;
    }
    if (strcmp(token, "MODAL_EXPOSE_AFTER_RETURN") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RETURN;
        return 1;
    }
    /* The launcher window minimised, or shown again, as the player reads its flags
       (player_ui_test_window_flags): the run keeps drawing, as a hidden test window does. With
       WINDOW_AWAY it draws nothing either, as the launcher does then. */
    if (strcmp(token, "WINDOW_MINIMIZED") == 0 || strcmp(token, "WINDOW_AWAY") == 0 ||
        strcmp(token, "WINDOW_RESTORED") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WINDOW_MINIMIZED;
        event->user.windowID = strcmp(token, "WINDOW_MINIMIZED") == 0 ? 1u
                               : strcmp(token, "WINDOW_AWAY") == 0    ? 2u : 0u;
        return 1;
    }
    if (strcmp(token, "DISPLAY_SCALE_CHANGED") == 0) {
        event->type = SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED;
        return 1;
    }
    if (strncmp(token, "WAIT_VIEW=", 10) == 0) {
        char *comma = strchr(token + 10, ',');
        if (!comma) return -1;
        *comma = '\0';
        uint64_t target_mask = 0;
        uint64_t timeout = 0;
        if (!player_ui_test_parse_views(token + 10, &target_mask) ||
            !player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_VIEW;
        player_ui_test_put_views(event, target_mask);
        event->user.timestamp = timeout;
        return 1;
    }
    if (strncmp(token, "WAIT_PACKAGE_STATUS=", 20) == 0) {
        char *comma = strchr(token + 20, ',');
        NkRuntimePackageStatus target = NK_RUNTIME_PACKAGE_UNKNOWN;
        uint64_t timeout = 0;
        if (!comma) return -1;
        *comma = '\0';
        if (!player_ui_test_parse_package_status(token + 20, &target) ||
            !player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_STATUS;
        event->user.windowID = (Uint32)target;
        event->user.timestamp = timeout;
        return 1;
    }
    if (strncmp(token, "WAIT_UPDATE=", 12) == 0) {
        /* "installed,30000": the update phase by its "update=" name, and the
           most the background step may take before the run fails. */
        char *comma = strchr(token + 12, ',');
        PlayerUpdatePhase target = PLAYER_UPDATE_IDLE;
        uint64_t timeout = 0;
        if (!comma) return -1;
        *comma = '\0';
        if (!player_ui_test_parse_update_phase(token + 12, &target) ||
            !player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_UPDATE;
        event->user.windowID = (Uint32)target;
        event->user.timestamp = timeout;
        return 1;
    }
    if (strncmp(token, "WAIT_NEWS=", 10) == 0) {
        char *comma = strchr(token + 10, ',');
        uint64_t timeout = 0;
        if (!comma) return -1;
        *comma = '\0';
        if (strcmp(token + 10, "ready") == 0) {
            event->user.windowID = NK_NEWS_READY;
        } else if (strcmp(token + 10, "failed") == 0) {
            event->user.windowID = NK_NEWS_FAILED;
        } else {
            return -1;
        }
        if (!player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_NEWS;
        event->user.timestamp = timeout;
        return 1;
    }
    if (strncmp(token, "WAIT_REPORT=", 12) == 0) {
        char *comma = strchr(token + 12, ',');
        uint32_t mask = 0;
        uint64_t timeout = 0;
        char *cursor;
        if (!comma) return -1;
        *comma = '\0';
        /* "2|6": any of these PlayerReportPhase numbers ends the wait. */
        for (cursor = token + 12; *cursor != '\0';) {
            char *end = cursor;
            while (*end != '\0' && *end != '|') ++end;
            if (*end == '|') *end++ = '\0';
            uint64_t phase = 0;
            if (!player_ui_test_parse_positive_u64(cursor, &phase) ||
                phase > PLAYER_REPORT_NO_PYTHON) return -1;
            mask |= UINT32_C(1) << (unsigned)phase;
            cursor = end;
        }
        if (mask == 0 || !player_ui_test_parse_positive_u64(comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_REPORT;
        event->user.windowID = mask;
        event->user.timestamp = timeout;
        return 1;
    }
    if (strncmp(token, "WAIT_PACKAGE_FAILURE=", 21) == 0) {
        /* <disc>,<failures>,<timeout ms>: a ceiling like every other wait. The
           disc must be one NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_FOR
           fails, or no failure could ever be counted for it. */
        char *comma = strchr(token + 21, ',');
        char *timeout_comma = comma ? strchr(comma + 1, ',') : NULL;
        uint64_t target = 0;
        uint64_t timeout = 0;
        if (!comma || !timeout_comma) return -1;
        *comma = '\0';
        *timeout_comma = '\0';
        if (!token[21] || strlen(token + 21) >= MAX_DISC_ID_LEN ||
            player_ui_test_fail_title_index(token + 21) < 0 ||
            !player_ui_test_parse_positive_u64(comma + 1, &target) ||
            target > UINT_MAX ||
            !player_ui_test_parse_positive_u64(timeout_comma + 1, &timeout) ||
            timeout > UINT32_MAX) return -1;
        snprintf(g_ui_test_wait_package_failure_disc,
                 sizeof(g_ui_test_wait_package_failure_disc),
                 "%s", token + 21);
        g_ui_test_wait_package_failure_target = (unsigned)target;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_FAILURE;
        event->user.timestamp = timeout;
        return 1;
    }
    if (strcmp(token, "FAIL_JOB_WITH_RETURN") == 0 ||
        strcmp(token, "FINISH_JOB_WITH_RETURN") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_JOB_RESULT;
        event->user.windowID = strcmp(token, "FINISH_JOB_WITH_RETURN") == 0;
        return 1;
    }
    if (strcmp(token, "INVALIDATE_PACKAGE_CACHE") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_INVALIDATE_PACKAGE_CACHE;
        return 1;
    }
    if (strcmp(token, "CARD_BUILD=pc") == 0 || strcmp(token, "CARD_BUILD=android") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_CARD_BUILD;
        event->user.windowID = strcmp(token, "CARD_BUILD=android") == 0;
        return 1;
    }
    if (strcmp(token, "ASK_ADD_BUILD=card-over") == 0 || strcmp(token, "ASK_ADD_BUILD=view-over") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_CARD_OVER_QUESTION;
        event->user.windowID = strcmp(token, "ASK_ADD_BUILD=view-over") == 0;
        return 1;
    }
    if (strcmp(token, "ASK_ADD_BUILD=import") == 0 || strcmp(token, "ASK_ADD_BUILD=replace") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ASK_ADD_BUILD;
        event->user.windowID = strcmp(token, "ASK_ADD_BUILD=replace") == 0;
        return 1;
    }
    if (strcmp(token, "START_OTHER_PACKAGE_BUILD") == 0 ||
        strcmp(token, "END_OTHER_PACKAGE_BUILD") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_OTHER_PACKAGE_BUILD;
        event->user.windowID = strcmp(token, "START_OTHER_PACKAGE_BUILD") == 0;
        return 1;
    }
    if (strcmp(token, "FINISH_ORIGINAL_BUILD") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_FINISH_ORIGINAL_BUILD;
        return 1;
    }
    if (strcmp(token, "QUEUE_BEHIND_BUILD_CHECK") == 0 ||
        strcmp(token, "SYNC_DURING_BUILD_CHECK") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = strcmp(token, "QUEUE_BEHIND_BUILD_CHECK") == 0
            ? PLAYER_UI_TEST_ACTION_QUEUE_BEHIND_BUILD_CHECK
            : PLAYER_UI_TEST_ACTION_SYNC_DURING_BUILD_CHECK;
        return 1;
    }
    /* The next build for Android of the first game has failed, with a long reason. */
    if (strcmp(token, "ANDROID_BUILD=fails") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ANDROID_BUILD_FAILS;
        return 1;
    }
    if (strncmp(token, "BUILD_RUNNING_CARD=", 19) == 0) {
        static const char *const kinds[] = {"pc", "android", "android-gone", "android-done",
                                            "android-failed", "android-cancelled",
                                            "android-ndk"};
        for (Uint32 kind = 0; kind < SDL_arraysize(kinds); ++kind) {
            if (strcmp(token + 19, kinds[kind]) != 0) continue;
            event->type = SDL_EVENT_USER;
            event->user.code = PLAYER_UI_TEST_ACTION_BUILD_RUNNING_CARD;
            event->user.windowID = kind;
            return 1;
        }
        return -1;
    }
    if (strncmp(token, "START_SYNTHETIC_BUILD=", 22) == 0) {
        uint64_t ordinal = 0;
        if (!player_ui_test_parse_positive_u64(token + 22, &ordinal) ||
            ordinal > MAX_LIBRARY_GAMES) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_START_SYNTHETIC_BUILD;
        /* The script is one-based so title zero remains expressible. */
        event->user.windowID = (Uint32)(ordinal - 1);
        return 1;
    }
    if (strncmp(token, "INVALIDATE_AND_START_SYNTHETIC_BUILD=", 37) == 0) {
        uint64_t ordinal = 0;
        if (!player_ui_test_parse_positive_u64(token + 37, &ordinal) ||
            ordinal > MAX_LIBRARY_GAMES) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_INVALIDATE_AND_START_SYNTHETIC_BUILD;
        /* The script is one-based so title zero remains expressible. */
        event->user.windowID = (Uint32)(ordinal - 1);
        return 1;
    }
    if (strncmp(token, "ASSERT_VIEW=", 12) == 0) {
        uint64_t target_mask = 0;
        if (!player_ui_test_parse_views(token + 12, &target_mask) ||
            (target_mask & (target_mask - 1)) != 0) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ASSERT_VIEW;
        player_ui_test_put_views(event, target_mask);
        return 1;
    }
    if (strncmp(token, "GAME_EXIT=", 10) == 0) {
        /* The faked game ends with this exit code (0-255), and the launcher's own
           monitor reaps it from the next frame on (#2002). */
        uint64_t code = 0;
        if (strcmp(token + 10, "0") != 0 &&
            (!player_ui_test_parse_positive_u64(token + 10, &code) || code > 255)) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_GAME_EXIT;
        event->user.windowID = (Uint32)code;
        return 1;
    }
    if (strcmp(token, "GAME_STOPPING") == 0) {
        /* The faked game is stopped, and its program still ends (#5952). */
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_GAME_STOPPING;
        return 1;
    }
    if (strcmp(token, "ASSERT_GAME_RUNNING") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ASSERT_GAME_RUNNING;
        return 1;
    }
    /* SDL's notice that the render device was reset and every texture is lost (a
       Direct3D device removed by a driver reset or update), queued as SDL sends it. */
    if (strcmp(token, "RENDER_DEVICE_RESET") == 0) {
        event->type = SDL_EVENT_RENDER_DEVICE_RESET;
        return 1;
    }
    /* VPAD_ATTACH=<slot>:<kind>, VPAD_DOWN=<slot>:<button>, VPAD_UP=<slot>:<button>,
       VPAD_AXIS=<slot>:<axis>:<value> and VPAD_DETACH=<slot> drive SDL virtual gamepads
       (player_ui_test_run_vpad). */
    if (strncmp(token, "VPAD_", 5) == 0) return player_ui_test_parse_vpad(token + 5, event);
    /* ASSERT_DEVICE_RESETS=<n>: the next UI's backend has taken n device resets. */
    if (strncmp(token, "ASSERT_DEVICE_RESETS=", 21) == 0) {
        uint64_t count = 0;
        if (strcmp(token + 21, "0") != 0 &&
            (!player_ui_test_parse_positive_u64(token + 21, &count) || count > 1000u)) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ASSERT_DEVICE_RESETS;
        event->user.windowID = (Uint32)count;
        return 1;
    }
    if (strncmp(token, "ASSERT_CONSENT=", 15) == 0) {
        char *comma = strchr(token + 15, ',');
        if (!comma) return -1;
        *comma = '\0';
        uint64_t item_count = 0;
        uint64_t total_bytes = 0;
        if (!player_ui_test_parse_positive_u64(token + 15, &item_count) ||
            item_count > PACKAGE_BUILDER_MAX_PREREQUISITES ||
            !player_ui_test_parse_positive_u64(comma + 1, &total_bytes)) return -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ASSERT_CONSENT;
        event->user.windowID = (Uint32)item_count;
        event->user.timestamp = total_bytes;
        return 1;
    }
    if (strcmp(token, "DROP_BEGIN") == 0 || strcmp(token, "DROP_COMPLETE") == 0) {
        /* The brackets SDL puts around several dropped files. */
        event->type = token[5] == 'B' ? SDL_EVENT_DROP_BEGIN : SDL_EVENT_DROP_COMPLETE;
        return 1;
    }
    if (strncmp(token, "PICK_FILE=", 10) == 0 || strncmp(token, "PICK_WITH_INPUT=", 16) == 0) {
        /* The file the next host picker returns (player_ui_test_answer_picker). */
        bool with_input = token[5] == 'W';
        const char *path = token + (with_input ? 16 : 10);
        if (!*path || strlen(path) >= sizeof(s_ui_test_pick)) return -1;
        snprintf(s_ui_test_pick, sizeof(s_ui_test_pick), "%s", path);
        s_ui_test_pick_count = 1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PICK_FILE;
        event->user.windowID = with_input ? 1u : 0u;
        return 1;
    }
    if (strcmp(token, "WITH_NEXT") == 0) {
        /* The key or pad press, or the end of a click, after it and the input after that one come
           together, before the next frame. */
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_WITH_NEXT;
        return 1;
    }
    if (strcmp(token, "PICK_HOLD") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PICK_HOLD;
        return 1;
    }
    if (strncmp(token, "PICK_HELD", 9) == 0) {
        static const char *const kinds[] = { "=", "_WITH_INPUT=", "_AT_ONCE=" };
        for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
            const size_t length = strlen(kinds[i]);
            if (strncmp(token + 9, kinds[i], length) != 0) continue;
            const char *answers = token + 9 + length;
            if (!*answers || strlen(answers) >= sizeof(s_ui_test_held_answers)) return -1;
            snprintf(s_ui_test_held_answers, sizeof(s_ui_test_held_answers), "%s", answers);
            event->type = SDL_EVENT_USER;
            event->user.code = PLAYER_UI_TEST_ACTION_PICK_HELD;
            event->user.windowID = i;
            return 1;
        }
        return -1;
    }
    if (strncmp(token, "PICK_FAIL=", 10) == 0) {
        /* The next host picker cannot open: its callback gets no file list, and SDL's error
           is the given reason (#5055). */
        if (!token[10] || strlen(token + 10) >= sizeof(s_ui_test_pick)) return -1;
        snprintf(s_ui_test_pick, sizeof(s_ui_test_pick), "%s", token + 10);
        s_ui_test_pick_count = -1;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PICK_FILE;
        return 1;
    }
    if (strcmp(token, "PICK_CANCEL") == 0) {
        /* The next host picker is closed with nothing chosen: its file list is empty. */
        s_ui_test_pick_count = 0;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PICK_FILE;
        return 1;
    }
    if (strcmp(token, "CONTENT_RELEASE") == 0 || strncmp(token, "CONTENT_RELEASE=", 16) == 0) {
        /* The slow document provider answers from here on (NK_UI_TEST_CONTENT_HOLD), or with
           =<document> that one does (its .hold file in NK_UI_TEST_CONTENT_DIR). */
        const char *document = token[15] ? token + 16 : "";
        if ((token[15] && !*document) || strlen(document) >= sizeof(s_ui_test_release)) return -1;
        snprintf(s_ui_test_release, sizeof(s_ui_test_release), "%s", document);
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_CONTENT_RELEASE;
        return 1;
    }
    if (strncmp(token, "CLIPBOARD_HEX=", 14) == 0) {
        /* The harness's clipboard (player_ui_test_clipboard_text). A NUL byte, an odd
           count or more than the buffer holds is a script error. */
        const char *hex = token + 14;
        size_t bytes = strlen(hex) / 2u;
        if (strlen(hex) % 2u != 0u || bytes >= sizeof(s_ui_test_clipboard)) return -1;
        for (size_t i = 0u; i < bytes; ++i) {
            int high = player_ui_test_hex_digit(hex[2u * i]);
            int low = player_ui_test_hex_digit(hex[2u * i + 1u]);
            if (high < 0 || low < 0 || (high == 0 && low == 0)) return -1;
            s_ui_test_clipboard[i] = (char)((high << 4) | low);
        }
        s_ui_test_clipboard[bytes] = '\0';
        s_ui_test_clipboard_set = true;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_CLIPBOARD;
        event->user.windowID = (Uint32)bytes;
        return 1;
    }
    if (strncmp(token, "PICK_FILES=", 11) == 0) {
        /* Several files from one picker, as a multi-select returns them. An empty entry or
           more than UI_TEST_PICK_MAX of them is a script error. */
        int count = 1;
        if (strlen(token + 11) >= sizeof(s_ui_test_pick)) return -1;
        snprintf(s_ui_test_pick, sizeof(s_ui_test_pick), "%s", token + 11);
        for (char *p = s_ui_test_pick; *p; ++p) {
            if (*p != '|') continue;
            *p = '\0';
            count++;
        }
        if (count > UI_TEST_PICK_MAX) return -1;
        for (const char *p = s_ui_test_pick, *end = p + strlen(token + 11); p <= end;
             p += strlen(p) + 1u) {
            if (!*p) return -1;
        }
        s_ui_test_pick_count = count;
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_PICK_FILE;
        return 1;
    }
    /* SETTINGS_WRITABLE: the folder a test put in the place of settings.json's temporary file
       goes at this step, so the next save of the settings works (#5585). */
    if (strcmp(token, "SETTINGS_WRITABLE") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_SETTINGS_WRITABLE;
        return 1;
    }
    /* ENHANCEMENT_ARRIVES=<disc ID>: the title's own Ace declaration appears in the user's
       enhancements folder at this step, as one copied in while the player runs. The player
       reads it at its next library synchronization, not here. */
    if (strncmp(token, "ENHANCEMENT_ARRIVES=", 20) == 0) {
        if (!token[20] || strlen(token + 20) >= sizeof(s_ui_test_arrival_disc)) return -1;
        snprintf(s_ui_test_arrival_disc, sizeof(s_ui_test_arrival_disc), "%s", token + 20);
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_ENHANCEMENT_ARRIVES;
        return 1;
    }
    /* OTHER_LAUNCHER_OFFLINE=1|0: another launcher turns Go offline on or off (#4959), here by the
       switch's file alone. */
    if (strcmp(token, "OTHER_LAUNCHER_OFFLINE=1") == 0 || strcmp(token, "OTHER_LAUNCHER_OFFLINE=0") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_OTHER_LAUNCHER_OFFLINE;
        event->user.data1 = token[23] == '1' ? (void *)(uintptr_t)1u : NULL;
        return 1;
    }
    if (strncmp(token, "DROP_FILE=", 10) == 0) {
        event->type = SDL_EVENT_DROP_FILE;
        event->drop.data = SDL_strdup(token + 10);
        return event->drop.data ? 1 : -1;
    }
    if (strncmp(token, "MOUSE_MOVE=", 11) == 0) {
        int x = 0;
        int y = 0;
        char trailing = '\0';
        if (sscanf(token + 11, "%d,%d%c", &x, &y, &trailing) != 2) return -1;
        event->type = SDL_EVENT_MOUSE_MOTION;
        event->motion.x = (float)x;
        event->motion.y = (float)y;
        s_ui_test_mouse_x = (float)x;
        s_ui_test_mouse_y = (float)y;
        return 1;
    }
    if (strncmp(token, "MOUSE_ON=", 9) == 0) {
        /* The pointer to the centre of control <id> (decimal), where the last frame laid it out,
           so a click test does not hard-code a layout. The control must be on screen. */
        uint64_t id = 0;
        float x = 0.0f;
        float y = 0.0f;
        if (!player_ui_test_parse_positive_u64(token + 9, &id) || id > UINT32_MAX ||
            g_ui_test_next_ui == NULL ||
            !player_ui_nk_test_control_point(g_ui_test_next_ui, (unsigned)id, &x, &y)) return -1;
        event->type = SDL_EVENT_MOUSE_MOTION;
        event->motion.x = x;
        event->motion.y = y;
        s_ui_test_mouse_x = x;
        s_ui_test_mouse_y = y;
        return 1;
    }
    if (strncmp(token, "MOUSE_WHEEL=", 12) == 0) {
        /* Whole wheel notches at the pointer, as SDL reports them: up is positive, so a
           negative count scrolls the page down. */
        int notches = 0;
        char trailing = '\0';
        if (sscanf(token + 12, "%d%c", &notches, &trailing) != 1 || notches == 0 ||
            notches < -8 || notches > 8) {
            return -1;
        }
        event->type = SDL_EVENT_MOUSE_WHEEL;
        event->wheel.x = 0.0f;
        event->wheel.y = (float)notches;
        event->wheel.direction = SDL_MOUSEWHEEL_NORMAL;
        event->wheel.mouse_x = s_ui_test_mouse_x;
        event->wheel.mouse_y = s_ui_test_mouse_y;
        return 1;
    }
    if (strcmp(token, "TOUCH_DOWN") == 0 || strcmp(token, "TOUCH_UP") == 0) {
        /* A tap at the pointer, as SDL reports one: the left button of its touch mouse. */
        event->type = strcmp(token, "TOUCH_DOWN") == 0 ? SDL_EVENT_MOUSE_BUTTON_DOWN
                                                       : SDL_EVENT_MOUSE_BUTTON_UP;
        event->button.which = SDL_TOUCH_MOUSEID;
        event->button.button = SDL_BUTTON_LEFT;
        event->button.down = event->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        event->button.clicks = 1u;
        event->button.x = s_ui_test_mouse_x;
        event->button.y = s_ui_test_mouse_y;
        return 1;
    }
    if (strcmp(token, "MOUSE_DOWN") == 0 || strcmp(token, "MOUSE_UP") == 0 ||
        strcmp(token, "MOUSE_X1_DOWN") == 0 || strcmp(token, "MOUSE_X1_UP") == 0) {
        /* As SDL reports a real click: at the pointer, with its button state. */
        event->type = strcmp(token, "MOUSE_DOWN") == 0 || strcmp(token, "MOUSE_X1_DOWN") == 0
            ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        event->button.button = strncmp(token, "MOUSE_X1", 8) == 0 ? SDL_BUTTON_X1
                                                                  : SDL_BUTTON_LEFT;
        event->button.down = event->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
        event->button.clicks = 1u;
        event->button.x = s_ui_test_mouse_x;
        event->button.y = s_ui_test_mouse_y;
        return 1;
    }
    if (strcmp(token, "VIRTUAL_PAD=1") == 0 || strcmp(token, "VIRTUAL_PAD=0") == 0) {
        event->type = SDL_EVENT_USER;
        event->user.code = PLAYER_UI_TEST_ACTION_VIRTUAL_PAD;
        event->user.windowID = token[12] == '1' ? 1u : 0u;
        return 1;
    }
    {
        /* A stick's push in percent, right and down positive; it stays there until the next. */
        static const struct { const char *name; SDL_GamepadAxis axis; } sticks[] = {
            { "PAD_LEFT_X=", SDL_GAMEPAD_AXIS_LEFTX }, { "PAD_LEFT_Y=", SDL_GAMEPAD_AXIS_LEFTY },
            { "PAD_RIGHT_X=", SDL_GAMEPAD_AXIS_RIGHTX }, { "PAD_RIGHT_Y=", SDL_GAMEPAD_AXIS_RIGHTY }
        };
        for (size_t i = 0; i < sizeof(sticks) / sizeof(sticks[0]); i++) {
            size_t length = strlen(sticks[i].name);
            int percent = 0;
            char trailing = '\0';
            if (strncmp(token, sticks[i].name, length) != 0) continue;
            if (sscanf(token + length, "%d%c", &percent, &trailing) != 1 || percent < -100 ||
                percent > 100) {
                return -1;
            }
            event->type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
            event->gaxis.axis = (Uint8)sticks[i].axis;
            event->gaxis.value = (Sint16)(percent * 32767 / 100);
            return 1;
        }
    }
    if (strcmp(token, "PAD_LEFT_TRIGGER=100") == 0 || strcmp(token, "PAD_LEFT_TRIGGER=0") == 0 ||
        strcmp(token, "PAD_RIGHT_TRIGGER=100") == 0 || strcmp(token, "PAD_RIGHT_TRIGGER=0") == 0) {
        /* A trigger pressed all the way, or let go. */
        event->type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
        event->gaxis.axis = token[4] == 'L' ? SDL_GAMEPAD_AXIS_LEFT_TRIGGER
                                            : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
        event->gaxis.value = strstr(token, "=100") != NULL ? 32767 : 0;
        return 1;
    }
    if (strncmp(token, "TEXT=", 5) == 0) {
        /* Typed text, as SDL reports it while text input is on. */
        static char text[64];
        (void)snprintf(text, sizeof(text), "%s", token + 5);
        event->type = SDL_EVENT_TEXT_INPUT;
        event->text.text = text;
        return 1;
    }
    if (strcmp(token, "KEY_CTRL_V") == 0) {
        /* V with the left Ctrl held: paste (#4542). */
        event->type = SDL_EVENT_KEY_DOWN;
        event->key.key = SDLK_V;
        event->key.scancode = SDL_SCANCODE_V;
        event->key.mod = SDL_KMOD_LCTRL;
        event->key.down = true;
        return 1;
    }
    if (strcmp(token, "KEY_CTRL_F") == 0) {
        /* F with the left Ctrl held: the library's find box (#5024). */
        event->type = SDL_EVENT_KEY_DOWN;
        event->key.key = SDLK_F;
        event->key.scancode = SDL_SCANCODE_F;
        event->key.mod = SDL_KMOD_LCTRL;
        event->key.down = true;
        return 1;
    }
    if (strncmp(token, "KEY_", 4) == 0 || strncmp(token, "PAD_", 4) == 0) {
        /* A key or pad button held across frames: KEY_<name>_HOLD presses it and keeps it down,
           KEY_<name>_REPEAT is the operating system's repeat of a key still down, and
           KEY_<name>_UP lets go. PAD_<name>_HOLD and PAD_<name>_UP are the same for a pad
           button; a pad has no repeat of its own, so PAD_<name>_REPEAT is refused (#4832).
           Without a suffix a press is a whole tap. */
        static const char *const suffixes[] = {"_HOLD", "_REPEAT", "_UP"};
        char base[64];
        size_t length = strlen(token);
        for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); ++i) {
            size_t suffix_length = strlen(suffixes[i]);
            if (length > suffix_length && length - suffix_length < sizeof(base) &&
                strcmp(token + length - suffix_length, suffixes[i]) == 0) {
                size_t base_cursor = 0;
                memcpy(base, token, length - suffix_length);
                base[length - suffix_length] = '\0';
                /* KEY_UP and PAD_DPAD_UP end in _UP and name a key: no base then. */
                if (player_ui_test_next_event(base, &base_cursor, event) != 1) continue;
                if (event->type == SDL_EVENT_KEY_DOWN) {
                    event->key.repeat = i == 1;
                    event->key.down = i != 2;
                    if (i == 2) event->type = SDL_EVENT_KEY_UP;
                } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && i != 1) {
                    event->gbutton.down = i != 2;
                    if (i == 2) event->type = SDL_EVENT_GAMEPAD_BUTTON_UP;
                } else {
                    return -1;
                }
                s_ui_test_hold_key = i != 2;
                return 1;
            }
        }
    }
    if (strncmp(token, "KEY_", 4) == 0) {
        /* As SDL reports a key: its key code and, on a US layout, its position. */
        static const struct { const char *name; SDL_Keycode key; SDL_Scancode scancode; } keys[] = {
            { "ESCAPE", SDLK_ESCAPE, SDL_SCANCODE_ESCAPE },
            { "RETURN", SDLK_RETURN, SDL_SCANCODE_RETURN }, { "TAB", SDLK_TAB, SDL_SCANCODE_TAB },
            { "SPACE", SDLK_SPACE, SDL_SCANCODE_SPACE }, { "LEFT", SDLK_LEFT, SDL_SCANCODE_LEFT },
            { "RIGHT", SDLK_RIGHT, SDL_SCANCODE_RIGHT }, { "UP", SDLK_UP, SDL_SCANCODE_UP },
            { "DOWN", SDLK_DOWN, SDL_SCANCODE_DOWN }, { "HOME", SDLK_HOME, SDL_SCANCODE_HOME },
            { "END", SDLK_END, SDL_SCANCODE_END }, { "PAGEUP", SDLK_PAGEUP, SDL_SCANCODE_PAGEUP },
            { "PAGEDOWN", SDLK_PAGEDOWN, SDL_SCANCODE_PAGEDOWN }, { "C", SDLK_C, SDL_SCANCODE_C },
            { "S", SDLK_S, SDL_SCANCODE_S }, { "O", SDLK_O, SDL_SCANCODE_O },
            { "X", SDLK_X, SDL_SCANCODE_X }, { "F1", SDLK_F1, SDL_SCANCODE_F1 },
            { "BACKSPACE", SDLK_BACKSPACE, SDL_SCANCODE_BACKSPACE },
            { "D", SDLK_D, SDL_SCANCODE_D }, { "E", SDLK_E, SDL_SCANCODE_E },
            { "Q", SDLK_Q, SDL_SCANCODE_Q }, { "SLASH", SDLK_SLASH, SDL_SCANCODE_SLASH },
            { "F11", SDLK_F11, SDL_SCANCODE_F11 }, { "F12", SDLK_F12, SDL_SCANCODE_F12 },
            { "W", SDLK_W, SDL_SCANCODE_W },
            { "AC_BACK", SDLK_AC_BACK, SDL_SCANCODE_AC_BACK }
        };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
            if (strcmp(token + 4, keys[i].name) == 0) {
                event->type = SDL_EVENT_KEY_DOWN;
                event->key.key = keys[i].key;
                event->key.scancode = keys[i].scancode;
                event->key.down = true;
                return 1;
            }
        }
        return -1;
    }
    if (strncmp(token, "PAD_", 4) == 0) {
        static const struct { const char *name; SDL_GamepadButton button; } buttons[] = {
            { "SOUTH", SDL_GAMEPAD_BUTTON_SOUTH },
            { "NORTH", SDL_GAMEPAD_BUTTON_NORTH },
            { "EAST", SDL_GAMEPAD_BUTTON_EAST },
            { "WEST", SDL_GAMEPAD_BUTTON_WEST },
            { "DPAD_LEFT", SDL_GAMEPAD_BUTTON_DPAD_LEFT },
            { "DPAD_RIGHT", SDL_GAMEPAD_BUTTON_DPAD_RIGHT },
            { "DPAD_UP", SDL_GAMEPAD_BUTTON_DPAD_UP },
            { "DPAD_DOWN", SDL_GAMEPAD_BUTTON_DPAD_DOWN },
            { "START", SDL_GAMEPAD_BUTTON_START },
            { "BACK", SDL_GAMEPAD_BUTTON_BACK },
            { "LEFT_SHOULDER", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER },
            { "RIGHT_SHOULDER", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER }
        };
        for (size_t i = 0; i < sizeof(buttons) / sizeof(buttons[0]); i++) {
            if (strcmp(token + 4, buttons[i].name) == 0) {
                event->type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
                event->gbutton.button = buttons[i].button;
                event->gbutton.down = true;
                return 1;
            }
        }
        return -1;
    }
    return -1;
}

bool player_ui_test_start_synthetic_build(PlayerApp *app,
                                                  unsigned game_index) {
    if (!app || game_index >= (unsigned)app->game_count) return false;
    app->selected_game_index = (int)game_index;
    const GameRecord *game = &app->games[game_index];
    package_builder_init_session(&app->build_session,
                                 game->disc_id, game->title_name);
    app->build_session.is_complete = true;
    player_app_set_view(app, VIEW_BUILDING_PACKAGE);
    return true;
}

/* The first game builds with no child process, for this PC (kind 0) or for Android (1; 2 when
   that game is not in the library; 3, 4 or 5 when the build is written, fails or is cancelled
   while the card is up; 6 when it finds no NDK), and Build on the second game raises the card. */
static bool player_ui_test_build_running_card(PlayerApp *app, unsigned kind) {
    if (app->game_count < 2) return false;
    const GameRecord *game = &app->games[0];
    PackageBuildSession *build = &app->build_session;
    package_builder_init_session(build, kind == 2u ? "TEST99999" : game->disc_id,
                                 game->title_name);
    if (kind != 2u) snprintf(build->iso_path, sizeof(build->iso_path), "%s", game->iso_path);
    if (kind != 0u) {
        PlayerAndroidExport *export_state = &app->android_export;
        snprintf(export_state->apk_path, sizeof(export_state->apk_path), "synthetic.apk");
        snprintf(build->android_apk_path, sizeof(build->android_apk_path), "synthetic.apk");
        snprintf(export_state->disc_id, sizeof(export_state->disc_id), "%s", build->disc_id);
        snprintf(export_state->iso_path, sizeof(export_state->iso_path), "%s", build->iso_path);
        export_state->state = PLAYER_ANDROID_EXPORT_BUILDING;
        export_state->session_generation = build->session_generation;
    }
    build->is_building = true;
    app->selected_game_index = 1;
    bool started = player_app_start_package_build(app, 1);
    if (kind >= 3u) {
        build->is_building = false;
        build->is_complete = kind == 3u;
        build->is_failed = kind == 4u || kind == 6u;
        build->is_cancelled = kind == 5u;
        if (kind == 6u) {
            snprintf(build->failure_boundary, sizeof(build->failure_boundary),
                     "ANDROID_NDK_MISSING: synthetic");
        }
    }
    return !started && app->active_view == VIEW_ERROR &&
           strcmp(app->last_error.error_code, "PACKAGE_BUILD_IN_PROGRESS") == 0;
}

static bool player_ui_test_android_build_fails(PlayerApp *app) {
    if (app->game_count < 1) return false;
    const GameRecord *game = &app->games[0];
    PackageBuildSession *build = &app->build_session;
    size_t used = 0u;
    package_builder_init_session(build, game->disc_id, game->title_name);
    snprintf(build->iso_path, sizeof(build->iso_path), "%s", game->iso_path);
    snprintf(build->android_apk_path, sizeof(build->android_apk_path), "synthetic.apk");
    while (used < 450u) {
        used += (size_t)snprintf(build->failure_boundary + used,
                                 sizeof(build->failure_boundary) - used,
                                 "A synthetic step of the build stopped. ");
    }
    build->is_failed = true;
    return true;
}

const char *player_ui_test_view_name(PlayerView view) {
    switch (view) {
    case VIEW_LIBRARY: return "library";
    case VIEW_INSPECTING: return "inspecting";
    case VIEW_SUPPORTED_TITLE: return "supported";
    case VIEW_EXPERIMENTAL_TITLE: return "experimental";
    case VIEW_UNSUPPORTED_TITLE: return "unsupported";
    case VIEW_SETTINGS: return "settings";
    case VIEW_ERROR: return "error";
    case VIEW_SETUP_WIZARD: return "wizard";
    case PLAYER_VIEW_READY_LIBRARY: return "ready_library";
    case VIEW_CONTROLLER_SETTINGS: return "controller";
    case VIEW_BUILDING_PACKAGE: return "building_package";
    case VIEW_PREREQ_CONSENT: return "prereq_consent";
    case VIEW_PREREQ_PROGRESS: return "prereq_progress";
    case VIEW_PREREQ_ABOUT: return "prereq_about";
    case VIEW_CONFIRM_REMOVE_TOOLS: return "confirm_remove_tools";
    case VIEW_BUILD_CACHE: return "build_cache";
    case VIEW_PSP_FONTS: return "psp_fonts";
    case VIEW_ONLINE_SETTINGS: return "online_settings";
    case VIEW_ONLINE_PLAY_SETTINGS: return "online_play_settings";
    case VIEW_ONLINE_PLAY_CARD: return "online_play_card";
    case VIEW_ONLINE_PLAY_SERVERS: return "online_play_servers";
    case VIEW_ACHIEVEMENTS_CARD: return "achievements_card";
    case VIEW_ACHIEVEMENTS_SIGN_IN: return "achievements_sign_in";
    case VIEW_CHEAT_DB: return "cheat_db";
    case VIEW_CHEAT_DB_CONFIRM: return "cheat_db_confirm";
    case VIEW_CHEAT_DB_BUSY: return "cheat_db_busy";
    case VIEW_ONLINE_CHECK: return "online_check";
    case VIEW_UPDATES: return "updates";
    case VIEW_CONFIRM_FACTORY_RESET: return "confirm_factory_reset";
    case VIEW_ACCESSIBILITY_SETTINGS: return "accessibility_settings";
    case VIEW_ACE_SETTINGS: return "ace_settings";
    case VIEW_PROBLEM_REPORT: return "problem_report";
    case VIEW_DEVELOPER_LOG: return "developer_log";
    default: return "unknown";
    }
}

static const char *player_ui_test_wizard_step_name(WizardStep step) {
    switch (step) {
    case WIZARD_STEP_SELECT_GAME: return "select_game";
    case WIZARD_STEP_INSPECT_VERIFY: return "inspect_verify";
    case WIZARD_STEP_LOOK: return "look";
    case WIZARD_STEP_CONTROLS: return "controls";
    case WIZARD_STEP_NAME: return "name";
    case WIZARD_STEP_UPDATES: return "updates";
    case WIZARD_STEP_PLAY: return "play";
    default: return "unknown";
    }
}

static uint64_t player_ui_test_frame_hash(SDL_Renderer *renderer) {
    SDL_Surface *surface = SDL_RenderReadPixels(renderer, NULL);
    if (!surface || !surface->pixels || surface->pitch <= 0 || surface->h <= 0) {
        if (surface) SDL_DestroySurface(surface);
        return 0;
    }
    const uint8_t *pixels = (const uint8_t *)surface->pixels;
    size_t size = (size_t)surface->pitch * (size_t)surface->h;
    uint64_t hash = UINT64_C(1469598103934665603);
    for (size_t i = 0; i < size; i++) {
        hash ^= pixels[i];
        hash *= UINT64_C(1099511628211);
    }
    SDL_DestroySurface(surface);
    return hash;
}

void player_ui_test_report_frame(int frame_number, const PlayerApp *app,
                                        SDL_Renderer *renderer, bool running,
                                        uint64_t started_ns, uint64_t render_elapsed_ns,
                                        uint64_t validation_calls,
                                        const char *invalid_disc_message,
                                        unsigned script_step) {
    const GameRecord *selected = NULL;
    NkRuntimePackageStatus package_status = NK_RUNTIME_PACKAGE_MISSING;
    if (app->selected_game_index >= 0 && app->selected_game_index < app->game_count) {
        selected = &app->games[app->selected_game_index];
        package_status = player_app_cached_runtime_package_status(app, selected);
    }
    /* Every unchecked title is pending or explicitly unresolved. An
       unclaimed title would otherwise make its card offer a build for a
       package that may already exist. */
    int titles_pending = 0;
    int titles_failed = 0;
    int titles_unclaimed = 0;
    for (int i = 0; i < app->game_count && i < MAX_LIBRARY_GAMES; i++) {
        const PlayerRuntimePackageCacheEntry *cached =
            &app->runtime_package_cache[i];
        const GameRecord *cached_game = &app->games[i];
        /* The player's own package key, the variant included: the authentic
           package's result never answers for the enhanced build. */
        bool same_game = player_runtime_package_cache_entry_is_for(cached, cached_game);
        if (same_game && cached->status_valid) continue;
        if (same_game && cached->validation_pending) {
            titles_pending++;
        } else if (same_game && cached->validation_failed) {
            titles_failed++;
        } else {
            titles_unclaimed++;
        }
    }
    /* The selected title's primary action as the next UI's model holds it
     * (spaces become underscores): -1 and "none" with the existing UI. */
    int next_primary = -1;
    char next_primary_label[64] = "none";
    char next_detail[256] = "none";
    char next_preflight[640] = "none";
    char next_preflight_code[64] = "none";
    char next_preflight_detail[640] = "none";
    char next_preflight_action[24] = "none";
    int next_package = -1;
    char next_expect[256] = "none";
    {
        const PlayerUiTitle *model = selected != NULL
            ? player_ui_nk_test_title(g_ui_test_next_ui, (size_t)app->selected_game_index)
            : NULL;
        if (model != NULL && model->primary_action_label != NULL) {
            next_primary = (int)model->primary_action;
            snprintf(next_primary_label, sizeof(next_primary_label), "%s%s",
                     model->primary_action_enabled ? "" : "disabled:",
                     model->primary_action_label);
            snprintf(next_detail, sizeof(next_detail), "%s",
                     model->library_status_detail != NULL && model->library_status_detail[0]
                         ? model->library_status_detail : "none");
            snprintf(next_preflight, sizeof(next_preflight), "%s",
                     model->build_preflight_message != NULL &&
                             model->build_preflight_message[0]
                         ? model->build_preflight_message : "none");
            if (model->build_preflight_folder != NULL &&
                model->build_preflight_folder[0]) {
                snprintf(next_preflight_action, sizeof(next_preflight_action), "OPEN_FOLDER");
            }
            next_package = (int)model->package_state;
            snprintf(next_expect, sizeof(next_expect), "%s",
                     model->compatibility_expect != NULL && model->compatibility_expect[0]
                         ? model->compatibility_expect : "none");
            for (char *q = next_primary_label; *q; q++) if (*q == ' ') *q = '_';
            for (char *q = next_detail; *q; q++) if (*q == ' ') *q = '_';
            for (char *q = next_preflight; *q; q++) if (*q == ' ') *q = '_';
            for (char *q = next_expect; *q; q++) if (*q == ' ') *q = '_';
        }
        /* The check that holds the build back, as the title page's sentence
           comes from it: its code and the validator's own words. Reported only
           where the page shows a blocker, so "none" matches a page with none. */
        const PlayerPreflightCheck *blocker =
            selected != NULL && model != NULL &&
                    model->build_preflight_message != NULL &&
                    model->build_preflight_message[0]
            ? player_app_package_build_preflight_blocker(app, app->selected_game_index)
            : NULL;
        if (blocker != NULL) {
            snprintf(next_preflight_code, sizeof(next_preflight_code), "%s",
                     blocker->code[0] ? blocker->code : "unknown");
            snprintf(next_preflight_detail, sizeof(next_preflight_detail), "%.639s",
                     blocker->message[0] ? blocker->message : "unknown");
            for (char *q = next_preflight_detail; *q; q++) if (*q == ' ') *q = '_';
        }
    }
    /* The selected title's program input from its last build check (#308). */
    const PlayerInputReport *selected_input = selected != NULL
        ? player_app_package_build_input(app, app->selected_game_index) : NULL;
    /* The error card's words as single tokens (spaces become underscores). */
    char error_title[sizeof(app->last_error.title)];
    char error_badge[64];
    char error_retry[32];
    const char *retry_label = player_error_retry_label(&app->last_error);
    snprintf(error_title, sizeof(error_title), "%s",
             app->last_error.title[0] ? app->last_error.title : "none");
    snprintf(error_badge, sizeof(error_badge), "%s", player_error_badge(&app->last_error));
    snprintf(error_retry, sizeof(error_retry), "%s", retry_label ? retry_label : "none");
    for (char *q = error_title; *q; q++) if (*q == ' ') *q = '_';
    for (char *q = error_badge; *q; q++) if (*q == ' ') *q = '_';
    for (char *q = error_retry; *q; q++) if (*q == ' ') *q = '_';
    const bool bad_disc_notice =
        (app->active_view == VIEW_SETUP_WIZARD &&
         strcmp(app->wizard.status_message, invalid_disc_message) == 0) ||
        (app->active_view == VIEW_ERROR &&
         strcmp(app->last_error.message, invalid_disc_message) == 0);
    /* Whether the title page's model has the line that the game may not start up (#5355). */
    const bool no_start_note =
        g_ui_test_next_ui != NULL &&
        player_ui_nk_test_route(g_ui_test_next_ui) == PLAYER_UI_ROUTE_TITLE &&
        player_ui_nk_test_no_start_note(g_ui_test_next_ui);
    bool backdrop_shown = false;
    int backdrop_index = g_ui_test_next_ui != NULL
        ? player_ui_nk_test_backdrop(g_ui_test_next_ui, &backdrop_shown) : -1;
    /* Where the focused control is drawn, so a mouse walk clicks it there. */
    NkUiRect focus_rect = {0.0f, 0.0f, 0.0f, 0.0f};
    if (g_ui_test_next_ui != NULL) (void)player_ui_nk_test_focus_rect(g_ui_test_next_ui, &focus_rect);
    if (app->disc_check.running && app->active_view == VIEW_LIBRARY) {
        (void)SDL_AtomicIncRef(&s_ui_test_disc_check_frames);
    }
    printf("[PLAYER_UI_TEST] frame=%d ticks_ms=%llu view=%s "
           "selected=%d selected_disc=%s selected_title_id=%s "
           "wizard_step=%s "
           "extracting=%d extraction_percent=%d extraction_cancel=%d error=%s "
           "bad_disc_notice=%d "
           "picker=%d package_building=%d package_cancelled=%d download_cancel=%d profile_fallback=%d "
           "controller_capturing=%d controller_conflicts=%d calibrating=%d "
           "calib_stage=%d calib_samples=%d calib_elapsed=%d "
           "pad_setup=%d:%d pad_setup_offer=%d pad_connected=%d "
           "error_details_available=%d "
           "select_binding=%d start_binding=%d circle_binding=%d profile_save_notice=%d "
           "input_scope=%s input_titles=%d input_notice=%d "
           "input_device=%s start_key=%d key_note=%d "
           "aim_open=%d aim_mouse=%d aim_speed=%d aim_smoothing=%d aim_invert=%d%d "
           "aim_buttons=%d second_open=%d second_stick=%d,%d,%d,%d second_points=%d,%d "
           "selected_experimental=%d selected_prepared=%d selected_staged=%d "
           "selected_runtime=%d selected_package_status=%d "
           "selected_package_check_failed=%d games=%d "
           "package_status_thread_attempts=%u "
           "titles_pending=%d titles_failed=%d titles_unclaimed=%d "
           "prereq_items=%zu prereq_bytes=%llu game_running=%d build_stage=%d "
           "running=%d pixels=%016llx "
           "render_ns=%llu package_validations=%llu "
           "developer_mode=%d online_play=%d online_play_server=%s "
           "dev_log_lines=%zu next_primary=%d next_primary_label=%s next_detail=%s "
           "next_preflight=%s next_preflight_code=%s next_preflight_detail=%s "
           "next_preflight_action=%s next_build_built=%d next_build_checking=%d next_build_details=%d "
           "next_at_root=%d next_route=%d "
           "error_title=%s error_badge=%s error_retry=%s error_copied=%d "
           "next_package=%d next_expect=%s launch_pending=%d next_focus=%u "
           "next_focus_rect=%d,%d,%d,%d "
           "outdated=%d outdated_scanned=%d rebuild_prompt=%d rebuild_banner=%d "
           "rebuild_reminder=%d rebuild_queue=%d rebuild_queue_active=%d "
           "rebuild_queue_paused=%d prompt_version=%s "
           "input_class=%s input_files=%zu next_input_class=%s next_input_files=%zu "
           "backdrop=%d backdrop_shown=%d disc_check=%d drop_pending=%zu drop_notice=%s collection_skipped=%zu looking_found=%zu review_selected=%zu collection_added=%zu "
           "music=%s game_music=%s inspect_layout=%d script_step=%u presented=%d font_bytes=%zu "
           "online_play_consented=%d cover_art=%d cheats=%d achievements=%d "
           "news=%d news_count=%zu no_start_note=%d started_ms=%llu build_disc_check=%d\n",
           frame_number, (unsigned long long)SDL_GetTicks(),
           player_ui_test_view_name(app->active_view),
           app->selected_game_index,
           selected ? selected->disc_id : "NONE",
           selected ? selected->title_id : "NONE",
           player_ui_test_wizard_step_name(app->wizard.step),
           app->wizard.is_extracting ? 1 : 0, app->wizard.extraction_percent,
           player_app_wizard_cancel_requested(app) ? 1 : 0,
           app->last_error.error_code[0] ? app->last_error.error_code : "NONE",
           bad_disc_notice ? 1 : 0,
           app->request_file_picker ||
                   (s_ui_test_open_picker.callback && s_ui_test_open_picker_is_disc) ? 1 : 0,
           app->build_session.is_building ? 1 : 0,
           app->build_session.is_cancelled ? 1 : 0,
           app->prerequisites.cancel_requested ? 1 : 0,
           app->input_settings.has_load_diagnostic ? 1 : 0,
           input_settings_is_capturing(&app->input_settings) ? 1 : 0,
           input_settings_has_conflicts(&app->input_settings) ? 1 : 0,
           input_settings_is_calibrating(&app->input_settings) ? 1 : 0,
           (int)app->input_settings.calib.stage, app->input_settings.calib.sample_count,
           app->input_settings.calib.elapsed_ms,
           (int)app->input_settings.pad_setup.stage, app->input_settings.pad_setup.step,
           (int)app->input_settings.pad_setup_offer, app->settings.controller_connected ? 1 : 0,
           app->last_error.details[0] ? 1 : 0,
           app->input_settings.profile.psp_buttons[INPUT_CONTROL_BTN_SELECT].primary.index,
           app->input_settings.profile.psp_buttons[INPUT_CONTROL_BTN_START].primary.index,
           app->input_settings.profile.psp_buttons[INPUT_CONTROL_BTN_CIRCLE].primary.index,
           app->input_settings.has_save_diagnostic ? 1 : 0,
           input_settings_is_title_scope(&app->input_settings)
               ? input_settings_scope_label(&app->input_settings) : "global",
           app->input_settings.file.title_count,
           app->input_profile_notice[0] ? 1 : 0,
           app->input_settings.device == INPUT_DEVICE_KEYBOARD ? "keyboard" : "controller",
           app->input_settings.profile.psp_keys[INPUT_CONTROL_BTN_START].primary,
           app->input_settings.note[0] ? 1 : 0,
           input_settings_aim_is_open(&app->input_settings) ? 1 : 0,
           app->input_settings.profile.aim.mouse ? 1 : 0,
           (int)app->input_settings.profile.aim.sensitivity,
           (int)app->input_settings.profile.aim.smoothing,
           app->input_settings.profile.aim.invert_x ? 1 : 0,
           app->input_settings.profile.aim.invert_y ? 1 : 0,
           app->input_settings.profile.aim.second_stick ? 1 : 0,
           input_settings_second_stick_is_open(&app->input_settings) ? 1 : 0,
           (int)app->input_settings.profile.second_stick.control[0],
           (int)app->input_settings.profile.second_stick.control[1],
           (int)app->input_settings.profile.second_stick.control[2],
           (int)app->input_settings.profile.second_stick.control[3],
           (int)app->input_settings.profile.second_stick.deadzone,
           (int)app->input_settings.profile.second_stick.threshold,
           selected && selected->is_experimental ? 1 : 0,
           selected && selected->is_prepared ? 1 : 0,
           selected && selected->assets_staged ? 1 : 0,
           selected && player_app_cached_game_has_runtime(app, selected) ? 1 : 0,
           (int)package_status,
           selected && player_app_runtime_package_check_failed(app, selected) ? 1 : 0,
           app->game_count,
           g_ui_test_package_status_thread_create_attempts,
           titles_pending, titles_failed, titles_unclaimed,
           app->prerequisites.items.count,
           (unsigned long long)app->prerequisites.total_bytes,
           app->is_game_running ? 1 : 0,
           (int)app->build_session.current_stage,
           running ? 1 : 0,
           (unsigned long long)player_ui_test_frame_hash(renderer),
           (unsigned long long)render_elapsed_ns,
           (unsigned long long)validation_calls,
           app->settings.developer_mode ? 1 : 0,
           app->settings.online_play ? 1 : 0,
           app->settings.online_play_server[0] ? app->settings.online_play_server : "none",
           player_dev_log_count(app), next_primary, next_primary_label, next_detail,
           next_preflight, next_preflight_code, next_preflight_detail,
           next_preflight_action,
           app->active_view == VIEW_BUILDING_PACKAGE && g_ui_test_next_ui != NULL
               ? player_ui_nk_test_build_built(g_ui_test_next_ui) : -1,
           app->active_view == VIEW_BUILDING_PACKAGE && g_ui_test_next_ui != NULL
               ? player_ui_nk_test_build_checking(g_ui_test_next_ui) : -1,
           app->active_view == VIEW_BUILDING_PACKAGE && g_ui_test_next_ui != NULL
               ? player_ui_nk_test_build_details(g_ui_test_next_ui) : -1,
           g_ui_test_next_ui != NULL ? (player_ui_nk_at_library_root(g_ui_test_next_ui) ? 1 : 0) : -1,
           g_ui_test_next_ui != NULL ? player_ui_nk_test_route(g_ui_test_next_ui) : -1,
           error_title, error_badge, error_retry,
           app->last_error.details_copied ? 1 : 0,
           next_package, next_expect, app->launch_pending ? 1 : 0,
           g_ui_test_next_ui != NULL ? player_ui_nk_test_focus(g_ui_test_next_ui) : 0u,
           (int)focus_rect.x, (int)focus_rect.y, (int)focus_rect.w, (int)focus_rect.h,
           player_app_outdated_count(app), app->outdated.scanned ? 1 : 0,
           player_app_rebuild_prompt_visible(app) ? 1 : 0,
           player_app_rebuild_banner_visible(app) ? 1 : 0,
           player_app_rebuild_reminder_visible(app) ? 1 : 0,
           app->rebuild_queue.count, app->rebuild_queue.active ? 1 : 0,
           app->rebuild_queue.paused ? 1 : 0,
           app->settings.rebuild_prompt_version[0] ? app->settings.rebuild_prompt_version
                                                   : "none",
           player_input_class_name(app->wizard.preflight.input.input_class),
           app->wizard.preflight.input.files_needed,
           selected_input ? player_input_class_name(selected_input->input_class) : "none",
           selected_input ? selected_input->files_needed : (size_t)0,
           backdrop_index, backdrop_shown ? 1 : 0, app->disc_check.running ? 1 : 0,
           app->drop_count > app->drop_next ? app->drop_count - app->drop_next : (size_t)0,
           !app->drop_notice[0] ? "none"
               : strstr(app->drop_notice, "being set up") ? "busy" : "summary",
           app->collection.phase == PLAYER_COLLECTION_REVIEW ? app->collection.skipped : (size_t)0,
           app->collection.phase == PLAYER_COLLECTION_LOOKING ? app->collection.found : (size_t)0,
           app->collection.phase == PLAYER_COLLECTION_REVIEW ? app->collection.selected : (size_t)0,
           app->collection.phase == PLAYER_COLLECTION_RESULT ? app->collection.added : (size_t)0,
           player_ui_nk_music_state_name(g_ui_test_next_ui),
           player_ui_nk_snd0_state_name(g_ui_test_next_ui),
           app->dev_log.inspect_layout ? 1 : 0, script_step,
           player_ui_nk_last_presented(g_ui_test_next_ui) ? 1 : 0,
           player_ui_nk_test_font_bytes(g_ui_test_next_ui),
           player_app_online_play_consented(&app->settings) ? 1 : 0,
           app->settings.download_cover_art ? 1 : 0, app->settings.cheats ? 1 : 0,
           app->settings.achievements_enabled ? 1 : 0, app->settings.online_news ? 1 : 0,
           app->news_feed.count,
           no_start_note ? 1 : 0, (unsigned long long)(started_ns / 1000000u),
           app->build_session.checking_disc ? 1 : 0);

    /* RetroAchievements (#1316): its status line each time it changes, in hex so every byte
       reads back exactly. A UI regression run refuses the feature's actions unless
       NK_UI_TEST_ACH_DIR names its answers (#4760), and this is where a test reads what it did. */
    static char last_achievements_status[sizeof(app->achievements_status)];
    const char *achievements_line = player_app_achievements_status_line(app);
    if (strcmp(last_achievements_status, achievements_line) != 0) {
        snprintf(last_achievements_status, sizeof(last_achievements_status), "%s",
                 achievements_line);
        /* One call for the whole line: the request's own thread prints its line meanwhile, and
           between two pieces it cut the status short or off (#5518). */
        char status_hex[2u * sizeof(app->achievements_status) + 1u] = "";
        for (size_t i = 0; last_achievements_status[i] != '\0'; i++) {
            snprintf(status_hex + 2u * i, 3u, "%02x",
                     (unsigned)(unsigned char)last_achievements_status[i]);
        }
        printf("[PLAYER_UI_TEST] achievements frame=%d enabled=%d status_hex=%s\n", frame_number,
               app->settings.achievements_enabled ? 1 : 0, status_hex);
    }

    /* Sign out's question while it is open: how many unlocks it says are not sent yet (#5595). */
    static size_t last_unsent = SIZE_MAX;
    const size_t unsent = app->achievements_sign_out_asked ? app->achievements_unsent : SIZE_MAX;
    if (unsent != last_unsent) {
        if (unsent != SIZE_MAX) printf("[PLAYER_UI_TEST] sign_out_question unsent=%zu\n", unsent);
        last_unsent = unsent;
    }

    if (g_ui_test_next_ui != NULL) {
        /* The nickname editor (#2197) while it is open: what it holds, in hex so a
           space or any byte reads back exactly, and the count it shows. */
        char count[32];
        const char *nickname = player_ui_nk_test_nickname(g_ui_test_next_ui, count,
                                                          sizeof(count));
        if (nickname != NULL) {
            printf("[PLAYER_UI_TEST] nickname_editor frame=%d text_hex=", frame_number);
            for (size_t i = 0; nickname[i] != '\0'; i++) {
                printf("%02x", (unsigned)(unsigned char)nickname[i]);
            }
            printf(" count=%s\n", count);
        }
        static int last_nickname_refused = -1;
        int nickname_refused = player_ui_nk_test_nickname_refused(g_ui_test_next_ui) ? 1 : 0;
        if (nickname_refused != last_nickname_refused) {
            printf("[PLAYER_UI_TEST] nickname_refused frame=%d refused=%d\n", frame_number,
                   nickname_refused);
            last_nickname_refused = nickname_refused;
        }
        /* Touch as the active input, each time it changes (#4629). */
        static int last_touch = -1;
        int touch = player_ui_nk_test_touch(g_ui_test_next_ui) ? 1 : 0;
        if (touch != last_touch) {
            printf("[PLAYER_UI_TEST] touch frame=%d active=%d\n", frame_number, touch);
            last_touch = touch;
        }
        /* SDL's text input, which opens a phone's keyboard, each time it changes. */
        static int last_text_input = -1;
        int text_input = SDL_TextInputActive(SDL_GetRenderWindow(renderer)) ? 1 : 0;
        if (text_input != last_text_input) {
            printf("[PLAYER_UI_TEST] text_input frame=%d active=%d\n", frame_number, text_input);
            last_text_input = text_input;
        }
        /* What SDL is told about the system's own keyboard: 0 keeps it away, 1 brings it. */
        static char last_keyboard[8] = "auto";
        const char *keyboard_hint = SDL_GetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
        const char *keyboard = keyboard_hint != NULL ? keyboard_hint : "auto";
        if (strcmp(keyboard, last_keyboard) != 0) {
            printf("[PLAYER_UI_TEST] system_keyboard frame=%d shown=%s\n", frame_number, keyboard);
            (void)snprintf(last_keyboard, sizeof(last_keyboard), "%s", keyboard);
        }
        /* The library's find box (#2206) while it is open, in hex the same way. */
        const char *find = player_ui_nk_test_find(g_ui_test_next_ui);
        if (find != NULL) {
            printf("[PLAYER_UI_TEST] find_box frame=%d text_hex=", frame_number);
            for (size_t i = 0; find[i] != '\0'; i++) {
                printf("%02x", (unsigned)(unsigned char)find[i]);
            }
            printf("\n");
        }
        /* What the open box says of the last paste (#4542), each time it changes. */
        static const char *last_paste;
        const char *paste = player_ui_nk_test_paste(g_ui_test_next_ui);
        if (paste != NULL && (last_paste == NULL || strcmp(paste, last_paste) != 0)) {
            printf("[PLAYER_UI_TEST] paste frame=%d note=%s\n", frame_number, paste);
        }
        last_paste = paste;
        /* The library grid at its root, each time it changes: how many games it holds
           (the find box's matches while it is open), of how many, and the disc IDs of
           the titles the frame drew, in order (player_ui_nk_shown_titles). */
        if (player_ui_nk_at_library_root(g_ui_test_next_ui)) {
            static char last_grid[PLAYER_UI_SHOWN_TITLES_MAX * MAX_DISC_ID_LEN + 64];
            char grid[sizeof(last_grid)];
            int shown[PLAYER_UI_SHOWN_TITLES_MAX];
            size_t total = 0u;
            size_t matches = player_ui_nk_test_library_grid(g_ui_test_next_ui, &total);
            size_t shown_count = player_ui_nk_shown_titles(g_ui_test_next_ui, shown,
                                                           PLAYER_UI_SHOWN_TITLES_MAX);
            size_t used = (size_t)snprintf(grid, sizeof(grid), "matches=%zu total=%zu shown=",
                                           matches, total);
            for (size_t i = 0u; i < shown_count && used < sizeof(grid); i++) {
                const char *disc = shown[i] >= 0 && shown[i] < app->game_count
                    ? app->games[shown[i]].disc_id : "?";
                used += (size_t)snprintf(grid + used, sizeof(grid) - used, "%s%s",
                                         i > 0u ? "," : "", disc[0] ? disc : "?");
            }
            if (strcmp(grid, last_grid) != 0) {
                memcpy(last_grid, grid, strlen(grid) + 1u);
                printf("[PLAYER_UI_TEST] library_grid frame=%d %s\n", frame_number, grid);
            }
            /* The notice line the library drew, word for word, each time it changes. */
            static char last_notice[4u * NK_MAX_PATH + 2048u];
            const char *notice = player_ui_nk_test_library_notice(g_ui_test_next_ui);
            if (strncmp(notice, last_notice, sizeof(last_notice) - 1u) != 0) {
                snprintf(last_notice, sizeof(last_notice), "%s", notice);
                printf("[PLAYER_UI_TEST] library_notice frame=%d text=%s\n", frame_number,
                       last_notice[0] ? last_notice : "none");
            }
            /* How far right the page reaches against the layout's width, once laid out: a
               word in the notice that cannot wrap must break, not widen the page past the
               window. */
            static float last_right = -1.0f;
            static float last_width = -1.0f;
            float notice_right = 0.0f;
            float layout_width = 0.0f;
            if (last_notice[0] &&
                player_ui_nk_test_library_notice_fit(g_ui_test_next_ui, &notice_right,
                                                     &layout_width) &&
                (notice_right != last_right || layout_width != last_width)) {
                last_right = notice_right;
                last_width = layout_width;
                printf("[PLAYER_UI_TEST] library_notice_fit frame=%d right=%.1f width=%.1f\n",
                       frame_number, (double)notice_right, (double)layout_width);
            }
        }
    }

    static bool consent_items_reported = false;
    if (app->active_view == VIEW_PREREQ_CONSENT && !consent_items_reported) {
        printf("[PLAYER_UI_TEST] consent items=%zu total_bytes=%llu ids=",
               app->prerequisites.items.count,
               (unsigned long long)app->prerequisites.total_bytes);
        for (size_t i = 0; i < app->prerequisites.items.count; i++) {
            printf("%s%s", i ? "," : "", app->prerequisites.items.items[i].id);
        }
        printf("\n");
        consent_items_reported = true;
    } else if (app->active_view != VIEW_PREREQ_CONSENT) {
        consent_items_reported = false;
    }
    player_ui_test_report_pads(frame_number, app);
}

/* ---- The seam main.c calls (player_ui_test.h). Each moved here from main.c unchanged. ---- */

#include "nk_adhoc_lan_host.h"
#include "nk_platform.h"
#include "nk_psp_keystore.h"
#include "nk_shared_helpers.h"
#include "nk_title_manifest.h"
#include "update_check.h"
#include "cover_art.h"
#include "adhoc_servers.h"

/* The cache-epoch build regression deliberately defers the automatic rescan
   for one invalidation so an old post-build latch cannot be completed by a
   background job before the restarted synthetic build owns the queue. */
static bool s_ui_test_defer_cache_rescan_once;
static bool s_ui_test_drop_worker_event;
static SDL_Semaphore *s_ui_test_package_gate;
static const char *s_ui_test_package_gate_disc;
static const char *s_ui_test_catalog_reload_path;
static unsigned s_ui_test_catalog_reload_count;
static unsigned s_ui_test_catalog_reload_completed;
static bool s_ui_test_catalog_reload_started;
static bool s_ui_test_catalog_reload_failed;

/* ENHANCEMENT_ARRIVES: <data root>/enhancements/<disc>-60hz.json for the game's library title
   id, the file a user copies in (docs/ENHANCEMENT_CONTRACT.md section 9.4). */
static bool player_ui_test_write_enhancement(const PlayerApp *app, const char *disc_id) {
    char root[NK_MAX_PATH];
    char folder[NK_MAX_PATH];
    char path[NK_MAX_PATH];
    char leaf[MAX_DISC_ID_LEN];
    const GameRecord *game = NULL;
    for (int i = 0; i < app->game_count && i < MAX_LIBRARY_GAMES; i++) {
        if (strcmp(app->games[i].disc_id, disc_id) == 0) game = &app->games[i];
    }
    if (!game || !game->title_id[0] || !player_app_data_root(app, root, sizeof(root))) {
        return false;
    }
    snprintf(leaf, sizeof(leaf), "%s", disc_id);
    for (char *c = leaf; *c; c++) {
        if (*c >= 'A' && *c <= 'Z') *c = (char)(*c - 'A' + 'a');
    }
    int n = snprintf(folder, sizeof(folder), "%s/enhancements", root);
    if (n < 0 || (size_t)n >= sizeof(folder) || !nk_platform_mkdir_p(folder)) return false;
    n = snprintf(path, sizeof(path), "%s/%s-60hz.json", folder, leaf);
    if (n < 0 || (size_t)n >= sizeof(path)) return false;
    FILE *f = nk_fopen_utf8(path, "wb");
    if (!f) return false;
    int wrote = fprintf(f, "{\"id\": \"fixture-60hz\", \"target_title_id\": \"%s\"}",
                        game->title_id);
    return (fclose(f) == 0) & (wrote > 0);
}

void player_ui_test_init(PlayerUiTest *t) {
    memset(t, 0, sizeof(*t));
    const char *port = getenv("NK_UI_TEST_HTTP_PORT");
    if (port && getenv("NK_UI_TEST_NATIVE_HTTP")) {
        char *end;
        long number = strtol(port, &end, 10);
        if (*end == '\0' && number > 0 && number <= 65535)
            package_builder_test_http_loopback((unsigned short)number);
    }
    s_ui_test_main_thread = SDL_GetCurrentThreadID();
    t->events = "";
    t->wait_package_status_target = NK_RUNTIME_PACKAGE_UNKNOWN;
    t->wait_view_mask = player_ui_test_view_bit(VIEW_LIBRARY);
}

bool player_ui_test_parse_arg(PlayerUiTest *t, const char *arg) {
    if (strncmp(arg, "--ui-test-events=", 17) == 0) {
        t->events = arg + 17;
        t->mode = true;
    } else if (strncmp(arg, "--ui-test-screenshot=", 21) == 0) {
        t->screenshot_path = arg + 21;
        t->mode = true;
    } else if (strncmp(arg, "--ui-test-error-code=", 21) == 0) {
        t->error_code = arg + 21;
        t->mode = true;
    } else if (strncmp(arg, "--ui-test-iso-path=", 19) == 0) {
        t->iso_path = arg + 19;
        t->mode = true;
    } else if (strcmp(arg, "--ui-test-wait-background") == 0) {
        t->wait_background = true;
        t->mode = true;
    } else if (strncmp(arg, "--ui-test-catalog-reload-path=", 30) == 0) {
        s_ui_test_catalog_reload_path = arg + 30;
        t->mode = true;
    } else if (strncmp(arg, "--ui-test-catalog-reload-count=", 31) == 0) {
        uint64_t count = 0;
        if (!player_ui_test_parse_positive_u64(arg + 31, &count) || count > 1024) {
            fprintf(stderr, "[PLAYER_UI_TEST] invalid catalog reload count.\n");
            t->failed = true;
        } else {
            s_ui_test_catalog_reload_count = (unsigned)count;
        }
        t->mode = true;
    } else {
        return false;
    }
    return true;
}

void player_ui_test_check_environment(PlayerUiTest *t) {
    if (t->mode && getenv("NK_UI_TEST_ANDROID_HOST")) nk_platform_test_set_host_kind(NK_HOST_ANDROID);
    s_ui_test_package_gate_disc = t->mode ? getenv("NK_UI_TEST_PACKAGE_GATE_DISC") : NULL;
    if (s_ui_test_package_gate_disc) {
        s_ui_test_package_gate = SDL_CreateSemaphore(0);
        if (!s_ui_test_package_gate) {
            fprintf(stderr, "[PLAYER_UI_TEST] cannot hold package worker: %s\n", SDL_GetError());
            t->failed = true;
        }
    }
    {
        const char *fake_running = getenv("NK_UI_TEST_GAME_RUNNING");
        t->fake_game_running = t->mode && fake_running && fake_running[0];
    }
    const char *fail_package_thread_at =
        getenv("NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_AT");
    if (t->mode && fail_package_thread_at) {
        if (!player_ui_test_parse_fail_attempts(fail_package_thread_at)) {
            fprintf(stderr,
                    "[PLAYER_UI_TEST] invalid package status thread fail attempt.\n");
            t->failed = true;
        }
    }
    const char *fail_package_thread_for =
        getenv("NK_UI_TEST_FAIL_PACKAGE_STATUS_THREAD_CREATE_FOR");
    if (t->mode && fail_package_thread_for &&
        !player_ui_test_parse_fail_titles(fail_package_thread_for)) {
        fprintf(stderr,
                "[PLAYER_UI_TEST] invalid package status thread fail title.\n");
        t->failed = true;
    }
    if (t->mode && getenv("NK_UI_TEST_DROP_WORKER_EVENT")) {
        /* Model SDL refusing a worker completion push, so the launcher's
           reclaim path is exercised by the same harness that drives the real
           event loop. */
        s_ui_test_drop_worker_event = true;
    }
    /* NK_UI_TEST_STICK_ROOM=<size>,<free>: the bytes the shared stick holds and its drive has
       free, which the Saves page then shows (#5716). */
    const char *stick_room = t->mode ? getenv("NK_UI_TEST_STICK_ROOM") : NULL;
    if (stick_room) {
        unsigned long long stick_size = 0u, drive_free = 0u;
        if (sscanf(stick_room, "%llu,%llu", &stick_size, &drive_free) != 2 || stick_size == 0u) {
            fprintf(stderr, "[PLAYER_UI_TEST] NK_UI_TEST_STICK_ROOM is not <size>,<free>.\n");
            t->failed = true;
        }
        player_saves_test_stick_room(stick_size, drive_free);
    }
    /* NK_UI_TEST_OPEN_FOLDER=<path>: the host's Open folder on that path, once,
       and what it reported (a missing folder must not read as opened). */
    const char *open_folder = getenv("NK_UI_TEST_OPEN_FOLDER");
    if (t->mode && open_folder && open_folder[0]) {
        bool opened = player_host_open_folder(open_folder);
        printf("[PLAYER_UI_TEST] open_folder ok=%d error=%s\n", opened ? 1 : 0,
               opened ? "" : SDL_GetError());
        fflush(stdout);
    }
    if ((s_ui_test_catalog_reload_count > 0) !=
        (s_ui_test_catalog_reload_path &&
         s_ui_test_catalog_reload_path[0])) {
        fprintf(stderr, "[PLAYER_UI_TEST] catalog reload path/count must be paired.\n");
        t->failed = true;
    }
    if (t->mode) setvbuf(stdout, NULL, _IONBF, 0);
}

/* The UI test points a card at its synthetic image, and the card's own library
   record with it: the library tells two images of a disc ID apart by their
   files, so a card and its record must name the same one. */
static void ui_test_set_card_image(PlayerApp *app, int index, const char *iso_path) {
    GameRecord *card = &app->games[index];
    for (int j = 0; j < app->library.count; j++) {
        NkGameEntry *record = &app->library.entries[j];
        if (strcmp(record->disc_id, card->disc_id) == 0 &&
            strcmp(record->iso_path, card->iso_path) == 0) {
            snprintf(record->iso_path, sizeof(record->iso_path), "%s", iso_path);
        }
    }
    snprintf(card->iso_path, sizeof(card->iso_path), "%s", iso_path);
}

/* ---- the sample badges of the RetroAchievements fixture (#1316) ---------------------- */

static uint32_t ui_test_png_crc(const uint8_t *p, size_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static size_t ui_test_png_put32(uint8_t *out, size_t at, uint32_t v) {
    out[at] = (uint8_t)(v >> 24);
    out[at + 1] = (uint8_t)(v >> 16);
    out[at + 2] = (uint8_t)(v >> 8);
    out[at + 3] = (uint8_t)v;
    return at + 4u;
}

static size_t ui_test_png_chunk(uint8_t *out, size_t at, const char *type, const uint8_t *data,
                                size_t n) {
    at = ui_test_png_put32(out, at, (uint32_t)n);
    const size_t start = at;
    memcpy(out + at, type, 4u);
    at += 4u;
    if (n) memcpy(out + at, data, n);
    at += n;
    return ui_test_png_put32(out, at, ui_test_png_crc(out + start, n + 4u));
}

/* A 64 x 64 badge drawn here: a tinted tile with a ball and its seam, grey when locked, the
   pixels of a PNG stored without compression and decoded by nk_ui_image_decode_png within a
   badge's limits, as src/player/main.c decodes a fetched one. damaged cuts the picture's data
   short, so the decode fails and the row keeps the page's own icon. */
static bool ui_test_sample_badge(NkUiImage *out, unsigned index, bool locked, bool damaged) {
    enum { SIDE = 64, ROW = 1 + SIDE * 4, RAW = SIDE * ROW };
    static const uint8_t tints[][3] = {{0x2Au, 0x6Fu, 0xD4u}, {0xD4u, 0x6Au, 0x2Au},
                                       {0x2Au, 0xA8u, 0x6Au}, {0x8Au, 0x3Au, 0xC4u}};
    static uint8_t idat[RAW + 11];
    static uint8_t png[RAW + 128];
    const uint8_t *tint = tints[index % 4u];
    size_t n = 0u;
    idat[n++] = 0x78u;
    idat[n++] = 0x01u;
    idat[n++] = 0x01u;
    idat[n++] = (uint8_t)(RAW & 0xFF);
    idat[n++] = (uint8_t)(RAW >> 8);
    idat[n++] = (uint8_t)(~(unsigned)RAW & 0xFFu);
    idat[n++] = (uint8_t)((~(unsigned)RAW >> 8) & 0xFFu);
    const size_t data = n;
    for (int y = 0; y < SIDE; y++) {
        idat[n++] = 0u;
        for (int x = 0; x < SIDE; x++) {
            const int dx = x - 32, dy = y - 34;
            const int d2 = dx * dx + dy * dy;
            /* The seam: two arcs across the ball. */
            const int sx = dx + 26, sx2 = dx - 26;
            const bool seam = (sx * sx + dy * dy >= 17 * 17 && sx * sx + dy * dy <= 20 * 20) ||
                              (sx2 * sx2 + dy * dy >= 17 * 17 && sx2 * sx2 + dy * dy <= 20 * 20);
            uint8_t r = (uint8_t)(tint[0] * (96 - y / 2) / 96);
            uint8_t g = (uint8_t)(tint[1] * (96 - y / 2) / 96);
            uint8_t b = (uint8_t)(tint[2] * (96 - y / 2) / 96);
            if (d2 <= 20 * 20) {
                r = seam ? 0xF4u : 0xD8u;
                g = seam ? 0xF4u : 0xE8u;
                b = seam ? 0xF0u : 0x3Cu;
            }
            if (locked) {
                const uint8_t grey = (uint8_t)((r * 3u + g * 6u + b) / 10u / 2u + 24u);
                r = g = b = grey;
            }
            idat[n++] = r;
            idat[n++] = g;
            idat[n++] = b;
            idat[n++] = 0xFFu;
        }
    }
    uint32_t a = 1u, s2 = 0u;
    for (size_t i = data; i < n; i++) {
        a = (a + idat[i]) % 65521u;
        s2 = (s2 + a) % 65521u;
    }
    n = ui_test_png_put32(idat, n, (s2 << 16) | a);
    uint8_t ihdr[13] = {0, 0, 0, SIDE, 0, 0, 0, SIDE, 8, 6, 0, 0, 0};
    static const uint8_t signature[8] = {0x89u, 'P', 'N', 'G', '\r', '\n', 0x1Au, '\n'};
    memcpy(png, signature, sizeof(signature));
    size_t at = ui_test_png_chunk(png, sizeof(signature), "IHDR", ihdr, sizeof(ihdr));
    at = ui_test_png_chunk(png, at, "IDAT", idat, damaged ? n / 2u : n);
    at = ui_test_png_chunk(png, at, "IEND", NULL, 0u);
    const NkUiImageLimits limits = {NK_ACH_BADGE_MAX_BYTES, NK_ACH_BADGE_MAX_SIDE,
                                    NK_ACH_BADGE_MAX_SIDE};
    return nk_ui_image_decode_png(png, at, &limits, out) == NK_UI_IMAGE_OK;
}

static void ui_test_tools_progress(PlayerApp *app) {
    /* Hold the download between bootstrap and fetch. No network or child. */
    player_app_prereq_accept(app, false);
    app->prerequisite_job_started = true;
    player_app_prereq_update_progress(app, "Synthetic tool", 30, 100, 30, 100);
}

void player_ui_test_prepare_app(PlayerUiTest *t, PlayerApp *app) {
    if (t->iso_path && app->selected_game_index >= 0 &&
        app->selected_game_index < app->game_count) {
        ui_test_set_card_image(app, app->selected_game_index, t->iso_path);
    }
    const char *bind_test_eboot = getenv("NK_UI_TEST_BIND_EBOOT");
    if (t->mode && t->iso_path && bind_test_eboot &&
        strcmp(bind_test_eboot, "1") == 0 &&
        app->selected_game_index >= 0 && app->selected_game_index < app->game_count) {
        GameRecord *game = &app->games[app->selected_game_index];
        snprintf(game->selected_executable, sizeof(game->selected_executable),
                 "EBOOT.BIN");
        game->executable_eboot_kind = NK_ISO_EXEC_MIPS_ELF32;
        game->executable_selection = NK_ISO_EXEC_SELECTION_EBOOT;
    }
    if (t->iso_path) {
        for (int i = 0; i < app->game_count; i++) {
            if (strcmp(app->games[i].disc_id, "TEST00006") == 0) {
                ui_test_set_card_image(app, i, t->iso_path);
            }
        }
    }
    {
        /* A save of the first game that its last run could not use, in its own folder (#4850). */
        const char *refused = t->mode ? getenv("NK_UI_TEST_REFUSED_SAVE") : NULL;
        if (refused && refused[0] && app->game_count > 0) {
            PlayerRefusedSave *save = &app->refused_saves[app->refused_save_count++];
            snprintf(save->disc_id, sizeof(save->disc_id), "%s", app->games[0].disc_id);
            snprintf(save->name, sizeof(save->name), "%s", refused);
        }
    }
    if (t->fake_game_running) {
        /* "1": some game runs. A disc ID names the running game, whose window
           is up; "starting:<disc ID>" is that game before its window opens, and
           "stopping:<disc ID>" is it stopped before that window (the start limit),
           with its program still ending. */
        const char *fake = getenv("NK_UI_TEST_GAME_RUNNING");
        bool starting = strncmp(fake, "starting:", 9) == 0;
        bool stopping = strncmp(fake, "stopping:", 9) == 0;
        const char *disc = starting || stopping ? fake + 9 : fake;
        app->is_game_running = true;
        if (stopping) app->game_stop = PLAYER_GAME_STOP_REQUESTED;
        if (strcmp(disc, "1") != 0) {
            snprintf(app->launch_session.disc_id, sizeof(app->launch_session.disc_id),
                     "%s", disc);
            /* A launch carries the disc's title, as nk_launch_prepare_session
               copies it from the library record. */
            int running_index = player_app_find_game_by_disc_id(app, disc);
            if (running_index >= 0) {
                snprintf(app->launch_session.game_title,
                         sizeof(app->launch_session.game_title), "%s",
                         app->games[running_index].title_name);
                snprintf(app->running_iso_path, sizeof(app->running_iso_path), "%s",
                         app->games[running_index].iso_path);
            }
            app->child_window_ready = !starting && !stopping;
            app->child_first_frame = !starting && !stopping;
        }
    }
    /* A running game or a bound executable has completed library discovery. */
    if (t->fake_game_running || (t->mode && bind_test_eboot && strcmp(bind_test_eboot, "1") == 0)) {
        player_app_refresh_title_enhancements(app);
    }
    /* NK_UI_TEST_RECORDING=<disc ID>: that game's last recorded session was cut short (#4969), so
       its page shows the result, the file and what the file holds. The path is made up and as
       long as a real one; no file is read. */
    const char *recording = t->mode ? getenv("NK_UI_TEST_RECORDING") : NULL;
    if (recording && recording[0]) {
        const int recorded = player_app_find_game_by_disc_id(app, recording);
        if (recorded >= 0) app->recording_game = player_game_identity(&app->games[recorded]);
        snprintf(app->recording_path, sizeof(app->recording_path),
                 "/games/nakagawa/data/logs/recordings/%s-20261223-120000.nkrec", recording);
        app->recording_state = PLAYER_RECORDING_CUT_SHORT;
        app->recording_bytes = 12u * 1024u * 1024u;
    }
    /* RetroAchievements' signed-in states for the pictures of its rows and its title card
       (#1316). A UI regression run reaches no server, so the state is set here: "signed-in"
       is an account with no set loaded; "list:<disc ID>" adds a Casual Mode set of eight
       synthetic achievements for that title, as the player lists one. */
    const char *achievements = t->mode ? getenv("NK_UI_TEST_ACHIEVEMENTS") : NULL;
    if (achievements && achievements[0]) {
        app->achievements_store_available = true;
        app->achievements_signed_in = true;
        snprintf(app->achievements_account, sizeof(app->achievements_account), "%s",
                 "SampleAccount");
        snprintf(app->achievements_status, sizeof(app->achievements_status), "%s",
                 "Signed in.");
        /* The synthetic game starts with the account already signed in (#5729). */
        if (t->fake_game_running && app->settings.achievements_enabled) {
            int index = player_app_find_game_by_disc_id(app, app->launch_session.disc_id);
            player_app_set_achievements_start_status(app, player_app_achievements_block(app, index));
        }
        if (strncmp(achievements, "list:", 5) == 0) {
            /* Twelve, three unlocked, listed as the player lists a set: the unlocked first.
               The longest title is 60 characters. */
            static const struct {
                bool unlocked;
                unsigned points;
                const char *title;
                const char *description;
                int badge; /* 0: none, the page draws its own icon; 1: a picture; 2: damaged */
            } k_set[] = {
                {true, 5u, "First Steps", "Win your first rally in any mode.", 1},
                {true, 10u, "Warm-Up Rally", "Keep a rally going for twenty shots in practice.", 1},
                {true, 5u, "Practice Makes Perfect", "Finish every lesson in the tennis school.", 2},
                {false, 10u, "Straight Sets", "Win a match without dropping a set.", 1},
                {false, 25u, "Comeback from Love-Forty",
                 "Win a game on your own serve after trailing love-forty.", 1},
                {false, 25u, "Every Court in One Season",
                 "Play a match on every court in a single season.", 0},
                {false, 50u, "Champion of the Hot Shots Cup, Undefeated on Every Surface",
                 "Win the Hot Shots Cup without losing a match on any surface, from the first "
                 "round to the final.", 0},
                {false, 100u, "Grand Slam", "Win all four major tournaments in one season.", 1},
                {false, 10u, "Ace Machine", "Serve ten aces in one match.", 0},
                {false, 10u, "Net Rusher", "Win fifty points at the net.", 0},
                {false, 25u, "Doubles Partners", "Win a doubles tournament with any partner.", 0},
                {false, 50u, "Golden Racket", "Unlock every racket in the shop.", 0},
            };
            /* The badge pictures: project-drawn PNGs made here and decoded as the player
               decodes a fetched badge, a damaged one among them that falls back to the
               page's own icon. No RetroAchievements picture is used. */
            static NkUiImage badges[sizeof(k_set) / sizeof(k_set[0])];
            const size_t count = sizeof(k_set) / sizeof(k_set[0]);
            unsigned decoded = 0u, refused = 0u;
            app->achievements_list_loaded = true;
            snprintf(app->achievements_list_disc_id, sizeof(app->achievements_list_disc_id),
                     "%s", achievements + 5);
            memset(app->achievements_list, 0, sizeof(app->achievements_list));
            app->achievements_unlocked = 0u;
            app->achievements_points_unlocked = 0u;
            app->achievements_points_total = 0u;
            for (size_t i = 0; i < count && i < PLAYER_ACHIEVEMENTS_LIST_MAX; i++) {
                PlayerAchievementRow *row = &app->achievements_list[i];
                snprintf(row->title, sizeof(row->title), "%s", k_set[i].title);
                snprintf(row->description, sizeof(row->description), "%s",
                         k_set[i].description);
                row->points = k_set[i].points;
                row->unlocked = k_set[i].unlocked;
                if (k_set[i].badge) {
                    snprintf(row->badge_name, sizeof(row->badge_name), "%u", 70001u + (unsigned)i);
                    if (ui_test_sample_badge(&badges[i], (unsigned)i, !row->unlocked,
                                             k_set[i].badge == 2)) {
                        row->badge = &badges[i];
                        decoded++;
                    } else {
                        refused++;
                    }
                }
                app->achievements_points_total += k_set[i].points;
                if (row->unlocked) {
                    app->achievements_unlocked++;
                    app->achievements_points_unlocked += k_set[i].points;
                }
            }
            app->achievements_list_count = count;
            app->achievements_list_total = count;
            printf("[PLAYER_UI_TEST] achievements_badge_fixture decoded=%u refused=%u\n",
                   decoded, refused);
            snprintf(app->achievements_status, sizeof(app->achievements_status), "%s",
                     "12 achievements available.");
        }
    } else if (t->mode && player_ui_test_achievements_from_files()) {
        /* NK_UI_TEST_ACH_DIR (#4760): the client runs against that folder's files and keeps
           its token in this run's memory, so the switch is offered on any PC, signed out. */
        app->achievements_store_available = true;
        snprintf(app->achievements_status, sizeof(app->achievements_status), "%s",
                 "Sign in to connect.");
    }
    /* One line of a session's event file, as if a game had just written it. */
    const char *event_line = getenv("NK_UI_TEST_SESSION_EVENT");
    if (t->mode && event_line) player_app_consume_render_path_line(app, event_line);
    const char *tools = getenv("NK_UI_TEST_TOOLS");
    if (t->mode && tools && strcmp(tools, "progress-after-library") != 0 &&
        player_app_prereq_begin(app, 0, false, true) &&
        strcmp(tools, "progress") == 0) {
        ui_test_tools_progress(app);
    }
    if (t->mode && getenv("NK_UI_TEST_QUEUE_TOOLS_CANCELLED") && app->game_count >= 2 &&
        player_app_prereq_begin(app, 0, false, true)) {
        /* #4733: what the build queue's own start leaves on Windows when its first game has
           no build tools: that entry active with no build, and the tools question for it.
           Back on the question cancels it, and the queue's next step pauses the queue. No
           build or download runs. */
        PlayerRebuildQueue *queue = &app->rebuild_queue;
        memset(queue, 0, sizeof(*queue));
        for (int i = 0; i < 2; i++) {
            snprintf(queue->entries[i].disc_id, sizeof(queue->entries[i].disc_id), "%.*s",
                     (int)sizeof(queue->entries[i].disc_id) - 1, app->games[i].disc_id);
            queue->entries[i].state = i == 0 ? PLAYER_REBUILD_ACTIVE : PLAYER_REBUILD_PENDING;
            queue->entries[i].kind = PLAYER_QUEUE_BUILD;
        }
        queue->count = 2;
        queue->active = true;
        app->prerequisites.from_queue = true;
        player_app_prereq_cancel(app);
        printf("[PLAYER_UI_TEST] queue_tools_cancelled first=%s second=%s phase=%d\n",
               queue->entries[0].disc_id, queue->entries[1].disc_id,
               (int)app->prerequisites.phase);
    }
    if (t->error_code) {
        if (strcmp(t->error_code, "CLI_NOT_FOUND") == 0) {
            player_app_set_cli_not_found_error(app, "Back to library",
                                               VIEW_LIBRARY);
        } else if (strcmp(t->error_code, "RUNTIME_SEMANTIC_BOUNDARY") == 0 ||
                   strcmp(t->error_code, "RUNTIME_PREMATURE_EXIT") == 0 ||
                   strcmp(t->error_code, "RUNTIME_ERROR_EXIT") == 0) {
            /* The cards a finished game session shows (#1282), from a synthetic
               stop of the first library game. */
            const char *disc = app->game_count > 0 ? app->games[0].disc_id : "";
            static const char stop_event[] =
                "BOOT_EVENT phase=stop reason=semantic-boundary "
                "boundary=unsupported-import-scenetinetinit issue=4323";
            player_dev_log_add(app, "runtime", "%s", stop_event);
            /* The run's output, kept as logs/game-<disc>-last.txt as a real
               stop keeps it (#1303); the report reads its boot events there. */
            char logs_dir[NK_MAX_PATH];
            char run_log[NK_MAX_PATH + 64] = "";
            if (disc[0] && nk_platform_get_path(NK_PATH_LOGS, logs_dir, sizeof(logs_dir)) &&
                snprintf(run_log, sizeof(run_log), "%s%cgame-%s-last.txt", logs_dir,
                         nk_platform_path_separator(), disc) < (int)sizeof(run_log)) {
                FILE *log = nk_fopen_utf8(run_log, "wb");
                if (!log || fprintf(log, "synthetic runtime output\n%s\n", stop_event) < 0) {
                    run_log[0] = '\0';
                }
                if (log && fclose(log) != 0) run_log[0] = '\0';
            }
            player_app_set_game_stop_error(app, t->error_code,
                                           "unsupported-import-scenetinetinit", 4323u,
                                           strcmp(t->error_code, "RUNTIME_ERROR_EXIT") == 0
                                               ? 3 : 9,
                                           strcmp(t->error_code,
                                                  "RUNTIME_PREMATURE_EXIT") == 0 ? 120u : 9000u,
                                           disc, run_log[0] ? run_log : NULL);
        } else if (strcmp(t->error_code, "PACKAGE_BUILD_REFUSED") == 0) {
            /* A preflight refusal (#1286): the build never started. */
            const char *disc = app->game_count > 0 ? app->games[0].disc_id : "TEST80001";
            package_builder_init_session(&app->build_session, disc, "Synthetic Package Fixture");
            player_app_set_build_error(app, "preflight",
                                       "ENCRYPTED_EXECUTABLE: EBOOT.BIN is encrypted and "
                                       "built-in decryption stopped: KEY_REQUIRED.",
                                       NULL);
        } else if (strcmp(t->error_code, "PREREQUISITE_TITLE_GONE") == 0) {
            /* The build tools finished downloading for a title that has left the library
               meanwhile: the resume's own card (player_app_prereq_resume_build). */
            memset(&app->prerequisites, 0, sizeof(app->prerequisites));
            snprintf(app->prerequisites.disc_id, sizeof(app->prerequisites.disc_id),
                     "TEST80009");
            (void)player_app_prereq_resume_build(app);
        } else {
            /* Raised over PSP fonts, the card goes back there (#5556). */
            bool fonts = app->active_view == VIEW_PSP_FONTS;
            player_app_set_error(app, t->error_code, t->error_code,
                                 "Synthetic UI regression error state.",
                                 fonts ? "Back" : "Back to library",
                                 fonts ? VIEW_PSP_FONTS : VIEW_LIBRARY);
        }
    }
}

void player_ui_test_apply_motion(const PlayerUiTest *t, PlayerApp *app) {
    /* Scripted runs cut motion so their frames are steady; NK_UI_TEST_MOTION keeps the
       settings' choice, for the tests of motion itself. */
    if (t->mode && getenv("NK_UI_TEST_MOTION") == NULL) {
        app->settings.reduce_motion_choice = PLAYER_SYSTEM_CHOICE_ON;
    }
}

bool player_ui_test_connection_may_charge(void) {
    return getenv("NK_UI_TEST_CONNECTION_MAY_CHARGE") != NULL;
}

void player_ui_test_apply_update_settings(PlayerApp *app) {
    if (getenv("NK_UI_TEST_CHECK_AT_START") != NULL) app->settings.check_updates_at_start = true;
    /* A scripted run that adds a game looks at its page: no build starts by itself, unless the
       test is about that (#4009). */
    if (getenv("NK_UI_TEST_BUILD_WHEN_ADDED") == NULL) app->settings.build_when_added = false;
}

void player_ui_test_set_next_ui(const PlayerUiNk *next_ui) {
    g_ui_test_next_ui = next_ui;
}

void player_ui_test_report_startup(const PlayerUiTest *t, const PlayerUiNk *next_ui) {
    if (next_ui != NULL && t->mode) {
        puts("[PLAYER_UI_TEST] UI_NEXT_ACTIVE");
    }
    if (t->mode) {
        /* Whether the launcher lets the display sleep (#3750), as SDL holds it. */
        printf("[PLAYER_UI_TEST] display_may_sleep=%d\n", SDL_ScreenSaverEnabled() ? 1 : 0);
    }
    if (t->mode && getenv("NK_UI_TEST_REPORT_VIEWS") != NULL) {
        for (int view = (int)VIEW_LIBRARY; view <= (int)VIEW_ONLINE_CHECK; ++view) {
            printf("[PLAYER_UI_TEST] view_coverage value=%d name=%s nk=%d\n", view,
                   player_ui_test_view_name((PlayerView)view),
                   player_ui_nk_draws_view(view) ? 1 : 0);
        }
    }
}

bool player_ui_test_create_target(PlayerUiTest *t, SDL_Renderer *renderer, int width,
                                  int height) {
    t->render_target = NULL;
    if (!t->mode) return true;
    t->render_target = SDL_CreateTexture(renderer, SDL_PIXELFORMAT_RGBA8888,
                                         SDL_TEXTUREACCESS_TARGET, width, height);
    if (!t->render_target || !SDL_SetRenderTarget(renderer, t->render_target)) {
        fprintf(stderr, "[PLAYER_UI_TEST] Could not create SDL render target: %s\n",
                SDL_GetError());
        if (t->render_target) SDL_DestroyTexture(t->render_target);
        t->render_target = NULL;
        return false;
    }
    return true;
}

void player_ui_test_destroy_target(PlayerUiTest *t, SDL_Renderer *renderer) {
    if (t->render_target) {
        SDL_SetRenderTarget(renderer, NULL);
        SDL_DestroyTexture(t->render_target);
        t->render_target = NULL;
    }
}

void player_ui_test_begin_first_frame(PlayerUiTest *t) {
    t->first_frame_started_ns = t->mode ? SDL_GetTicksNS() : 0;
    t->first_frame_validation_count = t->mode
        ? player_app_ui_test_validation_calls() : 0;
    if (t->mode) {
        /* Whether this machine could host Local play at all: a page says less where it can't. */
        NkLanHostAddress mine[NK_LAN_HOST_MAX_ADDRESSES];
        printf("[PLAYER_UI_TEST] hosting_addresses=%zu\n",
               nk_lan_host_local_addresses(mine, NK_LAN_HOST_MAX_ADDRESSES));
    }
}

void player_ui_test_end_first_frame(PlayerUiTest *t, const PlayerApp *app,
                                    SDL_Renderer *renderer, const char *invalid_disc_message) {
    t->drop_data = NULL;
    if (t->mode) {
        uint64_t validations = player_app_ui_test_validation_calls();
        validations = validations >= t->first_frame_validation_count
            ? validations - t->first_frame_validation_count : validations;
        player_ui_test_report_frame(
            0, app, renderer, true, t->first_frame_started_ns,
            SDL_GetTicksNS() - t->first_frame_started_ns, validations,
            invalid_disc_message, t->script_step);
    }
}

const char *player_ui_test_report_data_root(void) {
    /* Read as UTF-8, as the player reads its own data folder: the narrow getenv gives
       code-page bytes for a folder name outside the ANSI code page. */
    static char root[NK_MAX_PATH];
    return nk_platform_env_utf8("NK_UI_TEST_REPORT_DATA_ROOT", root, sizeof(root)) == 1 &&
           root[0] != '\0' ? root : NULL;
}

bool player_ui_test_fail_remove_thread_create(void) {
    const char *flag = getenv("NK_UI_TEST_FAIL_REMOVE_THREAD_CREATE");
    return flag != NULL && flag[0] == '1';
}

bool player_ui_test_fail_report_thread_create(void) {
    const char *flag = getenv("NK_UI_TEST_FAIL_REPORT_THREAD_CREATE");
    return flag != NULL && flag[0] == '1';
}

/* NK_UI_TEST_UPDATE_BLOCK_INSTALL=1: a folder that is not Nakagawa's stands where the downloaded
   file would unpack, until the install that meets it has failed. */
static void player_ui_test_block_install(const PlayerApp *app) {
    const char *flag = getenv("NK_UI_TEST_UPDATE_BLOCK_INSTALL");
    const char *zip = app->update.zip_path;
    const char *end = strstr(zip, ".tar.gz");
    char folder[NK_MAX_PATH];
    bool done;
    if (flag == NULL || flag[0] != '1' ||
        (app->update.phase != PLAYER_UPDATE_DOWNLOADED && app->update.phase != PLAYER_UPDATE_FAILED)) {
        return;
    }
    if (end == NULL) end = strstr(zip, ".zip");
    done = end != NULL && snprintf(folder, sizeof(folder), "%.*s.partial", (int)(end - zip), zip) <
                              (int)sizeof(folder);
    if (done) {
        done = app->update.phase == PLAYER_UPDATE_DOWNLOADED ? nk_platform_mkdir_p(folder)
                                                             : nk_platform_remove_empty_dir(folder);
    }
    if (!done) fprintf(stderr, "[PLAYER_UI_TEST] the install could not be blocked or unblocked\n");
}

void player_ui_test_report_update_phase(const PlayerUiTest *t, const PlayerApp *app) {
    static PlayerUpdatePhase reported = PLAYER_UPDATE_IDLE;
    static PlayerReportPhase reported_report = PLAYER_REPORT_IDLE;
    if (t->mode && app->report.phase != reported_report) {
        reported_report = app->report.phase;
        printf("[PLAYER_UI_TEST] problem_report=%d files=%d total=%d path=%s\n",
               (int)app->report.phase, app->report.file_count, app->report.file_total,
               app->report.path[0] ? app->report.path : "none");
        if (app->report.message[0]) {
            printf("[PLAYER_UI_TEST] problem_report_message=%s\n", app->report.message);
        }
        for (int i = 0; i < app->report.file_count; ++i) {
            printf("[PLAYER_UI_TEST] problem_report_file=%s\n", app->report.file_names[i]);
        }
        fflush(stdout);
    }
    if (t->mode && app->update.phase != reported) {
        reported = app->update.phase;
        /* No update job runs while a failure or a finished download is shown, so its thread
           never races this. */
        if (reported == PLAYER_UPDATE_FAILED ||
            (reported == PLAYER_UPDATE_DOWNLOADED &&
             getenv("NK_UI_TEST_UPDATE_NEXT_AFTER_DOWNLOAD") != NULL)) {
            s_ui_test_update_next = true;
        }
        printf("[PLAYER_UI_TEST] update=%s error=%s notice=%d newest=%s zip=%s "
               "install=%s\n",
               player_update_phase_name(app->update.phase),
               app->update.error.code[0] ? app->update.error.code : "none",
               app->update.notice ? 1 : 0,
               app->update.check.newest.tag[0] ? app->update.check.newest.tag : "none",
               app->update.zip_path[0] ? app->update.zip_path : "none",
               app->update.install_dir[0] ? app->update.install_dir : "none");
        fflush(stdout);
        player_ui_test_block_install(app);
        /* NK_UI_TEST_UPDATE_CHANGE_ZIP=append or remove: what happens to the downloaded file
           between its check and Install. */
        const char *change = getenv("NK_UI_TEST_UPDATE_CHANGE_ZIP");
        if (change != NULL && app->update.phase == PLAYER_UPDATE_DOWNLOADED) {
            bool changed;
            if (strcmp(change, "remove") == 0) {
                changed = nk_remove_utf8(app->update.zip_path) == 0;
            } else {
                FILE *zip = nk_fopen_utf8(app->update.zip_path, "ab");
                changed = zip != NULL && fputc('x', zip) == 'x';
                if (zip != NULL && fclose(zip) != 0) changed = false;
            }
            if (!changed) {
                fprintf(stderr, "[PLAYER_UI_TEST] the downloaded update could not be changed\n");
            }
        }
    }
}

void player_ui_test_note_work(PlayerUiTest *t, uint64_t build_check_round,
                              uint64_t package_status_round, bool player_count_runs) {
    t->build_check_runs = build_check_round != 0u;
    t->build_check_round = build_check_round;
    t->package_status_round = package_status_round;
    t->player_count_runs = player_count_runs;
}

/* NK_UI_TEST_CLOCK_STEP_MS=<n>: the launcher's own clock moves n ms with each frame instead of
   with the computer's time, so keys that arrive one a frame are always n ms apart. 0 without it. */
static uint64_t player_ui_test_clock_step_ms(const PlayerUiTest *t) {
    const char *text = t->mode ? getenv("NK_UI_TEST_CLOCK_STEP_MS") : NULL;
    uint64_t step_ms = 0;
    return text && player_ui_test_parse_positive_u64(text, &step_ms) ? step_ms : 0u;
}

/* The Controls page's waits run on that clock too: one for a button ends after 5 s of it. */
uint32_t player_ui_test_frame_delta(const PlayerUiTest *t, uint32_t delta_ms) {
    const uint64_t step_ms = player_ui_test_clock_step_ms(t);
    return step_ms ? (uint32_t)step_ms : delta_ms;
}

/* How many frames move that clock on by a WAIT_MS. What is held meanwhile, a key or a stick, then
   repeats at least as often as on a fast computer. */
static int player_ui_test_clock_frames(const PlayerUiTest *t, uint32_t wait_ms) {
    const uint64_t step_ms = player_ui_test_clock_step_ms(t);
    return step_ms ? (int)((wait_ms + step_ms - 1u) / step_ms) : 0;
}

/* How much longer than its time a WAIT_MS lets late work take before the run fails. A test of the
   limit sets NK_UI_TEST_WAIT_LATE_LIMIT_MS. */
static uint64_t player_ui_test_late_limit_ms(void) {
    const char *text = getenv("NK_UI_TEST_WAIT_LATE_LIMIT_MS");
    uint64_t limit = 0;
    return text && player_ui_test_parse_positive_u64(text, &limit) ? limit : 30000u;
}

/* What a WAIT_MS whose time is over still waits for: PLAYER_UI_TEST_LATE_* bits, or 0. On a busy
   computer the time alone does not mean that the launcher has caught up: a build check, a size or a
   player count can still be on its way, and so can the disc's reader before a build. A copy of saves
   or a removal can still run too, and a script that ends then closes the launcher, which stops it. */
enum {
    PLAYER_UI_TEST_LATE_BUILD_CHECK = 1u,
    PLAYER_UI_TEST_LATE_PLAYER_COUNT = 2u,
    PLAYER_UI_TEST_LATE_SIZE = 4u,
    PLAYER_UI_TEST_LATE_SAVES = 8u,
    PLAYER_UI_TEST_LATE_REMOVAL = 16u,
    PLAYER_UI_TEST_LATE_DISC_READER = 32u
};
/* A reader that the script itself holds (NK_UI_TEST_BUILD_DISC_HOLD) is not late. */
static bool player_ui_test_build_disc_held(void) {
    const char *hold = getenv("NK_UI_TEST_BUILD_DISC_HOLD");
    return hold && hold[0] && !SDL_GetAtomicInt(&s_ui_test_build_disc_released);
}

static unsigned player_ui_test_wait_ms_late(const PlayerUiTest *t, const PlayerApp *app) {
    unsigned late = 0;
    /* Only checks from rounds already running or queued when the wait's time ended keep it open:
       a periodic rescan that starts later says nothing about whether the launcher caught up. */
    if (t->build_check_runs &&
        (!t->wait_deadline_seen || t->build_check_round <= t->wait_build_check_round)) {
        late |= PLAYER_UI_TEST_LATE_BUILD_CHECK;
    }
    if (t->player_count_runs) late |= PLAYER_UI_TEST_LATE_PLAYER_COUNT;
    if (app->active_view == VIEW_BUILD_CACHE &&
        (app->build_storage_measuring || app->cover_storage_measuring)) late |= PLAYER_UI_TEST_LATE_SIZE;
    if (player_ui_nk_saves_job_runs(g_ui_test_next_ui) ||
        player_ui_nk_test_saves_late(g_ui_test_next_ui, SDL_GetAtomicInt(&s_ui_test_hold_released) != 0))
        late |= PLAYER_UI_TEST_LATE_SAVES;
    if (player_app_removal_running(app)) late |= PLAYER_UI_TEST_LATE_REMOVAL;
    /* The title page can request a check one frame before its worker starts. */
    if ((app->build_disc_worker || app->program_check.program) && !player_ui_test_build_disc_held())
        late |= PLAYER_UI_TEST_LATE_DISC_READER;
    return late;
}

static void player_ui_test_push_modal_expose(SDL_Window *window) {
    /* SDL calls the event watch synchronously, outside the frame's event pump. */
    uint32_t before = player_ui_nk_presented_count(g_ui_test_next_ui);
    SDL_Event expose;
    memset(&expose, 0, sizeof(expose));
    expose.type = SDL_EVENT_WINDOW_EXPOSED;
    expose.window.windowID = SDL_GetWindowID(window);
    expose.window.data1 = 1;
    printf("[PLAYER_UI_TEST] modal_expose window_id=%u launcher_id=%u\n",
           expose.window.windowID, SDL_GetWindowID(window));
    (void)SDL_PushEvent(&expose);
    printf("[PLAYER_UI_TEST] modal_expose presents_before=%u presents_after=%u\n",
           before, player_ui_nk_presented_count(g_ui_test_next_ui));
}

/* What WAIT_COVER_ART still waits for, or NULL. */
static const char *player_ui_test_cover_art_busy(const PlayerApp *app) {
    if (app->disc_check.running || app->disc_check.count != 0) return "disc_check";
    /* A refresh downloads a cover that is shown without marking its game. */
    if (app->request_cover_art_refresh || app->cover_art_refresh.active) return "refresh";
    for (int i = 0; i < app->game_count; i++) {
        if (app->cover_art_state[i] == PLAYER_COVER_FETCHING) return "download";
    }
    if (g_ui_test_next_ui != NULL && player_ui_nk_test_art_busy(g_ui_test_next_ui)) return "read";
    /* Only that page measures. */
    if (app->active_view == VIEW_BUILD_CACHE && app->cover_storage_measuring) return "size";
    return NULL;
}

/* A key's or button's whole tap, now. */
static bool player_ui_test_tap(const SDL_Event *press) {
    SDL_Event event = *press;
    if (event.type == SDL_EVENT_MOUSE_BUTTON_UP) return SDL_PushEvent(&event);   /* the end of a click */
    if (event.type != SDL_EVENT_KEY_DOWN && event.type != SDL_EVENT_GAMEPAD_BUTTON_DOWN) return false;
    if (!SDL_PushEvent(&event)) return false;
    if (event.type == SDL_EVENT_KEY_DOWN) {
        event.type = SDL_EVENT_KEY_UP;
        event.key.down = false;
    } else {
        event.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
        event.gbutton.down = false;
    }
    return SDL_PushEvent(&event);
}

void player_ui_test_step_script(PlayerUiTest *t, PlayerApp *app, SDL_Window *window, bool *running,
                                bool background_pending, bool seen) {
    if (!t->mode) return;
    if (t->fake_game_running && app->is_game_running && !app->boot_event_file_path[0] &&
        (player_ui_nk_test_route(g_ui_test_next_ui) == PLAYER_UI_ROUTE_TITLE ||
         getenv("NK_UI_TEST_GAME_EVENTS_IN_LIBRARY"))) {
        const char *events = getenv("NK_UI_TEST_GAME_EVENTS");
        if (events && strlen(events) < sizeof(app->boot_event_file_path) &&
            strlen(events) < sizeof(app->launch_session.boot_event_file_path)) {
            /* As on a launch from the title page, the normal window handoff
               reads the file live, and GAME_EXIT takes the final drain. The file
               says whether a frame came, so the run starts without one. */
            memcpy(app->boot_event_file_path, events, strlen(events) + 1u);
            memcpy(app->launch_session.boot_event_file_path, events, strlen(events) + 1u);
            app->child_window_ready = false;
            app->child_first_frame = false;
        }
    }
    const bool ach_form_was_shown = SDL_GetAtomicInt(&s_ui_test_ach_form) % 2 != 0;
    if ((app->active_view == VIEW_ACHIEVEMENTS_SIGN_IN) != ach_form_was_shown) {
        (void)SDL_AddAtomicInt(&s_ui_test_ach_form, 1);
    }
    if (app->cheat_db.busy) {
        /* 1: a cheat database job runs while another page shows; 2: its page shows again. */
        const int background = SDL_GetAtomicInt(&s_ui_test_cheat_db_background);
        const bool page = app->active_view == VIEW_CHEAT_DB || app->active_view == VIEW_CHEAT_DB_BUSY;
        if (page ? background == 1 : background == 0) {
            SDL_SetAtomicInt(&s_ui_test_cheat_db_background, background + 1);
        }
    }
    uint64_t ui_test_now = SDL_GetTicks();
    bool ui_test_block_script = false;
    if (t->waiting_for_music) {
        int state = player_ui_nk_music_state(g_ui_test_next_ui);
        if (state == t->wait_music_state) {
            printf("[PLAYER_UI_TEST] wait_music actual=%s result=PASS\n",
                   player_ui_nk_music_state_name(g_ui_test_next_ui));
            t->waiting_for_music = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_music result=FAIL actual=%s\n",
                    player_ui_nk_music_state_name(g_ui_test_next_ui));
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_view) {
        if (t->wait_view_mask & player_ui_test_visible_views(app)) {
            printf("[PLAYER_UI_TEST] wait_view actual=%s result=PASS\n",
                   player_ui_test_view_name(app->active_view));
            t->waiting_for_view = false;
        } else if (app->active_view == VIEW_PREREQ_PROGRESS &&
                   app->prerequisites.total_received_bytes != t->wait_view_received) {
            /* How long the tools take depends on the computer: a busy one unpacked for over a minute. So the
               time counts from their last byte, and a launcher that stands still is still found. A fall is
               another unpacking, which starts at 0. */
            if (app->prerequisites.total_received_bytes > t->wait_view_received)
                t->wait_deadline = ui_test_now + t->wait_view_ms;
            t->wait_view_received = app->prerequisites.total_received_bytes;
            ui_test_block_script = true;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_view result=FAIL actual=%s\n",
                    player_ui_test_view_name(app->active_view));
            if (app->active_view == VIEW_PREREQ_PROGRESS)
                fprintf(stderr, "[PLAYER_UI_TEST] wait_view received=%llu of %llu, none for %llu ms\n",
                        (unsigned long long)app->prerequisites.total_received_bytes,
                        (unsigned long long)app->prerequisites.total_bytes,
                        (unsigned long long)t->wait_view_ms);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_package_status) {
        const GameRecord *game = app->selected_game_index >= 0 &&
            app->selected_game_index < app->game_count
            ? &app->games[app->selected_game_index] : NULL;
        bool ready = game &&
            !player_app_runtime_package_check_pending(app, game) &&
            !player_app_runtime_package_check_failed(app, game) &&
            player_app_cached_runtime_package_status(app, game) ==
                t->wait_package_status_target;
        if (ready) {
            printf("[PLAYER_UI_TEST] wait_package_status result=PASS\n");
            t->waiting_for_package_status = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr,
                    "[PLAYER_UI_TEST] wait_package_status result=FAIL target=%d\n",
                    (int)t->wait_package_status_target);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_update) {
        if (app->update.phase == t->wait_update_target) {
            printf("[PLAYER_UI_TEST] wait_update target=%s result=PASS\n",
                   player_update_phase_name(t->wait_update_target));
            t->waiting_for_update = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_update result=FAIL target=%s actual=%s\n",
                    player_update_phase_name(t->wait_update_target),
                    player_update_phase_name(app->update.phase));
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_news) {
        if (app->news_state == t->wait_news_target) {
            printf("[PLAYER_UI_TEST] wait_news result=PASS target=%d\n", (int)t->wait_news_target);
            t->waiting_for_news = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_news result=FAIL target=%d actual=%d\n",
                    (int)t->wait_news_target, (int)app->news_state);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_layout) {
        /* A game's page can still change when its background check answers (#6234). */
        if (app->program_check.program != PLAYER_PROGRAM_NONE && !app->removal.running &&
            !player_ui_test_build_disc_held()) t->wait_layout_frame = t->frame;
        if (t->frame > t->wait_layout_frame && g_ui_test_next_ui != NULL &&
            !app->collection.work &&
            !(app->active_view == VIEW_ONLINE_PLAY_SERVERS && app->online_play_list_busy) &&
            !(app->active_view == VIEW_BUILD_CACHE && app->cover_art_refresh.active) &&
            !player_ui_nk_saves_job_runs(g_ui_test_next_ui) &&
            player_ui_nk_test_laid_out(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_laid_out result=PASS frame=%d\n", t->frame);
            t->waiting_for_layout = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_laid_out result=FAIL frame=%d\n",
                    t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_ready) {
        if (t->frame > t->wait_layout_frame && g_ui_test_next_ui != NULL &&
            player_ui_nk_test_laid_out(g_ui_test_next_ui) &&
            player_ui_nk_test_finals_ready(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_ready result=PASS frame=%d\n", t->frame);
            t->waiting_for_ready = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_ready result=FAIL frame=%d\n",
                    t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (SDL_SetAtomicInt(&s_ui_test_disc_check_unseen, 0) != 0) {
        fprintf(stderr, "[PLAYER_UI_TEST] disc_check_shown result=FAIL library_frames=%d frame=%d\n",
                SDL_GetAtomicInt(&s_ui_test_disc_check_frames), t->frame);
        t->failed = true;
        t->quit_queued = true;
        *running = false;
    }
    if (t->waiting_for_disc_check) {
        const bool idle = !app->disc_check.running && app->disc_check.count == 0;
        if (!idle) t->wait_layout_frame = t->frame;
        if (idle && t->frame > t->wait_layout_frame && g_ui_test_next_ui != NULL &&
            player_ui_nk_test_laid_out(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_disc_check result=PASS frame=%d\n", t->frame);
            t->waiting_for_disc_check = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_disc_check result=FAIL running=%d "
                    "waiting=%d frame=%d\n", app->disc_check.running ? 1 : 0,
                    app->disc_check.count, t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_saves_copy) {
        if (player_ui_nk_test_saves_held(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_saves_copy result=PASS frame=%d\n", t->frame);
            t->waiting_for_saves_copy = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_saves_copy result=FAIL running=%d frame=%d\n",
                    player_ui_nk_saves_job_runs(g_ui_test_next_ui) ? 1 : 0, t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_cover_art) {
        const char *busy = player_ui_test_cover_art_busy(app);
        if (busy) t->wait_layout_frame = t->frame;
        /* Two frames on, so whatever the last work led to has begun and shows as busy. */
        if (!busy && t->frame > t->wait_layout_frame + 1 && g_ui_test_next_ui != NULL &&
            player_ui_nk_test_laid_out(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_cover_art result=PASS frame=%d\n", t->frame);
            t->waiting_for_cover_art = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_cover_art result=FAIL busy=%s frame=%d\n",
                    busy ? busy : "layout", t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_online_check) {
        bool idle = !app->online_check.running && !app->online_check.start_requested;
        for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) {
            if (app->online_check.lines[i].state == PLAYER_ONLINE_CHECK_READY) idle = false;
        }
        if (!idle) t->wait_layout_frame = t->frame;
        if (idle && t->frame > t->wait_layout_frame && g_ui_test_next_ui != NULL &&
            player_ui_nk_test_laid_out(g_ui_test_next_ui)) {
            printf("[PLAYER_UI_TEST] wait_online_check result=PASS frame=%d\n", t->frame);
            t->waiting_for_online_check = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_online_check result=FAIL running=%d frame=%d\n",
                    app->online_check.running ? 1 : 0, t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_outdated_scan) {
        const bool applied = app->outdated.scanned && !app->outdated.scan_running &&
                             !app->outdated.scan_requested;
        const unsigned long long elapsed_ms =
            (unsigned long long)(ui_test_now - t->wait_started_ms);
        if (applied) {
            printf("[PLAYER_UI_TEST] wait_outdated_scan result=PASS outdated=%d prompt=%d "
                   "frames=%d elapsed_ms=%llu\n",
                   player_app_outdated_count(app),
                   player_app_rebuild_prompt_visible(app) ? 1 : 0,
                   t->frame - t->wait_started_frame, elapsed_ms);
            t->waiting_for_outdated_scan = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_outdated_scan result=FAIL scanned=%d "
                    "running=%d requested=%d frames=%d elapsed_ms=%llu\n",
                    app->outdated.scanned ? 1 : 0, app->outdated.scan_running ? 1 : 0,
                    app->outdated.scan_requested ? 1 : 0,
                    t->frame - t->wait_started_frame, elapsed_ms);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_report) {
        if ((t->wait_report_mask >> (unsigned)app->report.phase) & 1u) {
            printf("[PLAYER_UI_TEST] wait_report phase=%d result=PASS\n", (int)app->report.phase);
            t->waiting_for_report = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_report result=FAIL mask=%u actual=%d\n",
                    t->wait_report_mask, (int)app->report.phase);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (g_ui_test_waiting_for_package_failure) {
        int failure_index = player_ui_test_fail_title_index(
            g_ui_test_wait_package_failure_disc);
        unsigned completed = failure_index >= 0
            ? g_ui_test_fail_package_status_thread_create_for_counts[
                failure_index]
            : 0;
        if (completed >= g_ui_test_wait_package_failure_target) {
            printf("[PLAYER_UI_TEST] wait_package_failure disc=%s "
                   "target=%u result=PASS\n",
                   g_ui_test_wait_package_failure_disc,
                   g_ui_test_wait_package_failure_target);
            g_ui_test_waiting_for_package_failure = false;
        } else if (ui_test_now >= t->wait_deadline) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_package_failure result=FAIL disc=%s "
                    "target=%u actual=%u\n",
                    g_ui_test_wait_package_failure_disc,
                    g_ui_test_wait_package_failure_target, completed);
            g_ui_test_waiting_for_package_failure = false;
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (t->waiting_for_time) {
        if (!t->waiting_for_time_only && ui_test_now >= t->wait_deadline &&
            !t->wait_deadline_seen) {
            t->wait_deadline_seen = true;
            t->wait_build_check_round = t->package_status_round;
        }
        const unsigned late = t->waiting_for_time_only ? 0u : player_ui_test_wait_ms_late(t, app);
        if (late) t->wait_late_frame = t->frame;
        /* The result can come at the start of this frame, before its picture is drawn, so the wait
           ends with the next one. */
        if (ui_test_now >= t->wait_deadline && t->frame >= t->wait_clock_frame &&
            (t->wait_late_frame < 0 || t->frame > t->wait_late_frame + 1)) {
            printf("[PLAYER_UI_TEST] wait_ms result=PASS\n");
            t->waiting_for_time = false;
            if (!t->waiting_for_time_only) t->wait_time_frame = t->frame;
        } else if (late && ui_test_now >= t->wait_deadline + player_ui_test_late_limit_ms()) {
            fprintf(stderr, "[PLAYER_UI_TEST] wait_ms result=FAIL late=%s%s%s%s%s%s frame=%d\n",
                    late & PLAYER_UI_TEST_LATE_BUILD_CHECK ? "build_check," : "",
                    late & PLAYER_UI_TEST_LATE_PLAYER_COUNT ? "player_count," : "",
                    late & PLAYER_UI_TEST_LATE_SIZE ? "size," : "",
                    late & PLAYER_UI_TEST_LATE_SAVES ? "saves," : "",
                    late & PLAYER_UI_TEST_LATE_REMOVAL ? "removal," : "",
                    late & PLAYER_UI_TEST_LATE_DISC_READER ? "disc_reader," : "", t->frame);
            t->failed = true;
            t->quit_queued = true;
            *running = false;
        } else {
            ui_test_block_script = true;
        }
    }
    if (!ui_test_block_script && !t->quit_queued && *running) {
    SDL_Event scripted_event;
    size_t step_start = t->event_cursor;
    int next_event = player_ui_test_next_event(
        t->events, &t->event_cursor, &scripted_event);
    if (next_event > 0 && !seen && !t->window_undrawn && !t->frames_refused &&
        ((scripted_event.type == SDL_EVENT_KEY_DOWN && scripted_event.key.key == SDLK_RETURN) ||
         (scripted_event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN &&
          (scripted_event.gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH ||
           scripted_event.gbutton.button == SDL_GAMEPAD_BUTTON_EAST)) ||
         scripted_event.type == SDL_EVENT_MOUSE_BUTTON_DOWN)) {
        t->event_cursor = step_start;   /* the same step again after the next frame */
        s_ui_test_hold_key = false;
        return;
    }
    /* A pad button held for a WAIT_MS is let go one frame after it. The launcher looks how long a button
       is down before it draws, so the frame in which the time ends may not have seen it yet. */
    if (next_event > 0 && scripted_event.type == SDL_EVENT_GAMEPAD_BUTTON_UP && t->wait_time_frame == t->frame) {
        t->event_cursor = step_start;
        return;
    }
    if (next_event > 0) {
        t->script_step++;
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_WALK_TO) {
            uint32_t wanted = scripted_event.user.windowID;
            uint32_t focus = g_ui_test_next_ui != NULL
                ? player_ui_nk_test_focus(g_ui_test_next_ui) : 0u;
            if (focus != wanted && t->walk_presses < scripted_event.user.timestamp) {
                /* Press once, wait for a frame laid out after it and read this step again. */
                size_t cursor = 0;
                t->walk_presses++;
                t->event_cursor = step_start;
                t->wait_layout_frame = t->frame;
                t->wait_deadline = ui_test_now + 5000u;
                t->waiting_for_layout = true;
                (void)player_ui_test_next_event(scripted_event.user.data1, &cursor, &scripted_event);
            } else {
                if (focus != wanted) {
                    fprintf(stderr, "[PLAYER_UI_TEST] %s result=FAIL wanted=%u "
                                    "focus=%u presses=%u\n",
                            (const char *)scripted_event.user.data2, wanted, focus, t->walk_presses);
                    t->failed = true;
                    t->quit_queued = true;
                    *running = false;
                }
                t->walk_presses = 0u;
            }
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_JOB_RESULT) {
            /* Deliver Enter as the synthetic worker reports its result. */
            bool success = scripted_event.user.windowID != 0;
            size_t cursor = 0;
            if (app->active_view == VIEW_PREREQ_PROGRESS) {
                app->prerequisite_job_started = false;
                if (success) {
                    /* Resume for a missing title, so no real build starts. */
                    app->prerequisites.disc_id[0] = '\0';
                    player_app_prereq_complete(app);
                } else {
                    player_app_prereq_fail(app, "PREREQUISITE_INSTALL_FAILED",
                                           "Synthetic download failure.");
                }
            } else if (app->active_view == VIEW_BUILDING_PACKAGE) {
                /* A package PASS is visible while the helper is still exiting. */
                app->build_session.is_building = success;
                app->build_session.is_complete = success;
                app->build_session.is_failed = !success;
            }
            (void)player_ui_test_next_event("KEY_RETURN", &cursor, &scripted_event);
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            (scripted_event.user.code == PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RETURN ||
             scripted_event.user.code == PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RIGHT)) {
            size_t cursor = 0;
            const char *key = scripted_event.user.code == PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RIGHT
                ? "KEY_RIGHT" : "KEY_RETURN";
            (void)player_ui_test_next_event(key, &cursor, &scripted_event);
            t->modal_expose_before_render = true;
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_PICK_FILE && scripted_event.user.windowID) {
            /* A worker delivers the folder in the same frame as the following physical input. */
            s_ui_test_pick_pending = true;
            if (player_ui_test_next_event(t->events, &t->event_cursor, &scripted_event) != 1 ||
                scripted_event.type == SDL_EVENT_USER) {
                fprintf(stderr, "[PLAYER_UI_TEST] PICK_WITH_INPUT needs an input event.\n");
                t->failed = true;
                *running = false;
                return;
            }
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_WITH_NEXT) {
            const bool ok = player_ui_test_next_event(t->events, &t->event_cursor, &scripted_event) == 1 &&
                player_ui_test_tap(&scripted_event) &&
                player_ui_test_next_event(t->events, &t->event_cursor, &scripted_event) == 1 &&
                scripted_event.type != SDL_EVENT_USER;
            if (!ok) {
                fprintf(stderr, "[PLAYER_UI_TEST] WITH_NEXT needs a press and an input event.\n");
                t->failed = true;
                *running = false;
                return;
            }
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_PICK_HELD) {
            const unsigned kind = scripted_event.user.windowID;
            bool ok = player_ui_test_answer_held_picks(kind == UI_TEST_PICK_HELD_AT_ONCE);
            if (ok && kind == UI_TEST_PICK_HELD_INPUT &&
                (player_ui_test_next_event(t->events, &t->event_cursor, &scripted_event) != 1 ||
                 scripted_event.type == SDL_EVENT_USER)) {
                fprintf(stderr, "[PLAYER_UI_TEST] PICK_HELD_WITH_INPUT needs an input event.\n");
                ok = false;
            }
            if (!ok) {
                t->failed = true;
                *running = false;
                return;
            }
        }
        if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_PICK_HOLD) {
            s_ui_test_pick_hold = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_PICK_FILE) {
            s_ui_test_pick_pending = true;
            printf("[PLAYER_UI_TEST] pick_file queued\n");
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_CONTENT_RELEASE) {
            const char *hold = getenv("NK_UI_TEST_CONTENT_HOLD");
            const char *dir = getenv("NK_UI_TEST_CONTENT_DIR");
            char path[NK_MAX_PATH];
            if (s_ui_test_release[0]) {
                (void)snprintf(path, sizeof(path), "%s/%s.hold", dir ? dir : "", s_ui_test_release);
                hold = path;
            }
            printf("[PLAYER_UI_TEST] content_release ok=%d\n", hold && nk_remove_utf8(hold) == 0);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_CLIPBOARD) {
            /* Its length only: what it holds may stand for a password. */
            printf("[PLAYER_UI_TEST] clipboard bytes=%u\n", scripted_event.user.windowID);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_VIRTUAL_PAD) {
            if (!player_ui_test_virtual_pad(scripted_event.user.windowID != 0u)) {
                fprintf(stderr, "[PLAYER_UI_TEST] VIRTUAL_PAD failed: %s\n", SDL_GetError());
                t->failed = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
            scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_FAILURE) {
            g_ui_test_waiting_for_package_failure = true;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            printf("[PLAYER_UI_TEST] wait_package_failure disc=%s "
                   "target=%u started\n",
                   g_ui_test_wait_package_failure_disc,
                   g_ui_test_wait_package_failure_target);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_INVALIDATE_PACKAGE_CACHE) {
            player_app_runtime_package_cache_invalidate(app);
            printf("[PLAYER_UI_TEST] invalidate_package_cache generation=%llu\n",
                   (unsigned long long)app->runtime_package_cache_generation);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_MODAL_EXPOSE) {
            player_ui_test_push_modal_expose(window);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_CARD_BUILD) {
            /* A new running build on its card, for this PC or for Android (whose card "Back
               to build" opens). Only the session is supplied, with one line of output. */
            static const char line[] = "{\"stage\":\"compile\",\"status\":\"START\","
                                       "\"message\":\"Compiling the translated code\"}";
            PackageProgressEvent step;
            package_builder_init_session(&app->build_session, "TEST80002", "Synthetic next build");
            if (scripted_event.user.windowID != 0)
                SDL_strlcpy(app->build_session.android_apk_path, "nakagawa.apk",
                            sizeof(app->build_session.android_apk_path));
            app->build_session.is_building = true;
            if (package_builder_parse_progress_line(line, sizeof(line) - 1u, &step))
                package_builder_apply_event(&app->build_session, &step);
            player_app_set_view(app, VIEW_BUILDING_PACKAGE);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_CARD_OVER_QUESTION) {
            /* An error card opens over "Add this game build?". ASK_ADD_BUILD=view-over stands for a
               place that changes the view by itself and leaves the question set. */
            const PlayerAddBuildAsk asked = app->add_build_ask;
            player_app_set_error(app, "ANDROID_FILE_FAILED", "Synthetic card", "Synthetic card over the question.",
                                 "Back", VIEW_LIBRARY);
            if (scripted_event.user.windowID != 0) app->add_build_ask = asked;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ASK_ADD_BUILD) {
            /* A PC has no package inbox: the question opens as a launch that would import, or
               Replace and play, opens it. The answer runs the player's own code. */
            player_app_ask_add_build(app, app->selected_game_index,
                                     scripted_event.user.windowID != 0);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_OTHER_PACKAGE_BUILD) {
            /* A background build of the version PLAY does not select leaves the title on
               screen. Only supply the build session. The adapter chooses the action. */
            PackageBuildSession *session = &app->build_session;
            int index = app->selected_game_index;
            bool start = scripted_event.user.windowID != 0;
            const char *other = index < 0 || index >= app->game_count ? NULL
                : app->games[index].enhancement_package_id[0] ? "" : "test-ace";
            if (!other || session->is_building == start || session->process.is_active ||
                (!start && strcmp(session->enhancement_package_id, other) != 0)) {
                fprintf(stderr, "[PLAYER_UI_TEST] unexpected other package build state\n");
                t->failed = true;
                *running = false;
                return;
            }
            if (start) {
                const GameRecord *game = &app->games[index];
                package_builder_init_session(session, game->disc_id, game->title_name);
                SDL_strlcpy(session->enhancement_package_id, other,
                            sizeof(session->enhancement_package_id));
            }
            session->is_building = start;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_FINISH_ORIGINAL_BUILD) {
            /* Play online's build of the original game's package has just ended while PLAY starts
               the Ace package. Only the finished session is supplied: the player's own check of
               the package on disk decides where it goes. */
            PackageBuildSession *session = &app->build_session;
            int index = app->selected_game_index;
            if (index < 0 || index >= app->game_count || session->is_building ||
                !app->games[index].enhancement_package_id[0]) {
                fprintf(stderr, "[PLAYER_UI_TEST] unexpected original package build state\n");
                t->failed = true;
                *running = false;
                return;
            }
            const GameRecord *game = &app->games[index];
            package_builder_init_session(session, game->disc_id, game->title_name);
            SDL_strlcpy(session->iso_path, game->iso_path, sizeof(session->iso_path));
            session->is_complete = true;
            app->pinned_build_generation = session->session_generation;
            player_app_set_view(app, VIEW_BUILDING_PACKAGE);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_QUEUE_BEHIND_BUILD_CHECK) {
            /* Slot 0 is the startup worker. Slot 1 is a completed manual build.
               Queue the remaining titles while leaving the filtered library in view. */
            bool queued = s_ui_test_package_gate && background_pending && app->game_count == 7;
            if (queued) {
                const GameRecord *built = &app->games[1];
                package_builder_init_session(&app->build_session, built->disc_id, built->title_name);
                app->build_session.is_complete = true;
                for (int i = 2; i < app->game_count; ++i) {
                    if (!player_app_build_queue_add(app, i)) queued = false;
                }
            }
            if (!queued) {
                fprintf(stderr, "[PLAYER_UI_TEST] could not queue five builds behind the check\n");
                t->failed = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_SYNC_DURING_BUILD_CHECK) {
            /* Removing slot 0 shifts the built title. Any force bit still at its
               old index cannot pick it after the real library/cache sync. */
            const uint64_t previous = app->runtime_package_cache_generation;
            bool removed = background_pending && player_app_build_check_card(app) == 1 &&
                player_app_remove_game(app, 0);
            if (removed && player_app_build_check_card(app) == 0 &&
                app->runtime_package_cache_generation != previous) {
                printf("[PLAYER_UI_TEST] build_check_sync before=%llu after=%llu session=%llu\n",
                       (unsigned long long)previous,
                       (unsigned long long)app->runtime_package_cache_generation,
                       (unsigned long long)app->build_session.session_generation);
            } else {
                fprintf(stderr, "[PLAYER_UI_TEST] library sync did not move the pending build check\n");
                t->failed = true;
                *running = false;
            }
            player_ui_test_package_gate_release();
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_BUILD_RUNNING_CARD) {
            if (!player_ui_test_build_running_card(app, scripted_event.user.windowID)) {
                fprintf(stderr, "[PLAYER_UI_TEST] the Build already running card did not open\n");
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ANDROID_BUILD_FAILS) {
            if (!player_ui_test_android_build_fails(app)) {
                fprintf(stderr, "[PLAYER_UI_TEST] no game to fail a build for Android of\n");
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_START_SYNTHETIC_BUILD) {
            bool started = player_ui_test_start_synthetic_build(
                app, scripted_event.user.windowID);
            printf("[PLAYER_UI_TEST] synthetic_build result=%s index=%u disc=%s\n",
                   started ? "PASS" : "FAIL",
                   scripted_event.user.windowID,
                   started ? app->games[app->selected_game_index].disc_id : "NONE");
            if (!started) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_INVALIDATE_AND_START_SYNTHETIC_BUILD) {
            player_app_runtime_package_cache_invalidate(app);
            s_ui_test_defer_cache_rescan_once = true;
            bool started = player_ui_test_start_synthetic_build(
                app, scripted_event.user.windowID);
            printf("[PLAYER_UI_TEST] invalidate_cache_and_synthetic_build result=%s index=%u disc=%s generation=%llu build_session_generation=%llu\n",
                   started ? "PASS" : "FAIL",
                   scripted_event.user.windowID,
                   started ? app->games[app->selected_game_index].disc_id : "NONE",
                   (unsigned long long)app->runtime_package_cache_generation,
                   (unsigned long long)app->build_session.session_generation);
            if (!started) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_MS) {
            t->wait_deadline = ui_test_now + scripted_event.user.windowID;
            t->waiting_for_time = true;
            t->waiting_for_time_only = scripted_event.user.timestamp != 0;
            t->wait_clock_frame = t->waiting_for_time_only ? 0
                : t->frame + player_ui_test_clock_frames(t, scripted_event.user.windowID);
            t->wait_late_frame = -1;
            t->wait_deadline_seen = false;
            t->wait_build_check_round = 0u;
            printf("[PLAYER_UI_TEST] wait_ms=%u started\n",
                   scripted_event.user.windowID);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_LAID_OUT) {
            t->wait_layout_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_layout = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_READY) {
            t->wait_layout_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_ready = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_RELEASE_REMOVAL) {
            if (!player_app_removal_running(app)) {
                fprintf(stderr, "[PLAYER_UI_TEST] removal ended before the last press\n");
                t->failed = true;
                *running = false;
            }
            SDL_SetAtomicInt(&s_ui_test_removal_released, 1);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_RELEASE_BUILD_DISC) {
            SDL_SetAtomicInt(&s_ui_test_build_disc_released, 1);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_RELEASE_HOLD) {
            SDL_SetAtomicInt(&s_ui_test_hold_released, 1);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_DISC_CHECK) {
            t->wait_layout_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_disc_check = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_COVER_ART) {
            t->wait_layout_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_cover_art = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_SAVES_COPY) {
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_saves_copy = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_ONLINE_CHECK) {
            t->wait_layout_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_online_check = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_PRESENT_FAILS) {
            player_ui_nk_test_fail_presents(scripted_event.user.windowID);
            t->frames_refused = scripted_event.user.windowID != 0u;
            printf("[PLAYER_UI_TEST] present_fails count=%u\n", scripted_event.user.windowID);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_OUTDATED_SCAN) {
            t->wait_started_ms = ui_test_now;
            t->wait_started_frame = t->frame;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_outdated_scan = true;
            printf("[PLAYER_UI_TEST] wait_outdated_scan started\n");
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_MUSIC) {
            t->wait_music_state = (int)scripted_event.user.windowID;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_music = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_VIEW) {
            t->wait_view_mask = player_ui_test_get_views(&scripted_event);
            t->wait_view_ms = scripted_event.user.timestamp;
            t->wait_view_received = 0;
            t->wait_deadline = ui_test_now + t->wait_view_ms;
            t->waiting_for_view = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_STATUS) {
            t->wait_package_status_target =
                (NkRuntimePackageStatus)scripted_event.user.windowID;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_package_status = true;
            printf("[PLAYER_UI_TEST] wait_package_status target=%u started\n",
                   scripted_event.user.windowID);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_UPDATE) {
            t->wait_update_target = (PlayerUpdatePhase)scripted_event.user.windowID;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_update = true;
            printf("[PLAYER_UI_TEST] wait_update target=%s started\n",
                   player_update_phase_name(t->wait_update_target));
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_NEWS) {
            t->wait_news_target = (NkNewsState)scripted_event.user.windowID;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_news = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WAIT_REPORT) {
            t->wait_report_mask = scripted_event.user.windowID;
            t->wait_deadline = ui_test_now + scripted_event.user.timestamp;
            t->waiting_for_report = true;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ASSERT_CONSENT) {
            bool matches = app->active_view == VIEW_PREREQ_CONSENT &&
                app->prerequisites.items.count == scripted_event.user.windowID &&
                app->prerequisites.total_bytes == scripted_event.user.timestamp;
            printf("[PLAYER_UI_TEST] assert_consent result=%s items=%zu expected_items=%u "
                   "total_bytes=%llu expected_bytes=%llu\n",
                   matches ? "PASS" : "FAIL",
                   app->prerequisites.items.count, scripted_event.user.windowID,
                   (unsigned long long)app->prerequisites.total_bytes,
                   (unsigned long long)scripted_event.user.timestamp);
            if (!matches) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ASSERT_VIEW) {
            bool matches = (player_ui_test_get_views(&scripted_event) &
                            player_ui_test_visible_views(app)) != 0;
            printf("[PLAYER_UI_TEST] assert_view result=%s actual=%s\n",
                   matches ? "PASS" : "FAIL",
                   player_ui_test_view_name(app->active_view));
            if (!matches) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_WINDOW_MINIMIZED) {
            t->window_minimized = scripted_event.user.windowID != 0u;
            t->window_undrawn = scripted_event.user.windowID == 2u;
            printf("[PLAYER_UI_TEST] window minimized=%d\n", t->window_minimized ? 1 : 0);
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_SETTINGS_WRITABLE) {
            char blocker[NK_MAX_PATH + 8];
            snprintf(blocker, sizeof(blocker), "%s.tmp", app->settings_path);
            bool cleared = nk_platform_dir_exists(blocker) &&
                           nk_platform_remove_tree(blocker, NULL);
            printf("[PLAYER_UI_TEST] settings_writable result=%s\n", cleared ? "PASS" : "FAIL");
            if (!cleared) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_OTHER_LAUNCHER_OFFLINE) {
            const char *file = nk_offline_file();
            FILE *f = scripted_event.user.data1 ? nk_platform_fopen_private(file, "wb") : NULL;
            bool ok = scripted_event.user.data1 ? f && fclose(f) == 0 : nk_remove_utf8(file) == 0;
            printf("[PLAYER_UI_TEST] other_launcher_offline=%d result=%s\n",
                   scripted_event.user.data1 ? 1 : 0, ok ? "PASS" : "FAIL");
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ENHANCEMENT_ARRIVES) {
            bool wrote = player_ui_test_write_enhancement(app, s_ui_test_arrival_disc);
            printf("[PLAYER_UI_TEST] enhancement_arrives disc=%s result=%s\n",
                   s_ui_test_arrival_disc, wrote ? "PASS" : "FAIL");
            SDL_SetAtomicInt(&s_ui_test_enhancement_arrived, 1);
            if (!wrote) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_GAME_EXIT) {
            /* Only the process is faked: from here player_app_monitor_game_session
               sees a session that has ended and takes its real exit path. The run
               lasted a second, so a code of 0 is a clean exit, not a premature one. */
            uint64_t now = SDL_GetTicks();
            bool ended = t->fake_game_running && app->is_game_running && now >= 1000u;
            printf("[PLAYER_UI_TEST] game_exit code=%u result=%s\n",
                   (unsigned)scripted_event.user.windowID, ended ? "PASS" : "FAIL");
            if (ended) {
                t->fake_game_running = false;
                app->launch_session.is_running = false;
                app->launch_session.exit_code = (int)scripted_event.user.windowID;
                app->launch_time_ms = now - 1000u;
            } else {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_GAME_STOPPING) {
            if (app->is_game_running) app->game_stop = PLAYER_GAME_STOP_REQUESTED;
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ASSERT_GAME_RUNNING) {
            printf("[PLAYER_UI_TEST] assert_game_running result=%s\n",
                   app->is_game_running ? "PASS" : "FAIL");
            if (!app->is_game_running) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_VPAD) {
            if (!player_ui_test_run_vpad()) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else if (scripted_event.type == SDL_EVENT_USER &&
                   scripted_event.user.code == PLAYER_UI_TEST_ACTION_ASSERT_DEVICE_RESETS) {
            int resets = g_ui_test_next_ui != NULL
                ? player_ui_nk_test_device_resets(g_ui_test_next_ui) : -1;
            bool matches = resets >= 0 && (Uint32)resets == scripted_event.user.windowID;
            printf("[PLAYER_UI_TEST] assert_device_resets result=%s actual=%d\n",
                   matches ? "PASS" : "FAIL", resets);
            if (!matches) {
                t->failed = true;
                t->quit_queued = true;
                *running = false;
            }
        } else {
            if (scripted_event.type == SDL_EVENT_DROP_FILE) {
                t->drop_data = (char *)scripted_event.drop.data;
            }
            player_ui_test_from_virtual_pad(&scripted_event);
            if (!SDL_PushEvent(&scripted_event)) {
                if (t->drop_data) {
                    SDL_free(t->drop_data);
                    t->drop_data = NULL;
                }
                t->failed = true;
                *running = false;
                fprintf(stderr, "[PLAYER_UI_TEST] Could not queue synthetic SDL event.\n");
            } else if (scripted_event.type == SDL_EVENT_QUIT) {
                t->quit_queued = true;
            } else if ((scripted_event.type == SDL_EVENT_KEY_DOWN ||
                        scripted_event.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) &&
                       !s_ui_test_hold_key) {
                /* A scripted press is a whole tap: the release follows in
                   the same frame, as a person's key or button does. The
                   next UI's input model ignores a second press of a key it
                   still holds. */
                SDL_Event release = scripted_event;
                if (release.type == SDL_EVENT_KEY_DOWN) {
                    release.type = SDL_EVENT_KEY_UP;
                    release.key.down = false;
                } else {
                    release.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
                    release.gbutton.down = false;
                }
                if (!SDL_PushEvent(&release)) {
                    t->failed = true;
                    *running = false;
                    fprintf(stderr, "[PLAYER_UI_TEST] Could not queue synthetic SDL "
                                    "release event.\n");
                }
            }
        }
    } else if (next_event == 0) {
        if (!(t->wait_background &&
              (background_pending))) {
            memset(&scripted_event, 0, sizeof(scripted_event));
            scripted_event.type = SDL_EVENT_QUIT;
            if (!SDL_PushEvent(&scripted_event)) {
                t->failed = true;
                *running = false;
                fprintf(stderr, "[PLAYER_UI_TEST] Could not queue synthetic quit.\n");
            } else {
                t->quit_queued = true;
            }
        }
    } else {
        t->failed = true;
        *running = false;
        fprintf(stderr, "[PLAYER_UI_TEST] Invalid synthetic event script near byte %llu.\n",
                (unsigned long long)t->event_cursor);
    }
    }
}

void player_ui_test_event_handled(PlayerUiTest *t, const SDL_Event *event) {
    if (t->drop_data && event->type == SDL_EVENT_DROP_FILE &&
        event->drop.data == t->drop_data) {
        SDL_free(t->drop_data);
        t->drop_data = NULL;
    }
}

/* NK_UI_TEST_LIST_AFTER_EXPOSE changes the library between the expose redraw and the
   ordinary frame that applies its held action (#4555): "insert" puts a game at the top,
   "remove" takes the first game out, "reorder" swaps the first two. The library changes the
   way a commit does, and the player's list follows it. */
static void player_ui_test_change_list_after_expose(PlayerApp *app) {
    const char *change = getenv("NK_UI_TEST_LIST_AFTER_EXPOSE");
    NkLibrary *library = &app->library;
    if (!change || library->count < 2) return;
    if (strcmp(change, "insert") == 0 && library->count < NK_MAX_GAMES) {
        memmove(&library->entries[1], &library->entries[0],
                sizeof(library->entries[0]) * (size_t)library->count);
        memset(&library->entries[0], 0, sizeof(library->entries[0]));
        snprintf(library->entries[0].disc_id, sizeof(library->entries[0].disc_id), "Inserted1");
        snprintf(library->entries[0].title_name, sizeof(library->entries[0].title_name),
                 "Inserted game");
        snprintf(library->entries[0].iso_path, sizeof(library->entries[0].iso_path),
                 "inserted.iso");
        library->entries[0].is_sample = true;
        library->count++;
    } else if (strcmp(change, "remove") == 0) {
        memmove(&library->entries[0], &library->entries[1],
                sizeof(library->entries[0]) * (size_t)(library->count - 1));
        library->count--;
    } else if (strcmp(change, "reorder") == 0) {
        NkGameEntry first = library->entries[0];
        library->entries[0] = library->entries[1];
        library->entries[1] = first;
    } else {
        return;
    }
    player_app_sync_library(app);
}

/* The library's order, once the list changed under a held action (#4555). */
static void player_ui_test_report_list_order(const PlayerApp *app) {
    if (!getenv("NK_UI_TEST_LIST_AFTER_EXPOSE")) return;
    printf("[PLAYER_UI_TEST] library_order discs=");
    for (int i = 0; i < app->game_count && i < 8; i++) {
        printf("%s%s", i ? "," : "", app->games[i].disc_id);
    }
    printf("\n");
}

static void player_ui_test_step_clock(const PlayerUiTest *t) {
    const uint64_t step_ms = player_ui_test_clock_step_ms(t);
    if (step_ms && g_ui_test_next_ui) {
        /* The launcher's own object; only this file sees it as const. */
        player_ui_nk_hold_clock((PlayerUiNk *)g_ui_test_next_ui,
                                (double)((uint64_t)t->frame + 1u) * (double)step_ms / 1000.0);
    }
}

/* NK_UI_TEST_HOLD_PACKAGE_RETRY=1: a package check that could not start is not tried again by the
   launcher itself (it does so after 5 s), so only the player's own retry starts another. */
static void player_ui_test_hold_package_retry(const PlayerUiTest *t, PlayerApp *app) {
    const char *hold = t->mode ? getenv("NK_UI_TEST_HOLD_PACKAGE_RETRY") : NULL;
    if (!hold || strcmp(hold, "1") != 0) return;
    for (int i = 0; i < MAX_LIBRARY_GAMES; i++) {
        if (app->runtime_package_worker_failures[i].valid)
            app->runtime_package_worker_failures[i].retry_after_ms = UINT64_MAX;
    }
}

void player_ui_test_begin_frame(PlayerUiTest *t, SDL_Window *window, PlayerApp *app) {
    player_ui_test_step_clock(t);
    player_ui_test_hold_package_retry(t, app);
    /* The initial draw has already populated the library grid before the scripted frames. */
    if (t->mode && t->frame == 0 && app->active_view == VIEW_LIBRARY) {
        const char *tools = getenv("NK_UI_TEST_TOOLS");
        if (tools && strcmp(tools, "progress-after-library") == 0 &&
            player_app_prereq_begin(app, 0, false, true)) {
            ui_test_tools_progress(app);
        }
    }
    if (t->modal_expose_before_render) {
        /* The event pump delivered the key, but the regular draw has yet to consume it. */
        t->modal_expose_before_render = false;
        player_ui_test_push_modal_expose(window);
        /* Navigation between the expose and the ordinary frame (#4478). */
        const char *next = getenv("NK_UI_TEST_AFTER_EXPOSE");
        if (next && app->active_view == VIEW_ACE_SETTINGS) {
            if (strcmp(next, "close") == 0) {
                player_app_close_enhanced_page(app);
            } else {
                for (int i = 0; i < app->game_count; i++) {
                    if (strcmp(app->games[i].disc_id, next) != 0) continue;
                    if (strcmp(app->enhanced_page_disc, next) == 0)
                        player_app_close_enhanced_page(app);
                    player_app_open_title_enhanced(app, i);
                    break;
                }
            }
        }
        player_ui_test_change_list_after_expose(app);
    }
    t->frame_started_ns = t->mode ? SDL_GetTicksNS() : 0;
    t->frame_validation_count = t->mode
        ? player_app_ui_test_validation_calls() : 0;
}

/* The text a frame drew, with each text run joined by a space: element `id`'s alone, or every
   element's for 0. */
static const char *player_ui_test_drawn_text_of(unsigned id, uint64_t *out_hash) {
    static char dump[256u * 1024u];
    static char text[64u * 1024u];
    uint64_t hash = UINT64_C(1469598103934665603);
    size_t used = 0u;
    const char *line;
    (void)player_ui_nk_test_dump(g_ui_test_next_ui, dump, sizeof(dump));
    /* nk_ui_dump: `<id> <KIND> <x> <y> <w> <h> <rgba> "<escaped text>"` per command. */
    for (line = dump; *line != '\0';) {
        const char *end = strchr(line, '\n');
        const char *open;
        const char *close;
        if (end == NULL) end = line + strlen(line);
        open = memchr(line, '"', (size_t)(end - line));
        close = end;
        while (close > line && close[-1] != '"') --close;
        if (end - line > 14 && strncmp(line + 9, "TEXT ", 5) == 0 && open != NULL &&
            (id == 0u || strtoul(line, NULL, 16) == id) &&
            close - 1 > open) {
            if (used > 0u && used + 1u < sizeof(text)) text[used++] = ' ';
            for (const char *c = open + 1; c < close - 1 && used + 1u < sizeof(text); ++c) {
                char value = *c;
                if (value == '\\' && c + 1 < close - 1) {
                    ++c;
                    value = *c == 'n' || *c == 'r' || *c == 't' ? ' ' : *c;
                }
                text[used++] = value;
            }
        }
        line = *end == '\n' ? end + 1 : end;
    }
    text[used] = '\0';
    for (size_t i = 0u; i < used; ++i) {
        hash = (hash ^ (unsigned char)text[i]) * UINT64_C(1099511628211);
    }
    *out_hash = hash;
    return text;
}

static const char *player_ui_test_drawn_text(uint64_t *out_hash) {
    return player_ui_test_drawn_text_of(0u, out_hash);
}

/* #4546: every setting now has its explanation beside it. Read the rendered section. */
static void player_ui_test_report_settings_help(const PlayerApp *app) {
    static uint64_t last_hash;
    uint64_t hash;
    if (g_ui_test_next_ui == NULL || app->active_view != VIEW_SETTINGS) {
        last_hash = 0u;
        return;
    }
    const char *text = player_ui_test_drawn_text(&hash);
    if (hash == last_hash) return;
    last_hash = hash;
    printf("[PLAYER_UI_TEST] settings_help text=%s\n", text);
    fflush(stdout);
}

/* #4583: a run asserts what the Updates page told the player about the data. */
static void player_ui_test_report_update_text(const PlayerApp *app) {
    static PlayerUpdatePhase last_phase = PLAYER_UPDATE_IDLE;
    static uint64_t last_hash = 0u;
    uint64_t hash;
    if (g_ui_test_next_ui == NULL ||
        (app->update.phase != PLAYER_UPDATE_DOWNLOADED &&
         app->update.phase != PLAYER_UPDATE_INSTALLED)) {
        return;
    }
    const char *text = player_ui_test_drawn_text(&hash);
    if (app->update.phase == last_phase && hash == last_hash) return;
    last_phase = app->update.phase;
    last_hash = hash;
    printf("[PLAYER_UI_TEST] update_text phase=%s text=%s\n",
           player_update_phase_name(app->update.phase), text);
    fflush(stdout);
}

static void player_ui_test_report_about_text(void) {
    static uint64_t last_hash;
    uint64_t hash;
    if (g_ui_test_next_ui == NULL ||
        player_ui_nk_test_route(g_ui_test_next_ui) != PLAYER_UI_ROUTE_ABOUT) {
        last_hash = 0u;
        return;
    }
    const char *text = player_ui_test_drawn_text(&hash);
    if (hash == last_hash) return;
    last_hash = hash;
    printf("[PLAYER_UI_TEST] about_text text=%s\n", text);
    fflush(stdout);
}

/* #4733: the text the build queue screen drew, so a run can read its lead line as the queue
   is reordered or emptied. */
static void player_ui_test_report_queue_text(const PlayerApp *app) {
    static uint64_t last_hash;
    static bool drawn;
    uint64_t hash;
    if (g_ui_test_next_ui == NULL ||
        player_ui_nk_test_route(g_ui_test_next_ui) != PLAYER_UI_ROUTE_QUEUE) {
        last_hash = 0u;
        drawn = false;
        return;
    }
    /* The screen it opened from drew the frame the route changed on. */
    if (!drawn) {
        drawn = true;
        return;
    }
    const char *text = player_ui_test_drawn_text(&hash);
    if (hash == last_hash) return;
    last_hash = hash;
    printf("[PLAYER_UI_TEST] queue_text count=%d paused=%d text=%s\n", app->rebuild_queue.count,
           app->rebuild_queue.paused ? 1 : 0, text);
    fflush(stdout);
}

/* #5343: the text the quit question drew, so a run can read its running-game warning. */
static void player_ui_test_report_leave_text(void) {
    static uint64_t last_hash;
    static bool drawn;
    uint64_t hash;
    if (g_ui_test_next_ui == NULL ||
        player_ui_nk_test_route(g_ui_test_next_ui) != PLAYER_UI_ROUTE_LEAVE) {
        last_hash = 0u;
        drawn = false;
        return;
    }
    /* The screen it opened from drew the frame the route changed on. */
    if (!drawn) {
        drawn = true;
        return;
    }
    const char *text = player_ui_test_drawn_text(&hash);
    if (hash == last_hash) return;
    last_hash = hash;
    printf("[PLAYER_UI_TEST] leave_text text=%s\n", text);
    fflush(stdout);
}

/* NK_UI_TEST_FRAME_DELAY_MS waits between frames, standing in for a busy computer (#6280). */
static void player_ui_test_delay_frame(void) {
    const char *text = getenv("NK_UI_TEST_FRAME_DELAY_MS");
    uint64_t delay_ms = 0;
    if (text && player_ui_test_parse_positive_u64(text, &delay_ms) && delay_ms <= 5000u) {
        SDL_Delay((Uint32)delay_ms);
    }
}

void player_ui_test_end_frame(PlayerUiTest *t, const PlayerApp *app, SDL_Renderer *renderer,
                              bool running, const char *invalid_disc_message) {
    if (t->mode) {
        player_ui_test_report_update_text(app);
        player_ui_test_report_about_text();
        player_ui_test_report_settings_help(app);
        player_ui_test_report_queue_text(app);
        player_ui_test_report_leave_text();
        t->frame++;
        if (app->launch_pending) SDL_AddAtomicInt(&s_ui_test_start_frames, 1);
        player_ui_test_report_list_order(app);
        uint64_t validations = player_app_ui_test_validation_calls();
        validations = validations >= t->frame_validation_count
            ? validations - t->frame_validation_count : validations;
        player_ui_test_report_frame(t->frame, app, renderer,
                                   running && !app->should_quit, t->frame_started_ns,
                                   SDL_GetTicksNS() - t->frame_started_ns,
                                   validations, invalid_disc_message, t->script_step);
        if (!running || app->should_quit) {
            bool captured = t->screenshot_path &&
                player_host_save_screenshot(renderer, t->screenshot_path);
            printf("[PLAYER_UI_TEST] screenshot=%s width=%d height=%d\n",
                   captured ? "PASS" : "FAIL", app->window_width, app->window_height);
            if (!captured) t->failed = true;
        } else {
            player_ui_test_delay_frame();
        }
    }
}

bool player_ui_test_skip_factory_restart(const PlayerUiTest *t) {
    if (t->mode) {
        puts("[PLAYER_UI_TEST] factory_reset restart=skipped");
        return true;
    }
    return false;
}

bool player_ui_test_take_cache_rescan_deferral(void) {
    if (s_ui_test_defer_cache_rescan_once) {
        s_ui_test_defer_cache_rescan_once = false;
        return true;
    }
    return false;
}

/* Models SDL refusing the push so the harness can prove the reclaim path.
   The event must not be queued at all: a queued event the reclaim then
   races would free a job the queue still owns. */
bool player_ui_test_drop_worker_event(void) {
    return s_ui_test_drop_worker_event;
}

/* Holds a worker of the Saves page for as many ms as the variable says. "until-release", or any word that
   ends so, holds it until the script's RELEASE_HOLD: the frames that a test wants to see meanwhile then come
   on a slow computer too. `cancel` ends both. A launcher that does the work on the thread that draws never
   gets to that step: the hold then ends by itself, and the test finds no such frame. */
void player_ui_test_hold_worker(const char *name, SDL_AtomicInt *cancel);
void player_ui_test_hold_worker(const char *name, SDL_AtomicInt *cancel) {
    const char *hold = getenv(name);
    if (hold == NULL) return;
    const bool scripted = strstr(hold, "until-release") != NULL;
    const uint64_t start = SDL_GetTicks(), hold_ms = strtoul(hold, NULL, 10);
    while (!SDL_GetAtomicInt(cancel) &&
           (scripted ? player_ui_test_hold_waits(start) : SDL_GetTicks() - start < hold_ms)) SDL_Delay(1u);
}

void player_ui_test_delay_package_status_worker(bool (*closing)(void *user)) {
    const char *delay_text = getenv("NK_UI_TEST_PACKAGE_STATUS_WORKER_DELAY_MS");
    if (delay_text && strcmp(delay_text, "until-release") == 0) {
        const uint64_t start = SDL_GetTicks();
        while (!closing(NULL) && player_ui_test_hold_waits(start)) SDL_Delay(1u);
        return;
    }
    if (delay_text && delay_text[0]) {
        char *end = NULL;
        unsigned long delay = strtoul(delay_text, &end, 10);
        /* A slow check, standing in for hashing a large package: it stops
           when the launcher closes, as the hashing does. */
        if (end && *end == '\0' && delay <= 5000) {
            for (unsigned long waited = 0; waited < delay && !closing(NULL);
                 waited += 10u) {
                SDL_Delay(10);
            }
        }
    }
}

void player_ui_test_delay_storage_worker(SDL_AtomicInt *cancel) {
    const char *delay_text = getenv("NK_UI_TEST_STORAGE_WORKER_DELAY_MS");
    if (!delay_text || !delay_text[0]) return;
    unsigned long delay = strtoul(delay_text, NULL, 10);
    for (unsigned long waited = 0; waited < delay && !SDL_GetAtomicInt(cancel); waited += 10u)
        SDL_Delay(10);
    printf("[PLAYER_UI_TEST] storage_measure ended cancelled=%d\n", SDL_GetAtomicInt(cancel));
    fflush(stdout);
}

void player_ui_test_package_gate_wait(const GameRecord *game) {
    if (s_ui_test_package_gate && strcmp(s_ui_test_package_gate_disc, game->disc_id) == 0) {
        SDL_WaitSemaphore(s_ui_test_package_gate);
    }
}

void player_ui_test_package_handoff(const GameRecord *game, bool removing, bool joined) {
    if (!s_ui_test_package_gate || strcmp(s_ui_test_package_gate_disc, game->disc_id) != 0) return;
    printf("[PLAYER_UI_TEST] package_handoff disc=%s removing=%d joined=%d\n",
           game->disc_id, removing, joined);
    if (removing) SDL_SetAtomicInt(&s_ui_test_removal_released, 1);
}

void player_ui_test_package_gate_release(void) {
    if (s_ui_test_package_gate) SDL_SignalSemaphore(s_ui_test_package_gate);
}

void player_ui_test_package_gate_destroy(void) {
    if (s_ui_test_package_gate) SDL_DestroySemaphore(s_ui_test_package_gate);
    s_ui_test_package_gate = NULL;
}

void player_ui_test_report_build_check_start(const PlayerApp *app, const PlayerUiNk *ui,
                                             int index, bool forced) {
    if (!s_ui_test_package_gate) return;
    int shown[PLAYER_UI_SHOWN_TITLES_MAX];
    const bool shown_only = player_ui_nk_view_active(ui, app);
    size_t count = player_ui_nk_shown_titles(ui, shown, PLAYER_UI_SHOWN_TITLES_MAX);
    bool visible = false;
    for (size_t i = 0; i < count; ++i) {
        if (shown[i] == index) visible = true;
    }
    int pending = 0;
    for (int i = 0; i < app->rebuild_queue.count; ++i) {
        if (app->rebuild_queue.entries[i].state == PLAYER_REBUILD_PENDING) ++pending;
    }
    printf("[PLAYER_UI_TEST] build_check_worker disc=%s index=%d cache=%llu session=%llu "
           "forced=%d shown_only=%d shown=%d selected=%d pending=%d\n",
           app->games[index].disc_id, index,
           (unsigned long long)app->runtime_package_cache_generation,
           (unsigned long long)app->build_session.session_generation,
           forced, shown_only, visible, app->selected_game_index == index, pending);
}

void player_ui_test_catalog_begin(PlayerUiTestCatalog *c) {
    if (s_ui_test_catalog_reload_count > 0 &&
        s_ui_test_catalog_reload_path &&
        s_ui_test_catalog_reload_path[0] &&
        !s_ui_test_catalog_reload_started) {
        c->start = SDL_CreateSemaphore(0);
        c->done = SDL_CreateSemaphore(0);
        c->repetitions = s_ui_test_catalog_reload_count;
        if (!c->start || !c->done) {
            if (c->start) {
                SDL_DestroySemaphore(c->start);
                c->start = NULL;
            }
            if (c->done) {
                SDL_DestroySemaphore(c->done);
                c->done = NULL;
            }
        }
    }
}

/* Every exit of the worker reaches this loop, including the warm-cache shortcut,
   so the UI thread's reload hand-off can never wait for a repetition this worker
   would skip. */
void player_ui_test_catalog_run_worker(PlayerUiTestCatalog *c, const GameRecord *game,
                                       NkRuntimePackageStatus status, const char *root) {
    if (c->start && c->done) {
        for (unsigned i = 0; i < c->repetitions; i++) {
            (void)SDL_WaitSemaphore(c->start);
            NkRuntimePackageStatus repeated_status = status;
            if (root) {
                repeated_status = nk_launch_validate_runtime_package(
                    root, game, NULL, NULL, 0);
            }
            if (repeated_status != status) {
                c->status_mismatch = true;
            }
            c->status_checks++;
            (void)SDL_SignalSemaphore(c->done);
        }
    }
}

/* The worker thread could not start: its semaphores are not used. */
void player_ui_test_catalog_release(PlayerUiTestCatalog *c) {
    if (c->start) {
        SDL_DestroySemaphore(c->start);
        c->start = NULL;
    }
    if (c->done) {
        SDL_DestroySemaphore(c->done);
        c->done = NULL;
    }
}

void player_ui_test_catalog_report(PlayerUiTestCatalog *c, NkRuntimePackageStatus status) {
    if (c->repetitions > 0) {
        bool stress_passed = !s_ui_test_catalog_reload_failed &&
            s_ui_test_catalog_reload_completed == c->repetitions &&
            c->status_checks == c->repetitions &&
            !c->status_mismatch;
        printf("[PLAYER_UI_TEST] catalog_reload result=%s reloads=%u "
               "status_checks=%u status=%d\n",
               stress_passed ? "PASS" : "FAIL",
               s_ui_test_catalog_reload_completed,
               c->status_checks, (int)status);
        if (c->start) {
            SDL_DestroySemaphore(c->start);
            c->start = NULL;
        }
        if (c->done) {
            SDL_DestroySemaphore(c->done);
            c->done = NULL;
        }
    }
}

/* The UI thread's half of the stress: each reload of the title catalog pairs with one
   of the worker's validations. */
void player_ui_test_catalog_drive(PlayerUiTestCatalog *c) {
    if (c->start && c->done && !s_ui_test_catalog_reload_started) {
        s_ui_test_catalog_reload_started = true;
        for (unsigned i = 0; i < s_ui_test_catalog_reload_count; i++) {
            (void)SDL_SignalSemaphore(c->start);
            char reload_error[256] = "";
            if (!nk_title_manifest_load_overlay_ext(
                    s_ui_test_catalog_reload_path, true, reload_error,
                    sizeof(reload_error))) {
                s_ui_test_catalog_reload_failed = true;
            } else {
                s_ui_test_catalog_reload_completed++;
            }
            (void)SDL_WaitSemaphore(c->done);
        }
    }
}

bool player_ui_test_fail_package_check_thread(int index, const GameRecord *game) {
    printf("[PLAYER_UI_TEST] package_check index=%d disc=%s\n", index, game->disc_id);
    g_ui_test_package_status_thread_create_attempts++;
    bool fail_thread_create =
        player_ui_test_fail_thread_create_for_game(game);
    for (unsigned failure = 0;
         failure < g_ui_test_fail_package_status_thread_create_count;
         failure++) {
        if (g_ui_test_package_status_thread_create_attempts ==
            g_ui_test_fail_package_status_thread_create_on_attempts[failure]) {
            fail_thread_create = true;
            break;
        }
    }
    if (fail_thread_create) {
        int fail_title_index = player_ui_test_fail_title_index(game->disc_id);
        if (fail_title_index >= 0) {
            g_ui_test_fail_package_status_thread_create_for_counts[
                fail_title_index]++;
        }
    }
    return fail_thread_create;
}

void player_ui_test_report_post_build_validation(int status, const char *reason,
                                                 uint64_t job_session_generation,
                                                 uint64_t current_session_generation) {
    printf("[PLAYER_UI_TEST] post_build_validation status=%d reason=%s "
           "build_session_generation=%llu current_build_session_generation=%llu\n",
           status, reason[0] ? reason : "none",
           (unsigned long long)job_session_generation,
           (unsigned long long)current_session_generation);
}

void player_ui_test_report_post_build_transition(PlayerApp *app, const char *disc_id,
                                                 int current_index) {
    /* runtime= is what makes the title's card offer PLAY. */
    printf("[PLAYER_UI_TEST] post_build_transition view=ready_library "
           "disc=%s found=%d prepared=%d status=%d runtime=%d\n",
           disc_id, current_index >= 0,
           current_index >= 0
               ? app->games[current_index].is_prepared : 0,
           current_index >= 0
               ? (int)app->games[current_index].status : -1,
           current_index >= 0
               ? (int)player_app_cached_game_has_runtime(
                     app, &app->games[current_index]) : 0);
}

/* The UI test holds the worker, to see the library draw frames while a check runs. */
static int SDLCALL player_ui_test_pick_thread(void *data) {
    const UiTestPickCall *call = (const UiTestPickCall *)data;
    if (s_ui_test_pick_count < 0) {
        (void)SDL_SetError("%s", s_ui_test_pick);
        call->callback(call->userdata, NULL, -1);
        return 0;
    }
    const char *files[UI_TEST_PICK_MAX + 1];
    const char *next = s_ui_test_pick;
    for (int i = 0; i < s_ui_test_pick_count; i++) {
        files[i] = next;
        next += strlen(next) + 1u;
    }
    files[s_ui_test_pick_count] = NULL;
    call->callback(call->userdata, files, 0);
    return 0;
}

static int SDLCALL player_ui_test_held_pick_thread(void *data) {
    const UiTestPickCall *call = (const UiTestPickCall *)data;
    const char *files[2] = { call->path[0] ? call->path : NULL, NULL };
    call->callback(call->userdata, files, 0);
    return 0;
}

static bool player_ui_test_answer_held_picks(bool at_once) {
    SDL_Thread *threads[UI_TEST_PICK_HELD_MAX] = {NULL};
    bool ok = true;
    char *next = s_ui_test_held_answers;
    for (int i = 0; next && ok; i++) {
        char *answer = next;
        next = strchr(answer, '|');
        if (next) *next++ = '\0';
        const int held = answer[0] - '0';
        ok = i < UI_TEST_PICK_HELD_MAX && held >= 0 && held < s_ui_test_held_pick_count &&
             answer[1] == ':' && s_ui_test_held_picks[held].callback != NULL;
        if (!ok) {
            fprintf(stderr, "[PLAYER_UI_TEST] PICK_HELD: no open request for \"%s\"\n", answer);
            break;
        }
        static UiTestPickCall calls[UI_TEST_PICK_HELD_MAX];
        calls[i] = s_ui_test_held_picks[held];
        calls[i].path = answer + 2;
        s_ui_test_held_picks[held].callback = NULL;
        printf("[PLAYER_UI_TEST] pick_held request=%d answered\n", held);
        threads[i] = SDL_CreateThread(player_ui_test_held_pick_thread, "ui-test-picker", &calls[i]);
        ok = threads[i] != NULL;
        if (!at_once) {
            SDL_WaitThread(threads[i], NULL);
            threads[i] = NULL;
        }
    }
    for (int i = 0; i < UI_TEST_PICK_HELD_MAX; i++) SDL_WaitThread(threads[i], NULL);
    return ok;
}

bool player_ui_test_answer_picker(SDL_DialogFileCallback callback, void *userdata) {
    if (!callback) return false;
    if (s_ui_test_pick_hold && s_ui_test_held_pick_count < UI_TEST_PICK_HELD_MAX) {
        s_ui_test_pick_hold = false;
        printf("[PLAYER_UI_TEST] pick_held request=%d open\n", s_ui_test_held_pick_count);
        s_ui_test_held_picks[s_ui_test_held_pick_count++] =
            (UiTestPickCall){ callback, userdata, NULL };
        return true;
    }
    if (!s_ui_test_pick_pending) return false;
    s_ui_test_pick_pending = false;
    UiTestPickCall call = { callback, userdata, NULL };
    SDL_Thread *thread = SDL_CreateThread(player_ui_test_pick_thread, "ui-test-picker", &call);
    if (!thread) {
        fprintf(stderr, "[PLAYER_UI_TEST] pick_file result=FAIL the picker thread did not "
                        "start: %s\n", SDL_GetError());
        return false;
    }
    SDL_WaitThread(thread, NULL);
    printf("[PLAYER_UI_TEST] pick_file answered\n");
    return true;
}

void player_ui_test_open_picker(SDL_DialogFileCallback callback, void *userdata, bool disc) {
    if (s_ui_test_open_picker.callback) {
        (void)SDL_SetError("Only one file dialog can be run at a time.");
        callback(userdata, NULL, -1);
        return;
    }
    s_ui_test_open_picker = (UiTestPickCall){ callback, userdata, NULL };
    s_ui_test_open_picker_is_disc = disc;
}

void player_ui_test_answer_open_picker(void) {
    if (player_ui_test_answer_picker(s_ui_test_open_picker.callback,
                                     s_ui_test_open_picker.userdata)) {
        s_ui_test_open_picker = (UiTestPickCall){ NULL, NULL, NULL };
    }
}

void player_ui_test_report_pick_taken(const char *what) {
    printf("[PLAYER_UI_TEST] pick_taken what=%s main_thread=%d\n", what ? what : "none",
           SDL_GetCurrentThreadID() == s_ui_test_main_thread ? 1 : 0);
}

void player_ui_test_hold_disc_check(void) {
    const char *hold = getenv("NK_UI_TEST_DISC_CHECK_HOLD_MS");
    if (hold && strcmp(hold, "arrival") == 0) {
        /* Until the script's ENHANCEMENT_ARRIVES has run, so the check's library
           synchronization is the first to read the declaration. The bound only keeps a
           script without that step from hanging; the run's own timeout reports it. */
        uint64_t expired = SDL_GetTicks() + 60000u;
        while (SDL_GetAtomicInt(&s_ui_test_enhancement_arrived) == 0 &&
               SDL_GetTicks() < expired) {
            SDL_Delay(1u);
        }
        return;
    }
    if (hold && strcmp(hold, "shown") == 0) {
        /* Until two library frames have shown the check, however long a busy computer takes to
           draw them. When they don't come, the script fails (player_ui_test_step_script). */
        const uint64_t expired = SDL_GetTicks() + 15000u;
        while (SDL_GetAtomicInt(&s_ui_test_disc_check_frames) < 2) {
            if (SDL_GetTicks() >= expired) {
                (void)SDL_SetAtomicInt(&s_ui_test_disc_check_unseen, 1);
                return;
            }
            SDL_Delay(1u);
        }
        return;
    }
    if (hold && hold[0]) SDL_Delay((Uint32)strtoul(hold, NULL, 10));
}

void player_ui_test_hold_build_disc_check(void) {
    const char *hold = getenv("NK_UI_TEST_BUILD_DISC_HOLD");
    if (!hold || !hold[0]) return;
    printf("[PLAYER_UI_TEST] build_disc_check held main_thread=%d\n",
           SDL_GetCurrentThreadID() == s_ui_test_main_thread ? 1 : 0);
    fflush(stdout);
    /* The bound only keeps a script without the release from hanging. */
    const uint64_t expired = SDL_GetTicks() + 60000u;
    while (!SDL_GetAtomicInt(&s_ui_test_build_disc_released) && SDL_GetTicks() < expired)
        SDL_Delay(1u);
    SDL_Delay((Uint32)strtoul(hold, NULL, 10));
    printf("[PLAYER_UI_TEST] build_disc_check released\n");
    fflush(stdout);
}

/* A package can hand off after the removal before this one was let go: that release is not this one's. */
void player_ui_test_begin_removal(void) {
    SDL_SetAtomicInt(&s_ui_test_removal_released, 0);
}

void player_ui_test_removal_ended(bool stopped) {
    printf("[PLAYER_UI_TEST] removal_ended stopped=%d\n", stopped);
}

void player_ui_test_hold_removal(SDL_AtomicInt *stop) {
    const char *hold = getenv("NK_UI_TEST_REMOVE_HOLD_MS");
    if (!hold || !hold[0]) return;
    const bool scripted = strcmp(hold, "until-release") == 0;
    player_ui_test_package_gate_release();
    const uint64_t end = SDL_GetTicks() + strtoul(hold, NULL, 10);
    while (!SDL_GetAtomicInt(stop) && !SDL_GetAtomicInt(&s_ui_test_removal_released) &&
           (scripted || SDL_GetTicks() < end))
        SDL_Delay(1u);
}

/* NK_UI_TEST_SCREENSHOT_DELAY_MS waits before --screenshot draws its frame, so a test can
   capture one view at two different times since SDL started (#2124). */
void player_ui_test_delay_screenshot(void) {
    const char *delay = getenv("NK_UI_TEST_SCREENSHOT_DELAY_MS");
    if (delay && delay[0]) SDL_Delay((Uint32)strtoul(delay, NULL, 10));
}

/* The launch worker's synthetic slow start: the launch takes this long before its checks. */
const char *player_ui_test_slow_start_text(void) {
    return getenv("NK_UI_TEST_SLOW_START_MS");
}

/* NK_UI_TEST_SLOW_START_FRAMES=<n>: the delay is cut into n parts, and each part ends only once
   the launcher has drawn a frame since it began. A launcher that stops drawing during the start
   is then found by that, not by how long a frame took. */
void player_ui_test_slow_start(const PlayerUiTestLaunch *launch) {
    const char *text = getenv("NK_UI_TEST_SLOW_START_FRAMES");
    uint64_t parts = 0;
    if (launch->slow_start_ms == 0u) return;
    if (!text || !player_ui_test_parse_positive_u64(text, &parts)) {
        SDL_Delay(launch->slow_start_ms);
        return;
    }
    for (uint64_t part = 1; part <= parts; ++part) {
        const int seen = SDL_GetAtomicInt(&s_ui_test_start_frames);
        const Uint64 give_up = SDL_GetTicks() + 30000u;
        SDL_Delay((Uint32)(launch->slow_start_ms / parts));
        while (SDL_GetAtomicInt(&s_ui_test_start_frames) == seen) {
            if (SDL_GetTicks() >= give_up) {
                printf("[PLAYER_UI_TEST] slow_start result=FAIL no frame in part %llu of %llu\n",
                       (unsigned long long)part, (unsigned long long)parts);
                fflush(stdout);
                return;
            }
            SDL_Delay(5);
        }
    }
    printf("[PLAYER_UI_TEST] slow_start result=PASS parts=%llu\n", (unsigned long long)parts);
    fflush(stdout);
}

bool player_ui_test_disc_fails_slowly(void) {
    static unsigned long failed;
    const char *count = getenv("NK_UI_TEST_ACH_SLOW_DISCS");
    if (!count || failed >= strtoul(count, NULL, 10)) return false;
    failed++;
    SDL_Delay(1100u);
    return true;
}

void player_ui_test_report_unsupported_look(uint32_t wait_ms) {
    printf("[PLAYER_UI_TEST] unsupported_look wait_ms=%u\n", (unsigned)wait_ms);
    fflush(stdout);
}

void player_ui_test_report_held_action_dropped(const PlayerApp *app, const char *disc_id) {
    const size_t lines = player_dev_log_count(app);
    printf("[PLAYER_UI_TEST] held_action_dropped disc=%s log=%s\n",
           disc_id && disc_id[0] ? disc_id : "none",
           lines ? player_dev_log_line(app, lines - 1u) : "none");
}

void player_ui_test_report_launch_worker(bool launcher_audio_closed) {
    printf("[PLAYER_UI_TEST] launch_worker_start launcher_audio=%s music=%s decoder=%s "
           "sounds=%s\n",
           launcher_audio_closed ? "closed" : "open",
           player_ui_nk_music_state_name(g_ui_test_next_ui),
           player_ui_nk_music_decoding(g_ui_test_next_ui) ? "running" : "idle",
           player_ui_nk_ui_sounds_hold_audio(g_ui_test_next_ui) ? "open" : "closed");
}

void player_ui_test_report_launch_work(const PlayerLaunchWork *work) {
    PlayerPlayResolved play;
    player_play_resolve(&work->settings, work->game.disc_id, &play);
    printf("[PLAYER_UI_TEST] launch_work disc=%s variant=%s mode=%s cheats=%d\n",
           work->game.disc_id,
           work->game.enhancement_package_id[0] ? work->game.enhancement_package_id : "none",
           player_play_mode_name(play.mode), work->settings.cheats || work->cheats_session ? 1 : 0);
}

/* The headless regression cannot open a modal box, so it reads the dialog
   the host would show from these lines; the message's line break is
   written as \n to keep it on one. */
void player_ui_test_report_quit_dialog(const SDL_MessageBoxData *dialog) {
    printf("[PLAYER_UI_TEST] QUIT_DIALOG title=%s\n", dialog->title);
    printf("[PLAYER_UI_TEST] QUIT_DIALOG message=");
    for (const char *ch = dialog->message; *ch; ++ch) {
        if (*ch == '\n') fputs("\\n", stdout);
        else putchar(*ch);
    }
    putchar('\n');
    for (int i = 0; i < dialog->numbuttons; ++i) {
        const SDL_MessageBoxButtonData *button = &dialog->buttons[i];
        printf("[PLAYER_UI_TEST] QUIT_DIALOG button id=%d return_default=%d "
               "escape_default=%d label=%s\n",
               button->buttonID,
               (button->flags & SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT) != 0,
               (button->flags & SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT) != 0,
               button->text);
    }
    fflush(stdout);
}

bool player_ui_test_messagebox_fails(void) {
    return getenv("NK_UI_TEST_MESSAGEBOX_FAIL") != NULL;
}

SDL_WindowFlags player_ui_test_front_flags(SDL_WindowFlags flags) {
    const char *state = getenv("NK_UI_TEST_WINDOW_STATE");
    if (state == NULL) return flags;
    return strcmp(state, "minimized") == 0 ? SDL_WINDOW_MINIMIZED | SDL_WINDOW_MAXIMIZED
         : strcmp(state, "maximized") == 0 ? SDL_WINDOW_MAXIMIZED
         : strcmp(state, "full-screen") == 0 ? SDL_WINDOW_FULLSCREEN : flags;
}

void player_ui_test_report_window_front(bool restored) {
    printf("[PLAYER_UI_TEST] window_front restored=%d\n", restored ? 1 : 0);
    fflush(stdout);
}

bool player_ui_test_window_fails(void) {
    if (getenv("NK_UI_TEST_WINDOW_FAIL") == NULL) return false;
    SDL_SetError("Window creation failed for the UI test");
    return true;
}

void player_ui_test_report_open_url(const char *url) {
    printf("[PLAYER_UI_TEST] open_url=%s\n", url);
    fflush(stdout);
}

/* The test reads the report from stdout, one line: newlines become " | ". */
void player_ui_test_report_copied_details(bool copied, const char *report) {
    printf("[PLAYER_UI_TEST] copied_details clipboard=%d report=", copied ? 1 : 0);
    for (const char *c = report; *c; c++) {
        if (*c == '\n') fputs(c[1] ? " | " : "", stdout);
        else putchar(*c);
    }
    putchar('\n');
}

/* The regression build never reaches the network: its transport answers from
   files in NK_UI_TEST_UPDATE_DIR (releases.json for the API, otherwise the
   URL's last part), and a missing file is "offline". */
typedef struct {
    FILE *file;
    char final_url[512];
    bool stalled;                /* NK_UI_TEST_UPDATE_STALL: no byte ever arrives */
    PackageHttpCancel *cancel;   /* the job's, which ends a stalled read */
} PlayerUpdateTestResponse;

/* How long a stalled read waits before it fails, as a transport's own limit does. Longer than
   the test waits for the page, so only the cancel ends the read in time. */
#define PLAYER_UPDATE_TEST_STALL_MS 60000u

static void player_update_test_stall_close(void *handle) {
    (void)handle;   /* nothing to close: the call below sees the cancel by itself */
}

/* A read on a connection that sends nothing: it returns only when the cancel comes, as a
   blocked call of the native transports does, or when the limit passes. */
static void player_update_test_stall(PlayerUpdateTestResponse *response) {
    PackageHttpCallSlot slot = {response, player_update_test_stall_close, false};
    const Uint64 end = SDL_GetTicks() + PLAYER_UPDATE_TEST_STALL_MS;
    printf("[PLAYER_UI_TEST] update_stalled\n");
    fflush(stdout);
    while (SDL_GetTicks() < end && package_http_call_begin(response->cancel, &slot)) {
        SDL_Delay(5);
        if (!package_http_call_end(response->cancel, &slot)) break;
    }
}

static bool player_update_test_read(void *context, unsigned char *buffer, size_t capacity,
                                    size_t *bytes_read) {
    PlayerUpdateTestResponse *response = (PlayerUpdateTestResponse *)context;
    if (response->stalled) {
        *bytes_read = 0;
        player_update_test_stall(response);
        return false;
    }
    *bytes_read = fread(buffer, 1, capacity, response->file);
    /* A slow link, so the progress and Cancel can be seen. */
    if (getenv("NK_UI_TEST_UPDATE_SLOW") != NULL) SDL_Delay(40);
    return !ferror(response->file);
}

static void player_update_test_close(void *context) {
    PlayerUpdateTestResponse *response = (PlayerUpdateTestResponse *)context;
    fclose(response->file);
    free(response);
}

/* A response that streams the file at path as the answer to url (the update and
   cover-art transports both answer from files); false, nothing open, when the
   file cannot be read. NK_UI_TEST_HTTP_FAILURE makes every one of these answers fail one way,
   as a native transport reports it: "unreachable" (no answer), "cut" (the body ends a byte
   before its declared length), "wrong-content" (a web page in the file's place), "too-large"
   (1 GiB announced) and "other-host" (the bytes come from another address); "stall" answers
   only after 30 seconds, "stall-long" after two minutes, and both then say stall_over, and "http-404" and the like answer with that HTTP error. An unknown
   name is an unreachable host, and is reported. */
static bool player_ui_test_file_response(const char *path, const char *url,
                                         PackageHttpResponse *out) {
    const char *failure = getenv("NK_UI_TEST_HTTP_FAILURE");
    if (failure && !failure[0]) failure = NULL;
    const bool cut = failure && strcmp(failure, "cut") == 0;
    const bool wrong = failure && strcmp(failure, "wrong-content") == 0;
    const bool large = failure && strcmp(failure, "too-large") == 0;
    const bool other = failure && strcmp(failure, "other-host") == 0;
    const bool long_stall = failure && strcmp(failure, "stall-long") == 0;
    if (long_stall || (failure && strcmp(failure, "stall") == 0)) {
        SDL_Delay(long_stall ? 120000u : 30000u);
        printf("[PLAYER_UI_TEST] stall_over\n");
        fflush(stdout);
        return false;
    }
    if (failure && strncmp(failure, "http-", 5) == 0) {
        memset(out, 0, sizeof(*out));
        out->http_status = atoi(failure + 5);
        return false;
    }
    if (failure && !cut && !wrong && !large && !other) {
        if (strcmp(failure, "unreachable") != 0) {
            fprintf(stderr, "[PLAYER_UI_TEST] unknown NK_UI_TEST_HTTP_FAILURE=%s\n", failure);
        }
        return false;
    }
    int64_t size = nk_platform_get_file_size(path);
    PlayerUpdateTestResponse *response =
        (PlayerUpdateTestResponse *)calloc(1u, sizeof(*response));
    if (!response || size < 0 || !(response->file = nk_fopen_utf8(path, "rb"))) {
        free(response);
        return false;
    }
    if (wrong) {
        static const char k_page[] = "<!DOCTYPE html><title>Sign in to this network</title>";
        fclose(response->file);
        response->file = tmpfile();
        if (!response->file || fwrite(k_page, 1, sizeof(k_page) - 1u, response->file) !=
                                   sizeof(k_page) - 1u) {
            if (response->file) fclose(response->file);
            free(response);
            return false;
        }
        rewind(response->file);
        size = (int64_t)(sizeof(k_page) - 1u);
    }
    snprintf(response->final_url, sizeof(response->final_url), "%s",
             other ? "https://elsewhere.example/answer" : url);
    memset(out, 0, sizeof(*out));
    out->final_url = response->final_url;
    out->has_content_length = true;
    out->content_length = large ? UINT64_C(1) << 30 : (uint64_t)size + (cut ? 1u : 0u);
    out->context = response;
    out->read = player_update_test_read;
    out->close = player_update_test_close;
    return true;
}

static bool player_update_test_open(void *context, const char *url, const char *allowed_hosts,
                                    PackageHttpResponse *out) {
    const char *dir = getenv("NK_UI_TEST_UPDATE_DIR");
    /* NK_UI_TEST_UPDATE_NEXT_DIR: the answers from the first failed step on, or with
       NK_UI_TEST_UPDATE_NEXT_AFTER_DOWNLOAD from the first finished download on. */
    const char *next = s_ui_test_update_next ? getenv("NK_UI_TEST_UPDATE_NEXT_DIR") : NULL;
    const char *name = strrchr(url, '/');
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    char path[NK_MAX_PATH];
    (void)allowed_hosts;
    if (next) dir = next;
    if (!dir || !name) return false;
    /* A busy machine: each download request (not the release list) answers only
       after NK_UI_TEST_UPDATE_REQUEST_DELAY_MS, so a script that waits a fixed
       time instead of for the update phase presses on before the step ends. */
    if (strcmp(url, NK_UPDATE_RELEASES_URL) == 0) {
        /* A check GitHub answers late (#5839). */
        uint64_t check_ms = 0;
        const char *check_text = getenv("NK_UI_TEST_UPDATE_CHECK_DELAY_MS");
        if (check_text && strcmp(check_text, "until-release") == 0) {
            const uint64_t start = SDL_GetTicks();
            PackageHttpCancel *cancel = options ? options->cancel : NULL;
            PackageHttpCallSlot slot = {&check_ms, player_update_test_stall_close, false};
            while (player_ui_test_hold_waits(start)) {
                if (!package_http_call_begin(cancel, &slot)) return false;
                SDL_Delay(1u);
                if (!package_http_call_end(cancel, &slot)) return false;
            }
        } else if (check_text && player_ui_test_parse_positive_u64(check_text, &check_ms) &&
            check_ms <= 60000u) SDL_Delay((Uint32)check_ms);
    } else {
        const char *delay_text = getenv("NK_UI_TEST_UPDATE_REQUEST_DELAY_MS");
        uint64_t delay_ms = 0;
        if (delay_text && player_ui_test_parse_positive_u64(delay_text, &delay_ms) &&
            delay_ms <= 60000u) {
            SDL_Delay((Uint32)delay_ms);
        } else if (delay_text && delay_text[0]) {
            fprintf(stderr, "[PLAYER_UI_TEST] Ignoring NK_UI_TEST_UPDATE_REQUEST_DELAY_MS=%s: "
                            "expected 1 to 60000.\n", delay_text);
        }
    }
    name = strcmp(url, NK_UPDATE_RELEASES_URL) == 0 ? "releases.json" : name + 1;
    if (snprintf(path, sizeof(path), "%s%c%s", dir, nk_platform_path_separator(), name) >=
        (int)sizeof(path)) {
        return false;
    }
    printf("[PLAYER_UI_TEST] update_request=%s\n", url);
    fflush(stdout);
    if (!player_ui_test_file_response(path, url, out)) return false;
    /* A connection that stalls once the release file itself is asked for: its checksum and
       signature files, whose names go on after the file's, arrive. */
    if (getenv("NK_UI_TEST_UPDATE_STALL") != NULL && strstr(name, ".sha256") == NULL &&
        strcmp(name, "releases.json") != 0) {
        PlayerUpdateTestResponse *response = (PlayerUpdateTestResponse *)out->context;
        response->stalled = true;
        response->cancel = options ? options->cancel : NULL;
    }
    return true;
}

PackageHttpOpen player_ui_test_update_transport(void) {
    return player_update_test_open;
}

static bool test_hex_value(char c, unsigned *out) {
    if (c >= '0' && c <= '9') {
        *out = (unsigned)(c - '0');
        return true;
    }
    if (c >= 'a' && c <= 'f') {
        *out = (unsigned)(c - 'a' + 10);
        return true;
    }
    if (c >= 'A' && c <= 'F') {
        *out = (unsigned)(c - 'A' + 10);
        return true;
    }
    return false;
}

static bool player_cover_art_test_decode_name(const char *encoded, char *out, size_t out_size) {
    size_t used = 0u;
    if (!encoded || !encoded[0] || !out || out_size == 0u) return false;
    for (const char *p = encoded; *p != '\0'; p++) {
        unsigned char c = (unsigned char)*p;
        if (c == '%') {
            unsigned hi = 0u, lo = 0u;
            if (!test_hex_value(p[1], &hi) || !test_hex_value(p[2], &lo)) return false;
            c = (unsigned char)((hi << 4) | lo);
            p += 2;
        }
        if (c == 0u || c == '/' || c == '\\' || used + 1u >= out_size) return false;
        out[used++] = (char)c;
    }
    out[used] = '\0';
    return strcmp(out, ".") != 0 && strcmp(out, "..") != 0 && strstr(out, "..") == NULL;
}

/* NK_UI_TEST_COVER_ART_STALL: a server that takes the request and never answers (#5665). Only the
   request's own cancel ends the wait before the 45 seconds WinHTTP would take, seen as the native
   transport sees it, between two calls on the request's handle. */
static bool player_cover_art_test_stall(const PackageHttpOptions *options) {
    int handle = 0;
    PackageHttpCallSlot slot = {&handle, NULL, false};
    PackageHttpCancel *cancel = options ? options->cancel : NULL;
    const uint64_t gives_up = SDL_GetTicks() + 45000u;
    while (SDL_GetTicks() < gives_up) {
        if (!package_http_call_begin(cancel, &slot) || !package_http_call_end(cancel, &slot)) {
            printf("[PLAYER_UI_TEST] cover_art_stall=canceled\n");
            fflush(stdout);
            return false;
        }
        SDL_Delay(10);
    }
    printf("[PLAYER_UI_TEST] cover_art_stall=timed_out\n");
    fflush(stdout);
    return false;
}

static bool player_cover_art_test_open(void *context, const char *url, const char *allowed_hosts,
                                       PackageHttpResponse *out) {
    static const char kPrefix[] = NK_COVER_ART_BOXARTS_URL_PREFIX;
    const char *dir = getenv("NK_UI_TEST_COVER_ART_DIR");
    char decoded_name[512];
    char path[NK_MAX_PATH];
    if (!url || strncmp(url, kPrefix, sizeof(kPrefix) - 1u) != 0) return false;
    if (!allowed_hosts || strcmp(allowed_hosts, NK_COVER_ART_HOST) != 0) return false;
    if (player_ui_test_cover_art_no_client()) {
        out->refused = PACKAGE_HTTP_REFUSED_NO_CLIENT;
        return false;
    }
    printf("[PLAYER_UI_TEST] cover_art_request=%s\n", url);
    fflush(stdout);
    if (getenv("NK_UI_TEST_HTTP_PORT"))
        return package_http_test_loopback(context, url, allowed_hosts, NULL, NULL, NULL, 0, out);
    if (getenv("NK_UI_TEST_COVER_ART_STALL")) return player_cover_art_test_stall(context);
    if (!dir || !dir[0]) return false;
    if (!player_cover_art_test_decode_name(url + (sizeof(kPrefix) - 1u),
                                           decoded_name, sizeof(decoded_name))) {
        return false;
    }
    if (snprintf(path, sizeof(path), "%s%c%s", dir, nk_platform_path_separator(),
                 decoded_name) >= (int)sizeof(path)) {
        return false;
    }
    /* A folder is a server that answers: a name it does not have is a 404. No folder is no
       connection, and so is a picture named "<name>.down" there. */
    if (nk_platform_dir_exists(dir) && !nk_platform_file_exists(path)) {
        char down[NK_MAX_PATH + 8];
        snprintf(down, sizeof(down), "%s.down", path);
        if (!nk_platform_file_exists(down)) out->http_status = 404;
        return false;
    }
    return player_ui_test_file_response(path, url, out);
}

PackageHttpOpen player_ui_test_cover_art_transport(void) {
    return player_cover_art_test_open;
}

/* NK_UI_TEST_COVER_ART_NO_CLIENT: a Linux device with no libcurl the player can use (#5663). The
   build has its transport, which refuses every request with nothing sent. */
bool player_ui_test_cover_art_no_client(void) {
    return getenv("NK_UI_TEST_COVER_ART_NO_CLIENT") != NULL;
}

/* NK_UI_TEST_COVER_ART_NO_TRANSPORT: the player starts as a build with no HTTPS transport does
   (#5663), on any host. A request it still made would print cover_art_request above. */
bool player_ui_test_cover_art_no_transport(void) {
    return getenv("NK_UI_TEST_COVER_ART_NO_TRANSPORT") != NULL;
}

/* Steam artwork (#2810): a search is answered by search.json, a list by <kind>.json (grids,
   heroes, logos, icons) and a picture by the file its address ends in, all in
   NK_UI_TEST_STEAM_ART_DIR. Each request prints its address, its host and whether it carried a
   key, never the key. */
static bool player_steam_art_test_get(void *context, const char *url, const char *allowed_host,
                                      const char *key, PackageHttpResponse *out) {
    static const char k_api[] = NK_STEAM_ART_API_URL_PREFIX;
    const char *dir = getenv("NK_UI_TEST_STEAM_ART_DIR");
    char name[96];
    char path[NK_MAX_PATH];
    const char *from;
    size_t length;
    (void)context;
    if (!url || !allowed_host) return false;
    printf("[PLAYER_UI_TEST] steam_art_request=%s allow=%s key=%d\n", url, allowed_host,
           key != NULL ? 1 : 0);
    fflush(stdout);
    if (!dir || !dir[0]) return false;
    if (strncmp(url, k_api, sizeof(k_api) - 1u) == 0) {
        from = url + sizeof(k_api) - 1u;
        length = strcspn(from, "/");
        if (snprintf(name, sizeof(name), "%.*s.json", (int)length, from) >= (int)sizeof(name)) {
            return false;
        }
    } else {
        from = strrchr(url, '/');
        if (!from || from[1] == '.' || snprintf(name, sizeof(name), "%s", from + 1) >=
                                           (int)sizeof(name)) return false;
    }
    if (snprintf(path, sizeof(path), "%s%c%s", dir, nk_platform_path_separator(), name) >=
            (int)sizeof(path) ||
        !player_ui_test_file_response(path, url, out)) return false;
    out->http_status = 200;
    return true;
}

NkSteamArtGet player_ui_test_steam_art_get(void) {
    return player_steam_art_test_get;
}

static const char *steam_art_test_store(void) {
    const char *path = getenv("NK_UI_TEST_STEAM_ART_STORE");
    return path && path[0] ? path : NULL;
}

bool player_ui_test_steam_art_store_available(void) {
    return steam_art_test_store() != NULL;
}

bool player_ui_test_steam_art_store_read(char *key, size_t key_size) {
    const char *path = steam_art_test_store();
    FILE *file = path ? nk_fopen_utf8(path, "rb") : NULL;
    size_t length;
    if (!file) return false;
    length = key && key_size ? fread(key, 1u, key_size, file) : 0u;
    fclose(file);
    if (length == 0u || length >= key_size) return false;
    key[length] = '\0';
    return true;
}

/* NK_UI_TEST_STEAM_ART_STORE_REFUSES=1: a store that gives its key back but takes no new one. */
bool player_ui_test_steam_art_store_write(const char *key) {
    const char *path = steam_art_test_store();
    const char *refuses = getenv("NK_UI_TEST_STEAM_ART_STORE_REFUSES");
    FILE *file;
    bool ok;
    if (!path || !key || !key[0] || (refuses && refuses[0] == '1')) return false;
    file = nk_fopen_utf8(path, "wb");
    if (!file) return false;
    ok = fwrite(key, 1u, strlen(key), file) == strlen(key);
    return fclose(file) == 0 && ok;
}

bool player_ui_test_steam_art_store_delete(void) {
    const char *path = steam_art_test_store();
    return path && nk_remove_utf8(path) == 0;
}

/* NK_UI_TEST_ONLINE_ROWS_ALL: Settings > Online and developer lays out the rows a Windows build
   offers, Discord status and Achievements both available, on any host. Only the page's model
   says so: nothing connects and no credential is read. */
bool player_ui_test_online_rows_all(void);
bool player_ui_test_online_rows_all(void) {
    return getenv("NK_UI_TEST_ONLINE_ROWS_ALL") != NULL;
}

/* The Online play list (#1139): NK_UI_TEST_ADHOC_LIST names the file served for PPSSPP's list
   URL. Without it the download fails, as one that cannot reach the server; nothing goes online. */
static bool player_adhoc_list_test_open(void *context, const char *url, const char *allowed_hosts,
                                        PackageHttpResponse *out) {
    const char *path = getenv("NK_UI_TEST_ADHOC_LIST");
    (void)context;
    if (!url || strcmp(url, NK_ADHOC_LIST_URL) != 0) return false;
    if (!allowed_hosts || strcmp(allowed_hosts, NK_ADHOC_LIST_HOST) != 0) return false;
    printf("[PLAYER_UI_TEST] adhoc_list_request=%s\n", url);
    fflush(stdout);
    if (getenv("NK_UI_TEST_HTTP_PORT")) {
        const PackageHttpOptions options = {NK_ADHOC_LIST_USER_AGENT, NULL};
        return package_http_test_loopback(&options, url, allowed_hosts, NULL, NULL, NULL, 0, out);
    }
    if (!path || !path[0]) return false;
    return player_ui_test_file_response(path, url, out);
}

PackageHttpOpen player_ui_test_adhoc_list_transport(void) {
    return player_adhoc_list_test_open;
}

/* NK_UI_TEST_ADHOC_STATUS_READ_MS: a server that takes this long for each 16 bytes. The close says
   how much of the file was read, so a test sees whether the player ended the request. */
static bool player_adhoc_status_test_read(void *context, unsigned char *buffer, size_t capacity,
                                          size_t *bytes_read) {
    const char *slow = getenv("NK_UI_TEST_ADHOC_STATUS_READ_MS");
    if (slow) {
        SDL_Delay((Uint32)strtoul(slow, NULL, 10));
        if (capacity > 16u) capacity = 16u;
    }
    return player_update_test_read(context, buffer, capacity, bytes_read);
}

static void player_adhoc_status_test_close(void *context) {
    PlayerUpdateTestResponse *response = (PlayerUpdateTestResponse *)context;
    printf("[PLAYER_UI_TEST] adhoc_status_closed whole=%d\n", feof(response->file) ? 1 : 0);
    fflush(stdout);
    player_update_test_close(context);
}

/* The servers' player counts (#5842): NK_UI_TEST_ADHOC_STATUS_DIR holds one made-up status file per
   host, named as the host. A host without one does not answer; nothing goes online. */
static bool player_adhoc_status_test_open(void *context, const char *url, const char *allowed_hosts,
                                          PackageHttpResponse *out) {
    const char *dir = getenv("NK_UI_TEST_ADHOC_STATUS_DIR");
    char path[NK_MAX_PATH];
    (void)context;
    printf("[PLAYER_UI_TEST] adhoc_status_request=%s\n", url ? url : "(none)");
    fflush(stdout);
    if (!package_builder_url_allowed(url, allowed_hosts) || !dir || !dir[0]) return false;
    if (snprintf(path, sizeof(path), "%s/%s", dir, allowed_hosts) >= (int)sizeof(path) ||
        !nk_platform_file_exists(path) || !player_ui_test_file_response(path, url, out)) {
        return false;
    }
    out->read = player_adhoc_status_test_read;
    out->close = player_adhoc_status_test_close;
    return true;
}

PackageHttpOpen player_ui_test_adhoc_status_transport(void) {
    return player_adhoc_status_test_open;
}

/* NK_UI_TEST_ADHOC_LIST_NO_TRANSPORT: the player starts as a build with no HTTPS transport does
   (#4954), on any host. A request it still made would print adhoc_list_request above. */
bool player_ui_test_adhoc_list_no_transport(void) {
    return getenv("NK_UI_TEST_ADHOC_LIST_NO_TRANSPORT") != NULL;
}

/* Holds only the fake answer until the page was really left (1) or opened again (2). */
static bool player_cheat_db_test_wait(int background) {
    const uint64_t expired = SDL_GetTicks() + 10000u;
    while (SDL_GetAtomicInt(&s_ui_test_cheat_db_background) < background) {
        if (SDL_GetTicks() >= expired) return false;
        SDL_Delay(1u);
    }
    return true;
}

/* Every request from the regression build arrives here, even without a fixture.
   NK_UI_TEST_CHEAT_DB_LIST_WAIT=left or =back holds the list's answer until the page was left,
   or until it was left and opened again. */
static bool player_cheat_db_test_open(void *context, const char *url, const char *allowed_host,
                                     PackageHttpResponse *out) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    const char *user_agent = options && options->user_agent ? options->user_agent : "(none)";
    const char *database_url = getenv("NK_UI_TEST_CHEAT_DB_URL");
    const char *path = NULL;
    printf("[PLAYER_UI_TEST] cheat_db_get url=%s allow=%s user_agent=%s\n",
           url ? url : "(none)", allowed_host ? allowed_host : "(none)", user_agent);
    fflush(stdout);
    if (!url || !allowed_host || strcmp(allowed_host, NK_CHEAT_DB_HOST) != 0 ||
        strcmp(user_agent, NK_CHEAT_DB_USER_AGENT) != 0) return false;
    if (getenv("NK_UI_TEST_HTTP_PORT"))
        return package_http_test_loopback(options, url, allowed_host, NULL, NULL, NULL, 0, out);
    if (strcmp(url, NK_CHEAT_DB_SOURCES_URL) == 0) {
        const char *wait = getenv("NK_UI_TEST_CHEAT_DB_LIST_WAIT");
        if (wait && !player_cheat_db_test_wait(strcmp(wait, "back") == 0 ? 2 : 1)) return false;
        path = getenv("NK_UI_TEST_CHEAT_DB_LIST");
    } else if (database_url && strcmp(url, database_url) == 0) {
        /* NK_UI_TEST_CHEAT_DB_WAIT_FOR_BACK=1 holds the file until the page was left, 2 until it
           was left and opened again. */
        const char *wait = getenv("NK_UI_TEST_CHEAT_DB_WAIT_FOR_BACK");
        if (wait && !player_cheat_db_test_wait(atoi(wait))) return false;
        path = getenv("NK_UI_TEST_CHEAT_DB_FILE");
    }
    return path && path[0] && player_ui_test_file_response(path, url, out);
}

/* "Check online features" (#4759) opens its one plain-TCP connection only to this PC: a test's
   own relay on 127.0.0.1. Any other server is reported and refused. */
bool player_ui_test_relay_check_allowed(const char *host, unsigned lobby_port) {
    const bool allowed = host && strcmp(host, "127.0.0.1") == 0;
    printf("[PLAYER_UI_TEST] relay_check host=%s port=%u allowed=%d\n", host ? host : "(none)",
           lobby_port, allowed ? 1 : 0);
    fflush(stdout);
    return allowed;
}

uint32_t player_ui_test_online_check_limit_ms(uint32_t limit_ms) {
    uint64_t value = 0;
    return player_ui_test_parse_positive_u64(getenv("NK_UI_TEST_ONLINE_CHECK_LIMIT_MS"), &value) &&
                   value < limit_ms ? (uint32_t)value : limit_ms;
}

PackageHttpOpen player_ui_test_cheat_db_transport(void) {
    return player_cheat_db_test_open;
}

/* Every news request in a regression build stays in this file-backed transport.
   NK_UI_TEST_NEWS_ANSWERS=n answers only the first n requests, so a later Refresh fails as an
   unreachable host does (#5061). NK_UI_TEST_NEWS_DELAY_MS answers each only after that long, so
   the card is drawn while it loads (#5914). */
static SDL_AtomicInt s_ui_test_news_requests;

static bool player_news_test_open(void *context, const char *url, const char *allowed_host,
                                  PackageHttpResponse *out) {
    const PackageHttpOptions *options = (const PackageHttpOptions *)context;
    const char *user_agent = options && options->user_agent ? options->user_agent : "(none)";
    const char *path = getenv("NK_UI_TEST_NEWS_FILE");
    const char *answers = getenv("NK_UI_TEST_NEWS_ANSWERS");
    const char *delay = getenv("NK_UI_TEST_NEWS_DELAY_MS");
    const int request = SDL_AtomicIncRef(&s_ui_test_news_requests);
    uint64_t limit = 0;
    uint64_t delay_ms = 0;
    printf("[PLAYER_UI_TEST] news_get url=%s allow=%s user_agent=%s\n",
           url ? url : "(none)", allowed_host ? allowed_host : "(none)", user_agent);
    fflush(stdout);
    if (delay && player_ui_test_parse_positive_u64(delay, &delay_ms) && delay_ms <= 60000u) {
        SDL_Delay((Uint32)delay_ms);
    }
    if (!url || strcmp(url, NK_NEWS_URL) != 0 || !allowed_host ||
        strcmp(allowed_host, NK_NEWS_HOST) != 0 ||
        strcmp(user_agent, NK_NEWS_USER_AGENT) != 0 ||
        (answers && answers[0] &&
         (!player_ui_test_parse_positive_u64(answers, &limit) || (uint64_t)request >= limit)) ||
        !path || !path[0] || !player_ui_test_file_response(path, url, out)) {
        return false;
    }
    out->http_status = 200;
    return true;
}

PackageHttpOpen player_ui_test_news_transport(void) {
    return player_news_test_open;
}

/* RetroAchievements in a UI regression run (#4760). The player's own leg
   (player_ach_http_thread_main) sends every request here. Without NK_UI_TEST_HTTP_PORT a POST is
   answered by NK_UI_TEST_ACH_DIR/<r>.json, r being the request's name in its "r" field, a GET by
   the file named as the URL's last part. Each request prints one line: its method, the URL
   without its query, the allowed host, the content type, the user agent and the names of its
   form fields, never their values, so no password or token is printed.
   NK_UI_TEST_ACH_FINAL_URL stands for an answer from another address, as a transport reports
   one it was redirected to. */
static bool ui_test_ach_name_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_';
}

/* text[0..length) as the answer's file name when it is one: name characters and dots, not
   starting with a dot, so it stays inside the folder. */
static bool ui_test_ach_file_name(const char *text, size_t length, bool dots, char *out,
                                  size_t out_size) {
    bool ok = length > 0u && length < out_size && text[0] != '.';
    for (size_t i = 0u; ok && i < length; i++)
        ok = ui_test_ach_name_char(text[i]) || (dots && text[i] == '.');
    if (ok) {
        memcpy(out, text, length);
        out[length] = '\0';
    }
    return ok;
}

static bool player_ach_test_request(void *options, const char *url, const char *allowed_hosts,
                                    const char *method, const char *content_type,
                                    const void *body, size_t body_size,
                                    PackageHttpResponse *out) {
    const PackageHttpOptions *http = (const PackageHttpOptions *)options;
    const char *user_agent = http && http->user_agent ? http->user_agent : "(none)";
    const char *dir = getenv("NK_UI_TEST_ACH_DIR");
    const char *final_url = getenv("NK_UI_TEST_ACH_FINAL_URL");
    const char *form = (const char *)body;
    const bool post = method && strcmp(method, "POST") == 0;
    char fields[256] = "";
    size_t fields_length = 0u;
    char name[96] = "";
    char path[NK_MAX_PATH];
    if (!url || !out) return false;
    memset(out, 0, sizeof(*out));
    const size_t url_length = strcspn(url, "?");
    for (size_t at = 0u; post && form && at < body_size;) {
        const size_t key = at;
        while (at < body_size && form[at] != '=' && form[at] != '&') at++;
        const size_t key_length = at - key;
        if (at < body_size && form[at] == '=') at++;
        const size_t value = at;
        while (at < body_size && form[at] != '&') at++;
        const size_t value_length = at - value;
        if (at < body_size) at++;
        /* Only a name is printed: anything else in a key's place is shown as "?". */
        char shown[32];
        if (!ui_test_ach_file_name(form + key, key_length, false, shown, sizeof shown))
            snprintf(shown, sizeof shown, "?");
        const size_t shown_length = strlen(shown);
        if (fields_length + shown_length + 2u < sizeof fields) {
            if (fields_length) fields[fields_length++] = ',';
            memcpy(fields + fields_length, shown, shown_length + 1u);
            fields_length += shown_length;
        }
        if (key_length == 1u && form[key] == 'r')
            (void)ui_test_ach_file_name(form + value, value_length, false, name, sizeof name);
    }
    if (!post) {
        const char *leaf = url + url_length;
        while (leaf > url && leaf[-1] != '/') leaf--;
        (void)ui_test_ach_file_name(leaf, (size_t)(url + url_length - leaf), true, name,
                                    sizeof name);
    }
    printf("[PLAYER_UI_TEST] ach_request method=%s url=%.*s allow=%s content_type=%s "
           "user_agent=%s fields=%s\n", method ? method : "(none)", (int)url_length, url,
           allowed_hosts ? allowed_hosts : "(none)", content_type ? content_type : "(none)",
           user_agent, fields[0] ? fields : "(none)");
    fflush(stdout);
    static SDL_AtomicInt posts;
    const char *hold = getenv("NK_UI_TEST_ACH_HOLD_FOR_FORM");
    if (post && hold != NULL && SDL_AddAtomicInt(&posts, 1) + 1 == atoi(hold)) {
        /* NK_UI_TEST_ACH_HOLD_FOR_FORM=n holds only the n-th POST's fake answer, until the sign-in
           form was really shown and left n times. */
        const uint64_t expired = SDL_GetTicks() + 60000u;
        while (SDL_GetAtomicInt(&s_ui_test_ach_form) < 2 * atoi(hold)) {
            if (SDL_GetTicks() >= expired) return false;
            SDL_Delay(1u);
        }
    }
    if (!dir || !dir[0] || !name[0]) return false;
    if (getenv("NK_UI_TEST_HTTP_PORT")) {
        if (!package_http_test_loopback(options, url, allowed_hosts, method, content_type,
                                        body, body_size, out)) return false;
        if (!post && final_url && final_url[0]) out->final_url = final_url;
        return true;
    }
    const int written = snprintf(path, sizeof(path), "%s%c%s%s", dir,
                                 nk_platform_path_separator(), name, post ? ".json" : "");
    if (written <= 0 || (size_t)written >= sizeof(path) ||
        !player_ui_test_file_response(path, url, out)) return false;
    if (final_url && final_url[0]) {
        PlayerUpdateTestResponse *response = (PlayerUpdateTestResponse *)out->context;
        snprintf(response->final_url, sizeof(response->final_url), "%s", final_url);
    }
    out->http_status = 200;
    return true;
}

PlayerUiTestHttpRequest player_ui_test_achievements_transport(void) {
    return player_ach_test_request;
}

bool player_ui_test_achievements_from_files(void) {
    const char *dir = getenv("NK_UI_TEST_ACH_DIR");
    return dir && dir[0];
}

/* The run's own credential store: the account name and token one sign-in brought, or the made-up
   token NK_UI_TEST_ACH_STORED_TOKEN names, as an earlier session left it, in memory only, wiped
   by a delete. It prints whether each call worked and the token's length, never
   the token. */
static char s_ui_test_ach_username[256];
static char s_ui_test_ach_token[1024];
static bool s_ui_test_ach_stored;

bool player_ui_test_credential_read(char *username, size_t username_size, char *token,
                                    size_t token_size) {
    static bool seeded;
    const char *stored = getenv("NK_UI_TEST_ACH_STORED_TOKEN");
    if (!seeded && stored && stored[0]) {
        snprintf(s_ui_test_ach_username, sizeof(s_ui_test_ach_username), "player_one");
        snprintf(s_ui_test_ach_token, sizeof(s_ui_test_ach_token), "%s", stored);
        s_ui_test_ach_stored = true;
    }
    seeded = true;
    const size_t username_length = strlen(s_ui_test_ach_username);
    const size_t token_length = strlen(s_ui_test_ach_token);
    const bool ok = s_ui_test_ach_stored && username && token &&
                    username_length < username_size && token_length < token_size;
    if (ok) {
        memcpy(username, s_ui_test_ach_username, username_length + 1u);
        memcpy(token, s_ui_test_ach_token, token_length + 1u);
    }
    printf("[PLAYER_UI_TEST] ach_credential read=%d\n", ok ? 1 : 0);
    fflush(stdout);
    return ok;
}

bool player_ui_test_credential_write(const char *username, const char *token) {
    const bool ok = username && token && strlen(username) < sizeof(s_ui_test_ach_username) &&
                    strlen(token) < sizeof(s_ui_test_ach_token);
    if (ok) {
        snprintf(s_ui_test_ach_username, sizeof(s_ui_test_ach_username), "%s", username);
        snprintf(s_ui_test_ach_token, sizeof(s_ui_test_ach_token), "%s", token);
        s_ui_test_ach_stored = true;
    }
    printf("[PLAYER_UI_TEST] ach_credential write=%d token_bytes=%u\n", ok ? 1 : 0,
           ok ? (unsigned)strlen(token) : 0u);
    fflush(stdout);
    return ok;
}

bool player_ui_test_credential_delete(void) {
    nk_secure_zero(s_ui_test_ach_username, sizeof(s_ui_test_ach_username));
    nk_secure_zero(s_ui_test_ach_token, sizeof(s_ui_test_ach_token));
    s_ui_test_ach_stored = false;
    printf("[PLAYER_UI_TEST] ach_credential delete=1\n");
    fflush(stdout);
    return true;
}

/* One key file of NK_UI_TEST_UPDATE_DIR, read whole. False when it is absent or
   does not fit. */
static bool player_ui_test_read_key_file(const char *dir, const char *name, char *text,
                                         size_t text_size, size_t *length) {
    char path[NK_MAX_PATH];
    FILE *file;
    if (snprintf(path, sizeof(path), "%s%c%s", dir, nk_platform_path_separator(), name) >=
        (int)sizeof(path)) {
        return false;
    }
    file = nk_fopen_utf8(path, "rb");
    if (!file) return false;
    *length = fread(text, 1, text_size, file);
    fclose(file);
    return *length < text_size;
}

/* The keys update signatures are checked with: TEST-ONLY keys from
   NK_UI_TEST_UPDATE_DIR's update_signing_key.pub and update_signing_key_pq.pub when
   the test wrote the first, so its synthetic releases can be signed. A missing or
   unreadable second file then fails closed like a missing built-in key. Without the
   first file *handled stays false and the caller uses the built-in keys. */
bool player_ui_test_update_signing_keys(NkUpdateSigningKeys *out, bool *handled) {
    const char *dir = getenv("NK_UI_TEST_UPDATE_DIR");
    char text[512];
    size_t length = 0;
    *handled = false;
    memset(out, 0, sizeof(*out));
    if (!dir || !player_ui_test_read_key_file(dir, "update_signing_key.pub", text,
                                              sizeof(text), &length)) {
        return false;
    }
    *handled = true;
    if (!nk_minisign_parse_key(text, length, &out->classic) ||
        !player_ui_test_read_key_file(dir, "update_signing_key_pq.pub", text, sizeof(text),
                                      &length) ||
        !nk_minisign2_parse_key(text, length, &out->pq)) {
        memset(out, 0, sizeof(*out));
        return false;
    }
    return true;
}

#endif /* NK_PLAYER_UI_REGRESSION_TEST */
