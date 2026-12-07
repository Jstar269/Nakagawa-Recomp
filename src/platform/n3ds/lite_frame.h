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
 * The byte order of a 32-bit PSP pixel in guest memory is R,G,B,A. Always
 * inlined, so a constant format leaves one branch (the size-optimised build
 * would otherwise call it per pixel). */
__attribute__((always_inline))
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

/* One output column, top picture row first, in a single format so the
 * conversion above folds to its constant branch. */
#define NK_LITE_CONVERT_COLUMN(fmt)                                              \
    for (unsigned y = 0; y < NK_LITE_PICTURE_HEIGHT; ++y, out -= 3)              \
        nk_lite_bgr(out, source + rows[y], (fmt))

/* Visit four adjacent source texels before advancing to the next source row.
 * Each destination stream stays in libctru's native column order. */
static inline void nk_lite_convert_8888(const uint8_t *src, const uint32_t *rows, uint8_t *dst) {
    for (unsigned x = 0; x < NK_LITE_WIDTH; x += 4) {
        uint8_t *column = dst + x * NK_LITE_HEIGHT * 3;
        uint8_t *out[4];
        unsigned offset[4];
        for (unsigned col = 0; col < 4; ++col) {
            const unsigned sx = ((2 * (x + col) + 1) * 480) / (2 * NK_LITE_WIDTH);
            offset[col] = sx * 4;
            memset(column, 0, NK_LITE_BAR * 3);
            memset(column + (NK_LITE_HEIGHT - NK_LITE_BAR) * 3, 0, NK_LITE_BAR * 3);
            out[col] = column + (NK_LITE_HEIGHT - 1 - NK_LITE_BAR) * 3;
            column += NK_LITE_HEIGHT * 3;
        }
        for (unsigned y = 0; y < NK_LITE_PICTURE_HEIGHT; ++y) {
            const uint8_t *row = src + rows[y];
            nk_lite_bgr(out[0], row + offset[0], 3);
            nk_lite_bgr(out[1], row + offset[1], 3);
            nk_lite_bgr(out[2], row + offset[2], 3);
            nk_lite_bgr(out[3], row + offset[3], 3);
            out[0] -= 3;
            out[1] -= 3;
            out[2] -= 3;
            out[3] -= 3;
        }
    }
}

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
__attribute__((always_inline))
static inline uint32_t nk_lite_bgr_word(const uint8_t *source, unsigned format) {
    if (format == 1) {
        uint16_t pixel;
        memcpy(&pixel, __builtin_assume_aligned(source, 2), sizeof pixel);
        return ((uint32_t)(pixel & 0x001fu) << 19) |
               ((uint32_t)(pixel & 0x03e0u) << 6) | ((uint32_t)(pixel & 0x7c00u) >> 7);
    }
    uint32_t pixel;
    memcpy(&pixel, __builtin_assume_aligned(source, 4), 4);
    return __builtin_bswap32(pixel) >> 8;
}

/* Four consecutive pixels in each of four neighbouring columns. Visit
 * destination rows in physical order so four BGR triplets fit three words.
 * The two scalar endpoints leave the middle 224 pixels word-aligned. */
__attribute__((always_inline))
static inline void nk_lite_convert_words(const uint8_t *src, const uint32_t *rows, uint8_t *dst,
                                         unsigned format) {
    const unsigned bpp = format == 3 ? 4 : 2;
    for (unsigned x = 0; x < NK_LITE_WIDTH; x += 4) {
        const uint8_t *input[4];
        uint8_t *output[4];
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned sx = ((2 * (x + c) + 1) * 480) / (2 * NK_LITE_WIDTH);
            uint8_t *column = dst + (x + c) * NK_LITE_HEIGHT * 3;
            input[c] = src + sx * bpp;
            memset(column, 0, NK_LITE_BAR * 3);
            memset(column + (NK_LITE_HEIGHT - NK_LITE_BAR) * 3, 0, NK_LITE_BAR * 3);
            nk_lite_bgr(column + NK_LITE_BAR * 3,
                        input[c] + rows[NK_LITE_PICTURE_HEIGHT - 1], format);
            nk_lite_bgr(column + (NK_LITE_HEIGHT - 1 - NK_LITE_BAR) * 3,
                        input[c] + rows[0], format);
            output[c] = __builtin_assume_aligned(column + (NK_LITE_BAR + 1) * 3, 4);
        }
        for (unsigned y = NK_LITE_PICTURE_HEIGHT - 2; y > 0; y -= 4) {
            const uint32_t r0 = rows[y], r1 = rows[y - 1], r2 = rows[y - 2], r3 = rows[y - 3];
            for (unsigned c = 0; c < 4; ++c) {
                const uint32_t bgr0 = nk_lite_bgr_word(input[c] + r0, format);
                const uint32_t bgr1 = nk_lite_bgr_word(input[c] + r1, format);
                const uint32_t bgr2 = nk_lite_bgr_word(input[c] + r2, format);
                const uint32_t bgr3 = nk_lite_bgr_word(input[c] + r3, format);
                uint8_t *out = __builtin_assume_aligned(output[c], 4);
                const uint32_t words[] = {
                    bgr0 | (bgr1 << 24),
                    (bgr1 >> 8) | (bgr2 << 16),
                    (bgr2 >> 16) | (bgr3 << 8),
                };
                memcpy(out, words, sizeof words);
                output[c] += sizeof words;
            }
        }
    }
}
#endif

/* Only a completed display submission records a frame. Each output centre
 * selects the nearest guest texel; libctru stores columns bottom to top.
 * The 226 source row offsets are found once per frame, not once per pixel. */
static inline int nk_lite_present_pixels(const uint8_t *src, uint32_t available, unsigned format,
        uint32_t stride, uint8_t *dst, size_t capacity, uint64_t started,
        int (*submit)(uint8_t *, uint64_t *), void (*presented)(uint64_t, uint64_t)) {
    uint32_t bytes = nk_lite_frame_bytes(format, stride);
    if (!src || !bytes || bytes > available || !dst || capacity < NK_LITE_SCREEN_BYTES) return 0;
    unsigned bpp = format == 3 ? 4 : 2;
    /* Every offset is below `bytes`, which nk_lite_frame_bytes keeps in 32 bits. */
    uint32_t rows[NK_LITE_PICTURE_HEIGHT];
    for (unsigned y = 0; y < NK_LITE_PICTURE_HEIGHT; ++y)
        rows[y] = ((2 * y + 1) * 272) / (2 * NK_LITE_PICTURE_HEIGHT) * stride * bpp;
    if (format == 3) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        if ((((uintptr_t)src | (uintptr_t)dst) & 3u) == 0)
            nk_lite_convert_words(src, rows, dst, 3);
        else
#endif
            nk_lite_convert_8888(src, rows, dst);
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    } else if (format == 1 && ((uintptr_t)src & 1u) == 0 &&
               ((uintptr_t)dst & 3u) == 0) {
        nk_lite_convert_words(src, rows, dst, 1);
#endif
    } else {
        for (unsigned x = 0; x < NK_LITE_WIDTH; ++x) {
            unsigned sx = ((2 * x + 1) * 480) / (2 * NK_LITE_WIDTH);
            const uint8_t *source = src + sx * bpp;
            uint8_t *column = dst + x * NK_LITE_HEIGHT * 3;
            memset(column, 0, NK_LITE_BAR * 3);
            memset(column + (NK_LITE_HEIGHT - NK_LITE_BAR) * 3, 0, NK_LITE_BAR * 3);
            uint8_t *out = column + (NK_LITE_HEIGHT - 1 - NK_LITE_BAR) * 3;
            switch (format) {
            case 0: NK_LITE_CONVERT_COLUMN(0); break;
            case 1: NK_LITE_CONVERT_COLUMN(1); break;
            default: NK_LITE_CONVERT_COLUMN(2); break;
            }
        }
    }
    uint64_t completed;
    if (!submit(dst, &completed)) return 0;
    presented(started, completed);
    return 1;
}
#undef NK_LITE_CONVERT_COLUMN
#endif
