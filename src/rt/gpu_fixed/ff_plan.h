// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The fixed-function plan of the GE's fragment colour stage (#3494).
 *
 * A GPU without pixel shaders colours a fragment with a chain of texture-combiner stages: each
 * stage takes three sources (the vertex colour, a texture, a constant, the previous stage),
 * picks a channel view of each (its colour, alpha, or their inverses), applies one function
 * (replace, modulate, add, interpolate) and scales the result by 1, 2 or 4. The New 3DS's
 * PICA200 is the first such GPU this project targets; the stage model here is written from its
 * public register documentation and the GE's own arithmetic, and names no console header.
 *
 * ge_ff_plan_fragment maps the GE's texture function, colour doubling, fog and alpha test onto
 * such stages for a GPU described by a GeFfCaps record, and gives a verdict:
 *
 *   GE_FF_EXACT     the plan's arithmetic is the GE's for every input, under every multiplier
 *                   rounding the model offers;
 *   GE_FF_APPROX    the structure is the GE's, but a channel can differ by up to `bound` codes
 *                   (each approximation the plan makes is a GE_FF_APPROX_* bit in `approx`);
 *   GE_FF_SOFTWARE  no stage plan: `reason` names the GE feature, and the fragment is drawn by
 *                   ge.c's software rasterizer (the fallback every renderer has).
 *
 * ge_ff_model_eval runs a plan in integers: the PC model the comparison tests run against. The
 * console's own multiplier rounding has not been measured; the model offers the candidates in
 * GeFfRounding, and a plan's verdict must hold for every one of them until a console
 * measurement names the right one. ge-scene-selftest's check 5 (tests/native/ge_scene_selftest.c)
 * compares the model with ge.c's arithmetic (ge_shared.h ge_tex_func_apply, ge_fog_mix,
 * ge_alpha_test_compare) over every input of each row of its feature map. A row fixes the
 * features it names and sweeps the inputs they read: the texture-function and fog rows sweep the
 * colours, and the alpha-test rows sweep function, reference and alpha on a fragment whose alpha
 * the plan passes exactly. A test that reads an approximate alpha is not planned at all.
 *
 * What this file does not cover yet: blending, the logic operation, depth, stencil, the colour
 * mask, dither and texture formats. Each later stage adds its part of the GE feature map here
 * before any driver uses it. */
#ifndef GE_FF_PLAN_H
#define GE_FF_PLAN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GE_FF_MAX_STAGES 6

typedef enum GeFfVerdict { GE_FF_EXACT = 0, GE_FF_APPROX = 1, GE_FF_SOFTWARE = 2 } GeFfVerdict;

/* Stage sources. TEXTURE1 is the fog ramp: a texture whose alpha at the fragment is its fog
 * factor (0..255, 255 no fog), sampled at the per-vertex fog value, so a stage can weight by it.
 * PREVIOUS is the result of the stage before (the vertex colour at stage 0). */
typedef enum GeFfSource {
    GE_FF_SRC_PRIMARY = 0,
    GE_FF_SRC_TEXTURE0 = 1,
    GE_FF_SRC_TEXTURE1 = 2,
    GE_FF_SRC_CONSTANT = 3,
    GE_FF_SRC_PREVIOUS = 4,
} GeFfSource;

/* The channel view of a source. For the alpha combiner, COLOR means the source's alpha. */
typedef enum GeFfOperand {
    GE_FF_OP_COLOR = 0,
    GE_FF_OP_ONE_MINUS_COLOR = 1,
    GE_FF_OP_ALPHA = 2,
    GE_FF_OP_ONE_MINUS_ALPHA = 3,
} GeFfOperand;

/* Stage functions over operands a, b and c (each 0..255): replace a; modulate a*b/255; add
 * a+b; interpolate (a*c + b*(255-c))/255. Results saturate at 255 before the scale. */
typedef enum GeFfFunc {
    GE_FF_REPLACE = 0,
    GE_FF_MODULATE = 1,
    GE_FF_ADD = 2,
    GE_FF_INTERPOLATE = 3,
} GeFfFunc;

typedef struct GeFfCombiner {
    uint8_t func;      /* GeFfFunc */
    uint8_t src[3];    /* GeFfSource */
    uint8_t op[3];     /* GeFfOperand */
    uint8_t scale;     /* 1, 2 or 4 */
} GeFfCombiner;

typedef struct GeFfStage {
    GeFfCombiner rgb;
    GeFfCombiner alpha;
    uint8_t constant[4];  /* r, g, b, a: the stage's constant colour */
} GeFfStage;

/* What a fixed-function GPU offers. A plan needs no more than the record says. */
typedef struct GeFfCaps {
    uint8_t stages;          /* combiner stages, at most GE_FF_MAX_STAGES */
    uint8_t texture_units;   /* ordinary texture units; the fog ramp needs a second one */
    uint8_t max_scale;       /* largest stage scale: 1, 2 or 4 */
    uint8_t alpha_test_mask; /* 1 when the alpha test takes a bit mask, as the GE's does */
} GeFfCaps;

/* The New 3DS's PICA200: six stages, three ordinary texture units, scale 1, 2 or 4, an alpha
 * test with no mask (public register documentation; no console measurement). */
static const GeFfCaps GE_FF_CAPS_PICA200 = { 6u, 3u, 4u, 0u };

/* The GE fragment state the plan reads, filled from GeState by the caller. */
typedef struct GeFfFragment {
    uint8_t textured;         /* tex_enable, not clear mode, a texture address */
    uint8_t clear;            /* clear mode: no texture, no tests */
    uint8_t fog;              /* fog applies to this primitive */
    uint8_t alpha_test;       /* atest_enable */
    uint8_t color_test;       /* color_test_enable */
    uint32_t tex_func;        /* TEXFUNC */
    uint32_t tex_env;         /* TEXENVCOLOR, 0xBBGGRR */
    uint32_t fog_color;       /* FOGCOLOR, 0xBBGGRR */
    uint32_t atest;           /* ALPHATEST: func | ref << 8 | mask << 16 */
} GeFfFragment;

/* The approximations a plan can make, one bit each in GeFfPlan.approx. Each is the GE's
 * structure with the combiner's rounding in place of the GE's: modulate (a product), decal over
 * texel alpha, blend toward the environment colour, the texel-times-vertex alpha, and fog. The
 * doubled bit marks a doubled colour, which doubles the colour's difference. */
enum {
    GE_FF_APPROX_MODULATE = 1u << 0,
    GE_FF_APPROX_DECAL_RGBA = 1u << 1,
    GE_FF_APPROX_BLEND = 1u << 2,
    GE_FF_APPROX_ALPHA_MODULATE = 1u << 3,
    GE_FF_APPROX_FOG = 1u << 4,
    GE_FF_APPROX_DOUBLED = 1u << 5,
};

/* The name of one GE_FF_APPROX_* bit ("modulate", "fog", ...), or NULL for any other value. */
const char *ge_ff_approx_name(uint32_t bit);

typedef struct GeFfPlan {
    uint8_t verdict;          /* GeFfVerdict */
    uint8_t bound;            /* GE_FF_APPROX: the largest difference per channel, in codes */
    uint8_t n_stages;
    uint8_t uses_fog_ramp;    /* the driver binds the fog ramp to TEXTURE1 */
    uint8_t alpha_test;       /* the GPU's alpha test is on */
    uint8_t alpha_func;       /* the GE's test numbering: 0 never .. 7 greater-or-equal */
    uint8_t alpha_ref;
    uint8_t alpha_mask;       /* the GE's alpha-test mask, applied to alpha and reference */
    uint32_t approx;          /* GE_FF_APPROX: GE_FF_APPROX_* bits */
    const char *reason;       /* GE_FF_SOFTWARE: the feature, e.g. "alpha_test_mask" */
    GeFfStage stage[GE_FF_MAX_STAGES];
} GeFfPlan;

/* Fill `plan` for `frag` on a GPU with `caps`. Always returns plan->verdict. */
int ge_ff_plan_fragment(const GeFfFragment *frag, const GeFfCaps *caps, GeFfPlan *plan);

/* The model's candidates for the hardware multiplier: x*y/255 rounded to nearest, x*y/255
 * truncated, and x*y/256 truncated. An interpolation rounds its whole sum the same way. */
typedef enum GeFfRounding {
    GE_FF_ROUND_NEAREST_255 = 0,
    GE_FF_ROUND_TRUNC_255 = 1,
    GE_FF_ROUND_SHIFT_8 = 2,
    GE_FF_ROUNDINGS = 3,
} GeFfRounding;

/* The inputs a plan's sources read, 0..255 per channel in r, g, b, a order. fog_factor is the
 * fog ramp's alpha at the fragment (255: no fog). */
typedef struct GeFfInputs {
    uint8_t primary[4];
    uint8_t texture0[4];
    uint8_t fog_factor;
} GeFfInputs;

/* Run `plan`'s stages on `in` with `rounding`; out is r, g, b, a. Returns 0 when the alpha test
 * rejects the fragment, else 1. A GE_FF_SOFTWARE plan, or one with more than GE_FF_MAX_STAGES
 * stages or a source outside GeFfSource, returns -1 and leaves out unchanged. */
int ge_ff_model_eval(const GeFfPlan *plan, const GeFfInputs *in, GeFfRounding rounding,
                     uint8_t out[4]);

#ifdef __cplusplus
}
#endif

#endif /* GE_FF_PLAN_H */
