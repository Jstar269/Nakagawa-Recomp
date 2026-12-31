// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
#include <3ds.h>
#include <inttypes.h>
#include "lite_frame.h"
#include "../../rt/hle_internal.h"  /* active scanout at the guest flip, including display-off */

#include "lite_log.h"

void nk_lite_vblank(void *arg);
void nk_lite_suspend(void);

_Static_assert(KEY_A == 1 && KEY_B == 2 && KEY_SELECT == 4 && KEY_START == 8 &&
               KEY_DRIGHT == 16 && KEY_DLEFT == 32 && KEY_DUP == 64 && KEY_DDOWN == 128 &&
               KEY_R == 256 && KEY_L == 512 && KEY_X == 1024 && KEY_Y == 2048,
               "lite_frame.h HID key order must match libctru");

static int s_gfx, s_hid, s_ready, s_quit, s_immediate;
static uint64_t s_poll_ns;
static NkLitePad s_pad = { .lx = 128, .ly = 128 };
static unsigned s_probe_frame;
static bool s_present_queued;
static aptHookCookie s_display_hook;
static int s_display_hooked;

static const struct { uint32_t bit; const char *name; } s_hid_buttons[] = {
    { KEY_A, "A" }, { KEY_B, "B" }, { KEY_SELECT, "SELECT" }, { KEY_START, "START" },
    { KEY_DRIGHT, "DRIGHT" }, { KEY_DLEFT, "DLEFT" }, { KEY_DUP, "DUP" }, { KEY_DDOWN, "DDOWN" },
    { KEY_R, "R" }, { KEY_L, "L" }, { KEY_X, "X" }, { KEY_Y, "Y" },
    { KEY_ZL, "ZL" }, { KEY_ZR, "ZR" },
};
enum { LITE_HID_EVENTS = sizeof s_hid_buttons / sizeof s_hid_buttons[0] + 2 };
static struct {
    const char *event;
    uint32_t raw, mapped, held;
    uint8_t lx, ly;
} s_hid_events[LITE_HID_EVENTS];
static unsigned s_hid_count;
static uint32_t s_seen_buttons;
static int s_seen_circle, s_seen_chord;

static void lite_hid_event(const char *event, uint32_t raw, uint32_t held) {
    if (s_hid_count >= LITE_HID_EVENTS) return;
    unsigned index = s_hid_count++;
    s_hid_events[index].event = event;
    s_hid_events[index].raw = raw;
    s_hid_events[index].mapped = nk_lite_buttons(raw);
    s_hid_events[index].held = held;
    s_hid_events[index].lx = s_pad.lx;
    s_hid_events[index].ly = s_pad.ly;
}

void nk_lite_hid_report(void) {
    for (unsigned i = 0; i < s_hid_count; ++i)
        fprintf(stderr, "LITE_HID event=%s hid_bit=%08" PRIx32 " psp_bit=%08" PRIx32
                " hid_held=%08" PRIx32 " psp_held=%08" PRIx32 " lx=%u ly=%u\n",
                s_hid_events[i].event, s_hid_events[i].raw, s_hid_events[i].mapped,
                s_hid_events[i].held, nk_lite_buttons(s_hid_events[i].held),
                (unsigned)s_hid_events[i].lx, (unsigned)s_hid_events[i].ly);
}

static void lite_apt_hook(APT_HookType event, void *arg) {
    (void)arg;
    if (event == APTHOOK_ONRESTORE || event == APTHOOK_ONWAKEUP) nk_lite_suspend();
}
static int s_early_varied;

typedef enum { LITE_GUEST_QUIT, LITE_OS_QUIT, LITE_FAILURE } LiteStop;

static void lite_quit(const char *reason, LiteStop mode) {
    if (!s_quit || mode == LITE_FAILURE) {
        s_quit = 1;
        if (mode == LITE_FAILURE) fprintf(stderr, "LITE_PRESENTER_FAILURE reason=%s\n", reason);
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

static void lite_complete_present(void) {
    if (!s_present_queued) return;
    s_present_queued = false;
    nk_lite_frame_retired();
}

static void lite_poll_present(void) {
    if (s_present_queued && !gspIsPresentPending(GSP_SCREEN_TOP))
        lite_complete_present();
}

#ifdef SR_LITE_TITLE_DISC_ID
#define LITE_PANEL_TITLE SR_LITE_TITLE_DISC_ID
#else
#define LITE_PANEL_TITLE "GU Cube (PSPSDK sample)"
#endif

/* The bottom screen has no game picture. It says what is running, which button
 * is which and how to quit. Drawn once, before the first frame. */
static void lite_show_panel(void) {
    consoleInit(GFX_BOTTOM, NULL);
    printf("Nakagawa Lite (Experimental)\n%.39s\n\n", LITE_PANEL_TITLE);
    printf("New 3DS         PSP\n"
           "B               Cross\n"
           "A               Circle\n"
           "Y               Square\n"
           "X               Triangle\n"
           "L, R            L, R\n"
           "+Control Pad    Directional buttons\n"
           "Circle Pad      Analog stick\n\n"
           "To quit, press START + SELECT together.\n"
           "Sound is off in this build.\n");
    gfxFlushBuffers();
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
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
    lite_show_panel();
    gspSetEventCallback(GSPGPU_EVENT_VBlank0, nk_lite_vblank, NULL, false);
    aptHook(&s_display_hook, lite_apt_hook, NULL);
    s_display_hooked = 1;
    s_ready = 1;
    fprintf(stderr, "LITE_PRESENTER top=400x240 BGR8 picture=400x226 no pause presenter\n");
}

void gui_shutdown(void) {
    /* Check the final queued swap before releasing GSP. A quit must not wait
     * for a swap just to include it in the journal. */
    if (s_gfx && !s_immediate) lite_poll_present();
    s_present_queued = false;
    s_ready = 0;
    if (s_display_hooked) {
        aptUnhook(&s_display_hook);
        gspSetEventCallback(GSPGPU_EVENT_VBlank0, NULL, NULL, false);
        s_display_hooked = 0;
    }
    if (s_gfx) { gfxExit(); s_gfx = 0; }
    if (s_hid) { hidExit(); s_hid = 0; }
}

int nk_lite_gfx_active(void) { return s_gfx; }

/* Lite draws no utility dialogs. A person holds the device, so a question they cannot see gets
 * No, never the game's default button (dialog_ui.h). */
int gui_dialog_host(void) { return sr_dialog_ui_host_undrawn(s_ready); }

/* Nor for the runtime's own in-game messages (recomp.h): each is said on stderr instead. */
void gui_toast(const char *head, const char *text) {
    fprintf(stderr, "TOAST: not shown (this window draws no in-game message): %s: %s\n",
            head ? head : "", text ? text : "");
}

void nk_lite_poll_pad(void) {
    if (!s_ready || s_quit) return;
    hidScanInput();
    circlePosition circle;
    hidCircleRead(&circle);
    uint32_t held = hidKeysHeld(), down = hidKeysDown();
    int chord = nk_lite_pad_sample(&s_pad, held, down, circle.dx, circle.dy);
    const uint32_t unseen = (held | down) & ~s_seen_buttons;
    if (unseen) {
        for (unsigned i = 0; i < sizeof s_hid_buttons / sizeof s_hid_buttons[0]; ++i) {
            if (unseen & s_hid_buttons[i].bit)
                lite_hid_event(s_hid_buttons[i].name, s_hid_buttons[i].bit, held);
        }
        s_seen_buttons |= unseen;
    }
    if (!s_seen_circle && (circle.dx <= -16 || circle.dx >= 16 ||
                           circle.dy <= -16 || circle.dy >= 16)) {
        s_seen_circle = 1;
        lite_hid_event("circle_pad", 0, held);
    }
    if (chord && !s_seen_chord) {
        s_seen_chord = 1;
        lite_hid_event("exit_chord", KEY_START | KEY_SELECT, held);
    }
    s_poll_ns = sched_host_now_ns();
    if (chord) lite_quit("LITE_START_SELECT_EXIT", LITE_GUEST_QUIT);
}

void gui_pump(void) {
#ifdef SR_LITE_TITLE_DISC_ID
    nk_lite_log_checkpoint();
#endif
    if (!s_ready || s_quit) return;
    if (!aptMainLoop()) {
        lite_quit("LITE_APT_EXIT", LITE_OS_QUIT);
        return;
    }
    lite_poll_present();
    /* The virtual controller latch owns the poll in deterministic runs. */
    if (!sched_clock_deterministic()) nk_lite_poll_pad();
}

int gui_on(void) { return s_ready; }
/* The 3DS screen is always one the presenter draws into: no display is refused (#4545). */
int gui_display_refused(void) { return 0; }
/* The 3DS screen is always there to draw into: no window is refused (#5083). */
int gui_window_refused(void) { return 0; }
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

/* GSP applies a queued swap at the next top-screen VBlank, and the buffer it
 * replaces stays on screen until then. So the next frame waits, before it
 * writes that buffer, only while the public API reports the swap pending. A
 * frame that took longer than one 3DS refresh never waits here. */
static int lite_wait_for_display(void) {
    if (!gspIsPresentPending(GSP_SCREEN_TOP)) {
        lite_complete_present();
        return 1;
    }
    const uint64_t started = svcGetSystemTick();
    do {
        if (!aptMainLoop()) {
            fprintf(stderr, "LITE_FB_SKIP reason=apt_closed_during_present\n");
            lite_quit("LITE_APT_EXIT", LITE_OS_QUIT);
            return 0;
        }
        gspWaitForVBlank();
    } while (gspIsPresentPending(GSP_SCREEN_TOP));
    nk_lite_display_waited(svcGetSystemTick() - started);
    lite_complete_present();
    return 1;
}

static int lite_submit(uint8_t *buffer, uint64_t *completed) {
    if (R_FAILED(GSPGPU_FlushDataCache(buffer, NK_LITE_SCREEN_BYTES))) {
        lite_quit("LITE_FRAME_CACHE_FLUSH_FAILED", LITE_FAILURE);
        return 0;
    }
    /* Accept the queued swap now. Record its retirement only after observing
     * GSP clear the pending flag. */
    gfxScreenSwapBuffers(GFX_TOP, false);
    s_present_queued = true;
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

static void lite_probe_accepted(const uint8_t *screen, uint32_t address, int format, uint32_t stride) {
    unsigned frame = ++s_probe_frame;
    if (frame != 60 && (frame > 8 || s_early_varied)) return;
    NkLitePixelSample sample = nk_lite_sample_top(screen);
    if (frame == 1 || frame == 60 || sample.different) {
        fprintf(stderr, "LITE_SCANOUT frame=%u accepted=1 guest_configured=%d address=0x%08" PRIx32
                " format=%d stride=%" PRIu32 " grid=16x9_picture_centres"
                " nonblack=%u different_from_first=%u fnv1a32_bgr=%08" PRIx32 "\n",
                frame, s_display_configured, address, format, stride,
                sample.nonblack, sample.different, sample.hash);
    }
    if (sample.different) s_early_varied = 1;
}

int gui_present(uint32_t address, int format, uint32_t stride) {
    if (!s_ready || s_quit) return 0;
    const uint64_t started = svcGetSystemTick();
    uint32_t bytes = nk_lite_frame_bytes((unsigned)format, stride);
    if (!lite_display_readable(address, bytes)) {
        fprintf(stderr, "LITE_FB_SKIP reason=invalid_span address=0x%08" PRIx32
                " format=%d stride=%" PRIu32 " bytes=%" PRIu32 "\n", address, format, stride, bytes);
        lite_quit("LITE_FRAME_GUEST_SPAN_INVALID", LITE_FAILURE);
        return 0;
    }
    if (!lite_wait_for_display()) return 0;
    uint8_t *buffer;
    if (!lite_top_buffer(&buffer)) {
        lite_quit("LITE_TOP_FRAMEBUFFER_UNAVAILABLE", LITE_FAILURE);
        return 0;
    }
    int accepted = nk_lite_present_pixels(SR_HOST(address), bytes, (unsigned)format, stride,
            buffer, NK_LITE_SCREEN_BYTES, started, lite_submit, nk_lite_frame_queued);
    if (accepted && s_probe_frame < 60) lite_probe_accepted(buffer, address, format, stride);
    return accepted;
}

/* Called after the guest's immediate or latched descriptor becomes active,
 * before display_present_frame skips a null address. */
void gegpu_note_guest_flip(void) {
    static int first_seen, blank_seen, unavailable_seen;
    if (!first_seen) {
        fprintf(stderr, "LITE_FB_DESCRIPTOR source=first_active_guest_flip vcount=%" PRIu32
                " address=0x%08" PRIx32 " format=%" PRId32 " stride=%" PRId32 "\n",
                s_vcount, s_display_active.addr, s_display_active.fmt, s_display_active.stride);
        first_seen = 1;
    }
    if (!s_display_active.addr && !blank_seen) {
        fprintf(stderr, "LITE_FB_SKIP reason=guest_disabled_scanout vcount=%" PRIu32 "\n", s_vcount);
        blank_seen = 1;
    } else if ((!s_ready || s_quit) && !unavailable_seen) {
        fprintf(stderr, "LITE_FB_SKIP reason=%s vcount=%" PRIu32 "\n",
                s_quit ? "stopping" : "presenter_not_ready", s_vcount);
        unavailable_seen = 1;
    }
}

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
/* Lite draws with the 3DS's own memory; there is no graphics device to lose. */
unsigned gui_graphics_losses(const char **last) {
    if (last) *last = "";
    return 0u;
}
int gui_pause_presenter(void) { return 0; }
int gui_pause_busy_reason(void) { return SR_PAUSE_REFUSED_NO_PRESENTER; }
/* Lite draws no system dialog, so none ever waits to be shown. */
int gui_present_again(uint32_t address, int format, uint32_t stride) {
    (void)address;
    (void)format;
    (void)stride;
    return 0;
}
void gui_pause_enter(void) { fprintf(stderr, "LITE_PAUSE_PRESENTER_UNAVAILABLE\n"); }
SrPauseFrame gui_pause_frame(void) { return SR_PAUSE_FRAME_RESUME; }
void gui_pause_leave(void) {}
int gui_running_menu_open(SrPauseSource source) { (void)source; return 0; }
void gui_running_menu_frame(void) {}
void gui_ace_vblank(uint32_t vcount) {
    (void)vcount;
    lite_quit("LITE_ACE_PRESENTATION_UNAVAILABLE", LITE_FAILURE);
}
