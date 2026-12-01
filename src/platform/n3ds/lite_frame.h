// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
#ifndef NK_LITE_FRAME_H
#define NK_LITE_FRAME_H

#include "../../core/nk_input_profile.h"
#include <stdint.h>
#include <string.h>

enum { NK_LITE_WIDTH = 400, NK_LITE_HEIGHT = 240, NK_LITE_PICTURE_HEIGHT = 226,
       NK_LITE_BAR = 7, NK_LITE_SCREEN_BYTES = 400 * 240 * 3 };

enum { NK_LITE_SAMPLE_COLS = 16, NK_LITE_SAMPLE_ROWS = 9 };
typedef struct {
    uint32_t hash;
    unsigned nonblack, different;
} NkLitePixelSample;

/* Sample the centres of 16 x 9 cells in the picture, excluding letterbox bars.
 * Hash the B,G,R bytes in logical screen row order using 32-bit FNV-1a. */
static inline NkLitePixelSample nk_lite_sample_top(const uint8_t *screen) {
    NkLitePixelSample sample = { .hash = UINT32_C(2166136261) };
    const uint8_t *first = NULL;
    for (unsigned row = 0; row < NK_LITE_SAMPLE_ROWS; ++row) {
        unsigned y = NK_LITE_BAR + (2 * row + 1) * NK_LITE_PICTURE_HEIGHT / (2 * NK_LITE_SAMPLE_ROWS);
        for (unsigned col = 0; col < NK_LITE_SAMPLE_COLS; ++col) {
            unsigned x = (2 * col + 1) * NK_LITE_WIDTH / (2 * NK_LITE_SAMPLE_COLS);
            const uint8_t *p = screen + 3 * (x * NK_LITE_HEIGHT + NK_LITE_HEIGHT - 1 - y);
            if (!first) first = p;
            sample.nonblack += (p[0] | p[1] | p[2]) != 0;
            sample.different += memcmp(p, first, 3) != 0;
            for (unsigned channel = 0; channel < 3; ++channel)
                sample.hash = (sample.hash ^ p[channel]) * UINT32_C(16777619);
        }
    }
    return sample;
}

/* libctru HID low 12 key bits, in the order checked against hid.h in lite_present.c. */
static inline uint32_t nk_lite_buttons(uint32_t raw) {
    static const uint32_t psp[] = {
        NK_PSP_BTN_CIRCLE_BIT, NK_PSP_BTN_CROSS_BIT, NK_PSP_BTN_SELECT_BIT, NK_PSP_BTN_START_BIT,
        NK_PSP_BTN_RIGHT_BIT, NK_PSP_BTN_LEFT_BIT, NK_PSP_BTN_UP_BIT, NK_PSP_BTN_DOWN_BIT,
        NK_PSP_BTN_RTRIGGER_BIT, NK_PSP_BTN_LTRIGGER_BIT, NK_PSP_BTN_TRIANGLE_BIT, NK_PSP_BTN_SQUARE_BIT,
    };
    uint32_t result = 0;
    for (unsigned i = 0; i < sizeof psp / sizeof psp[0]; ++i)
        if (raw & (1u << i)) result |= psp[i];
    return result;
}

/* Map a calibrated circle-pad displacement to the unsigned PSP stick range.
 * The two halves have 128 and 127 available counts respectively. */
static inline uint8_t nk_lite_axis(int displacement) {
    if (displacement <= -156) return 0;
    if (displacement >= 156) return 255;
    return (uint8_t)(128 + displacement * (displacement < 0 ? 128 : 127) / 156);
}

typedef struct NkLitePad {
    uint32_t held, presses, osk_presses;
    uint8_t lx, ly;
} NkLitePad;

static inline int nk_lite_pad_sample(NkLitePad *pad, uint32_t held, uint32_t down, int dx, int dy) {
    pad->held = nk_lite_buttons(held);
    uint32_t presses = nk_lite_buttons(down);
    pad->presses |= presses;
    pad->osk_presses |= presses;
    pad->lx = nk_lite_axis(dx);
    pad->ly = nk_lite_axis(-dy);
    const uint32_t chord = NK_PSP_BTN_START_BIT | NK_PSP_BTN_SELECT_BIT;
    return (pad->held & chord) == chord;
}

static inline uint32_t nk_lite_take_presses(uint32_t *pending) {
    uint32_t value = *pending;
    *pending = 0;
    return value;
}

static inline uint32_t nk_lite_frame_bytes(unsigned format, uint32_t stride) {
    if (format > 3 || !stride) return 0;
    uint64_t n = ((uint64_t)271 * stride + 480) * (format == 3 ? 4 : 2);
    return n <= UINT32_MAX ? (uint32_t)n : 0;
}

/* Preserve the project's CPU display conversion for the three packed formats.
 * The byte order of a 32-bit PSP pixel in guest memory is R,G,B,A. */
static inline void nk_lite_bgr(uint8_t *out, const uint8_t *in, unsigned format) {
    if (format == 3) {
        out[0] = in[2]; out[1] = in[1]; out[2] = in[0];
        return;
    }
    uint32_t p = in[0] | ((uint32_t)in[1] << 8);
    if (format == 2) {
        out[2] = (uint8_t)((p & 15u) << 4);
        out[1] = (uint8_t)(((p >> 4) & 15u) << 4);
        out[0] = (uint8_t)(((p >> 8) & 15u) << 4);
    } else {
        out[2] = (uint8_t)((p & 31u) << 3);
        out[1] = format == 0 ? (uint8_t)(((p >> 5) & 63u) << 2)
                             : (uint8_t)(((p >> 5) & 31u) << 3);
        out[0] = (uint8_t)(((p >> (format == 0 ? 11 : 10)) & 31u) << 3);
    }
}

/* Only a completed display submission records a frame. Each output centre
 * selects the nearest guest texel; libctru stores columns bottom to top. */
static inline int nk_lite_present_pixels(const uint8_t *src, uint32_t available, unsigned format,
        uint32_t stride, uint8_t *dst, size_t capacity, uint64_t started,
        int (*submit)(uint8_t *, uint64_t *), void (*presented)(uint64_t, uint64_t)) {
    uint32_t bytes = nk_lite_frame_bytes(format, stride);
    if (!src || !bytes || bytes > available || !dst || capacity < NK_LITE_SCREEN_BYTES) return 0;
    unsigned bpp = format == 3 ? 4 : 2;
    for (unsigned x = 0; x < NK_LITE_WIDTH; ++x) {
        unsigned sx = ((2 * x + 1) * 480) / (2 * NK_LITE_WIDTH);
        uint8_t *column = dst + x * NK_LITE_HEIGHT * 3;
        memset(column, 0, NK_LITE_BAR * 3);
        memset(column + (NK_LITE_HEIGHT - NK_LITE_BAR) * 3, 0, NK_LITE_BAR * 3);
        for (unsigned y = 0; y < NK_LITE_PICTURE_HEIGHT; ++y) {
            unsigned sy = ((2 * y + 1) * 272) / (2 * NK_LITE_PICTURE_HEIGHT);
            uint8_t *out = column + (NK_LITE_HEIGHT - 1 - NK_LITE_BAR - y) * 3;
            nk_lite_bgr(out, src + (sy * stride + sx) * bpp, format);
        }
    }
    uint64_t completed;
    if (!submit(dst, &completed)) return 0;
    presented(started, completed);
    return 1;
}
#endif
