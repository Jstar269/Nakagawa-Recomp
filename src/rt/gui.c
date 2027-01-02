// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.

/* The game's window: presents the PSP framebuffer each frame and feeds keyboard and gamepad
 * input to sceCtrl, so the recompiled game runs like a normal app (watch the intro, press START,
 * play). gui_init() picks the presenter, gui_present() paces and shows a frame, and the
 * gui_pause_* functions run the pause overlay.
 *
 * The default presenter is SDL3 + Vulkan (src/rt/gpu_sdl3vk), which owns the window and ALL input
 * devices: the SDL3 gamepad subsystem plus an SDL keyboard fallback. gui.c
 * forwards that state to the runtime. When SR_VIDEO=gdi selects the legacy Win32/GDI window
 * (a top-level window + a 32-bit DIB the PSP framebuffer is converted into each frame), input
 * falls back to a keyboard-only GetAsyncKeyState mapping; controllers on that debug path are not
 * supported (no XInput/DirectInput dependency).
 * SR_VIDEO=offscreen is an explicit host-memory sink for headless bring-up: it converts validated
 * guest frames without initializing SDL video, creating a window, or claiming a presentable
 * Vulkan surface, and it provides no live input device.
 *
 * The SDL3/Vulkan presenter is host-neutral and is the only presenter on a host without
 * Win32/GDI: everything GDI-shaped (the window class, the DIB, GetAsyncKeyState, the message
 * pump) is behind _WIN32, and a host without it gets the SDL3 path or, if that cannot
 * initialise, a reported refusal (no window, s_on == 0) rather than a fabricated one. */

#define _CRT_SECURE_NO_WARNINGS
#include "recomp.h"
#include "sr_coro.h"         /* window calls from a guest thread run on the thread's own stack */
#include "../core/nk_display_size.h"
#include "../core/nk_shared_helpers.h"
#include "gpu_sdl3vk/sdl3vk.h"
#include "fbcap.h"
#include "fbcap_policy.h"     /* the texture dump's folder (sr_texdump_folder_for_run) */
#include "videorec.h"         /* video recording: the CPU presenters hand over their frame */
#include "osk_overlay.h"        /* the in-window keyboard: keys in, the frame drawn over */
#include "osk_overlay_paint.h"
#include "dialog_ui.h"          /* the in-window message dialog and save list: keys in, drawn by the UI pass */
#include "ace.h"             /* Ace Mode: crisp keyboard; refused by the acceptance checkpoint */
#include "picture_controls.h" /* brightness, contrast, saturation, gamma and glow (SR_PICTURE) */
#include "cheats.h"          /* the user's cheats: read at start, their marker drawn (#2639) */
#include "replay_checkpoint.h" /* save states: F2, and who paces the run (#2146) */
#include "../ui/nk_ui_text.h"  /* the words drawn over the game (#2953) */
#include "ge_shared.h"       /* the software renderer's twin rows (#2050) and the VRAM viewer's
                                decoders (#314) */
#ifdef SR_SDL3VK
#include "gpu_sdl3vk/ge_gpu.h"
#include "gpu_sdl3vk/ace_smooth.h" /* Ace Mode's in-between frames */
#include "gpu_sdl3vk/ace_hud.h"    /* ... and the HUD mask and depth they read */
#include "gpu_sdl3vk/ace_ui.h"     /* Ace Mode's in-game UI: notice, readout, crisp keyboard, dialogs */
#include "gpu_sdl3vk/fsr1_pass.h"  /* the presentation upscaler (SR_PRESENT_UPSCALE) */
#include "gpu_sdl3vk/anime4k_pass.h" /* the movie upscaler (SR_MOVIE_UPSCALE) */
#include "nk_platform.h"           /* the system's Reduce motion, and SR_UI_ROOT in UTF-8 */
#include "nk_ui_image.h"           /* an achievement toast's badge picture (#1316) */
#include "nk_ui_text.h"            /* the Render scale row's sentences (#3391) */
#endif
#ifdef SR_SDL3VK
#include "nk_ui_theme.h"         /* the pause overlay's scrim token */
#endif
#if defined(SR_SDL3VK) && !defined(SR_GUI_PRESENT_SELFTEST)
#include "overlay/overlay_host.h" /* the pause overlay's pages (C9c) */
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_render.h>
/* The per-user data folder the launcher named (hle_host.c): the player's badge folder is in it. */
void flash0_user_data_root(char *dst, size_t capacity);
#endif
#ifdef SR_GUI_PRESENT_SELFTEST
#include "overlay/nk_overlay.h"  /* the pause display rows' actions and pacing choices */
#ifdef SR_SDL3VK
#include "overlay/overlay_host.h" /* the VRAM page's window, which the selftest supplies */
bool nk_overlay_system_choice(const char *choice, bool system);
#endif
#endif
#ifdef _WIN32
#include <windows.h>
#endif
#include <SDL3/SDL_timer.h>
#include <SDL3/SDL_video.h>
#ifdef SR_SDL3VK
#include <SDL3/SDL_events.h>
#include <SDL3/SDL_render.h>     /* the pause without its menu: its notice (#3403) */
#include <SDL3/SDL_messagebox.h> /* a dialog the window cannot draw (gui_dialog_box_show) */
#endif
#include <stdint.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#define PSP_W NK_PSP_DISPLAY_WIDTH
#define PSP_H NK_PSP_DISPLAY_HEIGHT
#define PSP_SCANOUT_RATE_NUMERATOR 60000ull
#define PSP_SCANOUT_RATE_DENOMINATOR 1001ull
#define PSP_SCANOUT_PERIOD_NS \
    ((PSP_SCANOUT_RATE_DENOMINATOR * 1000000000ull + PSP_SCANOUT_RATE_NUMERATOR / 2u) / \
     PSP_SCANOUT_RATE_NUMERATOR)

enum {
    PRESENT_CAP_ENV_UNRESOLVED = -1,
    PRESENT_CAP_SCANOUT = -2
};

/* gui-present-selftest exercises the host present pacing below, the run recorder
 * and, with the SDL3 presenter, the input and quit hand-off after Ace Mode's held present
 * (gui_ace_vblank): the events that present reads must reach the game's input state before
 * its controller sample, and a closed window must request quit. That hand-off and the input
 * state it fills (SR_GUI_INPUT_PATH) run against the sdl3vk and runtime stubs in the selftest
 * block at the end of this file; each stub the test does not expect to be called fails it. So do
 * smooth motion's show pass and what gui_present does for Ace Mode after its presents, against a
 * stubbed renderer, and the repeat of a picture for a dialog, against a stubbed gui_present. Upscaler startup and its registered passes run against the FSR API boundary
 * too, so a missing refusal callback cannot leave the preset silently selected (#2150).
 * The presenters themselves need guest memory, the scheduler, perf telemetry and the Vulkan
 * backend, so they stay out of that binary: a pacing regression must not depend on a stubbed
 * presenter. */
#if !defined(SR_GUI_PRESENT_SELFTEST) || defined(SR_SDL3VK)
#define SR_GUI_INPUT_PATH 1
#endif
#if defined(SR_GUI_INPUT_PATH) || defined(_WIN32)
static int      s_on = 0;
static int      s_offscreen = 0;        /* explicit host-memory presenter for headless bring-up */
#endif
#ifdef SR_GUI_INPUT_PATH
#ifdef SR_SDL3VK
static int      s_sdl3 = 0;            /* SDL3+Vulkan presenter active (src/rt/gpu_sdl3vk) */
static AceBetween *s_ace_smooth;       /* Ace Mode's in-between frames, when smooth motion is on */
static Fsr1Pass *s_fsr1;               /* the presentation upscaler, when SR_PRESENT_UPSCALE=fsr1 */
#ifndef SR_GUI_PRESENT_SELFTEST
static int s_gpu_ge_up;                /* the GE's Vulkan renderer runs (gegpu_init) */
#endif
static Fsr1Pass *s_fsr1_rec;           /* its own instance for the recording (#2138), made at the
                                          first recorded present */
static int s_fsr1_rec_failed;          /* that instance could not be made: said once, not retried */
/* The movie upscaler (SR_MOVIE_UPSCALE) for CPU-presented frames and the GE frames the renderer
 * finds to be movie frames (#2111): Anime4K's CNN stages, then FSR 1 to the exact size. The window
 * and the recording each own a set, as for the presentation upscaler. */
typedef struct {
    Anime4kPass *anime4k;
    Fsr1Pass *fsr1;
    int failed;                        /* the set could not be made: said once, not retried */
    unsigned long long presents;       /* presents it made, said at shutdown */
    unsigned long long anime4k_presents;  /* of those, the ones Anime4K's stages made */
    unsigned long long ge_presents;    /* of those, GE movie frames (SDL3VK_FRAME_MOVIE) */
} MovieUpscale;
static int s_movie_mode;               /* MOVIE_UPSCALE_* */
static MovieUpscale s_movie, s_movie_rec;
#endif
static uint32_t s_buttons = 0;
/* The host clock (sched_host_now_ns) at the last poll that set s_buttons and the stick: the
 * input-latency measure's start (ace.h). Host-side only. */
static uint64_t s_input_poll_ns;
static uint8_t  s_lx = 128, s_ly = 128;   /* live left-stick (0..255, 128=centre), latched each present */
static int      s_stick_dead_zone = 0;     /* the input profile's stick dead zone in centred counts,
                                              latched with the stick; 0 without an SDL3 presenter */
static int      s_pad_present = 0;         /* a controller is currently connected */
/* What a picture of the title's counts towards (gui_present_flip): the acceptance checkpoint's
 * frames, and the fallback frame-pacing deadline. */
static int      s_headless_accept_requested;
static int      s_headless_accept_ready;
static int      s_headless_accept_complete;
static uint32_t s_headless_accept_target;
static uint32_t s_headless_accept_presented;
static uint64_t s_last_ns;
#endif /* SR_GUI_INPUT_PATH */
#ifndef SR_GUI_PRESENT_SELFTEST
#if defined(SR_SDL3VK) || defined(_WIN32)
static bool     s_foreground_request_issued;
#endif
static uint64_t s_offscreen_frames;
static int      s_headless_accept_parsed;
static int      s_headless_accept_invalid;
static int      s_headless_accept_ace;   /* refused: an Ace Mode run (ace.h) */
static int      s_headless_accept_timing;   /* refused: a timing package is active (ace.h) */
/* The framebuffer the guest last had displayed: a pause freezes its current contents. */
static struct { uint32_t addr; int fmt; uint32_t stride; int valid; } s_shown_fb;
#endif /* !SR_GUI_PRESENT_SELFTEST */
/* The GDI window and the frame copy it shows: the selftest opens the window too (hidden), to run
 * what draws on it and takes its keys. */
#ifdef _WIN32
static HWND     s_hwnd;
static BITMAPINFO s_bmi;
#endif
#if !defined(SR_GUI_PRESENT_SELFTEST) || defined(_WIN32)
static uint32_t *s_px;                 /* PSP_W*PSP_H BGRA for every presenter, including offscreen */
#endif
/* ---- the picture controls (SR_PICTURE, #2580, docs/ENHANCEMENT_CONTRACT.md 10.30) --------------
 * The Vulkan presenter applies them to what its window shows. Here they are applied to a copy of the
 * frame for the GDI window and for the still picture under the pause menu, so opening the menu does
 * not change the colours. The frame itself goes on to captures and recordings as it is. */
#if defined(SR_SDL3VK) || defined(_WIN32)
static int          s_picture_on;
static PictureTerms s_picture_terms;

/* Reads SR_PICTURE, which acts only in an Enhanced or Ace run. A value it cannot take is named and
 * leaves the picture as the game drew it. */
static void gui_picture_init(void) {
    const char *value = getenv("SR_PICTURE");
    PictureControls c;
    char why[128];
    if (!picture_parse(value, &c, why, sizeof(why)))
        fprintf(stderr, "gui_init: SR_PICTURE refused: %s; the picture stays as the game draws it\n", why);
    if (!picture_is_neutral(&c) && !g_ace_on) {
        fprintf(stderr, "gui_init: SR_PICTURE ignored: it is an Enhanced part (SR_ACE)\n");
        picture_parse(NULL, &c, why, sizeof(why));
    }
    s_picture_on = !picture_is_neutral(&c);
#ifdef SR_SDL3VK
    sdl3vk_set_picture(&c);
#endif
    if (!s_picture_on) return;
    s_picture_terms = picture_terms(&c);
    fprintf(stderr, "gui_init: picture controls on: brightness %d%%, contrast %d%%, saturation %d%%, gamma "
                    "%d.%02d, glow %d%% (the window only; captures and recordings hold the guest's frame)\n",
            c.brightness, c.contrast, c.saturation, c.gamma / 100, c.gamma % 100, c.glow);
}

/* The PSP_W x PSP_H frame `px` as the window shows it: `px` itself with neutral controls. */
static const uint32_t *gui_picture_px(const uint32_t *px) {
    static uint32_t shown[PSP_W * PSP_H], grid[2 * PICTURE_GRID_CELLS];
    if (!s_picture_on) return px;
    picture_apply(&s_picture_terms, px, shown, PSP_W, PSP_H, grid);
    return shown;
}
#endif

static uint64_t s_present_next_ns;      /* host output cap; never delays guest execution */
static int      s_present_cap = PRESENT_CAP_ENV_UNRESOLVED;

/* ---- the runtime's own short messages (recomp.h gui_toast; #4850, #4948, #4939) --------------
 * Any thread queues one; the SDL3/Vulkan presenter takes the oldest before a present when no
 * toast is showing and the player has no message of its own waiting (gui_runtime_toast_begin),
 * and shows it in the player's toast for 3 s from its first shown picture. Four wait at most: a fifth passes over the oldest,
 * which is said. A message no window will show is said on stderr instead, one TOAST: line each. */
#ifdef SR_SDL3VK
#define GUI_TOAST_QUEUE_MAX 4u
#define GUI_TOAST_HEAD_MAX 48u
#define GUI_TOAST_TEXT_MAX 192u
typedef struct {
    char head[GUI_TOAST_HEAD_MAX];
    char text[GUI_TOAST_TEXT_MAX];
} GuiToast;
static GuiToast s_gui_toasts[GUI_TOAST_QUEUE_MAX];
static unsigned s_gui_toast_first, s_gui_toast_count;
static atomic_flag s_gui_toast_lock = ATOMIC_FLAG_INIT;
/* Set under the queue lock when the presenter can no longer accept messages. */
static char s_gui_toast_why[256];

static void gui_toast_lock(void) {
    while (atomic_flag_test_and_set_explicit(&s_gui_toast_lock, memory_order_acquire)) {
    }
}

static void gui_toast_unlock(void) {
    atomic_flag_clear_explicit(&s_gui_toast_lock, memory_order_release);
}

/* The oldest waiting message into head and text: 1, or 0 when none waits. */
static int gui_toast_take(char *head, size_t head_size, char *text, size_t text_size) {
    int taken = 0;
    gui_toast_lock();
    if (s_gui_toast_count) {
        const GuiToast *t = &s_gui_toasts[s_gui_toast_first];
        snprintf(head, head_size, "%s", t->head);
        snprintf(text, text_size, "%s", t->text);
        s_gui_toast_first = (s_gui_toast_first + 1u) % GUI_TOAST_QUEUE_MAX;
        s_gui_toast_count--;
        taken = 1;
    }
    gui_toast_unlock();
    return taken;
}

/* Close before draining so producers cannot add a message behind the drain. The first
 * reason remains valid for any producer that has just released the lock. */
static void gui_toast_close(const char *why) {
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    gui_toast_lock();
    if (!s_gui_toast_why[0]) snprintf(s_gui_toast_why, sizeof s_gui_toast_why, "%s", why);
    gui_toast_unlock();
    while (gui_toast_take(head, sizeof head, text, sizeof text))
        fprintf(stderr, "TOAST: not shown (%s): %s: %s\n", s_gui_toast_why, head, text);
}

/* Called under the queue lock so refusal and enqueue are one decision. */
static const char *gui_toast_refusal(void) {
    if (s_gui_toast_why[0]) return s_gui_toast_why;
#ifndef SR_GUI_PRESENT_SELFTEST
    if (!s_on || !s_sdl3 || s_offscreen) return "this window draws no in-game message";
#endif
    return NULL;
}
#endif /* SR_SDL3VK */

/* The HLE dialog renderer's fixture links this file with the HLE selftest, which keeps its own. */
#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
void gui_toast(const char *head, const char *text) {
    if (!head) head = "";
    if (!text) text = "";
#ifdef SR_SDL3VK
    GuiToast passed_over;
    int passed = 0;
    gui_toast_lock();
    const char *why = gui_toast_refusal();
    if (why) {
        gui_toast_unlock();
        fprintf(stderr, "TOAST: not shown (%s): %s: %s\n", why, head, text);
        return;
    }
    if (s_gui_toast_count == GUI_TOAST_QUEUE_MAX) {
        passed_over = s_gui_toasts[s_gui_toast_first];
        passed = 1;
        s_gui_toast_first = (s_gui_toast_first + 1u) % GUI_TOAST_QUEUE_MAX;
        s_gui_toast_count--;
    }
    GuiToast *t = &s_gui_toasts[(s_gui_toast_first + s_gui_toast_count) % GUI_TOAST_QUEUE_MAX];
    snprintf(t->head, sizeof t->head, "%s", head);
    snprintf(t->text, sizeof t->text, "%s", text);
    s_gui_toast_count++;
    gui_toast_unlock();
    if (passed)
        fprintf(stderr, "TOAST: not shown (four newer messages came first): %s: %s\n",
                passed_over.head, passed_over.text);
#else
    fprintf(stderr, "TOAST: not shown (this window draws no in-game message): %s: %s\n", head,
            text);
#endif
}
#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

#ifdef SR_GUI_INPUT_PATH
/* Keep boot milestones observable to the parent player without depending on
 * whether the platform process backend inherits stderr. The file is opt-in and
 * is otherwise not opened by the runtime. */
static void sr_gui_boot_event(const char *format, ...) {
    uint64_t timestamp_ns = sr_perf_now_ns();
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, timestamp_ns, format, args);
    va_end(args);
}

#if defined(SR_SDL3VK) || defined(_WIN32)
#ifdef SR_SDL3VK
/* Tells the player which optional display parts this display and driver can do, so the part's row
 * can say when it has no effect (nk_shared_helpers.h). Nothing is said of a part not asked for. */
static void gui_report_display_options(void) {
    const Sdl3VkHdrState hdr = sdl3vk_hdr_state();
    if (hdr != SDL3VK_HDR_NONE)
        sr_gui_boot_event("%s", nk_display_option_event(NK_DISPLAY_OPTION_HDR, hdr == SDL3VK_HDR_ON));
    const Sdl3VkLatencyPath latency = sdl3vk_latency_path();
    if (latency != SDL3VK_LATENCY_NONE)
        sr_gui_boot_event("%s", nk_display_option_event(NK_DISPLAY_OPTION_LOW_LATENCY,
                                                        latency == SDL3VK_LATENCY_PRESENT_WAIT));
}
#endif

/* Shared by startup and gui-present-selftest: assemble the status and write the real event
 * before any overlay is created, with what the started presenter's optional display parts can do.
 * The in-window notice uses the same returned fallback. */
static NkRenderPath gui_emit_render_path(bool vulkan_asked, bool vulkan_started, bool gpu_ge_asked,
                                          bool gpu_ge_started, bool vulkan_cpu, uint32_t missing_features) {
    NkRenderPath path = nk_render_path_from_init(vulkan_asked, vulkan_started, gpu_ge_asked,
                                                 gpu_ge_started, vulkan_cpu);
    path.missing_features = path.vulkan ? missing_features : 0u;
    char line[512];
    if (nk_render_path_event_format(&path, line, sizeof(line)) > 0) sr_gui_boot_event("%s", line);
#ifdef SR_SDL3VK
    if (vulkan_started) gui_report_display_options();
#endif
    return path;
}
#endif
#endif /* SR_GUI_INPUT_PATH */

#ifndef SR_GUI_PRESENT_SELFTEST
static void gui_headless_acceptance_parse(void) {
    if (s_headless_accept_parsed) return;
    s_headless_accept_parsed = 1;
    const char *value = getenv("SR_HEADLESS_ACCEPT_PRESENTED_FRAMES");
    if (!value || !value[0]) return;
    s_headless_accept_requested = 1;
    /* The checkpoint is evidence, and an Ace Mode run (ace.h) is enhanced: refused, named. */
    if (g_ace_on) {
        fprintf(stderr, "ACE_MODE: the acceptance checkpoint needs an authentic run; refused\n");
        s_headless_accept_invalid = 1;
        s_headless_accept_ace = 1;
        return;
    }
    /* So is a run whose timing package is active (#3946): its game logic is rewritten whether or
     * not the launch line asks for Ace. The generated startup sets the switch before this is read
     * (sr_register_all runs before gui_init and the driver's acceptance check). */
    if (g_timing_package_on) {
        fprintf(stderr, "TIMING_PACKAGE: the acceptance checkpoint needs an authentic run; refused\n");
        s_headless_accept_invalid = 1;
        s_headless_accept_timing = 1;
        return;
    }
    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(value, &end, 10);
    if (errno || end == value || !end || *end || parsed == 0u ||
        parsed > UINT32_MAX) {
        s_headless_accept_invalid = 1;
        return;
    }
    s_headless_accept_target = (uint32_t)parsed;
}

int gui_headless_acceptance_requested(void) {
    gui_headless_acceptance_parse();
    return s_headless_accept_requested;
}

int gui_headless_acceptance_ready(void) {
    gui_headless_acceptance_parse();
    return s_headless_accept_requested && !s_headless_accept_invalid &&
        s_headless_accept_ready;
}

int gui_headless_acceptance_complete(void) {
    return s_headless_accept_complete;
}

uint32_t gui_headless_acceptance_presented_frames(void) {
    return s_headless_accept_presented;
}

#endif /* !SR_GUI_PRESENT_SELFTEST */

/* A guest may call sceDisplaySetFrameBuf several times during one scanout interval;
 * presenting more often than the display refresh wastes GPU/WSI work. The default
 * period is the scheduler's own VBLANK period on the host clock: 60000/1001 Hz, or the
 * screen's rate while the pace follows it (#5856), or a flip would be dropped every 17 s. */
static int present_cap_from_value(const char *value) {
    if (!value || !value[0] || strcmp(value, "native") == 0) {
        return PRESENT_CAP_SCANOUT;
    }
    char *end = NULL;
    long cap = strtol(value, &end, 10);
    if (end == value || *end != '\0' || cap < 0) return PRESENT_CAP_SCANOUT;
    if (cap > 240) return 240;
    return (int)cap;
}

static uint64_t present_period_for_cap(int cap) {
    if (cap == PRESENT_CAP_SCANOUT) return sched_vblank_period_ns();
    return cap ? 1000000000ull / (uint64_t)cap : 0;
}

/* The output cap in force: SR_FPS_CAP until something changes it. */
static int present_cap(void) {
    if (s_present_cap == PRESENT_CAP_ENV_UNRESOLVED)
        s_present_cap = present_cap_from_value(getenv("SR_FPS_CAP"));
    return s_present_cap;
}

static uint64_t present_period_ns(void) {
    return present_period_for_cap(present_cap());
}

/* Changes the output cap for the rest of the run (the pause overlay's Frame pacing row, #2002).
 * The slot grid starts again, so the first present after the change is due at once under the
 * new period instead of waiting out a slot the old one set. The guest never waits on either. */
#if defined(SR_SDL3VK) || defined(SR_GUI_PRESENT_SELFTEST)
static void present_set_cap(int cap) {
    s_present_cap = cap == PRESENT_CAP_SCANOUT || (cap >= 0 && cap <= 240)
        ? cap : PRESENT_CAP_SCANOUT;
    s_present_next_ns = 0;
}

/* The pause overlay's display rows (#2002), kept apart from the window and the page so the
 * present selftest checks them. Each row uses the readout's convention: 0 no row, 1 off (or
 * the first choice), 2 on. Fullscreen has no row where the window cannot change mode (-1);
 * frame pacing has none for a developer's numeric SR_FPS_CAP, which is neither choice. */
static int pause_fullscreen_row(int window_fullscreen) {
    return window_fullscreen < 0 ? 0 : window_fullscreen ? 2 : 1;
}

/* A one-game Lite build (#3492, SR_LITE_PROFILE) fixes its settings at build time, the output
 * cap among them (SR_FPS_CAP=native). Its menu offers no Frame pacing row, and a pacing choice
 * that reaches pause_display_act anyway changes nothing and says so. */
#ifdef SR_LITE_PROFILE
#define PAUSE_PACING_FIXED 1
#else
#define PAUSE_PACING_FIXED 0
#endif

static int pause_pacing_row(int cap) {
    if (PAUSE_PACING_FIXED) return 0;
    return cap == PRESENT_CAP_SCANOUT ? 1 + NK_OVERLAY_PACING_PSP
         : cap == 0                   ? 1 + NK_OVERLAY_PACING_UNCAPPED
                                      : 0;
}

/* The cap a Frame pacing choice sets: a value the row cannot send is PSP timing, never
 * uncapped. */
static int pause_pacing_cap(int pacing) {
    return pacing == NK_OVERLAY_PACING_UNCAPPED ? 0 : PRESENT_CAP_SCANOUT;
}

/* Applies the Fullscreen or Frame pacing row's choice and returns 1, or returns 0 for any
 * other action. The window call is passed in, so the selftest runs this without a window. */
static int pause_display_act(NkOverlayAction action, int (*set_fullscreen)(int on)) {
    switch (action.kind) {
    case NK_OVERLAY_ACT_SET_FULLSCREEN:
        (void)set_fullscreen(action.value != 0);
        return 1;
    case NK_OVERLAY_ACT_SET_PACING:
        if (PAUSE_PACING_FIXED) {
            fprintf(stderr, "SR_PAUSE: frame pacing is fixed in this build; the choice changes nothing\n");
            return 1;
        }
        present_set_cap(pause_pacing_cap(action.value));
        fprintf(stderr, "SR_PAUSE: frame pacing %s\n",
                present_cap() == 0 ? "no extra cap" : "PSP timing");
        return 1;
    default:
        return 0;
    }
}

/* "Mark a problem here" on the pause menu (#3404): one line in the run log, which the local problem
 * report lists first (tools/nk_core/report_bundle.py reads this format), and one event in the flight
 * recorder when it records the present class. utc is the PC's clock, run_ms the host time since the
 * run started and vblank the guest frame shown. The line holds nothing else, and nothing is sent.
 * Returns 0 when the line could not be written: the page then says so. */
#define PAUSE_MARK_FORMAT \
    "SR_MARK: problem=%s utc=%04d-%02d-%02dT%02d:%02d:%02dZ run_ms=%llu vblank=%u mode=%s\n"

static int pause_mark_write(FILE *log, int kind, uint32_t vblank) {
    static const struct { const char *word; uint32_t event; } kinds[NK_OVERLAY_MARK_COUNT] = {
        { "audio", SR_FLIGHT_MARK_AUDIO }, { "video", SR_FLIGHT_MARK_VIDEO },
        { "input", SR_FLIGHT_MARK_INPUT }, { "other", SR_FLIGHT_MARK_OTHER }
    };
    static const char *const modes[] = { "authentic", "enhanced", "ace" };
    const uint32_t mode = !g_ace_on ? 0u : ace_effective()->tier == ACE_TIER_ACE ? 2u : 1u;
    const uint64_t run_ms = SDL_GetTicksNS() / 1000000u;
    const time_t now = time(NULL);
    struct tm utc;
    if (kind < 0 || kind >= NK_OVERLAY_MARK_COUNT) kind = NK_OVERLAY_MARK_OTHER;
#ifdef _WIN32
    if (gmtime_s(&utc, &now) != 0) return 0;
#else
    if (!gmtime_r(&now, &utc)) return 0;
#endif
    if (fprintf(log, PAUSE_MARK_FORMAT, kinds[kind].word, utc.tm_year + 1900, utc.tm_mon + 1, utc.tm_mday,
                utc.tm_hour, utc.tm_min, utc.tm_sec, (unsigned long long)run_ms, (unsigned)vblank,
                modes[mode]) <= 0 || fflush(log) != 0) return 0;
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_PROBLEM_MARK, kinds[kind].event,
                           vblank, (uint32_t)run_ms, mode);
    return 1;
}

/* The last "Mark a problem here" reached the log (the page says which it was). */
static int s_pause_mark_written;

/* Marks the problem the person chose and returns 1, or returns 0 for any other action. The log is
 * passed in, so the selftest reads what a choice writes. */
static int pause_mark_act(NkOverlayAction action, FILE *log, uint32_t vblank) {
    if (action.kind != NK_OVERLAY_ACT_MARK_PROBLEM) return 0;
    s_pause_mark_written = pause_mark_write(log, action.value, vblank);
    return 1;
}
#endif

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
/* The Settings page's Render scale row (ge_gpu.h, gegpu_set_render_scale): the next frame is drawn at
 * the scale picked. The launcher reads the event and keeps the scale for this game, so its next start
 * uses it (nk_render_scale_event_parse). A refused change leaves the scale in force: the row says what
 * the player can do, and the renderer has logged the exact reason. */
_Static_assert(NK_OVERLAY_RENDER_SCALE_MAX == GEGPU_RENDER_SCALE_MAX && NK_RENDER_SCALE_MAX == GEGPU_RENDER_SCALE_MAX &&
                   NK_OVERLAY_RENDER_SCALE_COUNT == NK_RENDER_SCALE_CHOICE_COUNT,
               "the row offers the launcher's scales, up to the renderer's highest");
static const char *s_pause_render_scale_note;   /* NULL: the last change was taken */

static void gui_pause_render_scale(int scale) {
    char err[160], line[NK_RENDER_SCALE_EVENT_LINE_MAX];
    s_pause_render_scale_note = NULL;
    if (gegpu_set_render_scale(scale, err, sizeof err)) {
        if (nk_render_scale_event_format(scale, line, sizeof line)) sr_gui_boot_event("%s", line);
        return;
    }
    s_pause_render_scale_note =
        strcmp(err, GEGPU_RESCALE_NOT_RUNNING) == 0 ? NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_NEEDS_VULKAN)
        : strcmp(err, GEGPU_RESCALE_AUTHENTIC) == 0 ? NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_ORIGINAL)
                                                    : NK_UI_STR(OVERLAY_SETTINGS_RENDER_SCALE_FAILED);
}

/* The scale the row shows, or 0 for no row. A session a person records (#4969) has none: a game can
 * read what was drawn, which follows the scale, and a recording does not hold a change of it, so its
 * replay would not see the same bytes. */
#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
static int gui_pause_render_scale_row(void) { return sr_replay_played() ? 0 : gegpu_render_scale_row(); }
#endif

/* Whether the launcher that started this run keeps the row's choice: the desktop one does, from the
 * event file it names, unless it started the run in Performance mode (#5339). The Android app does not
 * read the event yet. */
static bool gui_pause_render_scale_saved(void) {
#ifdef __ANDROID__
    return false;
#else
    const char *events = getenv("SR_BOOT_EVENT_FILE"), *not_kept = getenv("SR_RENDER_SCALE_NOT_KEPT");
    return events && events[0] && !(not_kept && not_kept[0] && strcmp(not_kept, "0") != 0);
#endif
}
#endif

/* Outside a recording, output slots sit on a host-time grid phased by the first present.
 * A submission takes the slot nearest to it, so one that arrives up to half a period before
 * the next slot is still presented. Guest VBLANKs reach the host with scheduling jitter: with
 * a floor rule (present only once the slot has started), every flip that came a little ahead
 * of the grid's phase was dropped although it was the only flip in its scanout. The grid
 * still advances one period per present, so the long-run rate never exceeds the cap, and a
 * second submission inside the same slot is dropped. */
static int present_slot_due_at(uint64_t now) {
    /* A recording writes one picture per guest VBLANK. Consecutive VBLANKs can reach
     * the host in the same time slot, which would turn the second picture into a repeat. */
    if (sr_videorec_active()) {
        static int have_slot;
        static uint32_t last_vcount;
        uint32_t vcount = sr_display_vcount();
        if (have_slot && last_vcount == vcount) return 0;
        last_vcount = vcount;
        have_slot = 1;
        return 1;
    }
    uint64_t period = present_period_ns();
    if (!period) return 1;

    uint64_t early = period / 2u;
    if (s_present_next_ns && now + early < s_present_next_ns) return 0;
    if (!s_present_next_ns || now > s_present_next_ns + period * 4u) {
        s_present_next_ns = now + period;
    } else {
        do { s_present_next_ns += period; } while (s_present_next_ns <= now);
    }
    return 1;
}

/* gui_present_again's present is running: gui_present shows the picture and counts nothing. */
static int s_present_again;

/* A picture repeated for a dialog is always due and leaves the slot to the title's next frame. */
static int present_slot_due(void) {
    return s_present_again || present_slot_due_at(SDL_GetTicksNS());
}

/* Whether the run is paced to real time by someone other than gui_present: the scheduler's paced
 * clock, or a save-state run or a recorded run a person plays, both on the deterministic clock
 * (#2146, #4969, replay_checkpoint.h). Those two wait at each VBLANK while live (sched.c); the
 * replay that loads a state does not wait. Either way gui_present adds no sleep of its own, and a
 * busy display may skip a frame rather than hold the run back. */
#if !defined(SR_GUI_PRESENT_SELFTEST) || defined(SR_SDL3VK)
static int gui_host_paced(void) {
    extern int sched_vbl_paced(void);
    return sched_vbl_paced() || sr_savestate_mode() || sr_replay_played();
}
#endif

#ifdef SR_SDL3VK
/* Whether a game-frame present may return DISPLAY_BUSY instead of waiting for the display
 * (sdl3vk_set_present_nowait). Only while the scheduler paces the guest to real time: a
 * deterministic-clock or turbo run has no real-time clock to protect and keeps every frame. And
 * never for a frame an armed file or evidence capture is waiting for (SR_FBDUMP, SR_FBSNAP, the
 * capture tools): that frame waits and is served, as before. The picture probe is not such a
 * capture; a probe on a frame the display could not take resolves as nothing attempted. */
static int gui_frame_may_skip_busy_display(int paced, int capture_armed, int capture_is_probe) {
    return paced && !(capture_armed && !capture_is_probe);
}

/* What gui_present does with gegpu_present's result. Only TRY_CPU reaches the CPU path, which
 * converts guest VRAM: a frame the display was too busy to take is not shown at all, never
 * redrawn from guest memory the GPU frame may not have reached. */
enum { GUI_GPU_SHOWN, GUI_GPU_CLOSED, GUI_GPU_NOT_SHOWN, GUI_GPU_TRY_CPU };
static int gui_gpu_result_action(int res) {
    switch (res) {
    case GEGPU_PRESENT_SHOWN:        return GUI_GPU_SHOWN;
    case GEGPU_PRESENT_WINDOW_CLOSED: return GUI_GPU_CLOSED;
    case GEGPU_PRESENT_DISPLAY_BUSY: return GUI_GPU_NOT_SHOWN;
    default:                         return GUI_GPU_TRY_CPU;   /* NOT_RESIDENT, TARGET_FAILED */
    }
}

/* The display could not take gui_present's frame: the GPU present found it busy (and the CPU
 * path did not run), or the CPU present did. `cpu_result` is GUI_CPU_NOT_RUN when there was none. */
enum { GUI_CPU_NOT_RUN = -2 };
static int gui_present_busy(int gpu_action, int cpu_result) {
    return gpu_action == GUI_GPU_NOT_SHOWN || cpu_result == SDL3VK_PRESENT_DISPLAY_BUSY;
}

/* ---- the memory notice (#3783) ----------------------------------------------------------------
 * When a render target's or depth surface's image cannot be made for want of memory, ge_gpu.c says
 * so and counts it (its log line, and the exit line's target-failed and image-failed counts), and
 * ge.c draws those primitives in software. The window also says so once per run, over the picture,
 * in the render notice's form (#2151): the same chip, by name, until a pause hides it for the rest
 * of the run. The render notice of a start-up fallback keeps the chip while it shows. It is drawn
 * by the UI pass only: the GDI window has no GPU renderer, so it never runs out of GPU memory. */
typedef struct {
    int drawn;        /* recorded in the current UI pass */
    int shown;        /* a present accepted a pass that drew the notice */
    int due;          /* the GPU GE could not make an image for want of memory: there is one */
    int unavailable;  /* this run cannot draw it (no in-game UI): said once */
    int dismissed;    /* the person hid it, for the rest of the run */
} MemoryNotice;
static MemoryNotice s_memory_notice;

static void memory_notice_words(const char **head, const char **text, const char **hint) {
    *head = NK_UI_STR(RUNTIME_MEMORY_NOTICE_HEAD);
    *text = NK_UI_STR(RUNTIME_MEMORY_NOTICE_TEXT);
    *hint = NK_UI_STR(RUNTIME_NOTICE_HINT_MENU);
}

/* Whether the memory notice may be drawn now: there is one, this run can draw it, the person has
 * not hidden it, and no on-screen keyboard is open. The UI pass draws it when the start-up render
 * notice does not show. */
static int memory_notice_shows(const MemoryNotice *n, int keyboard_open) {
    return n->due && !n->unavailable && !n->dismissed && !keyboard_open;
}

/* The person hides it: 1 when there was one to hide. */
static int memory_notice_dismiss(MemoryNotice *n) {
    if (!n->shown || n->dismissed) return 0;
    n->dismissed = 1;
    return 1;
}

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* ---- Ace Mode's smooth motion: the show pass and what became of its present (ace.h,
 * gpu_sdl3vk/ace_smooth.h) ------------------------------------------------------------------------
 * gui-present-selftest compiles these with the renderer's calls stubbed, so its runs drive this
 * code rather than a copy of it. The show pass decides what a present shows; what that changes
 * for the pace is settled only once the present has reached the screen (gui_ace_show_done). */
static AcePresentKind s_ace_present_kind;
static AceShow s_ace_show_pending;     /* what the show pass showed, until its present ends */
static uint64_t s_ace_between_serial;  /* the in-between it showed, for its measurement */
static uint64_t s_ace_show_ns;         /* when the show pass ran */
/* Smooth motion's own work steps back while this many earlier presents are unfinished on the GPU:
 * more of it would only queue behind them, and a full queue blocks the thread that runs the game
 * and feeds the sound (#5721). */
#define GUI_ACE_BACKLOG 2
static AceMotionQueue s_ace_motion_queue;
#ifdef SR_GUI_PRESENT_SELFTEST
/* The fake renderer counts keeps without submitting pixels to the recorder. */
static void selftest_frame_keep(void);
#define sr_videorec_frame_keep selftest_frame_keep
#endif
static AceMatch s_match;
static uint64_t s_match_period, s_match_next, s_match_limit, s_match_caption;
static const char *s_match_reason;
static uint64_t gui_match_pump(uint64_t now);

/* AceMatch carries fractional positions across flips. Never schedule a
 * real picture more than 31 ms after its flip, even at a fractional ratio. */
static void match_advance(uint64_t now) {
    s_match_next += s_match_period;
    if (s_match_next <= now) s_match_next = now + s_match_period;
    if (now < s_match_limit && s_match_next > s_match_limit) s_match_next = s_match_limit;
}

static void match_reset(void) {
    ace_match_reset(&s_match);
    s_match_next = 0;
    ace_match_pump = NULL;
}

static VkImage match_picture(VkCommandBuffer cmd) {
    AceMatchShow pic = ace_match_present(&s_match);
    if (pic.kind != ACE_MATCH_BETWEEN || sched_host_now_ns() >= s_match_limit) return VK_NULL_HANDLE;
    return ace_smooth_compose(s_ace_smooth, cmd, (float)pic.at);
}

static uint64_t match_period(void) {
    uint64_t period = sdl3vk_display_period_ns();
    const uint64_t fastest = 1000000000u / 360u;
    return period && period < fastest ? fastest : period;
}

static VkImage match_flip(VkCommandBuffer cmd, AceShow show) {
    uint64_t period = match_period();
    if (period != s_match_period || show != ACE_SHOW_BETWEEN || s_match.newest != s_match.shown) match_reset();
    if (!s_match.newest) {
        /* The previous real frame was shown before this pair began. */
        ace_match_frame(&s_match);
        (void)ace_match_present(&s_match);
    }
    s_match_period = period;
    const char *reason = ace_match_configure(&s_match, period);
    if (reason && *reason && reason != s_match_reason)
        gui_toast(NK_UI_STR(RUNTIME_TOAST_SMOOTH_ASIDE_HEAD), reason);
    s_match_reason = reason;
    if (reason) {
        match_reset();
        return VK_NULL_HANDLE;
    }
    const uint64_t now = sched_host_now_ns();
    s_match_next = now;
    s_match_limit = now + 31000000u;
    match_advance(now);
    if (show != ACE_SHOW_BETWEEN) return VK_NULL_HANDLE;
    ace_match_frame(&s_match);
    VkImage image = match_picture(cmd);
    if (!image && s_match.newest != s_match.shown) match_reset();
    return image;
}

/* Software keys are part of a real picture. The next upload reuses its
 * map, so keep a copy with the frame that smooth motion holds. */
static const OskHitMap *s_ace_held_keyboard, *s_ace_recorded_keyboard;
static uint64_t s_ace_held_caption, s_ace_recorded_caption;
/* A measurement is read at the first show pass after its submission was seen finished. That pass
 * waited for its own frame slot, so fewer than SDL3VK_PRESENT_FRAMES later submissions can still
 * be in flight then, and fewer in-betweens than the ring keeps were measured over its record. */
_Static_assert(SDL3VK_PRESENT_FRAMES < ACE_SMOOTH_MOTION_RING,
               "the measurement ring must outlast the presents in flight");

/* What the in-betweens moved: each one is measured in its own command buffer (ace_smooth.h), and
 * its numbers are read here once the presenter has seen that submission finished (ace.h,
 * AceMotionQueue). One that cannot be read then is counted, never guessed. */
static void gui_ace_collect_motion(void) {
    uint64_t serial;
    while ((serial = ace_motion_queue_due(&s_ace_motion_queue, sdl3vk_present_completed())) != 0u) {
        AceSmoothMotion m;
        if (ace_smooth_motion(s_ace_smooth, serial, &m)) {
            ace_smooth_note_motion(m.moving, m.eq_old, m.eq_new, m.sum_old, m.sum_new, m.novel);
            if (m.gpu_ns) ace_smooth_note_cost(m.gpu_ns);
        } else {
            ace_smooth_note_motion_unread();
        }
    }
}

static void *gui_ace_show_pass(void *cmd, void *src, int *w, int *h, const OskHitMap **keyboard) {
    VkCommandBuffer vk_cmd = (VkCommandBuffer)cmd;
    s_ace_present_kind = ACE_PRESENT_REAL;
    s_ace_show_pending = ACE_SHOW_REAL;
    s_ace_show_ns = SDL_GetTicksNS();
    gui_ace_collect_motion();
    /* What the pass changes is kept until its present ends: undone if it is never submitted. */
    ace_smooth_begin(s_ace_smooth);
    const int match = ace_effective()->smooth == ACE_SMOOTH_MATCH;
    const AceSmoothAux *aux = src ? ace_hud_take((VkImage)src) : NULL;
    AceShow show = src ? ace_smooth_take() : ACE_SHOW_REAL;
    const int interrupted = match && src && (*keyboard || sr_osk_overlay_active() || sr_capture_is_armed());
    /* A repeat flip can supply one refresh without recording the same frame twice. */
    if (match && show == ACE_SHOW_REAL && ace_match_pump && s_match.newest > s_match.shown &&
        !s_match.tick && !interrupted && (!src || sdl3vk_present_backlog() < GUI_ACE_BACKLOG)) {
        VkImage image = match_picture(vk_cmd);
        if (image) {
            if (src) match_advance(sched_host_now_ns());
            g_ace_frame_caption = s_match_caption;
            ace_smooth_size(s_ace_smooth, w, h);
            s_ace_between_serial = ace_smooth_between_serial(s_ace_smooth);
            s_ace_present_kind = ACE_PRESENT_BETWEEN;
            return (void *)image;
        }
    }
    if (!src) {
        VkImage held = ace_smooth_held(s_ace_smooth, vk_cmd);
        if (!held) return NULL;
        ace_smooth_size(s_ace_smooth, w, h);
        s_ace_present_kind = ACE_PRESENT_HELD;
        *keyboard = s_ace_held_keyboard;
        g_ace_frame_caption = s_ace_held_caption;
        return (void *)held;
    }
    if (match && (show == ACE_SHOW_REAL || interrupted)) {
        match_reset();
        if (show == ACE_SHOW_BETWEEN) show = ACE_SHOW_KEEP;
    }
    /* Show a software keyboard directly unless an older picture is owed.
     * In that case keep this upload for the following VBLANK. Neither
     * side of an in-between may contain painted keys. */
    if (*keyboard && show != ACE_SHOW_OWED) {
        ace_smooth_untake();
        return NULL;
    }
    /* No room for an in-between now: the real frame is shown at its flip, and nothing is held. */
    if (show == ACE_SHOW_BETWEEN && sdl3vk_present_backlog() >= GUI_ACE_BACKLOG) {
        show = ACE_SHOW_KEEP;
        ace_smooth_note_dropped();
    }
    VkImage between = VK_NULL_HANDLE;
    if (show != ACE_SHOW_REAL) {
        s_ace_recorded_keyboard = *keyboard;
        s_ace_recorded_caption = g_ace_frame_caption;
        s_ace_show_pending = ACE_SHOW_KEEP;
        between = ace_smooth_record_aux(s_ace_smooth, vk_cmd, (VkImage)src, *w, *h,
                                        !match && show == ACE_SHOW_BETWEEN && !s_ace_held_keyboard, aux);
        if (match) {
            int width, height;
            ace_smooth_size(s_ace_smooth, &width, &height);
            if (width == *w && height == *h && !s_ace_held_keyboard)
                between = match_flip(vk_cmd, show);
            else {
                match_reset();
                if (show == ACE_SHOW_OWED) ace_smooth_held_missed(0);
                ace_smooth_untake();
                return NULL;
            }
        }
    }
    /* The report's counts of boxes, frames and pairs with and without mask or depth. */
    AceSmoothAuxStats st;
    memset(&st, 0, sizeof(st));
    ace_hud_stats(&st);
    ace_smooth_aux_stats(s_ace_smooth, &st);
    ace_smooth_aux_report(&st);
    if (show == ACE_SHOW_OWED) {
        /* The frame before this one is owed: the display could not take its present. It is
         * shown now, in place of an in-between, and the frame just kept is held for the next
         * VBLANK (ace.h). A pass that no longer has it (the picture changed size) shows the new
         * frame as it is, and the owed one is counted as never shown. */
        VkImage owed = ace_smooth_previous(s_ace_smooth, vk_cmd);
        if (!owed || (match && !s_match_period)) {
            ace_smooth_held_missed(0);
            return NULL;
        }
        ace_smooth_size(s_ace_smooth, w, h);
        s_ace_show_pending = ACE_SHOW_OWED;
        s_ace_present_kind = ACE_PRESENT_HELD;
        *keyboard = s_ace_held_keyboard;
        g_ace_frame_caption = s_ace_held_caption;
        return (void *)owed;
    }
    if (!between) return NULL;
    g_ace_frame_caption = s_ace_held_caption;
    s_match_caption = s_ace_held_caption;
    s_ace_show_pending = ACE_SHOW_BETWEEN;
    s_ace_between_serial = ace_smooth_between_serial(s_ace_smooth);
    s_ace_present_kind = ACE_PRESENT_BETWEEN;
    return (void *)between;
}

/* The present the show pass recorded into ended (sdl3vk.h, Sdl3VkShowDone). Shown, the owed frame
 * or the in-between leaves the new frame held for the VBLANK after, and the in-between's
 * measurement waits for its submission. Failed (an out-of-date swapchain, or a GPU present the CPU
 * path then takes over), neither reached the screen. When the present failed after its
 * submission and the renderer can present again, the owed frame stays owed, as for a busy
 * display, and the pass drops the new frame it recorded, so the CPU present that follows shows
 * the owed frame and holds the new one again (ace.h, ace_pace_owed_failed). Failed before its
 * submission, the pass's commands never ran, so the frame is given up and counted. The new frame of a
 * failed in-between is not held, so the CPU present shows it as itself and no VBLANK shows it
 * again, and an in-between nobody saw is not measured. Whatever the pass showed, when its commands
 * were never submitted the pass's own state goes back to what it was before it (ace_smooth_discard):
 * its private frames still hold what they held, in the layouts they were in. The frame it took is
 * then not the pass's (ace_smooth_untake), so the next one is not paired with it. */
static void gui_ace_show_done(int result, uint64_t submission) {
    const AceShow shown = s_ace_show_pending;
    s_ace_show_pending = ACE_SHOW_REAL;
    if (submission && s_ace_present_kind != ACE_PRESENT_REAL)
        ace_smooth_note_present_time(SDL_GetTicksNS() - s_ace_show_ns);
    if (!submission) {
        ace_smooth_discard(s_ace_smooth);
        ace_smooth_untake();
    }
    /* Commit the map only if the corresponding record survives discard
     * and unrecord. The presenter has consumed the older map by now. */
    if (submission && shown != ACE_SHOW_REAL && (shown != ACE_SHOW_OWED || result == 1)) {
        static OskHitMap kept;
        if (s_ace_recorded_keyboard) kept = *s_ace_recorded_keyboard;
        s_ace_held_keyboard = s_ace_recorded_keyboard ? &kept : NULL;
        s_ace_held_caption = s_ace_recorded_caption;
    }
    s_ace_recorded_keyboard = NULL;
    if (ace_effective()->smooth == ACE_SMOOTH_MATCH && shown != ACE_SHOW_REAL) {
        if (result != 1) match_reset();
        else if (shown == ACE_SHOW_BETWEEN || shown == ACE_SHOW_OWED) {
            if (shown == ACE_SHOW_OWED) {
                ace_match_reset(&s_match);
                s_match_next = sched_host_now_ns() + s_match_period;
            }
            ace_match_pump = gui_match_pump;
        }
    }
    if (shown == ACE_SHOW_OWED) {
        if (result == 1) {
            ace_smooth_shown_owed(SDL_GetTicksNS());
        } else if (submission && !sdl3vk_renderer_terminal()) {
            ace_smooth_unrecord(s_ace_smooth);
            ace_smooth_owed_failed();
        } else {
            if (submission) s_ace_held_caption = s_ace_recorded_caption;
            ace_smooth_held_missed(0);
        }
    } else if (s_ace_present_kind == ACE_PRESENT_BETWEEN && result == 1) {
        if (shown == ACE_SHOW_BETWEEN) ace_smooth_shown_between(SDL_GetTicksNS());
        if (!ace_motion_queue_made(&s_ace_motion_queue, s_ace_between_serial, submission))
            ace_smooth_note_motion_unread();
    }
}

/* The end of a gui_present, for Ace Mode. Every Ace run times its presents, so a run without
 * smooth motion is the baseline. A flip that re-shows the held frame is that frame's present:
 * when the display could not take it, the frame is owed (ace.h). */
static void gui_ace_presented(int accepted, int display_busy) {
    if (!g_ace_on) return;
    if (accepted) {
        ace_smooth_note_present(s_ace_smooth ? s_ace_present_kind : ACE_PRESENT_REAL, SDL_GetTicksNS());
        /* An in-between stays on screen until the held frame's VBLANK, so a recording keeps it
         * for its own VBLANK and writes the held frame at the next (videorec.h). */
        if (s_ace_smooth && s_ace_present_kind == ACE_PRESENT_BETWEEN &&
            ace_effective()->smooth == ACE_SMOOTH_X2) sr_videorec_frame_keep();
    }
    if (display_busy) ace_smooth_flip_busy();
    ace_smooth_note_unseen(sdl3vk_present_unseen());
    if (ace_smooth_aside_notice())
        gui_toast(NK_UI_STR(RUNTIME_TOAST_SMOOTH_ASIDE_HEAD),
                  NK_UI_STR(RUNTIME_TOAST_SMOOTH_ASIDE_TEXT));
}

/* ---- what the GPU GE renderer hands to the software renderer (#2151) -------------------------
 * While the GPU GE runs, a primitive in a state it cannot draw goes to ge.c's software rasterizer,
 * and when its target was on the GPU, with a synchronous readback (ge_gpu.c,
 * software_fallback_begin). gegpu_fallback_counts counts both by reason, always. After each
 * accepted present this reads them and steps nk_render_fallback_window_step, the rule in
 * nk_shared_helpers.h that decides when a reason costs enough for long enough to tell the
 * person: then it is reported once per run as BOOT_EVENT phase=render_fallback, and the player
 * names it on the game's page. Reading the counts changes nothing the GE draws.
 * gui-present-selftest drives this code with the counts stubbed. */
static NkRenderFallbackWindow s_render_window;
static int s_render_stats = -1;   /* SR_GPU_STATS: a line for each present that fell back; -1 unread */
static GeGpuColorTestCounts s_render_ctest_last;   /* SR_GPU_STATS: the color-test causes' last sample */

/* One present's share of the color-test causes' counts: `now` less `last`, then `last` = `now`. A
 * count below its last sample started over (the GPU GE restarted, or its replay stats were reset):
 * its share is 0. */
static void render_ctest_step(GeGpuColorTestCounts *last, const GeGpuColorTestCounts *now,
                              GeGpuColorTestCounts *delta) {
    for (int c = 0; c < GEGPU_CTEST_CAUSES; c++) {
        delta->sw_prims[c] = now->sw_prims[c] >= last->sw_prims[c] ? now->sw_prims[c] - last->sw_prims[c] : 0u;
        delta->readbacks[c] = now->readbacks[c] >= last->readbacks[c] ? now->readbacks[c] - last->readbacks[c] : 0u;
    }
    *last = *now;
}

/* The SR_GPU_STATS line of a present, into `line`: `GEGPU_FALLBACK present gpu=<n>`, then
 * `<reason>=<software primitives>/<readbacks>` for each reason it had, then, when the color test
 * was one, its causes (GEGPU_CTEST_*, #3283) in a token of their own,
 * `color_test_cause=<cause>:<software primitives>/<readbacks>,...`, each cause it had in their order.
 * Returns 1 when the present handed anything to the software renderer, 0 (nothing to print) when
 * not. */
static int render_fallback_line(char *line, size_t cap, const NkRenderFallbackDelta *d,
                                const GeGpuColorTestCounts *ct) {
    int used = snprintf(line, cap, "GEGPU_FALLBACK present gpu=%lu", (unsigned long)d->gpu_prims);
    int fell = 0;
    for (int r = 0; r < GEGPU_FALLBACK_REASONS && used > 0 && (size_t)used < cap; r++) {
        if (!d->sw_prims[r] && !d->readbacks[r]) continue;
        fell = 1;
        used += snprintf(line + used, cap - (size_t)used, " %s=%llu/%llu", gegpu_fallback_token(r),
                         (unsigned long long)d->sw_prims[r], (unsigned long long)d->readbacks[r]);
    }
    if (d->sw_prims[GEGPU_FALLBACK_COLOR_TEST] || d->readbacks[GEGPU_FALLBACK_COLOR_TEST]) {
        const char *sep = " color_test_cause=";
        for (int c = 0; c < GEGPU_CTEST_CAUSES && used > 0 && (size_t)used < cap; c++) {
            if (!ct->sw_prims[c] && !ct->readbacks[c]) continue;
            used += snprintf(line + used, cap - (size_t)used, "%s%s:%llu/%llu", sep, gegpu_ctest_token(c),
                             (unsigned long long)ct->sw_prims[c], (unsigned long long)ct->readbacks[c]);
            sep = ",";
        }
    }
    return fell;
}

/* After each gui_present: an accepted present steps the windows. With SR_GPU_STATS, a present
 * that handed anything to the software renderer also prints its counts, the figures the rule is
 * checked against (src/rt/gpu_sdl3vk/README.md); a present that did not prints nothing. */
#ifdef SR_GUI_PRESENT_SELFTEST
static int s_stub_memory_ui_ok = 1;
static int gui_memory_notice_ui_make(char *error, size_t error_size) {
    if (!s_stub_memory_ui_ok) snprintf(error, error_size, "selftest");
    return s_stub_memory_ui_ok;
}
#else
static int gui_ui_create(char *error, size_t error_size);
static int s_ui_ready;
static int gui_memory_notice_ui_make(char *error, size_t error_size) {
    return s_ui_ready || gui_ui_create(error, error_size);
}
#endif

/* After an accepted present: the first time the GPU GE could not make a target's image for want
 * of memory, the memory notice becomes due, the in-game UI is made for it, and the run says so
 * once, or once that it cannot be drawn. */
static void gui_memory_notice_check(void) {
    if (s_memory_notice.due || !gegpu_target_memory_failed()) return;
    s_memory_notice.due = 1;
    char error[256] = "";
    if (!gui_memory_notice_ui_make(error, sizeof error)) {
        s_memory_notice.unavailable = 1;
        fprintf(stderr, "RENDER_NOTICE: gpu_memory is not shown over the picture: the in-game UI is "
                        "unavailable (%s)\n", error[0] ? error : "unknown");
        return;
    }
    fprintf(stderr, "RENDER_NOTICE: gpu_memory queued for the in-game UI\n");
}

static void gui_render_fallback_presented(int accepted) {
    if (!accepted) return;
    gui_memory_notice_check();
    GeGpuFallbackCounts now;
    NkRenderFallbackDelta delta;
    gegpu_fallback_counts(&now);
    const uint16_t crossed = nk_render_fallback_window_step(&s_render_window, &now, &delta);
    if (s_render_stats < 0) {
        const char *st = getenv("SR_GPU_STATS");
        s_render_stats = st && st[0] && strcmp(st, "0") != 0;
    }
    if (s_render_stats) {
        GeGpuColorTestCounts ct_now, ct_delta;
        gegpu_color_test_counts(&ct_now);
        render_ctest_step(&s_render_ctest_last, &ct_now, &ct_delta);
        char line[640];
        if (render_fallback_line(line, sizeof(line), &delta, &ct_delta)) fprintf(stderr, "%s\n", line);
    }
    for (int r = 0; r < GEGPU_FALLBACK_REASONS; r++) {
        if (!(crossed & (1u << r))) continue;
        const NkRenderFallbackEvent e = nk_render_fallback_window_event(&s_render_window,
                                                                        (NkRenderEffect)r);
        char line[256];
        if (nk_render_fallback_event_format(&e, line, sizeof(line)) > 0) sr_gui_boot_event("%s", line);
    }
}
#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */
#endif

#if defined(SR_SDL3VK) || defined(_WIN32) || defined(SR_GUI_PRESENT_SELFTEST)
/* ---- the notice over the picture (#2151) ------------------------------------------------------
 * A run that started on a slower path than it asked for (NkRenderPath.fallback, the fact the
 * render_path boot event gives the player) says so over the picture, in an authentic run too
 * (the owner's decision of 2026-11-06; docs/ENHANCEMENT_CONTRACT.md, section 10.24). It is drawn
 * on the window only: by the UI pass on the swapchain image after the frame blit, or as a band of
 * text on the GDI window; never on guest memory, a capture or a recording. It does not fade. The
 * person hides it for the rest of the run: any pause hides it, and so does asking for one (Esc,
 * F1 or Guide) when the pause is refused; under GDI, which has no pause, F1 hides it. Hiding it
 * changes nothing the player is told. An effect the GPU renderer hands to the software renderer
 * while the game runs (render_fallback above) is named on the game's page, not here. */
typedef struct {
    NkRenderFallback fallback;   /* what the run reported at start; NONE: nothing to say */
    int unavailable;             /* this run cannot draw it (no in-game UI): said once at start */
    int dismissed;               /* the person hid it, for the rest of the run */
    int draw_failed;             /* a present that drew it failed after start: said once */
} RenderNotice;

static RenderNotice s_render_notice;

/* The notice for a start-up fallback: its heading (the player's own), what happened and what may
 * help, and how to hide it. 1, or 0 when there is nothing to say. */
static int render_notice_words(NkRenderFallback fallback, const char **head, const char **text,
                               const char **hint) {
    switch (fallback) {
    case NK_RENDER_FALLBACK_GDI_PRESENTER:
        *head = NK_UI_STR(RUNTIME_RENDER_NOTICE_HEAD);
        *text = NK_UI_STR(RUNTIME_RENDER_NOTICE_NO_VULKAN);
        *hint = NK_UI_STR(RUNTIME_NOTICE_HINT_F1);
        return 1;
    case NK_RENDER_FALLBACK_SOFTWARE_GE:
        *head = NK_UI_STR(RUNTIME_RENDER_NOTICE_HEAD);
        *text = NK_UI_STR(RUNTIME_RENDER_NOTICE_NO_GPU);
        *hint = NK_UI_STR(RUNTIME_NOTICE_HINT_MENU);
        return 1;
    case NK_RENDER_FALLBACK_VULKAN_CPU:
        *head = NK_UI_STR(RUNTIME_RENDER_NOTICE_HEAD);
        *text = NK_UI_STR(RUNTIME_RENDER_NOTICE_CPU);
        *hint = NK_UI_STR(RUNTIME_NOTICE_HINT_MENU);
        return 1;
    case NK_RENDER_FALLBACK_NONE:
    case NK_RENDER_FALLBACK_COUNT:
    default:
        return 0;
    }
}

/* Whether the notice is drawn now: there is one, this run can draw it, the person has not hidden
 * it, and no on-screen keyboard is open (the keyboard stands where the notice would). */
static int render_notice_shows(const RenderNotice *n, int keyboard_open) {
    const char *head, *text, *hint;
    return !n->unavailable && !n->dismissed && !keyboard_open &&
           render_notice_words(n->fallback, &head, &text, &hint);
}

/* The person hides the notice: 1 when there was one to hide. A run with nothing to say, or one
 * that could not draw it, stays as it is: nothing is reported hidden that never showed. */
static int render_notice_dismiss(RenderNotice *n) {
    const char *head, *text, *hint;
    if (n->unavailable || n->dismissed || !render_notice_words(n->fallback, &head, &text, &hint))
        return 0;
    n->dismissed = 1;
    return 1;
}

static void gui_render_notice_dismiss(void) {
    if (render_notice_dismiss(&s_render_notice))
        fprintf(stderr, "RENDER_NOTICE: hidden for the rest of this run\n");
#ifdef SR_SDL3VK
    if (memory_notice_dismiss(&s_memory_notice))
        fprintf(stderr, "RENDER_NOTICE: gpu_memory hidden for the rest of this run\n");
#endif
}

#if defined(SR_SDL3VK) || defined(SR_GUI_PRESENT_SELFTEST)
/* A present's UI pass handed the notice over (`asked`) and did or did not draw it. The first
 * present after start that asked and drew nothing (the pass, its targets or its vertex data could
 * not be made) writes the line to say into `line` and returns 1, so the run says once that the
 * notice it announced at start is not on the window; every other present, and a run with nothing
 * to say, returns 0. It changes no other state: a later present still tries, and a pause still
 * hides it. */
static int render_notice_draw_result(RenderNotice *n, int asked, int drawn, char *line,
                                     size_t line_size) {
    const char *head, *text, *hint;
    const char *name = nk_render_fallback_name(n->fallback);
    if (!asked || drawn || n->draw_failed || !name ||
        !render_notice_words(n->fallback, &head, &text, &hint))
        return 0;
    n->draw_failed = 1;
    snprintf(line, line_size,
             "RENDER_NOTICE: fallback=%s could not be drawn over the picture after start: the "
             "in-game UI pass drew nothing; the render_path boot event still names it",
             name);
    return 1;
}
#endif
#endif

static int s_dialog_ui_unavailable;
/* The dialogs are asked in a system message box, because this window cannot draw them
 * (gui_dialog_box_begin). */
static int s_dialog_box;
static int gui_dialog_box_begin(const char *why);
#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
static void gui_dialog_box_step(void);
#endif
#if defined(SR_SDL3VK) || defined(SR_GUI_PRESENT_SELFTEST)
/* A presented frame's UI pass asked to draw a message dialog or save list (`asked`), and this
 * became of it (ace_ui_record; #3507). On a failed draw, mark the dialog UI unavailable so
 * gui_dialog_host answers 0 for later dialogs, and abandon the open dialog at once so the pad
 * returns to the title and the pause is no longer refused. A question the working display cannot
 * show whole is closed alone, and later dialogs open as usual (#5931). A successful record is
 * acknowledged to dialog_ui only after vkQueuePresentKHR succeeds (gui_ace_ui_done). */
static void gui_dialog_draw_result(int asked, DialogUiResult result) {
    if (!asked) return;
    switch (result) {
    case DIALOG_UI_DRAWN:
        return;
    case DIALOG_UI_NO_ROOM:
        sr_dialog_ui_unshown("the window is too small to show the whole dialog");
        return;
    case DIALOG_UI_NO_GLYPH:
        sr_dialog_ui_unshown("the UI fonts cannot draw one of its characters");
        return;
    case DIALOG_UI_FAILED:
        break;
    }
    /* With a person there the open dialog stays open and is asked in a message box. */
    if (gui_dialog_box_begin("the in-game UI pass drew no dialog")) return;
    s_dialog_ui_unavailable = 1;
    sr_dialog_ui_drawn(0);
}
#endif

#ifdef SR_SDL3VK
/* ---- the pause without its menu (#3403) ---------------------------------------------------------
 * The menu's pages need SDL3_ttf and the UI fonts (overlay_host.h). When they cannot load, the
 * pause still says on screen what happened, why, and how to go back to the game, in SDL's built-in
 * 8 x 8 debug font, which needs no font file. It is drawn on the pause image only, over the frozen
 * frame and its scrim: never on guest memory, a capture or a recording. The why is the host's own
 * reason, which names the missing file. The keys are the ones gui_pause_input resumes on while
 * there are no pages (pause_bare_key_resumes), and Guide, which resumes from any pause. */
#define PAUSE_NOTICE_COLS_MAX  64   /* characters a line: a measure a person reads in one sweep */
#define PAUSE_NOTICE_LINES_MAX 16
#define PAUSE_NOTICE_WHY_MAX   400

typedef struct {
    int glyph;                    /* a character cell's side in pixels: 8 times a whole scale */
    int line_h;                   /* one line and the gap under it */
    int x, y, w, h;               /* the panel */
    int count;                    /* lines, the blank ones between paragraphs included */
    char line[PAUSE_NOTICE_LINES_MAX][PAUSE_NOTICE_COLS_MAX + 1];
    unsigned char dim[PAUSE_NOTICE_LINES_MAX];   /* the hint: drawn in a quieter grey */
} PauseNotice;

static const char *const k_pause_notice_head = NK_UI_STR(RUNTIME_PAUSE_NO_MENU);
static const char *const k_pause_notice_hint = NK_UI_STR(RUNTIME_PAUSE_NO_MENU_HINT);

/* The host's reason as a sentence the debug font can draw: a capital first letter and a full stop,
 * each character outside printable ASCII shown as the '?' the font would draw for it (one for a
 * whole UTF-8 sequence, so a line's length is its width), and a control character as a space. An
 * empty reason gives an empty sentence. */
static void pause_notice_why(const char *reason, char *out, size_t size) {
    size_t n = 0;
    out[0] = '\0';
    if (!reason || size < 3u) return;
    for (const unsigned char *s = (const unsigned char *)reason; *s && n + 2u < size; s++) {
        unsigned char c = *s;
        if ((c & 0xC0u) == 0x80u) continue;              /* the rest of a UTF-8 sequence */
        out[n++] = c >= 0x80u ? '?' : (c < 0x20u || c == 0x7Fu) ? ' ' : (char)c;
    }
    while (n && out[n - 1u] == ' ') n--;
    if (!n) { out[0] = '\0'; return; }
    if (out[0] >= 'a' && out[0] <= 'z') out[0] = (char)(out[0] - 'a' + 'A');
    if (out[n - 1u] != '.' && out[n - 1u] != '!' && out[n - 1u] != '?') out[n++] = '.';
    out[n] = '\0';
}

/* Wraps one paragraph into the notice's lines at `cols` characters: at spaces, and inside a word
 * longer than a line (a long path). 0 when the lines run out. */
static int pause_notice_wrap(PauseNotice *n, const char *text, int cols, int dim) {
    const char *p = text;
    while (*p == ' ') p++;
    while (*p) {
        int len = 0, take;
        if (n->count >= PAUSE_NOTICE_LINES_MAX) return 0;
        while (p[len] && len <= cols) len++;
        if (len <= cols) {
            take = len;                                  /* the rest fits */
        } else {
            take = cols;
            while (take > 0 && p[take] != ' ') take--;   /* the last space that fits */
            if (take == 0) take = cols;                  /* one word wider than the line */
        }
        memcpy(n->line[n->count], p, (size_t)take);
        while (take > 0 && n->line[n->count][take - 1] == ' ') take--;
        n->line[n->count][take] = '\0';
        n->dim[n->count] = (unsigned char)dim;
        n->count++;
        p += take;
        while (*p == ' ') p++;
    }
    return 1;
}

/* The notice for a w x h pause image at the window's display scale: the largest whole scale of the
 * debug font, from twice the display scale (or one step for each 360 rows, whichever is larger) down
 * to 1, at which every line fits inside the window's margins. 0 when none does (a window a few
 * dozen pixels wide); the caller says so. */
static int pause_notice_layout(PauseNotice *n, int w, int h, float display_scale, const char *reason) {
    char why[PAUSE_NOTICE_WHY_MAX];
    int scale = (int)(2.0f * (display_scale > 0.0f ? display_scale : 1.0f) + 0.5f);
    if (h / 360 > scale) scale = h / 360;
    if (scale > 8) scale = 8;
    if (scale < 1) scale = 1;
    pause_notice_why(reason, why, sizeof(why));
    for (; scale >= 1; scale--) {
        const int glyph = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE * scale;
        const int margin = 2 * glyph, pad = glyph;
        int cols = (w - 2 * margin - 2 * pad) / glyph, widest = 0;
        if (cols > PAUSE_NOTICE_COLS_MAX) cols = PAUSE_NOTICE_COLS_MAX;
        if (cols < 16) continue;
        memset(n, 0, sizeof(*n));
        if (!pause_notice_wrap(n, k_pause_notice_head, cols, 0)) continue;
        if (why[0]) {
            n->count++;                                  /* a blank line between paragraphs */
            if (n->count >= PAUSE_NOTICE_LINES_MAX || !pause_notice_wrap(n, why, cols, 0)) continue;
        }
        n->count++;
        if (n->count >= PAUSE_NOTICE_LINES_MAX || !pause_notice_wrap(n, k_pause_notice_hint, cols, 1))
            continue;
        n->glyph = glyph;
        n->line_h = glyph + glyph / 2;
        n->h = n->count * n->line_h - glyph / 2 + 2 * pad;
        if (n->h > h - 2 * margin) continue;
        for (int i = 0; i < n->count; i++) {
            const int len = (int)strlen(n->line[i]);
            if (len > widest) widest = len;
        }
        n->w = widest * glyph + 2 * pad;
        n->x = (w - n->w) / 2;
        n->y = (h - n->h) / 2;
        return 1;
    }
    memset(n, 0, sizeof(*n));
    return 0;
}

/* Draws the notice: a dark panel with a light edge, then its lines. 1 when every call drew. */
static int pause_notice_paint(SDL_Renderer *ren, const PauseNotice *n) {
    const SDL_FRect panel = { (float)n->x, (float)n->y, (float)n->w, (float)n->h };
    const float scale = (float)(n->glyph / SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE);
    int ok = 1;
    ok &= SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    ok &= SDL_SetRenderDrawColor(ren, 24, 24, 28, 240);
    ok &= SDL_RenderFillRect(ren, &panel);
    ok &= SDL_SetRenderDrawColor(ren, 96, 96, 104, 255);
    ok &= SDL_RenderRect(ren, &panel);
    ok &= SDL_SetRenderScale(ren, scale, scale);
    for (int i = 0; i < n->count; i++) {
        if (!n->line[i][0]) continue;
        if (n->dim[i]) ok &= SDL_SetRenderDrawColor(ren, 176, 176, 184, 255);
        else ok &= SDL_SetRenderDrawColor(ren, 240, 240, 240, 255);
        ok &= SDL_RenderDebugText(ren, (float)(n->x + n->glyph) / scale,
                                  (float)(n->y + n->glyph + i * n->line_h) / scale, n->line[i]);
    }
    ok &= SDL_SetRenderScale(ren, 1.0f, 1.0f);
    return ok;
}

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST   /* that test links no pages (#6118) */
/* The menu opens for the reason of the pause, with the prompts of what the game was played with:
 * its pad's, or buttons to tap after a finger (#5924). */
static void gui_pause_open_pages(NkOverlayHost *host) {
    nk_overlay_host_open(host, sched_pause_source() == SR_PAUSE_SRC_PAD_LOST
                                   ? NK_OVERLAY_OPEN_PAD_LOST : NK_OVERLAY_OPEN_USER,
                         sdl3vk_pad_in_use());
    if (sdl3vk_last_input_touch()) nk_overlay_host_opened_by_touch(host);
}
#endif

/* While the pause has no pages: Esc or F1 (not a key's repeat) and the pad's back button (east,
 * or south when the player confirms with east) resume. Guide resumes from any pause (gui_pause_input). */
static int pause_bare_key_resumes(const SDL_Event *ev, bool confirm_east) {
    switch (ev->type) {
    case SDL_EVENT_KEY_DOWN:
        return !ev->key.repeat && (ev->key.key == SDLK_ESCAPE || ev->key.key == SDLK_F1);
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        return ev->gbutton.button ==
               (confirm_east ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST);
    default:
        return 0;
    }
}
#endif /* SR_SDL3VK */

#ifdef _WIN32
/* ---- the notice on the GDI window (#2151) -----------------------------------------------------
 * A band of text over the foot of the picture. It is composed once for the window's size into a
 * memory bitmap and copied after each frame, and the frame is drawn around it (a clip), so
 * neither flickers. It exists on the window only: the frame copy that captures and recordings
 * read is never touched. */
typedef struct {
    HDC dc;                      /* the composed band, or NULL */
    HBITMAP bitmap;
    HGDIOBJ stock_bitmap;        /* the DC's own, put back before the DC is deleted */
    int client_w, client_h;      /* the client area it was last composed for; 0 before any */
    int h;                       /* its height: whole lines, at most half the client area; 0 when
                                    it could not be made at that size */
    int said;                    /* that failure was said (once a run) */
} GdiNoticeBand;

static GdiNoticeBand s_gdi_band;   /* the window's */

static void gdi_notice_band_release(GdiNoticeBand *b) {
    if (b->dc && b->stock_bitmap) SelectObject(b->dc, b->stock_bitmap);
    if (b->dc) DeleteDC(b->dc);
    if (b->bitmap) DeleteObject(b->bitmap);
    b->dc = NULL;
    b->bitmap = NULL;
    b->stock_bitmap = NULL;
    b->client_w = b->client_h = b->h = 0;
}

/* The band for this client area, composed when the area is not the one it was last composed
 * for: its height, or 0 when it cannot be made at this size, which is said once a run (another
 * size is tried again). The words are in the system's message font, wrapped to the window's
 * width; a window too small for all of them shows the whole lines that fit in its lower half. */
static int gdi_notice_band(GdiNoticeBand *b, HDC target, int client_w, int client_h,
                           NkRenderFallback fallback) {
    const char *head, *text, *hint;
    char line[400];
    if (client_w <= 0 || client_h <= 0) return 0;
    if (b->client_w == client_w && b->client_h == client_h) return b->h;
    gdi_notice_band_release(b);
    if (!render_notice_words(fallback, &head, &text, &hint)) return 0;
    snprintf(line, sizeof(line), "%s: %s %s.", head, text, hint);
    b->client_w = client_w;
    b->client_h = client_h;

    NONCLIENTMETRICSA metrics;
    HFONT font = NULL;
    memset(&metrics, 0, sizeof(metrics));
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoA(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0))
        font = CreateFontIndirectA(&metrics.lfMessageFont);
    b->dc = CreateCompatibleDC(target);
    if (b->dc) {
        HGDIOBJ stock_font = SelectObject(b->dc, font ? (HGDIOBJ)font : GetStockObject(DEFAULT_GUI_FONT));
        TEXTMETRICA tm;
        memset(&tm, 0, sizeof(tm));
        (void)GetTextMetricsA(b->dc, &tm);
        const int line_h = tm.tmHeight > 0 ? (int)tm.tmHeight : 16;
        const int pad_x = line_h / 2 > 4 ? line_h / 2 : 4;
        const int pad_y = line_h / 3 > 3 ? line_h / 3 : 3;
        RECT measure = { 0, 0, client_w - 2 * pad_x, 0 };
        int h = 0;
        if (measure.right > 0 &&
            DrawTextA(b->dc, line, -1, &measure, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_CALCRECT) > 0)
            h = (int)measure.bottom + 2 * pad_y;
        if (h > client_h / 2) h = client_h / 2;
        if (h >= line_h + 2 * pad_y) b->bitmap = CreateCompatibleBitmap(target, client_w, h);
        if (b->bitmap) {
            RECT all = { 0, 0, client_w, h };
            RECT edge = { 0, 0, client_w, 1 };
            RECT words = { pad_x, pad_y, client_w - pad_x, h - pad_y };
            b->stock_bitmap = SelectObject(b->dc, b->bitmap);
            SetBkColor(b->dc, RGB(24, 24, 28));
            ExtTextOutA(b->dc, 0, 0, ETO_OPAQUE, &all, "", 0, NULL);
            SetBkColor(b->dc, RGB(96, 96, 104));
            ExtTextOutA(b->dc, 0, 0, ETO_OPAQUE, &edge, "", 0, NULL);
            SetBkMode(b->dc, TRANSPARENT);
            SetTextColor(b->dc, RGB(240, 240, 240));
            /* DT_EDITCONTROL: a line that does not fit whole is not drawn. */
            DrawTextA(b->dc, line, -1, &words, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
            b->h = h;
        }
        SelectObject(b->dc, stock_font);
    }
    if (font) DeleteObject(font);
    if (!b->bitmap) {
        /* Nothing is kept but the size that failed, so the next frame at it does not try again. */
        if (b->dc) DeleteDC(b->dc);
        b->dc = NULL;
        if (!b->said) {
            b->said = 1;
            fprintf(stderr, "RENDER_NOTICE: the notice could not be drawn on the GDI window "
                            "(%d x %d)\n", client_w, client_h);
        }
    }
    return b->h;
}

/* Before the frame is drawn on the GDI window: while the render notice shows, its band is made
 * for this client area and the frame is clipped around it. Returns the band's height; 0 with no
 * notice, and then the DC is as it was. */
static int gdi_notice_begin(HDC dc, int client_w, int client_h, const RenderNotice *notice,
                            GdiNoticeBand *band) {
    int band_h = 0;
    if (render_notice_shows(notice, 0))
        band_h = gdi_notice_band(band, dc, client_w, client_h, notice->fallback);
    else if (band->dc)
        gdi_notice_band_release(band);
    if (band_h) ExcludeClipRect(dc, 0, client_h - band_h, client_w, client_h);
    return band_h;
}

/* After the frame: the clip is lifted and the band is copied over the foot of the picture. */
static void gdi_notice_end(HDC dc, int client_w, int client_h, int band_h, const GdiNoticeBand *band) {
    if (!band_h) return;
    SelectClipRgn(dc, NULL);
    BitBlt(dc, 0, client_h - band_h, client_w, band_h, band->dc, 0, 0, SRCCOPY);
}

/* ---- the message dialog and the save list on the GDI window (#5899) ---------------------------
 * This window has no in-game UI pass, so the dialogs a game opens are drawn here with GDI: the
 * same state (msgdialog_overlay.h, dialog_ui.h), buttons and words as the Vulkan window's, in
 * the system's message font, whose linked fonts draw every script Windows has a font for. The
 * panel is composed into a memory bitmap for each frame and copied after the frame, which is
 * drawn around it (a clip), as the notice's band is. It exists on the window only: captures and
 * recordings never hold it. A message longer than its room scrolls, as in the Vulkan window. */
typedef struct {
    HDC dc;                      /* the composed panel, or NULL */
    HBITMAP bitmap;
    HGDIOBJ stock_bitmap;
    RECT at;                     /* where it goes in the client area */
} GdiDialogPanel;

#define GDI_DIALOG_GROUND RGB(24, 24, 28)
#define GDI_DIALOG_EDGE RGB(96, 96, 104)
#define GDI_DIALOG_WORDS RGB(240, 240, 240)
#define GDI_DIALOG_MUTED RGB(176, 176, 184)
#define GDI_DIALOG_BUTTON RGB(48, 48, 56)
#define GDI_DIALOG_CURSOR RGB(143, 184, 242)     /* the cursor's button or row: light, dark words */
#define GDI_DIALOG_CURSOR_WORDS RGB(16, 16, 20)

static void gdi_dialog_panel_release(GdiDialogPanel *p) {
    if (p->dc && p->stock_bitmap) SelectObject(p->dc, p->stock_bitmap);
    if (p->dc) DeleteDC(p->dc);
    if (p->bitmap) DeleteObject(p->bitmap);
    memset(p, 0, sizeof(*p));
}

static void gdi_dialog_fill(HDC dc, int x0, int y0, int x1, int y1, COLORREF colour) {
    const RECT r = { x0, y0, x1, y1 };
    SetBkColor(dc, colour);
    ExtTextOutW(dc, 0, 0, ETO_OPAQUE, &r, L"", 0, NULL);
}

/* A box with a one-pixel edge, two for the cursor's. */
static void gdi_dialog_box(HDC dc, const RECT *r, int cursor) {
    const int t = cursor ? 2 : 1;
    gdi_dialog_fill(dc, r->left, r->top, r->right, r->bottom, cursor ? GDI_DIALOG_WORDS : GDI_DIALOG_EDGE);
    gdi_dialog_fill(dc, r->left + t, r->top + t, r->right - t, r->bottom - t,
                    cursor ? GDI_DIALOG_CURSOR : GDI_DIALOG_BUTTON);
}

/* One of this project's own UTF-8 strings, or a save's title, on one line in `r`. */
static void gdi_dialog_line(HDC dc, const char *utf8, RECT r, COLORREF colour, UINT format) {
    WCHAR wide[SAVELIST_TITLE_MAX + 64];
    const int cap = (int)(sizeof(wide) / sizeof(wide[0]));
    if (!MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wide, cap)) return;
    SetTextColor(dc, colour);
    DrawTextW(dc, wide, -1, &r, format | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
}

/* Compose the open dialog for this client area in letters `text_px` high (0: the system's message
 * font as it is): `msg` when the message dialog is open (`top` is its first line while it
 * scrolls), else `list`, whose question is drawn as a message with the save it is about as its
 * heading. DIALOG_UI_DRAWN with the panel in `p` and the lines or rows shown in `lines`;
 * DIALOG_UI_NO_ROOM when the client area cannot hold the buttons and one line, or one row, at
 * this size; DIALOG_UI_FAILED when GDI gave no bitmap to draw on. */
static DialogUiResult gdi_dialog_compose_at(GdiDialogPanel *p, HDC target, int client_w, int client_h,
                                            const MsgDialogOverlay *msg, int top,
                                            const SaveListOverlay *list, DialogUiLines *lines,
                                            int text_px) {
    const MsgDialogOverlay *q = msg && msg->status == MSGDIALOG_OVERLAY_OPEN ? msg
                              : list && list->status == SAVELIST_OVERLAY_CONFIRM ? &list->confirm : NULL;
    const char *head = q && q != msg ? savelist_entry_words(&list->rows[list->cursor],
                                                            NK_UI_STR(RUNTIME_SAVES_EMPTY),
                                                            NK_UI_STR(RUNTIME_SAVES_SAVE)) : NULL;
    DialogUiResult result = DIALOG_UI_FAILED;
    NONCLIENTMETRICSW metrics;
    HFONT font = NULL;
    memset(lines, 0, sizeof(*lines));
    gdi_dialog_panel_release(p);
    if (!q && !(list && list->status == SAVELIST_OVERLAY_OPEN && list->count > 0)) return DIALOG_UI_FAILED;
    if (client_w <= 0 || client_h <= 0) return DIALOG_UI_NO_ROOM;
    memset(&metrics, 0, sizeof(metrics));
    metrics.cbSize = sizeof(metrics);
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)) {
        if (text_px > 0) {
            metrics.lfMessageFont.lfHeight = -text_px;
            metrics.lfMessageFont.lfWidth = 0;
        }
        font = CreateFontIndirectW(&metrics.lfMessageFont);
    }
    p->dc = CreateCompatibleDC(target);
    if (!p->dc) {
        if (font) DeleteObject(font);
        return DIALOG_UI_FAILED;
    }
    HGDIOBJ stock_font = SelectObject(p->dc, font ? (HGDIOBJ)font : GetStockObject(DEFAULT_GUI_FONT));
    TEXTMETRICW tm;
    memset(&tm, 0, sizeof(tm));
    (void)GetTextMetricsW(p->dc, &tm);
    const int line_h = tm.tmHeight > 0 ? (int)tm.tmHeight : 16;
    const int pad = line_h, gap = line_h / 2, margin = line_h / 2;
    const int button_h = line_h + gap;
    int panel_w = client_w - 2 * margin;
    if (panel_w > 34 * line_h) panel_w = 34 * line_h;
    const int inner = panel_w - 2 * pad;
    /* Two buttons side by side: narrower in a narrow window, never under a label's room. */
    int button_w = 6 * line_h;
    if (2 * button_w + gap > inner) button_w = (inner - gap) / 2;
    const int room = client_h - 2 * margin;
    int panel_h = 0, hint = 1;
    SetBkMode(p->dc, TRANSPARENT);

    if (q) {
        WCHAR text[MSGDIALOG_TEXT_MAX + 32];
        int units = 0, total = 0, scroll = 0;
        if (q->error_mode) {
            char code[64];
            snprintf(code, sizeof(code), NK_UI_STR(RUNTIME_DIALOG_ERROR), (unsigned)q->error_code);
            units = MultiByteToWideChar(CP_UTF8, 0, code, -1, text, (int)(sizeof(text) / sizeof(text[0]))) - 1;
        } else {
            for (; units < q->len && units < MSGDIALOG_TEXT_MAX - 1 && q->text[units]; units++)
                text[units] = (WCHAR)q->text[units];
        }
        if (units < 0) units = 0;
        text[units] = 0;
        if (units && inner > 0) {
            RECT measure = { 0, 0, inner, 0 };
            DrawTextW(p->dc, text, units, &measure, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
            total = ((int)measure.bottom + line_h - 1) / line_h;
            if (total < 1) total = 1;
        }
        /* The panel's padding, the heading, the buttons with the space over them, the controls. */
        int fixed = 2 * pad + (head ? line_h + gap : 0) + (total ? gap : 0) + button_h + gap + line_h;
        int fits = (room - fixed) / line_h;
        if (total > fits) {
            scroll = 1;
            fixed += line_h;                 /* the line that says more follows */
            fits = (room - fixed) / line_h;
            if (fits < 1) {                  /* the controls line gives way first */
                hint = 0;
                fixed -= line_h + gap;
                fits = (room - fixed) / line_h;
            }
        } else if (!total && fixed > room) {
            hint = 0;
            fixed -= line_h + gap;
        }
        const int shown = scroll ? fits : total;
        const int buttons_w = q->yesno ? 2 * button_w + gap : button_w;
        if (button_w < 3 * line_h || fixed > room || (total && shown < 1)) {
            result = DIALOG_UI_NO_ROOM;
        } else {
            int first = scroll ? top : 0;
            if (first > total - shown) first = total - shown;
            if (first < 0) first = 0;
            panel_h = fixed + shown * line_h;
            p->bitmap = CreateCompatibleBitmap(target, panel_w, panel_h);
            if (p->bitmap) {
                int y = pad;
                p->stock_bitmap = SelectObject(p->dc, p->bitmap);
                gdi_dialog_fill(p->dc, 0, 0, panel_w, panel_h, GDI_DIALOG_EDGE);
                gdi_dialog_fill(p->dc, 1, 1, panel_w - 1, panel_h - 1, GDI_DIALOG_GROUND);
                if (head) {
                    const RECT r = { pad, y, pad + inner, y + line_h };
                    gdi_dialog_line(p->dc, head, r, GDI_DIALOG_MUTED, DT_LEFT);
                    y += line_h + gap;
                }
                if (total) {
                    /* Whole lines only: the text is drawn `first` lines up, behind a clip. */
                    RECT words = { pad, y - first * line_h, pad + inner, y + (total - first) * line_h };
                    const int saved = SaveDC(p->dc);
                    IntersectClipRect(p->dc, pad, y, pad + inner, y + shown * line_h);
                    SetTextColor(p->dc, GDI_DIALOG_WORDS);
                    DrawTextW(p->dc, text, units, &words, DT_LEFT | DT_WORDBREAK | DT_NOPREFIX | DT_EDITCONTROL);
                    RestoreDC(p->dc, saved);
                    y += shown * line_h;
                    if (scroll) {
                        const int above = first > 0, below = first + shown < total;
                        const RECT r = { pad, y, pad + inner, y + line_h };
                        gdi_dialog_line(p->dc, above && below ? NK_UI_STR(RUNTIME_DIALOG_MORE_BOTH)
                                               : below        ? NK_UI_STR(RUNTIME_DIALOG_MORE_BELOW)
                                                              : NK_UI_STR(RUNTIME_DIALOG_MORE_ABOVE),
                                        r, GDI_DIALOG_CURSOR, DT_LEFT);
                        y += line_h;
                    }
                    y += gap;
                }
                int x = pad + (inner - buttons_w) / 2;
                for (int b = 0; b < (q->yesno ? 2 : 1); b++) {
                    const RECT r = { x, y, x + button_w, y + button_h };
                    gdi_dialog_box(p->dc, &r, q->cursor == b);
                    gdi_dialog_line(p->dc, !q->yesno ? NK_UI_STR(RUNTIME_DIALOG_OK)
                                           : b       ? NK_UI_STR(RUNTIME_DIALOG_NO)
                                                     : NK_UI_STR(RUNTIME_DIALOG_YES),
                                    r, q->cursor == b ? GDI_DIALOG_CURSOR_WORDS : GDI_DIALOG_WORDS, DT_CENTER);
                    x += button_w + gap;
                }
                y += button_h + gap;
                if (hint) {
                    char controls[128];
                    const RECT r = { pad, y, pad + inner, y + line_h };
                    snprintf(controls, sizeof(controls), "%s%s",
                             scroll ? NK_UI_STR(RUNTIME_DIALOG_HINT_SCROLL) : "",
                             q->yesno ? NK_UI_STR(RUNTIME_DIALOG_HINT_CHOOSE) : NK_UI_STR(RUNTIME_DIALOG_HINT));
                    gdi_dialog_line(p->dc, controls, r, GDI_DIALOG_MUTED, DT_CENTER);
                }
                lines->first = first;
                lines->shown = shown;
                lines->total = total;
                result = DIALOG_UI_DRAWN;
            }
        }
    } else {
        static const char *const heads[] = { NK_UI_STR(RUNTIME_SAVES_LOAD), NK_UI_STR(RUNTIME_SAVES_SAVE),
                                             NK_UI_STR(RUNTIME_SAVES_DELETE) };
        const int row_h = line_h + gap, row_step = row_h + gap / 2;
        /* The panel's padding, the heading, where the cursor is, the controls. */
        int fixed = 2 * pad + 2 * line_h + gap + gap + line_h;
        int rows = (room - fixed) / row_step;
        if (rows < 1) {
            hint = 0;
            fixed -= gap + line_h;
            rows = (room - fixed) / row_step;
        }
        if (rows > SAVELIST_PAGE_ROWS) rows = SAVELIST_PAGE_ROWS;
        if (rows > list->count) rows = list->count;
        if (inner < 8 * line_h || rows < 1) {
            result = DIALOG_UI_NO_ROOM;
        } else {
            const int first = savelist_first_row_of(list, rows);
            panel_h = fixed + rows * row_step;
            p->bitmap = CreateCompatibleBitmap(target, panel_w, panel_h);
            if (p->bitmap) {
                char position[32];
                int y = pad;
                p->stock_bitmap = SelectObject(p->dc, p->bitmap);
                gdi_dialog_fill(p->dc, 0, 0, panel_w, panel_h, GDI_DIALOG_EDGE);
                gdi_dialog_fill(p->dc, 1, 1, panel_w - 1, panel_h - 1, GDI_DIALOG_GROUND);
                const RECT head_at = { pad, y, pad + inner, y + line_h };
                gdi_dialog_line(p->dc, heads[list->mode <= SAVELIST_MODE_DELETE ? list->mode : SAVELIST_MODE_LOAD],
                                head_at, GDI_DIALOG_WORDS, DT_LEFT);
                y += line_h;
                snprintf(position, sizeof(position), NK_UI_STR(RUNTIME_SAVES_POSITION), list->cursor + 1,
                         list->count);
                const RECT position_at = { pad, y, pad + inner, y + line_h };
                gdi_dialog_line(p->dc, position, position_at, GDI_DIALOG_MUTED, DT_LEFT);
                y += line_h + gap;
                for (int shown = 0; shown < rows; shown++) {
                    const SaveListEntry *e = &list->rows[first + shown];
                    const int at_cursor = first + shown == list->cursor;
                    const RECT r = { pad, y, pad + inner, y + row_h };
                    RECT title = { r.left + gap, r.top, r.right - gap, r.bottom };
                    gdi_dialog_box(p->dc, &r, at_cursor);
                    if (e->when[0]) {
                        /* The date keeps its width at the row's end; the title takes the rest. */
                        SIZE when = { 0, 0 };
                        (void)GetTextExtentPoint32A(p->dc, e->when, (int)strlen(e->when), &when);
                        gdi_dialog_line(p->dc, e->when, title,
                                        at_cursor ? GDI_DIALOG_CURSOR_WORDS : GDI_DIALOG_MUTED, DT_RIGHT);
                        title.right -= when.cx + gap;
                    }
                    if (title.right > title.left)
                        gdi_dialog_line(p->dc, savelist_entry_words(e, NK_UI_STR(RUNTIME_SAVES_EMPTY),
                                                                    NK_UI_STR(RUNTIME_SAVES_SAVE)),
                                        title, at_cursor ? GDI_DIALOG_CURSOR_WORDS
                                               : e->exists ? GDI_DIALOG_WORDS : GDI_DIALOG_MUTED, DT_LEFT);
                    y += row_step;
                }
                if (hint) {
                    const RECT r = { pad, y + gap / 2, pad + inner, y + gap / 2 + line_h };
                    gdi_dialog_line(p->dc, NK_UI_STR(RUNTIME_SAVES_HINT), r, GDI_DIALOG_MUTED, DT_CENTER);
                }
                lines->first = first;
                lines->shown = rows;
                lines->total = list->count;
                result = DIALOG_UI_DRAWN;
            }
        }
    }
    SelectObject(p->dc, stock_font);
    if (font) DeleteObject(font);
    if (result != DIALOG_UI_DRAWN) {
        gdi_dialog_panel_release(p);
        return result;
    }
    p->at.left = (client_w - panel_w) / 2;
    p->at.top = (client_h - panel_h) / 2;
    p->at.right = p->at.left + panel_w;
    p->at.bottom = p->at.top + panel_h;
    return DIALOG_UI_DRAWN;
}

/* The smallest letters a dialog is drawn in, in pixels: under it nothing can be read. */
#define GDI_DIALOG_TEXT_MIN_PX 9

/* The open dialog for this client area (gdi_dialog_compose_at), in the system's message font, or
 * in `text_px` high letters when the caller knows the size (0 otherwise). At a large text size a
 * small window cannot hold the question and its buttons: the letters are then made smaller, a
 * fifth at a time, until it fits, as the Vulkan window's layout does, down to
 * GDI_DIALOG_TEXT_MIN_PX. DIALOG_UI_NO_ROOM only when it does not fit there either. */
static DialogUiResult gdi_dialog_compose_sized(GdiDialogPanel *p, HDC target, int client_w, int client_h,
                                               const MsgDialogOverlay *msg, int top,
                                               const SaveListOverlay *list, DialogUiLines *lines,
                                               int text_px) {
    DialogUiResult result = gdi_dialog_compose_at(p, target, client_w, client_h, msg, top, list, lines,
                                                  text_px);
    if (result != DIALOG_UI_NO_ROOM) return result;
    if (text_px <= 0) {
        NONCLIENTMETRICSW metrics;
        memset(&metrics, 0, sizeof(metrics));
        metrics.cbSize = sizeof(metrics);
        text_px = SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0)
                      ? abs((int)metrics.lfMessageFont.lfHeight) : 0;
        if (text_px <= 0) text_px = 12;
    }
    while (result == DIALOG_UI_NO_ROOM && text_px > GDI_DIALOG_TEXT_MIN_PX) {
        text_px = text_px * 4 / 5;
        if (text_px < GDI_DIALOG_TEXT_MIN_PX) text_px = GDI_DIALOG_TEXT_MIN_PX;
        result = gdi_dialog_compose_at(p, target, client_w, client_h, msg, top, list, lines, text_px);
    }
    return result;
}

static DialogUiResult gdi_dialog_compose(GdiDialogPanel *p, HDC target, int client_w, int client_h,
                                         const MsgDialogOverlay *msg, int top,
                                         const SaveListOverlay *list, DialogUiLines *lines) {
    return gdi_dialog_compose_sized(p, target, client_w, client_h, msg, top, list, lines, 0);
}

/* Around the frame on the GDI window, as the notice's two calls: before it the panel's place is
 * taken out of the clip, after it the panel is copied there. */
static void gdi_dialog_begin(HDC dc, const GdiDialogPanel *p) {
    if (p->dc) ExcludeClipRect(dc, p->at.left, p->at.top, p->at.right, p->at.bottom);
}

static int gdi_dialog_end(HDC dc, const GdiDialogPanel *p) {
    if (!p->dc) return 1;
    SelectClipRgn(dc, NULL);
    return BitBlt(dc, p->at.left, p->at.top, p->at.right - p->at.left, p->at.bottom - p->at.top, p->dc,
                  0, 0, SRCCOPY) != 0;
}

/* The key a dialog on the GDI window takes for itself, or -1: the arrows, Enter and X confirm, Esc
 * and Z answer No or cancel, as in the Vulkan window. A key's repeat (bit 30 of its lParam) is
 * none, so a key held from before the dialog opened answers nothing. */
static int gdi_dialog_key(WPARAM key, LPARAM state) {
    if (state & ((LPARAM)1 << 30)) return -1;
    switch (key) {
    case VK_LEFT:   return MSGDIALOG_KEY_LEFT;
    case VK_RIGHT:  return MSGDIALOG_KEY_RIGHT;
    case VK_UP:     return MSGDIALOG_KEY_UP;
    case VK_DOWN:   return MSGDIALOG_KEY_DOWN;
    case VK_RETURN:
    case 'X':       return MSGDIALOG_KEY_SELECT;
    case VK_ESCAPE:
    case 'Z':       return MSGDIALOG_KEY_CANCEL;
    default:        return -1;
    }
}

/* ---- the GDI window itself: its frame, its keys, its class ------------------------------------
 * Compiled for the selftest as well, which opens the window hidden and runs these as the
 * runtime does. */
static GdiDialogPanel s_gdi_dialog;   /* the open dialog's panel as the last frame drew it */

/* While a message dialog or a save list is open, the GDI window's key goes to it (wndproc). */
static int gui_gdi_dialog_take_key(WPARAM key, LPARAM state) {
    if (!sr_dialog_ui_active()) return 0;
    const int dialog_key = gdi_dialog_key(key, state);
    if (dialog_key >= 0) sr_dialog_ui_key((MsgDialogKey)dialog_key);
    return dialog_key >= 0;
}

/* A frame went to the GDI window with the open dialog composed as `dialog` says (`asked`), or
 * with none. As gui_ace_ui_done for the Vulkan window: a drawn dialog is acknowledged, so a
 * question may take Yes, and keys pressed before its first picture are dropped; one the window
 * has no room for is closed alone; a panel GDI could not make turns the dialogs off. */
static void gdi_dialog_done(int asked, const DialogUiReport *dialog) {
    if (!asked) {
        sr_dialog_ui_drawn(1);   /* a dialog that closed is off the window */
        return;
    }
    switch (dialog->result) {
    case DIALOG_UI_DRAWN:
        if (sr_dialog_ui_msg_awaiting_draw()) {
            MSG key;
            while (PeekMessageW(&key, s_hwnd, WM_KEYFIRST, WM_KEYLAST, PM_REMOVE)) { }
        }
        sr_dialog_ui_msg_lines(&dialog->lines);
        sr_dialog_ui_drawn(1);
        return;
    case DIALOG_UI_NO_ROOM:
    case DIALOG_UI_NO_GLYPH:
        sr_dialog_ui_unshown("the window is too small to show the whole dialog");
        return;
    case DIALOG_UI_FAILED:
        break;
    }
    s_dialog_ui_unavailable = 1;
    sr_dialog_ui_drawn(0);
}

/* Blit the converted frame (s_px), under the picture controls, into the GDI window. 1 = the frame was
 * drawn. */
static int gdi_blit(void) {
    if (!s_hwnd) return 0;
    HDC dc = GetDC(s_hwnd);
    if (!dc) return 0;
    RECT cr;
    if (!GetClientRect(s_hwnd, &cr)) {
        ReleaseDC(s_hwnd, dc);
        return 0;
    }
    /* The open message dialog or save list (#5899), on the window only, as the notice is. */
    DialogUiReport dialog;
    memset(&dialog, 0, sizeof(dialog));
    const int asked = sr_dialog_ui_active();
    if (asked)
        dialog.result = gdi_dialog_compose(&s_gdi_dialog, dc, (int)cr.right, (int)cr.bottom,
                                           sr_msgdialog_overlay_active() ? sr_msgdialog_overlay_view() : NULL,
                                           sr_dialog_ui_msg_top(),
                                           sr_savelist_overlay_active() ? sr_savelist_overlay_view() : NULL,
                                           &dialog.lines);
    else
        gdi_dialog_panel_release(&s_gdi_dialog);
    /* The render notice's band (#2151) is on the window only; s_px is never touched. */
    int band_h = gdi_notice_begin(dc, (int)cr.right, (int)cr.bottom, &s_render_notice, &s_gdi_band);
    gdi_dialog_begin(dc, &s_gdi_dialog);
    int scanlines = StretchDIBits(dc, 0, 0, cr.right, cr.bottom, 0, 0, PSP_W, PSP_H,
                                  gui_picture_px(s_px), &s_bmi, DIB_RGB_COLORS, SRCCOPY);
    gdi_notice_end(dc, (int)cr.right, (int)cr.bottom, band_h, &s_gdi_band);
    if (!gdi_dialog_end(dc, &s_gdi_dialog)) dialog.result = DIALOG_UI_FAILED;
    ReleaseDC(s_hwnd, dc);
    if (scanlines > 0) gdi_dialog_done(asked, &dialog);
    return scanlines > 0;
}

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE || m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    /* An open message dialog or save list takes its keys first, Esc among them (#5899). */
    if (m == WM_KEYDOWN && gui_gdi_dialog_take_key(w, l)) return 0;
    if (m == WM_KEYDOWN && w == VK_ESCAPE) { PostQuitMessage(0); return 0; }
    if (m == WM_GETMINMAXINFO) {
        /* No smaller than a dialog can be read in (dialog_ui.h): the client area's minimum. */
        RECT r = { 0, 0, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H };
        if (AdjustWindowRect(&r, (DWORD)GetWindowLongPtrW(h, GWL_STYLE), FALSE)) {
            MINMAXINFO *limits = (MINMAXINFO *)l;
            limits->ptMinTrackSize.x = r.right - r.left;
            limits->ptMinTrackSize.y = r.bottom - r.top;
        }
        return 0;
    }
    /* F1 hides the render notice (#2151): this window has no pause menu to do it. */
    if (m == WM_KEYDOWN && w == VK_F1) { gui_render_notice_dismiss(); return 0; }
    return DefWindowProcW(h, m, w, l);
}

/* The GDI window is a Unicode one, so its caption keeps the letters outside the PC's code page
 * (#5636). That takes the W function for the class, the window and the default procedure alike: a
 * class registered with RegisterClassA makes an ANSI window whatever creates it.
 * Returns 0, or the Win32 error that refused the class. */
static DWORD gdi_window_class_register(void) {
    WNDCLASSW wc = {0};
    wc.lpfnWndProc = wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"psp_recomp";
    wc.hCursor = LoadCursor(0, IDC_ARROW);
    DWORD error = RegisterClassW(&wc) ? 0u : GetLastError();
    /* A class left by an earlier gui_init is still the one this window needs. */
    return error == ERROR_CLASS_ALREADY_EXISTS ? 0u : error;
}

/* `title` is UTF-8, bounded by SR_WINDOW_TITLE_CAP as sr_window_title_format makes it; one that
 * does not convert leaves the plain SR_APP_TITLE. NULL as CreateWindowW, with its last error. */
static HWND gdi_window_create(const char *title, DWORD style, int x, int y, int w, int h) {
    WCHAR caption[SR_WINDOW_TITLE_CAP];   /* UTF-16 never takes more units than UTF-8 takes bytes */
    const int cap = (int)(sizeof(caption) / sizeof(caption[0]));
    if (!title || !MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, title, -1, caption, cap))
        MultiByteToWideChar(CP_UTF8, 0, SR_APP_TITLE, -1, caption, cap);
    return CreateWindowW(L"psp_recomp", caption, style, x, y, w, h, 0, 0, GetModuleHandleW(NULL), 0);
}
#endif /* _WIN32 */

#ifdef SR_SDL3VK
/* The window's keys and typed text go to the in-window keyboard while it is open, or to the
 * message dialog or the save list while one of those is (#3389; the utility slot keeps them
 * apart). The text input is claimed only then, so Escape opens the pause the rest of the time.
 * A dialog takes the arrows, Enter and Esc, and the typed X and Z the window's control table
 * gives Cross and Circle (the dialog's key switch is copied from pataport 8c47d59a, Danilo
 * Civati's, with the calls renamed). */
static void gui_claim_keyboard(void) {
    /* The whole in-window keyboard is the area a system screen keyboard (Android's) should leave
     * in view. Where it does not fit above that keyboard (a landscape screen), Android moves
     * nothing, so the name being typed, at the top, stays in view and the lower rows are the part
     * that is covered (#5527); the system keyboard's own Enter finishes the entry (#4003). A
     * dialog asks for nothing. Read as the claim starts. */
    if (sr_osk_overlay_active())
        sdl3vk_set_text_area_rows(0, PSP_H);
    else
        sdl3vk_set_text_area_rows(0, 0);
    sdl3vk_set_text_claim(sr_osk_overlay_active() ? SDL3VK_TEXT_OSK :
                         sr_dialog_ui_active() ? SDL3VK_TEXT_DIALOG : SDL3VK_TEXT_NONE);
}

static void sr_gui_feed_keyboard(void) {
    gui_claim_keyboard();
    Sdl3VkKeyEvent ev[32];
    int n = sdl3vk_take_key_events(ev, 32);
    for (int i = 0; i < n; i++) {
        if (sr_dialog_ui_active()) {
            switch (ev[i].key) {
            case SDL3VK_KEY_UP:     sr_dialog_ui_key(MSGDIALOG_KEY_UP); break;
            case SDL3VK_KEY_DOWN:   sr_dialog_ui_key(MSGDIALOG_KEY_DOWN); break;
            case SDL3VK_KEY_LEFT:   sr_dialog_ui_key(MSGDIALOG_KEY_LEFT); break;
            case SDL3VK_KEY_RIGHT:  sr_dialog_ui_key(MSGDIALOG_KEY_RIGHT); break;
            case SDL3VK_KEY_ENTER:
            case SDL3VK_KEY_DONE:   sr_dialog_ui_key(MSGDIALOG_KEY_SELECT); break;
            case SDL3VK_KEY_ESCAPE: sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL); break;
            case SDL3VK_KEY_DIALOG_TAP:    sr_dialog_ui_tap(ev[i].field, (int)ev[i].codepoint); break;
            case SDL3VK_KEY_DIALOG_SCROLL: sr_dialog_ui_scroll(ev[i].field, (int)ev[i].codepoint); break;
            case SDL3VK_KEY_TEXT:
                if (ev[i].codepoint == 'x' || ev[i].codepoint == 'X')
                    sr_dialog_ui_key(MSGDIALOG_KEY_SELECT);
                else if (ev[i].codepoint == 'z' || ev[i].codepoint == 'Z')
                    sr_dialog_ui_key(MSGDIALOG_KEY_CANCEL);
                break;
            default: break;
            }
            continue;
        }
        switch (ev[i].key) {
        case SDL3VK_KEY_CASE:      sr_osk_overlay_key(OSK_KEY_CASE); break;
        case SDL3VK_KEY_UP:        sr_osk_overlay_key(OSK_KEY_UP); break;
        case SDL3VK_KEY_DOWN:      sr_osk_overlay_key(OSK_KEY_DOWN); break;
        case SDL3VK_KEY_LEFT:      sr_osk_overlay_key(OSK_KEY_LEFT); break;
        case SDL3VK_KEY_RIGHT:     sr_osk_overlay_key(OSK_KEY_RIGHT); break;
        case SDL3VK_KEY_HOME:      sr_osk_overlay_key(OSK_KEY_HOME); break;
        case SDL3VK_KEY_END:       sr_osk_overlay_key(OSK_KEY_END); break;
        case SDL3VK_KEY_SELECT:    sr_osk_overlay_key(OSK_KEY_SELECT); break;
        case SDL3VK_KEY_ENTER:     sr_osk_overlay_key(OSK_KEY_ENTER); break;
        case SDL3VK_KEY_ESCAPE:    sr_osk_overlay_key(OSK_KEY_CANCEL); break;
        case SDL3VK_KEY_TAB:       sr_osk_overlay_key(OSK_KEY_CONFIRM); break;
        /* The system screen keyboard's Enter finishes the field (#4003): the guest's OSK gets
         * the text as if OK were chosen. */
        case SDL3VK_KEY_DONE:      sr_osk_overlay_key(OSK_KEY_CONFIRM); break;
        case SDL3VK_KEY_BACKSPACE: sr_osk_overlay_key(OSK_KEY_BACKSPACE); break;
        case SDL3VK_KEY_CELL:      sr_osk_overlay_tap(ev[i].field, (int)ev[i].codepoint); break;
        case SDL3VK_KEY_TEXT:      sr_osk_overlay_type(ev[i].codepoint); break;
        default: break;
        }
    }
}

/* The menu and Pause in background share the same two seconds between sessions (#6066). */
static uint64_t s_rooms_deadline_ns;
#if defined(SR_GUI_PRESENT_SELFTEST) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
static uint64_t gui_running_now_ns(void);
#else
static uint64_t gui_running_now_ns(void) { return SDL_GetTicksNS(); }
#endif

static int gui_rooms_over(uint64_t now) {
    return nk_overlay_rooms_over(&s_rooms_deadline_ns, sr_net_rooms_over(), now);
}

/* The player went to another window (#5865). Never in a run that something else drives or that is
 * being recorded: those go on as without the setting. In an online session the others would wait or
 * the lobby would log the player out, before the game's first picture the launcher may be asking
 * about a slow start, and with a message or the keyboard open the pause can't open: each of these
 * ends, so it is asked for again. So is an accepted one: the scheduler drops it
 * when a message opens first, and the menu ends the asking when it does open. */
static int s_picture_shown;
static int gui_dialog_automation(void);
static void sr_gui_focus_pause(void) {
    const char *video = getenv("SR_VIDEOREC_DIR"), *record = getenv("SR_RECORD");
    /* Also a recording that a person plays, whose dialogs wait for them (SR_RECORD_PLAYED). */
    if (gui_dialog_automation() || (record && record[0]) || (video && video[0])) return;
    if (s_picture_shown && gui_rooms_over(gui_running_now_ns())) {
        const SrPauseVerdict verdict = sched_pause_request(SR_PAUSE_SRC_FOCUS_LOST);
        if (verdict != SR_PAUSE_ACCEPTED && verdict != SR_PAUSE_ALREADY &&
            verdict != SR_PAUSE_REFUSED_KEYBOARD && verdict != SR_PAUSE_REFUSED_DIALOG) return;
    }
    sdl3vk_retry_focus_pause();
}

/* Esc, F1 or Guide (or the open pad going away) asks the scheduler for a pause. The request
 * only latches: the pause opens at the scheduler's next switch point, and a refused request
 * leaves the game running (sched.c logs why). The person's own request also hides the render
 * notice (#2151), whether or not the pause then opens. */
static void sr_gui_take_pause_request(void) {
    int request = sdl3vk_take_pause_request();
    if (request == SDL3VK_PAUSE_REQUEST_USER) gui_render_notice_dismiss();
    if (request == SDL3VK_PAUSE_REQUEST_NONE || !sr_sched_on) return;
    if (request == SDL3VK_PAUSE_REQUEST_FOCUS_LOST) {
        sr_gui_focus_pause();
        return;
    }
    SrPauseSource source = SR_PAUSE_SRC_USER;
    if (request == SDL3VK_PAUSE_REQUEST_PAD_LOST) source = SR_PAUSE_SRC_PAD_LOST;
    else if (request == SDL3VK_PAUSE_REQUEST_BACKGROUND) source = SR_PAUSE_SRC_BACKGROUND;
    (void)sched_pause_request(source);
}

/* Copies the presenter's input state. Only a copy after the presenter polled the host input
 * (sync_sdl_input below) moves the poll stamp the input-latency measure starts from. */
static void sync_sdl_input_state(void) {
    s_buttons = sdl3vk_buttons();
    sdl3vk_analog(&s_lx, &s_ly);
    {
        const NkInputProfile *prof = sdl3vk_get_input_profile();
        s_stick_dead_zone = prof ? ace_stick_host_counts(prof->axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner,
                                                         prof->axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner)
                                 : 0;
    }
    s_pad_present = sdl3vk_pad_present();
    sr_gui_feed_keyboard();
    sr_gui_take_pause_request();
}

/* After a poll of the host input (sdl3vk_poll, or a present, which polls). */
static void sync_sdl_input(void) {
    s_input_poll_ns = sched_host_now_ns();
    sync_sdl_input_state();
    /* This poll runs on the scheduler's thread. Stop on live input even
     * while the guest's next VBLANK or Ctrl latch is masked. */
    sched_auto_load_host_input(s_buttons, s_lx, s_ly);
}
#endif

#ifndef SR_GUI_PRESENT_SELFTEST
#if defined(SR_SDL3VK) || defined(_WIN32)
static bool sr_gui_is_headless_presenter(void) {
    const char *headless = getenv("SR_HEADLESS");
    if (headless && headless[0] && strcmp(headless, "0") != 0) return true;

    const char *driver = SDL_GetCurrentVideoDriver();
    return driver && (strcmp(driver, "dummy") == 0 ||
                      strcmp(driver, "offscreen") == 0);
}

#ifdef SR_SDL3VK
static void sr_gui_raise_sdl_window(void *context) {
    (void)context;
    (void)sdl3vk_raise_window();
}
#endif

#ifdef _WIN32
static void sr_gui_raise_gdi_window(void *context) {
    HWND window = (HWND)context;
    if (!window) return;
    BringWindowToTop(window);
    if (!SetForegroundWindow(window)) {
        fprintf(stderr, "gui_init: Win32 refused foreground activation for the game window\n");
    }
}
#endif

static void sr_gui_request_launcher_foreground(
    bool window_visible,
    void *context,
    SrGuiForegroundRequestFn raise_window,
    const char *backend
) {
    if (sr_gui_request_launcher_foreground_once(
            getenv("SR_BOOT_EVENT_FILE"), window_visible,
            sr_gui_is_headless_presenter(), &s_foreground_request_issued,
            context, raise_window)) {
        sr_gui_boot_event("BOOT_EVENT phase=window_foreground_requested backend=%s",
                          backend);
    }
}
#endif

/* PSP button bits (sceCtrl), named in src/core/nk_input_profile.h: SELECT 0x1, START 0x8,
 * UP 0x10, RIGHT 0x20, DOWN 0x40, LEFT 0x80, LTRIG 0x100, RTRIG 0x200, TRIANGLE 0x1000,
 * CIRCLE 0x2000, CROSS 0x4000, SQUARE 0x8000. One table, shared with the scripted-input
 * route language (src/rt/hle.c), so a live press and a scripted press cannot disagree. */
#ifdef _WIN32
static uint32_t read_keys(void) {
    uint32_t b = 0;
    #define K(vk,bit) do { if (GetAsyncKeyState(vk) & 0x8000) b |= (bit); } while (0)
    K(VK_RETURN, NK_PSP_BTN_START_BIT);         /* Enter  -> START  */
    K(VK_RSHIFT, NK_PSP_BTN_SELECT_BIT); K(VK_LSHIFT, NK_PSP_BTN_SELECT_BIT); /* Shift -> SELECT */
    K('X', NK_PSP_BTN_CROSS_BIT);               /* X -> CROSS   (confirm) */
    K('Z', NK_PSP_BTN_CIRCLE_BIT);              /* Z -> CIRCLE  (back)    */
    K('A', NK_PSP_BTN_SQUARE_BIT);              /* A -> SQUARE  */
    K('S', NK_PSP_BTN_TRIANGLE_BIT);            /* S -> TRIANGLE */
    K('Q', NK_PSP_BTN_LTRIGGER_BIT);            /* Q -> L */
    K('W', NK_PSP_BTN_RTRIGGER_BIT);            /* W -> R */
    K(VK_UP, NK_PSP_BTN_UP_BIT); K(VK_DOWN, NK_PSP_BTN_DOWN_BIT);
    K(VK_LEFT, NK_PSP_BTN_LEFT_BIT); K(VK_RIGHT, NK_PSP_BTN_RIGHT_BIT);
    #undef K
    return b;
}

#endif /* _WIN32: the keyboard fallback and the window class are Win32-only */

#if defined(SR_SDL3VK) || defined(_WIN32)
static void gui_release_presenter(void);
#endif
#endif /* !SR_GUI_PRESENT_SELFTEST */

#ifdef SR_SDL3VK
/* ---- Ace Mode's in-game UI (ace.h, gpu_sdl3vk/ace_ui.h) ---------------------------------------
 * Made once at start in an Ace run that shows any of it, for the render notice (#2151) when
 * one is due, or for the cheats marker (#2639) in a run that applies cheats; an authentic run
 * with nothing to say never makes it and never registers the presenter's UI pass. Without
 * SDL3_ttf, the UI fonts or the Vulkan backend the three features are off for the run, said
 * once, and the keyboard keeps today's path; cheats are then refused (gui_cheats_marker_init). */
#define ACE_NOTICE_NS 3000000000ull              /* the launch notice stays 3 s */
#define HOST_TOAST_NS 3000000000ull              /* a local host message stays 3 s */
#define HOST_TOAST_LONG_NS 6000000000ull         /* and one of three lines 6 s, to be read */
#define HOST_TOAST_LONG_CHARS 80u
#define HOST_TOAST_NOT_DRAWN UINT64_MAX          /* s_host_toast_until_ns before the first picture */
#define HOST_TOAST_PRESENTS_MAX 600u             /* presents a message waits to be drawn: 10 s at 60 */
#ifndef SR_GUI_PRESENT_SELFTEST
static NkOverlayFonts *s_ace_fonts;
static int s_ui_ready;                            /* the UI exists and its pass is registered */
#endif
static AceUi *s_ace_ui;
static int s_ace_keyboard_now;                    /* this present's keyboard is the UI pass's */
static int s_ace_ui_ready;                        /* ... and it is Ace Mode's: its features are on */
static uint64_t s_ace_first_frame_ns;             /* the first accepted present: the notice starts */
static char s_ace_words[ACE_WORDS_MAX];
static char s_host_toast_text[NK_GUEST_MEMORY_NOTIFICATION_MAX];
/* When the toast ends; HOST_TOAST_NOT_DRAWN while no shown picture has held it (#5925): its time,
 * s_host_toast_stays_ns, starts with the first one that does (gui_host_toast_shown). */
static uint64_t s_host_toast_until_ns;
static uint64_t s_host_toast_stays_ns;
static unsigned s_host_toast_presents;   /* presents begun since it was ready and not yet drawn */
static int s_ui_toast_drawn;             /* the in-progress present's pass drew the toast */
/* The toast's fields when it is an achievement unlock (#1316), and that achievement's badge
 * picture when the player has it in its badge folder. The player downloads the badges once
 * Achievements is on and the person is signed in, into <user data>/achievements-badges, the
 * unlocked picture as <badge name>.png; this side only reads that folder, never the network.
 * A picture that is missing, larger than a badge or not a PNG of at most 128 x 128 pixels leaves
 * the toast's drawn trophy (the player's own limits, nk_achievements.h). */
#define HOST_TOAST_BADGE_DIR "achievements-badges"
#define HOST_TOAST_BADGE_MAX_BYTES (64u * 1024u)
#define HOST_TOAST_BADGE_MAX_SIDE 128u
static NkGuestUnlockNotice s_host_toast_unlock;
static int s_host_toast_is_unlock;
/* A completed set or a loaded one: the game's title (nk_guest_memory_notification_set_completed,
 * nk_guest_memory_notification_set_loaded). */
static int s_host_toast_is_completed;
static int s_host_toast_is_loaded;
static int s_host_toast_loaded_empty; /* the loaded set has no achievements */
static char s_host_toast_game_title[NK_GUEST_MEMORY_NOTIFICATION_TITLE_MAX];
static char s_host_toast_detail[64];
static NkUiImage s_host_toast_badge;
static int s_host_toast_has_badge;
static int s_ui_dialog_asked; /* the in-progress present asked to draw a dialog (#3507) */
static DialogUiReport s_ui_dialog; /* ... and what ace_ui_record says became of it */
static int s_ui_cheats_marker_drawn; /* this present's UI pass drew the cheats marker */
/* The toast shows one of the runtime's own messages (gui_toast): its caption. */
static int s_host_toast_is_runtime;
static char s_runtime_toast_head[GUI_TOAST_HEAD_MAX];

#ifdef SR_GUI_PRESENT_SELFTEST
static int s_stub_toast_ui_ok = 1;
static unsigned s_stub_toast_ui_makes;
static int gui_toast_ui_make(char *error, size_t error_size) {
    s_stub_toast_ui_makes++;
    if (!s_stub_toast_ui_ok) snprintf(error, error_size, "selftest");
    return s_stub_toast_ui_ok;
}
#else
static int gui_ui_create(char *error, size_t error_size);
static int gui_toast_ui_make(char *error, size_t error_size) {
    return s_ui_ready || gui_ui_create(error, error_size);
}
#endif

/* The toast's clock. The present selftest moves it on, to hold the pictures back. */
#ifdef SR_GUI_PRESENT_SELFTEST
static uint64_t s_stub_toast_held_ns;
static uint64_t gui_host_toast_now(void) { return SDL_GetTicksNS() + s_stub_toast_held_ns; }
#else
static uint64_t gui_host_toast_now(void) { return SDL_GetTicksNS(); }
#endif

/* The toast is ready to be drawn; its time starts at its first shown picture. */
static void gui_host_toast_ready(uint64_t stays) {
    s_host_toast_until_ns = HOST_TOAST_NOT_DRAWN;
    s_host_toast_stays_ns = stays;
    s_host_toast_presents = 0u;
}

/* A picture that held the toast was shown: the first one starts the toast's time. */
static void gui_host_toast_shown(uint64_t now) {
    if (!s_host_toast_text[0] || s_host_toast_until_ns != HOST_TOAST_NOT_DRAWN) return;
    s_host_toast_until_ns = now + s_host_toast_stays_ns;
    if (s_host_toast_is_runtime)
        fprintf(stderr, "TOAST: shown: %s: %s\n", s_runtime_toast_head, s_host_toast_text);
}

/* Before a present: a toast no picture has shown yet waits for HOST_TOAST_PRESENTS_MAX presents,
 * so time without any present (a pause, a slow load) does not count. 1 when it has waited too
 * long; the caller drops it. */
static int gui_host_toast_waited_too_long(void) {
    if (s_host_toast_until_ns != HOST_TOAST_NOT_DRAWN) return 0;
    if (s_host_toast_presents < HOST_TOAST_PRESENTS_MAX) {
        s_host_toast_presents++;
        return 0;
    }
    fprintf(stderr, "TOAST: not shown (%u presents went by without drawing it): %s: %s\n",
            HOST_TOAST_PRESENTS_MAX,
            s_host_toast_is_runtime ? s_runtime_toast_head
                                    : nk_guest_memory_notification_caption(s_host_toast_text),
            s_host_toast_is_unlock ? s_host_toast_unlock.title
            : s_host_toast_is_completed || s_host_toast_is_loaded ? s_host_toast_game_title
                                                                  : s_host_toast_text);
    return 1;
}

/* Before a present, when no toast is showing and the player sent none: the runtime's oldest
 * waiting message becomes the toast, shown for 3 s; 1 when one did. The in-game UI is
 * made for the first one. A window that cannot make it says so once, and every message waiting
 * then or queued later is said on stderr as not shown. */
static int gui_runtime_toast_begin(void) {
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    gui_toast_lock();
    const unsigned waiting = s_gui_toast_count;
    gui_toast_unlock();
    if (!waiting) return 0;
    char error[200] = "";
    if (!gui_toast_ui_make(error, sizeof error)) {
        char why[sizeof s_gui_toast_why];
        snprintf(why, sizeof why, "the in-game UI is unavailable: %s", error[0] ? error : "unknown");
        gui_toast_close(why);
        return 0;
    }
    if (!gui_toast_take(head, sizeof head, text, sizeof text)) return 0;
    snprintf(s_host_toast_text, sizeof s_host_toast_text, "%s", text);
    snprintf(s_runtime_toast_head, sizeof s_runtime_toast_head, "%s", head);
    s_host_toast_is_runtime = 1;
    s_host_toast_is_unlock = 0;
    s_host_toast_is_completed = 0;
    s_host_toast_is_loaded = 0;
    s_host_toast_detail[0] = '\0';
    gui_host_toast_ready(strlen(text) > HOST_TOAST_LONG_CHARS ? HOST_TOAST_LONG_NS : HOST_TOAST_NS);
    return 1;
}
#ifndef SR_GUI_PRESENT_SELFTEST
static int s_host_toast_badge_refusal_named;
static int s_host_toast_worker_missing_named;

/* An unlock's badge is read and decoded on the scheduler's host worker (sched_host_work_submit),
 * never on the thread that presents frames, whose time a slow or network disk would take. The
 * toast waits for it and then shows whole, its picture or its drawn trophy; the picture is decoded once and shown for the whole toast (the UI backend keeps its
 * texture by the image's serial). */
typedef struct HostToastBadgeJob {
    char path[1200];
    NkUiImage image;        /* decoded when status is NK_UI_IMAGE_OK */
    NkUiImageStatus status;
    int present;            /* the file was there */
} HostToastBadgeJob;
static SrHostWork *s_host_toast_badge_work; /* the read on its way, or NULL */
static HostToastBadgeJob *s_host_toast_badge_job;

static void gui_host_toast_badge_drop(void) {
    if (s_host_toast_has_badge) nk_ui_image_free(&s_host_toast_badge);
    memset(&s_host_toast_badge, 0, sizeof s_host_toast_badge);
    s_host_toast_has_badge = 0;
}

/* The worker's part: the file, at most a badge's size, decoded within the badge limits. It reads
 * nothing but its job, and touches no guest state. */
static void gui_host_toast_badge_run(void *ctx) {
    HostToastBadgeJob *job = (HostToastBadgeJob *)ctx;
    job->present = 0;
    job->status = NK_UI_IMAGE_EMPTY;
    FILE *file = nk_fopen_utf8(job->path, "rb");
    if (!file) return;
    job->present = 1;
    unsigned char *bytes = (unsigned char *)malloc(HOST_TOAST_BADGE_MAX_BYTES + 1u);
    const size_t size = bytes ? fread(bytes, 1u, HOST_TOAST_BADGE_MAX_BYTES + 1u, file) : 0u;
    fclose(file);
    NkUiImageLimits limits;
    memset(&limits, 0, sizeof limits);
    limits.max_bytes = HOST_TOAST_BADGE_MAX_BYTES;
    limits.max_width = HOST_TOAST_BADGE_MAX_SIDE;
    limits.max_height = HOST_TOAST_BADGE_MAX_SIDE;
    job->status = bytes ? NK_UI_IMAGE_TOO_LARGE : NK_UI_IMAGE_DECODE_FAILED;
    if (bytes && size <= HOST_TOAST_BADGE_MAX_BYTES)
        job->status = nk_ui_image_decode_png(bytes, size, &limits, &job->image);
    free(bytes);
}

/* A job whose toast went first (the UI was released while it ran): its picture goes with it. */
static void gui_host_toast_badge_job_free(void *ctx) {
    HostToastBadgeJob *job = (HostToastBadgeJob *)ctx;
    if (!job) return;
    nk_ui_image_free(&job->image);
    free(job);
}

/* Sends the unlocked badge `name` (one to seven letters and digits, checked by the message
 * parser) to the worker, read from the player's badge folder under the player's file name for
 * it (nk_achievement_badge_file_name), never the name itself. 1 when the read is on its way.
 * Without the worker the toast keeps its drawn trophy, said once per run. */
static int gui_host_toast_badge_start(const char *name) {
    if (!name || !name[0]) return 0;
    char root[1024];
    char leaf[NK_ACH_BADGE_FILE_MAX];
    if (!nk_achievement_badge_file_name(name, false, leaf, sizeof leaf)) return 0;
    flash0_user_data_root(root, sizeof root);
    if (!root[0]) return 0;
    HostToastBadgeJob *job = (HostToastBadgeJob *)calloc(1u, sizeof *job);
    if (!job) return 0;
    const char sep = nk_platform_path_separator();
    const int n = snprintf(job->path, sizeof job->path, "%s%c%s%c%s", root, sep,
                           HOST_TOAST_BADGE_DIR, sep, leaf);
    if (n < 0 || (size_t)n >= sizeof job->path) {
        free(job);
        return 0;
    }
    SrHostWork *work =
        sched_host_work_submit(gui_host_toast_badge_run, gui_host_toast_badge_job_free, job);
    if (!work) {
        free(job);
        if (!s_host_toast_worker_missing_named) {
            s_host_toast_worker_missing_named = 1;
            fprintf(stderr, "HOST_NOTIFICATION: the host worker is unavailable, so achievement "
                            "badges are not read; the toast shows its drawn trophy\n");
        }
        return 0;
    }
    s_host_toast_badge_work = work;
    s_host_toast_badge_job = job;
    return 1;
}

/* The read has finished: its picture becomes the toast's. A file that is not there is the usual
 * case (not downloaded yet, or offline) and says nothing; one that is there but refused is named
 * once per run. */
static void gui_host_toast_badge_take(void) {
    HostToastBadgeJob *job = s_host_toast_badge_job;
    (void)sched_host_work_finish(s_host_toast_badge_work);
    s_host_toast_badge_work = NULL;
    s_host_toast_badge_job = NULL;
    if (job->present && job->status == NK_UI_IMAGE_OK) {
        s_host_toast_badge = job->image;
        s_host_toast_has_badge = 1;
    } else if (job->present && !s_host_toast_badge_refusal_named) {
        s_host_toast_badge_refusal_named = 1;
        fprintf(stderr, "HOST_NOTIFICATION: an achievement badge in the badge folder was refused "
                        "(%s); the toast shows its drawn trophy\n",
                nk_ui_image_status_name(job->status));
    }
    free(job); /* its picture, if any, is the toast's now */
}

/* The UI goes: a read still on its way is the worker's to free when it ends. */
static void gui_host_toast_release(void) {
    if (s_host_toast_badge_work) sched_host_work_abandon(s_host_toast_badge_work);
    s_host_toast_badge_work = NULL;
    s_host_toast_badge_job = NULL;
    gui_host_toast_badge_drop();
    s_host_toast_text[0] = '\0';
    s_host_toast_until_ns = 0u;
    s_host_toast_is_runtime = 0;
}
#else
static void gui_host_toast_badge_drop(void) { }
static int gui_host_toast_badge_start(const char *badge) { (void)badge; return 0; }
#endif /* !SR_GUI_PRESENT_SELFTEST */

/* A new message for the toast: an unlock's title, "N points" and badge, a completed set's game
 * title, a loaded set's game title and what is unlocked of it, or any other message as it came.
 * The mode (Casual) is not repeated on each notice: the game's page heading and Settings say it
 * once. */
static void gui_host_toast_begin(void) {
    NkGuestSetLoadedNotice loaded;
    s_host_toast_is_runtime = 0;
    s_host_toast_is_unlock =
        nk_guest_memory_notification_unlock(s_host_toast_text, &s_host_toast_unlock) ? 1 : 0;
    s_host_toast_is_completed =
        !s_host_toast_is_unlock &&
                nk_guest_memory_notification_set_completed(
                    s_host_toast_text, s_host_toast_game_title, sizeof s_host_toast_game_title)
            ? 1
            : 0;
    s_host_toast_is_loaded =
        !s_host_toast_is_unlock && !s_host_toast_is_completed &&
                nk_guest_memory_notification_set_loaded(s_host_toast_text, &loaded)
            ? 1
            : 0;
    s_host_toast_detail[0] = '\0';
    gui_host_toast_badge_drop();
    if (s_host_toast_is_completed)
        snprintf(s_host_toast_detail, sizeof s_host_toast_detail,
                 NK_UI_STR(RUNTIME_TOAST_COMPLETED_DETAIL));
    if (s_host_toast_is_loaded) {
        snprintf(s_host_toast_game_title, sizeof s_host_toast_game_title, "%s", loaded.title);
        s_host_toast_loaded_empty = loaded.total == 0u;
        if (loaded.total == 0u)
            snprintf(s_host_toast_detail, sizeof s_host_toast_detail,
                     NK_UI_STR(RUNTIME_TOAST_LOADED_NONE));
        else
            snprintf(s_host_toast_detail, sizeof s_host_toast_detail, NK_UI_STR(RUNTIME_TOAST_LOADED_COUNT),
                     (unsigned)loaded.unlocked, (unsigned)loaded.total);
    }
    if (!s_host_toast_is_unlock) return;
    if (s_host_toast_unlock.has_points)
        snprintf(s_host_toast_detail, sizeof s_host_toast_detail, "%u %s",
                 (unsigned)s_host_toast_unlock.points,
                 s_host_toast_unlock.points == 1u ? NK_UI_STR(RUNTIME_TOAST_POINT)
                                                  : NK_UI_STR(RUNTIME_TOAST_POINTS));
    (void)gui_host_toast_badge_start(s_host_toast_unlock.badge);
}

/* Before a frame is presented, outside the UI pass: the toast shown ends when its time is up,
 * and the player's next message, once that one has ended, is read here; an unlock's badge is read
 * and decoded on the host worker (gui_host_toast_badge_start), and the toast shows once that is
 * done. The pass itself only draws. */
static bool sr_host_notification(char *out, size_t out_size);
static void gui_host_toast_poll(void) {
    const uint64_t now = gui_host_toast_now();
#ifndef SR_GUI_PRESENT_SELFTEST
    if (s_host_toast_badge_work) {
        if (!sched_host_work_done(s_host_toast_badge_work)) return;
        gui_host_toast_badge_take();
        gui_host_toast_ready(HOST_TOAST_NS);
        return;
    }
#endif
    if (s_host_toast_text[0] && now < s_host_toast_until_ns && !gui_host_toast_waited_too_long()) return;
    if (s_host_toast_text[0] || s_host_toast_has_badge) {
        s_host_toast_text[0] = '\0';
        s_host_toast_until_ns = 0u;
        s_host_toast_is_unlock = 0;
        s_host_toast_is_completed = 0;
        s_host_toast_is_loaded = 0;
        s_host_toast_is_runtime = 0;
        gui_host_toast_badge_drop();
    }
    char notification[NK_GUEST_MEMORY_NOTIFICATION_MAX];
    if (!sr_host_notification(notification, sizeof notification)) {
        /* The player's messages go first; then the runtime's own (gui_toast). */
        (void)gui_runtime_toast_begin();
        return;
    }
    snprintf(s_host_toast_text, sizeof s_host_toast_text, "%s", notification);
    gui_host_toast_begin();
    /* Shown at once, unless its badge is on its way: until then nothing is drawn. */
#ifndef SR_GUI_PRESENT_SELFTEST
    if (!s_host_toast_badge_work)
#endif
        gui_host_toast_ready(HOST_TOAST_NS);
}

#ifndef SR_GUI_PRESENT_SELFTEST
/* ---- The player's local guest-memory channel -------------------------------------------------
 * A launch for which the player wants to read guest memory each frame names a local shared
 * arena in SR_GUEST_MEMORY_CHANNEL. driver.c calls the install below before memory is set up:
 * the arena becomes guest memory (sr_mem_adopt_arena) and each delivered VBLANK waits for the
 * player to say it has read that frame. This is local IPC only: no network, no achievement or
 * title knowledge. A named channel that cannot be used is refused (0): the run must not go on
 * with private memory the player cannot see. */
static NkGuestMemoryChannel s_guest_channel;
static int s_guest_channel_active;
static uint32_t s_guest_notification_seen;

static void gui_guest_memory_channel_vblank(void) {
    if (!s_guest_channel_active) return;
    if (!nk_platform_guest_memory_channel_sync_vblank(&s_guest_channel)) {
        fprintf(stderr, "GUEST_MEMORY_CHANNEL_STOPPED: the player stopped reading guest memory\n");
        nk_platform_guest_memory_channel_stop(&s_guest_channel);
        s_guest_channel_active = 0;
    }
}

/* The player creates the arena with the platform's size; one constant changed alone would make
 * every channel open refuse the launch. */
_Static_assert(SR_GUEST_ARENA_SIZE == NK_GUEST_MEMORY_ARENA_SIZE,
               "the runtime's guest arena and the player's channel arena differ");

int gui_guest_memory_channel_install(void) {
    const char *name = getenv("SR_GUEST_MEMORY_CHANNEL");
    if (!name || !name[0]) return 1;
    if (!nk_platform_guest_memory_channel_open(&s_guest_channel, name, SR_GUEST_ARENA_SIZE) ||
        !sr_mem_adopt_arena(s_guest_channel.arena, SR_GUEST_ARENA_SIZE)) return 0;
    s_guest_channel_active = 1;
    sched_set_vblank_host(gui_guest_memory_channel_vblank);
    return 1;
}

/* The player's oldest unread short message for the in-game toast, once each. */
static bool sr_host_notification(char *out, size_t out_size) {
    if (out && out_size) out[0] = '\0';
    if (!s_guest_channel_active || !out || out_size == 0u) return false;
    return nk_platform_guest_memory_channel_read_notification(&s_guest_channel,
                                                               &s_guest_notification_seen,
                                                               out, out_size);
}

#else
static const char *s_stub_host_notification;
static bool sr_host_notification(char *out, size_t out_size) {
    if (!s_stub_host_notification) return false;
    snprintf(out, out_size, "%s", s_stub_host_notification);
    s_stub_host_notification = NULL;
    return true;
}
#endif /* !SR_GUI_PRESENT_SELFTEST */

static int gui_ace_ui_pass(const Sdl3VkUiPass *p) {
    const AceConfig *ace = ace_effective();
    AceUiFrame f;
    AceReadoutView view;
    NkTouchPadView touch_pad;
    char logic[64];
    uint64_t now = gui_host_toast_now();
    s_ui_dialog_asked = 0;
    memset(&s_ui_dialog, 0, sizeof(s_ui_dialog));
    s_ui_cheats_marker_drawn = 0;
    s_memory_notice.drawn = 0;
    s_ui_toast_drawn = 0;
    memset(&f, 0, sizeof(f));
    f.pixel_w = (int)p->width;
    f.pixel_h = (int)p->height;
    {
        float pixels_per_point = 1.0f;
        f.display_scale = 1.0f;
        (void)sdl3vk_window_scales(&f.display_scale, &pixels_per_point);
    }
    f.now_s = (double)now / 1e9;
    /* The same accessibility choices as the pause overlay. */
    f.reduce_motion = nk_overlay_reduced_motion();
    f.high_contrast = nk_overlay_system_choice(getenv("SR_HIGH_CONTRAST_FOCUS"),
                                               nk_platform_high_contrast());
    /* The readout steps aside while the developer HUD shows. A UI made only for the render
     * notice is not Ace Mode's: it shows no readout and no launch notice. */
    if (s_ace_ui_ready && ace->readout && sdl3vk_hud_mode() == SDL3VK_HUD_OFF &&
        ace_readout_view(&view)) {
        f.readout = view.text;
        f.readout_warning = view.pc_limited;
    }
    /* Slowed 60 FPS logic, which the presenter hands over with the HUD off: under the readout,
     * not in the presenter's box in the readout's corner. */
    if (p->logic_slowed)
        f.logic_notice = sdl3vk_logic_notice_text(logic, sizeof(logic), p->logic_rate);
    /* The cheats marker (cheats.h), in any mode, for as long as the run applies cheats. */
    f.cheats_marker = sr_cheats_marker();
    if (s_ace_ui_ready && ace->notice && s_ace_first_frame_ns &&
        now - s_ace_first_frame_ns < ACE_NOTICE_NS) {
        double left = (double)(ACE_NOTICE_NS - (now - s_ace_first_frame_ns)) / 1e9;
        double shown = (double)(now - s_ace_first_frame_ns) / 1e9;
        f.notice_head = ace_tier_name();
        f.notice = s_ace_words[0] ? s_ace_words : NK_UI_STR(RUNTIME_ENHANCED_ON);
        /* It eases in and out over NK_UI_MOTION_BASE, or cuts with Reduce motion. */
        f.notice_alpha = 1.0f;
        if (!f.reduce_motion) {
            double edge = shown < left ? shown : left;
            if (edge < NK_UI_MOTION_BASE) f.notice_alpha = (float)(edge / NK_UI_MOTION_BASE);
        }
    }
    /* The user's movie captions (contract 10.28): words over the frame, never in it. */
    f.caption = ace_captions_words(g_ace_frame_caption);
    if (s_ace_keyboard_now && p->keyboard_hits) {
        f.keyboard = sr_osk_overlay_view();
        f.keyboard_hits = p->keyboard_hits;
    }
    /* The message dialog and the save list (#3389), in any mode: they are the console's own
     * dialogs, drawn over the frame at the window's resolution, never into it. */
    if (!s_dialog_box && sr_msgdialog_overlay_active()) {
        f.dialog = sr_msgdialog_overlay_view();
        f.dialog_top = sr_dialog_ui_msg_top();
    }
    if (!s_dialog_box && sr_savelist_overlay_active()) f.save_list = sr_savelist_overlay_view();
    f.dialog_hits = p->dialog_hits;
    /* The render notice (#2151), in any mode, until the person hides it. */
    const int keyboard_open = sr_osk_overlay_active() || sr_dialog_ui_active();
    const int render_shown = render_notice_shows(&s_render_notice, keyboard_open);
    const int memory_shown = !render_shown && memory_notice_shows(&s_memory_notice, keyboard_open);
    if (render_shown)
        (void)render_notice_words(s_render_notice.fallback, &f.host_notice_head, &f.host_notice,
                                  &f.host_notice_hint);
    else if (memory_shown)
        memory_notice_words(&f.host_notice_head, &f.host_notice, &f.host_notice_hint);
    /* The player's message for the toast, read and prepared before the present
     * (gui_host_toast_poll): the pass only draws it. */
    if (s_host_toast_text[0] && now < s_host_toast_until_ns) {
        /* An unlock: "Achievement unlocked" over its title, then its points, with its badge or
         * the drawn trophy. A completed set: "Set completed" over the game's title, with the
         * drawn trophy. A loaded set: "Achievements active" over the game's title, then how many
         * of its achievements are unlocked, with the drawn trophy. Anything else: "Host
         * notification" over the message as it came. */
        if (s_host_toast_is_unlock) {
            f.host_toast_head = NK_UI_STR(RUNTIME_TOAST_UNLOCKED);
            f.host_toast = s_host_toast_unlock.title;
            f.host_toast_detail = s_host_toast_detail;
            f.host_toast_badge = s_host_toast_has_badge ? &s_host_toast_badge : NULL;
            f.host_toast_unlock = 1;
        } else if (s_host_toast_is_completed) {
            f.host_toast_head = NK_UI_STR(RUNTIME_TOAST_COMPLETED);
            f.host_toast = s_host_toast_game_title;
            f.host_toast_detail = s_host_toast_detail;
            f.host_toast_unlock = 1;
        } else if (s_host_toast_is_loaded) {
            /* A set with no achievements activates none: its caption only names the service. */
            f.host_toast_head = s_host_toast_loaded_empty ? NK_UI_STR(RUNTIME_TOAST_SERVICE)
                                                          : NK_UI_STR(RUNTIME_TOAST_LOADED);
            f.host_toast = s_host_toast_game_title;
            f.host_toast_detail = s_host_toast_detail;
            f.host_toast_unlock = 1;
        } else if (s_host_toast_is_runtime) {
            /* The runtime's own message (gui_toast): its caption over its sentences. */
            f.host_toast_head = s_runtime_toast_head;
            f.host_toast = s_host_toast_text;
        } else {
            f.host_toast_head = nk_guest_memory_notification_caption(s_host_toast_text);
            f.host_toast = s_host_toast_text;
        }
        f.host_toast_alpha = 1.0f;
        if (!f.reduce_motion && s_host_toast_until_ns - now < 300000000ull)
            f.host_toast_alpha = (float)(s_host_toast_until_ns - now) / 300000000.0f;
    }
    /* The on-screen touch pad (#4211), in any mode, while fingers reach the game and no
     * controller was used last: drawn from the zones the fingers are pressed by. */
    if (sdl3vk_touch_pad_view(f.pixel_w, f.pixel_h, &touch_pad)) f.touch_pad = &touch_pad;
    s_ui_dialog_asked = f.dialog != NULL || f.save_list != NULL;
    if (!ace_ui_frame_wants(&f)) return 0;
    AceUiTarget t;
    memset(&t, 0, sizeof(t));
    t.cmd = (VkCommandBuffer)p->cmd;
    t.frame_slot = p->frame_slot;
    t.format = (VkFormat)p->format;
    t.extent.width = p->width;
    t.extent.height = p->height;
    t.images = (const VkImage *)p->images;
    t.image_count = p->image_count;
    t.image_index = p->image_index;
    t.swapchain_gen = p->swapchain_gen;
    {
        int notice_drawn, toast_shown = 0;
        f.host_toast_shown = &toast_shown;
        /* This frame's dialog report is kept until the presenter reports its disposition. */
        const int drawn = ace_ui_record(s_ace_ui, &t, &f, &s_ui_dialog, &notice_drawn);
        char notice_line[256];
        /* A present that asked for the cheats marker and did not get it drawn (the pass, its
         * targets or its vertex data could not be made): the cheats stop (cheats.h). */
        if (f.cheats_marker) sr_cheats_marker_drawn(drawn);
        /* Reported as shown only once this frame is presented (gui_ace_ui_done). */
        s_ui_cheats_marker_drawn = f.cheats_marker != NULL && drawn;
        if (f.dialog_hits && s_ui_dialog_asked && s_ui_dialog.result == DIALOG_UI_DRAWN)
            f.dialog_hits->question = sr_dialog_ui_question();
        s_memory_notice.drawn = memory_shown && notice_drawn;
        s_ui_toast_drawn = drawn && toast_shown;
        /* A game's dialog that leaves the message no room holds it back: it waits for as long as
         * the dialog is open, and its time starts when it can be read. */
        if (drawn && f.host_toast && !toast_shown) s_host_toast_presents = 0u;
        /* The same for the render notice: the run said at start that it is shown, so it says
         * once when a present could not draw it (#2151). */
        if (render_notice_draw_result(&s_render_notice, render_shown, drawn, notice_line,
                                      sizeof(notice_line)))
            fprintf(stderr, "%s\n", notice_line);
        return drawn;
    }
}

/* The menu over a running game (#5853, below): drawn last, over the picture and the in-game UI. */
#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
static void gui_running_menu_draw(const Sdl3VkUiPass *p);
static void gui_running_menu_presented(int presented);
#else
static void gui_running_menu_draw(const Sdl3VkUiPass *p) { (void)p; }
static void gui_running_menu_presented(int presented) { (void)presented; }
#endif

static void gui_ace_ui_done(int presented, int terminal) {
    const int asked = s_ui_dialog_asked;
    const DialogUiReport dialog = s_ui_dialog;
    const int cheats_marker_drawn = s_ui_cheats_marker_drawn;
    s_ui_dialog_asked = 0;
    memset(&s_ui_dialog, 0, sizeof(s_ui_dialog));
    s_ui_cheats_marker_drawn = 0;
    if (cheats_marker_drawn && presented) sr_cheats_marker_presented();
    if (presented && s_ui_toast_drawn) gui_host_toast_shown(gui_host_toast_now());
    s_ui_toast_drawn = 0;
    if (presented && s_memory_notice.drawn && !s_memory_notice.shown) {
        s_memory_notice.shown = 1;
        fprintf(stderr, "RENDER_NOTICE: gpu_memory is shown over the picture until hidden\n");
    }
    s_memory_notice.drawn = 0;
    if (terminal && sr_dialog_ui_active()) {
        /* No box here: the run stops at the next boundary, and an answer would serve nothing. */
        s_dialog_box = 0;
        s_dialog_ui_unavailable = 1;
        sr_dialog_ui_abandon("the renderer is terminal");
    } else if (asked && presented) {
        if (sr_dialog_ui_msg_awaiting_draw()) {
            /* present_common polls before drawing. Collect events that arrived while drawing
             * too, then forget the queued dialogue input. SDL quit remains latched for gui_pump. */
            (void)sdl3vk_poll();
            Sdl3VkKeyEvent queued[32];
            while (sdl3vk_take_key_events(queued, 32) == 32) { }
            (void)sdl3vk_take_pad_pulses();
        }
        gui_dialog_draw_result(asked, dialog.result);
        if (dialog.result == DIALOG_UI_DRAWN) {
            sr_dialog_ui_msg_lines(&dialog.lines);
            sr_dialog_ui_drawn(1);
        }
    } else if (presented && !sr_dialog_ui_active()) {
        sr_dialog_ui_drawn(1);   /* a dialog that closed is off the window */
    }
}

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* What the presenter calls: the in-game UI, then the menu over it. */
static int gui_ui_pass(const Sdl3VkUiPass *p) {
    const int drew = gui_ace_ui_pass(p);
    gui_running_menu_draw(p);
    return drew;
}

static void gui_ui_done(int presented, int terminal) {
    gui_running_menu_presented(presented);
    gui_ace_ui_done(presented, terminal);
}
#endif
#endif /* SR_SDL3VK */

#ifdef SR_SDL3VK
/* The renderer can show no more frames, and no restart of the graphics will change that. */
static int gui_renderer_ended(void) { return sdl3vk_renderer_terminal() && !sdl3vk_device_lost(); }

#ifndef SR_GUI_PRESENT_SELFTEST
static void gui_ace_ui_off(const char *why) {
    char reason[200];
    snprintf(reason, sizeof(reason), "the in-game UI is unavailable: %s", why);
    if (ace_effective()->text) ace_feature_unavailable(ACE_FEATURE_TEXT, reason);
    if (ace_effective()->readout) ace_feature_unavailable(ACE_FEATURE_READOUT, reason);
    if (ace_effective()->notice) ace_feature_unavailable(ACE_FEATURE_NOTICE, reason);
}

/* The launcher's SR_UI_ROOT (the player's folder) in UTF-8, or NULL when it is unset or does not
 * fit: the narrow getenv gives ANSI code-page bytes on Win32, which miss a non-ASCII folder. */
static const char *gui_ui_root(char *out, size_t cap) {
    return nk_platform_env_utf8("SR_UI_ROOT", out, cap) == 1 ? out : NULL;
}

/* The UI's renderer on the presenter's device, with the fonts already loaded: 1, or 0 with the
 * reason. */
static int gui_ui_renderer_make(char *error, size_t error_size) {
    Sdl3VkInfo vi;
    memset(&vi, 0, sizeof(vi));
    if (!sdl3vk_get_vk(&vi) || !vi.get_instance_proc_addr) {
        snprintf(error, error_size, "no Vulkan device");
        return 0;
    }
    AceUiInit init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
    init.instance = (VkInstance)vi.instance;
    init.physical_device = (VkPhysicalDevice)vi.physical;
    init.device = (VkDevice)vi.device;
    init.queue = (VkQueue)vi.queue;
    init.queue_family = vi.queue_family;
    init.frames_in_flight = SDL3VK_PRESENT_FRAMES;   /* the pass checks every slot */
    init.text = nk_overlay_fonts_text(s_ace_fonts);
    s_ace_ui = ace_ui_create(&init, error, error_size);
    return s_ace_ui != NULL;
}

/* The UI's fonts and renderer, and its pass registered with the presenter: 1, or 0 with the
 * reason. Shared by an Ace run's UI and the render notice (#2151); it confirms no Ace feature. */
static int gui_ui_create(char *error, size_t error_size) {
    char ui_root[1024];
    s_ace_fonts = nk_overlay_fonts_create(gui_ui_root(ui_root, sizeof(ui_root)), error,
                                          error_size);
    if (!s_ace_fonts || !gui_ui_renderer_make(error, error_size)) {
        nk_overlay_fonts_destroy(s_ace_fonts);
        s_ace_fonts = NULL;
        if (!error[0]) snprintf(error, error_size, "unknown");
        return 0;
    }
    sdl3vk_set_ui_pass(gui_ui_pass);
    sdl3vk_set_ui_done(gui_ui_done);
    s_ui_ready = 1;
    return 1;
}

static void gui_host_toast_init(void) {
    const char *channel = getenv("SR_GUEST_MEMORY_CHANNEL");
    if (!channel || !channel[0] || s_ui_ready) return;
    char error[256] = "";
    if (!gui_ui_create(error, sizeof error))
        fprintf(stderr, "HOST_NOTIFICATION: the in-game message UI is unavailable (%s)\n",
                error[0] ? error : "unknown");
}

static void gui_ace_ui_init(void) {
    const AceConfig *ace = ace_effective();
    char error[256] = "";
    if (!g_ace_on || !(ace->text || ace->readout || ace->notice)) return;
    if (!gui_ui_create(error, sizeof(error))) {
        gui_ace_ui_off(error);
        return;
    }
    (void)ace_feature_words(s_ace_words, sizeof(s_ace_words));
    s_ace_ui_ready = 1;
    ace_confirm(ACE_FEATURE_TEXT);
    ace_confirm(ACE_FEATURE_READOUT);
    ace_confirm(ACE_FEATURE_NOTICE);
}

/* Movie captions (contract 10.28) are drawn by the same UI pass, which is made here unless an
 * earlier step made it. The file is read only when they can be drawn. */
static void gui_captions_init(void) {
    char error[256] = "", reason[320], path[1024];
    if (!g_ace_on || !ace_effective()->captions) return;
    if (!s_ui_ready && !gui_ui_create(error, sizeof(error))) {
        snprintf(reason, sizeof(reason), "the in-game UI is unavailable: %s", error);
        ace_feature_unavailable(ACE_FEATURE_CAPTIONS, reason);
        return;
    }
    ace_captions_init(nk_platform_env_utf8("SR_MOVIE_CAPTIONS", path, sizeof(path)) == 1 ? path : NULL);
}

/* The on-screen touch pad (#4211) is drawn by the same UI pass, in an authentic run too, where
 * fingers reach the game (Android). The UI is made here, at start, unless an earlier step made
 * it, whether or not a controller is open now. A window that cannot make it says so once: the
 * fingers still press the zones, unseen. */
static void gui_touch_pad_init(void) {
    char error[256] = "";
    if (s_ui_ready || !sdl3vk_touch_routed()) return;
    if (!gui_ui_create(error, sizeof(error)))
        fprintf(stderr, "TOUCH_PAD: the on-screen pad cannot be drawn (%s); touch still reaches "
                        "the game\n", error[0] ? error : "unknown");
}

/* The cheats marker (cheats.h, #2639) is drawn by the same UI pass, in an authentic run too. The
 * UI is made here, at start, unless an Ace run made it. A window that cannot make it cannot show
 * the marker, and the run then refuses its cheats by name. */
static void gui_cheats_marker_init(void) {
    char error[256] = "";
    if (s_ui_ready || (!sr_cheats_marker() && !sr_cheats_count())) return;
    if (!gui_ui_create(error, sizeof(error))) sr_cheats_marker_unavailable(error);
}

/* ---- Ace Mode's smooth motion (ace.h, gpu_sdl3vk/ace_smooth.h) ----------------------------------
 * Made once at start in an Ace run that asks for it, and only then is the show pass registered,
 * so any other present records what it did before. Without compute the feature is off for the
 * run, said once. */
static void gui_ace_smooth_init(void) {
    char error[160] = "";
    Sdl3VkInfo vi;
    if (!g_ace_on || !ace_effective()->smooth) return;
    if (g_timing_package_on) {
        ace_feature_unavailable(ACE_FEATURE_SMOOTH, NK_UI_STR(RUNTIME_SMOOTH_LOGIC));
        return;
    }
    memset(&vi, 0, sizeof(vi));
    if (sdl3vk_get_vk(&vi) && vi.get_instance_proc_addr) {
        AceSmoothInit init;
        memset(&init, 0, sizeof(init));
        init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
        init.instance = (VkInstance)vi.instance;
        init.physical_device = (VkPhysicalDevice)vi.physical;
        init.device = (VkDevice)vi.device;
        init.queue = (VkQueue)vi.queue;
        init.queue_family = vi.queue_family;
        s_ace_smooth = ace_smooth_create(&init, error, sizeof(error));
    }
    if (!s_ace_smooth) {
        ace_feature_unavailable(ACE_FEATURE_SMOOTH, error[0] ? error : "no Vulkan device");
        return;
    }
    match_reset();
    s_match_reason = NULL;
    ace_motion_queue_reset(&s_ace_motion_queue);
    s_ace_held_keyboard = NULL;
    s_ace_held_caption = 0;
    sdl3vk_set_show_pass(gui_ace_show_pass);
    sdl3vk_set_show_done(gui_ace_show_done);
    /* The HUD mask and depth: on with smooth motion; SR_ACE_SMOOTH_HUD=0 and SR_ACE_SMOOTH_DEPTH=0
     * turn each off (ace_hud.h), and with both off the in-betweens are today's, byte for byte. */
    ace_hud_enable(1);
    ace_confirm(ACE_FEATURE_SMOOTH);
}

#endif /* !SR_GUI_PRESENT_SELFTEST */

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* Widescreen Fill (#1881, wide=fill): the 3D scene continues into wings beside the PSP picture,
 * which gegpu_present (the GPU renderer) or gui_wide_compose (the software one) puts on either
 * side of the frame. Smooth motion's HUD mask and depth are sized to the 480-wide frame, so in
 * this build the two are exclusive: with smooth motion on, Fill reports itself unavailable. */
static int s_wide_on;
static int s_wide_shape;

static void gui_cull_sync(void);

static void gui_wide_init(void) {
    const AceConfig *effective = ace_effective();
    s_wide_on = 0;
    s_wide_shape = ACE_WIDE_SHAPE_ADAPTIVE;
    if (!g_ace_on || effective->wide != ACE_WIDE_FILL) return;
    if (ace_wide_fill_blocked_by_smooth(effective->wide == ACE_WIDE_FILL,
                                        effective->smooth != ACE_SMOOTH_OFF)) {
        ace_feature_unavailable(ACE_FEATURE_WIDE, "smooth motion is on, and its HUD mask and depth are "
                                                  "sized to the 480-wide frame");
        return;
    }
    s_wide_on = 1;
    s_wide_shape = effective->wide_shape;
    ace_confirm(ACE_FEATURE_WIDE);
    ge_wide_set_cull(effective->cull);
    ace_set_finish_hook(gui_cull_sync);   /* the exit path reads the final count (contract 11.3.6) */
}

static void gui_cull_sync(void) {
    /* Confirmed only while no matrix was left alone; a full table is a partial run (contract 11.3.6). */
    ace_set_cull_untracked(ge_wide_cull_untracked());
    if (ge_wide_cull_untracked())
        ace_feature_unavailable(ACE_FEATURE_CULL, ACE_CULL_PARTIAL_REASON);
    else if (ge_wide_cull_calls())
        ace_confirm(ACE_FEATURE_CULL);   /* the title's hook has run */
}

static void gui_wide_release(void) {
    gui_cull_sync();
    ace_set_finish_hook(NULL);
    if (s_wide_on) (void)ge_wide_set_wing(0);
    ge_wide_set_cull(0);
    s_wide_on = 0;
    s_wide_shape = ACE_WIDE_SHAPE_ADAPTIVE;
}

/* Each present with Fill on: the wing width follows the window's shape (a change clears the
 * canvases), and the shown display buffer keeps a canvas. */
static void gui_wide_update(uint32_t fbaddr) {
    int w = 0, h = 0;
    if (!s_wide_on) return;
    if (s_wide_shape != ACE_WIDE_SHAPE_ADAPTIVE || sdl3vk_window_pixel_size(&w, &h)) {
        (void)ge_wide_set_wing(ge_wide_wing_for_shape(s_wide_shape, w, h));
    }
    gui_cull_sync();
    ge_wide_note_display(fbaddr);
}
#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

static unsigned long long s_fsr1_presents;  /* presents the upscaler made, said at shutdown */

/* An FSR 1 pass on the presenter's device, or NULL with the reason in error. */
static Fsr1Pass *gui_fsr1_make(char *error, size_t error_size, bool *queue_lacks_compute) {
    if (queue_lacks_compute) *queue_lacks_compute = false;
    Sdl3VkInfo vi;
    memset(&vi, 0, sizeof(vi));
    if (!sdl3vk_get_vk(&vi) || !vi.get_instance_proc_addr) {
        snprintf(error, error_size, "no Vulkan device");
        return NULL;
    }
    Fsr1Init init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
    init.instance = (VkInstance)vi.instance;
    init.physical_device = (VkPhysicalDevice)vi.physical;
    init.device = (VkDevice)vi.device;
    init.queue_family = vi.queue_family;
    return fsr1_create(&init, error, error_size, queue_lacks_compute);
}

/* An Anime4K pass on the presenter's device, or NULL with the reason in error. */
static Anime4kPass *gui_anime4k_make(char *error, size_t error_size) {
    Sdl3VkInfo vi;
    memset(&vi, 0, sizeof(vi));
    if (!sdl3vk_get_vk(&vi) || !vi.get_instance_proc_addr) {
        snprintf(error, error_size, "no Vulkan device");
        return NULL;
    }
    Anime4kInit init;
    memset(&init, 0, sizeof(init));
    init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
    init.instance = (VkInstance)vi.instance;
    init.physical_device = (VkPhysicalDevice)vi.physical;
    init.device = (VkDevice)vi.device;
    init.queue_family = vi.queue_family;
    return anime4k_create(&init, error, error_size);
}

/* Makes a movie set's passes, once. Said when one is missing; the set works with the other. */
static int gui_movie_make(MovieUpscale *m, const char *where) {
    if (m->anime4k || m->fsr1) return 1;
    if (m->failed) return 0;
    char error[160] = "";
    if (s_movie_mode == MOVIE_UPSCALE_ANIME4K) {
        m->anime4k = gui_anime4k_make(error, sizeof(error));
        if (!m->anime4k)
            fprintf(stderr, "sdl3vk: Anime4K is unavailable for %s (%s); its movies use FSR 1\n", where,
                    error[0] ? error : "unknown");
    }
    error[0] = '\0';
    m->fsr1 = gui_fsr1_make(error, sizeof(error), NULL);
    if (!m->fsr1 && !m->anime4k) {
        m->failed = 1;
        fprintf(stderr, "sdl3vk: movie upscaling is unavailable for %s (%s)\n", where,
                error[0] ? error : "unknown");
        return 0;
    }
    return 1;
}

/* A CPU-presented frame under SR_MOVIE_UPSCALE: Anime4K's 2x stages while the picture is well below
 * its place (anime4k), then FSR 1 to the exact size; FSR 1 alone for fsr1, or when Anime4K is
 * unavailable. NULL leaves the frame to the presentation upscaler or the scaling. */
static VkImage gui_movie_record(MovieUpscale *m, VkCommandBuffer cmd, VkImage src, int w, int h,
                                int out_w, int out_h, int *anime4k) {
    VkImage in = src;
    int iw = w, ih = h;
    if (m->anime4k) {
        int stages = anime4k_stages_for(w, h, out_w, out_h);
        VkImage doubled = stages ? anime4k_record(m->anime4k, cmd, src, w, h, stages) : VK_NULL_HANDLE;
        if (doubled) {
            in = doubled;
            iw = w << stages;
            ih = h << stages;
        }
    }
    VkImage out = in;
    if (in == src || iw != out_w || ih != out_h) {
        /* FSR 1 takes the picture to the exact size, unless Anime4K's doubling already is it. */
        if (!m->fsr1) return VK_NULL_HANDLE;
        out = fsr1_record(m->fsr1, cmd, in, iw, ih, out_w, out_h, FSR1_SHARPNESS_DEFAULT);
    }
    if (out && in != src) {
        m->anime4k_presents++;
        if (anime4k) *anime4k = 1;
    }
    return out;
}

static void *gui_upscale_pass(void *cmd, void *src, int w, int h, int out_w, int out_h, int kind,
                              int *anime4k) {
    if (kind != SDL3VK_FRAME_GE && s_movie_mode != MOVIE_UPSCALE_OFF) {
        VkImage movie = gui_movie_record(&s_movie, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w, out_h,
                                         anime4k);
        if (movie) {
            s_movie.presents++;
            if (kind == SDL3VK_FRAME_MOVIE) s_movie.ge_presents++;
            return (void *)movie;
        }
    }
    if (!s_fsr1) return NULL;
    VkImage out = fsr1_record(s_fsr1, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w, out_h,
                              FSR1_SHARPNESS_DEFAULT);
    if (out) s_fsr1_presents++;
    return (void *)out;
}

static unsigned long long s_fsr1_rec_presents;  /* recorded presents the upscaler made */

/* The recording's upscale (sdl3vk_set_record_upscale_pass): its own pass, so the window's size and
 * the recording's never make one rebuild its images for the other. Without it the recording is
 * scaled as SR_PRESENT_SCALING says, and record.json names the blits that made it. */
static void *gui_record_upscale_pass(void *cmd, void *src, int w, int h, int out_w, int out_h,
                                     int kind, int *anime4k) {
    if (kind != SDL3VK_FRAME_GE && s_movie_mode != MOVIE_UPSCALE_OFF &&
        gui_movie_make(&s_movie_rec, "the recording")) {
        VkImage movie = gui_movie_record(&s_movie_rec, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w,
                                         out_h, anime4k);
        if (movie) {
            s_movie_rec.presents++;
            if (kind == SDL3VK_FRAME_MOVIE) s_movie_rec.ge_presents++;
            return (void *)movie;
        }
    }
    if (!s_fsr1 && !s_fsr1_rec) return NULL;
    if (!s_fsr1_rec && !s_fsr1_rec_failed) {
        char error[160] = "";
        s_fsr1_rec = gui_fsr1_make(error, sizeof(error), NULL);
        if (!s_fsr1_rec) {
            s_fsr1_rec_failed = 1;
            fprintf(stderr, "sdl3vk: FSR 1 is unavailable for the recording (%s); it is scaled as "
                            "SR_PRESENT_SCALING says, and record.json names the blits that made it\n",
                    error[0] ? error : "unknown");
        }
    }
    if (!s_fsr1_rec) return NULL;
    VkImage out = fsr1_record(s_fsr1_rec, (VkCommandBuffer)cmd, (VkImage)src, w, h, out_w, out_h,
                              FSR1_SHARPNESS_DEFAULT);
    if (out) s_fsr1_rec_presents++;
    return (void *)out;
}

/* SR_PRESENT_UPSCALE=fsr1: AMD FSR 1 (EASU + RCAS) scales the shown picture to the window.
 * SR_MOVIE_UPSCALE=fsr1|anime4k: CPU-presented frames (decoded movies) and the GE frames that show a
 * decoded movie (#2111: movie provenance, ge_shared.h, turned on here) get their own upscaler,
 * Anime4K's CNN stages then FSR 1, whatever SR_PRESENT_UPSCALE says. Both are presentation only:
 * the guest's frame, the decoded movie, guest VRAM and captures are untouched. Both are off by
 * default. */
static void gui_fsr1_record_refused(bool image_limit) {
    sr_gui_boot_event("%s", nk_fsr1_refusal_event(image_limit ? NK_FSR1_REFUSAL_IMAGE_LIMIT
                                                           : NK_FSR1_REFUSAL_IMAGE_ALLOCATION));
}

static void gui_upscale_init(void) {
    const char *value = getenv("SR_PRESENT_UPSCALE");
    int mode = fsr1_parse_mode(value);
    if (mode < 0)
        fprintf(stderr, "sdl3vk: unknown SR_PRESENT_UPSCALE '%s' (off or fsr1); upscaling stays off\n",
                value);
    const char *movie = getenv("SR_MOVIE_UPSCALE");
    s_movie_mode = anime4k_parse_movie_mode(movie);
    if (s_movie_mode < 0) {
        fprintf(stderr, "sdl3vk: unknown SR_MOVIE_UPSCALE '%s' (off, fsr1 or anime4k); movie upscaling "
                "stays off\n", movie);
        s_movie_mode = MOVIE_UPSCALE_OFF;
    }
    if (mode != 1 && s_movie_mode == MOVIE_UPSCALE_OFF) return;
    char error[160] = "";
    if (mode == 1) {
        bool queue_lacks_compute;
        s_fsr1 = gui_fsr1_make(error, sizeof(error), &queue_lacks_compute);
        fsr1_set_record_refusal(s_fsr1, gui_fsr1_record_refused);
        if (!s_fsr1) {
            fprintf(stderr, "sdl3vk: FSR 1 upscaling is unavailable (%s); the window scales as before\n",
                    error[0] ? error : "no Vulkan device");
            NkFsr1Refusal refusal = queue_lacks_compute ? NK_FSR1_REFUSAL_QUEUE_NO_COMPUTE
                                                       : NK_FSR1_REFUSAL_STARTUP;
            sr_gui_boot_event("%s", nk_fsr1_refusal_event(refusal));
        }
    }
    if (s_movie_mode != MOVIE_UPSCALE_OFF && !gui_movie_make(&s_movie, "the window"))
        s_movie_mode = MOVIE_UPSCALE_OFF;
    if (!s_fsr1 && s_movie_mode == MOVIE_UPSCALE_OFF) return;
    sdl3vk_set_upscale_pass(gui_upscale_pass);
    /* A recording (SR_VIDEOREC_DIR) is enlarged the same way, at its own size (#2138). */
    sdl3vk_set_record_upscale_pass(gui_record_upscale_pass);
    /* Stamped like Ace Mode: the window is not the authentic picture (captures still are). */
    /* The stamp names what runs: a movie upscaler asked for Anime4K but made without it is FSR 1. The
     * longest is "fsr1+movie-anime4k"; flight_recorder.c's buffer is sized for it. */
    const char *stamp = s_fsr1 ? (s_movie_mode == MOVIE_UPSCALE_OFF ? "fsr1"
                                  : s_movie.anime4k ? "fsr1+movie-anime4k" : "fsr1+movie-fsr1")
                               : (s_movie.anime4k ? "movie-anime4k" : "movie-fsr1");
    sr_flight_set_present_upscale(stamp);
    fprintf(stderr, "ACE_MODE: present upscale %s (the window and its recording; captures hold "
                    "the guest's frame)\n", stamp);
    /* In the boot events too, so tools/boot_gate.py sees it when stderr was silenced. */
    sr_gui_boot_event("BOOT_EVENT phase=present_upscale mode=%s", stamp);
    if (s_fsr1) fprintf(stderr, "sdl3vk: FSR 1 upscaling on (EASU + RCAS, presentation only)\n");
    if (s_movie_mode != MOVIE_UPSCALE_OFF)
        fprintf(stderr, "sdl3vk: movie upscaling on (%s, presentation only)\n",
                s_movie.anime4k ? "Anime4K CNN x2 + FSR 1" : "FSR 1");
}

static void gui_movie_release(MovieUpscale *m, const char *what) {
    if (m->presents)
        fprintf(stderr, "sdl3vk: the movie upscaler made %llu %spresents, %llu through Anime4K, %llu of "
                        "them GE movie frames\n",
                m->presents, what, m->anime4k_presents, m->ge_presents);
    anime4k_destroy(m->anime4k);
    fsr1_destroy(m->fsr1);
    memset(m, 0, sizeof(*m));
}

static void gui_upscale_release(void) {
    if (s_fsr1 || s_movie_mode != MOVIE_UPSCALE_OFF) {
        sdl3vk_set_upscale_pass(NULL);
        sdl3vk_set_record_upscale_pass(NULL);
    }
    if (s_fsr1) {
        fprintf(stderr, "sdl3vk: FSR 1 upscaled %llu presents\n", s_fsr1_presents);
        if (s_fsr1_rec)
            fprintf(stderr, "sdl3vk: FSR 1 upscaled %llu recorded presents\n", s_fsr1_rec_presents);
    }
    gui_movie_release(&s_movie, "");
    gui_movie_release(&s_movie_rec, "recorded ");
    s_movie_mode = MOVIE_UPSCALE_OFF;
    sr_movie_set_tracking(0);
    fsr1_destroy(s_fsr1_rec);
    s_fsr1_rec = NULL;
    s_fsr1_rec_failed = 0;
    fsr1_destroy(s_fsr1);
    s_fsr1 = NULL;
}

#ifndef SR_GUI_PRESENT_SELFTEST
static void gui_ace_smooth_release(void) {
    match_reset();
    if (s_ace_smooth) {
        sdl3vk_set_show_pass(NULL);
        sdl3vk_set_show_done(NULL);
    }
    ace_hud_enable(0);
    ace_smooth_destroy(s_ace_smooth);
    s_ace_smooth = NULL;
}

static void gui_ace_ui_release(void) {
    if (s_ui_ready) {
        sdl3vk_set_ui_pass(NULL);
        sdl3vk_set_ui_done(NULL);
    }
    gui_host_toast_release();
    s_ui_ready = 0;
    s_ace_ui_ready = 0;
    s_ui_dialog_asked = 0;
    memset(&s_ui_dialog, 0, sizeof(s_ui_dialog));
    s_ui_cheats_marker_drawn = 0;
    ace_ui_destroy(s_ace_ui);
    s_ace_ui = NULL;
    nk_overlay_fonts_destroy(s_ace_fonts);
    s_ace_fonts = NULL;
}
#endif /* !SR_GUI_PRESENT_SELFTEST */
#endif /* SR_SDL3VK */

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* No presenter could open the game window (#5083): the Vulkan window did not start and no GDI
 * window could take its place, or a frame copy could not be allocated. A launch that needs a
 * window (SR_WINDOW_REQUIRED, which the player sets) is not run without one: gui_init names the
 * stop and the driver ends the run before the game starts (gui_window_refused). The launcher
 * shows it as its "Game window couldn't open" card. Any other window launch keeps running with
 * no window, as framebuffer capture and headless routes rely on. */
#define GUI_WINDOW_UNAVAILABLE_BOUNDARY "window-unavailable"
static int s_window_refused;

/* A named stop's event, with no t_ns: the shape the player's reader takes it in
 * (player_read_semantic_stop). */
static void gui_stop_event(const char *format, ...) {
    va_list args;
    va_start(args, format);
    nk_shared_boot_event_vwrite(stderr, 0u, format, args);
    va_end(args);
}

static int gui_window_required(void) {
    const char *required = getenv("SR_WINDOW_REQUIRED");
    return required && required[0] && strcmp(required, "0") != 0;
}

/* What a run with no window does next, for the line that names the presenter's failure. */
static const char *gui_no_window_outcome(void) {
    return gui_window_required() ? "the game is not started"
                                 : "running without a window (framebuffer capture still works)";
}

/* After the window_unavailable event: in a launch that needs a window, the named line, then the
 * stop event the player names the run's end by, once. */
static void gui_window_unavailable_stop(void) {
    if (!gui_window_required() || s_window_refused) return;
    s_window_refused = 1;
    fprintf(stderr, "WINDOW_UNAVAILABLE: %s: no presenter could open the game window (the lines "
                    "above say why); the game is not started\n", GUI_WINDOW_UNAVAILABLE_BOUNDARY);
    fflush(stderr);
    gui_stop_event("BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s",
                   GUI_WINDOW_UNAVAILABLE_BOUNDARY);
}

int gui_window_refused(void) { return s_window_refused; }
#if defined(SR_SDL3VK) && defined(SR_GUI_INPUT_PATH)
static void gui_quit_request(void);
#endif
#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

/* The HLE dialog renderer's fixture links this file with the HLE selftest, which keeps its own. */
#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* Releases what gui_init set up: called by the driver once the scheduler has returned, and at
 * process exit for a run that ends any other way (sceKernelExitGame's exit()). The SR_PERF
 * summary is written while the GPU GE it samples still exists. Each step clears what it
 * released, so a second call does nothing (#1072, #1377). */
void gui_shutdown(void) {
#ifdef SR_SDL3VK
    gui_toast_close("this window draws no in-game message");
#endif
#if !defined(SR_GUI_PRESENT_SELFTEST) && (defined(SR_SDL3VK) || defined(_WIN32))
    sr_perf_shutdown();
    gui_release_presenter();
#endif
}
#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

#ifndef SR_GUI_PRESENT_SELFTEST
/* The render path this run set up, from what it asked for and what started, reported once
 * before window_ready (#2151): the player reads it from the boot events and names a slower
 * path than the one asked for. */
#if defined(SR_SDL3VK) || defined(_WIN32)
static void gui_report_render_path(bool vulkan_asked, bool vulkan_started, bool gpu_ge_asked,
                                   bool gpu_ge_started, bool vulkan_cpu, uint32_t missing_features) {
    NkRenderPath path = gui_emit_render_path(vulkan_asked, vulkan_started, gpu_ge_asked,
                                              gpu_ge_started, vulkan_cpu, missing_features);
    /* The same fact goes over the picture (#2151). On the Vulkan presenter the UI pass draws it:
     * the UI is made here, at start, unless an Ace run made it already, so no present pays for
     * it. A run that cannot make it says so; the boot event above still carries the fact. */
    memset(&s_render_notice, 0, sizeof(s_render_notice));
    s_render_notice.fallback = path.fallback;
    if (!render_notice_shows(&s_render_notice, 0)) return;
#ifdef SR_SDL3VK
    if (path.vulkan && !s_ui_ready) {
        char error[256] = "";
        if (!gui_ui_create(error, sizeof(error))) {
            s_render_notice.unavailable = 1;
            fprintf(stderr, "RENDER_NOTICE: fallback=%s is not shown over the picture: the in-game "
                            "UI is unavailable (%s)\n", nk_render_fallback_name(path.fallback), error);
            return;
        }
    }
#endif
    fprintf(stderr, "RENDER_NOTICE: fallback=%s is shown over the picture until hidden\n",
            nk_render_fallback_name(path.fallback));
}
#endif

#if defined(SR_SDL3VK) && !defined(SR_GUI_PRESENT_SELFTEST)
static void gui_texdump_at_start(void);   /* the texture dump, started with the run */
/* Set when gui_init found the display unable to show the game window (#4545); read by the
 * driver through gui_display_refused, which then ends the run before the game starts. */
static int s_display_refused;
static void gui_display_unsupported_line(int at_start, int unsettled);
#endif

void gui_init(const char *title) {
    (void)title;
    /* The user's cheats (cheats.h, #2639) are read before the window is made, which shows their
     * marker or, where it cannot, refuses them. SR_CHEATS off: nothing is read. */
    sr_cheats_init();
#if defined(SR_SDL3VK) || defined(_WIN32)
    static int cleanup_registered;
    if (!cleanup_registered && atexit(gui_shutdown) == 0) cleanup_registered = 1;
#endif
    gui_headless_acceptance_parse();
    /* An Ace Mode run (ace.h) says so in the structured boot events too, so a log whose stderr
     * was silenced (SR_QUIET) still tells tools/boot_gate.py it is not authentic evidence. */
    if (g_ace_on) sr_gui_boot_event("BOOT_EVENT phase=ace_mode on=1");
    if (s_headless_accept_requested && s_headless_accept_ace) {
        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=ace_mode");
        return;
    }
    if (s_headless_accept_requested && s_headless_accept_timing) {
        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=timing_package");
        return;
    }
    if (s_headless_accept_requested && s_headless_accept_invalid) {
        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=invalid_frame_target");
        return;
    }
    const char *video = getenv("SR_VIDEO");
    if (s_headless_accept_requested && video &&
        strcmp(video, "offscreen") == 0) {
        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=offscreen_presenter");
        return;
    }
    const char *sdl_video_driver = getenv("SDL_VIDEODRIVER");
    const char *sdl_video_driver_alias = getenv("SDL_VIDEO_DRIVER");
    if (s_headless_accept_requested &&
        ((sdl_video_driver && strcmp(sdl_video_driver, "offscreen") == 0) ||
         (sdl_video_driver_alias && strcmp(sdl_video_driver_alias, "offscreen") == 0))) {
        sr_gui_boot_event("BOOT_EVENT phase=headless_acceptance status=FAIL reason=offscreen_sdl_driver");
        return;
    }
    if (video && strcmp(video, "offscreen") == 0) {
        /* The offscreen presenter is an explicit host-memory sink. It does not
         * initialize SDL video, create a window, or claim Vulkan presentation;
         * gui_present accepts a frame only after conversion has written this
         * allocated sink. Interactive routes keep their existing selection. */
        s_px = (uint32_t *)malloc(PSP_W * PSP_H * 4);
        if (!s_px) {
            fprintf(stderr, "gui_init: offscreen presenter allocation failed\n");
            sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=offscreen");
            return;
        }
        s_offscreen = 1;
        s_offscreen_frames = 0;
        s_last_ns = SDL_GetTicksNS();
        s_on = 1;
#ifdef SR_SDL3VK
        gui_texdump_at_start();   /* no Vulkan GE here: an asked-for dump is refused and said */
#endif
        /* window_ready is the established boot-gate name for the host-presenter
         * initialization milestone. The backend field makes the no-window case
         * explicit; this event does not claim that an OS window exists. */
        sr_gui_boot_event("BOOT_EVENT phase=window_ready backend=offscreen");
        return;
    }
#if defined(SR_SDL3VK) || defined(_WIN32)
    gui_picture_init();
#endif
    /* The GPU GE renderer is asked for by SR_GPU_GE (the player always sets it). */
    const char *gpu_ge_env = getenv("SR_GPU_GE");
    bool gpu_ge_asked = gpu_ge_env && gpu_ge_env[0] && strcmp(gpu_ge_env, "0") != 0;
    bool vulkan_asked = false;
    (void)gpu_ge_asked;   /* read only by the presenters this build has */
    (void)vulkan_asked;
#ifdef SR_SDL3VK
    /* SDL3+Vulkan presenter (src/rt/gpu_sdl3vk, Phase 0): default in this build;
     * SR_VIDEO=gdi falls back to the classic Win32/GDI window below. */
    {
        const char *v = getenv("SR_VIDEO");
        if (!v || strcmp(v, "gdi") != 0) {
            vulkan_asked = true;
            if (sdl3vk_init(title)) {
#ifdef SR_PUBLIC_SAFE
                /* Only the public audio backend exports this query; without a
                   callback the HUD reports audio status as unknown. */
                extern int sr_audio_is_active(void);
                sdl3vk_set_audio_active_cb(sr_audio_is_active);
#endif
                sdl3vk_set_logic_slowed_cb(sr_enhancement_logic_slowed);
#ifndef SR_GUI_PRESENT_SELFTEST
                /* F2 saves a state (#2146); outside save-state mode it says they are off. */
                sdl3vk_set_savestate_key_cb(sr_savestate_request);
#endif
                s_px = (uint32_t *)malloc(PSP_W * PSP_H * 4);
                if (!s_px) {
                    /* No frame copy, so nothing can be presented: the presenter just created
                     * is released again rather than left half set up (#1377). */
                    fprintf(stderr, "gui_init: frame copy allocation failed\n");
                    sdl3vk_shutdown();
                    sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=vulkan");
                    gui_window_unavailable_stop();
                    return;
                }
                s_sdl3 = 1;
                s_last_ns = SDL_GetTicksNS();
                s_on = 1;
                /* Every pump the window makes, a present's included, is measured: one the window
                 * system held (moving or resizing the window) is a pause for the guest (#4335). */
                sdl3vk_set_pump_observer(sched_host_pump_enter, sched_host_pump_held,
                                         sched_host_pump_leave);
                if (s_headless_accept_requested) s_headless_accept_ready = 1;
                /* The window draws the on-screen keyboard, so no native box is needed; a
                 * presenter that cannot draw keeps the box as the fallback (osk_text_entry.c). */
                sr_osk_overlay_set_host(osk_overlay_paint_available());
#ifndef SR_GUI_PRESENT_SELFTEST
                gui_ace_ui_init();
                gui_host_toast_init();
                gui_cheats_marker_init();
                gui_captions_init();
                gui_touch_pad_init();
                gui_ace_smooth_init();
                gui_wide_init();   /* after smooth motion, which it steps aside for */
                gui_upscale_init();
#endif
                sync_sdl_input();
                /* Phase 1 GPU rasterizer (opt-in): captures GE triangles/sprites and
                 * renders them on the GPU, writing results back to guest VRAM. */
                {
                    bool gpu_ge_started = false;
                    if (gpu_ge_asked) {
                        gpu_ge_started = gegpu_init() != 0;
                        s_gpu_ge_up = gpu_ge_started;
                        if (!gpu_ge_started)
                            fprintf(stderr, "gui_init: GPU GE init failed; software GE active\n");
                    }
                    /* Captions need the picture on both paths, even without upscaling. */
                    sr_movie_set_tracking(ace_captions_on() || (gpu_ge_started && s_movie_mode != MOVIE_UPSCALE_OFF));
                    gui_report_render_path(true, true, gpu_ge_asked, gpu_ge_started,
                                           sdl3vk_uses_cpu(),
                                           sdl3vk_missing_features(gpu_ge_asked,
                                                                   ge_tnl_enabled() != 0));
                    /* Soft shadows (shadow=soft) are made only by the Vulkan GE renderer. */
                    if (!gpu_ge_started && g_ace_on && ace_effective()->shadow)
                        ace_feature_unavailable(ACE_FEATURE_SHADOW, ACE_SOFT_SHADOW_SOFTWARE);
                    /* Asked for with SR_TEX_DUMP=1: started, or refused with a TEX_DUMP line when the
                       Vulkan GE did not start (a dump reads its texture cache). */
                    gui_texdump_at_start();
                }
                sr_gui_request_launcher_foreground(true, NULL,
                                                   sr_gui_raise_sdl_window,
                                                   "vulkan");
                sr_gui_boot_event("BOOT_EVENT phase=window_ready backend=vulkan");
                return;
            }
            if (sdl3vk_start_closed()) {
                /* The player closed the game while its window waited for the app to come back to
                 * the front (#5500): a quit, not a window that could not open. */
                gui_quit_request();
                return;
            }
            if (sdl3vk_display_unsupported() || sdl3vk_display_unsettled()) {
                /* The display offers no swapchain the presenter can draw the game, its pause
                 * menu and its HUD into, or its format list grew on every read so that none
                 * could be decided (#4545). The GDI window, or no window at all, would run the
                 * game without the pause menu, so neither is taken: the refusal is named and
                 * the driver ends the run before the game starts (gui_display_refused). */
                gui_display_unsupported_line(1, sdl3vk_display_unsettled());
                s_display_refused = 1;
                return;
            }
#ifdef _WIN32
            fprintf(stderr, "gui_init: SDL3/Vulkan init failed; falling back to GDI\n");
#else
            fprintf(stderr, "gui_init: SDL3/Vulkan init failed\n");
#endif
        }
    }
#endif
#ifdef _WIN32
    const DWORD class_error = gdi_window_class_register();
    RECT r = {0, 0, PSP_W * 2, PSP_H * 2};
    AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    /* Centred on the monitor that holds the launcher window, as the SDL presenter does
     * (SR_LAUNCHER_DISPLAY_BOUNDS, recomp.h); without a usable value Windows places it. */
    int win_x = CW_USEDEFAULT, win_y = CW_USEDEFAULT;
    {
        const char *value = getenv("SR_LAUNCHER_DISPLAY_BOUNDS");
        int b[4];
        if (value && value[0] && !sr_parse_display_bounds(value, b)) {
            fprintf(stderr, "gui_init: SR_LAUNCHER_DISPLAY_BOUNDS=%s is not x,y,w,h; "
                            "opening on the primary display\n", value);
        } else if (value && value[0]) {
            POINT centre = { b[0] + b[2] / 2, b[1] + b[3] / 2 };
            HMONITOR mon = MonitorFromPoint(centre, MONITOR_DEFAULTTONULL);
            MONITORINFO mi;
            mi.cbSize = sizeof(mi);
            if (!mon) {
                fprintf(stderr, "gui_init: no monitor contains the launcher's display %s; "
                                "opening on the primary display\n", value);
                mon = MonitorFromPoint(centre, MONITOR_DEFAULTTOPRIMARY);
            }
            if (GetMonitorInfoA(mon, &mi)) {
                win_x = mi.rcWork.left +
                        ((mi.rcWork.right - mi.rcWork.left) - (r.right - r.left)) / 2;
                win_y = mi.rcWork.top +
                        ((mi.rcWork.bottom - mi.rcWork.top) - (r.bottom - r.top)) / 2;
            }
        }
    }
    /* SR_WINDOW_HIDDEN=1, as for the SDL3/Vulkan presenter (sdl3vk.c): the same window, frame
     * copy and input, created without WS_VISIBLE and never shown, so a headless route opens no
     * window on the desktop (#3347). Not visible, it is not raised for the launcher either. */
    const char *hidden_env = getenv("SR_WINDOW_HIDDEN");
    const bool window_hidden = hidden_env && hidden_env[0] && strcmp(hidden_env, "0") != 0;
    s_hwnd = gdi_window_create(title,
        WS_OVERLAPPEDWINDOW | (window_hidden ? 0 : WS_VISIBLE), win_x, win_y,
        r.right - r.left, r.bottom - r.top);
    if (!s_hwnd) {
        /* No window, so none is claimed: the refusal is reported and s_on stays 0, as on a
         * host without GDI. The guest keeps running and framebuffer capture keeps working,
         * unless the launch needs a window (gui_window_unavailable_stop, #5083). */
        DWORD window_error = GetLastError();
        if (class_error)
            fprintf(stderr, "gui_init: the GDI window class could not be registered (Win32 error "
                            "%lu); %s\n", (unsigned long)class_error, gui_no_window_outcome());
        else
            fprintf(stderr, "gui_init: the GDI window could not be created (Win32 error %lu); "
                            "%s\n", (unsigned long)window_error, gui_no_window_outcome());
        s_on = 0;
#ifdef SR_SDL3VK
        gui_texdump_at_start();   /* nor without a window: an asked-for dump is refused and said */
#endif
        sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=gdi");
        gui_window_unavailable_stop();
        return;
    }
    s_px = (uint32_t *)calloc(PSP_W * PSP_H, sizeof(*s_px));
    if (!s_px) {
        fprintf(stderr, "gui_init: frame copy allocation failed\n");
        DestroyWindow(s_hwnd);
        s_hwnd = NULL;
        sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=gdi");
        gui_window_unavailable_stop();
        return;
    }
    s_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    s_bmi.bmiHeader.biWidth = PSP_W;
    s_bmi.bmiHeader.biHeight = -PSP_H;          /* top-down */
    s_bmi.bmiHeader.biPlanes = 1;
    s_bmi.bmiHeader.biBitCount = 32;
    s_bmi.bmiHeader.biCompression = BI_RGB;
    s_last_ns = SDL_GetTicksNS();
    s_on = 1;
    if (s_headless_accept_requested) s_headless_accept_ready = 1;
    sr_gui_request_launcher_foreground(
        IsWindowVisible(s_hwnd), s_hwnd,
        sr_gui_raise_gdi_window, "gdi");
    /* Here when SR_VIDEO=gdi asked for this window, or when Vulkan did not start. */
    gui_report_render_path(vulkan_asked, false, gpu_ge_asked, false, false, 0u);
    /* This window has no in-game UI pass, so it cannot show the cheats marker (cheats.h). */
    sr_cheats_marker_unavailable("the GDI window has no in-game UI");
#ifdef SR_SDL3VK
    gui_texdump_at_start();   /* no Vulkan GE in the GDI window: an asked-for dump is refused and said */
#endif
    sr_gui_boot_event("BOOT_EVENT phase=window_ready backend=gdi");
#else /* !_WIN32: no GDI presenter on this host */
    /* No Win32/GDI window exists here, so there is no fallback to take. The
     * refusal is reported and s_on stays 0: the runtime keeps executing the
     * guest and the framebuffer capture/diagnostics keep working, but nothing
     * claims a window that was never created. A launch that needs a window
     * stops instead (gui_window_unavailable_stop, #5083). */
    fprintf(stderr,
            "gui_init: SDL3/Vulkan init failed and no Win32/GDI presenter exists on "
            "this host; %s\n", gui_no_window_outcome());
    s_on = 0;
#ifdef SR_SDL3VK
    gui_texdump_at_start();   /* nor without a window: an asked-for dump is refused and said */
#endif
    sr_gui_boot_event("BOOT_EVENT phase=window_unavailable backend=none");
    gui_window_unavailable_stop();
#endif /* _WIN32 */
}

int gui_on(void) { return s_on; }
unsigned gui_graphics_losses(const char **last) {
#ifdef SR_SDL3VK
    if (last) *last = sdl3vk_device_loss_text();
    return sdl3vk_device_losses();
#else
    if (last) *last = "";
    return 0u;
#endif
}
int gui_display_refused(void) {
#ifdef SR_SDL3VK
    return s_display_refused;
#else
    return 0;   /* only the SDL3/Vulkan window refuses a display */
#endif
}
/* 1 only while a person is looking at a real host window: a presenter is up and it is not the
 * offscreen sink, a headless/dummy-video-driver host, or a headless acceptance launch. Those
 * unattended presenters also report gui_on(), but nobody there can press START, so the
 * runtime's bootstrap input (h_CtrlButtons) must keep running for them. */
int gui_interactive(void) {
    if (!s_on || s_offscreen || s_headless_accept_requested) return 0;
#if defined(SR_SDL3VK) || defined(_WIN32)
    if (sr_gui_is_headless_presenter()) return 0;
#endif
    return 1;
}
#endif /* !SR_GUI_PRESENT_SELFTEST */
#if defined(SR_GUI_INPUT_PATH) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
uint32_t gui_buttons(void) { return s_buttons; }
uint64_t gui_input_poll_ns(void) { return s_input_poll_ns; }
void gui_analog(uint8_t *lx, uint8_t *ly) { if (lx) *lx = s_lx; if (ly) *ly = s_ly; }
int gui_stick_dead_zone(void) { return s_stick_dead_zone; }
int gui_pad_present(void) { return s_pad_present; }
uint32_t gui_consume_button_pulses(void) {
    uint32_t pulses = 0u;
#ifdef SR_SDL3VK
    if (s_sdl3) {
        pulses = sdl3vk_consume_button_pulses();
        sync_sdl_input_state();   /* no poll here: the poll stamp stays */
    }
#endif
    return pulses;
}
#endif /* SR_GUI_INPUT_PATH */
#ifndef SR_GUI_PRESENT_SELFTEST

/* Gamepad presses since the last call (osk_overlay.h). The keyboard takes them every VBLANK,
 * so the list never builds up while it is closed. Returns 0 when no SDL3 presenter is up: the
 * GDI and offscreen presenters have no SDL3 gamepad. The overlay host governs drawing, not this
 * read; the presses are drained whether or not the host is on. */
uint32_t gui_pad_pulses_take(void) {
#ifdef SR_SDL3VK
    if (s_sdl3) return sdl3vk_take_pad_pulses();
#endif
    return 0u;
}

/* Present a framebuffer at guest address fbaddr. fmt: 0=5650, 1=5551, 2=4444, 3=8888.
 * stride is in pixels (PSP buffer width, typically 512). */
/* Convert the guest framebuffer to the BGRA words both presenters consume. The
 * offscreen sink converts too, so this is not behind a presenter #if. */
/* One framebuffer word (a 16-bit format in the low half) as the BGRA word the presenters take. */
static uint32_t bgra_from_fb_word(uint32_t p, int fmt) {
    int rr, gg, bb;
    if (fmt == 3) {
        rr = p & 0xFF; gg = (p >> 8) & 0xFF; bb = (p >> 16) & 0xFF;
    } else if (fmt == 1) {     /* 5551 */
        rr = (p & 0x1F) << 3; gg = ((p >> 5) & 0x1F) << 3; bb = ((p >> 10) & 0x1F) << 3;
    } else if (fmt == 2) {     /* 4444 */
        rr = (p & 0xF) << 4; gg = ((p >> 4) & 0xF) << 4; bb = ((p >> 8) & 0xF) << 4;
    } else {                   /* 5650 */
        rr = (p & 0x1F) << 3; gg = ((p >> 5) & 0x3F) << 2; bb = ((p >> 11) & 0x1F) << 3;
    }
    return ((uint32_t)rr << 16) | ((uint32_t)gg << 8) | (uint32_t)bb;
}

static void convert_fb_pixels(uint32_t fbaddr, int fmt, uint32_t stride) {
    for (int y = 0; y < PSP_H; y++) {
        /* Enhanced 32-bit colour (#2050): the software renderer's host twin gives the row when
         * it is on (RGBA8); off, and always under the Vulkan renderer, it returns 0. */
        uint32_t *row = s_px + y * PSP_W;
        if (ge_twin_present_row(fbaddr, fmt, stride, y, row, PSP_W)) {
            for (int x = 0; x < PSP_W; x++) {
                const uint32_t c = row[x];
                row[x] = ((c & 0xFFu) << 16) | (c & 0xFF00u) | ((c >> 16) & 0xFFu);
            }
            continue;
        }
        for (int x = 0; x < PSP_W; x++) {
            uint32_t i = (uint32_t)(y * (int)stride + x);
            uint32_t p;
            if (fmt == 3) {
                /* display_host_span_valid checks the complete framebuffer before this
                 * conversion. Read framebuffer storage literally: sr_r32 reserves the
                 * GE status port at 0x04084000, which can otherwise replace a pixel when
                 * a PSP VRAM framebuffer spans that address. */
                memcpy(&p, SR_HOST(fbaddr + i * 4), sizeof p);
            } else {
                p = sr_r16(fbaddr + i * 2);
            }
            s_px[y * PSP_W + x] = bgra_from_fb_word(p, fmt);
        }
    }
}

#if defined(SR_SDL3VK) && !defined(SR_GUI_PRESENT_SELFTEST)
/* The software renderer's Fill picture in s_wide_px (ge_wide_picture): the left wing, s_px
 * (the frame, with anything drawn over it), then the right wing, converted like the frame.
 * Wings the shown frame did not draw are black, never an earlier frame's; so are the wings of a
 * frame the GPU renderer drew and this path presents (its canvases are on the GPU). Returns the
 * picture's width, or 0 when Fill is off and the frame is presented alone. */
static uint32_t s_wide_px[SDL3VK_UPLOAD_MAX_W * PSP_H];

static int gui_wide_compose(uint32_t fbaddr) {
    if (!s_wide_on) return 0;
    return ge_wide_picture(fbaddr, s_px, s_wide_px, bgra_from_fb_word);
}
#endif

/* A guest frame: the conversion plus the first-frame boot milestone. */
static void convert_fb(uint32_t fbaddr, int fmt, uint32_t stride) {
    convert_fb_pixels(fbaddr, fmt, stride);
    static int s_first_frame = 1;
    if (s_first_frame) {
        s_first_frame = 0;
        unsigned long nz = 0;
        for (int yy = 0; yy < PSP_H; yy++)
            for (int xx = 0; xx < PSP_W; xx++)
                if (s_px[yy * PSP_W + xx] & 0x00FFFFFF) nz++;
        fprintf(stderr, "[FIRST_FRAME] non_zero_pixels=%lu / total=%u\n", nz, PSP_W * PSP_H);
        sr_gui_boot_event("BOOT_EVENT phase=first_frame source=cpu nonzero_pixels=%lu total_pixels=%u",
                nz, PSP_W * PSP_H);
        if (getenv("SR_FIRST_FRAME_DUMP")) {
            FILE *raw = fopen("vram_first.bin", "wb");
            if (raw) {
                for (uint32_t a = 0x04000000; a < 0x04000000u + 480u * 272u * 2u; a++)
                    fputc((int)sr_r8(a), raw);
                fclose(raw);
                fprintf(stderr, "[FIRST_FRAME] dumped VRAM 0x04000000 -> vram_first.bin\n");
            }
            FILE *ppm = fopen("frame_first.ppm", "wb");
            if (ppm) {
                fprintf(ppm, "P6\n480 272\n255\n");
                for (int yy = 0; yy < PSP_H; yy++)
                    for (int xx = 0; xx < PSP_W; xx++) {
                        uint32_t p = s_px[yy * PSP_W + xx];
                        unsigned char rgb[3] = { (unsigned char)((p >> 16) & 0xFF),
                                                (unsigned char)((p >> 8) & 0xFF),
                                                (unsigned char)(p & 0xFF) };
                        fwrite(rgb, 1, 3, ppm);
                    }
                fclose(ppm);
                fprintf(stderr, "[FIRST_FRAME] dumped BGRA -> frame_first.ppm\n");
            }
        }
    }
}

/* ---- quit (#1377, #1392) ---------------------------------------------------------------
 * Every way the person asks to quit goes through gui_quit_request: the window's close (SDL3,
 * or a Win32 WM_QUIT), a presenter that reports the window closed, and the pause overlay's
 * Quit or a close while paused. Nothing here exits the process. The first request notifies the
 * guest's registered exit callback (hle.c); once sr_exit_request_stop_due says the run should
 * end, gui_stop_requested reports it to the scheduler (the driver polls it through
 * sr_sched_stop_requested), which stops at its next boundary. sched_run then returns to the
 * driver, which writes the SR_PERF summary, releases the presenter (gui_shutdown) and returns
 * from main, so every stdio stream is flushed and every atexit handler runs. The guest threads
 * are coroutines left suspended at a scheduler boundary; no atexit handler resumes one. */
#endif /* !SR_GUI_PRESENT_SELFTEST */
#ifdef SR_GUI_INPUT_PATH
static int s_quit_requested;

#if defined(SR_SDL3VK) || defined(_WIN32)   /* the presenters that have a window to close */
static void gui_quit_request(void) {
    if (!s_quit_requested) {
        s_quit_requested = 1;
        sr_gui_boot_event("BOOT_EVENT phase=quit_requested");
    }
    (void)sr_exit_request_stop_due();
}
#endif

int gui_quit_requested(void) {
    return s_quit_requested;
}
#endif /* SR_GUI_INPUT_PATH */

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
static void gui_renderer_lost_check(void);
#endif
#ifndef SR_GUI_PRESENT_SELFTEST
static int s_quit_stop_reported;

int gui_stop_requested(void) {
    if (gui_headless_acceptance_complete()) return 1;
    if (!s_quit_requested || !sr_exit_request_stop_due()) return 0;
    if (!s_quit_stop_reported) {
        s_quit_stop_reported = 1;
        fprintf(stderr, "SR_QUIT: the run stops at the scheduler's next boundary\n");
        fflush(stderr);
    }
    return 1;
}

#endif /* !SR_GUI_PRESENT_SELFTEST */

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
/* gui_pump with the SDL3 presenter. */
static void gui_pump_sdl3(void) {
    /* The scheduler also pumps while away and once after Resume, with
     * the overlay still claiming input. Don't feed the game or its OSK. */
    if (sdl3vk_app_backgrounded() || sdl3vk_input_claimed()) {
        if (sdl3vk_app_backgrounded()) sdl3vk_wait_events(100u);
        if (!sdl3vk_poll()) gui_quit_request();
        return;
    }
    /* Claimed before the poll, as before every present: a key this poll reads is the keyboard's
     * from the moment the game opened it, never the game's (#5722). */
    if (sr_osk_overlay_active()) gui_claim_keyboard();
    if (!sdl3vk_poll()) gui_quit_request();
    sync_sdl_input();
    gui_renderer_lost_check();   /* a loss the GE met is answered before anything is drawn again */
}
#endif

#ifndef SR_GUI_PRESENT_SELFTEST
void gui_pump(void) {
    if (!s_on) return;
    if (s_offscreen) return;
    gui_dialog_box_step();
#ifdef SR_SDL3VK
    if (s_sdl3) {
        gui_pump_sdl3();
        return;
    }
#endif
#ifdef _WIN32
    MSG msg;
    while (PeekMessageW(&msg, 0, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) { gui_quit_request(); continue; }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (sched_auto_load_enabled())
            sched_auto_load_host_input(read_keys(), 128u, 128u);
    }
    /* A game can ask before its first framebuffer (#5899). There is no picture for
     * VBLANK to repeat yet. Draw changes on the blank GDI frame, including dismissal. */
    if (!s_quit_requested && !s_shown_fb.valid && sr_dialog_ui_awaiting_draw() && !IsIconic(s_hwnd))
        gdi_blit();
#endif
}

#endif /* !SR_GUI_PRESENT_SELFTEST */

/* CPU-backed presenters consume guest memory, so cross the same lazy GE read
 * barrier as the scalar accessors before converting a complete framebuffer. The
 * direct Vulkan present path bypasses this helper and keeps its target resident.
 * The span is every byte convert_fb_pixels reads: PSP_W pixels on each of PSP_H rows,
 * stride pixels apart. sceDisplaySetFrameBuf takes any stride that is a multiple of 64,
 * so under PSP_W the rows overlap and the last one ends past stride * PSP_H; the span is
 * then (PSP_H - 1) * stride + PSP_W pixels. */
static int display_cpu_source_current(uint32_t fbaddr, int fmt, uint32_t stride) {
    if (fmt < 0 || fmt > 3 || stride == 0u) return 0;
    uint32_t row_bytes, total_bytes, last_row_start, read_bytes;
    uint32_t bytes_per_pixel = fmt == 3 ? 4u : 2u;
    if (!sr_size_mul_ok(stride, bytes_per_pixel, &row_bytes) ||
        !sr_size_mul_ok(row_bytes, PSP_H, &total_bytes) ||
        !sr_size_mul_ok(row_bytes, PSP_H - 1u, &last_row_start) ||
        !sr_size_add_ok(last_row_start, PSP_W * bytes_per_pixel, &read_bytes)) return 0;
    if (read_bytes > total_bytes) total_bytes = read_bytes;
    return sr_guest_span_readable_current(fbaddr, total_bytes);
}

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
/* gui_present's end with the SDL3 presenter, after whichever present ran (the GPU's, the CPU's
 * or none): Ace's pacing step, the render-fallback window, and the restart of lost graphics
 * (#5857), or the stop of a terminal renderer (#3741). A repeated dialog picture is no flip:
 * only the lost-renderer check applies. */
static void gui_present_end(int accepted, int display_busy) {
    if (!s_present_again) {
        gui_ace_presented(accepted, display_busy);
        gui_render_fallback_presented(accepted);
    }
    gui_renderer_lost_check();
}
#endif

#if defined(SR_GUI_INPUT_PATH) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
static void gui_headless_acceptance_record_present(int accepted) {
    if (!accepted || !s_headless_accept_requested ||
        !s_headless_accept_ready || s_offscreen ||
        s_headless_accept_complete) return;
    s_headless_accept_presented++;
    if (s_headless_accept_presented >= s_headless_accept_target) {
        s_headless_accept_complete = 1;
    }
}

/* The last step of every gui_present, for a picture of the title's: it counts towards the
 * acceptance checkpoint and keeps the pace. One repeated for a dialog is no frame and does
 * neither. A step of its own, so the selftest runs the code every flip ends with. */
static void gui_present_flip(int accepted) {
    if (s_present_again) return;
    gui_headless_acceptance_record_present(accepted);
    /* Pace to ~60 Hz so the intro/menus play at a watchable speed. Skipped when the scheduler
     * already paces vblanks to real time (the default): pacing twice on unaligned grids makes
     * frames miss their vblank and costs a whole extra period (30/20 fps quantization). */
    if (!gui_host_paced()) {
        const uint64_t now_ns = SDL_GetTicksNS();
        const uint64_t period_ns = 1000000000u / 60u;
        if (now_ns - s_last_ns < period_ns)
            SDL_DelayPrecise(period_ns - (now_ns - s_last_ns));
    }
    s_last_ns = SDL_GetTicksNS();
}

#ifdef SR_SDL3VK
/* A refresh between flips uses only the presenter's private images. A busy
 * display gets another try next refresh. */
static uint64_t gui_match_pump(uint64_t now) {
    if (now < s_match_next) return s_match_next;
    if (!s_ace_smooth || !s_on || s_quit_requested || s_offscreen ||
        sr_capture_is_armed() || sr_osk_overlay_active() || sdl3vk_present_unseen()) {
        ace_smooth_held_missed(0);
        match_reset();
        return 0;
    }
    if (match_period() != s_match_period || now >= s_match_next + s_match_period ||
        (s_match.tick && now >= s_match_limit)) {
        ace_smooth_note_dropped();
        ace_match_reset(&s_match);
    }
    match_advance(now);
    if (s_match.tick) {
        (void)ace_match_present(&s_match);
        return s_match_next;
    }
    if (sdl3vk_present_backlog() >= GUI_ACE_BACKLOG) {
        ace_match_reset(&s_match);
        ace_smooth_note_dropped();
        return s_match_next;
    }
    int result = sdl3vk_present_held();
    if (!result) gui_quit_request();
    gui_renderer_lost_check();
    if (!ace_match_pump) return 0;
    if (result != 1) {
        /* A missed refresh gives the next slot to the real frame. */
        ace_match_reset(&s_match);
        ace_smooth_note_dropped();
        if (result == SDL3VK_PRESENT_DISPLAY_BUSY) ace_smooth_held_missed(1);
    } else {
        ace_smooth_note_present(s_ace_present_kind, SDL_GetTicksNS());
        if (s_ace_present_kind == ACE_PRESENT_HELD) {
            s_match.tick = 0;
            ace_match_pump = NULL;
        }
    }
    return ace_match_pump ? s_match_next : 0;
}
#endif

/* The VBLANK after an in-between: its held frame goes to the screen. Nothing of the guest runs
 * and no capture can be armed here, and the VBLANK's timing is the host's present cost, like any
 * other. The present reads the window's events, so, as after every present, they go to the
 * game's input state before its controller sample later in this VBLANK reads it (a tap seen
 * only by the presenter would be cleared unread), and a closed window requests quit. Off,
 * ace_smooth_vblank says no. */
void gui_ace_vblank(uint32_t vcount) {
#ifdef SR_SDL3VK
    gui_renderer_lost_check();   /* a loss since the last present: the held frame went with it */
    if (!ace_smooth_vblank(vcount)) return;
    if (sr_osk_overlay_active()) gui_claim_keyboard();
    if (!s_ace_smooth || s_quit_requested || !s_on || !s_sdl3 || s_offscreen ||
        sr_capture_is_armed()) return;
    /* The one present smooth motion adds. With the GPU behind it would block here: the frame stays
     * owed, as when the display is busy, and the next flip shows it if no VBLANK does. */
    if (sdl3vk_present_backlog() >= GUI_ACE_BACKLOG) {
        ace_smooth_held_missed(1);
        return;
    }
    gui_host_toast_poll(); /* the toast's message and badge, outside the UI pass */
    int result = sdl3vk_present_held();
    sync_sdl_input();
    if (result == 0) gui_quit_request();
    gui_renderer_lost_check();
    /* Shown, or not: a display too busy to take it leaves the frame owed, tried again at the
     * next VBLANK or shown by the next flip (ace.h); a failed present or a closed window gives it
     * up, and it is counted. */
    if (result == 1) ace_smooth_note_present(ACE_PRESENT_HELD, SDL_GetTicksNS());
    else ace_smooth_held_missed(result == SDL3VK_PRESENT_DISPLAY_BUSY);
#else
    (void)vcount;
#endif
}

/* The picture on screen once more, so that the window shows the system dialog over it as it stands
 * (recomp.h). Smooth motion's show pass steps aside: it works on the title's frames, and would
 * keep this one or pair it with the next. */
int gui_present_again(uint32_t fbaddr, int fmt, uint32_t stride) {
#if defined(_WIN32) && !defined(SR_GUI_PRESENT_SELFTEST)
    /* The GDI window shows the picture again for its dialog in the same way (#5899): no flip, and
     * no capture or recording takes it. */
    if (s_on && s_hwnd && !s_quit_requested && !sr_capture_is_armed()) {
        s_present_again = 1;
        const int shown = gui_present(fbaddr, fmt, stride);
        s_present_again = 0;
        return shown;
    }
#endif
#ifdef SR_SDL3VK
    if (!s_on || !s_sdl3 || s_quit_requested || sr_capture_is_armed()) return 0;
    s_present_again = 1;
    sdl3vk_set_present_again(1);
    if (s_ace_smooth) sdl3vk_set_show_pass(NULL);
    const int shown = gui_present(fbaddr, fmt, stride);
    if (s_ace_smooth) sdl3vk_set_show_pass(gui_ace_show_pass);
    sdl3vk_set_present_again(0);
    s_present_again = 0;
    return shown;
#else
    (void)fbaddr;
    (void)fmt;
    (void)stride;
    return 0;
#endif
}
#endif /* SR_GUI_INPUT_PATH */

#ifndef SR_GUI_PRESENT_SELFTEST

int gui_present(uint32_t fbaddr, int fmt, uint32_t stride) {
    if (!s_on) return 0;
    if (stride == 0) stride = 512;
    if (s_quit_requested) {
        /* After a quit no frame is presented: the window keeps the last one while the guest
         * runs its exit callback, until the scheduler stops. The window is still pumped. */
        gui_pump();
        return 0;
    }

    if (!present_slot_due()) {
        /* No presenter runs, so an armed capture stays unserviced; the caller resolves it
         * as "nothing attempted" when this returns (fbcap.h). */
        if (sr_perf_enabled) sr_perf_present_skip();
        gui_pump();
        return 0;
    }

    if (s_offscreen) {
        /* display_present_active validates the complete guest span before this
         * call. Conversion is the sink operation: the accepted frame is now
         * resident in the allocated host buffer, with no window or Vulkan WSI
         * dependency. */
        if (!display_cpu_source_current(fbaddr, fmt, stride)) {
            sr_capture_fail("guest framebuffer is unavailable for CPU presentation");
            return 0;
        }
        convert_fb(fbaddr, fmt, stride);
        if (sr_perf_content_on) sr_perf_content_frame(s_px, PSP_W, PSP_H, PSP_W);
        s_offscreen_frames++;
        static int s_present_trace = -1;   /* SR_PRESENT_TRACE, read once */
        if (s_present_trace < 0) s_present_trace = getenv("SR_PRESENT_TRACE") != NULL;
        if (s_present_trace) {
            sr_gui_boot_event("BOOT_EVENT phase=frame_present backend=offscreen frame=%llu",
                    (unsigned long long)s_offscreen_frames);
        }
        /* The converted frame is what this sink accepted: an armed capture publishes
         * exactly these pixels, the same host frame the other presenters show. */
        sr_capture_serve_host(s_px, PSP_W, PSP_H, PSP_W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_frame(s_px, PSP_W, PSP_H, PSP_W * 4u, SR_CAP_ORDER_BGRX);
        return 1;
    }

    int accepted = 1;
    const uint32_t *content = NULL;   /* the shown frame's host pixels (SR_CONTENT_CADENCE) */
#ifdef SR_SDL3VK
    int gpu_action = GUI_GPU_TRY_CPU;   /* what the GPU present did */
    int cpu_result = GUI_CPU_NOT_RUN;   /* what the CPU present returned, when one ran */
    if (s_sdl3) {
        /* Graphics lost since the last present (while the GE drew) are made again first. */
        gui_renderer_lost_check();
        if (s_quit_requested) return 0;
        gui_host_toast_poll(); /* the toast's message and badge, outside the UI pass */
        /* 1. GPU VRAM image fast path: any frame the GPU rasterizer produced is presented
         *    directly from its Vulkan image. GEGPU_PRESENT_SHOWN skips the CPU path;
         *    GEGPU_PRESENT_NOT_RESIDENT (CPU movie frames etc.) falls through to BGRA. */
        accepted = 0;
        /* While the scheduler paces the guest to real time (the default), a game frame never
         * waits for the display: a FIFO (VSync) swapchain that still holds every image returns
         * DISPLAY_BUSY instead of holding back the guest's VBLANK clock (gui_frame_may_skip_busy_display). */
        sdl3vk_set_present_nowait(gui_frame_may_skip_busy_display(gui_host_paced(), sr_capture_is_armed(),
                                                                  sr_capture_pending_is_probe()));
        /* While the on-screen keyboard is open the frame must pass through the host copy the
         * keyboard is drawn on, so the GPU fast path steps aside (the CPU path below). The
         * decision is taken once: osk_open also gates the guest-VRAM sync before that copy. */
        int osk_open = sr_osk_overlay_active();
        /* The resident GPU path polls before its first sync_sdl_input. */
        if (osk_open) gui_claim_keyboard();
        /* Ace Mode's crisp keyboard (ace.h): the GPU frame stays on and the UI pass draws the
         * keyboard over it at the window's resolution. A file or evidence capture takes the
         * CPU path for its frame, so the capture holds the keyboard; the picture probe changes
         * nothing. Off, or with the UI unavailable, this is today's path. */
        int osk_cpu = osk_open;
#ifndef SR_GUI_PRESENT_SELFTEST
        s_ace_keyboard_now = osk_open && s_ace_ui_ready && ace_effective()->text &&
                             !(sr_capture_is_armed() && !sr_capture_pending_is_probe());
        if (s_ace_keyboard_now) osk_cpu = 0;
#endif
#ifndef SR_GUI_PRESENT_SELFTEST
        gui_wide_update(fbaddr);
#endif
        int res = osk_cpu ? GEGPU_PRESENT_NOT_RESIDENT : gegpu_present(fbaddr, fmt, stride);
        sync_sdl_input();
        gpu_action = gui_gpu_result_action(res);
        if (gpu_action == GUI_GPU_CLOSED) gui_quit_request();
        /* Not shown, not failed: the CPU path must not show it either. */
        if (gpu_action == GUI_GPU_NOT_SHOWN && sr_perf_enabled && !s_present_again) sr_perf_present_busy();
        if (gpu_action == GUI_GPU_SHOWN) {
            /* The GPU fast path never reaches convert_fb, which is the only emitter of
             * the first_frame boot milestone. Without this, boot_gate.py can never pass
             * on the default renderer even while the GPU presents every frame. There is
             * no host-side copy of these pixels to count, so the event reports its
             * source instead of a nonzero-pixel total; the gate accepts source=gpu as
             * proof a real frame reached the swapchain. */
            static int s_first_gpu_frame = 1;
            if (s_first_gpu_frame) {
                s_first_gpu_frame = 0;
                sr_gui_boot_event("BOOT_EVENT phase=first_frame source=gpu presented=1");
            }
            sr_display_note_gpu_present();
            accepted = 1;
        }
        if (gpu_action != GUI_GPU_TRY_CPU) goto pace;

        /* 2. CPU-rendered fallback: convert guest VRAM to BGRA and blit through SDL3/Vulkan. */
        if (osk_cpu) {
            /* The GPU fast path was skipped for this frame, so a frame the rasterizer produced
             * may exist only in its Vulkan image. Materialize that target into guest VRAM before
             * convert_fb reads it, the boundary hle.c snapshot_sync_ok() enforces before a dump.
             * NO_TARGET: the frame was never GPU-resident and guest VRAM is already current.
             * FAILED: decline the frame rather than draw the keyboard over stale pixels. */
            GeGpuFbDescriptor d = { fbaddr, (uint32_t)fmt, stride, PSP_W, PSP_H };
            if (gegpu_sync_guest_fb(&d) == GEGPU_SYNC_FAILED) {
                static int s_osk_sync_warned = 0;
                if (s_osk_sync_warned < 3) {
                    s_osk_sync_warned++;
                    fprintf(stderr, "OSK: guest framebuffer synchronisation FAILED for addr=0x%08x "
                                    "fmt=%d stride=%u -- frame not presented\n", fbaddr, fmt, stride);
                }
                sr_capture_fail("keyboard guest framebuffer sync failed");
                goto pace;
            }
        }
        if (res == GEGPU_PRESENT_TARGET_FAILED) {
            /* gegpu_present() found a GPU-valid target for this frame, but preparing or presenting
             * it failed (issue #827). Its newest pixels may exist only in that Vulkan image, so
             * guest VRAM is stale. Materialize it with the same sync the keyboard path uses before
             * the fall-through below reads it. FAILED declines the frame instead of presenting the
             * older pixels still in guest VRAM. */
            GeGpuFbDescriptor d = { fbaddr, (uint32_t)fmt, stride, PSP_W, PSP_H };
            if (gegpu_sync_guest_fb(&d) == GEGPU_SYNC_FAILED) {
                static int s_target_sync_warned = 0;
                if (s_target_sync_warned < 3) {
                    s_target_sync_warned++;
                    fprintf(stderr, "GPU present: target preparation or presentation FAILED and guest "
                                    "framebuffer synchronisation FAILED for addr=0x%08x fmt=%d "
                                    "stride=%u -- frame not presented\n", fbaddr, fmt, stride);
                }
                sr_capture_fail("GPU present target failed: guest framebuffer sync failed");
                goto pace;
            }
        }
        if (!display_cpu_source_current(fbaddr, fmt, stride)) {
            sr_capture_fail("guest framebuffer is unavailable for CPU presentation");
            goto pace;
        }
        convert_fb(fbaddr, fmt, stride);
        /* The keyboard is drawn on the host copy only: the same pixels the window and the
         * frame capture receive, and guest VRAM is untouched. */
#ifndef SR_GUI_PRESENT_SELFTEST
        static OskHitMap keyboard;
        g_ace_frame_caption = sr_movie_frame_caption(fbaddr, stride, (uint32_t)fmt);
        const int painted = osk_cpu && sr_osk_overlay_active();
        if (painted)
            osk_overlay_paint_with_hits(sr_osk_overlay_view(), s_px, PSP_W, PSP_H, &keyboard);
        const int wide_cols = gui_wide_compose(fbaddr);
        if (painted)
            cpu_result = sdl3vk_present_keyboard(wide_cols ? s_wide_px : s_px,
                                                wide_cols ? wide_cols : PSP_W, &keyboard);
        else if (wide_cols)
            cpu_result = sdl3vk_present_rgba_ex(s_wide_px, wide_cols, PSP_H);
        else
#endif
        cpu_result = sdl3vk_present_rgba(s_px);
#ifndef SR_GUI_PRESENT_SELFTEST
        /* Shown: the buffer's next draw begins a new frame and clears its canvas. */
        if (wide_cols && cpu_result == 1) ge_wide_shown(fbaddr);
#endif
        content = s_px;
        sync_sdl_input();
        if (cpu_result == 0) gui_quit_request();
        if (cpu_result == SDL3VK_PRESENT_DISPLAY_BUSY && sr_perf_enabled && !s_present_again)
            sr_perf_present_busy();
        accepted = cpu_result == 1;
        goto pace;
    }
#endif

#ifdef _WIN32
    /* GDI fallback is keyboard-only; controllers are handled by the SDL3 gamepad
     * subsystem (src/rt/gpu_sdl3vk) on the default Vulkan path. */
    gui_pump();
    s_input_poll_ns = sched_host_now_ns();
    s_buttons = read_keys();
    s_lx = 128; s_ly = 128;
    s_pad_present = 0;

    if (!display_cpu_source_current(fbaddr, fmt, stride)) {
        sr_capture_fail("guest framebuffer is unavailable for CPU presentation");
        return 0;
    }
    convert_fb(fbaddr, fmt, stride);
    content = s_px;
    if (!gdi_blit()) {
        sr_capture_fail("GDI present failed");
        return 0;
    }
    /* The DIB just blitted is the converted frame: an armed capture publishes it. A picture
     * repeated for a dialog is no frame of the title's, so neither takes it. */
    if (!s_present_again) {
        sr_capture_serve_host(s_px, PSP_W, PSP_H, PSP_W * 4u, SR_CAP_ORDER_BGRX);
        sr_videorec_frame(s_px, PSP_W, PSP_H, PSP_W * 4u, SR_CAP_ORDER_BGRX);
    }
#else
    /* No GDI presenter on this host and the SDL3 presenter is not active: gui_init
     * reported that, so there is nothing to present and nothing to claim. */
    return 0;
#endif

#ifdef SR_SDL3VK
pace:
#endif
    /* A frame the GPU showed from its own image has no host pixels: counted as not sampled. A picture
     * repeated for a dialog is no present, so it is not counted as a repeated frame either. */
    if (accepted && sr_perf_content_on && !s_present_again) sr_perf_content_frame(content, PSP_W, PSP_H, PSP_W);
#if defined(SR_SDL3VK) && !defined(SR_GUI_PRESENT_SELFTEST)
    if (accepted && s_ace_ui_ready && !s_ace_first_frame_ns) s_ace_first_frame_ns = SDL_GetTicksNS();
#endif
#ifdef SR_SDL3VK
    gui_present_end(accepted, gui_present_busy(gpu_action, cpu_result));
#endif
    if (accepted) {
#ifdef SR_SDL3VK
        s_picture_shown = 1;
#endif
        s_shown_fb.addr = fbaddr;
        s_shown_fb.fmt = fmt;
        s_shown_fb.stride = stride;
        s_shown_fb.valid = 1;
    }
    gui_present_flip(accepted);
    return accepted;
}

#endif /* !SR_GUI_PRESENT_SELFTEST */

#if defined(SR_SDL3VK) && !(defined(SR_GUI_PRESENT_SELFTEST) && defined(SR_GUI_DIALOG_RENDER_SELFTEST))
/* The pause menu's base picture. It is kept between frames, so what it was placed for is kept
 * with it: the swapchain's size and the strips a display cutout takes from it. */
#ifdef SR_GUI_PRESENT_SELFTEST
#ifndef _WIN32
static uint32_t *s_px;
#endif
static uint32_t s_pause_test_px[PSP_W * PSP_H];
#endif
static int          s_pause_have_frame;  /* s_px holds the frozen game frame */
static SDL_Surface  *s_pause_base;       /* the frozen frame under the scrim, at the canvas size */
static int          s_pause_base_w, s_pause_base_h;
static Sdl3VkInsets s_pause_base_inset;

/* Composes the base at the overlay image's size (cw x ch, the swapchain's w x h or the smaller
 * canvas the GPU scales up to it, #4621): the frozen frame placed where a game frame would be
 * on the swapchain (with the scaling in force), then the scrim over all of it. In a smaller
 * canvas the frame is placed in proportion and filtered linearly, since it is scaled again. */
static int gui_pause_compose_base(int cw, int ch, SDL_PixelFormat format, int w, int h) {
    if (!s_pause_base || s_pause_base->w != cw || s_pause_base->h != ch ||
        s_pause_base->format != format) {
        if (s_pause_base) SDL_DestroySurface(s_pause_base);
        s_pause_base = SDL_CreateSurface(cw, ch, format);
        if (!s_pause_base) return 0;
    }
    SDL_Renderer *ren = SDL_CreateSoftwareRenderer(s_pause_base);
    if (!ren) return 0;
    s_pause_base_w = w;
    s_pause_base_h = h;
    s_pause_base_inset = sdl3vk_present_inset(w, h);
    int ok = 1;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_NONE);
    SDL_SetRenderDrawColor(ren, 0, 0, 0, 255);
    SDL_RenderClear(ren);
    if (s_pause_have_frame) {
        SDL_Texture *tex = SDL_CreateTexture(ren, SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STATIC,
                                             PSP_W, PSP_H);
        if (!tex || !SDL_UpdateTexture(tex, NULL, gui_picture_px(s_px), PSP_W * 4)) {
            ok = 0;
        } else {
            Sdl3VkPresentPlan plan = sdl3vk_window_plan(PSP_W, PSP_H, w, h);
            if (plan.w > 0 && plan.h > 0) {
                const int same = cw == w && ch == h;
                const float sx = same ? 1.0f : (float)cw / (float)w;
                const float sy = same ? 1.0f : (float)ch / (float)h;
                SDL_FRect dst = { (float)plan.x * sx, (float)plan.y * sy, (float)plan.w * sx,
                                  (float)plan.h * sy };
                SDL_SetTextureScaleMode(tex, plan.nearest && same ? SDL_SCALEMODE_NEAREST
                                                                  : SDL_SCALEMODE_LINEAR);
                SDL_RenderTexture(ren, tex, NULL, &dst);
            }
        }
        if (tex) SDL_DestroyTexture(tex);
    }
    const uint32_t scrim = nk_ui_theme_n1()->scrim;
    SDL_SetRenderDrawBlendMode(ren, SDL_BLENDMODE_BLEND);
    SDL_SetRenderDrawColor(ren, (Uint8)(scrim >> 24), (Uint8)(scrim >> 16),
                           (Uint8)(scrim >> 8), (Uint8)scrim);
    SDL_RenderFillRect(ren, NULL);
    SDL_RenderPresent(ren);
    SDL_DestroyRenderer(ren);
    return ok;
}

/* Whether the cutout lies elsewhere than where the base keeps clear of it. A phone turned from one
 * landscape to the other keeps its size, so no size event says so (#5939). The plain notice takes
 * the base's surface for its own, so what is asked is the place last composed for, not the surface. */
static int gui_pause_cutout_moved(void) {
    if (!s_pause_base_w) return 0;
    const Sdl3VkInsets now = sdl3vk_present_inset(s_pause_base_w, s_pause_base_h);
    return now.left != s_pause_base_inset.left || now.top != s_pause_base_inset.top ||
           now.right != s_pause_base_inset.right || now.bottom != s_pause_base_inset.bottom;
}
#endif

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* ---- in-game pause presenter (#1159) -------------------------------------------------
 * The scheduler stops the game at a switch point and calls these from its pause loop
 * (SrPauseHost, sched.c). While paused the window shows the frame the guest last had
 * displayed under the overlay scrim. A picture is drawn and presented when something on it
 * changed or the window may have lost the last one: at once when an event changed it, and at most
 * once per display period when the menu changes by itself; a still menu waits on events (#5042).
 * The overlay owns all input: the game reads a released pad, and a button held when the overlay
 * closes stays hidden from the game until it is let go (sdl3vk.h).
 * These repeat presents are not guest presents: they never reach the frame capture, the
 * headless acceptance count, the first-frame milestone or the guest frame rate. */
#ifdef SR_SDL3VK
static int          s_pause_open;
static int          s_pause_resume;      /* the overlay asked to resume */
static int          s_pause_dirty;       /* the overlay image must be drawn again */
static int          s_pause_base_dirty;  /* the frozen frame under the scrim must be composed again */
static int          s_pause_base_upload; /* s_pause_base changed and must be uploaded to the GPU */
static int          s_pause_failure_reported;
static uint64_t     s_pause_next_ns;     /* the next pass is due; 0 is now */
static uint64_t     s_pause_poll_ns;     /* next check for changes without events */
static uint64_t     s_pause_canvas_gen;  /* swapchain the canvas was drawn for */
static int          s_pause_retry;       /* a busy display still needs this canvas */
static SDL_Surface  *s_pause_base;       /* the frozen frame under the scrim, at the canvas size */
static SDL_Surface  *s_pause_surface;    /* transparent premultiplied-alpha menu layer (#5041) */
static SDL_Renderer *s_pause_ren;        /* draws the pages into s_pause_surface */

/* A still menu presents nothing (#5042): the window system keeps its last picture, and one that may
 * be lost comes with an event or a new swapchain. This long after its last check the menu is looked
 * at for what changes without an event (gui_pause_settings_changed). */
#define PAUSE_POLL_NS 1000000000ull
/* The longest one wait for events lasts, minimised or still: between two passes the scheduler's
 * pause loop looks for a stop and for the end of a scripted pause (sched_pause_run). */
#define PAUSE_WAIT_MAX_NS 100000000ull

/* Numeric pause-loop timing summary (#5041): reset on enter, logged once on leave.
 * Prints numbers and dimensions only (no title, disc ID, path or device serial). The interval
 * figures and `late` compare presents that followed each other at the display rate; the time a
 * still menu rests between two pictures is not one of them (#5042). */
#define PAUSE_STATS_BINS 64u   /* 0.5 ms per bin up to 32 ms, plus one overflow bin */
typedef struct PauseStats {
    int      canvas_w, canvas_h;
    int      display_w, display_h;
    uint64_t period_us;
    uint64_t loops;
    uint64_t presents;
    uint64_t changed;
    uint64_t retries;
    uint64_t late;
    uint64_t last_present_ns;
    uint64_t interval_count;
    uint64_t interval_ns;
    uint64_t max_ns;
    uint64_t compose_ns;
    uint64_t present_ns;
    uint64_t hist[PAUSE_STATS_BINS + 1u];
} PauseStats;
static PauseStats s_pause_stats;

/* Pixels of the last composed menu layer the pages (or the notice) drew on: the layer is
 * cleared to transparent before each frame, so 0 means the pause showed only the frozen frame
 * (#4974). Read once, on leave, while the canvas exists. */
static uint64_t gui_pause_menu_pixels(void) {
    uint64_t drawn = 0;
    if (!s_pause_surface) return 0;
    for (int y = 0; y < s_pause_surface->h; y++) {
        const uint8_t *row = (const uint8_t *)s_pause_surface->pixels +
                             (size_t)y * (size_t)s_pause_surface->pitch;
        /* RGBA32 and BGRA32 both name the bytes in memory order, alpha last. */
        for (int x = 0; x < s_pause_surface->w; x++) drawn += row[(size_t)x * 4u + 3u] != 0;
    }
    return drawn;
}

static void gui_pause_stats_log(void) {
    const PauseStats *st = &s_pause_stats;
    const double avg_ms = st->interval_count ? (double)st->interval_ns / (double)st->interval_count / 1e6 : 0.0;
    const double max_ms = (double)st->max_ns / 1e6;
    double p95_ms = 0.0;
    if (st->interval_count) {
        const uint64_t target = (st->interval_count * 95u + 99u) / 100u;
        uint64_t acc = 0;
        for (unsigned i = 0; i <= PAUSE_STATS_BINS; i++) {
            acc += st->hist[i];
            if (acc >= target) {
                p95_ms = i < PAUSE_STATS_BINS ? (double)(i + 1u) * 0.5 : max_ms;
                break;
            }
        }
    }
    const double compose_avg_ms = st->changed ? (double)st->compose_ns / (double)st->changed / 1e6 : 0.0;
    const double present_avg_ms = st->presents ? (double)st->present_ns / (double)st->presents / 1e6 : 0.0;
    fprintf(stderr,
            "SR_PAUSE: stats canvas=%dx%d display=%dx%d period_us=%llu loops=%llu presents=%llu "
            "changed=%llu retries=%llu late=%llu avg_ms=%.2f p95_ms=%.2f max_ms=%.2f "
            "compose_avg_ms=%.2f present_avg_ms=%.2f menu_pixels=%llu\n",
            st->canvas_w, st->canvas_h, st->display_w, st->display_h,
            (unsigned long long)st->period_us, (unsigned long long)st->loops,
            (unsigned long long)st->presents, (unsigned long long)st->changed,
            (unsigned long long)st->retries, (unsigned long long)st->late,
            avg_ms, p95_ms, max_ms, compose_avg_ms, present_avg_ms,
            (unsigned long long)gui_pause_menu_pixels());
}
static NkOverlayHost *s_pause_host;      /* the pages; NULL shows the base and the notice (no SDL3_ttf or fonts) */
static int          s_pause_host_tried;
static char         s_pause_host_error[256];  /* why the pages could not load: the notice's why */
static NkOverlayVram s_pause_vram;       /* the developer pages' (#314) */
static NkOverlayVramCapture s_pause_vram_captures[NK_OVERLAY_VRAM_CAPTURES];
static NkUiImage s_pause_vram_image;
static uint32_t *s_pause_vram_px;
static NkOverlayProfile s_pause_profile;
static SrPerfLiveRow s_pause_profile_rows[SR_PERF_LIVE_ROWS];
static char s_pause_profile_top[2][64];

static void gui_pause_free_canvas(void) {
    nk_overlay_host_unbind(s_pause_host);
    if (s_pause_ren) SDL_DestroyRenderer(s_pause_ren);
    if (s_pause_surface) SDL_DestroySurface(s_pause_surface);
    if (s_pause_base) SDL_DestroySurface(s_pause_base);
    s_pause_ren = NULL;
    s_pause_surface = NULL;
    s_pause_base = NULL;
}

#ifdef SR_GUI_PRESENT_SELFTEST
/* The pause loop's test drives the loop below: it stands in for the frozen frame, the drawing and
 * the run's stop (pause_test_*, at the end of this file). */
#define gui_pause_now_ns       pause_test_now_ns
#define gui_ui_root             pause_test_ui_root
#define gui_pause_freeze        pause_test_freeze
#define gui_pause_compose       pause_test_compose
#define gui_pause_compose_plain pause_test_compose_plain
#define gui_stop_requested      pause_test_stop_requested
#define sdl3vk_set_play_paused  pause_test_play_paused
static uint64_t pause_test_now_ns(void);
static const char *pause_test_ui_root(char *out, size_t cap);
static int pause_test_freeze(void);
static int pause_test_compose(int w, int h, int rgba);
static int pause_test_compose_plain(int w, int h, int rgba);
static int pause_test_stop_requested(void);
static void pause_test_play_paused(int paused);
#else
static uint64_t gui_pause_now_ns(void) { return SDL_GetTicksNS(); }
static int          s_pause_notice_unfit_reported;
static NkOverlayControls s_pause_controls;

int sr_savedata_pause_busy(void);   /* hle.c: a save is in progress, so quitting is refused */

/* The frame under the overlay is the displayed framebuffer as it is now. A framebuffer the
 * GPU rasterizer drew is brought back to guest memory first, the coherence step the keyboard
 * takes before reading it; nothing the guest observes changes. */
static int gui_pause_freeze(void) {
    if (!s_shown_fb.valid) return 0;
    GeGpuFbDescriptor d = { s_shown_fb.addr, (uint32_t)s_shown_fb.fmt, s_shown_fb.stride, PSP_W, PSP_H };
    if (gegpu_sync_guest_fb(&d) == GEGPU_SYNC_FAILED) return 0;
    if (!display_cpu_source_current(s_shown_fb.addr, s_shown_fb.fmt, s_shown_fb.stride)) return 0;
    convert_fb_pixels(s_shown_fb.addr, s_shown_fb.fmt, s_shown_fb.stride);
    return 1;
}

static int gui_pause_scaling_to_overlay(int mode) {
    switch (mode) {
    case SDL3VK_SCALING_INTEGER:  return NK_OVERLAY_SCALING_INTEGER;
    case SDL3VK_SCALING_BILINEAR: return NK_OVERLAY_SCALING_SMOOTH;
    default:                      return NK_OVERLAY_SCALING_SHARP;
    }
}

static int gui_pause_scaling_from_overlay(int scaling) {
    switch (scaling) {
    case NK_OVERLAY_SCALING_INTEGER: return SDL3VK_SCALING_INTEGER;
    case NK_OVERLAY_SCALING_SMOOTH:  return SDL3VK_SCALING_BILINEAR;
    default:                         return SDL3VK_SCALING_SHARP;
    }
}

/* The controls page describes the mapping in force: the session's input profile, its keys
 * and pad bindings, with the pad's buttons named for the pad that is there. */
static void gui_pause_describe_controls(void) {
    nk_overlay_describe_controls(&s_pause_controls, sdl3vk_get_input_profile(),
                                 nk_overlay_host_pad_family(s_pause_host));
}
#endif /* !SR_GUI_PRESENT_SELFTEST */

/* The developer pages' models (#314). gui-present-selftest compiles these functions too and runs
 * them against stubs of ge.c, recomp.c, perf.c and the page's window, with its own shown frame. */
#ifdef SR_GUI_PRESENT_SELFTEST
static struct { uint32_t addr; int fmt; uint32_t stride; int valid; } s_shown_fb;
#endif
static char s_pause_profile_content[64];
static char s_pause_profile_hot[NK_OVERLAY_PROFILE_HOT_BLOCKS][2][64];   /* label, value */
_Static_assert((int)GE_VRAM_VIEW_DISPLAY == (int)NK_OVERLAY_VRAM_DISPLAY &&
                   (int)GE_VRAM_VIEW_DRAW == (int)NK_OVERLAY_VRAM_DRAW &&
                   (int)GE_VRAM_VIEW_DEPTH == (int)NK_OVERLAY_VRAM_DEPTH &&
                   (int)GE_VRAM_VIEW_TEXTURE == (int)NK_OVERLAY_VRAM_TEXTURE &&
                   (int)GE_VRAM_VIEW_SOURCES == (int)NK_OVERLAY_VRAM_SOURCE_COUNT &&
                   GE_VRAM_VIEW_DEPTH16 == NK_OVERLAY_VRAM_DEPTH16,
               "the GE's VRAM view sources are the overlay page's, index for index");
_Static_assert(GE_VRAM_CAPTURE_MAX == NK_OVERLAY_VRAM_CAPTURES,
               "the overlay's Capture row lists every capture ge.c records");
_Static_assert(NK_OVERLAY_VRAM_MAX_SIDE == GE_VRAM_VIEW_MAX_WIDTH &&
                   NK_OVERLAY_VRAM_MAX_SIDE == GE_VRAM_VIEW_MAX_HEIGHT,
               "the overlay clamps a window to the largest one ge.c decodes");
static void gui_pause_copy_vram_sources(const GeVramSources *sources,
                                        NkOverlayVramSurface *out, bool *present,
                                        bool *swizzled) {
    for (int i = 0; i < GE_VRAM_VIEW_SOURCES; i++) {
        const GeVramWindow *w = &sources->window[i];
        NkOverlayVramSurface s = { w->addr, w->stride, w->width, w->height, w->format };
        out[i] = s;
        present[i] = sources->present[i] != 0;
    }
    *swizzled = sources->texture_swizzled != 0;
}

/* The surfaces the display and the GE state name while the game is paused, from the same
 * ge.c function vram-view-identity-selftest runs (ge_shared.h): the displayed framebuffer, the
 * draw target, the depth buffer and the bound texture. The same for each SR_VRAMDUMP capture
 * this run wrote, as ge.c recorded them at that present (ge_vram_capture_info): the page offers
 * a Capture row only when there is one. */
static void gui_pause_describe_vram(void) {
    NkOverlayVram *v = &s_pause_vram;
    GeVramSources sources;
    unsigned count = ge_vram_capture_count();
    ge_vram_view_sources(s_shown_fb.addr, s_shown_fb.stride, (uint32_t)s_shown_fb.fmt,
                         s_shown_fb.valid, &sources);
    gui_pause_copy_vram_sources(&sources, v->sources, v->present, &v->texture_swizzled);
    if (count > NK_OVERLAY_VRAM_CAPTURES) count = NK_OVERLAY_VRAM_CAPTURES;
    v->capture_count = 0;
    for (unsigned i = 0; i < count; i++) {
        NkOverlayVramCapture *c = &s_pause_vram_captures[v->capture_count];
        if (!ge_vram_capture_info(i, &c->vblank, &sources)) break;
        gui_pause_copy_vram_sources(&sources, c->sources, c->present, &c->texture_swizzled);
        v->capture_count++;
    }
    v->captures = v->capture_count ? s_pause_vram_captures : NULL;
}

/* Decodes the viewer's window into the page's image through ge_vram_view_decode, the decode
 * vram-view-identity-selftest runs. Reads only: the surface decoder copies guest bytes as
 * stored, and the bound texture goes through the texture decoder with the GE state left as it
 * is (ge_shared.h). Alpha is shown opaque, as the PSP display shows a framebuffer. */
static void gui_pause_decode_vram(void) {
    const NkOverlayVramView *view = nk_overlay_host_vram_view(s_pause_host);
    const size_t capacity = (size_t)GE_VRAM_VIEW_MAX_WIDTH * GE_VRAM_VIEW_MAX_HEIGHT;
    GeVramWindow window;
    uint32_t width, height;
    int result;
    s_pause_vram.image = NULL;
    s_pause_vram.note = NULL;
    if (!view || !view->chosen) return;
    if (!s_pause_vram_px) s_pause_vram_px = (uint32_t *)malloc(capacity * sizeof(uint32_t));
    if (!s_pause_vram_px) {
        s_pause_vram.note = NK_UI_STR(RUNTIME_VRAM_NO_MEMORY);
        return;
    }
    window.addr = view->view.addr;
    window.stride = view->view.stride;
    window.width = view->view.width;
    window.height = view->view.height;
    window.format = view->view.format;
    /* A capture decodes from the image it wrote (ge_vram_capture_decode), not from memory now. */
    if (view->capture > 0)
        result = ge_vram_capture_decode((unsigned)(view->capture - 1),
                                        view->source == NK_OVERLAY_VRAM_TEXTURE, &window,
                                        s_pause_vram_px, capacity, &width, &height);
    else
        result = ge_vram_view_decode(view->source == NK_OVERLAY_VRAM_TEXTURE, &window,
                                     s_pause_vram_px, capacity, &width, &height);
    if (result == GE_VRAM_VIEW_TEXTURE_REFUSED) {
        s_pause_vram.note = NK_UI_STR(RUNTIME_VRAM_TEXTURE_REFUSED);
        return;
    }
    if (result == GE_VRAM_VIEW_CAPTURE_TEXTURE) {
        s_pause_vram.note = NK_UI_STR(RUNTIME_VRAM_CAPTURE_TEXTURE);
        return;
    }
    if (result == GE_VRAM_VIEW_CAPTURE_LOST) {
        s_pause_vram.note = NK_UI_STR(RUNTIME_VRAM_CAPTURE_LOST);
        return;
    }
    if (result != GE_VRAM_VIEW_SHOWN) {
        s_pause_vram.note = view->capture > 0 ? NK_UI_STR(RUNTIME_VRAM_CAPTURE_WINDOW)
                                              : NK_UI_STR(RUNTIME_VRAM_WINDOW);
        return;
    }
    s_pause_vram_image.width = width;
    s_pause_vram_image.height = height;
    s_pause_vram_image.rgba_pm = (uint8_t *)s_pause_vram_px;
    s_pause_vram_image.serial = nk_ui_image_new_serial();
    s_pause_vram.image = &s_pause_vram_image;
}

static int s_running_menu;   /* the menu is open over a game that goes on (gui_running_menu_open) */

/* The Profile page's rows and bars from the nakagawa-perf-v1 counters (perf.h). Opening the
 * page turns the counters on when nothing else had: they collect from then on. */
static void gui_pause_describe_profile(void) {
    NkOverlayProfile *p = &s_pause_profile;
    /* The guest cannot enter another block during a pause. Keep the populated page
     * until the next pause, but refresh it over a running game. */
    if (s_pause_open && p->row_count) return;
    const SrPerfHistory *history = sr_perf_history();
    int was_on = sr_perf_enabled;
    unsigned rows, hot_rows = 0;
    size_t bars;
    memset(p, 0, sizeof(*p));
    if (!was_on) sr_perf_enable_counters();
    rows = sr_perf_live_rows(sr_perf_history_at(history, 0), s_pause_profile_rows,
                             SR_PERF_LIVE_ROWS);
    for (unsigned i = 0; i < rows; i++) {
        p->rows[p->row_count].label = s_pause_profile_rows[i].label;
        p->rows[p->row_count].value = s_pause_profile_rows[i].value;
        p->row_count++;
    }
    for (unsigned direction = 0; rows && direction < 2u; direction++) {
        SrPerfTopPc top;
        if (!sr_perf_top_transitions(direction, &top, 1)) continue;
        snprintf(s_pause_profile_top[direction], sizeof(s_pause_profile_top[direction]),
                 "0x%08X x%llu %s", (unsigned)top.pc, (unsigned long long)top.count, top.reason);
        p->rows[p->row_count].label = direction ? NK_UI_STR(RUNTIME_PROFILE_TO_AOT)
                                                : NK_UI_STR(RUNTIME_PROFILE_TO_INTERPRETER);
        p->rows[p->row_count].value = s_pause_profile_top[direction];
        p->row_count++;
    }
    if (rows) {
        /* SR_CONTENT_CADENCE's counts, when the interval has any. */
        const SrPerfLiveInterval *iv = sr_perf_history_at(history, 0);
        if (iv->content_changed + iv->content_repeated + iv->content_missing) {
            snprintf(s_pause_profile_content, sizeof(s_pause_profile_content),
                     NK_UI_STR(RUNTIME_PROFILE_PICTURE_COUNTS),
                     (unsigned long long)iv->content_changed, (unsigned long long)iv->content_repeated,
                     (unsigned long long)iv->content_missing);
            p->rows[p->row_count].label = NK_UI_STR(RUNTIME_PROFILE_PICTURE);
            p->rows[p->row_count].value = s_pause_profile_content;
            p->row_count++;
        }
    }
    if (rows) {
        /* The SR_PROFILE counts, when this run has them: how often each block was entered. */
        SrProfBlock hot[NK_OVERLAY_PROFILE_HOT_BLOCKS];
        uint64_t total;
        hot_rows = sr_profile_top_blocks(hot, NK_OVERLAY_PROFILE_HOT_BLOCKS, &total);
        for (unsigned i = 0; i < hot_rows; i++) {
            char *label = s_pause_profile_hot[i][0], *value = s_pause_profile_hot[i][1];
            snprintf(label, sizeof(s_pause_profile_hot[i][0]), NK_UI_STR(RUNTIME_PROFILE_HOT_BLOCK), i + 1u);
            snprintf(value, sizeof(s_pause_profile_hot[i][1]), NK_UI_STR(RUNTIME_PROFILE_HOT_SHARE),
                     (unsigned)hot[i].pc, 100.0 * (double)hot[i].count / (double)total);
            p->rows[p->row_count].label = label;
            p->rows[p->row_count].value = value;
            p->row_count++;
        }
    }
    bars = history->count < NK_OVERLAY_PROFILE_BARS ? history->count : NK_OVERLAY_PROFILE_BARS;
    for (size_t i = 0; i < bars; i++) {
        const SrPerfLiveInterval *iv = sr_perf_history_at(history, (unsigned)(bars - 1u - i));
        double wall = iv && iv->wall_ns ? (double)iv->wall_ns : 0.0;
        if (!wall) continue;
        p->bars[p->bar_count][NK_OVERLAY_PROFILE_CPU] = (float)((double)iv->cpu_ns / wall);
        p->bars[p->bar_count][NK_OVERLAY_PROFILE_GE_WAIT] = (float)((double)iv->ge_wait_ns / wall);
        p->bars[p->bar_count][NK_OVERLAY_PROFILE_PRESENT] = (float)((double)iv->present_ns / wall);
        p->bars[p->bar_count][NK_OVERLAY_PROFILE_IDLE] = (float)((double)iv->idle_ns / wall);
        p->bar_count++;
    }
    p->note = hot_rows ? NK_UI_STR(RUNTIME_PROFILE_NOTE_HOT)
          : rows ? NK_UI_STR(RUNTIME_PROFILE_NOTE)
          : s_running_menu ? NK_UI_STR(RUNTIME_PROFILE_NOTE_RUNNING)
          : was_on ? NK_UI_STR(RUNTIME_PROFILE_NOTE_WAIT)
                   : NK_UI_STR(RUNTIME_PROFILE_NOTE_START);
}

#ifndef SR_GUI_PRESENT_SELFTEST
/* The Settings page's Dump textures row (ge_gpu.h, gegpu_texdump_start): on writes the textures
 * the game draws from now on into <user data>/texdump/<disc ID>; a refused start says why on the
 * row and in the log. */
static char s_pause_texdump_note[240];

static void gui_pause_texdump(int on) {
    s_pause_texdump_note[0] = '\0';
    if (!on) {
        gegpu_texdump_stop();
        return;
    }
    char dir[900], err[200];
    /* The renderer first: a run that cannot dump says so, and resolves (and so makes) no user data
     * folder on the way. */
    const char *unavailable = gegpu_texdump_unavailable();
    if (unavailable) {
        snprintf(err, sizeof err, "%s", unavailable);
    } else if (!sr_texdump_folder_for_run(dir, sizeof dir)) {
        snprintf(err, sizeof err, "%s", NK_UI_STR(RUNTIME_TEXDUMP_NO_FOLDER));
    } else if (gegpu_texdump_start(dir, err, sizeof err)) {
        return;
    }
    snprintf(s_pause_texdump_note, sizeof s_pause_texdump_note, NK_UI_STR(RUNTIME_TEXDUMP_REFUSED), err);
    fprintf(stderr, "TEX_DUMP: refused (%s)\n", err);
}

/* SR_TEX_DUMP=1 starts the dump with the run, as the row does once the game is paused, so the
 * dump also holds what the game shows before the first pause and a script can take one unattended.
 * Any other value, or none, leaves it off. The row turns it off like a dump started there. */
static void gui_texdump_at_start(void) {
    const char *v = getenv("SR_TEX_DUMP");
    if (v && strcmp(v, "1") == 0) gui_pause_texdump(1);
}

/* A mark is for the launcher's problem report, which a one-game Lite build does not have and the
 * Android app cannot make: the menu offers no mark there. */
#if defined(SR_LITE_PROFILE) || defined(__ANDROID__)
#define PAUSE_CAN_MARK false
#else
#define PAUSE_CAN_MARK true
#endif

/* Carries out what the person chose on a page. */
static void gui_pause_act(NkOverlayAction action) {
    switch (action.kind) {
    case NK_OVERLAY_ACT_RESUME:
        s_pause_resume = 1;
        break;
    case NK_OVERLAY_ACT_QUIT:
        /* Confirmed, and refused by the page while a save is in progress: the same quit
         * request a window close makes. The game resumes when it has an exit callback to
         * run; otherwise the pause loop's stop check ends the run (gui_pause_quit). */
        fprintf(stderr, "SR_PAUSE: quit to library\n");
        fflush(stderr);
        gui_quit_request();
        if (!gui_stop_requested()) s_pause_resume = 1;
        break;
    case NK_OVERLAY_ACT_SET_SCALING:
        if (sdl3vk_set_present_scaling(gui_pause_scaling_from_overlay(action.value)))
            s_pause_base_dirty = 1;
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_TOGGLE_CHEAT:
        if (!s_running_menu && !sr_cheats_toggle((size_t)action.value))
            fprintf(stderr, "CHEATS: cannot change this cheat now\n");
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_SET_HUD:
        sdl3vk_hud_set_enabled(action.value != 0);
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_SET_READOUT:
        ace_set_readout(action.value != 0);
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_SET_FULLSCREEN:
    case NK_OVERLAY_ACT_SET_PACING:
        /* A fullscreen change resizes the window; the pause loop composes the frame again
         * on the pixel-size event that follows. */
        (void)pause_display_act(action, sdl3vk_set_fullscreen);
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_VRAM_VIEW:
        if (sdl3vk_developer_mode()) gui_pause_decode_vram();
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_SET_TEXDUMP:
        gui_pause_texdump(action.value != 0);
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_SET_RENDER_SCALE:
        gui_pause_render_scale(action.value);
        s_pause_dirty = 1;
        break;
    case NK_OVERLAY_ACT_MARK_PROBLEM:
        (void)pause_mark_act(action, stderr, sr_display_vcount());
        s_pause_dirty = 1;
        break;
    default:
        break;
    }
}

/* The pause as one plain picture, for a menu that cannot be drawn (#5925): the notice, with no
 * reason, on the frozen frame itself, so nothing but that one image is needed. It takes the menu
 * layer's place in s_pause_surface. 0 when it cannot be drawn whole. */
static int gui_pause_compose_plain(int w, int h, int rgba) {
    float display_scale = 1.0f, pixels_per_point = 1.0f;
    PauseNotice notice;
    (void)sdl3vk_window_scales(&display_scale, &pixels_per_point);
    gui_pause_free_canvas();
    if (!pause_notice_layout(&notice, w, h, display_scale, "") ||
        !gui_pause_compose_base(w, h, rgba ? SDL_PIXELFORMAT_RGBA32 : SDL_PIXELFORMAT_BGRA32, w, h))
        return 0;
    s_pause_surface = s_pause_base;
    s_pause_base = NULL;
    s_pause_base_upload = 0;
    s_pause_ren = SDL_CreateSoftwareRenderer(s_pause_surface);
    return s_pause_ren && pause_notice_paint(s_pause_ren, &notice) && SDL_RenderPresent(s_pause_ren);
}

/* What the pages show now, for a paused game and for one that goes on behind the menu. Its strings
 * stay until the next call. */
static NkOverlayModel gui_pause_model(void) {
    NkOverlayModel model;
    static char game_title[SR_WINDOW_TITLE_GAME_MAX + 1];
    gui_pause_describe_controls();
    memset(&model, 0, sizeof(model));
    /* The launcher's SR_GAME_TITLE, cleaned as the window caption cleans it. */
    (void)sr_window_title_from_env(game_title, sizeof(game_title));
    model.title_name = game_title;
    model.disc_id = getenv("SR_DISC_ID");
    model.scaling = gui_pause_scaling_to_overlay(sdl3vk_present_scaling());
    model.hud_on = sdl3vk_hud_is_enabled() != 0;
    /* Enhanced or Ace (ace.h): the menu says what it does; the readout is a live switch while
     * the in-game UI can draw it. Nothing in an authentic run. */
    static char ace_caption[ACE_WORDS_MAX + 40];   /* "<tier>: " and the words */
    ace_caption[0] = '\0';
    if (g_ace_on) {
        char words[ACE_WORDS_MAX];
        if (ace_feature_words(words, sizeof(words)) > 0)
            snprintf(ace_caption, sizeof(ace_caption), "%s: %s", ace_tier_name(), words);
        else
            snprintf(ace_caption, sizeof(ace_caption), "%s", ace_tier_name());
    }
    model.ace_caption = ace_caption;
    model.ace_readout = s_ace_ui_ready ? (ace_effective()->readout ? 2 : 1) : 0;
    /* The display rows (#2002): a window that can change mode, and the launcher's two
     * Frame pacing choices. */
    model.fullscreen = pause_fullscreen_row(sdl3vk_fullscreen());
    model.pacing = pause_pacing_row(present_cap());
    model.render_scale = gui_pause_render_scale_row();
    model.render_scale_note = s_pause_render_scale_note;
    model.render_scale_saved = gui_pause_render_scale_saved();
    model.texdump = gegpu_texdump_row();
    model.texdump_note = s_pause_texdump_note;
    gegpu_texdump_status(&model.texdump_saved, &model.texdump_changing, &model.texdump_stopped);
    model.can_mark = PAUSE_CAN_MARK;
    model.mark_written = s_pause_mark_written != 0;
    model.running = s_running_menu != 0;
    if (!model.running) {
        model.cheat_count = sr_cheats_count();
        model.cheat_info = sr_cheats_info;
    }
    model.saving = sr_savedata_pause_busy() != 0;
    model.controls = s_pause_controls.rows;
    model.control_count = s_pause_controls.count;
    /* The developer pages exist only in developer mode (#314); the model carries them
     * nothing otherwise, and the pages refuse to draw without the flag. */
    model.developer = sdl3vk_developer_mode() != 0;
    if (model.developer) {
        gui_pause_describe_vram();
        model.vram = &s_pause_vram;
        if (nk_overlay_host_screen(s_pause_host) == NK_OVERLAY_SCREEN_PROFILE) {
            gui_pause_describe_profile();
            model.profile = &s_pause_profile;
        }
    }
    return model;
}

/* Draws the overlay layers for a w x h swapchain: the base (when it changed), and the pages on
 * their own transparent layer, which the presenter lays over the base on the GPU (#5041). The pages
 * are composed on the canvas nk_overlay_canvas_for picks, which the presenter scales up to the
 * swapchain (#4621); the notice shown without them is composed at the swapchain's size. */
static int gui_pause_compose(int w, int h, int rgba) {
    SDL_PixelFormat format = rgba ? SDL_PIXELFORMAT_RGBA32 : SDL_PIXELFORMAT_BGRA32;
    float display_scale = 1.0f, pixels_per_point = 1.0f;
    (void)sdl3vk_window_scales(&display_scale, &pixels_per_point);
    NkOverlayCanvas canvas = { w, h, display_scale, 1.0f, 0.0f, 0.0f };
    if (s_pause_host) canvas = nk_overlay_canvas_for(w, h, display_scale);
    if (!s_pause_surface || s_pause_surface->w != canvas.w || s_pause_surface->h != canvas.h ||
        s_pause_surface->format != format) {
        gui_pause_free_canvas();
        s_pause_surface = SDL_CreateSurface(canvas.w, canvas.h, format);
        s_pause_ren = s_pause_surface ? SDL_CreateSoftwareRenderer(s_pause_surface) : NULL;
        if (!s_pause_ren) {
            gui_pause_free_canvas();
            return 0;
        }
        s_pause_base_dirty = 1;
    }
    if (s_pause_base_dirty) {
        if (!gui_pause_compose_base(canvas.w, canvas.h, format, w, h)) return 0;
        s_pause_base_dirty = 0;
        s_pause_base_upload = 1;
    }
    /* The host keeps the pages' layer between frames and draws again only what changed, so
     * nothing else may draw on it (#5041). */
    if (s_pause_host) {
        NkOverlayModel model = gui_pause_model();
        NkOverlayAction action;
        /* The host consumed this frame's events to make its choice, whether or not the frame
         * could then be drawn (overlay_host.h), so the choice is carried out either way: a
         * Resume or Quit chosen on a failed frame is never lost. */
        bool drawn = nk_overlay_host_draw(s_pause_host, s_pause_ren, canvas.display_scale,
                                          pixels_per_point * canvas.share, &canvas, &model,
                                          &action);
        if (drawn) SDL_RenderPresent(s_pause_ren);
        gui_pause_act(action);
        if (!drawn) return 0;
    } else {
        /* No pages: the notice says why and how to resume (#3403). */
        PauseNotice notice;
        /* The software renderer leaves its last clip on the surface, and the fill honours it. */
        SDL_SetSurfaceClipRect(s_pause_surface, NULL);
        if (!SDL_FillSurfaceRect(s_pause_surface, NULL, 0)) return 0;
        if (!pause_notice_layout(&notice, w, h, display_scale, s_pause_host_error)) {
            if (!s_pause_notice_unfit_reported) {
                s_pause_notice_unfit_reported = 1;
                fprintf(stderr, "SR_PAUSE: the notice that the menu is unavailable does not fit "
                                "a %dx%d window; the pause shows the frozen frame only\n", w, h);
            }
            return 1;
        }
        if (!pause_notice_paint(s_pause_ren, &notice)) {
            /* The notice may have drawn part of its panel before failing; clear the menu layer so
             * the GPU composite shows the frozen base alone. */
            SDL_FlushRenderer(s_pause_ren);
            SDL_SetSurfaceClipRect(s_pause_surface, NULL);
            if (!SDL_FillSurfaceRect(s_pause_surface, NULL, 0)) return 0;
            return 1;
        }
        SDL_RenderPresent(s_pause_ren);
    }
    return 1;
}

/* Exercise the production input handler in the pause-loop selftest too. */
#endif /* SR_SDL3VK */
#endif /* !SR_GUI_PRESENT_SELFTEST */
#ifdef SR_SDL3VK
/* Every input and window event while the overlay is open (sdl3vk_set_input_claim). Guide
 * closes it from any page. The pages take the rest: Esc and the pad's back button go back a
 * page (and resume from the menu), F1 and the pad's Start resume. Without the pages, Esc,
 * F1 and the pad's back button (east) close it. */
static void gui_pause_input(const void *event, void *user) {
    const SDL_Event *ev = (const SDL_Event *)event;
    (void)user;
    switch (ev->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP:
        if (ev->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
            if (ev->gbutton.down) s_pause_resume = 1;
            return;
        }
        break;
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_SAFE_AREA_CHANGED:
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        s_pause_dirty = 1;
        s_pause_base_dirty = 1;
        s_pause_next_ns = 0;
        break;
    /* The window is back, was covered or was turned (on Android a turned screen gets a new
     * swapchain): it may have lost the picture. */
    case SDL_EVENT_WINDOW_EXPOSED:
    case SDL_EVENT_WINDOW_SHOWN:
    case SDL_EVENT_WINDOW_RESTORED:
    case SDL_EVENT_DID_ENTER_FOREGROUND:
    case SDL_EVENT_DISPLAY_ORIENTATION:
        s_pause_dirty = 1;
        s_pause_next_ns = 0;
        break;
    default:
        break;
    }
    if (nk_overlay_host_is_open(s_pause_host)) {
        if (nk_overlay_host_event(s_pause_host, ev, sdl3vk_pad_in_use())) {
            s_pause_dirty = 1;
            s_pause_next_ns = 0;
        }
        return;
    }
    if (pause_bare_key_resumes(ev, nk_overlay_confirm_east())) s_pause_resume = 1;
}

/* ---- the pause when its menu cannot be shown as usual (#5925) ---------------------------------
 * The usual picture is two layers the GPU lays over each other (sdl3vk_present_overlay_layers).
 * When a present in layers fails, or the device has none (Vulkan 1.0), the menu is shown for the
 * rest of the pause as one image, put together here. When the menu itself cannot be drawn
 * PAUSE_SHOW_TRIES times in a row, a plain notice that says how to resume takes its place. When
 * that many pictures in a row show nothing at all, the game goes on: a pause nobody can see looks
 * like a frozen game. */
#define PAUSE_SHOW_TRIES 5u
static int      s_pause_one_image;   /* this pause is shown without the layers */
static int      s_pause_plain;       /* ... and its picture is the plain notice */
static unsigned s_pause_failed;      /* pictures in a row that could not be shown */

static void gui_pause_show_reset(void) {
    s_pause_one_image = !sdl3vk_overlay_layers_supported();
    s_pause_plain = 0;
    s_pause_failed = 0;
}

/* Presents the pause as one image: the frozen frame with the menu layer put on it here. `again`
 * when the display was too busy for the image that is already there. Answers as
 * sdl3vk_present_overlay_layers does. */
static int gui_pause_present_one_image(int again) {
    int w = 0, h = 0, rgba = 0;
    /* A renderer that has ended, or a window that can show nothing now, is no fault of the layers. */
    if (sdl3vk_overlay_extent(&w, &h, &rgba) <= 0) return -1;
    if (!s_pause_one_image) {
        s_pause_one_image = 1;
        again = 0;
        fprintf(stderr, "SR_PAUSE: the menu's layers could not be shown; this pause shows the menu "
                        "as one image\n");
    }
    SDL_Surface *image = s_pause_plain ? s_pause_surface : s_pause_base;
    if (!s_pause_plain && !again) {
        /* The menu layer is premultiplied. The frame under it is then no longer the frame alone,
         * so the next picture starts from a new one. */
        s_pause_base_dirty = 1;
        if (!SDL_SetSurfaceBlendMode(s_pause_surface, SDL_BLENDMODE_BLEND_PREMULTIPLIED) ||
            !SDL_BlitSurface(s_pause_surface, NULL, s_pause_base, NULL))
            return -1;
    }
    return sdl3vk_present_overlay_scaled(image->pixels, image->pitch, image->w, image->h);
}

static void gui_pause_say_not_shown(void) {
    gui_toast(NK_UI_STR(RUNTIME_TOAST_PAUSE_HEAD), NK_UI_STR(RUNTIME_TOAST_PAUSE_NOT_SHOWN_TEXT));
}

/* A picture could not be drawn (`drawn` 0) or shown: 1 when the game is to go on. */
static int gui_pause_give_up(int drawn) {
    if (++s_pause_failed < PAUSE_SHOW_TRIES) return 0;
    s_pause_failed = 0;
    if (!drawn && !s_pause_plain) {
        s_pause_plain = 1;
        s_pause_one_image = 1;
        /* With the pages closed, the keys the notice names resume (gui_pause_input). */
        nk_overlay_host_close(s_pause_host);
        fprintf(stderr, "SR_PAUSE: the menu could not be drawn in %u tries; this pause shows a plain "
                        "notice\n", PAUSE_SHOW_TRIES);
        return 0;
    }
    fprintf(stderr, "SR_PAUSE: the pause could not be shown in %u tries; the game goes on\n",
            PAUSE_SHOW_TRIES);
    gui_pause_say_not_shown();
    return 1;
}
#endif /* SR_SDL3VK */

int gui_pause_presenter(void) {
#ifdef SR_SDL3VK
    return s_sdl3;
#else
    return 0;
#endif
}

#ifdef SR_SDL3VK
/* The pages load once, on the first pause: SDL3_ttf and the fonts come from the player's
 * folder. Without them the pause shows the frozen frame with a notice of why (#3403), and
 * the log says it once. */
static void gui_pause_pages_load(void) {
    if (!s_pause_host && !s_pause_host_tried) {
        char ui_root[1024];
        s_pause_host_tried = 1;
        s_pause_host_error[0] = '\0';
        s_pause_host = nk_overlay_host_create(gui_ui_root(ui_root, sizeof(ui_root)),
                                              s_pause_host_error, sizeof(s_pause_host_error));
        if (!s_pause_host)
            fprintf(stderr, "SR_PAUSE: the overlay pages are unavailable (%s); the pause shows the "
                            "frozen frame and says why\n", s_pause_host_error);
    }
}
#endif

void gui_pause_enter(void) {
#ifdef SR_SDL3VK
    if (!s_sdl3 || s_pause_open) return;
#ifndef SR_GUI_PRESENT_SELFTEST
    /* The overlay presents on the GE's queue and reads its state; no list starts while paused. */
    ge_thread_gate(GE_THREAD_WAIT_PRESENT);
#endif
    s_pause_open = 1;
    sdl3vk_set_play_paused(1);   /* the display may sleep while paused (#3750) */
    s_pause_profile.row_count = 0;
    gui_render_notice_dismiss();   /* any pause hides the render notice (#2151) */
    gui_pause_show_reset();
    s_pause_resume = 0;
    s_pause_dirty = 1;
    s_pause_base_dirty = 1;
    s_pause_base_upload = 0;
    s_pause_next_ns = 0;
    s_pause_poll_ns = 0;
    s_pause_retry = 0;
    memset(&s_pause_stats, 0, sizeof(s_pause_stats));
    sdl3vk_set_input_claim(gui_pause_input, NULL);
    s_buttons = 0;
    s_lx = 128;
    s_ly = 128;
    s_pause_have_frame = gui_pause_freeze();
    s_pause_render_scale_note = NULL;   /* an earlier pause's refusal is over */
    /* A new pause starts the viewer afresh (nk_overlay_open): nothing decoded is kept. */
    s_pause_vram.image = NULL;
    s_pause_vram.note = NULL;
    gui_pause_pages_load();
    gui_pause_open_pages(s_pause_host);
#endif
}

#ifdef SR_SDL3VK
/* A window close while paused, or a presenter that reports the window gone: a quit request.
 * The game resumes when it has an exit callback to run (or a save to finish); otherwise the
 * pause continues for one more pass, where sched.c's pause loop sees the stop and ends the
 * run without resuming the guest. */
static SrPauseFrame gui_pause_quit(void) {
    gui_quit_request();
    return gui_stop_requested() ? SR_PAUSE_FRAME_CONTINUE : SR_PAUSE_FRAME_RESUME;
}

/* The texture writer and the system can change the page without a window event. */
static int gui_pause_settings_changed(void) {
    static unsigned long long saved, changing;
    static const char *stopped;   /* gegpu_texdump_status returns a fixed string per reason */
    static bool motion, contrast;
    if (!s_pause_host) return 0;
    const bool reduce = nk_overlay_reduced_motion();
    const bool high = nk_overlay_system_choice(getenv("SR_HIGH_CONTRAST_FOCUS"),
                                                nk_platform_high_contrast());
    int changed = motion != reduce || contrast != high;
    motion = reduce;
    contrast = high;
    if (nk_overlay_host_screen(s_pause_host) == NK_OVERLAY_SCREEN_SETTINGS) {
        unsigned long long n, live;
        const char *why;
        gegpu_texdump_status(&n, &live, &why);
        changed |= n != saved || live != changing || why != stopped;
        saved = n;
        changing = live;
        stopped = why;
    }
    return changed;
}

/* When the pass after the one at `now` is due. A picture still owed, and one the pages change by
 * themselves (a held direction's next repeat, a transition), is due no sooner than the display
 * takes it; a still menu waits for its next check. An event that changes the picture makes the pass
 * due at once (gui_pause_input). */
static uint64_t gui_pause_next_due(uint64_t now, uint64_t period) {
    uint64_t due = s_pause_poll_ns;
    double at_s = 0.0;
    if (s_pause_dirty) return now + period;
    if (nk_overlay_host_next_wake(s_pause_host, (double)now / 1e9, &at_s)) {
        /* A microsecond late, so rounding never makes the pass early for its repeat. */
        const uint64_t at_ns = (uint64_t)(at_s * 1e9) + 1000u;
        if (at_ns < due) due = at_ns;
    }
    return due > now + period ? due : now + period;
}
#endif

SrPauseFrame gui_pause_frame(void) {
#ifdef SR_SDL3VK
    if (!s_sdl3 || !s_pause_open) return SR_PAUSE_FRAME_RESUME;
    uint64_t now = gui_pause_now_ns();
    uint64_t wait_ns = PAUSE_WAIT_MAX_NS;
    if (!sdl3vk_window_minimized()) {
        const uint64_t due_ns = s_pause_next_ns > now ? s_pause_next_ns - now : 0u;
        if (due_ns < wait_ns) wait_ns = due_ns;
    }
    if (wait_ns) sdl3vk_wait_events((uint32_t)((wait_ns + 999999u) / 1000000u));
    if (!sdl3vk_poll()) return gui_pause_quit();
    if (s_pause_resume) return SR_PAUSE_FRAME_RESUME;
    /* The poll above read the cutout again. Asked unless the whole picture is to be drawn anyway:
     * the one image leaves the base dirty for good, and a picture that can't be drawn yet keeps
     * its wait. */
    if (!(s_pause_dirty && s_pause_base_dirty) && gui_pause_cutout_moved()) {
        s_pause_dirty = 1;
        s_pause_base_dirty = 1;
        s_pause_next_ns = 0;
    }
    now = gui_pause_now_ns();
    if (sdl3vk_window_minimized() || now < s_pause_next_ns) return SR_PAUSE_FRAME_CONTINUE;
    s_pause_stats.loops++;
    uint64_t period = sdl3vk_display_period_ns();
    uint64_t eff_period = period ? period : PSP_SCANOUT_PERIOD_NS;
    s_pause_next_ns = now + eff_period;
    s_pause_stats.period_us = eff_period / 1000u;
    /* A held direction repeats, and a new page's second frame navigates by its layout. */
    if (nk_overlay_host_due(s_pause_host, (double)now / 1e9)) s_pause_dirty = 1;

    int w = 0, h = 0, rgba = 0;
    int extent = sdl3vk_overlay_extent(&w, &h, &rgba);
    if (extent < 0 && sdl3vk_device_lost()) {
        /* The graphics restarted under the menu (#5857): it stays open and is drawn again whole. */
        gui_renderer_lost_check();
        if (s_quit_requested) return gui_pause_quit();
        s_pause_dirty = 1;
        s_pause_base_dirty = 1;
        s_pause_stats.last_present_ns = 0;
        extent = sdl3vk_overlay_extent(&w, &h, &rgba);
    }
    /* A terminal renderer (a lost window surface that could not be replaced, #360) ends the
     * pause as a failed overlay present below does: the game meets the same terminal renderer. */
    if (extent < 0) return SR_PAUSE_FRAME_RESUME;
    if (extent == 0) return SR_PAUSE_FRAME_CONTINUE;
    /* A new swapchain (a resize, a replaced window surface) has no picture yet. */
    if (sdl3vk_swapchain_generation() != s_pause_canvas_gen) s_pause_dirty = 1;
    if (s_pause_dirty || now >= s_pause_poll_ns) {
        s_pause_dirty |= gui_pause_settings_changed();
        s_pause_poll_ns = now + PAUSE_POLL_NS;
    }
    const int again = !s_pause_dirty && s_pause_retry;
    if (again) goto present;
    if (!s_pause_dirty) {
        s_pause_next_ns = gui_pause_next_due(now, eff_period);
        s_pause_stats.last_present_ns = 0;
        return SR_PAUSE_FRAME_CONTINUE;
    }
    s_pause_stats.display_w = w;
    s_pause_stats.display_h = h;
    s_pause_dirty = 0;
    const uint64_t t_comp0 = gui_pause_now_ns();
    const int composed = s_pause_plain ? gui_pause_compose_plain(w, h, rgba)
                                       : gui_pause_compose(w, h, rgba);
    s_pause_stats.compose_ns += gui_pause_now_ns() - t_comp0;
    s_pause_stats.changed++;
    if (!composed) {
        if (!s_pause_failure_reported) {
            s_pause_failure_reported = 1;
            fprintf(stderr, "SR_PAUSE: the overlay image (%dx%d) could not be drawn: %s\n",
                    w, h, SDL_GetError());
        }
        s_pause_dirty = 1;
        if (!s_pause_resume && gui_pause_give_up(0)) return SR_PAUSE_FRAME_RESUME;
        /* A Resume chosen on the frame that failed is still carried out. */
        return s_pause_resume ? SR_PAUSE_FRAME_RESUME : SR_PAUSE_FRAME_CONTINUE;
    }
    if (s_pause_resume) return SR_PAUSE_FRAME_RESUME;
    s_pause_canvas_gen = sdl3vk_swapchain_generation();
present:
    s_pause_retry = 0;
    const void *base_px = s_pause_base_upload ? s_pause_base->pixels : NULL;
    const int base_pitch = s_pause_base_upload ? s_pause_base->pitch : 0;
    const void *menu_px = s_pause_surface->pixels;
    const int menu_pitch = s_pause_surface->pitch;
    const int pw = s_pause_surface->w;
    const int ph = s_pause_surface->h;
    s_pause_stats.canvas_w = pw;
    s_pause_stats.canvas_h = ph;
    const uint64_t t_pres0 = gui_pause_now_ns();
    int presented = -1;
    if (!s_pause_one_image)
        presented = sdl3vk_present_overlay_layers(base_px, base_pitch, menu_px, menu_pitch, pw, ph);
    if (presented < 0) presented = gui_pause_present_one_image(again);
    const uint64_t t_pres1 = gui_pause_now_ns();
    s_pause_stats.present_ns += t_pres1 - t_pres0;
    if (presented == 1) {
        s_pause_failed = 0;
        s_pause_base_upload = 0;
        s_pause_stats.presents++;
        if (s_pause_stats.last_present_ns) {
            const uint64_t dt = t_pres1 - s_pause_stats.last_present_ns;
            const unsigned bin = dt >= (uint64_t)PAUSE_STATS_BINS * 500000ull
                                     ? PAUSE_STATS_BINS
                                     : (unsigned)(dt / 500000ull);
            s_pause_stats.interval_count++;
            s_pause_stats.interval_ns += dt;
            if (dt > s_pause_stats.max_ns) s_pause_stats.max_ns = dt;
            if (dt > eff_period + 1000000ull) s_pause_stats.late++;
            s_pause_stats.hist[bin]++;
        }
        s_pause_stats.last_present_ns = t_pres1;
        s_pause_next_ns = gui_pause_next_due(now, eff_period);
        if (s_pause_next_ns > now + eff_period) s_pause_stats.last_present_ns = 0;   /* a rest */
    }
    if (presented == 0) return gui_pause_quit();
    if (presented == SDL3VK_OVERLAY_BUSY) {
        s_pause_retry = 1;
    } else if (presented == 2) {
        s_pause_dirty = 1;
        s_pause_base_dirty = 1;
        s_pause_next_ns = 0;
    } else if (presented < 0) {
        /* A renderer that can no longer present cannot show the overlay; the game goes on
         * and meets the same terminal renderer it would have met without a pause. */
        if (gui_renderer_ended()) return SR_PAUSE_FRAME_RESUME;
        s_pause_dirty = 1;
        /* A window that can show nothing now (in the background, no pixels) is waited for. */
        if (sdl3vk_overlay_extent(&w, &h, &rgba) > 0 && gui_pause_give_up(1))
            return SR_PAUSE_FRAME_RESUME;
    }
    return SR_PAUSE_FRAME_CONTINUE;
#else
    return SR_PAUSE_FRAME_RESUME;
#endif
}

void gui_pause_leave(void) {
#ifdef SR_SDL3VK
    if (!s_sdl3 || !s_pause_open) return;
    /* The scheduler drained the last events before releasing either hold. */
    sdl3vk_set_input_claim(NULL, NULL);
    sdl3vk_overlay_release();
    nk_overlay_host_close(s_pause_host);
    gui_pause_stats_log();   /* reads the canvas */
    gui_pause_free_canvas();
    memset(&s_pause_stats, 0, sizeof(s_pause_stats));
    s_pause_base_upload = 0;
    s_pause_open = 0;
    sdl3vk_set_play_paused(0);
    s_pause_resume = 0;
    s_buttons = sdl3vk_buttons();
    sdl3vk_analog(&s_lx, &s_ly);
#endif
}

#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

#ifndef SR_GUI_PRESENT_SELFTEST
#ifdef SR_SDL3VK
static void gui_running_menu_release(void);
#endif
#if defined(SR_SDL3VK) || defined(_WIN32)
/* Releases the presenter in reverse of gui_init: the pause canvas, the GPU GE (its objects live
 * on the presenter's device), the SDL3/Vulkan presenter, then the GDI window and the frame copy.
 * Each step clears what it released, so a second call does nothing. */
static void gui_release_presenter(void) {
#ifdef SR_SDL3VK
    if (s_sdl3) {
        gui_running_menu_release();
        if (s_pause_open) {
            sdl3vk_set_input_claim(NULL, NULL);
            gui_pause_stats_log();
        }
        memset(&s_pause_stats, 0, sizeof(s_pause_stats));
        s_pause_base_upload = 0;
        s_pause_open = 0;
        gui_pause_free_canvas();
        /* The pages' fonts, layout core and prompt images go before SDL does; a later
         * gui_init loads them again on its first pause. */
        nk_overlay_host_destroy(s_pause_host);
        s_pause_host = NULL;
        s_pause_host_tried = 0;
        s_pause_vram.image = NULL;
        free(s_pause_vram_px);
        s_pause_vram_px = NULL;
#ifndef SR_GUI_PRESENT_SELFTEST
        gui_upscale_release();
        gui_wide_release();
        gui_ace_smooth_release();
        gui_ace_ui_release();
#endif
        gegpu_shutdown();
        s_gpu_ge_up = 0;
        sdl3vk_shutdown();
        s_sdl3 = 0;
    }
#endif
#ifdef _WIN32
    gdi_notice_band_release(&s_gdi_band);
    gdi_dialog_panel_release(&s_gdi_dialog);
    if (s_hwnd) DestroyWindow(s_hwnd);
    s_hwnd = NULL;
#endif
    free(s_px);
    s_px = NULL;
    s_shown_fb.valid = 0;
    s_on = 0;
}
#endif
#endif /* !SR_GUI_PRESENT_SELFTEST */

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
/* ---- the menu over a running game (#5853) ----------------------------------------------------
 * In a room of Online play or Local play the others would wait for a game that stops, so the
 * scheduler opens the menu this way instead of pausing (SrPauseHost.game_goes_on). Guest time, sound
 * and the network never notice it. The pages are the pause's own, with the model saying that the
 * game runs. They are laid out here, after the scheduler's window pump, so a present does no more
 * than record the finished draw list (gui_running_menu_draw), over the game's moving picture. A game
 * presents only what changes: over a still picture the last one is presented again when the menu
 * changed, and once more after it closed. Between two rooms of a session it
 * stays: the others wait for this game in the next one. Once no room can follow, the player is alone and
 * the menu covers the game: it becomes the pause that the same key opens then. */
#define RUNNING_MENU_REFRESH_NS 250000000ull   /* what changes with no event: a save that ended, counters */
#define RUNNING_MENU_STILL_NS    40000000ull   /* no present of the game's for this long: a still picture */

static struct {
    const NkUiDrawList *list;   /* the pages as last laid out; NULL before the first and once closed */
    float density;
    int   owed;                 /* the window does not show `list` (or the closed menu) yet */
    int   drawn;                /* the present in progress recorded it */
    int   unseen;               /* a picture was shown without the open menu: it cannot be drawn */
    int   repeating;            /* the present in progress shows the last picture again */
    uint64_t refresh_ns;
    uint64_t game_present_ns;   /* the last present that was the game's own */
} s_running;

#ifdef SR_GUI_PRESENT_SELFTEST
/* The selftest drives the functions below; it has its own clock and stands in for the pages, the
 * claim, the drawing and the present (running_test_*, at the end of this file). */
static int s_running_menu;
static int s_pause_resume, s_pause_dirty;
static int  gui_running_menu_make(void);
static void gui_running_pages_open(SrPauseSource source);
static void gui_running_pages_close(void);
static int  gui_running_pages_due(uint64_t now);
static const NkUiDrawList *gui_running_pages_build(float *density);
static SrPauseSource gui_running_pages_source(void);
static int  gui_running_window_hidden(void);
static void gui_running_claim(int on);
static int  gui_running_record(const Sdl3VkUiPass *p);
static void gui_running_present_last(void);
#else
static AceUi *s_running_ui;            /* draws the pages: an AceUi records one list per present */
static int    s_running_menu_refused;  /* it cannot be made in this run */

/* The pages, the in-game UI's pass and the menu's own drawing, made once. */
static int gui_running_menu_make(void) {
    char error[256] = "";
    Sdl3VkInfo vi;
    if (s_running_ui) return 1;
    if (s_running_menu_refused) return 0;
    gui_pause_pages_load();
    memset(&vi, 0, sizeof(vi));
    if (!s_pause_host) {
        snprintf(error, sizeof(error), "%s", s_pause_host_error);
    } else if (sdl3vk_get_vk(&vi) && (s_ui_ready || gui_ui_create(error, sizeof(error)))) {
        AceUiInit init;
        memset(&init, 0, sizeof(init));
        init.get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vi.get_instance_proc_addr;
        init.instance = (VkInstance)vi.instance;
        init.physical_device = (VkPhysicalDevice)vi.physical;
        init.device = (VkDevice)vi.device;
        init.queue = (VkQueue)vi.queue;
        init.queue_family = vi.queue_family;
        init.frames_in_flight = SDL3VK_PRESENT_FRAMES;
        init.text = nk_overlay_host_text(s_pause_host);
        s_running_ui = ace_ui_create(&init, error, sizeof(error));
    }
    if (s_running_ui) return 1;
    s_running_menu_refused = 1;
    fprintf(stderr, "SR_PAUSE: the menu cannot be shown over a running game (%s); in a room Esc, F1 "
                    "and Guide only say so\n", error[0] ? error : "no Vulkan device");
    return 0;
}

static void gui_running_pages_open(SrPauseSource source) {
    s_pause_vram.image = NULL;
    s_pause_vram.note = NULL;
    nk_overlay_host_open(s_pause_host, source == SR_PAUSE_SRC_PAD_LOST ? NK_OVERLAY_OPEN_PAD_LOST
                                                                       : NK_OVERLAY_OPEN_USER,
                         sdl3vk_pad_in_use());
    if (sdl3vk_last_input_touch()) nk_overlay_host_opened_by_touch(s_pause_host);
}

static void gui_running_pages_close(void) { nk_overlay_host_close(s_pause_host); }

static int gui_running_pages_due(uint64_t now) {
    return nk_overlay_host_due(s_pause_host, (double)now / 1e9);
}

/* A choice can reach SDL's window calls, which Android takes on the thread's own stack only. */
static void gui_running_act_on_this_stack(void *action) { gui_pause_act(*(const NkOverlayAction *)action); }

static const NkUiDrawList *gui_running_pages_build(float *density) {
    int w = 0, h = 0;
    float display_scale = 1.0f, pixels_per_point = 1.0f;
    NkOverlayModel model;
    NkOverlayAction action;
    if (!sdl3vk_window_pixel_size(&w, &h)) return NULL;
    (void)sdl3vk_window_scales(&display_scale, &pixels_per_point);
    model = gui_pause_model();
    const NkUiDrawList *list = nk_overlay_host_build(s_pause_host, w, h, display_scale,
                                                     pixels_per_point, &model, &action, density);
    /* As in a pause, the choice is carried out whether or not the frame could be laid out. */
    sr_coro_call_on_thread_stack(gui_running_act_on_this_stack, &action);
    return list;
}

/* What a pause that takes the menu's place opens on: the controller's dialog while it is up. */
static SrPauseSource gui_running_pages_source(void) {
    return nk_overlay_host_screen(s_pause_host) == NK_OVERLAY_SCREEN_PAD_LOST ? SR_PAUSE_SRC_PAD_LOST
                                                                              : SR_PAUSE_SRC_USER;
}

static int gui_running_window_hidden(void) { return sdl3vk_window_minimized(); }

static void gui_running_claim(int on) {
    if (!on) {
        /* What was pressed in the menu goes to the menu, up to the moment it closes. */
        gui_pump();
        sdl3vk_set_input_claim(NULL, NULL);
        return;
    }
    sdl3vk_set_input_claim(gui_pause_input, NULL);
    sdl3vk_claim_over_running_game();
}

static int gui_running_record(const Sdl3VkUiPass *p) {
    AceUiTarget t;
    memset(&t, 0, sizeof(t));
    t.cmd = (VkCommandBuffer)p->cmd;
    t.frame_slot = p->frame_slot;
    t.format = (VkFormat)p->format;
    t.extent.width = p->width;
    t.extent.height = p->height;
    t.images = (const VkImage *)p->images;
    t.image_count = p->image_count;
    t.image_index = p->image_index;
    t.swapchain_gen = p->swapchain_gen;
    return ace_ui_record_list(s_running_ui, &t, s_running.list, s_running.density);
}

/* The path a VBLANK takes when the shown buffer's pixels changed without a flip (hle_display.c). */
static void gui_running_present_last(void) {
    if (s_shown_fb.valid && !sr_capture_is_armed())
        (void)gui_present(s_shown_fb.addr, s_shown_fb.fmt, s_shown_fb.stride);
}
#endif

#ifdef SR_GUI_PRESENT_SELFTEST
static int gui_running_menu_is_open(void) { return s_running_menu; }
#endif

/* The menu cannot be made in this run: each try says so in the window, as a pause that could not be
 * shown does, but never twice at once. */
static void gui_running_menu_say_unavailable(void) {
    gui_toast_lock();
    const unsigned waiting = s_gui_toast_count;
    gui_toast_unlock();
    if (!waiting && !(s_host_toast_text[0] && s_host_toast_is_runtime)) gui_pause_say_not_shown();
}

int gui_running_menu_open(SrPauseSource source) {
    if (!s_sdl3) return 0;
    if (s_running_menu) return 1;
    if (!gui_running_menu_make()) {
        gui_running_menu_say_unavailable();
        return 0;
    }
    s_running_menu = 1;
    s_rooms_deadline_ns = UINT64_MAX;   /* the game is in a room */
    gui_render_notice_dismiss();   /* as a pause does (#2151) */
    s_pause_render_scale_note = NULL;
    s_pause_resume = 0;
    s_pause_dirty = 1;
    s_running.list = NULL;
    s_running.owed = 0;
    s_running.unseen = 0;
    s_running.refresh_ns = 0;
    s_running.game_present_ns = gui_running_now_ns();
    gui_running_claim(1);
    s_buttons = 0;
    s_lx = 128;
    s_ly = 128;
    gui_running_pages_open(source);
    return 1;
}

static void gui_running_menu_close(void) {
    gui_running_claim(0);
    gui_running_pages_close();
    s_running_menu = 0;
    s_pause_resume = 0;
    s_running.list = NULL;
    s_running.owed = 1;   /* a still picture shows the menu until something is presented */
    s_buttons = sdl3vk_buttons();
    sdl3vk_analog(&s_lx, &s_ly);
    fprintf(stderr, "SR_PAUSE: the menu over the running game closed\n");
    fflush(stderr);
}

/* No room can follow (#5853). A message or the keyboard of the game's can be open behind the menu; then
 * the request is refused, as alone, and the player answers that. */
static void gui_running_menu_rooms_over(void) {
    const SrPauseSource source = gui_running_pages_source();
    fprintf(stderr, "SR_PAUSE: online play ended while the menu was open\n");
    gui_running_menu_close();
    (void)sched_pause_request(source);
}

void gui_running_menu_frame(void) {
    const uint64_t now = gui_running_now_ns();
    const int over = gui_rooms_over(now);   /* focus loss may pause even with the menu closed */
    if (!s_running_menu && !s_running.owed) return;
    if (!s_sdl3 || s_quit_requested || sdl3vk_renderer_terminal()) {
        if (s_running_menu) gui_running_menu_close();
        s_running.owed = 0;   /* nothing is presented any more */
        return;
    }
    if (s_running_menu && !s_pause_resume && over) gui_running_menu_rooms_over();
    if (s_running_menu) {
        if (!s_pause_resume && !gui_running_window_hidden() &&
            (s_pause_dirty || now >= s_running.refresh_ns || gui_running_pages_due(now))) {
            s_pause_dirty = 0;
            const NkUiDrawList *list = gui_running_pages_build(&s_running.density);
            s_running.list = list;   /* a new frame ends the last list's life, laid out or not */
            s_running.owed = 1;
            s_running.refresh_ns = now + RUNNING_MENU_REFRESH_NS;
        }
        /* A menu nobody sees must not keep the input. */
        if (s_running.unseen)
            fprintf(stderr, "SR_PAUSE: the menu could not be drawn over the running game\n");
        if (s_pause_resume || s_running.unseen) gui_running_menu_close();
    }
    if (s_running.owed && !gui_running_window_hidden() &&
        now - s_running.game_present_ns >= RUNNING_MENU_STILL_NS) {
        s_running.repeating = 1;
        gui_running_present_last();
        s_running.repeating = 0;
    }
}

static void gui_running_menu_draw(const Sdl3VkUiPass *p) {
    s_running.drawn = s_running.list && gui_running_record(p);
}

/* The present that carried the pass ended. */
static void gui_running_menu_presented(int presented) {
    if (presented) {
        if (!s_running.repeating) s_running.game_present_ns = gui_running_now_ns();
        if (s_running.drawn || !s_running_menu) s_running.owed = 0;
        s_running.unseen = s_running.list && !s_running.drawn;
    }
    s_running.drawn = 0;
}

#ifndef SR_GUI_PRESENT_SELFTEST
static void gui_running_menu_release(void) {
    if (s_running_menu) sdl3vk_set_input_claim(NULL, NULL);
    s_running_menu = 0;
    memset(&s_running, 0, sizeof(s_running));
    s_rooms_deadline_ns = 0;
    ace_ui_destroy(s_running_ui);   /* before the pages, whose fonts it draws with */
    s_running_ui = NULL;
    s_running_menu_refused = 0;
}
#endif
#elif !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
int gui_running_menu_open(SrPauseSource source) { (void)source; return 0; }
void gui_running_menu_frame(void) {}
#endif

int gui_pause_busy_reason(void) {
    if (sr_osk_overlay_active()) return SR_PAUSE_REFUSED_KEYBOARD;
    if (sr_dialog_ui_active()) return SR_PAUSE_REFUSED_DIALOG;   /* Esc answers the dialog instead */
#ifdef SR_SDL3VK
    if (s_sdl3 && gui_renderer_ended()) return SR_PAUSE_REFUSED_STOPPING;
#endif
    return 0;
}

/* The run's own account of itself, by the rules every presenter shares (dialog_ui.h). */
static int gui_window_hidden_env(void) { return dialog_ui_window_hidden_env(); }
static int gui_dialog_automation(void) { return dialog_ui_automation_env(); }

#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
/* A renderer that has turned terminal (sdl3vk_renderer_terminal: the graphics device was lost and
 * could not be made again, or presenting could not be recovered) never shows another frame, so the
 * game would go on running behind a frozen picture (#3741). The first present that finds it so makes
 * it a named stop: one RENDERER_LOST line, the stop event the player names the run's end by
 * (player_read_semantic_stop; written with no t_ns, the shape that reader accepts), and then the
 * orderly quit that closing the window makes (gui_quit_request), so the guest's exit callback is
 * still notified and the driver returns. The window closes, and the launcher shows the stop as
 * its "Graphics device lost" card (player_app_set_game_stop_error). The runtime opens no box for
 * it: its one message box asks a game's dialog (gui_dialog_box_show), never a stop, and every
 * other box opens through the player's host seam (player_host.c, #3533). */
#define GUI_RENDERER_LOST_BOUNDARY "graphics-device-lost"
/* The same stop when the cause is the display (#4545): the window's surface offers no swapchain
 * the presenter can draw the game, its pause menu and its HUD into (sdl3vk_display_unsupported),
 * at the start (gui_init) or after the window moved to such a display or the display changed.
 * The launcher shows it as its "Display not supported" card. */
#define GUI_DISPLAY_UNSUPPORTED_BOUNDARY "display-unsupported"
static int s_renderer_lost_stopped;

/* The player-facing line for a display the presenter cannot draw into (sdl3vk printed the
 * technical one, naming every pair the surface offers and the usages it allows), then the stop
 * event. `at_start`: no window opened and the game is not started; otherwise the running game
 * stops. `unsettled`: the display's list of picture modes grew on every read, so none could be
 * chosen (sdl3vk_display_unsettled), rather than none being usable. */
static void gui_display_unsupported_line(int at_start, int unsettled) {
    fprintf(stderr, "DISPLAY_UNSUPPORTED: %s: %s; if HDR is on, turn it off for this display or "
                    "move the game window to another display, then start the game again; %s\n",
            GUI_DISPLAY_UNSUPPORTED_BOUNDARY,
            unsettled ? "the display's list of picture modes kept changing while it was read, so "
                        "no picture mode the game window can show the game, its pause menu and "
                        "its HUD in could be chosen"
                      : at_start ? "the display offers no picture mode the game window can show "
                                   "the game, its pause menu and its HUD in"
                                 : "the display now offers no picture mode the game window can "
                                   "show the game, its pause menu and its HUD in",
            at_start ? "the game is not started" : "the run stops");
    fflush(stderr);
    gui_stop_event("BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s",
                   GUI_DISPLAY_UNSUPPORTED_BOUNDARY);
}

/* ---- the graphics restarted under a running game (#5857) ----
 * The device was lost: a driver update, a driver that crashed, a graphics card gone. Everything
 * drawn with it is made again, and the game goes on. */
#ifdef SR_GUI_PRESENT_SELFTEST
static int gui_graphics_make_again(void);   /* with the other stubs, below */
#else
/* Every user of the presenter's device gives its objects back, in reverse of gui_init: the
 * upscalers, smooth motion, the in-game UI, the GE. What is the host's (the settings, the fonts, an
 * open dialog, the toast) stays. */
static void gui_graphics_release(void) {
    gui_upscale_release();
    if (s_ace_smooth) {
        /* The frames smooth motion held are gone: none is owed to the next VBLANK. */
        ace_smooth_held_missed(0);
        ace_smooth_untake();
        s_ace_held_keyboard = s_ace_recorded_keyboard = NULL;
    }
    gui_ace_smooth_release();
    /* What draws the menu over a running game stays after the menu closes (gui_running_menu_make). */
    ace_ui_destroy(s_running_ui);
    s_running_ui = NULL;
    s_running_menu_refused = 0;
    ace_ui_destroy(s_ace_ui);
    s_ace_ui = NULL;
    s_ui_dialog_asked = 0;
    memset(&s_ui_dialog, 0, sizeof s_ui_dialog);
    s_ui_cheats_marker_drawn = 0;
    s_memory_notice.drawn = 0;
    gegpu_shutdown();
}

/* The same on the new device. The GE and the in-game UI (dialogs, notices, the cheats marker) must
 * come back when the run had them; smooth motion and the upscalers say so and stay off when the
 * new device cannot run them, as at a start. */
static int gui_graphics_make(void) {
    char error[256] = "";
    if (s_ui_ready && !gui_ui_renderer_make(error, sizeof error)) {
        fprintf(stderr, "GRAPHICS_RESTART: the in-game UI could not be made again (%s)\n",
                error[0] ? error : "unknown");
        return 0;
    }
    /* An open menu is drawn again at once. One that cannot be closes after the next picture, which
     * went out without it (gui_running_menu_presented). */
    if (s_running_menu) (void)gui_running_menu_make();
    gui_ace_smooth_init();
    gui_upscale_init();
    if (s_gpu_ge_up && !gegpu_init()) {
        fprintf(stderr, "GRAPHICS_RESTART: the GE's renderer could not be made again\n");
        return 0;
    }
    /* As gui_init: captions need the picture on both paths, the upscaler only on the Vulkan GE's. */
    sr_movie_set_tracking(ace_captions_on() || (s_gpu_ge_up && s_movie_mode != MOVIE_UPSCALE_OFF));
    return 1;
}

static void gui_graphics_keep_alive(void) {
    if (sr_sched_pause_keep_alive) sr_sched_pause_keep_alive();
}

static int gui_graphics_make_again(void) {
    static const Sdl3VkDeviceUsers users = {
        gui_graphics_release, gui_graphics_make, gui_graphics_keep_alive
    };
    return sdl3vk_device_restart(&users);
}
#endif

/* The game stands still meanwhile, as when the window system holds the window (#4335): the interval
 * is taken out of the guest's time and the sound is stopped. The loss is in the log, in the boot
 * events and in the flight record before the first try, whatever comes of it. */
static void gui_graphics_restart(void) {
    const unsigned losses = sdl3vk_device_losses();
    sr_gui_boot_event("BOOT_EVENT phase=graphics_lost losses=%u", losses);
    SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_GRAPHICS_LOST, losses,
                           SR_FLIGHT_GRAPHICS_LOST, 0u, 0u);
    sched_host_pump_enter();
    sched_host_pump_held();
    const int back = gui_graphics_make_again();
    sched_host_pump_leave();
    if (back == 0) gui_quit_request();   /* the window was closed */
    if (back == 1) {
        sr_gui_boot_event("BOOT_EVENT phase=graphics_restarted losses=%u", losses);
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_GRAPHICS_LOST, losses,
                               SR_FLIGHT_GRAPHICS_RESTARTED, 0u, 0u);
        gui_toast(NK_UI_STR(RUNTIME_TOAST_GRAPHICS_RESTARTED),
                  NK_UI_STR(RUNTIME_TOAST_GRAPHICS_RESTARTED_TEXT));
    } else if (back < 0) {
        SR_FLIGHT_RECORD_CLASS(SR_FLIGHT_CLASS_PRESENT, SR_FLIGHT_KIND_GRAPHICS_LOST, losses,
                               SR_FLIGHT_GRAPHICS_GIVEN_UP, 0u, 0u);
        if (sr_dialog_ui_active()) {
            s_dialog_ui_unavailable = 1;
            sr_dialog_ui_abandon("the graphics could not be restarted");
        }
    }
}

static void gui_renderer_lost_check(void) {
    if (s_renderer_lost_stopped || !s_sdl3) return;
    if (sdl3vk_device_lost() && !s_quit_requested) gui_graphics_restart();
    if (!gui_renderer_ended()) return;
    s_renderer_lost_stopped = 1;
    if (sdl3vk_display_unsupported() || sdl3vk_display_unsettled()) {
        gui_display_unsupported_line(0, sdl3vk_display_unsettled());
    } else {
        fprintf(stderr, "RENDERER_LOST: %s: the renderer is terminal and can show no more "
                        "frames; the run stops\n", GUI_RENDERER_LOST_BOUNDARY);
        fflush(stderr);
        gui_stop_event("BOOT_EVENT phase=stop reason=semantic-boundary boundary=%s",
                       GUI_RENDERER_LOST_BOUNDARY);
    }
    gui_quit_request();
}
#endif

#ifndef SR_GUI_DIALOG_RENDER_SELFTEST
/* What gui_dialog_host asks of the presenter: whether the SDL3/Vulkan window is up, and the
 * in-game UI the dialogs are drawn by (made on the first dialog unless the run made it at
 * start). The present selftest supplies its own, so the decision below is the code it runs. */
/* The GDI window draws the dialogs itself (gdi_dialog_compose, #5899) and has nothing to make. */
static int gui_dialog_gdi_on(void) {
#ifdef _WIN32
    return s_on && !s_offscreen && s_hwnd != NULL;
#else
    return 0;
#endif
}
#if defined(SR_GUI_PRESENT_SELFTEST)
static int s_stub_dialog_presenter, s_stub_dialog_interactive, s_stub_dialog_ui_ok;
static unsigned s_stub_dialog_ui_makes;
static int gui_dialog_presenter_on(void) { return s_stub_dialog_presenter || gui_dialog_gdi_on(); }
int gui_interactive(void) { return s_stub_dialog_interactive; }
static int gui_dialog_ui_make(char *error, size_t error_size) {
    if (gui_dialog_gdi_on()) return 1;
    s_stub_dialog_ui_makes++;
    if (!s_stub_dialog_ui_ok) snprintf(error, error_size, "selftest");
    return s_stub_dialog_ui_ok;
}
#elif defined(SR_SDL3VK)
static int gui_dialog_presenter_on(void) {
    if (s_sdl3) gui_renderer_lost_check();
    return gui_dialog_gdi_on() || (s_sdl3 && s_on && !s_quit_requested &&
                                   !sdl3vk_device_lost() && !gui_renderer_ended());
}
static int gui_dialog_ui_make(char *error, size_t error_size) {
    return gui_dialog_gdi_on() || s_ui_ready || gui_ui_create(error, error_size);
}
#else   /* no Vulkan window in this build: the GDI window, or the offscreen sink, which draws none */
static int gui_dialog_presenter_on(void) { return gui_dialog_gdi_on(); }
static int gui_dialog_ui_make(char *error, size_t error_size) {
    (void)error;
    (void)error_size;
    return gui_dialog_gdi_on();
}
#endif

/* ---- the dialogs in a system message box (#5899) ----------------------------------------------
 * A Vulkan window whose in-game UI cannot be made (SDL3_ttf, the UI fonts, the Vulkan pass) or
 * whose UI pass failed to draw a dialog can still show a system message box. With a person at it the dialogs are asked there, so none is answered unseen: the same
 * session (dialog_ui.c) opens the dialog, and the box stands in for the picture and the keys.
 *
 * gui_dialog_box_show is the runtime's one way to a message box (tools/test_platform_seam.py).
 * It refuses in every run that nobody watches (dialog_ui_box_allowed): a hidden window, a headless
 * or offscreen presenter, a scripted, recorded or replayed run. Those keep the answer they had.
 *
 * The box holds this thread until it is answered. It is opened as a held event pump
 * (sched_host_pump_held), like a window the system holds while it is dragged: guest time, the
 * display counts, waits and timers stand still for it, the audio device is stopped and started
 * again, and it counts as a pause. The window keeps its last picture under the box. Not asked
 * of a renderer that has stopped: that run ends at its next boundary whatever the answer. */
enum {
    GUI_DIALOG_BOX_REFUSED = -2,     /* nobody watches this run: no box was opened */
    GUI_DIALOG_BOX_FAILED = -1,      /* the system opened none */
    GUI_DIALOG_BOX_CLOSED = 0,       /* closed without a button */
    GUI_DIALOG_BOX_FIRST = 1,        /* Yes, or OK */
    GUI_DIALOG_BOX_SECOND = 2        /* No */
};

static int gui_dialog_box_allowed(void) {
    return dialog_ui_box_allowed(getenv("SR_DIALOG_UI"), gui_interactive(), gui_window_hidden_env(),
                                 dialog_ui_unwatched_env());
}

typedef struct {
    const char *title, *text;
    int yesno, cursor, answer;
} GuiDialogBox;

#if defined(SR_GUI_PRESENT_SELFTEST)
/* The selftest's system: what it was asked to show, and the button it answers with. */
static int s_stub_dialog_box_window;
static int s_stub_dialog_box_answer = GUI_DIALOG_BOX_FAILED;
static unsigned s_stub_dialog_box_opens;
static char s_stub_dialog_box_title[256], s_stub_dialog_box_text[1024];
static int s_stub_dialog_box_yesno, s_stub_dialog_box_cursor;
static uintptr_t s_stub_thread_low, s_stub_thread_top;
static int s_stub_dialog_on_thread;
static int gui_dialog_box_window(void) { return s_stub_dialog_box_window; }
static void gui_dialog_box_open(void *arg) {
    GuiDialogBox *call = arg;
    int marker;
    s_stub_dialog_on_thread = (uintptr_t)&marker >= s_stub_thread_low && (uintptr_t)&marker < s_stub_thread_top;
    s_stub_dialog_box_opens++;
    gui_dialog_box_step();   /* A nested pump while the box is up must not open another. */
    snprintf(s_stub_dialog_box_title, sizeof(s_stub_dialog_box_title), "%s", call->title);
    snprintf(s_stub_dialog_box_text, sizeof(s_stub_dialog_box_text), "%s", call->text);
    s_stub_dialog_box_yesno = call->yesno;
    s_stub_dialog_box_cursor = call->cursor;
    call->answer = s_stub_dialog_box_answer;
}
#elif defined(SR_SDL3VK)
/* A box belongs to the SDL window; the GDI window draws its dialogs itself. A renderer that has
 * stopped ends the run at its next boundary, so nothing is asked there any more. */
static int gui_dialog_box_window(void) { return s_sdl3 && s_on && !sdl3vk_renderer_terminal(); }

/* Yes beside No, or OK alone. Enter takes the button the game's cursor starts on; Esc and
 * closing the box are No for a question. */
static void gui_dialog_box_open(void *arg) {
    GuiDialogBox *call = arg;
    SDL_MessageBoxButtonData buttons[2];
    SDL_MessageBoxData box;
    int count = 0, pressed = -1;
    memset(buttons, 0, sizeof(buttons));
    memset(&box, 0, sizeof(box));
    if (call->yesno) {
        buttons[0].buttonID = GUI_DIALOG_BOX_FIRST;
        buttons[0].text = NK_UI_STR(RUNTIME_DIALOG_YES);
        buttons[0].flags = call->cursor == 0 ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0;
        buttons[1].buttonID = GUI_DIALOG_BOX_SECOND;
        buttons[1].text = NK_UI_STR(RUNTIME_DIALOG_NO);
        buttons[1].flags = SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT |
                           (call->cursor == 1 ? SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT : 0);
    } else {
        buttons[0].buttonID = GUI_DIALOG_BOX_FIRST;
        buttons[0].text = NK_UI_STR(RUNTIME_DIALOG_OK);
        buttons[0].flags = SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
    }
    SDL_Window **windows = SDL_GetWindows(&count);
    box.flags = SDL_MESSAGEBOX_INFORMATION | SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT;
    box.window = windows && count > 0 ? windows[0] : NULL;
    box.title = call->title;
    box.message = call->text;
    box.numbuttons = call->yesno ? 2 : 1;
    box.buttons = buttons;
    sched_host_pump_enter();
    sched_host_pump_held();
    const bool opened = SDL_ShowMessageBox(&box, &pressed);
    sched_host_pump_leave();
    SDL_free(windows);
    if (!opened) {
        fprintf(stderr, "DIALOG_UI: the system message box could not be opened: %s\n", SDL_GetError());
        return;
    }
    call->answer = pressed == GUI_DIALOG_BOX_FIRST || pressed == GUI_DIALOG_BOX_SECOND
                 ? pressed : GUI_DIALOG_BOX_CLOSED;
}
#else   /* no SDL window in this build */
static int gui_dialog_box_window(void) { return 0; }
static void gui_dialog_box_open(void *arg) {
    (void)arg;
}
#endif

/* The seam: a box for a person, a refusal for every run that nobody watches. */
static int gui_dialog_box_show(const char *title, const char *text, int yesno, int cursor) {
    if (!gui_dialog_box_allowed()) return GUI_DIALOG_BOX_REFUSED;
    /* SDL opens the box through Java on Android. The call returns before the text goes away. */
    GuiDialogBox call = { title, text, yesno, cursor, GUI_DIALOG_BOX_FAILED };
    sr_coro_call_on_thread_stack(gui_dialog_box_open, &call);
    return call.answer;
}

/* From here on the dialogs are asked in a message box, because of `why`: 1, or 0 where no box
 * may or can be opened, and the caller keeps the answer it had. Said once. */
static int gui_dialog_box_begin(const char *why) {
    if (s_dialog_box) return 1;
    if (!gui_dialog_box_window() || !gui_dialog_box_allowed()) return 0;
    s_dialog_box = 1;
    fprintf(stderr, "DIALOG_UI: %s; dialogs are asked in a system message box\n", why);
    return 1;
}

/* A dialog's UTF-16 words as UTF-8, a lone surrogate as U+FFFD. */
static void gui_dialog_box_words(const uint16_t *units, int count, char *out, size_t cap) {
    size_t used = 0;
    for (int i = 0; i < count && units[i] && used + 5u < cap; i++) {
        uint32_t cp = units[i];
        if (cp >= 0xD800u && cp <= 0xDBFFu && i + 1 < count && units[i + 1] >= 0xDC00u &&
            units[i + 1] <= 0xDFFFu) {
            cp = 0x10000u + ((cp - 0xD800u) << 10) + (units[i + 1] - 0xDC00u);
            i++;
        } else if (cp >= 0xD800u && cp <= 0xDFFFu) {
            cp = 0xFFFDu;
        }
        if (cp < 0x80u) {
            out[used++] = (char)cp;
        } else if (cp < 0x800u) {
            out[used++] = (char)(0xC0u | (cp >> 6));
            out[used++] = (char)(0x80u | (cp & 0x3Fu));
        } else if (cp < 0x10000u) {
            out[used++] = (char)(0xE0u | (cp >> 12));
            out[used++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[used++] = (char)(0x80u | (cp & 0x3Fu));
        } else {
            out[used++] = (char)(0xF0u | (cp >> 18));
            out[used++] = (char)(0x80u | ((cp >> 12) & 0x3Fu));
            out[used++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
            out[used++] = (char)(0x80u | (cp & 0x3Fu));
        }
    }
    out[used] = '\0';
}

/* Ask the open dialog in a message box and give the session the answer, once per question;
 * called where the window's events are pumped. A message or a question shows the game's words
 * with OK, or Yes and No with Enter on the game's default button; closing the box is No, also
 * where the game takes no Circle. A save list cannot show its rows in a box, so it asks about
 * the save its cursor is on, under the list's heading: Yes takes that save (an overwrite or a
 * delete is then asked about as usual), No cancels the list. A box that cannot be opened gives
 * the dialogs up: the answer the window had before there was a box. */
static void gui_dialog_box_step(void) {
    static int open;
    if (!s_dialog_box || open || !sr_dialog_ui_active()) return;
    if (!gui_dialog_box_window()) {
        s_dialog_box = 0;
        s_dialog_ui_unavailable = 1;
        sr_dialog_ui_abandon("the window can show no message box any more");
        return;
    }
    const SaveListOverlay *list = sr_savelist_overlay_active() ? sr_savelist_overlay_view() : NULL;
    const MsgDialogOverlay *q = sr_msgdialog_overlay_active() ? sr_msgdialog_overlay_view()
                              : list && list->status == SAVELIST_OVERLAY_CONFIRM ? &list->confirm : NULL;
    static const char *const heads[] = { NK_UI_STR(RUNTIME_SAVES_LOAD), NK_UI_STR(RUNTIME_SAVES_SAVE),
                                         NK_UI_STR(RUNTIME_SAVES_DELETE) };
    char text[MSGDIALOG_TEXT_MAX * 3 + 4];
    const char *title = SR_APP_TITLE;
    const SaveListEntry *save = list ? &list->rows[list->cursor] : NULL;
    const char *save_words = save ? savelist_entry_words(save, NK_UI_STR(RUNTIME_SAVES_EMPTY),
                                                         NK_UI_STR(RUNTIME_SAVES_SAVE)) : "";
    int yesno = 1, cursor = 1;
    if (q) {
        if (q->error_mode) snprintf(text, sizeof(text), NK_UI_STR(RUNTIME_DIALOG_ERROR), (unsigned)q->error_code);
        else gui_dialog_box_words(q->text, q->len, text, sizeof(text));
        if (list) title = save_words;        /* the save the list's question is about */
        yesno = q->yesno;
        cursor = q->cursor;
    } else if (list) {
        title = heads[list->mode <= SAVELIST_MODE_DELETE ? list->mode : SAVELIST_MODE_LOAD];
        snprintf(text, sizeof(text), "%s%s%s", save_words, save->when[0] ? "\n" : "", save->when);
    } else {
        return;
    }
    open = 1;
    const int answer = gui_dialog_box_show(title, text, yesno, cursor);
    open = 0;
    if (answer < 0) {
        s_dialog_box = 0;
        s_dialog_ui_unavailable = 1;
        sr_dialog_ui_abandon(answer == GUI_DIALOG_BOX_REFUSED ? "nobody is at the window for a message box"
                                                             : "the system message box could not be opened");
        return;
    }
    /* The person saw all of it, also a message the window showed only the start of: the session
     * may take a Yes. */
    sr_dialog_ui_shown_whole();
    if (q)
        sr_dialog_ui_tap(sr_dialog_ui_question(),
                         answer == GUI_DIALOG_BOX_FIRST || !q->yesno ? DIALOG_TAP_YES : DIALOG_TAP_NO);
    else
        sr_dialog_ui_key(answer == GUI_DIALOG_BOX_FIRST ? MSGDIALOG_KEY_SELECT : MSGDIALOG_KEY_CANCEL);
    if (!sr_dialog_ui_active()) sr_dialog_ui_drawn(1);   /* nothing of it is left on the window */
}

/* Whether the message dialog and the save list wait on a person (recomp.h; the rule is
 * dialog_ui_path). A hidden window, a headless presenter and an automated run answer 0 before
 * anything is made, so their dialogs keep the answer given at once. The Vulkan window draws them
 * in its UI pass and the GDI window with GDI (#5899). A person's window that can draw no dialog
 * (a renderer that has stopped), and failure to make a wanted window UI, report a presenter
 * failure for the dialog's fallback, so both give the same answer. Before that, with a person at
 * an SDL window, the dialogs go to a system message box (gui_dialog_box_begin). */
int gui_dialog_host(void) {
    if (s_dialog_box) return 1;
    if (s_dialog_ui_unavailable) return 0;
    switch (dialog_ui_path(getenv("SR_DIALOG_UI"), gui_interactive(), gui_window_hidden_env(),
                           gui_dialog_automation(), gui_dialog_presenter_on())) {
    case DIALOG_UI_AT_ONCE:
        return 0;
    case DIALOG_UI_UNSHOWN:
        if (gui_dialog_box_begin("this window cannot draw dialogs")) return 1;
        s_dialog_ui_unavailable = 1;
        sr_dialog_ui_abandon("this window cannot draw dialogs");
        return 0;
    case DIALOG_UI_WINDOW:
        break;
    }
    char error[256] = "";
    if (!gui_dialog_ui_make(error, sizeof(error))) {
        char reason[320];
        snprintf(reason, sizeof(reason), "the in-game UI is unavailable (%s)", error[0] ? error : "unknown");
        if (gui_dialog_box_begin(reason)) return 1;
        s_dialog_ui_unavailable = 1;
        sr_dialog_ui_abandon(reason);
        return 0;
    }
    return 1;
}

#endif /* !SR_GUI_DIALOG_RENDER_SELFTEST */

#ifdef SR_GUI_DIALOG_RENDER_SELFTEST
/* The renderer selftest's dialog host is the HLE harness's: no message box. */
static int gui_dialog_box_begin(const char *why) {
    (void)why;
    return 0;
}
/* Synthetic window fixture for the HLE test. Use the same pass, completion and key
 * routing as the game window, with a fixed font and an already-created presenter. */
int gui_dialog_render_test_start(const NkUiTextBackend *text) {
    Sdl3VkInfo vk;
    char error[128];
    if (!sdl3vk_get_vk(&vk)) return 0;
    AceUiInit init = {
        .get_instance_proc_addr = (PFN_vkGetInstanceProcAddr)vk.get_instance_proc_addr,
        .instance = (VkInstance)vk.instance, .physical_device = (VkPhysicalDevice)vk.physical,
        .device = (VkDevice)vk.device, .queue = (VkQueue)vk.queue, .queue_family = vk.queue_family,
        .frames_in_flight = SDL3VK_PRESENT_FRAMES, .text = text,
    };
    s_ace_ui = ace_ui_create(&init, error, sizeof(error));
    if (!s_ace_ui) {
        fprintf(stderr, "dialog renderer selftest: %s\n", error);
        return 0;
    }
    s_sdl3 = 1;
    s_dialog_ui_unavailable = 0;
    sdl3vk_set_ui_pass(gui_ace_ui_pass);
    sdl3vk_set_ui_done(gui_ace_ui_done);
    return 1;
}

/* The restart of lost graphics (#5857) with the in-game UI alone on the device. */
static const NkUiTextBackend *s_dialog_test_text;
static void gui_dialog_render_test_release(void) {
    ace_ui_destroy(s_ace_ui);
    s_ace_ui = NULL;
}
static int gui_dialog_render_test_make(void) { return gui_dialog_render_test_start(s_dialog_test_text); }
int gui_dialog_render_test_restart(const NkUiTextBackend *text) {
    static const Sdl3VkDeviceUsers users = {
        gui_dialog_render_test_release, gui_dialog_render_test_make, NULL
    };
    s_dialog_test_text = text;
    return sdl3vk_device_restart(&users);
}

void gui_dialog_render_test_keys(void) {
    sr_gui_feed_keyboard();
}

/* This build links no GE renderer, so the pause menu's Render scale row gets the renderer's own
 * refusal. Without this stand-in the test linked only where --gc-sections drops the row (#6118). */
int gegpu_set_render_scale(int scale, char *err, size_t err_cap) {
    (void)scale;
    snprintf(err, err_cap, "%s", GEGPU_RESCALE_NOT_RUNNING);
    return 0;
}

/* Put one of the player's messages in the toast, as gui_host_toast_poll does. */
void gui_dialog_render_test_toast(const char *text) {
    snprintf(s_host_toast_text, sizeof s_host_toast_text, "%s", text);
    s_host_toast_until_ns = text[0] ? SDL_GetTicksNS() + 60000000000ull : 0u;
}

void gui_dialog_render_test_stop(void) {
    sdl3vk_set_ui_pass(NULL);
    sdl3vk_set_ui_done(NULL);
    ace_ui_destroy(s_ace_ui);
    s_ace_ui = NULL;
    s_sdl3 = 0;
}
#elif defined(SR_GUI_PRESENT_SELFTEST)
/* A gate, not a debug aid: keep the assertions under release CFLAGS. */
#undef NDEBUG
#include <assert.h>

/* Synthetic host clock for the slot rule: an arbitrary non-zero origin, PSP scanouts one
 * period apart, and a submission offset inside its scanout. */
#define SELFTEST_T0_NS 1000000000000ull
#define SELFTEST_MS_NS 1000000ull

static uint64_t s_stub_vblank_period_ns = PSP_SCANOUT_PERIOD_NS;
uint64_t sched_vblank_period_ns(void) { return s_stub_vblank_period_ns; }

static void selftest_reset_slots(const char *cap) {
    s_present_cap = present_cap_from_value(cap);
    s_present_next_ns = 0;
}

/* The pause overlay's Frame pacing row (#2002) changes the cap mid-run: No extra cap presents
 * every flip at once, and PSP timing again drops a second flip inside one scanout. A value the
 * row cannot send reads back as PSP timing, never as uncapped. */
static void selftest_pacing_changes_while_running(void) {
    uint64_t t = SELFTEST_T0_NS;
    selftest_reset_slots(NULL);
    assert(present_slot_due_at(t));
    assert(!present_slot_due_at(t + 2u * SELFTEST_MS_NS));
    present_set_cap(0);
    assert(present_cap() == 0);
    assert(present_slot_due_at(t + 3u * SELFTEST_MS_NS));
    assert(present_slot_due_at(t + 4u * SELFTEST_MS_NS));
    assert(present_slot_due_at(t + 5u * SELFTEST_MS_NS));
    present_set_cap(PRESENT_CAP_SCANOUT);
    assert(present_cap() == PRESENT_CAP_SCANOUT);
    assert(present_slot_due_at(t + 6u * SELFTEST_MS_NS));
    assert(!present_slot_due_at(t + 8u * SELFTEST_MS_NS));
    assert(present_slot_due_at(t + 6u * SELFTEST_MS_NS + PSP_SCANOUT_PERIOD_NS));
    present_set_cap(-7);
    assert(present_cap() == PRESENT_CAP_SCANOUT);
    present_set_cap(PRESENT_CAP_ENV_UNRESOLVED);
    assert(present_cap() == PRESENT_CAP_SCANOUT);
}

static int s_selftest_fullscreen_calls;
static int s_selftest_fullscreen_on;

static int selftest_set_fullscreen(int on) {
    s_selftest_fullscreen_calls++;
    s_selftest_fullscreen_on = on;
    return 1;
}

/* The pause overlay's display rows (#2002) as gui.c fills and applies them: the rows the page
 * gets from the window and the cap in force, what each choice changes, and that a choice reads
 * back as the row the person picked. */
static void selftest_pause_display_rows(void) {
    NkOverlayAction act;
    int pacing;

    assert(pause_fullscreen_row(-1) == 0);
    assert(pause_fullscreen_row(0) == 1);
    assert(pause_fullscreen_row(1) == 2);
#ifdef SR_LITE_PROFILE
    /* A Lite build: no Frame pacing row at any cap. */
    assert(pause_pacing_row(PRESENT_CAP_SCANOUT) == 0);
    assert(pause_pacing_row(0) == 0);
#else
    assert(pause_pacing_row(PRESENT_CAP_SCANOUT) == 1 + NK_OVERLAY_PACING_PSP);
    assert(pause_pacing_row(0) == 1 + NK_OVERLAY_PACING_UNCAPPED);
#endif
    assert(pause_pacing_row(30) == 0);
    assert(pause_pacing_row(60) == 0);

    s_selftest_fullscreen_calls = 0;
    act.kind = NK_OVERLAY_ACT_SET_FULLSCREEN;
    act.value = 1;
    assert(pause_display_act(act, selftest_set_fullscreen));
    assert(s_selftest_fullscreen_calls == 1 && s_selftest_fullscreen_on == 1);
    act.value = 0;
    assert(pause_display_act(act, selftest_set_fullscreen));
    assert(s_selftest_fullscreen_calls == 2 && s_selftest_fullscreen_on == 0);

    selftest_reset_slots(NULL);
#ifdef SR_LITE_PROFILE
    /* ... and a pacing choice, any value the row could send or not, leaves the cap as it was. */
    for (pacing = -1; pacing <= NK_OVERLAY_PACING_COUNT; pacing++) {
        act.kind = NK_OVERLAY_ACT_SET_PACING;
        act.value = pacing;
        assert(pause_display_act(act, selftest_set_fullscreen));
        assert(present_cap() == PRESENT_CAP_SCANOUT);
    }
#else
    for (pacing = 0; pacing < NK_OVERLAY_PACING_COUNT; pacing++) {
        act.kind = NK_OVERLAY_ACT_SET_PACING;
        act.value = pacing;
        assert(pause_display_act(act, selftest_set_fullscreen));
        assert(pause_pacing_row(present_cap()) == 1 + pacing);
    }
    assert(present_cap() == 0);
    act.value = NK_OVERLAY_PACING_COUNT;
    assert(pause_display_act(act, selftest_set_fullscreen));
    assert(present_cap() == PRESENT_CAP_SCANOUT);
    act.value = NK_OVERLAY_PACING_UNCAPPED;
    assert(pause_display_act(act, selftest_set_fullscreen));
    act.value = -1;
    assert(pause_display_act(act, selftest_set_fullscreen));
    assert(present_cap() == PRESENT_CAP_SCANOUT);
#endif
    assert(s_selftest_fullscreen_calls == 2);

    act.kind = NK_OVERLAY_ACT_SET_HUD;
    act.value = 0;
    assert(!pause_display_act(act, selftest_set_fullscreen));
    act.kind = NK_OVERLAY_ACT_SET_SCALING;
    assert(!pause_display_act(act, selftest_set_fullscreen));
    assert(s_selftest_fullscreen_calls == 2);
    assert(present_cap() == PRESENT_CAP_SCANOUT);
}

/* "Mark a problem here" (#3404): one choice is one log line with the time, the frame, the play mode
 * and what went wrong, and one recorder event when the recorder takes the present class. */
#ifdef SR_FLIGHT_RECORDER_LINKED
/* The mark and graphics-restart cases choose whether the present class is recorded. */
static int s_stub_record_present;
static char s_stub_flight[8];
#ifndef SR_FLIGHT_RECORDER_STANDALONE
#define SELFTEST_MARK_EVENTS 1
static int s_selftest_mark_events;
static uint32_t s_selftest_mark_args[4];
#endif
int sr_flight_class_enabled(uint32_t event_class) {
    return s_stub_record_present && event_class == SR_FLIGHT_CLASS_PRESENT;
}
void sr_flight_record(uint32_t event_class, uint32_t kind, uint32_t arg0, uint32_t arg1,
                      uint32_t arg2, uint32_t arg3) {
    assert(event_class == SR_FLIGHT_CLASS_PRESENT);
#ifndef SR_FLIGHT_RECORDER_STANDALONE
    if (kind == SR_FLIGHT_KIND_PROBLEM_MARK) {
        s_selftest_mark_events++;
        s_selftest_mark_args[0] = arg0;
        s_selftest_mark_args[1] = arg1;
        s_selftest_mark_args[2] = arg2;
        s_selftest_mark_args[3] = arg3;
        return;
    }
#endif
    (void)arg2; (void)arg3;
    assert(kind == SR_FLIGHT_KIND_GRAPHICS_LOST && arg0 == 1u);
    const size_t n = strlen(s_stub_flight);
    assert(n + 1u < sizeof s_stub_flight);
    s_stub_flight[n] = (char)('0' + arg1);
}
#endif

#define SELFTEST_ACE_REST \
    "af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;tess=off;twin=off"

static void selftest_pause_mark(const char *argv0) {
    static const struct { int kind; const char *word; const char *ace; const char *mode; } cases[] = {
        { NK_OVERLAY_MARK_SOUND, "audio", NULL, "authentic" },
        { NK_OVERLAY_MARK_PICTURE, "video", "v1;" SELFTEST_ACE_REST, "enhanced" },
        { NK_OVERLAY_MARK_CONTROLS, "input", "v1;tier=ace;" SELFTEST_ACE_REST, "ace" },
        { NK_OVERLAY_MARK_OTHER, "other", NULL, "authentic" },
        { NK_OVERLAY_MARK_COUNT, "other", NULL, "authentic" },
        { -1, "other", NULL, "authentic" },
    };
    char path[1024];
    FILE *log;
    assert((size_t)snprintf(path, sizeof(path), "%s.mark.log", argv0) < sizeof(path));
    for (size_t i = 0; i < 2u * sizeof(cases) / sizeof(cases[0]); i++) {
        const size_t c = i / 2u;
        const uint32_t frame = 1234u + (uint32_t)i;
        const uint64_t before = SDL_GetTicksNS() / 1000000u;
        char line[256], rest[256], word[16], mode[16];
        int year, month, day, hour, minute, second, end = 0;
        unsigned long long run_ms;
        unsigned vblank;
        g_ace_on = 0;
        if (cases[c].ace) assert(ace_init_spec(cases[c].ace, NULL));
#ifdef SELFTEST_MARK_EVENTS
        s_stub_record_present = (int)(i % 2u);
        s_selftest_mark_events = 0;
#endif
        /* The choice as the page sends it. An action of another kind writes and says nothing. */
        NkOverlayAction act = { NK_OVERLAY_ACT_SET_HUD, cases[c].kind };
        log = fopen(path, "w");
        s_pause_mark_written = 0;
        assert(log && !pause_mark_act(act, log, frame) && !s_pause_mark_written);
        act.kind = NK_OVERLAY_ACT_MARK_PROBLEM;
        assert(pause_mark_act(act, log, frame) && s_pause_mark_written);
        fclose(log);
        g_ace_on = 0;
        log = fopen(path, "r");
        assert(log && fgets(line, sizeof(line), log) && !fgets(rest, sizeof(rest), log));
        /* A log that takes no more writes is said, never taken for a mark. */
        assert(pause_mark_act(act, log, frame) && !s_pause_mark_written);
        fclose(log);
        assert(sscanf(line, "SR_MARK: problem=%15s utc=%4d-%2d-%2dT%2d:%2d:%2dZ run_ms=%llu vblank=%u "
                            "mode=%15s%n", word, &year, &month, &day, &hour, &minute, &second, &run_ms,
                      &vblank, mode, &end) == 10);
        assert(strcmp(line + end, "\n") == 0);
        assert(strcmp(word, cases[c].word) == 0 && strcmp(mode, cases[c].mode) == 0);
        assert(vblank == frame && run_ms >= before && run_ms <= SDL_GetTicksNS() / 1000000u);
        assert(year >= 2026 && month >= 1 && month <= 12 && day >= 1 && day <= 31 && hour <= 23 &&
               minute <= 59 && second <= 60);
#ifdef SELFTEST_MARK_EVENTS
        assert(s_selftest_mark_events == (int)(i % 2u));
        if (s_selftest_mark_events) {
            assert(s_selftest_mark_args[0] == (c < 4u ? (uint32_t)c + 1u : SR_FLIGHT_MARK_OTHER));
            assert(s_selftest_mark_args[1] == frame && s_selftest_mark_args[2] == (uint32_t)run_ms);
            assert(s_selftest_mark_args[3] == (cases[c].ace ? (uint32_t)c : 0u));
        }
#endif
    }
#ifdef SELFTEST_MARK_EVENTS
    s_stub_record_present = 0;
#endif
    (void)remove(path);
}

#ifdef SR_SDL3VK
/* The pause without its menu (#3403): the notice gui_pause_compose draws when the pages cannot
 * load. At each window size and display scale the player meets (1280 x 720 and 960 x 540, at 100 %
 * and 150 %, and 1920 x 1080), every word of what happened, the host's reason and the keys to resume
 * is on a whole line inside the window's margins, larger at 150 %; the paint changes only the panel
 * and draws each line there. Each drawing is saved beside the binary for review
 * (<binary>.pause_notice_<w>x<h>_<percent>.bmp). The keys the hint names resume a pause without
 * pages, and nothing else does. */
static void selftest_pause_notice_strip(const char *in, char *out, size_t size) {
    size_t n = 0;
    for (; *in && n + 1u < size; in++)
        if (*in != ' ') out[n++] = *in;
    out[n] = '\0';
}

static int selftest_pause_notice_text_px(const uint8_t *p) {
    return (p[0] == 240 && p[1] == 240 && p[2] == 240) || (p[0] == 176 && p[1] == 176 && p[2] == 184);
}

static void selftest_pause_notice_layout_and_paint(const char *argv0) {
    static const struct { int w, h; float scale; } sizes[] = {
        { 1280, 720, 1.0f }, { 960, 540, 1.0f }, { 1280, 720, 1.5f }, { 960, 540, 1.5f },
        { 1920, 1080, 1.5f }, { 1920, 1080, 1.0f },
    };
    static const char *const reasons[] = {
        /* nk_ui_ttf's words when the library is not beside the runtime: the case #3403 names */
        "cannot load C:/path/to/Some Port/runtime/SDL3_ttf.dll: The specified module could not be found.",
        "the bundled UI font assets/fonts/ui/NotoSansJP-Regular.otf was not found",
        /* a path with no space, longer than any line: broken inside the word, nothing lost */
        "the UI font C:/path/to/SomePortWithAVeryLongFolderName/AndASecondLongFolderName/runtime/assets/"
        "fonts/ui/AnotherFolderThatKeepsGoing/NotoSansJP-Regular.otf could not be read",
        "out of memory",
    };
    PauseNotice n;
    char want[1024], got[1024], joined[1024], why[PAUSE_NOTICE_WHY_MAX];
    int glyph_100 = 0;

    /* The why as the font draws it: a sentence, one '?' for a character outside ASCII. */
    pause_notice_why("the UI font C:/path/to/Jos\xC3\xA9/x.ttf could not be read", why, sizeof(why));
    assert(strcmp(why, "The UI font C:/path/to/Jos?/x.ttf could not be read.") == 0);
    pause_notice_why("out of memory\n", why, sizeof(why));
    assert(strcmp(why, "Out of memory.") == 0);
    pause_notice_why("", why, sizeof(why));
    assert(why[0] == '\0');

    /* The hint names the keys that resume a pause with no pages; nothing else resumes it. */
    assert(strstr(k_pause_notice_hint, "Esc") && strstr(k_pause_notice_hint, "F1") &&
           strstr(k_pause_notice_hint, "Guide"));
    {
        SDL_Event ev;
        memset(&ev, 0, sizeof(ev));
        ev.type = SDL_EVENT_KEY_DOWN;
        ev.key.key = SDLK_ESCAPE;
        assert(pause_bare_key_resumes(&ev, false));
        ev.key.key = SDLK_F1;
        assert(pause_bare_key_resumes(&ev, false));
        ev.key.repeat = true;
        assert(!pause_bare_key_resumes(&ev, false));
        ev.key.repeat = false;
        ev.key.key = SDLK_A;
        assert(!pause_bare_key_resumes(&ev, false));
        ev.type = SDL_EVENT_KEY_UP;
        ev.key.key = SDLK_ESCAPE;
        assert(!pause_bare_key_resumes(&ev, false));
        memset(&ev, 0, sizeof(ev));
        ev.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        ev.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
        assert(pause_bare_key_resumes(&ev, false));
        ev.gbutton.button = SDL_GAMEPAD_BUTTON_SOUTH;
        assert(!pause_bare_key_resumes(&ev, false));
        /* The player confirms with the east button (#2576): the south one goes back. */
        assert(pause_bare_key_resumes(&ev, true));
        ev.gbutton.button = SDL_GAMEPAD_BUTTON_EAST;
        assert(!pause_bare_key_resumes(&ev, true));
    }

    for (size_t r = 0; r < sizeof(reasons) / sizeof(reasons[0]); r++) {
        pause_notice_why(reasons[r], why, sizeof(why));
        (void)snprintf(joined, sizeof(joined), "%s%s%s", k_pause_notice_head, why, k_pause_notice_hint);
        selftest_pause_notice_strip(joined, want, sizeof(want));
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            const int w = sizes[s].w, h = sizes[s].h;
            assert(pause_notice_layout(&n, w, h, sizes[s].scale, reasons[r]));
            /* Readable: at least twice the font's own size; larger at 150 % than at 100 %. */
            assert(n.glyph >= 2 * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE);
            assert(n.glyph % SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE == 0);
            if (w == 1280 && sizes[s].scale == 1.0f) glyph_100 = n.glyph;
            if (w == 1280 && sizes[s].scale == 1.5f) assert(n.glyph > glyph_100 && glyph_100 > 0);
            /* Inside the window's margins (two cells), every line inside the panel's padding. */
            assert(n.x >= 2 * n.glyph && n.y >= 2 * n.glyph);
            assert(n.x + n.w <= w - 2 * n.glyph && n.y + n.h <= h - 2 * n.glyph);
            assert(n.count >= 3 && n.count <= PAUSE_NOTICE_LINES_MAX);
            assert(n.glyph + n.count * n.line_h - n.glyph / 2 + n.glyph <= n.h);
            joined[0] = '\0';
            for (int i = 0; i < n.count; i++) {
                const int len = (int)strlen(n.line[i]);
                assert(len <= PAUSE_NOTICE_COLS_MAX && len * n.glyph + 2 * n.glyph <= n.w);
                assert(!len || (n.line[i][0] != ' ' && n.line[i][len - 1] != ' '));
                (void)strncat(joined, n.line[i], sizeof(joined) - strlen(joined) - 1u);
            }
            /* Every word, in order: what happened, why, then the keys (the hint, drawn dimmer). */
            selftest_pause_notice_strip(joined, got, sizeof(got));
            assert(strcmp(got, want) == 0);
            assert(strncmp(n.line[0], "The game is paused", 18) == 0 && !n.dim[0]);
            assert(n.dim[n.count - 1] && !n.dim[0]);
            assert(strstr(n.line[n.count - 1], "resumes the game."));

            /* Painted over a stand-in for the frozen frame under the scrim: no channel above 0x80,
             * so no pixel of it is a text colour. */
            SDL_Surface *surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
            assert(surface);
            for (int y = 0; y < h; y++) {
                uint8_t *row = (uint8_t *)surface->pixels + (size_t)y * (size_t)surface->pitch;
                for (int x = 0; x < w; x++) {
                    row[4 * x + 0] = (uint8_t)(16 + ((x * 96) / w));
                    row[4 * x + 1] = (uint8_t)(16 + ((y * 64) / h) + (((x / 64) + (y / 64)) & 1) * 24);
                    row[4 * x + 2] = (uint8_t)(48 + ((x + y) & 31));
                    row[4 * x + 3] = 255;
                }
            }
            const size_t bytes = (size_t)surface->pitch * (size_t)h;
            uint8_t *before = (uint8_t *)malloc(bytes);
            assert(before);
            memcpy(before, surface->pixels, bytes);
            SDL_Renderer *ren = SDL_CreateSoftwareRenderer(surface);
            assert(ren);
            assert(pause_notice_paint(ren, &n));
            SDL_RenderPresent(ren);
            for (int y = 0; y < h; y++) {
                const uint8_t *row = (const uint8_t *)surface->pixels + (size_t)y * (size_t)surface->pitch;
                const uint8_t *old = before + (size_t)y * (size_t)surface->pitch;
                for (int x = 0; x < w; x++) {
                    const int inside = x >= n.x && x < n.x + n.w && y >= n.y && y < n.y + n.h;
                    if (!inside) assert(memcmp(row + 4 * x, old + 4 * x, 4) == 0);
                }
            }
            for (int i = 0; i < n.count; i++) {
                const int top = n.y + n.glyph + i * n.line_h;
                const int left = n.x + n.glyph, right = left + (int)strlen(n.line[i]) * n.glyph;
                int text = 0;
                for (int y = top - n.glyph / 4; y < top + n.glyph + n.glyph / 4; y++) {
                    const uint8_t *row = (const uint8_t *)surface->pixels + (size_t)y * (size_t)surface->pitch;
                    for (int x = n.x; x < n.x + n.w; x++) {
                        if (!selftest_pause_notice_text_px(row + 4 * x)) continue;
                        /* text only in its line's cells */
                        assert(y >= top && y < top + n.glyph && x >= left && x < right);
                        text++;
                    }
                }
                assert(n.line[i][0] ? text > 0 : text == 0);
            }
            if (r == 0) {
                char path[1024];
                (void)snprintf(path, sizeof(path), "%s.pause_notice_%dx%d_%d.bmp", argv0, w, h,
                               (int)(sizes[s].scale * 100.0f + 0.5f));
                if (!SDL_SaveBMP(surface, path))
                    fprintf(stderr, "gui-present-selftest: could not save %s: %s\n", path, SDL_GetError());
            }
            SDL_DestroyRenderer(ren);
            SDL_DestroySurface(surface);
            free(before);
        }
    }

    /* With no reason the notice still says what happened and how to resume. */
    assert(pause_notice_layout(&n, 960, 540, 1.0f, ""));
    assert(n.count == 3 && n.line[1][0] == '\0' && n.dim[2]);
    /* A window too small for any line says so to the caller, which logs it. */
    assert(!pause_notice_layout(&n, 120, 80, 1.0f, reasons[0]));
}
#endif

/* Small deterministic generator (the PCG32 output step over an LCG state) for jitter
 * that is not a repeating pattern. */
static uint32_t selftest_next_random(uint64_t *state) {
    uint64_t old = *state;
    *state = old * 6364136223846793005ull + 1442695040888963407ull;
    uint32_t xorshifted = (uint32_t)(((old >> 18u) ^ old) >> 27u);
    uint32_t rot = (uint32_t)(old >> 59u);
    return (xorshifted >> rot) | (xorshifted << ((32u - rot) & 31u));
}

/* One flip per PSP scanout reaching the host with scheduling jitter. The first flip sets
 * the slot grid's phase; it arrives 3 ms late, so most later flips come earlier in their
 * scanout than the grid. Each is the only flip in its scanout and must be presented. The
 * floor rule (present only once the slot has started) dropped every flip that came ahead
 * of the first one's phase. */
static void selftest_jittered_scanout_flips_are_all_presented(void) {
    static const int32_t pattern_ms[] = { 3, -2, 1, -3, 0, 2, -1, -3, 3, -2 };
    const uint64_t period = PSP_SCANOUT_PERIOD_NS;
    selftest_reset_slots(NULL);
    unsigned presented = 0;
    for (unsigned k = 0; k < 600u; k++) {
        int64_t jitter = (int64_t)pattern_ms[k % (sizeof pattern_ms / sizeof pattern_ms[0])] *
                         (int64_t)SELFTEST_MS_NS;
        uint64_t now = SELFTEST_T0_NS + (uint64_t)k * period + (uint64_t)(jitter + 4 * (int64_t)SELFTEST_MS_NS);
        presented += (unsigned)present_slot_due_at(now);
    }
    assert(presented == 600u);

    /* The same with pseudo-random jitter of up to a fifth of a period either way. */
    selftest_reset_slots(NULL);
    uint64_t rng = 0x2c9277b5u;
    presented = 0;
    for (unsigned k = 0; k < 3600u; k++) {
        uint64_t span = (period * 2u) / 5u;
        uint64_t offset = (uint64_t)selftest_next_random(&rng) % (span + 1u);
        uint64_t now = SELFTEST_T0_NS + (uint64_t)k * period + offset;
        presented += (unsigned)present_slot_due_at(now);
    }
    assert(presented == 3600u);
}

/* A game whose pace follows a 60 Hz screen (#5856) flips 0.1 % sooner than on a PSP. Ten minutes of
 * flips: with the scheduler's period every one is presented; the PSP's own period would drop one
 * about every 17 seconds, which is the picture that stays twice as long. */
static void selftest_pace_of_a_60_hz_screen_drops_no_flip(void) {
    const uint64_t period = 16666667u;
    for (int follows = 0; follows < 2; follows++) {
        s_stub_vblank_period_ns = follows ? period : PSP_SCANOUT_PERIOD_NS;
        selftest_reset_slots(NULL);
        uint64_t rng = 0x5856u;
        unsigned dropped = 0;
        for (unsigned k = 0; k < 36000u; k++) {
            const uint64_t jitter = (uint64_t)selftest_next_random(&rng) % (2u * SELFTEST_MS_NS);
            dropped += !present_slot_due_at(SELFTEST_T0_NS + (uint64_t)k * period + jitter);
        }
        if (follows) assert(dropped == 0u);
        else assert(dropped >= 34u && dropped <= 38u);
    }
    s_stub_vblank_period_ns = PSP_SCANOUT_PERIOD_NS;
}

/* Two flips in every scanout, a tenth and six tenths of the way through it: the cap still
 * presents no more than one per period over the run. */
static void selftest_two_flips_per_scanout_present_once_per_scanout(void) {
    const uint64_t period = PSP_SCANOUT_PERIOD_NS;
    selftest_reset_slots(NULL);
    unsigned presented = 0;
    const unsigned scanouts = 600u;
    for (unsigned k = 0; k < scanouts; k++) {
        uint64_t base = SELFTEST_T0_NS + (uint64_t)k * period;
        presented += (unsigned)present_slot_due_at(base + period / 10u);
        presented += (unsigned)present_slot_due_at(base + (period * 6u) / 10u);
    }
    assert(presented >= scanouts && presented <= scanouts + 1u);
}

/* Several submissions within one millisecond take one slot between them. */
static void selftest_burst_presents_once(void) {
    selftest_reset_slots(NULL);
    unsigned presented = 0;
    for (unsigned i = 0; i < 5u; i++)
        presented += (unsigned)present_slot_due_at(SELFTEST_T0_NS + (uint64_t)i * 200000ull);
    assert(presented == 1u);
}

/* An explicit 30 Hz cap over one jittered flip per scanout presents every other flip. */
static void selftest_explicit_cap_halves_scanout_flips(void) {
    static const int32_t pattern_ms[] = { 3, -2, 1, -3, 0, 2, -1, -3, 3, -2 };
    const uint64_t period = PSP_SCANOUT_PERIOD_NS;
    selftest_reset_slots("30");
    unsigned presented = 0;
    for (unsigned k = 0; k < 600u; k++) {
        int64_t jitter = (int64_t)pattern_ms[k % (sizeof pattern_ms / sizeof pattern_ms[0])] *
                         (int64_t)SELFTEST_MS_NS;
        uint64_t now = SELFTEST_T0_NS + (uint64_t)k * period + (uint64_t)(jitter + 4 * (int64_t)SELFTEST_MS_NS);
        presented += (unsigned)present_slot_due_at(now);
    }
    assert(presented >= 299u && presented <= 301u);
}

/* ---- present pacing bench ----------------------------------------------------------------
 * present_slot_due_at() is the player's present pacing rule and already takes its clock as an
 * argument, so this bench needs no window, GPU or wall clock. Its stream is the guest's
 * presents, not the display's flips: the game calls sceDisplaySetFrameBuf on its own VBLANK,
 * so a host display faster than the game only repeats a shown frame. The cases drive the rule
 * with a producer that presents at 59.94, 60.000 or 144 Hz, and the rule decides which present
 * reaches the queue. The bench prints measurements only; the test module holds the thresholds.
 *
 * `wake_ns` models the host's sleep granularity: a presenter cannot call the rule before its
 * next timer tick, so each arrival is delayed by 0..wake_ns, drawn from a fixed seed. A case
 * that injects a stall presents one flip late; the presents it covers are skipped, as a
 * presenter that could not take them would skip them. The gap across the stall is reported
 * apart from the worst gap, and the first gap after it as the recovery gap, so "the stall was
 * long" and "did the pace come back" stay separate questions. The gaps after the stall have a
 * minimum of their own: a rule that works off a backlog shows a burst there. */
typedef struct {
    const char *name;
    uint64_t period_num;    /* producer present period = period_num / period_den ns */
    uint64_t period_den;
    uint64_t frames;        /* presents to run */
    uint64_t late_frame;    /* 1-based present that arrives late; 0 = none */
    uint64_t late_ns;       /* how late that present arrives */
    uint64_t wake_ns;       /* host sleep granularity; 0 = exact wake */
} PacingBenchCase;

static const PacingBenchCase s_pacing_bench_cases[] = {
    /* 59.94 Hz is the cap; 60.000 and 144 Hz are producers faster than it. */
    { "producer_60hz",    1000000000ull, 60ull,    3600u, 0u, 0u, 0u },
    { "producer_59_94hz", 1001000000000ull, 60000ull, 3596u, 0u, 0u, 0u },
    { "producer_144hz",   1000000000ull, 144ull,   8640u, 0u, 0u, 0u },
    { "late_frame",     1001000000000ull, 60000ull, 3596u, 600u, 40000000ull, 0u },
    { "long_stall",     1001000000000ull, 60000ull, 3596u, 600u, 500000000ull, 0u },
    /* At the cap's own rate a backlog shows at most one short gap; a faster producer fills it.
     * A 40 ms late frame keeps the slot grid, so the gap after it depends on where in a slot the
     * frame lands (1.667 to 8.611 ms at 144 Hz), and most places leave less than half a period.
     * Frame 500 lands where the rule leaves 8.611 ms; don't move it. */
    { "late_frame_144hz", 1000000000ull, 144ull,  8640u, 500u, 40000000ull, 0u },
    { "long_stall_144hz", 1000000000ull, 144ull,  8640u, 600u, 500000000ull, 0u },
    { "wake_1ms",       1001000000000ull, 60000ull, 3596u, 0u, 0u, 1000000ull },
    { "wake_15_6ms",    1001000000000ull, 60000ull, 3596u, 0u, 0u, 15600000ull },
};

static uint64_t pacing_bench_flip_ns(uint64_t k, uint64_t num, uint64_t den) {
    return (uint64_t)(((__uint128_t)k * num) / den);
}

/* One case's numbers. */
typedef struct {
    uint64_t accepted, dropped, skipped;
    uint64_t first_ns, last_ns;        /* first and last accepted present */
    uint64_t worst_gap_ns;             /* longest accepted-to-accepted gap, stall excluded */
    uint64_t min_gap_ns;               /* shortest such gap, 0 when there was none: a burst */
    uint64_t stall_gap_ns;             /* across the injected stall, 0 when none */
    uint64_t recovery_gap_ns;          /* the first gap after the stall, 0 when none */
    uint64_t post_min_gap_ns;          /* shortest gap after the stall, 0 when none: a burst */
    uint64_t post_first_ns, post_last_ns, post_accepted;   /* after the stall */
} PacingBenchResult;

static void pacing_bench_run(const PacingBenchCase *c, PacingBenchResult *out) {
    uint64_t rng = 0x243f6a8885a308d3ull;
    uint64_t prev = 0;
    /* 0 before the late flip, 1 waiting for the first present it lets through, 2 after it. */
    int state = 0;
    memset(out, 0, sizeof(*out));
    selftest_reset_slots(NULL);   /* the production cap: PSP timing, 60000/1001 Hz */
    for (uint64_t k = 1u; k <= c->frames; k++) {
        uint64_t now = SELFTEST_T0_NS + pacing_bench_flip_ns(k, c->period_num, c->period_den);
        if (c->wake_ns) now += (uint64_t)selftest_next_random(&rng) % (c->wake_ns + 1u);
        if (c->late_frame && k == c->late_frame) {
            now += c->late_ns;
            state = 1;
        }
        /* The stall covers every present before the late one: a presenter that was not
         * running could not take them, and they must not arrive out of order afterwards. */
        if (out->last_ns && now <= out->last_ns) {
            if (state) out->skipped++;
            else out->dropped++;
            continue;
        }
        if (!present_slot_due_at(now)) {
            out->dropped++;
            continue;
        }
        if (!out->accepted) {
            out->first_ns = now;
        } else {
            const uint64_t gap = now - prev;
            if (state == 1) {
                out->stall_gap_ns = gap;
                state = 2;
                out->post_first_ns = now;
                out->post_accepted = 1u;
                out->post_last_ns = now;
            } else if (state == 2) {
                if (!out->recovery_gap_ns) out->recovery_gap_ns = gap;
                if (!out->post_min_gap_ns || gap < out->post_min_gap_ns)
                    out->post_min_gap_ns = gap;
                out->post_accepted++;
                out->post_last_ns = now;
            } else {
                if (gap > out->worst_gap_ns) out->worst_gap_ns = gap;
                if (!out->min_gap_ns || gap < out->min_gap_ns) out->min_gap_ns = gap;
            }
        }
        prev = now;
        out->last_ns = now;
        out->accepted++;
    }
}

static double pacing_bench_rate(uint64_t presents, uint64_t first_ns, uint64_t last_ns) {
    if (presents < 2u || last_ns <= first_ns) return 0.0;
    return (double)(presents - 1u) * 1e9 / (double)(last_ns - first_ns);
}

static int selftest_pacing_bench(void) {
    for (size_t i = 0; i < sizeof(s_pacing_bench_cases) / sizeof(s_pacing_bench_cases[0]); i++) {
        const PacingBenchCase *c = &s_pacing_bench_cases[i];
        PacingBenchResult r;
        pacing_bench_run(c, &r);
        const double cap_ns = (double)present_period_ns();   /* the cap the run just set */
        printf("PACING_BENCH case=%s flips=%llu accepted=%llu dropped=%llu skipped=%llu "
               "rate=%.4f rate_after_stall=%.4f worst_gap_ms=%.3f min_gap_ms=%.3f "
               "stall_gap_ms=%.3f recovery_gap_ms=%.3f min_gap_after_stall_ms=%.3f "
               "cap_hz=%.4f\n",
               c->name, (unsigned long long)c->frames,
               (unsigned long long)r.accepted, (unsigned long long)r.dropped,
               (unsigned long long)r.skipped,
               pacing_bench_rate(r.accepted, r.first_ns, r.last_ns),
               r.recovery_gap_ns
                   ? pacing_bench_rate(r.post_accepted, r.post_first_ns, r.post_last_ns) : 0.0,
               (double)r.worst_gap_ns / 1e6, (double)r.min_gap_ns / 1e6,
               (double)r.stall_gap_ns / 1e6, (double)r.recovery_gap_ns / 1e6,
               (double)r.post_min_gap_ns / 1e6, 1e9 / cap_ns);
    }
    return 0;
}

/* ---- the input and quit hand-off after Ace Mode's held present (gui_ace_vblank) ----------
 * The sdl3vk and runtime calls that path makes, stubbed. Each stub either does what the test
 * expects of it or fails the test: a call nobody expected is a finding, never ignored. The
 * presenter's input model is sdl3vk's: a button pressed and released between two reads is kept
 * as a pulse until the game's sample consumes it, and sdl3vk_buttons reports held | pulses. */
static void selftest_unexpected(const char *name) {
    fprintf(stderr, "gui-present-selftest: unexpected call to %s\n", name);
    fflush(stderr);
    abort();
}

static int s_stub_keys_expected;
static int s_stub_dialog_keys[8];
static int s_stub_dialog_key_count;
void sr_dialog_ui_key(MsgDialogKey key) {
    if (!s_stub_keys_expected || s_stub_dialog_key_count == 8) selftest_unexpected("sr_dialog_ui_key");
    s_stub_dialog_keys[s_stub_dialog_key_count++] = (int)key;
}
static int s_stub_dialog_tap;
uint64_t sr_dialog_ui_question(void) { return 91u; }
void sr_dialog_ui_tap(uint64_t question, int target) { assert(question == 91u); s_stub_dialog_tap = target; }

#ifdef SR_SDL3VK
int sr_perf_enabled = 0;
int sr_sched_on = 1;
uint64_t sr_perf_now_ns_impl(void) { selftest_unexpected("sr_perf_now_ns_impl"); return 0; }

static uint32_t s_stub_held;          /* buttons down now */
static uint32_t s_stub_pulse;         /* pressed and released since the last consume */
static uint32_t s_stub_tap;           /* what the next held present's event read records */
static uint8_t s_stub_lx = 128u, s_stub_ly = 128u;
static unsigned s_stub_auto_load_vetoes;
static int      s_stub_held_result = -2; /* -2: sdl3vk_present_held is not expected */
static unsigned s_stub_held_calls;
static unsigned s_stub_stop_due_calls;

uint32_t sdl3vk_buttons(void) { return s_stub_held | s_stub_pulse; }
uint32_t sdl3vk_consume_button_pulses(void) {
    const uint32_t pulses = s_stub_pulse;
    s_stub_pulse = 0;
    return pulses;
}
void sdl3vk_analog(uint8_t *lx, uint8_t *ly) {
    if (lx) *lx = s_stub_lx;
    if (ly) *ly = s_stub_ly;
}
void sched_auto_load_host_input(uint32_t buttons, uint8_t lx, uint8_t ly) {
    if (buttons || lx != 128u || ly != 128u) ++s_stub_auto_load_vetoes;
}
int sdl3vk_pad_present(void) { return 1; }
/* Each input read takes the stick dead zone from the session's input profile; NULL (no profile)
 * gives 0, which is what every test but the dead-zone one expects. */
static const NkInputProfile *s_stub_profile;
const NkInputProfile *sdl3vk_get_input_profile(void) { return s_stub_profile; }
/* Each input poll stamps the host clock (late pad sampling's latency measure); the stub clock is
 * what the test sets. */
static uint64_t s_stub_now_ns;
uint64_t sched_host_now_ns(void) { return s_stub_now_ns; }
/* The keyboard hand-off (sr_gui_feed_keyboard): only the test that opens a keyboard or a dialog
 * expects the claim, queues keys and reads what the keyboard and the dialog were given. */
static int      s_stub_osk_active;
/* Normally the open keyboard is painted on the upload. A GPU overlay has no map,
 * and a painted upload can still have one after the keyboard closes. */
static int      s_stub_painted_keys, s_stub_gpu_keyboard;
static int      s_stub_text_claim_expected;
static int      s_stub_text_claim;
static int      s_stub_text_rows[2];
static Sdl3VkKeyEvent s_stub_keys[8];
static int      s_stub_key_count;
static int      s_stub_osk_keys[8];
static int      s_stub_osk_key_count;
static int      s_stub_osk_cell;
void sdl3vk_set_text_claim(int on) {
    if (on && !s_stub_text_claim_expected) selftest_unexpected("sdl3vk_set_text_claim(1)");
    s_stub_text_claim = on != SDL3VK_TEXT_NONE;
}
void sdl3vk_set_text_area_rows(int y0, int y1) {
    s_stub_text_rows[0] = y0;
    s_stub_text_rows[1] = y1;
}
int sdl3vk_take_key_events(Sdl3VkKeyEvent *out, int max) {
    int n = s_stub_key_count < max ? s_stub_key_count : max;
    for (int i = 0; i < n; i++) out[i] = s_stub_keys[i];
    s_stub_key_count = 0;
    return n;
}
/* The presenter's latched pause request, taken once; a request passed on to the scheduler is
 * expected only by the test that sets one. */
static int s_stub_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
static int s_stub_sched_pause_expected;
static unsigned s_stub_sched_pause_calls;
static SrPauseVerdict s_stub_sched_pause_verdict;
static unsigned s_stub_focus_retries;
void sdl3vk_retry_focus_pause(void) { s_stub_focus_retries++; }
static int s_stub_rooms_over = 1;
int sr_net_rooms_over(void) { return s_stub_rooms_over; }
static SrPauseSource s_stub_sched_pause_source;
int sdl3vk_take_pause_request(void) {
    const int request = s_stub_pause_request;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    return request;
}
static int s_stub_dialog_scroll;
void sr_dialog_ui_scroll(uint64_t question, int first) { assert(question == 91u); s_stub_dialog_scroll = first; }
void sr_osk_overlay_key(OskKey key) {
    if (!s_stub_keys_expected || s_stub_osk_key_count == 8) selftest_unexpected("sr_osk_overlay_key");
    s_stub_osk_keys[s_stub_osk_key_count++] = (int)key;
}
void sr_osk_overlay_tap(uint64_t field, int index) {
    assert(field == 73);
    s_stub_osk_cell = index;
}
void sr_osk_overlay_type(uint32_t codepoint) { (void)codepoint; selftest_unexpected("sr_osk_overlay_type"); }
SrPauseVerdict sched_pause_request(SrPauseSource source) {
    if (!s_stub_sched_pause_expected) selftest_unexpected("sched_pause_request");
    s_stub_sched_pause_calls++;
    s_stub_sched_pause_source = source;
    return s_stub_sched_pause_verdict;
}
int sr_exit_request_stop_due(void) { s_stub_stop_due_calls++; return 0; }
/* Who paces the run (gui_host_paced): the scheduler, a save-state run, a played recording. */
static int s_stub_paced_by[3];
int sched_vbl_paced(void) { return s_stub_paced_by[0]; }
int sr_savestate_mode(void) { return s_stub_paced_by[1]; }
int sr_replay_played(void) { return s_stub_paced_by[2]; }
static int s_stub_capture_armed;
int sr_capture_is_armed(void) { return s_stub_capture_armed; }

/* The pause menu's opening (gui_pause_open_pages): what it was opened with, in order. */
static int      s_stub_last_touch;
static unsigned s_stub_menu_opens, s_stub_menu_touches;
static NkOverlayOpenReason s_stub_menu_reason;
static uint32_t s_stub_menu_pad;
static uint32_t s_stub_pad_in_use;
SrPauseSource sched_pause_source(void) { return s_stub_sched_pause_source; }
uint32_t sdl3vk_pad_in_use(void) { return s_stub_pad_in_use; }
int sdl3vk_last_input_touch(void) { return s_stub_last_touch; }
void nk_overlay_host_opened_by_touch(NkOverlayHost *host) { (void)host; s_stub_menu_touches++; }

/* #5924: after a finger's press the menu opens with buttons to tap, after any other with keys. */
static void selftest_pause_menu_opens_as_played(void) {
    const SrPauseSource saved = s_stub_sched_pause_source;
    const uint32_t saved_pad = s_stub_pad_in_use;
    s_stub_menu_opens = 0u;
    s_stub_pad_in_use = 7u;
    s_stub_sched_pause_source = SR_PAUSE_SRC_PAD_LOST;
    s_stub_last_touch = 0;
    gui_pause_open_pages(NULL);
    assert(s_stub_menu_opens == 1u && s_stub_menu_reason == NK_OVERLAY_OPEN_PAD_LOST &&
           s_stub_menu_pad == 7u && s_stub_menu_touches == 0u);
    s_stub_sched_pause_source = SR_PAUSE_SRC_USER;
    s_stub_last_touch = 1;
    gui_pause_open_pages(NULL);
    assert(s_stub_menu_opens == 2u && s_stub_menu_reason == NK_OVERLAY_OPEN_USER &&
           s_stub_menu_touches == 1u);
    s_stub_last_touch = 0;
    s_stub_sched_pause_source = saved;
    s_stub_pad_in_use = saved_pad;
}

static void selftest_auto_load_host_poll_veto(void) {
    const unsigned before = s_stub_auto_load_vetoes;
    s_stub_lx = 190u;
    sync_sdl_input();
    assert(s_stub_auto_load_vetoes == before + 1u);
    s_stub_lx = 128u;
    s_stub_pulse = 0x4000u;
    sync_sdl_input();
    assert(s_stub_auto_load_vetoes == before + 2u);
    /* The input veto observes queued taps, leaving them for the guest. */
    assert(gui_buttons() == 0x4000u && s_stub_pulse == 0x4000u);
    s_stub_pulse = 0u;
    sync_sdl_input();
    assert(s_stub_auto_load_vetoes == before + 2u);
}

/* The held present reads the window's events, as every present does: the tap lands there. */
static int (*s_stub_presenter)(VkImage src);   /* when set, it makes the held present */

int sdl3vk_present_held(void) {
    if (s_stub_presenter) return s_stub_presenter(VK_NULL_HANDLE);
    if (s_stub_held_result == -2) selftest_unexpected("sdl3vk_present_held");
    s_stub_held_calls++;
    s_stub_pulse |= s_stub_tap;
    s_stub_tap = 0;
    return s_stub_held_result;
}

/* hle_route.c's VBLANK sample: read the buttons, then consume the pulses it has passed on. */
static uint32_t selftest_game_sample(void) {
    uint32_t buttons = gui_buttons();
    gui_consume_button_pulses();
    return buttons;
}

/* One smooth-motion run whose next VBLANK presents the held frame. */
static void selftest_hold_frame(int result) {
    s_on = 1;
    s_sdl3 = 1;
    s_offscreen = 0;
    s_ace_smooth = (AceBetween *)&s_stub_held;   /* any non-NULL handle: never dereferenced */
    g_ace_on = 1;
    ace_smooth_shown_between(1000u);
    s_stub_held_result = result;
}

/* A paced present may skip a busy display, except for a frame an armed file or evidence capture
 * waits for; an unpaced run always waits. A busy GPU present is not shown and never falls
 * through to the CPU path, which would redraw it from guest VRAM. */
static void selftest_display_busy_frames(void) {
    assert(gui_frame_may_skip_busy_display(1, 0, 0) == 1);
    assert(gui_frame_may_skip_busy_display(1, 1, 1) == 1);   /* the picture probe */
    assert(gui_frame_may_skip_busy_display(1, 1, 0) == 0);   /* SR_FBDUMP, SR_FBSNAP, a capture tool */
    assert(gui_frame_may_skip_busy_display(0, 0, 0) == 0);   /* deterministic clock or turbo */
    assert(gui_frame_may_skip_busy_display(0, 1, 1) == 0);
    assert(gui_gpu_result_action(GEGPU_PRESENT_DISPLAY_BUSY) == GUI_GPU_NOT_SHOWN);
    assert(gui_gpu_result_action(GEGPU_PRESENT_SHOWN) == GUI_GPU_SHOWN);
    assert(gui_gpu_result_action(GEGPU_PRESENT_WINDOW_CLOSED) == GUI_GPU_CLOSED);
    assert(gui_gpu_result_action(GEGPU_PRESENT_NOT_RESIDENT) == GUI_GPU_TRY_CPU);
    assert(gui_gpu_result_action(GEGPU_PRESENT_TARGET_FAILED) == GUI_GPU_TRY_CPU);
}

/* A press and release that the held present's event read records reach the game's sample in
 * the same VBLANK; the sample then consumes it, as on any other VBLANK. */
static void selftest_held_present_passes_a_tap_to_the_game(void) {
    const uint32_t cross = 0x4000u;
    s_quit_requested = 0;
    s_buttons = 0;
    s_stub_held = 0;
    s_stub_pulse = 0;
    selftest_hold_frame(1);
    AcePaceStats before, after;
    ace_pace_stats(&before);
    s_stub_tap = cross;
    s_stub_now_ns = 123456789ull;
    unsigned calls = s_stub_held_calls;
    gui_ace_vblank(1u);
    assert(s_stub_held_calls == calls + 1u);
    assert(gui_input_poll_ns() == 123456789ull);   /* the poll behind the sample is stamped */
    s_stub_now_ns = 987654321ull;
    assert((selftest_game_sample() & cross) != 0u);
    assert((selftest_game_sample() & cross) == 0u);
    /* Consuming the pulses polls nothing, so the stamp stays the present's poll. */
    assert(gui_input_poll_ns() == 123456789ull);
    ace_pace_stats(&after);
    assert(after.kind[ACE_PRESENT_HELD] == before.kind[ACE_PRESENT_HELD] + 1u);
    assert(!gui_quit_requested());
    s_stub_held_result = -2;
}

/* A held present that finds the window closed requests quit, as gui_present does, and is not
 * counted as a present. */
static void selftest_held_present_window_closed_requests_quit(void) {
    s_quit_requested = 0;
    s_stub_stop_due_calls = 0;
    selftest_hold_frame(0);
    AcePaceStats before, after;
    ace_pace_stats(&before);
    gui_ace_vblank(1u);
    assert(gui_quit_requested());
    assert(s_stub_stop_due_calls == 1u);
    ace_pace_stats(&after);
    assert(after.kind[ACE_PRESENT_HELD] == before.kind[ACE_PRESENT_HELD]);
    /* After a quit no held frame is presented. */
    s_stub_held_result = -2;
    selftest_hold_frame(-2);
    gui_ace_vblank(1u);
    s_quit_requested = 0;
    g_ace_on = 0;
}

/* The picture repeated for a dialog (gui_present_again, #5907) reaches gui_present with the backend
 * told that it is a repeat and smooth motion's show pass aside, and both are put back after it,
 * taken or refused. The stub is gui_present as far as that hand-off goes, its end included. */
static int s_stub_again;                     /* what the backend was last told */
static Sdl3VkShowPass s_stub_show_pass;
static int s_stub_gui_present_result = -1;   /* -1: gui_present is not expected */
static unsigned s_stub_gui_presents;
void sdl3vk_set_present_again(int on) { s_stub_again = on; }
void sdl3vk_set_show_pass(Sdl3VkShowPass pass) { s_stub_show_pass = pass; }
int gui_present(uint32_t address, int format, uint32_t row) {
    if (s_stub_gui_present_result < 0) selftest_unexpected("gui_present");
    assert(address == 0x04088000u && format == 1 && row == 512u);
    assert(s_present_again && s_stub_again && !s_stub_show_pass);
    s_stub_gui_presents++;
    gui_present_end(s_stub_gui_present_result, !s_stub_gui_present_result);
    gui_present_flip(s_stub_gui_present_result);
    return s_stub_gui_present_result;
}

static void selftest_present_again(void) {
    const int on = s_on, sdl3 = s_sdl3, quit = s_quit_requested, ace = g_ace_on;
    AceBetween *const smooth = s_ace_smooth;
    s_on = 1;
    s_sdl3 = 1;
    s_quit_requested = 0;
    g_ace_on = 1;
    s_headless_accept_requested = s_headless_accept_ready = 1;
    s_headless_accept_target = 2u;
    s_last_ns = 7u;
    for (int c = 0; c < 4; c++) {            /* smooth motion off and on, refused and taken */
        s_ace_smooth = c & 2 ? (AceBetween *)&s_stub_held : NULL;
        s_stub_show_pass = c & 2 ? gui_ace_show_pass : NULL;
        const Sdl3VkShowPass pass = s_stub_show_pass;
        s_stub_gui_present_result = c & 1;
        AcePaceStats before, after;
        ace_pace_stats(&before);
        const unsigned calls = s_stub_gui_presents;
        assert(gui_present_again(0x04088000u, 1, 512u) == (c & 1));
        assert(s_stub_gui_presents == calls + 1u);
        assert(!s_present_again && !s_stub_again && s_stub_show_pass == pass);
        ace_pace_stats(&after);              /* a flip's present would be counted here */
        assert(!memcmp(before.kind, after.kind, sizeof before.kind));
        /* Nor is it a frame of the acceptance checkpoint's, and it keeps no pace. */
        assert(s_headless_accept_presented == 0u && !s_headless_accept_complete && s_last_ns == 7u);
    }
    /* The title's own pictures are, taken ones only. */
    s_stub_paced_by[0] = 1;
    gui_present_flip(0);
    assert(s_headless_accept_presented == 0u && s_last_ns != 7u);
    gui_present_flip(1);
    assert(s_headless_accept_presented == 1u && !s_headless_accept_complete);
    gui_present_flip(1);
    assert(s_headless_accept_presented == 2u && s_headless_accept_complete);
    s_stub_paced_by[0] = 0;
    s_headless_accept_requested = s_headless_accept_ready = s_headless_accept_complete = 0;
    s_headless_accept_target = s_headless_accept_presented = 0u;

    /* It would answer an armed capture with a picture that is no frame of the title's. After a
     * quit, or without the window that draws dialogs, nothing is presented either. */
    s_stub_gui_present_result = -1;
    s_stub_capture_armed = 1;
    assert(gui_present_again(0x04088000u, 1, 512u) == 0);
    s_stub_capture_armed = 0;
    s_quit_requested = 1;
    assert(gui_present_again(0x04088000u, 1, 512u) == 0);
    s_quit_requested = 0;
    s_sdl3 = 0;
    assert(gui_present_again(0x04088000u, 1, 512u) == 0);
    s_sdl3 = 1;
    s_on = 0;
    assert(gui_present_again(0x04088000u, 1, 512u) == 0);
    s_on = on;
    s_sdl3 = sdl3;
    s_quit_requested = quit;
    s_ace_smooth = smooth;
    g_ace_on = ace;
    s_stub_show_pass = NULL;
}

/* The game's sample reads the host's stick dead zone with the stick: the larger of the active
 * input profile's X and Y deadzone_inner in centred counts (ace_stick_host_counts), 0 with no
 * profile. */
static void selftest_stick_dead_zone_from_profile(void) {
    static NkInputProfile prof;
    const int sdl3 = s_sdl3;
    s_sdl3 = 1;
    memset(&prof, 0, sizeof(prof));
    s_stub_profile = NULL;
    (void)selftest_game_sample();
    assert(gui_stick_dead_zone() == 0);
    prof.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 7849;   /* the default profile's */
    prof.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner = 7849;
    s_stub_profile = &prof;
    (void)selftest_game_sample();
    assert(gui_stick_dead_zone() == 30);
    prof.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner = 0;
    prof.axes[NK_PSP_AXIS_ANALOG_Y].deadzone_inner = 25700;  /* the larger axis, for both */
    (void)selftest_game_sample();
    assert(gui_stick_dead_zone() == 100);
    s_stub_profile = NULL;
    (void)selftest_game_sample();
    assert(gui_stick_dead_zone() == 0);
    s_sdl3 = sdl3;
}

/* #5040: the picture shape on the launch line reaches the wings. The real gui_wide_init reads it
 * from the effective Ace settings and each present's gui_wide_update hands it on. The renderer
 * is stubbed: its wing rule answers with a width of its own for each shape. */
static int s_stub_wide_window_known;
static int s_stub_wide_shape, s_stub_wide_w, s_stub_wide_h;   /* what the wing rule was asked */
static unsigned s_stub_wide_wing_sets;
static int s_stub_wide_wing;
static uint32_t s_stub_wide_shown_fb;

int sdl3vk_window_pixel_size(int *w, int *h) {
    if (!s_stub_wide_window_known) return 0;
    *w = 2000;
    *h = 1000;
    return 1;
}
int ge_wide_wing_for_shape(int shape, int window_w, int window_h) {
    s_stub_wide_shape = shape;
    s_stub_wide_w = window_w;
    s_stub_wide_h = window_h;
    return 100 + 4 * shape;
}
int ge_wide_set_wing(int wing) {
    s_stub_wide_wing_sets++;
    s_stub_wide_wing = wing;
    return wing;
}
void ge_wide_set_cull(int on) { (void)on; }
unsigned long ge_wide_cull_calls(void) { return 0; }
unsigned long ge_wide_cull_untracked(void) { return 0; }
void ge_wide_note_display(uint32_t fb_addr) { s_stub_wide_shown_fb = fb_addr; }

static void selftest_picture_shape_reaches_the_wings(void) {
    static const struct { const char *name; int shape; } shapes[] = {
        { "adaptive", ACE_WIDE_SHAPE_ADAPTIVE }, { "16:9", ACE_WIDE_SHAPE_16_9 },
        { "21:9", ACE_WIDE_SHAPE_21_9 }, { "32:9", ACE_WIDE_SHAPE_32_9 },
    };
    char line[160];
    for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        const int adaptive = shapes[i].shape == ACE_WIDE_SHAPE_ADAPTIVE;
        (void)snprintf(line, sizeof(line), "v1;af=0;text=off;readout=off;notice=off;wide=fill;"
                       "wideshape=%s;smooth=off;sas=off;tess=off;twin=off", shapes[i].name);
        assert(ace_init_spec(line, NULL));
        gui_wide_init();
        /* A window whose size is known: the shape and that size reach the wing rule, and the
         * width it gives is set. */
        s_stub_wide_window_known = 1;
        s_stub_wide_shape = -1;
        s_stub_wide_wing_sets = 0;
        gui_wide_update(0x44000u + (uint32_t)i);
        assert(s_stub_wide_shape == shapes[i].shape);
        assert(!adaptive || (s_stub_wide_w == 2000 && s_stub_wide_h == 1000));
        assert(s_stub_wide_wing_sets == 1u && s_stub_wide_wing == 100 + 4 * shapes[i].shape);
        assert(s_stub_wide_shown_fb == 0x44000u + (uint32_t)i);
        /* No size to follow: Adaptive leaves the wings alone, a chosen shape needs none. */
        s_stub_wide_window_known = 0;
        gui_wide_update(0x44000u);
        assert(s_stub_wide_wing_sets == (adaptive ? 1u : 2u));
        gui_wide_release();
        assert(s_stub_wide_wing == 0);
    }
    /* Fill off: a present asks for no wings. */
    assert(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=off;sas=off;"
                         "tess=off;twin=off", NULL));
    gui_wide_init();
    s_stub_wide_window_known = 1;
    s_stub_wide_wing_sets = 0;
    gui_wide_update(0x44000u);
    assert(s_stub_wide_wing_sets == 0u);
    gui_wide_release();
    s_stub_wide_window_known = 0;
    g_ace_on = 0;
}

/* ---- the pause loop (gui_pause_frame, #5042) ------------------------------------------------
 * The real enter, input claim, frame and leave run on a clock of the test's own. Stubbed are the
 * presenter, whose wait for events moves that clock and whose poll hands the events that have come
 * to the claim; the drawing; and the pages, which ask for two frames as they open, as
 * overlay_host.c's do, and repeat a held Down 400 ms after its press and every 100 ms from then. */
enum { PAUSE_TEST_EVENTS = 8 };
typedef enum { PAUSE_TEST_TIMED, PAUSE_TEST_FALLBACK } PauseTestMode;
static PauseTestMode s_pause_test_mode;
/* The fallback tests use the same presenter and overlay stand-ins with different answers. */
static struct {
    Sdl3VkInputSink sink;
    void *sink_user;
    int layers_offered, extent, extent_after_present;
    int layers_result, one_result;
    int menu_draws, plain_draws;
    int play_paused, page_open;
    bool confirm_east;
    uint64_t now;
    unsigned layers, ones, menus, plains;
    uint8_t shown[4];
} s_pf;
static struct {
    uint64_t now;
    uint64_t run_end;        /* pause_test_run's: a wait ends there too */
    uint64_t period;
    Sdl3VkInputSink sink;
    void *sink_user;
    struct { uint64_t at; SDL_Event ev; } events[PAUSE_TEST_EVENTS];
    int event_count;
    int play_paused;         /* sdl3vk_set_play_paused's last word */
    int minimized;
    int extent;              /* sdl3vk_overlay_extent's answer */
    uint64_t generation;     /* the swapchain's */
    int present_result;
    int compose_fails;       /* the next compositions that fail */
    int compose_acts;        /* the next ones whose choice changes the menu again (gui_pause_act) */
    unsigned passes;         /* pause_test_run's, in its last run */
    uint64_t first_present;  /* when that run presented first and last */
    uint64_t last_present;
    unsigned presents;       /* asked for */
    unsigned base_uploads;   /* of those, with a new base layer */
    unsigned composes;
    unsigned long long saved;
    bool reduce_motion;
    int page_open;
    int page_frames;
    int moving_frames;       /* a transition's frames still to draw */
    int held;
    double repeat_at;
    unsigned repeats;        /* moves the held direction made */
    uint64_t repeat_ns[32];
} s_pt;

static uint64_t pause_test_now_ns(void) {
    return s_pause_test_mode == PAUSE_TEST_FALLBACK ? (s_pf.now += 1000u) : s_pt.now;
}
NkOverlayScreen nk_overlay_host_screen(const NkOverlayHost *host) {
    (void)host;
    return NK_OVERLAY_SCREEN_SETTINGS;
}
void gegpu_texdump_status(unsigned long long *saved, unsigned long long *changing, const char **stopped) {
    *saved = s_pt.saved;
    *changing = 0;
    *stopped = NULL;
}
static const char *pause_test_ui_root(char *out, size_t cap) { (void)out; (void)cap; return NULL; }
static int pause_test_freeze(void) { return 0; }
static int pause_test_stop_requested(void) { return 0; }
static void pause_test_play_paused(int paused) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) s_pf.play_paused = paused;
    else s_pt.play_paused = paused;
}
void sdl3vk_overlay_release(void) {}
int sdl3vk_window_minimized(void) { return s_pause_test_mode == PAUSE_TEST_FALLBACK ? 0 : s_pt.minimized; }
uint64_t sdl3vk_display_period_ns(void) { return s_pause_test_mode == PAUSE_TEST_FALLBACK ? 1000u : s_pt.period; }
uint64_t sdl3vk_swapchain_generation(void) { return s_pt.generation; }
void sdl3vk_set_input_claim(Sdl3VkInputSink sink, void *user) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        s_pf.sink = sink;
        s_pf.sink_user = user;
        return;
    }
    s_pt.sink = sink;
    s_pt.sink_user = user;
}
/* Keys waiting for the next poll, which hands them out as sdl3vk's does: to the keyboard while the
 * text input is claimed, and to the game's buttons (START for each) when it is not. */
static int s_stub_waiting_keys[4];
static int s_stub_waiting_key_count;
static int s_stub_input_claimed;
void sdl3vk_wait_events(uint32_t timeout_ms) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        assert(s_pause_open);
        return;
    }
    if (!s_pt.sink) selftest_unexpected("sdl3vk_wait_events");   /* only the pause menu waits */
    uint64_t until = s_pt.now + timeout_ms * SELFTEST_MS_NS;
    /* The scheduler looks for a stop between two frames, so no wait is long. */
    assert(timeout_ms >= 1u && timeout_ms <= 100u);
    if (s_pt.event_count && s_pt.events[0].at < until) until = s_pt.events[0].at;
    if (until > s_pt.run_end) until = s_pt.run_end;
    if (until > s_pt.now) s_pt.now = until;
}
int sdl3vk_poll(void) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) return 1;
    while (s_pt.event_count && s_pt.events[0].at <= s_pt.now) {
        SDL_Event ev = s_pt.events[0].ev;
        s_pt.event_count--;
        memmove(&s_pt.events[0], &s_pt.events[1],
                (size_t)s_pt.event_count * sizeof(s_pt.events[0]));
        s_pt.sink(&ev, s_pt.sink_user);
    }
    for (int i = 0; i < s_stub_waiting_key_count; i++) {
        if (s_stub_text_claim)
            s_stub_keys[s_stub_key_count++] = (Sdl3VkKeyEvent){ s_stub_waiting_keys[i], 0u, 0 };
        else if (!s_stub_input_claimed)
            s_stub_pulse |= 0x8u;
    }
    s_stub_waiting_key_count = 0;
    return 1;
}
int sdl3vk_overlay_extent(int *w, int *h, int *rgba) {
    *w = s_pause_test_mode == PAUSE_TEST_FALLBACK ? 8 : 64;
    *h = s_pause_test_mode == PAUSE_TEST_FALLBACK ? 4 : 32;
    *rgba = 1;
    return s_pause_test_mode == PAUSE_TEST_FALLBACK ? s_pf.extent : s_pt.extent;
}
int sdl3vk_present_overlay_layers(const void *base_px, int base_pitch, const void *menu_px,
                                  int menu_pitch, int w, int h) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        (void)base_px; (void)base_pitch; (void)menu_px; (void)menu_pitch; (void)w; (void)h;
        s_pf.layers++;
        if (s_pf.layers_result < 0) s_pf.extent = s_pf.extent_after_present;
        return s_pf.layers_result;
    }
    (void)base_pitch;
    (void)menu_pitch;
    assert(menu_px && w > 0 && h > 0);
    s_pt.presents++;
    if (!s_pt.first_present) s_pt.first_present = s_pt.now;
    s_pt.last_present = s_pt.now;
    s_pt.base_uploads += base_px != NULL;
    return s_pt.present_result;
}
int sdl3vk_overlay_layers_supported(void) {
    return s_pause_test_mode == PAUSE_TEST_FALLBACK ? s_pf.layers_offered : 1;
}
int sdl3vk_present_overlay_scaled(const void *px, int pitch, int w, int h) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        assert(!px || (w == 8 && h == 4 && pitch >= 32));
        s_pf.ones++;
        if (px && s_pf.one_result == 1) memcpy(s_pf.shown, px, sizeof(s_pf.shown));
        return s_pf.one_result;
    }
    (void)pitch; (void)w; (void)h;
    s_pt.presents++;
    if (!s_pt.first_present) s_pt.first_present = s_pt.now;
    s_pt.last_present = s_pt.now;
    s_pt.base_uploads += px != NULL && s_pause_base_upload;
    return s_pt.present_result;
}
bool nk_overlay_confirm_east(void) {
    return s_pause_test_mode == PAUSE_TEST_FALLBACK && s_pf.confirm_east;
}

static bool pause_test_wake(double now_s, double *at_s) {
    if (s_pt.page_frames < 2 || s_pt.moving_frames > 0) {
        *at_s = now_s;
        return true;
    }
    if (s_pt.held) *at_s = s_pt.repeat_at;
    return s_pt.held != 0;
}
NkOverlayHost *nk_overlay_host_create(const char *ui_root, char *error, size_t error_size) {
    (void)ui_root;
    (void)error;
    (void)error_size;
    return s_pause_test_mode == PAUSE_TEST_FALLBACK ? (NkOverlayHost *)&s_pf : (NkOverlayHost *)&s_pt;
}
void nk_overlay_host_open(NkOverlayHost *host, NkOverlayOpenReason reason, uint32_t pad_in_use) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        (void)reason; (void)pad_in_use;
        s_pf.page_open = host != NULL;
        return;
    }
    s_stub_menu_opens++;
    s_stub_menu_reason = reason;
    s_stub_menu_pad = pad_in_use;
    s_stub_menu_touches = 0u;   /* opening starts the menu's input afresh */
    s_pt.page_open = host != NULL;
    s_pt.page_frames = 0;
}
void nk_overlay_host_close(NkOverlayHost *host) {
    (void)host;
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) s_pf.page_open = 0;
    else s_pt.page_open = 0;
}
void nk_overlay_host_unbind(NkOverlayHost *host) { (void)host; }
bool nk_overlay_host_is_open(const NkOverlayHost *host) {
    return host && (s_pause_test_mode == PAUSE_TEST_FALLBACK ? s_pf.page_open : s_pt.page_open);
}
bool nk_overlay_host_next_wake(const NkOverlayHost *host, double now_s, double *at_s) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) return false;
    return nk_overlay_host_is_open(host) && pause_test_wake(now_s, at_s);
}
bool nk_overlay_host_due(const NkOverlayHost *host, double now_s) {
    double at = 0.0;
    return nk_overlay_host_next_wake(host, now_s, &at) && now_s >= at;
}
bool nk_overlay_host_event(NkOverlayHost *host, const union SDL_Event *event, uint32_t pad_in_use) {
    (void)host;
    (void)pad_in_use;
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) return true;
    if (event->type != SDL_EVENT_KEY_DOWN && event->type != SDL_EVENT_KEY_UP) return false;
    s_pt.held = event->type == SDL_EVENT_KEY_DOWN && event->key.key == SDLK_DOWN;
    s_pt.repeat_at = (double)s_pt.now / 1e9 + 0.4;
    return event->type == SDL_EVENT_KEY_DOWN;
}

static int pause_test_compose(int w, int h, int rgba) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        (void)rgba;
        s_pf.menus++;
        if (!s_pf.menu_draws) return 0;
        if (!s_pause_surface) {
            s_pause_surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
            s_pause_base = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
            assert(s_pause_surface && s_pause_base);
            s_pause_base_dirty = 1;
        }
        if (s_pause_base_dirty) {
            assert(gui_pause_compose_base(w, h, SDL_PIXELFORMAT_RGBA32, w, h));
            assert(SDL_FillSurfaceRect(s_pause_base, NULL,
                                       SDL_MapSurfaceRGBA(s_pause_base, 0, 0, 200, 255)));
            s_pause_base_dirty = 0;
            s_pause_base_upload = 1;
        }
        return SDL_FillSurfaceRect(s_pause_surface, NULL,
                                   SDL_MapSurfaceRGBA(s_pause_surface, 128, 0, 0, 128));
    }
    (void)rgba;
    if (!s_pause_surface) {
        s_pause_surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
        s_pause_base = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
        assert(s_pause_surface && s_pause_base);
        s_pause_base_dirty = 1;
    }
    if (s_pause_base_dirty) {
        s_pause_base_dirty = 0;
        s_pause_base_upload = 1;
    }
    s_pt.composes++;
    if (s_pt.compose_fails > 0) {
        s_pt.compose_fails--;
        return 0;
    }
    if (s_pt.compose_acts > 0) {
        s_pt.compose_acts--;
        s_pause_dirty = 1;
    }
    if (s_pt.page_frames < 2) s_pt.page_frames++;
    else if (s_pt.moving_frames > 0) s_pt.moving_frames--;
    while (s_pt.held && (double)s_pt.now / 1e9 >= s_pt.repeat_at) {
        assert(s_pt.repeats < sizeof(s_pt.repeat_ns) / sizeof(s_pt.repeat_ns[0]));
        s_pt.repeat_ns[s_pt.repeats++] = s_pt.now;
        s_pt.repeat_at += 0.1;
    }
    return 1;
}

/* Runs the scheduler's pause loop for `ms`; returns the presents it made. */
static unsigned pause_test_run(uint64_t ms) {
    if (s_pause_test_mode == PAUSE_TEST_FALLBACK) {
        /* Each group exercises a newly requested picture. A successful still menu then waits;
         * failed pictures remain owed and are retried by the production loop. */
        s_pause_dirty = 1;
        for (unsigned pass = 1; pass <= ms; pass++) {
            s_pause_next_ns = 0;
            if (gui_pause_frame() == SR_PAUSE_FRAME_RESUME) return pass;
        }
        return 0;
    }
    const unsigned before = s_pt.presents;
    s_pt.passes = 0;
    s_pt.first_present = s_pt.last_present = 0;
    s_pt.run_end = s_pt.now + ms * SELFTEST_MS_NS;
    while (s_pt.now < s_pt.run_end) {
        assert(gui_pause_frame() == SR_PAUSE_FRAME_CONTINUE);
        assert(++s_pt.passes < 100000u);   /* a loop that waits for nothing spins */
    }
    return s_pt.presents - before;
}

static SDL_Event *pause_test_event(uint64_t in_ms, SDL_EventType type) {
    assert(s_pt.event_count < PAUSE_TEST_EVENTS);
    s_pt.events[s_pt.event_count].at = s_pt.now + in_ms * SELFTEST_MS_NS;
    SDL_Event *ev = &s_pt.events[s_pt.event_count++].ev;
    memset(ev, 0, sizeof(*ev));
    ev->type = type;
    return ev;
}

/* Opens the menu afresh and draws its first frames. */
static void pause_test_open(uint64_t period) {
    s_px = s_pause_test_px;
    if (period == 0) {
        s_pause_test_mode = PAUSE_TEST_FALLBACK;
        memset(&s_pf, 0, sizeof(s_pf));
        s_pf.layers_offered = s_pf.extent = s_pf.extent_after_present = 1;
        s_pf.layers_result = s_pf.one_result = 1;
        s_pf.menu_draws = s_pf.plain_draws = 1;
        gui_pause_enter();
        assert(s_pause_open && s_pf.play_paused && s_pf.page_open && s_pf.sink == gui_pause_input);
        return;
    }
    s_pause_test_mode = PAUSE_TEST_TIMED;
    memset(&s_pt, 0, sizeof(s_pt));
    s_stub_sched_pause_source = SR_PAUSE_SRC_USER;
    s_stub_pad_in_use = 0u;
    s_pt.now = SELFTEST_T0_NS;
    s_pt.period = period;
    s_pt.extent = 1;
    s_pt.generation = 7;
    s_pt.present_result = 1;
    gui_pause_enter();
    assert(s_pause_open && s_pt.play_paused && s_pt.sink == gui_pause_input);
    /* The pages lay themselves out on the first frame and navigate from the second. */
    assert(pause_test_run(100) == 2u && s_pt.base_uploads == 1u);
}

static void selftest_pause_loop_presents_only_changes(void) {
    static const uint64_t periods[] = { 8333333ull, 16683333ull };   /* a 120 Hz screen, the PSP's */
    static const SDL_EventType exposing[] = {
        SDL_EVENT_WINDOW_EXPOSED, SDL_EVENT_WINDOW_SHOWN, SDL_EVENT_WINDOW_RESTORED,
        SDL_EVENT_DID_ENTER_FOREGROUND, SDL_EVENT_DISPLAY_ORIENTATION,
    };
    const int sdl3 = s_sdl3;
    s_sdl3 = 1;
    for (size_t p = 0; p < sizeof(periods) / sizeof(periods[0]); p++) {
        const uint64_t period = periods[p];

        /* The 30 seconds in #5042, on the host clock. Polling must not draw a still menu. */
        pause_test_open(period);
        assert(pause_test_run(800) == 0u && s_pt.passes <= 800u / 100u + 1u);
        assert(pause_test_run(30000) == 0u && s_pt.passes <= 302u && s_pt.composes == 2u);
        s_pt.saved++;
        assert(pause_test_run(2000) == 1u);
        s_pt.reduce_motion = true;
        assert(pause_test_run(2000) == 1u);
        /* Those rests are not late frames. */
        assert(s_pause_stats.late == 0u && s_pause_stats.interval_count == 1u);
        gui_pause_leave();

        /* A key is one picture, at once and not at the next refresh or tick. */
        pause_test_open(period);
        pause_test_event(50, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(49) == 0u);
        assert(pause_test_run(2) == 1u);
        assert(pause_test_run(500) == 0u);
        /* An event that changes nothing is no picture. */
        pause_test_event(10, SDL_EVENT_MOUSE_MOTION);
        assert(pause_test_run(100) == 0u);
        gui_pause_leave();

        /* A resize is one picture with a new base; a window that may have lost its picture gets
         * one with the base it has. */
        pause_test_open(period);
        pause_test_event(10, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
        assert(pause_test_run(500) == 1u && s_pt.base_uploads == 2u);
        pause_test_event(10, SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED);
        assert(pause_test_run(500) == 1u && s_pt.base_uploads == 3u);
        pause_test_event(10, SDL_EVENT_WINDOW_SAFE_AREA_CHANGED);
        assert(pause_test_run(500) == 1u && s_pt.base_uploads == 4u);
        for (size_t i = 0; i < sizeof(exposing) / sizeof(exposing[0]); i++) {
            pause_test_event(10, exposing[i]);
            assert(pause_test_run(500) == 1u && s_pt.base_uploads == 4u);
        }
        gui_pause_leave();

        /* A new swapchain has no picture yet: the next pass gives it one. */
        pause_test_open(period);
        assert(pause_test_run(100) == 0u);
        s_pt.generation++;
        s_pause_next_ns = 0;
        assert(pause_test_run(500) == 1u);
        gui_pause_leave();

        /* No picture while minimised. */
        pause_test_open(period);
        s_pt.minimized = 1;
        assert(pause_test_run(3000) == 0u);
        s_pt.minimized = 0;
        pause_test_event(0, SDL_EVENT_WINDOW_RESTORED);
        assert(pause_test_run(500) == 1u);
        gui_pause_leave();

        /* A transition is drawn at the display's rate until it ends: its frames are a period apart,
         * and at most the millisecond more that a wait is rounded up by. */
        pause_test_open(period);
        s_pt.moving_frames = 10;
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(500) == 10u && s_pt.moving_frames == 0);
        assert(s_pt.last_present - s_pt.first_present >= 9u * period);
        assert(s_pt.last_present - s_pt.first_present <= 9u * (period + SELFTEST_MS_NS));
        assert(s_pause_stats.late == 0u && s_pause_stats.interval_count == 1u + 9u);
        gui_pause_leave();

        /* A held direction repeats as often as before: each move is on screen at its time, at most
         * the millisecond late that a wait is rounded up by, and there is no picture between two
         * moves. */
        pause_test_open(period);
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_DOWN;
        const uint64_t pressed = s_pt.events[0].at;
        pause_test_event(1460, SDL_EVENT_KEY_UP)->key.key = SDLK_DOWN;
        assert(pause_test_run(1500) == 1u + 11u && s_pt.repeats == 11u);
        for (unsigned i = 0; i < s_pt.repeats; i++) {
            const uint64_t want = pressed + (400u + 100u * i) * SELFTEST_MS_NS;
            assert(s_pt.repeat_ns[i] + 1000u >= want);
            assert(s_pt.repeat_ns[i] <= want + SELFTEST_MS_NS + 1000u);
        }
        assert(pause_test_run(800) == 0u);
        gui_pause_leave();

        /* A direction let go just before its repeat, with a picture just drawn, is a rest too: the
         * next picture is not a late frame. */
        pause_test_open(period);
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_DOWN;
        pause_test_event(405, SDL_EVENT_WINDOW_EXPOSED);
        pause_test_event(407, SDL_EVENT_KEY_UP)->key.key = SDLK_DOWN;
        pause_test_event(700, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(800) == 3u && s_pt.repeats == 0u);
        assert(s_pause_stats.late == 0u);
        assert(s_pt.passes <= 800u / 100u + 8u);   /* and after the release it waits again */
        gui_pause_leave();

        /* A choice that changes the menu as it is drawn owes one more picture, a period later. */
        pause_test_open(period);
        s_pt.compose_acts = 1;
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(500) == 2u);
        assert(s_pt.last_present - s_pt.first_present >= period);
        assert(s_pt.last_present - s_pt.first_present <= period + SELFTEST_MS_NS);
        gui_pause_leave();

        /* A picture that could not be drawn is owed: drawn again until it can be. */
        pause_test_open(period);
        s_pt.compose_fails = 3;
        const unsigned composes = s_pt.composes;
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(500) == 1u && s_pt.composes == composes + 4u);
        gui_pause_leave();

        /* A busy display needs the same picture again, with both layers still owed. */
        pause_test_open(period);
        s_pt.present_result = SDL3VK_OVERLAY_BUSY;
        pause_test_event(10, SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED);
        const unsigned busy = pause_test_run(200);
        assert(busy > 1u && busy <= 200u * SELFTEST_MS_NS / period + 1u);
        s_pt.present_result = 1;
        assert(pause_test_run(200) == 1u && s_pt.composes == 3u && s_pt.base_uploads == busy + 2u);
        gui_pause_leave();

        /* A picture that did not reach the screen is owed at the display's rate. Recover before
         * the fallback's five failed pictures end the pause. */
        pause_test_open(period);
        s_pt.present_result = -1;
        pause_test_event(10, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        const unsigned tries = pause_test_run(10u + 2u * ((period + SELFTEST_MS_NS - 1u) / SELFTEST_MS_NS));
        assert(tries >= 3u && tries <= 4u && s_pause_failed < PAUSE_SHOW_TRIES);
        s_pt.present_result = 1;
        assert(pause_test_run(500) == 1u);
        /* Composed for another extent: composed again, base and all. */
        s_pt.present_result = 2;
        const unsigned bases = s_pt.base_uploads;
        pause_test_event(0, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(gui_pause_frame() == SR_PAUSE_FRAME_CONTINUE);
        s_pt.present_result = 1;
        const unsigned after_extent = pause_test_run(500);
        /* One-image fallback composes the base into the image on both the changed-extent pass
         * and its retry; the layered presenter uploads it only on the retry. */
        assert(after_extent == 1u && s_pt.base_uploads == bases + 2u && s_pause_one_image);
        /* No image can be shown for a while: the picture is shown once one can. */
        s_pt.extent = 0;
        pause_test_event(0, SDL_EVENT_KEY_DOWN)->key.key = SDLK_RETURN;
        assert(pause_test_run(300) == 0u);
        s_pt.extent = 1;
        assert(pause_test_run(500) == 1u);
        gui_pause_leave();
        assert(!s_pause_open && !s_pt.play_paused && s_pt.sink == NULL);
    }
    s_pause_host = NULL;
    s_pause_host_tried = 0;
    s_sdl3 = sdl3;
}

/* ---- a held frame the display could not take (SDL3VK_PRESENT_DISPLAY_BUSY) ---------------
 * A 30 FPS title with smooth motion, run through the production show pass (gui_ace_show_pass),
 * its present's outcome (gui_ace_show_done), gui_present's busy and Ace steps (gui_present_busy,
 * gui_ace_presented) and the VBLANK's held present (gui_ace_vblank). Stubbed are the renderer and
 * the presenter. The renderer is a fake AceBetween that keeps the two newest frames and measures
 * each in-between it makes. Images are names: real frame n is BUSY_IMG_FRAME + n, the in-between
 * that leads to it BUSY_IMG_BETWEEN + n, so the presenter can tell what reached the screen. The
 * presenter stands in for present_common: a busy display returns before the show pass, a present
 * may be made to fail after its submission (an out-of-date swapchain), and each present's slot
 * wait has seen only the submission SDL3VK_PRESENT_FRAMES back finished, the least the real one
 * guarantees. A failed GPU present is retried by the CPU path, as gegpu_present's TARGET_FAILED
 * is in gui_present. `reflip`: the title flips each frame twice, so the second flip's own present
 * is the held one. */
enum { BUSY_FRAMES = 240, BUSY_FB = 0x44000, BUSY_IMG_FRAME = 0x10000, BUSY_IMG_BETWEEN = 0x20000 };
#define BUSY_NO_FAIL 0xFFFFFFFFu
typedef struct {
    int real[BUSY_FRAMES];      /* times the frame's own picture reached the screen */
    uint32_t real_at[BUSY_FRAMES]; /* the VBLANK it first did in */
    uint64_t field[BUSY_FRAMES]; /* the keyboard request on each real picture, zero for none */
    int between[BUSY_FRAMES];   /* times its in-between did */
    AceRate rate[BUSY_FRAMES];  /* the detector's class at the frame's flip */
    int order_ok;               /* real pictures reached the screen in the game's order */
    int last_real;
    int (*busy_at)(uint32_t);   /* the display cannot take a present at that VBLANK */
    uint32_t vcount;            /* the VBLANK the presents are made in */
    uint32_t fail_vcount;       /* the first presents made in it fail after their submission */
    int fails;                  /* how many */
    uint64_t submitted;         /* present submissions made */
    unsigned keeps;             /* pictures the recording was told to keep (sr_videorec_frame_keep) */
    int gaps;                   /* in-betweens made of two frames that are not consecutive */
} BusyRun;

static BusyRun *s_busy;
/* The first present made in this VBLANK fails before its submission (a capture buffer that cannot
 * be made): the show pass ran, but its commands never reach the GPU. */
static uint32_t s_busy_unsubmitted_vcount = BUSY_NO_FAIL;

static struct {
    int have_new, have_old;     /* the frames the pass keeps, by number */
    int newest, older;
    int size_failed;
    float last_position;
    uint64_t serial;            /* in-betweens made */
    uint64_t submission[ACE_SMOOTH_MOTION_RING];  /* the submission carrying each one's measurement */
    uint64_t completed;         /* what sdl3vk_present_completed reports */
    uint64_t lost;              /* the one measurement that cannot be read; 0 for none */
} s_stub_smooth;

static VkImage busy_image(int base, int n) { return (VkImage)(uintptr_t)(unsigned)(base + n); }

VkImage ace_smooth_held(AceBetween *s, VkCommandBuffer cmd) {
    (void)s; (void)cmd;
    return s_stub_smooth.have_new ? busy_image(BUSY_IMG_FRAME, s_stub_smooth.newest) : VK_NULL_HANDLE;
}

VkImage ace_smooth_previous(AceBetween *s, VkCommandBuffer cmd) {
    (void)s; (void)cmd;
    return s_stub_smooth.have_old ? busy_image(BUSY_IMG_FRAME, s_stub_smooth.older) : VK_NULL_HANDLE;
}

void ace_smooth_unrecord(AceBetween *s) {
    (void)s;
    if (!s_stub_smooth.have_old) return;
    s_stub_smooth.newest = s_stub_smooth.older;
    s_stub_smooth.have_old = 0;
}

/* The pass's frames as they were at the show pass's start, as ace_smooth.c keeps them. */
static struct { int valid, have_new, have_old, newest, older; uint64_t serial; } s_stub_undo;
static unsigned s_stub_discards;
void ace_smooth_begin(AceBetween *s) {
    (void)s;
    s_stub_undo.valid = 1;
    s_stub_undo.have_new = s_stub_smooth.have_new;
    s_stub_undo.have_old = s_stub_smooth.have_old;
    s_stub_undo.newest = s_stub_smooth.newest;
    s_stub_undo.older = s_stub_smooth.older;
    s_stub_undo.serial = s_stub_smooth.serial;
}
void ace_smooth_discard(AceBetween *s) {
    (void)s;
    if (!s_stub_undo.valid) return;
    s_stub_undo.valid = 0;
    s_stub_discards++;
    s_stub_smooth.have_new = s_stub_undo.have_new;
    s_stub_smooth.have_old = s_stub_undo.have_old;
    s_stub_smooth.newest = s_stub_undo.newest;
    s_stub_smooth.older = s_stub_undo.older;
    s_stub_smooth.serial = s_stub_undo.serial;
}

/* A failed present is an out-of-date swapchain, unless a run makes the renderer terminal. */
static int s_stub_terminal;
int sdl3vk_renderer_terminal(void) { return s_stub_terminal; }
/* A terminal renderer whose graphics may be made again (#5857), and what the restart then does: 1
 * made again, 0 the window was closed, -1 given up. It counts the holds of the guest's time that
 * are open while it runs. */
static int s_stub_device_lost, s_stub_restart_result = -1, s_stub_pump_holds, s_stub_restart_held;
static unsigned s_stub_restarts;
int sdl3vk_device_lost(void) { return s_stub_terminal && s_stub_device_lost; }
unsigned sdl3vk_device_losses(void) { return s_stub_restarts + 1u; }
static int s_stub_pump_depth;
void sched_host_pump_enter(void) { s_stub_pump_depth++; }
void sched_host_pump_held(void) { if (s_stub_pump_depth) s_stub_pump_holds = 1; }
void sched_host_pump_leave(void) { if (--s_stub_pump_depth == 0) s_stub_pump_holds = 0; }
static int gui_graphics_make_again(void) {
    s_stub_restarts++;
    s_stub_restart_held = s_stub_pump_holds;
    if (s_stub_restart_result == 1) s_stub_terminal = 0;
    if (s_stub_restart_result != 0) s_stub_device_lost = 0;
    return s_stub_restart_result;
}
/* A terminal renderer whose cause is the display (#4545), when a run sets it. */
static int s_stub_display_unsupported;
int sdl3vk_display_unsupported(void) { return s_stub_display_unsupported; }
/* A terminal renderer whose display's format list would not hold still (#4545). */
static int s_stub_display_unsettled;
int sdl3vk_display_unsettled(void) { return s_stub_display_unsettled; }
int sdl3vk_start_closed(void) { return 0; }

void ace_smooth_size(const AceBetween *s, int *w, int *h) {
    (void)s;
    if (w) *w = s_stub_smooth.size_failed ? 0 : PSP_W;
    if (h) *h = s_stub_smooth.size_failed ? 0 : PSP_H;
}

VkImage ace_smooth_record_aux(AceBetween *s, VkCommandBuffer cmd, VkImage src, int w, int h, int between,
                              const AceSmoothAux *aux) {
    (void)s; (void)cmd; (void)w; (void)h; (void)aux;
    const int had = s_stub_smooth.have_new;
    s_stub_smooth.older = s_stub_smooth.newest;
    s_stub_smooth.have_old = had;
    s_stub_smooth.newest = (int)(uintptr_t)src - BUSY_IMG_FRAME;
    s_stub_smooth.have_new = 1;
    s_stub_smooth.last_position = 0;
    if (!between || !had) return VK_NULL_HANDLE;
    if (s_busy && s_stub_smooth.newest != s_stub_smooth.older + 1) s_busy->gaps++;
    s_stub_smooth.serial++;
    s_stub_smooth.submission[s_stub_smooth.serial % ACE_SMOOTH_MOTION_RING] = 0;   /* not submitted yet */
    return busy_image(BUSY_IMG_BETWEEN, s_stub_smooth.newest);
}

VkImage ace_smooth_compose(AceBetween *s, VkCommandBuffer cmd, float at) {
    (void)s; (void)cmd;
    assert(at > 0 && at < 1);
    if (!s_stub_smooth.have_old) return VK_NULL_HANDLE;
    assert(s_stub_smooth.newest == s_stub_smooth.older + 1);
    /* Counts alone would accept a presenter that always asked for the midpoint. */
    assert(at > s_stub_smooth.last_position);
    s_stub_smooth.last_position = at;
    s_stub_smooth.serial++;
    return busy_image(BUSY_IMG_BETWEEN, s_stub_smooth.newest);
}

void ace_smooth_aux_stats(const AceBetween *s, AceSmoothAuxStats *out) { (void)s; (void)out; }
uint64_t ace_smooth_between_serial(const AceBetween *s) { (void)s; return s_stub_smooth.serial; }
const AceSmoothAux *ace_hud_take(VkImage src) { (void)src; return NULL; }
void ace_hud_stats(AceSmoothAuxStats *out) { (void)out; }
uint64_t sdl3vk_present_completed(void) { return s_stub_smooth.completed; }
/* The window shows nothing at the present's VBLANK, when a run sets it. */
static int (*s_stub_unseen_at)(uint32_t v);
int sdl3vk_present_unseen(void) { return s_stub_unseen_at && s_busy && s_stub_unseen_at(s_busy->vcount); }
static uint64_t s_stub_gpu_ns;   /* what each in-between took the graphics chip; 0: no timestamps */
/* The GPU's backlog at the present's VBLANK, when a run sets one. */
static int (*s_stub_backlog_at)(uint32_t v);
int sdl3vk_present_backlog(void) { return s_stub_backlog_at && s_busy ? s_stub_backlog_at(s_busy->vcount) : 0; }
static void selftest_frame_keep(void) { if (s_busy) s_busy->keeps++; }

/* A record read before the presenter saw its submission finish may be torn: that fails the test.
 * One the ring no longer holds is refused, as ace_smooth.c refuses it. */
int ace_smooth_motion(const AceBetween *s, uint64_t serial, AceSmoothMotion *out) {
    (void)s;
    const uint64_t submission = s_stub_smooth.submission[serial % ACE_SMOOTH_MOTION_RING];
    if (serial + ACE_SMOOTH_MOTION_RING <= s_stub_smooth.serial) return 0;
    if (!submission || submission > s_stub_smooth.completed)
        selftest_unexpected("ace_smooth_motion before its submission finished");
    if (serial == s_stub_smooth.lost) return 0;
    memset(out, 0, sizeof(*out));
    out->moving = 100u;
    out->sum_old = 300u;
    out->sum_new = 300u;
    out->gpu_ns = s_stub_gpu_ns;
    return 1;
}

static void busy_run_shown(BusyRun *r, VkImage image, const OskHitMap *keyboard) {
    const int name = (int)(uintptr_t)image;
    if (name >= BUSY_IMG_BETWEEN) {
        assert(g_ace_frame_caption == (uint64_t)(BUSY_IMG_FRAME + s_stub_smooth.older));
        assert(!keyboard);
        r->between[name - BUSY_IMG_BETWEEN]++;
        return;
    }
    const int frame = name - BUSY_IMG_FRAME;
    assert(g_ace_frame_caption == (uintptr_t)image);
    if (frame < r->last_real) r->order_ok = 0;
    r->last_real = frame;
    if (!r->real[frame]) r->real_at[frame] = r->vcount;
    r->real[frame]++;
    if (keyboard) {
        assert(osk_hit_cell(keyboard, frame, 0) == 10);
        r->field[frame] = keyboard->field;
    }
}

/* present_common, as far as the show pass sees it. */
static int busy_present(VkImage src) {
    BusyRun *r = s_busy;
    if (r->busy_at(r->vcount)) return SDL3VK_PRESENT_DISPLAY_BUSY;
    int result = 1;
    if (r->vcount == r->fail_vcount && r->fails > 0) {
        r->fails--;
        result = -1;
    }
    const uint64_t next = r->submitted + 1u;
    if (next > SDL3VK_PRESENT_FRAMES) s_stub_smooth.completed = next - SDL3VK_PRESENT_FRAMES;
    const uint64_t made = s_stub_smooth.serial;
    int w = PSP_W, h = PSP_H;
    /* Like the CPU painter, reuse the same map for successive uploads. */
    static OskHitMap upload;
    const OskHitMap *keyboard = NULL;
    if (src && (s_stub_painted_keys || (s_stub_osk_active && !s_stub_gpu_keyboard))) {
        const int n = (int)(uintptr_t)src - BUSY_IMG_FRAME;
        upload.field = (uint64_t)n + 1u;
        upload.cell[10][0] = n;
        upload.cell[10][2] = n + 1;
        upload.cell[10][3] = 1;
        keyboard = &upload;
    }
    g_ace_frame_caption = (uintptr_t)src;   /* distinct tag for each real picture */
    VkImage alt = (VkImage)gui_ace_show_pass((void *)&s_stub_held, (void *)src, &w, &h, &keyboard);
    VkImage shown = alt ? alt : src;
    uint64_t submission = 0;
    if (!shown) {
        result = -1;                    /* nothing to show: nothing is submitted */
    } else if (r->vcount == s_busy_unsubmitted_vcount) {
        s_busy_unsubmitted_vcount = BUSY_NO_FAIL;
        result = -1;                    /* failed after the show pass, before the submission */
    } else {
        submission = ++r->submitted;
        if (s_stub_smooth.serial != made)
            s_stub_smooth.submission[s_stub_smooth.serial % ACE_SMOOTH_MOTION_RING] = submission;
        if (result == 1) busy_run_shown(r, shown, keyboard);
    }
    gui_ace_show_done(result, submission);
    return result;
}

/* A flip's gui_present: the GPU present (gegpu_present turns a failed one into TARGET_FAILED),
 * the CPU present of the same frame when that one says to try it, then gui_present's own end. */
static void busy_flip(int frame) {
    const int gpu = busy_present(busy_image(BUSY_IMG_FRAME, frame));
    const int res = gpu == 1 ? GEGPU_PRESENT_SHOWN
                  : gpu == SDL3VK_PRESENT_DISPLAY_BUSY ? GEGPU_PRESENT_DISPLAY_BUSY : GEGPU_PRESENT_TARGET_FAILED;
    const int gpu_action = gui_gpu_result_action(res);
    int cpu_result = GUI_CPU_NOT_RUN;
    if (gpu_action == GUI_GPU_TRY_CPU) cpu_result = busy_present(busy_image(BUSY_IMG_FRAME, frame));
    gui_ace_presented(gpu_action == GUI_GPU_SHOWN || cpu_result == 1, gui_present_busy(gpu_action, cpu_result));
}

/* When the title flips. `gap`: the VBLANKs from the frame before to each frame, one or more;
 * two throughout is a steady 30 FPS. `flip_after`: a flip reaches the display after its
 * VBLANK's held present (one that takes effect at once, later in the frame); otherwise before
 * it, as a flip latched for the VBLANK does (hle_display.c). `early`: that frame's present comes
 * more than half a period ahead of its output slot, so gui_present's slot rule drops it; -1 for
 * none. */
typedef struct {
    uint8_t gap[BUSY_FRAMES];
    int flip_after;
    int early;
    uint32_t keyboard_at, keyboard_end; /* VBLANKs with software keys, if keyboard_at is set */
} BusyCadence;

/* 30 FPS, except that the intervals of frames `from` to `to` - 1 repeat `pattern`. */
static void busy_cadence(BusyCadence *c, int from, int to, const uint8_t *pattern, int count, int flip_after) {
    for (int n = 0; n < BUSY_FRAMES; n++)
        c->gap[n] = n >= from && n < to ? pattern[(n - from) % count] : 2u;
    c->flip_after = flip_after;
    c->early = -1;
    c->keyboard_at = c->keyboard_end = 0;
}

/* The VBLANK of frame n's flip. */
static uint32_t busy_vcount(const BusyCadence *c, int n) {
    uint32_t v = 0;
    for (int i = 1; i <= n; i++) v += c->gap[i];
    return v;
}

static void busy_set_vcount(BusyRun *r, const BusyCadence *c, uint32_t v) {
    r->vcount = v;
    if (c->keyboard_at) s_stub_osk_active = v >= c->keyboard_at && v < c->keyboard_end;
}

static void busy_run_cadence(BusyRun *r, int reflip, const BusyCadence *c, int (*busy_at)(uint32_t),
                             uint32_t fail_vcount, int fails, uint64_t lost) {
    memset(r, 0, sizeof(*r));
    r->order_ok = 1;
    r->last_real = -1;
    r->busy_at = busy_at;
    r->fail_vcount = fail_vcount;
    r->fails = fails;
    assert(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;smooth=x2;sas=off;tess=off;twin=off", NULL));
    s_on = 1; s_sdl3 = 1; s_offscreen = 0; s_quit_requested = 0;
    s_ace_smooth = (AceBetween *)&s_stub_held;
    memset(&s_stub_smooth, 0, sizeof(s_stub_smooth));
    s_stub_smooth.lost = lost;
    ace_motion_queue_reset(&s_ace_motion_queue);
    s_ace_show_pending = ACE_SHOW_REAL;
    s_ace_held_keyboard = NULL;
    s_busy = r;
    s_stub_presenter = busy_present;
    selftest_reset_slots(NULL);
    uint64_t now = 1000000u;
    uint32_t v = 0;
    for (int n = 0; n < BUSY_FRAMES; n++) {
        busy_set_vcount(r, c, v);
        if (s_stub_backlog_at) ace_note_display_vblank(1, 1);
        if (c->flip_after) gui_ace_vblank(v);
        ace_note_target_draw(BUSY_FB);
        (void)ace_flip(BUSY_FB, 512u * 272u * 4u, v, now);
        r->rate[n] = ace_rate_stable();
        /* gui_present asks its slot rule before it presents anything. */
        if (present_slot_due_at(n == c->early ? now - PSP_SCANOUT_PERIOD_NS / 2u - 1u : now)) busy_flip(n);
        if (!c->flip_after) gui_ace_vblank(v);
        now += PSP_SCANOUT_PERIOD_NS;
        v++;
        /* The VBLANKs before the next frame's: the held present, and nothing after it. A title
         * that flips each frame twice flips it again in the first. */
        const uint32_t next = n + 1 < BUSY_FRAMES ? c->gap[n + 1] : 2u;
        for (uint32_t k = 1; k < next; k++) {
            busy_set_vcount(r, c, v);
            if (s_stub_backlog_at) ace_note_display_vblank(1, 1);
            if (reflip && k == 1) {
                (void)ace_flip(BUSY_FB, 512u * 272u * 4u, v, now);
                if (present_slot_due_at(now)) busy_flip(n);
            }
            gui_ace_vblank(v);
            now += PSP_SCANOUT_PERIOD_NS;
            v++;
        }
    }
    s_stub_presenter = NULL;
    s_busy = NULL;
}

static void busy_run(BusyRun *r, int reflip, int (*busy_at)(uint32_t), uint32_t fail_vcount, int fails,
                     uint64_t lost) {
    BusyCadence steady;
    busy_cadence(&steady, 0, 0, NULL, 0, 0);
    busy_run_cadence(r, reflip, &steady, busy_at, fail_vcount, fails, lost);
}

static int busy_never(uint32_t v) { (void)v; return 0; }
static int backlog_one_held(uint32_t v) { return v == 401u ? 2 : 1; }    /* frame 200's held present */
static int backlog_from_300(uint32_t v) { return v >= 300u ? 2 : 1; }
static int backlog_none(uint32_t v) { (void)v; return 0; }
static int busy_from_240_to_359(uint32_t v) { return v >= 240u && v < 360u; }
static int busy_one_held(uint32_t v) { return v == 401u; }          /* frame 200's held present */
static int busy_keyboard_held(uint32_t v) { return v == 401u || v == 403u || v == 405u; }
static int busy_every_odd(uint32_t v) { return v >= 301u && (v & 1u); }
static int busy_stretch(uint32_t v) { return v >= 401u && v <= 404u; }

static int busy_count(const int *a, int from, int to) {
    int n = 0;
    for (int i = from; i < to; i++) n += a[i] != 0;
    return n;
}

static int busy_most(const int *a) {
    int most = 0;
    for (int i = 0; i < BUSY_FRAMES; i++) if (a[i] > most) most = a[i];
    return most;
}

static int busy_sum(const int *a) {
    int n = 0;
    for (int i = 0; i < BUSY_FRAMES; i++) n += a[i];
    return n;
}

/* Every in-between that reached the screen is measured, or counted unread, or still waits for
 * its submission; none is measured twice, and nothing else is. The recording kept each one. */
static void busy_check_motion(const BusyRun *r, uint64_t unread) {
    AceMotionStats m;
    ace_motion_stats(&m);
    const uint64_t shown = (uint64_t)busy_sum(r->between);
    assert(m.unread == unread);
    assert(m.measured + m.unread + s_ace_motion_queue.count == shown);
    assert(s_ace_motion_queue.dropped == 0u);
    assert(r->keeps == (unsigned)shown);
}

static void busy_check_report(const char *want) {
    char json[ACE_REPORT_MAX];
    assert(ace_report_json(json, sizeof(json)) > 0);
    if (!strstr(json, want)) {
        fprintf(stderr, "gui-present-selftest: the report lacks %s. The report:\n%s", want, json);
        abort();
    }
}

static void selftest_busy_display_keeps_real_frames(void) {
    BusyRun r;
    AcePaceStats st;
    /* A steady software keyboard needs no in-betweens at stable 30 FPS. */
    s_stub_osk_active = 1;
    s_stub_text_claim_expected = 1;
    busy_run(&r, 0, busy_never, BUSY_NO_FAIL, 0, 0u);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
    assert(busy_count(r.between, 0, BUSY_FRAMES) == 0);
    /* Open after a busy held VBLANK, or just before a held present the
     * display accepts. Neither transition can throw away real frame 200.
     * One miss stores the keyboard across its closing edge. Three misses
     * change its field while held, then retry a failed present on exit. */
    static int (*const handoff[])(uint32_t) = { busy_never, busy_one_held, busy_keyboard_held };
    for (int busy = 0; busy < 3; busy++) {
        BusyCadence c;
        busy_cadence(&c, 0, 0, NULL, 0, 0);
        c.keyboard_at = busy ? 402u : 401u;
        c.keyboard_end = busy == 1 ? 404u : 406u;
        busy_run_cadence(&r, 0, &c, handoff[busy], busy == 2 ? 406u : BUSY_NO_FAIL, 1, 0u);
        ace_pace_stats(&st);
        assert(r.between[200] && r.real[200] == 1 && r.real_at[200] == c.keyboard_at);
        assert(r.real_at[201] == 402u + (uint32_t)busy);
        assert(r.real_at[202] == (busy == 2 ? 406u : 404u));
        assert(!r.field[200] && r.field[201] == 202u && !r.field[203]);
        assert(r.field[202] == (busy == 1 ? 0u : 203u));
        assert(!r.between[201] && !r.between[202] && r.between[203] == (busy == 1) && r.between[204]);
        assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
        assert(st.superseded == 0u);
        if (busy == 2) assert(!r.fails && r.real_at[203] == 407u);
    }
    s_stub_osk_active = 0;
    s_stub_text_claim_expected = 0;
    static const uint64_t busy_one[2] = { 1u, 2u };     /* reflip: its flip's present and its VBLANK */
    static const uint64_t busy_odd[2] = { 90u, 180u };
    static const uint64_t busy_four[2] = { 4u, 5u };
    for (int reflip = 0; reflip <= 1; reflip++) {
        /* The display takes every present: each frame has its in-between and its own picture. */
        busy_run(&r, reflip, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
        assert(busy_count(r.between, 100, BUSY_FRAMES) == BUSY_FRAMES - 100);
        assert(st.busy == 0u && st.superseded == 0u);
        busy_check_motion(&r, 0u);
        if (!reflip) assert(busy_most(r.real) == 1 && busy_most(r.between) == 1);

        /* One held present finds the display busy: that frame is shown by the next flip's
         * present in place of the in-between, the new frame at its own VBLANK, and the frames
         * after carry on with in-betweens. */
        busy_run(&r, reflip, busy_one_held, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(r.between[200] && r.real[200]);              /* was: never shown as itself */
        assert(!r.between[201] && r.real[201]);
        assert(r.between[202] && r.real[202]);
        assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
        assert(st.busy == busy_one[reflip] && st.superseded == 0u);
        busy_check_motion(&r, 0u);
        busy_check_report(reflip ? "\"superseded\": 0, \"unpaired\": 0, \"busy\": 2}"
                                 : "\"superseded\": 0, \"unpaired\": 0, \"busy\": 1}");

        /* A display that takes only every second present, the flips': every game frame is
         * shown as itself, in order, and no made-up picture takes a real one's place. */
        busy_run(&r, reflip, busy_every_odd, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(busy_count(r.real, 0, BUSY_FRAMES - 1) == BUSY_FRAMES - 1 && r.order_ok);
        assert(busy_count(r.between, 152, BUSY_FRAMES) == 0);
        assert(st.busy == busy_odd[reflip] && st.superseded == 0u);
        busy_check_motion(&r, 0u);

        /* The display is busy for four VBLANKs: frame 200's held present, frame 201's flip and
         * VBLANK, frame 202's flip. Frames 201 and 202 never reach a show pass, as without smooth
         * motion. At frame 202's VBLANK the display takes a present again, and the owed frame
         * 200 is shown there, never replaced by a newer one. A title that flips each frame twice
         * re-flips 202 there, so 202's picture was taken too: that present shows 200 and holds
         * 202, which the next flip shows in place of 203's in-between. Either way every frame
         * whose present was taken is shown, in order, nothing is superseded, no in-between
         * stands in for a real frame, and in-betweens resume with frame 204. */
        busy_run(&r, reflip, busy_stretch, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(r.order_ok && r.real[200] == 1 && !r.real[201] && !r.between[201] && !r.between[202]);
        assert(reflip ? r.real[202] == 1 : !r.real[202]);
        assert(r.real[203] && !r.between[203] && r.between[204] && r.real[204]);
        assert(busy_most(r.real) == 1 + reflip);    /* a re-flip's present shows its frame again */
        assert(st.busy == busy_four[reflip] && st.superseded == 0u);
        busy_check_motion(&r, 0u);
    }

    /* The present that should show the owed frame 200 fails after its submission (frame 201's
     * flip). Nothing reached the screen, so 200 stays owed, and gui_present's CPU present of the
     * same flip shows it and holds 201, which its VBLANK shows. Every frame is shown once, in
     * order; the failed present is counted with the busy ones. */
    busy_run(&r, 0, busy_one_held, 402u, 1, 0u);
    ace_pace_stats(&st);
    assert(r.real[200] == 1 && r.between[200] && r.real[201] == 1 && !r.between[201]);
    assert(r.real[202] == 1 && r.between[202] == 1 && r.order_ok && busy_most(r.real) == 1);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES);
    assert(st.busy == 2u && st.superseded == 0u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 0, \"unpaired\": 0, \"busy\": 2}");

    /* Both presents of frame 201's flip fail, the GPU one and the CPU one: 200 stays owed and its
     * VBLANK shows it. 201 never reached the screen, as a frame whose presents fail is lost
     * without smooth motion, and 202 follows 200 as itself, since no in-between pairs it with a
     * frame two steps back. */
    busy_run(&r, 0, busy_one_held, 402u, 2, 0u);
    ace_pace_stats(&st);
    assert(r.real[200] == 1 && r.between[200] && !r.real[201] && !r.between[201]);
    assert(r.real[202] == 1 && !r.between[202] && r.between[203] && r.order_ok && busy_most(r.real) == 1);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - 1);
    assert(st.busy == 3u && st.superseded == 0u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 0, \"unpaired\": 1, \"busy\": 3}");

    /* The same failed present with a renderer that can present nothing any more: nothing can
     * show frame 200 later, so it is given up and counted, and 201 is not held, so no VBLANK
     * shows it a second time. Only the give-up's accounting is checked here: a real terminal
     * renderer fails the CPU present too, which this stand-in still lets through. */
    s_stub_terminal = 1;
    busy_run(&r, 0, busy_one_held, 402u, 1, 0u);
    s_stub_terminal = 0;
    ace_pace_stats(&st);
    assert(!r.real[200] && r.between[200] && r.real[201] == 1 && !r.between[201]);
    assert(r.real[202] == 1 && r.between[202] == 1 && r.order_ok && busy_most(r.real) == 1);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - 1);
    assert(st.busy == 1u && st.superseded == 1u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 1, \"unpaired\": 0, \"busy\": 1}");

    /* An in-between's present fails after its submission (frame 150's flip): nobody saw it, so it
     * is not measured, and its frame, shown by the CPU path, is not held for a second showing. */
    busy_run(&r, 0, busy_never, 300u, 1, 0u);
    ace_pace_stats(&st);
    assert(!r.between[150] && r.real[150] == 1 && r.between[151] == 1 && busy_most(r.real) == 1);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
    assert(st.busy == 0u && st.superseded == 0u);
    busy_check_motion(&r, 0u);

    /* A measurement that cannot be read when its submission has finished is counted, never
     * guessed. */
    busy_run(&r, 0, busy_never, BUSY_NO_FAIL, 0, 5u);
    busy_check_motion(&r, 1u);

    /* An in-between's present fails before its submission (frame 150's flip): the pass's commands
     * never ran, so what it recorded is undone (ace_smooth_discard) and the pass still holds 149.
     * The CPU present of the same flip shows 150 as itself, and 151 is not paired with 149, two
     * frames back: it is shown as itself, counted unpaired, and in-betweens resume with 152. */
    s_stub_discards = 0;
    s_busy_unsubmitted_vcount = 300u;
    busy_run(&r, 0, busy_never, BUSY_NO_FAIL, 0, 0u);
    assert(s_busy_unsubmitted_vcount == BUSY_NO_FAIL);
    assert(s_stub_discards == 1u && r.gaps == 0);
    assert(!r.between[150] && r.real[150] == 1 && !r.between[151] && r.real[151] == 1);
    assert(r.between[152] == 1 && busy_most(r.real) == 1);
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 0, \"unpaired\": 1, \"busy\": 0}");
    g_ace_on = 0;
}

/* ---- a 30 FPS title that starts flipping on consecutive VBLANKs (#2341) ---------------------
 * Smooth motion shows a frame one VBLANK after its flip, and a title that flips on every VBLANK
 * leaves no VBLANK for that. The detector's class still reads 30 for about half a second after
 * such a stretch begins. Until the hold was also judged frame by frame (ace_det_holds), each of
 * those frames was held and then replaced by the next flip before its own present: with a
 * latched flip, 33 of this run's frames were never shown, only their in-betweens. The same
 * display as above, one that takes every present, with the title's cadence varied. */
enum { BUSY_FIRST_BETWEEN = (2 * ACE_DET_WINDOW + ACE_DET_ENTER_VBLANKS) / 2, BUSY_LEAVE = 200 };

/* Frames from..to-1 were each shown once as themselves: with `between`, after their one
 * in-between and a VBLANK later than their flip; without, in the VBLANK of their flip and with
 * no in-between. */
static int busy_frames_shown(const BusyRun *r, const BusyCadence *c, int from, int to, int between) {
    for (int n = from; n < to; n++)
        if (r->real[n] != 1 || r->between[n] != between || r->real_at[n] != busy_vcount(c, n) + (uint32_t)between)
            return 0;
    return 1;
}

/* Frames from, from + step, ... below `to` each had their one in-between and were then replaced
 * by the next flip: their own picture never reached the screen. */
static int busy_frames_replaced(const BusyRun *r, int from, int to, int step) {
    for (int n = from; n < to; n += step)
        if (r->real[n] || r->between[n] != 1) return 0;
    return 1;
}

static const uint8_t k_busy_one[1] = { 1 };
static const uint8_t k_busy_late_one[2] = { 3, 1 };
static const uint8_t k_busy_one_two[2] = { 1, 2 };
static const uint8_t k_busy_early_late[3] = { 2, 1, 3 };
static const uint8_t k_busy_on_early_late[4] = { 2, 2, 1, 3 };

/* The control, a steady 30 FPS title whose flips come before or after their VBLANK's held
 * present: once the detector reads 30, every frame has its in-between at its flip and its own
 * picture a VBLANK later, to the end of the run. */
static void cadence_steady_30(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    for (int after = 0; after <= 1; after++) {
        busy_cadence(&c, 0, 0, NULL, 0, after);
        busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(r.rate[BUSY_FIRST_BETWEEN - 1] == ACE_RATE_NONE && r.rate[BUSY_FIRST_BETWEEN] == ACE_RATE_K2);
        assert(r.rate[BUSY_FRAMES - 1] == ACE_RATE_K2);
        assert(busy_frames_shown(&r, &c, 0, BUSY_FIRST_BETWEEN, 0));
        assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_FRAMES, 1));
        assert(r.order_ok && st.busy == 0u && st.superseded == 0u);
        busy_check_motion(&r, 0u);
    }
}

/* A 30 FPS title that keeps running late and catching up: from frame 200 its intervals
 * alternate 3 and 1 VBLANKs, which the class still reads as 30. A frame that comes one VBLANK
 * after a late one is its catch-up, not the start of a faster pace, so it is held like any
 * other and every frame keeps its in-between, as before #2341. With latched flips each late
 * frame is replaced by its catch-up, as it was before; with flips after the held present every
 * frame is shown. */
static void cadence_late_and_catch_up(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    for (int after = 0; after <= 1; after++) {
        busy_cadence(&c, BUSY_LEAVE, BUSY_FRAMES, k_busy_late_one, 2, after);
        busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        assert(r.rate[BUSY_FRAMES - 1] == ACE_RATE_K2);
        assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
        if (after) {
            assert(busy_frames_shown(&r, &c, BUSY_LEAVE, BUSY_FRAMES, 1));
        } else {
            assert(busy_frames_replaced(&r, BUSY_LEAVE, BUSY_FRAMES, 2));
            for (int n = BUSY_LEAVE + 1; n < BUSY_FRAMES; n += 2) assert(busy_frames_shown(&r, &c, n, n + 1, 1));
        }
        assert(busy_sum(r.between) == BUSY_FRAMES - BUSY_FIRST_BETWEEN && r.order_ok && r.gaps == 0);
        assert(st.busy == 0u && st.superseded == (after ? 0u : (uint64_t)(BUSY_FRAMES - BUSY_LEAVE) / 2u));
        busy_check_motion(&r, 0u);
    }
}

/* One such hitch in a steady 30 FPS: frame 200 comes three VBLANKs after 199, frame 201 one
 * after 200. Both have their in-between, as every frame of the run does, and with latched flips
 * frame 200 is the one frame replaced. */
static void cadence_one_hitch(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    busy_cadence(&c, BUSY_LEAVE, BUSY_LEAVE + 2, k_busy_late_one, 2, 0);
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    assert(r.rate[BUSY_FRAMES - 1] == ACE_RATE_K2);
    assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
    assert(busy_frames_replaced(&r, BUSY_LEAVE, BUSY_LEAVE + 1, 1));
    assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 1, BUSY_FRAMES, 1));
    assert(busy_sum(r.between) == BUSY_FRAMES - BUSY_FIRST_BETWEEN && r.order_ok && r.gaps == 0);
    assert(st.busy == 0u && st.superseded == 1u);
    busy_check_motion(&r, 0u);
}

/* A 30 FPS title whose frames keep coming early and then late: from frame 200 its intervals
 * repeat 2, 1, 3 or 2, 2, 1, 3 VBLANKs. Both average two, so the class reads 30 to the end of
 * the run. A frame that comes one VBLANK after an on-time one is an early hitch here, not the
 * start of a faster pace: no second short interval follows it, so it is held like any other
 * and every frame keeps its in-between, as before #2341. That is 40 in-betweens for frames 200
 * to 239; not holding the early frames would show 27 and 30, and save no frame. With latched
 * flips the frame before each early one is replaced by it, as it was before: the frames whose
 * successor comes one VBLANK later, 13 (200, 203, ... 236) and 10 (201, 205, ... 237) in this
 * run. With flips after the held present every frame is shown. */
static void cadence_early_and_late(void) {
    static const struct { const uint8_t *gap; int count; int replaced; } pace[2] = {
        { k_busy_early_late, 3, 13 }, { k_busy_on_early_late, 4, 10 },
    };
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    for (int i = 0; i < 2; i++) {
        for (int after = 0; after <= 1; after++) {
            busy_cadence(&c, BUSY_LEAVE, BUSY_FRAMES, pace[i].gap, pace[i].count, after);
            busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
            ace_pace_stats(&st);
            assert(r.rate[BUSY_FRAMES - 1] == ACE_RATE_K2);
            assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
            int replaced = 0;
            for (int n = BUSY_LEAVE; n < BUSY_FRAMES; n++) {
                if (!after && n + 1 < BUSY_FRAMES && c.gap[n + 1] == 1) {
                    assert(busy_frames_replaced(&r, n, n + 1, 1));
                    replaced++;
                } else {
                    assert(busy_frames_shown(&r, &c, n, n + 1, 1));
                }
            }
            assert(busy_count(r.between, BUSY_LEAVE, BUSY_FRAMES) == 40);
            assert(busy_sum(r.between) == BUSY_FRAMES - BUSY_FIRST_BETWEEN && r.order_ok && r.gaps == 0);
            assert(replaced == (after ? 0 : pace[i].replaced));
            assert(st.busy == 0u && st.superseded == (uint64_t)replaced);
            busy_check_motion(&r, 0u);
        }
    }
}

/* The title leaves 30 FPS: frames 201 on are flipped on consecutive VBLANKs. Frame 201 is one
 * short interval after an on-time frame, which the cadences above show can be a hitch, so it is
 * held like any other. Frame 202 is the second short interval in a row: it and every frame
 * after it are shown as they come. */
static void cadence_leaves_30(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;

    /* Each flip before its VBLANK's held present. The class still reads 30 at frame 202 and
     * leaves later, by its own rule. Two frames are given up: frame 200 was held when frame
     * 201's flip came, and frame 201, held in its turn, when frame 202's came. One VBLANK cannot
     * show a held frame and the next one, and showing the held one would keep every later frame
     * a VBLANK late. Their in-betweens were shown, and both are counted. Frames 202 on are each
     * shown once, in the VBLANK of their flip, and none gets an in-between. */
    busy_cadence(&c, BUSY_LEAVE + 1, BUSY_FRAMES, k_busy_one, 1, 0);
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    assert(r.rate[BUSY_LEAVE + 2] == ACE_RATE_K2 && r.rate[BUSY_FRAMES - 1] != ACE_RATE_K2);
    assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
    assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 2, BUSY_FRAMES, 0));     /* was: 202 to 232 never shown */
    assert(busy_frames_replaced(&r, BUSY_LEAVE, BUSY_LEAVE + 2, 1));
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - 2 && r.order_ok && r.gaps == 0);
    assert(st.busy == 0u && st.superseded == 2u);                           /* was: 33 */
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 2, \"unpaired\": 0, \"busy\": 0}");

    /* Each flip after its VBLANK's held present: frames 200 and 201 are each shown at their
     * VBLANK, behind their in-between, then every later frame at its flip, on time. Nothing is
     * given up. Before, frames 201 to 232 were each a VBLANK late, behind an in-between
     * presented in the VBLANK of its flip; now frame 201 is the one such frame. */
    busy_cadence(&c, BUSY_LEAVE + 1, BUSY_FRAMES, k_busy_one, 1, 1);
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE + 2, 1));
    assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 2, BUSY_FRAMES, 0));
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok && r.gaps == 0);
    assert(st.busy == 0u && st.superseded == 0u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 0, \"unpaired\": 0, \"busy\": 0}");

    /* Latched flips again, and the slot rule drops frame 201's present: that frame is not
     * shown, as without smooth motion, and its flip had already replaced frame 200. A frame is
     * held only once its in-between has been shown, so frame 201 is not held and frame 202 has
     * nothing to replace: one frame is given up here, not two. Frames 202 on are shown as they
     * come. */
    busy_cadence(&c, BUSY_LEAVE + 1, BUSY_FRAMES, k_busy_one, 1, 0);
    c.early = BUSY_LEAVE + 1;
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    assert(busy_frames_replaced(&r, BUSY_LEAVE, BUSY_LEAVE + 1, 1));
    assert(!r.between[BUSY_LEAVE + 1] && !r.real[BUSY_LEAVE + 1]);
    assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 2, BUSY_FRAMES, 0));
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - 2 && r.order_ok && r.gaps == 0);
    assert(st.busy == 0u && st.superseded == 1u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 1, \"unpaired\": 0, \"busy\": 0}");
}

/* The title leaves 30 FPS right after a late frame: frame 200 comes three VBLANKs after 199,
 * and frames 201 on are flipped on consecutive VBLANKs, latched. Frame 201 reads as frame 200's
 * catch-up, one short interval with none before it, so it is held, and frame 202 replaces it:
 * two frames are given up, 200 and 201, as in the departure from an on-time frame. Frames 202
 * on are shown as they come. */
static void cadence_late_then_leaves_30(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    busy_cadence(&c, BUSY_LEAVE + 1, BUSY_FRAMES, k_busy_one, 1, 0);
    c.gap[BUSY_LEAVE] = 3;
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
    assert(busy_frames_replaced(&r, BUSY_LEAVE, BUSY_LEAVE + 2, 1));
    assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 2, BUSY_FRAMES, 0));
    assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - 2 && r.order_ok && r.gaps == 0);
    assert(st.busy == 0u && st.superseded == 2u);
    busy_check_motion(&r, 0u);
    busy_check_report("\"superseded\": 2, \"unpaired\": 0, \"busy\": 0}");
}

/* The title leaves 30 FPS for an uneven pace: from frame 201 its intervals alternate 1 and 2
 * VBLANKs, latched. This is not a move to consecutive flips: no two short intervals come in a
 * row, so the frame-by-frame rule holds every frame while the class still reads 30, as before
 * #2341. Each frame that comes two VBLANKs after the one before it is replaced by the next
 * flip, one VBLANK later: those frames and frame 200 are given up, 13 in this run (200, 202,
 * ... 224). Each frame that comes one VBLANK after the one before it has two VBLANKs to the
 * next flip and is shown behind its in-between. The class leaves 30 at frame 225, so 25 frames
 * (200 to 224) have an in-between, and from there on every frame is shown as it comes. */
static void cadence_uneven(void) {
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    busy_cadence(&c, BUSY_LEAVE + 1, BUSY_FRAMES, k_busy_one_two, 2, 0);
    busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
    ace_pace_stats(&st);
    int left = BUSY_LEAVE + 1;                          /* the first frame the class no longer read 30 at */
    while (left < BUSY_FRAMES && r.rate[left] == ACE_RATE_K2) left++;
    assert(left > BUSY_LEAVE + 1 && left < BUSY_FRAMES);
    assert(busy_frames_replaced(&r, BUSY_LEAVE, left, 2));
    for (int n = BUSY_LEAVE + 1; n < left; n += 2) assert(busy_frames_shown(&r, &c, n, n + 1, 1));
    assert(busy_frames_shown(&r, &c, left, BUSY_FRAMES, 0));
    assert(left == BUSY_LEAVE + 25 && busy_count(r.between, BUSY_LEAVE, BUSY_FRAMES) == 25);
    assert(r.order_ok && r.gaps == 0 && st.busy == 0u);
    assert(st.superseded == (uint64_t)(left - BUSY_LEAVE + 1) / 2u && st.superseded == 13u);
    busy_check_motion(&r, 0u);
}

/* 30 FPS, a stretch of flips on consecutive VBLANKs, then 30 FPS again. The stretch's frames
 * are shown as they come from its second one: the first, frame 201, is held behind its
 * in-between like frame 200, and with latched flips both are replaced. The first frame that
 * again comes two VBLANKs after the one before it has its in-between: smooth motion is back at
 * once, for as long as the class reads 30. Two such frames are a hitch the class absorbs, so it
 * reads 30 to the end of the run; after eight, it leaves 30 some frames later by its own rule,
 * and the frames from there on are shown as they come. */
static void cadence_returns_to_30(void) {
    static const int stretch[2] = { 2, 8 };
    BusyRun r;
    AcePaceStats st;
    BusyCadence c;
    for (int i = 0; i < 2; i++) {
        for (int after = 0; after <= 1; after++) {
            const int back = BUSY_LEAVE + 1 + stretch[i];   /* the first frame at 30 FPS again */
            busy_cadence(&c, BUSY_LEAVE + 1, back, k_busy_one, 1, after);
            busy_run_cadence(&r, 0, &c, busy_never, BUSY_NO_FAIL, 0, 0u);
            ace_pace_stats(&st);
            int left = back;                                /* the first frame the class no longer read 30 at */
            while (left < BUSY_FRAMES && r.rate[left] == ACE_RATE_K2) left++;
            assert(i == 0 ? left == BUSY_FRAMES : left > back && left < BUSY_FRAMES);
            assert(busy_frames_shown(&r, &c, BUSY_FIRST_BETWEEN, BUSY_LEAVE, 1));
            assert(after ? busy_frames_shown(&r, &c, BUSY_LEAVE, BUSY_LEAVE + 2, 1)
                         : busy_frames_replaced(&r, BUSY_LEAVE, BUSY_LEAVE + 2, 1));
            assert(busy_frames_shown(&r, &c, BUSY_LEAVE + 2, back, 0));
            assert(busy_frames_shown(&r, &c, back, left, 1));
            assert(busy_frames_shown(&r, &c, left, BUSY_FRAMES, 0));
            assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES - (after ? 0 : 2) && r.order_ok && r.gaps == 0);
            assert(st.busy == 0u && st.superseded == (after ? 0u : 2u));
            busy_check_motion(&r, 0u);
        }
    }
}

static void match_run_start(BusyRun *r, int hz) {
    *r = (BusyRun){.order_ok = 1, .last_real = -1, .busy_at = busy_never};
    assert(ace_init_spec("v1;af=0;text=off;readout=off;notice=off;wide=off;"
                         "smooth=match;sas=off;tess=off;twin=off", NULL));
    s_on = s_sdl3 = 1;
    s_offscreen = s_quit_requested = 0;
    s_match_reason = NULL;
    s_ace_smooth = (AceBetween *)&s_stub_held;
    memset(&s_stub_smooth, 0, sizeof(s_stub_smooth));
    ace_motion_queue_reset(&s_ace_motion_queue);
    match_reset();
    s_pt.period = 1000000000u / hz;
    s_busy = r;
    s_stub_presenter = busy_present;
}

static uint64_t match_drops(void) {
    AceStepStats step;
    ace_step_stats(&step);
    return step.dropped;
}

static void match_test_flip(int frame, int repeat) {
    ace_note_display_vblank(1, 1);
    if (!repeat) ace_note_target_draw(BUSY_FB);
    assert(ace_flip(BUSY_FB, 512u * 272u * 4u, s_busy->vcount, s_stub_now_ns) == !repeat);
    busy_flip(frame);
}

/* Reach a steady 30 FPS through real flips (contract 10.5). Stop before frame 120. */
static void match_ready(BusyRun *r) {
    match_run_start(r, 360);
    for (int n = 0; n < 120; n++) {
        r->vcount = 2 * n;
        s_stub_now_ns = SELFTEST_T0_NS + r->vcount * PSP_SCANOUT_PERIOD_NS;
        match_test_flip(n, 0);
        while (ace_match_pump) {
            assert(s_match_next > s_stub_now_ns && s_match_next <= s_match_limit);
            s_stub_now_ns = s_match_next;
            ace_match_pump(s_stub_now_ns);
        }
    }
    assert(r->between[119] == (s_stub_gpu_ns ? 5 : 11) && r->real[119] == 1);
    r->vcount = 240;
    s_stub_now_ns = SELFTEST_T0_NS + r->vcount * PSP_SCANOUT_PERIOD_NS;
}

static int match_backlog(uint32_t v) { (void)v; return 2; }
static int match_busy(uint32_t v) { (void)v; return 1; }

static void selftest_match_interrupts(void) {
    BusyRun r;
    AcePaceStats pace;
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    match_ready(&r);
    s_pt.period = 0;
    match_test_flip(120, 0);
    assert(!ace_match_pump && !s_match.newest && r.real[120] && !r.between[120]);
    assert(gui_toast_take(head, sizeof head, text, sizeof text));
    assert(!strcmp(text, "The display refresh rate is unknown."));
    r.vcount += 2;
    s_stub_now_ns += 2 * PSP_SCANOUT_PERIOD_NS;
    match_test_flip(121, 0);
    assert(!gui_toast_take(head, sizeof head, text, sizeof text));

    /* Test the first flip, a repeat of it and a refresh with no guest flip. */
    enum { FIRST, REPEAT, REFRESH };
    enum { CAPTURE, PAINTED, GPU_KEYS, BACKLOG, HIDDEN, OFFSCREEN, QUIT, DISABLED, RELEASED, PAUSED };
    for (int when = FIRST; when <= REFRESH; when++) {
        for (int why = CAPTURE; why <= (when == REFRESH ? PAUSED : BACKLOG); why++) {
            if (when == REFRESH && why == PAINTED) continue;  /* no upload */
            match_ready(&r);
            if (when != FIRST) {
                match_test_flip(120, 0);
                assert(ace_match_pump && r.between[120] == 1);
                s_stub_now_ns = s_match_next;
            }
            uint64_t submitted = r.submitted;
            s_stub_capture_armed = why == CAPTURE;
            s_stub_painted_keys = why == PAINTED;
            s_stub_osk_active = why == GPU_KEYS;
            s_stub_gpu_keyboard = why == GPU_KEYS;
            s_stub_backlog_at = why == BACKLOG ? match_backlog : NULL;
            s_stub_unseen_at = why == HIDDEN ? match_busy : NULL;
            s_offscreen = why == OFFSCREEN;
            s_quit_requested = why == QUIT;
            s_on = why != DISABLED;
            if (why == RELEASED) s_ace_smooth = NULL;
            if (why == PAUSED) ace_pause_readout();
            if (when == REFRESH) {
                if (why != PAUSED) {
                    uint64_t next = ace_match_pump(s_stub_now_ns);
                    assert(next == (why == BACKLOG ? s_stub_now_ns + s_pt.period : 0));
                }
                assert(r.submitted == submitted);
            } else {
                match_test_flip(120, when == REPEAT);
                assert(r.real[120] == 1 && r.field[120] == (why == PAINTED ? 121u : 0u));
            }
            s_stub_capture_armed = s_stub_osk_active = s_stub_gpu_keyboard = s_stub_painted_keys = 0;
            s_stub_backlog_at = s_stub_unseen_at = NULL;
            assert(match_drops() == (why == BACKLOG && when != REPEAT));
            if (why == BACKLOG && when == REFRESH) {
                assert(ace_match_pump && s_match_next == s_stub_now_ns + s_pt.period);
                s_stub_now_ns = s_match_next;
                assert(!ace_match_pump(s_stub_now_ns) && r.real[120]);
            }
            assert(!ace_match_pump && !ace_smooth_holds_newest());
            assert(r.between[120] == (when != FIRST));
            ace_pace_stats(&pace);
            assert(pace.superseded == (when == REFRESH && why != BACKLOG));
        }
    }

    /* One queued submission still leaves room. A miss gives the next slot to the real frame. */
    for (int busy = 0; busy <= 1; busy++) {
        match_ready(&r);
        s_stub_backlog_at = match_busy;
        match_test_flip(120, 0);
        assert(ace_match_pump && r.between[120] == 1);
        assert(!ace_smooth_vblank(r.vcount + 1));
        const uint64_t due = s_stub_now_ns + s_pt.period;
        assert(ace_match_pump(due - 1) == due && r.between[120] == 1);
        s_stub_now_ns = due;
        assert(ace_match_pump(due) == due + s_pt.period && r.between[120] == 2);
        r.busy_at = busy ? match_busy : busy_never;
        r.fail_vcount = r.vcount;
        r.fails = !busy;
        /* The busy case also misses its deadline. Count each loss once. */
        s_stub_now_ns = busy ? s_match_limit : s_match_next;
        assert(ace_match_pump(s_stub_now_ns) == s_stub_now_ns + s_pt.period);
        ace_pace_stats(&pace);
        assert(match_drops() == 1u + busy && pace.busy == (unsigned)busy && !pace.superseded);
        assert(ace_smooth_holds_newest() && !r.real[120]);
        r.busy_at = busy_never;
        s_stub_now_ns = s_match_next;
        assert(!ace_match_pump(s_stub_now_ns) && r.real[120] == 1 && r.between[120] == 2);
        assert(!ace_match_pump && !ace_smooth_holds_newest() && match_drops() == 1u + busy);
        s_stub_backlog_at = NULL;
    }

    match_ready(&r);
    match_test_flip(120, 0);
    s_stub_now_ns = s_match_next;
    match_test_flip(120, 1);
    assert(r.between[120] == 2 && s_match_next == s_stub_now_ns + s_pt.period);
    /* An early frame breaks cadence. The held picture still goes first. */
    r.vcount++;
    s_stub_now_ns += PSP_SCANOUT_PERIOD_NS;
    match_test_flip(121, 0);
    assert(r.real[120] == 1 && !r.real[121] && !r.between[121]);
    assert(ace_match_pump && s_match_next == s_stub_now_ns + s_pt.period);
    s_stub_now_ns = s_match_next;
    assert(!ace_match_pump(s_stub_now_ns) && r.real[121] == 1 && r.order_ok);
    assert(gui_toast_take(head, sizeof head, text, sizeof text));
    assert(!strcmp(text, "This needs steady 30 or 60 FPS."));
}

static int match_restart(VkImage src) {
    assert(!src);
    match_reset();  /* the presenter was released during this call */
    return -1;
}

static void selftest_match_fallbacks(void) {
    BusyRun r;
    match_ready(&r);
    ace_note_display_vblank(0, 1);
    assert(ace_match_configure(&s_match, s_pt.period));

    /* A size change can lose the previous picture or both private images. */
    for (int failed = 0; failed <= 1; failed++) {
        match_ready(&r);
        s_stub_smooth.size_failed = failed;
        if (!failed) s_stub_smooth.have_new = 0;
        match_test_flip(120, 0);
        assert(r.real[120] && !r.between[120] && !ace_match_pump && !s_match.newest);
    }

    match_ready(&r);
    r.fail_vcount = r.vcount;
    r.fails = 1;
    ace_note_target_draw(BUSY_FB);
    assert(ace_flip(BUSY_FB, 512u * 272u * 4u, r.vcount, s_stub_now_ns));
    assert(busy_present(busy_image(BUSY_IMG_FRAME, 120)) == -1);
    assert(!ace_match_pump && !s_match.newest && !s_match_next);
    assert(busy_present(busy_image(BUSY_IMG_FRAME, 120)) == 1 && r.real[120]);

    match_ready(&r);
    match_test_flip(120, 0);
    s_stub_presenter = match_restart;
    s_stub_now_ns = s_match_next;
    assert(!ace_match_pump(s_stub_now_ns) && !match_drops());

    match_ready(&r);
    match_test_flip(120, 0);
    s_stub_now_ns += 31000000u;
    match_test_flip(120, 1);
    assert(!ace_match_pump && r.real[120] && r.between[120] == 1);

    /* At half rate, a late repeat must leave the real picture its 31 ms slot. */
    s_stub_gpu_ns = 2000000u;
    match_ready(&r);
    match_test_flip(120, 0);
    s_stub_gpu_ns = 0;
    const uint64_t limit = s_stub_now_ns + 31000000u;
    s_stub_now_ns = s_match_next;
    assert(ace_match_pump && ace_match_pump(s_stub_now_ns) && r.between[120] == 1);
    s_stub_now_ns = limit - 1000000u;
    match_test_flip(120, 1);
    assert(r.between[120] == 2 && s_match_next == limit);
    s_stub_now_ns = limit;
    assert(!ace_match_pump(limit) && r.real[120] && match_drops() == 1);

    /* The display rate vanishes while a real picture is owed. */
    match_ready(&r);
    match_test_flip(120, 0);
    s_pt.period = 0;
    r.vcount += 2;
    s_stub_now_ns += 2 * PSP_SCANOUT_PERIOD_NS;
    match_test_flip(121, 0);
    assert(!ace_match_pump && r.real[121] && !r.between[121]);
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    assert(gui_toast_take(head, sizeof head, text, sizeof text));
    assert(!strcmp(text, "The display refresh rate is unknown."));
}

/* The PSP clock is sched.c's 60000/1001 Hz. Only host refreshes run between flips. */
static void selftest_match_display(void) {
    static const int hz[] = {60, 90, 120, 144, 240, 345, 360, 480, 360};
    selftest_match_interrupts();
    selftest_match_fallbacks();
    for (int gap = 1; gap <= 3; gap++) {
        for (unsigned i = 0; i < sizeof(hz) / sizeof(*hz); i++) {
            /* The last run gives each composition a cost above the full budget. */
            int slow = i + 1 == sizeof(hz) / sizeof(*hz);
            s_stub_gpu_ns = slow ? 4000000u : 0;
            BusyRun r;
            match_run_start(&r, hz[i]);
            for (int n = 0; n < BUSY_FRAMES; n++) {
                r.vcount = n * gap;
                s_stub_now_ns = SELFTEST_T0_NS + r.vcount * PSP_SCANOUT_PERIOD_NS;
                if (hz[i] == 360 && !slow && gap <= 2) {
                    if (n == 120) s_pt.period = 1000000000u / 120u;
                    if (n == 122) s_pt.period = 1000000000u / 360u;
                    if (n == 125 || n == 127) ace_note_fast_forward(n == 125);
                }
                match_test_flip(n, 0);
                gui_ace_vblank(r.vcount);
                const uint64_t limit = s_stub_now_ns + 31000000u;
                uint64_t end = s_stub_now_ns + gap * PSP_SCANOUT_PERIOD_NS;
                if (hz[i] == 360 && !slow && gap <= 2) {
                    if (n == 120 || n == 122) assert(s_match_next == s_stub_now_ns + s_pt.period);
                    if (n == 125 || n == 126) assert(!ace_match_pump && !r.between[n]);
                    if (n == 128) {
                        const uint64_t drops = match_drops();
                        s_pt.period = 1000000000u / 144u;
                        s_stub_now_ns = s_match_next;
                        assert(ace_match_pump && !ace_match_pump(s_stub_now_ns) && r.real[n]);
                        assert(match_drops() == drops + 1);
                        s_pt.period = 1000000000u / 360u;
                    }
                    if (n == 130) {
                        const uint64_t drops = match_drops();
                        assert(ace_match_pump && r.between[n] == 1);
                        s_stub_now_ns = s_match_next + s_pt.period;
                        assert(!ace_match_pump(s_stub_now_ns) && r.real[n] && r.between[n] == 1);
                        assert(match_drops() == drops + 1);
                    }
                }
                if (ace_match_pump) {
                    uint64_t period = hz[i] > 360 ? 1000000000u / 360u : s_pt.period;
                    assert(s_match_next == s_stub_now_ns + period);
                }
                while (ace_match_pump && s_match_next < end) {
                    assert(s_match_next > s_stub_now_ns && s_match_next <= limit);
                    s_stub_now_ns = s_match_next;
                    unsigned tick = s_match.tick;
                    ace_match_pump(s_stub_now_ns);
                    if (tick) assert(s_match.tick == tick - 1 && ace_match_pump);
                    if (!ace_match_pump) assert(!s_match.tick);
                }
            }
            AceCounters counts;
            ace_counters(&counts);
            assert(counts.new_frames == BUSY_FRAMES && counts.flips == BUSY_FRAMES);
            assert(r.order_ok && !r.keeps && busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES);
            assert(busy_most(r.real) == 1);
            int added = 0;
            for (int n = BUSY_FRAMES - 100; n < BUSY_FRAMES; n++) added += r.between[n];
            int rate = hz[i] > 360 ? 360 : hz[i];
            int want = gap > 2 ? 0 : rate * gap * 100 / 60 - 100;
            if (rate == 345 && gap <= 2) want++;  /* 60000/1001, outside the rounding band */
            if (slow && gap <= 2) {
                AceStepStats step;
                ace_step_stats(&step);
                assert(step.steps[ACE_STEP_DEAR] && added > 0 && added < want);
            } else assert(added >= want - 1 && added <= want + 1);
            if (gap == 1) {
                if (hz[i] == 60) {
                    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
                    assert(!busy_sum(r.between) && gui_toast_take(head, sizeof head, text, sizeof text));
                    assert(!strcmp(text, "The display needs to be faster than the game."));
                }
                assert(!strcmp(ace_match_configure(&s_match, 0), "The display refresh rate is unknown."));
                assert(!strcmp(ace_match_configure(&s_match, PSP_SCANOUT_PERIOD_NS),
                               "The display needs to be faster than the game."));
                g_timing_package_on = 1;
                assert(!strcmp(ace_match_configure(&s_match, s_pt.period), "60 FPS game logic is on"));
                g_timing_package_on = 0;
                ace_note_fast_forward(1);
                assert(ace_match_configure(&s_match, s_pt.period));
                ace_note_fast_forward(0);
            }
            if (gap == 3) {
                char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
                assert(!busy_sum(r.between) && gui_toast_take(head, sizeof head, text, sizeof text));
                assert(!strcmp(text, "This needs steady 30 or 60 FPS."));
            }
        }
    }
    s_stub_gpu_ns = 0;
    s_stub_presenter = NULL;
    s_busy = NULL;
    s_ace_smooth = NULL;
    ace_init_spec("off", NULL);
}

/* A graphics chip that falls behind (#5721), in a run paced to real time. */
static void selftest_smooth_steps_aside(void) {
    BusyRun r;
    AcePaceStats st;
    AceStepStats step;
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    while (gui_toast_take(head, sizeof head, text, sizeof text)) {}
    for (int reflip = 0; reflip <= 1; reflip++) {
        /* Behind at one held present: no present is made, frame 200 stays owed, and the next flip
         * shows it, as when the display is busy. A re-flip is the title's own present and goes on. */
        s_stub_backlog_at = backlog_one_held;
        busy_run(&r, reflip, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        ace_step_stats(&step);
        assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok && st.superseded == 0u);
        assert(r.real_at[200] == (reflip ? 401u : 402u) && st.busy == (reflip ? 0u : 1u));
        assert(!step.aside && !step.dropped && !gui_toast_take(head, sizeof head, text, sizeof text));
        assert(step.present_count >= (uint64_t)busy_sum(r.between));

        /* Behind from frame 150 on: no in-between is made, each frame is shown at its own flip, and
         * within a second or so smooth motion steps aside, once, and tells the player. */
        s_stub_backlog_at = backlog_from_300;
        busy_run(&r, reflip, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_pace_stats(&st);
        ace_step_stats(&step);
        assert(busy_count(r.real, 0, BUSY_FRAMES) == BUSY_FRAMES && r.order_ok && st.superseded == 0u);
        assert(r.between[149] && !busy_count(r.between, 150, BUSY_FRAMES) && r.gaps == 0);
        for (int n = 150; n < BUSY_FRAMES; n++) assert(r.real_at[n] == 2u * (uint32_t)n);
        assert(step.aside && step.steps[ACE_STEP_SLOW] == 1u && step.dropped >= 20u && step.dropped <= 40u);
        /* The pass kept no copy of the frames after that. */
        assert(s_stub_smooth.newest < 150 + 40);
        assert(gui_toast_take(head, sizeof head, text, sizeof text));
        assert(strcmp(head, "Smooth motion is off for now") == 0);
        assert(strcmp(text, "This device can't keep up with it. It will be tried again later.") == 0);
        assert(!gui_toast_take(head, sizeof head, text, sizeof text));
        busy_check_motion(&r, 0u);

        /* Two seconds in which no present reaches the screen. A minimized window says nothing about
         * the device: no step, no message, and in-betweens as soon as the window is back. The same
         * stretch with the window there is a device that can't keep up. */
        s_stub_backlog_at = backlog_none;
        for (int minimized = 0; minimized <= 1; minimized++) {
            s_stub_unseen_at = minimized ? busy_from_240_to_359 : NULL;
            busy_run(&r, reflip, busy_from_240_to_359, BUSY_NO_FAIL, 0, 0u);
            ace_step_stats(&step);
            assert(r.order_ok && !busy_count(r.real, 121, 179));
            assert(step.steps[ACE_STEP_SLOW] == !minimized && step.aside == !minimized);
            assert(gui_toast_take(head, sizeof head, text, sizeof text) == !minimized);
            assert(busy_count(r.between, 182, BUSY_FRAMES) == (minimized ? BUSY_FRAMES - 182 : 0));
        }
        s_stub_unseen_at = NULL;

        /* The graphics time measured for each in-between reaches the rule and the report. */
        s_stub_gpu_ns = 2000000u;
        busy_run(&r, reflip, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_step_stats(&step);
        AceMotionStats m;
        ace_motion_stats(&m);
        assert(m.measured && step.cost_count == m.measured && step.cost_sum_ns == 2000000u * step.cost_count);
        assert(!step.aside && !gui_toast_take(head, sizeof head, text, sizeof text));
        s_stub_gpu_ns = 9000000u;
        busy_run(&r, reflip, busy_never, BUSY_NO_FAIL, 0, 0u);
        ace_step_stats(&step);
        assert(step.aside && step.steps[ACE_STEP_DEAR] == 1u && !step.steps[ACE_STEP_SLOW]);
        assert(gui_toast_take(head, sizeof head, text, sizeof text));
        s_stub_gpu_ns = 0;
    }
    s_stub_backlog_at = NULL;
    g_ace_on = 0;
}

static void selftest_consecutive_flips_are_not_held(void) {
    cadence_steady_30();
    cadence_late_and_catch_up();
    cadence_one_hitch();
    cadence_early_and_late();
    cadence_leaves_30();
    cadence_late_then_leaves_30();
    cadence_uneven();
    cadence_returns_to_30();
    g_ace_on = 0;
}

/* ---- the render fallback rule and its event (#2151) -----------------------------------------
 * gui_present's step after each present (gui_render_fallback_presented) with the GE's counts
 * stubbed: the boot event it writes goes to SR_BOOT_EVENT_FILE, as in a player launch, and is
 * read back with the player's parser. Each case uses the rule's own constants, so a change to
 * them is tested as it stands. */
static GeGpuFallbackCounts s_stub_fallback;
void gegpu_fallback_counts(GeGpuFallbackCounts *out) { *out = s_stub_fallback; }
static int s_stub_memory_failed;
int gegpu_target_memory_failed(void) { return s_stub_memory_failed; }
static const char *s_stub_rescale_refusal;   /* why the renderer refuses the change; NULL: it takes it */
static int s_stub_rescale_asked;
static int s_stub_render_scale_row;
int gegpu_render_scale_row(void) { return s_stub_render_scale_row; }
int gegpu_set_render_scale(int scale, char *err, size_t err_cap) {
    s_stub_rescale_asked = scale;
    snprintf(err, err_cap, "%s", s_stub_rescale_refusal ? s_stub_rescale_refusal : "");
    return s_stub_rescale_refusal == NULL;
}
static GeGpuColorTestCounts s_stub_ctest;
void gegpu_color_test_counts(GeGpuColorTestCounts *out) { *out = s_stub_ctest; }

static char s_fallback_events_path[1024];

/* After selftest_render_fallback_rule has set the event file, exercise startup's actual
 * record assembly and writer. Keeping the CPU fallback must not drop the feature list. */
/* What the presenter says of the two optional display parts; not asked for unless a case sets it. */
static Sdl3VkHdrState s_stub_hdr_state = SDL3VK_HDR_NONE;
static Sdl3VkLatencyPath s_stub_latency_path = SDL3VK_LATENCY_NONE;
Sdl3VkHdrState sdl3vk_hdr_state(void) { return s_stub_hdr_state; }
Sdl3VkLatencyPath sdl3vk_latency_path(void) { return s_stub_latency_path; }

/* Startup's report also tells the player whether HDR output (#2298) and Low latency (#2299) can work
 * here, one event for each that was asked for, which is what each part's row goes by. A presenter
 * that did not start says nothing of either. */
static void selftest_display_options_reported(void) {
    static const struct {
        bool started;
        Sdl3VkHdrState hdr;
        Sdl3VkLatencyPath latency;
        int answer[NK_DISPLAY_OPTION_COUNT];   /* -1: no event */
    } cases[] = {
        { true, SDL3VK_HDR_NONE, SDL3VK_LATENCY_NONE, { -1, -1 } },
        { true, SDL3VK_HDR_UNAVAILABLE, SDL3VK_LATENCY_PRESENT_WAIT, { 1, 0 } },
        { true, SDL3VK_HDR_ON, SDL3VK_LATENCY_UNAVAILABLE, { 0, 1 } },
        { false, SDL3VK_HDR_ON, SDL3VK_LATENCY_PRESENT_WAIT, { -1, -1 } },
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        int answer[NK_DISPLAY_OPTION_COUNT] = { -1, -1 }, events = 0, want = 0;
        char line[512];
        FILE *f = fopen(s_fallback_events_path, "wb");
        assert(f && fclose(f) == 0);
        s_stub_hdr_state = cases[i].hdr;
        s_stub_latency_path = cases[i].latency;
        (void)gui_emit_render_path(true, cases[i].started, true, cases[i].started, false, 0u);
        f = fopen(s_fallback_events_path, "rb");
        assert(f);
        while (fgets(line, sizeof line, f)) {
            NkDisplayOption option;
            line[strcspn(line, "\r\n")] = '\0';   /* as the player reads it */
            const int on = nk_display_option_event_parse(line, &option);
            if (on < 0) continue;
            answer[option] = on;
            events++;
        }
        assert(fclose(f) == 0);
        for (int o = 0; o < NK_DISPLAY_OPTION_COUNT; o++) {
            assert(answer[o] == cases[i].answer[o]);
            want += cases[i].answer[o] >= 0;
        }
        assert(events == want);
    }
    s_stub_hdr_state = SDL3VK_HDR_NONE;
    s_stub_latency_path = SDL3VK_LATENCY_NONE;
    assert(remove(s_fallback_events_path) == 0);
}

static void selftest_render_path_features(void) {
    const uint32_t missing = (1u << NK_RENDER_FEATURE_SAMPLER_ANISOTROPY) |
                             (1u << NK_RENDER_FEATURE_FRAGMENT_STORES_ATOMICS);
    for (int cpu = 0; cpu < 2; ++cpu) {
        FILE *f = fopen(s_fallback_events_path, "wb");
        assert(f && fclose(f) == 0);
        NkRenderPath sent = gui_emit_render_path(true, true, true, true, cpu != 0, missing);
        NkRenderPath read = {0};
        char line[512];
        f = fopen(s_fallback_events_path, "rb");
        assert(f && fgets(line, sizeof(line), f));
        assert(fgetc(f) == EOF && fclose(f) == 0);
        assert(sent.missing_features == missing);
        assert(strstr(line, "missing_features=samplerAnisotropy,fragmentStoresAndAtomics"));
        assert(nk_render_path_event_parse(line, &read) && read.missing_features == missing);
        assert(read.fallback == (cpu ? NK_RENDER_FALLBACK_VULKAN_CPU : NK_RENDER_FALLBACK_NONE));
    }
    /* A failed Vulkan start must not publish the failed device's feature list on GDI. */
    FILE *f = fopen(s_fallback_events_path, "wb");
    assert(f && fclose(f) == 0);
    NkRenderPath sent = gui_emit_render_path(true, false, true, false, true, missing);
    char line[512];
    f = fopen(s_fallback_events_path, "rb");
    assert(f && fgets(line, sizeof(line), f));
    assert(fgetc(f) == EOF && fclose(f) == 0);
    assert(sent.fallback == NK_RENDER_FALLBACK_GDI_PRESENTER && sent.missing_features == 0u);
    assert(strstr(line, "missing_features=") == NULL);
    assert(remove(s_fallback_events_path) == 0);
}

static void fallback_reset(void) {
    FILE *f = fopen(s_fallback_events_path, "wb");
    assert(f);
    fclose(f);
    memset(&s_render_window, 0, sizeof(s_render_window));
    memset(&s_stub_fallback, 0, sizeof(s_stub_fallback));
    s_stub_fallback.ready = 1;
    s_stub_fallback.gpu_prims = 0xFFFFFF00u;   /* the GPU count wraps during each case */
    gui_render_fallback_presented(1);          /* the first sample only primes the window */
}

/* One window of accepted presents; the first carries all of the window's counts, and a present
 * the slot rule dropped (accepted 0) comes between each two. */
static void fallback_window(int r, uint32_t gpu, unsigned long long sw, unsigned long long rb) {
    for (uint32_t f = 0; f < NK_RENDER_FALLBACK_WINDOW_FRAMES; f++) {
        if (f == 0) {
            s_stub_fallback.gpu_prims += gpu;
            s_stub_fallback.sw_prims[r] += sw;
            s_stub_fallback.readbacks[r] += rb;
        }
        gui_render_fallback_presented(1);
        gui_render_fallback_presented(0);
    }
}

/* The events written since fallback_reset; every line must be one. */
static int fallback_events(NkRenderFallbackEvent *out, int max) {
    FILE *f = fopen(s_fallback_events_path, "rb");
    char line[512];
    int n = 0;
    assert(f);
    while (fgets(line, sizeof(line), f)) {
        assert(n < max);
        if (!nk_render_fallback_event_parse(line, &out[n])) {
            fprintf(stderr, "gui-present-selftest: not a render_fallback event: %s", line);
            abort();
        }
        n++;
    }
    fclose(f);
    return n;
}

static void selftest_render_fallback_rule(int argc, char **argv) {
    NkRenderFallbackEvent ev[8];
    const uint32_t W = NK_RENDER_FALLBACK_WINDOW_FRAMES, K = NK_RENDER_FALLBACK_WINDOWS;
    const unsigned long long P = NK_RENDER_FALLBACK_MIN_PRIMS, B = NK_RENDER_FALLBACK_READBACKS;
    const uint32_t G = 400000u;                  /* GPU primitives a window: a busy scene */
    assert(K >= 2u && P >= 2u && B >= 1u);
    assert(argc >= 1 && argv[0]);
    (void)snprintf(s_fallback_events_path, sizeof(s_fallback_events_path), "%s.events", argv[0]);
#ifdef _WIN32
    assert(_putenv_s("SR_BOOT_EVENT_FILE", s_fallback_events_path) == 0);
#else
    assert(setenv("SR_BOOT_EVENT_FILE", s_fallback_events_path, 1) == 0);
#endif
    s_render_stats = 0;

    /* The event's names are the GE's reasons. */
    for (int r = 0; r < GEGPU_FALLBACK_REASONS; r++)
        assert(strcmp(gegpu_fallback_token(r), nk_render_effect_name((NkRenderEffect)r)) == 0);

    /* At the primitive threshold: nothing until the K-th window in a row, then one event that
     * carries those windows' counts; never a second one in the same run. */
    fallback_reset();
    for (uint32_t i = 0; i + 1u < K; i++) fallback_window(GEGPU_FALLBACK_STENCIL, G, P, 0u);
    assert(fallback_events(ev, 8) == 0);
    fallback_window(GEGPU_FALLBACK_STENCIL, G, P, 0u);
    assert(fallback_events(ev, 8) == 1);
    assert(ev[0].reason == NK_RENDER_EFFECT_STENCIL && ev[0].frames == K * W &&
           ev[0].sw_prims == K * P && ev[0].gpu_prims == (unsigned long long)K * G &&
           ev[0].readbacks == 0u && ev[0].share_pm == (uint32_t)(1000u * P / (G + P)));
    for (uint32_t i = 0; i < K + 1u; i++) fallback_window(GEGPU_FALLBACK_STENCIL, G, P, 0u);
    assert(fallback_events(ev, 8) == 1);

    /* One primitive short at any share (all of them here), or one readback short: never. */
    fallback_reset();
    for (uint32_t i = 0; i < 2u * K; i++) fallback_window(GEGPU_FALLBACK_LINE, 0u, P - 1u, 0u);
    for (uint32_t i = 0; i < 2u * K; i++)
        fallback_window(GEGPU_FALLBACK_RAM_FB, 1000000u, 1u, B - 1u);
    assert(fallback_events(ev, 8) == 0);

    /* The cost decides, not the share: a busy scene of 10,000 GPU primitives a present with 90 a
     * present drawn in software and no readback is under 1 % of the scene but about 2 ms a
     * present at the derived cost, and is reported with its share. */
    fallback_reset();
    for (uint32_t i = 0; i < K; i++)
        fallback_window(GEGPU_FALLBACK_RAM_FB, 10000u * W, 90u * W, 0u);
    assert(fallback_events(ev, 8) == 1 && ev[0].reason == NK_RENDER_EFFECT_RAM_FB &&
           ev[0].sw_prims == 90ull * W * K && ev[0].readbacks == 0u && ev[0].share_pm == 8u);

    /* A window under the rule breaks the run of windows: K-1 over, one under, K-1 over is not
     * enough; one more over is. */
    fallback_reset();
    for (uint32_t i = 0; i + 1u < K; i++) fallback_window(GEGPU_FALLBACK_COLOR_TEST, G, P, 0u);
    fallback_window(GEGPU_FALLBACK_COLOR_TEST, G, P - 1u, 0u);
    for (uint32_t i = 0; i + 1u < K; i++) fallback_window(GEGPU_FALLBACK_COLOR_TEST, G, P, 0u);
    assert(fallback_events(ev, 8) == 0);
    fallback_window(GEGPU_FALLBACK_COLOR_TEST, G, P, 0u);
    assert(fallback_events(ev, 8) == 1 && ev[0].reason == NK_RENDER_EFFECT_COLOR_TEST);

    /* Readbacks alone cross the rule, at a negligible share of primitives. */
    fallback_reset();
    for (uint32_t i = 0; i < K; i++)
        fallback_window(GEGPU_FALLBACK_WRITE_MASK, 1000000u, 1u, B);
    assert(fallback_events(ev, 8) == 1 && ev[0].reason == NK_RENDER_EFFECT_WRITE_MASK &&
           ev[0].readbacks == (unsigned long long)K * B && ev[0].sw_prims == K &&
           ev[0].share_pm == 0u);

    /* Two reasons in the same windows, half of all primitives each: each is reported, in reason
     * order. */
    fallback_reset();
    for (uint32_t i = 0; i < K; i++) {
        s_stub_fallback.sw_prims[GEGPU_FALLBACK_POINT] += P;
        fallback_window(GEGPU_FALLBACK_LOGIC_OP, 0u, P, 0u);
    }
    assert(fallback_events(ev, 8) == 2 && ev[0].reason == NK_RENDER_EFFECT_LOGIC_OP &&
           ev[1].reason == NK_RENDER_EFFECT_POINT && ev[0].frames == K * W &&
           ev[0].share_pm == 500u && ev[1].share_pm == 500u);

    /* The GPU GE stopped (ready 0): nothing is counted, and its counts starting over make a new
     * window rather than a negative one. */
    fallback_reset();
    for (uint32_t i = 0; i + 1u < K; i++) fallback_window(GEGPU_FALLBACK_MIPS, G, P, 0u);
    s_stub_fallback.ready = 0;
    gui_render_fallback_presented(1);
    memset(&s_stub_fallback, 0, sizeof(s_stub_fallback));
    s_stub_fallback.ready = 1;
    gui_render_fallback_presented(1);           /* primes again */
    fallback_window(GEGPU_FALLBACK_MIPS, G, P, 0u);
    assert(fallback_events(ev, 8) == 0);
    for (uint32_t i = 0; i + 1u < K; i++) fallback_window(GEGPU_FALLBACK_MIPS, G, P, 0u);
    assert(fallback_events(ev, 8) == 1 && ev[0].reason == NK_RENDER_EFFECT_MIPS);

    remove(s_fallback_events_path);
}

/* The SR_GPU_STATS line (render_fallback_line) and its color-test causes (#3283): the causes come
 * in a token of their own after the reasons, so the color_test=<n>/<n> token a reader parses stays
 * as it was; the token appears only in a present the color test handed primitives or readbacks
 * to ge.c in; and a cause count that started over adds nothing (render_ctest_step). */
static void selftest_render_fallback_line(void) {
    char line[640];
    NkRenderFallbackDelta d;
    GeGpuColorTestCounts ct;

    /* Each cause has a name of its own, none a reason's. */
    for (int c = 0; c < GEGPU_CTEST_CAUSES; c++) {
        assert(gegpu_ctest_token(c) && gegpu_ctest_token(c)[0]);
        for (int k = 0; k < c; k++) assert(strcmp(gegpu_ctest_token(c), gegpu_ctest_token(k)) != 0);
        for (int r = 0; r < GEGPU_FALLBACK_REASONS; r++)
            assert(strcmp(gegpu_ctest_token(c), gegpu_fallback_token(r)) != 0);
    }
    assert(!gegpu_ctest_token(-1) && !gegpu_ctest_token(GEGPU_CTEST_CAUSES));

    memset(&d, 0, sizeof(d));
    memset(&ct, 0, sizeof(ct));
    d.gpu_prims = 7u;
    d.sw_prims[GEGPU_FALLBACK_STENCIL] = 3u;
    d.sw_prims[GEGPU_FALLBACK_COLOR_TEST] = 9u;
    d.readbacks[GEGPU_FALLBACK_COLOR_TEST] = 1u;
    ct.sw_prims[GEGPU_CTEST_GOURAUD] = 2u;
    ct.readbacks[GEGPU_CTEST_GOURAUD] = 1u;
    ct.sw_prims[GEGPU_CTEST_MIPS] = 4u;
    ct.sw_prims[GEGPU_CTEST_RUN] = 3u;
    assert(render_fallback_line(line, sizeof(line), &d, &ct) == 1);
    assert(strcmp(line, "GEGPU_FALLBACK present gpu=7 stencil=3/0 color_test=9/1 "
                        "color_test_cause=gouraud:2/1,mip_levels:4/0,run:3/0") == 0);

    /* Every cause, in their order. */
    for (int c = 0; c < GEGPU_CTEST_CAUSES; c++) ct.sw_prims[c] = (uint64_t)c + 1u;
    memset(ct.readbacks, 0, sizeof(ct.readbacks));
    d.sw_prims[GEGPU_FALLBACK_STENCIL] = 0u;
    d.sw_prims[GEGPU_FALLBACK_COLOR_TEST] = 21u;
    d.readbacks[GEGPU_FALLBACK_COLOR_TEST] = 0u;
    assert(render_fallback_line(line, sizeof(line), &d, &ct) == 1);
    assert(strcmp(line, "GEGPU_FALLBACK present gpu=7 color_test=21/0 color_test_cause=gouraud:1/0,"
                        "fog:2/0,mip_levels:3/0,filter:4/0,line_func:5/0,run:6/0") == 0);

    /* Readbacks alone name their cause. */
    memset(&ct, 0, sizeof(ct));
    d.sw_prims[GEGPU_FALLBACK_COLOR_TEST] = 0u;
    d.readbacks[GEGPU_FALLBACK_COLOR_TEST] = 2u;
    ct.readbacks[GEGPU_CTEST_FILTER] = 2u;
    assert(render_fallback_line(line, sizeof(line), &d, &ct) == 1);
    assert(strcmp(line, "GEGPU_FALLBACK present gpu=7 color_test=0/2 color_test_cause=filter:0/2") == 0);

    /* No color test in the present: no cause token. Nothing at all: nothing to print. */
    memset(&d, 0, sizeof(d));
    d.sw_prims[GEGPU_FALLBACK_LINE] = 5u;
    assert(render_fallback_line(line, sizeof(line), &d, &ct) == 1);
    assert(strcmp(line, "GEGPU_FALLBACK present gpu=0 line=5/0") == 0);
    memset(&d, 0, sizeof(d));
    assert(render_fallback_line(line, sizeof(line), &d, &ct) == 0);

    /* render_ctest_step: each present's share, and a count that started over adds nothing. */
    GeGpuColorTestCounts last, now, delta;
    memset(&last, 0, sizeof(last));
    memset(&now, 0, sizeof(now));
    now.sw_prims[GEGPU_CTEST_GOURAUD] = 10u;
    now.readbacks[GEGPU_CTEST_RUN] = 1u;
    render_ctest_step(&last, &now, &delta);
    assert(delta.sw_prims[GEGPU_CTEST_GOURAUD] == 10u && delta.readbacks[GEGPU_CTEST_RUN] == 1u);
    now.sw_prims[GEGPU_CTEST_GOURAUD] = 14u;
    render_ctest_step(&last, &now, &delta);
    assert(delta.sw_prims[GEGPU_CTEST_GOURAUD] == 4u && delta.readbacks[GEGPU_CTEST_RUN] == 0u);
    now.sw_prims[GEGPU_CTEST_GOURAUD] = 3u;
    render_ctest_step(&last, &now, &delta);
    assert(delta.sw_prims[GEGPU_CTEST_GOURAUD] == 0u && last.sw_prims[GEGPU_CTEST_GOURAUD] == 3u);
    now.sw_prims[GEGPU_CTEST_GOURAUD] = 5u;
    render_ctest_step(&last, &now, &delta);
    assert(delta.sw_prims[GEGPU_CTEST_GOURAUD] == 2u);
}

/* The person's own pause request (Esc, F1 or Guide) hides the render notice through the input
 * path every present runs (sync_sdl_input_state), whether or not a pause can open; the pad going
 * away asks for a pause too but is not the person hiding anything (the pause it opens hides the
 * notice, gui_pause_enter); and a run with nothing to say hides nothing in advance. */
static void selftest_render_notice_pause_request_hides(void) {
    s_render_notice.fallback = NK_RENDER_FALLBACK_SOFTWARE_GE;
    s_render_notice.dismissed = 0;
    s_stub_sched_pause_expected = 1;
    s_stub_sched_pause_calls = 0;

    sync_sdl_input_state();                              /* no request: nothing changes */
    assert(render_notice_shows(&s_render_notice, 0) && s_stub_sched_pause_calls == 0u);

    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_PAD_LOST;
    sync_sdl_input_state();
    assert(render_notice_shows(&s_render_notice, 0));
    assert(s_stub_sched_pause_calls == 1u && s_stub_sched_pause_source == SR_PAUSE_SRC_PAD_LOST);

    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_BACKGROUND;
    sync_sdl_input_state();
    assert(render_notice_shows(&s_render_notice, 0));
    assert(s_stub_sched_pause_calls == 2u && s_stub_sched_pause_source == SR_PAUSE_SRC_BACKGROUND);

    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_USER;
    sync_sdl_input_state();
    assert(s_render_notice.dismissed && !render_notice_shows(&s_render_notice, 0));
    assert(s_stub_sched_pause_calls == 3u && s_stub_sched_pause_source == SR_PAUSE_SRC_USER);
    assert(s_render_notice.fallback == NK_RENDER_FALLBACK_SOFTWARE_GE);   /* the fact stays */

    /* Without the scheduler no pause opens; the request still hides the notice. */
    s_render_notice.dismissed = 0;
    s_stub_sched_pause_expected = 0;
    sr_sched_on = 0;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_USER;
    sync_sdl_input_state();
    assert(s_render_notice.dismissed && s_stub_sched_pause_calls == 3u);
    sr_sched_on = 1;

    s_render_notice.fallback = NK_RENDER_FALLBACK_NONE;
    s_render_notice.dismissed = 0;
    s_stub_sched_pause_expected = 1;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_USER;
    sync_sdl_input_state();
    assert(!s_render_notice.dismissed && s_stub_sched_pause_calls == 4u);
    s_stub_sched_pause_expected = 0;
}

static void selftest_dialog_env(const char *name, const char *value);

/* Pause in background (#5865) retries through a session and the gap between sessions.
 * It stops when the menu opens or a refusal lasts. */
static void selftest_focus_pause(void) {
    static const char *const driven[] = { "SR_PADSCRIPT", "SR_PAD", "SR_EXIT_AT_VBLANK", "SR_PAUSE_SCRIPT",
                                          "SR_RECORD", "SR_REPLAY", "SR_VIDEOREC_DIR" };
    enum { DRIVEN = sizeof(driven) / sizeof(driven[0]) };
    const int shown = s_picture_shown;
    for (size_t i = 0; i < DRIVEN; i++) selftest_dialog_env(driven[i], NULL);
    s_stub_sched_pause_calls = s_stub_focus_retries = 0;

    s_picture_shown = 1;
    s_stub_sched_pause_expected = 0;   /* any call to the scheduler fails the test */
    s_stub_rooms_over = 0;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
    sync_sdl_input_state();
    assert(s_stub_focus_retries == 1u);
    s_stub_rooms_over = 1;
    gui_running_menu_frame();   /* start the same delay with the menu closed */
    s_stub_now_ns += 1999u * SELFTEST_MS_NS;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
    sync_sdl_input_state();
    assert(s_stub_focus_retries == 2u);
    s_stub_now_ns += SELFTEST_MS_NS;
    s_stub_focus_retries = 0;
    for (size_t i = 0; i < DRIVEN; i++) {
        selftest_dialog_env(driven[i], "1");
        s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
        sync_sdl_input_state();
        selftest_dialog_env(driven[i], NULL);
    }
    selftest_dialog_env("SR_RECORD", "1");
    selftest_dialog_env("SR_RECORD_PLAYED", "1");
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
    sync_sdl_input_state();
    selftest_dialog_env("SR_RECORD_PLAYED", NULL);
    selftest_dialog_env("SR_RECORD", NULL);
    assert(s_stub_focus_retries == 0u);
    s_picture_shown = 0;
    s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
    sync_sdl_input_state();
    assert(s_stub_focus_retries == 1u);

    s_picture_shown = 1;
    s_stub_sched_pause_expected = 1;
    static const struct { SrPauseVerdict verdict; unsigned retries; } cases[] = {
        {SR_PAUSE_ACCEPTED, 2u}, {SR_PAUSE_REFUSED_DIALOG, 3u}, {SR_PAUSE_REFUSED_KEYBOARD, 4u},
        {SR_PAUSE_ALREADY, 5u}, {SR_PAUSE_REFUSED_STOPPING, 5u}, {SR_PAUSE_REFUSED_NO_PRESENTER, 5u}};
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        s_stub_sched_pause_verdict = cases[i].verdict;
        s_stub_pause_request = SDL3VK_PAUSE_REQUEST_FOCUS_LOST;
        sync_sdl_input_state();
        assert(s_stub_sched_pause_calls == i + 1u && s_stub_sched_pause_source == SR_PAUSE_SRC_FOCUS_LOST);
        assert(s_stub_focus_retries == cases[i].retries);
    }
    s_stub_sched_pause_verdict = SR_PAUSE_ACCEPTED;
    s_stub_sched_pause_expected = 0;
    s_picture_shown = shown;
}
#endif /* SR_SDL3VK */

/* ---- the notice over the picture (#2151) ------------------------------------------------------
 * Its words and when it shows: every start-up fallback the render_path event can name has a
 * notice and "none" has none, in any mode (nothing here reads Ace Mode's state); an open
 * keyboard takes its place without hiding it for good; hiding it lasts and changes no fact. */
static void selftest_render_notice(void) {
    RenderNotice n;
    memset(&n, 0, sizeof(n));
    assert(n.fallback == NK_RENDER_FALLBACK_NONE);
    assert(!render_notice_shows(&n, 0) && !render_notice_shows(&n, 1));
    assert(!render_notice_dismiss(&n) && !n.dismissed);

    for (int f = 0; f <= NK_RENDER_FALLBACK_COUNT; f++) {
        const char *head = NULL, *text = NULL, *hint = NULL;
        const int has = render_notice_words((NkRenderFallback)f, &head, &text, &hint);
        assert(has == (f != NK_RENDER_FALLBACK_NONE && f != NK_RENDER_FALLBACK_COUNT));
        if (!has) {
            assert(!head && !text && !hint);
            continue;
        }
        /* The player's heading for the same fact (player_render_notice_text), what happened,
         * what it costs and what may help; short enough for the chip's three lines. */
        assert(strcmp(head, "Drawn in software") == 0);
        if (f == NK_RENDER_FALLBACK_VULKAN_CPU) {
            assert(strstr(text, "Vulkan is running on the CPU") && strstr(text, "graphics card"));
        } else {
            const char *cause = f == NK_RENDER_FALLBACK_GDI_PRESENTER
                ? "Vulkan did not start on this device," : "The GPU renderer did not start,";
            assert(strstr(text, cause) && strstr(text, "drawn in software") &&
                   strstr(text, "graphics driver"));
        }
        assert(strstr(text, "may run slower") != NULL);
        assert(strlen(text) <= 160u && hint[0] && strstr(hint, "hides this"));
    }
    {
        const char *head, *text, *hint;
        assert(render_notice_words(NK_RENDER_FALLBACK_GDI_PRESENTER, &head, &text, &hint));
        assert(strncmp(text, "Vulkan did not start", 20) == 0 && strcmp(hint, "F1 hides this") == 0);
        assert(render_notice_words(NK_RENDER_FALLBACK_SOFTWARE_GE, &head, &text, &hint));
        assert(strncmp(text, "The GPU renderer did not start", 30) == 0);
        assert(strcmp(hint, "Esc or Guide opens the menu and hides this") == 0);
    }

    n.fallback = NK_RENDER_FALLBACK_SOFTWARE_GE;
    assert(render_notice_shows(&n, 0));
    assert(!render_notice_shows(&n, 1) && !n.dismissed);   /* the keyboard stands there */
    assert(render_notice_shows(&n, 0));
    assert(render_notice_dismiss(&n) && n.dismissed);
    assert(!render_notice_shows(&n, 0) && !render_notice_dismiss(&n));
    assert(n.fallback == NK_RENDER_FALLBACK_SOFTWARE_GE);

    /* A run that could not make the in-game UI draws nothing, and a pause there hides nothing:
     * no "hidden" is reported for a notice that never showed. */
    memset(&n, 0, sizeof(n));
    n.fallback = NK_RENDER_FALLBACK_SOFTWARE_GE;
    n.unavailable = 1;
    assert(!render_notice_shows(&n, 0));
    assert(!render_notice_dismiss(&n) && !n.dismissed);

    /* After start (#2151): a present whose UI pass was handed the notice and drew nothing says
     * so once, by name; one that drew it, or was not handed it, says nothing. Saying so changes
     * nothing else: the next present still draws it and a pause still hides it. */
    for (int f = NK_RENDER_FALLBACK_GDI_PRESENTER; f < NK_RENDER_FALLBACK_COUNT; f++) {
        char line[256];
        char want[64];
        memset(&n, 0, sizeof(n));
        n.fallback = (NkRenderFallback)f;
        memset(line, 0, sizeof(line));
        assert(!render_notice_draw_result(&n, 1, 1, line, sizeof(line)) && !line[0]);
        assert(!render_notice_draw_result(&n, 0, 0, line, sizeof(line)) && !line[0]);
        assert(!n.draw_failed);
        assert(render_notice_draw_result(&n, 1, 0, line, sizeof(line)) && n.draw_failed);
        snprintf(want, sizeof(want), "RENDER_NOTICE: fallback=%s could not be drawn",
                 nk_render_fallback_name((NkRenderFallback)f));
        assert(strncmp(line, want, strlen(want)) == 0 && strstr(line, "render_path") != NULL);
        memset(line, 0, sizeof(line));
        assert(!render_notice_draw_result(&n, 1, 0, line, sizeof(line)) && !line[0]);
        assert(!render_notice_draw_result(&n, 1, 1, line, sizeof(line)) && !line[0]);
        assert(render_notice_shows(&n, 0));
        assert(render_notice_dismiss(&n) && n.dismissed && n.fallback == (NkRenderFallback)f);
    }
    {
        char line[64] = "";
        memset(&n, 0, sizeof(n));
        assert(!render_notice_draw_result(&n, 1, 0, line, sizeof(line)) && !line[0] && !n.draw_failed);
    }
}

#ifdef _WIN32
/* One frame as gdi_blit draws it: the notice's clip, the frame, the notice's band. */
static int gdi_test_frame(HDC dc, int w, int h, const uint32_t *px, const BITMAPINFO *src,
                          const RenderNotice *notice, GdiNoticeBand *band) {
    const int band_h = gdi_notice_begin(dc, w, h, notice, band);
    const int scanlines = StretchDIBits(dc, 0, 0, w, h, 0, 0, PSP_W, PSP_H, px, src,
                                        DIB_RGB_COLORS, SRCCOPY);
    gdi_notice_end(dc, w, h, band_h, band);
    return scanlines;
}

/* The GDI window's frame with and without the notice, drawn into a memory bitmap with the two
 * calls gdi_blit makes around its StretchDIBits. With nothing to say, or after the person hid it,
 * the bitmap is byte for byte that StretchDIBits call alone; while the notice shows, only the
 * band at the foot differs, the band is at most the lower half at any size, and drawing it again
 * changes nothing. The first size's frame with the notice is written beside the binary for
 * review. */
static void selftest_gdi_notice(const char *argv0) {
    static const struct { int w, h; } sizes[] = {
        { 960, 544 }, { 480, 272 }, { 1920, 1088 }, { 1400, 900 }, { 240, 136 }, { 200, 600 },
    };
    static uint32_t px[PSP_W * PSP_H];
    BITMAPINFO src;
    /* No channel of the picture is as dark as the band, so a band pixel is never the picture's. */
    for (uint32_t i = 0; i < (uint32_t)(PSP_W * PSP_H); i++)
        px[i] = 0x00404040u | ((i * 2654435761u) >> 8);
    memset(&src, 0, sizeof(src));
    src.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    src.bmiHeader.biWidth = PSP_W;
    src.bmiHeader.biHeight = -PSP_H;
    src.bmiHeader.biPlanes = 1;
    src.bmiHeader.biBitCount = 32;
    src.bmiHeader.biCompression = BI_RGB;

    for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
        const int w = sizes[s].w, h = sizes[s].h;
        const size_t bytes = (size_t)w * (size_t)h * 4u;
        BITMAPINFO dst = src;
        uint32_t *bits = NULL;
        dst.bmiHeader.biWidth = w;
        dst.bmiHeader.biHeight = -h;
        HDC dc = CreateCompatibleDC(NULL);
        HBITMAP dib = CreateDIBSection(NULL, &dst, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
        uint32_t *plain = (uint32_t *)malloc(bytes), *before = (uint32_t *)malloc(bytes);
        uint32_t *shown = (uint32_t *)malloc(bytes);
        assert(dc && dib && bits && plain && before && shown);
        HGDIOBJ stock = SelectObject(dc, dib);
        RenderNotice notice;
        GdiNoticeBand band;
        memset(&notice, 0, sizeof(notice));
        memset(&band, 0, sizeof(band));

        /* What the presenter drew before this change. */
        assert(StretchDIBits(dc, 0, 0, w, h, 0, 0, PSP_W, PSP_H, px, &src, DIB_RGB_COLORS, SRCCOPY) > 0);
        GdiFlush();
        memcpy(plain, bits, bytes);
        memset(bits, 0, bytes);

        assert(gdi_test_frame(dc, w, h, px, &src, &notice, &band) > 0);
        GdiFlush();
        memcpy(before, bits, bytes);
        assert(memcmp(before, plain, bytes) == 0 && !band.dc && !band.h);

        notice.fallback = NK_RENDER_FALLBACK_GDI_PRESENTER;
        assert(gdi_test_frame(dc, w, h, px, &src, &notice, &band) > 0);
        GdiFlush();
        memcpy(shown, bits, bytes);
        const int band_h = band.h;
        assert(band.dc && band_h > 0 && band_h <= h / 2);
        const size_t above = (size_t)w * (size_t)(h - band_h);
        assert(memcmp(shown, before, above * 4u) == 0);
        size_t ground = 0, words = 0;
        for (size_t i = above; i < (size_t)w * (size_t)h; i++) {
            const uint32_t c = shown[i] & 0x00FFFFFFu;
            if (i < above + (size_t)w) assert(c == 0x00606068u);      /* the band's top edge */
            else if (c == 0x0018181Cu) ground++;
            else if ((c & 0xFFu) >= 0x80u && ((c >> 8) & 0xFFu) >= 0x80u && (c >> 16) >= 0x80u) words++;
        }
        assert(ground > (size_t)w * (size_t)(band_h - 1) / 2u && words > 0u);
        if (s == 0) {
            char path[1024];
            (void)snprintf(path, sizeof(path), "%s.gdi_notice.ppm", argv0);
            FILE *f = fopen(path, "wb");
            assert(f);
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
                const unsigned char rgb[3] = { (unsigned char)(shown[i] >> 16),
                                               (unsigned char)(shown[i] >> 8), (unsigned char)shown[i] };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
            printf("gui-present-selftest: the GDI frame with the render notice is in %s\n", path);
        }

        HDC kept = band.dc;
        assert(gdi_test_frame(dc, w, h, px, &src, &notice, &band) > 0);
        GdiFlush();
        assert(band.dc == kept && memcmp(bits, shown, bytes) == 0);

        assert(render_notice_dismiss(&notice));
        assert(gdi_test_frame(dc, w, h, px, &src, &notice, &band) > 0);
        GdiFlush();
        assert(memcmp(bits, plain, bytes) == 0 && !band.dc);

        SelectObject(dc, stock);
        DeleteObject(dib);
        DeleteDC(dc);
        free(plain);
        free(before);
        free(shown);
    }
}

/* One frame as gdi_blit draws it with an open dialog: the panel's clip, the frame, the panel. */
static DialogUiResult gdi_test_dialog_frame(HDC dc, int w, int h, const uint32_t *px, const BITMAPINFO *src,
                                            GdiDialogPanel *panel, const MsgDialogOverlay *msg, int top,
                                            const SaveListOverlay *list, DialogUiLines *lines) {
    const DialogUiResult result = gdi_dialog_compose(panel, dc, w, h, msg, top, list, lines);
    SelectClipRgn(dc, NULL);
    gdi_dialog_begin(dc, panel);
    assert(StretchDIBits(dc, 0, 0, w, h, 0, 0, PSP_W, PSP_H, px, src, DIB_RGB_COLORS, SRCCOPY) > 0);
    assert(gdi_dialog_end(dc, panel));
    GdiFlush();
    return result;
}

/* How many of the bitmap's pixels inside `r` have `colour`. */
static size_t gdi_test_count(const uint32_t *bits, int w, const RECT *r, COLORREF colour) {
    const uint32_t want = ((uint32_t)GetRValue(colour) << 16) | ((uint32_t)GetGValue(colour) << 8) |
                          (uint32_t)GetBValue(colour);
    size_t n = 0;
    for (int y = r->top; y < r->bottom; y++)
        for (int x = r->left; x < r->right; x++)
            n += (bits[(size_t)y * (size_t)w + (size_t)x] & 0x00FFFFFFu) == want;
    return n;
}

static void gdi_test_text(MsgDialogOverlay *d, const WCHAR *text, int yesno, int cursor) {
    memset(d, 0, sizeof(*d));
    d->status = MSGDIALOG_OVERLAY_OPEN;
    for (; text[d->len] && d->len < MSGDIALOG_TEXT_MAX - 1; d->len++) d->text[d->len] = (uint16_t)text[d->len];
    d->yesno = yesno;
    d->cursor = cursor;
}

/* The message dialog and the save list on the GDI window (#5899), drawn into a memory bitmap with
 * the calls gdi_blit makes: a question's panel stands in the middle with its words and both
 * buttons, the cursor's button marked and moving with the cursor; a long message scrolls from
 * `top` and says how many lines there are; a list shows its rows around the cursor; a window
 * with no room for the buttons says so and leaves the frame alone; the picture around the panel
 * is the frame's. The question's and the list's frames are written beside the binary.
 * MUTANT: gdi_dialog_end copies nothing -- the panel's place keeps no ground colour.
 * MUTANT: every button drawn as the cursor's -- both halves hold the cursor's colour. */
static void selftest_gdi_dialog(const char *argv0) {
    static uint32_t px[PSP_W * PSP_H];
    static MsgDialogOverlay msg;
    static SaveListOverlay list;
    static WCHAR lines60[60 * 8];
    const int w = 960, h = 544;
    BITMAPINFO src, dst;
    uint32_t *bits = NULL;
    GdiDialogPanel panel;
    DialogUiLines lines;
    for (uint32_t i = 0; i < (uint32_t)(PSP_W * PSP_H); i++)
        px[i] = 0x00404040u | ((i * 2654435761u) >> 8);
    memset(&src, 0, sizeof(src));
    src.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    src.bmiHeader.biWidth = PSP_W;
    src.bmiHeader.biHeight = -PSP_H;
    src.bmiHeader.biPlanes = 1;
    src.bmiHeader.biBitCount = 32;
    src.bmiHeader.biCompression = BI_RGB;
    dst = src;
    dst.bmiHeader.biWidth = w;
    dst.bmiHeader.biHeight = -h;
    memset(&panel, 0, sizeof(panel));
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP dib = CreateDIBSection(NULL, &dst, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    const size_t bytes = (size_t)w * (size_t)h * 4u;
    uint32_t *plain = (uint32_t *)malloc(bytes);
    assert(dc && dib && bits && plain);
    HGDIOBJ stock = SelectObject(dc, dib);
    assert(StretchDIBits(dc, 0, 0, w, h, 0, 0, PSP_W, PSP_H, px, &src, DIB_RGB_COLORS, SRCCOPY) > 0);
    GdiFlush();
    memcpy(plain, bits, bytes);

    /* A question, in Latin, Japanese and Korean, with the cursor on No and then on Yes. */
    for (int cursor = 1; cursor >= 0; cursor--) {
        gdi_test_text(&msg, L"Overwrite the save data?\n\x30BB\x30FC\x30D6\x3057\x307E\x3059\x304B\xFF1F\n"
                            L"\xC800\xC7A5\xD558\xC2DC\xACA0\xC2B5\xB2C8\xAE4C?", 1, cursor);
        assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN);
        const RECT at = panel.at;
        assert(lines.total == 3 && lines.shown == 3 && lines.first == 0);
        assert(at.left > 0 && at.top > 0 && at.right < w && at.bottom < h &&
               at.left == w - at.right && abs((int)(at.top - (h - at.bottom))) <= 1);
        /* The frame around the panel is untouched; the panel holds its ground, its words and the
         * cursor's button in one half only. */
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++)
                if (x < at.left || x >= at.right || y < at.top || y >= at.bottom)
                    assert(bits[(size_t)y * (size_t)w + (size_t)x] == plain[(size_t)y * (size_t)w + (size_t)x]);
        const int mid = (int)(at.left + at.right) / 2;
        const RECT left = { at.left, at.top, mid, at.bottom }, right = { mid, at.top, at.right, at.bottom };
        const size_t area = (size_t)(at.right - at.left) * (size_t)(at.bottom - at.top);
        assert(gdi_test_count(bits, w, &at, GDI_DIALOG_GROUND) > area / 2u);
        /* The words stand in the upper half, over the buttons: what is there is the ground, the
         * panel's edge and the letters. */
        const RECT upper = { at.left, at.top, at.right, (at.top + at.bottom) / 2 };
        const size_t upper_area = (size_t)(upper.right - upper.left) * (size_t)(upper.bottom - upper.top);
        assert(upper_area - gdi_test_count(bits, w, &upper, GDI_DIALOG_GROUND) -
                   gdi_test_count(bits, w, &upper, GDI_DIALOG_EDGE) > 100u);
        const size_t in_left = gdi_test_count(bits, w, &left, GDI_DIALOG_CURSOR);
        const size_t in_right = gdi_test_count(bits, w, &right, GDI_DIALOG_CURSOR);
        assert(cursor ? (in_right > 500u && in_left == 0u) : (in_left > 500u && in_right == 0u));
        if (cursor == 0) {
            char path[1024];
            (void)snprintf(path, sizeof(path), "%s.gdi_dialog.ppm", argv0);
            FILE *f = fopen(path, "wb");
            assert(f);
            fprintf(f, "P6\n%d %d\n255\n", w, h);
            for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
                const unsigned char rgb[3] = { (unsigned char)(bits[i] >> 16), (unsigned char)(bits[i] >> 8),
                                               (unsigned char)bits[i] };
                fwrite(rgb, 1, 3, f);
            }
            fclose(f);
            printf("gui-present-selftest: the GDI frame with a question is in %s\n", path);
        }
    }

    /* An OK-only notice has one button; an error dialog shows its code; a question the game gave
     * no text has its two buttons. */
    gdi_test_text(&msg, L"The data was saved.", 0, 0);
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN &&
           lines.total == 1 && gdi_test_count(bits, w, &panel.at, GDI_DIALOG_CURSOR) > 500u &&
           gdi_test_count(bits, w, &panel.at, GDI_DIALOG_BUTTON) == 0u);
    gdi_test_text(&msg, L"", 0, 0);
    msg.error_mode = 1;
    msg.error_code = 0x80110327u;
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN &&
           lines.total == 1);
    gdi_test_text(&msg, L"", 1, 1);
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN &&
           lines.total == 0 && gdi_test_count(bits, w, &panel.at, GDI_DIALOG_BUTTON) > 500u);

    /* Sixty lines scroll: the panel stays inside the window, starts at `top`, never past the end. */
    for (int i = 0; i < 60; i++)
        (void)swprintf(lines60 + wcslen(lines60), 8, L"Row %02d%ls", i + 1, i < 59 ? L"\n" : L"");
    gdi_test_text(&msg, lines60, 1, 1);
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN);
    assert(lines.total == 60 && lines.shown >= 1 && lines.shown < 60 && lines.first == 0 &&
           panel.at.top >= 0 && panel.at.bottom <= h);
    const int page = lines.shown;
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 7, NULL, &lines) == DIALOG_UI_DRAWN &&
           lines.first == 7 && lines.shown == page);
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 1000, NULL, &lines) == DIALOG_UI_DRAWN &&
           lines.first == 60 - page);
    /* The smallest window a person can make shows it too, and at least one line with the buttons. */
    assert(gdi_dialog_compose(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, &msg, 0, NULL,
                              &lines) == DIALOG_UI_DRAWN && lines.shown >= 1 &&
           panel.at.left >= 0 && panel.at.top >= 0 && panel.at.right <= DIALOG_UI_WINDOW_MIN_W &&
           panel.at.bottom <= DIALOG_UI_WINDOW_MIN_H);
    /* At a text size of 250 % (letters 40 pixels high, where the system's are 16) the smallest
     * window cannot hold a question or a list in those letters: they are drawn smaller until
     * they fit, with the buttons and at least one line or row. At that size alone there is no
     * room.
     * MUTANT: gdi_dialog_compose_sized returns the first result -- 250 % reports no room. */
    gdi_test_text(&msg, L"Overwrite the save data?", 1, 1);
    assert(gdi_dialog_compose_at(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, &msg, 0, NULL,
                                 &lines, 40) == DIALOG_UI_NO_ROOM);
    assert(gdi_dialog_compose_sized(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, &msg, 0, NULL,
                                    &lines, 40) == DIALOG_UI_DRAWN && lines.shown == 1 && lines.total == 1 &&
           panel.at.left >= 0 && panel.at.top >= 0 && panel.at.right <= DIALOG_UI_WINDOW_MIN_W &&
           panel.at.bottom <= DIALOG_UI_WINDOW_MIN_H);
    gdi_test_text(&msg, lines60, 1, 1);
    assert(gdi_dialog_compose_sized(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, &msg, 0, NULL,
                                    &lines, 40) == DIALOG_UI_DRAWN && lines.shown >= 1 && lines.total == 60 &&
           panel.at.bottom <= DIALOG_UI_WINDOW_MIN_H);
    /* No room for the buttons: this dialog's alone, nothing is composed and the frame is whole. */
    assert(gdi_test_dialog_frame(dc, 48, 24, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_NO_ROOM &&
           !panel.dc);

    /* A list of twelve saves with the cursor on the fifth: its rows around the cursor, one marked;
     * then its question about that save. */
    memset(&list, 0, sizeof(list));
    list.status = SAVELIST_OVERLAY_OPEN;
    list.mode = SAVELIST_MODE_DELETE;
    list.count = 12;
    list.cursor = 4;
    for (int i = 0; i < list.count; i++) {
        (void)snprintf(list.rows[i].name, sizeof(list.rows[i].name), "SLOT%02d", i + 1);
        (void)snprintf(list.rows[i].title, sizeof(list.rows[i].title), "Synthetic save %d", i + 1);
        (void)snprintf(list.rows[i].when, sizeof(list.rows[i].when), "2026-11-%02u 21:05", (unsigned)(i % 28 + 1));
        list.rows[i].exists = i % 5 != 3;
    }
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, NULL, 0, &list, &lines) == DIALOG_UI_DRAWN);
    assert(lines.total == 12 && lines.shown >= 3 && lines.shown <= SAVELIST_PAGE_ROWS && lines.first <= 4 &&
           lines.first + lines.shown > 4 && lines.first == savelist_first_row_of(&list, lines.shown));
    assert(gdi_test_count(bits, w, &panel.at, GDI_DIALOG_CURSOR) > 500u &&
           gdi_test_count(bits, w, &panel.at, GDI_DIALOG_BUTTON) > 2500u);
    {
        char path[1024];
        (void)snprintf(path, sizeof(path), "%s.gdi_save_list.ppm", argv0);
        FILE *f = fopen(path, "wb");
        assert(f);
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
            const unsigned char rgb[3] = { (unsigned char)(bits[i] >> 16), (unsigned char)(bits[i] >> 8),
                                           (unsigned char)bits[i] };
            fwrite(rgb, 1, 3, f);
        }
        fclose(f);
        printf("gui-present-selftest: the GDI frame with a save list is in %s\n", path);
    }
    assert(gdi_dialog_compose(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, NULL, 0, &list,
                              &lines) == DIALOG_UI_DRAWN && lines.shown >= 1 && lines.first <= 4 &&
           lines.first + lines.shown > 4 && panel.at.bottom <= DIALOG_UI_WINDOW_MIN_H);
    assert(gdi_dialog_compose_sized(&panel, dc, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H, NULL, 0, &list,
                                    &lines, 40) == DIALOG_UI_DRAWN && lines.shown >= 1 &&
           panel.at.bottom <= DIALOG_UI_WINDOW_MIN_H);
    assert(gdi_dialog_compose(&panel, dc, 48, 24, NULL, 0, &list, &lines) == DIALOG_UI_NO_ROOM);
    /* Its question carries the save it is about as a heading: one line more than the question
     * alone. */
    gdi_test_text(&msg, L"Delete this save data?", 1, 1);
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, &msg, 0, NULL, &lines) == DIALOG_UI_DRAWN);
    const int alone_h = (int)(panel.at.bottom - panel.at.top);
    list.status = SAVELIST_OVERLAY_CONFIRM;
    list.confirm = msg;
    assert(gdi_test_dialog_frame(dc, w, h, px, &src, &panel, NULL, 0, &list, &lines) == DIALOG_UI_DRAWN &&
           lines.total == 1 && (int)(panel.at.bottom - panel.at.top) > alone_h);
    /* Nothing open composes nothing. */
    list.status = SAVELIST_OVERLAY_IDLE;
    assert(gdi_dialog_compose(&panel, dc, w, h, NULL, 0, &list, &lines) == DIALOG_UI_FAILED && !panel.dc);

    /* The keys a dialog takes; a key's repeat is none. */
    assert(gdi_dialog_key(VK_RETURN, 0) == MSGDIALOG_KEY_SELECT && gdi_dialog_key('X', 0) == MSGDIALOG_KEY_SELECT &&
           gdi_dialog_key(VK_ESCAPE, 0) == MSGDIALOG_KEY_CANCEL && gdi_dialog_key('Z', 0) == MSGDIALOG_KEY_CANCEL &&
           gdi_dialog_key(VK_LEFT, 0) == MSGDIALOG_KEY_LEFT && gdi_dialog_key(VK_RIGHT, 0) == MSGDIALOG_KEY_RIGHT &&
           gdi_dialog_key(VK_UP, 0) == MSGDIALOG_KEY_UP && gdi_dialog_key(VK_DOWN, 0) == MSGDIALOG_KEY_DOWN &&
           gdi_dialog_key(VK_F1, 0) == -1 && gdi_dialog_key(VK_RETURN, (LPARAM)1 << 30) == -1);

    gdi_dialog_panel_release(&panel);
    SelectObject(dc, stock);
    DeleteObject(dib);
    DeleteDC(dc);
    free(plain);
}
#endif

#ifdef SR_SDL3VK
/* ---- the pause menu's developer pages (#314) --------------------------------------------
 * gui_pause_describe_vram and gui_pause_decode_vram against stubs of ge.c: every field ge.c
 * names reaches the page's model at its own place, and the page's window reaches the right
 * decoder unchanged. Every number is distinct, so two fields swapped fail. */
static GeVramSources s_stub_vram_now, s_stub_vram_taken[GE_VRAM_CAPTURE_MAX];
static uint32_t s_stub_vram_shown[4];
static unsigned s_stub_vram_count, s_stub_vram_infos;
static NkOverlayVramView s_stub_vram_view;
static int s_stub_vram_view_open;
static GeVramWindow s_stub_vram_window;
static int s_stub_vram_result, s_stub_vram_texture, s_stub_vram_index;
static unsigned s_stub_vram_decodes;

const NkOverlayVramView *nk_overlay_host_vram_view(const NkOverlayHost *host) {
    (void)host;
    return s_stub_vram_view_open ? &s_stub_vram_view : NULL;
}
void ge_vram_view_sources(uint32_t addr, uint32_t stride, uint32_t fmt, int valid, GeVramSources *out) {
    s_stub_vram_shown[0] = addr;
    s_stub_vram_shown[1] = stride;
    s_stub_vram_shown[2] = fmt;
    s_stub_vram_shown[3] = (uint32_t)valid;
    *out = s_stub_vram_now;
}
unsigned ge_vram_capture_count(void) { return s_stub_vram_count; }
int ge_vram_capture_info(unsigned index, uint32_t *vblank, GeVramSources *sources) {
    if (index >= s_stub_vram_infos) return 0;
    *vblank = 1000u + index;
    *sources = s_stub_vram_taken[index];
    return 1;
}
static int selftest_vram_decode(int index, int texture, const GeVramWindow *window, uint32_t *out,
                                size_t capacity, uint32_t *width, uint32_t *height) {
    assert(out == s_pause_vram_px &&
           capacity == (size_t)GE_VRAM_VIEW_MAX_WIDTH * GE_VRAM_VIEW_MAX_HEIGHT);
    s_stub_vram_decodes++;
    s_stub_vram_index = index;
    s_stub_vram_texture = texture;
    s_stub_vram_window = *window;
    if (s_stub_vram_result != GE_VRAM_VIEW_SHOWN) return s_stub_vram_result;
    out[0] = 0xff112233u;
    out[capacity - 1u] = 0xff445566u;   /* the whole buffer it was offered is there */
    *width = 37u;
    *height = 19u;
    return GE_VRAM_VIEW_SHOWN;
}
int ge_vram_view_decode(int texture, const GeVramWindow *window, uint32_t *out, size_t capacity,
                        uint32_t *width, uint32_t *height) {
    return selftest_vram_decode(-1, texture, window, out, capacity, width, height);
}
int ge_vram_capture_decode(unsigned index, int texture, const GeVramWindow *window, uint32_t *out,
                           size_t capacity, uint32_t *width, uint32_t *height) {
    return selftest_vram_decode((int)index, texture, window, out, capacity, width, height);
}

uint64_t nk_ui_image_new_serial(void) {
    static uint64_t serial;
    return ++serial;
}

static GeVramSources selftest_vram_sources(uint32_t seed, unsigned absent, int swizzled) {
    GeVramSources s;
    memset(&s, 0, sizeof(s));
    for (uint32_t i = 0; i < GE_VRAM_VIEW_SOURCES; i++) {
        const uint32_t base = seed + i * 10u;
        s.window[i] = (GeVramWindow){ base + 1u, base + 2u, base + 3u, base + 4u, base + 5u };
        s.present[i] = i != absent;
    }
    s.texture_swizzled = (uint8_t)swizzled;
    return s;
}

static void selftest_vram_sources_match(uint32_t seed, unsigned absent, int swizzled,
                                        const NkOverlayVramSurface *sources, const bool *present,
                                        bool got_swizzled) {
    for (uint32_t i = 0; i < GE_VRAM_VIEW_SOURCES; i++) {
        const uint32_t base = seed + i * 10u;
        assert(sources[i].addr == base + 1u && sources[i].stride == base + 2u);
        assert(sources[i].width == base + 3u && sources[i].height == base + 4u);
        assert(sources[i].format == base + 5u);
        assert(present[i] == (i != absent));
    }
    assert(got_swizzled == (swizzled != 0));
}

static void selftest_pause_vram_describe(void) {
    s_shown_fb.addr = 0x04044000u;
    s_shown_fb.stride = 512u;
    s_shown_fb.fmt = 3;
    s_shown_fb.valid = 1;
    s_stub_vram_now = selftest_vram_sources(100u, 2u, 1);
    s_stub_vram_taken[0] = selftest_vram_sources(200u, 0u, 0);
    s_stub_vram_taken[1] = selftest_vram_sources(300u, 3u, 1);
    s_stub_vram_count = s_stub_vram_infos = 2u;
    gui_pause_describe_vram();
    assert(s_stub_vram_shown[0] == 0x04044000u && s_stub_vram_shown[1] == 512u);
    assert(s_stub_vram_shown[2] == 3u && s_stub_vram_shown[3] == 1u);
    selftest_vram_sources_match(100u, 2u, 1, s_pause_vram.sources, s_pause_vram.present,
                                s_pause_vram.texture_swizzled);
    assert(s_pause_vram.capture_count == 2u && s_pause_vram.captures == s_pause_vram_captures);
    for (unsigned i = 0; i < 2u; i++) {
        const NkOverlayVramCapture *c = &s_pause_vram.captures[i];
        assert(c->vblank == 1000u + i);
        selftest_vram_sources_match(200u + 100u * i, i ? 3u : 0u, i ? 1 : 0, c->sources, c->present,
                                    c->texture_swizzled);
    }
    /* A capture ge.c no longer names ends the list; none leaves the page without a Capture row. */
    s_stub_vram_infos = 1u;
    gui_pause_describe_vram();
    assert(s_pause_vram.capture_count == 1u);
    s_stub_vram_count = s_stub_vram_infos = 0u;
    gui_pause_describe_vram();
    assert(s_pause_vram.capture_count == 0u && s_pause_vram.captures == NULL);
}

static void selftest_pause_vram_decode(void) {
    static const int refusals[] = {
        GE_VRAM_VIEW_UNREADABLE, GE_VRAM_VIEW_TEXTURE_REFUSED, GE_VRAM_VIEW_NO_ROOM,
        GE_VRAM_VIEW_CAPTURE_LOST, GE_VRAM_VIEW_CAPTURE_TEXTURE
    };
    /* No page, or a page with no window yet, decodes nothing. */
    s_stub_vram_view_open = 0;
    gui_pause_decode_vram();
    s_stub_vram_view_open = 1;
    memset(&s_stub_vram_view, 0, sizeof(s_stub_vram_view));
    gui_pause_decode_vram();
    assert(s_stub_vram_decodes == 0u && !s_pause_vram.image && !s_pause_vram.note);

    s_stub_vram_view.chosen = true;
    s_stub_vram_view.view = (NkOverlayVramSurface){ 0x04001000u, 256u, 240u, 136u, 1u };
    for (int capture = 0; capture <= 2; capture += 2) {
        for (int source = 0; source <= NK_OVERLAY_VRAM_CUSTOM; source++) {
            const uint64_t serial = s_pause_vram_image.serial;
            s_stub_vram_view.source = source;
            s_stub_vram_view.capture = capture;
            s_stub_vram_result = GE_VRAM_VIEW_SHOWN;
            gui_pause_decode_vram();
            assert(s_stub_vram_index == capture - 1);   /* -1: guest memory now */
            assert(s_stub_vram_texture == (source == NK_OVERLAY_VRAM_TEXTURE));
            assert(s_stub_vram_window.addr == 0x04001000u && s_stub_vram_window.stride == 256u);
            assert(s_stub_vram_window.width == 240u && s_stub_vram_window.height == 136u);
            assert(s_stub_vram_window.format == 1u);
            assert(s_pause_vram.image == &s_pause_vram_image && !s_pause_vram.note);
            assert(s_pause_vram_image.width == 37u && s_pause_vram_image.height == 19u);
            assert(s_pause_vram_image.rgba_pm == (uint8_t *)s_pause_vram_px);
            assert(s_pause_vram_image.serial != serial);   /* the page uploads the new picture */
        }
        /* A refusal takes the previous picture away and says why. */
        for (size_t i = 0; i < sizeof(refusals) / sizeof(refusals[0]); i++) {
            s_stub_vram_result = refusals[i];
            gui_pause_decode_vram();
            assert(!s_pause_vram.image && s_pause_vram.note && s_pause_vram.note[0]);
        }
    }
    assert(s_stub_vram_decodes == 2u * (NK_OVERLAY_VRAM_CUSTOM + 1u + 5u));
    free(s_pause_vram_px);
    s_pause_vram_px = NULL;
    s_pause_vram.image = NULL;
    fprintf(stderr, "gui-present-selftest: developer pages' VRAM model and decode OK\n");
}

/* gui_pause_describe_profile against stubs of perf.c: the counters come on once, the rows and the
 * bars of the closed intervals reach the page (bars oldest first), and nothing but the note shows
 * before an interval has closed. */
static SrPerfHistory s_stub_history;
static unsigned s_stub_counters_on;
void sr_perf_enable_counters(void) {
    s_stub_counters_on++;
    sr_perf_enabled = 1;
}
const SrPerfHistory *sr_perf_history(void) { return &s_stub_history; }
const SrPerfLiveInterval *sr_perf_history_at(const SrPerfHistory *history, unsigned age) {
    assert(history == &s_stub_history);
    return age < history->count ? &history->slot[history->count - 1u - age] : NULL;
}
unsigned sr_perf_live_rows(const SrPerfLiveInterval *interval, SrPerfLiveRow *rows, unsigned max) {
    assert(max == SR_PERF_LIVE_ROWS);
    if (!interval) return 0;
    for (unsigned i = 0; i < SR_PERF_LIVE_ROWS; i++) {
        snprintf(rows[i].label, sizeof(rows[i].label), "row %u", i);
        snprintf(rows[i].value, sizeof(rows[i].value), "value %u", i);
    }
    return SR_PERF_LIVE_ROWS;
}
unsigned sr_perf_top_transitions(unsigned direction, SrPerfTopPc *out, unsigned max) {
    assert(max == 1u && direction < 2u);
    *out = (SrPerfTopPc){ 0x1000u + direction, 5u + direction, 0u, "stale-block" };
    return 1;
}

/* recomp.c's block counts: none until the test sets some. */
static unsigned s_stub_hot_blocks, s_stub_hot_scans;
unsigned sr_profile_top_blocks(SrProfBlock *out, unsigned max, uint64_t *total) {
    s_stub_hot_scans++;
    assert(max == NK_OVERLAY_PROFILE_HOT_BLOCKS && s_stub_hot_blocks <= max);
    for (unsigned i = 0; i < s_stub_hot_blocks; i++)
        out[i] = (SrProfBlock){ 0x2000u + 4u * i, 500u - 100u * i };
    *total = s_stub_hot_blocks ? 1000u : 0u;
    return s_stub_hot_blocks;
}

static void selftest_pause_profile(void) {
    const NkOverlayProfile *p = &s_pause_profile;
    const int was_enabled = sr_perf_enabled;
    sr_perf_enabled = 0;
    gui_pause_describe_profile();
    assert(s_stub_counters_on == 1u && p->row_count == 0u && p->bar_count == 0u && p->note[0]);
    gui_pause_describe_profile();
    assert(s_stub_counters_on == 1u);   /* on already: left alone */
    s_stub_history.count = 2u;
    s_stub_history.slot[0] = (SrPerfLiveInterval){ .wall_ns = 1000u, .cpu_ns = 100u,
        .ge_wait_ns = 200u, .present_ns = 300u, .idle_ns = 400u };
    s_stub_history.slot[1] = (SrPerfLiveInterval){ .wall_ns = 1000u, .cpu_ns = 500u };
    gui_pause_describe_profile();
    assert(p->row_count == SR_PERF_LIVE_ROWS + 2u);
    assert(strcmp(p->rows[7].label, "row 7") == 0 && strcmp(p->rows[7].value, "value 7") == 0);
    assert(strcmp(p->rows[8].value, "0x00001000 x5 stale-block") == 0);
    assert(strcmp(p->rows[9].value, "0x00001001 x6 stale-block") == 0);
    assert(p->bar_count == 2u);
    assert(p->bars[0][NK_OVERLAY_PROFILE_CPU] == 0.1f && p->bars[0][NK_OVERLAY_PROFILE_GE_WAIT] == 0.2f);
    assert(p->bars[0][NK_OVERLAY_PROFILE_PRESENT] == 0.3f && p->bars[0][NK_OVERLAY_PROFILE_IDLE] == 0.4f);
    assert(p->bars[1][NK_OVERLAY_PROFILE_CPU] == 0.5f);
    assert(!strstr(p->note, "Hot blocks"));
    s_stub_hot_blocks = NK_OVERLAY_PROFILE_HOT_BLOCKS;   /* a run with SR_PROFILE */
    gui_pause_describe_profile();
    assert(p->row_count == NK_OVERLAY_PROFILE_ROWS - 1u && strstr(p->note, "Hot blocks"));
    assert(strcmp(p->rows[10].label, "Hot block 1") == 0);
    assert(strcmp(p->rows[10].value, "0x00002000  50.0% of block entries") == 0);
    assert(strcmp(p->rows[12].label, "Hot block 3") == 0);
    assert(strcmp(p->rows[12].value, "0x00002008  30.0% of block entries") == 0);
    s_stub_history.slot[1].content_changed = 20u;        /* and with SR_CONTENT_CADENCE */
    s_stub_history.slot[1].content_repeated = 39u;
    s_stub_history.slot[1].content_missing = 1u;
    gui_pause_describe_profile();
    assert(p->row_count == NK_OVERLAY_PROFILE_ROWS && strcmp(p->rows[10].label, "Picture") == 0);
    assert(strcmp(p->rows[10].value, "20 changed  39 repeated  1 not sampled") == 0);
    assert(strcmp(p->rows[11].label, "Hot block 1") == 0);

    /* The scheduler stops the guest during a pause (#5042). Redrawing that page should
     * scan the block table once. A new pause and a running menu need fresh counts. */
    const int sdl3 = s_sdl3;
    s_sdl3 = 1;
    s_stub_hot_scans = 0;
    pause_test_open(16683333ull);
    gui_pause_describe_profile();
    gui_pause_describe_profile();
    assert(s_stub_hot_scans == 1u && p->row_count == NK_OVERLAY_PROFILE_ROWS);
    assert(strcmp(p->rows[13].value, "0x00002008  30.0% of block entries") == 0);
    gui_pause_leave();
    s_stub_hot_blocks = 0;
    pause_test_open(16683333ull);
    gui_pause_describe_profile();
    assert(s_stub_hot_scans == 2u && !strstr(p->note, "Hot blocks"));
    gui_pause_leave();
    s_pause_host = NULL;
    s_pause_host_tried = 0;
    s_sdl3 = sdl3;
    s_running_menu = 1;
    gui_pause_describe_profile();
    s_stub_hot_blocks = 1;
    gui_pause_describe_profile();
    assert(s_stub_hot_scans == 4u && p->row_count == 12u);
    s_running_menu = 0;
    sr_perf_enabled = was_enabled;
    fprintf(stderr, "gui-present-selftest: developer pages' profile model OK\n");
}
#endif

/* ---- the CPU presenters' framebuffer span (display_cpu_source_current) ------------------
 * convert_fb_pixels reads PSP_W pixels from each of PSP_H rows, stride pixels apart. The span
 * the presenters validate must hold all of them, also for a stride under PSP_W, which
 * sceDisplaySetFrameBuf accepts (any multiple of 64): there the rows overlap and the last one
 * ends (PSP_H - 1) * stride + PSP_W pixels in, past stride * PSP_H. No GE read is pending, so
 * the lazy read barrier is never asked for. */
volatile int g_sr_vram_read_pending = 0;
void sr_ge_vram_read_prepare(uint32_t physical_addr, uint32_t width) {
    (void)physical_addr;
    (void)width;
    abort();
}

static void selftest_cpu_source_span_covers_the_read(void) {
    const uint32_t arena_end = 0x0c000000u;
    /* stride 64, 8888: the read is (271 * 64 + 480) * 4 = 0x11680 bytes, more than 64 * 272 * 4. */
    const uint32_t read64 = (271u * 64u + 480u) * 4u;
    assert(read64 > 64u * 272u * 4u);
    assert(display_cpu_source_current(arena_end - read64, 3, 64u));
    assert(!display_cpu_source_current(arena_end - read64 + 4u, 3, 64u));
    assert(!display_cpu_source_current(arena_end - 64u * 272u * 4u, 3, 64u));
    /* The same for a 16-bit format at stride 256. */
    const uint32_t read256 = (271u * 256u + 480u) * 2u;
    assert(display_cpu_source_current(arena_end - read256, 0, 256u));
    assert(!display_cpu_source_current(arena_end - 256u * 272u * 2u, 1, 256u));
    /* At the usual stride the whole stride * PSP_H span is still required. */
    assert(display_cpu_source_current(arena_end - 512u * 272u * 4u, 3, 512u));
    assert(!display_cpu_source_current(arena_end - 512u * 272u * 4u + 4u, 3, 512u));
    assert(!display_cpu_source_current(0x08000000u, 4, 512u));
    assert(!display_cpu_source_current(0x08000000u, 3, 0u));
}

/* The unset SR_FPS_CAP default is the PSP scanout period, not a slower title-specific
 * rate: a guest may submit a framebuffer several times per scanout and every submission
 * past the next output slot is dropped rather than delaying the guest. */
/* ---- the dialog host decision (#3389): gui_dialog_host as the runtime calls it -------------------
 * A message dialog or a savedata list waits on a person only when this answers 1. The cases
 * that must answer 0 at once, before the in-game UI is even made: a hidden window, a headless
 * presenter, every kind of automated run, no SDL3 presenter, and SR_DIALOG_UI=0. */
static void selftest_dialog_env(const char *name, const char *value) {
#ifdef _WIN32
    assert(_putenv_s(name, value ? value : "") == 0);
#else
    assert((value ? setenv(name, value, 1) : unsetenv(name)) == 0);
#endif
}

static uint32_t s_selftest_vcount;
uint32_t sr_display_vcount(void) { return s_selftest_vcount; }

#ifdef SR_VIDEOREC_SELFTEST
/* Two NEXTFRAME flips reach the presenter only 1 ms apart on the host (#6109).
 * As in sr_vblank_tick, offer each picture before writing its VBLANK. */
static void selftest_recording_slots(const char *exe) {
    char dir[900], path[940];
    int n = snprintf(dir, sizeof dir, "%s.recording", exe);
    assert(n > 0 && (size_t)n < sizeof dir);
    selftest_dialog_env("SR_VIDEOREC_DIR", dir);
    selftest_dialog_env("SR_VIDEOREC_CODEC", "raw");
    selftest_dialog_env("SR_VIDEOREC_START", NULL);
    selftest_dialog_env("SR_DETERMINISTIC_CLOCK", "1");
    assert(sr_videorec_test_start_from_env());
    selftest_reset_slots(NULL);
    const uint32_t pictures[] = { 0x00112233u, 0x00445566u };
    for (uint32_t i = 0; i < 2; i++) {
        s_selftest_vcount = i;
        sr_videorec_guest_flip();
        if (present_slot_due_at(SELFTEST_T0_NS + i * SELFTEST_MS_NS))
            sr_videorec_frame(&pictures[i], 1, 1, 4, SR_CAP_ORDER_BGRX);
        sr_videorec_vblank(i, i * SR_DISPLAY_PERIOD_US);
    }
    /* Host time alone cannot open another slot for the same VCOUNT. */
    int duplicate = present_slot_due_at(SELFTEST_T0_NS + 2u * PSP_SCANOUT_PERIOD_NS);
    assert(sr_videorec_finish());
    SrVideoRecStats stats;
    sr_videorec_test_stats(&stats);
    assert(stats.frames == 2 && stats.new_frames == 2 && stats.repeat_frames == 0);
    assert(stats.first_vcount == 0 && stats.guest_flips == 2 && !duplicate);
    snprintf(path, sizeof path, "%s/video.bgr0", dir);
    FILE *f = fopen(path, "rb");
    uint32_t written[2];
    assert(f && fread(written, sizeof written, 1, f) == 1);
    assert(fclose(f) == 0 && memcmp(written, pictures, sizeof pictures) == 0);
    selftest_dialog_env("SR_VIDEOREC_DIR", NULL);
    selftest_dialog_env("SR_VIDEOREC_CODEC", NULL);
    selftest_dialog_env("SR_DETERMINISTIC_CLOCK", NULL);
    sr_videorec_test_reset();
    /* With recording off, the same two submissions still share a host slot. */
    assert(present_slot_due_at(SELFTEST_T0_NS));
    assert(!present_slot_due_at(SELFTEST_T0_NS + SELFTEST_MS_NS));
    selftest_reset_slots(NULL);
}
#else
/* The Lite pause-menu harness links no recorder. */
int sr_videorec_active(void) { return 0; }
#endif

static int s_stub_msg_active;
static int s_stub_list_active;
static unsigned s_stub_dialog_draw_fails;
static unsigned s_stub_dialog_draw_oks;
static unsigned s_stub_dialog_unshown;
#ifdef SR_SDL3VK
int sr_osk_overlay_active(void) { return s_stub_osk_active; }
#else
int sr_osk_overlay_active(void) { return 0; }
#endif
int sr_dialog_ui_active(void) { return s_stub_msg_active || s_stub_list_active; }
void sr_dialog_ui_abandon(const char *why) {
    (void)why;
    s_stub_dialog_draw_fails++;
    s_stub_msg_active = 0;
    s_stub_list_active = 0;
}
void sr_dialog_ui_unshown(const char *why) {
    assert(why && why[0]);
    s_stub_dialog_unshown++;
    s_stub_msg_active = 0;
    s_stub_list_active = 0;
}
void sr_dialog_ui_drawn(int drawn) {
    if (drawn) {
        s_stub_dialog_draw_oks++;
        return;
    }
    sr_dialog_ui_abandon(NULL);
}
static unsigned s_stub_dialog_shown_whole;
void sr_dialog_ui_shown_whole(void) {
    s_stub_dialog_shown_whole++;
    sr_dialog_ui_drawn(1);
}

static MsgDialogOverlay s_stub_msg_view;
static SaveListOverlay s_stub_list_view;
static DialogUiLines s_stub_dialog_lines;
int sr_msgdialog_overlay_active(void) { return s_stub_msg_active; }
int sr_dialog_ui_msg_awaiting_draw(void) { return 0; }
int sr_dialog_ui_msg_top(void) { return s_stub_dialog_lines.first; }
void sr_dialog_ui_msg_lines(const DialogUiLines *lines) { s_stub_dialog_lines = *lines; }
const MsgDialogOverlay *sr_msgdialog_overlay_view(void) { return &s_stub_msg_view; }
int sr_savelist_overlay_active(void) { return s_stub_list_active; }
const SaveListOverlay *sr_savelist_overlay_view(void) { return &s_stub_list_view; }

#ifdef SR_SDL3VK
static int s_stub_ace_ui_record_result = 1;
static DialogUiResult s_stub_ace_ui_dialog = DIALOG_UI_DRAWN;   /* when the record drew */
static int s_stub_ace_ui_last_top;
static int s_stub_ace_ui_omits_notice;
static int s_stub_ace_ui_omits_toast;   /* a dialog leaves the message no room */
static unsigned s_stub_ace_ui_record_calls;
static int s_stub_ace_ui_last_had_dialog;
static int s_stub_ace_ui_last_had_list;
static char s_stub_ace_ui_last_notice_head[64];
static char s_stub_ace_ui_last_toast_head[64], s_stub_ace_ui_last_toast[256];
int sdl3vk_app_backgrounded(void) { return 0; }
int sdl3vk_input_claimed(void) { return s_stub_input_claimed; }
uint32_t sdl3vk_take_pad_pulses(void) { return 0u; }
const OskOverlay *sr_osk_overlay_view(void) { return NULL; }
static const char *s_stub_cheats_marker;
static int s_stub_cheats_marker_drawn;
static unsigned s_stub_cheats_marker_presents;
const char *sr_cheats_marker(void) { return s_stub_cheats_marker; }
void sr_cheats_marker_drawn(int drawn) { s_stub_cheats_marker_drawn = drawn; }
void sr_cheats_marker_presented(void) { s_stub_cheats_marker_presents++; }
int sdl3vk_window_scales(float *display_scale, float *pixels_per_point) {
    if (display_scale) *display_scale = 1.0f;
    if (pixels_per_point) *pixels_per_point = 1.0f;
    return 1;
}
int sdl3vk_hud_mode(void) { return SDL3VK_HUD_OFF; }
int sdl3vk_touch_pad_view(int pixel_w, int pixel_h, NkTouchPadView *out) {
    (void)pixel_w;
    (void)pixel_h;
    (void)out;
    return 0;
}
const char *sdl3vk_logic_notice_text(char *buf, size_t cap, unsigned rate) {
    (void)rate;
    if (buf && cap) buf[0] = '\0';
    return NULL;
}
bool nk_platform_high_contrast(void) { return true; }
bool nk_overlay_reduced_motion(void) { return s_pt.reduce_motion; }
bool nk_overlay_system_choice(const char *choice, bool system) { (void)choice; return system; }
int ace_ui_frame_wants(const AceUiFrame *frame) {
    return frame && (frame->dialog != NULL || frame->save_list != NULL ||
                     frame->host_notice != NULL || frame->cheats_marker != NULL ||
                     (frame->host_toast != NULL && frame->host_toast[0]));
}
int ace_ui_record(AceUi *ui, const AceUiTarget *target, const AceUiFrame *frame,
                  DialogUiReport *dialog, int *notice_drawn) {
    (void)ui;
    (void)target;
    assert(frame && frame->high_contrast);
    s_stub_ace_ui_record_calls++;
    s_stub_ace_ui_last_had_dialog = frame && frame->dialog != NULL;
    s_stub_ace_ui_last_had_list = frame && frame->save_list != NULL;
    snprintf(s_stub_ace_ui_last_notice_head, sizeof s_stub_ace_ui_last_notice_head, "%s",
             frame->host_notice_head ? frame->host_notice_head : "");
    snprintf(s_stub_ace_ui_last_toast_head, sizeof s_stub_ace_ui_last_toast_head, "%s",
             frame->host_toast_head ? frame->host_toast_head : "");
    snprintf(s_stub_ace_ui_last_toast, sizeof s_stub_ace_ui_last_toast, "%s",
             frame->host_toast ? frame->host_toast : "");
    if (frame->host_toast_shown)
        *frame->host_toast_shown = frame->host_toast && s_stub_ace_ui_record_result && !s_stub_ace_ui_omits_toast;
    s_stub_ace_ui_last_top = frame->dialog_top;
    dialog->result = s_stub_ace_ui_record_result ? s_stub_ace_ui_dialog : DIALOG_UI_FAILED;
    dialog->lines = (DialogUiLines){ 4, 14, 60 };
    *notice_drawn = frame->host_notice && s_stub_ace_ui_record_result && !s_stub_ace_ui_omits_notice;
    return s_stub_ace_ui_record_result;
}

/* ---- the pause menu's base picture and the display cutout (#5939) ------------------------------
 * A phone turned from one landscape to the other while paused: the window keeps its size and the
 * cutout changes sides. The kept picture must say that it is out of date and, composed again,
 * match one made fresh. */
static Sdl3VkInsets s_stub_inset;

Sdl3VkInsets sdl3vk_present_inset(int dw, int dh) {
    (void)dw;
    (void)dh;
    return s_stub_inset;
}
/* The picture beside the strips; the real fit is sdl3vk.c's, tested there. */
Sdl3VkPresentPlan sdl3vk_window_plan(int srcw, int srch, int dw, int dh) {
    (void)srcw;
    (void)srch;
    const Sdl3VkInsets inset = s_stub_inset;
    return (Sdl3VkPresentPlan){ .x = inset.left, .y = inset.top, .w = dw - inset.left - inset.right,
                                .h = dh - inset.top - inset.bottom, .prescale = 1 };
}
const NkUiTheme *nk_ui_theme_n1(void) {
    static const NkUiTheme theme = { .scrim = 0x00000080u };
    return &theme;
}

static int pause_base_same(const SDL_Surface *a, const SDL_Surface *b) {
    assert(a->w == b->w && a->h == b->h && a->format == b->format);
    for (int y = 0; y < a->h; y++)
        if (memcmp((const uint8_t *)a->pixels + y * a->pitch,
                   (const uint8_t *)b->pixels + y * b->pitch, (size_t)a->w * 4u) != 0)
            return 0;
    return 1;
}

static SDL_Surface *pause_base_fresh(int cw, int ch, int w, int h) {
    SDL_DestroySurface(s_pause_base);
    s_pause_base = NULL;
    assert(gui_pause_compose_base(cw, ch, SDL_PIXELFORMAT_RGBA32, w, h));
    SDL_Surface *copy = SDL_DuplicateSurface(s_pause_base);
    assert(copy);
    return copy;
}

static void selftest_pause_base_follows_the_cutout(void) {
    static const Sdl3VkInsets left = { 110, 0, 0, 0 }, right = { 0, 0, 110, 0 };
    static const int canvas[][2] = { { 1200, 540 }, { 600, 270 } };   /* the window's size, and smaller */
    s_px = s_pause_test_px;
    s_pause_have_frame = 1;
    for (int i = 0; i < PSP_W * PSP_H; i++) s_px[i] = 0x00FFFFFFu;
    assert(!gui_pause_cutout_moved());   /* no picture yet: nothing to be out of date */
    for (size_t c = 0; c < sizeof(canvas) / sizeof(canvas[0]); c++) {
        const int cw = canvas[c][0], ch = canvas[c][1];
        s_stub_inset = right;
        SDL_Surface *want = pause_base_fresh(cw, ch, 1200, 540);
        s_stub_inset = left;
        SDL_Surface *before = pause_base_fresh(cw, ch, 1200, 540);
        assert(!pause_base_same(before, want));
        assert(!gui_pause_cutout_moved());
        s_stub_inset = right;
        assert(gui_pause_cutout_moved());
        assert(gui_pause_compose_base(cw, ch, SDL_PIXELFORMAT_RGBA32, 1200, 540));
        assert(pause_base_same(s_pause_base, want));
        assert(!gui_pause_cutout_moved());
        SDL_DestroySurface(before);
        SDL_DestroySurface(want);
    }
    /* Each strip on its own: a turn changes two of them at once, so it hides one not looked at. */
    static const Sdl3VkInsets one[] = { { 40, 0, 0, 0 }, { 0, 40, 0, 0 }, { 0, 0, 40, 0 }, { 0, 0, 0, 40 } };
    for (size_t i = 0; i < sizeof(one) / sizeof(one[0]); i++) {
        s_stub_inset = (Sdl3VkInsets){ 0, 0, 0, 0 };
        assert(gui_pause_compose_base(600, 270, SDL_PIXELFORMAT_RGBA32, 1200, 540));
        assert(!gui_pause_cutout_moved());
        s_stub_inset = one[i];
        assert(gui_pause_cutout_moved());
    }
    SDL_DestroySurface(s_pause_base);
    s_pause_base = NULL;
    s_pause_have_frame = 0;
    s_stub_inset = (Sdl3VkInsets){ 0, 0, 0, 0 };
}

/* ---- the system screen keyboard's Enter (#4003): sr_gui_feed_keyboard as the presenter calls
 * it. With the in-window keyboard open, a physical Enter is the keyboard's to judge (ENTER), and
 * the screen keyboard's Enter (DONE) and Tab answer with the text (CONFIRM), the same confirm
 * Start gives, so the guest's OSK gets its text; the whole in-window keyboard is the area asked
 * to stay above the screen keyboard. A dialog takes DONE as its select, and asks for no rows. */

/* How far Android pans a window of win_h pixels up for a focused area (top to bottom) when its
 * soft keyboard leaves the first `visible` pixels: an area that does not fit is left where it is
 * (ViewRootImpl.scrollToRectOrFocus). */
static int selftest_android_pan(int top, int bottom, int visible) {
    if (bottom - top > visible || bottom <= visible) return 0;
    return bottom - visible;
}

/* #5527: with the rows gui_claim_keyboard asked for, the text field is in view above a soft
 * keyboard that takes half of a landscape window, and all of the in-window keyboard is above one
 * that takes 40 % of a portrait window. */
static void selftest_screen_keyboard_leaves_the_name(int y0, int y1) {
    static const struct { int pic_top, pic_h, visible, whole; } win[] = {
        { 0, 1080, 540, 0 },        /* 1920x1080, the picture fills the height */
        { 865, 612, 1405, 1 },      /* 1080x2342, the picture is centered */
    };
    for (int i = 0; i < 2; i++) {
        const int top = win[i].pic_top + y0 * win[i].pic_h / PSP_H;
        const int bottom = win[i].pic_top + y1 * win[i].pic_h / PSP_H;
        const int pan = selftest_android_pan(top, bottom, win[i].visible);
        const int field_top = win[i].pic_top + OSK_PAINT_FIELD_Y * win[i].pic_h / PSP_H - pan;
        const int field_bottom = win[i].pic_top +
            (OSK_PAINT_FIELD_Y + OSK_PAINT_FIELD_H) * win[i].pic_h / PSP_H - pan;
        assert(field_top >= 0 && field_bottom <= win[i].visible);
        if (win[i].whole) assert(win[i].pic_top + win[i].pic_h - pan <= win[i].visible);
    }
}

static void selftest_screen_keyboard_enter_finishes(void) {
    static const int sent[] = { SDL3VK_KEY_ENTER, SDL3VK_KEY_DONE, SDL3VK_KEY_TAB,
                                SDL3VK_KEY_HOME, SDL3VK_KEY_END, SDL3VK_KEY_SELECT };
    s_stub_osk_active = 1;
    s_stub_text_claim_expected = 1;
    s_stub_keys_expected = 1;
    s_stub_key_count = 0;
    for (int i = 0; i < 6; i++) s_stub_keys[s_stub_key_count++] = (Sdl3VkKeyEvent){ sent[i], 0u, 0 };
    s_stub_osk_cell = -1;
    s_stub_keys[s_stub_key_count++] = (Sdl3VkKeyEvent){ SDL3VK_KEY_CELL, 37u, 73 };
    s_stub_osk_key_count = s_stub_dialog_key_count = 0;
    gui_claim_keyboard();
    assert(s_stub_text_claim && s_stub_key_count == 7);
    sr_gui_feed_keyboard();
    assert(s_stub_text_claim == 1);
    assert(s_stub_text_rows[1] > s_stub_text_rows[0]);
    selftest_screen_keyboard_leaves_the_name(s_stub_text_rows[0], s_stub_text_rows[1]);
    assert(s_stub_osk_cell == 37);
    assert(s_stub_osk_key_count == 6 && s_stub_dialog_key_count == 0);
    assert(s_stub_osk_keys[0] == OSK_KEY_ENTER);
    assert(s_stub_osk_keys[1] == OSK_KEY_CONFIRM);
    assert(s_stub_osk_keys[2] == OSK_KEY_CONFIRM);
    /* Home, End and a key set to Cross reach the keyboard as themselves (#5932). */
    assert(s_stub_osk_keys[3] == OSK_KEY_HOME);
    assert(s_stub_osk_keys[4] == OSK_KEY_END);
    assert(s_stub_osk_keys[5] == OSK_KEY_SELECT);

    s_stub_osk_active = 0;
    s_stub_msg_active = 1;
    s_stub_keys[0] = (Sdl3VkKeyEvent){ SDL3VK_KEY_DONE, 0u, 0 };
    s_stub_key_count = 1;
    s_stub_osk_cell = -1;
    s_stub_keys[s_stub_key_count++] = (Sdl3VkKeyEvent){ SDL3VK_KEY_CELL, 37u, 73 };
    s_stub_osk_key_count = s_stub_dialog_key_count = 0;
    sr_gui_feed_keyboard();
    assert(s_stub_text_claim == 1);
    assert(s_stub_text_rows[0] == 0 && s_stub_text_rows[1] == 0);
    assert(s_stub_osk_cell == -1);
    assert(s_stub_osk_key_count == 0 && s_stub_dialog_key_count == 1);
    assert(s_stub_dialog_keys[0] == MSGDIALOG_KEY_SELECT);

    /* A finger's tap and drag reach the dialog with the question they were made on (#5933). */
    s_stub_dialog_tap = s_stub_dialog_scroll = -1;
    s_stub_keys[0] = (Sdl3VkKeyEvent){ SDL3VK_KEY_DIALOG_TAP, DIALOG_TAP_ROW + 2, 91 };
    s_stub_keys[1] = (Sdl3VkKeyEvent){ SDL3VK_KEY_DIALOG_SCROLL, 14u, 91 };
    s_stub_key_count = 2;
    sr_gui_feed_keyboard();
    assert(s_stub_dialog_tap == DIALOG_TAP_ROW + 2 && s_stub_dialog_scroll == 14);
    assert(s_stub_dialog_key_count == 1);

    s_stub_msg_active = 0;
    sr_gui_feed_keyboard();
    assert(s_stub_text_claim == 0);
    s_stub_keys_expected = 0;
    s_stub_text_claim_expected = 0;
}

/* #5722: a key pressed after the in-window keyboard opened reaches it in the first pump that
 * reads the key, and is no button of the game's. With no keyboard open the key is the game's,
 * and the pause overlay's own pump claims nothing for the keyboard. */
static void selftest_pump_gives_the_first_keys_to_the_keyboard(void) {
    static const struct { int key; OskKey osk; } answers[] = {
        { SDL3VK_KEY_TAB, OSK_KEY_CONFIRM }, { SDL3VK_KEY_ESCAPE, OSK_KEY_CANCEL },
    };
    s_stub_pulse = 0u;
    for (int i = 0; i < 2; i++) {
        s_stub_waiting_keys[0] = answers[i].key;
        s_stub_waiting_key_count = 1;
        gui_pump_sdl3();
        assert(s_stub_text_claim == 0 && s_stub_pulse == 0x8u);
        s_stub_pulse = 0u;

        s_stub_osk_active = 1;
        s_stub_input_claimed = 1;
        gui_pump_sdl3();
        assert(s_stub_text_claim == 0);
        s_stub_input_claimed = 0;

        s_stub_text_claim_expected = s_stub_keys_expected = 1;
        s_stub_osk_key_count = 0;
        s_stub_waiting_keys[0] = SDL3VK_KEY_DOWN;
        s_stub_waiting_keys[1] = answers[i].key;
        s_stub_waiting_key_count = 2;
        gui_pump_sdl3();
        assert(s_stub_pulse == 0u && s_stub_osk_key_count == 2);
        assert(s_stub_osk_keys[0] == OSK_KEY_DOWN && s_stub_osk_keys[1] == (int)answers[i].osk);

        s_stub_osk_active = 0;
        gui_pump_sdl3();
        assert(s_stub_text_claim == 0);
        s_stub_text_claim_expected = s_stub_keys_expected = 0;
    }
}
#endif

#ifdef SR_SDL3VK
/* gui_present adds its own wait only to a run nothing else paces. */
static void selftest_host_paced(void) {
    assert(!gui_host_paced());
    for (size_t i = 0; i < sizeof(s_stub_paced_by) / sizeof(s_stub_paced_by[0]); i++) {
        s_stub_paced_by[i] = 1;
        assert(gui_host_paced());
        s_stub_paced_by[i] = 0;
    }
}
#endif

static void selftest_dialog_host_wiring(void) {
    static const char *const automation[] = { "SR_PADSCRIPT", "SR_PAD", "SR_EXIT_AT_VBLANK",
                                              "SR_PAUSE_SCRIPT", "SR_RECORD", "SR_REPLAY" };
    /* The gate itself runs with SR_WINDOW_HIDDEN set: start from a person's environment. */
    selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);
    selftest_dialog_env("SR_DIALOG_UI", NULL);
    for (size_t i = 0; i < sizeof(automation) / sizeof(automation[0]); i++)
        selftest_dialog_env(automation[i], NULL);
    s_dialog_ui_unavailable = 0;
    s_stub_dialog_presenter = s_stub_dialog_interactive = s_stub_dialog_ui_ok = 1;
    s_stub_dialog_ui_makes = 0u;

    /* A hidden window answers at once, and nothing is made for it. */
    selftest_dialog_env("SR_WINDOW_HIDDEN", "1");
    assert(gui_dialog_host() == 0 && s_stub_dialog_ui_makes == 0u);
    selftest_dialog_env("SR_WINDOW_HIDDEN", "0");
    assert(gui_dialog_host() == 1 && s_stub_dialog_ui_makes == 1u);
    selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);

    /* So does every automated run. */
    for (size_t i = 0; i < sizeof(automation) / sizeof(automation[0]); i++) {
        const unsigned makes = s_stub_dialog_ui_makes;
        selftest_dialog_env(automation[i], "1");
        assert(gui_dialog_host() == 0 && s_stub_dialog_ui_makes == makes);
        selftest_dialog_env(automation[i], NULL);
        assert(gui_dialog_host() == 1);
    }

    /* A recording a person plays leaves its dialogs to them, but not a scripted one (#4969). */
    selftest_dialog_env("SR_RECORD", "run.nkrec");
    selftest_dialog_env("SR_RECORD_PLAYED", "0");
    assert(gui_dialog_host() == 0);
    selftest_dialog_env("SR_RECORD_PLAYED", "1");
    assert(gui_dialog_host() == 1);
    selftest_dialog_env("SR_PADSCRIPT", "1");
    assert(gui_dialog_host() == 0);
    selftest_dialog_env("SR_PADSCRIPT", NULL);
    selftest_dialog_env("SR_RECORD", NULL);
    selftest_dialog_env("SR_RECORD_PLAYED", NULL);

    /* A headless presenter, and no SDL3 presenter at all. */
    s_stub_dialog_interactive = 0;
    assert(gui_dialog_host() == 0);
    s_stub_dialog_interactive = 1;
    s_stub_dialog_presenter = 0;
    assert(gui_dialog_host() == 0);
    s_stub_dialog_presenter = 1;

    /* A person at a window that draws no dialogs (#5899): the presenter failure is reported once.
     * Nothing is reported for a hidden or automated run, or for SR_DIALOG_UI=0. */
    {
        const unsigned makes = s_stub_dialog_ui_makes;
        s_dialog_ui_unavailable = 0;
        s_stub_dialog_draw_fails = 0u;
        s_stub_dialog_presenter = 0;
        selftest_dialog_env("SR_WINDOW_HIDDEN", "1");
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 0u);
        selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);
        selftest_dialog_env("SR_PADSCRIPT", "1");
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 0u);
        selftest_dialog_env("SR_PADSCRIPT", NULL);
        selftest_dialog_env("SR_DIALOG_UI", "0");
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 0u);
        selftest_dialog_env("SR_DIALOG_UI", NULL);
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 1u);
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 1u &&
               s_stub_dialog_ui_makes == makes);
        s_dialog_ui_unavailable = 0;
        s_stub_dialog_draw_fails = 0u;
        s_stub_dialog_presenter = 1;
    }

    /* SR_DIALOG_UI: 0 never shows the dialogs; 1 shows them in a hidden, scripted run too. */
    selftest_dialog_env("SR_DIALOG_UI", "0");
    assert(gui_dialog_host() == 0);
    selftest_dialog_env("SR_DIALOG_UI", "1");
    selftest_dialog_env("SR_WINDOW_HIDDEN", "1");
    selftest_dialog_env("SR_PADSCRIPT", "1");
    s_stub_dialog_interactive = 0;
    assert(gui_dialog_host() == 1);
    s_stub_dialog_presenter = 0;
    assert(gui_dialog_host() == 0);          /* but never without a presenter to draw them */
    s_stub_dialog_presenter = s_stub_dialog_interactive = 1;
    selftest_dialog_env("SR_DIALOG_UI", NULL);
    selftest_dialog_env("SR_PADSCRIPT", NULL);
    selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);

    /* A window that cannot make the in-game UI reports a presenter failure once. Hidden and
     * automated runs that deliberately skipped construction do not report this failure. */
    {
        const unsigned makes = s_stub_dialog_ui_makes;
        assert(s_stub_dialog_draw_fails == 0u);
        s_stub_dialog_ui_ok = 0;
        assert(gui_dialog_host() == 0 && s_stub_dialog_ui_makes == makes + 1u &&
               s_stub_dialog_draw_fails == 1u);
        s_stub_dialog_ui_ok = 1;
        assert(gui_dialog_host() == 0 && s_stub_dialog_ui_makes == makes + 1u &&
               s_stub_dialog_draw_fails == 1u);
    }
    s_dialog_ui_unavailable = 0;

    /* A present that asked for a dialog and failed to draw it (#3507) marks the UI unavailable,
     * notifies the dialog session, and releases the production pause busy check; a present that
     * did not ask, or drew it, changes nothing until presentation completes. */
    s_stub_msg_active = 0;
    s_stub_list_active = 0;
    s_stub_dialog_draw_fails = 0u;
    s_stub_dialog_draw_oks = 0u;
    assert(gui_pause_busy_reason() == 0);
    gui_dialog_draw_result(0, DIALOG_UI_FAILED);
    assert(gui_dialog_host() == 1 && s_stub_dialog_draw_fails == 0u);
    gui_dialog_draw_result(1, DIALOG_UI_DRAWN);
    assert(gui_dialog_host() == 1 && s_stub_dialog_draw_fails == 0u && s_stub_dialog_draw_oks == 0u);
    s_stub_msg_active = 1;
    assert(gui_pause_busy_reason() == SR_PAUSE_REFUSED_DIALOG);
    /* A question the working display cannot show whole is closed alone (#5931).
     * MUTANT: treat either result as a failed draw -- gui_dialog_host answers 0. */
    gui_dialog_draw_result(1, DIALOG_UI_NO_ROOM);
    assert(gui_dialog_host() == 1 && s_stub_dialog_unshown == 1u && s_stub_dialog_draw_fails == 0u &&
           gui_pause_busy_reason() == 0);
    s_stub_list_active = 1;
    gui_dialog_draw_result(1, DIALOG_UI_NO_GLYPH);
    assert(gui_dialog_host() == 1 && s_stub_dialog_unshown == 2u && s_stub_dialog_draw_fails == 0u &&
           gui_pause_busy_reason() == 0);
    s_stub_msg_active = 1;
    gui_dialog_draw_result(1, DIALOG_UI_FAILED);
    assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 1u &&
           gui_pause_busy_reason() == 0);
    s_dialog_ui_unavailable = 0;

#ifdef SR_SDL3VK
    /* Exercise the production UI pass (gui_ace_ui_pass) and post-present callback
     * (gui_ace_ui_done) end-to-end against stubbed ace_ui_record, so disconnecting either from
     * dialog_ui fails this selftest. */
    {
        Sdl3VkUiPass pass;
        memset(&pass, 0, sizeof(pass));
        pass.width = 480u;
        pass.height = 272u;
        s_stub_dialog_draw_fails = 0u;
        s_stub_dialog_draw_oks = 0u;
        s_stub_ace_ui_record_calls = 0u;

        /* Recorded draw is not acknowledged until vkQueuePresentKHR succeeds (gui_ace_ui_done(1, 0));
         * a failed present (gui_ace_ui_done(0, 0)) neither acknowledges nor latches unavailability. */
        s_stub_msg_active = 1;
        s_stub_ace_ui_record_result = 1;
        assert(gui_pause_busy_reason() == SR_PAUSE_REFUSED_DIALOG);
        assert(gui_ace_ui_pass(&pass) == 1 && s_stub_ace_ui_record_calls == 1u &&
               s_stub_ace_ui_last_had_dialog && !s_stub_ace_ui_last_had_list);
        assert(s_stub_dialog_draw_oks == 0u && s_stub_dialog_draw_fails == 0u);
        gui_ace_ui_done(0, 0);
        assert(s_stub_dialog_draw_oks == 0u && s_stub_dialog_draw_fails == 0u &&
               gui_dialog_host() == 1 && gui_pause_busy_reason() == SR_PAUSE_REFUSED_DIALOG);

        assert(gui_ace_ui_pass(&pass) == 1 && s_stub_dialog_draw_oks == 0u);
        gui_ace_ui_done(1, 0);
        assert(s_stub_dialog_draw_oks == 1u && s_stub_dialog_draw_fails == 0u &&
               gui_dialog_host() == 1);

        /* A present without a dialog says so once it is shown: a closed one is off the window. */
        s_stub_msg_active = 0;
        (void)gui_ace_ui_pass(&pass);
        gui_ace_ui_done(0, 0);
        assert(s_stub_dialog_draw_oks == 1u);
        gui_ace_ui_done(1, 0);
        assert(s_stub_dialog_draw_oks == 2u && s_stub_dialog_draw_fails == 0u);
        s_stub_dialog_draw_oks = 1u;
        s_stub_msg_active = 1;
        /* The presented lines reach the session, and its first line the next frame. */
        assert(s_stub_dialog_lines.total == 60 && s_stub_dialog_lines.shown == 14);
        assert(gui_ace_ui_pass(&pass) == 1 && s_stub_ace_ui_last_top == 4);
        gui_ace_ui_done(1, 0);
        assert(s_stub_dialog_draw_oks == 2u);

        /* A question that cannot be shown is closed after its present; the next one opens. */
        s_stub_dialog_unshown = 0u;
        s_stub_ace_ui_dialog = DIALOG_UI_NO_ROOM;
        assert(gui_ace_ui_pass(&pass) == 1 && s_stub_dialog_unshown == 0u);
        gui_ace_ui_done(1, 0);
        assert(s_stub_dialog_unshown == 1u && s_stub_dialog_draw_oks == 2u &&
               s_stub_dialog_draw_fails == 0u && gui_dialog_host() == 1);
        s_stub_ace_ui_dialog = DIALOG_UI_DRAWN;
        s_stub_msg_active = 1;

        /* A presented frame that missed the message dialog releases the pad and pause. */
        s_stub_ace_ui_record_result = 0;
        assert(gui_ace_ui_pass(&pass) == 0);
        gui_ace_ui_done(1, 0);
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 1u &&
               gui_pause_busy_reason() == 0 && s_stub_dialog_draw_oks == 2u);

        /* Same for an open save list. */
        s_dialog_ui_unavailable = 0;
        s_stub_list_active = 1;
        assert(gui_pause_busy_reason() == SR_PAUSE_REFUSED_DIALOG);
        assert(gui_ace_ui_pass(&pass) == 0 && s_stub_ace_ui_last_had_list);
        gui_ace_ui_done(1, 0);
        assert(gui_dialog_host() == 0 && s_stub_dialog_draw_fails == 2u &&
               gui_pause_busy_reason() == 0);
        s_dialog_ui_unavailable = 0;
        s_stub_ace_ui_record_result = 1;

        /* The cheats marker counts as shown only for a frame that drew it and was presented:
         * not for a failed present, a frame that missed it, or a later frame without it. */
        s_stub_cheats_marker = "Cheats on: 1";
        assert(gui_ace_ui_pass(&pass) == 1 && s_stub_cheats_marker_drawn == 1);
        gui_ace_ui_done(0, 0);
        assert(s_stub_cheats_marker_presents == 0u);
        s_stub_ace_ui_record_result = 0;
        assert(gui_ace_ui_pass(&pass) == 0 && s_stub_cheats_marker_drawn == 0);
        gui_ace_ui_done(1, 0);
        assert(s_stub_cheats_marker_presents == 0u);
        s_stub_ace_ui_record_result = 1;
        assert(gui_ace_ui_pass(&pass) == 1);
        gui_ace_ui_done(1, 0);
        assert(s_stub_cheats_marker_presents == 1u);
        s_stub_cheats_marker = NULL;
        (void)gui_ace_ui_pass(&pass);
        gui_ace_ui_done(1, 0);
        assert(s_stub_cheats_marker_presents == 1u);
    }
#endif
    selftest_dialog_env("SR_WINDOW_HIDDEN", "1");   /* as the gate set it */
}

#ifdef _WIN32
/* The GDI window's wiring (#5899), with the window itself, hidden: gui_dialog_host says a dialog
 * waits on a person at it and makes no in-game UI; gdi_blit draws the frame with the open
 * question's panel on the window, tells the session which lines it showed and that the question
 * was presented, and a window with no room closes that question alone; the window procedure
 * gives the open dialog its keys, Esc among them, and closes the window on Esc only when none is
 * open.
 * MUTANT: gui_dialog_presenter_on without gui_dialog_gdi_on -- the host answers 0.
 * MUTANT: gdi_blit never calls gdi_dialog_done -- no presentation is acknowledged.
 * MUTANT: wndproc without gui_gdi_dialog_take_key -- Enter reaches no dialog and Esc quits. */
static int gdi_test_quit_posted(void) {
    MSG msg;
    int quit = 0;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) quit |= msg.message == WM_QUIT;
    return quit;
}

static void selftest_gdi_dialog_wiring(void) {
    static uint32_t px[PSP_W * PSP_H];
    assert(gdi_window_class_register() == 0u);
    HWND window = gdi_window_create("Synthetic GDI dialog", WS_OVERLAPPEDWINDOW, 0, 0, 800, 500);
    assert(window && !IsWindowVisible(window));
    for (uint32_t i = 0; i < (uint32_t)(PSP_W * PSP_H); i++) px[i] = 0x00404040u | ((i * 2654435761u) >> 8);
    memset(&s_bmi, 0, sizeof(s_bmi));
    s_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    s_bmi.bmiHeader.biWidth = PSP_W;
    s_bmi.bmiHeader.biHeight = -PSP_H;
    s_bmi.bmiHeader.biPlanes = 1;
    s_bmi.bmiHeader.biBitCount = 32;
    s_bmi.bmiHeader.biCompression = BI_RGB;
    s_px = px;

    /* The host: a hidden window answers at once; SR_DIALOG_UI=1 shows the dialogs in it, and it
     * is the GDI window that makes the answer 1, with no in-game UI made. */
    selftest_dialog_env("SR_WINDOW_HIDDEN", "1");
    selftest_dialog_env("SR_DIALOG_UI", "1");
    s_dialog_ui_unavailable = 0;
    s_dialog_box = 0;
    s_stub_dialog_presenter = 0;
    s_stub_dialog_interactive = 1;
    s_stub_dialog_ui_makes = 0u;
    assert(gui_dialog_host() == 0);
    s_hwnd = window;
    s_on = 1;
    assert(gui_dialog_host() == 1 && s_stub_dialog_ui_makes == 0u);
    selftest_dialog_env("SR_DIALOG_UI", NULL);
    assert(gui_dialog_host() == 0);          /* hidden, and nobody asked for the dialogs */
    selftest_dialog_env("SR_DIALOG_UI", "1");

    /* A frame with no dialog acknowledges that none is on the window. */
    s_stub_msg_active = s_stub_list_active = 0;
    s_stub_dialog_draw_oks = s_stub_dialog_draw_fails = s_stub_dialog_unshown = 0u;
    assert(gdi_blit() == 1 && !s_gdi_dialog.dc && s_stub_dialog_draw_oks == 1u);

    /* A question: its panel is composed for the window, the session hears the lines and the
     * presentation, and the panel's place on the window holds the panel, not the frame. */
    memset(&s_stub_msg_view, 0, sizeof(s_stub_msg_view));
    gdi_test_text(&s_stub_msg_view, L"Overwrite the save data?", 1, 1);
    s_stub_msg_active = 1;
    memset(&s_stub_dialog_lines, 0, sizeof(s_stub_dialog_lines));
    assert(gdi_blit() == 1 && s_gdi_dialog.dc && s_stub_dialog_draw_oks == 2u &&
           s_stub_dialog_draw_fails == 0u && s_stub_dialog_unshown == 0u);
    assert(s_stub_dialog_lines.total == 1 && s_stub_dialog_lines.shown == 1);
    {
        HDC dc = GetDC(window);
        assert(dc);
        const COLORREF inside = GetPixel(dc, (int)s_gdi_dialog.at.left + 4, (int)s_gdi_dialog.at.top + 4);
        ReleaseDC(window, dc);
        /* A hidden window keeps no pixels on some systems (CLR_INVALID): the bitmap is the proof
         * then, as in selftest_gdi_dialog. */
        assert(inside == GDI_DIALOG_GROUND || inside == CLR_INVALID);
    }

    /* Its keys go to the dialog through the window procedure; a repeat does not; Esc answers. */
    s_stub_keys_expected = 1;
    s_stub_dialog_key_count = 0;
    assert(SendMessageW(window, WM_KEYDOWN, VK_RIGHT, 0) == 0 && SendMessageW(window, WM_KEYDOWN, VK_RETURN, 0) == 0 &&
           SendMessageW(window, WM_KEYDOWN, VK_RETURN, (LPARAM)1 << 30) == 0 &&
           SendMessageW(window, WM_KEYDOWN, VK_ESCAPE, 0) == 0);
    assert(s_stub_dialog_key_count == 3 && s_stub_dialog_keys[0] == MSGDIALOG_KEY_RIGHT &&
           s_stub_dialog_keys[1] == MSGDIALOG_KEY_SELECT && s_stub_dialog_keys[2] == MSGDIALOG_KEY_CANCEL);
    assert(!gdi_test_quit_posted());
    s_stub_keys_expected = 0;

    /* Asked to shrink to nothing, the window keeps its minimum size and still shows the question. */
    assert(SetWindowPos(window, NULL, 0, 0, 1, 1, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE));
    {
        RECT client;
        assert(GetClientRect(window, &client));
        /* The window's minimum size holds: the client area is still 480 x 272 or more. */
        assert(client.right >= DIALOG_UI_WINDOW_MIN_W && client.bottom >= DIALOG_UI_WINDOW_MIN_H);
    }
    assert(gdi_blit() == 1 && s_stub_dialog_unshown == 0u && s_stub_dialog_draw_oks == 3u);

    /* With no dialog open, Enter is the game's and Esc closes the window. */
    s_stub_msg_active = 0;
    s_stub_dialog_key_count = 0;
    (void)SendMessageW(window, WM_KEYDOWN, VK_RETURN, 0);
    (void)SendMessageW(window, WM_KEYDOWN, VK_ESCAPE, 0);
    assert(s_stub_dialog_key_count == 0 && gdi_test_quit_posted());

    gdi_dialog_panel_release(&s_gdi_dialog);
    gdi_notice_band_release(&s_gdi_band);
    s_hwnd = NULL;
    s_on = 0;
    s_px = NULL;
    DestroyWindow(window);
    (void)gdi_test_quit_posted();   /* the window's own close posts one more */
    selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);
    selftest_dialog_env("SR_DIALOG_UI", NULL);
    s_dialog_ui_unavailable = 0;
    s_stub_dialog_presenter = 1;
    s_stub_dialog_draw_oks = s_stub_dialog_draw_fails = s_stub_dialog_unshown = 0u;
}
#endif

/* The dialogs in a system message box (#5899). With a person at an SDL window that cannot draw
 * them, the host says a dialog waits and the box asks it: the game's words, Enter on the game's
 * default button, Yes, No or closing it handed to the session, the list's question about the save
 * under the cursor. In every run that nobody watches the seam opens no box, whatever is asked of
 * it, and the dialogs keep the answer they had.
 * MUTANT: gui_dialog_box_show without its refusal -- a hidden run opens a box.
 * MUTANT: closing the box taps Yes -- the closed question is not answered No. */
static void selftest_dialog_box(void) {
    static const char *const automation[] = { "SR_PADSCRIPT", "SR_PAD", "SR_EXIT_AT_VBLANK",
                                              "SR_PAUSE_SCRIPT", "SR_RECORD", "SR_REPLAY" };
#define SELFTEST_UNWATCHED_NAME(name) name,
    static const char *const unwatched[] = { DIALOG_UI_UNWATCHED_ENV(SELFTEST_UNWATCHED_NAME) };
#undef SELFTEST_UNWATCHED_NAME
    selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);
    selftest_dialog_env("SR_DIALOG_UI", NULL);
    for (size_t i = 0; i < sizeof(automation) / sizeof(automation[0]); i++)
        selftest_dialog_env(automation[i], NULL);
    for (size_t i = 0; i < sizeof(unwatched) / sizeof(unwatched[0]); i++)
        selftest_dialog_env(unwatched[i], NULL);
    s_stub_dialog_interactive = 1;
    s_stub_dialog_box_window = 1;
    s_stub_dialog_presenter = 0;
    /* A visible window with a variable that ends or drives the run by itself: the drawn dialogs
     * are still a person's (the host asks for them), but no box may hold such a run.
     * MUTANT: gui_dialog_box_allowed asks gui_dialog_automation -- SR_WATCHDOG_EXIT gets a box. */
    assert(sizeof(unwatched) / sizeof(unwatched[0]) == 12u);
    for (size_t i = 0; i < sizeof(unwatched) / sizeof(unwatched[0]); i++) {
        selftest_dialog_env(unwatched[i], "1");
        s_dialog_ui_unavailable = 0;
        s_dialog_box = 0;
        assert(!gui_dialog_box_allowed() && gui_dialog_host() == 0 && !s_dialog_box &&
               gui_dialog_box_show("t", "m", 1, 0) == GUI_DIALOG_BOX_REFUSED);
        selftest_dialog_env(unwatched[i], "0");
        assert(gui_dialog_box_allowed());
        selftest_dialog_env(unwatched[i], NULL);
    }
    s_dialog_ui_unavailable = 0;
    s_stub_dialog_draw_fails = 0u;
    s_stub_dialog_box_opens = 0u;
    s_stub_dialog_shown_whole = 0u;
    s_stub_dialog_box_answer = GUI_DIALOG_BOX_FIRST;

    /* Each kind of run that nobody watches: the host does not turn to the box (the answer is the
     * one it had), and the seam refuses a box even when it is asked for one outright. */
    for (int kind = 0; kind < 4 + (int)(sizeof(automation) / sizeof(automation[0])); kind++) {
        const char *name = kind == 0 ? "SR_WINDOW_HIDDEN" : kind == 1 ? "SR_DIALOG_UI" : kind >= 4 ? automation[kind - 4]
                                                                                              : NULL;
        if (name) selftest_dialog_env(name, kind == 1 ? "0" : "1");
        if (kind == 2) s_stub_dialog_interactive = 0;            /* a headless or offscreen presenter */
        if (kind == 3) {                                         /* hidden, with the dialogs asked for */
            selftest_dialog_env("SR_WINDOW_HIDDEN", "1");
            selftest_dialog_env("SR_DIALOG_UI", "1");
        }
        for (int cannot = 0; cannot < 2; cannot++) {             /* no presenter; the UI cannot be made */
            s_dialog_ui_unavailable = 0;
            s_dialog_box = 0;
            s_stub_dialog_presenter = cannot;
            s_stub_dialog_ui_ok = 0;
            assert(gui_dialog_host() == 0 && !s_dialog_box);
        }
        assert(!gui_dialog_box_begin("selftest") && !s_dialog_box);
        assert(gui_dialog_box_show("t", "m", 1, 0) == GUI_DIALOG_BOX_REFUSED && s_stub_dialog_box_opens == 0u);
        /* Even with the box mode forced on, the step opens none and gives the dialog up. */
        s_dialog_box = 1;
        s_stub_msg_active = 1;
        s_stub_dialog_draw_fails = 0u;
        gui_dialog_box_step();
        assert(s_stub_dialog_box_opens == 0u && !s_dialog_box && s_stub_dialog_draw_fails == 1u &&
               !s_stub_msg_active);
        if (name) selftest_dialog_env(name, NULL);
        selftest_dialog_env("SR_WINDOW_HIDDEN", NULL);
        selftest_dialog_env("SR_DIALOG_UI", NULL);
        s_stub_dialog_interactive = 1;
    }
    /* A recording a person plays is theirs to answer, also on the deterministic clock the
     * launcher starts it with (dialog-ui-selftest runs the launcher's whole start). */
    selftest_dialog_env("SR_RECORD", "run.nkrec");
    selftest_dialog_env("SR_RECORD_PLAYED", "1");
    selftest_dialog_env("SR_DETERMINISTIC_CLOCK", "1");
    assert(gui_dialog_box_allowed());
    selftest_dialog_env("SR_RECORD_PLAYED", NULL);
    assert(!gui_dialog_box_allowed());
    selftest_dialog_env("SR_DETERMINISTIC_CLOCK", NULL);
    selftest_dialog_env("SR_RECORD", NULL);

    /* A person: a window that draws no dialogs, one whose UI cannot be made, and a draw that
     * failed all turn to the box, and no failure is reported to the session. */
    s_stub_dialog_draw_fails = 0u;
    for (int cannot = 0; cannot < 3; cannot++) {
        s_dialog_ui_unavailable = 0;
        s_dialog_box = 0;
        s_stub_dialog_presenter = cannot != 0;
        s_stub_dialog_ui_ok = cannot == 2;
        if (cannot == 2) gui_dialog_draw_result(1, DIALOG_UI_FAILED);
        assert(gui_dialog_host() == 1 && s_dialog_box && !s_dialog_ui_unavailable &&
               s_stub_dialog_draw_fails == 0u);
    }
    /* Without an SDL window there is no box: the answer it had. */
    s_dialog_box = 0;
    s_stub_dialog_box_window = 0;
    s_stub_dialog_presenter = 0;
    assert(gui_dialog_host() == 0 && !s_dialog_box && s_stub_dialog_draw_fails == 1u);
    s_stub_dialog_box_window = 1;
    s_dialog_ui_unavailable = 0;
    s_stub_dialog_draw_fails = 0u;
    assert(gui_dialog_host() == 1 && s_dialog_box);

    /* A question whose cursor starts on No: the game's words, both buttons, Enter on No. */
    static const struct { int answer, target; } answers[] = {
        { GUI_DIALOG_BOX_FIRST, DIALOG_TAP_YES }, { GUI_DIALOG_BOX_SECOND, DIALOG_TAP_NO },
        { GUI_DIALOG_BOX_CLOSED, DIALOG_TAP_NO },
    };
    for (size_t a = 0; a < sizeof(answers) / sizeof(answers[0]); a++) {
        memset(&s_stub_msg_view, 0, sizeof(s_stub_msg_view));
        s_stub_msg_view.status = MSGDIALOG_OVERLAY_OPEN;
        {
            static const uint16_t words[] = { 'S', 'a', 'v', 'e', '?', ' ', 0x30BB, 0 };
            memcpy(s_stub_msg_view.text, words, sizeof(words));
            s_stub_msg_view.len = 7;
        }
        s_stub_msg_view.yesno = 1;
        s_stub_msg_view.cursor = 1;
        s_stub_msg_active = 1;
        s_stub_list_active = 0;
        s_stub_dialog_tap = -9;
        s_stub_dialog_draw_oks = 0u;
        s_stub_dialog_box_opens = 0u;
        s_stub_dialog_box_answer = answers[a].answer;
        s_stub_dialog_on_thread = 0;
        gui_dialog_box_step();
        assert(!sr_coro_thread_stack_calls_switch() || s_stub_dialog_on_thread);
        assert(s_stub_dialog_box_opens == 1u && strcmp(s_stub_dialog_box_text, "Save? \xE3\x82\xBB") == 0 &&
               strcmp(s_stub_dialog_box_title, SR_APP_TITLE) == 0 && s_stub_dialog_box_yesno == 1 &&
               s_stub_dialog_box_cursor == 1);
        assert(s_stub_dialog_tap == answers[a].target && s_stub_dialog_draw_oks >= 1u && s_dialog_box);
    }
    /* Each answer told the session that the person saw the whole text (S1 of the review: a
     * message that scrolled in the window takes Yes; dialog-ui-selftest runs the session's side). */
    assert(s_stub_dialog_shown_whole == 3u);

    /* A window that can show no box any more (its renderer stopped) asks nothing: the dialog is
     * given up, as before there was a box. */
    s_stub_dialog_box_window = 0;
    s_stub_dialog_box_opens = 0u;
    s_stub_dialog_draw_fails = 0u;
    gui_dialog_box_step();
    assert(s_stub_dialog_box_opens == 0u && !s_dialog_box && s_stub_dialog_draw_fails == 1u);
    s_stub_dialog_box_window = 1;
    s_dialog_ui_unavailable = 0;
    s_stub_dialog_presenter = 0;
    assert(gui_dialog_host() == 1 && s_dialog_box);
    memset(&s_stub_msg_view, 0, sizeof(s_stub_msg_view));
    s_stub_msg_view.status = MSGDIALOG_OVERLAY_OPEN;
    s_stub_msg_active = 1;
    /* A notice has OK alone, and closing it is OK; an error dialog shows its code. */
    s_stub_msg_view.yesno = 0;
    s_stub_msg_view.cursor = 0;
    s_stub_msg_view.error_mode = 1;
    s_stub_msg_view.error_code = 0x80110327u;
    s_stub_dialog_box_answer = GUI_DIALOG_BOX_CLOSED;
    s_stub_dialog_tap = -9;
    gui_dialog_box_step();
    assert(s_stub_dialog_box_yesno == 0 && strstr(s_stub_dialog_box_text, "80110327") &&
           s_stub_dialog_tap == DIALOG_TAP_YES);
    /* With nothing open, no box. */
    s_stub_msg_active = 0;
    s_stub_dialog_box_opens = 0u;
    gui_dialog_box_step();
    assert(s_stub_dialog_box_opens == 0u);

    /* A save list: one question about the save under the cursor, under the list's heading. Yes
     * takes the row as Cross does, No cancels the list. */
    memset(&s_stub_list_view, 0, sizeof(s_stub_list_view));
    s_stub_list_view.status = SAVELIST_OVERLAY_OPEN;
    s_stub_list_view.mode = SAVELIST_MODE_LOAD;
    s_stub_list_view.count = 3;
    s_stub_list_view.cursor = 1;
    (void)snprintf(s_stub_list_view.rows[1].title, sizeof(s_stub_list_view.rows[1].title), "Synthetic save 2");
    (void)snprintf(s_stub_list_view.rows[1].when, sizeof(s_stub_list_view.rows[1].when), "2026-11-02 21:05");
    s_stub_list_view.rows[1].exists = 1;
    for (int no = 0; no < 2; no++) {
        s_stub_list_active = 1;
        s_stub_keys_expected = 1;
        s_stub_dialog_key_count = 0;
        s_stub_dialog_box_answer = no ? GUI_DIALOG_BOX_CLOSED : GUI_DIALOG_BOX_FIRST;
        gui_dialog_box_step();
        assert(strcmp(s_stub_dialog_box_title, NK_UI_STR(RUNTIME_SAVES_LOAD)) == 0 &&
               strcmp(s_stub_dialog_box_text, "Synthetic save 2\n2026-11-02 21:05") == 0 &&
               s_stub_dialog_box_yesno == 1 && s_stub_dialog_box_cursor == 1);
        assert(s_stub_dialog_key_count == 1 &&
               s_stub_dialog_keys[0] == (no ? MSGDIALOG_KEY_CANCEL : MSGDIALOG_KEY_SELECT));
        s_stub_keys_expected = 0;
    }
    /* Its overwrite or delete question names the save in the box's title. */
    s_stub_list_view.status = SAVELIST_OVERLAY_CONFIRM;
    s_stub_list_view.confirm.status = MSGDIALOG_OVERLAY_OPEN;
    s_stub_list_view.confirm.yesno = 1;
    s_stub_list_view.confirm.cursor = 1;
    s_stub_list_view.confirm.text[0] = 'D';
    s_stub_list_view.confirm.len = 1;
    s_stub_dialog_box_answer = GUI_DIALOG_BOX_SECOND;
    s_stub_dialog_tap = -9;
    gui_dialog_box_step();
    assert(strcmp(s_stub_dialog_box_title, "Synthetic save 2") == 0 && strcmp(s_stub_dialog_box_text, "D") == 0 &&
           s_stub_dialog_tap == DIALOG_TAP_NO);

    /* A box the system does not open gives the dialogs up: the answer the window had. */
    s_stub_dialog_box_answer = GUI_DIALOG_BOX_FAILED;
    s_stub_dialog_draw_fails = 0u;
    gui_dialog_box_step();
    assert(!s_dialog_box && s_dialog_ui_unavailable && s_stub_dialog_draw_fails == 1u && gui_dialog_host() == 0);

    s_dialog_ui_unavailable = 0;
    s_stub_dialog_box_window = 0;
    s_stub_msg_active = s_stub_list_active = 0;
    s_stub_dialog_presenter = s_stub_dialog_ui_ok = 1;
    s_stub_dialog_draw_fails = s_stub_dialog_draw_oks = 0u;
}

/* The same host contract from a guest stack (#360, sr_coro.h). The stack switch leaves
 * sr_coro_current() unchanged, so the box checks a local address as in sr_coro_selftest.c. */
static void selftest_dialog_guest(void *arg) {
    assert(sr_coro_current() != arg);
    selftest_dialog_box();
    sr_coro_switch(arg);
}

static void selftest_dialog_stacks(void) {
    SrCoro *main_coro = sr_coro_main();
    assert(main_coro);
    if (sr_coro_thread_stack_calls_switch()) {
        size_t remaining;
        assert(sr_coro_stack_remaining(&remaining) && sr_coro_stack_top(&s_stub_thread_top));
        s_stub_thread_low = (uintptr_t)&remaining - remaining;
    }
    selftest_dialog_box();
    SrCoro *guest = sr_coro_create(selftest_dialog_guest, main_coro, SR_GUEST_CORO_STACK_SIZE);
    assert(guest);
    sr_coro_switch(guest);
    assert(sr_coro_current() == main_coro);
    sr_coro_destroy(guest);
}

#ifdef SR_SDL3VK
/* #3783: the memory notice. Once the GPU GE could not make a target's image for want of memory,
 * the next accepted present makes it due and the UI pass draws it in the render notice's chip, by
 * name. The start-up render notice keeps the chip while it shows. A pause hides the memory notice
 * after it was presented. A window that cannot make the UI never draws it.
 * MUTANT: gui_render_fallback_presented does not call gui_memory_notice_check -- never due.
 * MUTANT: the UI pass leaves the memory notice out -- the chip stays empty.
 * MUTANT: gui_render_notice_dismiss leaves the memory notice -- a pause does not hide it. */
static void selftest_memory_notice(void) {
    Sdl3VkUiPass pass;
    const char *head, *text, *hint;
    const RenderNotice saved = s_render_notice;
    memset(&pass, 0, sizeof(pass));
    pass.width = 480u;
    pass.height = 272u;
    memset(&s_render_notice, 0, sizeof(s_render_notice));
    memset(&s_memory_notice, 0, sizeof(s_memory_notice));
    s_stub_msg_active = 0;
    s_stub_list_active = 0;
    s_stub_osk_active = 0;
    s_stub_ace_ui_record_result = 1;
    s_stub_memory_ui_ok = 1;
    memory_notice_words(&head, &text, &hint);
    assert(strcmp(head, "Out of graphics memory") == 0 && strstr(text, "ran out of memory") &&
           strstr(text, "may run slower") && strlen(text) <= 160u &&
           strcmp(hint, "Esc or Guide opens the menu and hides this") == 0);

    s_stub_memory_failed = 0;
    gui_render_fallback_presented(1);
    assert(!s_memory_notice.due);
    s_render_notice.fallback = NK_RENDER_FALLBACK_SOFTWARE_GE;
    s_stub_memory_failed = 1;
    gui_render_fallback_presented(0);                 /* a present not accepted steps nothing */
    assert(!s_memory_notice.due);
    gui_render_fallback_presented(1);
    assert(s_memory_notice.due && !s_memory_notice.unavailable && !s_memory_notice.dismissed);
    assert(gui_ace_ui_pass(&pass) == 1 &&
           strcmp(s_stub_ace_ui_last_notice_head, "Drawn in software") == 0);
    gui_ace_ui_done(1, 0);
    gui_render_notice_dismiss();
    assert(s_render_notice.dismissed && !s_memory_notice.dismissed);

    s_stub_ace_ui_last_notice_head[0] = '\0';
    assert(gui_ace_ui_pass(&pass) == 1 &&
           strcmp(s_stub_ace_ui_last_notice_head, "Out of graphics memory") == 0);
    gui_ace_ui_done(0, 0);
    gui_render_notice_dismiss();
    assert(!s_memory_notice.dismissed);
    s_stub_ace_ui_omits_notice = 1;
    assert(gui_ace_ui_pass(&pass) == 1);
    gui_ace_ui_done(1, 0);
    gui_render_notice_dismiss();
    assert(!s_memory_notice.dismissed);
    s_stub_ace_ui_omits_notice = 0;
    assert(gui_ace_ui_pass(&pass) == 1);
    gui_ace_ui_done(1, 0);
    s_stub_osk_active = 1;                            /* the keyboard stands where it would be */
    s_stub_ace_ui_last_notice_head[0] = '\0';
    (void)gui_ace_ui_pass(&pass);
    assert(strcmp(s_stub_ace_ui_last_notice_head, "Out of graphics memory") != 0);
    s_stub_osk_active = 0;

    gui_render_notice_dismiss();
    assert(s_render_notice.dismissed && s_memory_notice.dismissed);
    s_stub_ace_ui_last_notice_head[0] = '\0';
    (void)gui_ace_ui_pass(&pass);
    assert(s_stub_ace_ui_last_notice_head[0] == '\0');
    gui_render_fallback_presented(1);                 /* said once: hidden stays hidden */
    assert(s_memory_notice.dismissed);

    memset(&s_render_notice, 0, sizeof(s_render_notice));
    memset(&s_memory_notice, 0, sizeof(s_memory_notice));
    s_stub_memory_ui_ok = 0;
    gui_render_fallback_presented(1);
    assert(s_memory_notice.due && s_memory_notice.unavailable &&
           !memory_notice_shows(&s_memory_notice, 0) && !memory_notice_dismiss(&s_memory_notice));

    s_stub_memory_ui_ok = 1;
    s_stub_memory_failed = 0;
    memset(&s_memory_notice, 0, sizeof(s_memory_notice));
    s_render_notice = saved;
    printf("gui_present_selftest: memory notice PASS\n");
}

/* #4850, #4948, #4939: the runtime's own message (gui_toast) waits for the present, makes the
 * in-game UI for the first one, and the UI pass draws it in the toast with its own caption; four
 * wait at most, the oldest passed over; a window that cannot make the UI shows none, now or later.
 * MUTANT: gui_runtime_toast_begin is never called -- the pass draws no toast.
 * MUTANT: the pass captions it nk_guest_memory_notification_caption -- "Host notification". */
static void selftest_runtime_toast(void) {
    Sdl3VkUiPass pass;
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    memset(&pass, 0, sizeof(pass));
    pass.width = 480u;
    pass.height = 272u;
    s_stub_msg_active = 0;
    s_stub_list_active = 0;
    s_stub_ace_ui_record_result = 1;
    s_stub_toast_ui_ok = 1;
    s_stub_toast_ui_makes = 0u;
    gui_host_toast_poll();
    assert(s_stub_toast_ui_makes == 0u);
    gui_toast("Save refused", "The game couldn't load or save NKSLOT.");
    assert(s_gui_toast_count == 1u);
    s_stub_host_notification = "Player notification";
    gui_host_toast_poll();
    assert(s_gui_toast_count == 1u && s_stub_toast_ui_makes == 0u);
    assert(gui_ace_ui_pass(&pass) == 1 &&
           strcmp(s_stub_ace_ui_last_toast, "Player notification") == 0);
    gui_host_toast_poll();
    assert(s_gui_toast_count == 1u);
    s_host_toast_until_ns = 0u;
    selftest_hold_frame(1);
    gui_ace_vblank(1u);
    s_stub_held_result = -2;
    s_ace_smooth = NULL;
    g_ace_on = 0;
    assert(s_stub_toast_ui_makes == 1u && s_gui_toast_count == 0u && s_host_toast_is_runtime);
    s_stub_ace_ui_record_calls = 0u;
    assert(gui_ace_ui_pass(&pass) == 1 && s_stub_ace_ui_record_calls == 1u);
    assert(strcmp(s_stub_ace_ui_last_toast_head, "Save refused") == 0 &&
           strcmp(s_stub_ace_ui_last_toast, "The game couldn't load or save NKSLOT.") == 0);

    /* #5925: its 3 s start with the first picture that is shown with it. Pictures held back for
     * 4 s, a present that fails and a pass that draws nothing start nothing. Failing before: the
     * time ran from the moment it was made ready, so the message was over before anyone saw it. */
    assert(s_host_toast_until_ns == HOST_TOAST_NOT_DRAWN);
    gui_ace_ui_done(0, 0);
    s_stub_toast_held_ns += 4000000000ull;
    gui_host_toast_poll();
    s_stub_ace_ui_record_result = 0;
    assert(gui_ace_ui_pass(&pass) == 0);
    gui_ace_ui_done(1, 0);
    s_stub_ace_ui_record_result = 1;
    assert(s_host_toast_until_ns == HOST_TOAST_NOT_DRAWN);
    gui_host_toast_poll();
    s_stub_ace_ui_last_toast[0] = '\0';
    assert(gui_ace_ui_pass(&pass) == 1 &&
           strcmp(s_stub_ace_ui_last_toast, "The game couldn't load or save NKSLOT.") == 0);
    gui_ace_ui_done(1, 0);
    assert(s_host_toast_until_ns - gui_host_toast_now() <= HOST_TOAST_NS);
    s_stub_toast_held_ns += HOST_TOAST_NS - 500000000ull;
    gui_host_toast_poll();
    s_stub_ace_ui_last_toast[0] = '\0';
    assert(gui_ace_ui_pass(&pass) == 1 && s_stub_ace_ui_last_toast[0]);
    gui_ace_ui_done(1, 0);   /* a later picture does not start the time again */
    s_stub_toast_held_ns += 500000000ull;
    gui_host_toast_poll();
    assert(!s_host_toast_text[0] && s_host_toast_until_ns == 0u && gui_ace_ui_pass(&pass) == 0);

    /* A dialog that leaves the message no room (#5931) starts nothing, and the message outlasts
     * it however long it stays open. MUTANT: the pass takes any drawn frame for the message's. */
    gui_toast("Save refused", "behind a question");
    gui_host_toast_poll();
    s_stub_ace_ui_omits_toast = 1;
    for (unsigned i = 0; i < 2u * HOST_TOAST_PRESENTS_MAX; i++) {
        gui_host_toast_poll();
        assert(gui_ace_ui_pass(&pass) == 1);
        gui_ace_ui_done(1, 0);
        assert(strcmp(s_host_toast_text, "behind a question") == 0 &&
               s_host_toast_until_ns == HOST_TOAST_NOT_DRAWN);
    }
    s_stub_ace_ui_omits_toast = 0;
    assert(gui_ace_ui_pass(&pass) == 1);
    gui_ace_ui_done(1, 0);
    assert(s_host_toast_until_ns != HOST_TOAST_NOT_DRAWN);
    s_stub_toast_held_ns += HOST_TOAST_NS;

    /* The player's own message starts its time the same way. */
    s_stub_host_notification = "Player notification";
    gui_host_toast_poll();
    s_stub_toast_held_ns += 4000000000ull;
    gui_host_toast_poll();
    assert(gui_ace_ui_pass(&pass) == 1 &&
           strcmp(s_stub_ace_ui_last_toast, "Player notification") == 0);
    gui_ace_ui_done(1, 0);
    assert(s_host_toast_until_ns != HOST_TOAST_NOT_DRAWN);
    s_stub_toast_held_ns += HOST_TOAST_NS;

    /* A message no present draws is dropped after a fixed number of them, and the next one waiting
     * gets its turn. */
    gui_toast("Save refused", "never drawn");
    gui_toast("Save refused", "the next one");
    gui_host_toast_poll();
    for (unsigned i = 0; i < HOST_TOAST_PRESENTS_MAX; i++) {
        gui_host_toast_poll();
        assert(strcmp(s_host_toast_text, "never drawn") == 0);
        gui_ace_ui_done(0, 0);
    }
    gui_host_toast_poll();
    assert(strcmp(s_host_toast_text, "the next one") == 0 && s_gui_toast_count == 0u &&
           s_host_toast_until_ns == HOST_TOAST_NOT_DRAWN);
    s_host_toast_text[0] = '\0';
    s_host_toast_until_ns = 0u;
    s_host_toast_is_runtime = 0;

    /* Five queued: the oldest is passed over, the other four come out in order. */
    for (int i = 0; i < 5; i++) {
        char line[32];
        snprintf(line, sizeof line, "message %d", i);
        gui_toast("Disc read error", line);
    }
    assert(s_gui_toast_count == GUI_TOAST_QUEUE_MAX);
    for (int i = 1; i < 5; i++) {
        char want[32];
        snprintf(want, sizeof want, "message %d", i);
        assert(gui_toast_take(head, sizeof head, text, sizeof text) && strcmp(text, want) == 0 &&
               strcmp(head, "Disc read error") == 0);
    }
    assert(!gui_toast_take(head, sizeof head, text, sizeof text));

    /* No UI: the waiting message is not shown, and nothing queued later waits either. */
    s_stub_toast_ui_ok = 0;
    gui_toast("Save refused", "first");
    gui_host_toast_poll();
    assert(s_gui_toast_count == 0u && s_gui_toast_why[0] && !s_host_toast_text[0]);
    gui_toast("Save refused", "second");
    assert(s_gui_toast_count == 0u);
    s_gui_toast_why[0] = '\0';
    s_stub_toast_ui_ok = 1;

    gui_toast("Save refused", "waiting when the run ends");
    assert(s_gui_toast_count == 1u);
    gui_shutdown();
    assert(s_gui_toast_count == 0u);
    gui_toast("Save refused", "arrived after the run ended");
    assert(s_gui_toast_count == 0u);
    s_gui_toast_why[0] = '\0';
    printf("gui_present_selftest: runtime toast PASS\n");
}
#endif /* SR_SDL3VK */

#ifdef SR_SDL3VK
/* ---- the pause menu's fallbacks (#5925) -------------------------------------------------------
 * The real enter, input claim, frame and leave run against a presenter that can fail in layers, as
 * one image or for good, and a menu that can fail to be drawn. The surfaces and the one image put
 * together from them are real. */
/* The frozen frame is opaque blue; the menu is half-covering red, premultiplied. */
static int pause_test_compose_plain(int w, int h, int rgba) {
    (void)rgba;
    s_pf.plains++;
    gui_pause_free_canvas();
    if (!s_pf.plain_draws) return 0;
    assert(gui_pause_compose_base(w, h, SDL_PIXELFORMAT_RGBA32, w, h));
    s_pause_surface = s_pause_base;   /* as the real one: no base is left */
    s_pause_base = NULL;
    return SDL_FillSurfaceRect(s_pause_surface, NULL,
                               SDL_MapSurfaceRGBA(s_pause_surface, 9, 9, 9, 255));
}

static void pause_test_press(SDL_EventType type, SDL_Keycode key, int button) {
    SDL_Event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    if (type == SDL_EVENT_KEY_DOWN) {
        ev.key.key = key;
        ev.key.down = true;
    } else {
        ev.gbutton.button = (Uint8)button;
        ev.gbutton.down = true;
    }
    s_pf.sink(&ev, s_pf.sink_user);
}

/* A phone turned to its other side while paused (#5939): each of the three pictures is drawn once
 * more, beside the strip where it is now, and not again until the next turn.
 * Failing before: only the layers followed; the one image and the plain notice stayed as they were. */
static void selftest_pause_pictures_follow_the_cutout(void) {
    static const Sdl3VkInsets side[] = { { 0, 0, 2, 0 }, { 2, 0, 0, 0 }, { 0, 0, 2, 0 } };
    enum { LAYERS, ONE_IMAGE, PLAIN, PICTURES };
    const int sdl3 = s_sdl3;
    s_sdl3 = 1;
    for (int picture = 0; picture < PICTURES; picture++) {
        s_stub_inset = side[1];
        pause_test_open(0);
        if (picture == ONE_IMAGE) s_pf.layers_result = -1;
        if (picture == PLAIN) s_pf.menu_draws = 0;
        assert(pause_test_run(20) == 0u && s_pause_one_image == (picture != LAYERS) &&
               s_pause_plain == (picture == PLAIN));
        for (size_t i = 0; i < sizeof(side) / sizeof(side[0]); i++) {
            const unsigned drawn = s_pf.menus + s_pf.plains, shown = s_pf.layers + s_pf.ones;
            s_stub_inset = side[i];
            assert(pause_test_run(20) == 0u);
            assert(s_pf.menus + s_pf.plains == drawn + 1u);
            assert(s_pf.layers + s_pf.ones == shown + 1u);
            assert(s_pause_base_inset.left == side[i].left && s_pause_base_inset.right == side[i].right);
        }
        /* Turned while the window can show nothing: one look, then the usual wait between two. */
        s_pf.extent = 0;
        s_stub_inset = side[1];
        assert(gui_pause_frame() == SR_PAUSE_FRAME_CONTINUE);
        const uint64_t later = SDL_GetTicksNS() + 3600000000000u;
        s_pause_next_ns = later;
        assert(gui_pause_frame() == SR_PAUSE_FRAME_CONTINUE && s_pause_next_ns == later);
        gui_pause_leave();
    }
    s_stub_inset = (Sdl3VkInsets){ 0, 0, 0, 0 };
    s_pause_host = NULL;
    s_pause_host_tried = 0;
    s_sdl3 = sdl3;
    printf("gui_present_selftest: a turned phone while paused PASS\n");
}

/* The pause always shows something or lets the game go on.
 * Failing before: in every failing case below the loop never ended and showed nothing. */
static void selftest_pause_menu_fallbacks(void) {
    const int sdl3 = s_sdl3;
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    s_sdl3 = 1;
    s_gui_toast_why[0] = '\0';

    /* As usual: the layers show the menu. */
    pause_test_open(0);
    assert(pause_test_run(20) == 0u && s_pf.layers == 1u && s_pf.ones == 0u && s_pf.menus == 1u);
    /* Later the layers fail with nothing drawn again: the one image is put together from what is
     * there. */
    s_pf.layers_result = -1;
    assert(pause_test_run(1) == 0u && s_pf.ones == 1u && s_pf.shown[0] == 128);
    gui_pause_leave();
    assert(!s_pause_open && !s_pf.play_paused && s_pf.sink == NULL);

    /* The layers fail each time: the menu is there from the first picture, as one image, the menu
     * laid over the frame; the layers are not tried again, and Resume works. */
    pause_test_open(0);
    s_pf.layers_result = -1;
    assert(pause_test_run(1) == 0u && s_pf.layers == 1u && s_pf.ones == 1u);
    assert(s_pf.shown[0] == 128 && s_pf.shown[1] == 0 && s_pf.shown[2] >= 98 && s_pf.shown[2] <= 101 &&
           s_pf.shown[3] == 255);
    const uint8_t blue = s_pf.shown[2];
    pause_test_press(SDL_EVENT_KEY_DOWN, SDLK_DOWN, 0);
    assert(pause_test_run(20) == 0u && s_pf.layers == 1u && s_pf.ones == 2u && s_pf.menus == 2u);
    assert(s_pf.shown[0] == 128 && s_pf.shown[2] == blue);   /* laid over the frame once, not twice */
    assert(s_pf.page_open);
    pause_test_press(SDL_EVENT_GAMEPAD_BUTTON_DOWN, 0, SDL_GAMEPAD_BUTTON_GUIDE);
    assert(pause_test_run(1) == 1u && s_gui_toast_count == 0u);
    gui_pause_leave();

    /* A busy display: the same image is due again, and the menu is still laid over the frame once. */
    pause_test_open(0);
    s_pf.layers_result = -1;
    s_pf.one_result = SDL3VK_OVERLAY_BUSY;
    assert(pause_test_run(3) == 0u && s_pf.layers == 1u && s_pf.ones == 3u && s_pf.menus == 1u);
    s_pf.one_result = 1;
    s_pause_next_ns = 0;
    assert(gui_pause_frame() == SR_PAUSE_FRAME_CONTINUE && s_pf.ones == 4u && s_pf.menus == 1u);
    assert(s_pf.shown[0] == 128 && s_pf.shown[2] == blue);
    gui_pause_leave();

    /* A Vulkan 1.0 device: the one image from the start. The next pause asks again. */
    pause_test_open(0);
    gui_pause_leave();
    s_pf.layers_offered = 0;
    gui_pause_enter();
    assert(pause_test_run(3) == 0u && s_pf.layers == 0u && s_pf.ones == 1u && s_pf.shown[0] == 128);
    gui_pause_leave();

    /* The menu cannot be drawn: a plain notice after the fixed tries, and Esc resumes. */
    pause_test_open(0);
    s_pf.menu_draws = 0;
    assert(pause_test_run(PAUSE_SHOW_TRIES) == 0u && s_pf.menus == PAUSE_SHOW_TRIES && s_pf.ones == 0u);
    assert(pause_test_run(4) == 0u && s_pf.menus == PAUSE_SHOW_TRIES && s_pf.plains == 1u &&
           s_pf.ones == 1u && s_pf.shown[0] == 9 && s_pf.shown[3] == 255 && !s_pf.page_open);
    pause_test_press(SDL_EVENT_KEY_DOWN, SDLK_ESCAPE, 0);
    assert(pause_test_run(1) == 1u && s_gui_toast_count == 0u);
    gui_pause_leave();

    /* Without its pages the pause ends on the pad's back button: east, or south when the player
     * confirms with east. */
    for (int east = 0; east < 2; east++) {
        const int back = east ? SDL_GAMEPAD_BUTTON_SOUTH : SDL_GAMEPAD_BUTTON_EAST;
        const int confirm = east ? SDL_GAMEPAD_BUTTON_EAST : SDL_GAMEPAD_BUTTON_SOUTH;
        pause_test_open(0);
        s_pf.menu_draws = 0;
        s_pf.confirm_east = east != 0;
        assert(pause_test_run(PAUSE_SHOW_TRIES + 1u) == 0u && !s_pf.page_open);
        pause_test_press(SDL_EVENT_GAMEPAD_BUTTON_DOWN, 0, confirm);
        assert(pause_test_run(1) == 0u);
        pause_test_press(SDL_EVENT_GAMEPAD_BUTTON_DOWN, 0, back);
        assert(pause_test_run(1) == 1u && s_gui_toast_count == 0u);
        gui_pause_leave();
    }

    /* A menu that is drawn again within the tries stays the menu, and the count starts afresh. */
    pause_test_open(0);
    for (int round = 0; round < 3; round++) {
        s_pf.menu_draws = 0;
        s_pause_dirty = 1;
        assert(pause_test_run(PAUSE_SHOW_TRIES - 1u) == 0u);
        s_pf.menu_draws = 1;
        assert(pause_test_run(1) == 0u && s_pf.page_open && s_pf.plains == 0u);
    }
    gui_pause_leave();

    /* Neither the menu nor the notice can be drawn: the game goes on, and says why. */
    pause_test_open(0);
    s_pf.menu_draws = s_pf.plain_draws = 0;
    assert(pause_test_run(100) == 2u * PAUSE_SHOW_TRIES && s_pf.layers == 0u && s_pf.ones == 0u);
    assert(gui_toast_take(head, sizeof head, text, sizeof text) && strcmp(head, "Pause menu") == 0);
    assert(s_gui_toast_count == 0u);
    gui_pause_leave();

    /* Neither the layers nor the one image can be shown: the same. */
    pause_test_open(0);
    s_pf.layers_result = s_pf.one_result = -1;
    assert(pause_test_run(100) == PAUSE_SHOW_TRIES && s_pf.layers == 1u && s_pf.ones == PAUSE_SHOW_TRIES);
    assert(gui_toast_take(head, sizeof head, text, sizeof text) && s_gui_toast_count == 0u);
    gui_pause_leave();

    /* The renderer ended while the picture was sent (a lost device): the pause ends at once, and the
     * game meets that renderer. */
    pause_test_open(0);
    s_pf.layers_result = -1;
    s_pf.extent_after_present = -1;
    s_stub_terminal = 1;
    assert(pause_test_run(100) == 1u && s_pf.ones == 0u && s_gui_toast_count == 0u);
    s_stub_terminal = 0;
    gui_pause_leave();

    /* A window that can show nothing for a while is waited for, however long, also when a present
     * finds it so; then the menu is shown in its layers. */
    pause_test_open(0);
    s_pf.extent = 0;
    assert(pause_test_run(500) == 0u && s_pf.menus == 0u);
    s_pf.layers_result = -1;
    s_pf.extent_after_present = 0;
    for (int i = 0; i < 50; i++) {
        s_pf.extent = 1;
        assert(pause_test_run(3) == 0u);
    }
    assert(s_pf.layers == 50u && s_pf.ones == 0u);
    s_pf.extent = 1;
    s_pf.layers_result = 1;
    assert(pause_test_run(1) == 0u && s_pf.layers == 51u);
    gui_pause_leave();

    s_pause_host = NULL;
    s_pause_host_tried = 0;
    s_sdl3 = sdl3;
    printf("gui_present_selftest: pause menu fallbacks PASS\n");
}
#endif /* SR_SDL3VK */

#ifdef SR_SDL3VK
/* ---- the menu over a running game (#5853) ----------------------------------------------------
 * The real open, frame, draw, end-of-present and close run on the test's clock. Stubbed are the pages
 * (one list per layout, a choice the test sets), the claim, the recording and the repeated present. */
static struct {
    int make_fails, record_fails, hidden, due;
    int choose_close;             /* the next layout's choice is Back to game */
    int claimed;
    int pages_open;
    SrPauseSource source;
    unsigned builds, records, repeats;
    int repeat_result;            /* the repeated present's outcome */
} s_rt;
static NkUiDrawList s_running_test_lists[2];

static uint64_t gui_running_now_ns(void) { return s_stub_now_ns; }
static int gui_running_menu_make(void) { return !s_rt.make_fails; }
static void gui_running_pages_open(SrPauseSource source) {
    assert(s_rt.claimed);   /* no event may fall between the game and the pages */
    s_rt.pages_open = 1;
    s_rt.source = source;
}
static void gui_running_pages_close(void) { s_rt.pages_open = 0; }
static int gui_running_pages_due(uint64_t now) { (void)now; return s_rt.due; }
static const NkUiDrawList *gui_running_pages_build(float *density) {
    assert(s_rt.pages_open);
    *density = 1.0f;
    if (s_rt.choose_close) s_pause_resume = 1;
    s_rt.choose_close = 0;
    return &s_running_test_lists[s_rt.builds++ % 2u];
}
static SrPauseSource gui_running_pages_source(void) {
    assert(s_rt.pages_open);   /* asked before the pages close */
    return s_rt.source;
}
static int gui_running_window_hidden(void) { return s_rt.hidden; }
/* As sdl3vk.c's gate: with the claim the game reads nothing (sdl3vk_pause_input_selftest). */
static uint32_t s_running_test_physical;
static void gui_running_claim(int on) {
    s_rt.claimed = on;
    s_stub_held = on ? 0u : s_running_test_physical;
}
static int gui_running_record(const Sdl3VkUiPass *p) {
    (void)p;
    assert(s_running.list == &s_running_test_lists[(s_rt.builds - 1u) % 2u]);   /* never a dead list */
    s_rt.records++;
    return !s_rt.record_fails;
}
/* One present, the game's or a repeat, as the presenter runs it. */
static void running_test_present(int result) {
    Sdl3VkUiPass pass;
    memset(&pass, 0, sizeof(pass));
    pass.width = 480u;
    pass.height = 272u;
    (void)gui_ui_pass(&pass);
    gui_ui_done(result, 0);
}
static void gui_running_present_last(void) {
    s_rt.repeats++;
    running_test_present(s_rt.repeat_result);
}
/* `ms` of the game with the scheduler's pumps every 16 ms; a present each `every` pumps, 0 for none. */
static void running_test_run(unsigned ms, unsigned every) {
    for (unsigned i = 1; i <= ms / 16u; i++) {
        s_stub_now_ns += 16u * SELFTEST_MS_NS;
        gui_running_menu_frame();
        if (every && i % every == 0u) running_test_present(1);
    }
}

static void selftest_menu_over_a_running_game(void) {
    const uint32_t cross = 0x4000u;
    memset(&s_rt, 0, sizeof(s_rt));
    s_stub_now_ns = 1000u * SELFTEST_MS_NS;
    s_rt.repeat_result = 1;
    s_sdl3 = s_on = 1;
    s_quit_requested = 0;
    s_stub_rooms_over = 0;
    s_running_test_physical = s_stub_held = cross;   /* held as the menu opens */
    s_stub_pulse = 0;
    sync_sdl_input();
    assert(selftest_game_sample() == cross);

    /* Closed: a present records nothing and a frame does nothing. */
    running_test_run(160u, 1u);
    assert(!gui_running_menu_is_open() && s_rt.builds == 0u && s_rt.records == 0u && s_rt.repeats == 0u);

    /* It cannot be made: refused, and the game keeps its input. The window says so, once at a time. */
    s_rt.make_fails = 1;
    assert(s_gui_toast_count == 0u && !s_host_toast_text[0]);
    for (int i = 0; i < 3; i++)
        assert(!gui_running_menu_open(SR_PAUSE_SRC_USER) && !gui_running_menu_is_open() && !s_rt.claimed);
    assert(selftest_game_sample() == cross);
    char head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    assert(s_gui_toast_count == 1u && gui_toast_take(head, sizeof head, text, sizeof text));
    assert(strcmp(head, "Pause menu") == 0 && strstr(text, "the game goes on"));
    snprintf(s_host_toast_text, sizeof s_host_toast_text, "%s", text);   /* it is on the picture now */
    s_host_toast_is_runtime = 1;
    assert(!gui_running_menu_open(SR_PAUSE_SRC_USER) && s_gui_toast_count == 0u);
    s_host_toast_text[0] = '\0';
    s_host_toast_is_runtime = 0;
    assert(!gui_running_menu_open(SR_PAUSE_SRC_USER) && s_gui_toast_count == 1u);
    assert(gui_toast_take(head, sizeof head, text, sizeof text));
    s_rt.make_fails = 0;

    /* Open: what is held is let go for the game at once, before any poll. */
    assert(gui_running_menu_open(SR_PAUSE_SRC_PAD_LOST) && gui_running_menu_is_open());
    assert(s_rt.source == SR_PAUSE_SRC_PAD_LOST && s_buttons == 0u && s_lx == 128u && s_ly == 128u);
    assert(selftest_game_sample() == 0u);
    assert(gui_running_menu_open(SR_PAUSE_SRC_USER) && s_rt.source == SR_PAUSE_SRC_PAD_LOST);   /* once */

    /* Over a 30 FPS game every present of the game's draws the menu; none is added. The pages are
     * laid out when they change and four times a second, not for every present. */
    running_test_run(1600u, 2u);
    assert(s_rt.records == 50u && s_rt.repeats == 0u);
    assert(s_rt.builds >= 6u && s_rt.builds <= 8u);
    unsigned builds = s_rt.builds;
    s_pause_dirty = 1;
    running_test_run(16u, 0u);
    assert(s_rt.builds == builds + 1u);

    /* Over a still picture the last one is presented again, only when the menu changed. */
    running_test_run(160u, 0u);
    assert(s_rt.repeats == 1u && !s_running.owed);
    unsigned repeats = s_rt.repeats;
    s_pause_dirty = 1;
    running_test_run(32u, 0u);
    assert(s_rt.repeats == repeats + 1u);
    /* A repeat the display was too busy for is tried again. */
    s_rt.repeat_result = 0;
    s_pause_dirty = 1;
    running_test_run(48u, 0u);
    assert(s_rt.repeats == repeats + 4u && s_running.owed);
    s_rt.repeat_result = 1;
    running_test_run(16u, 0u);
    assert(s_rt.repeats == repeats + 5u && !s_running.owed);
    /* Minimised: nothing is laid out or presented. */
    s_rt.hidden = 1;
    s_pause_dirty = 1;
    builds = s_rt.builds;
    running_test_run(480u, 0u);
    assert(s_rt.builds == builds && s_rt.repeats == repeats + 5u);
    s_rt.hidden = 0;

    /* Back to game: the input returns and the still picture is shown once without the menu. */
    s_running_test_physical = 0u;
    s_rt.choose_close = 1;
    repeats = s_rt.repeats;
    unsigned records = s_rt.records;
    s_pause_dirty = 1;
    running_test_run(160u, 0u);
    assert(!gui_running_menu_is_open() && !s_rt.claimed && !s_rt.pages_open);
    assert(s_rt.repeats == repeats + 1u && s_rt.records == records && s_running.list == NULL);

    /* Closed by the pad's Guide button, which lays nothing out: the still picture is shown again too. */
    s_stub_rescale_refusal = "the GPU did not finish its work";
    gui_pause_render_scale(4);   /* refused in the menu that closed: over with it, as with a pause (#3391) */
    s_stub_rescale_refusal = NULL;
    assert(s_pause_render_scale_note);
    assert(gui_running_menu_open(SR_PAUSE_SRC_USER) && !s_pause_render_scale_note);
    running_test_run(160u, 0u);
    assert(gui_running_menu_is_open() && !s_running.owed);
    repeats = s_rt.repeats;
    records = s_rt.records;
    s_pause_resume = 1;
    running_test_run(16u, 0u);
    assert(!gui_running_menu_is_open() && s_rt.repeats == repeats + 1u && s_rt.records == records);

    /* A menu that cannot be drawn closes instead of keeping the input unseen. */
    s_rt.record_fails = 1;
    assert(gui_running_menu_open(SR_PAUSE_SRC_USER));
    running_test_run(64u, 1u);
    assert(!gui_running_menu_is_open() && !s_rt.claimed);
    s_rt.record_fails = 0;

    /* Online play ends with no menu open: nothing is asked for (any call to the scheduler fails here). */
    running_test_run(160u, 1u);
    s_stub_rooms_over = 1;
    running_test_run(480u, 1u);
    s_rt.hidden = 1;   /* nor while the closed menu's last picture waits for the window */
    s_running.owed = 1;
    running_test_run(480u, 1u);
    s_rt.hidden = 0;

    /* It ends while the menu is open: the menu closes and the scheduler gets the request, once,
     * for the page that was up. No layout comes after the delay expires. */
    s_stub_sched_pause_expected = 1;
    for (int pad = 0; pad < 2; pad++) {
        const SrPauseSource source = pad ? SR_PAUSE_SRC_PAD_LOST : SR_PAUSE_SRC_USER;
        s_stub_rooms_over = 0;
        s_stub_sched_pause_calls = 0;
        assert(gui_running_menu_open(source));
        running_test_run(480u, 1u);
        assert(gui_running_menu_is_open() && s_stub_sched_pause_calls == 0u);
        /* #6066: Term, then Init 0.3 seconds later while the menu stays open. */
        s_stub_rooms_over = 1;
        gui_running_menu_frame();
        s_stub_now_ns += 300u * SELFTEST_MS_NS;
        s_stub_rooms_over = 0;
        running_test_run(2080u, 1u);
        assert(gui_running_menu_is_open() && s_rt.claimed && s_stub_sched_pause_calls == 0u);
        s_stub_rooms_over = 1;
        gui_running_menu_frame();
        running_test_run(1984u, 1u);
        assert(gui_running_menu_is_open() && s_stub_sched_pause_calls == 0u);
        s_pause_dirty = 1;
        builds = s_rt.builds;
        running_test_run(480u, 1u);
        assert(!gui_running_menu_is_open() && !s_rt.claimed && !s_rt.pages_open && s_rt.builds == builds);
        assert(s_stub_sched_pause_calls == 1u && s_stub_sched_pause_source == source);
    }
    /* Back to game in the same moment is the player's own choice: no pause. */
    s_stub_rooms_over = 0;
    assert(gui_running_menu_open(SR_PAUSE_SRC_USER));
    s_pause_resume = 1;
    s_stub_rooms_over = 1;
    running_test_run(160u, 1u);
    assert(!gui_running_menu_is_open() && s_stub_sched_pause_calls == 1u);
    s_stub_sched_pause_expected = 0;
    s_stub_rooms_over = 0;

    /* Quit: the menu closes and nothing more is presented. */
    assert(gui_running_menu_open(SR_PAUSE_SRC_USER));
    s_quit_requested = 1;
    repeats = s_rt.repeats;
    running_test_run(160u, 0u);
    assert(!gui_running_menu_is_open() && !s_rt.claimed && s_rt.repeats == repeats && !s_running.owed);
    s_quit_requested = 0;
    s_running_test_physical = s_stub_held = 0u;
    s_stub_rooms_over = 1;
    s_sdl3 = 0;
    printf("gui_present_selftest: menu over a running game PASS\n");
}
#endif /* SR_SDL3VK */

/* Lines of path that are exactly line. */
static int selftest_count_lines(const char *path, const char *line) {
    char text[512];
    int n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    while (fgets(text, sizeof(text), f)) {
        if (strcmp(text, line) == 0) n++;
    }
    fclose(f);
    return n;
}

/* The lines that begin with `start`: a boot event that carries its time after its fields. */
static int selftest_count_prefix(const char *path, const char *start) {
    char text[512];
    int n = 0;
    FILE *f = fopen(path, "rb");
    if (!f) return 0;
    while (fgets(text, sizeof(text), f)) n += strncmp(text, start, strlen(start)) == 0;
    fclose(f);
    return n;
}

/* #5083: when no presenter could open the game window, a launch that needs one (the player sets
 * SR_WINDOW_REQUIRED) is a named stop under the window-unavailable boundary, once, and the
 * driver's question answers yes; any other window launch keeps running with no window and writes
 * no stop. */
static void selftest_window_unavailable_is_a_named_stop(const char *self) {
    static const char stop[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=window-unavailable\n";
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s.window.events", self);
    (void)remove(path);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);

    s_window_refused = 0;
    for (int i = 0; i < 3; i++) {
        selftest_dialog_env("SR_WINDOW_REQUIRED", i == 0 ? NULL : i == 1 ? "" : "0");
        assert(strcmp(gui_no_window_outcome(), "the game is not started") != 0);
        gui_window_unavailable_stop();
        assert(!gui_window_refused());
        assert(selftest_count_lines(path, stop) == 0);
    }

    selftest_dialog_env("SR_WINDOW_REQUIRED", "1");
    assert(strcmp(gui_no_window_outcome(), "the game is not started") == 0);
    gui_window_unavailable_stop();
    assert(gui_window_refused());
    assert(selftest_count_lines(path, stop) == 1);
    gui_window_unavailable_stop();   /* a second failure says nothing more */
    assert(selftest_count_lines(path, stop) == 1);

    selftest_dialog_env("SR_WINDOW_REQUIRED", NULL);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    (void)remove(path);
    s_window_refused = 0;
}

#ifdef SR_SDL3VK
/* The FSR API boundary for gui_upscale_init and the two callbacks it installs in the
 * presenter. fsr1-selftest separately runs the real Vulkan allocation/size failure paths;
 * this stand-in only delivers their callback and checks which GUI instance owns it. */
struct Fsr1Pass { void (*refused)(bool image_limit); unsigned records; };
static Fsr1Pass s_stub_fsr[4];
static unsigned s_stub_fsr_makes;
static int s_stub_fsr_result;  /* 0 succeeds, 1 reports the image limit, 2 reports allocation */
static Sdl3VkUpscalePass s_stub_upscale, s_stub_record_upscale;

int sdl3vk_get_vk(Sdl3VkInfo *out) {
    memset(out, 0, sizeof(*out));
    out->get_instance_proc_addr = (void *)(uintptr_t)1;
    out->instance = out->physical = out->device = (void *)(uintptr_t)1;
    return 1;
}
void sdl3vk_set_upscale_pass(Sdl3VkUpscalePass pass) { s_stub_upscale = pass; }
static PictureControls s_stub_picture;
void sdl3vk_set_picture(const PictureControls *controls) { s_stub_picture = *controls; }
void sdl3vk_set_record_upscale_pass(Sdl3VkUpscalePass pass) { s_stub_record_upscale = pass; }
void sr_movie_set_tracking(int on) { (void)on; }
#if defined(SR_FLIGHT_RECORDER_LINKED) && !defined(SR_FLIGHT_RECORDER_STANDALONE)
void sr_flight_set_present_upscale(const char *mode) { (void)mode; }
#endif
int fsr1_parse_mode(const char *value) {
    assert(!value || strcmp(value, "off") == 0 || strcmp(value, "fsr1") == 0);
    return value && strcmp(value, "fsr1") == 0;
}
Fsr1Pass *fsr1_create(const Fsr1Init *init, char *error, size_t cap, bool *no_compute) {
    (void)error; (void)cap;
    assert(init && init->get_instance_proc_addr && init->instance && init->physical_device &&
           init->device && s_stub_fsr_makes < sizeof(s_stub_fsr) / sizeof(s_stub_fsr[0]));
    if (no_compute) *no_compute = false;
    Fsr1Pass *pass = &s_stub_fsr[s_stub_fsr_makes++];
    memset(pass, 0, sizeof(*pass));
    return pass;
}
void fsr1_destroy(Fsr1Pass *pass) { if (pass) memset(pass, 0, sizeof(*pass)); }
void fsr1_set_record_refusal(Fsr1Pass *pass, void (*report)(bool image_limit)) {
    if (pass) pass->refused = report;
}
VkImage fsr1_record(Fsr1Pass *pass, VkCommandBuffer cmd, VkImage src, int w, int h, int out_w,
                    int out_h, float sharpness) {
    (void)cmd; (void)sharpness;
    assert(pass && src && w > 0 && h > 0 && out_w > w && out_h > h);
    pass->records++;
    if (!s_stub_fsr_result) return src;
    if (pass->refused) pass->refused(s_stub_fsr_result == 1);
    return VK_NULL_HANDLE;
}
int anime4k_parse_movie_mode(const char *value) {
    assert(!value || strcmp(value, "off") == 0 || strcmp(value, "fsr1") == 0);
    return value && strcmp(value, "fsr1") == 0 ? MOVIE_UPSCALE_FSR1 : MOVIE_UPSCALE_OFF;
}
Anime4kPass *anime4k_create(const Anime4kInit *init, char *error, size_t cap) {
    (void)init; (void)error; (void)cap;
    selftest_unexpected("anime4k_create");
    return NULL;
}
void anime4k_destroy(Anime4kPass *pass) { assert(!pass); }
int anime4k_stages_for(int w, int h, int out_w, int out_h) {
    (void)w; (void)h; (void)out_w; (void)out_h;
    selftest_unexpected("anime4k_stages_for");
    return 0;
}
VkImage anime4k_record(Anime4kPass *pass, VkCommandBuffer cmd, VkImage src, int w, int h, int stages) {
    (void)pass; (void)cmd; (void)src; (void)w; (void)h; (void)stages;
    selftest_unexpected("anime4k_record");
    return VK_NULL_HANDLE;
}

static void selftest_upscale_refusal_wiring(const char *self) {
    static const char limit[] =
        "BOOT_EVENT phase=present_upscale_refused mode=fsr1 reason=image_limit\n";
    static const char allocation[] =
        "BOOT_EVENT phase=present_upscale_refused mode=fsr1 reason=image_allocation\n";
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s.upscale.events", self);
    (void)remove(path);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);
    selftest_dialog_env("SR_MOVIE_UPSCALE", NULL);
    selftest_dialog_env("SR_PRESENT_UPSCALE", NULL);
    s_stub_fsr_makes = 0u;
    s_stub_fsr_result = 0;

    /* Off creates no pass and installs no callbacks. The supported window pass also
     * reports no refusal; it must be the production callback registered during init. */
    gui_upscale_init();
    assert(!s_stub_upscale && !s_stub_record_upscale && s_stub_fsr_makes == 0u);
    assert(selftest_count_lines(path, limit) == 0 && selftest_count_lines(path, allocation) == 0);
    selftest_dialog_env("SR_PRESENT_UPSCALE", "fsr1");
    gui_upscale_init();
    assert(s_stub_fsr_makes == 1u && s_stub_upscale && s_stub_record_upscale);
    void *src = (void *)(uintptr_t)1;
    assert(s_stub_upscale(NULL, src, 480, 272, 960, 544, SDL3VK_FRAME_GE, NULL) == src);
    assert(s_fsr1->records == 1u);
    assert(selftest_count_lines(path, limit) == 0 && selftest_count_lines(path, allocation) == 0);

    /* Both late failure reasons go through the real registered GUI callback and boot
     * event writer. Removing fsr1_set_record_refusal from init must fail these checks. */
    s_stub_fsr_result = 1;
    assert(!s_stub_upscale(NULL, src, 480, 272, 960, 544, SDL3VK_FRAME_GE, NULL));
    assert(selftest_count_lines(path, limit) == 1 && selftest_count_lines(path, allocation) == 0);
    s_stub_fsr_result = 2;
    assert(!s_stub_upscale(NULL, src, 480, 272, 1000, 566, SDL3VK_FRAME_GE, NULL));
    assert(selftest_count_lines(path, limit) == 1 && selftest_count_lines(path, allocation) == 1);

    /* Recording has its own pass and reports no window-preset refusal. A later supported
     * window frame remains usable; the note describes the earlier affected frames. */
    assert(!s_stub_record_upscale(NULL, src, 480, 272, 960, 544, SDL3VK_FRAME_GE, NULL));
    assert(s_stub_fsr_makes == 2u && s_fsr1_rec && s_fsr1_rec != s_fsr1 &&
           s_fsr1_rec->records == 1u && !s_fsr1_rec->refused);
    assert(selftest_count_lines(path, limit) == 1 && selftest_count_lines(path, allocation) == 1);
    s_stub_fsr_result = 0;
    assert(s_stub_upscale(NULL, src, 480, 272, 1200, 680, SDL3VK_FRAME_GE, NULL) == src);
    gui_upscale_release();
    assert(!s_stub_upscale && !s_stub_record_upscale && !s_fsr1 && !s_fsr1_rec);

    /* A separately requested movie upscaler never claims that the window preset failed. */
    selftest_dialog_env("SR_PRESENT_UPSCALE", NULL);
    selftest_dialog_env("SR_MOVIE_UPSCALE", "fsr1");
    s_stub_fsr_makes = 0u;
    gui_upscale_init();
    assert(!s_fsr1 && s_movie.fsr1 && !s_movie.fsr1->refused);
    s_stub_fsr_result = 1;
    assert(!s_stub_upscale(NULL, src, 480, 272, 960, 544, SDL3VK_FRAME_MOVIE, NULL));
    assert(!s_stub_record_upscale(NULL, src, 480, 272, 960, 544, SDL3VK_FRAME_MOVIE, NULL));
    assert(s_movie_rec.fsr1 && !s_movie_rec.fsr1->refused);
    assert(selftest_count_lines(path, limit) == 1 && selftest_count_lines(path, allocation) == 1);
    gui_upscale_release();
    selftest_dialog_env("SR_MOVIE_UPSCALE", NULL);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    (void)remove(path);
    printf("gui-present-selftest: FSR refusal wiring OK (off, supported, size, allocation, "
           "recording, movie)\n");
}

/* #3741: a renderer that turns terminal (the graphics device was lost) is a named, visible
 * stop, not a frozen picture over a game that keeps running. The first present that finds it
 * writes the stop event the player names the run's end by, in the exact shape its reader takes
 * (no t_ns), and makes the quit request a closed window makes, once. Both presents check: a
 * flip's (gui_present_end, the end of every gui_present) and Ace's held frame (gui_ace_vblank).
 * A failed present from a renderer that can still present is not a stop. */
static void selftest_renderer_lost_is_a_named_stop(const char *self) {
    static const char stop[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=graphics-device-lost\n";
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s.lost.events", self);
    (void)remove(path);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);

    /* A flip, the present every run makes: a failed one from a renderer that can go on (an
     * out-of-date swapchain) is no stop; the same failed flip with the device lost is. */
    s_renderer_lost_stopped = 0;
    s_quit_requested = 0;
    s_stub_stop_due_calls = 0;
    s_stub_terminal = 0;
    gui_present_end(0, 0);
    assert(!gui_quit_requested());
    assert(selftest_count_lines(path, stop) == 0);
    s_stub_terminal = 1;
    gui_present_end(0, 0);
    assert(gui_quit_requested());
    assert(s_stub_stop_due_calls == 1u);
    assert(selftest_count_lines(path, stop) == 1);
    /* Once: a later present says nothing more. */
    gui_present_end(0, 0);
    gui_renderer_lost_check();
    assert(selftest_count_lines(path, stop) == 1);

    /* Ace's held frame at the VBLANK: the same rule. */
    (void)remove(path);
    s_renderer_lost_stopped = 0;
    s_quit_requested = 0;
    s_stub_stop_due_calls = 0;
    s_stub_terminal = 0;
    selftest_hold_frame(-1);
    gui_ace_vblank(1u);
    assert(!gui_quit_requested());
    assert(selftest_count_lines(path, stop) == 0);
    s_stub_terminal = 1;
    selftest_hold_frame(-1);
    gui_ace_vblank(1u);
    assert(gui_quit_requested());
    assert(s_stub_stop_due_calls == 1u);
    assert(selftest_count_lines(path, stop) == 1);
    /* After the quit no held frame is presented, and nothing more is said. */
    selftest_hold_frame(-2);
    gui_ace_vblank(1u);
    assert(selftest_count_lines(path, stop) == 1);

    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    (void)remove(path);
    s_stub_terminal = 0;
    s_quit_requested = 0;
    s_stub_held_result = -2;
    g_ace_on = 0;
}

/* #5857: a lost graphics device whose graphics are made again is no stop. A flip and Ace's held
 * frame both answer it, with the guest's time held, once: the run goes on, the boot events name the
 * loss and the restart, and the person is told. A restart that gives up is the named stop above, a
 * dialog that waited is let go, and a window closed meanwhile is a quit, not a lost device. */
static void selftest_lost_graphics_restart(const char *self) {
    static const char stop[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=graphics-device-lost\n";
    char path[1024], lost[96], back[96], head[GUI_TOAST_HEAD_MAX], text[GUI_TOAST_TEXT_MAX];
    (void)snprintf(path, sizeof(path), "%s.restart.events", self);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);
#ifdef SR_FLIGHT_RECORDER_LINKED
    s_stub_record_present = 1;
#endif
    for (int c = 0; c < 4; c++) {   /* a flip, a held frame, given up, closed */
        (void)remove(path);
        s_renderer_lost_stopped = 0;
        s_quit_requested = 0;
        s_stub_stop_due_calls = 0;
        s_stub_restarts = 0;
        s_stub_restart_held = 0;
        s_stub_restart_result = c == 2 ? -1 : c == 3 ? 0 : 1;
        while (gui_toast_take(head, sizeof head, text, sizeof text)) { }
#ifdef SR_FLIGHT_RECORDER_LINKED
        memset(s_stub_flight, 0, sizeof s_stub_flight);
#endif
        s_stub_terminal = s_stub_device_lost = 1;
        (void)snprintf(lost, sizeof lost, "BOOT_EVENT phase=graphics_lost losses=1");
        (void)snprintf(back, sizeof back, "BOOT_EVENT phase=graphics_restarted losses=1");
        assert(!gui_renderer_ended());
        if (c == 1) {
            selftest_hold_frame(1);
            gui_ace_vblank(1u);
        } else {
            gui_present_end(0, 0);
        }
        assert(s_stub_restarts == 1u && s_stub_restart_held == 1 && s_stub_pump_depth == 0);
        assert(selftest_count_prefix(path, lost) == 1);
#ifdef SR_FLIGHT_RECORDER_LINKED
        assert(strcmp(s_stub_flight, c < 2 ? "01" : c == 2 ? "02" : "0") == 0);
#endif
        assert(selftest_count_prefix(path, back) == (c < 2));
        assert(selftest_count_lines(path, stop) == (c == 2));
        assert(gui_quit_requested() == (c >= 2));
        /* The held frame's present has already taken the message for the toast it draws. */
        const int told = c == 1 ? s_host_toast_is_runtime : gui_toast_take(head, sizeof head, text, sizeof text);
        assert(told == (c < 2));
        if (told) assert(strcmp(c == 1 ? s_runtime_toast_head : head, "Graphics restarted") == 0);
        if (c == 1) {
            s_host_toast_text[0] = '\0';
            s_host_toast_is_runtime = 0;
        }
        gui_present_end(0, 0);   /* nothing is tried or said again */
        assert(s_stub_restarts == 1u);
        assert(selftest_count_lines(path, stop) == (c == 2));
    }
    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    (void)remove(path);
    s_stub_terminal = s_stub_device_lost = 0;
    s_quit_requested = 0;
    s_renderer_lost_stopped = 0;
    s_stub_held_result = -2;
    g_ace_on = 0;
#ifdef SR_FLIGHT_RECORDER_LINKED
    s_stub_record_present = 0;
#endif
}

/* #3391: the pause menu's Render scale row asks the renderer for the scale picked. A change it took is
 * one event the launcher reads as that scale; a refused one writes none, so the launcher keeps the scale
 * it had, and the row says what the player can do until the next change is taken. */
static void selftest_render_scale_row_wiring(const char *self) {
    char path[1024], line[256];
    (void)snprintf(path, sizeof(path), "%s.scale.events", self);
    (void)remove(path);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);

    /* A session a person records has no row: a recording holds no change of the scale (#4969). */
    s_stub_render_scale_row = 2;
    assert(gui_pause_render_scale_row() == 2);
    s_stub_paced_by[2] = 1;
    assert(gui_pause_render_scale_row() == 0);
    s_stub_paced_by[2] = 0;
    s_stub_render_scale_row = 0;

    static const struct { const char *refusal, *note; } refusals[] = {
        {"the Vulkan renderer is not running", "Needs the Vulkan renderer."},
        {"only Enhanced and Ace runs can change it", "Only Enhanced and Ace can change this."},
        {"this GPU cannot draw supersampling at that scale", "Couldn't change it. Try a lower scale."},
        {"the GPU did not finish its work", "Couldn't change it. Try a lower scale."},
        {"the GPU could not make the pictures for it", "Couldn't change it. Try a lower scale."},
    };
    for (size_t i = 0; i < sizeof refusals / sizeof refusals[0]; i++) {
        s_stub_rescale_refusal = refusals[i].refusal;
        s_stub_rescale_asked = 0;
        gui_pause_render_scale(4);
        assert(s_stub_rescale_asked == 4);
        assert(s_pause_render_scale_note && strcmp(s_pause_render_scale_note, refusals[i].note) == 0);
    }
    FILE *f = fopen(path, "rb");
    assert(!f || fgetc(f) == EOF);
    if (f) fclose(f);

    s_stub_rescale_refusal = NULL;
    gui_pause_render_scale(3);
    assert(s_stub_rescale_asked == 3 && !s_pause_render_scale_note);
    f = fopen(path, "rb");
    assert(f && fgets(line, sizeof(line), f));
    line[strcspn(line, "\r\n")] = '\0';   /* the player parses a line without its end */
    assert(nk_render_scale_event_parse(line) == 3);
    assert(!fgets(line, sizeof(line), f));
    fclose(f);

    /* The row says "Saved for this game" only when the launcher keeps it: not in Performance mode. */
    static const struct { const char *not_kept; bool saved; } keeps[] = {
        {NULL, true}, {"0", true}, {"", true}, {"1", false}
    };
    for (size_t i = 0; i < sizeof keeps / sizeof keeps[0]; i++) {
        selftest_dialog_env("SR_RENDER_SCALE_NOT_KEPT", keeps[i].not_kept);
        assert(gui_pause_render_scale_saved() == keeps[i].saved);
    }
    selftest_dialog_env("SR_RENDER_SCALE_NOT_KEPT", NULL);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    assert(!gui_pause_render_scale_saved());
    (void)remove(path);
}

/* #4545: a renderer that turned terminal because the display offers no swapchain the presenter
 * can draw the game, its pause menu and its HUD into is the same named stop, under the
 * display-unsupported boundary the player's "Display not supported" card is named by, never as a
 * lost graphics device; once, with the quit request a closed window makes. The line gui_init
 * writes when it refuses such a display at the start is that stop event too. */
static void selftest_display_unsupported_is_a_named_stop(const char *self) {
    static const char stop[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=display-unsupported\n";
    static const char lost[] =
        "BOOT_EVENT phase=stop reason=semantic-boundary boundary=graphics-device-lost\n";
    char path[1024];
    (void)snprintf(path, sizeof(path), "%s.display.events", self);
    (void)remove(path);
    selftest_dialog_env("SR_BOOT_EVENT_FILE", path);

    s_renderer_lost_stopped = 0;
    s_quit_requested = 0;
    s_stub_stop_due_calls = 0;
    s_stub_terminal = 1;
    s_stub_display_unsupported = 1;
    gui_present_end(0, 0);
    assert(gui_quit_requested());
    assert(s_stub_stop_due_calls == 1u);
    assert(selftest_count_lines(path, stop) == 1);
    assert(selftest_count_lines(path, lost) == 0);
    /* Once: a later present says nothing more. */
    gui_present_end(0, 0);
    gui_renderer_lost_check();
    assert(selftest_count_lines(path, stop) == 1);

    /* At the start (gui_init): the same stop event, before any present. */
    (void)remove(path);
    gui_display_unsupported_line(1, 0);
    assert(selftest_count_lines(path, stop) == 1);
    assert(selftest_count_lines(path, lost) == 0);

    /* A display whose format list grew on every read while the game ran (no pair could be
     * decided, sdl3vk_display_unsettled) is the same display stop, never a lost device; at the
     * start too. */
    (void)remove(path);
    s_renderer_lost_stopped = 0;
    s_quit_requested = 0;
    s_stub_stop_due_calls = 0;
    s_stub_display_unsupported = 0;
    s_stub_display_unsettled = 1;
    gui_present_end(0, 0);
    assert(gui_quit_requested());
    assert(s_stub_stop_due_calls == 1u);
    assert(selftest_count_lines(path, stop) == 1);
    assert(selftest_count_lines(path, lost) == 0);
    (void)remove(path);
    gui_display_unsupported_line(1, 1);
    assert(selftest_count_lines(path, stop) == 1);
    assert(selftest_count_lines(path, lost) == 0);

    selftest_dialog_env("SR_BOOT_EVENT_FILE", NULL);
    (void)remove(path);
    s_stub_terminal = 0;
    s_stub_display_unsupported = 0;
    s_stub_display_unsettled = 0;
    s_quit_requested = 0;
}
#endif

#if defined(SR_SDL3VK) || defined(_WIN32)
/* #2580: SR_PICTURE acts only in an Enhanced or Ace run, a bad value is refused by name and changes
 * nothing, and the software presenter and the pause menu's still picture show a copy: the frame that
 * goes on to captures and recordings is never written. */
static void selftest_picture_controls(void) {
    static const struct { const char *value, *why; } bad[] = {
        { "brightness", "'brightness' is not brightness from 50 to 150" },
        { "brightness=", "'brightness=' is not brightness from 50 to 150" },
        { "brightness=49", "'brightness=49' is not brightness from 50 to 150" },
        { "contrast=151", "'contrast=151' is not contrast from 50 to 150" },
        { "saturation=201", "'saturation=201' is not saturation from 0 to 200" },
        { "gamma=2.2", "'gamma=2.2' is not gamma from 50 to 200" },
        { "gamma=-90", "'gamma=-90' is not gamma from 50 to 200" },
        { "glow=99999999999999999999", "'glow=99999999999999999999' is not glow from 0 to 100" },
        { "glow=50,glow=50", "glow is named twice" },
        { "sharpness=50", "'sharpness=50' is not brightness, contrast, saturation, gamma or glow" },
        { "on", "'on' is not brightness, contrast, saturation, gamma or glow" },
        { "brightness=120,", "'' is not brightness, contrast, saturation, gamma or glow" },
        { "brightness=120 ,glow=50", "'brightness=120 ' is not brightness from 50 to 150" },
    };
    static const char asked[] = "brightness=120,contrast=105,saturation=110,gamma=90,glow=25";
    static uint32_t frame[PSP_W * PSP_H], kept[PSP_W * PSP_H], want[PSP_W * PSP_H];
    static uint32_t grid[2 * PICTURE_GRID_CELLS];
    PictureControls c;
    char why[128];
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        assert(!picture_parse(bad[i].value, &c, why, sizeof(why)));
        assert(picture_is_neutral(&c) && strcmp(why, bad[i].why) == 0);
    }
    for (int i = 0; i < 3; i++)
        assert(picture_parse(i == 0 ? NULL : i == 1 ? "" : "off", &c, why, sizeof(why)) && !why[0] &&
               picture_is_neutral(&c));
    assert(picture_parse("glow=0,gamma=100", &c, why, sizeof(why)) && picture_is_neutral(&c));
    assert(picture_parse(asked, &c, why, sizeof(why)) && c.brightness == 120 && c.contrast == 105 &&
           c.saturation == 110 && c.gamma == 90 && c.glow == 25);

    for (int i = 0; i < PSP_W * PSP_H; i++) kept[i] = frame[i] = 0x12000000u | (uint32_t)(i * 2654435761u) >> 8;
    const PictureTerms terms = picture_terms(&c);
    picture_apply(&terms, frame, want, PSP_W, PSP_H, grid);
    const int ace = g_ace_on;
    for (int i = 0; i < 4; i++) {
        /* Unset, asked for in Authentic, a bad value, and asked for in Enhanced. */
        selftest_dialog_env("SR_PICTURE", i == 0 ? NULL : i == 2 ? "brightness=900" : asked);
        g_ace_on = i >= 2;
        gui_picture_init();
        const uint32_t *shown = gui_picture_px(frame);
        assert(i < 3 ? shown == frame : shown != frame && memcmp(shown, want, sizeof(want)) == 0);
#ifdef SR_SDL3VK
        assert(picture_is_neutral(&s_stub_picture) == (i < 3) &&
               (i < 3 || memcmp(&s_stub_picture, &c, sizeof(c)) == 0));
#endif
    }
    assert(memcmp(frame, kept, sizeof(kept)) == 0);
#if defined(SR_SDL3VK) && !defined(SR_GUI_DIALOG_RENDER_SELFTEST)
    /* The pause menu's base, with the controls on, is the base of the changed picture without them. */
    SDL_Surface *base[2];
    s_pause_have_frame = 1;
    for (int k = 0; k < 2; k++) {
        s_px = k ? want : frame;
        s_picture_on = !k;
        base[k] = pause_base_fresh(960, 544, 960, 544);
    }
    assert(pause_base_same(base[0], base[1]));
    s_px = frame;
    SDL_Surface *plain = pause_base_fresh(960, 544, 960, 544);
    assert(!pause_base_same(base[0], plain));
    SDL_DestroySurface(plain);
    SDL_DestroySurface(base[0]);
    SDL_DestroySurface(base[1]);
    SDL_DestroySurface(s_pause_base);
    s_pause_base = NULL;
    s_pause_have_frame = 0;
    s_px = s_pause_test_px;
#endif
    selftest_dialog_env("SR_PICTURE", NULL);
    g_ace_on = 0;
    gui_picture_init();
    g_ace_on = ace;
    printf("gui-present-selftest: picture controls OK (%u bad values refused by name)\n",
           (unsigned)(sizeof(bad) / sizeof(bad[0])));
}
#endif

int main(int argc, char **argv) {
    if (argc == 2 && strcmp(argv[1], "--pacing-bench") == 0) return selftest_pacing_bench();
    (void)argc;
    (void)argv;
#ifdef SR_SDL3VK
    if (argc == 2 && strcmp(argv[1], "--upscale-refusal") == 0) {
        selftest_upscale_refusal_wiring(argv[0]);
        return 0;
    }
    selftest_auto_load_host_poll_veto();
#endif
#ifdef SR_VIDEOREC_SELFTEST
    selftest_recording_slots(argv[0]);
#endif
    s_present_cap = present_cap_from_value(NULL);
    assert(PSP_SCANOUT_PERIOD_NS == 16683333ull);
    assert(present_period_ns() == PSP_SCANOUT_PERIOD_NS);
    assert(present_period_ns() != 1000000000ull / 30u);
    assert(present_cap_from_value("native") == PRESENT_CAP_SCANOUT);
    assert(present_cap_from_value("-1") == PRESENT_CAP_SCANOUT);
    assert(present_cap_from_value("invalid") == PRESENT_CAP_SCANOUT);
    /* Through the slot logic: the first submission takes the slot, a second one in the
     * same scanout is dropped. */
    assert(present_slot_due());
    assert(!present_slot_due());
    /* A repeat for a dialog is shown in a slot already taken, and takes none itself. */
    {
        const uint64_t next = s_present_next_ns;
        s_present_again = 1;
        assert(present_slot_due() && s_present_next_ns == next);
        s_present_next_ns = 0;
        assert(present_slot_due() && s_present_next_ns == 0);
        s_present_next_ns = next;
        s_present_again = 0;
    }

    s_present_cap = present_cap_from_value("0");
    assert(present_slot_due());

    s_present_cap = present_cap_from_value("30");
    assert(present_period_ns() == 1000000000ull / 30u);

    selftest_pacing_changes_while_running();
    selftest_pause_display_rows();
    selftest_pause_mark(argv[0]);
#ifdef SR_SDL3VK
    selftest_pause_notice_layout_and_paint(argv[0]);
    selftest_host_paced();
    selftest_pause_vram_describe();
    selftest_pause_vram_decode();
    selftest_pause_profile();
    selftest_pause_base_follows_the_cutout();
#endif
#if defined(SR_SDL3VK) || defined(_WIN32)
    selftest_picture_controls();
#endif

    selftest_jittered_scanout_flips_are_all_presented();
    selftest_pace_of_a_60_hz_screen_drops_no_flip();
    selftest_two_flips_per_scanout_present_once_per_scanout();
    selftest_burst_presents_once();
    selftest_explicit_cap_halves_scanout_flips();
    selftest_cpu_source_span_covers_the_read();
    selftest_render_notice();
    selftest_dialog_host_wiring();
    selftest_window_unavailable_is_a_named_stop(argv[0]);
#ifdef _WIN32
    assert(argc >= 1 && argv[0]);
    selftest_gdi_notice(argv[0]);
    selftest_gdi_dialog(argv[0]);
#endif
#ifdef SR_SDL3VK
    selftest_upscale_refusal_wiring(argv[0]);
    selftest_display_busy_frames();
    selftest_held_present_passes_a_tap_to_the_game();
    selftest_held_present_window_closed_requests_quit();
    selftest_present_again();
    selftest_renderer_lost_is_a_named_stop(argv[0]);
    selftest_lost_graphics_restart(argv[0]);
    selftest_render_scale_row_wiring(argv[0]);
    selftest_display_unsupported_is_a_named_stop(argv[0]);
    selftest_stick_dead_zone_from_profile();
    selftest_picture_shape_reaches_the_wings();
    selftest_pause_loop_presents_only_changes();
    selftest_pause_menu_opens_as_played();
    selftest_busy_display_keeps_real_frames();
    selftest_consecutive_flips_are_not_held();
    selftest_smooth_steps_aside();
    selftest_match_display();
    selftest_render_fallback_rule(argc, argv);
    selftest_render_path_features();
    selftest_display_options_reported();
    selftest_render_fallback_line();
    selftest_render_notice_pause_request_hides();
    selftest_focus_pause();
    selftest_screen_keyboard_enter_finishes();
    selftest_pump_gives_the_first_keys_to_the_keyboard();
    selftest_memory_notice();
    selftest_menu_over_a_running_game();
    selftest_runtime_toast();
    selftest_pause_menu_fallbacks();
    selftest_pause_pictures_follow_the_cutout();
#endif
    selftest_dialog_stacks();
#ifdef _WIN32
    selftest_gdi_dialog_wiring();
#endif
    return selftest_pacing_bench();
}
#endif
