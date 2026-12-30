/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/* Host matrix interpolation (#1272), written for this project. The files
 * frame_interpolation.cpp and .hpp of TeamGDB/Yakumo (MIT, at
 * 14f14d2ae33c1066c7ec445b781f5eadab26787d) were read for it. Two ideas follow
 * them: one camera for the frame, the one most draws share, and a limit on how
 * far a draw may move on its own. No line was imported. */
#include "ge_interp.h"

#include <float.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifdef GE_INTERP_SELFTEST
extern uint64_t ge_interp_steps;
extern void *ge_interp_alloc(size_t bytes);
#define COUNT_STEP() (ge_interp_steps++)
#else
#define COUNT_STEP() ((void)0)
#define ge_interp_alloc malloc
#endif

int ge_interp_capture(GeInterpDraw *out, const GeSceneRecord *rec, float diameter) {
    if (!out || !rec || rec->version != GE_SCENE_RECORD_VERSION || rec->size < sizeof *rec ||
        !rec->ge || rec->weights > GE_SCENE_MAX_WEIGHTS || !isfinite(diameter) || diameter < 0) return 0;
    const GeState *g = rec->ge;
    memcpy(out->m.world, g->world, sizeof g->world);
    memcpy(out->m.view, g->view, sizeof g->view);
    memcpy(out->m.proj, g->proj, sizeof g->proj);
    memcpy(out->m.bone, g->bone, sizeof g->bone);
    memcpy(out->m.tgen, g->tgen, sizeof g->tgen);
    out->weights = rec->weights;
    out->texgen = g->tex_enable && (g->tex_map_mode & 3u) == 1;
    out->skip = rec->through || g->clear;
    out->diameter = diameter;
    return 1;
}

static double linear(double a, double b, double t) {
    return (1 - t) * a + t * b;
}

/* Split the three GE columns into positive lengths and a unit quaternion.
 * Allow rounding of the basis, but refuse shear and reflections. */
static int split(const float *m, double *scale, double *q) {
    double r[3][3];
    for (int k = 0; k < 12; k++)
        if (!isfinite(m[k])) return 0;
    for (int j = 0; j < 3; j++) {
        const float *v = m + 3 * j;
        scale[j] = sqrt((double)v[0]*v[0] + (double)v[1]*v[1] + (double)v[2]*v[2]);
        if (!scale[j]) return 0;
        for (int i = 0; i < 3; i++) r[i][j] = v[i] / scale[j];
    }
    double det = 0;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3, k = (i + 2) % 3;
        det += r[i][0] * (r[j][1]*r[k][2] - r[k][1]*r[j][2]);
    }
    if (det < 1 - 1e-8) return 0;

    /* Start with a large component so a half turn is well conditioned. */
    double trace = r[0][0] + r[1][1] + r[2][2];
    if (trace > 0) {
        q[3] = 1 + trace;
        q[0] = r[2][1] - r[1][2];
        q[1] = r[0][2] - r[2][0];
        q[2] = r[1][0] - r[0][1];
    } else {
        int i = r[0][0] > r[1][1] ? 0 : 1;
        if (r[2][2] > r[i][i]) i = 2;
        int j = (i + 1) % 3, k = (i + 2) % 3;
        q[i] = 1 + 2 * r[i][i] - trace;
        q[j] = r[i][j] + r[j][i];
        q[k] = r[i][k] + r[k][i];
        q[3] = r[k][j] - r[j][k];
    }
    double n = sqrt(q[0]*q[0] + q[1]*q[1] + q[2]*q[2] + q[3]*q[3]);
    for (int i = 0; i < 4; i++) q[i] /= n;
    return 1;
}

static int affine(const float *a, const float *b, double t, float *out, int view) {
    double sa[3], sb[3], u[4], v[4], q[4];
    if (!memcmp(a, b, 12 * sizeof *a)) {
        /* A fixed object can follow the camera even with a sheared basis. */
        if (view && !split(a, sa, u)) return 0;
        for (int k = 0; k < 12; k++)
            if (!isfinite(a[k])) return 0;
        memcpy(out, a, 12 * sizeof *a);
        return 1;
    }
    if (!split(a, sa, u) || !split(b, sb, v)) return 0;
    if (!memcmp(a, b, 9 * sizeof *a)) {
        /* A pan leaves the basis alone, including signed zeros. */
        memcpy(out, a, 9 * sizeof *a);
        for (int i = 9; i < 12; i++) out[i] = (float)linear(a[i], b[i], t);
        return 1;
    }
    double dot = 0;
    for (int i = 0; i < 4; i++) dot += u[i] * v[i];
    /* Shortest arc. Normalising below also handles coincident rotations. */
    double angle = acos(fmin(1, fabs(dot)));
    double l = angle ? sin((1 - t) * angle) : 1 - t;
    double r = angle ? sin(t * angle) : t;
    double norm2 = 0;
    for (int i = 0; i < 4; i++) {
        q[i] = l * u[i] + (dot < 0 ? -r : r) * v[i];
        norm2 += q[i] * q[i];
    }
    double f = 2 / norm2;
    for (int i = 0; i < 3; i++) {
        int j = (i + 1) % 3, k = (i + 2) % 3;
        double s = linear(sa[i], sb[i], t);
        double col[] = {1 - f * (q[j]*q[j] + q[k]*q[k]),
                        f * (q[i]*q[j] + q[3]*q[k]), f * (q[i]*q[k] - q[3]*q[j])};
        for (int h = 0; h < 3; h++) {
            if (fabs(s * col[h]) > FLT_MAX) return 0;
            out[3 * i + (i + h) % 3] = (float)(s * col[h]);
        }
        out[9 + i] = (float)linear(a[9 + i], b[9 + i], t);
    }
    return 1;
}

/* Ordinary GE perspective or orthographic projection. Keep the depth
 * convention separate from the handedness check on affine transforms. */
static int projection(const float *p) {
    for (int i = 0; i < 16; i++)
        if (!isfinite(p[i])) return 0;
    if (p[0] <= 0 || p[5] <= 0 || p[1] || p[2] || p[3] || p[4] || p[6] || p[7]) return 0;
    if (p[11] == 0) return p[15] > 0 && p[10] != 0;
    return p[15] == 0 && p[14] != 0;
}

static int same_camera(const GeInterpDraw *x, const GeInterpDraw *y) {
    COUNT_STEP();
    return !memcmp(x->m.view, y->m.view, sizeof x->m.view) &&
           !memcmp(x->m.proj, y->m.proj, sizeof x->m.proj);
}

static double travel(const GeInterpDraw *x, const GeInterpDraw *y) {
    COUNT_STEP();
    double d2 = 0;
    for (int k = 9; k < 12; k++) {
        double d = (double)y->m.world[k] - x->m.world[k];
        d2 += d * d;
    }
    return sqrt(d2);
}

static int compare_step(const void *a, const void *b) {
    COUNT_STEP();
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static int mix_object(const GeInterpDraw *x, const GeInterpDraw *y, double median, float t, GeInterpMatrices *m) {
    double size = fmin(x->diameter, y->diameter);
    double limit = fmin(64 * size, fmax(16 * size, 4 * median));
    if (!(size > 0 && travel(x, y) <= limit) || x->weights != y->weights ||
        x->weights > GE_SCENE_MAX_WEIGHTS || x->texgen != y->texgen) return 0;
    if (!affine(x->m.world, y->m.world, t, m->world, 0)) return 0;
    for (uint32_t k = 0; k < x->weights * 12; k += 12)
        if (!affine(x->m.bone + k, y->m.bone + k, t, m->bone + k, 0)) return 0;
    return !x->texgen || affine(x->m.tgen, y->m.tgen, t, m->tgen, 0);
}

/* Cameras counted in one frame. A draw whose camera comes later than so many
 * others isn't counted for it, which keeps the work linear. */
enum { MAX_CAMERAS = 32 };

int ge_interp(const GeInterpDraw *a, uint32_t na, const GeInterpDraw *b, uint32_t nb,
              const int32_t *pair_a, const MotionMatchResult *match, float t, GeInterpResult *out) {
    if (!match || (match->flags & MOTION_MATCH_FAILED) || !(t >= 0 && t <= 1) ||
        na > MOTION_MATCH_MAX_PRIMS || nb > MOTION_MATCH_MAX_PRIMS ||
        (na && !a) || (nb && (!b || !pair_a || !out))) return 0;

    /* How many draws use each camera, which is its matrices in both frames. */
    struct { const GeInterpDraw *a, *b; uint32_t draws; } camera[MAX_CAMERAS];
    uint32_t cameras = 0, most = 0, eligible = 0;
    for (uint32_t j = 0; j < nb; j++) {
        int32_t i = pair_a[j];
        if (i < -1 || i >= (int32_t)na) return 0;
        if (i < 0 || a[i].skip || b[j].skip) continue;
        eligible++;
        uint32_t c = 0;
        while (c < cameras && !(same_camera(camera[c].a, &a[i]) && same_camera(camera[c].b, &b[j]))) c++;
        if (c == MAX_CAMERAS) continue;
        if (c == cameras) {
            camera[c].a = &a[i];
            camera[c].b = &b[j];
            camera[c].draws = 0;
            cameras++;
        }
        camera[c].draws++;
        if (camera[c].draws > camera[most].draws) most = c;
    }

    const GeInterpDraw *ca = cameras ? camera[most].a : NULL, *cb = cameras ? camera[most].b : NULL;
    float view[12], proj[16];
    int mix = cameras && camera[most].draws > eligible / 2 &&
              !(match->flags & (MOTION_MATCH_CUT | MOTION_MATCH_NO_PREVIOUS)) &&
              affine(ca->m.view, cb->m.view, t, view, 1) && projection(ca->m.proj) && projection(cb->m.proj);
    double median = 0;
    if (mix) {
        for (int k = 0; k < 16; k++) proj[k] = (float)linear(ca->m.proj[k], cb->m.proj[k], t);
        double *steps = ge_interp_alloc(eligible * sizeof *steps);
        if (!steps) return 0;
        uint32_t n = 0;
        for (uint32_t j = 0; j < nb; j++) {
            int32_t i = pair_a[j];
            if (i < 0 || a[i].skip || b[j].skip || !same_camera(ca, &a[i]) || !same_camera(cb, &b[j])) continue;
            double step = travel(&a[i], &b[j]);
            if (isfinite(step)) steps[n++] = step;
        }
        mix = projection(proj);
        if (n >= 3) {
            qsort(steps, n, sizeof *steps, compare_step);
            median = steps[(n - 1) / 2];
        }
        free(steps);
    }

    for (uint32_t j = 0; j < nb; j++) {
        const GeInterpDraw *x = pair_a[j] < 0 ? NULL : &a[pair_a[j]], *y = &b[j];
        GeInterpMatrices m = y->m;
        out[j].mix = mix && x && !x->skip && !y->skip && same_camera(ca, x) && same_camera(cb, y) &&
                     mix_object(x, y, median, t, &m);
        if (out[j].mix && t > 0 && t < 1) {
            memcpy(m.view, view, sizeof view);
            memcpy(m.proj, proj, sizeof proj);
            out[j].m = m;
        } else {
            memcpy(&out[j].m, t == 0 && x ? &x->m : &y->m, sizeof m);
        }
    }
    return 1;
}
