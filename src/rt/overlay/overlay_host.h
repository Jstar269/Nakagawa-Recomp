/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_OVERLAY_HOST_H
#define NK_OVERLAY_HOST_H

/* The runtime's SDL side of the in-game overlay (#1159, C9c): the text engine and
   UI fonts, the nk_ui context, the SDL_Renderer backend and the input translation
   the pages need. The pause presenter (src/rt/gui.c) owns the window, the frozen
   frame and the renderer it draws into; this draws the pages over that image.

   SDL3_ttf is loaded at run time, as the player loads it. When it, or the bundled
   UI fonts, cannot be found, nk_overlay_host_create returns NULL with the reason,
   and the presenter shows the frozen frame without the pages (C9b's overlay). */

#include "nk_overlay.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

union SDL_Event;
struct SDL_Renderer;

typedef struct NkOverlayHost NkOverlayHost;

/* ui_root is the player's folder (SR_UI_ROOT, which holds assets/fonts/ui and may hold
   the SDL3_ttf library); NULL or "" tries the runtime's own folder only. A test build also
   reads the fonts from the working directory. */
NkOverlayHost *nk_overlay_host_create(const char *ui_root, char *error, size_t error_size);
void nk_overlay_host_destroy(NkOverlayHost *host);

/* A pause opens the menu, or the controller dialog for NK_OVERLAY_OPEN_PAD_LOST;
   anything held from the game is forgotten. pad_in_use is the SDL id of the pad the game
   was played with (sdl3vk_pad_in_use), 0 for none: the prompts follow it from the first
   frame (#4981). Only the pads the game's input opened count as connected. */
void nk_overlay_host_open(NkOverlayHost *host, NkOverlayOpenReason reason, uint32_t pad_in_use);
/* Called after nk_overlay_host_open when the game's last input was a finger
   (sdl3vk_last_input_touch): the prompts are buttons to tap from the first frame. */
void nk_overlay_host_opened_by_touch(NkOverlayHost *host);
void nk_overlay_host_close(NkOverlayHost *host);
bool nk_overlay_host_is_open(const NkOverlayHost *host);

/* One input or window event (the presenter's input claim). Returns true when the
   image must be drawn again. The pad's Guide button is the presenter's, never the
   pages': it is not passed here. SDL_EVENT_RENDER_DEVICE_RESET is taken while the
   pages are closed too: it drops the backend's textures (nk_ui_sdlr_reset). The game's
   input takes a pad's arrival or loss first, so a pad counts as connected here when that
   input has it open (#4981). pad_in_use is the game's pad in use by then
   (sdl3vk_pad_in_use), 0 for none: a pad that arrives open beside it does not take the
   prompts, and with none pressed since, its buttons are the ones named (#4982). */
bool nk_overlay_host_event(NkOverlayHost *host, const union SDL_Event *event,
                           uint32_t pad_in_use);
/* True when time alone needs a new frame: a held direction repeating, the frame
   after a page change, which navigates by the page's own layout, or a transition
   still easing. The presenter asks on every pass, once it has read the window's events, so
   this also tells the pages how late it is: they are drawn only when something changed. */
bool nk_overlay_host_due(const NkOverlayHost *host, double now_s);
/* When time alone next needs a new frame, on the clock of now_s: now_s itself for a frame that
   is due, or a held direction's next repeat. False when nothing changes without an event, so
   the presenter waits for one (#5042). */
bool nk_overlay_host_next_wake(const NkOverlayHost *host, double now_s, double *at_s);

/* The launcher exports Reduce motion and High contrast as "on", "off" or
   "system" for Automatic. An unset or unknown choice also follows the system
   preference, which the host reads again for every frame it draws. */
bool nk_overlay_system_choice(const char *choice, bool system);
bool nk_overlay_reduced_motion(void);

/* Whether the player chose the pad's east button to confirm in Nakagawa's menus
   (SR_CONFIRM_BUTTON=east, #2576); its south one then goes back. Anything else is south. */
bool nk_overlay_confirm_east(void);

/* The image the pause presenter composes the pages in, for a window of window_w x window_h
   pixels at display_scale (#4621). SDL's software renderer draws the pages, and its cost grows
   with the pixels they cover, so on a window with a high display scale the image has fewer
   pixels than the window and the GPU scales it up to the window
   (sdl3vk_present_overlay_scaled). The layout is the window's own: the pages choose their
   layout by the window's logical size (logical_w x logical_h), drawn at a lower density. The
   image aims at about NK_OVERLAY_CANVAS_PIXELS, the launcher's design size (1280 x 720): its
   sides are rounded up to whole pixels, so it can hold a row and a column more, and it never
   has less than one pixel per layout unit, the density the pages are designed at, so a window
   with a large logical size gets a larger image. A window at display scale 1 is composed at
   its own size. Pass display_scale, pixels_per_point times share and the canvas itself to
   nk_overlay_host_draw for this image. */
#define NK_OVERLAY_CANVAS_PIXELS (1280 * 720)
typedef struct {
    int w;
    int h;
    float display_scale;   /* the density the pages are drawn at in this image */
    float share;           /* image pixels per window pixel: 1 at the window's own size */
    float logical_w;       /* the window's logical size, which the pages choose their layout by */
    float logical_h;
} NkOverlayCanvas;
NkOverlayCanvas nk_overlay_canvas_for(int window_w, int window_h, float display_scale);

/* Draws one frame of the pages into `renderer` at `display_scale`; `pixels_per_point` maps
   pointer events. The renderer's output is the window's pixel size (canvas NULL), or the
   image nk_overlay_canvas_for picked for the window (canvas that image): the pages then choose
   their layout by the window's logical size, not by the image's, whose sides are rounded to
   whole pixels, so a page picks the layout it would in the window, on either side of a
   breakpoint (#4621). The renderer's target belongs to the host, which clears it on the first
   frame, keeps it, and draws again only where a page changed (#5041): nothing else may draw on
   it while it is bound. The model's logical size is filled in here. Returns false when the
   frame could not be drawn; *action is the person's choice this frame. */
bool nk_overlay_host_draw(NkOverlayHost *host, struct SDL_Renderer *renderer,
                          float display_scale, float pixels_per_point,
                          const NkOverlayCanvas *canvas, NkOverlayModel *model,
                          NkOverlayAction *action);

/* The same frame for a menu over a running game (#5853): laid out for a window of pixel_w x
   pixel_h pixels and handed back instead of drawn, with the density to draw it at. The caller
   draws it with the host's fonts (nk_overlay_host_text), as often as it likes: it stays until
   the host's next frame, close or destroy. NULL when it could not be laid out. */
const NkUiDrawList *nk_overlay_host_build(NkOverlayHost *host, int pixel_w, int pixel_h,
                                          float display_scale, float pixels_per_point,
                                          NkOverlayModel *model, NkOverlayAction *action,
                                          float *density);
const NkUiTextBackend *nk_overlay_host_text(const NkOverlayHost *host);

/* Lets go of the renderer the last frame drew into, before it is destroyed. */
void nk_overlay_host_unbind(NkOverlayHost *host);
/* The SDL_Renderer backend the last frame drew with, NULL before the first frame or
   after an unbind; for nk_ui_sdlr_get_stats (tests/native/test_overlay_host.c). */
struct NkUiSdlr;
const struct NkUiSdlr *nk_overlay_host_backend(const NkOverlayHost *host);
/* The UI font bytes the host has read so far (nk_ui_ttf_loaded_bytes): the Japanese face
   counts only once a page needed it (#4027). 0 for NULL. */
size_t nk_overlay_host_font_bytes(const NkOverlayHost *host);

/* The overlay's text engine and UI fonts on their own, for the runtime's other nk_ui surface,
   Ace Mode's in-game UI (src/rt/gpu_sdl3vk/ace_ui.h): the same search as
   nk_overlay_host_create. NULL, with the reason, when SDL3_ttf or the fonts are missing. */
typedef struct NkOverlayFonts NkOverlayFonts;
NkOverlayFonts *nk_overlay_fonts_create(const char *ui_root, char *error, size_t error_size);
const NkUiTextBackend *nk_overlay_fonts_text(const NkOverlayFonts *fonts);
void nk_overlay_fonts_destroy(NkOverlayFonts *fonts);

/* One font set per process (#4027): a host and an NkOverlayFonts for the same ui_root share one
   set of fonts, read once and freed with its last user. How many sets are open now, for a test
   and the memory count. */
unsigned nk_overlay_font_sets_open(void);

/* The family of the pad the controls page names buttons for: the one the game has open,
   which it selects by the launcher's rule, so both Controls pages name one pad (#5091). */
NkUiPadFamily nk_overlay_host_pad_family(const NkOverlayHost *host);

/* The page that is up (NK_OVERLAY_SCREEN_MENU while closed) and the VRAM viewer's window,
   which the presenter decodes when a frame returns NK_OVERLAY_ACT_VRAM_VIEW (#314). NULL
   for a NULL host. */
NkOverlayScreen nk_overlay_host_screen(const NkOverlayHost *host);
const NkOverlayVramView *nk_overlay_host_vram_view(const NkOverlayHost *host);

#endif /* NK_OVERLAY_HOST_H */
