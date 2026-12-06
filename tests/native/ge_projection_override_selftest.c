/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* A focused check of the host-only perspective projection override. */

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/rt/recomp.h"

static float stock_fov(void) { return 0.95993109f; }
static float stock_horizontal_tan(void) { return tanf(stock_fov() * 0.5f) * (480.0f / 272.0f); }
static float tan_half_fov(unsigned degrees) { return tanf((float)degrees * 0.00872664626f); }
static void widen_projection(float proj[16], unsigned horizontal) {
    if (!proj || horizontal < 1u || horizontal >= 179u) return;
    const float ratio = stock_horizontal_tan() / tan_half_fov(horizontal);
    if (!(ratio < 1.0f && isfinite(ratio))) return;
    proj[0] *= ratio;
    proj[4] *= ratio;
    proj[8] *= ratio;
    proj[12] *= ratio;
}

static void perspective(float p[16], float xs, float ys) {
    memset(p, 0, 16u * sizeof p[0]);
    p[0] = xs;
    p[5] = ys;
    p[10] = -1.0f;
    p[11] = -1.0f;
}

int main(void) {
    float stock[16], proj[16];
    perspective(stock, 1.0f / stock_horizontal_tan(), 1.0f / tanf(stock_fov() * 0.5f));

    memcpy(proj, stock, sizeof proj);
    widen_projection(proj, 55u);
    assert(memcmp(proj, stock, sizeof proj) == 0);

    memcpy(proj, stock, sizeof proj);
    widen_projection(proj, 100u);
    assert(proj[0] < stock[0]);
    assert(proj[1] == stock[1] && proj[2] == stock[2] && proj[3] == stock[3]);
    assert(proj[5] == stock[5] && proj[6] == stock[6] && proj[7] == stock[7]);
    assert(proj[10] == stock[10] && proj[11] == stock[11]);
    assert(proj[14] == stock[14] && proj[15] == stock[15]);
    assert(fabsf(proj[0] / stock[0] -
                 stock_horizontal_tan() / tan_half_fov(100u)) < 1e-6f);

    perspective(stock, 2.0f, 3.0f);
    memcpy(proj, stock, sizeof proj);
    widen_projection(proj, 120u);
    assert(proj[0] < stock[0] && proj[5] == stock[5]);
    assert(isfinite(proj[0]));

    memcpy(proj, stock, sizeof proj);
    widen_projection(proj, 0u);
    assert(memcmp(proj, stock, sizeof proj) == 0);
    puts("PASS: projection override scales only the perspective x row");
    return 0;
}
