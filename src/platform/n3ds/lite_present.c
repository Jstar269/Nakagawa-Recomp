// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
#include <3ds.h>
#include "lite_frame.h"
#include "../../rt/recomp.h"
#include "../../rt/gpu_sdl3vk/ge_gpu.h"

void nk_lite_frame_presented(uint64_t started_ticks, uint64_t completed_ticks);
void nk_lite_exit_reason(const char *reason, int failure);

_Static_assert(KEY_A == 1 && KEY_B == 2 && KEY_SELECT == 4 && KEY_START == 8 &&
               KEY_DRIGHT == 16 && KEY_DLEFT == 32 && KEY_DUP == 64 && KEY_DDOWN == 128 &&
               KEY_R == 256 && KEY_L == 512 && KEY_X == 1024 && KEY_Y == 2048,
               "lite_frame.h HID key order must match libctru");

static int s_gfx, s_hid, s_ready, s_quit, s_immediate;
static uint64_t s_poll_ns;
static NkLitePad s_pad = { .lx = 128, .ly = 128 };

typedef enum { LITE_GUEST_QUIT, LITE_OS_QUIT, LITE_FAILURE } LiteStop;

static void lite_quit(const char *reason, LiteStop mode) {
    if (!s_quit || mode == LITE_FAILURE) {
        s_quit = 1;
        nk_lite_exit_reason(reason, mode == LITE_FAILURE);
    }
    s_immediate |= mode != LITE_GUEST_QUIT;
    if (!s_immediate) (void)sr_exit_request_stop_due();
}

static int lite_top_buffer(uint8_t **buffer) {
    u16 width, height;
    *buffer = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &width, &height);
    return *buffer && width == NK_LITE_HEIGHT && height == NK_LITE_WIDTH &&
           gfxGetScreenFormat(GFX_TOP) == GSP_BGR8_OES;
}

void gui_init(const char *title) {
    (void)title;
    if (s_ready || s_quit) return;
    memset(&s_pad, 0, sizeof s_pad);
    s_pad.lx = s_pad.ly = 128;
    if (R_FAILED(hidInit())) {
        lite_quit("LITE_HID_INIT_FAILED", LITE_FAILURE);
        return;
    }
    s_hid = 1;
    gfxInit(GSP_BGR8_OES, GSP_RGB565_OES, false);
    s_gfx = 1;
    uint8_t *buffer;
    if (!lite_top_buffer(&buffer)) {
        lite_quit("LITE_TOP_FRAMEBUFFER_UNAVAILABLE", LITE_FAILURE);
        gui_shutdown();
        return;
    }
    s_ready = 1;
    fprintf(stderr, "LITE_PRESENTER top=400x240 BGR8 picture=400x226 no pause presenter\n");
}

void gui_shutdown(void) {
    s_ready = 0;
    if (s_gfx) { gfxExit(); s_gfx = 0; }
    if (s_hid) { hidExit(); s_hid = 0; }
}

void gui_pump(void) {
    if (!s_ready || s_quit) return;
    if (!aptMainLoop()) {
        lite_quit("LITE_APT_EXIT", LITE_OS_QUIT);
        return;
    }
    hidScanInput();
    circlePosition circle;
    hidCircleRead(&circle);
    int chord = nk_lite_pad_sample(&s_pad, hidKeysHeld(), hidKeysDown(), circle.dx, circle.dy);
    s_poll_ns = sched_host_now_ns();
    if (chord) lite_quit("LITE_START_SELECT_EXIT", LITE_GUEST_QUIT);
}

int gui_on(void) { return s_ready; }
int gui_interactive(void) { return s_ready; }
int gui_quit_requested(void) { return s_quit; }
int gui_stop_requested(void) { return s_quit && (s_immediate || sr_exit_request_stop_due()); }
int gui_pad_present(void) { return s_ready && s_hid; }
uint32_t gui_buttons(void) { return s_pad.held | s_pad.presses; }
uint32_t gui_consume_button_pulses(void) { return nk_lite_take_presses(&s_pad.presses); }
uint32_t gui_pad_pulses_take(void) { return nk_lite_take_presses(&s_pad.osk_presses); }
uint64_t gui_input_poll_ns(void) { return s_poll_ns; }
int gui_stick_dead_zone(void) { return 0; }
void gui_analog(uint8_t *lx, uint8_t *ly) {
    if (lx) *lx = s_pad.lx;
    if (ly) *ly = s_pad.ly;
}

/* The previous screen buffer can still belong to GSP after the swap. Wait
 * only while the public API reports a pending screen configuration. */
static int lite_wait_for_display(void) {
    while (gspIsPresentPending(GSP_SCREEN_TOP)) {
        if (!aptMainLoop()) { lite_quit("LITE_APT_EXIT", LITE_OS_QUIT); return 0; }
        gspWaitForVBlank();
    }
    return 1;
}

static int lite_submit(uint8_t *buffer, uint64_t *completed) {
    if (R_FAILED(GSPGPU_FlushDataCache(buffer, NK_LITE_SCREEN_BYTES))) {
        lite_quit("LITE_FRAME_CACHE_FLUSH_FAILED", LITE_FAILURE);
        return 0;
    }
    gfxScreenSwapBuffers(GFX_TOP, false);
    if (!lite_wait_for_display()) return 0;
    *completed = svcGetSystemTick();
    return 1;
}

static int lite_display_readable(uint32_t address, uint32_t bytes) {
    if (!bytes || !g_mem) return 0;
    uint32_t phys = SR_PHYS(address);
    uint32_t limit;
    if (phys - SR_VRAM_CPU_BASE < GEGPU_VRAM_BYTES) limit = SR_VRAM_CPU_BASE + GEGPU_VRAM_BYTES;
    else if (phys - SR_RAM_BASE < SR_GUEST_RAM_SIZE) limit = SR_RAM_BASE + SR_GUEST_RAM_SIZE;
    else return 0;
    return bytes <= limit - phys && sr_guest_span_readable_current(address, bytes);
}

int gui_present(uint32_t address, int format, uint32_t stride) {
    if (!s_ready || s_quit) return 0;
    const uint64_t started = svcGetSystemTick();
    uint32_t bytes = nk_lite_frame_bytes((unsigned)format, stride);
    if (!lite_display_readable(address, bytes)) {
        lite_quit("LITE_FRAME_GUEST_SPAN_INVALID", LITE_FAILURE);
        return 0;
    }
    if (!lite_wait_for_display()) return 0;
    uint8_t *buffer;
    if (!lite_top_buffer(&buffer)) {
        lite_quit("LITE_TOP_FRAMEBUFFER_UNAVAILABLE", LITE_FAILURE);
        return 0;
    }
    return nk_lite_present_pixels(SR_HOST(address), bytes, (unsigned)format, stride,
            buffer, NK_LITE_SCREEN_BYTES, started, lite_submit, nk_lite_frame_presented);
}

/* Software GE writes the guest backing directly. Its per-flip GPU texture
 * budget does not exist on this presenter. */
void gegpu_note_guest_flip(void) {}

int gegpu_sync_guest_fb(const GeGpuFbDescriptor *desc) {
    SrGuestRectSpan rect;
    if (!desc || desc->format > 3 || !desc->width || !desc->height ||
        desc->stride < desc->width || desc->stride > GEGPU_FB_MAX_STRIDE ||
        desc->height > GEGPU_FB_MAX_HEIGHT ||
        !sr_guest_rect_geometry(desc->addr, 0, 0, desc->stride, desc->width, desc->height,
                                desc->format == 3 ? 4 : 2, &rect) ||
        !lite_display_readable(desc->addr, rect.total_bytes)) {
        fprintf(stderr, "LITE_SNAPSHOT_GUEST_FRAMEBUFFER_INVALID\n");
        return GEGPU_SYNC_FAILED;
    }
    return GEGPU_SYNC_NO_TARGET;
}

int gui_guest_memory_channel_install(void) {
    const char *name = getenv("SR_GUEST_MEMORY_CHANNEL");
    if (!name || !*name) return 1;
    lite_quit("LITE_GUEST_MEMORY_CHANNEL_UNAVAILABLE", LITE_FAILURE);
    return 0;
}
int gui_headless_acceptance_requested(void) {
    const char *value = getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES");
    return value && *value;
}
int gui_headless_acceptance_ready(void) {
    if (gui_headless_acceptance_requested()) lite_quit("LITE_HEADLESS_ACCEPTANCE_UNAVAILABLE", LITE_FAILURE);
    return 0;
}
int gui_headless_acceptance_complete(void) { return 0; }
uint32_t gui_headless_acceptance_presented_frames(void) { return 0; }
int gui_pause_presenter(void) { return 0; }
int gui_pause_busy_reason(void) { return SR_PAUSE_REFUSED_NO_PRESENTER; }
void gui_pause_enter(void) { fprintf(stderr, "LITE_PAUSE_PRESENTER_UNAVAILABLE\n"); }
SrPauseFrame gui_pause_frame(void) { return SR_PAUSE_FRAME_RESUME; }
void gui_pause_leave(void) {}
void gui_ace_vblank(uint32_t vcount) {
    (void)vcount;
    lite_quit("LITE_ACE_PRESENTATION_UNAVAILABLE", LITE_FAILURE);
}
