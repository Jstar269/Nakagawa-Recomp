// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The fixed-function plan of the GE's fragment colour stage and its integer model (ff_plan.h). */
#include "ff_plan.h"

#include <string.h>

/* The largest difference, per channel in codes, between each approximation and the GE over
 * every input, under every GeFfRounding: measured by ge-scene-selftest's check 5
 * (tests/native/ge_scene_selftest.c), which fails when a bound is too small or larger than the
 * measurement. A doubled colour carries the product's
 * difference twice, plus the truncation of the GE's own halved division: 3 codes. */
#define FF_BOUND_MODULATE 1
#define FF_BOUND_MODULATE_DOUBLED 3
#define FF_BOUND_DECAL_RGBA 1
#define FF_BOUND_DECAL_RGBA_DOUBLED 3
#define FF_BOUND_BLEND 1
#define FF_BOUND_BLEND_DOUBLED 3
#define FF_BOUND_ALPHA_MODULATE 1
#define FF_BOUND_FOG 1

static GeFfCombiner ff_comb(GeFfFunc func, GeFfSource s0, GeFfOperand o0, GeFfSource s1,
                            GeFfOperand o1, GeFfSource s2, GeFfOperand o2, uint8_t scale) {
    GeFfCombiner c;
    c.func = (uint8_t)func;
    c.src[0] = (uint8_t)s0; c.src[1] = (uint8_t)s1; c.src[2] = (uint8_t)s2;
    c.op[0] = (uint8_t)o0; c.op[1] = (uint8_t)o1; c.op[2] = (uint8_t)o2;
    c.scale = scale;
    return c;
}

static GeFfCombiner ff_replace(GeFfSource s, GeFfOperand o) {
    return ff_comb(GE_FF_REPLACE, s, o, GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                   GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR, 1u);
}

static int ff_software(GeFfPlan *plan, const char *reason) {
    memset(plan, 0, sizeof *plan);
    plan->verdict = GE_FF_SOFTWARE;
    plan->reason = reason;
    return GE_FF_SOFTWARE;
}

const char *ge_ff_approx_name(uint32_t bit) {
    switch (bit) {
        case GE_FF_APPROX_MODULATE: return "modulate";
        case GE_FF_APPROX_DECAL_RGBA: return "decal_rgba";
        case GE_FF_APPROX_BLEND: return "blend";
        case GE_FF_APPROX_ALPHA_MODULATE: return "alpha_modulate";
        case GE_FF_APPROX_FOG: return "fog";
        case GE_FF_APPROX_DOUBLED: return "doubled";
        default: return NULL;
    }
}

/* Record an approximation, in the colour or the alpha channel's bound. The channels are
 * separate: a later stage carries an earlier difference of its own channel forward at most
 * unchanged and adds its own, so the colour and alpha bounds are each a sum over the stages that
 * touch that channel, and the plan's bound is the larger of the two. */
static void ff_approx(GeFfPlan *plan, uint32_t bit, int bound, int *channel_bound) {
    plan->verdict = GE_FF_APPROX;
    plan->approx |= bit;
    if (bound > *channel_bound) *channel_bound = bound;
}

int ge_ff_plan_fragment(const GeFfFragment *frag, const GeFfCaps *caps, GeFfPlan *plan) {
    memset(plan, 0, sizeof *plan);
    plan->verdict = GE_FF_EXACT;
    if (caps->stages < 1u || caps->stages > GE_FF_MAX_STAGES)
        return ff_software(plan, "combiner_stages");

    GeFfStage *s0 = &plan->stage[0];
    int rgb_bound = 0, alpha_bound = 0;
    plan->n_stages = 1u;
    if (frag->clear || !frag->textured) {
        /* ge.c shade: no texture in clear mode or without one; the vertex colour passes. */
        s0->rgb = ff_replace(GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR);
        s0->alpha = ff_replace(GE_FF_SRC_PRIMARY, GE_FF_OP_ALPHA);
    } else {
        const int rgba = (frag->tex_func & 0x100u) != 0u;
        const int dbl = (frag->tex_func & 0x10000u) != 0u;
        const uint8_t scale = dbl ? 2u : 1u;
        if (caps->texture_units < 1u) return ff_software(plan, "texture_units");
        if (scale > caps->max_scale) return ff_software(plan, "color_doubling");
        /* Alpha: the vertex alpha, or with GU_TCC_RGBA the texel's (replace) or the product. */
        GeFfCombiner alpha_mod = ff_comb(GE_FF_MODULATE, GE_FF_SRC_PRIMARY, GE_FF_OP_ALPHA,
                                         GE_FF_SRC_TEXTURE0, GE_FF_OP_ALPHA,
                                         GE_FF_SRC_PRIMARY, GE_FF_OP_ALPHA, 1u);
        GeFfCombiner alpha_vertex = ff_replace(GE_FF_SRC_PRIMARY, GE_FF_OP_ALPHA);
        switch (frag->tex_func & 7u) {
            case 1: /* decal: the texel over the vertex colour by texel alpha, or the texel alone */
                if (rgba) {
                    s0->rgb = ff_comb(GE_FF_INTERPOLATE, GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR,
                                      GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                      GE_FF_SRC_TEXTURE0, GE_FF_OP_ALPHA, scale);
                    ff_approx(plan, GE_FF_APPROX_DECAL_RGBA,
                              dbl ? FF_BOUND_DECAL_RGBA_DOUBLED : FF_BOUND_DECAL_RGBA, &rgb_bound);
                } else {
                    s0->rgb = ff_comb(GE_FF_REPLACE, GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR,
                                      GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                      GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR, scale);
                }
                s0->alpha = alpha_vertex;
                break;
            case 2: /* blend: the environment colour over the vertex colour by the texel colour */
                s0->rgb = ff_comb(GE_FF_INTERPOLATE, GE_FF_SRC_CONSTANT, GE_FF_OP_COLOR,
                                  GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                  GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR, scale);
                s0->constant[0] = (uint8_t)(frag->tex_env & 0xFFu);
                s0->constant[1] = (uint8_t)((frag->tex_env >> 8) & 0xFFu);
                s0->constant[2] = (uint8_t)((frag->tex_env >> 16) & 0xFFu);
                s0->constant[3] = 255u;
                ff_approx(plan, GE_FF_APPROX_BLEND, dbl ? FF_BOUND_BLEND_DOUBLED : FF_BOUND_BLEND,
                          &rgb_bound);
                s0->alpha = rgba ? alpha_mod : alpha_vertex;
                break;
            case 3: /* replace: the texel */
                s0->rgb = ff_comb(GE_FF_REPLACE, GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR,
                                  GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                  GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR, scale);
                s0->alpha = rgba ? ff_replace(GE_FF_SRC_TEXTURE0, GE_FF_OP_ALPHA) : alpha_vertex;
                break;
            case 4: case 5: case 6: case 7: /* add */
                s0->rgb = ff_comb(GE_FF_ADD, GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                  GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR,
                                  GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR, scale);
                s0->alpha = rgba ? alpha_mod : alpha_vertex;
                break;
            case 0: default: /* modulate */
                s0->rgb = ff_comb(GE_FF_MODULATE, GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR,
                                  GE_FF_SRC_TEXTURE0, GE_FF_OP_COLOR,
                                  GE_FF_SRC_PRIMARY, GE_FF_OP_COLOR, scale);
                ff_approx(plan, GE_FF_APPROX_MODULATE,
                          dbl ? FF_BOUND_MODULATE_DOUBLED : FF_BOUND_MODULATE, &rgb_bound);
                s0->alpha = rgba ? alpha_mod : alpha_vertex;
                break;
        }
        if (s0->alpha.func == GE_FF_MODULATE)
            ff_approx(plan, GE_FF_APPROX_ALPHA_MODULATE, FF_BOUND_ALPHA_MODULATE, &alpha_bound);
        if (dbl && (plan->approx & (GE_FF_APPROX_MODULATE | GE_FF_APPROX_DECAL_RGBA | GE_FF_APPROX_BLEND)))
            plan->approx |= GE_FF_APPROX_DOUBLED;
    }
    plan->bound = (uint8_t)(rgb_bound > alpha_bound ? rgb_bound : alpha_bound);

    if (frag->clear) return plan->verdict;

    /* ge.c shade: the alpha test, then fog (alpha untouched), then the colour test. */
    if (frag->color_test) return ff_software(plan, "color_test");
    if (frag->alpha_test) {
        const uint32_t func = frag->atest & 7u, mask = (frag->atest >> 16) & 0xFFu;
        /* never and always do not read alpha, so their mask is moot. */
        if (mask != 0xFFu && func > 1u && !caps->alpha_test_mask)
            return ff_software(plan, "alpha_test_mask");
        /* A test that reads alpha would see the approximate alpha, and a one-code difference
         * can turn a pass into a rejection: a missing fragment, which no bound describes. */
        if (func > 1u && alpha_bound > 0)
            return ff_software(plan, "alpha_test_approx_alpha");
        plan->alpha_test = 1u;
        plan->alpha_func = (uint8_t)func;
        plan->alpha_ref = (uint8_t)((frag->atest >> 8) & 0xFFu);
        plan->alpha_mask = (uint8_t)mask;
    }
    if (frag->fog) {
        if (caps->texture_units < 2u) return ff_software(plan, "fog");
        if (plan->n_stages >= caps->stages) return ff_software(plan, "combiner_stages");
        GeFfStage *sf = &plan->stage[plan->n_stages++];
        sf->rgb = ff_comb(GE_FF_INTERPOLATE, GE_FF_SRC_PREVIOUS, GE_FF_OP_COLOR,
                          GE_FF_SRC_CONSTANT, GE_FF_OP_COLOR,
                          GE_FF_SRC_TEXTURE1, GE_FF_OP_ALPHA, 1u);
        sf->alpha = ff_replace(GE_FF_SRC_PREVIOUS, GE_FF_OP_ALPHA);
        sf->constant[0] = (uint8_t)(frag->fog_color & 0xFFu);
        sf->constant[1] = (uint8_t)((frag->fog_color >> 8) & 0xFFu);
        sf->constant[2] = (uint8_t)((frag->fog_color >> 16) & 0xFFu);
        sf->constant[3] = 255u;
        plan->uses_fog_ramp = 1u;
        /* Fog changes the colour only: its difference adds to the colour's, not the alpha's. */
        int fog_bound = 0;
        ff_approx(plan, GE_FF_APPROX_FOG, FF_BOUND_FOG, &fog_bound);
        rgb_bound += fog_bound;
        plan->bound = (uint8_t)(rgb_bound > alpha_bound ? rgb_bound : alpha_bound);
    }
    return plan->verdict;
}

/* ---- the PC model ---- */

static int ff_mul(int x, int y, GeFfRounding r) {
    int p = x * y;
    switch (r) {
        case GE_FF_ROUND_TRUNC_255: return p / 255;
        case GE_FF_ROUND_SHIFT_8: return p >> 8;
        case GE_FF_ROUND_NEAREST_255: default: return (p + 127) / 255;
    }
}

static int ff_lerp(int a, int b, int c, GeFfRounding r) {
    int sum = a * c + b * (255 - c);
    switch (r) {
        case GE_FF_ROUND_TRUNC_255: return sum / 255;
        case GE_FF_ROUND_SHIFT_8: return sum >> 8;
        case GE_FF_ROUND_NEAREST_255: default: return (sum + 127) / 255;
    }
}

/* Operand `op` of source value `s` for channel `ch` (0..2 colour, 3 the alpha combiner). */
static int ff_operand(const uint8_t s[4], uint8_t op, int ch) {
    int colour = ch == 3 ? s[3] : s[ch];
    switch (op) {
        case GE_FF_OP_ONE_MINUS_COLOR: return 255 - colour;
        case GE_FF_OP_ALPHA: return s[3];
        case GE_FF_OP_ONE_MINUS_ALPHA: return 255 - s[3];
        case GE_FF_OP_COLOR: default: return colour;
    }
}

static int ff_combine(const GeFfCombiner *c, const uint8_t *const srcs[5], int ch, GeFfRounding r) {
    int a = ff_operand(srcs[c->src[0]], c->op[0], ch);
    int b = ff_operand(srcs[c->src[1]], c->op[1], ch);
    int x = ff_operand(srcs[c->src[2]], c->op[2], ch);
    int v;
    switch (c->func) {
        case GE_FF_MODULATE: v = ff_mul(a, b, r); break;
        case GE_FF_ADD: v = a + b; break;
        case GE_FF_INTERPOLATE: v = ff_lerp(a, b, x, r); break;
        case GE_FF_REPLACE: default: v = a; break;
    }
    if (v > 255) v = 255;
    v *= c->scale ? c->scale : 1;
    return v > 255 ? 255 : v;
}

static int ff_alpha_pass(uint8_t func, int a, int ref) {
    switch (func & 7u) {
        case 0: return 0;
        case 1: return 1;
        case 2: return a == ref;
        case 3: return a != ref;
        case 4: return a < ref;
        case 5: return a <= ref;
        case 6: return a > ref;
        case 7: default: return a >= ref;
    }
}

/* A combiner the evaluator can run: each source names one of its five tables. */
static int ff_combiner_valid(const GeFfCombiner *c) {
    for (int k = 0; k < 3; k++)
        if (c->src[k] > GE_FF_SRC_PREVIOUS) return 0;
    return 1;
}

int ge_ff_model_eval(const GeFfPlan *plan, const GeFfInputs *in, GeFfRounding rounding,
                     uint8_t out[4]) {
    if (plan->verdict == GE_FF_SOFTWARE || plan->n_stages > GE_FF_MAX_STAGES) return -1;
    for (uint8_t i = 0; i < plan->n_stages; i++)
        if (!ff_combiner_valid(&plan->stage[i].rgb) || !ff_combiner_valid(&plan->stage[i].alpha)) return -1;
    const uint8_t texture1[4] = { 0u, 0u, 0u, in->fog_factor };
    uint8_t previous[4];
    memcpy(previous, in->primary, sizeof previous);
    for (uint8_t i = 0; i < plan->n_stages && i < GE_FF_MAX_STAGES; i++) {
        const GeFfStage *st = &plan->stage[i];
        const uint8_t *const srcs[5] = { in->primary, in->texture0, texture1, st->constant, previous };
        uint8_t next[4];
        for (int ch = 0; ch < 3; ch++) next[ch] = (uint8_t)ff_combine(&st->rgb, srcs, ch, rounding);
        next[3] = (uint8_t)ff_combine(&st->alpha, srcs, 3, rounding);
        memcpy(previous, next, sizeof previous);
    }
    memcpy(out, previous, 4u);
    /* The GE masks both the alpha and the reference before it compares them. */
    if (plan->alpha_test &&
        !ff_alpha_pass(plan->alpha_func, previous[3] & plan->alpha_mask, plan->alpha_ref & plan->alpha_mask))
        return 0;
    return 1;
}
