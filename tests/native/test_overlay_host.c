/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The in-game overlay's runtime host (#1159, C9c) on its production path: SDL3_ttf
   and the bundled UI fonts, real SDL key and pad events through nk_ui's SDL input,
   and the pages drawn by the SDL_Renderer backend into a transparent software surface that
   the host keeps between frames, as the pause presenter (src/rt/gui.c) draws them.

   Exit 77 means SKIP with the reason printed: a build without the SDL3 or SDL3_ttf
   headers, or a host where the SDL3_ttf library cannot be loaded. */

/* setenv/unsetenv are POSIX: without this, -std=c99 on glibc leaves them undeclared. */
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include "overlay_host.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define EXIT_SKIP 77

#if !defined(NK_UI_WITH_SDL) || !defined(NK_UI_WITH_SDL_TTF) || !defined(NK_UI_WITH_SDL3)
int main(void) {
    printf("SKIP overlay host: SDL3 and SDL3_ttf headers were not available at build time\n");
    return EXIT_SKIP;
}
#else

#include "backend/nk_ui_sdlr.h"
#include "nk_input_profile.h"
#include "nk_platform.h"
#include "nk_ui_theme.h"

#include <SDL3/SDL.h>

#ifdef _WIN32
#include <direct.h>
#define test_chdir _chdir
#define test_getcwd _getcwd
#else
#include <unistd.h>
#define test_chdir chdir
#define test_getcwd getcwd
#endif

static int failures;

#define CHECK(condition, message) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL: %s (%s:%d)\n", message, __FILE__, __LINE__); \
        ++failures; \
    } \
} while (0)

#define NOTHING_RGBA 0u   /* where the pages draw nothing, the presenter shows the game */

typedef struct {
    SDL_Surface *surface;
    SDL_Renderer *renderer;
} Canvas;

static NkOverlayHost *g_host;
static Canvas g_canvas;
static NkOverlayModel g_model;
static NkOverlayAction g_last;

static void canvas_free(Canvas *canvas) {
    nk_overlay_host_unbind(g_host);
    if (canvas->renderer) SDL_DestroyRenderer(canvas->renderer);
    if (canvas->surface) SDL_DestroySurface(canvas->surface);
    canvas->renderer = NULL;
    canvas->surface = NULL;
}

static bool canvas_new(Canvas *canvas, int w, int h) {
    canvas->surface = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
    canvas->renderer = canvas->surface ? SDL_CreateSoftwareRenderer(canvas->surface) : NULL;
    return canvas->renderer != NULL;
}

static bool canvas_make(Canvas *canvas, int w, int h) {
    canvas_free(canvas);
    return canvas_new(canvas, w, h);
}

static uint32_t pixel(const Canvas *canvas, int x, int y) {
    const uint8_t *row = (const uint8_t *)canvas->surface->pixels + (size_t)y * (size_t)canvas->surface->pitch;
    const uint8_t *p = row + (size_t)x * 4u;
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* One presenter frame. */
static bool draw(void) {
    if (!nk_overlay_host_draw(g_host, g_canvas.renderer, 1.0f, 1.0f, NULL, &g_model, &g_last)) {
        return false;
    }
    SDL_RenderPresent(g_canvas.renderer);
    return true;
}

/* Draws frames until the host has nothing due, as the presenter's frame loop does. The
   eases run on the real clock, so the frames are paced like display frames; a host still
   due after two seconds never came to rest, and settle() says so. */
static bool settle(void) {
    const Uint64 deadline = SDL_GetTicksNS() + 2000000000u;
    do {
        if (!draw()) return false;
        if (g_last.kind != NK_OVERLAY_ACT_NONE) return true;
        if (!nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9)) return true;
        SDL_DelayNS(4000000u);
    } while (SDL_GetTicksNS() < deadline);
    return false;
}

static bool key(SDL_Keycode code) {
    SDL_Event e;
    bool changed;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = code;
    e.key.down = true;
    changed = nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
    return changed;
}

/* The frame for a menu over a running game (#5853) is handed back, not drawn: it takes the keys and
   gives the choice as a drawn one does, needs no renderer, and a closed host gives none. */
static void test_a_built_frame_takes_input_without_a_renderer(void) {
    const NkUiDrawList *list = NULL;
    float density = 0.0f;
    CHECK(nk_overlay_host_text(g_host) != NULL && nk_overlay_host_text(NULL) == NULL,
          "build: the host's fonts");
    CHECK(nk_overlay_host_build(g_host, 1280, 800, 1.0f, 1.0f, &g_model, &g_last, &density) == NULL,
          "build: a closed host gives no frame");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    g_model.running = true;
    for (int i = 0; i < 2; ++i) {
        list = nk_overlay_host_build(g_host, 1920, 1200, 1.5f, 1.5f, &g_model, &g_last, &density);
    }
    CHECK(list != NULL && list->ncmd > 0u && density == 1.5f && g_last.kind == NK_OVERLAY_ACT_NONE,
          "build: a frame at the window's density");
    CHECK(g_model.logical_width == 1280.0f && g_model.logical_height == 800.0f,
          "build: laid out for the window's logical size");
    CHECK(nk_overlay_host_build(g_host, 0, 800, 1.0f, 1.0f, &g_model, &g_last, &density) == NULL,
          "build: no window, no frame");
    CHECK(key(SDLK_ESCAPE), "build: esc");
    list = nk_overlay_host_build(g_host, 1920, 1200, 1.5f, 1.5f, &g_model, &g_last, &density);
    CHECK(list != NULL && g_last.kind == NK_OVERLAY_ACT_RESUME, "build: esc goes back to the game");
    g_model.running = false;
    nk_overlay_host_close(g_host);
}

static void set_test_env(const char *name, const char *value);

static const NkUiDrawList *build_small(void) {
    float density = 0.0f;
    return nk_overlay_host_build(g_host, 960, 544, 2.0f, 2.0f, &g_model, &g_last, &density);
}

/* The words of control `id` are in `list` with no edge cutting them; `top` is where. */
static bool drawn_whole(const NkUiDrawList *list, NkUiId id, int *top) {
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id == id && cmd->kind == NK_UI_DRAW_TEXT) {
            *top = cmd->bounds[1];
            return memcmp(cmd->clip, cmd->bounds, sizeof(cmd->clip)) == 0;
        }
    }
    return false;
}

/* Where control `id`'s edge and its focus ring lie in `list`, top and bottom. */
static bool edges_of(const NkUiDrawList *list, NkUiId id, int out[2]) {
    bool found = false;
    for (uint32_t i = 0u; list != NULL && i < list->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &list->cmd[i];
        if (cmd->element_id != id || cmd->kind != NK_UI_DRAW_BORDER) continue;
        if (!found || cmd->bounds[1] < out[0]) out[0] = cmd->bounds[1];
        if (!found || cmd->bounds[3] > out[1]) out[1] = cmd->bounds[3];
        found = true;
    }
    return found;
}

/* 960 x 544 at 200 % (#6056): the first picture after Back already has the menu scrolled to the entry it
   goes back to, where it stays, and the focus ring around it: with motion on, the ring glided there from its
   place in a layout that was never shown. It was an empty card, scrolled past the menu's end. */
static void test_the_first_picture_of_a_page_has_its_focus(void) {
    const NkOverlayModel model = g_model;
    static NkOverlayControls controls;
    int first = -1;
    int later = -2;
    int ring[2] = {0, 0};
    int ring_at_rest[2] = {1, 1};
    set_test_env("SR_REDUCE_MOTION", "off");
    nk_overlay_describe_controls(&controls, NULL, NK_UI_PAD_NEUTRAL);
    g_model.controls = controls.rows;
    g_model.control_count = controls.count;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(drawn_whole(build_small(), NK_OVERLAY_ID_RESUME, &first), "small: the menu opens on RESUME");
    for (int i = 0; i < 2; ++i) {
        CHECK(key(SDLK_DOWN), "small: down");
        for (int frame = 0; frame < 3; ++frame) (void)build_small();
    }
    CHECK(key(SDLK_RETURN), "small: enter");
    (void)build_small();
    CHECK(nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_CONTROLS, "small: Controls opens");
    CHECK(drawn_whole(build_small(), NK_OVERLAY_ID_CONTROLS_BACK, &first), "small: BACK is there at once");
    for (int i = 0; i < 12; ++i) {
        (void)key(SDLK_DOWN);
        (void)build_small();
    }
    CHECK(key(SDLK_ESCAPE), "small: esc");
    (void)build_small();
    CHECK(nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_MENU, "small: back in the menu");
    {
        const NkUiDrawList *list = build_small();
        CHECK(drawn_whole(list, NK_OVERLAY_ID_CONTROLS, &first),
              "small: the first picture shows the entry in focus");
        CHECK(edges_of(list, NK_OVERLAY_ID_CONTROLS, ring), "small: and its ring");
    }
    for (int frame = 0; frame < 20; ++frame) {   /* longer than the ring glides */
        SDL_DelayNS(15000000u);
        (void)build_small();
    }
    CHECK(edges_of(build_small(), NK_OVERLAY_ID_CONTROLS, ring_at_rest) &&
              ring[0] == ring_at_rest[0] && ring[1] == ring_at_rest[1],
          "small: the ring is around its entry at once");
    CHECK(drawn_whole(build_small(), NK_OVERLAY_ID_CONTROLS, &later) && first == later,
          "small: and shows it where it stays");
    nk_overlay_host_close(g_host);
    g_model = model;
    set_test_env("SR_REDUCE_MOTION", NULL);
}

static void test_menu_to_settings_and_back(void) {
    size_t card_pixels = 0;
    int x, y;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(nk_overlay_host_is_open(g_host), "open: the host is open");
    CHECK(settle(), "open: the menu draws");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE, "open: drawing chooses nothing");
    CHECK(g_model.logical_width == 1280.0f && g_model.logical_height == 800.0f,
          "open: the host fills in the logical size");
    for (y = 0; y < g_canvas.surface->h; y += 4) {
        for (x = 0; x < g_canvas.surface->w; x += 4) {
            if (pixel(&g_canvas, x, y) != NOTHING_RGBA) ++card_pixels;
        }
    }
    CHECK(card_pixels > 1000u, "open: the pages are drawn");
    CHECK(pixel(&g_canvas, 2, 2) == NOTHING_RGBA, "open: the corner shows the game");

    /* Down to Settings, then Enter: the settings page. */
    CHECK(key(SDLK_DOWN), "menu: a key press asks for a redraw");
    CHECK(settle(), "menu: draw after down");
    CHECK(key(SDLK_RETURN), "menu: enter");
    CHECK(settle(), "menu: draw after enter");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE, "menu: opening settings is a page change");
    /* Right on the focused scaling row picks the next mode. */
    g_model.scaling = NK_OVERLAY_SCALING_SHARP;
    CHECK(key(SDLK_RIGHT), "settings: right");
    CHECK(draw(), "settings: draw after right");
    CHECK(g_last.kind == NK_OVERLAY_ACT_SET_SCALING && g_last.value == NK_OVERLAY_SCALING_INTEGER,
          "settings: right picks Integer through the real key path");
    /* Esc goes back to the menu, then resumes from it. */
    CHECK(key(SDLK_ESCAPE), "settings: esc");
    CHECK(settle(), "settings: draw after esc");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE, "settings: esc goes back a page, not into the game");
    CHECK(key(SDLK_ESCAPE), "menu: esc");
    CHECK(draw(), "menu: draw after esc");
    CHECK(g_last.kind == NK_OVERLAY_ACT_RESUME, "menu: esc resumes");
    nk_overlay_host_close(g_host);
    CHECK(!nk_overlay_host_is_open(g_host), "close: the host is closed");
    CHECK(!key(SDLK_RETURN), "close: a closed host takes no input");
}

static void test_f1_resumes_and_queue_is_dropped(void) {
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "f1: draw");
    CHECK(key(SDLK_F1), "f1: press");
    /* Closed before the frame that would have taken it: the next pause must not see it. */
    nk_overlay_host_close(g_host);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "f1: the next pause draws");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE, "f1: a press queued before close does not resume the next pause");
    CHECK(key(SDLK_F1), "f1: press again");
    CHECK(draw(), "f1: draw");
    CHECK(g_last.kind == NK_OVERLAY_ACT_RESUME, "f1: resumes from the menu");
    nk_overlay_host_close(g_host);
    /* Audit 2026-11-17: the pause closes right after a page's first frame, whose controls
       were not laid out yet, so a move and Esc that arrive then are held for the laid-out
       graph. The next pause must not see them: it opens on its menu, not resumed. */
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(draw(), "held: the menu's first frame");
    CHECK(key(SDLK_DOWN) && key(SDLK_ESCAPE), "held: a move and Esc after the first frame");
    nk_overlay_host_close(g_host);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "held: the next pause draws");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE && nk_overlay_host_is_open(g_host),
          "held: input held at close does not resume the next pause");
    nk_overlay_host_close(g_host);
}

static uint32_t canvas_hash(const Canvas *canvas) {
    uint32_t hash = 2166136261u;
    for (int y = 0; y < canvas->surface->h; ++y) {
        for (int x = 0; x < canvas->surface->w; ++x) hash = (hash ^ pixel(canvas, x, y)) * 16777619u;
    }
    return hash;
}

/* A finger's tap at x, y in the 1280 x 800 window, as SDL reports it to a program that reads
   the mouse: the left button of the mouse named SDL_TOUCH_MOUSEID. */
static void tap(float x, float y) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.button.which = SDL_TOUCH_MOUSEID;
    e.button.button = SDL_BUTTON_LEFT;
    e.button.x = x;
    e.button.y = y;
    e.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
    e.button.down = true;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
    (void)draw();
    e.type = SDL_EVENT_MOUSE_BUTTON_UP;
    e.button.down = false;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
}

/* The prompt bar's pixels, the window's last rows. */
static uint32_t prompt_bar_hash(void) {
    uint32_t hash = 2166136261u;
    for (int y = g_canvas.surface->h - (int)NK_UI_PROMPT_BAR_HEIGHT; y < g_canvas.surface->h; ++y) {
        for (int x = 0; x < g_canvas.surface->w; ++x) hash = (hash ^ pixel(&g_canvas, x, y)) * 16777619u;
    }
    return hash;
}

/* #5924: with a finger alone the prompt bar has a button to tap, not keys that do nothing.
   Failing before: the bar kept its keys after a tap, and a tap on RESUME did nothing. */
static void test_touch_gets_buttons_to_tap(void) {
    const float bar_x = 1280.0f - NK_UI_GUTTER - 24.0f;   /* on the last action, Back or Resume */
    const float bar_y = 800.0f - NK_UI_PROMPT_BAR_HEIGHT / 2.0f;
    uint32_t keys, buttons;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "touch: the menu draws");
    keys = prompt_bar_hash();
    tap(2.0f, 2.0f);
    CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_NONE, "touch: a tap beside the menu chooses nothing");
    buttons = prompt_bar_hash();
    CHECK(buttons != keys, "touch: the keys give way to buttons");
    CHECK(key(SDLK_DOWN) && settle() && prompt_bar_hash() == keys, "touch: a key brings the keys back");
    CHECK(key(SDLK_RETURN) && settle() && g_last.kind == NK_OVERLAY_ACT_NONE, "touch: the settings page");
    tap(2.0f, 2.0f);
    CHECK(settle(), "touch: the settings page draws after a tap");
    tap(bar_x, bar_y);
    CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_NONE, "touch: a tapped Back goes back one page");
    tap(bar_x, bar_y);
    CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_RESUME, "touch: a tapped Resume resumes from the menu");
    nk_overlay_host_close(g_host);

    /* The menu over a running game (#5853) is built, not drawn: its Back to game takes a tap too. */
    {
        float density = 0.0f;
        NkOverlayActionKind kind = NK_OVERLAY_ACT_NONE;
        SDL_Event e;
        nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
        nk_overlay_host_opened_by_touch(g_host);
        g_model.running = true;
        for (int i = 0; i < 3; ++i)
            (void)nk_overlay_host_build(g_host, 1280, 800, 1.0f, 1.0f, &g_model, &g_last, &density);
        memset(&e, 0, sizeof(e));
        e.button.which = SDL_TOUCH_MOUSEID;
        e.button.button = SDL_BUTTON_LEFT;
        e.button.x = bar_x;
        e.button.y = bar_y;
        for (int up = 0; up < 2; ++up) {
            e.type = up ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN;
            e.button.down = !up;
            (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
            (void)nk_overlay_host_build(g_host, 1280, 800, 1.0f, 1.0f, &g_model, &g_last, &density);
        }
        for (int i = 0; i < 4 && kind == NK_OVERLAY_ACT_NONE; ++i) {
            (void)nk_overlay_host_build(g_host, 1280, 800, 1.0f, 1.0f, &g_model, &g_last, &density);
            kind = g_last.kind;
        }
        CHECK(kind == NK_OVERLAY_ACT_RESUME, "touch: a tapped Back to game leaves the menu over a running game");
        g_model.running = false;
        nk_overlay_host_close(g_host);
    }

    /* A pause the finger asked for has the buttons from its first page. */
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    nk_overlay_host_opened_by_touch(g_host);
    CHECK(settle() && prompt_bar_hash() == buttons, "touch: a menu opened by touch has no keys");
    tap(bar_x, bar_y);
    CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_RESUME, "touch: its Resume resumes");
    nk_overlay_host_close(g_host);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle() && prompt_bar_hash() == keys, "touch: the next pause starts afresh");
    nk_overlay_host_close(g_host);
}

static SDL_JoystickID attach_pad(const char *name, Uint16 vendor, Uint16 product);

static void right_stick(SDL_JoystickID id, Sint16 value) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    e.gaxis.which = id;
    e.gaxis.axis = SDL_GAMEPAD_AXIS_RIGHTY;
    e.gaxis.value = value;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, (uint32_t)id);
}

/* #5337: the right stick held while the game resumes and let go in the game, where a closed
   host hears nothing: the next pause's card, too tall for this window, stays at its top. */
static void test_a_stick_held_at_close_scrolls_no_later_pause(void) {
    uint32_t top;
    SDL_JoystickID id;
    SDL_Gamepad *pad;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the held stick: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    id = attach_pad("Overlay test pad", 0x045e, 0x0b12);
    pad = id ? SDL_OpenGamepad(id) : NULL;
    CHECK(pad != NULL, "stick: a virtual pad");
    CHECK(canvas_make(&g_canvas, 960, 300), "stick: a window too short for the card");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "stick: the first pause draws");
    top = canvas_hash(&g_canvas);
    right_stick(id, 32767);
    CHECK(settle() && canvas_hash(&g_canvas) != top, "stick: it scrolls the card");
    nk_overlay_host_close(g_host);
    right_stick(id, 0);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle() && canvas_hash(&g_canvas) == top,
          "stick: the next pause rests at the card's top");
    nk_overlay_host_close(g_host);
    if (pad != NULL) SDL_CloseGamepad(pad);
    if (id != 0) SDL_DetachVirtualJoystick(id);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

static bool render_reset(void) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_RENDER_DEVICE_RESET;
    return nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
}

/* SDL_EVENT_RENDER_DEVICE_RESET (a D3D device lost to a driver reset) loses every
   texture: the host resets its backend, so the next frame uploads its glyphs again,
   and it does so while the pages are closed too, before they are next drawn. The event
   is built here as SDL delivers it; a software renderer never sends one itself. */
static void test_render_device_reset_drops_the_textures(void) {
    NkUiSdlrStats before;
    NkUiSdlrStats stats;
    memset(&before, 0, sizeof(before));
    memset(&stats, 0, sizeof(stats));
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "device reset: draws");
    nk_ui_sdlr_get_stats(nk_overlay_host_backend(g_host), &before);
    CHECK(before.atlas_pages > 0u && before.atlas_uploads > 0u && before.device_resets == 0u,
          "device reset: the frame drew from an atlas");
    CHECK(render_reset(), "device reset: the pages must be drawn again");
    nk_ui_sdlr_get_stats(nk_overlay_host_backend(g_host), &stats);
    CHECK(stats.device_resets == 1u && stats.atlas_pages == 0u && stats.atlas_glyphs == 0u,
          "device reset: the backend dropped its textures");
    CHECK(draw(), "device reset: draw after the reset");
    nk_ui_sdlr_get_stats(nk_overlay_host_backend(g_host), &stats);
    CHECK(stats.atlas_pages > 0u && stats.atlas_uploads > before.atlas_uploads,
          "device reset: the glyphs are uploaded again");
    nk_overlay_host_close(g_host);
    (void)render_reset();
    nk_ui_sdlr_get_stats(nk_overlay_host_backend(g_host), &stats);
    CHECK(stats.device_resets == 2u && stats.atlas_pages == 0u,
          "device reset: a closed host resets its backend too");
}

static void test_pad_lost_and_resize(void) {
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_PAD_LOST, 0u);
    CHECK(settle(), "pad lost: draws");
    CHECK(!g_model.pad_connected, "pad lost: no pad is connected");
    /* Esc keeps the game paused: the menu, never the game. */
    CHECK(key(SDLK_ESCAPE), "pad lost: esc");
    CHECK(settle(), "pad lost: draw after esc");
    CHECK(g_last.kind == NK_OVERLAY_ACT_NONE, "pad lost: back goes to the menu");
    /* The window grows: a new renderer, and the host follows it. */
    CHECK(canvas_make(&g_canvas, 1920, 1200), "resize: a new canvas");
    CHECK(settle(), "resize: draws into the new renderer");
    CHECK(g_model.logical_width == 1920.0f, "resize: the logical size follows");
    CHECK(key(SDLK_ESCAPE), "resize: esc");
    CHECK(draw(), "resize: draw");
    CHECK(g_last.kind == NK_OVERLAY_ACT_RESUME, "resize: esc on the menu resumes");
    nk_overlay_host_close(g_host);
}

/* A virtual pad SDL tells apart by its USB IDs: 054c:0ce6 is a DualSense (Cross on the south
   button), 045e:0b12 an Xbox pad (A). 0 when SDL cannot attach one. */
static SDL_JoystickID attach_pad(const char *name, Uint16 vendor, Uint16 product) {
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = vendor;
    desc.product_id = product;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1u;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1u;
    desc.name = name;
    return SDL_AttachVirtualJoystick(&desc);
}

/* A pad event fed to the open menu, after the presenter has seen it: in_use is its pad in use. */
static bool pad_event(Uint32 type, SDL_JoystickID which, uint32_t in_use) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.gdevice.which = which;
    return nk_overlay_host_event(g_host, &e, in_use);
}

static void pad_press(SDL_JoystickID which, SDL_GamepadButton button, uint32_t in_use) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.which = which;
    e.gbutton.button = (Uint8)button;
    e.gbutton.down = true;
    (void)nk_overlay_host_event(g_host, &e, in_use);
    e.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.down = false;
    (void)nk_overlay_host_event(g_host, &e, in_use);
}

/* #4981: with a second controller connected, the pause menu's prompts follow the pad in use
   from its first frame, as the game's input hands it over, and a pad the game's input left
   closed never leads them. Failing before: the menu took the pads in SDL's order and the one
   listed last led, the DualSense in use drew the Xbox pad's letters, and a pad the game left
   closed drew the neutral dots. */
static void test_prompts_follow_the_pad_in_use(void) {
    SDL_JoystickID dualsense, xbox, remote;
    SDL_Gamepad *dualsense_pad, *xbox_pad;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the pad prompts: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    dualsense = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    dualsense_pad = dualsense ? SDL_OpenGamepad(dualsense) : NULL;
    CHECK(dualsense_pad != NULL && xbox != 0, "pads: two virtual pads");

    /* The DualSense in use, the Xbox pad connected but not opened by the game. */
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "pads: a pad the game left closed does not lead the prompts");
    CHECK(g_model.pad_connected, "pads: the pad in use is connected");
    nk_overlay_host_close(g_host);

    /* Both open, as the game opens every controller (#4982): the pad in use leads, whichever
       SDL lists last. */
    xbox_pad = xbox ? SDL_OpenGamepad(xbox) : NULL;
    CHECK(xbox_pad != NULL, "pads: the Xbox pad opens");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws with both open");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "pads: the DualSense in use leads with the Xbox pad open after it");
    nk_overlay_host_close(g_host);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)xbox);
    CHECK(settle(), "pads: draws with the Xbox pad in use");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "pads: the Xbox pad in use leads");

    /* A pad that arrives while the menu is open and that the game leaves closed. */
    remote = attach_pad("Overlay test pad left closed", 0x0000, 0x0000);
    if (remote != 0) {
        SDL_Event added;
        memset(&added, 0, sizeof(added));
        added.type = SDL_EVENT_GAMEPAD_ADDED;
        added.gdevice.which = remote;
        (void)nk_overlay_host_event(g_host, &added, (uint32_t)xbox);
        CHECK(settle(), "pads: draws after a closed pad arrives");
        CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
              "pads: a pad that arrives closed does not take the prompts");
        SDL_DetachVirtualJoystick(remote);
    } else {
        printf("overlay host: SKIP a pad that arrives closed: no third virtual pad: %s\n",
               SDL_GetError());
    }
    nk_overlay_host_close(g_host);

    /* A controller the game opens beside the pad in use while the menu is open (#4982): it
       counts as connected, and the prompts stay with the pad in use until the new pad is
       used. Failing before: the arrival led, and the DualSense in use drew the Xbox letters. */
    if (xbox_pad != NULL) SDL_CloseGamepad(xbox_pad);
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws before a controller arrives");
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    xbox_pad = xbox ? SDL_OpenGamepad(xbox) : NULL;
    CHECK(xbox_pad != NULL, "pads: the arriving Xbox pad opens");
    pad_event(SDL_EVENT_GAMEPAD_ADDED, xbox, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws after an open controller arrives");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "pads: a controller that arrives open beside the pad in use does not take the prompts");
    CHECK(g_model.pad_connected, "pads: a controller still connected after another arrives");
    pad_press(xbox, SDL_GAMEPAD_BUTTON_DPAD_DOWN, (uint32_t)xbox);
    CHECK(settle(), "pads: draws after the new controller's press");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "pads: the new controller's press gives it the prompts");
    pad_press(dualsense, SDL_GAMEPAD_BUTTON_DPAD_UP, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws after the DualSense's press");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "pads: the DualSense's press takes the prompts back");
    /* Unplugged, the pad not in use goes without changing them: the presenter closed it. */
    if (xbox_pad != NULL) SDL_CloseGamepad(xbox_pad);
    xbox_pad = NULL;
    pad_event(SDL_EVENT_GAMEPAD_REMOVED, xbox, (uint32_t)dualsense);
    CHECK(settle(), "pads: draws after the pad not in use goes");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "pads: the pad not in use goes without changing the prompts");
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    /* A controller the game takes as its pad in use as it arrives (as it takes one over a
       remote) leads at once. */
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    xbox_pad = xbox ? SDL_OpenGamepad(xbox) : NULL;
    pad_event(SDL_EVENT_GAMEPAD_ADDED, xbox, (uint32_t)xbox);
    CHECK(settle(), "pads: draws after the game takes the arriving controller");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "pads: a controller that arrives as the pad in use takes the prompts");
    nk_overlay_host_close(g_host);

    if (xbox_pad != NULL) SDL_CloseGamepad(xbox_pad);
    if (dualsense_pad != NULL) SDL_CloseGamepad(dualsense_pad);
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    if (dualsense != 0) SDL_DetachVirtualJoystick(dualsense);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #4312: the Controls page names the pad in use by its model, and numbers two of the same model
   while both are connected. Only SDL's family name and its IDs are known here. */
static void test_controls_names_and_numbers_the_pads(void) {
    SDL_JoystickID ids[2] = {0, 0};
    SDL_Gamepad *pads[2] = {NULL, NULL};
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the pad names: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    for (int i = 0; i < 2; ++i) {
        ids[i] = attach_pad("Wireless Controller", 0x054c, 0x0df2);
        pads[i] = ids[i] ? SDL_OpenGamepad(ids[i]) : NULL;
    }
    CHECK(pads[0] != NULL && pads[1] != NULL, "pad names: two virtual pads");
    /* SDL's built-in mapping can name the model itself; then that name is the one shown. */
    const char *reported = pads[0] ? SDL_GetGamepadName(pads[0]) : NULL;
    const char *model = nk_pad_model_name(reported, 0x054c, 0x0df2);
    char first[64], second[64];
    snprintf(first, sizeof first, "#1 %s", model);
    snprintf(second, sizeof second, "#2 %s", model);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)ids[0]);
    CHECK(settle() && g_model.controller_name[0] == '\0', "pad names: only the Controls page asks");
    CHECK(key(SDLK_DOWN), "pad names: down");
    CHECK(settle(), "pad names: draws the next entry");
    CHECK(key(SDLK_DOWN), "pad names: down again");
    CHECK(settle(), "pad names: draws the Controls entry");
    CHECK(key(SDLK_RETURN), "pad names: enter");
    CHECK(settle() && nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_CONTROLS,
          "pad names: Controls opens");
    pad_press(ids[1], SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, (uint32_t)ids[1]);
    CHECK(settle() && strcmp(g_model.controller_name, second) == 0, "pad names: the second pad has number 2");
    /* The menu over a running game (#5853) takes its frame from nk_overlay_host_build. */
    float density = 1.0f;
    g_model.controller_name[0] = '\0';
    CHECK(nk_overlay_host_build(g_host, 1280, 800, 1.0f, 1.0f, &g_model, &g_last, &density) != NULL &&
              strcmp(g_model.controller_name, second) == 0,
          "pad names: the menu over a running game has the name too");
    pad_press(ids[0], SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, (uint32_t)ids[0]);
    CHECK(settle() && strcmp(g_model.controller_name, first) == 0, "pad names: the first pad has number 1");
    if (pads[1] != NULL) SDL_CloseGamepad(pads[1]);
    if (ids[1] != 0) SDL_DetachVirtualJoystick(ids[1]);
    pad_event(SDL_EVENT_GAMEPAD_REMOVED, ids[1], (uint32_t)ids[0]);
    CHECK(settle() && strcmp(g_model.controller_name, model) == 0, "pad names: one pad alone has no number");
    /* The game's input opens a pad before the page hears that it came. */
    ids[1] = attach_pad("Wireless Controller", 0x054c, 0x0df2);
    pads[1] = ids[1] ? SDL_OpenGamepad(ids[1]) : NULL;
    pad_event(SDL_EVENT_GAMEPAD_ADDED, ids[1], (uint32_t)ids[0]);
    CHECK(settle() && strcmp(g_model.controller_name, first) == 0,
          "pad names: the pad that stayed is number 1 when the other comes back");
    pad_press(ids[1], SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, (uint32_t)ids[1]);
    CHECK(settle() && strcmp(g_model.controller_name, second) == 0, "pad names: the one that came back is number 2");
    if (pads[1] != NULL) SDL_CloseGamepad(pads[1]);
    if (ids[1] != 0) SDL_DetachVirtualJoystick(ids[1]);
    nk_overlay_host_close(g_host);
    if (pads[0] != NULL) SDL_CloseGamepad(pads[0]);
    if (ids[0] != 0) SDL_DetachVirtualJoystick(ids[0]);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #4312: Windows can list an Xbox pad a moment after the page asks. The page wakes once a second to ask
   again, and stops once it has the model. The synthetic list is empty twice (nk_ui_sdl_pad_name). */
static void test_controls_asks_again_for_an_xbox_model(void) {
    SDL_JoystickID id;
    SDL_Gamepad *pad;
    double at_s = 0.0;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the Xbox model: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    id = attach_pad("Xbox One Controller", 0x045e, 0x02ff);
    pad = id ? SDL_OpenGamepad(id) : NULL;
    CHECK(pad != NULL, "Xbox model: a virtual pad");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)id);
    CHECK(settle() && key(SDLK_DOWN) && settle() && key(SDLK_DOWN) && settle(), "Xbox model: the menu");
    const Uint64 before = SDL_GetTicksNS();   /* before the first ask: a stall only makes the wait longer */
    CHECK(key(SDLK_RETURN) && settle() && nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_CONTROLS,
          "Xbox model: Controls opens");
    /* On a stalled machine the opening frames can make these asks themselves, so wake only while the
       model is unknown. */
    for (int ask = 1; ask <= 2 && strcmp(g_model.controller_name, "Xbox One Controller") == 0; ++ask) {
        const double now_s = (double)SDL_GetTicksNS() / 1e9;
        CHECK(nk_overlay_host_next_wake(g_host, now_s, &at_s) && at_s <= now_s + 1.0,
              "Xbox model: the page asks again within a second");
        if (at_s > now_s && at_s <= now_s + 1.0) SDL_DelayNS((Uint64)((at_s - now_s) * 1e9) + 1000000u);
        CHECK(settle(), "Xbox model: draws");
    }
    CHECK(strcmp(g_model.controller_name, "Xbox Elite Series 2") == 0, "Xbox model: the page finds the model");
    CHECK(SDL_GetTicksNS() - before >= 2000000000u, "Xbox model: a second between two asks");
    CHECK(!nk_overlay_host_next_wake(g_host, (double)SDL_GetTicksNS() / 1e9, &at_s), "Xbox model: nothing left to ask");
    nk_overlay_host_close(g_host);
    if (pad != NULL) SDL_CloseGamepad(pad);
    if (id != 0) SDL_DetachVirtualJoystick(id);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #4981: the controller dialog hears each pad the game's input opens while it is up. That
   input takes a pad's arrival or loss before the overlay sees the event
   (poll_input_on_this_stack in src/rt/gpu_sdl3vk/sdl3vk.c): a pad plugged in is open when its
   added event comes, and when the pad in use goes, another one connected is opened in its place
   with no added event of its own. Failing before: after that loss the dialog said no controller
   was connected and the prompts named no pad's buttons, though the player held the pad the game
   took over. */
static void test_pad_lost_hears_the_pads_the_game_opens(void) {
    SDL_JoystickID dualsense, xbox;
    SDL_Gamepad *dualsense_pad, *xbox_pad;
    SDL_Event event;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the controller dialog's pads: no SDL gamepad subsystem: %s\n",
               SDL_GetError());
        return;
    }
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_PAD_LOST, 0u);
    CHECK(settle(), "dialog pads: draws");
    CHECK(!g_model.pad_connected, "dialog pads: no pad is connected");

    /* A pad plugged in while the dialog is up: the game's input opens it, then the dialog
       hears of it. */
    dualsense = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    dualsense_pad = dualsense ? SDL_OpenGamepad(dualsense) : NULL;
    CHECK(dualsense_pad != NULL, "dialog pads: a virtual pad is plugged in");
    memset(&event, 0, sizeof(event));
    event.type = SDL_EVENT_GAMEPAD_ADDED;
    event.gdevice.which = dualsense;
    CHECK(nk_overlay_host_event(g_host, &event, (uint32_t)dualsense),
          "dialog pads: the pad plugged in redraws the dialog");
    CHECK(settle(), "dialog pads: draws with the pad plugged in");
    CHECK(g_model.pad_connected, "dialog pads: the pad plugged in leaves the lost state");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "dialog pads: the prompts follow the pad plugged in");

    /* A second pad arrives, and the game's input leaves it closed: a controller is in use. */
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    CHECK(xbox != 0, "dialog pads: a second virtual pad");
    event.gdevice.which = xbox;
    CHECK(!nk_overlay_host_event(g_host, &event, (uint32_t)dualsense),
          "dialog pads: a pad left closed changes nothing");

    /* The pad in use goes. The game's input opens the Xbox pad in its place (pad_rescan)
       before the dialog hears of the loss. */
    if (dualsense_pad != NULL) SDL_CloseGamepad(dualsense_pad);
    if (dualsense != 0) SDL_DetachVirtualJoystick(dualsense);
    xbox_pad = xbox ? SDL_OpenGamepad(xbox) : NULL;
    CHECK(xbox_pad != NULL, "dialog pads: the game's input opens the Xbox pad");
    event.type = SDL_EVENT_GAMEPAD_REMOVED;
    event.gdevice.which = dualsense;
    CHECK(nk_overlay_host_event(g_host, &event, (uint32_t)xbox),
          "dialog pads: the loss redraws the dialog");
    CHECK(settle(), "dialog pads: draws after the pad in use goes");
    CHECK(g_model.pad_connected, "dialog pads: the pad the game took over counts as connected");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "dialog pads: the prompts follow the pad the game took over");
    nk_overlay_host_close(g_host);

    if (xbox_pad != NULL) SDL_CloseGamepad(xbox_pad);
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* What the launcher does for a pad event (player_ui_nk_note_gamepad): its input hears only
   of the pad it selects. */
static void launcher_note(NkUiSdlInput *launcher, Uint32 type, SDL_JoystickID id) {
    SDL_Event e;
    NkUiEvent ignored[8];
    memset(&e, 0, sizeof(e));
    e.type = type;
    e.gdevice.which = id;
    (void)nk_ui_sdl_input_translate(launcher, (const union SDL_Event *)&e,
                                    (double)SDL_GetTicksNS() / 1e9, ignored,
                                    sizeof(ignored) / sizeof(ignored[0]));
}

static void launcher_key(NkUiSdlInput *launcher, SDL_Keycode code) {
    SDL_Event e;
    NkUiEvent ignored[8];
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = code;
    e.key.down = true;
    (void)nk_ui_sdl_input_translate(launcher, (const union SDL_Event *)&e,
                                    (double)SDL_GetTicksNS() / 1e9, ignored,
                                    sizeof(ignored) / sizeof(ignored[0]));
}

/* Both pages' pad: the launcher's words and the pause table's. */
static bool both_name(const NkUiSdlInput *launcher, NkUiPadFamily family) {
    return nk_ui_input_pad_family(&launcher->input) == family &&
           nk_overlay_host_pad_family(g_host) == family;
}

/* #5091: with two pads connected, the pause Controls table names the pad the launcher's
   Controls page names. The launcher and the game each open one pad, the one they select,
   and the launcher's input hears of no other. `played` is that pad here and `other` stays
   closed until the game takes it in place of a lost one. Run both ways round, so the order
   SDL lists the pads in does not decide it. Failing before: the pause host registered the
   closed pad too, whose family SDL cannot tell, and named it as an unknown pad. */
static void check_one_pad_named(SDL_JoystickID played, NkUiPadFamily played_family,
                                SDL_JoystickID other, NkUiPadFamily other_family) {
    NkUiSdlInput launcher;
    SDL_Gamepad *open_pad = SDL_OpenGamepad(played);
    CHECK(open_pad != NULL, "one pad: the pad played with opens");
    nk_ui_sdl_input_init(&launcher);
    launcher_note(&launcher, SDL_EVENT_GAMEPAD_ADDED, played);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)played);
    CHECK(settle(), "one pad: the menu draws");
    CHECK(both_name(&launcher, played_family), "one pad: a new pause names the pad played with");
    launcher_key(&launcher, SDLK_DOWN);
    CHECK(key(SDLK_DOWN), "one pad: a key on the menu");
    CHECK(both_name(&launcher, played_family), "one pad: so do both after a key");
    CHECK(!pad_event(SDL_EVENT_GAMEPAD_ADDED, other, (uint32_t)played),
          "one pad: a pad left closed changes nothing");
    CHECK(both_name(&launcher, played_family),
          "one pad: a pad the game does not take is not named");
    /* The pad goes, and the launcher and the game each take the other, then report it. */
    SDL_CloseGamepad(open_pad);
    open_pad = SDL_OpenGamepad(other);
    CHECK(open_pad != NULL, "one pad: the other pad opens");
    launcher_note(&launcher, SDL_EVENT_GAMEPAD_REMOVED, played);
    launcher_note(&launcher, SDL_EVENT_GAMEPAD_ADDED, other);
    (void)pad_event(SDL_EVENT_GAMEPAD_REMOVED, played, (uint32_t)other);
    CHECK(both_name(&launcher, other_family), "one pad: both name the pad taken instead");
    CHECK(settle() && g_model.pad_connected, "one pad: and a pad is still connected");
    SDL_CloseGamepad(open_pad);
    (void)pad_event(SDL_EVENT_GAMEPAD_REMOVED, other, 0u);
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_NEUTRAL,
          "one pad: with none open, no family is named");
    CHECK(settle() && !g_model.pad_connected, "one pad: and none is connected");
    nk_overlay_host_close(g_host);
}

static void test_both_controls_pages_name_one_pad(void) {
    SDL_JoystickID xbox;
    SDL_JoystickID dualsense;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        CHECK(false, "one pad: the SDL gamepad subsystem starts");
        fprintf(stderr, "  %s\n", SDL_GetError());
        return;
    }
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    dualsense = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    CHECK(xbox != 0 && dualsense != 0, "one pad: two virtual pads attach");
    if (xbox != 0 && dualsense != 0) {
        check_one_pad_named(xbox, NK_UI_PAD_LETTERS_A_SOUTH, dualsense, NK_UI_PAD_SHAPES);
        check_one_pad_named(dualsense, NK_UI_PAD_SHAPES, xbox, NK_UI_PAD_LETTERS_A_SOUTH);
    }
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    if (dualsense != 0) SDL_DetachVirtualJoystick(dualsense);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

static bool pad_button(SDL_JoystickID id, SDL_GamepadButton button, bool down) {
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = down ? SDL_EVENT_GAMEPAD_BUTTON_DOWN : SDL_EVENT_GAMEPAD_BUTTON_UP;
    event.gbutton.which = id;
    event.gbutton.button = (Uint8)button;
    event.gbutton.down = down;
    return nk_overlay_host_event(g_host, &event, (uint32_t)id);
}

static bool mouse_button(float x, float y, bool touch, bool down) {
    SDL_Event event;
    memset(&event, 0, sizeof(event));
    event.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
    event.button.which = touch ? SDL_TOUCH_MOUSEID : 0;
    event.button.button = SDL_BUTTON_LEFT;
    event.button.down = down;
    event.button.clicks = 1;
    event.button.x = x;
    event.button.y = y;
    return nk_overlay_host_event(g_host, &event, 0u);
}

/* The menu's Resume, its first button: the first height at which a click in the middle resumes. */
static float resume_button_y(void) {
    float found = 0.0f;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    (void)settle();
    for (float y = 120.0f; y < 700.0f && found == 0.0f; y += 12.0f) {
        (void)mouse_button(640.0f, y, false, true);
        (void)draw();
        (void)mouse_button(640.0f, y, false, false);
        if (settle() && g_last.kind == NK_OVERLAY_ACT_RESUME) found = y + 6.0f;
    }
    nk_overlay_host_close(g_host);
    return found;
}

/* #6353: the pause menu closes under a held click and never hears it let go. The next pause's first
   click on Resume, without a move, counts. Failing before: the toolkit still held the button. */
static void test_first_click_after_a_held_one(void) {
    static const SDL_Keycode resume[] = { SDLK_ESCAPE, SDLK_F1 };
    const float y = resume_button_y();
    CHECK(y > 0.0f, "held click: the menu has a Resume to click");
    for (int row = 0; row < 8; ++row) {
        const bool touch = (row & 1) != 0;
        nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
        CHECK(settle(), "held click: the menu draws");
        (void)mouse_button(640.0f, y, touch, true);
        /* Half of the rows close the menu before a frame has seen the press. */
        if ((row & 4) != 0) CHECK(draw() && g_last.kind == NK_OVERLAY_ACT_NONE, "held click: no release, no choice");
        CHECK(key(resume[(row >> 1) & 1]) && settle() && g_last.kind == NK_OVERLAY_ACT_RESUME,
              "held click: the key resumes");
        nk_overlay_host_close(g_host);
        CHECK(!mouse_button(640.0f, y, touch, false), "held click: the game has the release");
        nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
        CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_NONE, "held click: the next pause stays open");
        (void)mouse_button(640.0f, y, touch, true);
        CHECK(draw() && g_last.kind == NK_OVERLAY_ACT_NONE, "held click: the press alone chooses nothing");
        (void)mouse_button(640.0f, y, touch, false);
        CHECK(settle() && g_last.kind == NK_OVERLAY_ACT_RESUME, "held click: the next pause's first click resumes");
        nk_overlay_host_close(g_host);
    }
}

/* The presenter's passes for `ms` (gui_pause_frame): 60 a second, and the page is drawn only when
   it is due or `input` came. Returns the frames drawn, and stops at an action. */
static unsigned presenter_passes(unsigned ms, bool input) {
    const Uint64 end = SDL_GetTicksNS() + (Uint64)ms * 1000000u;
    unsigned drawn = 0u;
    g_last.kind = NK_OVERLAY_ACT_NONE;
    do {
        if (nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9) || input) {
            input = false;
            if (draw()) ++drawn;
            if (g_last.kind != NK_OVERLAY_ACT_NONE) break;
        }
        SDL_DelayNS(16000000u);
    } while (SDL_GetTicksNS() < end);
    return drawn;
}

/* Opens the menu and its last row, the quit question. */
static void open_quit_question(void) {
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    (void)settle();
    for (int i = 0; i < 12; ++i) {
        (void)key(SDLK_DOWN);
        (void)settle();
    }
    (void)key(SDLK_RETURN);
    (void)presenter_passes(100u, true);
}

/* The quit question's buttons, as the pixels that change when the focus goes from one to the
   other: a point in the right one, which quits. */
static bool quit_button_point(float *x, float *y) {
    int left = g_canvas.surface->w, right = -1, top = g_canvas.surface->h, bottom = -1;
    const size_t bytes = (size_t)g_canvas.surface->w * (size_t)g_canvas.surface->h * sizeof(uint32_t);
    uint32_t *before = (uint32_t *)malloc(bytes);
    if (before == NULL) return false;
    (void)settle();
    for (int row = 0; row < g_canvas.surface->h; ++row)
        for (int col = 0; col < g_canvas.surface->w; ++col)
            before[row * g_canvas.surface->w + col] = pixel(&g_canvas, col, row);
    (void)key(SDLK_RIGHT);
    (void)settle();
    for (int row = 0; row < g_canvas.surface->h; ++row) {
        for (int col = 0; col < g_canvas.surface->w; ++col) {
            if (before[row * g_canvas.surface->w + col] == pixel(&g_canvas, col, row)) continue;
            if (col < left) left = col;
            if (col > right) right = col;
            if (row < top) top = row;
            if (row > bottom) bottom = row;
        }
    }
    free(before);
    *x = (float)(right - 24);
    *y = (float)(top + bottom) / 2.0f;
    return right - left > 100 && bottom - top < 120;
}

/* The question's first second is a second of the clock. The page is not drawn while nothing
   happens, and the first press after that second counts, whatever it comes from. */
static void test_the_quit_question_waits_by_the_clock(void) {
    enum { TOUCH, CLICK, KEYBOARD, CONTROLLER, KINDS };
    static const char *const names[KINDS] = {"touch", "a click", "keyboard", "controller"};
    SDL_JoystickID id = 0;
    SDL_Gamepad *pad = NULL;
    float x = 0.0f, y = 0.0f;
    char what[160];
    CHECK(canvas_make(&g_canvas, 1280, 800), "quit: a canvas");
    open_quit_question();
    CHECK(quit_button_point(&x, &y), "quit: the question's buttons are found");
    nk_overlay_host_close(g_host);
    if (SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        id = attach_pad("Overlay Pad", 0x045e, 0x028e);
        pad = id ? SDL_OpenGamepad(id) : NULL;
    }
    for (int kind = 0; kind < KINDS; ++kind) {
        if (kind == CONTROLLER && pad == NULL) {
            printf("SKIP quit question by controller: no virtual pad here\n");
            continue;
        }
        for (int late = 0; late <= 1; ++late) {
            const bool pointer = kind == TOUCH || kind == CLICK;
            unsigned idle;
            open_quit_question();
            if (!pointer) {
                /* The focus goes there at once, and the press comes when it is time. */
                if (kind == KEYBOARD) (void)key(SDLK_RIGHT);
                else {
                    (void)pad_button(id, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, true);
                    (void)pad_button(id, SDL_GAMEPAD_BUTTON_DPAD_RIGHT, false);
                }
                (void)presenter_passes(60u, true);
            }
            if (late) {
                (void)presenter_passes(1200u, false);
                idle = presenter_passes(kind == TOUCH ? 4000u : 1500u, false);
                snprintf(what, sizeof what, "quit: nothing is drawn while nobody does anything (%s)", names[kind]);
                CHECK(idle == 0u, what);
            }
            if (pointer) {
                (void)mouse_button(x, y, kind == TOUCH, true);
                (void)presenter_passes(40u, true);
                (void)mouse_button(x, y, kind == TOUCH, false);
            } else if (kind == KEYBOARD) {
                (void)key(SDLK_RETURN);
            } else {
                (void)pad_button(id, SDL_GAMEPAD_BUTTON_SOUTH, true);
                (void)pad_button(id, SDL_GAMEPAD_BUTTON_SOUTH, false);
            }
            (void)presenter_passes(150u, true);
            snprintf(what, sizeof what, late ? "quit: the first press after the second quits (%s)"
                                             : "quit: a press in the first second does not (%s)", names[kind]);
            CHECK((g_last.kind == NK_OVERLAY_ACT_QUIT) == (late != 0), what);
            nk_overlay_host_close(g_host);
        }
    }
    if (pad != NULL) SDL_CloseGamepad(pad);
    if (id != 0) SDL_DetachVirtualJoystick(id);
}

/* Whether the open page comes to rest and nothing makes it due again for longer than the 400 ms
   before a held direction repeats. */
static bool stays_at_rest(void) {
    Uint64 deadline;
    if (!settle()) return false;
    deadline = SDL_GetTicksNS() + 600000000u;
    while (SDL_GetTicksNS() < deadline) {
        if (nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9)) return false;
        SDL_DelayNS(4000000u);
    }
    return true;
}

/* #5042: a still menu has no next frame, so the pause loop waits for an event; a held direction's
   is its first repeat, 400 ms after the press, and there is none again once it is let go. */
static void test_next_wake(void) {
    SDL_Event e;
    double pressed_s, at_s = -1.0;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(nk_overlay_host_next_wake(g_host, 12.5, &at_s) && at_s == 12.5,
          "next wake: a page just opened is due now");
    CHECK(settle(), "next wake: draws");
    CHECK(!nk_overlay_host_next_wake(g_host, (double)SDL_GetTicksNS() / 1e9, &at_s),
          "next wake: a still menu waits for an event");
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = SDLK_DOWN;
    e.key.down = true;
    pressed_s = (double)SDL_GetTicksNS() / 1e9;
    CHECK(nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u) && settle(),
          "next wake: a direction is held");
    CHECK(nk_overlay_host_next_wake(g_host, (double)SDL_GetTicksNS() / 1e9, &at_s) &&
              at_s >= pressed_s + 0.4 && at_s < pressed_s + 1.4,
          "next wake: its first repeat");
    CHECK(!nk_overlay_host_due(g_host, at_s - 0.001) && nk_overlay_host_due(g_host, at_s),
          "next wake: due at that time and not before");
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, 0u);
    CHECK(settle() && !nk_overlay_host_next_wake(g_host, (double)SDL_GetTicksNS() / 1e9, &at_s),
          "next wake: none once it is let go");
    nk_overlay_host_close(g_host);
    CHECK(!nk_overlay_host_next_wake(g_host, 0.0, &at_s) &&
              !nk_overlay_host_next_wake(NULL, 0.0, &at_s),
          "next wake: none while closed");
}

/* #5408: a controller plugged in during the pause replaces the remote in use. The game's input
   opens the controller and closes the remote (pad_consider in src/rt/gpu_sdl3vk/sdl3vk.c), and
   the overlay hears only of the arrival. Failing before: the closed remote stayed listed, so
   after a key press the buttons were named for it, and what it held stayed held. */
static void test_controller_replaces_a_remote(void) {
    SDL_JoystickID remote, dualsense;
    SDL_Gamepad *remote_pad, *dualsense_pad;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the replaced remote: no SDL gamepad subsystem: %s\n",
               SDL_GetError());
        return;
    }
    remote = attach_pad("Overlay test remote", 0x0000, 0x0000);
    remote_pad = remote ? SDL_OpenGamepad(remote) : NULL;
    CHECK(remote_pad != NULL, "remote: a virtual remote");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)remote);
    CHECK(settle(), "remote: draws");
    CHECK(pad_button(remote, SDL_GAMEPAD_BUTTON_WEST, true), "remote: holds a button");
    CHECK(pad_button(remote, SDL_GAMEPAD_BUTTON_DPAD_DOWN, true), "remote: holds a direction");

    dualsense = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    dualsense_pad = dualsense ? SDL_OpenGamepad(dualsense) : NULL;
    CHECK(dualsense_pad != NULL, "remote: a controller is plugged in");
    if (remote_pad != NULL) SDL_CloseGamepad(remote_pad);
    (void)pad_event(SDL_EVENT_GAMEPAD_ADDED, dualsense, (uint32_t)dualsense);
    CHECK(stays_at_rest(), "remote: the direction it held stops repeating");
    CHECK(pad_button(dualsense, SDL_GAMEPAD_BUTTON_WEST, true),
          "remote: a button it held can be pressed on the controller");
    (void)pad_button(dualsense, SDL_GAMEPAD_BUTTON_WEST, false);
    CHECK(key(SDLK_DOWN) && settle(), "remote: a key press");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "remote: after a key the buttons are named for the controller");

    /* The controller goes, and the game's input opens the remote again (pad_rescan). */
    (void)pad_button(dualsense, SDL_GAMEPAD_BUTTON_WEST, true);
    (void)pad_button(dualsense, SDL_GAMEPAD_BUTTON_WEST, false);
    if (dualsense_pad != NULL) SDL_CloseGamepad(dualsense_pad);
    if (dualsense != 0) SDL_DetachVirtualJoystick(dualsense);
    remote_pad = remote ? SDL_OpenGamepad(remote) : NULL;
    CHECK(remote_pad != NULL, "remote: the game's input opens the remote again");
    (void)pad_event(SDL_EVENT_GAMEPAD_REMOVED, dualsense, (uint32_t)remote);
    CHECK(settle(), "remote: draws after the controller goes");
    CHECK(g_model.pad_connected, "remote: opened again, it counts as connected");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "remote: opened again, its buttons are named");
    nk_overlay_host_close(g_host);

    if (remote_pad != NULL) SDL_CloseGamepad(remote_pad);
    if (remote != 0) SDL_DetachVirtualJoystick(remote);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #5408: SDL can queue a press and a stick push of the remote behind the arrival of the
   controller that replaces it. The game's input has closed the remote by the time they come here,
   and no release follows. Failing before: the menu went on moving, the button counted as held,
   and the buttons were named for the remote. */
static void test_a_replaced_remote_is_not_heard(void) {
    SDL_JoystickID remote, dualsense;
    SDL_Gamepad *remote_pad, *dualsense_pad;
    SDL_Event push;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the late presses: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    remote = attach_pad("Overlay test remote", 0x0000, 0x0000);
    remote_pad = remote ? SDL_OpenGamepad(remote) : NULL;
    CHECK(remote_pad != NULL, "late: a virtual remote");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)remote);
    CHECK(settle(), "late: draws");
    dualsense = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    dualsense_pad = dualsense ? SDL_OpenGamepad(dualsense) : NULL;
    CHECK(dualsense_pad != NULL, "late: a controller is plugged in");
    if (remote_pad != NULL) SDL_CloseGamepad(remote_pad);
    (void)pad_event(SDL_EVENT_GAMEPAD_ADDED, dualsense, (uint32_t)dualsense);

    CHECK(!pad_button(remote, SDL_GAMEPAD_BUTTON_DPAD_DOWN, true),
          "late: a direction pressed on the remote changes nothing");
    CHECK(!pad_button(remote, SDL_GAMEPAD_BUTTON_WEST, true), "late: nor does a button");
    memset(&push, 0, sizeof(push));
    push.type = SDL_EVENT_GAMEPAD_AXIS_MOTION;
    push.gaxis.which = remote;
    push.gaxis.axis = SDL_GAMEPAD_AXIS_LEFTY;
    push.gaxis.value = 32767;
    CHECK(!nk_overlay_host_event(g_host, &push, (uint32_t)dualsense), "late: nor does its stick");
    CHECK(stays_at_rest(), "late: the menu does not move");
    CHECK(nk_overlay_host_pad_family(g_host) == NK_UI_PAD_SHAPES,
          "late: the buttons are named for the controller");
    CHECK(pad_button(dualsense, SDL_GAMEPAD_BUTTON_WEST, true),
          "late: the button can be pressed on the controller");
    nk_overlay_host_close(g_host);

    if (dualsense_pad != NULL) SDL_CloseGamepad(dualsense_pad);
    if (dualsense != 0) SDL_DetachVirtualJoystick(dualsense);
    if (remote != 0) SDL_DetachVirtualJoystick(remote);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #4982 beside the one-pad rule of #5091: with several controllers open, the pages name the pad
   in use after a key press, and the one that takes over once the pad in use has gone. Failing
   before: they named the pad listed last. */
static void test_the_pad_in_use_is_named_without_a_press(void) {
    SDL_JoystickID a, b, c;
    SDL_Gamepad *pa, *pb, *pc;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the pad in use: no SDL gamepad subsystem: %s\n", SDL_GetError());
        return;
    }
    a = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    b = attach_pad("Overlay test DualSense", 0x054c, 0x0ce6);
    pa = SDL_OpenGamepad(a);
    pb = SDL_OpenGamepad(b);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)b);
    pad_press(a, SDL_GAMEPAD_BUTTON_DPAD_DOWN, (uint32_t)a);
    {
        SDL_Event e;
        memset(&e, 0, sizeof(e));
        e.type = SDL_EVENT_KEY_DOWN;
        e.key.key = SDLK_DOWN;
        e.key.down = true;
        (void)nk_overlay_host_event(g_host, &e, (uint32_t)a);
    }
    CHECK(settle() && nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "in use: after a key the pad pressed last is named");
    nk_overlay_host_close(g_host);
    c = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    pc = SDL_OpenGamepad(c);
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)c);
    SDL_CloseGamepad(pc);
    SDL_DetachVirtualJoystick(c);
    (void)pad_event(SDL_EVENT_GAMEPAD_REMOVED, c, (uint32_t)a);
    CHECK(settle() && nk_overlay_host_pad_family(g_host) == NK_UI_PAD_LETTERS_A_SOUTH,
          "in use: the pad that takes over from a lost one is named");
    nk_overlay_host_close(g_host);
    SDL_CloseGamepad(pa);
    SDL_CloseGamepad(pb);
    SDL_DetachVirtualJoystick(a);
    SDL_DetachVirtualJoystick(b);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

/* #4621: the pause pages on a handheld (a 1920x1080 window at display scale 2.625, as on a
   1080p Android handheld at 420 dpi, or at 2) and a 4K window at display scale 2 are composed
   on a canvas the GPU scales up, not at the window's size: fewer pixels composed per changed
   menu frame, with the window's own layout. A window at display scale 1 keeps its own size.
   Each case draws the menu as the pause presenter does (the pages on a transparent layer the
   GPU puts over the base, gui_pause_compose), moves the highlight down and draws again, at the window's size
   (as before #4621) and on the canvas, checks the highlight moved, and prints both frames'
   time; the checks are on pixels and layout sizes, which do not depend on the machine.
   Failing-before: composed at the window's size, every case at a display scale above 1
   composes at least twice the pixels the checks allow. Round 2: a 1920x1440 window at display
   scale 2 is 720 layout units high, the pages' breakpoint, and a 1920x1438 one 719: on the
   canvas the pages are laid out for exactly the window's logical size, on both sides of it.
   Failing-before: the canvas, its sides rounded, made the first 719.7 units high, so Settings
   took its compact layout (#4621 review). */
typedef struct {
    int frame_x0, frame_y0, frame_x1, frame_y1;   /* the box the pages drew in, base excluded */
    double changed_ms;                            /* one changed menu frame: base, pages, flush */
    float logical_w, logical_h;                   /* the layout size the pages were given */
    long long moved_pixels;                       /* pixels the highlight's move changed */
    bool kept;                                    /* that frame left the rest of the image alone */
    long long unlike_whole;                       /* pixels in which it differs from a whole draw */
} CanvasFrame;

/* layout: the canvas nk_overlay_canvas_for picked, passed to the host as the presenter passes
   it; NULL at the window's own size. */
static bool canvas_frame(int w, int h, float display_scale, float share,
                         const NkOverlayCanvas *layout, CanvasFrame *out) {
    Canvas canvas = {NULL, NULL};
    NkOverlayModel model;
    NkOverlayAction action;
    Canvas whole = {NULL, NULL};
    SDL_Surface *before = NULL;
    uint32_t *mark = NULL;
    Uint64 t0;
    int warm = 0;
    bool ok = canvas_make(&canvas, w, h);
    memset(&model, 0, sizeof(model));
    model.title_name = "Overlay Host Fixture";
    model.disc_id = "TEST00001";
    out->changed_ms = 0.0;
    out->moved_pixels = 0;
    out->kept = false;
    out->unlike_whole = 0;
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    /* The frames that lay the page out and fill the glyph atlas, until nothing is due: the page
       can then be navigated (it moves focus by the rectangles of the frame before). Then the
       highlight moves down, and that changed frame is the one measured. As in gui_pause_compose
       (#5041), the host keeps the image between frames and draws again only what changed; the
       GPU composites it over the frozen base. A mark in the empty top left corner shows it: the
       changed frame must leave it. The same page is then drawn whole on a new image, and must
       have the same pixels. */
    for (int i = 0; ok && i < 2; ++i) {
        const bool changed = i == 1;
        if (changed) {
            before = SDL_DuplicateSurface(canvas.surface);
            ok = before != NULL && key(SDLK_DOWN);
            if (!ok) break;
            mark = (uint32_t *)canvas.surface->pixels;
            *mark = UINT32_MAX;
        }
        do {
            t0 = SDL_GetTicksNS();
            ok = nk_overlay_host_draw(g_host, canvas.renderer, display_scale, display_scale * share,
                                      layout, &model, &action) &&
                 SDL_RenderPresent(canvas.renderer);
            out->changed_ms = (double)(SDL_GetTicksNS() - t0) / 1e6;
        } while (ok && !changed && ++warm < 8 &&
                 nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9));
    }
    if (ok) {
        out->kept = *mark == UINT32_MAX;
        *mark = 0u;
        /* The host lets go of its renderer, as for a resized window, and draws all of it. */
        nk_overlay_host_unbind(g_host);
        ok = canvas_new(&whole, w, h) &&
             nk_overlay_host_draw(g_host, whole.renderer, display_scale, display_scale * share,
                                  layout, &model, &action) &&
             SDL_RenderPresent(whole.renderer);
    }
    nk_overlay_host_close(g_host);
    out->logical_w = model.logical_width;
    out->logical_h = model.logical_height;
    out->frame_x0 = w;
    out->frame_y0 = h;
    out->frame_x1 = -1;
    out->frame_y1 = -1;
    for (int y = 0; ok && y < h; ++y) {
        const uint8_t *was = (const uint8_t *)before->pixels + (size_t)y * (size_t)before->pitch;
        const uint8_t *now = (const uint8_t *)canvas.surface->pixels +
                             (size_t)y * (size_t)canvas.surface->pitch;
        if (memcmp(was, now, (size_t)w * 4u) != 0) {
            for (int x = 0; x < w; ++x) {
                out->moved_pixels += memcmp(was + x * 4, now + x * 4, 4) != 0;
            }
        }
        for (int x = 0; x < w; ++x) {
            out->unlike_whole += pixel(&canvas, x, y) != pixel(&whole, x, y);
            if (pixel(&canvas, x, y) == 0u) continue;
            if (x < out->frame_x0) out->frame_x0 = x;
            if (y < out->frame_y0) out->frame_y0 = y;
            if (x > out->frame_x1) out->frame_x1 = x;
            if (y > out->frame_y1) out->frame_y1 = y;
        }
    }
    if (before) SDL_DestroySurface(before);
    canvas_free(&whole);
    canvas_free(&canvas);
    return ok && warm < 8 && out->frame_x1 >= out->frame_x0;
}

static void test_canvas_composes_fewer_pixels(void) {
    static const struct {
        int w, h;
        float scale;
        int canvas_w, canvas_h;   /* what the canvas must be */
    } cases[] = {
        {1920, 1080, 2.625f, 1280, 720},
        {1920, 1080, 2.0f, 1280, 720},
        {3840, 2160, 2.0f, 1920, 1080},
        {1920, 1080, 1.0f, 1920, 1080},   /* one pixel per layout unit: its own size */
        {3840, 2160, 1.0f, 3840, 2160},
        {1920, 1440, 2.0f, 1109, 832},    /* 720 units high: the regular Settings layout */
        {1920, 1438, 2.0f, 1110, 831},    /* 719 units high: the compact one */
    };
    set_test_env("SR_REDUCE_MOTION", "on");   /* a move is one changed frame, not an ease */
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        const int w = cases[i].w, h = cases[i].h;
        const float scale = cases[i].scale;
        const NkOverlayCanvas canvas = nk_overlay_canvas_for(w, h, scale);
        const long long window_px = (long long)w * h;
        const long long canvas_px = (long long)canvas.w * canvas.h;
        CanvasFrame full, small;
        char what[160];
        snprintf(what, sizeof(what), "%dx%d at display scale %.3g", w, h, (double)scale);
        if (canvas.w != cases[i].canvas_w || canvas.h != cases[i].canvas_h) {
            CHECK(false, "canvas: the image has the size the case wants");
            fprintf(stderr, "  (%s: %dx%d, want %dx%d)\n", what, canvas.w, canvas.h,
                    cases[i].canvas_w, cases[i].canvas_h);
        }
        if (scale > 1.0f && canvas_px * 2 > window_px) {
            CHECK(false, "canvas: at a display scale above 1, at most half the window's pixels");
            fprintf(stderr, "  (%s: %lld of %lld)\n", what, canvas_px, window_px);
        }
        CHECK(canvas.display_scale >= 1.0f && canvas.display_scale <= scale,
              "canvas: never below one pixel per layout unit, never above the window's density");
        /* Its sides are rounded up: at its density it holds the window's whole layout. */
        if ((float)canvas.w / canvas.display_scale < canvas.logical_w - 0.01f ||
            (float)canvas.h / canvas.display_scale < canvas.logical_h - 0.01f) {
            CHECK(false, "canvas: the image holds the window's whole layout");
            fprintf(stderr, "  (%s: %dx%d at %.4f holds %.3fx%.3f of %.3fx%.3f)\n", what, canvas.w,
                    canvas.h, (double)canvas.display_scale,
                    (double)((float)canvas.w / canvas.display_scale),
                    (double)((float)canvas.h / canvas.display_scale), (double)canvas.logical_w,
                    (double)canvas.logical_h);
        }
        if (!canvas_frame(w, h, scale, 1.0f, NULL, &full) ||
            !canvas_frame(canvas.w, canvas.h, canvas.display_scale, canvas.share, &canvas,
                          &small)) {
            CHECK(false, "canvas: the menu draws at the window's size and on the canvas");
            fprintf(stderr, "  (%s)\n", what);
            continue;
        }
        if (full.moved_pixels == 0 || small.moved_pixels == 0) {
            CHECK(false, "canvas: Down moves the highlight on the frame measured");
            fprintf(stderr, "  (%s: %lld pixels changed at the window's size, %lld on the "
                            "canvas)\n", what, full.moved_pixels, small.moved_pixels);
        }
        if (!full.kept || !small.kept) {
            CHECK(false, "canvas: moving the highlight draws only what it changed (#5041)");
        }
        if (full.unlike_whole != 0 || small.unlike_whole != 0) {
            CHECK(false, "canvas: a changed frame has the pixels of a whole draw (#5041)");
            fprintf(stderr, "  (%s: %lld pixels differ at the window's size, %lld on the "
                            "canvas)\n", what, full.unlike_whole, small.unlike_whole);
        }
        /* The window's layout: exactly its logical size, so every breakpoint falls the same
           way, and the pages where they are in the window, scaled (within two canvas pixels
           for the rounding of each edge). */
        if (small.logical_w != full.logical_w || small.logical_h != full.logical_h ||
            SDL_abs((int)((float)full.frame_x0 * canvas.share + 0.5f) - small.frame_x0) > 2 ||
            SDL_abs((int)((float)full.frame_y0 * canvas.share + 0.5f) - small.frame_y0) > 2 ||
            SDL_abs((int)((float)full.frame_x1 * canvas.share + 0.5f) - small.frame_x1) > 2 ||
            SDL_abs((int)((float)full.frame_y1 * canvas.share + 0.5f) - small.frame_y1) > 2) {
            CHECK(false, "canvas: the window's layout, scaled");
            fprintf(stderr, "  (%s: logical %.3fx%.3f vs %.3fx%.3f; pages %d,%d-%d,%d vs "
                            "%d,%d-%d,%d on the canvas)\n", what, (double)small.logical_w,
                    (double)small.logical_h, (double)full.logical_w, (double)full.logical_h,
                    full.frame_x0, full.frame_y0, full.frame_x1, full.frame_y1, small.frame_x0,
                    small.frame_y0, small.frame_x1, small.frame_y1);
        }
        /* The upload sizes are the composed images' bytes, calculated, not a measured transfer. */
        printf("overlay canvas: %s: a changed menu frame composes %lld pixels (%.2f ms) on a "
               "%dx%d canvas, %lld pixels (%.2f ms) at the window's size; it would upload %lld "
               "bytes, %lld before (calculated from the sizes)\n", what, canvas_px,
               small.changed_ms, canvas.w, canvas.h, window_px, full.changed_ms, canvas_px * 4,
               window_px * 4);
    }
    set_test_env("SR_REDUCE_MOTION", NULL);
}

/* NULL removes the variable. */
static void set_test_env(const char *name, const char *value) {
#ifdef _WIN32
    (void)_putenv_s(name, value != NULL ? value : "");
#else
    if (value != NULL) {
        (void)setenv(name, value, 1);
    } else {
        (void)unsetenv(name);
    }
#endif
}

/* At 1:1 a straight edge of the focused button has a four-pixel white band
   between two black keylines. Look for a long run, independent of menu position. */
static bool has_high_contrast_ring(void) {
    for (int y = 0; y + 8 <= g_canvas.surface->h; ++y) {
        int run = 0;
        for (int x = 0; x < g_canvas.surface->w; ++x) {
            int i = 0;
            for (; i < 8; ++i) {
                uint32_t expected = i >= 2 && i < 6 ? 0xFFFFFFFFu : 0x000000FFu;
                if (pixel(&g_canvas, x, y + i) != expected) break;
            }
            run = i == 8 ? run + 1 : 0;
            if (run >= 32) return true;
        }
    }
    return false;
}

static void test_high_contrast_focus(void) {
    set_test_env("SR_HIGH_CONTRAST_FOCUS", "on");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "high contrast: menu draws");
    CHECK(has_high_contrast_ring(), "high contrast on: white ring between black keylines");
    set_test_env("SR_HIGH_CONTRAST_FOCUS", "off");
    CHECK(settle(), "high contrast: menu redraws");
    CHECK(!has_high_contrast_ring(), "high contrast off: no black and white ring");
    set_test_env("SR_HIGH_CONTRAST_FOCUS", "system");
    CHECK(settle(), "high contrast: automatic redraws");
    CHECK(has_high_contrast_ring() == nk_platform_high_contrast(),
          "high contrast automatic: ring follows the system");
    nk_overlay_host_close(g_host);
    set_test_env("SR_HIGH_CONTRAST_FOCUS", NULL);
}

/* One press and release of a pad's button, with a frame laid out for each. */
static bool pad_press_drawn(SDL_JoystickID id, SDL_GamepadButton which) {
    SDL_Event e;
    memset(&e, 0, sizeof(e));
    e.type = SDL_EVENT_GAMEPAD_BUTTON_DOWN;
    e.gbutton.which = id;
    e.gbutton.button = (Uint8)which;
    e.gbutton.down = true;
    if (!nk_overlay_host_event(g_host, (const union SDL_Event *)&e, (uint32_t)id) || !draw()) return false;
    e.type = SDL_EVENT_GAMEPAD_BUTTON_UP;
    e.gbutton.down = false;
    (void)nk_overlay_host_event(g_host, (const union SDL_Event *)&e, (uint32_t)id);
    return true;
}

/* #2576: the in-game menu follows the launcher's confirm button (SR_CONFIRM_BUTTON): with east
   the menu's Resume, focused as it opens, answers the east button, south goes back, and the
   prompts name the two the other way round. A run without the variable confirms with south. */
static void test_confirm_button_follows_the_player(void) {
    SDL_JoystickID xbox;
    SDL_Gamepad *pad;
    uint32_t south_menu;
    if (!SDL_InitSubSystem(SDL_INIT_GAMEPAD)) {
        printf("overlay host: SKIP the confirm button: no SDL gamepad subsystem: %s\n",
               SDL_GetError());
        return;
    }
    set_test_env("SR_REDUCE_MOTION", "on");
    xbox = attach_pad("Overlay test Xbox pad", 0x045e, 0x0b12);
    pad = xbox ? SDL_OpenGamepad(xbox) : NULL;
    CHECK(pad != NULL, "confirm: a virtual pad");

    set_test_env("SR_CONFIRM_BUTTON", NULL);
    CHECK(!nk_overlay_confirm_east(), "confirm: south without the variable");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)xbox);
    CHECK(settle() && settle(), "confirm: draws");
    south_menu = canvas_hash(&g_canvas);
    CHECK(pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_DPAD_DOWN) &&
              pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_SOUTH) && settle(), "confirm: south opens Settings");
    CHECK(nk_overlay_host_screen(g_host) != NK_OVERLAY_SCREEN_MENU, "confirm: south confirms");
    CHECK(pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_EAST) && settle() &&
              nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_MENU, "confirm: east goes back");
    nk_overlay_host_close(g_host);

    set_test_env("SR_CONFIRM_BUTTON", "east");
    CHECK(nk_overlay_confirm_east(), "confirm: the player's choice");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, (uint32_t)xbox);
    CHECK(settle() && settle(), "confirm: draws with east");
    CHECK(canvas_hash(&g_canvas) != south_menu, "confirm: the prompts name the other button");
    CHECK(pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_DPAD_DOWN) &&
              pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_EAST) && settle(), "confirm: east opens Settings");
    CHECK(nk_overlay_host_screen(g_host) != NK_OVERLAY_SCREEN_MENU, "confirm: east confirms");
    CHECK(pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_SOUTH) && settle() &&
              nk_overlay_host_screen(g_host) == NK_OVERLAY_SCREEN_MENU, "confirm: south goes back");
    CHECK(pad_press_drawn(xbox, SDL_GAMEPAD_BUTTON_SOUTH) && g_last.kind == NK_OVERLAY_ACT_RESUME,
          "confirm: and from the menu into the game");
    CHECK(key(SDLK_ESCAPE) && draw() && g_last.kind == NK_OVERLAY_ACT_RESUME,
          "confirm: Esc still goes back");
    nk_overlay_host_close(g_host);

    set_test_env("SR_CONFIRM_BUTTON", "sideways");
    CHECK(!nk_overlay_confirm_east(), "confirm: an unknown word is south");
    set_test_env("SR_CONFIRM_BUTTON", NULL);
    set_test_env("SR_REDUCE_MOTION", NULL);
    if (pad != NULL) SDL_CloseGamepad(pad);
    if (xbox != 0) SDL_DetachVirtualJoystick(xbox);
    SDL_QuitSubSystem(SDL_INIT_GAMEPAD);
}

static void set_reduce_motion(const char *value) { set_test_env("SR_REDUCE_MOTION", value); }

/* The pages ease or cut as the player chose (SR_REDUCE_MOTION, which the launcher
   exports): with motion a focus move eases, and the host keeps drawing until it ends;
   under Reduce motion the move is a cut and nothing is left to draw. */
static void test_reduce_motion_follows_the_player(void) {
    CHECK(nk_overlay_system_choice("on", false), "reduce motion: on cuts");
    CHECK(!nk_overlay_system_choice("off", true), "reduce motion: off eases");
    CHECK(nk_overlay_system_choice("system", true) && !nk_overlay_system_choice("system", false),
          "reduce motion: system follows the system's setting");
    CHECK(!nk_overlay_system_choice(NULL, false) && nk_overlay_system_choice(NULL, true) &&
              nk_overlay_system_choice("", true) && !nk_overlay_system_choice("bogus", false),
          "reduce motion: a run started by hand, or an unknown value, follows the system");

    set_reduce_motion("off");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "reduce motion off: draws");
    CHECK(settle(), "reduce motion off: settles");
    CHECK(key(SDLK_DOWN), "reduce motion off: a focus move");
    CHECK(draw(), "reduce motion off: draws the move");
    CHECK(nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9),
          "reduce motion off: the focus ring eases, so the host draws again");
    nk_overlay_host_close(g_host);

    set_reduce_motion("on");
    nk_overlay_host_open(g_host, NK_OVERLAY_OPEN_USER, 0u);
    CHECK(settle(), "reduce motion on: draws");
    CHECK(settle(), "reduce motion on: settles");
    CHECK(key(SDLK_DOWN), "reduce motion on: a focus move");
    CHECK(draw(), "reduce motion on: draws the move");
    CHECK(!nk_overlay_host_due(g_host, (double)SDL_GetTicksNS() / 1e9),
          "reduce motion on: the move is a cut, with nothing left to draw");
    nk_overlay_host_close(g_host);
    set_reduce_motion(NULL);
}

/* Copies `relative` from `root` into `folder`, making its folders on the way (SDL's file calls
   take UTF-8 paths on every host). */
static bool copy_font(const char *root, const char *folder, const char *relative) {
    char from[1024], to[1024];
    char *slash;
    void *data;
    size_t size = 0u;
    bool saved;
    if (snprintf(from, sizeof(from), "%s/%s", root, relative) >= (int)sizeof(from) ||
        snprintf(to, sizeof(to), "%s/%s", folder, relative) >= (int)sizeof(to)) {
        return false;
    }
    slash = strrchr(to, '/');
    if (slash == NULL) return false;
    *slash = '\0';
    if (!SDL_CreateDirectory(to)) return false;
    *slash = '/';
    data = SDL_LoadFile(from, &size);
    if (data == NULL) return false;
    saved = SDL_SaveFile(to, data, size);
    SDL_free(data);
    return saved;
}

/* After the folder it is given, the host looks for a face in SDL's base path (this executable's
   folder) and the working directory. The font fixtures run from the executable's own folder,
   which the make target keeps apart from the build folder, where `make player` stages the fonts
   beside the player: a copy in either fallback would let the host load the face and the check
   pass, or fail, for the wrong reason. False, after a failed CHECK naming `label`'s copy, when
   the folder holds a face or cannot become the working directory. */
static const char *fontless_exe_folder(const char *label) {
    const char *base = SDL_GetBasePath();
    char probe[1200];
    if (base == NULL || base[0] == '\0') {
        CHECK(false, "font fixture: SDL knows this executable's folder");
        fprintf(stderr, "  (%s)\n", label);
        return NULL;
    }
    for (int font = 0; font < NK_UI_FONT_COUNT; ++font) {
        if (snprintf(probe, sizeof(probe), "%s%s", base, nk_ui_font_path(font)) >=
                (int)sizeof(probe) ||
            SDL_GetPathInfo(probe, NULL)) {
            CHECK(false, "font fixture: the executable's folder holds no UI font to fall back to");
            fprintf(stderr, "  (%s: %s)\n", label, probe);
            return NULL;
        }
    }
    return base;
}

static bool enter_fontless_exe_folder(const char *label) {
    const char *base = fontless_exe_folder(label);
    if (base == NULL) return false;
    if (test_chdir(base) != 0) {
        CHECK(false, "font fixture: the executable's folder becomes the working directory");
        fprintf(stderr, "  (%s)\n", label);
        return false;
    }
    return true;
}

/* Audit 2026-11-17: the player's folder may sit under a name outside the ANSI code page (a
   user name in Japanese, say). SDL's base path and the launcher's SR_UI_ROOT are UTF-8, so the
   host finds the fonts there, from an executable folder and a working directory that have none. */
static void test_fonts_from_a_utf8_folder(const char *root) {
    static const char leaf[] = "overlay-host-fonts-\xE6\x97\xA5\xE6\x9C\xAC-\xC3\xBC";
    const char *build = SR_SELFTEST_BUILD_ROOT;
    bool absolute = build[0] == '/' || build[0] == '\\' || (build[0] != '\0' && build[1] == ':');
    char *cwd = SDL_GetCurrentDirectory();
    char saved[1024];
    char folder[1024];
    char build_abs[1024];
    char error[256];
    NkOverlayHost *host;
    bool copied = true;
    if (cwd == NULL || test_getcwd(saved, (int)sizeof(saved)) == NULL) {
        CHECK(false, "utf-8 fonts: the working directory is known");
        SDL_free(cwd);
        return;
    }
    if (snprintf(build_abs, sizeof(build_abs), "%s%s", absolute ? "" : cwd, build) >=
            (int)sizeof(build_abs) ||
        snprintf(folder, sizeof(folder), "%s/%s", build_abs, leaf) >= (int)sizeof(folder)) {
        CHECK(false, "utf-8 fonts: the fixture paths fit");
        SDL_free(cwd);
        return;
    }
    SDL_free(cwd);
    for (int font = 0; font < NK_UI_FONT_COUNT && copied; ++font) {
        copied = copy_font(root, folder, nk_ui_font_path(font));
    }
    CHECK(copied, "utf-8 fonts: the fonts are copied into a non-ASCII folder");
    if (!copied) return;
    /* Neither fallback has the fonts, so only the UTF-8 root can supply them. */
    if (!enter_fontless_exe_folder("utf-8 fonts")) return;
    host = nk_overlay_host_create(folder, error, sizeof(error));
    CHECK(host != NULL, "utf-8 fonts: the host loads the fonts from a non-ASCII folder");
    if (host == NULL) fprintf(stderr, "  (%s)\n", error);
    nk_overlay_host_destroy(host);
    CHECK(test_chdir(saved) == 0, "utf-8 fonts: the working directory comes back");
}

/* Audit 2026-11-17: a face that is there but cannot be read (empty, truncated, too large) is
   reported as unreadable, by its path, not as missing. The folder holds every face but an empty
   one; the executable's folder, the working directory here, has none to fall back to. Run for
   Geist and for the Japanese face, which is read only on first need (#4027) but still checked
   when the host starts. */
static void test_unreadable_font_is_not_reported_missing(const char *root, int emptied) {
    const char *build = SR_SELFTEST_BUILD_ROOT;
    bool absolute = build[0] == '/' || build[0] == '\\' || (build[0] != '\0' && build[1] == ':');
    const char *body = nk_ui_font_path(emptied);
    char *cwd = SDL_GetCurrentDirectory();
    char saved[1024];
    char folder[1024];
    char empty[1200];
    char build_abs[1024];
    char error[256];
    NkOverlayHost *host;
    bool copied = true;
    if (cwd == NULL || test_getcwd(saved, (int)sizeof(saved)) == NULL) {
        CHECK(false, "unreadable font: the working directory is known");
        SDL_free(cwd);
        return;
    }
    if (snprintf(build_abs, sizeof(build_abs), "%s%s", absolute ? "" : cwd, build) >=
            (int)sizeof(build_abs) ||
        snprintf(folder, sizeof(folder), "%s/overlay-host-empty-font-%d", build_abs, emptied) >=
            (int)sizeof(folder) ||
        snprintf(empty, sizeof(empty), "%s/%s", folder, body) >= (int)sizeof(empty)) {
        CHECK(false, "unreadable font: the fixture paths fit");
        SDL_free(cwd);
        return;
    }
    SDL_free(cwd);
    for (int font = 0; font < NK_UI_FONT_COUNT && copied; ++font) {
        copied = copy_font(root, folder, nk_ui_font_path(font));
    }
    copied = copied && SDL_SaveFile(empty, "", 0u);
    CHECK(copied, "unreadable font: the fonts are copied and one is emptied");
    if (!copied) return;
    if (!enter_fontless_exe_folder("unreadable font")) return;
    error[0] = '\0';
    host = nk_overlay_host_create(folder, error, sizeof(error));
    CHECK(host == NULL, "unreadable font: an empty face fails the host");
    if (strstr(error, "could not be read") == NULL || strstr(error, body) == NULL) {
        CHECK(false, "unreadable font: the error names the unreadable face, not a missing one");
        fprintf(stderr, "  (%s)\n", error);
    }
    nk_overlay_host_destroy(host);
    CHECK(test_chdir(saved) == 0, "unreadable font: the working directory comes back");
}

/* #5934: the Japanese face is only noted at the start and read when a text first needs it. When
   the first folder's copy cannot be opened by then, or holds no font, the second folder's copy
   is read, and a Japanese title is the same as with nothing wrong. The first folder holds every
   face; the working directory, the repository root here, is the second. Failing before: the
   second copy was never tried, so the title had no glyphs. */
static void test_second_japanese_font_is_used(const char *root) {
    static const char title[] = "\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E";
    static const char *const what[] = {"gone", "holds no font"};
    const char *build = SR_SELFTEST_BUILD_ROOT;
    char folder[1024];
    char japanese[1200];
    char error[256];
    NkUiGlyph want[8];
    int want_count = 0;
    /* 0: the fonts as they are, for comparison; then the first copy gone, and one that is no
       font. */
    for (int c = 0; c < 3; ++c) {
        NkOverlayFonts *fonts;
        const NkUiTextBackend *text;
        NkUiGlyph glyphs[8];
        NkUiGlyphBitmap bitmap;
        bool ready = snprintf(folder, sizeof(folder), "%s/overlay-host-second-font-%d", build, c) <
                         (int)sizeof(folder) &&
                     snprintf(japanese, sizeof(japanese), "%s/%s", folder,
                              nk_ui_font_path(NK_UI_FONT_CJK)) < (int)sizeof(japanese);
        int count;
        for (int font = 0; font < NK_UI_FONT_COUNT && ready; ++font) {
            ready = copy_font(root, folder, nk_ui_font_path(font));
        }
        CHECK(ready, "second font: the fonts are copied into the first folder");
        if (!ready) return;
        fonts = nk_overlay_fonts_create(folder, error, sizeof(error));
        CHECK(fonts != NULL, "second font: the fonts open");
        if (fonts == NULL) return;
        if (c == 1) ready = SDL_RemovePath(japanese);
        if (c == 2) ready = SDL_SaveFile(japanese, "not a font", 10u);
        CHECK(ready, "second font: the first copy is spoiled after the start");
        text = nk_overlay_fonts_text(fonts);
        count = text->shape(text->user, NK_UI_FONT_BODY, 24, title, sizeof(title) - 1u, glyphs, 8);
        if (c == 0) {
            CHECK(count == 3 && glyphs[0].glyph != glyphs[1].glyph, "second font: the title's glyphs");
            memcpy(want, glyphs, sizeof(want));
            want_count = count;
        } else {
            bool same = count == want_count;
            for (int i = 0; i < count && same; ++i) {
                memset(&bitmap, 0, sizeof(bitmap));
                same = glyphs[i].glyph == want[i].glyph && glyphs[i].x == want[i].x &&
                       text->raster(text->user, NK_UI_FONT_BODY, 24, glyphs[i].glyph, &bitmap) &&
                       bitmap.width > 0 && bitmap.height > 0;
            }
            CHECK(same, "second font: the title is drawn from the second folder's copy");
            if (!same) fprintf(stderr, "  (the first copy is %s)\n", what[c - 1]);
        }
        nk_overlay_fonts_destroy(fonts);
    }
}

/* Audit 2026-11-17 (F-2621b1f6): a release runtime never reads a UI font from its working
   folder, which a shortcut or file association may set to any folder; only a test build does,
   and SR_UI_TEST_NO_WORKING_FOLDER shows what a release build does. The working directory
   here, the repository root, has every face, and neither the folder given nor the
   executable's has one: the host fails, naming a face as not found. */
static void test_release_build_skips_the_working_folder(void) {
    char error[256];
    char probe[1200];
    NkOverlayHost *host;
    if (fontless_exe_folder("release build") == NULL) return;
    for (int font = 0; font < NK_UI_FONT_COUNT; ++font) {
        CHECK(SDL_GetPathInfo(nk_ui_font_path(font), NULL),
              "release build: the working directory holds every UI font");
    }
    CHECK(snprintf(probe, sizeof(probe), "does-not-exist/%s", nk_ui_font_path(NK_UI_FONT_BODY)) <
                  (int)sizeof(probe) &&
              !SDL_GetPathInfo(probe, NULL),
          "release build: the folder given holds no UI font");
    set_test_env("SR_UI_TEST_NO_WORKING_FOLDER", "1");
    error[0] = '\0';
    host = nk_overlay_host_create("does-not-exist", error, sizeof(error));
    set_test_env("SR_UI_TEST_NO_WORKING_FOLDER", NULL);
    CHECK(host == NULL, "release build: a font only in the working folder is not loaded");
    if (host == NULL && strstr(error, "was not found") == NULL) {
        CHECK(false, "release build: the error names a missing face");
        fprintf(stderr, "  (%s)\n", error);
    }
    nk_overlay_host_destroy(host);
}

/* #4027: the pause pages and an Ace run's UI read one font set per process. A host and an
   NkOverlayFonts for the same folder share one set, which outlives either and goes with the
   last; another folder's fonts are a set of their own. Failing-before: each read its own set
   (two sets open, the whole set in memory twice). */
static void test_one_font_set_per_process(const char *root) {
    char error[256];
    NkOverlayHost *host;
    NkOverlayFonts *fonts;
    NkOverlayFonts *other;
    const NkUiTextBackend *text;
    unsigned before = nk_overlay_font_sets_open();
    host = nk_overlay_host_create(root, error, sizeof(error));
    fonts = nk_overlay_fonts_create(root, error, sizeof(error));
    CHECK(host != NULL && fonts != NULL, "one set: the host and the Ace UI's fonts open");
    CHECK(nk_overlay_font_sets_open() == before + 1u, "one set: the two share one font set");
    nk_overlay_host_destroy(host);
    CHECK(nk_overlay_font_sets_open() == before + 1u, "one set: the set outlives the host");
    text = nk_overlay_fonts_text(fonts);
    CHECK(text != NULL && text->measure != NULL &&
              text->measure(text->user, NK_UI_FONT_BODY, 16, "Resume", 6).width > 0.0f,
          "one set: the Ace UI's fonts still measure after the host is gone");
    /* "" is the runtime's own folder: not the folder above, so not its set. */
    other = nk_overlay_fonts_create("", error, sizeof(error));
    CHECK(other != NULL, "one set: fonts for the runtime's own folder open");
    CHECK(nk_overlay_font_sets_open() == before + 2u, "one set: another folder gets its own set");
    nk_overlay_fonts_destroy(other);
    nk_overlay_fonts_destroy(fonts);
    CHECK(nk_overlay_font_sets_open() == before, "one set: the last user frees the set");
}

int main(int argc, char **argv) {
    char error[256];
    const char *root = argc > 1 ? argv[1] : ".";
    NkUiTtf *probe;
    if (!SDL_Init(0)) {
        printf("SKIP overlay host: SDL_Init failed: %s\n", SDL_GetError());
        return EXIT_SKIP;
    }
    probe = nk_ui_ttf_create(NULL, 0u);
    if (probe == NULL) {
        printf("SKIP overlay host: SDL3_ttf is not usable here: %s\n", nk_ui_ttf_last_error());
        SDL_Quit();
        return EXIT_SKIP;
    }
    nk_ui_ttf_destroy(probe);
    /* A folder without the fonts falls back to the runtime's folder and, in this test build,
       the working directory; the test runs from the repository root, which has them. */
    g_host = nk_overlay_host_create("does-not-exist", error, sizeof(error));
    CHECK(g_host != NULL, "create: a folder without fonts falls back to the working directory");
    nk_overlay_host_destroy(g_host);
    test_release_build_skips_the_working_folder();
    test_fonts_from_a_utf8_folder(root);
    test_unreadable_font_is_not_reported_missing(root, NK_UI_FONT_BODY);
    test_unreadable_font_is_not_reported_missing(root, NK_UI_FONT_CJK);
    test_second_japanese_font_is_used(root);
    test_one_font_set_per_process(root);
    g_host = nk_overlay_host_create(root, error, sizeof(error));
    if (g_host == NULL) {
        fprintf(stderr, "FAIL: create the host from %s: %s\n", root, error);
        SDL_Quit();
        return 1;
    }
    if (!canvas_make(&g_canvas, 1280, 800)) {
        /* Every page check reads this canvas's pixels: stop with the reason, not a crash. */
        fprintf(stderr, "FAIL: a 1280x800 canvas: %s\n", SDL_GetError());
        canvas_free(&g_canvas);
        nk_overlay_host_destroy(g_host);
        SDL_Quit();
        return 1;
    }
    memset(&g_model, 0, sizeof(g_model));
    g_model.title_name = "Overlay Host Fixture";
    g_model.disc_id = "TEST00001";
    test_the_first_picture_of_a_page_has_its_focus();
    test_menu_to_settings_and_back();
    test_f1_resumes_and_queue_is_dropped();
    test_first_click_after_a_held_one();
    test_touch_gets_buttons_to_tap();
    test_render_device_reset_drops_the_textures();
    test_a_stick_held_at_close_scrolls_no_later_pause();
    CHECK(canvas_make(&g_canvas, 1280, 800), "stick: the usual window again");
    test_high_contrast_focus();
    test_confirm_button_follows_the_player();
    test_a_built_frame_takes_input_without_a_renderer();
    test_pad_lost_and_resize();
    test_prompts_follow_the_pad_in_use();
    test_controls_names_and_numbers_the_pads();
    test_controls_asks_again_for_an_xbox_model();
    test_pad_lost_hears_the_pads_the_game_opens();
    test_both_controls_pages_name_one_pad();
    test_next_wake();
    test_controller_replaces_a_remote();
    test_a_replaced_remote_is_not_heard();
    test_the_pad_in_use_is_named_without_a_press();
    test_reduce_motion_follows_the_player();
    test_canvas_composes_fewer_pixels();
    test_the_quit_question_waits_by_the_clock();
    {
        /* #4027: the pages above, for a Latin title, never needed the Japanese face or the
           Korean one after it, so neither was read: the host holds every other face's bytes
           and not theirs. */
        size_t others = 0u;
        size_t japanese = 0u;
        for (int font = 0; font < NK_UI_FONT_COUNT; ++font) {
            SDL_PathInfo info;
            if (SDL_GetPathInfo(nk_ui_font_path(font), &info)) {
                *(font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN ? &japanese : &others) +=
                    (size_t)info.size;
            }
        }
        printf("overlay host: %zu font bytes read; every face %zu, the Japanese and Korean faces %zu\n",
               nk_overlay_host_font_bytes(g_host), others + japanese, japanese);
        CHECK(japanese > 0u && nk_overlay_host_font_bytes(g_host) == others,
              "lazy font: the pages of a Latin title never read the Japanese or the Korean face");
    }
    canvas_free(&g_canvas);
    nk_overlay_host_destroy(g_host);
    SDL_Quit();
    if (failures != 0) {
        fprintf(stderr, "overlay host: %d failure(s)\n", failures);
        return 1;
    }
    printf("overlay host: PASS\n");
    return 0;
}
#endif
