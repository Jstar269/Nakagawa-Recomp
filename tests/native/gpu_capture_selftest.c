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
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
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
/* Low latency's path (#2299), from fake device extension lists: present-wait only with both
 * extensions and both features, whatever else the device lists. */
static void test_latency_path(void) {
    static const char *const both[] = {"VK_KHR_swapchain", "VK_KHR_present_wait", "VK_KHR_present_id"};
    static const char *const no_wait[] = {"VK_KHR_present_id", "VK_NV_low_latency2", "VK_AMD_anti_lag"};
    static const char *const no_id[] = {"VK_KHR_present_wait"};
    static const char *const later[] = {"VK_KHR_present_id2", "VK_KHR_present_wait2"};
    assert(sdl3vk_pick_latency_path(true, both, 3, true, true) == SDL3VK_LATENCY_PRESENT_WAIT);
    assert(sdl3vk_pick_latency_path(false, both, 3, true, true) == SDL3VK_LATENCY_NONE);
    assert(sdl3vk_pick_latency_path(true, both, 3, false, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, both, 3, true, false) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, both, 2, true, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, no_wait, 3, true, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, no_id, 1, true, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, later, 2, true, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_pick_latency_path(true, NULL, 0, true, true) == SDL3VK_LATENCY_UNAVAILABLE);
    assert(sdl3vk_parse_low_latency(NULL) == SDL3VK_LOW_LATENCY_OFF);
    assert(sdl3vk_parse_low_latency("") == SDL3VK_LOW_LATENCY_OFF);
    assert(sdl3vk_parse_low_latency("off") == SDL3VK_LOW_LATENCY_OFF);
    assert(sdl3vk_parse_low_latency("on") == SDL3VK_LOW_LATENCY_ON);
    assert(sdl3vk_parse_low_latency("measure") == SDL3VK_LOW_LATENCY_MEASURE);
    assert(sdl3vk_parse_low_latency("1") == -1);
}

/* HDR10's swapchain pair (#2298), from fake surface lists: a 10-bit format in the ST 2084 colour
 * space that can take a copy, blue-high first; nothing else is HDR10. And SR_HDR's words. */
static void test_hdr_pick(void) {
    enum { A2R10 = 58, A2B10 = 64, BGRA8 = 44, RGBA16F = 97 };
    enum { SRGB = 0, SCRGB = 1000104002, HDR10 = 1000104008, HLG = 1000104010 };
    enum { COPY = 0x8000 };   /* VK_FORMAT_FEATURE_TRANSFER_DST_BIT */
    static const int formats[] = { BGRA8, A2R10, A2B10, A2B10, RGBA16F };
    static const int both[] = { SRGB, HDR10, SRGB, HDR10, SCRGB };
    static const int red_high[] = { SRGB, HDR10, SRGB, HLG, SCRGB };
    static const int sdr[] = { SRGB, SRGB, SRGB, HLG, SCRGB };
    static const int wrong_format[] = { HDR10, SRGB, SRGB, SRGB, HDR10 };
    static const unsigned all[] = { COPY, COPY, COPY, COPY, COPY };
    static const unsigned no_copy[] = { COPY, COPY, COPY, 0x80, COPY };
    assert(sdl3vk_pick_hdr10_pair(5, formats, both, all) == 3);
    assert(sdl3vk_pick_hdr10_pair(3, formats, both, all) == 1);   /* a list read in part */
    assert(sdl3vk_pick_hdr10_pair(5, formats, both, no_copy) == 1);
    assert(sdl3vk_pick_hdr10_pair(5, formats, red_high, all) == 1);
    assert(sdl3vk_pick_hdr10_pair(5, formats, sdr, all) == -1);
    assert(sdl3vk_pick_hdr10_pair(5, formats, wrong_format, all) == -1);
    assert(sdl3vk_pick_hdr10_pair(0, formats, both, all) == -1);
    assert(sdl3vk_pick_hdr10_pair(5, NULL, both, all) == -1);
    assert(sdl3vk_parse_hdr(NULL) == 0 && sdl3vk_parse_hdr("") == 0 && sdl3vk_parse_hdr("off") == 0);
    assert(sdl3vk_parse_hdr("200") == 200 && sdl3vk_parse_hdr("80") == 80 && sdl3vk_parse_hdr("500") == 500);
    static const char *const bad[] = { "79", "501", "on", "200nits", "-200", " 200", "20000000200", "0" };
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) assert(sdl3vk_parse_hdr(bad[i]) == -1);
}

/* A FIFO display for the skip rule: frames made every `period` ms, one shown at each display
 * vblank, and each known to be shown `path` ms after that vblank (the compositor's own delay). The
 * display stops for `hitch` ms after a second, which leaves frames queued, and each frame is made up
 * to `jitter` ms early or late, the same way every run. Returns the mean delay
 * from making a frame to its vblank over the last `tail` frames, in ms; *skipped counts skips. */
static double drain_display_jitter(double period, double display, double path, double hitch, double jitter,
                                   bool drain, int frames, int tail, unsigned *skipped) {
    enum { DRAIN_FRAMES_MAX = 36000, QUEUE_MAX = 3 };   /* ten minutes; the images a FIFO swapchain can hold beside the one shown */
    static double shown_at[DRAIN_FRAMES_MAX];
    Sdl3VkQueueDrain d;
    memset(&d, 0, sizeof d);
    int made = 0;
    double last_vblank = 0.0, sum = 0.0;
    int summed = 0;
    *skipped = 0;
    assert(frames <= DRAIN_FRAMES_MAX);
    uint32_t random = 1u;
    for (int k = 0; k < frames; k++) {
        random = random * 1664525u + 1013904223u;
        const double now = 0.4 + (double)k * period +
                           jitter * ((double)(random >> 16) / 32767.5 - 1.0);
        unsigned waiting = 0, queued = 0;
        for (int i = made - 1; i >= 0 && shown_at[i] + path > now; i--) {
            waiting++;
            if (shown_at[i] > now) queued++;
        }
        if (drain && sdl3vk_queue_drain_step(&d, waiting)) { (*skipped)++; continue; }
        if (queued >= QUEUE_MAX) continue;   /* DISPLAY_BUSY, as without the part */
        double at = ceil(now / display) * display;
        if (at <= last_vblank + display / 2) at = last_vblank + display;
        if (hitch > 0.0 && at >= 1000.0 && at < 1000.0 + hitch) at = ceil((1000.0 + hitch) / display) * display;
        shown_at[made++] = last_vblank = at;
        if (k >= frames - tail) { sum += at - now; summed++; }
    }
    return summed ? sum / summed : 0.0;
}

static double drain_display(double period, double display, double path, double hitch, bool drain,
                            int frames, int tail, unsigned *skipped) {
    return drain_display_jitter(period, display, path, hitch, 0.0, drain, frames, tail, skipped);
}

/* A display a little faster than the game, asked some ms after its vblank (the review of #2299): the
 * two drift past each other, so the count goes up and down once a beat with nothing queued. Skipping
 * shortens nothing there, so for ten minutes at most three frames are skipped while that is learned,
 * whatever the path and the jitter. */
static void test_queue_drain_drift(void) {
    const double psp = 1000.0 / 59.94;
    static const double rates[] = { 59.97, 60.0, 60.05, 60.08, 60.2, 60.5, 61.0 };
    unsigned skipped = 0;
    for (size_t r = 0; r < sizeof rates / sizeof rates[0]; r++)
        for (int path = 0; path <= 30; path++)
            for (int jitter = 0; jitter <= 1; jitter++) {
                const double display = 1000.0 / rates[r];
                (void)drain_display_jitter(psp, display, path, 0.0, jitter, true, 36000, 600, &skipped);
                if (skipped > 3) {
                    fprintf(stderr, "low latency: %u frames skipped on a %.2f Hz display that keeps up, "
                                    "path %d ms, jitter %d ms (want 3 at most)\n", skipped, rates[r], path,
                            jitter);
                    abort();
                }
            }
    /* A queue a hitch left is still taken away through the same path and jitter. */
    for (int path = 0; path <= 30; path += 3) {
        const double held = drain_display_jitter(psp, psp, path, 60.0, 1.0, false, 7200, 600, &skipped);
        const double drained = drain_display_jitter(psp, psp, path, 60.0, 1.0, true, 7200, 600, &skipped);
        assert(held > drained + 0.9 * psp && drained < 1.2 * psp && skipped <= 3);
    }
}

static void test_queue_drain(void) {
    const double psp = 1000.0 / 59.94;
    unsigned skipped = 0;
    /* A display that keeps up: nothing is ever skipped. */
    (void)drain_display(psp, 1000.0 / 60.0, 0.0, 0.0, true, 3600, 600, &skipped);
    assert(skipped == 0);
    /* One hitch on a display at the game's own rate: without the part the two frames it left
     * queued are never made up; with it one skip takes each away, and none follows. */
    const double held = drain_display(psp, psp, 0.0, 60.0, false, 3600, 600, &skipped);
    assert(skipped == 0 && held > 2.0 * psp);
    const double drained = drain_display(psp, psp, 0.0, 60.0, true, 3600, 600, &skipped);
    assert(drained < psp && skipped == 2);
    /* A compositor that shows every frame two periods late is no queue: one try finds that out,
     * and the frames are left alone from then on. With a hitch as well, only the queue goes. */
    (void)drain_display(psp, psp, 2.0 * psp + 1.0, 0.0, true, 7200, 600, &skipped);
    assert(skipped == 1);
    const double both = drain_display(psp, psp, 2.0 * psp + 1.0, 60.0, true, 3600, 600, &skipped);
    assert(both < psp && skipped == 3);
    /* A display a hair slower than the game fills up by itself, and is drained again. */
    const double near = drain_display(psp, 1000.0 / 59.93, 0.0, 60.0, false, 7200, 1200, &skipped);
    const double near_drained = drain_display(psp, 1000.0 / 59.93, 0.0, 60.0, true, 7200, 1200, &skipped);
    assert(near > 2.0 * psp && near_drained < psp && skipped <= 5);
    /* At 59 Hz or 50 Hz the queue fills as fast as it is drained: nothing is gained, nothing is
     * made worse, and the skips stay few. */
    for (int hz = 50; hz <= 59; hz += 9) {
        const double slow = drain_display(psp, 1000.0 / hz, 0.0, 0.0, false, 7200, 3600, &skipped);
        const double with = drain_display(psp, 1000.0 / hz, 0.0, 0.0, true, 7200, 3600, &skipped);
        assert(with <= slow + 0.01 && skipped <= 20);
    }
    /* A 30 FPS game on the same display never queues. */
    (void)drain_display(2.0 * psp, psp, 0.0, 60.0, true, 3600, 600, &skipped);
    assert(skipped == 0);
}

int main(void) {
    sr_perf_init();
    test_missing_device_features();
    test_latency_path();
    test_queue_drain();
    test_queue_drain_drift();
    test_hdr_pick();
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
        /* Whether a surface has the window's size (#6222): not while it still has the size of the
         * screen the window came from. */
        assert(sdl3vk_surface_has_window_size(all, 0x2, 1920, 1080, 1280, 960, 1, 1, 4096, 4096) == 0);
        assert(sdl3vk_surface_has_window_size(all, 0x1, 1280, 960, 1280, 960, 1, 1, 4096, 4096) == 1);
        assert(sdl3vk_surface_has_window_size(all, 0x1, 1280, 960, 1920, 1080, 1, 1, 4096, 4096) == 0);
        assert(sdl3vk_surface_has_window_size(all, 0x1, 1280, 961, 1280, 960, 1, 1, 4096, 4096) == 0);
        /* A turned display may report its size with width and height swapped, or not. */
        assert(sdl3vk_surface_has_window_size(all, 0x2, 1080, 1920, 1920, 1080, 1, 1, 4096, 4096) == 1);
        assert(sdl3vk_surface_has_window_size(all, 0x8, 1920, 1080, 1920, 1080, 1, 1, 4096, 4096) == 1);
        /* So may one whose turn the swapchain must take, for want of the identity transform. */
        assert(sdl3vk_surface_has_window_size(0x2, 0x2, 1080, 1920, 1920, 1080, 1, 1, 4096, 4096) == 1);
        assert(sdl3vk_surface_has_window_size(0x2, 0x2, 1080, 1920, 1280, 960, 1, 1, 4096, 4096) == 0);
        /* An upright surface with the two swapped is a window about to turn, not one of its size. */
        assert(sdl3vk_surface_has_window_size(all, 0x1, 1080, 1920, 1920, 1080, 1, 1, 4096, 4096) == 0);
        /* Both sizes are clamped to the surface's limits, and a surface with no size of its own
         * takes the window's. */
        assert(sdl3vk_surface_has_window_size(all, 0x1, 5000, 1080, 5000, 1080, 1, 1, 4096, 4096) == 1);
        assert(sdl3vk_surface_has_window_size(all, 0x1, 4096, 1080, 5000, 1080, 1, 1, 4096, 4096) == 1);
        assert(sdl3vk_surface_has_window_size(all, 0x1, 0xFFFFFFFFu, 0xFFFFFFFFu, 1280, 720, 1, 1,
                                              4096, 4096) == 1);
        /* A look after the rebuild for a size change: it rebuilds only for a changed extent, and
         * the looks end when the swapchain is right or the time is over. */
        assert(sdl3vk_resize_look(0, 1, 0) == 0);
        assert(sdl3vk_resize_look(0, 0, 0) == SDL3VK_RESIZE_LOOK_AGAIN);
        assert(sdl3vk_resize_look(1, 0, 0) == (SDL3VK_RESIZE_REBUILD | SDL3VK_RESIZE_LOOK_AGAIN));
        assert(sdl3vk_resize_look(1, 1, 0) == (SDL3VK_RESIZE_REBUILD | SDL3VK_RESIZE_LOOK_AGAIN));
        assert(sdl3vk_resize_look(0, 0, SDL3VK_RESIZE_LOOK_NS - 1u) == SDL3VK_RESIZE_LOOK_AGAIN);
        assert(sdl3vk_resize_look(0, 0, SDL3VK_RESIZE_LOOK_NS) == 0);
        assert(sdl3vk_resize_look(1, 0, SDL3VK_RESIZE_LOOK_NS) == SDL3VK_RESIZE_REBUILD);
        assert(sdl3vk_resize_look(1, 1, UINT64_MAX) == SDL3VK_RESIZE_REBUILD);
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
     * RGBA8 UNORM (37), then the sRGB ones (#4545); zero formats, NULL lists and failed queries
     * are refused. */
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
        /* #4545: the half float the presenter cannot draw the HUD or pause menu into is never
         * taken; B8G8R8A8_SRGB is (it was entry 0 before). */
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, no_8bit_unorm) == 1);
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 2, no_bgra) == 0);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 0, two_bgra) == -1); /* zero count */
        assert(sdl3vk_pick_surface_format(RES_INCOMPLETE, 0, two_bgra) == -1);
        assert(sdl3vk_pick_surface_format(RES_SUCCESS, 2, NULL) == -1);
        assert(sdl3vk_pick_surface_format(RES_OUT_OF_HOST_MEMORY, 4, two_bgra) == -1);
    }
    /* The swapchain pair (issue #4545): only the four 8-bit formats the frame blit, the HUD and
     * pause-overlay copies and the UI pass draw into, with their channel order, in the sRGB
     * non-linear colour space, with BLIT_DST, TRANSFER_SRC/DST and COLOR_ATTACHMENT. UNORM before
     * sRGB, BGRA before RGBA; anything else (10-bit, float, single-channel, integer, unknown, a
     * wide-gamut or HDR colour space, missing features) is never taken, and with nothing usable
     * the pick is -2. Every entry is read. */
    {
        enum { F_R8 = 9, F_R8_SRGB = 15, F_RGBA8 = 37, F_RGBA8_UINT = 41, F_RGBA8_SRGB = 43,
               F_BGRA8 = 44, F_BGRA8_SRGB = 50, F_A8B8G8R8 = 51, F_A2R10 = 58, F_A2B10 = 64,
               F_RGBA16 = 91, F_RGBA16F = 97, F_422 = 1000156000 };
        enum { CS_SRGB = 0, CS_P3 = 1000104001, CS_EXT_LINEAR = 1000104002,
               CS_HDR10 = 1000104008 };
        const unsigned ALL = SDL3VK_SWAP_FORMAT_FEATURES;
        assert(ALL == (0x800u | 0x8000u | 0x4000u | 0x80u));
        int rgba = -1, srgb = -1;
        assert(sdl3vk_swap_format_order(F_BGRA8, &rgba, &srgb) == 1 && rgba == 0 && srgb == 0);
        assert(sdl3vk_swap_format_order(F_RGBA8, &rgba, &srgb) == 1 && rgba == 1 && srgb == 0);
        assert(sdl3vk_swap_format_order(F_BGRA8_SRGB, &rgba, &srgb) == 1 && rgba == 0 && srgb == 1);
        assert(sdl3vk_swap_format_order(F_RGBA8_SRGB, &rgba, &srgb) == 1 && rgba == 1 && srgb == 1);
        assert(sdl3vk_swap_format_order(F_BGRA8, NULL, NULL) == 1);
        static const int never[] = { 0, -1, F_R8, F_R8_SRGB, F_RGBA8_UINT, F_A8B8G8R8, F_A2R10,
                                     F_A2B10, F_RGBA16, F_RGBA16F, F_422, 84, 1000156001 };
        for (size_t i = 0; i < sizeof never / sizeof never[0]; i++) {
            rgba = srgb = -1;
            assert(sdl3vk_swap_format_order(never[i], &rgba, &srgb) == 0);
            assert(rgba == -1 && srgb == -1);
        }

        int cs[48];
        unsigned feat[48];
        for (int i = 0; i < 48; i++) { cs[i] = CS_SRGB; feat[i] = ALL; }
        /* Only sRGB formats: B8G8R8A8_SRGB, before R8G8B8A8_SRGB wherever it is listed. */
        static const int only_srgb[] = { F_BGRA8_SRGB, F_RGBA8_SRGB };
        static const int only_srgb_rgba_first[] = { F_RGBA8_SRGB, F_BGRA8_SRGB };
        assert(sdl3vk_pick_surface_pair(0, 2, only_srgb, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(0, 2, only_srgb_rgba_first, cs, feat) == 1);
        assert(sdl3vk_pick_surface_pair(0, 1, only_srgb_rgba_first, cs, feat) == 0);
        /* Only a 10-bit format, or only wide ones: nothing the presenter can draw into. */
        static const int only_10bit[] = { F_A2B10 };
        static const int only_wide[] = { F_A2B10, F_A2R10, F_RGBA16F, F_RGBA16 };
        assert(sdl3vk_pick_surface_pair(0, 1, only_10bit, cs, feat) == -2);
        assert(sdl3vk_pick_surface_pair(0, 4, only_wide, cs, feat) == -2);
        /* A 10-bit or float UNORM never wins over an sRGB format the overlay can be copied into
         * (the review's [50,64] and [50,97]). */
        static const int srgb_then_10bit[] = { F_BGRA8_SRGB, F_A2B10 };
        static const int srgb_then_float[] = { F_BGRA8_SRGB, F_RGBA16F };
        assert(sdl3vk_pick_surface_pair(0, 2, srgb_then_10bit, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(0, 2, srgb_then_float, cs, feat) == 0);
        /* BGRA before RGBA, UNORM before sRGB. */
        static const int rgba_then_bgra[] = { F_RGBA8, F_BGRA8 };
        static const int rgba_unorm_then_bgra_srgb[] = { F_BGRA8_SRGB, F_RGBA8 };
        assert(sdl3vk_pick_surface_pair(0, 2, rgba_then_bgra, cs, feat) == 1);
        assert(sdl3vk_pick_surface_pair(0, 2, rgba_unorm_then_bgra_srgb, cs, feat) == 1);
        /* Unknown, single-channel and integer formats listed first are passed over (the review's
         * [50,9], [50,15], [50,41], [97,84]). */
        static const int unknown_first[] = { F_422, F_R8, F_RGBA8_UINT, F_R8_SRGB, F_BGRA8_SRGB };
        static const int srgb_then_r8[] = { F_BGRA8_SRGB, F_R8 };
        static const int srgb_then_r8_srgb[] = { F_BGRA8_SRGB, F_R8_SRGB };
        static const int srgb_then_uint[] = { F_BGRA8_SRGB, F_RGBA8_UINT };
        static const int float_then_unknown[] = { F_RGBA16F, 84 };
        assert(sdl3vk_pick_surface_pair(0, 5, unknown_first, cs, feat) == 4);
        assert(sdl3vk_pick_surface_pair(0, 4, unknown_first, cs, feat) == -2);
        assert(sdl3vk_pick_surface_pair(0, 2, srgb_then_r8, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(0, 2, srgb_then_r8_srgb, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(0, 2, srgb_then_uint, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(0, 2, float_then_unknown, cs, feat) == -2);
        /* The colour-space half of the pair: the same format in a wide-gamut, linear or HDR
         * colour space is passed over for SRGB_NONLINEAR, even an sRGB format's. */
        static const int same_three[] = { F_BGRA8, F_BGRA8, F_BGRA8_SRGB };
        int wide_cs[3] = { CS_EXT_LINEAR, CS_HDR10, CS_SRGB };
        assert(sdl3vk_pick_surface_pair(0, 3, same_three, wide_cs, feat) == 2);
        int p3_then_srgb[3] = { CS_P3, CS_SRGB, CS_SRGB };
        assert(sdl3vk_pick_surface_pair(0, 3, same_three, p3_then_srgb, feat) == 1);
        int all_hdr[3] = { CS_HDR10, CS_HDR10, CS_P3 };
        assert(sdl3vk_pick_surface_pair(0, 3, same_three, all_hdr, feat) == -2);
        /* The features: each required bit missing passes the entry over; extra bits do not. */
        static const unsigned need[] = { 0x800u, 0x8000u, 0x4000u, 0x80u };
        static const int bgra_then_rgba[] = { F_BGRA8, F_RGBA8 };
        for (size_t k = 0; k < sizeof need / sizeof need[0]; k++) {
            unsigned lacking[2] = { ALL & ~need[k], ALL };
            assert(sdl3vk_pick_surface_pair(0, 2, bgra_then_rgba, cs, lacking) == 1);
            unsigned only_lacking[1] = { (ALL & ~need[k]) | 0x1u };
            assert(sdl3vk_pick_surface_pair(0, 1, bgra_then_rgba, cs, only_lacking) == -2);
        }
        unsigned extra[1] = { 0xFFFFFFFFu };
        assert(sdl3vk_pick_surface_pair(0, 1, bgra_then_rgba, cs, extra) == 0);
        /* Every entry is read: a usable entry past 32 is found. */
        int big[48];
        for (int i = 0; i < 48; i++) big[i] = F_A2B10;
        big[45] = F_BGRA8;
        assert(sdl3vk_pick_surface_pair(5, 48, big, cs, feat) == 45);
        /* Part of a longer list (VK_INCOMPLETE, 5): a usable UNORM pair in it is taken, BGRA
         * before RGBA, and before an sRGB pair listed first; the sRGB fallback and the refusal
         * are never decided from it (-3), since an unread entry may be a UNORM pair (the
         * review's [50] of [50,44] and [64] of [64,44]). The same lists whole (0) decide them. */
        static const int srgb_then_rgba[] = { F_BGRA8_SRGB, F_RGBA8, F_BGRA8 };
        assert(sdl3vk_pick_surface_pair(5, 2, srgb_then_rgba, cs, feat) == 1);
        assert(sdl3vk_pick_surface_pair(5, 3, srgb_then_rgba, cs, feat) == 2);
        assert(sdl3vk_pick_surface_pair(5, 2, srgb_then_float, cs, feat) == -3);
        assert(sdl3vk_pick_surface_pair(5, 2, only_srgb, cs, feat) == -3);
        assert(sdl3vk_pick_surface_pair(5, 1, only_10bit, cs, feat) == -3);
        assert(sdl3vk_pick_surface_pair(0, 1, only_10bit, cs, feat) == -2);
        assert(sdl3vk_pick_surface_pair(5, 3, same_three, all_hdr, feat) == -3);
        {
            /* A UNORM pair the presenter cannot use (a missing feature) is not a UNORM pick. */
            unsigned lacking_unorm[2] = { ALL & ~0x800u, ALL };
            static const int unorm_then_srgb[] = { F_BGRA8, F_BGRA8_SRGB };
            assert(sdl3vk_pick_surface_pair(5, 2, unorm_then_srgb, cs, lacking_unorm) == -3);
            assert(sdl3vk_pick_surface_pair(0, 2, unorm_then_srgb, cs, lacking_unorm) == 1);
        }
        /* The image usages the swapchain is made with: TRANSFER_DST and COLOR_ATTACHMENT. */
        assert(SDL3VK_SWAP_IMAGE_USAGE == (0x2u | 0x10u));
        /* Refusals. */
        assert(sdl3vk_pick_surface_pair(-1, 2, only_srgb, cs, feat) == -1);
        assert(sdl3vk_pick_surface_pair(0, 0, only_srgb, cs, feat) == -1);
        assert(sdl3vk_pick_surface_pair(0, 2, NULL, cs, feat) == -1);
        assert(sdl3vk_pick_surface_pair(0, 2, only_srgb, NULL, feat) == -1);
        assert(sdl3vk_pick_surface_pair(0, 2, only_srgb, cs, NULL) == -1);

        assert(strcmp(sdl3vk_surface_format_name(F_BGRA8), "B8G8R8A8_UNORM") == 0);
        assert(strcmp(sdl3vk_surface_format_name(F_422), "G8B8G8R8_422_UNORM") == 0);
        assert(sdl3vk_surface_format_name(84) == NULL);
        assert(strcmp(sdl3vk_surface_color_space_name(CS_HDR10), "HDR10_ST2084") == 0);
        assert(sdl3vk_surface_color_space_name(777) == NULL);

        /* The line: none for a UNORM pick or a failed query. */
        char line[2048];
        assert(sdl3vk_surface_format_line(rgba_then_bgra, cs, feat, 2, 1, 1, 0, line,
                                          sizeof(line)) == 0 && line[0] == '\0');
        assert(sdl3vk_surface_format_line(rgba_then_bgra, cs, feat, 2, 1, 0, 0, line,
                                          sizeof(line)) == 0 && line[0] == '\0');
        assert(sdl3vk_surface_format_line(only_srgb, cs, feat, 2, 1, -1, 0, line,
                                          sizeof(line)) == 0);
        assert(sdl3vk_surface_format_line(only_srgb, cs, feat, 2, 1, 2, 0, line,
                                          sizeof(line)) == 0);
        assert(sdl3vk_surface_format_line(NULL, cs, feat, 2, 1, 0, 0, line, sizeof(line)) == 0);
        /* An sRGB pick: what was taken, and every pair offered with why it was not. */
        static const int mixed[] = { F_A2B10, F_BGRA8_SRGB, F_BGRA8, F_RGBA8_SRGB };
        int mixed_cs[4] = { CS_SRGB, CS_SRGB, CS_HDR10, CS_SRGB };
        int n = sdl3vk_surface_format_line(mixed, mixed_cs, feat, 4, 1, 1, 0, line, sizeof(line));
        assert(n == (int)strlen(line));
        assert(strcmp(line, "sdl3vk: swapchain created with B8G8R8A8_SRGB/SRGB_NONLINEAR (entry 2): "
                            "no surface entry is a B8G8R8A8_UNORM or R8G8B8A8_UNORM the presenter "
                            "can draw into, so the game picture and the in-game UI drawn over it "
                            "(dialogs, notices) are sRGB-encoded twice and look too light; the "
                            "pause menu and the HUD look as drawn; the surface offers 4: "
                            "A2B10G10R10_UNORM_PACK32/"
                            "SRGB_NONLINEAR (format not drawable), B8G8R8A8_SRGB/SRGB_NONLINEAR "
                            "(taken), B8G8R8A8_UNORM/HDR10_ST2084 (colour space), "
                            "R8G8B8A8_SRGB/SRGB_NONLINEAR") == 0);
        n = sdl3vk_surface_format_line(only_srgb, cs, feat, 2, 1, 0, 1, line, sizeof(line));
        {
            const char *head = "sdl3vk: swapchain recreated with B8G8R8A8_SRGB/SRGB_NONLINEAR "
                               "(entry 1): ";
            assert(n == (int)strlen(line) && strncmp(line, head, strlen(head)) == 0);
            assert(strstr(line, "; the surface offers 2: B8G8R8A8_SRGB/SRGB_NONLINEAR (taken), "
                                "R8G8B8A8_SRGB/SRGB_NONLINEAR") != NULL);
        }
        /* No usable pair, from a list that grew while it was read. */
        static const int refused[] = { F_422, F_RGBA8, F_A2B10, 12345 };
        int refused_cs[4] = { CS_SRGB, CS_SRGB, CS_SRGB, 777 };
        unsigned refused_feat[4] = { 0, ALL & ~0x800u, 0, 0 };
        n = sdl3vk_surface_format_line(refused, refused_cs, refused_feat, 4, 0, -2, 1, line,
                                       sizeof(line));
        assert(n == (int)strlen(line));
        assert(strcmp(line, "sdl3vk: no swapchain: no surface entry read is a format the presenter "
                            "can draw the game, the pause menu and the HUD into (B8G8R8A8 or "
                            "R8G8B8A8, UNORM or SRGB, in SRGB_NONLINEAR, with blit, copy and "
                            "colour-attachment features); the first 4 entries of more the surface "
                            "offers: G8B8G8R8_422_UNORM/SRGB_NONLINEAR (format not drawable), "
                            "R8G8B8A8_UNORM/SRGB_NONLINEAR (missing features 0x800), "
                            "A2B10G10R10_UNORM_PACK32/SRGB_NONLINEAR (format not drawable), "
                            "VkFormat12345/VkColorSpaceKHR777 (format not drawable)") == 0);
        /* A list that kept growing and holds no UNORM pair in the part read: no pick from it. */
        static const int partial[] = { F_BGRA8_SRGB, F_A2B10 };
        assert(sdl3vk_pick_surface_pair(5, 2, partial, cs, feat) == -3);
        n = sdl3vk_surface_format_line(partial, cs, feat, 2, 0, -3, 1, line, sizeof(line));
        assert(n == (int)strlen(line));
        assert(strcmp(line, "sdl3vk: no swapchain: the surface's format list grew while it was "
                            "read, and no entry read is a B8G8R8A8_UNORM or R8G8B8A8_UNORM the "
                            "presenter can draw into; an sRGB fallback or a refusal is not decided "
                            "from part of the list; the first 2 entries of more the surface "
                            "offers: B8G8R8A8_SRGB/SRGB_NONLINEAR, A2B10G10R10_UNORM_PACK32/"
                            "SRGB_NONLINEAR (format not drawable)") == 0);
        /* The review's long list: 32 sRGB entries and a 10-bit one. The whole line is sized
         * and written; a short buffer gets a NUL-terminated prefix and the whole length. */
        int long_list[33];
        for (int i = 0; i < 32; i++) long_list[i] = F_BGRA8_SRGB;
        long_list[32] = F_A2B10;
        assert(sdl3vk_pick_surface_pair(0, 33, long_list, cs, feat) == 0);
        assert(sdl3vk_pick_surface_pair(5, 33, long_list, cs, feat) == -3);
        const int want = sdl3vk_surface_format_line(long_list, cs, feat, 33, 1, 0, 0, NULL, 0);
        assert(want > 1000 && want < (int)sizeof(line));
        n = sdl3vk_surface_format_line(long_list, cs, feat, 33, 1, 0, 0, line, sizeof(line));
        assert(n == want && (int)strlen(line) == want);
        assert(strstr(line, "; the surface offers 33: B8G8R8A8_SRGB/SRGB_NONLINEAR (taken), "
                            "B8G8R8A8_SRGB/SRGB_NONLINEAR, ") != NULL);
        const char *tail = ", A2B10G10R10_UNORM_PACK32/SRGB_NONLINEAR (format not drawable)";
        assert(strcmp(line + want - strlen(tail), tail) == 0);
        char tiny[16];
        n = sdl3vk_surface_format_line(long_list, cs, feat, 33, 1, 0, 0, tiny, sizeof(tiny));
        assert(n == want && strlen(tiny) == 15 && strncmp(tiny, line, 15) == 0);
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
     (p).prescale == (PRE) && (p).nearest == (NEAR) && (p).halvings == 0)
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
                        assert(p.halvings == 0 || (240 * k >= vw && 136 * k >= vh));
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
        /* A picture more than twice its place on both axes is halved until the last blit shrinks it
         * by 2 or less (#2580). Every row's count is worked by hand from the fit in the comment. */
        {
            static const struct { int sw, sh, dw, dh, w, h, halvings; } shrinks[] = {
                { 1920, 1088,  960,  544,  960,  544, 0 },  /* exactly 2x: the last blit halves it */
                { 1440,  816,  722,  409,  722,  409, 0 },  /* 1.99x */
                { 1440,  816,  719,  408,  719,  407, 1 },  /* 2.003x */
                { 3840, 2176, 1920, 1080, 1905, 1080, 1 },  /* 8x in a 1080p window, 2.02x */
                { 3840, 2176, 1280,  725, 1280,  725, 1 },  /* 3x */
                { 1920, 1088,  640,  363,  640,  362, 1 },  /* 3x */
                { 3840, 2176,  960,  544,  960,  544, 1 },  /* exactly 4x */
                { 3840, 2176,  900,  500,  882,  500, 2 },  /* 4.35x */
                { 3840, 2176,  240,  136,  240,  136, 3 },  /* exactly 16x */
                { 5056, 2176, 1264,  544, 1264,  544, 1 },  /* a Fill picture, exactly 4x */
                { 1440,  816,   30,   17,   30,   17, 4 },  /* 90x51 is left: 51 has no half */
            };
            for (size_t i = 0; i < sizeof shrinks / sizeof shrinks[0]; i++)
                for (int m = 0; m < 3; m++) {
                    p = sdl3vk_present_plan(modes[m], shrinks[i].sw, shrinks[i].sh, shrinks[i].dw,
                                            shrinks[i].dh, 8192);
                    assert(p.w == shrinks[i].w && p.h == shrinks[i].h);
                    assert(p.prescale == 1 && p.nearest == 0 && p.halvings == shrinks[i].halvings);
                }
        }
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
                        assert(memcmp(&p, &a, sizeof p) == 0);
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
