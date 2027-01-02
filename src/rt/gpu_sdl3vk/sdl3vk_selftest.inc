// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-11-01.
// See NOTICE.md for upstream lineage and modification provenance.

/*
 * sdl3vk's self-tests, kept out of sdl3vk.c so the renderer reads as the renderer.
 *
 * This is not a translation unit: sdl3vk.c includes it at the point where the code used to
 * sit, because the tests reach the renderer's file-local state (swapchain, frame ring, init
 * fault seams) directly. Build it only through sdl3vk.c. It holds the capture self-test
 * (issue #57), the input-profile and pause-input self-tests, the lifecycle self-test (#1377)
 * and the window-surface self-test (#360); the entry point is sdl3vk_capture_selftest(), run by
 * gpu_capture_selftest.c.
 */

#include "fsr1_pass.h"

/* ---- capture selftest (issue #57) ---------------------------------------------------- */

/* Scratch root for the files the capture selftest writes (see sdl3vk_capture_selftest). The
 * Makefile passes -DSR_SELFTEST_BUILD_ROOT=$(BUILD_ROOT); a bare compile keeps "build". */
#ifndef SR_SELFTEST_BUILD_ROOT
#define SR_SELFTEST_BUILD_ROOT "build"
#endif
#ifdef _WIN32
#define SDL3VK_TEST_CHDIR(path) _chdir(path)
#else
#define SDL3VK_TEST_CHDIR(path) chdir(path)
#endif

static int cap_test_pattern(int x, int y, int ch) {
    /* Deterministic per-channel pattern across the whole 8-bit range; every channel
     * varies on both axes, so row-pitch shears and channel-order mistakes change bytes. */
    switch (ch) {
    case 0: return (x * 7 + y * 3) & 0xff;
    case 1: return (x * 5 + y * 11) & 0xff;
    default: return (x * 13 + y * 17 + 41) & 0xff;
    }
}

/* Sets a variable that sdl3vk_init's getenv reads. On Windows that is the C runtime's copy:
 * _putenv_s updates it and the process environment, while SetEnvironmentVariableA alone changes
 * only the process environment, which getenv never sees again (#1377). */
static int cap_test_setenv(const char *name, const char *value) {
#ifdef _WIN32
    return _putenv_s(name, value) == 0;
#else
    return setenv(name, value, 1) == 0;
#endif
}

/* ---- the game window's mode (#4001): sdl3vk_apply_window_mode, the step sdl3vk_init takes once
 * the window exists, with SDL's fullscreen call recorded instead of made. A desktop host asks for
 * fullscreen only when Settings > Fullscreen (SR_FULLSCREEN) is set and not 0; an Android host
 * asks for it whatever the setting says, which SDL turns into immersive mode there. */
static int  s_wm_calls;
static bool s_wm_last;
static bool SDLCALL wm_record_fullscreen(SDL_Window *window, bool on) {
    (void)window;
    s_wm_calls++;
    s_wm_last = on;
    return true;
}

static void profile_test_setenv(const char *name, const char *value);

static int sdl3vk_window_mode_selftest(void) {
    static const struct { int android; const char *value; int want; } cases[] = {
        { 0, NULL, 0 }, { 0, "0", 0 }, { 0, "1", 1 }, { 0, "2", 1 },
        { 1, NULL, 1 }, { 1, "0", 1 }, { 1, "1", 1 },
    };
    const char *saved = getenv("SR_FULLSCREEN");
    char keep[64];
    snprintf(keep, sizeof keep, "%s", saved ? saved : "");
    SDL_Window *const saved_win = s_win;
    const int saved_host = s_host_android;
    int ok = 1;
    s_set_window_fullscreen = wm_record_fullscreen;
    s_win = NULL;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        profile_test_setenv("SR_FULLSCREEN", cases[i].value);
        s_host_android = cases[i].android;
        s_wm_calls = 0;
        s_wm_last = false;
        sdl3vk_apply_window_mode();
        const int asked = s_wm_calls == 1 && s_wm_last;
        if (asked != cases[i].want || s_wm_calls > 1) {
            fprintf(stderr, "window_mode_selftest: %s host, SR_FULLSCREEN=%s: %d fullscreen "
                            "call(s), want %s\n", cases[i].android ? "an Android" : "a desktop",
                    cases[i].value ? cases[i].value : "(unset)", s_wm_calls,
                    cases[i].want ? "one" : "none");
            ok = 0;
        }
    }
    s_set_window_fullscreen = SDL_SetWindowFullscreen;
    s_host_android = saved_host;
    s_win = saved_win;
    profile_test_setenv("SR_FULLSCREEN", keep);
    if (ok) printf("window_mode_selftest: OK\n");
    return ok;
}

/* ---- the display cutout (#4038): the insets Android reports for the game window reach the
 * window present's placement (sdl3vk_window_plan), with a stand-in for the Android reader. A
 * 1920x1080 phone with an 80-pixel camera hole at one short edge: a picture that fills the width
 * without it (Sharp, or a Fill picture) is fitted beside it instead; Integer's 1440x816 already
 * clears it and stays centred; no cutout places the picture exactly as before. Each case reads
 * the insets through the input poll, as the game does, and a window smaller than the image scales
 * them up to the image's pixels, rounding up so the strip still covers the cutout. The offscreen
 * video driver, so the cell needs no display. */
static Sdl3VkInsets s_cutout_test_value;
static Sdl3VkInsets cutout_test_read(void) { return s_cutout_test_value; }

static int cutout_test_text_area(int image_w, int image_h, SDL_Rect want) {
    const VkExtent2D saved_extent = s_swap_ext;
    const int saved_y0 = s_text_area_y0, saved_y1 = s_text_area_y1;
    s_swap_ext = (VkExtent2D){ (uint32_t)image_w, (uint32_t)image_h };
    sdl3vk_set_text_area_rows(224, PSP_H);
    set_text_input_area();
    SDL_Rect area = { 0 };
    const bool read = SDL_GetTextInputArea(s_win, &area, NULL);
    sdl3vk_set_text_area_rows(saved_y0, saved_y1);
    s_swap_ext = saved_extent;
    if (!read) {
        fprintf(stderr, "cutout_selftest: SDL_GetTextInputArea: %s\n", SDL_GetError());
        return 0;
    }
    if (area.x != want.x || area.y != want.y || area.w != want.w || area.h != want.h) {
        fprintf(stderr, "cutout_selftest: keyboard area for a %dx%d image: %d,%d %dx%d, "
                        "want %d,%d %dx%d in window points\n",
                image_w, image_h, area.x, area.y, area.w, area.h, want.x, want.y, want.w, want.h);
        return 0;
    }
    return 1;
}

static int sdl3vk_cutout_selftest(void) {
    static const struct {
        Sdl3VkInsets cutout;
        int mode, srcw, x, y, w, h;
    } cases[] = {
        { { 80, 0, 0, 0 }, SDL3VK_SCALING_SHARP, 480, 80, 19, 1840, 1042 },
        { { 0, 0, 80, 0 }, SDL3VK_SCALING_SHARP, 480, 0, 19, 1840, 1042 },
        { { 80, 0, 0, 0 }, SDL3VK_SCALING_BILINEAR, 632, 80, 144, 1840, 791 },
        { { 80, 0, 0, 0 }, SDL3VK_SCALING_INTEGER, 480, 240, 132, 1440, 816 },
        { { 0, 0, 0, 0 }, SDL3VK_SCALING_SHARP, 480, 7, 0, 1905, 1080 },
        { { 0, 0, 0, 0 }, SDL3VK_SCALING_BILINEAR, 632, 0, 127, 1920, 826 },
    };
    const char *driver = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    char saved_driver[64];
    (void)snprintf(saved_driver, sizeof saved_driver, "%s", driver ? driver : "");
    (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    const bool started = SDL_InitSubSystem(SDL_INIT_VIDEO);
    (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, saved_driver[0] ? saved_driver : NULL);
    if (!started) {
        fprintf(stderr, "cutout_selftest: SDL video unavailable: %s\n", SDL_GetError());
        return 0;
    }
    SDL_Window *const saved_win = s_win;
    Sdl3VkInsets (*const saved_read)(void) = s_read_cutout;
    const Sdl3VkInsets saved_cutout = s_cutout;
    const int saved_scaling = s_scaling;
    int ok = 1, quit = 0;
    s_win = NULL;   /* no window: the insets are already in the image's pixels */
    s_read_cutout = cutout_test_read;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        s_cutout_test_value = cases[i].cutout;
        poll_input(&quit);
        s_scaling = cases[i].mode;
        const Sdl3VkPresentPlan p = sdl3vk_window_plan(cases[i].srcw, 272, 1920, 1080);
        const Sdl3VkInsets c = cases[i].cutout;
        if (p.x != cases[i].x || p.y != cases[i].y || p.w != cases[i].w || p.h != cases[i].h ||
            p.x < c.left || p.x + p.w > 1920 - c.right) {
            fprintf(stderr, "cutout_selftest: %dx272 mode %d in 1920x1080 with cutout L%d R%d: "
                            "picture at %d,%d %dx%d, want %d,%d %dx%d\n",
                    cases[i].srcw, cases[i].mode, c.left, c.right, p.x, p.y, p.w, p.h,
                    cases[i].x, cases[i].y, cases[i].w, cases[i].h);
            ok = 0;
        }
    }
    /* A 1280x720 window whose image is 1920x1080: a 41-pixel strip is 61.5 of the image's
     * pixels, so 62; the other edges stay 0. */
    s_cutout_test_value = (Sdl3VkInsets){ 41, 0, 0, 0 };
    poll_input(&quit);
    SDL_Window *const win = SDL_CreateWindow("cutout_selftest", 1280, 720, 0);
    int ww = 0, wh = 0;
    if (!win || !SDL_GetWindowSizeInPixels(win, &ww, &wh) || ww != 1280 || wh != 720) {
        fprintf(stderr, "cutout_selftest: no 1280x720 offscreen window (%dx%d): %s\n", ww, wh,
                SDL_GetError());
        ok = 0;
    } else {
        s_win = win;
        const Sdl3VkInsets in = sdl3vk_present_inset(1920, 1080);
        const Sdl3VkInsets same = sdl3vk_present_inset(1280, 720);
        if (in.left != 62 || in.top != 0 || in.right != 0 || in.bottom != 0 || same.left != 41) {
            fprintf(stderr, "cutout_selftest: a 41-pixel strip of a 1280x720 window is %d,%d,%d,%d "
                            "in a 1920x1080 image (want 62,0,0,0) and %d in a 1280x720 one (want "
                            "41)\n", in.left, in.top, in.right, in.bottom, same.left);
            ok = 0;
        }
        s_scaling = SDL3VK_SCALING_SHARP;
        if (!cutout_test_text_area(1280, 720, (SDL_Rect){ 41, 587, 1239, 124 })) ok = 0;
        if (!cutout_test_text_area(1920, 1080, (SDL_Rect){ 41, 586, 1239, 125 })) ok = 0;
        /* Only the horizontal extent changes here. */
        if (!cutout_test_text_area(1920, 720, (SDL_Rect){ 216, 592, 848, 128 })) ok = 0;
#ifdef SR_VIDEOREC_SELFTEST
        /* Keep the 1280x720 drawable and report a 640x360 window to the text area setter.
         * The left edge at 62 image pixels maps to 20.66 points, rounded down to 20. */
        s_selftest_text_area_window_size = (SDL_Point){ 640, 360 };
        if (!cutout_test_text_area(1920, 1080, (SDL_Rect){ 20, 293, 620, 63 })) ok = 0;
        s_selftest_text_area_window_size = (SDL_Point){ 0, 0 };

        /* Only the in-window keyboard opens a system screen keyboard; a dialog takes typed keys
         * without one, before it and after it (#5513). */
        static const struct { int mode, active, shown; } claims[] = {
            { SDL3VK_TEXT_NONE, 0, 0 },   { SDL3VK_TEXT_DIALOG, 1, 0 }, { SDL3VK_TEXT_OSK, 1, 1 },
            { SDL3VK_TEXT_DIALOG, 1, 0 }, { SDL3VK_TEXT_NONE, 0, 0 },   { SDL3VK_TEXT_OSK, 1, 1 },
            { SDL3VK_TEXT_NONE, 0, 0 },
        };
        for (size_t i = 0; i < sizeof(claims) / sizeof(claims[0]); i++) {
            sdl3vk_set_text_claim(claims[i].mode);
            const int active = SDL_TextInputActive(s_win);
            if (active != claims[i].active || s_selftest_screen_keyboard != claims[i].shown) {
                fprintf(stderr, "cutout_selftest: text claim step %u (mode %d): text input %d (want "
                                "%d), screen keyboard %d (want %d)\n", (unsigned)i, claims[i].mode,
                        active, claims[i].active, s_selftest_screen_keyboard, claims[i].shown);
                ok = 0;
            }
        }
#endif
    }
    if (win) SDL_DestroyWindow(win);
    s_scaling = saved_scaling;
    s_read_cutout = saved_read;
    s_cutout = saved_cutout;
    s_win = saved_win;
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (ok) printf("cutout_selftest: OK\n");
    return ok;
}

static void profile_test_setenv(const char *name, const char *value) {
#ifdef _WIN32
    if (value && value[0]) {
        _putenv_s(name, value);
    } else {
        _putenv_s(name, "");
    }
#else
    if (value && value[0]) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

/* A profile name that never exists in the scratch directory. NK_INPUT_PROFILE names it whenever a
 * cell wants the default bindings. nk_input_profile_resolve_path consults its fallbacks (the legacy
 * SR_ alias, then <config>/input_profile.json) only while NK_INPUT_PROFILE is empty, so a non-empty
 * name keeps a developer's own profile from reaching a cell. */
#define PROFILE_TEST_NONE "selftest_no_input_profile.json"

static void profile_test_use_defaults(void) {
    profile_test_setenv("NK_INPUT_PROFILE", PROFILE_TEST_NONE);
}

/* Rewrites the first `from` in a saved profile fixture to `to`: a refused value the serializer
 * never writes. 0 when the file cannot be read or written whole or `from` is not in it. */
static int profile_test_rewrite(const char *path, const char *from, const char *to) {
    static char buf[256 * 1024];
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1u, f);
    const int whole = feof(f) && !ferror(f);
    fclose(f);
    if (!whole) return 0;
    buf[n] = '\0';
    char *at = strstr(buf, from);
    if (!at) return 0;
    f = fopen(path, "wb");
    if (!f) return 0;
    const size_t head = (size_t)(at - buf), tail = n - head - strlen(from);
    int ok = fwrite(buf, 1, head, f) == head && fputs(to, f) >= 0 &&
             fwrite(at + strlen(from), 1, tail, f) == tail;
    ok &= fclose(f) == 0;
    return ok;
}

static int cap_test_rmdir(const char *path) {
#ifdef _WIN32
    return _rmdir(path) == 0;
#else
    return rmdir(path) == 0;
#endif
}

/* Byte-exact P6 verification: exact header, exact payload, no trailing bytes. */
static int cap_test_verify_ppm(const char *path, int w, int h) {
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    char hdr[64];
    int ok = 0;
    {
        char expect[64];
        snprintf(expect, sizeof expect, "P6\n%d %d\n255\n", w, h);
        size_t hl = strlen(expect);
        size_t got = fread(hdr, 1, hl, f);
        hdr[got] = '\0';
        if (got != hl || memcmp(hdr, expect, hl) != 0) {
            fprintf(stderr, "verify: header mismatch (got %zu bytes)\n", got);
            for (size_t i = 0; i < got; i++)
                fprintf(stderr, "  hdr byte %02u: %02x\n", (unsigned)i, (unsigned char)hdr[i]);
            fclose(f);
            return 0;
        }
            size_t body = (size_t)w * (size_t)h * 3u;
            uint8_t *buf = (uint8_t *)malloc(body);
            if (buf) {
                size_t got = fread(buf, 1, body, f);
                int extra = fgetc(f);
                if (got == body && extra == EOF) {
                    ok = 1;
                    for (int y = 0; y < h && ok; y++)
                        for (int x = 0; x < w && ok; x++) {
                            const uint8_t *px = buf + ((size_t)y * (size_t)w + x) * 3u;
                            if (px[0] != (uint8_t)cap_test_pattern(x, y, 0) ||
                                px[1] != (uint8_t)cap_test_pattern(x, y, 1) ||
                                px[2] != (uint8_t)cap_test_pattern(x, y, 2)) {
                                fprintf(stderr, "verify: first mismatch at (%d,%d) got "
                                        "%02x%02x%02x want %02x%02x%02x\n",
                                        x, y, px[0], px[1], px[2],
                                        cap_test_pattern(x, y, 0), cap_test_pattern(x, y, 1),
                                        cap_test_pattern(x, y, 2));
                                ok = 0;
                            }
                        }
                } else {
                    fprintf(stderr, "verify: body got %zu want %zu, extra=%d\n",
                            got, body, extra);
                }
                free(buf);
            }
    }
    fclose(f);
    return ok;
}

static void cap_test_fill_cpu(uint32_t *px, int w, int h) {
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++)
            px[(size_t)y * (size_t)w + x] = 0xFF000000u |
                ((uint32_t)cap_test_pattern(x, y, 0) << 16) |
                ((uint32_t)cap_test_pattern(x, y, 1) << 8) |
                (uint32_t)cap_test_pattern(x, y, 2);
}

typedef struct CapTestImage {
    VkImage img;
    VkDeviceMemory mem;
    VkBuffer staging;
    VkDeviceMemory staging_mem;
    void *staging_map;
    int w, h;
} CapTestImage;

static void cap_test_image_destroy(CapTestImage *t) {
    if (t->staging_map) vkUnmapMemory(s_dev, t->staging_mem);
    if (t->staging)     vkDestroyBuffer(s_dev, t->staging, NULL);
    if (t->staging_mem) vkFreeMemory(s_dev, t->staging_mem, NULL);
    if (t->img)         vkDestroyImage(s_dev, t->img, NULL);
    if (t->mem)         vkFreeMemory(s_dev, t->mem, NULL);
    memset(t, 0, sizeof *t);
}

/* An R8G8B8A8 image in the exact shape ge_gpu.c presents: TRANSFER_DST|TRANSFER_SRC. */
static int cap_test_image_create(CapTestImage *t, int w, int h) {
    memset(t, 0, sizeof *t);
    t->w = w; t->h = h;
    VkImageCreateInfo imi = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imi.imageType = VK_IMAGE_TYPE_2D;
    imi.format = VK_FORMAT_R8G8B8A8_UNORM;
    imi.extent.width = (uint32_t)w; imi.extent.height = (uint32_t)h; imi.extent.depth = 1;
    imi.mipLevels = 1; imi.arrayLayers = 1; imi.samples = VK_SAMPLE_COUNT_1_BIT;
    imi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &imi, NULL, &t->img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(s_dev, t->img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, &t->mem) != VK_SUCCESS ||
        vkBindImageMemory(s_dev, t->img, t->mem, 0) != VK_SUCCESS) {
        cap_test_image_destroy(t);
        return 0;
    }
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = (VkDeviceSize)((size_t)w * (size_t)h * 4u);
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(s_dev, &bci, NULL, &t->staging) != VK_SUCCESS) {
        cap_test_image_destroy(t);
        return 0;
    }
    vkGetBufferMemoryRequirements(s_dev, t->staging, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX)
        mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, &t->staging_mem) != VK_SUCCESS ||
        vkBindBufferMemory(s_dev, t->staging, t->staging_mem, 0) != VK_SUCCESS ||
        vkMapMemory(s_dev, t->staging_mem, 0, VK_WHOLE_SIZE, 0, &t->staging_map) != VK_SUCCESS) {
        cap_test_image_destroy(t);
        return 0;
    }
    return 1;
}

static int cap_test_image_submit(CapTestImage *t);

/* Upload the pattern and leave the image TRANSFER_SRC_OPTIMAL, exactly the contract
 * sdl3vk_present_image(_ex) requires of GE targets. */
static int cap_test_image_upload(CapTestImage *t) {
    uint8_t *dst = (uint8_t *)t->staging_map;
    for (int y = 0; y < t->h; y++)
        for (int x = 0; x < t->w; x++) {
            uint8_t *px = dst + ((size_t)y * (size_t)t->w + x) * 4u;
            px[0] = (uint8_t)cap_test_pattern(x, y, 0);
            px[1] = (uint8_t)cap_test_pattern(x, y, 1);
            px[2] = (uint8_t)cap_test_pattern(x, y, 2);
            px[3] = 0xFF;
        }
    return cap_test_image_submit(t);
}

/* A dark frame for the picture probe: every colour byte 0 except the last pixel's first
 * colour byte, `last`, so the probe's brightest byte is `last` and only a scan of the whole
 * frame finds it. The ignored byte is 0xFF everywhere and never counts. */
static int cap_test_image_upload_dark(CapTestImage *t, uint8_t last) {
    uint8_t *dst = (uint8_t *)t->staging_map;
    size_t n = (size_t)t->w * (size_t)t->h;
    for (size_t i = 0; i < n; i++) {
        dst[i * 4u + 0u] = 0u;
        dst[i * 4u + 1u] = 0u;
        dst[i * 4u + 2u] = 0u;
        dst[i * 4u + 3u] = 0xFFu;
    }
    dst[(n - 1u) * 4u] = last;
    return cap_test_image_submit(t);
}

static int cap_test_image_submit(CapTestImage *t) {
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(s_cmd, &bi) != VK_SUCCESS) return 0;
    barrier(s_cmd, t->img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = (uint32_t)t->w; bic.imageExtent.height = (uint32_t)t->h;
    bic.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, t->staging, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    barrier(s_cmd, t->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (vkEndCommandBuffer(s_cmd) != VK_SUCCESS) return 0;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cmd;
    uint64_t perf_submit_started = sr_perf_now_ns();
    if (vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS) return 0;
    if (perf_submit_started) sr_perf_vulkan_submit(perf_submit_started);
    uint64_t perf_wait_started = sr_perf_now_ns();
    if (vkQueueWaitIdle(s_queue) != VK_SUCCESS) return 0;
    if (perf_wait_started) sr_perf_vulkan_wait(perf_wait_started, 0);
    return 1;
}

/* Its fixture names are relative: sdl3vk_capture_selftest runs this from the scratch working
 * directory beneath SR_SELFTEST_BUILD_ROOT, so the files never land in the checkout. */
int sdl3vk_input_profile_selftest(void) {
    int ok = 1;

    /* ---- 5(a) No profile: sampled PSP buttons and analog bytes equal old hard-coded mapping ---- */
    {
        static const struct {
            NkHostGamepadButton host_btn;
            uint32_t expected_bit;
        } kButtonTable[] = {
            { NK_HOST_BUTTON_SOUTH,          0x4000 }, /* CROSS */
            { NK_HOST_BUTTON_EAST,           0x2000 }, /* CIRCLE */
            { NK_HOST_BUTTON_WEST,           0x8000 }, /* SQUARE */
            { NK_HOST_BUTTON_NORTH,          0x1000 }, /* TRIANGLE */
            { NK_HOST_BUTTON_START,          0x0008 }, /* START */
            { NK_HOST_BUTTON_BACK,           0x0001 }, /* SELECT */
            { NK_HOST_BUTTON_LEFT_SHOULDER,  0x0100 }, /* LTRIGGER */
            { NK_HOST_BUTTON_RIGHT_SHOULDER, 0x0200 }, /* RTRIGGER */
            { NK_HOST_BUTTON_DPAD_UP,        0x0010 }, /* UP */
            { NK_HOST_BUTTON_DPAD_DOWN,      0x0040 }, /* DOWN */
            { NK_HOST_BUTTON_DPAD_LEFT,      0x0080 }, /* LEFT */
            { NK_HOST_BUTTON_DPAD_RIGHT,     0x0020 }, /* RIGHT */
        };

        for (size_t i = 0; i < sizeof(kButtonTable) / sizeof(kButtonTable[0]); i++) {
            bool btns[NK_HOST_BUTTON_COUNT] = {false};
            int16_t axes[NK_HOST_AXIS_COUNT] = {0};
            btns[kButtonTable[i].host_btn] = true;
            uint32_t out_b = 0;
            uint8_t out_lx = 0, out_ly = 0;
            sdl3vk_map_gamepad(NULL, btns, axes, &out_b, &out_lx, &out_ly);
            if (out_b != kButtonTable[i].expected_bit) {
                fprintf(stderr, "input_profile_selftest: button %d failed: got 0x%04x expected 0x%04x\n",
                        kButtonTable[i].host_btn, out_b, kButtonTable[i].expected_bit);
                ok = 0;
            }
            if (out_lx != 128 || out_ly != 128) {
                fprintf(stderr, "input_profile_selftest: neutral analog failed on button press\n");
                ok = 0;
            }
        }

        static const NkHostGamepadButton kUnmapped[] = {
            NK_HOST_BUTTON_GUIDE, NK_HOST_BUTTON_LEFT_STICK, NK_HOST_BUTTON_RIGHT_STICK,
            NK_HOST_BUTTON_MISC1, NK_HOST_BUTTON_RIGHT_PADDLE1, NK_HOST_BUTTON_LEFT_PADDLE1,
            NK_HOST_BUTTON_RIGHT_PADDLE2, NK_HOST_BUTTON_LEFT_PADDLE2, NK_HOST_BUTTON_TOUCHPAD
        };
        for (size_t i = 0; i < sizeof(kUnmapped) / sizeof(kUnmapped[0]); i++) {
            bool btns[NK_HOST_BUTTON_COUNT] = {false};
            int16_t axes[NK_HOST_AXIS_COUNT] = {0};
            btns[kUnmapped[i]] = true;
            uint32_t out_b = 0;
            sdl3vk_map_gamepad(NULL, btns, axes, &out_b, NULL, NULL);
            if (out_b != 0) {
                fprintf(stderr, "input_profile_selftest: unmapped button %d produced 0x%04x\n",
                        kUnmapped[i], out_b);
                ok = 0;
            }
        }

        int16_t trig_samples[] = {-32768, 0, 8191, 8192, 8193, 16384, 32767};
        for (size_t i = 0; i < sizeof(trig_samples) / sizeof(trig_samples[0]); i++) {
            bool btns[NK_HOST_BUTTON_COUNT] = {false};
            int16_t axes[NK_HOST_AXIS_COUNT] = {0};
            axes[NK_HOST_AXIS_LEFT_TRIGGER] = trig_samples[i];
            axes[NK_HOST_AXIS_RIGHT_TRIGGER] = trig_samples[i];
            uint32_t out_b = 0;
            sdl3vk_map_gamepad(NULL, btns, axes, &out_b, NULL, NULL);
            uint32_t expected = 0;
            if (trig_samples[i] > 8192) expected |= (0x0100 | 0x0200);
            if (out_b != expected) {
                fprintf(stderr, "input_profile_selftest: trigger sample %d failed: got 0x%04x expected 0x%04x\n",
                        trig_samples[i], out_b, expected);
                ok = 0;
            }
        }

        static const int16_t axis_samples[] = {
            -32768, -32767, -20000, -10000, -7850, -7849, -7848,
            -100, 0, 100, 7848, 7849, 7850, 10000, 20000, 32767
        };
        for (size_t i = 0; i < sizeof(axis_samples) / sizeof(axis_samples[0]); i++) {
            for (size_t j = 0; j < sizeof(axis_samples) / sizeof(axis_samples[0]); j++) {
                int ax = axis_samples[i];
                int ay = axis_samples[j];
                /* Outside the dead zone, symmetric rounding around 128 (nk_input_profile.h),
                   computed here in floating point: 128 +- round(|v| * 127 / 32767), and 0 for
                   -32768. */
                uint8_t old_lx = 128, old_ly = 128;
                if (ax < -7849 || ax > 7849) {
                    const int k = (int)((ax < 0 ? -ax : ax) * 127.0 / 32767.0 + 0.5);
                    old_lx = (uint8_t)(ax == -32768 ? 0 : ax < 0 ? 128 - k : 128 + k);
                }
                if (ay < -7849 || ay > 7849) {
                    const int k = (int)((ay < 0 ? -ay : ay) * 127.0 / 32767.0 + 0.5);
                    old_ly = (uint8_t)(ay == -32768 ? 0 : ay < 0 ? 128 - k : 128 + k);
                }

                bool btns[NK_HOST_BUTTON_COUNT] = {false};
                int16_t axes[NK_HOST_AXIS_COUNT] = {0};
                axes[NK_HOST_AXIS_LEFTX] = (int16_t)ax;
                axes[NK_HOST_AXIS_LEFTY] = (int16_t)ay;
                uint8_t map_lx = 0, map_ly = 0;
                sdl3vk_map_gamepad(NULL, btns, axes, NULL, &map_lx, &map_ly);
                if (map_lx != old_lx || map_ly != old_ly) {
                    fprintf(stderr, "input_profile_selftest: axis ax=%d ay=%d mismatch: got (%u,%u) expected (%u,%u)\n",
                            ax, ay, map_lx, map_ly, old_lx, old_ly);
                    ok = 0;
                }
            }
        }
    }

    /* ---- 5(b) Custom profile: remaps button, deadzone, inversion ---- */
    {
        NkInputProfile custom;
        nk_input_profile_init_default(&custom);
        custom.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_NORTH;
        custom.psp_buttons[NK_PSP_BTN_TRIANGLE].primary.index = NK_HOST_BUTTON_SOUTH;
        custom.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 15000;
        custom.axes[NK_PSP_AXIS_ANALOG_X].inverted = true;

        bool btns[NK_HOST_BUTTON_COUNT] = {false};
        int16_t axes[NK_HOST_AXIS_COUNT] = {0};
        btns[NK_HOST_BUTTON_SOUTH] = true;
        uint32_t out_b = 0;
        uint8_t out_lx = 0, out_ly = 0;
        sdl3vk_map_gamepad(&custom, btns, axes, &out_b, &out_lx, &out_ly);
        if (out_b != 0x1000) {
            fprintf(stderr, "input_profile_selftest: custom remap failed: got 0x%04x expected 0x1000\n", out_b);
            ok = 0;
        }

        axes[NK_HOST_AXIS_LEFTX] = 10000;
        sdl3vk_map_gamepad(&custom, btns, axes, NULL, &out_lx, &out_ly);
        if (out_lx != 128) {
            fprintf(stderr, "input_profile_selftest: custom deadzone failed: got %u expected 128\n", out_lx);
            ok = 0;
        }

        axes[NK_HOST_AXIS_LEFTX] = 20000;
        sdl3vk_map_gamepad(&custom, btns, axes, NULL, &out_lx, &out_ly);
        uint8_t expected_inv = nk_input_profile_transform_axis(20000, 15000, 0, true);
        if (out_lx != expected_inv || out_lx >= 128) {
            fprintf(stderr, "input_profile_selftest: custom inverted axis failed: got %u expected %u (< 128)\n",
                    out_lx, expected_inv);
            ok = 0;
        }
    }

    /* ---- 5(c) A refused profile falls back to defaults with its diagnostic; missing file fallback ----
     * Each fixture is a saved profile whose remap of cross shows when it is in force, and which
     * loads as saved; it is then rewritten to one value the loader refuses (the serializer
     * writes neither): a future schema_version, and an axis deadzone_inner below 0. */
    {
        const char *tmp_invalid = "selftest_invalid_profile.json";
        static const struct {
            const char *name, *key;
            int deadzone;
        } kRefused[] = {
            { "future schema_version", "schema_version", NK_INPUT_DEFAULT_DEADZONE_INNER },
            { "negative axis deadzone_inner", "deadzone_inner", 12345 },
        };
        for (size_t i = 0; i < sizeof(kRefused) / sizeof(kRefused[0]); i++) {
            NkInputProfile custom;
            nk_input_profile_init_default(&custom);
            custom.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_NORTH;
            custom.psp_buttons[NK_PSP_BTN_TRIANGLE].primary.index = NK_HOST_BUTTON_SOUTH;
            custom.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = (int16_t)kRefused[i].deadzone;
            char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
            if (nk_input_profile_save(&custom, tmp_invalid, diag, sizeof(diag)) != NK_OK) {
                fprintf(stderr, "input_profile_selftest: %s: could not write %s: %s\n",
                        kRefused[i].name, tmp_invalid, diag);
                ok = 0;
                continue;
            }
            profile_test_setenv("NK_INPUT_PROFILE", tmp_invalid);
            sdl3vk_reset_input_profile();
            sdl3vk_init_input_profile();
            const NkInputProfile *prof = sdl3vk_get_input_profile();
            if (prof->psp_buttons[NK_PSP_BTN_CROSS].primary.index != NK_HOST_BUTTON_NORTH ||
                prof->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner != kRefused[i].deadzone) {
                fprintf(stderr, "input_profile_selftest: %s: the fixture as saved is not the profile "
                                "in force\n", kRefused[i].name);
                ok = 0;
            }
            char from[64], to[64];
            if (i == 0) {
                snprintf(from, sizeof from, "\"schema_version\": %d,",
                         NK_INPUT_PROFILE_MOUSE_BUTTONS_SCHEMA_VERSION);
                snprintf(to, sizeof to, "\"schema_version\": 999,");
            } else {
                snprintf(from, sizeof from, "\"deadzone_inner\": %d,", kRefused[i].deadzone);
                snprintf(to, sizeof to, "\"deadzone_inner\": -100,");
            }
            if (!profile_test_rewrite(tmp_invalid, from, to)) {
                fprintf(stderr, "input_profile_selftest: %s: could not rewrite %s\n",
                        kRefused[i].name, tmp_invalid);
                ok = 0;
                remove(tmp_invalid);
                continue;
            }
            NkInputProfile loaded;
            const NkResult res = nk_input_profile_load(&loaded, tmp_invalid, diag, sizeof(diag));
            if (res == NK_OK || !strstr(diag, kRefused[i].key)) {
                fprintf(stderr, "input_profile_selftest: %s: load gave %d with diagnostic '%s' (want a "
                                "refusal naming %s)\n", kRefused[i].name, (int)res, diag,
                        kRefused[i].key);
                ok = 0;
            }
            sdl3vk_reset_input_profile();
            sdl3vk_init_input_profile();
            prof = sdl3vk_get_input_profile();
            if (prof->schema_version != NK_INPUT_PROFILE_SCHEMA_VERSION ||
                prof->psp_buttons[NK_PSP_BTN_CROSS].primary.index != NK_HOST_BUTTON_SOUTH ||
                prof->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner != NK_INPUT_DEFAULT_DEADZONE_INNER) {
                fprintf(stderr, "input_profile_selftest: %s: the refused profile did not fall back to "
                                "defaults\n", kRefused[i].name);
                ok = 0;
            }
            remove(tmp_invalid);
        }
        const NkInputProfile *prof;

        profile_test_setenv("NK_INPUT_PROFILE", "selftest_nonexistent_profile_12345.json");
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
        prof = sdl3vk_get_input_profile();
        if (!prof || prof->schema_version != NK_INPUT_PROFILE_SCHEMA_VERSION) {
            fprintf(stderr, "input_profile_selftest: missing profile file did not give defaults\n");
            ok = 0;
        }

        profile_test_use_defaults();
        sdl3vk_reset_input_profile();
    }

    /* ---- 5(d) SR_PADSCRIPT still wins ---- */
    {
        const char *tmp_custom = "selftest_custom_profile.json";
        NkInputProfile custom;
        nk_input_profile_init_default(&custom);
        custom.psp_buttons[NK_PSP_BTN_CROSS].primary.index = NK_HOST_BUTTON_NORTH;
        custom.psp_buttons[NK_PSP_BTN_TRIANGLE].primary.index = NK_HOST_BUTTON_SOUTH;
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
        if (nk_input_profile_save(&custom, tmp_custom, diag, sizeof(diag)) != NK_OK) {
            fprintf(stderr, "input_profile_selftest: SR_PADSCRIPT profile save failed: %s\n", diag);
            ok = 0;
        }

        /* Without SR_PADSCRIPT the profile is in force: cross reads Triangle. */
        profile_test_setenv("NK_INPUT_PROFILE", tmp_custom);
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
        const uint32_t south_profile = gamepad_button(SDL_GAMEPAD_BUTTON_SOUTH);
        if (south_profile != 0x1000) {
            fprintf(stderr, "input_profile_selftest: the remapping profile is not in force: south gave "
                            "0x%04x expected 0x1000\n", south_profile);
            ok = 0;
        }

        profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();

        uint32_t south_mapped = gamepad_button(SDL_GAMEPAD_BUTTON_SOUTH);
        if (south_mapped != 0x4000) {
            fprintf(stderr, "input_profile_selftest: SR_PADSCRIPT active did not prioritize defaults: got 0x%04x expected 0x4000\n",
                    south_mapped);
            ok = 0;
        }

        profile_test_setenv("SR_PADSCRIPT", NULL);
        profile_test_use_defaults();
        remove(tmp_custom);
        sdl3vk_reset_input_profile();
    }

    /* ---- 5(e) Keyboard keys come from the profile (#1299) ---- */
    {
        /* The default profile reproduces the map hard-coded before schema 3, key name and
         * SDL scancode alike. */
        static const struct {
            SDL_Scancode sc;
            const char *name;
            uint32_t expected_bit;
        } kKeyTable[] = {
            { SDL_SCANCODE_RETURN, "return", 0x0008 }, /* START */
            { SDL_SCANCODE_LSHIFT, "lshift", 0x0001 }, /* SELECT */
            { SDL_SCANCODE_RSHIFT, "rshift", 0x0001 }, /* SELECT */
            { SDL_SCANCODE_X,      "x",      0x4000 }, /* CROSS */
            { SDL_SCANCODE_Z,      "z",      0x2000 }, /* CIRCLE */
            { SDL_SCANCODE_A,      "a",      0x8000 }, /* SQUARE */
            { SDL_SCANCODE_S,      "s",      0x1000 }, /* TRIANGLE */
            { SDL_SCANCODE_Q,      "q",      0x0100 }, /* LTRIGGER */
            { SDL_SCANCODE_W,      "w",      0x0200 }, /* RTRIGGER */
            { SDL_SCANCODE_UP,     "up",     0x0010 },
            { SDL_SCANCODE_DOWN,   "down",   0x0040 },
            { SDL_SCANCODE_LEFT,   "left",   0x0080 },
            { SDL_SCANCODE_RIGHT,  "right",  0x0020 },
        };
        for (size_t i = 0; i < sizeof(kKeyTable) / sizeof(kKeyTable[0]); i++) {
            bool keys[SDL_SCANCODE_COUNT] = {false};
            keys[kKeyTable[i].sc] = true;
            uint32_t held = sdl3vk_map_keyboard(NULL, keys, SDL_SCANCODE_COUNT);
            uint32_t pressed = sdl3vk_map_key(NULL, (int)kKeyTable[i].sc);
            if (held != kKeyTable[i].expected_bit || pressed != kKeyTable[i].expected_bit) {
                fprintf(stderr, "input_profile_selftest: default key %s: held 0x%04x pressed 0x%04x "
                        "expected 0x%04x\n", kKeyTable[i].name, held, pressed,
                        kKeyTable[i].expected_bit);
                ok = 0;
            }
            if (nk_host_key_from_name(kKeyTable[i].name) != (int)kKeyTable[i].sc) {
                fprintf(stderr, "input_profile_selftest: key name '%s' is not SDL scancode %d\n",
                        kKeyTable[i].name, (int)kKeyTable[i].sc);
                ok = 0;
            }
        }
        {
            bool keys[SDL_SCANCODE_COUNT] = {false};
            keys[SDL_SCANCODE_C] = true;
            if (sdl3vk_map_keyboard(NULL, keys, SDL_SCANCODE_COUNT) != 0 ||
                sdl3vk_map_key(NULL, SDL_SCANCODE_C) != 0) {
                fprintf(stderr, "input_profile_selftest: unbound default key C produced a button\n");
                ok = 0;
            }
            /* A key past the host's reported state array reads as released. */
            keys[SDL_SCANCODE_X] = true;
            if (sdl3vk_map_keyboard(NULL, keys, SDL_SCANCODE_X) != 0) {
                fprintf(stderr, "input_profile_selftest: key beyond key_count read as held\n");
                ok = 0;
            }
        }

        /* A saved profile that moves CROSS from X to C: the runtime loads it and the
         * production key paths set CROSS for C and nothing for X. */
        const char *tmp_keys = "selftest_keyboard_profile.json";
        NkInputProfile custom;
        nk_input_profile_init_default(&custom);
        custom.psp_keys[NK_PSP_BTN_CROSS].primary = nk_host_key_from_name("c");
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
        if (nk_input_profile_save(&custom, tmp_keys, diag, sizeof(diag)) != NK_OK) {
            fprintf(stderr, "input_profile_selftest: keyboard profile save failed: %s\n", diag);
            ok = 0;
        }
        profile_test_setenv("NK_INPUT_PROFILE", tmp_keys);
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
        const NkInputProfile *prof = sdl3vk_get_input_profile();
        bool keys[SDL_SCANCODE_COUNT] = {false};
        keys[SDL_SCANCODE_C] = true;
        uint32_t held_c = sdl3vk_map_keyboard(prof, keys, SDL_SCANCODE_COUNT);
        keys[SDL_SCANCODE_C] = false;
        keys[SDL_SCANCODE_X] = true;
        uint32_t held_x = sdl3vk_map_keyboard(prof, keys, SDL_SCANCODE_COUNT);
        uint32_t pulse_c = keyboard_button(SDL_SCANCODE_C);
        uint32_t pulse_x = keyboard_button(SDL_SCANCODE_X);
        if (held_c != NK_PSP_BTN_CROSS_BIT || pulse_c != NK_PSP_BTN_CROSS_BIT ||
            held_x != 0 || pulse_x != 0) {
            fprintf(stderr, "input_profile_selftest: remapped key: C held 0x%04x pressed 0x%04x, "
                    "X held 0x%04x pressed 0x%04x; expected C -> 0x4000 and X -> 0\n",
                    held_c, pulse_c, held_x, pulse_x);
            ok = 0;
        }

        /* SR_PADSCRIPT keeps the default keys even with the remap on disk. */
        profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
        if (keyboard_button(SDL_SCANCODE_X) != NK_PSP_BTN_CROSS_BIT ||
            keyboard_button(SDL_SCANCODE_C) != 0) {
            fprintf(stderr, "input_profile_selftest: SR_PADSCRIPT active did not keep default keys\n");
            ok = 0;
        }

        profile_test_setenv("SR_PADSCRIPT", NULL);
        profile_test_use_defaults();
        remove(tmp_keys);
        sdl3vk_reset_input_profile();
    }

    return ok;
}

/* ---- pause input selftest (#1159); no Vulkan needed ------------------------------------
 * Drives the real event path (poll_input) with an SDL virtual gamepad and pushed key events:
 * Esc, F1 and Guide ask for the pause and never reach the game; while the overlay holds the
 * claim every event goes to it and the game reads a released pad; Android's Back is Esc, outside
 * the overlay and in it (#3220); a button held when the
 * claim ends is not a fresh press until it is let go (P8); a stick pushed when the claim ends
 * reads centred until it returns; and losing the open pad asks for the pause. */

typedef struct {
    int events;
    int south_downs;
    int guide_downs;
    int escapes;
} PauseTestSink;

static void pause_test_sink(const void *event, void *user) {
    const SDL_Event *ev = (const SDL_Event *)event;
    PauseTestSink *sink = (PauseTestSink *)user;
    sink->events++;
    if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && ev->gbutton.button == SDL_GAMEPAD_BUTTON_SOUTH)
        sink->south_downs++;
    if (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && ev->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)
        sink->guide_downs++;
    if (ev->type == SDL_EVENT_KEY_DOWN && ev->key.key == SDLK_ESCAPE)
        sink->escapes++;
}

static void pause_test_key(SDL_Keycode key, bool repeat) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = key;
    ev.key.down = true;
    ev.key.repeat = repeat;
    SDL_PushEvent(&ev);
}

/* Android's Back as SDL reports it: SDLK_AC_BACK, from SDL_SCANCODE_AC_BACK. */
static void pause_test_back(bool repeat) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_EVENT_KEY_DOWN;
    ev.key.key = SDLK_AC_BACK;
    ev.key.scancode = SDL_SCANCODE_AC_BACK;
    ev.key.down = true;
    ev.key.repeat = repeat;
    SDL_PushEvent(&ev);
}

/* SDL holds back a Guide release that comes within its minimum Guide press time (250 ms)
 * and drops a new Guide press until that release is out, so a test tap waits it out. */
static void pause_test_guide_release(SDL_Joystick *joy) {
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_GUIDE, false);
    SDL_Delay(300);
    int quit = 0;
    poll_input(&quit);
    sdl3vk_consume_button_pulses();
}

/* One host poll followed by one game sample, the order a VBLANK sees them in. */
/* The away periods sdl3vk_take_away_periods hands over; out may be NULL when only the count matters. */
static unsigned pause_test_take_periods(SrAwayPeriod *out, unsigned cap) {
    SrAwayPeriod scratch[16];
    if (!out) { out = scratch; cap = 16u; }
    return sdl3vk_take_away_periods(out, cap);
}

static uint32_t pause_test_sample(void) {
    int quit = 0;
    poll_input(&quit);
    uint32_t seen = sdl3vk_buttons();
    sdl3vk_consume_button_pulses();
    return seen;
}

/* The pause check's own pads: the pad filter opens only these while the check runs (#4322). */
static void pause_test_allow_pad(SDL_JoystickID id) {
    if (s_pad_filter_count < (int)(sizeof s_pad_filter_ids / sizeof s_pad_filter_ids[0]))
        s_pad_filter_ids[s_pad_filter_count++] = id;
}

/* A keyboard whose only key is Tab (the menu over a running game, #5853). */
static bool s_running_claim_test_tab;
static const bool *running_claim_test_keys(int *count) {
    static bool keys[SDL_SCANCODE_COUNT];
    keys[SDL_SCANCODE_TAB] = s_running_claim_test_tab;
    *count = SDL_SCANCODE_COUNT;
    return keys;
}

#define PAUSE_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "pause_input_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

/* #2576: a joystick SDL has no layout for is nothing to the game, and a controller once
 * gamecontrollerdb.txt has a line for it: its buttons, hat and axes reach the game as any other
 * pad's do. Without the file it stays nothing. */
static void pause_test_mapped_joystick(int *passed) {
    int ok = *passed;
    const char *path = "selftest_gamecontrollerdb.txt";
    char line[256], guid[33], diag[160] = "";
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_UNKNOWN;
    desc.vendor_id = 0x1234;
    desc.product_id = 0x5679;
    desc.naxes = 3;
    desc.nbuttons = 6;
    desc.nhats = 1;
    desc.name = "Nakagawa selftest unknown joystick";
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy = id ? SDL_OpenJoystick(id) : NULL;
    PAUSE_CHECK(joy != NULL, "no virtual joystick: %s", SDL_GetError());
    if (joy) {
        pause_test_allow_pad(id);
        (void)remove(path);
        PAUSE_CHECK(pad_mappings_load(path) == 0, "a missing gamecontrollerdb.txt loaded something");
        SDL_SetJoystickVirtualButton(joy, 3, true);
        PAUSE_CHECK(!(pause_test_sample() & NK_PSP_BTN_CROSS_BIT) && !s_pad && !SDL_IsGamepad(id),
                    "a joystick with no layout played");
        SDL_SetJoystickVirtualButton(joy, 3, false);
        SDL_GUIDToString(SDL_GetJoystickGUID(joy), guid, sizeof(guid));
        snprintf(line, sizeof(line), "%s,Selftest,a:b3,b:b0,dpup:h0.1,leftx:a1,lefty:a0~,"
                                     "lefttrigger:a2,platform:%s,", guid, SDL_GetPlatform());
        PAUSE_CHECK(nk_pad_mappings_save(path, line, diag, sizeof(diag)) == NK_OK, "no file: %s", diag);
        PAUSE_CHECK(pad_mappings_load(path) == 1, "its line was not taken");
        (void)remove(path);
        SDL_SetJoystickVirtualAxis(joy, 2, -32768);
        (void)pause_test_sample();
        PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id, "the joystick is no controller yet");
        SDL_SetJoystickVirtualButton(joy, 3, true);
        PAUSE_CHECK(pause_test_sample() & NK_PSP_BTN_CROSS_BIT, "its bottom button is not Cross");
        SDL_SetJoystickVirtualButton(joy, 3, false);
        SDL_SetJoystickVirtualHat(joy, 0, SDL_HAT_UP);
        SDL_SetJoystickVirtualAxis(joy, 1, 32767);
        SDL_SetJoystickVirtualAxis(joy, 0, -32768);
        const uint32_t moved = pause_test_sample();
        uint8_t lx = 0, ly = 0;
        sdl3vk_analog(&lx, &ly);
        PAUSE_CHECK((moved & NK_PSP_BTN_UP_BIT) && !(moved & (NK_PSP_BTN_CROSS_BIT | NK_PSP_BTN_LTRIGGER_BIT)),
                    "its hat, or a trigger at rest, reads as %#x", (unsigned)moved);
        PAUSE_CHECK(lx > 240 && ly > 240, "its stick reads %u, %u", (unsigned)lx, (unsigned)ly);
        SDL_SetJoystickVirtualAxis(joy, 2, 32767);
        PAUSE_CHECK(pause_test_sample() & NK_PSP_BTN_LTRIGGER_BIT, "its trigger is not L");
        SDL_CloseJoystick(joy);
    }
    if (id) SDL_DetachVirtualJoystick(id);
    (void)pause_test_sample();
    (void)sdl3vk_take_pause_request();
    PAUSE_CHECK(s_pad == NULL, "the unplugged joystick stayed open");
    *passed = ok;
}

/* Pause in background (#5865), with made-up focus events, a clock the test moves and a stand-in
 * for the focus SDL reports now. */
static uint64_t s_focus_test_now;
static bool s_focus_test_ours;
static uint64_t focus_test_clock(void) { return s_focus_test_now; }
static bool focus_test_ours(void) { return s_focus_test_ours; }

static void focus_test_push(Uint32 type) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    SDL_PushEvent(&ev);
}

/* One poll `ms` after the last one; returns the pause request it left. */
static int focus_test_poll(unsigned ms) {
    s_focus_test_now += ms * 1000000ull;
    (void)pause_test_sample();
    return sdl3vk_take_pause_request();
}

/* The window gets the focus and loses it, one poll each. */
static void focus_test_leave(void) {
    focus_test_push(SDL_EVENT_WINDOW_FOCUS_GAINED);
    (void)focus_test_poll(16);
    focus_test_push(SDL_EVENT_WINDOW_FOCUS_LOST);
    (void)focus_test_poll(16);
}

static void focus_test_setting(const char *value) {
    profile_test_setenv("SR_PAUSE_IN_BACKGROUND", value);
    focus_pause_apply_setting();
}

static int pause_focus_test(SDL_Joystick *joy, uint32_t cross) {
    enum { NONE = SDL3VK_PAUSE_REQUEST_NONE, LEFT = SDL3VK_PAUSE_REQUEST_FOCUS_LOST };
    const int hidden = s_window_hidden, android = s_host_android;
    const Uint32 lost = SDL_EVENT_WINDOW_FOCUS_LOST, gained = SDL_EVENT_WINDOW_FOCUS_GAINED;
    PauseTestSink sink = {0};
    int ok = 1;
    s_focus_clock_ns = focus_test_clock;
    s_focus_is_ours = focus_test_ours;
    s_focus_test_ours = false;
    s_window_hidden = 0;
    s_host_android = 0;

    /* Off: unset, empty and 0. A held click and the aim are let go either way. */
    const char *const off[] = {NULL, "", "0"};
    for (size_t i = 0; i < sizeof(off) / sizeof(off[0]); i++) {
        focus_test_setting(off[i]);
        focus_test_leave();
        PAUSE_CHECK(focus_test_poll(5000) == NONE, "the setting is off (%zu), yet a loss asked", i);
    }
    /* A hidden window and Android never ask. */
    s_window_hidden = 1;
    focus_test_setting("1");
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "a hidden window asked for the pause");
    s_window_hidden = 0;
    s_host_android = 1;
    focus_test_setting("1");
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "Android asked for the pause");
    s_host_android = 0;

    /* A window that never had the focus: its loss is not the player leaving. */
    focus_test_setting("1");
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "a game that never had the focus asked");
    focus_test_push(lost);
    PAUSE_CHECK(focus_test_poll(16) == NONE && focus_test_poll(5000) == NONE,
                "a loss without a focus before it asked");

    /* Longer than the moment: asked once, at the moment's end and not before. */
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(383) == NONE, "the pause was asked for before the moment was over");
    PAUSE_CHECK(focus_test_poll(17) == LEFT, "a loss that lasted did not ask for the pause");
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "one loss asked twice");
    focus_test_push(lost);
    PAUSE_CHECK(focus_test_poll(16) == NONE && focus_test_poll(5000) == NONE,
                "a second loss event of the same absence asked again");
    /* Back and away again: a new loss, a new request. */
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(400) == LEFT, "the second loss did not ask");

    /* Back within the moment, also when one late poll sees both. */
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(200) == NONE, "asked after half the moment");
    focus_test_push(gained);
    PAUSE_CHECK(focus_test_poll(250) == NONE && focus_test_poll(5000) == NONE, "a short loss asked");
    focus_test_push(lost);
    focus_test_push(gained);
    PAUSE_CHECK(focus_test_poll(5000) == NONE && focus_test_poll(5000) == NONE,
                "a loss and its return in one late poll asked");
    /* A dialog that blocked the thread: the return comes a little after the poll that saw the loss. */
    focus_test_push(lost);
    PAUSE_CHECK(focus_test_poll(60000) == NONE, "the wait began before the poll that saw the loss");
    focus_test_push(gained);
    PAUSE_CHECK(focus_test_poll(100) == NONE && focus_test_poll(5000) == NONE,
                "the return after a blocking dialog did not cancel the request");
    /* The focus is in a window of this process: nobody left. */
    focus_test_leave();
    s_focus_test_ours = true;
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "the game's own window counted as another one");
    s_focus_test_ours = false;

    /* A request not taken yet ends with the return; the player's own stays and wins. */
    focus_test_leave();
    s_focus_test_now += 400000000ull;
    (void)pause_test_sample();
    focus_test_push(gained);
    PAUSE_CHECK(focus_test_poll(16) == NONE, "a request outlived the return");
    focus_test_leave();
    pause_test_key(SDLK_F1, false);
    PAUSE_CHECK(focus_test_poll(400) == SDL3VK_PAUSE_REQUEST_USER, "the loss replaced the player's own request");
    focus_test_leave();
    pause_request_latch(SDL3VK_PAUSE_REQUEST_PAD_LOST);
    PAUSE_CHECK(focus_test_poll(400) == SDL3VK_PAUSE_REQUEST_PAD_LOST, "the loss replaced the lost controller's request");

    /* A refused request is asked again while the player is away, and not once they are back. */
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(400) == LEFT, "the loss before the retry did not ask");
    sdl3vk_retry_focus_pause();
    PAUSE_CHECK(focus_test_poll(200) == NONE && focus_test_poll(200) == LEFT, "the retry did not wait a moment and ask");
    focus_test_push(gained);
    (void)focus_test_poll(16);
    sdl3vk_retry_focus_pause();
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "a retry after the return asked");

    /* The menu is open: leaving asks for nothing, nor does resuming while still away. */
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    focus_test_push(lost);
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "leaving with the menu open asked");
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "resuming away from the window asked");
    /* The menu opens within the moment after the loss. */
    focus_test_leave();
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    PAUSE_CHECK(focus_test_poll(100) == NONE, "a menu opened after the loss was asked for again");
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "the loss before the menu asked after it");

    /* An accepted request is asked again as well, until the menu it opened ends that. */
    focus_test_leave();
    PAUSE_CHECK(focus_test_poll(400) == LEFT, "the loss before the menu did not ask");
    sdl3vk_retry_focus_pause();
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "an open menu was asked for again");
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(focus_test_poll(5000) == NONE, "the retry before the menu asked after it");

    /* What is held: a click is let go at the loss with the setting on and off, and a gamepad
     * button, which SDL still reports, stays the game's until the menu opens. */
    for (int on = 0; on < 2; on++) {
        focus_test_setting(on ? "1" : "0");
        focus_test_push(gained);
        (void)focus_test_poll(16);
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
        (void)focus_test_poll(16);
        s_mouse_held = 1u;
        focus_test_push(lost);
        (void)focus_test_poll(16);
        PAUSE_CHECK(s_mouse_held == 0 && (sdl3vk_buttons() & cross),
                    "a loss changed what is held (setting %d)", on);
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
        (void)focus_test_poll(16);
    }
    /* Back in the window: without the focus a mouse aims at nothing (mouse_aim_selftest). */
    focus_test_push(gained);
    (void)focus_test_poll(16);

    s_window_hidden = hidden;
    s_host_android = android;
    focus_test_setting(NULL);
    s_focus_clock_ns = focus_clock_ns_default;
    s_focus_is_ours = focus_is_ours_default;
    s_pause_request = NONE;
    (void)sdl3vk_take_pad_pulses();
    return ok;
}

int sdl3vk_pause_input_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "pause_input_selftest: SDL gamepad subsystem unavailable: %s\n", SDL_GetError());
        return 0;
    }
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.button_mask = (1u << (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)) - 1u;
    desc.name = "Nakagawa pause selftest pad";
    /* A real controller plugged into the PC is not the test's to read (#4322). Only the pads this
     * check attaches are opened for its duration: a pad opened before it started is closed, and
     * the pad filter refuses any other. The stand-in is a virtual pad that is not the
     * test's own, attached before the test's pad and connected for the whole check, as a
     * controller the player has plugged in would be. */
    SDL_VirtualJoystickDesc extra_desc = desc;
    extra_desc.name = "Nakagawa pause selftest stand-in for a real pad";
    SDL_JoystickID extra_id = SDL_AttachVirtualJoystick(&extra_desc);
    if (!extra_id) {
        fprintf(stderr, "pause_input_selftest: stand-in gamepad unavailable: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return 0;
    }
    if (s_pad) {
        const SDL_JoystickID previous_id = SDL_GetGamepadID(s_pad);
        pad_close_all();
        PAUSE_CHECK(previous_id && SDL_GetGamepadFromID(previous_id) == NULL,
                    "the pre-existing gamepad is still open");
    }
    /* Exercise the already-open stand-in even when a controller was open on entry. */
    s_pad = SDL_OpenGamepad(extra_id);
    if (!s_pad) {
        fprintf(stderr, "pause_input_selftest: could not open the stand-in gamepad: %s\n", SDL_GetError());
        SDL_DetachVirtualJoystick(extra_id);
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return 0;
    }
    PAUSE_CHECK(SDL_GetGamepadID(s_pad) == extra_id, "opened the wrong stand-in gamepad");
    SDL_CloseGamepad(s_pad);
    s_pad = NULL;
    PAUSE_CHECK(SDL_GetGamepadFromID(extra_id) == NULL, "the stand-in gamepad is still open");
    s_pad_filter_on = 1;
    s_pad_filter_count = 0;
    /* A remote can arrive before a controller (#4287). It remains usable until
     * the controller opens. Promotion is not a disconnect or a pause. */
    SDL_VirtualJoystickDesc remote = desc;
    remote.name = "Nakagawa virtual remote";
    remote.naxes = 0;
    remote.axis_mask = 0;
    SDL_JoystickID remote_id = SDL_AttachVirtualJoystick(&remote);
    if (remote_id) pause_test_allow_pad(remote_id);
    (void)pause_test_sample();
    PAUSE_CHECK(remote_id && s_pad && SDL_GetGamepadID(s_pad) == remote_id,
                "a remote alone should remain usable");
    (void)sdl3vk_take_pause_request();
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy = id ? SDL_OpenJoystick(id) : NULL;
    if (id) pause_test_allow_pad(id);
    if (!joy) {
        fprintf(stderr, "pause_input_selftest: virtual gamepad unavailable: %s\n", SDL_GetError());
        if (id) SDL_DetachVirtualJoystick(id);
        if (s_pad) { SDL_CloseGamepad(s_pad); s_pad = NULL; }
        if (remote_id) SDL_DetachVirtualJoystick(remote_id);
        SDL_DetachVirtualJoystick(extra_id);
        s_pad_filter_on = 0;
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return 0;
    }
    /* Physical button i is SDL_GamepadButton i under this mask. */
    const uint32_t cross = gamepad_button(SDL_GAMEPAD_BUTTON_SOUTH);
    const uint32_t circle = gamepad_button(SDL_GAMEPAD_BUTTON_EAST);
    PauseTestSink sink = {0};

    /* The controller's arrival is already queued. Behind it wait a press from the remote it
     * replaces (#4517), which must not reach the game, and a press from the controller,
     * which must. The press order is what the queue holds, with no wait in it. */
    SDL_Event queued;
    SDL_zero(queued);
    queued.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    queued.gbutton.down = true;
    queued.gbutton.which = remote_id;
    queued.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
    PAUSE_CHECK(remote_id && SDL_PushEvent(&queued), "could not queue the remote's press");
    queued.gbutton.which = id;
    queued.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    PAUSE_CHECK(SDL_PushEvent(&queued), "could not queue the controller's press");
    const uint32_t takeover_seen = pause_test_sample();
    PAUSE_CHECK(!(takeover_seen & circle), "a press queued from the replaced remote reached the game");
    PAUSE_CHECK(takeover_seen & cross, "a press queued from the controller that took over was lost");
    const uint32_t takeover_pad_pulses = sdl3vk_take_pad_pulses();
    PAUSE_CHECK(!(takeover_pad_pulses & circle) && (takeover_pad_pulses & cross),
                "the keyboard's pad pulses do not follow the controller that took over");
    PAUSE_CHECK(s_pad != NULL, "the virtual gamepad was not opened");
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id,
                "a controller did not take over from a remote");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "promoting a controller paused the game");
    PAUSE_CHECK(!remote_id || !SDL_GetGamepadFromID(remote_id), "the replaced remote stayed open");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    PAUSE_CHECK(pause_test_sample() & cross, "the promoted controller cannot play with the remote connected");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    PAUSE_CHECK(!(pause_test_sample() & cross), "the promoted controller did not release Cross");
    (void)sdl3vk_take_pad_pulses();
    /* The same takeover while the pause menu has the input (#4766): the menu gets the
     * controller's press and none of the remote's, Guide included, which would resume the game. */
    if (s_pad) SDL_CloseGamepad(s_pad);
    s_pad = remote_id ? SDL_OpenGamepad(remote_id) : NULL;
    PAUSE_CHECK(s_pad != NULL, "the remote could not be selected again");
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    SDL_zero(queued);
    queued.type = SDL_EVENT_GAMEPAD_ADDED;
    queued.gdevice.which = id;
    PAUSE_CHECK(SDL_PushEvent(&queued), "could not queue the controller's arrival");
    SDL_zero(queued);
    queued.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    queued.gbutton.down = true;
    queued.gbutton.which = remote_id;
    queued.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    PAUSE_CHECK(SDL_PushEvent(&queued), "could not queue the remote's press");
    queued.gbutton.button = SDL_GAMEPAD_BUTTON_GUIDE;
    PAUSE_CHECK(SDL_PushEvent(&queued), "could not queue the remote's Guide press");
    (void)pause_test_sample();
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id,
                "the controller did not take over from the remote under the menu");
    PAUSE_CHECK(sink.south_downs == 0 && sink.guide_downs == 0,
                "the menu took %d Cross and %d Guide presses queued from the replaced remote",
                sink.south_downs, sink.guide_downs);
    queued.gbutton.which = id;
    queued.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
    PAUSE_CHECK(SDL_PushEvent(&queued), "could not queue the controller's press under the menu");
    (void)pause_test_sample();
    PAUSE_CHECK(sink.south_downs == 1, "the menu saw %d of the controller's presses, expected 1",
                sink.south_downs);
    sdl3vk_set_input_claim(NULL, NULL);
    sink = (PauseTestSink){0};
    (void)sdl3vk_take_pause_request();
    (void)sdl3vk_take_pad_pulses();
    /* Repeat with both devices already present. The stand-in must still be ignored. */
    if (s_pad) { SDL_CloseGamepad(s_pad); s_pad = NULL; }
    pad_rescan(0);
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id, "startup did not prefer the controller");
    if (remote_id) SDL_DetachVirtualJoystick(remote_id);
    (void)pause_test_sample();
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id &&
                sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "unplugging the replaced remote disturbed the controller");
    PAUSE_CHECK(cross && circle && cross != circle, "default mapping lacks cross/circle");
    (void)sdl3vk_take_pause_request();
    (void)sdl3vk_take_pad_pulses();

    /* The game sees a press, and Guide is the pause button only. */
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    PAUSE_CHECK(pause_test_sample() & cross, "cross press not seen by the game");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    (void)pause_test_sample();
    (void)sdl3vk_take_pad_pulses();
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_GUIDE, true);
    PAUSE_CHECK(pause_test_sample() == 0, "Guide reached the game");
    PAUSE_CHECK(sdl3vk_take_pad_pulses() == 0, "Guide reached the keyboard's pad pulses");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER, "Guide did not ask for the pause");
    pause_test_guide_release(joy);

    /* The Controls page refuses Guide, but a profile saved before it did may bind it; Guide
     * is still the pause button and the binding never fires in game. */
    {
        const char *tmp_profile = "selftest_pause_guide_profile.json";
        NkInputProfile custom;
        nk_input_profile_init_default(&custom);
        custom.psp_buttons[NK_PSP_BTN_HOME].primary.type = NK_BINDING_HOST_BUTTON;
        custom.psp_buttons[NK_PSP_BTN_HOME].primary.index = NK_HOST_BUTTON_GUIDE;
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
        PAUSE_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
                    "profile save failed: %s", diag);
        profile_test_setenv("NK_INPUT_PROFILE", tmp_profile);
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
        const NkInputProfile *guide_prof = sdl3vk_get_input_profile();
        PAUSE_CHECK(guide_prof->psp_buttons[NK_PSP_BTN_HOME].primary.type == NK_BINDING_HOST_BUTTON &&
                    guide_prof->psp_buttons[NK_PSP_BTN_HOME].primary.index == NK_HOST_BUTTON_GUIDE,
                    "the Guide profile is not the one in force");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_GUIDE, true);
        (void)pause_test_sample();
        PAUSE_CHECK((pause_test_sample() & NK_PSP_BTN_HOME_BIT) == 0, "a Guide binding reached the game");
        PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER,
                    "Guide bound in the profile did not ask for the pause");
        pause_test_guide_release(joy);
        profile_test_use_defaults();
        remove(tmp_profile);
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
    }

    /* Esc and F1 ask; a held key's repeats do not ask again. */
    pause_test_key(SDLK_ESCAPE, false);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER, "Esc did not ask for the pause");
    PAUSE_CHECK(s_key_count == 0, "Esc reached the key queue");
    pause_test_key(SDLK_F1, false);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER, "F1 did not ask for the pause");
    pause_test_key(SDLK_ESCAPE, true);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE, "a key repeat asked again");

    /* Android's Back asks as Esc does (#3220), and neither the game nor the key queue sees it. */
    pause_test_back(false);
    PAUSE_CHECK(pause_test_sample() == 0, "Back reached the game");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER, "Back did not ask for the pause");
    PAUSE_CHECK(s_key_count == 0, "Back reached the key queue");
    pause_test_back(true);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE, "a Back repeat asked again");

    /* The overlay holds the claim: everything is its own. */
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    (void)pause_test_sample();        /* cross held before the pause opens */
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    PAUSE_CHECK(sdl3vk_input_claimed(), "the claim did not take");
    PAUSE_CHECK(sdl3vk_buttons() == 0, "a held button shows through the claim");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    (void)pause_test_sample();
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    PAUSE_CHECK(pause_test_sample() == 0, "a press reached the game through the claim");
    PAUSE_CHECK(sdl3vk_take_pad_pulses() == 0, "a press reached the pad pulses through the claim");
    PAUSE_CHECK(sink.south_downs == 1, "the overlay saw %d cross presses, expected 1", sink.south_downs);
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_GUIDE, true);
    pause_test_key(SDLK_ESCAPE, false);
    (void)pause_test_sample();
    pause_test_guide_release(joy);
    PAUSE_CHECK(sink.guide_downs == 1 && sink.escapes == 1, "the overlay saw Guide %d times and Esc %d times, expected 1 and 1", sink.guide_downs, sink.escapes);
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE, "a request latched under the claim");
    /* In the overlay Back is Esc too, so it goes back or resumes there. */
    pause_test_back(false);
    (void)pause_test_sample();
    PAUSE_CHECK(sink.escapes == 2, "the overlay saw Back as Esc %d times, expected 1", sink.escapes - 1);
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE, "Back latched a request under the claim");
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MAX);
    (void)pause_test_sample();
    uint8_t lx = 0, ly = 0;
    sdl3vk_analog(&lx, &ly);
    PAUSE_CHECK(lx == 128 && ly == 128, "the stick reached the game through the claim");

    /* P8: cross is still held as the overlay closes. */
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(!sdl3vk_input_claimed(), "the claim did not end");
    PAUSE_CHECK((sdl3vk_buttons() & cross) == 0, "the held cross shows at release");
    for (int i = 0; i < 3; i++)
        PAUSE_CHECK((pause_test_sample() & cross) == 0, "the held cross became a press (sample %d)", i);
    sdl3vk_analog(&lx, &ly);
    PAUSE_CHECK(lx == 128, "the pushed stick shows before it returns");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, true);
    PAUSE_CHECK(pause_test_sample() & circle, "a button pressed after the release is not seen");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, false);
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    PAUSE_CHECK((pause_test_sample() & (cross | circle)) == 0, "released buttons still show");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    PAUSE_CHECK(pause_test_sample() & cross, "cross pressed again after its release is not seen");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    (void)pause_test_sample();
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0);
    (void)pause_test_sample();
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MAX);
    (void)pause_test_sample();
    sdl3vk_analog(&lx, &ly);
    PAUSE_CHECK(lx > 128, "the stick pushed again after centring is not seen");
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0);
    (void)pause_test_sample();
    (void)sdl3vk_take_pad_pulses();

    /* The claim of a menu over a running game (#5853). A Square tap waiting for the game as
     * the menu opens is gone, not delivered as it closes; what is held then, and what is
     * pressed in the menu and still held at its end, stays hidden until it is let go; Tab in the
     * menu is not fast forward, and is again once the menu is closed. */
    const uint32_t square = gamepad_button(SDL_GAMEPAD_BUTTON_WEST);
    sink = (PauseTestSink){0};
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
    PAUSE_CHECK(pause_test_sample() & cross, "cross is not held before the running game's menu");
    s_button_pulse |= square;
    s_pad_pulse |= square;
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    sdl3vk_claim_over_running_game();
    PAUSE_CHECK(sdl3vk_buttons() == 0, "a held button shows through the running game's menu");
    s_running_claim_test_tab = true;
    s_key_state_fn = running_claim_test_keys;
    for (int i = 0; i < 3; i++) {
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, i != 1);
        PAUSE_CHECK(pause_test_sample() == 0 && sdl3vk_take_pad_pulses() == 0,
                    "the running game saw a button of the menu (sample %d)", i);
        PAUSE_CHECK(!ace_ff_requested(), "Tab held in the menu asked for fast forward");
    }
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(sdl3vk_buttons() == 0 && sdl3vk_take_pad_pulses() == 0,
                "a tap from before the menu reached the game as it closed");
    PAUSE_CHECK(pause_test_sample() == 0, "a button held in the menu became a press");
    PAUSE_CHECK(ace_ff_requested(), "Tab does nothing after the menu closed");
    s_running_claim_test_tab = false;
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, false);
    (void)pause_test_sample();
    s_key_state_fn = NULL;
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, true);
    PAUSE_CHECK(pause_test_sample() & circle, "circle pressed after the menu is not seen");
    SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, false);
    (void)pause_test_sample();
    (void)sdl3vk_take_pad_pulses();
    /* The next claim, a pause's, keeps the game's waiting press for it again. */
    s_button_pulse |= circle;
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    (void)pause_test_sample();
    sdl3vk_set_input_claim(NULL, NULL);
    PAUSE_CHECK(sdl3vk_buttons() == circle, "a pause dropped a press the game had not sampled");
    (void)pause_test_sample();
    (void)sdl3vk_take_pad_pulses();

    PAUSE_CHECK(pause_focus_test(joy, cross), "the focus cases failed");

    /* A second controller plays too (#4982). It is opened as it arrives, and the pad in use
     * stays the one that was. Its press reaches the game and makes it the pad in use, and the
     * game reads both pads at once: a button either holds, and the stick of the pad that pushes
     * it furthest, so the other pad's drift does not move it. */
    SDL_JoystickID id2 = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy2 = id2 ? SDL_OpenJoystick(id2) : NULL;
    if (id2) pause_test_allow_pad(id2);
    PAUSE_CHECK(joy2 != NULL, "a second virtual gamepad is unavailable: %s", SDL_GetError());
    (void)pause_test_sample();
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id, "a second pad arriving replaced the open one");
    PAUSE_CHECK(id2 && SDL_GetGamepadFromID(id2) != NULL, "a second controller was not opened as it arrived");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "a second controller arriving asked for the pause");
    if (joy2) {
        SDL_SetJoystickVirtualButton(joy2, SDL_GAMEPAD_BUTTON_SOUTH, true);
        PAUSE_CHECK(pause_test_sample() & cross, "the second controller's press did not reach the game");
        PAUSE_CHECK(sdl3vk_pad_in_use() == id2, "the controller pressed last is not the pad in use");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, true);
        const uint32_t both = pause_test_sample();
        PAUSE_CHECK((both & cross) && (both & circle), "the game does not read both controllers at once");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_EAST, false);
        SDL_SetJoystickVirtualButton(joy2, SDL_GAMEPAD_BUTTON_SOUTH, false);
        PAUSE_CHECK((pause_test_sample() & (cross | circle)) == 0, "released buttons of two controllers still show");
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 3000);
        SDL_SetJoystickVirtualAxis(joy2, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MIN);
        (void)pause_test_sample();
        sdl3vk_analog(&lx, &ly);
        PAUSE_CHECK(lx < 64, "one controller's pushed stick gave way to the other's drift (lx %u)", lx);
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0);
        SDL_SetJoystickVirtualAxis(joy2, SDL_GAMEPAD_AXIS_LEFTX, 0);
        (void)pause_test_sample();
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
        PAUSE_CHECK((pause_test_sample() & cross) && sdl3vk_pad_in_use() == id,
                    "the first controller's press did not make it the pad in use again");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
        /* The other way round, so the push wins whichever controller SDL lists last. */
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, SDL_JOYSTICK_AXIS_MIN);
        SDL_SetJoystickVirtualAxis(joy2, SDL_GAMEPAD_AXIS_LEFTX, 3000);
        (void)pause_test_sample();
        sdl3vk_analog(&lx, &ly);
        PAUSE_CHECK(lx < 64, "the first controller's pushed stick gave way to the second's drift (lx %u)", lx);
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0);
        SDL_SetJoystickVirtualAxis(joy2, SDL_GAMEPAD_AXIS_LEFTX, 0);
        (void)pause_test_sample();
        (void)sdl3vk_take_pad_pulses();
    }
    /* Unplugging a controller not in use closes it, with no pause and no change of pad. */
    SDL_JoystickID id3 = SDL_AttachVirtualJoystick(&desc);
    if (id3) pause_test_allow_pad(id3);
    (void)pause_test_sample();
    PAUSE_CHECK(id3 && SDL_GetGamepadFromID(id3) != NULL, "a third controller was not opened as it arrived");
    if (id3) SDL_DetachVirtualJoystick(id3);
    (void)pause_test_sample();
    PAUSE_CHECK(id3 && SDL_GetGamepadFromID(id3) == NULL, "the unplugged controller stayed open");
    PAUSE_CHECK(sdl3vk_pad_in_use() == id, "unplugging a controller not in use moved the use");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "unplugging a controller not in use asked for the pause");

    /* A stick pushed halfway makes its pad the pad in use, as a press does, so a controller
     * steered with and never pressed is the one whose loss pauses the game (#4982). A stick
     * short of halfway, as a resting pad's drift, does not. */
    SDL_JoystickID id4 = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy4 = id4 ? SDL_OpenJoystick(id4) : NULL;
    if (id4) pause_test_allow_pad(id4);
    (void)pause_test_sample();
    PAUSE_CHECK(joy4 != NULL && SDL_GetGamepadFromID(id4) != NULL,
                "a fourth controller was not opened as it arrived");
    if (joy4) {
        SDL_SetJoystickVirtualAxis(joy4, SDL_GAMEPAD_AXIS_LEFTY, NK_PAD_IN_USE_AXIS - 1);
        (void)pause_test_sample();
        PAUSE_CHECK(sdl3vk_pad_in_use() == id, "a stick short of halfway made its pad the pad in use");
        SDL_SetJoystickVirtualAxis(joy4, SDL_GAMEPAD_AXIS_LEFTY, -NK_PAD_IN_USE_AXIS);
        (void)pause_test_sample();
        PAUSE_CHECK(sdl3vk_pad_in_use() == id4, "the controller steered with is not the pad in use");
        SDL_CloseJoystick(joy4);
        SDL_DetachVirtualJoystick(id4);
        (void)pause_test_sample();
        PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_PAD_LOST,
                    "losing the controller steered with did not ask for the pause");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
        PAUSE_CHECK((pause_test_sample() & cross) && sdl3vk_pad_in_use() == id,
                    "the first controller's press after the loss did not make it the pad in use");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
        (void)pause_test_sample();
        (void)sdl3vk_take_pad_pulses();
    }

    /* Losing the pad in use asks for the pause, and a pad still connected takes over. */
    SDL_CloseJoystick(joy);
    SDL_DetachVirtualJoystick(id);
    (void)pause_test_sample();
    PAUSE_CHECK(s_pad && SDL_GetGamepadID(s_pad) == id2, "the pad still connected was not opened");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_PAD_LOST,
                "losing the pad in use, with another connected, did not ask for the pause");
    if (joy2) {
        SDL_SetJoystickVirtualButton(joy2, SDL_GAMEPAD_BUTTON_SOUTH, true);
        PAUSE_CHECK(pause_test_sample() & cross, "the pad that took over is not read");
        SDL_SetJoystickVirtualButton(joy2, SDL_GAMEPAD_BUTTON_SOUTH, false);
        (void)pause_test_sample();
        (void)sdl3vk_take_pad_pulses();
        SDL_CloseJoystick(joy2);
        SDL_DetachVirtualJoystick(id2);
        (void)pause_test_sample();
    }
    PAUSE_CHECK(s_pad == NULL, "the removed pad stayed open");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_PAD_LOST, "losing the pad did not ask for the pause");
    pause_test_mapped_joystick(&ok);

    /* Moving to the background pauses the guest and treats the window as minimized (#3444). */
    SDL_Event bg;
    memset(&bg, 0, sizeof(bg));
    bg.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
    SDL_PushEvent(&bg);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_BACKGROUND,
                "entering background did not ask for a pause");
    PAUSE_CHECK(sdl3vk_app_backgrounded(), "taking the request released the background hold");
    PAUSE_CHECK(sdl3vk_window_minimized() == 1,
                "backgrounded app did not report window minimized");
    sdl3vk_set_text_claim(1);
    pause_test_key(SDLK_F1, false);
    pause_test_back(false);
    bg.type = SDL_EVENT_DID_ENTER_BACKGROUND;
    SDL_PushEvent(&bg);
    (void)pause_test_sample();
    Sdl3VkKeyEvent key;
    PAUSE_CHECK(sdl3vk_take_key_events(&key, 1) == 0, "background Back cancelled text entry");
    sdl3vk_set_text_claim(0);
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "a second background event asked for a second pause");
    bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
    bg.common.timestamp = 0;   /* SDL_PushEvent wrote the first event's time into it */
    SDL_Delay(1);
    SDL_PushEvent(&bg);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_window_minimized() == 0,
                "returning to foreground left window minimized");
    PAUSE_CHECK(!sdl3vk_app_backgrounded(), "foreground left the background hold set");
    PAUSE_CHECK(pause_test_take_periods(NULL, 0) == 1,
                "a trip whose background showed between two polls was not reported once");

    /* #4515: both edges queued in one poll, on a system whose SDL queues them (Android's does not:
     * app_edges_selftest). The background state never shows, so the time away is reported, once. It runs
     * from the later of the background event and the end of the last poll to the foreground
     * event. */
    const uint64_t left_ns = SDL_GetTicksNS();
    bg.common.timestamp = left_ns;
    bg.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
    SDL_PushEvent(&bg);
    bg.type = SDL_EVENT_DID_ENTER_BACKGROUND;
    SDL_PushEvent(&bg);
    bg.common.timestamp = left_ns + 2000000000ull;
    bg.type = SDL_EVENT_WILL_ENTER_FOREGROUND;
    SDL_PushEvent(&bg);
    bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
    SDL_PushEvent(&bg);
    (void)pause_test_sample();
    SrAwayPeriod away_period;
    const unsigned away_count = pause_test_take_periods(&away_period, 1);
    const uint64_t away_ns = away_count == 1 ? away_period.end_ns - away_period.start_ns : 0u;
    PAUSE_CHECK(!sdl3vk_app_backgrounded() && away_count == 1 && away_ns > 1900000000ull &&
                away_ns <= 2000000000ull && away_period.end_ns == left_ns + 2000000000ull &&
                away_period.start_ns + 1000000000ull >= left_ns,
                "both edges in one poll reported %u period(s), %llu ns away (want one, about 2 s, "
                "ending at the foreground event)", away_count, (unsigned long long)away_ns);
    PAUSE_CHECK(pause_test_take_periods(NULL, 0) == 0, "the time away was reported twice");
    PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "a finished away period left a pause request");
    bg.common.timestamp = 0;

    /* #4515: both edges were queued and the app was already back before this poll began (the
     * game did not poll while away). Both event times are before the poll's start and after
     * the last poll's end, so the whole interval between them is the time away, not zero. */
    {
        const uint64_t left_before_poll_ns = SDL_GetTicksNS();
        bg.common.timestamp = left_before_poll_ns;
        bg.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
        SDL_PushEvent(&bg);
        bg.type = SDL_EVENT_DID_ENTER_BACKGROUND;
        SDL_PushEvent(&bg);
        bg.common.timestamp = left_before_poll_ns + 20000000ull;
        bg.type = SDL_EVENT_WILL_ENTER_FOREGROUND;
        SDL_PushEvent(&bg);
        bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
        SDL_PushEvent(&bg);
        /* Real time passes before the game polls again, as it does while the app is away. */
        SDL_Delay(60);
        (void)pause_test_sample();
        SrAwayPeriod late_period;
        const unsigned late_count = pause_test_take_periods(&late_period, 1);
        const uint64_t late_away_ns = late_count == 1 ? late_period.end_ns - late_period.start_ns : 0u;
        PAUSE_CHECK(!sdl3vk_app_backgrounded() && late_away_ns > 15000000ull &&
                    late_away_ns <= 20000000ull,
                    "both edges queued before the poll reported %llu ns away (want about 20 ms)",
                    (unsigned long long)late_away_ns);
        PAUSE_CHECK(late_count == 1 && late_period.start_ns == left_before_poll_ns &&
                    late_period.end_ns == left_before_poll_ns + 20000000ull,
                    "an away period queued wholly before the poll is its own two timestamps");
        PAUSE_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                    "a finished away period queued before the poll left a pause request");
        bg.common.timestamp = 0;
    }

    /* One poll receives alternating 1 ms away and 1 ms foreground intervals. */
    for (unsigned pairs = 16; pairs <= 17; pairs++) {
        const uint64_t base = SDL_GetTicksNS(), ms = 1000000ull;
        for (unsigned i = 0; i < pairs; i++) {
            bg.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
            bg.common.timestamp = base + (2u * i + 1u) * ms;
            PAUSE_CHECK(SDL_PushEvent(&bg), "could not queue background %u", i);
            bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
            bg.common.timestamp = base + (2u * i + 2u) * ms;
            PAUSE_CHECK(SDL_PushEvent(&bg), "could not queue foreground %u", i);
        }
        (void)pause_test_sample();
        SrAwayPeriod periods[17];
        const unsigned count = pause_test_take_periods(periods, pairs);
        uint64_t total = 0;
        for (unsigned i = 0; i < count && i < pairs; i++) {
            PAUSE_CHECK(periods[i].start_ns == base + (2u * i + 1u) * ms &&
                        periods[i].end_ns == base + (2u * i + 2u) * ms,
                        "pair %u of %u has wrong boundaries", i + 1u, pairs);
            total += periods[i].end_ns - periods[i].start_ns;
        }
        PAUSE_CHECK(count == pairs && total == pairs * ms && !sdl3vk_app_backgrounded(),
                    "%u pairs reported %u periods and %llu ns away", pairs, count,
                    (unsigned long long)total);
        PAUSE_CHECK(pause_test_take_periods(NULL, 0) == 0, "batch was reported twice");
        bg.common.timestamp = 0;
    }

    /* #5007: a read with room for fewer periods than are waiting keeps the rest, in order, for the
     * next read; a read with room for more writes only the periods it reports, and the entries
     * past them stay as they were. */
    {
        const uint64_t base = SDL_GetTicksNS(), ms = 1000000ull;
        for (unsigned i = 0; i < 3u; i++) {
            bg.type = SDL_EVENT_WILL_ENTER_BACKGROUND;
            bg.common.timestamp = base + (2u * i + 1u) * ms;
            PAUSE_CHECK(SDL_PushEvent(&bg), "could not queue background %u", i);
            bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
            bg.common.timestamp = base + (2u * i + 2u) * ms;
            PAUSE_CHECK(SDL_PushEvent(&bg), "could not queue foreground %u", i);
        }
        (void)pause_test_sample();
        SrAwayPeriod first[2], rest[4];
        for (unsigned i = 0; i < 4u; i++) rest[i] = (SrAwayPeriod){UINT64_MAX, UINT64_MAX};
        const unsigned took = pause_test_take_periods(first, 2u);
        const unsigned kept = pause_test_take_periods(rest, 4u);
        PAUSE_CHECK(took == 2u && first[0].start_ns == base + 1u * ms && first[0].end_ns == base + 2u * ms &&
                    first[1].start_ns == base + 3u * ms && first[1].end_ns == base + 4u * ms,
                    "a read with room for two of three periods took %u, or not the first two", took);
        PAUSE_CHECK(kept == 1u && rest[0].start_ns == base + 5u * ms && rest[0].end_ns == base + 6u * ms,
                    "the next read did not get the third period a short read left (%u)", kept);
        PAUSE_CHECK(rest[1].start_ns == UINT64_MAX && rest[1].end_ns == UINT64_MAX &&
                    rest[3].start_ns == UINT64_MAX && rest[3].end_ns == UINT64_MAX,
                    "a read with room for four wrote past the one period it reported");
        PAUSE_CHECK(pause_test_take_periods(NULL, 0) == 0, "a period was reported twice");
        bg.common.timestamp = 0;
    }

    /* Home under a menu has no request edge. Back while away must neither
     * resume it nor reach the game, even during the return transition. */
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    const int escapes = sink.escapes;
    bg.type = SDL_EVENT_DID_ENTER_BACKGROUND;
    SDL_PushEvent(&bg);
    bg.type = SDL_EVENT_WILL_ENTER_FOREGROUND;
    SDL_PushEvent(&bg);
    pause_test_back(false);
    (void)pause_test_sample();
    PAUSE_CHECK(sdl3vk_app_backgrounded() && sink.escapes == escapes &&
                sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                "background Back reached the menu or requested a pause");
    bg.type = SDL_EVENT_DID_ENTER_FOREGROUND;
    SDL_PushEvent(&bg);
    pause_test_back(false);
    (void)pause_test_sample();
    PAUSE_CHECK(!sdl3vk_app_backgrounded() && sdl3vk_input_claimed() && sink.escapes == escapes + 1,
                "the same menu did not get Back on return");
    sdl3vk_set_input_claim(NULL, NULL);

    if (s_pad) { SDL_CloseGamepad(s_pad); s_pad = NULL; }
    SDL_DetachVirtualJoystick(extra_id);
    s_pad_filter_on = 0;
    s_pad_filter_count = 0;
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    nk_input_gate_init(&s_gate);
    s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    s_app_background = 0;
    s_surface_lost = 0;
    s_surface_proven = 0;
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    s_pad_present = 0;
    if (ok) printf("pause_input_selftest: OK\n");
    return ok;
}
#undef PAUSE_CHECK

/* ---- mouse aiming selftest (#1791); no Vulkan needed -----------------------------------
 * Drives the real event path (poll_input) with pushed mouse events: with the profile's aim
 * off the nub never moves; with it on, movement since the last poll deflects the nub and a
 * still mouse returns it to centre; a focus loss or an overlay claim throws the movement
 * away, so nothing a mouse did before is applied after. */
#define AIM_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "mouse_aim_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static void aim_test_motion(float dx, float dy) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_EVENT_MOUSE_MOTION;
    ev.motion.xrel = dx;
    ev.motion.yrel = dy;
    SDL_PushEvent(&ev);
}

/* The clock and the pointer grab are the aim step's seams: the test sets the time between
 * polls and records what the window was asked to do. */
static uint64_t aim_test_now, aim_test_step;
static uint64_t aim_test_clock(void) { aim_test_now += aim_test_step; return aim_test_now; }
static int aim_test_grab_calls, aim_test_grab_last = -1;
static bool aim_test_grab_result = true;
static bool aim_test_grab(bool want) {
    aim_test_grab_calls++;
    aim_test_grab_last = want ? 1 : 0;
    return aim_test_grab_result;
}

static void aim_test_stick(uint8_t *lx, uint8_t *ly) {
    int quit = 0;
    poll_input(&quit);
    sdl3vk_analog(lx, ly);
}

/* One steady movement of 0.4 s to the right, `speed` counts a second (960 are a full push), from a
 * mouse with `rate` reports a second. The game reads at the start of every frame,
 * and again `second` ns later unless that is 0. Counts how often the direction begins (the nub
 * leaves the middle, or `button` goes down) and how long after the last report it is let go. */
typedef struct AimSteady { int begins; uint64_t release_ns; } AimSteady;
static AimSteady aim_test_steady(unsigned speed, unsigned rate, uint64_t frame, uint64_t second,
                                 uint32_t button) {
    const uint64_t start = aim_test_now + 1000000000ull, gap = 1000000000ull / rate;
    const uint64_t length = 400000000ull;
    AimSteady got = {0, UINT64_MAX};
    uint64_t report = start + 3000000ull, last_report = 0;
    bool held = false;
    aim_test_step = 0;
    aim_reset();
    for (int read = 0; read < 2000; read++) {
        const uint64_t at = start + (uint64_t)(second ? read / 2 : read) * frame +
                            (second && (read & 1) ? second : 0u);
        if (at > start + length + 200000000ull) break;
        for (; report <= at && report < start + length; report += gap) {
            aim_test_motion((float)speed / (float)rate, 0.0f);
            last_report = report;
        }
        aim_test_now = at;
        uint8_t lx, ly;
        const uint32_t buttons = pause_test_sample();
        sdl3vk_analog(&lx, &ly);
        const bool now = button ? (buttons & button) != 0u : lx > 128;
        if (now && !held) got.begins++;
        if (!now && held) got.release_ns = at - last_report;
        held = now;
    }
    if (held) got.release_ns = UINT64_MAX;
    aim_test_step = AIM_REFERENCE_POLL_NS;
    return got;
}

/* What a game can do with its reads: once or twice a frame at 60 and at 30 pictures a second, 120
 * pictures, fast forward, and a loop that reads every millisecond. The slower movement is just
 * over the press point, where uneven measurements would let go. In fast forward they are uneven
 * (one or two reports of the slowest mouse), so it is not asked for there. */
static int aim_test_steady_all(uint32_t button) {
    static const unsigned rates[] = {125u, 250u, 500u, 1000u};
    static const uint64_t reads[][2] = {
        {16666667ull, 0ull}, {16666667ull, 1500000ull}, {16666667ull, 2000000ull},
        {16666667ull, 3400000ull}, {33333333ull, 2000000ull}, {8333333ull, 0ull},
        {8333333ull, 2000000ull}, {3000000ull, 0ull}, {1000000ull, 0ull}};
    int ok = 1;
    for (size_t i = 0; i < sizeof reads / sizeof reads[0]; i++) {
        /* A stop is seen by the second measurement after it at the latest. */
        const uint64_t frame = reads[i][0];
        const uint64_t limit = 2u * (frame > AIM_REFERENCE_POLL_NS ? frame : AIM_REFERENCE_POLL_NS);
        for (size_t k = 0; k < 2u * (sizeof rates / sizeof rates[0]); k++) {
            const unsigned rate = rates[k / 2u], speed = (k & 1u) ? 500u : 800u;
            if (speed == 500u && frame < 8000000ull) continue;
            const AimSteady got = aim_test_steady(speed, rate, frame, reads[i][1], button);
            if (got.begins == 1 && got.release_ns <= limit) continue;
            fprintf(stderr, "mouse_aim_selftest: %s, %u counts/s in %u reports/s, a read every %.1f ms and again after "
                    "%.1f ms: one movement began %d times and ended after %.1f ms\n",
                    button ? "a button" : "the PSP stick", speed, rate, (double)frame / 1e6,
                    (double)reads[i][1] / 1e6, got.begins,
                    got.release_ns == UINT64_MAX ? -1.0 : (double)got.release_ns / 1e6);
            ok = 0;
        }
    }
    return ok;
}

static int sdl3vk_mouse_aim_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        fprintf(stderr, "mouse_aim_selftest: SDL events unavailable: %s\n", SDL_GetError());
        return 0;
    }
    const char *tmp_profile = "selftest_mouse_aim_profile.json";
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
    uint8_t lx, ly;
    int quit = 0;
    NkInputProfile custom;
    s_aim_clock_ns = aim_test_clock;
    s_aim_relative_mode = aim_test_grab;
    aim_test_now = 1000000000ull;
    aim_test_step = AIM_REFERENCE_POLL_NS;
    aim_test_grab_calls = 0;
    aim_test_grab_last = -1;
    aim_test_grab_result = true;

    /* Off (the default): a moving mouse leaves the nub at centre. */
    sdl3vk_reset_input_profile();
    nk_input_profile_init_default(&custom);
    AIM_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
              "profile save failed: %s", diag);
    profile_test_setenv("NK_INPUT_PROFILE", tmp_profile);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    poll_input(&quit);
    aim_test_motion(40.0f, 40.0f);
    aim_test_stick(&lx, &ly);
    AIM_CHECK(lx == 128 && ly == 128, "aim off: the mouse moved the nub to %u,%u", lx, ly);
    AIM_CHECK(aim_test_grab_calls == 0, "aim off: the pointer was grabbed (%d calls)", aim_test_grab_calls);

    /* On: 8 counts right and 16 up at 100% are half and full deflection. */
    custom.aim.mouse = true;
    AIM_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
              "profile save failed: %s", diag);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    poll_input(&quit);
    aim_test_motion(8.0f, -16.0f);
    aim_test_stick(&lx, &ly);
    AIM_CHECK(lx == 128 + 63 && ly == 128 - 127, "aim on: nub %u,%u, expected %d,%d", lx, ly,
              128 + 63, 128 - 127);
    /* A fraction of a count is kept for the next poll instead of being lost. */
    aim_test_motion(0.5f, 0.0f);
    aim_test_stick(&lx, &ly);
    AIM_CHECK(lx == 128, "aim on: half a count moved the nub to %u", lx);
    aim_test_motion(0.5f, 0.0f);
    aim_test_stick(&lx, &ly);
    AIM_CHECK(lx == 128 + 7, "aim on: two half counts gave %u, expected %d", lx, 128 + 7);

    /* A focus loss in the same poll throws the movement away. */
    {
        SDL_Event lost;
        SDL_zero(lost);
        lost.type = SDL_EVENT_WINDOW_FOCUS_LOST;
        aim_test_motion(16.0f, 16.0f);
        SDL_PushEvent(&lost);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "a focus loss left the nub at %u,%u", lx, ly);
        /* Until the focus is back the pointer is free, and a mouse that passes over the window
         * aims at nothing. */
        aim_test_motion(16.0f, 16.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "without the focus the mouse moved the nub to %u,%u", lx, ly);
        AIM_CHECK(aim_test_grab_last == 0 && !s_mouse_captured, "without the focus the pointer is kept");
        lost.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
        SDL_PushEvent(&lost);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(aim_test_grab_last == 1 && s_mouse_captured, "the pointer was not taken again");
    }

    /* While the overlay has the input the mouse is the overlay's, and nothing it did is
     * applied after the claim ends. */
    {
        PauseTestSink sink = {0};
        sdl3vk_set_input_claim(pause_test_sink, &sink);
        aim_test_motion(16.0f, 16.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "a claimed mouse moved the nub to %u,%u", lx, ly);
        AIM_CHECK(aim_test_grab_last == 0 && !s_mouse_captured,
                  "the overlay holds the input but the pointer is still grabbed");
        sdl3vk_set_input_claim(NULL, NULL);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "the claim's mouse movement reached the game (%u,%u)",
                  lx, ly);
        AIM_CHECK(aim_test_grab_last == 1 && s_mouse_captured,
                  "the pointer was not grabbed again once the game had the input");
    }

    /* The grab is asked for once, not every poll, and a request that could not be applied
     * (no window) is not remembered as done: it is asked again until it works. */
    {
        int calls = aim_test_grab_calls;
        aim_test_stick(&lx, &ly);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(aim_test_grab_calls == calls, "a held grab was asked for again (%d calls)",
                  aim_test_grab_calls - calls);
        PauseTestSink sink = {0};
        sdl3vk_set_input_claim(pause_test_sink, &sink);
        aim_test_stick(&lx, &ly);
        sdl3vk_set_input_claim(NULL, NULL);
        aim_test_grab_result = false;
        aim_test_grab_calls = 0;
        aim_test_stick(&lx, &ly);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(!s_mouse_captured && aim_test_grab_calls == 2,
                  "a failed grab was latched as done (captured=%d, %d calls)", s_mouse_captured,
                  aim_test_grab_calls);
        aim_test_grab_result = true;
        aim_test_stick(&lx, &ly);
        AIM_CHECK(s_mouse_captured, "the grab was not retried after it could succeed");
        /* The real call with no window (headless) does nothing and latches nothing. */
        s_aim_relative_mode = aim_relative_mode_default;
        s_mouse_captured = false;
        aim_test_stick(&lx, &ly);
        AIM_CHECK(!s_mouse_captured, "a run with no window latched a grab");
        s_aim_relative_mode = aim_test_grab;
        aim_test_stick(&lx, &ly);
    }

    /* The nub follows the hand's speed, not the frame rate: the same movement over twice the
     * time is half the deflection, a frame hitch is not a saturated nub, a poll that comes too
     * soon keeps the nub and leaves its counts for the next, and a stall throws its movement
     * away. */
    {
        aim_reset();
        aim_test_stick(&lx, &ly);                 /* first poll after a reset: one reference poll */
        aim_test_step = 2 * AIM_REFERENCE_POLL_NS;
        aim_test_motion(16.0f, 0.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 63, "30 fps: 16 counts gave %u, expected %d", lx, 128 + 63);
        aim_test_step = 6 * AIM_REFERENCE_POLL_NS;
        aim_test_motion(16.0f, 0.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 15, "a 100 ms hitch: 16 counts gave %u, expected %d", lx, 128 + 15);
        aim_test_step = 1000000ull;
        aim_test_motion(2.0f, 0.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 15, "1 ms poll: the nub went to %u, expected to stay at %d", lx, 128 + 15);
        aim_test_step = AIM_REFERENCE_POLL_NS - 1000000ull;
        aim_test_motion(6.0f, 0.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 63, "after it: 2 and 6 counts gave %u, expected %d", lx, 128 + 63);
        aim_test_step = AIM_STALL_NS + 1;
        aim_test_motion(40.0f, 40.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "a stall's movement reached the game (%u,%u)", lx, ly);
        aim_test_step = AIM_REFERENCE_POLL_NS;
    }

    /* One steady movement moves the PSP stick once, however often the game reads and however
     * seldom the mouse reports, and a mouse that stops lets it go in time (#1791). */
    ok = aim_test_steady_all(0u) && ok;
    aim_reset();

    /* SR_PADSCRIPT drives the pad by script: aiming is off and the pointer is not grabbed,
     * and it comes back when the script ends. */
    {
        aim_reset();
        profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
        aim_test_motion(16.0f, 16.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "SR_PADSCRIPT: the mouse moved the nub to %u,%u", lx, ly);
        AIM_CHECK(aim_test_grab_last == 0 && !s_mouse_captured,
                  "SR_PADSCRIPT: the pointer is still grabbed");
        profile_test_setenv("SR_PADSCRIPT", NULL);
        aim_test_stick(&lx, &ly);
        aim_test_motion(16.0f, 0.0f);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 127, "aim did not come back after SR_PADSCRIPT ended (%u)", lx);
    }

    /* Where fingers are touch controls (Android, #3444 stage 5), the mouse SDL also makes of a
     * finger is not the aim; on a desktop build a touchscreen still aims as it did. */
    {
        SDL_Event finger_mouse;
        SDL_zero(finger_mouse);
        finger_mouse.type = SDL_EVENT_MOUSE_MOTION;
        finger_mouse.motion.which = SDL_TOUCH_MOUSEID;
        finger_mouse.motion.xrel = 16.0f;
        s_touch_routed = 1;
        aim_reset();
        aim_test_stick(&lx, &ly);
        SDL_PushEvent(&finger_mouse);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 && ly == 128, "touch controls on: a finger's mouse motion moved the nub "
                  "to %u,%u", lx, ly);
        s_touch_routed = SDL3VK_TOUCH_ROUTED_DEFAULT;
#if !defined(__ANDROID__)
        SDL_PushEvent(&finger_mouse);
        aim_test_stick(&lx, &ly);
        AIM_CHECK(lx == 128 + 127, "a desktop build: a touchscreen's mouse motion gave %u, expected "
                  "%d", lx, 128 + 127);
#endif
    }

    /* One count is about 7 nub units at 100%, and no deadzone hides it. */
    aim_reset();
    aim_test_motion(1.0f, 0.0f);
    aim_test_stick(&lx, &ly);
    AIM_CHECK(lx == 128 + 7, "one count gave %u, expected %d", lx, 128 + 7);

    profile_test_use_defaults();
    remove(tmp_profile);
    sdl3vk_reset_input_profile();
    aim_reset();
    s_aim_clock_ns = aim_clock_ns_default;
    s_aim_relative_mode = aim_relative_mode_default;
    s_mouse_captured = false;
    nk_input_gate_init(&s_gate);
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    if (ok) printf("mouse_aim_selftest: OK\n");
    return ok;
}

/* ---- the second stick's buttons (#1791); no Vulkan needed -------------------------------
 * A virtual controller's right stick, and the mouse, press the profile's PSP buttons through
 * the real event path: what the game reads is the button, and the nub stays its own. */
#define STICK_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "second_stick_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static bool second_test_use(const NkInputProfile *profile, const char *path) {
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
    if (nk_input_profile_save(profile, path, diag, sizeof(diag)) != NK_OK) {
        fprintf(stderr, "second_stick_selftest: profile save failed: %s\n", diag);
        return false;
    }
    profile_test_setenv("NK_INPUT_PROFILE", path);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    return true;
}

static uint32_t second_test_push(SDL_Joystick *joy, int x, int y) {
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTX, (Sint16)x);
    SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTY, (Sint16)y);
    return pause_test_sample();
}

static void second_test_event(Uint32 type) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    SDL_PushEvent(&ev);
}

static int sdl3vk_second_stick_selftest(void) {
    static const int push[NK_PSP_STICK_DIR_COUNT][2] = {{0, -1}, {0, 1}, {-1, 0}, {1, 0}};
    static const NkPspButton target[NK_PSP_STICK_DIR_COUNT] = {
        NK_PSP_BTN_TRIANGLE, NK_PSP_BTN_CROSS, NK_PSP_BTN_LEFT, NK_PSP_BTN_RIGHT};
    static const int diagonals[4][2] = {{0, 2}, {0, 3}, {1, 2}, {1, 3}};
    const char *tmp_profile = "selftest_second_stick_profile.json";
    int ok = 1;
    uint32_t bit[NK_PSP_STICK_DIR_COUNT], all = 0u;
    uint8_t lx = 0, ly = 0;
    NkInputProfile custom;
    SDL_VirtualJoystickDesc desc;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "second_stick_selftest: SDL gamepad subsystem unavailable: %s\n", SDL_GetError());
        return 0;
    }
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.button_mask = (1u << (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)) - 1u;
    desc.name = "Nakagawa second stick selftest pad";
    if (s_pad) { SDL_CloseGamepad(s_pad); s_pad = NULL; }
    s_pad_filter_on = 1;
    s_pad_filter_count = 0;
    s_aim_clock_ns = aim_test_clock;
    s_aim_relative_mode = aim_test_grab;
    aim_test_step = AIM_REFERENCE_POLL_NS;
    aim_test_grab_calls = 0;
    aim_test_grab_result = true;
    SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy = id ? SDL_OpenJoystick(id) : NULL;
    STICK_CHECK(joy != NULL, "no virtual gamepad: %s", SDL_GetError());
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) all |= bit[d] = nk_psp_button_bitmask(target[d]);
    if (joy) {
        pause_test_allow_pad(id);
        /* Off (the default): a pushed second stick is nothing to the game. */
        nk_input_profile_init_default(&custom);
        ok = second_test_use(&custom, tmp_profile) && ok;
        (void)pause_test_sample();
        STICK_CHECK(second_test_push(joy, 32767, 32767) == 0u, "off: the second stick pressed a button");
        (void)second_test_push(joy, 0, 0);

        for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++)
            custom.second_stick.control[d] = (uint8_t)(target[d] + 1);
        ok = second_test_use(&custom, tmp_profile) && ok;
        (void)pause_test_sample();
        for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
            const uint32_t held = second_test_push(joy, push[d][0] * 32000, push[d][1] * 32000);
            sdl3vk_analog(&lx, &ly);
            STICK_CHECK(held == bit[d], "direction %d gave %#x, expected %#x", d, (unsigned)held, (unsigned)bit[d]);
            STICK_CHECK(lx == 128 && ly == 128, "direction %d moved the nub to %u,%u", d, lx, ly);
            STICK_CHECK(second_test_push(joy, 0, 0) == 0u, "direction %d stayed held", d);
        }
        for (int i = 0; i < 4; i++) {
            const int a = diagonals[i][0], b = diagonals[i][1];
            const uint32_t held = second_test_push(joy, push[b][0] * 23170, push[a][1] * 23170);
            STICK_CHECK(held == (bit[a] | bit[b]), "diagonal %d,%d gave %#x", a, b, (unsigned)held);
        }
        /* From one diagonal to the opposite side in one poll: nothing stays, nothing is lost. */
        STICK_CHECK(second_test_push(joy, -32000, 0) == bit[2], "a quick change kept or lost a button");
        (void)second_test_push(joy, 0, 0);

        /* A press shorter than the time between two reads of the game still reaches it. */
        {
            int quit = 0;
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTX, 32000);
            poll_input(&quit);
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHTX, 0);
            poll_input(&quit);
            STICK_CHECK(sdl3vk_buttons() == bit[3], "a short push was lost");
            sdl3vk_consume_button_pulses();
            STICK_CHECK(sdl3vk_buttons() == 0u, "a short push stayed held");
        }
        /* The controller's own d-pad wins over the opposite direction. */
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_DPAD_LEFT, true);
        STICK_CHECK(second_test_push(joy, 32000, 0) == NK_PSP_BTN_LEFT_BIT, "Left and Right are both down");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_DPAD_LEFT, false);
        STICK_CHECK(pause_test_sample() == bit[3], "the stick's Right did not come back after Left");
        (void)second_test_push(joy, 0, 0);

        /* The focus goes while a direction is held: let go at once, and no new press before the
         * stick was back in the middle. */
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "no press before the focus loss");
        second_test_event(SDL_EVENT_WINDOW_FOCUS_LOST);
        STICK_CHECK(pause_test_sample() == 0u, "the focus loss left a direction held");
        second_test_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
        STICK_CHECK(pause_test_sample() == 0u, "the held stick pressed again as the focus came back");
        (void)second_test_push(joy, 0, 0);
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "a new push after the focus loss is lost");

        /* The overlay takes the input with a direction held: hidden, and hidden until let go. */
        {
            PauseTestSink sink = {0};
            sdl3vk_set_input_claim(pause_test_sink, &sink);
            STICK_CHECK(pause_test_sample() == 0u, "a direction reached the game through the claim");
            sdl3vk_set_input_claim(NULL, NULL);
            STICK_CHECK(pause_test_sample() == 0u, "the held direction became a press after the claim");
            (void)second_test_push(joy, 0, 0);
            STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "a push after the claim is lost");
        }
        /* The on-screen keyboard has the pad to itself, and the stick that is still pushed as it
         * closes presses nothing until it was back in the middle. */
        STICK_CHECK(pause_test_sample() == bit[3], "no press before the keyboard opens");
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        STICK_CHECK((pause_test_sample() & all) == 0u, "a direction reached the game through the keyboard");
        sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
        for (int i = 0; i < 3; i++)
            STICK_CHECK((pause_test_sample() & all) == 0u, "the held stick pressed as the keyboard closed (%d)", i);
        (void)second_test_push(joy, 0, 0);
        /* A push is play with the controller (#5860): the touch pad hides, as at its buttons. */
        STICK_CHECK(s_touch_pad_controller, "the controller is not one the touch pad yields to");
        s_touch_pad_yields = 0;
        (void)pause_test_sample();
        STICK_CHECK(!s_touch_pad_yields, "a stick at rest hides the touch pad");
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "a push after the keyboard is lost");
        STICK_CHECK(s_touch_pad_yields, "a push of the second stick leaves the touch pad shown");
        (void)second_test_push(joy, 0, 0);
        /* So is a push on another open controller (#4982), at once, though it makes that one the
         * pad in use: its second stick presses, and either of its sticks hides the touch pad. */
        {
            const SDL_JoystickID other_id = SDL_AttachVirtualJoystick(&desc);
            SDL_Joystick *other = other_id ? SDL_OpenJoystick(other_id) : NULL;
            if (other_id) pause_test_allow_pad(other_id);
            s_touch_pad_yields = 0;
            (void)pause_test_sample();
            STICK_CHECK(other && sdl3vk_pad_in_use() == id && !s_touch_pad_yields,
                        "no second controller beside the first: %s", SDL_GetError());
            if (other) {
                STICK_CHECK(second_test_push(other, 32000, 0) == bit[3],
                            "the other controller's first push is lost");
                STICK_CHECK(sdl3vk_pad_in_use() == other_id && s_touch_pad_yields,
                            "the other controller's push is no use of it");
                (void)second_test_push(other, 0, 0);
                s_touch_pad_yields = 0;
                SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 32000);
                (void)pause_test_sample();
                STICK_CHECK(sdl3vk_pad_in_use() == id && s_touch_pad_yields,
                            "steering with the other controller leaves the touch pad shown");
                SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 0);
                (void)pause_test_sample();
                SDL_CloseJoystick(other);
            }
            if (other_id) SDL_DetachVirtualJoystick(other_id);
            (void)pause_test_sample();
            STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "the first controller's push is lost");
        }
        s_touch_pad_yields = 0;
        /* A script drives the pad alone. */
        profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
        STICK_CHECK((pause_test_sample() & all) == 0u, "SR_PADSCRIPT: the second stick pressed a button");
        profile_test_setenv("SR_PADSCRIPT", NULL);

        /* The controller is unplugged with a direction held, and another one comes that is already
         * pushed: nothing is held, and its first push counts once it was in the middle. */
        (void)second_test_push(joy, 0, 0);
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "no press before the unplugging");
        SDL_CloseJoystick(joy);
        SDL_DetachVirtualJoystick(id);
        STICK_CHECK(pause_test_sample() == 0u && !s_pad, "the unplugged controller left a direction held");
        (void)sdl3vk_take_pause_request();
        id = SDL_AttachVirtualJoystick(&desc);
        joy = id ? SDL_OpenJoystick(id) : NULL;
        if (id) pause_test_allow_pad(id);
        STICK_CHECK(joy != NULL, "no second virtual gamepad: %s", SDL_GetError());
    }
    if (joy) {
        STICK_CHECK(second_test_push(joy, 32000, 0) == 0u, "a controller that came pushed pressed a button");
        (void)second_test_push(joy, 0, 0);
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "the new controller's push is lost");
        (void)second_test_push(joy, 0, 0);

        /* The stick and the mouse ask for opposite ways of the D-pad: only one is down. */
        custom.aim.mouse = custom.aim.second_stick = true;
        ok = second_test_use(&custom, tmp_profile) && ok;
        aim_reset();
        (void)pause_test_sample();
        aim_test_motion(-16.0f, 0.0f);
        STICK_CHECK(second_test_push(joy, 32000, 0) == bit[3], "the mouse's Left is down beside the stick's Right");
        (void)second_test_push(joy, 0, 0);
        aim_test_motion(-16.0f, 0.0f);
        STICK_CHECK(pause_test_sample() == bit[2], "the mouse's Left did not come back after the stick");
        custom.aim.mouse = custom.aim.second_stick = false;

        /* The nub on the right stick: the left one is the second. */
        custom.axes[NK_PSP_AXIS_ANALOG_X].host_axis = NK_HOST_AXIS_RIGHTX;
        custom.axes[NK_PSP_AXIS_ANALOG_Y].host_axis = NK_HOST_AXIS_RIGHTY;
        ok = second_test_use(&custom, tmp_profile) && ok;
        STICK_CHECK(second_test_push(joy, 32000, 0) == 0u, "the nub's stick pressed a button");
        (void)second_test_push(joy, 0, 0);
        SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, 32000);
        STICK_CHECK(pause_test_sample() == bit[3], "the left stick is not the second one");
        SDL_CloseJoystick(joy);
    }
    if (id) SDL_DetachVirtualJoystick(id);
    (void)pause_test_sample();
    (void)sdl3vk_take_pause_request();

    /* The mouse presses the same buttons and leaves the nub alone; still, it lets go. */
    nk_input_profile_init_default(&custom);
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++)
        custom.second_stick.control[d] = (uint8_t)(target[d] + 1);
    custom.aim.mouse = true;
    custom.aim.second_stick = true;
    ok = second_test_use(&custom, tmp_profile) && ok;
    aim_reset();
    (void)pause_test_sample();
    for (int d = 0; d < NK_PSP_STICK_DIR_COUNT; d++) {
        aim_test_motion((float)push[d][0] * 16.0f, (float)push[d][1] * 16.0f);
        const uint32_t held = pause_test_sample();
        sdl3vk_analog(&lx, &ly);
        STICK_CHECK(held == bit[d], "the mouse's direction %d gave %#x", d, (unsigned)held);
        STICK_CHECK(lx == 128 && ly == 128, "the mouse moved the nub as well (%u,%u)", lx, ly);
        STICK_CHECK(pause_test_sample() == 0u, "a still mouse holds direction %d", d);
    }
    STICK_CHECK(s_mouse_captured, "the pointer is not the game's");
    second_test_event(SDL_EVENT_WINDOW_FOCUS_LOST);
    (void)pause_test_sample();
    aim_test_motion(16.0f, 0.0f);
    STICK_CHECK(pause_test_sample() == 0u && !s_mouse_captured, "without the focus the mouse still plays");
    second_test_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
    (void)pause_test_sample();
    aim_test_motion(16.0f, 0.0f);
    STICK_CHECK(pause_test_sample() == bit[3] && s_mouse_captured, "the mouse did not come back with the focus");

    /* With no button chosen the mouse has nothing to press, and the pointer stays free. */
    memset(custom.second_stick.control, 0, sizeof custom.second_stick.control);
    ok = second_test_use(&custom, tmp_profile) && ok;
    aim_test_motion(16.0f, 0.0f);
    STICK_CHECK(pause_test_sample() == 0u && !s_mouse_captured, "the pointer is taken with no button to press");
    custom.second_stick.control[NK_PSP_STICK_RIGHT] = (uint8_t)(target[NK_PSP_STICK_RIGHT] + 1);
    ok = second_test_use(&custom, tmp_profile) && ok;
    (void)pause_test_sample();
    aim_test_motion(16.0f, 0.0f);
    STICK_CHECK(pause_test_sample() == bit[3] && s_mouse_captured, "one chosen button is not enough for the mouse");

    /* One steady movement is one press, however often the game reads (#1791). */
    ok = aim_test_steady_all(bit[3]) && ok;

    /* A window that closed without the focus says nothing about the next one: its mouse plays. */
    second_test_event(SDL_EVENT_WINDOW_FOCUS_LOST);
    (void)pause_test_sample();
    sdl3vk_shutdown();
    (void)pause_test_sample();
    aim_test_motion(16.0f, 0.0f);
    STICK_CHECK(pause_test_sample() == bit[3] && s_mouse_captured, "the next window's mouse is dead");

    profile_test_use_defaults();
    remove(tmp_profile);
    remove("selftest_second_stick_profile.json.v6.bak");   /* the reader's copy of the older version */
    sdl3vk_reset_input_profile();
    aim_reset();
    s_aim_clock_ns = aim_clock_ns_default;
    s_aim_relative_mode = aim_relative_mode_default;
    s_mouse_captured = false;
    s_pad_filter_on = 0;
    s_pad_filter_count = 0;
    s_second_buttons = 0u;
    nk_input_gate_init(&s_gate);
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    s_pad_present = 0;
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    if (ok) printf("second_stick_selftest: OK\n");
    return ok;
}
#undef STICK_CHECK
#undef AIM_CHECK

/* ---- mouse buttons selftest (#1791); no Vulkan needed ----------------------------------
 * Drives the real event path (poll_input) with pushed mouse button events. Unbound (every
 * default mapping), a click changes nothing the game reads. Bound, a click presses its PSP
 * control while held and still reaches the game when it is shorter than one poll; a side
 * button pushes the stick; a focus loss lets go of every button; a click the overlay had is
 * never held for the game; and SR_PADSCRIPT keeps the default mapping. */
#define MBTN_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "mouse_buttons_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static void mbtn_test_button(Uint8 button, bool down) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    ev.button.button = button;
    ev.button.down = down;
    ev.button.clicks = 1;
    SDL_PushEvent(&ev);
}

/* One host poll and one game sample: the buttons and stick the game reads. */
static uint32_t mbtn_test_sample(uint8_t *lx, uint8_t *ly) {
    int quit = 0;
    poll_input(&quit);
    uint32_t seen = sdl3vk_buttons();
    sdl3vk_consume_button_pulses();
    sdl3vk_analog(lx, ly);
    return seen;
}

static int sdl3vk_mouse_buttons_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        fprintf(stderr, "mouse_buttons_selftest: SDL events unavailable: %s\n", SDL_GetError());
        return 0;
    }
    const char *tmp_profile = "selftest_mouse_buttons_profile.json";
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
    uint8_t lx, ly;
    uint32_t seen;
    NkInputProfile custom;
    s_aim_relative_mode = aim_test_grab;   /* aiming stays off; nothing may grab the pointer */
    aim_test_grab_calls = 0;
    s_mouse_held = 0;

    /* Unbound (the default mapping): with every button held, and with a click inside one poll,
     * the game reads exactly what it reads with no mouse at all. */
    nk_input_profile_init_default(&custom);
    MBTN_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
               "profile save failed: %s", diag);
    profile_test_setenv("NK_INPUT_PROFILE", tmp_profile);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    {
        uint8_t base_lx, base_ly;
        const uint32_t base = mbtn_test_sample(&base_lx, &base_ly);
        for (Uint8 b = SDL_BUTTON_LEFT; b <= SDL_BUTTON_X2; b++) mbtn_test_button(b, true);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == base && lx == base_lx && ly == base_ly,
                   "unbound: held buttons changed the pad (0x%x %u,%u; without 0x%x %u,%u)",
                   seen, lx, ly, base, base_lx, base_ly);
        for (Uint8 b = SDL_BUTTON_LEFT; b <= SDL_BUTTON_X2; b++) {
            mbtn_test_button(b, false);
            mbtn_test_button(b, true);
            mbtn_test_button(b, false);
        }
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == base && lx == base_lx && ly == base_ly,
                   "unbound: clicks changed the pad (0x%x %u,%u)", seen, lx, ly);
        MBTN_CHECK(aim_test_grab_calls == 0, "a click grabbed the pointer");
    }

    /* Bound: the left button is Cross, the right one R beside its W key, the back side button
     * pushes the stick up. */
    custom.psp_keys[NK_PSP_BTN_CROSS].primary = NK_HOST_KEY_MOUSE_LEFT;
    custom.psp_keys[NK_PSP_BTN_RTRIGGER].secondary = NK_HOST_KEY_MOUSE_RIGHT;
    custom.stick_keys[NK_PSP_STICK_UP].secondary = NK_HOST_KEY_MOUSE_X1;
    MBTN_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
               "profile save failed: %s", diag);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    (void)mbtn_test_sample(&lx, &ly);

    mbtn_test_button(SDL_BUTTON_LEFT, true);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == NK_PSP_BTN_CROSS_BIT, "left held: the game read 0x%x", seen);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == NK_PSP_BTN_CROSS_BIT, "left still held: the game read 0x%x", seen);
    mbtn_test_button(SDL_BUTTON_LEFT, false);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == 0, "left released: the game read 0x%x", seen);

    /* A click inside one poll is seen once, then gone. */
    mbtn_test_button(SDL_BUTTON_RIGHT, true);
    mbtn_test_button(SDL_BUTTON_RIGHT, false);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == NK_PSP_BTN_RTRIGGER_BIT, "a quick right click: the game read 0x%x", seen);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == 0, "the quick click stayed pressed (0x%x)", seen);

    /* A side button is a stick key: the stick goes to its edge and comes back. */
    mbtn_test_button(SDL_BUTTON_X1, true);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(seen == 0 && lx == 128 && ly == 0, "back button held: 0x%x %u,%u", seen, lx, ly);
    mbtn_test_button(SDL_BUTTON_X1, false);
    (void)mbtn_test_sample(&lx, &ly);
    MBTN_CHECK(lx == 128 && ly == 128, "back button released: the stick stayed at %u,%u", lx, ly);

    /* A focus loss lets go of a held button: its release goes to another window. */
    {
        SDL_Event lost;
        SDL_zero(lost);
        lost.type = SDL_EVENT_WINDOW_FOCUS_LOST;
        mbtn_test_button(SDL_BUTTON_LEFT, true);
        (void)mbtn_test_sample(&lx, &ly);
        SDL_PushEvent(&lost);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0 && s_mouse_held == 0, "a focus loss left the click held (0x%x)", seen);
        lost.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
        SDL_PushEvent(&lost);
    }

    /* Not mouse buttons: a button past the second side button, a tap or a pen that SDL
     * reports as the mouse, and a click while the on-screen keyboard has the input. */
    {
        SDL_Event tap;
        SDL_zero(tap);
        tap.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        tap.button.button = SDL_BUTTON_LEFT;
        tap.button.down = true;
        tap.button.which = SDL_TOUCH_MOUSEID;
        SDL_PushEvent(&tap);
        tap.button.which = SDL_PEN_MOUSEID;
        SDL_PushEvent(&tap);
        mbtn_test_button(SDL_BUTTON_X2 + 1, true);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0 && s_mouse_held == 0, "a tap, a pen or button 6 pressed 0x%x", seen);
        mbtn_test_button(SDL_BUTTON_X2 + 1, false);
        /* A tap or a pen lifting does not let go of a mouse button held down. */
        mbtn_test_button(SDL_BUTTON_LEFT, true);
        (void)mbtn_test_sample(&lx, &ly);
        tap.type = SDL_EVENT_MOUSE_BUTTON_UP;
        tap.button.down = false;
        tap.button.which = SDL_TOUCH_MOUSEID;
        SDL_PushEvent(&tap);
        tap.button.which = SDL_PEN_MOUSEID;
        SDL_PushEvent(&tap);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == NK_PSP_BTN_CROSS_BIT, "a tap or a pen lifting let go of left (0x%x)", seen);
        mbtn_test_button(SDL_BUTTON_LEFT, false);
        (void)mbtn_test_sample(&lx, &ly);
        sdl3vk_set_text_claim(1);
        mbtn_test_button(SDL_BUTTON_LEFT, true);
        seen = mbtn_test_sample(&lx, &ly);
        sdl3vk_set_text_claim(0);
        MBTN_CHECK(seen == 0 && s_mouse_held == 0, "the on-screen keyboard's click pressed 0x%x", seen);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0, "the on-screen keyboard's click was held for the game (0x%x)", seen);
        mbtn_test_button(SDL_BUTTON_LEFT, false);
        (void)mbtn_test_sample(&lx, &ly);
    }

    /* The keyboard reads what it read before mouse buttons joined its array: every key alone,
     * with a click bound and not held, maps as SDL's own 512-entry array maps. */
    {
        const NkInputProfile *prof = sdl3vk_get_input_profile();
        static bool sdl_keys[SDL_SCANCODE_COUNT];
        bool merged[NK_HOST_KEY_LIMIT];
        int differ = 0;
        for (int s = 0; s < SDL_SCANCODE_COUNT; s++) {
            memset(sdl_keys, 0, sizeof(sdl_keys));
            sdl_keys[s] = true;
            host_key_state(sdl_keys, SDL_SCANCODE_COUNT, 0u, merged);
            uint8_t a_lx = 128, a_ly = 128, b_lx = 128, b_ly = 128;
            (void)nk_input_profile_eval_key_analog(prof, sdl_keys, SDL_SCANCODE_COUNT, &a_lx, &a_ly);
            (void)nk_input_profile_eval_key_analog(prof, merged, NK_HOST_KEY_LIMIT, &b_lx, &b_ly);
            if (sdl3vk_map_keyboard(prof, sdl_keys, SDL_SCANCODE_COUNT) !=
                    sdl3vk_map_keyboard(prof, merged, NK_HOST_KEY_LIMIT) ||
                a_lx != b_lx || a_ly != b_ly) {
                differ++;
            }
        }
        MBTN_CHECK(prof != NULL && prof->psp_keys[NK_PSP_BTN_CROSS].primary == NK_HOST_KEY_MOUSE_LEFT,
                   "the bound profile is not the one in force");
        MBTN_CHECK(differ == 0, "%d keys map differently through the merged array", differ);
        host_key_state(NULL, 0, 1u << (NK_HOST_KEY_MOUSE_X1 - NK_HOST_KEY_MOUSE_FIRST), merged);
        MBTN_CHECK(merged[NK_HOST_KEY_MOUSE_X1] && !merged[NK_HOST_KEY_MOUSE_LEFT] && !merged[0],
                   "the held mask did not land on its own key");
    }

    /* A click the overlay had is the overlay's: pressed under the claim and still held after
     * it ends, it is not a press for the game. One held before the claim and let go under it
     * is released for the game too. */
    {
        PauseTestSink sink = {0};
        sdl3vk_set_input_claim(pause_test_sink, &sink);
        mbtn_test_button(SDL_BUTTON_LEFT, true);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0 && s_mouse_held == 0, "a claimed click reached the game (0x%x)", seen);
        sdl3vk_set_input_claim(NULL, NULL);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0, "the overlay's click was held for the game (0x%x)", seen);
        mbtn_test_button(SDL_BUTTON_LEFT, false);
        (void)mbtn_test_sample(&lx, &ly);

        mbtn_test_button(SDL_BUTTON_LEFT, true);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == NK_PSP_BTN_CROSS_BIT, "left before the claim: 0x%x", seen);
        sdl3vk_set_input_claim(pause_test_sink, &sink);
        mbtn_test_button(SDL_BUTTON_LEFT, false);
        (void)mbtn_test_sample(&lx, &ly);
        sdl3vk_set_input_claim(NULL, NULL);
        seen = mbtn_test_sample(&lx, &ly);
        MBTN_CHECK(seen == 0 && s_mouse_held == 0,
                   "a click let go under the claim stayed held (0x%x)", seen);
    }

    /* SR_PADSCRIPT drives the pad with the default mapping: a bound click does nothing. */
    profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
    mbtn_test_button(SDL_BUTTON_LEFT, true);
    seen = mbtn_test_sample(&lx, &ly);
    MBTN_CHECK((seen & NK_PSP_BTN_CROSS_BIT) == 0, "SR_PADSCRIPT: a click pressed Cross (0x%x)", seen);
    mbtn_test_button(SDL_BUTTON_LEFT, false);
    (void)mbtn_test_sample(&lx, &ly);
    profile_test_setenv("SR_PADSCRIPT", NULL);

    profile_test_use_defaults();
    remove(tmp_profile);
    sdl3vk_reset_input_profile();
    s_aim_relative_mode = aim_relative_mode_default;
    s_mouse_captured = false;
    s_mouse_held = 0;
    nk_input_gate_init(&s_gate);
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    if (ok) printf("mouse_buttons_selftest: OK\n");
    return ok;
}
#undef MBTN_CHECK

/* ---- the on-screen keyboard's keys (sdl3vk.h, text entry); no Vulkan needed ------------
 * Drives the real poll (poll_input) with pushed key events and a stand-in for SDL's key array.
 * While the keyboard is claimed no held key reaches the game, as a button or as the stick;
 * a key still held as it closes (the Enter that confirmed the field) stays hidden until it is
 * let go; pressed again, it is the game's. */
#define TKEY_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "text_keys_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static bool s_tkey_state[SDL_SCANCODE_COUNT];
static const bool *tkey_state(int *count) {
    if (count) *count = SDL_SCANCODE_COUNT;
    return s_tkey_state;
}

/* raw is the platform key code SDL puts on a pressed key (non-zero); a key SDL makes up for a
 * soft keyboard's character has raw 0 and the global keyboard id. */
static void tkey_raw_event(SDL_Scancode sc, SDL_Keycode key, SDL_Keymod mod, bool down, bool repeat,
                           Uint16 raw) {
    s_tkey_state[sc] = down;
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
    ev.key.scancode = sc;
    ev.key.key = key;
    ev.key.mod = mod;
    ev.key.down = down;
    ev.key.repeat = repeat;
    ev.key.raw = raw;
    ev.key.which = raw ? 1u : 0u;   /* SDL's default and global keyboard ids */
    SDL_PushEvent(&ev);
}

static void tkey_event(SDL_Scancode sc, SDL_Keycode key, SDL_Keymod mod, bool down, bool repeat) {
    tkey_raw_event(sc, key, mod, down, repeat, (Uint16)sc);
}

/* One made-up key press as SDL_SendKeyboardUnicodeKey sends it: key-down, key-up, raw 0. */
static void tkey_soft(SDL_Scancode sc, SDL_Keymod mod) {
    tkey_raw_event(sc, SDLK_UNKNOWN, mod, true, false, 0);
    tkey_raw_event(sc, SDLK_UNKNOWN, mod, false, false, 0);
}

static void tkey_set(SDL_Scancode sc, bool down) {
    tkey_event(sc, SDLK_UNKNOWN, SDL_KMOD_NONE, down, false);
}

static void tkey_text(const char *text) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_EVENT_TEXT_INPUT;
    ev.text.text = text;
    SDL_PushEvent(&ev);
}

static void tkey_mod_event(SDL_Scancode sc, SDL_Keycode key, SDL_Keymod mod, bool down) {
    tkey_event(sc, key, mod, down, false);
}

/* What the keyboard queued since the last take, against `want` (a key, and for TEXT its
 * character). Prints the sequence by name on a difference. */
typedef struct { int key; uint32_t cp; } TkeyWant;
static int tkey_queued(const char *seq, const TkeyWant *want, int n_want) {
    Sdl3VkKeyEvent kev[16];
    const int n = sdl3vk_take_key_events(kev, 16);
    int same = n == n_want;
    for (int i = 0; same && i < n; i++)
        same = kev[i].key == want[i].key && (want[i].key != SDL3VK_KEY_TEXT || kev[i].codepoint == want[i].cp);
    if (!same) {
        fprintf(stderr, "text_keys_selftest: %s: queued", seq);
        for (int i = 0; i < n; i++) fprintf(stderr, " %d/U+%04X", kev[i].key, (unsigned)kev[i].codepoint);
        fprintf(stderr, " (want %d event(s))\n", n_want);
    }
    return same;
}

static int sdl3vk_text_keys_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        fprintf(stderr, "text_keys_selftest: SDL events unavailable: %s\n", SDL_GetError());
        return 0;
    }
    memset(s_tkey_state, 0, sizeof s_tkey_state);
    s_key_state_fn = tkey_state;
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    const uint32_t start = 0x0008u, cross = NK_PSP_BTN_CROSS_BIT;
    uint8_t lx, ly;
    uint32_t seen;

    /* The game's keys: x is Cross and i pushes the stick (the default profile). */
    tkey_set(SDL_SCANCODE_X, true);
    (void)mbtn_test_sample(&lx, &ly);
    seen = mbtn_test_sample(&lx, &ly);
    TKEY_CHECK(seen & cross, "x held is not Cross for the game (0x%x)", seen);
    tkey_set(SDL_SCANCODE_X, false);
    (void)mbtn_test_sample(&lx, &ly);
    tkey_set(SDL_SCANCODE_I, true);
    (void)mbtn_test_sample(&lx, &ly);
    TKEY_CHECK(lx != 128 || ly != 128, "i held does not push the stick");
    tkey_set(SDL_SCANCODE_I, false);
    (void)mbtn_test_sample(&lx, &ly);

    /* The keyboard has the keys: typed and held, none reaches the game. */
    sdl3vk_set_text_claim(1);
    tkey_set(SDL_SCANCODE_X, true);
    tkey_set(SDL_SCANCODE_I, true);
    for (int i = 0; i < 3; i++) {
        seen = mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(seen == 0 && lx == 128 && ly == 128,
                   "keys held for the on-screen keyboard reached the game (sample %d: 0x%x %u,%u)",
                   i, seen, lx, ly);
    }
    tkey_set(SDL_SCANCODE_X, false);
    tkey_set(SDL_SCANCODE_I, false);
    (void)mbtn_test_sample(&lx, &ly);

    /* Enter confirms the field and is still held as the keyboard closes. */
    tkey_set(SDL_SCANCODE_RETURN, true);
    seen = mbtn_test_sample(&lx, &ly);
    TKEY_CHECK(seen == 0, "Enter for the on-screen keyboard reached the game (0x%x)", seen);
    sdl3vk_set_text_claim(0);
    for (int i = 0; i < 3; i++) {
        seen = mbtn_test_sample(&lx, &ly);
        TKEY_CHECK((seen & start) == 0, "the Enter that closed the keyboard became START (sample %d)", i);
    }
    tkey_set(SDL_SCANCODE_RETURN, false);
    seen = mbtn_test_sample(&lx, &ly);
    TKEY_CHECK(seen == 0, "released keys still show (0x%x)", seen);
    tkey_set(SDL_SCANCODE_RETURN, true);
    seen = mbtn_test_sample(&lx, &ly);
    TKEY_CHECK(seen & start, "Enter pressed again after the keyboard closed is not START (0x%x)", seen);
    tkey_set(SDL_SCANCODE_RETURN, false);
    (void)mbtn_test_sample(&lx, &ly);

    /* Real event pairs, through poll_input, with the OSK owning the keyboard. A letter set to
     * Cross types once per press and once per auto-repeat, and selects nothing (#5932). */
    sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
    for (int remap = 0; remap <= 1; remap++) {
        if (remap) s_input_profile.psp_keys[NK_PSP_BTN_CROSS].primary = SDL_SCANCODE_V;
        const SDL_Scancode sc = remap ? SDL_SCANCODE_V : SDL_SCANCODE_X;
        const SDL_Keycode key = remap ? SDLK_V : SDLK_X;
        const char *letter = remap ? "v" : "x";
        Sdl3VkKeyEvent kev[8];
        tkey_event(sc, key, SDL_KMOD_NONE, true, false);
        tkey_text(letter);
        seen = mbtn_test_sample(&lx, &ly);
        int n = sdl3vk_take_key_events(kev, 8);
        TKEY_CHECK(seen == 0, "%s Cross reached the guest (0x%x)", letter, seen);
        TKEY_CHECK(n == 1 && kev[0].key == SDL3VK_KEY_TEXT && kev[0].codepoint == (uint32_t)letter[0],
                   "%s Cross: expected its letter and no select, got %d event(s), first %d",
                   letter, n, n > 0 ? kev[0].key : -1);

        tkey_event(sc, key, SDL_KMOD_LSHIFT, true, true);
        tkey_text(remap ? "V" : "X");
        seen = mbtn_test_sample(&lx, &ly);
        n = sdl3vk_take_key_events(kev, 8);
        TKEY_CHECK(seen == 0 && n == 1 && kev[0].key == SDL3VK_KEY_TEXT &&
                       kev[0].codepoint == (remap ? 'V' : 'X'), "%s Cross repeat: guest=0x%x, queued %d event(s)",
                   letter, seen, n);
        tkey_event(sc, key, SDL_KMOD_NONE, false, false);
    }
    {
        static const struct { SDL_Scancode sc; SDL_Keycode key; const char *text; int want; } pad[] = {
            { SDL_SCANCODE_Q,      SDLK_Q,      "q", SDL3VK_KEY_TEXT },
            { SDL_SCANCODE_Z,      SDLK_Z,      "z", SDL3VK_KEY_TEXT },
            { SDL_SCANCODE_RETURN, SDLK_RETURN, NULL, SDL3VK_KEY_ENTER },
            { SDL_SCANCODE_UP,     SDLK_UP,     NULL, SDL3VK_KEY_UP },
            { SDL_SCANCODE_A,      SDLK_A,      "a", SDL3VK_KEY_TEXT },
        };
        for (size_t i = 0; i < sizeof pad / sizeof pad[0]; i++) {
            Sdl3VkKeyEvent kev[8];
            tkey_event(pad[i].sc, pad[i].key, SDL_KMOD_NONE, true, false);
            if (pad[i].text) tkey_text(pad[i].text);
            tkey_event(pad[i].sc, pad[i].key, SDL_KMOD_NONE, false, false);
            seen = mbtn_test_sample(&lx, &ly);
            const int n = sdl3vk_take_key_events(kev, 8);
            TKEY_CHECK(seen == 0 && n == 1 && kev[0].key == pad[i].want,
                       "bound key %d: guest=0x%x, queued %d event(s), first %d, expected %d",
                       pad[i].sc, seen, n, n > 0 ? kev[0].key : -1, pad[i].want);
        }
    }
    {
        Sdl3VkKeyEvent kev[8];
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false);
        tkey_text("x");
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false);
        tkey_event(SDL_SCANCODE_B, SDLK_B, SDL_KMOD_NONE, true, false);
        tkey_text("b");
        tkey_event(SDL_SCANCODE_B, SDLK_B, SDL_KMOD_NONE, false, false);
        tkey_text("\xC3\xA9");     /* IME commit, no key event */
        tkey_event(SDL_SCANCODE_V, SDLK_V, SDL_KMOD_LCTRL, true, false);
        tkey_text("v");           /* one-character paste, even matching the mapped key */
        tkey_event(SDL_SCANCODE_V, SDLK_V, SDL_KMOD_LCTRL, false, false);
        SDL_Event edit = { .edit = { .type = SDL_EVENT_TEXT_EDITING, .text = "v" } };
        SDL_PushEvent(&edit);
        tkey_event(SDL_SCANCODE_V, SDLK_V, SDL_KMOD_NONE, true, false);
        tkey_text("v");           /* committing a composition can produce the same character */
        tkey_event(SDL_SCANCODE_V, SDLK_V, SDL_KMOD_NONE, false, false);
        seen = mbtn_test_sample(&lx, &ly);
        const int n = sdl3vk_take_key_events(kev, 8);
        static const uint32_t want[] = { 'x', 'b', 0xE9u, 'v', 'v' };
        TKEY_CHECK(seen == 0 && n == 5, "free text: guest=0x%x, queued %d event(s)", seen, n);
        for (int i = 0; i < n && i < 5; i++)
            TKEY_CHECK(kev[i].key == SDL3VK_KEY_TEXT && kev[i].codepoint == want[i],
                       "free text %d: got key %d, U+%04X; wanted U+%04X",
                       i, kev[i].key, (unsigned)kev[i].codepoint, (unsigned)want[i]);
    }

    /* The event orders SDL 3.4.22 delivers for one character, default profile (X Cross, Z
     * Circle, Q L). Each case is named for the SDL path that makes its order. */
    nk_input_profile_init_default(&s_input_profile);
    {
        const SDL_Keymod sh = SDL_KMOD_LSHIFT;
        const TkeyWant typed_x[] = { { SDL3VK_KEY_TEXT, 'x' } };
        /* Android soft keyboard: SDLInputConnection.updateText sends each ASCII character as a
         * made-up key-down and key-up (SDL_SendKeyboardUnicodeKey, raw 0; Shift around a
         * capital), then the whole string as one text (nativeCommitText). One commit "zx",
         * one "X", then two commits "x" and "x": all type, nothing acts. */
        s_screen_keyboard_shown = 1;
        tkey_soft(SDL_SCANCODE_Z, SDL_KMOD_NONE);
        tkey_soft(SDL_SCANCODE_X, SDL_KMOD_NONE);
        tkey_text("zx");
        tkey_raw_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, sh, true, false, 0);
        tkey_soft(SDL_SCANCODE_X, sh);
        tkey_raw_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false, false, 0);
        tkey_text("X");
        for (int i = 0; i < 2; i++) {
            tkey_soft(SDL_SCANCODE_X, SDL_KMOD_NONE);
            tkey_text("x");
        }
        seen = mbtn_test_sample(&lx, &ly);
        const TkeyWant soft[] = { { SDL3VK_KEY_TEXT, 'z' }, { SDL3VK_KEY_TEXT, 'x' }, { SDL3VK_KEY_TEXT, 'X' },
                                  { SDL3VK_KEY_TEXT, 'x' }, { SDL3VK_KEY_TEXT, 'x' } };
        TKEY_CHECK(tkey_queued("android soft keyboard (made-up key-down, key-up, text)", soft, 5) && seen == 0,
                   "android soft keyboard: the made-up keys acted (guest 0x%x)", seen);
        /* Two polls between a made-up key-down and its key-up and text (the UI thread pushes
         * while this thread polls): it still only types. */
        tkey_raw_event(SDL_SCANCODE_Z, SDLK_UNKNOWN, SDL_KMOD_NONE, true, false, 0);
        (void)mbtn_test_sample(&lx, &ly);
        (void)mbtn_test_sample(&lx, &ly);
        tkey_raw_event(SDL_SCANCODE_Z, SDLK_UNKNOWN, SDL_KMOD_NONE, false, false, 0);
        tkey_text("z");
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant soft_split[] = { { SDL3VK_KEY_TEXT, 'z' } };
        TKEY_CHECK(tkey_queued("android soft keyboard, two poll ends inside a made-up key", soft_split, 1),
                   "see above");
        /* A profile binding Shift (L) and Backspace (Circle): the soft keyboard's made-up Shift
         * does not change case and its made-up Backspace deletes. */
        s_input_profile.psp_keys[NK_PSP_BTN_LTRIGGER].secondary = SDL_SCANCODE_LSHIFT;
        s_input_profile.psp_keys[NK_PSP_BTN_CIRCLE].secondary = SDL_SCANCODE_BACKSPACE;
        tkey_raw_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, sh, true, false, 0);
        tkey_soft(SDL_SCANCODE_X, sh);
        tkey_raw_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false, false, 0);
        tkey_text("X");
        tkey_raw_event(SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, SDL_KMOD_NONE, true, false, 0);
        tkey_raw_event(SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, SDL_KMOD_NONE, false, false, 0);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant soft_bound[] = { { SDL3VK_KEY_TEXT, 'X' }, { SDL3VK_KEY_BACKSPACE, 0 } };
        TKEY_CHECK(tkey_queued("android soft keyboard, made-up Shift and Backspace bound", soft_bound, 2),
                   "see above");
        nk_input_profile_init_default(&s_input_profile);
        s_screen_keyboard_shown = 0;

        /* Windows: WM_KEYDOWN (raw: the scan code), the WM_CHAR TranslateMessage posts, then
         * WM_KEYUP. */
        tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false, 0x2D);
        tkey_text("x");
        tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false, 0x2D);
        (void)mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(tkey_queued("windows (key-down, text, key-up)", typed_x, 1), "see above");
        /* X11 without an input method: one X11_HandleKeyEvent sends the key-down (raw: the X
         * keycode) and its text; the key-up comes later. */
        tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false, 53);
        tkey_text("x");
        (void)mbtn_test_sample(&lx, &ly);
        tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false, 53);
        (void)mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(tkey_queued("x11 without an input method (key-down and text, key-up later)", typed_x, 1),
                   "see above");
        /* X11 with an input method: a key it takes sends no key-down (X11_XFilterEvent); its
         * commit comes as text alone, which types. */
        tkey_text("x");
        (void)mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(tkey_queued("x11 with an input method (text alone)", typed_x, 1), "see above");

        /* Android hardware keyboard: SDLActivity.handleKeyEvent sends the key-down (raw: the
         * Android keycode) then commitText, from one UI-thread call with no lock between, so
         * any number of polls can end between them; the key-up is a later call. */
        for (int gap = 0; gap <= 3; gap += gap ? 2 : 1) {
            char seq[96];
            snprintf(seq, sizeof seq, "android hardware keyboard, %d poll end(s) between key-down and text", gap);
            tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false, 52);
            for (int i = 0; i < gap; i++) (void)mbtn_test_sample(&lx, &ly);
            tkey_text("x");
            tkey_raw_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false, 52);
            seen = mbtn_test_sample(&lx, &ly);
            TKEY_CHECK(tkey_queued(seq, typed_x, 1) && seen == 0, "%s: guest 0x%x", seq, seen);
        }

        /* A dead key bound in the profile (here the grave key as Cross) presses nothing;
         * the character it composes with the next key types. Some platforms give it no key code. */
        s_input_profile.psp_keys[NK_PSP_BTN_CROSS].secondary = SDL_SCANCODE_GRAVE;
        tkey_raw_event(SDL_SCANCODE_GRAVE, SDLK_UNKNOWN, SDL_KMOD_NONE, true, false, 0x29);
        tkey_raw_event(SDL_SCANCODE_GRAVE, SDLK_UNKNOWN, SDL_KMOD_NONE, false, false, 0x29);
        tkey_raw_event(SDL_SCANCODE_E, SDLK_E, SDL_KMOD_NONE, true, false, 0x12);
        tkey_text("\xC3\xA8");
        tkey_raw_event(SDL_SCANCODE_E, SDLK_E, SDL_KMOD_NONE, false, false, 0x12);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant dead[] = { { SDL3VK_KEY_TEXT, 0xE8u } };
        TKEY_CHECK(tkey_queued("dead key bound (key-down, key-up, no text)", dead, 1), "see above");
        /* The same dead key held while the next key composes the accent alone (space). */
        tkey_raw_event(SDL_SCANCODE_GRAVE, SDLK_GRAVE, SDL_KMOD_NONE, true, false, 0x29);
        tkey_raw_event(SDL_SCANCODE_SPACE, SDLK_SPACE, SDL_KMOD_NONE, true, false, 0x39);
        tkey_text("`");
        tkey_raw_event(SDL_SCANCODE_SPACE, SDLK_SPACE, SDL_KMOD_NONE, false, false, 0x39);
        tkey_raw_event(SDL_SCANCODE_GRAVE, SDLK_GRAVE, SDL_KMOD_NONE, false, false, 0x29);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant dead_held[] = { { SDL3VK_KEY_TEXT, '`' } };
        TKEY_CHECK(tkey_queued("dead key bound and held (key-down, next key's key-down, text)", dead_held, 1),
                   "see above");
        nk_input_profile_init_default(&s_input_profile);

        /* A profile binding keypad 2 as Cross (raw: the Windows scan code 0x50). With NumLock on
         * the platform types "2" (WM_CHAR, XLookupString, commitText), 0, 1 or 3 polls after the
         * key-down: it types and selects nothing. */
        const TkeyWant kp_two[] = { { SDL3VK_KEY_TEXT, '2' } };
        s_input_profile.psp_keys[NK_PSP_BTN_CROSS].secondary = SDL_SCANCODE_KP_2;
        for (int gap = 0; gap <= 3; gap += gap ? 2 : 1) {
            char seq[80];
            snprintf(seq, sizeof seq, "keypad 2 bound, NumLock on, %d poll end(s) before its text", gap);
            tkey_raw_event(SDL_SCANCODE_KP_2, SDLK_KP_2, SDL_KMOD_NUM, true, false, 0x50);
            for (int i = 0; i < gap; i++) (void)mbtn_test_sample(&lx, &ly);
            tkey_text("2");
            tkey_raw_event(SDL_SCANCODE_KP_2, SDLK_KP_2, SDL_KMOD_NUM, false, false, 0x50);
            (void)mbtn_test_sample(&lx, &ly);
            TKEY_CHECK(tkey_queued(seq, kp_two, 1), "see above");
        }
        /* NumLock off: keypad 2 types nothing, so it keeps its button, and a 2 that
         * then arrives (an input method's commit, before the key is let go) types. */
        tkey_raw_event(SDL_SCANCODE_KP_2, SDLK_KP_2, SDL_KMOD_NONE, true, false, 0x50);
        tkey_text("2");
        tkey_raw_event(SDL_SCANCODE_KP_2, SDLK_KP_2, SDL_KMOD_NONE, false, false, 0x50);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant kp_off[] = { { SDL3VK_KEY_SELECT, 0 }, { SDL3VK_KEY_TEXT, '2' } };
        TKEY_CHECK(tkey_queued("keypad 2 bound, NumLock off (acts, a later 2 types)", kp_off, 2), "see above");
        /* An unbound keypad digit still types. */
        tkey_raw_event(SDL_SCANCODE_KP_5, SDLK_KP_5, SDL_KMOD_NUM, true, false, 0x4C);
        tkey_text("5");
        tkey_raw_event(SDL_SCANCODE_KP_5, SDLK_KP_5, SDL_KMOD_NUM, false, false, 0x4C);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant kp_unbound[] = { { SDL3VK_KEY_TEXT, '5' } };
        TKEY_CHECK(tkey_queued("keypad 5 unbound, NumLock on (types)", kp_unbound, 1), "see above");

        /* The keypad operators type their signs with or without NumLock. A Cross binding
         * types the sign once and selects nothing, even across polls. */
        static const struct { SDL_Scancode sc; SDL_Keycode key; const char *text; } kp_ops[] = {
            { SDL_SCANCODE_KP_DIVIDE,   SDLK_KP_DIVIDE,   "/" },
            { SDL_SCANCODE_KP_MULTIPLY, SDLK_KP_MULTIPLY, "*" },
            { SDL_SCANCODE_KP_MINUS,    SDLK_KP_MINUS,    "-" },
            { SDL_SCANCODE_KP_PLUS,     SDLK_KP_PLUS,     "+" },
        };
        for (size_t op = 0; op < sizeof kp_ops / sizeof kp_ops[0]; op++) {
            s_input_profile.psp_keys[NK_PSP_BTN_CROSS].secondary = kp_ops[op].sc;
            for (int num = 0; num <= 1; num++) {
                const SDL_Keymod mod = num ? SDL_KMOD_NUM : SDL_KMOD_NONE;
                for (int gap = 0; gap <= 3; gap += gap ? 2 : 1) {
                    char seq[80];
                    snprintf(seq, sizeof seq, "keypad %s bound, NumLock %s, %d poll end(s) before its text",
                             kp_ops[op].text, num ? "on" : "off", gap);
                    tkey_event(kp_ops[op].sc, kp_ops[op].key, mod, true, false);
                    for (int i = 0; i < gap; i++) (void)mbtn_test_sample(&lx, &ly);
                    tkey_text(kp_ops[op].text);
                    tkey_event(kp_ops[op].sc, kp_ops[op].key, mod, false, false);
                    (void)mbtn_test_sample(&lx, &ly);
                    const TkeyWant sign[] = { { SDL3VK_KEY_TEXT, (uint32_t)kp_ops[op].text[0] } };
                    TKEY_CHECK(tkey_queued(seq, sign, 1), "see above");
                }
            }
        }
        nk_input_profile_init_default(&s_input_profile);

        /* A whole name, Shift and Space included, types as it is spelled under the standard
         * controls, and under a profile that sets its letters, Space and both Shift keys to the
         * buttons that would select, cancel and finish (#5932). */
        for (int profile = 0; profile <= 1; profile++) {
            static const struct { SDL_Scancode sc; SDL_Keycode key; const char *text; } name[] = {
                { SDL_SCANCODE_Z, SDLK_Z, "Z" }, { SDL_SCANCODE_A, SDLK_A, "a" },
                { SDL_SCANCODE_X, SDLK_X, "x" }, { SDL_SCANCODE_SPACE, SDLK_SPACE, " " },
                { SDL_SCANCODE_W, SDLK_W, "w" }, { SDL_SCANCODE_A, SDLK_A, "a" },
                { SDL_SCANCODE_S, SDLK_S, "s" },
            };
            TkeyWant want[7];
            if (profile) {
                s_input_profile.psp_keys[NK_PSP_BTN_CROSS].primary = SDL_SCANCODE_A;
                s_input_profile.psp_keys[NK_PSP_BTN_CROSS].secondary = SDL_SCANCODE_RSHIFT;
                s_input_profile.psp_keys[NK_PSP_BTN_CIRCLE].primary = SDL_SCANCODE_LSHIFT;
                s_input_profile.psp_keys[NK_PSP_BTN_CIRCLE].secondary = SDL_SCANCODE_S;
                s_input_profile.psp_keys[NK_PSP_BTN_START].primary = SDL_SCANCODE_SPACE;
                s_input_profile.psp_keys[NK_PSP_BTN_START].secondary = SDL_SCANCODE_CAPSLOCK;
            }
            for (size_t i = 0; i < 7; i++) {
                const SDL_Keymod mod = i == 0 ? sh : SDL_KMOD_NONE;
                if (i == 0) {
                    tkey_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, sh, true, false);
                    tkey_event(SDL_SCANCODE_RSHIFT, SDLK_RSHIFT, SDL_KMOD_SHIFT, true, false);
                    tkey_event(SDL_SCANCODE_CAPSLOCK, SDLK_CAPSLOCK, SDL_KMOD_SHIFT, true, false);
                }
                tkey_event(name[i].sc, name[i].key, mod, true, false);
                tkey_text(name[i].text);
                tkey_event(name[i].sc, name[i].key, mod, false, false);
                if (i == 0) {
                    tkey_event(SDL_SCANCODE_CAPSLOCK, SDLK_CAPSLOCK, SDL_KMOD_SHIFT, false, false);
                    tkey_event(SDL_SCANCODE_RSHIFT, SDLK_RSHIFT, sh, false, false);
                    tkey_event(SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL_KMOD_NONE, false, false);
                }
                want[i] = (TkeyWant){ SDL3VK_KEY_TEXT, (uint32_t)name[i].text[0] };
            }
            seen = mbtn_test_sample(&lx, &ly);
            TKEY_CHECK(tkey_queued(profile ? "Zax was, other controls" : "Zax was, standard controls", want, 7) &&
                           seen == 0, "the name did not type as spelled (guest 0x%x)", seen);
            nk_input_profile_init_default(&s_input_profile);
        }

        /* The editing keys keep their meaning whatever button they are set to. */
        {
            static const struct { SDL_Scancode sc; SDL_Keycode key; int want; } edits[] = {
                { SDL_SCANCODE_UP, SDLK_UP, SDL3VK_KEY_UP },
                { SDL_SCANCODE_DOWN, SDLK_DOWN, SDL3VK_KEY_DOWN },
                { SDL_SCANCODE_LEFT, SDLK_LEFT, SDL3VK_KEY_LEFT },
                { SDL_SCANCODE_RIGHT, SDLK_RIGHT, SDL3VK_KEY_RIGHT },
                { SDL_SCANCODE_HOME, SDLK_HOME, SDL3VK_KEY_HOME },
                { SDL_SCANCODE_END, SDLK_END, SDL3VK_KEY_END },
                { SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, SDL3VK_KEY_BACKSPACE },
                { SDL_SCANCODE_DELETE, SDLK_DELETE, SDL3VK_KEY_BACKSPACE },
                { SDL_SCANCODE_RETURN, SDLK_RETURN, SDL3VK_KEY_ENTER },
                { SDL_SCANCODE_KP_ENTER, SDLK_KP_ENTER, SDL3VK_KEY_ENTER },
                { SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL3VK_KEY_ESCAPE },
                { SDL_SCANCODE_TAB, SDLK_TAB, SDL3VK_KEY_TAB },
            };
            static const int buttons[] = { NK_PSP_BTN_CIRCLE, NK_PSP_BTN_LTRIGGER };
            for (size_t b = 0; b < 2; b++)
                for (size_t i = 0; i < sizeof edits / sizeof edits[0]; i++) {
                    nk_input_profile_init_default(&s_input_profile);
                    for (int k = 0; k < NK_PSP_BTN_COUNT; k++)
                        if (s_input_profile.psp_keys[k].primary == (int)edits[i].sc)
                            s_input_profile.psp_keys[k].primary = NK_HOST_KEY_NONE;
                    s_input_profile.psp_keys[buttons[b]].primary = edits[i].sc;
                    tkey_event(edits[i].sc, edits[i].key, SDL_KMOD_NONE, true, false);
                    tkey_event(edits[i].sc, edits[i].key, SDL_KMOD_NONE, false, false);
                    (void)mbtn_test_sample(&lx, &ly);
                    const TkeyWant want[] = { { edits[i].want, 0 } };
                    TKEY_CHECK(tkey_queued("editing key set to a button", want, 1), "key %d", edits[i].sc);
                }
        }

        /* A key that types nothing presses its button. Shift, Num Lock and a keypad digit without
         * NumLock press none that ends the entry. With a modifier that types or edits held (Ctrl,
         * the system key, Alt, AltGr), such a key presses nothing. */
        {
            static const struct { int button; SDL_Scancode sc; SDL_Keycode key; int want; SDL_Keymod mod; } plain[] = {
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_SELECT, SDL_KMOD_NONE },
                { NK_PSP_BTN_CIRCLE, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_ESCAPE, SDL_KMOD_NONE },
                { NK_PSP_BTN_START, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_TAB, SDL_KMOD_NONE },
                { NK_PSP_BTN_SQUARE, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_LTRIGGER, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL3VK_KEY_CASE, SDL_KMOD_NONE },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_CIRCLE, SDL_SCANCODE_LSHIFT, SDLK_LSHIFT, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_LEFT, SDL_SCANCODE_KP_4, SDLK_KP_4, SDL3VK_KEY_LEFT, SDL_KMOD_NONE },
                { NK_PSP_BTN_CIRCLE, SDL_SCANCODE_KP_4, SDLK_KP_4, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_START, SDL_SCANCODE_KP_4, SDLK_KP_4, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_LTRIGGER, SDL_SCANCODE_NUMLOCKCLEAR, SDLK_NUMLOCKCLEAR, SDL3VK_KEY_CASE, SDL_KMOD_NONE },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_NUMLOCKCLEAR, SDLK_NUMLOCKCLEAR, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_CIRCLE, SDL_SCANCODE_NUMLOCKCLEAR, SDLK_NUMLOCKCLEAR, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_START, SDL_SCANCODE_NUMLOCKCLEAR, SDLK_NUMLOCKCLEAR, SDL3VK_KEY_NONE, SDL_KMOD_NONE },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_NONE, SDL_KMOD_LCTRL },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_NONE, SDL_KMOD_LGUI },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_NONE, SDL_KMOD_LALT },
                { NK_PSP_BTN_CROSS, SDL_SCANCODE_F5, SDLK_F5, SDL3VK_KEY_NONE, SDL_KMOD_MODE },
            };
            for (size_t i = 0; i < sizeof plain / sizeof plain[0]; i++) {
                nk_input_profile_init_default(&s_input_profile);
                s_input_profile.psp_keys[NK_PSP_BTN_SELECT].primary = NK_HOST_KEY_NONE;
                s_input_profile.psp_keys[plain[i].button].secondary = plain[i].sc;
                tkey_event(plain[i].sc, plain[i].key, plain[i].mod, true, false);
                tkey_event(plain[i].sc, plain[i].key, plain[i].mod, false, false);
                (void)mbtn_test_sample(&lx, &ly);
                const TkeyWant want[] = { { plain[i].want, 0 } };
                TKEY_CHECK(tkey_queued("key that types nothing", want, plain[i].want != SDL3VK_KEY_NONE),
                           "case %u", (unsigned)i);
            }
            nk_input_profile_init_default(&s_input_profile);
        }

        /* Keys held for the game as the keyboard opens: their auto-repeat neither types nor
         * moves, also when its text comes some polls later. Another key types at once, and the
         * held one does when it is pressed anew. Still held as the keyboard closes, it is no
         * button of the game's. */
        sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false);
        tkey_event(SDL_SCANCODE_DOWN, SDLK_DOWN, SDL_KMOD_NONE, true, false);
        (void)mbtn_test_sample(&lx, &ly);
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        for (int gap = 0; gap <= 1; gap++) {
            tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, true);
            if (gap) (void)mbtn_test_sample(&lx, &ly);
            tkey_text("x");
            tkey_event(SDL_SCANCODE_DOWN, SDLK_DOWN, SDL_KMOD_NONE, true, true);
        }
        seen = mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(tkey_queued("keys held as the keyboard opened", NULL, 0) && seen == 0, "guest 0x%x", seen);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, true);
        tkey_event(SDL_SCANCODE_B, SDLK_B, SDL_KMOD_NONE, true, false);
        tkey_text("b");
        tkey_event(SDL_SCANCODE_B, SDLK_B, SDL_KMOD_NONE, false, false);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, false);
        tkey_text("x");
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, true);
        tkey_text("x");
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant anew[] = { { SDL3VK_KEY_TEXT, 'b' }, { SDL3VK_KEY_TEXT, 'x' }, { SDL3VK_KEY_TEXT, 'x' } };
        TKEY_CHECK(tkey_queued("another key, then the held key anew", anew, 3), "see above");
        sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, true, true);
        seen = mbtn_test_sample(&lx, &ly);
        TKEY_CHECK(seen == 0, "keys held as the keyboard closed reached the game (0x%x)", seen);
        tkey_event(SDL_SCANCODE_X, SDLK_X, SDL_KMOD_NONE, false, false);
        tkey_event(SDL_SCANCODE_DOWN, SDLK_DOWN, SDL_KMOD_NONE, false, false);
        (void)mbtn_test_sample(&lx, &ly);
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);

        /* A Windows input method composing: Backspace still edits, a bound key does not act, and
         * Esc, Enter and Tab do not end the entry. (X11's XIM sends no key-down for a key it takes.) */
        SDL_Event edit = { .edit = { .type = SDL_EVENT_TEXT_EDITING, .text = "k" } };
        SDL_PushEvent(&edit);
        tkey_mod_event(SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, SDL_KMOD_NONE, true);
        tkey_mod_event(SDL_SCANCODE_BACKSPACE, SDLK_BACKSPACE, SDL_KMOD_NONE, false);
        tkey_set(SDL_SCANCODE_X, true); tkey_set(SDL_SCANCODE_X, false);
        tkey_mod_event(SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, true);
        tkey_mod_event(SDL_SCANCODE_ESCAPE, SDLK_ESCAPE, SDL_KMOD_NONE, false);
        tkey_mod_event(SDL_SCANCODE_RETURN, SDLK_RETURN, SDL_KMOD_NONE, true);
        tkey_mod_event(SDL_SCANCODE_RETURN, SDLK_RETURN, SDL_KMOD_NONE, false);
        edit.edit.text = "";
        SDL_PushEvent(&edit);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant composing[] = { { SDL3VK_KEY_BACKSPACE, 0 } };
        TKEY_CHECK(tkey_queued("ime composing (editing keys during a composition)", composing, 1), "see above");

        /* X11 AltGr (SDL_KMOD_MODE), as Windows' Ctrl+Alt: the AltGr character types. */
        tkey_mod_event(SDL_SCANCODE_Q, SDLK_Q, SDL_KMOD_MODE, true);
        tkey_text("@");
        tkey_mod_event(SDL_SCANCODE_Q, SDLK_Q, SDL_KMOD_NONE, false);
        (void)mbtn_test_sample(&lx, &ly);
        const TkeyWant altgr[] = { { SDL3VK_KEY_TEXT, '@' } };
        TKEY_CHECK(tkey_queued("x11 altgr (key-down with MODE, text)", altgr, 1), "see above");

        /* A dialog handing the claim straight to the keyboard keeps what is queued. */
        sdl3vk_set_text_claim(SDL3VK_TEXT_DIALOG);
        tkey_mod_event(SDL_SCANCODE_UP, SDLK_UP, SDL_KMOD_NONE, true);
        tkey_mod_event(SDL_SCANCODE_UP, SDLK_UP, SDL_KMOD_NONE, false);
        (void)mbtn_test_sample(&lx, &ly);
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        const TkeyWant handed[] = { { SDL3VK_KEY_UP, 0 } };
        TKEY_CHECK(tkey_queued("dialog to keyboard claim", handed, 1), "see above");
    }
    sdl3vk_set_text_claim(0);
    nk_input_profile_init_default(&s_input_profile);

    /* Typed text: each well-formed UTF-8 character is one SDL3VK_KEY_TEXT. A lead byte cut
     * short, a stray continuation byte, an overlong form, a surrogate and a value past
     * U+10FFFF queue nothing, and the byte that cut a sequence short is read on its own. */
    {
        static const struct { const char *in; int n; uint32_t cp[3]; } texts[] = {
            { "a\xC3\xA9\xE2\x82\xAC", 3, { 0x61u, 0xE9u, 0x20ACu } },
            { "\xF0\x9F\x98\x80", 1, { 0x1F600u } },
            { "\xC3" "A", 1, { 0x41u } },
            { "\xE2\x82" "B", 1, { 0x42u } },
            { "\x80" "E", 1, { 0x45u } },
            { "\xC0\x80" "C", 1, { 0x43u } },
            { "\xE0\x80\xAF", 0, { 0u } },
            { "\xED\xA0\x80" "D", 1, { 0x44u } },
            { "\xF4\x90\x80\x80", 0, { 0u } },
        };
        Sdl3VkKeyEvent kev[8];
        while (sdl3vk_take_key_events(kev, 8) > 0) {}
        for (size_t t = 0; t < sizeof texts / sizeof texts[0]; t++) {
            queue_text_utf8(texts[t].in);
            const int n = sdl3vk_take_key_events(kev, 8);
            int same = n == texts[t].n;
            for (int i = 0; same && i < n; i++)
                same = kev[i].key == SDL3VK_KEY_TEXT && kev[i].codepoint == texts[t].cp[i];
            TKEY_CHECK(same, "text case %u queued %d character(s), first U+%04X (want %d, U+%04X)",
                       (unsigned)t, n, n > 0 ? (unsigned)kev[0].codepoint : 0u, texts[t].n,
                       (unsigned)texts[t].cp[0]);
        }
    }

    /* Enter (#4003): a physical keyboard's Enter stays ENTER, which the keyboard judges;
     * while the system screen keyboard is shown (Android's soft keyboard, which sends its Enter
     * or Done as SDLK_RETURN), Enter and keypad Enter finish the field (DONE). Its HIDDEN event
     * gives the physical meaning back. Through the real poll, with SDL's own keyboard events. */
    {
        static const struct { int shown; SDL_Keycode key; SDL_Scancode sc; int want; } enters[] = {
            { 0, SDLK_RETURN,   SDL_SCANCODE_RETURN,   SDL3VK_KEY_ENTER },
            { 0, SDLK_KP_ENTER, SDL_SCANCODE_KP_ENTER, SDL3VK_KEY_ENTER },
            { 1, SDLK_RETURN,   SDL_SCANCODE_RETURN,   SDL3VK_KEY_DONE },
            { 1, SDLK_KP_ENTER, SDL_SCANCODE_KP_ENTER, SDL3VK_KEY_DONE },
            { 1, SDLK_TAB,      SDL_SCANCODE_TAB,      SDL3VK_KEY_TAB },
            { 0, SDLK_RETURN,   SDL_SCANCODE_RETURN,   SDL3VK_KEY_ENTER },
        };
        Sdl3VkKeyEvent kev[8];
        sdl3vk_set_text_claim(1);
        for (size_t t = 0; t < sizeof enters / sizeof enters[0]; t++) {
            SDL_Event ev;
            SDL_zero(ev);
            ev.type = enters[t].shown ? SDL_EVENT_SCREEN_KEYBOARD_SHOWN
                                      : SDL_EVENT_SCREEN_KEYBOARD_HIDDEN;
            SDL_PushEvent(&ev);
            SDL_zero(ev);
            ev.type = SDL_EVENT_KEY_DOWN;
            ev.key.key = enters[t].key;
            ev.key.scancode = enters[t].sc;
            ev.key.down = true;
            SDL_PushEvent(&ev);
            ev.type = SDL_EVENT_KEY_UP;
            ev.key.down = false;
            SDL_PushEvent(&ev);
            (void)mbtn_test_sample(&lx, &ly);
            const int n = sdl3vk_take_key_events(kev, 8);
            TKEY_CHECK(n == 1 && kev[0].key == enters[t].want,
                       "Enter case %u (screen keyboard %s) queued %d key(s), first %d (want %d)",
                       (unsigned)t, enters[t].shown ? "shown" : "hidden", n,
                       n > 0 ? kev[0].key : -1, enters[t].want);
        }
        sdl3vk_set_text_claim(0);
        (void)mbtn_test_sample(&lx, &ly);
        s_screen_keyboard_shown = 0;
    }

    s_key_state_fn = NULL;
    memset(s_text_keys, 0, sizeof s_text_keys);
    s_key_head = 0;
    s_key_count = 0;
    sdl3vk_reset_input_profile();
    nk_input_gate_init(&s_gate);
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    if (ok) printf("text_keys_selftest: OK\n");
    return ok;
}
#undef TKEY_CHECK

/* ---- input across a held pump (#4335); no Vulkan needed ---------------------------------
 * Drives the real poll (poll_input) through a pump the window system holds: the inside seam
 * reports the hold from inside the pump, as SDL's live-resize expose does, and changes what the
 * system and SDL report "during" it. A key or click released during the hold is not held
 * afterwards, one still down across it is still held, and an ordinary pump leaves a click to
 * its own release event. The SDL leg (Windows' real move/size loop) is not driven here. */
#define HOLD_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "held_pump_input_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static SDL_MouseButtonFlags s_hold_test_system_buttons;
static SDL_Scancode s_hold_test_release_key = SDL_SCANCODE_UNKNOWN;

static SDL_MouseButtonFlags hold_test_system_buttons(void) { return s_hold_test_system_buttons; }

static void hold_test_inside_held_pump(void) {
    pump_note_held();
    /* SDL saw this key's release while the system held the thread. */
    if (s_hold_test_release_key != SDL_SCANCODE_UNKNOWN) s_tkey_state[s_hold_test_release_key] = false;
}

/* One poll whose pump the window system holds, then one game sample. */
static uint32_t hold_test_held_sample(uint8_t *lx, uint8_t *ly) {
    s_pump_test_inside_fn = hold_test_inside_held_pump;
    const uint32_t seen = mbtn_test_sample(lx, ly);
    s_pump_test_inside_fn = NULL;
    return seen;
}

static int sdl3vk_held_pump_input_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        fprintf(stderr, "held_pump_input_selftest: SDL events unavailable: %s\n", SDL_GetError());
        return 0;
    }
    const char *tmp_profile = "selftest_held_pump_profile.json";
    char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
    const uint32_t cross = NK_PSP_BTN_CROSS_BIT;
    uint8_t lx, ly;
    uint32_t seen;
    NkInputProfile custom;
    memset(s_tkey_state, 0, sizeof s_tkey_state);
    s_key_state_fn = tkey_state;
    s_mouse_buttons_fn = hold_test_system_buttons;
    s_aim_relative_mode = aim_test_grab;
    s_mouse_held = 0;
    /* The default keys (x is Cross), and the right button bound to R. */
    nk_input_profile_init_default(&custom);
    custom.psp_keys[NK_PSP_BTN_RTRIGGER].secondary = NK_HOST_KEY_MOUSE_RIGHT;
    HOLD_CHECK(nk_input_profile_save(&custom, tmp_profile, diag, sizeof(diag)) == NK_OK,
               "profile save failed: %s", diag);
    profile_test_setenv("NK_INPUT_PROFILE", tmp_profile);
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    (void)mbtn_test_sample(&lx, &ly);
    const uint32_t rbit = NK_PSP_BTN_RTRIGGER_BIT;

    /* A key held as the hold begins and released during it. */
    tkey_set(SDL_SCANCODE_X, true);
    (void)mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(mbtn_test_sample(&lx, &ly) & cross, "x held before the hold is not Cross");
    s_hold_test_release_key = SDL_SCANCODE_X;
    (void)hold_test_held_sample(&lx, &ly);
    s_hold_test_release_key = SDL_SCANCODE_UNKNOWN;
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(!(seen & cross), "x released during the hold is still Cross (0x%x)", seen);

    /* A key held across the whole hold. */
    tkey_set(SDL_SCANCODE_X, true);
    (void)mbtn_test_sample(&lx, &ly);
    (void)hold_test_held_sample(&lx, &ly);
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(seen & cross, "x held across the hold is no longer Cross (0x%x)", seen);
    tkey_set(SDL_SCANCODE_X, false);
    (void)mbtn_test_sample(&lx, &ly);

    /* A click held as the hold begins whose release the system's loop took for itself. */
    mbtn_test_button(SDL_BUTTON_RIGHT, true);
    (void)mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(mbtn_test_sample(&lx, &ly) & rbit, "right held before the hold is not R");
    s_hold_test_system_buttons = 0;
    (void)hold_test_held_sample(&lx, &ly);
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(!(seen & rbit), "right released during the hold is still R (0x%x)", seen);

    /* A click held across the whole hold. */
    mbtn_test_button(SDL_BUTTON_RIGHT, true);
    (void)mbtn_test_sample(&lx, &ly);
    s_hold_test_system_buttons = SDL_BUTTON_RMASK;
    (void)hold_test_held_sample(&lx, &ly);
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(seen & rbit, "right held across the hold is no longer R (0x%x)", seen);

    /* An ordinary pump does not ask the system: the click waits for its own release event. */
    s_hold_test_system_buttons = 0;
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(seen & rbit, "an ordinary pump let go of a held click (0x%x)", seen);
    mbtn_test_button(SDL_BUTTON_RIGHT, false);
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(!(seen & rbit), "right released is still R (0x%x)", seen);

    /* A hold that ends inside a wait (the pause screen's, a minimised window's) owes its repair
     * to the next poll, whose own pump starts unheld. */
    mbtn_test_button(SDL_BUTTON_RIGHT, true);
    (void)mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(mbtn_test_sample(&lx, &ly) & rbit, "right held before a hold in a wait is not R");
    s_hold_test_system_buttons = 0;
    s_pump_test_inside_fn = hold_test_inside_held_pump;
    sdl3vk_wait_events(1u);
    s_pump_test_inside_fn = NULL;
    seen = mbtn_test_sample(&lx, &ly);
    HOLD_CHECK(!(seen & rbit), "right released during a hold inside a wait is still R (0x%x)", seen);

    profile_test_setenv("NK_INPUT_PROFILE", NULL);
    profile_test_use_defaults();
    remove(tmp_profile);
    s_key_state_fn = NULL;
    s_mouse_buttons_fn = NULL;
    s_pump_test_inside_fn = NULL;
    sdl3vk_reset_input_profile();
    s_aim_relative_mode = aim_relative_mode_default;
    s_mouse_captured = false;
    s_mouse_held = 0;
    nk_input_gate_init(&s_gate);
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    if (ok) printf("held_pump_input_selftest: OK\n");
    return ok;
}
#undef HOLD_CHECK

/* ---- the registered watch sees SDL's live-resize expose (#4335); no Vulkan needed --------
 * A hidden SDL window stands in for the game's. Exposes are pushed from inside a poll's pump,
 * and SDL hands each to the registered watch as it is pushed, as it hands the live-resize expose
 * on during Windows' move/size loop: an ordinary expose and another window's are not a hold, this
 * window's is, and the observer hears enter, held, leave in that order with the pump marked held
 * when it leaves. Windows' real move/size loop is not driven here. */
static char s_watch_test_order[8];
static int s_watch_test_n;
static int s_watch_test_held_at_leave;
static int s_watch_test_ignored_ok;

static void watch_test_note(char c) {
    if (s_watch_test_n < (int)sizeof s_watch_test_order - 1) s_watch_test_order[s_watch_test_n++] = c;
}
static void watch_test_enter(void) { watch_test_note('E'); }
static void watch_test_held(void) { watch_test_note('H'); }
static void watch_test_leave(void) {
    watch_test_note('L');
    s_watch_test_held_at_leave = s_pump_held;
}

static void watch_test_push_expose(SDL_WindowID id, Sint32 data1) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = SDL_EVENT_WINDOW_EXPOSED;
    ev.window.windowID = id;
    ev.window.data1 = data1;
    (void)SDL_PushEvent(&ev);
}

static int SDLCALL watch_test_push_elsewhere(void *data) {
    watch_test_push_expose(*(const SDL_WindowID *)data, 1);
    return 0;
}

static void watch_test_inside(void) {
    SDL_WindowID id = SDL_GetWindowID(s_win);
    watch_test_push_expose(id, 0);        /* an ordinary expose */
    watch_test_push_expose(id + 1000u, 1); /* another window's live resize */
    /* This window's live resize, pushed by another thread: SDL runs the watch on that thread,
     * which is not the pumping one, so it must change nothing. */
    SDL_Thread *const other = SDL_CreateThread(watch_test_push_elsewhere, "hold watch pusher", &id);
    if (other) SDL_WaitThread(other, NULL);
    else fprintf(stderr, "held_pump_watch_selftest: could not start the pushing thread: %s\n", SDL_GetError());
    s_watch_test_ignored_ok = other && !s_pump_held && s_watch_test_n == 1;
    watch_test_push_expose(id, 1);        /* this window's live resize */
}

static void watch_test_reset(void) {
    s_watch_test_n = 0;
    memset(s_watch_test_order, 0, sizeof s_watch_test_order);
    s_watch_test_held_at_leave = 0;
    s_watch_test_ignored_ok = 0;
}

#ifdef _WIN32
static HWND s_watch_test_hwnd, s_watch_test_other_hwnd;
static int s_watch_test_markers, s_watch_test_held_at_entry;

static bool SDLCALL watch_test_count_markers(void *userdata, SDL_Event *ev) {
    const SDL_WindowID *id = userdata;
    if (ev->type == SDL_EVENT_WINDOW_EXPOSED && ev->window.data1 == 1 && ev->window.windowID == *id)
        s_watch_test_markers++;
    return true;
}

static void watch_test_inside_native(void) {
    SendMessageW(s_watch_test_other_hwnd, WM_ENTERSIZEMOVE, 0, 0);
    SendMessageW(s_watch_test_other_hwnd, WM_EXITSIZEMOVE, 0, 0);
    s_watch_test_ignored_ok = !s_pump_held && s_watch_test_n == 1;
    SendMessageW(s_watch_test_hwnd, WM_ENTERSIZEMOVE, 0, 0);
    s_watch_test_held_at_entry = s_pump_held && strcmp(s_watch_test_order, "EH") == 0;
    SendMessageW(s_watch_test_hwnd, WM_EXITSIZEMOVE, 0, 0);
}

/* Send the two native notifications back to back, during the real pump bracket. No expose
 * is injected: SDL must call the installed hook on entry, before the matching exit is sent. */
static int watch_test_short_win32_hold(void) {
    s_watch_test_hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(s_win),
                                             SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    if (!s_watch_test_hwnd) {
        printf("held_pump_native_selftest: SKIP: SDL video is not using a Win32 window\n");
        return 1;
    }
    SDL_Window *other = SDL_CreateWindow("hold watch other window", 64, 64, SDL_WINDOW_HIDDEN);
    if (!other) {
        fprintf(stderr, "held_pump_native_selftest: could not create the other window: %s\n", SDL_GetError());
        return 0;
    }
    s_watch_test_other_hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(other),
                                                   SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    SDL_WindowID id = SDL_GetWindowID(s_win);
    int ok = 0;
    if (s_watch_test_other_hwnd && SDL_AddEventWatch(watch_test_count_markers, &id)) {
        watch_test_reset();
        s_watch_test_markers = s_watch_test_held_at_entry = 0;
        s_pump_test_inside_fn = watch_test_inside_native;
        int quit = 0;
        poll_input(&quit);
        s_pump_test_inside_fn = NULL;
        SDL_RemoveEventWatch(watch_test_count_markers, &id);
        ok = s_watch_test_ignored_ok && s_watch_test_held_at_entry && s_watch_test_held_at_leave &&
             strcmp(s_watch_test_order, "EHL") == 0 && s_watch_test_markers == 0;
        if (!ok)
            fprintf(stderr, "held_pump_native_selftest: want only the game's native entry, no expose "
                            "(other ignored=%d, held at entry=%d, order=%s, held at leave=%d, markers=%d)\n",
                    s_watch_test_ignored_ok, s_watch_test_held_at_entry, s_watch_test_order,
                    s_watch_test_held_at_leave, s_watch_test_markers);
    } else {
        fprintf(stderr, "held_pump_native_selftest: could not set up native hold checks: %s\n", SDL_GetError());
    }
    SDL_DestroyWindow(other);
    if (ok) printf("held_pump_native_selftest: OK (entry reported without an expose)\n");
    return ok;
}
#endif

static int sdl3vk_held_pump_watch_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        printf("held_pump_watch_selftest: SKIP: SDL video unavailable: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *const w = SDL_CreateWindow("held pump watch selftest", 64, 64, SDL_WINDOW_HIDDEN);
    if (!w) {
        printf("held_pump_watch_selftest: SKIP: no SDL window: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return 1;
    }
    SDL_Window *const saved_win = s_win;
    s_win = w;
    s_hold_test_system_buttons = 0;
    s_mouse_buttons_fn = hold_test_system_buttons;
    sdl3vk_set_pump_observer(watch_test_enter, watch_test_held, watch_test_leave);
#ifdef _WIN32
    ok = watch_test_short_win32_hold();
#endif
    watch_test_reset();
    s_pump_test_inside_fn = watch_test_inside;
    int quit = 0;
    poll_input(&quit);
    s_pump_test_inside_fn = NULL;
    sdl3vk_set_pump_observer(NULL, NULL, NULL);
    if (!s_watch_test_ignored_ok) {
        fprintf(stderr, "held_pump_watch_selftest: an ordinary expose, another window's, or one another "
                        "thread pushed marked the pump held\n");
        ok = 0;
    }
    if (strcmp(s_watch_test_order, "EHL") != 0 || !s_watch_test_held_at_leave) {
        fprintf(stderr, "held_pump_watch_selftest: the watch did not report this window's live-resize "
                        "expose before leave (order %s, held at leave %d)\n",
                s_watch_test_order, s_watch_test_held_at_leave);
        ok = 0;
    }
    pump_remove_hold_observers();
    s_win = saved_win;
    SDL_DestroyWindow(w);
    s_mouse_buttons_fn = NULL;
    s_mouse_held = 0;
    s_pump_input_repair_owed = 0;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (ok) printf("held_pump_watch_selftest: OK\n");
    return ok;
}

/* ---- the app left and came back, as Android's SDL tells it (#5929); no Vulkan needed ---------
 * SDL's own entry points send the events: SDL_SendAppEvent calls the watches with the time 0 and
 * queues nothing. A hidden window stands in for the game's, so the window's real watch takes them.
 * MUTANT: drop app_edge_watch from pump_hold_watch -- nothing is seen and every case fails. */
static void app_test_leave(void) {
    SDL_OnApplicationWillEnterBackground();
    SDL_OnApplicationDidEnterBackground();
}
static void app_test_return(void) {
    SDL_OnApplicationWillEnterForeground();
    SDL_OnApplicationDidEnterForeground();
}

#define APP_TEST_AWAY_MS 20u
#define APP_TEST_AWAY_NS (APP_TEST_AWAY_MS * 1000000ull)
static uint64_t s_app_test_back_ns;   /* just before the return is sent */

/* Android's pump while the app is away: the edges come inside it, with the wait between them. */
static void app_test_trip(void) {
    app_test_leave();
    SDL_Delay(APP_TEST_AWAY_MS);
    s_app_test_back_ns = SDL_GetTicksNS();
    app_test_return();
}
static void app_test_trip_quick(void) {
    app_test_leave();
    app_test_return();
}
static void app_test_two_trips(void) {
    app_test_trip();
    SDL_Delay(APP_TEST_AWAY_MS);
    app_test_trip();
}
static void app_test_leave_and_close(void) {
    SDL_Event quit;
    SDL_zero(quit);
    quit.type = SDL_EVENT_QUIT;
    app_test_leave();
    SDL_Delay(APP_TEST_AWAY_MS);
    (void)SDL_PushEvent(&quit);
}

/* One poll with `inside` run in its pump; 0 when the window is asked to close. */
static int app_test_poll(void (*inside)(void)) {
    int quit = 0;
    s_pump_test_inside_fn = inside;
    poll_input(&quit);
    s_pump_test_inside_fn = NULL;
    return !quit;
}

static int SDLCALL app_test_leave_elsewhere(void *unused) {
    (void)unused;
    SDL_OnApplicationDidEnterBackground();
    return 0;
}

static void app_test_queue_edge(Uint32 type, uint64_t ns) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    ev.common.timestamp = ns;
    (void)SDL_PushEvent(&ev);
}

#define APP_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "app_edges_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)

static int sdl3vk_app_edges_selftest(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_VIDEO)) {
        printf("app_edges_selftest: SKIP: SDL video unavailable: %s\n", SDL_GetError());
        return 1;
    }
    SDL_Window *const w = SDL_CreateWindow("app edges selftest", 64, 64, SDL_WINDOW_HIDDEN);
    if (!w) {
        printf("app_edges_selftest: SKIP: no SDL window: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        return 1;
    }
    SDL_Window *const saved_win = s_win;
    s_win = w;
    SrAwayPeriod p[40];
    (void)app_test_poll(NULL);   /* installs the watch */
    (void)sdl3vk_take_pause_request();
    (void)sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(s_pump_watch_added, "the window's watch was not added");

    /* Android's usual trip: the pump that sees the app leave returns, the next one waits. The
     * game may go on in between (a game with thread switching off), so the trip is reported. */
    const uint64_t before_ns = SDL_GetTicksNS();
    app_test_leave();
    const uint64_t left_ns = SDL_GetTicksNS();
    APP_CHECK(!SDL_HasEvents(SDL_EVENT_TERMINATING, SDL_EVENT_DID_ENTER_FOREGROUND),
              "SDL queued the background events; this check must send them to the watch alone");
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded() && sdl3vk_window_minimized() && s_surface_lost &&
              sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_BACKGROUND,
              "leaving the app did not start the pause");
    APP_CHECK(sdl3vk_take_away_periods(p, 40u) == 0u, "a trip was reported before its end");
    SDL_Delay(APP_TEST_AWAY_MS);
    const uint64_t back_ns = SDL_GetTicksNS();
    app_test_return();
    (void)app_test_poll(NULL);
    unsigned n = sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(!sdl3vk_app_backgrounded() && !sdl3vk_window_minimized() && n == 1u &&
              p[0].start_ns >= before_ns && p[0].start_ns <= left_ns && p[0].end_ns >= back_ns &&
              p[0].end_ns <= SDL_GetTicksNS(),
              "a trip over two polls gave %u period(s), not one from the leaving to the return", n);

    /* The whole trip inside one pump, and two of them: the time between the two is not away. */
    (void)app_test_poll(app_test_trip);
    n = sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(!sdl3vk_app_backgrounded() && n == 1u && p[0].end_ns >= s_app_test_back_ns &&
              p[0].end_ns - p[0].start_ns >= APP_TEST_AWAY_NS &&
              sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
              "a trip inside one poll gave %u period(s) (want one, and no request left)", n);
    (void)app_test_poll(app_test_two_trips);
    n = sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(!sdl3vk_app_backgrounded() && n == 2u &&
              p[1].start_ns - p[0].end_ns >= APP_TEST_AWAY_NS && p[1].start_ns > p[0].end_ns,
              "two trips in one poll gave %u period(s), not two with the gap between them", n);

    /* A return that never came: the next one ends the one trip that began first. */
    app_test_leave();
    const uint64_t first_ns = SDL_GetTicksNS();
    (void)app_test_poll(NULL);
    SDL_OnApplicationWillEnterForeground();
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded(), "the app counted as back before it was in front");
    app_test_leave();
    SDL_Delay(APP_TEST_AWAY_MS);
    app_test_return();
    (void)app_test_poll(NULL);
    n = sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(!sdl3vk_app_backgrounded() && n == 1u && p[0].start_ns <= first_ns &&
              p[0].end_ns - p[0].start_ns >= APP_TEST_AWAY_NS,
              "leaving twice with one return gave %u period(s), not one from the first", n);

    /* Closed while away, in the poll that saw the app leave and in a later one: the hold ends,
     * nothing is drawn, and the time away is reported once.
     * MUTANT: return s_app_background alone from sdl3vk_app_backgrounded -- the hold never ends. */
    for (int later = 0; later < 2; later++) {
        int open;
        if (later) {
            app_test_leave();
            open = app_test_poll(NULL);
            SDL_Event quit;
            SDL_zero(quit);
            quit.type = SDL_EVENT_QUIT;
            SDL_Delay(APP_TEST_AWAY_MS);
            (void)SDL_PushEvent(&quit);
            APP_CHECK(open && sdl3vk_app_backgrounded(), "the app was not away before it was closed");
            open = app_test_poll(NULL);
        } else {
            open = app_test_poll(app_test_leave_and_close);
        }
        n = sdl3vk_take_away_periods(p, 40u);
        APP_CHECK(!open && !sdl3vk_app_backgrounded() && sdl3vk_window_minimized() && n == 1u &&
                  p[0].end_ns - p[0].start_ns >= APP_TEST_AWAY_NS,
                  "closed while away (%s): open=%d held=%d periods=%u (want 0, 0, 1)",
                  later ? "a later poll" : "the same poll", open, sdl3vk_app_backgrounded(), n);
        (void)app_test_poll(NULL);
        APP_CHECK(sdl3vk_take_away_periods(p, 40u) == 0u, "the time away was reported twice");
        s_quit_requested = 0;
        app_test_return();
        (void)app_test_poll(NULL);
        APP_CHECK(!sdl3vk_app_backgrounded() && sdl3vk_take_away_periods(p, 40u) == 0u,
                  "a return after the close reported the time away again");
        (void)sdl3vk_take_pause_request();
    }

    /* Leaving with the pause menu open: the menu stays, no second pause is asked for, and it gets
     * no key pressed while away, only the ones before and after. */
    PauseTestSink sink = {0, 0, 0, 0};
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    pause_test_key(SDLK_ESCAPE, false);
    SDL_Delay(1);
    app_test_leave();
    SDL_Delay(1);
    pause_test_back(false);
    SDL_Delay(1);
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded() && sdl3vk_input_claimed() && sink.escapes == 1 &&
              sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
              "leaving with the menu open: it got %d Back presses (want 1), or a pause was asked for",
              sink.escapes);
    pause_test_back(false);
    SDL_Delay(1);
    app_test_return();
    SDL_Delay(1);
    pause_test_back(false);
    (void)app_test_poll(NULL);
    APP_CHECK(!sdl3vk_app_backgrounded() && sdl3vk_input_claimed() && sink.escapes == 2 &&
              sdl3vk_take_away_periods(p, 40u) == 1u,
              "the menu has %d Back presses after the return (want 2)", sink.escapes);
    sdl3vk_set_input_claim(NULL, NULL);

    /* And with a game's keyboard dialog open: Back pressed while away does not cancel it. */
    Sdl3VkKeyEvent key;
    sdl3vk_set_text_claim(1);
    app_test_leave();
    SDL_Delay(1);
    pause_test_back(false);
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded() && sdl3vk_take_key_events(&key, 1) == 0,
              "a key pressed while away reached the game's dialog");
    app_test_return();
    (void)app_test_poll(NULL);
    APP_CHECK(!sdl3vk_app_backgrounded() && sdl3vk_take_away_periods(p, 40u) == 1u,
              "the trip with a dialog open was not reported once");
    sdl3vk_set_text_claim(0);
    (void)sdl3vk_take_pause_request();

    /* An SDL that also queues the events: the watch and the queue give one trip, also when a
     * later event is read before the queued copies.
     * MUTANT: drop the s_app_edge_taken_ns check -- the copies are a second trip. */
    const uint64_t t = SDL_GetTicksNS();
    pause_test_key(SDLK_A, false);
    app_test_queue_edge(SDL_EVENT_WILL_ENTER_BACKGROUND, t + 1u);
    app_test_queue_edge(SDL_EVENT_DID_ENTER_FOREGROUND, t + 2u);
    app_test_queue_edge(SDL_EVENT_DID_ENTER_BACKGROUND, t + 3u);
    SDL_Delay(1);
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded(), "the second of two queued trips was lost");
    app_test_queue_edge(SDL_EVENT_DID_ENTER_FOREGROUND, 0u);
    (void)app_test_poll(NULL);
    (void)sdl3vk_take_away_periods(p, 40u);
    pause_test_key(SDLK_A, false);
    app_test_queue_edge(SDL_EVENT_WILL_ENTER_BACKGROUND, s_poll_end_ns + 1u);
    app_test_queue_edge(SDL_EVENT_DID_ENTER_FOREGROUND, s_poll_end_ns + 2u);
    (void)app_test_poll(NULL);
    n = sdl3vk_take_away_periods(p, 40u);
    APP_CHECK(!sdl3vk_app_backgrounded() && n == 1u, "a trip told twice gave %u period(s)", n);

    /* The events may come on another thread; only the next poll acts on them. */
    SDL_Thread *const other = SDL_CreateThread(app_test_leave_elsewhere, "app edge sender", NULL);
    APP_CHECK(other != NULL, "could not start the sending thread: %s", SDL_GetError());
    if (other) SDL_WaitThread(other, NULL);
    APP_CHECK(!s_app_background, "the watch changed the presenter from another thread");
    (void)app_test_poll(NULL);
    APP_CHECK(!other || sdl3vk_app_backgrounded(), "an event from another thread was lost");
    app_test_return();
    (void)app_test_poll(NULL);
    (void)sdl3vk_take_away_periods(p, 40u);

    /* More trips than the record holds: the state after the last one is right, and no time away
     * is lost. */
    uint64_t away_ns = 0;
    for (int i = 0; i < 40; i++) {
        app_test_leave();
        const uint64_t from = SDL_GetTicksNS();
        SDL_DelayNS(100000u);
        away_ns += SDL_GetTicksNS() - from;
        app_test_return();
    }
    (void)app_test_poll(NULL);
    n = sdl3vk_take_away_periods(p, 40u);
    uint64_t told_ns = 0;
    for (unsigned i = 0; i < n; i++) told_ns += p[i].end_ns - p[i].start_ns;
    APP_CHECK(!sdl3vk_app_backgrounded() && n == APP_EDGE_CAP / 2u && told_ns >= away_ns,
              "40 trips without a poll: %u periods, %llu of %llu ns away", n,
              (unsigned long long)told_ns, (unsigned long long)away_ns);
    for (int i = 0; i < 40; i++) app_test_trip_quick();
    app_test_leave();
    (void)app_test_poll(NULL);
    APP_CHECK(sdl3vk_app_backgrounded(), "leaving after more trips than the record holds was lost");

    app_edges_reset();
    pump_remove_hold_observers();
    s_win = saved_win;
    SDL_DestroyWindow(w);
    (void)sdl3vk_take_away_periods(p, 40u);
    nk_input_gate_init(&s_gate);
    s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    s_app_background = 0;
    s_app_away_since_ns = 0;
    s_surface_lost = 0;
    s_surface_proven = 0;
    s_button_pulse = s_pad_pulse = 0;
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    if (ok) printf("app_edges_selftest: OK\n");
    return ok;
}
#undef APP_CHECK

/* ---- touch controls selftest (#3444 stage 5, #360); no Vulkan needed --------------------
 * Drives the real event path (poll_input) with pushed finger events. A desktop build routes no
 * finger to the touch controls, so a tap on the Cross zone presses nothing. With the routing
 * on, as on Android: a touch SDL makes up from a mouse or a pen presses nothing; a tap shorter
 * than one poll is a press; a finger that stays down holds its button until its UP; a stick
 * finger moves the stick and a cancel centres it; a focus loss, the background, the overlay
 * and the on-screen keyboard each let go of every finger; under SR_PADSCRIPT no finger
 * reaches the game; and a game controller that connects or is used hides the pad until the next
 * touch (#5860), while a keyboard or a TV remote that SDL opens as a gamepad leaves touch on
 * (#4211). No
 * window is open, so the mapping takes the PSP screen's shape. */
#define TOUCH_CHECK(cond, ...) do { if (!(cond)) { \
    fprintf(stderr, "touch_controls_selftest: " __VA_ARGS__); fputc('\n', stderr); ok = 0; } } while (0)
/* A point `h` window heights from the left or the right edge, on the PSP screen's shape. */
#define TOUCH_TEST_FROM_LEFT(h)  ((h) / NK_TOUCH_DEFAULT_ASPECT)
#define TOUCH_TEST_FROM_RIGHT(h) (1.0f - (h) / NK_TOUCH_DEFAULT_ASPECT)

static void touch_test_finger(SDL_EventType type, SDL_TouchID touch, SDL_FingerID finger,
                              float x, float y) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    ev.tfinger.touchID = touch;
    ev.tfinger.fingerID = finger;
    ev.tfinger.x = x;
    ev.tfinger.y = y;
    SDL_PushEvent(&ev);
}

static int touch_test_menu_tap(SDL_TouchID screen, float x, float y) {
    uint8_t lx, ly;
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 26, x, y);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 26, x, y);
    (void)mbtn_test_sample(&lx, &ly);
    return sdl3vk_take_pause_request();
}

static void touch_test_app_event(SDL_EventType type);

/* A game's question and save list by touch (#5933): real SDL finger events over a presented
 * picture, down to what the queue hands the dialog. A target answers on the lift, once; sliding
 * off, a tap beside, a finger from before the picture, a second finger, a mouse, a pen and a
 * scripted run answer nothing; a long list scrolls; a turned or resized window waits for its next
 * picture. No window is open. */
static int dialog_touch_keys(const char *what, int key, int value, uint64_t question) {
    Sdl3VkKeyEvent ev[KEY_QUEUE_CAP];
    uint8_t lx, ly;
    const uint32_t seen = mbtn_test_sample(&lx, &ly);
    const int n = sdl3vk_take_key_events(ev, KEY_QUEUE_CAP);
    const int want = key != SDL3VK_KEY_NONE;
    /* A drag queues each row it passes; the last one is where the list ends up. */
    if (seen == 0u && (key == SDL3VK_KEY_DIALOG_SCROLL ? n >= 1 : n == want) &&
        (!want || (ev[n - 1].key == key && (int)ev[n - 1].codepoint == value && ev[n - 1].field == question)))
        return 1;
    fprintf(stderr, "touch_controls_selftest: %s gave %d events, the last %d/%d on question %u, and pad 0x%x\n",
            what, n, n ? ev[n - 1].key : 0, n ? (int)ev[n - 1].codepoint : 0,
            n ? (unsigned)ev[n - 1].field : 0u, seen);
    return 0;
}

static int touch_test_dialog(SDL_TouchID screen) {
    int ok = 1;
    const int saved_lost = s_surface_lost;
    const float yes_x = 350.f / 1000, no_x = 650.f / 1000, by = 520.f / 600, beside = 500.f / 1000;
    DialogHitMap ask = { .question = 7, .button = {{250, 500, 450, 540}, {550, 500, 750, 540}} };
    DialogHitMap list = { .question = 8, .rows = 20, .shown = SAVELIST_PAGE_ROWS };
    for (int i = 0; i < SAVELIST_PAGE_ROWS; i++) {
        const int r[4] = { 200, 100 + 50 * i, 800, 140 + 50 * i };
        memcpy(list.row[i], r, sizeof r);
    }
#define DOWN(id, x, y) touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, id, x, y)
#define MOVE(id, x, y) touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, id, x, y)
#define UP(id, x, y) touch_test_finger(SDL_EVENT_FINGER_UP, screen, id, x, y)
#define ROW_Y(i) ((120.f + 50.f * (i)) / 600)
#define NOTHING(what) (ok &= dialog_touch_keys(what, SDL3VK_KEY_NONE, 0, 0))
#define TAPPED(what, t, q) (ok &= dialog_touch_keys(what, SDL3VK_KEY_DIALOG_TAP, t, q))
#define SCROLLED(what, r) (ok &= dialog_touch_keys(what, SDL3VK_KEY_DIALOG_SCROLL, r, 8))
    s_surface_lost = 0;
    s_dialog_shown.width = 0;
    sdl3vk_set_text_claim(SDL3VK_TEXT_DIALOG);

    /* Down before the question's first picture, lifted on its Yes. */
    DOWN(1, yes_x, by);
    NOTHING("a finger before the question");
    dialog_presented(&ask, 1000, 600, s_swapchain_gen);
    UP(1, yes_x, by);
    NOTHING("the lift of a finger from before the question");
    /* The same with its down still queued as the picture is shown. */
    {
        SDL_Event ev;
        SDL_zero(ev);
        ev.type = SDL_EVENT_FINGER_DOWN;
        ev.common.timestamp = s_dialog_shown.shown_ns - 1u;
        ev.tfinger.touchID = screen;
        ev.tfinger.fingerID = 1;
        ev.tfinger.x = yes_x;
        ev.tfinger.y = by;
        SDL_PushEvent(&ev);
        UP(1, yes_x, by);
        NOTHING("a queued finger older than the question");
    }

    DOWN(2, yes_x, by);
    NOTHING("a finger down on Yes");
    dialog_presented(&ask, 1000, 600, s_swapchain_gen);      /* the next frame, the same picture */
    UP(2, yes_x, by);
    TAPPED("Yes", DIALOG_TAP_YES, 7);
    NOTHING("Yes, a poll later");
    DOWN(3, no_x, by);
    UP(3, no_x, by);
    TAPPED("No, shorter than one poll", DIALOG_TAP_NO, 7);

    DOWN(4, beside, by);
    UP(4, beside, by);
    NOTHING("a tap between Yes and No");
    DOWN(4, beside, by);
    UP(4, yes_x, by);
    NOTHING("a finger that slid onto Yes");
    DOWN(4, yes_x, by);
    MOVE(4, beside, by);
    MOVE(4, yes_x, by);
    UP(4, yes_x, by);
    NOTHING("a finger that slid off Yes and back");
    DOWN(4, yes_x, by);
    UP(4, no_x, by);
    NOTHING("a finger that slid from Yes to No");
    DOWN(4, yes_x, by);
    touch_test_finger(SDL_EVENT_FINGER_CANCELED, screen, 4, yes_x, by);
    UP(4, yes_x, by);
    NOTHING("a cancelled finger");
    DOWN(4, yes_x, by);
    touch_test_app_event(SDL_EVENT_WINDOW_FOCUS_LOST);
    UP(4, yes_x, by);
    NOTHING("a finger the window lost with the focus");
    touch_test_app_event(SDL_EVENT_WINDOW_FOCUS_GAINED);   /* the mouse aims only with the focus */
    DOWN(5, yes_x, by);
    DOWN(6, no_x, by);
    UP(6, no_x, by);
    UP(5, yes_x, by);
    TAPPED("the first of two fingers", DIALOG_TAP_YES, 7);
    touch_test_finger(SDL_EVENT_FINGER_DOWN, SDL_MOUSE_TOUCHID, 7, yes_x, by);
    touch_test_finger(SDL_EVENT_FINGER_UP, SDL_MOUSE_TOUCHID, 7, yes_x, by);
    touch_test_finger(SDL_EVENT_FINGER_DOWN, SDL_PEN_TOUCHID, 7, yes_x, by);
    touch_test_finger(SDL_EVENT_FINGER_UP, SDL_PEN_TOUCHID, 7, yes_x, by);
    NOTHING("a mouse or a pen");
    profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
    DOWN(8, yes_x, by);
    UP(8, yes_x, by);
    NOTHING("a finger in a scripted run");
    profile_test_setenv("SR_PADSCRIPT", NULL);

    /* A new question in the same place: the finger was for the last one. */
    DOWN(9, yes_x, by);
    NOTHING("a finger on the last question");
    ask.question = 9;
    dialog_presented(&ask, 1000, 600, s_swapchain_gen);
    UP(9, yes_x, by);
    NOTHING("the lift on the next question");
    DOWN(9, yes_x, by);
    UP(9, yes_x, by);
    TAPPED("a fresh tap on the next question", DIALOG_TAP_YES, 9);

    /* The window was resized, turned or rebuilt, and its next picture is not there yet. */
    s_dialog_shown.window_w++;
    DOWN(10, yes_x, by);
    UP(10, yes_x, by);
    NOTHING("a tap on a picture of another window size");
    s_dialog_shown.window_w--;
    DOWN(10, yes_x, by);
    NOTHING("a finger before the window turned");
    s_swapchain_resize_pending = 1;
    UP(10, yes_x, by);
    NOTHING("a lift while the window turns");
    s_swapchain_resize_pending = 0;
    dialog_presented(&ask, 1000, 600, s_swapchain_gen - 1u);
    DOWN(10, yes_x, by);
    UP(10, yes_x, by);
    NOTHING("a tap on a picture of the last swapchain");
    {
        /* Turned, Yes is somewhere else on a picture of another shape. */
        DialogHitMap tall = { .question = 9, .button = {{100, 700, 280, 750}, {320, 700, 500, 750}} };
        dialog_presented(&tall, 600, 1000, s_swapchain_gen);
        DOWN(11, yes_x, by);
        UP(11, yes_x, by);
        NOTHING("a tap where Yes was before the turn");
        DOWN(11, 190.f / 600, 725.f / 1000);
        UP(11, 190.f / 600, 725.f / 1000);
        TAPPED("Yes after the turn", DIALOG_TAP_YES, 9);
    }

    /* The list: the third save, a drag, and the rows shown after it. */
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    DOWN(12, 0.5f, ROW_Y(2));
    MOVE(12, 0.5f, ROW_Y(2) + 18.f / 600);                   /* still on it, a third of a row away */
    UP(12, 0.5f, ROW_Y(2) + 18.f / 600);
    TAPPED("the third save, with a shaking finger", DIALOG_TAP_ROW + 2, 8);
    DOWN(12, 0.5f, 145.f / 600);
    UP(12, 0.5f, 145.f / 600);
    DOWN(12, 0.1f, ROW_Y(2));
    UP(12, 0.1f, ROW_Y(2));
    NOTHING("taps between two saves and beside the list");
    DOWN(13, 0.5f, ROW_Y(4));
    MOVE(13, 0.5f, ROW_Y(0));
    SCROLLED("a drag of four rows", 4);
    list.first = 4;
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    MOVE(13, 0.5f, ROW_Y(-1));
    SCROLLED("the same drag, a row on", 5);
    list.first = 5;
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    UP(13, 0.5f, ROW_Y(-1));
    NOTHING("the lift that ends a drag");
    /* In a small window the list shows three rows: a finger still reaches the last ones. */
    list.first = 13;
    list.shown = 3;
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    DOWN(15, 0.5f, ROW_Y(2));
    MOVE(15, 0.5f, ROW_Y(-4));
    UP(15, 0.5f, ROW_Y(-4));
    SCROLLED("a drag to the end of three rows", 17);
    list.first = 5;
    list.shown = SAVELIST_PAGE_ROWS;
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    for (int k = 0; k < 3; k++) {
        DOWN(14, 0.5f, ROW_Y(5));
        MOVE(14, 0.5f, ROW_Y(0));
        UP(14, 0.5f, ROW_Y(0));
        if (list.first == 14) {
            NOTHING("a drag past the end of the list");
        } else {
            list.first = list.first + 5 > 14 ? 14 : list.first + 5;
            SCROLLED("a drag towards the end of the list", list.first);
        }
        dialog_presented(&list, 1000, 600, s_swapchain_gen);
    }
    DOWN(15, 0.5f, ROW_Y(5));
    UP(15, 0.5f, ROW_Y(5));
    TAPPED("the last of twenty saves", DIALOG_TAP_ROW + 19, 8);
    list.rows = 6;                                 /* a list that fits its page does not scroll */
    list.first = 0;
    dialog_presented(&list, 1000, 600, s_swapchain_gen);
    DOWN(16, 0.5f, ROW_Y(4));
    UP(16, 0.5f, ROW_Y(0));
    NOTHING("a drag on a short list");

    /* A long message (#6014): its text scrolls line by line, both ways, and its OK is still a tap. */
    {
        DialogHitMap text = { .question = 8, .rows = 30, .first = 4, .shown = 12,
                              .button = {{400, 500, 600, 540}}, .text = {200, 100, 800, 500}, .line = 20.f };
#define LINE_Y(i) ((300.f + 20.f * (i)) / 600)
        dialog_presented(&text, 1000, 600, s_swapchain_gen);
        DOWN(19, 0.5f, LINE_Y(0));
        MOVE(19, 0.5f, LINE_Y(0.4f));
        NOTHING("a shaking finger on a long message");
        MOVE(19, 0.5f, LINE_Y(-3));
        SCROLLED("a drag three lines up", 7);
        text.first = 7;
        dialog_presented(&text, 1000, 600, s_swapchain_gen);
        MOVE(19, 0.5f, LINE_Y(2));
        SCROLLED("the same drag, back down", 2);
        text.first = 2;
        dialog_presented(&text, 1000, 600, s_swapchain_gen);
        UP(19, 0.5f, LINE_Y(2));
        NOTHING("the lift that ends a drag of the text");
        DOWN(19, 0.5f, LINE_Y(9));
        MOVE(19, 0.5f, LINE_Y(-14));
        UP(19, 0.5f, LINE_Y(-14));
        SCROLLED("a drag past the message's end", 18);
        DOWN(19, 0.1f, LINE_Y(0));
        MOVE(19, 0.1f, LINE_Y(-5));
        UP(19, 0.1f, LINE_Y(-5));
        NOTHING("a drag beside a long message");
        DOWN(19, 0.5f, 505.f / 600);
        MOVE(19, 0.5f, 535.f / 600);
        UP(19, 0.5f, 535.f / 600);
        TAPPED("OK under a long message, with a shaking finger", DIALOG_TAP_YES, 8);
        /* A quick second tap: down before the picture with the last lines, up after it. */
        for (int yesno = 0; yesno < 2; yesno++) {
            const int no[4] = { 620, 500, 780, 540 };
            if (yesno) memcpy(text.button[1], no, sizeof no);
            text.first = 7;
            dialog_presented(&text, 1000, 600, s_swapchain_gen);
            DOWN(19, 0.5f, by);
            NOTHING("a second tap's finger down");            /* taken before the next picture */
            text.first = 18;
            dialog_presented(&text, 1000, 600, s_swapchain_gen);
            UP(19, 0.5f, by);
            NOTHING(yesno ? "Yes, lifted after the last lines came up" : "OK, lifted after the last lines came up");
            DOWN(19, 0.5f, by);
            UP(19, 0.5f, by);
            TAPPED(yesno ? "Yes under the last lines" : "OK under the last lines", DIALOG_TAP_YES, 8);
        }
        memset(text.button[1], 0, sizeof text.button[1]);
        text.first = 2;
        dialog_presented(&text, 1000, 600, s_swapchain_gen);
        /* A palm beside the message is not the finger followed. */
        DOWN(20, 0.05f, 0.05f);
        DOWN(19, 0.5f, by);
        UP(19, 0.5f, by);
        TAPPED("OK while a palm rests beside the message", DIALOG_TAP_YES, 8);
        UP(20, 0.05f, 0.05f);
        NOTHING("the palm's lift");
        DOWN(19, 0.5f, LINE_Y(9));
        UP(19, 0.5f, by);
        SCROLLED("a drag from the text onto OK", 0);
        text.rows = text.shown = 12;                  /* a message that fits gives no text to drag */
        text.first = 0;
        dialog_presented(&text, 1000, 600, s_swapchain_gen);
        DOWN(19, 0.5f, LINE_Y(0));
        UP(19, 0.5f, LINE_Y(-3));
        NOTHING("a drag on a message that fits");
        dialog_presented(&list, 1000, 600, s_swapchain_gen);
#undef LINE_Y
    }

    /* No dialog in the picture, then none at all: nothing is left for the game either. */
    DOWN(17, 0.5f, ROW_Y(1));
    NOTHING("a finger on the list as it closes");
    dialog_presented(&(DialogHitMap){ .question = 0 }, 1000, 600, s_swapchain_gen);
    UP(17, 0.5f, ROW_Y(1));
    DOWN(18, 0.5f, ROW_Y(1));
    UP(18, 0.5f, ROW_Y(1));
    NOTHING("a tap where the list was");
    sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
    NOTHING("the game after the list closed");
    s_surface_lost = saved_lost;
#undef DOWN
#undef MOVE
#undef UP
#undef ROW_Y
#undef NOTHING
#undef TAPPED
#undef SCROLLED
    return ok;
}

static void touch_test_app_event(SDL_EventType type) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    SDL_PushEvent(&ev);
}

static int touch_controls_run(void) {
    int ok = 1;
    if (!SDL_InitSubSystem(SDL_INIT_EVENTS)) {
        fprintf(stderr, "touch_controls_selftest: SDL events unavailable: %s\n", SDL_GetError());
        return 0;
    }
    sdl3vk_reset_input_profile();
    sdl3vk_init_input_profile();
    nk_touch_controls_init(&s_touch);
    const SDL_TouchID screen = 1;
    const float cross_x = TOUCH_TEST_FROM_RIGHT(0.26f), cross_y = 0.71f;
    const float circle_x = TOUCH_TEST_FROM_RIGHT(0.11f), circle_y = 0.56f;
    const uint32_t cross = NK_PSP_BTN_CROSS_BIT, circle = NK_PSP_BTN_CIRCLE_BIT;
    PauseTestSink sink = {0};
    uint8_t lx, ly;
    uint32_t seen;
    /* The PC's own pads are not the test's to read (#4417): the pad in use is closed, and until
     * the end the pad filter opens only the pads the test attaches. With no pad selected, or one
     * of the test's, the buttons of any other are stale (pad_button_event_is_stale). */
    const SDL_JoystickID previous_id = s_pad ? SDL_GetGamepadID(s_pad) : 0;
    if (s_pad) {
        SDL_CloseGamepad(s_pad);
        s_pad = NULL;
    }
    touch_pad_follow_pad();
    s_pad_filter_on = 1;
    s_pad_filter_count = 0;
    TOUCH_CHECK(s_win == NULL, "a window is open, so the taps below miss their zones");
    (void)mbtn_test_sample(&lx, &ly);

#if !defined(__ANDROID__)
    /* A desktop build: a tap on the Cross zone is neither a press nor held. */
    TOUCH_CHECK(!s_touch_routed, "a desktop build routes fingers to the touch controls");
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 1, cross_x, cross_y);
    seen = mbtn_test_sample(&lx, &ly);
    seen |= mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "a desktop build: a tap on the Cross zone pressed Cross (0x%x)",
                seen);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 1, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
#endif
    s_touch_routed = 1;

    /* Like the launcher, hand the runtime a flattened mapping for this game and the global
     * mapping for a different game. The window and SDL event path must agree about each. */
    {
        static NkInputProfileFile doc;
        const char *path = "selftest_touch_profile.json";
        const char *game_off = "TEST00001";
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN];
        nk_input_profile_file_init_default(&doc);
        NkInputProfile off = doc.global;
        off.touch_pad_off = true;
        TOUCH_CHECK(nk_input_profile_file_set_title(&doc, game_off, &off, diag, sizeof(diag)) == NK_OK,
                    "cannot set up this game's touch pad Off: %s", diag);
        profile_test_setenv("NK_INPUT_PROFILE", path);
        for (int on = 0; on <= 1; on++) {
            const char *disc = on ? "TEST00002" : game_off;
            const NkInputProfile *profile = nk_input_profile_file_resolve(&doc, disc, diag, sizeof(diag));
            TOUCH_CHECK(nk_input_profile_save(profile, path, diag, sizeof(diag)) == NK_OK,
                        "cannot save the touch profile for %s: %s", disc, diag);
            sdl3vk_reset_input_profile();
            sdl3vk_init_input_profile();
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 15, cross_x, cross_y);
            seen = mbtn_test_sample(&lx, &ly);
            NkTouchPadView view;
            const int drawn = sdl3vk_touch_pad_view(960, 544, &view);
            TOUCH_CHECK(drawn == on && (!drawn || (view.pressed & cross) != 0),
                        "saved touch pad %s for %s: drawing was %s", on ? "On" : "Off", disc,
                        drawn ? "on" : "off");
            TOUCH_CHECK(seen == (on ? cross : 0u) && lx == 128 && ly == 128,
                        "saved touch pad %s for %s: PSP got 0x%x, stick %u,%u",
                        on ? "On" : "Off", disc, seen, (unsigned)lx, (unsigned)ly);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 15, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
            /* The pause menu opens with buttons to tap after a finger, also after Android's Back,
             * which no keyboard sent, and with keys after a key (#5924). */
            TOUCH_CHECK(sdl3vk_last_input_touch() == 1, "a finger was not the last input");
            pause_test_back(false);
            (void)mbtn_test_sample(&lx, &ly);
            (void)sdl3vk_take_pause_request();
            TOUCH_CHECK(sdl3vk_last_input_touch() == 1, "Android's Back counted as a keyboard");
            {
                SDL_Event press;
                SDL_zero(press);
                press.type = SDL_EVENT_KEY_DOWN;
                press.key.key = SDLK_F13;
                press.key.scancode = SDL_SCANCODE_F13;
                press.key.down = true;
                SDL_PushEvent(&press);
                (void)mbtn_test_sample(&lx, &ly);
            }
            TOUCH_CHECK(sdl3vk_last_input_touch() == 0, "a key press did not end touch input");
            if (!on) {
                /* The mouse SDL makes of a finger stays out of mouse aiming with the pad Off
                 * too: Off stops the pad, it does not turn fingers into a mouse. Aiming is on
                 * here, so a finger's motion that got through would move the PSP stick; a real
                 * mouse's motion moving it shows aiming is live. The aim test's clock and grab
                 * seams make the step one reference poll and keep the pointer free. */
                NkInputProfile aiming = *profile;
                aiming.aim.mouse = true;
                TOUCH_CHECK(nk_input_profile_save(&aiming, path, diag, sizeof(diag)) == NK_OK,
                            "cannot save the touch pad Off profile with aiming on: %s", diag);
                sdl3vk_reset_input_profile();
                sdl3vk_init_input_profile();
                s_aim_clock_ns = aim_test_clock;
                s_aim_relative_mode = aim_test_grab;
                aim_test_now = 1000000000ull;
                aim_test_step = AIM_REFERENCE_POLL_NS;
                aim_test_grab_result = true;
                aim_reset();
                aim_test_stick(&lx, &ly);
                TOUCH_CHECK(sdl3vk_get_input_profile()->touch_pad_off &&
                                sdl3vk_get_input_profile()->aim.mouse,
                            "the runtime did not load the touch pad Off profile with aiming on");
                SDL_Event motion;
                SDL_zero(motion);
                motion.type = SDL_EVENT_MOUSE_MOTION;
                motion.motion.which = SDL_TOUCH_MOUSEID;
                motion.motion.xrel = 40.0f;
                motion.motion.yrel = -25.0f;
                const bool queued = SDL_PushEvent(&motion);
                aim_test_stick(&lx, &ly);
                TOUCH_CHECK(queued && lx == 128 && ly == 128,
                            "touch-made mouse motion moved the PSP stick to %u,%u with the pad Off "
                            "(queued=%d)", (unsigned)lx, (unsigned)ly, queued);
                s_window_unfocused = false;   /* aiming needs the focus, which the test window can lose */
                aim_test_motion(16.0f, 0.0f);
                aim_test_stick(&lx, &ly);
                TOUCH_CHECK(lx == 128 + 127 && ly == 128,
                            "a real mouse did not aim with the pad Off: stick %u,%u, expected %d,128",
                            (unsigned)lx, (unsigned)ly, 128 + 127);
                TOUCH_CHECK(nk_input_profile_save(profile, path, diag, sizeof(diag)) == NK_OK,
                            "cannot restore the touch pad Off profile: %s", diag);
                sdl3vk_reset_input_profile();
                sdl3vk_init_input_profile();
                aim_test_stick(&lx, &ly);   /* aiming off again: the pointer is given back */
                aim_reset();
                s_aim_clock_ns = aim_clock_ns_default;
                s_aim_relative_mode = aim_relative_mode_default;
                s_mouse_captured = false;
                pause_test_back(false);
                (void)mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER,
                            "Android Back did not reach Pause with the touch pad Off");
                sdl3vk_set_input_claim(pause_test_sink, &sink);
                const int before = sink.events;
                touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 16, cross_x, cross_y);
                touch_test_finger(SDL_EVENT_FINGER_UP, screen, 16, cross_x, cross_y);
                (void)mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(sink.events >= before + 2,
                            "touch did not reach the pause menu with the pad Off");
                sdl3vk_set_input_claim(NULL, NULL);
            }
        }
        remove(path);
        profile_test_use_defaults();
        sdl3vk_reset_input_profile();
        sdl3vk_init_input_profile();
    }

    /* A touch SDL makes up from a mouse click or a pen is not a finger. */
    {
        const SDL_TouchID made_up[2] = { SDL_MOUSE_TOUCHID, SDL_PEN_TOUCHID };
        for (int i = 0; i < 2; i++) {
            touch_test_finger(SDL_EVENT_FINGER_DOWN, made_up[i], 2, cross_x, cross_y);
            seen = mbtn_test_sample(&lx, &ly);
            seen |= mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK((seen & cross) == 0, "a touch with SDL's %s touch id pressed Cross (0x%x)",
                        i ? "pen" : "mouse", seen);
            touch_test_finger(SDL_EVENT_FINGER_UP, made_up[i], 2, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
        }
    }

    /* A tap shorter than one poll is a press, seen once. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 3, cross_x, cross_y);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 3, cross_x, cross_y);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(seen & cross, "a tap shorter than one poll did not press Cross (0x%x)", seen);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "a tap that lifted is still held (0x%x)", seen);

    /* A finger that stays down holds Cross, poll after poll, until its UP. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 4, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    for (int i = 0; i < 2; i++) {
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(seen & cross, "a finger down on Cross is not held (sample %d: 0x%x)", i, seen);
    }
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 4, cross_x, cross_y);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "the finger's UP did not let go of Cross (0x%x)", seen);

    /* A stick finger moves the stick, and a cancel centres it. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 5, TOUCH_TEST_FROM_LEFT(0.26f), 0.78f);
    touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 5, TOUCH_TEST_FROM_LEFT(0.56f), 0.78f);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(seen == 0 && lx == 255 && ly == 128,
                "a stick finger dragged right gave 0x%x %u,%u, expected 0 255,128", seen, lx, ly);
    touch_test_finger(SDL_EVENT_FINGER_CANCELED, screen, 5, 0.0f, 0.0f);
    (void)mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(lx == 128 && ly == 128, "a cancel left the stick at %u,%u", lx, ly);

    /* The touch stick has the nub only while the controller, the stick keys and the aim
     * leave it centred: i held (the stick key for up) wins over a stick finger. */
    memset(s_tkey_state, 0, sizeof s_tkey_state);
    s_key_state_fn = tkey_state;
    tkey_set(SDL_SCANCODE_I, true);
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 14, TOUCH_TEST_FROM_LEFT(0.26f), 0.78f);
    touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 14, TOUCH_TEST_FROM_LEFT(0.56f), 0.78f);
    (void)mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(lx == 128 && ly != 128, "a stick finger took the nub from a held stick key (%u,%u)",
                lx, ly);
    tkey_set(SDL_SCANCODE_I, false);
    (void)mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(lx == 255 && ly == 128, "the stick finger did not take the nub once the key was let "
                "go (%u,%u)", lx, ly);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 14, 0.0f, 0.0f);
    (void)mbtn_test_sample(&lx, &ly);
    s_key_state_fn = NULL;

    /* A focus loss lets go of every finger. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 6, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    touch_test_app_event(SDL_EVENT_WINDOW_FOCUS_LOST);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "a focus loss left Cross held (0x%x)", seen);
    touch_test_app_event(SDL_EVENT_WINDOW_FOCUS_GAINED);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 6, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);

    /* So does the app going to the background. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 7, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    touch_test_app_event(SDL_EVENT_WILL_ENTER_BACKGROUND);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "going to the background left Cross held (0x%x)", seen);
    (void)sdl3vk_take_pause_request();
    touch_test_app_event(SDL_EVENT_DID_ENTER_FOREGROUND);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 7, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);

    /* So does the overlay taking the input: a finger that lifts while the overlay has it holds
     * nothing once the game has the input back. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 8, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    sdl3vk_set_input_claim(pause_test_sink, &sink);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 8, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    sdl3vk_set_input_claim(NULL, NULL);
    (void)mbtn_test_sample(&lx, &ly);
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 9, cross_x, cross_y);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK(seen & cross, "a tap on Cross after the overlay closed was not seen (0x%x)", seen);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 9, cross_x, cross_y);
    for (int i = 0; i < 2; i++) {
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK((seen & cross) == 0, "a finger that lifted while the overlay had the input still "
                    "holds Cross (sample %d: 0x%x)", i, seen);
    }

    /* So does the on-screen keyboard taking the input, and a finger that goes down for the
     * keyboard is neither a press nor held, then or after the keyboard closes. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 10, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    sdl3vk_set_text_claim(1);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "the on-screen keyboard opening left Cross held (0x%x)", seen);
    /* Synthetic accepted frames. In the wide upload the 480 columns start at
     * column 80. The blit starts at (100, 48), at twice the upload size. */
    {
        Sdl3VkKeyEvent keys[4];
        s_keyboard.hits = (OskHitMap){ .field = 42, .cell = { [10] = {22, 84, 62, 108},
                                                 [64] = {374, 224, 458, 248} } };
        s_keyboard.width = 1480;
        s_keyboard.height = 640;
        s_keyboard.generation = s_swapchain_gen;
        s_keyboard.upload_width = 640;
        s_keyboard.plan = (Sdl3VkPresentPlan){ .x = 100, .y = 48, .w = 1280, .h = 544 };
        /* The background event above lost the surface. The simulated new
         * picture becomes tappable only after its replacement is available. */
        TOUCH_CHECK(keyboard_cell_at(305.f / 1480, 217.f / 640) == -1,
                    "a lost surface took a tap");
        s_surface_lost = 0;
        s_swapchain_resize_pending = 0;   /* and was made at this window's size */
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 21, 305.f / 1480, 217.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 21, 1020.f / 1480, 500.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 21, 1020.f / 1480, 500.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 22, 1175.f / 1480, 543.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 23, 303.f / 1480, 217.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, SDL_MOUSE_TOUCHID, 24, 305.f / 1480, 217.f / 640);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, SDL_PEN_TOUCHID, 25, 305.f / 1480, 217.f / 640);
        (void)mbtn_test_sample(&lx, &ly);
        s_keyboard.hits.field = 43; /* a new frame before GUI delivery */
        TOUCH_CHECK(sdl3vk_take_key_events(keys, 4) == 2 && keys[0].field == 42 && keys[1].field == 42 &&
                    keys[0].key == SDL3VK_KEY_CELL && keys[0].codepoint == 10 &&
                    keys[1].key == SDL3VK_KEY_CELL && keys[1].codepoint == 64,
                    "wide keyboard: expected just A and OK");
        s_keyboard.upload_width = 0;
        s_keyboard.width = 960;
        s_keyboard.height = 544;
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 26, 42.f / 960, 96.f / 544);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(sdl3vk_take_key_events(keys, 4) == 1 && keys[0].codepoint == 10,
                    "window-resolution cap was scaled a second time");
        s_keyboard.generation++;
        TOUCH_CHECK(keyboard_cell_at(42.f / 960, 96.f / 544) == -1, "stale swapchain took a tap");
        sdl3vk_set_text_area_rows(0, 0);
        TOUCH_CHECK(!s_keyboard.width, "the dialog retained the last keyboard");
    }
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 11, circle_x, circle_y);
    seen = mbtn_test_sample(&lx, &ly);
    seen |= mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & circle) == 0, "a finger down for the on-screen keyboard pressed Circle (0x%x)",
                seen);
    sdl3vk_set_text_claim(0);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & (cross | circle)) == 0, "a finger down as the on-screen keyboard closed "
                "holds a button (0x%x)", seen);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 10, cross_x, cross_y);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 11, circle_x, circle_y);
    (void)mbtn_test_sample(&lx, &ly);

    /* A question over the touch pad: the pad gets no finger, with it on and with it off. */
    for (int routed = 0; routed < 2; routed++) {
        s_touch_routed = routed;
        TOUCH_CHECK(touch_test_dialog(screen), "a question by touch, with the touch pad %s", routed ? "on" : "off");
    }

    /* Under SR_PADSCRIPT no finger reaches the game: one already down holds nothing, and one
     * going down is neither a press nor held. */
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 12, cross_x, cross_y);
    (void)mbtn_test_sample(&lx, &ly);
    profile_test_setenv("SR_PADSCRIPT", "synthetic_script_active");
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & cross) == 0, "SR_PADSCRIPT: a finger already down holds Cross (0x%x)", seen);
    touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 13, circle_x, circle_y);
    for (int i = 0; i < 2; i++) {
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK((seen & circle) == 0, "SR_PADSCRIPT: a tap pressed Circle (sample %d: 0x%x)", i,
                    seen);
    }
    profile_test_setenv("SR_PADSCRIPT", NULL);
    seen = mbtn_test_sample(&lx, &ly);
    TOUCH_CHECK((seen & circle) == 0, "a finger that went down under SR_PADSCRIPT holds Circle after "
                "it (0x%x)", seen);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 12, cross_x, cross_y);
    touch_test_finger(SDL_EVENT_FINGER_UP, screen, 13, circle_x, circle_y);
    (void)mbtn_test_sample(&lx, &ly);

    /* #5862, host layout only. The 480x272 display and scaling examples are in
     * docs/ANDROID_DEVELOPMENT.md. Turn a phone, then open its foldable screen. */
    {
        const int host = s_host_android, scaling = s_scaling;
        const Sdl3VkInsets cutout = s_cutout;
        s_cutout = (Sdl3VkInsets){ 0, 80, 0, 0 };
        s_scaling = SDL3VK_SCALING_INTEGER;
        s_host_android = 0;
        Sdl3VkPresentPlan p = sdl3vk_window_plan(480, 272, 1080, 2400);
        TOUCH_CHECK(p.y == 928, "a tall desktop window lost its centred picture");
        s_host_android = 1;
        p = sdl3vk_window_plan(480, 272, 1080, 2400);
        TOUCH_CHECK(p.x == 60 && p.y == 80 && p.w == 960 && p.h == 544 && p.nearest,
                    "Integer missed the top of the phone");
        s_scaling = SDL3VK_SCALING_SHARP;
        for (int fold = 0; fold < 2; fold++) {
            const int w = fold ? 1800 : 1080, h = fold ? 1900 : 2400;
            if (fold) s_cutout = (Sdl3VkInsets){ 0 };
            s_touch_test_window.w = (float)w;
            s_touch_test_window.h = (float)h;
            s_touch_test_window.area = (NkTouchArea){ 20, 80, w - 40, h - 140, 0 };
            p = sdl3vk_window_plan(480, 272, w, h);
            TOUCH_CHECK(p.x == 0 && p.y == (fold ? 0 : 80) && p.w == w && p.h == (fold ? 1020 : 612),
                        "wrong portrait picture at %dx%d", w, h);
            NkTouchPadView view = {0};
            NkTouchZone z[NK_TOUCH_ZONE_COUNT];
            TOUCH_CHECK(sdl3vk_touch_pad_view(w, h, &view) && view.area.y >= p.y + p.h &&
                        view.area.y + view.area.h == h - 60 && view.area.w == w - 40 &&
                        view.area.w >= 1.25f * view.area.h, "pad overlaps at %dx%d", w, h);
            nk_touch_zones(&view.area, z);
            const NkTouchZone *pause = &z[NK_TOUCH_ZONE_PAUSE], *c = &z[NK_TOUCH_ZONE_CROSS];
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 20, 0.1f, 0.1f);
            TOUCH_CHECK(mbtn_test_sample(&lx, &ly) == 0, "a finger on the picture pressed a button");
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 20, 0.1f, 0.1f);
            TOUCH_CHECK(touch_test_menu_tap(screen, pause->cx / w, pause->cy / h) ==
                        SDL3VK_PAUSE_REQUEST_USER, "drawn Pause missed at %dx%d", w, h);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 20, c->cx / w, c->cy / h);
            TOUCH_CHECK(mbtn_test_sample(&lx, &ly) == cross, "drawn Cross missed at %dx%d", w, h);
            touch_test_app_event(SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
            TOUCH_CHECK(mbtn_test_sample(&lx, &ly) == 0, "Cross stayed down after a resize");
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 20, 0, 0);
            (void)mbtn_test_sample(&lx, &ly);
            /* #6169: the window is upright even though the pad below the picture is wide. */
            s_input_profile.touch[1].button[NK_TOUCH_ZONE_CROSS] = (NkTouchButton){500, 500, 150};
            TOUCH_CHECK(sdl3vk_touch_pad_view(w, h, &view) && view.layout == &s_input_profile.touch[1],
                        "portrait view has the wrong layout");
            nk_touch_layout_zones(&view.area, view.layout, z);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 20, (c->cx + 0.9f * c->r) / w, c->cy / h);
            TOUCH_CHECK(mbtn_test_sample(&lx, &ly) == cross, "moved Cross missed in portrait");
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 20, 0, 0);
            (void)mbtn_test_sample(&lx, &ly);
            s_input_profile.touch[1] = (NkTouchLayout){0};
        }
        s_cutout = (Sdl3VkInsets){ 80, 0, 0, 0 };
        p = sdl3vk_window_plan(480, 272, 1920, 1080);
        TOUCH_CHECK(p.x == 80 && p.y == 19 && p.w == 1840 && p.h == 1042, "landscape did not return");
        s_host_android = host;
        s_scaling = scaling;
        s_cutout = cutout;
    }

    /* The pad the in-game UI draws (#4211), in a 2400 x 1080 window with a cutout strip on its
     * left and the system's gesture strip along its bottom: the view's area is the window's
     * safe area in the image's pixels, at the window's size and at half of it, and a finger the
     * real event path routes presses each zone of nk_touch_zones(view area) where it is drawn:
     * half a pixel inside a disc's rim, not half a pixel outside it, and nothing in a strip.
     * The pad hides while a controller is in use, the overlay or the on-screen keyboard has the
     * input, the app is in the background or the routing is off, and SR_TOUCH_PAD reads 0 and
     * "off" as off. */
    {
        const NkTouchArea safe = {110.0f, 0.0f, 2290.0f, 1017.0f, nk_touch_per_mm(2.75f)};
        NkTouchPadView view, half;
        NkTouchZone z[NK_TOUCH_ZONE_COUNT];
        s_touch_test_window.w = 2400.0f;
        s_touch_test_window.h = 1080.0f;
        s_touch_test_window.area = safe;
        memset(&view, 0, sizeof view);
        memset(&half, 0, sizeof half);
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1 && view.area.x == safe.x &&
                    view.area.y == safe.y && view.area.w == safe.w && view.area.h == safe.h &&
                    view.pressed == 0 && view.lx == 128 && view.ly == 128,
                    "the pad's view at the window's size is %.1f,%.1f %.1fx%.1f 0x%x, expected the "
                    "safe area and nothing held", (double)view.area.x, (double)view.area.y,
                    (double)view.area.w, (double)view.area.h, view.pressed);
        TOUCH_CHECK(sdl3vk_touch_pad_view(1200, 540, &half) == 1 && half.area.x == 55.0f &&
                    half.area.y == 0.0f && half.area.w == 1145.0f && half.area.h == 508.5f &&
                    half.area.per_mm == 0.5f * safe.per_mm,
                    "the pad's view at half the window's size is %.1f,%.1f %.1fx%.1f",
                    (double)half.area.x, (double)half.area.y, (double)half.area.w,
                    (double)half.area.h);
        nk_touch_zones(&view.area, z);
        int edges[NK_TOUCH_EDGE_INTS];
        TOUCH_CHECK(touch_edges(edges) == 20 && edges[0] == 0 && edges[2] == 416 &&
                    edges[6] == 2400 && edges[12] == 0 && edges[13] == 335 &&
                    edges[15] == 580 && edges[17] == 650 && edges[19] == 936,
                    "the edge exclusions missed the safe area's controls");
        SDL_Event down = { .type = SDL_EVENT_FINGER_DOWN };
        pump_hold_watch(NULL, &down);
        TOUCH_CHECK(sdl3vk_touch_pending(), "a touch waited for the next frame");
        const NkTouchZone *c = &z[NK_TOUCH_ZONE_CROSS];
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 20, (c->cx + c->r - 0.5f) / 2400.0f,
                          c->cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(!sdl3vk_touch_pending(), "a routed touch kept the pump awake");
        TOUCH_CHECK(seen & cross, "a finger inside the drawn Cross's rim did not press it (0x%x)", seen);
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1 && (view.pressed & cross),
                    "the pad's view does not show the held Cross (0x%x)", view.pressed);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 20, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 21, (c->cx + c->r + 0.5f) / 2400.0f,
                          c->cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK((seen & cross) == 0, "a finger outside the drawn Cross's rim pressed it (0x%x)",
                    seen);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 21, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);
        /* The stick, drawn round its zone: a finger in it dragged right past its rim takes the nub. */
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 22, z[NK_TOUCH_ZONE_STICK].cx / 2400.0f,
                          z[NK_TOUCH_ZONE_STICK].cy / 1080.0f);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 22,
                          (z[NK_TOUCH_ZONE_STICK].cx + 2.0f * z[NK_TOUCH_ZONE_STICK].r) / 2400.0f,
                          z[NK_TOUCH_ZONE_STICK].cy / 1080.0f);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(lx == 255 && ly == 128, "the drawn stick dragged past its rim gave %u,%u", lx, ly);
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1 && view.lx == 255 &&
                    view.ly == 128, "the pad's view shows the stick at %u,%u", view.lx, view.ly);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 22, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);
        /* The stick starts under the thumb and is drawn there (#5858): one that lands beside the
         * middle moves nothing, one that slides past the rim draws the stick along, turning back
         * acts at once, and lifted the stick is back in its zone. */
        {
            const NkTouchZone *st = &z[NK_TOUCH_ZONE_STICK];
            const float tx = st->cx + 0.8f * st->r, ty = st->cy - 0.5f * st->r;
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 27, tx / 2400.0f, ty / 1080.0f);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(lx == 128 && ly == 128, "a thumb off the stick's middle steered (%u,%u)", lx, ly);
            TOUCH_CHECK(sdl3vk_touch_pad_view(1200, 540, &half) == 1 && half.stick_down &&
                        SDL_fabsf(half.stick_x - 0.5f * tx) < 0.5f && SDL_fabsf(half.stick_y - 0.5f * ty) < 0.5f,
                        "the stick is drawn at %.1f,%.1f, the thumb is at %.1f,%.1f", (double)half.stick_x,
                        (double)half.stick_y, (double)(0.5f * tx), (double)(0.5f * ty));
            touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 27, (tx + 3.0f * st->r) / 2400.0f, ty / 1080.0f);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1 && lx == 255 && ly == 128 &&
                        SDL_fabsf(view.stick_x - (tx + 2.0f * st->r)) < 0.5f,
                        "past the rim the stick gives %u,%u and is drawn at %.1f", lx, ly, (double)view.stick_x);
            touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 27, (tx + 1.5f * st->r) / 2400.0f, ty / 1080.0f);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(lx < 70 && ly == 128, "a turn back past the rim gave %u,%u", lx, ly);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 27, 0.0f, 0.0f);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1 && !view.stick_down && lx == 128 && ly == 128,
                        "the lifted stick is not back in its zone (%u,%u)", lx, ly);
        }
        /* A finger that moves a little over Cross's rim still holds it. */
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 28, (c->cx + c->r - 1.0f) / 2400.0f, c->cy / 1080.0f);
        (void)mbtn_test_sample(&lx, &ly);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 28, (c->cx + c->r + 10.0f) / 2400.0f, c->cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(seen & cross, "a small movement over Cross's rim let go of it (0x%x)", seen);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 28, (c->cx + c->r + c->slack + 2.0f) / 2400.0f,
                          c->cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK((seen & cross) == 0, "a finger well off Cross still holds it (0x%x)", seen);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 28, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);
        /* A finger in the cutout strip, level with L, presses nothing. */
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 23, 55.0f / 2400.0f,
                          z[NK_TOUCH_ZONE_L].cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(seen == 0 && lx == 128 && ly == 128,
                    "a finger in the cutout strip gave 0x%x %u,%u", seen, lx, ly);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 23, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);

        /* Pause is midway between the shoulders. Probe the safe area's centre and rim
         * independently of the zone table, including the cutout offset. Only a fresh
         * press asks for the menu, and its finger never becomes a PSP control. */
        const float px = (safe.x + 0.5f * safe.w) / 2400.0f, py = z[NK_TOUCH_ZONE_L].cy / 1080.0f;
        const float rim = 0.065f * safe.h;
        (void)sdl3vk_take_pause_request();
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 24, px, py);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_USER,
                    "Pause tap did not request the menu");
        TOUCH_CHECK(!seen && lx == 128 && ly == 128, "Pause reached the game (0x%x %u,%u)", seen, lx, ly);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 24, c->cx / 2400.0f, c->cy / 1080.0f);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(!seen && sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                    "dragging from Pause pressed Cross or repeated Pause (0x%x)", seen);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 24, px, py);
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 25, px + (rim + 0.5f) / 2400.0f, py);
        touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 25, px, py);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 25, px, py);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                    "a drag into Pause requested the menu");
        TOUCH_CHECK(touch_test_menu_tap(screen, px + (rim - 0.5f) / 2400.0f, py) ==
                    SDL3VK_PAUSE_REQUEST_USER,
                    "a quick tap inside the Pause rim missed the menu");

        /* Where the pad hides. */
        memset(&view, 0, sizeof view);
        view.pressed = 0xA5A5u;
        sdl3vk_set_text_claim(1);
        TOUCH_CHECK(!touch_edges(edges), "the keyboard kept exclusions");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 0 && view.pressed == 0xA5A5u,
                    "the pad shows while the on-screen keyboard has the input");
        TOUCH_CHECK(touch_test_menu_tap(screen, px, py) == SDL3VK_PAUSE_REQUEST_NONE,
                    "hidden Pause requested the menu while the on-screen keyboard has the input");
        sdl3vk_set_text_claim(0);
        sdl3vk_set_input_claim(pause_test_sink, &sink);
        TOUCH_CHECK(!touch_edges(edges), "the menu kept exclusions");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 0,
                    "the pad shows while the overlay has the input");
        TOUCH_CHECK(touch_test_menu_tap(screen, px, py) == SDL3VK_PAUSE_REQUEST_NONE,
                    "hidden Pause requested the menu while the overlay has the input");
        sdl3vk_set_input_claim(NULL, NULL);
        s_app_background = 1;
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 0, "the pad shows in the background");
        TOUCH_CHECK(touch_test_menu_tap(screen, px, py) == SDL3VK_PAUSE_REQUEST_NONE,
                    "hidden Pause requested the menu in the background");
        s_app_background = 0;
        /* A game controller in use (the virtual ones below take the real path). */
        s_touch_pad_yields = 1;
        TOUCH_CHECK(!touch_edges(edges), "a controller kept exclusions");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 0,
                    "the pad shows with a controller in use");
        TOUCH_CHECK(touch_test_menu_tap(screen, px, py) == SDL3VK_PAUSE_REQUEST_NONE,
                    "the touch that shows the pad pressed Pause under it");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1, "a touch did not show the pad");
        s_touch_pad_yields = 0;
        s_touch_routed = 0;
        TOUCH_CHECK(!touch_edges(edges), "the disabled pad kept exclusions");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 0,
                    "the pad shows with the touch routing off");
        TOUCH_CHECK(touch_test_menu_tap(screen, px, py) == SDL3VK_PAUSE_REQUEST_NONE,
                    "hidden Pause requested the menu with the touch routing off");
        s_touch_routed = 1;
        TOUCH_CHECK(sdl3vk_touch_pad_view(0, 1080, &view) == 0 &&
                    sdl3vk_touch_pad_view(2400, 1080, NULL) == 0,
                    "the pad's view takes an empty image or no view");
        TOUCH_CHECK(sdl3vk_touch_pad_view(2400, 1080, &view) == 1, "the pad does not show again");
        TOUCH_CHECK(sdl3vk_touch_pad_setting(NULL) && sdl3vk_touch_pad_setting("") &&
                    sdl3vk_touch_pad_setting("1") && sdl3vk_touch_pad_setting("on") &&
                    !sdl3vk_touch_pad_setting("0") && !sdl3vk_touch_pad_setting("off") &&
                    !sdl3vk_touch_pad_setting("OFF"),
                    "SR_TOUCH_PAD is not read as 0 and off for off, anything else for on");

        /* A finger in the last column or row (#5951): Android's positions have fractions and SDL
         * divides them by the size less one, so there they lie a little past 0 or 1. The zone at
         * that edge is pressed, and kept by a finger that rolls out to it; a strip along the edge
         * still presses nothing. */
        static const struct { float w, h; } edge_sizes[] = {
            {1920.0f, 1080.0f}, {1280.0f, 800.0f}, {2400.0f, 1080.0f}, {2340.0f, 1080.0f}};
        for (size_t i = 0; i < SDL_arraysize(edge_sizes); i++) {
            const float w = edge_sizes[i].w, h = edge_sizes[i].h;
            const NkTouchArea whole = {0.0f, 0.0f, w, h, 0.0f};
            s_touch_test_window.w = w;
            s_touch_test_window.h = h;
            s_touch_test_window.area = whole;
            nk_touch_zones(&whole, z);
            const float right = (w - 0.1f) / (w - 1.0f), bottom = (h - 0.1f) / (h - 1.0f);
            const struct { NkTouchZoneId zone; float x, y; const char *name; } at[] = {
                {NK_TOUCH_ZONE_R, right, z[NK_TOUCH_ZONE_R].cy / h, "R past the right edge"},
                {NK_TOUCH_ZONE_R, right, -0.001f, "R past the corner"},
                {NK_TOUCH_ZONE_L, -0.001f, z[NK_TOUCH_ZONE_L].cy / h, "L past the left edge"},
                {NK_TOUCH_ZONE_L, z[NK_TOUCH_ZONE_L].cx / w, -0.001f, "L past the top edge"},
                {NK_TOUCH_ZONE_SELECT, z[NK_TOUCH_ZONE_SELECT].cx / w, bottom, "Select past the bottom edge"},
                {NK_TOUCH_ZONE_START, z[NK_TOUCH_ZONE_START].cx / w, bottom, "Start past the bottom edge"},
            };
            for (size_t j = 0; j < SDL_arraysize(at); j++) {
                const NkTouchZone *q = &z[at[j].zone];
                touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 27, at[j].x, at[j].y);
                (void)mbtn_test_sample(&lx, &ly);
                seen = mbtn_test_sample(&lx, &ly);   /* held, not only the press's pulse */
                TOUCH_CHECK(seen == q->buttons, "%s on %.0fx%.0f: a finger down there gave 0x%x",
                            at[j].name, (double)w, (double)h, seen);
                touch_test_finger(SDL_EVENT_FINGER_UP, screen, 27, at[j].x, at[j].y);
                touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 28, q->cx / w, q->cy / h);
                (void)mbtn_test_sample(&lx, &ly);
                touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 28, at[j].x, at[j].y);
                (void)mbtn_test_sample(&lx, &ly);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(seen == q->buttons, "%s on %.0fx%.0f: a held finger rolled there gave 0x%x",
                            at[j].name, (double)w, (double)h, seen);
                touch_test_finger(SDL_EVENT_FINGER_UP, screen, 28, at[j].x, at[j].y);
                (void)mbtn_test_sample(&lx, &ly);
            }
            /* The same point of R, with a gesture strip along the right edge. */
            s_touch_test_window.area.w = w - 66.0f;
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 29, at[0].x, at[0].y);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(seen == 0, "a finger past the right edge pressed 0x%x through a strip on "
                        "%.0fx%.0f", seen, (double)w, (double)h);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 29, at[0].x, at[0].y);
            (void)mbtn_test_sample(&lx, &ly);
        }
        memset(&s_touch_test_window, 0, sizeof s_touch_test_window);
    }

    /* A controller takes over from the touch pad (#4211), through the real event path with a
     * virtual gamepad: a finger held on Cross as it connects lets go, and the pad is not drawn.
     * What is used last then decides (#5860): a touch shows the pad, pressing nothing itself, and
     * a button, a trigger or the stick hides it again, but not a stick that drifts or is held
     * where it was. Losing the controller pauses only while it was the one in use. */
    s_pad_filter_on = 1;
    s_pad_filter_count = 0;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        TOUCH_CHECK(0, "SDL gamepad subsystem unavailable: %s", SDL_GetError());
    } else {
        NkTouchPadView view;
        SDL_VirtualJoystickDesc desc;
        SDL_INIT_INTERFACE(&desc);
        desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
        desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
        desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
        desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
        desc.button_mask = (1u << (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)) - 1u;
        desc.name = "Nakagawa touch selftest pad";
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(s_pad == NULL, "a controller is open before the virtual one connects");
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 30, cross_x, cross_y);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(seen & cross, "a finger down on Cross before the controller is not held (0x%x)",
                    seen);
        const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
        TOUCH_CHECK(id != 0, "the virtual gamepad is unavailable: %s", SDL_GetError());
        if (id) pause_test_allow_pad(id);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(s_pad != NULL, "the virtual gamepad was not opened");
        for (int i = 0; i < 2; i++) {
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK((seen & cross) == 0, "a finger held on Cross as the controller connected "
                        "still holds it (sample %d: 0x%x)", i, seen);
        }
        TOUCH_CHECK(sdl3vk_touch_pad_view(960, 544, &view) == 0,
                    "the pad shows as a controller connects");
        SDL_Joystick *joy = id ? SDL_OpenJoystick(id) : NULL;
        TOUCH_CHECK(joy != NULL, "the virtual gamepad cannot be driven: %s", SDL_GetError());
        if (joy) {
            const uint32_t square = NK_PSP_BTN_SQUARE_BIT, right_trigger = NK_PSP_BTN_RTRIGGER_BIT;
#define PAD_SHOWN() sdl3vk_touch_pad_view(960, 544, &view)
            /* An idle controller's triggers rest, and its stick drifts inside the dead zone. */
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER, SDL_JOYSTICK_AXIS_MIN);
            for (int i = 0; i < 3; i++) (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(!PAD_SHOWN(), "an idle controller showed the pad by itself");
            /* The first touch shows the pad and presses nothing, then or while it stays down; the
             * next one presses. */
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 31, circle_x, circle_y);
            seen = mbtn_test_sample(&lx, &ly);
            seen |= mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(PAD_SHOWN() && (seen & circle) == 0,
                        "the first touch did not just show the pad (0x%x)", seen);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 32, cross_x, cross_y);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK((seen & (cross | circle)) == cross, "the next touch gave 0x%x, expected Cross", seen);
            for (int i = 0; i < 4; i++) {
                SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTX, (Sint16)(i % 2 ? 5000 : -5000));
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(PAD_SHOWN() && (seen & cross) && lx == 128,
                            "an idle stick's drift hid the pad (sample %d: 0x%x %u)", i, seen, lx);
            }
            /* A button hides the pad, and the finger on Cross lets go. */
            SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_WEST, true);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(!PAD_SHOWN() && (seen & square) && !(seen & cross),
                        "a button on the controller did not take over (0x%x)", seen);
            SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_WEST, false);
            touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 32, circle_x, circle_y);
            for (int i = 0; i < 2; i++) seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(!PAD_SHOWN() && seen == 0, "a finger that moved showed or pressed the hidden pad (0x%x)",
                        seen);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 31, 0.0f, 0.0f);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 32, 0.0f, 0.0f);
            /* A trigger does too, and the stick past its dead zone. */
            for (int how = 0; how < 2; how++) {
                const int axis = how ? SDL_GAMEPAD_AXIS_LEFTY : SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                (void)touch_test_menu_tap(screen, 0.5f, 0.5f);
                (void)mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(PAD_SHOWN(), "a touch on nothing did not show the pad (%d)", how);
                SDL_SetJoystickVirtualAxis(joy, axis, 30000);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(!PAD_SHOWN() && (how ? ly > 200 : (seen & right_trigger) != 0),
                            "the controller's %s did not take over (0x%x %u)", how ? "stick" : "trigger",
                            seen, ly);
                SDL_SetJoystickVirtualAxis(joy, axis, how ? 0 : SDL_JOYSTICK_AXIS_MIN);
                (void)mbtn_test_sample(&lx, &ly);
            }
            /* A stick something holds over (a controller in a bag) hides the pad once. After a touch
             * it stays where it is and a little about it, and leaves the touch stick alone; let
             * go and pushed again it is used. */
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, 25000);
            (void)mbtn_test_sample(&lx, &ly);
            (void)touch_test_menu_tap(screen, 0.5f, 0.5f);
            for (int i = 0; i < 3; i++) {
                SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, (Sint16)(25000 + 700 * (i % 2)));
                (void)mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(PAD_SHOWN(), "a stick held over before the touch hid the pad (sample %d)", i);
            }
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 33, TOUCH_TEST_FROM_LEFT(0.26f), 0.78f);
            touch_test_finger(SDL_EVENT_FINGER_MOTION, screen, 33, TOUCH_TEST_FROM_LEFT(0.56f), 0.78f);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(PAD_SHOWN() && lx == 255 && ly == 128,
                        "the held controller stick took the touch stick's place (%u,%u)", lx, ly);
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, 0);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(PAD_SHOWN() && lx == 255, "the controller stick's return hid the pad");
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, 25000);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(!PAD_SHOWN() && lx == 128 && ly > 200,
                        "the stick pushed again did not take over (%u,%u)", lx, ly);
            SDL_SetJoystickVirtualAxis(joy, SDL_GAMEPAD_AXIS_LEFTY, 0);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 33, 0.0f, 0.0f);
            (void)mbtn_test_sample(&lx, &ly);
            /* A touch in the pause menu counts as well: the pad is there when the game goes on. */
            sdl3vk_set_input_claim(pause_test_sink, &sink);
            (void)touch_test_menu_tap(screen, 0.5f, 0.5f);
            sdl3vk_set_input_claim(NULL, NULL);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(PAD_SHOWN(), "a touch in the pause menu did not show the pad after it");
            SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_WEST, true);
            (void)mbtn_test_sample(&lx, &ly);
            SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_WEST, false);
            (void)mbtn_test_sample(&lx, &ly);
            /* The player's Off wins: no touch shows the pad or takes the game from the controller. */
            NkInputProfile *prof = (NkInputProfile *)(uintptr_t)sdl3vk_get_input_profile();
            prof->touch_pad_off = true;
            (void)touch_test_menu_tap(screen, cross_x, cross_y);
            TOUCH_CHECK(!PAD_SHOWN() && s_touch_pad_yields, "a touch showed the pad the player turned off");
            prof->touch_pad_off = false;
            TOUCH_CHECK(!PAD_SHOWN(), "a touch while the pad was off counted later");
            /* Played by touch, the controller's going neither pauses nor lets go of a finger, nor
             * does the one that takes its place, nor that one's going. */
            const SDL_JoystickID spare = SDL_AttachVirtualJoystick(&desc);
            if (spare) pause_test_allow_pad(spare);
            (void)mbtn_test_sample(&lx, &ly);
            (void)touch_test_menu_tap(screen, 0.5f, 0.5f);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 35, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
            (void)sdl3vk_take_pause_request();
            SDL_CloseJoystick(joy);
            SDL_DetachVirtualJoystick(id);
            for (int left = 1; left >= 0; left--) {
                (void)mbtn_test_sample(&lx, &ly);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK((left ? s_pad && SDL_GetGamepadID(s_pad) == spare : !s_pad) &&
                                (seen & cross) && PAD_SHOWN(),
                            "an unused controller's going let go of Cross or hid the pad (%d left: 0x%x)",
                            left, seen);
                TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                            "losing a controller nobody used paused the game (%d left)", left);
                if (left && spare) SDL_DetachVirtualJoystick(spare);
            }
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 35, 0.0f, 0.0f);
            (void)mbtn_test_sample(&lx, &ly);
#undef PAD_SHOWN
        }
        /* Connected again and not displaced by a touch, its going pauses and gives the pad back. */
        const SDL_JoystickID again = SDL_AttachVirtualJoystick(&desc);
        s_pad_filter_count = 0;   /* the virtual gamepads before it have gone */
        if (again) pause_test_allow_pad(again);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(s_pad != NULL && sdl3vk_touch_pad_view(960, 544, &view) == 0,
                    "a controller that connected again did not hide the pad");
        if (again) SDL_DetachVirtualJoystick(again);
        (void)mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(s_pad == NULL, "the virtual gamepad stayed open after it disconnected");
        TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_PAD_LOST,
                    "losing the controller in use did not pause the game");
        TOUCH_CHECK(sdl3vk_touch_pad_view(960, 544, &view) == 1,
                    "the pad does not show once the controller disconnected");
        touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 34, cross_x, cross_y);
        touch_test_finger(SDL_EVENT_FINGER_UP, screen, 34, cross_x, cross_y);
        seen = mbtn_test_sample(&lx, &ly);
        TOUCH_CHECK(seen & cross, "a tap on Cross right after the controller disconnected was not "
                    "seen (0x%x)", seen);
        for (SDL_FingerID f = 30; f <= 34; f++)
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, f, 0.0f, 0.0f);
        (void)mbtn_test_sample(&lx, &ly);

        /* A keyboard with arrow keys or a TV remote, which SDL opens on Android as a gamepad
         * with buttons and a D-pad but no stick and no hat: it is opened, and the touch pad
         * stays, drawn and pressed, a finger held as it connects still held. A D-pad pad with a
         * hat and no stick is a game controller and takes over. */
        {
            SDL_VirtualJoystickDesc remote;
            SDL_INIT_INTERFACE(&remote);
            remote.type = SDL_JOYSTICK_TYPE_GAMEPAD;
            remote.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
            remote.button_mask = (1u << SDL_GAMEPAD_BUTTON_SOUTH) | (1u << SDL_GAMEPAD_BUTTON_BACK) |
                                 (1u << SDL_GAMEPAD_BUTTON_DPAD_UP) |
                                 (1u << SDL_GAMEPAD_BUTTON_DPAD_DOWN) |
                                 (1u << SDL_GAMEPAD_BUTTON_DPAD_LEFT) |
                                 (1u << SDL_GAMEPAD_BUTTON_DPAD_RIGHT);
            remote.name = "Nakagawa touch selftest remote";
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 40, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
            const SDL_JoystickID rid = SDL_AttachVirtualJoystick(&remote);
            TOUCH_CHECK(rid != 0, "the virtual remote is unavailable: %s", SDL_GetError());
            if (rid) pause_test_allow_pad(rid);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(s_pad && SDL_GetGamepadID(s_pad) == rid,
                        "the virtual remote was not opened as a gamepad");
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(seen & cross, "a finger held on Cross as a remote connected was let go "
                        "(0x%x)", seen);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 41, circle_x, circle_y);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 41, circle_x, circle_y);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(seen & circle, "with a remote connected a tap on Circle was not seen (0x%x)",
                        seen);
            TOUCH_CHECK(sdl3vk_touch_pad_view(960, 544, &view) == 1,
                        "the pad hides with a remote connected");
            /* Removing the only open pad, a remote, neither pauses nor interrupts touch. */
            if (rid) SDL_DetachVirtualJoystick(rid);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                        "removing the selected remote requested a controller-lost pause");
            TOUCH_CHECK(!s_pad && (seen & cross) && sdl3vk_touch_pad_view(960, 544, &view) == 1,
                        "removing the remote did not leave touch visible and holding Cross (0x%x)",
                        seen);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 40, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);

            SDL_VirtualJoystickDesc hat_pad = remote;
            hat_pad.nhats = 1;
            hat_pad.name = "Nakagawa touch selftest hat pad";
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 42, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
            const SDL_JoystickID hid = SDL_AttachVirtualJoystick(&hat_pad);
            TOUCH_CHECK(hid != 0, "the virtual hat pad is unavailable: %s", SDL_GetError());
            if (hid) pause_test_allow_pad(hid);
            (void)mbtn_test_sample(&lx, &ly);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(s_pad != NULL && (seen & cross) == 0 &&
                            sdl3vk_touch_pad_view(960, 544, &view) == 0,
                        "a D-pad pad with a hat did not take over from the touch pad (0x%x)", seen);
            if (hid) SDL_DetachVirtualJoystick(hid);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 42, cross_x, cross_y);
            (void)mbtn_test_sample(&lx, &ly);
            (void)sdl3vk_take_pause_request();

            /* With the remote's buttons and no hat, one axis leaves touch on and two axes
             * make a stick that takes over. Check both sides of the boundary. */
            s_pad_filter_count = 0;   /* The previous virtual devices have all detached. */
            for (int axes = 1; axes <= 2; axes++) {
                const bool touch_expected = axes == 1;
                SDL_VirtualJoystickDesc axis_pad = remote;
                axis_pad.naxes = (Uint16)axes;
                axis_pad.axis_mask = (1u << axes) - 1u;
                axis_pad.name = "Nakagawa touch selftest axis pad";
                /* Removing the previous pad can select another gamepad. Leave the slot free
                 * for this pad's ADDED event. Removal will pick up any remaining pad. */
                if (s_pad) {
                    SDL_CloseGamepad(s_pad);
                    s_pad = NULL;
                    touch_pad_follow_pad();
                }
                touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 43, cross_x, cross_y);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(seen & cross, "Cross was not held before the %d-axis pad connected", axes);
                const SDL_JoystickID aid = SDL_AttachVirtualJoystick(&axis_pad);
                TOUCH_CHECK(aid != 0, "the virtual %d-axis pad is unavailable: %s", axes, SDL_GetError());
                if (aid) pause_test_allow_pad(aid);
                (void)mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(s_pad && SDL_GetGamepadID(s_pad) == aid,
                            "the active gamepad is not the virtual %d-axis pad", axes);
                SDL_Joystick *axis_joy = s_pad ? SDL_GetGamepadJoystick(s_pad) : NULL;
                TOUCH_CHECK(axis_joy && SDL_GetNumJoystickAxes(axis_joy) == axes &&
                                SDL_GetNumJoystickHats(axis_joy) == 0,
                            "the active joystick must have %d axes and no hat", axes);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(((seen & cross) != 0) == touch_expected,
                            "wrong held Cross state as the %d-axis pad connected (0x%x)", axes, seen);
                TOUCH_CHECK(sdl3vk_touch_pad_view(960, 544, &view) == touch_expected,
                            "wrong touch pad visibility with the %d-axis pad connected", axes);
                /* This tap presses Circle, or only shows the pad the controller hid (#5860). */
                touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 44, circle_x, circle_y);
                touch_test_finger(SDL_EVENT_FINGER_UP, screen, 44, circle_x, circle_y);
                seen = mbtn_test_sample(&lx, &ly);
                TOUCH_CHECK(((seen & circle) != 0) == touch_expected,
                            "wrong Circle tap state with the %d-axis pad connected (0x%x)", axes, seen);
                TOUCH_CHECK(sdl3vk_touch_pad_view(960, 544, &view) == 1,
                            "a tap did not show the touch pad with the %d-axis pad connected", axes);
                touch_test_finger(SDL_EVENT_FINGER_UP, screen, 43, cross_x, cross_y);
                (void)mbtn_test_sample(&lx, &ly);
                if (aid) SDL_DetachVirtualJoystick(aid);
                (void)mbtn_test_sample(&lx, &ly);
                (void)sdl3vk_take_pause_request();
            }

            /* A remote opened first does not hold a controller off (#4287), and the touch pad
             * follows the pad chosen (#4235): the controller that connects is chosen without a
             * pause and the touch pad hides, letting go of a finger held on it. Losing that
             * controller with the remote still connected pauses, falls back to the remote and
             * gives the touch pad back. */
            if (s_pad) {
                SDL_CloseGamepad(s_pad);
                s_pad = NULL;
                touch_pad_follow_pad();
            }
            const SDL_JoystickID kept = SDL_AttachVirtualJoystick(&remote);
            TOUCH_CHECK(kept != 0, "the virtual remote is unavailable: %s", SDL_GetError());
            if (kept) pause_test_allow_pad(kept);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(kept && s_pad && SDL_GetGamepadID(s_pad) == kept,
                        "a remote alone was not opened");
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 45, cross_x, cross_y);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK((seen & cross) && sdl3vk_touch_pad_view(960, 544, &view) == 1,
                        "with only a remote open the touch pad does not hold Cross (0x%x)", seen);
            SDL_VirtualJoystickDesc after_remote = desc;
            after_remote.name = "Nakagawa touch selftest controller after a remote";
            const SDL_JoystickID ctl = SDL_AttachVirtualJoystick(&after_remote);
            TOUCH_CHECK(ctl != 0, "the virtual controller is unavailable: %s", SDL_GetError());
            if (ctl) pause_test_allow_pad(ctl);
            (void)mbtn_test_sample(&lx, &ly);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(ctl && s_pad && SDL_GetGamepadID(s_pad) == ctl,
                        "a controller connected while a remote was open was not chosen");
            TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_NONE,
                        "a controller taking over from a remote paused the game");
            TOUCH_CHECK((seen & cross) == 0 && sdl3vk_touch_pad_view(960, 544, &view) == 0,
                        "the touch pad did not yield to a controller chosen over a remote (0x%x)",
                        seen);
            if (ctl) SDL_DetachVirtualJoystick(ctl);
            (void)mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(sdl3vk_take_pause_request() == SDL3VK_PAUSE_REQUEST_PAD_LOST,
                        "losing the chosen controller with a remote connected did not pause");
            TOUCH_CHECK(kept && s_pad && SDL_GetGamepadID(s_pad) == kept,
                        "losing the controller did not fall back to the remote");
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK((seen & cross) == 0 && sdl3vk_touch_pad_view(960, 544, &view) == 1,
                        "the touch pad did not come back clear with only the remote left (0x%x)",
                        seen);
            touch_test_finger(SDL_EVENT_FINGER_DOWN, screen, 46, circle_x, circle_y);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 46, circle_x, circle_y);
            seen = mbtn_test_sample(&lx, &ly);
            TOUCH_CHECK(seen & circle, "a tap on Circle after falling back to the remote was not "
                        "seen (0x%x)", seen);
            touch_test_finger(SDL_EVENT_FINGER_UP, screen, 45, cross_x, cross_y);
            if (kept) SDL_DetachVirtualJoystick(kept);
            (void)mbtn_test_sample(&lx, &ly);
            (void)sdl3vk_take_pause_request();
        }
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    }

    s_touch_routed = SDL3VK_TOUCH_ROUTED_DEFAULT;
    nk_touch_controls_init(&s_touch);
    sdl3vk_reset_input_profile();
    aim_reset();
    s_mouse_held = 0;
    nk_input_gate_init(&s_gate);
    s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    s_app_background = 0;
    s_surface_lost = 0;
    s_surface_proven = 0;
    s_key_head = 0;
    s_key_count = 0;
    s_button_pulse = s_pad_pulse = 0;
    s_buttons = 0;
    s_lx = s_ly = 128;
    /* The pad that was in use is selected again; a pad that arrived during the test, whose
     * arrival the filter refused, is found too. */
    if (s_pad) {
        SDL_CloseGamepad(s_pad);
        s_pad = NULL;
    }
    s_pad_filter_on = 0;
    s_pad_filter_count = 0;
    pad_consider(previous_id);
    pad_rescan(0);
    touch_pad_follow_pad();
    SDL_QuitSubSystem(SDL_INIT_EVENTS);
    return ok;
}

/* The touch checks do not depend on the PC's controllers (#4417): they run as the PC is, and again
 * with a controller that is not theirs connected, in use and holding Cross from before their first
 * poll to after their last. That controller is the one in use again afterwards. */
static int sdl3vk_touch_controls_selftest(void) {
    int ok = touch_controls_run();
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "touch_controls_selftest: SDL gamepad subsystem unavailable: %s\n",
                SDL_GetError());
        return 0;
    }
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.button_mask = (1u << (SDL_GAMEPAD_BUTTON_DPAD_RIGHT + 1)) - 1u;
    desc.name = "Nakagawa touch selftest stand-in for a real pad";
    const SDL_JoystickID previous_id = s_pad ? SDL_GetGamepadID(s_pad) : 0;
    if (s_pad) {
        SDL_CloseGamepad(s_pad);
        s_pad = NULL;
    }
    const SDL_JoystickID other = SDL_AttachVirtualJoystick(&desc);
    SDL_Joystick *joy = other ? SDL_OpenJoystick(other) : NULL;
    TOUCH_CHECK(joy != NULL, "the stand-in gamepad is unavailable: %s", SDL_GetError());
    uint8_t lx, ly;
    if (joy) {
        pad_consider(other);
        touch_pad_follow_pad();
        TOUCH_CHECK(s_pad && SDL_GetGamepadID(s_pad) == other, "the stand-in gamepad was not selected");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, true);
        if (!touch_controls_run()) {
            fprintf(stderr, "touch_controls_selftest: failed with another controller connected\n");
            ok = 0;
        }
        TOUCH_CHECK(s_pad && SDL_GetGamepadID(s_pad) == other && s_touch_pad_yields,
                    "the controller in use before the checks is not in use after them");
        TOUCH_CHECK(mbtn_test_sample(&lx, &ly) & NK_PSP_BTN_CROSS_BIT,
                    "the controller in use before the checks is not read after them");
        SDL_SetJoystickVirtualButton(joy, SDL_GAMEPAD_BUTTON_SOUTH, false);
        (void)mbtn_test_sample(&lx, &ly);
        SDL_CloseJoystick(joy);
    }
    if (other) SDL_DetachVirtualJoystick(other);
    (void)mbtn_test_sample(&lx, &ly);
    if (s_pad) {
        SDL_CloseGamepad(s_pad);
        s_pad = NULL;
    }
    pad_consider(previous_id);
    touch_pad_follow_pad();
    (void)sdl3vk_take_pause_request();
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    if (ok) printf("touch_controls_selftest: OK\n");
    return ok;
}
#undef TOUCH_TEST_FROM_RIGHT
#undef TOUCH_TEST_FROM_LEFT
#undef TOUCH_CHECK

/* Set while the lifecycle selftest holds its own SDL video reference: SDL_WasInit cannot tell
 * that reference from one sdl3vk leaked, so the per-step count then checks the gamepad
 * subsystem only, and the selftest checks video once after releasing its reference. */
static int s_lifecycle_test_holds_video = 0;

/* Objects sdl3vk_init can create, and its SDL subsystems, that are still held. */
static int lifecycle_live_objects(void) {
    static const PresentFrame empty;
    int n = (s_win != NULL) + (s_pad != NULL) + (s_inst != VK_NULL_HANDLE) +
            (s_validation_msgr != VK_NULL_HANDLE) + (s_surf != VK_NULL_HANDLE) +
            (s_dev != VK_NULL_HANDLE) + (s_pool != VK_NULL_HANDLE) + (s_cmd != VK_NULL_HANDLE) +
            (s_fence != VK_NULL_HANDLE) + (s_swap != VK_NULL_HANDLE) + s_sdl_subsystems;
    for (int i = 0; i < PRESENT_FRAMES; i++)
        n += memcmp(&s_frame[i], &empty, sizeof empty) != 0;
    for (size_t i = 0; i < sizeof(s_swap_sem_done) / sizeof(s_swap_sem_done[0]); i++)
        n += s_swap_sem_done[i] != VK_NULL_HANDLE;
    return n + (SDL_WasInit(s_lifecycle_test_holds_video ? SDL_INIT_GAMEPAD
                                                         : SDL_INIT_VIDEO | SDL_INIT_GAMEPAD) != 0);
}

/* A failed sdl3vk_init's selftest status: SKIP (77) while the host has no Vulkan presentation
 * (SDL video, the window, the instance, the surface or a device that presents to it), and a
 * failure (1) once init found a presenting device, because every later step is the renderer's
 * own. */
static int cap_test_init_status(void) {
    return s_init_found_device ? 1 : 77;
}

static int cap_test_init_failed(void) {
    const int status = cap_test_init_status();
    if (status == 77)
        fprintf(stderr, "gpu capture selftest: SKIP (Vulkan initialization unavailable)\n");
    else
        fprintf(stderr, "gpu capture selftest: sdl3vk_init failed after it found a presenting "
                        "device\n");
    return status;
}

/* The display may sleep while the game is paused, minimised or in the background, and is kept
 * awake in play (#3750): SDL's own screen-saver state after each change and each event pump. The
 * offscreen video driver, so the cell needs no display; a video subsystem already started keeps
 * its driver. Returns 1 when every check holds. */
static int sdl3vk_display_awake_selftest(void) {
    int ok = 1;
    const char *driver = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    char saved[64];
    (void)snprintf(saved, sizeof saved, "%s", driver ? driver : "");
    (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen");
    const bool started = SDL_InitSubSystem(SDL_INIT_VIDEO);
    (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, saved[0] ? saved : NULL);
    if (!started) {
        fprintf(stderr, "display_awake_selftest: SDL video unavailable: %s\n", SDL_GetError());
        return 0;
    }
    s_play_paused = 0;
    s_display_kept_awake = -1;
    s_app_background = 0;
#define AWAKE_CHECK(cond, what)                                                       \
    do {                                                                              \
        if (!(cond)) {                                                                \
            fprintf(stderr, "display_awake_selftest: %s\n", what);                    \
            ok = 0;                                                                   \
        }                                                                             \
    } while (0)
    /* In play the display is kept awake, even when the system's setting allowed sleep. */
    (void)SDL_EnableScreenSaver();
    int quit = 0;
    poll_input(&quit);
    AWAKE_CHECK(!SDL_ScreenSaverEnabled(), "in play, the display may still sleep");
    sdl3vk_set_play_paused(1);
    AWAKE_CHECK(SDL_ScreenSaverEnabled(), "paused, the display is still kept awake");
    poll_input(&quit);
    AWAKE_CHECK(SDL_ScreenSaverEnabled(), "an event pump while paused kept the display awake");
    sdl3vk_set_play_paused(0);
    AWAKE_CHECK(!SDL_ScreenSaverEnabled(), "back in play, the display may still sleep");
    /* Minimised (sdl3vk_window_minimized, which a background event also sets): the next pump
     * lets the display sleep, and the one after the restore keeps it awake again. The window
     * is reported minimised through the selftest-build seam, since the host's own events (a
     * foreground event on Windows among them) may clear the background flag at any pump. */
#ifdef SR_VIDEOREC_SELFTEST
    s_window_minimized_fault = 1;
    poll_input(&quit);
    AWAKE_CHECK(SDL_ScreenSaverEnabled(), "minimised, the display is still kept awake");
    s_window_minimized_fault = 0;
    poll_input(&quit);
    AWAKE_CHECK(!SDL_ScreenSaverEnabled(), "restored, the display may still sleep");
#endif
#undef AWAKE_CHECK
    s_play_paused = 0;
    s_display_kept_awake = -1;
    s_app_background = 0;
    SDL_QuitSubSystem(SDL_INIT_VIDEO);
    return ok;
}

/* A display that still holds every frame slot. */
static VkResult lifecycle_fence_pending(VkDevice dev, VkFence fence) {
    (void)dev; (void)fence;
    return VK_NOT_READY;
}

/* Creates a bare keep-alive instance for repeated init/shutdown cycles, opting into
 * VK_KHR_portability_enumeration when the loader advertises it (MoltenVK), on macOS/iOS only, as
 * sdl3vk_init does. */
static VkInstance selftest_create_keep_instance(void) {
    VkInstanceCreateInfo keep_ci = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
#if defined(__APPLE__)
    const char *keep_ext[1];
    uint32_t nx = 0;
    VkExtensionProperties *xs = NULL;
    if (vkEnumerateInstanceExtensionProperties(NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
        (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
        if (vkEnumerateInstanceExtensionProperties(NULL, &nx, xs) == VK_SUCCESS) {
            for (uint32_t i = 0; i < nx; i++) {
                if (strcmp(xs[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                    keep_ext[0] = "VK_KHR_portability_enumeration";
                    keep_ci.enabledExtensionCount = 1;
                    keep_ci.ppEnabledExtensionNames = keep_ext;
                    keep_ci.flags |= (VkInstanceCreateFlags)0x00000001u;
                    break;
                }
            }
        }
        free(xs);
    }
#endif
    VkInstance keep = VK_NULL_HANDLE;
    (void)vkCreateInstance(&keep_ci, NULL, &keep);
    return keep;
}

/* Init unwind, repeated shutdown and re-init (#1377). A failure injected at each fallible step
 * of sdl3vk_init in turn must leave no Vulkan object, window or SDL subsystem alive and raise no
 * validation error (with validation on, vkDestroyDevice and vkDestroyInstance report any child
 * the unwind missed). Returns 0, 77 when Vulkan is unavailable, or 1. */
static int sdl3vk_lifecycle_selftest(void) {
    /* Use the first real init to check a controller already attached at startup (#4458).
     * Hold our own SDL reference across init, and let only the virtual device be opened. */
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        fprintf(stderr, "touch startup selftest: SDL gamepad unavailable: %s\n", SDL_GetError());
        return 1;
    }
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.naxes = 2;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_LEFTX) | (1u << SDL_GAMEPAD_AXIS_LEFTY);
    desc.name = "Nakagawa startup touch selftest controller";
    const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc);
    if (!id) {
        fprintf(stderr, "touch startup selftest: cannot attach virtual controller: %s\n", SDL_GetError());
        SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
        return 1;
    }
    const int saved_touch = s_touch_routed;
    const char *touch_setting = getenv("SR_TOUCH_PAD");
    /* Only an explicit off would override the desktop fixture's touch routing. */
    char off_setting[4] = {0};
    if (!sdl3vk_touch_pad_setting(touch_setting)) {
        snprintf(off_setting, sizeof off_setting, "%s", touch_setting);
        if (!cap_test_setenv("SR_TOUCH_PAD", "1")) {
            fprintf(stderr, "touch startup selftest: cannot enable SR_TOUCH_PAD\n");
            SDL_DetachVirtualJoystick(id);
            SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
            return 1;
        }
    }
    s_touch_routed = 1;
    s_pad_filter_on = 1;
    s_pad_filter_count = 0;
    pause_test_allow_pad(id);
    /* The settings folder's gamecontrollerdb.txt is read as a game starts (#2576). */
    static const char pad_guid[] = "03000000341200007a56000000000000";
    char pads[NK_MAX_PATH], pad_line[128], pad_diag[160] = "";
    snprintf(pad_line, sizeof(pad_line), "%s,Startup,a:b3,platform:%s,", pad_guid, SDL_GetPlatform());
    const bool pads_ready = nk_platform_set_app_data_dir_override("startup_pads") &&
        nk_platform_mkdir_p("startup_pads/config") &&
        nk_pad_mappings_path(pads, sizeof(pads)) == NK_OK &&
        nk_pad_mappings_save(pads, pad_line, pad_diag, sizeof(pad_diag)) == NK_OK;
    const int started = sdl3vk_init("Nakagawa GPU lifecycle selftest");
    int startup_ok = 1;
    if (pads_ready) (void)remove(pads);
    (void)cap_test_rmdir("startup_pads/config");
    (void)cap_test_rmdir("startup_pads");
    (void)nk_platform_set_app_data_dir_override(NULL);
    if (started) {
        char *mapping = SDL_GetGamepadMappingForGUID(SDL_StringToGUID(pad_guid));
        if (!pads_ready || !mapping) {
            fprintf(stderr, "touch startup selftest: init did not read gamecontrollerdb.txt: %s\n", pad_diag);
            startup_ok = 0;
        }
        SDL_free(mapping);
        /* The game window cannot be made smaller than a dialog can be read in.
         * MUTANT: sdl3vk_create_window sets no minimum size -- the window reports 0 x 0. */
        int min_w = 0, min_h = 0;
        SDL_GetWindowMinimumSize(s_win, &min_w, &min_h);
        if (min_w != DIALOG_UI_WINDOW_MIN_W || min_h != DIALOG_UI_WINDOW_MIN_H) {
            fprintf(stderr, "window selftest: the game window's minimum size is %d x %d, not %d x %d\n",
                    min_w, min_h, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H);
            startup_ok = 0;
        }
        if (!s_pad || SDL_GetGamepadID(s_pad) != id || !sdl3vk_touch_routed()) {
            fprintf(stderr, "touch startup selftest: init did not select the virtual controller with touch enabled\n");
            startup_ok = 0;
        }
        NkTouchPadView view;
        if (sdl3vk_touch_pad_view(960, 544, &view) != 0) {
            fprintf(stderr, "touch startup selftest: touch pad visible before the first input poll\n");
            startup_ok = 0;
        }
        /* Route a finger directly: polling SDL would let the queued ADDED refresh touch
         * and mask a missing refresh in init. Place the finger in the Cross zone. */
        float w, h;
        NkTouchArea area;
        touch_window_area(&w, &h, &area);
        SDL_TouchFingerEvent finger = { .type = SDL_EVENT_FINGER_DOWN, .touchID = 1, .fingerID = 1,
            .x = (area.x + area.w - 0.26f * area.h) / w, .y = (area.y + 0.71f * area.h) / h };
        touch_route(&finger);
        uint32_t held;
        nk_touch_controls_sample(&s_touch, &held, NULL, NULL);
        if ((held | s_button_pulse) & NK_PSP_BTN_CROSS_BIT) {
            fprintf(stderr, "touch startup selftest: touch pressed Cross before the first input poll\n");
            startup_ok = 0;
        }
        finger.type = SDL_EVENT_FINGER_UP;
        touch_route(&finger);
    }
    s_touch_routed = saved_touch;
    if (off_setting[0] && !cap_test_setenv("SR_TOUCH_PAD", off_setting)) {
        fprintf(stderr, "touch startup selftest: cannot restore SR_TOUCH_PAD\n");
        startup_ok = 0;
    }
    if (!SDL_DetachVirtualJoystick(id)) {
        fprintf(stderr, "touch startup selftest: cannot detach virtual controller: %s\n", SDL_GetError());
        startup_ok = 0;
    }
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
    s_pad_filter_on = 0;
    s_pad_filter_count = 0;
    if (!startup_ok) {
        if (started) sdl3vk_shutdown();
        return 1;
    }
    if (!started) return cap_test_init_failed();
    printf("touch startup selftest: OK\n");
    const int steps = s_init_steps;
    const int errors = sdl3vk_validation_error_count();
    int ok = 1;
    /* #2648: sdl3vk_uses_cpu reports the running device's own Vulkan type, read here from the
     * device sdl3vk hands out, and no presenter that is not running reports a CPU device. */
    {
        Sdl3VkInfo vi;
        VkPhysicalDeviceProperties pp;
        memset(&pp, 0, sizeof pp);
        const int have = sdl3vk_get_vk(&vi) && vi.physical;
        if (have) vkGetPhysicalDeviceProperties((VkPhysicalDevice)vi.physical, &pp);
        const bool cpu = have && pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        if (!have || sdl3vk_uses_cpu() != cpu) {
            fprintf(stderr, "lifecycle: sdl3vk_uses_cpu() is %d for device type %d\n",
                    (int)sdl3vk_uses_cpu(), (int)pp.deviceType);
            ok = 0;
        }
    }
    /* #3390: only macOS asks the loader for portability drivers. Everywhere else the instance gets
     * no flag and no extension beyond SDL's own and the validation messenger's, even when the
     * loader advertises VK_KHR_portability_enumeration, as desktop loaders do. */
    {
        Sdl3VkInfo vi;
        memset(&vi, 0, sizeof vi);
        Uint32 want_ext = 0;
        uint32_t want_flags = 0;
        const char *const *sdl = SDL_Vulkan_GetInstanceExtensions(&want_ext);
#if defined(__APPLE__)
        bool listed = false, from_sdl = false;
        uint32_t nx = 0;
        VkExtensionProperties *xs = NULL;
        if (vkEnumerateInstanceExtensionProperties(NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
            (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL &&
            vkEnumerateInstanceExtensionProperties(NULL, &nx, xs) == VK_SUCCESS)
            for (uint32_t i = 0; i < nx; i++)
                listed |= strcmp(xs[i].extensionName, "VK_KHR_portability_enumeration") == 0;
        free(xs);
        for (Uint32 i = 0; sdl && i < want_ext; i++)
            from_sdl |= strcmp(sdl[i], "VK_KHR_portability_enumeration") == 0;
        if (listed) want_flags = 0x00000001u;
        if (listed && !from_sdl) want_ext++;
#endif
        if (s_validation_on) want_ext++;
        if (!sdl || !sdl3vk_get_vk(&vi) || vi.instance_flags != want_flags ||
            vi.instance_extensions != want_ext) {
            fprintf(stderr, "lifecycle: the instance was made with flags 0x%x and %u extension(s), "
                            "want 0x%x and %u\n", vi.instance_flags, vi.instance_extensions,
                    want_flags, (unsigned)want_ext);
            ok = 0;
        }
    }
    if (!s_validation_on) {
        fprintf(stderr, "lifecycle: SR_VULKAN_VALIDATION=1 did not reach sdl3vk_init; "
                        "the validation layer is off\n");
        ok = 0;
    }
    /* The test's own instance keeps the driver loaded between the cycles below: the NVIDIA
     * Windows driver was seen to fault in a worker thread of its own when it is unloaded and
     * loaded again many times in quick succession. It is not one of sdl3vk's objects. */
    VkInstance keep = selftest_create_keep_instance();
    /* The test holds its own SDL video reference across the cycles too. sdl3vk_shutdown
     * releases only its own (SDL_QuitSubSystem), so the video backend's display connection
     * stays open instead of being reopened some 70 times: under xvfb on a loaded CI runner
     * one reconnect was seen to fail ("x11 not available"), which the loop then reported as
     * an unwind at the wrong step. sdl3vk's own objects are still counted below; a video
     * reference it leaked in any cycle is caught once the test releases its own. */
    const int keep_video = SDL_InitSubSystem(SDL_INIT_VIDEO) ? 1 : 0;
    s_lifecycle_test_holds_video = keep_video;
    sdl3vk_shutdown();
    sdl3vk_shutdown();
    if (lifecycle_live_objects() != 0) {
        fprintf(stderr, "lifecycle: %d object(s) alive after shutdown\n", lifecycle_live_objects());
        ok = 0;
    }
    for (int step = 1; ok && step <= steps; step++) {
        s_init_fault_step = step;
        int inited = sdl3vk_init("Nakagawa GPU lifecycle selftest");
        s_init_fault_step = 0;
        int live = lifecycle_live_objects();
        /* A device found before the injected failure is not the running presenter. */
        if (sdl3vk_uses_cpu() || s_cpu_device) {
            fprintf(stderr, "lifecycle: init step %d of %d failed and still reports a CPU "
                            "device\n", step, steps);
            ok = 0;
        }
        if (inited || s_init_steps != step || live != 0) {
            fprintf(stderr, "lifecycle: init step %d of %d failed (%s) and left %d object(s) alive\n",
                    step, steps, inited || s_init_steps != step ? "not where injected" : "as injected",
                    live);
            ok = 0;
        }
        /* SDL_Init failing is a host without Vulkan presentation (SKIP); the last step failing,
         * on a host whose device was found, is a renderer failure, never a SKIP. */
        const int status = cap_test_init_status();
        if ((step == 1 && status != 77) || (step == steps && status != 1)) {
            fprintf(stderr, "lifecycle: init step %d of %d failed with selftest status %d (want %d)\n",
                    step, steps, status, step == 1 ? 77 : 1);
            ok = 0;
        }
    }
    /* A failure at each checked step of a present (#1377) is reported; the renderer is
     * terminal exactly when the step leaves a frame, or an acquired image, that cannot be
     * handed back; a terminal renderer refuses the next present, a recovered one presents it;
     * and shutdown and re-init leave no object alive and raise no validation error. A
     * suboptimal acquire is presented, not rebuilt over with its image still acquired. */
    static const struct {
        const char *name;
        int step;
        VkResult result;
        int want, terminal;     /* the faulted present's result; the renderer state after it */
    } pcases[] = {
        { "frame fence wait",       PSTEP_FRAME_WAIT,  VK_ERROR_DEVICE_LOST,          -1, 1 },
        { "acquire, out of memory", PSTEP_ACQUIRE,     VK_ERROR_OUT_OF_HOST_MEMORY,   -1, 0 },
        { "acquire, device lost",   PSTEP_ACQUIRE,     VK_ERROR_DEVICE_LOST,          -1, 1 },
        { "acquire, suboptimal",    PSTEP_ACQUIRE,     VK_SUBOPTIMAL_KHR,              1, 0 },
        { "image fence wait",       PSTEP_IMAGE_WAIT,  VK_ERROR_DEVICE_LOST,          -1, 1 },
        { "command buffer reset",   PSTEP_RESET_CMD,   VK_ERROR_OUT_OF_DEVICE_MEMORY, -1, 1 },
        { "command buffer begin",   PSTEP_BEGIN_CMD,   VK_ERROR_OUT_OF_HOST_MEMORY,   -1, 1 },
        { "command buffer end",     PSTEP_END_CMD,     VK_ERROR_OUT_OF_DEVICE_MEMORY, -1, 1 },
        { "fence reset",            PSTEP_RESET_FENCE, VK_ERROR_OUT_OF_DEVICE_MEMORY, -1, 1 },
        { "submit",                 PSTEP_SUBMIT,      VK_ERROR_DEVICE_LOST,          -1, 1 },
    };
    static uint32_t px[PSP_W * PSP_H];
    const int npcases = (int)(sizeof pcases / sizeof pcases[0]);
    for (int i = 0; ok && i < npcases; i++) {
        if (!sdl3vk_init("Nakagawa GPU lifecycle selftest")) {
            fprintf(stderr, "lifecycle: re-init before present case '%s' failed\n", pcases[i].name);
            ok = 0;
            break;
        }
        /* Every frame submitted once, so the next present waits on its frame's fence. */
        int warm = 1;
        for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
        /* The image fence wait runs only when the acquired image was last drawn by the other
         * frame, which a swapchain whose image count is a multiple of PRESENT_FRAMES never
         * does: mark every image as drawn by the other frame (its fence was submitted above). */
        if (pcases[i].step == PSTEP_IMAGE_WAIT)
            for (uint32_t k = 0; k < s_swap_n; k++)
                s_swap_img_fence[k] = s_frame[(s_frame_cursor + 1) % PRESENT_FRAMES].fence;
        s_pstep_fault = pcases[i].step;
        s_pstep_fault_result = pcases[i].result;
        int got = 0, presents = 0;
        while (s_pstep_fault != PSTEP_NONE && presents < 8) {
            got = sdl3vk_present_rgba(px);
            presents++;
        }
        int reached = s_pstep_fault == PSTEP_NONE;
        s_pstep_fault = PSTEP_NONE;
        int terminal = sdl3vk_renderer_terminal();
        int reported = s_terminal_reported;
        int after = sdl3vk_present_rgba(px);
        /* One line names the transition, whichever step printed it; the refused present after
         * it prints none. */
        unsigned lines = s_terminal_lines;
        sdl3vk_shutdown();
        int live = lifecycle_live_objects();
        if (!warm || !reached || got != pcases[i].want || terminal != pcases[i].terminal ||
            reported != terminal || lines != (unsigned)terminal ||
            after != (pcases[i].terminal ? -1 : 1) || live != 0) {
            fprintf(stderr, "lifecycle: present fault '%s': warm=%d reached=%d present=%d (want %d) "
                            "terminal=%d (want %d, named %d in %u line(s)) next present=%d, %d "
                            "object(s) alive after shutdown\n", pcases[i].name, warm, reached, got,
                    pcases[i].want, terminal, pcases[i].terminal, reported, lines, after, live);
            ok = 0;
        }
    }
    /* Two faults the renderer goes on from. An armed capture whose readback buffer cannot be
     * made has acquired nothing yet: the capture fails and the next presents are shown. A
     * suboptimal present whose rebuild finds the window minimized (a 0x0 surface) was shown:
     * the old swapchain stays, and the next presents are shown. Neither leaves an image or a
     * semaphore behind for the validation layer to report. */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "capture buffer allocation" : "suboptimal present, minimized";
        if (!sdl3vk_init("Nakagawa GPU lifecycle selftest")) {
            fprintf(stderr, "lifecycle: re-init before present case '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int errors_before = sdl3vk_validation_error_count();
        int warm = 1;
        for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
        int armed = 1;
        if (c == 0) {
            armed = sr_capture_arm("selftest_lifecycle.ppm");
            s_pstep_fault = PSTEP_CAP_ALLOC;
            s_pstep_fault_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        } else {
            s_swap_extent_zero_fault = 1;
            s_pstep_fault = PSTEP_PRESENT;
            s_pstep_fault_result = VK_SUBOPTIMAL_KHR;
        }
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_pstep_fault == PSTEP_NONE && s_swap_extent_zero_fault == 0;
        s_pstep_fault = PSTEP_NONE;
        s_swap_extent_zero_fault = 0;
        const int capture = c == 0 ? sr_capture_result() : -1;
        const int terminal = sdl3vk_renderer_terminal();
        int after = 1;
        for (int k = 0; k <= PRESENT_FRAMES; k++) after &= sdl3vk_present_rgba(px) == 1;
        const int verrors = sdl3vk_validation_error_count() - errors_before;
        sdl3vk_shutdown();
        remove("selftest_lifecycle.ppm");
        const int live = lifecycle_live_objects();
        const int want = c == 0 ? -1 : 1;
        if (!warm || !armed || !reached || got != want || capture != -1 || terminal || !after ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "lifecycle: present fault '%s': warm=%d armed=%d reached=%d present=%d "
                            "(want %d) capture=%d (want -1) terminal=%d (want 0) next presents "
                            "shown=%d, %d validation error(s), %d object(s) alive after "
                            "shutdown\n", name, warm, armed, reached, got, want, capture,
                    terminal, after, verrors, live);
            ok = 0;
        }
    }
    /* A minimized window that keeps its surface: the acquire finds the swapchain out of date and the
     * rebuild finds no pixels, so the present fails, and it says that the window showed nothing. A
     * busy display with the window there does not. */
    if (ok && sdl3vk_init("Nakagawa GPU lifecycle selftest")) {
        int warm = 1;
        for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
        const int seen = !sdl3vk_present_unseen();
        sdl3vk_set_present_nowait(1);
        s_fence_status_fn = lifecycle_fence_pending;
        const int busy = sdl3vk_present_rgba(px);
        const int busy_unseen = sdl3vk_present_unseen();
        s_fence_status_fn = NULL;
        sdl3vk_set_present_nowait(0);
        s_swap_extent_zero_fault = 1;
        s_pstep_fault = PSTEP_ACQUIRE;
        s_pstep_fault_result = VK_ERROR_OUT_OF_DATE_KHR;
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_pstep_fault == PSTEP_NONE && s_swap_extent_zero_fault == 0;
        s_pstep_fault = PSTEP_NONE;
        s_swap_extent_zero_fault = 0;
        const int unseen = sdl3vk_present_unseen();
        const int terminal = sdl3vk_renderer_terminal();
        const int after = sdl3vk_present_rgba(px) == 1;
        sdl3vk_shutdown();
        if (!warm || !seen || !reached || got != -1 || !unseen || busy != SDL3VK_PRESENT_DISPLAY_BUSY ||
            busy_unseen || terminal || !after) {
            fprintf(stderr, "lifecycle: a present to a minimized window: warm=%d seen before=%d reached=%d "
                            "present=%d (want -1) unseen=%d (want 1), a busy display=%d (want %d) unseen=%d "
                            "(want 0), terminal=%d, next shown=%d\n", warm, seen, reached, got, unseen, busy,
                    SDL3VK_PRESENT_DISPLAY_BUSY, busy_unseen, terminal, after);
            ok = 0;
        }
    } else if (ok) {
        fprintf(stderr, "lifecycle: init before the minimized present failed\n");
        ok = 0;
    }
    /* A file capture's fence wait is the present's own (wait_present_frame). With
     * SR_GPU_TIMESTAMPS the captured frame's GPU time is read like any other present's. A failed
     * wait leaves the renderer terminal, as the copy into the readback buffer may still be
     * running; the frame was presented, so the present reports it shown and the capture fails.
     * Every slot is waited first, so the capture's wait is the only fence wait the present
     * makes. */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "captured frame's GPU time" : "capture fence wait, device lost";
        char saved_ts[64] = {0};
        const char *ts_env = getenv("SR_GPU_TIMESTAMPS");
        if (ts_env) snprintf(saved_ts, sizeof saved_ts, "%s", ts_env);
        if (c == 0 && !cap_test_setenv("SR_GPU_TIMESTAMPS", "1")) {
            fprintf(stderr, "lifecycle: cannot set SR_GPU_TIMESTAMPS\n");
            ok = 0;
            break;
        }
        const int inited = sdl3vk_init("Nakagawa GPU lifecycle selftest");
        if (c == 0 && !cap_test_setenv("SR_GPU_TIMESTAMPS", saved_ts[0] ? saved_ts : "0")) {
            fprintf(stderr, "lifecycle: cannot restore SR_GPU_TIMESTAMPS\n");
            ok = 0;
        }
        if (!inited) {
            fprintf(stderr, "lifecycle: re-init before present case '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int pool = s_pts_pool != VK_NULL_HANDLE;
        int warm = 1;
        for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
        warm &= wait_all_present_frames();
        const uint64_t timed_before = s_pts_timed;
        const int armed = sr_capture_arm("selftest_lifecycle.ppm");
        if (c == 1) {
            s_pstep_fault = PSTEP_FRAME_WAIT;
            s_pstep_fault_result = VK_ERROR_DEVICE_LOST;
        }
        const PresentFrame *f = &s_frame[s_frame_cursor];
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_pstep_fault == PSTEP_NONE;
        s_pstep_fault = PSTEP_NONE;
        const int capture = sr_capture_result();
        const int terminal = sdl3vk_renderer_terminal();
        const int reported = s_terminal_reported;
        const uint64_t timed = s_pts_timed - timed_before;
        const int ts_left = f->ts_written;
        const int after = sdl3vk_present_rgba(px);
        /* The failed capture wait prints the one line naming the transition (#1377). */
        const unsigned lines = s_terminal_lines;
        sdl3vk_shutdown();
        remove("selftest_lifecycle.ppm");
        const int live = lifecycle_live_objects();
        const int want_capture = c == 0 ? 1 : -1;
        const uint64_t want_timed = c == 0 && pool ? 1u : 0u;
        if (!warm || !armed || !reached || got != 1 || capture != want_capture ||
            terminal != c || reported != c || lines != (unsigned)c || after != (c ? -1 : 1) ||
            (c == 0 && (timed != want_timed || ts_left)) || live != 0) {
            fprintf(stderr, "lifecycle: present case '%s': warm=%d armed=%d reached=%d present=%d "
                            "(want 1) capture=%d (want %d) terminal=%d named %d in %u line(s) "
                            "(want %d) next present=%d, GPU times read %llu (want %llu, pool %d, "
                            "left %d), %d object(s) alive after shutdown\n", name, warm, armed,
                    reached, got, capture, want_capture, terminal, reported, lines, c, after,
                    (unsigned long long)timed, (unsigned long long)want_timed, pool, ts_left, live);
            ok = 0;
        }
    }
    /* VK_INCOMPLETE from the physical-device or the instance-layer list is a success: the
     * entries written are valid. Init still finds the device, and the validation layer the run
     * asked for, and shutdown leaves nothing alive. */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "physical devices" : "instance layers";
        s_enum_incomplete_fault = c == 0 ? ENUM_FAULT_DEVICES : ENUM_FAULT_LAYERS;
        const int inited = sdl3vk_init("Nakagawa GPU lifecycle selftest");
        const int reached = s_enum_incomplete_fault == 0;
        s_enum_incomplete_fault = 0;
        const int validated = s_validation_on && s_validation_msgr != VK_NULL_HANDLE;
        if (inited) sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!inited || !reached || !validated || live != 0) {
            fprintf(stderr, "lifecycle: VK_INCOMPLETE from the %s list: init %d (want 1), fault "
                            "reached %d, validation layer on %d, %d object(s) alive after "
                            "shutdown\n", name, inited, reached, validated, live);
            ok = 0;
        }
    }
    if (keep) vkDestroyInstance(keep, NULL);
    if (keep_video) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        s_lifecycle_test_holds_video = 0;
        if (SDL_WasInit(SDL_INIT_VIDEO) != 0) {
            fprintf(stderr, "lifecycle: SDL video still initialised after the cycles "
                            "(a reference sdl3vk_init took was not released)\n");
            ok = 0;
        }
    }
    if (sdl3vk_validation_error_count() != errors) {
        fprintf(stderr, "lifecycle: %d validation error(s) during the unwinds\n",
                sdl3vk_validation_error_count() - errors);
        ok = 0;
    }
    if (!ok) return 1;
    printf("gpu lifecycle selftest: init unwind at each of %d steps OK; %d present faults OK\n",
           steps, npcases + 4);
    return 0;
}

/* ---- the graphics again after a lost device (#5857) -----------------------------------------
 * Each place of the presenter that can meet VK_ERROR_DEVICE_LOST gets it made up once, in a game's
 * present and in the pause menu's: one line names the loss, sdl3vk_device_restart makes the graphics
 * again, and the pictures shown after it are those of a run that lost nothing. Then two losses in a
 * row, one that never ends (the driver does not come back, or loses every new device at once), the
 * second between two tries, and a window closed while it waits. All of it runs under the validation
 * layer, which reports an object of the old device that is used, or left behind. */
static unsigned s_restart_test_released, s_restart_test_made, s_restart_test_kept;
static unsigned s_restart_test_lose;   /* the coming makes whose new device is lost at once */

static void restart_test_release(void) { s_restart_test_released++; }
static void restart_test_keep_alive(void) { s_restart_test_kept++; }

static int restart_test_make(void) {
    Sdl3VkInfo vi;
    if (!sdl3vk_get_vk(&vi)) return 0;
    s_restart_test_made++;
    if (!s_restart_test_lose) return 1;
    s_restart_test_lose--;
    sdl3vk_device_lost_made_up();
    sdl3vk_device_lost_at("a selftest's work on the new device");
    return 1;   /* the user says all is well: the loss alone must fail the try */
}

static const Sdl3VkDeviceUsers k_restart_test_users = {
    restart_test_release, restart_test_make, restart_test_keep_alive
};

/* Presents `px`, captured, and hashes the file: the picture the presenter was given to show. */
static uint64_t restart_test_picture(const uint32_t *px) {
    const char *path = "selftest_restart.ppm";
    uint64_t h = 0;
    if (sr_capture_arm(path) && sdl3vk_present_rgba(px) == 1 && sr_capture_result() == 1) {
        FILE *f = fopen(path, "rb");
        int c;
        h = UINT64_C(0xcbf29ce484222325);
        while (f && (c = fgetc(f)) != EOF) { h ^= (uint64_t)c; h *= UINT64_C(0x100000001b3); }
        if (f) fclose(f);
        else h = 0;
    }
    remove(path);
    return h;
}

/* An overlay present does not wait for the display (#5042): it answers busy, and the pause loop calls
 * it again. The checks that show one picture after another do the same through these. */
enum { OVERLAY_TEST_TRIES = 5000 };
static int overlay_test_scaled(const void *px, int pitch, int w, int h) {
    int r = SDL3VK_OVERLAY_BUSY;
    for (int i = 0; i < OVERLAY_TEST_TRIES && r == SDL3VK_OVERLAY_BUSY; i++) {
        if (i) SDL_Delay(1);
        r = sdl3vk_present_overlay_scaled(px, pitch, w, h);
    }
    return r;
}
static int overlay_test_show(const void *px, int pitch) {
    int r = SDL3VK_OVERLAY_BUSY;
    for (int i = 0; i < OVERLAY_TEST_TRIES && r == SDL3VK_OVERLAY_BUSY; i++) {
        if (i) SDL_Delay(1);
        r = sdl3vk_present_overlay(px, pitch);
    }
    return r;
}
static int overlay_test_layers(const void *base_px, int base_pitch, const void *menu_px, int menu_pitch,
                               int w, int h) {
    int r = SDL3VK_OVERLAY_BUSY;
    for (int i = 0; i < OVERLAY_TEST_TRIES && r == SDL3VK_OVERLAY_BUSY; i++) {
        if (i) SDL_Delay(1);
        r = sdl3vk_present_overlay_layers(base_px, base_pitch, menu_px, menu_pitch, w, h);
    }
    return r;
}

/* The pause menu's two layers, uploaded and shown: sdl3vk_present_overlay_layers' result. */
static int restart_test_overlay(int single) {
    int w = 0, h = 0, rgba = 0;
    if (sdl3vk_overlay_extent(&w, &h, &rgba) != 1) return -9;
    uint32_t *layer = (uint32_t *)calloc((size_t)w * (size_t)h, 4u);
    if (!layer) return -9;
    const int r = single ? overlay_test_show(layer, w * 4)
                         : overlay_test_layers(layer, w * 4, layer, w * 4, w, h);
    free(layer);
    return r;
}

static int sdl3vk_restart_selftest(void) {
    enum { GAME, MENU, MENU_ONE_IMAGE, IDLE };
    static const struct { const char *name; int where, step; } cases[] = {
        { "game: frame fence wait",  GAME, PSTEP_FRAME_WAIT },
        { "game: acquire",           GAME, PSTEP_ACQUIRE },
        { "game: image fence wait",  GAME, PSTEP_IMAGE_WAIT },
        { "game: submit",            GAME, PSTEP_SUBMIT },
        { "game: present",           GAME, PSTEP_PRESENT },
        { "menu: upload submit",     MENU, PSTEP_OVL_SUBMIT },
        { "menu: upload fence wait", MENU, PSTEP_OVL_WAIT },
        { "menu: frame fence wait",  MENU, PSTEP_FRAME_WAIT },
        { "menu: acquire",           MENU, PSTEP_ACQUIRE },
        { "menu: image fence wait",  MENU, PSTEP_IMAGE_WAIT },
        { "menu: submit",            MENU, PSTEP_SUBMIT },
        { "menu: present",           MENU, PSTEP_PRESENT },
        { "one image: upload submit",     MENU_ONE_IMAGE, PSTEP_OVL_SUBMIT },
        { "one image: upload fence wait", MENU_ONE_IMAGE, PSTEP_OVL_WAIT },
        { "one image: acquire",           MENU_ONE_IMAGE, PSTEP_ACQUIRE },
        { "one image: submit",            MENU_ONE_IMAGE, PSTEP_SUBMIT },
        { "one image: present",           MENU_ONE_IMAGE, PSTEP_PRESENT },
        { "swapchain rebuild: queue idle", IDLE, PSTEP_NONE },
    };
    static uint32_t px[PSP_W * PSP_H], px2[PSP_W * PSP_H];
    for (uint32_t i = 0; i < PSP_W * PSP_H; i++) {
        px[i] = 0xff000000u | (i * 2654435761u >> 8);
        px2[i] = px[i] ^ 0x00ffffffu;
    }
    if (!sdl3vk_init("Nakagawa GPU restart selftest")) return cap_test_init_failed();
    const int errors = sdl3vk_validation_error_count();
    int ok = 1;
    const uint64_t want = restart_test_picture(px), want2 = restart_test_picture(px2);
    const uint64_t saved_interval = s_restart_interval_ns;
    s_restart_interval_ns = 0;
    const int ncases = (int)(sizeof cases / sizeof cases[0]);
    for (int i = 0; ok && i < ncases; i++) {
        s_restart_tries = 0;
        s_terminal_lines = 0;
        s_restart_test_released = s_restart_test_made = 0;
        int warm = want != 0 && want2 != 0 && want != want2;
        for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
        /* The menu's upload waits for every frame, so a frame or an image is left to wait for only
         * when it shows its last picture again. */
        const int again = cases[i].where == MENU &&
                          (cases[i].step == PSTEP_FRAME_WAIT || cases[i].step == PSTEP_IMAGE_WAIT);
        if (again) for (int k = 0; k < PRESENT_FRAMES + 1; k++)
            warm &= (k ? overlay_test_layers(NULL, 0, NULL, 0, 0, 0) : restart_test_overlay(0)) == 1;
        if (cases[i].step == PSTEP_IMAGE_WAIT)
            for (uint32_t k = 0; k < s_swap_n; k++)
                s_swap_img_fence[k] = s_frame[(s_frame_cursor + 1) % PRESENT_FRAMES].fence;
        const unsigned losses = sdl3vk_device_losses();
        s_pstep_fault = cases[i].step;
        s_pstep_fault_result = VK_ERROR_DEVICE_LOST;
        int got = 0;
        if (cases[i].where == IDLE) {
            s_idle_fault_result = VK_ERROR_DEVICE_LOST;
            got = create_swapchain() ? 1 : -1;
        } else {
            for (int k = 0; k < 8 && !got; k++) {
                const int shown = cases[i].where == GAME ? sdl3vk_present_rgba(px)
                                : again ? overlay_test_layers(NULL, 0, NULL, 0, 0, 0)
                                : restart_test_overlay(cases[i].where == MENU_ONE_IMAGE);
                if (s_pstep_fault == PSTEP_NONE) got = shown;
            }
        }
        const int reached = s_pstep_fault == PSTEP_NONE;
        s_pstep_fault = PSTEP_NONE;
        const int lost = sdl3vk_device_lost(), terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const int named = strstr(sdl3vk_device_loss_text(), "VK_ERROR_DEVICE_LOST; the last work") != NULL;
        const int refused = sdl3vk_present_rgba(px);
        const int back = sdl3vk_device_restart(&k_restart_test_users);
        const int fresh = s_dev != VK_NULL_HANDLE && s_restart_test_made == 1u && s_restart_test_released == 1u;
        const int menu = cases[i].where == GAME ? 1 : restart_test_overlay(cases[i].where == MENU_ONE_IMAGE);
        const uint64_t a = restart_test_picture(px), b = restart_test_picture(px2);
        if (!warm || !reached || got != -1 || !lost || !terminal || lines != 1u || !named ||
            sdl3vk_device_losses() != losses + 1u || refused != -1 || back != 1 || !fresh || menu != 1 ||
            a != want || b != want2 || sdl3vk_renderer_terminal() || sdl3vk_device_lost()) {
            fprintf(stderr, "restart: '%s': warm=%d reached=%d result=%d (want -1) lost=%d terminal=%d in "
                            "%u line(s), named=%d refused=%d restart=%d (want 1) users made=%u released=%u "
                            "menu after=%d pictures %s\n", cases[i].name, warm, reached, got, lost, terminal,
                    lines, named, refused, back, s_restart_test_made, s_restart_test_released, menu,
                    a == want && b == want2 ? "equal" : "DIFFER");
            ok = 0;
        }
    }
    /* Twice in a row: the graphics just made again are lost at the next present. */
    if (ok) {
        s_restart_tries = 0;
        int back = 1;
        for (int k = 0; k < 2; k++) {
            sdl3vk_present_fault_inject(VK_ERROR_DEVICE_LOST);
            back &= sdl3vk_present_rgba(px) == -1 && sdl3vk_device_restart(&k_restart_test_users) == 1;
        }
        const uint64_t a = restart_test_picture(px);
        if (!back || a != want || s_restart_tries != 2u) {
            fprintf(stderr, "restart: twice in a row: back=%d tries=%u (want 2) picture %s\n", back,
                    s_restart_tries, a == want ? "equal" : "DIFFERS");
            ok = 0;
        }
    }
    /* A driver that needs a while: two tries fail, the third works, one interval between each two. */
    if (ok) {
        s_restart_tries = 0;
        s_restart_try_ns = 0;
        s_restart_interval_ns = UINT64_C(60000000);
        s_restart_fail_tries = 2;
        sdl3vk_present_fault_inject(VK_ERROR_DEVICE_LOST);
        (void)sdl3vk_present_rgba(px);
        SDL_Event tap;
        SDL_zero(tap);
        tap.type = SDL_EVENT_KEY_DOWN;
        tap.key.scancode = SDL_SCANCODE_RETURN;
        tap.key.key = SDLK_RETURN;
        tap.key.down = true;
        sdl3vk_init_input_profile();
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        const int keys = s_key_count;
        const int pushed = SDL_PushEvent(&tap);
        s_restart_test_kept = 0;
        const uint64_t t0 = SDL_GetTicksNS();
        const int back = sdl3vk_device_restart(&k_restart_test_users);
        const uint64_t took = SDL_GetTicksNS() - t0;
        const int kept = s_key_count != keys;
        sdl3vk_set_text_claim(0);
        if (!pushed || back != 1 || s_restart_tries != 3u || took < UINT64_C(120000000) || kept ||
            s_restart_test_kept < 2u ||
            restart_test_picture(px) != want) {
            fprintf(stderr, "restart: two failed tries: restart=%d tries=%u (want 3) after %llu ms (want "
                            "120 or more), a key pressed meanwhile kept=%d (want 0), online service=%u "
                            "(want at least 2)\n", back, s_restart_tries,
                    (unsigned long long)(took / 1000000u), kept, s_restart_test_kept);
            ok = 0;
        }
        s_restart_interval_ns = 0;
    }
    /* The card of before is not back, and a slower kind is there: it is taken after five tries. */
    if (ok) {
        const int rank = s_card_rank;
        s_restart_tries = 0;
        s_card_rank = -1;   /* better than any card */
        sdl3vk_present_fault_inject(VK_ERROR_DEVICE_LOST);
        (void)sdl3vk_present_rgba(px);
        const int back = sdl3vk_device_restart(&k_restart_test_users);
        if (back != 1 || s_restart_tries != RESTART_CARD_WAITS + 1u || s_card_rank != rank ||
            restart_test_picture(px) != want) {
            fprintf(stderr, "restart: only a slower card: restart=%d tries=%u (want %u)\n", back,
                    s_restart_tries, RESTART_CARD_WAITS + 1u);
            ok = 0;
        }
    }
    /* For ever: no driver comes back, or every new device is lost at once. The tries end, the
     * renderer is terminal for good, and nothing of it is left. */
    for (int c = 0; ok && c < 2; c++) {
        if (!s_dev) {
            sdl3vk_shutdown();
            if (!sdl3vk_init("Nakagawa GPU restart selftest")) { ok = 0; break; }
        }
        s_restart_tries = 0;
        s_restart_test_made = 0;
        if (c == 0) s_restart_fail_tries = 1000;
        else s_restart_test_lose = 1000;
        sdl3vk_present_fault_inject(VK_ERROR_DEVICE_LOST);
        (void)sdl3vk_present_rgba(px);
        const int back = sdl3vk_device_restart(&k_restart_test_users);
        s_restart_fail_tries = s_restart_test_lose = 0;
        const int again = sdl3vk_device_restart(&k_restart_test_users);
        const unsigned made = s_restart_test_made;
        if (back != -1 || again != -1 || s_restart_tries != RESTART_TRIES || sdl3vk_device_lost() ||
            !sdl3vk_renderer_terminal() || s_dev || s_inst || sdl3vk_present_rgba(px) != -1 ||
            made != (c ? RESTART_TRIES : 0u) || sdl3vk_overlay_extent(NULL, NULL, NULL) != -1) {
            fprintf(stderr, "restart: for ever (%s): restart=%d then %d (want -1, -1) after %u tries (want "
                            "%u) lost=%d terminal=%d device kept=%d users made %u time(s)\n",
                    c ? "each new device lost" : "no driver", back, again, s_restart_tries, RESTART_TRIES,
                    sdl3vk_device_lost(), sdl3vk_renderer_terminal(), s_dev != VK_NULL_HANDLE, made);
            ok = 0;
        }
    }
    /* The window closed while the next try is waited for: the restart ends at once. */
    if (ok) {
        sdl3vk_shutdown();
        if (!sdl3vk_init("Nakagawa GPU restart selftest")) ok = 0;
        s_restart_interval_ns = UINT64_C(60000000000);
        s_restart_try_ns = SDL_GetTicksNS();
        sdl3vk_present_fault_inject(VK_ERROR_DEVICE_LOST);
        (void)sdl3vk_present_rgba(px);
        SDL_Event quit_ev;
        SDL_zero(quit_ev);
        quit_ev.type = SDL_EVENT_QUIT;
        const int pushed = SDL_PushEvent(&quit_ev);
        const int back = sdl3vk_device_restart(&k_restart_test_users);
        if (!pushed || back != 0 || s_restart_tries != 0u || sdl3vk_poll() != 0) {
            fprintf(stderr, "restart: window closed while waiting: restart=%d (want 0) tries=%u (want 0)\n",
                    back, s_restart_tries);
            ok = 0;
        }
    }
    s_restart_interval_ns = saved_interval;
    s_restart_fail_tries = s_restart_test_lose = 0;
    sdl3vk_shutdown();
    if (lifecycle_live_objects() != 0 || sdl3vk_validation_error_count() != errors) {
        fprintf(stderr, "restart: %d object(s) alive after shutdown, %d validation error(s)\n",
                lifecycle_live_objects(), sdl3vk_validation_error_count() - errors);
        ok = 0;
    }
    if (!ok) return 1;
    printf("gpu restart selftest: %d places that lose the device OK; twice in a row, a slow driver, no "
           "driver, every new device lost, and a closed window OK\n", ncases);
    return 0;
}

/* ---- window-surface loss (#360) -----------------------------------------------------------
 * Android destroys the window's surface when the app goes to the background and makes a new one
 * when it comes back. A lost surface is replaced: the old swapchain and VkSurfaceKHR go, a new
 * surface is made for the same window and checked for presentation, and a swapchain is built on
 * it, while the device and what was made on it (the frame ring, its images, the command pool)
 * stay. The present that met the loss is not shown and the next one is. While the platform has
 * no window surface (SDL's background events, or no surface to make one from), presents are not
 * shown (SDL3VK_PRESENT_DISPLAY_BUSY) and the renderer is not terminal. A new surface that cannot
 * be made in the foreground or cannot be presented to, and a lost device, stay terminal with one
 * line. The recovering cases run twice in one session, as the device check does ("Home, wait ten
 * seconds, resume, twice"). Returns 0, 77 when Vulkan is unavailable, or 1. */

static int surface_test_push(Uint32 type) {
    SDL_Event ev;
    SDL_zero(ev);
    ev.type = type;
    ev.common.timestamp = SDL_GetTicksNS();
    return SDL_PushEvent(&ev) ? 1 : 0;
}

/* What the platform does while a start waits for its surface (s_start_surface_fn). */
enum { START_BACK, START_BLINK, START_QUIT };
static int s_start_plan, s_start_turns;
static void start_test_surface(int turn) {
    if (!turn) {
        if (s_start_plan == START_BLINK) {
            (void)surface_test_push(SDL_EVENT_WILL_ENTER_BACKGROUND);
            (void)surface_test_push(SDL_EVENT_DID_ENTER_FOREGROUND);
        }
        return;
    }
    s_start_turns++;
    if (s_start_plan == START_BACK && s_start_turns == 3) s_no_window_surface_fault = 0;
    /* Pushed after the turn's own pump, so SDL hands it out at the next turn's poll. */
    if (s_start_plan == START_QUIT && s_start_turns == 2) (void)surface_test_push(SDL_EVENT_QUIT);
    if (s_start_turns > 20) s_no_window_surface_fault = 0;   /* a wait that never ends fails */
}

/* #5089: stand-ins for the platform window SDL holds (the ANativeWindow on Android), which can
 * change at any read. Each surface is really made from the selftest's own SDL window; these
 * pointers are only compared, and our references to them counted (#5435). A read returns `first` for the first
 * `switch_at` reads after surface_test_windows, then `then`. The activity's window is the one SDL
 * last read, unless g_surface_activity_window says otherwise. */
static char g_surface_test_windows[4];
static void *g_surface_window_first, *g_surface_window_then;
static unsigned g_surface_window_switch_at, g_surface_window_reads;

static void *g_surface_window_read, *g_surface_activity_window;
static int g_surface_activity_none, g_surface_make_fault;
static int g_surface_window_refs[4];     /* ours, by window */
static int g_surface_window_misuse;      /* a second reference, one too many given back, one given
                                          * back under a live surface, or a window used without one */

static void *surface_test_window(void) {
    g_surface_window_read = g_surface_window_reads++ < g_surface_window_switch_at
                                ? g_surface_window_first : g_surface_window_then;
    return g_surface_window_read;
}

static int *surface_test_refs(const void *w) {
    for (unsigned i = 0; i < 4u; i++)
        if (w == &g_surface_test_windows[i]) return &g_surface_window_refs[i];
    g_surface_window_misuse++;
    return &g_surface_window_refs[0];
}

static int surface_test_held(void) {
    int held = 0;
    for (unsigned i = 0; i < 4u; i++) held += g_surface_window_refs[i];
    return held;
}

static void *surface_test_take(void) {
    void *const w = g_surface_activity_window ? g_surface_activity_window : g_surface_window_read;
    if (g_surface_activity_none || !w) return NULL;
    if (surface_test_held() != 0) g_surface_window_misuse++;
    (*surface_test_refs(w))++;
    return w;
}

static void surface_test_give_back(void *w) {
    if (--*surface_test_refs(w) != 0 || s_surf != VK_NULL_HANDLE) g_surface_window_misuse++;
}

static VkResult surface_test_make(void *w, VkSurfaceKHR *out) {
    if (*surface_test_refs(w) != 1) g_surface_window_misuse++;
    if (g_surface_make_fault) {
        g_surface_make_fault = 0;
        return VK_ERROR_NATIVE_WINDOW_IN_USE_KHR;
    }
    return SDL_Vulkan_CreateSurface(s_win, s_inst, NULL, out) ? VK_SUCCESS : VK_ERROR_UNKNOWN;
}

static const SurfaceWindowCalls s_surface_test_calls = {
    surface_test_window, surface_test_take, surface_test_give_back, surface_test_make,
};

static const char *surface_test_window_name(const void *w) {
    static const char *const names[4] = { "a", "b", "c", "d" };
    for (unsigned i = 0; i < 4u; i++)
        if (w == &g_surface_test_windows[i]) return names[i];
    return w ? "another" : "none";
}

static void surface_test_windows(void *first, unsigned switch_at, void *then) {
    g_surface_window_first = first;
    g_surface_window_switch_at = switch_at;
    g_surface_window_then = then;
    g_surface_window_reads = 0;
}

static int surface_test_warm(const uint32_t *px) {
    int warm = 1;
    for (int k = 0; k < PRESENT_FRAMES; k++) warm &= sdl3vk_present_rgba(px) == 1;
    return warm;
}

static int sdl3vk_surface_selftest(void) {
    static uint32_t px[PSP_W * PSP_H];
    if (!sdl3vk_init("Nakagawa GPU surface selftest")) return cap_test_init_failed();
    sdl3vk_shutdown();
    const int errors = sdl3vk_validation_error_count();
    int ok = 1, cases = 0;
    /* As in the lifecycle selftest: the test's own instance and SDL video reference keep the
     * driver and the display connection up across the init cycles below. */
    VkInstance keep = selftest_create_keep_instance();
    const int keep_video = SDL_InitSubSystem(SDL_INIT_VIDEO) ? 1 : 0;
    s_lifecycle_test_holds_video = keep_video;

    /* (a) The surface is lost at the acquire, or at the present (which was enqueued, so its
     * semaphore wait still runs). */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "surface lost at the acquire" : "surface lost at the present";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const VkDevice dev = s_dev;
        const VkCommandPool pool = s_pool;
        const VkImage fbimg = s_frame[0].fbimg;
        for (int rep = 0; ok && rep < 2; rep++) {
            const uint64_t surf0 = s_surface_gen, sc0 = sdl3vk_swapchain_generation();
            const int armed = sr_capture_arm("selftest_surface.ppm");
            if (c == 0) {
                s_pstep_fault = PSTEP_ACQUIRE;
                s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            } else {
                sdl3vk_present_fault_inject(VK_ERROR_SURFACE_LOST_KHR);
            }
            const int got = sdl3vk_present_rgba(px);
            const int reached = s_pstep_fault == PSTEP_NONE && !s_present_fault_armed;
            s_pstep_fault = PSTEP_NONE;
            sdl3vk_present_fault_clear();
            const int capture = sr_capture_result();
            const int terminal = sdl3vk_renderer_terminal();
            const unsigned lines = s_terminal_lines;
            const uint64_t surfaces = s_surface_gen - surf0;
            const uint64_t chains = sdl3vk_swapchain_generation() - sc0;
            const int next = sdl3vk_present_rgba(px);
            const int after = surface_test_warm(px);
            const int kept = s_dev == dev && s_pool == pool && s_frame[0].fbimg == fbimg;
            remove("selftest_surface.ppm");
            if (!warm || !armed || !reached || got != -1 || capture != -1 || terminal ||
                lines != 0 || surfaces != 1 || chains == 0 || next != 1 || !after || !kept) {
                fprintf(stderr, "surface: '%s' (loss %d): warm=%d armed=%d reached=%d present=%d "
                                "(want -1) capture=%d (want -1) terminal=%d in %u line(s) (want 0) "
                                "surfaces replaced %llu (want 1) swapchains made %llu (want >0) "
                                "next present=%d (want 1) later shown=%d device objects kept=%d\n",
                        name, rep + 1, warm, armed, reached, got, capture, terminal, lines,
                        (unsigned long long)surfaces, (unsigned long long)chains, next, after,
                        kept);
                ok = 0;
            }
        }
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': %d validation error(s), %d object(s) alive after "
                            "shutdown\n", name, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (b) No window surface: the app is in the background (SDL's own events, sent as SDL sends
     * them on Android, to the watch alone), or the surface was lost before those events arrived and the platform has none to
     * make a new one from. Presents are not shown and nothing is terminal; on the return the
     * surface is replaced and the next present is shown. */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "background and return" : "surface lost with no window surface";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        for (int rep = 0; ok && rep < 2; rep++) {
            const uint64_t surf0 = s_surface_gen, sc0 = sdl3vk_swapchain_generation();
            const uint64_t busy0 = sdl3vk_present_busy_count();
            int reached = 1, got;
            if (c == 0) {
                app_test_leave();
                got = sdl3vk_present_rgba(px);
            } else {
                s_no_window_surface_fault = 1;
                s_pstep_fault = PSTEP_ACQUIRE;
                s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
                got = sdl3vk_present_rgba(px);
                reached = s_pstep_fault == PSTEP_NONE;
                s_pstep_fault = PSTEP_NONE;
            }
            int busy = 1;
            for (int k = 0; k < 3; k++) busy &= sdl3vk_present_rgba(px) == SDL3VK_PRESENT_DISPLAY_BUSY;
            const uint64_t busy_n = sdl3vk_present_busy_count() - busy0;
            const int held_terminal = sdl3vk_renderer_terminal();
            const uint64_t held_surfaces = s_surface_gen - surf0;
            const int held_marked = s_surface_withheld;   /* the line marking the start was printed */
            const int held_unseen = sdl3vk_present_unseen();
            if (c == 0) {
                app_test_return();
            } else {
                s_no_window_surface_fault = 0;
            }
            const int back = sdl3vk_present_rgba(px);
            const int back_unseen = sdl3vk_present_unseen();
            const uint64_t surfaces = s_surface_gen - surf0;
            const uint64_t chains = sdl3vk_swapchain_generation() - sc0;
            const int after = surface_test_warm(px);
            if (!held_unseen || back_unseen) {
                fprintf(stderr, "surface: '%s' (round %d): the window can show nothing read %d, and %d on "
                                "return (want 1 and 0)\n", name, rep + 1, held_unseen, back_unseen);
                ok = 0;
            }
            const int want_got = c == 0 ? SDL3VK_PRESENT_DISPLAY_BUSY : -1;
            const uint64_t want_busy = c == 0 ? 4u : 3u;
            if (!warm || !reached || got != want_got || !busy || busy_n != want_busy ||
                held_terminal || held_surfaces != 0 || back != 1 || surfaces != 1 || chains == 0 ||
                !after || sdl3vk_renderer_terminal() || s_terminal_lines != 0 || !held_marked ||
                s_surface_withheld) {
                fprintf(stderr, "surface: '%s' (round %d): warm=%d reached=%d first "
                                "present=%d (want %d) later presents not shown=%d, %llu counted "
                                "(want %llu) terminal=%d surfaces made with none %llu (want 0) "
                                "present on return=%d (want 1) surfaces replaced %llu (want 1) "
                                "swapchains made %llu (want >0) later shown=%d terminal lines %u "
                                "held back marked %d then %d (want 1 then 0)\n",
                        name, rep + 1, warm, reached, got, want_got, busy,
                        (unsigned long long)busy_n, (unsigned long long)want_busy, held_terminal,
                        (unsigned long long)held_surfaces, back, (unsigned long long)surfaces,
                        (unsigned long long)chains, after, s_terminal_lines, held_marked,
                        s_surface_withheld);
                ok = 0;
            }
        }
        s_no_window_surface_fault = 0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': %d validation error(s), %d object(s) alive after "
                            "shutdown\n", name, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (c) What stays terminal: one line names it and the next present is refused. */
    static const struct {
        const char *name;
        int create_fault, support_fault, at_present;
        VkResult result;
    } neg[] = {
        { "new surface cannot be made",         1, 0, 0, VK_ERROR_SURFACE_LOST_KHR },
        { "new surface cannot be presented to", 0, 1, 0, VK_ERROR_SURFACE_LOST_KHR },
        { "device lost at the acquire",         0, 0, 0, VK_ERROR_DEVICE_LOST },
        { "device lost at the present",         0, 0, 1, VK_ERROR_DEVICE_LOST },
        { "new surface cannot be made after a lost present", 1, 0, 1, VK_ERROR_SURFACE_LOST_KHR },
    };
    for (size_t i = 0; ok && i < sizeof neg / sizeof neg[0]; i++) {
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", neg[i].name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        s_surface_create_fault = neg[i].create_fault;
        s_surface_support_fault = neg[i].support_fault;
        if (neg[i].at_present) {
            sdl3vk_present_fault_inject((int)neg[i].result);
        } else {
            s_pstep_fault = PSTEP_ACQUIRE;
            s_pstep_fault_result = neg[i].result;
        }
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_pstep_fault == PSTEP_NONE && !s_present_fault_armed &&
                            s_surface_create_fault == 0 && s_surface_support_fault == 0;
        s_pstep_fault = PSTEP_NONE;
        sdl3vk_present_fault_clear();
        s_surface_create_fault = s_surface_support_fault = 0;
        const int terminal = sdl3vk_renderer_terminal();
        const int reported = s_terminal_reported;
        const int next = sdl3vk_present_rgba(px);
        const unsigned lines = s_terminal_lines;
        const uint64_t surfaces = s_surface_gen - surf0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || !reached || got != -1 || !terminal || !reported || lines != 1 || next != -1 ||
            surfaces != 0 || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d reached=%d present=%d (want -1) terminal=%d "
                            "named %d in %u line(s) (want 1, 1, 1) next present=%d (want -1) "
                            "surfaces replaced %llu (want 0), %d validation error(s), %d "
                            "object(s) alive after shutdown\n", neg[i].name, warm, reached, got,
                    terminal, reported, lines, next, (unsigned long long)surfaces, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (c2) The start (#5500): the platform takes the window's surface away while sdl3vk_init opens
     * the window. The start waits for it and opens; a quit ends the wait; a failure with the
     * window there stops at once. */
    static const struct {
        const char *name;
        int swap_fault, create_fault, absent, plan;
        int want_init, want_closed, want_turns;
    } starts[] = {
        { "start with no surface, back after three turns",  SWAP_LOST_NONE, 1, 1, START_BACK, 1, 0, 3 },
        { "start, away and back in one poll",               SWAP_LOST_NONE, 1, 0, START_BLINK, 1, 0, 0 },
        { "start, surface gone as the swapchain is made",   SWAP_LOST_CAPS_WINDOW_GONE, 0, 0, START_BACK, 1, 0, 3 },
        { "start with no surface, closed while it waits",   SWAP_LOST_NONE, 1, 1, START_QUIT, 0, 1, 3 },
        { "start, surface cannot be made",                  SWAP_LOST_NONE, 1, 0, START_BACK, 0, 0, 0 },
        { "start, surface lost with the window there",      SWAP_LOST_CAPS, 0, 0, START_BACK, 0, 0, 0 },
    };
    for (size_t i = 0; ok && i < sizeof starts / sizeof starts[0]; i++) {
        s_swap_surface_lost_fault = starts[i].swap_fault;
        s_surface_create_fault = starts[i].create_fault;
        s_no_window_surface_fault = starts[i].absent;
        s_start_plan = starts[i].plan;
        s_start_turns = 0;
        s_start_surface_fn = start_test_surface;
        const int init = sdl3vk_init("Nakagawa GPU surface selftest");
        s_start_surface_fn = NULL;
        const int closed = sdl3vk_start_closed();
        const int shown = init && surface_test_warm(px);
        SrAwayPeriod held;
        const unsigned away = init ? sdl3vk_take_away_periods(&held, 1u) : 0u;
        const int verrors = sdl3vk_validation_error_count();
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (init != starts[i].want_init || closed != starts[i].want_closed ||
            s_start_turns != starts[i].want_turns || shown != starts[i].want_init || away != 0u ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': init=%d (want %d) closed=%d (want %d) turns waited %d "
                            "(want %d) shown=%d away periods %u (want 0), %d validation error(s), "
                            "%d object(s) alive after shutdown\n", starts[i].name, init,
                    starts[i].want_init, closed, starts[i].want_closed, s_start_turns,
                    starts[i].want_turns, shown, away, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (d) The pause overlay meets the same loss at its acquire or its present: it is told to
     * compose its image again for the new swapchain, and shows it; when the new surface cannot be
     * made it is terminal with one line. */
    for (int c = 0; c < 4; c++) {
        const int at_present = c & 1, create_fault = c >> 1;
        const char *name = c == 0 ? "pause overlay, lost at the acquire"
                         : c == 1 ? "pause overlay, lost at the present"
                         : c == 2 ? "pause overlay, lost at the acquire, new surface cannot be made"
                                  : "pause overlay, lost at the present, new surface cannot be made";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        int ow = 0, oh = 0, orgba = 0, ow2 = 0, oh2 = 0;
        int shown = 0, lost = 0, reached = 0, again = 0, terminal = 1;
        unsigned lines = 0;
        uint64_t surfaces = 0;
        uint32_t *opx = NULL;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
            (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
            shown = overlay_test_show(opx, ow * 4);
            const uint64_t surf0 = s_surface_gen;
            s_surface_create_fault = create_fault;
            s_pstep_fault = at_present ? PSTEP_PRESENT : PSTEP_ACQUIRE;
            s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            lost = overlay_test_show(NULL, 0);
            reached = s_pstep_fault == PSTEP_NONE && s_surface_create_fault == 0;
            s_pstep_fault = PSTEP_NONE;
            s_surface_create_fault = 0;
            terminal = sdl3vk_renderer_terminal();
            lines = s_terminal_lines;
            surfaces = s_surface_gen - surf0;
            if (sdl3vk_overlay_extent(&ow2, &oh2, &orgba) > 0 && ow2 == ow && oh2 == oh)
                again = overlay_test_show(opx, ow * 4);
            else if (create_fault)
                again = overlay_test_show(opx, ow * 4);   /* refused: -1 */
        }
        free(opx);
        sdl3vk_overlay_release();
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        const int want_lost = create_fault ? -1 : 2, want_again = create_fault ? -1 : 1;
        if (!warm || shown != 1 || !reached || lost != want_lost || terminal != create_fault ||
            lines != (unsigned)create_fault || surfaces != (uint64_t)!create_fault ||
            again != want_again || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d shown=%d reached=%d present on the loss=%d "
                            "(want %d) terminal=%d in %u line(s) (want %d) surfaces replaced %llu "
                            "(want %d) %dx%d then %dx%d, next present=%d (want %d), %d validation "
                            "error(s), %d object(s) alive after shutdown\n", name, warm, shown,
                    reached, lost, want_lost, terminal, lines, create_fault,
                    (unsigned long long)surfaces, !create_fault, ow, oh, ow2, oh2, again,
                    want_again, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (e) The surface is lost while the swapchain is rebuilt after a suboptimal present (a
     * rotation or fold as Home destroys the window): at the capabilities query or at
     * vkCreateSwapchainKHR. The suboptimal frame was shown; the renderer is not terminal, and the
     * next present replaces the surface and is shown. */
    for (int c = 0; c < 2; c++) {
        const char *name = c == 0 ? "surface lost at the rebuild's capabilities query"
                                  : "surface lost at the rebuild's vkCreateSwapchainKHR";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        s_pstep_fault = PSTEP_PRESENT;
        s_pstep_fault_result = VK_SUBOPTIMAL_KHR;
        s_swap_surface_lost_fault = c == 0 ? SWAP_LOST_CAPS : SWAP_LOST_CREATE;
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_pstep_fault == PSTEP_NONE && s_swap_surface_lost_fault == SWAP_LOST_NONE;
        s_pstep_fault = PSTEP_NONE;
        s_swap_surface_lost_fault = SWAP_LOST_NONE;
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const int next = sdl3vk_present_rgba(px);
        const uint64_t surfaces = s_surface_gen - surf0;
        const int after = surface_test_warm(px);
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || !reached || got != 1 || terminal || lines != 0 || next != 1 || surfaces != 1 ||
            !after || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d reached=%d suboptimal present=%d (want 1) "
                            "terminal=%d in %u line(s) (want 0) next present=%d (want 1) surfaces "
                            "replaced %llu (want 1) later shown=%d, %d validation error(s), %d "
                            "object(s) alive after shutdown\n", name, warm, reached, got, terminal,
                    lines, next, (unsigned long long)surfaces, after, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (f) A new surface lost at its first swapchain, and an unenqueued present whose rebuild finds
     * the surface lost. A surface lost at the present is replaced in that present; when the new
     * one is lost at once with the platform's window still there, every new surface would go the
     * same way: terminal with one line, and no further surface is made. When the window went with
     * it (Android clears SDL's window pointer before it abandons the surface), presents are not
     * shown until the window is back, and then the surface is replaced. A present that was not
     * enqueued rebuilds the swapchain to hand its image back; a surface lost there is replaced by
     * the next present, for a game frame and for the pause overlay. */
    for (int c = 0; c < 4; c++) {
        const char *name = c == 0 ? "new surface lost at once, window still there"
                         : c == 1 ? "new surface lost at once as the window goes"
                         : c == 2 ? "unenqueued present, rebuild finds the surface lost"
                                  : "pause overlay, unenqueued present, rebuild finds the surface lost";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        int got = 0, reached = 0, busy = 1, held_surfaces = 0, back = 0, after = 0, shown = 1;
        int held_terminal = 0, held_marked = 0, want_got = -1, want_back = 1, loss_terminal = 0;
        int held_extent = 0;
        uint64_t want_surfaces = 1;
        if (c < 2) {
            sdl3vk_present_fault_inject(VK_ERROR_SURFACE_LOST_KHR);
            s_swap_surface_lost_fault = c == 0 ? SWAP_LOST_CAPS : SWAP_LOST_CAPS_WINDOW_GONE;
            got = sdl3vk_present_rgba(px);
            /* With the window still there, the present that met the loss ends it: no second
             * replacement is tried. */
            loss_terminal = sdl3vk_renderer_terminal();
            reached = !s_present_fault_armed && s_swap_surface_lost_fault == SWAP_LOST_NONE;
            sdl3vk_present_fault_clear();
            s_swap_surface_lost_fault = SWAP_LOST_NONE;
            for (int k = 0; k < 3; k++) {
                const int r = sdl3vk_present_rgba(px);
                busy &= r == (c == 0 ? -1 : SDL3VK_PRESENT_DISPLAY_BUSY);
            }
            /* With the window gone there is no swapchain: the pause overlay's extent query
             * says there is nothing to show now (0), not a terminal renderer (-1), so a pause
             * open in this state goes on waiting for the window. */
            if (c == 1) {
                int ew = 0, eh = 0, ergba = 0;
                held_extent = sdl3vk_overlay_extent(&ew, &eh, &ergba);
            }
            held_terminal = sdl3vk_renderer_terminal();
            held_surfaces = (int)(s_surface_gen - surf0);
            held_marked = s_surface_withheld;
            s_no_window_surface_fault = 0;
            back = sdl3vk_present_rgba(px);
            if (c == 0) {
                want_back = -1;
            } else {
                want_surfaces = 2;
                after = surface_test_warm(px);
            }
        } else if (c == 2) {
            sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_HOST_MEMORY);
            s_swap_surface_lost_fault = SWAP_LOST_CREATE;
            got = sdl3vk_present_rgba(px);
            reached = !s_present_fault_armed && s_swap_surface_lost_fault == SWAP_LOST_NONE;
            sdl3vk_present_fault_clear();
            s_swap_surface_lost_fault = SWAP_LOST_NONE;
            held_terminal = sdl3vk_renderer_terminal();
            back = sdl3vk_present_rgba(px);
            after = surface_test_warm(px);
        } else {
            int ow = 0, oh = 0, orgba = 0;
            uint32_t *opx = NULL;
            if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
                (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
                shown = overlay_test_show(opx, ow * 4) == 1;
                s_pstep_fault = PSTEP_PRESENT;
                s_pstep_fault_result = VK_ERROR_OUT_OF_HOST_MEMORY;
                s_swap_surface_lost_fault = SWAP_LOST_CREATE;
                got = overlay_test_show(NULL, 0);
                reached = s_pstep_fault == PSTEP_NONE && s_swap_surface_lost_fault == SWAP_LOST_NONE;
                s_pstep_fault = PSTEP_NONE;
                s_swap_surface_lost_fault = SWAP_LOST_NONE;
                held_terminal = sdl3vk_renderer_terminal();
                int ow2 = 0, oh2 = 0;
                if (sdl3vk_overlay_extent(&ow2, &oh2, &orgba) > 0 && ow2 == ow && oh2 == oh)
                    back = overlay_test_show(opx, ow * 4);
            } else {
                shown = 0;
            }
            free(opx);
            sdl3vk_overlay_release();
            after = surface_test_warm(px);
        }
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const uint64_t surfaces = s_surface_gen - surf0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        const int want_terminal = c == 0;
        int bad = !warm || !shown || !reached || got != want_got || back != want_back ||
                  terminal != want_terminal || lines != (unsigned)want_terminal ||
                  surfaces != want_surfaces || verrors != 0 || live != 0;
        if (c < 2)
            bad |= !busy || held_surfaces != 1 || held_terminal != want_terminal ||
                   loss_terminal != want_terminal;
        if (c == 1) bad |= !held_marked || held_extent != 0;
        if (c >= 2) bad |= held_terminal;
        if (c != 0) bad |= !after;
        if (bad) {
            fprintf(stderr, "surface: '%s': warm=%d shown=%d reached=%d present on the loss=%d "
                            "(want -1) terminal at the loss=%d later presents as wanted=%d "
                            "(want 1) overlay extent query then=%d (want 0 as the window goes) "
                            "terminal then=%d "
                            "surfaces made by then %d (want 1) held back marked %d next "
                            "present=%d (want %d) terminal=%d in %u line(s) (want %d) surfaces "
                            "replaced %llu (want %llu) later shown=%d, %d validation error(s), %d "
                            "object(s) alive after shutdown\n", name, warm, shown, reached, got,
                    loss_terminal, busy, held_extent, held_terminal, held_surfaces, held_marked,
                    back,
                    want_back, terminal,
                    lines, want_terminal, (unsigned long long)surfaces,
                    (unsigned long long)want_surfaces, after, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (g) A surface lost again and again after a working swapchain. A replacement lost before any
     * frame was shown on it, with the window still there, is terminal with one line: at every
     * acquire, at every present, and in the pause overlay, after exactly one replacement. The
     * window going at the second loss, or a frame shown between losses, keeps it recoverable. */
    for (int c = 0; c < 5; c++) {
        const char *name = c == 0 ? "surface lost at every acquire, window still there"
                         : c == 1 ? "surface lost at every present, window still there"
                         : c == 2 ? "pause overlay, surface lost at every present, window still there"
                         : c == 3 ? "surface lost again as the window goes"
                                  : "surface lost, shown, lost, shown";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        int r[4] = {0, 0, 0, 0}, shown = 1, back = 1, held_busy = 1;
        uint32_t *opx = NULL;
        int ow = 0, oh = 0, orgba = 0;
        if (c == 2) {
            if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
                (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL)
                shown = overlay_test_show(opx, ow * 4) == 1;
            else
                shown = 0;
        }
        for (int k = 0; shown && k < 4; k++) {
            if (c == 3 && k == 1) s_no_window_surface_fault = 1;
            if (c == 1) {
                sdl3vk_present_fault_inject(VK_ERROR_SURFACE_LOST_KHR);
            } else if (c != 4 || (k & 1) == 0) {
                s_pstep_fault = c == 2 ? PSTEP_PRESENT : PSTEP_ACQUIRE;
                s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            }
            if (c == 2) {
                int w2 = 0, h2 = 0;
                /* The overlay asks for the extent before it composes; a terminal renderer has
                 * none, and the overlay is refused. */
                r[k] = sdl3vk_overlay_extent(&w2, &h2, &orgba) > 0 && w2 == ow && h2 == oh
                     ? overlay_test_show(opx, ow * 4) : -1;
            } else {
                r[k] = sdl3vk_present_rgba(px);
            }
            s_pstep_fault = PSTEP_NONE;
            sdl3vk_present_fault_clear();
            if (c == 3 && k >= 1)
                held_busy &= k == 1 ? r[k] == -1 : r[k] == SDL3VK_PRESENT_DISPLAY_BUSY;
        }
        if (c == 3) {
            s_no_window_surface_fault = 0;
            back = sdl3vk_present_rgba(px);
        }
        free(opx);
        if (c == 2) sdl3vk_overlay_release();
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const uint64_t surfaces = s_surface_gen - surf0;
        /* Afterwards: shown again where it stays recoverable, refused where it is terminal. */
        const int after = c >= 3 ? surface_test_warm(px) : sdl3vk_present_rgba(px) == -1;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        /* Wanted per present: a loss on the surface init made is replaced (-1, or 2 for the
         * overlay, which composes again), a loss on that replacement before anything was shown
         * on it is terminal (-1), and every later present is refused (-1). */
        int seq_ok;
        uint64_t want_surfaces = 1;
        int want_terminal = 1;
        if (c < 3) {
            seq_ok = r[0] == (c == 2 ? 2 : -1) && r[1] == -1 && r[2] == -1 && r[3] == -1;
        } else if (c == 3) {
            seq_ok = r[0] == -1 && held_busy && back == 1;
            want_surfaces = 2;
            want_terminal = 0;
        } else {
            seq_ok = r[0] == -1 && r[1] == 1 && r[2] == -1 && r[3] == 1;
            want_surfaces = 2;
            want_terminal = 0;
        }
        if (!warm || !shown || !seq_ok || terminal != want_terminal ||
            lines != (unsigned)want_terminal || surfaces != want_surfaces || !after ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d shown=%d presents %d %d %d %d, held back as "
                            "wanted=%d, on return=%d (want %s) terminal=%d in %u line(s) (want %d) "
                            "surfaces replaced %llu (want %llu) afterwards as wanted=%d, %d "
                            "validation error(s), %d object(s) alive after shutdown\n", name, warm,
                    shown, r[0], r[1], r[2], r[3], held_busy, back,
                    c < 3 ? "replaced, then -1 -1 -1" : c == 3 ? "-1 -1 busy busy, then 1"
                                                          : "-1 1 -1 1",
                    terminal, lines, want_terminal, (unsigned long long)surfaces,
                    (unsigned long long)want_surfaces, after, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (h) A new surface lost at once while the window is minimized: the minimized exemption is
     * for a surface that was not lost, so this is terminal with one line, not held back. The
     * window is reported minimized through a selftest-build seam (s_window_minimized_fault), so
     * the row runs on every host, Xvfb included. */
#ifdef SR_VIDEOREC_SELFTEST
    if (sdl3vk_init("Nakagawa GPU surface selftest")) {
        const char *name = "new surface lost at once while minimized";
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        s_window_minimized_fault = 1;
        const int minimized = sdl3vk_window_minimized();
        /* Minimized before the loss: the pause overlay's extent query says there is nothing to
         * show now (0), not a terminal renderer (-1). */
        int ew = 0, eh = 0, ergba = 0;
        const int min_extent = sdl3vk_overlay_extent(&ew, &eh, &ergba);
        const int min_terminal = sdl3vk_renderer_terminal();
        s_surface_lost = 1;   /* as an acquire or a present loss leaves it */
        s_swap_surface_lost_fault = SWAP_LOST_CAPS;
        const int got = sdl3vk_present_rgba(px);
        const int reached = s_swap_surface_lost_fault == SWAP_LOST_NONE;
        s_swap_surface_lost_fault = SWAP_LOST_NONE;
        s_window_minimized_fault = 0;
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const uint64_t surfaces = s_surface_gen - surf0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || !minimized || min_extent != 0 || min_terminal || !reached || got != -1 ||
            !terminal || lines != 1 || surfaces != 1 || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d minimized=%d overlay extent query=%d "
                            "terminal=%d (want 0, 0) reached=%d present=%d (want -1) "
                            "terminal=%d in %u line(s) (want 1, 1) surfaces replaced %llu "
                            "(want 1), %d validation error(s), %d object(s) alive after "
                            "shutdown\n", name, warm, minimized, min_extent, min_terminal,
                    reached, got, terminal, lines, (unsigned long long)surfaces, verrors, live);
            ok = 0;
        }
        cases++;
    } else {
        fprintf(stderr, "surface: init before 'new surface lost at once while minimized' "
                        "failed\n");
        ok = 0;
    }
#endif

    /* (i) What lets a replacement nothing was shown on be replaced in turn. A loss on the surface
     * init made leaves such a replacement; SDL's background and foreground events then arrive in
     * one poll, as Android delivers a whole background and return once the app runs again (SDL
     * blocks in its event pump while paused). The background event lets the next surface be
     * replaced, so the return is shown. And the pause overlay alone: a loss, an overlay frame
     * shown on the replacement, a loss again: that shown overlay frame lets the second loss be
     * replaced too. Neither is terminal. */
    for (int c = 0; c < 2; c++) {
        const char *name = c == 0 ? "loss, then background and return in one poll"
                                  : "pause overlay alone: loss, frame shown, loss";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        int r[6] = {0, 0, 0, 0, 0, 0}, seq_ok = 0, unproven = 0;
        if (c == 0) {
            s_pstep_fault = PSTEP_ACQUIRE;
            s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            r[0] = sdl3vk_present_rgba(px);
            s_pstep_fault = PSTEP_NONE;
            unproven = !s_surface_proven;   /* the replacement has shown nothing yet */
            app_test_trip_quick();
            r[1] = sdl3vk_present_rgba(px);
            r[2] = surface_test_warm(px);
            seq_ok = r[0] == -1 && unproven && r[1] == 1 && r[2] == 1;
        } else {
            int ow = 0, oh = 0, orgba = 0;
            uint32_t *opx = NULL;
            if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0)
                opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u);
            if (opx) {
                r[0] = overlay_test_show(opx, ow * 4);
                for (int k = 1; k < 6; k++) {
                    if (k == 1 || k == 3) {
                        s_pstep_fault = PSTEP_ACQUIRE;
                        s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
                    }
                    int w2 = 0, h2 = 0;
                    r[k] = sdl3vk_overlay_extent(&w2, &h2, &orgba) > 0 && w2 == ow && h2 == oh
                         ? overlay_test_show(opx, ow * 4) : -9;
                    s_pstep_fault = PSTEP_NONE;
                    if (k == 1) unproven = !s_surface_proven;
                }
            }
            free(opx);
            sdl3vk_overlay_release();
            seq_ok = r[0] == 1 && r[1] == 2 && unproven && r[2] == 1 && r[3] == 2 && r[4] == 1 &&
                     r[5] == 1;
        }
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const uint64_t surfaces = s_surface_gen - surf0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || !seq_ok || terminal || lines != 0 || surfaces != 2 ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d presents %d %d %d %d %d %d (want "
                            "%s) replacement unproven=%d (want 1) terminal=%d in %u line(s) "
                            "(want 0) surfaces replaced %llu (want 2), %d validation error(s), "
                            "%d object(s) alive after shutdown\n", name, warm, r[0],
                    r[1], r[2], r[3], r[4], r[5],
                    c == 0 ? "-1 1 1, rest 0" : "1 2 1 2 1 1", unproven, terminal, lines,
                    (unsigned long long)surfaces, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (j) The pause overlay is open when the app goes to the background and returns, and the
     * surface it then replaces, in the overlay's extent query as the pause loop asks it first,
     * cannot be made or presented to. The query reports the terminal renderer (-1), not "nothing
     * to show now" (0), so the pause loop ends (gui_pause_frame) and the game meets the terminal
     * renderer, with the one line the same failure names outside a pause (c). Each later query
     * and overlay present is refused. */
    for (int c = 0; ok && c < 2; c++) {
        const char *name = c == 0 ? "pause overlay, background and return, new surface cannot be "
                                    "made"
                                  : "pause overlay, background and return, new surface cannot be "
                                    "presented to";
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before '%s' failed\n", name);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        const uint64_t surf0 = s_surface_gen;
        int ow = 0, oh = 0, orgba = 0, shown = 0, pushed = 0, polled = 0, reached = 0;
        int extent = 0, again = 0, refused = 0, terminal = 0, reported = 0;
        unsigned lines = 0;
        uint32_t *opx = NULL;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
            (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
            shown = overlay_test_show(opx, ow * 4);
            pushed = surface_test_push(SDL_EVENT_WILL_ENTER_BACKGROUND) &&
                     surface_test_push(SDL_EVENT_DID_ENTER_BACKGROUND) &&
                     surface_test_push(SDL_EVENT_WILL_ENTER_FOREGROUND) &&
                     surface_test_push(SDL_EVENT_DID_ENTER_FOREGROUND);
            polled = sdl3vk_poll();   /* the pause loop's poll reads the four events, queued here */
            s_surface_create_fault = c == 0;
            s_surface_support_fault = c == 1;
            int w2 = 0, h2 = 0;
            extent = sdl3vk_overlay_extent(&w2, &h2, &orgba);
            reached = s_surface_create_fault == 0 && s_surface_support_fault == 0;
            s_surface_create_fault = s_surface_support_fault = 0;
            terminal = sdl3vk_renderer_terminal();
            reported = s_terminal_reported;
            again = sdl3vk_overlay_extent(&w2, &h2, &orgba);
            refused = overlay_test_show(opx, ow * 4);
            lines = s_terminal_lines;
        }
        free(opx);
        sdl3vk_overlay_release();
        const uint64_t surfaces = s_surface_gen - surf0;
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || shown != 1 || !pushed || polled != 1 || !reached || extent != -1 ||
            !terminal || !reported || lines != 1 || again != -1 || refused != -1 ||
            surfaces != 0 || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d shown=%d (want 1) pushed=%d polled=%d "
                            "reached=%d extent query=%d (want -1) terminal=%d named %d in %u "
                            "line(s) (want 1, 1, 1) next query=%d present=%d (want -1, -1) "
                            "surfaces replaced %llu (want 0), %d validation error(s), %d "
                            "object(s) alive after shutdown\n", name, warm, shown, pushed, polled,
                    reached, extent, terminal, reported, lines, again, refused,
                    (unsigned long long)surfaces, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (u) The graphics device is lost as the pause overlay uploads its picture, in layers or as
     * one image (#5925): the present fails, the renderer is terminal with one line naming it, and
     * the extent query says so, so the pause ends. Failing before: no line and no terminal
     * renderer, and the pause tried again with every picture. An upload that fails with the
     * device still there fails that present alone. */
    for (int c = 0; ok && c < 4; c++) {
        const int layers = c & 1, lost_device = c < 2;
        if (!sdl3vk_init("Nakagawa GPU surface selftest")) {
            fprintf(stderr, "surface: init before the overlay upload case %d failed\n", c);
            ok = 0;
            break;
        }
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = surface_test_warm(px);
        int ow = 0, oh = 0, orgba = 0, shown = 0, failed = 0, used = 0, after = 0, next = 0;
        uint32_t *opx = NULL;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
            (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
            for (int step = 0; step < 3; step++) {
                s_pstep_fault = step == 1 ? PSTEP_OVERLAY_SUBMIT : PSTEP_NONE;
                s_pstep_fault_result = lost_device ? VK_ERROR_DEVICE_LOST
                                                   : VK_ERROR_OUT_OF_DEVICE_MEMORY;
                const int r = layers ? overlay_test_layers(opx, ow * 4, opx, ow * 4, ow, oh)
                                     : overlay_test_show(opx, ow * 4);
                if (step == 0) shown = r;
                if (step == 1) {
                    failed = r;
                    used = s_pstep_fault == PSTEP_NONE;
                    after = sdl3vk_overlay_extent(&ow, &oh, &orgba);
                }
                if (step == 2) next = r;
            }
            s_pstep_fault = PSTEP_NONE;
        }
        free(opx);
        const int terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        sdl3vk_overlay_release();
        const int verrors = sdl3vk_validation_error_count() - verr0;
        sdl3vk_shutdown();
        const int live = lifecycle_live_objects();
        if (!warm || shown != 1 || failed != -1 || !used || after != (lost_device ? -1 : 1) ||
            next != (lost_device ? -1 : 1) || terminal != lost_device ||
            lines != (lost_device ? 1u : 0u) || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: pause overlay upload %s, %s: warm=%d shown=%d (want 1) "
                            "failed=%d (want -1) fault used=%d extent=%d next=%d terminal=%d "
                            "(want %d) in %u line(s), %d validation error(s), %d object(s) alive\n",
                    layers ? "in layers" : "as one image",
                    lost_device ? "device lost" : "out of memory", warm, shown, failed, used, after,
                    next, terminal, lost_device, lines, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (w) The frame-rate request's window (#5089): the window the live surface was made from,
     * never the one SDL holds now. SDL changing its window leaves the request on the surface's
     * window, which our reference keeps alive; a replacement surface records its own; when the
     * window changes while the surface is made, no surface is made from either, and the next present
     * makes it from the new one; shutdown forgets it. */
    if (ok) {
        void *const a = &g_surface_test_windows[0], *const b = &g_surface_test_windows[1];
        void *const c = &g_surface_test_windows[2], *const d = &g_surface_test_windows[3];
        const SurfaceWindowCalls *const calls = s_window_calls;
        s_window_calls = &s_surface_test_calls;
        surface_test_windows(a, UINT_MAX, a);
        int inited = sdl3vk_init("Nakagawa GPU surface selftest");
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = inited && surface_test_warm(px);
        void *const at_init = frame_rate_window();
        surface_test_windows(b, UINT_MAX, b);   /* SDL let a go and holds b; the surface is a's */
        void *const sdl_changed = frame_rate_window();
        void *got[3] = { NULL, NULL, NULL }, *between = a;
        uint64_t made[3] = { 0, 0, 0 };
        int shown[3] = { 0, 0, 0 };
        for (int k = 0; inited && k < 3; k++) {
            if (k == 1) {   /* c when the replacement starts and as it reads the window, then d */
                surface_test_windows(c, 2u, d);
                g_surface_activity_window = d;
            }
            if (k == 2) surface_test_windows(d, UINT_MAX, d);
            const uint64_t surf0 = s_surface_gen;
            s_pstep_fault = PSTEP_ACQUIRE;
            s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            (void)sdl3vk_present_rgba(px);
            s_pstep_fault = PSTEP_NONE;
            if (k == 1) between = frame_rate_window();
            shown[k] = sdl3vk_present_rgba(px);
            made[k] = s_surface_gen - surf0;
            got[k] = frame_rate_window();
            g_surface_activity_window = NULL;
        }
        const int verrors = sdl3vk_validation_error_count() - verr0;
        if (inited) sdl3vk_shutdown();
        void *const after_shutdown = frame_rate_window();
        const char *const recorded = surface_test_window_name(s_surf_window);
        s_window_calls = calls;
        const int live = lifecycle_live_objects();
        if (!inited || !warm || at_init != a || sdl_changed != a || got[0] != b || between != NULL || got[1] != d ||
            got[2] != d || made[0] != 1 || made[1] != 1 || made[2] != 1 || shown[0] != 1 ||
            shown[1] != 1 || shown[2] != 1 || after_shutdown != NULL || s_surf_window != NULL ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "surface: 'frame-rate window': init=%d warm=%d; window at init %s "
                            "(want a), after SDL changed its window %s (want a), after a "
                            "replacement %s (want b), as the window changed under one %s (want "
                            "none) and then %s (want d), after the next %s (want d); surfaces made %llu %llu %llu "
                            "(want 1 each), next presents %d %d %d (want 1 each); after shutdown "
                            "%s, recorded %s (want none for both); %d validation error(s), %d object(s) alive\n",
                    inited, warm, surface_test_window_name(at_init), surface_test_window_name(sdl_changed),
                    surface_test_window_name(got[0]), surface_test_window_name(between),
                    surface_test_window_name(got[1]),
                    surface_test_window_name(got[2]), (unsigned long long)made[0],
                    (unsigned long long)made[1], (unsigned long long)made[2], shown[0], shown[1],
                    shown[2], surface_test_window_name(after_shutdown), recorded, verrors, live);
            ok = 0;
        }
        cases++;
    }

    /* (y) Whose window a surface is made from (#5435): one reference of ours is taken before the
     * surface is made and given back after it is destroyed, on every way out. The platform changing
     * its window under a creation, or after it, means a later present tries again; a failure with
     * the window unchanged is terminal. `reads` is how often SDL's window is read as a before it is
     * `then`: a replacement reads it when it starts, as it makes the surface, and after a failure or
     * when the new surface is lost at once or cannot be presented to. */
    static const struct {
        const char *name;
        int none, other, make_fault, no_support, chain_lost, unproven;
        unsigned reads;
        int then_b, want_terminal, want_held;
    } own[] = {
        { "the window is replaced",                         0, 0, 0, 0, 0, 0, UINT_MAX, 0, 0, 1 },
        { "SDL lets the window go before it is taken",      0, 0, 0, 0, 0, 0, 1u, 0, 0, 0 },
        { "the activity's window goes, SDL's follows",      1, 0, 0, 0, 0, 0, 2u, 0, 0, 0 },
        { "the activity's window goes, a new one is there", 1, 0, 0, 0, 0, 0, 2u, 1, 0, 0 },
        { "the activity has a new window, SDL's follows",   0, 1, 0, 0, 0, 0, 2u, 1, 0, 0 },
        { "the surface fails as the window goes",           0, 0, 1, 0, 0, 0, 2u, 0, 0, 0 },
        { "the surface fails as a new window comes",        0, 0, 1, 0, 0, 0, 2u, 1, 0, 0 },
        { "no present support as a new window comes",       0, 0, 0, 1, 0, 0, 2u, 1, 0, 1 },
        { "lost at once as a new window comes",             0, 0, 0, 0, 1, 0, 2u, 1, 0, 1 },
        { "lost before a frame, on a window replaced since", 0, 0, 0, 0, 0, 1, 0u, 1, 0, 1 },
        { "the surface fails, same window",                 0, 0, 1, 0, 0, 0, UINT_MAX, 0, 1, 0 },
        { "the activity has no window, SDL's stays",        1, 0, 0, 0, 0, 0, UINT_MAX, 0, 1, 0 },
        { "the activity's window is never SDL's",           0, 1, 0, 0, 0, 0, UINT_MAX, 0, 1, 0 },
    };
    const SurfaceWindowCalls *const real_calls = s_window_calls;
    /* The same as the game opens (#5500): a window that changes under the start's surface or its
     * first swapchain is the platform's doing, so the start goes on with the new one. */
    static const struct { const char *name; int make_fault, chain_lost; unsigned reads; int want_init; } opened[] = {
        { "start, the surface fails as a new window comes",  1, 0, 1u, 1 },
        { "start, lost at once as a new window comes",       0, 1, 1u, 1 },
        { "start, the surface fails, same window",           1, 0, UINT_MAX, 0 },
    };
    for (size_t i = 0; ok && i < sizeof opened / sizeof opened[0]; i++) {
        void *const a = &g_surface_test_windows[0], *const b = &g_surface_test_windows[1];
        s_window_calls = &s_surface_test_calls;
        g_surface_window_misuse = 0;
        surface_test_windows(a, opened[i].reads, b);
        g_surface_make_fault = opened[i].make_fault;
        if (opened[i].chain_lost) s_swap_surface_lost_fault = SWAP_LOST_CAPS;
        const int init = sdl3vk_init("Nakagawa GPU surface selftest");
        void *const from = frame_rate_window();
        const int shown = init && surface_test_warm(px), held = surface_test_held();
        const int verrors = sdl3vk_validation_error_count();
        g_surface_make_fault = 0;
        s_swap_surface_lost_fault = SWAP_LOST_NONE;
        sdl3vk_shutdown();
        const int left = surface_test_held(), misuse = g_surface_window_misuse;
        memset(g_surface_window_refs, 0, sizeof g_surface_window_refs);
        s_window_calls = real_calls;
        const int live = lifecycle_live_objects();
        const int want = opened[i].want_init;
        if (init != want || shown != want || held != want || from != (want ? b : NULL) || left != 0 ||
            misuse != 0 || verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': init=%d shown=%d references held %d (want %d each), the surface "
                            "from %s, after shutdown %d, misused %d (want 0 both); %d validation "
                            "error(s), %d object(s) alive\n", opened[i].name, init, shown, held, want,
                    surface_test_window_name(from), left, misuse, verrors, live);
            ok = 0;
        }
        cases++;
    }
    for (size_t i = 0; ok && i < sizeof own / sizeof own[0]; i++) {
        void *const a = &g_surface_test_windows[0], *const b = &g_surface_test_windows[1];
        s_window_calls = &s_surface_test_calls;
        g_surface_window_misuse = 0;
        surface_test_windows(a, UINT_MAX, a);
        const int inited = sdl3vk_init("Nakagawa GPU surface selftest");
        const int verr0 = sdl3vk_validation_error_count();
        const int warm = inited && surface_test_warm(px);
        const int held_first = surface_test_held();
        if (inited && own[i].unproven) {   /* a replacement on a, which shows nothing */
            s_pstep_fault = PSTEP_ACQUIRE;
            s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
            (void)sdl3vk_present_rgba(px);
        }
        surface_test_windows(a, own[i].reads, own[i].then_b ? b : own[i].reads == UINT_MAX ? a : NULL);
        g_surface_activity_none = own[i].none;
        g_surface_activity_window = own[i].other ? b : NULL;
        g_surface_make_fault = own[i].make_fault;
        s_surface_support_fault = own[i].no_support;
        if (own[i].chain_lost) s_swap_surface_lost_fault = SWAP_LOST_CAPS;
        s_pstep_fault = PSTEP_ACQUIRE;
        s_pstep_fault_result = VK_ERROR_SURFACE_LOST_KHR;
        const int got = inited ? sdl3vk_present_rgba(px) : 0;
        s_pstep_fault = PSTEP_NONE;
        s_swap_surface_lost_fault = SWAP_LOST_NONE;
        const int held = surface_test_held(), terminal = sdl3vk_renderer_terminal();
        const unsigned lines = s_terminal_lines;
        const int unreached = s_surface_support_fault;
        s_surface_support_fault = 0;
        g_surface_activity_none = g_surface_make_fault = 0;
        g_surface_activity_window = NULL;
        surface_test_windows(b, UINT_MAX, b);
        const int back = inited ? sdl3vk_present_rgba(px) : 0;
        const int after = inited && surface_test_warm(px);
        const int held_back = surface_test_held();
        const int verrors = sdl3vk_validation_error_count() - verr0;
        if (inited) sdl3vk_shutdown();
        const int left = surface_test_held(), misuse = g_surface_window_misuse;
        memset(g_surface_window_refs, 0, sizeof g_surface_window_refs);
        s_window_calls = real_calls;
        const int live = lifecycle_live_objects();
        const int want = !own[i].want_terminal;
        if (!warm || held_first != 1 || unreached || got != -1 || held != own[i].want_held ||
            terminal != own[i].want_terminal || lines != (unsigned)own[i].want_terminal ||
            back != (want ? 1 : -1) || after != want || held_back != want || left != 0 || misuse != 0 ||
            verrors != 0 || live != 0) {
            fprintf(stderr, "surface: '%s': warm=%d references held %d (want 1) present=%d (want -1), "
                            "then held %d (want %d) terminal=%d in %u line(s) (want %d) next "
                            "present=%d (want %d) later shown=%d held %d (want %d both) after "
                            "shutdown %d, misused %d (want 0 both); %d validation error(s), %d "
                            "object(s) alive%s\n", own[i].name, warm, held_first, got, held,
                    own[i].want_held, terminal, lines, own[i].want_terminal, back, want ? 1 : -1, after,
                    held_back, want, left, misuse, verrors, live,
                    unreached ? "; the support check was not reached" : "");
            ok = 0;
        }
        cases++;
    }

    if (keep) vkDestroyInstance(keep, NULL);
    if (keep_video) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        s_lifecycle_test_holds_video = 0;
    }
    if (sdl3vk_validation_error_count() != errors) {
        fprintf(stderr, "surface: %d validation error(s)\n", sdl3vk_validation_error_count() - errors);
        ok = 0;
    }
    if (!ok) return 1;
    printf("gpu surface selftest: %d window-surface cases OK\n", cases);
    return 0;
}

/* The presentation upscaler as gui.c registers it (SR_PRESENT_UPSCALE=fsr1), remembering what
 * it was asked for and what it returned. */
static Fsr1Pass *s_test_fsr;
static VkImage s_test_fsr_out;
static int s_test_fsr_calls, s_test_fsr_args[4];

static void *test_fsr_pass(void *cmd, void *src, int w, int h, int out_w, int out_h, int kind,
                           int *anime4k) {
    (void)kind; (void)anime4k;
    s_test_fsr_calls++;
    s_test_fsr_args[0] = w;
    s_test_fsr_args[1] = h;
    s_test_fsr_args[2] = out_w;
    s_test_fsr_args[3] = out_h;
    s_test_fsr_out = fsr1_record(s_test_fsr, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w,
                                 out_h, FSR1_SHARPNESS_DEFAULT);
    return (void *)s_test_fsr_out;
}

/* A UI pass as gui.c registers one for the render notice and Ace Mode's UI (#2151): it paints
 * the whole swapchain image after the frame blit, which no capture or guest byte may see. */
static int s_test_ui_calls;

static int test_ui_pass(const Sdl3VkUiPass *p) {
    VkCommandBuffer cmd = (VkCommandBuffer)p->cmd;
    VkImage image = (VkImage)p->images[p->image_index];
    VkImageMemoryBarrier b = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.oldLayout = b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    b.subresourceRange.levelCount = 1;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                         0, NULL, 0, NULL, 1, &b);
    VkClearColorValue magenta = {{1.0f, 0.0f, 1.0f, 1.0f}};
    vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &magenta, 1,
                         &b.subresourceRange);
    s_test_ui_calls++;
    return 1;
}

/* Check text on the actual HUD surface, including the separate slowdown notice. */
static int cap_test_hud_ink(int x0, int x1, int top, Uint8 red, Uint8 green, Uint8 blue) {
    for (int y = top; y < top + 8; y++) {
        for (int x = x0; x < x1; x++) {
            Uint8 r, g, b, a;
            if (SDL_ReadSurfacePixel(s_hud_surf, x, y, &r, &g, &b, &a) &&
                r == red && g == green && b == blue) return 1;
        }
    }
    return 0;
}

static int cap_test_update_ink(int x0, int x1, int top) {
    return cap_test_hud_ink(x0, x1, top, 120, 220, 255);
}

/* Same 43-character layout twice. Only the final 's' may put ink in its cell; with
 * scaling removed the earlier digits still reach the edge but the unit is clipped. */
static int cap_test_update_unit(void) {
    char sample[] = "Updates begun 4294967295  18446744073.709 s";
    const SDL_FRect row = { 1, 90, HUD_W - 2, 8 };
    for (int unit = 0; unit <= 1; unit++) {
        sample[sizeof(sample) - 2] = unit ? 's' : ' ';
        SDL_SetRenderDrawColor(s_hud_ren, 20, 24, 32, 230);
        SDL_RenderFillRect(s_hud_ren, &row);
        draw_hud_updates(HUD_W, 90, sample);
        SDL_RenderPresent(s_hud_ren);
        if (cap_test_update_ink(HUD_W - 10, HUD_W - 4, 90) != unit) return 0;
    }
    return 1;
}

/* The box last drawn holds the slowed-logic notice and nothing else (#5934): the same pixels as
 * its background, border and words drawn here alone. */
static int cap_test_notice_alone(unsigned rate) {
    char words[64];
    const SDL_FRect box = { 0, 0, HUD_W, LOGIC_NOTICE_H };
    if (!s_hud_surf || s_hud_surf->w != HUD_W || s_hud_surf->h != LOGIC_NOTICE_H) return 0;
    SDL_Surface *want = SDL_CreateSurface(HUD_W, LOGIC_NOTICE_H, s_hud_surf->format);
    SDL_Renderer *ren = want ? SDL_CreateSoftwareRenderer(want) : NULL;
    int same = ren != NULL;
    if (ren) {
        SDL_SetRenderDrawColor(ren, 20, 24, 32, 230);
        SDL_RenderFillRect(ren, &box);
        SDL_SetRenderDrawColor(ren, 70, 90, 130, 255);
        SDL_RenderRect(ren, &box);
        SDL_SetRenderDrawColor(ren, 255, 90, 80, 255);
        SDL_RenderDebugText(ren, 12, 6, sdl3vk_logic_notice_text(words, sizeof(words), rate));
        SDL_RenderPresent(ren);
        for (int y = 0; same && y < LOGIC_NOTICE_H; y++)
            same = memcmp((const uint8_t *)want->pixels + y * want->pitch,
                          (const uint8_t *)s_hud_surf->pixels + y * s_hud_surf->pitch,
                          HUD_W * 4u) == 0;
        SDL_DestroyRenderer(ren);
    }
    if (want) SDL_DestroySurface(want);
    return same;
}

/* The slowed-logic notice's route: a pass that records nothing, answers `s_test_logic_drew`, and
 * keeps what the presenter asked of it. */
static int s_test_logic_drew, s_test_logic_asked, s_test_logic_calls;
static unsigned s_test_logic_rate_seen;

static int test_logic_pass(const Sdl3VkUiPass *p) {
    s_test_logic_calls++;
    s_test_logic_asked = p->logic_slowed;
    s_test_logic_rate_seen = p->logic_rate;
    return s_test_logic_drew;
}

static int test_logic_slowed(unsigned *rate) {
    if (rate) *rate = 52u;
    return 1;
}

/* A whole file, to compare two captures byte for byte; NULL when it cannot be read. */
static uint8_t *test_read_file(const char *path, size_t *size) {
    FILE *f = fopen(path, "rb");
    uint8_t *data = NULL;
    long n;
    *size = 0;
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0 && fseek(f, 0, SEEK_SET) == 0 &&
        (data = (uint8_t *)malloc((size_t)n)) != NULL) {
        *size = fread(data, 1, (size_t)n, f);
        if (*size != (size_t)n) { free(data); data = NULL; *size = 0; }
    }
    fclose(f);
    return data;
}

#ifdef SR_VIDEOREC_SELFTEST
/* The recording's upscaler as gui.c registers it (sdl3vk_set_record_upscale_pass), on its own
 * pass, remembering what it was asked for. */
static Fsr1Pass *s_test_rec_fsr;
static int s_test_rec_calls, s_test_rec_args[4];

static void *test_rec_fsr_pass(void *cmd, void *src, int w, int h, int out_w, int out_h,
                               int kind, int *anime4k) {
    (void)kind; (void)anime4k;
    s_test_rec_calls++;
    s_test_rec_args[0] = w;
    s_test_rec_args[1] = h;
    s_test_rec_args[2] = out_w;
    s_test_rec_args[3] = out_h;
    return (void *)fsr1_record(s_test_rec_fsr, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w,
                               out_h, FSR1_SHARPNESS_DEFAULT);
}

/* The picture the last present recorded (BGRX, tightly packed) and the filter rec_record named
 * for it, read from its readback once that present has finished. */
static int test_rec_read(uint8_t *out, size_t bytes, int *filter) {
    PresentFrame *f = s_rec_pending;
    if (!f || !wait_present_frame(f)) return 0;
    CapBuffer *c = &s_rec_buf[f - s_frame];
    if (!cap_invalidate_readback(c) || c->alloc < bytes) return 0;
    memcpy(out, c->map, bytes);
    *filter = s_rec_filter[f - s_frame];
    return 1;
}

/* The recording's upscaler when gui.c could not make its pass: asked, it returns nothing. */
static void *test_rec_null_pass(void *cmd, void *src, int w, int h, int out_w, int out_h,
                                int kind, int *anime4k) {
    (void)cmd; (void)src; (void)w; (void)h; (void)out_w; (void)out_h; (void)kind; (void)anime4k;
    s_test_rec_calls++;
    return NULL;
}

/* One recorded present of src at a w x h recording under scaling `mode` and the recording
 * upscaler `pass` (or none): its picture and the filter rec_record named. The slot is then let
 * go unwritten, so a picture of another size never reaches the recorder. */
static int test_rec_case(VkImage src, int mode, Sdl3VkUpscalePass pass, int w, int h,
                         uint8_t *pic, int *filter) {
    s_scaling = mode;
    s_rec_w = (uint32_t)w;
    s_rec_h = (uint32_t)h;
    s_test_rec_calls = 0;
    *filter = -1;
    sdl3vk_set_record_upscale_pass(pass);
    int ok = sdl3vk_present_image_ex((void *)src, PSP_W, PSP_H) == 1 &&
             test_rec_read(pic, (size_t)w * (size_t)h * 4u, filter);
    sdl3vk_set_record_upscale_pass(NULL);
    s_rec_pending = NULL;
    return ok;
}

/* A separate FSR 1 pass's output for src at w x h, read back into ref (RGBA, tightly packed). */
static int test_rec_reference(Fsr1Pass *pass, CapBuffer *ref, VkImage src, int w, int h) {
    if (!cap_ensure(ref, (uint32_t)w, (uint32_t)h)) return 0;
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(s_cmd, &bi) != VK_SUCCESS) return 0;
    VkImage out = fsr1_record(pass, s_cmd, src, PSP_W, PSP_H, w, h, FSR1_SHARPNESS_DEFAULT);
    int ok = out && cap_record(s_cmd, ref, out, w, h);
    ok = vkEndCommandBuffer(s_cmd) == VK_SUCCESS && ok;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cmd;
    return ok && vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
           vkQueueWaitIdle(s_queue) == VK_SUCCESS && cap_invalidate_readback(ref);
}

/* Pixels of the BGRX picture (pw wide) at x0,y0 that differ from the RGBA reference rw x rh;
 * the first is put in *first_x, *first_y. */
static size_t test_rec_diff(const uint8_t *pic, int pw, int x0, int y0, const uint8_t *ref,
                            int rw, int rh, int *first_x, int *first_y) {
    size_t bad = 0;
    for (int y = 0; y < rh; y++)
        for (int x = 0; x < rw; x++) {
            const uint8_t *a = pic + ((size_t)(y0 + y) * (size_t)pw + (size_t)(x0 + x)) * 4u;
            const uint8_t *b = ref + ((size_t)y * (size_t)rw + (size_t)x) * 4u;
            if (a[0] != b[2] || a[1] != b[1] || a[2] != b[0]) {
                if (!bad++) { *first_x = x0 + x; *first_y = y0 + y; }
            }
        }
    return bad;
}

/* Removes the folder of a raw test recording. */
static void test_rec_remove(const char *dir) {
    static const char *const files[] = { "record.json", "record.json.tmp", "video.bgr0",
                                         "audio.wav", "frames.csv", "logic.srt" };
    char p[96];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        snprintf(p, sizeof p, "%s/%s", dir, files[i]);
        remove(p);
    }
    (void)cap_test_rmdir(dir);
}
#endif

/* ---- present pacing: the guest clock never waits for the display ------------------------
 * A fake display (the acquire seam) holds every swapchain image: an acquire that may wait blocks
 * for PACE_TEST_BLOCK_MS, as a full FIFO queue does, and one that may not returns VK_NOT_READY.
 * Presents paced to the guest's 59.94 Hz VBLANK must keep that cadence: none may wait, each is
 * reported DISPLAY_BUSY and counted, and presents resume once the display frees. With no-wait
 * off (deterministic-clock and turbo runs) the present still waits and shows the frame. */
#define PACE_TEST_BLOCK_MS 50u
#define PACE_TEST_FRAMES   12
/* Presents that may take longer than a VBLANK period: a loaded host may stall the test's thread for
 * a scheduler quantum inside one, which says nothing about the present path. A present that waits
 * for the busy display (PACE_TEST_BLOCK_MS) is late every time. */
#define PACE_TEST_LATE_MAX 2
/* A busy WSI acquire must leave the semaphore and the image alone. */
static VkResult overlay_test_busy(VkDevice dev, VkSwapchainKHR swap, uint64_t timeout,
                                  VkSemaphore sem, VkFence fence, uint32_t *idx) {
    (void)dev; (void)swap; (void)sem; (void)fence; (void)idx;
    return timeout == UINT64_MAX ? VK_ERROR_UNKNOWN : s_pstep_fault_result;
}

static int s_pace_test_busy;     /* the fake display holds every image */
static int s_pace_test_waits;    /* acquires that were allowed to wait while it did */
static int s_pace_test_acquires; /* every acquire the seam saw */
static int s_pace_test_slot_pending;   /* the fake frame slot's submission has not finished */
static int s_pace_test_refused;  /* the driver (or its fake) said no: this frame's slot pending, or no image */
static int s_pace_test_held_back; /* presents that showed nothing although it had not (pace_test_present) */

static VkResult pace_test_fence_status(VkDevice dev, VkFence fence) {
    const VkResult r = s_pace_test_slot_pending ? VK_NOT_READY : vkGetFenceStatus(dev, fence);
    if (r == VK_NOT_READY && fence == s_frame[s_frame_cursor].fence) s_pace_test_refused++;
    return r;
}

static VkResult pace_test_acquire(VkDevice dev, VkSwapchainKHR swap, uint64_t timeout,
                                  VkSemaphore sem, VkFence fence, uint32_t *idx) {
    s_pace_test_acquires++;
    if (s_pace_test_busy) {
        if (timeout == 0) { s_pace_test_refused++; return VK_NOT_READY; }
        s_pace_test_waits++;
        SDL_Delay(PACE_TEST_BLOCK_MS);
    }
    const VkResult r = vkAcquireNextImageKHR(dev, swap, timeout, sem, fence, idx);
    if (r == VK_NOT_READY || r == VK_TIMEOUT) s_pace_test_refused++;
    return r;
}

/* Substitute a picture without keys for an upload and a wide software
 * keyboard on its held VBLANK. Only the latter has a live key map. */
static VkImage s_keyboard_test_picture;
static void *keyboard_test_show(void *cmd, void *src, int *w, int *h, const OskHitMap **keyboard) {
    static const OskHitMap held = { .field = 42, .cell = { [10] = {22, 84, 62, 108} } };
    (void)cmd;
    *keyboard = src ? NULL : &held;
    *w = 640;
    *h = PSP_H;
    return (void *)s_keyboard_test_picture;
}

/* A show pass that only counts its calls. */
static int s_pace_test_pass_calls;
static void *pace_test_show_pass(void *cmd, void *src, int *w, int *h, const struct OskHitMap **keyboard) {
    (void)keyboard;
    (void)cmd; (void)src; (void)w; (void)h;
    s_pace_test_pass_calls++;
    return NULL;
}

/* ---- the swapchain image's fence (#4303) ------------------------------------------------------
 * Before drawing to the image it acquired, a present waits for the submission that last drew to
 * that image. The frame slots reuse their fences and the slot cursor moves on its own, so when the
 * display hands the images out in another order than the slots cycle, a slot's fence can already
 * stand for a newer submission to another image. Three slots, acquire order 0, 1, 2, 1, 0: the
 * fourth present (slot 0, image 1) waits for the second's submission (slot 1), the last to draw
 * image 1; the fifth (slot 1, image 0) waits for nothing, as the first present's submission, the
 * last to draw image 0, was seen finished when slot 0 was reused. No Vulkan: the fences are
 * stand-in handles, and each slot's reuse does the bookkeeping wait_present_frame does once its
 * fence has signalled.
 * MUTANT: drop the clear in present_frame_finished -- the fifth present waits for the fourth's
 *   submission. */
static int sdl3vk_image_fence_selftest(void) {
    enum { SLOTS = 3, PRESENTS = 5 };
    VkFence saved[sizeof s_swap_img_fence / sizeof s_swap_img_fence[0]];
    memcpy(saved, s_swap_img_fence, sizeof saved);
    const uint64_t saved_submitted = s_present_submitted, saved_completed = s_present_completed;
    memset(s_swap_img_fence, 0, sizeof s_swap_img_fence);
    PresentFrame slot[SLOTS];
    memset(slot, 0, sizeof slot);
    for (unsigned i = 0; i < SLOTS; i++) slot[i].fence = (VkFence)(uintptr_t)(0x1000u + i);
    static const uint32_t order[PRESENTS] = { 0, 1, 2, 1, 0 };
    static const int want[PRESENTS] = { -1, -1, -1, 1, -1 };   /* the slot waited for; -1 none */
    int ok = 1;
    for (unsigned k = 0; k < PRESENTS; k++) {
        PresentFrame *f = &slot[k % SLOTS];
        if (f->submitted) present_frame_finished(f);   /* the slot's fence has signalled */
        const VkFence wait = present_image_claim(order[k], f);
        int got = wait ? SLOTS : -1;
        for (unsigned i = 0; i < SLOTS; i++)
            if (wait && wait == slot[i].fence) got = (int)i;
        if (got != want[k]) {
            char waited[64];
            if (got < 0) (void)snprintf(waited, sizeof waited, "nothing");
            else if (got == SLOTS) (void)snprintf(waited, sizeof waited, "a fence of no slot");
            else (void)snprintf(waited, sizeof waited, "slot %d's submission of present %llu", got,
                                (unsigned long long)slot[got].serial);
            fprintf(stderr, "image fence: present %u (slot %u, image %u) waited for %s; want %s\n",
                    k + 1u, k % SLOTS, (unsigned)order[k], waited,
                    want[k] < 0 ? "nothing" : "slot 1's submission of present 2");
            ok = 0;
        }
        present_frame_submitted(f);
    }
    memcpy(s_swap_img_fence, saved, sizeof saved);
    s_present_submitted = saved_submitted;
    s_present_completed = saved_completed;
    if (ok) printf("gpu capture selftest: image fences OK (acquire order 0, 1, 2, 1, 0 over 3 slots)\n");
    return ok;
}

/* ---- when each picture reached the screen (#5856) ---------------------------------------------
 * The production thread and hand-over, with a pretend screen in vkWaitForPresentKHR's place, so no
 * device with VK_KHR_present_wait is needed. */
static SDL_AtomicInt s_shown_test_upto;   /* the newest id on the pretend screen */
static SDL_ThreadID  s_shown_test_presenter;
static SDL_AtomicInt s_shown_test_own_waits;   /* waits on the presenter's own thread */

static VKAPI_ATTR VkResult VKAPI_CALL shown_test_wait(VkDevice dev, VkSwapchainKHR swap, uint64_t id,
                                                     uint64_t timeout_ns) {
    (void)dev; (void)swap;
    if (SDL_GetCurrentThreadID() == s_shown_test_presenter) SDL_AddAtomicInt(&s_shown_test_own_waits, 1);
    const uint64_t until = SDL_GetTicksNS() + timeout_ns;
    do {
        if (id <= (uint64_t)SDL_GetAtomicInt(&s_shown_test_upto)) return VK_SUCCESS;
        SDL_DelayNS(500000u);
    } while (SDL_GetTicksNS() < until);
    return VK_TIMEOUT;
}

/* Pictures within a second at most; 0 when none came in `ms`. */
static unsigned shown_test_take(SrShown *out, SrScreen *screen, unsigned ms) {
    for (unsigned i = 0; i < ms; i++) {
        const unsigned n = sdl3vk_take_shown(out, 8u, screen);
        if (n) return n;
        SDL_DelayNS(1000000u);
    }
    return 0u;
}

static void shown_test_present(uint64_t queued_ns) {
    s_present_id++;
    shown_presented(queued_ns);
}

static int sdl3vk_shown_selftest(void) {
    if (s_shown_thread) return 1;   /* a real one runs: this is no Authentic run */
    const VkSwapchainKHR saved_swap = s_swap;
    const int saved_fifo = s_shown_fifo;
    SrShown got[8];
    SrScreen screen = { 0u, 0u, 0u };
    const uint32_t saved_n = s_swap_n;
    int ok = 1;
#define SHOWN_CHECK(cond, what) do { if (!(cond)) { ok = 0; \
        fprintf(stderr, "shown selftest: %s\n", (what)); } } while (0)
    SHOWN_CHECK(sdl3vk_take_shown(got, 8u, &screen) == 0u && !screen.period_ns,
                "a run that measures nothing named a screen");
    s_swap = (VkSwapchainKHR)(uintptr_t)0x5856u;
    s_swap_n = 3u;
    s_present_ids = s_shown_wanted = 1;
    s_wait_for_present = shown_test_wait;
    SDL_SetAtomicInt(&s_shown_test_upto, 0);
    s_shown_test_presenter = SDL_GetCurrentThreadID();
    SDL_SetAtomicInt(&s_shown_test_own_waits, 0);
    shown_start();
    s_shown_fifo = 1;
    s_screen_stale = 0;
    s_screen_period_ns = 16666667u;
    SHOWN_CHECK(s_shown_thread != NULL, "the thread did not start");

    shown_test_present(1000u);
    shown_test_present(2000u);
    SHOWN_CHECK(shown_test_take(got, &screen, 40u) == 0u, "a picture was reported before it was shown");
    SHOWN_CHECK(screen.period_ns == 16666667u, "the screen's period was not reported");
    SHOWN_CHECK(screen.room == 2u, "three images, one of them on the screen, leave room for two");
    uint64_t before = SDL_GetTicksNS();
    SDL_SetAtomicInt(&s_shown_test_upto, 1);
    SHOWN_CHECK(shown_test_take(got, &screen, 1000u) == 1u && got[0].queued_ns == 1000u &&
                    got[0].shown_ns >= before && got[0].shown_ns <= SDL_GetTicksNS(),
                "the first picture's times");
    /* Low latency learns from the watch that one of the two is shown, and waits for neither itself.
     * MUTANT: drop `watched` from latency_skip_present. */
    {
        const Sdl3VkLatencyPath path = s_latency_path;
        const int low = s_low_latency, fifo = s_latency_fifo;
        const uint64_t id = s_latency_id, shown = s_latency_shown, samples = s_latency_samples,
                       waiting = s_latency_waiting, hud_samples = s_latency_hud_samples,
                       hud_waiting = s_latency_hud_waiting;
        s_latency_path = SDL3VK_LATENCY_PRESENT_WAIT;
        s_low_latency = SDL3VK_LOW_LATENCY_MEASURE;
        s_latency_fifo = 1;
        s_latency_id = 2u;
        s_latency_shown = 0u;
        SHOWN_CHECK(latency_skip_present() == 0 && s_latency_shown == 1u && s_latency_samples == samples + 1u &&
                        SDL_GetAtomicInt(&s_shown_test_own_waits) == 0,
                    "low latency did not take the shown picture from the watch, or waited beside it");
        s_latency_path = path;
        s_low_latency = low;
        s_latency_fifo = fifo;
        s_latency_id = id;
        s_latency_shown = shown;
        s_latency_samples = samples;
        s_latency_waiting = waiting;
        s_latency_hud_samples = hud_samples;
        s_latency_hud_waiting = hud_waiting;
    }
    SDL_SetAtomicInt(&s_shown_test_upto, 2);
    SHOWN_CHECK(shown_test_take(got, &screen, 1000u) == 1u && got[0].queued_ns == 2000u,
                "the second picture's times");

    s_present_id++;   /* a present that failed: its id is never shown */
    shown_test_present(4000u);
    SDL_SetAtomicInt(&s_shown_test_upto, 4);
    SHOWN_CHECK(shown_test_take(got, &screen, 1000u) == 1u && got[0].queued_ns == 4000u &&
                    shown_test_take(got, &screen, 40u) == 0u,
                "the picture after a failed present");

    /* The swapchain goes while the thread waits on it: it is off it on return, and what was
     * waiting there is not reported. MUTANT: drop shown_leave_swapchain's wait. */
    shown_test_present(5000u);
    SDL_DelayNS(5000000u);
    shown_leave_swapchain();
    SHOWN_CHECK(!s_shown_waiting, "the thread still waits on a swapchain that goes");
    SDL_SetAtomicInt(&s_shown_test_upto, 5);
    SHOWN_CHECK(shown_test_take(got, &screen, 40u) == 0u, "a picture of the old swapchain was reported");

    const uint32_t epoch = screen.epoch;
    s_screen_stale = 1;
    shown_test_present(6000u);
    SDL_SetAtomicInt(&s_shown_test_upto, 6);
    SDL_DelayNS(20000000u);
    SHOWN_CHECK(sdl3vk_take_shown(got, 8u, &screen) == 0u && screen.epoch != epoch,
                "another screen kept the old one's pictures or its epoch");
    s_screen_period_ns = 16666667u;
    s_shown_fifo = 0;
    SHOWN_CHECK(sdl3vk_take_shown(got, 8u, &screen) == 0u && !screen.period_ns,
                "a screen was named without VSync");
#undef SHOWN_CHECK
    shown_stop();
    s_swap = saved_swap;
    s_swap_n = saved_n;
    s_shown_fifo = saved_fifo;
    if (ok) printf("gpu capture selftest: shown pictures OK (pretend screen)\n");
    return ok;
}

/* The real screen decides when it takes a picture: 60 a second, or only a few when it is switched off. So
 * these tests wait by the clock, and give up when one picture takes longer than this. */
#define SCREEN_TEST_WAIT_NS 5000000000ull
static uint64_t screen_test_end(void) { return SDL_GetTicksNS() + SCREEN_TEST_WAIT_NS; }

/* One present of these tests. Waiting by the clock hides a player that is slow on its own, and no speed
 * measured here could tell it from a slow screen. So the driver is asked instead: a present that shows
 * nothing was refused by it, skipped for low latency, or had no surface. Any other one the player held
 * back. Needs both pace_test_ seams. */
static int pace_test_present(const uint32_t *px) {
    const int refused = s_pace_test_refused;
    const uint64_t other = s_latency_skipped + s_present_busy_surface;
    const int r = sdl3vk_present_rgba(px);
    if (r == SDL3VK_PRESENT_DISPLAY_BUSY && s_pace_test_refused == refused &&
        s_latency_skipped + s_present_busy_surface == other)
        s_pace_test_held_back++;
    return r;
}

/* No present since the last call was held back. */
static int pace_test_none_held_back(const char *test) {
    const int held_back = s_pace_test_held_back;
    s_pace_test_held_back = 0;
    if (held_back)
        fprintf(stderr, "%s: the player held back %d present(s) that the display had not refused (want 0)\n",
                test, held_back);
    return !held_back;
}

static int sdl3vk_present_pacing_selftest(void) {
    static uint32_t px[PSP_W * PSP_H];
    const uint64_t period = 16683333u;   /* one guest VBLANK, 1001/60000 s */
    int ok = 1;
    sdl3vk_set_present_nowait(1);
    s_acquire_fn = pace_test_acquire;
    s_fence_status_fn = pace_test_fence_status;
    s_pace_test_held_back = 0;

    /* The real display may be busy too, so the warm-up only requires no failure. */
    for (int k = 0; k < PRESENT_FRAMES; k++) {
        int r = pace_test_present(px);
        if (r != 1 && r != SDL3VK_PRESENT_DISPLAY_BUSY) {
            fprintf(stderr, "pacing: warm-up present %d returned %d\n", k, r); ok = 0;
        }
    }

    s_pace_test_busy = 1;
    s_pace_test_waits = 0;
    const uint64_t busy_before = sdl3vk_present_busy_count();
    int busy = 0, late = 0;
    uint64_t worst = 0;
    const uint64_t t0 = SDL_GetTicksNS();
    for (int k = 0; k < PACE_TEST_FRAMES; k++) {
        const uint64_t due = t0 + (uint64_t)k * period;
        uint64_t now = SDL_GetTicksNS();
        if (now < due) SDL_DelayPrecise(due - now);
        /* Only the present's own time is measured: a late wake from the delay, or a stall between
         * presents, is the host's, not the present path's. */
        const uint64_t start = SDL_GetTicksNS();
        if (sdl3vk_present_rgba(px) == SDL3VK_PRESENT_DISPLAY_BUSY) busy++;
        const uint64_t spent = SDL_GetTicksNS() - start;
        /* A present that takes a whole period holds the guest past its next VBLANK. */
        if (spent > period) late++;
        if (spent > worst) worst = spent;
    }
    const uint64_t counted = sdl3vk_present_busy_count() - busy_before;
    if (s_pace_test_waits != 0 || late > PACE_TEST_LATE_MAX || busy != PACE_TEST_FRAMES ||
        counted != (uint64_t)PACE_TEST_FRAMES) {
        fprintf(stderr, "pacing: with the display holding every image, %d of %d present(s) waited "
                        "for it, %d present(s) took longer than a guest VBLANK period (worst %.1f ms), "
                        "%d present(s) reported DISPLAY_BUSY and %llu were counted (want 0, at most "
                        "%d, %d, %d)\n", s_pace_test_waits, PACE_TEST_FRAMES, late, (double)worst / 1e6,
                busy, (unsigned long long)counted, PACE_TEST_LATE_MAX, PACE_TEST_FRAMES, PACE_TEST_FRAMES);
        ok = 0;
    }

    /* Smooth motion's held present is a game-frame present too: with the display holding every
     * image it returns DISPLAY_BUSY before its show pass runs. Nothing of the held frame was
     * shown, so its caller still owes that frame (gui_ace_vblank). */
    {
        Sdl3VkShowPass saved = s_show_pass;
        s_pace_test_pass_calls = 0;
        sdl3vk_set_show_pass(pace_test_show_pass);
        const int held = sdl3vk_present_held();
        sdl3vk_set_show_pass(saved);
        if (held != SDL3VK_PRESENT_DISPLAY_BUSY || s_pace_test_pass_calls != 0) {
            fprintf(stderr, "pacing: with the display holding every image, the held present returned %d "
                            "and ran its show pass %d time(s) (want DISPLAY_BUSY and 0)\n", held,
                    s_pace_test_pass_calls);
            ok = 0;
        }
    }

    /* The display frees: presents are shown again (the real display may still need a VBLANK). */
    s_pace_test_busy = 0;
    int shown = 0;
    for (uint64_t end = screen_test_end(); !shown && SDL_GetTicksNS() < end;) {
        shown = pace_test_present(px) == 1;
        if (!shown) SDL_DelayPrecise(period);
    }
    if (!shown) { fprintf(stderr, "pacing: presents did not resume once the display freed\n"); ok = 0; }

    /* The frame slot about to be reused is still pending (a FIFO display that has not released
     * its acquire semaphore, or a GPU frames behind): the present returns DISPLAY_BUSY before
     * any acquire, keeps the slot, and the next present after it signals is shown. Every slot is
     * submitted first, so the poll reaches the fence. */
    int submitted = 0;
    for (uint64_t end = screen_test_end(); submitted < PRESENT_FRAMES && SDL_GetTicksNS() < end;) {
        if (pace_test_present(px) == 1) { submitted++; end = screen_test_end(); }
        else SDL_DelayPrecise(period);
    }
    s_pace_test_slot_pending = 1;
    const int acquires_before = s_pace_test_acquires;
    const int cursor_before = s_frame_cursor;
    const uint64_t slot_busy_before = s_present_busy_slot;
    const int pending_result = sdl3vk_present_rgba(px);
    /* Every slot reads unfinished; runs that may wait for the display report no backlog. */
    const int backlog = sdl3vk_present_backlog();
    sdl3vk_set_present_nowait(0);
    const int backlog_waiting = sdl3vk_present_backlog();
    sdl3vk_set_present_nowait(1);
    if (backlog != PRESENT_FRAMES || backlog_waiting != 0) {
        fprintf(stderr, "pacing: with every slot pending the backlog read %d, and %d with no-wait off (want %d "
                        "and 0)\n", backlog, backlog_waiting, PRESENT_FRAMES);
        ok = 0;
    }
    const int slot_acquires = s_pace_test_acquires - acquires_before;
    const int slot_cursor = s_frame_cursor;
    const uint64_t slot_counted = s_present_busy_slot - slot_busy_before;
    s_pace_test_slot_pending = 0;
    int after_slot = 0;
    for (uint64_t end = screen_test_end(); after_slot != 1 && SDL_GetTicksNS() < end;) {
        after_slot = pace_test_present(px);
        if (after_slot != 1) SDL_DelayPrecise(period);
    }
    if (submitted < PRESENT_FRAMES || pending_result != SDL3VK_PRESENT_DISPLAY_BUSY ||
        slot_acquires != 0 || slot_cursor != cursor_before || slot_counted != 1u ||
        after_slot != 1) {
        fprintf(stderr, "pacing: with the frame slot pending (%d of %d slots submitted first), the "
                        "present returned %d after %d acquire(s), moved the slot cursor %d -> %d, "
                        "counted %llu slot drop(s), and the next present returned %d (want "
                        "DISPLAY_BUSY, 0 acquires, the cursor kept, 1 counted, then 1)\n",
                submitted, PRESENT_FRAMES, pending_result, slot_acquires, cursor_before,
                slot_cursor, (unsigned long long)slot_counted, after_slot);
        ok = 0;
    }

    /* The acquired image's last submission is another slot's (#5228): the present is shown without
     * reaching the wait for that slot's fence, and leaves no acquired image or signalled semaphore,
     * so more presents than there are images are shown after it. The armed IMAGE_WAIT step fails a
     * present that waits; it stays armed when none does. */
    int image_shown = 0, image_waits = 0, image_after = 0;
    for (uint64_t end = screen_test_end(); !image_shown && !s_renderer_terminal && SDL_GetTicksNS() < end;) {
        const VkFence other = s_frame[(s_frame_cursor + PRESENT_FRAMES - 1) % PRESENT_FRAMES].fence;
        for (size_t i = 0; i < sizeof s_swap_img_fence / sizeof s_swap_img_fence[0]; i++)
            s_swap_img_fence[i] = other;
        s_pstep_fault = PSTEP_IMAGE_WAIT;
        s_pstep_fault_result = VK_TIMEOUT;
        image_shown = pace_test_present(px) == 1;
        if (s_pstep_fault != PSTEP_IMAGE_WAIT) image_waits++;
        s_pstep_fault = PSTEP_NONE;
        s_pstep_fault_result = VK_SUCCESS;
        if (!image_shown) SDL_DelayPrecise(period);
    }
    const int image_want = (int)s_swap_n + 1;
    for (uint64_t end = screen_test_end();
         image_after < image_want && !s_renderer_terminal && SDL_GetTicksNS() < end;) {
        if (pace_test_present(px) == 1) { image_after++; end = screen_test_end(); }
        else SDL_DelayPrecise(period);
    }
    if (!image_shown || image_waits || image_after != image_want) {
        fprintf(stderr, "pacing: with the acquired image's last submission in another slot, the present was "
                        "shown %d time(s), waited for that submission %d time(s), and %d present(s) followed "
                        "(want 1, 0, %d)\n", image_shown, image_waits, image_after, image_want);
        ok = 0;
    }

    /* No-wait off: the present waits for the display and shows the frame. */
    sdl3vk_set_present_nowait(0);
    s_pace_test_busy = 1;
    s_pace_test_waits = 0;
    int r = sdl3vk_present_rgba(px);
    if (r != 1 || s_pace_test_waits != 1) {
        fprintf(stderr, "pacing: with no-wait off the present returned %d after %d wait(s) "
                        "(want 1 after 1)\n", r, s_pace_test_waits);
        ok = 0;
    }
    s_pace_test_busy = 0;
    s_acquire_fn = NULL;
    s_fence_status_fn = NULL;
    if (!pace_test_none_held_back("pacing")) ok = 0;
    if (ok) printf("gpu capture selftest: present pacing OK (%d presents, none waited for a busy "
                   "display; %d took longer than a VBLANK period, the longest %.1f ms)\n", PACE_TEST_FRAMES,
                   late, (double)worst / 1e6);
    return ok;
}

/* ---- low latency in the present path (#2299) -------------------------------------------------
 * The test's display answers for the present wait: s_lat_test_queue presents behind the newest are
 * not shown yet. The device needs neither extension, so no present carries an id. */
static uint64_t s_lat_test_queue;
static int s_lat_test_asked;
static VkResult s_lat_test_error;
static VkResult lat_test_shown(uint64_t id) {
    s_lat_test_asked++;
    if (s_lat_test_error != VK_SUCCESS) return s_lat_test_error;
    return id + s_lat_test_queue <= s_latency_id ? VK_SUCCESS : VK_TIMEOUT;
}

/* The present id the last present carried, 0 for none. The device has not the extension, so the
 * present itself goes on without it. */
static uint64_t s_lat_test_present_id;
static VkResult lat_test_present(VkQueue queue, const VkPresentInfoKHR *info) {
    const VkPresentIdKHR *pid = (const VkPresentIdKHR *)info->pNext;
    s_lat_test_present_id = pid && pid->sType == VK_STRUCTURE_TYPE_PRESENT_ID_KHR &&
                            pid->swapchainCount == 1 && !pid->pNext ? pid->pPresentIds[0] : 0;
    VkPresentInfoKHR plain = *info;
    plain.pNext = NULL;
    return vkQueuePresentKHR(queue, &plain);
}

/* The tries that found no room on the screen: not judged, and counted with the presents not shown. */
static uint64_t s_lat_test_held;

/* Presents until `judged` of them reached the skip rule or one was skipped; returns how many. */
static int lat_test_presents(const uint32_t *px, int judged) {
    const uint64_t skipped = s_latency_skipped, samples = s_latency_samples;
    uint64_t seen = samples;
    for (uint64_t end = screen_test_end(); SDL_GetTicksNS() < end;) {
        const int r = pace_test_present(px);
        if (s_latency_skipped != skipped || s_latency_samples - samples >= (uint64_t)judged) {
            if (s_latency_skipped != skipped && r != SDL3VK_PRESENT_DISPLAY_BUSY) return -1;
            break;
        }
        if (r != 1 && r != SDL3VK_PRESENT_DISPLAY_BUSY) return -1;
        if (s_latency_samples != seen) { seen = s_latency_samples; end = screen_test_end(); }
        if (r != 1) { s_lat_test_held++; SDL_DelayPrecise(2000000u); }
    }
    return (int)(s_latency_samples - samples);
}

static int sdl3vk_low_latency_selftest(void) {
    static uint32_t px[PSP_W * PSP_H];
    const int window = (int)SDL3VK_QUEUE_WINDOW;
    int ok = 1;
    const int saved_fifo = s_latency_fifo;
    s_present_shown_fn = lat_test_shown;
    s_latency_path = SDL3VK_LATENCY_PRESENT_WAIT;
    s_low_latency = SDL3VK_LOW_LATENCY_ON;
    latency_new_swapchain(VK_PRESENT_MODE_FIFO_KHR);
    sdl3vk_set_present_nowait(1);

    /* Two frames always queued: the second window's last present is skipped, acquires nothing, and is
     * counted with the presents not shown. */
    s_lat_test_queue = 2;
    s_acquire_fn = pace_test_acquire;
    s_fence_status_fn = pace_test_fence_status;
    s_pace_test_held_back = 0;
    /* Until two presents are behind the newest. A judged try may still find no image, so the presents
     * themselves are counted; measuring skips none of them. */
    s_low_latency = SDL3VK_LOW_LATENCY_MEASURE;
    const uint64_t first = s_latency_id;
    for (uint64_t end = screen_test_end(); s_latency_id < first + 2u && SDL_GetTicksNS() < end;)
        if (pace_test_present(px) != 1) SDL_DelayPrecise(2000000u);
    s_low_latency = SDL3VK_LOW_LATENCY_ON;
    memset(&s_latency_drain, 0, sizeof s_latency_drain);
    s_latency_drain.before = 2;            /* as after a first window with the same count */
    s_latency_drain.stood = 1;
    s_latency_hud_samples = s_latency_hud_waiting = 0;
    int judged = lat_test_presents(px, window - 1);
    const int early = s_latency_skipped != 0;
    const int acquires = s_pace_test_acquires;
    const uint64_t busy = sdl3vk_present_busy_count() - s_lat_test_held;
    judged += lat_test_presents(px, 1);
    if (early || judged != window || s_latency_skipped != 1 || s_pace_test_acquires != acquires ||
        sdl3vk_present_busy_count() - s_lat_test_held != busy + 1u) {
        fprintf(stderr, "low latency: with 2 frames queued, %d present(s) judged, %llu skipped%s, %d "
                        "acquire(s) and %llu counted for the skipped one (want %d, 1, 0, 1)\n",
                judged, (unsigned long long)s_latency_skipped, early ? " (early)" : "",
                s_pace_test_acquires - acquires,
                (unsigned long long)(sdl3vk_present_busy_count() - s_lat_test_held - busy), window);
        ok = 0;
    }
    /* The performance HUD has the queue's row, in a box one row taller. */
    sdl3vk_hud_set_enabled(1);
    s_low_latency = SDL3VK_LOW_LATENCY_MEASURE;
    s_hud_last.h = 0;
    char row[32];
    latency_hud_text(row, sizeof row);
    for (uint64_t end = screen_test_end(); !s_hud_last.h && SDL_GetTicksNS() < end;)
        if (pace_test_present(px) != 1) SDL_DelayPrecise(2000000u);
    if (s_hud_last.h != HUD_H + HUD_LATENCY_H || !cap_test_hud_ink(100, 200, HUD_H - 2, 240, 240, 240) ||
        strcmp(row, "Queue:     2.0 frames") != 0) {
        fprintf(stderr, "low latency: the HUD is %d high, its row '%s' (want %d, 'Queue:     2.0 "
                        "frames', drawn)\n", s_hud_last.h, row, HUD_H + HUD_LATENCY_H);
        ok = 0;
    }
    sdl3vk_hud_set_enabled(0);
    /* Measuring skips nothing; a present that may wait, or a swapchain that is not FIFO, does not
     * even ask. */
    /* From the state the skip above came from, and through three windows. */
    memset(&s_latency_drain, 0, sizeof s_latency_drain);
    s_latency_drain.before = 2;
    s_latency_drain.stood = 1;
    judged = lat_test_presents(px, 3 * window);
    if (judged != 3 * window || s_latency_skipped != 1) {
        fprintf(stderr, "low latency: measuring judged %d present(s), with %llu skipped so far (want %d, 1)\n",
                judged, (unsigned long long)s_latency_skipped, 3 * window);
        ok = 0;
    }
    s_low_latency = SDL3VK_LOW_LATENCY_ON;
    memset(&s_latency_drain, 0, sizeof s_latency_drain);
    s_lat_test_asked = 0;
    sdl3vk_set_present_nowait(0);
    const int waited = sdl3vk_present_rgba(px);
    sdl3vk_set_present_nowait(1);
    s_latency_fifo = 0;
    latency_hud_text(row, sizeof row);
    (void)sdl3vk_present_rgba(px);
    s_latency_fifo = 1;
    if (waited != 1 || s_lat_test_asked != 0 || strcmp(row, "Queue:     VSync off") != 0) {
        fprintf(stderr, "low latency: a waiting present returned %d and the display was asked %d "
                        "time(s) where no frame may be skipped, row '%s' (want 1, 0, 'Queue:     VSync "
                        "off')\n", waited, s_lat_test_asked, row);
        ok = 0;
    }
    /* A wait that fails is no answer: nothing is counted, and the present goes on to its acquire. */
    const uint64_t samples = s_latency_samples;
    s_lat_test_error = VK_ERROR_OUT_OF_DATE_KHR;
    const int before = s_pace_test_acquires;
    for (uint64_t end = screen_test_end(); s_pace_test_acquires == before && SDL_GetTicksNS() < end;)
        if (pace_test_present(px) != 1) SDL_DelayPrecise(2000000u);
    s_lat_test_error = VK_SUCCESS;
    if (s_latency_samples != samples || s_pace_test_acquires == before) {
        fprintf(stderr, "low latency: a failed present wait was counted, or stopped the present\n");
        ok = 0;
    }
    /* A present that was not enqueued takes no id; a new swapchain has none of the old one's
     * frames to wait for. */
    const uint64_t id = s_latency_id;
    sdl3vk_set_present_nowait(0);
    sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_HOST_MEMORY);
    const int refused = sdl3vk_present_rgba(px);
    if (refused != -1 || s_latency_id != id || s_latency_shown != id || s_latency_drain.seen != 0) {
        fprintf(stderr, "low latency: a refused present returned %d and moved the id %llu -> %llu, "
                        "with %llu shown after the rebuild (want -1, both kept, all shown)\n", refused,
                (unsigned long long)id, (unsigned long long)s_latency_id,
                (unsigned long long)s_latency_shown);
        ok = 0;
    }
    if (sdl3vk_present_rgba(px) != 1 || s_latency_id != id + 1u) {
        fprintf(stderr, "low latency: the present after it did not take the next id\n");
        ok = 0;
    }
    /* With the device's features on the present carries the id the wait will ask for, and without
     * them none. */
    s_queue_present_fn = lat_test_present;
    for (int on = 1; on >= 0; on--) {
        s_present_ids = on;
        s_lat_test_present_id = 99;
        const int shown = sdl3vk_present_rgba(px);
        if (shown != 1 || s_lat_test_present_id != (on ? s_latency_id : 0u)) {
            fprintf(stderr, "low latency: with present ids %s the present returned %d and carried id "
                            "%llu (want 1, %llu)\n", on ? "on" : "off", shown,
                    (unsigned long long)s_lat_test_present_id,
                    (unsigned long long)(on ? s_latency_id : 0u));
            ok = 0;
        }
    }
    s_queue_present_fn = NULL;
    s_acquire_fn = NULL;
    s_fence_status_fn = NULL;
    if (!pace_test_none_held_back("low latency")) ok = 0;
    s_present_shown_fn = NULL;
    s_latency_path = SDL3VK_LATENCY_NONE;
    s_low_latency = SDL3VK_LOW_LATENCY_OFF;
    s_latency_fifo = saved_fifo;
    if (ok) puts("gpu capture selftest: low latency skips a standing frame and no other OK");
    return ok;
}

#ifdef SR_VIDEOREC_SELFTEST
/* ---- HDR10 output in every present path (#2298) ----------------------------------------------
 * The test's surface list offers HDR10 and the real swapchain stands in for one (create_swapchain's
 * s_test_hdr_stand_in), so each present runs the production path, encode included, and the test
 * reads the encoded texels back. The wanted codes were computed apart from the shader, in double
 * precision, from the published formulas (IEC 61966-2-1, ITU-R BT.2087, SMPTE ST 2084), and are
 * allowed one code of 32-bit float rounding. */
typedef struct { uint8_t rgb[3]; int code[2][3]; } HdrTestColour;   /* codes at 200 and 400 cd/m2 */
static const HdrTestColour k_hdr_test_colours[] = {
    { { 255, 255, 255 }, { { 592, 592, 592 }, { 668, 668, 668 } } },
    { { 0, 0, 0 },       { { 0, 0, 0 },       { 0, 0, 0 } } },
    { { 128, 128, 128 }, { { 436, 436, 436 }, { 505, 505, 505 } } },
    { { 255, 0, 0 },     { { 543, 333, 224 }, { 617, 394, 274 } } },
    { { 0, 255, 0 },     { { 478, 584, 354 }, { 548, 658, 417 } } },
    { { 0, 0, 255 },     { { 295, 200, 581 }, { 353, 247, 656 } } },
    { { 10, 20, 30 },    { { 151, 170, 205 }, { 190, 212, 252 } } },
    { { 255, 0, 255 },   { { 550, 346, 583 }, { 624, 408, 657 } } },
};
enum { HDR_TEST_COLOURS = sizeof k_hdr_test_colours / sizeof k_hdr_test_colours[0] };

/* The encoded image after the last present, w x h texels in c->map; 0 on failure. */
static int hdr_test_read(CapBuffer *c) {
    const VkImage img = hdr_encoded(s_hdr);
    if (!img || !cap_ensure(c, s_swap_ext.width, s_swap_ext.height) ||
        vkQueueWaitIdle(s_queue) != VK_SUCCESS) return 0;
    vkResetCommandBuffer(s_cmd, 0);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (vkBeginCommandBuffer(s_cmd, &bi) != VK_SUCCESS ||
        !cap_record(s_cmd, c, img, (int)s_swap_ext.width, (int)s_swap_ext.height) ||
        vkEndCommandBuffer(s_cmd) != VK_SUCCESS) return 0;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cmd;
    return vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
           vkQueueWaitIdle(s_queue) == VK_SUCCESS && cap_invalidate_readback(c);
}

/* Whether the texel at x, y is this colour's code at 200 (level 0) or 400 cd/m2 (level 1). */
static int hdr_test_texel(const CapBuffer *c, uint32_t x, uint32_t y, const HdrTestColour *want,
                          int level, int red_high, const char *what) {
    uint32_t v;
    memcpy(&v, (const uint8_t *)c->map + ((size_t)y * s_swap_ext.width + x) * 4u, sizeof v);
    const int high = (int)(v >> 20 & 1023u), low = (int)(v & 1023u);
    const int got[3] = { red_high ? high : low, (int)(v >> 10 & 1023u), red_high ? low : high };
    int ok = v >> 30 == 3u;
    for (int i = 0; i < 3; i++)
        if (abs(got[i] - want->code[level][i]) > 1) ok = 0;
    if (!ok)
        fprintf(stderr, "hdr: %s: colour %u,%u,%u at %u,%u is %d,%d,%d alpha %u (want %d,%d,%d alpha "
                        "3)\n", what, want->rgb[0], want->rgb[1], want->rgb[2], (unsigned)x, (unsigned)y,
                got[0], got[1], got[2], (unsigned)(v >> 30), want->code[level][0], want->code[level][1],
                want->code[level][2]);
    return ok;
}

/* What the display was last told of the picture's brightness, and how often. */
static int s_hdr_test_sent, s_hdr_test_sent_nits;
static VKAPI_ATTR void VKAPI_CALL hdr_test_metadata(VkDevice dev, uint32_t n, const VkSwapchainKHR *swap,
                                                    const VkHdrMetadataEXT *m) {
    s_hdr_test_sent++;
    s_hdr_test_sent_nits = dev == s_dev && n == 1 && swap[0] == s_swap &&
                           m->maxLuminance == m->maxContentLightLevel &&
                           m->maxLuminance == m->maxFrameAverageLightLevel ? (int)m->maxLuminance : -1;
}

/* Windows' answer to "is HDR on here" (hdr_system_on), from SDL's own properties: the window's on the
 * display it was set for, and after a move the new display's, whichever of the two says HDR. */
static int hdr_test_system_on(void) {
    const SDL_PropertiesID window = SDL_GetWindowProperties(s_win);
    const SDL_DisplayID here = SDL_GetDisplayForWindow(s_win), made_on = s_hdr_window_display;
    const SDL_PropertiesID display = SDL_GetDisplayProperties(here);
    const bool window_was = SDL_GetBooleanProperty(window, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
    const bool display_was = SDL_GetBooleanProperty(display, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    int ok = 1;
    for (int k = 0; k < 4; k++) {
        const bool moved = (k & 1) != 0, window_on = (k & 2) != 0;
        (void)SDL_SetBooleanProperty(window, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, window_on);
        (void)SDL_SetBooleanProperty(display, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, !window_on);
        s_hdr_window_display = moved ? here + 1u : here;
        const int on = hdr_system_on();
        if (on != (moved ? !window_on : window_on)) {
            fprintf(stderr, "hdr: a window %s with its HDR %s and its display's %s is HDR %d\n",
                    moved ? "moved here" : "made here", window_on ? "on" : "off",
                    window_on ? "off" : "on", on);
            ok = 0;
        }
    }
    /* A change of this display's HDR sets the window's property, which counts here from then on. */
    SDL_Event ev;
    memset(&ev, 0, sizeof ev);
    ev.type = SDL_EVENT_WINDOW_HDR_STATE_CHANGED;
    ev.window.windowID = SDL_GetWindowID(s_win);
    s_hdr_window_display = here + 1u;
    if (!SDL_PushEvent(&ev) || !sdl3vk_poll() || s_hdr_window_display != here) {
        fprintf(stderr, "hdr: the window's HDR change was not taken as this display's\n");
        ok = 0;
    }
    (void)SDL_SetBooleanProperty(window, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, window_was);
    (void)SDL_SetBooleanProperty(display, SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, display_was);
    s_hdr_window_display = made_on;
    return ok;
}

static int sdl3vk_hdr_selftest(void) {
    static uint32_t px[PSP_W * PSP_H];
    static const VkSurfaceFormatKHR abgr[] = {
        { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT } };
    static const VkSurfaceFormatKHR argb[] = {
        { VK_FORMAT_A2R10G10B10_UNORM_PACK32, VK_COLOR_SPACE_HDR10_ST2084_EXT } };
    static const VkSurfaceFormatKHR sdr[] = {
        { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    const VkFormat sdr_fmt = s_swap_fmt;
    int win_w = 0, win_h = 0;
    (void)SDL_GetWindowSize(s_win, &win_w, &win_h);
    const Sdl3VkShowPass saved_show = s_show_pass;
    int (*const saved_ui)(const Sdl3VkUiPass *) = s_ui_pass;
    CapBuffer enc;
    memset(&enc, 0, sizeof enc);
    int ok = 1;
    sdl3vk_set_show_pass(NULL);
    sdl3vk_set_ui_pass(NULL);
    for (int y = 0; y < PSP_H; y++)
        for (int x = 0; x < PSP_W; x++) {
            const uint8_t *c = k_hdr_test_colours[x * HDR_TEST_COLOURS / PSP_W].rgb;
            px[y * PSP_W + x] = 0xFF000000u | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2];
        }
    if (!hdr_test_system_on()) ok = 0;
    const PFN_vkSetHdrMetadataEXT saved_metadata = s_set_hdr_metadata;
    s_set_hdr_metadata = hdr_test_metadata;
    s_hdr_color_spaces = 1;
    s_test_hdr_stand_in = 1;
    s_test_surface_pairs = abgr;
    s_test_surface_pair_n = 2;

    /* A game frame, at both white levels and in both HDR10 formats: every bar is its colour's code,
     * and a capture of the frame is the guest's own. */
    static const struct { const VkSurfaceFormatKHR *list; uint32_t n; int nits, level, red_high, limit; }
    frames[] = {
        { abgr, 2, 200, 0, 0, 0 }, { argb, 1, 400, 1, 1, 0 }, { abgr, 2, 200, 0, 0, 0 },
        { abgr, 2, 200, 0, 0, HDR_TEST_UNSUPPORTED },
        { abgr, 2, 200, 0, 0, HDR_TEST_WIDTH }, { abgr, 2, 200, 0, 0, HDR_TEST_HEIGHT },
        { abgr, 2, 200, 0, 0, HDR_TEST_VK10 },
        { abgr, 2, 200, 0, 0, HDR_TEST_IMAGE }, { abgr, 2, 200, 0, 0, HDR_TEST_VIEW } };
    CapBuffer reference = {0};
    size_t reference_bytes = 0;
    for (size_t k = 0; k < sizeof frames / sizeof frames[0]; k++) {
        s_test_surface_pairs = frames[k].list;
        s_test_surface_pair_n = frames[k].n;
        s_hdr_nits = frames[k].nits;
        /* Change format at the same size, resize, then refuse mutable images (#6297). */
        if (k == 2) {
            (void)SDL_SetWindowSize(s_win, 720, 408);
            (void)SDL_SyncWindow(s_win);
        }
        s_hdr_test_sent = 0;
        const uint32_t saved_api = s_pdev_api_version;
        hdr_test_limit = frames[k].limit;
        if (hdr_test_limit == HDR_TEST_VK10) s_pdev_api_version = VK_API_VERSION_1_0;
        const int made = create_swapchain();
        s_pdev_api_version = saved_api;
        hdr_test_limit = 0;
        const VkFormat format = frames[k].list[frames[k].n - 1].format;
        VkImageFormatProperties props;
        const int supported = !frames[k].limit && s_pdev_api_version >= VK_API_VERSION_1_1 &&
            vkGetPhysicalDeviceImageFormatProperties(s_pdev, format, VK_IMAGE_TYPE_2D,
                VK_IMAGE_TILING_OPTIMAL, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT,
                &props) == VK_SUCCESS &&
            s_swap_ext.width <= props.maxExtent.width && s_swap_ext.height <= props.maxExtent.height;
        const VkFormat want = supported ? format : VK_FORMAT_R32_UINT;
        if (hdr_test_backing != want) {
            fprintf(stderr, "hdr: case %u: encoded format %d, want %d\n",
                    (unsigned)k, (int)hdr_test_backing, (int)want);
            ok = 0;
        }
        if (s_hdr_test_sent != 1 || s_hdr_test_sent_nits != frames[k].nits) {
            fprintf(stderr, "hdr: case %u: the display was told %d time(s), last %d cd/m2 (want 1, %d)\n",
                    (unsigned)k, s_hdr_test_sent, s_hdr_test_sent_nits, frames[k].nits);
            ok = 0;
        }
        int shown = 0;
        for (int i = 0; made && i < PRESENT_FRAMES + 1; i++) shown += sdl3vk_present_rgba(px) == 1;
        if (!made || shown != PRESENT_FRAMES + 1 || sdl3vk_hdr_state() != SDL3VK_HDR_ON ||
            s_swap_fmt != HDR_PICTURE_FORMAT || !hdr_test_read(&enc)) {
            fprintf(stderr, "hdr: case %u: swapchain made %d, %d of %d presents shown, state %d\n",
                    (unsigned)k, made, shown, PRESENT_FRAMES + 1, (int)sdl3vk_hdr_state());
            ok = 0;
            continue;
        }
        const Sdl3VkPresentPlan plan = sdl3vk_window_plan(PSP_W, PSP_H, (int)s_swap_ext.width,
                                                          (int)s_swap_ext.height);
        for (int c = 0; c < HDR_TEST_COLOURS; c++)
            if (!hdr_test_texel(&enc, (uint32_t)(plan.x + plan.w * (2 * c + 1) / (2 * HDR_TEST_COLOURS)),
                                (uint32_t)(plan.y + plan.h / 2), &k_hdr_test_colours[c], frames[k].level,
                                frames[k].red_high, "game frame")) ok = 0;
        if (k == 2) {
            reference = enc;
            reference_bytes = (size_t)s_swap_ext.width * s_swap_ext.height * 4u;
            memset(&enc, 0, sizeof enc);
        } else if (frames[k].limit &&
                   (reference_bytes != (size_t)s_swap_ext.width * s_swap_ext.height * 4u ||
                    memcmp(reference.map, enc.map, reference_bytes))) {
            fprintf(stderr, "hdr: the fallback changed the encoded picture\n");
            ok = 0;
        }
    }
    cap_free_buffer(&reference);
    cap_test_fill_cpu(px, PSP_W, PSP_H);
    if (!sr_capture_arm("selftest_hdr.ppm") || sdl3vk_present_rgba(px) != 1 || sr_capture_result() != 1 ||
        !cap_test_verify_ppm("selftest_hdr.ppm", PSP_W, PSP_H)) {
        fprintf(stderr, "hdr: a capture is not the guest's frame\n");
        ok = 0;
    }
    (void)remove("selftest_hdr.ppm");

    /* The UI pass and the HUD draw into the same picture: magenta over the whole window, at the
     * game's white, with the HUD's own copy made. */
    sdl3vk_set_ui_pass(test_ui_pass);
    if (sdl3vk_present_rgba(px) != 1 || !hdr_test_read(&enc) ||
        !hdr_test_texel(&enc, 1, 1, &k_hdr_test_colours[7], 0, 0, "UI pass") ||
        !hdr_test_texel(&enc, s_swap_ext.width - 1u, s_swap_ext.height - 1u, &k_hdr_test_colours[7], 0, 0,
                        "UI pass")) ok = 0;
    sdl3vk_set_ui_pass(NULL);
    hud_set_mode(SDL3VK_HUD_PERF);
    const unsigned copies = s_hud_last.copies;
    const int hud = sdl3vk_present_rgba(px);
    hud_set_mode(SDL3VK_HUD_OFF);
    if (hud != 1 || s_hud_last.copies != copies + 1u) {
        fprintf(stderr, "hdr: the HUD was not drawn\n");
        ok = 0;
    }

    /* The pause overlay, whole and in layers, has the game's white too. */
    int ow = 0, oh = 0, rgba = -1;
    const size_t bytes = sdl3vk_overlay_extent(&ow, &oh, &rgba) == 1 ? (size_t)ow * (size_t)oh * 4u : 0u;
    uint8_t *white = bytes ? (uint8_t *)malloc(bytes) : NULL;
    uint8_t *clear = bytes ? (uint8_t *)calloc(1, bytes) : NULL;
    if (white && clear) {
        memset(white, 255, bytes);
        if (rgba != 1 || overlay_test_show(white, ow * 4) != 1 || !hdr_test_read(&enc) ||
            !hdr_test_texel(&enc, 3, 3, &k_hdr_test_colours[0], 0, 0, "pause overlay")) {
            fprintf(stderr, "hdr: pause overlay not shown in HDR (order %d)\n", rgba);
            ok = 0;
        }
        const int half = overlay_test_layers(white, ow * 4, clear, ow * 4, ow, oh);
        if (half != 1 || !hdr_test_read(&enc) ||
            !hdr_test_texel(&enc, 3, 3, &k_hdr_test_colours[0], 0, 0, "layered pause overlay")) {
            fprintf(stderr, "hdr: the layered pause overlay returned %d\n", half);
            ok = 0;
        }
    } else {
        fprintf(stderr, "hdr: no pause overlay extent, or out of memory\n");
        ok = 0;
    }
    free(white);
    free(clear);
    sdl3vk_overlay_release();

    hdr_test_limit = HDR_TEST_BOTH;
    if (!s_hdr || hdr_resize(s_hdr, 64, 64, VK_FORMAT_A2B10G10R10_UNORM_PACK32) ||
        hdr_picture(s_hdr) || hdr_encoded(s_hdr)) {
        fprintf(stderr, "hdr: kept an image after both formats failed\n");
        ok = 0;
    }
    hdr_test_limit = 0;

    /* Each way HDR cannot be had shows SDR in the surface's own format, and says unavailable. The
     * last is a driver that refuses the swapchain, which no later rebuild asks for again. */
    static const char *const without[] = { "no colour-space extension", "an SDR surface",
                                           "a refused swapchain", "a rebuild after the refusal" };
    for (int k = 0; k < 4; k++) {
        s_hdr_color_spaces = k != 0;
        s_test_surface_pairs = k == 1 ? sdr : abgr;
        s_test_surface_pair_n = k == 1 ? 1u : 2u;
        s_test_hdr_stand_in = k == 2 ? 2 : 1;
        const unsigned creates = s_test_swap_creates;
        s_hdr_test_sent = 0;
        const int made = create_swapchain();
        if (s_hdr_test_sent) {
            fprintf(stderr, "hdr: %s: the display was sent HDR metadata\n", without[k]);
            ok = 0;
        }
        const unsigned asked = s_test_swap_creates - creates;
        if (!made || sdl3vk_renderer_terminal() || sdl3vk_hdr_state() != SDL3VK_HDR_UNAVAILABLE ||
            s_swap_fmt != VK_FORMAT_B8G8R8A8_UNORM || asked != (k == 2 ? 2u : 1u) ||
            sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "hdr: %s: made %d, state %d, format %d after %u creation(s) (want 1, %d, %d, "
                            "%d)\n", without[k], made, (int)sdl3vk_hdr_state(), (int)s_swap_fmt, asked,
                    (int)SDL3VK_HDR_UNAVAILABLE, (int)VK_FORMAT_B8G8R8A8_UNORM, k == 2 ? 2 : 1);
            ok = 0;
        }
    }

    /* Off again: the surface's own swapchain. */
    s_set_hdr_metadata = saved_metadata;
    s_test_surface_pairs = NULL;
    s_test_surface_pair_n = 0;
    s_test_hdr_stand_in = 0;
    s_hdr_nits = s_hdr_color_spaces = s_hdr_failed = 0;
    (void)SDL_SetWindowSize(s_win, win_w, win_h);
    (void)SDL_SyncWindow(s_win);
    if (!create_swapchain() || s_swap_fmt != sdr_fmt || sdl3vk_hdr_state() != SDL3VK_HDR_NONE) {
        fprintf(stderr, "hdr: the SDR swapchain did not come back\n");
        ok = 0;
    }
    cap_free_buffer(&enc);
    sdl3vk_set_show_pass(saved_show);
    sdl3vk_set_ui_pass(saved_ui);
    if (ok) puts("gpu capture selftest: HDR10 output of the game, the UI pass and both pause overlays, and "
                 "each way back to SDR OK");
    return ok;
}

#endif /* SR_VIDEOREC_SELFTEST */

/* ---- what a show pass learns of its present, and the finished-submission count ---------------
 * Each show pass is told once how its present ended and which submission carries its commands.
 * The count of finished submissions moves only when the presenter has seen a fence signalled: it
 * never passes a pending submission. A present that fails after its submission (an out-of-date
 * swapchain) keeps its slot and is told it failed; the swapchain rebuild waits for every frame,
 * so the count then reaches that submission. */
static int s_done_test_calls, s_done_test_result;
static uint64_t s_done_test_submission;
static void done_test_show_done(int result, uint64_t submission) {
    s_done_test_calls++;
    s_done_test_result = result;
    s_done_test_submission = submission;
}

static int sdl3vk_present_completed_selftest(void) {
    static uint32_t px[PSP_W * PSP_H];
    int ok = 1;
    const Sdl3VkShowPass saved_pass = s_show_pass;
    const Sdl3VkShowDone saved_done = s_show_done;
    sdl3vk_set_present_nowait(0);
    sdl3vk_set_show_pass(pace_test_show_pass);
    sdl3vk_set_show_done(done_test_show_done);
    s_done_test_calls = 0;

    const uint64_t first = s_present_submitted + 1u;
    const int shown = sdl3vk_present_rgba(px);
    const int shown_calls = s_done_test_calls, shown_result = s_done_test_result;
    const uint64_t shown_submission = s_done_test_submission;
    const uint64_t completed_after_shown = sdl3vk_present_completed();   /* its fence not yet seen */
    const int cursor = s_frame_cursor;
    sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_DATE_KHR);
    const int failed = sdl3vk_present_rgba(px);
    const int failed_calls = s_done_test_calls, failed_result = s_done_test_result;
    const uint64_t failed_submission = s_done_test_submission;
    const int failed_cursor = s_frame_cursor;
    const uint64_t completed_after_fail = sdl3vk_present_completed();
    const int again = sdl3vk_present_rgba(px);
    const uint64_t completed_again = sdl3vk_present_completed();
    if (shown != 1 || shown_calls != 1 || shown_result != 1 || shown_submission != first ||
        completed_after_shown >= first || failed != -1 || failed_calls != 2 || failed_result != -1 || failed_submission != first + 1u ||
        failed_cursor != cursor || completed_after_fail != first + 1u || again != 1 ||
        s_done_test_calls != 3 || s_done_test_submission != first + 2u || completed_again < first + 1u ||
        completed_again > s_present_submitted) {
        fprintf(stderr, "show done: shown %d (%d call(s), %d, submission %llu of %llu, %llu finished); out "
                        "of date %d (%d, submission %llu, cursor %d -> %d, %llu finished); next %d (%d "
                        "call(s), submission %llu, %llu finished) (want 1, 1 call, 1, the first, an older "
                        "one finished; -1, -1, the next, "
                        "the cursor kept, finished by the rebuild; 1, 3 calls, the one after, the "
                        "failed one finished)\n",
                shown, shown_calls, shown_result, (unsigned long long)shown_submission,
                (unsigned long long)first, (unsigned long long)completed_after_shown, failed, failed_result, (unsigned long long)failed_submission,
                cursor, failed_cursor, (unsigned long long)completed_after_fail, again,
                s_done_test_calls, (unsigned long long)s_done_test_submission,
                (unsigned long long)completed_again);
        ok = 0;
    }

    /* A slot still pending under no-wait: the present returns DISPLAY_BUSY before its show pass, so
     * no pass is told anything, and the count does not move. Every slot is submitted first, so the
     * poll reaches the fence. */
    for (int k = 0; k < PRESENT_FRAMES; k++) (void)sdl3vk_present_rgba(px);
    sdl3vk_set_present_nowait(1);
    s_pace_test_slot_pending = 1;
    s_fence_status_fn = pace_test_fence_status;
    const int calls_before = s_done_test_calls;
    const uint64_t completed_before = sdl3vk_present_completed();
    const int pending = sdl3vk_present_rgba(px);
    const uint64_t completed_pending = sdl3vk_present_completed();
    s_pace_test_slot_pending = 0;
    s_fence_status_fn = NULL;
    sdl3vk_set_present_nowait(0);
    /* Every fence waited: the count is the newest submission. */
    const int all = wait_all_present_frames();
    sdl3vk_set_present_nowait(1);
    if (sdl3vk_present_backlog() != 0) {
        fprintf(stderr, "show done: every fence waited, and a backlog of %d\n", sdl3vk_present_backlog());
        ok = 0;
    }
    sdl3vk_set_present_nowait(0);
    if (pending != SDL3VK_PRESENT_DISPLAY_BUSY || s_done_test_calls != calls_before ||
        completed_pending != completed_before || !all ||
        sdl3vk_present_completed() != s_present_submitted) {
        fprintf(stderr, "show done: with the slot pending the present returned %d, told %d pass(es) and "
                        "moved the count %llu -> %llu; after every wait the count is %llu of %llu (want "
                        "DISPLAY_BUSY, none, unmoved, every submission)\n",
                pending, s_done_test_calls - calls_before, (unsigned long long)completed_before,
                (unsigned long long)completed_pending, (unsigned long long)sdl3vk_present_completed(),
                (unsigned long long)s_present_submitted);
        ok = 0;
    }
    sdl3vk_set_show_pass(saved_pass);
    sdl3vk_set_show_done(saved_done);
    if (ok) printf("gpu capture selftest: show pass outcomes and the finished-submission count OK\n");
    return ok;
}

#ifdef SR_VIDEOREC_SELFTEST
/* A display the presenter cannot draw into when the game window opens (#4545): sdl3vk_init on a
 * surface that offers only a 10-bit pair, or that does not allow TRANSFER_DST, asks for no
 * swapchain, fails after it found its device, and unwinds every object it made; and
 * sdl3vk_display_unsupported() still says so afterwards, which gui_init reads to stop the run by
 * name instead of falling back to a window without the pause menu (the GDI window, or none). A
 * surface whose format list grows on every read, with only an sRGB pair in the part read, fails
 * the same way, kept as sdl3vk_display_unsettled() (not unsupported), which gui_init refuses too.
 * The next init on the real surface clears both. Returns 0, 77 when Vulkan is unavailable, or 1. */
static int sdl3vk_unsupported_display_selftest(void) {
    if (!sdl3vk_init("Nakagawa GPU display selftest")) return cap_test_init_failed();
    sdl3vk_shutdown();
    const int errors = sdl3vk_validation_error_count();
    int ok = 1;
    /* As in the lifecycle selftest: the test's own instance and SDL video reference keep the
     * driver and the display connection up across the init cycles below. */
    VkInstance keep = selftest_create_keep_instance();
    const int keep_video = SDL_InitSubSystem(SDL_INIT_VIDEO) ? 1 : 0;
    s_lifecycle_test_holds_video = keep_video;

    static const VkSurfaceFormatKHR only_10bit[] = {
        { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    /* Every count misses the last entry, B8G8R8A8_UNORM, so every read is VK_INCOMPLETE. */
    static const VkSurfaceFormatKHR srgb_then_grown[] = {
        { VK_FORMAT_B8G8R8A8_SRGB, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR },
        { VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR } };
    const struct {
        const char *what;
        const VkSurfaceFormatKHR *list;   /* NULL: the real list */
        uint32_t n, grow, lag;
        VkImageUsageFlags usage;          /* nonzero: the surface's usages ANDed with it */
        int unsupported, unsettled;       /* what is kept after the unwind */
    } cases[] = {
        { "only a 10-bit pair", only_10bit, 1, 0, 0, 0, 1, 0 },
        { "no TRANSFER_DST usage", NULL, 0, 0, 0, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 1, 0 },
        { "a list that grows on every read", srgb_then_grown, 2, 1, 1000, 0, 0, 1 },
    };
    for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
        const unsigned creates = s_test_swap_creates;
        s_test_surface_pairs = cases[c].list;
        s_test_surface_pair_n = cases[c].n;
        s_test_surface_pair_grow = cases[c].grow;
        s_test_surface_pair_lag = cases[c].lag;
        s_test_surface_usage_mask = cases[c].usage;
        const int inited = sdl3vk_init("Nakagawa GPU display selftest");
        s_test_surface_pairs = NULL;
        s_test_surface_pair_grow = 0;
        s_test_surface_pair_lag = 0;
        s_test_surface_usage_mask = 0;
        const int display = sdl3vk_display_unsupported();
        const int unsettled = sdl3vk_display_unsettled();
        const int status = cap_test_init_status();
        const int live = lifecycle_live_objects();
        if (inited || display != cases[c].unsupported || unsettled != cases[c].unsettled ||
            status != 1 || live != 0 || s_test_swap_creates != creates) {
            fprintf(stderr, "display: %s at init: init returned %d, display unsupported %d and "
                            "unsettled %d after the unwind, selftest status %d, %d object(s) "
                            "alive, %u swapchain creation(s) (want 0, %d, %d, 1, 0, 0)\n",
                    cases[c].what, inited, display, unsettled, status, live,
                    s_test_swap_creates - creates, cases[c].unsupported, cases[c].unsettled);
            ok = 0;
        }
        if (inited) sdl3vk_shutdown();
    }
    {
        const int inited = sdl3vk_init("Nakagawa GPU display selftest");
        const int display = sdl3vk_display_unsupported() || sdl3vk_display_unsettled();
        if (!inited || display) {
            fprintf(stderr, "display: the real surface after a refusal: init returned %d, display "
                            "unsupported or unsettled %d (want 1, 0)\n", inited, display);
            ok = 0;
        }
        if (inited) sdl3vk_shutdown();
    }

    /* The two display options asked for by their variables, on this host's own driver: an Enhanced run
     * gets an answer to each, whichever it is, and shows its window; any other run ignores both
     * (docs/ENHANCEMENT_CONTRACT.md 10.26, 10.27). */
    for (int ace = 0; ace < 2; ace++) {
        const int saved_ace = g_ace_on;
        g_ace_on = ace;
        cap_test_setenv("SR_HDR", "200");
        cap_test_setenv("SR_LOW_LATENCY", "on");
        const int inited = sdl3vk_init("Nakagawa GPU display selftest");
        const int hdr = (int)sdl3vk_hdr_state(), latency = (int)sdl3vk_latency_path();
        cap_test_setenv("SR_HDR", "");
        cap_test_setenv("SR_LOW_LATENCY", "");
        g_ace_on = saved_ace;
        if (inited) sdl3vk_shutdown();
        if (!inited || (hdr != SDL3VK_HDR_NONE) != ace || (latency != SDL3VK_LATENCY_NONE) != ace ||
            sdl3vk_hdr_state() != SDL3VK_HDR_NONE || sdl3vk_latency_path() != SDL3VK_LATENCY_NONE) {
            fprintf(stderr, "display: SR_HDR and SR_LOW_LATENCY with Enhanced %s: init %d, HDR state %d, "
                            "latency path %d (want 1, %s)\n", ace ? "on" : "off", inited, hdr, latency,
                    ace ? "an answer for each" : "0, 0");
            ok = 0;
        }
    }

    if (keep) vkDestroyInstance(keep, NULL);
    if (keep_video) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO);
        s_lifecycle_test_holds_video = 0;
    }
    if (sdl3vk_validation_error_count() != errors) {
        fprintf(stderr, "display: %d validation error(s)\n", sdl3vk_validation_error_count() - errors);
        ok = 0;
    }
    if (!ok) return 1;
    puts("gpu capture selftest: an unsupported or unsettled display is refused at init and named "
         "after the unwind OK");
    return 0;
}
#endif

static int selftest_readback_overlay_comp(uint32_t w, uint32_t h, uint32_t *out) {
    if (!wait_all_present_frames()) return 0;
    VkBuffer rbuf = VK_NULL_HANDLE;
    VkDeviceMemory rmem = VK_NULL_HANDLE;
    void *rmap = NULL;
    const VkDeviceSize rbytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    int got = 0;
    if (overlay_create_host_buf(rbytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &rbuf, &rmem, &rmap)) {
        VkCommandBufferBeginInfo bi = {
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        };
        VkBufferImageCopy bic = {0};
        bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        bic.imageSubresource.layerCount = 1;
        bic.imageExtent.width = w;
        bic.imageExtent.height = h;
        bic.imageExtent.depth = 1;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s_cmd;
        if (vkResetCommandBuffer(s_cmd, 0) == VK_SUCCESS &&
            vkBeginCommandBuffer(s_cmd, &bi) == VK_SUCCESS) {
            vkCmdCopyImageToBuffer(s_cmd, s_ovl_layer_comp_img,
                                   VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rbuf, 1, &bic);
            VkBufferMemoryBarrier bb = {
                .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
                .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                .buffer = rbuf, .offset = 0, .size = rbytes,
            };
            vkCmdPipelineBarrier(s_cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0, 0, NULL, 1, &bb, 0, NULL);
            if (vkEndCommandBuffer(s_cmd) == VK_SUCCESS &&
                vkResetFences(s_dev, 1, &s_fence) == VK_SUCCESS &&
                vkQueueSubmit(s_queue, 1, &si, s_fence) == VK_SUCCESS &&
                vkWaitForFences(s_dev, 1, &s_fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS) {
                memcpy(out, rmap, (size_t)rbytes);
                got = 1;
            }
        }
    }
    if (rmap) vkUnmapMemory(s_dev, rmem);
    if (rbuf) vkDestroyBuffer(s_dev, rbuf, NULL);
    if (rmem) vkFreeMemory(s_dev, rmem, NULL);
    return got;
}

static uint64_t s_resize_test_ns;
static uint64_t resize_test_clock(void) { return s_resize_test_ns; }

/* A picture shown (0) or the pause menu's size question (1): both take a size change. */
static int resize_test_step(const uint32_t *px, int query) {
    int w = 0, h = 0, rgba = 0;
    return query ? sdl3vk_overlay_extent(&w, &h, &rgba) : sdl3vk_present_rgba(px);
}

/* A surface that takes the window's new size only after SDL reported it, as on Android after a
 * move to a screen of another shape (#6222). s_surface_size_late gives this host Android's rule,
 * and s_swap_old_size_looks holds the surface at the old size. The clock is the test's own.
 *
 * MUTANT: end the looks with the rebuild for the event (s_resize_looking = 0) -- the swapchain
 *   keeps the old size, and "late surface" fails.
 * MUTANT: drop the time from sdl3vk_resize_look -- the looks go on after two seconds, and "never
 *   agrees" fails.
 * MUTANT: rebuild at every look -- "late surface" and "never agrees" count too many swapchains. */
static int resize_late_surface_selftest(const uint32_t *px) {
    enum { LATE = 3, MANY = 1000 };
    const uint64_t second = 1000000000ull;
    const VkExtent2D full = s_swap_ext;
    const int late_here = s_surface_size_late;
    int ok = 1;
    s_resize_clock_ns = resize_test_clock;
    s_resize_test_ns = 5u * second;
    s_surface_size_late = 1;
    s_swap_old_size = (VkExtent2D){ full.width / 2u, full.height };
    for (int query = 0; query < 2; query++) {
        const char *by = query ? "overlay query" : "present";
        /* Late surface: one rebuild for the event, at the old size. None while the surface keeps
         * that size. One when it has the new size, and then the looks are over. */
        uint64_t gen = sdl3vk_swapchain_generation();
        s_swap_old_size_looks = LATE;
        s_swapchain_resize_pending = 1;
        for (int i = 0; i <= LATE; i++) {
            const int shown = resize_test_step(px, query);
            const uint64_t made = sdl3vk_swapchain_generation() - gen;
            if (shown != 1 || made != 1u || s_swap_ext.width != full.width / 2u) {
                fprintf(stderr, "late surface, %s %d after the event: result=%d (want 1), %llu "
                                "swapchain(s) made (want 1), width %u (want the old %u)\n", by, i,
                        shown, (unsigned long long)made, s_swap_ext.width, full.width / 2u);
                ok = 0;
            }
            s_resize_test_ns += second / 60u;
        }
        for (int i = 0; i < 4; i++) {
            const int shown = resize_test_step(px, query);
            const uint64_t made = sdl3vk_swapchain_generation() - gen;
            if (shown != 1 || made != 2u || s_swap_ext.width != full.width ||
                s_swap_ext.height != full.height) {
                fprintf(stderr, "late surface, %s %d after it took its new size: result=%d (want "
                                "1), %llu swapchain(s) made (want 2), %ux%u (want %ux%u)\n", by, i,
                        shown, (unsigned long long)made, s_swap_ext.width, s_swap_ext.height,
                        full.width, full.height);
                ok = 0;
            }
        }
        if (s_resize_looking) {
            fprintf(stderr, "late surface, %s: the looks go on at the window's size\n", by);
            ok = 0;
        }

        /* A surface that never agrees: looked at until two seconds have passed and once after,
         * then no more, not even when it has the new size at last. */
        gen = sdl3vk_swapchain_generation();
        s_swap_old_size_looks = MANY;
        s_swapchain_resize_pending = 1;
        int shown = resize_test_step(px, query);
        for (int i = 0; i < 5; i++) {
            s_resize_test_ns += second * 2u / 5u - (i == 4);   /* the last is just inside the time */
            shown &= resize_test_step(px, query);
        }
        const int inside = MANY - s_swap_old_size_looks;
        s_resize_test_ns += 1u;
        for (int i = 0; i < 3; i++) shown &= resize_test_step(px, query);
        const int all_looks = MANY - s_swap_old_size_looks;
        s_swap_old_size_looks = 0;
        s_resize_test_ns += 60u * second;
        shown &= resize_test_step(px, query);
        const uint64_t made = sdl3vk_swapchain_generation() - gen;
        if (shown != 1 || inside != 5 || all_looks != 6 || made != 1u || s_resize_looking) {
            fprintf(stderr, "a surface that never agrees, %s: result=%d (want 1), %d look(s) in two "
                            "seconds (want 5), %d in all (want 6), %llu swapchain(s) made (want 1), "
                            "still looking=%d (want 0)\n", by, shown, inside, all_looks,
                    (unsigned long long)made, s_resize_looking);
            ok = 0;
        }

        /* The next picture comes long after the event: it still gets its look. */
        gen = sdl3vk_swapchain_generation();
        s_swap_old_size_looks = 1;
        s_swapchain_resize_pending = 1;
        shown = resize_test_step(px, query);
        s_swap_old_size_looks = 0;
        s_resize_test_ns += 60u * second;
        shown &= resize_test_step(px, query);
        if (shown != 1 || sdl3vk_swapchain_generation() - gen != 2u ||
            s_swap_ext.width != full.width || s_resize_looking) {
            fprintf(stderr, "the %s long after the event: result=%d (want 1), %llu swapchain(s) made "
                            "(want 2), width %u (want %u), still looking=%d (want 0)\n", by, shown,
                    (unsigned long long)(sdl3vk_swapchain_generation() - gen), s_swap_ext.width,
                    full.width, s_resize_looking);
            ok = 0;
        }

        /* An event at the size the swapchain has (a turn of the display): one rebuild. */
        gen = sdl3vk_swapchain_generation();
        s_swapchain_resize_pending = 1;
        for (int i = 0; i < 4; i++) shown &= resize_test_step(px, query);
        if (shown != 1 || sdl3vk_swapchain_generation() - gen != 1u || s_resize_looking) {
            fprintf(stderr, "an event at the same size, %s: result=%d (want 1), %llu swapchain(s) "
                            "made (want 1), still looking=%d (want 0)\n", by, shown,
                    (unsigned long long)(sdl3vk_swapchain_generation() - gen), s_resize_looking);
            ok = 0;
        }
    }
    /* A host whose surface is not late looks once, at the event, and never again. */
    s_surface_size_late = 0;
    s_swap_old_size_looks = MANY;
    s_swapchain_resize_pending = 1;
    for (int i = 0; i < 4; i++) (void)resize_test_step(px, 0);
    if (MANY - s_swap_old_size_looks != 1 || s_resize_looking) {
        fprintf(stderr, "a host whose surface is not late: %d look(s) (want 1), still looking=%d "
                        "(want 0)\n", MANY - s_swap_old_size_looks, s_resize_looking);
        ok = 0;
    }
    s_swap_old_size_looks = 0;
    s_resize_looking = 0;
    s_surface_size_late = late_here;
    s_resize_clock_ns = resize_clock_ns_default;
    if ((s_swap_ext.width != full.width || s_swap_ext.height != full.height) &&
        !create_swapchain()) ok = 0;
    sdl3vk_overlay_release();
    return ok;
}

/* A resized window whose surface has no size of its own (#5667), as on Wayland: the driver lets
 * the swapchain choose its size and never reports a resize. The offscreen video driver's surface
 * is such a one, so the cell needs no compositor; the hint overrides a driver the environment
 * names. SDL's own event asks for the new swapchain, and one that says what the swapchain has
 * already asks for none. Returns 1 when every check holds, or, with a line that says so, when
 * this host's Vulkan has no such surface.
 *
 * MUTANT: take SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED on Android only -- the swapchain keeps the
 *   first size, and this fails.
 * MUTANT: drop the size comparison in apply_pending_resize -- the repeated event makes a second
 *   swapchain, and this fails. */
static int sdl3vk_window_resize_selftest(void) {
    static const uint32_t px[PSP_W * PSP_H];
    int ok = 1;
    const char *driver = SDL_GetHint(SDL_HINT_VIDEO_DRIVER);
    char saved[64];
    (void)snprintf(saved, sizeof saved, "%s", driver ? driver : "");
    (void)SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "offscreen", SDL_HINT_OVERRIDE);
    const int up = sdl3vk_init("Nakagawa window resize selftest");
    const int found_device = s_init_found_device;
    (void)SDL_ResetHint(SDL_HINT_VIDEO_DRIVER);   /* back to the environment's, if it names one */
    if (saved[0]) (void)SDL_SetHint(SDL_HINT_VIDEO_DRIVER, saved);
    VkSurfaceCapabilitiesKHR caps = { 0 };
    if (!up && !found_device) {
        fprintf(stderr, "window_resize_selftest: SKIP (no Vulkan surface on the offscreen video "
                        "driver)\n");
        return 1;
    }
    if (!up) {
        fprintf(stderr, "window_resize_selftest: sdl3vk_init failed after it found a device\n");
        return 0;
    }
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pdev, s_surf, &caps) != VK_SUCCESS ||
        caps.currentExtent.width != UINT32_MAX) {
        fprintf(stderr, "window_resize_selftest: SKIP (this surface has a size of its own, %ux%u)\n",
                caps.currentExtent.width, caps.currentExtent.height);
        sdl3vk_shutdown();
        return 1;
    }
    static const struct { int w, h; } sizes[] = { { 1100, 500 }, { 640, 700 } };
    for (size_t i = 0; i < sizeof sizes / sizeof sizes[0]; i++) {
        int pw = 0, ph = 0;
        (void)sdl3vk_present_rgba(px);   /* events from before the resize are taken here */
        const uint64_t sc0 = sdl3vk_swapchain_generation();
        const bool sized = SDL_SetWindowSize(s_win, sizes[i].w, sizes[i].h);
        const int presented = sdl3vk_present_rgba(px);
        (void)SDL_GetWindowSizeInPixels(s_win, &pw, &ph);
        const uint64_t sc1 = sdl3vk_swapchain_generation();
        if (!sized || presented != 1 || sc1 != sc0 + 1u || pw != sizes[i].w || ph != sizes[i].h ||
            s_swap_ext.width != (uint32_t)pw || s_swap_ext.height != (uint32_t)ph) {
            fprintf(stderr, "window_resize_selftest: resized to %dx%d (the window has %dx%d): "
                            "present=%d (want 1), %llu new swapchain(s) (want 1), its size %ux%u\n",
                    sizes[i].w, sizes[i].h, pw, ph, presented, (unsigned long long)(sc1 - sc0),
                    s_swap_ext.width, s_swap_ext.height);
            ok = 0;
        }
        SDL_Event again;
        SDL_zero(again);
        again.window.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
        again.window.windowID = SDL_GetWindowID(s_win);
        again.window.data1 = pw;
        again.window.data2 = ph;
        if (!SDL_PushEvent(&again) || sdl3vk_present_rgba(px) != 1 ||
            sdl3vk_swapchain_generation() != sc1 || s_swapchain_resize_pending) {
            fprintf(stderr, "window_resize_selftest: an event with the swapchain's own size made "
                            "%llu new swapchain(s) (want 0), still pending=%d (want 0)\n",
                    (unsigned long long)(sdl3vk_swapchain_generation() - sc1),
                    s_swapchain_resize_pending);
            ok = 0;
        }
    }
    if (sdl3vk_validation_error_count() != 0) {
        fprintf(stderr, "window_resize_selftest: %d validation error(s)\n",
                sdl3vk_validation_error_count());
        ok = 0;
    }
    sdl3vk_shutdown();
    if (ok) printf("window_resize_selftest: OK\n");
    return ok;
}

#ifdef SR_WINDOW_SELFTEST
/* The window, after every draw (#6163). The ordinary file capture reads the game alone. */
static CapBuffer s_window_pixels;
static int s_window_copied;

static void window_record(VkCommandBuffer cmd, VkImage image) {
    if (!s_window_pixels.buf || !s_window_readable || s_hdr_on ||
        (uint64_t)s_swap_ext.width * s_swap_ext.height * 4 > s_window_pixels.alloc) return;
    barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    s_window_copied = cap_record(cmd, &s_window_pixels, image, s_swap_ext.width, s_swap_ext.height);
    barrier(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
}

static int window_pixels(int shown) {
    const int done = wait_all_present_frames();
    const int copied = s_window_copied;
    s_window_copied = 0;
    return shown == 1 && done && copied && cap_invalidate_readback(&s_window_pixels);
}

#ifdef NK_UI_WITH_SDL_TTF
#include "overlay_host.h"
#include "nk_ui_image.h"

/* Take the same keys as test_overlay_host.c. The first frame lays out a new page,
 * the second draws its focus. */
static int window_key(NkOverlayHost *host, SDL_Renderer *ren, NkOverlayModel *model, SDL_Keycode key) {
    if (key) {
        SDL_Event e;
        SDL_zero(e);   /* an initializer sets one member of a union: GCC 15 leaves the rest as it was */
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.key = key;
        e.key.down = true;
        nk_overlay_host_event(host, &e, 0);
        e.type = SDL_EVENT_KEY_UP;
        e.key.down = false;
        nk_overlay_host_event(host, &e, 0);
    }
    NkOverlayAction action;
    for (int i = 0; i < 2; i++)
        if (!nk_overlay_host_draw(host, ren, 1, 1, NULL, model, &action) ||
            !SDL_RenderPresent(ren)) return 0;
    return 1;
}

static int window_pages(const char *root, const uint8_t *game, int w, int h, int rgba) {
    uint8_t pixels[] = { 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255 };
    NkUiImage image = { 2, 2, pixels, nk_ui_image_new_serial() };
    NkOverlayVram vram = { .image = &image, .present = { true },
                            .sources = {{ NK_OVERLAY_VRAM_BASE, 512, 480, 272, 3 }} };
    NkOverlayProfile profile = { .row_count = NK_OVERLAY_PROFILE_ROWS,
                                 .bar_count = NK_OVERLAY_PROFILE_BARS };
    for (size_t i = 0; i < profile.row_count; i++)
        profile.rows[i] = (NkOverlayProfileRow){ "Hot block", "0x08804120  50.0% of block entries" };
    for (size_t i = 0; i < profile.bar_count; i++)
        profile.bars[i][NK_OVERLAY_PROFILE_CPU] = (float)(i + 1) / (float)profile.bar_count;
    NkOverlayModel model = { .developer = true, .profile = &profile, .vram = &vram };
    char why[256] = {0};
    NkOverlayHost *host = nk_overlay_host_create(root, why, sizeof why);
    SDL_Surface *menu = SDL_CreateSurface(w, h, rgba ? SDL_PIXELFORMAT_RGBA32 : SDL_PIXELFORMAT_BGRA32);
    SDL_Renderer *ren = menu ? SDL_CreateSoftwareRenderer(menu) : NULL;
    int ok = 0;
    if (!host || !ren) {
        fprintf(stderr, "window: cannot open the menu (%s)\n", host ? SDL_GetError() : why);
        goto out;
    }
    if (!cap_test_setenv("SR_REDUCE_MOTION", "on")) goto out;
    for (int page = 0; page < 2; page++) {
        nk_overlay_host_open(host, NK_OVERLAY_OPEN_USER, 0);
        if (!window_key(host, ren, &model, 0)) goto out;
        for (int i = 0; i < 3 + page; i++)
            if (!window_key(host, ren, &model, SDLK_DOWN)) goto out;
        if (!window_key(host, ren, &model, SDLK_RETURN) ||
            nk_overlay_host_screen(host) != (page ? NK_OVERLAY_SCREEN_PROFILE : NK_OVERLAY_SCREEN_VRAM) ||
            !window_pixels(overlay_test_layers(game, w * 4, menu->pixels, menu->pitch, w, h))) goto out;

        /* #5041: premultiplied menu over the frozen frame, in swapchain byte order.
         * Allow one level for blend rounding. Check the background and all four edges too. */
        const uint8_t *got = s_window_pixels.map;
        /* At 1x the centred cards are 920 and 760 pixels wide (overlay_dev.c),
         * with at least 16 pixels free on each side. Ignore the antialiased
         * fringe when locating the edges. Compare every pixel below. */
        int card = page ? 760 : 920;
        if (card > w - 32) card = w - 32;
        const uint8_t *middle = (const uint8_t *)menu->pixels + (h / 2) * menu->pitch;
        int left = w, right = 0;
        for (int x = 0; x < w; x++) {
            if (middle[4 * x + 3] < 128) continue;
            if (x < left) left = x;
            right = x + 1;
        }
        if (right - left != card || abs(left - (w - right)) > 1) {
            fprintf(stderr, "window: %s card spans %d..%d, want %d pixels centred\n",
                    page ? "Profile" : "VRAM", left, right, card);
            goto out;
        }
        for (int y = 0; y < h; y++) {
            const uint8_t *p = (const uint8_t *)menu->pixels + (size_t)y * menu->pitch;
            for (int x = 0; x < w; x++, p += 4) {
                size_t at = ((size_t)y * w + x) * 4;
                for (int c = 0; c < 4; c++) {
                    int want = p[c] + (game[at + c] * (255 - p[3]) + 127) / 255;
                    if (want > 255) want = 255;
                    if (abs(got[at + c] - want) > 1) {
                        fprintf(stderr, "window: %s at %d,%d channel %d got %u, want %d\n",
                                page ? "Profile" : "VRAM", x, y, c, got[at + c], want);
                        goto out;
                    }
                }
            }
        }
        nk_overlay_host_close(host);
    }
    ok = 1;
out:
    if (!ok) fprintf(stderr, "window: developer pages failed\n");
    nk_overlay_host_destroy(host);
    SDL_DestroyRenderer(ren);
    SDL_DestroySurface(menu);
    return ok;
}
#endif

static int window_selftest(const char *root, const uint32_t *px) {
    const int saved = s_hud_enabled, developer = s_developer;
    int w, h, rgba, ok = 0;
    uint8_t *game = NULL;
    if (sdl3vk_overlay_extent(&w, &h, &rgba) != 1 || w < PROFILE_HUD_W + 16 ||
        h < PROFILE_HUD_H + 16 || !cap_ensure(&s_window_pixels, w, h)) goto out;
    const size_t bytes = (size_t)w * h * 4;
    game = malloc(bytes);
    s_developer = 1;
    hud_set_mode(SDL3VK_HUD_OFF);
    if (!game || !window_pixels(sdl3vk_present_rgba(px))) goto out;
    memcpy(game, s_window_pixels.map, bytes);
    const int modes[] = { SDL3VK_HUD_PERF, SDL3VK_HUD_PROFILE, SDL3VK_HUD_OFF };
    for (int i = 0; i < 3; i++) {
        const int width = i == 0 ? HUD_W : PROFILE_HUD_W;
        const int height = i == 0 ? HUD_H : PROFILE_HUD_H;
        hud_set_mode(modes[i]);
        if (!window_pixels(sdl3vk_present_rgba(px)) || (i < 2 &&
            (!s_hud_surf || s_hud_surf->w != width || s_hud_surf->h != height))) goto out;
        const uint8_t *got = s_window_pixels.map;
        for (int y = 0; y < h; y++) {
            for (int x = 0; x < w; x++, got += 4) {
                const uint8_t *want = game + ((size_t)y * w + x) * 4;
                if (i < 2 && x >= 16 && x < 16 + width && y >= 16 && y < 16 + height)
                    want = (const uint8_t *)s_hud_surf->pixels + (y - 16) * s_hud_surf->pitch + (x - 16) * 4;
                if (memcmp(got, want, 4)) {
                    fprintf(stderr, "window: HUD mode %d differs at %d,%d\n", modes[i], x, y);
                    goto out;
                }
            }
        }
    }
#ifdef NK_UI_WITH_SDL_TTF
    if (!window_pages(root, game, w, h, rgba)) goto out;
    puts("gpu capture selftest: VRAM and Profile window pixels OK");
#else
    (void)root;
    fprintf(stderr, "window: SKIP developer pages (no SDL3_ttf headers)\n");
#endif
    /* A smaller canvas takes the linear blit. Each corner colour must reach the
     * outer quarter of both axes, up to the start of the filter's blend. */
    const uint32_t tiles[] = { 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff };
    if (!window_pixels(overlay_test_layers(tiles, 8, tiles, 8, 2, 2))) goto out;
    const uint32_t *scaled = s_window_pixels.map;
    for (int y = 0; y < h; y++) {
        if (y >= h / 4 && y < h - h / 4) continue;
        for (int x = 0; x < w; x++) {
            if (x >= w / 4 && x < w - w / 4) continue;
            if (scaled[(size_t)y * w + x] != tiles[2 * (y >= h / 2) + (x >= w / 2)]) {
                fprintf(stderr, "window: scaled corner differs at %d,%d\n", x, y);
                goto out;
            }
        }
    }
    ok = 1;
out:
    sdl3vk_overlay_release();
    free(game);
    cap_free_buffer(&s_window_pixels);
    s_developer = developer;
    hud_set_mode(saved);
    fprintf(stderr, "gpu capture selftest: composed window %s\n", ok ? "OK" : "failed");
    return ok;
}
#endif

#if defined(SR_WINDOW_SELFTEST) && defined(SR_VIDEOREC_SELFTEST)
/* ---- shrinking a picture (#2580) ---------------------------------------------------------
 * One linear blit reads 2x2 source pixels for each pixel it writes, so a picture shrunk by more
 * than 2 is halved first. Each case is one present of an image in a w x h window and a w x h
 * recording, both read back. What a case expects comes from the source alone (a mean worked out
 * here, or the one blit a smaller shrink always was), never from the presenter's halving. */
enum { SHRINK_W = 8 * PSP_W, SHRINK_H = 8 * PSP_H, SHRINK_NOISE = 4 };

/* Byte ch of the 3840x2176 source: vertical stripes, two white columns and two black, shifted by
 * `kind` columns; or, for SHRINK_NOISE, bytes with no pattern, where every skipped pixel shows. */
static unsigned shrink_texel(int kind, int x, int y, int ch) {
    if (kind != SHRINK_NOISE) return ((x + kind) & 3) < 2 ? 255u : 0u;
    uint32_t n = (uint32_t)(y * SHRINK_W + x) * 3u + (uint32_t)ch;
    n = (n ^ (n >> 15)) * 0x2c1b3c6du;
    n = (n ^ (n >> 12)) * 0x297a2d39u;
    return (n ^ (n >> 15)) & 0xffu;
}

static int shrink_upload(CapTestImage *t, int kind) {
    uint8_t *at = (uint8_t *)t->staging_map;
    for (int y = 0; y < t->h; y++)
        for (int x = 0; x < t->w; x++, at += 4) {
            for (int ch = 0; ch < 3; ch++) at[ch] = (uint8_t)shrink_texel(kind, x, y, ch);
            at[3] = 0xFF;
        }
    return cap_test_image_submit(t);
}

/* The two pictures of a case, BGRX and tightly packed; window 0 = the window cannot be read. */
typedef struct ShrinkPics {
    uint8_t *pic[2];
    int window, filter, blit_w;
} ShrinkPics;

static const char *const k_shrink_where[2] = { "window", "recording" };

/* Present src at w x h. The extent stands in for the one create_swapchain stored. */
static int shrink_present(const CapTestImage *src, int w, int h, ShrinkPics *out) {
    const VkExtent2D saved = s_swap_ext;
    const size_t bytes = (size_t)w * (size_t)h * 4u;
    int rgba = 0;
    (void)sdl3vk_swap_format_order((int)s_swap_fmt, &rgba, NULL);
    s_swap_ext.width = s_rec_w = (uint32_t)w;
    s_swap_ext.height = s_rec_h = (uint32_t)h;
    memset(&s_last_blit, 0, sizeof s_last_blit);
    const int shown = sdl3vk_present_image_ex((void *)src->img, src->w, src->h);
    int ok = shown == 1 && test_rec_read(out->pic[1], bytes, &out->filter);
    if (out->window && !window_pixels(shown)) ok = 0;
    s_swap_ext = saved;
    s_rec_pending = NULL;
    out->blit_w = s_last_blit.sw;
    if (!ok) {
        fprintf(stderr, "shrink: %dx%d at %dx%d was not shown and read back\n", src->w, src->h, w, h);
        return 0;
    }
    if (out->window) {
        memcpy(out->pic[0], s_window_pixels.map, bytes);
        for (size_t i = 0; rgba && i < bytes; i += 4u) {
            const uint8_t red = out->pic[0][i];
            out->pic[0][i] = out->pic[0][i + 2u];
            out->pic[0][i + 2u] = red;
        }
    }
    return 1;
}

static int shrink_named(const ShrinkPics *got, int sw, int w, int want) {
    if (got->filter == want) return 1;
    fprintf(stderr, "shrink: %d to %d wide was named %s, want %s\n", sw, w,
            sr_videorec_filter_name(got->filter), sr_videorec_filter_name(want));
    return 0;
}

/* The one blit from src that a shrink by 2 or less is, read back into ref (RGBA). */
static int shrink_one_blit(CapBuffer *ref, const CapTestImage *src, int w, int h, VkFilter filter) {
    CapTestImage dst;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!cap_test_image_create(&dst, w, h)) return 0;
    int ok = cap_ensure(ref, (uint32_t)w, (uint32_t)h) &&
             vkResetCommandBuffer(s_cmd, 0) == VK_SUCCESS &&
             vkBeginCommandBuffer(s_cmd, &bi) == VK_SUCCESS;
    if (ok) {
        VkImageBlit b = {0};
        b.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.srcSubresource.layerCount = 1;
        b.dstSubresource = b.srcSubresource;
        b.srcOffsets[1] = (VkOffset3D){ src->w, src->h, 1 };
        b.dstOffsets[1] = (VkOffset3D){ w, h, 1 };
        barrier(s_cmd, dst.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdBlitImage(s_cmd, src->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, filter);
        barrier(s_cmd, dst.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        ok = cap_record(s_cmd, ref, dst.img, w, h);
        ok = vkEndCommandBuffer(s_cmd) == VK_SUCCESS && ok;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.commandBufferCount = 1;
        si.pCommandBuffers = &s_cmd;
        ok = ok && vkQueueSubmit(s_queue, 1, &si, VK_NULL_HANDLE) == VK_SUCCESS &&
             vkQueueWaitIdle(s_queue) == VK_SUCCESS && cap_invalidate_readback(ref);
    }
    cap_test_image_destroy(&dst);
    return ok;
}

/* The stripes are as much white as black in every four columns, so shrunk by more than 2 they
 * are one grey, 128, wherever the four begin. */
static int shrink_stripes(CapTestImage *src, ShrinkPics *got) {
    static const struct { int w, h, x, pw; } at[] = {
        { 960, 544, 0, 960 },   /* 4x */
        { 900, 500, 9, 882 },   /* 4.35x: 882x500, with 9 black columns on each side */
    };
    int ok = 1;
    for (int phase = 0; phase < 4; phase++) {
        if (!shrink_upload(src, phase)) return 0;
        for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
            if (!shrink_present(src, at[i].w, at[i].h, got)) return 0;
            for (int p = !got->window; p < 2; p++) {
                size_t off = 0;
                int low = 255, high = 0;
                for (int y = 0; y < at[i].h; y++)
                    for (int x = at[i].x; x < at[i].x + at[i].pw; x++) {
                        const int v = got->pic[p][((size_t)y * (size_t)at[i].w + (size_t)x) * 4u];
                        off += v < 127 || v > 129;
                        if (v < low) low = v;
                        if (v > high) high = v;
                    }
                if (off) {
                    fprintf(stderr, "shrink: stripes at phase %d in a %dx%d %s: %zu pixels are not "
                                    "128 (from %d to %d)\n", phase, at[i].w, at[i].h,
                            k_shrink_where[p], off, low, high);
                    ok = 0;
                }
            }
            ok &= shrink_named(got, src->w, at[i].w, SR_VIDEOREC_FILTER_HALVED);
        }
    }
    return ok;
}

/* Shrunk by 4, 8 and 16, each pixel of the noise is the mean of its whole square of the source,
 * within one step for each of the two, three or four blits: lavapipe rounds every one up. */
static int shrink_means(CapTestImage *src, ShrinkPics *got) {
    int ok = 1;
    if (!shrink_upload(src, SHRINK_NOISE)) return 0;
    for (int n = 4, blits = 2; n <= 16; n *= 2, blits++) {
        const int w = SHRINK_W / n, h = SHRINK_H / n;
        size_t off[2] = { 0, 0 };
        if (!shrink_present(src, w, h, got)) return 0;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                for (int ch = 0; ch < 3; ch++) {
                    unsigned sum = 0;
                    for (int j = 0; j < n; j++)
                        for (int i = 0; i < n; i++)
                            sum += shrink_texel(SHRINK_NOISE, x * n + i, y * n + j, ch);
                    const int want = (int)((sum + (unsigned)(n * n) / 2u) / (unsigned)(n * n));
                    for (int p = !got->window; p < 2; p++) {
                        const size_t at = ((size_t)y * (size_t)w + (size_t)x) * 4u + 2u - (size_t)ch;
                        off[p] += abs(got->pic[p][at] - want) > blits;
                    }
                }
        for (int p = !got->window; p < 2; p++)
            if (off[p]) {
                fprintf(stderr, "shrink: noise by %d in the %s: %zu of %d bytes are not the mean of "
                                "the pixels they cover\n", n, k_shrink_where[p], off[p], w * h * 3);
                ok = 0;
            }
        ok &= shrink_named(got, src->w, w, SR_VIDEOREC_FILTER_HALVED);
    }
    return ok;
}

/* At 2 or less nothing is halved: the picture is, byte for byte, the one blit from the source. */
static int shrink_unchanged(ShrinkPics *got) {
    static const struct { int sw, sh, w, h, filter; } cases[] = {
        { 1920, 1088, 960, 544, SR_VIDEOREC_FILTER_LINEAR },   /* exactly 2x */
        { 1440, 816, 722, 409, SR_VIDEOREC_FILTER_LINEAR },    /* 1.99x */
        { 1440, 816, 960, 544, SR_VIDEOREC_FILTER_LINEAR },    /* 1.5x */
        { 960, 544, 960, 544, SR_VIDEOREC_FILTER_NONE },
        { PSP_W, PSP_H, 960, 544, SR_VIDEOREC_FILTER_NEAREST },
    };
    CapBuffer ref;
    int ok = 1;
    memset(&ref, 0, sizeof ref);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int w = cases[i].w, h = cases[i].h;
        CapTestImage src;
        memset(&src, 0, sizeof src);
        if (!cap_test_image_create(&src, cases[i].sw, cases[i].sh) || !cap_test_image_upload(&src) ||
            !shrink_present(&src, w, h, got) ||
            !shrink_one_blit(&ref, &src, w, h, cases[i].filter == SR_VIDEOREC_FILTER_LINEAR
                                                   ? VK_FILTER_LINEAR : VK_FILTER_NEAREST)) {
            fprintf(stderr, "shrink: the %dx%d case did not run\n", cases[i].sw, cases[i].sh);
            ok = 0;
        } else {
            for (int p = !got->window; p < 2; p++) {
                int fx = 0, fy = 0;
                const size_t bad = test_rec_diff(got->pic[p], w, 0, 0, (const uint8_t *)ref.map, w, h,
                                                 &fx, &fy);
                if (bad) {
                    fprintf(stderr, "shrink: %dx%d in a %dx%d %s: %zu pixels differ from one blit, "
                                    "first at %d,%d\n", src.w, src.h, w, h, k_shrink_where[p], bad,
                            fx, fy);
                    ok = 0;
                }
            }
            ok &= shrink_named(got, src.w, w, cases[i].filter);
        }
        (void)wait_all_present_frames();
        cap_test_image_destroy(&src);
    }
    cap_free_buffer(&ref);
    return ok;
}

/* A capture of a picture that is halved on its way to the window is the guest's whole frame. */
static int shrink_capture(ShrinkPics *got) {
    CapTestImage src;
    memset(&src, 0, sizeof src);
    const int ok = cap_test_image_create(&src, 4 * PSP_W, 4 * PSP_H) && cap_test_image_upload(&src) &&
                   sr_capture_arm("selftest_shrink.ppm") && shrink_present(&src, PSP_W, PSP_H, got) &&
                   sr_capture_result() == 1 &&
                   cap_test_verify_ppm("selftest_shrink.ppm", src.w, src.h);
    if (!ok) fprintf(stderr, "shrink: the capture of a shrunk picture is not the guest's frame\n");
    remove("selftest_shrink.ppm");
    (void)wait_all_present_frames();
    cap_test_image_destroy(&src);
    return ok && shrink_named(got, 4 * PSP_W, PSP_W, SR_VIDEOREC_FILTER_HALVED);
}

/* Without the first halving image the picture is one linear blit, as before, and is named so; the
 * image is tried again only with a new swapchain. Without the second, one halving is kept. */
static int shrink_no_image(const CapTestImage *src, ShrinkPics *got) {
    static const struct { int missing, w, h, blit_w, filter; } cases[] = {
        { 0, 960, 544, SHRINK_W, SR_VIDEOREC_FILTER_LINEAR },
        { 1, PSP_W, PSP_H, SHRINK_W / 2, SR_VIDEOREC_FILTER_HALVED },
    };
    int ok = 1;
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const int w = cases[i].w, h = cases[i].h;
        int reached = 0;
        if (!wait_all_present_frames()) return 0;
        rec_image_free(&s_halved[cases[i].missing]);
        s_scale_image_fault = 1;
        for (int k = 0; k < 2; k++) {
            if (!shrink_present(src, w, h, got)) ok = 0;
            if (k == 0) reached = s_scale_image_fault == 0;
            if (got->blit_w != cases[i].blit_w) ok = 0;
            ok &= shrink_named(got, src->w, w, cases[i].filter);
        }
        s_scale_image_fault = 0;
        const int again = create_swapchain() && shrink_present(src, w, h, got);
        if (!reached || !again || got->blit_w != 2 * w || got->filter != SR_VIDEOREC_FILTER_HALVED) {
            fprintf(stderr, "shrink: without halving image %d: fault reached %d; with a new swapchain "
                            "shown %d from %d columns (want %d)\n", cases[i].missing, reached, again,
                    got->blit_w, 2 * w);
            ok = 0;
        }
    }
    return ok;
}

static int shrink_selftest(void) {
    const char *dir = "selftest_videorec_shrink";
    const int scaling = s_scaling, hud = s_hud_enabled;
    const size_t bytes = 960u * 544u * 4u;
    int srgb = 0, ok = 0;
    ShrinkPics got = { { (uint8_t *)malloc(bytes), (uint8_t *)malloc(bytes) }, 0, -1, 0 };
    CapTestImage src;
    memset(&src, 0, sizeof src);
    (void)sdl3vk_swap_format_order((int)s_swap_fmt, NULL, &srgb);
    got.window = s_window_readable && !s_hdr_on && !srgb;
    if (!got.window) fprintf(stderr, "shrink: SKIP the window (its pixels cannot be read); recording only\n");
    s_scaling = SDL3VK_SCALING_SHARP;
    hud_set_mode(SDL3VK_HUD_OFF);
    if (!got.pic[0] || !got.pic[1] || s_swap_ext.width < 960u || s_swap_ext.height < 544u ||
        (got.window && !cap_ensure(&s_window_pixels, 960u, 544u)) ||
        !cap_test_image_create(&src, SHRINK_W, SHRINK_H) || !sr_videorec_test_start(dir, "raw")) {
        fprintf(stderr, "shrink: setup failed\n");
    } else {
        s_rec_state = -1;   /* rec_on() asks the recorder again */
        ok = shrink_stripes(&src, &got);
        ok &= shrink_means(&src, &got);
        ok &= shrink_unchanged(&got);
        ok &= shrink_capture(&got);
        ok &= shrink_no_image(&src, &got);
    }
    sr_videorec_test_reset();
    (void)wait_all_present_frames();
    s_rec_state = -1;
    s_rec_w = s_rec_h = 0;
    rec_image_free(&s_rec_target);
    rec_image_free(&s_rec_pre);
    cap_free_buffer(&s_window_pixels);
    cap_test_image_destroy(&src);
    test_rec_remove(dir);
    free(got.pic[0]);
    free(got.pic[1]);
    s_scaling = scaling;
    hud_set_mode(hud);
    fprintf(stderr, "gpu capture selftest: shrinking %s\n",
            ok ? "OK (stripes at 4 phases, means by 4, 8 and 16, one blit at 2 or less)" : "failed");
    return ok;
}
#endif

static int sdl3vk_capture_selftest_body(const char *root) {
    (void)root;
    int ok = 1;
    int surface_failed = 0;
    int display_failed = 0;   /* set only by the SR_VIDEOREC_SELFTEST build */

    /* ---- pure framebuffer-capture policy (fbcap_policy.h); no Vulkan needed --------- */
    if (sr_fbcap_owner(0, 0) != SR_FBCAP_NONE) {
        fprintf(stderr, "policy: nothing due must not own the slot\n"); ok = 0;
    }
    if (sr_fbcap_owner(1, 1) != SR_FBCAP_FBDUMP ||
        sr_fbcap_owner(1, 0) != SR_FBCAP_FBDUMP) {
        fprintf(stderr, "policy: SR_FBDUMP must outrank SR_FBSNAP\n"); ok = 0;
    }
    if (sr_fbcap_owner(0, 1) != SR_FBCAP_FBSNAP) {
        fprintf(stderr, "policy: SR_FBSNAP due must own the slot\n"); ok = 0;
    }
    {
        char p[128];
        if (!sr_fbcap_path(SR_FBCAP_FBSNAP, 12, p, sizeof p) ||
            strcmp(p, "build/snapshots/frame_0012.ppm") != 0) {
            fprintf(stderr, "policy: FBSNAP path wrong: '%s'\n", p); ok = 0;
        }
        if (!sr_fbcap_path(SR_FBCAP_FBDUMP, 0, p, sizeof p) ||
            strcmp(p, "present_source.ppm") != 0) {
            fprintf(stderr, "policy: FBDUMP path wrong: '%s'\n", p); ok = 0;
        }
        if (sr_fbcap_path(SR_FBCAP_NONE, 0, p, sizeof p) || p[0] != '\0') {
            fprintf(stderr, "policy: NONE owner must not produce a path\n"); ok = 0;
        }
    }
    if (sr_fbcap_exit_status(SR_FBCAP_NONE, 1) != 0 ||
        sr_fbcap_exit_status(SR_FBCAP_NONE, -1) != 0 ||
        sr_fbcap_exit_status(SR_FBCAP_FBDUMP, 1) != 0 ||
        sr_fbcap_exit_status(SR_FBCAP_FBDUMP, 0) != 1 ||
        sr_fbcap_exit_status(SR_FBCAP_FBDUMP, -1) != 1) {
        fprintf(stderr, "policy: exit-status table wrong\n"); ok = 0;
    }
    if (!ok) return 1;

    /* ---- readback memory type (#1296); no Vulkan needed ----------------------------- */
    /* An RTX 3080's types: 3 is visible+coherent but uncached, 4 adds HOST_CACHED. A capture
     * or probe buffer the CPU reads must take a cached type when one is allowed: the first
     * visible+coherent type made a full read of a 4x frame cost about a second. */
    {
        const uint32_t vis = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT;
        const uint32_t coh = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        const uint32_t cac = VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
        const uint32_t dev = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        const uint32_t rtx3080[6] = { 0u, dev, dev, vis | coh, vis | coh | cac, dev | vis | coh };
        const uint32_t cached_noncoherent[3] = { vis | coh, vis | cac, 0u };
        const uint32_t noncoherent_only[2] = { dev, vis };
        int nc = -1;
        if (cap_pick_mem_type(rtx3080, 6u, 0x3fu, &nc) != 4u || nc != 0) {
            fprintf(stderr, "readback memory: the cached+coherent type must win\n"); ok = 0;
        }
        if (cap_pick_mem_type(rtx3080, 6u, 0x2fu, &nc) != 3u || nc != 0) {
            fprintf(stderr, "readback memory: without a cached type, the first visible+coherent\n");
            ok = 0;
        }
        if (cap_pick_mem_type(cached_noncoherent, 3u, 0x7u, &nc) != 1u || nc != 1) {
            fprintf(stderr, "readback memory: a cached non-coherent type beats an uncached "
                            "coherent one, and must be invalidated\n");
            ok = 0;
        }
        if (cap_pick_mem_type(noncoherent_only, 2u, 0x3u, &nc) != 1u || nc != 1) {
            fprintf(stderr, "readback memory: the last resort is any host-visible type\n"); ok = 0;
        }
        if (cap_pick_mem_type(rtx3080, 6u, 0x07u, &nc) != UINT32_MAX) {
            fprintf(stderr, "readback memory: no host-visible type allowed must be refused\n");
            ok = 0;
        }
    }
    if (!ok) return 1;

    /* ---- physical-device preference (#3187); no Vulkan needed ----------------------- */
    /* sdl3vk_init picks among presentable devices with pick_device_index: discrete, then
     * integrated, then virtual, then other, then CPU (llvmpipe, lavapipe, SwiftShader), the
     * earliest of equal rank. A loader that lists a software device first must not win. */
    {
        const VkPhysicalDeviceType cpu = VK_PHYSICAL_DEVICE_TYPE_CPU;
        const VkPhysicalDeviceType dgpu = VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;
        const VkPhysicalDeviceType igpu = VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
        const VkPhysicalDeviceType vgpu = VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU;
        const VkPhysicalDeviceType other = VK_PHYSICAL_DEVICE_TYPE_OTHER;
        const VkPhysicalDeviceType cpu_then_dgpu[2] = { cpu, dgpu };
        const VkPhysicalDeviceType cpu_only[1] = { cpu };
        const VkPhysicalDeviceType two_igpu_cpu[3] = { cpu, igpu, igpu };
        const VkPhysicalDeviceType two_cpu[2] = { cpu, cpu };
        const VkPhysicalDeviceType ladder[5] = { cpu, other, vgpu, igpu, dgpu };
        const VkPhysicalDeviceType igpu_then_dgpu[2] = { igpu, dgpu };
        if (pick_device_index(cpu_then_dgpu, 2u) != 1) {
            fprintf(stderr, "device pick: a discrete GPU listed after a CPU device must win\n");
            ok = 0;
        }
        if (pick_device_index(cpu_only, 1u) != 0) {
            fprintf(stderr, "device pick: a CPU device alone must still be taken\n"); ok = 0;
        }
        if (pick_device_index(two_igpu_cpu, 3u) != 1 || pick_device_index(two_cpu, 2u) != 0) {
            fprintf(stderr, "device pick: equal-rank devices must keep enumeration order\n");
            ok = 0;
        }
        if (pick_device_index(ladder, 5u) != 4 || pick_device_index(ladder, 4u) != 3 ||
            pick_device_index(ladder, 3u) != 2 || pick_device_index(ladder, 2u) != 1) {
            fprintf(stderr, "device pick: rank must be discrete > integrated > virtual > other > "
                            "CPU\n");
            ok = 0;
        }
        if (pick_device_index(igpu_then_dgpu, 2u) != 1) {
            fprintf(stderr, "device pick: a discrete GPU must beat an integrated one\n"); ok = 0;
        }
        if (pick_device_index(cpu_only, 0u) != -1) {
            fprintf(stderr, "device pick: no candidate must pick none\n"); ok = 0;
        }
        /* States set while recording (#4076): unasked, by driver and not by vendor; asked for, on every driver. */
        static const struct { uint32_t driver; int most; } k_dyn[] = {
            { VK_DRIVER_ID_NVIDIA_PROPRIETARY, 2 }, { VK_DRIVER_ID_MESA_LLVMPIPE, 2 }, { VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS, 1 },
            { VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA, 0 }, { VK_DRIVER_ID_MESA_NVK, 0 }, { VK_DRIVER_ID_AMD_PROPRIETARY, 0 },
            { VK_DRIVER_ID_MESA_RADV, 0 }, { VK_DRIVER_ID_QUALCOMM_PROPRIETARY, 0 }, { 0u /* not named */, 0 },
        };
        for (size_t i = 0; i < sizeof k_dyn / sizeof k_dyn[0]; i++) {
            const uint32_t d = k_dyn[i].driver;
            if (dynamic_state_most(NULL, d) == k_dyn[i].most && dynamic_state_most("1", d) == 2 &&
                dynamic_state_most("depth", d) == 1 && dynamic_state_most("0", d) == 0) continue;
            fprintf(stderr, "dynamic state: driver %u gets %d (want %d), with 1, depth and 0 asked for %d, %d and %d\n", (unsigned)d,
                    dynamic_state_most(NULL, d), k_dyn[i].most, dynamic_state_most("1", d), dynamic_state_most("depth", d),
                    dynamic_state_most("0", d));
            ok = 0;
        }
    }
    if (!ok) return 1;

    /* ---- cap_test_verify_ppm closes a file it refuses, so the removal that follows works
     * (on Windows an open file cannot be removed) ------------------------------------- */
    {
        const char *bad = "selftest_bad_header.ppm";
        FILE *bf = fopen(bad, "wb");
        int wrote = bf && fputs("P6\n1 1\n255\n", bf) >= 0 && fwrite("abc", 1, 3, bf) == 3;
        if (bf) wrote &= fclose(bf) == 0;
        const int verified = wrote && cap_test_verify_ppm(bad, 2, 1);
        const int removed = remove(bad) == 0;
        if (!wrote || verified || !removed) {
            fprintf(stderr, "verify: a header-mismatch file was %s, verified %d (want 0), removed "
                            "%d (want 1)\n", wrote ? "written" : "not written", verified, removed);
            ok = 0;
        }
    }
    if (!ok) return 1;

    /* Every profile cell starts from the default bindings: no developer's profile reaches it. */
    profile_test_use_defaults();
    sdl3vk_reset_input_profile();

    /* ---- the game window's mode (#4001); no Vulkan needed --------------------------- */
    if (!sdl3vk_window_mode_selftest()) {
        fprintf(stderr, "gpu capture selftest: window mode selftest failed\n");
        return 1;
    }

    /* ---- the display cutout (#4038); no Vulkan needed ------------------------------- */
    if (!sdl3vk_cutout_selftest()) {
        fprintf(stderr, "gpu capture selftest: cutout selftest failed\n");
        return 1;
    }

    /* ---- input profile mapping selftest (#357); no Vulkan needed ------------------- */
    if (!sdl3vk_input_profile_selftest()) {
        fprintf(stderr, "gpu capture selftest: input profile selftest failed\n");
        return 1;
    }

    /* ---- pause input claim and release mask (#1159); no Vulkan needed -------------- */
    if (!sdl3vk_pause_input_selftest()) {
        fprintf(stderr, "gpu capture selftest: pause input selftest failed\n");
        return 1;
    }

    /* ---- the swapchain image's fence bookkeeping (#4303); no Vulkan needed --------- */
    if (!sdl3vk_image_fence_selftest()) {
        fprintf(stderr, "gpu capture selftest: image fence selftest failed\n");
        return 1;
    }

    /* ---- when each picture reached the screen (#5856); no Vulkan needed ------------- */
    if (!sdl3vk_shown_selftest()) {
        fprintf(stderr, "gpu capture selftest: shown pictures selftest failed\n");
        return 1;
    }

    /* ---- mouse aiming (#1791); no Vulkan needed ------------------------------------ */
    if (!sdl3vk_mouse_aim_selftest()) {
        fprintf(stderr, "gpu capture selftest: mouse aim selftest failed\n");
        return 1;
    }

    /* ---- the second stick's buttons (#1791); no Vulkan needed ----------------------- */
    if (!sdl3vk_second_stick_selftest()) {
        fprintf(stderr, "gpu capture selftest: second stick selftest failed\n");
        return 1;
    }

    /* ---- mouse buttons (#1791); no Vulkan needed ----------------------------------- */
    if (!sdl3vk_mouse_buttons_selftest()) {
        fprintf(stderr, "gpu capture selftest: mouse buttons selftest failed\n");
        return 1;
    }

    /* ---- the on-screen keyboard's keys; no Vulkan needed ----------------------------- */
    if (!sdl3vk_text_keys_selftest()) {
        fprintf(stderr, "gpu capture selftest: text keys selftest failed\n");
        return 1;
    }

    /* ---- input across a held window pump (#4335); no Vulkan needed --------------- */
    if (!sdl3vk_held_pump_input_selftest()) {
        fprintf(stderr, "gpu capture selftest: held pump input selftest failed\n");
        return 1;
    }

    /* ---- the registered watch and SDL's live-resize expose (#4335); no Vulkan needed ---- */
    if (!sdl3vk_held_pump_watch_selftest()) {
        fprintf(stderr, "gpu capture selftest: held pump watch selftest failed\n");
        return 1;
    }
    /* ---- the app left and came back, through the watch (#5929); no Vulkan needed ---- */
    if (!sdl3vk_app_edges_selftest()) {
        fprintf(stderr, "gpu capture selftest: app edges selftest failed\n");
        return 1;
    }
    /* ---- touch controls (#3444 stage 5); no Vulkan needed -------------------------- */
    if (!sdl3vk_touch_controls_selftest()) {
        fprintf(stderr, "gpu capture selftest: touch controls selftest failed\n");
        return 1;
    }

    /* ---- the display may sleep unless the game is played (#3750); no Vulkan needed ---- */
    if (!sdl3vk_display_awake_selftest()) {
        fprintf(stderr, "gpu capture selftest: display awake selftest failed\n");
        return 1;
    }

    /* ---- validation-layer requirement ---------------------------------------------- */
    {
        /* Every installed layer is read, however many there are; a layer installed between the
         * count and the list makes it VK_INCOMPLETE, and the entries written are still searched. */
        uint32_t n = 0;
        VkLayerProperties *lp = NULL;
        int have = 0;
        if (vkEnumerateInstanceLayerProperties(&n, NULL) == VK_SUCCESS && n > 0 &&
            (lp = (VkLayerProperties *)calloc(n, sizeof *lp)) != NULL) {
            const VkResult lr = vkEnumerateInstanceLayerProperties(&n, lp);
            if (lr == VK_SUCCESS || lr == VK_INCOMPLETE)
                for (uint32_t i = 0; i < n; i++)
                    if (strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation") == 0) have = 1;
            free(lp);
        }
        if (!have) {
            fprintf(stderr, "gpu capture selftest: SKIP (VK_LAYER_KHRONOS_validation "
                            "not installed)\n");
            return 77;
        }
    }
    /* With the layer's synchronization validation: a blit that reads an image before the one that
     * wrote it is done can still show the right picture, and no case below would tell (#2580). */
    if (!cap_test_setenv("SR_VULKAN_VALIDATION", "1") ||
        !cap_test_setenv("VK_KHRONOS_VALIDATION_VALIDATE_SYNC", "true")) {
        fprintf(stderr, "gpu capture selftest: cannot turn the validation layer on\n");
        return 1;
    }
    const char *terminal_fault = getenv("SR_GPU_CAPTURE_TERMINAL_CASE");
    if (!terminal_fault || !terminal_fault[0]) {
        int lifecycle = sdl3vk_lifecycle_selftest();
        if (lifecycle != 0) return lifecycle;
        const int restart = sdl3vk_restart_selftest();
        if (restart != 0) return restart;
        /* A failure here fails the run, once the capture cases below have run too. */
        int surface = sdl3vk_surface_selftest();
        if (surface == 77) return surface;
        surface_failed = surface != 0;
        if (!sdl3vk_window_resize_selftest()) surface_failed = 1;
#ifdef SR_VIDEOREC_SELFTEST
        const int display = sdl3vk_unsupported_display_selftest();
        if (display == 77) return display;
        display_failed = display != 0;
#endif
    }
    if (!sdl3vk_init("Nakagawa GPU capture selftest")) return cap_test_init_failed();
    /* Every "no validation error" check below means something only if the layer is on. */
    if (!s_validation_on) {
        fprintf(stderr, "gpu capture selftest: SR_VULKAN_VALIDATION=1 did not reach sdl3vk_init; "
                        "the validation layer is off\n");
        sdl3vk_shutdown();
        return 1;
    }

    /* ---- touch controls (#3444 stage 5, #4211): the layout takes the window's pixels, and
     * the pad's area (its safe area) lies inside them; its size on the glass comes from the
     * window's display scale (#5859) ------------------------------------------------------ */
    {
        int w = 0, h = 0;
        float ww = 0.0f, wh = 0.0f;
        NkTouchArea area;
        const int sized = SDL_GetWindowSizeInPixels(s_win, &w, &h) && w > 0 && h > 0;
        touch_window_area(&ww, &wh, &area);
        if (!sized || ww != (float)w || wh != (float)h || area.w <= 0.0f || area.h <= 0.0f ||
            area.x < 0.0f || area.y < 0.0f || area.x + area.w > ww || area.y + area.h > wh ||
            !(area.per_mm > 0.0f) || area.per_mm != nk_touch_per_mm(SDL_GetWindowDisplayScale(s_win))) {
            fprintf(stderr, "touch: the layout's window %.0fx%.0f (area %.1f,%.1f %.1fx%.1f) is "
                            "not the %dx%d window's, or its size on the glass is not known\n", (double)ww, (double)wh, (double)area.x,
                    (double)area.y, (double)area.w, (double)area.h, w, h);
            ok = 0;
        }
    }

    /* ---- pause overlay on a smaller canvas (#4621) ------------------------------------
     * An image composed at two thirds of the window is uploaded at that size, not the
     * window's, and shown scaled up by a linear blit the validation layer accepts; the same
     * image is shown again without an upload; one larger than the extent asks to be composed
     * again; one at the extent's size is still copied as it is. The blit the present records
     * for the smaller image covers the whole swapchain image from the whole image, the right
     * way up, filtered linearly (round 2: a blit to the image's own size, which left the
     * picture in the upper-left part of the screen, passed every check above). */
    {
        int ow = 0, oh = 0, orgba = 0, have = 0;
        int scaled = -9, again = -9, stale = -9, full = -9;
        uint32_t up_w = 0, up_h = 0, full_w = 0, full_h = 0;
        VkImageBlit shown_blit;
        VkFilter shown_filter = VK_FILTER_NEAREST;
        memset(&shown_blit, 0, sizeof(shown_blit));
        const int verr0 = sdl3vk_validation_error_count();
        int cw = 0, ch = 0;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 && ow >= 3 && oh >= 3) {
            uint32_t *opx = (uint32_t *)malloc((size_t)(ow + 1) * (size_t)oh * 4u);
            cw = ow * 2 / 3;
            ch = oh * 2 / 3;
            if (opx) {
                have = 1;
                for (size_t i = 0; i < (size_t)(ow + 1) * (size_t)oh; i++) opx[i] = 0xFF4080C0u;
                scaled = overlay_test_scaled(opx, cw * 4, cw, ch);
                /* Vulkan WSI (#5042): a timeout acquired nothing. The last upload survives. */
                s_acquire_fn = overlay_test_busy;
                s_pstep_fault_result = VK_TIMEOUT;
                if (sdl3vk_present_overlay_scaled(NULL, 0, 0, 0) != SDL3VK_OVERLAY_BUSY) {
                    fprintf(stderr, "overlay canvas: acquire timeout was not retried\n");
                    ok = 0;
                }
                s_acquire_fn = NULL;
                up_w = s_ovl_w;
                up_h = s_ovl_h;
                shown_filter = overlay_scale_blit(&shown_blit);
                again = overlay_test_scaled(NULL, 0, 0, 0);
                stale = overlay_test_scaled(opx, (ow + 1) * 4, ow + 1, oh);
                full = overlay_test_scaled(opx, ow * 4, ow, oh);
                full_w = s_ovl_w;
                full_h = s_ovl_h;
            }
            free(opx);
            sdl3vk_overlay_release();
        }
        const int verrors = sdl3vk_validation_error_count() - verr0;
        if (!have || scaled != 1 || up_w != (uint32_t)cw || up_h != (uint32_t)ch || again != 1 ||
            stale != 2 || full != 1 || full_w != (uint32_t)ow || full_h != (uint32_t)oh ||
            verrors != 0) {
            fprintf(stderr, "overlay canvas: a %dx%d window: image %dx%d shown=%d (want 1), "
                            "uploaded %ux%u (want %dx%d), shown again=%d (want 1), larger than "
                            "the extent=%d (want 2), full size shown=%d (want 1) uploaded %ux%u, "
                            "%d validation error(s)\n", ow, oh, cw, ch, scaled, up_w, up_h, cw,
                    ch, again, stale, full, full_w, full_h, verrors);
            ok = 0;
        }
        if (have && (shown_filter != VK_FILTER_LINEAR ||
                     shown_blit.srcOffsets[0].x != 0 || shown_blit.srcOffsets[0].y != 0 ||
                     shown_blit.srcOffsets[0].z != 0 || shown_blit.srcOffsets[1].x != cw ||
                     shown_blit.srcOffsets[1].y != ch || shown_blit.srcOffsets[1].z != 1 ||
                     shown_blit.dstOffsets[0].x != 0 || shown_blit.dstOffsets[0].y != 0 ||
                     shown_blit.dstOffsets[0].z != 0 || shown_blit.dstOffsets[1].x != ow ||
                     shown_blit.dstOffsets[1].y != oh || shown_blit.dstOffsets[1].z != 1)) {
            fprintf(stderr, "overlay canvas: a %dx%d image is blitted from %d,%d-%d,%d to "
                            "%d,%d-%d,%d with filter %d (want 0,0-%d,%d to 0,0-%d,%d, linear)\n",
                    cw, ch, shown_blit.srcOffsets[0].x, shown_blit.srcOffsets[0].y,
                    shown_blit.srcOffsets[1].x, shown_blit.srcOffsets[1].y,
                    shown_blit.dstOffsets[0].x, shown_blit.dstOffsets[0].y,
                    shown_blit.dstOffsets[1].x, shown_blit.dstOffsets[1].y, (int)shown_filter, cw,
                    ch, ow, oh);
            ok = 0;
        }
    }

    /* ---- layered pause overlay composite (#5041) --------------------------------------
     * Base (opaque) and menu (transparent premultiplied-alpha) layers uploaded separately,
     * composited on the GPU at canvas size (menu + base*(1 - menu.a)), scaled up linearly
     * when smaller than the swapchain, re-presented with both NULL without uploading,
     * updated with menu-only (base NULL, preserving base), and checked by GPU readback. */
    {
        int ow = 0, oh = 0, orgba = 0, have = 0;
        int both_r = -9, again_r = -9, menu_only_r = -9, base2_r = -9, stale_r = -9, full_r = -9;
        uint32_t up_w = 0, up_h = 0, full_w = 0, full_h = 0;
        VkImageBlit shown_blit;
        VkFilter shown_filter = VK_FILTER_NEAREST;
        memset(&shown_blit, 0, sizeof(shown_blit));
        const int verr0 = sdl3vk_validation_error_count();
        int cw = 0, ch = 0;
        int rb_ok = 0, rb2_ok = 0, rb3_ok = 0;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 && ow >= 6 && oh >= 6) {
            cw = ow * 2 / 3;
            ch = oh * 2 / 3;
            const size_t n = (size_t)(ow + 1) * (size_t)oh;
            uint32_t *base_px = (uint32_t *)malloc(n * 4u);
            uint32_t *menu_px = (uint32_t *)malloc(n * 4u);
            uint32_t *rb_px = (uint32_t *)malloc((size_t)cw * (size_t)ch * 4u);
            if (base_px && menu_px && rb_px) {
                have = 1;
                /* Pixel bytes (c0, c1, c2, a) in memory: same per-byte blend for RGBA and BGRA. */
                const uint8_t base_c[4] = { 0x30, 0x60, 0x90, 0xFF };
                const uint8_t opq_c[4]  = { 0xC8, 0x78, 0x28, 0xFF };
                const uint8_t semi_c[4] = { 0x50, 0x28, 0x14, 0x80 }; /* premultiplied, a=128 */
                const uint8_t opq2_c[4] = { 0x20, 0xE0, 0x40, 0xFF };
                const uint8_t base2_c[4] = { 0x70, 0x10, 0xA0, 0xFF };
                uint32_t base_word = 0, opq_word = 0, semi_word = 0, opq2_word = 0, base2_word = 0;
                memcpy(&base_word, base_c, 4);
                memcpy(&opq_word, opq_c, 4);
                memcpy(&semi_word, semi_c, 4);
                memcpy(&opq2_word, opq2_c, 4);
                memcpy(&base2_word, base2_c, 4);
                for (size_t i = 0; i < n; i++) {
                    base_px[i] = base_word;
                    menu_px[i] = 0u;
                }
                /* Place opaque pixel at (1, 1) and semi-transparent pixel at (2, 1); (0, 0) stays transparent. */
                menu_px[(size_t)1 * (size_t)cw + 1u] = opq_word;
                menu_px[(size_t)1 * (size_t)cw + 2u] = semi_word;

                both_r = overlay_test_layers(base_px, cw * 4, menu_px, cw * 4, cw, ch);
                up_w = s_ovl_layer_w;
                up_h = s_ovl_layer_h;
                shown_filter = overlay_scale_blit_for(s_ovl_layer_w, s_ovl_layer_h, &shown_blit);

                /* Read back the composite image after waiting present frames. */
                if (both_r == 1 && selftest_readback_overlay_comp((uint32_t)cw, (uint32_t)ch, rb_px)) {
                    const uint32_t p_bg = rb_px[0];
                    const uint32_t p_opq = rb_px[(size_t)1 * (size_t)cw + 1u];
                    const uint32_t p_semi = rb_px[(size_t)1 * (size_t)cw + 2u];
                    uint8_t got[4];
                    memcpy(got, &p_semi, 4);
                    int semi_ok = 1;
                    for (int c = 0; c < 4; c++) {
                        int exp = (int)semi_c[c] +
                                  ((int)base_c[c] * (255 - (int)semi_c[3]) + 127) / 255;
                        if (exp > 255) exp = 255;
                        int diff = (int)got[c] - exp;
                        if (diff < -1 || diff > 1) semi_ok = 0;
                    }
                    rb_ok = (p_bg == base_word && p_opq == opq_word && semi_ok);
                    if (!rb_ok) {
                        fprintf(stderr, "overlay layers: readback mismatch bg=0x%08x (want 0x%08x) "
                                        "opq=0x%08x (want 0x%08x) semi=0x%08x\n",
                                p_bg, base_word, p_opq, opq_word, p_semi);
                    }
                }

                s_acquire_fn = overlay_test_busy;
                s_pstep_fault_result = VK_NOT_READY;
                if (sdl3vk_present_overlay_layers(NULL, 0, NULL, 0, 0, 0) != SDL3VK_OVERLAY_BUSY) {
                    fprintf(stderr, "overlay layers: a held image was not retried\n");
                    ok = 0;
                }
                s_acquire_fn = NULL;
                /* Repeat with both NULL (no upload), then menu-only update (base NULL). */
                again_r = overlay_test_layers(NULL, 0, NULL, 0, 0, 0);
                s_fence_status_fn = lifecycle_fence_pending;
                int busy = sdl3vk_present_overlay_layers(NULL, 0, menu_px, cw * 4, cw, ch);
                s_fence_status_fn = NULL;
                if (busy != SDL3VK_OVERLAY_BUSY || s_renderer_terminal) {
                    fprintf(stderr, "overlay layers: a pending frame was not retried\n");
                    ok = 0;
                }
                menu_px[(size_t)1 * (size_t)cw + 1u] = opq2_word;
                menu_only_r = overlay_test_layers(NULL, 0, menu_px, cw * 4, cw, ch);
                if (menu_only_r == 1 &&
                    selftest_readback_overlay_comp((uint32_t)cw, (uint32_t)ch, rb_px)) {
                    rb2_ok = (rb_px[0] == base_word &&
                              rb_px[(size_t)1 * (size_t)cw + 1u] == opq2_word);
                    if (!rb2_ok) {
                        fprintf(stderr, "overlay layers: menu-only readback mismatch "
                                        "bg=0x%08x (want 0x%08x) opq2=0x%08x (want 0x%08x)\n",
                                rb_px[0], base_word, rb_px[(size_t)1 * (size_t)cw + 1u], opq2_word);
                    }
                }

                /* A second base at the same canvas size (the Scaling row recomposes the frozen
                 * frame): it must replace the first, and the menu layer must stay as it was. */
                for (size_t i = 0; i < (size_t)cw * (size_t)ch; i++) base_px[i] = base2_word;
                base2_r = overlay_test_layers(base_px, cw * 4, NULL, 0, cw, ch);
                if (base2_r == 1 &&
                    selftest_readback_overlay_comp((uint32_t)cw, (uint32_t)ch, rb_px)) {
                    rb3_ok = (rb_px[0] == base2_word &&
                              rb_px[(size_t)1 * (size_t)cw + 1u] == opq2_word);
                    if (!rb3_ok) {
                        fprintf(stderr, "overlay layers: new-base readback mismatch "
                                        "bg=0x%08x (want 0x%08x) opq2=0x%08x (want 0x%08x)\n",
                                rb_px[0], base2_word, rb_px[(size_t)1 * (size_t)cw + 1u], opq2_word);
                    }
                }
                for (size_t i = 0; i < n; i++) base_px[i] = base_word;

                stale_r = overlay_test_layers(base_px, (ow + 1) * 4, menu_px, (ow + 1) * 4,
                                                        ow + 1, oh);
                full_r = overlay_test_layers(base_px, ow * 4, menu_px, ow * 4, ow, oh);
                full_w = s_ovl_layer_w;
                full_h = s_ovl_layer_h;
            }
            free(base_px);
            free(menu_px);
            free(rb_px);
            sdl3vk_overlay_release();
        }
        const int verrors = sdl3vk_validation_error_count() - verr0;
        if (!have || both_r != 1 || up_w != (uint32_t)cw || up_h != (uint32_t)ch || !rb_ok ||
            again_r != 1 || menu_only_r != 1 || !rb2_ok || base2_r != 1 || !rb3_ok || stale_r != 2 || full_r != 1 ||
            full_w != (uint32_t)ow || full_h != (uint32_t)oh || verrors != 0) {
            fprintf(stderr, "overlay layers: a %dx%d window: %dx%d both=%d (want 1), uploaded %ux%u, "
                            "readback=%d, repeat=%d (want 1), menu_only=%d (want 1) readback2=%d, "
                            "new_base=%d (want 1) readback3=%d, larger=%d (want 2), full=%d (want 1) uploaded %ux%u, %d validation error(s)\n",
                    ow, oh, cw, ch, both_r, up_w, up_h, rb_ok, again_r, menu_only_r, rb2_ok,
                    base2_r, rb3_ok, stale_r, full_r, full_w, full_h, verrors);
            ok = 0;
        }
        if (have && (shown_filter != VK_FILTER_LINEAR ||
                     shown_blit.srcOffsets[0].x != 0 || shown_blit.srcOffsets[0].y != 0 ||
                     shown_blit.srcOffsets[0].z != 0 || shown_blit.srcOffsets[1].x != cw ||
                     shown_blit.srcOffsets[1].y != ch || shown_blit.srcOffsets[1].z != 1 ||
                     shown_blit.dstOffsets[0].x != 0 || shown_blit.dstOffsets[0].y != 0 ||
                     shown_blit.dstOffsets[0].z != 0 || shown_blit.dstOffsets[1].x != ow ||
                     shown_blit.dstOffsets[1].y != oh || shown_blit.dstOffsets[1].z != 1)) {
            fprintf(stderr, "overlay layers: a %dx%d composite is blitted from %d,%d-%d,%d to "
                            "%d,%d-%d,%d with filter %d (want 0,0-%d,%d to 0,0-%d,%d, linear)\n",
                    cw, ch, shown_blit.srcOffsets[0].x, shown_blit.srcOffsets[0].y,
                    shown_blit.srcOffsets[1].x, shown_blit.srcOffsets[1].y,
                    shown_blit.dstOffsets[0].x, shown_blit.dstOffsets[0].y,
                    shown_blit.dstOffsets[1].x, shown_blit.dstOffsets[1].y, (int)shown_filter, cw,
                    ch, ow, oh);
            ok = 0;
        }
    }

    /* ---- the pause without its layers, and in a window with no pixels (#5925) -----------
     * Layers that cannot be made fail their present and nothing else: the same picture as one
     * image is shown next. A Vulkan 1.0 device is known to have none before one is tried. A
     * window dragged to no height when a rebuild is due ends nothing: the extent query says 0
     * until it has pixels, then the swapchain is new. Failing before: the renderer was terminal
     * after a present, and each present in between came back as a failure. */
    {
        int ow = 0, oh = 0, orgba = 0, layers = -9, terminal = 0, one = -9;
        const int verr0 = sdl3vk_validation_error_count();
        uint32_t *opx = NULL;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
            (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
            s_pstep_fault = PSTEP_OVERLAY_LAYERS;
            s_pstep_fault_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
            layers = overlay_test_layers(opx, ow * 4, opx, ow * 4, ow, oh);
            s_pstep_fault = PSTEP_NONE;
            terminal = sdl3vk_renderer_terminal();
            one = overlay_test_scaled(opx, ow * 4, ow, oh);
        }
        const uint32_t saved_api = s_pdev_api_version;
        const int with_layers = sdl3vk_overlay_layers_supported();
        s_pdev_api_version = VK_API_VERSION_1_0;
        const int without = sdl3vk_overlay_layers_supported();
        s_pdev_api_version = saved_api;
        if (layers != -1 || terminal || one != 1 || !with_layers || without) {
            fprintf(stderr, "pause fallback: layers that cannot be made present=%d (want -1) "
                            "terminal=%d (want 0), then one image=%d (want 1); layers offered=%d "
                            "(want 1), on Vulkan 1.0=%d (want 0)\n", layers, terminal, one,
                    with_layers, without);
            ok = 0;
        }
        static const struct { int step; VkResult result; } due[] = {
            { PSTEP_ACQUIRE, VK_ERROR_OUT_OF_DATE_KHR }, { PSTEP_PRESENT, VK_ERROR_OUT_OF_DATE_KHR },
            { PSTEP_PRESENT, VK_SUBOPTIMAL_KHR }, { PSTEP_PRESENT, VK_ERROR_OUT_OF_HOST_MEMORY },
        };
        for (size_t c = 0; opx && c < 2u * (sizeof due / sizeof due[0]); c++) {
            const size_t d = c / 2u;
            const int in_layers = (int)(c & 1u);
            const uint64_t gen = sdl3vk_swapchain_generation();
            s_swap_rotated_by_compositor = 0;   /* a suboptimal present always asks for a rebuild */
            s_pstep_fault = due[d].step;
            s_pstep_fault_result = due[d].result;
            s_swap_extent_zero_fault = 1;
            const int r = in_layers ? overlay_test_layers(opx, ow * 4, opx, ow * 4, ow, oh)
                                    : overlay_test_scaled(opx, ow * 4, ow, oh);
            s_pstep_fault = PSTEP_NONE;
            const int reached = s_swap_extent_zero_fault == 0;
            const int ended = sdl3vk_renderer_terminal();
            s_swap_extent_zero_fault = 1;
            const int none = sdl3vk_overlay_extent(&ow, &oh, &orgba);
            const int back = sdl3vk_overlay_extent(&ow, &oh, &orgba);
            const int made = sdl3vk_swapchain_generation() == gen + 1u;
            const int again = overlay_test_scaled(opx, ow * 4, ow, oh);
            const int want = due[d].result == VK_ERROR_OUT_OF_HOST_MEMORY ? -1 : 2;
            if (r != want || !reached || ended || none != 0 || back != 1 || !made || again != 1) {
                fprintf(stderr, "pause overlay %s, a window with no pixels (step %d, result %d): "
                                "present=%d (want %d) rebuild tried=%d terminal=%d (want 0) "
                                "extent=%d (want 0), with pixels again=%d (want 1) rebuilt=%d "
                                "present=%d (want 1)\n", in_layers ? "in layers" : "as one image",
                        due[d].step, (int)due[d].result, r, want, reached, ended, none, back, made,
                        again);
                ok = 0;
                break;
            }
        }
        free(opx);
        sdl3vk_overlay_release();
        const int verrors = sdl3vk_validation_error_count() - verr0;
        if (!opx || verrors != 0) {
            fprintf(stderr, "pause fallback: ran=%d, %d validation error(s)\n", opx != NULL, verrors);
            ok = 0;
        }
    }

    /* ---- filter selection policy (issue #68) --------------------------------------- */
    /* Exact integer scaling must select VK_FILTER_NEAREST */
    if (sdl3vk_present_filter(480, 272, 960, 544) != VK_FILTER_NEAREST) {
        fprintf(stderr, "filter: 480x272 -> 960x544 must select NEAREST\n"); ok = 0;
    }
    if (sdl3vk_present_filter(960, 544, 960, 544) != VK_FILTER_NEAREST) {
        fprintf(stderr, "filter: 960x544 -> 960x544 must select NEAREST\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 480, 272) != VK_FILTER_NEAREST) {
        fprintf(stderr, "filter: 480x272 -> 480x272 must select NEAREST\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 1440, 816) != VK_FILTER_NEAREST) {
        fprintf(stderr, "filter: 480x272 -> 1440x816 must select NEAREST\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 1920, 1088) != VK_FILTER_NEAREST) {
        fprintf(stderr, "filter: 480x272 -> 1920x1088 must select NEAREST\n"); ok = 0;
    }
    /* Fractional and non-integer scaling must select VK_FILTER_LINEAR */
    if (sdl3vk_present_filter(480, 272, 720, 408) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: 480x272 -> 720x408 (1.5x) must select LINEAR\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 1200, 680) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: 480x272 -> 1200x680 (2.5x) must select LINEAR\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 1000, 566) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: 480x272 -> 1000x566 fractional must select LINEAR\n"); ok = 0;
    }
    if (sdl3vk_present_filter(960, 544, 1440, 816) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: 960x544 -> 1440x816 fractional must select LINEAR\n"); ok = 0;
    }
    if (sdl3vk_present_filter(480, 272, 960, 540) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: 480x272 -> 960x540 non-uniform must select LINEAR\n"); ok = 0;
    }
    if (sdl3vk_present_filter(0, 0, 960, 544) != VK_FILTER_LINEAR) {
        fprintf(stderr, "filter: invalid dimensions must select LINEAR\n"); ok = 0;
    }

    /* ---- CPU framebuffer path (B8G8R8A8 fbimg) -------------------------------------- */
    static uint32_t px[PSP_W * PSP_H];
    cap_test_fill_cpu(px, PSP_W, PSP_H);
#ifdef SR_VIDEOREC_SELFTEST
    /* Count the clear command from present_common itself. The initial 2x window is an exact
     * fit for 480x272; a 512x272 upload is wider than the same window and leaves top/bottom bars. */
    {
        const int saved_scaling = s_scaling;
        const int dw = (int)s_swap_ext.width, dh = (int)s_swap_ext.height;
        s_scaling = SDL3VK_SCALING_SHARP;
        Sdl3VkPresentPlan exact = sdl3vk_present_plan(s_scaling, PSP_W, PSP_H, dw, dh,
                                                       (int)s_max_image_dim);
        if (exact.x != 0 || exact.y != 0 || exact.w != dw || exact.h != dh || dw <= 0 || dh <= 0) {
            fprintf(stderr, "present clear: test window is %dx%d, not an exact fit for 480x272\n", dw, dh);
            ok = 0;
        } else {
            s_selftest_present_clear_commands = 0u;
            if (sdl3vk_present_rgba(px) != 1 || s_selftest_present_clear_commands != 0u) {
                fprintf(stderr, "present clear: exact-fit production present emitted %u clear command(s), want 0\n",
                        s_selftest_present_clear_commands);
                ok = 0;
            }
        }
        const int wide_w = PSP_W + 32;
        Sdl3VkPresentPlan bars = sdl3vk_present_plan(s_scaling, wide_w, PSP_H, dw, dh,
                                                      (int)s_max_image_dim);
        if (!sdl3vk_present_needs_clear(&bars, dw, dh)) {
            fprintf(stderr, "present clear: %dx%d source plan for %dx%d has no uncovered bar area\n",
                    wide_w, PSP_H, dw, dh);
            ok = 0;
        } else {
            uint32_t *wide = (uint32_t *)malloc((size_t)wide_w * PSP_H * sizeof(*wide));
            if (!wide) {
                fprintf(stderr, "present clear: could not allocate the synthetic wide source\n");
                ok = 0;
            } else {
                for (size_t i = 0; i < (size_t)wide_w * PSP_H; i++)
                    wide[i] = 0xff204080u ^ (uint32_t)(i * 0x00010101u);
                s_selftest_present_clear_commands = 0u;
                if (sdl3vk_present_rgba_ex(wide, wide_w, PSP_H) != 1 ||
                    s_selftest_present_clear_commands != 1u) {
                    fprintf(stderr, "present clear: letterboxed production present emitted %u clear command(s), want 1\n",
                            s_selftest_present_clear_commands);
                    ok = 0;
                }
                free(wide);
            }
        }
        s_scaling = saved_scaling;
        if (ok) puts("gpu capture selftest: production present emitted one bar clear and no exact-fit clear");
    }
#endif
    if (terminal_fault && terminal_fault[0]) {
        /* The surface-lost leg is the one present fault the renderer goes on from (#360): the
         * window's surface is replaced, so the faulted present is not shown and the renderer is
         * not terminal, and the next present is shown. The other legs stay terminal. */
        const int recovers = strcmp(terminal_fault, "surface-lost") == 0;
        VkResult fault_result;
        if (strcmp(terminal_fault, "surface-lost") == 0) {
            fault_result = VK_ERROR_SURFACE_LOST_KHR;
        } else if (strcmp(terminal_fault, "unclassified") == 0) {
            fault_result = (VkResult)-9999;
        } else if (strcmp(terminal_fault, "device-lost") == 0) {
            fault_result = VK_ERROR_DEVICE_LOST;
        } else {
            fprintf(stderr, "gpu capture selftest: unknown terminal fault case '%s'\n",
                    terminal_fault);
            ok = 0;
            fault_result = VK_SUCCESS;
        }
        if (ok) {
            uint64_t sem0 = sdl3vk_frame_semaphore_generation();
            if (!sr_capture_arm("selftest_terminal.ppm")) {
                fprintf(stderr, "terminal fault %s: capture arm failed\n", terminal_fault);
                ok = 0;
            } else {
                sdl3vk_present_fault_inject((int)fault_result);
                if (sdl3vk_present_rgba(px) != -1 || sr_capture_result() != -1) {
                    fprintf(stderr, "terminal fault %s: expected failed present and capture\n",
                            terminal_fault);
                    ok = 0;
                }
                if (sdl3vk_renderer_terminal() != !recovers) {
                    fprintf(stderr, "terminal fault %s: renderer terminal state %d (want %d)\n",
                            terminal_fault, sdl3vk_renderer_terminal(), !recovers);
                    ok = 0;
                }
                if (s_terminal_reported != !recovers || s_terminal_lines != (recovers ? 0u : 1u)) {
                    fprintf(stderr, "terminal fault %s: %u line(s) named a terminal transition "
                                    "(want %u)\n", terminal_fault, s_terminal_lines,
                            recovers ? 0u : 1u);
                    ok = 0;
                }
                if (sdl3vk_frame_semaphore_generation() != sem0) {
                    fprintf(stderr, "terminal fault %s: semaphore generation changed\n",
                            terminal_fault);
                    ok = 0;
                }
                if (recovers && (s_surface_gen != 1u || sdl3vk_present_rgba(px) != 1)) {
                    fprintf(stderr, "terminal fault %s: %llu surface(s) replaced (want 1), or the "
                                    "next present was not shown\n", terminal_fault,
                            (unsigned long long)s_surface_gen);
                    ok = 0;
                }
            }
        }
        if (sdl3vk_validation_error_count() != 0) {
            fprintf(stderr, "terminal fault %s: validation reported errors\n", terminal_fault);
            ok = 0;
        }
        sdl3vk_shutdown();
        if (sdl3vk_validation_error_count() != 0) {
            fprintf(stderr, "terminal fault %s: validation reported teardown errors\n",
                    terminal_fault);
            ok = 0;
        }
        if (!ok) return 1;
        printf("gpu capture selftest: %s %s OK\n",
               recovers ? "recovered fault" : "terminal fault", terminal_fault);
        return 0;
    }
    if (!sr_capture_arm("selftest_cpu.ppm")) {
        fprintf(stderr, "cpu: capture arm refused\n"); ok = 0;
    }
    if (sdl3vk_present_rgba(px) != 1) {
        fprintf(stderr, "cpu: present failed\n"); ok = 0;
    }
    if (sr_capture_result() != 1) {
        fprintf(stderr, "cpu: capture result %d (expected 1)\n", sr_capture_result());
        ok = 0;
    }
    if (strcmp(sr_capture_source_label(), "cpu-framebuffer") != 0) {
        fprintf(stderr, "cpu: source label '%s'\n", sr_capture_source_label());
        ok = 0;
    }
    if (!cap_test_verify_ppm("selftest_cpu.ppm", PSP_W, PSP_H)) {
        fprintf(stderr, "cpu: PPM bytes wrong (header, channel order, pitch, or truncation)\n");
        ok = 0;
    }
    remove("selftest_cpu.ppm");

    /* Publish the CPU caps through a real present, then replace the keyboard
     * with an ordinary picture while the text claim is still held. */
    {
        OskHitMap hits = { .cell = { [10] = {22, 84, 62, 108} } };
        sdl3vk_set_text_area_rows(224, PSP_H);
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        if (sdl3vk_present_keyboard(px, PSP_W, &hits) != 1 || !s_keyboard.width ||
            s_keyboard.upload_width != PSP_W || s_keyboard.hits.cell[10][0] != 22 ||
            sdl3vk_present_rgba(px) != 1 || s_keyboard.hits.cell[10][0] != 0) {
            fprintf(stderr, "cpu: keyboard bounds did not follow the presented picture\n");
            ok = 0;
        }
        sdl3vk_set_text_area_rows(0, 0);
        sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
    }

#ifdef SR_WINDOW_SELFTEST
    if (!s_window_readable)
        fprintf(stderr, "window: SKIP (surface lacks TRANSFER_SRC)\n");
    else if (!window_selftest(root, px)) ok = 0;
#endif

    /* ---- the F3 HUD composes over the picture (#314, LIVE_FRAME_OVERLAY) ---------------
     * The performance HUD, and in developer mode the profile HUD, are copied into a rectangle
     * of the window's image after the frame blit: a rectangle inside the window that leaves
     * the rest of the picture showing, at the 16-pixel inset, and the HUD surface the software
     * renderer drew for it holds the HUD. The frame the game drew, the source the window is
     * blitted from, is untouched: a capture of the same present is the same bytes as
     * with the HUD off. Off again, nothing is copied. */
    {
        static const int modes[] = { SDL3VK_HUD_PERF, SDL3VK_HUD_PROFILE };
        static const int want_w[] = { HUD_W, PROFILE_HUD_W };
        static const int want_h[] = { HUD_H, PROFILE_HUD_H };
        const int saved_developer = s_developer;
        const int saved_mode = s_hud_enabled;
        s_developer = 1;
        for (int m = 0; m < 2; m++) {
            const unsigned before = s_hud_last.copies;
            const char *what = m ? "profile HUD" : "performance HUD";
            hud_set_mode(modes[m]);
            if (!sr_capture_arm("selftest_hud.ppm") || sdl3vk_present_rgba(px) != 1 ||
                sr_capture_result() != 1) {
                fprintf(stderr, "hud: %s present or capture failed\n", what); ok = 0;
                continue;
            }
            if (!cap_test_verify_ppm("selftest_hud.ppm", PSP_W, PSP_H)) {
                fprintf(stderr, "hud: with the %s on, the captured frame is not the frame the "
                                "game drew\n", what);
                ok = 0;
            }
            remove("selftest_hud.ppm");
            if (s_hud_last.copies != before + 1u || s_hud_last.w != want_w[m] ||
                s_hud_last.h != want_h[m]) {
                fprintf(stderr, "hud: %s copies %u (want %u), %dx%d (want %dx%d)\n", what,
                        s_hud_last.copies - before, 1u, s_hud_last.w, s_hud_last.h, want_w[m],
                        want_h[m]);
                ok = 0;
                continue;
            }
            if (s_hud_last.x != 16 || s_hud_last.y != 16 ||
                s_hud_last.x + s_hud_last.w > s_hud_last.swap_w ||
                s_hud_last.y + s_hud_last.h > s_hud_last.swap_h ||
                (s_hud_last.w >= s_hud_last.swap_w && s_hud_last.h >= s_hud_last.swap_h)) {
                fprintf(stderr, "hud: %s rectangle (%d,%d %dx%d) in a %dx%d image does not sit "
                                "over part of the picture\n", what, s_hud_last.x, s_hud_last.y,
                        s_hud_last.w, s_hud_last.h, s_hud_last.swap_w, s_hud_last.swap_h);
                ok = 0;
            }
            /* What was copied is the HUD: its background and border, as drawn. */
            Uint8 r = 0, g = 0, b = 0, a = 0, br = 0, bg = 0, bb = 0, ba = 0;
            if (!s_hud_surf || !SDL_ReadSurfacePixel(s_hud_surf, 2, s_hud_last.h - 2, &r, &g, &b, &a) ||
                !SDL_ReadSurfacePixel(s_hud_surf, 0, 0, &br, &bg, &bb, &ba) ||
                r != 20 || g != 24 || b != 32 || br != 70 || bg != 90 || bb != 130) {
                fprintf(stderr, "hud: %s surface shows %u,%u,%u inside and %u,%u,%u on the "
                                "border\n", what, r, g, b, br, bg, bb);
                ok = 0;
            }
        }
        sr_perf_hud_publish_updates(1, UINT32_MAX);
        hud_set_mode(SDL3VK_HUD_OFF);
        {
            const unsigned before = s_hud_last.copies;
            if (sdl3vk_present_rgba(px) != 1 || s_hud_last.copies != before) {
                fprintf(stderr, "hud: with the HUD off a present still copied a HUD\n");
                ok = 0;
            }
        }
        int (*saved_slowed)(unsigned *) = s_logic_slowed_cb;
        s_logic_slowed_cb = test_logic_slowed;
#ifdef SR_VIDEOREC_SELFTEST
        sr_perf_test_force_report();   /* close the earlier presents' mixed interval */
        sr_perf_test_force_report();   /* a pure idle bar, without fractional segments */
#endif
        for (int m = 0; m < 2; m++) {
            const int y = m ? 158 : 90;
            hud_set_mode(sdl3vk_hud_next_mode(s_hud_enabled, s_developer));
            if (sdl3vk_present_rgba(px) != 1 || s_hud_last.w != want_w[m] ||
                s_hud_last.h != want_h[m] + LOGIC_NOTICE_H || !cap_test_update_ink(4, 64, y) ||
                !cap_test_hud_ink(12, 64, want_h[m] + 6, 255, 90, 80)) {
                fprintf(stderr, "hud: timing sample or slowdown notice missing in mode %d\n", modes[m]);
                ok = 0;
            } else if (!m && !cap_test_update_unit()) {
                fprintf(stderr, "hud: elapsed seconds unit clipped or obscured in a long sample\n");
                ok = 0;
            }
        }
#ifdef SR_VIDEOREC_SELFTEST
        /* The newest 36-pixel bar belongs above the notice, even when all rows are in use. */
        for (int y = PROFILE_HUD_H - 44; y < PROFILE_HUD_H + LOGIC_NOTICE_H - 1; y++) {
            Uint8 r, g, b, a;
            const int bar = y < PROFILE_HUD_H - 8;
            if (!SDL_ReadSurfacePixel(s_hud_surf, PROFILE_HUD_W - 14, y, &r, &g, &b, &a) ||
                (bar ? (r != 70 || g != 80 || b != 95) : (r != 20 || g != 24 || b != 32))) {
                fprintf(stderr, "hud: graph displaced into slowdown notice at y=%d\n", y);
                ok = 0;
                break;
            }
        }
#endif
        s_logic_slowed_cb = saved_slowed;
        sr_perf_hud_publish_updates(0, 0);
        if (sdl3vk_present_rgba(px) != 1 || cap_test_update_ink(4, 64, 158)) {
            fprintf(stderr, "hud: stale updates after timing package removal\n");
            ok = 0;
        }
        /* A replacement can retire the old counter while F3 is off as well. */
        hud_set_mode(SDL3VK_HUD_OFF);
        sr_perf_hud_publish_updates(1, 17u);
        sr_perf_hud_publish_updates(0, 0);
        hud_set_mode(sdl3vk_hud_next_mode(s_hud_enabled, s_developer));
        if (sdl3vk_present_rgba(px) != 1 || s_hud_last.w != HUD_W || s_hud_last.h != HUD_H ||
            cap_test_update_ink(4, 64, 90)) {
            fprintf(stderr, "hud: opening F3 after program replacement revived the old count\n");
            ok = 0;
        }
        /* A swapchain that is not 8-bit RGBA or BGRA (10-bit or half float, which
         * create_swapchain never takes since #4545) gets no HUD: the HUD's 4-byte texels would
         * show the wrong colours there, or be too few for the copy. The format stands in for the
         * one create_swapchain stored. */
        {
            static const VkFormat other[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32,
                                              VK_FORMAT_R16G16B16A16_SFLOAT };
            const VkFormat saved_fmt = s_swap_fmt;
            hud_set_mode(SDL3VK_HUD_PERF);
            for (size_t i = 0; i < sizeof other / sizeof other[0]; i++) {
                const unsigned before = s_hud_last.copies;
                s_swap_fmt = other[i];
                const int shown = sdl3vk_present_rgba(px);
                s_swap_fmt = saved_fmt;
                if (shown != 1 || s_hud_last.copies != before) {
                    fprintf(stderr, "hud: a present to swapchain format %d returned %d and copied "
                                    "%u HUD(s) (want 1 and none)\n", (int)other[i], shown,
                            s_hud_last.copies - before);
                    ok = 0;
                }
            }
            hud_set_mode(SDL3VK_HUD_OFF);
        }
        s_developer = saved_developer;
        hud_set_mode(saved_mode);
    }

    /* ---- the slowed-logic notice never shares the readout's corner -----------------------
     * With the HUD off, slowed 60 FPS logic goes to the UI pass, which shows it under its
     * readout; the presenter's own box, copied to the same top-left corner, would sit under the
     * readout's chip. So the box is copied only with no pass, or when the pass drew nothing; with
     * the HUD on the HUD carries the line and the pass is not asked. */
    {
        int (*saved_cb)(unsigned *) = s_logic_slowed_cb;
        const int saved_mode = s_hud_enabled;
        char words[64];
        s_logic_slowed_cb = test_logic_slowed;
        hud_set_mode(SDL3VK_HUD_OFF);
        static const struct { int pass, drew, hud; unsigned copies; int asked; const char *what; } cases[] = {
            { 0, 0, 0, 1u, 0, "no UI pass: the presenter's box" },
            { 1, 1, 0, 0u, 1, "a pass that drew it: no box in its corner" },
            { 1, 0, 0, 1u, 1, "a pass that drew nothing: the presenter's box" },
            { 1, 1, 1, 1u, 0, "the HUD on: in the HUD, the pass not asked" },
        };
        for (size_t c = 0; c < sizeof cases / sizeof cases[0]; c++) {
            const unsigned before = s_hud_last.copies;
            const int calls = s_test_logic_calls;
            s_test_logic_drew = cases[c].drew;
            s_test_logic_asked = -1;
            s_test_logic_rate_seen = 0u;
            hud_set_mode(cases[c].hud ? SDL3VK_HUD_PERF : SDL3VK_HUD_OFF);
            sdl3vk_set_ui_pass(cases[c].pass ? test_logic_pass : NULL);
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "logic notice: %s: the present failed\n", cases[c].what); ok = 0;
            }
            sdl3vk_set_ui_pass(NULL);
            const int want_h = cases[c].hud ? HUD_H + LOGIC_NOTICE_H : LOGIC_NOTICE_H;
            if (s_hud_last.copies - before != cases[c].copies ||
                (cases[c].copies && (s_hud_last.h != want_h || s_hud_last.w != HUD_W))) {
                fprintf(stderr, "logic notice: %s: %u box copies (want %u), last %dx%d (want %dx%d)\n",
                        cases[c].what, s_hud_last.copies - before, cases[c].copies, s_hud_last.w,
                        s_hud_last.h, HUD_W, want_h);
                ok = 0;
            }
            if (cases[c].copies && !cases[c].hud && !cap_test_notice_alone(52u)) {
                fprintf(stderr, "logic notice: %s: other text is drawn into the notice's box\n",
                        cases[c].what);
                ok = 0;
            }
            if (cases[c].pass && (s_test_logic_calls != calls + 1 || s_test_logic_asked != cases[c].asked ||
                                  (cases[c].asked && s_test_logic_rate_seen != 52u))) {
                fprintf(stderr, "logic notice: %s: the pass ran %d time(s), asked %d (want %d) at %u/s\n",
                        cases[c].what, s_test_logic_calls - calls, s_test_logic_asked, cases[c].asked,
                        s_test_logic_rate_seen);
                ok = 0;
            }
        }
        /* The HUD on in a window too short for it (300x100 against the 240x130 HUD and notice):
         * the HUD draws nothing, so the notice goes to the pass, else to the presenter's own
         * box, which fits. The extent stands in for the one create_swapchain stored. */
        {
            static const struct { int pass, drew; unsigned copies; const char *what; } small[] = {
                { 0, 0, 1u, "HUD on, window too small, no UI pass: the presenter's box" },
                { 1, 1, 0u, "HUD on, window too small, a pass that drew it" },
            };
            const VkExtent2D saved_ext = s_swap_ext;
            hud_set_mode(SDL3VK_HUD_PERF);
            for (size_t c = 0; c < sizeof small / sizeof small[0]; c++) {
                const unsigned before = s_hud_last.copies;
                const int calls = s_test_logic_calls;
                s_test_logic_drew = small[c].drew;
                s_test_logic_asked = -1;
                sdl3vk_set_ui_pass(small[c].pass ? test_logic_pass : NULL);
                s_swap_ext.width = 300u;
                s_swap_ext.height = 100u;
                const int shown = sdl3vk_present_rgba(px);
                s_swap_ext = saved_ext;
                sdl3vk_set_ui_pass(NULL);
                if (shown != 1 || s_hud_last.copies - before != small[c].copies ||
                    (small[c].copies && (s_hud_last.w != HUD_W || s_hud_last.h != LOGIC_NOTICE_H)) ||
                    (small[c].pass && (s_test_logic_calls != calls + 1 || s_test_logic_asked != 1))) {
                    fprintf(stderr, "logic notice: %s: present %d, %u box copies (want %u), last "
                                    "%dx%d, the pass asked %d (want 1)\n", small[c].what, shown,
                            s_hud_last.copies - before, small[c].copies, s_hud_last.w,
                            s_hud_last.h, s_test_logic_asked);
                    ok = 0;
                }
            }
        }
        if (strcmp(sdl3vk_logic_notice_text(words, sizeof(words), 52u), "60 FPS logic: 52/60 - SLOWED") != 0) {
            fprintf(stderr, "logic notice: the words read \"%s\"\n", words);
            ok = 0;
        }
        s_logic_slowed_cb = saved_cb;
        hud_set_mode(saved_mode);
    }

    /* ---- a sharp-scaling image that could not be made is tried again --------------------
     * In a 900x500 place a 480x272 frame is a fractional fit: sharp scaling enlarges it with
     * nearest filtering first, into an image of its own. When that image cannot be made the
     * present is one linear blit from the frame, and later presents of that size with the same
     * swapchain do not try again; a new swapchain (a resize, a re-init) does. The extent stands
     * in for the one create_swapchain stored. */
    {
        const int saved_scaling = s_scaling;
        const VkExtent2D saved_ext = s_swap_ext;
        s_scaling = SDL3VK_SCALING_SHARP;
        const Sdl3VkPresentPlan plan = sdl3vk_present_plan(s_scaling, PSP_W, PSP_H, 900, 500,
                                                           (int)s_max_image_dim);
        int sw[3] = { 0, 0, 0 }, shown = 1;
        int reached = 0;
        s_scale_image_fault = 1;
        for (int k = 0; k < 3; k++) {
            if (k == 2) shown &= create_swapchain();   /* stores the window's real extent */
            s_swap_ext.width = 900u;
            s_swap_ext.height = 500u;
            shown &= sdl3vk_present_rgba(px) == 1;
            if (k == 0) reached = s_scale_image_fault == 0;
            sw[k] = s_last_blit.sw;
        }
        s_scale_image_fault = 0;
        s_swap_ext = saved_ext;
        s_scaling = saved_scaling;
        if (plan.prescale < 2 || !shown || !reached || sw[0] != PSP_W || sw[1] != PSP_W ||
            sw[2] != plan.prescale * PSP_W) {
            fprintf(stderr, "sharp scaling: prescale %d, presents shown %d, fault reached %d; the "
                            "frame blits read %d, %d, then %d wide after a new swapchain (want "
                            "%d, %d, %d)\n", plan.prescale, shown, reached, sw[0], sw[1], sw[2],
                    PSP_W, PSP_W, plan.prescale * PSP_W);
            ok = 0;
        }
    }

    /* ---- a display cutout keeps the window's picture clear of it (#4038) ---------------
     * The production present: the stand-in reader's 60-pixel strip at the left reaches the
     * window through the input poll (sdl3vk_refresh_cutout) and the present's own plan
     * (sdl3vk_window_plan), so the bilinear 480x272 frame in a 900x500 place is blitted beside
     * the strip rather than at the plain plan's x. The extent stands in for the one
     * create_swapchain stored; the strip is scaled from the window's pixels to it. */
    {
        const int saved_scaling = s_scaling;
        const VkExtent2D saved_ext = s_swap_ext;
        Sdl3VkInsets (*const saved_read)(void) = s_read_cutout;
        const Sdl3VkInsets saved_cutout = s_cutout;
        int quit = 0;
        s_scaling = SDL3VK_SCALING_BILINEAR;
        s_read_cutout = cutout_test_read;
        s_cutout_test_value = (Sdl3VkInsets){ 60, 0, 0, 0 };
        poll_input(&quit);
        s_swap_ext.width = 900u;
        s_swap_ext.height = 500u;
        const Sdl3VkInsets strip = sdl3vk_present_inset(900, 500);
        const Sdl3VkPresentPlan plain = sdl3vk_present_plan(s_scaling, PSP_W, PSP_H, 900, 500,
                                                            (int)s_max_image_dim);
        const Sdl3VkPresentPlan want = sdl3vk_present_plan_inset(s_scaling, PSP_W, PSP_H, 900, 500,
                                                                 strip, (int)s_max_image_dim);
        memset(&s_last_blit, 0, sizeof(s_last_blit));
        const int shown = sdl3vk_present_rgba(px) == 1;
        s_cutout_test_value = (Sdl3VkInsets){ 0, 0, 0, 0 };
        poll_input(&quit);
        s_read_cutout = saved_read;
        s_cutout = saved_cutout;
        s_swap_ext = saved_ext;
        s_scaling = saved_scaling;
        if (!shown || strip.left <= 0 || plain.x >= strip.left || s_last_blit.dx != want.x ||
            s_last_blit.dy != want.y || s_last_blit.dw != want.w || s_last_blit.dh != want.h ||
            s_last_blit.dx < strip.left) {
            fprintf(stderr, "cutout present: shown %d; a %d-pixel strip in a 900x500 place: the "
                            "frame was blitted at %d,%d %dx%d, want %d,%d %dx%d (without the "
                            "strip %d,%d %dx%d)\n", shown, strip.left, s_last_blit.dx,
                    s_last_blit.dy, s_last_blit.dw, s_last_blit.dh, want.x, want.y, want.w, want.h,
                    plain.x, plain.y, plain.w, plain.h);
            ok = 0;
        }
    }

    /* ---- presentation upscaler (#1273, SR_PRESENT_UPSCALE=fsr1) ------------------------
     * The real FSR 1 pass on the present path, under the validation layer. A 480x272 frame in the
     * larger window runs the pass at its place's size, and the frame blit reads the pass's image
     * 1:1 at that size with nearest filtering: what the window shows is the FSR output, not the
     * bilinear blit of the frame. A capture of the same present still holds the guest's frame. */
    {
        Sdl3VkInfo vi;
        memset(&vi, 0, sizeof(vi));
        char err[160] = "";
        s_test_fsr = NULL;
        if (sdl3vk_get_vk(&vi) && vi.get_instance_proc_addr) {
            Fsr1Init init;
            memset(&init, 0, sizeof(init));
            init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
            init.instance = (VkInstance)vi.instance;
            init.physical_device = (VkPhysicalDevice)vi.physical;
            init.device = (VkDevice)vi.device;
            init.queue_family = vi.queue_family;
            s_test_fsr = fsr1_create(&init, err, sizeof(err), NULL);
        }
        Sdl3VkPresentPlan plan = sdl3vk_present_plan(s_scaling, PSP_W, PSP_H, (int)s_swap_ext.width,
                                                     (int)s_swap_ext.height, (int)s_max_image_dim);
        if (!s_test_fsr) {
            fprintf(stderr, "upscale: fsr1_create failed (%s)\n", err[0] ? err : "no device");
            ok = 0;
        } else if (plan.w <= PSP_W || plan.h <= PSP_H) {
            fprintf(stderr, "upscale: the %ux%u window gives a %dx%d place, not an enlargement\n",
                    s_swap_ext.width, s_swap_ext.height, plan.w, plan.h);
            ok = 0;
        } else {
            s_test_fsr_out = VK_NULL_HANDLE;
            s_test_fsr_calls = 0;
            memset(&s_last_blit, 0, sizeof(s_last_blit));
            sdl3vk_set_upscale_pass(test_fsr_pass);
            if (!sr_capture_arm("selftest_fsr.ppm")) {
                fprintf(stderr, "upscale: capture arm refused\n"); ok = 0;
            }
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "upscale: present failed\n"); ok = 0;
            }
            sdl3vk_set_upscale_pass(NULL);
            if (s_test_fsr_calls != 1 || s_test_fsr_args[0] != PSP_W || s_test_fsr_args[1] != PSP_H ||
                s_test_fsr_args[2] != plan.w || s_test_fsr_args[3] != plan.h) {
                fprintf(stderr, "upscale: the pass ran %d times for %dx%d to %dx%d (want once, "
                                "%dx%d to %dx%d)\n", s_test_fsr_calls, s_test_fsr_args[0],
                        s_test_fsr_args[1], s_test_fsr_args[2], s_test_fsr_args[3], PSP_W, PSP_H,
                        plan.w, plan.h);
                ok = 0;
            }
            if (s_test_fsr_out == VK_NULL_HANDLE || s_last_blit.src != s_test_fsr_out) {
                fprintf(stderr, "upscale: the window's blit did not read the FSR 1 image\n"); ok = 0;
            }
            if (s_last_blit.sw != plan.w || s_last_blit.sh != plan.h || s_last_blit.dx != plan.x ||
                s_last_blit.dy != plan.y || s_last_blit.dw != plan.w || s_last_blit.dh != plan.h ||
                s_last_blit.filter != VK_FILTER_NEAREST) {
                fprintf(stderr, "upscale: the blit is %dx%d to %dx%d at %d,%d, filter %d; want the "
                                "FSR image 1:1, %dx%d at %d,%d, nearest\n", s_last_blit.sw,
                        s_last_blit.sh, s_last_blit.dw, s_last_blit.dh, s_last_blit.dx,
                        s_last_blit.dy, (int)s_last_blit.filter, plan.w, plan.h, plan.x, plan.y);
                ok = 0;
            }
            if (sr_capture_result() != 1 || !cap_test_verify_ppm("selftest_fsr.ppm", PSP_W, PSP_H)) {
                fprintf(stderr, "upscale: the capture is not the guest's 480x272 frame\n"); ok = 0;
            }
            remove("selftest_fsr.ppm");
            /* Without the pass the same present blits the frame itself again. */
            memset(&s_last_blit, 0, sizeof(s_last_blit));
            if (sdl3vk_present_rgba(px) != 1 || s_last_blit.src == VK_NULL_HANDLE ||
                s_last_blit.src == s_test_fsr_out) {
                fprintf(stderr, "upscale: with the pass removed, the blit still read its image\n");
                ok = 0;
            }
            /* A shown image already the size of the window bypasses the pass. It is not
             * an FSR refusal (#2150), and must not rebuild images or notify the preset. */
            CapTestImage equal = {0};
            const int ew = (int)s_swap_ext.width, eh = (int)s_swap_ext.height;
            if (!cap_test_image_create(&equal, ew, eh) || !cap_test_image_upload(&equal)) {
                fprintf(stderr, "upscale: equal-size source setup failed\n");
                ok = 0;
            } else {
                const unsigned builds = fsr1_size_builds(s_test_fsr);
                s_test_fsr_calls = 0;
                sdl3vk_set_upscale_pass(test_fsr_pass);
                memset(&s_last_blit, 0, sizeof(s_last_blit));
                const int shown = sdl3vk_present_image_ex((void *)equal.img, ew, eh);
                sdl3vk_set_upscale_pass(NULL);
                if (shown != 1 || s_test_fsr_calls != 0 || fsr1_size_builds(s_test_fsr) != builds ||
                    s_last_blit.src != equal.img || s_last_blit.sw != ew || s_last_blit.sh != eh ||
                    s_last_blit.dw != ew || s_last_blit.dh != eh) {
                    fprintf(stderr, "upscale: equal-size present did not bypass FSR 1\n");
                    ok = 0;
                }
            }
            (void)wait_all_present_frames();
            cap_test_image_destroy(&equal);
        }
        fsr1_destroy(s_test_fsr);
        s_test_fsr = NULL;
        if (ok) printf("gpu capture selftest: FSR 1 present path OK (%dx%d to %dx%d)\n", PSP_W,
                       PSP_H, plan.w, plan.h);
    }

    /* ---- a recording with the upscaler on (#2138, SR_VIDEOREC_DIR + SR_PRESENT_UPSCALE) -----
     * A 960x544 recording of a 480x272 GE frame, through the production record path. With the
     * recording's FSR 1 pass set, the recorded picture is byte for byte what a separate FSR 1
     * pass makes of the same frame at that size, and rec_record names it fsr1. Without the pass
     * the same present records sharp scaling's picture, which at exactly 2x is one nearest blit,
     * so it is named nearest. The recorder counts each written frame under its picture's filter.
     * Then each size and mode below states the filter its blits are, worked out by hand from
     * the fit (480x272 into the recording, aspect kept, centred), never from the product's rules. */
#ifdef SR_VIDEOREC_SELFTEST
    {
        enum { RW = 2 * PSP_W, RH = 2 * PSP_H, CW = 1000, CH = 600 };
        const size_t rbytes = (size_t)RW * (size_t)RH * 4u;
        const size_t cbytes = (size_t)CW * (size_t)CH * 4u;
        const char *dir = "selftest_videorec_fsr";
        const int scaling0 = s_scaling;
        Sdl3VkInfo vi;
        memset(&vi, 0, sizeof(vi));
        char err[160] = "";
        Fsr1Pass *ref_fsr = NULL;
        s_test_rec_fsr = NULL;
        if (sdl3vk_get_vk(&vi) && vi.get_instance_proc_addr) {
            Fsr1Init init;
            memset(&init, 0, sizeof(init));
            init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
            init.instance = (VkInstance)vi.instance;
            init.physical_device = (VkPhysicalDevice)vi.physical;
            init.device = (VkDevice)vi.device;
            init.queue_family = vi.queue_family;
            s_test_rec_fsr = fsr1_create(&init, err, sizeof(err), NULL);
            if (s_test_rec_fsr) ref_fsr = fsr1_create(&init, err, sizeof(err), NULL);
        }
        uint8_t *fsr_pic = (uint8_t *)malloc(rbytes);
        uint8_t *plain_pic = (uint8_t *)malloc(rbytes);
        uint8_t *case_pic = (uint8_t *)malloc(cbytes);
        uint8_t *sharp_pic = (uint8_t *)malloc(cbytes);
        CapBuffer ref;
        memset(&ref, 0, sizeof(ref));
        CapTestImage src;
        memset(&src, 0, sizeof(src));
        int fsr_filter = -1, plain_filter = -1;
        if (!s_test_rec_fsr || !ref_fsr || !fsr_pic || !plain_pic || !case_pic || !sharp_pic ||
            !cap_test_image_create(&src, PSP_W, PSP_H) || !cap_test_image_upload(&src)) {
            fprintf(stderr, "record upscale: setup failed (%s)\n", err[0] ? err : "memory or image");
            ok = 0;
        } else if (!sr_videorec_test_start(dir, "raw")) {
            fprintf(stderr, "record upscale: the raw recording did not start\n"); ok = 0;
        } else {
            s_rec_state = -1;           /* rec_on() asks the recorder again */
            s_rec_w = RW;               /* as SR_VIDEOREC_SIZE=960x544 would */
            s_rec_h = RH;
            s_scaling = SDL3VK_SCALING_SHARP;
            s_test_rec_calls = 0;
            sdl3vk_set_record_upscale_pass(test_rec_fsr_pass);
            if (sdl3vk_present_image_ex((void *)src.img, PSP_W, PSP_H) != 1 ||
                !test_rec_read(fsr_pic, rbytes, &fsr_filter)) {
                fprintf(stderr, "record upscale: the upscaled present was not recorded\n"); ok = 0;
            }
            sr_videorec_vblank(0u, 0u);
            sdl3vk_set_record_upscale_pass(NULL);
            if (sdl3vk_present_image_ex((void *)src.img, PSP_W, PSP_H) != 1 ||
                !test_rec_read(plain_pic, rbytes, &plain_filter)) {
                fprintf(stderr, "record upscale: the plain present was not recorded\n"); ok = 0;
            }
            sr_videorec_vblank(1u, 16683u);
            if (s_test_rec_calls != 1 || s_test_rec_args[0] != PSP_W || s_test_rec_args[1] != PSP_H ||
                s_test_rec_args[2] != RW || s_test_rec_args[3] != RH) {
                fprintf(stderr, "record upscale: the pass ran %d times for %dx%d to %dx%d (want "
                                "once, %dx%d to %dx%d)\n", s_test_rec_calls, s_test_rec_args[0],
                        s_test_rec_args[1], s_test_rec_args[2], s_test_rec_args[3], PSP_W, PSP_H,
                        RW, RH);
                ok = 0;
            }
            if (fsr_filter != SR_VIDEOREC_FILTER_FSR1 || plain_filter != SR_VIDEOREC_FILTER_NEAREST) {
                fprintf(stderr, "record upscale: the pictures were named %s and %s (want fsr1, "
                                "then nearest)\n", sr_videorec_filter_name(fsr_filter),
                        sr_videorec_filter_name(plain_filter));
                ok = 0;
            }
            /* The reference: a second FSR 1 pass on the same frame, at the recording's size. */
            int fx = 0, fy = 0;
            if (!test_rec_reference(ref_fsr, &ref, src.img, RW, RH)) {
                fprintf(stderr, "record upscale: the reference FSR 1 pass failed\n"); ok = 0;
            } else if (ok) {
                size_t bad = test_rec_diff(fsr_pic, RW, 0, 0, (const uint8_t *)ref.map, RW, RH,
                                           &fx, &fy);
                if (bad) {
                    fprintf(stderr, "record upscale: %zu recorded pixels differ from the FSR 1 "
                                    "pass's own output, first at %d,%d\n", bad, fx, fy);
                    ok = 0;
                }
                if (memcmp(fsr_pic, plain_pic, rbytes) == 0) {
                    fprintf(stderr, "record upscale: the FSR 1 recording equals the nearest one\n");
                    ok = 0;
                }
            }
            SrVideoRecStats st;
            sr_videorec_test_stats(&st);
            if (st.frames != 2u || st.filter_frames[SR_VIDEOREC_FILTER_FSR1] != 1u ||
                st.filter_frames[SR_VIDEOREC_FILTER_NEAREST] != 1u || st.width != (uint32_t)RW ||
                st.height != (uint32_t)RH) {
                fprintf(stderr, "record upscale: the recorder wrote %llu frames at %ux%u, %llu "
                                "fsr1 and %llu nearest\n", (unsigned long long)st.frames, st.width,
                        st.height, (unsigned long long)st.filter_frames[SR_VIDEOREC_FILTER_FSR1],
                        (unsigned long long)st.filter_frames[SR_VIDEOREC_FILTER_NEAREST]);
                ok = 0;
            }

            /* Each case's filter, from the fit worked by hand:
             * - 960x544 is exactly 2x: any mode but FSR 1 is one nearest blit.
             * - 1000x600 fits 1000x566 at 0,17 (566 = 1000*272/480, rounded down). Sharp
             *   prescales nearest to 3x (1440x816) and shrinks it linearly; bilinear is one
             *   linear blit; integer is 2x, 960x544 at 20,28, nearest; FSR 1 fills 1000x566.
             * - 320x180 fits 317x180 at 1,0: a shrink, so every mode is one linear blit and
             *   FSR 1 is not asked (EASU does not shrink).
             * - 480x272 copies the guest image at its own size: no filter and no FSR call.
             * - With the recording's pass unavailable (gui.c could not make it), the pass is
             *   asked once, gives nothing, and the picture is sharp's own. */
            enum { PASS_NONE, PASS_FSR, PASS_NULL };
            static const struct {
                const char *what;
                int mode, pass, w, h, want, calls;
            } cases[] = {
                { "bilinear at 960x544", SDL3VK_SCALING_BILINEAR, PASS_NONE, RW, RH,
                  SR_VIDEOREC_FILTER_NEAREST, 0 },
                { "integer at 960x544", SDL3VK_SCALING_INTEGER, PASS_NONE, RW, RH,
                  SR_VIDEOREC_FILTER_NEAREST, 0 },
                { "sharp at 1000x600", SDL3VK_SCALING_SHARP, PASS_NONE, CW, CH,
                  SR_VIDEOREC_FILTER_SHARP, 0 },
                { "bilinear at 1000x600", SDL3VK_SCALING_BILINEAR, PASS_NONE, CW, CH,
                  SR_VIDEOREC_FILTER_LINEAR, 0 },
                { "integer at 1000x600", SDL3VK_SCALING_INTEGER, PASS_NONE, CW, CH,
                  SR_VIDEOREC_FILTER_NEAREST, 0 },
                { "sharp at 320x180", SDL3VK_SCALING_SHARP, PASS_NONE, 320, 180,
                  SR_VIDEOREC_FILTER_LINEAR, 0 },
                { "integer at 320x180", SDL3VK_SCALING_INTEGER, PASS_NONE, 320, 180,
                  SR_VIDEOREC_FILTER_LINEAR, 0 },
                { "FSR 1 at 320x180", SDL3VK_SCALING_SHARP, PASS_FSR, 320, 180,
                  SR_VIDEOREC_FILTER_LINEAR, 0 },
                { "FSR 1 at 480x272", SDL3VK_SCALING_SHARP, PASS_FSR, PSP_W, PSP_H,
                  SR_VIDEOREC_FILTER_NONE, 0 },
                { "FSR 1 at 1000x600", SDL3VK_SCALING_SHARP, PASS_FSR, CW, CH,
                  SR_VIDEOREC_FILTER_FSR1, 1 },
                { "no FSR 1 pass at 1000x600", SDL3VK_SCALING_SHARP, PASS_NULL, CW, CH,
                  SR_VIDEOREC_FILTER_SHARP, 1 },
            };
            for (size_t i = 0; ok && i < sizeof cases / sizeof cases[0]; i++) {
                Sdl3VkUpscalePass pass = cases[i].pass == PASS_FSR ? test_rec_fsr_pass
                                       : cases[i].pass == PASS_NULL ? test_rec_null_pass : NULL;
                int got = -1;
                if (!test_rec_case(src.img, cases[i].mode, pass, cases[i].w, cases[i].h, case_pic,
                                   &got)) {
                    fprintf(stderr, "record upscale: %s was not recorded\n", cases[i].what);
                    ok = 0;
                    break;
                }
                if (got != cases[i].want || s_test_rec_calls != cases[i].calls) {
                    fprintf(stderr, "record upscale: %s was named %s with the pass asked %d "
                                    "times (want %s, %d)\n", cases[i].what,
                            sr_videorec_filter_name(got), s_test_rec_calls,
                            sr_videorec_filter_name(cases[i].want), cases[i].calls);
                    ok = 0;
                }
                if (cases[i].pass == PASS_NONE && cases[i].want == SR_VIDEOREC_FILTER_SHARP)
                    memcpy(sharp_pic, case_pic, cbytes);
                if (cases[i].pass == PASS_NULL && memcmp(case_pic, sharp_pic, cbytes) != 0) {
                    fprintf(stderr, "record upscale: %s differs from sharp's picture\n",
                            cases[i].what);
                    ok = 0;
                }
                if (cases[i].pass == PASS_FSR && cases[i].want == SR_VIDEOREC_FILTER_FSR1) {
                    enum { FH = CW * PSP_H / PSP_W, FY = (CH - FH) / 2 };
                    if (s_test_rec_args[2] != CW || s_test_rec_args[3] != FH) {
                        fprintf(stderr, "record upscale: %s asked for %dx%d (want %dx%d)\n",
                                cases[i].what, s_test_rec_args[2], s_test_rec_args[3], CW, FH);
                        ok = 0;
                    } else if (!test_rec_reference(ref_fsr, &ref, src.img, CW, FH)) {
                        fprintf(stderr, "record upscale: the %dx%d reference failed\n", CW, FH);
                        ok = 0;
                    } else {
                        size_t bad = test_rec_diff(case_pic, CW, 0, FY, (const uint8_t *)ref.map,
                                                   CW, FH, &fx, &fy);
                        size_t lit = 0;
                        for (int y = 0; y < CH; y++) {
                            if (y >= FY && y < FY + FH) continue;
                            for (int x = 0; x < CW; x++) {
                                const uint8_t *a = case_pic + ((size_t)y * CW + (size_t)x) * 4u;
                                lit += a[0] || a[1] || a[2];
                            }
                        }
                        if (bad || lit) {
                            fprintf(stderr, "record upscale: %s: %zu pixels differ from the pass "
                                            "at 0,%d (first %d,%d) and %zu bar pixels are lit\n",
                                    cases[i].what, bad, FY, fx, fy, lit);
                            ok = 0;
                        }
                    }
                }
            }
        }
        s_scaling = scaling0;
        sdl3vk_set_record_upscale_pass(NULL);
        sr_videorec_test_reset();
        (void)wait_all_present_frames();
        s_rec_state = -1;
        s_rec_w = s_rec_h = 0;
        rec_image_free(&s_rec_target);
        rec_image_free(&s_rec_pre);
        cap_free_buffer(&ref);
        cap_test_image_destroy(&src);
        fsr1_destroy(ref_fsr);
        fsr1_destroy(s_test_rec_fsr);
        s_test_rec_fsr = NULL;
        free(fsr_pic);
        free(plain_pic);
        free(case_pic);
        free(sharp_pic);
        test_rec_remove(dir);
        if (ok) printf("gpu capture selftest: FSR 1 recording OK (%dx%d to %dx%d, equals the "
                       "pass's output, differs from nearest; %u sizes and modes named by their "
                       "blits)\n", PSP_W, PSP_H, RW, RH, 10u);
    }
#else
    fprintf(stderr, "record upscale: built without SR_VIDEOREC_SELFTEST, so the recording cell "
                    "cannot run\n");
    ok = 0;
#endif

#if defined(SR_WINDOW_SELFTEST) && defined(SR_VIDEOREC_SELFTEST)
    if (!shrink_selftest()) ok = 0;
#endif

    /* ---- the UI pass (#2151): the render notice changes no captured byte ----------------
     * With a pass that paints the whole swapchain image after the blit, the present's capture is
     * still the guest's frame byte for byte and the frame blit is the one a present without the
     * pass makes; the two captures are the same file. Removed, the pass does not run again. */
    {
        uint8_t *on = NULL, *off = NULL;
        size_t on_size = 0, off_size = 0;
        const int calls = s_test_ui_calls;
        memset(&s_last_blit, 0, sizeof(s_last_blit));
        sdl3vk_set_ui_pass(test_ui_pass);
        if (!sr_capture_arm("selftest_ui_on.ppm") || sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "ui pass: the present with the pass failed\n"); ok = 0;
        }
        sdl3vk_set_ui_pass(NULL);
        const int on_result = sr_capture_result();
        const int on_sw = s_last_blit.sw, on_sh = s_last_blit.sh, on_dx = s_last_blit.dx;
        const int on_dy = s_last_blit.dy, on_dw = s_last_blit.dw, on_dh = s_last_blit.dh;
        const VkFilter on_filter = s_last_blit.filter;
        memset(&s_last_blit, 0, sizeof(s_last_blit));
        if (!sr_capture_arm("selftest_ui_off.ppm") || sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "ui pass: the present without the pass failed\n"); ok = 0;
        }
        if (s_test_ui_calls != calls + 1) {
            fprintf(stderr, "ui pass: it ran %d times (want once with it set, never once removed)\n",
                    s_test_ui_calls - calls);
            ok = 0;
        }
        if (on_result != 1 || !cap_test_verify_ppm("selftest_ui_on.ppm", PSP_W, PSP_H)) {
            fprintf(stderr, "ui pass: the capture with the pass is not the guest's frame\n"); ok = 0;
        }
        if (sr_capture_result() != 1 || !cap_test_verify_ppm("selftest_ui_off.ppm", PSP_W, PSP_H)) {
            fprintf(stderr, "ui pass: the capture without the pass is not the guest's frame\n"); ok = 0;
        }
        if (s_last_blit.src == VK_NULL_HANDLE || on_sw != s_last_blit.sw || on_sh != s_last_blit.sh ||
            on_dx != s_last_blit.dx || on_dy != s_last_blit.dy || on_dw != s_last_blit.dw ||
            on_dh != s_last_blit.dh || on_filter != s_last_blit.filter) {
            fprintf(stderr, "ui pass: the frame blit changed with the pass (%dx%d to %dx%d at %d,%d "
                            "against %dx%d to %dx%d at %d,%d)\n", on_sw, on_sh, on_dw, on_dh, on_dx,
                    on_dy, s_last_blit.sw, s_last_blit.sh, s_last_blit.dw, s_last_blit.dh,
                    s_last_blit.dx, s_last_blit.dy);
            ok = 0;
        }
        on = test_read_file("selftest_ui_on.ppm", &on_size);
        off = test_read_file("selftest_ui_off.ppm", &off_size);
        if (!on || !off || on_size != off_size || memcmp(on, off, on_size) != 0) {
            fprintf(stderr, "ui pass: the captures with and without the pass differ (%zu and %zu "
                            "bytes)\n", on_size, off_size);
            ok = 0;
        }
        free(on);
        free(off);
        remove("selftest_ui_on.ppm");
        remove("selftest_ui_off.ppm");
        if (ok) printf("gpu capture selftest: UI pass present OK (capture and blit unchanged)\n");
    }

    /* ---- pause overlay (#1159): shown, repeated without an upload, never captured ------ */
    {
        int ow = 0, oh = 0, orgba = 0;
        if (sdl3vk_overlay_extent(&ow, &oh, &orgba) <= 0) {
            fprintf(stderr, "overlay: no extent for a live swapchain\n"); ok = 0;
        } else {
            const size_t opitch = (size_t)ow * 4u;
            uint8_t *opx = (uint8_t *)malloc(opitch * (size_t)oh);
            if (!opx) {
                fprintf(stderr, "overlay: out of memory\n"); ok = 0;
            } else {
                for (size_t i = 0; i < opitch * (size_t)oh; i++) opx[i] = (uint8_t)(i * 7u);
                if (!sr_capture_arm("selftest_overlay.ppm")) {
                    fprintf(stderr, "overlay: capture arm refused\n"); ok = 0;
                }
                int first = overlay_test_show(NULL, 0);
                if (first != 2) {
                    fprintf(stderr, "overlay: a present before any image returned %d (expected 2)\n", first);
                    ok = 0;
                }
                int shown = overlay_test_show(opx, (int)opitch);
                int again = overlay_test_show(NULL, 0);
                if (shown != 1 || again != 1) {
                    fprintf(stderr, "overlay: presents returned %d, %d (expected 1, 1)\n", shown, again);
                    ok = 0;
                }
                if (sr_capture_result() != 0) {
                    fprintf(stderr, "overlay: an overlay present serviced the capture\n"); ok = 0;
                }
                sr_capture_cancel();
                FILE *f = fopen("selftest_overlay.ppm", "rb");
                if (f) { fclose(f); fprintf(stderr, "overlay: capture file must not exist\n"); ok = 0; }
                free(opx);
            }
            sdl3vk_overlay_release();
        }
    }

    /* ---- the swapchain pair a surface offers (#4545) --------------------------------------
     * create_swapchain is driven with surface-format lists the test gives, answered with the
     * query's count and VK_INCOMPLETE rules (surface_formats_query). It takes only a pair the
     * whole presenter draws into, and on that swapchain the pause overlay is shown (its extent,
     * in the format's channel order, and two presents) and the HUD is copied from a surface in the
     * same channel order. A list that grew between the count and the read is read again, so a
     * UNORM pair appended after an sRGB or an unusable prefix is the one taken. With nothing
     * usable, with a surface that does not allow TRANSFER_DST, or with a list that grows on every
     * read and holds no UNORM pair in the part read, no swapchain is asked for: the renderer is
     * terminal with one named line, and the pause caller is told (-1), never left waiting on a
     * menu it cannot see; the first two mark the display unsupported, the third does not. A pick
     * the real surface does not offer is checked, but its live half is skipped (said on stdout).
     * The real list is put back at the end, and the swapchain made from it is the pair init took.
     * The seam exists only in the selftest build (SR_VIDEOREC_SELFTEST). */
#ifdef SR_VIDEOREC_SELFTEST
    {
#define SURF_PAIR(f, c) { (VkFormat)(f), (VkColorSpaceKHR)(c) }
        static const VkSurfaceFormatKHR only_srgb[] = { SURF_PAIR(43, 0), SURF_PAIR(50, 0) };
        static const VkSurfaceFormatKHR rgba_bgra[] = { SURF_PAIR(37, 0), SURF_PAIR(44, 0) };
        static const VkSurfaceFormatKHR srgb_rgba[] = { SURF_PAIR(50, 0), SURF_PAIR(37, 0) };
        static const VkSurfaceFormatKHR unknown_first[] = {
            SURF_PAIR(1000156000, 0), SURF_PAIR(9, 0), SURF_PAIR(41, 0), SURF_PAIR(97, 0),
            SURF_PAIR(64, 0), SURF_PAIR(50, 0) };
        static const VkSurfaceFormatKHR wide_cs[] = {
            SURF_PAIR(44, 1000104002), SURF_PAIR(44, 1000104008), SURF_PAIR(44, 1000104001),
            SURF_PAIR(50, 0) };
        /* Lists whose last entry is missed by the first count (it was added while the list was
         * read): a UNORM pair after an sRGB prefix, and after an unusable one. */
        static const VkSurfaceFormatKHR grew_after_srgb[] = { SURF_PAIR(50, 0), SURF_PAIR(44, 0) };
        static const VkSurfaceFormatKHR grew_after_10bit[] = { SURF_PAIR(64, 0), SURF_PAIR(44, 0) };
        static const VkSurfaceFormatKHR unorm_then_srgb[] = { SURF_PAIR(44, 0), SURF_PAIR(50, 0) };
        static const VkSurfaceFormatKHR only_10bit[] = { SURF_PAIR(64, 0) };
        /* 40 pairs, the usable one last: past the 32 the presenter once read. */
        static VkSurfaceFormatKHR long_list[40];
        for (int i = 0; i < 40; i++) {
            long_list[i].format = VK_FORMAT_A2B10G10R10_UNORM_PACK32;
            long_list[i].colorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
        }
        long_list[39].format = VK_FORMAT_B8G8R8A8_SRGB;
#undef SURF_PAIR
        /* The pair init took from the real list, which the end of the block expects back. */
        const VkFormat init_fmt = s_swap_fmt;
        const VkColorSpaceKHR init_cs = s_swap_color_space;
        const struct {
            const char *what;
            const VkSurfaceFormatKHR *list;
            uint32_t n, grow, lag;   /* the next `lag` counts miss the last `grow` entries */
            int want, complete;
            uint32_t counts;         /* count queries the read makes */
        } scases[] = {
            { "only sRGB formats", only_srgb, 2, 0, 0, 1, 1, 1 },
            { "BGRA before RGBA", rgba_bgra, 2, 0, 0, 1, 1, 1 },
            { "RGBA UNORM before BGRA sRGB", srgb_rgba, 2, 0, 0, 1, 1, 1 },
            { "unknown, single-channel, integer and wide formats first", unknown_first, 6, 0, 0,
              5, 1, 1 },
            { "wide-gamut and HDR colour spaces", wide_cs, 4, 0, 0, 3, 1, 1 },
            { "a UNORM pair added after an sRGB prefix while the list was read", grew_after_srgb,
              2, 1, 1, 1, 1, 2 },
            { "a UNORM pair added after an unusable prefix while the list was read",
              grew_after_10bit, 2, 1, 1, 1, 1, 2 },
            { "a list that grows on every read, a UNORM pair in the part read", unorm_then_srgb,
              2, 1, 1000, 0, 0, SURFACE_FORMAT_READS },
            { "40 pairs, the usable one last", long_list, 40, 0, 0, 39, 1, 1 },
        };
        const int saved_mode = s_hud_enabled;
        for (size_t c = 0; c < sizeof scases / sizeof scases[0]; c++) {
            const char *what = scases[c].what;
            s_test_surface_pairs = scases[c].list;
            s_test_surface_pair_n = scases[c].n;
            s_test_surface_pair_grow = scases[c].grow;
            s_test_surface_pair_lag = scases[c].lag;
            s_test_surface_counts = 0;
            s_test_surface_pick.complete = -1;
            const int made = create_swapchain();
            s_test_surface_pairs = NULL;
            s_test_surface_pair_grow = 0;
            s_test_surface_pair_lag = 0;
            const VkSurfaceFormatKHR want = scases[c].list[scases[c].want];
            if (s_test_surface_pick.index != scases[c].want ||
                s_test_surface_pick.format != (int)want.format ||
                s_test_surface_pick.color_space != (int)want.colorSpace ||
                s_test_surface_pick.complete != scases[c].complete ||
                s_test_surface_counts != scases[c].counts) {
                fprintf(stderr, "surface pair: %s: picked entry %d (%d/%d, list complete %d) after "
                                "%u count(s); want entry %d (%d/%d, complete %d) after %u\n", what,
                        s_test_surface_pick.index, s_test_surface_pick.format,
                        s_test_surface_pick.color_space, s_test_surface_pick.complete,
                        (unsigned)s_test_surface_counts, scases[c].want, (int)want.format,
                        (int)want.colorSpace, scases[c].complete, (unsigned)scases[c].counts);
                ok = 0;
                continue;
            }
            if (!s_test_surface_pick.made) {
                if (made || sdl3vk_renderer_terminal()) {
                    fprintf(stderr, "surface pair: %s: an unmade pick returned %d, terminal %d\n",
                            what, made, sdl3vk_renderer_terminal());
                    ok = 0;
                }
                printf("gpu capture selftest: surface pair '%s': pick OK; live half SKIP (this "
                       "surface does not offer %d/%d)\n", what, (int)want.format,
                       (int)want.colorSpace);
                continue;
            }
            int want_rgba = -1;
            (void)sdl3vk_swap_format_order((int)want.format, &want_rgba, NULL);
            int ow = 0, oh = 0, orgba = -1;
            if (!made || s_swap_fmt != want.format || s_swap_color_space != want.colorSpace ||
                sdl3vk_overlay_extent(&ow, &oh, &orgba) != 1 || orgba != want_rgba) {
                fprintf(stderr, "surface pair: %s: made %d, swapchain %d/%d, overlay extent %dx%d "
                                "order %d (want %d/%d, order %d)\n", what, made, (int)s_swap_fmt,
                        (int)s_swap_color_space, ow, oh, orgba, (int)want.format,
                        (int)want.colorSpace, want_rgba);
                ok = 0;
                continue;
            }
            const size_t opitch = (size_t)ow * 4u;
            uint8_t *opx = (uint8_t *)malloc(opitch * (size_t)oh);
            if (!opx) {
                fprintf(stderr, "surface pair: %s: out of memory\n", what); ok = 0;
                continue;
            }
            for (size_t i = 0; i < opitch * (size_t)oh; i++) opx[i] = (uint8_t)(i * 5u);
            const int shown = overlay_test_show(opx, (int)opitch);
            const int again = overlay_test_show(NULL, 0);
            free(opx);
            sdl3vk_overlay_release();
            hud_set_mode(SDL3VK_HUD_PERF);
            const unsigned before = s_hud_last.copies;
            const int game = sdl3vk_present_rgba(px);
            const SDL_PixelFormat hud_fmt = s_hud_surf ? s_hud_surf->format : SDL_PIXELFORMAT_UNKNOWN;
            hud_set_mode(saved_mode);
            const SDL_PixelFormat want_hud = want_rgba ? SDL_PIXELFORMAT_RGBA32
                                                       : SDL_PIXELFORMAT_BGRA32;
            if (shown != 1 || again != 1 || game != 1 || s_hud_last.copies != before + 1u ||
                hud_fmt != want_hud) {
                fprintf(stderr, "surface pair: %s: overlay presents %d, %d (want 1, 1), game "
                                "present %d, HUD copies %u (want 1) from SDL format 0x%x (want "
                                "0x%x)\n", what, shown, again, game, s_hud_last.copies - before,
                        (unsigned)hud_fmt, (unsigned)want_hud);
                ok = 0;
                continue;
            }
            printf("gpu capture selftest: surface pair '%s': %d/%d taken; pause overlay and HUD "
                   "shown\n", what, (int)want.format, (int)want.colorSpace);
        }
        /* No swapchain is asked for: terminal, named in one line, the swapchain kept as it was;
         * the pause caller is told. Only a 10-bit format, or a surface without TRANSFER_DST
         * usage (pick 99: no format list is read), is a display the presenter cannot use; a list
         * that grows on every read with only sRGB in the part read is not decided at all. */
        const struct {
            const char *what;
            const VkSurfaceFormatKHR *list;   /* NULL: the real list */
            uint32_t n, grow, lag;
            VkImageUsageFlags usage;          /* nonzero: the surface's usages ANDed with it */
            int pick, display;
            uint32_t counts;
        } rcases[] = {
            { "only a 10-bit format", only_10bit, 1, 0, 0, 0, -2, 1, 1 },
            { "a surface without TRANSFER_DST usage", NULL, 0, 0, 0,
              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, 99, 1, 0 },
            { "a list that grows on every read, only sRGB in the part read", grew_after_srgb, 2,
              1, 1000, 0, -3, 0, SURFACE_FORMAT_READS },
        };
        for (size_t c = 0; c < sizeof rcases / sizeof rcases[0]; c++) {
            const int saved_reported = s_terminal_reported;
            const unsigned saved_lines = s_terminal_lines;
            const VkFormat kept = s_swap_fmt;
            const unsigned creates = s_test_swap_creates;
            s_terminal_reported = 0;
            s_terminal_lines = 0;
            s_test_surface_pick.index = 99;
            s_test_surface_counts = 0;
            s_test_surface_pairs = rcases[c].list;
            s_test_surface_pair_n = rcases[c].n;
            s_test_surface_pair_grow = rcases[c].grow;
            s_test_surface_pair_lag = rcases[c].lag;
            s_test_surface_usage_mask = rcases[c].usage;
            const int made = create_swapchain();
            s_test_surface_pairs = NULL;
            s_test_surface_pair_grow = 0;
            s_test_surface_pair_lag = 0;
            s_test_surface_usage_mask = 0;
            const int terminal = sdl3vk_renderer_terminal();
            const int display = sdl3vk_display_unsupported();
            const int extent = sdl3vk_overlay_extent(NULL, NULL, NULL);
            const int overlay = overlay_test_show(NULL, 0);
            if (made || s_test_surface_pick.index != rcases[c].pick || !terminal ||
                s_terminal_lines != 1u || !s_terminal_reported || display != rcases[c].display ||
                s_test_surface_counts != rcases[c].counts || s_test_swap_creates != creates ||
                s_swap_fmt != kept || extent != -1 || overlay != -1) {
                fprintf(stderr, "surface pair: %s: made %d, pick %d, terminal %d in %u line(s), "
                                "display unsupported %d, %u count(s), %u swapchain creation(s), "
                                "swapchain format %d (was %d), overlay extent %d and present %d "
                                "(want 0, %d, 1 in 1, %d, %u, 0, unchanged, -1, -1)\n",
                        rcases[c].what, made, s_test_surface_pick.index, terminal,
                        s_terminal_lines, display, (unsigned)s_test_surface_counts,
                        s_test_swap_creates - creates, (int)s_swap_fmt, (int)kept, extent,
                        overlay, rcases[c].pick, rcases[c].display, (unsigned)rcases[c].counts);
                ok = 0;
            }
            /* Only the list that would not hold still is unsettled, and kept for gui.c. */
            if (sdl3vk_display_unsettled() != (rcases[c].pick == -3)) {
                fprintf(stderr, "surface pair: %s: display unsettled %d (want %d)\n",
                        rcases[c].what, sdl3vk_display_unsettled(), rcases[c].pick == -3);
                ok = 0;
            }
            s_renderer_terminal = 0;
            s_display_unsupported = 0;
            s_display_unsettled = 0;
            s_terminal_reported = saved_reported;
            s_terminal_lines = saved_lines;
        }
        /* The real list again: the pair init took from it, whichever of the four that was. */
        {
            const int made = create_swapchain();
            if (!made || !s_test_surface_pick.made || !s_test_surface_pick.complete ||
                s_swap_fmt != init_fmt || s_swap_color_space != init_cs) {
                fprintf(stderr, "surface pair: the real surface gave made %d, %d/%d, complete %d "
                                "(init took %d/%d)\n", made, (int)s_swap_fmt,
                        (int)s_swap_color_space, s_test_surface_pick.complete, (int)init_fmt,
                        (int)init_cs);
                ok = 0;
            }
        }
    }
#endif

    /* ---- cancel: an armed capture never serviced reports "nothing attempted" --------- */
    if (!sr_capture_arm("selftest_cancel.ppm")) {
        fprintf(stderr, "cancel: arm refused\n"); ok = 0;
    }
    sr_capture_cancel();
    if (sr_capture_result() != 0) {
        fprintf(stderr, "cancel: result %d (expected 0)\n", sr_capture_result());
        ok = 0;
    }
    {
        FILE *f = fopen("selftest_cancel.ppm", "rb");
        if (f) { fclose(f); fprintf(stderr, "cancel: file must not exist\n"); ok = 0; }
    }

    /* ---- GPU render-target path (R8G8B8A8, same 480x272 region) --------------------- */
    CapTestImage gpu;
    if (!cap_test_image_create(&gpu, PSP_W, PSP_H) || !cap_test_image_upload(&gpu)) {
        fprintf(stderr, "gpu: image setup failed\n"); ok = 0;
    } else {
        if (!sr_capture_arm("selftest_gpu.ppm")) {
            fprintf(stderr, "gpu: capture arm refused\n"); ok = 0;
        }
        if (sdl3vk_present_image_ex((void *)gpu.img, PSP_W, PSP_H) != 1) {
            fprintf(stderr, "gpu: present failed\n"); ok = 0;
        }
        if (sr_capture_result() != 1) {
            fprintf(stderr, "gpu: capture result %d (expected 1)\n", sr_capture_result());
            ok = 0;
        }
        if (strcmp(sr_capture_source_label(), "gpu-render-target") != 0) {
            fprintf(stderr, "gpu: source label '%s'\n", sr_capture_source_label());
            ok = 0;
        }
        if (!cap_test_verify_ppm("selftest_gpu.ppm", PSP_W, PSP_H)) {
            fprintf(stderr, "gpu: PPM bytes wrong (BGRA/RGBA handling, pitch, or truncation)\n");
            ok = 0;
        }
        remove("selftest_gpu.ppm");
        cap_test_image_destroy(&gpu);
    }

    /* ---- scaled GPU path: a larger source exercises row pitch and buffer growth ------ */
    CapTestImage big;
    if (!cap_test_image_create(&big, 960, 544) || !cap_test_image_upload(&big)) {
        fprintf(stderr, "scaled: image setup failed\n"); ok = 0;
    } else {
        if (!sr_capture_arm("selftest_scaled.ppm")) {
            fprintf(stderr, "scaled: capture arm refused\n"); ok = 0;
        }
        if (sdl3vk_present_image_ex((void *)big.img, 960, 544) != 1) {
            fprintf(stderr, "scaled: present failed\n"); ok = 0;
        }
        if (sr_capture_result() != 1) {
            fprintf(stderr, "scaled: capture result %d (expected 1)\n", sr_capture_result());
            ok = 0;
        }
        if (!cap_test_verify_ppm("selftest_scaled.ppm", 960, 544)) {
            fprintf(stderr, "scaled: PPM bytes wrong (pitch or truncation)\n"); ok = 0;
        }
        remove("selftest_scaled.ppm");
        /* The returned picture determines both the caps and the width
         * used to undo the wings, even on a present without an upload. */
        {
            const OskHitMap upload = { .field = 41, .cell = { [10] = {12, 84, 52, 108} } };
            const Sdl3VkShowPass saved = s_show_pass;
            s_keyboard_test_picture = big.img;
            sdl3vk_set_show_pass(keyboard_test_show);
            sdl3vk_set_text_area_rows(224, PSP_H);
            sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
            if (sdl3vk_present_keyboard(px, PSP_W, &upload) != 1 || s_keyboard.hits.field ||
                s_keyboard.upload_width || sdl3vk_present_held() != 1 || !s_keyboard.width ||
                s_keyboard.upload_width != 640 || s_keyboard.hits.field != 42 ||
                osk_hit_cell(&s_keyboard.hits, 22, 84) != 10) {
                fprintf(stderr, "scaled: keys did not follow the replacement image\n");
                ok = 0;
            }
            sdl3vk_set_text_area_rows(0, 0);
            sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
            sdl3vk_set_show_pass(saved);
            s_keyboard_test_picture = VK_NULL_HANDLE;
        }
        /* A region no image can have is refused before anything is recorded: an armed capture
         * fails, nothing reaches the validation layer, and the next present is shown. */
        {
            static const int bad[][2] = { { 0, 544 }, { 960, 0 }, { -4, 544 }, { 960, -1 } };
            const int errors_before = sdl3vk_validation_error_count();
            for (size_t i = 0; i < 2u * (sizeof bad / sizeof bad[0]); i++) {
                const int w = bad[i / 2u][0], h = bad[i / 2u][1], arm = (int)(i & 1u);
                const int armed = !arm || sr_capture_arm("selftest_bad_region.ppm");
                const int got = sdl3vk_present_image_ex((void *)big.img, w, h);
                const int capture = arm ? sr_capture_result() : -1;
                if (!armed || got != -1 || capture != -1) {
                    fprintf(stderr, "scaled: a %dx%d region%s gave present %d capture %d (want -1, "
                                    "-1)\n", w, h, arm ? " with a capture armed" : "", got, capture);
                    ok = 0;
                }
                remove("selftest_bad_region.ppm");
            }
            const int shown = sdl3vk_present_image_ex((void *)big.img, 960, 544);
            /* That present carries no capture, so nothing waited for it: the image it read
             * is destroyed below only once every frame has finished. */
            const int finished = wait_all_present_frames();
            if (shown != 1 || !finished || sdl3vk_renderer_terminal() ||
                sdl3vk_validation_error_count() != errors_before) {
                fprintf(stderr, "scaled: after the refused regions the present gave %d, finished %d, "
                                "terminal %d, %d validation error(s)\n", shown, finished,
                        sdl3vk_renderer_terminal(),
                        sdl3vk_validation_error_count() - errors_before);
                ok = 0;
            }
        }
        cap_test_image_destroy(&big);
    }

    /* ---- picture probe at a 4x render scale (#1296) ---------------------------------
     * The probe's readback is not waited for or scanned inside the present: the present
     * returns with the probe in flight and no result, a file capture can be armed and
     * published for the next present, and the probe's own pixels (not the newer frame's)
     * give the result once its fence has signalled. Its buffer comes from the same picker
     * as the readback memory cells above. */
    CapTestImage dark;
    if (!cap_test_image_create(&dark, 2048, 1088) || !cap_test_image_upload_dark(&dark, 8u)) {
        fprintf(stderr, "probe: image setup failed\n"); ok = 0;
    } else {
        uint32_t b = 0u;
        if (!sr_capture_arm_probe()) {
            fprintf(stderr, "probe: arm refused\n"); ok = 0;
        }
        if (sdl3vk_present_image_ex((void *)dark.img, 2048, 1088) != 1) {
            fprintf(stderr, "probe: present failed\n"); ok = 0;
        }
        if (!sr_capture_probe_in_flight() || sr_capture_probe_take(&b)) {
            fprintf(stderr, "probe: the present must return with the probe in flight and no "
                            "result (no fence wait or scan inside the present)\n");
            ok = 0;
        }
        if (sr_capture_arm_probe()) {
            fprintf(stderr, "probe: a second probe must be refused while one is in flight\n");
            ok = 0;
            sr_capture_cancel();
        }
        if (!s_probe.buf || s_probe.buf == s_cap.buf) {
            fprintf(stderr, "probe: the probe must read back into its own buffer\n"); ok = 0;
        } else {
            /* The memory type wiring: the probe buffer took the picker's choice. */
            VkPhysicalDeviceMemoryProperties mp;
            vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
            VkMemoryRequirements mr;
            vkGetBufferMemoryRequirements(s_dev, s_probe.buf, &mr);
            uint32_t flags[VK_MAX_MEMORY_TYPES];
            for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
                flags[i] = (uint32_t)mp.memoryTypes[i].propertyFlags;
            uint32_t want = cap_pick_mem_type(flags, mp.memoryTypeCount, mr.memoryTypeBits, NULL);
            if (want == UINT32_MAX || s_probe.mem_flags != flags[want]) {
                fprintf(stderr, "probe: the probe buffer must use the readback memory picker\n");
                ok = 0;
            }
        }
        CapTestImage pat;
        if (!cap_test_image_create(&pat, PSP_W, PSP_H) || !cap_test_image_upload(&pat)) {
            fprintf(stderr, "probe: pattern image setup failed\n"); ok = 0;
        } else {
            if (!sr_capture_arm("selftest_after_probe.ppm")) {
                fprintf(stderr, "probe: a file capture must be accepted while a probe is in "
                                "flight\n");
                ok = 0;
            }
            if (sdl3vk_present_image_ex((void *)pat.img, PSP_W, PSP_H) != 1 ||
                sr_capture_result() != 1 ||
                !cap_test_verify_ppm("selftest_after_probe.ppm", PSP_W, PSP_H)) {
                fprintf(stderr, "probe: the file capture after a probe must be exact\n"); ok = 0;
            }
            remove("selftest_after_probe.ppm");
            cap_test_image_destroy(&pat);
        }
        (void)sr_capture_probe_poll(1);
        if (sr_capture_probe_in_flight() || !sr_capture_probe_take(&b) || b != 8u) {
            fprintf(stderr, "probe: result %u (expected 8, the probe's own frame)\n", b); ok = 0;
        }

        /* The cost left once the GPU is done: invalidate and scan of a 2048x1088 dark
         * frame, the full-scan case. Reported, not asserted (host-dependent). */
        if (!sr_capture_arm_probe() ||
            sdl3vk_present_image_ex((void *)dark.img, 2048, 1088) != 1 ||
            !sdl3vk_wait_image((void *)dark.img)) {
            fprintf(stderr, "probe: timing probe setup failed\n"); ok = 0;
        }
        uint64_t t0 = SDL_GetTicksNS();
        (void)sr_capture_probe_poll(0);
        uint64_t t1 = SDL_GetTicksNS();
        if (sr_capture_probe_in_flight() || !sr_capture_probe_take(&b) || b != 8u) {
            fprintf(stderr, "probe: a completed readback must publish without waiting\n"); ok = 0;
        }
        fprintf(stderr, "probe: 2048x1088 dark frame scanned in %.3f ms (memory flags 0x%x)\n",
                (double)(t1 - t0) / 1e6, (unsigned)s_probe.mem_flags);

        /* Published before its frame slot is reused, with no blocking poll: after
         * PRESENT_FRAMES more presents the probe is no longer in flight. */
        if (!sr_capture_arm_probe() ||
            sdl3vk_present_image_ex((void *)dark.img, 2048, 1088) != 1) {
            fprintf(stderr, "probe: second probe setup failed\n"); ok = 0;
        }
        for (int i = 0; i < PRESENT_FRAMES; i++)
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "probe: present %d after the probe failed\n", i); ok = 0;
            }
        if (sr_capture_probe_in_flight() || !sr_capture_probe_take(&b) || b != 8u) {
            fprintf(stderr, "probe: not published before its frame slot was reused\n"); ok = 0;
        }

        /* A present that fails after the probe was recorded leaves no probe in flight and no
         * result, as before: the next present simply carries a new probe. */
        sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_DATE_KHR);
        if (!sr_capture_arm_probe() ||
            sdl3vk_present_image_ex((void *)dark.img, 2048, 1088) != -1 ||
            sr_capture_probe_in_flight() || sr_capture_probe_take(&b)) {
            fprintf(stderr, "probe: a failed present must leave no probe and no result\n"); ok = 0;
        }
        (void)sdl3vk_wait_image((void *)dark.img);
        cap_test_image_destroy(&dark);
    }

    /* ---- production publication path -------------------------------------------------
     * FBSNAP's build/snapshots directory is not created by the build. The capture
     * publisher owns that boundary and must create it before opening its temp sibling. */
    {
        const char *p = "build/snapshots/selftest_frame.ppm";
        cap_test_rmdir("build/snapshots");
        cap_test_rmdir("build");
        if (!sr_capture_arm(p)) {
            fprintf(stderr, "pubdir: arm refused\n"); ok = 0;
        } else {
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "pubdir: present failed\n"); ok = 0;
            }
            if (sr_capture_result() != 1) {
                fprintf(stderr, "pubdir: result=%d (expected 1)\n",
                        sr_capture_result()); ok = 0;
            }
            if (!cap_test_verify_ppm(p, PSP_W, PSP_H)) {
                fprintf(stderr, "pubdir: PPM bytes wrong\n"); ok = 0;
            }
        }
        remove(p);
        cap_test_rmdir("build/snapshots");
        cap_test_rmdir("build");
    }

    /* ---- publication failure vs present truth, then recovery -------------------------
     * A regular file blocks the requested parent directory. The frame still reached the
     * presentation engine, so only the capture fails; removing the blocker must let the
     * immediately following request succeed. */
    {
        const char *p = "blocked/selftest_x.ppm";
        FILE *f = fopen("blocked", "wb");
        if (!f) {
            fprintf(stderr, "blocked: could not create file blocker\n"); ok = 0;
        } else {
            fputc(0, f); fclose(f);
        }
        if (!sr_capture_arm(p)) {
            fprintf(stderr, "blocked: arm refused\n"); ok = 0;
        } else {
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "blocked: present must succeed despite publication failure\n"); ok = 0;
            }
            if (sr_capture_result() != -1) {
                fprintf(stderr, "blocked: result=%d (expected -1)\n",
                        sr_capture_result()); ok = 0;
            }
        }
        {
            FILE *chk = fopen(p, "rb");
            if (chk) { fclose(chk); fprintf(stderr, "blocked: file must not exist\n"); ok = 0; }
        }
        remove(p);
        remove("blocked");

        if (!sr_capture_arm(p)) {
            fprintf(stderr, "blocked-recover: arm refused\n"); ok = 0;
        } else if (sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "blocked-recover: present failed\n"); ok = 0;
        } else if (sr_capture_result() != 1 || !cap_test_verify_ppm(p, PSP_W, PSP_H)) {
            fprintf(stderr, "blocked-recover: capture did not recover\n"); ok = 0;
        }
        remove(p);
        cap_test_rmdir("blocked");
    }

    /* ---- stale-arm and rejected-arm protection --------------------------------------
     * Cancellation represents a present slot dropped by the output cap. The next present
     * must not service that old path, and a refused replacement arm must not expose the
     * previous capture's result. */
    {
        const char *p = "selftest_stale.ppm";
        if (!sr_capture_arm(p)) {
            fprintf(stderr, "stale: arm refused\n"); ok = 0;
        }
        sr_capture_cancel();
        if (sr_capture_result() != 0) {
            fprintf(stderr, "stale: cancelled result=%d\n",
                    sr_capture_result()); ok = 0;
        }
        if (sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "stale: later present failed\n"); ok = 0;
        }
        {
            FILE *chk = fopen(p, "rb");
            if (chk) { fclose(chk); fprintf(stderr, "stale: cancelled arm published\n"); ok = 0; }
        }
        remove(p);

    }

    /* ---- repeated requests ---------------------------------------------------------- */
    {
        const char *p1 = "selftest_repeat_a.ppm";
        const char *p2 = "selftest_repeat_b.ppm";
        if (!sr_capture_arm(p1)) {
            fprintf(stderr, "repeat: first arm refused\n"); ok = 0;
        }
        if (sr_capture_arm(p2)) {
            fprintf(stderr, "repeat: second arm while pending accepted\n"); ok = 0;
        }
        if (sr_capture_result() != 0) {
            fprintf(stderr, "repeat: refused arm left stale result=%d\n", sr_capture_result()); ok = 0;
        }
        if (sdl3vk_present_rgba(px) != 1 || sr_capture_result() != 1) {
            fprintf(stderr, "repeat: first capture did not complete\n"); ok = 0;
        }
        if (!cap_test_verify_ppm(p1, PSP_W, PSP_H)) {
            fprintf(stderr, "repeat: first path PPM bytes wrong\n"); ok = 0;
        }
        {
            FILE *chk = fopen(p2, "rb");
            if (chk) { fclose(chk); fprintf(stderr, "repeat: refused path published\n"); ok = 0; }
        }
        remove(p1);
        remove(p2);
    }

    /* ---- present semaphores follow the swapchain image (#1799) ----------------------
     * A present's wait on its semaphore is known to be over only once its image is acquired
     * again; no fence covers it. Frames drawn from one slot put the frame ring out of step
     * with the swapchain images, as a driver that hands images out of order does, and none of
     * them may signal a semaphore that an earlier present of another image may still be
     * waiting on: the validation layer reports that as an ERROR. */
    {
        int errors0 = sdl3vk_validation_error_count();
        for (int i = 0; i < 8 * PRESENT_FRAMES; i++) {
            s_frame_cursor = 0;
            if (sdl3vk_present_rgba(px) != 1) {
                fprintf(stderr, "present semaphores: present %d from one frame slot failed\n", i);
                ok = 0;
            }
        }
        if (sdl3vk_validation_error_count() != errors0) {
            fprintf(stderr, "present semaphores: %d validation error(s) presenting from one frame "
                            "slot (a semaphore signalled before its image was acquired again)\n",
                    sdl3vk_validation_error_count() - errors0);
            ok = 0;
        }
        /* Each image has one of its own, made with the swapchain; no slot past its images. */
        for (size_t i = 0; i < sizeof(s_swap_sem_done) / sizeof(s_swap_sem_done[0]); i++) {
            int dup = 0;
            for (size_t k = 0; k < i; k++) dup |= s_swap_sem_done[k] == s_swap_sem_done[i];
            if ((s_swap_sem_done[i] != VK_NULL_HANDLE) != (i < s_swap_n) ||
                (s_swap_sem_done[i] != VK_NULL_HANDLE && dup)) {
                fprintf(stderr, "present semaphores: slot %u of %u swapchain image(s) is wrong\n",
                        (unsigned)i, (unsigned)s_swap_n);
                ok = 0;
            }
        }
    }

    /* ---- present error recovery and disposition tests ------------------------------- */
    {
        /* Test 1: VK_SUBOPTIMAL_KHR (enqueued rebuild) */
        uint64_t sc0 = sdl3vk_swapchain_generation();
        OskHitMap caps = { .cell = { [10] = {22, 84, 62, 108} } };
        sdl3vk_set_text_area_rows(224, PSP_H);
        sdl3vk_set_text_claim(SDL3VK_TEXT_OSK);
        sdl3vk_present_fault_inject(VK_SUBOPTIMAL_KHR);
        if (sdl3vk_present_keyboard(px, PSP_W, &caps) != 1) {
            fprintf(stderr, "present fault SUBOPTIMAL: expected present success (1)\n"); ok = 0;
        }
        if (s_keyboard.width) {
            fprintf(stderr, "present fault SUBOPTIMAL: old keyboard survived rebuild\n"); ok = 0;
        }
        sdl3vk_set_text_claim(SDL3VK_TEXT_NONE);
        sdl3vk_set_text_area_rows(0, 0);
        if (sdl3vk_swapchain_generation() <= sc0) {
            fprintf(stderr, "present fault SUBOPTIMAL: expected swapchain rebuild\n"); ok = 0;
        }

        /* The enqueued present/rebuild path must still publish the capture recorded in
         * the same submission; rebuilding the swapchain cannot silently drop it. */
        sc0 = sdl3vk_swapchain_generation();
        if (!sr_capture_arm("selftest_subopt.ppm")) {
            fprintf(stderr, "present fault SUBOPTIMAL: capture arm failed\n"); ok = 0;
        }
        sdl3vk_present_fault_inject(VK_SUBOPTIMAL_KHR);
        if (sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "present fault SUBOPTIMAL capture: present failed\n"); ok = 0;
        }
        if (sdl3vk_swapchain_generation() <= sc0 || sr_capture_result() != 1) {
            fprintf(stderr, "present fault SUBOPTIMAL capture: rebuild/result invalid\n"); ok = 0;
        }
        if (!cap_test_verify_ppm("selftest_subopt.ppm", PSP_W, PSP_H)) {
            fprintf(stderr, "present fault SUBOPTIMAL capture: PPM bytes wrong\n"); ok = 0;
        }
        remove("selftest_subopt.ppm");

        /* Test 1b: a swapchain the compositor rotates (Android's turned display). A suboptimal
         * result at the extent the surface asks for keeps it; one at a changed extent replaces
         * it; and a window size change SDL reported replaces it at the next present or overlay
         * query. Desktop surfaces are not turned, so the flag is set here as create_swapchain
         * sets it for a turned surface. */
        {
            const VkExtent2D made = s_swap_ext;
            int clean = 1;
            sc0 = sdl3vk_swapchain_generation();
            s_swap_rotated_by_compositor = 1;
            sdl3vk_present_fault_inject(VK_SUBOPTIMAL_KHR);
            const int kept = sdl3vk_present_rgba(px);
            sdl3vk_present_fault_clear();
            if (kept != 1 || sdl3vk_swapchain_generation() != sc0 ||
                s_swap_ext.width != made.width || s_swap_ext.height != made.height) {
                fprintf(stderr, "rotated swapchain, suboptimal at its own extent: present=%d "
                                "(want 1), rebuilt=%d (want 0)\n", kept,
                        sdl3vk_swapchain_generation() != sc0);
                ok = clean = 0;
            }
            s_swap_want_wider_fault = 1;   /* the surface now asks for another window size */
            sdl3vk_present_fault_inject(VK_SUBOPTIMAL_KHR);
            const int replaced = sdl3vk_present_rgba(px);
            sdl3vk_present_fault_clear();
            if (replaced != 1 || sdl3vk_swapchain_generation() <= sc0 ||
                s_swap_ext.width != made.width || s_swap_ext.height != made.height) {
                fprintf(stderr, "rotated swapchain, suboptimal at a changed extent: present=%d "
                                "(want 1), rebuilt=%d (want 1)\n", replaced,
                        sdl3vk_swapchain_generation() > sc0);
                ok = clean = 0;
            }
            /* The same through the pause overlay's present. */
            int ow = 0, oh = 0, orgba = 0;
            uint32_t *opx = NULL;
            if (clean && sdl3vk_overlay_extent(&ow, &oh, &orgba) > 0 &&
                (opx = (uint32_t *)calloc((size_t)ow * (size_t)oh, 4u)) != NULL) {
                sc0 = sdl3vk_swapchain_generation();
                s_swap_rotated_by_compositor = 1;
                s_pstep_fault = PSTEP_PRESENT;
                s_pstep_fault_result = VK_SUBOPTIMAL_KHR;
                const int o_kept = overlay_test_show(opx, ow * 4);
                s_pstep_fault = PSTEP_NONE;
                const int o_same = sdl3vk_swapchain_generation() == sc0;
                s_swap_rotated_by_compositor = 1;
                s_swap_want_wider_fault = 1;
                s_pstep_fault = PSTEP_PRESENT;
                s_pstep_fault_result = VK_SUBOPTIMAL_KHR;
                const int o_new = overlay_test_show(opx, ow * 4);
                s_pstep_fault = PSTEP_NONE;
                const int o_rebuilt = sdl3vk_swapchain_generation() > sc0;
                if (o_kept != 1 || !o_same || o_new != 2 || !o_rebuilt) {
                    fprintf(stderr, "rotated swapchain, suboptimal pause overlay: present=%d (want "
                                    "1) rebuilt=%d (want 0); at a changed extent present=%d (want "
                                    "2, the swapchain replaced) rebuilt=%d (want 1)\n",
                            o_kept, !o_same, o_new, o_rebuilt);
                    ok = 0;
                }
            }
            free(opx);
            sdl3vk_overlay_release();
            /* A window size change SDL reported: rebuilt by the next present, and by an overlay
             * query, and not while the app is in the background. */
            sc0 = sdl3vk_swapchain_generation();
            s_swap_want_wider_fault = 1;   /* the window has another size than the swapchain */
            s_swapchain_resize_pending = 1;
            const int resized = sdl3vk_present_rgba(px);
            if (resized != 1 || sdl3vk_swapchain_generation() <= sc0 || s_swapchain_resize_pending) {
                fprintf(stderr, "window size change: present=%d (want 1), rebuilt=%d (want 1), "
                                "still pending=%d (want 0)\n", resized,
                        sdl3vk_swapchain_generation() > sc0, s_swapchain_resize_pending);
                ok = 0;
            }
            sc0 = sdl3vk_swapchain_generation();
            s_swap_want_wider_fault = 1;
            s_swapchain_resize_pending = 1;
            int qw = 0, qh = 0, qrgba = 0;
            const int asked = sdl3vk_overlay_extent(&qw, &qh, &qrgba);
            if (asked != 1 || sdl3vk_swapchain_generation() <= sc0 || s_swapchain_resize_pending) {
                fprintf(stderr, "window size change: overlay query=%d (want 1), rebuilt=%d (want "
                                "1), still pending=%d (want 0)\n", asked,
                        sdl3vk_swapchain_generation() > sc0, s_swapchain_resize_pending);
                ok = 0;
            }
            sdl3vk_overlay_release();
            s_swapchain_resize_pending = 0;
            s_swap_rotated_by_compositor = 0;
        }
        if (!resize_late_surface_selftest(px)) ok = 0;

        /* Test 2: VK_ERROR_OUT_OF_DATE_KHR (enqueued present / stale swapchain) */
        sc0 = sdl3vk_swapchain_generation();
        uint64_t sem0 = sdl3vk_frame_semaphore_generation();
        if (!sr_capture_arm("selftest_ood.ppm")) {
            fprintf(stderr, "present fault OOD: arm failed\n"); ok = 0;
        }
        sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_DATE_KHR);
        if (sdl3vk_present_rgba(px) != -1) {
            fprintf(stderr, "present fault OOD: expected present failure (-1)\n"); ok = 0;
        }
        if (sr_capture_result() != -1) {
            fprintf(stderr, "present fault OOD: capture result must fail (-1)\n"); ok = 0;
        }
        if (sdl3vk_swapchain_generation() <= sc0) {
            fprintf(stderr, "present fault OOD: expected swapchain rebuild\n"); ok = 0;
        }
        if (sdl3vk_frame_semaphore_generation() != sem0) {
            fprintf(stderr, "present fault OOD: enqueued present must NOT recreate semaphore\n"); ok = 0;
        }

        /* Test 3: VK_ERROR_OUT_OF_HOST_MEMORY (unenqueued hard error / semaphore recovery).
         * The image the failed present held stays acquired until the swapchain is rebuilt
         * (#1377), so the failure rebuilds it. */
        sem0 = sdl3vk_frame_semaphore_generation();
        sc0 = sdl3vk_swapchain_generation();
        if (!sr_capture_arm("selftest_oom.ppm")) {
            fprintf(stderr, "present fault OOM: arm failed\n"); ok = 0;
        }
        sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_HOST_MEMORY);
        if (sdl3vk_present_rgba(px) != -1) {
            fprintf(stderr, "present fault OOM: expected present failure (-1)\n"); ok = 0;
        }
        if (sr_capture_result() != -1) {
            fprintf(stderr, "present fault OOM: capture result must fail (-1)\n"); ok = 0;
        }
        if (sdl3vk_frame_semaphore_generation() <= sem0) {
            fprintf(stderr, "present fault OOM: expected frame semaphore recovery/recreation\n"); ok = 0;
        }
        if (sdl3vk_swapchain_generation() <= sc0 || sdl3vk_renderer_terminal()) {
            fprintf(stderr, "present fault OOM: the still-acquired image must be handed back by a "
                            "swapchain rebuild\n"); ok = 0;
        }

        /* Verify frame slot recovery: next normal present must succeed cleanly without validation errors */
        if (sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "present recovery: post-OOM normal present failed\n"); ok = 0;
        }
        /* More unenqueued presents in a row than the swapchain has images: without the rebuild
         * every one would keep an image and the next acquire would wait forever. */
        for (uint32_t k = 0; ok && k <= s_swap_n; k++) {
            sdl3vk_present_fault_inject(VK_ERROR_OUT_OF_HOST_MEMORY);
            if (sdl3vk_present_rgba(px) != -1 || sdl3vk_renderer_terminal()) {
                fprintf(stderr, "present fault OOM: repeated failure %u was not recovered\n", (unsigned)k);
                ok = 0;
            }
        }
        if (ok && sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "present recovery: present after repeated OOM failures failed\n"); ok = 0;
        }

    }

    /* A swapchain replacement with a frame still in flight waits until the old swapchain's
     * images are unused before destroying it; with validation on, destroying it earlier is
     * VUID-vkDestroySwapchainKHR-swapchain-01282. A failed wait keeps the swapchain (#1377). */
    {
        int in_flight = 0, after = 0;
        for (int i = 0; i < PRESENT_FRAMES; i++) in_flight += s_frame[i].submitted;
        uint64_t sc0 = sdl3vk_swapchain_generation();
        if (!create_swapchain() || sdl3vk_swapchain_generation() <= sc0) {
            fprintf(stderr, "swapchain: replacement failed\n"); ok = 0;
        }
        for (int i = 0; i < PRESENT_FRAMES; i++) after += s_frame[i].submitted;
        if (in_flight == 0 || after != 0) {
            fprintf(stderr, "swapchain: replacement with %d frame(s) in flight left %d unwaited\n",
                    in_flight, after);
            ok = 0;
        }

        if (sdl3vk_present_rgba(px) != 1) {
            fprintf(stderr, "swapchain: present before the failed wait failed\n"); ok = 0;
        }
        VkSwapchainKHR kept = s_swap;
        /* A minimized window (a 0x0 surface) keeps the swapchain without waiting for the frames
         * or the queue: an armed queue-idle fault is never reached, the frame in flight stays
         * in flight and the renderer goes on. */
        {
            int before = 0, still = 0;
            for (int i = 0; i < PRESENT_FRAMES; i++) before += s_frame[i].submitted;
            sc0 = sdl3vk_swapchain_generation();
            s_swap_extent_zero_fault = 1;
            s_idle_fault_result = VK_ERROR_DEVICE_LOST;
            const int made = create_swapchain();
            const int idle_waited = s_idle_fault_result == VK_SUCCESS;
            s_idle_fault_result = VK_SUCCESS;
            s_swap_extent_zero_fault = 0;
            for (int i = 0; i < PRESENT_FRAMES; i++) still += s_frame[i].submitted;
            if (made || s_swap != kept || sdl3vk_swapchain_generation() != sc0 ||
                sdl3vk_renderer_terminal() || idle_waited || before == 0 || still != before) {
                fprintf(stderr, "swapchain: a minimized window's rebuild made %d, waited the "
                                "queue %d, left %d of %d frame(s) in flight, terminal %d (want "
                                "0, 0, all, 0)\n", made, idle_waited, still, before,
                        sdl3vk_renderer_terminal());
                ok = 0;
            }
            s_renderer_terminal = 0;
        }
        sc0 = sdl3vk_swapchain_generation();
        s_idle_fault_result = VK_ERROR_DEVICE_LOST;
        if (create_swapchain() || s_swap != kept || sdl3vk_swapchain_generation() != sc0 ||
            !sdl3vk_renderer_terminal() || s_idle_fault_result != VK_SUCCESS) {
            fprintf(stderr, "swapchain: a failed queue-idle wait must keep the swapchain and "
                            "make the renderer terminal\n");
            ok = 0;
        }
    }

    /* Test 4: a quit consumed by a present is not lost. The present path drains the
     * event queue every frame, so a window close almost always lands there; the
     * process-exit decision is made later by sdl3vk_poll(). */
    {
        s_renderer_terminal = 0;
        create_swapchain();
        SDL_Event quit_ev;
        SDL_zero(quit_ev);
        quit_ev.type = SDL_EVENT_QUIT;
        if (!SDL_PushEvent(&quit_ev)) {
            fprintf(stderr, "quit: SDL_PushEvent failed: %s\n", SDL_GetError()); ok = 0;
        }
        (void)sdl3vk_present_rgba(px);
        if (sdl3vk_poll() != 0) {
            fprintf(stderr, "quit: a quit consumed by a present was lost; sdl3vk_poll() still reports alive\n");
            ok = 0;
        }
        s_quit_requested = 0;
    }

    if (!sdl3vk_present_pacing_selftest()) ok = 0;
    if (!sdl3vk_low_latency_selftest()) ok = 0;
#ifdef SR_VIDEOREC_SELFTEST
    if (!sdl3vk_hdr_selftest()) ok = 0;
#endif
    if (!sdl3vk_present_completed_selftest()) ok = 0;

    int errors = sdl3vk_validation_error_count();
    if (errors != 0) {
        fprintf(stderr, "validation: %d ERROR-severity messages; expected 0\n", errors);
        ok = 0;
    }
    sdl3vk_shutdown();
    sdl3vk_shutdown();   /* after a full run (swapchain, overlay, capture, prescale): a no-op */
    errors = sdl3vk_validation_error_count();
    if (errors != 0) {
        fprintf(stderr, "validation: %d ERROR-severity teardown messages; expected 0\n", errors);
        ok = 0;
    }
    if (lifecycle_live_objects() != 0) {
        fprintf(stderr, "shutdown: %d object(s) alive after a full run\n", lifecycle_live_objects());
        ok = 0;
    }
    if (surface_failed) {
        fprintf(stderr, "gpu capture selftest: the window-surface cases failed (above)\n");
        ok = 0;
    }
    if (display_failed) {
        fprintf(stderr, "gpu capture selftest: the unsupported-display cases failed (above)\n");
        ok = 0;
    }
    if (!ok) return 1;
    puts("gpu capture selftest: OK");
    return 0;
}

/* Runs the body from a scratch working directory of this process beneath SR_SELFTEST_BUILD_ROOT, so
 * copies side by side share no file (#6359). Its relative paths (the FBSNAP default build/snapshots,
 * the selftest_*.ppm frames, the input-profile fixtures) resolve against the working directory, so
 * they land in scratch, never in the checkout's build/ or its root. The original working directory is
 * restored on every path. */
int sdl3vk_capture_selftest(void) {
    char scratch_rel[400];
    char original[1024];
    char scratch[1024];
    snprintf(scratch_rel, sizeof scratch_rel, "%s/gpu_capture_selftest.%lu", SR_SELFTEST_BUILD_ROOT,
             nk_platform_process_id());
    if (!nk_platform_absolute_path(".", original, sizeof original) ||
        !nk_platform_mkdir_p(scratch_rel) ||
        !nk_platform_absolute_path(scratch_rel, scratch, sizeof scratch)) {
        fprintf(stderr, "gpu capture selftest: cannot prepare scratch directory '%s'\n",
                scratch_rel);
        return 1;
    }
    if (SDL3VK_TEST_CHDIR(scratch) != 0) {
        fprintf(stderr, "gpu capture selftest: cannot enter scratch directory '%s'\n", scratch);
        return 1;
    }
    int rc = sdl3vk_capture_selftest_body(original);
    if (SDL3VK_TEST_CHDIR(original) != 0) {
        fprintf(stderr, "gpu capture selftest: cannot restore working directory '%s'\n", original);
        return 1;
    }
    (void)cap_test_rmdir(scratch);   /* stays while a file of a failed run is in it */
    return rc;
}
