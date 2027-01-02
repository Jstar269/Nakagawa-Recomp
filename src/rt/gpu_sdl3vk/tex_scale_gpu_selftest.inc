/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * tex_scale_gpu_selftest.inc - texture scaling and the smart 2D filter on ge_gpu.c's production
 * path (included by ge_gpu.c in the SR_GPU_TEXSCALE_SELFTEST build; mk/selftests.mk
 * gpu-texscale-selftest). Synthetic textures only. The cells:
 *   scaled-draw      a 1:1 sprite draws the xBRZ copy, sampled on the copy's own lattice;
 *   large            a 512x512 texture at 4x (16 MiB) uploads in bands and draws the copy;
 *   not-ready        a texture whose scale has not finished draws unscaled, without waiting;
 *   rewrite          a texture the guest rewrites draws unscaled until its own copy lands, then
 *                    the new copy; never the old one (the build with
 *                    NK_TEX_SCALE_MUTANT_SKIP_CONTENT_CHECK binds any copy and must fail here,
 *                    for that reason);
 *   clut             a CLUT texture is scaled after the palette lookup and again for a new
 *                    palette;
 *   budget           with room for two copies, a third texture stays unscaled while both are
 *                    in use; once they are idle it frees them, without waiting for a recording
 *                    still in flight, and they are destroyed once the GPU is past it (#2623); its
 *                    copy lands, and a freed texture's copy comes back on a later draw;
 *   budget-evicted   scaled textures evicted from the cache make room as soon as the GPU is done with
 *                    them, without a wait or a present in between (#5937);
 *   rtt              a render target sampled as a texture, bound directly or read back through
 *                    the cache, is never scaled, and its draws are byte-identical with
 *                    scaling on and off;
 *   onetoone         a 1:1 draw binds the unscaled texture even with a copy ready: without that
 *                    rule a cell of an atlas shows its neighbour at its edge (device pixels at a
 *                    render scale above 1), with it the draw is the unscaled one; a magnified
 *                    draw keeps the copy, identical with the rule on and off. The cells above
 *                    check copies through 1:1 sprites, so they run with the rule off;
 *   replace          a texture a synthetic replacement pack lists (texrepl.h, #1880) is drawn from the
 *                    pack's image from the draw that finds it, even at 1:1 with the 1:1 rule on; a rewrite to
 *                    unlisted content never draws the old image; an authentic start reads no pack;
 *   replace-size     images 2.5 times the texture, of another shape, the same size, smaller and ten times
 *                    larger are drawn over it texel for texel (#2580), and an image a [hashranges]
 *                    line gives part of the texture is drawn over that part, also where its side is
 *                    no power of two;
 *   replace-mips     a one-level texture the game filters linearly is drawn with its image's own mip
 *                    levels, the one the render scale asks for; filtered nearest, with level 0 alone;
 *   replace-chain    a texture the game mip-maps is replaced (#3397): each level of detail the game
 *                    selects, constant or automatic, shows that level of the pack's image, levels the
 *                    pack does not bring are made from its last one, and new bytes in any level retire
 *                    the copy; a texture whose levels do not halve is drawn as the game made it;
 *   replace-tiny     1x1 and 2x2 images whose pack lists a file for each of the game's levels, more than
 *                    the image has, are drawn, with their last level for the levels below it;
 *   replace-target   a mip-mapped texture whose level 2 lies in a live render target is drawn as the GE
 *                    made it, never from the pack's image, which is drawn while no target is there;
 *   replace-pal      a CLUT8 texture a pack file named the way PPSSPP names it lists (key and palette
 *                    identity written out from PPSSPP's formula in the cell) is drawn from the pack's
 *                    image; the build with NK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR fails here;
 *   replace-only     (`--repl-only`) SR_TEX_REPLACE alone, with no texture scaling: the pack is read at
 *                    start, a listed texture is drawn from its image, an unlisted one as made;
 *   dump             the texture dump (gegpu_texdump_start), into a folder whose name is not ASCII, is
 *                    refused in an authentic run and writes nothing while off; once on, a texture already
 *                    in the cache and a newly decoded one are written under the names a pack gives them
 *                    (cache key and quick hash, worked out here), the folder reads back as a pack holding
 *                    the textures' own pixels (its own [games] line not reported), a file already there
 *                    (the player's own included) is never written again, a movie picture is skipped while
 *                    the movie writes there and written once it no longer does, the budget, the file
 *                    limit and the first failed write each stop the dump and say why on the row, an
 *                    address new in every present stops being dumped after its run while another goes
 *                    on, and is dumped again once it has held still, SR_TEX_DUMP_BUDGET_MB and SR_TEX_DUMP_MAX_FILES take a whole number
 *                    in range only, and a refusal names no full path;
 *   dump-xxh         under a textures.ini with xxh32 or xxh64 and ignoreAddress, files are named without
 *                    the address and found by the pack at another address;
 *   dump-pal         a CLUT8 texture is dumped under PPSSPP's name with its palette's colours;
 *   dump-mip         a mip-mapped texture's levels are dumped each at its size, level 1 as "_1";
 *   dump-redump      a later dump replaces a mip level's outdated file the dump wrote itself, leaves
 *                    level 0's file and an up-to-date one, and keeps the player's enlarged image and
 *                    one another program saved at the level's size, byte for byte;
 *   guest-bytes      after every cell, no guest VRAM byte outside the drawn frame and no CLUT
 *                    byte changes while the scales land;
 *   smart2d          at a render scale above 1, a 1:1 linear sprite samples nearest (every
 *                    device pixel is a whole texel), linear blurs without the filter, and a
 *                    perspective triangle keeps its filter.
 */

#include "../../../tests/native/synthetic_png.h"   /* the pack files the replace cell writes */

#define XST_BASE   (0x04000000u | 0x00160000u)
#define XST_RTT    (0x04000000u | 0x000C8000u)
#define XST_STRIDE 512u
#define XST_TEX    0x04040000u
#define XST_ONLY_TEX_B (XST_TEX + 0x1000u)
#define XST_PART_TEX (XST_TEX + 0x2000u)
#define XST_W      16
#define XST_H      16
#define XST_RGB    0x00FFFFFFu

static uint32_t xst_hash(uint32_t v) {
    v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16;
    return v;
}

/* A texture xBRZ changes: a field, two diagonals, a block and lone texels, in colours that
 * depend on `seed`. */
static void xst_pattern(uint32_t *t, uint32_t seed) {
    const uint32_t field = 0xFF000000u | (xst_hash(seed) & 0x7F7F7Fu);
    const uint32_t ink = 0xFF000000u | ((xst_hash(seed + 1u) & 0x7F7F7Fu) + 0x808080u);
    const uint32_t spot = 0xFF000000u | (xst_hash(seed + 2u) & 0xFFFFFFu);
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++) {
            uint32_t c = field;
            if (x == y || x == 2 * y - 6) c = ink;
            if (x >= 10 && x < 14 && y >= 2 && y < 6) c = ink;
            if ((x * 5 + y * 3) % 23 == 0) c = spot;
            t[y * XST_W + x] = c;
        }
}

/* Guest bytes: guest VRAM and the CLUT as the cells' own writes left them, while the cells run
 * (gegpu_texscale_selftest). Every byte a cell writes on purpose goes through xst_wrote (VRAM) or
 * xst_clut_wrote, which copy it here, so a byte that differs anywhere else, outside the frames the
 * draws write back (XST_BASE's, and XST_RTT's while a cell draws into it), was written by something
 * no cell asked for: a scaling step. A check runs at each xst_reset and after each cell, so a write
 * made inside a cell's own draws is seen. */
#define XST_VRAM_BYTES 0x00200000u
static uint8_t *s_xst_guest;                          /* NULL: no check runs */
static uint8_t s_xst_guest_clut[sizeof(s_ge->clutram)];
static const char *s_xst_guest_when;                  /* the first check that found a byte, or NULL */
static size_t s_xst_guest_off;                        /* its VRAM offset; XST_VRAM_BYTES: a CLUT byte */
static int s_xst_rtt_target;                          /* XST_RTT is a target until the next xst_reset */

static int xst_guest_frame(size_t off) {
    const size_t n = XST_STRIDE * FB_H * 4u, fb = XST_BASE & 0x001FFFFFu, rtt = XST_RTT & 0x001FFFFFu;
    return (off >= fb && off < fb + n) || (s_xst_rtt_target && off >= rtt && off < rtt + n);
}

static void xst_guest_sync(void) {
    if (!s_xst_guest) return;
    memcpy(s_xst_guest, SR_HOST(0x04000000u), XST_VRAM_BYTES);
    memcpy(s_xst_guest_clut, s_ge->clutram, sizeof(s_xst_guest_clut));
}

static void xst_guest_check(const char *when) {
    if (!s_xst_guest || s_xst_guest_when) return;
    const uint8_t *now = (const uint8_t *)SR_HOST(0x04000000u);
    for (size_t b = 0; b < XST_VRAM_BYTES; b++)
        if (!xst_guest_frame(b) && now[b] != s_xst_guest[b]) {
            s_xst_guest_when = when;
            s_xst_guest_off = b;
            return;
        }
    if (memcmp(s_xst_guest_clut, s_ge->clutram, sizeof(s_xst_guest_clut)) != 0) {
        s_xst_guest_when = when;
        s_xst_guest_off = XST_VRAM_BYTES;
    }
}

/* A cell wrote guest bytes [addr, addr + len) on purpose: the renderer is told, and the copy kept. */
static void xst_wrote(uint32_t addr, uint32_t len) {
    sr_gpu_vram_dirty(addr, len);
    const uint32_t off = addr & 0x001FFFFFu;
    if (s_xst_guest && (addr & 0xFFE00000u) == 0x04000000u && len <= XST_VRAM_BYTES - off)
        memcpy(s_xst_guest + off, SR_HOST(addr), len);
}

static void xst_clut_wrote(void) {
    if (s_xst_guest) memcpy(s_xst_guest_clut, s_ge->clutram, sizeof(s_xst_guest_clut));
}

static void xst_upload(const uint32_t *t) {
    memcpy(SR_HOST(XST_TEX), t, sizeof(uint32_t) * XST_W * XST_H);
    xst_wrote(XST_TEX, sizeof(uint32_t) * XST_W * XST_H);
}

/* GE state for a 16x16 8888 VRAM texture drawn by REPLACE into the 8888 target at `base`. */
static void xst_state(uint32_t base, uint32_t tex_addr, uint32_t fmt, int linear, int clamp) {
    wrap_state(base, XST_STRIDE);
    s_ge->tex_enable = 1;
    s_ge->tex_addr = tex_addr;
    s_ge->tex_bufw = XST_W;
    s_ge->tex_fmt = fmt;
    s_ge->tex_w = XST_W;
    s_ge->tex_h = XST_H;
    s_ge->tex_func = 3;                      /* REPLACE: the framebuffer shows the texel */
    s_ge->tex_filter = linear ? (1u | 0x100u) : 0u;
    s_ge->tex_wrap = clamp ? 0x101u : 0u;
    s_ge->vtype = 1u << 23;                  /* through mode */
    ge_state_note_external_write();
    xst_clut_wrote();                        /* the state reset cleared the palette */
}

/* A 1:1 sprite of the whole texture at guest (x, y), read back to guest VRAM. */
static int xst_draw(float x, float y) {
    GeVtx p0, p1;
    wrap_vtx(&p0, x, y, 0xFFFFFFFFu); p0.u = 0.0f; p0.v = 0.0f;
    wrap_vtx(&p1, x + XST_W, y + XST_H, 0xFFFFFFFFu); p1.u = (float)XST_W; p1.v = (float)XST_H;
    return hook_sprite(&p0, &p1, 0) && s_cur && target_readback(s_cur);
}

/* The coordinate device pixel k samples on an axis of a 1:1 through-mode sprite that spans
 * coordinates c0 .. c0 + n: its own centre, c0 + (k + 0.5) / scale (hook_sprite, #2104), clamped
 * above 1x to the first and last guest pixel centres (uv_edge_axis). At 1x it is the pixel centre
 * c0 + k + 0.5, so every value below is the one the PSP samples there. */
static float xst_axis_u(float c0, int k, int n) {
    float u = ((float)k + 0.5f) / (float)s_scale;
    if (s_scale > 1) {
        if (u < 0.5f) u = 0.5f;
        if (u > (float)n - 0.5f) u = (float)n - 0.5f;
    }
    return c0 + u;
}

/* The texel of a factor-`f` copy (f = 1: the texture) that guest pixel i reads back: the one its
 * top-left device sample, device pixel i * scale, falls in. */
static size_t xst_readback_texel(float c0, int i, int n, int f) {
    return (size_t)floorf((float)f * xst_axis_u(c0, i * s_scale, n));
}

/* What a 1:1 nearest sprite of texture `t` reads back from a factor-`f` copy (f = 0: the
 * texture itself). */
static void xst_expect(const uint32_t *t, int f, int clamp, uint32_t *want) {
    if (f < 2) { memcpy(want, t, sizeof(uint32_t) * XST_W * XST_H); return; }
    uint32_t *big = (uint32_t *)malloc(sizeof(uint32_t) * XST_W * XST_H * (size_t)f * (size_t)f);
    if (!big || !nk_tex_scale_image(t, XST_W, XST_H, f, clamp, clamp, big)) {
        memset(want, 0, sizeof(uint32_t) * XST_W * XST_H);
        free(big);
        return;
    }
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++)
            want[y * XST_W + x] = big[xst_readback_texel(0.0f, y, XST_H, f) * XST_W * (size_t)f +
                                     xst_readback_texel(0.0f, x, XST_W, f)];
    free(big);
}

static int xst_matches(int x0, int y0, const uint32_t *want) {
    const uint32_t *fb = (const uint32_t *)SR_HOST(XST_BASE);
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++)
            if ((fb[(y0 + y) * XST_STRIDE + x0 + x] & XST_RGB) != (want[y * XST_W + x] & XST_RGB)) return 0;
    return 1;
}

static int xst_first_diff(int x0, int y0, const uint32_t *want, int *dx, int *dy, uint32_t *got) {
    const uint32_t *fb = (const uint32_t *)SR_HOST(XST_BASE);
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++) {
            uint32_t g = fb[(y0 + y) * XST_STRIDE + x0 + x] & XST_RGB;
            if (g != (want[y * XST_W + x] & XST_RGB)) { *dx = x; *dy = y; *got = g; return 1; }
        }
    return 0;
}

static int xst_report(const char *cell, int x0, int y0, const uint32_t *want, const char *what) {
    int dx = 0, dy = 0;
    uint32_t got = 0;
    if (!xst_first_diff(x0, y0, want, &dx, &dy, &got)) return 1;
    fprintf(stderr, "gpu texscale selftest: FAIL %s: %s (texel %d,%d shows %06x, want %06x)\n",
            cell, what, dx, dy, got, want[dy * XST_W + dx] & XST_RGB);
    return 0;
}

/* Whether the draws since `bound0` bound a scaled copy (`copy` 1) or none (`copy` 0). A copy can
 * read back as the texture where the guest samples it at a texel xBRZ kept (at factor 4 and render
 * scale 2: seeds 23 and 67 and the CLUT cell's second palette), and then the readback passes
 * either way; the bind count tells a copy that landed from one that did not. */
static int xst_bound(const char *cell, uint64_t bound0, int copy, const char *what) {
    if ((s_cnt_xs_bound != bound0) == (copy != 0)) return 1;
    fprintf(stderr, "gpu texscale selftest: FAIL %s: %s (%llu scaled bind(s), want %s)\n", cell, what,
            (unsigned long long)(s_cnt_xs_bound - bound0), copy ? "some" : "0");
    return 0;
}

static void xst_clear_fb(void) {
    memset(SR_HOST(XST_BASE), 0, XST_STRIDE * FB_H * 4u);
    xst_wrote(XST_BASE, XST_STRIDE * FB_H * 4u);
}

/* The scaled copies and their jobs, from a clean cache. */
static void xst_reset(void) {
    xst_guest_check("at a reset in");
    coherence_reset_targets();
    (void)submit_pending();
    (void)cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    tex_xs_retire_collect();                /* the GPU is idle: retired copies go too */
    while (s_tex_n) {                       /* the whole cache, as tex_evict_lru frees an entry */
        TexEnt *e = &s_tex[--s_tex_n];
        tex_shadow_release(e);
        vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->set);
        vkDestroySampler(s_dev, e->smp, NULL);
        if (e->set_af) vkFreeDescriptorSets(s_dev, s_dpool_tex, 1, &e->set_af);
        if (e->smp_af) vkDestroySampler(s_dev, e->smp_af, NULL);
        if (e->words) vkDestroyImageView(s_dev, e->words, NULL);
        vkDestroyImageView(s_dev, e->view, NULL);
        vkDestroyImage(s_dev, e->img, NULL);
        vkFreeMemory(s_dev, e->mem, NULL);
        tex_xs_free(e);
        tex_gl_free(e);
    }
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    NkTexScaleResult r;
    while (nk_tex_scale_take(&r)) nk_tex_scale_release(&r);
    xst_clear_fb();
    xst_guest_sync();
    s_xst_rtt_target = 0;
    s_cnt_present_cpu++;   /* a new present: the per-present upload bytes start again */
}

/* Read a target's whole device-resolution image (RGBA8, R in the low byte). */
static int xst_read_device(Target *t, uint32_t *out) {
    if (s_nbatch && !submit_pending()) return 0;
    VkBuffer buf = VK_NULL_HANDLE;
    VkDeviceMemory mem = VK_NULL_HANDLE;
    void *map = NULL;
    const VkDeviceSize bytes = (VkDeviceSize)SCL_W * SCL_H * 4u;
    if (!make_buffer(bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &buf, &mem, &map)) return 0;
    int ok = cmd_begin();
    if (ok) {
        to_layout(s_cmd, t->img, VK_IMAGE_ASPECT_COLOR_BIT, &t->layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        VkBufferImageCopy c;
        memset(&c, 0, sizeof(c));
        c.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        c.imageSubresource.layerCount = 1;
        c.imageExtent.width = SCL_W; c.imageExtent.height = SCL_H; c.imageExtent.depth = 1;
        vkCmdCopyImageToBuffer(s_cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &c);
        ok = cmd_submit_wait(SR_PERF_GE_TARGET_READBACK_TRANSITION);
    }
    if (ok) memcpy(out, map, (size_t)bytes);
    vkDestroyBuffer(s_dev, buf, NULL);
    vkFreeMemory(s_dev, mem, NULL);
    return ok;
}

/* Device pixels of the 1:1 sprite drawn at guest (x0, y0) that are not the nearest texel of
 * `t`, an image of the texture at `f` times its size (f = 1: the texture itself). Device pixel k
 * samples coordinate xst_axis_u(0, k, n), which is texel floor(f * u) of the copy. */
static int xst_device_blends(const uint32_t *dev, int x0, int y0, const uint32_t *t, int f) {
    const int s = s_scale, tw = XST_W * f, th = XST_H * f;
    int blends = 0;
    for (int ky = 0; ky < XST_H * s; ky++)
        for (int kx = 0; kx < XST_W * s; kx++) {
            int tu = (int)floorf((float)f * xst_axis_u(0.0f, kx, XST_W));
            int tv = (int)floorf((float)f * xst_axis_u(0.0f, ky, XST_H));
            if (tu > tw - 1) tu = tw - 1;
            if (tv > th - 1) tv = th - 1;
            uint32_t got = dev[((size_t)y0 * (size_t)s + (size_t)ky) * SCL_W + (size_t)x0 * (size_t)s + (size_t)kx] & XST_RGB;
            if (got != (t[(size_t)tv * tw + tu] & XST_RGB)) blends++;
        }
    return blends;
}

static int xst_cell_scaled_draw(int f) {
    uint32_t tex[XST_W * XST_H], want[XST_W * XST_H], plain[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    xst_pattern(tex, 11u);
    xst_upload(tex);
    xst_expect(tex, f, 1, want);
    xst_expect(tex, 0, 1, plain);
    /* At 1x the guest pixel samples the copy at its texel centre's lattice point (f*i + f/2). From 3x
     * xBRZ often keeps that point, so only the device image at a render scale above 1 can tell
     * the copy from the texture. */
    const int guest_tells = memcmp(want, plain, sizeof(want)) != 0;
    if (!guest_tells && s_scale < 2) {
        fprintf(stderr, "gpu texscale selftest: FAIL scaled-draw: at factor %d and render scale 1 the copy and "
                        "the texture draw alike (vacuous); run this factor at a render scale above 1\n", f);
        return 0;
    }
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    /* The first draw decodes and (sync) scales; the copy is stored at the next lookup. */
    const uint64_t bound0 = s_cnt_xs_bound;
    int ok = xst_draw(20.0f, 20.0f);
    s_tmpl_ok = 0;   /* force a fresh state build, as the next draw of a new list would */
    ok = ok && xst_draw(60.0f, 20.0f);
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL scaled-draw: draw or readback failed\n"); return 0; }
    if (!xst_report("scaled-draw", 20, 20, plain, "the first draw, before the copy was stored, is not the texture"))
        return 0;
    if (!xst_report("scaled-draw", 60, 20, want, "the second draw is not the xBRZ copy on its own lattice"))
        return 0;
    if (s_cnt_xs_bound == bound0) {
        fprintf(stderr, "gpu texscale selftest: FAIL scaled-draw: no scaled bind was counted\n");
        return 0;
    }
    int device_diff = -1;
    if (s_scale > 1) {
        uint32_t *dev = (uint32_t *)malloc((size_t)SCL_W * SCL_H * 4u);
        uint32_t *big = (uint32_t *)malloc(sizeof(uint32_t) * XST_W * XST_H * (size_t)f * (size_t)f);
        ok = dev && big && s_cur && xst_read_device(s_cur, dev) && nk_tex_scale_image(tex, XST_W, XST_H, f, 1, 1, big);
        const int first_plain = ok ? xst_device_blends(dev, 20, 20, tex, 1) : -1;
        const int second_copy = ok ? xst_device_blends(dev, 60, 20, big, f) : -1;
        device_diff = ok ? xst_device_blends(dev, 60, 20, tex, 1) : -1;
        free(dev);
        free(big);
        if (!ok || first_plain != 0 || second_copy != 0 || device_diff == 0) {
            fprintf(stderr, "gpu texscale selftest: FAIL scaled-draw: device pixels off the expected texel: %d in the "
                            "unscaled draw, %d in the scaled draw; %d differ from the texture (want 0, 0, some)\n",
                    first_plain, second_copy, device_diff);
            return 0;
        }
    }
    printf("gpu texscale selftest: PASS %-12s factor=%d render-scale=%d device-pixels-from-copy=%d\n", "scaled-draw",
           f, s_scale, device_diff);
    return 1;
}

/* The largest copy: a 512x512 texture at factor 4 is 2048x2048, 16 MiB, more than the upload ring
 * slot and the shared staging buffer hold (a title's 512x512 font page crashed the runtime here
 * before the copy went up in bands). Main RAM, so no target or depth buffer can overlap it: the
 * kernel partition, which the self-test owns and no game address names. */
#define XST_BIG_ADDR 0x08400000u
#define XST_BIG      512
static int xst_cell_large(int f) {
    (void)f;
    const int factor = 4;
    uint32_t *tex = (uint32_t *)SR_HOST(XST_BIG_ADDR);
    for (int y = 0; y < XST_BIG; y++)
        for (int x = 0; x < XST_BIG; x++) {
            uint32_t c = 0xFF000000u | (xst_hash(0x5000u + (uint32_t)((x / 3) * 977 + (y / 5))) & 0xFFFFFFu);
            if (x == y || x + y == XST_BIG - 1) c = 0xFFFFFFFFu;
            tex[y * XST_BIG + x] = c;
        }
    uint32_t *big = (uint32_t *)malloc(sizeof(uint32_t) * XST_BIG * XST_BIG * (size_t)factor * (size_t)factor);
    if (!big || !nk_tex_scale_image(tex, XST_BIG, XST_BIG, factor, 1, 1, big)) {
        free(big);
        fprintf(stderr, "gpu texscale selftest: FAIL large: reference scale failed\n");
        return 0;
    }
    const int saved = s_xs_factor;
    xst_reset();
    s_xs_factor = factor;
    nk_tex_scale_set_sync(1);
    xst_state(XST_BASE, XST_BIG_ADDR, 3u, 1, 1);
    s_ge->tex_bufw = XST_BIG;
    s_ge->tex_w = XST_BIG;
    s_ge->tex_h = XST_BIG;
    ge_state_note_external_write();
    /* 1:1 sprites of the top-left and bottom-right 16x16 corners: the bands' first and last. */
    const uint64_t uploads0 = s_cnt_xs_uploads;
    int ok = 1;
    for (int pass = 0; ok && pass < 2; pass++) {
        GeVtx p0, p1;
        const float u0 = pass ? (float)(XST_BIG - XST_W) : 0.0f, v0 = pass ? (float)(XST_BIG - XST_H) : 0.0f;
        wrap_vtx(&p0, 20.0f, 160.0f, 0xFFFFFFFFu); p0.u = u0; p0.v = v0;
        wrap_vtx(&p1, 20.0f + XST_W, 160.0f + XST_H, 0xFFFFFFFFu); p1.u = u0 + XST_W; p1.v = v0 + XST_H;
        s_tmpl_ok = 0;
        ok = hook_sprite(&p0, &p1, 0) && s_cur && target_readback(s_cur);   /* decodes, scales, queues */
        s_tmpl_ok = 0;
        ok = ok && hook_sprite(&p0, &p1, 0) && s_cur && target_readback(s_cur);   /* stores, binds */
        if (!ok) break;
        uint32_t want[XST_W * XST_H];
        for (int y = 0; y < XST_H; y++)
            for (int x = 0; x < XST_W; x++)
                want[y * XST_W + x] = big[xst_readback_texel(v0, y, XST_H, factor) * XST_BIG * (size_t)factor +
                                          xst_readback_texel(u0, x, XST_W, factor)];
        ok = xst_report("large", 20, 160, want, pass ? "the last band of the 16 MiB copy is wrong"
                                                     : "the first band of the 16 MiB copy is wrong");
    }
    free(big);
    const uint64_t uploads = s_cnt_xs_uploads - uploads0;
    s_xs_factor = saved;
    xst_reset();
    if (!ok) return 0;
    if (uploads != 1u) {
        fprintf(stderr, "gpu texscale selftest: FAIL large: %llu scaled uploads, want 1\n", (unsigned long long)uploads);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s 512x512 at 4x (16 MiB) uploaded in bands and drawn\n", "large");
    return 1;
}

/* The store bound: at most XS_UPLOAD_BYTES_PER_PRESENT of copies are stored per present, the first
 * always. Three 512x512 textures at 2x (4 MiB copies) are scaled in one present: the first two
 * copies land, the third waits in the job table through further draws of that present and lands at
 * the next one. Without the bound the third lands at once. */
#define XST_UP_ADDR(i) (XST_BIG_ADDR + (uint32_t)(i) * 0x00100000u)
static TexEnt *xst_entry_at(uint32_t addr) {
    for (int i = 0; i < s_tex_n; i++)
        if (s_tex[i].addr == addr) return &s_tex[i];
    return NULL;
}
/* A colour-keyed sprite (#2318): the GE color test keys on the guest's texels, so a color-test draw
 * binds the texture, never its copy, whose texels are other colours and blend the key into their
 * edges. Nearest REPLACE through a 1:1 sprite, which psp.frag tests exactly, with the copy ready. */
static int xst_cell_color_test(int f) {
    uint32_t tex[XST_W * XST_H], want[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    xst_pattern(tex, 11u);
    xst_upload(tex);
    const uint32_t key = tex[0] & XST_RGB;   /* the field colour */
    unsigned keyed = 0;
    for (int i = 0; i < XST_W * XST_H; i++) {
        const int k = (tex[i] & XST_RGB) == key;
        keyed += (unsigned)k;
        want[i] = k ? 0u : tex[i];           /* a dropped pixel keeps the cleared frame */
    }
    xst_state(XST_BASE, XST_TEX, 3u, 0, 1);
    s_ge->color_test_enable = 1;
    s_ge->color_test = 3u;                   /* NOTEQUAL: the key colour is dropped */
    s_ge->color_ref = key;
    s_ge->color_test_mask = XST_RGB;
    ge_state_note_external_write();
    const uint64_t bound0 = s_cnt_xs_bound, fell0 = s_replay_stats.fallback_prims;
    int ok = xst_draw(20.0f, 20.0f);         /* decodes and (sync) scales */
    s_tmpl_ok = 0;
    ok = ok && xst_draw(60.0f, 20.0f);       /* the copy is stored at this lookup */
    s_tmpl_ok = 0;
    ok = ok && xst_draw(100.0f, 20.0f);      /* and would be bound here */
    const TexEnt *e = xst_entry_at(XST_TEX);
    const int ready = e && tex_xs_bindable(e) && tex_xs_eligible(e, 1u);
    s_ge->color_test_enable = 0;
    ge_state_note_external_write();
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL color-test: draw or readback failed\n"); return 0; }
    if (!ready || keyed == 0u || keyed == (unsigned)(XST_W * XST_H)) {
        fprintf(stderr, "gpu texscale selftest: FAIL color-test: no copy was ready (%d) or the key matched %u of %d "
                        "texels (vacuous)\n", ready, keyed, XST_W * XST_H);
        return 0;
    }
    if (s_replay_stats.fallback_prims != fell0) {
        fprintf(stderr, "gpu texscale selftest: FAIL color-test: %llu primitives took the software fallback (want 0)\n",
                (unsigned long long)(s_replay_stats.fallback_prims - fell0));
        return 0;
    }
    if (s_cnt_xs_bound != bound0) {
        fprintf(stderr, "gpu texscale selftest: FAIL color-test: a color-test draw bound the scaled copy %llu times "
                        "(want 0)\n", (unsigned long long)(s_cnt_xs_bound - bound0));
        return 0;
    }
    if (!xst_report("color-test", 20, 20, want, "the first draw is not the keyed texture") ||
        !xst_report("color-test", 100, 20, want, "the draw with the copy ready is not the keyed texture"))
        return 0;
    printf("gpu texscale selftest: PASS %-12s factor=%d render-scale=%d: with the copy ready, the keyed draw is the "
           "texture (%u texels keyed)\n", "color-test", f, s_scale, keyed);
    return 1;
}

static int xst_up_draw(uint32_t addr) {
    xst_state(XST_BASE, addr, 3u, 1, 1);
    s_ge->tex_bufw = XST_BIG;
    s_ge->tex_w = XST_BIG;
    s_ge->tex_h = XST_BIG;
    ge_state_note_external_write();
    GeVtx p0, p1;
    wrap_vtx(&p0, 20.0f, 160.0f, 0xFFFFFFFFu); p0.u = 0.0f; p0.v = 0.0f;
    wrap_vtx(&p1, 20.0f + XST_W, 160.0f + XST_H, 0xFFFFFFFFu); p1.u = (float)XST_W; p1.v = (float)XST_H;
    s_tmpl_ok = 0;
    return hook_sprite(&p0, &p1, 0);
}
static int xst_up_ready(uint32_t addr) {
    const TexEnt *e = xst_entry_at(addr);
    return e && e->xs.state == XS_READY;
}
static int xst_cell_upload_cap(int f) {
    (void)f;
    const int factor = 2, saved = s_xs_factor;
    const uint64_t copy = (uint64_t)XST_BIG * XST_BIG * (uint64_t)factor * (uint64_t)factor * 4u;
    xst_reset();
    s_xs_factor = factor;
    nk_tex_scale_set_sync(1);
    for (uint32_t i = 0; i < 3u; i++) {
        uint32_t *t = (uint32_t *)SR_HOST(XST_UP_ADDR(i));
        for (int k = 0; k < XST_BIG * XST_BIG; k++)
            t[k] = 0xFF000000u | (xst_hash(0x7000u + i * 0x40000u + (uint32_t)(k / 7)) & 0xFFFFFFu);
    }
    const uint64_t up0 = s_cnt_xs_uploads, cap0 = s_cnt_xs_upload_capped;
    /* One present: each draw stores the copy the draw before it scaled (sync), then scales its own. */
    int ok = xst_up_draw(XST_UP_ADDR(0)) && xst_up_draw(XST_UP_ADDR(1)) && xst_up_draw(XST_UP_ADDR(2));
    ok = ok && xst_up_draw(XST_UP_ADDR(2)) && xst_up_draw(XST_UP_ADDR(1));   /* C's copy is done, and waits */
    const int a1 = xst_up_ready(XST_UP_ADDR(0)), b1 = xst_up_ready(XST_UP_ADDR(1)), c1 = xst_up_ready(XST_UP_ADDR(2));
    const uint64_t up1 = s_cnt_xs_uploads - up0, cap1 = s_cnt_xs_upload_capped - cap0;
    s_cnt_present_cpu++;   /* the next present */
    ok = ok && xst_up_draw(XST_UP_ADDR(2));
    const int c2 = xst_up_ready(XST_UP_ADDR(2));
    const uint64_t up2 = s_cnt_xs_uploads - up0;
    s_xs_factor = saved;
    xst_reset();
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL upload-cap: draw failed\n"); return 0; }
    if (!a1 || !b1 || c1 || up1 != 2u || cap1 != 1u || !c2 || up2 != 3u) {
        fprintf(stderr, "gpu texscale selftest: FAIL upload-cap: in one present A/B/C stored %d/%d/%d (want 1/1/0), "
                        "%llu copies stored (want 2), capped %llu (want 1); at the next present C stored %d, %llu "
                        "copies (want 1, 3)\n", a1, b1, c1, (unsigned long long)up1, (unsigned long long)cap1, c2,
                (unsigned long long)up2);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s %llu MiB copies: two stored in one present, the third at the next\n",
           "upload-cap", (unsigned long long)(copy >> 20));
    return 1;
}

static int xst_cell_not_ready(int f) {
    uint32_t tex[XST_W * XST_H], want[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(1);
    xst_pattern(tex, 23u);
    xst_upload(tex);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    /* Without waiting: the hold makes a wait for the queue return at once, so the draws are
     * unscaled either way; the waits tex_scale.c counts say whether the renderer asked for one. */
    NkTexScaleStats st0, st1;
    nk_tex_scale_stats(&st0);
    const uint64_t held0 = s_cnt_xs_bound;
    int ok = xst_draw(20.0f, 60.0f);
    s_tmpl_ok = 0;
    ok = ok && xst_draw(60.0f, 60.0f);
    nk_tex_scale_stats(&st1);
    xst_expect(tex, 0, 1, want);
    if (!ok || !xst_report("not-ready", 20, 60, want, "a texture with its scale queued is not drawn unscaled") ||
        !xst_report("not-ready", 60, 60, want, "a held scale was drawn") ||
        !xst_bound("not-ready", held0, 0, "a held scale was bound"))
        return 0;
    if (st1.waits != st0.waits) {
        fprintf(stderr, "gpu texscale selftest: FAIL not-ready: the held draws waited for the scale queue %llu "
                        "time(s) (want 0)\n", (unsigned long long)(st1.waits - st0.waits));
        return 0;
    }
    /* Released, the copy lands at a later lookup. */
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    s_tmpl_ok = 0;
    const uint64_t landed0 = s_cnt_xs_bound;
    ok = xst_draw(100.0f, 60.0f);
    xst_expect(tex, f, 1, want);
    if (!ok || !xst_report("not-ready", 100, 60, want, "the copy did not land once its scale finished") ||
        !xst_bound("not-ready", landed0, 1, "the copy did not land once its scale finished"))
        return 0;
    printf("gpu texscale selftest: PASS %-12s held draws unscaled with no wait for the queue, then the copy\n",
           "not-ready");
    return 1;
}

static int xst_cell_rewrite(int f) {
    uint32_t a[XST_W * XST_H], b[XST_W * XST_H], want[XST_W * XST_H], stale[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    xst_pattern(a, 31u);
    xst_pattern(b, 47u);
    xst_upload(a);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    int ok = xst_draw(20.0f, 100.0f);
    s_tmpl_ok = 0;
    const uint64_t first0 = s_cnt_xs_bound;
    ok = ok && xst_draw(20.0f, 100.0f);
    xst_expect(a, f, 1, want);
    if (!ok || !xst_report("rewrite", 20, 100, want, "the first content's copy is not drawn") ||
        !xst_bound("rewrite", first0, 1, "the first content's copy is not drawn"))
        return 0;
    /* The guest rewrites the texture; its scale is held, so only the content check stands
     * between the draw and the old copy. */
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(1);
    xst_upload(b);
    s_tmpl_ok = 0;
    const uint64_t waits0 = s_cnt_xs_bound;
    ok = xst_draw(60.0f, 100.0f);
    xst_expect(b, 0, 1, want);
    xst_expect(a, f, 1, stale);
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL rewrite: draw failed\n"); return 0; }
    if (xst_matches(60, 100, stale)) {
        fprintf(stderr, "gpu texscale selftest: FAIL rewrite: stale scaled copy of the previous content was drawn "
                        "after the guest rewrote the texture\n");
        return 0;
    }
    if (!xst_report("rewrite", 60, 100, want, "the rewritten texture is not drawn unscaled while its scale waits") ||
        !xst_bound("rewrite", waits0, 0, "a copy was bound for the rewritten texture while its scale waits"))
        return 0;
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    s_tmpl_ok = 0;
    const uint64_t landed0 = s_cnt_xs_bound;
    ok = xst_draw(100.0f, 100.0f);
    xst_expect(b, f, 1, want);
    if (!ok || !xst_report("rewrite", 100, 100, want, "the rewritten texture's own copy did not land") ||
        !xst_bound("rewrite", landed0, 1, "the rewritten texture's own copy did not land"))
        return 0;
    printf("gpu texscale selftest: PASS %-12s rewritten texture rescaled, the old copy never drawn\n", "rewrite");
    return 1;
}

static int xst_cell_clut(int f) {
    uint8_t *idx = (uint8_t *)SR_HOST(XST_TEX);
    uint32_t pat[XST_W * XST_H], lut[XST_W * XST_H], want[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    xst_pattern(pat, 5u);
    for (int i = 0; i < XST_W * XST_H; i++) idx[i] = (uint8_t)(pat[i] & 0x0Fu);   /* 16 indices */
    xst_wrote(XST_TEX, XST_W * XST_H);
    for (int pass = 0; pass < 2; pass++) {
        xst_state(XST_BASE, XST_TEX, 5u, 1, 1);   /* CLUT8; the state reset clears the palette */
        for (uint32_t j = 0; j < 256u; j++) {
            uint32_t entry = 0xFF000000u | (xst_hash(0x900u + j * 3u + (uint32_t)pass * 977u) & 0xFFFFFFu);
            memcpy(&s_ge->clutram[j * 4u], &entry, 4);
        }
        s_ge->clut_fmt = 3u | (0xFFu << 8);       /* 8888, shift 0, mask 0xFF */
        ge_state_note_external_write();
        xst_clut_wrote();
        for (int i = 0; i < XST_W * XST_H; i++) memcpy(&lut[i], &s_ge->clutram[idx[i] * 4u], 4);
        const float y = 140.0f + 40.0f * (float)pass;
        int ok = xst_draw(20.0f, y);
        s_tmpl_ok = 0;
        const uint64_t bound0 = s_cnt_xs_bound;
        ok = ok && xst_draw(60.0f, y);
        xst_expect(lut, f, 1, want);
        if (!ok || !xst_report(pass ? "clut-new-palette" : "clut", 60, (int)y, want,
                               "the copy is not the scale of the palette lookup") ||
            !xst_bound(pass ? "clut-new-palette" : "clut", bound0, 1, "no copy of the palette lookup was bound"))
            return 0;
    }
    printf("gpu texscale selftest: PASS %-12s scaled after the lookup, rescaled for a new palette\n", "clut");
    return 1;
}

/* A render target sampled as a texture: drawn the same with scaling on and off, and no scaled
 * copy is made or bound for it. */
static int xst_rtt_pass(int factor, int swizzle, uint8_t *out) {
    uint32_t tex[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    s_xs_factor = factor;
    memset(SR_HOST(XST_RTT), 0, XST_STRIDE * FB_H * 4u);
    xst_wrote(XST_RTT, XST_STRIDE * FB_H * 4u);
    s_xst_rtt_target = 1;   /* the draws below write it back */
    xst_pattern(tex, 71u);
    xst_upload(tex);
    /* Render into the second target: it becomes a GPU-valid render target. */
    xst_state(XST_RTT, XST_TEX, 3u, 1, 1);
    GeVtx p0, p1;
    wrap_vtx(&p0, 0.0f, 0.0f, 0xFFFFFFFFu); p0.u = 0.0f; p0.v = 0.0f;
    wrap_vtx(&p1, 64.0f, 64.0f, 0xFFFFFFFFu); p1.u = (float)XST_W; p1.v = (float)XST_H;
    s_xs_factor = 0;                         /* the same target content in both passes */
    int ok = hook_sprite(&p0, &p1, 0) && submit_pending();
    s_xs_factor = factor;
    /* Sample it from the first target: bound directly (8888, linear), or, swizzled, read back
     * and decoded through the texture cache. */
    xst_state(XST_BASE, XST_RTT, 3u, 1, 1);
    s_ge->tex_bufw = XST_STRIDE;
    s_ge->tex_swizzle = (uint32_t)swizzle;
    ge_state_note_external_write();
    ok = ok && xst_draw(20.0f, 20.0f) && xst_draw(20.0f, 60.0f);
    if (ok) memcpy(out, SR_HOST(XST_BASE), XST_STRIDE * FB_H * 4u);
    for (int i = 0; i < s_tex_n; i++)
        if (s_tex[i].addr == XST_RTT && (s_tex[i].xs.state != XS_NONE || s_tex[i].xs.factor)) {
            fprintf(stderr, "gpu texscale selftest: FAIL rtt: a render target has a scaled copy (state %d)\n",
                    s_tex[i].xs.state);
            ok = 0;
        }
    return ok;
}

/* With room for two copies: A and B are scaled and in use, so C stays unscaled and no copy in use
 * is freed. Once A and B have been idle XS_IDLE_PRESENTS presents, C's next draw frees them and its
 * copy lands; A, whose copy was freed, is scaled again on its next draws. */
#define XST_TEX_B (XST_TEX + 0x1000u)
#define XST_TEX_C (XST_TEX + 0x2000u)
static int xst_budget_draw(uint32_t addr, const uint32_t *t, float x, int f, const char *what) {
    uint32_t want[XST_W * XST_H];
    xst_state(XST_BASE, addr, 3u, 1, 1);
    s_tmpl_ok = 0;
    const uint64_t bound0 = s_cnt_xs_bound;
    if (!xst_draw(x, 230.0f)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: draw or readback failed\n");
        return 0;
    }
    xst_expect(t, f, 1, want);
    return xst_report("budget", (int)x, 230, want, what) && xst_bound("budget", bound0, f >= 2, what);
}

static int xst_cell_budget(int f) {
    uint32_t ta[XST_W * XST_H], tb[XST_W * XST_H], tc[XST_W * XST_H];
    xst_reset();
    nk_tex_scale_set_sync(1);
    const NkTexScaleConfig saved = *nk_tex_scale_config();
    NkTexScaleConfig two = saved;
    const uint64_t copy = (uint64_t)XST_W * XST_H * (uint64_t)f * (uint64_t)f * 4u;
    two.budget_bytes = 2u * copy;
    nk_tex_scale_configure(&two);
    xst_pattern(ta, 61u);
    xst_pattern(tb, 67u);
    xst_pattern(tc, 71u);
    const uint32_t addr[3] = { XST_TEX, XST_TEX_B, XST_TEX_C };
    const uint32_t *tex[3] = { ta, tb, tc };
    for (int i = 0; i < 3; i++) {
        memcpy(SR_HOST(addr[i]), tex[i], sizeof(uint32_t) * XST_W * XST_H);
        xst_wrote(addr[i], sizeof(uint32_t) * XST_W * XST_H);
    }
    const uint64_t short0 = s_cnt_xs_budget_short, reclaimed0 = s_cnt_xs_reclaimed;
    /* A and B: decoded and scaled at the first draw, the copy at the second. */
    int ok = xst_budget_draw(XST_TEX, ta, 20.0f, 0, "A's first draw is not the texture") &&
             xst_budget_draw(XST_TEX, ta, 20.0f, f, "A's copy is not drawn") &&
             xst_budget_draw(XST_TEX_B, tb, 60.0f, 0, "B's first draw is not the texture") &&
             xst_budget_draw(XST_TEX_B, tb, 60.0f, f, "B's copy is not drawn");
    if (ok && nk_tex_scale_budget_used() != 2u * copy) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: %llu bytes held after two copies, want %llu\n",
                (unsigned long long)nk_tex_scale_budget_used(), (unsigned long long)(2u * copy));
        ok = 0;
    }
    /* C: the budget is full of copies in use, so C stays unscaled and A keeps its copy. */
    ok = ok && xst_budget_draw(XST_TEX_C, tc, 100.0f, 0, "C, past the budget, is not drawn unscaled") &&
         xst_budget_draw(XST_TEX_C, tc, 100.0f, 0, "C, past the budget, is not drawn unscaled the second time") &&
         xst_budget_draw(XST_TEX, ta, 140.0f, f, "A's copy, in use, was freed for C");
    const uint64_t short1 = s_cnt_xs_budget_short - short0, reclaimed1 = s_cnt_xs_reclaimed - reclaimed0;
    if (ok && (short1 != 1u || reclaimed1 != 0u)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: with the copies in use, %llu budget waits (want 1, once "
                        "per present) and %llu copies freed (want 0)\n",
                (unsigned long long)short1, (unsigned long long)reclaimed1);
        ok = 0;
    }
    /* A and B go idle. Freeing them for C never waits for the GPU (#2623): with a recording in flight
     * that no fence wait has seen, reclaim leaves it in flight and drains nothing (before, it drained
     * the GE, which after a scene load at a high render scale took 100 to 200 ms). */
    s_cnt_present_cpu += XS_IDLE_PRESENTS;
    TexEnt *ec = NULL;
    for (int i = 0; i < s_tex_n; i++)
        if (s_tex[i].addr == XST_TEX_C) ec = &s_tex[i];
    SubmitSlot *flying = NULL;
    if (ok && (!ec || !cmd_begin())) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: C has no cache entry, or no recording could start\n");
        ok = 0;
    }
    if (ok) {
        flying = s_cmd_slot;   /* an empty recording, submitted and not waited on */
        ok = cmd_finish_submit(SR_PERF_GE_RENDER_BATCH, 1);
    }
    const uint64_t lifetime0 = s_replay_stats.boundary[GEGPU_BOUNDARY_LIFETIME].waits;
    const int fits = ok && tex_xs_reclaim(ec, copy);
    const uint64_t lifetime1 = s_replay_stats.boundary[GEGPU_BOUNDARY_LIFETIME].waits - lifetime0;
    if (ok && (!fits || !flying->in_flight || lifetime1 != 0u)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: reclaim waited for the GPU (fits %d, the recording "
                        "still in flight %d, GE drains %llu, want 1, 1, 0)\n",
                fits, flying->in_flight, (unsigned long long)lifetime1);
        ok = 0;
    }
    /* The freed copies retire behind that recording, and go once the GPU is past it. */
    if (ok && (s_xs_retired_n != 2 || s_xs_retired_bytes != 2u * copy || s_xs_retired[0].after < flying->serial ||
               s_xs_retired[1].after < flying->serial)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: %d copies, %llu bytes retired (want 2, %llu), not "
                        "all behind the recording in flight\n", s_xs_retired_n,
                (unsigned long long)s_xs_retired_bytes, (unsigned long long)(2u * copy));
        ok = 0;
    }
    ok = ok && cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    tex_xs_retire_collect();
    if (ok && (s_xs_retired_n != 0 || s_xs_retired_bytes != 0u)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: %d retired copies (%llu bytes) kept after the GPU "
                        "finished every recording\n", s_xs_retired_n, (unsigned long long)s_xs_retired_bytes);
        ok = 0;
    }
    /* C's next draw offers C, whose copy the draw after shows. */
    ok = ok && xst_budget_draw(XST_TEX_C, tc, 180.0f, 0, "C is not drawn unscaled while its copy is made") &&
         xst_budget_draw(XST_TEX_C, tc, 220.0f, f, "C's copy did not land once the idle copies were freed");
    const uint64_t reclaimed2 = s_cnt_xs_reclaimed - reclaimed0;
    if (ok && (reclaimed2 != 2u || nk_tex_scale_budget_used() != copy)) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: %llu idle copies freed (want 2), %llu bytes held (want "
                        "%llu)\n", (unsigned long long)reclaimed2, (unsigned long long)nk_tex_scale_budget_used(),
                (unsigned long long)copy);
        ok = 0;
    }
    /* A, its copy freed, is offered again on its next draw and scaled. */
    ok = ok && xst_budget_draw(XST_TEX, ta, 260.0f, 0, "A, its copy freed, is not drawn unscaled") &&
         xst_budget_draw(XST_TEX, ta, 300.0f, f, "A's copy did not come back after it was freed");
    if (ok && nk_tex_scale_budget_used() != 2u * copy) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget: %llu bytes held at the end, want %llu\n",
                (unsigned long long)nk_tex_scale_budget_used(), (unsigned long long)(2u * copy));
        ok = 0;
    }
    nk_tex_scale_configure(&saved);
    if (!ok) return 0;
    printf("gpu texscale selftest: PASS %-12s in-use copies kept, idle ones freed (%llu) without a GPU wait, a "
           "freed copy rescaled\n",
           "budget", (unsigned long long)reclaimed2);
    return 1;
}

/* Two scaled textures fill the budget and leave the texture cache (#5937). While the GPU can still use
 * them they count, and nothing waits for it; once it is done, the next new texture's first draw gets the
 * room and its second draw shows its copy, in the same present. Before, it stayed small until a present
 * had destroyed the evicted textures. `retry`: the new texture was first drawn while the GPU could still
 * use them, stayed small, and gets the room on its first draw of a later present. */
static int xst_budget_evicted(int f, int retry) {
    uint32_t t[3][XST_W * XST_H];
    const uint32_t addr[3] = { XST_TEX, XST_TEX_B, XST_TEX_C };
    xst_reset();
    nk_tex_scale_set_sync(1);
    const NkTexScaleConfig saved = *nk_tex_scale_config();
    NkTexScaleConfig two = saved;
    const uint64_t copy = (uint64_t)XST_W * XST_H * (uint64_t)f * (uint64_t)f * 4u;
    two.budget_bytes = 2u * copy;
    nk_tex_scale_configure(&two);
    for (int i = 0; i < 3; i++) {
        xst_pattern(t[i], 61u + 6u * (uint32_t)i);
        memcpy(SR_HOST(addr[i]), t[i], sizeof(t[i]));
        xst_wrote(addr[i], sizeof(t[i]));
    }
    int ok = xst_budget_draw(addr[0], t[0], 20.0f, 0, "A's first draw is not the texture") &&
             xst_budget_draw(addr[0], t[0], 20.0f, f, "A's copy is not drawn") &&
             xst_budget_draw(addr[1], t[1], 60.0f, 0, "B's first draw is not the texture") &&
             xst_budget_draw(addr[1], t[1], 60.0f, f, "B's copy is not drawn") &&
             submit_pending() && tex_evict_lru() && s_tex_n == 0 && s_tex_retired_n == 2;
    const uint64_t full = nk_tex_scale_budget_used();
    /* A recording that has not finished may sample them: they stay, they count, and nothing waits. */
    ok = ok && cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    const uint64_t lifetime0 = s_replay_stats.boundary[GEGPU_BOUNDARY_LIFETIME].waits;
    uint64_t after[2] = { 0u, 0u };
    for (int i = 0; ok && i < 2; i++) { after[i] = s_tex_retired[i].after; s_tex_retired[i].after = UINT64_MAX; }
    const int early = ok && tex_xs_reclaim(NULL, copy);
    if (retry) ok = ok && xst_budget_draw(addr[2], t[2], 180.0f, 0, "C got room that evicted textures in use hold");
    const int kept = s_tex_retired_n;
    /* More than all of them hold: none is destroyed for a copy that cannot fit anyway. */
    const int freed0 = (int)s_selftest_tex_freed;
    for (int i = 0; ok && i < 2; i++) s_tex_retired[i].after = after[i];
    two.budget_bytes = copy;
    nk_tex_scale_configure(&two);
    const int vain = ok && (tex_xs_fits(copy + 1u, 0u) || (int)s_selftest_tex_freed != freed0);
    two.budget_bytes = 2u * copy;
    nk_tex_scale_configure(&two);
    if (retry) s_cnt_present_cpu++;
    /* The GPU is done with them. C's copy lands without a present in between. */
    const uint64_t present0 = xs_now();
    ok = ok && xst_budget_draw(addr[2], t[2], 100.0f, 0, "C is not drawn unscaled while its copy is made") &&
         xst_budget_draw(addr[2], t[2], 140.0f, f, "C stays small behind evicted textures the GPU is done with");
    const uint64_t waits = s_replay_stats.boundary[GEGPU_BOUNDARY_LIFETIME].waits - lifetime0;
    const uint64_t held = nk_tex_scale_budget_used();
    nk_tex_scale_configure(&saved);
    if (!ok) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget-evicted: %d textures evicted, %llu bytes held\n",
                s_tex_retired_n, (unsigned long long)held);
        return 0;
    }
    if (full != 2u * copy || early || vain || kept != 2 || waits != 0u || held != copy || xs_now() != present0) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget-evicted: evicted copies hold %llu bytes (want %llu); in "
                        "use, the room came %d (want 0) and %d stayed (want 2); destroyed in vain %d (want 0); %llu GE drains (want 0); %llu bytes at "
                        "the end (want %llu)\n", (unsigned long long)full, (unsigned long long)(2u * copy), early,
                kept, vain, (unsigned long long)waits, (unsigned long long)held, (unsigned long long)copy);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s evicted textures the GPU is done with make room at once, without a "
           "GPU wait%s\n", "budget-evicted", retry ? ", for a texture that waits for room too" : "");
    return 1;
}

/* The same with more evicted textures than one step (TEX_EVICT_STEP), the copy on the last: one draw
 * destroys one step at most, so the room comes with the second. */
static int xst_budget_evicted_steps(int f) {
    enum { N = TEX_EVICT_STEP + 1 };
    xst_reset();
    nk_tex_scale_set_sync(1);
    const NkTexScaleConfig saved = *nk_tex_scale_config();
    NkTexScaleConfig one = saved;
    const uint64_t copy = (uint64_t)XST_W * XST_H * (uint64_t)f * (uint64_t)f * 4u;
    one.budget_bytes = copy;
    nk_tex_scale_configure(&one);
    int ok = 1, fits[2] = { 0, 0 };
    unsigned long freed[2] = { 0, 0 };
    for (int i = 0; ok && i < N; i++) {
        uint32_t t[XST_W * XST_H];
        const uint32_t addr = XST_TEX + (uint32_t)i * 0x1000u;
        if (i == N - 1) ok = submit_pending() && tex_evict_lru();   /* the first step, without a copy */
        xst_pattern(t, 100u + (uint32_t)i);
        memcpy(SR_HOST(addr), t, sizeof(t));
        xst_wrote(addr, sizeof(t));
        const int factor = s_xs_factor;
        if (i < N - 1) s_xs_factor = 0;
        ok = ok && xst_budget_draw(addr, t, 20.0f, 0, "a texture is not drawn small first") &&
             (i < N - 1 || xst_budget_draw(addr, t, 20.0f, f, "the last texture's copy is not drawn"));
        s_xs_factor = factor;
    }
    /* The second eviction would destroy the first step: hold it back as if the GPU still used it. */
    for (int i = 0; i < s_tex_retired_n; i++) s_tex_retired[i].after = UINT64_MAX;
    ok = ok && submit_pending() && tex_evict_lru() && s_tex_retired_n == N && cmd_drain(GEGPU_BOUNDARY_LIFETIME);
    for (int i = 0; i < s_tex_retired_n; i++) s_tex_retired[i].after = s_submit_done;
    for (int i = 0; ok && i < 2; i++) {
        const unsigned long freed0 = s_selftest_tex_freed;
        fits[i] = tex_xs_fits(copy, 0u);
        freed[i] = s_selftest_tex_freed - freed0;
    }
    nk_tex_scale_configure(&saved);
    if (!ok || fits[0] || !fits[1] || freed[0] != TEX_EVICT_STEP || freed[1] != 1u) {
        fprintf(stderr, "gpu texscale selftest: FAIL budget-evicted: drawn=%d, %d retired; two tries destroyed %lu and %lu "
                        "textures (want %d and 1) and got room %d and %d (want 0 and 1)\n", ok, s_tex_retired_n, freed[0],
                freed[1], TEX_EVICT_STEP, fits[0], fits[1]);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s one draw destroys one step of evicted textures at most\n", "budget-evicted");
    return 1;
}

static int xst_cell_budget_evicted(int f) {
    return xst_budget_evicted(f, 0) && xst_budget_evicted(f, 1) && xst_budget_evicted_steps(f);
}

static int xst_cell_rtt(int f) {
    const size_t bytes = XST_STRIDE * FB_H * 4u;
    uint8_t *on = (uint8_t *)malloc(bytes), *off = (uint8_t *)malloc(bytes);
    int ok = on && off;
    for (int swizzle = 0; ok && swizzle < 2; swizzle++) {
        const uint64_t bound0 = s_cnt_xs_bound;
        ok = xst_rtt_pass(f, swizzle, on);
        const uint64_t bound = s_cnt_xs_bound - bound0;
        ok = ok && xst_rtt_pass(0, swizzle, off);
        s_xs_factor = f;
        if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL rtt: draw failed (swizzle %d)\n", swizzle); break; }
        if (bound) {
            fprintf(stderr, "gpu texscale selftest: FAIL rtt: %llu scaled binds for a render target (swizzle %d)\n",
                    (unsigned long long)bound, swizzle);
            ok = 0;
            break;
        }
        if (memcmp(on, off, bytes) != 0) {
            fprintf(stderr, "gpu texscale selftest: FAIL rtt: a render-to-texture draw differs with scaling on "
                            "(swizzle %d)\n", swizzle);
            ok = 0;
        }
    }
    free(on);
    free(off);
    s_xs_factor = f;
    if (ok) printf("gpu texscale selftest: PASS %-12s direct and read back: never scaled, identical on/off\n", "rtt");
    return ok;
}

/* A two-cell atlas, like a font page: glyph A in columns 0-7 and, when `with_b`, glyph B in
 * columns 8-15 with a stroke on the shared edge (else the field). */
static void xst_atlas(uint32_t *t, int with_b) {
    const uint32_t field = 0xFF202020u, ink_a = 0xFFE0E0E0u, ink_b = 0xFF30C0F0u;
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++) {
            uint32_t c = field;
            if (x < 8 && (x == y / 2 || (y == 12 && x >= 1)))
                c = ink_a;
            if (with_b && x >= 8 && (x == 8 || x - 8 == 15 - y || (y >= 3 && y <= 5)))
                c = ink_b;
            t[y * XST_W + x] = c;
        }
}

/* A sprite of the 8x16 texel cell at (0, 0), `zoom` guest pixels per texel, at (x, y). */
static int xst_cell_sprite(float x, float y, int zoom) {
    GeVtx p0, p1;
    wrap_vtx(&p0, x, y, 0xFFFFFFFFu); p0.u = 0.0f; p0.v = 0.0f;
    wrap_vtx(&p1, x + 8.0f * (float)zoom, y + 16.0f * (float)zoom, 0xFFFFFFFFu); p1.u = 8.0f; p1.v = 16.0f;
    s_tmpl_ok = 0;
    return hook_sprite(&p0, &p1, 0) && s_cur && target_readback(s_cur);
}

/* Device pixels that differ between the w x h guest-pixel regions at (ax, ay) and (bx, by). */
static int xst_device_diff(const uint32_t *dev, int ax, int ay, int bx, int by, int w, int h) {
    const int s = s_scale;
    int n = 0;
    for (int ky = 0; ky < h * s; ky++)
        for (int kx = 0; kx < w * s; kx++)
            if ((dev[((size_t)ay * (size_t)s + (size_t)ky) * SCL_W + (size_t)ax * (size_t)s + (size_t)kx] & XST_RGB) !=
                (dev[((size_t)by * (size_t)s + (size_t)ky) * SCL_W + (size_t)bx * (size_t)s + (size_t)kx] & XST_RGB))
                n++;
    return n;
}

/* Draws of one atlas cell, `pass` 0 with the 1:1 rule off and 1 with it on: for each atlas
 * (with glyph B, then without), one draw that decodes and scales and one that finds the copy. */
static int xst_onetoone_pass(float x0, uint64_t *bound, uint64_t *plain) {
    uint32_t tex[XST_W * XST_H];
    int ok = 1;
    for (int with_b = 1; ok && with_b >= 0; with_b--) {
        xst_atlas(tex, with_b);
        xst_upload(tex);
        ge_state_note_external_write();
        const float x = x0 + (with_b ? 0.0f : 40.0f);
        ok = xst_cell_sprite(x, 20.0f, 1);
        const uint64_t b0 = s_cnt_xs_bound, p0 = s_cnt_xs_plain;
        ok = ok && xst_cell_sprite(x + 20.0f, 20.0f, 1);
        *bound += s_cnt_xs_bound - b0;
        *plain += s_cnt_xs_plain - p0;
    }
    return ok;
}

/* The 1:1 rule. With it off, a 1:1 draw of one cell of an atlas from the scaled copy shows the
 * neighbouring cell at its edge: the cell draws differently beside glyph B than beside the field
 * (the marks under LittleBigPlanet's text). With it on, the same draw is the unscaled texture's,
 * beside either neighbour. A magnified draw keeps the copy and is identical with the rule on or
 * off. Nearest sampling, so the unscaled texture itself never reads past the cell. */
static int xst_cell_onetoone(int f) {
    (void)f;
    const int smart = s_xs_smart2d;
    xst_reset();
    s_xs_smart2d = 0;                 /* the copy alone; smart 2D has its own cell */
    nk_tex_scale_set_sync(1);
    xst_state(XST_BASE, XST_TEX, 3u, 0, 1);
    uint64_t off_bound = 0, off_plain = 0, on_bound = 0, on_plain = 0;
    s_xs_onetoone_plain = 0;
    int ok = xst_onetoone_pass(20.0f, &off_bound, &off_plain);      /* rule off: x 20..100 */
    s_xs_onetoone_plain = 1;
    ok = ok && xst_onetoone_pass(120.0f, &on_bound, &on_plain);      /* rule on: x 120..200 */
    /* Magnified 2x from the copy of the field-only atlas, the rule on and then off. */
    const uint64_t mag_p0 = s_cnt_xs_plain, mag_b0 = s_cnt_xs_bound;
    ok = ok && xst_cell_sprite(20.0f, 60.0f, 2);
    s_xs_onetoone_plain = 0;
    ok = ok && xst_cell_sprite(60.0f, 60.0f, 2);
    s_xs_onetoone_plain = 1;
    const uint64_t mag_plain = s_cnt_xs_plain - mag_p0, mag_bound = s_cnt_xs_bound - mag_b0;
    s_xs_smart2d = smart;
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL onetoone: draw or readback failed\n"); return 0; }
    if (off_bound != 2u || off_plain != 0u || on_bound != 2u || on_plain != 2u || mag_bound != 2u || mag_plain != 0u) {
        fprintf(stderr, "gpu texscale selftest: FAIL onetoone: copies found %llu/%llu/%llu times (want 2/2/2), "
                        "drawn unscaled %llu/%llu/%llu (want 0/2/0) with the rule off, on, magnified\n",
                (unsigned long long)off_bound, (unsigned long long)on_bound, (unsigned long long)mag_bound,
                (unsigned long long)off_plain, (unsigned long long)on_plain, (unsigned long long)mag_plain);
        return 0;
    }
    uint32_t *dev = (uint32_t *)malloc((size_t)SCL_W * SCL_H * 4u);
    if (!dev || !s_cur || !xst_read_device(s_cur, dev)) {
        free(dev);
        fprintf(stderr, "gpu texscale selftest: FAIL onetoone: device readback failed\n");
        return 0;
    }
    /* Positions: rule off at 20 (unscaled, with B), 40 (copy, with B), 60 (unscaled), 80 (copy);
     * rule on at 120, 140, 160, 180 likewise; magnified at (20, 60) on and (60, 60) off. The
     * neighbour is measured over guest columns 0-6: above 1x the last guest column's right half
     * samples past u = 8 (hook_sprite's pixel-centre shift), so even the unscaled texture reads
     * column 8 there. Over columns 0-6 only a copy can carry the neighbour in. */
    const int bleed_off = xst_device_diff(dev, 40, 20, 80, 20, 7, 16);
    const int copy_differs = xst_device_diff(dev, 40, 20, 20, 20, 8, 16);
    const int bleed_on = xst_device_diff(dev, 140, 20, 180, 20, 7, 16);
    const int on_vs_plain = xst_device_diff(dev, 140, 20, 20, 20, 8, 16) + xst_device_diff(dev, 180, 20, 60, 20, 8, 16);
    const int mag_diff = xst_device_diff(dev, 20, 60, 60, 60, 16, 32);
    free(dev);
    if (bleed_on != 0 || on_vs_plain != 0 || mag_diff != 0) {
        fprintf(stderr, "gpu texscale selftest: FAIL onetoone: with the rule on, %d device pixels of the cell depend on "
                        "its neighbour and %d differ from the unscaled draw; the magnified draw differs in %d with the "
                        "rule on and off (want 0, 0, 0)\n", bleed_on, on_vs_plain, mag_diff);
        return 0;
    }
    if (s_scale > 1 && bleed_off == 0) {
        fprintf(stderr, "gpu texscale selftest: FAIL onetoone: the copy shows no neighbour at the cell's edge at render "
                        "scale %d (vacuous: %d device pixels differ from the texture)\n", s_scale, copy_differs);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s 1:1 draws unscaled (%d device pixels of neighbour bleed without the "
           "rule); magnified draws keep the copy\n", "onetoone", bleed_off);
    return 1;
}

static int xst_cell_smart2d(void) {
    uint32_t tex[XST_W * XST_H];
    const int factor = s_xs_factor;
    xst_reset();
    s_xs_factor = 0;   /* the filter alone, on the guest's own texture */
    xst_pattern(tex, 89u);
    xst_upload(tex);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    const uint64_t n0 = s_cnt_smart2d;
    int ok = xst_draw(20.0f, 20.0f);                 /* smart 2D on */
    const uint64_t on_count = s_cnt_smart2d - n0;
    /* The same sprite with a second level, in the constant level mode at level 0: the filter takes it too, above 1x, where
     * it shows. At 1x psp.frag filters such levels itself, and the two filters read the same texel. */
    s_ge->tex_filter = 0x105u; s_ge->tex_max_level = 1u; s_ge->tex_level_mode = 1u; s_ge->tex_lod_bias = 0.0f;
    s_ge->tex_mip_addr[0] = XST_TEX; s_ge->tex_mip_bufw[0] = XST_W; s_ge->tex_mip_wlog2[0] = s_ge->tex_mip_hlog2[0] = 3u;
    ge_state_note_external_write();
    s_tmpl_ok = 0;
    const uint64_t n2 = s_cnt_smart2d;
    ok = ok && xst_draw(180.0f, 20.0f);
    const uint64_t level_count = s_cnt_smart2d - n2;
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    s_xs_smart2d = 0;
    s_tmpl_ok = 0;
    ok = ok && xst_draw(60.0f, 20.0f);               /* off */
    s_xs_smart2d = 1;
    /* A perspective triangle keeps its filter. */
    s_tmpl_ok = 0;
    GeVtx a, b, c;
    wrap_vtx(&a, 100.0f, 20.0f, 0xFFFFFFFFu); a.rw = 1.0f;   a.u = 0.0f;          a.v = 0.0f;
    wrap_vtx(&b, 140.0f, 24.0f, 0xFFFFFFFFu); b.rw = 0.5f;   b.u = 16.0f * 0.5f;  b.v = 0.0f;
    wrap_vtx(&c, 104.0f, 60.0f, 0xFFFFFFFFu); c.rw = 0.25f;  c.u = 0.0f;          c.v = 16.0f * 0.25f;
    s_ge->vtype = 0;
    ge_state_note_external_write();
    const uint64_t n1 = s_cnt_smart2d;
    ok = ok && hook_tri(&a, &b, &c, 1);
    const uint64_t tri_count = s_cnt_smart2d - n1;
    s_xs_factor = factor;
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL smart2d: draw failed\n"); return 0; }
    if (s_scale > 1 && level_count != 1u) {
        fprintf(stderr, "gpu texscale selftest: FAIL smart2d: the 1:1 sprite with a second level was classified %llu times (want 1)\n",
                (unsigned long long)level_count);
        return 0;
    }
    if (on_count != 1u || tri_count != 0u) {
        fprintf(stderr, "gpu texscale selftest: FAIL smart2d: the 1:1 sprite was classified %llu times (want 1), "
                        "the perspective triangle %llu (want 0)\n",
                (unsigned long long)on_count, (unsigned long long)tri_count);
        return 0;
    }
    /* The sprite smart 2D samples nearest reads whole texels at every render scale. At the PSP's
     * resolution the linear one does too, so the guest frame is the texture with the filter on or
     * off. Above 1x each device pixel samples at its own position (hook_sprite, #2104), so the
     * linear sprite's guest pixels blend their neighbours; the device image below checks that. */
    uint32_t want[XST_W * XST_H];
    xst_expect(tex, 0, 1, want);
    if (!xst_report("smart2d", 20, 20, want, "the filtered sprite's guest pixels are not the texture") ||
        (s_scale == 1 && !xst_report("smart2d", 60, 20, want, "the linear sprite's guest pixels are not the texture")))
        return 0;
    if (s_scale > 1) {
        uint32_t *dev = (uint32_t *)malloc((size_t)SCL_W * SCL_H * 4u);
        if (!dev || !s_cur || !xst_read_device(s_cur, dev)) {
            free(dev);
            fprintf(stderr, "gpu texscale selftest: FAIL smart2d: device readback failed\n");
            return 0;
        }
        const int nearest_blends = xst_device_blends(dev, 20, 20, tex, 1);
        const int linear_blends = xst_device_blends(dev, 60, 20, tex, 1);
        free(dev);
        if (nearest_blends != 0 || linear_blends == 0) {
            fprintf(stderr, "gpu texscale selftest: FAIL smart2d: %d blended device pixels with the filter (want 0), "
                            "%d without it (want some)\n", nearest_blends, linear_blends);
            return 0;
        }
        printf("gpu texscale selftest: PASS %-12s nearest at %dx (%d blended device pixels without it)\n",
               "smart2d", s_scale, linear_blends);
    } else {
        printf("gpu texscale selftest: PASS %-12s classified at 1x; frames identical\n", "smart2d");
    }
    return 1;
}

/* ---- texture replacement (#1880) ----------------------------------------------------------- */

static int xst_setenv(const char *name, const char *value) {
#ifdef _WIN32
    return _putenv_s(name, value ? value : "") == 0;
#else
    return value ? setenv(name, value, 1) == 0 : unsetenv(name) == 0;
#endif
}

/* The file name a pack gives the 16x16 8888 texture `t` at XST_TEX: cache key, then quick hash. */
static void xst_repl_name(const uint32_t *t, char *out, size_t cap) {
    xst_upload(t);
    const uint64_t key = nk_texrepl_cache_key(XST_TEX, 3u, 4u | (4u << 8), 0u);
    snprintf(out, cap, "%016llx%08x.png", (unsigned long long)key,
             nk_texrepl_quick_hash(SR_HOST(XST_TEX), sizeof(uint32_t) * XST_W * XST_H, XST_TEX));
}

/* What a 1:1 sprite of a texture replaced by `img` (factor rf) reads back: the copy's own lattice. */
static void xst_repl_expect(const uint32_t *img, int rf, uint32_t *want) {
    for (int y = 0; y < XST_H; y++)
        for (int x = 0; x < XST_W; x++)
            want[y * XST_W + x] = img[xst_readback_texel(0.0f, y, XST_H, rf) * XST_W * (size_t)rf +
                                      xst_readback_texel(0.0f, x, XST_W, rf)];
}

/* A pack's image replaces a texture whose hash it lists, from the draw that finds it; a rewritten
 * texture the pack does not list is never drawn from the old image (it falls back to xBRZ, which
 * scales what the pack leaves); the replaced content coming back is replaced again; the 1:1
 * rule that binds guest-resolution textures never applies to a replacement; and an authentic start
 * reads no pack, so what it draws is what a start without SR_TEX_REPLACE draws. */
static int xst_cell_replace(int f) {
    const int rf = 3, rw = XST_W * rf, rh = XST_H * rf;
    uint32_t a[XST_W * XST_H], b[XST_W * XST_H];
    uint32_t want[XST_W * XST_H], plain[XST_W * XST_H];
    uint32_t *rimg = (uint32_t *)malloc((size_t)rw * rh * 4u);
    if (!rimg) return 0;
    for (int i = 0; i < rw * rh; i++) rimg[i] = 0xFF000000u | (xst_hash(0x9000u + (uint32_t)i) & 0xFFFFFFu);
    xst_pattern(a, 61u);
    xst_pattern(b, 67u);
    char dir[400], path[480], name_a[64], err[200];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_pack", SR_SELFTEST_BUILD_ROOT);
    nk_platform_mkdir_p(dir);
    xst_repl_name(a, name_a, sizeof(name_a));
    snprintf(path, sizeof(path), "%s/%s", dir, name_a);
    int ok = synpng_write(path, rw, rh, rimg);
    if (!ok) { fprintf(stderr, "gpu texscale selftest: FAIL replace: cannot write the synthetic pack\n"); free(rimg); return 0; }

    /* The Ace gate: an authentic start (enhanced = 0) names the request and reads no pack. */
    NkTexRepl *saved = s_repl;
    s_repl = NULL;
    xst_setenv("SR_TEX_REPLACE", dir);
    tex_repl_init(0);
    const int authentic_read = s_repl != NULL;
    /* Contract 11.2 item 1: the listed texture drawn after that authentic start leaves the guest
     * framebuffer byte for byte as a start without SR_TEX_REPLACE does. Section 1 below makes the
     * same draw with the pack read and requires other bytes, so the comparison can fail. The draws
     * run in this harness's scaling state; only the start is authentic. */
    const size_t fb_bytes = (size_t)XST_STRIDE * FB_H * 4u;
    uint8_t *fb_named = (uint8_t *)malloc(fb_bytes);
    int authentic_same = 0;
    if (fb_named) {
        const int onetoone_was = s_xs_onetoone_plain;
        s_xs_onetoone_plain = 1;
        nk_tex_scale_set_sync(1);
        xst_reset();
        xst_upload(a);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        s_tmpl_ok = 0;
        int drew = xst_draw(20.0f, 140.0f);
        memcpy(fb_named, SR_HOST(XST_BASE), fb_bytes);
        tex_repl_shutdown();
        xst_setenv("SR_TEX_REPLACE", NULL);
        tex_repl_init(0);
        xst_reset();
        xst_upload(a);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        s_tmpl_ok = 0;
        drew = drew && xst_draw(20.0f, 140.0f);
        authentic_same = drew && memcmp(fb_named, SR_HOST(XST_BASE), fb_bytes) == 0;
        s_xs_onetoone_plain = onetoone_was;
        xst_setenv("SR_TEX_REPLACE", dir);
    }
    tex_repl_shutdown();
    /* The off switch (contract 11.2 item 2): this harness's Enhanced line has no texpack=on, so an
     * Enhanced start with SR_TEX_REPLACE set reads no pack either. */
    const int off_read = !ace_requested()->texpack && (tex_repl_init(1), s_repl != NULL);
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE", NULL);
    s_repl = saved;
    if (authentic_read || !authentic_same || off_read || ace_requested()->texpack) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace: %s\n",
                authentic_read ? "an authentic start read SR_TEX_REPLACE"
                : !authentic_same ? "an authentic start with SR_TEX_REPLACE set drew other framebuffer bytes "
                                    "than one without it"
                : off_read ? "an Enhanced start without texpack=on read SR_TEX_REPLACE"
                : "the harness line carries texpack=on, so the off switch is not tested");
        free(fb_named); free(rimg);
        return 0;
    }

    xst_reset();
    nk_tex_scale_set_sync(1);
    s_repl = nk_texrepl_open(dir, 0, err, sizeof(err));
    if (!s_repl) { fprintf(stderr, "gpu texscale selftest: FAIL replace: %s\n", err); free(fb_named); free(rimg); return 0; }
    const uint64_t bound0 = s_cnt_repl_bound;
    const int onetoone_saved = s_xs_onetoone_plain;

    /* 1. Listed content, with the 1:1 rule on: the replacement, from the very first draw. */
    s_xs_onetoone_plain = 1;
    xst_upload(a);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    xst_repl_expect(rimg, rf, want);
    xst_expect(a, 0, 1, plain);
    ok = xst_draw(20.0f, 140.0f);
    const int pack_differs = memcmp(fb_named, SR_HOST(XST_BASE), fb_bytes) != 0;
    s_tmpl_ok = 0;
    ok = ok && xst_draw(60.0f, 140.0f);
    s_xs_onetoone_plain = onetoone_saved;
    if (!ok || !xst_report("replace", 20, 140, want, "the first draw of a listed texture is not its replacement") ||
        !xst_report("replace", 60, 140, want, "a later draw of a listed texture is not its replacement")) goto fail;
    if (memcmp(want, plain, sizeof(want)) == 0 || s_cnt_repl_bound <= bound0) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace: the replacement is the texture (vacuous) or no replaced "
                        "bind was counted\n");
        goto fail;
    }
    if (!pack_differs) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace: the listed texture drawn with the pack read left the "
                        "framebuffer as without it (the authentic comparison is vacuous)\n");
        goto fail;
    }

    /* 2. The guest rewrites the texture to content the pack does not list: the old image is never
     * drawn; the first draw shows the new texture as it is, the next xBRZ's copy of it. */
    xst_upload(b);
    s_tmpl_ok = 0;
    ok = xst_draw(100.0f, 140.0f);
    xst_expect(b, 0, 1, plain);
    if (!ok) goto fail;
    if (xst_matches(100, 140, want)) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace: the replacement of the previous content was drawn "
                        "after the guest rewrote the texture\n");
        goto fail;
    }
    if (!xst_report("replace", 100, 140, plain, "an unlisted rewritten texture is not drawn as the game made it")) goto fail;
    s_tmpl_ok = 0;
    ok = xst_draw(140.0f, 140.0f);
    xst_expect(b, f, 1, want);
    if (!ok || !xst_report("replace", 140, 140, want, "an unlisted rewritten texture did not take xBRZ's copy")) goto fail;

    /* 3. The listed content returns: replaced again at once. */
    xst_upload(a);
    s_tmpl_ok = 0;
    ok = xst_draw(180.0f, 140.0f);
    xst_repl_expect(rimg, rf, want);
    if (!ok || !xst_report("replace", 180, 140, want, "listed content that came back is not replaced again")) goto fail;

    nk_texrepl_close(s_repl);
    s_repl = saved;
    free(fb_named); free(rimg);
    printf("gpu texscale selftest: PASS %-12s listed texture replaced at once, an unlisted rewrite never from the old image\n",
           "replace");
    return 1;
fail:
    nk_texrepl_close(s_repl);
    s_repl = saved;
    free(fb_named); free(rimg);
    return 0;
}

/* A sprite of texels [0, us) x [0, vs) over w x h guest pixels at (x, y), read back to guest VRAM. */
static int xst_quad(int x, int y, int w, int h, float us, float vs) {
    GeVtx p0, p1;
    wrap_vtx(&p0, (float)x, (float)y, 0xFFFFFFFFu); p0.u = 0.0f; p0.v = 0.0f;
    wrap_vtx(&p1, (float)(x + w), (float)(y + h), 0xFFFFFFFFu); p1.u = us; p1.v = vs;
    s_tmpl_ok = 0;
    return hook_sprite(&p0, &p1, 0) && s_cur && target_readback(s_cur);
}

/* The texel of an image `side` texels wide, standing for `cover` guest texels, that guest pixel i of an
 * xst_quad reads back when `n` pixels span `span` guest texels: the one under its first device sample,
 * clamped above 1x as xst_axis_u is, and then, where the image's texels do not fall on `lattice` steps
 * a guest texel (0: they do), the one under the centre of that step. */
static int xst_quad_texel(int i, int n, float span, float cover, int side, int lattice) {
    const float per = span / (float)n;
    float u = ((float)(i * s_scale) + 0.5f) / (float)s_scale;
    if (u < 0.5f) u = 0.5f;
    if (u > (float)n - 0.5f) u = (float)n - 0.5f;
    u *= per;
    if (lattice) u = (floorf(u * (float)lattice) + 0.5f) / (float)lattice;
    const int t = (int)floorf(u * (float)side / cover);
    return t < side ? t : side - 1;
}

static uint32_t xst_shown(int x, int y) {
    return ((const uint32_t *)SR_HOST(XST_BASE))[(size_t)y * XST_STRIDE + (size_t)x] & XST_RGB;
}

/* Opens the pack `leaf` under the build root as the renderer's, or says why not. */
static int xst_repl_use(const char *cell, const char *dir) {
    char err[200];
    s_repl = nk_texrepl_open(dir, 0, err, sizeof(err));
    if (!s_repl) fprintf(stderr, "gpu texscale selftest: FAIL %s: %s\n", cell, err);
    return s_repl != NULL;
}

static void xst_chain_state(uint32_t mode, float bias);

/* Images of any size (#2580): each stands for the 16x16 texture whole. The quad is five times the texture,
 * so every texel of an image up to 2.5 times it covers at least two pixels, and none may be missing. */
static int xst_cell_replace_size(int f) {
    (void)f;
    static const struct { int w, h, lattice; } size[] = {
        { 40, 40, 0 }, { 24, 16, 0 }, { 16, 16, 0 }, { 8, 8, 0 }, { 12, 20, 8 }, { 160, 160, 8 },
    };
    enum { SIZES = sizeof(size) / sizeof(size[0]), ZOOM = 80 };
    char dir[400], path[480], name[64];
    uint32_t tex[XST_W * XST_H];
    uint32_t *img = (uint32_t *)malloc(160u * 160u * 4u);
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_size_pack", SR_SELFTEST_BUILD_ROOT);
    int ok = img && nk_platform_mkdir_p(dir);
    for (uint32_t c = 0; ok && c < SIZES; c++) {
        xst_pattern(tex, 800u + c);
        xst_repl_name(tex, name, sizeof(name));
        snprintf(path, sizeof(path), "%s/%s", dir, name);
        for (int i = 0; i < size[c].w * size[c].h; i++) img[i] = 0xFF000000u | xst_hash((c << 20) + (uint32_t)i);
        ok = synpng_write(path, size[c].w, size[c].h, img);
    }
    /* 8x8 texels at the top left of another texture are all its image stands for: 24x24, three times them. */
    snprintf(path, sizeof(path), "%s/range.png", dir);
    for (int i = 0; ok && i < 24 * 24; i++) img[i] = 0xFF000000u | xst_hash(0x900000u + (uint32_t)i);
    ok = ok && synpng_write(path, 24, 24, img);
    /* 12x12 of a third one, by an image of their own size. */
    snprintf(path, sizeof(path), "%s/part.png", dir);
    for (int i = 0; ok && i < 12 * 12; i++) img[i] = 0xFF000000u | xst_hash(0xA00000u + (uint32_t)i);
    ok = ok && synpng_write(path, 12, 12, img);
    snprintf(path, sizeof(path), "%s/textures.ini", dir);
    FILE *ini = ok ? fopen(path, "wb") : NULL;
    ok = ini && fprintf(ini, "[options]\nhash = quick\n[hashes]\n%016llx = range.png\n%016llx = part.png\n[hashranges]\n"
                             "%08x,16,16 = 8,8\n%08x,16,16 = 12,12\n",
                        (unsigned long long)nk_texrepl_cache_key(XST_ONLY_TEX_B, 3u, 4u | (4u << 8), 0u),
                        (unsigned long long)nk_texrepl_cache_key(XST_PART_TEX, 3u, 4u | (4u << 8), 0u),
                        XST_ONLY_TEX_B, XST_PART_TEX) > 0;
    if (ini) ok = fclose(ini) == 0 && ok;
    if (!ok) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-size: cannot write the synthetic pack\n");
        free(img);
        return 0;
    }
    xst_reset();
    nk_tex_scale_set_sync(1);
    NkTexRepl *saved = s_repl;
    ok = xst_repl_use("replace-size", dir);
    for (uint32_t c = 0; ok && c <= SIZES; c++) {
        const int range = c == SIZES;
        const int iw = range ? 24 : size[c].w, ih = range ? 24 : size[c].h, lattice = range ? 0 : size[c].lattice;
        const float part = range ? 8.0f : 16.0f;
        const uint64_t bound0 = s_cnt_repl_bound;
        for (int i = 0; i < iw * ih; i++) img[i] = xst_hash((range ? 0x900000u : c << 20) + (uint32_t)i) & XST_RGB;
        xst_pattern(tex, 800u + c);
        if (range) {
            memcpy(SR_HOST(XST_ONLY_TEX_B), tex, sizeof(tex));
            xst_wrote(XST_ONLY_TEX_B, sizeof(tex));
        } else {
            xst_upload(tex);
        }
        xst_state(XST_BASE, range ? XST_ONLY_TEX_B : XST_TEX, 3u, 0, 1);
        ok = xst_quad(40, 100, ZOOM, ZOOM, part, part);
        if (!ok || s_cnt_repl_bound == bound0) {
            fprintf(stderr, "gpu texscale selftest: FAIL replace-size: a %dx%d image is not drawn for a 16x16 texture\n", iw, ih);
            ok = 0;
            break;
        }
        for (int y = 0; ok && y < ZOOM; y++)
            for (int x = 0; ok && x < ZOOM; x++) {
                const int tx = xst_quad_texel(x, ZOOM, part, part, iw, lattice), ty = xst_quad_texel(y, ZOOM, part, part, ih, lattice);
                const uint32_t got = xst_shown(40 + x, 100 + y), want = img[ty * iw + tx];
                if (got == want) continue;
                fprintf(stderr, "gpu texscale selftest: FAIL replace-size: a %dx%d image%s: pixel %d,%d shows %06x, want "
                                "%06x (texel %d,%d)\n", iw, ih, range ? " for 8x8 of the texture" : "", x, y, got, want, tx, ty);
                ok = 0;
            }
    }
    /* A side of 12 texels is no power of two, by which psp.frag's own texel reads wrap (pc_tex_wraps): its filter, which a
     * texture with mip levels takes at 1x, and its integer texture function, which a draw with a separate highlight takes. */
    for (int k = s_scale > 1; ok && k < 2; k++) {
        const uint64_t bound0 = s_cnt_repl_bound;
        for (int i = 0; i < 12 * 12; i++) img[i] = xst_hash(0xA00000u + (uint32_t)i) & XST_RGB;
        xst_pattern(tex, 850u);
        memcpy(SR_HOST(XST_PART_TEX), tex, sizeof(tex));
        xst_wrote(XST_PART_TEX, sizeof(tex));
        if (k) {
            xst_state(XST_BASE, XST_PART_TEX, 3u, 0, 0);
            s_ge->tex_func = 0u; s_ge->lighting_enable = 1; s_ge->light_mode = 1;
        } else {
            xst_chain_state(1u, 0.0f);
            s_ge->tex_addr = XST_PART_TEX; s_ge->tex_wrap = 0u;
        }
        ge_state_note_external_write();
        ok = xst_quad(40, 100, 12, 12, 12.0f, 12.0f);
        if (!ok || s_cnt_repl_bound == bound0) {
            fprintf(stderr, "gpu texscale selftest: FAIL replace-size: a 12x12 image is not drawn for 12x12 of a texture\n");
            ok = 0;
        }
        for (int i = 0; ok && i < 12 * 12; i++) {
            if (xst_shown(40 + i % 12, 100 + i / 12) == img[i]) continue;
            fprintf(stderr, "gpu texscale selftest: FAIL replace-size: a 12x12 image for 12x12 of a texture%s: pixel %d,%d shows "
                            "%06x, want %06x\n", k ? ", with a separate highlight" : " with mip levels", i % 12, i / 12,
                    xst_shown(40 + i % 12, 100 + i / 12), img[i]);
            ok = 0;
        }
    }
    nk_texrepl_close(s_repl);
    s_repl = saved;
    free(img);
    if (ok) printf("gpu texscale selftest: PASS %-12s images 2.5 times the texture, uneven, equal, smaller and 10 times it, and "
                   "two for a hash range, are drawn texel for texel\n", "replace-size");
    return ok;
}

/* Writes a w x h image of one colour as `dir`/`stem``suffix`.png. */
static int xst_solid_png(const char *dir, const char *stem, const char *suffix, int w, int h, uint32_t colour) {
    char path[600];
    uint32_t *px = (uint32_t *)malloc((size_t)w * (size_t)h * 4u);
    if (!px) return 0;
    for (int i = 0; i < w * h; i++) px[i] = colour;
    snprintf(path, sizeof(path), "%s/%s%s.png", dir, stem, suffix);
    const int ok = synpng_write(path, w, h, px);
    free(px);
    return ok;
}

/* The four levels the two cells below give their images, one colour each. */
static const uint32_t k_xst_level[4] = { 0xFF0000FFu, 0xFF00FF00u, 0xFFFF0000u, 0xFF00FFFFu };

static int xst_expect_solid(const char *cell, const char *what, int x, int y, int n, uint32_t want) {
    for (int j = 0; j < n; j++)
        for (int i = 0; i < n; i++)
            if (xst_shown(x + i, y + j) != (want & XST_RGB)) {
                fprintf(stderr, "gpu texscale selftest: FAIL %s: %s: pixel %d,%d shows %06x, want %06x\n", cell, what, i, j,
                        xst_shown(x + i, y + j), want & XST_RGB);
                return 0;
            }
    return 1;
}

/* A 64x64 image with its levels, a colour each, for a 16x16 texture with one: a 1:1 draw takes four of its
 * texels a guest pixel, 4 / scale a device pixel, so it shows level 2 at 1x, 1 at 2x and 0 from 4x. */
static int xst_cell_replace_mips(int f) {
    (void)f;
    char dir[400], name[64];
    uint32_t tex[XST_W * XST_H];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_mips_pack", SR_SELFTEST_BUILD_ROOT);
    xst_pattern(tex, 820u);
    xst_repl_name(tex, name, sizeof(name));
    name[strlen(name) - 4u] = '\0';   /* the stem */
    int ok = nk_platform_mkdir_p(dir) && xst_solid_png(dir, name, "", 64, 64, k_xst_level[0]) &&
             xst_solid_png(dir, name, "_1", 32, 32, k_xst_level[1]) && xst_solid_png(dir, name, "_2", 16, 16, k_xst_level[2]) &&
             xst_solid_png(dir, name, "_3", 8, 8, k_xst_level[3]);
    xst_reset();
    nk_tex_scale_set_sync(1);
    NkTexRepl *saved = s_repl;
    ok = ok && xst_repl_use("replace-mips", dir);
    if (ok) {
        xst_upload(tex);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        ok = xst_quad(20, 100, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid("replace-mips", "a linear draw does not show the level the render scale asks for", 20, 100, 16,
                              k_xst_level[s_scale >= 4 ? 0 : s_scale >= 2 ? 1 : 2]);
        xst_state(XST_BASE, XST_TEX, 3u, 0, 1);
        ok = ok && xst_quad(60, 100, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid("replace-mips", "a nearest draw does not show level 0", 60, 100, 16, k_xst_level[0]);
    }
    nk_texrepl_close(s_repl);
    s_repl = saved;
    if (ok) printf("gpu texscale selftest: PASS %-12s an image's own levels follow the render scale, level 0 alone under nearest\n",
                   "replace-mips");
    return ok;
}

/* The 16x16 8888 texture at XST_TEX with levels 1 (8x8) and 2 (4x4) after it, `mode` 0 automatic or 1
 * constant at `bias`. */
static void xst_chain_state(uint32_t mode, float bias) {
    xst_state(XST_BASE, XST_TEX, 3u, 0, 1);
    s_ge->tex_filter |= 4u;
    s_ge->tex_max_level = 2u;
    s_ge->tex_level_mode = mode;
    s_ge->tex_lod_bias = bias;
    for (uint32_t l = 0; l < 2u; l++) {
        s_ge->tex_mip_addr[l] = XST_TEX + (l ? 0x500u : 0x400u);
        s_ge->tex_mip_bufw[l] = XST_W >> (l + 1u);
        s_ge->tex_mip_wlog2[l] = (uint8_t)(3u - l);
        s_ge->tex_mip_hlog2[l] = (uint8_t)(3u - l);
    }
    ge_state_note_external_write();
}

static void xst_chain_level(uint32_t level, uint32_t seed) {
    const uint32_t n = (XST_W >> level) * (XST_H >> level), at = XST_TEX + (level == 2u ? 0x500u : 0x400u);
    uint32_t t[64];
    for (uint32_t i = 0; i < n; i++) t[i] = 0xFF000000u | xst_hash(seed + i);
    memcpy(SR_HOST(at), t, n * 4u);
    xst_wrote(at, n * 4u);
}

/* A texture the game mip-maps (#3397), its image 48x48. */
static int xst_cell_replace_chain(int f) {
    (void)f;
    static const char *const cell = "replace-chain";
    char dir[2][400], name[2][64], what[96];
    uint32_t tex[2][XST_W * XST_H];
    int ok = 1;
    for (uint32_t c = 0; c < 2u; c++) {
        snprintf(dir[c], sizeof(dir[c]), "%s/texrepl_gpu_chain_pack%u", SR_SELFTEST_BUILD_ROOT, (unsigned)c);
        xst_pattern(tex[c], 830u + c);
        xst_repl_name(tex[c], name[c], sizeof(name[c]));
        name[c][strlen(name[c]) - 4u] = '\0';
        ok = ok && nk_platform_mkdir_p(dir[c]);
    }
    for (int l = 0; ok && l < 3; l++) {
        char suffix[8] = "";
        if (l) snprintf(suffix, sizeof(suffix), "_%d", l);
        ok = xst_solid_png(dir[0], name[0], suffix, 48 >> l, 48 >> l, k_xst_level[l]);
    }
    ok = ok && xst_solid_png(dir[1], name[1], "", 48, 48, 0xFF808000u);   /* level 0 alone */
    xst_reset();
    nk_tex_scale_set_sync(1);
    NkTexRepl *saved = s_repl;
    ok = ok && xst_repl_use(cell, dir[0]);
    if (!ok) { nk_texrepl_close(s_repl); s_repl = saved; return 0; }

    /* 1. Constant mode: the level the game names. Automatic mode: the level its footprint gives, one
     * texel a guest pixel, two and four, at any render scale. */
    xst_upload(tex[0]);
    xst_chain_level(1u, 0x830u);
    xst_chain_level(2u, 0x840u);
    for (int l = 0; ok && l < 3; l++) {
        xst_chain_state(1u, (float)l);
        snprintf(what, sizeof(what), "constant level %d does not show that level of the image", l);
        ok = xst_quad(20 + 40 * l, 100, 16, 16, 16.0f, 16.0f) && xst_expect_solid(cell, what, 20 + 40 * l, 100, 16, k_xst_level[l]);
        xst_chain_state(0u, 0.0f);
        snprintf(what, sizeof(what), "an automatic draw %d texels a pixel does not show level %d", 1 << l, l);
        ok = ok && xst_quad(20 + 40 * l, 140, 16 >> l, 16 >> l, 16.0f, 16.0f) &&
             xst_expect_solid(cell, what, 20 + 40 * l, 140, 16 >> l, k_xst_level[l]);
    }

    /* 2. The game rewrites level 2 alone: the copy made for the old bytes is stale, and the image, which
     * level 0 names, is stored again for the new ones. */
    const uint64_t uploads0 = s_cnt_xs_uploads, stale0 = s_cnt_xs_stale;
    xst_chain_level(2u, 0x850u);
    xst_chain_state(1u, 1.0f);
    ok = ok && xst_quad(20, 180, 16, 16, 16.0f, 16.0f) &&
         xst_expect_solid(cell, "after a rewrite of level 2, level 1", 20, 180, 16, k_xst_level[1]);
    if (ok && (s_cnt_xs_uploads == uploads0 || s_cnt_xs_stale == stale0)) {
        fprintf(stderr, "gpu texscale selftest: FAIL %s: new bytes in level 2 left the copy of the old ones in use\n", cell);
        ok = 0;
    }

    /* 3. A pack with level 0 alone: the levels the game samples are made from it. */
    nk_texrepl_close(s_repl);
    s_repl = NULL;
    ok = ok && xst_repl_use(cell, dir[1]);
    if (ok) {
        xst_upload(tex[1]);
        const uint64_t bound0 = s_cnt_repl_bound;
        xst_chain_state(1u, 2.0f);
        ok = xst_quad(60, 180, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid(cell, "level 2 of an image with level 0 alone", 60, 180, 16, 0xFF808000u);
        if (ok && s_cnt_repl_bound == bound0) {
            fprintf(stderr, "gpu texscale selftest: FAIL %s: an image with level 0 alone is not drawn\n", cell);
            ok = 0;
        }
        /* A worker makes them: until it has, the texture is drawn as the game made it. */
        nk_tex_scale_set_sync(0);
        nk_tex_scale_set_hold(1);
        xst_chain_level(1u, 0x860u);
        const uint64_t bound1 = s_cnt_repl_bound;
        ok = ok && xst_quad(100, 180, 16, 16, 16.0f, 16.0f);
        const int waited = s_cnt_repl_bound == bound1;
        nk_tex_scale_set_hold(0);
        nk_tex_scale_wait_idle();
        ok = ok && xst_quad(100, 180, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid(cell, "level 2 once the worker made it", 100, 180, 16, 0xFF808000u);
        if (ok && !waited) {
            fprintf(stderr, "gpu texscale selftest: FAIL %s: a copy was drawn before its levels were made\n", cell);
            ok = 0;
        }
    }
    /* 4. Levels that do not halve lie side by side in one image, and psp.frag reads there where each one
     * lies (tex_sheet_upload, #6074). A pack's image says no such thing, so this texture stays as the game
     * made it. Failing before: the pack's image was read as if it were that one. */
    nk_texrepl_close(s_repl);
    s_repl = NULL;
    nk_tex_scale_set_sync(1);
    ok = ok && xst_repl_use(cell, dir[0]);
    if (ok) {
        uint32_t own[2][64];
        for (int i = 0; i < 128; i++) own[i / 64][i % 64] = 0xFF3060C0u;
        xst_upload(tex[0]);
        memcpy(SR_HOST(XST_TEX + 0x400u), own, sizeof own);
        xst_wrote(XST_TEX + 0x400u, (uint32_t)sizeof own);
        xst_chain_state(1u, 1.0f);
        s_ge->tex_mip_bufw[1] = 8u;
        s_ge->tex_mip_wlog2[1] = s_ge->tex_mip_hlog2[1] = 3u;   /* level 2 as large as level 1 */
        ge_state_note_external_write();
        const uint64_t bound2 = s_cnt_repl_bound;
        ok = xst_quad(140, 180, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid(cell, "a texture whose levels do not halve", 140, 180, 16, 0xFF3060C0u);
        if (ok && s_cnt_repl_bound != bound2) {
            fprintf(stderr, "gpu texscale selftest: FAIL %s: a texture whose levels do not halve is drawn from "
                            "the pack\n", cell);
            ok = 0;
        }
    }
    nk_texrepl_close(s_repl);
    s_repl = saved;
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);   /* the cells after this one draw a texture with one level */
    if (ok) printf("gpu texscale selftest: PASS %-12s a mip-mapped texture is replaced level for level, constant and automatic, "
                   "missing levels made, any level's new bytes noticed\n", cell);
    return ok;
}

/* Images smaller than the game's mip levels (#2580): a pack made from a dump lists a file for each of the
 * texture's levels, so a small image has more files than levels. The files past its 1x1 level are not
 * used, and the image is drawn all the same. */
static int xst_cell_replace_tiny(int f) {
    (void)f;
    static const char *const cell = "replace-tiny";
    static const struct { int side, game_levels; const char *what; } k[3] = {
        { 2, 3, "a 2x2 image listed with three levels, for a texture with three" },
        { 1, 3, "a 1x1 image listed with three levels, for a texture with three" },
        { 1, 1, "a 1x1 image listed with three levels, for a texture with one" },
    };
    char dir[400], name[64], what[160];
    uint32_t tex[XST_W * XST_H];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_tiny_pack", SR_SELFTEST_BUILD_ROOT);
    int ok = nk_platform_mkdir_p(dir);
    for (uint32_t c = 0; ok && c < 3u; c++) {
        xst_pattern(tex, 840u + c);
        xst_repl_name(tex, name, sizeof(name));
        name[strlen(name) - 4u] = '\0';
        for (int l = 0; ok && l < 3; l++) {
            const int side = k[c].side >> l > 0 ? k[c].side >> l : 1;
            char suffix[8] = "";
            if (l) snprintf(suffix, sizeof(suffix), "_%d", l);
            ok = xst_solid_png(dir, name, suffix, side, side, k_xst_level[l]);
        }
    }
    xst_reset();
    nk_tex_scale_set_sync(1);
    NkTexRepl *saved = s_repl;
    ok = ok && xst_repl_use(cell, dir);
    for (uint32_t c = 0; ok && c < 3u; c++) {
        const int last = k[c].side == 2 ? 1 : 0;   /* the image's 1x1 level */
        xst_pattern(tex, 840u + c);
        xst_upload(tex);
        xst_chain_level(1u, 0x870u);
        xst_chain_level(2u, 0x880u);
        for (int l = 0; ok && l < k[c].game_levels; l++) {
            const int x = 20 + 40 * l, y = 100 + 40 * (int)c;
            const uint64_t bound0 = s_cnt_repl_bound;
            if (k[c].game_levels > 1) xst_chain_state(1u, (float)l);
            else xst_state(XST_BASE, XST_TEX, 3u, 1, 1);   /* filtered linearly, so its levels are looked up */
            snprintf(what, sizeof(what), "%s, level %d", k[c].what, l);
            ok = xst_quad(x, y, 16, 16, 16.0f, 16.0f);
            if (ok && s_cnt_repl_bound == bound0) {
                fprintf(stderr, "gpu texscale selftest: FAIL %s: %s, is not drawn\n", cell, what);
                ok = 0;
            }
            ok = ok && xst_expect_solid(cell, what, x, y, 16, k_xst_level[l < last ? l : last]);
        }
    }
    nk_texrepl_close(s_repl);
    s_repl = saved;
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (ok) printf("gpu texscale selftest: PASS %-12s 1x1 and 2x2 images listed with more levels than they have are drawn\n", cell);
    return ok;
}

/* A mip-mapped texture whose level 2 is at XST_RTT: replaced while that is plain VRAM, and drawn as the GE
 * made it once a render target the GE drew lies there, whose pixels no pack image may stand for. */
static int xst_cell_replace_target(int f) {
    (void)f;
    static const char *const cell = "replace-target";
    const uint32_t drawn = 0xFF3355AAu;
    char dir[400], name[64];
    uint32_t tex[XST_W * XST_H];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_target_pack", SR_SELFTEST_BUILD_ROOT);
    xst_pattern(tex, 850u);
    xst_repl_name(tex, name, sizeof(name));
    name[strlen(name) - 4u] = '\0';
    int ok = nk_platform_mkdir_p(dir) && xst_solid_png(dir, name, "", 32, 32, k_xst_level[0]);
    xst_reset();
    nk_tex_scale_set_sync(1);
    NkTexRepl *saved = s_repl;
    ok = ok && xst_repl_use(cell, dir);
    if (ok) {
        xst_upload(tex);
        xst_chain_level(1u, 0x890u);
        memset(SR_HOST(XST_RTT), 0, XST_STRIDE * FB_H * 4u);
        xst_wrote(XST_RTT, XST_STRIDE * FB_H * 4u);
        xst_chain_state(1u, 2.0f);
        s_ge->tex_mip_addr[1] = XST_RTT;
        ge_state_note_external_write();
        const uint64_t bound0 = s_cnt_repl_bound;
        ok = xst_quad(20, 100, 16, 16, 16.0f, 16.0f) &&
             xst_expect_solid(cell, "level 2 outside every target", 20, 100, 16, k_xst_level[0]);
        if (ok && s_cnt_repl_bound == bound0) {
            fprintf(stderr, "gpu texscale selftest: FAIL %s: the image is not drawn while no target is there\n", cell);
            ok = 0;
        }
    }
    if (ok) {
        GeVtx p0, p1;
        s_xst_rtt_target = 1;   /* the draws below write it back */
        xst_state(XST_RTT, XST_TEX, 3u, 0, 1);
        s_ge->tex_enable = 0;
        ge_state_note_external_write();
        wrap_vtx(&p0, 0.0f, 0.0f, drawn);
        wrap_vtx(&p1, 64.0f, 64.0f, drawn);
        s_tmpl_ok = 0;
        ok = hook_sprite(&p0, &p1, 0) && submit_pending();
        xst_chain_state(1u, 2.0f);
        s_ge->tex_mip_addr[1] = XST_RTT;
        ge_state_note_external_write();
        const uint64_t bound0 = s_cnt_repl_bound;
        ok = ok && xst_quad(60, 100, 16, 16, 16.0f, 16.0f);
        if (ok && s_cnt_repl_bound != bound0) {
            fprintf(stderr, "gpu texscale selftest: FAIL %s: a texture with a level in a render target is drawn from the pack\n", cell);
            ok = 0;
        }
        ok = ok && xst_expect_solid(cell, "level 2 inside a target", 60, 100, 16, drawn);
    }
    nk_texrepl_close(s_repl);
    s_repl = saved;
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (ok) printf("gpu texscale selftest: PASS %-12s a texture with a mip level in a render target is never replaced\n", cell);
    return ok;
}

/* A replacement image for a 16x16 texture at factor rf, the same bytes wherever a cell needs it. */
static uint32_t *xst_repl_image(int rf, uint32_t salt) {
    const int n = XST_W * rf * XST_H * rf;
    uint32_t *img = (uint32_t *)malloc((size_t)n * 4u);
    if (img)
        for (int i = 0; i < n; i++) img[i] = 0xFF000000u | (xst_hash(salt + (uint32_t)i) & 0xFFFFFFu);
    return img;
}

/* A palette texture (CLUT8) listed by a pack file named the way PPSSPP names it: the key and the
 * palette identity are written out here from PPSSPP's formula (TextureCacheCommon.cpp: XXH32 of the
 * loaded palette bytes, seed 0xC0108888, xor the CLUTFORMAT word with its 0xC5 opcode) and the
 * data hash is the quick hash, none of it through nk_texrepl_clut_identity or nk_texrepl_cache_key.
 * The texture is drawn from the pack's image; the build with NK_TEXREPL_MUTANT_NO_CLUTFORMAT_XOR
 * leaves the xor out of the identity and must fail here, for that reason. */
static int xst_cell_replace_palette(int f) {
    (void)f;
    const int rf = 2, rw = XST_W * rf, rh = XST_H * rf;
    uint32_t pat[XST_W * XST_H], want[XST_W * XST_H];
    uint8_t *idx = (uint8_t *)SR_HOST(XST_TEX);
    uint32_t *rimg = xst_repl_image(rf, 0xB000u);
    if (!rimg) return 0;
    xst_reset();
    nk_tex_scale_set_sync(1);
    xst_pattern(pat, 9u);
    for (int i = 0; i < XST_W * XST_H; i++) idx[i] = (uint8_t)(pat[i] & 0x0Fu);
    xst_wrote(XST_TEX, XST_W * XST_H);
    xst_state(XST_BASE, XST_TEX, 5u, 1, 1);          /* CLUT8; the state reset clears the palette */
    for (uint32_t j = 0; j < 256u; j++) {
        uint32_t entry = 0xFF000000u | (xst_hash(0xC00u + j * 5u) & 0xFFFFFFu);
        memcpy(&s_ge->clutram[j * 4u], &entry, 4);
    }
    s_ge->clut_fmt = 3u | (0xFFu << 8);              /* 8888, shift 0, mask 0xFF, start 0 */
    ge_clut_note_load(256u * 4u);                    /* what GE_LOADCLUT records for a 1 KiB load */
    ge_state_note_external_write();
    xst_clut_wrote();

    uint32_t last = 0, max = 0;
    ge_clut_load_extent(&last, &max);
    const uint32_t loaded = last < max ? last : max;
    const uint32_t cluthash = nk_texrepl_xxh32(s_ge->clutram, loaded, 0xC0108888u) ^ (0xC5000000u | s_ge->clut_fmt);
    const uint64_t key = (((uint64_t)(XST_TEX & 0x3FFFFFFFu) << 32) | (4u | (4u << 8))) ^ cluthash;
    char dir[400], path[480], name[64], err[200];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_pal_pack", SR_SELFTEST_BUILD_ROOT);
    nk_platform_mkdir_p(dir);
    snprintf(name, sizeof(name), "%016llx%08x.png", (unsigned long long)key,
             nk_texrepl_quick_hash(idx, XST_W * XST_H, XST_TEX));
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    if (!synpng_write(path, rw, rh, rimg)) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-palette: cannot write the synthetic pack\n");
        free(rimg);
        return 0;
    }
    NkTexRepl *saved = s_repl;
    s_repl = nk_texrepl_open(dir, 0, err, sizeof(err));
    if (!s_repl) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-palette: %s\n", err);
        s_repl = saved;
        free(rimg);
        return 0;
    }
    xst_repl_expect(rimg, rf, want);
    int ok = xst_draw(20.0f, 140.0f);
    s_tmpl_ok = 0;
    ok = ok && xst_draw(60.0f, 140.0f);
    NkTexReplStats st;
    nk_texrepl_stats(s_repl, &st);
    nk_texrepl_close(s_repl);
    s_repl = saved;
    free(rimg);
    if (!ok || !xst_report("replace-palette", 20, 140, want, "a CLUT8 texture a PPSSPP-named file lists is not drawn from the pack's image")) return 0;
    if (st.hits < 1u) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-palette: no pack hit was counted\n");
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s a CLUT8 texture a PPSSPP-named file lists is drawn from the pack\n",
           "replace-pal");
    return 1;
}

/* ---- the pack alone (SR_TEX_REPLACE with no texture scaling), the documented default use ------
 * `--repl-only` in the harness: gegpu_texrepl_only_prepare writes the pack and names it before the
 * renderer starts, so gegpu_init's own tex_repl_init reads it with s_xs_factor 0 (the pool doubling,
 * the scaled-copy budget fallback and the shutdown path are what make that work); the cell then
 * draws a listed texture, which an address-only file lists, and an unlisted one. */

/* The dump cells write into folders whose names hold an accented letter and a CJK ideograph, as a
 * user data folder under a user name like that does: every file call is a wide-path one. */
#define XST_DUMP_NONASCII " \xC3\xA9\xE6\x97\xA5"   /* " ", U+00E9, U+65E5 in UTF-8 */
#define XST_DUMP_VIDEO (XST_TEX + 0x20000u)       /* a movie picture's address (dump cell only) */
#define XST_DUMP_OTHER (XST_TEX + 0x2000u)        /* a second texture address */
void ge_set_frame(uint32_t frame);   /* ge.c: the VBLANK a movie span's age is counted in */

static int xst_dump_has(const char *dir, const char *name) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    return nk_platform_file_exists(path);
}

static int xst_dump_fail(const char *why) {
    fprintf(stderr, "gpu texscale selftest: FAIL dump: %s\n", why);
    gegpu_texdump_stop();
    return 0;
}

/* A clean folder `<build root>/<leaf>` with the non-ASCII suffix, into `dir`. The build root is
 * made a full path first: the dump takes only a full path, as the launcher's user data folder is. */
static void xst_dump_folder(char *dir, size_t cap, const char *leaf) {
    static char root[400];
    if (!root[0] && !nk_platform_absolute_path(SR_SELFTEST_BUILD_ROOT, root, sizeof(root)))
        snprintf(root, sizeof(root), "%s", SR_SELFTEST_BUILD_ROOT);   /* then the dump refuses it, and says so */
    snprintf(dir, cap, "%s/%s" XST_DUMP_NONASCII, root, leaf);
    (void)nk_platform_remove_tree(dir, NULL);   /* an earlier run's files */
}

/* The 16x16 8888 texture `t` at `addr`, with the state that draws it. */
static void xst_dump_upload_at(uint32_t addr, const uint32_t *t) {
    memcpy(SR_HOST(addr), t, sizeof(uint32_t) * XST_W * XST_H);
    xst_wrote(addr, sizeof(uint32_t) * XST_W * XST_H);
    xst_state(XST_BASE, addr, 3u, 1, 1);
}

static int xst_dump_draw(void) {
    s_tmpl_ok = 0;
    return xst_draw(20.0f, 140.0f);
}

/* The files in `dir`. */
static bool xst_dump_count_file(const char *name, void *ctx) {
    (void)name;
    ++*(int *)ctx;
    return true;
}
static int xst_dump_files(const char *dir) {
    int n = 0;
    return nk_platform_list_files(dir, xst_dump_count_file, &n) ? n : -1;
}

/* The width and height a PNG's IHDR gives, or 0. */
static int xst_dump_png_size(const char *dir, const char *name, uint32_t *w, uint32_t *h) {
    char path[600];
    unsigned char b[24];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = nk_fopen_utf8(path, "rb");
    const size_t got = fp ? fread(b, 1, sizeof(b), fp) : 0u;
    if (fp) fclose(fp);
    if (got != sizeof(b) || memcmp(b + 12, "IHDR", 4u) != 0) return 0;
    *w = ((uint32_t)b[16] << 24) | ((uint32_t)b[17] << 16) | ((uint32_t)b[18] << 8) | b[19];
    *h = ((uint32_t)b[20] << 24) | ((uint32_t)b[21] << 16) | ((uint32_t)b[22] << 8) | b[23];
    return 1;
}

/* Back to a dump that goes on, for the next check: the run's budget and file limit as at start. */
static void xst_dump_resume(void) {
    s_dump.stop = TEX_DUMP_GOING;
    s_dump.budget = (uint64_t)TEX_DUMP_DEFAULT_BUDGET_MB << 20;
    s_dump.max_files = TEX_DUMP_DEFAULT_MAX_FILES;
}

static int xst_dump_start(const char *dir) {
    char err[200];
    if (gegpu_texdump_start(dir, err, sizeof(err))) return 1;
    fprintf(stderr, "gpu texscale selftest: FAIL dump: the dump did not start (%s)\n", err);
    return 0;
}

static int xst_cell_dump(int f) {
    (void)f;
    uint32_t a[XST_W * XST_H], b[XST_W * XST_H], c[XST_W * XST_H], d[XST_W * XST_H];
    xst_pattern(a, 101u);
    xst_pattern(b, 103u);
    xst_pattern(c, 107u);
    xst_pattern(d, 109u);
    char dir[400], path[600], name_a[64], name_b[64], name_c[64], name_d[64], err[200];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu");
    xst_repl_name(a, name_a, sizeof(name_a));
    xst_repl_name(b, name_b, sizeof(name_b));
    xst_repl_name(c, name_c, sizeof(name_c));
    xst_repl_name(d, name_d, sizeof(name_d));
    xst_reset();
    nk_tex_scale_set_sync(1);
    memset(&s_dump, 0, sizeof(s_dump));   /* a run of its own: the budget and file count from zero */

    /* 1. An authentic run refuses the dump. */
    const int ace_saved = g_ace_on;
    g_ace_on = 0;
    const int authentic_started = gegpu_texdump_start(dir, err, sizeof(err));
    const int authentic_row = gegpu_texdump_row();
    g_ace_on = ace_saved;
    if (authentic_started || authentic_row != 0) return xst_dump_fail("an authentic run started the dump or offered its row");

    /* 2. Off: a drawn texture is not written. */
    xst_upload(b);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    if (gegpu_texdump_row() != 1 || xst_dump_has(dir, name_b)) return xst_dump_fail("a texture was written while the dump was off");

    /* 3. On: the texture already in the cache (drawn again, a cache hit) and new content at the
     * same address (a decode) are both written, under the names a pack gives them, in a folder
     * whose name is not ASCII. */
    xst_setenv("SR_DISC_ID", "TEST00042");
    const int started = gegpu_texdump_start(dir, err, sizeof(err));
    xst_setenv("SR_DISC_ID", NULL);
    if (!started) return xst_dump_fail(err);
    if (gegpu_texdump_row() != 2 || !xst_dump_has(dir, "textures.ini")) return xst_dump_fail("the dump did not start with a textures.ini");
    {
        /* Its [games] names the run's game, so the player takes the folder as this game's pack. */
        char ini[600], text[600];
        snprintf(ini, sizeof(ini), "%s/textures.ini", dir);
        FILE *fi = nk_fopen_utf8(ini, "rb");
        const size_t got = fi ? fread(text, 1, sizeof(text) - 1u, fi) : 0u;
        if (fi) fclose(fi);
        text[got] = '\0';
        if (!strstr(text, "[games]\nTEST00042 = textures.ini\n"))
            return xst_dump_fail("the dump's textures.ini does not name the run's game in [games]");
        static const char note[] =
            "; Made by Nakagawa's texture dump. Each PNG is named after its texture. You can enlarge\n"
            "; them up to 2048 pixels a side. Keep the names, then choose this folder as the game's\n"
            "; texture pack.\n";
        if (strncmp(text, note, sizeof(note) - 1u) != 0)
            return xst_dump_fail("the dump's textures.ini does not open with its note");
    }
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    if (!xst_dump_has(dir, name_b)) return xst_dump_fail("a texture already in the cache was not written when drawn again");
    xst_upload(a);
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    if (!xst_dump_has(dir, name_a)) return xst_dump_fail("a newly decoded texture was not written");
    {
        unsigned long long saved = 0, changing = 9;
        const char *stopped = "x";
        gegpu_texdump_status(&saved, &changing, &stopped);
        if (saved != 2u || changing != 0u || stopped != NULL) return xst_dump_fail("the row's status does not count the two files");
    }

    /* 4. The folder reads back as a pack holding each texture's own pixels, and its own [games]
     * line is not reported as an override that is not applied. */
    NkTexRepl *pack = nk_texrepl_open(dir, 0, err, sizeof(err));
    if (!pack) return xst_dump_fail(err);
    int same = 1, games_note = 0;
    for (int k = 0; k < 2 && same; k++) {
        const uint32_t *t = k ? b : a;
        NkTexReplId id;
        memset(&id, 0, sizeof(id));
        id.addr = XST_TEX;
        id.format = 3u;
        id.dim = 4u | (4u << 8);
        id.hash = nk_texrepl_quick_hash(t, sizeof(uint32_t) * XST_W * XST_H, XST_TEX);
        NkTexReplHit hit;
        if (!nk_texrepl_lookup(pack, &id, &hit)) { same = 0; break; }
        same = hit.w == XST_W && hit.h == XST_H && memcmp(hit.rgba, t, sizeof(uint32_t) * XST_W * XST_H) == 0;
        nk_texrepl_unpin(pack, &hit);
    }
    for (size_t i = 0; i < nk_texrepl_diag_count(pack); i++)
        if (strstr(nk_texrepl_diag(pack, i), "[games]")) games_note = 1;
    nk_texrepl_close(pack);
    if (!same) return xst_dump_fail("the dump folder, read as a pack, does not give the textures' own pixels");
    if (games_note) return xst_dump_fail("the reader reports the dump's own [games] line as not applied");

    /* 5. Started again: content already in the folder is counted, not written again. */
    gegpu_texdump_stop();
    const unsigned long long written0 = s_dump.written, present0 = s_dump.present;
    if (!xst_dump_start(dir)) return 0;
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    if (s_dump.written != written0 || s_dump.present <= present0)
        return xst_dump_fail("a texture the folder already holds was written again");

    /* 6. A file the player put there (an enlarged image saved in place) is never replaced. */
    {
        static const char mine[] = "the player's own image";
        char buf[64];
        snprintf(path, sizeof(path), "%s/%s", dir, name_d);
        FILE *fo = nk_fopen_utf8(path, "wb");
        const int put = fo && fwrite(mine, 1, sizeof(mine) - 1u, fo) == sizeof(mine) - 1u;
        if (fo) fclose(fo);
        if (!put) return xst_dump_fail("the test could not write the player's file");
        const unsigned long long w0 = s_dump.written, p0 = s_dump.present;
        xst_upload(d);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        FILE *fi = nk_fopen_utf8(path, "rb");
        const size_t got = fi ? fread(buf, 1, sizeof(buf) - 1u, fi) : 0u;
        if (fi) fclose(fi);
        buf[got] = '\0';
        if (strcmp(buf, mine) != 0 || s_dump.written != w0 || s_dump.present != p0 + 1u)
            return xst_dump_fail("a file already in the folder was replaced");
    }

    /* 7. A movie picture is skipped: the movie decoders note where they write. */
    {
        const unsigned long long w0 = s_dump.written, k0 = s_dump.skipped;
        sr_video_frame_note(XST_DUMP_VIDEO, sizeof(uint32_t) * XST_W * XST_H);
        xst_dump_upload_at(XST_DUMP_VIDEO, c);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.written != w0 || s_dump.skipped != k0 + 1u) return xst_dump_fail("a movie picture was dumped");
        s_cnt_present_gpu++;
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.written != w0 || s_dump.skipped != k0 + 1u)
            return xst_dump_fail("a movie picture drawn again was dumped, or counted twice");
        /* Once the movie no longer writes there (its span is past ge.c's 120 VBLANKs), the same
         * entry's texture is a texture the game loaded at that address: it is written. This cell
         * runs at VBLANK 0 (nothing else here sets the frame), so 1000 is well past the span. */
        ge_set_frame(1000u);
        s_cnt_present_gpu++;
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.written != w0 + 1u || s_dump.skipped != k0 + 1u)
            return xst_dump_fail("a texture at a movie's old address was not dumped once the movie ended");
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    }

    /* 8. The budget: a file that would pass it is not written, and the dump stops and says why. */
    s_dump.budget = s_dump.written_bytes;
    xst_upload(c);
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    if (xst_dump_has(dir, name_c) || s_dump.stop != TEX_DUMP_STOP_BUDGET) return xst_dump_fail("a file past the budget was written");
    {
        const char *stopped = NULL;
        gegpu_texdump_status(NULL, NULL, &stopped);
        if (!stopped || !strstr(stopped, "budget")) return xst_dump_fail("the row does not say the budget stopped the dump");
        /* The budget is the run's: turned on again, the dump stays stopped and says so. */
        gegpu_texdump_stop();
        if (!xst_dump_start(dir)) return 0;
        stopped = NULL;
        gegpu_texdump_status(NULL, NULL, &stopped);
        if (!stopped || s_dump.stop != TEX_DUMP_STOP_BUDGET) return xst_dump_fail("a spent budget was forgotten when the dump was turned on again");
    }
    gegpu_texdump_stop();
    if (gegpu_texdump_row() != 1) return xst_dump_fail("the row does not read off after the dump stops");
    xst_dump_resume();

    /* 9. The file limit: one more file is written, then the dump stops and says why. */
    if (!xst_dump_start(dir)) return 0;
    s_dump.max_files = s_dump.written + 1u;
    {
        uint32_t e1[XST_W * XST_H], e2[XST_W * XST_H];
        xst_pattern(e1, 211u);
        xst_pattern(e2, 223u);
        const unsigned long long w0 = s_dump.written;
        xst_upload(e1);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        xst_upload(e2);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        const char *stopped = NULL;
        gegpu_texdump_status(NULL, NULL, &stopped);
        if (s_dump.written != w0 + 1u || s_dump.stop != TEX_DUMP_STOP_COUNT || !stopped || !strstr(stopped, "file limit"))
            return xst_dump_fail("the file limit did not stop the dump after one more file");
    }
    gegpu_texdump_stop();
    xst_dump_resume();

    /* 10. The first write that fails (here the folder is gone) stops the whole dump; no texture
     * after it is tried. Turned on again, it tries again. */
    if (!xst_dump_start(dir)) return 0;
    if (!nk_platform_remove_tree(dir, NULL)) return xst_dump_fail("the test could not remove the dump folder");
    {
        uint32_t g1[XST_W * XST_H], g2[XST_W * XST_H];
        xst_pattern(g1, 227u);
        xst_pattern(g2, 229u);
        const unsigned long long w0 = s_dump.written, f0 = s_dump.failed;
        xst_upload(g1);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        const char *stopped = NULL;
        gegpu_texdump_status(NULL, NULL, &stopped);
        if (s_dump.stop != TEX_DUMP_STOP_WRITE || s_dump.failed != f0 + 1u || !stopped || !strstr(stopped, "could not be written"))
            return xst_dump_fail("a failed write did not stop the dump and say why");
        if (!nk_platform_mkdir_p(dir)) return xst_dump_fail("the test could not make the folder again");
        xst_upload(g2);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.failed != f0 + 1u || s_dump.written != w0 || xst_dump_files(dir) != 0)
            return xst_dump_fail("a texture was tried after the dump stopped on a failed write");
        gegpu_texdump_stop();
        if (!xst_dump_start(dir)) return 0;
        if (s_dump.stop != TEX_DUMP_GOING) return xst_dump_fail("turned on again, the dump stays stopped by an earlier write");
        xst_upload(g2);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.written != w0 + 1u) return xst_dump_fail("turned on again, the dump does not write");
    }

    /* 11. An address whose texture is new in every present (an animation) stops being dumped after
     * TEX_DUMP_CHURN_RUN presents in a row, with one note; another address goes on. */
    {
        /* Past the gap first: the texture written just above does not start the run. */
        s_cnt_present_gpu += TEX_DUMP_CHURN_GAP + 1u;
        const unsigned long long w0 = s_dump.written;
        uint32_t frame[XST_W * XST_H];
        for (uint32_t k = 0; k < TEX_DUMP_CHURN_RUN + 5u; k++) {
            xst_pattern(frame, 1000u + k);
            xst_upload(frame);
            s_cnt_present_gpu++;   /* a present between the frames */
            if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        }
        unsigned long long changing = 0;
        gegpu_texdump_status(NULL, &changing, NULL);
        if (s_dump.written != w0 + (TEX_DUMP_CHURN_RUN - 1u) || s_dump.churn_addrs != 1u || changing != 1u ||
            s_dump.changing != 6u || s_dump.stop != TEX_DUMP_GOING)
            return xst_dump_fail("an animated texture was not cut off after its run, or not counted");
        xst_pattern(frame, 3001u);
        xst_dump_upload_at(XST_DUMP_OTHER, frame);
        s_cnt_present_gpu++;
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        if (s_dump.written != w0 + TEX_DUMP_CHURN_RUN) return xst_dump_fail("another address stopped being dumped with the animated one");
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        /* Within TEX_DUMP_CHURN_QUIET presents of its last change, the cut-off address stays cut off. */
        s_cnt_present_gpu += TEX_DUMP_CHURN_QUIET - 2u;
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        gegpu_texdump_status(NULL, &changing, NULL);
        if (s_dump.written != w0 + TEX_DUMP_CHURN_RUN || s_dump.churn_addrs != 1u || changing != 1u)
            return xst_dump_fail("an animated texture was dumped, or no longer counted, before it held still");
        /* Once it has held still that long, its last content (skipped while it changed) is written,
         * and the address is no longer counted as cut off. */
        s_cnt_present_gpu += 4u;
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        gegpu_texdump_status(NULL, &changing, NULL);
        if (s_dump.written != w0 + TEX_DUMP_CHURN_RUN + 1u || s_dump.churn_addrs != 0u || changing != 0u)
            return xst_dump_fail("an animated texture that held still was not dumped again");
    }
    gegpu_texdump_stop();

    /* 12. SR_TEX_DUMP_BUDGET_MB and SR_TEX_DUMP_MAX_FILES take a whole number in range, nothing else. */
    {
        static const char *const bad_mb[] = { "0", "65537", "12abc", "+5", " 5", "-1", "99999999999999999999" };
        for (size_t i = 0; i < sizeof(bad_mb) / sizeof(bad_mb[0]); i++) {
            xst_setenv("SR_TEX_DUMP_BUDGET_MB", bad_mb[i]);
            const int took = gegpu_texdump_start(dir, err, sizeof(err));
            gegpu_texdump_stop();
            if (took || !strstr(err, "SR_TEX_DUMP_BUDGET_MB")) {
                xst_setenv("SR_TEX_DUMP_BUDGET_MB", NULL);
                return xst_dump_fail("a malformed or out-of-range SR_TEX_DUMP_BUDGET_MB was taken");
            }
        }
        static const struct { const char *v; uint64_t mb; } good_mb[] = { {"1", 1u}, {"65536", 65536u}, {"", 4096u}, {NULL, 4096u} };
        for (size_t i = 0; i < sizeof(good_mb) / sizeof(good_mb[0]); i++) {
            xst_setenv("SR_TEX_DUMP_BUDGET_MB", good_mb[i].v);
            const int took = xst_dump_start(dir);
            const uint64_t budget = s_dump.budget;
            gegpu_texdump_stop();
            if (!took || budget != good_mb[i].mb << 20) {
                xst_setenv("SR_TEX_DUMP_BUDGET_MB", NULL);
                return xst_dump_fail("a valid SR_TEX_DUMP_BUDGET_MB was not taken as given");
            }
        }
        xst_setenv("SR_TEX_DUMP_BUDGET_MB", NULL);
        static const char *const bad_n[] = { "0", "1000001", "7x", "+7" };
        for (size_t i = 0; i < sizeof(bad_n) / sizeof(bad_n[0]); i++) {
            xst_setenv("SR_TEX_DUMP_MAX_FILES", bad_n[i]);
            const int took = gegpu_texdump_start(dir, err, sizeof(err));
            gegpu_texdump_stop();
            if (took || !strstr(err, "SR_TEX_DUMP_MAX_FILES")) {
                xst_setenv("SR_TEX_DUMP_MAX_FILES", NULL);
                return xst_dump_fail("a malformed or out-of-range SR_TEX_DUMP_MAX_FILES was taken");
            }
        }
        xst_setenv("SR_TEX_DUMP_MAX_FILES", "7");
        const int took = xst_dump_start(dir);
        const unsigned long long max_files = s_dump.max_files;
        gegpu_texdump_stop();
        xst_setenv("SR_TEX_DUMP_MAX_FILES", NULL);
        if (!took || max_files != 7u) return xst_dump_fail("a valid SR_TEX_DUMP_MAX_FILES was not taken as given");
    }

    /* 13. A refusal names no full path: a folder whose textures.ini does not read refuses the
     * start with the reader's reason, and the folder itself is named by its last component. */
    {
        char bad[400], ini[600];
        xst_dump_folder(bad, sizeof(bad), "texdump_gpu_badini");
        snprintf(ini, sizeof(ini), "%s/textures.ini", bad);
        if (!nk_platform_mkdir_p(bad) || sr_file_publish_new(ini, "[options]\nversion = 1\n", 22u) != SR_PUBLISH_WRITTEN)
            return xst_dump_fail("the test could not write the unreadable ini");
        const int took = gegpu_texdump_start(bad, err, sizeof(err));
        gegpu_texdump_stop();
        if (took || !strstr(err, "no hash type") || strstr(err, SR_SELFTEST_BUILD_ROOT))
            return xst_dump_fail("an unreadable textures.ini did not refuse the start with its reason alone");
        char text[300];
        snprintf(text, sizeof(text), "texture pack folder '%s' cannot be read", bad);
        tex_dump_redact(text, sizeof(text), bad);
        if (strcmp(text, "texture pack folder 'texdump_gpu_badini" XST_DUMP_NONASCII "' cannot be read") != 0)
            return xst_dump_fail("a reason that names the folder keeps more than its last component");
        /* The folder is checked as a pack folder is before anything is made in it: a relative path
         * and ill-formed UTF-8 are refused with their reason. */
        if (gegpu_texdump_start("texdump_gpu_relative", err, sizeof(err)) || !strstr(err, "full path"))
            return xst_dump_fail("a relative dump folder was taken");
        snprintf(text, sizeof(text), "%s/\xC0\xAF", SR_SELFTEST_BUILD_ROOT);
        if (gegpu_texdump_start(text, err, sizeof(err)) || !strstr(err, "UTF-8"))
            return xst_dump_fail("a dump folder that is not valid UTF-8 was taken");
    }
    memset(&s_dump, 0, sizeof(s_dump));
    printf("gpu texscale selftest: PASS %-12s refused when authentic, nothing while off, cached and new textures "
           "written under their pack names in a non-ASCII folder and read back, none twice, a player's file kept, "
           "a movie skipped, the budget, file limit and a failed write stopping it, an animation cut off, the "
           "variables parsed, refusals without paths\n", "dump");
    return 1;
}

/* Under an edited textures.ini (xxh32 or xxh64 with ignoreAddress), the dump names each file the
 * way that ini asks, without the address, so the pack made from the folder finds the texture at
 * any address. */
static int xst_cell_dump_xxh(int f) {
    (void)f;
    static const char *const kinds[] = { "xxh32", "xxh64" };
    for (size_t k = 0; k < 2u; k++) {
        uint32_t t[XST_W * XST_H];
        xst_pattern(t, 401u + (uint32_t)k);
        char dir[400], ini[600], text[160], name[64], full[64], err[200];
        xst_dump_folder(dir, sizeof(dir), "texdump_gpu_xxh");
        snprintf(ini, sizeof(ini), "%s/textures.ini", dir);
        const int n = snprintf(text, sizeof(text), "[options]\nversion = 1\nhash = %s\nignoreAddress = true\n", kinds[k]);
        if (!nk_platform_mkdir_p(dir) || sr_file_publish_new(ini, text, (size_t)n) != SR_PUBLISH_WRITTEN)
            return xst_dump_fail("the test could not write the edited textures.ini");
        NkTexRepl *pk = nk_texrepl_open(dir, 0, err, sizeof(err));
        if (!pk) return xst_dump_fail(err);
        const uint32_t hash = nk_texrepl_hash_texture(pk, (const uint8_t *)t, sizeof(t), XST_TEX, XST_W, XST_W, XST_H, 3u, 0);
        nk_texrepl_close(pk);
        const uint64_t key = nk_texrepl_cache_key(XST_TEX, 3u, 4u | (4u << 8), 0u);
        snprintf(name, sizeof(name), "%016llx%08x.png", (unsigned long long)(key & 0xFFFFFFFFull), hash);
        snprintf(full, sizeof(full), "%016llx%08x.png", (unsigned long long)key, hash);
        xst_reset();
        nk_tex_scale_set_sync(1);
        memset(&s_dump, 0, sizeof(s_dump));
        if (!xst_dump_start(dir)) return 0;
        xst_upload(t);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
        gegpu_texdump_stop();
        if (!xst_dump_has(dir, name) || xst_dump_has(dir, full))
            return xst_dump_fail("under ignoreAddress the file is not named without the address");
        pk = nk_texrepl_open(dir, 0, err, sizeof(err));
        if (!pk) return xst_dump_fail(err);
        NkTexReplId id;
        memset(&id, 0, sizeof(id));
        id.addr = XST_TEX + 0x10000u;   /* the same content somewhere else */
        id.format = 3u;
        id.dim = 4u | (4u << 8);
        id.hash = hash;
        NkTexReplHit hit;
        const int found = nk_texrepl_lookup(pk, &id, &hit);
        const int same = found && hit.w == XST_W && hit.h == XST_H && memcmp(hit.rgba, t, sizeof(t)) == 0;
        if (found) nk_texrepl_unpin(pk, &hit);
        nk_texrepl_close(pk);
        if (!same) return xst_dump_fail("a file dumped under ignoreAddress is not found by the pack at another address");
    }
    memset(&s_dump, 0, sizeof(s_dump));
    printf("gpu texscale selftest: PASS %-12s under xxh32 and xxh64 with ignoreAddress the files are named "
           "without the address and found at any address\n", "dump-xxh");
    return 1;
}

/* A palette (CLUT8) texture is dumped under the name PPSSPP gives it (the key and palette identity
 * written out from PPSSPP's formula here), holding the colours the palette gives each texel. */
static int xst_cell_dump_palette(int f) {
    (void)f;
    uint32_t pat[XST_W * XST_H], lut[XST_W * XST_H];
    uint8_t *idx = (uint8_t *)SR_HOST(XST_TEX);
    char dir[400], name[64], err[200];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_pal");
    xst_reset();
    nk_tex_scale_set_sync(1);
    memset(&s_dump, 0, sizeof(s_dump));
    xst_pattern(pat, 19u);
    for (int i = 0; i < XST_W * XST_H; i++) idx[i] = (uint8_t)(pat[i] & 0x0Fu);
    xst_wrote(XST_TEX, XST_W * XST_H);
    xst_state(XST_BASE, XST_TEX, 5u, 1, 1);
    for (uint32_t j = 0; j < 256u; j++) {
        uint32_t entry = 0xFF000000u | (xst_hash(0xD00u + j * 7u) & 0xFFFFFFu);
        memcpy(&s_ge->clutram[(size_t)j * 4u], &entry, 4);
    }
    s_ge->clut_fmt = 3u | (0xFFu << 8);
    ge_clut_note_load(256u * 4u);
    ge_state_note_external_write();
    xst_clut_wrote();
    for (int i = 0; i < XST_W * XST_H; i++) memcpy(&lut[i], &s_ge->clutram[(size_t)idx[i] * 4u], 4);
    uint32_t last = 0, max = 0;
    ge_clut_load_extent(&last, &max);
    const uint32_t loaded = last < max ? last : max;
    const uint32_t cluthash = nk_texrepl_xxh32(s_ge->clutram, loaded, 0xC0108888u) ^ (0xC5000000u | s_ge->clut_fmt);
    const uint64_t key = (((uint64_t)(XST_TEX & 0x3FFFFFFFu) << 32) | (4u | (4u << 8))) ^ cluthash;
    const uint32_t hash = nk_texrepl_quick_hash(idx, XST_W * XST_H, XST_TEX);
    snprintf(name, sizeof(name), "%016llx%08x.png", (unsigned long long)key, hash);
    if (!xst_dump_start(dir)) return 0;
    if (!xst_dump_draw()) return xst_dump_fail("a draw failed");
    gegpu_texdump_stop();
    if (!xst_dump_has(dir, name)) return xst_dump_fail("a CLUT8 texture is not dumped under the name PPSSPP gives it");
    NkTexRepl *pk = nk_texrepl_open(dir, 0, err, sizeof(err));
    if (!pk) return xst_dump_fail(err);
    NkTexReplId id;
    memset(&id, 0, sizeof(id));
    id.addr = XST_TEX;
    id.format = 5u;
    id.dim = 4u | (4u << 8);
    id.clut_hash = cluthash;
    id.hash = hash;
    NkTexReplHit hit;
    const int found = nk_texrepl_lookup(pk, &id, &hit);
    const int same = found && hit.w == XST_W && hit.h == XST_H && memcmp(hit.rgba, lut, sizeof(lut)) == 0;
    if (found) nk_texrepl_unpin(pk, &hit);
    nk_texrepl_close(pk);
    memset(&s_dump, 0, sizeof(s_dump));
    if (!same) return xst_dump_fail("a dumped CLUT8 texture does not hold the colours its palette gives");
    printf("gpu texscale selftest: PASS %-12s a CLUT8 texture is dumped under PPSSPP's name with its palette's colours\n",
           "dump-pal");
    return 1;
}

/* Level 1 (8x8) of the mip-mapped texture the dump-mip and dump-redump cells draw. */
#define XST_MIP1_N ((XST_W / 2) * (XST_H / 2))

/* The state that draws the 16x16 8888 texture at XST_TEX with its level 1 at `l1` (`on`), or puts
 * the single-level state back (`on` 0). */
static void xst_dump_mip_state(uint32_t l1, int on) {
    if (on) {
        xst_state(XST_BASE, XST_TEX, 3u, 0, 1);
        s_ge->tex_filter |= 4u;          /* mipmapped minification: the levels are sampled */
        s_ge->tex_max_level = 1u;
        s_ge->tex_level_mode = 1u;       /* constant level */
        s_ge->tex_lod_bias = 0.0f;
        s_ge->tex_mip_addr[0] = l1;
        s_ge->tex_mip_bufw[0] = XST_W / 2;
        s_ge->tex_mip_wlog2[0] = 3u;
        s_ge->tex_mip_hlog2[0] = 3u;
    } else {
        s_ge->tex_filter &= ~4u;
        s_ge->tex_max_level = 0u;
        s_ge->tex_level_mode = 0u;
    }
    ge_state_note_external_write();
}

/* A mip-mapped texture is dumped level by level: level 0 under the pack name, level 1 as "_1",
 * each at its own size. */
static int xst_cell_dump_mip(int f) {
    (void)f;
    uint32_t t0[XST_W * XST_H], t1[XST_MIP1_N];
    char dir[400], name0[64], name1[72];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_mip");
    xst_reset();
    nk_tex_scale_set_sync(1);
    memset(&s_dump, 0, sizeof(s_dump));
    xst_pattern(t0, 501u);
    for (int i = 0; i < XST_MIP1_N; i++) t1[i] = 0xFF000000u | xst_hash(600u + (uint32_t)i);
    xst_repl_name(t0, name0, sizeof(name0));   /* also uploads level 0 */
    const uint32_t l1 = XST_TEX + sizeof(t0);
    memcpy(SR_HOST(l1), t1, sizeof(t1));
    xst_wrote(l1, sizeof(t1));
    snprintf(name1, sizeof(name1), "%.*s_1.png", (int)(strlen(name0) - 4u), name0);
    xst_dump_mip_state(l1, 1);
    int ok = xst_dump_start(dir) && xst_dump_draw();
    gegpu_texdump_stop();
    xst_dump_mip_state(l1, 0);
    memset(&s_dump, 0, sizeof(s_dump));
    if (!ok) return xst_dump_fail("the mip-mapped draw failed");
    uint32_t w0 = 0, h0 = 0, w1 = 0, h1 = 0;
    if (!xst_dump_png_size(dir, name0, &w0, &h0) || !xst_dump_png_size(dir, name1, &w1, &h1) ||
        w0 != XST_W || h0 != XST_H || w1 != XST_W / 2 || h1 != XST_H / 2)
        return xst_dump_fail("a mip-mapped texture's levels are not each dumped at their own size");
    printf("gpu texscale selftest: PASS %-12s a mip-mapped texture's levels are dumped, level 1 as _1\n", "dump-mip");
    /* Turn the dump into a 2x pack. PSP-GE-MIP-001: constant bias 1 selects level 1. */
    uint32_t image[32 * 32];
    char path[512], err[200];
    for (int i = 0; i < 32 * 32; i++) image[i] = 0xFF0000FFu;
    snprintf(path, sizeof(path), "%s/%s", dir, name0);
    if (!synpng_write(path, 32, 32, image)) return xst_dump_fail("cannot write level 0");
    for (int i = 0; i < 16 * 16; i++) image[i] = 0xFF00FF00u;
    snprintf(path, sizeof(path), "%s/%s", dir, name1);
    if (!synpng_write(path, 16, 16, image)) return xst_dump_fail("cannot write level 1");
    NkTexRepl *saved = s_repl;
    s_repl = nk_texrepl_open(dir, 0, err, sizeof(err));
    xst_dump_mip_state(l1, 1);
    s_ge->tex_lod_bias = 1.0f;
    ge_state_note_external_write();
    const uint64_t bound = s_cnt_repl_bound;
    ok = s_repl && xst_draw(20, 140) && s_cnt_repl_bound > bound && xst_matches(20, 140, image);
    xst_dump_mip_state(l1, 0);
    nk_texrepl_close(s_repl);
    s_repl = saved;
    if (!ok) return xst_dump_fail("the draw did not use the pack's level 1");
    printf("gpu texscale selftest: PASS replace-mip  level 1 from the pack\n");
    return 1;
}

static uint32_t xst_crc32(const unsigned char *p, size_t n);   /* below, with the dump-exit cell */
static bool xst_dump_count_tmp(const char *name, void *ctx);

/* dir/name's bytes, malloc'd (1 MiB at most), or NULL. */
static uint8_t *xst_dump_read(const char *dir, const char *name, size_t *len) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = nk_fopen_utf8(path, "rb");
    if (!fp) return NULL;
    uint8_t *b = (uint8_t *)malloc(1u << 20);
    const size_t n = b ? fread(b, 1, 1u << 20, fp) : 0u;
    fclose(fp);
    if (!b || n == 0u || n >= (1u << 20)) {
        free(b);
        return NULL;
    }
    *len = n;
    return b;
}

/* Whether dir/name holds exactly the `n` bytes `want`. */
static int xst_dump_bytes_are(const char *dir, const char *name, const uint8_t *want, size_t n) {
    size_t got_n = 0;
    uint8_t *got = xst_dump_read(dir, name, &got_n);
    const int ok = got && got_n == n && memcmp(got, want, n) == 0;
    free(got);
    return ok;
}

/* Whether the PNG bytes `b` (`n`) decode, as a pack image is, to exactly level 1's 8x8 `want`. */
static int xst_png_is_level1(const uint8_t *b, size_t n, const uint32_t *want) {
    uint32_t *px = NULL;
    int w = 0, h = 0;
    char why[96];
    const int ok = b && nk_texrepl_decode_png(b, n, 0, &px, &w, &h, why, sizeof(why)) && w == XST_W / 2 &&
                   h == XST_H / 2 && memcmp(px, want, sizeof(uint32_t) * XST_MIP1_N) == 0;
    free(px);
    return ok;
}

static int xst_dump_holds_level1(const char *dir, const char *name, const uint32_t *want) {
    size_t n = 0;
    uint8_t *b = xst_dump_read(dir, name, &n);
    const int ok = xst_png_is_level1(b, n, want);
    free(b);
    return ok;
}

static int xst_dump_write(const char *dir, const char *name, const uint8_t *b, size_t n) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = nk_fopen_utf8(path, "wb");
    if (!fp) return 0;
    int ok = fwrite(b, 1, n, fp) == n;
    if (fclose(fp) != 0) ok = 0;
    return ok;
}

/* One dump stretch: on, one draw, off. */
static int xst_dump_stretch(const char *dir) {
    const int ok = xst_dump_start(dir) && xst_dump_draw();
    gegpu_texdump_stop();
    return ok;
}

/* A re-dump of a mip-mapped texture (#1880). A mip level's file is named for level 0's content
 * ("<level 0's name>_1.png"), so the game can change level 1 and keep the name. A later dump that
 * finds level 1's file holding another level than the one drawn replaces it when the file is the
 * dump's own (at the level's size, and its bytes what the dump's encoder makes of its pixels); level
 * 0's file, named for its own content, is left byte for byte; an unchanged level is left and counted
 * as there. A file the player made at the name is kept byte for byte whatever the game draws: an
 * enlarged image, and one at the level's size that another program saved (here, the dump's bytes
 * with a tEXt chunk added), and one in a flat colour that the dump's encoder wrote. An outdated file
 * of the dump's own whose replacement the host refuses is kept and the dump goes on. Failing before: the later dump counted the outdated level 1 as already
 * there and kept it. */
static int xst_cell_dump_redump(int f) {
    (void)f;
    uint32_t t0[XST_W * XST_H], la[XST_MIP1_N], lb[XST_MIP1_N], big[XST_W * XST_H];
    char dir[400], name0[64], name1[72];
    const char *why = NULL;
    uint8_t *b0 = NULL, *b1 = NULL, *mine = NULL;
    size_t n0 = 0, n1 = 0, mine_n = 0;
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_redump");
    xst_reset();
    nk_tex_scale_set_sync(1);
    memset(&s_dump, 0, sizeof(s_dump));
    xst_pattern(t0, 901u);
    for (int i = 0; i < XST_MIP1_N; i++) {
        la[i] = 0xFF000000u | xst_hash(1000u + (uint32_t)i);
        lb[i] = 0xFF000000u | xst_hash(1200u + (uint32_t)i);
    }
    for (int i = 0; i < XST_W * XST_H; i++) big[i] = 0xFF000000u | xst_hash(1400u + (uint32_t)i);
    xst_repl_name(t0, name0, sizeof(name0));   /* also uploads level 0 */
    snprintf(name1, sizeof(name1), "%.*s_1.png", (int)(strlen(name0) - 4u), name0);
    const uint32_t l1 = XST_TEX + sizeof(t0);
    xst_dump_mip_state(l1, 1);
    unsigned long long written = 0, present = 0;

    /* 1. The first dump writes both levels, level 1 holding la. */
    memcpy(SR_HOST(l1), la, sizeof(la));
    xst_wrote(l1, sizeof(la));
    if (!xst_dump_stretch(dir) || s_dump.written != 2u || !xst_dump_holds_level1(dir, name1, la) ||
        !(b0 = xst_dump_read(dir, name0, &n0))) {
        why = "the first dump did not write both levels";
        goto done;
    }

    /* 2. Level 1 is now lb, level 0 as it was: level 1's file is replaced, level 0's left. */
    memcpy(SR_HOST(l1), lb, sizeof(lb));
    xst_wrote(l1, sizeof(lb));
    written = s_dump.written;
    present = s_dump.present;
    if (!xst_dump_stretch(dir) || !xst_dump_holds_level1(dir, name1, lb) || !xst_dump_bytes_are(dir, name0, b0, n0) ||
        s_dump.written != written + 1u || s_dump.present != present + 1u) {
        why = "a later dump kept the outdated level 1 file it wrote itself, or rewrote level 0's file";
        goto done;
    }

    /* 3. Drawn again unchanged: both files left as they are and counted as there. */
    if (!(b1 = xst_dump_read(dir, name1, &n1))) { why = "level 1's file cannot be read"; goto done; }
    written = s_dump.written;
    present = s_dump.present;
    if (!xst_dump_stretch(dir) || !xst_dump_bytes_are(dir, name1, b1, n1) || s_dump.written != written ||
        s_dump.present != present + 2u) {
        why = "a later dump rewrote an up-to-date level 1 file, or did not count it as there";
        goto done;
    }

    /* 4. The player's level 1, enlarged 2 times: kept byte for byte though the game's level is la now. */
    memcpy(SR_HOST(l1), la, sizeof(la));
    xst_wrote(l1, sizeof(la));
    if (!sr_png_encode_rgba(big, XST_W, XST_H, &mine, &mine_n) || !xst_dump_write(dir, name1, mine, mine_n)) {
        why = "the test could not write the player's enlarged image";
        goto done;
    }
    written = s_dump.written;
    if (!xst_dump_stretch(dir) || !xst_dump_bytes_are(dir, name1, mine, mine_n) || s_dump.written != written) {
        why = "a later dump replaced the player's enlarged level 1 image";
        goto done;
    }

    /* 4b. The player's enlargement in one flat colour, written by the dump's own encoder: it
     * compresses to fewer bytes than the dump can write for level 1, and re-encodes to its own
     * bytes at its own size, so only the check that it is the level's size keeps it. */
    free(mine);
    mine = NULL;
    for (int i = 0; i < XST_W * XST_H; i++) big[i] = 0xFF3366CCu;
    if (!sr_png_encode_rgba(big, XST_W, XST_H, &mine, &mine_n) ||
        mine_n > sr_png_encode_bound(XST_W / 2, XST_H / 2) || !xst_dump_write(dir, name1, mine, mine_n)) {
        why = "the test could not write a flat enlargement within level 1's bound";
        goto done;
    }
    written = s_dump.written;
    if (!xst_dump_stretch(dir) || !xst_dump_bytes_are(dir, name1, mine, mine_n) || s_dump.written != written) {
        why = "a later dump replaced the player's flat enlarged level 1 image";
        goto done;
    }

    /* 5. A level 1 at the level's size that another program saved (the dump's own bytes for lc with
     * a tEXt chunk after IHDR, which decodes to the same pixels): kept byte for byte. lc's bytes are
     * all below 144, each a fixed-Huffman literal of 8 bits, so the file stays within what the
     * dump can write for the level (sr_png_encode_bound): the size alone does not keep it, only
     * the check that its bytes are not the dump's. */
    free(mine);
    mine = NULL;
    uint32_t lc[XST_MIP1_N];
    for (int i = 0; i < XST_MIP1_N; i++) lc[i] = 0x40302010u + (uint32_t)(i & 0x0F) * 0x01010101u;
    {
        uint8_t *enc = NULL;
        size_t enc_n = 0;
        static const unsigned char text[] = { 't', 'E', 'X', 't', 'S', 'o', 'f', 't', 'w', 'a', 'r', 'e', 0, 'x' };
        const uint32_t text_len = (uint32_t)sizeof(text) - 4u;
        const size_t ihdr_end = 8u + 12u + 13u;
        if (sr_png_encode_rgba(lc, XST_W / 2, XST_H / 2, &enc, &enc_n) && enc_n > ihdr_end &&
            (mine = (uint8_t *)malloc(enc_n + 12u + text_len)) != NULL) {
            const uint32_t crc = xst_crc32(text, sizeof(text));
            memcpy(mine, enc, ihdr_end);
            uint8_t *c = mine + ihdr_end;
            c[0] = (uint8_t)(text_len >> 24); c[1] = (uint8_t)(text_len >> 16);
            c[2] = (uint8_t)(text_len >> 8); c[3] = (uint8_t)text_len;
            memcpy(c + 4, text, sizeof(text));
            c += 4u + sizeof(text);
            c[0] = (uint8_t)(crc >> 24); c[1] = (uint8_t)(crc >> 16); c[2] = (uint8_t)(crc >> 8); c[3] = (uint8_t)crc;
            memcpy(c + 4, enc + ihdr_end, enc_n - ihdr_end);
            mine_n = enc_n + 12u + text_len;
        }
        free(enc);
    }
    if (!mine || !xst_png_is_level1(mine, mine_n, lc) || mine_n > sr_png_encode_bound(XST_W / 2, XST_H / 2) ||
        !xst_dump_write(dir, name1, mine, mine_n)) {
        why = "the test could not make another program's level 1 image (it must decode to lc, within the bound)";
        goto done;
    }
    written = s_dump.written;
    if (!xst_dump_stretch(dir) || !xst_dump_bytes_are(dir, name1, mine, mine_n) || s_dump.written != written) {
        why = "a later dump replaced a level 1 image at the level's size that another program saved";
        goto done;
    }

    /* 6. The dump's own outdated level 1 whose replacement the host refuses (as Win32 refuses a
     * rename over a file the player marked read-only): the old file is kept byte for byte and
     * counted as there, said once, and the dump goes on, nothing counted as failed. Failing before:
     * the refused rename counted as a failed write and stopped the whole dump. */
    free(mine);
    mine = NULL;
    if (!sr_png_encode_rgba(lb, XST_W / 2, XST_H / 2, &mine, &mine_n) || !xst_dump_write(dir, name1, mine, mine_n)) {
        why = "the test could not write the dump's own level 1 file";
        goto done;
    }
    {
        const unsigned long long failed = s_dump.failed;
        written = s_dump.written;
        present = s_dump.present;
        s_dump_refuse_replace = 1;
        const int drew = xst_dump_start(dir) && xst_dump_draw();
        const TexDumpStop stop = s_dump.stop;
        const int noted = s_dump.stale_noted;
        gegpu_texdump_stop();
        s_dump_refuse_replace = 0;
        if (!drew || stop != TEX_DUMP_GOING || s_dump.failed != failed || s_dump.written != written ||
            s_dump.present != present + 2u || !noted || !xst_dump_bytes_are(dir, name1, mine, mine_n)) {
            why = "a refused replacement of an outdated level 1 file stopped the dump, or did not keep the old file";
            goto done;
        }
    }
    {
        int tmp = 0;
        if (!nk_platform_list_files(dir, xst_dump_count_tmp, &tmp) || tmp != 0) why = "a temp file was left";
    }

done:
    s_dump_refuse_replace = 0;
    gegpu_texdump_stop();
    xst_dump_mip_state(l1, 0);
    memset(&s_dump, 0, sizeof(s_dump));
    free(b0);
    free(b1);
    free(mine);
    if (why) return xst_dump_fail(why);
    printf("gpu texscale selftest: PASS %-12s a re-dump replaces the dump's own outdated mip level file, leaves "
           "level 0's and an up-to-date one, keeps the player's enlarged and re-saved images, and keeps one it "
           "cannot replace without stopping\n", "dump-redump");
    return 1;
}

/* A work job that does nothing: it only takes a slot on the workers' queue. */
static void xst_dump_filler(void *ctx) { (void)ctx; }

/* The dump off the guest thread (#1880): with the scaler's workers held, a texture the dump writes
 * is handed to them and the draw returns before any encode or write (a dump on the guest thread
 * writes the file inside the draw and fails here); drawn again it is not handed over twice. With
 * the queue full, the next texture is refused loudly (counted in queue_full, said once), not
 * dropped: once the queue has room it is written on its next draw. Files are counted only when
 * taken back on the guest thread. */
static int xst_cell_dump_async(int f) {
    (void)f;
    uint32_t a[XST_W * XST_H], b[XST_W * XST_H];
    char dir[400], name_a[64], name_b[64];
    xst_pattern(a, 401u);
    xst_pattern(b, 409u);
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_async");
    xst_repl_name(a, name_a, sizeof(name_a));
    xst_repl_name(b, name_b, sizeof(name_b));
    xst_reset();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(1);
    const char *why = NULL;
    int fillers = 0, took = 0;
    unsigned long long saved = 0;
    if (!xst_dump_start(dir)) { why = "the dump did not start"; goto done; }

    /* 1. Held: the level is handed over and the draw returns without it. */
    xst_upload(a);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    if (s_dump.inflight != 1u || nk_tex_scale_work_pending(tex_dump_job_run) != 1 || s_dump.written != 0u ||
        xst_dump_has(dir, name_a)) {
        why = "the draw wrote the file itself, or handed nothing to the workers";
        goto done;
    }
    if (!xst_dump_draw() || s_dump.inflight != 1u || nk_tex_scale_work_pending(tex_dump_job_run) != 1) {
        why = "a texture being written was handed over again";
        goto done;
    }

    /* 2. The queue full (the rest of its slots taken by jobs that do nothing): the next texture is
     * refused, counted and said, its level not handed over, and looked at again on later draws. */
    while (nk_tex_scale_can_submit_work(64u) && nk_tex_scale_submit_work(xst_dump_filler, NULL, 64u)) fillers++;
    if (fillers < 1 || nk_tex_scale_can_submit_work(64u)) { why = "the test could not fill the queue"; goto done; }
    xst_upload(b);
    if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    if (s_dump.queue_full != 1u || !s_dump.queue_noted || s_dump.inflight != 1u || xst_dump_has(dir, name_b)) {
        why = "a texture that found the queue full was not refused and counted";
        goto done;
    }
    if (!xst_dump_draw() || s_dump.queue_full != 2u || s_dump.inflight != 1u) {
        why = "a refused texture was not looked at again on its next draw";
        goto done;
    }

    /* 3. Let go: the first file lands and is counted once taken back. */
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    for (void *ctx = NULL; nk_tex_scale_take_work(xst_dump_filler, &ctx);) took++;
    gegpu_texdump_status(&saved, NULL, NULL);
    if (took != fillers || saved != 1u || s_dump.inflight != 0u || !xst_dump_has(dir, name_a)) {
        why = "a file handed to the workers did not land, or was not counted when taken back";
        goto done;
    }

    /* 4. The refused texture, drawn again with room on the queue, is written. */
    if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    nk_tex_scale_wait_idle();
    gegpu_texdump_status(&saved, NULL, NULL);
    if (saved != 2u || s_dump.queue_full != 2u || !xst_dump_has(dir, name_b)) {
        why = "a texture refused for a full queue was dropped";
        goto done;
    }

done:
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    for (void *ctx = NULL; nk_tex_scale_take_work(xst_dump_filler, &ctx);) {}
    gegpu_texdump_stop();
    tex_dump_collect();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(1);   /* the cells after this one run with sync on, as before it */
    if (why) return xst_dump_fail(why);
    printf("gpu texscale selftest: PASS %-12s encode and write on the workers, the draw not waiting; a full "
           "queue refused, counted and said, the texture written on a later draw (%d jobs filled it)\n",
           "dump-async", fillers);
    return 1;
}

/* PNG CRC-32, bit by bit: independent of the encoder's table. */
static uint32_t xst_crc32(const unsigned char *p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
    }
    return c ^ 0xFFFFFFFFu;
}

/* The PNG at dir/name: the signature, then chunks whose CRCs are all right, IEND last with nothing
 * after it. */
static int xst_dump_png_crcs_ok(const char *dir, const char *name) {
    char path[600];
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    FILE *fp = nk_fopen_utf8(path, "rb");
    if (!fp) return 0;
    unsigned char *b = (unsigned char *)malloc(1u << 20);
    const size_t n = b ? fread(b, 1, 1u << 20, fp) : 0u;
    fclose(fp);
    static const unsigned char sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    int ok = b && n > 8u && n < (1u << 20) && memcmp(b, sig, 8u) == 0, iend = 0;
    size_t i = 8u;
    while (ok && !iend && i + 12u <= n) {
        const uint32_t len = ((uint32_t)b[i] << 24) | ((uint32_t)b[i + 1] << 16) | ((uint32_t)b[i + 2] << 8) | b[i + 3];
        if (len > n - i - 12u) { ok = 0; break; }
        const unsigned char *c = b + i + 8u + len;
        const uint32_t crc = ((uint32_t)c[0] << 24) | ((uint32_t)c[1] << 16) | ((uint32_t)c[2] << 8) | c[3];
        ok = xst_crc32(b + i + 4u, (size_t)len + 4u) == crc;
        iend = memcmp(b + i + 4u, "IEND", 4u) == 0;
        i += 12u + len;
    }
    free(b);
    return ok && iend && i == n;
}

static bool xst_dump_count_tmp(const char *name, void *ctx) {
    if (strstr(name, ".tmp")) ++*(int *)ctx;
    return true;
}

/* The exit at SR_EXIT_AT_VBLANK (hle_display.c) skips atexit and calls sr_texdump_exit_finish
 * before _Exit: with every level still held by the workers, that call must let the workers write
 * them all, count them and leave no temp file. The files are written by the workers at once,
 * each through the encoder, so every one's CRCs are checked too. */
#define XST_EXIT_LEVELS 20
static int xst_cell_dump_exit(int f) {
    (void)f;
    uint32_t t[XST_W * XST_H];
    char dir[400], names[XST_EXIT_LEVELS][64];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_exit");
    xst_reset();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(1);
    const char *why = NULL;
    int tmp = 0, landed = 0;
    if (!xst_dump_start(dir)) { why = "the dump did not start"; goto done; }
    for (int i = 0; i < XST_EXIT_LEVELS; i++) {
        xst_pattern(t, 601u + 2u * (uint32_t)i);
        xst_repl_name(t, names[i], sizeof(names[i]));
        xst_upload(t);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    }
    if (s_dump.inflight != XST_EXIT_LEVELS || s_dump.written != 0u || xst_dump_has(dir, names[0])) {
        why = "the levels were not all held by the workers before the exit";
        goto done;
    }
    sr_texdump_exit_finish();   /* what the exit at SR_EXIT_AT_VBLANK calls */
    if (s_dump.on || s_dump.inflight || s_dump.starts) {
        why = "the exit did not finish the dump";
        goto done;
    }
    for (int i = 0; i < XST_EXIT_LEVELS; i++) {
        uint32_t w = 0, h = 0;
        if (xst_dump_has(dir, names[i]) && xst_dump_png_size(dir, names[i], &w, &h) && w == XST_W && h == XST_H &&
            xst_dump_png_crcs_ok(dir, names[i]))
            landed++;
    }
    if (!nk_platform_list_files(dir, xst_dump_count_tmp, &tmp)) tmp = -1;
    if (landed != XST_EXIT_LEVELS || tmp != 0 || xst_dump_files(dir) != XST_EXIT_LEVELS + 1) {
        why = "a level the workers held at the exit was not written whole, or a temp file was left";
        goto done;
    }

done:
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    gegpu_texdump_stop();
    tex_dump_collect();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(1);
    if (why) {
        fprintf(stderr, "gpu texscale selftest: FAIL dump-exit: %s (%d of %d whole, %d temp files)\n", why, landed,
                XST_EXIT_LEVELS, tmp);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s the exit at SR_EXIT_AT_VBLANK lets the workers write all %d held "
           "levels, every CRC right, no temp file left\n", "dump-exit", XST_EXIT_LEVELS);
    return 1;
}

/* A run's end whose workers never finish: one blocking job for each worker holds them all, so
 * the levels the dump queues behind them cannot start. The end (sr_texdump_exit_finish) must not wait for
 * ever: it gives up after its bounded wait, says so, counts the levels it could not wait for and
 * clears the dump. The levels then run once the blockers let go (the files land late), and the
 * cell takes every job back so the pool is clean. */
#define XST_STUCK_LEVELS 4
static SDL_AtomicInt s_xst_block_go, s_xst_block_started;
static void xst_dump_blocker(void *ctx) {
    (void)ctx;
    SDL_AddAtomicInt(&s_xst_block_started, 1);
    while (!SDL_GetAtomicInt(&s_xst_block_go)) SDL_Delay(1);
}

static int xst_cell_dump_stuck(int f) {
    (void)f;
    uint32_t t[XST_W * XST_H];
    char dir[400];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_stuck");
    xst_reset();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(0);
    SDL_SetAtomicInt(&s_xst_block_go, 0);
    SDL_SetAtomicInt(&s_xst_block_started, 0);
    const char *why = NULL;
    uint64_t spent = 0;
    unsigned dropped = 0;
    int blockers = 0;
    /* The first submit starts the pool, which tells how many workers there are to hold. */
    blockers += nk_tex_scale_submit_work(xst_dump_blocker, NULL, 64u);
    const int workers = nk_tex_scale_workers();
    for (int i = 1; i < workers; i++) blockers += nk_tex_scale_submit_work(xst_dump_blocker, NULL, 64u);
    const uint64_t t0 = SDL_GetTicks();
    while (SDL_GetAtomicInt(&s_xst_block_started) < workers && SDL_GetTicks() - t0 < 5000u) SDL_Delay(1);
    if (workers < 1 || blockers != workers || SDL_GetAtomicInt(&s_xst_block_started) != workers) {
        why = "the blockers did not hold every worker";
        goto done;
    }
    if (!xst_dump_start(dir)) { why = "the dump did not start"; goto done; }
    for (int i = 0; i < XST_STUCK_LEVELS; i++) {
        xst_pattern(t, 701u + 2u * (uint32_t)i);
        xst_upload(t);
        xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
        if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    }
    if (s_dump.inflight != XST_STUCK_LEVELS) { why = "the levels were not all queued behind the blockers"; goto done; }
    s_dump_exit_wait_ms = 200u;
    const uint64_t e0 = SDL_GetTicks();
    sr_texdump_exit_finish();
    spent = SDL_GetTicks() - e0;
    dropped = s_dump_exit_dropped;
    if (spent < 190u || spent > 3000u || dropped != XST_STUCK_LEVELS || s_dump.on || s_dump.inflight || s_dump.starts)
        why = "the end did not give up after its bounded wait, or did not count what it left";

done:
    s_dump_exit_wait_ms = TEX_DUMP_EXIT_WAIT_MS;
    SDL_SetAtomicInt(&s_xst_block_go, 1);
    nk_tex_scale_wait_idle();
    void *ctx = NULL;
    while (nk_tex_scale_take_work(xst_dump_blocker, &ctx)) {}
    while (nk_tex_scale_take_work(tex_dump_job_run, &ctx)) {
        TexDumpJob *j = (TexDumpJob *)ctx;
        free(j->rgba);
        free(j);
    }
    gegpu_texdump_stop();
    tex_dump_collect();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(1);
    if (why) {
        fprintf(stderr, "gpu texscale selftest: FAIL dump-stuck: %s (%llu ms, %u of %d counted as left)\n", why,
                (unsigned long long)spent, dropped, XST_STUCK_LEVELS);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s an end whose workers never finish gives up after %llu ms and "
           "counts the %u levels it left\n", "dump-stuck", (unsigned long long)spent, dropped);
    return 1;
}

/* A run that ends on a thread other than the one that draws, with no file being written (audit
 * 2026-11-17): the end must leave the dump's state alone, as it does with files in flight, since the
 * drawing thread may be inside tex_dump_note using the names and the scratch. The drawing thread's
 * own end then finishes the dump. Failing before: with nothing in flight the other thread's end
 * stopped the dump, closed its names and freed the scratch under the drawing thread. */
static int SDLCALL xst_dump_end_elsewhere(void *ctx) {
    (void)ctx;
    sr_texdump_exit_finish();   /* what an exit from HLE or display code calls */
    return 0;
}

static int xst_cell_dump_thread(int f) {
    (void)f;
    uint32_t t[XST_W * XST_H];
    char dir[400];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_thread");
    xst_reset();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(1);
    const char *why = NULL;
    if (!xst_dump_start(dir)) { why = "the dump did not start"; goto done; }
    xst_pattern(t, 801u);
    xst_upload(t);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    if (s_dump.inflight || !s_dump.owner || !s_dump.on || !s_dump.names) {
        why = "the drawn level was still being written, or no thread drew it";
        goto done;
    }
    const void *names = s_dump.names;
    const uint32_t *scratch = s_dumpscratch;
    SDL_Thread *th = SDL_CreateThread(xst_dump_end_elsewhere, "xst-dump-end", NULL);
    if (!th) { why = "the other thread could not be started"; goto done; }
    SDL_WaitThread(th, NULL);
    if (!s_dump.on || s_dump.names != names || s_dumpscratch != scratch) {
        why = "an end on another thread, nothing in flight, cleared the dump's state under the drawing thread";
        goto done;
    }
    tex_dump_shutdown();   /* the drawing thread's own end */
    if (s_dump.on || s_dump.names || s_dump.starts) why = "the drawing thread's end did not finish the dump";

done:
    gegpu_texdump_stop();
    tex_dump_collect();
    memset(&s_dump, 0, sizeof(s_dump));
    if (why) {
        fprintf(stderr, "gpu texscale selftest: FAIL dump-thread: %s\n", why);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s an end on another thread left the dump to the drawing thread, "
           "whose end finished it\n", "dump-thread");
    return 1;
}

/* The same end on another thread with a file being written (#1880 review of #2364): with the
 * workers held and one level handed to them, the other thread's end must not let the hold go, wait
 * for the workers or take the job back; it counts the file it leaves (s_dump_exit_dropped) and
 * leaves the dump's state alone. The drawing thread's own end then lets the file land and counts
 * nothing as left. */
static int xst_cell_dump_thread_busy(int f) {
    (void)f;
    uint32_t t[XST_W * XST_H];
    char dir[400], name[64];
    xst_dump_folder(dir, sizeof(dir), "texdump_gpu_thread_busy");
    xst_reset();
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(0);
    nk_tex_scale_set_hold(1);
    s_dump_exit_wait_ms = 200u;   /* an end that waited despite the rule gives up soon, and fails below */
    const char *why = NULL;
    if (!xst_dump_start(dir)) { why = "the dump did not start"; goto done; }
    xst_pattern(t, 811u);
    xst_repl_name(t, name, sizeof(name));   /* also uploads it */
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    if (!xst_dump_draw()) { why = "a draw failed"; goto done; }
    if (s_dump.inflight != 1u || nk_tex_scale_work_pending(tex_dump_job_run) != 1 || !s_dump.owner) {
        why = "the drawn level was not held by the workers";
        goto done;
    }
    const void *names = s_dump.names;
    const uint32_t *scratch = s_dumpscratch;
    s_dump_exit_dropped = 0u;
    SDL_Thread *th = SDL_CreateThread(xst_dump_end_elsewhere, "xst-dump-end-busy", NULL);
    if (!th) { why = "the other thread could not be started"; goto done; }
    SDL_WaitThread(th, NULL);
    if (s_dump_exit_dropped != 1u || s_dump.inflight != 1u || nk_tex_scale_work_pending(tex_dump_job_run) != 1 ||
        !s_dump.on || s_dump.names != names || s_dumpscratch != scratch || xst_dump_has(dir, name)) {
        why = "an end on another thread with a file being written waited for it, took it back, did not count "
              "it as left, or cleared the dump's state";
        goto done;
    }
    s_dump_exit_wait_ms = TEX_DUMP_EXIT_WAIT_MS;
    tex_dump_shutdown();   /* the drawing thread's own end: lets the hold go and waits */
    if (s_dump.on || s_dump.starts || s_dump_exit_dropped != 0u || !xst_dump_has(dir, name) ||
        !xst_dump_png_crcs_ok(dir, name))
        why = "the drawing thread's end did not let the held file land whole";

done:
    s_dump_exit_wait_ms = TEX_DUMP_EXIT_WAIT_MS;
    nk_tex_scale_set_hold(0);
    nk_tex_scale_wait_idle();
    gegpu_texdump_stop();
    tex_dump_collect();
    {
        void *ctx = NULL;
        while (nk_tex_scale_take_work(tex_dump_job_run, &ctx)) {   /* a job a failed check left behind */
            TexDumpJob *j = (TexDumpJob *)ctx;
            free(j->rgba);
            free(j);
        }
    }
    memset(&s_dump, 0, sizeof(s_dump));
    nk_tex_scale_set_sync(1);
    if (why) {
        fprintf(stderr, "gpu texscale selftest: FAIL dump-thread-busy: %s\n", why);
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s an end on another thread with a file being written counted it as "
           "left and did not wait; the drawing thread's end let it land\n", "dump-thread-busy");
    return 1;
}

int gegpu_texrepl_only_prepare(const char *build_root) {
    char dir[400], path[480];
    snprintf(dir, sizeof(dir), "%s/texrepl_gpu_only_pack", build_root);
    if (!nk_platform_mkdir_p(dir)) return 0;
    uint32_t *rimg = xst_repl_image(3, 0xD000u);
    if (!rimg) return 0;
    /* no hash in the name: the address and size code alone (PPSSPP's "no data hash" alias) */
    const uint64_t key = ((uint64_t)(XST_TEX & 0x3FFFFFFFu) << 32) | (4u | (4u << 8));
    snprintf(path, sizeof(path), "%s/%016llx%08x.png", dir, (unsigned long long)key, 0u);
    const int ok = synpng_write(path, XST_W * 3, XST_H * 3, rimg);
    free(rimg);
    return ok && xst_setenv("SR_TEX_REPLACE", dir);
}

int gegpu_texrepl_only_selftest(void) {
    const int rf = 3;
    uint32_t a[XST_W * XST_H], b[XST_W * XST_H], want[XST_W * XST_H], plain[XST_W * XST_H];
    uint32_t *rimg = xst_repl_image(rf, 0xD000u);
    if (!rimg) return 0;
    /* The harness sets the retired SR_TEX_SCALE=4 and SR_SMART_2D=on before the renderer starts, and
     * its line carries neither texscale nor smart2d: no environment variable turns either on. */
    if (s_xs_factor != 0 || s_xs_smart2d != 0 || ace_requested()->texscale || ace_requested()->smart2d) {
        const char *env_scale = getenv("SR_TEX_SCALE"), *env_smart = getenv("SR_SMART_2D");
        fprintf(stderr, "gpu texscale selftest: FAIL replace-only: a line without texscale and smart2d started "
                        "texture scaling at %d and smart 2D at %d (SR_TEX_SCALE=%s, SR_SMART_2D=%s)\n",
                s_xs_factor, s_xs_smart2d, env_scale ? env_scale : "unset", env_smart ? env_smart : "unset");
        free(rimg);
        return 0;
    }
    if (!s_repl || s_xs_factor != 0 || !nk_tex_scale_config()->budget_bytes) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-only: the pack was not read at start (pack %p, "
                        "texture scale factor %d, copy budget %llu)\n", (void *)s_repl, s_xs_factor,
                (unsigned long long)nk_tex_scale_config()->budget_bytes);
        free(rimg);
        return 0;
    }
    xst_reset();
    xst_pattern(a, 61u);
    xst_pattern(b, 67u);
    memcpy(SR_HOST(XST_ONLY_TEX_B), b, sizeof(b));
    xst_wrote(XST_ONLY_TEX_B, sizeof(b));
    xst_upload(a);
    xst_state(XST_BASE, XST_TEX, 3u, 1, 1);
    xst_repl_expect(rimg, rf, want);
    xst_expect(a, 0, 1, plain);
    free(rimg);
    int ok = xst_draw(20.0f, 140.0f);                /* the first draw that finds the listed texture */
    if (!ok || !xst_report("replace-only", 20, 140, want, "with SR_TEX_REPLACE alone, the first draw of a listed texture is not its replacement")) return 0;
    nk_tex_scale_wait_idle();
    s_tmpl_ok = 0;
    ok = xst_draw(60.0f, 140.0f);
    if (!ok || !xst_report("replace-only", 60, 140, want, "with SR_TEX_REPLACE alone, a later draw of a listed texture is not its replacement")) return 0;
    if (memcmp(want, plain, sizeof(want)) == 0) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-only: the replacement is the texture (vacuous)\n");
        return 0;
    }
    /* A texture the pack does not list (another address): drawn as the game made it, no xBRZ. */
    xst_state(XST_BASE, XST_ONLY_TEX_B, 3u, 1, 1);
    s_tmpl_ok = 0;
    ok = xst_draw(100.0f, 140.0f);
    if (!ok || !xst_report("replace-only", 100, 140, b, "with SR_TEX_REPLACE alone, an unlisted texture is not drawn as made")) return 0;
    printf("gpu texscale selftest: PASS %-12s SR_TEX_REPLACE alone replaces a listed texture, leaves an unlisted one\n",
           "replace-only");

    /* The refusals of a texpack=on start (tex_repl_init): no folder named, a budget outside 1 to
     * 8192 MB, a stored folder that is gone, a folder whose textures.ini names no hash or a hash type
     * the reader does not know, and a pack whose [games] names another
     * game than SR_DISC_ID (or a run with no SR_DISC_ID) each read no pack, so the run draws the
     * game's own textures; the same pack is read for the game it names. The pack this cell drew
     * from is put back afterwards. */
    if (!ace_requested()->texpack) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-only: the harness line has no texpack=on\n");
        return 0;
    }
    char bad[400], ini[480];
    snprintf(bad, sizeof(bad), "%s/texrepl_gpu_bad_pack", SR_SELFTEST_BUILD_ROOT);
    snprintf(ini, sizeof(ini), "%s/textures.ini", bad);
    FILE *fini = nk_platform_mkdir_p(bad) ? fopen(ini, "wb") : NULL;
    const int ini_ok = fini && fputs("[options]\nversion = 1\n", fini) >= 0;
    if (fini) fclose(fini);
    char other[400], other_ini[480];
    snprintf(other, sizeof(other), "%s/texrepl_gpu_other_game_pack", SR_SELFTEST_BUILD_ROOT);
    snprintf(other_ini, sizeof(other_ini), "%s/textures.ini", other);
    FILE *fother = nk_platform_mkdir_p(other) ? fopen(other_ini, "wb") : NULL;
    const int other_ok =
        fother && fputs("[options]\nhash = quick\n[games]\nULUS-99999 = textures.ini\n", fother) >= 0;
    if (fother) fclose(fother);
    char gone[400], unknown_hash[400], unknown_ini[480];
    snprintf(gone, sizeof(gone), "%s/texrepl_gpu_gone_pack", SR_SELFTEST_BUILD_ROOT);
    snprintf(unknown_hash, sizeof(unknown_hash), "%s/texrepl_gpu_crc32_pack", SR_SELFTEST_BUILD_ROOT);
    snprintf(unknown_ini, sizeof(unknown_ini), "%s/textures.ini", unknown_hash);
    FILE *funknown = nk_platform_mkdir_p(unknown_hash) ? fopen(unknown_ini, "wb") : NULL;
    const int unknown_ok = funknown && fputs("[options]\nhash = crc32\n", funknown) >= 0;
    if (funknown) fclose(funknown);
    const char *disc_env = getenv("SR_DISC_ID");
    char disc_copy[64];
    snprintf(disc_copy, sizeof(disc_copy), "%s", disc_env ? disc_env : "");
    const char *pack_dir = getenv("SR_TEX_REPLACE");
    char pack_copy[400];
    snprintf(pack_copy, sizeof(pack_copy), "%s", pack_dir ? pack_dir : "");
    NkTexRepl *drawn = s_repl;
    s_repl = NULL;
    xst_setenv("SR_TEX_REPLACE", NULL);
    tex_repl_init(1);
    const int unnamed_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE", pack_copy);
    xst_setenv("SR_TEX_REPLACE_BUDGET_MB", "0");
    tex_repl_init(1);
    const int budget_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE_BUDGET_MB", NULL);
    xst_setenv("SR_TEX_REPLACE", bad);
    tex_repl_init(1);
    const int malformed_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE", gone);
    tex_repl_init(1);
    const int gone_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE", unknown_hash);
    tex_repl_init(1);
    const int unknown_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_TEX_REPLACE", other);
    xst_setenv("SR_DISC_ID", "NPJH50001");
    tex_repl_init(1);
    const int other_game_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_DISC_ID", NULL);
    tex_repl_init(1);
    const int no_disc_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_DISC_ID", "ULUS99999");
    tex_repl_init(1);
    const int named_game_read = s_repl != NULL;
    tex_repl_shutdown();
    /* A folder whose name is outside any one ANSI code page (an accented letter and a CJK
     * ideograph), named the way the launcher names it (the wide environment on Windows), is read:
     * the runtime does not take the folder through the narrow getenv's code-page bytes. */
    char wide_dir[400], wide_ini[480];
    snprintf(wide_dir, sizeof(wide_dir), "%s/texrepl_gpu_pack_\xC3\xA9\xE6\xBC\xA2", SR_SELFTEST_BUILD_ROOT);
    snprintf(wide_ini, sizeof(wide_ini), "%s/textures.ini", wide_dir);
    FILE *fwide = nk_platform_mkdir_p(wide_dir) ? nk_fopen_utf8(wide_ini, "wb") : NULL;
    const int wide_ok = fwide && fputs("[options]\nhash = quick\n", fwide) >= 0;
    if (fwide) fclose(fwide);
#ifdef _WIN32
    wchar_t wide_value[400];
    const int wide_set = swprintf(wide_value, 400, L"%hs/texrepl_gpu_pack_é漢", SR_SELFTEST_BUILD_ROOT) > 0 &&
                         _wputenv_s(L"SR_TEX_REPLACE", wide_value) == 0;
#else
    const int wide_set = xst_setenv("SR_TEX_REPLACE", wide_dir);
#endif
    tex_repl_init(1);
    const int wide_read = s_repl != NULL;
    tex_repl_shutdown();
    xst_setenv("SR_DISC_ID", disc_copy[0] ? disc_copy : NULL);
    xst_setenv("SR_TEX_REPLACE", pack_copy);
    s_repl = drawn;
    if (!ini_ok || !other_ok || !unknown_ok || !wide_ok || !wide_set || unnamed_read || budget_read ||
        malformed_read || gone_read || unknown_read || other_game_read || no_disc_read || !named_game_read ||
        !wide_read) {
        fprintf(stderr, "gpu texscale selftest: FAIL replace-only: %s\n",
                !ini_ok || !other_ok || !unknown_ok || !wide_ok || !wide_set ? "cannot write the refused packs"
                : unnamed_read ? "texpack=on with no SR_TEX_REPLACE read a pack"
                : budget_read ? "SR_TEX_REPLACE_BUDGET_MB=0 read a pack"
                : malformed_read ? "a textures.ini with no hash type read a pack"
                : gone_read ? "a stored pack whose folder is gone was read"
                : unknown_read ? "a textures.ini with an unknown hash type read a pack"
                : other_game_read ? "a pack whose [games] names another game was read"
                : no_disc_read ? "a pack whose [games] names a game was read by a run with no SR_DISC_ID"
                : !named_game_read ? "a pack was refused for the game its [games] names"
                : "a pack in a folder with a non-ASCII name was refused");
        return 0;
    }
    printf("gpu texscale selftest: PASS %-12s texpack=on with no folder, a bad budget, a gone folder, a "
           "malformed pack or another game's pack reads none; a pack is read for the game it names and from a non-ASCII folder\n",
           "replace-only");
    return 1;
}

int gegpu_texscale_selftest(void) {
    const int f = s_xs_factor;
    if (!f || !s_xs_smart2d) {
        fprintf(stderr, "gpu texscale selftest: FAIL texture scaling or the smart 2D filter is off (factor %d, "
                        "smart2d %d): the Ace line's texscale and smart2d keys did not take\n", f, s_xs_smart2d);
        return 0;
    }
    /* The wiring under test: the factor and the filter in force are the launch line's texscale and
     * smart2d (ace.h), which gegpu_init handed to nk_tex_scale_init, and the run's report says both
     * ran. */
    {
        static char json[ACE_REPORT_MAX];
        char want[32];
        snprintf(want, sizeof(want), "\"texscale\": %d,", f);
        if (f != ace_requested()->texscale || f != ace_effective()->texscale || !ace_requested()->smart2d ||
            !ace_effective()->smart2d || !ace_report_json(json, sizeof(json)) || !strstr(json, want) ||
            !strstr(json, "\"smart2d\": true")) {
            fprintf(stderr, "gpu texscale selftest: FAIL the renderer's factor %d and smart 2D %d are not the "
                            "launch line's (texscale=%d, smart2d=%d; in effect %d, %d), or the report does not "
                            "name them\n", f, s_xs_smart2d, ace_requested()->texscale, ace_requested()->smart2d,
                    ace_effective()->texscale, ace_effective()->smart2d);
            return 0;
        }
        printf("gpu texscale selftest: PASS %-12s the launch line's texscale=%d and smart2d=on are the renderer's "
               "factor and filter\n", "launch-line", f);
    }
    int ok = 1;
    static int (*const cells[])(int) = { xst_cell_scaled_draw, xst_cell_large, xst_cell_upload_cap,
                                         xst_cell_not_ready, xst_cell_rewrite, xst_cell_clut, xst_cell_replace,
                                         xst_cell_replace_size, xst_cell_replace_mips, xst_cell_replace_chain,
                                         xst_cell_replace_tiny, xst_cell_replace_target,
                                         xst_cell_replace_palette, xst_cell_dump, xst_cell_dump_xxh,
                                         xst_cell_dump_palette, xst_cell_dump_mip, xst_cell_dump_redump,
                                         xst_cell_dump_async, xst_cell_dump_exit, xst_cell_dump_stuck,
                                         xst_cell_dump_thread, xst_cell_dump_thread_busy, xst_cell_budget,
                                         xst_cell_budget_evicted,
                                         xst_cell_rtt, xst_cell_color_test, xst_cell_onetoone };
    static const char *const names[] = { "scaled-draw", "large", "upload-cap", "not-ready", "rewrite", "clut",
                                         "replace", "replace-size", "replace-mips", "replace-chain",
                                         "replace-tiny", "replace-target",
                                         "replace-pal", "dump", "dump-xxh",
                                         "dump-pal", "dump-mip", "dump-redump", "dump-async", "dump-exit",
                                         "dump-stuck", "dump-thread", "dump-thread-busy", "budget", "budget-evicted", "rtt",
                                         "color-test", "onetoone" };
    /* The cells before onetoone check copies through 1:1 sprites, so they run with the 1:1 rule
     * off; onetoone turns it back on. */
    s_xs_onetoone_plain = 0;
    /* Guest bytes: in each cell, from its own writes on (xst_reset, xst_wrote), and after it, with
     * one more draw of its last texture while every pending scale lands and a VRAM read of the
     * texture, guest VRAM outside the frames and the palette are the bytes the CPU left: no
     * scaling step writes guest memory. */
    s_xst_guest = (uint8_t *)malloc(XST_VRAM_BYTES);
    if (!s_xst_guest) return 0;
    s_xst_guest_when = NULL;
    xst_guest_sync();
    for (size_t i = 0; ok && i < sizeof(cells) / sizeof(cells[0]); i++) {
        ok = cells[i](f);
        if (!ok) break;
        xst_guest_check("during");
        s_tmpl_ok = 0;
        ok = xst_draw(200.0f, 200.0f);
        nk_tex_scale_wait_idle();
        s_tmpl_ok = 0;
        ok = ok && xst_draw(200.0f, 200.0f);
        if (!ok) {
            fprintf(stderr, "gpu texscale selftest: FAIL guest-bytes after %s: the post-cell draw or readback "
                            "failed\n", names[i]);
            break;
        }
        (void)hook_vram_read(XST_TEX, 4096u);
        xst_guest_check("after");
        if (ok && s_xst_guest_when) {
            fprintf(stderr, "gpu texscale selftest: FAIL guest-bytes %s %s: %s changed (VRAM offset 0x%zx)\n",
                    s_xst_guest_when, names[i],
                    s_xst_guest_off < XST_VRAM_BYTES ? "a guest VRAM byte no cell wrote" : "a CLUT byte",
                    s_xst_guest_off);
            ok = 0;
        }
    }
    free(s_xst_guest);
    s_xst_guest = NULL;
    s_xs_onetoone_plain = 1;
    if (ok) printf("gpu texscale selftest: PASS %-12s VRAM outside the frames and the CLUT only as the cells wrote "
                   "them, during and after each cell\n", "guest-bytes");
    ok = ok && xst_cell_smart2d();
    xst_reset();
    nk_tex_scale_set_sync(0);
    /* Under --twin, the host twin (#2050) draws every cell a second time. xst_reset compared each
     * twin with its image before freeing them. With `--twin native`, the pixels must be equal, so a
     * scaled copy, its factor and clamp, the one-to-one swap and smart 2D all reach the twin pass.
     * As in gegpu_coherence_selftest, a twin found behind its image and re-seeded also fails, and a
     * requested twin must have run to the end: unavailable or turned off fails, never a quiet OK. */
    const char *twin_env = getenv("SR_GPU_TWIN_COLOR");
    if (twin_mode_parse(twin_env) > 0 && !s_twin) {
        fprintf(stderr, "gpu texscale selftest: FAIL twin-identity: the host twin was requested "
                        "(SR_GPU_TWIN_COLOR=%s) but %s\n", twin_env,
                s_twin_unavailable ? "this device refused it"
                : s_cnt_twin_alloc_fail ? "it turned off after a failed allocation" : "it is off");
        ok = 0;
    } else if (s_twin) {
        if (s_twin_identity_failures || s_cnt_twin_reseed) {
            fprintf(stderr, "gpu texscale selftest: FAIL twin-identity (%u identity failure(s), printed above; "
                            "%lu re-seed(s), last lag: %s)\n", s_twin_identity_failures, s_cnt_twin_reseed,
                    s_twin_lag_cause ? s_twin_lag_cause : "none");
            ok = 0;
        } else {
            printf("gpu texscale selftest: PASS %-12s every twin in step with its image%s\n", "twin-identity",
                   s_twin_color ? "" : ", pixel for pixel");
        }
    }
    return ok;
}
