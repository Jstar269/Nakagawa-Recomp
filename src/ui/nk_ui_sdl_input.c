/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* SDL3 edge of the input model: SDL_Event in, NkUiEvent out.

   The core of nk_ui stays SDL-free, so SDL is only included here and only when the
   build defines NK_UI_WITH_SDL3. Every other build gets inert stubs, which keeps
   native-core-tests free of SDL on hosted Linux. The mapping itself lives in
   nk_ui_input.c; this file only reads SDL fields. */

#include "nk_ui_input.h"

#include <math.h>
#include <string.h>

#ifdef NK_UI_WITH_SDL3
#include <SDL3/SDL.h>
#endif

#if defined(NK_UI_WITH_SDL3) && defined(NK_UI_WITH_SDL)
#include "nk_input_profile.h"
#include "nk_platform.h"
#include "nk_ui_text.h"

static NkPadIdentity pad_identity(SDL_Gamepad *gamepad) {
    return (NkPadIdentity){SDL_GetGamepadID(gamepad), SDL_GetGamepadName(gamepad),
                           SDL_GetGamepadVendor(gamepad), SDL_GetGamepadProduct(gamepad)};
}

void nk_ui_sdl_pad_name(SDL_Gamepad *gamepad, NkUiPadAllowed allowed,
                        bool *retry, char *out, size_t size) {
    NkPadIdentity pad = pad_identity(gamepad);
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    NkPadIdentity *peers = ids && count > 0 ? SDL_calloc((size_t)count, sizeof(*peers)) : NULL;
    size_t used = 0, pads = 0;
    bool present = false;
    for (int i = 0; ids && i < count; ++i) {
        if (allowed && !allowed(ids[i])) continue;
        ++pads;
        if (ids[i] == pad.id) {
            present = true;
            continue;
        }
        SDL_Gamepad *peer = SDL_GetGamepadFromID(ids[i]);
        if (!peers) continue;
        if (peer) {
            peers[used++] = pad_identity(peer);
        } else if (!retry) {
            /* A connection can be logged before its peer opens at startup. */
            peers[used++] = (NkPadIdentity){ids[i], SDL_GetGamepadNameForID(ids[i]),
                                            SDL_GetGamepadVendorForID(ids[i]),
                                            SDL_GetGamepadProductForID(ids[i])};
        }
    }
#ifndef NK_PLAYER_UI_REGRESSION_TEST
    if (nk_platform_host_kind() != NK_HOST_WINDOWS) retry = NULL;
#endif
    if (retry && nk_pad_needs_model(pad.name, pad.vendor, pad.product)) {
        *retry = !ids;
        if (present && pads == 1) {
            uint16_t vendors[8], products[8];
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            /* The virtual XInput pad in player_ui_test.c takes two polls to appear. */
            static unsigned polls;
            size_t listed = ++polls > 2;
            vendors[0] = 0x045e;
            products[0] = 0x0b00;
#else
            size_t listed = nk_platform_controller_ids(vendors, products,
                                                       sizeof(vendors) / sizeof(*vendors));
#endif
            pad.product = nk_pad_listed_product(pad.vendor, pad.product, vendors, products, listed, pads);
            *retry = nk_pad_needs_model(pad.name, pad.vendor, pad.product);
        }
    }
    nk_pad_display_name(pad, peers, used, NK_UI_STR(ADAPTER_CONTROLLER_FALLBACK), out, size);
    SDL_free(peers);
    SDL_free(ids);
}
#endif

bool nk_ui_sdl_input_available(void) {
#ifdef NK_UI_WITH_SDL3
    return true;
#else
    return false;
#endif
}

void nk_ui_sdl_input_init(NkUiSdlInput *state) {
    if (state == NULL) {
        return;
    }
    memset(state, 0, sizeof(*state));
    nk_ui_input_init(&state->input);
    state->event_scale = 1.0f;
}

void nk_ui_sdl_input_set_event_scale(NkUiSdlInput *state, float scale) {
    if (state != NULL) {
        state->event_scale = isfinite(scale) && scale > 0.0f ? scale : 1.0f;
    }
}

void nk_ui_sdl_input_set_event_origin(NkUiSdlInput *state, float x, float y) {
    if (state != NULL) {
        state->event_origin_x = isfinite(x) ? x : 0.0f;
        state->event_origin_y = isfinite(y) ? y : 0.0f;
    }
}

#ifndef NK_UI_WITH_SDL3

NkUiButtonLabel nk_ui_sdl_button_label(int sdl_gamepad_button_label) {
    (void)sdl_gamepad_button_label;
    return NK_UI_LABEL_UNKNOWN;
}

int nk_ui_sdl_input_face(const NkUiSdlInput *state, uint32_t which, int sdl_button) {
    (void)state;
    (void)which;
    return sdl_button;
}

bool nk_ui_sdl_input_confirm_east(const NkUiSdlInput *state) {
    return state != NULL && state->input.confirm_east;
}

size_t nk_ui_sdl_input_translate(NkUiSdlInput *state, const union SDL_Event *event,
                                 double now_s, NkUiEvent *out, size_t cap) {
    (void)state;
    (void)event;
    (void)now_s;
    (void)out;
    (void)cap;
    return 0u;
}

size_t nk_ui_sdl_input_host_press(NkUiSdlInput *state, const union SDL_Event *event,
                                  NkUiEvent *out, size_t cap) {
    (void)state;
    (void)event;
    (void)out;
    (void)cap;
    return 0u;
}

#else

/* A window-event position in logical UI pixels: from the UI's origin, then scaled. */
static inline float nk_ui_sdl_x(const NkUiSdlInput *state, float x) {
    return (x - state->event_origin_x) * state->event_scale;
}

static inline float nk_ui_sdl_y(const NkUiSdlInput *state, float y) {
    return (y - state->event_origin_y) * state->event_scale;
}

NkUiButtonLabel nk_ui_sdl_button_label(int label) {
    switch (label) {
    case SDL_GAMEPAD_BUTTON_LABEL_A: return NK_UI_LABEL_A;
    case SDL_GAMEPAD_BUTTON_LABEL_B: return NK_UI_LABEL_B;
    case SDL_GAMEPAD_BUTTON_LABEL_X: return NK_UI_LABEL_X;
    case SDL_GAMEPAD_BUTTON_LABEL_Y: return NK_UI_LABEL_Y;
    case SDL_GAMEPAD_BUTTON_LABEL_CROSS: return NK_UI_LABEL_CROSS;
    case SDL_GAMEPAD_BUTTON_LABEL_CIRCLE: return NK_UI_LABEL_CIRCLE;
    case SDL_GAMEPAD_BUTTON_LABEL_SQUARE: return NK_UI_LABEL_SQUARE;
    case SDL_GAMEPAD_BUTTON_LABEL_TRIANGLE: return NK_UI_LABEL_TRIANGLE;
    default: return NK_UI_LABEL_UNKNOWN;
    }
}

/* A remote is an open pad with neither a stick nor a hat, as nk_pad_is_controller
   (src/core/nk_input_profile.h) tells it from a controller: its OK key is SOUTH. */
static bool nk_ui_sdl_is_remote(SDL_JoystickID id) {
    SDL_Gamepad *pad = id != 0u ? SDL_GetGamepadFromID(id) : NULL;
    SDL_Joystick *joy = pad != NULL ? SDL_GetGamepadJoystick(pad) : NULL;
    return joy != NULL && SDL_GetNumJoystickAxes(joy) < 2 && SDL_GetNumJoystickHats(joy) < 1;
}

bool nk_ui_sdl_input_confirm_east(const NkUiSdlInput *state) {
    return state != NULL && state->input.confirm_east &&
           !nk_ui_sdl_is_remote((SDL_JoystickID)nk_ui_input_last_device(&state->input));
}

int nk_ui_sdl_input_face(const NkUiSdlInput *state, uint32_t which, int sdl_button) {
    if (state != NULL && state->input.confirm_east && !nk_ui_sdl_is_remote(which)) {
        if (sdl_button == SDL_GAMEPAD_BUTTON_SOUTH) return SDL_GAMEPAD_BUTTON_EAST;
        if (sdl_button == SDL_GAMEPAD_BUTTON_EAST) return SDL_GAMEPAD_BUTTON_SOUTH;
    }
    return sdl_button;
}

/* The family comes from the label printed on the south button, never from the pad name. */
static NkUiPadFamily nk_ui_sdl_family(SDL_JoystickID id) {
    SDL_Gamepad *pad = SDL_GetGamepadFromID(id);
    if (pad == NULL) {
        return NK_UI_PAD_NEUTRAL;
    }
    return nk_ui_pad_family_for_south_label(
        nk_ui_sdl_button_label((int)SDL_GetGamepadButtonLabel(pad, SDL_GAMEPAD_BUTTON_SOUTH)));
}

static float nk_ui_sdl_axis(Sint16 value) {
    float v = (float)value / 32767.0f;
    return v < -1.0f ? -1.0f : (v > 1.0f ? 1.0f : v);
}

/* A trigger is a button that engages past NK_UI_STICK_ENGAGE and lets go
   below NK_UI_STICK_RELEASE, so a resting or half-held trigger does not
   flicker between pages. */
static size_t nk_ui_sdl_trigger(NkUiSdlInput *state, const SDL_GamepadAxisEvent *axis,
                                double now_s, NkUiEvent *out, size_t cap) {
    int side = axis->axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? 0 : 1;
    float value = nk_ui_sdl_axis(axis->value);
    bool down;
    if (state->trigger_down[side] && (int)axis->which != state->trigger_device[side]) {
        return 0u; /* another pad holds this trigger; a resting pad cannot release it */
    }
    down = state->trigger_down[side] ? value >= NK_UI_STICK_RELEASE
                                     : value > NK_UI_STICK_ENGAGE;
    if (down == state->trigger_down[side]) {
        return 0u;
    }
    state->trigger_down[side] = down;
    state->trigger_device[side] = (int)axis->which;
    return nk_ui_input_button(&state->input,
                              side == 0 ? NK_UI_BTN_PAGE_PREV : NK_UI_BTN_PAGE_NEXT, down,
                              (int)axis->which, nk_ui_sdl_family(axis->which), now_s,
                              out, cap);
}

static size_t nk_ui_sdl_key(NkUiSdlInput *state, const SDL_KeyboardEvent *key, double now_s,
                            NkUiEvent *out, size_t cap) {
    NkUiInput *in = &state->input;
    bool down = key->down;
    size_t n = 0u;
    NkUiInputButton button;
    if (key->repeat) {
        return 0u; /* repeat timing belongs to nk_ui_input_poll */
    }
    /* The system's Back (Android's back button or gesture) is SDL_SCANCODE_AC_BACK, also
       when the host has already renamed its key Esc for its own routes. */
    if (key->key == SDLK_AC_BACK || key->scancode == SDL_SCANCODE_AC_BACK) {
        return nk_ui_input_system_back(in, down, now_s, out, cap);
    }
    if ((key->mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) != 0 && down) {
        return 0u; /* Alt+Enter and friends stay with the host */
    }
    switch (key->key) {
    case SDLK_UP: button = NK_UI_BTN_UP; break;
    case SDLK_DOWN: button = NK_UI_BTN_DOWN; break;
    case SDLK_LEFT: button = NK_UI_BTN_LEFT; break;
    case SDLK_RIGHT: button = NK_UI_BTN_RIGHT; break;
    case SDLK_RETURN:
    case SDLK_KP_ENTER: button = NK_UI_BTN_CONFIRM; break;
    case SDLK_ESCAPE:
    case SDLK_BACKSPACE: button = NK_UI_BTN_BACK; break;
    case SDLK_SPACE: button = NK_UI_BTN_OPTIONS; break;
    case SDLK_D: button = NK_UI_BTN_DETAILS; break;
    case SDLK_Q: button = NK_UI_BTN_TAB_PREV; break;
    case SDLK_E: button = NK_UI_BTN_TAB_NEXT; break;
    case SDLK_F1: button = NK_UI_BTN_MENU; break;
    case SDLK_PAGEUP: button = NK_UI_BTN_PAGE_PREV; break;
    case SDLK_PAGEDOWN: button = NK_UI_BTN_PAGE_NEXT; break;
    case SDLK_HOME: button = NK_UI_BTN_FIRST; break;
    case SDLK_END: button = NK_UI_BTN_LAST; break;
    case SDLK_TAB:
        if (!down) {
            /* Release both so a Shift taken off before Tab cannot leave one stuck down. */
            n += nk_ui_input_button(in, NK_UI_BTN_CYCLE_NEXT, false,
                                    NK_UI_DEVICE_KEYBOARD_MOUSE, NK_UI_PAD_KEYBOARD, now_s,
                                    out + n, cap - n);
            n += nk_ui_input_button(in, NK_UI_BTN_CYCLE_PREV, false,
                                    NK_UI_DEVICE_KEYBOARD_MOUSE, NK_UI_PAD_KEYBOARD, now_s,
                                    out + n, cap - n);
            return n;
        }
        button = (key->mod & SDL_KMOD_SHIFT) != 0 ? NK_UI_BTN_CYCLE_PREV
                                                   : NK_UI_BTN_CYCLE_NEXT;
        break;
    default:
        return 0u;
    }
    return nk_ui_input_button(in, button, down, NK_UI_DEVICE_KEYBOARD_MOUSE,
                              NK_UI_PAD_KEYBOARD, now_s, out, cap);
}

static size_t nk_ui_sdl_pad_button(NkUiSdlInput *state, const SDL_GamepadButtonEvent *b,
                                   double now_s, NkUiEvent *out, size_t cap) {
    NkUiInputButton button;
    switch (nk_ui_sdl_input_face(state, b->which, b->button)) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: button = NK_UI_BTN_UP; break;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: button = NK_UI_BTN_DOWN; break;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: button = NK_UI_BTN_LEFT; break;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: button = NK_UI_BTN_RIGHT; break;
    case SDL_GAMEPAD_BUTTON_SOUTH: button = NK_UI_BTN_CONFIRM; break;
    case SDL_GAMEPAD_BUTTON_EAST: button = NK_UI_BTN_BACK; break;
    case SDL_GAMEPAD_BUTTON_WEST: button = NK_UI_BTN_OPTIONS; break;
    case SDL_GAMEPAD_BUTTON_NORTH: button = NK_UI_BTN_DETAILS; break;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: button = NK_UI_BTN_TAB_PREV; break;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: button = NK_UI_BTN_TAB_NEXT; break;
    case SDL_GAMEPAD_BUTTON_START: button = NK_UI_BTN_MENU; break;
    default: return 0u; /* Guide and Back stay out of the UI; the overlay claims them */
    }
    return nk_ui_input_button(&state->input, button, b->down, (int)b->which,
                              nk_ui_sdl_family(b->which), now_s, out, cap);
}

static size_t nk_ui_sdl_wheel(NkUiSdlInput *state, const SDL_MouseWheelEvent *w,
                              NkUiEvent *out, size_t cap) {
    float flip = w->direction == SDL_MOUSEWHEEL_FLIPPED ? -1.0f : 1.0f;
    float px = nk_ui_sdl_x(state, w->mouse_x);
    float py = nk_ui_sdl_y(state, w->mouse_y);
    size_t n = 0u;
    state->wheel_acc_x += w->x * flip;
    state->wheel_acc_y += w->y * flip;
    if (state->wheel_acc_x > 8.0f) state->wheel_acc_x = 8.0f;
    if (state->wheel_acc_x < -8.0f) state->wheel_acc_x = -8.0f;
    if (state->wheel_acc_y > 8.0f) state->wheel_acc_y = 8.0f;
    if (state->wheel_acc_y < -8.0f) state->wheel_acc_y = -8.0f;
    /* One event per whole notch: smooth wheels and trackpads accumulate fractions. */
    while (n < cap && state->wheel_acc_y >= 1.0f) {
        n += nk_ui_input_wheel(&state->input, px, py, NK_UI_DIR_UP, out + n, cap - n);
        state->wheel_acc_y -= 1.0f;
    }
    while (n < cap && state->wheel_acc_y <= -1.0f) {
        n += nk_ui_input_wheel(&state->input, px, py, NK_UI_DIR_DOWN, out + n, cap - n);
        state->wheel_acc_y += 1.0f;
    }
    while (n < cap && state->wheel_acc_x >= 1.0f) {
        n += nk_ui_input_wheel(&state->input, px, py, NK_UI_DIR_RIGHT, out + n, cap - n);
        state->wheel_acc_x -= 1.0f;
    }
    while (n < cap && state->wheel_acc_x <= -1.0f) {
        n += nk_ui_input_wheel(&state->input, px, py, NK_UI_DIR_LEFT, out + n, cap - n);
        state->wheel_acc_x += 1.0f;
    }
    return n;
}

size_t nk_ui_sdl_input_translate(NkUiSdlInput *state, const union SDL_Event *event,
                                 double now_s, NkUiEvent *out, size_t cap) {
    size_t n = 0u;
    if (state == NULL || event == NULL || out == NULL || cap == 0u) {
        return 0u;
    }
    switch (event->type) {
    case SDL_EVENT_KEY_DOWN:
    case SDL_EVENT_KEY_UP:
        return nk_ui_sdl_key(state, &event->key, now_s, out, cap);
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        return nk_ui_sdl_pad_button(state, &event->gbutton, now_s, out, cap);
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER ||
            event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
            return nk_ui_sdl_trigger(state, &event->gaxis, now_s, out, cap);
        }
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_RIGHTY) {
            return nk_ui_input_scroll(&state->input, nk_ui_sdl_axis(event->gaxis.value),
                                      (int)event->gaxis.which,
                                      nk_ui_sdl_family(event->gaxis.which), out, cap);
        }
        if (event->gaxis.axis != SDL_GAMEPAD_AXIS_LEFTX &&
            event->gaxis.axis != SDL_GAMEPAD_AXIS_LEFTY) {
            return 0u;
        }
        /* The stick direction belongs to the pad that pressed it: another pad's axis
           events neither release nor re-press it. A new pad starts from its own centre. */
        if ((int)event->gaxis.which != state->stick_device) {
            if (state->input.stick_dir != NK_UI_DIR_NONE) {
                return 0u;
            }
            state->stick_device = (int)event->gaxis.which;
            state->stick_x = 0.0f;
            state->stick_y = 0.0f;
        }
        if (event->gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            state->stick_x = nk_ui_sdl_axis(event->gaxis.value);
        } else {
            state->stick_y = nk_ui_sdl_axis(event->gaxis.value);
        }
        return nk_ui_input_stick(&state->input, state->stick_x, state->stick_y,
                                 (int)event->gaxis.which, nk_ui_sdl_family(event->gaxis.which),
                                 now_s, out, cap);
    case SDL_EVENT_GAMEPAD_ADDED:
        return nk_ui_input_device_change(&state->input, (int)event->gdevice.which,
                                         nk_ui_sdl_family(event->gdevice.which), true, out, cap);
    case SDL_EVENT_GAMEPAD_REMOVED: {
        int device = (int)event->gdevice.which;
        NkUiPadFamily family = nk_ui_input_last_device(&state->input) == device
                                   ? nk_ui_input_last_family(&state->input)
                                   : NK_UI_PAD_NEUTRAL;
        int side;
        /* A pad pulled out with its right stick held stops scrolling. */
        size_t used = nk_ui_input_scroll(&state->input, 0.0f, device, family, out, cap);
        if (nk_ui_input_last_device(&state->input) == device) {
            nk_ui_input_reset(&state->input);
            state->stick_x = 0.0f;
            state->stick_y = 0.0f;
            state->trigger_down[0] = false;
            state->trigger_down[1] = false;
        } else {
            /* Another device was used last, so the rest stays held; still let go of what
               this pad held itself, without relying on SDL recentering it first. */
            if (state->stick_device == device) {
                (void)nk_ui_input_stick(&state->input, 0.0f, 0.0f, device, NK_UI_PAD_NEUTRAL,
                                        now_s, out, cap);
                state->stick_x = 0.0f;
                state->stick_y = 0.0f;
            }
            /* Its D-pad: a release from a pad that holds nothing is ignored. */
            for (side = 0; side < 4; ++side) {
                (void)nk_ui_input_button(&state->input, (NkUiInputButton)(NK_UI_BTN_UP + side),
                                         false, device, NK_UI_PAD_NEUTRAL, now_s, out, cap);
            }
            for (side = 0; side < 2; ++side) {
                if (state->trigger_down[side] && state->trigger_device[side] == device) {
                    state->trigger_down[side] = false;
                    (void)nk_ui_input_button(&state->input,
                                             side == 0 ? NK_UI_BTN_PAGE_PREV : NK_UI_BTN_PAGE_NEXT,
                                             false, device, NK_UI_PAD_NEUTRAL, now_s, out, cap);
                }
            }
        }
        return used + nk_ui_input_device_change(&state->input, device, family, false,
                                                out + used, cap - used);
    }
    /* SDL_SendTouch sends the first finger's mouse events before its finger events.
       Wait for its own lift or cancellation before accepting that mouse release. */
    case SDL_EVENT_FINGER_DOWN:
        if (!state->finger_down && state->input.pointer_down && state->input.touch &&
            event->tfinger.touchID != SDL_PEN_TOUCHID && event->tfinger.touchID != SDL_MOUSE_TOUCHID) {
            state->finger_down = true;
            state->touch_id = event->tfinger.touchID;
            state->finger_id = event->tfinger.fingerID;
        }
        return 0u;
    case SDL_EVENT_FINGER_UP:
    case SDL_EVENT_FINGER_CANCELED:
        if (!state->finger_down || state->touch_id != event->tfinger.touchID ||
            state->finger_id != event->tfinger.fingerID) return 0u;
        state->finger_down = false;
        n = nk_ui_input_touch(&state->input, state->input.pointer_x, state->input.pointer_y,
                              false, out, cap);
        if (n && out[n - 1u].type == NK_UI_EV_POINTER)
            out[n - 1u].cancelled = event->type == SDL_EVENT_FINGER_CANCELED;
        return n;
    case SDL_EVENT_MOUSE_MOTION:
        if (event->motion.which == SDL_TOUCH_MOUSEID && !state->input.pointer_down) return 0u;
        return nk_ui_input_pointer(&state->input, nk_ui_sdl_x(state, event->motion.x),
                                   nk_ui_sdl_y(state, event->motion.y),
                                   state->input.pointer_down, out, cap);
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (event->button.which == SDL_PEN_MOUSEID && event->button.button == SDL_BUTTON_LEFT) {
            return nk_ui_input_pen(&state->input, nk_ui_sdl_x(state, event->button.x),
                                   nk_ui_sdl_y(state, event->button.y), event->button.down, out, cap);
        }
        if (event->button.which == SDL_TOUCH_MOUSEID && event->button.button == SDL_BUTTON_LEFT) {
            if (!event->button.down && state->finger_down) return 0u;
            return nk_ui_input_touch(&state->input, nk_ui_sdl_x(state, event->button.x),
                                     nk_ui_sdl_y(state, event->button.y),
                                     event->button.down, out, cap);
        }
        /* The mouse's back button is Back, as Esc is. */
        if (event->button.button == SDL_BUTTON_X1) {
            return nk_ui_input_button(&state->input, NK_UI_BTN_BACK, event->button.down,
                                      NK_UI_DEVICE_KEYBOARD_MOUSE, NK_UI_PAD_KEYBOARD, now_s,
                                      out, cap);
        }
        if (event->button.button != SDL_BUTTON_LEFT) {
            return 0u;
        }
        return nk_ui_input_pointer(&state->input, nk_ui_sdl_x(state, event->button.x),
                                   nk_ui_sdl_y(state, event->button.y),
                                   event->button.down, out, cap);
    case SDL_EVENT_MOUSE_WHEEL:
        return nk_ui_sdl_wheel(state, &event->wheel, out, cap);
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        return nk_ui_input_pointer_leave(&state->input, out, cap);
    case SDL_EVENT_TEXT_INPUT: {
        const char *cursor = event->text.text;
        const char *end;
        uint32_t cp;
        if (cursor == NULL) {
            return 0u;
        }
        end = cursor + strlen(cursor);
        while (n < cap && (cp = nk_ui_utf8_next(&cursor, end)) != 0u) {
            n += nk_ui_input_text(&state->input, cp, out + n, cap - n);
        }
        return n;
    }
    default:
        return 0u;
    }
}

size_t nk_ui_sdl_input_host_press(NkUiSdlInput *state, const union SDL_Event *event,
                                  NkUiEvent *out, size_t cap) {
    if (state == NULL || event == NULL) {
        return 0u;
    }
    if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat &&
        event->key.key != SDLK_AC_BACK && event->key.scancode != SDL_SCANCODE_AC_BACK) {
        return nk_ui_input_host_press(&state->input, NK_UI_DEVICE_KEYBOARD_MOUSE,
                                      NK_UI_PAD_KEYBOARD, out, cap);
    }
    if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        return nk_ui_input_host_press(&state->input, (int)event->gbutton.which,
                                      nk_ui_sdl_family(event->gbutton.which), out, cap);
    }
    return 0u;
}

#endif /* NK_UI_WITH_SDL3 */
