/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026-2027 the Nakagawa Recomp authors */
/*
 * contact_gpu_selftest.inc - contact shadows (contact_gpu.inc, #6388) on a synthetic scene: a room of a
 * floor and two walls with a box on the floor, seen through a real projection matrix, and over it what a
 * game draws over a scene. Included by ge_gpu.c; run by gpu-coherence-selftest with `--contact on|off`.
 */
#define CTT_BASE 0x04160000u
#define CTT_OTHER 0x04100000u               /* a second target, 5551 */
#define CTT_ZBA 0x00080000u
#define CTT_LIST 0x08100000u
#define CTT_VTX 0x08110000u
#define CTT_W 480
#define CTT_H 272

enum {
    CTT_FLOOR = 1, CTT_BACK = 2, CTT_SIDE = 4, CTT_BOX = 8, CTT_ROOM = 15,
    CTT_SMOKE = 16, CTT_GLASS = 32, CTT_TEXT = 64, CTT_BLEND = 128, CTT_NO_CLEAR = 256, CTT_ORTHO = 512,
    CTT_TWO_CAMERAS = 1024, CTT_PREMULTIPLIED = 2048, CTT_LATE = 4096, CTT_SMALL_CLEAR = 8192, CTT_FAR = 16384,
    CTT_REVERSED = 32768, CTT_ADDED = 65536, CTT_MANY = 131072, CTT_MESH = 262144, CTT_NEAR_PLANE = 524288
};
#define CTT_ALL (CTT_ROOM | CTT_SMOKE | CTT_TEXT | CTT_GLASS)
#define CTT_C_FLOOR 0xFF90A0B0u
#define CTT_C_BACK 0xFFC0B8A8u
#define CTT_C_SIDE 0xFFB0C0B0u
#define CTT_C_BOX 0xFF6070D0u
#define CTT_C_TEXT 0xFF30E0F0u
#define CTT_C_SMOKE 0x80F0F0F0u
#define CTT_C_CLEAR 0xFF402010u

static const char *s_ctt_pictures;          /* --contact-pictures: a folder for them */
void gegpu_selftest_contact_pictures(const char *folder) { s_ctt_pictures = folder; }

static TnlpList s_ctt_list;
static uint32_t s_ctt_nv;

static void ctt_w(uint32_t cmd, uint32_t v) { TNLP_W(&s_ctt_list, cmd, v); }

static void ctt_prim(uint32_t type, const ThroughFloatVtx *v, uint32_t n) {
    const uint32_t at = CTT_VTX + s_ctt_nv * (uint32_t)sizeof *v;
    memcpy(SR_HOST(at), v, n * sizeof *v);
    s_ctt_nv += n;
    ctt_w(0x10, (at >> 8) & 0x000F0000u);
    ctt_w(0x01, at & 0x00FFFFFFu);
    ctt_w(0x04, (type << 16) | n);
}

/* A quad of four corners, in order around it. */
static void ctt_quad(uint32_t c, const float p[4][3]) {
    static const int order[6] = { 0, 1, 2, 0, 2, 3 };
    ThroughFloatVtx v[6];
    for (int i = 0; i < 6; i++) v[i] = (ThroughFloatVtx){ c, p[order[i]][0], p[order[i]][1], p[order[i]][2] };
    ctt_prim(3u, v, 6u);
}

static void ctt_through(int on) { ctt_w(0x12, (on ? 1u << 23 : 0u) | (7u << 2) | (3u << 7)); }

static void ctt_rect(uint32_t c, float x0, float y0, float x1, float y1, float z) {
    const ThroughFloatVtx v[2] = { { c, x0, y0, z }, { c, x1, y1, z } };
    ctt_through(1);
    ctt_prim(6u, v, 2u);
    ctt_through(0);
}

/* clip = projection * view. The view looks down and to the side, so no surface faces the camera. */
static void ctt_camera(uint32_t what, int second) {
    static const float ident43[12] = { 1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0 };
    const float zn = what & CTT_NEAR_PLANE ? 0.02f : 0.5f, zf = 400.0f, f = second ? 1.2f : 1.7320508f;
    float proj[16] = { 0 }, view[12];
    proj[0] = f * 272.0f / 480.0f;
    proj[5] = f;
    if (what & CTT_ORTHO) {
        proj[0] = 0.1f; proj[5] = 0.18f; proj[10] = -2.0f / (zf - zn); proj[14] = -(zf + zn) / (zf - zn); proj[15] = 1.0f;
    } else {
        proj[10] = (zf + zn) / (zn - zf); proj[11] = -1.0f; proj[14] = 2.0f * zf * zn / (zn - zf);
    }
    const float cx = cosf(0.42f), sx = sinf(0.42f), cy = cosf(0.5f), sy = sinf(0.5f);
    const float r[3][3] = { { cy, 0, sy }, { sx * sy, cx, -sx * cy }, { -cx * sy, sx, cx * cy } };
    const float far_off = what & CTT_FAR ? -60.0f : 0.0f;
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) view[3 * k + i] = r[i][k];
    view[9] = 0.6f; view[10] = 0.2f; view[11] = -8.5f + far_off;
    tnlp_matrix(&s_ctt_list, 0x3A, ident43, 12);
    if (what & CTT_PREMULTIPLIED) {          /* the view in the projection matrix, as some games send it */
        float m[16];
        for (int c = 0; c < 4; c++)
            for (int k = 0; k < 4; k++) {
                const float v3[4] = { view[3 * c], view[3 * c + 1], view[3 * c + 2], c == 3 ? 1.0f : 0.0f };
                m[4 * c + k] = proj[k] * v3[0] + proj[4 + k] * v3[1] + proj[8 + k] * v3[2] + proj[12 + k] * v3[3];
            }
        tnlp_matrix(&s_ctt_list, 0x3C, ident43, 12);
        tnlp_matrix(&s_ctt_list, 0x3E, m, 16);
    } else {
        tnlp_matrix(&s_ctt_list, 0x3C, view, 12);
        tnlp_matrix(&s_ctt_list, 0x3E, proj, 16);
    }
    ctt_w(0x42, tnlp_f24(240.0f)); ctt_w(0x43, tnlp_f24(-136.0f));
    ctt_w(0x44, tnlp_f24(what & CTT_REVERSED ? 32767.5f : -32767.5f));
    ctt_w(0x45, tnlp_f24(2048.0f)); ctt_w(0x46, tnlp_f24(2048.0f)); ctt_w(0x47, tnlp_f24(32767.5f));
    ctt_w(0x4C, (2048u - 240u) << 4); ctt_w(0x4D, (2048u - 136u) << 4);
}

static void ctt_blend(uint32_t mode, uint32_t fixa, uint32_t fixb) {
    ctt_w(0x21, mode != 0u);
    ctt_w(0xDF, mode);
    ctt_w(0xE0, fixa);
    ctt_w(0xE1, fixb);
}

static void ctt_box(uint32_t c, float x, float z, float w, float h) {
    const float y = -2.0f, x1 = x + w, y1 = y + h, z1 = z + w;
    const float top[4][3] = { { x, y1, z }, { x1, y1, z }, { x1, y1, z1 }, { x, y1, z1 } };
    const float front[4][3] = { { x, y, z1 }, { x1, y, z1 }, { x1, y1, z1 }, { x, y1, z1 } };
    const float right[4][3] = { { x1, y, z }, { x1, y, z1 }, { x1, y1, z1 }, { x1, y1, z } };
    const float left[4][3] = { { x, y, z }, { x, y, z1 }, { x, y1, z1 }, { x, y1, z } };
    ctt_quad(c, top); ctt_quad(c, front); ctt_quad(c - 0x00101010u, right); ctt_quad(c - 0x00101010u, left);
}

static void ctt_begin(uint32_t what, uint32_t fb, uint32_t fmt) {
    s_ctt_list = (TnlpList){ (uint32_t *)SR_HOST(CTT_LIST), 0 };
    s_ctt_nv = 0;
    ctt_w(0x10, 0);
    ctt_w(0x9C, fb & 0x00FFFFFFu);
    ctt_w(0x9D, 512u | ((fb & 0xFF000000u) >> 8));
    ctt_w(0x9E, CTT_ZBA);
    ctt_w(0x9F, 512u | (0x04000000u >> 8));
    ctt_w(0xD2, fmt);
    ctt_w(0xD3, 0);
    for (uint32_t cmd = 0x17; cmd <= 0x28; cmd++) ctt_w(cmd, 0);
    ctt_w(0x1C, 1);
    ctt_w(0x15, 0); ctt_w(0x16, (271u << 10) | 479u);
    ctt_w(0xD4, 0); ctt_w(0xD5, (271u << 10) | 479u);
    ctt_w(0xD6, 0); ctt_w(0xD7, 0xFFFF);
    ctt_w(0x50, 1); ctt_w(0xE8, 0); ctt_w(0xE9, 0); ctt_w(0xE7, 0);
    ctt_camera(what, 0);
}

static void ctt_clear(uint32_t what) {
    const float far_z = what & CTT_REVERSED ? 65535.0f : 0.0f;
    ctt_w(0xD3, 1u | (7u << 8));
    if (what & CTT_SMALL_CLEAR) ctt_rect(CTT_C_CLEAR, 0.0f, 0.0f, 300.0f, 272.0f, far_z);
    else for (int x = 0; x < CTT_W; x += 64)   /* the strips a game clears with */
        ctt_rect(CTT_C_CLEAR, (float)x, 0.0f, (float)(x + 64 < CTT_W ? x + 64 : CTT_W), 272.0f, far_z);
    ctt_w(0xD3, 0);
}

static void ctt_depth(uint32_t what, int test, int write) {
    ctt_w(0x23, (uint32_t)test);
    ctt_w(0xDE, what & CTT_REVERSED ? 5u : 7u);   /* LEQUAL, GEQUAL */
    ctt_w(0xE7, write ? 0u : 1u);
}

/* A flat floor of many quads whose corners lie anywhere on it, each snapped to the PSP's grid on its own. */
static void ctt_mesh(uint32_t c, float s, float y) {
    enum { N = 14 };
    static float at[N + 1][N + 1][2];
    s_tnlp_seed = 6388u;
    for (int i = 0; i <= N; i++)
        for (int k = 0; k <= N; k++) {
            const float step = 2.0f * s / N, in = i && k && i < N && k < N ? 0.35f * step : 0.0f;
            at[i][k][0] = -s + step * (float)i + tnlp_rand(-in, in);
            at[i][k][1] = -s + step * (float)k + tnlp_rand(-in, in);
        }
    for (int i = 0; i < N; i++)
        for (int k = 0; k < N; k++) {
            const float *a = at[i][k], *b = at[i + 1][k], *d = at[i + 1][k + 1], *e = at[i][k + 1];
            const float q[4][3] = { { a[0], y, a[1] }, { b[0], y, b[1] }, { d[0], y, d[1] }, { e[0], y, e[1] } };
            ctt_quad(c, q);
        }
}

static void ctt_room(uint32_t what) {
    const float s = 4.0f, y0 = -2.0f, y1 = 2.5f;
    const float floor_q[4][3] = { { -s, y0, -s }, { s, y0, -s }, { s, y0, s }, { -s, y0, s } };
    const float back[4][3] = { { -s, y0, -s }, { s, y0, -s }, { s, y1, -s }, { -s, y1, -s } };
    const float side[4][3] = { { s, y0, -s }, { s, y0, s }, { s, y1, s }, { s, y1, -s } };
    if (what & CTT_MESH) ctt_mesh(CTT_C_FLOOR, s, y0);
    else if (what & CTT_FLOOR) ctt_quad(CTT_C_FLOOR, floor_q);
    if (what & CTT_BACK) ctt_quad(CTT_C_BACK, back);
    if (what & CTT_SIDE) ctt_quad(CTT_C_SIDE, side);
    if (what & CTT_BOX) ctt_box(CTT_C_BOX, -1.4f, -1.2f, 1.5f, 1.3f);
}

/* Draws the parts `what` names, in a game's order, and leaves the target ready to read. */
static int ctt_scene_to(uint32_t what, uint32_t fb, uint32_t fmt) {
    ctt_begin(what, fb, fmt);
    if (!(what & CTT_NO_CLEAR)) ctt_clear(what);
    ctt_depth(what, 1, 1);
    if (what & CTT_BLEND) ctt_blend(0x32, 0, 0);      /* source alpha, one less it: on for opaque draws too */
    ctt_room(what);
    if (what & CTT_MANY)                              /* a shadow under each box, between the boxes */
        for (int i = 0; i < 8; i++) {
            const float x = -3.6f + 0.9f * (float)i, z = 1.5f, y = -1.99f;
            const float q[4][3] = { { x, y, z }, { x + 0.7f, y, z }, { x + 0.7f, y, z + 0.7f }, { x, y, z + 0.7f } };
            ctt_depth(what, 1, 0); ctt_blend(0x32, 0, 0);
            ctt_quad(0x60000000u, q);
            ctt_depth(what, 1, 1); ctt_blend(0, 0, 0);
            ctt_box(CTT_C_BOX, x + 0.1f, z + 0.1f, 0.4f, 0.5f);
        }
    if (what & CTT_LATE) {                            /* a last box, and smoke over the middle of its foot */
        const float q[4][3] = { { 1.3f, -1.99f, 1.9f }, { 2.1f, -1.99f, 1.9f }, { 2.1f, -1.2f, 1.9f }, { 1.3f, -1.2f, 1.9f } };
        ctt_box(0xFF40C040u, 0.9f, 0.0f, 1.6f, 1.0f);
        ctt_depth(what, 1, 0); ctt_blend(0x32, 0, 0);
        ctt_quad(CTT_C_SMOKE, q);
        ctt_depth(what, 1, 1); ctt_blend(0, 0, 0);
    }
    if (what & CTT_TWO_CAMERAS) {                     /* a model of its own camera, no clear between */
        ctt_camera(what, 1);
        ctt_box(0xFF40C040u, 1.2f, 0.4f, 1.6f, 1.2f);
        ctt_camera(what, 0);
    }
    if (what & CTT_GLASS) {                           /* see-through, and it writes depth */
        const float q[4][3] = { { -3.5f, -2.0f, 1.0f }, { 1.5f, -2.0f, 1.0f }, { 1.5f, 0.5f, 1.0f }, { -3.5f, 0.5f, 1.0f } };
        ctt_blend(0x32, 0, 0);
        ctt_quad(0x50FFC080u, q);
        ctt_blend(0, 0, 0);
    }
    if (what & (CTT_SMOKE | CTT_ADDED)) {             /* across the corner of the floor and the back wall */
        const float q[4][3] = { { -2.5f, -1.6f, -2.5f }, { 3.5f, -1.6f, -2.5f }, { 3.5f, 0.6f, -2.5f }, { -2.5f, 0.6f, -2.5f } };
        ctt_depth(what, 1, 0);
        if (what & CTT_SMOKE) ctt_blend(0x32, 0, 0);
        else ctt_blend(0xAA, 0xFFFFFFu, 0xFFFFFFu);
        ctt_quad(what & CTT_SMOKE ? CTT_C_SMOKE : 0xFF202020u, q);
        ctt_blend(0, 0, 0);
        ctt_depth(what, 1, 1);
    }
    if (what & CTT_TEXT) {                            /* five letters' worth of strokes across a corner */
        ctt_depth(what, 0, 0);
        for (int i = 0; i < 5; i++) {
            const float x = 200.0f + 14.0f * (float)i;
            ctt_rect(CTT_C_TEXT, x, 90.0f, x + 3.0f, 110.0f, 0.0f);
            ctt_rect(CTT_C_TEXT, x, 98.0f, x + 10.0f, 101.0f, 0.0f);
        }
    }
    ctt_w(0x0F, 0);
    ctt_w(0x0C, 0);
    const unsigned long long fallback0 = s_replay_stats.fallback_prims;
    ge_set_gpu_hooks(&k_hooks);
    ge_run_list(CTT_LIST, 0);
    if (!submit_pending() || s_replay_stats.fallback_prims != fallback0) {
        fprintf(stderr, "gpu coherence selftest [contact]: the scene 0x%x did not draw on the GPU\n", what);
        return 0;
    }
    return 1;
}

static int ctt_scene(uint32_t what) { return ctt_scene_to(what, CTT_BASE, 3u); }

/* Reads the picture the presenter would show: the target, its host twin, or the twin's average. */
static int ctt_read(uint32_t *out) {
    Target *t = s_cur;
    const VkImageLayout rest = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (!t || !contact_finish(t)) return 0;
    if (!s_twin) return coherence_read_device(t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout, rest, 4u, out);
    if (s_ssaa <= 1) return coherence_read_device(t->timg, VK_IMAGE_ASPECT_COLOR_BIT, &t->tlayout, rest, 4u, out);
    return target_prepare_present(t) && t->tshow &&
           coherence_read_device(t->rimg, VK_IMAGE_ASPECT_COLOR_BIT, &t->rlayout, rest, 4u, out);
}

static void ctt_reset(void) {
    coherence_reset_targets();
    coherence_reset_depths();
    contact_drop();
    contact_frame();
    memset(SR_HOST(CTT_BASE), 0, (size_t)512u * FB_H * 4u);
    sr_gpu_vram_dirty(CTT_BASE, 512u * FB_H * 4u);
    memset(s_ge, 0, sizeof *s_ge);
}

/* The scene with the part off and on. */
static int ctt_pair(uint32_t what, uint32_t *off, uint32_t *on) {
    const int asked = s_contact;
    for (int pass = 0; pass < 2; pass++) {
        ctt_reset();
        s_contact = pass ? asked : 0;
        const int ok = ctt_scene(what) && ctt_read(pass ? on : off);
        s_contact = asked;
        if (!ok) return 0;
    }
    return 1;
}

static void ctt_picture(const char *name, const uint32_t *px) {
    if (!s_ctt_pictures) return;
    const uint32_t w = (uint32_t)(CTT_W * s_scale), h = (uint32_t)(CTT_H * s_scale);
    uint32_t *out = (uint32_t *)malloc((size_t)w * h * 4u);
    uint8_t *png = NULL;
    size_t len = 0;
    char path[1024];
    if (!out) return;
    for (uint32_t y = 0; y < h; y++)
        for (uint32_t x = 0; x < w; x++) out[y * w + x] = px[y * SCL_W + x] | 0xFF000000u;
    snprintf(path, sizeof path, "%s/%s-%dx%s.png", s_ctt_pictures, name, s_scale, s_depth32 ? "-depth32" : "");
    FILE *f = sr_png_encode_rgba(out, w, h, &png, &len) ? fopen(path, "wb") : NULL;
    if (f) { fwrite(png, 1, len, f); fclose(f); }
    free(png);
    free(out);
}

/* What the pass did to a picture: pixels darker, pixels brighter, pixels whose alpha changed, and the
 * deepest light left, in 1/255, by the green channel. */
typedef struct { uint32_t darker, brighter, alpha; int deepest; } CttDiff;

static CttDiff ctt_diff(const uint32_t *off, const uint32_t *on, int x0, int y0, int x1, int y1) {
    CttDiff d = { 0, 0, 0, 255 };
    for (int y = y0 * s_scale; y < y1 * s_scale; y++)
        for (int x = x0 * s_scale; x < x1 * s_scale; x++) {
            const uint32_t a = off[(uint32_t)y * SCL_W + (uint32_t)x], b = on[(uint32_t)y * SCL_W + (uint32_t)x];
            int down = 0, up = 0;
            for (int c = 0; c < 24; c += 8) {
                const int p = (int)(a >> c & 255u), q = (int)(b >> c & 255u);
                if (q < p) down = 1;
                if (q > p) up = 1;
            }
            d.darker += (uint32_t)down;
            d.brighter += (uint32_t)up;
            d.alpha += (a ^ b) >> 24 != 0u;
            const int p = (int)(a >> 8 & 255u), q = (int)(b >> 8 & 255u);
            if (p && q * 255 / p < d.deepest) d.deepest = q * 255 / p;
        }
    return d;
}

static uint32_t *s_ctt_px[4];               /* device pictures: the part off and on, and two more */
static const char *s_ctt_step;

static int ctt_fail(const char *what) {
    fprintf(stderr, "gpu coherence selftest [contact]: %s at %dx: %s\n", s_ctt_step, s_scale, what);
    return 0;
}

/* The scene with the part off and on, and what that changed. */
static int ctt_compare(const char *step, uint32_t what, CttDiff *d) {
    char name[64];
    s_ctt_step = step;
    memset(&s_ct_stats, 0, sizeof s_ct_stats);
    if (!ctt_pair(what, s_ctt_px[0], s_ctt_px[1])) return ctt_fail("the scene could not be drawn");
    *d = ctt_diff(s_ctt_px[0], s_ctt_px[1], 0, 0, CTT_W, CTT_H);
    snprintf(name, sizeof name, "%s-off", step); ctt_picture(name, s_ctt_px[0]);
    snprintf(name, sizeof name, "%s-on", step); ctt_picture(name, s_ctt_px[1]);
    if (d->brighter || d->alpha) return ctt_fail("a pixel became brighter, or its alpha changed");
    return 1;
}

static int ctt_same(const char *step, uint32_t what) {
    CttDiff d;
    if (!ctt_compare(step, what, &d)) return 0;
    if (!d.darker) return 1;
    fprintf(stderr, "gpu coherence selftest [contact]: %s at %dx: %u pixels changed, the deepest to %d of 255\n",
            step, s_scale, d.darker, d.deepest);
    return 0;
}

static uint32_t ctt_px(const uint32_t *px, int x, int y) {
    return px[(uint32_t)(y * s_scale + s_scale / 2) * SCL_W + (uint32_t)(x * s_scale + s_scale / 2)];
}

/* The light left at a guest pixel of the last pair, of 255. */
static int ctt_light(int x, int y) {
    return (int)(ctt_px(s_ctt_px[1], x, y) >> 8 & 255u) * 255 / (int)(ctt_px(s_ctt_px[0], x, y) >> 8 & 255u);
}

/* Whether the draw covers the whole of picture pixel i: an averaged one at its edge is part bare. */
static int ctt_covers(uint32_t i) {
    static const int beside[] = { -1, 1, -FB_W * MAX_SCALE, FB_W * MAX_SCALE };
    if (s_ctt_px[0][i] == s_ctt_px[2][i]) return 0;
    for (int k = 0; s_ssaa > 1 && k < 4; k++) {
        const int j = (int)i + (k < 2 ? beside[k] : beside[k] / MAX_SCALE * s_scale);
        if (j < 0 || j >= (int)(SCL_W * SCL_H) || s_ctt_px[0][j] == s_ctt_px[2][j]) return 0;
    }
    return 1;
}

/* Every pixel a see-through draw covers is that draw over the shaded surfaces: `over` and `under` are the
 * scene with and without it, both shaded; `plain` and `bare` the same, both not. `a`: its alpha, or 255 for
 * one that only adds. */
static int ctt_blends(uint32_t with, uint32_t without, uint32_t color, int a) {
    uint32_t *bare = s_ctt_px[2], *under = s_ctt_px[3], covered = 0, shaded = 0;
    if (!ctt_pair(without, bare, under) || !ctt_pair(with, s_ctt_px[0], s_ctt_px[1]))
        return ctt_fail("the scene could not be drawn");
    for (uint32_t i = 0; i < SCL_W * SCL_H; i++) {
        if (!ctt_covers(i)) continue;
        covered++;
        shaded += under[i] != bare[i];
        for (int c = 0; c < 24; c += 8) {
            const int src = (int)(color >> c & 255u), dst = (int)(under[i] >> c & 255u);
            const int want = a == 255 ? (src + dst > 255 ? 255 : src + dst) : (src * a + dst * (255 - a)) / 255;
            if (abs((int)(s_ctt_px[1][i] >> c & 255u) - want) > 2) {
                fprintf(stderr, "gpu coherence selftest [contact]: %s at %dx: pixel (%u,%u) is 0x%08x over 0x%08x\n",
                        s_ctt_step, s_scale, i % SCL_W, i / SCL_W, s_ctt_px[1][i], under[i]);
                return 0;
            }
        }
    }
    return covered && shaded ? 1 : ctt_fail("the draw covers no darkened pixel, so it shows nothing");
}

/* The corner gets darker, flat surfaces do not, at the current scale. */
static int ctt_check_corner(void) {
    CttDiff d;
    if (!ctt_compare("room", CTT_ROOM, &d)) return 0;
    /* The foot of the back wall, of the side wall and of the box; then the middles of the three surfaces. */
    const int foot = ctt_light(190, 143), side = ctt_light(370, 178), box = ctt_light(228, 189);
    if (foot > 215 || side > 225 || box > 215 || d.deepest < 255 * 35 / 100 - 2) {
        fprintf(stderr, "gpu coherence selftest [contact]: room at %dx: the light left is %d, %d and %d of 255 in the "
                "corners, %d at the darkest\n", s_scale, foot, side, box, d.deepest);
        return 0;
    }
    if (ctt_light(180, 90) != 255 || ctt_light(360, 120) != 255 || ctt_light(230, 230) != 255)
        return ctt_fail("the middle of a wall or of the floor changed");
    return ctt_same("floor", CTT_FLOOR) && ctt_same("back wall", CTT_BACK) && ctt_same("side wall", CTT_SIDE) &&
           ctt_same("mesh", CTT_MESH) && ctt_same("far mesh", CTT_MESH | CTT_FAR) &&
           ctt_same("near-plane mesh", CTT_MESH | CTT_NEAR_PLANE);
}

/* Text, and see-through draws of each kind. */
static int ctt_check_over(void) {
    CttDiff d;
    if (!ctt_compare("text", CTT_ROOM | CTT_TEXT, &d)) return 0;
    uint32_t text = 0;
    for (uint32_t i = 0; i < SCL_W * SCL_H; i++) {
        if (((s_ctt_px[0][i] ^ CTT_C_TEXT) & 0xFFFFFFu) != 0u) continue;
        text++;
        if (s_ctt_px[1][i] != s_ctt_px[0][i]) return ctt_fail("a pixel of the text changed");
    }
    if (!text || !d.darker) return ctt_fail("no text, or nothing darkened beside it");
    s_ctt_step = "smoke";
    if (!ctt_blends(CTT_ROOM | CTT_SMOKE, CTT_ROOM, CTT_C_SMOKE, 128)) return 0;
    s_ctt_step = "added light";
    if (!ctt_blends(CTT_ROOM | CTT_ADDED, CTT_ROOM, 0xFF202020u, 255)) return 0;
    s_ctt_step = "glass";
    if (!ctt_blends(CTT_ROOM | CTT_GLASS, CTT_ROOM, 0x50FFC080u, 0x50)) return 0;
    return ctt_same("smoke before a wall", CTT_BACK | CTT_SMOKE) && ctt_same("glass before a wall", CTT_BACK | CTT_GLASS) &&
           ctt_same("light before a wall", CTT_BACK | CTT_ADDED) && ctt_compare("all", CTT_ALL, &d);
}

/* The last pair is shaded as the kept one (pictures 2, off, and 3, on), where both drew the same surface, but
 * for `spared` pixels. */
static int ctt_as_kept(uint32_t spared) {
    uint32_t other = 0;
    for (uint32_t i = 0; i < SCL_W * SCL_H; i++) {
        int most = 0;
        for (int c = 0; s_ctt_px[0][i] == s_ctt_px[2][i] && c < 24; c += 8) {
            const int off = abs((int)(s_ctt_px[1][i] >> c & 255u) - (int)(s_ctt_px[3][i] >> c & 255u));
            if (off > most) most = off;
        }
        other += most > 6;
    }
    if (other <= spared) return 1;
    fprintf(stderr, "gpu coherence selftest [contact]: %s at %dx: %u pixels are shaded otherwise\n", s_ctt_step, s_scale, other);
    return 0;
}

static int ctt_check_cameras(void) {
    CttDiff d;
    if (!ctt_same("no perspective", CTT_ROOM | CTT_ORTHO)) return 0;
    if (!s_ct_stats.no_camera || s_ct_stats.shades) return ctt_fail("draws without a perspective were not counted, or a pass ran");
    if (!ctt_compare("two cameras", CTT_ROOM | CTT_TWO_CAMERAS, &d)) return 0;
    if (s_ct_stats.shades != 2u) return ctt_fail("the two cameras did not get a pass each");
    /* One camera however the game sends it, and whichever way its depth runs. The same point rounds to another
     * depth step then, which a few pixels at an edge may show. */
    const uint32_t spared = SCL_W * SCL_H / 2000u;
    if (!ctt_compare("room", CTT_ROOM, &d)) return 0;
    for (int i = 0; i < 2; i++) memcpy(s_ctt_px[2 + i], s_ctt_px[i], (size_t)SCL_W * SCL_H * 4u);
    if (!ctt_compare("one matrix", CTT_ROOM | CTT_PREMULTIPLIED, &d)) return 0;
    if (!ctt_as_kept(spared)) return ctt_fail("the view in the projection matrix gives another picture");
    if (!ctt_compare("reversed depth", CTT_ROOM | CTT_REVERSED, &d)) return 0;
    if (!ctt_as_kept(spared)) return ctt_fail("the other depth direction gives another picture");
    return ctt_compare("far", CTT_ROOM | CTT_FAR, &d) && ctt_compare("near-plane", CTT_ROOM | CTT_NEAR_PLANE, &d);
}

static uint32_t ctt_over(uint32_t src, uint32_t dst) {
    const uint32_t a = src >> 24;
    uint32_t out = 0;
    for (int c = 0; c < 24; c += 8) out |= (((src >> c & 255u) * a + (dst >> c & 255u) * (255u - a)) / 255u) << c;
    return out;
}

static int ctt_close_color(uint32_t a, uint32_t b) {
    for (int c = 0; c < 24; c += 8)
        if (abs((int)(a >> c & 255u) - (int)(b >> c & 255u)) > 2) return 0;
    return 1;
}

/* A wall that joins a corner darkened before it: two passes leave what one pass over the whole scene does. */
static int ctt_check_twice(void) {
    CttDiff d;
    const int asked = s_contact;
    for (int pass = 0; pass < 2; pass++) {
        ctt_reset();
        memset(&s_ct_stats, 0, sizeof s_ct_stats);
        s_contact = pass ? asked : 0;
        const int ok = ctt_scene(CTT_FLOOR | CTT_BACK | CTT_TEXT) && ctt_scene(CTT_SIDE | CTT_NO_CLEAR) &&
                       ctt_read(s_ctt_px[2 + pass]);
        s_contact = asked;
        if (!ok) return ctt_fail("the scene could not be drawn");
    }
    const unsigned long long passes = s_ct_stats.shades;
    if (!ctt_compare("a wall added", CTT_FLOOR | CTT_BACK | CTT_SIDE | CTT_TEXT, &d)) return 0;
    if (passes != 2u || s_ct_stats.shades != 1u) return ctt_fail("not two passes against one");
    return ctt_as_kept(0u) || ctt_fail("the darkened corner was not darkened by what is new alone");
}

/* A scene that goes back and forth more often than it has passes. */
static int ctt_check_many(void) {
    CttDiff d;
    if (!ctt_compare("many", CTT_ROOM | CTT_MANY, &d)) return 0;
    if (s_ct_stats.shades != CONTACT_SHADES || !s_ct_stats.notes || s_ct_stats.cut_short)
        return ctt_fail("the passes were not spent, or the rest not noted");
    /* The smoke over the last box covers surfaces that were only noted: it must not darken with them. */
    if (!ctt_pair(CTT_FLOOR | CTT_MANY | CTT_LATE, s_ctt_px[0], s_ctt_px[1])) return ctt_fail("the scene could not be drawn");
    ctt_picture("late-off", s_ctt_px[0]); ctt_picture("late-on", s_ctt_px[1]);
    d = ctt_diff(s_ctt_px[0], s_ctt_px[1], 0, 0, CTT_W, CTT_H);
    if (d.brighter || d.alpha) return ctt_fail("a pixel became brighter");
    uint32_t smoke = 0, foot = 0;
    for (uint32_t i = 0; i < SCL_W * SCL_H; i++) {
        const uint32_t a = s_ctt_px[0][i] & 0xFFFFFFu, b = s_ctt_px[1][i] & 0xFFFFFFu;
        const int over_floor = ctt_close_color(a, ctt_over(CTT_C_SMOKE, CTT_C_FLOOR)), green = a == 0x30B030u || a == 0x40C040u;
        if (over_floor || ctt_close_color(a, ctt_over(CTT_C_SMOKE, 0xFF40C040u))) {
            smoke++;
            if (a != b) return ctt_fail("smoke over a surface that was only noted became darker");
        }
        foot += green && a != b;
    }
    return smoke && foot ? 1 : ctt_fail("no smoke, or the last box was not shaded beside it");
}

/* No scene, and a scene whose depth is not what was drawn. */
static int ctt_check_depth(void) {
    if (!ctt_same("no clear", CTT_ROOM | CTT_NO_CLEAR)) return 0;
    if (!s_ct_stats.no_scene || s_ct_stats.shades) return ctt_fail("a pass ran without a scene");
    if (!ctt_same("small clear", CTT_ROOM | CTT_SMALL_CLEAR)) return 0;
    for (int cell = 0; cell < 3; cell++) {
        s_ctt_step = cell == 0 ? "depth written by the CPU" : cell == 1 ? "no depth image" : "no depth buffer";
        memset(&s_ct_stats, 0, sizeof s_ct_stats);
        ctt_reset();
        if (!ctt_scene(CTT_ROOM) || !s_ct.open || !s_ct.cam) return ctt_fail("the scene is not waiting for its pass");
        Target *t = s_cur;
        DepthEnt *d = t->dep;
        const VkImage img = d->img;
        if (cell == 0) {
            uint16_t *z = (uint16_t *)SR_HOST(0x04000000u | CTT_ZBA);
            for (uint32_t i = 0; i < 512u * 272u; i++) z[i] = (uint16_t)(i * 40503u >> 3);
            sr_gpu_vram_dirty(0x04000000u | CTT_ZBA, 512u * 272u * 2u);
        } else if (cell == 1) d->img = VK_NULL_HANDLE;
        else t->dep = NULL;
        const int ok = contact_finish(t);
        t->dep = d;
        d->img = img;
        if (!ok || s_ct_stats.shades || !s_ct_stats.depth_lost || s_ct.open) return ctt_fail("the scene was not given up");
        if (!ctt_read(s_ctt_px[1])) return ctt_fail("no picture");
    }
    return 1;
}

static int ctt_check_hooks(void) {
    CttDiff d;
    s_ctt_step = "another target";
    ctt_reset();
    memset(&s_ct_stats, 0, sizeof s_ct_stats);
    if (!ctt_scene(CTT_ROOM) || s_ct_stats.shades) return ctt_fail("shaded before anything needed it");
    if (!ctt_scene_to(CTT_FLOOR | CTT_NO_CLEAR, CTT_OTHER, 1u) || s_ct_stats.shades != 1u)
        return ctt_fail("the scene was left for another target without its pass");
    /* Cleared, then another target, then the scene. */
    s_ctt_step = "a clear of its own";
    ctt_reset();
    if (!ctt_scene(0u) || !ctt_scene_to(CTT_TEXT | CTT_NO_CLEAR, CTT_OTHER, 1u) ||
        !ctt_scene(CTT_ROOM | CTT_NO_CLEAR) || !s_ct.open || s_ct.t != s_cur)
        return ctt_fail("the scene was lost");
    if (!ctt_scene_to(CTT_FLOOR | CTT_NO_CLEAR, CTT_OTHER, 1u) || !ctt_scene(CTT_FLOOR | CTT_NO_CLEAR) || s_ct.open)
        return ctt_fail("another target wrote the scene's depth, and the scene goes on");
    /* Ray traced light that comes on in the middle of a scene, and a whole scene beside it. */
    s_ctt_step = "ray traced light";
    ctt_reset();
    memset(&s_ct_stats, 0, sizeof s_ct_stats);
    const int begun = ctt_scene(CTT_ROOM) && s_ct.open;
    gegpu_note_ray_light(1);
    const int drawn = begun && ctt_scene(CTT_TEXT | CTT_NO_CLEAR) && contact_finish(s_cur);
    unsigned long long ran = s_ct_stats.shades;
    const int same = ctt_same("ray traced light", CTT_ROOM | CTT_TEXT);
    const unsigned long long stood_back = s_ct_stats.ray_light;
    ran += s_ct_stats.shades;
    gegpu_note_ray_light(0);
    if (!drawn) return ctt_fail("no scene for it to come on in");
    if (!same) return 0;
    if (!stood_back || ran) return ctt_fail("a pass ran beside ray traced light");
    return ctt_compare("after ray traced light", CTT_ROOM, &d) && (d.darker || ctt_fail("nothing was shaded"));
}

/* What the guest can read: the shaded frame, or with a host twin the same bytes as with the part off. */
static int ctt_check_guest(void) {
    const GeGpuFbDescriptor desc = { .addr = CTT_BASE, .format = 3, .stride = 512u, .width = 480, .height = 272 };
    const int asked = s_contact;
    s_ctt_step = "guest memory";
    for (int pass = 0; pass < 2; pass++) {
        ctt_reset();
        s_contact = pass ? asked : 0;
        const int ok = ctt_scene(CTT_ALL) && contact_finish(s_cur) && gegpu_sync_guest_fb(&desc) == GEGPU_SYNC_OK;
        s_contact = asked;
        if (!ok) return ctt_fail("no frame");
        memcpy(s_ctt_px[pass], SR_HOST(CTT_BASE), 512u * 272u * 4u);
    }
    const int same = !memcmp(s_ctt_px[0], s_ctt_px[1], 512u * 272u * 4u);
    return same == (s_twin != 0) ? 1 : ctt_fail(s_twin ? "a host twin's shading reached it" : "the shaded frame did not");
}

/* contact_camera and contact_camera_same, which need no GPU. */
static int ctt_check_matrix(void) {
    s_ctt_step = "matrix";
    const float zn = 0.5f, zf = 400.0f;
    float m[16] = { 0 };
    ContactCamera c, e;
    m[0] = 1.2f; m[5] = 2.0f; m[10] = (zf + zn) / (zn - zf); m[11] = -1.0f; m[14] = 2.0f * zf * zn / (zn - zf);
    if (!contact_camera(m, 240.0f, -136.0f, -32767.5f, 32767.5f, &c)) return ctt_fail("a perspective was refused");
    if (fabsf(c.near_w - zn) > 0.001f || fabsf(c.far_w - zf) > 2.0f || fabsf(c.focal_x - 288.0f) > 0.01f ||
        fabsf(c.focal_y - 272.0f) > 0.01f || fabsf(c.infinity + c.range / zn - 65535.0f) > 1.0f ||
        fabsf(c.infinity + c.range / zf) > 1.0f) {
        fprintf(stderr, "gpu coherence selftest [contact]: near %g, far %g, focal %g x %g, infinity %g, range %g\n",
                (double)c.near_w, (double)c.far_w, (double)c.focal_x, (double)c.focal_y, (double)c.infinity, (double)c.range);
        return 0;
    }
    e = c;
    e.range *= 1.0001f;
    if (!contact_camera_same(&c, &e)) return ctt_fail("rounding makes another camera");
    e.focal_x *= 1.1f;
    if (contact_camera_same(&c, &e)) return ctt_fail("another field of view is the same camera");
    m[10] = -1.0f; m[14] = -2.0f * zn;          /* a far plane at infinity */
    if (!contact_camera(m, 240.0f, -136.0f, -32767.5f, 32767.5f, &c) || !isinf(c.far_w) || fabsf(c.near_w - zn) > 0.001f)
        return ctt_fail("a projection without a far plane");
    float bad[16];
    for (int cell = 0; cell < 5; cell++) {
        memcpy(bad, m, sizeof bad);
        if (cell == 0) memset(bad, 0, sizeof bad);
        else if (cell == 1) { bad[11] = 0.0f; bad[15] = 1.0f; }
        else if (cell == 2) bad[10] = NAN;
        else if (cell == 3) bad[14] = INFINITY;
        else bad[14] = 0.0f;
        if (contact_camera(bad, 240.0f, -136.0f, -32767.5f, 32767.5f, &c)) return ctt_fail("a matrix without a perspective was taken");
    }
    return 1;
}

/* Every scene, as the renderer draws it with the part off. `--contact-pictures` writes them, so that two
 * builds can be compared file by file, one from before the part included. */
static int ctt_off_pictures(void) {
    static const uint32_t k[] = { CTT_ALL, CTT_ALL | CTT_TWO_CAMERAS, CTT_ROOM | CTT_ORTHO, CTT_ROOM | CTT_REVERSED,
                                  CTT_ROOM | CTT_MANY, CTT_ROOM | CTT_ADDED, CTT_ROOM | CTT_FAR, CTT_MESH,
                                  CTT_MESH | CTT_NEAR_PLANE, CTT_ROOM | CTT_NO_CLEAR, CTT_ROOM | CTT_PREMULTIPLIED };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        char name[32];
        ctt_reset();
        if (!ctt_scene(k[i]) || !ctt_read(s_ctt_px[0])) return ctt_fail("a scene could not be drawn");
        snprintf(name, sizeof name, "off-%02zu", i);
        ctt_picture(name, s_ctt_px[0]);
    }
    return 1;
}

/* With the part off the picture is ge.c's own, which this renderer draws exactly at 1x. */
static int ctt_check_off(void) {
    static const uint32_t k[] = { CTT_ALL & ~(uint32_t)CTT_BOX, CTT_MESH };   /* no two faces of one depth */
    const uint32_t *guest = (const uint32_t *)SR_HOST(CTT_BASE);
    s_ctt_step = "off";
    if (s_contact || s_contact_pass) return ctt_fail("the part runs");
    if (!ctt_off_pictures()) return 0;
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        GeGpuFbDescriptor desc = { .addr = CTT_BASE, .format = 3, .stride = 512u, .width = 480, .height = 272 };
        ctt_reset();
        if (!ctt_scene(k[i]) || gegpu_sync_guest_fb(&desc) != GEGPU_SYNC_OK) return ctt_fail("the scene could not be drawn");
        memcpy(s_ctt_px[2], guest, 512u * 272u * 4u);
        ctt_reset();
        ge_set_gpu_hooks(NULL);
        ge_run_list(CTT_LIST, 0);
        ge_set_gpu_hooks(&k_hooks);
        for (uint32_t p = 0; s_scale == 1 && p < 512u * 272u; p++)
            if (p % 512u < 480u && guest[p] != s_ctt_px[2][p]) {
                fprintf(stderr, "gpu coherence selftest [contact]: off: pixel (%u,%u) is 0x%08x, ge.c's 0x%08x\n", p % 512u,
                        p / 512u, s_ctt_px[2][p], guest[p]);
                return 0;
            }
    }
    return 1;
}

static int ctt_run(void) {
    for (int i = 0; i < 4; i++)
        if (!(s_ctt_px[i] = (uint32_t *)malloc((size_t)FB_W * FB_H * MAX_SCALE * MAX_SCALE * 4u))) return 0;
    if (!g_ace_on || !ace_requested()->contact) return ctt_check_off();
    if (!s_contact) return ctt_fail("the part was asked for and does not run");
    const int first = s_scale;
    if (!ctt_check_matrix() || !ctt_check_corner() || !ctt_check_over() || !ctt_check_cameras() || !ctt_check_twice() ||
        !ctt_check_many() || !ctt_check_depth() || !ctt_check_hooks() || !ctt_check_guest()) return 0;
    /* Each render scale, changed while the game runs. Supersampling has its own legs. */
    static const int k_scales[] = { 2, 3, 4, 5, 8, 1 };
    for (size_t i = 0; first == 1 && s_ssaa <= 1 && i < sizeof k_scales / sizeof k_scales[0]; i++) {
        char err[160];
        if (!gegpu_set_render_scale(k_scales[i], err, sizeof err)) {
            fprintf(stderr, "gpu coherence selftest [contact]: the change to %dx was refused (%s)\n", k_scales[i], err);
            return 0;
        }
        if (!ctt_check_corner()) return 0;
    }
    ace_finish();
    return ace_effective()->contact ? 1 : ctt_fail("the run's report says that the part did not run");
}

static int coherence_run_contact(void) {
    const int ok = ctt_run();
    for (int i = 0; i < 4; i++) { free(s_ctt_px[i]); s_ctt_px[i] = NULL; }
    if (ok) printf("gpu coherence selftest: PASS %-22s scale=%d, the part is %s\n", "contact", s_scale, s_contact ? "on" : "off");
    return ok;
}
