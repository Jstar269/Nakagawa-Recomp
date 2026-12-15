// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#include "gpu_sdl3vk/sdl3vk.h"
#include "gpu_sdl3vk/ge_gpu.h"
#include "nk_shared_helpers.h"
#include "perf.h"

/* The present-mode, plan and scale checks below are assert()s, and the Makefile's CFLAGS may be
 * overridden: keep them in a build that defines NDEBUG, as the other native tests do (#735). */
#ifdef NDEBUG
#undef NDEBUG
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>

/* #2151: the same request/capability policy the running presenter uses, with synthetic query
 * results. No Vulkan device is needed for these cases; individual missing bits must survive
 * beside one another, and an option the run did not request must not become a notice. */
static void test_missing_device_features(void) {
    const Sdl3VkFeatureSupport all = {
        .extensions_known = true, .float_controls = true, .denorm_preserve_f32 = true,
        .interlock = true, .pixel_interlock = true, .fragment_stores_atomics = true,
        .rgba8_storage = true, .sampler_anisotropy = true, .max_sampler_anisotropy = 16.0f
    };
    Sdl3VkFeatureSupport have = all;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) == 0u);
    have.sampler_anisotropy = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_SAMPLER_ANISOTROPY));
    assert(sdl3vk_missing_features_for(&have, true, true, 0, true) == 0u);
    have = all;
    have.max_sampler_anisotropy = 8.0f;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_ANISOTROPY_LEVEL));
    assert(sdl3vk_missing_features_for(&have, true, true, 8, true) == 0u);
    have.max_sampler_anisotropy = 1.0f;
    assert(sdl3vk_missing_features_for(&have, true, true, 2, true) ==
           (1u << NK_RENDER_FEATURE_ANISOTROPY_LEVEL));
    have = all;
    have.float_controls = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_FLOAT_CONTROLS));
    assert(sdl3vk_missing_features_for(&have, true, false, 16, true) == 0u);
    have = all;
    have.denorm_preserve_f32 = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_DENORM_PRESERVE_F32));
    have = all;
    have.interlock = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_INTERLOCK));
    assert(sdl3vk_missing_features_for(&have, true, true, 16, false) == 0u);
    have = all;
    have.pixel_interlock = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_PIXEL_INTERLOCK));
    have.fragment_stores_atomics = false;
    have.rgba8_storage = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           ((1u << NK_RENDER_FEATURE_PIXEL_INTERLOCK) |
            (1u << NK_RENDER_FEATURE_FRAGMENT_STORES_ATOMICS) | (1u << NK_RENDER_FEATURE_RGBA8_STORAGE)));
    /* Explicit snapshot selection suppresses all of those missing interlock prerequisites. */
    assert(sdl3vk_missing_features_for(&have, true, true, 16, false) == 0u);
    memset(&have, 0, sizeof(have));
    have.extensions_known = true;
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           ((1u << NK_RENDER_FEATURE_SAMPLER_ANISOTROPY) | (1u << NK_RENDER_FEATURE_FLOAT_CONTROLS) |
            (1u << NK_RENDER_FEATURE_INTERLOCK)));
    /* Absent extensions do not fabricate values for unqueried feature bits. */
    assert(sdl3vk_missing_features_for(&have, true, false, 0, false) == 0u);
    assert(sdl3vk_missing_features_for(&have, false, true, 16, true) == 0u);
    have.extensions_known = false;
    assert(sdl3vk_missing_features_for(&have, true, true, 0, true) == 0u);
    assert(sdl3vk_missing_features_for(&have, true, true, 16, true) ==
           (1u << NK_RENDER_FEATURE_SAMPLER_ANISOTROPY));
}

/* Deterministic present-source capture regression (issue #57): arms captures, drives the
 * production present path with synthetic pixels (CPU framebuffer and GPU render-target
 * paths), and byte-checks the published P6 PPMs. No game binaries, captures, or private
 * inputs are consumed.
 *
 * Exit codes: 0 = all captures byte-exact and validation-clean; 77 = SKIP (no Vulkan or
 * no validation layer installed); 1 = a capture/policy/validation failure. */
int main(void) {
    sr_perf_init();
    test_missing_device_features();
    /* Settings consumers that need no window: SR_VSYNC picks the swapchain
     * present mode, SR_RESOLUTION_SCALE/SR_GPU_SCALE pick the render scale. */
    /* Swapchain transform and extent (Android rotation): the presenter never pre-rotates its
     * picture, so a surface that offers the identity transform gets it, at the window's own
     * orientation (a 90 or 270 degree surface may report the display's native extent). */
    {
        unsigned w = 0, h = 0;
        const int all = 0x1 | 0x2 | 0x4 | 0x8;
        /* Driver reporting the native (portrait) extent for a landscape window: swapped. */
        assert(sdl3vk_pick_swap_transform(all, 0x2, 1080, 2342, 2342, 1080, &w, &h) == 1);
        assert(w == 2342 && h == 1080);
        assert(sdl3vk_pick_swap_transform(all, 0x8, 1080, 2342, 2342, 1080, &w, &h) == 1);
        assert(w == 2342 && h == 1080);
        /* Driver reporting the window's own extent with the rotation: kept (the emulator). */
        assert(sdl3vk_pick_swap_transform(all, 0x2, 2400, 1080, 2400, 1080, &w, &h) == 1);
        assert(w == 2400 && h == 1080);
        /* No window size known: a turned surface is swapped. */
        assert(sdl3vk_pick_swap_transform(all, 0x2, 1080, 2342, 0, 0, &w, &h) == 1);
        assert(w == 2342 && h == 1080);
        /* A square surface has nothing to swap. */
        assert(sdl3vk_pick_swap_transform(all, 0x2, 1000, 1000, 0, 0, &w, &h) == 1);
        assert(w == 1000 && h == 1000);
        /* Upright portrait and every desktop surface: identity, extent unchanged. */
        assert(sdl3vk_pick_swap_transform(0x1, 0x1, 1080, 2342, 1080, 2342, &w, &h) == 1);
        assert(w == 1080 && h == 2342);
        assert(sdl3vk_pick_swap_transform(0x1 | 0x2, 0x4, 640, 480, 640, 480, &w, &h) == 1);
        assert(w == 640 && h == 480);
        /* No identity on offer: the current transform and extent are kept. */
        assert(sdl3vk_pick_swap_transform(0x2, 0x2, 1080, 2342, 2342, 1080, &w, &h) == 2);
        assert(w == 1080 && h == 2342);
        /* The extent the swapchain is made with: clamped to the surface's image extent limits, and
         * the window's pixel size when the surface lets the swapchain choose. */
        assert(sdl3vk_swap_extent(all, 0x2, 1080, 2342, 2342, 1080, 1, 1, 4096, 4096, &w, &h) == 1);
        assert(w == 2342 && h == 1080);
        assert(sdl3vk_swap_extent(all, 0x2, 1080, 2342, 2342, 1080, 1, 1, 2000, 2000, &w, &h) == 1);
        assert(w == 2000 && h == 1080);
        assert(sdl3vk_swap_extent(all, 0x1, 640, 480, 640, 480, 800, 600, 4096, 4096, &w, &h) == 1);
        assert(w == 800 && h == 600);
        assert(sdl3vk_swap_extent(all, 0x1, 0xFFFFFFFFu, 0xFFFFFFFFu, 1280, 720, 1, 1, 4096, 4096,
                                  &w, &h) == 1);
        assert(w == 1280 && h == 720);
        /* A turned surface whose largest image is smaller than its extent: the clamped extent the
         * swapchain has is what a later look at the surface gives again, so it is not "changed". */
        {
            unsigned sw = 0, sh = 0, nw = 0, nh = 0;
            sdl3vk_swap_extent(all, 0x2, 1080, 2342, 2342, 1080, 1, 1, 2000, 2000, &sw, &sh);
            sdl3vk_swap_extent(all, 0x2, 1080, 2342, 2342, 1080, 1, 1, 2000, 2000, &nw, &nh);
            assert(!sdl3vk_suboptimal_needs_rebuild(1, nw, nh, sw, sh));
        }
        /* A suboptimal result: rebuilt everywhere but on a swapchain the compositor rotates, where
         * only a changed extent counts. */
        assert(sdl3vk_suboptimal_needs_rebuild(0, 640, 480, 640, 480) == 1);
        assert(sdl3vk_suboptimal_needs_rebuild(0, 800, 600, 640, 480) == 1);
        assert(sdl3vk_suboptimal_needs_rebuild(1, 2342, 1080, 2342, 1080) == 0);
        assert(sdl3vk_suboptimal_needs_rebuild(1, 1080, 2342, 2342, 1080) == 1);
        assert(sdl3vk_suboptimal_needs_rebuild(1, 2342, 1081, 2342, 1080) == 1);
        assert(sdl3vk_suboptimal_needs_rebuild(1, 2343, 1080, 2342, 1080) == 1);
        /* A window size change is rebuilt only with a swapchain, in the foreground, on a live
         * surface. */
        assert(sdl3vk_resize_rebuild_due(1, 1, 0, 0) == 1);
        assert(sdl3vk_resize_rebuild_due(0, 1, 0, 0) == 0);
        assert(sdl3vk_resize_rebuild_due(1, 0, 0, 0) == 0);
        assert(sdl3vk_resize_rebuild_due(1, 1, 1, 0) == 0);
        assert(sdl3vk_resize_rebuild_due(1, 1, 0, 1) == 0);
    }
    {
        static const int fifo_only[] = { 2 };
        static const int fifo_mailbox[] = { 2, 1 };
        static const int fifo_immediate[] = { 2, 0 };
        assert(sdl3vk_pick_present_mode(1, fifo_only, 1) == 2);
        assert(sdl3vk_pick_present_mode(1, fifo_mailbox, 2) == 2);
        assert(sdl3vk_pick_present_mode(0, fifo_mailbox, 2) == 1);
        assert(sdl3vk_pick_present_mode(0, fifo_immediate, 2) == 0);
        assert(sdl3vk_pick_present_mode(0, fifo_only, 1) == 2);
        assert(sdl3vk_pick_present_mode(0, NULL, 0) == 2);
        /* VSync off prefers MAILBOX over IMMEDIATE wherever the surface lists them. */
        static const int all_immediate_first[] = { 2, 3, 0, 1, 1000361000 };
        assert(sdl3vk_pick_present_mode(0, all_immediate_first, 5) == 1);
        assert(sdl3vk_pick_present_mode(1, all_immediate_first, 5) == 2);
    }
    /* The present-mode stderr line names the mode, the reason and the surface's list. */
    {
        static const int all_modes[] = { 2, 3, 1, 0, 1000361000 };
        static const int fifo_immediate[] = { 2, 0 };
        static const int fifo_only[] = { 2 };
        char line[256];
        int n = sdl3vk_present_mode_line(0, all_modes, 5, 1, 0, line, sizeof(line));
        assert(n == (int)strlen(line));
        assert(strcmp(line, "sdl3vk: swapchain created: present mode MAILBOX (VSync off; the "
                            "surface offers MAILBOX, which does not tear); surface offers FIFO "
                            "FIFO_RELAXED MAILBOX IMMEDIATE FIFO_LATEST_READY") == 0);
        sdl3vk_present_mode_line(1, all_modes, 5, 2, 1, line, sizeof(line));
        assert(strncmp(line, "sdl3vk: swapchain recreated: present mode FIFO (VSync on);", 58) == 0);
        sdl3vk_present_mode_line(0, fifo_immediate, 2, 0, 1, line, sizeof(line));
        assert(strstr(line, "present mode IMMEDIATE (VSync off; the surface offers no MAILBOX, "
                            "and IMMEDIATE can tear); surface offers FIFO IMMEDIATE") != NULL);
        sdl3vk_present_mode_line(0, fifo_only, 1, 2, 0, line, sizeof(line));
        assert(strstr(line, "present mode FIFO (VSync off, but the surface offers neither MAILBOX "
                            "nor IMMEDIATE, so FIFO keeps VSync); surface offers FIFO") != NULL);
        sdl3vk_present_mode_line(0, NULL, 0, 2, 0, line, sizeof(line));
        assert(strstr(line, "surface offers none") != NULL);
        static const int odd[] = { 7 };
        sdl3vk_present_mode_line(1, odd, 1, 2, 0, line, sizeof(line));
        assert(strstr(line, "surface offers mode7") != NULL);
        char tiny[16];
        n = sdl3vk_present_mode_line(0, all_modes, 5, 1, 0, tiny, sizeof(tiny));
        assert(n == 15 && strlen(tiny) == 15);
        /* The line prints for the first swapchain and when a recreation changes the mode or
         * the VSync setting, never for a resize that keeps both. */
        int last_mode = -1, last_vsync = -1;
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 2, 1) == 1);
        assert(last_mode == 2 && last_vsync == 1);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 2, 1) == 0);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 2, 7) == 0);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 1, 0) == 1);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 1, 0) == 0);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 2, 0) == 1);
        assert(sdl3vk_present_mode_log_due(&last_mode, &last_vsync, 2, 1) == 1);
        assert(last_mode == 2 && last_vsync == 1);
    }
    /* Surface-format pick (issue #884): VK_INCOMPLETE (5) is a success code, so the first 32
     * formats of a 40-format surface still count; BGRA8 UNORM (44) wins when present, then
     * RGBA8 UNORM (37), else entry 0; zero formats, NULL lists and failed queries are refused. */
    {
        enum { FMT_R8G8B8A8_UNORM = 37, FMT_BGRA8_UNORM = 44 };
        enum { RES_SUCCESS = 0, RES_INCOMPLETE = 5, RES_OUT_OF_HOST_MEMORY = -1 };
        static const int two_bgra[] = { 37, 44, 37, 44 };
        static const int no_bgra[] = { 37, 50 };
        int big[40];
        for (int i = 0; i < 40; i++) big[i] = FMT_R8G8B8A8_UNORM;
        big[20] = FMT_BGRA8_UNORM;
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 32, big) == 20);
        big[20] = FMT_R8G8B8A8_UNORM;
        big[35] = FMT_BGRA8_UNORM;   /* past the 32-entry cap: never seen */
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 40, big) == 0);
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 35, big) == 0);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 4, two_bgra) == 1);  /* first match */
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, no_bgra) == 0);   /* fallback */
        /* An 8-bit UNORM format the HUD can be copied into, and the frame blit writes without
         * an sRGB encode, wins over an sRGB, 10-bit or half-float entry listed first. */
        static const int srgb_first[] = { 50, FMT_R8G8B8A8_UNORM };
        static const int wide_first[] = { 64, 97, FMT_R8G8B8A8_UNORM, FMT_BGRA8_UNORM };
        static const int no_8bit_unorm[] = { 97, 50 };
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, srgb_first) == 1);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 3, wide_first) == 2);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 4, wide_first) == 3);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, no_8bit_unorm) == 0);
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 2, no_bgra) == 0);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 0, two_bgra) == -1); /* zero count */
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 0, two_bgra) == -1);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, NULL) == -1);
        assert(sdl3vk_pick_surface_format(RES_OUT_OF_HOST_MEMORY, 4, two_bgra) == -1);
    }
    /* Neither preferred format (issue #4545): an sRGB format listed first never wins over a
     * UNORM or other non-sRGB format, a UNORM format wins over a wider float one, and only an
     * sRGB-only surface gets an sRGB format; any pick but the two preferred formats is named on
     * stderr, and an sRGB pick says colours are encoded twice. */
    {
        enum { FMT_BGRA8_SRGB = 50, FMT_RGBA8_SRGB = 43, FMT_A2B10G10R10_UNORM = 64,
               FMT_RGBA16_SFLOAT = 97, FMT_A8B8G8R8_SRGB = 57 };
        static const int srgb_then_unorm[] = { FMT_BGRA8_SRGB, FMT_A2B10G10R10_UNORM };
        static const int srgb_then_float[] = { FMT_BGRA8_SRGB, FMT_RGBA16_SFLOAT };
        static const int float_then_unorm[] = { FMT_RGBA16_SFLOAT, FMT_BGRA8_SRGB,
                                                FMT_A2B10G10R10_UNORM };
        static const int srgb_only[] = { FMT_BGRA8_SRGB, FMT_RGBA8_SRGB, FMT_A8B8G8R8_SRGB };
        static const int unknown_first[] = { 1000156000, FMT_BGRA8_SRGB };
        static const int preferred[] = { FMT_BGRA8_SRGB, 44 };
        assert(sdl3vk_pick_surface_format(0, 2, srgb_then_unorm) == 1);
        assert(sdl3vk_pick_surface_format(5, 2, srgb_then_unorm) == 1);
        assert(sdl3vk_pick_surface_format(0, 2, srgb_then_float) == 1);
        assert(sdl3vk_pick_surface_format(0, 3, float_then_unorm) == 2);
        assert(sdl3vk_pick_surface_format(0, 3, srgb_only) == 0);
        assert(sdl3vk_pick_surface_format(0, 2, unknown_first) == 0);
        assert(sdl3vk_pick_surface_format(0, 2, preferred) == 1);
        /* An sRGB entry past the 32-entry cap is never read, so a UNORM one there is not seen. */
        int big[40];
        for (int i = 0; i < 40; i++) big[i] = FMT_BGRA8_SRGB;
        big[31] = FMT_A2B10G10R10_UNORM;
        assert(sdl3vk_pick_surface_format(5, 40, big) == 31);
        big[31] = FMT_BGRA8_SRGB;
        big[32] = FMT_A2B10G10R10_UNORM;
        assert(sdl3vk_pick_surface_format(5, 40, big) == 0);

        assert(strcmp(sdl3vk_surface_format_name(44), "B8G8R8A8_UNORM") == 0);
        assert(strcmp(sdl3vk_surface_format_name(FMT_BGRA8_SRGB), "B8G8R8A8_SRGB") == 0);
        assert(sdl3vk_surface_format_name(1000156000) == NULL);
        char line[512];
        assert(sdl3vk_surface_format_line(preferred, 2, 1, 0, line, sizeof(line)) == 0);
        assert(line[0] == '\0');
        assert(sdl3vk_surface_format_line(preferred, 2, 2, 0, line, sizeof(line)) == 0);
        assert(sdl3vk_surface_format_line(NULL, 2, 0, 0, line, sizeof(line)) == 0);
        int n = sdl3vk_surface_format_line(srgb_then_unorm, 2, 1, 0, line, sizeof(line));
        assert(n == (int)strlen(line) && n > 0);
        assert(strcmp(line, "sdl3vk: swapchain created: surface format A2B10G10R10_UNORM_PACK32 "
                            "(the surface offers neither B8G8R8A8_UNORM nor R8G8B8A8_UNORM; this "
                            "is the first UNORM format it lists); surface offers B8G8R8A8_SRGB "
                            "A2B10G10R10_UNORM_PACK32") == 0);
        n = sdl3vk_surface_format_line(srgb_then_float, 2, 1, 1, line, sizeof(line));
        assert(strcmp(line, "sdl3vk: swapchain recreated: surface format R16G16B16A16_SFLOAT "
                            "(the surface offers no UNORM format; this is the first format it "
                            "lists that is not sRGB); surface offers B8G8R8A8_SRGB "
                            "R16G16B16A16_SFLOAT") == 0);
        n = sdl3vk_surface_format_line(srgb_only, 3, 0, 1, line, sizeof(line));
        assert(strcmp(line, "sdl3vk: swapchain recreated: surface format B8G8R8A8_SRGB (the "
                            "surface offers only sRGB formats, so colours will be encoded twice "
                            "and the picture will look too light); surface offers B8G8R8A8_SRGB "
                            "R8G8B8A8_SRGB A8B8G8R8_SRGB_PACK32") == 0);
        n = sdl3vk_surface_format_line(unknown_first, 2, 0, 0, line, sizeof(line));
        assert(strstr(line, "surface format VkFormat1000156000 (") != NULL);
        assert(strstr(line, "surface offers VkFormat1000156000 B8G8R8A8_SRGB") != NULL);
        char tiny[16];
        n = sdl3vk_surface_format_line(srgb_only, 3, 0, 0, tiny, sizeof(tiny));
        assert(n == 15 && strlen(tiny) == 15);
    }
    /* F3 (#314): off, the performance HUD, off again; developer mode adds the profile HUD
     * between them, and a profile mode outside developer mode goes off. */
    {
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_OFF, 0) == SDL3VK_HUD_PERF);
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_PERF, 0) == SDL3VK_HUD_OFF);
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_OFF, 1) == SDL3VK_HUD_PERF);
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_PERF, 1) == SDL3VK_HUD_PROFILE);
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_PROFILE, 1) == SDL3VK_HUD_OFF);
        assert(sdl3vk_hud_next_mode(SDL3VK_HUD_PROFILE, 0) == SDL3VK_HUD_OFF);
        assert(sdl3vk_developer_mode() == 0);   /* nothing opened a window here */
        sdl3vk_hud_set_enabled(1);
        assert(sdl3vk_hud_mode() == SDL3VK_HUD_PERF);
        sdl3vk_hud_set_enabled(0);
        assert(sdl3vk_hud_mode() == SDL3VK_HUD_OFF && !sdl3vk_hud_is_enabled());
    }
    /* Present scaling (issue #1129): destination rectangle, prescale factor and final filter
     * for each mode. An exact integer fit is one nearest blit in every mode. */
    {
#define PLAN_IS(p, X, Y, W, H, PRE, NEAR) \
    ((p).x == (X) && (p).y == (Y) && (p).w == (W) && (p).h == (H) && \
     (p).prescale == (PRE) && (p).nearest == (NEAR))
        enum { SHARP = SDL3VK_SCALING_SHARP, INTEGER = SDL3VK_SCALING_INTEGER,
               BILINEAR = SDL3VK_SCALING_BILINEAR };
        assert(sdl3vk_parse_present_scaling(NULL) == SHARP);
        assert(sdl3vk_parse_present_scaling("") == SHARP);
        assert(sdl3vk_parse_present_scaling("sharp") == SHARP);
        assert(sdl3vk_parse_present_scaling("integer") == INTEGER);
        assert(sdl3vk_parse_present_scaling("bilinear") == BILINEAR);
        assert(sdl3vk_parse_present_scaling("Sharp") == -1);
        assert(sdl3vk_parse_present_scaling("linear") == -1);
        static const int modes[] = { SHARP, INTEGER, BILINEAR };
        for (int m = 0; m < 3; m++) {
            Sdl3VkPresentPlan p;
            p = sdl3vk_present_plan(modes[m], 480, 272, 480, 272, 4096);   /* 1x: unchanged */
            assert(PLAN_IS(p, 0, 0, 480, 272, 1, 1));
            p = sdl3vk_present_plan(modes[m], 480, 272, 960, 544, 4096);   /* 2x */
            assert(PLAN_IS(p, 0, 0, 960, 544, 1, 1));
            p = sdl3vk_present_plan(modes[m], 480, 272, 1440, 816, 4096);  /* 3x */
            assert(PLAN_IS(p, 0, 0, 1440, 816, 1, 1));
            p = sdl3vk_present_plan(modes[m], 480, 272, 1920, 1088, 4096); /* 4x */
            assert(PLAN_IS(p, 0, 0, 1920, 1088, 1, 1));
            p = sdl3vk_present_plan(modes[m], 0, 0, 960, 544, 4096);       /* nothing to draw */
            assert(p.w == 0 && p.h == 0 && p.prescale == 1);
            p = sdl3vk_present_plan(modes[m], 480, 272, 0, 544, 4096);
            assert(p.w == 0 && p.h == 0 && p.prescale == 1);
        }
        Sdl3VkPresentPlan p;
        p = sdl3vk_present_plan(SHARP, 480, 272, 480, 272, 4096);
        assert(!sdl3vk_present_needs_clear(&p, 480, 272));
        p = sdl3vk_present_plan(SHARP, 480, 272, 1280, 480, 4096); /* pillarbox */
        assert(p.x == 216 && p.y == 0 && p.w == 847 && p.h == 480);
        assert(sdl3vk_present_needs_clear(&p, 1280, 480));
        p = sdl3vk_present_plan(SHARP, 480, 272, 800, 600, 4096); /* letterbox */
        assert(p.x == 0 && p.y == 73 && p.w == 800 && p.h == 453);
        assert(sdl3vk_present_needs_clear(&p, 800, 600));
        /* 1080p fullscreen: 3.97x fits 1905x1080. Sharp enlarges to 4x (1920x1088) with nearest,
         * then shrinks linearly; integer letterboxes 3x; bilinear is one linear blit. */
        p = sdl3vk_present_plan(SHARP, 480, 272, 1920, 1080, 4096);
        assert(PLAN_IS(p, 7, 0, 1905, 1080, 4, 0));
        p = sdl3vk_present_plan(INTEGER, 480, 272, 1920, 1080, 4096);
        assert(PLAN_IS(p, 240, 132, 1440, 816, 1, 1));
        p = sdl3vk_present_plan(BILINEAR, 480, 272, 1920, 1080, 4096);
        assert(PLAN_IS(p, 7, 0, 1905, 1080, 1, 0));
        /* A fractional window. */
        p = sdl3vk_present_plan(SHARP, 480, 272, 1000, 600, 4096);
        assert(PLAN_IS(p, 0, 17, 1000, 566, 3, 0));
        /* One pixel past 2x on one axis: prescale 2x (960x544) and stretch one pixel, not 3x. */
        p = sdl3vk_present_plan(SHARP, 480, 272, 961, 545, 4096);
        assert(PLAN_IS(p, 0, 0, 961, 544, 2, 0));
        p = sdl3vk_present_plan(INTEGER, 480, 272, 1000, 600, 4096);
        assert(PLAN_IS(p, 20, 28, 960, 544, 1, 1));
        /* Smaller than the source: every mode shrinks with one linear blit. */
        for (int m = 0; m < 3; m++) {
            p = sdl3vk_present_plan(modes[m], 480, 272, 400, 300, 4096);
            assert(PLAN_IS(p, 0, 37, 400, 226, 1, 0));
        }
        /* A 2x render-scaled source: integer multiples are of the source pixels. */
        p = sdl3vk_present_plan(SHARP, 960, 544, 1920, 1080, 4096);
        assert(PLAN_IS(p, 7, 0, 1905, 1080, 2, 0));
        p = sdl3vk_present_plan(INTEGER, 960, 544, 1920, 1080, 4096);
        assert(PLAN_IS(p, 480, 268, 960, 544, 1, 1));
        /* 4K: the 8x prescale needs 3840 pixels; a device limit below that falls back to linear. */
        p = sdl3vk_present_plan(SHARP, 480, 272, 3840, 2160, 4096);
        assert(PLAN_IS(p, 14, 0, 3811, 2160, 8, 0));
        p = sdl3vk_present_plan(SHARP, 480, 272, 3840, 2160, 2048);
        assert(PLAN_IS(p, 14, 0, 3811, 2160, 1, 0));
        /* Every 480k x 272k source still fits as the 480:272 PSP picture did, to the pixel. */
        for (int k = 1; k <= 4; k++)
            for (int dw = 1; dw <= 4000; dw += 13)
                for (int dh = 1; dh <= 2400; dh += 11) {
                    int vw = dw, vh = dw * 272 / 480;
                    if (vh > dh) { vh = dh; vw = dh * 480 / 272; }
                    for (int m = 0; m < 3; m += 2) {   /* sharp and bilinear keep the fit */
                        p = sdl3vk_present_plan(modes[m], 480 * k, 272 * k, dw, dh, 4096);
                        assert(p.w == vw && p.h == vh && p.x == (dw - vw) / 2 && p.y == (dh - vh) / 2);
                    }
                }
        /* A widescreen Fill picture, (480 + 2D) x 272, fits its own shape (#1881): 21:9's D 76
         * gives 632 columns, 32:9's D 240 gives 960. */
        p = sdl3vk_present_plan(BILINEAR, 632, 272, 2520, 1080, 4096);
        assert(PLAN_IS(p, 5, 0, 2509, 1080, 1, 0));
        p = sdl3vk_present_plan(SHARP, 960, 272, 3840, 1080, 4096);
        assert(PLAN_IS(p, 14, 0, 3811, 1080, 4, 0));
        p = sdl3vk_present_plan(INTEGER, 960, 272, 3840, 1080, 4096);
        assert(PLAN_IS(p, 480, 132, 2880, 816, 1, 1));
        /* A display cutout (#4038): the picture is fitted beside the strip and kept off it.
         * 1920x1080 with an 80-pixel strip at one short edge: Sharp fits 1840x1042 against it
         * (prescale 4x), at either edge; Integer's 1440x816 already clears it and stays centred. */
        const Sdl3VkInsets none = { 0, 0, 0, 0 }, left80 = { 80, 0, 0, 0 }, right80 = { 0, 0, 80, 0 };
        p = sdl3vk_present_plan_inset(SHARP, 480, 272, 1920, 1080, left80, 4096);
        assert(PLAN_IS(p, 80, 19, 1840, 1042, 4, 0));
        p = sdl3vk_present_plan_inset(SHARP, 480, 272, 1920, 1080, right80, 4096);
        assert(PLAN_IS(p, 0, 19, 1840, 1042, 4, 0));
        p = sdl3vk_present_plan_inset(INTEGER, 480, 272, 1920, 1080, left80, 4096);
        assert(PLAN_IS(p, 240, 132, 1440, 816, 1, 1));
        /* 21:9 (2520x1080) with a 90-pixel strip: the 632-column Fill picture, 2509 wide without
         * it, is 2430x1045 beside it. */
        p = sdl3vk_present_plan_inset(BILINEAR, 632, 272, 2520, 1080,
                                      (Sdl3VkInsets){ 90, 0, 0, 0 }, 4096);
        assert(PLAN_IS(p, 90, 17, 2430, 1045, 1, 0));
        /* A strip along a long edge: the picture shrinks to the height left and clears it. */
        p = sdl3vk_present_plan_inset(SHARP, 480, 272, 1920, 1080, (Sdl3VkInsets){ 0, 60, 0, 0 }, 4096);
        assert(p.y >= 60 && p.y + p.h <= 1080 && p.h == 1020 && p.w == 1800);
        /* No strip, and negative strips, place it as before; so do strips that leave no area. */
        const Sdl3VkInsets kept[] = { none, { -5, -5, -5, -5 } };
        for (size_t i = 0; i < sizeof kept / sizeof kept[0]; i++)
            for (int m = 0; m < 3; m++)
                for (int dw = 1; dw <= 4000; dw += 97)
                    for (int dh = 1; dh <= 2400; dh += 89) {
                        const Sdl3VkPresentPlan a = sdl3vk_present_plan(modes[m], 632, 272, dw, dh, 4096);
                        p = sdl3vk_present_plan_inset(modes[m], 632, 272, dw, dh, kept[i], 4096);
                        assert(PLAN_IS(p, a.x, a.y, a.w, a.h, a.prescale, a.nearest));
                    }
        p = sdl3vk_present_plan_inset(SHARP, 480, 272, 1920, 1080, (Sdl3VkInsets){ 960, 0, 960, 0 }, 4096);
        assert(PLAN_IS(p, 7, 0, 1905, 1080, 4, 0));
        p = sdl3vk_present_plan_inset(SHARP, 480, 272, 1920, 1080, (Sdl3VkInsets){ 0, 700, 0, 400 }, 4096);
        assert(PLAN_IS(p, 7, 0, 1905, 1080, 4, 0));
        /* The rows a system screen keyboard must leave in view (#4003), as a window rectangle:
         * frame rows 224 to 272 of a 2400x1080 landscape picture (1905x1080 at x 247) are
         * window rows 889 to 1080 across the picture; at two pixels per point, half of that,
         * rounded outward. Nothing for an empty band, an empty plan or no scale. */
        {
            int rx = -1, ry = -1, rw = -1, rh = -1;
            p = sdl3vk_present_plan(SHARP, 480, 272, 2400, 1080, 4096);
            assert(PLAN_IS(p, 247, 0, 1905, 1080, 4, 0));
            assert(sdl3vk_text_area_rect(&p, 1.0f, 224, 272, &rx, &ry, &rw, &rh));
            assert(rx == 247 && ry == 889 && rw == 1905 && rh == 191);
            assert(sdl3vk_text_area_rect(&p, 2.0f, 224, 272, &rx, &ry, &rw, &rh));
            assert(rx == 123 && ry == 444 && rw == 953 && rh == 96);
            assert(sdl3vk_text_area_rect(&p, 1.0f, 224, 400, &rx, &ry, &rw, &rh));
            assert(ry == 889 && rh == 191);   /* the band ends at the frame's bottom */
            rx = ry = rw = rh = -1;
            assert(!sdl3vk_text_area_rect(&p, 1.0f, 100, 100, &rx, &ry, &rw, &rh));
            assert(!sdl3vk_text_area_rect(&p, 0.0f, 224, 272, &rx, &ry, &rw, &rh));
            assert(!sdl3vk_text_area_rect(NULL, 1.0f, 224, 272, &rx, &ry, &rw, &rh));
            p = sdl3vk_present_plan(SHARP, 0, 0, 2400, 1080, 4096);
            assert(!sdl3vk_text_area_rect(&p, 1.0f, 224, 272, &rx, &ry, &rw, &rh));
            assert(rx == -1 && ry == -1 && rw == -1 && rh == -1);
        }
#undef PLAN_IS
    }
    /* Fullscreen (#4001): Settings > Fullscreen chooses on a desktop; Android is always
     * fullscreen, which SDL turns into immersive mode there. */
    assert(!sdl3vk_wants_fullscreen(NULL, 0));
    assert(!sdl3vk_wants_fullscreen("", 0));
    assert(!sdl3vk_wants_fullscreen("0", 0));
    assert(sdl3vk_wants_fullscreen("1", 0));
    assert(sdl3vk_wants_fullscreen(NULL, 1));
    assert(sdl3vk_wants_fullscreen("", 1));
    assert(sdl3vk_wants_fullscreen("0", 1));
    assert(sdl3vk_wants_fullscreen("1", 1));
    assert(sr_parse_render_scale(NULL, NULL, 4) == 1);
    assert(sr_parse_render_scale(NULL, "1", 4) == 1);
    assert(sr_parse_render_scale(NULL, "3", 4) == 3);
    assert(sr_parse_render_scale(NULL, "4", 4) == 4);
    assert(sr_parse_render_scale(NULL, "8", 4) == 4);  /* clamp */
    assert(sr_parse_render_scale(NULL, "bogus", 4) == 1);
    assert(sr_parse_render_scale("2", "4", 4) == 2);  /* diagnostic wins */
    assert(sr_parse_render_scale("", "4", 4) == 4);   /* empty falls through */
    int rc = sdl3vk_capture_selftest();
    if (rc == 0) return 0;
    if (rc == 77) return 77;
    return 1;
}
