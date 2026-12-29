/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
#ifndef SR_GE_INTERP_H
#define SR_GE_INTERP_H

#include "ge_scene.h"
#include "motion_match.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    float world[12], view[12], proj[16], bone[96], tgen[12];
} GeInterpMatrices;

typedef struct {
    GeInterpMatrices m;
    float diameter;
    uint32_t weights, texgen, skip;
} GeInterpDraw;

/* Copy during the scene callback. Supply the object's diameter in world units
 * from its geometry. Zero means unknown and holds the draw. Returns 1 on success. */
int ge_interp_capture(GeInterpDraw *out, const GeSceneRecord *rec, float diameter);

typedef struct {
    GeInterpMatrices m;
    int mix;
} GeInterpResult;

/* Snapshots in motion_match order (motion_tap_match_serial maps back to draw
 * order). Pass that call's pairs and result. out has nb entries, separate from
 * the inputs. A held draw has mix = 0 and B's matrices. At t = 0 every paired
 * draw gets A's bytes even on hold. Returns 0 on failure without writing out. */
int ge_interp(const GeInterpDraw *a, uint32_t na, const GeInterpDraw *b, uint32_t nb,
              const int32_t *pair_a, const MotionMatchResult *match, float t, GeInterpResult *out);

#ifdef __cplusplus
}
#endif
#endif
