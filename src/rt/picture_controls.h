/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * picture_controls.h - brightness, contrast, saturation, gamma and glow of the shown picture (#2580,
 * docs/ENHANCEMENT_CONTRACT.md 10.30): SR_PICTURE's parser and the arithmetic, in C. The Vulkan
 * presenter does the same arithmetic in shaders/picture.comp; the software presenter and the pause
 * menu's still picture do it here. It is integer arithmetic after one table made on the CPU, so both
 * give the same bytes on every GPU.
 *
 * In the order applied, on the sRGB-encoded values the game drew:
 *  - gamma, brightness, contrast, as one table per channel value c (0 to 255), in 1/256 steps:
 *    ((c / 255) ^ (1 / gamma) * brightness - 1/2) * contrast + 1/2, clamped to 0..1;
 *  - glow: what is brighter than PICTURE_GLOW_FROM, averaged over cells of 4x4 PSP pixels, blurred,
 *    and added as a screen blend, which never passes white;
 *  - saturation: each channel's distance from the pixel's luma, times the saturation.
 * With every value neutral the result is the input, bit for bit.
 *
 * Presentation only: callers hand it a copy, or show a copy of its result. Header only, so the
 * presenter, gui.c and the tests share it without one more object in every link line.
 */
#ifndef SR_PICTURE_CONTROLS_H
#define SR_PICTURE_CONTROLS_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* Percentages. Neutral is 100, and 0 for glow. */
typedef struct PictureControls {
    int brightness, contrast, saturation, gamma, glow;
} PictureControls;

#define PICTURE_NEUTRAL { 100, 100, 100, 100, 0 }

/* The names SR_PICTURE and the player's settings use, with each value's range. */
typedef struct {
    const char *name;
    int min, max;
    size_t at;
} PictureKey;
static const PictureKey k_picture_keys[] = {
    { "brightness", 50, 150, offsetof(PictureControls, brightness) },
    { "contrast", 50, 150, offsetof(PictureControls, contrast) },
    { "saturation", 0, 200, offsetof(PictureControls, saturation) },
    { "gamma", 50, 200, offsetof(PictureControls, gamma) },
    { "glow", 0, 100, offsetof(PictureControls, glow) },
};
#define PICTURE_KEYS (sizeof(k_picture_keys) / sizeof(k_picture_keys[0]))

static inline int *picture_value(PictureControls *c, size_t key) {
    return (int *)(void *)((char *)c + k_picture_keys[key].at);
}

static inline bool picture_is_neutral(const PictureControls *c) {
    return c->brightness == 100 && c->contrast == 100 && c->saturation == 100 && c->gamma == 100 &&
           c->glow == 0;
}

/* SR_PICTURE: NULL, empty or "off" is neutral, else "name=percent" parts with commas between them,
 * a name left out being neutral. 0 with the reason in `why`, and neutral controls, for anything
 * else: one bad part refuses the whole value, so a run never shows half of what was asked for. */
static inline int picture_parse(const char *value, PictureControls *out, char *why, size_t why_size) {
    const PictureControls neutral = PICTURE_NEUTRAL;
    PictureControls c = neutral;
    unsigned seen = 0;
    *out = neutral;
    if (why_size) why[0] = '\0';
    if (!value || !value[0] || strcmp(value, "off") == 0) return 1;
    for (const char *at = value; at; ) {
        const char *comma = strchr(at, ',');
        const int len = (int)(comma ? (size_t)(comma - at) : strlen(at));
        const char *equals = (const char *)memchr(at, '=', (size_t)len);
        const size_t name_len = equals ? (size_t)(equals - at) : (size_t)len;
        size_t k = 0;
        while (k < PICTURE_KEYS && (strlen(k_picture_keys[k].name) != name_len ||
                                    memcmp(k_picture_keys[k].name, at, name_len) != 0)) k++;
        if (k == PICTURE_KEYS) {
            snprintf(why, why_size, "'%.*s' is not brightness, contrast, saturation, gamma or glow",
                     len < 40 ? len : 40, at);
            return 0;
        }
        const PictureKey *key = &k_picture_keys[k];
        int n = -1;
        for (const char *d = equals ? equals + 1 : at + len; d < at + len; d++) {
            if (*d < '0' || *d > '9' || n > 999) { n = -1; break; }
            n = (n < 0 ? 0 : n * 10) + (*d - '0');
        }
        if (n < key->min || n > key->max) {
            snprintf(why, why_size, "'%.*s' is not %s from %d to %d", len < 40 ? len : 40, at, key->name,
                     key->min, key->max);
            return 0;
        }
        if (seen & (1u << k)) {
            snprintf(why, why_size, "%s is named twice", key->name);
            return 0;
        }
        seen |= 1u << k;
        *picture_value(&c, k) = n;
        at = comma ? comma + 1 : NULL;
    }
    *out = c;
    return 1;
}

/* A channel's values run from 0 to PICTURE_ONE: 255 in steps of 1/256. */
#define PICTURE_ONE 65280
#define PICTURE_GLOW_FROM 160          /* the brightest channel, 0 to 255, that gives no glow yet */
#define PICTURE_GRID_W 256             /* the glow's cells at most; a PSP picture has 120 x 68 */
#define PICTURE_GRID_H 68
#define PICTURE_GRID_CELLS (PICTURE_GRID_W * PICTURE_GRID_H)

/* What the arithmetic needs beside the picture. The shader reads the same numbers. */
typedef struct {
    uint16_t tone[256];
    int saturation, glow;              /* in 1/256 */
} PictureTerms;

static inline PictureTerms picture_terms(const PictureControls *c) {
    PictureTerms t;
    for (int i = 0; i < 256; i++) {
        double v = i / 255.0;
        if (c->gamma != 100) v = pow(v, 100.0 / c->gamma);
        v = (v * (c->brightness / 100.0) - 0.5) * (c->contrast / 100.0) + 0.5;
        t.tone[i] = (uint16_t)((v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v) * PICTURE_ONE + 0.5);
    }
    t.saturation = (c->saturation * 256 + 50) / 100;
    t.glow = (c->glow * 256 + 50) / 100;
    return t;
}

/* The glow's cells for a w x h picture: `cell` pixels on a side, of which every `step`th is read, so
 * a cell costs at most 64 reads at any render scale. */
typedef struct {
    int cell, step, w, h;
} PictureGrid;

static inline PictureGrid picture_grid(int w, int h) {
    const int by_w = (w + PICTURE_GRID_W - 1) / PICTURE_GRID_W;
    const int by_h = (h + PICTURE_GRID_H - 1) / PICTURE_GRID_H;
    PictureGrid g;
    g.cell = by_w > by_h ? by_w : by_h;
    g.step = (g.cell + 7) / 8;
    g.w = (w + g.cell - 1) / g.cell;
    g.h = (h + g.cell - 1) / g.cell;
    return g;
}

/* Three 10-bit values in a word: a colour in quarters of a level. */
static inline uint32_t picture_pack(const int v[3]) {
    return (uint32_t)v[0] | (uint32_t)v[1] << 10 | (uint32_t)v[2] << 20;
}
static inline int picture_part(uint32_t packed, int channel) {
    return (int)(packed >> (10 * channel) & 1023u);
}

static inline uint32_t picture_glow_cell(const PictureTerms *t, const uint32_t *src, int w, int h,
                                         const PictureGrid *g, int gx, int gy) {
    int sum[3] = { 0, 0, 0 }, n = 0;
    for (int y = gy * g->cell + g->step / 2; y < (gy + 1) * g->cell && y < h; y += g->step)
        for (int x = gx * g->cell + g->step / 2; x < (gx + 1) * g->cell && x < w; x += g->step) {
            int v[3], most = 0;
            for (int i = 0; i < 3; i++) {
                v[i] = (t->tone[src[y * w + x] >> (16 - 8 * i) & 255u] + 128) >> 8;
                if (v[i] > most) most = v[i];
            }
            const int weight = most > PICTURE_GLOW_FROM ? most - PICTURE_GLOW_FROM : 0;
            for (int i = 0; i < 3; i++) sum[i] += v[i] * weight;
            n++;
        }
    const int full = (255 - PICTURE_GLOW_FROM) * (n ? n : 1);
    for (int i = 0; i < 3; i++) sum[i] = (sum[i] * 4 + full / 2) / full;
    return picture_pack(sum);
}

/* One direction of the blur: nine cells under binomial weights, the edge cell repeated. */
static inline uint32_t picture_glow_blur(const uint32_t *grid, const PictureGrid *g, int gx, int gy,
                                         int dx, int dy) {
    static const int weight[5] = { 70, 56, 28, 8, 1 };
    int sum[3] = { 128, 128, 128 };
    for (int k = -4; k <= 4; k++) {
        int x = gx + k * dx, y = gy + k * dy;
        x = x < 0 ? 0 : x >= g->w ? g->w - 1 : x;
        y = y < 0 ? 0 : y >= g->h ? g->h - 1 : y;
        for (int i = 0; i < 3; i++) sum[i] += picture_part(grid[y * g->w + x], i) * weight[k < 0 ? -k : k];
    }
    for (int i = 0; i < 3; i++) sum[i] >>= 8;
    return picture_pack(sum);
}

/* The grid at a pixel, between the four nearest cell centres. */
static inline int picture_glow_at(const uint32_t *grid, const PictureGrid *g, int x, int y, int channel) {
    int u = (2 * x + 1) * 128 / g->cell - 128, v = (2 * y + 1) * 128 / g->cell - 128;
    u = u < 0 ? 0 : u > (g->w - 1) * 256 ? (g->w - 1) * 256 : u;
    v = v < 0 ? 0 : v > (g->h - 1) * 256 ? (g->h - 1) * 256 : v;
    const int x0 = u >> 8, y0 = v >> 8, x1 = x0 + 1 < g->w ? x0 + 1 : x0, y1 = y0 + 1 < g->h ? y0 + 1 : y0;
    const int fx = u & 255, fy = v & 255;
    const int top = picture_part(grid[y0 * g->w + x0], channel) * (256 - fx) +
                    picture_part(grid[y0 * g->w + x1], channel) * fx;
    const int low = picture_part(grid[y1 * g->w + x0], channel) * (256 - fx) +
                    picture_part(grid[y1 * g->w + x1], channel) * fx;
    return (top * (256 - fy) + low * fy + 512) >> 10;
}

/* The picture `src`, w x h words of 0xXXRRGGBB, as it is shown, in `dst`. `grid` has room for
 * 2 * PICTURE_GRID_CELLS words, used only with glow. The top byte is kept. */
static inline void picture_apply(const PictureTerms *t, const uint32_t *src, uint32_t *dst, int w, int h,
                                 uint32_t *grid) {
    const PictureGrid g = picture_grid(w, h);
    uint32_t *second = t->glow ? grid + PICTURE_GRID_CELLS : NULL;
    if (t->glow) {
        for (int y = 0; y < g.h; y++)
            for (int x = 0; x < g.w; x++) grid[y * g.w + x] = picture_glow_cell(t, src, w, h, &g, x, y);
        for (int y = 0; y < g.h; y++)
            for (int x = 0; x < g.w; x++) second[y * g.w + x] = picture_glow_blur(grid, &g, x, y, 1, 0);
        for (int y = 0; y < g.h; y++)
            for (int x = 0; x < g.w; x++) grid[y * g.w + x] = picture_glow_blur(second, &g, x, y, 0, 1);
    }
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const uint32_t p = src[y * w + x];
            int v[3];
            for (int i = 0; i < 3; i++) {
                v[i] = t->tone[p >> (16 - 8 * i) & 255u];
                if (t->glow) {
                    const uint32_t add = (uint32_t)((picture_glow_at(grid, &g, x, y, i) * t->glow + 128) >> 8);
                    v[i] += (int)((add * (uint32_t)(PICTURE_ONE - v[i]) + PICTURE_ONE / 2) / PICTURE_ONE);
                }
            }
            const int luma = (218 * v[0] + 732 * v[1] + 74 * v[2] + 512) >> 10;
            uint32_t out = p & 0xFF000000u;
            for (int i = 0; i < 3; i++) {
                int n = luma * (256 - t->saturation) + v[i] * t->saturation;
                n = n < 0 ? 0 : (n + 32768) >> 16;
                out |= (uint32_t)(n > 255 ? 255 : n) << (16 - 8 * i);
            }
            dst[y * w + x] = out;
        }
}

#endif /* SR_PICTURE_CONTROLS_H */
