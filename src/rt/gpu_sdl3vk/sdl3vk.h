// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.
//
/*
 * C ABI consumed by gui.c when built with -DSR_SDL3VK. Phase 0 presents the software-GE
 * framebuffer through a Vulkan swapchain (SDL3 owns the window and all input devices);
 * later phases move GE rasterization itself onto the GPU behind this same boundary.
 *
 * This is the project's own Vulkan backend, written from scratch; it does not reuse
 * PPSSPP's GPU. (An earlier PPSSPP-GPU bridge under src/rt/gpu_vk was a frozen experiment
 * and has been removed.)
 */
#ifndef SR_SDL3VK_H
#define SR_SDL3VK_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "nk_input_profile.h"
#include "../recomp.h"   /* SrAwayPeriod */

#ifdef __cplusplus
extern "C" {
#endif

/* Create the SDL3 window and the Vulkan device/swapchain. Returns 1 on success, 0 on any
 * failure (caller falls back to the GDI path). */
int  sdl3vk_init(const char *title);

/* Whether the running Vulkan presenter selected a CPU device. */
bool sdl3vk_uses_cpu(void);

/* Missing capabilities for this run, one bit per NkRenderFeature (nk_shared_helpers.h).
 * Only a live device and requested GPU GE path report them; GPU T&L capabilities are
 * included only when requested. Anisotropy and destination reads follow their init choices. */
uint32_t sdl3vk_missing_features(bool gpu_ge_asked, bool gpu_tnl_asked);

/* Queried support and the pure request policy used by that getter. Like the present-mode
 * picker, this stays Vulkan-free so synthetic device cases need no window or driver. */
typedef struct Sdl3VkFeatureSupport {
    bool extensions_known;
    bool float_controls, denorm_preserve_f32;
    bool interlock, pixel_interlock, fragment_stores_atomics, rgba8_storage;
    bool sampler_anisotropy;
    float max_sampler_anisotropy;
} Sdl3VkFeatureSupport;
uint32_t sdl3vk_missing_features_for(const Sdl3VkFeatureSupport *support, bool gpu_ge_asked,
                                     bool gpu_tnl_asked, int requested_af, bool interlock_asked);

/* Raise the initialized SDL window. On Windows, also request OS foreground activation. */
bool sdl3vk_raise_window(void);

/* Swapchain present-mode choice for the SR_VSYNC setting (pure, no window needed).
 * `available` lists VkPresentModeKHR values as plain ints so this header stays
 * Vulkan-free: 0 = IMMEDIATE, 1 = MAILBOX, 2 = FIFO. vsync != 0 locks presentation
 * to the display refresh (FIFO); vsync == 0 is uncapped, preferring MAILBOX, then
 * IMMEDIATE, then FIFO as the guaranteed fallback. available may be NULL when
 * count == 0. */
int sdl3vk_pick_present_mode(int vsync, const int *available, int count);

/* Low latency (SR_LOW_LATENCY, #2299). The scheduler paces the guest, so a present never waits for
 * the display; but a FIFO (VSync) display that once fell behind keeps showing every frame a period
 * or more late, for as long as the two run at the same rate. With VK_KHR_present_wait the presenter
 * knows which presents have reached the screen, and skips one when a frame stays queued. */
enum { SDL3VK_LOW_LATENCY_OFF = 0,
       SDL3VK_LOW_LATENCY_ON,
       SDL3VK_LOW_LATENCY_MEASURE };   /* count the queue and skip nothing: the "before" figure */
/* "off" (or NULL, or empty), "on", "measure"; -1 for anything else. */
int sdl3vk_parse_low_latency(const char *value);

/* How this run's presents are watched. */
typedef enum Sdl3VkLatencyPath {
    SDL3VK_LATENCY_NONE = 0,       /* not asked for */
    SDL3VK_LATENCY_UNAVAILABLE,    /* asked for; the device or its driver cannot */
    SDL3VK_LATENCY_PRESENT_WAIT    /* VK_KHR_present_id and VK_KHR_present_wait */
} Sdl3VkLatencyPath;
/* The path for a device that lists `count` extension names (pure, Vulkan-free): PRESENT_WAIT needs
 * both extensions and both of their features. */
Sdl3VkLatencyPath sdl3vk_pick_latency_path(bool asked, const char *const *extensions, int count,
                                           bool present_id, bool present_wait);
Sdl3VkLatencyPath sdl3vk_latency_path(void);

/* Decides which presents to skip (pure). `waiting` is how many earlier presents have not reached
 * the screen. A count that never falls below n for a whole window of presents is n frames of
 * standing delay, unless it is how long the compositor takes, or where in its period the display is
 * asked, which drifts when the two rates differ a little. A skip tells them apart: only a queue is
 * shorter right after it. A count a skip did not lower at once becomes `floor` and is left alone for
 * as long as the swapchain lives. */
#define SDL3VK_QUEUE_WINDOW 60u   /* presents judged together, about a second */
#define SDL3VK_QUEUE_SETTLE 8u    /* presents ignored after a skip, whose own gap lowers the count */
#define SDL3VK_QUEUE_CHECK 16u    /* presents after those that say whether the skip lowered it */
typedef struct Sdl3VkQueueDrain {
    unsigned settle, seen;   /* presents still ignored; presents judged in this window */
    unsigned low, before;    /* the lowest count in this window, and in the one before it */
    unsigned stood;          /* windows in a row the count has stood above the floor without rising */
    unsigned last, again;    /* the count the last skip lowered; 1: it had been lowered from there before */
    unsigned floor, tried;   /* the display path's own count; the count the last skip was made at */
    unsigned sum, tried_sum; /* the counts of this window added up, and of the one that decided the skip */
    unsigned due;            /* a skip is decided and waits for a present at that count */
} Sdl3VkQueueDrain;
/* 1 when this present is to be skipped. Start with a zeroed state for each swapchain. */
int sdl3vk_queue_drain_step(Sdl3VkQueueDrain *drain, unsigned waiting);
/* Presents skipped by Low latency since sdl3vk_init. */
uint64_t sdl3vk_latency_skipped(void);

/* HDR10 output (SR_HDR, #2298): the finished SDR window, encoded for an HDR10 swapchain with white at
 * a fixed luminance (hdr_pass.h). "off" (or NULL, or empty) is 0, a whole number of cd/m2 from
 * SDL3VK_HDR_NITS_MIN to _MAX is itself, anything else -1. */
#define SDL3VK_HDR_NITS_MIN 80
#define SDL3VK_HDR_NITS_MAX 500
int sdl3vk_parse_hdr(const char *value);
/* The HDR10 pair among a surface's (format, colour space) pairs (pure, Vulkan values as plain ints
 * like the picker below): A2B10G10R10, else A2R10G10B10, in HDR10_ST2084 with TRANSFER_DST, or -1. */
int sdl3vk_pick_hdr10_pair(int count, const int *formats, const int *color_spaces,
                           const unsigned *features);
typedef enum Sdl3VkHdrState {
    SDL3VK_HDR_NONE = 0,       /* not asked for */
    SDL3VK_HDR_UNAVAILABLE,    /* asked for; the window shows SDR */
    SDL3VK_HDR_ON
} Sdl3VkHdrState;
Sdl3VkHdrState sdl3vk_hdr_state(void);

/* Swapchain pre-transform and extent for a surface (pure, Vulkan-free like the picker above).
 * `supported` and `current` are VkSurfaceTransformFlagsKHR bit masks as plain ints (1 =
 * identity, 2 = rotate 90, 8 = rotate 270, and the mirrored rotations 0x20 and 0x80), and
 * cur_w x cur_h is the surface's current extent. The presenter draws its picture upright
 * and letterboxed in the swapchain image and does not pre-rotate it, so it asks for the
 * identity transform whenever the surface offers it: the compositor then rotates the image
 * to the display, as Android needs once a phone is turned to landscape. The extent is the
 * window's own orientation, win_w x win_h being the window's size in pixels (0 when unknown):
 * some Android drivers report a rotated surface's current extent in the display's native
 * orientation (a portrait extent for a landscape window) and others in the window's, so a 90
 * or 270 degree transform swaps the extent only when its orientation differs from the
 * window's (or, with no window size, always). When the surface does not offer the identity
 * transform the current transform and extent are kept. Returns the transform to create the
 * swapchain with. */
int sdl3vk_pick_swap_transform(int supported, int current, unsigned cur_w, unsigned cur_h,
                               unsigned win_w, unsigned win_h, unsigned *out_w, unsigned *out_h);

/* The swapchain's transform and extent as create_swapchain makes them (pure): the transform and
 * extent of sdl3vk_pick_swap_transform, with a surface that lets the swapchain choose
 * (cur_w == 0xFFFFFFFF) taking the window's pixel size, and the extent clamped to the surface's
 * minimum and maximum image extent. A later comparison against the swapchain's own (clamped)
 * extent must use this same result, so a surface whose largest image is smaller than its current
 * extent does not look changed. Returns the transform. */
int sdl3vk_swap_extent(int supported, int current, unsigned cur_w, unsigned cur_h,
                       unsigned win_w, unsigned win_h, unsigned min_w, unsigned min_h,
                       unsigned max_w, unsigned max_h, unsigned *out_w, unsigned *out_h);

/* Whether a VK_SUBOPTIMAL_KHR present asks for a new swapchain (pure). Android reports a swapchain
 * whose transform differs from the display's as suboptimal on every frame; when the compositor
 * rotates it by design (rotated_by_compositor), only a change of the extent it would be made
 * with (want, from sdl3vk_swap_extent) against the one it has (have) needs a rebuild. Everywhere
 * else a suboptimal result rebuilds. */
int sdl3vk_suboptimal_needs_rebuild(int rotated_by_compositor, unsigned want_w, unsigned want_h,
                                    unsigned have_w, unsigned have_h);

/* Whether a window size change SDL reported (pending) is rebuilt now (pure): there is a swapchain
 * to replace, the app is in the foreground and the surface is not lost. */
int sdl3vk_resize_rebuild_due(int pending, int have_swapchain, int in_background,
                              int surface_lost);

/* Whether a surface has the window's size (pure; the arguments of sdl3vk_swap_extent): the extent
 * the swapchain would be made with is the window's size in pixels, clamped to the same limits. A
 * swapchain that must be made with the surface's own 90 or 270 degree turn may have the window's
 * width and height swapped. */
int sdl3vk_surface_has_window_size(int supported, int current, unsigned cur_w, unsigned cur_h,
                                   unsigned win_w, unsigned win_h, unsigned min_w, unsigned min_h,
                                   unsigned max_w, unsigned max_h);

/* What a look at the surface after the rebuild for a window size change asks for (pure), where the
 * surface can take its new size later than the window (Android, #6222): a set of the two bits.
 * `changed` is whether it now asks for another extent than the swapchain has, has_window_size
 * whether that is the window's size, since_event_ns the time since that rebuild. The looks go on
 * until the swapchain is right or SDL3VK_RESIZE_LOOK_NS has passed. The first look after that
 * still counts, so a game that shows few pictures gets one too, and it is the last. */
#define SDL3VK_RESIZE_REBUILD    1
#define SDL3VK_RESIZE_LOOK_AGAIN 2
#define SDL3VK_RESIZE_LOOK_NS    2000000000ull
int sdl3vk_resize_look(int changed, int has_window_size, uint64_t since_event_ns);

/* The stderr line the presenter prints when it creates the first swapchain and when a
 * recreation changes the mode (sdl3vk_present_mode_log_due); pure and Vulkan-free like the
 * picker. It names the present mode in use, why it was chosen (the SR_VSYNC setting and
 * what the surface offers) and the surface's full mode list, so a tearing report can be
 * classified from the log. `chosen` is the mode the swapchain was created with, `recreated`
 * is nonzero when an earlier swapchain was replaced. Writes a NUL-terminated line without a
 * newline and returns its length, truncated to cap - 1. */
int sdl3vk_present_mode_line(int vsync, const int *available, int count, int chosen,
                             int recreated, char *out, size_t cap);

/* Whether the presenter prints the present-mode line for a new swapchain: always for the
 * first, and for a recreation only when the mode or the SR_VSYNC setting differs from the
 * last line printed, so a window resize that keeps the mode prints nothing. `last_mode` and
 * `last_vsync` hold the last printed values (-1 before the first line); when the function
 * returns nonzero it stores `mode` and `vsync` in them. */
int sdl3vk_present_mode_log_due(int *last_mode, int *last_vsync, int mode, int vsync);

/* The swapchain formats the whole presenter can draw into (issue #4545): the frame blit, the
 * HUD's and the pause overlay's 8-bit texel copies and the UI pass. Only these four, with their
 * channel order: VK_FORMAT_B8G8R8A8_UNORM (44) and VK_FORMAT_B8G8R8A8_SRGB (50) are B,G,R,A;
 * VK_FORMAT_R8G8B8A8_UNORM (37) and VK_FORMAT_R8G8B8A8_SRGB (43) are R,G,B,A. Returns 1 for one
 * of them, setting *rgba (1 for R,G,B,A) and *srgb (1 for an _SRGB format, into which the frame
 * blit encodes the already sRGB-encoded frame a second time) when they are not NULL; 0 for any
 * other format, a 10-bit, 16-bit, float, single-channel, integer or unknown one included. */
int sdl3vk_swap_format_order(int format, int *rgba, int *srgb);

/* The VkColorSpaceKHR the presenter writes for (VK_COLOR_SPACE_SRGB_NONLINEAR_KHR): the frame is
 * sRGB-encoded SDR, which no other colour space shows as drawn. */
#define SDL3VK_SWAP_COLOR_SPACE 0
/* The VkFormatFeatureFlags a swapchain format needs with optimal tiling (the tiling of a
 * swapchain image): BLIT_DST (0x800, the frame blit), TRANSFER_DST (0x8000, the clear and the
 * HUD and overlay copies), TRANSFER_SRC (0x4000, the overlay image of the same format) and
 * COLOR_ATTACHMENT (0x80, the UI pass). */
#define SDL3VK_SWAP_FORMAT_FEATURES 0xC880u
/* The VkImageUsageFlags the swapchain is made with, which the surface's supportedUsageFlags
 * must hold (VkSwapchainCreateInfoKHR, VUID-01427): TRANSFER_DST (0x2, the frame blit, the clear
 * and the HUD and pause-overlay copies) and COLOR_ATTACHMENT (0x10, the UI pass). Vulkan
 * guarantees only COLOR_ATTACHMENT; a surface without TRANSFER_DST gets no swapchain (#4545). */
#define SDL3VK_SWAP_IMAGE_USAGE 0x12u

/* Surface-format choice for the swapchain (pure, no device needed), Vulkan-free like the
 * present-mode picker. `query` is the VkResult of vkGetPhysicalDeviceSurfaceFormatsKHR as an
 * int (0 = VK_SUCCESS: the whole list; 5 = VK_INCOMPLETE: the first `count` entries of a longer
 * one, which are valid). Entry i is the pair (formats[i], color_spaces[i]); features[i] is its
 * format's optimalTilingFeatures. An entry is usable when sdl3vk_swap_format_order accepts its
 * format, its colour space is SDL3VK_SWAP_COLOR_SPACE and its features hold every
 * SDL3VK_SWAP_FORMAT_FEATURES bit. Returns the index of the first usable entry with format 44,
 * else 37, else 50, else 43 (sRGB: the frame is encoded twice and looks too light, but the pause
 * menu and the HUD are shown). Only a whole list decides the sRGB fallback or that nothing is
 * usable: from a VK_INCOMPLETE list only a usable 44 or 37 is taken (either is drawn exactly),
 * and otherwise the result is -3, since the unread entries may hold a better pair (#4545).
 * Returns -1 when the query failed, count is not positive or a list is NULL, and -2 when no
 * entry of the whole list is usable. */
int sdl3vk_pick_surface_pair(int query, int count, const int *formats, const int *color_spaces,
                             const unsigned *features);

/* sdl3vk_pick_surface_pair for a list of formats alone (issue #884), every entry in
 * SDL3VK_SWAP_COLOR_SPACE with SDL3VK_SWAP_FORMAT_FEATURES; only the first
 * min(count, SDL3VK_SURFACE_FORMAT_CAP) entries are read. */
#define SDL3VK_SURFACE_FORMAT_CAP 32
int sdl3vk_pick_surface_format(int query, int count, const int *formats);

/* The VkFormat name (without VK_FORMAT_) of a colour format a surface may offer, or NULL for a
 * format without a name here (printed as its number). */
const char *sdl3vk_surface_format_name(int format);
/* The VkColorSpaceKHR name (without VK_COLOR_SPACE_ and the vendor suffix), or NULL. */
const char *sdl3vk_surface_color_space_name(int color_space);

/* The stderr line for the pick of sdl3vk_pick_surface_pair (issue #4545), with the same lists.
 * `chosen` is its result: an index of an sRGB pair (the line says the picture and the in-game UI
 * drawn over it are encoded twice; `recreated` nonzero when an earlier swapchain was replaced),
 * -2 (no usable pair: the line says why no swapchain is made; the caller adds how the renderer
 * goes on) or -3 (a list still incomplete holds no usable UNORM pair: the line says no pick is
 * made from part of the list). Every entry the query
 * returned is listed as FORMAT/COLOURSPACE with what it is: taken, "format not drawable" (not one
 * of the four), "colour space" (not SRGB_NONLINEAR) or "missing features" (with the missing
 * VkFormatFeatureFlags), or nothing for an entry usable but not preferred. `complete` zero says
 * the list is the first `count` entries of a longer one (VK_INCOMPLETE). Writes at most cap - 1
 * characters and a NUL, and returns the length of the whole line, as snprintf does, so a caller
 * can size its buffer; returns 0 and writes an empty line when no line is due (a B8G8R8A8_UNORM
 * or R8G8B8A8_UNORM pick, or -1) or a list is NULL. */
int sdl3vk_surface_format_line(const int *formats, const int *color_spaces,
                               const unsigned *features, int count, int complete, int chosen,
                               int recreated, char *out, size_t cap);

/* 1 when the last sdl3vk_init, or the running presenter, found that the window's surface offers
 * no swapchain the whole presenter can draw the game, the pause menu and the HUD into (no usable
 * pair in its whole format list, or no TRANSFER_DST usage; #4545); 0 otherwise. Kept after the
 * failed init unwinds (sdl3vk_shutdown leaves it), so the caller can name the refusal instead of
 * falling back to a window without the pause menu; cleared when sdl3vk_init starts. */
int sdl3vk_display_unsupported(void);
/* 1 when no swapchain was made because the surface's format list grew on every read and the part
 * read holds no B8G8R8A8_UNORM or R8G8B8A8_UNORM pair (#4545): the display is not known to be
 * unusable, but no pair could be decided. Kept and cleared as sdl3vk_display_unsupported is, so
 * gui_init refuses that window too instead of starting the game without one. */
int sdl3vk_display_unsettled(void);

/* 1 when the last sdl3vk_init failed because the player closed the game while the start waited for
 * Android to give the window its surface back (#5500). Kept and cleared as
 * sdl3vk_display_unsupported is. */
int sdl3vk_start_closed(void);

/* How a game frame is scaled into the window (issue #1129), chosen by SR_PRESENT_SCALING:
 *   sharp    (default) fit the window keeping the 480:272 aspect; at a fractional scale the frame
 *            is first enlarged with nearest filtering to the next integer multiple (the smaller
 *            one when the axes round apart), then that image is filtered linearly to the fitted
 *            size (sharp bilinear);
 *   integer  the largest integer multiple of the source that fits, letterboxed, nearest filtering
 *            (a window smaller than the source falls back to a linear fit);
 *   bilinear fit the window with linear filtering (the behaviour before issue #1129).
 * Every mode uses one nearest blit at an exact integer fit, so a 1x, 2x or 3x window is unchanged. */
enum {
    SDL3VK_SCALING_SHARP = 0,
    SDL3VK_SCALING_INTEGER = 1,
    SDL3VK_SCALING_BILINEAR = 2,
};

/* The mode for an SR_PRESENT_SCALING value: NULL or empty is SDL3VK_SCALING_SHARP, an unknown
 * value -1. */
int sdl3vk_parse_present_scaling(const char *value);

/* How the GE backend reads the destination of a shader-blend or stencil draw (#2109), chosen
 * once before the device is made, because the interlock path enables a device extension and
 * features: the destination snapshot (a copy of the target taken before the batch; every device),
 * or a fragment-shader interlock read-modify-write of the target itself
 * (VK_EXT_fragment_shader_interlock, fragmentShaderPixelInterlock, fragmentStoresAndAtomics).
 * SR_GPU_DST_READ=snapshot|interlock forces one; unset or unknown, the interlock is taken where
 * the device has it. */
enum {
    SDL3VK_DST_READ_SNAPSHOT = 0,
    SDL3VK_DST_READ_INTERLOCK = 1,
};

/* The path an SR_GPU_DST_READ value asks for: NULL or empty is -2 (the default order), an
 * unknown value -1. */
int sdl3vk_parse_dst_read(const char *value);

typedef struct {
    int x, y, w, h;  /* destination rectangle in the swapchain image; w == 0 means draw nothing */
    int prescale;    /* > 1: nearest blit into a (prescale*srcw x prescale*srch) image first */
    int nearest;     /* filter of the blit that writes the destination: 1 nearest, 0 linear */
} Sdl3VkPresentPlan;

/* Destination and filtering for a srcw x srch frame in a dw x dh swapchain image (pure, no
 * device needed). max_dim bounds the prescale image (maxImageDimension2D); a sharp prescale
 * beyond it falls back to one linear blit. */
Sdl3VkPresentPlan sdl3vk_present_plan(int mode, int srcw, int srch, int dw, int dh, int max_dim);
/* Whether the blit destination leaves any swapchain pixels to clear before presenting. */
int sdl3vk_present_needs_clear(const Sdl3VkPresentPlan *plan, int dw, int dh);

/* The strips along each edge of the swapchain image that no picture pixel may cover, in its
 * pixels: on Android, a display cutout the game window lies over (#4038). */
typedef struct {
    int left, top, right, bottom;
} Sdl3VkInsets;

/* sdl3vk_present_plan for a dw x dh image whose inset strips stay clear (pure): the picture is
 * fitted to the area between them and centred in the whole image, moved off the centre only as
 * far as it must to leave the strips clear. Insets of zero give sdl3vk_present_plan's result;
 * negative ones count as zero, and insets that leave no area are ignored. */
Sdl3VkPresentPlan sdl3vk_present_plan_inset(int mode, int srcw, int srch, int dw, int dh,
                                            Sdl3VkInsets inset, int max_dim);
/* The game window's cutout insets in a dw x dh image of it, as the last input poll read them
 * from Android; all zero on other hosts and before the first poll. */
Sdl3VkInsets sdl3vk_present_inset(int dw, int dh);
/* The live and frozen game picture, above the pad in Android portrait (#5862). */
Sdl3VkPresentPlan sdl3vk_window_plan(int srcw, int srch, int dw, int dh);

/* Whether the game window is made fullscreen (#4001), for the SR_FULLSCREEN value (Settings >
 * Fullscreen) and whether the host is Android. On a desktop the setting chooses: set and not 0
 * is fullscreen, anything else a window. On Android the game always takes the whole screen,
 * whatever the setting says: a phone has nothing else to share it with, and SDL's Android layer
 * turns a fullscreen window into immersive mode: the status and navigation bars are hidden (a
 * swipe from an edge shows them for a moment), and the window covers the whole display, the
 * bars' places and any display cutout included. The picture is then fitted to that window by
 * the present scaling, as on a desktop's fullscreen, outside the cutout (#4038). */
int sdl3vk_wants_fullscreen(const char *value, int android);

/* In-game performance HUD control (F3 / SR_HUD=1) */
int  sdl3vk_hud_is_enabled(void);
void sdl3vk_hud_set_enabled(int enabled);

/* Developer mode (#314): SR_DEVELOPER_MODE set and not 0, which the launcher exports from its
 * developer-mode setting; read once when the window opens. It adds the profile HUD to F3 and
 * the developer pages to the pause menu; without it neither exists. */
int  sdl3vk_developer_mode(void);
/* HUD modes. The profile HUD draws the nakagawa-perf-v1 live view (src/rt/perf.h). */
enum {
    SDL3VK_HUD_OFF = 0,
    SDL3VK_HUD_PERF = 1,
    SDL3VK_HUD_PROFILE = 2,   /* developer mode only */
};
int  sdl3vk_hud_mode(void);
/* The mode F3 moves to from `mode` (pure): off, the performance HUD, then the profile HUD
 * in developer mode, then off again. */
int  sdl3vk_hud_next_mode(int mode, int developer);
void sdl3vk_set_audio_active_cb(int (*cb)(void));
/* Every call that pumps the window's events (an input poll, a present's poll, a wait) is
 * bracketed by enter and leave (#4335). held is called at most once per pump, from inside it,
 * when the window system reports that it holds the thread (Windows' move/size loop, seen as
 * SDL's live-resize expose); it must only set state and stop the audio device. Any may be NULL. */
void sdl3vk_set_pump_observer(void (*enter)(void), void (*held)(void), void (*leave)(void));
/* Whether an enhancement build's 60 FPS logic has fallen behind, and its rate in updates
 * per 60 VBLANKs (sr_enhancement_logic_slowed in the runtime). With a query that answers yes the presenter
 * shows a notice whether or not the HUD is on: in the HUD while it shows, else through the UI
 * pass (below), else in a box of its own at the top left. A HUD that is on but does not fit the
 * window counts as not showing. The box needs a window of at least 240x22 pixels. */
void sdl3vk_set_logic_slowed_cb(int (*cb)(unsigned *rate));
/* What F2 does: the runtime's save-state key (sr_savestate_request, replay_checkpoint.h). Called on
 * the window's thread, once per press, not while the on-screen keyboard has the keys. NULL (the
 * default) leaves F2 doing nothing. */
void sdl3vk_set_savestate_key_cb(void (*cb)(void));
/* That notice's words for a rate in updates per 60 VBLANKs ("60 FPS logic: 52/60 - SLOWED"), as the
 * HUD and the UI pass show them; returns `out`. The presenter's own box fits 28 characters. */
const char *sdl3vk_logic_notice_text(char *out, size_t cap, unsigned rate);

/* Ace Mode's in-game UI pass (src/rt/gpu_sdl3vk/ace_ui.h). Called on every present, after the
 * frame blit and the HUD, with the swapchain image in TRANSFER_DST_OPTIMAL; it may record into
 * the command buffer and must leave the image in that layout. The frame the capture reads is
 * never touched. Registered in an Ace run, or for the render notice when one is due (gui.c,
 * #2151), so an authentic present with nothing to say records what it did before; NULL removes
 * it. Handles are Vulkan's, passed as void pointers. It returns 1 when it drew, 0 when it drew
 * nothing. With logic_slowed set it shows the slowed-logic notice in its own layout (under the
 * readout) whenever it draws; when it returns 0 the presenter copies its own notice box after
 * it, so the notice is not lost in any window the box fits, and never shares the corner with
 * the pass's readout. */
typedef struct {
    void *cmd;                    /* VkCommandBuffer */
    uint32_t frame_slot;          /* its fence already waited */
    uint32_t frames_in_flight;
    int format;                   /* VkFormat */
    uint32_t width, height;
    void *const *images;          /* VkImage[image_count] */
    uint32_t image_count;
    uint32_t image_index;
    uint64_t swapchain_gen;
    int logic_slowed;             /* the HUD is off and the logic has fallen behind: show it */
    unsigned logic_rate;          /* its rate in updates per 60 VBLANKs */
    struct OskHitMap *keyboard_hits; /* optional output in swapchain pixels */
    struct DialogHitMap *dialog_hits; /* the same for an open dialog (dialog_ui.h) */
} Sdl3VkUiPass;
void sdl3vk_set_ui_pass(int (*pass)(const Sdl3VkUiPass *frame));
/* Whether the frame reached the presentation engine, and whether the renderer stopped for good (a
 * lost device that may be made again, sdl3vk_device_lost, has not).
 * Called after a present with a UI pass, or when a present encounters a terminal renderer. */
void sdl3vk_set_ui_done(void (*done)(int presented, int terminal));

/* Ace Mode's smooth motion (src/rt/gpu_sdl3vk/ace_smooth.h). Called on every present, before the
 * frame blit, with `src` in TRANSFER_SRC_OPTIMAL, or VK_NULL_HANDLE when the present is
 * sdl3vk_present_held's. It may record into the command buffer, and returns the image to blit
 * to the swapchain instead (in TRANSFER_SRC_OPTIMAL, *w x *h) or NULL for `src`. *keyboard is
 * the software key map painted into `src`, or NULL. For a replacement image return its map
 * or NULL there too. Both maps must live until Sdl3VkShowDone. A capture always reads `src`.
 * Registered only in an Ace run with smooth motion; NULL removes it. */
typedef void *(*Sdl3VkShowPass)(void *cmd, void *src, int *w, int *h, const struct OskHitMap **keyboard);
void sdl3vk_set_show_pass(Sdl3VkShowPass pass);
/* How the present a show pass recorded into ended, told once per show pass before that present
 * returns: `result` is what the present returns (1 shown, -1 failed), and `submission` is the
 * serial of the queue submission that carries the pass's commands (sdl3vk_present_completed), or
 * 0 when they were never submitted. A present can fail after its submission (an out-of-date
 * swapchain), so a failed one may still have run its commands. NULL removes it. */
typedef void (*Sdl3VkShowDone)(int result, uint64_t submission);
void sdl3vk_set_show_done(Sdl3VkShowDone done);
/* The present frame slots: a present records only once its slot's previous submission has
 * finished, so at most this many present submissions are in flight. A failed present can leave
 * its slot to the next one, so the slots are not always used in turn. */
#define SDL3VK_PRESENT_FRAMES 3
/* The newest present submission the presenter has seen finished (its fence signalled), counted
 * from 1 in submission order; 0 before any. That submission and every present submission before
 * it have finished on the GPU: they share one queue, and a fence signals only after every command
 * submitted to that queue before it. So what a show pass left in a buffer of its own may be read
 * once this has reached its submission's serial. */
uint64_t sdl3vk_present_completed(void);
/* The present submissions the GPU has not finished now, asked of their fences without a wait. 0
 * while presents may wait for the display (sdl3vk_set_present_nowait(0)): those runs keep every
 * frame. A display with room lets go of an image within one of its refreshes, so one unfinished
 * submission is usual, and two say that the GPU or the display is behind. */
int sdl3vk_present_backlog(void);
/* Presents what the show pass returns for no source. It pumps the SDL event loop and samples
 * window input as every present does; it takes no capture (an armed capture fails: there is no
 * source image). Returns as the other presents do, and 0 with nothing to show or no pass. */
int sdl3vk_present_held(void);

/* The presentation upscaler (src/rt/gpu_sdl3vk/fsr1_pass.h, SR_PRESENT_UPSCALE). Called on a
 * present whose shown image (w x h, in TRANSFER_SRC_OPTIMAL) is smaller than its place in the
 * window, after the show pass and before the frame blit. It may record into the command buffer,
 * and returns an image of exactly out_w x out_h, in TRANSFER_SRC_OPTIMAL, that is copied 1:1 into
 * that place, or NULL to scale as SR_PRESENT_SCALING says. `kind` is SDL3VK_FRAME_CPU for a
 * CPU-presented frame (a movie, or any frame of a software-GE run), SDL3VK_FRAME_MOVIE for a GE
 * image the GE renderer found to be a movie frame (#2111, sdl3vk_set_present_movie), and
 * SDL3VK_FRAME_GE otherwise; a held present repeats the last one's kind. `*anime4k` (NULL when
 * the caller does not ask) is set to 1 when Anime4K's
 * stages made the returned image, so record.json can name them. A capture always reads the
 * guest's frame, so what it returns is never captured. Registered only when SR_PRESENT_UPSCALE or
 * SR_MOVIE_UPSCALE asks for it; NULL removes it. Handles are Vulkan's, passed as void pointers. */
enum { SDL3VK_FRAME_GE = 0, SDL3VK_FRAME_CPU = 1, SDL3VK_FRAME_MOVIE = 2 };
typedef void *(*Sdl3VkUpscalePass)(void *cmd, void *src, int w, int h, int out_w, int out_h,
                                   int kind, int *anime4k);
void sdl3vk_set_upscale_pass(Sdl3VkUpscalePass pass);
/* The GE renderer says, right before it presents a GPU image (sdl3vk_present_image_ex), whether
 * that image is a movie frame (#2111): the next present only, CPU presents ignore it. */
void sdl3vk_set_present_movie(int movie);
/* The kind (SDL3VK_FRAME_*) the upscale passes were or would be given for the last present. */
int  sdl3vk_present_frame_kind(void);
/* The same for the recording (SR_VIDEOREC_DIR, #2138): called with the recording's place for a
 * recorded present whose shown image is smaller than it, so a recording made with the upscaler
 * on is enlarged by it as the window is. A separate pass, so its images keep the recording's
 * size while the window's keep the window's. NULL scales the recording as SR_PRESENT_SCALING
 * says; record.json names the filter each frame was made with. */
void sdl3vk_set_record_upscale_pass(Sdl3VkUpscalePass pass);

/* The brightness, contrast, saturation, gamma and glow the window shows the game with (#2580,
 * ../picture_controls.h), from the next present on. Of the game's picture only: the HUD, the in-game UI
 * and the pause menu keep their colours, and captures and recordings the guest's. NULL or neutral
 * controls record nothing into a present. */
struct PictureControls;
void sdl3vk_set_picture(const struct PictureControls *controls);

/* Pumps the SDL event loop without presenting a frame. Returns 0 on quit, 1 otherwise. */
int  sdl3vk_poll(void);
/* Nonzero while the game is paused (the pause overlay): the display may sleep then, as it may
 * while the window is minimised; in play the game keeps it awake (#3750). */
void sdl3vk_set_play_paused(int paused);

/* Present one 480x272 frame. px points to 480*272 little-endian BGRA words (the same
 * packing gui.c already produces for StretchDIBits: (r<<16)|(g<<8)|b). Pumps the SDL
 * event loop and samples input. Returns 1 when presented, 0 when the window was closed or
 * SDL asked to quit, and -1 for a recoverable presentation failure. ESC and F1 only ask for
 * the pause; they never quit. */
int  sdl3vk_present_rgba(const uint32_t *px);

/* The widest picture sdl3vk_present_rgba_ex uploads: 480 + 2 x 256 wing columns of a
 * widescreen Fill picture (ge_shared.h GE_WIDE_MAX_WING). */
#define SDL3VK_UPLOAD_MAX_W 992
/* sdl3vk_present_rgba for a w x 272 picture, PSP_W <= w <= SDL3VK_UPLOAD_MAX_W, packed like
 * it (a Fill picture: left wing, the frame, right wing). The window fits the picture's own
 * aspect. Another size is a recoverable failure (-1). Same return semantics. */
int  sdl3vk_present_rgba_ex(const uint32_t *px, int w, int h);
/* As above, with keys painted in the centre 480 x 272 of the upload. */
int  sdl3vk_present_keyboard(const uint32_t *px, int w, const struct OskHitMap *hits);

/* The size in pixels the picture is fitted into: the swapchain's, or the window's before
 * the first swapchain. Returns 0 (and 0 x 0) with no window. */
int  sdl3vk_window_pixel_size(int *w, int *h);

/* Present directly from a VkImage owned by the GPU rasterizer (ge_gpu.c). The image
 * must be RGBA8 in TRANSFER_SRC_OPTIMAL layout; the visible region (480x272, or its
 * render-scaled multiple via the _ex form) is blitted with the same letterboxing as
 * sdl3vk_present_rgba. Same return semantics. */
int  sdl3vk_present_image(void *vk_image);
int  sdl3vk_present_image_ex(void *vk_image, int srcw, int srch);

/* Wait only for presentation submissions that still read `vk_image`.  GE target
 * destruction uses this instead of draining the entire Vulkan device. */
int  sdl3vk_wait_image(void *vk_image);

/* Visual-evidence capture (issue #57) is presenter-neutral: it is armed, published and
 * reported through fbcap.h, which owns all capture state. When a capture is armed, this
 * presenter records a readback of its presentation source (the CPU framebuffer image or the
 * GE render target) inside the same command buffer that presents the frame -- no extra
 * swapchain acquire, no content-destroying layout transition -- and hands the readback to
 * fbcap.c only after the frame is known to have reached the presentation engine. A present
 * that fails resolves the armed capture as failed. */

/* 1 once the renderer has latched a terminal state: the device was lost, or a presentation
 * recovery sequence itself failed. Presentation is refused from then on, and a capture
 * armed for a refused present resolves as failed. A lost window surface is not terminal: it is
 * replaced (#360), and only a replacement that fails in the foreground is. */
int  sdl3vk_renderer_terminal(void);

/* ---- a lost graphics device (#5857) ----
 * 1 while the renderer is terminal because the device was lost (VK_ERROR_DEVICE_LOST: the driver
 * restarted, or the graphics card is gone) and sdl3vk_device_restart may bring it back; 0 once
 * that gave up, and for every other terminal renderer. */
int  sdl3vk_device_lost(void);
/* Every caller of Vulkan reports a VK_ERROR_DEVICE_LOST here, with the step that saw it. The first
 * report prints the one line that names the step and the last work given to the device (the last
 * sdl3vk_note_gpu_work: what, and of how many operations), and makes the renderer terminal. */
void sdl3vk_device_lost_at(const char *step);
void sdl3vk_note_gpu_work(const char *what, unsigned ops);
/* Losses since sdl3vk_init, and the last one in words ("" before the first): the crash report. */
unsigned sdl3vk_device_losses(void);
/* Of the SDL3VK_RESTART_TRIES of a restart: those used since the graphics last proved themselves, the
 * one under way included, and in how many of them the driver was back and made a device. */
#define SDL3VK_RESTART_TRIES 10u
unsigned sdl3vk_restart_tries(void);
unsigned sdl3vk_restart_devices(void);
#ifdef SR_GPU_COHERENCE_SELFTEST
void sdl3vk_selftest_restart_fails(unsigned tries);   /* the coming tries find no driver, and none waits */
#endif
const char *sdl3vk_device_loss_text(void);
/* A fault seam's own: the next loss reported is made up, and the device still works. */
void sdl3vk_device_lost_made_up(void);

/* Who else holds objects on the device. release gives them all back, may be called again after
 * itself, and must wait for nothing; make takes them again from the new device (sdl3vk_get_vk), and
 * returns 0 when one the run cannot do without could not be made. */
typedef struct Sdl3VkDeviceUsers {
    void (*release)(void);
    int  (*make)(void);
    /* Called while a restart waits for the driver, so a paused online room stays open. It runs
     * on the host thread, without guest code or guest time. NULL when there is no such service. */
    void (*keep_alive)(void);
} Sdl3VkDeviceUsers;
/* Makes the graphics again after a lost device: the users' objects and the presenter's go, the
 * graphics card is chosen anew, and all of it is made again, trying at most once a second and ten
 * times in all. It returns when that ended, with the window's events taken meanwhile; the caller
 * holds the guest's time. 1: working again (the window is black until the next present); 0: the
 * window was closed; -1: given up, and the renderer is terminal for good. */
int  sdl3vk_device_restart(const Sdl3VkDeviceUsers *users);

/* A guest present's result when the presentation engine cannot take a frame now: every
 * swapchain image, or the present frame it would reuse, is still held by the display. The frame
 * is not shown and nothing failed; the window keeps the last frame it has. Returned while
 * sdl3vk_set_present_nowait(1) is in force, and by any present while the window has no surface
 * (on Android, while the app is in the background; #360). */
#define SDL3VK_PRESENT_DISPLAY_BUSY 2

/* 1: a game-frame present (sdl3vk_present_rgba/_ex, sdl3vk_present_image/_ex,
 * sdl3vk_present_held) never waits for the presentation engine and returns
 * SDL3VK_PRESENT_DISPLAY_BUSY instead. gui.c sets it while the scheduler paces the guest to real
 * time, so a FIFO (VSync) display never holds back the guest's VBLANK clock. 0 (the default):
 * the present waits, keeping every frame, which deterministic-clock and turbo runs rely on. */
void     sdl3vk_set_present_nowait(int on);
/* 1: the next presents repeat the picture on screen, for a system dialog drawn over it: they are
 * neither counted as presents nor recorded (SR_VIDEOREC_DIR). 0 (the default): game frames. */
void     sdl3vk_set_present_again(int on);
/* Game-frame presents that returned SDL3VK_PRESENT_DISPLAY_BUSY since sdl3vk_init. */
uint64_t sdl3vk_present_busy_count(void);
/* 1 when the newest game-frame present met a window that can show nothing: it is minimized or has
 * no pixels, it has no surface, or the app is in the background. Such a present may report any
 * result (a minimized window's swapchain is out of date, so it fails), and none of them says that
 * the device is too slow. */
int      sdl3vk_present_unseen(void);

/* Test-only present fault injection seam for selftests. Takes an int so this header
 * stays vulkan.h-free (pass VkResult value). */
void     sdl3vk_present_fault_inject(int vk_result);
void     sdl3vk_present_fault_clear(void);
/* SR_GPU_TIMESTAMPS: 1 when the presenter's timestamp query pool exists (the switch was set at init
 * and the queue has timestamps). *timed and *ns, when given, receive how many presentation command
 * buffers have been read back since init and their GPU time in ns. */
int      sdl3vk_present_timestamps(uint64_t *timed, uint64_t *ns);
uint64_t sdl3vk_swapchain_generation(void);
uint64_t sdl3vk_frame_semaphore_generation(void);

/* Validation-layer diagnostics (issue #57): when SR_VULKAN_VALIDATION=1 the renderer
 * enables VK_LAYER_KHRONOS_validation and a debug messenger that prints ERROR/WARNING
 * messages to stderr with a [VulkanValidation] prefix. Init fails closed if the layer was
 * requested but is not installed. sdl3vk_validation_error_count() returns the number of
 * ERROR-severity messages seen since init, which the capture selftest asserts is zero. */
int  sdl3vk_validation_error_count(void);
/* A caller that fails its run on an error may name the messages it knows and has a reason for
 * (the coherence selftest, #6076). `known` is asked about each ERROR message as it arrives, on the
 * thread whose Vulkan call the layer reports, and returns non-zero for one it knows. Such a
 * message is counted by sdl3vk_validation_known_count() and not by
 * sdl3vk_validation_error_count(), and only the first is printed, as `[VulkanValidation] KNOWN`.
 * NULL, the default, names none, so every message counts as an error. */
void sdl3vk_validation_set_known(int (*known)(const char *id_name, const char *message));
int  sdl3vk_validation_known_count(void);

/* Deterministic present-capture regression (issue #57): arms captures, drives the
 * production present path with synthetic pixels (CPU framebuffer and GPU render-target
 * paths), and byte-checks the published P6 PPMs. Returns 0 = all captures byte-exact and
 * validation-clean, 77 = SKIP (no Vulkan or no validation layer), 1 = failure. */
int  sdl3vk_capture_selftest(void);

/* Input state captured by the last present (PSP sceCtrl button mask / analog stick). */
uint32_t sdl3vk_buttons(void);
uint32_t sdl3vk_consume_button_pulses(void);   /* clears the pulses; returns them */
void     sdl3vk_analog(uint8_t *lx, uint8_t *ly);
int      sdl3vk_pad_present(void);
/* Every connected controller plays (#4982). The one in use is the pad pressed last; its SDL id,
 * 0 for none. The pause menu's prompts follow it (#4981). */
uint32_t sdl3vk_pad_in_use(void);
/* 1 when the last press the window got was a finger's, not a key's, a mouse's or a pad's. The
 * pause menu then draws buttons to tap instead of keys (#5924). */
int      sdl3vk_last_input_touch(void);

/* Text entry for the in-window on-screen keyboard (src/rt/osk_overlay.c). While claimed, the
 * window accepts typed text, Escape cancels instead of quitting, and the editing keys are
 * queued here instead of reaching the guest. Keys are neutral codes, not SDL keycodes. */
typedef enum {
    SDL3VK_KEY_NONE = 0,
    SDL3VK_KEY_CASE,
    SDL3VK_KEY_UP,
    SDL3VK_KEY_DOWN,
    SDL3VK_KEY_LEFT,
    SDL3VK_KEY_RIGHT,
    SDL3VK_KEY_HOME,
    SDL3VK_KEY_END,
    SDL3VK_KEY_SELECT,     /* a key the profile sets to Cross */
    SDL3VK_KEY_ENTER,
    SDL3VK_KEY_ESCAPE,
    SDL3VK_KEY_TAB,
    SDL3VK_KEY_BACKSPACE,
    SDL3VK_KEY_CELL,       /* the index of a tapped in-window keyboard key */
    SDL3VK_KEY_TEXT,       /* codepoint holds one Unicode character typed */
    SDL3VK_KEY_DONE,       /* the system screen keyboard's Enter (Android's soft keyboard):
                            * finish the entry (#4003). A physical Enter stays ENTER. */
    SDL3VK_KEY_DIALOG_TAP,   /* a finger tapped the target codepoint holds (DIALOG_TAP_*) */
    SDL3VK_KEY_DIALOG_SCROLL /* a finger dragged the save list or a long message:
                              * codepoint is its new top row or line */
} Sdl3VkKey;

typedef struct {
    int      key;          /* an Sdl3VkKey */
    uint32_t codepoint;    /* Unicode for TEXT, zero-based key index for CELL */
    uint64_t field;        /* CELL: the field on screen; DIALOG_*: the question on screen */
} Sdl3VkKeyEvent;

/* Only the OSK interprets the active profile's keyboard bindings as pad actions for keys that
 * type nothing, and only it opens a system screen keyboard. A dialog takes typed keys but has
 * nothing to type into (#5513). */
enum { SDL3VK_TEXT_NONE, SDL3VK_TEXT_DIALOG, SDL3VK_TEXT_OSK };
void sdl3vk_set_text_claim(int mode);
/* The rows of the PSP frame, y0 (inclusive) to y1 (exclusive), that a system screen keyboard
 * should leave in view while the text input is claimed (#4003). They become SDL's text input area
 * as the claim starts, so Android pans the window to keep them above its soft keyboard; an area
 * that does not fit above it moves nothing. y1 <= y0 asks for nothing (SDL's default area). */
void sdl3vk_set_text_area_rows(int y0, int y1);
/* The window rectangle (in window points) of frame rows y0..y1 across the picture's width, for
 * a picture placed at plan in a swapchain of pixels_per_point pixels per window point (pure).
 * Returns 0 and leaves the rectangle alone for an empty plan, an empty band or a scale that is
 * not positive. */
int  sdl3vk_text_area_rect(const Sdl3VkPresentPlan *plan, float pixels_per_point, int y0, int y1,
                           int *x, int *y, int *w, int *h);
/* Drains up to max queued key and text events in order. Returns the count. */
int  sdl3vk_take_key_events(Sdl3VkKeyEvent *out, int max);
/* PSP button bits of gamepad buttons that went down since the last take. The keyboard's pad
 * input: a press between two samples is not lost the way a held state would be. */
uint32_t sdl3vk_take_pad_pulses(void);

/* ---- the on-screen touch pad (#4211) ---------------------------------------------------
 * What the in-game UI draws (ace_ui.h, AceUiFrame.touch_pad) for a pixel_w x pixel_h image of
 * the window: the area the pad lies in, in the image's pixels, and what fingers hold now.
 * Returns 1 when the pad shows: fingers reach the game (Android, SR_TOUCH_PAD not off), no
 * game controller was used last, neither the overlay nor the on-screen keyboard has the input, and the
 * app is in the foreground; 0 otherwise, with *out untouched. The zones are nk_touch_zones of
 * that area, the table fingers are mapped by, so the drawing and the presses cannot drift.
 * A game controller (a gamepad with a stick or a hat; a keyboard or TV remote that SDL opens as a
 * gamepad is not one) hides the pad when it connects and whenever a button or its stick is used:
 * fingers let go and press nothing then. The next touch shows the pad again and presses nothing
 * itself (#5860); once the last controller goes the pad shows and presses at once. */
int sdl3vk_touch_pad_view(int pixel_w, int pixel_h, NkTouchPadView *out);
/* Whether fingers reach the game at all this run (Android, SR_TOUCH_PAD not off; read when the
 * window opens), so the pad may show. */
int sdl3vk_touch_routed(void);
/* Whether a finger's event waits for the next poll (#5861). Any thread may ask. */
bool sdl3vk_touch_pending(void);
/* SR_TOUCH_PAD (pure): 0 for "0" or "off" (any case), which turns the pad off, routing and
 * drawing both; 1 for anything else, unset included. */
int sdl3vk_touch_pad_setting(const char *value);

/* ---- in-game pause (#1159) ----------------------------------------------------------
 * Esc, F1 and the pad's Guide button ask for the pause overlay. They are consumed: none of
 * them reaches the game, and Esc no longer closes the window. Losing the open pad asks for
 * a pause too, unless the game is played by touch (#5860), and so does the player leaving for
 * another window when SR_PAUSE_IN_BACKGROUND is on (#5865). The request is latched until taken;
 * it is not latched while the input is claimed (the overlay is already open). */
enum {
    SDL3VK_PAUSE_REQUEST_NONE = 0,
    SDL3VK_PAUSE_REQUEST_USER = 1,      /* Esc, F1 or Guide */
    SDL3VK_PAUSE_REQUEST_PAD_LOST = 2,  /* the controller in use was disconnected */
    SDL3VK_PAUSE_REQUEST_BACKGROUND = 3, /* the app moved to the background */
    SDL3VK_PAUSE_REQUEST_FOCUS_LOST = 4 /* the player went to another window and stayed there */
};
int sdl3vk_take_pause_request(void);
/* A FOCUS_LOST request that has not opened the menu yet: asked again after another moment, until
 * the player is back or an input claim (the menu) begins. */
void sdl3vk_retry_focus_pause(void);
/* Unlike a pause request, this survives polling and an overlay's input claim. 0 once the app is
 * closed (a quit event), also in the background: no foreground event comes then. */
int sdl3vk_app_backgrounded(void);
/* The periods the app spent away, whether the background and foreground events came in one poll or
 * in two (Android's SDL holds the pump in between), or up to a quit in the background. Each is
 * [start_ns, end_ns) in SDL_GetTicksNS time, the clock the scheduler reads with SDL3: from the
 * later of the background event and the end of the previous poll (the game ran until then) to the
 * foreground event or the poll that saw the quit. Fills out[0..cap) and returns how many; each is
 * returned once. */
unsigned sdl3vk_take_away_periods(SrAwayPeriod *out, unsigned cap);

/* Input claim. While a sink is set every input and window event goes to it (sdl_event is a
 * const SDL_Event *), and the game reads every button released with the stick centred.
 * Clearing the sink ends the claim: a button or stick still held then stays hidden from
 * the game until it is let go (nk_input_gate_*), so the press that closed the overlay never
 * reaches the game. Presses the game had not sampled when the claim began are kept for it,
 * except for a button still held at the end. */
typedef void (*Sdl3VkInputSink)(const void *sdl_event, void *user);
void sdl3vk_set_input_claim(Sdl3VkInputSink sink, void *user);
/* After a claim began for a menu over a game that goes on (#5853): the presses the game had not
 * sampled then are dropped, since it would get them only when the menu closes, and Tab held in the
 * menu is not fast forward. It ends with the claim. */
void sdl3vk_claim_over_running_game(void);
int  sdl3vk_input_claimed(void);

/* The pause presenter draws the window itself while the game is stopped: one image at the
 * swapchain's pixel size, composed by the caller. sdl3vk_overlay_extent gives that size and
 * its byte order (rgba 1: R,G,B,A in memory; 0: B,G,R,A); it returns 1 with the size, 0 when
 * no image can be shown now (minimised, a window with no pixels, no swapchain, or a surface format
 * with another layout),
 * and -1 when the renderer is terminal, as when the lost window surface it replaces first
 * cannot be replaced (#360), or until a lost device is made again (sdl3vk_device_restart). */
int  sdl3vk_overlay_extent(int *w, int *h, int *rgba);
#define SDL3VK_OVERLAY_BUSY 3
/* Shows the overlay image. px (w*h pixels of `pitch` bytes per row, at the current extent)
 * replaces the uploaded image; NULL shows the last one again. These presents are not game
 * frames: no frame capture, perf count or HUD. Returns 1 when presented; 2 when the image must be
 * composed again (the extent changed, or a lost window surface was replaced with a new swapchain,
 * #360); 0 when the window was closed; SDL3VK_OVERLAY_BUSY when the display or the GPU still holds
 * what the picture needs, so nothing was shown and the same pixels are due again on a later pass
 * (#5042: it never waits for them); -1 when nothing was shown: a presentation failure, or no
 * window surface now (the app in the background), which is not one. sdl3vk_renderer_terminal()
 * tells a failure the renderer cannot go on from. */
int  sdl3vk_present_overlay(const void *px, int pitch);
/* As sdl3vk_present_overlay, for an image of w x h pixels composed for the current extent and
 * at most that size (nk_overlay_canvas_for, #4621): a smaller image is scaled up to the
 * swapchain on the GPU with linear filtering, an image of the extent's size is copied as it is.
 * Only those pixels are uploaded. w and h are read only with px. */
int  sdl3vk_present_overlay_scaled(const void *px, int pitch, int w, int h);
/* Shows the pause overlay from two canvas-sized layers (w x h, at most the current extent, #5041):
 * base_px is the opaque frozen frame under the scrim and menu_px is a transparent-background,
 * premultiplied-alpha menu layer (both in the byte order sdl3vk_overlay_extent reported). Either
 * pointer may be NULL to reuse that layer's last uploaded image; both NULL re-presents the last
 * composite without uploading. When either layer changes, the GPU composites menu over base
 * (ONE / ONE_MINUS_SRC_ALPHA) at canvas size and then copies or linearly blits the composite to
 * the swapchain. Returns match sdl3vk_present_overlay: 1 presented, 2 compose/upload again
 * (extent/format/swapchain changed, canvas larger than extent, or a reused layer is missing),
 * SDL3VK_OVERLAY_BUSY both layers again later, 0 window closed, -1 failure or no window surface
 * now. */
int  sdl3vk_present_overlay_layers(const void *base_px, int base_pitch,
                                   const void *menu_px, int menu_pitch,
                                   int w, int h);
/* 1 when the device can draw those layers (Vulkan 1.1); 0 when only sdl3vk_present_overlay_scaled
 * can show the pause (#5925). */
int  sdl3vk_overlay_layers_supported(void);
/* Frees the overlay images (single-image and layered) when the pause ends. */
void sdl3vk_overlay_release(void);
int  sdl3vk_window_minimized(void);
/* The game window's fullscreen state: 1 fullscreen, 0 windowed, -1 when it cannot change mode
 * (no window, a hidden one, or a platform whose windows are always fullscreen). */
int  sdl3vk_fullscreen(void);
/* Makes the window fullscreen (desktop mode, on the display it is on) or windowed, for the rest
 * of the run (the pause overlay's Fullscreen row, #2002). Returns 1 when the window took the
 * mode, 0 when it could not (the reason goes to stderr). */
int  sdl3vk_set_fullscreen(int on);
/* Waits until an event is queued or timeout_ms passes, without taking the event. */
void sdl3vk_wait_events(uint32_t timeout_ms);
/* The SR_PRESENT_SCALING mode in use (SDL3VK_SCALING_*). */
int  sdl3vk_present_scaling(void);
/* Changes it for the rest of the run (the pause overlay's settings page); the next present
 * uses it. Returns 0, changing nothing, for a value that is not an SDL3VK_SCALING_* mode. */
int  sdl3vk_set_present_scaling(int mode);
/* The window's display scale (1.0 at 100 %) and its pixels per window coordinate, the unit
 * pointer events arrive in. Returns 0 before the window exists. */
int  sdl3vk_window_scales(float *display_scale, float *pixels_per_point);
/* The refresh period of the display the window is on, in ns; 0 when SDL does not know it. */
uint64_t sdl3vk_display_period_ns(void);
/* When the game's pictures reached that display, for the scheduler (SrPauseHost.take_shown). The
 * period is 0 where that is not measured: an Authentic run, VSync off, a device without
 * VK_KHR_present_wait, and while a video is recorded. */
unsigned sdl3vk_take_shown(SrShown *out, unsigned cap, SrScreen *screen);

/* Host input profile mapping and evaluation (#357). */
void sdl3vk_map_gamepad(
    const NkInputProfile *profile,
    const bool host_buttons[NK_HOST_BUTTON_COUNT],
    const int16_t host_axes[NK_HOST_AXIS_COUNT],
    uint32_t *out_buttons,
    uint8_t *out_lx,
    uint8_t *out_ly
);
/* Host keyboard (#1299): PSP button bits for the held keys (`key_state` indexed by
 * SDL_Scancode, `key_count` entries) and for one key-down event. A NULL profile means
 * the default mapping. */
uint32_t sdl3vk_map_keyboard(const NkInputProfile *profile, const bool *key_state, int key_count);
uint32_t sdl3vk_map_key(const NkInputProfile *profile, int scancode);
void sdl3vk_init_input_profile(void);
void sdl3vk_reset_input_profile(void);
const NkInputProfile *sdl3vk_get_input_profile(void);
int  sdl3vk_input_profile_selftest(void);
/* The pause keys, the overlay's input claim and the release mask, driven through the real
 * event path with a virtual gamepad (gpu-capture-selftest). Returns 1 on success. */
int  sdl3vk_pause_input_selftest(void);

/* Vulkan objects shared with the Phase-1 GPU rasterizer (ge_gpu.c). Handles are typed
 * void* here so this header stays vulkan.h-free; they are the real VkInstance etc.
 * Returns 0 until sdl3vk_init() has succeeded. */
typedef struct Sdl3VkInfo {
    void    *instance, *physical, *device, *queue;
    uint32_t queue_family;
    /* VK_KHR_shader_float_controls is enabled and shaderDenormPreserveFloat32 is true: a shader
     * declaring DenormPreserve keeps fp32 subnormals, as GPU T&L needs (#318). */
    int      denorm_preserve_f32;
    void    *get_instance_proc_addr;   /* PFN_vkGetInstanceProcAddr */
    /* SDL3VK_DST_READ_*: the path the device was made for. */
    int      dst_read;
    /* What vkCreateInstance was given, for the lifecycle selftest: the extension count and the
     * VkInstanceCreateFlags. */
    uint32_t instance_extensions, instance_flags;
    /* What vkCreateDevice was given, for the selftests' fallback pins: the extension count,
     * whether pEnabledFeatures was set, how many structures of features its chain had,
     * and whether VK_KHR_portability_subset was required (e.g. MoltenVK on macOS). */
    uint32_t device_extensions;
    int      device_features, device_features2;
    int      present_ids;            /* VK_KHR_present_id and VK_KHR_present_wait are on */
    int      portability_subset;
    int      dynamic_state;          /* what is set while recording (#4076): 0 nothing, 1 culling and depth
                                      * (VK_EXT_extended_dynamic_state), 2 blending and the write mask too (_state3) */
    int      cache_control;          /* a pipeline may be asked of the caches alone (VK_EXT_pipeline_creation_cache_control) */
} Sdl3VkInfo;
int sdl3vk_get_vk(Sdl3VkInfo *out);

void sdl3vk_shutdown(void);

#ifdef __cplusplus
}
#endif

#endif
