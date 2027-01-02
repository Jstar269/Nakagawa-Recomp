// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
//
/*
 * GeState/GeVtx were moved here verbatim from ge.c so the optional GPU rasterizer
 * (src/rt/gpu_sdl3vk/ge_gpu.c) can read the live GE state without duplicating it.
 * ge.c remains the only writer of the state and the arbiter of GE semantics; the GPU
 * backend registers hooks at runtime (ge_set_gpu_hooks) and ge.c stays byte-identical
 * in behaviour when no hooks are registered (the GDI build never registers any).
 */
#ifndef GE_SHARED_H
#define GE_SHARED_H

#include <math.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t base, offset;    /* GE_BASE raw data and GE_OFFSETADDR << 8 */
    uint32_t fbp, fbw, fbfmt; /* framebuffer ptr/stride/format (0=5650,1=5551,2=4444,3=8888) */
    uint32_t zbp, zbw;
    uint32_t vaddr, iaddr;
    uint32_t vtype;           /* vertex type bits */
    int scis_x1, scis_y1, scis_x2, scis_y2;
    int ztest_enable, zwrite_disable, cull_enable;
    uint32_t ztest, cull, minz, maxz;
    /* GE_CLIPENABLE (0x1C): PPSSPP's "depth clip" flag. OFF (common case): any vertex whose
     * screen x/y/z falls outside the 4096x4096x65536 grid, or whose z/w passes +-1, drops the
     * WHOLE triangle. ON: z clamps instead and only all-3-outside-same-side drops. */
    uint32_t depth_clip;
    /* Matrices: column-major. World/View are 4×3 (12 floats), Proj is 4×4 (16 floats).
     * *_num is the auto-increment write cursor set by *MATRIXNUMBER commands. */
    float world[12], view[12], proj[16];
    int world_num, view_num, proj_num;
    float bone[96];                          /* 8 bone matrices, 4x3 each (skinning) */
    int bone_num;
    float morph_weight[8];                   /* GE_MORPHWEIGHT0..7 */
    /* Viewport: raw 24-bit float mantissa words from VIEWPORTXSCALE..VIEWPORTZCENTER. */
    uint32_t viewport_raw[6];   /* [0]=XS [1]=YS [2]=ZS [3]=XC [4]=YC [5]=ZC */
    uint32_t offsetx, offsety;  /* sub-pixel offset (pixels = (raw&0xFFFF)/16.0) */
    uint32_t material;        /* flat material/ambient colour (0x00BBGGRR) */
    int material_alpha, material_alpha_set, material_set;
    int tex_enable, tex_swizzle, clear;
    uint32_t clear_mode;
    int blend_enable;
    uint32_t blend_mode, blend_fixa, blend_fixb;
    /* Fragment tests. PSP stencil is stored in the destination alpha channel; the
     * three stencil ops are packed as sfail | zfail<<8 | zpass<<16. */
    int stencil_enable; uint32_t stencil_test, stencil_op;
    int color_test_enable; uint32_t color_test, color_ref, color_test_mask;
    int logic_op_enable; uint32_t logic_op;
    int line_aa;              /* ANTIALIASENABLE (0x25) bit 0: antialiased lines (ge.c draw_line_vtx) */
    uint32_t tex_addr, tex_bufw, tex_fmt;   /* level-0 texture base / stride(texels) / PSM */
    uint32_t tex_wrap, tex_func, tex_env, tex_filter;
    int tex_w, tex_h;                        /* texture dimensions (from TEXSIZE log2) */
    /* Mip levels 1-7 (index = level - 1), decoded like level 0's TEXADDR/TEXBUFWIDTH/TEXSIZE.
     * Sizes stay log2 so a level never written reads as the 1x1 a zero TEXSIZE word gives. */
    uint32_t tex_mip_addr[7], tex_mip_bufw[7];
    uint8_t tex_mip_wlog2[7], tex_mip_hlog2[7];
    uint32_t tex_max_level;                  /* TEXMODE bits 16-18: highest level sampled */
    uint32_t tex_multi_clut;                 /* TEXMODE bit 8: per-level CLUT offset (#2031) */
    uint32_t tex_level_mode;                 /* TEXLEVEL bits 0-1: 0 auto, 1 constant, 2 slope */
    float tex_lod_bias;                      /* TEXLEVEL bits 16-23: signed 4.4 level bias */
    float tex_lod_slope;                     /* TEXLODSLOPE */
    uint32_t clut_addr, clut_fmt;            /* palette base and format word */
    /* Internal CLUT RAM, captured at GE_LOADCLUT like the hardware. Games reuse the staging
     * buffer right after LOADCLUT, so sampling the palette live from memory reads garbage. */
    uint8_t clutram[2048];
    /* Texture coordinate transform (transform-mode only; through-mode UV are raw texels). */
    float tex_scale_u, tex_scale_v, tex_off_u, tex_off_v;
    uint32_t tex_map_mode;                   /* bits0-1: 0=UV 1=tex matrix 2=envmap; bits8-9: proj source */
    uint32_t tex_shade_ls;                   /* envmap: light indices (bits0-1, 8-9) */
    float tgen[12];                          /* texgen matrix, 4x3 column-major like world/view */
    int tgen_num;
    /* Alpha test: atest = func | ref<<8 | mask<<16 (funcs match ztest_px order). */
    int atest_enable; uint32_t atest;
    /* Fog: colour = mix(fog_color, frag, clamp01((view_z + fog_end) * fog_slope)). */
    int fog_enable; float fog_end, fog_slope; uint32_t fog_color;
    /* Shading: 1 = gouraud (default), 0 = flat (provoking vertex = last). */
    int shade_gouraud;
    /* Lighting (transform-mode, per-vertex). Lights are in world space. */
    int lighting_enable, light_on[4], reverse_normal, light_mode;
    uint32_t light_type[4];                  /* bits0-1 comp, bits8-9 type */
    float light_pos[4][3], light_dir[4][3], light_att[4][3];
    float light_spot_exp[4], light_spot_cut[4];
    uint32_t light_acol[4], light_dcol[4], light_scol[4];
    uint32_t amb_color; int amb_alpha;
    uint32_t mat_emissive, mat_diffuse, mat_specular, mat_update;
    float spec_coef;
    /* Dither: 4x4 signed offsets applied to RGB before packing to 16-bit formats. */
    int dither_enable; int8_t dith[4][4];
    /* Patch tessellation state. */
    uint32_t patch_division, patch_primitive, patch_facing;
    int patch_cull_enable;
    /* Write masks: bits set = write-disabled (per PSP semantics). */
    uint32_t mask_rgb; int mask_alpha;
    /* Bumped on every GE_LOADCLUT: lets the GPU backend detect palette changes without
     * hashing clutram per draw. */
    uint32_t clut_gen;
    /* Block transfer (GE_TRANSFER*): raw command words; decoded at GE_TRANSFERSTART with
     * PPSSPP's accessor masks. The GPU backend reads these on flush("xfersrc") to know
     * which guest range is about to be read. */
    uint32_t xf_src, xf_srcw, xf_dst, xf_dstw, xf_spos, xf_dpos, xf_size;
    float last_uv[2], last_normal[3];   /* vertex inputs before scaling, reversal or skinning */
    uint32_t region_start;                   /* REGION1, before the destination shift */
} GeState;

/* Mip levels are sampled (#1373) when TEXFILTER's minification field names a mipmap filter
 * (bit 2: GU_{NEAREST,LINEAR}_MIPMAP_{NEAREST,LINEAR}) and TEXMODE's highest level is above
 * 0, in every TEXLEVEL mode: automatic (0), constant (1), slope (2), and the unused mode 3,
 * which a PSP-3000 treats as constant (PSP-GE-MIP-001 m3-b2, m3-b0-4x). The software
 * sampler (ge.c tex_detail16) and the Vulkan texture cache (gpu_sdl3vk/ge_gpu.c) share this
 * one rule so the two GE paths turn mip levels on for the same states. */
/* Bytes per row of a linear (unswizzled) texture whose buffer width is `bufw` texels of
 * `bits` bits: whole 16-byte lines, the width's bytes rounded down to a multiple of 16 and at
 * least one line (PSP-GE-RASTER-001 tx-c4-4444, tx-c4-bw48, tx-c4-bw64, tx-c8-bw24,
 * tx-8888-bw20). */
static inline uint32_t ge_tex_row_bytes(uint32_t bufw, uint32_t bits) {
    uint32_t bytes = ((bufw * bits) >> 3) & ~15u;
    return bytes ? bytes : 16u;
}

static inline int ge_tex_mip_active(const GeState *g) {
    return (g->tex_filter & 4u) != 0u && g->tex_max_level > 0u;
}

/* The GE's level arithmetic, measured on a PSP-3000 (PSP-GE-MIP-001, #1373; all 66 of its
 * cells, docs/HARDWARE_ORACLE.md). A level of detail is an integer in 1/16 levels. Its
 * logarithm is the float's exponent and top four mantissa bits, log2(1 + m) taken as m:
 * 1.5 and 3 texels per pixel give 0.5 and 1.5 levels, not 0.585 and 1.585. The sign bit is
 * dropped and 0 gives -2032. */
static inline int ge_lod_log16(float f) {
    union { float f; uint32_t u; } bits = { f };
    return (int)((bits.u >> 19) & 0xFFFu) - 127 * 16;
}

/* The numerator of a triangle's automatic level of detail (ge.c raster_tri_lod_span,
 * PSP-GE-MIP-001): the largest |screen gradient| of u * q and v * q. w0 and w1 are the weights of
 * the vertices VA and VB, `_dx` and `_dy` their change per pixel; `_ac` and `_bc` are VA's and VB's
 * value minus VC's. ge.c and the Vulkan backend both take it from here. */
static inline float ge_tri_lod_rho(float w0_dx, float w1_dx, float w0_dy, float w1_dy,
                                   float u_ac, float u_bc, float v_ac, float v_bc) {
    const float u_dx = fabsf(w0_dx * u_ac + w1_dx * u_bc), u_dy = fabsf(w0_dy * u_ac + w1_dy * u_bc);
    const float v_dx = fabsf(w0_dx * v_ac + w1_dx * v_bc), v_dy = fabsf(w0_dy * v_ac + w1_dy * v_bc);
    return fmaxf(fmaxf(u_dx, u_dy), fmaxf(v_dx, v_dy));
}

/* The level and blend weight (in 1/16) a level of detail selects with highest level `max`.
 * Up to 0 it is level 0. TEXFILTER bit 1 off (GU_*_MIPMAP_NEAREST) takes the nearest level,
 * one half rounding up (c-b0f8); on (GU_*_MIPMAP_LINEAR) it blends level detail16 >> 4 with
 * the next by detail16 & 15 (cl-b0f1, cl-b6ff). The highest level clamps both, with no blend
 * (cl-b7f8, cl-max2-b2f8). */
static inline void ge_tex_level_pick(int detail16, uint32_t tex_filter, uint32_t max,
                                     uint32_t *level, int *frac) {
    *level = 0u;
    *frac = 0;
    if (detail16 <= 0) return;
    if (tex_filter & 2u) {
        *level = (uint32_t)(detail16 >> 4);
        *frac = detail16 & 15;
    } else {
        *level = (uint32_t)((detail16 + 8) >> 4);
    }
    if (*level >= max) {
        *level = max;
        *frac = 0;
    }
}

/* The PSP's bilinear filter on one channel: the four texels a (left) and b of the upper row, c and d of the
 * lower, at the weights fx and fy of the right and the lower ones in 1/16. Each row's pair is mixed and
 * truncated to 8 bits first, then the two results are mixed and truncated again (PSP-GE-EXACT-006 quad-*, #6099:
 * eight pictures of 65536 pixels; one truncation at the end is up to 1 too bright). */
static inline int ge_bilinear_mix(int a, int b, int c, int d, int fx, int fy) {
    const int top = (a * (16 - fx) + b * fx) >> 4, bottom = (c * (16 - fx) + d * fx) >> 4;
    return (top * (16 - fy) + bottom * fy) >> 4;
}

/* The texture function (TEXFUNC, 0xC9): a textured fragment's colour from the vertex colour
 * `v`, the texel `t` and the environment colour `tex_env` (TEXENVCOLOR, 0xCA), each 0..255 per
 * channel, in r, g, b, a order. TEXFUNC bits 0-2 pick the function (0 modulate, 1 decal,
 * 2 blend, 3 replace, 4-7 add), bit 8 takes alpha from the texture (GU_TCC_RGBA) and bit 16
 * doubles the colour. Each channel of `out` is clamped to 0..255. ge.c's software fragment
 * stage and the fixed-function plan's comparison (src/rt/gpu_fixed/ff_plan.h) use this one
 * definition. */
static inline int ge_clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

static inline void ge_tex_func_apply(uint32_t tex_func, uint32_t tex_env, const int v[4],
                                     const int t[4], int out[4]) {
    const int rgba = (tex_func & 0x100u) != 0u;
    const int dbl = (tex_func & 0x10000u) != 0u;
    const int vr = v[0], vg = v[1], vb = v[2], va = v[3];
    const int tr = t[0], tg = t[1], tb = t[2], ta = t[3];
    int r, g, b, a;
    switch (tex_func & 7u) {
        case 1: /* decal */
            if (rgba) {
                int inva = 255 - ta, div = dbl ? 128 : 256;
                r = ((vr + 1) * inva + (tr + 1) * ta) / div;
                g = ((vg + 1) * inva + (tg + 1) * ta) / div;
                b = ((vb + 1) * inva + (tb + 1) * ta) / div;
            } else { r = dbl ? tr * 2 : tr; g = dbl ? tg * 2 : tg; b = dbl ? tb * 2 : tb; }
            a = va; break;
        case 2: { /* blend */
            int er = (int)(tex_env & 0xFFu), eg = (int)((tex_env >> 8) & 0xFFu);
            int eb = (int)((tex_env >> 16) & 0xFFu), div = dbl ? 128 : 256;
            r = ((255 - tr) * vr + tr * er + 255) / div;
            g = ((255 - tg) * vg + tg * eg + 255) / div;
            b = ((255 - tb) * vb + tb * eb + 255) / div;
            a = rgba ? ((va + 1) * ta / 256) : va; break;
        }
        case 3: /* replace */
            r = dbl ? tr * 2 : tr; g = dbl ? tg * 2 : tg; b = dbl ? tb * 2 : tb; a = rgba ? ta : va; break;
        case 4: case 5: case 6: case 7: /* add */
            r = vr + tr; g = vg + tg; b = vb + tb;
            if (dbl) { r *= 2; g *= 2; b *= 2; }
            a = rgba ? ((va + 1) * ta / 256) : va; break;
        case 0: default: /* modulate */
            r = (vr + 1) * (dbl ? tr * 2 : tr) / 256;
            g = (vg + 1) * (dbl ? tg * 2 : tg) / 256;
            b = (vb + 1) * (dbl ? tb * 2 : tb) / 256;
            a = rgba ? ((va + 1) * ta / 256) : va; break;
    }
    out[0] = ge_clamp8(r); out[1] = ge_clamp8(g); out[2] = ge_clamp8(b); out[3] = ge_clamp8(a);
}

/* Fog on one colour channel `c` toward the fog colour's channel `fog_c` (FOGCOLOR, 0xCF). The
 * factor `fog` is the fragment's fog value times 256, truncated, at most 255 (255: no fog), and
 * the mix is ((c + 1) fog + (fog_c + 1)(255 - fog)) / 256, truncated (PSP-GE-RASTER-001 fog-*).
 * Alpha is not fogged. */
static inline int ge_fog_mix(int c, int fog_c, int fog) {
    return ((c + 1) * fog + (fog_c + 1) * (255 - fog)) >> 8;
}

/* The alpha test's comparison (ALPHATEST, 0xDB: func | ref << 8 | mask << 16): whether alpha
 * `a` passes. Both alpha and the reference are masked first. */
static inline int ge_alpha_test_compare(uint32_t atest, int a) {
    int mask = (int)((atest >> 16) & 0xFFu);
    int ref = (int)((atest >> 8) & 0xFFu) & mask;
    int av = a & mask;
    switch (atest & 7u) {
        case 0: return 0;
        case 1: return 1;
        case 2: return av == ref;
        case 3: return av != ref;
        case 4: return av < ref;
        case 5: return av <= ref;
        case 6: return av > ref;
        case 7: return av >= ref;
        default: return 1;
    }
}

/* A rasterized vertex: screen position, reciprocal clip-w (for persp-correct interp), UV,
 * colour, and per-vertex fog factor (1 = no fog). In transform mode u/v are stored
 * pre-multiplied by rw (texel coords over w). */
/* TEXSIZE may declare a side of up to 32768 texels. The coordinates follow the declared size, but
 * the GE reads at most 512 texels a side: a clamped axis repeats texel 511 past it (the public
 * pspautotests recording gpu/textures/size, #5675), and a repeating axis takes the index's low nine
 * bits. Both are what a side of 512 gives the same texel coordinate, so a backend may hold this
 * many texels and sample them with the unchanged coordinate. */
#define GE_TEX_FETCH_MAX 512
static inline int ge_tex_fetch_size(int size) { return size > GE_TEX_FETCH_MAX ? GE_TEX_FETCH_MAX : size; }

typedef struct GeVtx {
    float x, y, z, rw; float u, v; float fog; int r, g, b, a;
    /* 1: a projected texture coordinate (texture map mode 1, TEXGENMATRIX). Its u and v are then
     * s and t in texels over w, not yet divided by the matrix's q, and rq is q over w: each pixel
     * divides by the interpolated rq instead of rw (ge_tex_divide). 0: u and v are over rw. */
    int proj;
    float rq;
    uint32_t highlight;   /* 0x00BBGGRR: the light LIGHTMODE 1 adds after the texture function; 0 otherwise */
} GeVtx;

/* The texel coordinate of one pixel, from the u, v and divisor interpolated there (rq of a
 * projected coordinate, else rw). The PSP divides s and t by q at every pixel, and where q is zero
 * or below it takes the last texel of the texture. Evidence: the public pspautotests recording
 * gpu/texmtx/negq (#5673), not a measurement of this project; PPSSPP agrees with it. */
static inline void ge_tex_divide(int proj, float d, int tex_w, int tex_h, float *u, float *v) {
    if (proj && !(d > 0.0f)) {
        *u = (float)tex_w - 0.5f;
        *v = (float)tex_h - 0.5f;
    } else if (d != 0.0f) {
        *u /= d;
        *v /= d;
    }
}

/* The divisor of a transform-mode sprite's corner. A sprite is divided at its two corners and runs
 * linearly between them; how a PSP divides a projected one is unmeasured. A q of 0 counts as 1. */
static inline float ge_vtx_corner_div(const GeVtx *v) {
    if (v->proj && v->rq != 0.0f) return v->rq;
    return v->rw != 0.0f ? v->rw : 1.0f;
}

/* The highlight t of the way from a to b, each channel truncated like a vertex colour's. */
static inline uint32_t ge_highlight_lerp(uint32_t a, uint32_t b, float t) {
    if (a == b) return a;
    uint32_t out = 0u;
    for (int sh = 0; sh < 24; sh += 8) {
        const int ca = (int)((a >> sh) & 0xFFu), cb = (int)((b >> sh) & 0xFFu);
        out |= (uint32_t)(int)((float)ca + (float)(cb - ca) * t) << sh;
    }
    return out;
}

/* The one fail-closed rule for a vertex that is about to be rasterized, shared by the
 * software rasterizer (ge.c) and the Vulkan rasterizer (gpu_sdl3vk/ge_gpu.c) so the two
 * GE paths cannot disagree: a vertex whose screen position or reciprocal clip-w is not
 * finite drops its primitive instead of being rasterized.
 *
 * Why it must be explicit: every primitive-acceptance comparison in the GE is false
 * against NaN (a NaN is neither <, == nor > anything), so a non-finite vertex would be
 * accepted and then rasterized with NaN edge functions - unbounded garbage coverage,
 * and on the GPU a NaN gl_Position whose fixed-function clipper verdict is undefined.
 * The PSP's own answer for such a vertex is NOT_MEASURED (see docs/HARDWARE_ORACLE.md),
 * so the primitive is dropped and counted rather than given an invented screen result.
 *
 * Scope: this is the check that belongs at the capture seam, where the clip-space
 * position has already been projected away. The stronger per-vertex verdict - the clip
 * position, the projected screen position AND the lit colour (CVtx::nf in ge.c) - is
 * only available upstream, because GeVtx carries the lit colour already packed to
 * 8 bits per channel; ge.c applies it before the seam and drops the primitive there.
 * Texcoords are deliberately NOT part of the rule: a game may leave an infinite texgen
 * matrix in place to force a constant s/t, exactly as it may leave infinite fog
 * coefficients, so covering them would reject legal guest state. */
/* 1 when the screen position (x, y, z) and the reciprocal clip-w (rw = 1/w) are all finite. */
static inline int ge_vtx_finite(const GeVtx *v) {
    return isfinite(v->x) && isfinite(v->y) && isfinite(v->z) && isfinite(v->rw);
}

/* ---- Where the corner of a triangle or sprite goes on the grid of sixteenths of a pixel (#5832) ----
 * Measured on a PSP-3000 (PSP-GE-FAMILY-003, docs/HARDWARE_ORACLE.md): 48 cells of left, top, right
 * and bottom edges, triangles and sprites, through mode and transform mode with w 1, viewport centres 1000,
 * 2048 and 3000 and a negative scale.
 *   - Through mode: a corner is rounded down to a sixteenth (ge_corner_snap).
 *   - Transform mode: ge_corner_axis, once for x and once for y.
 *   - A pixel is lit when its centre is not before the left or top edge and lies before the right or bottom
 *     one, except that the left edge of a sprite still lights a pixel whose centre it is one sixteenth past
 *     (ge_sprite_columns).
 * Not measured:
 *   - the texel in a sprite's extra column and the coverage of sprites with w other than 1;
 *   - the corners of a curved patch, drawn here as triangles with this rule;
 *   - 2D drawn as transform-mode triangles through an orthographic projection. A PSP's matrix product and the
 *     texel it samples there are not in the record. Here about half of the whole-pixel corners fall a hair
 *     short, are cut to a sixteenth beside their pixel and take the texture with them: the same pixels are
 *     lit, but a 1:1 texture with linear filtering gets softer there (ge.c's sprites keep it exact). */

/* Does a sprite turn its texture by 90 degrees? It does when its first vertex is the top right or
 * the bottom left corner on the screen: u then runs down the sprite, from the first vertex's row to
 * the second's, and v across it. From the top left or the bottom right corner u runs across and v
 * down. Both renderers follow it, in through and transform mode (#5668).
 * PSP recording: pspautotests gpu/textures/rotate.expected (all four corner orders; nearest filter). */
static inline int ge_sprite_turned(const GeVtx *p0, const GeVtx *p1) {
    return (p0->x < p1->x && p0->y > p1->y) || (p0->x > p1->x && p0->y < p1->y);
}

static inline uint32_t ge_float_bits(float f) { uint32_t b; memcpy(&b, &f, sizeof b); return b; }
static inline float ge_bits_float(uint32_t b) { float f; memcpy(&f, &b, sizeof f); return f; }
/* frexpf's exponent e of f >= 0, which lies in [2^(e-1), 2^e), kept from -100 to 100; and 2^e. Cheaper than libm's. */
static inline int ge_exponent(float f) {
    const int e = (int)(ge_float_bits(f) >> 23) - 126;
    return e < -100 ? -100 : e > 100 ? 100 : e;
}
static inline float ge_pow2(int e) { return ge_bits_float((uint32_t)(e + 127) << 23); }

/* `from_centre`, the position times the viewport's scale, is added to the viewport's centre with 16
 * significant bits, which cuts it off (towards the centre) at the last bit of the larger of the two, and the
 * sum is rounded down to a sixteenth. With a centre from 2048 to 4095 that bit is a sixteenth itself. */
static inline float line_end_grid(float from_centre, float centre) {
    const float larger = fmaxf(fabsf(from_centre), fabsf(centre));
    const float bit = ge_pow2(ge_exponent(larger) - 16);
    return floorf((truncf(from_centre / bit) * bit + centre) * 16.0f) / 16.0f;
}

/* PSP-GE-EXACT-009 (#5832). The leading 16 bits of w select a piece and a position
 * on it. The result can be 65536. Outside 2^-8 to 2^9 the same rule is unmeasured. */
static inline float ge_corner_rw(float w) {
    static const struct { unsigned base, slope; } piece[128] = {
        {131072, 254}, {130055, 250}, {129054, 246}, {128071, 243}, {127099, 239}, {126143, 235},
        {125203, 232}, {124274, 228}, {123361, 225}, {122461, 222}, {121574, 219}, {120700, 216},
        {119836, 212}, {118986, 209}, {118150, 207}, {117323, 204}, {116508, 201}, {115704, 198},
        {114913, 196}, {114130, 193}, {113358, 190}, {112599, 188}, {111847, 185}, {111107, 183},
        {110375, 180}, {109654, 178}, {108943, 176}, {108239, 173}, {107545, 171}, {106861, 169},
        {106184, 167}, {105517, 165}, {104858, 163}, {104206, 161}, {103563, 159}, {102927, 157},
        {102300, 155}, {101680, 153}, {101067, 151}, {100463, 150}, { 99865, 148}, { 99273, 146},
        { 98689, 144}, { 98113, 143}, { 97542, 141}, { 96977, 139}, { 96421, 138}, { 95869, 136},
        { 95326, 135}, { 94786, 133}, { 94255, 132}, { 93727, 130}, { 93207, 129}, { 92691, 127},
        { 92182, 126}, { 91680, 125}, { 91180, 123}, { 90688, 122}, { 90201, 121}, { 89717, 119},
        { 89240, 118}, { 88769, 117}, { 88302, 116}, { 87838, 114}, { 87381, 113}, { 86928, 112},
        { 86481, 111}, { 86037, 110}, { 85599, 109}, { 85164, 108}, { 84732, 106}, { 84307, 105},
        { 83885, 104}, { 83468, 103}, { 83055, 102}, { 82646, 101}, { 82241, 100}, { 81839,  99},
        { 81442,  98}, { 81049,  97}, { 80659,  96}, { 80275,  96}, { 79892,  95}, { 79513,  94},
        { 79138,  93}, { 78766,  92}, { 78398,  91}, { 78033,  90}, { 77673,  90}, { 77315,  89},
        { 76960,  88}, { 76608,  87}, { 76260,  86}, { 75914,  85}, { 75574,  85}, { 75234,  84},
        { 74898,  83}, { 74564,  82}, { 74236,  82}, { 73908,  81}, { 73584,  80}, { 73264,  80},
        { 72944,  79}, { 72628,  78}, { 72316,  78}, { 72005,  77}, { 71697,  76}, { 71393,  76},
        { 71090,  75}, { 70789,  74}, { 70493,  74}, { 70197,  73}, { 69906,  73}, { 69615,  72},
        { 69327,  71}, { 69042,  71}, { 68759,  70}, { 68479,  70}, { 68200,  69}, { 67925,  69},
        { 67650,  68}, { 67378,  67}, { 67109,  67}, { 66841,  66}, { 66577,  66}, { 66313,  65},
        { 66052,  65}, { 65793,  64},
    };
    if (!isnormal(w)) return 1.0f / w;
    const unsigned bits = ge_float_bits(fabsf(w));
    const unsigned k = (bits >> 16) & 127, j = (bits >> 8) & 255;
    const unsigned r = (64 * piece[k].base + 63 - piece[k].slope * j) >> 7;
    return copysignf(ldexpf((float)r, 127 - (int)(bits >> 23) - 16), w);
}

/* Cut the exact product before a float can round it up across the last kept bit. */
static inline double ge_cut16(double x) {
    uint64_t bits;
    memcpy(&bits, &x, sizeof bits);
    bits &= ~((1ull << 37) - 1);   /* keep 15 of the 52 fraction bits */
    memcpy(&x, &bits, sizeof x);
    return x;
}

static inline float ge_viewport_product(float x, float rw, float scale) {
    return (float)ge_cut16(ge_cut16((double)x * rw) * scale);
}

static inline float ge_corner_axis(float x, float rw, float scale, float centre) {
    return line_end_grid(ge_viewport_product(x, rw, scale), centre);
}

/* pspautotests gpu/depth/transformprecision. Keep 16 significant bits at each step.
 * The viewport add aligns both operands before cancellation (ge_float24.c). */
static inline float ge_f24(float x) {
    return ge_bits_float(ge_float_bits(x) & ~255u);
}

static inline float ge_f24_add(float a, float b) {
    const float bit = ge_pow2(ge_exponent(fmaxf(fabsf(a), fabsf(b))) - 16);
    return ge_f24((truncf(a / bit) + truncf(b / bit)) * bit);
}

static inline float ge_mapped_depth(float z, float w, float scale, float centre) {
    return ge_f24_add(ge_viewport_product(ge_f24(z), ge_corner_rw(w), scale), centre);
}

/* The depth with all that the PSP cuts off, for a renderer that compares it (g_ge_whole_depth). */
static inline float ge_whole_depth(float z, float w, float scale, float centre) {
    const float inv_w = 1.0f / w, ndc = z * inv_w, scaled = ndc * scale;
    return scaled + centre;
}

/* ---- What a PSP interpolates over a triangle, in whole numbers (PSP-GE-EXACT-006, #6099) ----
 * Positions are in sixteenths of a pixel. Each attribute starts at an end of the long edge and takes
 * one step per pixel across and one down. A step is not exact, so a pixel far from that corner can be one lower.
 *   - A colour's steps are rounded down to 1/1024. All 1,567 pixels of the measured triangle, wound both ways, and the six
 *     ramps agree. A value below 0 is 0.
 *   - u/w, v/w and 1/w are held in 15 bits, counted from the top bit of the largest of the three corners, and cut off; their
 *     steps have 10 bits more, rounded down. The value at a pixel is cut to the 15 bits again, and 1/w is inverted before
 *     it multiplies. Case 289 reaches equal w, ratios up to 1000 and coordinates 100 textures outside [0,1].
 * Beyond that and for projected textures we keep the floating-point interpolation.
 * Case 289 is the probe ge-exact-steps, PSP-GE-EXACT-007. It measured which end of the long edge a plane starts at, this
 * wider range, and the cut of a coordinate to sixteenths towards 0 (ge.c raster_tri). */
typedef struct GePlane { uint64_t at, dx, dy; } GePlane;   /* two's complement: a product may wrap, the sum does not */
typedef struct GeTriGrid { long long x[3], y[3], area2; double inv; int first; } GeTriGrid;   /* area2 > 0 */

/* Case 289. Start at the left end if the middle corner is on the right. Only one measured triangle
 * has it on the left. #6244 measured a level bottom edge. A level top edge
 * with the bottom corner farther left remains unmeasured. */
static inline GeTriGrid ge_tri_grid(long long ax, long long ay, long long bx, long long by, long long cx, long long cy, long long area2) {
    GeTriGrid g = { { ax, bx, cx }, { ay, by, cy }, area2, 1.0 / (double)area2, 0 };
    int top = 0, bottom = 0;
    for (int i = 1; i < 3; i++) {
        if (g.y[i] < g.y[top]) top = i;
        if (g.y[i] > g.y[bottom]) bottom = i;
    }
    const int mid = 3 - top - bottom;
    if (g.y[mid] == g.y[top]) g.first = g.x[mid] < g.x[top] ? mid : top;
    else if (g.y[mid] == g.y[bottom]) {
        if (g.x[mid] < g.x[bottom]) bottom = mid;
        g.first = g.x[top] <= g.x[bottom] ? top : bottom;
    } else {
        /* Positive winding puts the middle corner on the right if it follows the top. */
        const int right = (top + 1) % 3 == mid;
        g.first = (right ? g.x[top] <= g.x[bottom] : g.x[top] >= g.x[bottom]) ? top : bottom;
    }
    return g;
}

/* PSP-GE-EXACT-009: cut 1/area to 16 bits for UVQ. 17 and 18 also fit.
 * Keep exact division for colour: 16 bits breaks pspautotests exact/planes[14]. */
static inline long long ge_plane_step(const GeTriGrid *g, long long n, int colour) {
    if (!colour) return (long long)floor((double)n * ge_cut16(g->inv));
    /* Correct a possible rounding error at a whole number. */
    long long d = (long long)((double)n * g->inv);
    const long long left = n - d * g->area2;
    return d + (left >= g->area2) - (left < 0);
}

/* The plane through v[0..2] at the grid's corners. Each step is rounded down to 1/1024.
 * The plane has four more bits for sixteenths of a pixel. */
#define GE_STEP_BITS 10
static inline GePlane ge_plane(const GeTriGrid *g, const int v[3], int colour) {
    const long long b = v[1] - v[0], c = v[2] - v[0], one = 16ll << GE_STEP_BITS;
    GePlane p = { (uint64_t)((long long)v[g->first] * one), 0u, 0u };
    if (!(b | c)) return p;
    p.dx = (uint64_t)ge_plane_step(g, (b * (g->y[2] - g->y[0]) - c * (g->y[1] - g->y[0])) * one, colour);
    p.dy = (uint64_t)ge_plane_step(g, (c * (g->x[1] - g->x[0]) - b * (g->x[2] - g->x[0])) * one, colour);
    p.at -= p.dx * (uint64_t)g->x[g->first] + p.dy * (uint64_t)g->y[g->first];
    return p;
}
static inline long long ge_plane_at(const GePlane *p, long long x16, long long y16, int bits) {
    return (long long)(p->at + p->dx * (uint64_t)x16 + p->dy * (uint64_t)y16) >> (bits + 4);
}
static inline int ge_colour_at(const GePlane *p, long long x16, long long y16) {
    const long long c = ge_plane_at(p, x16, y16, GE_STEP_BITS);
    return c < 0 ? 0 : c > 255 ? 255 : (int)c;
}

/* u/w, v/w and 1/w of a triangle or a line, and the texel coordinates u and v they give at a pixel's centre. */
#define GE_UVQ_STEP_BITS (GE_STEP_BITS + 1)
typedef struct GeUvq { GePlane u, v, q; double su, sv; } GeUvq;
static inline GePlane ge_uvq_plane(const GeTriGrid *g, float a, float b, float c, int *e) {
    *e = ge_exponent(fmaxf(fabsf(a), fmaxf(fabsf(b), fabsf(c))));
    const float scale = ge_pow2(15 - *e);
    const int v[3] = { (int)(a * scale), (int)(b * scale), (int)(c * scale) };
    /* Keep the shader's 15 fractional bits. The low bit is now zero. */
    const GePlane p = ge_plane(g, v, 0);
    return (GePlane){ p.at * 2, p.dx * 2, p.dy * 2 };
}
static inline int ge_uvq_measured(const GeVtx *a, const GeVtx *b, const GeVtx *c, float tex_w, float tex_h) {
    const GeVtx *v[3] = { a, b, c };
    const float lo = fminf(a->rw, fminf(b->rw, c->rw)), hi = fmaxf(a->rw, fmaxf(b->rw, c->rw));
    if (hi > 1000.0f * lo) return 0;
    for (int i = 0; i < 3; i++) {
        /* Keep the plane inputs within ge_exponent's range before converting to integers. */
        if (!(v[i]->rw >= 0x1p-101f && v[i]->rw < 0x1p100f) ||
            fabsf(v[i]->u) >= 0x1p100f || fabsf(v[i]->v) >= 0x1p100f) return 0;
        /* Case 289's pu-100 runs from 100 to 101 repeats. */
        const float low = -100.0f * v[i]->rw, high = 101.0f * v[i]->rw;
        if (v[i]->proj || !(v[i]->u >= tex_w * low && v[i]->u <= tex_w * high) ||
            !(v[i]->v >= tex_h * low && v[i]->v <= tex_h * high)) return 0;
    }
    return 1;
}
static inline GeUvq ge_uvq(const GeTriGrid *g, const GeVtx *a, const GeVtx *b, const GeVtx *c) {
    GeUvq r;
    int eu, ev, eq;
    r.u = ge_uvq_plane(g, a->u, b->u, c->u, &eu);
    r.v = ge_uvq_plane(g, a->v, b->v, c->v, &ev);
    r.q = ge_uvq_plane(g, a->rw, b->rw, c->rw, &eq);
    r.su = ldexp(1.0, eu - eq - 24);
    r.sv = ldexp(1.0, ev - eq - 24);
    return r;
}
/* PSP-GE-EXACT-009. Undo the shader's 24 scale bits and cut to sixteenths before converting to float. */
static inline void ge_uvq_at(const GeUvq *p, long long x16, long long y16, float *u, float *v) {
    const long long q = ge_plane_at(&p->q, x16, y16, GE_UVQ_STEP_BITS);
    const double inv = ge_corner_rw((float)(q < 1 ? 1 : q)) * 0x1p28;
    *u = (float)trunc((double)ge_plane_at(&p->u, x16, y16, GE_UVQ_STEP_BITS) * inv * p->su) / 16;
    *v = (float)trunc((double)ge_plane_at(&p->v, x16, y16, GE_UVQ_STEP_BITS) * inv * p->sv) / 16;
}

/* A corner's screen position, in whole sixteenths and in pixels. `rw` is the vertex's 1/w: through mode has
 * 1, and a transform-mode corner is on the grid already (line_end_grid), where 0.375 changes nothing. */
static inline float ge_corner16(float v, float rw) { return floorf(v * 16.0f + (rw == 1.0f ? 0.0f : 0.375f)); }
static inline float ge_corner_snap(float v, float rw) { return ge_corner16(v, rw) * (1.0f / 16.0f); }

/* A through-mode sprite's corner. */
static inline float ge_sprite_snap(float v) { return ge_corner_snap(v, 1.0f); }

/* One axis of a sprite, shared by the software rasterizer (ge.c fill_sprite) and the
 * Vulkan one (gpu_sdl3vk/ge_gpu.c hook_sprite) so the two paths cover and sample the same pixels
 * (#1300). The corners `a` and `b` (either order) are rounded down to the 28.4 grid as raster_tri
 * rounds a triangle's. A pixel k is covered when its centre lies in [lo, hi): a centre on the
 * first edge is covered and one on the last is not, the top-left rule raster_tri applies. The
 * texture coordinate runs linearly from the low corner's (`ca` or `cb`) to the high corner's, and
 * the pixel samples it at its centre (PSP-GE-SAMPLE-001), so a corner off the pixel grid moves both
 * the covered pixels and where each one samples. *first and *end bound the covered pixels
 * [first, end), and *c_first and *c_end are the coordinate at those two pixel edges; a corner on
 * a whole pixel keeps its own coordinate exactly, so a sprite with integer corners draws as it did
 * when the corners were truncated.
 *
 * PSP-GE-FAMILY-003 measures coverage. For sampling, see textures/size below.
 * PSP-GE-SAMPLE-001 has integer rectangles only. A sprite and a triangle pair
 * over the same rectangle gave the same pixels. Treating a sprite as that
 * pair matches PPSSPP's software renderer (v1.20.4-3761-gda92d72d81) on Hot
 * Shots Tennis's dialog text, reference evidence only.
 *
 * This is the rule of a sprite's rows; its columns are ge_sprite_columns's. ge_sprite_span is what a sprite asks,
 * in either mode. */
static inline void ge_sprite_axis(float a, float b, float ca, float cb,
                                  int *first, int *end, float *c_first, float *c_end) {
    const float lo = a <= b ? a : b, hi = a <= b ? b : a;
    const float clo = a <= b ? ca : cb, chi = a <= b ? cb : ca;
    const long long lo16 = (long long)ge_corner16(lo, 1.0f);
    const long long hi16 = (long long)ge_corner16(hi, 1.0f);
    /* ceil(e - 0.5) in sixteenths: the first pixel whose centre is at or past edge e */
    const long long f = (lo16 + 7) >= 0 ? (lo16 + 7) / 16 : -((-(lo16 + 7) + 15) / 16);
    const long long e = (hi16 + 7) >= 0 ? (hi16 + 7) / 16 : -((-(hi16 + 7) + 15) / 16);
    *first = (int)f;
    *end = (int)(e > f ? e : f);
    const float slo = (float)lo16 * (1.0f / 16.0f), shi = (float)hi16 * (1.0f / 16.0f);
    const float slope = hi16 > lo16 ? (chi - clo) / (shi - slo) : 0.0f;
    *c_first = (float)*first == slo ? clo : clo + ((float)*first - slo) * slope;
    *c_end = (float)*end == shi ? chi : clo + ((float)*end - slo) * slope;
}

/* ge_sprite_axis for a sprite's columns: a left edge one sixteenth past a pixel's centre still lights
 * that pixel. Which texel a PSP shows in that extra column is not measured; here it is the one the same
 * line gives at the pixel's centre, a sixteenth of a pixel before the corner's own. */
static inline void ge_sprite_columns(float a, float b, float ca, float cb,
                                     int *first, int *end, float *c_first, float *c_end) {
    ge_sprite_axis(a, b, ca, cb, first, end, c_first, c_end);
    const float lo16 = ge_corner16(a <= b ? a : b, 1.0f), hi16 = ge_corner16(a <= b ? b : a, 1.0f);
    if (hi16 <= lo16 || lo16 != (float)*first * 16.0f - 7.0f) return;
    *first -= 1;
    *c_first -= (a <= b ? cb - ca : ca - cb) * 16.0f / (hi16 - lo16);
}

/* Is a transform-mode sprite's place on the grid measured (w 1 at both corners)? */
static inline int ge_sprite_on_grid(const GeVtx *p0, const GeVtx *p1) { return p0->rw == 1.0f && p1->rw == 1.0f; }

/* One axis of a sprite in either mode, for both renderers, the wings of a wider screen and motion_tap.c: the
 * pixels [*first, *end) it covers between its corners `a` and `b` with the 1/w `rwa` and `rwb`, and the
 * coordinate at those two edges. `columns`: its columns, else its rows.
 * A corner goes on the 28.4 grid as a triangle's does (ge_corner_snap). Where w is 1 at both corners, as in all of
 * through mode, the covered pixels are measured (PSP-GE-FAMILY-003, #5832). In transform mode with any other w a
 * sprite covers the pixel centres inside its corners too (#5938), so that the two renderers agree; before, one
 * truncated them and the other floored them. That is not measured.
 * When shrinking a texture, keep the offset from the corner to the first pixel centre.
 * In pspautotests gpu/textures/size the sprite starts at y = 1/16 and the first
 * of 256 rows reads texel 7 of 4096. Keep the pixel edges for 1:1 and magnified
 * transform draws with w 1. A glyph's coordinates come from float maths, so 1:1 takes up to 1/64 of a
 * texel more than there are pixels: more than such an error is below coordinate 2^17. */
static inline void ge_sprite_span(float a, float rwa, float b, float rwb, int persp, int columns, float ca, float cb,
                                  int *first, int *end, float *c_first, float *c_end) {
    if (!persp) rwa = rwb = 1.0f;
    const int grid = rwa == 1.0f && rwb == 1.0f;
    a = ge_corner_snap(a, rwa);
    b = ge_corner_snap(b, rwb);
    if (columns && grid) ge_sprite_columns(a, b, ca, cb, first, end, c_first, c_end);
    else ge_sprite_axis(a, b, ca, cb, first, end, c_first, c_end);
    if (persp && grid && fabsf(cb - ca) <= (float)(*end - *first) + 1.0f / 64.0f) {
        *c_first = a <= b ? ca : cb;
        *c_end = a <= b ? cb : ca;
    }
}

/* PSP-3000, ge-texel-edges (#6244). Only the filter in use matters.
 * Keep the ordinary sampler for smaller levels and blends between levels. */
static inline int ge_picture_nearest(const GeState *g, int minify, float rho) {
    if (ge_tex_mip_active(g)) {
        int detail = (int)(g->tex_lod_bias * 16.0f);
        if (g->tex_level_mode == 0) detail += ge_lod_log16(rho);
        uint32_t level;
        int frac;
        ge_tex_level_pick(detail, g->tex_filter, g->tex_max_level, &level, &frac);
        if (g->tex_level_mode == 2 || level || frac) return 0;
        minify = detail > 0;
    }
    return !(g->tex_filter & (minify ? 1u : 0x100u));
}

static inline int ge_quarter(float x) { return 4 * x == floorf(4 * x); }
/* Where a corner may lie: the recording has whole pixels and a quarter. At a half the first pixel's centre is on
 * the picture's own edge, where the lower texel would be one outside it; that is not measured. */
static inline int ge_quarter_corner(float x) { return ge_quarter(x) && (x == floorf(x) || 2 * x != floorf(2 * x)); }

/* A sprite always runs across, then down. Swap the texture axes back at the sample.
 * Keep the snapped corners and their own coordinates apart from the covered pixel edges. */
typedef struct {
    int first, end;
    float lo, hi, from, to, left, right;
} GeSpriteAxis;

typedef struct { GeSpriteAxis x, y; int turned, grid; } GeSprite;

static inline GeSpriteAxis ge_sprite_prepare_axis(float a, float ra, float b, float rb, float ca, float cb,
                                                 int persp, int columns) {
    GeSpriteAxis s;
    ge_sprite_span(a, ra, b, rb, persp, columns, ca, cb, &s.first, &s.end, &s.left, &s.right);
    s.lo = ge_corner_snap(a <= b ? a : b, !persp ? 1 : a <= b ? ra : rb);
    s.hi = ge_corner_snap(a <= b ? b : a, !persp ? 1 : a <= b ? rb : ra);
    s.from = a <= b ? ca : cb;
    s.to = a <= b ? cb : ca;
    return s;
}

static inline GeSprite ge_sprite_prepare(const GeVtx *a, const GeVtx *b, int persp) {
    const int turn = ge_sprite_turned(a, b);
    const float da = persp ? ge_vtx_corner_div(a) : 1, db = persp ? ge_vtx_corner_div(b) : 1;
    return (GeSprite){
        ge_sprite_prepare_axis(a->x, a->rw, b->x, b->rw, (turn ? a->v : a->u) / da, (turn ? b->v : b->u) / db, persp, 1),
        ge_sprite_prepare_axis(a->y, a->rw, b->y, b->rw, (turn ? a->u : a->v) / da, (turn ? b->u : b->v) / db, persp, 0),
        turn, !persp || ge_sprite_on_grid(a, b)
    };
}

/* For a plain centre sample, keep the original through-mode ends even when
 * the covered pixels start on a different grid. Transform mode uses ge_sprite_span. */
static inline double ge_sprite_slope(GeSpriteAxis a, int persp) {
    if (a.end <= a.first) return 0;
    return persp ? ((double)a.right - a.left) / (a.end - a.first)
                 : ((double)a.to - a.from) / (a.hi - a.lo);
}

static inline double ge_sprite_start(GeSpriteAxis a, int persp, double slope) {
    return persp ? a.left + 0.5 * slope : a.from + (a.first + 0.5 - a.lo) * slope;
}

/* PSP-GE-EXACT-008 and ge-texel-edges (#6244). Decide for the whole picture.
 * A half-pixel corner is unmeasured. Keep both axes on plain pixel centres. */
static inline int ge_sprite_edges(const GeState *g, const GeSprite *s) {
    const GeSpriteAxis x = s->x, y = s->y;
    if (x.end <= x.first || y.end <= y.first ||
        !ge_quarter_corner(x.lo) || !ge_quarter_corner(x.hi) ||
        !ge_quarter_corner(y.lo) || !ge_quarter_corner(y.hi) ||
        x.hi - x.lo != x.end - x.first || y.hi - y.lo != y.end - y.first ||
        !ge_quarter(x.from) || !ge_quarter(x.to) || !ge_quarter(y.from) || !ge_quarter(y.to)) return 0;
    const float rho = fmaxf(fabsf(x.to - x.from) / (x.hi - x.lo),
                            fabsf(y.to - y.from) / (y.hi - y.lo));
    return ge_picture_nearest(g, rho > 1, rho);
}

/* Pixel p samples floor((first + p * delta) / span), in whole texels for
 * nearest edges and sixteenths for smoothing. Subtract one numerator unit
 * for a rising fractional step at a nearest edge. Only the filter mix is
 * measured for the new stretches (PSP-GE-EXACT-006). */
typedef struct { int32_t first, delta, span, unit; } GeSpriteStep;

static inline GeSpriteStep ge_sprite_step(GeSpriteAxis a, int edges) {
    const float extent = a.hi - a.lo;
    if (!(extent > 0 && extent <= 0x1p20f && fabsf(a.from) <= 0x1p24f && fabsf(a.to) <= 0x1p24f) ||
        !ge_quarter(4 * a.from) || !ge_quarter(4 * a.to)) return (GeSpriteStep){0};
    const int span = (int)(16 * extent), from = (int)(16 * a.from), delta = (int)(16 * a.to) - from;
    const int offset = (int)(16 * ((float)a.first - a.lo)) + 8;
    const int lower = edges && delta > 0 && delta % span;
    /* Cancel the half-pixel factor where possible. Both ends of the linear
     * run must fit in a signed shader word, even on a clipped picture. */
    const int factor = ((span | offset) & 7) ? 1 : 8;
    const int64_t first = ((int64_t)from * span + (int64_t)offset * delta) / factor - lower;
    const int64_t step = (16ll / factor) * delta;
    const int64_t last = first + step * (a.end - a.first - 1);
    if (first < INT32_MIN || first > INT32_MAX || last < INT32_MIN || last > INT32_MAX ||
        step < INT32_MIN || step > INT32_MAX) return (GeSpriteStep){0};
    const int unit = edges ? 16 : 1;
    return (GeSpriteStep){ (int32_t)first, (int32_t)step, span / factor * unit, unit };
}

static inline int ge_sprite_steps(const GeState *g, const GeSprite *s, int persp, GeSpriteStep step[2]) {
    const GeSpriteAxis x = s->x, y = s->y;
    if (!g->tex_enable || g->clear || x.end <= x.first || y.end <= y.first) return 0;
    if (persp && (!s->grid || x.lo != floorf(x.lo) || y.lo != floorf(y.lo))) return 0;
    if (fabsf(x.to - x.from) == x.hi - x.lo && fabsf(y.to - y.from) == y.hi - y.lo) return 0;
    const int edges = ge_sprite_edges(g, s);
    if (!edges && (persp || ge_tex_mip_active(g))) return 0;
    step[0] = ge_sprite_step(x, edges);
    step[1] = ge_sprite_step(y, edges);
    return step[0].span && step[1].span;
}

/* PSP-GE-EXACT-008 (#6088). A through-mode triangle of a 2D picture, a turned or a skewed one too (#6244),
 * can use the same planes as transform mode. ge_tri_grid starts at the left end of its horizontal edge and
 * ge_uvq rounds each step down. */
static inline int ge_picture_triangle(const GeState *g, const GeVtx *a, const GeVtx *b, const GeVtx *c) {
    const GeVtx *v[] = { a, b, c };
    int aligned = 0;
    for (int i = 0; i < 3; i++) {
        const GeVtx *p = v[i], *q = v[(i + 1) % 3];
        if (p->rw != 1.0f || !ge_quarter_corner(p->x) || !ge_quarter_corner(p->y) ||
            !ge_quarter(p->u) || !ge_quarter(p->v)) return 0;
        if (p->x == q->x || p->y == q->y) aligned = 1;
    }
    if (!aligned || !(g->tex_filter & 0x105u)) return aligned;
    const float x = b->x - a->x, y = b->y - a->y, xx = c->x - a->x, yy = c->y - a->y;
    const float area = x * yy - y * xx;
    if (!area) return 0;
    const float u = b->u - a->u, v0 = b->v - a->v, uu = c->u - a->u, vv = c->v - a->v;
    const float ux = (u * yy - uu * y) / area, uy = (uu * x - u * xx) / area;
    const float vx = (v0 * yy - vv * y) / area, vy = (vv * x - v0 * xx) / area;
    return ge_picture_nearest(g, fmaxf(ux * ux + vx * vx, uy * uy + vy * vy) > 1,
                              fmaxf(fmaxf(fabsf(ux), fabsf(uy)), fmaxf(fabsf(vx), fabsf(vy))));
}

/* ---- Which pixels a line segment draws (#3340) ----
 * A segment draws pixel (x, y) exactly when it leaves the pixel's diamond
 * |X - (x + 0.5)| + |Y - (y + 0.5)| < 1/2 before its end: the exit point lies on the segment, past
 * its start and strictly before its end. Exact ties are broken as if both vertices sat an
 * infinitesimal step toward +y for a segment longer in x, +x otherwise (including 45 degrees).
 * Each segment of a strip stands alone (PSP-GE-EXACT-008, #6057). Where a 45-degree segment meets a flatter one, the two
 * steps can both leave out the corner's pixel: a PSP leaves the same gap (PSP-GE-LINE-001, #3284: two such strips turned
 * and mirrored, and 32 joins with the corner at each of 64 places in the pixel, each drawn three ways; no pixel differs).
 * PSP measurement (PSP-3000, system software 6.61; #3340, issuecomments 7290360090 and 7291340849):
 * the rule predicts every marked draw of the ge-aa-line probe (lines, strips, end pixels by direction
 * and end fraction, short and zero-length segments) and the e-line cells of PSP-GE-RASTER-001. The
 * vertices of those draws lie on the 1/16 grid, so taking a position to the nearest 1/16 (ge.c
 * ge_line_aa_grid) is this file's choice, not a measurement.
 *
 * Along its major axis a segment draws one pixel per pixel column (or row) it crosses, and only
 * the first and last can be left out, so the rule reduces to a first pixel and a count. All
 * arithmetic is exact, in 1/32 pixel: a position within ge.c's GE_RASTER_COORD_LIMIT (2^24 pixels)
 * is within 2^29, a segment's length within 2^30, and every product below within 2^62. */

static inline int64_t ge_line_floordiv(int64_t a, int64_t b) {   /* b > 0 */
    const int64_t q = a / b;
    return (a % b != 0 && a < 0) ? q - 1 : q;
}

/* v + v1 * eps > 0 for infinitesimal eps > 0. */
static inline int ge_line_lexpos(int64_t v, int64_t v1) {
    return v > 0 || (v == 0 && v1 > 0);
}

/* Mutant 14 counts every exit exactly at the endpoint as before it. */
static inline int ge_line_before_end(int64_t v, int64_t v1) {
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 14
    if (v == 0) return 1;
#endif
    return ge_line_lexpos(v, v1);
}

/* The position on the 1/16 grid (nearest), in 1/32 pixel. */
static inline int64_t ge_line_grid32(float v) { return 2 * (int64_t)floorf(v * 16.0f + 0.5f); }

/* The minor index of the pixel the segment passes through at the centre of major index p (see
 * ge_line_draws for the arguments), and in *E its offset there from that pixel's centre, times L. */
static inline int64_t ge_line_minor(int64_t am, int64_t an, int64_t bm, int64_t bn, int64_t p, int64_t *E) {
    const int64_t dm = bm - am, dn = bn - an;
    const int64_t s = dm > 0 ? 1 : -1, L = dm > 0 ? dm : -dm;
    const int64_t a = s * (am - (32 * p + 16)), b = s * (bm - (32 * p + 16));
    /* The minor coordinate at the centre, times L, from the nearer vertex (smaller products). */
    const int64_t fn = (a > -b) ? an * L - dn * a : bn * L - dn * b;
    const int64_t n = ge_line_floordiv(fn, 32 * L);
    *E = fn - (32 * n + 16) * L;
    return n;
}

/* Does the segment from (am, an) to (bm, bn), major then minor coordinate in 1/32 pixel with
 * |bn - an| <= |bm - am| and bm != am, draw the pixel of major index p? Its minor index is the
 * pixel the line passes through at p's centre. Along the segment's own direction, the line's
 * minor offset from the diamond's centre is e(u) = e0 + (dn / L) u at major offset u from the
 * centre, and it leaves the diamond at u = min((R - e0) / (1 + dn / L), (R + e0) / (1 - dn / L)),
 * R = 1/2: so it draws p when it meets the diamond (|e0| < R), that exit lies past the start
 * (both terms above it) and before the end (either term below it). E is e0 * L. The step of a tie
 * goes up the minor axis and raises E. */
static inline int ge_line_draws(int64_t am, int64_t an, int64_t bm, int64_t bn, int64_t p) {
    const int64_t dm = bm - am, dn = bn - an;
    const int64_t s = dm > 0 ? 1 : -1, L = dm > 0 ? dm : -dm, RL = 16 * L;
    const int64_t cm = 32 * p + 16;
    const int64_t a = s * (am - cm), b = s * (bm - cm);
    int64_t E;
    ge_line_minor(am, an, bm, bn, p, &E);
    if (!ge_line_lexpos(RL - E, -1) || !ge_line_lexpos(RL + E, 1)) return 0;
    int after_start = 1, before_end = 0;
    if (L + dn > 0) {
        after_start &= ge_line_lexpos(RL - E - a * (L + dn), -1);
        before_end |= ge_line_before_end(b * (L + dn) - (RL - E), 1);
    }
    if (L - dn > 0) {
        after_start &= ge_line_lexpos(RL + E - a * (L - dn), 1);
        before_end |= ge_line_before_end(b * (L - dn) - (RL + E), -1);
    }
    return after_start && before_end;
}

/* The minor index of the pixel the segment from (ax, ay) to (bx, by) draws at major index p, one of
 * ge_line_span's. Both come from the vertices on the 1/16 grid: from the exact ones a segment shorter than
 * a grid step can have any slope, and its pixel would lie rows away (#5935). */
static inline int ge_line_row(float ax, float ay, float bx, float by, int xmajor, int p) {
    int64_t am = ge_line_grid32(xmajor ? ax : ay), an = ge_line_grid32(xmajor ? ay : ax);
    int64_t bm = ge_line_grid32(xmajor ? bx : by), bn = ge_line_grid32(xmajor ? by : bx), E;
    const int64_t pm = ge_line_floordiv(am, 32), pn = ge_line_floordiv(an, 32);
    if (bm == am) return (int)pn;
    return (int)(pn + ge_line_minor(am - 32 * pm, an - 32 * pn, bm - 32 * pm, bn - 32 * pn, p - pm, &E));
}

/* Whether a segment steps along x. One at 45 degrees on the 1/16 grid steps along y: its values show it where an end lies
 * beside a pixel's centre, and its antialiased texels move along x (PSP-GE-LINE-001). */
static inline int ge_line_xmajor(float ax, float ay, float bx, float by) {
    const int64_t dx = ge_line_grid32(bx) - ge_line_grid32(ax), dy = ge_line_grid32(by) - ge_line_grid32(ay);
    return (dx < 0 ? -dx : dx) > (dy < 0 ? -dy : dy);
}

/* The pixels the segment from (ax, ay) to (bx, by) draws along x (xmajor, from ge_line_xmajor) or
 * y: *count consecutive major indices from *first, toward the end vertex. A segment of length 0 on
 * the grid draws nothing. */
static inline void ge_line_span(float ax, float ay, float bx, float by, int xmajor, int *first, int *count) {
    int64_t am = ge_line_grid32(xmajor ? ax : ay), an = ge_line_grid32(xmajor ? ay : ax);
    int64_t bm = ge_line_grid32(xmajor ? bx : by), bn = ge_line_grid32(xmajor ? by : bx);
    /* Relative to the first vertex's pixel, so every value stays small near the vertices. */
    const int64_t pm = ge_line_floordiv(am, 32), pn = ge_line_floordiv(an, 32);
    am -= 32 * pm; bm -= 32 * pm; an -= 32 * pn; bn -= 32 * pn;
    *first = (int)pm;
    *count = 0;
    if (bm == am) return;
    const int64_t dir = bm > am ? 1 : -1, last = ge_line_floordiv(bm, 32);
    int64_t lo = 0, hi = last;
    while (lo != hi && !ge_line_draws(am, an, bm, bn, lo)) lo += dir;
    if (!ge_line_draws(am, an, bm, bn, lo)) return;
    while (hi != lo && !ge_line_draws(am, an, bm, bn, hi)) hi -= dir;
    *first = (int)(pm + lo);
    *count = (int)((hi - lo) * dir + 1);
}

/* Keep of ge_line_span's pixels those whose major index lies in [lo, hi], the pixels the target and the
 * scissor can take. Each pixel's values come from its own position on the segment, so a line that starts
 * or ends far off the screen draws the same pixels on it, whatever its length (#5674). A PSP draws such
 * a line to its end (measured, #5674). */
static inline void ge_line_clip_span(int dir, int lo, int hi, int *first, int *count) {
    int64_t a = *first, b = a + ((int64_t)*count - 1) * dir;
    if (dir > 0) { if (a < lo) a = lo; if (b > hi) b = hi; }
    else         { if (a > hi) a = hi; if (b < lo) b = lo; }
    const int64_t n = (b - a) * dir + 1;
    *first = (int)a;
    *count = *count > 0 && n > 0 ? (int)n : 0;
}

/* ---- What a PSP shows along a line (PSP-GE-LINE-001, #3284; PSP-3000, system software 6.61) ----
 * A line takes a triangle's whole-number steps (GePlane) along its longer axis. A value starts at the first vertex and
 * takes one step for each pixel, to the pixel's centre. The first centre can lie a little before that vertex, and the value
 * goes back as far. The step is rounded down, and 1/length is cut to 16 bits before it multiplies, so a value that should
 * reach a whole number mostly falls just short of it: at one texel to a pixel, with the ends between two texels, the pixels
 * show the texel before. So go the texel coordinates, colour, depth, fog (cut to 1/256 at the vertices), an antialiased
 * line's coverage, and the steps that pick a mip level. The recording has 12 directions, 5, 16, 33 and 200 pixels, lines
 * drawn from either end, ends on a pixel's centre and a sixteenth beside it, through and transform mode, and w from 1 to 4.
 * All of its 229,152 pixels follow. Colour fits a finer 1/length too; depth and coverage do not.
 * NOT MEASURED: longer lines, ends off the 1/16 grid, a vertex whose depth is not whole (we cut it), a colour's alpha, a
 * highlight, and the texel coordinates that ge_uvq_measured refuses. The highlight and those coordinates keep the
 * floating-point interpolation. */
typedef struct GeLine {
    GeTriGrid grid;            /* x runs along the line: 0 at the first vertex, the length at the second */
    long long major, minor;    /* the first vertex, and how far the line goes on its shorter axis: sixteenths of a pixel */
    long long rise;
    int xmajor, dir;
} GeLine;

/* A line coordinate on the GE's 1/16-pixel grid, rounded to the nearest 1/16: ge.c's choice,
 * which the measurement cannot distinguish (see the rule in ge.c), not the triangle snap's +0.375. */
static inline long long ge_line_aa_grid(float v) { return (long long)floorf(v * 16.0f + 0.5f); }

/* `xmajor` from ge_line_xmajor. */
static inline GeLine ge_line_start(const GeVtx *a, const GeVtx *b, int xmajor) {
    const long long major = ge_line_aa_grid(xmajor ? a->x : a->y), minor = ge_line_aa_grid(xmajor ? a->y : a->x);
    const long long run = ge_line_aa_grid(xmajor ? b->x : b->y) - major, length = run < 0 ? -run : run;
    return (GeLine){ { { 0, length, 0 }, { 0, 0, 1 }, length, length ? 1.0 / (double)length : 0.0, 0 },
                     major, minor, ge_line_aa_grid(xmajor ? b->y : b->x) - minor, xmajor, run < 0 ? -1 : 1 };
}

/* How far the centre of major index `p` is from the first vertex, towards the second, in sixteenths of a pixel: the x of
 * the line's planes, whose y is 0. */
static inline long long ge_line_along(const GeLine *l, int p) { return l->dir * (16ll * p + 8 - l->major); }

/* The same as a share of the line, for what is still interpolated in floating point. */
static inline float ge_line_share(const GeLine *l, long long along) {
    const double t = (double)along * l->grid.inv;
    return t < 0.0 ? 0.0f : t > 1.0 ? 1.0f : (float)t;
}

static inline GePlane ge_line_plane(const GeLine *l, long long from, long long to) {
    const long long one = 16ll << GE_STEP_BITS;
    return (GePlane){ (uint64_t)(from * one), (uint64_t)ge_plane_step(&l->grid, (to - from) * one, 0), 0u };
}

/* How much u * q or v * q changes from one pixel to the next: the size of ge_uvq's step for it. */
static inline float ge_line_change(const GeLine *l, float from, float to) {
    int e;
    const GePlane p = ge_uvq_plane(&l->grid, from, to, from, &e);
    return fabsf((float)(long long)p.dx) * ge_pow2(e - 15 - GE_UVQ_STEP_BITS);
}

/* A depth, from ge_line_plane through the two vertices' whole ones. Only a centre before the first vertex could leave the
 * depth range that both lie in; what a PSP does there is not measured, and we stop at the range's end. */
static inline int ge_line_depth_end(float z) { return (int)fminf(fmaxf(z, -0x1p30f), 0x1p30f); }
static inline float ge_line_depth(const GePlane *p, float from, float to, long long along) {
    const float z = (float)ge_plane_at(p, along, 0, GE_STEP_BITS);
    return fmaxf(fminf(0.0f, fminf(from, to)), fminf(fmaxf(65535.0f, fmaxf(from, to)), z));
}

/* A fog factor in 1/256, from ge_line_plane through the two vertices' whole ones. */
static inline int ge_line_fog(const GePlane *p, long long along) {
    const long long fog = ge_plane_at(p, along, 0, GE_STEP_BITS);
    return fog < 0 ? 0 : fog > 256 ? 256 : (int)fog;
}

/* ---- An antialiased line's coverage and texel point (PSP-GE-AALINE-001, #3325, and PSP-GE-LINE-001) ----
 * The measured rule stands above ge.c line_aa_on; ge.c draw_line_vtx and the Vulkan backend's
 * hook_line take its arithmetic from here. */

/* The coverage alpha of the pixel (major index at `along`, minor index `q`): 128 less its centre's distance from the line on
 * the shorter axis in 1/256 pixel. `cover` is how far the line has moved there: ge_line_plane from 0 to -16 * rise. */
static inline int ge_line_aa_alpha(const GeLine *l, const GePlane *cover, long long along, int q) {
    const long long d = (16ll * q + 8 - l->minor) * 16 + ge_plane_at(cover, along, 0, GE_STEP_BITS);
    return d <= -128 || d >= 128 ? 0 : (int)(128 - (d < 0 ? -d : d));
}

/* Which way that pixel's texel point moves on the shorter axis: 1 where its centre lies above or left of the line, else -1.
 * A centre on the line counts as right of it. Exact arithmetic: in float32 some centres of a long diagonal land beside it. */
static inline int ge_line_aa_side(const GeLine *l, long long along, int q) {
    const long long d = (16ll * q + 8 - l->minor) * l->grid.area2 - l->rise * along;
    if (d == 0) {
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 4
        return 1;                               /* a centre on the line moved +1 */
#endif
        return l->xmajor && l->rise * l->dir > 0 ? 1 : -1;
    }
    return d < 0 ? 1 : -1;
}

/* The level-0 texel coordinate an antialiased line's pixel (x, y) samples, `step` from ge_line_aa_side. */
static inline void ge_line_aa_texel(int x, int y, int xmajor, int step, int tex_w, int tex_h,
                                    float *u, float *v) {
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 3
    step = -step;                               /* moved the other way */
#endif
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 8
    if (xmajor) x += step; else y += step;      /* moved along the line */
#else
    if (xmajor) y += step; else x += step;
#endif
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 6
    const float px = (float)x + 0.5f, py = (float)y + 0.5f;   /* the pixel's centre */
#else
    const float px = (float)x, py = (float)y;
#endif
#if defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 7
    *u = px; *v = py;                           /* not scaled by size / 512 */
#elif defined(SR_GE_AA_LINE_MUTANT) && SR_GE_AA_LINE_MUTANT == 11
    *u = px * (float)tex_h / 512.0f;         /* u scaled by the height */
    *v = py * (float)tex_h / 512.0f;
#else
    *u = px * (float)tex_w / 512.0f;
    *v = py * (float)tex_h / 512.0f;
#endif
}

typedef enum GeCpuPhase {
    GE_CPU_LIST_TOTAL = 0,       /* inclusive; remaining phases partition this total */
    GE_CPU_COMMAND_DISPATCH,
    GE_CPU_PRIMITIVE,        /* inclusive of GE_CPU_GPU_HOOK */
    GE_CPU_GPU_HOOK,
    GE_CPU_BLOCK_TRANSFER,
    GE_CPU_CLUT_LOAD,
    GE_CPU_FLUSH,
    GE_CPU_PHASE_COUNT,
} GeCpuPhase;

/* Sparse, opt-in primitive-front-end diagnostics.  Vertex phases are sampled at
 * one rotating phase per sparse vertex event; clipping/assembly are sampled at
 * one rotating phase per sparse triangle candidate.  The counters are kept
 * separate from the inclusive GE CPU hierarchy so enabling this diagnostic does
 * not silently turn on the coarse list timers. */
typedef enum GePrimitiveProfilePhase {
    GE_PRIM_PROFILE_VERTEX_FETCH_DECODE = 0,
    GE_PRIM_PROFILE_TRANSFORM,
    GE_PRIM_PROFILE_LIGHTING,
    GE_PRIM_PROFILE_CLIPPING_ACCEPTANCE,
    GE_PRIM_PROFILE_ASSEMBLY,
    GE_PRIM_PROFILE_PHASE_COUNT,
} GePrimitiveProfilePhase;

typedef struct GeCpuPhaseStats {
    uint64_t calls;
    uint64_t ns;
} GeCpuPhaseStats;

typedef struct GeCpuProfileStats {
    int enabled;
    int primitive_profile_enabled;
    int primitive_profile_calibration_enabled;
    GeCpuPhaseStats phase[GE_CPU_PHASE_COUNT];
    uint64_t commands;
    uint64_t primitive_commands;
    uint64_t primitive_vertices;
    uint64_t vertex_decode_uses;
    uint64_t strip_vertices_reused;
    uint64_t primitive_type[8];
    uint64_t block_transfers;
    uint64_t clut_loads;
    uint64_t flushes;

    /* Sparse primitive-front-end profile.  `eligible` is the number of events
     * that could contribute to a phase and `calls` is the number actually
     * timed.  The replay reporter scales the raw samples by that ratio. */
    uint32_t primitive_profile_stride;
    uint64_t primitive_profile_timer_pair_ns;
    GeCpuPhaseStats primitive_profile_draw_setup;
    uint64_t primitive_profile_draw_setup_eligible;
    uint64_t primitive_profile_assembly_eligible;
    uint64_t primitive_profile_vertices;
    uint64_t primitive_profile_transform_vertices;
    uint64_t primitive_profile_triangle_candidates;
    uint64_t primitive_profile_commands[8];
    uint64_t primitive_profile_submitted[8];
    uint64_t primitive_profile_vertex_references;
    uint64_t primitive_profile_triangle_vertex_references;
    uint64_t primitive_profile_non_triangle_vertex_references;
    uint64_t primitive_profile_triangle_vertex_uses;
    uint64_t primitive_profile_non_triangle_vertex_uses;
    uint64_t primitive_profile_through_vertex_uses;
    uint64_t primitive_profile_transform_vertex_uses;
    uint64_t primitive_profile_actual_decoded_vertices;
    uint64_t primitive_profile_actual_transformed_vertices;
    uint64_t primitive_profile_actual_through_vertices;
    uint64_t primitive_profile_strip_cache_commands;
    uint64_t primitive_profile_strip_cache_hits;
    uint64_t primitive_profile_vertex_cache_hits;  /* triangle vertex uses the per-draw cache served */
    uint64_t primitive_profile_through_triangle_candidates;
    uint64_t primitive_profile_transform_triangle_candidates;
    uint64_t primitive_profile_transform_triangles_drawn;
    uint64_t primitive_profile_transform_triangles_clipped;
    uint64_t primitive_profile_transform_triangles_rejected;
    uint64_t primitive_profile_non_triangle_primitives;
    uint64_t primitive_profile_vertex_rejects;
    uint64_t primitive_profile_patch_commands;
    uint64_t primitive_profile_patch_control_vertices;
    uint64_t primitive_profile_eligible[GE_PRIM_PROFILE_PHASE_COUNT];
    GeCpuPhaseStats primitive_profile_phase[GE_PRIM_PROFILE_PHASE_COUNT];
    GeCpuPhaseStats primitive_profile_sampled_total;
    GeCpuPhaseStats primitive_profile_empty_control;
} GeCpuProfileStats;

/* Relations that ge.c's profile producers establish by construction, checked by
 * ge_cpu_profile_validate().  Each value is a bit index in the returned failure mask
 * (GE_PROFILE_CHECK_MASK).  A relation between the coarse and sparse profiles is
 * checked only when both were enabled; every relation holds for an all-zero block. */
typedef enum GeProfileCheck {
    GE_PROFILE_CHECK_PHASE_NESTING = 0,     /* sub-phase time exceeds its enclosing time */
    GE_PROFILE_CHECK_PHASE_CALLS,           /* phase call counts disagree with their events */
    GE_PROFILE_CHECK_COMMAND_BOUND,         /* per-kind command counts exceed commands */
    GE_PROFILE_CHECK_PRIMITIVE_TYPES,       /* primitive_type[] disagrees with primitive_commands */
    GE_PROFILE_CHECK_PROFILE_AGREEMENT,     /* coarse and sparse profiles count draws differently */
    GE_PROFILE_CHECK_SUBMITTED_SPLIT,       /* submitted != non-triangle + triangle candidates */
    GE_PROFILE_CHECK_TRIANGLE_MODE_SPLIT,   /* through + transform candidates != candidates */
    GE_PROFILE_CHECK_REFERENCE_SPLIT,       /* triangle + non-triangle references != references */
    GE_PROFILE_CHECK_USE_SPLIT,             /* a vertex-use split does not sum to vertex uses */
    GE_PROFILE_CHECK_REFERENCES_COVER_USES, /* vertex uses exceed vertex references */
    GE_PROFILE_CHECK_REJECT_BOUND,          /* rejects exceed non-triangle references */
    GE_PROFILE_CHECK_DECODE_SPLIT,          /* through + transformed decodes != decodes */
    GE_PROFILE_CHECK_DECODE_COVERAGE,       /* decodes disagree with the uses that drive them */
    GE_PROFILE_CHECK_TRIANGLE_DECISIONS,    /* drawn + clipped + rejected != transform candidates */
    GE_PROFILE_CHECK_SAMPLE_BOUND,          /* a sampled phase exceeds its eligible population */
    GE_PROFILE_CHECK_CALIBRATION_BOUND,     /* a calibration sample exceeds its population */
    GE_PROFILE_CHECK_COUNT
} GeProfileCheck;

#define GE_PROFILE_CHECK_MASK(check) (UINT32_C(1) << (unsigned)(check))

/* GPU rasterizer hooks. The primitive hooks return 1 when the primitive was taken by
 * the GPU backend (the software rasterizer is skipped) — in the full GPU renderer they
 * always take it. flush(reason) is called at GE sync points ("listend", "xfersrc");
 * the backend decides what each requires. vram_dirty(addr,bytes) is a POST-WRITE notification:
 * guest memory already contains the CPU's new bytes. An overlapping persistent target must
 * merge exactly that byte span, preserve newer GPU bytes outside it, and prevent an older
 * asynchronous readback from committing over the CPU generation. */
struct GeTnlPrim;   /* below */

typedef struct GeGpuHooks {
    int  (*tri)(const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp);
    int  (*sprite)(const GeVtx *p0, const GeVtx *p1, int persp);
    int  (*line)(const GeVtx *a, const GeVtx *b, int persp);
    int  (*point)(const GeVtx *a, int persp);
    void (*flush)(const char *reason);
    void (*vram_dirty)(uint32_t addr, uint32_t bytes);
    /* GE block transfer (state in xf_*): returns 1 when the copy was performed GPU-side
     * (image-to-image; guest VRAM intentionally left stale, like any render target). 0 =
     * not representable (RAM endpoints, format reinterpretation): caller runs the CPU copy,
     * preceded by flush("xfersrc") and followed by vram_dirty on the destination. Games run
     * this blit per frame (motion blur, pause capture); the CPU route costs a GPU drain +
     * PCIe readback + re-upload each time, which dwarfs the frame itself on discrete GPUs. */
    int  (*xfer)(uint32_t startdata);
    /* Diagnostic capture boundary: materialize persistent color/depth images into the
     * CPU mirrors before a standalone fixture snapshots its exact initial state. */
    int  (*capture_boundary)(void);
    /* CPU loads materialize only renderer-owned bytes that overlap the address. The
     * write-prepare hook preserves a pending depth image before a CPU store replaces
     * bytes; post-write notifications continue through vram_dirty(). */
    int  (*vram_read)(uint32_t addr, uint32_t bytes);
    int  (*vram_write_prepare)(uint32_t addr, uint32_t bytes);
    int  (*vram_pending)(void);
    /* GPU transform and lighting (#318): a whole transform-mode triangle PRIM that ge.c found
     * eligible (see GeTnlPrim). Returns 1 when the backend drew it, 0 when it declined (an
     * unsupported fragment state, as tri does), and ge.c then runs its own T&L for the PRIM. */
    int  (*tnl_prim)(const struct GeTnlPrim *p);
    /* Widescreen Fill (#1881, ge_wide_* below): draw one primitive into the host-only wing
     * canvas of display framebuffer `fb` (ge.c's 0x04xxxxxx form), never into guest memory.
     * ge.c has already moved the vertices into canvas coordinates; only canvas columns
     * [x0, x1] may change, and the guest scissor's rows still apply. Called after the
     * primitive's own draw, with the GE state that draw used. A backend that cannot draw the
     * state drops the primitive with no other effect (no flush, no readback). Returns 1 only
     * when the primitive was drawn (recorded) into the canvas, 0 for a drop: ge.c marks a
     * canvas drawn only from that (ge_wide_drawn). NULL: no wings. */
    int  (*wing_tri)(uint32_t fb, int x0, int x1,
                     const GeVtx *a, const GeVtx *b, const GeVtx *c, int persp);
    int  (*wing_sprite)(uint32_t fb, int x0, int x1,
                        const GeVtx *p0, const GeVtx *p1, int persp);
    /* 1 when vram_read(addr, bytes) would submit nothing and read nothing back, so neither
     * would vram_read of any span inside it: a caller about to read many small fields of that
     * span (ge.c's vertex decode) may then read the bytes as they are. It submits, reads back
     * and invalidates nothing.
     * NULL: the caller asks vram_read for every read. */
    int  (*vram_read_quiet)(uint32_t addr, uint32_t bytes);
    /* ge.c wrote its depth buffer (base, stride, layout) to the guest bytes [first,
     * first + bytes): the backend's other depth surfaces over them hold older values. NULL: the
     * backend keeps none. */
    void (*depth_written)(uint32_t base, uint32_t stride, int depth_8888, uint32_t first, uint32_t bytes);
    /* Colour targets in main RAM (#3286). The guest's loads and stores of main RAM call no hook, so
     * a backend may hold such a target's pixels only while no guest code runs: inside one
     * ge_run_list. It names the span they lie in by g_ge_ram_lo and g_ge_ram_hi. ram_prepare writes
     * the pixels that overlap a RAM span back to guest memory before ge.c reads the span, and
     * ram_release writes every one back and gives the targets up, before ge.c moves guest bytes
     * itself (a block transfer) and before the run returns. Each returns 0 when the pixels could not
     * be written back. A backend that never sets the span may leave both NULL. */
    int  (*ram_prepare)(uint32_t addr, uint32_t bytes);
    int  (*ram_release)(void);
    /* 1 if an aligned word at this canonical address needs neither write hook. */
    int  (*vram_word_direct)(uint32_t addr);
} GeGpuHooks;

/* The span of physical RAM addresses [lo, hi) that holds a backend's colour targets in main RAM:
 * empty (hi 0) when it has none. Only the thread that runs GE lists reads or writes it. */
extern uint32_t g_ge_ram_lo, g_ge_ram_hi;
/* 1 while the backend's depth buffer keeps more than the PSP's 16 bits (depth=32, ENHANCEMENT_CONTRACT.md 10.20): a 3D
 * vertex then has ge_whole_depth, else ge_mapped_depth. The backend sets it. */
extern int g_ge_whole_depth;

/* ---- GPU transform and lighting (#318) ----------------------------------------------------
 *
 * Opt-in with SR_GPU_TNL=1. ge.c stays the arbiter: it hands a transform-mode triangle PRIM to
 * the backend only when the result is provably the one its own T&L gives through the same
 * rasterizer. The state is a subset of transform_model_vtx_clip's (texture map mode 0; gouraud
 * shading; not clear mode),
 * every float input is 0 or a normal number of magnitude 2^-40..2^40, and a clip-space bound of
 * the PRIM's vertices shows that no vertex is non-finite, out of the screen grid or the depth
 * range, or near the near plane, so every triangle is drawn whole. The vertex shader
 * (shaders/psp_tnl.vert) then repeats ge.c's arithmetic in the same order with correctly rounded
 * operations, and the triangles reach the rasterizer with the bits the CPU path would have
 * given them. */
#define GE_TNL_MAX_WEIGHTS 8
#define GE_TNL_LIGHTS 4

/* One vertex reference: the decoded vertex after morphing and before skinning. */
typedef struct GeTnlVtx {
    float x, y, z;                     /* model-space position */
    float nx, ny, nz;                  /* model-space normal (0 when the format has none) */
    float u, v;                        /* texture coordinate as read */
    uint32_t rgba;                     /* vertex colour, r in the low byte (material if absent) */
    float w[GE_TNL_MAX_WEIGHTS];       /* skinning weights; unused ones are 0 */
    uint32_t param;                    /* backend-owned: the PRIM's parameter record */
} GeTnlVtx;

typedef struct GeTnlLight {
    uint32_t on;                       /* 1 when the light is enabled */
    uint32_t point;                    /* 1: point or spot (position), 0: directional */
    float l[3];                        /* normalized direction or position (ge.c light_consts) */
    float acol[3], dcol[3];            /* ambient and diffuse colour, 0..1 */
    float att[3];                      /* constant, linear and quadratic attenuation */
    uint32_t comp;                     /* light components: 0 diffuse, 1 + specular, 2 powered diffuse */
    float scol[3];                     /* specular colour, 0..1 */
    uint32_t spot;                     /* 1: a spot light, with the values below */
    float dir[3];                      /* its normalized direction */
    float spot_exp, spot_cut;          /* its exponent and cutoff cosine (ge.c light_consts) */
} GeTnlLight;

/* Everything the vertex shader reads, as ge.c's T&L uses it. 32-bit words only (std430). */
typedef struct GeTnlParams {
    float world[12], view[12], proj[16];   /* column-major, as GeState */
    float bone[96];                        /* the eight bone matrices */
    float vp[6];                           /* x, y, z scale, x, y, z centre (decoded float24) */
    float off[2];                          /* screen offset x, y in pixels */
    float tex[6];                          /* u scale, v scale, u offset, v offset, width, height */
    float fog[3];                          /* end, slope (after the inf/NaN rewrite), constant */
    uint32_t fog_mode;                     /* 0: factor 1, 1: the constant, 2: clamp((z+end)*slope) */
    uint32_t weights;                      /* skinning weights per vertex, 0..8 */
    uint32_t lighting;                     /* 1: lit (light_vertex), 0: the vertex colour */
    uint32_t mat_update;                   /* MATERIALUPDATE bits */
    uint32_t lit_alpha;                    /* lit alpha when MATERIALUPDATE bit 0 is clear */
    uint32_t amb_alpha;                    /* scene ambient alpha */
    float mat_amb[3], mat_dif[3], emissive[3], amb[3];
    float mat_spe[3];                      /* material specular colour */
    float spec_exp;                        /* the specular power, as light_vertex uses it */
    uint32_t separate;                     /* 1: the highlight is added after the texture */
    GeTnlLight light[GE_TNL_LIGHTS];
    uint32_t whole_depth;                  /* g_ge_whole_depth */
} GeTnlParams;

/* A PRIM for tnl_prim: `refs` holds `nrefs` vertex references in PRIM order, `tri` holds
 * `ntri` index triples into refs, each in the order ge.c submits that triangle (the cull and
 * strip-parity flips applied), so triangle k's vertices are refs[tri[3k]], refs[tri[3k+1]] and
 * refs[tri[3k+2]]. `box` bounds the projected vertices (from ge.c's clip-space bound). */
typedef struct GeTnlPrim {
    const GeTnlParams *params;
    const GeTnlVtx *refs;
    uint32_t nrefs;
    const uint32_t *tri;
    uint32_t ntri;
    float box[4];                      /* x0, y0, x1, y1: framebuffer pixels every vertex is in */
} GeTnlPrim;

/* ---- The GE's owner thread (#4276) --------------------------------------------------------
 *
 * ge.c, the GPU backend behind it and the guest memory a display list touches have one owner at a
 * time. By default that is the thread that runs guest code. With the developer switch
 * SR_GE_THREAD=1 (hle_ge.c, ge_thread.c) it is the GE thread from the moment a list is handed to
 * it until the list has stopped, and g_ge_thread_busy is 1 for that long. Each function that lets
 * the runtime thread see or change GE state calls ge_thread_gate first: it returns once the GE
 * thread has stopped, and from then on the runtime thread owns the GE again. On the GE thread
 * itself, and with the switch off, a gate does nothing.
 *
 * g_ge_thread_busy is written by the runtime thread alone, and only while the GE thread is
 * stopped. `why` names the reason in the run's GE_THREAD line. */
typedef enum GeThreadWait {
    GE_THREAD_WAIT_SYNC = 0,     /* sceGeListSync, sceGeDrawSync */
    GE_THREAD_WAIT_QUEUE,        /* another sceGe list or callback call */
    GE_THREAD_WAIT_VRAM_READ,    /* a CPU read of VRAM */
    GE_THREAD_WAIT_VRAM_WRITE,   /* a CPU store to VRAM */
    GE_THREAD_WAIT_CACHE,        /* cache maintenance, DMA and other CPU-write notices */
    GE_THREAD_WAIT_VBLANK,       /* a delivered VBLANK's host work */
    GE_THREAD_WAIT_PRESENT,      /* a present, a capture or the pause overlay */
    GE_THREAD_WAIT_STATE,        /* a read or change of GE state from outside a list */
    GE_THREAD_WAIT_SCHED,        /* the scheduler, on a clock that does not follow the host's */
    GE_THREAD_WAIT_END,          /* the run, or its program, ends */
    GE_THREAD_WAIT_COUNT
} GeThreadWait;
extern int g_ge_thread_busy;
void      ge_thread_gate_slow(GeThreadWait why);
static inline void ge_thread_gate(GeThreadWait why) {
    if (g_ge_thread_busy) ge_thread_gate_slow(why);
}
/* ge_thread.c's side. ge_thread_set_owner_hooks: how a gate waits, and what a fatal end reached on
 * the GE thread does (it does not return). ge_thread_adopt_current marks the calling thread as the
 * GE thread; ge_thread_is_current asks. ge_thread_set_busy hands the GE over (1) or takes it back
 * (0): while handed over, every CPU access to VRAM takes the checked path, where the gates are. */
void      ge_thread_set_owner_hooks(void (*wait)(GeThreadWait why), void (*fatal)(void));
void      ge_thread_adopt_current(void);
int       ge_thread_is_current(void);
void      ge_thread_set_busy(int busy);
/* What keeps the next list on the runtime thread, or NULL: a GE capture, the draw observer, the
 * transition trace, a scene consumer or a motion tap, whose state other code reads between
 * commands or whose record is defined by the synchronous order. */
const char *ge_thread_refusal(void);

/* Implemented in ge.c. */
void      ge_set_gpu_hooks(const GeGpuHooks *h);
const GeGpuHooks *ge_get_gpu_hooks(void);

/* Draw observer, for replay tools only (ge_replay --first-bad-draw, #2141). ge.c calls it
 * before each draw command of a list (PRIM, BEZIER, SPLINE, VAP and TRANSFERSTART), with
 * `index` counting the draws that ran since ge_set_draw_observer, the command word, its
 * address and the address the running list started at. A nonzero return stops the run before
 * that command: ge_run_list returns the command's address, and nothing of it has run. NULL,
 * the default, observes nothing. */
typedef int (*GeDrawObserver)(void *ctx, unsigned long index, uint32_t op,
                              uint32_t cmd_addr, uint32_t list_addr);
void      ge_set_draw_observer(GeDrawObserver fn, void *ctx);

/* ---- render-state motion tap (#2081) ------------------------------------------------------
 *
 * A listener for what ge.c computes on a PRIM's way to the rasterizer: the PRIM's identity and
 * projection state, each vertex reference before the perspective divide, every triangle and
 * sprite it assembles with the acceptance decision, and which of them a raster call draws.
 * Render-state motion pairs these between two frames to place an in-between frame's vertices
 * (src/rt/motion_tap.h keeps them and builds from them).
 *
 * No listener (NULL, the default): each site in ge.c is one test of the listener pointer and
 * nothing else. With one, the sites only read values ge.c already computed, so on ge.c's own
 * (CPU) transform path its pixels, depth, counters and traces are those of a run without it.
 * A listener does change the route, though: GPU transform and lighting (#318) declines every
 * PRIM while one is set, because that route forms no clip positions, so ge.c transforms them
 * instead, and such a PRIM is in neither of ge_tnl_counts' counts. Under SR_GPU_TNL a listener
 * therefore changes what draws a frame, not only what is counted.
 *
 * Only triangle and sprite PRIMs publish their primitives. A point, a line, a patch and an
 * immediate-mode vertex reach the rasterizer with no primitive published, so a listener reads
 * what they draw as unknown, never as the primitive before them. */

/* One vertex reference before the perspective divide. */
typedef struct GeMotionVtx {
    float clip[4];                     /* clip x, y, z, w; through mode: screen x, y, z and 1 */
    float u, v;                        /* texel coordinate, not yet multiplied by 1/w; of a projected one
                                        * (GeVtx.proj) s and t before the division by q, which the tap
                                        * does not pass */
    float fog_arg;                     /* the fog factor before its clamp to 0..1 (1 with fog off) */
    int   r, g, b, a;                  /* lit colour */
} GeMotionVtx;

/* GeMotionPrim.flags */
#define GE_MOTION_PRIM_DEPTH_CLIP 0x01u   /* GE_CLIPENABLE is on */
#define GE_MOTION_PRIM_CULL       0x02u   /* back faces are culled (never in clear mode) */
#define GE_MOTION_PRIM_FLAT       0x04u   /* a triangle takes its last vertex's colour: flat shading. A clear sprite has it too */
#define GE_MOTION_PRIM_FOG        0x08u   /* fog is on */
#define GE_MOTION_PRIM_INDEXED    0x10u   /* the vertex type has an index format */
#define GE_MOTION_PRIM_WHOLE_DEPTH 0x20u  /* depth is ge_whole_depth, not ge_mapped_depth */

/* GeMotionPrim.state_class: clear mode alone, or the fragment units that are on. */
#define GE_MOTION_CLASS_BLEND     0x01u
#define GE_MOTION_CLASS_ZTEST     0x02u
#define GE_MOTION_CLASS_ZWRITE    0x04u
#define GE_MOTION_CLASS_ATEST     0x08u
#define GE_MOTION_CLASS_CLEAR     0x10u

/* One PRIM command, as draw_prim decoded it. The pointers are valid during the call only. */
typedef struct GeMotionPrim {
    uint8_t  type;                     /* GE PRIM type, 0..7 */
    uint8_t  through;                  /* 1: through mode */
    uint16_t flags;                    /* GE_MOTION_PRIM_* */
    uint32_t count;                    /* vertex count of the command */
    uint32_t vtype;                    /* GE vertex type, index format included */
    uint32_t vbase, ibase;             /* vertex and index source address; ibase 0 when not indexed */
    uint32_t list_addr, cmd_addr;      /* where the running list started, and this command's address */
    uint32_t fbp, fbw, zbp, zbw;       /* colour and depth target, as GeState */
    uint32_t tex_addr;                 /* 0 when untextured */
    uint32_t clut_addr;                /* 0 when the texture has no CLUT */
    uint32_t state_class;              /* GE_MOTION_CLASS_* */
    float    viewport[6];              /* x, y, z scale, then x, y, z centre (decoded float24) */
    float    offset[2];                /* screen offset x, y in pixels */
    const float *view, *proj;          /* GeState's view (12 floats) and proj (16) */
    const uint8_t *index_bytes;        /* the PRIM's index bytes when they lie in main RAM, else NULL */
    uint32_t index_size;               /* count << (index format - 1); 0 when not indexed */
} GeMotionPrim;

/* What ge.c did with an assembled triangle or sprite. */
enum {
    GE_MOTION_DRAW = 0,                /* handed to the rasterizer whole */
    GE_MOTION_CLIP,                    /* a triangle across the near plane: handed over as fan pieces */
    GE_MOTION_DROP                     /* an acceptance test dropped it: never handed over */
};

/* Every callback must be set. They run on the thread that runs the GE list, inside the PRIM.
 *
 * prim      a PRIM command begins (every type, both modes).
 * tri       one assembled triangle of that PRIM: its three PRIM positions (0..count-1) in the
 *           order ge.c submits them, after the cull and strip-parity swap, the vertex
 *           references at those positions, and the decision. With GE_MOTION_DRAW the next
 *           raster call draws it.
 * fan       the next raster call draws piece `piece` (0 or 1) of the triangle last given with
 *           GE_MOTION_CLIP. Its vertices are made by the clip, not vertex references.
 * sprite    one assembled sprite: its two PRIM positions and corners. `nv` corners are given:
 *           2, or 1 when ge.c dropped the sprite on its first corner. With GE_MOTION_DRAW the
 *           next raster call draws it.
 * rastered  a triangle or sprite raster call returned (v2 NULL for a sprite), with the
 *           vertices it was given. It ends the primitive published for it, if one was:
 *           patches and immediate-mode vertices make it with nothing published.
 * line_point  a point (nv = 1) or line (nv = 2) raster call begins. Nothing is ever published
 *           for one, whatever issued it: a point or line PRIM, a patch drawn as points or
 *           lines, an immediate-mode point or line. */
typedef struct GeMotionTap {
    void *user;
    void (*prim)(void *user, const GeMotionPrim *p);
    void (*tri)(void *user, const uint16_t pos[3], const GeMotionVtx v[3], int decision);
    void (*fan)(void *user, int piece);
    void (*sprite)(void *user, const uint16_t pos[2], const GeMotionVtx *v, int nv, int decision);
    void (*rastered)(void *user, const GeVtx *v0, const GeVtx *v1, const GeVtx *v2);
    void (*line_point)(void *user, int nv);
} GeMotionTap;

/* Set the listener, or NULL for none. `tap` must stay valid until it is replaced. Call it
 * between lists, never from a callback. */
void      ge_motion_tap_set(const GeMotionTap *tap);

/* ---- widescreen Fill (#1881), the renderer layer ------------------------------------------
 *
 * Fill shows more of the 3D scene left and right of the PSP's 480x272 picture, which itself is
 * never changed: guest VRAM, depth, readbacks and captures are those of Fill off. Each display
 * framebuffer gets a host-only wing canvas, GE_WIDE_CANVAS_W x 272 like a target, holding both
 * wings of width D: guest x in [-D, 0) is canvas x [0, D), guest x in [480, 480 + D) is canvas
 * x [D, 2D). The canvas gets a shifted copy of every transform-mode triangle and sprite that
 * leaves the screen while the target is a display framebuffer and the scissor spans the
 * screen's width, and two through-mode kinds stretched across the wings: clear-mode sprites
 * that reach a screen edge and untextured whole-screen sprites (fades), in one piece or in
 * neighbouring strips that may each have a scissor of their own (#5870). Other 2D stays in the
 * centre, and CPU writes and block transfers do not reach the wings. Without a GPU backend the
 * software rasterizer draws the canvases (ge_wide_canvas); with one, its wing hooks do.
 *
 * Off (D = 0) is the default and creates nothing. The presenter composes left wing, picture
 * and right wing into one (480 + 2D) x 272 image. */
#define GE_WIDE_CANVAS_W 512
/* 2D must fit the canvas, the GE's widest framebuffer: 480 + 2 * 256 = 992 columns, about 32.8:9
 * (21:9 needs 76, 32:9 needs 240). */
#define GE_WIDE_MAX_WING 256
/* The wing width that widens 480x272 to a window_w x window_h window: a multiple of 4 (the
 * software dither and mip-span phase stay the guest's), 0 for a window no wider than 30:17. */
int       ge_wide_wing_for(int window_w, int window_h);
/* The wing width for a chosen Widescreen Fill picture shape (AceWideShape: 0 adaptive follows
 * window_w x window_h; 1 = 16:9, 2 = 21:9, 3 = 32:9 use that fixed ratio), capped at
 * GE_WIDE_MAX_WING and rounded down to a multiple of 4. */
int       ge_wide_wing_for_shape(int shape, int window_w, int window_h);
/* Turn Fill on with wing width `wing` (rounded down to a multiple of 4, capped), or off with 0.
 * A change clears every canvas. Returns the width in use. */
int       ge_wide_set_wing(int wing);
/* Whether the clip_x_widen hook may scale (the run's Ace cull key, after Widescreen is up), and how
 * many matrices it has scaled so far (the run reports the key as confirmed once that is above 0). */
void      ge_wide_set_cull(int on);
unsigned long ge_wide_cull_calls(void);
/* Matrix uses left unscaled because the hook's 4096-entry table was full of matrices whose widened
 * words were all still in guest memory (contract 11.3.6). */
unsigned long ge_wide_cull_untracked(void);
/* The hook's table: its size, and the fill at which a new address first drops the entries whose
 * words are gone from guest memory; and the entries it holds now (the self-test checks the bound). */
#define GE_CULL_SEEN 4096u
#define GE_CULL_SWEEP_AT (GE_CULL_SEEN / 4u * 3u)
unsigned  ge_wide_cull_table_live(void);
int       ge_wide_wing(void);
/* The display was given framebuffer `fb_addr`: its canvas exists from now on. The last two
 * distinct addresses keep canvases (double buffering). No effect while Fill is off. */
void      ge_wide_note_display(uint32_t fb_addr);
/* Whether fb_addr's canvas holds wings of the frame in fb_addr: a wing primitive was drawn
 * there since the canvas was last cleared. A primitive a backend dropped does not count.
 * ge_wide_shown(fb_addr) marks the frame shown; the next triangle or sprite drawn into fb_addr
 * begins a new frame and clears the canvas first. So a frame presented twice keeps its wings,
 * and a new frame whose wings were not drawn shows black wings, never the last frame's. */
int       ge_wide_drawn(uint32_t fb_addr);
void      ge_wide_shown(uint32_t fb_addr);
/* Changes whenever fb_addr's canvas is cleared (a new display buffer, a new wing width); never
 * 0 for an existing canvas, 0 for none. A backend clears its own canvas when it changes, so
 * both renderers start each canvas from the same black, depth-0 state. */
uint32_t  ge_wide_epoch(uint32_t fb_addr);
/* The software renderer's Fill picture for fb_addr into out, (480 + 2D) x 272 words: the left
 * wing, `frame` (480 x 272 words, the frame as the presenter shows it), then the right wing, each
 * canvas word through convert(word, GE pixel format). Wings the frame did not draw
 * (ge_wide_drawn) are 0, black. Returns the picture's width, or 0 with Fill off. */
int       ge_wide_picture(uint32_t fb_addr, const uint32_t *frame, uint32_t *out,
                          uint32_t (*convert)(uint32_t word, int fmt));
/* The software canvas of fb_addr: GE_WIDE_CANVAS_W raw framebuffer words per row, in format
 * *fmt (GE pixel format 0..3); NULL when none was drawn by the software rasterizer. */
const uint32_t *ge_wide_canvas(uint32_t fb_addr, int *fmt);
/* The software renderer's host twin, Enhanced 32-bit colour (#2050, ENHANCEMENT_CONTRACT.md
 * 10.11; ge.c's comment at s_twin_mode). ge_twin_present_row fills `width` RGBA8 words (red in
 * the low byte) of row `y` of the framebuffer at fbaddr (GE format fmt 0..3, stride in pixels,
 * 0 = 512): the twin's colour where its slot is valid, else the pixel as the CPU presenter
 * converts it. It returns 0, and writes nothing, while the twin is off, while a GPU backend is
 * registered, with SR_GPU_TWIN_CAPTURE=authentic, or for a row outside VRAM. ge_twin_mode: -1
 * not decided yet, 0 off, 1 full colour, 2 native. ge_twin_set_mode (selftests): 1 or 2 turn it
 * on with every slot empty (returns 0 when it cannot be allocated), 0 turns it off, -1 decides
 * again from the environment on the next colour write; each frees the slots it no longer needs. */
int       ge_twin_present_row(uint32_t fbaddr, int fmt, uint32_t stride, int y, uint32_t *out_rgba, int width);
int       ge_twin_mode(void);
int       ge_twin_set_mode(int mode);
/* Called once a launch line's twin=on cannot be met because this renderer could not allocate
 * the twin (#2150); the runtime registers its boot-event writer before any GE work. */
void      ge_set_twin_refusal_report(void (*report)(void));
/* GPU transform and lighting (#318): on with SR_GPU_TNL=1, or set here (-1 re-reads the
 * environment). The counts are PRIMs the backend drew and PRIMs ge.c found ineligible or the
 * backend declined, since the last reset. */
void      ge_tnl_set_enabled(int on);
int       ge_tnl_enabled(void);  /* the same resolved request used by the draw path */
void      ge_tnl_counts(unsigned long long *taken, unsigned long long *cpu, int reset);
/* Why each of those `cpu` PRIMs kept ge.c's T&L: one count per reason. A PRIM is counted once,
 * under the first reason ge.c finds: the draw's state in enum order up to LIGHT_RANGE, then
 * ALLOC, then each vertex in turn (VERTEX_RANGE for its position, normal or weights before
 * TEXCOORD_RANGE for its UV), then CLIP, then BACKEND. The counts sum to `cpu`, and a reset
 * through either function clears both.
 * A PRIM never offered (the switch off, no tnl_prim hook, fewer than 3 vertices, Fill on, a
 * motion tap set) is in neither, nor is one dropped because its depth surface could not be
 * prepared.
 * With SR_GESTAT, while the route is on (SR_GPU_TNL=1 and a backend with tnl_prim, as with
 * SR_GPU_GE=1, from the first transform-mode triangle draw), each stat window prints
 *   GESTAT-TNL f=<vblank> taken=<n> cpu=<n>: clear=<n> flat=<n> ... backend=<n>
 * with every reason in enum order: that window's counts alone, kept apart from these totals and
 * their resets. */
typedef enum GeTnlReason {
    GE_TNL_WHY_CLEAR = 0,       /* clear mode */
    GE_TNL_WHY_FLAT,            /* flat shading */
    GE_TNL_WHY_DIAGNOSTIC,      /* the GE timing model, SR_RTRACE or the primitive profile is on */
    GE_TNL_WHY_TEXGEN,          /* texture map mode 1 or 2 */
    GE_TNL_WHY_MATRIX_RANGE,    /* a WORLD, VIEW, PROJ or bone entry outside 0 or 2^-40..2^40 */
    GE_TNL_WHY_VIEWPORT_RANGE,  /* a viewport scale or centre outside that range */
    GE_TNL_WHY_TEXCOORD_RANGE,  /* the texture scale or offset, or a vertex UV, outside it */
    GE_TNL_WHY_FOG_RANGE,       /* a finite fog end or slope outside it */
    GE_TNL_WHY_LIGHT_RANGE,     /* a light's position, attenuation or cone outside that range */
    GE_TNL_WHY_ALLOC,           /* the vertex or triangle buffer could not grow */
    GE_TNL_WHY_VERTEX_RANGE,    /* a position, normal or weight outside that range */
    GE_TNL_WHY_CLIP,            /* the clip-space bound: near plane, screen grid or depth range */
    GE_TNL_WHY_BACKEND,         /* the backend's tnl_prim declined */
    GE_TNL_WHY_COUNT
} GeTnlReason;
void        ge_tnl_reason_counts(unsigned long long out[GE_TNL_WHY_COUNT], int reset);
const char *ge_tnl_reason_name(int why);   /* "clear", "flat", ...; NULL out of range */
/* Finer Bezier and spline patches (#2053, ENHANCEMENT_CONTRACT.md 10.14): a host factor on the
 * guest's PATCHDIVISION for triangle patches, from the tess key of the SR_ACE launch line (off,
 * 2, 3 or 4; an authentic run has none). It alters GE timing under SR_GE_TIMING=1.
 * ge_patch_tess_init(factor) is called with the run's effective factor: 0 or 1 leave the PSP's
 * division, 2..4 turn the feature on, print its start lines and register ge_patch_tess_exit_report
 * with sr_at_process_end, which prints the run's `PATCH_TESS: exit (quads=, capped_draws=)` line.
 * It returns the factor in use (1: the PSP's division). ge_patch_tess_set is the selftest seam
 * (1..4, anything else is 1). The counts are since the run started: patch quads drawn, and
 * draws whose factor was lowered to stay within the vertex cap. */
int       ge_patch_tess_init(int factor);
int       ge_patch_tess_set(int factor);
void      ge_patch_tess_counts(unsigned long long *quads, unsigned long long *capped);
void      ge_patch_tess_exit_report(void);
/* Patch draws (BEZIER, SPLINE) that drew nothing because their working buffers could not be
 * allocated, since the run started; ge.c names the first. */
unsigned long long ge_patch_alloc_failures(void);
/* Test seam: the power of the lighting's specular and powered-diffuse terms (ge.c). */
float     ge_light_pow_for_test(float x, float e);
/* Post-write notification for CPU-side writes that may alias GPU-cached framebuffers
 * (movie decode, DMA memcpy). No-op when no GPU backend is registered. */
void      sr_gpu_vram_dirty(uint32_t addr, uint32_t bytes);
/* Movie frames (#1880): a movie decoder that writes a picture into guest memory
 * (sceMpegAvcDecode, sceMpegAvcCsc, sceMpegBaseCscAvc, the PSMF player) notes its span, and
 * sr_video_frame_recent says whether a texture's bytes overlap a span written in the last
 * 120 VBLANKs. The Vulkan GE's texture dump skips such a texture: a movie is a new picture
 * every frame, not a texture to replace. The last 8 distinct spans are kept. */
void      sr_video_frame_note(uint32_t addr, uint32_t bytes);
int       sr_video_frame_recent(uint32_t addr, uint32_t bytes);
/* A stop that ends the run with _Exit skips atexit, so every stop that finishes a video recording
 * (sr_videorec_finish_status) calls sr_texdump_exit_finish first (tools/test_dispatch_fatal_policy.py
 * checks each one). It runs what the Vulkan GE's texture dump registered when it started: the
 * files handed to its workers land, within a bounded wait, and are counted, and the exit line is
 * printed. A run whose dump never started registers nothing, and the call does nothing. */
void      sr_texdump_exit_hook(void (*finish)(void));
void      sr_texdump_exit_finish(void);
/* Movie provenance (#2111): which guest pixels hold a decoded movie picture, for the movie
 * upscaler and captions. Host-side metadata only: nothing here reads
 * or writes guest-visible state beyond hashing the picture's own bytes, and with tracking off
 * (the default, and always in an authentic run) every call is a no-op and nothing matches.
 * The media HLE (mpeg.c's sceMpegAvcDecode and 8888 sceMpegAvcCsc, hle_mpeg.c's PSMF player
 * video output) notes each picture it writes, after the write; the renderer matches a texture
 * it uploads or a target it presents against the notes. A note holds the picture's movie address
 * (sr_movie_address), stride in pixels, GE pixel format (0 5650, 1 5551, 2 4444, 3 8888), size, a
 * sequence number from one increasing clock, and a hash of its rows taken when it was written.
 * A picture converted strip by strip, top to bottom, is one note that grows with each strip
 * (sr_movie_note_strip), so the number of strips does not matter. A strip is known by where the
 * decoder's planes hold its rows, never by sceMpegAvcCsc's range y, which selects no rows.
 * A note stops matching when:
 *   - its bytes change (every match re-hashes the rows: a CPU, DMA or software-GE write over
 *     any pixel, or the buffer reused for anything else);
 *   - a later picture is noted over any of its bytes (it is replaced);
 *   - its decoder is deleted or released (sr_movie_forget_owner), or tracking is turned off;
 *   - SR_MOVIE_NOTES newer pictures were noted (the oldest is dropped).
 * A picture written through one of the two VRAM views that reorder bytes (0x042, 0x046; Hot Shots
 * Tennis decodes this way) is noted at its address in that view and read back through it, so only a
 * texture given through the same view, or a copy of its rows, matches it. One with a format or size
 * outside the GE's is never noted. Every read of a picture's bytes (the hash, the copy comparison)
 * is checked but not prepared: it reads guest memory as it is and never pulls GE writes held only in the GPU's image back into
 * guest VRAM, since that would be guest-visible. Such writes are therefore invisible to the
 * "unchanged" check; the target rule guards them with the target's write clock, and the texture
 * rule by never matching a texture the renderer serves from a target (tsrc, tsnap). The renderer adds its own rules for draws (ge_gpu.c, "Movie frames"). Guest thread
 * only, like the HLE and the GE. */
#define SR_MOVIE_NOTES 8
typedef struct SrMoviePicture {
    uint32_t addr;                         /* sr_movie_address of the first pixel */
    uint32_t stride, fmt, width, height;   /* stride and size in pixels */
    uint32_t owner;                        /* the decoder's guest handle */
    uint32_t below;                        /* SrMovieRows.below of its last rows; 0: it never grows */
    uint64_t seq;                          /* > 0; later notes have larger numbers */
    uint64_t first;                        /* seq when its first strip was noted; seq for one strip */
    uint64_t hash;                         /* of the rows when noted */
    int one_colour;                        /* every pixel is the same: never matched as a copy */
    uint64_t caption;                      /* ace_captions_current at decode */
} SrMoviePicture;
void      sr_movie_set_tracking(int on);
int       sr_movie_tracking(void);
/* The last sequence number handed out (0 before the first note): a draw that stores it can
 * later tell whether a picture was noted after it. */
uint64_t  sr_movie_clock(void);
/* The address notes and matches use: SR_PHYS, with VRAM at 0x04000000 + offset, but a reordering
 * view keeps its own address (0x042xxxxx, 0x046xxxxx). */
uint32_t  sr_movie_address(uint32_t addr);
void      sr_movie_note_picture(uint32_t owner, uint32_t addr, uint32_t stride, uint32_t fmt,
                                uint32_t width, uint32_t height);
/* Where a conversion's rows lie in the decoded picture: the guest address of the first row's first
 * luma byte, of the byte the row below the last has there, and the picture's height in rows. */
typedef struct SrMovieRows { uint32_t at, below, height; } SrMovieRows;
/* The same for a conversion of some of a picture's rows. Rows of one owner right below a held
 * note's, in the decoded picture and in guest memory alike, extend that note, up to the picture's
 * height. rows NULL: a whole picture, which no strip extends. caption: ace_captions_current when the
 * picture was decoded. */
void      sr_movie_note_strip(uint32_t owner, uint32_t addr, uint32_t stride, uint32_t fmt,
                              uint32_t width, uint32_t height, const SrMovieRows *rows, uint64_t caption);
/* The caption of the movie picture in a frame the CPU shows, 0 for none. */
uint64_t  sr_movie_frame_caption(uint32_t addr, uint32_t stride, uint32_t fmt);
void      sr_movie_forget_owner(uint32_t owner);
/* 1 when the note with this sequence number is still held (not replaced, forgotten or dropped);
 * its bytes are not re-hashed. */
int       sr_movie_alive(uint64_t seq);
/* The note whose picture holds the pixel at movie address `addr` with this stride and
 * format, re-hashed and unchanged: 1 and *out, or 0. (x, y) is that pixel in the picture. */
int       sr_movie_find_pixel(uint32_t addr, uint32_t stride, uint32_t fmt, SrMoviePicture *out,
                              uint32_t *x, uint32_t *y);
/* The newest note whose picture's rows, compared byte for byte, start at movie address `addr`
 * with this stride and format and fit in max_w x max_h pixels, the note itself unchanged: 1 and
 * *out, or 0. A copy the game made with its own code (no HLE call sees it) is found this way; a
 * converted, scaled, swizzled or partial copy is not, and neither is a copy of a picture of one
 * colour (a fade to black), which any plain texture would match. A texture that is not the picture is
 * refused within its first differing bytes; a copy costs one comparison and one hash of the note. */
int       sr_movie_find_copy(uint32_t addr, uint32_t stride, uint32_t fmt, uint32_t max_w,
                             uint32_t max_h, SrMoviePicture *out);
/* The newest note whose whole picture lies in canonical [lo, hi) with this stride and format,
 * noted after sequence `after`, re-hashed and unchanged: 1 and *out, or 0. */
int       sr_movie_find_in(uint32_t lo, uint32_t hi, uint32_t stride, uint32_t fmt, uint64_t after,
                           SrMoviePicture *out);
/* Notes dropped because all SR_MOVIE_NOTES slots were held, and whether any note is held now (both
 * for the renderer's movie counts). */
uint64_t  sr_movie_dropped(void);
int       sr_movie_held(void);
void      sr_vram_mark_renderer_pending(void);
int       ge_zbuf_prepare_current(void);
int       ge_zbuf_materialize_current(void);
/* The rows of a depth buffer at `base` (0x04......): 272, or the whole ones before the end of VRAM. */
uint32_t  ge_zbuf_rows(uint32_t base, uint32_t stride);
/* PSP-GE-DEPTHMAP-001. An 8888 picture rotates bits 5..9 of the absolute depth address
 * left once before the XOR. Both layouts stay in the same 16 KiB block. */
static inline uint32_t ge_zbuf_permute(uint32_t a, int depth_8888) {
    if (!depth_8888) return a;
    return (a & ~0x3E0u) | ((a & 0x1E0u) << 1) | ((a & 0x200u) >> 4);
}

static inline uint32_t ge_zbuf_guest_address(uint32_t a, int depth_8888) {
    return ge_zbuf_permute(a, depth_8888) ^ 0x2040u;
}

int       ge_zbuf_guest_span_bounds(uint32_t base, uint32_t stride, int depth_8888,
                                     uint32_t *first, uint32_t *end);
void      ge_zbuf_invalidate_guest_span(uint32_t addr, uint32_t bytes);
void      ge_zbuf_note_external_write(void);
GeState  *ge_state_ptr(void);
/* Changes whenever GE state may have changed (each list command, init, replay restore), so a
 * consumer can keep values derived from GeState until it moves. */
uint32_t  ge_state_serial(void);
/* A write through ge_state_ptr() outside a list command does not move the serial by itself:
 * the writer calls this before the next draw, or the consumers keep values derived from the
 * old state (ge.c's lighting inputs, the Vulkan backend's per-draw state template). */
void      ge_state_note_external_write(void);
/* Changes at each ge_run_list call, a resumed list's included. Guest code runs only between two
 * calls, so main RAM a consumer has read in this run has not been rewritten by the guest since. */
uint32_t  ge_run_serial(void);

/* What the PSP's texture cache would hold, counted and never used (SR_GPU_STATS=2; ge.c's texcache_*). */
typedef struct {
    unsigned long long prims;        /* textured PRIMs and patches */
    unsigned long long held;         /* of them, with a texel that the cache still held */
    unsigned long long old_ram;      /* of the held ones, with such a texel that main RAM no longer holds */
    unsigned long long old_vram;     /* the same in VRAM: drawn or copied over, or written by the CPU */
    unsigned long long unsure;       /* PRIMs whose old texels only a triangle's box brought in: it may not have read them */
    unsigned long long flushes;      /* TEXFLUSH commands */
} GeTexcacheCounts;
void      ge_texcache_count_enable(int on);
void      ge_texcache_counts(GeTexcacheCounts *out);
uint16_t *ge_zbuf_ptr(void);        /* 272*512 entries, row stride = ge_zbuf_stride() */
uint32_t  ge_zbuf_stride(void);
/* Colour-target pixel accesses the GE made in place and through the guest accessors. */
void ge_fb_access_counts(unsigned long long *direct, unsigned long long *accessor);
/* Decode the CURRENT texture (ge.tex_addr, tex_w x tex_h) to RGBA8 through the exact
 * sampler path the software rasterizer uses (swizzle + CLUT + format). A side declared above
 * GE_TEX_FETCH_MAX decodes that many texels (ge_tex_fetch_size). out must hold that many words
 * a side; layout is row-major, r|g<<8|b<<16|a<<24. */
void      ge_decode_tex_rgba(uint32_t *out);
/* Decode mip level `level` (1-7) of the CURRENT texture the same way: the level's own
 * address, buffer width and size (tex_mip_*), with level 0's format, swizzle and CLUT
 * (TEXMODE's multi-CLUT bit offsets the level's CLUT entries, #2031).
 * out must hold that level's (1 << tex_mip_wlog2) * (1 << tex_mip_hlog2) words. */
void      ge_decode_tex_level_rgba(uint32_t level, uint32_t *out);
typedef enum {
    GE_CAPTURE_TEXTURE_INVALID,
    GE_CAPTURE_TEXTURE_SPARSE,
    GE_CAPTURE_TEXTURE_VRAM
} GeCaptureTextureStorage;
/* Classify the decoder's active footprint against the eager VRAM snapshot. */
GeCaptureTextureStorage ge_capture_texture_storage(uint32_t level);
/* Record the decoder's active reads from one retained sparse level. */
int       ge_capture_note_texture_level(uint32_t level, const uint8_t *resident, uint32_t available);
/* Decode one linear surface of guest memory to RGBA8 for the developer VRAM viewer (#314):
 * format 0-3 is a colour PSM (5650, 5551, 4444, 8888) expanded as the texture decoder does,
 * 11 is DEPTH16 shown as the VRAMDUMP decoder shows it. `stride` is in pixels. The whole
 * rectangle is checked readable before any byte is read, and the bytes are copied as stored
 * (sr_guest_copy_in: no scalar accessor, GE capture or watch hook runs). Like every guest
 * read, a span the GPU rasterizer still owns is first brought back to guest memory (the
 * coherence step a CPU read of it takes), so the view shows what the guest would read;
 * nothing else is written but `out` (width * height words). Returns 0, reading nothing, for
 * an unreadable rectangle or unsupported arguments. */
#define GE_VRAM_VIEW_MAX_WIDTH 512u
#define GE_VRAM_VIEW_MAX_HEIGHT 512u
int       ge_vram_decode_surface(uint32_t addr, uint32_t width, uint32_t height,
                                 uint32_t stride, uint32_t format, uint32_t *out);
#ifdef SR_GE_VRAM_DECODER_CLI
/* The standalone decoder's entry into ge.c (built only with -DSR_GE_VRAM_DECODER_CLI):
 * decodes the surface described by the arguments from the captured VRAM image. */
int       ge_vram_cli_decode(uint32_t addr, uint32_t width, uint32_t height, uint32_t stride,
                             uint32_t format, uint32_t swizzled, uint32_t clut_addr,
                             uint32_t clut_format, const uint8_t *clut_ram,
                             const uint8_t *arena, uint32_t *pixels, int depth_8888);
#endif
/* Level 0 of the texture the GE state names now (tex_addr, tex_w x tex_h, any PSM, swizzle and
 * the loaded CLUT), decoded by ge_decode_tex_rgba for the viewer. Refused (0, nothing read)
 * while a GE capture is active, when the texture's bytes are not all readable, when it is
 * larger than GE_VRAM_VIEW_MAX_*, or when `capacity` words cannot hold it. */
int       ge_vram_decode_bound_texture(uint32_t *out, size_t capacity);
/* The developer VRAM viewer's sources and its decode (#314), shared by gui.c's pause page and
 * vram-view-identity-selftest so both run the same code. A window is an address, a row stride
 * and a size in pixels, and a format: a colour PSM 0-3, GE_VRAM_VIEW_DEPTH16, or for the
 * texture source its own PSM 0-10. */
#define GE_VRAM_VIEW_DEPTH16 11u
enum {
    GE_VRAM_VIEW_DISPLAY = 0,   /* the framebuffer on screen (the display's, not the GE's) */
    GE_VRAM_VIEW_DRAW,          /* the GE's render target */
    GE_VRAM_VIEW_DEPTH,         /* the GE's depth buffer */
    GE_VRAM_VIEW_TEXTURE,       /* level 0 of the texture the last draw bound */
    GE_VRAM_VIEW_SOURCES
};
typedef struct {
    uint32_t addr, stride, width, height, format;
} GeVramWindow;
typedef struct {
    GeVramWindow window[GE_VRAM_VIEW_SOURCES];
    uint8_t present[GE_VRAM_VIEW_SOURCES];   /* the display or the GE state names that surface */
    uint8_t texture_swizzled;
} GeVramSources;
/* The surfaces the viewer offers, as the VRAMDUMP sidecar names them: the displayed
 * framebuffer (shown_valid, at shown_addr with shown_stride and colour format shown_fmt,
 * 480 x 272), the draw target (ge_framebuffer(), FBW, FBPSM), the depth buffer (ZBP folded onto
 * 0x04000000, ZBW or else FBW or else 512, DEPTH16) and the bound texture (its address, buffer
 * width, size and PSM). A surface the state does not name is absent. Reads only. */
void      ge_vram_view_sources(uint32_t shown_addr, uint32_t shown_stride, uint32_t shown_fmt,
                               int shown_valid, GeVramSources *out);
/* Decodes what the viewer shows for `window` into `out` (`capacity` words) with alpha made
 * opaque, as the PSP display shows a framebuffer: the bound texture through
 * ge_vram_decode_bound_texture when `texture` is set (the window then only names it), any other
 * window through ge_vram_decode_surface. Stores the decoded size in *width and *height.
 * Returns GE_VRAM_VIEW_SHOWN, or a refusal; after a refusal `out` holds nothing to show
 * (a surface whose later row stops being readable mid-copy may have written earlier rows). */
enum {
    GE_VRAM_VIEW_SHOWN = 0,
    GE_VRAM_VIEW_UNREADABLE,          /* the window cannot be read now */
    GE_VRAM_VIEW_TEXTURE_REFUSED,     /* outside guest memory, over 512 pixels, or a GE capture runs */
    GE_VRAM_VIEW_NO_ROOM,             /* `out`, or a surface's window, is NULL; or `out` is
                                         smaller than the window */
    GE_VRAM_VIEW_CAPTURE_LOST,        /* no such capture, or its image file is missing or
                                         changed since it was written */
    GE_VRAM_VIEW_CAPTURE_TEXTURE      /* a captured texture that is not a linear colour
                                         surface (swizzled, palette or compressed) */
};
int       ge_vram_view_decode(int texture, const GeVramWindow *window, uint32_t *out,
                              size_t capacity, uint32_t *width, uint32_t *height);
/* The CLUT loads seen so far: the size of the last one and the largest, in bytes (0 before the
 * first). PPSSPP's palette identity for texture replacement is built from them. */
void      ge_clut_load_extent(uint32_t *last_bytes, uint32_t *max_bytes);
/* Record a CLUT load of `bytes` (what GE_LOADCLUT does first; selftests that fill the palette
 * directly call it to say how much they loaded). */
void      ge_clut_note_load(uint32_t bytes);
void      ge_replay_restore(const GeState *state, const uint16_t *zbuf);
/* The colour target `state` draws to, as ge.c's software renderer addresses it: a VRAM view
 * (an offset below 2 MiB or any 0x?4xxxxxx address) folded onto 0x04000000 | (fbp & 0x1FFFFF),
 * a main-RAM target (render-to-RAM) kept as it is, masked to 28 bits. */
uint32_t  ge_fb_addr_of(const GeState *state);
void      ge_cpu_profile_reset(void);
void      ge_cpu_profile_get(GeCpuProfileStats *out);
/* The software GE's per-draw transformed-vertex cache (SR_GE_VERTEX_CACHE_DISABLE): triangle
 * vertex uses it served, uses it transformed, and uses it bypassed (always transformed: a vertex
 * outside plain RAM, or any vertex of a draw whose colour target is in RAM), whole run, counted
 * whether or not a profile is on (SR_GESTAT's GESTAT+ line prints each window's share as
 * vcache_hits, vcache_misses and vcache_bypasses). With the cache off, and in draws that never
 * use an address twice (a non-indexed list, or a non-indexed strip with its rolling pair),
 * none counts. */
extern unsigned long g_ge_vertex_cache_hits, g_ge_vertex_cache_misses, g_ge_vertex_cache_bypasses;
/* Calls of the specular power light_vertex avoided, whole run: a term whose light or material
 * specular colour is zero in every channel adds +0, so its half vector and power are not computed
 * (#1296). Each such term counts, whatever the exponent, when the vertex faces the light. */
extern unsigned long g_ge_specular_skips;
/* Vertex decodes, whole run, that read a vertex in VRAM from its host bytes after one check of
 * its span (ge_vram_quiet_span), in place of one read preparation per field. */
extern unsigned long g_ge_vertex_vram_spans;
/* List words, whole run, the GE read from VRAM, and the VRAM read checks they cost: one per
 * word read by its own load (which prepares its bytes), plus one per window of words checked
 * at once (SR_GE_LIST_WINDOW_DISABLE turns the window off; then the two are equal). */
extern unsigned long g_ge_list_vram_words, g_ge_list_vram_checks;
/* Re-read SR_GE_LIST_WINDOW_DISABLE at the next list word (ge.c latches it); for selftests
 * that compare both settings in one process. */
void      ge_list_window_reload_env(void);
/* Re-read SR_GE_VERTEX_CACHE_DISABLE at the next draw (ge.c latches it); for selftests that
 * compare both settings in one process. */
void      ge_vertex_cache_reload_env(void);
/* Check a ge_cpu_profile_get() snapshot against every GeProfileCheck relation and return
 * the mask of failed checks (0 when consistent; every bit when stats is NULL).  Pure: no
 * I/O, environment, or global state, so it adds nothing to the GE paths that produce the
 * counters.  Sums are compared exactly, never modulo 2^64.  The relations hold for a
 * snapshot taken between ge_run_list() calls (ge_replay reads it after its lists end); one
 * taken from inside a GPU hook can see a draw half counted.  When detail is non-NULL it
 * receives a NUL-terminated description of the lowest-numbered failed check, or an empty
 * string. */
uint32_t  ge_cpu_profile_validate(const GeCpuProfileStats *stats, char *detail,
                                  size_t detail_size);
/* Stable lower-case name of a check, or "unknown". */
const char *ge_profile_check_name(GeProfileCheck check);
/* Capture one bounded, present-aligned VRAM image and its GE state sidecar. */
int       ge_vramdump_write(const char *directory, uint32_t vblank,
                            uint32_t display_addr, uint32_t display_stride,
                            uint32_t display_format);
/* The VRAM viewer's Capture row (#314): the captures ge_vramdump_write wrote in this run,
 * oldest first (the first GE_VRAM_CAPTURE_MAX; SR_VRAMDUMP takes at most that many).
 * ge_vram_capture_info gives capture `index`'s VBLANK and the viewer's sources as they stood
 * at that present (ge_vram_view_sources, the display from the capture's own arguments);
 * 0 for no such capture. */
#define GE_VRAM_CAPTURE_MAX 8u
unsigned  ge_vram_capture_count(void);
int       ge_vram_capture_info(unsigned index, uint32_t *vblank, GeVramSources *sources);
/* ge_vram_view_decode for capture `index`: decodes `window` from the raw image the capture
 * wrote, read back from its file and checked against a digest of the bytes written, instead
 * of from guest memory now. A colour (PSM 0-3) or DEPTH16 window wholly inside the captured
 * 2 MiB, VRAM mirrors folded; a texture (`texture` set, `window` its level 0) only when it is
 * linear PSM 0-3 (else GE_VRAM_VIEW_CAPTURE_TEXTURE). Reads no guest memory or GE state. */
int       ge_vram_capture_decode(unsigned index, int texture, const GeVramWindow *window,
                                 uint32_t *out, size_t capacity, uint32_t *width,
                                 uint32_t *height);

#endif /* GE_SHARED_H */
