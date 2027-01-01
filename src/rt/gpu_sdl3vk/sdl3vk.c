// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
//
/*
 * SDL3 owns the window/input path and Vulkan owns the swapchain presentation path. The
 * module accepts both software-rendered guest frames and images produced by ge_gpu.c.
 *
 * Presentation uses a small frame ring.  The CPU waits only when reusing that frame's
 * resources; vkQueuePresentKHR is otherwise non-blocking.
 *
 * AI disclosure: this renderer is an original implementation (it does not reuse PPSSPP's
 * GPU) written with substantial assistance from an LLM (Anthropic Claude). See NOTICE.md.
 * GPLv2+: it consumes ge.c, whose GE semantics are derived from PPSSPP. */

/* setenv/unsetenv on the non-Windows capture/profile-test path (POSIX.1-2008). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#define SR_PERF_HUD_CLIENT 1   /* request the timing HUD declarations even in a standalone compile */
#include "../ace.h"   /* Ace Mode: texture filtering asks for samplerAnisotropy */
#include "sdl3vk.h"
#include "hdr_pass.h"
#include "../osk_overlay.h"
#include "../dialog_ui.h"   /* DialogHitMap */
#include "nk_platform.h"
#include "nk_user_data_schema.h"
#include "../../core/nk_display_size.h"
#include "../../core/nk_shared_helpers.h"
#include "../../ui/nk_ui_text.h"
#include "../perf.h"
#include "../fbcap_policy.h"
#include "../fbcap.h"
#include "../videorec.h"
#include "../recomp.h"   /* sr_parse_display_bounds, sr_pick_display */
#include "../sr_coro.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>
#include <vulkan/vulkan.h>
#ifdef SDL_PLATFORM_ANDROID
#include <android/native_window_jni.h>
#include <jni.h>
#include <vulkan/vulkan_android.h>
#endif

#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#ifdef _WIN32
#include <windows.h>
#include <shobjidl.h>  /* SetCurrentProcessExplicitAppUserModelID */
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

#define PSP_W NK_PSP_DISPLAY_WIDTH
#define PSP_H NK_PSP_DISPLAY_HEIGHT
#define PRESENT_FRAMES SDL3VK_PRESENT_FRAMES
#define HUD_W 240
#define HUD_H 108
#define LOGIC_NOTICE_H 22
#define HUD_LATENCY_H 16   /* the performance HUD's display-queue row, while SR_LOW_LATENCY is set */
/* The developer profile HUD (#314): the live view's rows and a bar per closed interval. */
#define PROFILE_HUD_W 560
#define PROFILE_HUD_H 232
#define HUD_STAGING_BYTES (PROFILE_HUD_W * (PROFILE_HUD_H + LOGIC_NOTICE_H) * 4)

typedef struct PresentFrame {
    VkCommandBuffer cmd;
    VkFence fence;
    VkSemaphore sem_acq;   /* its submit's wait, covered by the fence; the present's is per image */
    VkBuffer staging;
    VkDeviceMemory staging_mem;
    void *staging_map;
    VkBuffer hud_staging;
    VkDeviceMemory hud_staging_mem;
    void *hud_staging_map;
    VkImage fbimg;
    VkDeviceMemory fbimg_mem;
    VkImage source;
    int submitted;
    uint64_t serial;  /* its latest submission's (sdl3vk_present_completed) */
    int ts_written;   /* SR_GPU_TIMESTAMPS: this recording holds its start/end pair */
} PresentFrame;

static SDL_Window      *s_win;
static int              s_window_hidden;      /* SR_WINDOW_HIDDEN: created hidden, never raised */
#ifdef SR_VIDEOREC_SELFTEST
static unsigned         s_selftest_present_clear_commands;
#endif
static SDL_Gamepad     *s_pad;
/* Which pads the input layer may open (#4322). Off, any connected pad is taken. The pause input
 * selftest turns it on and allows only the virtual pads it attaches itself, so a real controller
 * plugged into the PC is never read during its check. */
static int              s_pad_filter_on;
static SDL_JoystickID   s_pad_filter_ids[8];
static int              s_pad_filter_count;

/* Whether the input layer may open this pad: always, unless the pad filter is on and the pad is
 * not one it allows. Check before opening even a temporary candidate. */
static int pad_allowed(SDL_JoystickID id) {
    if (!s_pad_filter_on) return 1;
    for (int i = 0; i < s_pad_filter_count; i++)
        if (s_pad_filter_ids[i] == id) return 1;
    return 0;
}

static NkPadCandidate pad_candidate(SDL_Gamepad *pad) {
    SDL_Joystick *joy = pad ? SDL_GetGamepadJoystick(pad) : NULL;
    return (NkPadCandidate){pad ? SDL_GetGamepadID(pad) : 0,
                            joy ? SDL_GetNumJoystickAxes(joy) : 0,
                            joy ? SDL_GetNumJoystickHats(joy) : 0};
}

/* SDL opens Android HID devices through Java. Every controller is opened and plays (#4982);
 * s_pad is the one in use, which a loss pauses for. Keep a working remote until a controller
 * actually opens, and never displace the pad in use for a peer that arrives. SDL keeps the
 * open set: SDL_GetGamepadFromID answers for a pad this layer opened. */
static void pad_consider_on_this_stack(void *arg) {
    const SDL_JoystickID id = *(const SDL_JoystickID *)arg;
    if (!id || !pad_allowed(id) || SDL_GetGamepadFromID(id)) return;
    const NkPadCandidate current = pad_candidate(s_pad);
    SDL_Gamepad *next = SDL_OpenGamepad(id);
    if (!next) return;
    const NkPadCandidate candidate = pad_candidate(next);
    if (!nk_pad_should_keep_open(current, candidate)) {
        SDL_CloseGamepad(next);
        return;
    }
    if (nk_pad_should_select(current, candidate)) {
        if (s_pad) SDL_CloseGamepad(s_pad);   /* only a remote is ever replaced */
        s_pad = next;
    }
}

static void pad_consider(SDL_JoystickID id) {
    sr_coro_call_on_thread_stack(pad_consider_on_this_stack, &id);
}

/* An earlier remote must not mask a controller at startup or after a loss. A pad still open
 * takes over the use from the one that went, before the others are opened. */
static void pad_rescan(SDL_JoystickID removed) {
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && !s_pad && i < count; i++)
        if (ids[i] != removed && pad_allowed(ids[i])) s_pad = SDL_GetGamepadFromID(ids[i]);
    for (int i = 0; ids && i < count; i++)
        if (ids[i] != removed) pad_consider(ids[i]);
    SDL_free(ids);
}

/* Closes every pad this layer opened, the one in use included. */
static void pad_close_all_on_this_stack(void *unused) {
    (void)unused;
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    for (int i = 0; ids && i < count; i++) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[i]);
        if (pad && pad != s_pad) SDL_CloseGamepad(pad);
    }
    SDL_free(ids);
    if (s_pad) SDL_CloseGamepad(s_pad);
    s_pad = NULL;
}

static void pad_close_all(void) {
    sr_coro_call_on_thread_stack(pad_close_all_on_this_stack, NULL);
}

/* The PSP has one pad, so the game reads every open pad as one (#4982): a button is down when
 * any pad holds it, and each stick and trigger comes from the pad that pushes it furthest, so a
 * resting pad's small drift never moves the other pad's stick. */
static void pad_read_all(bool buttons[NK_HOST_BUTTON_COUNT], int16_t axes[NK_HOST_AXIS_COUNT]) {
    static const int sticks[][2] = {{SDL_GAMEPAD_AXIS_LEFTX, SDL_GAMEPAD_AXIS_LEFTY},
                                    {SDL_GAMEPAD_AXIS_RIGHTX, SDL_GAMEPAD_AXIS_RIGHTY}};
    int64_t stick_reach[2] = {-1, -1};
    int count = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&count);
    memset(buttons, 0, sizeof(bool) * NK_HOST_BUTTON_COUNT);
    memset(axes, 0, sizeof(int16_t) * NK_HOST_AXIS_COUNT);
    for (int p = 0; ids && p < count; p++) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(ids[p]);
        if (!pad) continue;
        for (int i = 0; i < NK_HOST_BUTTON_COUNT; i++)
            buttons[i] = buttons[i] || SDL_GetGamepadButton(pad, (SDL_GamepadButton)i);
        for (int s = 0; s < 2; s++) {
            const int64_t x = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)sticks[s][0]);
            const int64_t y = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)sticks[s][1]);
            if (x * x + y * y > stick_reach[s]) {
                stick_reach[s] = x * x + y * y;
                axes[sticks[s][0]] = (int16_t)x;
                axes[sticks[s][1]] = (int16_t)y;
            }
        }
        for (int t = SDL_GAMEPAD_AXIS_LEFT_TRIGGER; t <= SDL_GAMEPAD_AXIS_RIGHT_TRIGGER; t++) {
            const int16_t v = SDL_GetGamepadAxis(pad, (SDL_GamepadAxis)t);
            if (v > axes[t]) axes[t] = v;
        }
    }
    SDL_free(ids);
}

/* The layouts of controllers SDL does not know (#2576), which the launcher's Controls page or the
 * player put in gamecontrollerdb.txt. With no file no mapping function of SDL is called. */
static const char *pad_mapping_add(void *user, const char *line) {
    (void)user;
    return SDL_AddGamepadMapping(line) < 0 ? SDL_GetError() : NULL;
}

static int pad_mappings_load(const char *path) {
    return nk_pad_mappings_load(path, SDL_GetPlatform(), pad_mapping_add, NULL, stderr, "sdl3vk: ");
}

static VkInstance       s_inst;
static VkSurfaceKHR     s_surf;
static VkPhysicalDevice s_pdev;
static bool             s_cpu_device;
static Sdl3VkFeatureSupport s_feature_support;
static int              s_requested_af;
static bool             s_interlock_asked;
static VkDevice         s_dev;
static uint32_t         s_qfam;
static VkQueue          s_queue;
static VkCommandPool    s_pool;
static VkCommandBuffer  s_cmd;              /* diagnostic capture only */
static VkFence          s_fence;
static PresentFrame     s_frame[PRESENT_FRAMES];
/* SR_GPU_TIMESTAMPS=1: the GPU time of each presentation command buffer (the blit to the swapchain
 * image, the HUD and any capture copy), from a timestamp pair at its start and end, read once its
 * frame's fence has signalled and credited to SR_PERF_FRAMES' gpu_present_ms. It changes no
 * rendering. The overlay path (sdl3vk_present_overlay) is not timed. */
static VkQueryPool      s_pts_pool;
static double           s_pts_period_ns = 1.0;
static uint64_t         s_pts_mask = ~0ull;
static uint64_t         s_pts_timed, s_pts_ns;   /* since init: buffers read back, their GPU ns */
static uint32_t         s_frame_cursor;
static int              s_scaling = SDL3VK_SCALING_SHARP;  /* SR_PRESENT_SCALING (issue #1129) */
static uint32_t         s_max_image_dim = 4096;  /* Vulkan's guaranteed minimum until init reads it */

static VkSwapchainKHR s_swap;
static VkFormat       s_swap_fmt;
static VkColorSpaceKHR s_swap_color_space;   /* the colour space it was made with (#4545) */
static uint32_t       s_pdev_api_version;    /* the device's apiVersion, read at init */
static VkExtent2D     s_swap_ext;
#ifdef SR_WINDOW_SELFTEST
static int s_window_readable;
static void window_record(VkCommandBuffer cmd, VkImage image);
#endif
static uint32_t       s_swap_n;
static VkImage        s_swap_img[8];
/* HDR10 output (#2298). With s_hdr_on the swapchain is HDR10 and the window is drawn into s_hdr's
 * picture instead of the swapchain image: s_swap_fmt is then the picture's format, which everything
 * drawn into the window goes by, and present_canvas_finish encodes it. s_hdr_failed: the pass or
 * the HDR swapchain could not be made, so this run stays SDR. */
static int            s_hdr_nits;            /* SR_HDR; 0 off */
static int            s_hdr_on, s_hdr_red_high, s_hdr_failed;
static int            s_hdr_color_spaces;    /* VK_EXT_swapchain_colorspace is on */
static int            s_hdr_metadata;        /* VK_EXT_hdr_metadata is on */
static PFN_vkSetHdrMetadataEXT s_set_hdr_metadata;   /* the device's own, or the selftest's stand-in */
static SDL_DisplayID  s_hdr_window_display;  /* the display the window's HDR property was last set for */
static HdrPass       *s_hdr;
static const char    *s_hdr_why;             /* the reason last printed for showing SDR */
static VkFence        s_swap_img_fence[8];
/* The semaphore a present of each image waits on (#1799). No fence covers that wait: it is
 * known to be over only once the image is acquired again, so the semaphore belongs to the
 * image, not to the frame slot that drew it, and lives as long as the swapchain does. */
static VkSemaphore    s_swap_sem_done[8];

static int      s_renderer_terminal = 0;
/* Set once a line has named why the renderer turned terminal on stderr (terminal_line), and the
 * count of those lines, which the lifecycle selftest checks is one per terminal transition. */
static int      s_terminal_reported = 0;
static unsigned s_terminal_lines = 0;
static int      s_denorm_preserve_f32 = 0;   /* see sdl3vk_init: VK_KHR_shader_float_controls */
static int      s_portability_subset = 0;    /* see sdl3vk_init: VK_KHR_portability_subset */
static int      s_dst_read = SDL3VK_DST_READ_SNAPSHOT;   /* see sdl3vk_init: SR_GPU_DST_READ */
static int      s_dynamic_state = 0;         /* see dynamic_state_wanted: SR_GPU_DYNAMIC_STATE */
static int      s_cache_control = 0;         /* VK_EXT_pipeline_creation_cache_control is on */
static uint32_t s_dev_extensions = 0;        /* what vkCreateDevice was given (sdl3vk_get_vk) */
static int      s_dev_features = 0, s_dev_features2 = 0;
static VkInstanceCreateFlags s_inst_flags = 0;   /* what vkCreateInstance was given (sdl3vk_get_vk) */
static uint32_t s_inst_extensions = 0;
/* A quit request (window close, SDL_EVENT_QUIT; ESC and F1 only ask for the pause) is
 * sticky. Two call sites drain the SDL event queue -- gui_pump's sdl3vk_poll() and every present -- and only the
 * former exits the process. When a present consumed the quit (the common case: it
 * polls every frame), the request was lost and the runtime kept running with no
 * window, so the launcher could never see the game end. */
static int      s_quit_requested = 0;
static uint64_t s_swapchain_gen = 0;
static uint64_t s_frame_sem_gen = 0;

static int     s_present_fault_armed = 0;
static VkResult s_present_fault_result = VK_SUCCESS;

/* Present-step fault seam for the lifecycle selftest (#1377): armed for one checked step of a
 * present, the next check of that step sees s_pstep_fault_result. A failure code stands in for
 * the call, which is not made; a success code (VK_SUBOPTIMAL_KHR) replaces the call's own
 * VK_SUCCESS. One-shot; PSTEP_NONE is disarmed. */
enum { PSTEP_NONE, PSTEP_FRAME_WAIT, PSTEP_ACQUIRE, PSTEP_IMAGE_WAIT, PSTEP_RESET_CMD,
       PSTEP_BEGIN_CMD, PSTEP_END_CMD, PSTEP_RESET_FENCE, PSTEP_SUBMIT, PSTEP_CAP_ALLOC,
       PSTEP_PRESENT, PSTEP_OVERLAY_LAYERS, PSTEP_OVERLAY_SUBMIT,
       PSTEP_OVL_SUBMIT, PSTEP_OVL_WAIT };
static int      s_pstep_fault = PSTEP_NONE;
static VkResult s_pstep_fault_result = VK_SUCCESS;

/* A lost device (#5857), described at sdl3vk_device_lost_at. s_device_lost: the renderer is
 * terminal because the device was lost, and sdl3vk_device_restart may still make it again; it
 * says so only while s_renderer_terminal is set. s_loss_made_up: a fault seam, not the driver,
 * supplied the VK_ERROR_DEVICE_LOST being reported, so the real device still works. */
static int      s_device_lost = 0;
static int      s_loss_made_up = 0;
static unsigned s_device_losses = 0;        /* since init */
static char     s_loss_text[256];           /* the last loss: the step that saw it, the last work */
static const char *s_last_work = NULL;      /* what the last queue submission held, and its size */
static unsigned s_last_work_ops = 0;
static uint64_t s_last_work_n = 0;          /* submissions noted since init */

int sdl3vk_device_lost(void) { return s_renderer_terminal && s_device_lost; }

void sdl3vk_device_lost_made_up(void) { s_loss_made_up = 1; }

void sdl3vk_note_gpu_work(const char *what, unsigned ops) {
    s_last_work = what;
    s_last_work_ops = ops;
    s_last_work_n++;
}

static int pstep_skips(int step) {
    if (s_pstep_fault != step || s_pstep_fault_result >= 0) return 0;
    s_pstep_fault = PSTEP_NONE;
    if (s_pstep_fault_result == VK_ERROR_DEVICE_LOST) s_loss_made_up = 1;
    return 1;
}

static VkResult pstep_after(int step, VkResult r) {
    if (s_pstep_fault != step || r != VK_SUCCESS) return r;
    s_pstep_fault = PSTEP_NONE;
    return s_pstep_fault_result;
}

#define PSTEP_VK(step, expr) (pstep_skips(step) ? s_pstep_fault_result : pstep_after((step), (expr)))

/* Game-frame presents never wait for the presentation engine while this is set
 * (sdl3vk_set_present_nowait); the s_present_busy_* counts are the frames returned not shown. */
static int      s_present_nowait = 0;
static int      s_present_again = 0;   /* sdl3vk_set_present_again */
static uint64_t s_present_busy_image = 0;  /* acquire: the presentation engine held every image */
static uint64_t s_present_busy_slot = 0;   /* the frame slot's submission was still pending */
static uint64_t s_present_busy_surface = 0;  /* the window had no surface (Android background) */

/* Low latency (#2299, sdl3vk.h). s_present_ids: the device has both features on, so each game
 * frame carries a present id; s_present_shown_fn stands in for the wait in the selftest, whose
 * device may have neither. The ids run on across swapchains, and a new swapchain starts with none
 * waiting. */
static int      s_low_latency = SDL3VK_LOW_LATENCY_OFF;
static Sdl3VkLatencyPath s_latency_path = SDL3VK_LATENCY_NONE;
static int      s_present_ids = 0;
static PFN_vkWaitForPresentKHR s_wait_for_present = NULL;
static VkResult (*s_present_shown_fn)(uint64_t id) = NULL;
static uint64_t s_latency_id = 0;          /* the newest game frame enqueued */
static uint64_t s_latency_shown = 0;       /* the newest known to have reached the screen */
static int      s_latency_fifo = 0;        /* the swapchain is FIFO: only there can frames queue */
static Sdl3VkQueueDrain s_latency_drain;
static uint64_t s_latency_skipped = 0;
static uint64_t s_latency_samples = 0, s_latency_waiting = 0;  /* presents counted; their sum */
static double   s_latency_hud = 0.0;       /* mean frames waiting over the last whole window */
static uint64_t s_latency_hud_samples = 0, s_latency_hud_waiting = 0;

/* The window's surface (#360). s_surface_lost: the VkSurfaceKHR can present nothing more (a
 * present or an acquire reported VK_ERROR_SURFACE_LOST_KHR, or the app went to the background,
 * where Android destroys the window's surface) and is replaced before the next present.
 * s_app_background: SDL reported the app in the background (SDL_EVENT_WILL_ENTER_BACKGROUND or
 * SDL_EVENT_DID_ENTER_BACKGROUND) and not yet back (SDL_EVENT_DID_ENTER_FOREGROUND); no present
 * is shown meanwhile. SDL sends those events on Android and iOS only, so on the desktop both
 * stay 0 unless a surface is lost. s_app_away_since_ns: when it left, while that time is still to
 * be reported; 0 otherwise. */
static int      s_surface_lost = 0;
static int      s_app_background = 0;
static unsigned s_background_seen = 0;   /* times the app went to the background */
static uint64_t s_app_away_since_ns = 0;
/* Only the scheduler knows which part of each period a held pump or a pause covers. Keep the
 * endpoints of every pair until taken, including both sides of every foreground gap. */
static SrAwayPeriod *s_away_periods;
static size_t s_away_period_n, s_away_period_cap, s_away_period_next;
/* When the last poll finished (SDL_GetTicksNS). The game polls every frame, so it cannot have
 * run unobserved for longer than the gap since then. */
static uint64_t s_poll_end_ns = 0;
/* 1 while the current surface may be replaced when it is lost: a frame was shown on it, or the
 * platform took the window away since it was made (the background, or no window surface), or it
 * is the surface init made. A surface made by replace_surface starts at 0, so one lost again
 * before any frame was shown on it, with the window still there, is terminal: otherwise a window
 * whose every surface is lost at the acquire or the present would get a new surface on every
 * present, and nothing would ever be shown or end it (#360). */
static int      s_surface_proven = 1;
/* Set from the first present held back for lack of a window surface until presenting resumes:
 * one line marks each edge, so a device log shows the background period. s_withheld_from is the
 * held-back count when it began. */
static int      s_surface_withheld = 0;
static uint64_t s_withheld_from = 0;
/* The newest game-frame present found the window without a surface or without pixels
 * (sdl3vk_present_unseen). */
static int      s_present_unseen = 0;

/* Fence-status seam for the same selftest: it stands in a frame slot whose submission is still
 * pending. NULL in production, like s_acquire_fn below. */
static VkResult (*s_fence_status_fn)(VkDevice, VkFence) = NULL;

/* Acquire seam for the present-pacing selftest, which stands in a display that holds every
 * image. File-static with no exported setter: only sdl3vk_selftest.inc, included below, sets it,
 * and the production path is the NULL branch. */
typedef VkResult (*Sdl3VkAcquireFn)(VkDevice, VkSwapchainKHR, uint64_t, VkSemaphore, VkFence,
                                    uint32_t *);
static Sdl3VkAcquireFn s_acquire_fn = NULL;

/* Present seam for the same selftests: it sees what a present carries. NULL in production. */
static VkResult (*s_queue_present_fn)(VkQueue, const VkPresentInfoKHR *) = NULL;

static VkResult present_acquire(uint64_t timeout, VkSemaphore sem, uint32_t *idx) {
    return s_acquire_fn ? s_acquire_fn(s_dev, s_swap, timeout, sem, VK_NULL_HANDLE, idx)
                        : vkAcquireNextImageKHR(s_dev, s_swap, timeout, sem, VK_NULL_HANDLE, idx);
}

void sdl3vk_set_present_nowait(int on) { s_present_nowait = on ? 1 : 0; }
void sdl3vk_set_present_again(int on) { s_present_again = on ? 1 : 0; }
uint64_t sdl3vk_present_busy_count(void) {
    return s_present_busy_image + s_present_busy_slot + s_present_busy_surface + s_latency_skipped;
}

int sdl3vk_renderer_terminal(void) {
    return s_renderer_terminal;
}

int sdl3vk_parse_hdr(const char *value) {
    if (!value || !value[0] || strcmp(value, "off") == 0) return 0;
    if (strspn(value, "0123456789") != strlen(value) || strlen(value) > 4u) return -1;
    const int nits = atoi(value);
    return nits >= SDL3VK_HDR_NITS_MIN && nits <= SDL3VK_HDR_NITS_MAX ? nits : -1;
}

int sdl3vk_pick_hdr10_pair(int count, const int *formats, const int *color_spaces,
                           const unsigned *features) {
    static const int order[] = { VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32 };
    if (!formats || !color_spaces || !features) return -1;
    for (size_t k = 0; k < sizeof order / sizeof order[0]; k++)
        for (int i = 0; i < count; i++)
            if (formats[i] == order[k] && color_spaces[i] == (int)VK_COLOR_SPACE_HDR10_ST2084_EXT &&
                (features[i] & VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) return i;
    return -1;
}

Sdl3VkHdrState sdl3vk_hdr_state(void) {
    if (!s_hdr_nits) return SDL3VK_HDR_NONE;
    return s_hdr_on ? SDL3VK_HDR_ON : SDL3VK_HDR_UNAVAILABLE;
}

int sdl3vk_parse_low_latency(const char *value) {
    if (!value || !value[0] || strcmp(value, "off") == 0) return SDL3VK_LOW_LATENCY_OFF;
    if (strcmp(value, "on") == 0) return SDL3VK_LOW_LATENCY_ON;
    if (strcmp(value, "measure") == 0) return SDL3VK_LOW_LATENCY_MEASURE;
    return -1;
}

Sdl3VkLatencyPath sdl3vk_pick_latency_path(bool asked, const char *const *extensions, int count,
                                           bool present_id, bool present_wait) {
    if (!asked) return SDL3VK_LATENCY_NONE;
    bool has_id = false, has_wait = false;
    for (int i = 0; extensions && i < count; i++) {
        if (strcmp(extensions[i], VK_KHR_PRESENT_ID_EXTENSION_NAME) == 0) has_id = true;
        if (strcmp(extensions[i], VK_KHR_PRESENT_WAIT_EXTENSION_NAME) == 0) has_wait = true;
    }
    return has_id && has_wait && present_id && present_wait ? SDL3VK_LATENCY_PRESENT_WAIT
                                                            : SDL3VK_LATENCY_UNAVAILABLE;
}

Sdl3VkLatencyPath sdl3vk_latency_path(void) { return s_latency_path; }
uint64_t sdl3vk_latency_skipped(void) { return s_latency_skipped; }

int sdl3vk_queue_drain_step(Sdl3VkQueueDrain *d, unsigned waiting) {
    if (d->settle) { d->settle--; return 0; }
    if (d->due) {
        /* Skipped where the count is at its lowest: a frame made with the queue full would not have
         * been taken anyway, and leaving that one out shortens nothing. A count that has risen
         * for good meanwhile (a display slower than the game) is judged again from the start. */
        if (waiting > d->tried) {
            if (++d->seen >= SDL3VK_QUEUE_WINDOW) d->due = d->seen = d->tried = d->stood = 0;
            return 0;
        }
        d->due = d->seen = 0;
        d->settle = SDL3VK_QUEUE_SETTLE;
        return 1;
    }
    if (!d->seen) d->sum = 0;
    if (!d->seen || waiting < d->low) d->low = waiting;
    d->sum += waiting;
    d->seen++;
    if (d->tried) {
        /* A frame taken out of a queue is gone at once. A count that falls only later fell because
         * the display and the game drift past each other, which it does on every beat, skip or
         * no skip: it is no queue, and that count is left alone. */
        if (d->seen < SDL3VK_QUEUE_CHECK) return 0;
        /* Not lowered: the lowest count is where it was, or the mean fell by less than half a frame. */
        if (d->low >= d->tried || (2u * d->sum + SDL3VK_QUEUE_CHECK) * SDL3VK_QUEUE_WINDOW >
                                      2u * d->tried_sum * SDL3VK_QUEUE_CHECK)
            d->floor = d->low > d->tried ? d->low : d->tried;
        else {
            d->again = d->last && d->tried >= d->last;
            d->last = d->tried;
        }
        d->seen = d->tried = d->stood = 0;
        return 0;
    }
    if (d->seen < SDL3VK_QUEUE_WINDOW) return 0;
    d->seen = 0;
    if (d->low <= d->floor) { d->stood = 0; return 0; }
    /* A count still rising is not a standing one: judged now, the skip would be measured against a
     * figure the queue had already passed. */
    d->stood = d->stood && d->low <= d->before ? d->stood + 1u : 1u;
    d->before = d->low;
    /* A count that is back after a skip took it away has to stand for longer, and longer still the
     * next time: a drift that fell just as a frame was skipped falls by itself before that. */
    if (d->stood < (!d->last || d->low < d->last ? 2u : d->again ? 8u : 5u)) return 0;
    d->tried = d->low;
    d->tried_sum = d->sum;
    d->due = 1;
    return sdl3vk_queue_drain_step(d, waiting);
}

/* The performance HUD's row: the mean number of frames queued for the display over the last window
 * of presents, or why there is no figure. */
static void latency_hud_text(char *out, size_t cap) {
    if (s_latency_path != SDL3VK_LATENCY_PRESENT_WAIT) snprintf(out, cap, "Queue:     Unavailable");
    else if (!s_latency_fifo) snprintf(out, cap, "Queue:     VSync off");
    else snprintf(out, cap, "Queue:     %.1f frames", s_latency_hud);
}

/* A swapchain's presents are its own: none of an earlier one's is waited for, and what its display
 * path needed is learned again. */
static void latency_new_swapchain(VkPresentModeKHR mode) {
    s_latency_shown = s_latency_id;
    s_latency_fifo = mode == VK_PRESENT_MODE_FIFO_KHR;
    memset(&s_latency_drain, 0, sizeof s_latency_drain);
}

/* Counts the game frames still waiting for the screen, without waiting for one, and returns 1 when
 * this present is to be skipped. Any result but "shown" and "not yet" (a swapchain out of date, a
 * lost surface or device) is left to the acquire that follows, which handles each. */
static int shown_watches(uint64_t *done);   /* the picture watch (#5856), below */

static int latency_skip_present(void) {
    if (s_latency_path != SDL3VK_LATENCY_PRESENT_WAIT || !s_latency_fifo) return 0;
    /* While the picture watch runs, its thread waits for the same ids: it is asked, so the swapchain
     * never has two waits at once. */
    uint64_t seen = 0;
    const int watched = !s_present_shown_fn && shown_watches(&seen);
    if (watched && seen > s_latency_shown) s_latency_shown = seen < s_latency_id ? seen : s_latency_id;
    while (!watched && s_latency_shown < s_latency_id) {
        const uint64_t next = s_latency_shown + 1u;
        const VkResult r = s_present_shown_fn ? s_present_shown_fn(next)
                                              : s_wait_for_present(s_dev, s_swap, next, 0);
        if (r == VK_TIMEOUT) break;
        if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) return 0;
        s_latency_shown = next;
    }
    const unsigned waiting = (unsigned)(s_latency_id - s_latency_shown);
    s_latency_samples++;
    s_latency_waiting += waiting;
    s_latency_hud_waiting += waiting;
    if (++s_latency_hud_samples >= SDL3VK_QUEUE_WINDOW) {
        s_latency_hud = (double)s_latency_hud_waiting / (double)s_latency_hud_samples;
        s_latency_hud_samples = s_latency_hud_waiting = 0;
    }
    if (s_low_latency != SDL3VK_LOW_LATENCY_ON) return 0;
    if (!sdl3vk_queue_drain_step(&s_latency_drain, waiting)) return 0;
    s_latency_skipped++;
    return 1;
}

/* Prints a line ending "; the renderer is terminal" and records that the transition is named.
 * The step that failed (a fence wait, a swapchain rebuild) prints its own line with its
 * VkResult; present_common's exit prints one only when no step below it named the transition,
 * so a terminal transition prints one line. */
static void terminal_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    s_terminal_reported = 1;
    s_terminal_lines++;
}

/* The one answer to VK_ERROR_DEVICE_LOST (#5857): the presenter, the GE's renderer (ge_gpu.c) and
 * the passes drawn with the presenter's device (device_proc_addr) all report here, with the step
 * that saw it. The renderer is terminal until sdl3vk_device_restart makes the graphics again, or
 * for good. The line names the last work given to the device, so a draw of ours that loses it is
 * not hidden by the restart. A second report of the same loss says nothing.
 *
 * On a lost device all work counts as finished: nothing waits for it, and every object may be
 * destroyed (Vulkan 1.1, "Lost Device": for whether a resource is in use, VK_ERROR_DEVICE_LOST is
 * VK_SUCCESS). A made-up loss leaves a working device with work on it, so that work is waited for
 * here, once: from then on both look the same. */
void sdl3vk_device_lost_at(const char *step) {
    const int made_up = s_loss_made_up;
    s_loss_made_up = 0;
    if (sdl3vk_device_lost()) return;
    if (made_up && s_dev) (void)vkDeviceWaitIdle(s_dev);
    s_renderer_terminal = 1;
    s_device_lost = 1;
    s_device_losses++;
    if (s_last_work)
        snprintf(s_loss_text, sizeof s_loss_text, "%s failed with VK_ERROR_DEVICE_LOST; the last work "
                 "given to the graphics card was %s (%u operation(s), submission %llu)", step, s_last_work,
                 s_last_work_ops, (unsigned long long)s_last_work_n);
    else
        snprintf(s_loss_text, sizeof s_loss_text, "%s failed with VK_ERROR_DEVICE_LOST; no work was given "
                 "to the graphics card", step);
    terminal_line("sdl3vk: %s; the renderer is terminal\n", s_loss_text);
    fflush(stderr);
}

unsigned sdl3vk_device_losses(void) { return s_device_losses; }
const char *sdl3vk_device_loss_text(void) { return s_loss_text; }

/* Whether a Vulkan call failed; a lost device is reported under the call's name. */
static int vk_failed(VkResult r, const char *call) {
    if (r == VK_ERROR_DEVICE_LOST) sdl3vk_device_lost_at(call);
    return r != VK_SUCCESS;
}

void sdl3vk_present_fault_inject(int vk_result) {
    s_present_fault_armed = 1;
    s_present_fault_result = (VkResult)vk_result;
}

#ifdef SR_GUI_DIALOG_RENDER_SELFTEST
void sdl3vk_dialog_test_fail_submit(void) {
    s_pstep_fault = PSTEP_SUBMIT;
    s_pstep_fault_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;   /* terminal for good, as no restart answers it */
}
#endif

void sdl3vk_present_fault_clear(void) {
    s_present_fault_armed = 0;
    s_present_fault_result = VK_SUCCESS;
}

int sdl3vk_present_timestamps(uint64_t *timed, uint64_t *ns) {
    if (timed) *timed = s_pts_timed;
    if (ns) *ns = s_pts_ns;
    return s_pts_pool != VK_NULL_HANDLE;
}

uint64_t sdl3vk_swapchain_generation(void) {
    return s_swapchain_gen;
}

uint64_t sdl3vk_frame_semaphore_generation(void) {
    return s_frame_sem_gen;
}

/* ---- performance overlay (HUD) ------------------------------------------------------ */

static int s_hud_enabled = 0;    /* SDL3VK_HUD_*: 0 off */
static int s_developer = 0;      /* SR_DEVELOPER_MODE: the profile HUD is offered */
static int (*s_audio_active_cb)(void) = NULL;
static int (*s_logic_slowed_cb)(unsigned *rate) = NULL;
/* The save key's action (F2, sdl3vk_set_savestate_key_cb); NULL: the key does nothing. */
static void (*s_savestate_key_cb)(void) = NULL;
static SDL_Surface  *s_hud_surf = NULL;
static SDL_Renderer *s_hud_ren = NULL;
static VkFormat      s_hud_fmt = VK_FORMAT_UNDEFINED;
/* The last HUD composition (#314): how many times a present copied the HUD into the window's
 * image, the rectangle it covered, and the image's size then. The capture selftest checks it. */
static struct { unsigned copies; int x, y, w, h, swap_w, swap_h; } s_hud_last;

int sdl3vk_hud_is_enabled(void) {
    return s_hud_enabled != SDL3VK_HUD_OFF;
}

int sdl3vk_hud_mode(void) {
    return s_hud_enabled;
}

int sdl3vk_developer_mode(void) {
    return s_developer;
}

int sdl3vk_hud_next_mode(int mode, int developer) {
    if (mode == SDL3VK_HUD_OFF) return SDL3VK_HUD_PERF;
    if (mode == SDL3VK_HUD_PERF && developer) return SDL3VK_HUD_PROFILE;
    return SDL3VK_HUD_OFF;
}

static void hud_set_mode(int mode) {
    s_hud_enabled = mode == SDL3VK_HUD_PROFILE && s_developer ? SDL3VK_HUD_PROFILE
                  : mode != SDL3VK_HUD_OFF ? SDL3VK_HUD_PERF : SDL3VK_HUD_OFF;
    if (s_hud_enabled != SDL3VK_HUD_OFF) {
        sr_perf_enable_counters();
    }
}

void sdl3vk_hud_set_enabled(int enabled) {
    /* On keeps the profile HUD a developer already chose. */
    hud_set_mode(!enabled ? SDL3VK_HUD_OFF
                          : s_hud_enabled != SDL3VK_HUD_OFF ? s_hud_enabled : SDL3VK_HUD_PERF);
}

void sdl3vk_set_audio_active_cb(int (*cb)(void)) {
    s_audio_active_cb = cb;
}

void sdl3vk_set_logic_slowed_cb(int (*cb)(unsigned *rate)) {
    s_logic_slowed_cb = cb;
}

void sdl3vk_set_savestate_key_cb(void (*cb)(void)) {
    s_savestate_key_cb = cb;
}

const char *sdl3vk_logic_notice_text(char *out, size_t cap, unsigned rate) {
    if (out && cap) snprintf(out, cap, NK_UI_STR(RUNTIME_HUD_LOGIC_SLOWED), rate);
    return out;
}

static int (*s_ui_pass)(const Sdl3VkUiPass *frame);
static void (*s_ui_done)(int presented, int terminal);
static Sdl3VkShowPass s_show_pass;
static Sdl3VkShowDone s_show_done;
static uint64_t s_present_submitted;  /* present submissions made, the newest one's serial */
static uint64_t s_present_completed;  /* sdl3vk_present_completed */
static Sdl3VkUpscalePass s_upscale_pass;
static Sdl3VkUpscalePass s_rec_upscale_pass;  /* the recording's own upscaler (#2138) */
static int s_upscale_cpu_frame;  /* the last source present's SDL3VK_FRAME_*, for the held presents */
static int s_present_movie;      /* sdl3vk_set_present_movie: the next GPU image is a movie frame */
/* What the last present's frame blit read: its source image and size, its place in the window and
 * its filter. The capture selftest checks the presentation upscaler's image is what reaches the
 * window. */
static struct {
    VkImage src;
    int sw, sh, dx, dy, dw, dh;
    VkFilter filter;
} s_last_blit;

void sdl3vk_set_show_pass(Sdl3VkShowPass pass) {
    s_show_pass = pass;
}

void sdl3vk_set_show_done(Sdl3VkShowDone done) {
    s_show_done = done;
}

uint64_t sdl3vk_present_completed(void) {
    return s_present_completed;
}

/* A frame's submission has been seen finished: its slot is free, and the completed count moves
 * up to it (it never moves back, as slots can be waited out of order). */
static void present_frame_finished(PresentFrame *f) {
    f->submitted = 0;
    f->source = VK_NULL_HANDLE;
    if (f->serial > s_present_completed) s_present_completed = f->serial;
    /* The swapchain images this submission drew to need no wait any more. Left in the table, the
     * fence would stand for the slot's next submission, which draws to another image, and a
     * present of this image would wait for that one instead (#4303). */
    for (size_t i = 0; i < sizeof s_swap_img_fence / sizeof s_swap_img_fence[0]; i++)
        if (s_swap_img_fence[i] == f->fence) s_swap_img_fence[i] = VK_NULL_HANDLE;
}

/* Claims swapchain image idx, just acquired, for slot f's coming submission and returns the fence
 * to wait for before drawing to it: the slot's whose submission last drew to the image while that
 * submission may still run, or VK_NULL_HANDLE. Every present path waits for its slot first
 * (wait_present_frame), which clears that slot's images (present_frame_finished), so a fence in
 * the table always stands for the submission that drew to its image. */
static VkFence present_image_claim(uint32_t idx, PresentFrame *f) {
    const VkFence wait = s_swap_img_fence[idx] != f->fence ? s_swap_img_fence[idx] : VK_NULL_HANDLE;
    s_swap_img_fence[idx] = f->fence;
    return wait;
}

static void present_frame_submitted(PresentFrame *f) {
    f->submitted = 1;
    f->serial = ++s_present_submitted;
}

void sdl3vk_set_upscale_pass(Sdl3VkUpscalePass pass) {
    s_upscale_pass = pass;
}

void sdl3vk_set_present_movie(int movie) { s_present_movie = movie ? 1 : 0; }
int sdl3vk_present_frame_kind(void) { return s_upscale_cpu_frame; }

void sdl3vk_set_record_upscale_pass(Sdl3VkUpscalePass pass) {
    s_rec_upscale_pass = pass;
}

void sdl3vk_set_ui_pass(int (*pass)(const Sdl3VkUiPass *frame)) {
    s_ui_pass = pass;
}

void sdl3vk_set_ui_done(void (*done)(int presented, int terminal)) {
    s_ui_done = done;
}

static uint32_t s_buttons;
static uint8_t  s_lx = 128, s_ly = 128;
static int      s_pad_present;

/* ---- validation layer (issue #57) --------------------------------------------------- */

static int         s_validation_on;      /* SR_VULKAN_VALIDATION requested AND enabled */
static atomic_int  s_validation_errors;  /* ERROR-severity messages since init, the known ones apart; the layer
                                          * calls back on the thread that called Vulkan, ge_gpu.c's
                                          * nk-prewarm too */
static atomic_int  s_validation_known;   /* ERROR-severity messages s_validation_known_fn named */
static int       (*s_validation_known_fn)(const char *id_name, const char *message);
static VkDebugUtilsMessengerEXT s_validation_msgr;
static PFN_vkDestroyDebugUtilsMessengerEXT s_validation_destroy;

static VKAPI_ATTR VkBool32 VKAPI_CALL s_validation_cb(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT type,
    const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
    (void)type; (void)user;
    const int error = (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) != 0;
    const char *message = data && data->pMessage ? data->pMessage : "(no message)";
    if (error && s_validation_known_fn && s_validation_known_fn(data ? data->pMessageIdName : NULL, message)) {
        /* Only the first is printed: a run can hold thousands of them. */
        if (atomic_fetch_add(&s_validation_known, 1) == 0) fprintf(stderr, "[VulkanValidation] KNOWN: %s\n", message);
        return VK_FALSE;
    }
    if (error) atomic_fetch_add(&s_validation_errors, 1);
    fprintf(stderr, "[VulkanValidation] %s: %s\n", error ? "ERROR" : "WARNING", message);
    return VK_FALSE;
}

int sdl3vk_validation_error_count(void) { return atomic_load(&s_validation_errors); }
int sdl3vk_validation_known_count(void) { return atomic_load(&s_validation_known); }
void sdl3vk_validation_set_known(int (*known)(const char *id_name, const char *message)) {
    s_validation_known_fn = known;
}

#define VK_TRY(expr) do { VkResult vr_ = (expr); if (vr_ != VK_SUCCESS) { \
    fprintf(stderr, "sdl3vk: %s failed: %d\n", #expr, (int)vr_); return 0; } } while (0)

static uint32_t find_mem_type(uint32_t bits, VkMemoryPropertyFlags want) {
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & want) == want)
            return i;
    return UINT32_MAX;
}

/* A failed wait (device lost, out of memory) leaves the frame's submission possibly running, so
 * its command buffer, semaphores and staging memory can never be reused: the renderer is
 * terminal (#1377). */
static int wait_present_frame(PresentFrame *f) {
    if (!f->submitted) return 1;
    if (sdl3vk_device_lost()) return 0;   /* what the frame drew or copied is lost with it */
    uint64_t wait_started = sr_perf_now_ns();
    const uint64_t ace_from = g_ace_on ? SDL_GetTicksNS() : 0u;
    VkResult r = PSTEP_VK(PSTEP_FRAME_WAIT, vkWaitForFences(s_dev, 1, &f->fence, VK_TRUE, UINT64_MAX));
    /* The speed readout's GPU LIMITED verdict (ace.h, ace_note_gpu_wait). */
    if (g_ace_on) ace_note_gpu_wait(SDL_GetTicksNS() - ace_from);
    if (wait_started) {
        sr_perf_vulkan_wait(wait_started, 0);
        sr_perf_present_wait(wait_started);
    }
    if (vk_failed(r, "the present frame's vkWaitForFences")) {
        if (!sdl3vk_device_lost())
            terminal_line("sdl3vk: present frame fence wait failed: %d; the renderer is terminal\n",
                          (int)r);
        s_renderer_terminal = 1;
        return 0;
    }
    present_frame_finished(f);
    if (f->ts_written) {
        uint64_t v[2];
        uint32_t q = (uint32_t)(f - s_frame) * 2u;
        f->ts_written = 0;
        if (!vk_failed(vkGetQueryPoolResults(s_dev, s_pts_pool, q, 2u, sizeof v, v, sizeof v[0],
                                             VK_QUERY_RESULT_64_BIT), "vkGetQueryPoolResults")) {
            const uint64_t ns = (uint64_t)((double)(((v[1] & s_pts_mask) - (v[0] & s_pts_mask)) &
                                                    s_pts_mask) * s_pts_period_ns);
            s_pts_timed++;
            s_pts_ns += ns;
            sr_perf_gpu_present_time(ns);
        }
    }
    return 1;
}

/* The no-wait form of wait_present_frame for a game-frame present under
 * sdl3vk_set_present_nowait: 1 when the frame is free (its bookkeeping done as the wait does),
 * 0 while its submission is still pending, -1 on failure (the renderer is terminal). The
 * submission waited on its acquire semaphore, which a FIFO display may signal only at its own
 * vblank, so a pending frame can be the display holding the guest back; under MAILBOX or
 * IMMEDIATE it is the GPU running PRESENT_FRAMES presents behind. Either way the guest does
 * not wait for it. */
static int poll_present_frame(PresentFrame *f) {
    if (!f->submitted || s_pstep_fault == PSTEP_FRAME_WAIT) return wait_present_frame(f) ? 1 : -1;
    VkResult r = s_fence_status_fn ? s_fence_status_fn(s_dev, f->fence)
                                   : vkGetFenceStatus(s_dev, f->fence);
    if (r == VK_NOT_READY) return 0;
    if (vk_failed(r, "the present frame's vkGetFenceStatus")) {
        if (!sdl3vk_device_lost())
            terminal_line("sdl3vk: present frame fence status failed: %d; the renderer is terminal\n",
                          (int)r);
        s_renderer_terminal = 1;
        return -1;
    }
    return wait_present_frame(f) ? 1 : -1;
}

int sdl3vk_present_backlog(void) {
    int n = 0;
    if (!s_present_nowait || !s_dev || s_renderer_terminal) return 0;
    for (int i = 0; i < PRESENT_FRAMES; i++) {
        if (!s_frame[i].submitted) continue;
        const VkResult r = s_fence_status_fn ? s_fence_status_fn(s_dev, s_frame[i].fence)
                                             : vkGetFenceStatus(s_dev, s_frame[i].fence);
        n += r == VK_NOT_READY;
    }
    return n;
}

static int wait_all_present_frames(void) {
    for(int i=0;i<PRESENT_FRAMES;i++)if(!wait_present_frame(&s_frame[i]))return 0;
    return 1;
}

/* ---- swapchain ---------------------------------------------------------------------- */

static void destroy_swapchain(void) {
    if (s_swap) { vkDestroySwapchainKHR(s_dev, s_swap, NULL); s_swap = VK_NULL_HANDLE; }
}

/* After the swapchain whose presents waited on them is gone (#1799). */
static void destroy_present_semaphores(void) {
    for (size_t i = 0; i < sizeof(s_swap_sem_done) / sizeof(s_swap_sem_done[0]); i++) {
        if (s_swap_sem_done[i]) vkDestroySemaphore(s_dev, s_swap_sem_done[i], NULL);
        s_swap_sem_done[i] = VK_NULL_HANDLE;
    }
}

/* ---- when each game picture reached the screen (#5856) -------------------------------------------
 * The scheduler paces an Enhanced or Ace run by the screen (sched.c pace_follow_screen), so it needs
 * the screen's own refreshes. When a present returns says nothing of them: a present never waits,
 * so its times only repeat the game's pace. With VK_KHR_present_id and VK_KHR_present_wait each
 * game frame carries an id, and one thread waits for each id in turn and notes when it was shown.
 * Without them, without VSync (FIFO) and in an Authentic run nothing is reported and no thread
 * runs. The thread is the only user of these fields besides the presenter's, under s_shown_mutex.
 * vkWaitForPresentKHR may run beside the presenter's own calls on the swapchain, except its
 * destruction, which shown_leave_swapchain() comes before. Low latency asks this thread instead of
 * waiting too (latency_skip_present). */
#define SHOWN_WAIT_NS 20000000ull   /* the longest the presenter can wait for the thread */
static uint64_t        s_present_id;             /* the newest id given; they run on across swapchains */
static int             s_shown_fifo;             /* the swapchain waits for the screen's refresh */
static int             s_shown_wanted;           /* this run asks for the times (shown_wanted) */
static SDL_Thread     *s_shown_thread;
static SDL_Mutex      *s_shown_mutex;
static SDL_Condition  *s_shown_cond;
static VkSwapchainKHR  s_shown_swap;             /* what the thread waits on; none: it rests */
static uint64_t        s_shown_newest, s_shown_done;   /* ids presented to it, and settled */
static int             s_shown_waiting, s_shown_quit;
static SrShown         s_shown[64];              /* not taken yet, oldest first */
static unsigned        s_shown_n;
static uint64_t        s_shown_queued_ns[16];    /* when each of the newest ids was presented */
static uint32_t        s_screen_epoch;
static int             s_screen_stale = 1;       /* the screen or its mode may have changed */
static uint64_t        s_screen_period_ns;

static void shown_wait_next(void) {   /* s_shown_mutex is held */
    const VkSwapchainKHR swap = s_shown_swap;
    const uint64_t id = s_shown_done + 1u;
    s_shown_waiting = 1;
    SDL_UnlockMutex(s_shown_mutex);
    const VkResult r = s_wait_for_present(s_dev, swap, id, SHOWN_WAIT_NS);
    const uint64_t now = SDL_GetTicksNS();
    SDL_LockMutex(s_shown_mutex);
    s_shown_waiting = 0;
    SDL_BroadcastCondition(s_shown_cond);
    if (swap != s_shown_swap || r == VK_TIMEOUT) return;
    if (r != VK_SUCCESS && r != VK_SUBOPTIMAL_KHR) {   /* lost or out of date: the present says so */
        s_shown_done = s_shown_newest;
        return;
    }
    s_shown_done = id;
    if (s_shown_newest - id < 16u && s_shown_n < sizeof s_shown / sizeof s_shown[0])
        s_shown[s_shown_n++] = (SrShown){ s_shown_queued_ns[id % 16u], now };
}

static int SDLCALL shown_main(void *unused) {
    (void)unused;
    (void)SDL_SetCurrentThreadPriority(SDL_THREAD_PRIORITY_HIGH);   /* refused: the times jitter more */
    SDL_LockMutex(s_shown_mutex);
    while (!s_shown_quit) {
        if (s_shown_swap && s_shown_done < s_shown_newest) shown_wait_next();
        else SDL_WaitCondition(s_shown_cond, s_shown_mutex);
    }
    SDL_UnlockMutex(s_shown_mutex);
    return 0;
}

/* The frame with s_present_id was handed to the presentation engine. */
static void shown_presented(uint64_t queued_ns) {
    if (!s_shown_thread || !s_shown_fifo) return;
    SDL_LockMutex(s_shown_mutex);
    s_shown_swap = s_swap;
    /* An id whose present failed is never shown; the wait for the next one skips it. */
    if (s_shown_done == s_shown_newest) s_shown_done = s_present_id - 1u;
    s_shown_newest = s_present_id;
    s_shown_queued_ns[s_present_id % 16u] = queued_ns;
    SDL_BroadcastCondition(s_shown_cond);
    SDL_UnlockMutex(s_shown_mutex);
}

/* 1 while the thread watches this swapchain's pictures, with the newest id it is done with. */
static int shown_watches(uint64_t *done) {
    if (!s_shown_thread || !s_shown_fifo) return 0;
    SDL_LockMutex(s_shown_mutex);
    *done = s_shown_done;
    SDL_UnlockMutex(s_shown_mutex);
    return 1;
}

/* Before the swapchain goes: returns once the thread is off it. */
static void shown_leave_swapchain(void) {
    if (!s_shown_thread) return;
    SDL_LockMutex(s_shown_mutex);
    s_shown_swap = VK_NULL_HANDLE;
    s_shown_done = s_shown_newest = s_present_id;
    s_shown_n = 0;
    while (s_shown_waiting) SDL_WaitCondition(s_shown_cond, s_shown_mutex);
    SDL_UnlockMutex(s_shown_mutex);
}

static void shown_stop(void) {
    if (s_shown_thread) {
        shown_leave_swapchain();
        SDL_LockMutex(s_shown_mutex);
        s_shown_quit = 1;
        SDL_BroadcastCondition(s_shown_cond);
        SDL_UnlockMutex(s_shown_mutex);
        SDL_WaitThread(s_shown_thread, NULL);
    }
    SDL_DestroyCondition(s_shown_cond);
    SDL_DestroyMutex(s_shown_mutex);
    s_shown_thread = NULL;
    s_shown_cond = NULL;
    s_shown_mutex = NULL;
    s_shown_quit = s_shown_fifo = s_shown_wanted = s_present_ids = 0;
    s_wait_for_present = NULL;
    s_present_id = s_shown_newest = s_shown_done = 0;
    s_shown_n = 0;
    s_screen_stale = 1;
}

/* Once the device exists. A thread that cannot start leaves the pace as it is on a PSP. */
static void shown_start(void) {
    if (!s_shown_wanted) return;   /* the ids can be Low latency's alone (latency_init) */
    s_shown_mutex = SDL_CreateMutex();
    s_shown_cond = SDL_CreateCondition();
    if (s_shown_mutex && s_shown_cond && s_wait_for_present)
        s_shown_thread = SDL_CreateThread(shown_main, "nk-shown", NULL);
    if (!s_shown_thread)
        fprintf(stderr, "sdl3vk: the screen's refreshes are not measured (%s)\n",
                s_wait_for_present ? SDL_GetError() : "no vkWaitForPresentKHR");
}

/* Whether the device is asked for present ids and waits: in an Enhanced or Ace run with VSync. */
static int shown_wanted(int have_present_id, int have_present_wait) {
    const char *vs = getenv("SR_VSYNC");
    if (!g_ace_on || !have_present_id || !have_present_wait || (vs && vs[0] && atoi(vs) == 0)) return 0;
    VkPhysicalDevicePresentIdFeaturesKHR id = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
    VkPhysicalDevicePresentWaitFeaturesKHR wait = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .pNext = &id };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &wait };
    vkGetPhysicalDeviceFeatures2(s_pdev, &f2);
    return id.presentId != VK_FALSE && wait.presentWait != VK_FALSE;
}

/* Queue-idle fault seam for the selftest: a nonzero VkResult stands in for the next wait. */
static VkResult s_idle_fault_result = VK_SUCCESS;

/* A swapchain may be destroyed only once every use of the images acquired from it has completed
 * (VUID-vkDestroySwapchainKHR-swapchain-01282). The frame fences cover the copies into those
 * images; the queue idle also covers each present's wait on its semaphore, which no fence covers.
 * A failed wait (device lost, out of memory) proves nothing idle: the swapchain is then neither
 * replaced nor destroyed, and the renderer is terminal (#1377). */
static int wait_swapchain_unused(void) {
    shown_leave_swapchain();
    if (!wait_all_present_frames()) {
        fprintf(stderr, "sdl3vk: a present frame's fence wait failed; the swapchain is kept\n");
    } else {
        if (s_idle_fault_result == VK_ERROR_DEVICE_LOST) s_loss_made_up = 1;
        VkResult r = s_idle_fault_result != VK_SUCCESS ? s_idle_fault_result
                                                       : vkQueueWaitIdle(s_queue);
        s_idle_fault_result = VK_SUCCESS;
        if (!vk_failed(r, "vkQueueWaitIdle")) return 1;
        fprintf(stderr, "sdl3vk: vkQueueWaitIdle failed: %d; the swapchain is kept\n", (int)r);
    }
    s_renderer_terminal = 1;
    return 0;
}

/* Surface seam for the lifecycle selftest: the next swapchain creation sees the 0x0 extent of a
 * minimized window. One-shot; 0 in production. */
static int s_swap_extent_zero_fault = 0;

/* Set while the window has no pixels (minimized, or dragged to zero height): the last
 * create_swapchain made none for that reason alone, so nothing failed and a later one can. */
static int s_swap_no_pixels = 0;

/* Window-surface seams for the surface selftest (#360), file-static like the ones above. While
 * s_no_window_surface_fault is set the platform has no window surface, as Android has none
 * between its surfaceDestroyed and the next surfaceCreated; s_surface_create_fault fails the next
 * surface creation, and s_surface_support_fault makes the next new surface one the present queue
 * family cannot present to (both one-shot). 0 in production. s_surface_gen counts the surfaces
 * made to replace a lost one since init. */
static int      s_no_window_surface_fault = 0;
static int      s_surface_create_fault = 0;
static int      s_surface_support_fault = 0;
/* The start's wait for a window surface (#5500): called with 0 as s_surface_create_fault fails a
 * creation, and with 1 at each turn of the wait. */
static void   (*s_start_surface_fn)(int turn) = NULL;
static uint64_t s_surface_gen = 0;
/* One-shot: the next swapchain creation finds the surface lost at its capabilities query
 * (SWAP_LOST_CAPS) or at vkCreateSwapchainKHR (SWAP_LOST_CREATE), which is not made.
 * SWAP_LOST_CAPS_WINDOW_GONE is SWAP_LOST_CAPS with the platform's window taken away as the
 * surface goes (it sets s_no_window_surface_fault), as Android does when it destroys the window.
 * 0 in production. */
enum { SWAP_LOST_NONE, SWAP_LOST_CAPS, SWAP_LOST_CREATE, SWAP_LOST_CAPS_WINDOW_GONE };
static int      s_swap_surface_lost_fault = SWAP_LOST_NONE;

static int swap_surface_lost_fault(int at) {
    const int window_gone = s_swap_surface_lost_fault == SWAP_LOST_CAPS_WINDOW_GONE &&
                            at == SWAP_LOST_CAPS;
    if (s_swap_surface_lost_fault != at && !window_gone) return 0;
    s_swap_surface_lost_fault = SWAP_LOST_NONE;
    if (window_gone) s_no_window_surface_fault = 1;
    return 1;
}

static int init_step_fails(void);
/* Set while sdl3vk_init creates its swapchain: each present semaphore is then one of its fallible
 * steps, as it was when the semaphores were per frame, so the init unwind reaches every one. */
static int s_swapchain_in_init = 0;

/* Set when the swapchain was made with a transform other than the surface's current one (the
 * identity transform on a rotated surface): the compositor rotates its images. */
static int s_swap_rotated_by_compositor = 0;

/* Surface seam for the lifecycle selftest: the next look at the surface in
 * swap_suboptimal_needs_rebuild finds it asking for a wider swapchain than the one made, as a
 * window resized under a rotated swapchain does. One-shot; 0 in production. */
static int s_swap_want_wider_fault = 0;

/* The same for a surface that is late with its new size, as Android's is after a move to another
 * screen (#6222): for this many looks it still has s_swap_old_size, and takes images of any size
 * up to its own. A swapchain made meanwhile counts as one of the old size. Its images have the
 * surface's true size, which every host's driver takes, so the old size must fit in it. 0 in
 * production. */
static int        s_swap_old_size_looks = 0;
static VkExtent2D s_swap_old_size;

/* The extent create_swapchain would pick now, clamped as it clamps, to compare with the clamped
 * extent the swapchain has: a surface whose largest image is smaller than its current extent must
 * not look changed on every frame. *has_window_size (may be NULL) is whether that is the window's
 * own size (sdl3vk_surface_has_window_size). 0 when the surface does not answer. */
static int swap_wanted_extent(unsigned *w, unsigned *h, int *has_window_size) {
    VkSurfaceCapabilitiesKHR caps;
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pdev, s_surf, &caps) != VK_SUCCESS) return 0;
    if (s_swap_old_size_looks) {
        s_swap_old_size_looks--;
        caps.currentExtent = s_swap_old_size;
        caps.minImageExtent = (VkExtent2D){ 1u, 1u };
    }
    int win_w = 0, win_h = 0;
    if (s_win) (void)SDL_GetWindowSizeInPixels(s_win, &win_w, &win_h);
    (void)sdl3vk_swap_extent((int)caps.supportedTransforms, (int)caps.currentTransform,
                             caps.currentExtent.width, caps.currentExtent.height,
                             (unsigned)win_w, (unsigned)win_h,
                             caps.minImageExtent.width, caps.minImageExtent.height,
                             caps.maxImageExtent.width, caps.maxImageExtent.height, w, h);
    if (has_window_size)
        *has_window_size = sdl3vk_surface_has_window_size(
            (int)caps.supportedTransforms, (int)caps.currentTransform, caps.currentExtent.width,
            caps.currentExtent.height, (unsigned)win_w, (unsigned)win_h, caps.minImageExtent.width,
            caps.minImageExtent.height, caps.maxImageExtent.width, caps.maxImageExtent.height);
    if (s_swap_want_wider_fault) { s_swap_want_wider_fault = 0; *w += 1u; }
    return 1;
}

/* Whether a suboptimal result asks for a rebuild. Android reports a swapchain whose transform
 * differs from the display's as suboptimal on every frame; when the compositor rotates it by
 * design, only a change of the window's own size needs a new swapchain, so a rebuild per frame
 * is not made. Everywhere else a suboptimal result rebuilds. */
static int swap_suboptimal_needs_rebuild(void) {
    unsigned w = 0, h = 0;
    if (!s_swap_rotated_by_compositor || !swap_wanted_extent(&w, &h, NULL)) return 1;
    return sdl3vk_suboptimal_needs_rebuild(1, w, h, s_swap_ext.width, s_swap_ext.height);
}

/* Set when SDL reports a new pixel size for the window (on Android a new display orientation
 * too). Not every driver reports a resized window as suboptimal or out of date: a Wayland surface
 * has no size of its own (#5667), and on Android the emulator never does. The swapchain made for
 * the old size would go on showing the picture stretched into the new window. The next present
 * or overlay query rebuilds it. */
static int s_swapchain_resize_pending = 0;

/* Whether the surface can still have its old size when SDL reports the window's new one, as on
 * Android (#6222). The swapchain made for the event may then have the old size too, and nothing
 * need say so later. So each present and overlay query after it looks at the surface again
 * (s_resize_looking) until it has the window's size, or until about two seconds have passed since
 * the event was taken (sdl3vk_resize_look). The selftest sets it on a PC. */
#if defined(__ANDROID__)
static int s_surface_size_late = 1;
#else
static int s_surface_size_late = 0;
#endif
static int      s_resize_looking = 0;
static uint64_t s_resize_look_from_ns = 0;
static uint64_t resize_clock_ns_default(void) { return SDL_GetTicksNS(); }
static uint64_t (*s_resize_clock_ns)(void) = resize_clock_ns_default;   /* test seam */

/* Rebuilds the swapchain for a window size change SDL reported, and again when the surface takes
 * its new size later. 0 when the renderer can go on (rebuilt, nothing to rebuild, kept as it was
 * because the window is minimized, or the surface was lost and the present replaces it); -1 when
 * the rebuild made the renderer terminal. */
static int create_swapchain(void);
static void touch_apply_setting(void);
static void focus_pause_apply_setting(void);
static void touch_pad_follow_pad(void);
static int apply_pending_resize(void) {
    if (!sdl3vk_resize_rebuild_due(s_swapchain_resize_pending || s_resize_looking,
                                   s_swap != VK_NULL_HANDLE, s_app_background,
                                   s_surface_lost)) return 0;
    unsigned w = 0, h = 0;
    if (s_swapchain_resize_pending) {
        /* The driver may have reported the resize first (Windows, X11), and the swapchain then
         * has the new size already. A minimized window has no size: the event waits until it has
         * one. Android always rebuilds: its event can also be a turn of the display at the same
         * size. */
        if (!s_surface_size_late && swap_wanted_extent(&w, &h, NULL)) {
            if (!w || !h) return 0;
            if (w == s_swap_ext.width && h == s_swap_ext.height) {
                s_swapchain_resize_pending = 0;
                return 0;
            }
        }
        s_swapchain_resize_pending = 0;
        s_resize_looking = s_surface_size_late;
        s_resize_look_from_ns = s_resize_clock_ns();
        fprintf(stderr, "sdl3vk: the window changed size; the swapchain is rebuilt\n");
    } else {
        int has_window_size = 0;
        const int answered = swap_wanted_extent(&w, &h, &has_window_size);
        const int changed = answered && w && h &&
                            (w != s_swap_ext.width || h != s_swap_ext.height);
        const int look = sdl3vk_resize_look(changed, has_window_size,
                                            s_resize_clock_ns() - s_resize_look_from_ns);
        s_resize_looking = (look & SDL3VK_RESIZE_LOOK_AGAIN) != 0;
        if (!(look & SDL3VK_RESIZE_REBUILD)) return 0;
        fprintf(stderr, "sdl3vk: the surface took its new size after the window; the swapchain is "
                        "rebuilt\n");
    }
    if (!create_swapchain() && s_renderer_terminal) return -1;
    return 0;
}

/* The surface's (format, colour space) pairs as create_swapchain reads them (#4545), with the
 * optimal-tiling features of each format the presenter draws into (sdl3vk_swap_format_order);
 * any other format is never taken, so its features are not asked for (0). */
typedef struct {
    VkResult result;        /* of the read of the entries (or of the count, when that failed) */
    int n;                  /* entries read */
    int complete;           /* VK_SUCCESS: every entry the surface offers was read */
    int reads;              /* count-and-read rounds it took (SURFACE_FORMAT_READS at most) */
    VkSurfaceFormatKHR *pairs;
    int *formats, *color_spaces;
    unsigned *features;
} SurfacePairs;

#ifdef SR_VIDEOREC_SELFTEST
/* Selftest builds only: the surface's list replaced by the n pairs the test gives, answered with
 * vkGetPhysicalDeviceSurfaceFormatsKHR's count and VK_INCOMPLETE rules. A list that grew between
 * the count and the read: the next `lag` count queries miss its last `grow` entries (one-shot
 * each), and every read returns the whole list's first *n entries, VK_INCOMPLETE while that is
 * not all of it. s_test_surface_counts counts the count queries. A nonzero usage mask is ANDed
 * into the surface's supportedUsageFlags. A pick that the real surface does not offer is not made
 * into a swapchain; s_test_surface_pick records every pick and s_test_swap_creates every
 * vkCreateSwapchainKHR call. */
static const VkSurfaceFormatKHR *s_test_surface_pairs;
static uint32_t s_test_surface_pair_n, s_test_surface_pair_grow, s_test_surface_pair_lag;
static uint32_t s_test_surface_counts;
static VkImageUsageFlags s_test_surface_usage_mask;
static unsigned s_test_swap_creates;
static struct { int index; int format; int color_space; int complete; int made; } s_test_surface_pick;

static VkResult surface_formats_query(uint32_t *n, VkSurfaceFormatKHR *out) {
    if (!s_test_surface_pairs) return vkGetPhysicalDeviceSurfaceFormatsKHR(s_pdev, s_surf, n, out);
    const uint32_t avail = s_test_surface_pair_n;
    if (!out) {
        s_test_surface_counts++;
        *n = avail;
        if (s_test_surface_pair_lag) {
            s_test_surface_pair_lag--;
            *n = avail > s_test_surface_pair_grow ? avail - s_test_surface_pair_grow : 1u;
        }
        return VK_SUCCESS;
    }
    const uint32_t w = *n < avail ? *n : avail;
    for (uint32_t i = 0; i < w; i++) out[i] = s_test_surface_pairs[i];
    *n = w;
    return w < avail ? VK_INCOMPLETE : VK_SUCCESS;
}

/* Whether the real surface offers this pair, so a swapchain can be made with it. */
static int test_surface_offers(VkSurfaceFormatKHR want) {
    uint32_t n = 0;
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(s_pdev, s_surf, &n, NULL) != VK_SUCCESS || !n) return 0;
    VkSurfaceFormatKHR *all = (VkSurfaceFormatKHR *)calloc(n, sizeof *all);
    int found = 0;
    if (all && vkGetPhysicalDeviceSurfaceFormatsKHR(s_pdev, s_surf, &n, all) >= VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++)
            if (all[i].format == want.format && all[i].colorSpace == want.colorSpace) found = 1;
    free(all);
    return found;
}
#else
static VkResult surface_formats_query(uint32_t *n, VkSurfaceFormatKHR *out) {
    return vkGetPhysicalDeviceSurfaceFormatsKHR(s_pdev, s_surf, n, out);
}
#endif

static void surface_pairs_free(SurfacePairs *sp) {
    free(sp->pairs);
    free(sp->formats);
    free(sp->color_spaces);
    free(sp->features);
    memset(sp, 0, sizeof *sp);
}

/* How many times surface_pairs_read counts and reads a list that keeps coming back VK_INCOMPLETE
 * (it grew between the count and the read; a display connected or reconfigured just then). One
 * more round normally reads it whole. A driver whose list grows on every round would otherwise
 * hold the present in this loop for ever; after the last round the partial list goes to the pick,
 * which takes no sRGB fallback and no refusal from it (sdl3vk_pick_surface_pair, -3), and
 * create_swapchain names it. */
enum { SURFACE_FORMAT_READS = 8 };

/* Reads every pair the surface offers: the count, then the entries, again while the read comes
 * back VK_INCOMPLETE (#4545), up to SURFACE_FORMAT_READS rounds. Returns 0 only when the lists
 * cannot be allocated (said on stderr); a failed query is left in sp->result, and a list still
 * incomplete after the last round in sp->complete (0). */
static int surface_pairs_read(SurfacePairs *sp) {
    for (int pass = 1;; pass++) {
        memset(sp, 0, sizeof *sp);
        uint32_t nf = 0;
        VkResult r = surface_formats_query(&nf, NULL);
        if (r == VK_SUCCESS && nf > 0 && nf <= (uint32_t)INT_MAX) {
            sp->pairs = (VkSurfaceFormatKHR *)calloc(nf, sizeof *sp->pairs);
            sp->formats = (int *)calloc(nf, sizeof *sp->formats);
            sp->color_spaces = (int *)calloc(nf, sizeof *sp->color_spaces);
            sp->features = (unsigned *)calloc(nf, sizeof *sp->features);
            if (!sp->pairs || !sp->formats || !sp->color_spaces || !sp->features) {
                fprintf(stderr, "sdl3vk: out of memory reading %u surface formats\n", nf);
                surface_pairs_free(sp);
                return 0;
            }
            uint32_t got = nf;
            r = surface_formats_query(&got, sp->pairs);
            if (r == VK_SUCCESS || r == VK_INCOMPLETE) sp->n = (int)(got < nf ? got : nf);
        }
        sp->result = r;
        sp->complete = r == VK_SUCCESS;
        sp->reads = pass;
        if (r != VK_INCOMPLETE || pass >= SURFACE_FORMAT_READS) break;
        surface_pairs_free(sp);
    }
    for (int i = 0; i < sp->n; i++) {
        sp->formats[i] = (int)sp->pairs[i].format;
        sp->color_spaces[i] = (int)sp->pairs[i].colorSpace;
        sp->features[i] = 0;
        if (!sdl3vk_swap_format_order(sp->formats[i], NULL, NULL) &&
            sp->pairs[i].colorSpace != VK_COLOR_SPACE_HDR10_ST2084_EXT) continue;
        VkFormatProperties fp;
        vkGetPhysicalDeviceFormatProperties(s_pdev, sp->pairs[i].format, &fp);
        unsigned f = (unsigned)fp.optimalTilingFeatures;
        /* A Vulkan 1.0 device reports no TRANSFER_SRC/DST bits: there they are implied by any
         * feature at all (VkFormatFeatureFlagBits). */
        if (s_pdev_api_version < VK_API_VERSION_1_1 && f)
            f |= VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
        sp->features[i] = f;
    }
    return 1;
}

/* The line sdl3vk_surface_format_line gives for this pick, allocated to its whole length; NULL
 * when none is due. */
static char *surface_pairs_line(const SurfacePairs *sp, int chosen, int recreated) {
    const int len = sdl3vk_surface_format_line(sp->formats, sp->color_spaces, sp->features, sp->n,
                                               sp->complete, chosen, recreated, NULL, 0);
    if (len <= 0) return NULL;
    char *line = (char *)malloc((size_t)len + 1u);
    if (!line) {
        fprintf(stderr, "sdl3vk: out of memory for the %d-character surface-format line\n", len);
        return NULL;
    }
    (void)sdl3vk_surface_format_line(sp->formats, sp->color_spaces, sp->features, sp->n,
                                     sp->complete, chosen, recreated, line, (size_t)len + 1u);
    return line;
}

/* Set when the window's surface offers no swapchain the whole presenter can draw into (#4545):
 * no usable pair in its whole format list, or no TRANSFER_DST image usage. Not cleared by
 * sdl3vk_shutdown, so it outlives a failed sdl3vk_init's unwind for gui_init to name the refusal
 * (sdl3vk_display_unsupported); cleared when sdl3vk_init starts. */
static int s_display_unsupported = 0;
/* Set, and kept the same way, when no swapchain is made because the surface's format list grew
 * on every one of SURFACE_FORMAT_READS reads and the part read holds no UNORM pair (-3): the
 * display is not known to be unusable, but no pair could be decided (sdl3vk_display_unsettled). */
static int s_display_unsettled = 0;

int sdl3vk_display_unsupported(void) {
    return s_display_unsupported;
}

int sdl3vk_display_unsettled(void) {
    return s_display_unsettled;
}

/* No swapchain is made: `line` and `detail` (without a newline) are printed with how that ends,
 * and the renderer is terminal. While sdl3vk_init makes the first swapchain, init fails and
 * unwinds; otherwise the running game is stopped (gui.c). `display` says why, and both reasons
 * outlive init's unwind for gui_init: SWAP_REFUSED_UNSUPPORTED, a surface the presenter cannot
 * draw into at all (s_display_unsupported); SWAP_REFUSED_UNSETTLED, a list that would not hold
 * still (s_display_unsettled). */
enum { SWAP_REFUSED_UNSUPPORTED = 1, SWAP_REFUSED_UNSETTLED = 2 };
static void swap_refused(const char *line, const char *detail, int display) {
    terminal_line("%s%s; %s\n", line, detail,
                  s_swapchain_in_init ? "the game window does not open"
                                      : "the renderer is terminal");
    if (display == SWAP_REFUSED_UNSUPPORTED) s_display_unsupported = 1;
    if (display == SWAP_REFUSED_UNSETTLED) s_display_unsettled = 1;
    s_renderer_terminal = 1;
}

/* ---- HDR10 output (#2298) ------------------------------------------------------------- */

#ifdef SR_VIDEOREC_SELFTEST
/* Selftest builds only: the surface has no HDR10 pair, so its list is a test one and the swapchain
 * is made with the surface's own B8G8R8A8_UNORM, whose images take the encoded texels' 32 bits; 2
 * has the driver refuse that swapchain. */
static int s_test_hdr_stand_in;
#endif

#if defined(_WIN32) || defined(SR_VIDEOREC_SELFTEST)
/* Whether the system has HDR on for the display the window is on. SDL sets the window's own property
 * when it makes the window and when that display's HDR changes, not when the window moves, and a
 * display's property when the display appears. So the window's is taken on the display it was set
 * for, and the display's own on any other. */
static int hdr_system_on(void) {
    const SDL_DisplayID display = SDL_GetDisplayForWindow(s_win);
    if (display && display != s_hdr_window_display)
        return SDL_GetBooleanProperty(SDL_GetDisplayProperties(display),
                                      SDL_PROP_DISPLAY_HDR_ENABLED_BOOLEAN, false);
    return SDL_GetBooleanProperty(SDL_GetWindowProperties(s_win),
                                  SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
}
#endif

/* Whether the system shows the window in HDR now. Windows drivers can list HDR10 for a display
 * whose HDR is off, where taking it would switch or mis-show the display; elsewhere a surface that
 * lists HDR10 is a compositor that shows it. */
static int hdr_display_on(void) {
#ifdef SR_VIDEOREC_SELFTEST
    if (s_test_hdr_stand_in) return 1;   /* the stand-in's display, whatever this PC's shows */
#endif
#ifdef _WIN32
    return hdr_system_on();
#else
    return 1;
#endif
}

/* The surface entry of an HDR10 swapchain of this extent, with the pass ready for it; -1 for an SDR
 * one, with the reason printed whenever it changes. No submission uses the pass here: the caller
 * has waited for the frames of the swapchain being replaced. */
static int hdr_pick(const SurfacePairs *sp, VkExtent2D ext) {
    if (!s_hdr_nits) return -1;
    const char *why = NULL;
    char error[96] = "";
    int at = -1;
    if (s_hdr_failed) return -1;
    if (!s_hdr_color_spaces) why = "the Vulkan driver has no VK_EXT_swapchain_colorspace";
    else if (!hdr_display_on()) why = "HDR is off for this display in the system's settings";
    else if ((at = sdl3vk_pick_hdr10_pair(sp->n, sp->formats, sp->color_spaces, sp->features)) < 0)
        why = "the display offers no HDR10 format";
    else if (!s_hdr && !(s_hdr = hdr_create(s_pdev, s_dev, s_qfam, error, sizeof error)))
        why = "the HDR pass could not be made";
    else if (!hdr_resize(s_hdr, ext.width, ext.height, s_pdev_api_version >= VK_API_VERSION_1_1
                         ? sp->pairs[at].format : VK_FORMAT_R32_UINT))
        why = "the HDR images could not be made";
    if (why && at >= 0) s_hdr_failed = 1;
    if (why && why != s_hdr_why)
        fprintf(stderr, "sdl3vk: HDR is unavailable: %s%s%s; the window shows SDR\n", why,
                error[0] ? ", " : "", error);
    s_hdr_why = why;
    return why ? -1 : at;
}

/* Tells the display what the pictures hold: BT.709 colours, no brighter than white. */
static void hdr_send_metadata(void) {
    if (!s_set_hdr_metadata) return;
    VkHdrMetadataEXT m = { .sType = VK_STRUCTURE_TYPE_HDR_METADATA_EXT };
    m.displayPrimaryRed = (VkXYColorEXT){ 0.640f, 0.330f };
    m.displayPrimaryGreen = (VkXYColorEXT){ 0.300f, 0.600f };
    m.displayPrimaryBlue = (VkXYColorEXT){ 0.150f, 0.060f };
    m.whitePoint = (VkXYColorEXT){ 0.3127f, 0.3290f };
    m.maxLuminance = m.maxContentLightLevel = m.maxFrameAverageLightLevel = (float)s_hdr_nits;
    s_set_hdr_metadata(s_dev, 1, &s_swap, &m);
}

/* Creates the swapchain, or replaces the current one: the old swapchain is retired into the new
 * one and destroyed once its images are no longer in use, and its present semaphores with it. */
static int create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    s_swap_no_pixels = 0;
    const VkResult capr = swap_surface_lost_fault(SWAP_LOST_CAPS)
                        ? VK_ERROR_SURFACE_LOST_KHR
                        : vkGetPhysicalDeviceSurfaceCapabilitiesKHR(s_pdev, s_surf, &caps);
    if (capr == VK_ERROR_SURFACE_LOST_KHR) {
        /* The window's surface went while the swapchain was being rebuilt (a rotation or fold
         * as Android destroys the window, #360): the old swapchain stays until the next
         * present replaces the surface, and the renderer goes on. A surface just made to
         * replace a lost one is judged by surface_ready. */
        fprintf(stderr, "sdl3vk: the surface was lost while its swapchain was made\n");
        s_surface_lost = 1;
        return 0;
    }
    if (capr != VK_SUCCESS) {
        fprintf(stderr, "sdl3vk: vkGetPhysicalDeviceSurfaceCapabilitiesKHR failed: %d\n", (int)capr);
        return 0;
    }

    /* The picture is drawn upright and letterboxed in the swapchain image, never pre-rotated, so
     * the swapchain asks for the identity transform and the window's own orientation and the
     * compositor rotates it to the display. Creating it with the surface's current transform (as
     * a rotated Android window reports) left the image unrotated on a rotated display: the
     * picture lay on its side and filled the whole screen. */
    VkExtent2D ext = caps.currentExtent;
    const int cur_xform = (int)caps.currentTransform;
    int win_w = 0, win_h = 0;
    if (s_win) (void)SDL_GetWindowSizeInPixels(s_win, &win_w, &win_h);
    unsigned xw = 0, xh = 0;
    const int pre_xform = sdl3vk_swap_extent((int)caps.supportedTransforms, cur_xform,
                                             ext.width, ext.height, (unsigned)win_w,
                                             (unsigned)win_h, caps.minImageExtent.width,
                                             caps.minImageExtent.height,
                                             caps.maxImageExtent.width,
                                             caps.maxImageExtent.height, &xw, &xh);
    ext.width = xw;
    ext.height = xh;
    s_swap_rotated_by_compositor = pre_xform != cur_xform;
    if (s_swap_extent_zero_fault) { s_swap_extent_zero_fault = 0; ext.width = ext.height = 0; }
    s_swap_no_pixels = ext.width == 0 || ext.height == 0;
    /* Minimized: the old swapchain is kept, so nothing waits for its frames or the queue. A
     * present to a minimized window comes back here every frame. */
    if (ext.width == 0 || ext.height == 0) { s_present_unseen = 1; return 0; }
    if (s_swap && !wait_swapchain_unused()) return 0;

    /* The images are drawn by transfers (the frame blit, the clear, the HUD and pause-overlay
     * copies) and by the UI pass, so the surface must allow TRANSFER_DST as well as the
     * COLOR_ATTACHMENT Vulkan guarantees (VUID-VkSwapchainCreateInfoKHR-imageUsage-01427).
     * Without it no swapchain is asked for, and the surface is one the presenter cannot use. */
    VkImageUsageFlags usage = caps.supportedUsageFlags;
#ifdef SR_VIDEOREC_SELFTEST
    if (s_test_surface_usage_mask) usage &= s_test_surface_usage_mask;
#endif
    if ((usage & SDL3VK_SWAP_IMAGE_USAGE) != SDL3VK_SWAP_IMAGE_USAGE) {
        char why[384];
        (void)snprintf(why, sizeof why,
                       "sdl3vk: no swapchain: the surface allows the image usages 0x%x, without "
                       "0x%x of the 0x%x the presenter draws with (TRANSFER_DST 0x2 for the game "
                       "picture and the pause-menu and HUD copies, COLOR_ATTACHMENT 0x10 for the "
                       "in-game UI)", (unsigned)usage,
                       (unsigned)(SDL3VK_SWAP_IMAGE_USAGE & ~(unsigned)usage),
                       SDL3VK_SWAP_IMAGE_USAGE);
        swap_refused(why, "", SWAP_REFUSED_UNSUPPORTED);
        return 0;
    }

    /* The pair is a format the whole presenter draws into (sdl3vk_swap_format_order: the frame
     * blit, the HUD and pause-overlay copies, the UI pass) in the sRGB non-linear colour space,
     * with the features those need: B8G8R8A8_UNORM (the framebuffer byte order), R8G8B8A8_UNORM,
     * then the _SRGB ones, which encode the frame a second time. Every pair the surface offers is
     * read (#4545): a read that comes back VK_INCOMPLETE (the list grew between the count and the
     * read) is made again, and only a whole list decides an _SRGB pick or that nothing is usable;
     * a list still incomplete after SURFACE_FORMAT_READS rounds gives only a UNORM pick, or none
     * (-3, terminal, named). VK_INCOMPLETE is not routed through VK_TRY (issue #884). The pick
     * itself is sdl3vk_pick_surface_pair. With no usable pair no swapchain is made and the
     * renderer is terminal, with a line naming every pair offered: running without the pause
     * menu and the HUD is not an option. An _SRGB pick is named at every creation. */
    SurfacePairs sp;
    if (!surface_pairs_read(&sp)) return 0;
    const int hdr = hdr_pick(&sp, ext);
    int pi = hdr >= 0 ? hdr : sdl3vk_pick_surface_pair((int)sp.result, sp.n, sp.formats,
                                                       sp.color_spaces, sp.features);
#ifdef SR_VIDEOREC_SELFTEST
    s_test_surface_pick.index = pi;
    s_test_surface_pick.format = pi >= 0 ? sp.formats[pi] : 0;
    s_test_surface_pick.color_space = pi >= 0 ? sp.color_spaces[pi] : 0;
    s_test_surface_pick.complete = sp.complete;
    s_test_surface_pick.made = 0;
#endif
    if (pi == -1) {
        fprintf(stderr, "sdl3vk: vkGetPhysicalDeviceSurfaceFormatsKHR gave no usable formats: "
                        "VkResult %d, %d format(s)\n", (int)sp.result, sp.n);
        surface_pairs_free(&sp);
        return 0;
    }
    char *format_line = hdr >= 0 ? NULL : surface_pairs_line(&sp, pi, s_swap != VK_NULL_HANDLE);
    if (pi == -3) {
        /* The list grew on every one of SURFACE_FORMAT_READS rounds, and the part read holds no
         * UNORM pair: an _SRGB pick or a refusal from it could pass over a pair in the rest. */
        char reads[96];
        (void)snprintf(reads, sizeof reads, "; the list was still incomplete after %d reads",
                       sp.reads);
        swap_refused(format_line ? format_line
                                 : "sdl3vk: no swapchain: the surface's format list kept growing "
                                   "while it was read, and the part read holds no usable "
                                   "B8G8R8A8_UNORM or R8G8B8A8_UNORM pair", reads,
                     SWAP_REFUSED_UNSETTLED);
        free(format_line);
        surface_pairs_free(&sp);
        return 0;
    }
    if (pi < 0) {
        swap_refused(format_line ? format_line
                                 : "sdl3vk: no swapchain: the surface offers no format the "
                                   "presenter can draw into", "", SWAP_REFUSED_UNSUPPORTED);
        free(format_line);
        surface_pairs_free(&sp);
        return 0;
    }
    VkSurfaceFormatKHR pick = sp.pairs[pi];
    s_hdr_red_high = pick.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    surface_pairs_free(&sp);
#ifdef SR_VIDEOREC_SELFTEST
    if (hdr >= 0 && s_test_hdr_stand_in)
        pick = (VkSurfaceFormatKHR){ VK_FORMAT_B8G8R8A8_UNORM, VK_COLOR_SPACE_SRGB_NONLINEAR_KHR };
    if (s_test_surface_pairs && !test_surface_offers(pick)) {
        fprintf(stderr, "sdl3vk: selftest: the pick (format %d, colour space %d) is not offered "
                        "by this surface; no swapchain is made with it\n", (int)pick.format,
                (int)pick.colorSpace);
        free(format_line);
        return 0;
    }
#endif
    s_hdr_on = hdr >= 0;
    s_swap_fmt = s_hdr_on ? HDR_PICTURE_FORMAT : pick.format;
    s_swap_color_space = pick.colorSpace;
    s_swap_ext = s_swap_old_size_looks ? s_swap_old_size : ext;

    uint32_t n = caps.minImageCount + 1;
    if (caps.maxImageCount && n > caps.maxImageCount) n = caps.maxImageCount;

    VkSwapchainKHR old = s_swap;
    VkSwapchainCreateInfoKHR sci = { .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    sci.surface          = s_surf;
    sci.minImageCount    = n;
    sci.imageFormat      = pick.format;
    sci.imageColorSpace  = pick.colorSpace;
    sci.imageExtent      = ext;
    sci.imageArrayLayers = 1;
    sci.imageUsage       = (VkImageUsageFlags)SDL3VK_SWAP_IMAGE_USAGE;   /* checked above */
#ifdef SR_WINDOW_SELFTEST
    s_window_readable = (usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;
    if (s_window_readable) sci.imageUsage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
#endif
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform     = (VkSurfaceTransformFlagBitsKHR)pre_xform;
    sci.compositeAlpha   = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    /* Game speed is paced by the scheduler's vblank clock (sched.c vblank_pace), not by
     * presentation. MAILBOX (no tearing, never blocks) avoids beating against the monitor
     * refresh; FIFO is the mandated fallback. */
    sci.presentMode      = VK_PRESENT_MODE_FIFO_KHR;
    /* Printed once the swapchain exists: which mode, and why (sdl3vk_present_mode_line), for
     * the first swapchain and whenever a recreation changes it (sdl3vk_present_mode_log_due). */
    static int s_present_logged_mode = -1, s_present_logged_vsync = -1;
    char present_line[256];
    int vsync_on;
    {
        VkPresentModeKHR pm[8]; uint32_t npm = 8;
        int avail[8]; int navail = 0;
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(s_pdev, s_surf, &npm, pm) >= VK_SUCCESS) {
            for (uint32_t i = 0; i < npm && i < 8; i++) avail[navail++] = (int)pm[i];
        }
        const char *vs = getenv("SR_VSYNC");
        vsync_on = !vs || !vs[0] || atoi(vs) != 0;
        sci.presentMode = (VkPresentModeKHR)sdl3vk_pick_present_mode(vsync_on, avail, navail);
        (void)sdl3vk_present_mode_line(vsync_on, avail, navail, (int)sci.presentMode,
                                       old != VK_NULL_HANDLE, present_line, sizeof(present_line));
    }
    sci.clipped          = VK_TRUE;
    sci.oldSwapchain     = old;
    VkSwapchainKHR made = VK_NULL_HANDLE;
#ifdef SR_VIDEOREC_SELFTEST
    s_test_swap_creates++;
#endif
    VkResult cr = swap_surface_lost_fault(SWAP_LOST_CREATE)
                ? VK_ERROR_SURFACE_LOST_KHR
                : vkCreateSwapchainKHR(s_dev, &sci, NULL, &made);
#ifdef SR_VIDEOREC_SELFTEST
    if (s_hdr_on && s_test_hdr_stand_in == 2 && cr == VK_SUCCESS) {
        vkDestroySwapchainKHR(s_dev, made, NULL);
        cr = VK_ERROR_INITIALIZATION_FAILED;
    }
#endif
    if (cr != VK_SUCCESS) {
        /* The old swapchain is retired even when the new one is not created (vkCreateSwapchainKHR,
         * oldSwapchain), so it can present nothing more; its images are unused (waited above).
         * It is destroyed and the renderer is terminal (#1377), except when the surface itself
         * was lost: then the next present replaces it and the renderer goes on (#360). */
        const int surface_lost = cr == VK_ERROR_SURFACE_LOST_KHR;
        /* A refused HDR10 pair is not the end; a lost device refuses nothing. */
        const int sdr_instead = s_hdr_on && !surface_lost && cr != VK_ERROR_DEVICE_LOST;
        if (surface_lost)
            fprintf(stderr, "sdl3vk: vkCreateSwapchainKHR found the surface lost\n");
        else if (cr == VK_ERROR_DEVICE_LOST)
            sdl3vk_device_lost_at("vkCreateSwapchainKHR");
        else if (sdr_instead)
            fprintf(stderr, "sdl3vk: HDR is unavailable: the HDR10 swapchain was refused (%d); the "
                            "window shows SDR\n", (int)cr);
        else
            terminal_line("sdl3vk: vkCreateSwapchainKHR failed: %d; the renderer is terminal\n",
                          (int)cr);
        free(format_line);
        if (old) vkDestroySwapchainKHR(s_dev, old, NULL);
        destroy_present_semaphores();
        s_swap = VK_NULL_HANDLE;
        s_swap_n = 0;
        memset(s_swap_img_fence, 0, sizeof(s_swap_img_fence));
        if (sdr_instead) {
            s_hdr_failed = 1;
            s_hdr_on = 0;
            return create_swapchain();
        }
        if (surface_lost) s_surface_lost = 1;
        else s_renderer_terminal = 1;
        return 0;
    }
    s_swap = made;
    s_shown_fifo = sci.presentMode == VK_PRESENT_MODE_FIFO_KHR;
    s_screen_stale = 1;
    latency_new_swapchain(sci.presentMode);
    if (s_hdr_on) {
        hdr_send_metadata();
        fprintf(stderr, "sdl3vk: swapchain %s for HDR10 with white at %d cd/m2\n",
                old ? "recreated" : "created", s_hdr_nits);
    }
#if defined(__ANDROID__)
    /* What the surface reported and what the swapchain was made with: the facts a rotated
     * display turns on. Desktop output stays as it was unless the surface is turned. */
    fprintf(stderr, "sdl3vk: swapchain %ux%u (surface %ux%u, transform %d, created with %d)%s\n",
            (unsigned)ext.width, (unsigned)ext.height, (unsigned)caps.currentExtent.width,
            (unsigned)caps.currentExtent.height, cur_xform, pre_xform,
            old ? ", replacing the previous one" : "");
#else
    if (cur_xform != 1 || pre_xform != cur_xform)
        fprintf(stderr, "sdl3vk: swapchain %ux%u (surface %ux%u, transform %d, created with %d)%s\n",
                (unsigned)ext.width, (unsigned)ext.height, (unsigned)caps.currentExtent.width,
                (unsigned)caps.currentExtent.height, cur_xform, pre_xform,
                old ? ", replacing the previous one" : "");
#endif
    if (sdl3vk_present_mode_log_due(&s_present_logged_mode, &s_present_logged_vsync,
                                    (int)sci.presentMode, vsync_on))
        fprintf(stderr, "%s\n", present_line);
    if (format_line) fprintf(stderr, "%s\n", format_line);
    free(format_line);
#ifdef SR_VIDEOREC_SELFTEST
    s_test_surface_pick.made = 1;
#endif
    if (old) vkDestroySwapchainKHR(s_dev, old, NULL);
    /* Every present that waited on these was to the old swapchain, and the queue was idle
     * before it was replaced (wait_swapchain_unused). */
    destroy_present_semaphores();

    uint32_t n_img = (uint32_t)(sizeof(s_swap_img) / sizeof(s_swap_img[0]));
    VkResult ir = vkGetSwapchainImagesKHR(s_dev, s_swap, &n_img, s_swap_img);
    if (ir != VK_SUCCESS) {
        /* The new swapchain exists and the old one is gone, but its images are unknown. */
        terminal_line("sdl3vk: vkGetSwapchainImagesKHR failed: %d; the renderer is terminal\n",
                      (int)ir);
        s_swap_n = 0;
        memset(s_swap_img_fence, 0, sizeof(s_swap_img_fence));
        s_renderer_terminal = 1;
        return 0;
    }
    VkSemaphoreCreateInfo semi = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    for (uint32_t i = 0; i < n_img; i++) {
        VkResult sr = s_swapchain_in_init && init_step_fails()
                    ? VK_ERROR_INITIALIZATION_FAILED
                    : vkCreateSemaphore(s_dev, &semi, NULL, &s_swap_sem_done[i]);
        if (sr != VK_SUCCESS) {
            /* Those already made are destroyed with the swapchain, by the next creation or
             * by shutdown. */
            terminal_line("sdl3vk: vkCreateSemaphore for swapchain image %u failed: %d; "
                          "the renderer is terminal\n", (unsigned)i, (int)sr);
            s_swap_sem_done[i] = VK_NULL_HANDLE;
            s_swap_n = 0;
            memset(s_swap_img_fence, 0, sizeof(s_swap_img_fence));
            s_renderer_terminal = 1;
            return 0;
        }
    }
    s_swap_n = n_img;
    memset(s_swap_img_fence,0,sizeof(s_swap_img_fence));
    s_swapchain_gen++;
    return 1;
}

/* ---- window surface (#360) -----------------------------------------------------------
 * Android destroys the window's surface when the app goes to the background and makes a new one
 * when it comes back. In SDL 3.4.20 SDLSurface.surfaceDestroyed queues the pause and releases
 * the ANativeWindow SDL holds, clearing SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER;
 * surfaceCreated fetches the new one before the resume, whose handling sends
 * SDL_EVENT_DID_ENTER_FOREGROUND. No surface can be made while there is no native
 * window. A VkSurfaceKHR made on the old window can present nothing more, so it is replaced, not
 * treated as a lost renderer; the device and everything made on it stay. */

/* How a VkSurfaceKHR is made from a window the presenter holds itself (#5435). SDL releases its
 * ANativeWindow on the Java UI thread under a mutex of its own, which SDL_Vulkan_CreateSurface does
 * not take, so SDL could release the window between its read and Vulkan's reference. On Android the
 * window comes from the activity's Surface with a reference of ours instead. Everywhere else, NULL:
 * SDL makes the surface. The surface selftest stands in its own windows. */
typedef struct SurfaceWindowCalls {
    void *(*sdl_window)(void);          /* the window SDL holds now: only compared, never used */
    void *(*take)(void);                /* the activity's window with a reference of ours, or NULL */
    void (*give_back)(void *window);    /* that reference */
    VkResult (*create)(void *window, VkSurfaceKHR *out);
} SurfaceWindowCalls;

#ifdef SDL_PLATFORM_ANDROID
static void *android_sdl_window(void) {
    return SDL_GetPointerProperty(SDL_GetWindowProperties(s_win),
                                  SDL_PROP_WINDOW_ANDROID_WINDOW_POINTER, NULL);
}

/* SDLActivity.getNativeSurface(), where SDL gets its window too. SDL_GetAndroidJNIEnv attaches the
 * thread; ANativeWindow_fromSurface takes the reference, or gives NULL for a released Surface. */
static void android_take_window_on_this_stack(void *out) {
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env) return;
    if ((*env)->PushLocalFrame(env, 4) != 0) {
        (*env)->ExceptionClear(env);
        return;
    }
    jobject activity = (jobject)SDL_GetAndroidActivity();
    jclass cls = activity ? (*env)->GetObjectClass(env, activity) : NULL;
    jmethodID get = cls ? (*env)->GetStaticMethodID(env, cls, "getNativeSurface",
                                                    "()Landroid/view/Surface;") : NULL;
    jobject surface = get ? (*env)->CallStaticObjectMethod(env, cls, get) : NULL;
    if (!(*env)->ExceptionCheck(env) && surface)
        *(ANativeWindow **)out = ANativeWindow_fromSurface(env, surface);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    (*env)->PopLocalFrame(env, NULL);
}

/* A present can run on a guest coroutine's stack, where Java cannot be called (sr_coro.h). */
static void *android_take_window(void) {
    ANativeWindow *window = NULL;
    sr_coro_call_on_thread_stack(android_take_window_on_this_stack, &window);
    return window;
}

static void android_give_window_back(void *window) { ANativeWindow_release((ANativeWindow *)window); }

static VkResult android_create_surface(void *window, VkSurfaceKHR *out) {
    const VkAndroidSurfaceCreateInfoKHR ci = {
        .sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,
        .window = (ANativeWindow *)window,
    };
    return vkCreateAndroidSurfaceKHR(s_inst, &ci, NULL, out);
}

static const SurfaceWindowCalls s_android_window_calls = {
    android_sdl_window, android_take_window, android_give_window_back, android_create_surface,
};
static const SurfaceWindowCalls *s_window_calls = &s_android_window_calls;
#else
static const SurfaceWindowCalls *s_window_calls = NULL;
#endif

/* The window s_surf was made from, with our reference to it; NULL where SDL makes the surface. The
 * reference is taken before the surface is made and given back once it is destroyed
 * (destroy_window_surface), so while the surface lives no other window can have this address. */
static void *s_surf_window = NULL;
/* The last surface could not be made because the platform changed its window meanwhile. */
static int s_window_missed = 0;

static void *surface_native_window(void) { return s_window_calls ? s_window_calls->sdl_window() : NULL; }

/* Makes a VkSurfaceKHR from the window and, where the window is ours, records it (#5089). Only the
 * window SDL holds is taken: another one is on its way out, or not SDL's yet. On a failure *out is
 * VK_NULL_HANDLE, no reference is kept and SDL_GetError() says why; s_window_missed then says
 * that the platform changed the window under the call, so a later one can work. */
static bool create_window_surface(VkSurfaceKHR *out) {
    if (s_surface_create_fault) {
        s_surface_create_fault = 0;
        s_surf_window = NULL;
        if (s_start_surface_fn) s_start_surface_fn(0);
        return SDL_SetError("surface creation failed (selftest fault)");
    }
    void *const before = surface_native_window();
    s_window_missed = 0;
    if (!s_window_calls) return SDL_Vulkan_CreateSurface(s_win, s_inst, NULL, out);
    void *const window = before ? s_window_calls->take() : NULL;
    if (window && window == before) {
        const VkResult r = s_window_calls->create(window, out);
        if (r == VK_SUCCESS) {
            s_surf_window = window;
            return true;
        }
        (void)SDL_SetError("vkCreateAndroidSurfaceKHR failed: %d", (int)r);
    } else {
        (void)SDL_SetError(window ? "the activity's window is not the one SDL holds"
                                  : "the activity has no window to make a surface from");
    }
    *out = VK_NULL_HANDLE;
    s_window_missed = surface_native_window() != before;
    if (window) s_window_calls->give_back(window);
    return false;
}

/* The surface goes first, then our reference to its window. */
static void destroy_window_surface(void) {
    if (s_surf) vkDestroySurfaceKHR(s_inst, s_surf, NULL);
    s_surf = VK_NULL_HANDLE;
    if (s_surf_window) s_window_calls->give_back(s_surf_window);
    s_surf_window = NULL;
}

/* 1 when SDL holds another window than the one the surface was made from: the platform replaced
 * the window, so the loss of this surface says nothing about the next one. */
static int window_surface_superseded(void) {
    if (!s_surf_window) return 0;
    void *const now = surface_native_window();
    return now && now != s_surf_window;
}

/* The window the Android frame-rate request goes to (#4815): the one the live surface was made
 * from, which that surface keeps alive, never the window SDL holds now, which SDL can release
 * between the read and the call (#5089). NULL while no surface holds a known window. */
static void *frame_rate_window(void) { return s_surf != VK_NULL_HANDLE ? s_surf_window : NULL; }

/* 1 while the platform has no window surface to make a VkSurfaceKHR from. */
static int window_surface_absent(void) {
    if (s_app_background || s_no_window_surface_fault) return 1;
    return s_window_calls && surface_native_window() == NULL;
}

/* window_surface_absent() for the replacement paths, also 1 once after a creation the platform
 * changed the window under, when a new one may be there already: the platform taking the window
 * away also lets the next surface be replaced (s_surface_proven), as a new window brings a new
 * surface. */
static int window_surface_gone(void) {
    const int missed = s_window_missed;
    s_window_missed = 0;
    if (!missed && !window_surface_absent()) return 0;
    s_surface_proven = 1;
    return 1;
}

/* Replaces the lost surface: the swapchain made on it and the surface go once nothing uses
 * them (a lost surface's swapchain cannot be the new one's oldSwapchain), and a new surface is
 * made for the same window and checked against the present queue family. Returns 1 when it was
 * replaced; 0 when the platform has no window surface now (s_surface_lost stays set and a later
 * present tries again); -1 when the renderer turned terminal: the wait for the old swapchain
 * failed, the lost surface was itself a replacement no frame was shown on (s_surface_proven), or
 * with the window in the foreground the new surface cannot be made or presented to. */
static int replace_surface(void) {
    if (window_surface_gone()) return 0;
    if (!s_surface_proven && !window_surface_superseded()) {
        terminal_line("sdl3vk: the window's new surface was lost before any frame was shown on "
                      "it; the renderer is terminal\n");
        s_renderer_terminal = 1;
        return -1;
    }
    if (!wait_swapchain_unused()) return -1;
    destroy_swapchain();
    destroy_present_semaphores();
    s_swap_n = 0;
    memset(s_swap_img_fence, 0, sizeof(s_swap_img_fence));
    destroy_window_surface();
    VkSurfaceKHR made = VK_NULL_HANDLE;
    if (!create_window_surface(&made)) {
        if (window_surface_gone()) return 0;   /* gone again before it could be made */
        terminal_line("sdl3vk: the window's surface was lost and a new one could not be made: %s; "
                      "the renderer is terminal\n", SDL_GetError());
        s_renderer_terminal = 1;
        return -1;
    }
    s_surf = made;
    VkBool32 can_present = VK_FALSE;
    VkResult sr = vkGetPhysicalDeviceSurfaceSupportKHR(s_pdev, s_qfam, s_surf, &can_present);
    if (s_surface_support_fault) {
        s_surface_support_fault = 0;
        can_present = VK_FALSE;
    }
    if (sr != VK_SUCCESS || !can_present) {
        /* The next replacement destroys this one. */
        if (window_surface_gone() || window_surface_superseded()) return 0;
        terminal_line("sdl3vk: the window's new surface cannot be presented to from queue family "
                      "%u (VkResult %d); the renderer is terminal\n", (unsigned)s_qfam, (int)sr);
        s_renderer_terminal = 1;
        return -1;
    }
    s_surface_lost = 0;
    s_surface_proven = 0;
    s_surface_gen++;
    fprintf(stderr, "sdl3vk: the window's surface was lost; a new surface replaced it\n");
    return 1;
}

/* Before a present acquires: 1 when there is a swapchain to present to; 0 when the frame cannot
 * be shown now and nothing failed (the app is in the background, the platform has no window
 * surface, or the window has no pixels); -1 when the renderer is terminal. A swapchain that
 * cannot be made on a new surface of a window in the foreground with pixels is terminal, and so
 * is a new surface lost as its swapchain is made while the platform still has a window, so a
 * renderer never goes on presenting nothing, or replacing surfaces, without a line saying so. */
static int surface_ready(void) {
    if (s_app_background) return 0;
    if (s_surface_lost) {
        const int replaced = replace_surface();
        if (replaced <= 0) return replaced;
    }
    if (s_swap) return 1;
    if (create_swapchain()) return 1;
    if (s_renderer_terminal) return -1;
    /* Only a surface made by replace_surface reaches here without a swapchain. When it was lost
     * at once too, that is the platform taking the window away (Android clears SDL's window
     * pointer before it abandons the surface): the next present replaces it once there is a
     * window again. A window still there means every new surface would be lost the same way, so
     * that is terminal instead of a new surface on every present. */
    if (s_surface_lost) {
        if (window_surface_gone() || window_surface_superseded()) return 0;
    } else {
        int w = 0, h = 0;
        if (window_surface_gone() || sdl3vk_window_minimized() ||
            !SDL_GetWindowSizeInPixels(s_win, &w, &h) || w <= 0 || h <= 0)
            return 0;
    }
    terminal_line("sdl3vk: no swapchain could be made on the window's new surface; the renderer "
                  "is terminal\n");
    s_renderer_terminal = 1;
    return -1;
}

/* Guard the plain-int present-mode contract the picker documents against the
 * Vulkan enum actually compiled against (IMMEDIATE=0, MAILBOX=1, FIFO=2). */
typedef char sdl3vk_present_mode_immediate_is_0[(int)VK_PRESENT_MODE_IMMEDIATE_KHR == 0 ? 1 : -1];
typedef char sdl3vk_present_mode_mailbox_is_1[(int)VK_PRESENT_MODE_MAILBOX_KHR == 1 ? 1 : -1];
typedef char sdl3vk_present_mode_fifo_is_2[(int)VK_PRESENT_MODE_FIFO_KHR == 2 ? 1 : -1];

static const char *sdl3vk_present_mode_name(int mode) {
    switch (mode) {
        case 0: return "IMMEDIATE";
        case 1: return "MAILBOX";
        case 2: return "FIFO";
        case 3: return "FIFO_RELAXED";
        case 1000111000: return "SHARED_DEMAND_REFRESH";
        case 1000111001: return "SHARED_CONTINUOUS_REFRESH";
        case 1000361000: return "FIFO_LATEST_READY";
        default: return NULL;
    }
}

int sdl3vk_present_mode_line(int vsync, const int *available, int count, int chosen,
                             int recreated, char *out, size_t cap) {
    if (!out || cap == 0) return 0;
    const char *why;
    if (chosen == 2 && vsync)
        why = "VSync on";
    else if (chosen == 1)
        why = "VSync off; the surface offers MAILBOX, which does not tear";
    else if (chosen == 0)
        why = "VSync off; the surface offers no MAILBOX, and IMMEDIATE can tear";
    else if (chosen == 2)
        why = "VSync off, but the surface offers neither MAILBOX nor IMMEDIATE, so FIFO keeps VSync";
    else
        why = "not a mode the picker chooses";
    const char *name = sdl3vk_present_mode_name(chosen);
    char unknown[24];
    if (!name) {
        snprintf(unknown, sizeof(unknown), "mode %d", chosen);
        name = unknown;
    }
    size_t at = 0;
    int n = snprintf(out, cap, "sdl3vk: swapchain %s: present mode %s (%s); surface offers",
                     recreated ? "recreated" : "created", name, why);
    if (n < 0) { out[0] = '\0'; return 0; }
    at = (size_t)n < cap ? (size_t)n : cap - 1;
    if (count <= 0 || !available) {
        n = snprintf(out + at, cap - at, " none");
        if (n > 0) at += (size_t)n < cap - at ? (size_t)n : cap - at - 1;
    }
    for (int i = 0; available && i < count && at + 1 < cap; i++) {
        const char *m = sdl3vk_present_mode_name(available[i]);
        n = m ? snprintf(out + at, cap - at, " %s", m)
              : snprintf(out + at, cap - at, " mode%d", available[i]);
        if (n < 0) break;
        at += (size_t)n < cap - at ? (size_t)n : cap - at - 1;
    }
    return (int)at;
}

int sdl3vk_present_mode_log_due(int *last_mode, int *last_vsync, int mode, int vsync) {
    if (!last_mode || !last_vsync) return 1;
    vsync = vsync != 0;
    if (*last_mode == mode && *last_vsync == vsync) return 0;
    *last_mode = mode;
    *last_vsync = vsync;
    return 1;
}

int sdl3vk_pick_present_mode(int vsync, const int *available, int count) {
    const int immediate = 0;
    const int mailbox = 1;
    const int fifo = 2;
    if (vsync) return fifo;
    for (int i = 0; i < count; i++)
        if (available[i] == mailbox) return mailbox;
    for (int i = 0; i < count; i++)
        if (available[i] == immediate) return immediate;
    return fifo;
}

/* Guard the Vulkan surface transform bits sdl3vk_pick_swap_transform compares against. */
typedef char sdl3vk_xform_identity_is_1[(int)VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR == 1 ? 1 : -1];
typedef char sdl3vk_xform_rot90_is_2[(int)VK_SURFACE_TRANSFORM_ROTATE_90_BIT_KHR == 2 ? 1 : -1];
typedef char sdl3vk_xform_rot270_is_8[(int)VK_SURFACE_TRANSFORM_ROTATE_270_BIT_KHR == 8 ? 1 : -1];
typedef char sdl3vk_xform_mrot90_is_32[(int)VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_90_BIT_KHR == 32 ? 1 : -1];
typedef char sdl3vk_xform_mrot270_is_128[(int)VK_SURFACE_TRANSFORM_HORIZONTAL_MIRROR_ROTATE_270_BIT_KHR == 128 ? 1 : -1];

int sdl3vk_pick_swap_transform(int supported, int current, unsigned cur_w, unsigned cur_h,
                               unsigned win_w, unsigned win_h, unsigned *out_w, unsigned *out_h) {
    const int identity = 1;
    const int turned = 2 | 8 | 32 | 128;   /* the 90 and 270 degree transforms, mirrored or not */
    unsigned w = cur_w, h = cur_h;
    int pre = current;
    if (supported & identity) {
        pre = identity;
        /* A turned surface may report its extent in the display's native orientation: the window's
         * own orientation is the one the picture is drawn in. */
        if ((current & turned) && cur_w != cur_h &&
            (win_w == 0u || win_h == 0u || (cur_w > cur_h) != (win_w > win_h))) {
            w = cur_h;
            h = cur_w;
        }
    }
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return pre;
}

int sdl3vk_swap_extent(int supported, int current, unsigned cur_w, unsigned cur_h,
                       unsigned win_w, unsigned win_h, unsigned min_w, unsigned min_h,
                       unsigned max_w, unsigned max_h, unsigned *out_w, unsigned *out_h) {
    unsigned w = cur_w, h = cur_h;
    const int pre = sdl3vk_pick_swap_transform(supported, current, cur_w, cur_h, win_w, win_h,
                                               &w, &h);
    if (cur_w == UINT32_MAX) {   /* the surface lets the swapchain choose: the window's pixel size */
        w = win_w;
        h = win_h;
    }
    if (w < min_w) w = min_w;
    if (w > max_w) w = max_w;
    if (h < min_h) h = min_h;
    if (h > max_h) h = max_h;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    return pre;
}

int sdl3vk_suboptimal_needs_rebuild(int rotated_by_compositor, unsigned want_w, unsigned want_h,
                                    unsigned have_w, unsigned have_h) {
    if (!rotated_by_compositor) return 1;
    return want_w != have_w || want_h != have_h;
}

int sdl3vk_resize_rebuild_due(int pending, int have_swapchain, int in_background,
                              int surface_lost) {
    return pending && have_swapchain && !in_background && !surface_lost;
}

int sdl3vk_surface_has_window_size(int supported, int current, unsigned cur_w, unsigned cur_h,
                                   unsigned win_w, unsigned win_h, unsigned min_w, unsigned min_h,
                                   unsigned max_w, unsigned max_h) {
    const int turned = 2 | 8 | 32 | 128;   /* as in sdl3vk_pick_swap_transform */
    unsigned w = 0, h = 0, ww = 0, wh = 0;
    const int pre = sdl3vk_swap_extent(supported, current, cur_w, cur_h, win_w, win_h, min_w, min_h,
                                       max_w, max_h, &w, &h);
    /* The window's size, clamped as an extent is: what a surface without a size of its own gets. */
    (void)sdl3vk_swap_extent(supported, current, UINT32_MAX, UINT32_MAX, win_w, win_h, min_w, min_h,
                             max_w, max_h, &ww, &wh);
    if (w == ww && h == wh) return 1;
    if (!(pre & turned)) return 0;
    /* Made with the surface's own turn, the extent can be in the display's orientation. */
    (void)sdl3vk_swap_extent(supported, current, UINT32_MAX, UINT32_MAX, win_h, win_w, min_w, min_h,
                             max_w, max_h, &ww, &wh);
    return w == ww && h == wh;
}

int sdl3vk_resize_look(int changed, int has_window_size, uint64_t since_event_ns) {
    int todo = changed ? SDL3VK_RESIZE_REBUILD : 0;
    if ((changed || !has_window_size) && since_event_ns < SDL3VK_RESIZE_LOOK_NS)
        todo |= SDL3VK_RESIZE_LOOK_AGAIN;
    return todo;
}

/* Guard the Vulkan values the surface-format pick compares against (passed as plain ints, see
 * sdl3vk.h): VK_SUCCESS, VK_INCOMPLETE, the formats and colour spaces named below, and the
 * feature bits of SDL3VK_SWAP_FORMAT_FEATURES. */
typedef char sdl3vk_surface_success_is_0[(int)VK_SUCCESS == 0 ? 1 : -1];
typedef char sdl3vk_surface_incomplete_is_5[(int)VK_INCOMPLETE == 5 ? 1 : -1];
typedef char sdl3vk_swap_color_space_is_srgb_nonlinear[
    (int)VK_COLOR_SPACE_SRGB_NONLINEAR_KHR == SDL3VK_SWAP_COLOR_SPACE ? 1 : -1];
typedef char sdl3vk_swap_format_features_bits[
    (unsigned)(VK_FORMAT_FEATURE_BLIT_DST_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
               VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ==
    SDL3VK_SWAP_FORMAT_FEATURES ? 1 : -1];
typedef char sdl3vk_swap_image_usage_bits[
    (unsigned)(VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) ==
    SDL3VK_SWAP_IMAGE_USAGE ? 1 : -1];
#define SDL3VK_FORMAT_GUARD(name, value) \
    typedef char sdl3vk_surface_##name##_is_##value[(int)VK_FORMAT_##name == value ? 1 : -1]
SDL3VK_FORMAT_GUARD(R4G4B4A4_UNORM_PACK16, 2);
SDL3VK_FORMAT_GUARD(B4G4R4A4_UNORM_PACK16, 3);
SDL3VK_FORMAT_GUARD(R5G6B5_UNORM_PACK16, 4);
SDL3VK_FORMAT_GUARD(B5G6R5_UNORM_PACK16, 5);
SDL3VK_FORMAT_GUARD(R5G5B5A1_UNORM_PACK16, 6);
SDL3VK_FORMAT_GUARD(B5G5R5A1_UNORM_PACK16, 7);
SDL3VK_FORMAT_GUARD(A1R5G5B5_UNORM_PACK16, 8);
SDL3VK_FORMAT_GUARD(R8_UNORM, 9);
SDL3VK_FORMAT_GUARD(R8_SRGB, 15);
SDL3VK_FORMAT_GUARD(R8G8B8_UNORM, 23);
SDL3VK_FORMAT_GUARD(R8G8B8_SRGB, 29);
SDL3VK_FORMAT_GUARD(B8G8R8_UNORM, 30);
SDL3VK_FORMAT_GUARD(B8G8R8_SRGB, 36);
SDL3VK_FORMAT_GUARD(R8G8B8A8_UNORM, 37);
SDL3VK_FORMAT_GUARD(R8G8B8A8_UINT, 41);
SDL3VK_FORMAT_GUARD(R8G8B8A8_SRGB, 43);
SDL3VK_FORMAT_GUARD(B8G8R8A8_UNORM, 44);
SDL3VK_FORMAT_GUARD(B8G8R8A8_SRGB, 50);
SDL3VK_FORMAT_GUARD(A8B8G8R8_UNORM_PACK32, 51);
SDL3VK_FORMAT_GUARD(A8B8G8R8_SRGB_PACK32, 57);
SDL3VK_FORMAT_GUARD(A2R10G10B10_UNORM_PACK32, 58);
SDL3VK_FORMAT_GUARD(A2B10G10R10_UNORM_PACK32, 64);
SDL3VK_FORMAT_GUARD(R16G16B16A16_UNORM, 91);
SDL3VK_FORMAT_GUARD(R16G16B16A16_SFLOAT, 97);
SDL3VK_FORMAT_GUARD(B10G11R11_UFLOAT_PACK32, 122);
SDL3VK_FORMAT_GUARD(G8B8G8R8_422_UNORM, 1000156000);
#undef SDL3VK_FORMAT_GUARD
#define SDL3VK_COLOR_SPACE_GUARD(name, value) \
    typedef char sdl3vk_color_space_##name##_is_##value[(int)VK_COLOR_SPACE_##name == value ? 1 : -1]
SDL3VK_COLOR_SPACE_GUARD(SRGB_NONLINEAR_KHR, 0);
SDL3VK_COLOR_SPACE_GUARD(DISPLAY_P3_NONLINEAR_EXT, 1000104001);
SDL3VK_COLOR_SPACE_GUARD(EXTENDED_SRGB_LINEAR_EXT, 1000104002);
SDL3VK_COLOR_SPACE_GUARD(DISPLAY_P3_LINEAR_EXT, 1000104003);
SDL3VK_COLOR_SPACE_GUARD(DCI_P3_NONLINEAR_EXT, 1000104004);
SDL3VK_COLOR_SPACE_GUARD(BT709_LINEAR_EXT, 1000104005);
SDL3VK_COLOR_SPACE_GUARD(BT709_NONLINEAR_EXT, 1000104006);
SDL3VK_COLOR_SPACE_GUARD(BT2020_LINEAR_EXT, 1000104007);
SDL3VK_COLOR_SPACE_GUARD(HDR10_ST2084_EXT, 1000104008);
SDL3VK_COLOR_SPACE_GUARD(HDR10_HLG_EXT, 1000104010);
SDL3VK_COLOR_SPACE_GUARD(ADOBERGB_LINEAR_EXT, 1000104011);
SDL3VK_COLOR_SPACE_GUARD(ADOBERGB_NONLINEAR_EXT, 1000104012);
SDL3VK_COLOR_SPACE_GUARD(PASS_THROUGH_EXT, 1000104013);
SDL3VK_COLOR_SPACE_GUARD(EXTENDED_SRGB_NONLINEAR_EXT, 1000104014);
SDL3VK_COLOR_SPACE_GUARD(DISPLAY_NATIVE_AMD, 1000213000);
#undef SDL3VK_COLOR_SPACE_GUARD

/* The swapchain formats the whole presenter draws into, in the order the pick prefers them
 * (issue #4545). The frame blit writes a UNORM one as it is, so the sRGB-encoded frame reaches
 * the display once; it encodes into an _SRGB one, so the frame is encoded a second time. The HUD
 * and the pause overlay copy 8-bit texels laid out in the channel order given here (rgba 1 for
 * R,G,B,A, 0 for B,G,R,A), with no conversion, and the overlay image is made in the same format;
 * the UI pass renders into it as a colour attachment. A format not listed (10-bit, 16-bit, float,
 * single-channel, integer, or one this table does not know) has a layout those copies would
 * write wrongly or not at all, so it is never taken. */
static const struct { int id; int rgba; int srgb; } sdl3vk_swap_formats[] = {
    { 44 /* B8G8R8A8_UNORM */, 0, 0 },
    { 37 /* R8G8B8A8_UNORM */, 1, 0 },
    { 50 /* B8G8R8A8_SRGB */, 0, 1 },
    { 43 /* R8G8B8A8_SRGB */, 1, 1 },
};

int sdl3vk_swap_format_order(int format, int *rgba, int *srgb) {
    for (size_t i = 0; i < sizeof sdl3vk_swap_formats / sizeof sdl3vk_swap_formats[0]; i++) {
        if (sdl3vk_swap_formats[i].id != format) continue;
        if (rgba) *rgba = sdl3vk_swap_formats[i].rgba;
        if (srgb) *srgb = sdl3vk_swap_formats[i].srgb;
        return 1;
    }
    return 0;
}

/* Names for the diagnostic line only; a format or colour space not here prints as its number. */
static const struct { int id; const char *name; } sdl3vk_surface_format_names[] = {
    { 2, "R4G4B4A4_UNORM_PACK16" },  { 3, "B4G4R4A4_UNORM_PACK16" },
    { 4, "R5G6B5_UNORM_PACK16" },    { 5, "B5G6R5_UNORM_PACK16" },
    { 6, "R5G5B5A1_UNORM_PACK16" },  { 7, "B5G5R5A1_UNORM_PACK16" },
    { 8, "A1R5G5B5_UNORM_PACK16" },  { 9, "R8_UNORM" },
    { 15, "R8_SRGB" },               { 23, "R8G8B8_UNORM" },
    { 29, "R8G8B8_SRGB" },           { 30, "B8G8R8_UNORM" },
    { 36, "B8G8R8_SRGB" },           { 37, "R8G8B8A8_UNORM" },
    { 41, "R8G8B8A8_UINT" },         { 43, "R8G8B8A8_SRGB" },
    { 44, "B8G8R8A8_UNORM" },        { 50, "B8G8R8A8_SRGB" },
    { 51, "A8B8G8R8_UNORM_PACK32" }, { 57, "A8B8G8R8_SRGB_PACK32" },
    { 58, "A2R10G10B10_UNORM_PACK32" }, { 64, "A2B10G10R10_UNORM_PACK32" },
    { 91, "R16G16B16A16_UNORM" },    { 97, "R16G16B16A16_SFLOAT" },
    { 122, "B10G11R11_UFLOAT_PACK32" }, { 1000156000, "G8B8G8R8_422_UNORM" },
};
static const struct { int id; const char *name; } sdl3vk_color_space_names[] = {
    { 0, "SRGB_NONLINEAR" },
    { 1000104001, "DISPLAY_P3_NONLINEAR" },  { 1000104002, "EXTENDED_SRGB_LINEAR" },
    { 1000104003, "DISPLAY_P3_LINEAR" },     { 1000104004, "DCI_P3_NONLINEAR" },
    { 1000104005, "BT709_LINEAR" },          { 1000104006, "BT709_NONLINEAR" },
    { 1000104007, "BT2020_LINEAR" },         { 1000104008, "HDR10_ST2084" },
    { 1000104010, "HDR10_HLG" },             { 1000104011, "ADOBERGB_LINEAR" },
    { 1000104012, "ADOBERGB_NONLINEAR" },    { 1000104013, "PASS_THROUGH" },
    { 1000104014, "EXTENDED_SRGB_NONLINEAR" }, { 1000213000, "DISPLAY_NATIVE_AMD" },
};

const char *sdl3vk_surface_format_name(int format) {
    for (size_t i = 0; i < sizeof sdl3vk_surface_format_names / sizeof sdl3vk_surface_format_names[0]; i++)
        if (sdl3vk_surface_format_names[i].id == format) return sdl3vk_surface_format_names[i].name;
    return NULL;
}

const char *sdl3vk_surface_color_space_name(int color_space) {
    for (size_t i = 0; i < sizeof sdl3vk_color_space_names / sizeof sdl3vk_color_space_names[0]; i++)
        if (sdl3vk_color_space_names[i].id == color_space) return sdl3vk_color_space_names[i].name;
    return NULL;
}

/* Why a surface entry cannot be the swapchain's, checked in this order. */
enum { SURFACE_ENTRY_USABLE = 0, SURFACE_ENTRY_FORMAT, SURFACE_ENTRY_COLOR_SPACE,
       SURFACE_ENTRY_FEATURES };
static int surface_entry_status(int format, int color_space, unsigned features) {
    if (!sdl3vk_swap_format_order(format, NULL, NULL)) return SURFACE_ENTRY_FORMAT;
    if (color_space != SDL3VK_SWAP_COLOR_SPACE) return SURFACE_ENTRY_COLOR_SPACE;
    if ((features & SDL3VK_SWAP_FORMAT_FEATURES) != SDL3VK_SWAP_FORMAT_FEATURES)
        return SURFACE_ENTRY_FEATURES;
    return SURFACE_ENTRY_USABLE;
}

int sdl3vk_pick_surface_pair(int query, int count, const int *formats, const int *color_spaces,
                             const unsigned *features) {
    const int success = 0;
    const int incomplete = 5;
    if (query != success && query != incomplete) return -1;
    if (count <= 0 || !formats || !color_spaces || !features) return -1;
    for (size_t k = 0; k < sizeof sdl3vk_swap_formats / sizeof sdl3vk_swap_formats[0]; k++) {
        /* The UNORM formats come first in the table: past them, a part of the list decides
         * nothing, since an unread entry may be a UNORM pair (#4545). */
        if (query == incomplete && sdl3vk_swap_formats[k].srgb) return -3;
        for (int i = 0; i < count; i++)
            if (formats[i] == sdl3vk_swap_formats[k].id &&
                surface_entry_status(formats[i], color_spaces[i], features[i]) ==
                    SURFACE_ENTRY_USABLE)
                return i;
    }
    return query == incomplete ? -3 : -2;
}

int sdl3vk_pick_surface_format(int query, int count, const int *formats) {
    int color_spaces[SDL3VK_SURFACE_FORMAT_CAP];
    unsigned features[SDL3VK_SURFACE_FORMAT_CAP];
    if (count > SDL3VK_SURFACE_FORMAT_CAP) count = SDL3VK_SURFACE_FORMAT_CAP;
    for (int i = 0; i < count; i++) {
        color_spaces[i] = SDL3VK_SWAP_COLOR_SPACE;
        features[i] = SDL3VK_SWAP_FORMAT_FEATURES;
    }
    return sdl3vk_pick_surface_pair(query, count, formats, color_spaces, features);
}

/* Appends to a line as snprintf does: `len` counts every character asked for, and what fits in
 * `cap` is written, NUL-terminated. */
typedef struct { char *out; size_t cap; size_t len; } SurfaceLine;
static void surface_line_add(SurfaceLine *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const size_t room = b->len < b->cap ? b->cap - b->len : 0;
    const int n = vsnprintf(room ? b->out + b->len : NULL, room, fmt, ap);
    va_end(ap);
    if (n > 0) b->len += (size_t)n;
}

static void surface_line_entry(SurfaceLine *b, int format, int color_space) {
    const char *f = sdl3vk_surface_format_name(format);
    const char *c = sdl3vk_surface_color_space_name(color_space);
    if (f) surface_line_add(b, "%s/", f);
    else surface_line_add(b, "VkFormat%d/", format);
    if (c) surface_line_add(b, "%s", c);
    else surface_line_add(b, "VkColorSpaceKHR%d", color_space);
}

int sdl3vk_surface_format_line(const int *formats, const int *color_spaces,
                               const unsigned *features, int count, int complete, int chosen,
                               int recreated, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!formats || !color_spaces || !features || count <= 0) return 0;
    if (chosen != -2 && chosen != -3 && (chosen < 0 || chosen >= count)) return 0;
    int srgb = 0;
    if (chosen >= 0 && (!sdl3vk_swap_format_order(formats[chosen], NULL, &srgb) || !srgb))
        return 0;
    SurfaceLine b = { out, out ? cap : 0, 0 };
    if (chosen >= 0) {
        /* The frame blit and the UI pass write through the _SRGB format's encode; the HUD and
         * the pause menu are copied, which does not convert. */
        surface_line_add(&b, "sdl3vk: swapchain %s with ", recreated ? "recreated" : "created");
        surface_line_entry(&b, formats[chosen], color_spaces[chosen]);
        surface_line_add(&b, " (entry %d): no surface entry%s is a B8G8R8A8_UNORM or "
                             "R8G8B8A8_UNORM the presenter can draw into, so the game picture and "
                             "the in-game UI drawn over it (dialogs, notices) are sRGB-encoded "
                             "twice and look too light; the pause menu and the HUD look as drawn",
                         chosen + 1, complete ? "" : " read");
    } else if (chosen == -3) {
        surface_line_add(&b, "sdl3vk: no swapchain: the surface's format list grew while it was "
                             "read, and no entry read is a B8G8R8A8_UNORM or R8G8B8A8_UNORM the "
                             "presenter can draw into; an sRGB fallback or a refusal is not "
                             "decided from part of the list");
    } else {
        surface_line_add(&b, "sdl3vk: no swapchain: no surface entry%s is a format the presenter "
                             "can draw the game, the pause menu and the HUD into (B8G8R8A8 or "
                             "R8G8B8A8, UNORM or SRGB, in SRGB_NONLINEAR, with blit, copy and "
                             "colour-attachment features)", complete ? "" : " read");
    }
    if (complete)
        surface_line_add(&b, "; the surface offers %d:", count);
    else
        surface_line_add(&b, "; the first %d entries of more the surface offers:", count);
    for (int i = 0; i < count; i++) {
        surface_line_add(&b, i ? ", " : " ");
        surface_line_entry(&b, formats[i], color_spaces[i]);
        const int status = surface_entry_status(formats[i], color_spaces[i], features[i]);
        if (i == chosen)
            surface_line_add(&b, " (taken)");
        else if (status == SURFACE_ENTRY_FORMAT)
            surface_line_add(&b, " (format not drawable)");
        else if (status == SURFACE_ENTRY_COLOR_SPACE)
            surface_line_add(&b, " (colour space)");
        else if (status == SURFACE_ENTRY_FEATURES)
            surface_line_add(&b, " (missing features 0x%x)",
                             SDL3VK_SWAP_FORMAT_FEATURES & ~features[i]);
    }
    return b.len > (size_t)INT_MAX ? INT_MAX : (int)b.len;
}

/* ---- init --------------------------------------------------------------------------- */

/* Init fault seam for the lifecycle selftest (#1377): armed at step N (1-based), the Nth
 * fallible step of sdl3vk_init fails without running, so every unwind path can be driven on a
 * working device. One-shot; 0 is disarmed. */
static int s_init_fault_step = 0;
static int s_init_steps = 0;        /* fallible steps the last sdl3vk_init reached */
static int s_sdl_subsystems = 0;    /* sdl3vk_init's SDL_Init succeeded and is not undone */
/* The last sdl3vk_init found a Vulkan device that presents to its window: a step that fails
 * after it is a renderer failure, not a host without Vulkan presentation (the selftests' SKIP). */
static int s_init_found_device = 0;

static int init_step_fails(void) {
    if (++s_init_steps != s_init_fault_step) return 0;
    s_init_fault_step = 0;
    return 1;
}

/* Enumeration seam for the lifecycle selftest: a list query that succeeded reports VK_INCOMPLETE
 * instead, as it does when the list holds more entries than the caller's array. One-shot per
 * bit; 0 in production. */
enum { ENUM_FAULT_DEVICES = 1, ENUM_FAULT_LAYERS = 2 };
static int s_enum_incomplete_fault = 0;

static VkResult enum_fault(int bit, VkResult r) {
    if (r != VK_SUCCESS || !(s_enum_incomplete_fault & bit)) return r;
    s_enum_incomplete_fault &= ~bit;
    return VK_INCOMPLETE;
}

/* Physical-device preference (#3187): a lower rank wins. A GPU beats a software (CPU)
 * implementation such as llvmpipe, lavapipe or SwiftShader, which the loader may list first. */
static int device_type_rank(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return 0;
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return 1;
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return 2;
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return 4;
    default:                                     return 3; /* OTHER, or a type newer than us */
    }
}

/* Blend, culling and depth state set while recording instead of fixed in a pipeline (#4076). With both extensions (`have1`, `have3`)
 * and these four features ge_gpu.c needs one pipeline per shader, not one per state a game uses, so a state's first draw has
 * nothing to compile: 2. A device without the second (Intel's Windows driver, phones) still sets culling and depth: 1, and needs a pipeline for
 * each way to blend. SR_GPU_DYNAMIC_STATE=1 takes all that a device has, `depth` culling and depth alone, 0 nothing. Unasked, a driver gets
 * no more than gpu_coherence_selftest has drawn with on it, the same pictures both ways: NVIDIA's and Mesa's software one, which hosted
 * CI draws with, all of it, Intel's Windows driver culling and depth. A vendor's other drivers (Mesa has one for each) are other
 * programs. Another emulator had to turn the blend state off on AMD's. */
static int dynamic_state_most(const char *env, uint32_t driver) {
    if (env && strcmp(env, "1") == 0) return 2;
    if (env && strcmp(env, "depth") == 0) return 1;
    if (env && strcmp(env, "0") == 0) return 0;
    if (driver == VK_DRIVER_ID_NVIDIA_PROPRIETARY || driver == VK_DRIVER_ID_MESA_LLVMPIPE) return 2;
    return driver == VK_DRIVER_ID_INTEL_PROPRIETARY_WINDOWS;
}

/* What this run uses of it. `have1`, `have3`: the two extensions; `have_driver`: the one that names the driver. */
static int dynamic_state_wanted(int have1, int have3, int have_driver) {
    VkPhysicalDeviceDriverPropertiesKHR dp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES_KHR };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &dp };
    if (have_driver) vkGetPhysicalDeviceProperties2(s_pdev, &p2);
    const int most = dynamic_state_most(getenv("SR_GPU_DYNAMIC_STATE"), (uint32_t)dp.driverID);
    if (!have1 || !most) return 0;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT d3 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT };
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT d1 = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT, .pNext = have3 ? &d3 : NULL };
    VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &d1 };
    vkGetPhysicalDeviceFeatures2(s_pdev, &f2);
    if (!d1.extendedDynamicState) return 0;
    return most == 2 && d3.extendedDynamicState3ColorBlendEnable && d3.extendedDynamicState3ColorBlendEquation &&
           d3.extendedDynamicState3ColorWriteMask ? 2 : 1;
}

/* The index of the device init takes among `n` presentable candidates of the given types, in
 * enumeration order: the lowest rank, and the earliest of equal rank. -1 when `n` is 0. */
static int pick_device_index(const VkPhysicalDeviceType *types, uint32_t n) {
    int best = -1;
    for (uint32_t i = 0; i < n; i++)
        if (best < 0 || device_type_rank(types[i]) < device_type_rank(types[best])) best = (int)i;
    return best;
}

static const char *device_type_name(VkPhysicalDeviceType type) {
    switch (type) {
    case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:   return "discrete GPU";
    case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU: return "integrated GPU";
    case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:    return "virtual GPU";
    case VK_PHYSICAL_DEVICE_TYPE_CPU:            return "CPU (software)";
    default:                                     return "other";
    }
}

/* A list query's result as init takes it: VK_INCOMPLETE means the list holds more entries than
 * the caller's array, and the entries written are valid. */
static VkResult list_result(VkResult r) {
    return r == VK_INCOMPLETE ? VK_SUCCESS : r;
}

/* Reads SR_HDR, which acts only in an Enhanced or Ace run (docs/ENHANCEMENT_CONTRACT.md 10.27), and
 * returns 1 when HDR is asked for and the instance can enable VK_EXT_swapchain_colorspace. */
static int hdr_init(void) {
    const char *value = getenv("SR_HDR");
    s_hdr_nits = sdl3vk_parse_hdr(value);
    if (s_hdr_nits < 0) {
        fprintf(stderr, "sdl3vk: unknown SR_HDR '%s' (off, or white in cd/m2 from %d to %d); the window "
                        "shows SDR\n", value, SDL3VK_HDR_NITS_MIN, SDL3VK_HDR_NITS_MAX);
        s_hdr_nits = 0;
    }
    if (s_hdr_nits && !g_ace_on) {
        fprintf(stderr, "sdl3vk: SR_HDR ignored: it is an Enhanced part (SR_ACE)\n");
        s_hdr_nits = 0;
    }
    if (!s_hdr_nits) return 0;
    uint32_t n = 0;
    int have = 0;
    VkExtensionProperties *xs = NULL;
    if (vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) == VK_SUCCESS && n &&
        (xs = (VkExtensionProperties *)calloc(n, sizeof *xs)) != NULL &&
        list_result(vkEnumerateInstanceExtensionProperties(NULL, &n, xs)) == VK_SUCCESS)
        for (uint32_t i = 0; i < n; i++)
            if (strcmp(xs[i].extensionName, VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME) == 0) have = 1;
    free(xs);
    return have;
}

/* Reads SR_LOW_LATENCY and settles this run's path from what the device lists and supports. The
 * setting acts only in an Enhanced or Ace run (docs/ENHANCEMENT_CONTRACT.md 10.26); measuring skips
 * nothing, so it runs in any. */
static void latency_init(int have_present_id, int have_present_wait) {
    const char *value = getenv("SR_LOW_LATENCY");
    s_low_latency = sdl3vk_parse_low_latency(value);
    if (s_low_latency < 0) {
        fprintf(stderr, "sdl3vk: unknown SR_LOW_LATENCY '%s' (off, on or measure); it stays off\n", value);
        s_low_latency = SDL3VK_LOW_LATENCY_OFF;
    }
    if (s_low_latency == SDL3VK_LOW_LATENCY_ON && !g_ace_on) {
        fprintf(stderr, "sdl3vk: SR_LOW_LATENCY=on ignored: it is an Enhanced part (SR_ACE)\n");
        s_low_latency = SDL3VK_LOW_LATENCY_OFF;
    }
    if (s_low_latency == SDL3VK_LOW_LATENCY_OFF) return;
    const char *names[2];
    int n = 0;
    if (have_present_id) names[n++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
    if (have_present_wait) names[n++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
    VkPhysicalDevicePresentIdFeaturesKHR id = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR };
    VkPhysicalDevicePresentWaitFeaturesKHR wait = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .pNext = &id };
    if (n == 2) {
        VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                         .pNext = &wait };
        vkGetPhysicalDeviceFeatures2(s_pdev, &f2);
    }
    s_latency_path = sdl3vk_pick_latency_path(true, names, n, id.presentId != VK_FALSE,
                                              wait.presentWait != VK_FALSE);
    s_present_ids = s_latency_path == SDL3VK_LATENCY_PRESENT_WAIT;
    if (s_present_ids)
        fprintf(stderr, "sdl3vk: low latency: %s through VK_KHR_present_wait\n",
                s_low_latency == SDL3VK_LOW_LATENCY_ON ? "frames that stay queued are skipped"
                                                       : "queued frames are measured, none skipped");
    else
        fprintf(stderr, "sdl3vk: low latency is unavailable: %s; frames are shown as before\n",
                !have_present_id ? "the device has no VK_KHR_present_id"
                : !have_present_wait ? "the device has no VK_KHR_present_wait"
                                     : "the device's presentId or presentWait feature is off");
}

/* A failed step leaves sdl3vk_init through its one unwind (fail:). */
#define INIT_VK(expr) do { VkResult vr_ = init_step_fails() ? VK_ERROR_INITIALIZATION_FAILED : (expr); \
    if (vr_ != VK_SUCCESS) { fprintf(stderr, "sdl3vk: %s failed: %d\n", #expr, (int)vr_); goto fail; } } while (0)
#define INIT_OK(cond, ...) do { if (init_step_fails() || !(cond)) { \
    fprintf(stderr, __VA_ARGS__); goto fail; } } while (0)

/* The display the game window opens on: the one holding the launcher window, named by
 * SR_LAUNCHER_DISPLAY_BOUNDS (sr_pick_display in recomp.h), else the primary. A value that
 * is set but cannot be used is reported, not ignored. Returns 0 only when SDL has no primary
 * display either; SDL_WINDOWPOS_CENTERED_DISPLAY(0) then means the primary. */
static SDL_DisplayID sdl3vk_launcher_display(void) {
    SDL_DisplayID primary = SDL_GetPrimaryDisplay();
    const char *value = getenv("SR_LAUNCHER_DISPLAY_BOUNDS");
    int bounds[4];
    if (!value || !value[0]) return primary;
    if (!sr_parse_display_bounds(value, bounds)) {
        fprintf(stderr, "sdl3vk: SR_LAUNCHER_DISPLAY_BOUNDS=%s is not x,y,w,h; "
                        "opening on the primary display\n", value);
        return primary;
    }
    int count = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&count);
    int *rects = (ids && count > 0) ? (int *)SDL_calloc((size_t)count, 4 * sizeof(int)) : NULL;
    int pick = -1;
    if (rects) {
        for (int i = 0; i < count; i++) {
            SDL_Rect r;
            /* A display whose bounds cannot be read keeps a zero rectangle and never matches. */
            if (SDL_GetDisplayBounds(ids[i], &r)) {
                rects[4 * i] = r.x;
                rects[4 * i + 1] = r.y;
                rects[4 * i + 2] = r.w;
                rects[4 * i + 3] = r.h;
            }
        }
        pick = sr_pick_display(bounds, rects, count);
    }
    SDL_DisplayID display = pick >= 0 ? ids[pick] : primary;
    if (pick < 0)
        fprintf(stderr, "sdl3vk: no display contains the launcher's display %s; "
                        "opening on the primary display\n", value);
    SDL_free(rects);
    SDL_free(ids);
    return display;
}

/* Android's game window is always fullscreen (sdl3vk_wants_fullscreen, #4001). The host and the
 * call are variables only so the selftest can run sdl3vk_apply_window_mode, the step init takes,
 * as an Android host and see what it asks of SDL; nothing else changes them. */
#ifdef SDL_PLATFORM_ANDROID
#define SDL3VK_HOST_ANDROID 1
#else
#define SDL3VK_HOST_ANDROID 0
#endif
static int s_host_android = SDL3VK_HOST_ANDROID;
static bool (SDLCALL *s_set_window_fullscreen)(SDL_Window *, bool) = SDL_SetWindowFullscreen;

/* Settings > Fullscreen (SR_FULLSCREEN), or always on Android (#4001), applied before the Vulkan
 * surface is created so the swapchain picks up the right extent. Desktop fullscreen takes the
 * display the window is on, which is the launcher's. On Android SDL makes it immersive mode:
 * both system bars hidden, the window over the whole display (TitleActivity also lets it into a
 * display cutout), and the present scaling fits the picture to all of it. A refusal is reported
 * and the game goes on in the window it has. */
static void sdl3vk_apply_window_mode(void) {
    if (sdl3vk_wants_fullscreen(getenv("SR_FULLSCREEN"), s_host_android) &&
        !s_set_window_fullscreen(s_win, true)) {
        fprintf(stderr, "sdl3vk: the fullscreen window could not be applied: %s\n",
                SDL_GetError());
    }
}

/* The game window's display cutout in its pixels (#4038), which the next present keeps the picture
 * clear of. Read on each input poll, on the thread's own stack, because Android may move it (a
 * turn from one landscape to the other) without changing the window's size. The reader is a
 * variable only so the selftest can stand in for Android; nothing else changes it. */
static Sdl3VkInsets s_cutout;
static int s_touch_dpi, s_retroid;
#ifdef SDL_PLATFORM_ANDROID
#include <jni.h>

/* NakagawaHost.Surface.sCutoutInsets: the display cutout's safe insets in the game window, in its
 * pixels, as Android last gave them to the window (WindowInsets.getDisplayCutout), 16 bits each,
 * left, top, right and bottom from the low bits up, in one long so a read never mixes two sets.
 * SDL's own safe area is not used: SDL 3.4 adds the system gesture areas to the cutout, which stay
 * set in immersive mode, and reports it from Android 11 only. A class or field that cannot be
 * found is reported once, and the picture then fills the window as before. */
static Sdl3VkInsets sdl3vk_android_cutout(void) {
    static jclass s_class;
    static jfieldID s_field, density;
    static int s_unavailable;
    const Sdl3VkInsets none = { 0, 0, 0, 0 };
    if (s_unavailable) return none;
    JNIEnv *env = (JNIEnv *)SDL_GetAndroidJNIEnv();
    if (!env) return none;
    if (!s_field) {
        /* The app's classes come from the activity's class loader; JNI's FindClass on a thread
         * Java did not start sees only the system's. */
        jclass found = NULL;
        jobject activity = (jobject)SDL_GetAndroidActivity();
        if (activity) {
            jclass activity_class = (*env)->GetObjectClass(env, activity);
            jmethodID get_loader = (*env)->GetMethodID(env, activity_class, "getClassLoader",
                                                       "()Ljava/lang/ClassLoader;");
            jobject loader = get_loader ? (*env)->CallObjectMethod(env, activity, get_loader) : NULL;
            if (loader && !(*env)->ExceptionCheck(env)) {
                jclass loader_class = (*env)->GetObjectClass(env, loader);
                jmethodID load_class = (*env)->GetMethodID(env, loader_class, "loadClass",
                                                           "(Ljava/lang/String;)Ljava/lang/Class;");
                jstring name = (*env)->NewStringUTF(env, "io.github.jstar269.nakagawa.NakagawaHost$Surface");
                if (load_class && name)
                    found = (jclass)(*env)->CallObjectMethod(env, loader, load_class, name);
                if (name) (*env)->DeleteLocalRef(env, name);
                (*env)->DeleteLocalRef(env, loader_class);
            }
            if (loader) (*env)->DeleteLocalRef(env, loader);
            (*env)->DeleteLocalRef(env, activity_class);
            (*env)->DeleteLocalRef(env, activity);
        }
        jfieldID field = NULL;
        if (found && !(*env)->ExceptionCheck(env))
            field = (*env)->GetStaticFieldID(env, found, "sCutoutInsets", "J");
        if ((*env)->ExceptionCheck(env)) {
            (*env)->ExceptionClear(env);
            field = NULL;
        }
        if (field) s_class = (jclass)(*env)->NewGlobalRef(env, found);
        if (found) (*env)->DeleteLocalRef(env, found);
        if (!field || !s_class) {
            fprintf(stderr, "sdl3vk: the display cutout cannot be read (NakagawaHost.Surface."
                            "sCutoutInsets not found); the picture may lie under it\n");
            s_unavailable = 1;
            return none;
        }
        s_field = field;
        density = (*env)->GetStaticFieldID(env, s_class, "sDensityDpi", "I");
        if (!density) (*env)->ExceptionClear(env);
        jfieldID retroid = (*env)->GetStaticFieldID(env, s_class, "sRetroid", "Z");
        if (retroid) s_retroid = (*env)->GetStaticBooleanField(env, s_class, retroid);
        else (*env)->ExceptionClear(env);
        if (!density || !retroid) fprintf(stderr, "sdl3vk: Android touch settings unavailable\n");
    }
    if (density) s_touch_dpi = (*env)->GetStaticIntField(env, s_class, density);
    const uint64_t packed = (uint64_t)(*env)->GetStaticLongField(env, s_class, s_field);
    const Sdl3VkInsets in = { (int)(packed & 0xFFFFu), (int)((packed >> 16) & 0xFFFFu),
                              (int)((packed >> 32) & 0xFFFFu), (int)((packed >> 48) & 0xFFFFu) };
    return in;
}
static Sdl3VkInsets (*s_read_cutout)(void) = sdl3vk_android_cutout;
#else
static Sdl3VkInsets (*s_read_cutout)(void) = NULL;
#endif

static void sdl3vk_refresh_cutout(void) {
    if (s_read_cutout) s_cutout = s_read_cutout();
}

Sdl3VkInsets sdl3vk_present_inset(int dw, int dh) {
    Sdl3VkInsets in = s_cutout;
    int ww = 0, wh = 0;
    /* The swapchain's extent is the window's pixel size on Android; should they differ, the
     * strips scale with it, rounded up so they still cover the cutout. */
    if (s_win && SDL_GetWindowSizeInPixels(s_win, &ww, &wh) && ww > 0 && wh > 0 && dw > 0 &&
        dh > 0 && (ww != dw || wh != dh)) {
        in.left = (int)(((long long)in.left * dw + ww - 1) / ww);
        in.right = (int)(((long long)in.right * dw + ww - 1) / ww);
        in.top = (int)(((long long)in.top * dh + wh - 1) / wh);
        in.bottom = (int)(((long long)in.bottom * dh + wh - 1) / wh);
    }
    return in;
}

/* Keep the picture at the top even while the pause menu or a controller hides the pad. */
static Sdl3VkPresentPlan window_picture(int mode, int srcw, int srch, int dw, int dh) {
    const Sdl3VkInsets in = sdl3vk_present_inset(dw, dh);
    Sdl3VkPresentPlan p = sdl3vk_present_plan_inset(mode, srcw, srch, dw, dh, in, (int)s_max_image_dim);
    if (s_host_android && dh > dw && p.h > 0)
        p.y = in.top <= dh - p.h ? in.top : 0;
    return p;
}

Sdl3VkPresentPlan sdl3vk_window_plan(int srcw, int srch, int dw, int dh) {
    return window_picture(s_scaling, srcw, srch, dw, dh);
}

/* The game window, created centred on the launcher's display so it never appears on
 * another one first. */
static SDL_Window *sdl3vk_create_window(const char *title) {
    SDL_DisplayID display = sdl3vk_launcher_display();
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return NULL;
    SDL_SetStringProperty(props, SDL_PROP_WINDOW_CREATE_TITLE_STRING,
                          title ? title : NK_APP_NAME);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_X_NUMBER,
                          SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_Y_NUMBER,
                          SDL_WINDOWPOS_CENTERED_DISPLAY(display));
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, PSP_W * 2);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, PSP_H * 2);
    SDL_SetNumberProperty(props, SDL_PROP_WINDOW_CREATE_FLAGS_NUMBER,
                          SDL_WINDOW_VULKAN | SDL_WINDOW_RESIZABLE |
                          (s_window_hidden ? SDL_WINDOW_HIDDEN : 0));
    SDL_Window *win = SDL_CreateWindowWithProperties(props);
    SDL_DestroyProperties(props);
    /* No smaller than a dialog can be read in (dialog_ui.h). A refusal leaves the window as it
     * was: the dialogs are then drawn smaller in a small one. */
    if (win && !SDL_SetWindowMinimumSize(win, DIALOG_UI_WINDOW_MIN_W, DIALOG_UI_WINDOW_MIN_H))
        fprintf(stderr, "sdl3vk: the window's minimum size could not be set: %s\n", SDL_GetError());
    return win;
}

/* The launcher's identity (#2006), so the game's window joins the launcher's taskbar group on
 * Windows and its application on Linux instead of showing as an unrelated program. These are
 * the launcher's own values, from the one place both read (src/core/nk_platform.h, "The
 * application's identity"), so a renamed build (#3395) cannot give the two different IDs. */
#define SDL3VK_APP_USER_MODEL_ID NK_APP_USER_MODEL_ID
#define SDL3VK_APP_DESKTOP_ID NK_APP_DESKTOP_ID
#define SDL3VK_APP_NAME NK_APP_NAME

/* Before SDL_Init and before the window exists: Windows reads the process's ID when the
 * window's taskbar button is made, and SDL reads its metadata at initialisation. A refusal
 * only costs the grouping, so it is reported and the game goes on. */
static void sdl3vk_set_app_identity(void) {
#ifdef _WIN32
    HRESULT hr = SetCurrentProcessExplicitAppUserModelID(L"" SDL3VK_APP_USER_MODEL_ID);
    if (FAILED(hr))
        fprintf(stderr, "sdl3vk: the taskbar app ID could not be set (HRESULT 0x%08lx)\n",
                (unsigned long)hr);
#endif
    if (!SDL_SetAppMetadata(SDL3VK_APP_NAME, NULL, SDL3VK_APP_DESKTOP_ID))
        fprintf(stderr, "sdl3vk: SDL app metadata could not be set: %s\n", SDL_GetError());
}

/* The window needs the app in front to open: Android takes its surface away when something covers
 * the app (the lock screen, Home), also in the middle of sdl3vk_init (#5500). Set when the player
 * closed the game while the start waited; kept and cleared as s_display_unsupported is. */
static int s_start_closed = 0;
static void poll_input(int *quit);

int sdl3vk_start_closed(void) { return s_start_closed; }

/* After a step of sdl3vk_init that needs the window failed: 1 when the platform had taken the
 * window's surface away and it is back, or had changed the window under the step (#5435), so the
 * step can be tried again; 0 when the failure is a real one or the player closed the game. `seen` is s_background_seen as the caller last knew it:
 * SDL's pump blocks while an Android app is away, so one poll can bring both the leaving and the
 * return, and the surface is there again when it ends. SDL_GetError() is the failed step's still. */
static int start_surface_returned(unsigned *seen) {
    char error[256];
    snprintf(error, sizeof error, "%s", SDL_GetError());
    int quit = 0;
    poll_input(&quit);
    const int changed = s_window_missed || window_surface_superseded();
    s_window_missed = 0;
    const int covered = s_background_seen != *seen || (s_win && window_surface_absent());
    const int away = covered || changed;
    if (covered) fprintf(stderr, "sdl3vk: the app is not in front, so its window has no surface; the "
                                 "start waits until it is back\n");
    else if (changed) fprintf(stderr, "sdl3vk: the platform changed the window as the game opened; "
                                      "the start goes on with the new one\n");
    while (away && !quit && (s_app_background || (s_win && window_surface_absent()))) {
        sdl3vk_wait_events(50u);
        if (s_start_surface_fn) s_start_surface_fn(1);
        poll_input(&quit);
    }
    *seen = s_background_seen;
    /* The game has not begun, so there is no clock to hold for the time away. */
    s_away_period_n = s_away_period_next = 0;
    if (quit) s_start_closed = 1;
    (void)SDL_SetError("%s", error);
    return away && !quit;
}

static SDL_Window *create_start_window(const char *title) {
    unsigned seen = s_background_seen;
    SDL_Window *win;
    while (!(win = sdl3vk_create_window(title)) && start_surface_returned(&seen)) {}
    return win;
}

static bool create_start_surface(void) {
    unsigned seen = s_background_seen;
    bool made;
    while (!(made = create_window_surface(&s_surf)) && start_surface_returned(&seen)) {}
    if (made) s_surface_lost = 0;   /* the background marked the one before it */
    return made;
}

static bool create_start_swapchain(void) {
    unsigned seen = s_background_seen;
    int made = create_swapchain();
    while (!made && !s_renderer_terminal && start_surface_returned(&seen)) {
        s_surface_lost = 1;
        s_surface_proven = 1;
        made = surface_ready() > 0;
    }
    return made != 0;
}

/* Set while sdl3vk_device_restart makes the graphics again for a window already open. A driver on
 * its way back can be missing from the list while a slower graphics card, or a software one, is
 * there already: for the first tries (s_restart_card_waits) a card of a lower kind than the one the
 * run had (s_card_rank, a device_type_rank) is not taken. */
static int s_restarting = 0;
static int s_restart_card_waits = 0;
static int s_card_rank = -1;

/* Everything of the presenter that is Vulkan's, for the window already open: the instance, the
 * surface, the graphics card picked among those there now, the device, the frame ring and the
 * swapchain. sdl3vk_init makes it once, and sdl3vk_device_restart again after a lost device. 0 at
 * the first step that fails, with what the steps before it made still held (vulkan_stop). */
static int vulkan_start(void) {
    s_display_unsupported = 0;   /* this start's own surface decides them (#4545) */
    s_display_unsettled = 0;
    memset(&s_feature_support, 0, sizeof(s_feature_support));
    s_requested_af = 0;
    s_interlock_asked = false;
    Uint32 next = 0;
    {
        const char *val = getenv("SR_VULKAN_VALIDATION");
        s_validation_on = val && val[0] && atoi(val) != 0;
    }
    const char *sdl_ext[16];
    {
        const char *const *sdl = SDL_Vulkan_GetInstanceExtensions(&next);
        if (next > 16) next = 16;
        for (uint32_t i = 0; i < next; i++) sdl_ext[i] = sdl[i];
    }
    if (hdr_init() && next < 16u) {
        sdl_ext[next++] = VK_EXT_SWAPCHAIN_COLOR_SPACE_EXTENSION_NAME;
        s_hdr_color_spaces = 1;
    }
    /* Vulkan portability enumeration (MoltenVK on macOS/iOS): when the loader advertises
     * VK_KHR_portability_enumeration, opt in so portability-subset ICDs are enumerated. Only
     * there: on another system it could list a translation driver next to the real one, and
     * pick_device_index ranks by device type, then by order (#3390). */
    VkInstanceCreateFlags inst_flags = 0;
#if defined(__APPLE__)
    {
        uint32_t nx = 0;
        VkExtensionProperties *xs = NULL;
        int have_portability_enum = 0;
        if (vkEnumerateInstanceExtensionProperties(NULL, &nx, NULL) == VK_SUCCESS && nx > 0 &&
            (xs = (VkExtensionProperties *)calloc(nx, sizeof *xs)) != NULL) {
            if (vkEnumerateInstanceExtensionProperties(NULL, &nx, xs) == VK_SUCCESS) {
                for (uint32_t i = 0; i < nx; i++) {
                    if (strcmp(xs[i].extensionName, "VK_KHR_portability_enumeration") == 0) {
                        have_portability_enum = 1;
                        break;
                    }
                }
            }
            free(xs);
        }
        if (have_portability_enum) {
            int already = 0;
            for (uint32_t i = 0; i < next; i++) {
                if (strcmp(sdl_ext[i], "VK_KHR_portability_enumeration") == 0) {
                    already = 1;
                    break;
                }
            }
            if (already || next < 16) {
                if (!already) sdl_ext[next++] = "VK_KHR_portability_enumeration";
                inst_flags |= (VkInstanceCreateFlags)0x00000001u; /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
            }
        }
    }
#endif
    const char *layer_names[1];
    uint32_t n_layers = 0;
    if (s_validation_on) {
        /* Fail closed when the layer was requested but is not installed: a silently
         * missing layer would make a "validation-clean" evidence claim meaningless.
         * Every installed layer is read; a layer installed between the count and the list
         * makes the list VK_INCOMPLETE, and the entries written are still searched. */
        uint32_t n = 0;
        VkLayerProperties *lp = NULL;
        int have = 0;
        if (vkEnumerateInstanceLayerProperties(&n, NULL) == VK_SUCCESS && n > 0 &&
            (lp = (VkLayerProperties *)calloc(n, sizeof *lp)) != NULL) {
            if (list_result(enum_fault(ENUM_FAULT_LAYERS,
                                       vkEnumerateInstanceLayerProperties(&n, lp))) == VK_SUCCESS)
                for (uint32_t i = 0; i < n; i++)
                    if (strcmp(lp[i].layerName, "VK_LAYER_KHRONOS_validation") == 0) { have = 1; break; }
            free(lp);
        }
        INIT_OK(have, "sdl3vk: SR_VULKAN_VALIDATION set but VK_LAYER_KHRONOS_validation "
                      "is not installed; refusing to initialize\n");
        INIT_OK(next < 16, "sdl3vk: too many instance extensions to enable VK_EXT_debug_utils\n");
        sdl_ext[next++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
        layer_names[0] = "VK_LAYER_KHRONOS_validation";
        n_layers = 1;
    }
    VkDebugUtilsMessengerCreateInfoEXT mci =
        { .sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
    mci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT;
    mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                      VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                      VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
    mci.pfnUserCallback = s_validation_cb;
    /* Chained into the instance, a validation-only copy also covers vkDestroyInstance, which
     * reports an instance child (surface, device, messenger) the unwind left alive. */
    VkDebugUtilsMessengerCreateInfoEXT inst_mci = mci;
    inst_mci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
    VkApplicationInfo ai = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO };
    ai.pApplicationName = NK_APP_VULKAN_NAME;
    ai.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ici.flags = inst_flags;
    ici.pNext = s_validation_on ? &inst_mci : NULL;
    ici.pApplicationInfo = &ai;
    ici.enabledExtensionCount = next;
    ici.ppEnabledExtensionNames = sdl_ext;
    ici.enabledLayerCount = n_layers;
    ici.ppEnabledLayerNames = n_layers ? layer_names : NULL;
    s_inst_flags = ici.flags;
    s_inst_extensions = ici.enabledExtensionCount;
    INIT_VK(vkCreateInstance(&ici, NULL, &s_inst));
    if (s_validation_on) {
        PFN_vkCreateDebugUtilsMessengerEXT create_msgr = (PFN_vkCreateDebugUtilsMessengerEXT)
            vkGetInstanceProcAddr(s_inst, "vkCreateDebugUtilsMessengerEXT");
        s_validation_destroy = (PFN_vkDestroyDebugUtilsMessengerEXT)
            vkGetInstanceProcAddr(s_inst, "vkDestroyDebugUtilsMessengerEXT");
        INIT_OK(create_msgr && create_msgr(s_inst, &mci, NULL, &s_validation_msgr) == VK_SUCCESS,
                "sdl3vk: could not create the validation messenger\n");
    }

    INIT_OK(s_restarting ? create_window_surface(&s_surf) : create_start_surface(),
            "sdl3vk: SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());

    /* Physical device: among the first 16 the instance lists, those with a graphics queue that
     * can present to our surface (each with its first such queue family) are candidates; the
     * best-ranked type wins (pick_device_index), enumeration order breaking ties. */
    VkPhysicalDevice devs[16]; uint32_t nd = 16;
    INIT_VK(list_result(enum_fault(ENUM_FAULT_DEVICES, vkEnumeratePhysicalDevices(s_inst, &nd, devs))));
    s_pdev = VK_NULL_HANDLE;
    {
        VkPhysicalDevice cand[16]; uint32_t cand_qfam[16]; VkPhysicalDeviceType cand_type[16];
        uint32_t nc = 0;
        for (uint32_t d = 0; d < nd; d++) {
            VkQueueFamilyProperties qf[16]; uint32_t nq = 16;
            vkGetPhysicalDeviceQueueFamilyProperties(devs[d], &nq, qf);
            for (uint32_t q = 0; q < nq; q++) {
                VkBool32 can_present = VK_FALSE;
                vkGetPhysicalDeviceSurfaceSupportKHR(devs[d], q, s_surf, &can_present);
                if ((qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && can_present) {
                    VkPhysicalDeviceProperties cp;
                    vkGetPhysicalDeviceProperties(devs[d], &cp);
                    cand[nc] = devs[d]; cand_qfam[nc] = q; cand_type[nc] = cp.deviceType; nc++;
                    break;
                }
            }
        }
        int pick = pick_device_index(cand_type, nc);
        if (pick >= 0) {
            s_pdev = cand[pick]; s_qfam = cand_qfam[pick];
            fprintf(stderr, "sdl3vk: device %d of %u presentable: %s\n", pick + 1, nc,
                    device_type_name(cand_type[pick]));
            const int rank = device_type_rank(cand_type[pick]);
            INIT_OK(!s_restart_card_waits || rank <= s_card_rank,
                    "sdl3vk: the graphics card of before is not back yet\n");
            s_card_rank = rank;
        }
    }
    INIT_OK(s_pdev != VK_NULL_HANDLE, "sdl3vk: no usable Vulkan device\n");
    s_init_found_device = 1;
    {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(s_pdev, &pp);
        fprintf(stderr, "sdl3vk: using %s\n", pp.deviceName);
        s_cpu_device = pp.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
        s_max_image_dim = pp.limits.maxImageDimension2D;
        s_pdev_api_version = pp.apiVersion;
    }

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qci.queueFamilyIndex = s_qfam;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    /* GPU T&L (#318) repeats ge.c's float arithmetic bit for bit, subnormal intermediates
     * included, which a shader keeps only under DenormPreserve: VK_KHR_shader_float_controls
     * with shaderDenormPreserveFloat32. Optional; a device without it keeps T&L in ge.c. */
    s_denorm_preserve_f32 = 0;
    s_portability_subset = 0;
    s_cache_control = 0;
    {
        uint32_t nx = 0;
        VkExtensionProperties *xs = NULL;
        int extensions_known = 0;
        if (vkEnumerateDeviceExtensionProperties(s_pdev, NULL, &nx, NULL) == VK_SUCCESS) {
            if (nx) xs = (VkExtensionProperties *)calloc(nx, sizeof(*xs));
            else extensions_known = 1;
        }
        int have = 0, have_interlock = 0, have_present_id = 0, have_present_wait = 0;
        int have_dyn1 = 0, have_dyn3 = 0, have_driver = 0, have_cache_control = 0;
        if (xs && vkEnumerateDeviceExtensionProperties(s_pdev, NULL, &nx, xs) == VK_SUCCESS) {
            extensions_known = 1;
            for (uint32_t i = 0; i < nx; i++) {
                if (strcmp(xs[i].extensionName, VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME) == 0) have = 1;
                if (strcmp(xs[i].extensionName, VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME) == 0)
                    have_interlock = 1;
                if (strcmp(xs[i].extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME) == 0) have_dyn1 = 1;
                if (strcmp(xs[i].extensionName, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME) == 0) have_dyn3 = 1;
                if (strcmp(xs[i].extensionName, VK_KHR_DRIVER_PROPERTIES_EXTENSION_NAME) == 0) have_driver = 1;
                if (strcmp(xs[i].extensionName, VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME) == 0) have_cache_control = 1;
                if (strcmp(xs[i].extensionName, VK_KHR_PRESENT_ID_EXTENSION_NAME) == 0) have_present_id = 1;
                if (strcmp(xs[i].extensionName, VK_KHR_PRESENT_WAIT_EXTENSION_NAME) == 0)
                    have_present_wait = 1;
                if (s_hdr_color_spaces &&
                    strcmp(xs[i].extensionName, VK_EXT_HDR_METADATA_EXTENSION_NAME) == 0) s_hdr_metadata = 1;
                if (strcmp(xs[i].extensionName, "VK_KHR_portability_subset") == 0)
                    s_portability_subset = 1;
            }
        }
        free(xs);
        latency_init(have_present_id, have_present_wait);
        /* The pace of Smooth motion asks for the same two features (shown_start). */
        s_shown_wanted = shown_wanted(have_present_id, have_present_wait);
        s_present_ids = s_present_ids || s_shown_wanted;
        s_feature_support.extensions_known = extensions_known != 0;
        s_feature_support.float_controls = have != 0;
        s_feature_support.interlock = have_interlock != 0;
        if (!extensions_known)
            fprintf(stderr, "sdl3vk: optional device extensions could not be queried; "
                            "missing extensions are unknown\n");
        /* The destination-read path (#2109, sdl3vk.h). A forced path the device lacks is refused
         * with its reason, and the snapshot runs. */
        s_dst_read = SDL3VK_DST_READ_SNAPSHOT;
        const char *dst_env = getenv("SR_GPU_DST_READ");
        int dst_want = sdl3vk_parse_dst_read(dst_env);
        if (dst_want == -1) {
            fprintf(stderr, "sdl3vk: unknown SR_GPU_DST_READ '%s' (snapshot or interlock); using the "
                            "default: the interlock where the device has it\n", dst_env);
            dst_want = -2;
        }
        s_interlock_asked = dst_want != SDL3VK_DST_READ_SNAPSHOT;
        if (s_interlock_asked) {
            const char *why = NULL;
            if (!have_interlock) {
                why = extensions_known ? "no VK_EXT_fragment_shader_interlock"
                                       : "device extensions could not be queried";
            } else {
                VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT il = {
                    .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT };
                VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
                                                 .pNext = &il };
                VkFormatProperties fp;
                vkGetPhysicalDeviceFeatures2(s_pdev, &f2);
                vkGetPhysicalDeviceFormatProperties(s_pdev, VK_FORMAT_R8G8B8A8_UNORM, &fp);
                /* Keep every queried prerequisite, not just the first log reason. */
                s_feature_support.pixel_interlock = il.fragmentShaderPixelInterlock != VK_FALSE;
                s_feature_support.fragment_stores_atomics = f2.features.fragmentStoresAndAtomics != VK_FALSE;
                s_feature_support.rgba8_storage =
                    (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) != 0;
                if (!il.fragmentShaderPixelInterlock) why = "no fragmentShaderPixelInterlock";
                else if (!f2.features.fragmentStoresAndAtomics) why = "no fragmentStoresAndAtomics";
                else if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT))
                    why = "no RGBA8 storage image";
            }
            if (!why) s_dst_read = SDL3VK_DST_READ_INTERLOCK;
            else if (dst_want == SDL3VK_DST_READ_INTERLOCK)
                fprintf(stderr, "sdl3vk: SR_GPU_DST_READ=interlock refused (%s); destination reads use "
                                "the snapshot\n", why);
        }
        fprintf(stderr, "sdl3vk: destination reads: %s\n",
                s_dst_read == SDL3VK_DST_READ_INTERLOCK ? "interlock" : "snapshot");
        s_dynamic_state = dynamic_state_wanted(have_dyn1, have_dyn3, have_driver);
        if (have_cache_control) {
            VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cc = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT };
            VkPhysicalDeviceFeatures2 f2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &cc };
            vkGetPhysicalDeviceFeatures2(s_pdev, &f2);
            s_cache_control = cc.pipelineCreationCacheControl == VK_TRUE;
        }
        if (have) {
            VkPhysicalDeviceFloatControlsPropertiesKHR fc = {
                .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES_KHR };
            VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2,
                                               .pNext = &fc };
            vkGetPhysicalDeviceProperties2(s_pdev, &p2);
            s_denorm_preserve_f32 = fc.shaderDenormPreserveFloat32 == VK_TRUE;
            s_feature_support.denorm_preserve_f32 = s_denorm_preserve_f32 != 0;
        }
    }
    const char *dev_ext[10] = { VK_KHR_SWAPCHAIN_EXTENSION_NAME };
    uint32_t dev_ext_n = 1u;
    if (s_portability_subset) dev_ext[dev_ext_n++] = "VK_KHR_portability_subset";
    if (s_denorm_preserve_f32) dev_ext[dev_ext_n++] = VK_KHR_SHADER_FLOAT_CONTROLS_EXTENSION_NAME;
    if (s_dst_read == SDL3VK_DST_READ_INTERLOCK)
        dev_ext[dev_ext_n++] = VK_EXT_FRAGMENT_SHADER_INTERLOCK_EXTENSION_NAME;
    if (s_present_ids) {
        dev_ext[dev_ext_n++] = VK_KHR_PRESENT_ID_EXTENSION_NAME;
        dev_ext[dev_ext_n++] = VK_KHR_PRESENT_WAIT_EXTENSION_NAME;
    }
    if (s_hdr_metadata) dev_ext[dev_ext_n++] = VK_EXT_HDR_METADATA_EXTENSION_NAME;
    if (s_dynamic_state) dev_ext[dev_ext_n++] = VK_EXT_EXTENDED_DYNAMIC_STATE_EXTENSION_NAME;
    if (s_dynamic_state == 2) dev_ext[dev_ext_n++] = VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME;
    if (s_cache_control) dev_ext[dev_ext_n++] = VK_EXT_PIPELINE_CREATION_CACHE_CONTROL_EXTENSION_NAME;
    VkDeviceCreateInfo dci = { .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = dev_ext_n;
    dci.ppEnabledExtensionNames = dev_ext;
    /* Ace Mode's texture filtering (ace.h) is the only Ace device feature, asked for only in an
     * Ace run that wants it. The other device features are the interlock path's (below), in every
     * run where the device has them (docs/ENHANCEMENT_CONTRACT.md section 10.2); on the snapshot
     * path an authentic run creates the device with no features. A device without filtering, or
     * with less than 2x, runs without it and the run says why; a lower maximum clamps the level. */
    VkPhysicalDeviceFeatures ace_features = {0};
    if (g_ace_on && ace_effective()->af > 0) {
        VkPhysicalDeviceFeatures have;
        VkPhysicalDeviceProperties pp;
        s_requested_af = ace_effective()->af;
        vkGetPhysicalDeviceFeatures(s_pdev, &have);
        vkGetPhysicalDeviceProperties(s_pdev, &pp);
        s_feature_support.sampler_anisotropy = have.samplerAnisotropy != VK_FALSE;
        s_feature_support.max_sampler_anisotropy = pp.limits.maxSamplerAnisotropy;
        if (have.samplerAnisotropy && pp.limits.maxSamplerAnisotropy >= 2.0f) {
            int device_max = pp.limits.maxSamplerAnisotropy >= 16.0f ? 16
                           : pp.limits.maxSamplerAnisotropy >= 8.0f ? 8
                           : pp.limits.maxSamplerAnisotropy >= 4.0f ? 4 : 2;
            ace_features.samplerAnisotropy = VK_TRUE;
            dci.pEnabledFeatures = &ace_features;
            ace_set_af_effective(device_max < ace_effective()->af ? device_max : ace_effective()->af, NULL);
        } else {
            ace_set_af_effective(0, "this GPU has no anisotropic filtering");
        }
    }
    /* The interlock path's features go in one VkPhysicalDeviceFeatures2 chain with Ace's. The
     * snapshot path keeps the form above: pEnabledFeatures or nothing, and no chain. */
    VkPhysicalDeviceFragmentShaderInterlockFeaturesEXT il_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_INTERLOCK_FEATURES_EXT };
    VkPhysicalDeviceFeatures2 f2_on = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    if (s_dst_read == SDL3VK_DST_READ_INTERLOCK) {
        il_on.fragmentShaderPixelInterlock = VK_TRUE;
        f2_on.features = ace_features;
        f2_on.features.fragmentStoresAndAtomics = VK_TRUE;
        f2_on.pNext = &il_on;
        dci.pNext = &f2_on;
        dci.pEnabledFeatures = NULL;
    }
    VkPhysicalDevicePresentIdFeaturesKHR present_id_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR, .presentId = VK_TRUE };
    VkPhysicalDevicePresentWaitFeaturesKHR present_wait_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR, .pNext = &present_id_on,
        .presentWait = VK_TRUE };
    if (s_present_ids) {
        present_id_on.pNext = (void *)dci.pNext;
        dci.pNext = &present_wait_on;
    }
    VkPhysicalDeviceExtendedDynamicStateFeaturesEXT dyn1_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_FEATURES_EXT,
        .extendedDynamicState = VK_TRUE };
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT dyn3_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT, .pNext = &dyn1_on,
        .extendedDynamicState3ColorBlendEnable = VK_TRUE, .extendedDynamicState3ColorBlendEquation = VK_TRUE,
        .extendedDynamicState3ColorWriteMask = VK_TRUE };
    if (s_dynamic_state) {
        dyn1_on.pNext = (void *)dci.pNext;
        dci.pNext = s_dynamic_state == 2 ? (void *)&dyn3_on : (void *)&dyn1_on;
    }
    VkPhysicalDevicePipelineCreationCacheControlFeaturesEXT cache_control_on = {
        .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES_EXT,
        .pipelineCreationCacheControl = VK_TRUE };
    if (s_cache_control) {
        cache_control_on.pNext = (void *)dci.pNext;
        dci.pNext = &cache_control_on;
    }
    s_dev_extensions = dci.enabledExtensionCount;
    s_dev_features = dci.pEnabledFeatures != NULL;
    s_dev_features2 = 0;
    for (const VkBaseInStructure *s = (const VkBaseInStructure *)dci.pNext; s; s = s->pNext) s_dev_features2++;
    INIT_VK(vkCreateDevice(s_pdev, &dci, NULL, &s_dev));
    vkGetDeviceQueue(s_dev, s_qfam, 0, &s_queue);
    if (s_present_ids) {
        s_wait_for_present = (PFN_vkWaitForPresentKHR)vkGetDeviceProcAddr(s_dev, "vkWaitForPresentKHR");
        if (!s_wait_for_present && s_latency_path == SDL3VK_LATENCY_PRESENT_WAIT)
            s_latency_path = SDL3VK_LATENCY_UNAVAILABLE;
    }
    if (s_hdr_metadata)
        s_set_hdr_metadata = (PFN_vkSetHdrMetadataEXT)vkGetDeviceProcAddr(s_dev, "vkSetHdrMetadataEXT");
    shown_start();

    VkCommandPoolCreateInfo cpi = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    cpi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cpi.queueFamilyIndex = s_qfam;
    INIT_VK(vkCreateCommandPool(s_dev, &cpi, NULL, &s_pool));
    VkCommandBufferAllocateInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    cbi.commandPool = s_pool;
    cbi.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbi.commandBufferCount = 1;
    INIT_VK(vkAllocateCommandBuffers(s_dev, &cbi, &s_cmd));

    VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    INIT_VK(vkCreateFence(s_dev, &fci, NULL, &s_fence));
    {
        if (sr_perf_gpu_timestamps_requested()) {
            uint32_t nq = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(s_pdev, &nq, NULL);
            VkQueueFamilyProperties qf[16];
            if (nq > 16u) nq = 16u;
            vkGetPhysicalDeviceQueueFamilyProperties(s_pdev, &nq, qf);
            uint32_t bits = s_qfam < nq ? qf[s_qfam].timestampValidBits : 0u;
            VkPhysicalDeviceProperties tp;
            vkGetPhysicalDeviceProperties(s_pdev, &tp);
            VkQueryPoolCreateInfo qpc = { .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO };
            qpc.queryType = VK_QUERY_TYPE_TIMESTAMP;
            qpc.queryCount = PRESENT_FRAMES * 2u;
            if (bits && tp.limits.timestampPeriod > 0.0f &&
                vkCreateQueryPool(s_dev, &qpc, NULL, &s_pts_pool) == VK_SUCCESS) {
                s_pts_period_ns = (double)tp.limits.timestampPeriod;
                s_pts_mask = bits >= 64u ? ~0ull : ((1ull << bits) - 1ull);
            } else {
                s_pts_pool = VK_NULL_HANDLE;
            }
        }
    }
    VkSemaphoreCreateInfo sci2 = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    /* Per-frame command/sync/upload resources.  No resource is reused before its fence. */
    for(int i=0;i<PRESENT_FRAMES;i++){
        PresentFrame *f=&s_frame[i];
        cbi.commandBufferCount=1;
        INIT_VK(vkAllocateCommandBuffers(s_dev,&cbi,&f->cmd));
        INIT_VK(vkCreateFence(s_dev,&fci,NULL,&f->fence));
        INIT_VK(vkCreateSemaphore(s_dev,&sci2,NULL,&f->sem_acq));

        VkBufferCreateInfo bci={.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bci.size=SDL3VK_UPLOAD_MAX_W*PSP_H*4;bci.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        INIT_VK(vkCreateBuffer(s_dev,&bci,NULL,&f->staging));
        VkMemoryRequirements mr;vkGetBufferMemoryRequirements(s_dev,f->staging,&mr);
        VkMemoryAllocateInfo mai={.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        mai.allocationSize=mr.size;
        mai.memoryTypeIndex=find_mem_type(mr.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        INIT_VK(vkAllocateMemory(s_dev,&mai,NULL,&f->staging_mem));
        INIT_VK(vkBindBufferMemory(s_dev,f->staging,f->staging_mem,0));
        INIT_VK(vkMapMemory(s_dev,f->staging_mem,0,VK_WHOLE_SIZE,0,&f->staging_map));

        VkBufferCreateInfo hbci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        hbci.size = HUD_STAGING_BYTES;
        hbci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        INIT_VK(vkCreateBuffer(s_dev, &hbci, NULL, &f->hud_staging));
        VkMemoryRequirements hmr;
        vkGetBufferMemoryRequirements(s_dev, f->hud_staging, &hmr);
        VkMemoryAllocateInfo hmai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
        hmai.allocationSize = hmr.size;
        /* Coherent, as f->staging: nothing flushes the HUD bytes copied into it. Vulkan
         * guarantees a buffer such a type. */
        hmai.memoryTypeIndex = find_mem_type(hmr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        INIT_VK(vkAllocateMemory(s_dev, &hmai, NULL, &f->hud_staging_mem));
        INIT_VK(vkBindBufferMemory(s_dev, f->hud_staging, f->hud_staging_mem, 0));
        INIT_VK(vkMapMemory(s_dev, f->hud_staging_mem, 0, VK_WHOLE_SIZE, 0, &f->hud_staging_map));

        VkImageCreateInfo imi={.sType=VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        imi.imageType=VK_IMAGE_TYPE_2D;imi.format=VK_FORMAT_B8G8R8A8_UNORM;
        imi.extent.width=SDL3VK_UPLOAD_MAX_W;imi.extent.height=PSP_H;imi.extent.depth=1;
        imi.mipLevels=1;imi.arrayLayers=1;imi.samples=VK_SAMPLE_COUNT_1_BIT;
        imi.tiling=VK_IMAGE_TILING_OPTIMAL;
        imi.usage=VK_IMAGE_USAGE_TRANSFER_DST_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
        imi.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
        INIT_VK(vkCreateImage(s_dev,&imi,NULL,&f->fbimg));
        vkGetImageMemoryRequirements(s_dev,f->fbimg,&mr);
        mai.allocationSize=mr.size;
        mai.memoryTypeIndex=find_mem_type(mr.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        INIT_VK(vkAllocateMemory(s_dev,&mai,NULL,&f->fbimg_mem));
        INIT_VK(vkBindImageMemory(s_dev,f->fbimg,f->fbimg_mem,0));
    }

    if (s_restarting) {
        /* A window that is minimized, or whose surface went again, has no swapchain now: the
         * next present makes it (surface_ready). */
        INIT_OK(surface_ready() >= 0, "sdl3vk: no swapchain for the window\n");
    } else {
        s_swapchain_in_init = 1;
        INIT_OK(create_start_swapchain(), "sdl3vk: no swapchain for the new window\n");
        s_swapchain_in_init = 0;
    }
    return 1;

fail:
    s_swapchain_in_init = 0;
    return 0;
}

int sdl3vk_init(const char *title) {
    s_start_closed = 0;
    s_init_steps = 0;
    s_init_found_device = 0;
    sdl3vk_set_app_identity();
    /* Android (#3220): Back is the game's pause, not the end of the run. Untrapped, a Back that
     * reaches SDL's onBackPressed lets the system finish TitleActivity, and the game ends
     * unsaved. Only Android reads this hint. */
    (void)SDL_SetHint(SDL_HINT_ANDROID_TRAP_BACK_BUTTON, "1");
    INIT_OK(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD), "sdl3vk: SDL_Init failed: %s\n", SDL_GetError());
    s_sdl_subsystems = 1;
    /* SR_WINDOW_HIDDEN=1: the same presenter (Vulkan swapchain, keyboard, frame capture) with
     * a window nobody sees, for headless routes. It is never raised or put in front. */
    const char *hidden_env = getenv("SR_WINDOW_HIDDEN");
    s_window_hidden = hidden_env && hidden_env[0] && strcmp(hidden_env, "0") != 0;
    INIT_OK((s_win = create_start_window(title)) != NULL,
            "sdl3vk: SDL_CreateWindow failed: %s\n", SDL_GetError());
    s_hdr_window_display = SDL_GetDisplayForWindow(s_win);
    sdl3vk_apply_window_mode();
    if (!vulkan_start()) goto fail;
    {
        const char *scaling = getenv("SR_PRESENT_SCALING");
        s_scaling = sdl3vk_parse_present_scaling(scaling);
        if (s_scaling < 0) {
            fprintf(stderr, "sdl3vk: unknown SR_PRESENT_SCALING '%s' (sharp, integer or bilinear); "
                            "using sharp\n", scaling);
            s_scaling = SDL3VK_SCALING_SHARP;
        }
    }

    /* The launcher always says, so a run it starts is a developer run only when its setting
     * is on; a run started by hand is one when SR_DEVELOPER_MODE is set and not 0. */
    const char *developer_env = getenv("SR_DEVELOPER_MODE");
    s_developer = developer_env && developer_env[0] && strcmp(developer_env, "0") != 0;
    const char *hud_env = getenv("SR_HUD");
    if (hud_env && hud_env[0] && strcmp(hud_env, "0") != 0) {
        sdl3vk_hud_set_enabled(1);
    }
    touch_apply_setting();
    focus_pause_apply_setting();

    sdl3vk_init_input_profile();
    /* A scripted run reads no file of the player's, as with the input profile. */
    char mappings[NK_MAX_PATH];
    if (!nk_input_profile_padscript_active() && nk_pad_mappings_path(mappings, sizeof(mappings)) == NK_OK)
        (void)pad_mappings_load(mappings);
    pad_rescan(0);
    touch_pad_follow_pad();
#ifdef SDL_PLATFORM_ANDROID
    sdl3vk_set_play_paused(0);
#endif
    fprintf(stderr, "sdl3vk: init ok (%ux%u swapchain, fmt %d, gamepad=%s)\n",
            s_swap_ext.width, s_swap_ext.height, (int)s_swap_fmt, s_pad ? "yes" : "no");
    return 1;

fail:
    /* Release exactly what the steps above created, in reverse order, so a caller that falls
     * back to another presenter (gui_init's GDI window) holds no SDL or Vulkan object. */
    sdl3vk_shutdown();
    return 0;
}
#undef INIT_OK
#undef INIT_VK

bool sdl3vk_raise_window(void) {
    if (!s_win || s_window_hidden) return false;

    bool raised = SDL_RaiseWindow(s_win);
    if (!raised) {
        fprintf(stderr, "sdl3vk: SDL_RaiseWindow failed: %s\n", SDL_GetError());
    }
#ifdef _WIN32
    SDL_PropertiesID properties = SDL_GetWindowProperties(s_win);
    HWND window = (HWND)SDL_GetPointerProperty(
        properties, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
    if (!window) {
        fprintf(stderr, "sdl3vk: SDL did not expose the Win32 game window handle\n");
        raised = false;
    } else if (!SetForegroundWindow(window)) {
        fprintf(stderr, "sdl3vk: Win32 refused foreground activation for the game window\n");
        raised = false;
    }
#endif
    return raised;
}

/* ---- input -------------------------------------------------------------------------- */

/* The profile's host enums index SDL's arrays directly; keep them numerically identical. */
_Static_assert((int)SDL_GAMEPAD_BUTTON_SOUTH == (int)NK_HOST_BUTTON_SOUTH, "host button enum drift: SOUTH");
_Static_assert((int)SDL_GAMEPAD_BUTTON_EAST == (int)NK_HOST_BUTTON_EAST, "host button enum drift: EAST");
_Static_assert((int)SDL_GAMEPAD_BUTTON_WEST == (int)NK_HOST_BUTTON_WEST, "host button enum drift: WEST");
_Static_assert((int)SDL_GAMEPAD_BUTTON_NORTH == (int)NK_HOST_BUTTON_NORTH, "host button enum drift: NORTH");
_Static_assert((int)SDL_GAMEPAD_BUTTON_BACK == (int)NK_HOST_BUTTON_BACK, "host button enum drift: BACK");
_Static_assert((int)SDL_GAMEPAD_BUTTON_GUIDE == (int)NK_HOST_BUTTON_GUIDE, "host button enum drift: GUIDE");
_Static_assert((int)SDL_GAMEPAD_BUTTON_START == (int)NK_HOST_BUTTON_START, "host button enum drift: START");
_Static_assert((int)SDL_GAMEPAD_BUTTON_LEFT_STICK == (int)NK_HOST_BUTTON_LEFT_STICK, "host button enum drift: LEFT_STICK");
_Static_assert((int)SDL_GAMEPAD_BUTTON_RIGHT_STICK == (int)NK_HOST_BUTTON_RIGHT_STICK, "host button enum drift: RIGHT_STICK");
_Static_assert((int)SDL_GAMEPAD_BUTTON_LEFT_SHOULDER == (int)NK_HOST_BUTTON_LEFT_SHOULDER, "host button enum drift: LEFT_SHOULDER");
_Static_assert((int)SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER == (int)NK_HOST_BUTTON_RIGHT_SHOULDER, "host button enum drift: RIGHT_SHOULDER");
_Static_assert((int)SDL_GAMEPAD_BUTTON_DPAD_UP == (int)NK_HOST_BUTTON_DPAD_UP, "host button enum drift: DPAD_UP");
_Static_assert((int)SDL_GAMEPAD_BUTTON_DPAD_DOWN == (int)NK_HOST_BUTTON_DPAD_DOWN, "host button enum drift: DPAD_DOWN");
_Static_assert((int)SDL_GAMEPAD_BUTTON_DPAD_LEFT == (int)NK_HOST_BUTTON_DPAD_LEFT, "host button enum drift: DPAD_LEFT");
_Static_assert((int)SDL_GAMEPAD_BUTTON_DPAD_RIGHT == (int)NK_HOST_BUTTON_DPAD_RIGHT, "host button enum drift: DPAD_RIGHT");
_Static_assert((int)SDL_GAMEPAD_BUTTON_MISC1 == (int)NK_HOST_BUTTON_MISC1, "host button enum drift: MISC1");
_Static_assert((int)SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1 == (int)NK_HOST_BUTTON_RIGHT_PADDLE1, "host button enum drift: RIGHT_PADDLE1");
_Static_assert((int)SDL_GAMEPAD_BUTTON_LEFT_PADDLE1 == (int)NK_HOST_BUTTON_LEFT_PADDLE1, "host button enum drift: LEFT_PADDLE1");
_Static_assert((int)SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2 == (int)NK_HOST_BUTTON_RIGHT_PADDLE2, "host button enum drift: RIGHT_PADDLE2");
_Static_assert((int)SDL_GAMEPAD_BUTTON_LEFT_PADDLE2 == (int)NK_HOST_BUTTON_LEFT_PADDLE2, "host button enum drift: LEFT_PADDLE2");
_Static_assert((int)SDL_GAMEPAD_BUTTON_TOUCHPAD == (int)NK_HOST_BUTTON_TOUCHPAD, "host button enum drift: TOUCHPAD");
_Static_assert((int)SDL_GAMEPAD_AXIS_LEFTX == (int)NK_HOST_AXIS_LEFTX, "host axis enum drift: LEFTX");
_Static_assert((int)SDL_GAMEPAD_AXIS_LEFTY == (int)NK_HOST_AXIS_LEFTY, "host axis enum drift: LEFTY");
_Static_assert((int)SDL_GAMEPAD_AXIS_RIGHTX == (int)NK_HOST_AXIS_RIGHTX, "host axis enum drift: RIGHTX");
_Static_assert((int)SDL_GAMEPAD_AXIS_RIGHTY == (int)NK_HOST_AXIS_RIGHTY, "host axis enum drift: RIGHTY");
_Static_assert((int)SDL_GAMEPAD_AXIS_LEFT_TRIGGER == (int)NK_HOST_AXIS_LEFT_TRIGGER, "host axis enum drift: LEFT_TRIGGER");
_Static_assert((int)SDL_GAMEPAD_AXIS_RIGHT_TRIGGER == (int)NK_HOST_AXIS_RIGHT_TRIGGER, "host axis enum drift: RIGHT_TRIGGER");

/* Profile key codes are USB HID keyboard usages, which SDL_Scancode shares; the input-profile
 * selftest checks every default key's name against its SDL scancode. */
_Static_assert((int)SDL_SCANCODE_A == 4, "SDL scancode drift from HID usage: A");
_Static_assert((int)SDL_SCANCODE_RETURN == 40, "SDL scancode drift from HID usage: RETURN");
_Static_assert((int)SDL_SCANCODE_UP == 82, "SDL scancode drift from HID usage: UP");
_Static_assert((int)SDL_SCANCODE_KP_0 == 98, "SDL scancode drift from HID usage: KP_0");
_Static_assert((int)SDL_SCANCODE_RALT == 230, "SDL scancode drift from HID usage: RALT");
/* The mouse buttons are profile keys past the keyboard's codes, in SDL's button order (#1791). */
_Static_assert((int)SDL_SCANCODE_COUNT <= NK_HOST_KEY_MOUSE_FIRST, "SDL scancodes reach the mouse keys");
_Static_assert(NK_HOST_KEY_MOUSE_LEFT - NK_HOST_KEY_MOUSE_FIRST == SDL_BUTTON_LEFT - 1, "mouse key drift: LEFT");
_Static_assert(NK_HOST_KEY_MOUSE_MIDDLE - NK_HOST_KEY_MOUSE_FIRST == SDL_BUTTON_MIDDLE - 1, "mouse key drift: MIDDLE");
_Static_assert(NK_HOST_KEY_MOUSE_RIGHT - NK_HOST_KEY_MOUSE_FIRST == SDL_BUTTON_RIGHT - 1, "mouse key drift: RIGHT");
_Static_assert(NK_HOST_KEY_MOUSE_X1 - NK_HOST_KEY_MOUSE_FIRST == SDL_BUTTON_X1 - 1, "mouse key drift: X1");
_Static_assert(NK_HOST_KEY_MOUSE_X2 - NK_HOST_KEY_MOUSE_FIRST == SDL_BUTTON_X2 - 1, "mouse key drift: X2");

/* Versioned host input profile state (#357). */
static NkInputProfile s_input_profile;
static bool s_input_profile_loaded;

static bool padscript_active(void) {
    return nk_input_profile_padscript_active();
}

void sdl3vk_reset_input_profile(void) {
    s_input_profile_loaded = false;
    nk_input_profile_init_default(&s_input_profile);
}

void sdl3vk_init_input_profile(void) {
    if (s_input_profile_loaded) return;
    s_input_profile_loaded = true;
    nk_input_profile_init_default(&s_input_profile);

    if (padscript_active()) {
        /* When SR_PADSCRIPT is active, the profile must not alter anything.
         * The deterministic scripted/oracle route has highest priority. */
        return;
    }

    char path_buf[2048] = {0};
    const char *target_path = NULL;
    if (nk_input_profile_resolve_path(path_buf, sizeof(path_buf)) == NK_OK) {
        target_path = path_buf;
    }

    if (target_path && target_path[0] && nk_platform_file_exists(target_path)) {
        char diag[NK_INPUT_DIAGNOSTIC_MAX_LEN] = {0};
        NkResult res = nk_input_profile_load(&s_input_profile, target_path, diag, sizeof(diag));
        if (res != NK_OK) {
            fprintf(stderr, "input_profile: %s\n", diag[0] ? diag : "unknown error");
            nk_input_profile_init_default(&s_input_profile);
        }
    }
}

const NkInputProfile *sdl3vk_get_input_profile(void) {
    if (!s_input_profile_loaded) {
        sdl3vk_init_input_profile();
    }
    return &s_input_profile;
}

void sdl3vk_map_gamepad(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT],
    uint32_t *out_buttons,
    uint8_t *out_lx,
    uint8_t *out_ly
) {
    NkInputProfile def_profile;
    const NkInputProfile *p = profile;
    if (!p) {
        nk_input_profile_init_default(&def_profile);
        p = &def_profile;
    }

    if (out_buttons) {
        *out_buttons = nk_input_profile_eval_buttons(p, host_buttons, host_axes);
    }
    if (out_lx || out_ly) {
        nk_input_profile_eval_analog(p, host_axes, out_lx, out_ly);
    }
}

/* Rendering can be slower than the host input event rate while translated code is still
 * unoptimised.  A complete press+release may therefore be queued between two presents; polling
 * SDL_GetKeyboardState()/SDL_GetGamepadButton() alone loses that edge.  Preserve button-down
 * events until the next published PSP sample, while the ordinary state polls continue to model
 * held buttons and axes. */
static uint32_t s_button_pulse;

/* Text entry for the in-window keyboard (sdl3vk.h). Gamepad button-down bits are kept apart
 * from s_button_pulse, which the guest's sample consumes, so both see every press. */
static uint32_t s_pad_pulse;
static int      s_text_claim;

/* Input is polled before the next present. Only publish caps from a frame the
 * presentation engine accepted. Ace paints in window pixels, the software
 * keyboard in the centre of the uploaded picture, before scaling or wings. */
static struct {
    OskHitMap hits;
    Sdl3VkPresentPlan plan;
    int width, height, upload_width;
    uint64_t generation;
} s_keyboard;

static int keyboard_cell_at(float x, float y) {
    if (!s_keyboard.width || s_keyboard.generation != s_swapchain_gen ||
        s_surface_lost || s_swapchain_resize_pending || !(x >= 0 && x < 1 && y >= 0 && y < 1)) return -1;
    double px = (double)x * s_keyboard.width;
    double py = (double)y * s_keyboard.height;
    if (s_keyboard.upload_width) {
        const Sdl3VkPresentPlan *p = &s_keyboard.plan;
        if (p->w <= 0 || p->h <= 0) return -1;
        px = (px - p->x) * s_keyboard.upload_width / p->w - (s_keyboard.upload_width - PSP_W) / 2;
        py = (py - p->y) * PSP_H / p->h;
    }
    return osk_hit_cell(&s_keyboard.hits, px, py);
}
static bool     s_text_composing;
/* Keyboard keys the on-screen keyboard has (sdl3vk.h, text entry): every key held while it
 * is open, and once it closes each key still held, until that key is let go or pressed anew.
 * The game sees none of them, so a key typed into the field, or the Enter that confirmed it,
 * never reaches the title as a held button or a pushed stick. */
static bool     s_text_keys[NK_HOST_KEY_MOUSE_FIRST];
/* Keyboard-state seam for the input selftests: it stands in SDL's own key array, which pushed
 * events do not change. NULL in production. */
static const bool *(*s_key_state_fn)(int *count) = NULL;

/* In-game pause (sdl3vk.h). The gate hides input from the game while the overlay has it and
 * after it lets go; the raw host state is kept for the moment the claim ends. */
static int            s_pause_request;
static Sdl3VkInputSink s_claim_sink;
static void          *s_claim_user;
static NkInputGate    s_gate;
static uint32_t       s_raw_buttons;
static uint8_t        s_raw_lx = 128, s_raw_ly = 128;
static uint32_t       s_claim_saved_pulse, s_claim_saved_pad_pulse;
static bool           s_claim_game_runs;   /* sdl3vk_claim_over_running_game */
/* Mouse aiming (#1791): the movement since the last poll, kept as floats so a slow drag
 * that SDL reports in fractions of a count is not lost, and what carries between polls. */
static float          s_mouse_fx, s_mouse_fy;
static NkAimState     s_aim_state;
static bool           s_mouse_captured;
/* The second stick's buttons (#1791): what the controller's stick and the mouse hold, the pad the
 * stick is of, and the buttons of the last poll, so a new one is also a pulse. */
static NkSecondStickState s_second_stick, s_second_mouse;
static SDL_JoystickID s_second_pad;
static uint32_t       s_second_buttons;
/* The window lost the focus and did not get it back: the pointer is not the game's, and a mouse
 * that only passes over the window aims at nothing. */
static bool           s_window_unfocused;
/* Pause in background (#5865, SR_PAUSE_IN_BACKGROUND). SDL reports a focus loss for a volume
 * popup or a window that opens and closes too, so a loss counts only once it has lasted
 * FOCUS_LEFT_NS and the focus is still in no window of this process. The wait starts when the poll
 * sees the loss, not at the event's own time: after a dialog that blocked this thread the window
 * gets its focus back a little later. Each loss asks once; the next needs the focus back first. */
#define FOCUS_LEFT_NS 400000000ull
typedef enum FocusPause {
    FOCUS_PAUSE_IDLE = 0,   /* never had the focus, or this loss is dealt with */
    FOCUS_PAUSE_HERE,       /* the window has the focus */
    FOCUS_PAUSE_WAITING,    /* lost at s_focus_lost_ns; may still be a short loss */
    FOCUS_PAUSE_ASKED       /* the pause was asked for; the player is still away */
} FocusPause;
static bool           s_focus_pause_on;
static FocusPause     s_focus_pause;
static uint64_t       s_focus_lost_ns;
static uint64_t focus_clock_ns_default(void) { return SDL_GetTicksNS(); }
static bool focus_is_ours_default(void) { return SDL_GetKeyboardFocus() != NULL; }
/* Test seams: the clock, and whether a window of this process has the focus now. */
static uint64_t     (*s_focus_clock_ns)(void) = focus_clock_ns_default;
static bool         (*s_focus_is_ours)(void) = focus_is_ours_default;
/* The mouse buttons the game has seen pressed (#1791), one bit per NK_HOST_KEY_MOUSE_* key:
 * set by a press the game had the input for, cleared by its release (wherever it went) and by
 * a focus loss, so a click made for a menu or the overlay is never held for the game, and no
 * button stays down while the window is away. */
static uint32_t       s_mouse_held;
#define KEY_QUEUE_CAP 64
static Sdl3VkKeyEvent s_key_queue[KEY_QUEUE_CAP];
static int            s_key_head, s_key_count;

static void key_queue_push(int key, uint32_t codepoint) {
    if (s_key_count == KEY_QUEUE_CAP) return;          /* a full queue drops the newest */
    int tail = (s_key_head + s_key_count) % KEY_QUEUE_CAP;
    s_key_queue[tail].key = key;
    s_key_queue[tail].codepoint = codepoint;
    s_key_queue[tail].field = key == SDL3VK_KEY_CELL ? s_keyboard.hits.field : 0;
    s_key_count++;
}

/* Whether the system's screen keyboard is up (#4003): SDL's SHOWN and HIDDEN events, which
 * Android sends as its soft keyboard comes and goes. A desktop has none. */
static int            s_screen_keyboard_shown;

static int screen_keyboard_shown(void) {
    return s_screen_keyboard_shown || (s_win && SDL_ScreenKeyboardShown(s_win));
}

/* The editing keys the keyboard uses. Auto-repeat is kept for the movement and backspace
 * keys, as on a real keyboard. The text has no caret, so Delete is Backspace. The on-screen
 * keyboard decides what a physical Enter does (osk_overlay.h); the system screen keyboard's Enter
 * (Android's soft keyboard sends its Enter or Done as SDLK_RETURN) is that keyboard's "finished",
 * so it is DONE (#4003): a touch-only player has no other way to answer, and the grid's own OK
 * row is under it. */
static int text_entry_key(SDL_Keycode k, int screen_keyboard, int *repeats) {
    *repeats = 0;
    switch (k) {
    case SDLK_UP:        *repeats = 1; return SDL3VK_KEY_UP;
    case SDLK_DOWN:      *repeats = 1; return SDL3VK_KEY_DOWN;
    case SDLK_LEFT:      *repeats = 1; return SDL3VK_KEY_LEFT;
    case SDLK_RIGHT:     *repeats = 1; return SDL3VK_KEY_RIGHT;
    case SDLK_HOME:      return SDL3VK_KEY_HOME;
    case SDLK_END:       return SDL3VK_KEY_END;
    case SDLK_BACKSPACE:
    case SDLK_DELETE:    *repeats = 1; return SDL3VK_KEY_BACKSPACE;
    case SDLK_RETURN:
    case SDLK_KP_ENTER:  return screen_keyboard ? SDL3VK_KEY_DONE : SDL3VK_KEY_ENTER;
    case SDLK_ESCAPE:    return SDL3VK_KEY_ESCAPE;
    case SDLK_TAB:       return SDL3VK_KEY_TAB;
    default:             return SDL3VK_KEY_NONE;
    }
}

/* Queue each Unicode character of a UTF-8 text event. Malformed bytes are skipped: a stray
 * continuation byte, a sequence cut short (the byte that cut it is read on its own), an
 * overlong form, a surrogate and a value past U+10FFFF queue nothing. */
static void queue_text_utf8(const char *s) {
    static const uint32_t min_cp[4] = { 0x0u, 0x80u, 0x800u, 0x10000u };
    const unsigned char *p = (const unsigned char *)s;
    while (*p) {
        uint32_t cp;
        int extra;
        if (*p < 0x80)                 { cp = *p++; extra = 0; }
        else if ((*p & 0xE0) == 0xC0)  { cp = *p++ & 0x1Fu; extra = 1; }
        else if ((*p & 0xF0) == 0xE0)  { cp = *p++ & 0x0Fu; extra = 2; }
        else if ((*p & 0xF8) == 0xF0)  { cp = *p++ & 0x07u; extra = 3; }
        else                           { p++; continue; }
        int got = 0;
        while (got < extra && (*p & 0xC0) == 0x80) { cp = (cp << 6) | (*p++ & 0x3Fu); got++; }
        if (got < extra || cp < min_cp[extra] || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu))
            continue;
        key_queue_push(SDL3VK_KEY_TEXT, cp);
    }
}

uint32_t sdl3vk_map_keyboard(const NkInputProfile *profile, const bool *key_state, int key_count) {
    NkInputProfile def_profile;
    const NkInputProfile *p = profile;
    if (!p) {
        nk_input_profile_init_default(&def_profile);
        p = &def_profile;
    }
    return nk_input_profile_eval_keys(p, key_state, key_count);
}

uint32_t sdl3vk_map_key(const NkInputProfile *profile, int scancode) {
    NkInputProfile def_profile;
    const NkInputProfile *p = profile;
    if (!p) {
        nk_input_profile_init_default(&def_profile);
        p = &def_profile;
    }
    return nk_input_profile_key_buttons(p, scancode);
}

static uint32_t keyboard_button(SDL_Scancode sc) {
    const NkInputProfile *prof = padscript_active() ? NULL : sdl3vk_get_input_profile();
    return sdl3vk_map_key(prof, (int)sc);
}

/* Match the OSK's pad actions. */
static void queue_osk_buttons(uint32_t buttons, bool repeat) {
    static const struct { uint32_t bit; int key; bool repeats; } map[] = {
        { NK_PSP_BTN_UP_BIT,       SDL3VK_KEY_UP,     true },
        { NK_PSP_BTN_DOWN_BIT,     SDL3VK_KEY_DOWN,   true },
        { NK_PSP_BTN_LEFT_BIT,     SDL3VK_KEY_LEFT,   true },
        { NK_PSP_BTN_RIGHT_BIT,    SDL3VK_KEY_RIGHT,  true },
        { NK_PSP_BTN_CROSS_BIT,    SDL3VK_KEY_SELECT, false },
        { NK_PSP_BTN_CIRCLE_BIT,   SDL3VK_KEY_ESCAPE, false },
        { NK_PSP_BTN_START_BIT,    SDL3VK_KEY_TAB,    false },
        { NK_PSP_BTN_LTRIGGER_BIT, SDL3VK_KEY_CASE,   false },
        { NK_PSP_BTN_RTRIGGER_BIT, SDL3VK_KEY_CASE,   false },
    };
    for (size_t i = 0; i < sizeof map / sizeof map[0]; i++) {
        if ((buttons & map[i].bit) && (!repeat || map[i].repeats))
            key_queue_push(map[i].key, 0);
    }
}

/* Whether a key is one that types a letter, a digit or a sign, so that its text event says what it
 * does. The writing block counts by its place: a dead key, and a key whose character needs AltGr,
 * may have no printable key code. The keypad's digits and point type with Num Lock on; with Shift
 * the platform decides (X11 swaps the two meanings), so they are left to their text then too. */
static bool osk_key_types(const SDL_KeyboardEvent *key) {
    const SDL_Scancode sc = key->scancode;
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_PERIOD)
        return (key->mod & (SDL_KMOD_NUM | SDL_KMOD_SHIFT)) != 0;
    return (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_0) ||
           (sc >= SDL_SCANCODE_SPACE && sc <= SDL_SCANCODE_SLASH) ||
           (sc >= SDL_SCANCODE_KP_DIVIDE && sc <= SDL_SCANCODE_KP_PLUS) ||
           sc == SDL_SCANCODE_NONUSBACKSLASH || sc == SDL_SCANCODE_INTERNATIONAL1 ||
           sc == SDL_SCANCODE_INTERNATIONAL3 || sc == SDL_SCANCODE_KP_EQUALS ||
           sc == SDL_SCANCODE_KP_COMMA ||
           (key->key >= 0x20 && key->key != SDLK_DELETE && key->key <= 0x10FFFF);
}

/* The buttons a key that types nothing may press. Shift and the lock keys are pressed on the way
 * to a character, and a keypad digit without Num Lock is easily meant as one: none of them ends
 * the entry, and Shift or a lock adds no highlighted key to the name either. */
static uint32_t osk_key_buttons(SDL_Scancode sc) {
    uint32_t refused = 0;
    if (sc == SDL_SCANCODE_LSHIFT || sc == SDL_SCANCODE_RSHIFT || sc == SDL_SCANCODE_CAPSLOCK ||
        sc == SDL_SCANCODE_NUMLOCKCLEAR)
        refused = NK_PSP_BTN_CIRCLE_BIT | NK_PSP_BTN_START_BIT | NK_PSP_BTN_CROSS_BIT;
    else if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_PERIOD)
        refused = NK_PSP_BTN_CIRCLE_BIT | NK_PSP_BTN_START_BIT;
    return keyboard_button(sc) & ~refused;
}

/* Modifiers under which a key types or edits instead of acting (paste, AltGr, menu keys). */
#define OSK_TYPING_MODS (SDL_KMOD_CTRL | SDL_KMOD_GUI | SDL_KMOD_ALT | SDL_KMOD_MODE)

/* The keys that were down as the on-screen keyboard opened, each until it is let go or pressed
 * anew: the press was the game's, so its auto-repeat neither types nor moves. Every SDL path sends
 * a repeat's text after its key-down, on Android possibly some polls later; s_osk_held_text is set
 * between the two. */
static bool s_osk_held[NK_HOST_KEY_MOUSE_FIRST];
static bool s_osk_held_text;

static void osk_key_reset(void) {
    memset(s_osk_held, 0, sizeof s_osk_held);
    s_osk_held_text = false;
    s_text_composing = false;
}

static void osk_hold_open_keys(void) {
    int count = 0;
    const bool *down = s_key_state_fn ? s_key_state_fn(&count) : SDL_GetKeyboardState(&count);
    for (int i = 0; down && i < count && i < NK_HOST_KEY_MOUSE_FIRST; i++) s_osk_held[i] = down[i];
}

/* A key-down while the on-screen keyboard is open (#4234, #5932). A key that types is left to its
 * text event, whatever button the profile gives it, so one press never both types and acts. The
 * editing keys keep their meaning in every profile. Any other key presses its button. Returns true
 * when the key is done with. */
static bool osk_key_down(const SDL_KeyboardEvent *key) {
    const int sc = (int)key->scancode;
    int repeats;
    s_osk_held_text = false;
    if (sc >= 0 && sc < NK_HOST_KEY_MOUSE_FIRST && s_osk_held[sc]) {
        if (key->repeat) {
            s_osk_held_text = osk_key_types(key);
            return true;
        }
        s_osk_held[sc] = false;
    }
    const int editing = text_entry_key(key->key, screen_keyboard_shown(), &repeats);
    /* While an input method composes, Enter, Esc and Tab are the composition's: they do not end
     * the entry. */
    if (s_text_composing)
        return editing == SDL3VK_KEY_ENTER || editing == SDL3VK_KEY_ESCAPE || editing == SDL3VK_KEY_TAB;
    /* A key SDL makes up for a soft keyboard's character carries raw 0
     * (SDL_SendKeyboardUnicodeKey); it types or edits, and presses nothing. */
    if (editing != SDL3VK_KEY_NONE || key->raw == 0 || (key->mod & OSK_TYPING_MODS) || osk_key_types(key))
        return false;
    if (!keyboard_button(key->scancode)) return false;
    queue_osk_buttons(osk_key_buttons(key->scancode), key->repeat);
    return true;        /* a button the keyboard has no use for still owns its key */
}

static uint32_t gamepad_button(Uint8 button) {
    if (button >= NK_HOST_BUTTON_COUNT) return 0;
    bool host_buttons[NK_HOST_BUTTON_COUNT] = {false};
    int16_t host_axes[NK_HOST_AXIS_COUNT] = {0};
    host_buttons[button] = true;
    uint32_t psp_btn = 0;
    const NkInputProfile *prof = padscript_active() ? NULL : sdl3vk_get_input_profile();
    sdl3vk_map_gamepad(prof, host_buttons, host_axes, &psp_btn, NULL, NULL);
    return psp_btn;
}

/* Mouse aiming works in counts per reference poll of 1/60 s (NK_AIM_FULL_DEFLECTION_COUNTS),
 * but the host polls whenever the game reads its input or presents a frame, so the movement is
 * scaled by the time since the last measurement: the same hand speed gives the same nub whatever
 * the frame rate, and a frame hitch does not saturate it. */
#define AIM_REFERENCE_POLL_NS 16666667ull
/* The least time one measurement covers. A game may read the input again a few milliseconds after
 * the last read, and a mouse that reports 125 times a second has nothing new for 8 ms: taken for
 * rest, that read let go in the middle of a movement. 12.5 ms hold at least one report of such a
 * mouse, a late one too, and are less than a frame at 60 Hz with 4 ms to spare, so there every
 * frame is measured, and a mouse that stops lets go as soon as before. At 120 Hz it is every
 * second frame, not one frame and the second read of the next, which held one report in one
 * measurement and two in the other. In fast forward several frames share a measurement. */
#define AIM_MIN_SPAN_NS 12500000ull
_Static_assert(AIM_MIN_SPAN_NS <= AIM_REFERENCE_POLL_NS, "the first poll after a reset is measured");
#define AIM_STALL_NS 250000000ull        /* a longer gap is a stall, not a hand movement */

static uint64_t aim_clock_ns_default(void) { return SDL_GetTicksNS(); }
/* Test seams: the clock, and the call that grabs or frees the pointer. */
static uint64_t (*s_aim_clock_ns)(void) = aim_clock_ns_default;
typedef struct AimRelativeCall { bool want, done; } AimRelativeCall;
static void aim_relative_mode_on_this_stack(void *arg) {
    AimRelativeCall *call = (AimRelativeCall *)arg;
    call->done = SDL_SetWindowRelativeMouseMode(s_win, call->want);
}
/* Android grabs the pointer through Java: the thread stack, as in poll_input. */
static bool aim_relative_mode_default(bool want) {
    if (!s_win || s_window_hidden) return false;   /* headless runs never grab the pointer */
    AimRelativeCall call = {want, false};
    sr_coro_call_on_thread_stack(aim_relative_mode_on_this_stack, &call);
    return call.done;
}
static bool (*s_aim_relative_mode)(bool) = aim_relative_mode_default;
static uint64_t s_aim_last_ns;                    /* the last measurement; 0 = none yet */
static uint8_t  s_aim_x = 128, s_aim_y = 128;     /* the nub it gave, 128 = the mouse was still */
static float    s_aim_rem_x, s_aim_rem_y;         /* scaled fractions kept for the next poll */

/* Scale the raw movement to counts per reference poll and hand over the whole counts; the
 * fraction stays for the next poll. `scale` is reference period / elapsed. */
static int32_t aim_take_counts(float *raw, float *rem, float scale) {
    const float scaled = *raw * scale + *rem;
    const float whole = truncf(scaled);
    *raw = 0.0f;
    *rem = scaled - whole;
    if (whole > 2147483000.0f) return INT32_MAX;
    if (whole < -2147483000.0f) return INT32_MIN;
    return (int32_t)whole;
}

/* Nothing the mouse did earlier may reach the game later: a focus change, an overlay claim
 * or a profile that turns aiming off all start the next poll from rest. */
static void aim_reset(void) {
    s_mouse_fx = s_mouse_fy = 0.0f;
    s_aim_rem_x = s_aim_rem_y = 0.0f;
    s_aim_last_ns = 0;
    s_aim_x = s_aim_y = 128;
    nk_aim_state_reset(&s_aim_state);
}

/* The window grabs the pointer while aiming is on and the game has the input, and gives it
 * back as soon as either stops. The flag follows what the window really did, so a request
 * that could not be applied (no window, hidden window) is asked again next poll instead of
 * being remembered as done. */
static void aim_set_capture(bool want) {
    if (want == s_mouse_captured) return;
    if (s_aim_relative_mode(want)) s_mouse_captured = want;
}

/* The nub for the movement since the last measurement. A poll too soon after it keeps that nub and
 * leaves the counts for the next one; it does not move the measurement's start, so a game that
 * reads all the time is measured too. The first poll after a reset, and a stall, count as one
 * reference poll and drop the movement that built up. */
static void aim_poll(const NkAimConfig *cfg, uint8_t *lx, uint8_t *ly) {
    const uint64_t now = s_aim_clock_ns();
    uint64_t dt = AIM_REFERENCE_POLL_NS;
    if (s_aim_last_ns != 0) dt = now > s_aim_last_ns ? now - s_aim_last_ns : 0u;
    if (dt >= AIM_MIN_SPAN_NS) {
        if (dt > AIM_STALL_NS) {
            s_mouse_fx = s_mouse_fy = 0.0f;
            s_aim_rem_x = s_aim_rem_y = 0.0f;
            dt = AIM_REFERENCE_POLL_NS;
        }
        s_aim_last_ns = now ? now : 1;
        const float scale = (float)AIM_REFERENCE_POLL_NS / (float)dt;
        s_aim_x = s_aim_y = 128;
        (void)nk_aim_apply(cfg, &s_aim_state, aim_take_counts(&s_mouse_fx, &s_aim_rem_x, scale),
                           aim_take_counts(&s_mouse_fy, &s_aim_rem_y, scale), &s_aim_x, &s_aim_y);
    }
    if (s_aim_x != 128) *lx = s_aim_x;
    if (s_aim_y != 128) *ly = s_aim_y;
}

static void pause_request_latch(int request) {
    if (s_claim_sink) return;
    /* Priority: the person's own request > pad-lost > background or focus-lost. */
    if (s_pause_request == SDL3VK_PAUSE_REQUEST_USER) return;
    if (s_pause_request == SDL3VK_PAUSE_REQUEST_PAD_LOST &&
        (request == SDL3VK_PAUSE_REQUEST_BACKGROUND ||
         request == SDL3VK_PAUSE_REQUEST_FOCUS_LOST)) return;
    s_pause_request = request;
}

/* Read when the window opens. Android pauses by itself when the app is left, and nobody leaves a
 * window that is never shown. */
static void focus_pause_apply_setting(void) {
    const char *value = getenv("SR_PAUSE_IN_BACKGROUND");
    s_focus_pause_on = value && value[0] && strcmp(value, "0") != 0 && !s_host_android &&
                       !s_window_hidden;
    s_focus_pause = FOCUS_PAUSE_IDLE;
}

static void focus_pause_event(Uint32 type) {
    if (type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
        s_focus_pause = FOCUS_PAUSE_HERE;
        if (s_pause_request == SDL3VK_PAUSE_REQUEST_FOCUS_LOST)
            s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    } else if (s_claim_sink) {
        s_focus_pause = FOCUS_PAUSE_IDLE;   /* the menu is open already */
    } else if (s_focus_pause == FOCUS_PAUSE_HERE) {
        s_focus_pause = FOCUS_PAUSE_WAITING;
        s_focus_lost_ns = s_focus_clock_ns();
    }
}

/* After a poll has read every event, so a loss and its return in one poll are a short loss
 * however long the poll was away. */
static void focus_pause_check(void) {
    if (!s_focus_pause_on || s_focus_pause != FOCUS_PAUSE_WAITING ||
        s_focus_clock_ns() - s_focus_lost_ns < FOCUS_LEFT_NS) return;
    if (s_focus_is_ours()) {
        s_focus_pause = FOCUS_PAUSE_HERE;
        return;
    }
    s_focus_pause = FOCUS_PAUSE_ASKED;
    pause_request_latch(SDL3VK_PAUSE_REQUEST_FOCUS_LOST);
}

/* The profile key of an SDL mouse button, or NK_HOST_KEY_NONE for a button with none. */
static int mouse_button_key(Uint8 button) {
    if (button < SDL_BUTTON_LEFT || button > SDL_BUTTON_X2) return NK_HOST_KEY_NONE;
    return NK_HOST_KEY_MOUSE_FIRST + (int)(button - SDL_BUTTON_LEFT);
}

/* The keys SDL reports held and, past them, the mouse buttons in `mouse_held` (#1791): the one
 * array the profile's key bindings read. Keyboard codes are copied as they are. */
static void host_key_state(const bool *k, int key_count, uint32_t mouse_held,
                           bool out[NK_HOST_KEY_LIMIT]) {
    memset(out, 0, NK_HOST_KEY_LIMIT * sizeof(bool));
    if (k && key_count > 0) {
        memcpy(out, k, (size_t)(key_count < NK_HOST_KEY_MOUSE_FIRST ? key_count
                                                                    : NK_HOST_KEY_MOUSE_FIRST) *
                           sizeof(bool));
    }
    for (int i = 0; i < NK_HOST_KEY_MOUSE_COUNT; i++) {
        out[NK_HOST_KEY_MOUSE_FIRST + i] = (mouse_held >> i) & 1u;
    }
}

/* Android's Back (the back button, the back gesture, and on Android 16 and newer
 * TitleActivity's back callback) arrives as SDLK_AC_BACK (#3220). It is Esc: it asks for the
 * pause, and in the overlay it goes back or resumes, as Esc does there. */
static void back_key_as_escape(SDL_Event *ev) {
    if ((ev->type == SDL_EVENT_KEY_DOWN || ev->type == SDL_EVENT_KEY_UP) &&
        ev->key.key == SDLK_AC_BACK) {
        ev->key.key = SDLK_ESCAPE;
        ev->key.scancode = SDL_SCANCODE_ESCAPE;
    }
}

/* Touch controls (#3444 stage 5, #360; nk_input_profile.h). Fingers press PSP buttons and move
 * the stick on Android only, where the in-game UI draws the pad (sdl3vk_touch_pad_view, #4211).
 * On a desktop a touchscreen or a pen does what it did before (nothing the game reads); the
 * selftests turn the routing on there to test it. The Controls profile or SR_TOUCH_PAD=0 can
 * turn the pad off on Android, routing and drawing both. With a game controller open, what was
 * used last decides (#5860): a button or the stick on it hides the pad, which is then neither
 * drawn nor pressed, and a touch brings the pad back. Every finger is let go when the window
 * stops getting the touches: a focus loss, the background, the overlay or the on-screen
 * keyboard taking the input. */
#if defined(__ANDROID__)
#define SDL3VK_TOUCH_ROUTED_DEFAULT 1
#else
#define SDL3VK_TOUCH_ROUTED_DEFAULT 0
#endif
/* The platform and legacy environment gate also govern SDL's synthesized mouse motion. */
static int             s_touch_routed = SDL3VK_TOUCH_ROUTED_DEFAULT;
static NkTouchControls s_touch;
/* Test seam, set only by the touch selftest: a window of this many pixels, with the pad in
 * `area`, stands in for the real window and its safe area while w is above 0. */
static struct { float w, h; NkTouchArea area; } s_touch_test_window;
/* Whether the open gamepad is a game controller, and whether it, not the touch pad, was used last
 * (#4211, #5860): then the touch pad is hidden and presses nothing. */
static int             s_touch_pad_controller;
static int             s_touch_pad_yields;
/* What tells a controller in use from an idle one: the pad last read and its stick then, where
 * that stick was when a touch took over, and the buttons its axes (the triggers) held. */
static SDL_JoystickID  s_pad_read_id;
static uint8_t         s_pad_stick[2] = {128, 128};
static uint8_t         s_pad_stick_rest[2] = {128, 128};
static uint32_t        s_pad_axis_buttons;
/* How far the stick moves, in the PSP's stick steps, before it counts as used. */
#define PAD_STICK_USED 16

/* The controller has the game now: the touch pad hides and every finger on it lets go. */
static void touch_pad_controller_used(void) {
    if (!s_touch_pad_controller || s_touch_pad_yields) return;
    s_touch_pad_yields = 1;
    nk_touch_controls_init(&s_touch);
}

/* Follows the open gamepad: a game controller that connects takes over from the touch pad, letting
 * go of every finger as it does, and its going turns the pad back on. One that takes the place of
 * another changes nothing. On Android SDL also opens a keyboard with arrow keys or a TV remote as
 * a gamepad (SDL_HINT_TV_REMOTE_AS_JOYSTICK, on by default, and
 * SDLControllerManager.isDeviceSDLJoystick taking any SOURCE_DPAD device); with that hint off
 * SDL's Android joystick driver drops a device with fewer than 2 axes and no hat as "not
 * actually a controller". The same test here keeps the touch pad for such a device and leaves
 * it the gamepad it is, so a remote still plays as SDL makes it. */
static void touch_pad_follow_pad(void) {
    /* The same rule picks the pad (nk_pad_is_controller), so selection and touch agree. */
    const int was = s_touch_pad_controller;
    s_touch_pad_controller = nk_pad_is_controller(pad_candidate(s_pad));
    if (!s_touch_pad_controller) s_touch_pad_yields = 0;
    else if (!was) touch_pad_controller_used();
}

/* A finger that goes down while the controller has the game brings the touch pad back. That
 * finger only shows it: the player could not see what was under it, and Cross, Start or Pause
 * there would be a press nobody meant. Returns whether it did. */
static bool touch_pad_finger_used(const SDL_TouchFingerEvent *t) {
    if (t->touchID == SDL_MOUSE_TOUCHID || t->touchID == SDL_PEN_TOUCHID) return false;
    if (!s_touch_pad_yields || !sdl3vk_touch_routed() || padscript_active()) return false;
    s_touch_pad_yields = 0;
    memcpy(s_pad_stick_rest, s_pad_stick, sizeof s_pad_stick_rest);
    return true;
}

/* The controller's sticks and triggers, once a poll: a trigger that goes down is a use, and so is
 * the stick, past its dead zone (`lx`, `ly` are the PSP's bytes after it), once it moves away from
 * where it was when the touch took over. A stick that only drifts, or that something in a bag
 * holds, stays there. Its buttons are events. */
static void touch_pad_watch_controller(const NkInputProfile *prof, const int16_t *axes,
                                       uint8_t lx, uint8_t ly) {
    static const bool no_buttons[NK_HOST_BUTTON_COUNT];
    const SDL_JoystickID id = SDL_GetGamepadID(s_pad);
    const uint8_t stick[2] = {lx, ly};
    uint32_t held = 0;
    int used = 0;
    sdl3vk_map_gamepad(prof, no_buttons, axes, &held, NULL, NULL);
    if (id != s_pad_read_id) {   /* a pad's first reading is where it rests */
        s_pad_read_id = id;
        s_pad_axis_buttons = held;
        memcpy(s_pad_stick_rest, stick, sizeof s_pad_stick_rest);
    }
    if (held & ~s_pad_axis_buttons) used = 1;
    for (int i = 0; i < 2; i++) {
        if (stick[i] == 128) s_pad_stick_rest[i] = 128;
        if (abs((int)stick[i] - (int)s_pad_stick_rest[i]) >= PAD_STICK_USED) used = 1;
    }
    s_pad_axis_buttons = held;
    memcpy(s_pad_stick, stick, sizeof s_pad_stick);
    if (used && !s_app_background) touch_pad_controller_used();
}

/* The pad used last is the one in use (#4982). The game reads every open pad as one, so this is no
 * new first reading: the push that chose the pad hides the touch pad and presses the second
 * stick's button at once. */
static void pad_use(SDL_Gamepad *pad) {
    if (!pad || pad == s_pad) return;
    s_pad = pad;
    s_pad_read_id = s_second_pad = SDL_GetGamepadID(pad);
}

/* The buttons the second stick holds in this poll (#1791), beside `others`, the ones every other
 * input holds. `axes` are the controller's, NULL without one; `mouse_x` and `mouse_y` are the
 * mouse's deflection of a nub, -127 to 127. A script (no profile) and the on-screen keyboard get
 * none. A stick that is pushed while the focus goes, while the keyboard is open or as another
 * controller takes over presses nothing until it was back in the middle. */
static uint32_t second_stick_poll(const NkInputProfile *profile, const int16_t *axes, int mouse_x,
                                  int mouse_y, uint32_t others) {
    const SDL_JoystickID pad = axes && s_pad ? SDL_GetGamepadID(s_pad) : 0;
    uint32_t now = 0u;
    if (pad != s_second_pad || s_text_claim) nk_second_stick_state_reset(&s_second_stick);
    s_second_pad = pad;
    if (profile && !s_text_claim) {
        if (axes) {
            NkHostGamepadAxis x, y;
            nk_second_stick_axes(profile, &x, &y);
            now = nk_second_stick_buttons(&profile->second_stick, &s_second_stick, axes[x], axes[y], others);
        }
        /* A press with the stick is play with the controller (#5860), as its buttons are. */
        if ((now & ~s_second_buttons) && !s_app_background) touch_pad_controller_used();
        now |= nk_second_stick_buttons(&profile->second_stick, &s_second_mouse, mouse_x * 32767 / 127,
                                       mouse_y * 32767 / 127, others | now);
    } else {
        memset(&s_second_mouse, 0, sizeof s_second_mouse);
    }
    /* A new press is a pulse too, so one shorter than the time between two reads still counts. */
    if (!s_claim_sink) s_button_pulse |= now & ~s_second_buttons;
    s_second_buttons = now;
    return now;
}

int sdl3vk_touch_pad_setting(const char *value) {
    return !(value && (strcmp(value, "0") == 0 || SDL_strcasecmp(value, "off") == 0));
}

/* What the person last pressed something with. Android's own Back is a gesture or a system
 * button, so it says nothing about a keyboard. */
#if defined(__ANDROID__)
static int             s_last_input_touch = 1;   /* a phone, before its first press */
#else
static int             s_last_input_touch;
#endif

static void last_input_note(const SDL_Event *ev) {
    switch (ev->type) {
    case SDL_EVENT_FINGER_DOWN:
        if (ev->tfinger.touchID != SDL_MOUSE_TOUCHID && ev->tfinger.touchID != SDL_PEN_TOUCHID)
            s_last_input_touch = 1;
        break;
    case SDL_EVENT_KEY_DOWN:
        if (ev->key.key != SDLK_AC_BACK) s_last_input_touch = 0;
        break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (ev->button.which != SDL_TOUCH_MOUSEID && ev->button.which != SDL_PEN_MOUSEID)
            s_last_input_touch = 0;
        break;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: s_last_input_touch = 0; break;
    default: break;
    }
}

/* The touch pad's setting (#4211), read when the window opens: off turns the routing off, and
 * with it the drawing. */
static void touch_apply_setting(void) {
    if (!sdl3vk_touch_pad_setting(getenv("SR_TOUCH_PAD"))) s_touch_routed = 0;
}

/* The window's size in pixels and the area the touch pad lies in, in those pixels: the window
 * less the strips SDL's safe area leaves along its edges (a display cutout, and on Android the
 * system's gesture strips), so no zone lies where the system takes the touches. The display's
 * scale says how large the area is on the glass (nk_touch_per_mm, #5859). With no window, the PSP
 * screen's shape at unit height, no strips and no known size. */
static void touch_safe_area(float *win_w, float *win_h, NkTouchArea *area) {
    int pw = 0, ph = 0, w = 0, h = 0;
    SDL_Rect safe;
    if (s_touch_test_window.w > 0.0f) {
        *win_w = s_touch_test_window.w;
        *win_h = s_touch_test_window.h;
        *area = s_touch_test_window.area;
        return;
    }
    *win_w = NK_TOUCH_DEFAULT_ASPECT;
    *win_h = 1.0f;
    if (s_win && SDL_GetWindowSizeInPixels(s_win, &pw, &ph) && pw > 0 && ph > 0) {
        *win_w = (float)pw;
        *win_h = (float)ph;
    }
    area->x = 0.0f;
    area->y = 0.0f;
    area->w = *win_w;
    area->h = *win_h;
    area->per_mm = nk_touch_per_mm(s_touch_dpi / 160.0f);
    if (!area->per_mm && s_win) area->per_mm = nk_touch_per_mm(SDL_GetWindowDisplayScale(s_win));
    /* The safe area is in the window's points; its pixels may be more. */
    if (s_win && pw > 0 && ph > 0 && SDL_GetWindowSize(s_win, &w, &h) && w > 0 && h > 0 &&
        SDL_GetWindowSafeArea(s_win, &safe) && safe.w > 0 && safe.h > 0) {
        const float sx = (float)pw / (float)w, sy = (float)ph / (float)h;
        area->x = (float)safe.x * sx;
        area->y = (float)safe.y * sy;
        area->w = (float)safe.w * sx;
        area->h = (float)safe.h * sy;
    }
}

/* The pad's area: the safe area, and on a device held upright only what is below the picture. */
static void touch_window_area(float *win_w, float *win_h, NkTouchArea *area) {
    touch_safe_area(win_w, win_h, area);
    if (!s_host_android || *win_h <= *win_w) return;
    /* Reserve the full PSP fit. Integer and wider sources can leave more room. */
    const int w = (int)*win_w, h = (int)*win_h;
    const Sdl3VkPresentPlan p = window_picture(SDL3VK_SCALING_BILINEAR, PSP_W, PSP_H, w, h);
    const float bottom = area->y + area->h;
    if (area->y < p.y + p.h) area->y = (float)(p.y + p.h);
    /* Zones are sized in pad heights. Keep the stick clear of Select on tall phones. */
    if (bottom - area->y > 0.75f * area->w) area->y = bottom - 0.75f * area->w;
    area->h = bottom - area->y;
}

/* The Pocket Duo handle spans rows 402 to 678 at 1920 x 1080 (#6208).
 * Lower the default Circle only. Drawing, presses and Back use the same copy. */
static const NkTouchLayout *touch_layouts(float w, float h) {
    const NkTouchLayout *saved = sdl3vk_get_input_profile()->touch;
    if (!s_retroid || w != 1920 || h != 1080 || saved[0].button[NK_TOUCH_ZONE_CIRCLE].size)
        return saved;
    static NkTouchLayout adjusted[2];
    memcpy(adjusted, saved, sizeof adjusted);
    adjusted[0].button[NK_TOUCH_ZONE_CIRCLE] = (NkTouchButton){950, 840, 100};
    return adjusted;
}

/* A finger's position in the pad's area, and the area's shape, for the touch controls; false when
 * the picture leaves the pad no room. SDL divides an Android position, which has a fraction, by
 * the window's size less one and does not clamp it, so a finger inside the last pixel comes a
 * little past 1 (#5951): it is on the edge. */
static bool touch_area_point(const SDL_TouchFingerEvent *t, float *x, float *y, NkTouchShape *shape) {
    float ww = 0.0f, wh = 0.0f;
    NkTouchArea area;
    touch_window_area(&ww, &wh, &area);
    if (area.h <= 0.0f) return false;
    s_touch.layout = &touch_layouts(ww, wh)[wh > ww];
    nk_touch_area_point(&area, ww, wh, SDL_clamp(t->x, 0.0f, 1.0f), SDL_clamp(t->y, 0.0f, 1.0f),
                        x, y, shape);
    /* Match the left exclusion in nk_touch_edges, including its pixel rounding.
     * Keep the real landing point so the first drag starts at neutral. */
    s_touch.edge_stick = false;
    if (s_host_android && t->type == SDL_EVENT_FINGER_DOWN && t->x * ww >= s_cutout.left) {
        NkTouchZone zones[NK_TOUCH_ZONE_COUNT];
        nk_touch_zones(&area, zones);
        const float left = zones[NK_TOUCH_ZONE_DPAD].x;
        nk_touch_apply_layout_(&area, s_touch.layout, zones);
        const NkTouchZone *stick = &zones[NK_TOUCH_ZONE_STICK];
        const float bottom = stick->y + stick->h;
        s_touch.edge_stick = stick->x <= left && t->x * ww <= stick->cx &&
                             t->y * wh >= (int)stick->y && t->y * wh < (int)bottom + (bottom > (int)bottom);
    }
    return true;
}

int sdl3vk_touch_routed(void) {
    return s_touch_routed && !sdl3vk_get_input_profile()->touch_pad_off;
}

static int touch_pad_active(void) {
    return sdl3vk_touch_routed() && !s_touch_pad_yields && !s_text_claim && !s_claim_sink &&
           !s_app_background;
}

int sdl3vk_touch_pad_view(int pixel_w, int pixel_h, NkTouchPadView *out) {
    float ww = 0.0f, wh = 0.0f;
    NkTouchArea area;
    if (!out || pixel_w <= 0 || pixel_h <= 0) return 0;
    /* Drawn only where fingers reach the game: not while a controller was used last, nor while
     * the overlay or the on-screen keyboard has the input, nor in the background. */
    if (!touch_pad_active()) return 0;
    touch_window_area(&ww, &wh, &area);
    if (ww <= 0.0f || wh <= 0.0f || area.w <= 0.0f || area.h <= 0.0f) return 0;
    const float sx = (float)pixel_w / ww, sy = (float)pixel_h / wh;
    out->area.x = area.x * sx;
    out->area.y = area.y * sy;
    out->area.w = area.w * sx;
    out->area.h = area.h * sy;
    out->area.per_mm = area.per_mm * sy;
    out->layout = &touch_layouts(ww, wh)[wh > ww];
    nk_touch_controls_sample(&s_touch, &out->pressed, &out->lx, &out->ly);
    float cx = 0.0f, cy = 0.0f;
    out->stick_down = nk_touch_controls_stick_centre(&s_touch, &cx, &cy);
    out->stick_x = out->stick_down ? out->area.x + cx * out->area.h : 0.0f;
    out->stick_y = out->stick_down ? out->area.y + cy * out->area.h : 0.0f;
    return 1;
}

/* One finger event for the touch controls. A touch SDL makes up from a mouse or a pen is not
 * a finger. A finger going down under SR_PADSCRIPT, while the on-screen keyboard has the input
 * or while the pad is hidden for a controller (the finger that brings it back too, #5860) is not
 * tracked, so it is neither a press now nor held later; one that goes down for
 * the game is a press too, so a tap shorter than one poll still reaches the game. */
static void touch_route(const SDL_TouchFingerEvent *t) {
    if (t->touchID == SDL_MOUSE_TOUCHID || t->touchID == SDL_PEN_TOUCHID) return;
    switch (t->type) {
    case SDL_EVENT_FINGER_DOWN: {
        if (s_text_claim || padscript_active() || s_touch_pad_yields || s_app_background) return;
        uint32_t before = 0, after = 0;
        float x = 0.0f, y = 0.0f;
        NkTouchShape shape;
        if (!touch_area_point(t, &x, &y, &shape)) return;
        nk_touch_controls_sample(&s_touch, &before, NULL, NULL);
        if (nk_touch_controls_finger_down(&s_touch, (int64_t)t->fingerID, x, y, shape)) {
            pause_request_latch(SDL3VK_PAUSE_REQUEST_USER);
            return;
        }
        nk_touch_controls_sample(&s_touch, &after, NULL, NULL);
        s_button_pulse |= after & ~before;
        break;
    }
    case SDL_EVENT_FINGER_MOTION: {
        float x = 0.0f, y = 0.0f;
        NkTouchShape shape;
        if (touch_area_point(t, &x, &y, &shape))
            nk_touch_controls_finger_motion(&s_touch, (int64_t)t->fingerID, x, y, shape);
        else
            nk_touch_controls_finger_up(&s_touch, (int64_t)t->fingerID);
        break;
    }
    default:   /* SDL_EVENT_FINGER_UP, SDL_EVENT_FINGER_CANCELED */
        nk_touch_controls_finger_up(&s_touch, (int64_t)t->fingerID);
        break;
    }
}

/* ---- a finger on a game's question or save list (#5933) ----------------------------------------
 * On every platform with a touch screen, whatever the touch pad's setting. As in the launcher, a
 * tap acts as the finger lifts from the thing it went down on, and one that slid off is no tap.
 * Dragging a list longer than its page scrolls it, and so does dragging a message longer than its
 * panel (#6014). A mouse click is not taken here. */

/* The last presented picture of a dialog. shown_ns is when things were first where they are now:
 * a finger that went down earlier was aimed at something else, or was there before the question. */
static struct {
    DialogHitMap hits;
    int width, height;            /* the image it was drawn on; width 0: no dialog on screen */
    int window_w, window_h;       /* the window's pixels at that moment */
    uint64_t generation;
    uint64_t shown_ns;
} s_dialog_shown;

/* The one finger followed: a second one down meanwhile does nothing. */
static struct {
    int down, scrolling;
    SDL_TouchID touch;
    SDL_FingerID finger;
    int target;                   /* DIALOG_TAP_*, NONE once it slid off or scrolls */
    double y;                     /* where it went down, in image pixels */
    double pitch;                 /* the rows or lines it drags are this far apart; 0: none */
    int first, sent;              /* the top row or line then, and the last one asked for */
    uint64_t question, generation;
} s_dialog_finger;

static void dialog_window_pixels(int *w, int *h) {
    *w = *h = 0;
    if (s_win) (void)SDL_GetWindowSizeInPixels(s_win, w, h);
}

static void dialog_finger_reset(void) { memset(&s_dialog_finger, 0, sizeof s_dialog_finger); }

/* A picture was presented: what can be tapped on it, or an empty map for no dialog. */
static void dialog_presented(const DialogHitMap *hits, int width, int height, uint64_t generation) {
    int ww, wh;
    if (!hits->question) {
        s_dialog_shown.width = 0;
        return;
    }
    dialog_window_pixels(&ww, &wh);
    if (s_dialog_shown.width == width && s_dialog_shown.height == height &&
        s_dialog_shown.window_w == ww && s_dialog_shown.window_h == wh &&
        s_dialog_shown.generation == generation && !memcmp(&s_dialog_shown.hits, hits, sizeof *hits))
        return;
    s_dialog_shown.hits = *hits;
    s_dialog_shown.width = width;
    s_dialog_shown.height = height;
    s_dialog_shown.window_w = ww;
    s_dialog_shown.window_h = wh;
    s_dialog_shown.generation = generation;
    s_dialog_shown.shown_ns = SDL_GetTicksNS();
}

/* Whether that picture is what the window shows: not once the window was turned, resized or lost
 * its surface, until the next present. */
static int dialog_picture_current(void) {
    int ww, wh;
    if (!s_dialog_shown.width || s_dialog_shown.generation != s_swapchain_gen || s_surface_lost ||
        s_swapchain_resize_pending) return 0;
    dialog_window_pixels(&ww, &wh);
    return ww == s_dialog_shown.window_w && wh == s_dialog_shown.window_h;
}

#ifdef SR_GUI_DIALOG_RENDER_SELFTEST
/* The middle of a target on the last presented picture, as SDL gives a finger there; with
 * DIALOG_TAP_NONE, of the text a finger can drag. */
int sdl3vk_dialog_test_point(int target, float *x, float *y) {
    const DialogHitMap *h = &s_dialog_shown.hits;
    const int row = target - DIALOG_TAP_ROW - h->first;
    if (!dialog_picture_current() || target < DIALOG_TAP_NONE || row >= SAVELIST_PAGE_ROWS) return 0;
    const int *r = target < 0 ? h->text
                 : target < DIALOG_TAP_ROW ? h->button[target] : h->row[row < 0 ? 0 : row];
    if (r[0] >= r[2] || (target >= DIALOG_TAP_ROW && row < 0)) return 0;
    *x = (float)(r[0] + r[2]) / 2.0f / (float)s_dialog_shown.width;
    *y = (float)(r[1] + r[3]) / 2.0f / (float)s_dialog_shown.height;
    return 1;
}
#endif

static void dialog_queue_push(int key, int value) {
    if (s_key_count == KEY_QUEUE_CAP) return;
    key_queue_push(key, (uint32_t)value);
    s_key_queue[(s_key_head + s_key_count - 1) % KEY_QUEUE_CAP].field = s_dialog_finger.question;
}

/* The followed finger is now at (px, py): it slides off its target, or drags the list or text. */
static void dialog_finger_moved(double px, double py) {
    const DialogHitMap *h = &s_dialog_shown.hits;
    const int last = h->rows - h->shown;                           /* the top row or line at the end */
    const double pitch = s_dialog_finger.pitch;
    if (s_dialog_finger.target != DIALOG_TAP_NONE &&
        dialog_hit_target(h, px, py) != s_dialog_finger.target)
        s_dialog_finger.target = DIALOG_TAP_NONE;
    /* Other lines of a long message came up under a finger that was already down: its tap was made
     * before they could be read, so a quick second tap does not answer for them (#6014). */
    if (h->line > 0.0f && h->first != s_dialog_finger.first) s_dialog_finger.target = DIALOG_TAP_NONE;
    if (last <= 0 || pitch <= 0.0) return;
    const double rows = (s_dialog_finger.y - py) / pitch;
    if (!s_dialog_finger.scrolling && fabs(rows) < 0.5) return;    /* still a tap */
    s_dialog_finger.scrolling = 1;
    s_dialog_finger.target = DIALOG_TAP_NONE;
    int first = s_dialog_finger.first + (int)lround(rows);
    first = first < 0 ? 0 : first > last ? last : first;
    if (first == s_dialog_finger.sent) return;
    s_dialog_finger.sent = first;
    dialog_queue_push(SDL3VK_KEY_DIALOG_SCROLL, first);
}

/* One finger event while a dialog has the input. */
static void dialog_finger(const SDL_TouchFingerEvent *t) {
    const DialogHitMap *h = &s_dialog_shown.hits;
    const double px = (double)t->x * s_dialog_shown.width, py = (double)t->y * s_dialog_shown.height;
    if (t->touchID == SDL_MOUSE_TOUCHID || t->touchID == SDL_PEN_TOUCHID) return;
    const int followed = s_dialog_finger.down && s_dialog_finger.touch == t->touchID &&
                         s_dialog_finger.finger == t->fingerID;
    if (s_dialog_finger.down && !followed) return;
    if (padscript_active() || t->type == SDL_EVENT_FINGER_CANCELED || !dialog_picture_current()) {
        dialog_finger_reset();
        return;
    }
    if (t->type == SDL_EVENT_FINGER_DOWN) {
        dialog_finger_reset();
        if (t->timestamp < s_dialog_shown.shown_ns) return;
        const int target = dialog_hit_target(h, px, py);
        /* Between two rows a finger taps nothing, but it can scroll. */
        const int *top = h->row[0];
        const int *end = h->row[h->shown > 0 && h->shown <= SAVELIST_PAGE_ROWS ? h->shown - 1 : 0];
        const int on_list = h->rows > h->shown && px >= top[0] && px < top[2] &&
                            py >= top[1] && py < end[3];
        /* A long message is dragged by its text alone: a finger that shakes on OK still taps it. */
        const int on_text = px >= h->text[0] && px < h->text[2] && py >= h->text[1] && py < h->text[3];
        if (target == DIALOG_TAP_NONE && !on_list && !on_text) return;
        s_dialog_finger.down = 1;
        s_dialog_finger.touch = t->touchID;
        s_dialog_finger.finger = t->fingerID;
        s_dialog_finger.target = target;
        s_dialog_finger.y = py;
        s_dialog_finger.pitch = on_text ? (double)h->line : on_list ? h->row[1][1] - h->row[0][1] : 0.0;
        s_dialog_finger.first = s_dialog_finger.sent = h->first;
        s_dialog_finger.question = h->question;
        s_dialog_finger.generation = s_dialog_shown.generation;
        return;
    }
    if (!followed) return;
    if (s_dialog_finger.question != h->question || s_dialog_finger.generation != s_dialog_shown.generation) {
        dialog_finger_reset();
        return;
    }
    dialog_finger_moved(px, py);
    if (t->type != SDL_EVENT_FINGER_UP) return;
    if (s_dialog_finger.target != DIALOG_TAP_NONE)
        dialog_queue_push(SDL3VK_KEY_DIALOG_TAP, s_dialog_finger.target);
    dialog_finger_reset();
}

/* ---- a pump the window system holds (#4335) -------------------------------------------------
 * On Windows, moving or resizing the window, or holding its title bar, keeps the pumping thread in
 * the system's move/size loop until release, and the game's guest threads are fibers of that
 * thread. The observer (sdl3vk_set_pump_observer: the scheduler) measures every pump and takes a
 * held one out of the guest timeline. On Windows, SDL's native message hook reports entry to
 * the move/size loop. The live-resize expose watch is a fallback and handles other SDL hosts.
 * Both only mark the pump held and notify the observer once, which can stop audio. Neither
 * draws: the last presented picture stays as the window system shows it until the pump returns. */
static void (*s_pump_enter_fn)(void);
static void (*s_pump_held_fn)(void);
static void (*s_pump_leave_fn)(void);
static unsigned s_pump_depth;
static int s_pump_held;          /* the window system held the pump now running or last run */
static int s_pump_watch_added;

void sdl3vk_set_pump_observer(void (*enter)(void), void (*held)(void), void (*leave)(void)) {
    s_pump_enter_fn = enter;
    s_pump_held_fn = held;
    s_pump_leave_fn = leave;
}

/* A native entry and an expose in the same pump are one hold. */
static void pump_note_held(void) {
    if (!s_pump_depth || s_pump_held) return;
    s_pump_held = 1;
    if (s_pump_held_fn) s_pump_held_fn();
}

#ifdef _WIN32
static HWND s_pump_hook_window;

static bool SDLCALL pump_hold_message(void *userdata, MSG *msg) {
    /* The outermost pump's return ends the hold, not WM_EXITSIZEMOVE. */
    if (msg->hwnd == (HWND)userdata && msg->message == WM_ENTERSIZEMOVE)
        pump_note_held();
    return true;
}
#endif

/* The thread that pumps the window's events, the runtime thread, recorded before the watch is
 * added. SDL calls a watch on whichever thread pushes an event, so the hold watch acts only on
 * this one: there it runs inside a pump, where no guest thread runs (the runtime host-thread audit,
 * docs/ARCHITECTURE.md). Of an event another thread pushes, only the app's background and
 * foreground edges are taken, into a locked record. */
static SDL_ThreadID s_pump_thread;

/* ---- the app left and came back (#5929) ------------------------------------------------------
 * SDL gives the four background and foreground events to event watches only, with the time 0, and
 * never queues them (SDL 3.4.22, SDL_SendAppEvent, src/events/SDL_events.c:2006-2025). So the
 * window's watch takes them, with the time it gets them, and the poll acts on the record.
 *
 * On Android the Java UI thread only hands SDL a note (nativePause, src/core/android/
 * SDL_android.c:1562). SDL sends the events later, from the thread that pumps
 * (Android_PumpEvents, src/video/android/SDL_androidevents.c:214): the runtime thread. The pump
 * that sees the app leave returns once, and the next one blocks until the app is back or closed,
 * so the two edges come in two polls or in one. Another system may send them from a thread of its
 * own, so the record has a lock, and the watch does nothing but write to it.
 *
 * The record holds the edges the poll has not taken, in turn: left, back, left, ... Of a run of
 * the same edge only the first counts, so WILL_ and DID_ENTER_BACKGROUND are one. */
enum { APP_EDGE_NONE, APP_EDGE_LEFT, APP_EDGE_BACK };
typedef struct AppEdge {
    uint64_t ns;
    int kind;
} AppEdge;
#define APP_EDGE_CAP 64u   /* even */
static SDL_SpinLock s_app_edge_lock;
static AppEdge s_app_edges[APP_EDGE_CAP];
static unsigned s_app_edge_head, s_app_edge_n;
static int s_app_edge_last;             /* the last edge recorded, taken or not */
static uint64_t s_app_edge_taken_ns;    /* the poll's own: the latest edge it took */

static void app_edge_record(int kind, uint64_t ns) {
    SDL_LockSpinlock(&s_app_edge_lock);
    if (kind != s_app_edge_last) {
        if (kind == APP_EDGE_LEFT && s_app_edge_n + 2u > APP_EDGE_CAP) {
            /* Full of trips no poll has taken: join this one to the last. The state and the end
             * stay right, and no game ran between two trips that came in one pump. */
            s_app_edge_n--;
        } else {
            s_app_edges[(s_app_edge_head + s_app_edge_n++) % APP_EDGE_CAP] = (AppEdge){ns, kind};
        }
        s_app_edge_last = kind;
    }
    SDL_UnlockSpinlock(&s_app_edge_lock);
}

/* The watch's part. SDL_PushEvent hands a watch a stamped event, SDL_SendAppEvent the time 0. */
static bool app_edge_watch(const SDL_Event *ev) {
    int kind;
    switch (ev->type) {
    case SDL_EVENT_WILL_ENTER_BACKGROUND:
    case SDL_EVENT_DID_ENTER_BACKGROUND: kind = APP_EDGE_LEFT; break;
    case SDL_EVENT_DID_ENTER_FOREGROUND: kind = APP_EDGE_BACK; break;
    default: return false;
    }
    app_edge_record(kind, ev->common.timestamp ? ev->common.timestamp : SDL_GetTicksNS());
    return true;
}

/* The oldest recorded edge, when it came by `until_ns`. */
static bool app_edge_take(uint64_t until_ns, AppEdge *out) {
    bool took = false;
    SDL_LockSpinlock(&s_app_edge_lock);
    if (s_app_edge_n && s_app_edges[s_app_edge_head].ns <= until_ns) {
        *out = s_app_edges[s_app_edge_head];
        s_app_edge_head = (s_app_edge_head + 1u) % APP_EDGE_CAP;
        s_app_edge_n--;
        took = true;
    }
    SDL_UnlockSpinlock(&s_app_edge_lock);
    return took;
}

static void app_edges_reset(void) {
    SDL_LockSpinlock(&s_app_edge_lock);
    s_app_edge_head = s_app_edge_n = 0u;
    s_app_edge_last = APP_EDGE_NONE;
    SDL_UnlockSpinlock(&s_app_edge_lock);
    s_app_edge_taken_ns = 0;
}

/* The Android UI thread can wake the next scheduler pump. Only that pump routes the event. */
static atomic_bool s_touch_pending;

bool sdl3vk_touch_pending(void) { return atomic_load(&s_touch_pending); }

static bool SDLCALL pump_hold_watch(void *userdata, SDL_Event *ev) {
    (void)userdata;
    if (ev->type >= SDL_EVENT_FINGER_DOWN && ev->type <= SDL_EVENT_FINGER_CANCELED)
        atomic_store(&s_touch_pending, true);
    if (app_edge_watch(ev)) return true;
    if (SDL_GetCurrentThreadID() != s_pump_thread) return true;
    if (ev->type == SDL_EVENT_WINDOW_EXPOSED && ev->window.data1 == 1 && s_win &&
        ev->window.windowID == SDL_GetWindowID(s_win))
        pump_note_held();
    return true;   /* a watch's return value is ignored; the event stays queued */
}

/* Selftest seams for a held pump, NULL in production; only sdl3vk_selftest.inc, included below,
 * sets them. s_pump_test_inside_fn runs inside every pump (a poll, a wait, a window sync), where
 * SDL's live-resize expose would come; s_mouse_buttons_fn stands in the system's own button state. */
static void (*s_pump_test_inside_fn)(void) = NULL;
static SDL_MouseButtonFlags (*s_mouse_buttons_fn)(void) = NULL;
/* A held pump's input repair is owed to the next input poll: a hold can end inside a wait or a
 * window sync, which read no input, and the next poll's pump starts unheld. */
static int s_pump_input_repair_owed;

static void pump_remove_hold_observers(void) {
#ifdef _WIN32
    if (s_pump_hook_window) {
        SDL_SetWindowsMessageHook(NULL, NULL);
        s_pump_hook_window = NULL;
    }
#endif
    if (s_pump_watch_added) {
        SDL_RemoveEventWatch(pump_hold_watch, NULL);
        s_pump_watch_added = 0;
    }
}

static void pump_begin(void) {
#ifdef _WIN32
    if (!s_pump_hook_window && s_win) {
        s_pump_hook_window = SDL_GetPointerProperty(SDL_GetWindowProperties(s_win),
                                                    SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL);
        if (s_pump_hook_window) SDL_SetWindowsMessageHook(pump_hold_message, s_pump_hook_window);
    }
#endif
    if (!s_pump_watch_added && s_win) {
        s_pump_thread = SDL_GetCurrentThreadID();   /* before the watch can run */
        s_pump_watch_added = SDL_AddEventWatch(pump_hold_watch, NULL) ? 1 : 0;
        static int watch_failure_reported;
        if (!s_pump_watch_added && !watch_failure_reported) {
            watch_failure_reported = 1;
            fprintf(stderr, "sdl3vk: the window-hold expose watch could not be added: %s\n", SDL_GetError());
        }
    }
    if (s_pump_depth++ == 0u) s_pump_held = 0;
    if (s_pump_enter_fn) s_pump_enter_fn();
    if (s_pump_test_inside_fn) s_pump_test_inside_fn();
}

static void pump_end(void) {
    if (s_pump_leave_fn) s_pump_leave_fn();
    if (s_pump_depth && --s_pump_depth == 0u && s_pump_held) s_pump_input_repair_owed = 1;
}

/* The clicks still held after a hold: of `held` (s_mouse_held), the buttons the system reports
 * down now. The system's move/size loop can take a button's release for itself, so the release
 * event that clears s_mouse_held may never come; a button still down stays held. */
static uint32_t pump_held_mouse_buttons(uint32_t held, SDL_MouseButtonFlags down) {
    for (Uint8 b = SDL_BUTTON_LEFT; b <= SDL_BUTTON_X2; b++) {
        const int key = mouse_button_key(b);
        if (key != NK_HOST_KEY_NONE && !(down & SDL_BUTTON_MASK(b)))
            held &= ~(1u << (key - NK_HOST_KEY_MOUSE_FIRST));
    }
    return held;
}

/* After a held pump: the aim's accumulated motion starts over, and the clicks are what the system
 * reports down now (SDL_GetGlobalMouseState asks the system, not SDL's event-fed state), so a
 * click released during the hold is not held afterwards and one still down is. Keys and gamepad
 * buttons are read from SDL's own state after every pump, so they need nothing here: a release SDL
 * saw during the hold is a release, and a key still down is still down. */
static void pump_held_release_input(void) {
    aim_reset();
    const SDL_MouseButtonFlags down =
        s_mouse_buttons_fn ? s_mouse_buttons_fn() : SDL_GetGlobalMouseState(NULL, NULL);
    s_mouse_held = pump_held_mouse_buttons(s_mouse_held, down);
}

/* A button event queued by a device that lost the selection (a remote a controller just replaced,
 * #4287) is ignored, Guide included, by the game (#4517) and by an overlay that has the input
 * (#4766). Events are taken in order, so a press from before the takeover still counts. */
static bool pad_button_event_is_stale(const SDL_Event *ev) {
    return (ev->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN || ev->type == SDL_EVENT_GAMEPAD_BUTTON_UP) &&
           nk_pad_event_from_closed_pad(SDL_GetGamepadFromID(ev->gbutton.which) != NULL,
                                        ev->gbutton.which);
}

/* A trip away can start and end within a single event pump. Stop at the
 * event timestamp and resume only when the window has focus again. */
static void play_time_sync(bool leaving, uint64_t now);

/* The app went to the background (#360, #3444). Android destroys the window's surface there: pause
 * the guest, audio and clock so nothing keeps running invisibly, and replace the surface once the
 * app returns. The time away begins at the event, but never before the last poll ended, because
 * the game ran until then. */
static void app_left(uint64_t ns) {
    s_keyboard.width = 0;
    nk_touch_controls_init(&s_touch);
    dialog_finger_reset();
    if (!s_app_background) {
        s_background_seen++;
        pause_request_latch(SDL3VK_PAUSE_REQUEST_BACKGROUND);
        if (!s_claim_sink) nk_input_gate_claim(&s_gate);
        s_mouse_held = 0;
        aim_reset();
        nk_second_stick_state_reset(&s_second_stick);
        s_app_away_since_ns = ns > s_poll_end_ns ? ns : s_poll_end_ns;
        play_time_sync(true, s_app_away_since_ns / 1000000);
    }
    s_app_background = 1;
    s_surface_lost = 1;
    s_surface_proven = 1;
}

/* Reports the time away, once: until the return, or until the app was closed while away. */
static void app_away_report(uint64_t until_ns) {
    const uint64_t since_ns = s_app_away_since_ns;
    s_app_away_since_ns = 0;
    if (!since_ns || until_ns <= since_ns) return;
    if (s_away_period_n == s_away_period_cap) {
        const size_t cap = s_away_period_cap ? 2u * s_away_period_cap : 16u;
        SrAwayPeriod *more = cap <= SIZE_MAX / sizeof(*more)
            ? realloc(s_away_periods, cap * sizeof(*more)) : NULL;
        if (!more) {
            terminal_line("sdl3vk: cannot store the app's away periods; the renderer is terminal\n");
            s_renderer_terminal = 1;
            s_quit_requested = 1;
            return;
        }
        s_away_periods = more;
        s_away_period_cap = cap;
    }
    s_away_periods[s_away_period_n++] = (SrAwayPeriod){since_ns, until_ns};
}

/* The app is back. Every trip is reported, also one whose background state showed between two
 * polls: a game with thread switching off cannot be paused there, and its next poll is held until
 * the return. The scheduler drops what an open pause covers (#4515, #5929). */
static void app_returned(uint64_t ns) {
    if (!s_app_background) return;
    if (!s_claim_sink) nk_input_gate_release(&s_gate, s_raw_buttons, s_raw_lx, s_raw_ly);
    app_away_report(ns);
    s_app_background = 0;
    if (s_pause_request == SDL3VK_PAUSE_REQUEST_BACKGROUND)
        s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
}

/* Acts on the recorded edges up to `until_ns`, in order. */
static void app_edges_apply(uint64_t until_ns) {
    AppEdge e;
    while (app_edge_take(until_ns, &e)) {
        if (e.ns > s_app_edge_taken_ns) s_app_edge_taken_ns = e.ns;
        if (e.kind == APP_EDGE_LEFT) app_left(e.ns);
        else app_returned(e.ns);
    }
}

/* An edge from the queue: SDL 3.4 queues none, so this is one an SDL pushed as an ordinary event.
 * The watch saw it first, unless it could not be added; an edge the record already gave is not
 * taken twice. */
static void app_edge_from_queue(int kind, uint64_t ns) {
    if (ns <= s_app_edge_taken_ns) return;
    if (kind == APP_EDGE_LEFT) app_left(ns);
    else app_returned(ns);
}

static void poll_input_on_this_stack(void *arg) {
    int *quit = (int *)arg;
    SDL_Event ev;
    pump_begin();
    sdl3vk_refresh_cutout();
    atomic_store(&s_touch_pending, false);
    while (SDL_PollEvent(&ev)) {
        last_input_note(&ev);   /* before Android's Back reads as Esc */
        app_edges_apply(ev.common.timestamp);   /* the edges before this event, so it meets the right state */
        back_key_as_escape(&ev);
        if (ev.type == SDL_EVENT_WINDOW_FOCUS_LOST) osk_key_reset();
        if (ev.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED || ev.type == SDL_EVENT_WINDOW_SAFE_AREA_CHANGED ||
            ev.type == SDL_EVENT_DISPLAY_ORIENTATION)
            nk_touch_controls_init(&s_touch);
        /* Device bookkeeping and quit are the window's own, claimed or not. */
        switch (ev.type) {
        case SDL_EVENT_QUIT: s_quit_requested = 1; break;
        case SDL_EVENT_WILL_ENTER_BACKGROUND:
        case SDL_EVENT_DID_ENTER_BACKGROUND:
            app_edge_from_queue(APP_EDGE_LEFT, ev.common.timestamp);
            break;
        case SDL_EVENT_DID_ENTER_FOREGROUND:
            app_edge_from_queue(APP_EDGE_BACK, ev.common.timestamp);
            break;
        case SDL_EVENT_WINDOW_DISPLAY_CHANGED:
        case SDL_EVENT_DISPLAY_CURRENT_MODE_CHANGED:
            s_screen_stale = 1;
            break;
        case SDL_EVENT_WINDOW_HDR_STATE_CHANGED:
            if (s_win && ev.window.windowID == SDL_GetWindowID(s_win))
                s_hdr_window_display = SDL_GetDisplayForWindow(s_win);
            break;
        case SDL_EVENT_SCREEN_KEYBOARD_SHOWN: s_screen_keyboard_shown = 1; break;
        case SDL_EVENT_SCREEN_KEYBOARD_HIDDEN: s_screen_keyboard_shown = 0; break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
            if (s_win && ev.window.windowID == SDL_GetWindowID(s_win)) s_swapchain_resize_pending = 1;
            break;
#if defined(__ANDROID__)
        case SDL_EVENT_DISPLAY_ORIENTATION:
            if (s_win && ev.display.displayID == SDL_GetDisplayForWindow(s_win))
                s_swapchain_resize_pending = 1;
            break;
#endif
        case SDL_EVENT_GAMEPAD_ADDED:
            /* Considered even while a remote is open (#4287), and while a controller is: a
             * second controller plays too (#4982). The first game controller that connects takes
             * over from the touch pad: a finger held as it does lets go, so no touch button stays
             * held (#4211). */
            pad_consider(ev.gdevice.which);
            touch_pad_follow_pad();
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            /* The pad pressed last is the one in use (#4982), so the pad being played with is
             * the one whose loss pauses the game. */
            pad_use(SDL_GetGamepadFromID(ev.gbutton.which));
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            /* So is a pad steered with: a stick or trigger pushed halfway uses it as a press does. */
            if (nk_pad_axis_claims_use(ev.gaxis.value)) pad_use(SDL_GetGamepadFromID(ev.gaxis.which));
            break;
        case SDL_EVENT_GAMEPAD_REMOVED: {
            SDL_Gamepad *gone = SDL_GetGamepadFromID(ev.gdevice.which);
            if (gone && gone != s_pad) {
                /* A pad open beside the one in use (#4982) goes without a pause. */
                SDL_CloseGamepad(gone);
            } else if (s_pad && SDL_GetGamepadID(s_pad) == ev.gdevice.which) {
                /* Remember whether this was a controller, and the one in use, while it was still
                 * attached: its going pauses the game, but not a game played by touch (#5860).
                 * Where touch is off nothing takes over from a controller. */
                const bool lost_controller = s_touch_pad_yields;
                SDL_CloseGamepad(s_pad); s_pad = NULL;
                pad_rescan(ev.gdevice.which);
                touch_pad_follow_pad();
                if (lost_controller) pause_request_latch(SDL3VK_PAUSE_REQUEST_PAD_LOST);
            }
            break;
        }
        case SDL_EVENT_WINDOW_FOCUS_LOST:
            s_keyboard.width = 0;
            aim_reset();
            nk_touch_controls_init(&s_touch);
            dialog_finger_reset();
            s_mouse_held = 0;
            nk_second_stick_state_reset(&s_second_stick);
            s_window_unfocused = true;
            play_time_sync(true, ev.common.timestamp / 1000000);
            focus_pause_event(ev.type);
            break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED:
            s_window_unfocused = false;
            focus_pause_event(ev.type);
            break;
        case SDL_EVENT_MOUSE_BUTTON_UP: {
            /* A release counts wherever the press went, so no click stays held. A tap or a pen
             * lifting is not a mouse button letting go. */
            const int key = mouse_button_key(ev.button.button);
            if (ev.button.which == SDL_TOUCH_MOUSEID || ev.button.which == SDL_PEN_MOUSEID) break;
            if (key != NK_HOST_KEY_NONE) s_mouse_held &= ~(1u << (key - NK_HOST_KEY_MOUSE_FIRST));
            break;
        }
        default: break;
        }
        /* Keep pumping lifecycle and device events, but never queue background
         * presses for the game, the keyboard or an open menu. */
        if (s_app_background) continue;
        if (pad_button_event_is_stale(&ev)) continue;
        /* What was used last, the controller or a finger, decides whether the touch pad shows
         * (#5860), wherever the press goes. */
        bool finger_shows_pad = false;
        if (ev.type == SDL_EVENT_FINGER_DOWN) finger_shows_pad = touch_pad_finger_used(&ev.tfinger);
        else if (ev.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && s_pad &&
                 ev.gbutton.which == SDL_GetGamepadID(s_pad))
            touch_pad_controller_used();
        /* While the overlay has the input every event is its own; nothing reaches the game. */
        if (s_claim_sink) {
            s_claim_sink(&ev, s_claim_user);
            continue;
        }
        switch (ev.type) {
        case SDL_EVENT_KEY_DOWN:
            if (s_text_claim == SDL3VK_TEXT_OSK && osk_key_down(&ev.key)) break;
            /* Esc and F1 ask for the pause and are consumed. While the on-screen keyboard is
             * open Esc cancels it instead; F1 still asks, and the scheduler refuses with the
             * keyboard reason. */
            if ((ev.key.key == SDLK_ESCAPE && !s_text_claim) || ev.key.key == SDLK_F1) {
                if (!ev.key.repeat) pause_request_latch(SDL3VK_PAUSE_REQUEST_USER);
                break;
            }
            if (ev.key.key == SDLK_F3 && !ev.key.repeat) {
                hud_set_mode(sdl3vk_hud_next_mode(s_hud_enabled, s_developer));
            }
            /* F9 turns fast forward on or off (ace.h); the scheduler ignores it outside an
             * Enhanced or Ace run on the paced clock. */
            if (ev.key.key == SDLK_F9 && !ev.key.repeat && !s_text_claim) ace_ff_toggle();
            /* F2 saves a state at the next VBLANK (#2146, replay_checkpoint.h). */
            if (ev.key.key == SDLK_F2 && !ev.key.repeat && !s_text_claim && s_savestate_key_cb)
                s_savestate_key_cb();
            /* F12 saves the next presented picture as a PNG (fbcap.h, screenshot key). */
            if (ev.key.key == SDLK_F12 && !ev.key.repeat) sr_screenshot_request();
            /* While the keyboard is claimed its keys go to the keyboard only: a keyboard Enter that
             * confirms the field must not leave a START pulse behind for the title to see. */
            if (!ev.key.repeat && !s_text_claim) {
                s_button_pulse |= keyboard_button(ev.key.scancode);
                /* Pressed anew after the keyboard closed: the game's own key again. */
                if ((int)ev.key.scancode >= 0 && (int)ev.key.scancode < NK_HOST_KEY_MOUSE_FIRST)
                    s_text_keys[ev.key.scancode] = false;
            }
            if (s_text_claim) {
                int repeats;
                int key = text_entry_key(ev.key.key, screen_keyboard_shown(), &repeats);
                if (key != SDL3VK_KEY_NONE && (!ev.key.repeat || repeats))
                    key_queue_push(key, 0);
            }
            break;
        case SDL_EVENT_KEY_UP:
            if ((int)ev.key.scancode >= 0 && (int)ev.key.scancode < NK_HOST_KEY_MOUSE_FIRST &&
                s_osk_held[ev.key.scancode]) {
                /* The key's text would have come by now: a later one is not its. */
                s_osk_held[ev.key.scancode] = false;
                s_osk_held_text = false;
            }
            break;
        case SDL_EVENT_TEXT_EDITING:
            if (s_text_claim == SDL3VK_TEXT_OSK) s_text_composing = ev.edit.text && *ev.edit.text;
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (s_text_claim && !s_osk_held_text) queue_text_utf8(ev.text.text);
            s_osk_held_text = false;
            s_text_composing = false;
            break;
        case SDL_EVENT_MOUSE_MOTION:
            /* Where fingers are touch controls, the mouse SDL also makes of a finger is not
             * the aim: a stick finger would take the nub from the touch stick. */
            if (s_touch_routed && ev.motion.which == SDL_TOUCH_MOUSEID) break;
            s_mouse_fx += ev.motion.xrel;
            s_mouse_fy += ev.motion.yrel;
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN: {
            /* A click is a key of the profile (#1791): held until its release, and a pulse
             * so a click shorter than one poll still reaches the game. Unbound, it is nothing.
             * A tap or a pen that SDL reports as a mouse is not a mouse button, and a click
             * the on-screen keyboard has is its own. */
            const int key = mouse_button_key(ev.button.button);
            if (key == NK_HOST_KEY_NONE || s_text_claim) break;
            if (ev.button.which == SDL_TOUCH_MOUSEID || ev.button.which == SDL_PEN_MOUSEID) break;
            s_mouse_held |= 1u << (key - NK_HOST_KEY_MOUSE_FIRST);
            s_button_pulse |= sdl3vk_map_key(padscript_active() ? NULL : sdl3vk_get_input_profile(), key);
            break;
        }
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN: {
            /* A press queued by a device that is closed now (a remote a controller just
             * replaced, #4287) is ignored, Guide included (#4517). Events are taken in
             * order, so a press from before the takeover still counts. Every open pad's press
             * is heard (#4982). */
            if (nk_pad_event_from_closed_pad(SDL_GetGamepadFromID(ev.gbutton.which) != NULL,
                                             ev.gbutton.which)) break;
            /* Guide asks for the pause and is consumed, whatever the profile binds to it. */
            if (ev.gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE) {
                pause_request_latch(SDL3VK_PAUSE_REQUEST_USER);
                break;
            }
            uint32_t bit = gamepad_button(ev.gbutton.button);
            s_button_pulse |= bit;
            s_pad_pulse |= bit;
            break;
        }
        case SDL_EVENT_FINGER_DOWN:
        case SDL_EVENT_FINGER_MOTION:
        case SDL_EVENT_FINGER_UP:
        case SDL_EVENT_FINGER_CANCELED:
            if (s_text_claim == SDL3VK_TEXT_DIALOG) dialog_finger(&ev.tfinger);
            if (ev.type == SDL_EVENT_FINGER_DOWN && s_text_claim) {
                if (ev.tfinger.touchID != SDL_MOUSE_TOUCHID && ev.tfinger.touchID != SDL_PEN_TOUCHID &&
                    !padscript_active()) {
                    int cell = keyboard_cell_at(ev.tfinger.x, ev.tfinger.y);
                    if (cell >= 0) key_queue_push(SDL3VK_KEY_CELL, (uint32_t)cell);
                }
            } else if (sdl3vk_touch_routed() && !finger_shows_pad) touch_route(&ev.tfinger);
            break;
        default: break;
        }
    }
    app_edges_apply(UINT64_MAX);
    /* Closed while away: SDL sends no return, so the time away ends here, and with it the hold
     * (sdl3vk_app_backgrounded). */
    if (s_quit_requested && s_app_background) app_away_report(SDL_GetTicksNS());
    pump_end();
    focus_pause_check();

    int key_count = 0;
    const bool *k = s_key_state_fn ? s_key_state_fn(&key_count) : SDL_GetKeyboardState(&key_count);
    /* The profile's keyboard keys (#1299). Its defaults are the GDI front-end's map
     * (gui.c read_keys); SR_PADSCRIPT keeps the defaults, as it does for the gamepad. */
    const NkInputProfile *key_prof = padscript_active() ? NULL : sdl3vk_get_input_profile();
    bool keys[NK_HOST_KEY_LIMIT];
    if (s_pump_input_repair_owed && !s_pump_depth) {
        s_pump_input_repair_owed = 0;
        pump_held_release_input();
    }
    host_key_state(k, key_count, s_mouse_held, keys);
    /* The on-screen keyboard's keys are its own (s_text_keys): neither its buttons nor its
     * stick keys reach the game while it is open, nor a key still held as it closes. */
    for (int i = 0; i < NK_HOST_KEY_MOUSE_FIRST; i++) {
        if (s_text_claim) s_text_keys[i] = keys[i];
        else if (!keys[i]) s_text_keys[i] = false;
        if (s_text_keys[i]) keys[i] = false;
    }
    uint32_t b = sdl3vk_map_keyboard(key_prof, keys, NK_HOST_KEY_LIMIT);
    /* Tab held is fast forward (ace.h), unless the profile binds Tab to a PSP button or the
     * on-screen keyboard has the keys. */
    ace_ff_hold(!s_app_background && !s_text_claim && !s_claim_game_runs && SDL_SCANCODE_TAB < key_count && keys[SDL_SCANCODE_TAB] &&
                            sdl3vk_map_key(key_prof, (int)SDL_SCANCODE_TAB) == 0u);

    uint8_t lx = 128, ly = 128;
    int16_t pad_axes[NK_HOST_AXIS_COUNT];
    int second_x = 0, second_y = 0;      /* the mouse, where it moves the second stick */
    s_pad_present = s_pad != NULL;
    if (s_pad) {
        bool host_buttons[NK_HOST_BUTTON_COUNT];
        int16_t host_axes[NK_HOST_AXIS_COUNT];
        pad_read_all(host_buttons, host_axes);
        host_buttons[NK_HOST_BUTTON_GUIDE] = false;   /* the pause button, never the game's */
        memcpy(pad_axes, host_axes, sizeof pad_axes);
        uint32_t pad_buttons = 0;
        const NkInputProfile *prof = padscript_active() ? NULL : sdl3vk_get_input_profile();
        sdl3vk_map_gamepad(prof, host_buttons, host_axes, &pad_buttons, &lx, &ly);
        touch_pad_watch_controller(prof, host_axes, lx, ly);
        /* While a finger is the stick, an idle controller's drift does not take it over. */
        float stick_x, stick_y;
        if (s_touch_pad_controller && nk_touch_controls_stick_centre(&s_touch, &stick_x, &stick_y))
            lx = ly = 128;
        b |= pad_buttons;
    }
    /* The stick's keyboard keys (#1299): an axis with one of its two keys held goes
     * to its edge; otherwise the controller's stick keeps it. */
    {
        NkInputProfile def_profile;
        const NkInputProfile *stick_prof = key_prof;
        if (!stick_prof) {
            nk_input_profile_init_default(&def_profile);
            stick_prof = &def_profile;
        }
        (void)nk_input_profile_eval_key_analog(stick_prof, keys, NK_HOST_KEY_LIMIT, &lx, &ly);
    }
    /* Mouse aiming (#1791): a moving mouse takes the nub; a still one leaves the controller's
     * and the keyboard's value. Off unless the profile turns it on, and never under SR_PADSCRIPT
     * or while the overlay has the input. */
    {
        const NkInputProfile *aim_prof = padscript_active() ? NULL : sdl3vk_get_input_profile();
        /* A mouse that is to press buttons, with none chosen, is not taken for nothing. */
        const bool aim_on = aim_prof && aim_prof->aim.mouse && !s_claim_sink && !s_window_unfocused &&
                            (!aim_prof->aim.second_stick || nk_second_stick_has_button(&aim_prof->second_stick));
        aim_set_capture(aim_on);
        if (!aim_on) {
            aim_reset();
        } else if (aim_prof->aim.second_stick) {
            uint8_t mx = 128, my = 128;
            aim_poll(&aim_prof->aim, &mx, &my);
            second_x = (int)mx - 128;
            second_y = (int)my - 128;
        } else {
            aim_poll(&aim_prof->aim, &lx, &ly);
        }
    }
    /* Touch controls (#3444 stage 5, #360): the buttons every finger holds, and the touch stick
     * when the controller, the stick keys and the aim all leave the nub centred. Never under
     * SR_PADSCRIPT, nor while the pad is hidden for a controller (#4211): no finger is tracked then
     * anyway (touch_pad_controller_used, touch_route), so this check is a second guard by design. */
    if (!padscript_active() && !s_touch_pad_yields) {
        uint32_t touch_buttons = 0;
        uint8_t touch_lx = 128, touch_ly = 128;
        nk_touch_controls_sample(&s_touch, &touch_buttons, &touch_lx, &touch_ly);
        b |= touch_buttons;
        if (lx == 128 && ly == 128) {
            lx = touch_lx;
            ly = touch_ly;
        }
    }
    b |= second_stick_poll(key_prof, s_pad ? pad_axes : NULL, second_x, second_y, b);
    s_raw_buttons = b;
    s_raw_lx = lx; s_raw_ly = ly;
    nk_input_gate_apply(&s_gate, &b, &s_button_pulse, &lx, &ly);
    nk_input_gate_apply(&s_gate, NULL, &s_pad_pulse, NULL, NULL);
    uint32_t published = b | s_button_pulse;
    if (getenv("SR_INLOG")) {
        static uint32_t previous_published;
        if (published != previous_published)
        fprintf(stderr, "sdl_input: buttons 0x%04x -> 0x%04x pad=%d lx=%u ly=%u\n",
                previous_published, published, s_pad != NULL, lx, ly);
        previous_published = published;
    }
    s_buttons = b;
    s_lx = lx; s_ly = ly;
    if (s_quit_requested) *quit = 1;
    s_poll_end_ns = SDL_GetTicksNS();
}

/* Event pumping reaches Java on Android (SDL's device polling, text input, rumble), and the JVM
   accepts a JNI call only from the stack it registered for the thread, so a present or a
   controller read made from a guest coroutine pumps on the thread's own stack (sr_coro.h). On
   the desktop backends this is a plain call. */
/* The display may sleep unless the game is being played (#3750). SDL keeps it awake from video
 * start; a paused game (sdl3vk_set_play_paused) or a minimised or backgrounded window gives the
 * system its screen saver and display sleep back, and play takes them again. Checked after every
 * event pump, so a minimise or restore is seen at the next frame; SDL is told only of a change. */
static int s_play_paused;
static NkPlayTime s_play_time;
static char s_play_path[NK_MAX_PATH];
static bool s_play_checked;

static void play_time_sync(bool leaving, uint64_t now) {
    if (!s_play_checked && !leaving && s_win) {
        s_play_checked = true;
        const char *id = getenv("SR_DISC_ID"), *digest = getenv("SR_DISC_DIGEST");
        if (id && *id && !nk_input_profile_padscript_active()) {
            /* nk_launch appends the SHA-1 and CRC after the optional file stamp. */
            char sha1[41] = "";
            if (digest && (strlen(digest) == 112 || strlen(digest) == 48))
                memcpy(sha1, digest + strlen(digest) - 48, 40);
#ifdef _WIN32
            const char *root = SDL_getenv("SR_USER_DATA_ROOT"); /* UTF-8 */
#else
            const char *root = getenv("SR_USER_DATA_ROOT");
#endif
            if (!nk_play_time_path(s_play_path, root, id, sha1, true)) {
                s_play_path[0] = 0;
                fprintf(stderr, "Play time could not be saved.\n");
            }
        }
    }
    if (!s_play_path[0]) return;
    SDL_WindowFlags flags = s_win ? SDL_GetWindowFlags(s_win) : 0;
    if (!nk_play_time_tick(&s_play_time, s_play_path, now,
                           !leaving && !s_window_unfocused && (flags & SDL_WINDOW_INPUT_FOCUS),
                           sdl3vk_window_minimized() || (flags & SDL_WINDOW_HIDDEN), s_play_paused))
        fprintf(stderr, "Play time could not be saved.\n");
}

static int s_display_kept_awake = -1;   /* what SDL was last told: 1 awake, 0 may sleep, -1 not yet */

static int touch_edges(int edges[NK_TOUCH_EDGE_INTS]) {
    float w = 0, h = 0;
    NkTouchArea area = {0};
    if (touch_pad_active() && !padscript_active()) touch_window_area(&w, &h, &area);
    return nk_touch_edges(&area, w, h, touch_layouts(w, h), edges);
}

#ifdef SDL_PLATFORM_ANDROID
static void android_play_state(void *arg) {
    static int last_playing = -1, last_count, last_edges[NK_TOUCH_EDGE_INTS];
    const int playing = *(int *)arg;
    int edges[NK_TOUCH_EDGE_INTS];
    const int count = playing ? touch_edges(edges) : 0;
    if (playing == last_playing && count == last_count &&
        !memcmp(edges, last_edges, count * sizeof(int))) return;
    JNIEnv *env = SDL_GetAndroidJNIEnv();
    if (!env) return;
    jobject activity = SDL_GetAndroidActivity();
    if (!activity) return;
    jclass cls = (*env)->GetObjectClass(env, activity);
    jmethodID set = cls ? (*env)->GetMethodID(env, cls, "setPlayState", "(Z[I)V") : NULL;
    jintArray rects = set ? (*env)->NewIntArray(env, count) : NULL;
    if (rects) {
        if (count) (*env)->SetIntArrayRegion(env, rects, 0, count, edges);
        if (!(*env)->ExceptionCheck(env))
            (*env)->CallVoidMethod(env, activity, set, playing, rects);
    }
    if (!rects || (*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
        fprintf(stderr, "sdl3vk: could not send play state to TitleActivity\n");
    }
    if (rects) (*env)->DeleteLocalRef(env, rects);
    if (cls) (*env)->DeleteLocalRef(env, cls);
    (*env)->DeleteLocalRef(env, activity);
    last_playing = playing;
    last_count = count;
    memcpy(last_edges, edges, count * sizeof(int));
}
#endif

/* Run on the thread's own stack (sr_coro_call_on_thread_stack): on Android the setting goes
 * through Java. */
static void display_awake_on_this_stack(void *arg) {
    int *awake = (int *)arg;
    if (!(*awake ? SDL_DisableScreenSaver() : SDL_EnableScreenSaver())) *awake = -1;
}

static void display_awake_sync(void) {
    if (!SDL_WasInit(SDL_INIT_VIDEO)) return;
    play_time_sync(false, SDL_GetTicks());
    const int awake = !s_play_paused && !sdl3vk_window_minimized();
#ifdef SDL_PLATFORM_ANDROID
    int playing = awake && !s_quit_requested;
    if (s_win) sr_coro_call_on_thread_stack(android_play_state, &playing);
#endif
    if (awake == s_display_kept_awake) return;
    int result = awake;
    sr_coro_call_on_thread_stack(display_awake_on_this_stack, &result);
    /* SDL records the request even when the video driver cannot pass it on (it then says the
     * operation is unsupported), so the request is what is remembered; the log says it once. */
    s_display_kept_awake = awake;
    static int reported;
    if (result < 0 && !reported) {
        reported = 1;
        fprintf(stderr, "sdl3vk: the display's sleep setting could not be passed on: %s\n",
                SDL_GetError());
    }
}

void sdl3vk_set_play_paused(int paused) {
    s_play_paused = paused != 0;
    display_awake_sync();
}

static void poll_input(int *quit) {
    sr_coro_call_on_thread_stack(poll_input_on_this_stack, quit);
    display_awake_sync();
}

bool sdl3vk_uses_cpu(void) { return s_dev && s_cpu_device; }

uint32_t sdl3vk_missing_features_for(const Sdl3VkFeatureSupport *support, bool gpu_ge_asked,
                                     bool gpu_tnl_asked, int requested_af, bool interlock_asked) {
    uint32_t missing = 0u;
    if (!support || !gpu_ge_asked) return 0u;
    if (requested_af > 0) {
        if (!support->sampler_anisotropy)
            missing |= 1u << NK_RENDER_FEATURE_SAMPLER_ANISOTROPY;
        else if (support->max_sampler_anisotropy < (float)requested_af)
            missing |= 1u << NK_RENDER_FEATURE_ANISOTROPY_LEVEL;
    }
    /* A failed query is unknown, and an absent extension leaves its feature bits unqueried. */
    if (support->extensions_known) {
        if (gpu_tnl_asked) {
            if (!support->float_controls) missing |= 1u << NK_RENDER_FEATURE_FLOAT_CONTROLS;
            else if (!support->denorm_preserve_f32) missing |= 1u << NK_RENDER_FEATURE_DENORM_PRESERVE_F32;
        }
        if (interlock_asked) {
            if (!support->interlock) missing |= 1u << NK_RENDER_FEATURE_INTERLOCK;
            else {
                if (!support->pixel_interlock) missing |= 1u << NK_RENDER_FEATURE_PIXEL_INTERLOCK;
                if (!support->fragment_stores_atomics) missing |= 1u << NK_RENDER_FEATURE_FRAGMENT_STORES_ATOMICS;
                if (!support->rgba8_storage) missing |= 1u << NK_RENDER_FEATURE_RGBA8_STORAGE;
            }
        }
    }
    return missing;
}

uint32_t sdl3vk_missing_features(bool gpu_ge_asked, bool gpu_tnl_asked) {
    return s_dev ? sdl3vk_missing_features_for(&s_feature_support, gpu_ge_asked, gpu_tnl_asked,
                                               s_requested_af, s_interlock_asked) : 0u;
}

/* The passes that draw with the presenter's device (the in-game UI, smooth motion, FSR 1, Anime4K)
 * load their calls through get_instance_proc_addr below. The two waits they make get these: a lost
 * device is reported as every other is (sdl3vk_device_lost_at), and is not waited for. */
static VKAPI_ATTR VkResult VKAPI_CALL device_wait_idle(VkDevice dev) {
    if (sdl3vk_device_lost()) return VK_ERROR_DEVICE_LOST;
    const VkResult r = vkDeviceWaitIdle(dev);
    (void)vk_failed(r, "a drawing pass's vkDeviceWaitIdle");
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL queue_wait_idle(VkQueue queue) {
    if (sdl3vk_device_lost()) return VK_ERROR_DEVICE_LOST;
    const VkResult r = vkQueueWaitIdle(queue);
    (void)vk_failed(r, "a drawing pass's vkQueueWaitIdle");
    return r;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL device_proc_addr(VkDevice dev, const char *name) {
    if (name && strcmp(name, "vkDeviceWaitIdle") == 0) return (PFN_vkVoidFunction)device_wait_idle;
    if (name && strcmp(name, "vkQueueWaitIdle") == 0) return (PFN_vkVoidFunction)queue_wait_idle;
    return vkGetDeviceProcAddr(dev, name);
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL instance_proc_addr(VkInstance inst, const char *name) {
    if (name && strcmp(name, "vkGetDeviceProcAddr") == 0) return (PFN_vkVoidFunction)device_proc_addr;
    return vkGetInstanceProcAddr(inst, name);
}

int sdl3vk_get_vk(Sdl3VkInfo *out) {
    if (!s_dev || !out) return 0;
    out->instance = (void *)s_inst;
    out->physical = (void *)s_pdev;
    out->device   = (void *)s_dev;
    out->queue    = (void *)s_queue;
    out->queue_family = s_qfam;
    out->denorm_preserve_f32 = s_denorm_preserve_f32;
    out->get_instance_proc_addr = (void *)instance_proc_addr;
    out->dst_read = s_dst_read;
    out->instance_extensions = s_inst_extensions;
    out->instance_flags = s_inst_flags;
    out->device_extensions = s_dev_extensions;
    out->device_features = s_dev_features;
    out->device_features2 = s_dev_features2;
    out->present_ids = s_present_ids;
    out->portability_subset = s_portability_subset;
    out->dynamic_state = s_dynamic_state;
    out->cache_control = s_cache_control;
    return 1;
}

uint32_t sdl3vk_buttons(void) { return s_buttons | s_button_pulse; }
uint32_t sdl3vk_consume_button_pulses(void) {
    const uint32_t pulses = s_button_pulse;
    s_button_pulse = 0;
    return pulses;
}
void sdl3vk_analog(uint8_t *lx, uint8_t *ly) { if (lx) *lx = s_lx; if (ly) *ly = s_ly; }
int  sdl3vk_pad_present(void) { return s_pad_present; }
uint32_t sdl3vk_pad_in_use(void) { return s_pad ? (uint32_t)SDL_GetGamepadID(s_pad) : 0u; }
int  sdl3vk_last_input_touch(void) { return s_last_input_touch; }

uint32_t sdl3vk_take_pad_pulses(void) {
    uint32_t pulses = s_pad_pulse;
    s_pad_pulse = 0;
    return pulses;
}

int sdl3vk_take_pause_request(void) {
    int request = s_pause_request;
    s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
    return request;
}

void sdl3vk_retry_focus_pause(void) {
    if (s_focus_pause != FOCUS_PAUSE_ASKED) return;
    s_focus_pause = FOCUS_PAUSE_WAITING;
    s_focus_lost_ns = s_focus_clock_ns();
}

/* Not once the app is closed: no return comes then, and a hold that waited for one would keep the
 * game from its own exit, whose time limit counts guest time (sr_exit_request_stop_due). */
int sdl3vk_app_backgrounded(void) { return s_app_background && !s_quit_requested; }

unsigned sdl3vk_take_away_periods(SrAwayPeriod *out, unsigned cap) {
    const size_t left = s_away_period_n - s_away_period_next;
    const unsigned n = left < cap ? (unsigned)left : cap;
    for (unsigned i = 0; i < n; i++) out[i] = s_away_periods[s_away_period_next++];
    if (s_away_period_next == s_away_period_n) s_away_period_next = s_away_period_n = 0;
    return n;
}

void sdl3vk_set_input_claim(Sdl3VkInputSink sink, void *user) {
    if (sink) {
        if (!s_claim_sink) {
            nk_input_gate_claim(&s_gate);
            s_claim_saved_pulse = s_button_pulse;
            s_claim_saved_pad_pulse = s_pad_pulse;
            s_button_pulse = 0;
            s_pad_pulse = 0;
            s_pause_request = SDL3VK_PAUSE_REQUEST_NONE;
            if (s_focus_pause == FOCUS_PAUSE_WAITING) s_focus_pause = FOCUS_PAUSE_IDLE;
        }
        s_claim_sink = sink;
        s_claim_user = user;
        nk_touch_controls_init(&s_touch);
        dialog_finger_reset();
        s_buttons = 0;
        s_lx = 128; s_ly = 128;
        return;
    }
    if (!s_claim_sink) return;
    s_claim_sink = NULL;
    s_claim_user = NULL;
    s_claim_game_runs = false;
    nk_input_gate_release(&s_gate, s_raw_buttons, s_raw_lx, s_raw_ly);
    s_button_pulse = s_claim_saved_pulse & ~s_gate.hidden;
    s_pad_pulse = s_claim_saved_pad_pulse & ~s_gate.hidden;
    s_claim_saved_pulse = 0;
    s_claim_saved_pad_pulse = 0;
    uint32_t held = s_raw_buttons;
    uint8_t lx = s_raw_lx, ly = s_raw_ly;
    nk_input_gate_apply(&s_gate, &held, &s_button_pulse, &lx, &ly);
    s_buttons = held;
    s_lx = lx; s_ly = ly;
}

void sdl3vk_claim_over_running_game(void) {
    if (!s_claim_sink) return;
    s_claim_game_runs = true;
    s_claim_saved_pulse = 0;
    s_claim_saved_pad_pulse = 0;
}

int sdl3vk_input_claimed(void) { return s_claim_sink != NULL; }

/* Android shows and hides its system keyboard through Java, so the switch goes through the
 * thread stack as event pumping does (poll_input). The keyboard and the system dialogs claim the
 * text input from the guest's VBLANK, on a guest coroutine. */
static int s_text_area_y0, s_text_area_y1;   /* frame rows kept above a screen keyboard */

static int text_area_rect_scaled(const Sdl3VkPresentPlan *plan, double image_w, double image_h,
                                 SDL_Point window, int y0, int y1, int *x, int *y, int *w, int *h) {
    if (!plan || plan->w <= 0 || plan->h <= 0 || !(image_w > 0.0) || !(image_h > 0.0))
        return 0;
    if (y0 < 0) y0 = 0;
    if (y1 > PSP_H) y1 = PSP_H;
    if (y1 <= y0) return 0;
    /* Frame rows to swapchain pixels by the picture's own scale, then map each axis to
     * window points before rounding the rectangle outward. */
    const double top = plan->y + (double)y0 * plan->h / PSP_H;
    const double bottom = plan->y + (double)y1 * plan->h / PSP_H;
    const int rx = (int)floor((double)plan->x * window.x / image_w);
    const int ry = (int)floor(top * window.y / image_h);
    const int rr = (int)ceil(((double)plan->x + plan->w) * window.x / image_w);
    const int rb = (int)ceil(bottom * window.y / image_h);
    if (x) *x = rx;
    if (y) *y = ry;
    if (w) *w = rr - rx;
    if (h) *h = rb - ry;
    return 1;
}

int sdl3vk_text_area_rect(const Sdl3VkPresentPlan *plan, float pixels_per_point, int y0, int y1,
                          int *x, int *y, int *w, int *h) {
    return text_area_rect_scaled(plan, pixels_per_point, pixels_per_point, (SDL_Point){ 1, 1 },
                                 y0, y1, x, y, w, h);
}

void sdl3vk_set_text_area_rows(int y0, int y1) {
    if (y1 <= y0) s_keyboard.width = 0;
    s_text_area_y0 = y0;
    s_text_area_y1 = y1;
}

#ifdef SR_VIDEOREC_SELFTEST
/* Intercept only SDL's point query in the setter. A pixel query must still see the real
 * offscreen drawable, even when the test simulates a high-density window. */
static SDL_Point s_selftest_text_area_window_size;

static bool selftest_get_window_size(SDL_Window *window, int *w, int *h) {
    if (s_selftest_text_area_window_size.x > 0) {
        *w = s_selftest_text_area_window_size.x;
        *h = s_selftest_text_area_window_size.y;
        return true;
    }
    return SDL_GetWindowSize(window, w, h);
}
#define SDL_GetWindowSize selftest_get_window_size
#endif

/* SDL hands the text input area to Android when the screen keyboard is shown, which pans the
 * window so the area stays above it; set it first. No area set leaves SDL's default. */
static void set_text_input_area(void) {
    SDL_Rect area;
    int pw = 0, ph = 0, ww = 0, wh = 0;
    if (s_text_area_y1 <= s_text_area_y0) {
        (void)SDL_SetTextInputArea(s_win, NULL, 0);
        return;
    }
    if (!SDL_GetWindowSizeInPixels(s_win, &pw, &ph) || !SDL_GetWindowSize(s_win, &ww, &wh) ||
        pw <= 0 || ph <= 0 || ww <= 0 || wh <= 0)
        return;
    const int dw = s_swap_ext.width ? (int)s_swap_ext.width : pw;
    const int dh = s_swap_ext.height ? (int)s_swap_ext.height : ph;
    /* The picture's real place, clear of a display cutout (#4038), so the area is where it is drawn. */
    const Sdl3VkPresentPlan plan = sdl3vk_window_plan(PSP_W, PSP_H, dw, dh);
    if (text_area_rect_scaled(&plan, dw, dh, (SDL_Point){ ww, wh }, s_text_area_y0, s_text_area_y1,
                              &area.x, &area.y, &area.w, &area.h))
        (void)SDL_SetTextInputArea(s_win, &area, 0);
}

#ifdef SR_VIDEOREC_SELFTEST
#undef SDL_GetWindowSize
#endif

#ifdef SR_VIDEOREC_SELFTEST
/* The offscreen driver has no screen keyboard, so the test keeps SDL's own rule
 * (AutoShowingScreenKeyboard, no physical keyboard): a start shows it and a stop hides it unless
 * the hint says no. */
static int s_selftest_screen_keyboard;
static void selftest_text_input_switched(int started) {
    const char *hint = SDL_GetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
    if (!hint || strcmp(hint, "0") != 0) s_selftest_screen_keyboard = started;
}
#else
#define selftest_text_input_switched(started) ((void)0)
#endif

/* The text input for a claim (SDL3VK_TEXT_*). SDL reads the hint at each start and stop, and a
 * start while the input is already on still shows the screen keyboard, so a dialog that hands
 * over to the in-window keyboard opens it then and not before (#5513). */
static void set_text_input_on_this_stack(void *arg) {
    const int mode = *(const int *)arg;
    if (mode == SDL3VK_TEXT_OSK) {
        (void)SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
        set_text_input_area();
        SDL_StartTextInput(s_win);
        selftest_text_input_switched(1);
        return;
    }
    SDL_StopTextInput(s_win);   /* a screen keyboard the in-window keyboard opened goes too */
    selftest_text_input_switched(0);
    if (mode == SDL3VK_TEXT_DIALOG) {
        (void)SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
        SDL_StartTextInput(s_win);
        selftest_text_input_switched(1);
    } else {
        (void)SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
    }
}

/* Start or stop the window's text input with the keyboard. Claiming also clears any queued
 * keys, so a keyboard opened now does not act on keys pressed before it. */
void sdl3vk_set_text_claim(int mode) {
    if (mode == s_text_claim) return;
    const int was_on = s_text_claim != SDL3VK_TEXT_NONE;
    int on = mode != SDL3VK_TEXT_NONE;
    s_keyboard.width = 0;
    s_text_claim = mode;
    dialog_finger_reset();
    osk_key_reset();
    if (mode == SDL3VK_TEXT_OSK) osk_hold_open_keys();
    if (on && !was_on) {          /* a dialog handing over to the keyboard keeps what is queued */
        s_key_head = 0;
        s_key_count = 0;
        /* A finger holding a button lets go: the game keeps none of it while the keyboard is
         * open, nor after, as with a key held then. */
        nk_touch_controls_init(&s_touch);
    }
    if (s_win) sr_coro_call_on_thread_stack(set_text_input_on_this_stack, &mode);
}

int sdl3vk_take_key_events(Sdl3VkKeyEvent *out, int max) {
    int n = 0;
    while (n < max && s_key_count > 0) {
        out[n++] = s_key_queue[s_key_head];
        s_key_head = (s_key_head + 1) % KEY_QUEUE_CAP;
        s_key_count--;
    }
    return n;
}

/* ---- present ------------------------------------------------------------------------ */

static void barrier(VkCommandBuffer cmd, VkImage img,
                    VkImageLayout from, VkImageLayout to,
                    VkAccessFlags src_acc, VkAccessFlags dst_acc,
                    VkPipelineStageFlags src_st, VkPipelineStageFlags dst_st) {
    VkImageMemoryBarrier mb = { .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    mb.srcAccessMask = src_acc;
    mb.dstAccessMask = dst_acc;
    mb.oldLayout = from;
    mb.newLayout = to;
    mb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    mb.image = img;
    mb.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    mb.subresourceRange.levelCount = 1;
    mb.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(cmd, src_st, dst_st, 0, 0, NULL, 0, NULL, 1, &mb);
}

/* The image a frame draws the window into: swapchain image idx, or the HDR pass's picture. From
 * present_canvas_begin to present_canvas_finish it is in TRANSFER_DST_OPTIMAL; the second leaves
 * the swapchain image ready to present. */
static VkImage present_canvas(uint32_t idx) {
    return s_hdr_on ? hdr_picture(s_hdr) : s_swap_img[idx];
}

static void present_canvas_begin(VkCommandBuffer cmd, uint32_t idx) {
    if (s_hdr_on) { hdr_begin(s_hdr, cmd); return; }
    barrier(cmd, s_swap_img[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
}

static void present_canvas_finish(VkCommandBuffer cmd, uint32_t idx) {
    if (s_hdr_on) {
        barrier(cmd, s_swap_img[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        hdr_encode(s_hdr, cmd, s_swap_img[idx], (float)s_hdr_nits, s_hdr_red_high);
    }
#ifdef SR_WINDOW_SELFTEST
    window_record(cmd, s_swap_img[idx]);
#endif
    barrier(cmd, s_swap_img[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_WRITE_BIT, 0,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
}

/* Common present: blit `src` (already TRANSFER_SRC_OPTIMAL; srcw x srch source region)
 * onto the swapchain with aspect-correct letterboxing. upload!=NULL additionally
 * records the staging->s_fbimg copy first (the CPU framebuffer path). */
int sdl3vk_poll(void) {
    int quit = 0;
    poll_input(&quit);
    return quit ? 0 : 1;
}

/* ---- present-source capture (issue #57): the Vulkan readback ---------------------------
 * The capture state machine and the P6 publisher live in fbcap.c, the one owner of capture
 * state. This presenter owns only what is Vulkan-specific: recording a readback of the
 * presentation source inside the presenting submit, and handing the completed readback to
 * fbcap.c with its source label (CPU framebuffer image or GE render target) and byte order. */

/* One host-mapped readback buffer. File captures and picture probes each have their own: a
 * file capture is read back and published inside its present, while a probe is read after
 * the present (fbcap.h, deferred probe readback), so a file capture armed for the next
 * present must not overwrite a probe's pixels before they are read. */
typedef struct CapBuffer {
    VkBuffer buf;
    VkDeviceMemory mem;
    void *map;
    uint64_t alloc;              /* allocated byte capacity (grows on demand) */
    int noncoherent;             /* memory type lacks HOST_COHERENT */
    uint32_t mem_flags;          /* VkMemoryPropertyFlags of the chosen memory type */
} CapBuffer;

static CapBuffer s_cap;                   /* file captures */
static CapBuffer s_probe;                 /* picture probes */
static uint32_t s_cap_w;                  /* row width of the recorded file readback */
static sr_cap_order s_cap_order;          /* byte order of the recorded file readback */
static uint32_t s_probe_w;                /* row width of the deferred probe readback */
static sr_cap_order s_probe_order;
static PresentFrame *s_probe_frame;       /* the frame whose submit carries the probe's copy */

static void cap_free_buffer(CapBuffer *c) {
    if (c->map) vkUnmapMemory(s_dev, c->mem);
    if (c->buf) vkDestroyBuffer(s_dev, c->buf, NULL);
    if (c->mem) vkFreeMemory(s_dev, c->mem, NULL);
    memset(c, 0, sizeof *c);
}

/* The memory type for a buffer the CPU reads back, from the device's per-type property flags
 * and the buffer's allowed type bits. A HOST_CACHED type comes first: the first
 * HOST_VISIBLE|HOST_COHERENT type is usually uncached write-combined memory, where every CPU
 * read goes to memory, and reading a 4x frame back from it took about a second (#1296). In
 * order: cached and coherent; cached (*noncoherent set: invalidate after the copy fence);
 * coherent; any host-visible type. UINT32_MAX when no type is host-visible. This is not
 * gegpu_pick_host_mem_type (ge_gpu.c), which the GE readbacks use: that one takes only
 * coherent types (cached and coherent, else the first coherent one), because nothing there
 * invalidates a mapped range, so the two can choose different types on the same device. */
static uint32_t cap_pick_mem_type(const uint32_t *type_flags, uint32_t type_count,
                                  uint32_t allowed_bits, int *noncoherent) {
    static const uint32_t want[4] = {
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
            VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
    };
    for (unsigned k = 0; k < 4u; k++)
        for (uint32_t i = 0; i < type_count && i < 32u; i++)
            if ((allowed_bits & (1u << i)) && (type_flags[i] & want[k]) == want[k]) {
                if (noncoherent)
                    *noncoherent = (type_flags[i] & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0u;
                return i;
            }
    return UINT32_MAX;
}

/* The readback buffer is allocated from THIS buffer's own VkBufferMemoryRequirements
 * (size/alignment/memory-type bits) -- never from another object's requirements -- and is
 * grown lazily. The memory type comes from cap_pick_mem_type; on a non-coherent type the
 * host must invalidate the mapped range after the copy fence completes
 * (cap_invalidate_readback). */
static int cap_ensure(CapBuffer *c, uint32_t w, uint32_t h) {
    uint64_t need = (uint64_t)w * (uint64_t)h * 4u;
    if (need == 0 || need > UINT32_MAX) return 0;
    if (c->buf && need <= c->alloc) return 1;
    cap_free_buffer(c);
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = (VkDeviceSize)need;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(s_dev, &bci, NULL, &c->buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(s_dev, c->buf, &mr);
    if (need > mr.size) { cap_free_buffer(c); return 0; }
    VkPhysicalDeviceMemoryProperties mp;
    vkGetPhysicalDeviceMemoryProperties(s_pdev, &mp);
    uint32_t type_flags[VK_MAX_MEMORY_TYPES];
    for (uint32_t i = 0; i < mp.memoryTypeCount && i < VK_MAX_MEMORY_TYPES; i++)
        type_flags[i] = (uint32_t)mp.memoryTypes[i].propertyFlags;
    uint32_t mtype = cap_pick_mem_type(type_flags, mp.memoryTypeCount, mr.memoryTypeBits,
                                       &c->noncoherent);
    if (mtype == UINT32_MAX) { cap_free_buffer(c); return 0; }
    c->mem_flags = type_flags[mtype];
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = mtype;
    if (vkAllocateMemory(s_dev, &mai, NULL, &c->mem) != VK_SUCCESS ||
        vkBindBufferMemory(s_dev, c->buf, c->mem, 0) != VK_SUCCESS ||
        vkMapMemory(s_dev, c->mem, 0, VK_WHOLE_SIZE, 0, &c->map) != VK_SUCCESS) {
        cap_free_buffer(c);
        return 0;
    }
    c->alloc = need;
    return 1;
}

/* Recorded in the SAME command buffer that presents the frame, after the present blit.
 * The source image is still TRANSFER_SRC_OPTIMAL -- its content is what the presentation
 * engine receives -- so no layout transition is needed and nothing is discarded. The
 * buffer rows are tightly packed (no bufferRowLength), so the mapped pitch is w*4. */
static int cap_record(VkCommandBuffer cmd, const CapBuffer *c, VkImage src, int srcw, int srch) {
    if (!src || !c->buf) return 0;
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = (uint32_t)srcw;
    bic.imageExtent.height = (uint32_t)srch;
    bic.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           c->buf, 1, &bic);
    VkBufferMemoryBarrier bb = { .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
    bb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    bb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    bb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bb.buffer = c->buf;
    bb.offset = 0;
    bb.size = VK_WHOLE_SIZE;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                         0, 0, NULL, 1, &bb, 0, NULL);
    return 1;
}

/* Invalidate the mapped readback range after the copy fence completes, so the host reads
 * the GPU's writes on non-coherent memory. The pixels are then handed to fbcap.c. */
static int cap_invalidate_readback(const CapBuffer *c) {
    if (!c->buf || !c->map) return 0;
    if (!c->noncoherent) return 1;
    VkMappedMemoryRange rng = { .sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE };
    rng.memory = c->mem;
    rng.offset = 0;
    rng.size = VK_WHOLE_SIZE;
    return vkInvalidateMappedMemoryRanges(s_dev, 1, &rng) == VK_SUCCESS;
}

/* Finish the in-flight picture probe (fbcap.h, deferred probe readback): publish its
 * readback once the fence of the frame that carries the copy has signalled. Without block it
 * never waits: a frame still on the GPU leaves the probe in flight (0). With block it waits on
 * that frame's fence, as present_common's slot reuse would. A failed wait or invalidate drops
 * the probe without a result. Returns 1 when the probe is no longer in flight. Every present
 * calls it right after waiting its own slot, before the slot's fence is reset for reuse, so
 * the probe is published before the frame that carries it is recorded again. */
static int cap_probe_resolve(int block) {
    if (!sr_capture_probe_in_flight()) return 0;
    PresentFrame *f = s_probe_frame;
    if (!f) {
        sr_capture_probe_drop("no frame carries the readback");
        return 1;
    }
    if (f->submitted) {
        if (block) {
            if (!wait_present_frame(f)) {
                s_probe_frame = NULL;
                sr_capture_probe_drop("readback fence wait failed");
                return 1;
            }
        } else {
            VkResult st = vkGetFenceStatus(s_dev, f->fence);
            if (st == VK_NOT_READY) return 0;
            if (vk_failed(st, "the picture probe's vkGetFenceStatus")) {
                s_probe_frame = NULL;
                sr_capture_probe_drop("readback fence status failed");
                return 1;
            }
        }
    }
    s_probe_frame = NULL;
    if (!cap_invalidate_readback(&s_probe)) {
        sr_capture_probe_drop("readback invalidate failed");
        return 1;
    }
    (void)sr_capture_publish_probe(s_probe.map, s_probe_w * 4u, s_probe_order);
    return 1;
}

typedef enum PresentDisposition {
    PRESENT_OK,
    PRESENT_ENQUEUED_REBUILD,
    PRESENT_OUT_OF_DATE,
    PRESENT_SURFACE_LOST,
    PRESENT_NOT_ENQUEUED,
    PRESENT_TERMINAL,
    PRESENT_UNCLASSIFIED
} PresentDisposition;

static int is_enqueued_present(PresentDisposition disp) {
    return (disp == PRESENT_OK ||
            disp == PRESENT_ENQUEUED_REBUILD ||
            disp == PRESENT_OUT_OF_DATE ||
            disp == PRESENT_SURFACE_LOST);
}

static PresentDisposition classify_present(VkResult pr, int *out_presented, const char **out_why) {
    switch (pr) {
    case VK_SUCCESS:
        *out_presented = 1;
        *out_why = "vkQueuePresentKHR succeeded";
        return PRESENT_OK;

    case VK_SUBOPTIMAL_KHR:
        *out_presented = 1;
        *out_why = "swapchain suboptimal; enqueued rebuild requested";
        return PRESENT_ENQUEUED_REBUILD;

    case VK_ERROR_OUT_OF_DATE_KHR:
        *out_presented = 0;
        *out_why = "swapchain out of date";
        return PRESENT_OUT_OF_DATE;

    case VK_ERROR_SURFACE_LOST_KHR:
        *out_presented = 0;
        *out_why = "vkQueuePresentKHR failed with VK_ERROR_SURFACE_LOST_KHR";
        return PRESENT_SURFACE_LOST;

    case VK_ERROR_OUT_OF_HOST_MEMORY:
        *out_presented = 0;
        *out_why = "vkQueuePresentKHR failed with VK_ERROR_OUT_OF_HOST_MEMORY";
        return PRESENT_NOT_ENQUEUED;

    case VK_ERROR_OUT_OF_DEVICE_MEMORY:
        *out_presented = 0;
        *out_why = "vkQueuePresentKHR failed with VK_ERROR_OUT_OF_DEVICE_MEMORY";
        return PRESENT_NOT_ENQUEUED;

    case VK_ERROR_DEVICE_LOST:
        *out_presented = 0;
        *out_why = "vkQueuePresentKHR failed with VK_ERROR_DEVICE_LOST";
        return PRESENT_TERMINAL;

    default:
        *out_presented = 0;
        *out_why = "vkQueuePresentKHR failed with unclassified error";
        return PRESENT_UNCLASSIFIED;
    }
}

/* A present that was not enqueued left image idx's present semaphore signalled with no wait
 * pending: once the frame's submit (the signal) is done, the semaphore is replaced. */
static int recover_unenqueued_present(PresentFrame *f, uint32_t idx) {
    if (!s_dev) return 0;
    if (!wait_present_frame(f)) return 0;   /* a failed wait leaves the renderer terminal */
    if (s_swap_sem_done[idx]) {
        vkDestroySemaphore(s_dev, s_swap_sem_done[idx], NULL);
        s_swap_sem_done[idx] = VK_NULL_HANDLE;
    }
    VkSemaphoreCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    if (vkCreateSemaphore(s_dev, &sci, NULL, &s_swap_sem_done[idx]) != VK_SUCCESS) {
        s_renderer_terminal = 1;
        return 0;
    }
    s_frame_sem_gen++;
    return 1;
}

/* Presentation filter selection policy (issue #68): nearest filtering for exact integer
 * source->viewport scaling (1:1, 2x, 3x, etc.), which eliminates bilinear blur on 2x/integer
 * scaling while preserving pixel crispness; linear filtering for fractional/non-integer scaling
 * to avoid uneven pixel stepping/aliasing. */
static VkFilter sdl3vk_present_filter(int srcw, int srch, int vw, int vh) {
    if (srcw > 0 && srch > 0 && vw > 0 && vh > 0 &&
        (vw % srcw == 0) && (vh % srch == 0) &&
        (vw / srcw == vh / srch)) {
        return VK_FILTER_NEAREST;
    }
    return VK_FILTER_LINEAR;
}

int sdl3vk_parse_present_scaling(const char *value) {
    if (!value || !value[0] || strcmp(value, "sharp") == 0) return SDL3VK_SCALING_SHARP;
    if (strcmp(value, "integer") == 0) return SDL3VK_SCALING_INTEGER;
    if (strcmp(value, "bilinear") == 0) return SDL3VK_SCALING_BILINEAR;
    return -1;
}

int sdl3vk_parse_dst_read(const char *value) {
    if (!value || !value[0]) return -2;
    if (strcmp(value, "snapshot") == 0) return SDL3VK_DST_READ_SNAPSHOT;
    if (strcmp(value, "interlock") == 0) return SDL3VK_DST_READ_INTERLOCK;
    return -1;
}

Sdl3VkPresentPlan sdl3vk_present_plan(int mode, int srcw, int srch, int dw, int dh, int max_dim) {
    Sdl3VkPresentPlan p = { 0, 0, 0, 0, 1, 0 };
    if (srcw <= 0 || srch <= 0 || dw <= 0 || dh <= 0) return p;
    /* Aspect-correct fit of the source, letterboxed. Every 480k x 272k source fits as the PSP
     * picture always did (the same ratio, so the same integer results); a widescreen Fill
     * picture (480 + 2D) x 272 fits its own, wider shape. */
    int vw = dw, vh = (int)((long long)dw * srch / srcw);
    if (vh > dh) { vh = dh; vw = (int)((long long)dh * srcw / srch); }
    if (mode == SDL3VK_SCALING_INTEGER) {
        int k = dw / srcw < dh / srch ? dw / srcw : dh / srch;
        if (k >= 1) { vw = k * srcw; vh = k * srch; p.nearest = 1; }
    } else if (sdl3vk_present_filter(srcw, srch, vw, vh) == VK_FILTER_NEAREST) {
        p.nearest = 1;
    } else if (mode == SDL3VK_SCALING_SHARP && vw > srcw && vh > srch) {
        /* The next integer multiple at or above the fit, so the linear pass shrinks. The fit
         * rounds each axis on its own, so when one axis is just past a multiple (961x544) the
         * smaller multiple wins: a stretch of under two pixels beats shrinking the other axis 1.5x. */
        int k = (vw + srcw - 1) / srcw, ky = (vh + srch - 1) / srch;
        if (ky < k) k = ky;
        if ((long long)k * srcw <= max_dim && (long long)k * srch <= max_dim) p.prescale = k;
    }
    p.x = (dw - vw) / 2; p.y = (dh - vh) / 2; p.w = vw; p.h = vh;
    return p;
}

int sdl3vk_present_needs_clear(const Sdl3VkPresentPlan *plan, int dw, int dh) {
    if (!plan || dw <= 0 || dh <= 0) return 1;
    return plan->x != 0 || plan->y != 0 || plan->w != dw || plan->h != dh;
}

Sdl3VkPresentPlan sdl3vk_present_plan_inset(int mode, int srcw, int srch, int dw, int dh,
                                            Sdl3VkInsets inset, int max_dim) {
    int l = inset.left > 0 ? inset.left : 0, t = inset.top > 0 ? inset.top : 0;
    int r = inset.right > 0 ? inset.right : 0, b = inset.bottom > 0 ? inset.bottom : 0;
    if ((long long)l + r >= dw || (long long)t + b >= dh) l = t = r = b = 0;
    Sdl3VkPresentPlan p = sdl3vk_present_plan(mode, srcw, srch, dw - l - r, dh - t - b, max_dim);
    if (p.w <= 0 || p.h <= 0) return p;
    /* Centred in the whole image, as without a cutout, unless that puts it over a strip. */
    p.x = (dw - p.w) / 2;
    if (p.x < l) p.x = l;
    else if (p.x + p.w > dw - r) p.x = dw - r - p.w;
    p.y = (dh - p.h) / 2;
    if (p.y < t) p.y = t;
    else if (p.y + p.h > dh - b) p.y = dh - b - p.h;
    return p;
}

int sdl3vk_wants_fullscreen(const char *value, int android) {
    if (android) return 1;
    return value && value[0] && atoi(value) != 0;
}

/* A transfer image (TRANSFER_DST | TRANSFER_SRC, device-local), made again only when its size
 * changes: the window's sharp-scaling image, and the recording's target and its own. */
typedef struct RecImage {
    VkImage img;
    VkDeviceMemory mem;
    int w, h;
} RecImage;

static void rec_image_free(RecImage *r) {
    if (r->img) vkDestroyImage(s_dev, r->img, NULL);
    if (r->mem) vkFreeMemory(s_dev, r->mem, NULL);
    memset(r, 0, sizeof *r);
}

static int rec_image_ensure(RecImage *r, int w, int h, VkFormat fmt) {
    if (r->img && r->w == w && r->h == h) return 1;
    if (r->img) {
        if (!wait_all_present_frames()) return 0;
        rec_image_free(r);
    }
    VkImageCreateInfo imi = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imi.imageType = VK_IMAGE_TYPE_2D;
    imi.format = fmt;
    imi.extent.width = (uint32_t)w; imi.extent.height = (uint32_t)h; imi.extent.depth = 1;
    imi.mipLevels = 1; imi.arrayLayers = 1; imi.samples = VK_SAMPLE_COUNT_1_BIT;
    imi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &imi, NULL, &r->img) != VK_SUCCESS) {
        r->img = VK_NULL_HANDLE;
        return 0;
    }
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(s_dev, r->img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, &r->mem) != VK_SUCCESS ||
        vkBindImageMemory(s_dev, r->img, r->mem, 0) != VK_SUCCESS) {
        rec_image_free(r);
        return 0;
    }
    r->w = w;
    r->h = h;
    return 1;
}

/* The sharp-scaling intermediate image, shared by the frame ring: each use transitions it from
 * UNDEFINED behind a transfer-stage barrier, which also orders the write after the previous
 * frame's read on this queue. */
static RecImage s_prescale;
/* The size whose image could not be made, and the swapchain it was tried for. That size is not
 * tried again on every present of the same swapchain; a new swapchain (a resize, a re-init)
 * tries it again, and shutdown forgets it. */
static int      s_prescale_failed_w, s_prescale_failed_h;
static uint64_t s_prescale_failed_gen;

/* Sharp-scaling fault seam for the capture selftest: the next prescale image is not made, as
 * a failed allocation would leave it. One-shot; 0 in production. */
static int s_prescale_fault = 0;

static void prescale_free(void) {
    rec_image_free(&s_prescale);
    s_prescale_failed_w = s_prescale_failed_h = 0;
    s_prescale_failed_gen = 0;
}

/* A w x h prescale image, recreated only when the size changes (a window resize). Returns 0
 * when it cannot be made; the caller then presents with one linear blit. */
static int prescale_ensure(int w, int h) {
    if (s_prescale.img && s_prescale.w == w && s_prescale.h == h) return 1;
    if (s_prescale_failed_w == w && s_prescale_failed_h == h &&
        s_prescale_failed_gen == s_swapchain_gen)
        return 0;
    int made;
    if (s_prescale_fault) {
        s_prescale_fault = 0;
        made = 0;
    } else {
        made = rec_image_ensure(&s_prescale, w, h, VK_FORMAT_R8G8B8A8_UNORM);
    }
    if (!made) {
        s_prescale_failed_w = w;
        s_prescale_failed_h = h;
        s_prescale_failed_gen = s_swapchain_gen;
        fprintf(stderr, "sdl3vk: no %dx%d sharp-scaling image; presenting with linear "
                        "filtering\n", w, h);
        return 0;
    }
    s_prescale_failed_w = s_prescale_failed_h = 0;
    return 1;
}

/* ---- video recording (videorec.h, #1273) ---------------------------------------------------
 * With SR_VIDEOREC_DIR set, every present also scales the picture it shows, with the window's
 * own plan and filters, into a record target of one fixed size (SR_VIDEOREC_SIZE, or the
 * window's size at the first recorded present), without the HUD or the pause overlay. The
 * target is copied to the frame slot's own readback buffer in the same command buffer; the
 * recorder reads that buffer when the next VBLANK writes its frame (rec_resolve), and a present
 * reads it before it reuses the slot. Each use of the target and of its sharp-scaling image
 * starts from UNDEFINED behind a transfer-stage barrier, like the window's prescale image. */
static int s_rec_state = -1;      /* -1 undecided, 0 off, 1 recording */
static uint32_t s_rec_w, s_rec_h; /* the record target's size, fixed at the first use */
static RecImage s_rec_target, s_rec_pre;
static CapBuffer s_rec_buf[PRESENT_FRAMES];
static int s_rec_filter[PRESENT_FRAMES]; /* the SrVideoRecFilter each slot's picture was made with */
static PresentFrame *s_rec_pending; /* the slot whose readback holds the newest recorded picture */

static int rec_on(void) {
    if (s_rec_state < 0) s_rec_state = sr_videorec_active() ? 1 : 0;
    return s_rec_state;
}

/* Hand the newest recorded picture to the recorder (SrVideoRecResolver): wait for the present
 * that copied it, then pass the mapped readback. */
static int rec_resolve(void) {
    PresentFrame *f = s_rec_pending;
    s_rec_pending = NULL;
    if (!f) return 0;
    CapBuffer *c = &s_rec_buf[f - s_frame];
    if (!wait_present_frame(f) || !cap_invalidate_readback(c)) return 0;
    sr_videorec_frame_filtered(c->map, s_rec_w, s_rec_h, s_rec_w * 4u, SR_CAP_ORDER_BGRX,
                               s_rec_filter[f - s_frame]);
    return 1;
}

/* Record the shown picture into the record target and its copy into f's readback buffer.
 * Returns 0 (with the reason) when it could not; the present itself goes on. */
static int rec_record(VkCommandBuffer cmd, PresentFrame *f, VkImage show, int showw, int showh,
                      const char **why) {
    if (!s_rec_w) {
        uint32_t w = 0, h = 0;
        if (!sr_videorec_requested_size(&w, &h)) {
            w = s_swap_ext.width & ~1u;
            h = s_swap_ext.height & ~1u;
        }
        s_rec_w = w;
        s_rec_h = h;
        fprintf(stderr, "sdl3vk: recording the presented picture at %ux%u\n", w, h);
    }
    if (s_rec_w < 16u || s_rec_h < 16u || s_rec_w > s_max_image_dim || s_rec_h > s_max_image_dim) {
        *why = "record size is outside the device's image limits";
        return 0;
    }
    if (!rec_image_ensure(&s_rec_target, (int)s_rec_w, (int)s_rec_h, VK_FORMAT_B8G8R8A8_UNORM)) {
        *why = "no record target image";
        return 0;
    }
    CapBuffer *cb = &s_rec_buf[f - s_frame];
    if (!cap_ensure(cb, s_rec_w, s_rec_h)) {
        *why = "no record readback buffer";
        return 0;
    }
    VkImage dst = s_rec_target.img;
    barrier(cmd, dst, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    {
        VkClearColorValue black = {{0, 0, 0, 1}};
        VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1, &rng);
    }
    barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    Sdl3VkPresentPlan plan = sdl3vk_present_plan(s_scaling, showw, showh, (int)s_rec_w,
                                                 (int)s_rec_h, (int)s_max_image_dim);
    VkImage blit_src = show;
    int bw = showw, bh = showh;
    VkImageBlit blt = {0};
    blt.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    blt.srcSubresource.layerCount = 1;
    blt.dstSubresource = blt.srcSubresource;
    blt.srcOffsets[1].z = 1;
    blt.dstOffsets[1].z = 1;
    /* With the presentation upscaler on, the recording is enlarged by it as the window is, at
     * the recording's own size, through its own pass (the window's would rebuild its images for
     * every size change between the two). The blit below then copies the result 1:1. Only an
     * enlargement, as in the window: EASU is not a downscaler. */
    VkImage upscaled = VK_NULL_HANDLE;
    int by_anime4k = 0;
    if (s_rec_upscale_pass && plan.w >= showw && plan.h >= showh && (plan.w > showw || plan.h > showh))
        upscaled = (VkImage)s_rec_upscale_pass((void *)cmd, (void *)show, showw, showh, plan.w,
                                               plan.h, s_upscale_cpu_frame, &by_anime4k);
    int prescaled = 0;
    if (upscaled) {
        blit_src = upscaled;
        bw = plan.w;
        bh = plan.h;
        plan.nearest = 1;
    } else if (plan.prescale > 1 &&
        rec_image_ensure(&s_rec_pre, plan.prescale * showw, plan.prescale * showh,
                         VK_FORMAT_R8G8B8A8_UNORM)) {
        barrier(cmd, s_rec_pre.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        blt.srcOffsets[1].x = showw;          blt.srcOffsets[1].y = showh;
        blt.dstOffsets[1].x = s_rec_pre.w;    blt.dstOffsets[1].y = s_rec_pre.h;
        vkCmdBlitImage(cmd, show, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       s_rec_pre.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blt,
                       VK_FILTER_NEAREST);
        barrier(cmd, s_rec_pre.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        blit_src = s_rec_pre.img;
        bw = s_rec_pre.w;
        bh = s_rec_pre.h;
        prescaled = 1;
    }
    /* What record.json says made this picture: the blits issued here, never the scaling
     * setting's name. Sharp at an exact multiple, and bilinear there too, are one nearest blit;
     * sharp shrinking, or without its prescale image, is one linear blit. A 1:1 copy is none. */
    int filter = upscaled ? (by_anime4k ? SR_VIDEOREC_FILTER_ANIME4K : SR_VIDEOREC_FILTER_FSR1)
               : prescaled ? SR_VIDEOREC_FILTER_SHARP
               : plan.nearest ? SR_VIDEOREC_FILTER_NEAREST
               : SR_VIDEOREC_FILTER_LINEAR;
    if (plan.w == showw && plan.h == showh) filter = SR_VIDEOREC_FILTER_NONE;
    if (plan.w > 0 && plan.h > 0) {
        blt.srcOffsets[1].x = bw;              blt.srcOffsets[1].y = bh;
        blt.dstOffsets[0].x = plan.x;          blt.dstOffsets[0].y = plan.y;
        blt.dstOffsets[1].x = plan.x + plan.w; blt.dstOffsets[1].y = plan.y + plan.h;
        vkCmdBlitImage(cmd, blit_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blt,
                       plan.nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
    }
    barrier(cmd, dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (!cap_record(cmd, cb, dst, (int)s_rec_w, (int)s_rec_h)) {
        *why = "record copy failed";
        return 0;
    }
    s_rec_filter[f - s_frame] = filter;
    return 1;
}

/* The developer profile HUD (#314): the live view's rows for the newest closed telemetry
 * interval (sr_perf_live_rows, the PERF line's definitions), the hottest AOT-to-interpreter
 * PC of the run, and one bar per closed interval, newest on the right, splitting its wall
 * time into cpu, GE wait, present and idle. Updated once a second, when an interval closes. */
static void draw_profile_hud(SDL_Renderer *ren, int w, int h, double game_fps, double per_frame,
                             double vblank_hz) {
    static const Uint8 part_rgb[4][3] = {
        {107, 159, 240},  /* cpu: the accent */
        {219, 176, 36},   /* GE wait: warning */
        {194, 154, 244},  /* present: info */
        {70, 80, 95},     /* idle */
    };
    const SrPerfHistory *history = sr_perf_history();
    const SrPerfLiveInterval *newest = sr_perf_history_at(history, 0);
    SrPerfLiveRow rows[SR_PERF_LIVE_ROWS];
    SrPerfTopPc top;
    char line[96];
    float y = 8.0f;
    unsigned count;

    SDL_SetRenderDrawColor(ren, 240, 240, 240, 255);
    snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_PROFILE), game_fps,
             per_frame, vblank_hz);
    SDL_RenderDebugText(ren, 12, y, line);
    y += 16.0f;
    count = sr_perf_live_rows(newest, rows, SR_PERF_LIVE_ROWS);
    SDL_SetRenderDrawColor(ren, 200, 206, 214, 255);
    if (!count) {
        SDL_RenderDebugText(ren, 12, y, NK_UI_STR(RUNTIME_HUD_PROFILE_COLLECTING));
        y += 14.0f;
    }
    for (unsigned i = 0; i < count; i++) {
        snprintf(line, sizeof(line), "%-11s %s", rows[i].label, rows[i].value);
        SDL_RenderDebugText(ren, 12, y, line);
        y += 14.0f;
    }
    if (sr_perf_top_transitions(0, &top, 1)) {
        snprintf(line, sizeof(line), "%-11s 0x%08X x%llu %s", NK_UI_STR(RUNTIME_HUD_PROFILE_HOT_PC),
                 (unsigned)top.pc, (unsigned long long)top.count, top.reason);
        SDL_RenderDebugText(ren, 12, y, line);
    }

    /* The graph: 4 px bars with a 1 px gap along the bottom. */
    const float graph_h = 36.0f, base = (float)h - 8.0f;
    unsigned fit = (unsigned)((w - 24) / 5);
    for (unsigned age = 0; history && age < history->count && age < fit; age++) {
        const SrPerfLiveInterval *iv = sr_perf_history_at(history, age);
        if (!iv || !iv->wall_ns) continue;
        const uint64_t parts[4] = {iv->cpu_ns, iv->ge_wait_ns, iv->present_ns, iv->idle_ns};
        float x = (float)(w - 12) - (float)(age + 1u) * 5.0f;
        float top_y = base;
        for (int p = 0; p < 4; p++) {
            float share = (float)((double)parts[p] / (double)iv->wall_ns);
            float bar = share > 1.0f ? graph_h : share * graph_h;
            if (bar <= 0.0f) continue;
            if (top_y - bar < base - graph_h) bar = top_y - (base - graph_h);
            if (bar <= 0.0f) break;
            SDL_FRect r = { x, top_y - bar, 4.0f, bar };
            SDL_SetRenderDrawColor(ren, part_rgb[p][0], part_rgb[p][1], part_rgb[p][2], 255);
            SDL_RenderFillRect(ren, &r);
            top_y -= bar;
        }
    }
}

static int overlay_format_order(VkFormat fmt, int *rgba);

static void draw_hud_updates(int hud_w, float y, const char *updates) {
    /* Long runs can outgrow the 29 full-width glyphs inside the performance HUD's border. */
    const float width = (float)strlen(updates) * SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
    const float scale = width > hud_w - 8 ? (hud_w - 8) / width : 1.0f;
    const float x = width <= hud_w - 24 ? 12.0f : 4.0f;
    SDL_SetRenderDrawColor(s_hud_ren, 120, 220, 255, 255);
    SDL_SetRenderScale(s_hud_ren, scale, 1.0f);
    SDL_RenderDebugText(s_hud_ren, x / scale, y, updates);
    SDL_SetRenderScale(s_hud_ren, 1.0f, 1.0f);
}

/* With `with_hud` the HUD, else the slowed-logic notice alone in a box of its own (`slowed`,
 * at `slow_rate` updates per 60 VBLANKs), copied at the top left. Its surface is 8-bit RGBA or BGRA, so a
 * swapchain in any other format (10-bit, half float) would get no HUD, as it would get no pause
 * overlay; create_swapchain takes no such format (sdl3vk_swap_format_order, #4545).
 * Returns 1 when it copied, 0 when it drew nothing: the window is smaller than the HUD (240x108,
 * 240x130 with the notice, and 16 more with Low latency's row) or the box (240x22), or the format
 * does not fit. */
static int draw_hud_overlay(VkCommandBuffer cmd, PresentFrame *f, VkImage dst_img, int swap_w,
                            int swap_h, int with_hud, int slowed, unsigned slow_rate) {
    /* The profile HUD needs a window it fits in; a smaller one shows the performance HUD. */
    int notice_only = !with_hud;
    int profile = with_hud && s_hud_enabled == SDL3VK_HUD_PROFILE && swap_w >= PROFILE_HUD_W &&
                  swap_h >= PROFILE_HUD_H + LOGIC_NOTICE_H;
    int hud_w = profile ? PROFILE_HUD_W : HUD_W;
    int hud_h = notice_only ? 0 : profile ? PROFILE_HUD_H : HUD_H;
    const int latency_row = with_hud && !profile && s_low_latency != SDL3VK_LOW_LATENCY_OFF;
    if (latency_row) hud_h += HUD_LATENCY_H;
    if (!slowed && notice_only) return 0;
    if (slowed) hud_h += LOGIC_NOTICE_H;
    if (!f || !f->hud_staging_map || swap_w < hud_w || swap_h < hud_h) return 0;
    int hud_rgba = 0;
    if (!overlay_format_order(s_swap_fmt, &hud_rgba)) {
        static int hud_format_warned;
        if (!hud_format_warned++)
            fprintf(stderr, "sdl3vk: the HUD is not shown: swapchain format %d is not 8-bit "
                            "RGBA or BGRA\n", (int)s_swap_fmt);
        return 0;
    }

    if (!s_hud_surf || s_hud_fmt != s_swap_fmt || s_hud_surf->w != hud_w || s_hud_surf->h != hud_h) {
        if (s_hud_ren) { SDL_DestroyRenderer(s_hud_ren); s_hud_ren = NULL; }
        if (s_hud_surf) { SDL_DestroySurface(s_hud_surf); s_hud_surf = NULL; }
        s_hud_fmt = s_swap_fmt;
        SDL_PixelFormat sdl_fmt = hud_rgba ? SDL_PIXELFORMAT_RGBA32 : SDL_PIXELFORMAT_BGRA32;
        s_hud_surf = SDL_CreateSurface(hud_w, hud_h, sdl_fmt);
        if (s_hud_surf) {
            s_hud_ren = SDL_CreateSoftwareRenderer(s_hud_surf);
        }
    }
    if (!s_hud_surf || !s_hud_ren) return 0;

    /* Game FPS counts new frames (a present of a buffer other than the previous one's), the
     * figure a player feels; Presents counts every frame handed to the window, re-presents of
     * the same finished frame included. Per frame is the mean VBLANKs between new frames:
     * 2.0 is a 30-frame title on time, 1.0 a 60-frame one. */
    double presents = 0.0, frame_ms = 0.0, vblank_hz = 0.0, game_fps = 0.0, per_frame = 0.0;
    sr_perf_get_hud_metrics(&presents, &frame_ms, &vblank_hz);
    sr_perf_get_hud_frames(&game_fps, &per_frame);

    SDL_SetRenderDrawColor(s_hud_ren, 20, 24, 32, 230);
    SDL_FRect bg = { 0, 0, (float)hud_w, (float)hud_h };
    SDL_RenderFillRect(s_hud_ren, &bg);
    SDL_SetRenderDrawColor(s_hud_ren, 70, 90, 130, 255);
    SDL_RenderRect(s_hud_ren, &bg);

    char updates[64];
    const int show_updates = with_hud && sr_perf_hud_updates_text(updates, sizeof(updates));
    if (profile) {
        /* The graph ends inside the profile panel, above any slowdown notice. */
        draw_profile_hud(s_hud_ren, hud_w, PROFILE_HUD_H, game_fps, per_frame, vblank_hz);
    } else if (with_hud) {
        /* The performance HUD's own lines: a notice alone has its box to itself (#5934). */
        const float step = show_updates ? 16.0f : 20.0f;
        /* -1: no backend query registered, so the status is unknown. */
        int audio_active = s_audio_active_cb ? (s_audio_active_cb() ? 1 : 0) : -1;
        char line[64];
        SDL_SetRenderDrawColor(s_hud_ren, 240, 240, 240, 255);
        snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_GAME_FPS), game_fps);
        SDL_RenderDebugText(s_hud_ren, 12, 10, line);

        if (per_frame > 0.0)
            snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_PER_FRAME), per_frame);
        else
            snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_PER_FRAME_NONE));
        SDL_RenderDebugText(s_hud_ren, 12, 10 + step, line);

        snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_PRESENTS), presents);
        SDL_RenderDebugText(s_hud_ren, 12, 10 + 2 * step, line);

        snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_VBLANK), vblank_hz);
        SDL_RenderDebugText(s_hud_ren, 12, 10 + 3 * step, line);

        if (audio_active > 0) {
            SDL_SetRenderDrawColor(s_hud_ren, 80, 240, 120, 255);
        } else {
            SDL_SetRenderDrawColor(s_hud_ren, 200, 200, 200, 255);
        }
        snprintf(line, sizeof(line), NK_UI_STR(RUNTIME_HUD_AUDIO),
                 audio_active > 0 ? NK_UI_STR(RUNTIME_HUD_AUDIO_ACTIVE)
                                  : (audio_active == 0 ? NK_UI_STR(RUNTIME_HUD_AUDIO_INACTIVE)
                                                       : NK_UI_STR(RUNTIME_HUD_AUDIO_UNKNOWN)));
        SDL_RenderDebugText(s_hud_ren, 12, 10 + 4 * step, line);
    }
    if (show_updates) draw_hud_updates(hud_w, profile ? 158 : 90, updates);
    if (latency_row) {
        char queue[32];
        latency_hud_text(queue, sizeof queue);
        SDL_SetRenderDrawColor(s_hud_ren, 240, 240, 240, 255);
        SDL_RenderDebugText(s_hud_ren, 12, (float)(HUD_H - 2), queue);
    }
    if (slowed) {
        char notice[64];
        sdl3vk_logic_notice_text(notice, sizeof(notice), slow_rate);
        SDL_SetRenderDrawColor(s_hud_ren, 255, 90, 80, 255);
        SDL_RenderDebugText(s_hud_ren, 12, (float)(hud_h - LOGIC_NOTICE_H + 6), notice);
    }

    SDL_RenderPresent(s_hud_ren);

    const uint8_t *src_px = (const uint8_t *)s_hud_surf->pixels;
    uint8_t *dst_px = (uint8_t *)f->hud_staging_map;
    int pitch = s_hud_surf->pitch;
    for (int y = 0; y < hud_h; y++) {
        memcpy(dst_px + y * hud_w * 4, src_px + y * pitch, (size_t)hud_w * 4);
    }

    int ox = 16, oy = 16;
    if (swap_w < hud_w + ox || swap_h < hud_h + oy) {
        ox = 0; oy = 0;
    }

    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageOffset.x = ox;
    bic.imageOffset.y = oy;
    bic.imageOffset.z = 0;
    bic.imageExtent.width = (uint32_t)hud_w;
    bic.imageExtent.height = (uint32_t)hud_h;
    bic.imageExtent.depth = 1;

    /* The frame blit just wrote this region; order the overlay write after it. */
    barrier(cmd, dst_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    vkCmdCopyBufferToImage(cmd, f->hud_staging, dst_img,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    s_hud_last.copies++;
    s_hud_last.x = ox;
    s_hud_last.y = oy;
    s_hud_last.w = hud_w;
    s_hud_last.h = hud_h;
    s_hud_last.swap_w = swap_w;
    s_hud_last.swap_h = swap_h;
    return 1;
}

/* ---- what the game asks Android for: a frame rate and a performance hint (#4815, #4578) --------
 * Two requests, both made from the presenting thread (the guest's) on each present, and both
 * only on Android (SDL_PLATFORM_ANDROID). Neither needs a permission, and neither changes what the
 * guest sees or when; a refusal is reported and the game goes on as before.
 *
 * Frame rate. The window asked for none, so a 120 Hz panel ran a 60 Hz override and frames landed
 * on 16.7 ms steps. ANativeWindow_setFrameRate (Android 11, API 30) tells the system the rate the
 * title shows pictures at, with FIXED_SOURCE compatibility: ace_display_rate_hz of the Ace
 * detector's class (59.94 Hz when there is none, which is every title with Ace off). It goes
 * only to the window the live surface was made from, which that surface keeps alive
 * (frame_rate_window, #5089), and is sent again when the rate changes and when a new surface
 * replaces the old one (#360). SDL 3.4.22 has no call for it, so it is the NDK's, found at run time
 * because a title library links for API 29. A zero return means the system took the request, not that
 * the display switched: dumpsys shows the mode.
 *
 * Performance hint. An APerformanceHint session (Android 13, API 33; no permission) for this
 * thread tells the system the thread's period and, once a present, how much CPU time it used since
 * the one before (CLOCK_THREAD_CPUTIME_ID, which leaves out its waits), so it can place the thread
 * on a larger core and raise the clock when it runs over the period (#4578: the game thread sat on
 * the two smallest cores). Its period is the game's own, with Ace off too, once the game's work
 * shows that it means its rate (ace_title_rate, ace_work_limit_present; #5939): a 30 FPS game has
 * 33.4 ms for a picture. The frame rate request does not follow a title with Ace off, because such a title may present each picture twice, and what a
 * display asked for 30 does with 60 presents has not been measured. What was granted, and a new
 * period, is said once. */
#ifdef SDL_PLATFORM_ANDROID
#include <android/native_window.h>
#include <dlfcn.h>
#include <time.h>
#include <unistd.h>

typedef int32_t (*AndroidSetFrameRateFn)(ANativeWindow *window, float frame_rate, int8_t compatibility);
typedef void *(*AndroidHintManagerFn)(void);
typedef void *(*AndroidHintCreateFn)(void *manager, const int32_t *thread_ids, size_t size,
                                     int64_t target_ns);
typedef int (*AndroidHintTimeFn)(void *session, int64_t nanos);

static struct {
    int rate_tried;                   /* the lookup of ANativeWindow_setFrameRate was made */
    AndroidSetFrameRateFn set_rate;
    ANativeWindow *window;            /* the window, surface generation and rate last sent */
    uint64_t surface_gen;
    float hz;
    int hint_tried;
    void *hint_session;               /* NULL until granted */
    AndroidHintTimeFn hint_update, hint_report;
    pid_t hint_tid;                   /* the thread the session covers; only it reports */
    AceWorkLimit hint_limit;          /* the period, from the game's rate and its work */
    int64_t hint_target_ns;
} s_adr;

static int64_t android_thread_cpu_ns(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000ll + (int64_t)ts.tv_nsec;
}

/* The rate the screen shows pictures at: the detector's class, with smooth motion's in-betweens
 * counted (ace_display_rate_hz). */
static float android_title_rate_hz(void) {
    const AceConfig *cfg = ace_effective();
    /* ANativeWindow_setFrameRate: zero clears the fixed-rate request. */
    if (cfg && cfg->smooth == ACE_SMOOTH_MATCH) return 0.0f;
    return ace_display_rate_hz(ace_rate_stable(), cfg && cfg->smooth != ACE_SMOOTH_OFF);
}

static void android_send_frame_rate(void) {
    float hz = android_title_rate_hz();
    ANativeWindow *window = (ANativeWindow *)frame_rate_window();
    if (!window) return;
    if (window == s_adr.window && s_surface_gen == s_adr.surface_gen && hz == s_adr.hz) return;
    if (!s_adr.rate_tried) {
        s_adr.rate_tried = 1;
        void *lib = dlopen("libandroid.so", RTLD_NOW);
        s_adr.set_rate = lib ? (AndroidSetFrameRateFn)dlsym(lib, "ANativeWindow_setFrameRate") : NULL;
        if (!s_adr.set_rate)
            fprintf(stderr, "sdl3vk: the frame rate request is not in this Android (needs 11); the "
                            "display keeps the rate the system chose\n");
    }
    s_adr.window = window;
    s_adr.surface_gen = s_surface_gen;
    s_adr.hz = hz;
    if (!s_adr.set_rate) return;
    int32_t r = s_adr.set_rate(window, hz, ANATIVEWINDOW_FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
    if (r == 0)
        fprintf(stderr, "sdl3vk: asked the display for %.3f Hz (fixed source): the system accepted "
                        "the request\n", (double)hz);
    else
        fprintf(stderr, "sdl3vk: asked the display for %.3f Hz (fixed source): the system refused "
                        "it (%d)\n", (double)hz, (int)r);
}

static void android_hint_open(int64_t target_ns) {
    s_adr.hint_tried = 1;
    void *lib = dlopen("libandroid.so", RTLD_NOW);
    AndroidHintManagerFn manager = lib ? (AndroidHintManagerFn)dlsym(lib, "APerformanceHint_getManager") : NULL;
    AndroidHintCreateFn create = lib ? (AndroidHintCreateFn)dlsym(lib, "APerformanceHint_createSession") : NULL;
    s_adr.hint_update = lib ? (AndroidHintTimeFn)dlsym(lib, "APerformanceHint_updateTargetWorkDuration") : NULL;
    s_adr.hint_report = lib ? (AndroidHintTimeFn)dlsym(lib, "APerformanceHint_reportActualWorkDuration") : NULL;
    if (!manager || !create || !s_adr.hint_update || !s_adr.hint_report) {
        fprintf(stderr, "sdl3vk: the performance hint is not in this Android (needs 13); the game "
                        "thread keeps the placement the system chose\n");
        return;
    }
    void *mgr = manager();
    s_adr.hint_tid = gettid();
    const int32_t tid = (int32_t)s_adr.hint_tid;
    s_adr.hint_session = mgr ? create(mgr, &tid, 1, target_ns) : NULL;
    if (s_adr.hint_session) {
        s_adr.hint_target_ns = target_ns;
        fprintf(stderr, "sdl3vk: performance hint for the game thread (tid %d, period %.2f ms): "
                        "granted\n", (int)s_adr.hint_tid, (double)target_ns / 1.0e6);
    } else {
        fprintf(stderr, "sdl3vk: performance hint for the game thread (tid %d, period %.2f ms): "
                        "the system gave no session\n", (int)s_adr.hint_tid, (double)target_ns / 1.0e6);
    }
}

static void android_hint_frame(void) {
    const AceConfig *cfg = ace_effective();
    AceWorkLimit *limit = &s_adr.hint_limit;
    if (s_adr.hint_tried && (!s_adr.hint_session || gettid() != s_adr.hint_tid)) return;
    const int64_t work_ns = ace_work_limit_present(limit, ace_title_rate(), cfg && cfg->smooth != ACE_SMOOTH_OFF,
                                                   ace_title_pictures(), SDL_GetTicksNS(),
                                                   android_thread_cpu_ns());
    if (!s_adr.hint_tried) android_hint_open(limit->ns);
    if (!s_adr.hint_session) return;
    if (limit->ns != s_adr.hint_target_ns) {
        s_adr.hint_target_ns = limit->ns;
        (void)s_adr.hint_update(s_adr.hint_session, limit->ns);
        fprintf(stderr, "sdl3vk: performance hint for the game thread: period %.2f ms\n",
                (double)limit->ns / 1.0e6);
    }
    if (work_ns > 0) (void)s_adr.hint_report(s_adr.hint_session, work_ns);
}

static void present_android_requests(void) {
    android_send_frame_rate();
    android_hint_frame();
}

/* Renderer shutdown: the session is closed (on its own thread, which shutdown runs on or not,
 * the system takes it back at process end either way) and the next init asks again. */
static void android_requests_reset(void) {
    if (s_adr.hint_session) {
        void *lib = dlopen("libandroid.so", RTLD_NOW);
        void (*close_session)(void *) = lib ? (void (*)(void *))dlsym(lib, "APerformanceHint_closeSession") : NULL;
        if (close_session) close_session(s_adr.hint_session);
    }
    memset(&s_adr, 0, sizeof s_adr);
}
#else
static void present_android_requests(void) {}
static void android_requests_reset(void) {}
#endif

static int present_common(VkImage src, int srcw, int srch, const uint32_t *upload,
                          const OskHitMap *cpu_keyboard) {
    static OskHitMap ace_keyboard;
    static DialogHitMap dialog_hits;
    const int movie = s_present_movie;   /* for this present only, whatever happens to it */
    s_present_movie = 0;
    s_present_unseen = 0;
    if (s_renderer_terminal) {
        if (s_ui_done) s_ui_done(0, !s_device_lost);
        sr_capture_fail("renderer is terminal");
        return -1;
    }
    const char *why = NULL;
    int quit = 0;
    int presented = 0;
    int pass_ran = 0;                /* the show pass recorded into this present (Sdl3VkShowDone) */
    int ui_ran = 0;                  /* the UI pass ran during this present (sdl3vk_set_ui_done) */
    uint64_t pass_submission = 0;
    /* Extra refreshes must not consume input before the next guest poll. */
    if (src || upload || ace_effective()->smooth != ACE_SMOOTH_MATCH) poll_input(&quit);
    if (quit) { why = "window closed during present"; goto fail_quit; }
    /* A lost window surface is replaced first; while there is none (the app is in the
     * background, or the platform has no window surface) the frame is not shown and nothing
     * failed (#360). */
    if (apply_pending_resize() < 0) { why = "swapchain rebuild after a window size change failed"; goto fail; }
    if (s_app_background || s_surface_lost || !s_swap) {
        const int ready = surface_ready();
        if (ready < 0) { why = "the window's surface could not be replaced"; goto fail; }
        if (ready == 0) {
            if (!s_surface_withheld) {
                s_surface_withheld = 1;
                s_withheld_from = s_present_busy_surface;
                fprintf(stderr, "sdl3vk: %s; frames are not shown until the window can show "
                                "them again\n",
                        s_app_background ? "the app is in the background"
                        : window_surface_absent() ? "the platform has no window surface now"
                        : s_surface_lost ? "the platform is replacing the window's surface"
                        : "the window has no pixels now (minimized)");
            }
            s_present_busy_surface++;
            s_present_unseen = 1;
            goto display_busy;
        }
        if (s_surface_withheld) {
            fprintf(stderr, "sdl3vk: the window can show frames again; presenting resumes after %llu "
                            "frame(s) not shown\n",
                    (unsigned long long)(s_present_busy_surface - s_withheld_from));
            s_surface_withheld = 0;
        }
    }
    present_android_requests();   /* the surface is ready: frame rate and performance hint (#4815) */
    PresentFrame *f = &s_frame[s_frame_cursor];
    if (s_present_nowait) {
        /* The guest's clock must not wait for the display (sdl3vk_set_present_nowait): a frame
         * slot the display still holds means the display cannot take this frame now. */
        int free_slot = poll_present_frame(f);
        if (free_slot < 0) { why = "present frame fence wait failed"; goto fail; }
        if (free_slot == 0) { s_present_busy_slot++; goto display_busy; }
        if (latency_skip_present()) goto display_busy;
    } else if (!wait_present_frame(f)) { why = "present frame fence wait failed"; goto fail; }
    /* A picture probe read back by an earlier present is published once its frame's fence
     * has signalled; never waited for here, and always before this slot is reused. */
    (void)cap_probe_resolve(0);
    /* A recorded picture still in this slot's readback goes to the recorder before reuse. */
    if (s_rec_pending == f) sr_videorec_resolve_pending();
    int rec_in_submit = 0;
    if (upload) { memcpy(f->staging_map, upload, (size_t)srcw * (size_t)srch * 4u); src = f->fbimg; }
    if (src) s_upscale_cpu_frame = upload ? SDL3VK_FRAME_CPU : movie ? SDL3VK_FRAME_MOVIE : SDL3VK_FRAME_GE;
    VkCommandBuffer cmd = f->cmd;
    /* An armed capture's readback buffer is made before any image is acquired, so a failure to
     * make it, or a present with no source to read back, has acquired nothing and the renderer
     * goes on (#1377). */
    CapBuffer *cap_cb = NULL;
    if (sr_capture_is_armed()) {
        if (!src) { why = "capture has no source image"; goto fail; }
        cap_cb = sr_capture_pending_is_probe() ? &s_probe : &s_cap;
        if (pstep_skips(PSTEP_CAP_ALLOC) || !cap_ensure(cap_cb, (uint32_t)srcw, (uint32_t)srch)) {
            why = "capture buffer allocation failed"; goto fail;
        }
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        uint32_t idx = 0;
        /* Under no-wait, timeout 0: VK_NOT_READY (or VK_TIMEOUT) means every image is still
         * held by the presentation engine. Nothing was acquired and f->sem_acq will not be
         * signalled, so returning leaves no image or semaphore behind (#1377). */
        const uint64_t acquire_started = sr_perf_now_ns();   /* PERF_PACING acquire_ms (#4815) */
        VkResult ar = PSTEP_VK(PSTEP_ACQUIRE, present_acquire(s_present_nowait ? 0 : UINT64_MAX,
                                                              f->sem_acq, &idx));
        sr_perf_present_acquire(acquire_started);
        if (s_present_nowait && (ar == VK_NOT_READY || ar == VK_TIMEOUT)) {
            s_present_busy_image++;
            goto display_busy;
        }
        if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
            if (!create_swapchain()) { why = "swapchain recreation failed"; goto fail; }
            continue;
        }
        /* VK_SUBOPTIMAL_KHR has acquired an image and will signal f->sem_acq, so the frame is
         * shown and the present, which reports it again, rebuilds the swapchain. Rebuilding here
         * would leave that image acquired and the semaphore signalled for the next acquire
         * (#1377). A failed acquire acquired nothing; a lost device is terminal. A lost surface
         * is replaced and this frame is not shown (#360); the renderer is terminal only when
         * the replacement fails. */
        if (ar == VK_ERROR_SURFACE_LOST_KHR) {
            s_surface_lost = 1;
            why = surface_ready() < 0 ? "swapchain acquire found the surface lost, and it could "
                                        "not be replaced"
                                      : "swapchain acquire found the window's surface lost";
            goto fail;
        }
        if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
            (void)vk_failed(ar, "vkAcquireNextImageKHR");
            why = "swapchain acquire failed"; goto fail;
        }
        /* Under no-wait the image's last submission may still be pending, and the guest does not
         * wait for it (#5228). Nothing of that submission is reused here: the command buffer and
         * staging memory are the slot's, which is free. The image and its present semaphore are
         * the swapchain image's, and the queue orders both: this submission runs once f->sem_acq
         * signals, which the presentation engine does only after the image's last present, and so
         * the submission that present waited for, has finished with them. */
        const VkFence image_fence = present_image_claim(idx, f);
        if (image_fence && !s_present_nowait) {
            uint64_t wait_started = sr_perf_now_ns();
            VkResult iw = PSTEP_VK(PSTEP_IMAGE_WAIT, vkWaitForFences(s_dev, 1, &image_fence,
                                                                     VK_TRUE, UINT64_MAX));
            if (wait_started) {
                sr_perf_vulkan_wait(wait_started, 0);
                sr_perf_present_wait(wait_started);
            }
            if (vk_failed(iw, "the swapchain image's vkWaitForFences")) {
                why = "swapchain image fence wait failed"; goto fail_acquired;
            }
        }

        VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        if (vk_failed(PSTEP_VK(PSTEP_RESET_CMD, vkResetCommandBuffer(cmd, 0)), "the present's vkResetCommandBuffer")) {
            why = "vkResetCommandBuffer failed"; goto fail_acquired;
        }
        if (vk_failed(PSTEP_VK(PSTEP_BEGIN_CMD, vkBeginCommandBuffer(cmd, &bi)), "the present's vkBeginCommandBuffer")) {
            why = "vkBeginCommandBuffer failed"; goto fail_acquired;
        }
        f->ts_written = 0;
        if (s_pts_pool) {
            vkCmdResetQueryPool(cmd, s_pts_pool, (uint32_t)(f - s_frame) * 2u, 2u);
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, s_pts_pool,
                                (uint32_t)(f - s_frame) * 2u);
        }

        if (upload) {
            /* staging buffer -> fb image */
            barrier(cmd, f->fbimg, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            VkBufferImageCopy bic = {0};
            bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            bic.imageSubresource.layerCount = 1;
            bic.imageExtent.width = (uint32_t)srcw; bic.imageExtent.height = (uint32_t)srch;
            bic.imageExtent.depth = 1;
            vkCmdCopyBufferToImage(cmd, f->staging, f->fbimg,
                                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
            barrier(cmd, f->fbimg, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }

        /* Ace Mode's smooth motion may show another image; the capture below still reads src. */
        VkImage show = src;
        int showw = srcw, showh = srch;
        if (s_show_pass) {
            pass_ran = 1;
            VkImage alt = (VkImage)s_show_pass((void *)cmd, (void *)src, &showw, &showh,
                                               &cpu_keyboard);
            if (alt) show = alt;
            else { showw = srcw; showh = srch; }
        }
        if (!show) { why = "nothing to show"; goto fail_acquired; }

        /* fb image -> swapchain, aspect-correct letterbox blit, clear of a display cutout. */
        int dw = (int)s_swap_ext.width, dh = (int)s_swap_ext.height;
        Sdl3VkPresentPlan plan = sdl3vk_window_plan(showw, showh, dw, dh);
        present_canvas_begin(cmd, idx);
        const VkImage canvas = present_canvas(idx);
        if (sdl3vk_present_needs_clear(&plan, dw, dh)) {
            VkClearColorValue black = {{0, 0, 0, 1}};
            VkImageSubresourceRange rng = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            vkCmdClearColorImage(cmd, canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                 &black, 1, &rng);
#ifdef SR_VIDEOREC_SELFTEST
            s_selftest_present_clear_commands++;
#endif
            /* The clear overlaps the blit at the image level; keep the dependency only when it ran. */
            barrier(cmd, canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        }
        VkImage blit_src = show;
        int bw = showw, bh = showh;
        VkImageBlit blt = {0};
        blt.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blt.srcSubresource.layerCount = 1;
        blt.dstSubresource = blt.srcSubresource;
        blt.srcOffsets[1].z = 1;
        blt.dstOffsets[1].z = 1;
        /* The presentation upscaler, when one is set, makes the picture at its place's size;
         * the blit below then copies it 1:1. */
        VkImage upscaled = VK_NULL_HANDLE;
        /* Only a place at least as large on both axes and larger on one: EASU enlarges, it is not a
         * downscaler. */
        if (s_upscale_pass && plan.w >= showw && plan.h >= showh && (plan.w > showw || plan.h > showh))
            upscaled = (VkImage)s_upscale_pass((void *)cmd, (void *)show, showw, showh, plan.w, plan.h,
                                               s_upscale_cpu_frame, NULL);
        if (upscaled) {
            blit_src = upscaled;
            bw = plan.w;
            bh = plan.h;
            plan.nearest = 1;
        } else if (plan.prescale > 1 &&
                   prescale_ensure(plan.prescale * showw, plan.prescale * showh)) {
            /* Sharp scaling, pass 1: nearest enlargement to the integer multiple. */
            barrier(cmd, s_prescale.img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    0, VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            blt.srcOffsets[1].x = showw;         blt.srcOffsets[1].y = showh;
            blt.dstOffsets[1].x = s_prescale.w;  blt.dstOffsets[1].y = s_prescale.h;
            vkCmdBlitImage(cmd, show, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           s_prescale.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blt, VK_FILTER_NEAREST);
            barrier(cmd, s_prescale.img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
            blit_src = s_prescale.img;
            bw = s_prescale.w;
            bh = s_prescale.h;
        }
        if (plan.w > 0 && plan.h > 0) {
            blt.srcOffsets[1].x = bw;              blt.srcOffsets[1].y = bh;
            blt.dstOffsets[0].x = plan.x;          blt.dstOffsets[0].y = plan.y;
            blt.dstOffsets[1].x = plan.x + plan.w; blt.dstOffsets[1].y = plan.y + plan.h;
            s_last_blit.src = blit_src;
            s_last_blit.sw = bw;
            s_last_blit.sh = bh;
            s_last_blit.dx = plan.x;
            s_last_blit.dy = plan.y;
            s_last_blit.dw = plan.w;
            s_last_blit.dh = plan.h;
            s_last_blit.filter = plan.nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR;
            vkCmdBlitImage(cmd, blit_src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           1, &blt, plan.nearest ? VK_FILTER_NEAREST : VK_FILTER_LINEAR);
        }

        /* 60 FPS logic that has fallen behind plays slower than the original game; say so even
         * with the HUD off (section 9.5 of docs/ENHANCEMENT_CONTRACT.md): in the HUD while it
         * shows, else in the UI pass's layout, under its readout, else in the presenter's own
         * box. That box sits where the readout does, so it is copied only when no pass drew. A
         * HUD that is on but drew nothing (a window too small for it) does not count as shown. */
        const int hud_on = s_hud_enabled != SDL3VK_HUD_OFF;
        unsigned slow_rate = 0;
        const int slowed = s_logic_slowed_cb && s_logic_slowed_cb(&slow_rate);
        int slowed_shown = 0;
        int hud_drawn = 0;
        if (hud_on && f->hud_staging_map) {
            hud_drawn = draw_hud_overlay(cmd, f, canvas, dw, dh, 1, slowed, slow_rate);
        }
        const uint64_t drawn_generation = s_swapchain_gen;
        OskHitMap *ace_hits = s_text_claim && !cpu_keyboard ? &ace_keyboard : NULL;
        if (ace_hits) memset(ace_hits, 0, sizeof *ace_hits);
        memset(&dialog_hits, 0, sizeof dialog_hits);
        if (s_ui_pass) {
            Sdl3VkUiPass ui;
            ui.cmd = (void *)cmd;
            ui.frame_slot = (uint32_t)s_frame_cursor;
            ui.frames_in_flight = PRESENT_FRAMES;
            ui.format = (int)s_swap_fmt;
            ui.width = (uint32_t)dw;
            ui.height = (uint32_t)dh;
            ui.images = s_hdr_on ? (void *const *)&canvas : (void *const *)s_swap_img;
            ui.image_count = s_hdr_on ? 1u : s_swap_n;
            ui.image_index = s_hdr_on ? 0u : idx;
            ui.swapchain_gen = s_swapchain_gen;
            ui.logic_slowed = slowed && !hud_drawn;
            ui.logic_rate = slow_rate;
            ui.keyboard_hits = ace_hits;
            ui.dialog_hits = &dialog_hits;
            ui_ran = 1;
            slowed_shown = s_ui_pass(&ui) && ui.logic_slowed;
        }
        if (slowed && !hud_drawn && !slowed_shown && f->hud_staging_map) {
            draw_hud_overlay(cmd, f, canvas, dw, dh, 0, slowed, slow_rate);
        }

        present_canvas_finish(cmd, idx);

        /* SR_VIDEOREC_DIR: the shown picture, scaled as the window shows it, for the recorder. */
        rec_in_submit = 0;
        if (!s_present_again && rec_on() && sr_videorec_wants_frames()) {
            const char *rec_why = NULL;
            if (rec_record(cmd, f, show, showw, showh, &rec_why)) {
                rec_in_submit = 1;
            } else {
                static int rec_warned;
                if (!rec_warned++)
                    fprintf(stderr, "sdl3vk: a present was not recorded: %s\n", rec_why);
            }
        }

        int cap_in_submit = 0;
        if (cap_cb) {
            /* fbimg is B8G8R8A8_UNORM; a GE render target is R8G8B8A8_UNORM. */
            sr_cap_order order = upload ? SR_CAP_ORDER_BGRX : SR_CAP_ORDER_RGBX;
            if (cap_cb == &s_probe) {
                s_probe_w = (uint32_t)srcw;
                s_probe_order = order;
            } else {
                s_cap_w = (uint32_t)srcw;
                s_cap_order = order;
            }
            if (!cap_record(cmd, cap_cb, src, srcw, srch)) {
                why = "capture record failed"; goto fail_acquired;
            }
            cap_in_submit = 1;
        }
        if (s_pts_pool)
            vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, s_pts_pool,
                                (uint32_t)(f - s_frame) * 2u + 1u);
        if (vk_failed(PSTEP_VK(PSTEP_END_CMD, vkEndCommandBuffer(cmd)), "the present's vkEndCommandBuffer")) {
            why = "vkEndCommandBuffer failed"; goto fail_acquired;
        }
        f->ts_written = s_pts_pool != VK_NULL_HANDLE;

        VkPipelineStageFlags wait_st = VK_PIPELINE_STAGE_TRANSFER_BIT;
        VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &f->sem_acq;
        si.pWaitDstStageMask = &wait_st;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &s_swap_sem_done[idx];
        if (vk_failed(PSTEP_VK(PSTEP_RESET_FENCE, vkResetFences(s_dev, 1, &f->fence)), "the present's vkResetFences")) {
            why = "vkResetFences failed"; goto fail_acquired;
        }
        uint64_t perf_submit_started = sr_perf_now_ns();
        if (vk_failed(PSTEP_VK(PSTEP_SUBMIT, vkQueueSubmit(s_queue, 1, &si, f->fence)), "the present's vkQueueSubmit")) {
            why = "vkQueueSubmit failed"; goto fail_acquired;
        }
        if (perf_submit_started) sr_perf_vulkan_submit(perf_submit_started);
        if (sr_perf_enabled) sr_perf_present_submit();
        present_frame_submitted(f);
        sdl3vk_note_gpu_work("a presented game frame", 1u);
        if (pass_ran) pass_submission = f->serial;
        f->source = upload ? VK_NULL_HANDLE : src;
        if (cap_in_submit)
            sr_capture_mark_recorded(upload ? SR_CAP_SRC_CPU : SR_CAP_SRC_GPU,
                                     (uint32_t)srcw, (uint32_t)srch);

        VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
        pi.waitSemaphoreCount = 1;
        pi.pWaitSemaphores = &s_swap_sem_done[idx];
        pi.swapchainCount = 1;
        pi.pSwapchains = &s_swap;
        pi.pImageIndices = &idx;
        const uint64_t present_id = s_present_id + 1u;
        const VkPresentIdKHR pid = { .sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR,
                                     .swapchainCount = 1, .pPresentIds = &present_id };
        if (s_present_ids) pi.pNext = &pid;

        const uint64_t queued_ns = SDL_GetTicksNS();
        VkResult pr = VK_SUCCESS;
        if (s_present_fault_armed) {
            s_present_fault_armed = 0;
            pr = s_present_fault_result;
            if (pr == VK_ERROR_DEVICE_LOST) s_loss_made_up = 1;
            int fake_presented = 0;
            const char *fake_why = NULL;
            PresentDisposition fd = classify_present(pr, &fake_presented, &fake_why);
            if (is_enqueued_present(fd)) {
                VkPipelineStageFlags wstage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                VkSubmitInfo esi = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
                esi.waitSemaphoreCount = 1;
                esi.pWaitSemaphores = &s_swap_sem_done[idx];
                esi.pWaitDstStageMask = &wstage;
                if (vkQueueSubmit(s_queue, 1, &esi, VK_NULL_HANDLE) != VK_SUCCESS) {
                    fprintf(stderr, "sdl3vk: fault harness could not emulate semaphore wait\n");
                }
            }
        } else {
            const uint64_t queue_started = sr_perf_now_ns();   /* PERF_PACING queue_ms (#4815) */
            pr = PSTEP_VK(PSTEP_PRESENT, s_queue_present_fn ? s_queue_present_fn(s_queue, &pi)
                                                            : vkQueuePresentKHR(s_queue, &pi));
            sr_perf_present_queue(queue_started);
        }

        int did_present = 0;
        const char *disp_why = NULL;
        PresentDisposition disp = classify_present(pr, &did_present, &disp_why);
        if (did_present) {
            s_surface_proven = 1;
            /* Only a present that was taken uses the id up: after any other comes a new swapchain, or
             * none, so no swapchain is given one id twice. */
            s_present_id = present_id;
            shown_presented(queued_ns);
        }
        if (did_present && s_latency_path == SDL3VK_LATENCY_PRESENT_WAIT) s_latency_id = present_id;

        switch (disp) {
        case PRESENT_OK:
            presented = 1;
            break;

        case PRESENT_ENQUEUED_REBUILD:
            presented = 1;
            if (!swap_suboptimal_needs_rebuild()) break;
            /* create_swapchain makes the renderer terminal itself whenever a failure loses the
             * swapchain. A window minimized to a 0x0 extent, or a surface query that failed,
             * keeps the old one, which the next acquire reports again and rebuilds then: this
             * frame was presented and the renderer goes on. */
            if (!create_swapchain() && s_renderer_terminal) {
                why = "swapchain rebuild after presentation failed";
                goto fail;
            }
            break;

        case PRESENT_OUT_OF_DATE:
            presented = 0;
            create_swapchain();
            why = disp_why;
            goto fail;

        case PRESENT_SURFACE_LOST:
            presented = 0;
            /* Surface is lost: present request was enqueued (semaphore waited), but surface is gone.
             * Do NOT call recover_unenqueued_present because the image's present semaphore WAS
             * consumed. The surface is replaced once the queue is idle and this frame is not
             * shown (#360); the renderer is terminal only when the replacement fails. */
            s_surface_lost = 1;
            (void)surface_ready();
            why = disp_why;
            goto fail;

        case PRESENT_NOT_ENQUEUED:
            presented = 0;
            /* The image is still acquired: only a present or the swapchain's destruction hands
             * it back, and a few such failures in a row would leave no image to acquire (#1377).
             * The frame is recovered (its fence waited, the image's present semaphore replaced)
             * and the swapchain rebuilt; if either fails, the renderer is terminal, unless the
             * rebuild found the surface lost: the surface replacement then hands the image back
             * (#360). */
            if (!recover_unenqueued_present(f, idx) || (!create_swapchain() && !s_surface_lost))
                s_renderer_terminal = 1;
            why = disp_why;
            goto fail;

        case PRESENT_UNCLASSIFIED:
            presented = 0;
            s_renderer_terminal = 1;
            /* Unclassified result: queue and wait-semaphore state are unknown.
             * Latch terminal state and do NOT perform per-frame semaphore recovery. */
            why = disp_why;
            goto fail;

        case PRESENT_TERMINAL:
            presented = 0;
            sdl3vk_device_lost_at("vkQueuePresentKHR");
            /* Device lost: leaves affected execution state unreliable.
             * Latch terminal state and do NOT attempt normal per-frame renderer recovery. */
            why = disp_why;
            goto fail;
        }

        if (!presented) { why = disp_why; goto fail; }
        dialog_presented(&dialog_hits, dw, dh, drawn_generation);
        if (s_text_claim && s_text_area_y1 > s_text_area_y0 &&
            drawn_generation == s_swapchain_gen && s_swap && !s_surface_lost) {
            s_keyboard.hits = cpu_keyboard ? *cpu_keyboard : ace_keyboard;
            s_keyboard.plan = plan;
            s_keyboard.width = dw;
            s_keyboard.height = dh;
            s_keyboard.upload_width = cpu_keyboard ? showw : 0;
            s_keyboard.generation = drawn_generation;
        } else {
            s_keyboard.width = 0;
        }

        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        break;
    }
    if (!presented) { why = "swapchain still out of date after recreation"; goto fail; }
    /* Only a picture that reached the screen is recorded; the recorder reads it at its VBLANK.
     * Registering first lets the recorder read a kept picture still pending (an in-between,
     * sr_videorec_frame_keep) through s_rec_pending before this one takes its place. */
    if (rec_in_submit) {
        sr_videorec_frame_pending(rec_resolve);
        s_rec_pending = f;
    }

    /* Complete the armed capture only now that this frame is known to have reached the
     * presentation engine, so a published file always corresponds to a presented frame.
     * The fence covers this submission; presentation itself stays asynchronous. */
    if (sr_capture_is_recorded() && sr_capture_pending_is_probe()) {
        /* A picture probe is not waited for: it is published by a later present (or a
         * VBLANK that needs its result) once this frame's fence has signalled. */
        s_probe_frame = f;
        sr_capture_set_probe_resolver(cap_probe_resolve);
        sr_capture_probe_defer();
    } else if (sr_capture_is_recorded()) {
        /* The frame reached the presentation engine (vkQueuePresentKHR succeeded above):
         * a readback/publication failure must not make the frame itself look unpresented,
         * because gui.c would otherwise re-present it through the CPU fallback. The
         * capture resolves as attempted-and-failed (-1) inside fbcap.c, never as a
         * fabricated success. The wait is the present's own (wait_present_frame), so the
         * frame's GPU time is read and a failed wait leaves the renderer terminal: the copy
         * into s_cap may still be running, and no later capture may free or regrow it. The
         * failed wait printed the line naming that (terminal_line). */
        if (!wait_present_frame(f))
            sr_capture_fail("capture fence wait failed");
        else if (!cap_invalidate_readback(&s_cap))
            sr_capture_fail("capture readback invalidate failed");
        else
            sr_capture_publish_recorded(s_cap.map, s_cap_w * 4u, s_cap_order);
    }
    if (pass_ran && s_show_done) s_show_done(1, pass_submission);
    if ((ui_ran || s_renderer_terminal) && s_ui_done)
        s_ui_done(1, s_renderer_terminal && !s_device_lost);
    return 1;

display_busy:
    /* Not shown and not a failure: the window keeps the frame the display already has, and an
     * armed capture stays unserviced, so the caller resolves it as nothing attempted (fbcap.h). */
    return SDL3VK_PRESENT_DISPLAY_BUSY;

fail_acquired:
    /* Between a successful acquire and the submit: the image stays acquired and f->sem_acq
     * stays to be signalled, and neither is handed back without a present, so the renderer is
     * terminal (#1377). */
    s_renderer_terminal = 1;
fail:
    /* One exit for every failure above: the armed capture resolves as failed, never as
     * an invented success, and a show pass learns its picture was not shown. A failure that
     * turned the renderer terminal (a lost device or surface, an unclassified present result,
     * a step after the acquire) is named here unless the step that failed below (a fence wait,
     * a swapchain rebuild) printed its own line, so it has one line; every later present is
     * refused. */
    if (s_renderer_terminal && !s_terminal_reported)
        terminal_line("sdl3vk: %s; the renderer is terminal\n", why ? why : "present failed");
    sr_capture_fail(why);
    if (pass_ran && s_show_done) s_show_done(-1, pass_submission);
    if ((ui_ran || s_renderer_terminal) && s_ui_done)
        s_ui_done(0, s_renderer_terminal && !s_device_lost);
    return -1;
fail_quit:
    sr_capture_fail(why);
    return 0;
}

/* The present's host cost, and one more present unless it repeats a picture for a dialog. */
static void present_done(uint64_t started, int result) {
    if (started) sr_perf_present_done(started, s_present_again ? 0 : result);
}

int sdl3vk_present_rgba(const uint32_t *px) {
    uint64_t started = sr_perf_now_ns();
    int result = present_common(VK_NULL_HANDLE, PSP_W, PSP_H, px, NULL);
    present_done(started, result);
    return result;
}

static int present_upload(const uint32_t *px, int w, int h, const OskHitMap *keyboard) {
    if (!px || w < PSP_W || w > SDL3VK_UPLOAD_MAX_W || h != PSP_H) {
        sr_capture_fail("present_rgba_ex: unsupported picture size");
        return -1;
    }
    uint64_t started = sr_perf_now_ns();
    int result = present_common(VK_NULL_HANDLE, w, h, px, keyboard);
    present_done(started, result);
    return result;
}

int sdl3vk_present_rgba_ex(const uint32_t *px, int w, int h) {
    return present_upload(px, w, h, NULL);
}

int sdl3vk_present_keyboard(const uint32_t *px, int w, const OskHitMap *hits) {
    return present_upload(px, w, PSP_H, hits);
}

int sdl3vk_window_pixel_size(int *w, int *h) {
    int pw = 0, ph = 0;
    if (s_swap && s_swap_ext.width && s_swap_ext.height) {
        pw = (int)s_swap_ext.width;
        ph = (int)s_swap_ext.height;
    } else if (s_win) {
        (void)SDL_GetWindowSizeInPixels(s_win, &pw, &ph);
    }
    if (w) *w = pw;
    if (h) *h = ph;
    return pw > 0 && ph > 0;
}

int sdl3vk_present_image(void *vk_image) {
    /* 512x272 GE target: only the visible 480x272 region is shown */
    uint64_t started = sr_perf_now_ns();
    int result = present_common((VkImage)vk_image, PSP_W, PSP_H, NULL, NULL);
    present_done(started, result);
    return result;
}

int sdl3vk_present_image_ex(void *vk_image, int srcw, int srch) {
    /* render-scaled GE target: the visible region scales with the internal resolution. The
     * region is the blit and readback extent and sizes an armed capture's buffer, so a size no
     * image can have is refused, as sdl3vk_present_rgba_ex refuses its own. */
    if (srcw <= 0 || srch <= 0 || (uint32_t)srcw > s_max_image_dim ||
        (uint32_t)srch > s_max_image_dim) {
        sr_capture_fail("present_image_ex: unsupported picture size");
        return -1;
    }
    uint64_t started = sr_perf_now_ns();
    int result = present_common((VkImage)vk_image, srcw, srch, NULL, NULL);
    present_done(started, result);
    return result;
}

int sdl3vk_present_held(void) {
    if (!s_show_pass) return 0;
    uint64_t started = sr_perf_now_ns();
    int result = present_common(VK_NULL_HANDLE, PSP_W, PSP_H, NULL, NULL);
    present_done(started, result);
    return result;
}

int sdl3vk_wait_image(void *vk_image) {
    VkImage image=(VkImage)vk_image;
    if(!image||sdl3vk_device_lost())return 1;   /* a lost device uses nothing any more */
    for(int i=0;i<PRESENT_FRAMES;i++)
        if(s_frame[i].submitted&&s_frame[i].source==image&&!wait_present_frame(&s_frame[i]))
            return 0;
    return 1;
}

/* ---- pause overlay (#1159) ----------------------------------------------------------
 * While the game is stopped the pause presenter shows one image at the swapchain's size or
 * smaller (#4621). The pause menu (#5041) hands it over as two layers, the frozen game frame
 * with its scrim and the overlay screens on a transparent layer, composited on the GPU; the
 * older single-image API below still takes one composed image. The image is uploaded once per
 * change into a device-local image and copied, or scaled with a linear blit, to each acquired
 * swapchain image, so a present that shows the same image again costs no upload. The four formats overlay_format_order accepts must support
 * that blit (blit source and destination, linear filtering) in optimal tiling on every
 * Vulkan device, as the game's own present blit relies on. None of this is a game frame:
 * it never serves a capture or counts as a present. */

static VkImage        s_ovl_img;
static VkDeviceMemory s_ovl_img_mem;
static VkBuffer       s_ovl_buf;
static VkDeviceMemory s_ovl_buf_mem;
static void          *s_ovl_buf_map;
static uint32_t       s_ovl_w, s_ovl_h;
static uint32_t       s_ovl_for_w, s_ovl_for_h;   /* the swapchain extent it was composed for */
static VkFormat       s_ovl_fmt = VK_FORMAT_UNDEFINED;
static int            s_ovl_valid;

/* Layered pause overlay (#5041): base (opaque frozen frame + scrim) and menu (transparent
 * premultiplied-alpha UI layer) are uploaded separately and composited on the GPU at canvas
 * size before the existing copy/blit to the swapchain. Reuses the embedded UI shaders. */
static const uint32_t k_ovl_layer_vert_spv[] =
#include "../../ui/shaders/ui_vert.inc"
;
static const uint32_t k_ovl_layer_frag_spv[] =
#include "../../ui/shaders/ui_frag.inc"
;

typedef struct OverlayLayerVertex {
    float x, y, u, v;
    uint8_t rgba[4];
} OverlayLayerVertex;

static VkImage               s_ovl_layer_base_img;
static VkDeviceMemory        s_ovl_layer_base_mem;
static VkBuffer              s_ovl_layer_base_buf;
static VkDeviceMemory        s_ovl_layer_base_buf_mem;
static void                 *s_ovl_layer_base_buf_map;
static VkImage               s_ovl_layer_menu_img;
static VkDeviceMemory        s_ovl_layer_menu_mem;
static VkImageView           s_ovl_layer_menu_view;
static VkBuffer              s_ovl_layer_menu_buf;
static VkDeviceMemory        s_ovl_layer_menu_buf_mem;
static void                 *s_ovl_layer_menu_buf_map;
static VkImage               s_ovl_layer_comp_img;
static VkDeviceMemory        s_ovl_layer_comp_mem;
static VkImageView           s_ovl_layer_comp_view;
static VkFramebuffer         s_ovl_layer_comp_fb;
static VkBuffer              s_ovl_layer_vbuf;
static VkDeviceMemory        s_ovl_layer_vbuf_mem;
static VkRenderPass          s_ovl_layer_pass;
static VkSampler             s_ovl_layer_sampler;
static VkDescriptorSetLayout s_ovl_layer_desc_layout;
static VkDescriptorPool      s_ovl_layer_desc_pool;
static VkDescriptorSet       s_ovl_layer_desc;
static VkPipelineLayout      s_ovl_layer_pipe_layout;
static VkPipeline            s_ovl_layer_pipe;
static uint32_t              s_ovl_layer_w, s_ovl_layer_h;
static uint32_t              s_ovl_layer_for_w, s_ovl_layer_for_h;
static VkFormat              s_ovl_layer_fmt = VK_FORMAT_UNDEFINED;
static int                   s_ovl_layer_base_valid;
static int                   s_ovl_layer_menu_valid;
static int                   s_ovl_layer_composed;
static int                   s_ovl_layer_valid;

/* The CPU layouts the overlay image can be composed in: 8-bit channels, R,G,B,A or B,G,R,A. The
 * same table (sdl3vk_swap_format_order) is the only set create_swapchain picks from (#4545). */
static int overlay_format_order(VkFormat fmt, int *rgba) {
    return sdl3vk_swap_format_order((int)fmt, rgba, NULL);
}

#ifdef SR_VIDEOREC_SELFTEST
/* Selftest builds only (gpu_capture_selftest defines SR_VIDEOREC_SELFTEST; the shipped presenter
 * does not, so neither the flag nor its check exists there): makes sdl3vk_window_minimized()
 * report 1, so the surface selftest's minimized row runs where the window manager cannot
 * minimize a window (Xvfb), not only on Windows. */
static int s_window_minimized_fault = 0;
#endif

int sdl3vk_window_minimized(void) {
#ifdef SR_VIDEOREC_SELFTEST
    if (s_window_minimized_fault) return 1;
#endif
    return s_app_background || (s_win && (SDL_GetWindowFlags(s_win) & SDL_WINDOW_MINIMIZED) != 0);
}

int sdl3vk_present_unseen(void) {
    return s_present_unseen || sdl3vk_window_minimized();
}

int sdl3vk_fullscreen(void) {
#ifdef SDL_PLATFORM_ANDROID
    return -1;
#else
    if (!s_win || s_window_hidden) return -1;
    return (SDL_GetWindowFlags(s_win) & SDL_WINDOW_FULLSCREEN) != 0;
#endif
}

int sdl3vk_set_fullscreen(int on) {
    if (sdl3vk_fullscreen() < 0) return 0;
    if (!SDL_SetWindowFullscreen(s_win, on != 0)) {
        fprintf(stderr, "sdl3vk: fullscreen %s could not be applied: %s\n",
                on ? "on" : "off", SDL_GetError());
        return 0;
    }
    /* SDL applies the mode asynchronously; wait for it so the next overlay frame reads the
     * state the person chose. A window manager that never confirms only costs SDL's timeout. */
    pump_begin();   /* the sync pumps the window's events while it waits (#4335) */
    (void)SDL_SyncWindow(s_win);
    pump_end();
    fprintf(stderr, "sdl3vk: fullscreen %s\n", on ? "on" : "off");
    return 1;
}

static void wait_events_on_this_stack(void *arg) {
    uint32_t timeout_ms = *(const uint32_t *)arg;
    pump_begin();
    (void)SDL_WaitEventTimeout(NULL, timeout_ms > (uint32_t)INT32_MAX ? INT32_MAX : (Sint32)timeout_ms);
    pump_end();
}

/* Waiting pumps the events, which reaches Java on Android (poll_input). */
void sdl3vk_wait_events(uint32_t timeout_ms) {
    sr_coro_call_on_thread_stack(wait_events_on_this_stack, &timeout_ms);
}

int sdl3vk_present_scaling(void) { return s_scaling; }

int sdl3vk_window_scales(float *display_scale, float *pixels_per_point) {
    if (!s_win) return 0;
    int pw = 0, ph = 0, ww = 0, wh = 0;
    float scale = SDL_GetWindowDisplayScale(s_win);
    if (!(scale > 0.0f)) scale = 1.0f;
    (void)SDL_GetWindowSizeInPixels(s_win, &pw, &ph);
    (void)SDL_GetWindowSize(s_win, &ww, &wh);
    if (display_scale) *display_scale = scale;
    if (pixels_per_point) *pixels_per_point = ww > 0 && pw > 0 ? (float)pw / (float)ww : scale;
    return 1;
}

int sdl3vk_set_present_scaling(int mode) {
    if (mode != SDL3VK_SCALING_SHARP && mode != SDL3VK_SCALING_INTEGER &&
        mode != SDL3VK_SCALING_BILINEAR) return 0;
    s_scaling = mode;
    return 1;
}

uint64_t sdl3vk_display_period_ns(void) {
    if (!s_win) return 0;
    const SDL_DisplayMode *mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(s_win));
    if (!mode || mode->refresh_rate <= 0.0f) return 0;
    return (uint64_t)(1000000000.0 / (double)mode->refresh_rate);
}

unsigned sdl3vk_take_shown(SrShown *out, unsigned cap, SrScreen *screen) {
    unsigned n = 0;
    if (s_screen_stale) {
        /* What was shown before the change goes with it. */
        s_screen_stale = 0;
        s_screen_epoch++;
        s_screen_period_ns = sdl3vk_display_period_ns();
        cap = 0;
    }
    screen->epoch = s_screen_epoch;
    screen->period_ns = s_shown_thread && s_shown_fifo && !sr_videorec_active() ? s_screen_period_ns : 0u;
    screen->room = s_swap_n ? s_swap_n - 1u : 0u;   /* one image is on the screen */
    if (!s_shown_thread) return 0;
    SDL_LockMutex(s_shown_mutex);
    if (!cap || !screen->period_ns) {
        s_shown_n = 0;
    } else {
        n = s_shown_n < cap ? s_shown_n : cap;
        memcpy(out, s_shown, n * sizeof(*out));
        s_shown_n -= n;
        memmove(s_shown, s_shown + n, s_shown_n * sizeof(*out));
    }
    SDL_UnlockMutex(s_shown_mutex);
    return n;
}

int sdl3vk_overlay_extent(int *w, int *h, int *rgba) {
    int order = 0;
    /* A lost window surface is replaced first, as a game present does (#360). A replacement
     * that turns the renderer terminal is told to the pause caller, as a failed overlay present
     * is, so the pause ends instead of waiting on a window it can no longer draw. */
    if (s_dev && !s_renderer_terminal) (void)apply_pending_resize();
    if (s_dev && !s_renderer_terminal && (s_app_background || s_surface_lost || !s_swap))
        (void)surface_ready();
    /* A window that had no pixels when a rebuild was due gets its swapchain once it has (#5925). */
    else if (s_dev && !s_renderer_terminal && s_swap_no_pixels)
        (void)create_swapchain();
    if (s_renderer_terminal) return -1;
    if (!s_dev || !s_swap || s_surface_lost || s_swap_no_pixels || sdl3vk_window_minimized() ||
        !s_swap_ext.width || !s_swap_ext.height || !overlay_format_order(s_swap_fmt, &order))
        return 0;
    if (w) *w = (int)s_swap_ext.width;
    if (h) *h = (int)s_swap_ext.height;
    if (rgba) *rgba = order;
    return 1;
}

/* Uploads and draws share a queue. The transfer barriers order the draw, so only reuse
 * or destruction of the staging memory and command buffer needs a host wait. */
static int s_overlay_upload_pending;

static int overlay_upload_ready(uint64_t timeout) {
    if (!s_overlay_upload_pending) return 1;
    VkResult r = PSTEP_VK(PSTEP_OVL_WAIT, vkWaitForFences(s_dev, 1, &s_fence, VK_TRUE, timeout));
    if (r == VK_TIMEOUT) return SDL3VK_OVERLAY_BUSY;
    if (vk_failed(r, "the pause menu upload's vkWaitForFences")) {
        /* The upload may still be running: s_cmd and s_fence cannot be reused (#1377). */
        if (!sdl3vk_device_lost())
            fprintf(stderr, "sdl3vk: pause overlay upload fence wait failed: %d; the renderer is terminal\n",
                    (int)r);
        s_renderer_terminal = 1;
        return -1;
    }
    s_overlay_upload_pending = 0;
    return 1;
}

void sdl3vk_overlay_release(void) {
    if (!s_dev) return;
    if (!sdl3vk_device_lost()) (void)overlay_upload_ready(UINT64_MAX);
    s_overlay_upload_pending = 0;
    if (s_ovl_img || s_ovl_buf || s_ovl_layer_base_img || s_ovl_layer_menu_img ||
        s_ovl_layer_comp_img || s_ovl_layer_base_buf || s_ovl_layer_menu_buf ||
        s_ovl_layer_vbuf || s_ovl_layer_pipe || s_ovl_layer_pass)
        (void)wait_all_present_frames();
    if (s_ovl_buf_map) vkUnmapMemory(s_dev, s_ovl_buf_mem);
    if (s_ovl_buf)     vkDestroyBuffer(s_dev, s_ovl_buf, NULL);
    if (s_ovl_buf_mem) vkFreeMemory(s_dev, s_ovl_buf_mem, NULL);
    if (s_ovl_img)     vkDestroyImage(s_dev, s_ovl_img, NULL);
    if (s_ovl_img_mem) vkFreeMemory(s_dev, s_ovl_img_mem, NULL);
    s_ovl_buf_map = NULL;
    s_ovl_buf = VK_NULL_HANDLE;
    s_ovl_buf_mem = VK_NULL_HANDLE;
    s_ovl_img = VK_NULL_HANDLE;
    s_ovl_img_mem = VK_NULL_HANDLE;
    s_ovl_w = s_ovl_h = 0;
    s_ovl_for_w = s_ovl_for_h = 0;
    s_ovl_fmt = VK_FORMAT_UNDEFINED;
    s_ovl_valid = 0;

    if (s_ovl_layer_pipe)         vkDestroyPipeline(s_dev, s_ovl_layer_pipe, NULL);
    if (s_ovl_layer_pipe_layout)  vkDestroyPipelineLayout(s_dev, s_ovl_layer_pipe_layout, NULL);
    if (s_ovl_layer_desc_pool)    vkDestroyDescriptorPool(s_dev, s_ovl_layer_desc_pool, NULL);
    if (s_ovl_layer_desc_layout)  vkDestroyDescriptorSetLayout(s_dev, s_ovl_layer_desc_layout, NULL);
    if (s_ovl_layer_sampler)      vkDestroySampler(s_dev, s_ovl_layer_sampler, NULL);
    if (s_ovl_layer_comp_fb)      vkDestroyFramebuffer(s_dev, s_ovl_layer_comp_fb, NULL);
    if (s_ovl_layer_pass)         vkDestroyRenderPass(s_dev, s_ovl_layer_pass, NULL);
    if (s_ovl_layer_comp_view)    vkDestroyImageView(s_dev, s_ovl_layer_comp_view, NULL);
    if (s_ovl_layer_comp_img)     vkDestroyImage(s_dev, s_ovl_layer_comp_img, NULL);
    if (s_ovl_layer_comp_mem)     vkFreeMemory(s_dev, s_ovl_layer_comp_mem, NULL);
    if (s_ovl_layer_menu_view)    vkDestroyImageView(s_dev, s_ovl_layer_menu_view, NULL);
    if (s_ovl_layer_menu_img)     vkDestroyImage(s_dev, s_ovl_layer_menu_img, NULL);
    if (s_ovl_layer_menu_mem)     vkFreeMemory(s_dev, s_ovl_layer_menu_mem, NULL);
    if (s_ovl_layer_base_img)     vkDestroyImage(s_dev, s_ovl_layer_base_img, NULL);
    if (s_ovl_layer_base_mem)     vkFreeMemory(s_dev, s_ovl_layer_base_mem, NULL);
    if (s_ovl_layer_vbuf)         vkDestroyBuffer(s_dev, s_ovl_layer_vbuf, NULL);
    if (s_ovl_layer_vbuf_mem)     vkFreeMemory(s_dev, s_ovl_layer_vbuf_mem, NULL);
    if (s_ovl_layer_menu_buf_map) vkUnmapMemory(s_dev, s_ovl_layer_menu_buf_mem);
    if (s_ovl_layer_menu_buf)     vkDestroyBuffer(s_dev, s_ovl_layer_menu_buf, NULL);
    if (s_ovl_layer_menu_buf_mem) vkFreeMemory(s_dev, s_ovl_layer_menu_buf_mem, NULL);
    if (s_ovl_layer_base_buf_map) vkUnmapMemory(s_dev, s_ovl_layer_base_buf_mem);
    if (s_ovl_layer_base_buf)     vkDestroyBuffer(s_dev, s_ovl_layer_base_buf, NULL);
    if (s_ovl_layer_base_buf_mem) vkFreeMemory(s_dev, s_ovl_layer_base_buf_mem, NULL);
    s_ovl_layer_pipe = VK_NULL_HANDLE;
    s_ovl_layer_pipe_layout = VK_NULL_HANDLE;
    s_ovl_layer_desc_pool = VK_NULL_HANDLE;
    s_ovl_layer_desc = VK_NULL_HANDLE;
    s_ovl_layer_desc_layout = VK_NULL_HANDLE;
    s_ovl_layer_sampler = VK_NULL_HANDLE;
    s_ovl_layer_comp_fb = VK_NULL_HANDLE;
    s_ovl_layer_pass = VK_NULL_HANDLE;
    s_ovl_layer_comp_view = VK_NULL_HANDLE;
    s_ovl_layer_comp_img = VK_NULL_HANDLE;
    s_ovl_layer_comp_mem = VK_NULL_HANDLE;
    s_ovl_layer_menu_view = VK_NULL_HANDLE;
    s_ovl_layer_menu_img = VK_NULL_HANDLE;
    s_ovl_layer_menu_mem = VK_NULL_HANDLE;
    s_ovl_layer_base_img = VK_NULL_HANDLE;
    s_ovl_layer_base_mem = VK_NULL_HANDLE;
    s_ovl_layer_vbuf = VK_NULL_HANDLE;
    s_ovl_layer_vbuf_mem = VK_NULL_HANDLE;
    s_ovl_layer_menu_buf_map = NULL;
    s_ovl_layer_menu_buf = VK_NULL_HANDLE;
    s_ovl_layer_menu_buf_mem = VK_NULL_HANDLE;
    s_ovl_layer_base_buf_map = NULL;
    s_ovl_layer_base_buf = VK_NULL_HANDLE;
    s_ovl_layer_base_buf_mem = VK_NULL_HANDLE;
    s_ovl_layer_w = s_ovl_layer_h = 0;
    s_ovl_layer_for_w = s_ovl_layer_for_h = 0;
    s_ovl_layer_fmt = VK_FORMAT_UNDEFINED;
    s_ovl_layer_base_valid = 0;
    s_ovl_layer_menu_valid = 0;
    s_ovl_layer_composed = 0;
    s_ovl_layer_valid = 0;
}

/* A step of a pause overlay's upload or present failed: said in one line. A lost device enters
 * the graphics restart path while the pause stays open (gui_pause_frame, #5857). Always -1. */
static int overlay_step_failed(const char *step, VkResult r) {
    if (r == VK_ERROR_DEVICE_LOST) {
        (void)vk_failed(r, step);   /* the device-restart path owns a lost device (#5857) */
    } else {
        fprintf(stderr, "sdl3vk: pause overlay: %s failed: %d\n", step, (int)r);
    }
    return -1;
}

/* The swapchain a pause overlay's acquire or present (`presented`) found out of date. 2: compose
 * again, now or, for a window with no pixels, once sdl3vk_overlay_extent says it has some
 * (#5925); -1: it could not be rebuilt, which after a present ends the renderer. */
static int overlay_rebuild_swapchain(int presented) {
    if (create_swapchain()) return 2;
    /* The rebuild found the surface lost: it is replaced here (#360). */
    if (s_surface_lost) return surface_ready() > 0 ? 2 : -1;
    if (s_swap_no_pixels || sdl3vk_window_minimized()) return 2;
    if (presented) {
        s_renderer_terminal = 1;
        fprintf(stderr, "sdl3vk: pause overlay: swapchain rebuild failed\n");
    }
    return -1;
}

/* An overlay upload's commands go into s_cmd between these two; both name a call that failed. */
static int overlay_upload_begin(const VkCommandBufferBeginInfo *bi) {
    VkResult r = vkResetCommandBuffer(s_cmd, 0);
    if (r == VK_SUCCESS) r = vkBeginCommandBuffer(s_cmd, bi);
    if (r == VK_SUCCESS) return 1;
    (void)overlay_step_failed("starting the upload", r);
    return 0;
}

static int overlay_upload_submit(void) {
    VkResult r = vkEndCommandBuffer(s_cmd);
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s_cmd;
    if (r == VK_SUCCESS) r = vkResetFences(s_dev, 1, &s_fence);
    if (r == VK_SUCCESS)
        r = PSTEP_VK(PSTEP_OVERLAY_SUBMIT,
                     PSTEP_VK(PSTEP_OVL_SUBMIT, vkQueueSubmit(s_queue, 1, &si, s_fence)));
    if (r != VK_SUCCESS) {
        (void)overlay_step_failed("the pause menu upload's vkQueueSubmit", r);
        return 0;
    }
    sdl3vk_note_gpu_work("a pause menu upload", 1u);
    s_overlay_upload_pending = 1;
    return overlay_upload_ready(0) >= 0;
}

static int overlay_ensure(uint32_t w, uint32_t h) {
    if (s_ovl_img && s_ovl_w == w && s_ovl_h == h && s_ovl_fmt == s_swap_fmt) return 1;
    sdl3vk_overlay_release();
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = (VkDeviceSize)w * h * 4u;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    if (vkCreateBuffer(s_dev, &bci, NULL, &s_ovl_buf) != VK_SUCCESS) goto fail;
    vkGetBufferMemoryRequirements(s_dev, s_ovl_buf, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, &s_ovl_buf_mem) != VK_SUCCESS ||
        vkBindBufferMemory(s_dev, s_ovl_buf, s_ovl_buf_mem, 0) != VK_SUCCESS ||
        vkMapMemory(s_dev, s_ovl_buf_mem, 0, VK_WHOLE_SIZE, 0, &s_ovl_buf_map) != VK_SUCCESS)
        goto fail;

    VkImageCreateInfo imi = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imi.imageType = VK_IMAGE_TYPE_2D;
    imi.format = s_swap_fmt;
    imi.extent.width = w; imi.extent.height = h; imi.extent.depth = 1;
    imi.mipLevels = 1; imi.arrayLayers = 1; imi.samples = VK_SAMPLE_COUNT_1_BIT;
    imi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imi.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    imi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &imi, NULL, &s_ovl_img) != VK_SUCCESS) goto fail;
    vkGetImageMemoryRequirements(s_dev, s_ovl_img, &mr);
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, &s_ovl_img_mem) != VK_SUCCESS ||
        vkBindImageMemory(s_dev, s_ovl_img, s_ovl_img_mem, 0) != VK_SUCCESS)
        goto fail;
    s_ovl_w = w; s_ovl_h = h;
    s_ovl_fmt = s_swap_fmt;
    return 1;
fail:
    fprintf(stderr, "sdl3vk: pause overlay image (%ux%u) could not be created\n", w, h);
    sdl3vk_overlay_release();
    return 0;
}

/* Every present that read the old image has finished first. */
static int overlay_upload(const void *px, int pitch) {
    const size_t row = (size_t)s_ovl_w * 4u;
    if (pitch < 0 || (size_t)pitch < row) return 0;
    if ((size_t)pitch == row)
        memcpy(s_ovl_buf_map, px, row * s_ovl_h);   /* rows without padding: one copy */
    else
        for (uint32_t y = 0; y < s_ovl_h; y++)
            memcpy((uint8_t *)s_ovl_buf_map + y * row, (const uint8_t *)px + (size_t)y * (size_t)pitch,
                   row);
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!overlay_upload_begin(&bi)) return 0;
    barrier(s_cmd, s_ovl_img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = s_ovl_w; bic.imageExtent.height = s_ovl_h; bic.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(s_cmd, s_ovl_buf, s_ovl_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
    barrier(s_cmd, s_ovl_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    if (!overlay_upload_submit()) return 0;
    s_ovl_valid = 1;
    return 1;
}

int sdl3vk_present_overlay(const void *px, int pitch) {
    return sdl3vk_present_overlay_scaled(px, pitch, (int)s_swap_ext.width, (int)s_swap_ext.height);
}

/* The blit that shows an overlay image smaller than the swapchain (#4621): all of the image,
 * the right way up, over the whole swapchain image, filtered linearly. Returns the filter to
 * blit with. The capture selftest checks the region and filter the present uses. */
static VkFilter overlay_scale_blit_for(uint32_t src_w, uint32_t src_h, VkImageBlit *ib) {
    memset(ib, 0, sizeof(*ib));
    ib->srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ib->srcSubresource.layerCount = 1;
    ib->dstSubresource = ib->srcSubresource;
    ib->srcOffsets[1].x = (int32_t)src_w;
    ib->srcOffsets[1].y = (int32_t)src_h;
    ib->srcOffsets[1].z = 1;
    ib->dstOffsets[1].x = (int32_t)s_swap_ext.width;
    ib->dstOffsets[1].y = (int32_t)s_swap_ext.height;
    ib->dstOffsets[1].z = 1;
    return VK_FILTER_LINEAR;
}

static VkFilter overlay_scale_blit(VkImageBlit *ib) {
    return overlay_scale_blit_for(s_ovl_w, s_ovl_h, ib);
}

/* A new upload can replace both layers, so check all readers before changing either. */
static int overlay_ready(int upload) {
    for (uint32_t i = 0; i < PRESENT_FRAMES; i++) {
        if (!upload && i != s_frame_cursor) continue;
        int ready = poll_present_frame(&s_frame[i]);
        if (ready <= 0) return ready < 0 ? -1 : SDL3VK_OVERLAY_BUSY;
    }
    return upload ? overlay_upload_ready(0) : 1;
}

static int overlay_acquire(PresentFrame *f, uint32_t *idx) {
    VkResult ar = PSTEP_VK(PSTEP_ACQUIRE, present_acquire(0, f->sem_acq, idx));
    if (ar == VK_NOT_READY || ar == VK_TIMEOUT) return SDL3VK_OVERLAY_BUSY;
    if (ar == VK_ERROR_OUT_OF_DATE_KHR) {
        return overlay_rebuild_swapchain(0);
    }
    /* A lost surface acquired nothing and is replaced, as in present_common (#360). */
    if (ar == VK_ERROR_SURFACE_LOST_KHR) {
        s_surface_lost = 1;
        return surface_ready() > 0 ? 2 : -1;
    }
    /* VK_SUBOPTIMAL_KHR acquired an image that can still be shown; the present below
     * reports it again and the swapchain is rebuilt there. A lost device is terminal; any
     * other failed acquire acquired nothing. */
    if (ar != VK_SUCCESS && ar != VK_SUBOPTIMAL_KHR) {
        return overlay_step_failed("the acquire", ar);
    }
    /* As in present_common, sem_acq orders the previous use of this image. Never
     * abandon an acquired image or its semaphore just because that fence is pending. */
    const VkFence fence = present_image_claim(*idx, f);
    if (fence) {
        VkResult r = PSTEP_VK(PSTEP_IMAGE_WAIT, vkGetFenceStatus(s_dev, fence));
        if (r != VK_NOT_READY && vk_failed(r, "the pause menu's swapchain image vkGetFenceStatus")) {
            if (!sdl3vk_device_lost())
                terminal_line("sdl3vk: pause image fence status failed: %d\n", (int)r);
            s_renderer_terminal = 1;
            return -1;
        }
    }
    return 1;
}

int sdl3vk_present_overlay_scaled(const void *px, int pitch, int iw, int ih) {
    if (s_renderer_terminal || !s_dev) return -1;
    if (s_quit_requested) return 0;
    if (s_app_background || s_surface_lost || !s_swap) return surface_ready() > 0 ? 2 : -1;
    int order = 0;
    const uint32_t w = s_swap_ext.width, h = s_swap_ext.height;
    if (!overlay_format_order(s_swap_fmt, &order)) return -1;
    int ready = overlay_ready(px != NULL);
    if (ready != 1) return ready;
    if (px) {
        if (iw <= 0 || ih <= 0) return -1;
        if ((uint32_t)iw > w || (uint32_t)ih > h) return 2;
        if (!overlay_ensure((uint32_t)iw, (uint32_t)ih) || !overlay_upload(px, pitch)) {
            s_ovl_valid = 0;
            return -1;
        }
        s_ovl_for_w = w;
        s_ovl_for_h = h;
    }
    if (!s_ovl_valid || s_ovl_for_w != w || s_ovl_for_h != h || s_ovl_fmt != s_swap_fmt) return 2;

    PresentFrame *f = &s_frame[s_frame_cursor];
    uint32_t idx = 0;
    ready = overlay_acquire(f, &idx);
    if (ready != 1) return ready;
    const char *fail_why = NULL;

    VkCommandBuffer cmd = f->cmd;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!fail_why && vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) fail_why = "vkResetCommandBuffer failed";
    if (!fail_why && vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) fail_why = "vkBeginCommandBuffer failed";
    if (fail_why) {
        if (!sdl3vk_device_lost())
            fprintf(stderr, "sdl3vk: pause overlay: %s; the renderer is terminal\n", fail_why);
        s_renderer_terminal = 1;
        return -1;
    }
    present_canvas_begin(cmd, idx);
    const VkImage canvas = present_canvas(idx);
    if (s_ovl_w == w && s_ovl_h == h) {
        VkImageCopy ic = {0};
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.extent.width = w; ic.extent.height = h; ic.extent.depth = 1;
        vkCmdCopyImage(cmd, s_ovl_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        /* A smaller canvas (#4621): scaled up over the whole swapchain image. */
        VkImageBlit ib;
        const VkFilter filter = overlay_scale_blit(&ib);
        vkCmdBlitImage(cmd, s_ovl_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, filter);
    }
    present_canvas_finish(cmd, idx);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) fail_why = "vkEndCommandBuffer failed";

    VkPipelineStageFlags wait_st = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f->sem_acq;
    si.pWaitDstStageMask = &wait_st;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s_swap_sem_done[idx];
    if (!fail_why && vkResetFences(s_dev, 1, &f->fence) != VK_SUCCESS) fail_why = "vkResetFences failed";
    if (!fail_why && vk_failed(PSTEP_VK(PSTEP_SUBMIT, vkQueueSubmit(s_queue, 1, &si, f->fence)),
                               "the pause menu's vkQueueSubmit"))
        fail_why = "vkQueueSubmit failed";
    if (fail_why) {
        if (!sdl3vk_device_lost())
            fprintf(stderr, "sdl3vk: pause overlay: %s; the renderer is terminal\n", fail_why);
        s_renderer_terminal = 1;
        return -1;
    }
    present_frame_submitted(f);
    sdl3vk_note_gpu_work("a pause menu frame", 1u);
    f->source = VK_NULL_HANDLE;

    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s_swap_sem_done[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s_swap;
    pi.pImageIndices = &idx;
    int did_present = 0;
    const char *why = NULL;
    const PresentDisposition disp =
        classify_present(PSTEP_VK(PSTEP_PRESENT, vkQueuePresentKHR(s_queue, &pi)), &did_present, &why);
    if (did_present) s_surface_proven = 1;
    switch (disp) {
    case PRESENT_OK:
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        return 1;
    case PRESENT_ENQUEUED_REBUILD:
    case PRESENT_OUT_OF_DATE:
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        if (disp == PRESENT_ENQUEUED_REBUILD && !swap_suboptimal_needs_rebuild()) return 1;
        return overlay_rebuild_swapchain(1);
    case PRESENT_NOT_ENQUEUED:
        /* The image is still acquired: recover the frame and rebuild the swapchain to hand it
         * back, as present_common does (#1377); a rebuild that found the surface lost leaves
         * that to the surface replacement (#360). */
        if (!recover_unenqueued_present(f, idx) ||
            (!create_swapchain() && !s_surface_lost && !s_swap_no_pixels))
            s_renderer_terminal = 1;
        fprintf(stderr, "sdl3vk: pause overlay present failed: %s\n", why ? why : "not enqueued");
        return -1;
    case PRESENT_SURFACE_LOST:
        /* Enqueued, as in present_common: the surface is replaced once the queue is idle. */
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        s_surface_lost = 1;
        return surface_ready() > 0 ? 2 : -1;
    case PRESENT_TERMINAL:
        sdl3vk_device_lost_at("the pause menu's vkQueuePresentKHR");
        return -1;
    case PRESENT_UNCLASSIFIED:
    default:
        s_renderer_terminal = 1;
        fprintf(stderr, "sdl3vk: pause overlay present failed: %s\n", why ? why : "terminal");
        return -1;
    }
}

static int overlay_create_host_buf(VkDeviceSize size, VkBufferUsageFlags usage,
                                   VkBuffer *out_buf, VkDeviceMemory *out_mem, void **out_map) {
    VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bci.size = size;
    bci.usage = usage;
    if (vkCreateBuffer(s_dev, &bci, NULL, out_buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetBufferMemoryRequirements(s_dev, *out_buf, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, out_mem) != VK_SUCCESS ||
        vkBindBufferMemory(s_dev, *out_buf, *out_mem, 0) != VK_SUCCESS)
        return 0;
    if (out_map && vkMapMemory(s_dev, *out_mem, 0, VK_WHOLE_SIZE, 0, out_map) != VK_SUCCESS)
        return 0;
    return 1;
}

static int overlay_create_dev_image(uint32_t w, uint32_t h, VkFormat fmt,
                                    VkImageCreateFlags flags, VkImageUsageFlags usage,
                                    VkImage *out_img, VkDeviceMemory *out_mem) {
    VkImageCreateInfo imi = { .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    imi.flags = flags;
    imi.imageType = VK_IMAGE_TYPE_2D;
    imi.format = fmt;
    imi.extent.width = w;
    imi.extent.height = h;
    imi.extent.depth = 1;
    imi.mipLevels = 1;
    imi.arrayLayers = 1;
    imi.samples = VK_SAMPLE_COUNT_1_BIT;
    imi.tiling = VK_IMAGE_TILING_OPTIMAL;
    imi.usage = usage;
    imi.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(s_dev, &imi, NULL, out_img) != VK_SUCCESS) return 0;
    VkMemoryRequirements mr;
    vkGetImageMemoryRequirements(s_dev, *out_img, &mr);
    VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    mai.allocationSize = mr.size;
    mai.memoryTypeIndex = find_mem_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (mai.memoryTypeIndex == UINT32_MAX ||
        vkAllocateMemory(s_dev, &mai, NULL, out_mem) != VK_SUCCESS ||
        vkBindImageMemory(s_dev, *out_img, *out_mem, 0) != VK_SUCCESS)
        return 0;
    return 1;
}

static int overlay_create_view(VkImage img, VkFormat fmt, VkImageView *out_view) {
    VkImageViewCreateInfo ivci = { .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    ivci.image = img;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = fmt;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.levelCount = 1;
    ivci.subresourceRange.layerCount = 1;
    return vkCreateImageView(s_dev, &ivci, NULL, out_view) == VK_SUCCESS;
}

/* The embedded shaders that lay the menu over the frame are SPIR-V 1.3, which needs Vulkan 1.1. */
int sdl3vk_overlay_layers_supported(void) {
    return s_pdev_api_version >= VK_API_VERSION_1_1;
}

static int overlay_layers_ensure(uint32_t w, uint32_t h) {
    if (s_ovl_layer_comp_img && s_ovl_layer_w == w && s_ovl_layer_h == h &&
        s_ovl_layer_fmt == s_swap_fmt)
        return 1;
    sdl3vk_overlay_release();
    int rgba = 0;
    if (!overlay_format_order(s_swap_fmt, &rgba)) goto fail;
    if (pstep_skips(PSTEP_OVERLAY_LAYERS)) goto fail;
    if (!sdl3vk_overlay_layers_supported()) {
        fprintf(stderr, "sdl3vk: pause overlay layers need Vulkan 1.1+ for embedded SPIR-V 1.3\n");
        goto fail;
    }
    /* Composite in UNORM space so fixed-function blending matches SDL's software blend even when
     * the swapchain uses an _SRGB format; the composite image itself keeps s_swap_fmt so the final
     * copy or linear blit to the swapchain behaves identically to the single-image overlay path. */
    const VkFormat unorm_fmt = rgba ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM;
    const VkDeviceSize layer_bytes = (VkDeviceSize)w * (VkDeviceSize)h * 4u;
    if (!overlay_create_host_buf(layer_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                 &s_ovl_layer_base_buf, &s_ovl_layer_base_buf_mem,
                                 &s_ovl_layer_base_buf_map))
        goto fail;
    if (!overlay_create_host_buf(layer_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                                 &s_ovl_layer_menu_buf, &s_ovl_layer_menu_buf_mem,
                                 &s_ovl_layer_menu_buf_map))
        goto fail;
    {
        void *vmap = NULL;
        const float fw = (float)w, fh = (float)h;
        const OverlayLayerVertex quad[4] = {
            { 0.0f, 0.0f, 0.0f, 0.0f, { 255, 255, 255, 255 } },
            { fw,   0.0f, 1.0f, 0.0f, { 255, 255, 255, 255 } },
            { 0.0f, fh,   0.0f, 1.0f, { 255, 255, 255, 255 } },
            { fw,   fh,   1.0f, 1.0f, { 255, 255, 255, 255 } },
        };
        if (!overlay_create_host_buf(sizeof(quad), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT,
                                     &s_ovl_layer_vbuf, &s_ovl_layer_vbuf_mem, &vmap))
            goto fail;
        memcpy(vmap, quad, sizeof(quad));
        vkUnmapMemory(s_dev, s_ovl_layer_vbuf_mem);
    }
    if (!overlay_create_dev_image(w, h, s_swap_fmt, 0,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                  &s_ovl_layer_base_img, &s_ovl_layer_base_mem))
        goto fail;
    if (!overlay_create_dev_image(w, h, unorm_fmt, 0,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                  &s_ovl_layer_menu_img, &s_ovl_layer_menu_mem) ||
        !overlay_create_view(s_ovl_layer_menu_img, unorm_fmt, &s_ovl_layer_menu_view))
        goto fail;
    if (!overlay_create_dev_image(w, h, s_swap_fmt,
                                  s_swap_fmt != unorm_fmt ? VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT : 0,
                                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                  &s_ovl_layer_comp_img, &s_ovl_layer_comp_mem) ||
        !overlay_create_view(s_ovl_layer_comp_img, unorm_fmt, &s_ovl_layer_comp_view))
        goto fail;

    {
        VkAttachmentDescription att = {0};
        att.format = unorm_fmt;
        att.samples = VK_SAMPLE_COUNT_1_BIT;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        att.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        att.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        VkAttachmentReference ref = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription sub = {0};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkSubpassDependency dep = {0};
        dep.srcSubpass = 0;
        dep.dstSubpass = VK_SUBPASS_EXTERNAL;
        dep.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dep.dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT;
        dep.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        dep.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        dep.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
        VkRenderPassCreateInfo rpci = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO };
        rpci.attachmentCount = 1;
        rpci.pAttachments = &att;
        rpci.subpassCount = 1;
        rpci.pSubpasses = &sub;
        rpci.dependencyCount = 1;
        rpci.pDependencies = &dep;
        if (vkCreateRenderPass(s_dev, &rpci, NULL, &s_ovl_layer_pass) != VK_SUCCESS) goto fail;
    }
    {
        VkFramebufferCreateInfo fbci = { .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO };
        fbci.renderPass = s_ovl_layer_pass;
        fbci.attachmentCount = 1;
        fbci.pAttachments = &s_ovl_layer_comp_view;
        fbci.width = w;
        fbci.height = h;
        fbci.layers = 1;
        if (vkCreateFramebuffer(s_dev, &fbci, NULL, &s_ovl_layer_comp_fb) != VK_SUCCESS) goto fail;
    }
    {
        VkSamplerCreateInfo sci = { .sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
        sci.magFilter = VK_FILTER_NEAREST;
        sci.minFilter = VK_FILTER_NEAREST;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(s_dev, &sci, NULL, &s_ovl_layer_sampler) != VK_SUCCESS) goto fail;
    }
    {
        VkDescriptorSetLayoutBinding dslb = {0};
        dslb.binding = 0;
        dslb.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        dslb.descriptorCount = 1;
        dslb.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        VkDescriptorSetLayoutCreateInfo dslci = {
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO
        };
        dslci.bindingCount = 1;
        dslci.pBindings = &dslb;
        if (vkCreateDescriptorSetLayout(s_dev, &dslci, NULL, &s_ovl_layer_desc_layout) != VK_SUCCESS)
            goto fail;

        VkDescriptorPoolSize dps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1 };
        VkDescriptorPoolCreateInfo dpci = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
        dpci.maxSets = 1;
        dpci.poolSizeCount = 1;
        dpci.pPoolSizes = &dps;
        if (vkCreateDescriptorPool(s_dev, &dpci, NULL, &s_ovl_layer_desc_pool) != VK_SUCCESS)
            goto fail;

        VkDescriptorSetAllocateInfo dsai = { .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        dsai.descriptorPool = s_ovl_layer_desc_pool;
        dsai.descriptorSetCount = 1;
        dsai.pSetLayouts = &s_ovl_layer_desc_layout;
        if (vkAllocateDescriptorSets(s_dev, &dsai, &s_ovl_layer_desc) != VK_SUCCESS) goto fail;

        VkDescriptorImageInfo dii = {0};
        dii.sampler = s_ovl_layer_sampler;
        dii.imageView = s_ovl_layer_menu_view;
        dii.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        VkWriteDescriptorSet wds = { .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET };
        wds.dstSet = s_ovl_layer_desc;
        wds.dstBinding = 0;
        wds.descriptorCount = 1;
        wds.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        wds.pImageInfo = &dii;
        vkUpdateDescriptorSets(s_dev, 1, &wds, 0, NULL);
    }
    {
        VkPushConstantRange pcr = { VK_SHADER_STAGE_VERTEX_BIT, 0, (uint32_t)(sizeof(float) * 2u) };
        VkPipelineLayoutCreateInfo plci = { .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
        plci.setLayoutCount = 1;
        plci.pSetLayouts = &s_ovl_layer_desc_layout;
        plci.pushConstantRangeCount = 1;
        plci.pPushConstantRanges = &pcr;
        if (vkCreatePipelineLayout(s_dev, &plci, NULL, &s_ovl_layer_pipe_layout) != VK_SUCCESS)
            goto fail;
    }
    {
        VkShaderModule vert = VK_NULL_HANDLE, frag = VK_NULL_HANDLE;
        VkShaderModuleCreateInfo smci = { .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
        smci.codeSize = sizeof(k_ovl_layer_vert_spv);
        smci.pCode = k_ovl_layer_vert_spv;
        VkResult vr = vkCreateShaderModule(s_dev, &smci, NULL, &vert);
        smci.codeSize = sizeof(k_ovl_layer_frag_spv);
        smci.pCode = k_ovl_layer_frag_spv;
        VkResult fr = vr == VK_SUCCESS ? vkCreateShaderModule(s_dev, &smci, NULL, &frag)
                                       : VK_ERROR_INITIALIZATION_FAILED;
        VkResult pr = VK_ERROR_INITIALIZATION_FAILED;
        if (vr == VK_SUCCESS && fr == VK_SUCCESS) {
            VkPipelineShaderStageCreateInfo stages[2] = {
                { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vert, .pName = "main" },
                { .sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                  .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = frag, .pName = "main" },
            };
            VkVertexInputBindingDescription vbind = {
                0, (uint32_t)sizeof(OverlayLayerVertex), VK_VERTEX_INPUT_RATE_VERTEX
            };
            VkVertexInputAttributeDescription vattr[3] = {
                { 0, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(OverlayLayerVertex, x) },
                { 1, 0, VK_FORMAT_R32G32_SFLOAT, (uint32_t)offsetof(OverlayLayerVertex, u) },
                { 2, 0, VK_FORMAT_R8G8B8A8_UNORM, (uint32_t)offsetof(OverlayLayerVertex, rgba) },
            };
            VkPipelineVertexInputStateCreateInfo vi = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
                .vertexBindingDescriptionCount = 1, .pVertexBindingDescriptions = &vbind,
                .vertexAttributeDescriptionCount = 3, .pVertexAttributeDescriptions = vattr,
            };
            VkPipelineInputAssemblyStateCreateInfo ia = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP,
            };
            VkViewport vp = { 0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f };
            VkRect2D sc = { { 0, 0 }, { w, h } };
            VkPipelineViewportStateCreateInfo vps = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
                .viewportCount = 1, .pViewports = &vp,
                .scissorCount = 1, .pScissors = &sc,
            };
            VkPipelineRasterizationStateCreateInfo rs = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                .polygonMode = VK_POLYGON_MODE_FILL,
                .cullMode = VK_CULL_MODE_NONE,
                .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE,
                .lineWidth = 1.0f,
            };
            VkPipelineMultisampleStateCreateInfo ms = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
            };
            VkPipelineColorBlendAttachmentState cba = {0};
            cba.blendEnable = VK_TRUE;
            cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cba.colorBlendOp = VK_BLEND_OP_ADD;
            cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
            cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
            cba.alphaBlendOp = VK_BLEND_OP_ADD;
            cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            VkPipelineColorBlendStateCreateInfo cb = {
                .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
                .attachmentCount = 1, .pAttachments = &cba,
            };
            VkGraphicsPipelineCreateInfo gpci = {
                .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
                .stageCount = 2, .pStages = stages,
                .pVertexInputState = &vi, .pInputAssemblyState = &ia,
                .pViewportState = &vps, .pRasterizationState = &rs,
                .pMultisampleState = &ms, .pColorBlendState = &cb,
                .layout = s_ovl_layer_pipe_layout, .renderPass = s_ovl_layer_pass,
            };
            pr = vkCreateGraphicsPipelines(s_dev, VK_NULL_HANDLE, 1, &gpci, NULL, &s_ovl_layer_pipe);
        }
        if (frag) vkDestroyShaderModule(s_dev, frag, NULL);
        if (vert) vkDestroyShaderModule(s_dev, vert, NULL);
        if (pr != VK_SUCCESS) goto fail;
    }

    s_ovl_layer_w = w;
    s_ovl_layer_h = h;
    s_ovl_layer_fmt = s_swap_fmt;
    return 1;
fail:
    fprintf(stderr, "sdl3vk: pause overlay layers (%ux%u) could not be created\n", w, h);
    sdl3vk_overlay_release();
    return 0;
}

static void overlay_copy_rows(void *dst, const void *src, int pitch, uint32_t w, uint32_t h) {
    const size_t row = (size_t)w * 4u;
    if ((size_t)pitch == row)
        memcpy(dst, src, row * h);
    else
        for (uint32_t y = 0; y < h; y++)
            memcpy((uint8_t *)dst + y * row, (const uint8_t *)src + (size_t)y * (size_t)pitch, row);
}

static int overlay_upload_layers(const void *base_px, int base_pitch,
                                 const void *menu_px, int menu_pitch) {
    const size_t row = (size_t)s_ovl_layer_w * 4u;
    if (base_px && (base_pitch < 0 || (size_t)base_pitch < row)) return 0;
    if (menu_px && (menu_pitch < 0 || (size_t)menu_pitch < row)) return 0;
    if (base_px)
        overlay_copy_rows(s_ovl_layer_base_buf_map, base_px, base_pitch, s_ovl_layer_w, s_ovl_layer_h);
    if (menu_px)
        overlay_copy_rows(s_ovl_layer_menu_buf_map, menu_px, menu_pitch, s_ovl_layer_w, s_ovl_layer_h);

    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!overlay_upload_begin(&bi)) return 0;
    VkBufferImageCopy bic = {0};
    bic.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    bic.imageSubresource.layerCount = 1;
    bic.imageExtent.width = s_ovl_layer_w;
    bic.imageExtent.height = s_ovl_layer_h;
    bic.imageExtent.depth = 1;
    if (base_px) {
        barrier(s_cmd, s_ovl_layer_base_img, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyBufferToImage(s_cmd, s_ovl_layer_base_buf, s_ovl_layer_base_img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        barrier(s_cmd, s_ovl_layer_base_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT);
    }
    if (menu_px) {
        barrier(s_cmd, s_ovl_layer_menu_img, VK_IMAGE_LAYOUT_UNDEFINED,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        vkCmdCopyBufferToImage(s_cmd, s_ovl_layer_menu_buf, s_ovl_layer_menu_img,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
        barrier(s_cmd, s_ovl_layer_menu_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
    }
    if (!overlay_upload_submit()) return 0;
    if (base_px) s_ovl_layer_base_valid = 1;
    if (menu_px) s_ovl_layer_menu_valid = 1;
    s_ovl_layer_composed = 0;
    return 1;
}

static void overlay_record_composite(VkCommandBuffer cmd) {
    barrier(cmd, s_ovl_layer_comp_img, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkImageCopy ic = {0};
    ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ic.srcSubresource.layerCount = 1;
    ic.dstSubresource = ic.srcSubresource;
    ic.extent.width = s_ovl_layer_w;
    ic.extent.height = s_ovl_layer_h;
    ic.extent.depth = 1;
    vkCmdCopyImage(cmd, s_ovl_layer_base_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   s_ovl_layer_comp_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    barrier(cmd, s_ovl_layer_comp_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    VkRenderPassBeginInfo rpbi = { .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO };
    rpbi.renderPass = s_ovl_layer_pass;
    rpbi.framebuffer = s_ovl_layer_comp_fb;
    rpbi.renderArea.extent.width = s_ovl_layer_w;
    rpbi.renderArea.extent.height = s_ovl_layer_h;
    vkCmdBeginRenderPass(cmd, &rpbi, VK_SUBPASS_CONTENTS_INLINE);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ovl_layer_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, s_ovl_layer_pipe_layout,
                            0, 1, &s_ovl_layer_desc, 0, NULL);
    const float size[2] = { (float)s_ovl_layer_w, (float)s_ovl_layer_h };
    vkCmdPushConstants(cmd, s_ovl_layer_pipe_layout, VK_SHADER_STAGE_VERTEX_BIT,
                       0, (uint32_t)sizeof(size), size);
    const VkDeviceSize voff = 0;
    vkCmdBindVertexBuffers(cmd, 0, 1, &s_ovl_layer_vbuf, &voff);
    vkCmdDraw(cmd, 4, 1, 0, 0);
    vkCmdEndRenderPass(cmd);
}

int sdl3vk_present_overlay_layers(const void *base_px, int base_pitch,
                                  const void *menu_px, int menu_pitch,
                                  int iw, int ih) {
    if (s_renderer_terminal || !s_dev) return -1;
    if (s_quit_requested) return 0;
    if (s_app_background || s_surface_lost || !s_swap) return surface_ready() > 0 ? 2 : -1;
    int order = 0;
    const uint32_t w = s_swap_ext.width, h = s_swap_ext.height;
    if (!overlay_format_order(s_swap_fmt, &order)) return -1;
    int ready = overlay_ready(base_px || menu_px);
    if (ready != 1) return ready;
    if (base_px || menu_px) {
        if (iw <= 0 || ih <= 0) return -1;
        if ((uint32_t)iw > w || (uint32_t)ih > h) return 2;
        if (!overlay_layers_ensure((uint32_t)iw, (uint32_t)ih)) {
            s_ovl_layer_valid = 0;
            return -1;
        }
        if ((!base_px && !s_ovl_layer_base_valid) || (!menu_px && !s_ovl_layer_menu_valid))
            return 2;
        if (!overlay_upload_layers(base_px, base_pitch, menu_px, menu_pitch)) {
            s_ovl_layer_valid = 0;
            return -1;
        }
        s_ovl_layer_for_w = w;
        s_ovl_layer_for_h = h;
    }
    if (!s_ovl_layer_base_valid || !s_ovl_layer_menu_valid ||
        s_ovl_layer_for_w != w || s_ovl_layer_for_h != h || s_ovl_layer_fmt != s_swap_fmt ||
        (!base_px && !menu_px && (!s_ovl_layer_valid || !s_ovl_layer_composed)))
        return 2;

    PresentFrame *f = &s_frame[s_frame_cursor];
    uint32_t idx = 0;
    ready = overlay_acquire(f, &idx);
    if (ready != 1) return ready;
    const char *fail_why = NULL;

    VkCommandBuffer cmd = f->cmd;
    VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (!fail_why && vkResetCommandBuffer(cmd, 0) != VK_SUCCESS) fail_why = "vkResetCommandBuffer failed";
    if (!fail_why && vkBeginCommandBuffer(cmd, &bi) != VK_SUCCESS) fail_why = "vkBeginCommandBuffer failed";
    if (fail_why) {
        if (!sdl3vk_device_lost())
            fprintf(stderr, "sdl3vk: pause overlay: %s; the renderer is terminal\n", fail_why);
        s_renderer_terminal = 1;
        return -1;
    }
    if (!s_ovl_layer_composed) overlay_record_composite(cmd);
    present_canvas_begin(cmd, idx);
    const VkImage canvas = present_canvas(idx);
    if (s_ovl_layer_w == w && s_ovl_layer_h == h) {
        VkImageCopy ic = {0};
        ic.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        ic.srcSubresource.layerCount = 1;
        ic.dstSubresource = ic.srcSubresource;
        ic.extent.width = w; ic.extent.height = h; ic.extent.depth = 1;
        vkCmdCopyImage(cmd, s_ovl_layer_comp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ic);
    } else {
        VkImageBlit ib;
        const VkFilter filter = overlay_scale_blit_for(s_ovl_layer_w, s_ovl_layer_h, &ib);
        vkCmdBlitImage(cmd, s_ovl_layer_comp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                       canvas, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &ib, filter);
    }
    present_canvas_finish(cmd, idx);
    if (vkEndCommandBuffer(cmd) != VK_SUCCESS) fail_why = "vkEndCommandBuffer failed";

    VkPipelineStageFlags wait_st = VK_PIPELINE_STAGE_TRANSFER_BIT;
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = 1;
    si.pWaitSemaphores = &f->sem_acq;
    si.pWaitDstStageMask = &wait_st;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    si.signalSemaphoreCount = 1;
    si.pSignalSemaphores = &s_swap_sem_done[idx];
    if (!fail_why && vkResetFences(s_dev, 1, &f->fence) != VK_SUCCESS) fail_why = "vkResetFences failed";
    if (!fail_why && vk_failed(PSTEP_VK(PSTEP_SUBMIT, vkQueueSubmit(s_queue, 1, &si, f->fence)),
                               "the pause menu's vkQueueSubmit"))
        fail_why = "vkQueueSubmit failed";
    if (fail_why) {
        if (!sdl3vk_device_lost())
            fprintf(stderr, "sdl3vk: pause overlay: %s; the renderer is terminal\n", fail_why);
        s_renderer_terminal = 1;
        return -1;
    }
    present_frame_submitted(f);
    sdl3vk_note_gpu_work("a pause menu frame", 1u);
    f->source = VK_NULL_HANDLE;
    s_ovl_layer_valid = 1;
    s_ovl_layer_composed = 1;

    VkPresentInfoKHR pi = { .sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &s_swap_sem_done[idx];
    pi.swapchainCount = 1;
    pi.pSwapchains = &s_swap;
    pi.pImageIndices = &idx;
    int did_present = 0;
    const char *why = NULL;
    const PresentDisposition disp =
        classify_present(PSTEP_VK(PSTEP_PRESENT, vkQueuePresentKHR(s_queue, &pi)), &did_present, &why);
    if (did_present) s_surface_proven = 1;
    switch (disp) {
    case PRESENT_OK:
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        return 1;
    case PRESENT_ENQUEUED_REBUILD:
    case PRESENT_OUT_OF_DATE:
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        if (disp == PRESENT_ENQUEUED_REBUILD && !swap_suboptimal_needs_rebuild()) return 1;
        return overlay_rebuild_swapchain(1);
    case PRESENT_NOT_ENQUEUED:
        if (!recover_unenqueued_present(f, idx) ||
            (!create_swapchain() && !s_surface_lost && !s_swap_no_pixels))
            s_renderer_terminal = 1;
        fprintf(stderr, "sdl3vk: pause overlay present failed: %s\n", why ? why : "not enqueued");
        return -1;
    case PRESENT_SURFACE_LOST:
        s_frame_cursor = (s_frame_cursor + 1) % PRESENT_FRAMES;
        s_surface_lost = 1;
        return surface_ready() > 0 ? 2 : -1;
    case PRESENT_TERMINAL:
        sdl3vk_device_lost_at("the pause menu's vkQueuePresentKHR");
        return -1;
    case PRESENT_UNCLASSIFIED:
    default:
        s_renderer_terminal = 1;
        fprintf(stderr, "sdl3vk: pause overlay present failed: %s\n", why ? why : "terminal");
        return -1;
    }
}

/* Releases what vulkan_start and the presenter made on it, in reverse creation order (each child
 * before its parent), and clears every handle; it acts only on what exists. The window, SDL and the
 * input stay. After a lost device nothing is waited for. */
static void vulkan_stop(void) {
    sdl3vk_overlay_release();
    if (s_dev && !sdl3vk_device_lost()) {
        (void)wait_all_present_frames();
        /* Presentation-engine ownership is not covered by a submit fence.  A queue-idle
         * at final teardown is therefore still required before destroying the swapchain;
         * unlike vkDeviceWaitIdle this does not stall unrelated device queues. A failed wait
         * is reported; teardown goes on, as nothing else can be done. A device already lost is
         * not waited for: nothing on it is in use any more (sdl3vk_device_lost_at). */
        VkResult idle = vkQueueWaitIdle(s_queue);
        if (idle != VK_SUCCESS)
            fprintf(stderr, "sdl3vk: shutdown vkQueueWaitIdle failed: %d\n", (int)idle);
    }
    shown_stop();   /* its thread waits on the swapchain, of a lost device too */
    destroy_swapchain();
    destroy_present_semaphores();
    s_swap_n = 0;
    memset(s_swap_img_fence, 0, sizeof(s_swap_img_fence));
    if (s_hud_ren)  { SDL_DestroyRenderer(s_hud_ren); s_hud_ren = NULL; }
    if (s_hud_surf) { SDL_DestroySurface(s_hud_surf); s_hud_surf = NULL; }
    s_hud_fmt = VK_FORMAT_UNDEFINED;
    /* Every frame was waited above, so an in-flight probe is published, not lost; one this
     * renderer can no longer finish is dropped without a result. */
    if (s_dev && !sdl3vk_device_lost()) (void)cap_probe_resolve(0);
    s_probe_frame = NULL;
    sr_capture_probe_drop("renderer shut down");
    sr_capture_set_probe_resolver(NULL);
    cap_free_buffer(&s_cap);
    cap_free_buffer(&s_probe);
    prescale_free();
    hdr_destroy(s_hdr);
    s_hdr = NULL;
    /* A recorded picture no VBLANK has written yet goes to the recorder before its buffer goes. */
    if (s_rec_pending) {
        if (s_dev && !sdl3vk_device_lost()) sr_videorec_resolve_pending();
        else sr_videorec_frame_pending(NULL);
        s_rec_pending = NULL;
    }
    for (int i = 0; i < PRESENT_FRAMES; i++) cap_free_buffer(&s_rec_buf[i]);
    rec_image_free(&s_rec_target);
    rec_image_free(&s_rec_pre);
    for (int i = PRESENT_FRAMES - 1; i >= 0; i--) {
        PresentFrame *f = &s_frame[i];
        if (f->fbimg)       vkDestroyImage(s_dev, f->fbimg, NULL);
        if (f->fbimg_mem)   vkFreeMemory(s_dev, f->fbimg_mem, NULL);
        if (f->hud_staging_map) vkUnmapMemory(s_dev, f->hud_staging_mem);
        if (f->hud_staging)     vkDestroyBuffer(s_dev, f->hud_staging, NULL);
        if (f->hud_staging_mem) vkFreeMemory(s_dev, f->hud_staging_mem, NULL);
        if (f->staging_map) vkUnmapMemory(s_dev, f->staging_mem);
        if (f->staging)     vkDestroyBuffer(s_dev, f->staging, NULL);
        if (f->staging_mem) vkFreeMemory(s_dev, f->staging_mem, NULL);
        if (f->sem_acq)     vkDestroySemaphore(s_dev, f->sem_acq, NULL);
        if (f->fence)       vkDestroyFence(s_dev, f->fence, NULL);
        memset(f, 0, sizeof(*f));   /* its command buffer is freed with the pool */
    }
    s_frame_cursor = 0;
    s_present_completed = s_present_submitted;   /* no submission is left to wait for */
    if (s_pts_pool)    vkDestroyQueryPool(s_dev, s_pts_pool, NULL);
    s_pts_pool = VK_NULL_HANDLE;
    if (s_fence)       vkDestroyFence(s_dev, s_fence, NULL);
    if (s_pool)        vkDestroyCommandPool(s_dev, s_pool, NULL);
    if (s_dev)         vkDestroyDevice(s_dev, NULL);
    s_fence = VK_NULL_HANDLE;
    s_cmd = VK_NULL_HANDLE;
    s_pool = VK_NULL_HANDLE;
    s_queue = VK_NULL_HANDLE;
    s_dev = VK_NULL_HANDLE;
    s_pdev = VK_NULL_HANDLE;
    s_cpu_device = false;
    /* HDR and low latency are asked for again with the next device (hdr_init, latency_init); the frame
     * numbers start over with s_present_id (shown_stop). The window and its display stay. */
    s_hdr_nits = s_hdr_on = s_hdr_red_high = s_hdr_failed = 0;
    s_hdr_color_spaces = s_hdr_metadata = 0;
    s_set_hdr_metadata = NULL;
    s_hdr_why = NULL;
    s_low_latency = SDL3VK_LOW_LATENCY_OFF;
    s_latency_path = SDL3VK_LATENCY_NONE;
    s_latency_id = s_latency_shown = 0;
    memset(&s_feature_support, 0, sizeof(s_feature_support));
    s_requested_af = 0;
    s_interlock_asked = false;
    destroy_window_surface();
    if (s_validation_msgr && s_validation_destroy) {
        s_validation_destroy(s_inst, s_validation_msgr, NULL);
        s_validation_msgr = VK_NULL_HANDLE;
    }
    s_validation_destroy = NULL;
    if (s_inst) {
        vkDestroyInstance(s_inst, NULL);
        s_inst = VK_NULL_HANDLE;
    }
    android_requests_reset();   /* the frame rate was asked of the surface that is gone */
}

/* ---- the graphics again after a lost device (#5857) ----------------------------------------
 * A driver that restarts (an update, a crash, a graphics card taken away) loses the device and all
 * that was made on it. sdl3vk_device_restart lets the users of the device give their objects back,
 * releases the presenter's, and makes them all again: one try at once, then at most one a second,
 * RESTART_TRIES in all. The count starts over only after the graphics worked for RESTART_PROVEN_NS,
 * so a driver that loses the device again at once (a draw of ours it cannot do) ends the tries. */
#define RESTART_TRIES SDL3VK_RESTART_TRIES
#define RESTART_CARD_WAITS 5u      /* tries that only take a card as good as the one before */
#define RESTART_INTERVAL_NS UINT64_C(1000000000)
#define RESTART_PROVEN_NS UINT64_C(30000000000)
static unsigned s_restart_tries = 0;        /* since the graphics last proved themselves */
static unsigned s_restart_devices = 0;      /* of those, the ones in which vulkan_start succeeded */
unsigned sdl3vk_restart_tries(void) { return s_restart_tries; }
unsigned sdl3vk_restart_devices(void) { return s_restart_devices; }
static uint64_t s_restart_try_ns = 0;       /* when the last try began, 0 before the first */
static uint64_t s_restart_done_ns = 0;      /* when the last one succeeded */
/* The lifecycle selftest's clock scale: the interval between two tries, and how many of the coming
 * tries fail as a driver that is not back yet fails them. */
static uint64_t s_restart_interval_ns = RESTART_INTERVAL_NS;
static unsigned s_restart_fail_tries = 0;
#ifdef SR_GPU_COHERENCE_SELFTEST
void sdl3vk_selftest_restart_fails(unsigned tries) { s_restart_fail_tries = tries; s_restart_interval_ns = 0; }
#endif

/* Until the next try may begin: the window's events are taken, and the time stands still for a
 * window in the background or without a surface, where no try could succeed. 0: the window was
 * closed. */
static int restart_wait(const Sdl3VkDeviceUsers *users) {
    for (;;) {
        int quit = 0;
        poll_input(&quit);
        if (quit) return 0;
        /* The guest is standing still while the driver returns. Keep an online room alive just
         * as the pause loop does, including when a pause menu was open at the loss. */
        if (users->keep_alive) users->keep_alive();
        const uint64_t now = SDL_GetTicksNS();
        const uint64_t due = s_restart_try_ns ? s_restart_try_ns + s_restart_interval_ns : 0u;
        const int away = window_surface_absent();
        if (!away && now >= due) return 1;
        uint64_t left_ms = now < due ? (due - now + 999999u) / 1000000u : 100u;
        sdl3vk_wait_events(left_ms > 100u ? 100u : (uint32_t)left_ms);
    }
}

typedef struct { const Sdl3VkDeviceUsers *users; int result; } RestartCall;

static void restart_on_this_stack(void *arg) {
    RestartCall *call = (RestartCall *)arg;
    const uint64_t began = SDL_GetTicksNS();
    /* Presses made while the picture stands still are answers to nothing the player saw: they reach
     * neither the game nor a dialog. */
    const uint32_t pulse = s_button_pulse, pad_pulse = s_pad_pulse;
    const int keys = s_key_count;
    if (s_restart_done_ns && began - s_restart_done_ns >= RESTART_PROVEN_NS)
        s_restart_tries = s_restart_devices = 0;
    call->result = -1;
    for (;;) {
        call->users->release();
        vulkan_stop();
        if (s_restart_tries >= RESTART_TRIES) {
            s_device_lost = 0;   /* terminal for good */
            fprintf(stderr, "sdl3vk: the graphics could not be restarted in %u tries; the renderer "
                            "stays terminal (%s)\n", RESTART_TRIES, s_loss_text);
            break;
        }
        if (!restart_wait(call->users)) { call->result = 0; break; }
        s_restart_tries++;
        s_restart_try_ns = SDL_GetTicksNS();
        fprintf(stderr, "sdl3vk: restarting the graphics (try %u of %u)\n", s_restart_tries,
                RESTART_TRIES);
        s_renderer_terminal = 0;
        s_terminal_reported = 0;
        s_device_lost = 0;
        s_surface_lost = 0;
        s_surface_proven = 1;
        s_swapchain_resize_pending = 0;
        s_last_work = NULL;
        s_restarting = 1;
        s_restart_card_waits = s_restart_tries <= RESTART_CARD_WAITS;
        if (s_restart_fail_tries) { s_restart_fail_tries--; s_init_steps = 0; s_init_fault_step = 1; }
        const int started = vulkan_start();
        s_restarting = s_restart_card_waits = 0;
        if (started) s_restart_devices++;
        if (started && call->users->make() && !s_renderer_terminal) {
            s_restart_done_ns = SDL_GetTicksNS();
            fprintf(stderr, "sdl3vk: the graphics were restarted in %llu ms (try %u of %u)\n",
                    (unsigned long long)((s_restart_done_ns - began) / 1000000u), s_restart_tries,
                    RESTART_TRIES);
            call->result = 1;
            break;
        }
        s_renderer_terminal = 1;
        s_device_lost = 1;
        fprintf(stderr, "sdl3vk: try %u of %u did not bring the graphics back\n", s_restart_tries,
                RESTART_TRIES);
    }
    s_button_pulse = pulse;
    s_pad_pulse = pad_pulse;
    if (s_key_count > keys) s_key_count = keys;
    fflush(stderr);
}

/* Taking the window's events reaches Java on Android, and this can run on a guest coroutine, so all
 * of it runs on the thread stack, as the shutdown does (sr_coro_call_on_thread_stack). */
int sdl3vk_device_restart(const Sdl3VkDeviceUsers *users) {
    RestartCall call = { users, -1 };
    if (!users || !s_win || !sdl3vk_device_lost()) return -1;
    sr_coro_call_on_thread_stack(restart_on_this_stack, &call);
    return call.result;
}

/* The self-tests (capture, input profile, pause input, lifecycle) live in sdl3vk_selftest.inc; they
 * use this file's state directly, so they are included here rather than compiled separately. */
#include "sdl3vk_selftest.inc"

static void shutdown_on_this_stack(void *unused);

/* Releases everything sdl3vk_init and the presenter created, in reverse creation order (each
 * child before its parent), and clears every handle and the renderer state. It is also
 * sdl3vk_init's unwind, so it acts only on what exists; a second call does nothing (#1377). Its
 * SDL_Init is undone with SDL_QuitSubSystem, not SDL_Quit, so the audio backend's subsystem
 * (audio_sdl3.c) stays up until that backend's own cleanup. Closing the window, the gamepad and
 * the video subsystem reaches Java on Android, and a guest coroutine can end the run (a route
 * stop, the pause menu's quit), so the teardown runs on the thread stack, as event pumping does
 * (poll_input). */
void sdl3vk_shutdown(void) {
    sr_coro_call_on_thread_stack(shutdown_on_this_stack, NULL);
}

static void shutdown_on_this_stack(void *unused) {
    (void)unused;
    play_time_sync(true, SDL_GetTicks());
    memset(&s_play_time, 0, sizeof(s_play_time));
    s_play_checked = false;
    s_play_path[0] = 0;
#ifdef SDL_PLATFORM_ANDROID
    int playing = 0;
    if (s_win) android_play_state(&playing);
#endif
    if (s_present_busy_image || s_present_busy_slot) {
        fprintf(stderr, "sdl3vk: %llu game frame(s) not shown rather than waited for: %llu with "
                        "every swapchain image still held by the presentation engine, %llu with "
                        "the frame slot's earlier submission still pending\n",
                (unsigned long long)(s_present_busy_image + s_present_busy_slot),
                (unsigned long long)s_present_busy_image, (unsigned long long)s_present_busy_slot);
        s_present_busy_image = 0;
        s_present_busy_slot = 0;
    }
    if (s_latency_samples)
        fprintf(stderr, "sdl3vk: low latency: %.2f frame(s) queued on average over %llu present(s), "
                        "%llu skipped\n",
                (double)s_latency_waiting / (double)s_latency_samples,
                (unsigned long long)s_latency_samples, (unsigned long long)s_latency_skipped);
    s_latency_samples = s_latency_waiting = s_latency_skipped = 0;
    s_latency_hud_samples = s_latency_hud_waiting = 0;
    s_latency_hud = 0.0;
    if (s_present_busy_surface) {
        fprintf(stderr, "sdl3vk: %llu game frame(s) not shown while the window had no surface (the "
                        "app in the background, or no window surface) or no pixels (minimized)\n",
                (unsigned long long)s_present_busy_surface);
        s_present_busy_surface = 0;
    }
    vulkan_stop();
    s_rec_w = s_rec_h = 0;
    s_pts_timed = s_pts_ns = 0;
    s_hdr_window_display = 0;
    s_window_missed = 0;
    pad_close_all();
    touch_pad_follow_pad();
    pump_remove_hold_observers();
    if (s_win)         { SDL_DestroyWindow(s_win); s_win = NULL; }
    s_mouse_captured = false;                      /* the window took its grab with it */
    s_window_unfocused = false;                    /* the next window tells its own focus */
    s_mouse_held = 0;                              /* and no click outlives it */
    memset(s_text_keys, 0, sizeof s_text_keys);
    if (s_sdl_subsystems) {
        SDL_QuitSubSystem(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
        s_sdl_subsystems = 0;
    }
    s_renderer_terminal = 0;
    s_swap_no_pixels = 0;
    s_terminal_reported = 0;
    s_terminal_lines = 0;
    s_device_lost = 0;
    s_loss_made_up = 0;
    s_device_losses = 0;
    s_loss_text[0] = '\0';
    s_last_work = NULL;
    s_last_work_n = 0;
    s_restart_tries = s_restart_devices = 0;
    s_restart_try_ns = s_restart_done_ns = 0;
    s_swap_extent_zero_fault = 0;
    s_swap_want_wider_fault = 0;
    s_swap_old_size_looks = 0;
    s_surface_lost = 0;
    s_swapchain_resize_pending = 0;
    s_resize_looking = 0;
    s_app_background = 0;
    s_app_away_since_ns = 0;
    app_edges_reset();
    free(s_away_periods);
    s_away_periods = NULL;
    s_away_period_n = s_away_period_cap = s_away_period_next = 0;
    s_play_paused = 0;
    s_display_kept_awake = -1;
    s_surface_proven = 1;
#ifdef SR_VIDEOREC_SELFTEST
    s_window_minimized_fault = 0;
#endif
    s_surface_withheld = 0;
    s_withheld_from = 0;
    s_present_unseen = 0;
    s_swap_surface_lost_fault = SWAP_LOST_NONE;
    s_surface_gen = 0;
    s_no_window_surface_fault = 0;
    s_surface_create_fault = 0;
    s_surface_support_fault = 0;
    s_denorm_preserve_f32 = 0;
    s_portability_subset = 0;
    s_cache_control = 0;
    s_quit_requested = 0;
    s_pstep_fault = PSTEP_NONE;
    sdl3vk_reset_input_profile();
}
