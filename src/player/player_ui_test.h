/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

/*
 * The scripted-event harness behind the player's UI regression tests
 * (tests/native/test_player_ui.py). A test runs the real player with
 * NK_UI_TEST_* environment settings: player_ui_test_next_event() turns its
 * event script into SDL events and harness actions, and
 * player_ui_test_report_frame() prints one [PLAYER_UI_TEST] record per frame
 * for the test to check. Only the UI-test player build defines
 * NK_PLAYER_UI_REGRESSION_TEST; the shipped player compiles none of this.
 *
 * This header is also the one seam between the harness and main.c. main.c
 * calls the player_ui_test_* hooks below without any #ifdef: the UI-test build
 * gets the real ones (player_ui_test.c), the shipped build gets empty inline
 * ones that the compiler drops, and PLAYER_UI_TEST_BUILD says which build it
 * is for the few places where the two builds differ.
 */

#ifndef NK_PLAYER_UI_TEST_H
#define NK_PLAYER_UI_TEST_H

#include "package_builder.h"
#include "player_state.h"
#include "ui/player_ui_nk.h"
#include "update_check.h"

#include <SDL3/SDL.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifdef NK_PLAYER_UI_REGRESSION_TEST
#define PLAYER_UI_TEST_BUILD 1
#else
#define PLAYER_UI_TEST_BUILD 0
#endif

/* A launch worker's synthetic slow start (NK_UI_TEST_SLOW_START_MS; always 0 in the shipped player). */
typedef struct PlayerUiTestLaunch {
    uint32_t slow_start_ms;
} PlayerUiTestLaunch;

/* One request in the form of package_builder.h's single-request native transport:
   RetroAchievements' leg (player_ach_http_thread_main) sends through it. */
typedef bool (*PlayerUiTestHttpRequest)(void *options, const char *url,
                                        const char *allowed_hosts, const char *method,
                                        const char *content_type, const void *body,
                                        size_t body_size, PackageHttpResponse *response);

#ifdef NK_PLAYER_UI_REGRESSION_TEST

/* Harness actions, carried in SDL_EVENT_USER's code. Only the first has a number, far below the
   player's own codes; the others count on from it, so a new step needs none. */
enum {
    PLAYER_UI_TEST_ACTION_WAIT_MS = -20260926,
    PLAYER_UI_TEST_ACTION_WAIT_VIEW,
    PLAYER_UI_TEST_ACTION_ASSERT_CONSENT,
    PLAYER_UI_TEST_ACTION_ASSERT_VIEW,
    PLAYER_UI_TEST_ACTION_ASSERT_GAME_RUNNING,
    PLAYER_UI_TEST_ACTION_START_SYNTHETIC_BUILD,
    PLAYER_UI_TEST_ACTION_INVALIDATE_AND_START_SYNTHETIC_BUILD,
    PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_FAILURE,
    PLAYER_UI_TEST_ACTION_INVALIDATE_PACKAGE_CACHE,
    PLAYER_UI_TEST_ACTION_WAIT_PACKAGE_STATUS,
    PLAYER_UI_TEST_ACTION_WAIT_REPORT,
    PLAYER_UI_TEST_ACTION_GAME_EXIT,
    PLAYER_UI_TEST_ACTION_WAIT_UPDATE,
    PLAYER_UI_TEST_ACTION_WAIT_LAID_OUT,
    PLAYER_UI_TEST_ACTION_WAIT_MUSIC,
    PLAYER_UI_TEST_ACTION_PICK_FILE,
    PLAYER_UI_TEST_ACTION_PICK_HOLD,
    PLAYER_UI_TEST_ACTION_WITH_NEXT,
    PLAYER_UI_TEST_ACTION_PICK_HELD,
    PLAYER_UI_TEST_ACTION_ASSERT_DEVICE_RESETS,
    PLAYER_UI_TEST_ACTION_WAIT_OUTDATED_SCAN,
    PLAYER_UI_TEST_ACTION_MODAL_EXPOSE,
    PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RETURN,
    PLAYER_UI_TEST_ACTION_MODAL_EXPOSE_AFTER_RIGHT,
    PLAYER_UI_TEST_ACTION_CLIPBOARD,
    PLAYER_UI_TEST_ACTION_VIRTUAL_PAD,
    PLAYER_UI_TEST_ACTION_OTHER_PACKAGE_BUILD,
    PLAYER_UI_TEST_ACTION_JOB_RESULT,
    PLAYER_UI_TEST_ACTION_CARD_BUILD,
    PLAYER_UI_TEST_ACTION_ASK_ADD_BUILD,
    PLAYER_UI_TEST_ACTION_CARD_OVER_QUESTION,
    PLAYER_UI_TEST_ACTION_WAIT_NEWS,
    PLAYER_UI_TEST_ACTION_ENHANCEMENT_ARRIVES,
    PLAYER_UI_TEST_ACTION_SETTINGS_WRITABLE,
    PLAYER_UI_TEST_ACTION_WINDOW_MINIMIZED,
    PLAYER_UI_TEST_ACTION_PRESENT_FAILS,
    PLAYER_UI_TEST_ACTION_RELEASE_REMOVAL,
    PLAYER_UI_TEST_ACTION_RELEASE_BUILD_DISC,
    PLAYER_UI_TEST_ACTION_RELEASE_HOLD,
    PLAYER_UI_TEST_ACTION_WAIT_DISC_CHECK,
    PLAYER_UI_TEST_ACTION_WAIT_COVER_ART,
    PLAYER_UI_TEST_ACTION_WAIT_SAVES_COPY,
    PLAYER_UI_TEST_ACTION_QUEUE_BEHIND_BUILD_CHECK,
    PLAYER_UI_TEST_ACTION_SYNC_DURING_BUILD_CHECK,
    PLAYER_UI_TEST_ACTION_BUILD_RUNNING_CARD,
    PLAYER_UI_TEST_ACTION_GAME_STOPPING,
    PLAYER_UI_TEST_ACTION_KEY_DOWN_TO,
    PLAYER_UI_TEST_ACTION_ANDROID_BUILD_FAILS,
    PLAYER_UI_TEST_ACTION_VPAD,
    PLAYER_UI_TEST_ACTION_CONTENT_RELEASE,
    PLAYER_UI_TEST_ACTION_FINISH_ORIGINAL_BUILD,
    PLAYER_UI_TEST_ACTION_OTHER_LAUNCHER_OFFLINE,
    PLAYER_UI_TEST_ACTION_WAIT_ONLINE_CHECK,
    PLAYER_UI_TEST_ACTION_PAD_DOWN_TO,
    PLAYER_UI_TEST_ACTION_KEY_UP_TO,
    PLAYER_UI_TEST_ACTION_WAIT_READY,
};

#define UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURES 8

/* Package-status worker thread starts the script asked to fail, by attempt number. */
extern unsigned g_ui_test_package_status_thread_create_attempts;
extern unsigned g_ui_test_fail_package_status_thread_create_on_attempts[
    UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURES];
extern unsigned g_ui_test_fail_package_status_thread_create_count;
/* The titles whose package-status thread start fails, and how often each has. */
#define UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURE_TITLES 8
extern unsigned g_ui_test_fail_package_status_thread_create_for_counts[
    UI_TEST_MAX_PACKAGE_STATUS_THREAD_CREATE_FAILURE_TITLES];
/* The next UI, when it draws the library, so a frame record can read its model. */
extern const PlayerUiNk *g_ui_test_next_ui;
/* A WAIT_PACKAGE_FAILURE step in progress: which title, and how many failures. */
extern bool g_ui_test_waiting_for_package_failure;
extern char g_ui_test_wait_package_failure_disc[MAX_DISC_ID_LEN];
extern unsigned g_ui_test_wait_package_failure_target;

bool player_ui_test_parse_positive_u64(const char *text, uint64_t *value);
bool player_ui_test_parse_fail_attempts(const char *text);
bool player_ui_test_parse_fail_titles(const char *text);
bool player_ui_test_fail_thread_create_for_game(const GameRecord *game);
int player_ui_test_fail_title_index(const char *disc_id);
/* The next scripted event: 1 with *event filled, 0 at the end, -1 on a bad step. */
int player_ui_test_next_event(const char *script, size_t *cursor, SDL_Event *event);
bool player_ui_test_start_synthetic_build(PlayerApp *app, unsigned game_index);
const char *player_ui_test_view_name(PlayerView view);
/* script_step is how many steps of the script the run has taken: the test harness stops a
   run whose script stays on one step too long, however slowly its frames come. */
void player_ui_test_report_frame(int frame_number, const PlayerApp *app,
                                 SDL_Renderer *renderer, bool running,
                                 uint64_t started_ns, uint64_t render_elapsed_ns,
                                 uint64_t validation_calls,
                                 const char *invalid_disc_message,
                                 unsigned script_step);

/* One run's harness state, kept here rather than in main() locals. */
typedef struct PlayerUiTest {
    const char *events;
    const char *screenshot_path;
    const char *error_code;
    const char *iso_path;
    bool wait_background;
    bool mode;               /* a --ui-test-* option was given */
    bool failed;
    bool quit_queued;
    size_t event_cursor;
    unsigned script_step;    /* the script's steps taken so far, in every frame record */
    int frame;
    bool waiting_for_time;       /* WAIT_MS */
    bool waiting_for_time_only;  /* WAIT_ONLY_MS */
    int wait_clock_frame;        /* WAIT_MS with NK_UI_TEST_CLOCK_STEP_MS: the frame that ends it on that clock */
    int wait_time_frame;         /* the frame in which the last WAIT_MS ended */
    bool wait_deadline_seen;     /* WAIT_MS has latched wait_build_check_round */
    int wait_late_frame;         /* the last frame in which a WAIT_MS had late work, or -1 */
    uint64_t wait_build_check_round; /* latest package-check round seen at WAIT_MS deadline */
    uint64_t build_check_round;      /* running package-check round, or 0 */
    uint64_t package_status_round;   /* latest package-check round started */
    bool build_check_runs, player_count_runs;   /* player_ui_test_note_work */
    /* WAIT_OUTDATED_SCAN: until the outdated-games scan has been applied, with the time and
       frame it began, for its report */
    bool waiting_for_outdated_scan;
    uint64_t wait_started_ms;
    int wait_started_frame;
    bool waiting_for_view;
    bool waiting_for_package_status;
    NkRuntimePackageStatus wait_package_status_target;
    bool waiting_for_report;
    uint32_t wait_report_mask;   /* bit n set: PlayerReportPhase n ends the wait */
    bool waiting_for_update;     /* WAIT_UPDATE: until app->update.phase is the target */
    PlayerUpdatePhase wait_update_target;
    bool waiting_for_news;
    NkNewsState wait_news_target;
    bool waiting_for_layout;     /* WAIT_LAID_OUT: until a frame after it is laid out */
    bool waiting_for_ready;      /* WAIT_READY: until every final button drawn accepts a press */
    /* WAIT_DISC_CHECK: until no disc check runs or waits and a frame after the last one
       ended is laid out; wait_layout_frame is the frame count when one last ran */
    bool waiting_for_disc_check;
    /* WAIT_COVER_ART: the same, and until no cover is fetched, read or measured either */
    bool waiting_for_cover_art;
    bool waiting_for_saves_copy; /* WAIT_SAVES_COPY: until the script holds a copy of saves at its first block */
    /* WAIT_ONLINE_CHECK: until CHECK NOW was taken, no line is still checking, and a frame
       after that is laid out; wait_layout_frame as for WAIT_DISC_CHECK */
    bool waiting_for_online_check;
    bool waiting_for_music;      /* WAIT_MUSIC: until the launcher music is in a state */
    int wait_music_state;        /* the PlayerUiMusicState that ends the wait */
    int wait_layout_frame;       /* the frame count when WAIT_LAID_OUT began */
    unsigned down_presses;       /* KEY_DOWN_TO: Down presses so far */
    uint64_t wait_deadline;
    uint64_t wait_view_mask;
    uint64_t wait_view_ms;       /* WAIT_VIEW: its time, which starts again while the tools arrive */
    uint64_t wait_view_received; /* and how many bytes of them it has seen */
    bool fake_game_running;
    bool modal_expose_before_render;
    bool window_minimized;   /* WINDOW_MINIMIZED or WINDOW_AWAY until WINDOW_RESTORED */
    bool window_undrawn;     /* WINDOW_AWAY until WINDOW_RESTORED */
    bool frames_refused;     /* PRESENT_FAILS above 0 until PRESENT_FAILS=0 */
    char *drop_data;         /* a scripted file drop's data, until its event is handled */
    SDL_Texture *render_target;
    uint64_t first_frame_started_ns;
    uint64_t first_frame_validation_count;
    uint64_t frame_started_ns;
    uint64_t frame_validation_count;
} PlayerUiTest;

/* The package-status worker's catalog-reload stress state (--ui-test-catalog-reload-*). */
typedef struct PlayerUiTestCatalog {
    SDL_Semaphore *start;
    SDL_Semaphore *done;
    unsigned repetitions;
    unsigned status_checks;
    bool status_mismatch;
} PlayerUiTestCatalog;

void player_ui_test_init(PlayerUiTest *t);
/* Takes one command-line option when it is a --ui-test-* one. */
bool player_ui_test_parse_arg(PlayerUiTest *t, const char *arg);
/* After the command line: checks the environment settings and pairs. */
void player_ui_test_check_environment(PlayerUiTest *t);
static inline bool player_ui_test_active(const PlayerUiTest *t) { return t->mode; }
static inline bool player_ui_test_failed(const PlayerUiTest *t) { return t->failed; }
static inline bool player_ui_test_game_faked(const PlayerUiTest *t) {
    return t->mode && t->fake_game_running;
}
/* The flags the run's window would have: minimised while the script says so. */
static inline SDL_WindowFlags player_ui_test_window_flags(const PlayerUiTest *t) {
    return t->mode && t->window_minimized ? SDL_WINDOW_MINIMIZED : 0;
}
/* Whether the run draws nothing now, as the launcher with a minimised window. */
static inline bool player_ui_test_window_undrawn(const PlayerUiTest *t) { return t->mode && t->window_undrawn; }
/* Puts a synthetic state onto a loaded app: card images, a fake running game, a
   synthetic error. */
void player_ui_test_prepare_app(PlayerUiTest *t, PlayerApp *app);
void player_ui_test_apply_motion(const PlayerUiTest *t, PlayerApp *app);
void player_ui_test_apply_update_settings(PlayerApp *app);
/* NK_UI_TEST_CONNECTION_MAY_CHARGE=1: the connection may charge for data, as Android can say. */
bool player_ui_test_connection_may_charge(void);
void player_ui_test_set_next_ui(const PlayerUiNk *next_ui);
void player_ui_test_report_startup(const PlayerUiTest *t, const PlayerUiNk *next_ui);
/* The scripted run draws into its own target; false when that cannot be made. */
bool player_ui_test_create_target(PlayerUiTest *t, SDL_Renderer *renderer, int width,
                                  int height);
void player_ui_test_destroy_target(PlayerUiTest *t, SDL_Renderer *renderer);
void player_ui_test_begin_first_frame(PlayerUiTest *t);
void player_ui_test_end_first_frame(PlayerUiTest *t, const PlayerApp *app,
                                    SDL_Renderer *renderer, const char *invalid_disc_message);
void player_ui_test_report_update_phase(const PlayerUiTest *t, const PlayerApp *app);
/* The regression build writes its problem report under this folder (the sandbox lies inside the
   repository, which the report tool refuses) and leaves the toolchain check (up to 90 s) out; NULL elsewhere. */
const char *player_ui_test_report_data_root(void);
/* True when the script asked the Problem report worker thread to fail to start. */
bool player_ui_test_fail_report_thread_create(void);
bool player_ui_test_fail_remove_thread_create(void);
/* One frame's scripted step: the waits, the assertions and the next event. A script confirms as a
   person does, once `seen` says that the page is on the screen; WITH_NEXT's second press doesn't wait. */
void player_ui_test_step_script(PlayerUiTest *t, PlayerApp *app, SDL_Window *window, bool *running,
                                bool background_pending, bool seen);
/* Every frame, before the script's step: the work that a WAIT_MS also waits for. */
void player_ui_test_note_work(PlayerUiTest *t, uint64_t build_check_round,
                              uint64_t package_status_round, bool player_count_runs);
void player_ui_test_event_handled(PlayerUiTest *t, const SDL_Event *event);
void player_ui_test_begin_frame(PlayerUiTest *t, SDL_Window *window, PlayerApp *app);
/* The length of this frame, or NK_UI_TEST_CLOCK_STEP_MS. */
uint32_t player_ui_test_frame_delta(const PlayerUiTest *t, uint32_t delta_ms);
void player_ui_test_end_frame(PlayerUiTest *t, const PlayerApp *app, SDL_Renderer *renderer,
                              bool running, const char *invalid_disc_message);
/* The launcher's factory reset restarts a new copy; a scripted run says it skipped it. */
bool player_ui_test_skip_factory_restart(const PlayerUiTest *t);

/* One automatic package rescan skipped after a scripted cache invalidation. */
bool player_ui_test_take_cache_rescan_deferral(void);
bool player_ui_test_drop_worker_event(void);

/* The package-status worker. */
void player_ui_test_delay_package_status_worker(bool (*closing)(void *user));
/* Holds the folder-size worker as a large folder would, until it is cancelled. */
void player_ui_test_delay_storage_worker(SDL_AtomicInt *cancel);
void player_ui_test_package_gate_wait(const GameRecord *game);
void player_ui_test_package_handoff(const GameRecord *game, bool removing, bool joined);
void player_ui_test_package_gate_release(void);
void player_ui_test_package_gate_destroy(void);
void player_ui_test_report_build_check_start(const PlayerApp *app, const PlayerUiNk *ui,
                                             int index, bool forced);
void player_ui_test_catalog_begin(PlayerUiTestCatalog *c);
void player_ui_test_catalog_run_worker(PlayerUiTestCatalog *c, const GameRecord *game,
                                       NkRuntimePackageStatus status, const char *root);
void player_ui_test_catalog_release(PlayerUiTestCatalog *c);
void player_ui_test_catalog_report(PlayerUiTestCatalog *c, NkRuntimePackageStatus status);
void player_ui_test_catalog_drive(PlayerUiTestCatalog *c);
bool player_ui_test_fail_package_check_thread(int index, const GameRecord *game);
void player_ui_test_report_post_build_validation(int status, const char *reason,
                                                 uint64_t job_session_generation,
                                                 uint64_t current_session_generation);
void player_ui_test_report_post_build_transition(PlayerApp *app, const char *disc_id,
                                                 int current_index);
void player_ui_test_hold_disc_check(void);
/* NK_UI_TEST_BUILD_DISC_HOLD=<ms>: the disc check before a build stays in its first read, as on a
   drive that does not answer, until RELEASE_BUILD_DISC and that much longer. Cancel does not end it. */
void player_ui_test_hold_build_disc_check(void);
/* Before each removal's thread starts: a release belongs to one removal. */
void player_ui_test_begin_removal(void);
/* The removal's thread is joined; stopped says that it ended early at a safe point. */
void player_ui_test_removal_ended(bool stopped);
/* NK_UI_TEST_REMOVE_HOLD_MS holds the worker for a time or until RELEASE_REMOVAL. Stop cancels either. */
void player_ui_test_hold_removal(SDL_AtomicInt *stop);
/* The host file picker, answered by the script's PICK_FILE=<path> the way SDL answers it: the
   callback runs on a thread of its own, as SDL's dialog thread calls it on Windows. False, and
   the picker stays open, until the script has picked a file. After PICK_HOLD it is true at once:
   the harness keeps the request open, up to two of them, for a later PICK_HELD to answer. */
bool player_ui_test_answer_picker(SDL_DialogFileCallback callback, void *userdata);
/* A picker that opened, kept until a later player_ui_test_answer_open_picker finds the script's
   answer. As on Android, a second one is refused at once while it is open. */
void player_ui_test_open_picker(SDL_DialogFileCallback callback, void *userdata, bool disc);
void player_ui_test_answer_open_picker(void);
/* A PC has no Android package inbox: the folder that stands for it in this run, or NULL. */
static inline const char *player_ui_test_package_inbox(void) {
    return getenv("NK_UI_TEST_PACKAGE_INBOX");
}
/* A picked file reached the player's own handling; says whether that ran on the main thread. */
void player_ui_test_report_pick_taken(const char *what);
void player_ui_test_delay_screenshot(void);
/* The raw NK_UI_TEST_SLOW_START_MS setting, or NULL. */
const char *player_ui_test_slow_start_text(void);
void player_ui_test_slow_start(const PlayerUiTestLaunch *launch);
/* Stands for a drive that does not answer (#6031): while NK_UI_TEST_ACH_SLOW_DISCS=<n> has some
   left, the read of an unsupported game's disc image takes more than a second and fails. */
bool player_ui_test_disc_fails_slowly(void);
/* A look for unsupported games' saved unlocks ended, and none comes before wait_ms. */
void player_ui_test_report_unsupported_look(uint32_t wait_ms);
/* The launch worker starts: whether the launcher held no music stream then. */
void player_ui_test_report_launch_worker(bool launcher_audio_closed);
/* What the launch was prepared to start: its package, play mode and cheats. */
void player_ui_test_report_launch_work(const PlayerLaunchWork *work);
/* The frame loop dropped a UI action the expose redraw held, because its game or page was
   gone (#4555): the disc ID it named, empty when none, and the developer log's newest line,
   the one the drop wrote (#4782). */
void player_ui_test_report_held_action_dropped(const PlayerApp *app, const char *disc_id);

/* Hooks where the UI-test build reports or answers instead of acting. */
void player_ui_test_report_quit_dialog(const SDL_MessageBoxData *dialog);
bool player_ui_test_messagebox_fails(void);
/* NK_UI_TEST_WINDOW_STATE: minimized, maximized or full-screen, which the dummy video driver
   has no window for; the window's own flags without it. */
SDL_WindowFlags player_ui_test_front_flags(SDL_WindowFlags flags);
void player_ui_test_report_window_front(bool restored);
bool player_ui_test_window_fails(void);
void player_ui_test_report_open_url(const char *url);
void player_ui_test_report_copied_details(bool copied, const char *report);
PackageHttpOpen player_ui_test_update_transport(void);
PackageHttpOpen player_ui_test_cover_art_transport(void);
bool player_ui_test_cover_art_no_transport(void);
bool player_ui_test_cover_art_no_client(void);
/* Steam artwork (#2810): every request answered from NK_UI_TEST_STEAM_ART_DIR, never sent. */
NkSteamArtGet player_ui_test_steam_art_get(void);
/* And its key's store: the file NK_UI_TEST_STEAM_ART_STORE names, so that a next run finds the
   key, or no store without it. Never the PC's credential store. */
bool player_ui_test_steam_art_store_available(void);
bool player_ui_test_steam_art_store_read(char *key, size_t key_size);
bool player_ui_test_steam_art_store_write(const char *key);
bool player_ui_test_steam_art_store_delete(void);
PackageHttpOpen player_ui_test_adhoc_list_transport(void);
PackageHttpOpen player_ui_test_adhoc_status_transport(void);
bool player_ui_test_adhoc_list_no_transport(void);
PackageHttpOpen player_ui_test_cheat_db_transport(void);
PackageHttpOpen player_ui_test_news_transport(void);
/* "Check online features" (#4759): whether its connection to a relay may be opened, and the time
   one feature gets (NK_UI_TEST_ONLINE_CHECK_LIMIT_MS shortens it). */
bool player_ui_test_relay_check_allowed(const char *host, unsigned lobby_port);
uint32_t player_ui_test_online_check_limit_ms(uint32_t limit_ms);
/* NK_UI_TEST_ACH_DIR enables the client with an in-memory token store. Answers come from
   its files or the test's server on 127.0.0.1 when NK_UI_TEST_HTTP_PORT is set. */
PlayerUiTestHttpRequest player_ui_test_achievements_transport(void);
bool player_ui_test_achievements_from_files(void);
bool player_ui_test_credential_read(char *username, size_t username_size, char *token,
                                    size_t token_size);
bool player_ui_test_credential_write(const char *username, const char *token);
bool player_ui_test_credential_delete(void);
bool player_ui_test_update_signing_keys(NkUpdateSigningKeys *out, bool *handled);
/* SDL virtual gamepads (VPAD_* steps, NK_UI_TEST_VPADS): the pads connected at start are
   attached before the launcher chooses its pad, and the launcher opens no other pad. */
void player_ui_test_attach_start_pads(const PlayerUiTest *t);
bool player_ui_test_pad_allowed(SDL_JoystickID id);

#else /* shipped player: the hooks do nothing */

typedef struct PlayerUiTest { char unused; } PlayerUiTest;
typedef struct PlayerUiTestCatalog { char unused; } PlayerUiTestCatalog;

static inline void player_ui_test_init(PlayerUiTest *t) { (void)t; }
static inline bool player_ui_test_parse_arg(PlayerUiTest *t, const char *arg) {
    (void)t; (void)arg;
    return false;
}
static inline void player_ui_test_check_environment(PlayerUiTest *t) { (void)t; }
static inline bool player_ui_test_active(const PlayerUiTest *t) { (void)t; return false; }
static inline bool player_ui_test_failed(const PlayerUiTest *t) { (void)t; return false; }
static inline bool player_ui_test_game_faked(const PlayerUiTest *t) { (void)t; return false; }
static inline SDL_WindowFlags player_ui_test_window_flags(const PlayerUiTest *t) {
    (void)t;
    return 0;
}
static inline bool player_ui_test_window_undrawn(const PlayerUiTest *t) { (void)t; return false; }
static inline void player_ui_test_prepare_app(PlayerUiTest *t, PlayerApp *app) {
    (void)t; (void)app;
}
static inline void player_ui_test_apply_motion(const PlayerUiTest *t, PlayerApp *app) {
    (void)t; (void)app;
}
static inline void player_ui_test_apply_update_settings(PlayerApp *app) { (void)app; }
static inline bool player_ui_test_connection_may_charge(void) { return false; }
static inline void player_ui_test_set_next_ui(const PlayerUiNk *next_ui) { (void)next_ui; }
static inline void player_ui_test_report_startup(const PlayerUiTest *t,
                                                 const PlayerUiNk *next_ui) {
    (void)t; (void)next_ui;
}
static inline bool player_ui_test_create_target(PlayerUiTest *t, SDL_Renderer *renderer,
                                                int width, int height) {
    (void)t; (void)renderer; (void)width; (void)height;
    return true;
}
static inline void player_ui_test_destroy_target(PlayerUiTest *t, SDL_Renderer *renderer) {
    (void)t; (void)renderer;
}
static inline void player_ui_test_begin_first_frame(PlayerUiTest *t) { (void)t; }
static inline void player_ui_test_end_first_frame(PlayerUiTest *t, const PlayerApp *app,
                                                  SDL_Renderer *renderer,
                                                  const char *invalid_disc_message) {
    (void)t; (void)app; (void)renderer; (void)invalid_disc_message;
}
static inline void player_ui_test_report_update_phase(const PlayerUiTest *t,
                                                      const PlayerApp *app) {
    (void)t; (void)app;
}
static inline const char *player_ui_test_report_data_root(void) { return NULL; }
static inline bool player_ui_test_fail_report_thread_create(void) { return false; }
static inline bool player_ui_test_fail_remove_thread_create(void) { return false; }
static inline void player_ui_test_note_work(PlayerUiTest *t, uint64_t build_check_round,
                                            uint64_t package_status_round,
                                            bool player_count_runs) {
    (void)t; (void)build_check_round; (void)package_status_round; (void)player_count_runs;
}
static inline void player_ui_test_step_script(PlayerUiTest *t, PlayerApp *app,
                                              SDL_Window *window, bool *running,
                                              bool background_pending, bool seen) {
    (void)t; (void)app; (void)window; (void)running; (void)background_pending; (void)seen;
}
static inline void player_ui_test_event_handled(PlayerUiTest *t, const SDL_Event *event) {
    (void)t; (void)event;
}
static inline uint32_t player_ui_test_frame_delta(const PlayerUiTest *t, uint32_t delta_ms) {
    (void)t;
    return delta_ms;
}
static inline void player_ui_test_begin_frame(PlayerUiTest *t, SDL_Window *window, PlayerApp *app) {
    (void)t; (void)window; (void)app;
}
static inline void player_ui_test_end_frame(PlayerUiTest *t, const PlayerApp *app,
                                            SDL_Renderer *renderer, bool running,
                                            const char *invalid_disc_message) {
    (void)t; (void)app; (void)renderer; (void)running; (void)invalid_disc_message;
}
static inline bool player_ui_test_skip_factory_restart(const PlayerUiTest *t) {
    (void)t;
    return false;
}
static inline bool player_ui_test_take_cache_rescan_deferral(void) { return false; }
static inline bool player_ui_test_drop_worker_event(void) { return false; }
static inline void player_ui_test_delay_package_status_worker(bool (*closing)(void *user)) {
    (void)closing;
}
static inline void player_ui_test_delay_storage_worker(SDL_AtomicInt *cancel) { (void)cancel; }
static inline void player_ui_test_catalog_begin(PlayerUiTestCatalog *c) { (void)c; }
static inline void player_ui_test_package_gate_wait(const GameRecord *game) { (void)game; }
static inline void player_ui_test_package_gate_release(void) {}
static inline void player_ui_test_package_gate_destroy(void) {}
static inline void player_ui_test_report_build_check_start(const PlayerApp *app,
                                                           const PlayerUiNk *ui,
                                                           int index, bool forced) {
    (void)app; (void)ui; (void)index; (void)forced;
}
static inline void player_ui_test_catalog_run_worker(PlayerUiTestCatalog *c,
                                                     const GameRecord *game,
                                                     NkRuntimePackageStatus status,
                                                     const char *root) {
    (void)c; (void)game; (void)status; (void)root;
}
static inline void player_ui_test_catalog_release(PlayerUiTestCatalog *c) { (void)c; }
static inline void player_ui_test_catalog_report(PlayerUiTestCatalog *c,
                                                 NkRuntimePackageStatus status) {
    (void)c; (void)status;
}
static inline void player_ui_test_catalog_drive(PlayerUiTestCatalog *c) { (void)c; }
static inline bool player_ui_test_fail_package_check_thread(int index,
                                                            const GameRecord *game) {
    (void)index; (void)game;
    return false;
}
static inline void player_ui_test_report_post_build_validation(
    int status, const char *reason, uint64_t job_session_generation,
    uint64_t current_session_generation) {
    (void)status; (void)reason; (void)job_session_generation;
    (void)current_session_generation;
}
static inline void player_ui_test_report_post_build_transition(PlayerApp *app,
                                                               const char *disc_id,
                                                               int current_index) {
    (void)app; (void)disc_id; (void)current_index;
}
static inline void player_ui_test_hold_disc_check(void) {}
static inline void player_ui_test_hold_build_disc_check(void) {}
static inline void player_ui_test_begin_removal(void) {}
static inline void player_ui_test_removal_ended(bool stopped) { (void)stopped; }
static inline void player_ui_test_hold_removal(SDL_AtomicInt *stop) { (void)stop; }
static inline bool player_ui_test_answer_picker(SDL_DialogFileCallback callback,
                                                void *userdata) {
    (void)callback; (void)userdata;
    return false;
}
static inline void player_ui_test_open_picker(SDL_DialogFileCallback callback, void *userdata,
                                              bool disc) {
    (void)callback; (void)userdata; (void)disc;
}
static inline void player_ui_test_answer_open_picker(void) {}
static inline const char *player_ui_test_package_inbox(void) { return NULL; }
static inline void player_ui_test_report_pick_taken(const char *what) { (void)what; }
static inline void player_ui_test_delay_screenshot(void) {}
static inline const char *player_ui_test_slow_start_text(void) { return NULL; }
static inline void player_ui_test_slow_start(const PlayerUiTestLaunch *launch) {
    (void)launch;
}
static inline bool player_ui_test_disc_fails_slowly(void) { return false; }
static inline void player_ui_test_report_unsupported_look(uint32_t wait_ms) { (void)wait_ms; }
static inline void player_ui_test_report_launch_worker(bool launcher_audio_closed) {
    (void)launcher_audio_closed;
}
static inline void player_ui_test_report_launch_work(const PlayerLaunchWork *work) {
    (void)work;
}
static inline void player_ui_test_report_held_action_dropped(const PlayerApp *app,
                                                             const char *disc_id) {
    (void)app;
    (void)disc_id;
}
static inline void player_ui_test_report_quit_dialog(const SDL_MessageBoxData *dialog) {
    (void)dialog;
}
static inline bool player_ui_test_messagebox_fails(void) { return false; }
static inline SDL_WindowFlags player_ui_test_front_flags(SDL_WindowFlags flags) { return flags; }
static inline void player_ui_test_report_window_front(bool restored) { (void)restored; }
static inline bool player_ui_test_window_fails(void) { return false; }
static inline void player_ui_test_report_open_url(const char *url) { (void)url; }
static inline void player_ui_test_report_copied_details(bool copied, const char *report) {
    (void)copied; (void)report;
}
static inline PackageHttpOpen player_ui_test_update_transport(void) { return NULL; }
static inline PackageHttpOpen player_ui_test_cover_art_transport(void) { return NULL; }
static inline bool player_ui_test_cover_art_no_transport(void) { return false; }
static inline bool player_ui_test_cover_art_no_client(void) { return false; }
static inline NkSteamArtGet player_ui_test_steam_art_get(void) { return NULL; }
static inline bool player_ui_test_steam_art_store_available(void) { return false; }
static inline bool player_ui_test_steam_art_store_read(char *key, size_t key_size) {
    (void)key; (void)key_size;
    return false;
}
static inline bool player_ui_test_steam_art_store_write(const char *key) {
    (void)key;
    return false;
}
static inline bool player_ui_test_steam_art_store_delete(void) { return false; }
static inline PackageHttpOpen player_ui_test_adhoc_list_transport(void) { return NULL; }
static inline PackageHttpOpen player_ui_test_adhoc_status_transport(void) { return NULL; }
static inline bool player_ui_test_adhoc_list_no_transport(void) { return false; }
static inline PackageHttpOpen player_ui_test_cheat_db_transport(void) { return NULL; }
static inline PackageHttpOpen player_ui_test_news_transport(void) { return NULL; }
static inline bool player_ui_test_relay_check_allowed(const char *host, unsigned lobby_port) {
    (void)host;
    (void)lobby_port;
    return true;
}
static inline uint32_t player_ui_test_online_check_limit_ms(uint32_t limit_ms) { return limit_ms; }
static inline PlayerUiTestHttpRequest player_ui_test_achievements_transport(void) {
    return NULL;
}
static inline bool player_ui_test_achievements_from_files(void) { return false; }
static inline bool player_ui_test_credential_read(char *username, size_t username_size,
                                                  char *token, size_t token_size) {
    (void)username; (void)username_size; (void)token; (void)token_size;
    return false;
}
static inline bool player_ui_test_credential_write(const char *username, const char *token) {
    (void)username; (void)token;
    return false;
}
static inline bool player_ui_test_credential_delete(void) { return false; }
static inline bool player_ui_test_update_signing_keys(NkUpdateSigningKeys *out, bool *handled) {
    (void)out;
    *handled = false;
    return false;
}
static inline void player_ui_test_attach_start_pads(const PlayerUiTest *t) { (void)t; }
static inline bool player_ui_test_pad_allowed(SDL_JoystickID id) { (void)id; return true; }

#endif /* NK_PLAYER_UI_REGRESSION_TEST */

#endif /* NK_PLAYER_UI_TEST_H */
