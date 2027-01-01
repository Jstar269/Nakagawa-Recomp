#version 450
// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Translates src/rt/ge.c's transform and lighting (decode_model_vtx skinning, transform_model_vtx_clip,
// light_vertex, project_corner_cvtx) and ge_gpu.c's put_vert into GLSL.
// Modified by Nakagawa Recomp contributors, 2026-10-31.
// See NOTICE.md for upstream lineage and modification provenance.
// Derived from PPSSPP (https://github.com/hrydgard/ppsspp), GPL-2.0-or-later
// Copyright (c) 2012- PPSSPP Project and contributors

/* PSP GE vertex stage with transform and lighting (#318). The CPU path (psp.vert) receives
 * vertices ge.c already transformed and lit; this stage receives the decoded model-space vertex
 * (ge_shared.h GeTnlVtx) and the PRIM's parameter record (GeTnlParams) and computes the same
 * values: skinning (decode_model_vtx), world, view and projection, fog and texture coordinates
 * (transform_model_vtx_clip), light_vertex (its power, ge_light_pow, is
 * the same text as ge.c's), the perspective divide and viewport
 * (project_corner_cvtx) and the backend's vertex capture (put_vert: the 28.4 snap and the colour clamp). ge.c offers
 * a PRIM here only when no vertex can be clipped, dropped or non-finite, so there is no
 * acceptance step.
 *
 * Bit-exact by construction, under the contract ge.c checks (every input 0 or normal, of
 * magnitude 2^-40..2^40):
 *   - Vulkan rounds add, subtract and multiply correctly, and every result here is `precise`
 *     (no contraction into fused multiply-add), evaluated in C's left-to-right order. The CPU
 *     reference is built for baseline x86-64, which has no fused multiply-add either.
 *   - Intermediate values can still be subnormal (a squared length of a small transformed
 *     normal, by cancellation or scale), which the CPU keeps. The DenormPreserve execution mode
 *     (SPV_KHR_float_controls) keeps them here too; the backend runs this stage only on a device
 *     that reports shaderDenormPreserveFloat32.
 *   - Division and square root are not correctly rounded in Vulkan, so div_rn and sqrt_rn
 *     compute them exactly in integer arithmetic, rounding to nearest even, for subnormal
 *     operands and quotients as well.
 *   - Constants that C folds (1.0f/255.0f) are their float bit patterns. */

#extension GL_EXT_spirv_intrinsics : require
spirv_execution_mode(extensions = ["SPV_KHR_float_controls"], capabilities = [4464], 4459, 32);

layout(location = 0) in vec3  in_pos;
layout(location = 1) in vec3  in_nrm;
layout(location = 2) in vec2  in_uv;
layout(location = 3) in uvec4 in_color;    /* R8G8B8A8_UINT */
layout(location = 4) in vec4  in_w0;
layout(location = 5) in vec4  in_w1;
layout(location = 6) in uint  in_param;    /* record index, relative to gl_InstanceIndex */

/* GeTnlParams, as 32-bit words. Offsets (in words) follow the C struct. */
layout(std430, set = 1, binding = 0) readonly buffer TnlParams { uint words[]; } tnl;
#define P_WORDS    273
#define P_WORLD    0
#define P_VIEW     12
#define P_PROJ     24
#define P_BONE     40
#define P_VP       136
#define P_OFF      142
#define P_TEX      144
#define P_FOG      150
#define P_FOGMODE  153
#define P_WEIGHTS  154
#define P_LIGHTING 155
#define P_MATUPD   156
#define P_LITALPHA 157
#define P_AMBALPHA 158
#define P_MATAMB   159
#define P_MATDIF   162
#define P_EMISSIVE 165
#define P_AMB      168
#define P_MATSPE   171
#define P_SPECEXP  174
#define P_SEPARATE 175
#define P_LIGHT    176
#define P_WHOLEDEPTH 272
#define L_WORDS    24     /* on, point, l[3], acol[3], dcol[3], att[3], comp, scol[3], spot, dir[3], exp, cut */

layout(location = 0) noperspective out vec2  v_uv;
layout(location = 1) noperspective out float v_rw;
layout(location = 2) noperspective out float v_fog;
layout(location = 3) noperspective out vec4  v_color;
layout(location = 4) flat out uvec4 v_uvbox;
layout(location = 6) flat out vec2 v_vtxa;
layout(location = 5) noperspective out vec3 v_highlight;
layout(location = 7) flat out uvec4 v_plane[3];

precise gl_Position;

uint s_base;
float pf(int i) { return uintBitsToFloat(tnl.words[s_base + uint(i)]); }
uint  pu(int i) { return tnl.words[s_base + uint(i)]; }

/* The significand of a nonzero float as an integer with its leading one at bit 23, and the
 * biased exponent e for which |a| = m * 2^(e - 150); a subnormal is normalised. */
uint sig24(uint ua, out int e) {
    uint f = (ua >> 23) & 0xffu, m = ua & 0x7fffffu;
    if (f != 0u) { e = int(f); return m | 0x800000u; }
    int sh = 23 - findMSB(m);
    e = 1 - sh;
    return m << uint(sh);
}

/* a / b rounded to nearest even, for a zero, normal or subnormal a and a nonzero finite b
 * whose quotient does not overflow: restoring division of the 24-bit significands, 24 bits
 * plus a round bit, and a sticky bit; a quotient below the normal range is shifted into the
 * subnormal range before it is rounded. */
float div_rn(float a, float b) {
    uint ua = floatBitsToUint(a), ub = floatBitsToUint(b);
    uint sign = (ua ^ ub) & 0x80000000u;
    if ((ua & 0x7fffffffu) == 0u) return uintBitsToFloat(sign);
    int ea, eb;
    uint ma = sig24(ua, ea), mb = sig24(ub, eb);
    int e = ea - eb + 127;
    if (ma < mb) { ma <<= 1; e -= 1; }
    uint q = 0u, r = ma;
    for (int i = 0; i < 25; i++) {
        q <<= 1;
        if (r >= mb) { r -= mb; q |= 1u; }
        r <<= 1;
    }
    uint sticky = r != 0u ? 1u : 0u;
    if (e < 1) {
        int sh = 1 - e;
        if (sh > 25) return uintBitsToFloat(sign);
        if ((q & ((1u << uint(sh)) - 1u)) != 0u) sticky = 1u;
        q >>= uint(sh);
        e = 0;
    }
    uint round_bit = q & 1u;
    q >>= 1;
    if (round_bit != 0u && (sticky != 0u || (q & 1u) != 0u)) q += 1u;
    if (e == 0) return uintBitsToFloat(sign | q);     /* 0x800000 is the smallest normal */
    if (q == 0x1000000u) { q >>= 1; e += 1; }
    return uintBitsToFloat(sign | (uint(e) << 23) | (q & 0x7fffffu));
}

/* sqrt(a) rounded to nearest even, for a zero, positive normal or positive subnormal a:
 * digit-by-digit square root of the significand scaled to 50 bits, giving 24 bits plus a round
 * bit, and a sticky bit. The root of a subnormal is normal. */
float sqrt_rn(float a) {
    uint ua = floatBitsToUint(a);
    if ((ua & 0x7fffffffu) == 0u) return a;
    int ef;
    uint m = sig24(ua, ef);
    int ee = ef - 150;                               /* a = m * 2^ee */
    if ((ee & 1) != 0) { m <<= 1; ee -= 1; } else { m <<= 2; ee -= 2; }   /* m < 2^26 */
    uint rem = 0u, root = 0u;
    for (int k = 0; k < 25; k++) {                   /* the radicand is m * 2^24 */
        int bit = 48 - 2 * k;
        uint pair = bit >= 24 ? (m >> uint(bit - 24)) & 3u : 0u;
        rem = (rem << 2) | pair;
        uint trial = (root << 2) | 1u;
        root <<= 1;
        if (rem >= trial) { rem -= trial; root |= 1u; }
    }
    uint round_bit = root & 1u;
    uint q = root >> 1;
    int er = ee / 2 + 139;
    if (round_bit != 0u && (rem != 0u || (q & 1u) != 0u)) q += 1u;
    if (q == 0x1000000u) { q >>= 1; er += 1; }
    return uintBitsToFloat((uint(er) << 23) | (q & 0x7fffffu));
}

/* The power of the specular and powered-diffuse terms, in the subset of C and GLSL the two share:
 * the block between the BEGIN and END markers is the same text as in ge.c, which says what it is
 * and what measured it. These definitions give GLSL the helper names that text uses. */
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

float clampf01(float v) { return v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v; }
int clamp8(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }

/* ge.c mat43_mul: o = m[0..2] x + m[3..5] y + m[6..8] z + m[9..11], left to right. */
vec3 mat43(int at, vec3 p) {
    precise float ox = pf(at + 0) * p.x + pf(at + 3) * p.y + pf(at + 6) * p.z + pf(at + 9);
    precise float oy = pf(at + 1) * p.x + pf(at + 4) * p.y + pf(at + 7) * p.z + pf(at + 10);
    precise float oz = pf(at + 2) * p.x + pf(at + 5) * p.y + pf(at + 8) * p.z + pf(at + 11);
    return vec3(ox, oy, oz);
}

/* ge.c mat33_mul: the upper 3x3 only. */
vec3 mat33(int at, vec3 p) {
    precise float ox = pf(at + 0) * p.x + pf(at + 3) * p.y + pf(at + 6) * p.z;
    precise float oy = pf(at + 1) * p.x + pf(at + 4) * p.y + pf(at + 7) * p.z;
    precise float oz = pf(at + 2) * p.x + pf(at + 5) * p.y + pf(at + 8) * p.z;
    return vec3(ox, oy, oz);
}

/* ge.c mat44_mul on (x, y, z, 1). */
vec4 mat44(int at, vec3 p) {
    precise float ox = pf(at + 0) * p.x + pf(at + 4) * p.y + pf(at + 8)  * p.z + pf(at + 12);
    precise float oy = pf(at + 1) * p.x + pf(at + 5) * p.y + pf(at + 9)  * p.z + pf(at + 13);
    precise float oz = pf(at + 2) * p.x + pf(at + 6) * p.y + pf(at + 10) * p.z + pf(at + 14);
    precise float ow = pf(at + 3) * p.x + pf(at + 7) * p.y + pf(at + 11) * p.z + pf(at + 15);
    return vec4(ox, oy, oz, ow);
}

/* ge_shared.h ge_corner_snap: a sixteenth of a pixel, rounded down when 1/w is 1. */
float corner_snap(float v, float rw) {
    precise float s = floor(v * 16.0 + (rw == 1.0 ? 0.0 : 0.375)) * 0.0625;
    return s;
}

/* ge_shared.h line_end_grid. `bit` is 2^(e - 142) for the larger operand's exponent field e, and `per` its
 * inverse. ge.c offers no PRIM whose corners lie outside 8 to 4088 (tnl_corners_ok), so the larger operand is
 * at least 4 and both are normal numbers. */
float line_end_grid(float from_centre, float centre) {
    uint e = floatBitsToUint(max(abs(from_centre), abs(centre))) >> 23;
    float bit = uintBitsToFloat((e - 15u) << 23), per = uintBitsToFloat((269u - e) << 23);
    precise float cut = trunc(from_centre * per) * bit;
    precise float s = floor((cut + centre) * 16.0) * 0.0625;
    return s;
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

float corner_rw(float w) {
    uint bits = floatBitsToUint(w);   /* tnl_corners_ok requires positive normal w */
    return ldexp(float(reciprocal(bits)), 111 - int(bits >> 23));
}

/* ge_viewport_product cuts the exact product twice. The product of two
 * 24-bit significands has 47 or 48 bits. Take its leading 16 before
 * converting back to float so a rounded multiply cannot carry into them. */
float product16(float a, float b) {
    if (a == 0.0 || b == 0.0) return 0.0;
    uint x = floatBitsToUint(a), y = floatBitsToUint(b), hi, lo;
    int ex, ey;
    umulExtended(sig24(x, ex), sig24(y, ey), hi, lo);
    bool wide = hi >= 32768u;
    uint m = wide ? hi : (hi << 1) | (lo >> 31);
    float p = ldexp(float(m), ex + ey - (wide ? 268 : 269));
    return ((x ^ y) >> 31) != 0u ? -p : p;
}

/* ge_shared.h ge_mapped_depth. Align both terms to the larger exponent. */
float f24(float x) { return uintBitsToFloat(floatBitsToUint(x) & 0xffffff00u); }

float mapped_depth(float z, float w, float scale, float centre) {
    float scaled = product16(product16(f24(z), corner_rw(w)), scale);
    uint e = clamp(floatBitsToUint(max(abs(scaled), abs(centre))) >> 23, 26u, 226u);
    float bit = uintBitsToFloat((e - 15u) << 23), per = uintBitsToFloat((269u - e) << 23);
    precise float sum = trunc(scaled * per) + trunc(centre * per);
    return f24(sum * bit);
}

void main() {
    s_base = (in_param + uint(gl_InstanceIndex)) * uint(P_WORDS);
    const float k_inv255 = uintBitsToFloat(0x3b808081u);   /* 1.0f / 255.0f */

    /* decode_model_vtx: every weight that is not 0, bone by bone. */
    precise vec3 pos = in_pos;
    precise vec3 nrm = in_nrm;
    int nw = int(pu(P_WEIGHTS));
    if (nw > 0) {
        float w[8] = float[8](in_w0.x, in_w0.y, in_w0.z, in_w0.w, in_w1.x, in_w1.y, in_w1.z, in_w1.w);
        precise float px = 0.0, py = 0.0, pz = 0.0, nx = 0.0, ny = 0.0, nz = 0.0;
        for (int i = 0; i < nw; i++) {
            if (w[i] == 0.0) continue;
            vec3 t = mat43(P_BONE + 12 * i, in_pos);
            px = px + t.x * w[i]; py = py + t.y * w[i]; pz = pz + t.z * w[i];
            vec3 tn = mat33(P_BONE + 12 * i, in_nrm);
            nx = nx + tn.x * w[i]; ny = ny + tn.y * w[i]; nz = nz + tn.z * w[i];
        }
        pos = vec3(px, py, pz);
        nrm = vec3(nx, ny, nz);
    }

    /* transform_model_vtx_clip */
    vec3 wp = mat43(P_WORLD, pos);
    vec3 cp = mat43(P_VIEW, wp);
    vec4 clip = mat44(P_PROJ, cp);

    float fog = 1.0;
    uint fog_mode = pu(P_FOGMODE);
    if (fog_mode == 1u) {
        fog = pf(P_FOG + 2);
    } else if (fog_mode == 2u) {
        precise float f = (cp.z + pf(P_FOG + 0)) * pf(P_FOG + 1);
        fog = clampf01(f);
    }

    precise float u = (in_uv.x * pf(P_TEX + 0) + pf(P_TEX + 2)) * pf(P_TEX + 4);
    precise float tv = (in_uv.y * pf(P_TEX + 1) + pf(P_TEX + 3)) * pf(P_TEX + 5);

    int r = int(in_color.r), g = int(in_color.g), b = int(in_color.b), a = int(in_color.a);
    int hr = 0, hg = 0, hb = 0;   /* GeVtx.highlight */
    if (pu(P_LIGHTING) != 0u) {
        /* the world-space normal, normalized */
        vec3 wn = mat33(P_WORLD, nrm);
        precise float nl2 = wn.x * wn.x + wn.y * wn.y + wn.z * wn.z;
        float nl = sqrt_rn(nl2);
        float wnx = wn.x, wny = wn.y, wnz = wn.z;
        if (nl > 0.0) { wnx = div_rn(wnx, nl); wny = div_rn(wny, nl); wnz = div_rn(wnz, nl); }

        /* light_vertex */
        uint mupd = pu(P_MATUPD);
        precise float vrf = float(r) * k_inv255, vgf = float(g) * k_inv255, vbf = float(b) * k_inv255;
        int la = (mupd & 1u) != 0u ? clamp8((a * int(pu(P_AMBALPHA)) + 127) / 255) : int(pu(P_LITALPHA));
        float mar = pf(P_MATAMB + 0), mag = pf(P_MATAMB + 1), mab = pf(P_MATAMB + 2);
        float mdr = pf(P_MATDIF + 0), mdg = pf(P_MATDIF + 1), mdb = pf(P_MATDIF + 2);
        float msr = pf(P_MATSPE + 0), msg = pf(P_MATSPE + 1), msb = pf(P_MATSPE + 2);
        float spec = pf(P_SPECEXP);
        /* towards the camera: the view matrix's third column */
        float ex = pf(P_VIEW + 2), ey = pf(P_VIEW + 5), ez = pf(P_VIEW + 8);
        if ((mupd & 1u) != 0u) { mar = vrf; mag = vgf; mab = vbf; }
        if ((mupd & 2u) != 0u) { mdr = vrf; mdg = vgf; mdb = vbf; }
        if ((mupd & 4u) != 0u) { msr = vrf; msg = vgf; msb = vbf; }
        precise float lr = pf(P_EMISSIVE + 0) + pf(P_AMB + 0) * mar;
        precise float lg = pf(P_EMISSIVE + 1) + pf(P_AMB + 1) * mag;
        precise float lb = pf(P_EMISSIVE + 2) + pf(P_AMB + 2) * mab;
        bool separate = pu(P_SEPARATE) != 0u;
        precise float hlr = 0.0, hlg = 0.0, hlb = 0.0;
        for (int i = 0; i < 4; i++) {
            int l = P_LIGHT + L_WORDS * i;
            if (pu(l + 0) == 0u) continue;
            precise float lx = pf(l + 2), ly = pf(l + 3), lz = pf(l + 4);
            float att = 1.0;
            if (pu(l + 1) != 0u) {   /* point or spot: from the vertex, attenuated */
                lx = lx - wp.x; ly = ly - wp.y; lz = lz - wp.z;
                precise float d2 = lx * lx + ly * ly + lz * lz;
                float d = sqrt_rn(d2);
                precise float den = pf(l + 11) + pf(l + 12) * d + pf(l + 13) * d2;
                att = den > 0.0 ? clampf01(div_rn(1.0, den)) : den < 0.0 ? 0.0 : 1.0;
                if (d > 0.0) { lx = div_rn(lx, d); ly = div_rn(ly, d); lz = div_rn(lz, d); }
                if (pu(l + 18) != 0u) {   /* the cone of a spot light */
                    precise float c = lx * pf(l + 19) + ly * pf(l + 20) + lz * pf(l + 21);
                    precise float cone = att * (c >= pf(l + 23) ? ge_light_pow(c, pf(l + 22)) : 0.0);
                    att = cone;
                }
            }
            uint comp = pu(l + 14);
            precise float ndl = wnx * lx + wny * ly + wnz * lz;
            bool facing = ndl >= 0.0;
            if (ndl < 0.0) ndl = 0.0;
            if (comp == 2u) ndl = ge_light_pow(ndl, spec);   /* powered diffuse */
            precise float addr = att * (pf(l + 5) * mar + pf(l + 8) * mdr * ndl);
            precise float addg = att * (pf(l + 6) * mag + pf(l + 9) * mdg * ndl);
            precise float addb = att * (pf(l + 7) * mab + pf(l + 10) * mdb * ndl);
            lr = lr + addr; lg = lg + addg; lb = lb + addb;
            if ((comp & 1u) != 0u && facing) {   /* specular: halfway between light and camera */
                precise float hx = lx + ex, hy = ly + ey, hz = lz + ez;
                precise float hd2 = hx * hx + hy * hy + hz * hz;
                float hd = sqrt_rn(hd2);
                precise float nh = wnx * hx + wny * hy + wnz * hz;
                float sp = ge_light_pow(hd > 0.0 ? div_rn(nh, hd) : 0.0, spec);
                precise float spr = att * pf(l + 15) * msr * sp;
                precise float spg = att * pf(l + 16) * msg * sp;
                precise float spb = att * pf(l + 17) * msb * sp;
                if (separate) { hlr = hlr + spr; hlg = hlg + spg; hlb = hlb + spb; }
                else { lr = lr + spr; lg = lg + spg; lb = lb + spb; }
            }
        }
        precise float sr = lr * 255.0 + 0.5, sg = lg * 255.0 + 0.5, sb = lb * 255.0 + 0.5;
        r = clamp8(int(sr)); g = clamp8(int(sg)); b = clamp8(int(sb)); a = clamp8(la);
        precise float shr = hlr * 255.0 + 0.5, shg = hlg * 255.0 + 0.5, shb = hlb * 255.0 + 0.5;
        hr = clamp8(int(shr)); hg = clamp8(int(shg)); hb = clamp8(int(shb));
    }

    /* project_corner_cvtx */
    float inv_w = div_rn(1.0, clip.w);
    float corner = corner_rw(clip.w);
    float fx = product16(product16(clip.x, corner), pf(P_VP + 0));
    float fy = product16(product16(clip.y, corner), pf(P_VP + 1));
    precise float sx = line_end_grid(fx, pf(P_VP + 3)) - pf(P_OFF + 0);
    precise float sy = line_end_grid(fy, pf(P_VP + 4)) - pf(P_OFF + 1);
    /* ge_shared.h ge_whole_depth, for a depth buffer that keeps it */
    precise float ndcz = clip.z * inv_w, scaled = ndcz * pf(P_VP + 2), whole = scaled + pf(P_VP + 5);
    precise float szr = pu(P_WHOLEDEPTH) != 0u ? whole : mapped_depth(clip.z, clip.w, pf(P_VP + 2), pf(P_VP + 5));
    float sz = szr < 0.0 ? 0.0 : szr > 65535.0 ? 65535.0 : szr;
    precise float uw = u * inv_w, vw = tv * inv_w;

    /* put_vert, then psp.vert */
    float x = corner_snap(sx, inv_w), y = corner_snap(sy, inv_w);
    gl_Position = vec4(x * (1.0 / 256.0) - 1.0,
                       y * (1.0 / 136.0) - 1.0,
                       sz * (1.0 / 65535.0),
                       1.0);
    v_uv    = vec2(uw, vw);
    v_rw    = inv_w;
    v_plane[2].w = 1u;   /* no CPU planes on this path */
    v_fog   = fog;
    v_color = vec4(div_rn(float(clamp8(r)), 255.0), div_rn(float(clamp8(g)), 255.0),
                   div_rn(float(clamp8(b)), 255.0), div_rn(float(clamp8(a)), 255.0));
    v_highlight = vec3(div_rn(float(hr), 255.0), div_rn(float(hg), 255.0), div_rn(float(hb), 255.0));
    v_uvbox = floatBitsToUint(vec4(1.0, 1.0, 0.0, 0.0));   /* transform mode: no edge clamp (psp.vert) */
    v_vtxa  = vec2(0.0);   /* read only for a level of detail per fragment, which never comes here */
}
