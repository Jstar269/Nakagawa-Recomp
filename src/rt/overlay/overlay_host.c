/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The in-game overlay's SDL side in the runtime (#1159, C9c). It is the player's
   nk_ui host (src/player/ui/player_ui_nk.c) cut down to what a paused game needs:
   no router, art or sounds, an overlay-host NkUi (no waves), and pages drawn over
   the image the pause presenter composes. */

#include "overlay_host.h"

#include "nk_platform.h"
#ifdef SR_SDL3VK
#include "sr_coro.h"
#endif
#include "nk_ui_input.h"
#include "nk_ui_theme.h"
#include "backend/nk_ui_sdlr.h"

#include <SDL3/SDL.h>

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define OVERLAY_TTF_LIBRARY "SDL3_ttf.dll"
#elif defined(__APPLE__)
#define OVERLAY_TTF_LIBRARY "libSDL3_ttf.0.dylib"
#define OVERLAY_TTF_EXTRA_LIBRARIES \
    "libSDL3_ttf.dylib", \
    "/opt/homebrew/lib/libSDL3_ttf.0.dylib", \
    "/opt/homebrew/lib/libSDL3_ttf.dylib", \
    "/usr/local/lib/libSDL3_ttf.0.dylib"
#elif defined(__ANDROID__)
/* The APK's library carries no version. */
#define OVERLAY_TTF_LIBRARY "libSDL3_ttf.so"
#else
#define OVERLAY_TTF_LIBRARY "libSDL3_ttf.so.0"
#endif

#define OVERLAY_PATH_MAX 1024

struct NkOverlayHost {
    NkUi *ui;
    NkUiTtf *ttf;
    NkUiTextBackend text;
    NkUiSdlr *backend;
    struct SDL_Renderer *bound;   /* the renderer `backend` draws into */
    NkUiSdlInput input;
    NkUiPromptImages prompt_images;
    NkUiViewport viewport;
    NkOverlayState state;
    SDL_JoystickID named_pad;
    char pad_name[64];
    double name_retry, name_deadline;
    int page_frames;              /* frames drawn of the page that is up */
};

static void host_error(char *out, size_t size, const char *message) {
    if (out != NULL && size > 0u) snprintf(out, size, "%s", message);
}

/* The runtime's log is stderr; Clay's layout errors join it there. */
static void overlay_report_layout_error(void *user, const NkUiLayoutError *error) {
    int length = error->text_length > 512u ? 512 : (int)error->text_length;
    (void)user;
    fprintf(stderr, "overlay: layout %s (%s): %.*s\n", error->kind,
            error->fatal ? "frame dropped" : "frame drawn", length, error->text);
}

static bool join(const char *root, const char *relative, char *out, size_t size) {
    size_t length;
    int written;
    if (root == NULL || root[0] == '\0') return false;
    length = strlen(root);
    written = snprintf(out, size, "%s%s%s", root,
                       root[length - 1u] == '/' || root[length - 1u] == '\\' ? "" : "/",
                       relative);
    return written > 0 && (size_t)written < size;
}

/* The fonts are read from the player's folder and the runtime's own only: the launcher passes
   the first (SR_UI_ROOT, from nk_launch.c); a direct run that wants them sets it. A runtime
   never parses a font from its working folder, which a shortcut or file association may set to
   any folder, as in the player (player_ui_assets_from_working_folder). A test build alone, run
   from the source tree without staged fonts, also reads them from there;
   SR_UI_TEST_NO_WORKING_FOLDER turns that off to see what a release build does.
   SR_SELFTEST_BUILD_ROOT marks a test build: only the test recipes define it, never the
   runtime's build. */
static bool overlay_fonts_from_working_folder(void) {
#if defined(SR_SELFTEST_BUILD_ROOT)
    return getenv("SR_UI_TEST_NO_WORKING_FOLDER") == NULL;
#else
    return false;
#endif
}

/* The design system's font slots, from the first folder that has the face: the
   player's, the runtime's own, then (a test build only) the working directory. The Japanese
   and Korean faces are read later and keep every folder's copy, so an unreadable copy is passed
   over for the next (#5934). The roots are
   UTF-8 (SDL's base path, the launcher's SR_UI_ROOT), so the probe reads them as UTF-8, as
   SDL_LoadFile does; a narrow fopen would read them in the ANSI code page and miss a
   non-ASCII folder. Every face falls back to Geist for Latin, to Noto Sans JP for Japanese
   names and then to Noto Sans KR for Korean ones, as in the player. False with the reason in `error`: a face no folder has is missing,
   but one that is there and cannot be read (empty, truncated, too large) is named by its
   path, so a damaged install is not reported as a missing one. */
static bool register_fonts(NkUiTtf *ttf, const char *const *roots, size_t root_count,
                           char *error, size_t error_size) {
    const size_t search_count = root_count + (overlay_fonts_from_working_folder() ? 1u : 0u);
    int font;
    for (font = 0; font < NK_UI_FONT_COUNT; ++font) {
        const char *relative = nk_ui_font_path(font);
        char path[OVERLAY_PATH_MAX];
        char unreadable[OVERLAY_PATH_MAX];
        bool added = false;
        size_t r;
        unreadable[0] = '\0';
        for (r = 0; r < search_count &&
                    (!added || font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN); ++r) {
            const char *candidate = path;
            bool taken;
            if (r == root_count) {
                candidate = relative;
            } else if (!join(roots[r], relative, path, sizeof(path))) {
                continue;
            }
            if (!nk_platform_file_exists(candidate)) continue;
            /* The Japanese and Korean faces are read only when text first needs them. */
            taken = font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN
                        ? nk_ui_ttf_add_font_deferred(ttf, font, candidate)
                        : nk_ui_ttf_add_font(ttf, font, candidate);
            added = added || taken;
            if (!taken && unreadable[0] == '\0') {
                snprintf(unreadable, sizeof(unreadable), "%s", candidate);
            }
        }
        if (!added) {
            char message[OVERLAY_PATH_MAX + 64];
            if (unreadable[0] != '\0') {
                snprintf(message, sizeof(message), "the UI font %s could not be read", unreadable);
            } else {
                snprintf(message, sizeof(message), "the bundled UI font %s was not found", relative);
            }
            host_error(error, error_size, message);
            return false;
        }
    }
    for (font = 0; font < NK_UI_FONT_COUNT; ++font) {
        if (font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN) continue;
        if ((font != NK_UI_FONT_BODY && !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_BODY)) ||
            !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_CJK) ||
            !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_KOREAN)) {
            host_error(error, error_size, "the UI fonts' fallback chain could not be set");
            return false;
        }
    }
    return true;
}

/* Whether a folder may hold SDL3_ttf. On Android SDL reports "./" as its base path, the current
   folder, which never holds the program's libraries (they load by soname from the APK), and
   nk_ui_ttf.c's own default search skips it the same way: only an absolute folder counts. */
static bool library_root_usable(const char *root) {
#if defined(__ANDROID__)
    return root != NULL && root[0] == '/';
#else
    return root != NULL;
#endif
}

/* SDL3_ttf and the UI fonts, from the player's folder, the runtime's own, then (the fonts, in
   a test build only) the working directory. NULL, with the reason, when either is missing. */
static NkUiTtf *open_fonts(const char *ui_root, char *error, size_t error_size) {
    const char *base = SDL_GetBasePath();
    const char *roots[2];
    size_t root_count = 0u;
    char libraries[2][OVERLAY_PATH_MAX];
#if defined(OVERLAY_TTF_EXTRA_LIBRARIES)
    static const char *const extra_libraries[] = { OVERLAY_TTF_EXTRA_LIBRARIES };
    const char *library_paths[2 + sizeof(extra_libraries) / sizeof(extra_libraries[0])];
#else
    const char *library_paths[2];
#endif
    size_t library_count = 0u;
    NkUiTtf *ttf;
    if (!nk_ui_ttf_available()) {
        host_error(error, error_size, "this runtime was built without the SDL3_ttf headers");
        return NULL;
    }
    if (ui_root != NULL && ui_root[0] != '\0') roots[root_count++] = ui_root;
    if (base != NULL && base[0] != '\0') roots[root_count++] = base;
    /* On Windows the player's folder supplies fonts only. */
    for (size_t r = 0; r < root_count; ++r) {
#if defined(_WIN32)
        if (roots[r] != base) continue;
#endif
        if (library_root_usable(roots[r]) &&
            join(roots[r], OVERLAY_TTF_LIBRARY, libraries[library_count], OVERLAY_PATH_MAX)) {
            library_paths[library_count] = libraries[library_count];
            ++library_count;
        }
    }
#if defined(OVERLAY_TTF_EXTRA_LIBRARIES)
    for (size_t e = 0; e < sizeof(extra_libraries) / sizeof(extra_libraries[0]); ++e) {
        library_paths[library_count++] = extra_libraries[e];
    }
#endif
    ttf = nk_ui_ttf_create(library_count ? library_paths : NULL, library_count);
    if (ttf == NULL) {
        host_error(error, error_size, nk_ui_ttf_last_error());
        return NULL;
    }
    if (!register_fonts(ttf, roots, root_count, error, error_size)) {
        nk_ui_ttf_destroy(ttf);
        return NULL;
    }
    return ttf;
}

/* One font set per process (#4027). The pause pages (nk_overlay_host_create) and an Ace run's UI
   (nk_overlay_fonts_create) each used to read the whole set; now the second user of a folder's
   fonts shares the first's, and the set is freed when its last user lets go. Both users run on
   the thread that presents frames, and an NkUiTtf keeps no state between calls that one could
   see of the other's, so the share needs no lock. A different folder gets a set of its own. */
static NkUiTtf *s_shared_ttf;
static unsigned s_shared_users;
static char s_shared_root[OVERLAY_PATH_MAX];
static unsigned s_sets_open;

static NkUiTtf *acquire_fonts(const char *ui_root, char *error, size_t error_size) {
    const char *root = ui_root != NULL ? ui_root : "";
    NkUiTtf *ttf;
    if (s_shared_ttf != NULL && strcmp(s_shared_root, root) == 0) {
        ++s_shared_users;
        return s_shared_ttf;
    }
    ttf = open_fonts(ui_root, error, error_size);
    if (ttf == NULL) return NULL;
    ++s_sets_open;
    if (s_shared_ttf == NULL && strlen(root) < sizeof(s_shared_root)) {
        snprintf(s_shared_root, sizeof(s_shared_root), "%s", root);
        s_shared_ttf = ttf;
        s_shared_users = 1u;
    }
    return ttf;
}

static void release_fonts(NkUiTtf *ttf) {
    if (ttf == NULL) return;
    if (ttf == s_shared_ttf) {
        if (--s_shared_users > 0u) return;
        s_shared_ttf = NULL;
        s_shared_root[0] = '\0';
    }
    --s_sets_open;
    nk_ui_ttf_destroy(ttf);
}

unsigned nk_overlay_font_sets_open(void) {
    return s_sets_open;
}

struct NkOverlayFonts {
    NkUiTtf *ttf;
    NkUiTextBackend text;
};

NkOverlayFonts *nk_overlay_fonts_create(const char *ui_root, char *error, size_t error_size) {
    NkOverlayFonts *fonts = (NkOverlayFonts *)calloc(1u, sizeof(*fonts));
    if (fonts == NULL) {
        host_error(error, error_size, "out of memory");
        return NULL;
    }
    fonts->ttf = acquire_fonts(ui_root, error, error_size);
    if (fonts->ttf == NULL) {
        free(fonts);
        return NULL;
    }
    fonts->text = nk_ui_ttf_backend(fonts->ttf);
    if (error != NULL && error_size > 0u) error[0] = '\0';
    return fonts;
}

const NkUiTextBackend *nk_overlay_fonts_text(const NkOverlayFonts *fonts) {
    return fonts != NULL ? &fonts->text : NULL;
}

void nk_overlay_fonts_destroy(NkOverlayFonts *fonts) {
    if (fonts == NULL) return;
    release_fonts(fonts->ttf);
    free(fonts);
}

NkOverlayHost *nk_overlay_host_create(const char *ui_root, char *error, size_t error_size) {
    NkOverlayHost *host;
    NkUiConfig config;
    if (!nk_ui_sdlr_available() || !nk_ui_ttf_available()) {
        host_error(error, error_size, "this runtime was built without the SDL3_ttf headers");
        return NULL;
    }
    host = (NkOverlayHost *)calloc(1u, sizeof(*host));
    if (host == NULL) {
        host_error(error, error_size, "out of memory");
        return NULL;
    }
    host->ttf = acquire_fonts(ui_root, error, error_size);
    if (host->ttf == NULL) {
        nk_overlay_host_destroy(host);
        return NULL;
    }
    host->text = nk_ui_ttf_backend(host->ttf);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_OVERLAY;
    config.text = &host->text;
    config.report_error = overlay_report_layout_error;
    host->ui = nk_ui_create(&config);
    if (host->ui == NULL) {
        host_error(error, error_size, "the UI layout core could not be created");
        nk_overlay_host_destroy(host);
        return NULL;
    }
    /* Glyphs are an extra: without them the prompts are the geometric forms. */
    (void)nk_ui_prompt_images_load(&host->prompt_images);
    nk_ui_set_prompt_images(host->ui, &host->prompt_images);
    nk_ui_sdl_input_init(&host->input);
    if (error != NULL && error_size > 0u) error[0] = '\0';
    return host;
}

void nk_overlay_host_destroy(NkOverlayHost *host) {
    if (host == NULL) return;
    nk_platform_close_controllers();
    nk_ui_sdlr_destroy(host->backend);
    nk_ui_destroy(host->ui);
    nk_ui_prompt_images_free(&host->prompt_images);
    release_fonts(host->ttf);
    free(host);
}

/* Tells the input model that the game's input has a pad open (SDL_EVENT_GAMEPAD_ADDED) or no
   longer does (SDL_EVENT_GAMEPAD_REMOVED), the way it would have heard of it. */
static void host_note_pad(NkOverlayHost *host, Uint32 type, SDL_JoystickID id) {
    SDL_Event change;
    NkUiEvent ignored[4];
    memset(&change, 0, sizeof(change));
    change.type = type;
    change.gdevice.which = id;
    (void)nk_ui_sdl_input_translate(&host->input, &change, (double)SDL_GetTicksNS() / 1e9,
                                    ignored, sizeof(ignored) / sizeof(ignored[0]));
}

/* Takes each pad the game's input has closed off the input model's list. SDL sends neither a
   removed event nor the release of a held button for a pad that is closed but still connected. */
static void host_drop_closed_pads(NkOverlayHost *host) {
    for (size_t k = host->input.input.pad_count; k > 0u; --k) {
        const SDL_JoystickID id = (SDL_JoystickID)host->input.input.pad_ids[k - 1u];
        if (SDL_GetGamepadFromID(id) == NULL) host_note_pad(host, SDL_EVENT_GAMEPAD_REMOVED, id);
    }
}

/* Whether the event is a button or an axis of a pad the game's input has closed: SDL can queue
   one behind the arrival of the controller that replaced the pad. */
static bool host_event_of_closed_pad(const SDL_Event *event) {
    switch (event->type) {
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
    case SDL_EVENT_GAMEPAD_BUTTON_UP: return SDL_GetGamepadFromID(event->gbutton.which) == NULL;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: return SDL_GetGamepadFromID(event->gaxis.which) == NULL;
    default: return false;
    }
}

/* Tells the input model of each pad the game's input has open that it does not list yet,
   other than the pad that has gone. */
static void host_note_opened_pads(NkOverlayHost *host, SDL_JoystickID gone) {
    int count = 0;
    SDL_JoystickID *pads = SDL_GetGamepads(&count);
    for (int i = 0; pads != NULL && i < count; ++i) {
        bool listed = false;
        if (pads[i] == gone || SDL_GetGamepadFromID(pads[i]) == NULL) continue;
        for (size_t k = 0u; k < host->input.input.pad_count; ++k) {
            if (host->input.input.pad_ids[k] == (int)pads[i]) listed = true;
        }
        if (!listed) host_note_pad(host, SDL_EVENT_GAMEPAD_ADDED, pads[i]);
    }
    SDL_free(pads);
}

/* Lists the game's pad in use last, so the pages name its buttons whenever no pad was the device
   used last: after a key press, or once another pad in use has gone. The device used last stays.
   True when the list changed. */
static bool host_list_pad_in_use_last(NkOverlayHost *host, uint32_t pad_in_use) {
    NkUiInput *input = &host->input.input;
    const bool had_device = input->have_device;
    const bool touch = input->touch;
    const int device = nk_ui_input_last_device(input);
    const NkUiPadFamily family = nk_ui_input_last_family(input);
    NkUiEvent ignored[4];
    if (pad_in_use == 0u || SDL_GetGamepadFromID((SDL_JoystickID)pad_in_use) == NULL) return false;
    if (input->pad_count > 0u && input->pad_ids[input->pad_count - 1u] == (int)pad_in_use) {
        return false;
    }
    host_note_pad(host, SDL_EVENT_GAMEPAD_ADDED, (SDL_JoystickID)pad_in_use);
    if (had_device && device != (int)pad_in_use) {
        (void)nk_ui_input_device_change(input, device, family, true, ignored,
                                        sizeof(ignored) / sizeof(ignored[0]));
        input->touch = touch;
    }
    return true;
}

void nk_overlay_host_open(NkOverlayHost *host, NkOverlayOpenReason reason, uint32_t pad_in_use) {
    int count = 0;
    SDL_JoystickID *pads;
    if (host == NULL) return;
    nk_overlay_open(&host->state, reason);
    host->named_pad = 0;
    host->name_retry = 0;
    host->page_frames = 0;
    /* The pads the game's input has open, each told to the input model: their connections
       went to the game's input while it ran. A pad it left closed sends no input, so it is
       not one (#4981); the pad in use is told last, so the prompts follow it. */
    nk_ui_sdl_input_init(&host->input);
    (void)nk_ui_input_set_confirm_east(&host->input.input, nk_overlay_confirm_east(), NULL, 0u);
    pads = SDL_GetGamepads(&count);
    for (int i = 0; pads != NULL && i < count; ++i) {
        if (pads[i] != pad_in_use && SDL_GetGamepadFromID(pads[i]) != NULL) {
            host_note_pad(host, SDL_EVENT_GAMEPAD_ADDED, pads[i]);
        }
    }
    SDL_free(pads);
    if (pad_in_use != 0u && SDL_GetGamepadFromID((SDL_JoystickID)pad_in_use) != NULL) {
        host_note_pad(host, SDL_EVENT_GAMEPAD_ADDED, (SDL_JoystickID)pad_in_use);
    }
}

void nk_overlay_host_opened_by_touch(NkOverlayHost *host) {
    if (host != NULL) nk_ui_input_touched_elsewhere(&host->input.input);
}

void nk_overlay_host_close(NkOverlayHost *host) {
    if (host == NULL) return;
    nk_overlay_close(&host->state);
    host->page_frames = 0;
    /* An empty frame drops the focus it had, and then the queue goes, held input
       included (a page's first frame holds a move for its laid-out graph, and the
       empty frame would put it back): the next pause starts on its page's default. */
    nk_ui_begin(host->ui, (double)SDL_GetTicksNS() / 1e9);
    (void)nk_ui_end(host->ui);
    nk_ui_stop_input(host->ui);
}

bool nk_overlay_host_is_open(const NkOverlayHost *host) {
    return host != NULL && host->state.open;
}

bool nk_overlay_host_event(NkOverlayHost *host, const SDL_Event *event, uint32_t pad_in_use) {
    NkUiEvent translated[8];
    size_t count;
    bool keep_device = false;
    bool relisted;
    int kept_device = NK_UI_DEVICE_KEYBOARD_MOUSE;
    NkUiPadFamily kept_family = NK_UI_PAD_NEUTRAL;
    if (host == NULL || event == NULL) return false;
    if (event->type == SDL_EVENT_RENDER_DEVICE_RESET) {
        /* Every texture the backend made is gone (SDL3: they must be recreated), open
           or not: the next frame uploads what it draws again. */
        nk_ui_sdlr_reset(host->backend);
        return host->state.open;
    }
    if (!host->state.open) return false;
    /* No release would follow a press taken here (#5408). */
    if (host_event_of_closed_pad(event)) return false;
    /* A pad that arrives while the menu is open and that the game's input leaves closed (a
       remote beside a controller) sends no input: it neither leads the prompts nor counts as
       connected (#4981). The game's input sees the event first (poll_input_on_this_stack in
       sdl3vk.c), so a pad it takes, a controller plugged back in among them, is open by now. */
    if (event->type == SDL_EVENT_GAMEPAD_ADDED &&
        SDL_GetGamepadFromID(event->gdevice.which) == NULL) {
        return false;
    }
    /* A controller that takes over from a remote closes it (pad_consider in sdl3vk.c). Dropped
       here, the remote lets go of all it held (#5408). */
    if (event->type == SDL_EVENT_GAMEPAD_ADDED) host_drop_closed_pads(host);
    /* One the game opens beside the pad in use (a second controller, #4982) counts as
       connected, but the device used last keeps the prompts until the new pad is used. */
    if (event->type == SDL_EVENT_GAMEPAD_ADDED && pad_in_use != 0u &&
        (uint32_t)event->gdevice.which != pad_in_use && host->input.input.have_device) {
        keep_device = true;
        kept_device = nk_ui_input_last_device(&host->input.input);
        kept_family = nk_ui_input_last_family(&host->input.input);
    }
    count = nk_ui_sdl_input_translate(&host->input, event, (double)SDL_GetTicksNS() / 1e9,
                                      translated, sizeof(translated) / sizeof(translated[0]));
    for (size_t i = 0u; i < count; ++i) nk_ui_push_event(host->ui, &translated[i]);
    if (keep_device) {
        size_t kept = nk_ui_input_device_change(&host->input.input, kept_device, kept_family,
                                                true, translated,
                                                sizeof(translated) / sizeof(translated[0]));
        for (size_t i = 0u; i < kept; ++i) nk_ui_push_event(host->ui, &translated[i]);
    }
    /* When the pad in use goes, the game's input opens another connected pad in its place
       (pad_rescan in sdl3vk.c) before this event comes here, and no added event follows for
       it: told now, it counts as connected and the prompts follow it (#4981). */
    if (event->type == SDL_EVENT_GAMEPAD_REMOVED) {
        host_note_opened_pads(host, event->gdevice.which);
    }
    relisted = host_list_pad_in_use_last(host, pad_in_use);
    if (event->type == SDL_EVENT_GAMEPAD_ADDED || event->type == SDL_EVENT_GAMEPAD_REMOVED)
        host->named_pad = 0;
    /* A pad coming or going changes the controller dialog and the prompt set even
       when it brings no UI event. */
    return count > 0u || relisted || event->type == SDL_EVENT_GAMEPAD_ADDED ||
           event->type == SDL_EVENT_GAMEPAD_REMOVED;
}

bool nk_overlay_host_due(const NkOverlayHost *host, double now_s) {
    double at = 0.0;
    return nk_overlay_host_next_wake(host, now_s, &at) && now_s >= at;
}

bool nk_overlay_host_next_wake(const NkOverlayHost *host, double now_s, double *at_s) {
    if (host == NULL || !host->state.open) return false;
    nk_ui_input_read(host->ui, now_s);
    if (host->page_frames < 2 || nk_ui_in_motion(host->ui)) {
        *at_s = now_s;
        return true;
    }
    bool pending = nk_ui_input_next_wake(&host->input.input, at_s);
    if (host->name_retry && (!pending || host->name_retry < *at_s)) {
        *at_s = host->name_retry;
        return true;
    }
    return pending;
}

/* Follow the same pad as the Controls button labels, including after a key press. */
static void host_controller_name(NkOverlayHost *host, NkOverlayModel *model, double now) {
    NkUiInput *input = &host->input.input;
    model->controller_name[0] = '\0';
    if (!input->pad_count || host->state.screen != NK_OVERLAY_SCREEN_CONTROLS) {
        host->named_pad = 0;
        host->name_retry = 0;
        return;
    }
    SDL_JoystickID id = (SDL_JoystickID)nk_ui_input_last_device(input);
    if (!id) id = (SDL_JoystickID)input->pad_ids[input->pad_count - 1];
    if (id != host->named_pad || (host->name_retry && now >= host->name_retry)) {
        SDL_Gamepad *pad = SDL_GetGamepadFromID(id);
        bool retry = false;
        host->name_retry = 0;
        if (!pad) return;
        if (id != host->named_pad) host->name_deadline = now + 5.0;
        nk_ui_sdl_pad_name(pad, NULL, &retry, host->pad_name, sizeof(host->pad_name));
        if (retry && now < host->name_deadline) host->name_retry = now + 1.0;
        host->named_pad = id;
    }
    snprintf(model->controller_name, sizeof(model->controller_name), "%s", host->pad_name);
}

bool nk_overlay_system_choice(const char *choice, bool system) {
    if (choice != NULL && strcmp(choice, "on") == 0) return true;
    if (choice != NULL && strcmp(choice, "off") == 0) return false;
    return system;
}

static void read_system_motion(void *arg) {
    *(bool *)arg = nk_platform_prefers_reduced_motion();
}

/* The Android launcher sends on or off. A direct launch can still ask for Automatic,
   which calls Java from a frame drawn by a guest thread (#360). */
bool nk_overlay_reduced_motion(void) {
    const char *motion = getenv("SR_REDUCE_MOTION");
    if (nk_overlay_system_choice(motion, false)) return true;
    if (!nk_overlay_system_choice(motion, true)) return false;
    bool reduce;
#ifdef SR_SDL3VK
    sr_coro_call_on_thread_stack(read_system_motion, &reduce);
#else
    read_system_motion(&reduce);
#endif
    return reduce;
}

bool nk_overlay_confirm_east(void) {
    const char *choice = getenv("SR_CONFIRM_BUTTON");
    return choice != NULL && strcmp(choice, "east") == 0;
}

/* The most layouts one picture takes: a page's first brings the focused control into view for
   the one after it, and that one's own place can move it once more. */
#define HOST_SETTLE_FRAMES 3

/* One laid-out frame of the open pages for an image of pixel_w x pixel_h; NULL when it could
   not be laid out. */
static const NkUiDrawList *host_frame(NkOverlayHost *host, int pixel_w, int pixel_h,
                                      float display_scale, float pixels_per_point,
                                      const NkOverlayCanvas *canvas, NkOverlayModel *model,
                                      NkOverlayAction *action, float *density) {
    NkUiScale scale;
    NkUiPrefs prefs;
    NkUiEvent repeats[8];
    size_t repeat_count;
    const NkUiDrawList *list;
    double now_s;
    host->viewport.pixel_w = pixel_w;
    host->viewport.pixel_h = pixel_h;
    host->viewport.display_scale = display_scale > 0.0f ? display_scale : 1.0f;
    host->viewport.ui_scale_pct = 0;
    host->viewport.text_size_pct = 100;
    scale = nk_ui_scale_for_viewport(&host->viewport);
    memset(&prefs, 0, sizeof(prefs));
    prefs.prompt_style = nk_ui_input_prompt_style(&host->input.input);
    prefs.confirm_east = nk_ui_sdl_input_confirm_east(&host->input);
    prefs.touch = nk_ui_input_touch_active(&host->input.input);
    prefs.reduce_motion = nk_overlay_reduced_motion();
    prefs.high_contrast_focus = nk_overlay_system_choice(getenv("SR_HIGH_CONTRAST_FOCUS"),
                                                         nk_platform_high_contrast());
    nk_ui_set_prefs(host->ui, &prefs);
    nk_ui_sdl_input_set_event_scale(&host->input,
                                    (pixels_per_point > 0.0f ? pixels_per_point
                                                             : host->viewport.display_scale) /
                                        scale.density);
    nk_ui_set_viewport(host->ui, &host->viewport);
    *density = scale.density;
    now_s = (double)SDL_GetTicksNS() / 1e9;
    repeat_count = nk_ui_input_poll(&host->input.input, now_s, repeats,
                                    sizeof(repeats) / sizeof(repeats[0]));
    for (size_t i = 0u; i < repeat_count; ++i) nk_ui_push_event(host->ui, &repeats[i]);
    /* On a smaller image the pages choose their layout by the window's logical size: the
       image's sides are rounded up to whole pixels, so its own logical size is a little
       larger and could cross a page's breakpoint (#4621). */
    model->logical_width = scale.logical_w;
    model->logical_height = scale.logical_h;
    if (canvas != NULL && canvas->logical_w > 0.0f && canvas->logical_h > 0.0f) {
        model->logical_width = canvas->logical_w;
        model->logical_height = canvas->logical_h;
    }
    model->pad_connected = nk_ui_input_pad_connected(&host->input.input);
    for (int layouts = 1;; ++layouts) {
        const NkOverlayScreen before = host->state.screen;
        host_controller_name(host, model, now_s);
        const bool opening = host->page_frames < 2;
        NkOverlayAction chosen;
        nk_ui_begin(host->ui, now_s);
        chosen = nk_overlay_frame(host->ui, &host->state, model);
        if (action != NULL) *action = chosen;
        list = nk_ui_end(host->ui);
        /* A tapped Back or Resume is the next frame's Back, as Esc is, and that frame is due now. */
        if (nk_ui_take_prompt_back(host->ui)) {
            NkUiEvent back;
            memset(&back, 0, sizeof(back));
            back.type = NK_UI_EV_BACK;
            back.down = true;
            nk_ui_push_event(host->ui, &back);
            host->page_frames = 0;
            return list;
        }
        /* Focus moves by the rectangles of the frame before, so a page needs two frames
           drawn before it can be navigated, and a focus to give back lands on the next. */
        if (host->state.screen != before) {
            host->page_frames = 0;
            return list;
        }
        if (host->page_frames < 2) ++host->page_frames;
        /* A page that opens is not shown before it has scrolled to its focus: its first picture
           would have the focused entry below the card's edge (#6056). */
        if (!opening || list == NULL || chosen.kind != NK_OVERLAY_ACT_NONE ||
            layouts >= HOST_SETTLE_FRAMES || nk_ui_scroll_settled(host->ui)) {
            return list;
        }
        nk_ui_last_frame_unseen(host->ui);
    }
}

bool nk_overlay_host_draw(NkOverlayHost *host, SDL_Renderer *renderer, float display_scale,
                          float pixels_per_point, const NkOverlayCanvas *canvas,
                          NkOverlayModel *model, NkOverlayAction *action) {
    int pixel_w = 0;
    int pixel_h = 0;
    float density = 1.0f;
    const NkUiDrawList *list;
    if (action != NULL) *action = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    if (host == NULL || renderer == NULL || model == NULL || !host->state.open) return false;
    if (!SDL_GetRenderOutputSize(renderer, &pixel_w, &pixel_h) || pixel_w <= 0 || pixel_h <= 0) {
        return false;
    }
    if (host->bound != renderer) {
        nk_overlay_host_unbind(host);
        host->backend = nk_ui_sdlr_create(renderer, &host->text);
        if (host->backend == NULL) return false;
        host->bound = renderer;
    }
    list = host_frame(host, pixel_w, pixel_h, display_scale, pixels_per_point, canvas, model,
                      action, &density);
    if (list == NULL) return false;
    nk_ui_sdlr_set_scale(host->backend, density);
    return nk_ui_sdlr_render_changes(host->backend, list);
}

const NkUiDrawList *nk_overlay_host_build(NkOverlayHost *host, int pixel_w, int pixel_h,
                                          float display_scale, float pixels_per_point,
                                          NkOverlayModel *model, NkOverlayAction *action,
                                          float *density) {
    if (action != NULL) *action = nk_overlay_action(NK_OVERLAY_ACT_NONE, 0);
    if (host == NULL || model == NULL || density == NULL || !host->state.open || pixel_w <= 0 ||
        pixel_h <= 0) {
        return NULL;
    }
    return host_frame(host, pixel_w, pixel_h, display_scale, pixels_per_point, NULL, model, action,
                      density);
}

const NkUiTextBackend *nk_overlay_host_text(const NkOverlayHost *host) {
    return host != NULL ? &host->text : NULL;
}

NkOverlayCanvas nk_overlay_canvas_for(int window_w, int window_h, float display_scale) {
    NkOverlayCanvas canvas;
    NkUiViewport viewport;
    NkUiScale scale;
    double logical;
    double density;
    double share;
    canvas.w = window_w;
    canvas.h = window_h;
    canvas.display_scale = display_scale;
    canvas.share = 1.0f;
    canvas.logical_w = 0.0f;
    canvas.logical_h = 0.0f;
    if (window_w <= 0 || window_h <= 0) return canvas;
    /* The window's layout, as nk_overlay_host_draw makes it. */
    memset(&viewport, 0, sizeof(viewport));
    viewport.pixel_w = window_w;
    viewport.pixel_h = window_h;
    viewport.display_scale = display_scale > 0.0f ? display_scale : 1.0f;
    viewport.text_size_pct = 100;
    scale = nk_ui_scale_for_viewport(&viewport);
    canvas.logical_w = scale.logical_w;
    canvas.logical_h = scale.logical_h;
    logical = (double)scale.logical_w * (double)scale.logical_h;
    if (!(logical > 0.0)) return canvas;
    density = sqrt((double)NK_OVERLAY_CANVAS_PIXELS / logical);
    if (density < 1.0) density = 1.0;
    if (density >= (double)scale.density) return canvas;
    share = density / (double)scale.density;
    /* Rounded up, so the image holds the whole layout: at this density the window's logical
       size never needs more than its sides (a thousandth of a pixel is float noise, not a
       pixel more). The pages choose their layout by logical_w x logical_h all the same. */
    canvas.w = (int)ceil((double)window_w * share - 1e-3);
    canvas.h = (int)ceil((double)window_h * share - 1e-3);
    if (canvas.w < 1) canvas.w = 1;
    if (canvas.h < 1) canvas.h = 1;
    canvas.display_scale = (float)density;
    canvas.share = (float)share;
    return canvas;
}

void nk_overlay_host_unbind(NkOverlayHost *host) {
    if (host == NULL) return;
    nk_ui_sdlr_destroy(host->backend);
    host->backend = NULL;
    host->bound = NULL;
}

const struct NkUiSdlr *nk_overlay_host_backend(const NkOverlayHost *host) {
    return host != NULL ? host->backend : NULL;
}

size_t nk_overlay_host_font_bytes(const NkOverlayHost *host) {
    return host != NULL ? nk_ui_ttf_loaded_bytes(host->ttf) : 0u;
}

NkUiPadFamily nk_overlay_host_pad_family(const NkOverlayHost *host) {
    /* The launcher's Controls page asks the same of its own pad (#5091). */
    return host != NULL ? nk_ui_input_pad_family(&host->input.input) : NK_UI_PAD_NEUTRAL;
}

NkOverlayScreen nk_overlay_host_screen(const NkOverlayHost *host) {
    return host != NULL && host->state.open ? host->state.screen : NK_OVERLAY_SCREEN_MENU;
}

const NkOverlayVramView *nk_overlay_host_vram_view(const NkOverlayHost *host) {
    return host != NULL ? &host->state.vram : NULL;
}
