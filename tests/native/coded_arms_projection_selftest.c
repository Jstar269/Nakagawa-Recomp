/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* A focused check of Coded Arms' projection-only FOV override. */

#include <assert.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../../src/rt/recomp.h"
#include "../../src/rt/coded_arms_mouse_look.h"

static void perspective(float p[16], float xs, float ys) {
    memset(p, 0, 16u * sizeof p[0]);
    p[0] = xs;
    p[5] = ys;
    p[10] = -1.0f;
    p[11] = -1.0f;
}

int main(void) {
    float stock[16], proj[16];
    perspective(stock, 1.0f / ca_stock_horizontal_tan(), 1.0f / tanf(ca_stock_fov * 0.5f));

    memcpy(proj, stock, sizeof proj);
    ca_widen_projection(proj, 55u);
    assert(memcmp(proj, stock, sizeof proj) == 0);

    memcpy(proj, stock, sizeof proj);
    ca_widen_projection(proj, 100u);
    assert(proj[0] < stock[0]);
    assert(proj[1] == stock[1] && proj[2] == stock[2] && proj[3] == stock[3]);
    assert(proj[5] == stock[5] && proj[6] == stock[6] && proj[7] == stock[7]);
    assert(proj[10] == stock[10] && proj[11] == stock[11]);
    assert(proj[14] == stock[14] && proj[15] == stock[15]);
    assert(fabsf(proj[0] / stock[0] -
                 ca_stock_horizontal_tan() / ca_tan_half_fov(100u)) < 1e-6f);

    perspective(stock, 2.0f, 3.0f);
    memcpy(proj, stock, sizeof proj);
    ca_widen_projection(proj, 120u);
    assert(proj[0] < stock[0] && proj[5] == stock[5]);
    assert(isfinite(proj[0]));

    memcpy(proj, stock, sizeof proj);
    ca_widen_projection(proj, 0u);
    assert(memcmp(proj, stock, sizeof proj) == 0);
    puts("PASS: Coded Arms FOV scales only a perspective projection");
    return 0;
}
