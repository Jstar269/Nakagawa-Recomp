/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* A focused check of the host-only perspective projection override: the production
   nk_experimental_projection_widen (src/rt/experimental_package.c) that the runtime hands
   ge_set_projection_override. */

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/rt/experimental_package.h"

static float stock_fov(void) { return 0.95993109f; }
static float stock_horizontal_tan(void) { return tanf(stock_fov() * 0.5f) * (480.0f / 272.0f); }
static float tan_half_fov(unsigned degrees) { return tanf((float)degrees * 0.00872664626f); }

static void perspective(float p[16], float xs, float ys) {
    memset(p, 0, 16u * sizeof p[0]);
    p[0] = xs;
    p[4] = 0.25f;
    p[5] = ys;
    p[8] = 0.5f;
    p[10] = -1.0f;
    p[11] = -1.0f;
    p[12] = 0.75f;
}

static void expect_unchanged(unsigned fov) {
    float stock[16], proj[16];
    perspective(stock, 1.0f / stock_horizontal_tan(), 1.0f / tanf(stock_fov() * 0.5f));
    memcpy(proj, stock, sizeof proj);
    nk_experimental_projection_widen(proj, fov);
    assert(memcmp(proj, stock, sizeof proj) == 0);
}

int main(void) {
    float stock[16], proj[16];
    perspective(stock, 1.0f / stock_horizontal_tan(), 1.0f / tanf(stock_fov() * 0.5f));

    /* Off, out of range or not wider than stock: nothing changes. 180 and more would mirror
       the picture, so the range stops at NK_EXPERIMENTAL_FOV_MAX. */
    expect_unchanged(0u);
    expect_unchanged(55u);
    expect_unchanged(NK_EXPERIMENTAL_FOV_MIN - 1u);
    expect_unchanged(NK_EXPERIMENTAL_FOV_MAX + 1u);
    expect_unchanged(180u);
    expect_unchanged(270u);

    /* Wider: only the x row (elements 0, 4, 8, 12) scales, by the ratio of the two lenses. */
    memcpy(proj, stock, sizeof proj);
    nk_experimental_projection_widen(proj, 100u);
    const float ratio = stock_horizontal_tan() / tan_half_fov(100u);
    assert(ratio < 1.0f);
    assert(fabsf(proj[0] - stock[0] * ratio) < 1e-6f);
    assert(fabsf(proj[4] - stock[4] * ratio) < 1e-6f);
    assert(fabsf(proj[8] - stock[8] * ratio) < 1e-6f);
    assert(fabsf(proj[12] - stock[12] * ratio) < 1e-6f);
    for (int i = 0; i < 16; ++i) {
        if (i % 4 == 0) continue;
        assert(proj[i] == stock[i]);
    }

    memcpy(proj, stock, sizeof proj);
    nk_experimental_projection_widen(proj, NK_EXPERIMENTAL_FOV_MAX);
    assert(proj[0] < stock[0] && proj[5] == stock[5] && isfinite(proj[0]));
    puts("PASS: projection override scales only the perspective x row, within its range");
    return 0;
}
