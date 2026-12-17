// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
#include "../../src/platform/n3ds/lite_frame.h"

#include <stdio.h>
#include <stdlib.h>

_Alignas(4) static uint8_t guest[272 * 513 * 4];
static uint8_t screen[NK_LITE_SCREEN_BYTES + 2];
static unsigned submissions, records;
static int accept;
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)

static int submit(uint8_t *buffer, uint64_t *ticks) {
    CHECK(buffer == screen + 1);
    submissions++;
    *ticks = 987;
    return accept;
}
static void record(uint64_t start, uint64_t end) {
    CHECK(start == 123 && end == 987 && submissions > records);
    records++;
}

/* Each anchor is given with its expected (landscape) screen coordinates.
 * Distinct corner words distinguish rotations, reflections and channel order. */
static void test_frame(unsigned format, unsigned stride) {
    static const struct { unsigned sx, sy, x, y; } anchors[] = {
        {0, 0, 0, 7}, {479, 0, 399, 7}, {0, 271, 0, 232}, {479, 271, 399, 232},
        {239, 135, 199, 119}, {240, 136, 200, 120},
    };
    unsigned bpp = format == 3 ? 4 : 2;
    uint32_t n = (271 * stride + 480) * bpp;
    memset(guest, 0x5b, sizeof guest);
    memset(screen, 0xfa, sizeof screen);
    uint8_t expected[6][3];
    for (unsigned i = 0; i < 6; i++) {
        unsigned r = 10 + i, g = 9 - i, b = 1 + i;
        uint8_t *sample = guest + (anchors[i].sy * stride + anchors[i].sx) * bpp;
        unsigned word;
        switch (format) {
        case 0: word = r | (g << 5) | (b << 11); r *= 8; g *= 4; b *= 8; break;
        case 1: word = 0x8000 | r | (g << 5) | (b << 10); r *= 8; g *= 8; b *= 8; break;
        case 2: word = 0xf000 | r | (g << 4) | (b << 8); r *= 16; g *= 16; b *= 16; break;
        default: word = 0xa5000000u | r | (g << 8) | (b << 16); break;
        }
        for (unsigned j = 0; j < bpp; ++j) sample[j] = (uint8_t)(word >> (8 * j));
        expected[i][0] = (uint8_t)b; expected[i][1] = (uint8_t)g; expected[i][2] = (uint8_t)r;
    }
    unsigned baseline = records;
    accept = 1;
    CHECK(nk_lite_present_pixels(guest, n, format, stride, screen + 1, sizeof screen - 2,
                                 123, submit, record));
    CHECK(records == baseline + 1);
    for (unsigned i = 0; i < 6; i++) {
        unsigned position = 1 + 3 * (240 * anchors[i].x + 239 - anchors[i].y);
        CHECK(memcmp(screen + position, expected[i], 3) == 0);
    }
    for (unsigned x = 0; x < 400; ++x) {
        for (unsigned y = 0; y < 7; ++y) {
            CHECK(!memcmp(screen + 1 + 3 * (x * 240 + y), "\0\0\0", 3));
            CHECK(!memcmp(screen + 1 + 3 * (x * 240 + 239 - y), "\0\0\0", 3));
        }
    }
    CHECK(screen[0] == 0xfa && screen[sizeof screen - 1] == 0xfa);
    accept = 0;
    CHECK(!nk_lite_present_pixels(guest, n, format, stride, screen + 1, sizeof screen - 2,
                                  123, submit, record));
    CHECK(records == baseline + 1);
    unsigned attempts = submissions;
    CHECK(!nk_lite_present_pixels(guest, n - 1, format, stride, screen + 1, NK_LITE_SCREEN_BYTES,
                                  123, submit, record));
    CHECK(!nk_lite_present_pixels(guest, n, format, stride, screen + 1, NK_LITE_SCREEN_BYTES - 1,
                                  123, submit, record));
    CHECK(submissions == attempts && records == baseline + 1);
}

/* The nearest-texel scaler written out per pixel, as it stood before the row offsets were
 * hoisted: every output byte of the production conversion must equal it. */
static void reference_frame(const uint8_t *src, unsigned format, uint32_t stride, uint8_t *dst) {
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
}

static int accept_any(uint8_t *buffer, uint64_t *ticks) {
    (void)buffer;
    *ticks = 0;
    return 1;
}
static void ignore_record(uint64_t start, uint64_t end) { (void)start; (void)end; }

static void test_full_frame_matches_reference(unsigned format, unsigned stride) {
    static uint8_t expected[NK_LITE_SCREEN_BYTES];
    _Alignas(4) static uint8_t aligned[NK_LITE_SCREEN_BYTES + 8];
    uint32_t state = 0x9e3779b9u ^ (format * 977u) ^ stride;
    for (size_t i = 0; i < sizeof guest; ++i) {
        state = state * 1664525u + 1013904223u;
        guest[i] = (uint8_t)(state >> 24);
    }
    memset(screen, 0xfa, sizeof screen);
    memset(expected, 0x5c, sizeof expected);
    reference_frame(guest, format, stride, expected);
    uint32_t n = nk_lite_frame_bytes(format, stride);
    CHECK(nk_lite_present_pixels(guest, n, format, stride, screen + 1, NK_LITE_SCREEN_BYTES,
                                 0, accept_any, ignore_record));
    CHECK(memcmp(screen + 1, expected, NK_LITE_SCREEN_BYTES) == 0);
    memset(aligned, 0xfa, sizeof aligned);
    CHECK(nk_lite_present_pixels(guest, n, format, stride, aligned + 4, NK_LITE_SCREEN_BYTES,
                                 0, accept_any, ignore_record));
    CHECK(memcmp(aligned + 4, expected, NK_LITE_SCREEN_BYTES) == 0);
    CHECK(aligned[3] == 0xfa && aligned[sizeof aligned - 4] == 0xfa);
    CHECK(screen[0] == 0xfa && screen[sizeof screen - 1] == 0xfa);
    if (format == 1) {
        reference_frame(guest + 1, format, stride, expected);
        CHECK(nk_lite_present_pixels(guest + 1, n, format, stride, aligned + 4, NK_LITE_SCREEN_BYTES,
                                     0, accept_any, ignore_record));
        CHECK(memcmp(aligned + 4, expected, NK_LITE_SCREEN_BYTES) == 0);
    }
}

static void test_scanout_sample(void) {
    uint8_t *top = screen + 1;
    memset(top, 0, NK_LITE_SCREEN_BYTES);
    /* An unsampled picture pixel and the letterbox bars cannot change the probe. */
    top[3 * (12 * 240 + 239 - 18)] = 0xfe;
    top[3 * (12 * 240 + 239 - 6)] = 0xff;
    NkLitePixelSample s = nk_lite_sample_top(top);
    CHECK(s.nonblack == 0 && s.different == 0 && s.hash == UINT32_C(0x25ea4d85));
    /* The first and last 16-by-9 cell centres in the 400-by-226 picture. */
    memcpy(top + 3 * (12 * 240 + 239 - 19), "\x11\x32\x57", 3);
    memcpy(top + 3 * (387 * 240 + 239 - 220), "\x85\x21\x74", 3);
    s = nk_lite_sample_top(top);
    CHECK(s.nonblack == 2 && s.different == 143 && s.hash == UINT32_C(0xeccfdb8b));
    memset(top, 0x80, NK_LITE_SCREEN_BYTES);
    s = nk_lite_sample_top(top);
    CHECK(s.nonblack == 144 && s.different == 0);
}

static void test_pad(void) {
    const uint32_t masks[] = {0x2000,0x4000,0x0001,0x0008,0x0020,0x0080,
                              0x0010,0x0040,0x0200,0x0100,0x1000,0x8000};
    for (unsigned i = 0; i < 12; i++) CHECK(nk_lite_buttons(1u << i) == masks[i]);
    CHECK(nk_lite_buttons(0xfffff000u) == 0);
    NkLitePad p = {0};
    CHECK(!nk_lite_pad_sample(&p, 2, 2, 0, 0));
    CHECK(p.lx == 128 && p.ly == 128 && p.held == 0x4000);
    CHECK(!nk_lite_pad_sample(&p, 0, 0, -32768, 32767));
    CHECK(p.lx == 0 && p.ly == 0 && p.held == 0);
    CHECK(nk_lite_take_presses(&p.presses) == 0x4000);
    CHECK(nk_lite_take_presses(&p.presses) == 0 && nk_lite_take_presses(&p.osk_presses) == 0x4000);
    CHECK(!nk_lite_pad_sample(&p, 4, 4, 156, -156));
    CHECK(p.lx == 255 && p.ly == 255);
    CHECK(nk_lite_pad_sample(&p, 12, 8, 78, 78));
    CHECK(p.lx == 191 && p.ly == 64 && p.held == 9 && p.presses == 9);
}

int main(void) {
    CHECK(!nk_lite_frame_bytes(0, 0) && !nk_lite_frame_bytes(4, 512));
    CHECK(!nk_lite_frame_bytes(0, UINT32_MAX) && !nk_lite_frame_bytes(3, UINT32_MAX));
    for (unsigned format = 0; format < 4; ++format) {
        test_frame(format, 479);
        test_frame(format, 480);
        test_frame(format, 512);
        test_frame(format, 513);
        test_full_frame_matches_reference(format, 479);
        test_full_frame_matches_reference(format, 512);
        test_full_frame_matches_reference(format, 513);
    }
    test_pad();
    test_scanout_sample();
    printf("PASS: 4 formats x 4 strides, 6 anchors and 5600 bar pixels each, "
           "%u accepted/%u submitted; 12 full frames equal to the per-pixel scaler; "
           "16x9 scanout probe, keys, pulses, stick and quit chord\n",
           records, submissions);
    return 0;
}
