/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * tex_scale_selftest.c - texture scaling's CPU half (tex_scale.c) and the xBRZ translation it
 * runs (third_party/xbrz), with no GPU:
 *   - xbrz-golden: every factor 2-6 of two synthetic patterns equals the goldens printed by
 *     third_party/xbrz/xbrz_golden.cpp built against the pristine upstream xBRZ 1.9 source
 *     (ColorFormat::argbUnbuffered), and a 2x corner equals upstream's pixels one by one;
 *   - wrap and clamp: a repeating texture's copy is the middle of a 3x3 tiling's copy (no seam),
 *     a clamped one the middle of an edge-extended copy, and the R/B channel order is upstream's;
 *   - workers: the worker count rule's cells, the pool starting that many for this host and
 *     running that many jobs at once, and each of a full table of distinct textures getting its
 *     own scale back;
 *   - jobs: a queued job returns the same pixels with its serial and hash; a held queue keeps a
 *     job queued and a full one refuses the next; nothing waits for a worker; the host-memory cap
 *     refuses the job that would pass it, and can_submit always gives submit's answer;
 *   - images (a texture pack's, any size): with every mip level given the image comes back at once as it
 *     was; missing levels are made on a worker from the last one given; a size, level count or factor
 *     out of range is refused, and the host-memory cap counts every level;
 *   - host peak: a job counts the scratch its scale makes as well as its source and result, so
 *     the jobs taken stay under the cap even if all of them run at once, and none that fits is refused;
 *   - work jobs (the texture dump's): each runs once on a worker thread, held ones stay queued
 *     without the submitter waiting, a full queue and the host-memory cap refuse the next, scale
 *     and work results are taken apart, and a sync submit runs its job before returning;
 *   - settings, the per-size factor and the budget; with texscale and smart2d asked for, an
 *     authentic start keeps both off and prints only the "need Ace Mode" line (the
 *     tex-scale-gate-mutant build, which removes that gate, must fail here);
 *   - the smart 2D classifier: 1:1 sprites and triangles (either direction) are pixel-mapped;
 *     magnified, offset, rotated and perspective draws are not, nor a wide draw whose map
 *     drifts past the tolerance over its span, at the edge of that tolerance, nor a draw whose
 *     pixel centres fall just below the texel lattice; every draw it accepts reads one texel per
 *     pixel under both of psp.frag's filter rules at 1x;
 *   - soft shadows (Ace's shadow=soft): the softened copy of a synthetic 12x12 disc equals a
 *     direct, non-separable integer reference texel for texel and a pinned centre row; on a 40x40
 *     disc at every factor (2-4) and edge (1-4) the flat interior and outside keep their alpha
 *     exactly, the alpha mass stays within the stated rounding bound, the centre row is a monotone
 *     ramp with more levels and a smaller largest step than the hard edge's own row, and two runs
 *     agree byte for byte; a factor, edge or
 *     size out of bounds is refused with the output untouched;
 *   - the texture digest: HMAC-SHA-256 equals RFC 4231 test cases 1, 2 and 6 (whole and split
 *     messages), and the match rule's message (domain, u16 sizes, R, G, B, A texels) equals a
 *     digest pinned from an independent implementation; another size, key or texel changes it.
 */
#if !defined(_WIN32) && !defined(_XOPEN_SOURCE)
#define _XOPEN_SOURCE 700   /* setenv and unsetenv under -std=c11 */
#endif
#include "tex_scale.h"
#include "../../../third_party/xbrz/xbrz.h"
#include "../vfpu_tables.h"   /* sr_vfpu_hmac_sha256 */

#include <SDL3/SDL_cpuinfo.h>  /* the workers test's CPU count */
#include <SDL3/SDL_mutex.h>    /* the workers test's overlapping jobs */
#include <SDL3/SDL_thread.h>   /* the work test checks which thread a job ran on */
#include <SDL3/SDL_timer.h>    /* the bounded wait is timed */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int s_fail;

/* Set (value) or remove (NULL) an environment variable for nk_tex_scale_init. */
static void set_env(const char *name, const char *value) {
#ifdef _WIN32
    char buf[96];
    snprintf(buf, sizeof(buf), "%s=%s", name, value ? value : "");   /* "NAME=" removes it */
    _putenv(buf);
#else
    if (value) setenv(name, value, 1);
    else unsetenv(name);
#endif
}

#define CHECK(cond, ...) do { if (!(cond)) { fprintf(stderr, "tex scale selftest: FAIL " __VA_ARGS__); \
                                              fputc('\n', stderr); s_fail = 1; } } while (0)

/* ---- the goldens (third_party/xbrz/xbrz_golden.cpp, upstream xBRZ 1.9) -------------------- */

static uint32_t lcg(uint32_t *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }

/* Identical to xbrz_golden.cpp's xbrz_pattern(). */
static void xbrz_pattern(int which, uint32_t *px, int w, int h)
{
    uint32_t s = 0x1234567u + (uint32_t)which * 7919u;
    static const uint32_t pal[6] = { 0xFF202020u, 0xFFE0E0E0u, 0xFFC03020u, 0xFF2050D0u, 0xFF30A040u, 0xFFE0C040u };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t c;
            if (which == 0) {
                c = 0xFF406080u;
                int dx = x - 28, dy = y - 9;
                if (dx * dx + dy * dy <= 30) c = 0xFFF0D020u;
                if (x == y || x == 2 * y + 3 || 3 * x == y + 40) c = 0xFF101010u;
                if (x >= 2 && x < 10 && y >= 16 && y < 24 && ((x + y) & 1)) c = 0xFFFFFFFFu;
                if ((x * 7 + y * 13) % 41 == 0) c = 0xFFFF00FFu;
                if (y >= 24 && y < 26) c = (c & 0x00FFFFFFu) | 0x80000000u;
                if (x >= 33 && x < 38 && y >= 18 && y < 23) c = 0x00FF0000u + (uint32_t)x;
            } else {
                uint32_t r = lcg(&s);
                c = pal[r % 6u];
                uint32_t a = (r >> 4) % 7u;
                if (a == 0) c &= 0x00FFFFFFu;
                else if (a == 1) c = (c & 0x00FFFFFFu) | 0x40000000u;
            }
            px[y * w + x] = c;
        }
}

static uint64_t fnv64(const uint32_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++)
        for (int b = 0; b < 4; b++) { h ^= (p[i] >> (8 * b)) & 0xFFu; h *= 1099511628211ull; }
    return h;
}

static const struct { int which, factor; uint64_t hash; } k_goldens[] = {
    { 0, 2, 0x1f622b632e085e26ull },
    { 0, 3, 0x532ce942455cbe16ull },
    { 0, 4, 0x5581a6e15bd6f398ull },
    { 0, 5, 0xcc3287507f08f4ceull },
    { 0, 6, 0x3d29a40b5d299c50ull },
    { 1, 2, 0x4ed6616d3fe44ca8ull },
    { 1, 3, 0xdfa17729c4f907c9ull },
    { 1, 4, 0x848421983110c274ull },
    { 1, 5, 0x153e9dea3871246bull },
    { 1, 6, 0xb8ecdb2fa88e7a3aull },
};

/* xbrz::scale(2, <top-left 6x4 of pattern 0>, ..., argbUnbuffered), row by row. */
static const uint32_t k_corner_2x[12 * 8] = {
    0xC9FF00FFu, 0xFFFF00FFu, 0xFFA030C0u, 0xFF406080u, 0xFF406080u, 0xFF283848u,
    0xFF101010u, 0xFF101010u, 0xFF283848u, 0xFF406080u, 0xFF406080u, 0xC9406080u,
    0xFFFF00FFu, 0xFFA030C0u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xFF1A2128u, 0xFF1A2128u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xFFA030C0u, 0xFF406080u, 0xFF1A2128u, 0xFF283848u, 0xFF406080u, 0xFF406080u,
    0xFF406080u, 0xFF406080u, 0xFFD714E4u, 0xFFD714E4u, 0xFF101010u, 0xFF1A2128u,
    0xFF406080u, 0xFF406080u, 0xFF283848u, 0xFF101010u, 0xFF283848u, 0xFF406080u,
    0xFF406080u, 0xFF406080u, 0xFFD714E4u, 0xFFD714E4u, 0xFF101010u, 0xFF1A2128u,
    0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF283848u, 0xFF101010u, 0xFF283848u,
    0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF283848u, 0xFF101010u,
    0xFF283848u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF283848u,
    0xFF101010u, 0xFF283848u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xC9406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u, 0xFF406080u,
    0xFF101010u, 0xFF101010u, 0xFF283848u, 0xFF406080u, 0xFF406080u, 0xC9406080u,
};

static void test_golden(void) {
    static const int dims[2][2] = { { 40, 28 }, { 23, 17 } };
    for (size_t g = 0; g < sizeof(k_goldens) / sizeof(k_goldens[0]); g++) {
        const int which = k_goldens[g].which, f = k_goldens[g].factor;
        const int w = dims[which][0], h = dims[which][1];
        uint32_t *src = (uint32_t *)malloc((size_t)w * h * 4u);
        uint32_t *trg = (uint32_t *)malloc((size_t)w * h * f * f * 4u);
        if (!src || !trg) { CHECK(0, "xbrz-golden: no memory"); free(src); free(trg); return; }
        xbrz_pattern(which, src, w, h);
        int ok = nk_xbrz_scale(f, src, trg, w, h, NULL, 0, h);
        uint64_t got = fnv64(trg, (size_t)w * h * f * f);
        CHECK(ok && got == k_goldens[g].hash, "xbrz-golden pattern=%d factor=%d hash=%016llx want %016llx",
              which, f, (unsigned long long)got, (unsigned long long)k_goldens[g].hash);
        free(src);
        free(trg);
    }
    uint32_t full[40 * 28], corner[6 * 4], out[12 * 8];
    xbrz_pattern(0, full, 40, 28);
    for (int y = 0; y < 4; y++) memcpy(&corner[y * 6], &full[y * 40], 6u * 4u);
    nk_xbrz_scale(2, corner, out, 6, 4, NULL, 0, 4);
    for (int i = 0; i < 12 * 8; i++)
        if (out[i] != k_corner_2x[i]) {
            CHECK(0, "xbrz-golden corner 2x pixel %d = %08x, upstream %08x", i, out[i], k_corner_2x[i]);
            break;
        }
    /* Slices: two halves scaled separately equal the whole (upstream's [yFirst, yLast)). */
    uint32_t *whole = (uint32_t *)malloc(40u * 28u * 9u * 4u), *halves = (uint32_t *)malloc(40u * 28u * 9u * 4u);
    if (whole && halves) {
        nk_xbrz_scale(3, full, whole, 40, 28, NULL, 0, 28);
        nk_xbrz_scale(3, full, halves, 40, 28, NULL, 0, 14);
        nk_xbrz_scale(3, full, halves, 40, 28, NULL, 14, 28);
        CHECK(memcmp(whole, halves, 40u * 28u * 9u * 4u) == 0, "xbrz-golden: two slices differ from one pass");
    }
    free(whole);
    free(halves);
    /* Factor 1 slices land at their own rows too, as xbrz.h promises for every factor (LOCAL DELTA:
     * upstream copies a factor-1 slice to the start of trg whatever yFirst is). */
    {
        static uint32_t copy[40 * 28];
        memset(copy, 0, sizeof copy);
        CHECK(nk_xbrz_scale(1, full, copy, 40, 28, NULL, 0, 14) && nk_xbrz_scale(1, full, copy, 40, 28, NULL, 14, 28),
              "xbrz-golden: factor 1 was refused");
        CHECK(memcmp(copy, full, sizeof copy) == 0, "xbrz-golden: two factor-1 slices differ from the image");
    }
    CHECK(!nk_xbrz_scale(7, corner, out, 6, 4, NULL, 0, 4) && !nk_xbrz_scale(0, corner, out, 6, 4, NULL, 0, 4),
          "xbrz-golden: factors 0 and 7 were accepted");
    if (!s_fail) printf("tex scale selftest: PASS xbrz-golden factors=2-6 patterns=2 corner=12x8\n");
}

/* ---- wrap, clamp and channel order -------------------------------------------------------- */

static uint32_t swap_rb(uint32_t p) { return (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu); }

/* Reference: scale `ext` (RGBA, ew x eh) with the xBRZ translation in upstream's ARGB order,
 * and cut the w x h block at (ox, oy) of the source out of the result. */
static void reference_crop(const uint32_t *ext, int ew, int eh, int f, int ox, int oy, int w, int h,
                           uint32_t *out) {
    uint32_t *argb = (uint32_t *)malloc((size_t)ew * eh * 4u);
    uint32_t *big = (uint32_t *)malloc((size_t)ew * eh * f * f * 4u);
    if (!argb || !big) { free(argb); free(big); return; }
    for (int i = 0; i < ew * eh; i++) argb[i] = swap_rb(ext[i]);
    nk_xbrz_scale(f, argb, big, ew, eh, NULL, 0, eh);
    /* Every index in size_t, so no product is formed in int first. */
    const size_t sf = (size_t)f, out_row = (size_t)w * sf, big_row = (size_t)ew * sf;
    const size_t x0 = (size_t)ox * sf, y0 = (size_t)oy * sf;
    for (size_t y = 0; y < (size_t)h * sf; y++)
        for (size_t x = 0; x < out_row; x++)
            out[y * out_row + x] = swap_rb(big[(y + y0) * big_row + x0 + x]);
    free(argb);
    free(big);
}

static void test_wrap_clamp(void) {
    enum { W = 13, H = 9, F = 3, E = 4 };
    uint32_t tex[W * H];
    uint32_t s = 99u;
    for (int i = 0; i < W * H; i++) {
        /* a few colours whose red and blue differ, in runs, so xBRZ blends along edges */
        static const uint32_t pal[4] = { 0xFF1020E0u, 0xFFE02010u, 0xFF20C040u, 0x80FFFFFFu };
        tex[i] = pal[(lcg(&s) >> 3) % 4u];
        if (i % W > 3 && i % W < 7 && i / W > 2) tex[i] = pal[0];
    }
    uint32_t got[W * F * H * F], want[W * F * H * F];
    /* repeat: the middle tile of a 3x3 tiling */
    uint32_t tiled[3 * W * 3 * H];
    for (int y = 0; y < 3 * H; y++)
        for (int x = 0; x < 3 * W; x++) tiled[y * 3 * W + x] = tex[(y % H) * W + (x % W)];
    CHECK(nk_tex_scale_image(tex, W, H, F, 0, 0, got), "wrap: scale failed");
    reference_crop(tiled, 3 * W, 3 * H, F, W, H, W, H, want);
    CHECK(memcmp(got, want, sizeof(got)) == 0, "wrap: a repeating texture's copy has a seam or the wrong channel order");
    /* clamp: the middle of a copy of the texture extended by its edge texels */
    uint32_t ext[(W + 2 * E) * (H + 2 * E)];
    for (int y = 0; y < H + 2 * E; y++)
        for (int x = 0; x < W + 2 * E; x++) {
            int sx = x - E < 0 ? 0 : (x - E >= W ? W - 1 : x - E);
            int sy = y - E < 0 ? 0 : (y - E >= H ? H - 1 : y - E);
            ext[y * (W + 2 * E) + x] = tex[sy * W + sx];
        }
    CHECK(nk_tex_scale_image(tex, W, H, F, 1, 1, got), "clamp: scale failed");
    reference_crop(ext, W + 2 * E, H + 2 * E, F, E, E, W, H, want);
    CHECK(memcmp(got, want, sizeof(got)) == 0, "clamp: a clamped texture's copy differs from its edge-extended copy");
    /* mixed: repeat in u, clamp in v */
    uint32_t mixed[3 * W * (H + 2 * E)];
    for (int y = 0; y < H + 2 * E; y++)
        for (int x = 0; x < 3 * W; x++) {
            int sy = y - E < 0 ? 0 : (y - E >= H ? H - 1 : y - E);
            mixed[y * 3 * W + x] = tex[sy * W + (x % W)];
        }
    CHECK(nk_tex_scale_image(tex, W, H, F, 0, 1, got), "mixed: scale failed");
    reference_crop(mixed, 3 * W, H + 2 * E, F, W, E, W, H, want);
    CHECK(memcmp(got, want, sizeof(got)) == 0, "mixed: repeat-u clamp-v copy differs");

    /* Only the kept rows are scaled: every size, factor and edge mode equals the same copy cut from
     * a scale of the whole extended image, pad rows included. */
    static const int sizes[][2] = { {1, 1}, {2, 3}, {5, 1}, {8, 8}, {16, 16}, {17, 6}, {3, 20} };
    int swept = 0;
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++)
        for (int f = 2; f <= NK_TEX_SCALE_MAX; f++)
            for (int mode = 0; mode < 4; mode++) {
                const int w = sizes[si][0], h = sizes[si][1], cu = mode & 1, cv = mode >> 1, P = 2;
                uint32_t src[20 * 20], pad[24 * 24];
                static uint32_t a[20 * 20 * 36], b[20 * 20 * 36];
                for (int i = 0; i < w * h; i++) {
                    static const uint32_t pal[4] = { 0xFF1020E0u, 0xFFE02010u, 0xFF20C040u, 0x80FFFFFFu };
                    src[i] = pal[(lcg(&s) >> 5) % 4u];
                }
                for (int y = 0; y < h + 2 * P; y++)
                    for (int x = 0; x < w + 2 * P; x++) {
                        int sx = x - P, sy = y - P;
                        sx = cu ? (sx < 0 ? 0 : (sx >= w ? w - 1 : sx)) : ((sx % w) + w) % w;
                        sy = cv ? (sy < 0 ? 0 : (sy >= h ? h - 1 : sy)) : ((sy % h) + h) % h;
                        pad[y * (w + 2 * P) + x] = src[sy * w + sx];
                    }
                const int ok = nk_tex_scale_image(src, w, h, f, cu, cv, a);
                reference_crop(pad, w + 2 * P, h + 2 * P, f, P, P, w, h, b);
                CHECK(ok && memcmp(a, b, sizeof(uint32_t) * (size_t)(w * f) * (size_t)(h * f)) == 0,
                      "stripe: %dx%d at factor %d, clamp u %d v %d differs from the full-height scale", w, h, f, cu, cv);
                swept++;
            }
    if (!s_fail) printf("tex scale selftest: PASS wrap-clamp repeat, clamp and mixed edges, R/B order; %d stripe "
                        "copies equal their full-height scale\n", swept);
}

/* ---- jobs ---------------------------------------------------------------------------------- */

static int mip_side(int side, int level) { return side >> level ? side >> level : 1; }

static void test_jobs(void) {
    enum { W = 20, H = 12, F = 2 };
    uint32_t tex[W * H], want[W * H * F * F];
    uint32_t s = 7u;
    for (int i = 0; i < W * H; i++) tex[i] = 0xFF000000u | (lcg(&s) & 0x00C0C0C0u);
    nk_tex_scale_image(tex, W, H, F, 1, 0, want);
    NkTexScaleResult r;
    CHECK(!nk_tex_scale_take(&r), "jobs: a result before any job");
    /* The counts are cumulative over the run (earlier tests scaled too), so this test checks what
     * it adds: each scale, the sync one included, counted once, and one full-queue refusal. */
    NkTexScaleStats st0;
    nk_tex_scale_stats(&st0);

    CHECK(nk_tex_scale_submit(41u, 0xABCDu, tex, W, H, F, 1, 0), "jobs: submit refused");
    tex[0] ^= 0x00FFFFFFu;   /* the job owns its own copy */
    nk_tex_scale_wait_idle();
    CHECK(nk_tex_scale_take(&r) && r.serial == 41u && r.hash == 0xABCDu && r.w == W && r.h == H &&
          r.factor == F && memcmp(r.rgba, want, sizeof(want)) == 0,
          "jobs: the result is not the job's own scale with its serial and hash");
    nk_tex_scale_release(&r);
    tex[0] ^= 0x00FFFFFFu;

    /* held: the job stays queued, and a take does not wait for it */
    nk_tex_scale_set_hold(1);
    CHECK(nk_tex_scale_submit(42u, 1u, tex, W, H, F, 1, 0), "jobs: held submit refused");
    nk_tex_scale_wait_idle();
    CHECK(!nk_tex_scale_take(&r), "jobs: a held job finished");
    int queued = 1;
    while (nk_tex_scale_can_submit(W, H, F)) {
        if (!nk_tex_scale_submit(100u + (uint64_t)queued, 1u, tex, W, H, F, 1, 0)) break;
        queued++;
    }
    CHECK(queued == NK_TEX_SCALE_QUEUE && !nk_tex_scale_submit(999u, 1u, tex, W, H, F, 1, 0),
          "jobs: the queue held %d jobs, not %d, or took one more", queued, NK_TEX_SCALE_QUEUE);
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    int taken = 0;
    uint64_t last = 0;
    int ordered = 1;
    while (nk_tex_scale_take(&r)) {
        if (r.serial < last) ordered = 0;
        last = r.serial;
        taken++;
        nk_tex_scale_release(&r);
    }
    CHECK(taken == NK_TEX_SCALE_QUEUE && ordered, "jobs: took %d of %d, in order %d", taken, NK_TEX_SCALE_QUEUE, ordered);

    /* sync: the result is ready when submit returns */
    nk_tex_scale_set_sync(1);
    CHECK(nk_tex_scale_submit(7u, 2u, tex, W, H, F, 1, 0) && nk_tex_scale_take(&r) && r.serial == 7u &&
          memcmp(r.rgba, want, sizeof(want)) == 0, "jobs: sync submit did not finish its job");
    nk_tex_scale_release(&r);
    nk_tex_scale_set_sync(0);
    NkTexScaleStats st;
    nk_tex_scale_stats(&st);
    CHECK(st.refused_full - st0.refused_full == 1u && st.scaled - st0.scaled == (uint64_t)NK_TEX_SCALE_QUEUE + 2u,
          "jobs: stats added scaled=%llu full=%llu (want %d, 1)", (unsigned long long)(st.scaled - st0.scaled),
          (unsigned long long)(st.refused_full - st0.refused_full), NK_TEX_SCALE_QUEUE + 2);
    /* Every edge of each level must match scaling it alone, including a 1x1 tail. */
    CHECK(!nk_tex_scale_can_submit_chain(512, 512, 5, 8), "mip side above 2048");
    CHECK(!nk_tex_scale_can_submit_chain(8, 8, 2, 5), "mip past 1x1");
    static const int size[][2] = { { 8, 8 }, { 8, 2 }, { 2, 8 }, { 8, 1 }, { 1, 8 } };
    for (int k = 0; k < 4 * (int)(sizeof size / sizeof size[0]); k++) {
        const int w = size[k / 4][0], h = size[k / 4][1], wrap = k % 4;
        uint64_t bytes = 0;
        for (int l = 0; l < 4; l++) bytes += sizeof(*want) * mip_side(w * F, l) * mip_side(h * F, l);
        CHECK(nk_tex_scale_submit_chain(8, 3, tex, w, h, F, wrap & 1, wrap >> 1, 4), "mip submit");
        nk_tex_scale_wait_idle();
        /* All four levels count, and a result that does not fit stays. */
        CHECK(nk_tex_scale_take_fit(&r, bytes - 1u) == -1 && !r.rgba, "a mip result larger than the limit was taken");
        CHECK(nk_tex_scale_take_fit(&r, bytes) == 1, "mip result");
        for (int l = 0, from = 0, to = 0; l < 4 && r.rgba; l++) {
            const int lw = mip_side(w, l), lh = mip_side(h, l);
            const int ow = mip_side(w * F, l), oh = mip_side(h * F, l);   /* the image halves its own sides */
            int same = nk_tex_scale_image(tex + from, lw, lh, F, wrap & 1, wrap >> 1, want);
            for (int y = 0; y < oh && same; y++)
                same = !memcmp(want + y * lw * F, r.rgba + to + y * ow, (size_t)ow * sizeof(*want));
            CHECK(same, "mip border: %dx%d of %dx%d, wrap %d", lw, lh, w, h, wrap);
            from += lw * lh;
            to += ow * oh;
        }
        nk_tex_scale_release(&r);
    }
    nk_tex_scale_shutdown();
    if (!s_fail) printf("tex scale selftest: PASS jobs queued=%d held, full, ordered, sync\n", queued);
}

/* A texture pack's images (nk_tex_scale_submit_image): 5x3 with 3 levels, 5x3, 2x1 and 1x1. */
static void test_images(void) {
    uint32_t l0[15], l1[2] = { 0xFF111111u, 0xFF222222u }, l2 = 0xFF333333u, want[18];
    for (uint32_t i = 0; i < 15u; i++) l0[i] = 0xFF4080C0u;
    memcpy(want, l0, sizeof(l0));
    memcpy(want + 15, l1, sizeof(l1));
    want[17] = l2;
    CHECK(nk_tex_scale_image_bytes(5, 3, 3) == sizeof(want) && nk_tex_scale_image_bytes(2048, 2048, 12) == 22369620u &&
          !nk_tex_scale_image_bytes(5, 3, 4) && !nk_tex_scale_image_bytes(5, 3, 0) && !nk_tex_scale_image_bytes(0, 3, 1) &&
          !nk_tex_scale_image_bytes(2049, 1, 1) && !nk_tex_scale_image_bytes(2048, 1, 13), "images: byte counts");
    NkTexScaleImage img = { .w = 5, .h = 3, .levels = 3, .given = 3, .px = { l0, l1, &l2 }, .factor = 1 };
    NkTexScaleResult r;
    NkTexScaleStats st0, st1;
    nk_tex_scale_stats(&st0);
    nk_tex_scale_set_hold(1);   /* finished work needs no worker */
    CHECK(nk_tex_scale_submit_image(51u, 9u, 16, 8, &img) && nk_tex_scale_take(&r) && r.serial == 51u && r.hash == 9u &&
          r.w == 16 && r.h == 8 && r.factor == 1 && r.image_w == 5 && r.image_h == 3 && r.levels == 3 &&
          memcmp(r.rgba, want, sizeof(want)) == 0, "images: an image with every level did not come back as it was");
    nk_tex_scale_release(&r);
    img.given = 1;
    CHECK(nk_tex_scale_submit_image(52u, 9u, 16, 8, &img) && !nk_tex_scale_take(&r), "images: a held image was finished");
    l0[0] = 0;                  /* the job owns its own copy */
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    int same = nk_tex_scale_take(&r) && r.levels == 3;
    for (int i = 0; same && i < 18; i++) same = r.rgba[i] == 0xFF4080C0u;
    CHECK(same, "images: the missing levels of a one-colour image are not that colour");
    nk_tex_scale_release(&r);
    nk_tex_scale_stats(&st1);
    CHECK(st1.scaled == st0.scaled && st1.taken == st0.taken + 2u, "images: counted as scales");
    img.levels = 4;
    CHECK(!nk_tex_scale_submit_image(53u, 9u, 16, 8, &img), "images: more levels than 5x3 has were taken");
    img.levels = 3;
    img.given = 4;
    CHECK(!nk_tex_scale_submit_image(53u, 9u, 16, 8, &img), "images: more levels given than wanted were taken");
    img.given = 0;
    CHECK(!nk_tex_scale_submit_image(53u, 9u, 16, 8, &img), "images: an image with no level given was taken");
    img.given = 1;
    img.factor = 0;
    CHECK(!nk_tex_scale_submit_image(53u, 9u, 16, 8, &img) && !nk_tex_scale_submit_image(53u, 9u, 16, 8, NULL),
          "images: a factor of 0, or no image, was taken");
    /* The largest chains: as many as fit the cap, every level counted, and no more. */
    const uint64_t each = nk_tex_scale_image_bytes(2048, 2048, 12), cap = (uint64_t)NK_TEX_SCALE_HOST_MB << 20;
    uint32_t *big = (uint32_t *)calloc(2048u * 2048u, sizeof(uint32_t));
    img = (NkTexScaleImage){ .w = 2048, .h = 2048, .levels = 12, .given = 1, .px = { big }, .factor = 8 };
    nk_tex_scale_set_hold(1);
    int taken = 0;
    while (big && taken < NK_TEX_SCALE_QUEUE && nk_tex_scale_can_submit_image(each) &&
           nk_tex_scale_submit_image(60u + (uint64_t)taken, 1u, 256, 256, &img))
        taken++;
    CHECK((uint64_t)taken * each <= cap && ((uint64_t)taken + 1u) * each > cap && !nk_tex_scale_submit_image(80u, 1u, 256, 256, &img),
          "images: %d of the largest images taken under the %u MiB cap", taken, NK_TEX_SCALE_HOST_MB);
    nk_tex_scale_shutdown();   /* the held images are dropped unmade */
    free(big);
    if (!s_fail) printf("tex scale selftest: PASS images finished at once, missing levels made by a worker, bounds, cap\n");
}

/* The host bytes a running w x h scale by f holds at its peak, worked out here from what
 * nk_tex_scale_image and the worker allocate rather than taken from tex_scale.c: the w x h source
 * copy, the result, the source padded by two texels on every side, and xBRZ's result of that. */
static uint64_t peak_bytes(int w, int h, int f) {
    const uint64_t texels = (uint64_t)w * (uint64_t)h, padded = (uint64_t)(w + 4) * (uint64_t)(h + 4);
    return 4u * (texels + texels * (uint64_t)(f * f) + padded + padded * (uint64_t)(f * f));
}

/* The host-memory cap. With the jobs held, 512x512 textures at 2x (about 10 MiB of host memory
 * each with the scratch a running scale makes) are taken until the next would pass
 * NK_TEX_SCALE_HOST_MB, well before the table is full. can_submit gives submit's answer at every
 * step: a caller told there is room is never refused (the renderer would otherwise decode again on
 * every hit). A small job that still fits under the cap is taken; a large one is not. */
static uint32_t s_big[512 * 512];
static void test_host_cap(void) {
    enum { BW = 512, BH = 512, BF = 2, SW = 20, SH = 12 };
    const uint64_t each = peak_bytes(BW, BH, BF), cap = (uint64_t)NK_TEX_SCALE_HOST_MB << 20;
    const int fit = (int)(cap / each);
    for (int i = 0; i < BW * BH; i++) s_big[i] = 0xFF000000u | (uint32_t)i;
    nk_tex_scale_set_hold(1);
    int taken = 0, disagree = 0;
    for (int i = 0; i < NK_TEX_SCALE_QUEUE; i++) {
        const int can = nk_tex_scale_can_submit(BW, BH, BF);
        const int did = nk_tex_scale_submit(500u + (uint64_t)i, 1u, s_big, BW, BH, BF, 1, 1);
        if (can != did) disagree++;
        if (!did) break;
        taken++;
    }
    CHECK(fit < NK_TEX_SCALE_QUEUE && taken == fit && disagree == 0,
          "host cap: took %d jobs of %llu bytes (want %d, under %u MiB with the table's %d slots not full); "
          "can_submit and submit disagreed %d times", taken, (unsigned long long)each, fit, NK_TEX_SCALE_HOST_MB,
          NK_TEX_SCALE_QUEUE, disagree);
    const uint64_t small = peak_bytes(SW, SH, 2);
    CHECK((uint64_t)fit * each + small <= cap && nk_tex_scale_can_submit(SW, SH, 2) &&
          nk_tex_scale_submit(600u, 1u, s_big, SW, SH, 2, 1, 1), "host cap: a small job that fits under the cap was refused");
    CHECK(!nk_tex_scale_can_submit(BW, BH, BF) && !nk_tex_scale_submit(601u, 1u, s_big, BW, BH, BF, 1, 1),
          "host cap: a large job past the cap was offered or taken");
    nk_tex_scale_shutdown();   /* the held jobs are dropped unrun */
    /* From an empty table the large job is taken again. */
    nk_tex_scale_set_sync(1);
    NkTexScaleResult r;
    CHECK(nk_tex_scale_can_submit(BW, BH, BF) && nk_tex_scale_submit(602u, 1u, s_big, BW, BH, BF, 1, 1) &&
          nk_tex_scale_take(&r) && r.serial == 602u, "host cap: an empty table refused a large job");
    nk_tex_scale_release(&r);
    nk_tex_scale_set_sync(0);
    nk_tex_scale_shutdown();
    if (!s_fail) printf("tex scale selftest: PASS host-cap %d jobs of %llu MiB, can_submit equals submit\n", taken,
                        (unsigned long long)(each >> 20));
}

/* The cap bounds the peak, scratch included. With the jobs held, each size is submitted until it is
 * refused: had every job taken run at once (one per worker, up to NK_TEX_SCALE_WORKERS_MAX), the
 * buffers they hold would still fit under NK_TEX_SCALE_HOST_MB, and the next job would not (or the
 * table is full), so the cap is not met by refusing jobs that fit. nk_tex_scale_job_bytes agrees with
 * peak_bytes. Counting only the source and result let twice the cap's memory run at once. */
static void test_host_peak(void) {
    static const struct { int w, h, f; } cell[] = {
        {512, 512, 4}, {256, 256, 4}, {340, 340, 6}, {128, 128, 3}, {64, 64, 6},
    };
    const uint64_t cap = (uint64_t)NK_TEX_SCALE_HOST_MB << 20;
    for (size_t c = 0; c < sizeof cell / sizeof cell[0]; c++) {
        const int w = cell[c].w, h = cell[c].h, f = cell[c].f;
        const uint64_t ref = peak_bytes(w, h, f);
        CHECK(nk_tex_scale_job_bytes(w, h, f) == ref, "host peak: %dx%d at %dx counts %llu bytes, peak_bytes %llu", w,
              h, f, (unsigned long long)nk_tex_scale_job_bytes(w, h, f), (unsigned long long)ref);
        nk_tex_scale_set_hold(1);
        int taken = 0;
        while (taken < NK_TEX_SCALE_QUEUE && nk_tex_scale_can_submit(w, h, f) &&
               nk_tex_scale_submit(700u + (uint64_t)taken, 1u, s_big, w, h, f, 1, 1))
            taken++;
        const uint64_t peak = (uint64_t)taken * ref;
        CHECK(taken >= 1 && peak <= cap,
              "host peak: %d jobs of %dx%d at %dx hold %llu bytes at once, past the %u MiB cap", taken, w, h, f,
              (unsigned long long)peak, NK_TEX_SCALE_HOST_MB);
        CHECK(taken == NK_TEX_SCALE_QUEUE || peak + ref > cap,
              "host peak: %dx%d at %dx refused after %d jobs, with room for another under the cap", w, h, f, taken);
        nk_tex_scale_shutdown();   /* the held jobs are dropped unrun */
    }
    CHECK(nk_tex_scale_job_bytes(16, 16, 1) == 0 && nk_tex_scale_job_bytes(0, 16, 2) == 0 &&
          nk_tex_scale_job_bytes(16, 16, NK_TEX_SCALE_MAX + 1) == 0, "host peak: a size submit refuses was counted");
    if (!s_fail) printf("tex scale selftest: PASS host-peak the cap bounds sources, results and scratch together\n");
}

/* Work jobs (the texture dump's encode and write): run once each, on a worker thread, never on
 * the submitting one; a held queue keeps them queued and the submitter never waits; they share
 * the scale jobs' slots and host-memory cap, and a full queue refuses the next one (the caller
 * keeps it); each kind of job is taken only by its own take call, and a work job only by its own
 * function's; with sync on, one runs before submit returns. */
typedef struct {
    int runs;
    SDL_ThreadID ran_on;
    int on_worker;                 /* nk_tex_scale_on_worker() inside the job */
} WorkProbe;
static void work_probe(void *ctx) {
    WorkProbe *p = (WorkProbe *)ctx;
    p->runs++;
    p->ran_on = SDL_GetCurrentThreadID();
    p->on_worker = nk_tex_scale_on_worker();
}
static void work_other(void *ctx) { (void)ctx; }

static void test_work(void) {
    static WorkProbe probes[NK_TEX_SCALE_QUEUE + 1];
    memset(probes, 0, sizeof(probes));
    const SDL_ThreadID me = SDL_GetCurrentThreadID();
    void *ctx = NULL;
    CHECK(!nk_tex_scale_take_work(work_probe, &ctx) && ctx == NULL, "work: a result before any job");

    /* Held: queued, not run, and nothing waits. */
    nk_tex_scale_set_hold(1);
    CHECK(nk_tex_scale_submit_work(work_probe, &probes[0], 1024u), "work: a held submit was refused");
    nk_tex_scale_wait_idle();   /* returns at once: a held job is not waited for */
    CHECK(probes[0].runs == 0 && nk_tex_scale_work_pending(work_probe) == 1 && nk_tex_scale_work_pending(work_other) == 0,
          "work: a held job ran, or is not counted as pending for its own function alone");
    CHECK(!nk_tex_scale_take_work(work_probe, &ctx), "work: a held job was taken");
    /* The bounded wait a stop that ends the run uses: a job that cannot finish (held here) makes
     * it return 0 once its time is up, not wait on; another function's jobs are not its own. */
    const uint64_t wait_t0 = SDL_GetTicks();
    const int waited = nk_tex_scale_wait_work(work_probe, 150u);
    const uint64_t wait_ms = SDL_GetTicks() - wait_t0;
    CHECK(!waited && wait_ms >= 140u && wait_ms < 5000u && nk_tex_scale_wait_work(work_other, 0u),
          "work: the bounded wait returned %d after %llu ms for a held job (want 0 after about 150 ms)", waited,
          (unsigned long long)wait_ms);
    CHECK(!nk_tex_scale_on_worker(), "work: the submitting thread reads as a worker");
    /* A scale job beside it: each take returns only its own kind. */
    uint32_t tex[4 * 4];
    for (int i = 0; i < 16; i++) tex[i] = 0xFF000000u | (uint32_t)(i * 0x050301u);
    CHECK(nk_tex_scale_submit(77u, 5u, tex, 4, 4, 2, 1, 1), "work: a scale job beside a work job was refused");
    int queued = 2, n = 1;
    while (nk_tex_scale_can_submit_work(1024u)) {
        if (!nk_tex_scale_submit_work(work_probe, &probes[n], 1024u)) break;
        n++;
        queued++;
    }
    CHECK(queued == NK_TEX_SCALE_QUEUE && !nk_tex_scale_can_submit_work(1024u) &&
          !nk_tex_scale_submit_work(work_probe, &probes[NK_TEX_SCALE_QUEUE], 1024u) &&
          probes[NK_TEX_SCALE_QUEUE].runs == 0,
          "work: the queue held %d jobs, not %d, or took one more", queued, NK_TEX_SCALE_QUEUE);
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    NkTexScaleResult r;
    const int scale_took = nk_tex_scale_take(&r) && r.serial == 77u;
    nk_tex_scale_release(&r);
    CHECK(scale_took && !nk_tex_scale_take(&r), "work: the scale take did not return the scale job alone");
    CHECK(!nk_tex_scale_take_work(work_other, &ctx), "work: another function's take returned this one's job");
    CHECK(nk_tex_scale_wait_work(work_probe, 5000u), "work: the bounded wait did not see the jobs finish");
    int taken = 0, once = 1, off_thread = 1, knew = 1;
    while (nk_tex_scale_take_work(work_probe, &ctx)) {
        const WorkProbe *p = (const WorkProbe *)ctx;
        if (p->runs != 1) once = 0;
        if (p->ran_on == me) off_thread = 0;
        if (!p->on_worker) knew = 0;
        taken++;
    }
    CHECK(taken == n && once && off_thread && knew,
          "work: took %d of %d, each run once %d, on a worker thread %d, knew it was one %d", taken, n, once,
          off_thread, knew);
    /* The host-memory cap: an empty table takes a job of the whole cap (one job is always taken),
     * and then refuses even one byte more. */
    nk_tex_scale_set_hold(1);
    CHECK(nk_tex_scale_submit_work(work_probe, &probes[0], (uint64_t)NK_TEX_SCALE_HOST_MB << 20),
          "work: an empty table refused a job of the whole cap");
    CHECK(!nk_tex_scale_can_submit_work(1u) && !nk_tex_scale_submit_work(work_probe, &probes[1], 1u),
          "work: a job past the host-memory cap was taken");
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    CHECK(nk_tex_scale_take_work(work_probe, &ctx) && ctx == &probes[0], "work: the large job was not returned");

    /* Sync: it runs on the caller before submit returns. */
    nk_tex_scale_set_sync(1);
    WorkProbe sync_probe = { 0, 0, 0 };
    CHECK(nk_tex_scale_submit_work(work_probe, &sync_probe, 64u) && sync_probe.runs == 1 && sync_probe.ran_on == me &&
          nk_tex_scale_take_work(work_probe, &ctx) && ctx == &sync_probe,
          "work: a sync submit did not run its job before returning");
    nk_tex_scale_set_sync(0);
    NkTexScaleStats st;
    nk_tex_scale_stats(&st);
    CHECK(st.work_refused >= 2u && st.work_done == st.work_submitted, "work: stats submitted=%llu done=%llu refused=%llu",
          (unsigned long long)st.work_submitted, (unsigned long long)st.work_done, (unsigned long long)st.work_refused);
    nk_tex_scale_shutdown();
    if (!s_fail) printf("tex scale selftest: PASS work %d jobs on workers, held, full, cap, sync, taken apart\n", n);
}

/* ---- settings, factor, budget ------------------------------------------------------------ */

static void test_settings(void) {
    NkTexScaleConfig c;
    char why[96];
    CHECK(nk_tex_scale_parse(0, 0, NULL, &c, why, sizeof(why)) && c.factor == 0 && c.smart2d == 0 &&
          c.budget_bytes == ((uint64_t)NK_TEX_SCALE_DEFAULT_BUDGET_MB << 20), "settings: unset is not off");
    CHECK(nk_tex_scale_parse(0, 0, "", &c, why, sizeof(why)) && c.factor == 0 &&
          c.budget_bytes == ((uint64_t)NK_TEX_SCALE_DEFAULT_BUDGET_MB << 20), "settings: off, an empty budget");
    CHECK(nk_tex_scale_parse(4, 1, "256", &c, why, sizeof(why)) && c.factor == 4 && c.smart2d == 1 &&
          c.budget_bytes == (256ull << 20), "settings: 4, on, 256");
    for (int f = 2; f <= NK_TEX_SCALE_MAX; f++)
        CHECK(nk_tex_scale_parse(f, 0, NULL, &c, why, sizeof(why)) && c.factor == f && c.smart2d == 0,
              "settings: texscale=%d refused (%s)", f, why);
    CHECK(nk_tex_scale_parse(0, 1, NULL, &c, why, sizeof(why)) && c.factor == 0 && c.smart2d == 1,
          "settings: smart2d alone refused (%s)", why);
    static const int bad_scale[] = { 1, 7, -2, 44, 8, 100 };
    for (size_t i = 0; i < sizeof(bad_scale) / sizeof(bad_scale[0]); i++) {
        why[0] = '\0';
        CHECK(!nk_tex_scale_parse(bad_scale[i], 1, NULL, &c, why, sizeof(why)) && c.factor == 0 && c.smart2d == 0 &&
              strcmp(why, "texscale takes off, 2, 3, 4, 5 or 6") == 0,
              "settings: texscale=%d accepted, or a refusal left a feature on (%s)", bad_scale[i], why);
    }
    why[0] = '\0';
    CHECK(!nk_tex_scale_parse(2, 2, NULL, &c, why, sizeof(why)) && c.factor == 0 && c.smart2d == 0 &&
          !nk_tex_scale_parse(2, -1, NULL, &c, why, sizeof(why)) && strcmp(why, "smart2d takes off or on") == 0,
          "settings: a smart2d value outside 0 and 1 accepted, or a refusal left a feature on (%s)", why);
    CHECK(!nk_tex_scale_parse(2, 0, "0", &c, why, sizeof(why)) &&
          !nk_tex_scale_parse(2, 0, "9000", &c, why, sizeof(why)) &&
          !nk_tex_scale_parse(2, 0, "-5", &c, why, sizeof(why)), "settings: a bad budget accepted");
    /* Authentic, with both features asked for: neither takes, and the one line printed names the
     * request without obeying it. (A real authentic run has no launch line to ask with; the gate
     * is still the renderer's own, so it is tested here.) */
    char refused[96];
    set_env("SR_TEX_SCALE_BUDGET_MB", NULL);
    const NkTexScaleConfig *a = nk_tex_scale_init(0, 4, 1, refused, sizeof(refused));
    const char *lines = nk_tex_scale_start_lines();
    CHECK(a->factor == 0 && a->smart2d == 0 && nk_tex_scale_config()->factor == 0 &&
          nk_tex_scale_config()->smart2d == 0,
          "settings: texscale=4 smart2d=on with Ace Mode off turned a feature on (factor %d, smart2d %d)",
          a->factor, a->smart2d);
    CHECK(strcmp(lines, "TEX_SCALE: off (texture scaling and the smart 2D filter need Enhanced or Ace)\n") == 0 &&
          refused[0] == '\0',
          "settings: with Ace Mode off the start lines are not the one need-Enhanced-or-Ace line: \"%s\"", lines);
    /* The same request with Ace Mode on takes, and says it is guest-visible. */
    a = nk_tex_scale_init(1, 4, 1, refused, sizeof(refused));
    lines = nk_tex_scale_start_lines();
    CHECK(a->factor == 4 && a->smart2d == 1 && refused[0] == '\0' &&
          strstr(lines, "TEX_SCALE: on (xbrz=4, smart2d=on, budget_mb=512)\n") &&
          strstr(lines, "TEX_SCALE: guest-visible (contract section 11.3.3): each present commits the frame, with "
                        "its scaled copies and nearest 2D draws in it, to guest VRAM\n") &&
          !strstr(lines, "not admitted"),
          "settings: texscale=4 smart2d=on with Ace Mode on: \"%s\"", lines);
    /* Each alone takes alone. */
    a = nk_tex_scale_init(1, 3, 0, refused, sizeof(refused));
    CHECK(a->factor == 3 && a->smart2d == 0 &&
          strstr(nk_tex_scale_start_lines(), "TEX_SCALE: on (xbrz=3, smart2d=off, budget_mb=512)\n"),
          "settings: texscale=3 alone: \"%s\"", nk_tex_scale_start_lines());
    a = nk_tex_scale_init(1, 0, 1, NULL, 0);
    CHECK(a->factor == 0 && a->smart2d == 1 &&
          strstr(nk_tex_scale_start_lines(), "TEX_SCALE: on (xbrz=off, smart2d=on, budget_mb=512)\n"),
          "settings: smart2d alone: \"%s\"", nk_tex_scale_start_lines());
    /* No environment variable turns either on: with the retired names set and nothing asked for,
     * both stay off and nothing is printed. (A run stops on them before the renderer starts,
     * ace_retired_env_named; this is the renderer's own half.) */
    set_env("SR_TEX_SCALE", "4");
    set_env("SR_SMART_2D", "on");
    a = nk_tex_scale_init(1, 0, 0, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && nk_tex_scale_start_lines()[0] == '\0' && refused[0] == '\0',
          "settings: SR_TEX_SCALE=4 SR_SMART_2D=on in the environment turned a feature on (factor %d, smart2d %d)",
          a->factor, a->smart2d);
    set_env("SR_TEX_SCALE", NULL);
    set_env("SR_SMART_2D", NULL);
    /* A refused request (a factor outside the list, a budget outside its range) leaves both off,
     * names its reason on the start line and hands it back, so the caller can report the part as
     * one that did not run. */
    a = nk_tex_scale_init(1, 7, 1, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && strcmp(refused, "texscale takes off, 2, 3, 4, 5 or 6") == 0 &&
          strcmp(nk_tex_scale_start_lines(), "TEX_SCALE: refused (texscale takes off, 2, 3, 4, 5 or 6)\n") == 0,
          "settings: texscale=7 was not refused with its reason: \"%s\" / \"%s\"", refused, nk_tex_scale_start_lines());
    set_env("SR_TEX_SCALE_BUDGET_MB", "0");
    a = nk_tex_scale_init(1, 2, 1, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && strcmp(refused, "SR_TEX_SCALE_BUDGET_MB takes 1 to 8192") == 0 &&
          strcmp(nk_tex_scale_start_lines(), "TEX_SCALE: refused (SR_TEX_SCALE_BUDGET_MB takes 1 to 8192)\n") == 0,
          "settings: a bad budget was not refused with its reason: \"%s\" / \"%s\"", refused, nk_tex_scale_start_lines());
    /* The budget is read only for an Enhanced or Ace run: an authentic start with a bad one says
     * nothing and refuses nothing. */
    a = nk_tex_scale_init(0, 0, 0, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && nk_tex_scale_start_lines()[0] == '\0' && refused[0] == '\0',
          "settings: an authentic start read the budget");
    set_env("SR_TEX_SCALE_BUDGET_MB", "64");
    a = nk_tex_scale_init(1, 2, 0, refused, sizeof(refused));
    CHECK(a->factor == 2 && a->budget_bytes == (64ull << 20) && refused[0] == '\0' &&
          strstr(nk_tex_scale_start_lines(), "TEX_SCALE: on (xbrz=2, smart2d=off, budget_mb=64)\n"),
          "settings: a budget of 64 with texscale=2: \"%s\"", nk_tex_scale_start_lines());
    /* The default budget follows the device (#2623): an eighth of its largest device-local heap,
     * 512 to 2048 MiB, and 512 when the heap is unknown. SR_TEX_SCALE_BUDGET_MB still wins. */
    static const struct { uint64_t heap_mb, want_mb; } vram[] = {
        { 0u, 512u }, { 1024u, 512u }, { 4096u, 512u }, { 6144u, 768u }, { 8192u, 1024u },
        { 10240u, 1280u }, { 12288u, 1536u }, { 16384u, 2048u }, { 24576u, 2048u }, { 81920u, 2048u },
    };
    for (size_t i = 0; i < sizeof(vram) / sizeof(vram[0]); i++)
        CHECK(nk_tex_scale_budget_for_vram(vram[i].heap_mb << 20) == vram[i].want_mb << 20,
              "budget: a %llu MiB heap gives %llu MiB, want %llu", (unsigned long long)vram[i].heap_mb,
              (unsigned long long)(nk_tex_scale_budget_for_vram(vram[i].heap_mb << 20) >> 20),
              (unsigned long long)vram[i].want_mb);
    CHECK(nk_tex_scale_budget_for_vram((10240ull << 20) + 12345u) == (1280ull << 20),
          "budget: a heap not a whole MiB gives a budget not a whole MiB");
    nk_tex_scale_set_device_vram(10240ull << 20);
    a = nk_tex_scale_init(1, 2, 0, refused, sizeof(refused));
    CHECK(a->factor == 2 && a->budget_bytes == (64ull << 20) &&
          strstr(nk_tex_scale_start_lines(), "TEX_SCALE: on (xbrz=2, smart2d=off, budget_mb=64)\n"),
          "budget: SR_TEX_SCALE_BUDGET_MB=64 on a 10 GiB device did not win: \"%s\"", nk_tex_scale_start_lines());
    set_env("SR_TEX_SCALE_BUDGET_MB", NULL);
    a = nk_tex_scale_init(1, 4, 0, refused, sizeof(refused));
    CHECK(a->factor == 4 && a->budget_bytes == (1280ull << 20) && nk_tex_scale_default_budget_bytes() == (1280ull << 20) &&
          strstr(nk_tex_scale_start_lines(), "TEX_SCALE: on (xbrz=4, smart2d=off, budget_mb=1280)\n"),
          "budget: a 10 GiB device without SR_TEX_SCALE_BUDGET_MB: \"%s\"", nk_tex_scale_start_lines());
    nk_tex_scale_set_device_vram(0u);
    a = nk_tex_scale_init(1, 4, 0, refused, sizeof(refused));
    CHECK(a->budget_bytes == ((uint64_t)NK_TEX_SCALE_DEFAULT_BUDGET_MB << 20),
          "budget: an unknown device does not get the 512 MiB default (%llu MiB)",
          (unsigned long long)(a->budget_bytes >> 20));
    /* Nothing asked for, nothing at all is printed, in either mode. */
    a = nk_tex_scale_init(0, 0, 0, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && nk_tex_scale_start_lines()[0] == '\0',
          "settings: unset and authentic, something was printed or turned on");
    a = nk_tex_scale_init(1, 0, 0, refused, sizeof(refused));
    CHECK(a->factor == 0 && a->smart2d == 0 && nk_tex_scale_start_lines()[0] == '\0',
          "settings: unset with Ace Mode on, something was printed or turned on");
    nk_tex_scale_configure(NULL);
    /* an item that is on is never silent about being guest-visible */
    {
        char line[256];
        NkTexScaleConfig on = { 0, 0, 1u << 20 };
        CHECK(nk_tex_scale_guest_visible_line(&on, line, sizeof(line)) == 0 && line[0] == '\0',
              "settings: guest-visible line printed with both features off");
        static const int cases[][2] = { { 4, 0 }, { 0, 1 }, { 2, 1 } };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            on.factor = cases[i][0]; on.smart2d = cases[i][1];
            const size_t n = nk_tex_scale_guest_visible_line(&on, line, sizeof(line));
            CHECK(n > 0 && n == strlen(line) &&
                  strstr(line, "TEX_SCALE: guest-visible (contract section 11.3.3): ") == line &&
                  strstr(line, "guest VRAM") && !strstr(line, "not admitted") &&
                  !strstr(line, "SR_TEX_SCALE") && !strstr(line, "SR_SMART_2D"),
                  "settings: guest-visible line missing for xbrz=%d smart2d=%d: \"%s\"", on.factor, on.smart2d, line);
        }
    }

    CHECK(nk_tex_scale_factor_for(4, 256, 256) == 4 && nk_tex_scale_factor_for(6, 512, 512) == 4 &&
          nk_tex_scale_factor_for(4, 1024, 16) == 2 && nk_tex_scale_factor_for(2, 2048, 4) == 0 &&
          nk_tex_scale_factor_for(0, 16, 16) == 0 && nk_tex_scale_factor_for(5, 1, 1) == 5,
          "settings: factor_for");

    c.factor = 2; c.smart2d = 0; c.budget_bytes = 1u << 20;
    nk_tex_scale_configure(&c);
    CHECK(nk_tex_scale_budget_take(600u << 10) && !nk_tex_scale_budget_take(600u << 10) &&
          nk_tex_scale_budget_used() == (600u << 10), "budget: over-commit or wrong count");
    nk_tex_scale_budget_give(600u << 10);
    CHECK(nk_tex_scale_budget_used() == 0 && nk_tex_scale_budget_take(1u << 20), "budget: give");
    nk_tex_scale_budget_give(1u << 20);
    nk_tex_scale_configure(NULL);
    if (!s_fail) printf("tex scale selftest: PASS settings parse, authentic off, factor-for, budget\n");
}

/* ---- smart 2D classifier ----------------------------------------------------------------- */

static int tri(float x0, float y0, float u0, float v0, float x1, float y1, float u1, float v1,
               float x2, float y2, float u2, float v2, float rw0, float rw1, float rw2) {
    const float x[3] = { x0, x1, x2 }, y[3] = { y0, y1, y2 };
    const float rw[3] = { rw0, rw1, rw2 };
    const float u[3] = { u0 * rw0, u1 * rw1, u2 * rw2 }, v[3] = { v0 * rw0, v1 * rw1, v2 * rw2 };
    return nk_smart2d_triangle(x, y, u, v, rw);
}

/* psp.frag's two rules at 1x, on one axis: the coordinate a pixel centre samples is rounded to
 * 1/4096; nearest takes texel floor(u); linear taps floor((u - 0.5) * 16) / 16 + 0.5, which reads
 * one texel alone only on a whole step. Whether both give the same single texel. */
static int s2d_rules_agree(float u) {
    u = floorf(u * 4096.0f + 0.5f) / 4096.0f;
    const float t = floorf((u - 0.5f) * 16.0f) / 16.0f;
    return t == floorf(t) && t == floorf(u);
}

/* Pixels of an n-pixel span from u0 at its first edge to u1 at its last where the rules differ. */
static int s2d_span_differs(int n, float u0, float u1) {
    int d = 0;
    for (int i = 0; i < n; i++)
        if (!s2d_rules_agree(u0 + (u1 - u0) * (((float)i + 0.5f) / (float)n))) d++;
    return d;
}

/* Pixels of a triangle where the rules differ, as the GPU draws it: x, y, texel u, v and 1/w per
 * vertex. The vertex carries u * rw and rw, both interpolated without perspective, and the shader
 * divides at each pixel centre the triangle covers. */
static int s2d_tri_differs(const float x[3], const float y[3], const float u[3], const float v[3], const float rw[3],
                           int *covered) {
    float xmin = x[0], xmax = x[0], ymin = y[0], ymax = y[0];
    for (int i = 1; i < 3; i++) {
        xmin = fminf(xmin, x[i]); xmax = fmaxf(xmax, x[i]);
        ymin = fminf(ymin, y[i]); ymax = fmaxf(ymax, y[i]);
    }
    const double det = (double)(x[1] - x[0]) * (y[2] - y[0]) - (double)(x[2] - x[0]) * (y[1] - y[0]);
    int d = 0, n = 0;
    for (int py = (int)floorf(ymin); py < (int)ceilf(ymax); py++)
        for (int px = (int)floorf(xmin); px < (int)ceilf(xmax); px++) {
            const double cx = px + 0.5, cy = py + 0.5;
            const double l1 = ((cx - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (cy - y[0])) / det;
            const double l2 = ((x[1] - x[0]) * (cy - y[0]) - (cx - x[0]) * (y[1] - y[0])) / det;
            const double l0 = 1.0 - l1 - l2;
            if (l0 < 0.0 || l1 < 0.0 || l2 < 0.0) continue;
            const float w = (float)(l0 * rw[0] + l1 * rw[1] + l2 * rw[2]);
            const float su = (float)(l0 * u[0] * rw[0] + l1 * u[1] * rw[1] + l2 * u[2] * rw[2]);
            const float sv = (float)(l0 * v[0] * rw[0] + l1 * v[1] * rw[1] + l2 * v[2] * rw[2]);
            n++;
            if (!s2d_rules_agree(su / w) || !s2d_rules_agree(sv / w)) d++;
        }
    if (covered) *covered = n;
    return d;
}

static void test_smart2d(void) {
    /* sprites */
    CHECK(nk_smart2d_sprite(10, 10, 26, 26, 0, 0, 16, 16), "smart2d: 1:1 sprite");
    CHECK(nk_smart2d_sprite(10, 10, 26, 30, 32, 8, 48, 28), "smart2d: 1:1 sprite at a texel offset");
    CHECK(nk_smart2d_sprite(10, 10, 26, 26, 16, 0, 0, 16), "smart2d: 1:1 sprite mirrored in u");
    CHECK(!nk_smart2d_sprite(10, 10, 42, 42, 0, 0, 16, 16), "smart2d: a 2x magnified sprite is not 1:1");
    CHECK(!nk_smart2d_sprite(10, 10, 18, 18, 0, 0, 16, 16), "smart2d: a minified sprite is not 1:1");
    CHECK(!nk_smart2d_sprite(10, 10, 26, 26, 0.5f, 0, 16.5f, 16), "smart2d: a half-texel offset is not pixel-mapped");
    CHECK(!nk_smart2d_sprite(10, 10, 10, 26, 0, 0, 0, 16), "smart2d: an empty sprite");
    /* The whole span, not the slope: 480 pixels over 487 texels is within 1/64 of 1:1 per pixel
     * but 7 texels off at the far edge. The edge of the tolerance is pinned on both sides. */
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 487, 16), "smart2d: 480 pixels over 487 texels is not 1:1");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 480, 0, 0, 16, 487), "smart2d: 480 rows over 487 texels is not 1:1");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480.5f, 16), "smart2d: half a texel of drift over the span");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480.03125f, 16), "smart2d: 1/32 texel of drift over the span");
    CHECK(nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480.0078125f, 16), "smart2d: 1/128 texel of drift is within it");
    CHECK(nk_smart2d_sprite(0, 0, 480, 272, 0, 0, 480, 272), "smart2d: a full-screen 1:1 sprite");
    CHECK(nk_smart2d_sprite(0, 0, 480, 16, 480, 0, 0, 16), "smart2d: a full-width sprite mirrored in u");
    /* triangles: a through-mode quad's halves */
    CHECK(tri(10, 10, 0, 0, 26, 10, 16, 0, 10, 26, 0, 16, 1, 1, 1) &&
          tri(26, 10, 16, 0, 26, 26, 16, 16, 10, 26, 0, 16, 1, 1, 1), "smart2d: 1:1 triangle pair");
    CHECK(tri(10, 10, 16, 16, 26, 10, 0, 16, 10, 26, 16, 0, 1, 1, 1), "smart2d: 1:1 triangle flipped on both axes");
    CHECK(tri(10, 10, 0, 0, 26, 10, 16, 0, 10, 26, 0, 16, 0.5f, 0.5f, 0.5f), "smart2d: 1:1 triangle, equal 1/w");
    /* 3D: perspective, rotation, scale */
    CHECK(!tri(10, 10, 0, 0, 26, 10, 16, 0, 10, 26, 0, 16, 1.0f, 0.5f, 0.25f), "smart2d: a perspective triangle");
    CHECK(!tri(10, 10, 0, 0, 26, 10, 0, 16, 10, 26, 16, 0, 1, 1, 1), "smart2d: a rotated triangle (u along y)");
    CHECK(!tri(10, 10, 0, 0, 42, 10, 16, 0, 10, 42, 0, 16, 1, 1, 1), "smart2d: a magnified triangle");
    CHECK(!tri(100, 40, 3.2f, 7.1f, 180, 60, 40.9f, 2.0f, 120, 150, 11.4f, 63.0f, 0.02f, 0.015f, 0.03f),
          "smart2d: a 3D triangle");
    CHECK(!tri(10, 10, 0.5f, 0, 26, 10, 16.5f, 0, 10, 26, 0.5f, 16, 1, 1, 1), "smart2d: a half-texel triangle");
    CHECK(!tri(10, 10, 0, 0, 26, 10, 16, 0, 26, 10, 16, 0, 1, 1, 1), "smart2d: a degenerate triangle");
    /* The drift over the triangle's box: a full-width quad half over 487 texels, and the edge. */
    CHECK(!tri(0, 0, 0, 0, 480, 0, 487, 0, 0, 272, 0, 272, 1, 1, 1), "smart2d: a 480-pixel triangle over 487 texels");
    CHECK(!tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 272, 0, 272.5f, 1, 1, 1), "smart2d: half a texel of drift in v");
    CHECK(!tri(0, 0, 0, 0, 480, 0, 480, 4, 0, 272, 0, 272, 1, 1, 1), "smart2d: a shear of 4 texels across the box");
    CHECK(tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 272, 0, 272, 1, 1, 1) &&
          tri(480, 0, 480, 0, 480, 272, 480, 272, 0, 272, 0, 272, 1, 1, 1), "smart2d: a full-screen 1:1 triangle pair");
    CHECK(tri(300, 200, 40, 8, 316, 200, 56, 8, 300, 216, 40, 24, 1, 1, 1),
          "smart2d: a 1:1 triangle far from the origin");
    /* Just below the lattice. psp.frag's linear rule floors, so a pixel centre's coordinate even
     * 1/4096 below a texel centre takes 1/16 of the texel before while nearest takes the texel:
     * at 1x the two frames differ. Each of these was accepted before (16 of 16, or 472 of 480,
     * pixels changed) and is refused. Just above is safe and stays accepted. */
    const float q = 1.0f / 128.0f, s64 = 1.0f / 64.0f;
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, -q, 0, 16 - q, 16), "smart2d: u0 1/128 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, -s64, 0, 16 - s64, 16), "smart2d: u0 1/64 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, 0, -q, 16, 16 - q), "smart2d: v0 1/128 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480 - q, 16), "smart2d: 480 pixels over 480 - 1/128 texels");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480 - s64, 16), "smart2d: 480 pixels over 480 - 1/64 texels");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 480, 0, 0, 16, 480 - q), "smart2d: 480 rows over 480 - 1/128 texels");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 480 - q, 0, 0, 16), "smart2d: mirrored, from 480 - 1/128");
    CHECK(!nk_smart2d_sprite(100, 0, 116, 16, 10 - 0.01f, 0, 26 - 0.01f, 16), "smart2d: edge 10 - 1/100 at x = 100");
    CHECK(!tri(10, 10, -q, 0, 26, 10, 16 - q, 0, 10, 26, -q, 16, 1, 1, 1), "smart2d: a triangle 1/128 below in u");
    CHECK(!tri(0, 0, 0, 0, 480, 0, 480 - q, 0, 0, 272, 0, 272, 1, 1, 1), "smart2d: a triangle over 480 - 1/128 texels");
    CHECK(!tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 272, 0, 272 - q, 1, 1, 1), "smart2d: a triangle over 272 - 1/128 rows");
    CHECK(nk_smart2d_sprite(0, 0, 16, 16, q, 0, 16 + q, 16), "smart2d: u0 1/128 above the lattice");
    CHECK(nk_smart2d_sprite(0, 0, 480, 16, s64, 0, 480 + 2 * s64, 16), "smart2d: 1/64 above, drifting 1/64 more");
    CHECK(tri(10, 10, q, 0, 26, 10, 16 + q, 0, 10, 26, q, 16, 1, 1, 1), "smart2d: a triangle 1/128 above in u");
    /* The lower bound itself. The shader's rounding lifts at most 1/8192 onto a centre, and that
     * margin is left whole for a host's interpolation error, so the test allows only its own float
     * rounding below a centre (1/65536). -1/4096 would change every pixel at 1x; -1/16384 is inside
     * the rounding but would leave a host at u >= 512 one or two float steps. Both refused, at the
     * first and the last pixel centre, on both axes, mirrored and for a triangle. */
    const float b4 = 1.0f / 4096.0f, b16 = 1.0f / 16384.0f, in = 1.0f / 131072.0f;
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, -b4, 0, 16 - b4, 16), "smart2d: u0 1/4096 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, 0, -b4, 16, 16 - b4), "smart2d: v0 1/4096 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 480, 16, 0, 0, 480 - b4, 16), "smart2d: the last centre about 1/4096 below");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 480, 0, 0, 16, 480 - b4), "smart2d: the last row about 1/4096 below");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, 16 - b4, 0, -b4, 16), "smart2d: mirrored, 1/4096 below");
    CHECK(!tri(10, 10, -b4, 0, 26, 10, 16 - b4, 0, 10, 26, -b4, 16, 1, 1, 1), "smart2d: a triangle 1/4096 below in u");
    CHECK(!tri(10, 10, 0, -b4, 26, 10, 16, -b4, 10, 26, 0, 16 - b4, 1, 1, 1), "smart2d: a triangle 1/4096 below in v");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, -b16, 0, 16 - b16, 16), "smart2d: u0 1/16384 below the lattice");
    CHECK(!nk_smart2d_sprite(0, 0, 16, 16, 0, -b16, 16, 16 - b16), "smart2d: v0 1/16384 below the lattice");
    CHECK(nk_smart2d_sprite(0, 0, 16, 16, -in, 0, 16 - in, 16) && s2d_span_differs(16, -in, 16 - in) == 0,
          "smart2d: u0 1/131072 below (float rounding) is accepted and reads whole texels");
    CHECK(s2d_span_differs(16, -b4, 16 - b4) == 16, "smart2d: the model does not see u0 1/4096 below change 16 pixels");
    /* Transform mode: 1/w must be equal at all three vertices, bit for bit. The shader divides by
     * the interpolated 1/w at each pixel, so a difference bows the map between the vertices, where
     * the corner checks do not look: the reviewer's draw, 7.2e-7 apart over 480 texels and 3/65536
     * below the lattice, changes pixels under the GPU's own per-pixel division. One float step
     * apart is refused even on the lattice. */
    {
        const float o = -3.0f / 65536.0f, r1 = 1.0f + 6.0f * 0x1p-23f;
        const float px[3] = { 0, 480, 0 }, py[3] = { 0, 0, 16 }, pu[3] = { 480 + o, o, 480 + o }, pv[3] = { 0, 0, 16 };
        const float prw[3] = { 1, r1, 1 };
        int cov = 0;
        const int bow = s2d_tri_differs(px, py, pu, pv, prw, &cov);
        CHECK(!tri(0, 0, 480 + o, 0, 480, 0, o, 0, 0, 16, 480 + o, 16, 1, r1, 1) && bow > 0,
              "smart2d: the bowed transform-mode triangle (%d of %d pixels change) was accepted, or the model "
              "sees no change", bow, cov);
        const float step = nextafterf(1.0f, 2.0f);
        CHECK(!tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 16, 0, 16, 1, step, 1),
              "smart2d: a triangle whose 1/w differ by one float step");
        CHECK(!tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 16, 0, 16, step, 1, 1),
              "smart2d: a triangle whose first 1/w differs by one float step");
        CHECK(tri(0, 0, 0, 0, 480, 0, 480, 0, 0, 16, 0, 16, 0.25f, 0.25f, 0.25f),
              "smart2d: a triangle with equal 1/w of 0.25");
    }
    /* The property, against the shader's own rules: across offsets and drifts on either side of the
     * lattice, both directions and both axes, every draw the classifier accepts reads the same texel
     * under both filters at every pixel. */
    /* Two grids: offsets and drifts in steps of 1/512, and in steps of 1/65536 within 1/2048 of the
     * lattice, where the lower bound decides. A triangle is checked with the GPU's per-pixel
     * division (s2d_tri_differs), a sprite along its span. */
    int accepted = 0, off_lattice = 0, below = 0, bad = 0;
    char first_bad[96] = "";
    static const int ns[] = { 16, 480 };
    for (int grid = 0; grid < 2; grid++)
        for (int ni = 0; ni < 2; ni++)
            for (int ei = -32; ei <= 32; ei++)
                for (int di = -16; di <= 16; di++)
                    for (int dir = 0; dir < 2; dir++)
                        for (int kind = 0; kind < 3; kind++) {
                            const int n = ns[ni];
                            const float g = grid ? 65536.0f : 512.0f, b = grid ? 0.0f : 10.0f;
                            const float e = (float)ei / g, dd = (float)di / g;
                            const float u0 = dir ? b + (float)n + e : b + e;
                            const float u1 = dir ? b + e - dd : b + (float)n + e + dd;
                            int ok, differ;
                            if (kind == 0) ok = nk_smart2d_sprite(0, 0, (float)n, 16, u0, 0, u1, 16);
                            else if (kind == 1) ok = nk_smart2d_sprite(0, 0, 16, (float)n, 0, u0, 16, u1);
                            else ok = tri(0, 0, u0, 0, (float)n, 0, u1, 0, 0, 16, u0, 16, 1, 1, 1);
                            if (!ok) continue;
                            if (kind < 2) {
                                differ = s2d_span_differs(n, u0, u1);
                            } else {
                                const float tx[3] = { 0, (float)n, 0 }, ty[3] = { 0, 0, 16 };
                                const float tu[3] = { u0, u1, u0 }, tv[3] = { 0, 0, 16 }, trw[3] = { 1, 1, 1 };
                                differ = s2d_tri_differs(tx, ty, tu, tv, trw, NULL);
                            }
                            accepted++;
                            if (ei || di) off_lattice++;
                            if (e < 0.0f || (dir ? e - dd : e + dd) < 0.0f) below++;
                            if (differ && !bad++)
                                snprintf(first_bad, sizeof(first_bad), "kind %d n %d u %.7f..%.7f: %d pixels", kind,
                                         n, (double)u0, (double)u1, differ);
                        }
    CHECK(bad == 0 && off_lattice > 0 && below > 0, "smart2d: %d accepted draws (%d off the lattice, %d with a centre "
          "below it) change the frame at 1x; first: %s", bad, off_lattice, below, first_bad);
    if (!s_fail) printf("tex scale selftest: PASS smart2d sprites and triangles; %d accepted draws (%d off the lattice, "
                        "%d with an end just below it) read one texel per pixel under both filters\n", accepted,
                        off_lattice, below);
}

/* ---- soft shadows ------------------------------------------------------------------------ */

/* Texel (x, y) of a row-major image `w` texels wide, as a size_t: widened before the product. */
static size_t soft_at(int y, int w, int x) { return (size_t)y * (size_t)w + (size_t)x; }

/* A synthetic hard-edged disc of side n (centre between the middle texels): alpha 255 inside
 * radius r0, a rim of 200 to r1, a last ring of 48 to r2 and 0 outside, radii in texels times two
 * (q = (2x - n + 1)^2 + (2y - n + 1)^2 is four times the squared distance). The levels are the
 * test's own. R, G and B vary over the texture so the colour upscale is checked too. */
static void soft_disc(uint32_t *t, int n, int r0, int r1, int r2) {
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) {
            const int dx = 2 * x - n + 1, dy = 2 * y - n + 1, q = dx * dx + dy * dy;
            const uint32_t a = q < r0 * r0 ? 255u : q < r1 * r1 ? 200u : q < r2 * r2 ? 48u : 0u;
            t[soft_at(y, n, x)] = (a << 24) | (0x40u << 16) | ((uint32_t)(9 * y) << 8) | (uint32_t)(19 * x);
        }
}

/* The reference, written apart from tex_scale.c: each output texel's blur window summed directly
 * in two dimensions, each bilinear tap found by an offset division, one rounding at the end. */
static int ref_tap(int i, int f, int n, int *b, int *wb) {
    const int d = 2 * f, t = 2 * i + 1 - f + 64 * d;   /* shifted to stay non-negative */
    int a = t / d - 64;
    *wb = t % d;
    *b = a + 1;
    if (*b > n - 1) *b = n - 1;
    if (*b < 0) *b = 0;
    if (a < 0) a = 0;
    if (a > n - 1) a = n - 1;
    return a;
}

static uint32_t ref_bilinear(const uint32_t *t, int w, int h, int f, int x, int y, int ch) {
    int xb, wx, yb, wy;
    const int xa = ref_tap(x, f, w, &xb, &wx), ya = ref_tap(y, f, h, &yb, &wy), d = 2 * f;
    const int sh = 8 * ch;
    const uint32_t c00 = (t[soft_at(ya, w, xa)] >> sh) & 0xFFu, c01 = (t[soft_at(ya, w, xb)] >> sh) & 0xFFu;
    const uint32_t c10 = (t[soft_at(yb, w, xa)] >> sh) & 0xFFu, c11 = (t[soft_at(yb, w, xb)] >> sh) & 0xFFu;
    return (uint32_t)((d - wy) * (d - wx)) * c00 + (uint32_t)((d - wy) * wx) * c01 +
           (uint32_t)(wy * (d - wx)) * c10 + (uint32_t)(wy * wx) * c11;
}

static uint32_t ref_soft_texel(const uint32_t *t, int w, int h, int f, int e, int x, int y) {
    const int ow = w * f, oh = h * f, r = e * f, k = 2 * r + 1, dd = 4 * f * f;
    uint32_t out = 0;
    for (int ch = 0; ch < 3; ch++)
        out |= ((ref_bilinear(t, w, h, f, x, y, ch) + (uint32_t)dd / 2u) / (uint32_t)dd) << (8 * ch);
    uint64_t sum = 0;
    for (int j = y - r; j <= y + r; j++)
        for (int i = x - r; i <= x + r; i++)
            sum += ref_bilinear(t, w, h, f, i < 0 ? 0 : i >= ow ? ow - 1 : i, j < 0 ? 0 : j >= oh ? oh - 1 : j, 3);
    const uint64_t den = (uint64_t)dd * (uint64_t)k * (uint64_t)k;
    return out | (uint32_t)((sum + den / 2u) / den) << 24;
}

/* Alpha of output row `row`, from the centre (column `c0`) outward to the left edge: non-increasing
 * when the edge is a ramp, and the number of distinct values and the largest step. */
static int soft_row_ramp(const uint32_t *o, int ow, int row, int c0, int *levels, int *jump) {
    int prev = 256, mono = 1, seen[256] = {0};
    *levels = 0;
    *jump = 0;
    for (int x = c0; x >= 0; x--) {
        const int a = (int)(o[soft_at(row, ow, x)] >> 24);
        if (a > prev) mono = 0;
        if (prev != 256 && prev - a > *jump) *jump = prev - a;
        if (!seen[a]++) (*levels)++;
        prev = a;
    }
    return mono;
}

/* The box blur nk_tex_soften_alpha_edge is defined as: every window summed texel by texel. */
static void soften_reference(const uint32_t *src, uint32_t w, uint32_t h, uint32_t f, uint32_t e, uint32_t *dst) {
    const uint32_t ow = w * f, oh = h * f, d = 2u * f, dd = d * d;
    const int32_t r = (int32_t)(e * f);
    const uint32_t k = 2u * (uint32_t)r + 1u;
    uint32_t *up = (uint32_t *)malloc(sizeof(uint32_t) * ow * oh), *hs = (uint32_t *)malloc(sizeof(uint32_t) * ow * oh);
    if (!up || !hs) { free(up); free(hs); return; }
    /* The bilinear alpha times dd and the colour come from the production pass with the narrowest
     * blur, whose rows and columns this reference does not need: it recomputes the alpha below. */
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            /* soft_axis: texel-centre mapping, as tex_scale.c computes it */
            const int32_t ty = (int32_t)(2u * y + 1u) - (int32_t)f, tx = (int32_t)(2u * x + 1u) - (int32_t)f;
            int32_t y0 = ty < 0 ? -1 : ty / (int32_t)d, x0 = tx < 0 ? -1 : tx / (int32_t)d;
            const uint32_t wy = (uint32_t)(ty - y0 * (int32_t)d), wx = (uint32_t)(tx - x0 * (int32_t)d);
            const int32_t y1 = y0 + 1 > (int32_t)h - 1 ? (int32_t)h - 1 : y0 + 1, x1 = x0 + 1 > (int32_t)w - 1 ? (int32_t)w - 1 : x0 + 1;
            if (y0 < 0) y0 = 0;
            if (x0 < 0) x0 = 0;
            const uint32_t a00 = src[y0 * w + x0] >> 24, a01 = src[y0 * w + x1] >> 24;
            const uint32_t a10 = src[y1 * w + x0] >> 24, a11 = src[y1 * w + x1] >> 24;
            up[y * ow + x] = (d - wy) * ((d - wx) * a00 + wx * a01) + wy * ((d - wx) * a10 + wx * a11);
        }
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t sum = 0;
            for (int32_t i = -r; i <= r; i++) {
                int32_t c = (int32_t)x + i;
                c = c < 0 ? 0 : (c >= (int32_t)ow ? (int32_t)ow - 1 : c);
                sum += up[y * ow + (uint32_t)c];
            }
            hs[y * ow + x] = sum;
        }
    const uint32_t den = dd * k * k;
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            uint32_t sum = 0;
            for (int32_t i = -r; i <= r; i++) {
                int32_t c = (int32_t)y + i;
                c = c < 0 ? 0 : (c >= (int32_t)oh ? (int32_t)oh - 1 : c);
                sum += hs[(uint32_t)c * ow + x];
            }
            dst[y * ow + x] = (sum + den / 2u) / den;
        }
    free(up);
    free(hs);
}

static void test_soften(void) {
    enum { SN = 12, BN = 40 };
    static uint32_t small[SN * SN], big[BN * BN];
    static uint32_t out[(BN * 4) * (BN * 4)], again[(BN * 4) * (BN * 4)];
    soft_disc(small, SN, 6, 8, 9);
    soft_disc(big, BN, 22, 25, 27);

    /* Bounds: refused, and the output untouched. */
    {
        static const struct { uint32_t w, h, f, e; } bad[] = {
            {SN, SN, 1, 1}, {SN, SN, 5, 1}, {SN, SN, 4, 0}, {SN, SN, 4, 5},
            {0, SN, 4, 1}, {SN, 0, 4, 1}, {65, 1, 4, 1}, {1, 65, 4, 1},
        };
        for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
            for (int j = 0; j < 16; j++) out[j] = 0xDEADBEEFu;
            CHECK(nk_tex_soften_alpha_edge(small, bad[i].w, bad[i].h, bad[i].f, bad[i].e, out) == 0 &&
                  out[0] == 0xDEADBEEFu && out[15] == 0xDEADBEEFu,
                  "soften: %ux%u factor %u edge %u is not refused, or the output was written",
                  bad[i].w, bad[i].h, bad[i].f, bad[i].e);
        }
        CHECK(nk_tex_soften_alpha_edge(NULL, SN, SN, 4, 1, out) == 0, "soften: a NULL source is not refused");
        /* The largest texture has buffers of its own size: 64x64 in, 256x256 out. */
        static uint32_t max_src[64 * 64], max_out[(64 * 4) * (64 * 4)];
        soft_disc(max_src, 64, 36, 40, 42);
        CHECK(nk_tex_soften_alpha_edge(max_src, 64, 64, 4, 4, max_out) == 1 &&
              nk_tex_soften_alpha_edge(big, 1, 1, 2, 1, out) == 1,
              "soften: 64x64 at factor 4 edge 4, or 1x1 at factor 2 edge 1, is refused");
    }

    /* Exact texels of the 12x12 disc at factor 4, edge 1: every texel equals the reference, and
     * the alpha of output row 23 (through the centre) is pinned. */
    {
        static const uint8_t k_row23[48] = {
            0, 0, 3, 11, 25, 44, 67, 92, 118, 146, 174, 199, 219, 234, 243, 248,
            252, 254, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 254, 252,
            248, 243, 234, 219, 199, 174, 146, 118, 92, 67, 44, 25, 11, 3, 0, 0,
        };
        int bad = 0, bx = 0, by = 0;
        CHECK(nk_tex_soften_alpha_edge(small, SN, SN, 4, 1, out) == 1, "soften: the 12x12 disc is refused");
        for (int y = 0; y < SN * 4; y++)
            for (int x = 0; x < SN * 4; x++)
                if (out[soft_at(y, SN * 4, x)] != ref_soft_texel(small, SN, SN, 4, 1, x, y) && !bad++) { bx = x; by = y; }
        CHECK(bad == 0, "soften: %d texels of the 12x12 disc differ from the reference; first (%d, %d) %08x, want %08x",
              bad, bx, by, out[soft_at(by, SN * 4, bx)], ref_soft_texel(small, SN, SN, 4, 1, bx, by));
        int row_ok = 1;
        for (int x = 0; x < SN * 4; x++) row_ok &= (out[soft_at(23, SN * 4, x)] >> 24) == k_row23[x];
        if (!row_ok) {
            fprintf(stderr, "soften: row 23 alpha:");
            for (int x = 0; x < SN * 4; x++) fprintf(stderr, "%s%u", x ? ", " : " ", out[soft_at(23, SN * 4, x)] >> 24);
            fputc('\n', stderr);
        }
        CHECK(row_ok, "soften: row 23 of the 12x12 disc is not the pinned row");
        printf("tex scale selftest: soft row 23 (12x12 disc, factor 4, edge 1), alpha:");
        for (int x = 0; x < SN * 4; x++) printf("%s%u", x ? "," : " ", out[soft_at(23, SN * 4, x)] >> 24);
        printf("\n");
    }

    /* The 40x40 disc at every factor and edge: interior, mass, ramp and determinism. The ramp is
     * measured against the hard edge's own centre row. */
    int checked_in = 0, checked_out = 0, hard_levels = 0, hard_jump = 0;
    CHECK(soft_row_ramp(big, BN, BN / 2, BN / 2 - 1, &hard_levels, &hard_jump) && hard_levels == 4,
          "soften: the hard disc's centre row is not a 4-level step (%d levels)", hard_levels);
    for (uint32_t f = NK_TEX_SOFT_FACTOR_MIN; f <= NK_TEX_SOFT_FACTOR_MAX; f++)
        for (uint32_t e = NK_TEX_SOFT_EDGE_MIN; e <= NK_TEX_SOFT_EDGE_MAX; e++) {
            const int ow = BN * (int)f, oh = ow, reach = (int)e + 1;
            CHECK(nk_tex_soften_alpha_edge(big, BN, BN, f, e, out) == 1, "soften: factor %u edge %u is refused", f, e);
            CHECK(nk_tex_soften_alpha_edge(big, BN, BN, f, e, again) == 1 &&
                  memcmp(out, again, sizeof(uint32_t) * (size_t)ow * (size_t)oh) == 0,
                  "soften: factor %u edge %u differs between two runs", f, e);
            int interior_bad = 0;
            for (int y = 0; y < oh; y++)
                for (int x = 0; x < ow; x++) {
                    const int sx = x / (int)f, sy = y / (int)f;
                    const uint32_t a = big[soft_at(sy, BN, sx)] >> 24;
                    int flat = 1;
                    for (int j = sy - reach; j <= sy + reach && flat; j++)
                        for (int i = sx - reach; i <= sx + reach && flat; i++) {
                            const int cj = j < 0 ? 0 : j >= BN ? BN - 1 : j, ci = i < 0 ? 0 : i >= BN ? BN - 1 : i;
                            flat = (big[soft_at(cj, BN, ci)] >> 24) == a;
                        }
                    if (!flat) continue;
                    if (a == 255u) checked_in++; else checked_out++;
                    if ((out[soft_at(y, ow, x)] >> 24) != a) interior_bad++;
                }
            CHECK(interior_bad == 0, "soften: factor %u edge %u: %d flat texels lost their alpha", f, e, interior_bad);
            uint64_t src_mass = 0, out_mass = 0;
            for (int i = 0; i < BN * BN; i++) src_mass += big[i] >> 24;
            for (int i = 0; i < ow * oh; i++) out_mass += out[i] >> 24;
            const int64_t diff = (int64_t)out_mass - (int64_t)(src_mass * f * f);
            CHECK((diff < 0 ? -diff : diff) * 2 <= (int64_t)ow * oh,
                  "soften: factor %u edge %u: alpha mass %llu, want %llu within %d", f, e,
                  (unsigned long long)out_mass, (unsigned long long)(src_mass * f * f), ow * oh / 2);
            int levels = 0, jump = 0;
            const int mono = soft_row_ramp(out, ow, oh / 2, ow / 2 - 1, &levels, &jump);
            CHECK(mono && levels > hard_levels && jump < hard_jump, "soften: factor %u edge %u: the centre row is "
                  "not a ramp (monotone %d, %d levels, largest step %d; the hard edge has %d levels and a step of %d)",
                  f, e, mono, levels, jump, hard_levels, hard_jump);
            if (f == NK_TEX_SOFT_FACTOR && e == 2u)
                printf("tex scale selftest: soft 40x40 disc factor 4 edge 2: mass %llu vs %llu (bound %d), "
                       "centre row %d levels, largest step %d (hard edge %d, %d)\n", (unsigned long long)out_mass,
                       (unsigned long long)(src_mass * f * f), ow * oh / 2, levels, jump, hard_levels, hard_jump);
        }
    CHECK(checked_in > 0 && checked_out > 0, "soften: the interior rule checked %d inside and %d outside texels",
          checked_in, checked_out);
    /* The blur's running sums equal the windows summed texel by texel, on random alpha at every
     * factor and edge, the largest texture included (whose windows reach past both ends). */
    {
        static const uint32_t dims[][2] = { {1, 1}, {3, 7}, {12, 12}, {NK_TEX_SOFT_MAX_DIM, NK_TEX_SOFT_MAX_DIM} };
        static uint32_t rnd[NK_TEX_SOFT_MAX_DIM * NK_TEX_SOFT_MAX_DIM];
        static uint32_t ref[(NK_TEX_SOFT_MAX_DIM * 4) * (NK_TEX_SOFT_MAX_DIM * 4)];
        static uint32_t got[(NK_TEX_SOFT_MAX_DIM * 4) * (NK_TEX_SOFT_MAX_DIM * 4)];
        uint32_t seed = 4242u;
        int windows = 0;
        for (size_t di = 0; di < sizeof(dims) / sizeof(dims[0]); di++)
            for (uint32_t f = NK_TEX_SOFT_FACTOR_MIN; f <= NK_TEX_SOFT_FACTOR_MAX; f++)
                for (uint32_t e = NK_TEX_SOFT_EDGE_MIN; e <= NK_TEX_SOFT_EDGE_MAX; e++) {
                    const uint32_t w = dims[di][0], h = dims[di][1];
                    for (uint32_t i = 0; i < w * h; i++) rnd[i] = lcg(&seed) | ((lcg(&seed) & 0xFFu) << 24);
                    const int ok = nk_tex_soften_alpha_edge(rnd, w, h, f, e, got);
                    soften_reference(rnd, w, h, f, e, ref);
                    uint32_t bad = w * f * h * f;
                    for (uint32_t i = 0; ok && i < w * f * h * f && bad == w * f * h * f; i++)
                        if ((got[i] >> 24) != ref[i]) bad = i;
                    CHECK(ok && bad == w * f * h * f, "soften: %ux%u factor %u edge %u: alpha at %u is %u, the "
                          "texel-by-texel window gives %u", w, h, f, e, bad, ok && bad < w * f * h * f ? got[bad] >> 24 : 0u,
                          bad < w * f * h * f ? ref[bad] : 0u);
                    windows++;
                }
        if (!s_fail) printf("tex scale selftest: PASS soften running sums equal the texel-by-texel windows (%d "
                            "sizes, factors and edges)\n", windows);
    }
    if (!s_fail)
        printf("tex scale selftest: PASS soften exact 12x12 disc, interior (%d inside, %d outside texels), mass, "
               "ramp, determinism, bounds\n", checked_in, checked_out);
}

static int hex_eq(const uint8_t d[32], const char *hex) {
    for (int i = 0; i < 32; i++) {
        unsigned v = 0;
        if (sscanf(hex + 2 * i, "%2x", &v) != 1 || v != d[i]) return 0;
    }
    return 1;
}

static void test_soft_digest(void) {
    uint8_t mac[32], other[32], key[131];
    /* RFC 4231 test cases 1, 2 and 6. */
    {
        memset(key, 0x0b, 20);
        const uint8_t *part[1] = { (const uint8_t *)"Hi There" };
        const size_t len[1] = { 8 };
        sr_vfpu_hmac_sha256(key, 20, part, len, 1, mac);
        CHECK(hex_eq(mac, "b0344c61d8db38535ca8afceaf0bf12b881dc200c9833da726e9376c2e32cff7"), "hmac: RFC 4231 case 1");
    }
    {
        const uint8_t *part[3] = { (const uint8_t *)"what do ya", (const uint8_t *)" want for ",
                                   (const uint8_t *)"nothing?" };
        const size_t len[3] = { 10, 10, 8 };   /* the message in three pieces */
        sr_vfpu_hmac_sha256((const uint8_t *)"Jefe", 4, part, len, 3, mac);
        CHECK(hex_eq(mac, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843"), "hmac: RFC 4231 case 2, split");
    }
    {
        memset(key, 0xaa, sizeof(key));
        const char *m = "Test Using Larger Than Block-Size Key - Hash Key First";
        const uint8_t *part[1] = { (const uint8_t *)m };
        const size_t len[1] = { strlen(m) };
        sr_vfpu_hmac_sha256(key, sizeof(key), part, len, 1, mac);
        CHECK(hex_eq(mac, "60e431591ee0b67f0d8a26aacbf5b77f8e0bc6213728c5140546040f0ee37f54"), "hmac: RFC 4231 case 6");
    }
    /* The match rule: key 00 01 .. 1f, a 2x1 texture of 0x44332211 and 0xFF000000. The digest is
     * pinned from Python's hmac over b"soft shadow texture v1\0" + u16le(2) + u16le(1) +
     * 11 22 33 44 00 00 00 ff. */
    uint8_t k32[32];
    for (int i = 0; i < 32; i++) k32[i] = (uint8_t)i;
    const uint32_t tex[2] = { 0x44332211u, 0xFF000000u };
    CHECK(nk_tex_soft_shadow_digest(k32, tex, 2, 1, mac) == 1 &&
          hex_eq(mac, "6259af8807b016b8212bfd7ed918982b72303aa2a138fec1deb09815437ac7cb"),
          "soft digest: the 2x1 synthetic texture's digest is not the pinned one");
    CHECK(nk_tex_soft_shadow_digest(k32, tex, 1, 2, other) == 1 && memcmp(mac, other, 32) != 0,
          "soft digest: the same texels as 1x2 give the same digest (the size is not in the message)");
    k32[0] ^= 1u;
    CHECK(nk_tex_soft_shadow_digest(k32, tex, 2, 1, other) == 1 && memcmp(mac, other, 32) != 0,
          "soft digest: another key gives the same digest");
    k32[0] ^= 1u;
    const uint32_t tex2[2] = { 0x44332211u, 0xFE000000u };
    CHECK(nk_tex_soft_shadow_digest(k32, tex2, 2, 1, other) == 1 && memcmp(mac, other, 32) != 0,
          "soft digest: another alpha gives the same digest");
    memset(other, 0x5a, sizeof(other));
    static uint32_t wide[65];
    CHECK(nk_tex_soft_shadow_digest(k32, wide, 65, 1, other) == 0 && other[0] == 0x5a &&
          nk_tex_soft_shadow_digest(k32, wide, 0, 1, other) == 0,
          "soft digest: a texture wider than 64 or of width 0 is hashed");
    if (!s_fail) printf("tex scale selftest: PASS soft-digest RFC 4231 cases 1, 2 (split), 6; match rule pinned\n");
}

/* SR_ACE_SHADOW_CANDIDATES's line and its once-per-content table. */
static void test_soft_candidates(void) {
    uint8_t k32[32], mac[32], other[32];
    char line[128];
    for (int i = 0; i < 32; i++) k32[i] = (uint8_t)i;
    const uint32_t tex[2] = { 0x44332211u, 0xFF000000u };
    CHECK(nk_tex_soft_shadow_digest(k32, tex, 2, 1, mac) == 1, "candidates: the pinned texture is not hashed");
    static const char want[] =
        "SOFT_SHADOW: candidate 2x1 digest=6259af8807b016b8212bfd7ed918982b72303aa2a138fec1deb09815437ac7cb";
    CHECK(nk_tex_soft_candidate_line(line, sizeof(line), 2, 1, mac) == strlen(want) && strcmp(line, want) == 0,
          "candidates: the line is '%s'", line);
    CHECK(nk_tex_soft_candidate_line(line, strlen(want), 2, 1, mac) == 0 && line[0] == '\0',
          "candidates: a line one byte too long for its buffer is written");
    CHECK(nk_tex_soft_candidate_line(line, sizeof(line), 64, 64, mac) > 0 &&
          strncmp(line, "SOFT_SHADOW: candidate 64x64 digest=", 36) == 0, "candidates: 64x64 reads '%s'", line);
    static NkTexSoftCandidates seen;
    seen.count = 0;
    memcpy(other, mac, 32);
    other[31] ^= 1u;
    CHECK(nk_tex_soft_candidate_first(&seen, mac) == 1 && nk_tex_soft_candidate_first(&seen, mac) == 0 &&
          nk_tex_soft_candidate_first(&seen, other) == 1 && seen.count == 2,
          "candidates: a content is not listed exactly once");
    seen.count = NK_TEX_SOFT_CANDIDATES_MAX;
    other[0] ^= 1u;
    CHECK(nk_tex_soft_candidate_first(&seen, other) == -1 && seen.count == NK_TEX_SOFT_CANDIDATES_MAX &&
          nk_tex_soft_candidate_first(&seen, mac) == 0, "candidates: a full table records a new digest");
    if (!s_fail) printf("tex scale selftest: PASS soft-shadow candidate line and once-per-content table\n");
}

/* The worker pool: the count rule's cells (every CPU but two, between the minimum and the maximum,
 * the minimum for an unknown count), the pool starting that many for this host, that many jobs
 * running at once, and every job's copy equal to its own scale on the calling thread whatever
 * worker made it. */
typedef struct {
    SDL_Mutex *mx;
    SDL_Condition *cv;
    int inside, peak, want;
} Overlap;
static void work_overlap(void *ctx) {
    Overlap *o = (Overlap *)ctx;
    SDL_LockMutex(o->mx);
    if (++o->inside > o->peak) o->peak = o->inside;
    SDL_BroadcastCondition(o->cv);
    /* Each job stays until `want` are inside together (or 5 s pass, which the check then fails). */
    const uint64_t end = SDL_GetTicks() + 5000u;
    while (o->peak < o->want && SDL_GetTicks() < end)
        (void)SDL_WaitConditionTimeout(o->cv, o->mx, 50);
    o->inside--;
    SDL_UnlockMutex(o->mx);
}

static void test_workers(void) {
    static const struct { int cpus, want; } cells[] = {
        {-1, NK_TEX_SCALE_WORKERS_MIN}, {0, NK_TEX_SCALE_WORKERS_MIN}, {1, NK_TEX_SCALE_WORKERS_MIN},
        {2, NK_TEX_SCALE_WORKERS_MIN}, {4, 2}, {5, 3}, {8, 6}, {10, NK_TEX_SCALE_WORKERS_MAX},
        {11, NK_TEX_SCALE_WORKERS_MAX}, {24, NK_TEX_SCALE_WORKERS_MAX}, {256, NK_TEX_SCALE_WORKERS_MAX},
    };
    for (size_t i = 0; i < sizeof(cells) / sizeof(cells[0]); i++)
        CHECK(nk_tex_scale_worker_count(cells[i].cpus) == cells[i].want, "workers: %d CPUs give %d workers, not %d",
              cells[i].cpus, nk_tex_scale_worker_count(cells[i].cpus), cells[i].want);

    const int cpus = SDL_GetNumLogicalCPUCores(), want = nk_tex_scale_worker_count(cpus);
    CHECK(nk_tex_scale_workers() == 0, "workers: %d before the first job", nk_tex_scale_workers());
    Overlap o = {SDL_CreateMutex(), SDL_CreateCondition(), 0, 0, want};
    CHECK(o.mx && o.cv, "workers: no mutex or condition");
    nk_tex_scale_set_hold(1);
    int queued = 0;
    for (int i = 0; i < want; i++) queued += nk_tex_scale_submit_work(work_overlap, &o, 0);
    CHECK(queued == want && nk_tex_scale_workers() == want, "workers: %d of %d jobs queued on %d workers (%d CPUs)",
          queued, want, nk_tex_scale_workers(), cpus);
    nk_tex_scale_set_hold(0);
    CHECK(nk_tex_scale_wait_work(work_overlap, 10000u), "workers: the overlapping jobs did not finish");
    void *ctx;
    int taken = 0;
    while (nk_tex_scale_take_work(work_overlap, &ctx)) taken++;
    CHECK(taken == want && o.peak == want, "workers: took %d jobs, %d ran at once, want %d", taken, o.peak, want);
    SDL_DestroyCondition(o.cv);
    SDL_DestroyMutex(o.mx);

    /* Every slot a distinct texture, released at once onto the pool: each copy is its own source's. */
    enum { W = 20, H = 12, F = 3 };
    static uint32_t src[NK_TEX_SCALE_QUEUE][W * H], want_px[W * H * F * F];
    uint32_t s = 99u;
    for (int j = 0; j < NK_TEX_SCALE_QUEUE; j++)
        for (int i = 0; i < W * H; i++) src[j][i] = 0xFF000000u | (lcg(&s) & 0x00F0F0F0u);
    nk_tex_scale_set_hold(1);
    queued = 0;
    for (int j = 0; j < NK_TEX_SCALE_QUEUE; j++) queued += nk_tex_scale_submit((uint64_t)j, 0u, src[j], W, H, F, j & 1, 0);
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    NkTexScaleResult r;
    int same = 0;
    taken = 0;
    while (nk_tex_scale_take(&r)) {
        taken++;
        if (r.serial < NK_TEX_SCALE_QUEUE) {
            nk_tex_scale_image(src[r.serial], W, H, F, (int)(r.serial & 1u), 0, want_px);
            same += memcmp(r.rgba, want_px, sizeof(want_px)) == 0;
        }
        nk_tex_scale_release(&r);
    }
    CHECK(queued == NK_TEX_SCALE_QUEUE && taken == queued && same == queued,
          "workers: %d queued, %d taken, %d equal to their own scale", queued, taken, same);
    nk_tex_scale_shutdown();
    CHECK(nk_tex_scale_workers() == 0, "workers: %d after shutdown", nk_tex_scale_workers());
    if (!s_fail) printf("tex scale selftest: PASS workers %d on %d CPUs ran at once, %d copies their own\n", want,
                        cpus, same);
}

/* ---- starts that fail, and a stop beside a work job that never finishes ------------------ */

/* A work job that holds its worker until the test lets it go. */
static SDL_Semaphore *s_block_started, *s_block_go, *s_block_done;
static void work_block(void *ctx) {
    (void)ctx;
    SDL_SignalSemaphore(s_block_started);
    SDL_WaitSemaphore(s_block_go);
    SDL_SignalSemaphore(s_block_done);
}
static SDL_Semaphore *s_stopped;
static int stop_thread(void *arg) {
    (void)arg;
    nk_tex_scale_shutdown();
    SDL_SignalSemaphore(s_stopped);
    return 0;
}

static void test_lifecycle(void) {
    /* A start whose condition variable cannot be made fails, and keeps nothing it made: every
     * later try starts clean instead of piling up mutexes and conditions. */
    nk_tex_scale_set_start_fault(NK_TEX_SCALE_FAULT_SYNC);
    int refused = 0;
    for (int i = 0; i < 3; i++) refused += !nk_tex_scale_can_submit(4, 4, 2);
    const int left = nk_tex_scale_sync_objects();
    nk_tex_scale_set_start_fault(NK_TEX_SCALE_FAULT_NONE);
    CHECK(refused == 3 && left == 0, "lifecycle: %d of 3 failed starts refused, %d mutexes and conditions left "
          "behind (want 3, 0)", refused, left);
    CHECK(nk_tex_scale_can_submit(4, 4, 2) && nk_tex_scale_sync_objects() == 3,
          "lifecycle: the start after the fault did not make its mutex and two conditions (%d)",
          nk_tex_scale_sync_objects());
    nk_tex_scale_shutdown();
    CHECK(nk_tex_scale_sync_objects() == 0, "lifecycle: %d mutexes and conditions alive after shutdown",
          nk_tex_scale_sync_objects());

    /* No worker could start: the caller scales. That fallback is the start's own; the next start
     * that has workers queues again (a held job stays queued, not scaled on the caller). */
    uint32_t tex[4 * 4];
    for (int i = 0; i < 16; i++) tex[i] = 0xFF000000u | (uint32_t)(i * 0x0A0503u);
    NkTexScaleResult r;
    nk_tex_scale_set_start_fault(NK_TEX_SCALE_FAULT_THREAD);
    const int fb_sub = nk_tex_scale_submit(1u, 0u, tex, 4, 4, 2, 1, 1);
    const int fb_workers = nk_tex_scale_workers();
    const int fb_took = nk_tex_scale_take(&r);
    nk_tex_scale_release(&r);
    nk_tex_scale_shutdown();
    nk_tex_scale_set_start_fault(NK_TEX_SCALE_FAULT_NONE);
    CHECK(fb_sub && fb_workers == 0 && fb_took, "lifecycle: with no worker the submit %d did not scale on the caller "
          "(%d workers, taken %d)", fb_sub, fb_workers, fb_took);
    nk_tex_scale_set_hold(1);
    const int sub = nk_tex_scale_submit(2u, 0u, tex, 4, 4, 2, 1, 1);
    const int held = !nk_tex_scale_take(&r);
    nk_tex_scale_release(&r);
    const int workers = nk_tex_scale_workers();
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    const int took = nk_tex_scale_take(&r) && r.serial == 2u;
    nk_tex_scale_release(&r);
    CHECK(sub && held && workers > 0 && took, "lifecycle: after a start with no worker, a start with %d workers "
          "still scaled on the caller (queued %d, held %d, taken %d)", workers, sub, held, took);

    /* The host-memory cap is broken only by a lone job: a job holding no bytes still occupies the
     * table, so a job past the cap is refused beside it. */
    nk_tex_scale_set_hold(1);
    WorkProbe zero = { 0, 0, 0 }, big = { 0, 0, 0 };
    const uint64_t over = ((uint64_t)NK_TEX_SCALE_HOST_MB << 20) + 1u;
    const int zero_in = nk_tex_scale_submit_work(work_probe, &zero, 0u);
    const int can_big = nk_tex_scale_can_submit_work(over);
    const int big_in = nk_tex_scale_submit_work(work_probe, &big, over);
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    void *ctx = NULL;
    while (nk_tex_scale_take_work(work_probe, &ctx)) {}
    CHECK(zero_in && !can_big && !big_in, "lifecycle: beside a 0-byte job a job past the cap was %s (can_submit %d)",
          big_in ? "taken" : "refused", can_big);

    /* A stop while a worker is inside a work job that does not finish returns without waiting for
     * it (a texture dump's write to a stalled drive must not hold the exit); the worker finishes
     * later on its own, and the next start runs as new. The 10 s bounds only catch a hang. */
    nk_tex_scale_set_sync(0);   /* on workers, whatever the cells above left */
    s_block_started = SDL_CreateSemaphore(0);
    s_block_go = SDL_CreateSemaphore(0);
    s_block_done = SDL_CreateSemaphore(0);
    s_stopped = SDL_CreateSemaphore(0);
    CHECK(s_block_started && s_block_go && s_block_done && s_stopped, "lifecycle: no semaphores");
    const int blocked = nk_tex_scale_submit_work(work_block, NULL, 64u) &&
                        SDL_WaitSemaphoreTimeout(s_block_started, 10000);
    SDL_Thread *stopper = blocked ? SDL_CreateThread(stop_thread, "nk-texscale-stop", NULL) : NULL;
    const int stop_returned = stopper && SDL_WaitSemaphoreTimeout(s_stopped, 10000);
    SDL_SignalSemaphore(s_block_go);
    const int job_done = SDL_WaitSemaphoreTimeout(s_block_done, 10000);
    if (stopper) SDL_WaitThread(stopper, NULL);
    if (!stop_returned) {
        /* The old stop joined the worker: it has returned now that the job did; take the job. */
        while (nk_tex_scale_take_work(work_block, &ctx)) {}
        nk_tex_scale_shutdown();
    }
    NkTexScaleStats st;
    nk_tex_scale_stats(&st);
    CHECK(blocked && stop_returned && job_done && st.workers_left == 1u && nk_tex_scale_workers() == 0,
          "lifecycle: the stop %s a worker inside a work job that does not finish (blocked %d, job done %d, "
          "%llu workers left)", stop_returned ? "returned beside" : "waited for", blocked, job_done,
          (unsigned long long)st.workers_left);
    const int restarted = nk_tex_scale_submit(3u, 0u, tex, 4, 4, 2, 1, 1);
    nk_tex_scale_wait_idle();
    const int retook = nk_tex_scale_take(&r) && r.serial == 3u;
    nk_tex_scale_release(&r);
    CHECK(restarted && retook && nk_tex_scale_workers() > 0, "lifecycle: the start after the stop did not scale "
          "(%d, %d)", restarted, retook);
    nk_tex_scale_shutdown();
    /* The stopped-on worker's semaphores stay: it may still be leaving the job when this returns. */
    if (!s_fail) printf("tex scale selftest: PASS lifecycle failed starts keep nothing, the no-worker fallback ends "
                        "with its start, the cap beside a 0-byte job, a stop beside a stuck job\n");
}

int main(void) {
    test_workers();
    test_soften();
    test_soft_digest();
    test_soft_candidates();
    test_golden();
    test_wrap_clamp();
    test_jobs();
    test_images();
    test_host_cap();
    test_host_peak();
    test_work();
    test_lifecycle();
    test_settings();
    test_smart2d();
    if (s_fail) return 1;
    puts("tex scale selftest: OK");
    return 0;
}
