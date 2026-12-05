/* SPDX-License-Identifier: GPL-2.0-or-later */
//===========================================================
// Mouse Injector for Dolphin
//==========================================================================
// Copyright (C) 2019-2020 Carnivorous
// All rights reserved.
//
// Mouse Injector is free software; you can redistribute it and/or modify it
// under the terms of the GNU General Public License as published by the Free
// Software Foundation; either version 2 of the License, or (at your option)
// any later version.
//
// This program is distributed in the hope that it will be useful, but
// WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
// or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
// for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program; if not, visit http://www.gnu.org/licenses/gpl-2.0.html
//==========================================================================

// Adapted for Nakagawa Recomp from Mouse Injector's camera detection and mouse look.
// Modified for relocated guest memory, profile-based aiming, and additional title controls.
#ifndef CODED_ARMS_MOUSE_LOOK_H
#define CODED_ARMS_MOUSE_LOOK_H

/* Coded Arms USA 1.01. Mouse Injector's PSP backend documents the camera
 * pointer, angles, zoom and gameplay state for this revision. Nakagawa
 * checks the relocated camera object and writes from the runtime thread.
 * https://github.com/Clippy95/MouseInjectorEmulators/blob/5a4511c4c7abb5f242fdcb8a0e6796547c410065/games/psp_codedarms.c
 */

#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
    CA_CAMERA_PTR = 0x09bc9074u,
    CA_WORLD_VIEW = 0x08a8ad50u,
    CA_ZOOM = 0x08a8add0u,
    CA_LOCAL_LOCK_ON = 0x09be32fdu, /* live player-one controls, distinct from the menu copy */
    CA_GAMEPLAY_STATE = 0x08f0d90au,
    CA_CAMERA_STATE = 0x09bf0b88u,
    CA_CAMERA_MARKER = 0x6cu,
    CA_CAMERA_TAG = 0xc0u,
    CA_YAW = 0x51cu,
    CA_PITCH = 0x524u,
    CA_WEAPON_REQUEST = 0x58au,
    CA_INVENTORY = 0x4dcu,
    CA_INVENTORY_CURRENT = 0x9cu,
    CA_INVENTORY_ITEMS = 0x174u,
    CA_INVENTORY_NEXT = 0x1f4u,
    CA_INVENTORY_SWITCH_STATE = 0x1f6u,
    CA_WEAPON_COUNT = 52,
    CA_WEAPON_SLOTS = 5,
};

static inline float ca_float(uint32_t bits) {
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static inline uint32_t ca_float_bits(float value) {
    uint32_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static inline uint32_t ca_active_camera(void) {
    static int logged;
    if (!sr_guest_span_readable(CA_CAMERA_PTR, 4u) ||
        !sr_guest_span_readable(CA_GAMEPLAY_STATE, 2u) ||
        !sr_guest_span_readable(CA_CAMERA_STATE, 4u)) {
        if (!logged && getenv("SR_INLOG")) {
            logged = 1;
            fprintf(stderr, "Coded Arms camera: probe spans unreadable\n");
        }
        return 0;
    }

    const uint16_t state = MEM_R16(CA_GAMEPLAY_STATE);
    const uint32_t game = MEM_R32(CA_CAMERA_STATE);
    if ((state != 0x4120u && state != 0x3f80u) || game == 0x10u) {
        if (!logged && getenv("SR_INLOG")) {
            logged = 1;
            fprintf(stderr, "Coded Arms camera: not in gameplay (state=0x%04x mode=0x%08x)\n",
                    state, game);
        }
        return 0;
    }

    const uint32_t camera = MEM_R32(CA_CAMERA_PTR);
    if (camera < 0x08800000u || camera > 0x0a000000u - CA_PITCH - 4u || (camera & 3u) ||
        !sr_guest_span_writable(camera, CA_PITCH + 4u)) {
        if (!logged && getenv("SR_INLOG")) {
            logged = 1;
            fprintf(stderr, "Coded Arms camera: pointer rejected (camera=0x%08x)\n", camera);
        }
        return 0;
    }
    /* This field points into the relocated image, so the PPSSPP injector's
     * observed value is different. Verify the type pointer in our image. */
    const uint32_t marker = MEM_R32(camera + CA_CAMERA_MARKER);
    const uint32_t tag = MEM_R32(camera + CA_CAMERA_TAG);
    if (marker != UINT32_MAX || tag != 0x08a87694u) {
        if (!logged && getenv("SR_INLOG")) {
            logged = 1;
            fprintf(stderr, "Coded Arms camera: tag mismatch (camera=0x%08x marker=0x%08x tag=0x%08x)\n",
                    camera, marker, tag);
        }
        return 0;
    }
    return camera;
}

/* The title passes its own vertical angle in radians to the lens setter.
 * Leave that value alone: the title also derives culling and model placement
 * from it. The FOV enhancement changes only the projection GE draws with. */
static const float ca_stock_fov = 0.95993109f; /* 55 degrees vertical */

static inline float ca_tan_half_fov(unsigned degrees) {
    return tanf(degrees * 0.00872664626f);
}

static inline float ca_stock_horizontal_tan(void) {
    return tanf(ca_stock_fov * 0.5f) * (480.0f / 272.0f);
}

/* Match the selected horizontal view at the stock vertical angle without
 * touching the title's lens. A column-major perspective matrix keeps the
 * vertical output row and scales only the horizontal output row (elements 0,
 * 4, 8 and 12), so culling built from the title's own lens stays put. */
static inline void ca_widen_projection(float proj[16], unsigned horizontal) {
    if (!proj || horizontal < 1u || horizontal >= 179u) return;
    const float ratio = ca_stock_horizontal_tan() / ca_tan_half_fov(horizontal);
    if (!(ratio < 1.0f && isfinite(ratio))) return;
    proj[0] *= ratio;
    proj[4] *= ratio;
    proj[8] *= ratio;
    proj[12] *= ratio;
}

static inline uint32_t ca_reduce_shot_spread(uint32_t bits, unsigned percent) {
    const float increment = ca_float(bits);
    return isfinite(increment) && increment > 0.0f ?
           ca_float_bits(increment * ((100u - percent) / 100.0f)) : bits;
}

static inline bool ca_apply_mouse_look(uint32_t camera, float x, float y, int sensitivity,
                                      bool invert_x, bool invert_y, unsigned fov) {
    if (!isfinite(x) || !isfinite(y) || (x == 0.0f && y == 0.0f)) return false;

    const float yaw = ca_float(MEM_R32(camera + CA_YAW));
    const float pitch = ca_float(MEM_R32(camera + CA_PITCH));
    if (!isfinite(yaw) || !isfinite(pitch)) return false;

    const float zoom = ca_float(MEM_R32(CA_ZOOM));
    const float base = 1.0f / (fov ? ca_tan_half_fov(fov) : ca_stock_horizontal_tan());
    const float zoom_scale = zoom >= base && zoom <= 128.0f ? base / zoom : 1.0f;
    const float gain = (float)sensitivity * zoom_scale / 60000.0f;
    const float pitch_limit = 1.30899694f;
    const float next_yaw = remainderf(yaw + (invert_x ? x : -x) * gain, 6.28318531f);
    const float next_pitch = fmaxf(-pitch_limit, fminf(pitch_limit,
                                       pitch + (invert_y ? -y : y) * gain));
    if (!isfinite(next_yaw)) return false;

    MEM_W32(camera + CA_YAW, ca_float_bits(next_yaw));
    MEM_W32(camera + CA_PITCH, ca_float_bits(next_pitch));
    return next_yaw != yaw || next_pitch != pitch;
}

static inline uint32_t ca_weapon_inventory_ready(uint32_t player) {
    if (!sr_guest_span_readable(player, CA_WEAPON_REQUEST + 1u)) return 0;
    const uint32_t inv = MEM_R32(player + CA_INVENTORY);
    if (!inv || (inv & 3u) || !sr_guest_span_readable(inv, CA_INVENTORY_SWITCH_STATE + 1u) ||
        !sr_guest_span_writable(inv + CA_INVENTORY_NEXT, 2u)) return 0;
    const uint8_t state = MEM_R8(inv + CA_INVENTORY_SWITCH_STATE);
    return state == 0 || state == 2 ? inv : 0;
}

/* Stock cycling follows equipped slots even when a weapon has no ammunition. */
static inline void ca_weapon_slots(uint32_t inv, int slots[CA_WEAPON_SLOTS + 1]) {
    for (int slot = 0; slot <= CA_WEAPON_SLOTS; ++slot) slots[slot] = -1;
    const uint32_t items = MEM_R32(inv + CA_INVENTORY_ITEMS);
    if (!items || (items & 3u) || !sr_guest_span_readable(items, CA_WEAPON_COUNT * 4u)) return;
    for (int index = 0; index < CA_WEAPON_COUNT; ++index) {
        const unsigned slot = MEM_R8(inv + (unsigned)index * 3u + 1u);
        if (slot == 0 || slot > CA_WEAPON_SLOTS || slots[slot] >= 0) continue;
        const uint32_t item = MEM_R32(items + (unsigned)index * 4u);
        if (!item || (item & 3u) || !sr_guest_span_readable(item, 4u)) continue;
        slots[slot] = index;
    }
}

static inline unsigned ca_weapon_slot(unsigned current, int request, bool next,
                                      const int slots[CA_WEAPON_SLOTS + 1]) {
    if (request > 0) {
        return request <= CA_WEAPON_SLOTS && slots[request] >= 0 ? (unsigned)request : current;
    }
    unsigned candidate = current;
    for (int step = 0; step < CA_WEAPON_SLOTS; ++step) {
        if (next) {
            candidate = candidate == CA_WEAPON_SLOTS ? 1u : candidate + 1u;
        } else {
            candidate = candidate <= 1 ? CA_WEAPON_SLOTS : candidate - 1u;
        }
        if (slots[candidate] >= 0) return candidate;
    }
    return current;
}

#endif
