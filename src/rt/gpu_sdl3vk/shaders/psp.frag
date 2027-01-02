#version 450
// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
// pixel_light (SR_PIXEL_LIGHT) translates src/rt/ge.c's light_vertex into GLSL.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors
#ifdef SR_DST_INTERLOCK
/* The ordered destination-read variant (#2109; ge_gpu.c, psp_frag_rmw.inc): the draw reads and
 * stores its own target as a storage image inside a pixel-ordered interlock, so every primitive of
 * a batch sees what the primitives before it stored. Early fragment tests: a fragment the depth
 * test rejects never reaches the store. A run that holds a batch whose shader kill would have to
 * undo an early depth write (ge_gpu.c rmw_shader_depth) is drawn with k_ztest set instead: the
 * pipeline tests no depth, and the shader tests and writes it in the critical section. */
#extension GL_ARB_fragment_shader_interlock : require
layout(pixel_interlock_ordered) in;
layout(early_fragment_tests) in;
#endif

/* PSP GE fragment stage uber-shader, Phase 1. Mirrors ge.c shade() + zrange_ok():
 * texfunc 0-7 (modulate/decal/blend/replace/add) with the RGBA and color-double bits,
 * programmable alpha test, fog mix, and the minz/maxz depth-range DISCARD (transform
 * mode only -- it is a kill test on the PSP, not a clamp). Clear-mode draws bypass
 * texturing/alpha-test/fog like put_px_rgba does. Simple blends and write masks are VK
 * fixed-function state chosen by ge_gpu.c; blend states fixed-function Vulkan cannot
 * express (doubled DST-alpha factors, absdiff, two distinct FIX constants, post-blend
 * 16-bit quantization/dither) run HERE against a destination snapshot (u_dst, taken at
 * batch-build time -- overlapping primitives inside one batch read the pre-batch
 * destination, the standard shader-blend hazard; the SR_DST_INTERLOCK variant reads and
 * stores the target itself in an ordered interlock instead, #2109). Colors are computed in 0..255 space
 * to track the integer formulas in shade()/blend_chan(). */
layout(location = 0) noperspective in vec2  v_uv;
layout(location = 1) noperspective in float v_rw;
layout(location = 2) noperspective in float v_fog;
layout(location = 3) noperspective in vec4  v_color;
layout(location = 4) flat in uvec4 v_uvbox;  /* raw bits: edge clamp range (ge_gpu.c uv_edge_axis), or a
                                                triangle's level of detail (ge_gpu.c tri_lod_box) */
layout(location = 6) flat in vec2 v_vtxa;    /* vertex A of that triangle, in guest pixels */
layout(location = 5) noperspective in vec3 v_highlight;   /* ge.c GeVtx::highlight, 0 for most draws */
layout(location = 7) flat in uvec4 v_plane[3];
#ifdef SR_PIXEL_LIGHT
/* Light for every pixel (docs/ENHANCEMENT_CONTRACT.md 10.30; ge_gpu.c, psp_light_frag.inc): the corner's place,
 * normal and colour before the light, and the lamps of its draw. */
layout(location = 10) noperspective in vec4 v_lpos;    /* over w, and 1/w itself: v_rw is over q under a projected texture */
layout(location = 11) noperspective in vec3 v_lnrm;    /* over w */
layout(location = 12) noperspective in vec3 v_lcol;    /* not over w: a PSP blends colours straight across the screen */
layout(location = 13) noperspective in vec4 v_lface;   /* how much of the triangle faces each lamp: 1 or 0 at a corner */
layout(location = 14) flat in uint v_lamps;            /* 0xFFFFFFFF: the corners' own light stays */
#endif

#ifndef SR_DST_INTERLOCK
layout(location = 0) out vec4 o_color;
#endif

layout(set = 0, binding = 0) uniform sampler2D u_tex;
/* The same image with a texel's four bytes in one word, R lowest: what the whole-number filter reads (whole_level). An image
 * no draw filters that way has a white one here. */
layout(set = 0, binding = 1) uniform usampler2D u_words;
/* The palette of a render target read as CLUT32 (ge_gpu.c pal_get, #3216): 256 x 1, the entry for
 * each value of the index byte. Read only when cfg.y bit 28 is set on a direct bind. */
layout(set = 3, binding = 0) uniform sampler2D u_pal;
/* The destination snapshot (shader blend) has a set of its own, bound once per render op, so the
 * host twin (ge_gpu.c, Enhanced 32-bit colour) binds its own snapshot without a second copy of
 * every texture's set. */
#ifdef SR_DST_INTERLOCK
/* The target itself, read and written in the interlock (coherent: a store is visible to the next
 * critical section's load). The render pass has no colour attachment, so the write mask comes with the
 * draw (pc.cfg.z, ge_gpu.c rmw_pc) and is merged into the store. */
layout(set = 2, binding = 0, rgba8) uniform coherent image2D u_dsti;
/* Shader-owned depth (ge_gpu.c, a run that holds a rmw_shader_depth batch): true there, false where the
 * pipeline tests depth early. The batch's depth function and write come with the draw too: a value fixed in
 * the pipeline would need one for every PSP state, made at its first draw (#4076). u_z holds the run's
 * depth image, copied in before the pass and out after it: the D16 values two to a word, row by row
 * at the image's width. Every access is an atomic, so the neighbour that shares a word (another
 * pixel, outside this pixel's critical section) never loses a write. */
layout(constant_id = 0) const bool k_ztest = false;
layout(set = 2, binding = 1, std430) buffer ZBuf { uint w[]; } u_z;
#else
layout(set = 2, binding = 0) uniform sampler2D u_dst;
#endif

/* flags bits (pc.cfg.x >> 8): 1 textured, 2 texfunc-RGBA, 4 color-double, 8 fog,
 * 16 persp (apply minz/maxz), 32 clear mode, 64 nearest filter (both TEXFILTER fields),
 * 128 premultiply rgb by 2*alpha (PSP src blend factor DOUBLE_SRC_ALPHA with VK factor
 * ONE), 256 premultiply rgb by (1 - 2*alpha) (ONE_MINUS_DOUBLE_SRC_ALPHA),
 * 512 ordered dithering enabled, bits 10-11 = framebuffer pixel format (psm 0..3):
 * the output color is snapped to the native 5650/5551/4444 lattice so the RGBA8
 * attachment only ever holds values that round-trip guest VRAM bit-exactly
 * (truncate(bit_replicate(x)) == x -> zero drift across readback/upload cycles),
 * 4096 shader blend (full PSP blend against u_dst; pipeline blending is OFF),
 * 8192 stencil: the stencil test and ops of ge.c put_px_rgba_tested() against the
 * destination alpha in u_dst (bl.z = GE_STENCILTEST, bl.w = GE_STENCILOP | PMSKA<<24).
 * ge_gpu.c routes here only states whose depth-fail and depth-tested stencil-fail ops
 * are KEEP, so a discard is exact wherever the depth test runs in the pipeline.
 * 16384 per-fragment level of detail (#1373): TEXLEVEL automatic or slope mode, chosen
 * per fragment, or per 4-pixel span of a triangle (#5779), as ge.c tex_detail16 and
 * ge_tex_level_pick choose it; cfg.y bits 24-31 = slope mode | mipmap-linear << 1 | highest level << 2, texenv.a = TEXLODSLOPE,
 * fogcol.a = the TEXLEVEL bias in 1/16 (the sampler spans every level). Bit 5 of those: the levels
 * lie side by side in one image (sheet_level, #6074), and cfg.x bits 3-6 hold the U and V clamp bits
 * and the linear bits of TEXFILTER's minification and magnification fields; bit 6: constant mode,
 * the bias alone.
 * 32768 constant stencil (ge_gpu.c stencil_fixed_alpha): an 8888 stencil state that reads
 * no destination stores bl.z (0-255) as its alpha; u_dst is not read.
 * 65536 full colour (the host twin with Enhanced 32-bit colour, #2050; never set for the
 * authentic image): a 16-bit framebuffer keeps its colour at 8 bits per channel instead of
 * snapping it to the 5650/5551/4444 lattice. Its alpha, which holds the stencil, is still
 * snapped, so stencil tests and destination-alpha blending see the authentic values. ge_gpu.c
 * clears bit 512 for the same draws: no dither.
 * Bits 17-19 = factor - 1 of a scaled texture copy (ge_gpu.c, tex_scale.h); 0 otherwise.
 * 1048576 (bit 20) color test, bits 21-22 its function (GE_COLORTEST: 0 never, 2 equal,
 * 3 not equal; ge_gpu.c leaves the test off for 1, always): fixa.a = GE_COLORREF &
 * GE_COLORTESTMASK, fixb.a = GE_COLORTESTMASK, each a whole number.
 * 8388608 (bit 23) host mip chain (ge_gpu.c tex_hm_applies, tex_mips.h; an Enhanced run with
 * mips=on only): the bound texture has levels the host built from the game's one, and is
 * sampled with the level-0 texel coordinate's own gradients per device pixel. */
layout(push_constant) uniform PC {
    ivec4 cfg;      /* x = texfunc | flags<<8; for a texture from the cache also U clamp<<3 | V clamp<<4 |
                       minified linear<<5 | magnified linear<<6 | 1<<7 (whole_level); y = alpha test (func|ref<<8|mask<<16),
                       z = minz, w = maxz; in the SR_DST_INTERLOCK variant z also holds write mask<<16 |
                       depth function<<20 | depth write<<23 (ge_gpu.c rmw_pc) */
    vec4  texenv;   /* rgb = GE_TEXENVCOLOR / 255 */
    vec4  fogcol;   /* rgb = GE_FOGCOLOR / 255 */
    vec4  texsize;  /* xy = tex dimensions, zw = texel offset (render-target sub-rect); a render
                       target's texture size rides in texenv.a and fogcol.a (main) */
    ivec4 dith;     /* 4x4 GE dither matrix, one row per component, 4 x s8 packed per int */
    ivec4 bl;       /* x = blend srcf | dstf<<8 | eq<<16 | logic op<<24 | logic on<<28 |
                       partial write mask on<<29 | finer than a PSP<<30 (ge_gpu.c psp_exact:
                       Enhanced above 1x),
                       y = render scale (>= 1) | RGB write mask<<8 (bit 29 of x: R lowest,
                       each channel on the framebuffer's native lattice),
                       z = stencil test (32768: the constant stencil), w = stencil ops |
                       alpha write mask<<24 */
    vec4  fixa;     /* rgb = GE_BLENDFIXEDA / 255 (src FIX constant) */
    vec4  fixb;     /* rgb = GE_BLENDFIXEDB / 255 (dst FIX constant) */
} pc;

/* A special pipeline (ge_gpu.c "special pipelines") is made for one draw state. It holds the state words below as constants, so the
 * driver leaves out everything that state never runs. The pixels are the same: only the source of these words differs, and what is
 * data in them (references, masks, the constant stencil) still comes from the push constants. k_need says what the batch's
 * primitives use, the NEED_ bits; the general pipeline asks each primitive. */
layout(constant_id = 3) const bool k_special = false;
layout(constant_id = 4) const int k_cfg_x = 0;
layout(constant_id = 5) const int k_cfg_y = 0;
layout(constant_id = 6) const int k_bl_x = 0;
layout(constant_id = 7) const int k_bl_y = 0;
layout(constant_id = 8) const int k_bl_z = 0;
layout(constant_id = 9) const int k_bl_w = 0;
layout(constant_id = 10) const int k_need = -1;
layout(constant_id = 11) const int k_cfg_z = 0;
#define CFG_X (k_special ? k_cfg_x : pc.cfg.x)
#define CFG_Y (k_special ? k_cfg_y : pc.cfg.y)   /* the alpha function and bits 24-31 */
#define CFG_Z_TOP (k_special ? k_cfg_z : pc.cfg.z >> 16)   /* the interlock's half: write mask, depth function, depth write */
#define BL_X (k_special ? k_bl_x : pc.bl.x)
#define BL_Y (k_special ? k_bl_y : pc.bl.y)      /* the render scale */
#define BL_Z (k_special ? k_bl_z : pc.bl.z)      /* the stencil function */
#define BL_W (k_special ? k_bl_w : pc.bl.w)      /* the stencil operations */
const int NEED_BIND = 1;      /* a render target bound directly */
const int NEED_ZRANGE = 2;    /* the depth range can drop a pixel */
const int NEED_LIGHT = 4;     /* a highlight that is not 0 */
const int NEED_CLAMP = 8;     /* an edge clamp in v_uvbox */
const int NEED_SPAN = 16;     /* a triangle's level of detail in v_uvbox */
const int NEED_FOOT = 32;     /* a level of detail from the pixel's own footprint */
const int NEED_CUT_OFF = 64;  /* such a triangle that reaches past the target */
const int NEED_SPRITE = 128;  /* where a texel's place comes from: a sprite, */
const int NEED_CUT = 256;     /* a triangle cut to sixteenths, */
const int NEED_PLANES = 512;  /* or its whole-number planes */
bool need(int bit) { return (k_need & bit) != 0; }

/* Keep the top `bits` of an 8-bit channel and expand by bit replication — exactly
 * ge.c's pack565/pack5551/pack4444 followed by unpack_color. */
float quant_chan(float c, int bits) {
    int v = int(c) >> (8 - bits);
    return float((v << (8 - bits)) | (v >> (2 * bits - 8)));
}

/* PSP blend factor, integer space — exactly ge.c factor_component(): 0..255 except the
 * doubled alphas, 2a up to 510 and 255 - 2a down to -255. */
ivec3 blend_factor(int f, bool srcSide, ivec3 s, int sa, ivec3 d, int da) {
    switch (f & 15) {
        case 0:  return srcSide ? d : s;
        case 1:  return 255 - (srcSide ? d : s);
        case 2:  return ivec3(sa);
        case 3:  return ivec3(255 - sa);
        case 4:  return ivec3(da);
        case 5:  return ivec3(255 - da);
        case 6:  return ivec3(sa * 2);
        case 7:  return ivec3(255 - sa * 2);
        case 8:  return ivec3(da * 2);
        case 9:  return ivec3(255 - da * 2);
        default: return ivec3((srcSide ? pc.fixa.rgb : pc.fixb.rgb) * 255.0 + 0.5);
    }
}

/* Colour times factor as the PSP rounds it — exactly ge.c blend_mul():
 * floor((2v + 1)(2|f| + 1) / 1024), with the factor's sign applied afterwards. */
ivec3 blend_mul(ivec3 v, ivec3 f) {
    ivec3 m = ((2 * v + 1) * (2 * abs(f) + 1)) >> 10;
    return ivec3(f.x < 0 ? -m.x : m.x, f.y < 0 ? -m.y : m.y, f.z < 0 ? -m.z : m.z);
}

/* PSP stencil op on an 8-bit destination stencil -- exactly ge.c apply_stencil_op(). */
int stencil_op(int op, int old, int ref, int fbfmt) {
    switch (op & 7) {
        case 0: return old;
        case 1: return 0;
        case 2: return ref;
        case 3: return (~old) & 0xFF;
        case 4:
            if (fbfmt == 3) return old < 255 ? old + 1 : old;
            if (fbfmt == 1) return 255;
            if (fbfmt == 2) return old < 0xF0 ? old + 0x10 : old;
            return old;
        case 5:
            if (fbfmt == 2) return old >= 0x10 ? old - 0x10 : old;
            if (fbfmt == 1) return 0;
            return old > 0 ? old - 1 : old;
        default: return old;
    }
}

/* ge_shared.h ge_lod_log16: log2 in 1/16 levels from the float's exponent and top four
 * mantissa bits (PSP-GE-MIP-001). */
int lod_log16(float f) {
    return int((floatBitsToUint(f) >> 19) & 0xFFFu) - 127 * 16;
}

/* The 1/w a transform-mode triangle's level of detail reads (ge.c raster_tri_lod_span,
 * PSP-GE-MIP-001): at the reference pixel of the fragment's span of 4 guest pixels in a row, its
 * second pixel, or its first covered pixel when that lies further right. The plane is evaluated from
 * this fragment's own 1/w and the plane's change per pixel (tri_lod_box). Above 1x the span, its
 * pixels and their coverage are the 1x picture's, so a level still changes only every 4 guest pixels
 * along a row, while each device row reads the plane at its own height.
 *
 * Coverage is ge.c raster_tri's: its three edge functions at the pixel's centre, in 1/16 pixels, in
 * whole numbers and positive inside. The pixels asked about lie at most 2 left of a covered one, so
 * a centre on an edge is on a left edge, which the top-left rule covers, and each value lies between
 * -2^22 and the triangle's doubled area, which tri_lod_box keeps below 2^32 - 2^24. The products may
 * wrap at 32 bits, and the wrapped sum still tells a negative value: it is 2^32 - 2^23 or more. */
float lod_span_q(float scale) {
    ivec2 px = ivec2(gl_FragCoord.xy) / int(scale);
    int ref = (px.x & ~3) + 1;
    ivec2 a = ivec2(v_vtxa * 16.0);
    ivec2 b = ivec2(bitfieldExtract(int(v_uvbox.x), 0, 17), bitfieldExtract(int(v_uvbox.y), 0, 17));
    ivec2 c = ivec2(bitfieldExtract(int(v_uvbox.z), 0, 17),
                    bitfieldExtract(int((v_uvbox.z >> 17) | (v_uvbox.y >> 26) << 15), 0, 17));
    ivec3 x = ivec3(a.x, b.x, c.x), y = ivec3(a.y, b.y, c.y), dx = x.yzx - x, dy = y.yzx - y;
    ivec3 e = dx * (px.y * 16 + 8 - y) - dy * (ref * 16 + 8 - x);
    /* Clipping a triangle to the viewport can add a sample on a sloping edge. At 1x such a triangle (tri_lod_box
     * marks one that reaches past the target) checks its centre against the original edges, including the top-left rule. */
    if (scale == 1.0 && need(NEED_CUT_OFF) && (v_uvbox.y & (1u << 30)) != 0u) {
        ivec3 here = e - 16 * (px.x - ref) * dy;
        for (int i = 0; i < 3; i++)
            if (uint(here[i]) >= 0xFF800000u || (here[i] == 0 && (dy[i] > 0 || (dy[i] == 0 && dx[i] < 0))))
                discard;
    }
    if (px.x > ref) {
        const uvec3 neg = uvec3(0xFF800000u);
        int left = int(bitfieldExtract(v_uvbox.y, 17, 9));   /* the scissor's first column */
        if (ref < left || any(greaterThanEqual(uvec3(e), neg))) {
            ref++;
            if (px.x > ref && (ref < left || any(greaterThanEqual(uvec3(e - 16 * dy), neg)))) ref++;
        }
    }
    return v_rw + (float(ref) + 0.5 - gl_FragCoord.x / scale) * uintBitsToFloat(v_uvbox.w);
}

/* An 8-bit alpha on the native lattice of framebuffer format `fbfmt`. */
int quant_alpha(int a, int fbfmt) {
    if (fbfmt == 1) return a >= 128 ? 255 : 0;
    if (fbfmt == 2) return int(quant_chan(float(a), 4));
    if (fbfmt == 0) return 255;
    return a;
}

/* One texel of level `level` of the bound texture as ge.c sample_tex_level reads it, for the exact
 * filter: index `i` clamped or wrapped at the texture's size `sz` (ge.c tex_coord), then, for a
 * render target bound directly, moved to its sub-rect at `off` and to the device texel at the
 * centre of the guest texel at render scale `sc`. */
ivec2 ct_place(ivec2 i, ivec2 sz, bvec2 cm, ivec2 off, int sc, ivec2 lim) {
    ivec2 w = ivec2(cm.x ? clamp(i.x, 0, sz.x - 1) : (i.x & (sz.x - 1) & 511),
                    cm.y ? clamp(i.y, 0, sz.y - 1) : (i.y & (sz.y - 1) & 511));
    return clamp((w + off) * sc + ivec2(sc / 2), ivec2(0), lim);
}
ivec4 ct_fetch(int x, int y, int level) { return ivec4(texelFetch(u_tex, ivec2(x, y), level) * 255.0 + vec4(0.5)); }
ivec4 ct_texel(ivec2 i, ivec2 sz, bvec2 cm, ivec2 off, int sc, ivec2 lim, int level) {
    ivec2 c = ct_place(i, sz, cm, off, sc, lim);
    return ct_fetch(c.x, c.y, level);
}

/* The texel coordinate the color test's exact texel is read at. ge.c floors its own coordinate
 * (nearest: the texel; linear: the tap and the 1/16 weight), so this one is floored unrounded, as
 * ge.c's is: a coordinate just below a 1/16 step stays below it. One within max(|u|, 1) * 2^-21 of
 * a step moves onto it, where fp32 attribute interpolation can land an exact step a few ulps low
 * (lavapipe does at the half-scale case's first pixel). The band is relative to |u|, not to the
 * step, the render scale or the texture size: 4.8e-7 texels at u = 1, 1.2e-4 at u = 256.
 * Exactness is guaranteed for through-mode whole-number or simple binary-fraction coordinates,
 * which land on a step or well clear of one. For transform mode (with or without perspective) and
 * arbitrary coordinates it is probable, not guaranteed: within a few ulps of a step this
 * interpolation and ge.c's float arithmetic can disagree in either direction, snap or not, and the
 * pixel then takes the next texel or weight, which can flip its colour key. That is the trade: a
 * rare one-pixel key flip near a filter step, on draws main sent to ge.c exactly, for keeping them
 * on the GPU. The nearest path without the color test carries the same float noise.
 * With the nearest filter a PSP tells 1/8192 of a texel on either side of a texel's edge apart, at 511
 * too (PSP-GE-EXACT-006 edge-3): there the band is at most half of that, or a bit or two of |u|. */
vec2 snap_band(vec2 u, float least) {
    vec2 tol = max(max(abs(u), vec2(1.0)) * (1.0 / 2097152.0), vec2(least));
    if (((CFG_X >> 8) & 64) != 0) tol = min(tol, max(abs(u) * (1.0 / 8388608.0), vec2(1.0 / 16384.0)));
    return tol;
}
vec2 snap_within(vec2 u, float least) {
    vec2 s = floor(u * 16.0 + vec2(0.5)) / 16.0;
    return mix(u, s, lessThanEqual(abs(u - s), snap_band(u, least)));
}
vec2 ct_snap(vec2 u) { return snap_within(u, 0.0); }
/* The least band of the exact filter of every other draw, 2^-15 of a texel: the
 * interpolation's error follows the primitive's largest coordinate, which a small |u| does not show
 * (PSP-GE-RASTER-001 wr-w-neg-lin runs from below 0 to above it). */
const float k_exact_band = 1.0 / 32768.0;

/* ge_shared.h ge_bilinear_mix: each row's pair mixed and truncated, then the two results
 * (PSP-GE-EXACT-006). A sampler mixes all four at once and rounds as the GPU likes. */
ivec4 bilinear_mix(ivec4 a, ivec4 b, ivec4 c, ivec4 d, ivec2 f) {
    ivec4 top = (a * (16 - f.x) + b * f.x) >> 4, bottom = (c * (16 - f.x) + d * f.x) >> 4;
    return (top * (16 - f.y) + bottom * f.y) >> 4;
}

/* ge.c sample_level_f's bilinear filter: taps floor(u - 0.5) and the next texel, the second tap's
 * weight frac(u - 0.5) truncated to 1/16. */
ivec4 ct_bilinear(vec2 uv, ivec2 sz, bvec2 cm, ivec2 off, int sc, ivec2 lim, int level) {
    ivec2 q = ivec2(floor((uv - vec2(0.5)) * 16.0));
    ivec2 i0 = q >> 4, f = q & 15;
    ivec2 p = ct_place(i0, sz, cm, off, sc, lim);
    ivec4 t = ct_fetch(p.x, p.y, level);
    if (f == ivec2(0)) return t;             /* one texel to one pixel: most 2D art and text */
    ivec2 n = ct_place(i0 + ivec2(1), sz, cm, off, sc, lim);
    return bilinear_mix(t, ct_fetch(n.x, p.y, level), ct_fetch(p.x, n.y, level), ct_fetch(n.x, n.y, level), f);
}

/* A texel to a pixel is magnified, as in ge.c. The derivatives of a 1:1 draw can land a last bit above 1, and single pixels would
 * then take the other filter. */
const float k_minified = 1.0 + 1.0 / 4096.0;

/* Level `level` of a texture whose levels no Vulkan mip chain holds (ge_gpu.c tex_sheet_upload,
 * #6074), as ge.c sample_level_f reads it. u_tex holds every level side by side from row 1 on; texel
 * `level` of row 0 has the logarithms of the level's declared size in its red byte (width in the low
 * four bits) and the level's first column in green and blue. `uv` is the coordinate over level 0's
 * declared size, and the two sizes' ratio is a power of two, so scaling it is exact. */
ivec4 sheet_level(vec2 uv, int level, bool linear) {
    uvec4 h0 = uvec4(texelFetch(u_tex, ivec2(0, 0), 0) * 255.0 + vec4(0.5));
    uvec4 h = uvec4(texelFetch(u_tex, ivec2(level, 0), 0) * 255.0 + vec4(0.5));
    ivec2 lg0 = ivec2(h0.r & 15u, h0.r >> 4), lg = ivec2(h.r & 15u, h.r >> 4);
    vec2 p = ct_snap(uv * uintBitsToFloat(uvec2(lg - lg0 + ivec2(127)) << 23));
    ivec2 sz = min(ivec2(1) << lg, ivec2(512)), off = ivec2(int(h.g | (h.b << 8)), 1);
    bvec2 cm = bvec2(((CFG_X >> 3) & 1) != 0, ((CFG_X >> 4) & 1) != 0);
    ivec2 lim = textureSize(u_tex, 0) - ivec2(1);
    return linear ? ct_bilinear(p, sz, cm, off, 1, lim, 0) : ct_texel(ivec2(floor(p)), sz, cm, off, 1, lim, 0);
}

/* ge_shared.h ge_corner_rw (PSP-GE-EXACT-009). The leading 16 bits select a
 * piece and a position on it. A power of two gives 65536, which needs 17 bits. */
uint reciprocal(uint bits) {
#define PIECE(base, slope) uint((base << 8) | slope)
    const uint piece[128] = uint[128](
        PIECE(131072, 254), PIECE(130055, 250), PIECE(129054, 246), PIECE(128071, 243), PIECE(127099, 239),
        PIECE(126143, 235), PIECE(125203, 232), PIECE(124274, 228), PIECE(123361, 225), PIECE(122461, 222),
        PIECE(121574, 219), PIECE(120700, 216), PIECE(119836, 212), PIECE(118986, 209), PIECE(118150, 207),
        PIECE(117323, 204), PIECE(116508, 201), PIECE(115704, 198), PIECE(114913, 196), PIECE(114130, 193),
        PIECE(113358, 190), PIECE(112599, 188), PIECE(111847, 185), PIECE(111107, 183), PIECE(110375, 180),
        PIECE(109654, 178), PIECE(108943, 176), PIECE(108239, 173), PIECE(107545, 171), PIECE(106861, 169),
        PIECE(106184, 167), PIECE(105517, 165), PIECE(104858, 163), PIECE(104206, 161), PIECE(103563, 159),
        PIECE(102927, 157), PIECE(102300, 155), PIECE(101680, 153), PIECE(101067, 151), PIECE(100463, 150),
        PIECE( 99865, 148), PIECE( 99273, 146), PIECE( 98689, 144), PIECE( 98113, 143), PIECE( 97542, 141),
        PIECE( 96977, 139), PIECE( 96421, 138), PIECE( 95869, 136), PIECE( 95326, 135), PIECE( 94786, 133),
        PIECE( 94255, 132), PIECE( 93727, 130), PIECE( 93207, 129), PIECE( 92691, 127), PIECE( 92182, 126),
        PIECE( 91680, 125), PIECE( 91180, 123), PIECE( 90688, 122), PIECE( 90201, 121), PIECE( 89717, 119),
        PIECE( 89240, 118), PIECE( 88769, 117), PIECE( 88302, 116), PIECE( 87838, 114), PIECE( 87381, 113),
        PIECE( 86928, 112), PIECE( 86481, 111), PIECE( 86037, 110), PIECE( 85599, 109), PIECE( 85164, 108),
        PIECE( 84732, 106), PIECE( 84307, 105), PIECE( 83885, 104), PIECE( 83468, 103), PIECE( 83055, 102),
        PIECE( 82646, 101), PIECE( 82241, 100), PIECE( 81839,  99), PIECE( 81442,  98), PIECE( 81049,  97),
        PIECE( 80659,  96), PIECE( 80275,  96), PIECE( 79892,  95), PIECE( 79513,  94), PIECE( 79138,  93),
        PIECE( 78766,  92), PIECE( 78398,  91), PIECE( 78033,  90), PIECE( 77673,  90), PIECE( 77315,  89),
        PIECE( 76960,  88), PIECE( 76608,  87), PIECE( 76260,  86), PIECE( 75914,  85), PIECE( 75574,  85),
        PIECE( 75234,  84), PIECE( 74898,  83), PIECE( 74564,  82), PIECE( 74236,  82), PIECE( 73908,  81),
        PIECE( 73584,  80), PIECE( 73264,  80), PIECE( 72944,  79), PIECE( 72628,  78), PIECE( 72316,  78),
        PIECE( 72005,  77), PIECE( 71697,  76), PIECE( 71393,  76), PIECE( 71090,  75), PIECE( 70789,  74),
        PIECE( 70493,  74), PIECE( 70197,  73), PIECE( 69906,  73), PIECE( 69615,  72), PIECE( 69327,  71),
        PIECE( 69042,  71), PIECE( 68759,  70), PIECE( 68479,  70), PIECE( 68200,  69), PIECE( 67925,  69),
        PIECE( 67650,  68), PIECE( 67378,  67), PIECE( 67109,  67), PIECE( 66841,  66), PIECE( 66577,  66),
        PIECE( 66313,  65), PIECE( 66052,  65), PIECE( 65793,  64)
    );
#undef PIECE
    uint bs = piece[(bits >> 16) & 127u];
    return (64u * (bs >> 8) + 63u - (bs & 255u) * ((bits >> 8) & 255u)) >> 7;
}

/* u/w, v/w and 1/w of the triangle at this pixel, in the 15 bits a PSP holds (ge_shared.h ge_plane_at). */
ivec3 plane_values() {
    uvec2 p = uvec2(gl_FragCoord.xy * 16.0);
    uvec3 at = uvec3(v_plane[0].x, v_plane[1].x, v_plane[2].x);
    uvec3 dx = uvec3(v_plane[0].y, v_plane[1].y, v_plane[2].y);
    uvec3 dy = uvec3(v_plane[0].z, v_plane[1].z, v_plane[2].z);
    return ivec3(at + p.x * dx + p.y * dy) >> 15;
}

/* The texel coordinate those three give, in sixteenths cut towards 0: ge_uvq_at's. The reciprocal of q is r / 2^16 / 2^e with r at
 * most 2^16, and |u| < 2^15, so the product fits 32 bits. ge_uvq_at scales it by 2^28, 16 of them in r, and v_plane holds the
 * shift that undoes the planes' own scale. A 2D picture has q = 16384 throughout and skips the table. */
ivec2 planes16() {
    ivec3 uvq = plane_values();
    uint q = uint(max(uvq.z, 1)), bits = floatBitsToUint(float(q));
    uvec2 product = uvec2(abs(uvq.xy)) * (q == 16384u ? 65536u : reciprocal(bits));
    ivec2 down = ivec2(v_plane[0].w, v_plane[1].w) + int(bits >> 23) - 127 - 12;
    ivec2 at = ivec2((product << uvec2(max(-down, ivec2(0)))) >> uvec2(clamp(down, ivec2(0), ivec2(31))));
    return ivec2(uvq.x < 0 ? -at.x : at.x, uvq.y < 0 ? -at.y : at.y);
}

/* ---- a texture from the cache at the guest's own size, read and filtered in whole numbers ----
 * A place is in sixteenths of a texel, as ge.c sample_level_f cuts it before its filter. A colour is a texel's word as two pairs of
 * channels, R with B and G with A, 16 bits apart, so one operation mixes two channels: 255 * 16 fits, and what a shift moves
 * into the lower channel's room is masked off. */

/* Sixteenths of the coordinate `u`: within the snap's band of one it is that one. Else a sprite rounds down, a triangle cuts
 * towards 0 (case 289, ge_shared.h GePlane). */
ivec2 to16(vec2 u, float least, bool sprite) {
    vec2 s = u * 16.0, r = floor(s + vec2(0.5));
    return ivec2(mix(sprite ? floor(s) : trunc(s), r, lessThanEqual(abs(u - r / 16.0), snap_band(u, least))));
}

/* Is the primitive a sprite, for the place of its texels? v_plane[2].w: 0 a sprite, 1 a triangle, 2 one with whole-number planes. */
bool from_sprite() { return need(NEED_SPRITE) && (!need(NEED_CUT | NEED_PLANES) || v_plane[2].w == 0u); }

/* ge_sprite_step. Divide towards minus infinity, including for a negative coordinate. */
int sprite16(uvec4 step, uint pixel) {
    int n = int(step.x + (pixel - step.z) * step.y);
    int d = int(step.w);
    int at = n < 0 ? -1 - ((-1 - n) / d) : n / d;
    return at * int(v_plane[2].y);
}

ivec2 texel_place(vec2 uv, int rscale) {
    bool one = !need(NEED_SPRITE | NEED_CUT);
    if (rscale == 1 && need(NEED_PLANES) && (one || v_plane[2].w == 2u)) return planes16();
    bool sprite = from_sprite();
    if (rscale == 1 && sprite && v_plane[0].w != 0u) {
        uvec2 pixel = uvec2(gl_FragCoord.xy);
        ivec2 at = ivec2(sprite16(v_plane[0], pixel.x), sprite16(v_plane[1], pixel.y));
        return v_plane[2].x != 0u ? at.yx : at;
    }
    /* A sprite's nearest texel at the only level takes the wider band the sampler's path has. */
    float least = sprite && ((CFG_X >> 8) & (64 | 16384)) == 64 ? 1.0 / 16384.0 : k_exact_band;
    return to16(uv, least, sprite);
}

uvec2 pairs(uint word) { return uvec2(word, word >> 8) & 0x00FF00FFu; }
vec4 from_pairs(uvec2 c) { return vec4(uvec4(c.x & 255u, c.y & 255u, c.x >> 16, c.y >> 16)); }
/* ge_shared.h ge_bilinear_mix's step, for a blend between two levels too: a at 16 - f and b at f sixteenths, truncated. */
uvec2 mix16(uvec2 a, uvec2 b, uint f) { return ((a * (16u - f) + b * f) >> 4) & 0x00FF00FFu; }

ivec2 whole_index(ivec2 i, ivec2 size) {
    return ivec2((CFG_X & 8) != 0 ? clamp(i.x, 0, size.x - 1) : i.x & (size.x - 1),
                 (CFG_X & 16) != 0 ? clamp(i.y, 0, size.y - 1) : i.y & (size.y - 1));
}
uint whole_texel(ivec2 i, int level) { return texelFetch(u_words, i, level).r; }
/* Texels i to i + 1 of level 0 on both axes in one read, (0, 1), (1, 1), (1, 0), (0, 0): the words' sampler clamps and repeats as the texture does. */
uvec4 whole_quad(ivec2 i) { return textureGather(u_words, vec2(i + ivec2(1)) / pc.texsize.xy); }

/* Level `level` as ge.c sample_level_f reads it, at `at` sixteenths of level 0's texels. Each level halves the one above, so scaling a
 * triangle's place is exact. A sprite's was not cut yet: its own coordinate `uv` is scaled. */
uvec2 whole_level(ivec2 at, vec2 uv, int level, bool linear) {
    ivec2 whole = ivec2(pc.texsize.xy), size = max(whole >> level, ivec2(1));
    if (level > 0) {
        vec2 scale = vec2(size) / vec2(whole);
        at = from_sprite() ? to16(uv * scale, k_exact_band, true) : ivec2(floor(vec2(at) * scale));
    }
    if (!linear) return pairs(whole_texel(whole_index(at >> 4, size), level));
    at -= ivec2(8);
    ivec2 i = at >> 4;
    uvec2 f = uvec2(at & ivec2(15));
    uvec4 quad;
    if (level == 0) quad = whole_quad(i);
    else {
        ivec2 a = whole_index(i, size), b = whole_index(i + ivec2(1), size);
        quad = uvec4(whole_texel(ivec2(a.x, b.y), level), whole_texel(b, level), whole_texel(ivec2(b.x, a.y), level), whole_texel(a, level));
    }
    return mix16(mix16(pairs(quad.w), pairs(quad.z), f.x), mix16(pairs(quad.x), pairs(quad.y), f.x), f.y);
}

#ifdef SR_PIXEL_LIGHT
/* ge_shared.h GePixelLight: one draw's lamps and materials, as ge.c light_consts() reads them from the registers. */
struct Lamp {
    vec3 at;  int kind;        /* 0: a direction of length 1, 1: a point, 2: a spot, both at a place */
    vec3 amb; int comp;        /* ge.c LightConst::comp */
    vec3 dif; float spot_cut;
    vec3 spe; float spot_exp;
    vec3 att; int number;      /* its part of v_lface */
    vec3 dir; int unused;
};
struct LampSet {
    vec3 emissive; int lamps;
    vec3 amb;      int mat_update;
    vec3 mat_amb;  int separate;
    vec3 mat_dif;  float spec_exp;
    vec3 mat_spe;  int placed;
    vec3 eye;      int unused;
    Lamp lamp[4];
};
layout(set = 1, binding = 0, std430) readonly buffer Lamps { LampSet s[]; } u_lamps;

/* The power of ge.c's lighting. The block between the BEGIN and END markers is the same text as in ge.c, which says
 * what it is and what measured it. These definitions give GLSL the helper names that text uses. */
#define GE_POW_FN
float ge_f(int i) { return float(i); }
int ge_i(float f) { return int(f); }
/* ---- BEGIN ge_light_pow (shared text: identical in src/rt/ge.c, shaders/psp_tnl.vert and shaders/psp.frag) ---- */
/* x^e as the GE's lighting computes it: exp2(e * log2(x)), with log2 and exp2 each a straight
 * line between powers of two, which is what a float's own bits hold: its exponent and mantissa
 * read as one integer are log2(x) in steps of 2^-23. The result is held at 1. x at or below 0
 * counts as 0, whose bits stand for 2^-127, so an exponent of 0 gives 1 there too. `e` is finite
 * (ge.c light_exponent). One integer to float conversion and one product, both correctly
 * rounded in C and in Vulkan, and no float sum, so the two copies give the same bits. */
GE_POW_FN float ge_light_pow(float x, float e) {
    int l = (x > 0.0f ? floatBitsToInt(x) : 0) - 0x3F800000;
    float p = ge_f(l) * e;
    if (p >= 0.0f) return 1.0f;
    if (p <= -1065353216.0f) return 0.0f;   /* -0x3F800000: at or below 2^-127 */
    return intBitsToFloat(0x3F800000 + ge_i(p));
}
/* ---- END ge_light_pow ---- */

/* ge.c light_vertex for this pixel: the colour and the highlight, 1 for 255, not held at 1 yet. The place and the
 * normal run in perspective and the normal gets its length of 1 back. At a corner that gives the corner's own numbers.
 *
 * One thing differs between the corners. A PSP gives a highlight in full to a surface that faces the lamp and none to
 * one that does not, which would end it here along a hard line. So it fades over the strip where the light only grazes
 * the surface (the cosine within 1/8 of 0), through the blend of what the corners got, and a corner keeps its own. */
void pixel_light(out vec3 rgb, out vec3 highlight) {
    vec3 pos = v_lpos.xyz / v_lpos.w, n = v_lnrm / v_lpos.w;
    float nn = dot(n, n);
    if (nn > 0.0) n /= sqrt(nn);
    int update = u_lamps.s[v_lamps].mat_update;
    vec3 ma = (update & 1) != 0 ? v_lcol : u_lamps.s[v_lamps].mat_amb;
    vec3 md = (update & 2) != 0 ? v_lcol : u_lamps.s[v_lamps].mat_dif;
    vec3 ms = (update & 4) != 0 ? v_lcol : u_lamps.s[v_lamps].mat_spe;
    float e = u_lamps.s[v_lamps].spec_exp;
    rgb = u_lamps.s[v_lamps].emissive + u_lamps.s[v_lamps].amb * ma;
    highlight = vec3(0.0);
    for (int i = 0; i < u_lamps.s[v_lamps].lamps; i++) {
        Lamp p = u_lamps.s[v_lamps].lamp[i];
        vec3 l = p.at;
        float att = 1.0;
        if (p.kind != 0) {
            l -= pos;
            float d2 = dot(l, l), d = sqrt(d2);
            float den = p.att.x + p.att.y * d + p.att.z * d2;
            att = den > 0.0 ? min(1.0 / den, 1.0) : den < 0.0 ? 0.0 : 1.0;
            if (d > 0.0) l /= d;
            if (p.kind == 2) {
                float c = dot(l, p.dir);
                att *= c >= p.spot_cut ? ge_light_pow(c, p.spot_exp) : 0.0;
            }
        }
        float facing = dot(n, l), ndl = max(facing, 0.0);
        if (p.comp == 2) ndl = ge_light_pow(ndl, e);
        rgb += att * (p.amb * ma + p.dif * md * ndl);
        float faces = v_lface[p.number];
        faces = facing > 0.0 ? max(faces, min(facing * 8.0, 1.0)) : faces * max(1.0 + facing * 8.0, 0.0);
        if ((p.comp & 1) != 0 && faces > 0.0) {
            vec3 h = l + u_lamps.s[v_lamps].eye;
            float hd = sqrt(dot(h, h));
            highlight += faces * att * p.spe * ms * ge_light_pow(hd > 0.0 ? dot(n, h) / hd : 0.0, e);
        }
    }
    if (u_lamps.s[v_lamps].separate == 0) {
        rgb += highlight;
        highlight = vec3(0.0);
    }
}
#endif

void main() {
    int flags = CFG_X >> 8;
    int fbfmt = (flags >> 10) & 3;

    int rscale = max(BL_Y & 0xFF, 1);

    /* Screen derivatives of the affine varyings, taken here in uniform control flow (before
     * any discard). Per device pixel; times the render scale they are per PSP pixel. */
    float lod_scale = float(rscale);
    vec2 duv_dx = dFdxFine(v_uv) * lod_scale, duv_dy = dFdyFine(v_uv) * lod_scale;
    float drw_dx = dFdxFine(v_rw) * lod_scale, drw_dy = dFdyFine(v_rw) * lod_scale;

    /* PSP depth-range test: discard transform-mode pixels outside [minz,maxz]. */
    if ((flags & 16) != 0 && need(NEED_ZRANGE)) {
        int z16 = int(gl_FragCoord.z * 65535.0 + 0.5);
#ifdef SR_DST_INTERLOCK
        if (z16 < (pc.cfg.z & 0xFFFF) || z16 > pc.cfg.w) discard;
#else
        if (z16 < pc.cfg.z || z16 > pc.cfg.w) discard;
#endif
    }

    /* The vertex colour at this pixel, cut to whole steps as ge.c and a PSP cut it (PSP-GE-EXACT-006
     * gour-*): a colour that varies is never rounded up. Interpolation can land a colour that is whole
     * at every vertex a hair below it, so 1/8192 of a step is added first: less than the 0.00015 by
     * which the closest measured colour misses a whole step. Finer than a PSP: not cut, because a
     * texture function that doubles the colour would show every other step alone. */
    vec4 v = v_color * 255.0;
    if (((BL_X >> 30) & 1) == 0) v = floor(v + vec4(1.0 / 8192.0));
#ifdef SR_PIXEL_LIGHT
    /* The light worked out here takes the place of the corners' blended one, as a PSP stores it at a corner: to the
     * nearest whole step, held between 0 and 255. Finer than a PSP: not rounded. The alpha is the corners'. */
    vec3 highlight = floor(v_highlight * 255.0 + vec3(1.0 / 64.0));
    if (v_lamps != 0xFFFFFFFFu) {
        vec3 lit, high;
        pixel_light(lit, high);
        v.rgb = clamp(lit * 255.0, vec3(0.0), vec3(255.0));
        highlight = clamp(high * 255.0, vec3(0.0), vec3(255.0));
        if (((BL_X >> 30) & 1) == 0) {
            v.rgb = floor(v.rgb + vec3(0.5));
            highlight = floor(highlight + vec3(0.5));
        }
    }
#endif
    vec4 col = v;

    if ((flags & 32) == 0) {
        if ((flags & 1) != 0) {
            /* Recover texel coords (u*rw interpolated affinely, divided per pixel; in
             * through mode rw==1). The PSP samples the coordinate at the pixel centre with
             * texel i centred at i + 0.5 (PSP-GE-SAMPLE-001), which is Vulkan's own
             * convention: nearest returns floor(u), linear taps floor(u - 0.5) and the next
             * texel. The PSP truncates the linear weight frac(u - 0.5) to 1/16; snapping
             * u - 0.5 down to a 1/16 step reproduces that. Nearest samples the centre of
             * texel floor(u) instead: a coordinate exactly on a texel edge (u = 2x + 1 at
             * half scale) picks either neighbour depending on the implementation's
             * sub-texel rounding, and floor(u) + 0.5 stays inside floor(u / 2^L) at every
             * mip level L.
             *
             * Both rules floor, so the interpolated coordinate is first rounded to 1/4096
             * of a texel: a host's fp32 attribute interpolation can land an exact edge like
             * u = 1.0 a few ulps below it (lavapipe does at the half-scale case's first
             * pixel), and floor then takes the texel before. The rounding moves only values
             * within 1/8192 of that lattice, far below the 1/16 weight step. Nearest on the
             * guest's own texels takes snap_within's narrower band. */
            float rw = max(abs(v_rw), 1e-20);
            vec2 uv = v_uv / rw;
            /* Above 1x a screen-aligned through-mode primitive carries the coordinates its 1x
             * pixel centres sample (ge_gpu.c, edge clamp): a device sample in an edge pixel's
             * outer half takes the edge pixel's own coordinate instead of reaching past it. */
            bool lod_tri = (flags & (16384 | 16)) == (16384 | 16) && need(NEED_SPAN) && (!need(NEED_FOOT) || (v_uvbox.y >> 31) != 0u);
            vec4 uvbox = lod_tri ? vec4(1.0, 1.0, 0.0, 0.0) : uintBitsToFloat(v_uvbox);
            if (need(NEED_CLAMP) && uvbox.x <= uvbox.z) uv.x = clamp(uv.x, uvbox.x, uvbox.z);
            if (need(NEED_CLAMP) && uvbox.y <= uvbox.w) uv.y = clamp(uv.y, uvbox.y, uvbox.w);
            /* Finer than a PSP: the sampler gets the coordinate itself and blends in its own small steps, so a
             * texture shown very large has no visible ones. */
            bool finer = ((BL_X >> 30) & 1) != 0;
            bool rtt_box = (flags & 16384) == 0 && need(NEED_BIND) && (k_special || pc.texenv.a > 0.0);
            /* Flags bits 17-19: the bound texture is a scaled copy of the guest's (texture
             * scaling, an Ace run only), factor = bits + 1. Both rules then run on the copy's
             * own texel lattice, so nearest keeps the copy's detail and linear steps in
             * sixteenths of a copy texel; the coordinate still addresses guest texels. With
             * the bits clear, as for every guest texture and render target, nothing changes. */
            int tscale = ((flags >> 17) & 7) + 1;
            /* A texture from the cache at the guest's own size is read and filtered as ge.c does it, in whole numbers. cfg.x bit 7 says that
             * the bound image has that size. A scaled copy, a host chain and a finer picture keep the sampler. */
            bool whole = !finer && !rtt_box && ((CFG_X >> 7) & 1) != 0 && tscale == 1 && (flags & 8388608) == 0;
            ivec2 at = ivec2(0);
            vec2 uv_raw = uv;
            bool stepped = !from_sprite() || (rscale == 1 && v_plane[0].w != 0u);
            if (whole || !finer && stepped) {
                at = texel_place(uv, rscale);
                if (stepped) uv_raw = uv = vec2(at) / 16.0;
            }
            vec2 uv_ct = ct_snap(uv);   /* the coordinate the color test's exact texel takes */
            /* Both are computed and mix() picks one (#6291). With `?:` here NVIDIA's compiler (driver 621.47) reads a
             * null pointer when it builds the SR_DST_INTERLOCK shader for a depth test, and the program is gone. That
             * shows only while the driver's own shader cache is empty. */
            vec2 uv_edge = snap_within(uv, 1.0 / 16384.0), uv_step = floor(uv * 4096.0 + vec2(0.5)) / 4096.0;
            uv = mix(uv_step, uv_edge, bvec2((flags & (64 | 7 << 17)) == 64));
            if (tscale > 1) uv *= float(tscale);
            if ((flags & 64) != 0) uv = floor(uv) + vec2(0.5);
            else if (!finer) uv = floor((uv - vec2(0.5)) * 16.0) / 16.0 + vec2(0.5);
            if (tscale > 1) uv /= float(tscale);
            /* A render target bound directly (ge_gpu.c build_state, #2052) is a texture inside the
             * target's 512 x 272 image at texel offset texsize.zw. texenv.a and fogcol.a carry the
             * texture's width and height (0 for every other texture), cfg.y bits 24-25 its U and V
             * clamp bits and bits 26-27 its minification and magnification filters (1: linear): the
             * bind never has mip levels, so those per-fragment LOD lanes are free. Each texel index
             * is clamped or wrapped at the texture's size, as ge.c sample_tex does, not at the
             * image's edge. A fragment filters as ge.c shade picks: minified when the larger
             * squared length of its texel coordinate's derivatives per guest pixel exceeds 1.
             * Nearest keeps a position inside the texture and moves one outside it to the clamped
             * or wrapped texel. Linear clamps the position to the centres of the texture's first
             * and last device texels, where both taps lie inside it; a repeated axis wraps the
             * position, and where its two taps straddle the seam all four taps are fetched and
             * blended here, wrapped in device texels. With the same filter both ways the sampler
             * filters (given the unwrapped coordinate's gradients) and inside the texture nothing
             * changes. With different filters the shader's choice must hold, and a sampler may
             * judge the footprint another way (Vulkan allows approximations of it), so the shader
             * fetches every sample itself: for nearest the device texel the sampler's nearest
             * path takes (the guest texel's centre, so one device texel per guest texel), the four
             * taps for linear. */
            bool rtt_seam = false, rtt_near = false, rtt_one = false;
            ivec2 rtt_c0 = ivec2(0), rtt_c1 = ivec2(0);
            vec2 rtt_f = vec2(0.0), rtt_gdx = vec2(0.0), rtt_gdy = vec2(0.0);
            if (rtt_box) {
                vec2 tsz = vec2(pc.texenv.a, pc.fogcol.a);
                bvec2 clampm = bvec2(((CFG_Y >> 24) & 1) != 0, ((CFG_Y >> 25) & 1) != 0);
                vec2 u0 = v_uv / rw;
                vec2 fdx = (duv_dx - u0 * drw_dx) / rw, fdy = (duv_dy - u0 * drw_dy) / rw;
                rtt_gdx = fdx / (lod_scale * pc.texsize.xy);
                rtt_gdy = fdy / (lod_scale * pc.texsize.xy);
                bool minify = max(dot(fdx, fdx), dot(fdy, fdy)) > k_minified;
                bool linear = (flags & 64) == 0 && ((CFG_Y >> (minify ? 26 : 27)) & 1) != 0;
                bool mixed = (flags & 64) == 0 && (((CFG_Y >> 26) ^ (CFG_Y >> 27)) & 1) != 0;
                float sc = lod_scale;
                ivec2 lim = textureSize(u_tex, 0) - ivec2(1);
                if (!linear) {
                    vec2 idx = floor(uv);
                    vec2 moved = mix(idx - tsz * floor(idx / tsz), clamp(idx, vec2(0.0), tsz - vec2(1.0)), clampm);
                    uv += moved - idx;
                    rtt_near = mixed;
                    if (rtt_near) rtt_c0 = clamp(ivec2(floor(uv)) * int(sc) + ivec2(int(sc) / 2) +
                                                 ivec2(pc.texsize.zw * sc), ivec2(0), lim);
                } else {
                    vec2 lo = vec2(0.5 / sc), hi = tsz - vec2(0.5 / sc);
                    uv = mix(uv - tsz * floor(uv / tsz), clamp(uv, lo, hi), clampm);
                    rtt_one = sc == 1.0;
                    rtt_seam = !rtt_one && (!finer || mixed || any(lessThan(uv, lo)) || any(greaterThan(uv, hi)));
                    if (rtt_seam) {
                        vec2 n = tsz * sc, p = uv * sc - vec2(0.5), i0 = floor(p);
                        rtt_f = p - i0;
                        vec2 a = i0 - n * floor(i0 / n), b = (i0 + vec2(1.0)) - n * floor((i0 + vec2(1.0)) / n);
                        rtt_c0 = clamp(ivec2(a + pc.texsize.zw * sc), ivec2(0), lim);
                        rtt_c1 = clamp(ivec2(b + pc.texsize.zw * sc), ivec2(0), lim);
                    }
                }
            }
            uv += pc.texsize.zw;
            vec4 t;
            if (rtt_box) {
                t = (rtt_near || rtt_seam || rtt_one) ? vec4(0.0)    /* fetched below */
                                           : textureGrad(u_tex, uv / pc.texsize.xy, rtt_gdx, rtt_gdy) * 255.0;
            } else if ((flags & 16384) != 0) {
                /* ge.c tex_detail16. A transform-mode triangle (tri_lod_box) takes one value per
                 * span of 4 pixels: automatic mode is log16 of the largest gradient of u q and
                 * v q less log16(q), slope mode 16 + log16(TEXLODSLOPE) - log16(q), with q = 1/w
                 * at the span's reference pixel. A through-mode triangle has q = 1 and its
                 * gradient in a free axis of the box. Everything else (sprites, and triangles
                 * clamped on both axes) has a constant q and takes log16 of the footprint, the
                 * larger length of the texel coordinate's screen derivatives. Then
                 * ge_tex_level_pick: nearest level (one half up) or level + blend in 1/16,
                 * clamped to the highest level. A level of detail above 0 filters by the
                 * minification field (ge.c shade), and an explicit LOD of 0.25 keeps the
                 * sampler on it while nearest mipmap mode stays on level 0. */
                int lcfg = (CFG_Y >> 24) & 0xFF, lmax = (lcfg >> 2) & 7;
                bool sheet = (lcfg & 32) != 0;
                int detail16 = int(pc.fogcol.a);
                float q = lod_tri ? lod_span_q(lod_scale) : v_rw;
                float rho = uvbox.x > uvbox.z ? uvbox.z : uvbox.y > uvbox.w ? uvbox.w : 0.0;
                if ((lcfg & 64) != 0) {
                    /* constant mode: the bias alone */
                } else if ((lcfg & 1) != 0) {
                    detail16 += 16 + lod_log16(pc.texenv.a) - lod_log16(q);
                } else if (lod_tri) {
                    detail16 += int(bitfieldExtract(v_uvbox.x, 17, 12)) - 127 * 16 - lod_log16(q);
                } else if (rho > 0.0) {
                    detail16 += lod_log16(rho);
                } else {
                    vec2 u0 = v_uv / rw;
                    vec2 dx = (duv_dx - u0 * drw_dx) / rw, dy = (duv_dy - u0 * drw_dy) / rw;
                    detail16 += lod_log16(sqrt(max(dot(dx, dx), dot(dy, dy))));
                }
                int level = 0, frac = 0;
                if (detail16 > 0) {
                    if ((lcfg & 2) != 0) { level = detail16 >> 4; frac = detail16 & 15; }
                    else                 level = (detail16 + 8) >> 4;
                    if (level >= lmax) { level = lmax; frac = 0; }
                }
                if (sheet) {
                    bool linear = ((CFG_X >> (detail16 > 0 ? 5 : 6)) & 1) != 0;
                    ivec4 s = sheet_level(uv_ct, level, linear);
                    if (frac > 0) s = (s * (16 - frac) + sheet_level(uv_ct, level + 1, linear) * frac) >> 4;
                    t = vec4(s);
                } else if (whole) {
                    bool linear = ((CFG_X >> (detail16 > 0 ? 5 : 6)) & 1) != 0;
                    uvec2 s = whole_level(at, uv_raw, level, linear);
                    if (frac > 0) s = mix16(s, whole_level(at, uv_raw, level + 1, linear), uint(frac));
                    t = from_pairs(s);
                } else {
                    float lod = float(level) + float(frac) / 16.0;
                    if (detail16 > 0 && lod == 0.0) lod = 0.25;
                    t = textureLod(u_tex, uv / pc.texsize.xy, lod) * 255.0;
                }
            } else if ((flags & 8388608) != 0) {
                /* A host-built chain: the footprint of this device pixel, by the quotient rule
                 * from the derivatives taken above before any discard (explicit gradients need
                 * no helper invocation), so the level follows the render scale and the sampler's
                 * trilinear (and anisotropic) filtering does the rest. The sample point is the
                 * PSP's, as above. */
                vec2 u0 = v_uv / rw;
                vec2 gs = 1.0 / (rw * lod_scale * pc.texsize.xy);
                vec2 gdx = (duv_dx - u0 * drw_dx) * gs, gdy = (duv_dy - u0 * drw_dy) * gs;
                t = textureGrad(u_tex, uv / pc.texsize.xy, gdx, gdy) * 255.0;
            } else if (whole) {
                /* ge.c shade: minified when the larger squared length of the coordinate's derivatives
                 * exceeds 1. Above 1x they are taken per device pixel, as a sampler takes them, so a
                 * texture shown larger than its texels is magnified. Only two different filters need it. */
                int two = (CFG_X >> 5) & 3;
                bool linear = two != 0;
                if (two == 1 || two == 2) {
                    vec2 u0 = v_uv / rw;
                    float per = rw * lod_scale;
                    vec2 fdx = (duv_dx - u0 * drw_dx) / per, fdy = (duv_dy - u0 * drw_dy) / per;
                    linear = (max(dot(fdx, fdx), dot(fdy, fdy)) > k_minified) == (two == 1);
                }
                t = from_pairs(whole_level(at, uv_raw, 0, linear));
            } else if (need(NEED_CLAMP) && (uvbox.x <= uvbox.z || uvbox.y <= uvbox.w)) {
                /* A clamped primitive (through mode, so rw is 1) takes its footprint from the
                 * unclamped coordinate: a clamped band has the same minification or
                 * magnification as the rest of the primitive instead of a zero footprint. */
                vec2 gdx = duv_dx / (lod_scale * pc.texsize.xy), gdy = duv_dy / (lod_scale * pc.texsize.xy);
                t = textureGrad(u_tex, uv / pc.texsize.xy, gdx, gdy) * 255.0;
            } else if (finer && (flags & 64) == 0) {
                /* The interpolated coordinate itself: its rounding to 1/4096 only serves the rules that floor. The sampler takes its
                 * footprint from the neighbours' coordinates, and Intel's compiler gives a wrong one beside a triangle's edge when they were
                 * worked on before (#6049: a dark texel came out grey under 16x filtering). */
                t = texture(u_tex, v_uv / rw / pc.texsize.xy) * 255.0;
            } else {
                vec2 u0 = v_uv / rw;
                vec2 gs = 1.0 / (rw * lod_scale * pc.texsize.xy);
                t = textureGrad(u_tex, uv / pc.texsize.xy, (duv_dx - u0 * drw_dx) * gs, (duv_dy - u0 * drw_dy) * gs) * 255.0;
            }
            if (rtt_near) t = texelFetch(u_tex, rtt_c0, 0) * 255.0;
            if (rtt_one)
                t = vec4(ct_bilinear(snap_within(uv_raw, k_exact_band), ivec2(pc.texenv.a, pc.fogcol.a),
                                     bvec2(((CFG_Y >> 24) & 1) != 0, ((CFG_Y >> 25) & 1) != 0), ivec2(pc.texsize.zw), 1,
                                     textureSize(u_tex, 0) - ivec2(1), 0));
            if (rtt_seam) {
                /* Above 1x: the same rule between device texels. The guest coordinate is a whole
                 * number of sixteenths, so the weights are too. */
                vec4 half_up = vec4(0.5);
                vec4 a = texelFetch(u_tex, ivec2(rtt_c0.x, rtt_c0.y), 0) * 255.0, b = texelFetch(u_tex, ivec2(rtt_c1.x, rtt_c0.y), 0) * 255.0;
                vec4 c = texelFetch(u_tex, ivec2(rtt_c0.x, rtt_c1.y), 0) * 255.0, d = texelFetch(u_tex, ivec2(rtt_c1.x, rtt_c1.y), 0) * 255.0;
                if (finer) t = mix(mix(a, b, rtt_f.x), mix(c, d, rtt_f.x), rtt_f.y);
                else t = vec4(bilinear_mix(ivec4(a + half_up), ivec4(b + half_up), ivec4(c + half_up), ivec4(d + half_up),
                                           ivec2(rtt_f * 16.0 + vec2(0.5))));
            }
            /* A direct bind read as CLUT32 (cfg.y bit 28, nearest only): the texel's four bytes are
             * the index, R lowest as in guest VRAM; cfg.x bits 3-7 hold CLUTFORMAT's shift, and
             * u_pal the entry for each value of the byte the shift leaves lowest. */
            if (rtt_box && ((CFG_Y >> 28) & 1) != 0) {
                uvec4 q = uvec4(t + vec4(0.5));
                uint raw = q.r | (q.g << 8) | (q.b << 16) | (q.a << 24);
                t = texelFetch(u_pal, ivec2(int((raw >> uint((CFG_X >> 3) & 31)) & 255u), 0), 0) * 255.0;
            }
            int  tf    = CFG_X & 7;
            bool rgba  = (flags & 2) != 0;
            float dscl = ((flags & 4) != 0) ? 2.0 : 1.0;
            vec3 rgb; float al;
            bool ctest = (flags & 1048576) != 0;
            /* PSP-GE-EXACT-002: cut the integer texture function before lighting and blending.
             * Enhanced above 1x keeps the sampler's fractional steps. */
            if (!finer || ctest || ((BL_X >> 29) & 1) != 0) {
                /* Under the color test the colour it sees is ge.c's own (ge_gpu.c
                 * color_test_colour_inexact): the texel, read at the coordinate ct_snap keeps
                 * (nearest) or filtered there as ge.c sample_level_f filters it (TEXFILTER linear
                 * both ways), and ge.c shade()'s texture function, in integers. A texture bound at
                 * another size than the guest's (a replacement) and a render target read through
                 * its palette keep the sampler's texel. A partial write mask (bit 29 of bl.x)
                 * takes the function in integers too, over the sampler's texel: a colour 1 away
                 * from ge.c's would differ from it by the highest bit the mask lets through. */
                ivec4 ti = ivec4(t + vec4(0.5));
                ivec2 isz = rtt_box ? ivec2(pc.texenv.a, pc.fogcol.a) : ivec2(pc.texsize.xy);
                bool pal = rtt_box && ((CFG_Y >> 28) & 1) != 0;
                if (ctest && !pal && (rtt_box || textureSize(u_tex, 0) == isz)) {
                    bvec2 cm = bvec2(((CFG_Y >> 24) & 1) != 0, ((CFG_Y >> 25) & 1) != 0);
                    ivec2 off = rtt_box ? ivec2(pc.texsize.zw) : ivec2(0);
                    int sc = rtt_box ? rscale : 1;
                    ivec2 lim = textureSize(u_tex, 0) - ivec2(1);
                    ti = (flags & 64) != 0 ? ct_texel(ivec2(floor(uv_ct)), isz, cm, off, sc, lim, 0)
                                           : ct_bilinear(uv_ct, isz, cm, off, sc, lim, 0);
                }
                ivec4 vi = ivec4(v + vec4(0.5));
                bool dbl = (flags & 4) != 0;
                int dsh = dbl ? 7 : 8;
                ivec3 td = dbl ? ti.rgb * 2 : ti.rgb;
                int ta_mul = ((vi.a + 1) * ti.a) >> 8;
                ivec3 irgb; int ia;
                if (tf == 1) {
                    irgb = rgba ? ((vi.rgb + 1) * (255 - ti.a) + (ti.rgb + 1) * ti.a) >> dsh : td;
                    ia = vi.a;
                } else if (tf == 2) {
                    ivec3 e = ivec3(pc.texenv.rgb * 255.0 + 0.5);
                    irgb = ((255 - ti.rgb) * vi.rgb + ti.rgb * e + 255) >> dsh;
                    ia = rgba ? ta_mul : vi.a;
                } else if (tf == 3) {
                    irgb = td;
                    ia = rgba ? ti.a : vi.a;
                } else if (tf >= 4) {
                    irgb = dbl ? (vi.rgb + ti.rgb) * 2 : vi.rgb + ti.rgb;
                    ia = rgba ? ta_mul : vi.a;
                } else {
                    irgb = ((vi.rgb + 1) * td) >> 8;
                    ia = rgba ? ta_mul : vi.a;
                }
                rgb = vec3(clamp(irgb, ivec3(0), ivec3(255)));
                al = float(clamp(ia, 0, 255));
            } else if (tf == 1) {                /* decal */
                if (rgba) rgb = mix(v.rgb, t.rgb, t.a * (1.0 / 255.0)) * dscl;
                else      rgb = t.rgb * dscl;
                al = v.a;
            } else if (tf == 2) {                /* blend against TEXENVCOLOR */
                rgb = mix(v.rgb, pc.texenv.rgb * 255.0, t.rgb * (1.0 / 255.0)) * dscl;
                al  = rgba ? v.a * t.a * (1.0 / 255.0) : v.a;
            } else if (tf == 3) {                /* replace */
                rgb = t.rgb * dscl;
                al  = rgba ? t.a : v.a;
            } else if (tf >= 4) {                /* add */
                rgb = (v.rgb + t.rgb) * dscl;
                al  = rgba ? v.a * t.a * (1.0 / 255.0) : v.a;
            } else {                             /* modulate */
                rgb = v.rgb * t.rgb * (1.0 / 255.0) * dscl;
                al  = rgba ? v.a * t.a * (1.0 / 255.0) : v.a;
            }
            col = vec4(min(rgb, vec3(255.0)), min(al, 255.0));
        }

        /* The highlight LIGHTMODE 1 keeps apart is added to the texture function's result (ge.c
         * shade()): an interpolated value truncated to a whole number, as ge.c's is, with room for
         * the interpolation of a constant to land a hair below it. */
#ifdef SR_PIXEL_LIGHT
        col.rgb = min(col.rgb + highlight, vec3(255.0));
#else
        if (need(NEED_LIGHT)) col.rgb = min(col.rgb + floor(v_highlight * 255.0 + vec3(1.0 / 64.0)), vec3(255.0));
#endif

        /* Alpha test (func order matches ge.c alpha_test). */
        int at = pc.cfg.y, afunc = CFG_Y & 7;
        if (afunc != 1) {
            int amask = (at >> 16) & 0xFF;
            int aref  = ((at >> 8) & 0xFF) & amask;
            int av    = int(col.a + 0.5) & amask;
            bool pass;
            if      (afunc == 0) pass = false;
            else if (afunc == 2) pass = (av == aref);
            else if (afunc == 3) pass = (av != aref);
            else if (afunc == 4) pass = (av <  aref);
            else if (afunc == 5) pass = (av <= aref);
            else if (afunc == 6) pass = (av >  aref);
            else                 pass = (av >= aref);
            if (!pass) discard;
        }

        if ((flags & 8) != 0) {
            /* ge.c shade(): F = fog * 256 truncated (1 = no fog), at most 255, and
             * ((c + 1) F + (fog colour + 1)(255 - F)) / 256 truncated. */
            int f = int(clamp(v_fog, 0.0, 1.0) * 256.0);
            if (f < 256) {
                ivec3 c = ivec3(col.rgb), fc = ivec3(pc.fogcol.rgb * 255.0 + 0.5);
                col.rgb = vec3(((c + 1) * f + (fc + 1) * (255 - f)) >> 8);
            }
        }

        /* Color test (ge.c color_test, which shade() runs after fog): the colour this pixel
         * stores, rounded as the attachment and the shader blend round it, against
         * GE_COLORREF under GE_COLORTESTMASK. The masked reference and the mask ride in
         * fixa.a and fixb.a as whole numbers below 2^24, which a float holds exactly. */
        if ((flags & 1048576) != 0) {
            int cfunc = (flags >> 21) & 3;
            ivec3 c = ivec3(col.rgb + 0.5);
            int cmask = int(pc.fixb.a), cref = int(pc.fixa.a);
            int cval = (c.r | (c.g << 8) | (c.b << 16)) & cmask;
            if (cfunc == 0 || (cfunc == 2 && cval != cref) || (cfunc == 3 && cval == cref))
                discard;
        }

        /* doubled-src-alpha blend factors folded into the source color */
        if ((flags & 128) != 0) col.rgb *= clamp(col.a * 2.0, 0.0, 255.0) * (1.0 / 255.0);
        if ((flags & 256) != 0) col.rgb *= clamp(255.0 - col.a * 2.0, 0.0, 255.0) * (1.0 / 255.0);
    }

    /* Stencil test against the destination stencil (its alpha), reference OP destination
     * as in ge.c stencil_test_pass(). A failing pixel keeps its colour and takes the
     * stencil-fail op; a passing one carries the depth-pass op's value to the store.
     * The depth-fail op is KEEP (ge_gpu.c), so the pipeline depth test discards. */
    bool stencil_fail = false;
    int stencil = 0;
    ivec4 spx = ivec4(0);
#ifdef SR_DST_INTERLOCK
    /* Kills before this point stay discards; after it, a kill skips the store, so every
     * invocation that begins the critical section ends it. */
    beginInvocationInterlockARB();
    const vec4 dst_raw = imageLoad(u_dsti, ivec2(gl_FragCoord.xy));
    bool kill = false;
#define DST_TEXEL dst_raw
#else
#define DST_TEXEL texelFetch(u_dst, ivec2(gl_FragCoord.xy), 0)
#endif
    if ((flags & 8192) != 0) {
        spx = ivec4(DST_TEXEL * 255.0 + 0.5);
        if (fbfmt == 0) spx.a = 0;   /* a 565 pixel's stencil reads 0 (ge.c, PSP-GE-RASTER-001) */
        int smask = (pc.bl.z >> 16) & 0xFF, sref = (pc.bl.z >> 8) & 0xFF;
        int ref = sref & smask, val = spx.a & smask, sfunc = BL_Z & 7;
        bool pass;
        if      (sfunc == 0) pass = false;
        else if (sfunc == 1) pass = true;
        else if (sfunc == 2) pass = ref == val;
        else if (sfunc == 3) pass = ref != val;
        else if (sfunc == 4) pass = ref <  val;
        else if (sfunc == 5) pass = ref <= val;
        else if (sfunc == 6) pass = ref >  val;
        else                 pass = ref >= val;
        if (!pass) {
#ifdef SR_DST_INTERLOCK
            if ((BL_W & 7) == 0) kill = true;
#else
            if ((BL_W & 7) == 0) discard;
#endif
            stencil_fail = true;
            col = vec4(spx);
            stencil = stencil_op(BL_W & 7, spx.a, sref, fbfmt);
        } else {
            stencil = stencil_op((BL_W >> 16) & 7, spx.a, sref, fbfmt);
        }
    }

#ifdef SR_DST_INTERLOCK
    /* Shader-owned depth, in ge.c's order (put_px_rgba_tested): after the stencil test, before
     * the blend. The fragment's z is rounded to nearest, as the depth-range test above takes it;
     * that is assumed to equal the D16 attachment's own conversion, which Vulkan asks for but does
     * not require, so an EQUAL or NOTEQUAL test between an early-depth run and a shader-depth run
     * of one op relies on it. A failing fragment is dropped: the depth-fail op is KEEP
     * wherever the test can fail (ge_gpu.c stencil_gpu_supported). */
    if (k_ztest && !kill && !stencil_fail) {
        int zfunc = (CFG_Z_TOP >> 4) & 7;        /* VkCompareOp: 0 NEVER .. 7 ALWAYS */
        uint zi = uint(gl_FragCoord.y) * uint(imageSize(u_dsti).x) + uint(gl_FragCoord.x);
        uint zsh = (zi & 1u) * 16u;
        uint z = uint(clamp(gl_FragCoord.z * 65535.0 + 0.5, 0.0, 65535.0));
        uint zold = (atomicOr(u_z.w[zi >> 1u], 0u) >> zsh) & 0xFFFFu;
        bool zpass;
        if      (zfunc == 0) zpass = false;
        else if (zfunc == 1) zpass = z <  zold;
        else if (zfunc == 2) zpass = z == zold;
        else if (zfunc == 3) zpass = z <= zold;
        else if (zfunc == 4) zpass = z >  zold;
        else if (zfunc == 5) zpass = z != zold;
        else if (zfunc == 6) zpass = z >= zold;
        else                 zpass = true;
        if (!zpass) kill = true;
        else if (((CFG_Z_TOP >> 7) & 1) != 0) atomicXor(u_z.w[zi >> 1u], (z ^ zold) << zsh);
    }
#endif

    /* Shader blend: full PSP factor/equation set against the destination snapshot,
     * integer math identical to ge.c blend_chan(). Runs BEFORE dither/quantization so
     * the 16-bit lattice snap applies to the blend RESULT, like the hardware store. */
    if ((flags & 4096) != 0 && !stencil_fail) {
        ivec4 dpx = ivec4(DST_TEXEL * 255.0 + 0.5);
        if (fbfmt == 0) dpx.a = 0;   /* blending reads a 565 pixel's alpha as 0 (ge.c read_fb_px) */
        ivec3 s   = ivec3(col.rgb + 0.5);
        int   sa  = int(col.a + 0.5);
        int   sf  = BL_X & 0xFF, df = (BL_X >> 8) & 0xFF, eq = (BL_X >> 16) & 7;
        ivec3 fs  = blend_factor(sf, true,  s, sa, dpx.rgb, dpx.a);
        ivec3 fd  = blend_factor(df, false, s, sa, dpx.rgb, dpx.a);
        ivec3 sv  = blend_mul(s, fs), dv = blend_mul(dpx.rgb, fd);
        ivec3 res;
        if      (eq == 1) res = clamp(sv - dv, 0, 255);
        else if (eq == 2) res = clamp(dv - sv, 0, 255);
        else if (eq == 3) res = min(s, dpx.rgb);        /* min/max/absdiff: factors ignored */
        else if (eq == 4) res = max(s, dpx.rgb);
        else if (eq == 5) res = abs(s - dpx.rgb);
        else if (eq >= 6) res = s;                      /* 6 and 7 pass the source through */
        else              res = clamp(sv + dv, 0, 255);
        col.rgb = vec3(res);
    }

    /* PSP 4x4 ordered dither: same signed offset added to r/g/b, keyed by GUEST
     * framebuffer pixel position (ge.c compose_px_rgba) — divide the device coordinate
     * by the render scale so upscaled rendering keeps the native pattern. Applies in
     * clear mode too, and post-blend when shader blending is active (hardware order). */
    if ((flags & 512) != 0 && !stencil_fail) {
        ivec2 fc = ivec2(gl_FragCoord.xy) / rscale;
        int row = pc.dith[fc.y & 3];
        int dv = (row >> ((fc.x & 3) * 8)) & 0xFF;
        if (dv >= 128) dv -= 256;           /* sign-extend packed s8 */
        col.rgb = clamp(col.rgb + float(dv), 0.0, 255.0);
    }

    /* Native 16-bit store quantization (framebuffer psm 0/1/2). Emulates the precision
     * limit of the real 5650/5551/4444 framebuffer: pack by truncation, expand by bit
     * replication — identical to ge.c pack_fb + unpack_color, so the RGBA8 image and
     * guest VRAM stay bit-identical across arbitrarily many frames. The host twin's full
     * colour (65536) keeps the colour and snaps only the alpha, which holds the stencil. */
    if ((flags & 65536) != 0) {
        if (fbfmt == 0) col.a = 255.0;
        else if (fbfmt == 1) col.a = col.a >= 128.0 ? 255.0 : 0.0;
        else if (fbfmt == 2) col.a = quant_chan(col.a, 4);
    } else if (fbfmt == 0) {
        col = vec4(quant_chan(col.r, 5), quant_chan(col.g, 6), quant_chan(col.b, 5), 255.0);
    } else if (fbfmt == 1) {
        col = vec4(quant_chan(col.r, 5), quant_chan(col.g, 5), quant_chan(col.b, 5),
                   col.a >= 128.0 ? 255.0 : 0.0);
    } else if (fbfmt == 2) {
        col = vec4(quant_chan(col.r, 4), quant_chan(col.g, 4), quant_chan(col.b, 4),
                   quant_chan(col.a, 4));
    }

    /* GE logic operation (ge.c apply_logic_op, #3285): bl.x bit 28 on, bits 24-27 the operation,
     * never in clear mode. ge.c runs it on the 8-bit colour after the blend and the dither, against
     * the destination's 8-bit colour, and stores the top bits; here it runs on the snapped colour
     * against the destination as the image holds it. Each operation is bitwise and bit replication
     * copies bits, so the result is the same lattice value. The alpha, which holds the stencil, is
     * the source's (the stencil code below). A stencil-fail pixel stores no colour. */
    if (((BL_X >> 28) & 1) != 0 && !stencil_fail) {
        int lop = (BL_X >> 24) & 15;
        ivec3 s = ivec3(col.rgb + 0.5);
        ivec3 d = ivec3(0);
        if (lop != 0 && lop != 12 && lop != 15) d = ivec3(DST_TEXEL.rgb * 255.0 + 0.5);
        ivec3 r;
        if      (lop == 0)  r = ivec3(0);
        else if (lop == 1)  r = s & d;
        else if (lop == 2)  r = s & ~d;
        else if (lop == 3)  r = s;
        else if (lop == 4)  r = ~s & d;
        else if (lop == 5)  r = d;
        else if (lop == 6)  r = s ^ d;
        else if (lop == 7)  r = s | d;
        else if (lop == 8)  r = ~(s | d);
        else if (lop == 9)  r = ~(s ^ d);
        else if (lop == 10) r = ~d;
        else if (lop == 11) r = s | ~d;
        else if (lop == 12) r = ~s;
        else if (lop == 13) r = ~s | d;
        else if (lop == 14) r = ~(s & d);
        else                r = ivec3(255);
        col.rgb = vec3(r & 255);
    }

    /* The stored stencil is the op's value on the native lattice, under the alpha write
     * mask (ge.c pack_fb + fb_write_mask_native: a set mask bit keeps the old bit). On the
     * native lattice a bitwise merge of expanded values equals the merge of native bits. */
    if ((flags & 8192) != 0) {
        int amask = quant_alpha((pc.bl.w >> 24) & 0xFF, fbfmt);
        int a = quant_alpha(stencil, fbfmt);
        col.a = float((a & ~amask) | (spx.a & amask));
    }
    /* A stencil state that stores a constant without reading the destination (ge_gpu.c
     * stencil_fixed_alpha, 8888 targets only): ZERO or REPLACE under a full write mask. */
    if ((flags & 32768) != 0) col.a = float(pc.bl.z & 0xFF);

    /* A write mask that keeps some bits of a channel and writes others (ge_gpu.c, #3294): each
     * masked bit keeps the destination's, as ge.c's (new & ~mask) | (old & mask) on the packed
     * pixel, after every step above. The colour, the destination and the mask are all on the
     * native lattice, where bit replication copies bits, so the merge of the expanded values
     * is the expanded merge. Clear mode masks its alpha here too; outside it the alpha is the
     * stencil, masked above. */
    if (((BL_X >> 29) & 1) != 0) {
        ivec4 keep = ivec4(pc.bl.y >> 8, pc.bl.y >> 16, pc.bl.y >> 24,
                           (flags & 32) != 0 ? quant_alpha((pc.bl.w >> 24) & 0xFF, fbfmt) : 0) & 0xFF;
        ivec4 old = ivec4(DST_TEXEL * 255.0 + 0.5);
        col = vec4((ivec4(col + 0.5) & ~keep) | (old & keep));
    }

#ifdef SR_DST_INTERLOCK
    /* The store, under the write mask: a channel the draw does not write keeps the raw loaded
     * destination (never the blend's 565 alpha of 0). */
    if (!kill) {
        vec4 o = col * (1.0 / 255.0);
        int cmask = CFG_Z_TOP;                   /* VkColorComponentFlags: R 1, G 2, B 4, A 8 */
        if ((cmask & 1) == 0) o.r = dst_raw.r;
        if ((cmask & 2) == 0) o.g = dst_raw.g;
        if ((cmask & 4) == 0) o.b = dst_raw.b;
        if ((cmask & 8) == 0) o.a = dst_raw.a;
        imageStore(u_dsti, ivec2(gl_FragCoord.xy), o);
    }
    endInvocationInterlockARB();
#else
    o_color = col * (1.0 / 255.0);
#endif
}
