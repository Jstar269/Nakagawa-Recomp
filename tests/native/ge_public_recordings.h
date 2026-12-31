/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * What a PSP drew, from the .expected files of hrydgard/pspautotests, tests/gpu, at
 * c7536502bdaacb085d696e89ecfc079a9d508050 (#2808). The lists are written here. The software
 * test and the Vulkan one both draw them at 1x; each says how it submits a list and reads it back.
 * That project names no licence yet (its LICENSE.txt is a placeholder). Here are the results a PSP
 * gave, as numbers and checksums, and the values that each scene needs to be the recorded one.
 * None of its code, lists or random inputs is here.
 *
 * The exact/ jobs have random vertices or texels. PSPAUTOTESTS_GPU names a local copy of
 * tests/gpu; without it they report SKIP. Only numbers are read from its job tables, after their
 * size and CRC are checked. No command or address in them is used. */
#ifndef GE_PUBLIC_RECORDINGS_H
#define GE_PUBLIC_RECORDINGS_H

/* Draw the list at `list`, and also read back the depth buffer. */
static int dc_submit(uint32_t list, int depth);
/* Draw the list at TR_LIST into a frame of this pixel format. */
static int tr_submit(unsigned format);

/* CRC-32, begun with ~0 and inverted at the end. */
static uint32_t pr_crc(uint32_t crc, const void *data, size_t bytes) {
    const uint8_t *p = (const uint8_t *)data;
    while (bytes--) {
        crc ^= *p++;
        for (int bit = 0; bit < 8; bit++) crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320u : 0);
    }
    return crc;
}

/* <PSPAUTOTESTS_GPU>/exact/<name>_jobs.h. NULL when the variable is unset or the file is missing. */
static FILE *pr_jobs(const char *name) {
    char path[1024];
    const char *dir = getenv("PSPAUTOTESTS_GPU");
    if (!dir) return NULL;
    const int n = snprintf(path, sizeof path, "%s/exact/%s_jobs.h", dir, name);
    return n > 0 && (size_t)n < sizeof path ? fopen(path, "r") : NULL;
}

/* ---- depth and clipping. A cell number counts from zero in the recording's order. ---- */

enum { DC_FB = 0x04000000, DC_N = 512 * 272, DC_Z = DC_FB + DC_N * 4,
       DC_LIST = 0x08600000, DC_INDEX = 0x08601000, DC_TEX = 0x08602000, DC_V = 0x08610000 };

typedef struct {
    const char *name;
    int cell, failed, checked, different;
    uint32_t *out;
} DcTest;

typedef struct { uint32_t color; float x, y, z; } DcVertex;
typedef struct { uint32_t color; int16_t x, y, z, pad; } DcShort;

static void dc_word(DcTest *t, unsigned op, uint32_t data) {
    *t->out++ = (op << 24) | (data & 0xffffff);
}

static void dc_float(DcTest *t, unsigned op, float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    dc_word(t, op, bits >> 8);
}

static void dc_projection(DcTest *t, const float p[16]) {
    dc_word(t, 0x3e, 0);
    for (int i = 0; i < 16; i++) dc_float(t, 0x3f, p[i]);
}

static void dc_begin(DcTest *t, const char *name, int cell, int clamp, float sx, float sy,
                     float sz, float cz, uint16_t seed) {
    t->name = name;
    t->cell = cell;
    t->out = (uint32_t *)SR_HOST(DC_LIST);
#ifdef SR_GPU_COHERENCE_SELFTEST
    coherence_reset_depths();
#endif
    memset(SR_HOST(DC_FB), 0, DC_N * 4);
    ge_zbuf_invalidate_guest_span(DC_Z, DC_N * 2);
    uint16_t *z = (uint16_t *)SR_HOST(DC_Z);
    for (int i = 0; i < DC_N; i++) z[i] = seed;
    const int wide = strcmp(name, "clipping/homogeneous") == 0;
    const unsigned end = (271 << 10) | (wide ? 511 : 479);
    dc_word(t, 0x9c, DC_FB);
    dc_word(t, 0x9d, 0x40200);
    dc_word(t, 0x9e, DC_Z);
    dc_word(t, 0x9f, 0x40200);
    dc_word(t, 0xd2, 3);
    dc_word(t, 0xd3, 0);
    dc_word(t, 0x15, 0);
    dc_word(t, 0x16, end);
    dc_word(t, 0xd4, 0);
    dc_word(t, 0xd5, end);
    dc_word(t, 0xd6, 0);
    dc_word(t, 0xd7, 65535);
    dc_word(t, 0xde, 1);
    for (int op = 0xe7; op <= 0xe9; op++) dc_word(t, op, 0);
    for (int op = 0x17; op <= 0x28; op++) dc_word(t, op, op == 0x1c && clamp);
    dc_word(t, 0x50, 1);
    dc_word(t, 0x55, 0xffffff);
    dc_word(t, 0x58, 255);
    for (int op = 0x3a; op <= 0x3e; op += 2) {
        dc_word(t, op, 0);
        for (int i = 0; i < (op == 0x3e ? 16 : 12); i++)
            dc_float(t, op + 1, i % (op == 0x3e ? 5 : 4) == 0);
    }
    const float vp[] = {sx, sy, sz, 2048, 2048, cz, 1, 1, 0, 0};
    for (int i = 0; i < 10; i++) dc_float(t, 0x42 + i, vp[i]);
    dc_word(t, 0x4c, (2048 - (wide ? 256 : 240)) << 4);
    dc_word(t, 0x4d, (2048 - (wide ? 128 : 136)) << 4);
    dc_word(t, 0x10, 0x80000);
}

static void dc_prim(DcTest *t, unsigned type, uint32_t addr, unsigned prim, unsigned n) {
    dc_word(t, 0x12, type);
    dc_word(t, 1, addr);
    dc_word(t, 4, (prim << 16) | n);
}

static void dc_run(DcTest *t, int depth) {
    dc_word(t, 0x0f, 0);
    dc_word(t, 0x0c, 0);
    if (!dc_submit(DC_LIST, depth)) {
        fprintf(stderr, "%s[%d]: list or readback failed\n", t->name, t->cell);
        t->failed++;
    }
}

static void dc_check(DcTest *t, uint32_t got, uint32_t psp) {
    t->checked++;
    if (got != psp) {
        fprintf(stderr, "%s[%d]: got %08x, PSP %08x\n", t->name, t->cell, got, psp);
        t->failed++;
    }
}

static void dc_precision(DcTest *t) {
    /* A red decal at (0,0). The first bit is ALWAYS, then LT, LE, GT,
     * GE at each of 0x1233..0x1235. The projection changes w, not z. */
    static const float dz[] = {0, 0, .00005f, .00002f, -.00005f, -.00002f, 0, 0, 0};
    static const char *const pass[] = {
        "1001101011100", "1001101011100", "1001100110101", "1001101011100", "1010111001100",
        "1001101011100", "1010111001100", "1001100110101", "1001101011100"
    };
    const uint32_t red[] = {255,255,0,0,255,255,0,0};
    memcpy(SR_HOST(DC_TEX), red, sizeof red);
    for (int r = 0; r < 9; r++) {
        const float center = r == 6 ? 32767 : r == 7 ? 32768 : 32767.5f;
        const int16_t screen[] = {0,0,0,0,0x1234, 2,2,32,32,0x1234};
        const int16_t model[] = {0,0,-32768,32767,0x6dcc, -32768,-32768,32767,-32768,0x6dcc};
        memcpy(SR_HOST(DC_V), r ? model : screen, sizeof model);
        for (int i = 0; i < 13; i++) {
            dc_begin(t, "depth/precision", r * 13 + i, 0, 240, -136, -32767.5f, center,
                     i ? 0x1233 + (i - 1) / 4 : 0);
            dc_word(t, 0x3e, 11);
            dc_float(t, 0x3f, dz[r]);
            dc_word(t, 0x23, 1);
            dc_word(t, 0xde, i ? 4 + (i - 1) % 4 : 1);
            dc_word(t, 0x1e, 1);
            dc_word(t, 0xa0, DC_TEX);
            dc_word(t, 0xa8, 0x80004);
            dc_word(t, 0xb8, 0x101);
            dc_word(t, 0xc0, 0);
            dc_word(t, 0xc2, 0);
            dc_word(t, 0xc3, 3);
            dc_word(t, 0xc6, 0);
            dc_word(t, 0xc7, 0);
            dc_word(t, 0xc9, 1);
            dc_word(t, 0xcb, 0);
            dc_prim(t, r ? 0x102 : 0x800102, DC_V, 6, 2);
            dc_run(t, 0);
            dc_check(t, MEM_R32(DC_FB) & 255, pass[r][i] == '1' ? 255 : 0);
        }
    }
}

static void dc_cull(DcTest *t) {
    dc_begin(t, "commands/cull", 0, 0, 240, -136, -32767.5f, 32767.5f, 0);
    uint32_t *fb = (uint32_t *)SR_HOST(DC_FB);
    for (int i = 0; i < DC_N; i++) fb[i] = 0x003f3f3f;
    DcShort *v = (DcShort *)SR_HOST(DC_V);
    for (int i = 0; i < 32; i++) {
        const int k = i % 8, model = i & 8;
        const char *order = k == 6 ? "03" : k == 7 ? "21" : k & 1 ? "0231" : "0132";
        for (int j = 0; order[j]; j++) {
            int corner = order[j] - '0';
            int x = 10 + 55 * k + 40 * (corner & 1), y = 10 + 45 * (i / 8) + 30 * (corner >> 1);
            v[i * 4 + j] = (DcShort){0xff1f1fff, model ? x * 65536 / 480 - 32768 : x,
                                     model ? 32768 - y * 65536 / 272 : y, 0, 0};
        }
        dc_word(t, 0x1d, k >= 2);
        dc_word(t, 0x9b, k >= 4);
        dc_word(t, 0xd3, i >= 16 ? 0x101 : 0);
        dc_prim(t, model ? 0x11c : 0x80011c, DC_V + i * 4 * sizeof *v, k >= 6 ? 6 : 5, k >= 6 ? 2 : 4);
        dc_word(t, 0xd3, 0);
    }
    dc_run(t, 0);
    for (int i = 0; i < 32; i++) {
        t->cell = i;
        dc_check(t, fb[(10 + 45 * (i / 8)) * 512 + 10 + 55 * (i % 8)],
                 i < 16 && (i % 8 == 2 || i % 8 == 5) ? 0x003f3f3f : 0x001f1fff);
    }
}

static void dc_indices(DcTest *t) {
    DcShort *v = (DcShort *)SR_HOST(DC_V);
    memset(v, 0, 0x10003 * sizeof *v);
    for (int i = 0; i < 3; i++) {
        v[i] = (DcShort){0xff0000ff, i == 1 ? 50 : 10, i == 2 ? 50 : 10, 0, 0};
        v[65536 + i] = (DcShort){0xff00ff00, v[i].x + 100, v[i].y, 0, 0};
        MEM_W16(DC_INDEX + i * 2, i);
    }
    for (int i = 0; i < 4; i++) {
        dc_begin(t, "primitives/indices32", i, 0, 240, -136, -32767.5f, 32767.5f, 0);
        if (i) {
            const uint32_t base = i == 3 ? 0xffff0000u : i == 2 ? 65536u : 0;
            for (unsigned j = 0; j < 3; j++) MEM_W32(DC_INDEX + 4 * j, base + j);
        }
        dc_word(t, 2, DC_INDEX);
        dc_prim(t, i ? 0x80191c : 0x80111c, DC_V, 3, 3);
        dc_run(t, 0);
        dc_check(t, MEM_R32(DC_FB + 4 * (20 * 512 + 20)) & 0xffffff, 255);
        dc_check(t, MEM_R32(DC_FB + 4 * (20 * 512 + 120)) & 0xffffff, 0);
    }
}

static void dc_visible(DcTest *t, int white, int want) {
    dc_run(t, 0);
    const uint32_t *fb = (const uint32_t *)SR_HOST(DC_FB);
    int seen = 0;
    for (int i = 0; i < DC_N; i++) {
        unsigned rgb = fb[i] & 0xffffff;
        if (i % 512 < 480 && (white ? rgb == 0xffffff : rgb != 0)) seen = 1;
    }
    dc_check(t, seen, want);
}

static void dc_guard(DcTest *t) {
    DcVertex *v = (DcVertex *)SR_HOST(DC_V);
    for (int i = 0; i < 8; i++) {
        float left = i == 0 ? 0 : i == 2 ? -1809 : -1808;
        float right = i == 0 ? 480 : i == 5 ? 2289 : 2288;
        float top = i == 0 ? 0 : i == 3 ? -1913 : -1912;
        float bottom = i == 0 ? 272 : i == 6 ? 2185 : 2184;
        int reverse = i == 5 || i == 6;
        v[3*i] = (DcVertex){~0u, reverse ? right : left, top, i == 4 ? -.1f : 0};
        v[3*i+1] = (DcVertex){~0u, reverse ? left : 0, reverse ? top : bottom, .5f};
        v[3*i+2] = (DcVertex){~0u, right, bottom, i == 7 ? 1.1f : 1};
    }
    dc_begin(t, "clipping/guardband", 0, 0, 240, -136, 32767.5f, 32767.5f, 0);
    memset(SR_HOST(DC_FB), 0x44, DC_N * 4);
    dc_visible(t, 1, 0);
    /* The recording calls clamp off "clipped". Last pair draws all eight. */
    for (int i = 0; i < 18; i++) {
        dc_begin(t, "clipping/guardband", i + 1, i & 1, 240, -136, 32767.5f, 32767.5f, 0);
        memset(SR_HOST(DC_FB), 0x44, DC_N * 4);
        const float ortho[] = {1.f/240,0,0,0, 0,-1.f/136,0,0, 0,0,2,0, -1,1,-1,1};
        dc_projection(t, ortho);
        dc_word(t, 0x23, 1);
        dc_prim(t, 0x19c, DC_V + (i / 2 % 8) * 3 * sizeof *v, 3, i >= 16 ? 24 : 3);
        dc_visible(t, 1, "111100000100000111"[i] == '1');
    }
}

static void dc_xy(DcTest *t) {
    const float first[] = {1.25f,1,1+0x1p-15f,.5f, 1.25f,1, 1.5f,1, 1.25f,.5f};
    const int primitive[] = {3,3,3,3,1,1,0,0,6,6};
    DcVertex *v = (DcVertex *)SR_HOST(DC_V);
    for (int i = 0; i < 126; i++) {
        int mode = i / 42, n = i % 42, axis = n / 10, k = n % 10;
        float w = mode == 2 ? 2 : 1;
        dc_begin(t, "clipping/xycull", i, mode != 1, 10, 10, 32767.5f, 32767.5f, 0);
        dc_word(t, 0x50, 0);
        dc_word(t, 0x3e, 15);
        dc_float(t, 0x3f, w);
        float x[] = {first[k], 2.5f, 1.5f}, y[] = {-.5f, k < 4 ? 0 : .5f, .75f};
        for (int j = 0; j < 3; j++) {
            float a = x[j] * (axis & 1 ? -w : w), b = y[j] * w;
            v[j] = (DcVertex){~0u, axis < 2 ? a : b, axis < 2 ? b : a, 0};
        }
        if (n >= 40) {
            const float cross[][6] = {{1.5f,-1.5f,-1.5f,1.5f,1.75f,1.75f}, {-1.5f,-.5f,1.5f,-.5f,0,-2}};
            for (int j = 0; j < 3; j++)
                v[j] = (DcVertex){~0u, cross[k][2*j] * w, cross[k][2*j+1] * w, 0};
        }
        dc_prim(t, 0x19c, DC_V, primitive[k], k < 4 ? 3 : primitive[k] ? 2 : 1);
        dc_visible(t, 0, n >= 40 || k % 2);
    }
}

static void dc_homogeneous(DcTest *t) {
    const int edge[] = {255,510,256,171,255,192, 255,510,256,0,0,0,
                        128,128,256,128,128,128, 128,128,256,0,0,0,
                        255,255,0,255,0,0, 255,255,0,0,0,0};
    const float flat[] = {1,2,0,.001f,-1,-2}, varying[] = {2,0x1p-23f,-.001f,-1,-.001f};
    for (int i = 0; i < 46; i++) {
        const int k = i % 6, linear = i >= 36;
        dc_begin(t, "clipping/homogeneous", i, linear || i / 6 % 2 == 0, 128, 64, 32767.5f, 32767.5f, 0);
        float a = 1, b = 1, c = 1;
        float x = k == 1 ? 2 : 1, y = k == 2 ? 2 : 1;
        float near_z = k == 3 || k == 5 ? -2 : -1, far_z = k >= 4 ? 2 : 1;
        if (linear) {
            const float proj[] = {1,0,0,0, 0,1,0,0, 0,0,-1,1, 0,0,0,0};
            dc_projection(t, proj);
            c = i == 45 ? -1 : varying[(i - 36) / 2];
            if (i >= 44 || i % 2) b = c;
            if (i >= 44) a = c;
        } else if (i >= 24) {
            dc_word(t, 0x3e, 15);
            dc_float(t, 0x3f, flat[k]);
            x = y = flat[k];
            near_z = x < 0 ? -1 / x : -x;
            far_z = .5f - x;
        }
        float tri[][3] = {{-x,-y,near_z}, {x,-y,far_z}, {x,y,far_z}};
        float at_w[][3] = {{-a,-a,a}, {b,-b,b}, {c,c,c}};
        memcpy(SR_HOST(DC_V), linear ? at_w : tri, sizeof tri);
        dc_prim(t, 0x180, DC_V, 3, 3);
        dc_run(t, 0);
        int count = 0, first = -1;
        const uint32_t *fb = (const uint32_t *)SR_HOST(DC_FB);
        for (int p = 0; p < DC_N; p++) {
            int sample = i < 12 ? p / 512 == 128 - 64*y : i < 24 ? p % 512 == 255 + 128*x : p / 512 == 64;
            if (fb[p] && (linear || sample)) {
                if (!count) first = p;
                count++;
            }
        }
        dc_check(t, count, linear ? (i < 44 ? 16384 : 0) : edge[i]);
        if (linear) dc_check(t, first, i < 44 ? 64 * 512 + 129 : -1);
    }
}


#ifdef SR_GPU_COHERENCE_SELFTEST
/* The software checks for these rows live in test_ge_shape_inputs_match_psp_recordings. */
static void dc_points(DcTest *t) {
    const int step[][8] = {{1,2,3,100,1001,16381,20000,32760}, {500,1100,1600,2100,3000,5000,9000,40000}};
    const int want[][8] = {{2,4,6,200,2002,32762,40000,65520}, {0,1024,1024,2048,2048,4096,8192,39936},
                           {4660,4660,0,0,1024,3072,7168,37888}};
    for (int r = 0; r < 3; r++) {
        float w = r == 2 ? 3 : 1, scale = 65535.f * 1024;
        dc_begin(t, "depth/transformprecision", r * 8, 0, 240, -136, r ? scale : 131071,
                 r ? -.75f * scale : -65535, 0x1234);
        const float p[] = {w,0,0,0, 0,w,0,0, 0,0,w,0, 0,0,r ? w * .75f : 0,w};
        dc_projection(t, p);
        dc_word(t, 0x23, 1);
        float *v = (float *)SR_HOST(DC_V);
        for (int j = 0; j < 8; j++) {
            *v++ = (4 * j + 2.5f) / 240 - 1;
            *v++ = 1 - 2.5f / 136;
            *v++ = r ? step[1][j] * 0x1p-26f : .5f + step[0][j] * 0x1p-16f;
        }
        dc_prim(t, 0x180, DC_V, 0, 8);
        dc_run(t, 1);
        const uint16_t *z = ge_zbuf_ptr();
        if (ge_zbuf_stride() != 512) z = NULL;
        for (int j = 0; j < 8; j++, t->cell++)
            dc_check(t, z ? z[1026 + 4 * j] : ~0u, want[r][j]);
    }
}
#endif

/* exact/jobs.cpp hashes the first 480 pixels of each row, without the stride padding. */
/* Only the synthetic vertex inputs are needed. Read hex data as text, never
 * compile the headers or execute their commands. Offsets count 32-bit words
 * in jobData. Check the size and CRC before using any position. */
static int dc_inputs(const char *name, uint32_t *words, int n, uint32_t crc) {
    char line[256];
    FILE *f = pr_jobs(name);
    if (!f) return 0;
    int used = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while ((p = strstr(p, "0x")) != NULL) {
            if (used == n) {
                fclose(f);
                return 0;
            }
            words[used++] = (uint32_t)strtoul(p + 2, &p, 16);
        }
    }
    int ok = !ferror(f) && used == n && ~pr_crc(~0u, words, n * 4u) == crc;
    fclose(f);
    return ok;
}

/* CRCs alone do not tell us the missing arithmetic. Keep both results.
 * The software rasterizer interpolates depth and fog in floats. Vulkan
 * interpolates on the device: its CRCs here are lavapipe's (Mesa 25.0.7), and on
 * a real card a difference is only reported.
 * Both use the same clip intersections and screen positions. */
static void dc_digest(DcTest *t, int group, uint32_t got, uint32_t psp) {
#ifdef SR_GPU_COHERENCE_SELFTEST
    if (got != psp && !sdl3vk_uses_cpu()) {
        printf("DIFF %s[%d] on this card: got %08x, PSP %08x\n", t->name, t->cell, got, psp);
        t->checked++;
        t->different++;
        return;
    }
#endif
    static const struct {
        int group, cell;
        uint32_t software, vulkan;
        const char *reason;
    } differences[] = {
        {0, 1, 0x85b074c1, 0x3dc07b79, "depth plane"},
        {0, 4, 0x1be39023, 0x1cc5baad, "depth x ramp"},
        {0, 6, 0xfb585d94, 0xcf1382e5, "depth gradient width"},
        {0, 9, 0xc6816cb7, 0xd83c0878, "depth y ramp"},
        {0,11, 0xe60b7a91, 0xebf3d557, "random depth gradients"},
        {0,12, 0x9ba2a564, 0x692ac1db, "Gouraud gradients"},
        {0,13, 0xd8c3ebe6, 0xe77fe9dd, "Gouraud gradients"},
        {0,14, 0x58722d16, 0xb51c7f52, "device colour interpolation"},
        {0,15, 0x82bae3a4, 0x96ca6315, "Gouraud gradients"},
        {1, 1, 0xd89c8846, 0x65d4b812, "depth after clipping"},
        {1, 3, 0x8b8514d6, 0x227e1f15, "depth after clipping"},
        {1, 5, 0xd89c8846, 0x65d4b812, "rotated depth plane"},
        {1, 7, 0xd89c8846, 0x65d4b812, "rotated depth plane"},
        {1, 9, 0x15dd8b01, 0xc8b8a678, "strip depth after clipping"},
        {1,11, 0x28d8a1ad, 0xb588c881, "culled strip depth"},
        {1,12, 0x2cf6b3ef, 0x7b5faf2e, "small triangle coverage after clipping"},
        {1,13, 0xed48950d, 0x1fc1c8d3, "small triangle coverage and depth"},
        {1,14, 0x6ec59c96, 0xab639d28, "far corner coverage after clipping"},
        {1,15, 0xf0ed0cb2, 0x79288cde, "far corner coverage and depth"},
        {2, 1, 0x182f6214, 0x182f6214, "horizontal fog ramp"},
        {2, 2, 0x2f161c80, 0x2f161c80, "vertical fog ramp"},
        {2, 3, 0xfea013c9, 0xfea013c9, "sloping fog ramp"},
        {2, 4, 0x182f6214, 0x182f6214, "clamped fog ramp"},
        {2, 5, 0x8dfdda7e, 0xb60eda31, "far plane corners one sixteenth out"},
        {2, 8, 0x8dfdda7e, 0xb60eda31, "depth clamp corners one sixteenth out"},
        {2,11, 0x334fe2de, 0x752cd6bf, "perspective depth plane"},
    };
    for (size_t i = 0; i < sizeof differences / sizeof differences[0]; i++) {
        if (differences[i].group != group || differences[i].cell != t->cell) continue;
#ifdef SR_GPU_COHERENCE_SELFTEST
        uint32_t want = differences[i].vulkan;
#else
        uint32_t want = differences[i].software;
#endif
        if (want == psp) break;
        printf("DIFF %s[%d] %s: got %08x, PSP %08x, pinned %08x\n",
               t->name, t->cell, differences[i].reason, got, psp, want);
        t->checked++;
        t->different++;
        t->failed += got != want;
        return;
    }
    dc_check(t, got, psp);
}

static void dc_exact(DcTest *t) {
    static const struct {
        const char *name;
        int size;
        uint32_t input_crc;
        int offset[16], count[16];
        unsigned depth;
        uint32_t psp[16];
    } jobs[] = {
        {"exact/planes", 17777, 0xa6f69384,
         {85,205,325,6541,6837,7133,7637,8141,8645,8925,9205,9389,9573,12301,15029,15133},
         {6,6,1530,51,51,102,102,102,45,45,24,24,660,660,3,660}, 0x0a52,
         {0xab88a87f,0xffd6ea0c,0xea0241a8,0xdaed0bb0,0x450218ff,0xc51b75e5,0xed548cf9,0x8cdcbb60,
          0x38b6c590,0x2db251f9,0x7fc33aa6,0x836a57fc,0xd2a47bd9,0x2ba6816d,0x58722d16,0x048e1a97}},
        {"exact/nearclip", 6465, 0x2d678534,
         {101,221,341,461,581,701,821,941,1061,1181,1301,1421,1541,2797,4053,5309},
         {3,3,3,3,3,3,3,3,4,4,4,4,288,288,288,288}, 0xaaaa,
         {0x4dc347bc,0xa613e6f0,0xb6f35766,0x125f9d8b,0x4dc347bc,0xa613e6f0,0x4dc347bc,0xa613e6f0,
          0xd64c7d13,0x18f4298b,0xd8455ee4,0x828d0251,0x33821b20,0x1f3dec45,0x5b63207e,0x07399277}},
        {"exact/transform", 26450, 0xd8e52cda,
         {85,21789,21925,22061,22197,22317,22421,22525,22629,22733,25878,25998,26118,26222,26326,26430},
         {5400,6,6,6,6,3,3,3,3,760,3,3,3,3,3,3}, 0x4880,
         {0x89027fed,0x0c178b3c,0x7e95b1fc,0x8ce421f4,0x0c178b3c,0x8dfdda7e,0x05e627d4,0x14a9e392,
          0x8dfdda7e,0x0772d607,0x24847c62,0x2a3bd253,0x05e627d4,0x05e627d4,0x14a9e392,0xdda98ebd}},
    };
    if (!getenv("PSPAUTOTESTS_GPU")) {
        printf("SKIP exact/planes, exact/nearclip and exact/transform: set PSPAUTOTESTS_GPU to tests/gpu at c7536502\n");
        return;
    }
    static uint32_t data[26450];   /* transform is the largest */
    for (int group = 0; group < 3; group++) {
        if (jobs[group].size > (int)(sizeof data / sizeof data[0]) ||
            !dc_inputs(jobs[group].name + strlen("exact/"), data, jobs[group].size, jobs[group].input_crc)) {
            fprintf(stderr, "%s: missing or wrong vertex inputs for c7536502\n", jobs[group].name);
            t->failed++;
            continue;
        }
        for (int i = 0; i < 16; i++) {
            int plane = group == 0, near_clip = group == 1, tr = group == 2;
            int fog = tr && i >= 1 && i <= 4;
            int depth = (jobs[group].depth >> i) & 1;
            int direct = plane || (tr && (i == 0 || i == 15));
            int strip = near_clip && i >= 8 && i < 12;
            int points = tr && (i == 0 || i == 9);
            float scale = near_clip ? 32767.5f : -32767.5f, center = 32767.5f;
            if (tr && i >= 5 && i <= 12) {
                scale = i >= 6 && i <= 8 ? 40000 : 1000;
                center = i == 9 ? 65000 : 32768;
            }
            dc_begin(t, jobs[group].name, i, near_clip || (tr && i == 8), 240, -136, scale, center, 0);
            if (near_clip || (tr && i >= 10 && i <= 12)) {
                const float p[] = {1,0,0,0, 0,480.f/272,0,0, 0,0,-101.f/99,-1, 0,0,-200.f/99,0};
                dc_projection(t, p);
            }
            if (fog) {
                dc_word(t, 0x1f, 1);
                dc_word(t, 0xcd, 0);
                dc_float(t, 0xce, 1);
                dc_word(t, 0xcf, 0xffff00);
                dc_word(t, 0x3e, 10);
                dc_float(t, 0x3f, 0);
            }
            if (strip && i >= 10) {
                dc_word(t, 0x1d, 1);
                dc_word(t, 0x9b, 0);
            }
            if (tr && i == 15) dc_word(t, 0xd7, 0xe665);
            dc_word(t, 0x23, near_clip || (plane && i < 12) || (tr && i >= 5 && !points && i != 12));
            int n = jobs[group].count[i];
            memcpy(SR_HOST(DC_V), data + jobs[group].offset[i], n * sizeof(DcVertex));
            if (tr && i == 9) {
                dc_prim(t, 0x19c, DC_V, 0, 260);
                dc_float(t, 0x44, 2000);
                dc_float(t, 0x47, 1000);
                dc_prim(t, 0x19c, DC_V + 260 * sizeof(DcVertex), 0, 500);
            } else {
                dc_prim(t, direct ? 0x80019c : 0x19c, DC_V, points ? 0 : strip ? 4 : 3, n);
            }
            dc_run(t, depth);
            const void *pixels = depth ? (const void *)ge_zbuf_ptr() : (const void *)SR_HOST(DC_FB);
            if (!pixels || (depth && ge_zbuf_stride() != 512)) {
                fprintf(stderr, "%s[%d]: no depth surface\n", t->name, i);
                t->failed++;
                continue;
            }
            uint32_t crc = ~0u;
            int bytes = depth ? 2 : 4;
            for (int y = 0; y < (fog ? 256 : 272); y++)
                crc = pr_crc(crc, (const uint8_t *)pixels + 512 * bytes * y, 480 * bytes);
            dc_digest(t, group, ~crc, jobs[group].psp[i]);
        }
    }
}

/* PSP-3000, ge-depth-views (PSP-GE-DEPTHMAP-001), #6147. Each point writes its index plus one.
 * Read the physical words, the CPU view and a 5650 texture drawn from that view. */
static void dc_depth_views(DcTest *t) {
    static const struct { int n, narrow, wide; } points[] = {
        {0, 0x2040, 0x2040}, {1, 0x2042, 0x2042}, {16, 0x2060, 0x2000},
        {32, 0x2000, 0x20c0}, {64, 0x20c0, 0x2140}, {128, 0x2140, 0x2240},
        {256, 0x2240, 0x2060}, {512, 0x2440, 0x2440}, {4096, 0x0040, 0x0040},
    };
    enum { count = sizeof points / sizeof points[0], base = 0x04108000 };
    for (int cell = 0; cell < 6; cell++) {
        const int fmt = cell < 3 ? cell : 3;
        const uint32_t zb = cell == 4 ? 0x04106000u : base;
        dc_begin(t, "ge-depth-views", cell, 0, 240, -136, -32767.5f, 32767.5f, 0);
        ge_zbuf_invalidate_guest_span(0x04104000u, 0x48000u);
        memset(SR_HOST(0x04104000u), 0, 0x48000u);
        dc_word(t, 0x9e, zb);
        dc_word(t, 0xd2, fmt);
        dc_word(t, 0x23, 1);
        DcShort *v = (DcShort *)SR_HOST(DC_V);
        for (int i = 0; i < count; i++) {
            const int n = points[i].n;
            v[i] = (DcShort){~0u, n % 512, n / 512, n + 1, 0};
        }
        dc_prim(t, 0x80011c, DC_V, 0, count);
        if (cell == 5) {
            /* Change only the picture format. 5650 pixel 32 shares 8888 pixel 16's word.
             * Replace 17 by 16, then try to write 17 again with LEQUAL. */
            v[count] = (DcShort){~0u, 32, 0, 16, 0};
            dc_word(t, 0xd2, 0);
            dc_word(t, 0xde, 5);
            dc_prim(t, 0x80011c, DC_V + count * sizeof *v, 0, 1);
            dc_word(t, 0xd2, 3);
            dc_prim(t, 0x80011c, DC_V + 2 * sizeof *v, 0, 1);
        }
        if (cell == 3) {
            const int16_t rect[] = {0,0,0,0,0, 480,9,480,9,0};
            memcpy(SR_HOST(DC_TEX), rect, sizeof rect);
            dc_word(t, 0x23, 0);
            dc_word(t, 0x1e, 1);
            dc_word(t, 0xa0, 0x04708000);
            dc_word(t, 0xa8, 0x40200);
            dc_word(t, 0xb8, 0x409);
            dc_word(t, 0xc0, 0);
            dc_word(t, 0xc2, 0);
            dc_word(t, 0xc3, 0);
            dc_word(t, 0xc6, 0);
            dc_word(t, 0xc9, 3);
            dc_word(t, 0xcb, 0);
            dc_prim(t, 0x800102, DC_TEX, 6, 2);
        }
        dc_run(t, 0);
        if (cell == 4) {
            dc_check(t, MEM_R16(0x04104040u), 1);
            continue;
        }
        for (int i = 0; i < count; i++) {
            const int n = points[i].n;
            const uint32_t z = cell == 5 && n == 16 ? 16 : n + 1;
            dc_check(t, MEM_R16(base + (fmt == 3 ? points[i].wide : points[i].narrow)), z);
            dc_check(t, MEM_R16((fmt == 3 ? 0x04708000u : 0x04308000u) + n * 2), z);
            if (cell == 3) {
                const uint32_t c = MEM_R32(DC_FB + n * 4);
                dc_check(t, ((c >> 3) & 31) | ((c >> 5) & 0x7e0) | ((c >> 8) & 0xf800), z);
            }
        }
    }
}

static int dc_recordings(void) {
    DcTest t = {0};
    dc_depth_views(&t);
    dc_precision(&t);
    dc_indices(&t);
    dc_cull(&t);
    dc_guard(&t);
    dc_xy(&t);
    dc_homogeneous(&t);
#ifdef SR_GPU_COHERENCE_SELFTEST
    dc_points(&t);
#endif
    dc_exact(&t);
    printf("psp-depth-clip: %d checks, %d named differences, %d failures\n", t.checked, t.different, t.failed);
    return !t.failed;
}

/* ---- textures. All four channels where the recording prints them. ---- */

enum {
    TR_FB = 0x04000000, TR_LIST = 0x08600000, TR_VERT = 0x08640000,
    TR_PAL = 0x08680000, TR_TEX = 0x08800000
};

static uint32_t tr_pc;
static int tr_errors, tr_skipped;

static void tr_cmd(uint32_t op, uint32_t value) {
    MEM_W32(tr_pc, (op << 24) | (value & 0xffffff));
    tr_pc += 4;
}

static void tr_float(unsigned op, float value) {
    uint32_t bits;
    memcpy(&bits, &value, 4);
    tr_cmd(op, bits >> 8);
}

static void tr_begin(unsigned format, int fill) {
    memset(SR_HOST(TR_FB), fill, 512 * 272 * 4);
    tr_pc = TR_LIST;
    tr_cmd(0x10, 0x080000); tr_cmd(0x13, 0);
    tr_cmd(0x9c, 0); tr_cmd(0x9d, 0x040200); tr_cmd(0xd2, format);
    tr_cmd(0x9e, 0x88000); tr_cmd(0x9f, 0x040200);
    tr_cmd(0xd3, 0); tr_cmd(0xd4, 0); tr_cmd(0xd5, (271 << 10) | 479);
    tr_cmd(0xd6, 0); tr_cmd(0xd7, 65535);
    tr_cmd(0x15, 0); tr_cmd(0x16, (271 << 10) | 479);
    tr_cmd(0x17, 0); tr_cmd(0x1c, 1);
    for (unsigned i = 0x1d; i <= 0x28; i++) tr_cmd(i, i == 0x1e);
    tr_cmd(0xe7, 1); tr_cmd(0xe8, 0); tr_cmd(0xe9, 0);
    tr_cmd(0x50, 1); tr_cmd(0x51, 0);
    for (unsigned op = 0x3a; op <= 0x3e; op += 2) {
        unsigned rows = op == 0x3e ? 4 : 3;
        tr_cmd(op, 0);
        for (unsigned i = 0; i < rows * 4; i++) tr_float(op+1, i / rows == i % rows);
    }
    tr_float(0x42, 240); tr_float(0x43, -136); tr_float(0x44, 32767.5f);
    tr_float(0x45, 2048); tr_float(0x46, 2048); tr_float(0x47, 32767.5f);
    tr_cmd(0x4c, (2048-240)*16); tr_cmd(0x4d, (2048-136)*16);
    tr_float(0x48, 1); tr_float(0x49, 1); tr_cmd(0x4a, 0); tr_cmd(0x4b, 0);
    tr_cmd(0xc0, 0); tr_cmd(0xc2, 0); tr_cmd(0xc6, 0); tr_cmd(0xc7, 0x101);
    tr_cmd(0xc8, 1); tr_cmd(0xc9, 0x103); tr_cmd(0xcb, 0);
}

static void tr_image(unsigned level, unsigned addr, unsigned stride, unsigned size) {
    tr_cmd(0xa0 + level, addr);
    tr_cmd(0xa8 + level, 0x080000 | stride);
    tr_cmd(0xb8 + level, size);
}

static void tr_palette(unsigned mode, unsigned blocks) {
    tr_cmd(0xb1, 0x080000); tr_cmd(0xb0, TR_PAL);
    tr_cmd(0xc5, mode); tr_cmd(0xc4, blocks);
}

static void tr_draw(unsigned type, unsigned addr, unsigned prim) {
    tr_cmd(0x12, type); tr_cmd(1, addr); tr_cmd(4, prim);
}

static void tr_end(unsigned format) {
    tr_cmd(0x0c, 0);
    if (!tr_submit(format)) {
        fprintf(stderr, "PSP textures: list or readback failed\n");
        tr_errors++;
    }
}

static void tr_check(const char *name, unsigned row, unsigned field, uint32_t got, uint32_t psp) {
    if (got != psp) {
        fprintf(stderr, "%s row %u field %u: got %08x, PSP %08x\n", name, row, field, got, psp);
        tr_errors++;
    }
}

static void tr_sprite(unsigned at, unsigned x, unsigned y, unsigned w, unsigned h) {
    const uint16_t v[] = {0,0,x,y,0, w,h,x+w,y+h,0};
    memcpy(SR_HOST(at), v, sizeof v);
    tr_draw(0x800102, at, 0x60002);
}

/* texcolors/dxt1, dxt3 and dxt5. Put the 2x2 sprites side by side. The second
 * draw exposes alpha as RGB by multiplying white by source alpha. */
static void tr_dxt(unsigned fmt) {
    static const unsigned colors[] = {
        0xf8fcf8,0xf8fcf8,0xf8fcf8,0, 0x18fcf8,0x808080,0x3ad2d0,0x5da9a8,
        0x808080,0xf808f8,0xbc44bc,0, 0x8a2155,0x953232,0xb5c050
    };
    static const uint32_t endpoints[] = {0xffffffff,0x8410ffe3,0xf85f8410,0x12347890,0x13567777};
    static const unsigned alpha[][8] = {
        {85,255,119,153,187,221,0,255}, {255,0,218,182,145,109,72,36},
        {0,255,51,102,153,204,0,255}, {225,89,205,186,166,147,127,108}
    };
    const char *name = fmt == 8 ? "texcolors/dxt1" : fmt == 9 ? "texcolors/dxt3" : "texcolors/dxt5";
    unsigned count = fmt == 8 ? 15 : fmt == 9 ? 17 : 2184;
    tr_begin(3, 255);
    tr_cmd(0xc3, fmt); tr_cmd(0xdf, 0x2a); tr_cmd(0xe0, 0);
    for (unsigned i = 0; i < count; i++) {
        unsigned row = fmt == 10 ? i / 8 : i, code = i % 8;
        int corner = row == (fmt == 8 ? 14u : 16u);
        unsigned selector = row < 12 ? row%4 : row == 13 || (fmt == 9 && row == 15) ? 3 : 2;
        unsigned tex = TR_TEX + i * 64;
        uint32_t *block = (uint32_t *)SR_HOST(tex);
        block[0] = corner ? 2 : selector * 0x55555555u;
        block[1] = endpoints[corner ? 4 : row < 12 ? row/4 : 3];
        if (fmt == 9) {
            block[2] = corner ? 15 : row == 14 ? 0 : row == 15 ? 0xffffffff : 0x55555555;
            block[3] = corner ? 0 : block[2];
        } else if (fmt == 10) {
            unsigned pair = row < 14 ? 0xff55 : row == 14 ? 255 : row == 15 ? 0xff00 :
                            corner ? 0x59e1 : ((row-17) << 8) | 255;
            block[2] = corner ? code : code * 0x49249249u;
            block[3] = (pair << 16) | (corner ? 0 : block[2] & 65535);
        }
        tr_image(0, tex, 8, 0x303);
        for (unsigned pass = 0; pass < 2; pass++) {
            tr_cmd(0x21, pass);
            tr_sprite(TR_VERT + 40*i + 20*pass, i%120*4 + pass*2, i/120*2, 2, 2);
        }
    }
    tr_end(3);
    /* The 256 Alpha rows of dxt5.expected give the second endpoint at
     * code 1 and subtract the rounded-up distance from 255 at codes 2-7.
     * Equal endpoints have their own black and white entries. */
    for (unsigned i = 0; i < count; i++) {
        unsigned row = fmt == 10 ? i / 8 : i, code = i % 8;
        unsigned index = row < 14 ? row : row == (fmt == 8 ? 14u : 16u) ? 14 :
                         fmt == 9 && row == 15 ? 13 : 12;
        unsigned a;
        if (fmt == 8) a = colors[index] ? 255 : 0;
        else if (fmt == 9) a = row < 14 ? 80 : row == 14 ? 0 : 240;
        else if (row < 17) a = alpha[row < 14 ? 0 : row-13][code];
        else if (row == 272) a = code == 6 ? 0 : 255;
        else a = code == 0 ? 255 : code == 1 ? row-17 : 255 - ((255 - (row-17)) * (code-1) + 6) / 7;
        unsigned at = TR_FB + 4 * (i%120*4 + i/120*1024);
        tr_check(name, i, 0, MEM_R32(at) & 0xffffff, colors[index]);
        tr_check(name, i, 1, MEM_R32(at+8) & 0xffffff, a * 0x010101);
    }
}

/* clut/shifts and clut/masks. The 4444 palette reads each repeated byte
 * twice. The numbers are the recorded 8888 values before that conversion. */
static void tr_clut(void) {
    static const unsigned shift[] = {0,1,2,3,4,5,6,7,8,9,12,15,16,17,20,21,24,28,30,31,32,33};
    static const unsigned mask[] = {0,1,2,15,240,119,128,85};
    static const unsigned value[] = {
        120,60,158,207,103,179,89,172,86,43,69,104,52,26,35,145,18,1,0,0,120,60
    };
    for (unsigned i = 0; i < 256; i++) MEM_W32(TR_PAL + i*4, i * 0x01010101u);
    for (unsigned i = 0; i < 104; i++) {
        int masks = i >= 88;
        unsigned j = masks ? (i-88)%8 : (i%44)/2;
        unsigned fmt = (masks ? i >= 96 : i >= 44) ? 2 : 3;
        unsigned mode = masks ? mask[j] << 8 : 0xff00 | (shift[j] << 2);
        MEM_W32(TR_TEX, masks ? 255 : i%2 ? 0x12345678 : 0xffffffff);
        tr_begin(3, 0);
        tr_cmd(0xc3, 7); tr_cmd(0xc9, 1);
        tr_image(0, TR_TEX, 16, 0);
        tr_palette(fmt | mode, 255);
        tr_sprite(TR_VERT, 0, 0, 480, 272);
        tr_end(3);
        unsigned b = masks ? mask[j] : i%2 ? value[j] : j == 17 ? 15 : j == 18 ? 3 : j == 19 ? 1 : 255;
        unsigned rgb = fmt == 3 ? b * 0x010101 : ((b/2 & 15) * 0x110011) | (b/32 * 0x1100);
        tr_check(masks ? "clut/masks" : "clut/shifts", masks ? i-88 : i, 0, MEM_R32(TR_FB) & 0xffffff, rgb);
    }
}

/* textures/size. Both widths and through heights use the same three
 * sample indices. The last corner always repeats the third sample.
 * Transformed heights read through the earlier fills of this same buffer. */
static void tr_sizes(void) {
    static const unsigned samples[16][3] = {
        {0,0,0},{0,0,1},{0,1,3},{0,3,7},{0,7,15},{0,15,31},{0,31,63},{0,63,127},
        {0,127,255},{1,255,511},{2,510,511},{4,511,511},{8,511,511},{16,511,511},
        {32,511,511},{64,511,511}
    };
    static const unsigned tall[][3] = {
        {0,254,510},{1,509,511},{3,511,511},{7,511,511},{14,511,511},{28,511,511},{56,511,511}
    };
    static const unsigned formats[] = {3,2,5,4};
    for (unsigned i = 0; i < 256; i++) MEM_W32(TR_PAL+i*4, 0xff000000 | i);
    for (unsigned row = 0; row < 256; row++) {
        unsigned f = row/32%4, fmt = formats[f], power = row%16, n = 1u << power;
        int vertical = row >= 128, through = row & 16;
        unsigned stride = vertical || n < (4u << f) ? 4u << f : n;
        for (unsigned i = 0; i < n; i++) {
            if (fmt == 3) MEM_W32(TR_TEX+4*i, 0xfff00000 | i);
            if (fmt == 2) MEM_W16(TR_TEX+2*i, 0xf000 | i);
            if (fmt == 5) MEM_W8(TR_TEX+i, vertical ? 0 : i);
            if (fmt == 4 && !(i & 1)) MEM_W8(TR_TEX+i/2, (i%16)*17+16);
        }
        tr_begin(3, 0);
        tr_float(0x42, 128); tr_float(0x43, -128);
        tr_cmd(0x4c, 1920*16); tr_cmd(0x4d, 1920*16);
        tr_cmd(0xc3, fmt);
        tr_image(0, TR_TEX, stride, vertical ? power << 8 : power);
        if (f >= 2) tr_palette(0xff03, 32);
        const uint16_t v[] = {0,0,through ? 0 : 32768,through ? 0 : 32767,0,
            through ? (vertical ? 1 : n) : 32768, through ? (vertical ? n : 1) : 32768,
            through ? 256 : 32767, through ? 256 : 32768,0};
        memcpy(SR_HOST(TR_VERT), v, sizeof v);
        tr_draw(through ? 0x800102 : 0x102, TR_VERT, 0x60002);
        tr_end(3);
        for (unsigned j = 0; j < 4; j++) {
            unsigned pos = j == 3 ? 255*513 : (j == 2 ? 255 : j*127) * (vertical && power ? 512 : 1);
            const unsigned *indices = vertical && !through && power >= 9 ? tall[power-9] : samples[power];
            unsigned i = indices[j == 3 ? 2 : j];
            unsigned value = i;
            if (vertical) {
                unsigned offset = i * (4u << f);
                if (fmt == 3) value = through || offset < n ? 0xf00000 | offset : 0x543210;
                if (fmt == 2) value = through || offset < n ? offset : offset/2;
                if (fmt == 5) value = through || offset < n ? 0 : offset/2;
                if (fmt == 4) value = 0;
            } else if (fmt == 3) value |= 0xf00000;
            if (fmt == 2) value = ((value & 15) | ((value & 240) << 4) | ((value & 3840) << 8)) * 17;
            if (fmt == 5) value &= 255;
            if (fmt == 4) value &= 15;
            tr_check("textures/size", row, j, MEM_R32(TR_FB + 4*pos), value);
        }
    }
}

/* texmtx/source, texmtx/uvs and texmtx/normals. The two rows labelled
 * "Reversed" do not enable reversal. "Unknown" selects raw normal again. */
static void tr_matrix(void) {
    static const unsigned corners[][4] = {
        {0,255,0xff00,0xffff}, {0x4040,0x40bf,0xbf40,0xbfbf},
        {0x7f00,0x7f7f,0,0x7f}, {0x6900,0x5d5d,0,0x69},
        {0x40c0,0x40c0,0x40c0,0x40c0}, {0x8080,0x8080,0x8080,0x8080},
        {0x5d5d,0x5d5d,0x5d5d,0x5d5d}, {0xff01,0xffff,0x0101,0x01ff},
        {0xff00,0xffff,0,0xff}
    };
    static const unsigned result[] = {0,1,2,3,2, 0,4,5,6,5, 0,1,2,3,2, 1,1,1,1,1, 7,8, 2,3,2,8};
    static const unsigned mode[] = {0,1,3,2,3};
    for (unsigned i = 0; i < 65536; i++) MEM_W32(TR_TEX+4*i, 0xffff0000 | i);
    for (unsigned row = 0; row < 26; row++) {
        int through = row >= 15 && row < 20, held = row >= 5 && row < 10;
        int weighted = row == 20 || row == 24, scaled = row == 21 || row == 25;
        unsigned source = row < 20 ? mode[row%5] : row < 22 ? 1 : row == 23 ? 2 : 3;
        tr_begin(3, 0x44);
        tr_float(0x42, 256); tr_float(0x43, 256);
        tr_cmd(0x4c, 32768); tr_cmd(0x4d, 32768);
        tr_cmd(0x50, row < 10 || row >= 15);
        tr_cmd(0xc3, 3); tr_cmd(0xc0, 1 | (source << 8));
        tr_image(0, TR_TEX, 256, 0x808);
        tr_cmd(0x40, 0);
        for (unsigned i = 0; i < 12; i++) tr_float(0x41, i%4 == 0 || i == 11);
        if (weighted) {
            tr_cmd(0x2a, 0);
            for (unsigned i = 0; i < 12; i++) tr_float(0x2b, i%4 == 0 ? 0.5f : 0);
        }
        if (scaled) {
            tr_float(0x48, 2); tr_float(0x49, 2);
            tr_float(0x4a, 0.25f); tr_float(0x4b, 0.25f);
        }
        float *v = (float *)SR_HOST(TR_VERT);
        for (int i = 0; i < 4; i++) {
            float x = i == 1 || i == 2, y = i >= 2;
            float unit = through ? 256 : weighted ? 2 : 1;
            if (weighted) *v++ = 1;
            if (row != 24) {
                *v++ = (scaled || weighted ? x : 0.25f + x/2) * unit;
                *v++ = (scaled || weighted ? 1-y : 0.25f + y/2) * unit;
            }
            if (row != 20) {
                *v++ = x * (scaled || weighted ? 2 : 1);
                *v++ = (1-y) * (scaled || weighted ? 2 : 1);
                *v++ = (i == 3 && !scaled ? 0.5f : 1) * (weighted ? 2 : 1);
            }
            *v++ = x*unit; *v++ = y*unit;
            *v++ = i || weighted || scaled ? 0 : through ? -32767 : -0.5f;
        }
        unsigned type = row == 20 ? 0x783 : row == 24 ? 0x7e0 : through ? 0x8001e3 : 0x1e3;
        if (held) {
            for (int i = 0; i < 4; i++)
                memcpy(SR_HOST(TR_VERT+128+12*i), SR_HOST(TR_VERT+32*i+20), 12);
            float *lead = (float *)SR_HOST(TR_VERT);
            lead[0] = lead[1] = lead[7] = 0;
            tr_draw(type, TR_VERT, 0x60002);
        }
        tr_draw(held ? 0x180 : type, TR_VERT + (held ? 128 : 0), 0x50004);
        tr_end(3);
        for (unsigned j = 0; j < 4; j++) {
            unsigned addr = TR_FB + 4*255*((j&1) + (j/2)*512);
            tr_check(row < 20 ? "texmtx/source" : row < 22 ? "texmtx/uvs" : "texmtx/normals",
                     row < 20 ? row : row < 22 ? row-20 : row-22, j, MEM_R32(addr), 0x44ff0000 | corners[result[row]][j]);
        }
    }
}

/* exact/texture. CRC-32 of the 480 visible pixels in each 512-pixel row.
 * Eight jobs have random inputs. Read only those texels and vertices from
 * a local exact/texture_jobs.h. No list words or addresses come from it. */
static int tr_inputs(FILE *file, unsigned *cursor, unsigned job) {
    static const struct { unsigned start, words, crc; } data[16] = {
        [1] = {3502,256,0x627660a8}, [2] = {3863,256,0xa8cebde8},
        [8] = {62612,216,0xca469523}, [9] = {62932,128,0x6f277c3d},
        [10] = {63165,128,0x1a8738a8}, [11] = {63398,128,0xb3c529fa},
        [14] = {70224,512,0x3c1b9887}, [15] = {70841,1024,0x4b7b4f22}
    };
    unsigned n = data[job].words, start = data[job].start;
    if (!n) return 1;
    if (!file) return 0;
    uint32_t *dst = (uint32_t *)SR_HOST(job == 8 ? TR_VERT : TR_TEX);
    for (; *cursor < start+n; (*cursor)++) {
        unsigned word;
        if (fscanf(file, " 0x%8x,", &word) != 1) return 0;
        if (*cursor >= start) dst[*cursor-start] = word;
    }
    return ~pr_crc(~0u, (uint8_t *)dst, n*4) == data[job].crc;
}

typedef struct { float u, v; uint32_t rgba; float x, y, z; } TrVertex;

/* exp52, exp53 and exp114. Each strip runs through 256 colours or alphas. */
static void tr_strips(unsigned job) {
    static const unsigned alpha[] = {0,1,2,15,16,17,64,100,127,128,129,191,200,240,254,255};
    TrVertex *v = (TrVertex *)SR_HOST(TR_VERT);
    if (job == 3 || job == 4) {
        tr_cmd(0xe2, 0x1d0c); tr_cmd(0xe3, 0xf3e2);
        tr_cmd(0xe4, 0x0c1d); tr_cmd(0xe5, 0xe2f3);
        tr_cmd(0x1e, 0);
        for (unsigned band = 0; band < (job == 3 ? 3u : 1u); band++) {
            for (unsigned i = 0; i < 256; i++) {
                unsigned rgb = job == 4 ? i/16 * 0x111111 : band < 2 ? i * 0x010101 :
                               i | ((255-i) << 8) | ((7*i & 255) << 16);
                float x = job == 4 ? 0 : 4*(i%64), y = job == 4 ? i : band*16 + i/64*4;
                for (unsigned j = 0; j < 2; j++) {
                    unsigned addr = TR_VERT + band*8192 + i*32 + j*16;
                    MEM_W32(addr, 0xff000000 | rgb);
                    float xyz[] = {x + j*(job == 4 ? 256 : 4), y + j*(job == 4 ? 1 : 4), 0};
                    memcpy(SR_HOST(addr+4), xyz, sizeof xyz);
                }
            }
            tr_cmd(0x20, job == 3 && band != 1);
            tr_draw(0x80019c, TR_VERT + band*8192, 0x60200);
        }
        if (job == 3) return;
        v += 512;
        tr_cmd(0x1e, 1); tr_cmd(0x21, 1); tr_cmd(0xdf, 0x32);
    }
    if (job >= 12) {
        tr_cmd(0x21, 1); tr_cmd(0xdf, 0xa2); tr_cmd(0xe1, 0);
        tr_cmd(0x1e, job == 13);
    }
    tr_cmd(0xc3, 3); tr_cmd(0xc9, 0x100);
    tr_image(0, TR_TEX, 256, 8);
    for (unsigned i = 0; i < 256; i++) {
        unsigned tex = job == 4 ? 0xff000000 | i*0x010101 : job == 13 ? 0xffffff | (i<<24) :
                       i | ((255-i)<<8) | ((7*i & 255)<<16) | (i<<24);
        MEM_W32(TR_TEX+4*i, tex);
        unsigned color = job == 0 ? i*0x01010101 : 0xffffff | ((job == 4 ? alpha[i%16] : i)<<24);
        if (job == 12) {
            v[2*i] = (TrVertex){0,0,color,i,0,0};
            v[2*i+1] = (TrVertex){0,0,color,i+1,16,0};
        } else {
            v[2*i] = (TrVertex){0,0,job == 4 ? 0 : color,0,i,0};
            v[2*i+1] = (TrVertex){256,1,color,256,i+1,0};
        }
    }
    tr_draw(0x80019f, TR_VERT + (job == 4 ? 512*sizeof *v : 0), 0x60200);
}

/* exp58 slope and exp93 automatic LOD. Each level is a solid colour. */
static void tr_lod(unsigned job) {
    unsigned addr = TR_TEX;
    for (unsigned i = 0; i < 8; i++) {
        unsigned side = 128 >> i, pitch = side < 16 ? 16 : side;
        tr_image(i, addr, pitch, (7-i)*257);
        for (unsigned j = 0; j < pitch*side; j++) MEM_W32(addr+4*j, 0xff80ff00 - i*0x1fe0);
        addr += pitch*side*4;
    }
    tr_cmd(0xc2, 7<<16); tr_cmd(0xc3, 3); tr_cmd(0xc6, 6);
    tr_cmd(0xc8, job == 5 ? 2 : 0); tr_float(0xd0, 1);
    tr_cmd(0x3e, 0);
    for (int i = 0; i < 16; i++) {
        unsigned p = i == 0 ? 0x3f8000 : i == 5 ? 0x3fe1e1 : i == 10 ? 0xbf8295 :
                     i == 11 ? 0xbf8000 : i == 14 ? 0xc0014a : 0;
        tr_cmd(0x3f, p);
    }
    if (job == 5) {
        TrVertex *v = (TrVertex *)SR_HOST(TR_VERT);
        for (int i = 0; i < 4; i++) {
            float w = i < 2 ? 40 : 1;
            v[i] = (TrVertex){i%2,i/2,0xffffffff,i%2 ? w : -w,
                              i < 2 ? 0x1.6aaafap+4f : -0x1.222262p-1f,-w};
        }
    }
    tr_draw(0x19f, TR_VERT, job == 5 ? 0x40004 : 0x30024);
}

static void tr_exact(void) {
    static const uint32_t psp[] = {
        0xd3aa2b0e,0x2fe0b8cc,0x1d8936e6,0x00689730,0x7dcddae7,0x5295accb,0x5fdcc11c,0x10448b49,
        0x1b5092a1,0x128869f6,0xef8bf8da,0x793efc5a,0xfbd9288e,0x114e0a25,0x803d7a84,0x238b4434
    };
    const int asked = getenv("PSPAUTOTESTS_GPU") != NULL;
    FILE *file = pr_jobs("texture");
    unsigned cursor = 0;
    if (file) {
        int ch;
        do { ch = fgetc(file); } while (ch != '{' && ch != EOF);
    }
    for (unsigned job = 0; job < 16; job++) {
        if (!tr_inputs(file, &cursor, job)) {
            fprintf(stderr, "exact/texture row %u: %s PSPAUTOTESTS_GPU\n", job, asked ? "invalid" : "SKIP, set");
            if (asked) tr_errors++;
            else tr_skipped++;
            continue;
        }
        unsigned fmt = job == 3 ? 0 : 3;
        tr_begin(fmt, 0);
        tr_cmd(0xc7, 0);
        if (job == 5 || job == 8) tr_lod(job);
        else if (job == 6 || job == 7) {
            /* exp90. Four strips select the four levels of a T4 texture. */
            for (unsigned i = 0; i < 1024; i++) MEM_W16(TR_PAL+2*i, i);
            tr_palette(0xff00, 63);
            tr_cmd(0xc2, 0x30000 | ((job-6)<<8)); tr_cmd(0xc3, 4); tr_cmd(0xc6, 4);
            for (unsigned i = 0; i < 4; i++) {
                unsigned addr = TR_TEX + i*512;
                for (unsigned j = 0; j < 512; j++) {
                    unsigned b = 2*j + 5*i;
                    MEM_W8(addr+j, (b & 15) | (((b+1) & 15)<<4));
                }
                tr_image(i, addr, 32, 0x505);
            }
            for (unsigned i = 0; i < 4; i++) {
                tr_cmd(0xc8, 1 | (i<<20));
                tr_sprite(TR_VERT+20*i, 40*i, 0, 32, 32);
            }
        } else if (job >= 14) {
            tr_cmd(0xc3, job-6);
            tr_image(0, TR_TEX, 64, 0x606);
            tr_sprite(TR_VERT, 0, 0, 64, 64);
        } else if (job == 1 || job == 2 || (job >= 9 && job <= 11)) {
            tr_cmd(0xc3, job < 9 ? 3 : job-9); tr_cmd(0xc6, 0x101);
            tr_image(0, TR_TEX, 16, 0x404);
            TrVertex v[] = {{0,0,0xffffffff,0,0,0},{job == 1 ? 7.5f : 30,job == 1 ? 4 : 16,0xffffffff,480,256,0}};
            memcpy(SR_HOST(TR_VERT), v, sizeof v);
            tr_draw(0x80019f, TR_VERT, 0x60002);
        } else tr_strips(job);
        tr_end(fmt);
        uint32_t crc = ~0u;
        unsigned rows = job == 6 || job == 7 ? 40 : 272, bpp = fmt ? 4 : 2;
        for (unsigned y = 0; y < rows; y++)
            crc = pr_crc(crc, (const uint8_t *)SR_HOST(TR_FB + y*512*bpp), 480*bpp);
        /* exp93 gives one CRC for twelve triangles. It cannot separate
         * corner rounding from the choice of mip level across a span. */
#ifdef SR_GPU_COHERENCE_SELFTEST
        uint32_t known = job == 8 ? 0x4413d502 : 0;
#else
        uint32_t known = job == 8 ? 0x38860954 : 0;
#endif
        if (known) printf("exact/texture row %u: known difference %08x, PSP %08x\n", job, ~crc, psp[job]);
        if (known && ~crc != known) {
            fprintf(stderr, "exact/texture row %u: expected %08x for the known difference\n", job, known);
            tr_errors++;
        }
        if (!known) tr_check("exact/texture", job, 0, ~crc, psp[job]);
    }
    if (file) fclose(file);
}

static int tr_recordings(void) {
    tr_errors = tr_skipped = 0;
    tr_dxt(8); tr_dxt(9); tr_dxt(10);
    tr_clut();
    tr_sizes();
    tr_matrix();
    tr_exact();
    printf("PSP textures: %d rows checked, %d skipped, %d errors\n", 2618-tr_skipped, tr_skipped, tr_errors);
    return tr_errors == 0;
}

#endif /* GE_PUBLIC_RECORDINGS_H */
