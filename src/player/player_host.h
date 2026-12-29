/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/* The player's host seam: what the launcher needs from the desktop it runs on
 * and that needs SDL, so it cannot live in src/core/nk_platform.h. The rest of
 * the player calls these instead of testing _WIN32, __APPLE__, __linux__ or
 * __ANDROID__ itself (docs/PLATFORM_PORTABILITY.md, "One platform seam"). A new
 * host (Android #360, macOS #329) changes this file and the nk_platform
 * backends, not the launcher's callers. */

#ifndef PLAYER_HOST_H
#define PLAYER_HOST_H

#include "player_state.h"
#include "setup_staging.h"

#include <SDL3/SDL.h>
#include <SDL3/SDL_dialog.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Launcher frame pacing. The event watch can run on another thread. The two
 * time counters are NULL unless the Android frame log is on. */
void player_host_frame_event(const SDL_Event *event, bool press);
uint64_t *player_host_wait_ns(void);
uint64_t *player_host_launcher_frame(SDL_Window *window, bool moving);
bool player_host_present(SDL_Renderer *renderer);

/* What a file picker is for; each kind has its own filters. */
typedef enum {
    PLAYER_HOST_PICK_DISC = 0,  /* a disc image or PSN package; one file */
    PLAYER_HOST_PICK_FONTS,     /* the PSP .pgf fonts; any number, one folder */
    PLAYER_HOST_PICK_SAVE,      /* Add a save (#1883): one save's folder, a folder picker */
    PLAYER_HOST_PICK_TEXPACK,   /* a title's texture pack: its folder, a folder picker */
    PLAYER_HOST_PICK_CHEAT_DB,  /* one CWCheat database */
    PLAYER_HOST_PICK_APK,       /* Build for Android (#3956): the Nakagawa APK; one file */
    PLAYER_HOST_PICK_ANDROID_FILE, /* an Android game's exported file (#4212); one file */
    PLAYER_HOST_PICK_TEXPACK_ZIP, /* a title's texture pack as a .zip (#4081); one file */
    PLAYER_HOST_PICK_INPUT_FILES   /* a game's own decrypted files (#4871); any number */
} PlayerHostPick;

/* Show the host's open-file picker for `what` (the folder picker for a save),
 * starting in start_folder (NULL: the host's choice), and call
 * callback(userdata, files, filter) when the user picks or cancels. SDL may call
 * it on another thread. start_folder must stay valid until the callback runs. */
void player_host_show_picker(PlayerHostPick what, SDL_Window *window,
                             const char *start_folder,
                             SDL_DialogFileCallback callback, void *userdata);

/* A document tree cannot be passed to the native save writer. The host owns
 * the prepared copy until RELEASE, including while the player asks Replace. */
typedef enum {
    PLAYER_SAVE_POLL = 0, PLAYER_SAVE_OPEN = 1, PLAYER_SAVE_RELEASE = 2, PLAYER_MOD_OPEN = 3
} PlayerSaveOperation;
typedef enum {
    PLAYER_SAVE_PENDING, PLAYER_SAVE_PREPARED, PLAYER_SAVE_CANCELLED,
    PLAYER_SAVE_UNAVAILABLE, PLAYER_SAVE_UNREADABLE
} PlayerSaveSelection;
/* path gets the copy's folder with PREPARED, and with UNREADABLE the word for the check that
 * refused it, "" when the host named none (player_app_save_copy_failed). */
PlayerSaveSelection player_host_save_folder(uint64_t request, PlayerSaveOperation operation,
                                             char *path, size_t capacity);

/* Copy to a folder (#4495). OPEN shows the system folder picker and then copies copy->zip into one
 * new folder there; RELEASE ends the copy at once. False while it goes on; true once it is over,
 * with what happened in *result, and the host then holds nothing. */
bool player_host_save_copy(PlayerSaveOperation operation, const PlayerSaveCopy *copy,
                           PlayerSaveCopyResult *result);

/* Ask the host's file manager to show the folder at path. False when it could
 * not be asked; SDL_GetError() then says why, when it knows. Windows hands an
 * existing folder to its shell, which reports its own failures, and refuses a
 * missing one or a file the same way; under SR_WINDOW_HIDDEN it only prints the
 * folder. Elsewhere SDL opens a file:// URL (xdg-open on Linux). */
bool player_host_open_folder(const char *path);

/* Whether this run was asked to put nothing on the desktop: SR_WINDOW_HIDDEN set, non-empty
 * and not "0", read as the runtime's presenters read it (src/rt/env_registry.h). The build
 * lock and the GPU selftest targets set it for every test and agent run. */
bool player_host_dialogs_hidden(void);

/* Every message box the player shows goes through here (tools/test_platform_seam.py holds
 * the rest of src/ to that). Shows the box as SDL_ShowMessageBox does and puts the chosen
 * button's ID in *button_id (-1: closed without one); false when SDL could not show it,
 * SDL_GetError() saying why. Under player_host_dialogs_hidden() no box opens and nothing
 * waits for a click: one stderr line, "[PLAYER] DIALOG_HIDDEN", carries the title and the
 * text, and the answer is what dismissing the box gives, the button flagged
 * SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT (-1 when none is), which the line names. */
bool player_host_show_message_box(const SDL_MessageBoxData *dialog, int *button_id);

/* A box with one OK button, the one SDL_ShowSimpleMessageBox shows, through
 * player_host_show_message_box. A box SDL could not show is named on stderr. */
void player_host_show_simple_message_box(SDL_MessageBoxFlags flags, const char *title,
                                         const char *message, SDL_Window *window);

/* Give the launcher window the app icon where the host does not take it from
 * the executable. Windows needs nothing: the executable carries the icon
 * (assets/brand/nakagawa.rc). */
void player_host_set_window_icon(SDL_Window *window);

/* Give this process the player's identity (#2006, NK_APP_* in src/core/nk_launch.h) before
 * SDL starts and before any window exists: the Windows AppUserModelID, so the launcher, every
 * game it starts and a pinned shortcut share one taskbar group, and SDL's app metadata (the
 * Wayland app ID and X11 class elsewhere). A refusal only costs the grouping; it is logged. */
void player_host_set_app_identity(void);
/* Notify LauncherActivity on SDL's thread. */
void player_host_startup(const char *stage);
bool player_host_can_register_invites(void);
bool player_host_handles_invites(void);
const char *player_host_register_invites(bool enable);
bool player_host_invite_forward(const char *root, const char *text);
bool player_host_invite_take(char *text, bool busy);
void player_host_invite_close(void);

/* Windows.Gaming.Input's complete list of hardware IDs, or zero if unavailable,
 * incomplete or too large. Read and close it on the event loop's thread (#4312). */
size_t player_host_controller_ids(uint16_t *vendors, uint16_t *products, size_t cap);
void player_host_close_controllers(void);

/* Write the renderer's current target to a BMP file at path: the --screenshot
 * capture and the UI regression harness's last frame. False when the pixels
 * could not be read or the file not written; SDL_GetError() says why. */
bool player_host_save_screenshot(SDL_Renderer *renderer, const char *path);

/* Keep read access to a seekable ISO. Otherwise the worker copies it. */
bool player_host_disc_document(const char *uri, char *path, size_t capacity,
                               char *name, size_t name_size);

/* Open, size and stage a Storage Access Framework document on the caller's
 * worker. The digest compares the copied bytes with the stream SDL read.
 * out_name, when given, receives the document's file name for a message, also
 * when the import fails after the name was learned: the name it is imported
 * under, else the display name its provider reported; empty when neither is known. */
bool player_host_import_content_uri(const char *uri, const char *dest_dir, bool font,
                                    PlayerStageImportOptions options,
                                    char *out_path, size_t out_path_size, char out_sha256[65],
                                    char *out_name, size_t out_name_size,
                                    char *error, size_t error_size);

/* The name player_host_import_content_uri would copy the document under, without opening it. */
bool player_host_document_name(const char *uri, char *name, size_t name_size);

/* A package build started, moved or ended (#5103; package_builder_host_state says what each
 * value is). Android keeps the build going in a foreground service, with a partial wake lock,
 * while the screen is off or another app is in front, and shows the title and percent in its
 * notification; the first start asks for notifications, and a refusal leaves the build running
 * without one. Called only when something changed. Other hosts do nothing. */
bool player_host_setup_notifications(bool show);
void player_host_build_state(bool running, const char *title, int percent, int process_id, bool setup);

/* Local play, or Online play with a server on the home network, was turned on (#5103): ask the
 * host for what the sockets need. Android 17 and later, for an app that targets it, block TCP and
 * UDP to the home network unless the user allows Nearby devices (ACCESS_LOCAL_NETWORK); the app
 * asks, with one sentence why, and the feature stays on either way. Other hosts, and Android
 * before 17, need nothing. */
void player_host_ask_local_network(void);

/* Whether sockets may reach the home network. False only on Android 17 and later
 * while ACCESS_LOCAL_NETWORK is refused. */
bool player_host_local_network_allowed(void);

#ifdef __cplusplus
}
#endif

#endif /* PLAYER_HOST_H */
