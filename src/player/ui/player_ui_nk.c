/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "player_ui_nk.h"
#include "scr_shared.h"

#include "player_state.h"
#include "player_host.h"
#include "../../rt/ace.h"
#include "cover_art.h"
#include "player_ui_art.h"
#include "player_ui_music.h"
#include "player_ui_snd0.h"
#include "player_ui_sound.h"
#include "player_ui_test.h"
#include "iso_reader.h"
#include "nk_adhoc_lan_host.h"
#include "nk_adhoc_relay.h"
#include "adhoc_servers.h"
#include "nk_cheats.h"
#include "nk_platform.h"
#include "nk_psp_keystore.h"   /* nk_secure_zero */
#include "nk_shared_helpers.h"
#include "nk_portable.h"
#include "nk_ui_input.h"
#include "nk_ui_text.h"
#include "nk_ui_theme.h"
#include "nk_ui_widgets.h"
#include "backend/nk_ui_sdlr.h"

#include <SDL3/SDL.h>
#ifdef NK_PLAYER_UI_REGRESSION_TEST
#include "nk_ui_draw.h" /* the frame's runs, for the detail panel's report */
#endif

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "launcher_secret.h"  /* the hidden moment and Love All */
#include "launcher_themes.h"  /* the launcher's colour themes */

typedef char launcher_theme_ids_fit_the_settings[
    LAUNCHER_THEME_ID_MAX == PLAYER_THEME_ID_MAX &&
    LAUNCHER_THEME_UNLOCK_MAX == PLAYER_THEME_UNLOCK_MAX ? 1 : -1];

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* The achievement rows the title page drew this frame, for the regression report after it. */
static const PlayerUiAchievementRow *g_title_achievement_rows;
static size_t g_title_achievement_count;
#endif

/* Smooth motion's value on a game's page while that game runs its 60 FPS game logic. */
#define ENHANCED_SMOOTH_AT_60_VALUE NK_UI_STR(ADAPTER_SMOOTH_AT_60)

/* Status colours, from the theme's tokens. */
#define PLAYER_UI_READY (nk_ui_theme_n1()->ready)
#define PLAYER_UI_WARNING (nk_ui_theme_n1()->warning)
#define PLAYER_UI_INFO (nk_ui_theme_n1()->info)
#define PLAYER_UI_TITLE_CAP MAX_LIBRARY_GAMES
#define PLAYER_UI_PREREQ_CAP PACKAGE_BUILDER_MAX_PREREQUISITES
/* A blocking check's reason (up to its 2048-byte message) and the next step. */
#define PLAYER_UI_BLOCKED_REASON_MAX 2304

/* Build identity for the About page, injected by the Makefile and CMake:
   SOURCE_DATE_EPOCH when the build sets it, else the source commit's time. */
#ifndef NK_PLAYER_BUILD_EPOCH
#define NK_PLAYER_BUILD_EPOCH (-1LL)
#endif
#ifndef NK_PLAYER_BUILD_COMMIT
#define NK_PLAYER_BUILD_COMMIT ""
#endif

/* The backups the Saves dialog keeps (#1883), newest first. */
#define PLAYER_UI_SAVES_LIST_CAP PLAYER_SAVES_PAGE_BACKUPS
typedef char player_ui_saves_lines_match[PLAYER_UI_SAVES_UNIT_CAP == PLAYER_SAVES_PAGE_LINES ? 1 : -1];
/* The page waits this long for its list before it is shown without: on an ordinary drive it is
   there by then, and nothing flickers. */
#define PLAYER_UI_SAVES_LIST_WAIT_MS 50u
/* The graphics preset's note: room for both refusal paragraphs (player_app_graphics_preset_note). */
#define PLAYER_UI_PRESET_NOTE_CAP 512

/* One title-page inbox check (#4498): its own copy of the game and its own stop. */
typedef struct PlayerUiInboxJob {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt rechecking; /* the check found a change since `previous` */
    GameRecord game;
    char root[NK_MAX_PATH];
    char library[NK_MAX_PATH]; /* the library file Remove reads again */
    const char *inbox;
    NkInboxCopy copy;
    NkAndroidInboxReport previous;
    NkAndroidInboxReport report;
    unsigned file_serial;      /* the exported files unpacked before this check started */
} PlayerUiInboxJob;

/* One look for saves an older Nakagawa wrote after the move (#5919). */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    SDL_AtomicInt asked;  /* the check asked whether to go on: it is at its first folder */
    bool asked_reported;
    uint32_t frames;      /* frames shown before the worker started */
#endif
    PlayerOlderSavesCheck check;
} PlayerUiOlderSavesJob;
/* Copy to a folder: the private ZIP, made and read back on a worker. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt percent;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    SDL_AtomicInt held;           /* the test's hold has begun */
#endif
    uint64_t done_bytes, total_bytes; /* the worker's */
    PlayerSaveCopyWork work;
} PlayerUiSaveCopyJob;

/* What the Saves page reads, on a worker: first its list (#6100), then the game's older folder, for a
   save to bring in (#6085), and last how full the shared stick is, which walks all of it (#5716). */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt listed; /* `page` is read, and the worker is done with it */
    SDL_AtomicInt looked; /* the same of `offer` */
    bool list, look, room; /* what it was started for */
    bool taken;           /* `page` went to the page */
    bool look_taken;      /* and `offer` */
    char disc_id[NK_MAX_DISC_ID_LEN];
    PlayerSavesPage page;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    SDL_AtomicInt asked;  /* it asked whether to go on: it is in the old folder */
    bool asked_reported;
    bool again;              /* the page had a list before this one */
    bool waits_reported;
    SDL_AtomicInt question;  /* the page has asked something since (player_ui_saves_list_hold) */
#endif
    PlayerBringInLook offer;
    PlayerSavesWatch room_watch;
    bool has_usage;
    PlayerStickUsage usage;
} PlayerUiSavesReadJob;

/* The Saves page's Bring in, Back up, Restore or Add a save: the copy, on a worker. */
typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    SDL_AtomicInt closing;
    SDL_AtomicInt percent; /* -1 until the copy begins */
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    SDL_AtomicInt held;    /* the test's hold has begun */
    bool held_reported;
#endif
    bool bring_in;         /* `bringing`, else `saves` */
    PlayerBringInWork bringing;
    PlayerSavesWork saves;
    char name[NK_MAX_PATH]; /* what the card names: the save or the backup's date */
} PlayerUiSavesJob;

/* Room for the words a saves action puts before player_state.c's own in the Saves page's status. */

typedef struct {
    SDL_Thread *thread;
    SDL_AtomicInt done, cancel, percent;
    PlayerApp *app; /* only the saves walk needs a snapshot */
    int index;
    char path[NK_MAX_PATH], digest[65];
    uint64_t bytes;
    int64_t image_bytes;
    bool measured;
} PlayerCopyJob;

typedef struct {
    PlayerGameIdentity game;
    uint64_t played, next_read;
    char path[NK_MAX_PATH], sha1[41], last_played[32];
    bool running, open, confirm, unread;
    char image_size[48], save_size[48], hash[65];
    const char *note;
    PlayerCopyJob *job;
} PlayerCopyPage;

struct PlayerUiNk {
    PlayerOpening opening;
    SDL_Window *window;     /* the launcher window: Settings reads its display's refresh rate */
    bool clock_held;        /* frames are drawn at held_clock_s, not the time of day (#2124) */
    double held_clock_s;
    NkUi *ui;
    NkUiSdlr *backend;
    NkUiTtf *ttf;
    NkUiTextBackend text;
    NkUiSdlInput input;
    NkUiRouter *router;
    struct {
        struct PlayerUiInboxJob *job; /* the check running now, or NULL */
        GameRecord game;              /* the game `report` is for */
        NkAndroidInboxReport report;
        NkInboxCopy copy;
        bool report_valid;            /* `report` is a finished check of `game` */
        bool checked_this_visit;      /* a check started on this title-page visit finished */
        bool visit;                   /* the title page is open */
        unsigned file_serial;         /* the exported-file jobs this page already looked after */
        unsigned report_file_serial;  /* `report`'s job's file_serial */
        uint64_t next_ms;             /* when to look at the inbox again */
        bool unreadable_logged;       /* the log has said that the inbox can't be read */
        char logged[64];              /* the page's last ANDROID_GAME_PAGE line */
    } inbox_check;
    PlayerUiOlderSavesJob *older_saves_job; /* the check running now, or NULL */
    PlayerUiSavesReadJob *saves_read_job;   /* the reading running now, or NULL */
    PlayerUiSavesJob *saves_job;            /* the work on the saves running now, or NULL */
    PlayerUiSaveCopyJob *save_copy_job; /* the worker making a copy's ZIP, or NULL */
    NkUiViewport viewport;
    int system_scale_pct;
    bool launcher_fullscreen_choice;
    Uint64 next_power_ms;
    Uint64 clock_minute;
    size_t library_page;
    PlayerUiSection settings_section;
    UiKeyboard settings_search;
    char settings_query[64];
    UiKeyboardPaste settings_paste;
    bool settings_portrait;
    NkUiId settings_return;
    NkUiId section_focus, game_focus;
    PlayerUiCollectionRow *collection_rows;
    size_t collection_capacity;
    bool collection_details, collection_setup;
    PlayerCollectionPhase collection_phase;
    int enhanced_tab;       /* session UI state; never serialized with player settings */
    PlayerUiGamePage game_page;
    PlayerCopyPage copy;
    /* Each sheet can be reached from more than one place. Remember the
       incoming edge until Back, including the control that opened it. */
    PlayerUiGamePage game_parent[PLAYER_UI_GAME_PAGE_COUNT];
    NkUiId game_return[PLAYER_UI_GAME_PAGE_COUNT];
    bool remember_android;
    size_t game_picture;
    bool library_list, library_menu, library_jump, library_filters;
    PlayerUiFilter library_filter;
    /* The art rest: the card focus rests on and since when, and the game whose
       picture is behind the library (SIZE_MAX: none) and when it stopped being
       shown, so it is kept while it fades out. */
    size_t rest_index;
    double rest_since_s;
    size_t backdrop_index;
    double backdrop_hidden_s;
    PlayerUiTitle titles[PLAYER_UI_TITLE_CAP];
    /* The library grid in its sort order: indices into titles, no demos; while
       the find box is open, only the games that match. */
    size_t library_grid[PLAYER_UI_TITLE_CAP];
    size_t library_grid_count;
    size_t library_game_total;
    /* The library's find box: open, what is typed, and whether SDL's text
       input is on for it. */
    bool find_open;
    char find_query[64];
    UiKeyboard find_keyboard;  /* edits find_query (#2206) */
    UiKeyboardPaste find_paste; /* the last paste, said under the box until the next edit */
    bool find_text_input;
    bool text_box_press;         /* the press that is down began on it */
    /* The key a text box took the press of, and whether another one repeats: a key held since
       before the box opened, or since the page before, types and deletes nothing in it. */
    SDL_Keycode typing_key;
    bool typing_stale;
    /* The control the box focuses, on the first frame that lays it out. */
    NkUiId find_focus;
    /* The nickname editor (#2197): open (the first-launch prompt, or Settings >
       Nickname), what is typed and its on-screen keyboard, whether the last Done
       was refused, the control the next frame focuses (0 for none), and the
       control focus returns to after it. */
    bool nickname_open;
    bool nickname_first_launch;
    bool nickname_is_server;
    bool nickname_is_port;      /* Online play's port offset (#1139) */
    bool nickname_is_local_play; /* with nickname_is_server: Local play's host address (#4085) */
    bool nickname_is_ra_user;   /* RetroAchievements' sign-in form: its username (#1316) */
    bool nickname_is_ra_password; /* its password, shown as stars */
    bool nickname_is_steam_key;   /* the SteamGridDB API key (#2810), shown as stars */
    bool nickname_is_cheat_search;
    bool nickname_is_steam_text;  /* the text Find artwork searches for */
    char steam_art_key[NK_STEAM_ART_KEY_MAX + 1u]; /* from the editor's Done until main.c takes it */
    bool nickname_refused;
    UiKeyboardPaste nickname_paste; /* the last paste, said until the next edit (#4542) */
    NkUiId nickname_focus;
    NkUiId nickname_return_focus;
    char nickname_text[PLAYER_UI_RA_PASSWORD_MAX + 1u];
    UiKeyboard nickname_keyboard;
    /* RetroAchievements' sign-in form (#1316): what SIGN IN sends once. It lives only here,
       is wiped as soon as the form's page closes or SIGN IN takes it, and at exit. */
    PlayerUiSignInForm ra_form;
    char status_text[PLAYER_UI_TITLE_CAP][256];
    char older_save_text[PLAYER_UI_TITLE_CAP][192];
    const char *image_labels[PLAYER_UI_TITLE_CAP];
    char library_page_label[64];
    char flow_title[NK_MAX_TITLE_LEN + NK_MAX_DISC_ID_LEN + 16];
    /* The build screen's model on this frame: 1 the package is written, 0 it is
       building, -1 the frame drew no build screen. */
    int build_built;
    int build_checking;
    int build_details;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    bool test_no_start_note; /* the title page drawn last had a recorded does-not-start (#5355) */
    const NkUiDrawList *test_draw;     /* the last frame, whole until the next begins */
#endif
    /* The build card's scrolling, kept for the build whose session_generation is
       build_scroll_session: a new build starts it again. */
    PlayerUiBuildScroll build_scroll;
    uint64_t build_scroll_session;
    PlayerUiPrereqItem prereq_items[PLAYER_UI_PREREQ_CAP];
    char version_line[64];
    char data_root_line[NK_MAX_PATH + 48]; /* About: which data folder is in use */
    char wizard_detail[160];
    char wizard_blocked[PLAYER_UI_BLOCKED_REASON_MAX];
    char settings_resolution[32];
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    char settings_resolution_reported[32];
#endif
    char disc_reason[PLAYER_UI_BLOCKED_REASON_MAX];
    char disc_profile[512];
    /* The files-to-add count line (#308): for the disc being added (game-found
       card and wizard), and for the selected library title. */
    char input_summary[128];
    char title_input_summary[128];
    char title_local_play_line[256];
    char title_record_line[256];
    char record_space[32];
    uint64_t record_space_next_ms;
    char settings_controller[160];
    char settings_online_play_row[160];
    char settings_online_play_status[320];
    char settings_online_play_port[8];
    char settings_online_play_card_host[NK_ADHOC_SERVER_MAX_LEN + 1u];
    char settings_local_play_sentence[256];
    char settings_local_play_card_line[384];
    /* The Online play picker's rows (#1139): the shipped servers, then the list's. */
    PlayerUiOnlineServer settings_online_play_servers[PLAYER_UI_ONLINE_PLAY_SERVERS_MAX];
    /* The graphics preset's note on the main Settings page (#2150). */
    char settings_preset_note[PLAYER_UI_PRESET_NOTE_CAP];
    char performance_parts[PLAYER_SPARES_COUNT][256]; /* the part names Performance mode's page lists */
    char settings_interface_size[16];
    char settings_saves[NK_MAX_PATH];
    /* The play mode on the open title's page: what it turns on, and its last session, read
       at most every two seconds (the runtime writes the report when a game ends). */
    /* Every part named, with the 60 FPS and smooth-motion words (192) and a culling
       package's problem (PlayerTitleEnhancement.cull_problem, 160, after a 41-character
       sentence): the line is never cut. */
    char ace_line[PLAYER_PART_COUNT * 64 + 192 + 256 + 64];
    char package_notice[PLAYER_PACKAGE_NOTICE_CAP]; /* the open title's unused package files */
    char enhanced_smooth_sentence[160];  /* the Smooth motion row's words under 60 FPS logic */
    char ace_last_session[200];
    char ace_last_disc[NK_MAX_DISC_ID_LEN];
    double ace_last_read_s;
    /* Settings > Enhanced: the title's name and the rows' "Library (16x)" words. */
    char enhanced_title[160];
    char enhanced_mode[48];
    const char *enhanced_modes[4];
    char enhanced_values[PLAYER_UI_ENHANCED_ROWS][48];
    char texpack_value[200];
    char title_render_scale[96];   /* a title's Enhanced page: "Library (2x)", "3x", "3x (held)" */
    char texpack_sentence[sizeof(((PlayerTexturePackInfo *)0)->error) +
                          sizeof(NK_UI_STR(ADAPTER_TEXPACK_REFUSAL_DETAILS))];
    char texpack_zip_value[64];
    char texpack_zip_sentence[sizeof(((PlayerTexturePackInfo *)0)->error) +
                              sizeof(NK_UI_STR(ADAPTER_TEXPACK_REFUSAL_DETAILS)) +
                              sizeof(NK_UI_STR(ADAPTER_TEXPACK_ZIP_IN_USE))];
    char enhanced_library_values[PLAYER_UI_ENHANCED_ROWS][48];
    char settings_tools[PLAYER_UI_SETTINGS_TOOLS][192];
    /* The factory reset check's folders, looked up when the check opens. */
    char reset_folders[PLAYER_UI_RESET_FOLDERS][NK_MAX_PATH];
    size_t reset_folder_count;
    bool reset_folders_ready;
    char reset_size[32];
    char reset_extra_size[32];
    /* Bundled project licence documents present on disk, cached while on VIEW_PREREQ_ABOUT. */
    bool bundled_license_docs[PLAYER_UI_LICENSE_DOC_COUNT];
    bool bundled_license_docs_ready;
    bool last_move_page;
    bool last_performance_page;      /* the last frame drew Settings > Performance mode */
    bool last_license_doc_open;
    char update_folder[NK_MAX_PATH];
    char update_data_folder[NK_MAX_PATH];
    char report_path[NK_MAX_PATH];
    char report_lines[PLAYER_UI_REPORT_LINES][112];
    char report_log[PLAYER_UI_REPORT_LOG_LINES][PLAYER_LOG_REPORT_LINE_MAX];
    char update_notice[96];
    char pad_bindings[PLAYER_UI_CONTROLLER_CONTROLS][128];
    PlayerUiTouchEditor touch_editor;
    float touch_per_mm;
    InputBindingGlyph pad_glyphs[PLAYER_UI_CONTROLLER_CONTROLS];
    char pad_scope[96];
    char pad_status[400];
    char pad_deadzone[48];
    char pad_trigger[48];
    char pad_aim[32];            /* "Mouse aim: Off" (#1791) */
    char pad_aim_speed[32];      /* "Speed 100%" */
    char pad_aim_smoothing[32];  /* "Smoothing 0%" */
    char pad_second[40];         /* "Second stick: Off" (#1791) */
    char pad_second_buttons[PLAYER_UI_CONTROLLER_STICK_KEYS][64]; /* "Up: Triangle" */
    char pad_second_points[2][32];   /* "Dead zone 30%", "Presses at 50%" */
    char pad_live[PLAYER_UI_CONTROLLER_LIVE_LINES][96];
    PlayerView last_view;   /* the view drawn last, for the focus a Settings page returns to */
    unsigned press_screen;  /* the screen a pointer press can still finish on */
    unsigned open_page;     /* the page drawn last: another one opens at its top */
    unsigned flow_screen;   /* which flow screen drew last; 0 outside them */
    NkUiId job_focus;       /* the progress card's focus before the cancel question */
    unsigned job_screen;
    NkUiId pre_flow_focus;  /* the library focus to give back on leaving */
    int pre_flow_game_count; /* titles in the library when the flow opened */
    PlayerUiTitleFocus title_focus;
    /* The requested Ace variant while its own package check runs. */
    GameRecord ace_build;
    char ace_offer_disc[MAX_DISC_ID_LEN]; /* visible on this visit to the title */
    /* The title whose pending offer this frame draws (-1: none), counted as seen at the
       frame's end when player_ui_title_offer_seen says so; and whether the window is seen
       (player_ui_nk_set_window_seen). */
    int ace_offer_unseen;
    bool window_seen;
    bool prompts_loaded;
    NkUiPromptImages prompt_images;  /* Kenney glyphs; empty ones keep the geometry */
    PlayerUiArt *art;                /* disc ICON0 / PIC1, decoded at run time */
    PlayerUiSounds *sounds;          /* optional launcher sounds (ui_sounds) */
    PlayerUiAccess *access;          /* the window for a screen reader; NULL: not served */
    PlayerUiMusic *music;            /* optional launcher music (launcher_music, #2207) */
    PlayerUiSnd0 *snd0;              /* the open game page's SND0.AT3 (launcher_game_music) */
    size_t snd0_index;               /* the game whose page this frame shows, or SIZE_MAX */
    int snd0_reported;               /* the last PlayerUiSnd0State written to the log */
    bool window_unfocused;           /* the launcher window lost input focus */
    int music_reported;              /* the last PlayerUiMusicState written to the log */
    int pending_sound;               /* a PlayerUiSound for this frame, or -1 */
    NkUiId sound_focus;              /* focus after the last frame, for the move sound */
    /* Draw on change (#4027): the frame the window shows, whether the next one is presented
       whatever it shows, and whether the last one was presented. */
    PlayerLauncherShown shown;
    bool present_requested;
    uint64_t drawn_page;    /* player_ui_nk_page_key of the page the last frame drew; 0 when none was shown */
    uint64_t drawn_ns;      /* when that frame was on the screen */
    bool last_presented;
    bool about_drawn;                 /* About was visible in this frame */
    uint32_t presented_count;        /* frames presented since the window opened */
    uint32_t present_failures;       /* frames SDL refused to present since the last shown */
    /* The title page and every dialog it opens share the same image (#4811). */
    PlayerGameIdentity title_game;
    /* Remove from library (#1304): the title the dialog is for, what it lists,
       and the saves box, which every dialog opens unticked. */
    PlayerRemovalPlan remove_plan;
    struct PlayerUiRemoveSizes *remove_sizes; /* the worker that adds the plan's sizes (#5531) */
    bool remove_sized;                        /* the plan has its sizes */
    char remove_progress[96];
    PlayerUiRemoveItem remove_items[PLAYER_UI_REMOVE_ITEM_CAP];
    size_t remove_item_count;
    bool remove_delete_saves;
    bool remove_delete_disc_copy;
    bool remove_focus_pending;
    PlayerNoBackup remove_no_backup;   /* the dialog asks about a backup that failed (#5807) */
    /* Saves (#1883): the title the dialog is for, its backups newest first and
       the page shown, the question it asks, and what the last action did. */
    NkUiId saves_focus;                 /* focus to give next frame, or 0 */
    bool saves_waiting_pick;            /* Add a save opened the folder picker */
    bool saves_listed;                  /* the page has a list; until then it says nothing of the saves */
    bool saves_list_due;                /* it is to be read (again); what is shown stays until then */
    bool saves_room_due;                /* the same of the stick's room: not after a backup alone */
    bool saves_closing;                 /* the launcher closes: nothing is read any more */
    bool saves_has;
    bool saves_part_unread;
    uint64_t saves_bytes;
    PlayerSaveBackup saves_list[PLAYER_UI_SAVES_LIST_CAP];
    size_t saves_list_count;
    size_t saves_total;
    bool saves_backups_unread;
    size_t saves_first;
    PlayerUiSavesRow saves_rows[PLAYER_UI_SAVES_ROW_CAP];
    char saves_when[PLAYER_UI_SAVES_ROW_CAP][96];
    char saves_detail[PLAYER_UI_SAVES_ROW_CAP][64];
    PlayerUiSavesAsk saves_ask;
    size_t saves_ask_row;
    char saves_ask_path[NK_MAX_PATH];   /* the folder a replacing Add a save copies */
    char saves_ask_name[72];
    bool saves_ask_other_name;          /* the save's foreign name was confirmed (#2744) */
    PlayerSavesPlace saves_place;
    /* The shared stick without its record, or the record without its stick: nothing is offered
       (#5943). */
    bool saves_part_missing;
    bool saves_read_blocked;   /* read while a game started or ran, which can change the saves */
    char saves_unit_text[PLAYER_UI_SAVES_UNIT_CAP][NK_MAX_PATH + 64];
    const char *saves_units[PLAYER_UI_SAVES_UNIT_CAP];
    size_t saves_unit_count;
    size_t saves_units_more;
    char saves_units_note[NK_MAX_PATH + 320];
    bool saves_unsure;
    char saves_stick_usage[128];
    char saves_stick_low[PLAYER_STICK_LARGEST_CAP * (NK_MAX_PATH + 40u) + 256u];
    char saves_units_problem[NK_MAX_PATH * 2 + 128]; /* holds a whole recovery path */
    char saves_refused_text[PLAYER_UI_SAVES_UNIT_CAP][NK_SAVEDATA_EVENT_NAME_MAX]; /* #4850 */
    const char *saves_refused[PLAYER_UI_SAVES_UNIT_CAP];
    size_t saves_refused_count;
    size_t saves_refused_more;
    char saves_kept_text[PLAYER_UI_SAVES_UNIT_CAP][NK_MAX_PATH]; /* the game's kept copies */
    const char *saves_kept[PLAYER_UI_SAVES_UNIT_CAP];
    size_t saves_kept_count;
    size_t saves_kept_more;
    /* What the look in the game's old folder found, once it has an answer: empty until then. */
    NkMemstickBringLook saves_look;
    bool saves_look_known;
    char saves_look_disc[NK_MAX_DISC_ID_LEN];
    /* The question and note for its offer, with each copy's date (#4585). */
    char saves_bring_in_question[NK_MAX_PATH + 160];
    char saves_bring_in_note[320];
    char saves_bring_in_problem[256];
    /* What a saves action says first (PLAYER_SAVES_STATUS_LEAD_MAX, which each action checks
       its own words against), then all that player_state.c left in the action's `error`, a
       buffer of PLAYER_ERROR_DETAILS_MAX. So no status is cut: a restore's ends with the saves
       this page does not show. */
    char saves_status[PLAYER_SAVES_STATUS_LEAD_MAX + PLAYER_ERROR_DETAILS_MAX];
    PlayerUiNoteKind saves_status_kind;
    /* What is said of it until the new list is there, when the line also speaks of the list; else "". */
    char saves_status_now[PLAYER_SAVES_STATUS_LEAD_MAX + PLAYER_ERROR_DETAILS_MAX];
    /* Cheats (#2639): the title the panel is for, its list (cheat_db.h), the page shown and
       why the last change was refused. The title page's button counts the cheats a launch
       applies; that count is read when the page shows another game or the panel was opened,
       never every frame. */
    NkCheatPanel cheats;
    char cheats_query[64];
    size_t cheats_matches;
    size_t cheats_details;
    uint32_t cheats_on, cheats_refused;
    NkUiId cheats_focus;                /* focus to give next frame, or 0 */
    PlayerUiCheatsRow cheats_rows[NK_CHEATS_MAX_CHEATS];
    char cheats_lead[PLAYER_UI_CHEATS_LEAD_SIZE];
    char cheats_note[256];
    char cheats_status[NK_CHEATS_REASON_MAX + 96];
    PlayerUiNoteKind cheats_status_kind;
    char cheats_label[48];
    bool cheats_offered;                /* the title page shown last offers Cheats */
    char cheats_label_disc[NK_MAX_DISC_ID_LEN];
    bool cheats_label_stale;
    unsigned cheats_label_installs;     /* app->cheat_db.installs at the count */
    uint32_t cheats_label_on;
    /* Add to Steam (#2152): the title the dialog is for, what it found (Steam, the
       accounts, the shortcut), the account chosen and what the last add did. */
    PlayerSteamPlan steam_plan;
    size_t steam_chosen;
    NkUiId steam_focus;                 /* focus to give next frame, or 0 */
    char steam_account_labels[PLAYER_UI_STEAM_ACCOUNT_CAP][PLAYER_STEAM_NAME_MAX + 16];
    const char *steam_accounts[PLAYER_UI_STEAM_ACCOUNT_CAP];
    char steam_command[NK_MAX_PATH + PLAYER_STEAM_OPTIONS_MAX];
    char steam_blocked[640];
    char steam_status[NK_MAX_PATH + 400];
    PlayerUiNoteKind steam_status_kind;
    /* Find artwork (#2810): the question over a picture that is there, what the last save came to,
       and the stage focus was last given for. */
    bool steam_art_ask;
    char steam_art_note[NK_MAX_PATH + 160];
    PlayerUiNoteKind steam_art_note_kind;
    unsigned steam_art_screen;
    /* Build for Android (#3956): the title the dialog is for and the focus to give next
       frame. What it shows comes from app->android_export each frame. */
    char android_title[sizeof(((GameRecord *)0)->title_name) + 128];
    NkUiId android_focus;
    PlayerAndroidExportState android_shown;  /* the state drawn last frame */
    bool android_more;                       /* the result card shows the export's folder */
    /* STOP GAME asks first: the title page the question was asked from. */
    bool stop_focus_pending;
    bool leave_focus_pending;   /* the library's Back question (PLAYER_UI_ROUTE_LEAVE) */
    /* "Add this game build?" (PLAYER_UI_ROUTE_ADD_BUILD) is open; Back closing it is Cancel, as
       is a press that began and ended beside its card. */
    bool add_build_pushed;
    bool add_build_focus_pending;
    bool pointer_down;
    bool add_build_press_beside;
    /* "Tell me when a newer version is out?" (PLAYER_UI_ROUTE_UPDATE_QUESTION) is open; Back
       closing it is No. */
    bool update_question_pushed;
    /* "Nakagawa 0.1.2 is out" (PLAYER_UI_ROUTE_ONLINE_UPDATE) is open; Back closing it cancels
       the launch, as Back does while the launch still waits for the check (#5839). */
    bool online_update_pushed;
    bool online_update_focus_pending;
    bool online_start_waiting;
    bool online_start_back;
    /* The older-build prompt or launch reminder (PLAYER_UI_ROUTE_REBUILD) is
       open; Back closing it answers with the second choice. */
    bool rebuild_pushed;
    bool rebuild_focus_pending;
    PlayerUiRebuildOp rebuild_origin;
    char rebuild_text[256];
    char rebuild_notice[96];
    size_t notice_index, notice_count;
    char library_notice[PLAYER_LIBRARY_NOTICES_MAX];
    char verify_notice[96];     /* the library's disc check line */
    /* A rebuilding card's status word with its progress ("Rebuilding 40%"),
       or a queued card's with its place ("Queued 2 of 4"). */
    char rebuild_word[PLAYER_UI_TITLE_CAP][32];
    /* A queued card's sentence with its place in the build queue. */
    char queue_detail[PLAYER_UI_TITLE_CAP][160];
    /* The build queue screen (PLAYER_UI_ROUTE_QUEUE): its page, its rows, and
       the game whose button keeps focus after a move or a removal. */
    size_t queue_first;
    PlayerUiQueueRow queue_rows[PLAYER_UI_QUEUE_ROW_CAP];
    struct { /* what each row last showed */
        char disc[MAX_DISC_ID_LEN];
        char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    } queue_shown[PLAYER_UI_QUEUE_ROW_CAP];
    char queue_status[PLAYER_UI_QUEUE_ROW_CAP][32];
    char queue_names[PLAYER_UI_QUEUE_ROW_CAP][384];
    char queue_follow_disc[MAX_DISC_ID_LEN];
    char queue_follow_variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    NkUiId queue_follow_base;
    NkUiId queue_follow_button;  /* a button below the rows that takes the focus next, or 0 */
    char build_queue_line[96];   /* the build card's "2 more games wait..." */
    /* The card the library focuses next: a game by its index, or whatever is at a place in the
       grid as shown (library_focus_by_place): the removed game's, or the page's first. */
    bool library_focus_pending;
    bool library_focus_by_place;
    size_t library_focus_index;
    /* The titles this frame shows (player_ui_nk_shown_titles). */
    int shown_titles[PLAYER_UI_SHOWN_TITLES_MAX];
    size_t shown_count;
    char cover_data_root[NK_MAX_PATH];
    /* The hidden moment (launcher_secret.h): the code's presses, the moment playing and the
       shapes it draws, the last frame's clock (the moment's handover to Love All), what the
       next frame starts, and whether anything still moves (the loop then draws at the
       display rate). secret_allowed is false while a game starts or runs. */
    LauncherSecretDetector secret_detector;
    LauncherMoment secret_moment;
    LauncherMomentShapes secret_shapes;
    double secret_prev_s;
    bool secret_allowed;
    bool secret_found;
    bool secret_animating;
    PlayerUiRoute secret_last_route;
    int16_t *secret_jingle;          /* the jingle's samples, made on first use */
    size_t secret_jingle_samples;
    /* Love All: whether the last frame drew it, whether the list rolls by itself, since when,
       a scroll asked for, and where the list is, which Settings opened over it leaves alone. */
    bool love_all_drawn;
    bool love_all_rolling;
    double love_all_since_s;
    bool love_all_scroll_set;
    float love_all_scroll;
    const LauncherTheme *theme_drawn;  /* the launcher theme the frames are drawn with */
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    bool icon_reported[PLAYER_UI_TITLE_CAP];
    bool cover_reported[PLAYER_UI_TITLE_CAP];
    char cover_cache_reported[384];
    char status_reported[PLAYER_UI_TITLE_CAP][32]; /* the status word last printed */
    char play_reported[PLAYER_UI_TITLE_CAP][16];   /* the play mode badge last printed */
    /* Settings > Enhanced as last printed: the title, mode and sentence, then "|key=value" for each
       part, whose value is at most enhanced_values' 48 bytes. Sized by the part count, so one more
       part cannot cut the line short. */
    char enhanced_reported[PLAYER_PART_COUNT * 64 + 256];
    char enhanced_layout_reported[1024];
    char enhanced_panel_reported[1024]; /* the detail panel's text as last printed */
    char package_notice_reported[PLAYER_PACKAGE_NOTICE_CAP]; /* package_notice as last printed */
    char ace_line_reported[PLAYER_PART_COUNT * 64 + 192 + 256 + 64]; /* ace_line as last printed */
    char enhancement_tag_reported[PLAYER_UI_TITLE_CAP][16]; /* the ENHANCEMENTS tag printed */
    /* the global preset's page note: "value=<label>|note=" and the whole note */
    char preset_note_reported[PLAYER_UI_PRESET_NOTE_CAP + 64];
    int disc_reported_view;  /* the game-found card whose rows were printed, or -1 */
#endif
    bool ready;
};

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Compile-time check in the C99 form: the reported play line holds the whole ace_line, so the
   copy that reports it cannot cut it short (#4783). */
typedef char player_ui_ace_line_reported_fits_check[
    (sizeof(((struct PlayerUiNk *)0)->ace_line_reported) >=
     sizeof(((struct PlayerUiNk *)0)->ace_line)) ? 1 : -1];
#endif

/* The clip reader: PSP_GAME/SND0.AT3 from the user's disc image, read into memory
   only (player_ui_snd0.h); a disc without one is silent, and so is a library path that
   names a Windows device, which is never opened and is refused by name at launch. */
static PlayerUiSnd0ReadResult player_ui_read_snd0(const char *iso_path, uint8_t **bytes,
                                                  size_t *size, void *user,
                                                  bool (*cancel)(void *), void *cancel_user) {
    NkIconStatus status;
    (void)user;
    status = nk_iso_read_bounded_entry(iso_path, PLAYER_UI_SND0_PATH,
                                       PLAYER_UI_SND0_MAX_FILE_BYTES, bytes, size,
                                       cancel, cancel_user);
    if (status == NK_ICON_OK) return PLAYER_UI_SND0_READ_OK;
    return status == NK_ICON_ERR_MISSING || status == NK_ICON_ERR_INVALID_PARAM ||
                   status == NK_ICON_ERR_DEVICE_PATH
               ? PLAYER_UI_SND0_READ_MISSING
               : PLAYER_UI_SND0_READ_FAILED;
}

/* Read stills or the silent clip from the user's disc image. */
static void player_ui_read_disc_art(const char *iso_path, unsigned wanted,
                                    uint8_t **icon, size_t *icon_size,
                                    uint8_t **picture, size_t *picture_size) {
    if (wanted == PLAYER_UI_ART_MOVIE) {
        (void)nk_iso_read_bounded_entry(iso_path, NK_ISO_ICON1_PATH, PLAYER_UI_ICON_MAX_BYTES,
                                        icon, icon_size, NULL, NULL);
        return;
    }
    NkIsoImageData icon_data;
    NkIsoImageData picture_data;
    unsigned iso_wanted = 0u;
    if ((wanted & PLAYER_UI_ART_ICON) != 0u) iso_wanted |= NK_ISO_ART_ICON;
    if ((wanted & PLAYER_UI_ART_PICTURE) != 0u) iso_wanted |= NK_ISO_ART_PICTURE;
    nk_iso_read_game_art(iso_path, iso_wanted, &icon_data, &picture_data);
    *icon = icon_data.status == NK_ICON_OK ? icon_data.data : NULL;
    *icon_size = icon_data.status == NK_ICON_OK ? icon_data.size : 0u;
    if (icon_data.status != NK_ICON_OK) free(icon_data.data);
    *picture = picture_data.status == NK_ICON_OK ? picture_data.data : NULL;
    *picture_size = picture_data.status == NK_ICON_OK ? picture_data.size : 0u;
    if (picture_data.status != NK_ICON_OK) free(picture_data.data);
}

static void player_ui_set_error(char *out, size_t out_size, const char *message) {
    if (out == NULL || out_size == 0u) return;
    snprintf(out, out_size, "%s", message != NULL ? message : NK_UI_STR(ADAPTER_UI_INIT_FAILED));
}

/* The launcher's display rule (the profile folder as "~"), applied to a
   string the page will shorten itself; nk_ui applies it again when it draws. */
static void player_ui_display_in_place(char *text, size_t size) {
    char shown[NK_MAX_PATH];
    if (text == NULL || size == 0u || strlen(text) >= sizeof(shown)) return;
    (void)player_display_text(text, shown, sizeof(shown));
    snprintf(text, size, "%s", shown);
}

/* The path is UTF-8 (SDL_GetBasePath), so it opens through nk_fopen_utf8: the
   narrow fopen reads it in the ANSI code page on Windows (nk_platform.h). */
static bool player_ui_file_exists(const char *path) {
    FILE *file;
    if (path == NULL || path[0] == '\0') return false;
    file = nk_fopen_utf8(path, "rb");
    if (file == NULL) return false;
    fclose(file);
    return true;
}

static bool player_ui_join_path(const char *root, const char *relative,
                                char *out, size_t out_size) {
    if (root == NULL || relative == NULL || out == NULL || out_size == 0u) {
        return false;
    }
    char separator = nk_platform_path_separator();
    return nk_shared_path_join(out, out_size, root, relative,
                               separator == '\\' ? '\\' : '/',
                               NK_SHARED_PATH_JOIN_IF_LEFT_NEEDS_SEPARATOR,
                               NK_SHARED_PATH_REQUIRE_POSITIVE_LENGTH);
}

/* The fonts and the music track are read from beside the player only: `make
   player` and every install stage them there. A player never parses a font or a
   track from its working folder, which a shortcut or file association may set to
   any folder (a Downloads folder). The regression build alone, run from the
   source tree without staged assets, reads them from there; a test can turn that
   off to see what a release build does. */
static bool player_ui_assets_from_working_folder(void) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    return getenv("NK_UI_TEST_ASSETS_BESIDE_ONLY") == NULL;
#else
    return false;
#endif
}

/* The Japanese face and the Korean one after it (5.8 MB and 4.6 MB of the 11 MB set) are each
   read only when a text first needs a character no face read before has (#4027); every other
   face is read now. */
static bool player_ui_register_font(NkUiTtf *ttf, int font, const char *path) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Reads every face at start-up, as the player did before #4027, for comparison. */
    if (getenv("NK_UI_TEST_EAGER_FONTS") != NULL) return nk_ui_ttf_add_font(ttf, font, path);
#endif
    return font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN
               ? nk_ui_ttf_add_font_deferred(ttf, font, path)
               : nk_ui_ttf_add_font(ttf, font, path);
}

/* The face from the first folder that has it. The Japanese and Korean faces, read later, keep every
   folder's copy, so a copy that cannot be read then is passed over for the next (#5934). */
static bool player_ui_add_font(NkUiTtf *ttf, int font, const char *base_path,
                               const char *relative_path) {
    char path[2u * NK_MAX_PATH];
    bool added = base_path != NULL &&
                 player_ui_join_path(base_path, relative_path, path, sizeof(path)) &&
                 player_ui_file_exists(path) && player_ui_register_font(ttf, font, path);
    if ((!added || font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN) &&
        player_ui_assets_from_working_folder() && player_ui_file_exists(relative_path)) {
        added = player_ui_register_font(ttf, font, relative_path) || added;
    }
    return added;
}

/* The launcher-unavailable reason names the fonts folder the way this
   platform writes paths: assets\fonts\ui on Windows, assets/fonts/ui
   elsewhere (#306). */
static void player_ui_set_fonts_missing(char *error, size_t error_size) {
    char sep = nk_platform_path_separator();
    char message[96];
    snprintf(message, sizeof(message), NK_UI_STR(ADAPTER_UI_FONTS_MISSING),
             sep, sep);
    player_ui_set_error(error, error_size, message);
}

/* The design system's font slots (nk_ui_theme.h). Every face falls back to
   Geist for Latin it lacks, to Noto Sans JP for Japanese titles and then to
   Noto Sans KR for Korean ones; both are read on first need
   (player_ui_register_font). */
static bool player_ui_register_fonts(NkUiTtf *ttf, const char *base_path,
                                     char *error, size_t error_size) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Stands in for a ZIP extracted without its fonts folder. */
    if (getenv("NK_UI_TEST_HIDE_UI_FONTS") != NULL) {
        player_ui_set_fonts_missing(error, error_size);
        return false;
    }
#endif
    for (int font = 0; font < NK_UI_FONT_COUNT; ++font) {
        if (!player_ui_add_font(ttf, font, base_path, nk_ui_font_path(font))) {
            player_ui_set_fonts_missing(error, error_size);
            return false;
        }
    }
    for (int font = 0; font < NK_UI_FONT_COUNT; ++font) {
        if (font == NK_UI_FONT_CJK || font == NK_UI_FONT_KOREAN) continue;
        if ((font != NK_UI_FONT_BODY &&
             !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_BODY)) ||
            !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_CJK) ||
            !nk_ui_ttf_set_fallback(ttf, font, NK_UI_FONT_KOREAN)) {
            player_ui_set_error(error, error_size,
                                NK_UI_STR(ADAPTER_UI_FONT_FALLBACK_FAILED));
            return false;
        }
    }
    return true;
}

/* Clay's layout errors are for developers: the developer log gets them, the
   screen never does. */
static void player_ui_report_layout_error(void *user, const NkUiLayoutError *error) {
    int length = error->text_length > 512u ? 512 : (int)error->text_length;
    player_dev_log_add((PlayerApp *)user, "ui", "layout %s (%s): %.*s", error->kind,
                       error->fatal ? "frame dropped" : "frame drawn", length, error->text);
}

/* The launcher music's track: beside the player, as the fonts are (the
   regression build alone also looks in the working folder,
   player_ui_assets_from_working_folder). A track not found is still looked for
   beside the player, so the missing file is named there. */
static PlayerUiMusic *player_ui_music_create_beside(const char *base_path) {
    char path[2u * NK_MAX_PATH];
    const char *track = PLAYER_UI_MUSIC_TRACK;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Stands in for a player folder whose track is missing or damaged. */
    const char *test_track = getenv("NK_UI_TEST_MUSIC_FILE");
    /* A decode that waits until it is cancelled, and an audio device that stops
       taking data once the music fades out. */
    player_ui_music_test_hold_decode(getenv("NK_UI_TEST_MUSIC_HOLD_DECODE") != NULL);
    player_ui_music_test_stall_release(getenv("NK_UI_TEST_MUSIC_STALL") != NULL);
    if (test_track != NULL && test_track[0] != '\0') {
        return player_ui_music_create(test_track, PLAYER_UI_MUSIC_TRACK);
    }
#endif
    if (base_path != NULL && player_ui_join_path(base_path, track, path, sizeof(path)) &&
        player_ui_file_exists(path)) {
        return player_ui_music_create(path, track);
    }
    if (player_ui_assets_from_working_folder() && player_ui_file_exists(track)) {
        return player_ui_music_create(track, track);
    }
    if (base_path != NULL && player_ui_join_path(base_path, track, path, sizeof(path))) {
        return player_ui_music_create(path, track);
    }
    /* No folder beside the player to name: the fonts failed the same way first. */
    return player_ui_assets_from_working_folder() ? player_ui_music_create(track, track)
                                                  : NULL;
}

bool player_ui_nk_built_with_launcher(void) {
    return nk_ui_sdlr_available() && nk_ui_ttf_available();
}

PlayerUiNk *player_ui_nk_create(SDL_Renderer *renderer, SDL_Window *window, PlayerApp *app,
                                char *error, size_t error_size) {
    PlayerUiNk *player;
    const char *base_path;
    NkUiConfig config;
    if (renderer == NULL) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_RENDERER_UNAVAILABLE));
        return NULL;
    }
    if (!nk_ui_sdlr_available() || !nk_ui_ttf_available()) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_RENDERER_DEPENDENCIES));
        return NULL;
    }
    player = (PlayerUiNk *)calloc(1u, sizeof(*player));
    if (player == NULL) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_RENDERER_STATE_FAILED));
        return NULL;
    }
    player->enhanced_tab = PLAYER_UI_ENHANCED_GROUP_PICTURE;
    player->window = window;
    /* A launcher that opens behind another window gets no focus event: the music
       waits for focus (SDL_EVENT_WINDOW_FOCUS_GAINED) rather than assuming it. */
    player->window_unfocused =
        window != NULL && (SDL_GetWindowFlags(window) & SDL_WINDOW_INPUT_FOCUS) == 0;
    player->rest_index = SIZE_MAX;
    player->backdrop_index = SIZE_MAX;
    player->ace_offer_unseen = -1;
    player->window_seen = true;
    player->router =nk_ui_router_create();
    if (player->router == NULL) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_ROUTER_FAILED));
        player_ui_nk_destroy(player);
        return NULL;
    }
    player->ttf = nk_ui_ttf_create(NULL, 0u);
    if (player->ttf == NULL) {
        player_ui_set_error(error, error_size, nk_ui_ttf_last_error());
        player_ui_nk_destroy(player);
        return NULL;
    }
    base_path = SDL_GetBasePath();
    if (!player_ui_register_fonts(player->ttf, base_path, error, error_size)) {
        player_ui_nk_destroy(player);
        return NULL;
    }
    player->text = nk_ui_ttf_backend(player->ttf);
    memset(&config, 0, sizeof(config));
    config.host = NK_UI_HOST_LAUNCHER;
    config.text = &player->text;
    /* The launcher's display rules, applied to every string it draws: the
       profile folder shows as "~". */
    config.display_text = player_display_text;
    config.report_error = player_ui_report_layout_error;
    config.report_user = app;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* An early press stays early in a run on a busy machine. */
    const char *final_wait = getenv("NK_UI_TEST_FINAL_WAIT_MS");
    if (final_wait != NULL) config.final_wait_s = strtod(final_wait, NULL) / 1000.0;
#endif
    player->ui = nk_ui_create(&config);
    if (player->ui == NULL) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_LAYOUT_FAILED));
        player_ui_nk_destroy(player);
        return NULL;
    }
    if (window != NULL) {
        player->access = player_ui_access_create(
            SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                   SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL),
            player->ui);
    }
    player->backend = nk_ui_sdlr_create(renderer, &player->text);
    if (player->backend == NULL) {
        player_ui_set_error(error, error_size,
                            NK_UI_STR(ADAPTER_UI_BACKEND_FAILED));
        player_ui_nk_destroy(player);
        return NULL;
    }
    /* Glyphs, art and sounds are extras: a failure leaves the geometric
       prompts, the placeholders and silence. */
    player->art = player_ui_art_create(player_ui_read_disc_art);
    if (!nk_platform_resolve_path(NK_PATH_DATA, player->cover_data_root,
                                  sizeof(player->cover_data_root))) {
        player->cover_data_root[0] = '\0';
    }
    player->sounds = player_ui_sounds_create();
    player->music = player_ui_music_create_beside(base_path);
    player_ui_music_set_focus(player->music, player_host_music_focus);
    player->music_reported = PLAYER_UI_MUSIC_OFF;
    player->snd0 = player_ui_snd0_create(player_ui_read_snd0, NULL);
    player->snd0_index = SIZE_MAX;
    player->snd0_reported = PLAYER_UI_SND0_OFF;
    player->pending_sound = -1;
    player->last_view = VIEW_LIBRARY;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    player->disc_reported_view = -1;
    {
        /* NK_UI_TEST_ART_WAIT_PROBE=<iso path>: the host loop's wait with the art
           loader idle, then with a read of that image waiting to start. */
        const char *probe = getenv("NK_UI_TEST_ART_WAIT_PROBE");
        if (probe != NULL && probe[0] != '\0') {
            const NkUiImage *probe_icon = NULL;
            uint32_t idle_wait = player_ui_nk_wait_ms(player, 50u);
            /* The first frame starts at zero. Hold the clock 0.5 ms into it. */
            player_ui_nk_hold_clock(player, 0.0005);
            player->secret_animating = true;
            for (int hz = 60; hz <= 120; hz *= 2) {
                nk_ui_set_frame_period(player->ui, 1.0 / hz);
                printf("[PLAYER_UI_TEST] motion_hz=%d wait_ms=%u\n", hz,
                       (unsigned)player_ui_nk_wait_ms(player, 50u));
            }
            player->secret_animating = false;
            player->clock_held = false;
            nk_ui_set_frame_period(player->ui, 0.0);
            player_ui_art_get(player->art, probe, false, &probe_icon, NULL);
            printf("[PLAYER_UI_TEST] art_wait idle_ms=%u busy=%d busy_ms=%u\n",
                   (unsigned)idle_wait, player_ui_art_busy(player->art) ? 1 : 0,
                   (unsigned)player_ui_nk_wait_ms(player, 50u));
            fflush(stdout);
        }
    }
#endif
    nk_ui_sdl_input_init(&player->input);
    player->input.input.pad_first = nk_platform_device_form() == NK_DEVICE_HANDHELD;
    player_ui_version_line(NK_PLAYER_VERSION, (long long)NK_PLAYER_BUILD_EPOCH,
                           player->version_line, sizeof(player->version_line));
    {
        char data_root[NK_MAX_PATH];
        if (nk_platform_resolve_app_data_dir(data_root, sizeof(data_root))) {
            (void)snprintf(player->data_root_line, sizeof(player->data_root_line),
                           NK_UI_STR(ADAPTER_DATA_FOLDER_PATH),
                           nk_portable_in_use() ? NK_UI_STR(ADAPTER_DATA_FOLDER_PORTABLE)
                                                : NK_UI_STR(ADAPTER_DATA_FOLDER),
                           data_root);
        }
    }
    player->ready = true;
    if (error != NULL && error_size > 0u) error[0] = '\0';
    return player;
}

static void player_ui_remove_sizes_end(PlayerUiNk *player);

static void player_copy_end(PlayerCopyPage *page) {
    PlayerCopyJob *job = page->job;
    SDL_SetAtomicInt(&job->cancel, 1);
    SDL_WaitThread(job->thread, NULL);
    free(job->app);
    free(job);
    page->job = NULL;
}

void player_ui_nk_destroy(PlayerUiNk *player) {
    if (player == NULL) return;
    if (player->copy.job) player_copy_end(&player->copy);
    if (player->inbox_check.job) {
        /* Bounded: the cancel stops the check's hashing within one read (32 KiB for a
           package file, 1 MiB for a disc member). */
        SDL_SetAtomicInt(&player->inbox_check.job->cancel, 1);
        SDL_WaitThread(player->inbox_check.job->thread, NULL);
        free(player->inbox_check.job);
    }
    player_ui_nk_stop_older_saves(player);
    player_ui_remove_sizes_end(player);
    player_ui_sign_in_wipe(&player->ra_form);
    nk_secure_zero(player->steam_art_key, sizeof(player->steam_art_key));
    /* The editor's buffer may still hold a password typed into it. */
    {
        volatile char *text = player->nickname_text;
        for (size_t i = 0u; i < sizeof(player->nickname_text); ++i) text[i] = '\0';
    }
    player_ui_snd0_destroy(player->snd0);
    player_ui_music_destroy(player->music);
    player_ui_sounds_destroy(player->sounds);
    player_ui_art_destroy(player->art);
    nk_ui_sdlr_destroy(player->backend);
    player_ui_access_destroy(player->access);
    nk_ui_destroy(player->ui);
    nk_ui_prompt_images_free(&player->prompt_images);
    nk_ui_ttf_destroy(player->ttf);
    nk_ui_router_destroy(player->router);
    nk_cheat_panel_close(&player->cheats);
    free(player->secret_jingle);
    free(player->collection_rows);
    free(player);
}

void player_ui_nk_invalidate_cover_art(PlayerUiNk *player) {
    if (player == NULL) return;
    player_ui_art_invalidate_covers(player->art);
    for (size_t i = 0u; i < PLAYER_UI_TITLE_CAP; ++i) {
        player->titles[i].cover = NULL;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    memset(player->cover_reported, 0, sizeof(player->cover_reported));
#endif
}

bool player_ui_nk_cover_art_reading(const PlayerUiNk *player) {
    return player != NULL && player_ui_art_reading_cover(player->art);
}

bool player_ui_nk_reading_files(const PlayerUiNk *player) {
    return player != NULL &&
           (player_ui_art_reading(player->art) || player_ui_snd0_decoding(player->snd0) ||
            player->inbox_check.job != NULL || player->save_copy_job != NULL);
}

static bool player_ui_disc_view(PlayerView view) {
    return view == VIEW_INSPECTING || view == VIEW_SUPPORTED_TITLE ||
           view == VIEW_EXPERIMENTAL_TITLE || view == VIEW_UNSUPPORTED_TITLE;
}

static bool player_ui_settings_view(PlayerView view) {
    return view == VIEW_SETTINGS || view == VIEW_ONLINE_SETTINGS ||
           view == VIEW_ONLINE_PLAY_SETTINGS || view == VIEW_PREREQ_ABOUT ||
           view == VIEW_CONFIRM_REMOVE_TOOLS || view == VIEW_BUILD_CACHE ||
           view == VIEW_PSP_FONTS || view == VIEW_UPDATES ||
           view == VIEW_CONFIRM_FACTORY_RESET || view == VIEW_ACCESSIBILITY_SETTINGS ||
           view == VIEW_ACE_SETTINGS || view == VIEW_PROBLEM_REPORT ||
           view == VIEW_ONLINE_PLAY_CARD || view == VIEW_ONLINE_PLAY_SERVERS ||
           view == VIEW_ACHIEVEMENTS_CARD || view == VIEW_ACHIEVEMENTS_SIGN_IN ||
           view == VIEW_CHEAT_DB || view == VIEW_CHEAT_DB_BUSY || view == VIEW_CHEAT_DB_CONFIRM ||
           view == VIEW_ONLINE_CHECK;
}

/* The views the next UI draws: the library (router screens), the setup wizard,
   build, build tool download and error screens a first run passes through, the
   card a disc gets when it is added, Settings with the controller settings, and
   the developer log. */
static bool player_ui_nk_flow_view(PlayerView view) {
    return view == VIEW_SETUP_WIZARD || view == VIEW_BUILDING_PACKAGE ||
           view == VIEW_PREREQ_CONSENT ||
           view == VIEW_PREREQ_PROGRESS || view == VIEW_ERROR ||
           player_ui_disc_view(view) || player_ui_settings_view(view) ||
           view == VIEW_CONTROLLER_SETTINGS || view == VIEW_DEVELOPER_LOG;
}

bool player_ui_nk_draws_view(int view_value) {
    PlayerView view = (PlayerView)view_value;
    return view == VIEW_LIBRARY || view == PLAYER_VIEW_READY_LIBRARY ||
           player_ui_nk_flow_view(view);
}

NkHostKind player_ui_nk_host(void) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (getenv("NK_UI_TEST_ANDROID_HOST")) return NK_HOST_ANDROID;
#endif
    return nk_platform_host_kind();
}

bool player_ui_nk_view_active(const PlayerUiNk *player, const PlayerApp *app) {
    return player != NULL && player->ready && app != NULL &&
           player_ui_nk_draws_view(app->active_view);
}

bool player_ui_nk_press_waits(const PlayerUiNk *player) {
    return player != NULL && player->ready && nk_ui_press_waits(player->ui);
}

void player_ui_nk_drop_input(PlayerUiNk *player) {
    if (player != NULL && player->ready) nk_ui_drop_input(player->ui);
}

uint64_t player_ui_nk_drawn_page(const PlayerUiNk *player, uint64_t *shown_ns) {
    if (player == NULL || !player->ready) return 0u;
    *shown_ns = player->drawn_ns;
    return player->drawn_page;
}

uint64_t player_ui_nk_page_key(const PlayerUiNk *player, const PlayerApp *app) {
    uint64_t key = 1u | (uint64_t)(uint8_t)app->active_view << 8;
    if (app->active_view == VIEW_SETUP_WIZARD) key |= (uint64_t)(uint8_t)app->wizard.step << 16;
    if (player == NULL || !player->ready) return key;
    key |= (uint64_t)player_ui_nk_nav_serial(player) << 32;
    key |= (uint64_t)(uint8_t)nk_ui_router_current(player->router) << 24;
    if (player_ui_nk_find_open(player)) key |= 2u;
    if (player->nickname_open) key |= 4u;
    return key | (uint64_t)((unsigned)player->opening.page & 7u) << 3;
}

void player_ui_nk_hold_clock(PlayerUiNk *player, double now_s) {
    if (player == NULL || !isfinite(now_s)) return;
    player->clock_held = true;
    player->held_clock_s = now_s;
}

/* The clock the launcher draws with: the time since SDL started, or the held time. */
static double player_ui_nk_now_s(const PlayerUiNk *player) {
    if (player != NULL && player->clock_held) return player->held_clock_s;
    return (double)SDL_GetTicksNS() / 1000000000.0;
}

uint32_t player_ui_nk_wait_ms(const PlayerUiNk *player, uint32_t idle_ms) {
    double now_s = player_ui_nk_now_s(player);
    double wait_s;
    if (player == NULL) {
        return idle_ms;
    }
    wait_s = nk_ui_wait_s(player->ui, now_s, (double)idle_ms / 1000.0);
    /* A rest still under way wakes the loop when it ends. Once it has ended the
       picture's read is the art worker's: the loop polls about once a frame only
       while a read runs or waits to start, so a disc with no picture never keeps
       it from sleeping. */
    if (player->rest_index != SIZE_MAX && player->rest_index != player->backdrop_index) {
        double rest_s = player->rest_since_s + NK_UI_MOTION_ART_REST - now_s;
        if (rest_s > 0.0 && rest_s < wait_s) wait_s = rest_s;
    }
    /* The hidden moment and Love All's roll move every frame. */
    const double frame_s = nk_ui_frame_wait_s(player->ui, now_s);
    if (player->secret_animating && wait_s > frame_s) wait_s = frame_s;
    /* Round motion down to stay within the frame. Other deadlines round up
       so the next draw finds work due. Keep the result in whole milliseconds. */
    const bool moving = nk_ui_in_motion(player->ui) || player->secret_animating;
    uint32_t wait_ms = (uint32_t)(moving ? floor(wait_s * 1000.0) : ceil(wait_s * 1000.0));
    wait_ms = player_ui_snd0_wait_ms(player->snd0, wait_ms);
    if (player->copy.job && wait_ms > 100) wait_ms = 100;
    /* Each read serves one disc and is collected on a frame; without this a
       library page filled in one card per idle wake (audit 2026-11-17). */
    return player_ui_art_wait_ms(player->art, wait_ms);
}

static void player_ui_format_size(char *out, size_t out_size, uint64_t bytes) {
    nk_shared_format_size(out, out_size, bytes);
}

static const char *player_ui_resolution_word(int scale) {
    switch (scale) {
        case 1: return NK_UI_STR(ADAPTER_RESOLUTION_NATIVE);
        case 2: return NK_UI_STR(ADAPTER_RESOLUTION_2X);
        case 3: return NK_UI_STR(ADAPTER_RESOLUTION_3X);
        case 4: return NK_UI_STR(ADAPTER_RESOLUTION_4X);
        case 8: return NK_UI_STR(ADAPTER_RESOLUTION_8X);
        default: return NK_UI_STR(ADAPTER_RESOLUTION_CUSTOM);
    }
}

/* Verify and Game found share these rows. A first build, a deferred data
   check and stand-in fonts are normal during setup (#4267). */
static bool player_ui_stand_in_fonts(const PlayerPreflightCheck *check) {
    return strcmp(check->code, "SYSTEM_FONTS") == 0 &&
           (check->status == PREFLIGHT_MISSING || check->status == PREFLIGHT_SYNTHETIC);
}

static uint32_t player_ui_check_rgba(const NkUiTheme *theme, const PlayerPreflightCheck *check) {
    if (check->status == PREFLIGHT_OK) return theme->ready;
    if ((check->status == PREFLIGHT_MISSING && strcmp(check->code, "RUNTIME_PACKAGE") == 0) ||
        strcmp(check->code, "DATA_ROOT") == 0 || player_ui_stand_in_fonts(check)) {
        return theme->muted;
    }
    return player_preflight_check_blocks(check) ? theme->error : theme->warning;
}

static void player_ui_check_row(PlayerUiCheckRow *row, const NkUiTheme *theme,
                                const PlayerPreflightCheck *check) {
    row->name = player_preflight_label(check);
    row->message = player_ui_stand_in_fonts(check) ? PLAYER_FONT_NOTE_TEXT
                                                  : player_preflight_plain_message(check);
    row->status = player_preflight_status_word(check);
    row->rgba = player_ui_check_rgba(theme, check);
}

/* The files a disc still needs (#308), from the program input its last check
   found. Only an encrypted disc still short of decrypted copies gets a guide;
   the names and folder point into that report, which outlives the frame. */
static void player_ui_input_guide(PlayerUiInputGuide *guide, const PlayerInputReport *input,
                                  NkHostKind host, char *summary, size_t summary_size) {
    size_t more;
    memset(guide, 0, sizeof(*guide));
    if (input == NULL || input->input_class != PLAYER_INPUT_ENCRYPTED_RETAIL ||
        input->file_count == 0u) {
        return;
    }
    for (size_t i = 0u; i < input->file_count && i < PLAYER_UI_INPUT_FILES; ++i) {
        guide->files[i].name = input->files[i].name;
        guide->files[i].source = input->files[i].source;
        guide->files[i].replace = input->files[i].state == PLAYER_INPUT_FILE_UNUSABLE;
        guide->file_count++;
    }
    more = input->files_needed > guide->file_count ? input->files_needed - guide->file_count : 0u;
    if (more > 0u) {
        snprintf(summary, summary_size, NK_UI_STR(ADAPTER_ENCRYPTED_FILES_READY_MORE),
                 (unsigned)input->encrypted_ready, (unsigned)input->encrypted_total,
                 (unsigned)more);
    } else {
        snprintf(summary, summary_size, NK_UI_STR(ADAPTER_ENCRYPTED_FILES_READY),
                 (unsigned)input->encrypted_ready, (unsigned)input->encrypted_total);
    }
    guide->summary = summary;
    /* On Android the folder is inside the app, where no file manager reaches (#4871). */
    guide->choose_files = host == NK_HOST_ANDROID;
    guide->folder = guide->choose_files ? NULL : input->folder;
}

/* The state's outcome kind as the screens' one; the two lists are in the same order. */
static PlayerUiNoteKind player_ui_note_kind(PlayerNoteKind kind) {
    switch (kind) {
        case PLAYER_NOTE_DONE: return PLAYER_UI_NOTE_DONE;
        case PLAYER_NOTE_WARNING: return PLAYER_UI_NOTE_WARNING;
        case PLAYER_NOTE_ERROR: return PLAYER_UI_NOTE_ERROR;
        case PLAYER_NOTE_NEUTRAL:
        default: return PLAYER_UI_NOTE_NEUTRAL;
    }
}

static const char *player_ui_font_message(const PlayerApp *app, PlayerUiNoteKind *kind) {
    if (!app->wizard.font_message[0] && app->wizard.font_manifest_message) {
        *kind = PLAYER_UI_NOTE_ERROR;
        return app->wizard.font_manifest_message;
    }
    *kind = player_ui_note_kind(app->wizard.font_message_kind);
    return app->wizard.font_message;
}

/* The PSP font lines in Settings > PSP fonts:
   Japanese, each Latin index, then Korean, up to `cap` lines. */
static size_t player_ui_font_lines(const PlayerApp *app, const char **lines, size_t cap) {
    size_t count = 0u;
    for (int item = 0; item < NK_FONT_LATIN_INDEX_COUNT + 2 && count < cap; ++item) {
        lines[count++] = item == 0
            ? app->wizard.font_slot_detail[NK_FONT_SLOT_JAPANESE]
            : item == NK_FONT_LATIN_INDEX_COUNT + 1
                ? app->wizard.font_slot_detail[NK_FONT_SLOT_KOREAN]
                : app->wizard.font_latin_index_detail[item - 1];
    }
    return count;
}

static const char *player_ui_controller_label(const PlayerSettings *settings) {
    if (!settings->controller_connected) return NK_UI_STR(ADAPTER_KEYBOARD_AND_MOUSE);
    return settings->controller_name[0] ? settings->controller_name
                                        : NK_UI_STR(ADAPTER_CONTROLLER_CONNECTED);
}


/* The host whose words and controls a screen uses; a regression run can ask for Android's. */
static NkHostKind player_ui_host(void) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (getenv("NK_UI_TEST_ANDROID_TITLE")) return NK_HOST_ANDROID;
#endif
    return nk_platform_host_kind();
}

/* The running copy of a picked file (#4917), or NULL. */
static const char *player_ui_import_line(const PlayerApp *app) {
    return app->content_import_notice[0] != '\0' ? app->content_import_notice : NULL;
}

/* The setup wizard's model, from the player's wizard state. */
static unsigned wizard_omitted(const PlayerApp *app) {
    return (app->wizard.controls ? 0u : 1u << 2) | (app->wizard.name ? 0u : 1u << 3) |
           (app->wizard.updates ? 0u : 1u << 4);
}

static PlayerUiAction player_ui_render_wizard(PlayerUiNk *player, PlayerApp *app,
                                              NkUiScale scale) {
    const NkUiTheme *theme = nk_ui_theme(player->ui);
    const GameRecord *game = &app->inspecting_game;
    PlayerUiWizardModel model;
    char size[48];
    memset(&model, 0, sizeof(model));
    model.host = player_ui_host();
    model.build_unavailable = !title_page_can_build_here(model.host);
    model.step = (int)app->wizard.step;
    model.omitted = wizard_omitted(app);
    model.files_copied = app->wizard.extraction_complete && app->wizard.files_copied;
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    model.disc_id = game->disc_id;
    model.title_name = game->title_name;
    model.import_line = player_ui_import_line(app);
    switch (app->wizard.step) {
        case WIZARD_STEP_LOOK: {
            int i = player_app_find_added_game(app, game);
            model.enhanced = app->settings.enhanced.library == PLAYER_PLAY_ENHANCED;
            model.ace_available = player_app_title_has_ace(app, i);
            model.ace = model.ace_available && player_app_title_play_mode(app, i) == PLAYER_PLAY_ACE;
            model.text_size = player_text_size_label(app->settings.text_size_pct);
            break;
        }
        case WIZARD_STEP_CONTROLS:
            model.confirm_east = app->settings.confirm_east;
            model.unknown_pad = app->input_settings.pad_setup_offer == INPUT_PAD_SETUP_OFFER_NEW;
            model.south_name = input_settings_pad_button_name(&app->input_settings, NK_HOST_BUTTON_SOUTH);
            model.east_name = input_settings_pad_button_name(&app->input_settings, NK_HOST_BUTTON_EAST);
            break;
        case WIZARD_STEP_NAME:
            model.nickname = app->settings.nickname;
            model.language = player_language_label(app->settings.game_language);
            break;
        case WIZARD_STEP_PLAY: {
            int i = player_app_find_added_game(app, game);
            if (i < 0) break;
            game = &app->games[i];
            bool running = player_app_game_build_running(app, game);
            model.building = running || player_app_build_queue_place(app, game->disc_id, NULL) > 0;
            model.runtime_ready = !model.building && player_app_cached_game_has_runtime(app, game);
            if (running) {
                PackageBuildHostState status;
                package_builder_host_state(&app->build_session, &status);
                model.percent = status.percent > 0 ? status.percent : 0;
            }
            break;
        }
        case WIZARD_STEP_SELECT_GAME:
            model.has_iso = game->iso_path[0] != '\0';
            model.iso_selected = app->wizard.iso_selected;
            model.iso_path = player_game_added_image(game);
            player_ui_format_size(size, sizeof(size), game->iso_size_bytes);
            snprintf(player->wizard_detail, sizeof(player->wizard_detail),
                     NK_UI_STR(ADAPTER_DISC_SIZE_AND_ID), size,
                     game->disc_id[0] != '\0' ? game->disc_id : NK_UI_STR(ADAPTER_DISC_INSPECTED));
            model.iso_detail = player->wizard_detail;
            model.status_message = app->wizard.status_message;
            break;
        case WIZARD_STEP_INSPECT_VERIFY:
            model.input_note = player_app_input_files_note(app, game->disc_id);
            model.extracting = app->wizard.is_extracting;
            model.converting_package = app->psn_conversion_active;
            model.extraction_complete = app->wizard.extraction_complete;
            model.extraction_failed = app->wizard.extraction_failed;
            model.experimental = game->is_experimental;
            model.recorded = false;
            model.supported = !game->is_experimental &&
                              (app->wizard.extraction_complete ||
                               game->status == NK_STATUS_VERIFIED);
            model.files_extracted = app->wizard.files_extracted;
            model.total_files = app->wizard.total_files;
            model.extraction_percent = app->wizard.extraction_percent;
            model.current_file = app->wizard.extraction_current_file;
            model.extraction_error = player_plain_reason(app->wizard.extraction_error);
            if (game->is_experimental) {
                const PlayerPreflightCheck *blocking =
                    player_preflight_blocking_check(&app->wizard.preflight);
                if (blocking != NULL) {
                    snprintf(player->wizard_blocked, sizeof(player->wizard_blocked),
                             NK_UI_STR(ADAPTER_DISC_REOPEN_COMPATIBILITY),
                             player_preflight_plain_message(blocking));
                    model.blocked_reason = player->wizard_blocked;
                    player_ui_input_guide(&model.input_guide, &app->wizard.preflight.input,
                                          model.host, player->input_summary,
                                          sizeof(player->input_summary));
                }
            }
            /* Plain names and reasons; the codes stay in the developer log (#1280).
               The experimental row is what the card's badge and note already say. */
            for (size_t i = 0u; i < app->wizard.preflight.count &&
                                model.check_count < PLAYER_UI_WIZARD_CHECKS; ++i) {
                const PlayerPreflightCheck *check = &app->wizard.preflight.checks[i];
                if (strcmp(check->code, "EXPERIMENTAL") == 0) continue;
                player_ui_check_row(&model.checks[model.check_count++], theme, check);
            }
            break;
        case WIZARD_STEP_UPDATES:
            break;
    }
    return player_ui_screen_wizard(player->ui, &model);
}

static PlayerUiAction player_ui_collection(PlayerUiNk *player, PlayerApp *app, NkUiScale scale) {
    const PlayerCollection *list = &app->collection;
    PlayerUiCollectionModel m = {0};
    if (player->collection_phase != list->phase) {
        player->collection_phase = list->phase;
        player->collection_details = false;
        player->collection_setup = false;
        /* Confirm on a fresh result goes home. It must never start a build. */
        nk_ui_scroll_to(player->ui, NK_UI_ID(NK_UI_ID_SCREEN_DISC, 0x003080u), 0);
        nk_ui_focus(player->ui, list->phase == PLAYER_COLLECTION_LOOKING
                        ? NK_UI_ID(NK_UI_ID_SCREEN_DISC, 0x0030a9u) : PLAYER_UI_ID_DISC_PRIMARY);
    }
    m.performance = app->settings.performance_mode;
    m.drop_hint = nk_platform_host_kind() != NK_HOST_ANDROID;
    m.choose = list->phase == PLAYER_COLLECTION_CHOOSE;
    m.again = app->settings.collection_folder[0] != 0;
    for (int i = 0; m.choose && i < app->game_count; i++) {
        if (app->games[i].needs_disc_setup) m.pending = true;
    }
    m.looking = list->phase == PLAYER_COLLECTION_LOOKING;
    m.saving = list->phase == PLAYER_COLLECTION_SAVING;
    m.result = list->phase == PLAYER_COLLECTION_RESULT || list->phase == PLAYER_COLLECTION_DONE;
    m.line = m.choose ? NK_UI_STR(COLLECTION_SOURCE) : list->line;
    m.width = scale.logical_w;
    m.height = scale.logical_h;
    if (!m.saving && list->phase != PLAYER_COLLECTION_SETUP) {
        m.can_setup = list->phase == PLAYER_COLLECTION_RESULT;
        m.selected = list->selected != 0;
        size_t games = m.result ? list->added : list->found;
        m.summary = m.can_setup && list->found && !player->collection_setup;
        if (games && !m.looking && !m.summary && (!m.result || m.can_setup)) m.button = list->button;
        m.has_details = games && list->count > games;
        m.details = games ? player->collection_details : list->count > 0;
        bool rows = m.details || (!m.summary && (!m.result || m.can_setup));
        if (rows && list->count > player->collection_capacity) {
            size_t room = list->count + list->count / 2 + 16;
            PlayerUiCollectionRow *grown = realloc(player->collection_rows, room * sizeof(*grown));
            if (grown) {
                player->collection_rows = grown;
                player->collection_capacity = room;
            } else {
                nk_ui_report_screen_cache_error(player->ui);
                rows = false;
            }
        }
        m.rows = player->collection_rows;
        for (size_t i = 0; rows && i < list->count; i++) {
            const PlayerCollectionRow *row = list->rows[i];
            if ((row->reason != NULL) != m.details) continue;
            const GameRecord *game = &row->game;
            PlayerUiCollectionRow *item = &player->collection_rows[m.count++];
            item->title = game->title_name;
            item->file = game->document_name[0] ? game->document_name : game->iso_path;
            item->reason = row->reason;
            item->ticked = row->ticked;
            item->index = i;
            item->icon = NULL;
        }
        player_ui_collection_window(player->ui, &m);
        for (size_t i = m.first; i < m.first + m.visible; i++) {
            PlayerUiCollectionRow *item = &player->collection_rows[i];
            if (!item->reason)
                player_ui_art_get(player->art, list->rows[item->index]->game.iso_path, false, &item->icon, NULL);
        }
    }
    PlayerUiAction action = player_ui_screen_collection(player->ui, &m);
    if (action.kind == PLAYER_UI_ACTION_COLLECTION) {
        switch (action.choice_index) {
        case PLAYER_UI_COLLECTION_PICK_SETUP:
            player->collection_setup = true;
            player->collection_details = false;
            break;
        case PLAYER_UI_COLLECTION_DETAILS:
            player->collection_details = !m.details;
            break;
        default: return action;
        }
        nk_ui_scroll_to(player->ui, NK_UI_ID(NK_UI_ID_SCREEN_DISC, 0x003080u), 0);
        action.kind = PLAYER_UI_ACTION_NONE;
    }
    return action;
}

/* The game-found card's model: the inspected disc and its checks. The check
   that keeps a disc out is the card's reason, not one of its rows. */
static PlayerUiAction player_ui_render_disc(PlayerUiNk *player, PlayerApp *app,
                                            NkUiScale scale, double now_s) {
    const NkUiTheme *theme = nk_ui_theme(player->ui);
    const GameRecord *game = app->program_check.program == PLAYER_PROGRAM_AGAIN
        ? &app->program_check.image : &app->inspecting_game;
    const PlayerCompatibilityPreflight *preflight = &app->wizard.preflight;
    const PlayerPreflightCheck *blocking = player_preflight_blocking_check(preflight);
    PlayerUiDiscModel model;
    memset(&model, 0, sizeof(model));
    const NkHostKind host = player_ui_host();
    model.build_unavailable = !title_page_can_build_here(host);
    model.builds_when_added = !model.build_unavailable && app->settings.build_when_added;
    switch (app->active_view) {
        case VIEW_INSPECTING: model.kind = PLAYER_UI_DISC_CHECKING; break;
        case VIEW_SUPPORTED_TITLE: model.kind = PLAYER_UI_DISC_SUPPORTED; break;
        case VIEW_EXPERIMENTAL_TITLE:
            model.kind = blocking != NULL ? PLAYER_UI_DISC_BLOCKED
                : game->is_experimental ? PLAYER_UI_DISC_UNTESTED
                : PLAYER_UI_DISC_SUPPORTED;
            break;
        case VIEW_UNSUPPORTED_TITLE:
        default: model.kind = PLAYER_UI_DISC_UNSUPPORTED; break;
    }
    model.import_line = player_ui_import_line(app);
    /* Choose another disc: the card's own disc went when the new pick began. */
    if (model.import_line != NULL && game->disc_id[0] == '\0') model.kind = PLAYER_UI_DISC_CHECKING;
    if (model.kind != PLAYER_UI_DISC_CHECKING)
        model.input_note = player_app_input_files_note(app, game->disc_id);
    model.title_name = game->title_name;
    model.disc_id = game->disc_id;
    /* While a font is not the user's own, a card that offers Add to library points to
       Settings, PSP fonts (#4031). */
    model.fonts_hint = player_preflight_fonts_pointer(preflight);
    model.badge = nk_disc_id_is_non_retail_key(game->disc_id) ? NK_UI_STR(ADAPTER_BADGE_UNOFFICIAL) : NULL;
    model.iso_path = player_game_added_image(game);
    model.document_name = game->document_name;
    model.copied = player_app_disc_copy_info(app, game, model.copy_size, sizeof(model.copy_size));
    if (model.kind == PLAYER_UI_DISC_BLOCKED) {
        snprintf(player->disc_reason, sizeof(player->disc_reason),
                 NK_UI_STR(ADAPTER_DISC_REOPEN), player_preflight_plain_message(blocking));
        model.reason = player->disc_reason;
        player_ui_input_guide(&model.input_guide, &app->wizard.preflight.input, host,
                              player->input_summary, sizeof(player->input_summary));
    }
    if ((model.kind == PLAYER_UI_DISC_SUPPORTED || model.kind == PLAYER_UI_DISC_UNSUPPORTED) &&
        player_app_title_profile_refusal_for_disc(app, game->disc_id, player->disc_profile,
                                                  sizeof(player->disc_profile))) {
        model.profile_details = player->disc_profile;
        if (model.kind == PLAYER_UI_DISC_SUPPORTED) {
            model.profile_note = player_ui_host_is_pc(host)
                ? NK_UI_STR(ADAPTER_DISC_PROFILE_FALLBACK)
                : NK_UI_STR(ADAPTER_DISC_PROFILE_FALLBACK_DEVICE);
        }
    }
    if (model.kind != PLAYER_UI_DISC_CHECKING) {
        for (size_t i = 0u; i < preflight->count && model.check_count < PLAYER_UI_DISC_CHECKS;
             ++i) {
            const PlayerPreflightCheck *check = &preflight->checks[i];
            /* The badge says whether the game was tested, and a disc read is
               only worth a row when it went wrong. */
            if (check == blocking || strcmp(check->code, "EXPERIMENTAL") == 0 ||
                (strcmp(check->code, "DISC_SFO") == 0 && check->status == PREFLIGHT_OK)) {
                continue;
            }
            player_ui_check_row(&model.checks[model.check_count++], theme, check);
        }
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (player->disc_reported_view != (int)app->active_view) {
        player->disc_reported_view = (int)app->active_view;
        printf("[PLAYER_UI_TEST] next_ui_disc kind=%d rows=%zu add=%d files=%zu\n",
               (int)model.kind, model.check_count,
               model.kind == PLAYER_UI_DISC_SUPPORTED || model.kind == PLAYER_UI_DISC_UNTESTED,
               model.input_guide.file_count);
        for (size_t i = 0u; i < model.input_guide.file_count; ++i) {
            printf("[PLAYER_UI_TEST] next_ui_disc_file name=%s replace=%d source=%s\n",
                   model.input_guide.files[i].name, model.input_guide.files[i].replace ? 1 : 0,
                   model.input_guide.files[i].source);
        }
        printf("[PLAYER_UI_TEST] next_ui_disc_badge disc=%s badge=%s\n", game->disc_id,
               model.badge != NULL ? model.badge : "Your disc");
        for (size_t i = 0u; i < model.check_count; ++i) {
            printf("[PLAYER_UI_TEST] next_ui_disc_row status=%s tone=%s label=%s message=%s\n",
                   model.checks[i].status,
                   model.checks[i].rgba == theme->muted ? "neutral"
                       : model.checks[i].rgba == theme->error ? "error"
                       : model.checks[i].rgba == theme->ready ? "ready" : "warning",
                   model.checks[i].name, model.checks[i].message);
        }
        fflush(stdout);
    }
#endif
    model.now_s = player_app_reduce_motion(app) ? 0.0 : now_s;
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    return player_ui_screen_disc(player->ui, &model);
}

/* PlayerUiUpdateStep follows PlayerUpdatePhase value for value. */
typedef char player_ui_update_step_order[
    (PLAYER_UI_UPDATE_CHECKING == (int)PLAYER_UPDATE_CHECKING &&
     PLAYER_UI_UPDATE_DOWNLOADED == (int)PLAYER_UPDATE_DOWNLOADED &&
     PLAYER_UI_UPDATE_FAILED == (int)PLAYER_UPDATE_FAILED) ? 1 : -1];

/* The refresh rate of the display the launcher window is on, in Hz; 0 when SDL does not say.
   It is the launcher's best answer before a game window exists. */
static double player_ui_display_refresh_hz(SDL_Window *window) {
    const SDL_DisplayMode *mode;
    if (window == NULL) return 0.0;
    mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    return mode != NULL && mode->refresh_rate > 0.0f ? (double)mode->refresh_rate : 0.0;
}

typedef char player_ui_enhanced_rows_fit[PLAYER_PART_COUNT <= PLAYER_UI_ENHANCED_ROWS ? 1 : -1];
typedef struct {
    int part;
    PlayerUiEnhancedGroup group;
} PlayerUiEnhancedLayout;
#define PLAYER_UI_ENHANCED_LAYOUT_ENTRY(part, group) {part, group},
static const PlayerUiEnhancedLayout k_player_ui_enhanced_layout[] = {
    PLAYER_UI_ENHANCED_LAYOUT(PLAYER_UI_ENHANCED_LAYOUT_ENTRY)
};
#undef PLAYER_UI_ENHANCED_LAYOUT_ENTRY
typedef char player_ui_enhanced_layout_covers_every_part[
    sizeof(k_player_ui_enhanced_layout) / sizeof(k_player_ui_enhanced_layout[0]) ==
            PLAYER_PART_COUNT
        ? 1 : -1];
/* The part rows' element ids (PLAYER_UI_ID_ENHANCED_PART): each range ends before the next id in
   use, and the two hold every row. */
typedef char player_ui_enhanced_row_ids_fit[
    PLAYER_UI_ID_SETTINGS_ENHANCED_PART + PLAYER_UI_ENHANCED_FIRST_IDS <= PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT
        ? 1 : -1];
typedef char player_ui_enhanced_more_row_ids_fit[
    PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE + PLAYER_UI_ENHANCED_MORE_IDS <= PLAYER_UI_ID_DEVELOPER_LOG_COPY &&
            PLAYER_UI_ID_CONTROLLER_GLYPH_BASE + PLAYER_UI_ID_CONTROLLER_GLYPH_BASE_SPAN <=
                PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE &&
            PLAYER_UI_ENHANCED_ROWS <= PLAYER_UI_ENHANCED_FIRST_IDS + PLAYER_UI_ENHANCED_MORE_IDS
        ? 1 : -1];

/* Why a title offers no Ace: it has no usable package of its own (#2055). */
#define PLAYER_UI_ACE_NEEDS_PACKAGE NK_UI_STR(ADAPTER_ACE_PACKAGE_REQUIRED)

static int player_ui_enhanced_value_index(int part, int value) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    for (int i = 0; info && i < info->value_count; ++i) {
        if (info->values[i] == value) return i;
    }
    return 0;
}

/* The part table says which parts act only in Ace (PlayerEnhancedPartInfo.ace_only). */
static const char *player_ui_enhanced_tag(int part) {
    const PlayerEnhancedPartInfo *info = player_enhanced_part(part);
    return info != NULL && info->ace_only ? NK_UI_STR(ADAPTER_ACE_ONLY) : NULL;
}

static const char *player_ui_play_mode_name(PlayerPlayMode mode) {
    switch (mode) {
        case PLAYER_PLAY_AUTHENTIC: return NK_UI_STR(ADAPTER_MODE_AUTHENTIC);
        case PLAYER_PLAY_ENHANCED: return NK_UI_STR(ADAPTER_MODE_ENHANCED);
        case PLAYER_PLAY_ACE: return NK_UI_STR(ADAPTER_MODE_ACE);
        default: return NK_UI_STR(ADAPTER_MODE_LIBRARY_DEFAULT);
    }
}

/* The Add a texture pack (.zip) row (#4081), after the folder row is filled. A pack added from a
   .zip is shown here and the folder row reads None: the file is Nakagawa's own copy, not a folder
   the player chose. While one is added the row says how far it is, on every game's page. */
static void player_ui_fill_texpack_zip(PlayerUiNk *player, const PlayerApp *app,
                                       const GameRecord *game, const PlayerTexturePackInfo *info,
                                       PlayerUiSettingsModel *model) {
    char *value = player->texpack_zip_value;
    char *sentence = player->texpack_zip_sentence;
    const size_t value_cap = sizeof(player->texpack_zip_value);
    const size_t sentence_cap = sizeof(player->texpack_zip_sentence);
    model->texpack_from_zip = player_app_title_pack_from_zip(app, game->disc_id);
    model->texpack_zip_busy = app->texpack_zip.busy;
    (void)snprintf(value, value_cap, "%s", NK_UI_STR(ADAPTER_TEXPACK_NONE));
    (void)snprintf(sentence, sentence_cap, "%s", NK_UI_STR(ADAPTER_TEXPACK_ZIP_CHOOSE));
    if (model->texpack_from_zip) {
        if (info && info->ok) {
            (void)snprintf(value, value_cap, NK_UI_STR(ADAPTER_TEXPACK_ZIP_COUNT), info->textures,
                           info->textures == 1u ? NK_UI_STR(ADAPTER_TEXPACK_TEXTURE)
                                                : NK_UI_STR(ADAPTER_TEXPACK_TEXTURES));
            (void)snprintf(sentence, sentence_cap, NK_UI_STR(ADAPTER_TEXPACK_ZIP_IN_USE),
                           player->texpack_sentence);
        } else {
            (void)snprintf(value, value_cap, "%s", NK_UI_STR(ADAPTER_TEXPACK_REFUSED));
            (void)snprintf(sentence, sentence_cap, NK_UI_STR(ADAPTER_TEXPACK_ZIP_REFUSAL_DETAILS),
                           info && info->error[0] ? info->error : NK_UI_STR(ADAPTER_TEXPACK_UNREAD));
        }
        model->texpack_value = NK_UI_STR(ADAPTER_TEXPACK_NONE);
        model->texpack_sentence = NK_UI_STR(ADAPTER_TEXPACK_CHOOSE);
    }
    if (app->texpack_zip.busy) {
        const int title = player_app_texpack_zip_title(app);
        const char *name = title >= 0 && app->games[title].title_name[0]
            ? app->games[title].title_name : app->texpack_zip.key;
        if (app->texpack_zip.percent >= 100) {
            (void)snprintf(value, value_cap, "%s", NK_UI_STR(ADAPTER_TEXPACK_ZIP_CHECKING));
        } else if (app->texpack_zip.percent >= 0) {
            (void)snprintf(value, value_cap, NK_UI_STR(ADAPTER_TEXPACK_ZIP_COPYING_FORMAT),
                           app->texpack_zip.percent);
        } else {
            (void)snprintf(value, value_cap, "%s", NK_UI_STR(ADAPTER_TEXPACK_ZIP_COPYING));
        }
        (void)snprintf(sentence, sentence_cap, NK_UI_STR(ADAPTER_TEXPACK_ZIP_WORKING), name);
    }
    model->texpack_zip_value = value;
    model->texpack_zip_sentence = sentence;
}

/* Until a game tries HDR, use the launcher's display. SDL does not report HDR on Android. */
static bool player_ui_hdr_available(const PlayerApp *app, SDL_Window *window) {
    int result = app->display_option[NK_DISPLAY_OPTION_HDR];
    if (result) return result > 0;
    if (player_ui_nk_host() == NK_HOST_ANDROID) {
        const char *hdr = getenv("NK_ANDROID_HDR10");
        return hdr && strcmp(hdr, "1") == 0;
    }
    return window && SDL_GetBooleanProperty(SDL_GetWindowProperties(window),
                                            SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false);
}

/* Settings > Enhanced (#2055): the library's page, or one title's
   (player_app_open_title_enhanced). The explicit layout table gives every part its visual group. */
static void player_ui_fill_enhanced(PlayerUiNk *player, const PlayerApp *app,
                                    PlayerUiSettingsModel *model) {
    const PlayerSettings *settings = &app->settings;
    int title = player_app_enhanced_page_title(app);
    const PlayerOnlinePackageFacts *facts = player_app_package_facts(app, title);
    bool library_on = settings->enhanced.library == PLAYER_PLAY_ENHANCED;
    model->enhanced_library_on = library_on;
    model->enhanced_title = NULL;
    model->render_scale_value = NULL;
    model->render_scale_note = NULL;
    model->enhanced_on = library_on;
    model->enhanced_mode_index = library_on ? 1 : 0;
    model->enhanced_mode_sentence =
        NK_UI_STR(ADAPTER_MODE_LIBRARY_DESCRIPTION);
    player->enhanced_modes[0] = player_ui_play_mode_name(PLAYER_PLAY_AUTHENTIC);
    player->enhanced_modes[1] = player_ui_play_mode_name(PLAYER_PLAY_ENHANCED);
    model->enhanced_modes = player->enhanced_modes;
    model->enhanced_mode_count = 2;
    model->enhanced_mode = model->enhanced_modes[model->enhanced_mode_index];
    bool logic_60 = false;
    bool smooth_on = player_settings_library_part(settings, PLAYER_PART_SMOOTH) != 0 &&
                     !player_settings_performance_holds_part(settings, PLAYER_PART_SMOOTH);
    PlayerPlayMode chosen = PLAYER_PLAY_LIBRARY;
    if (title >= 0) {
        const GameRecord *game = &app->games[title];
        chosen = player_app_title_play_mode(app, title);
        PlayerPlayResolved play;
        player_play_resolve(settings, game->disc_id, &play);
        /* What its launch runs (player_launch_work_run): with its 60 FPS game logic, smooth
           motion is off. */
        player_play_apply_logic_60(&play, player_app_title_60hz_on(app, title));
        logic_60 = play.logic_60;
        smooth_on = play.part[PLAYER_PART_SMOOTH] != 0;
        snprintf(player->enhanced_title, sizeof(player->enhanced_title), "%s",
                 game->title_name[0] ? game->title_name : game->disc_id);
        model->enhanced_title = player->enhanced_title;
        player_ui_art_get(player->art, game->iso_path, false, &model->enhanced_icon, NULL);
        model->enhanced_on = play.on;
        /* A title's page steps Library, Authentic, Enhanced and (with a package) Ace. */
        snprintf(player->enhanced_mode, sizeof(player->enhanced_mode), NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE),
                 model->enhanced_mode);
        model->enhanced_mode = chosen == PLAYER_PLAY_LIBRARY ? player->enhanced_mode
                                                             : player_ui_play_mode_name(chosen);
        player->enhanced_modes[0] = player->enhanced_mode;
        player->enhanced_modes[1] = player_ui_play_mode_name(PLAYER_PLAY_AUTHENTIC);
        player->enhanced_modes[2] = player_ui_play_mode_name(PLAYER_PLAY_ENHANCED);
        player->enhanced_modes[3] = player_ui_play_mode_name(PLAYER_PLAY_ACE);
        const bool ace_offered = player_app_title_has_ace(app, title);
        model->enhanced_mode_count = ace_offered ? 4 : 3;
        /* This stepper follows PlayerPlayMode order, beginning at Library. */
        model->enhanced_mode_index = chosen >= PLAYER_PLAY_LIBRARY &&
            (int)chosen < model->enhanced_mode_count
            ? (int)chosen : -1;
        /* What the mode in effect is, and, without a package, what Ace would need. */
        model->enhanced_mode_sentence =
            play.mode == PLAYER_PLAY_ACE ? NK_UI_STR(ADAPTER_MODE_ACE_DESCRIPTION)
            : play.mode == PLAYER_PLAY_ENHANCED
                ? (ace_offered ? NK_UI_STR(ADAPTER_MODE_ENHANCED_DESCRIPTION)
                               : NK_UI_STR(ADAPTER_MODE_ENHANCED_NO_ACE_DESCRIPTION))
            : !player_run_is_authentic(play.mode, player_app_run_changes(app))
                /* No words are decided for a game with mods alone. */
                ? (player_app_run_changes(app) & PLAYER_RUN_CHEATS
                       ? NK_UI_STR(ADAPTER_TITLE_CHEATS_DESCRIPTION) : "")
            : ace_offered ? NK_UI_STR(ADAPTER_TITLE_AUTHENTIC_DESCRIPTION)
                          : NK_UI_STR(ADAPTER_MODE_AUTHENTIC_NO_ACE_DESCRIPTION);
        /* The title's texture pack (contract 10.12): its folder's name and what it lists, as
           read when the page opened or the pack changed. */
        const char *pack = player_settings_title_pack(settings, game->disc_id);
        const PlayerTexturePackInfo *info = player_app_title_pack_info(app, title);
        model->texpack_row = true;
        model->texpack_chosen = pack != NULL;
        if (!pack) {
            snprintf(player->texpack_value, sizeof(player->texpack_value), "%s",
                     NK_UI_STR(ADAPTER_TEXPACK_NONE));
            snprintf(player->texpack_sentence, sizeof(player->texpack_sentence),
                     NK_UI_STR(ADAPTER_TEXPACK_CHOOSE));
        } else if (info && info->ok) {
            snprintf(player->texpack_value, sizeof(player->texpack_value), NK_UI_STR(ADAPTER_TEXPACK_COUNT),
                     info->name, info->textures,
                     info->textures == 1u ? NK_UI_STR(ADAPTER_TEXPACK_TEXTURE)
                                          : NK_UI_STR(ADAPTER_TEXPACK_TEXTURES));
            if (info->missing > 1u)
                snprintf(player->texpack_sentence, sizeof(player->texpack_sentence),
                         NK_UI_STR(ADAPTER_TEXPACK_MISSING), info->missing);
            else
                snprintf(player->texpack_sentence, sizeof(player->texpack_sentence), "%s",
                         info->missing ? NK_UI_STR(ADAPTER_TEXPACK_MISSING_ONE) : NK_UI_STR(ADAPTER_TEXPACK_IN_USE));
        } else {
            snprintf(player->texpack_value, sizeof(player->texpack_value), "%s",
                     NK_UI_STR(ADAPTER_TEXPACK_REFUSED));
            snprintf(player->texpack_sentence, sizeof(player->texpack_sentence),
                     NK_UI_STR(ADAPTER_TEXPACK_REFUSAL_DETAILS),
                     info && info->error[0] ? info->error : NK_UI_STR(ADAPTER_TEXPACK_UNREAD));
        }
        {
            /* The title's own render scale (#3391), kept from its pause menu too. */
            char scale[16], value[64];
            bool own = false;
            const int chosen_scale = player_settings_title_render_scale(settings, game->disc_id, &own);
            snprintf(scale, sizeof(scale), NK_UI_STR(ADAPTER_RENDER_SCALE_VALUE), chosen_scale);
            snprintf(value, sizeof(value), own ? "%s" : NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE), scale);
            /* Performance mode (#5339) starts the game at 1x and keeps the choice, which can still be
               changed here. At 1x there is nothing to hold, as on the Settings page. */
            const bool held = settings->performance_mode && chosen_scale != 1;
            snprintf(player->title_render_scale, sizeof(player->title_render_scale),
                     held ? NK_UI_STR(SETTINGS_PERFORMANCE_HELD_FORMAT) : "%s", value);
            model->render_scale_value = player->title_render_scale;
            if (held) model->render_scale_note = NK_UI_STR(SETTINGS_TITLE_RENDER_SCALE_HELD);
        }
        model->texpack_value = player->texpack_value;
        model->texpack_sentence = player->texpack_sentence;
        player_ui_fill_texpack_zip(player, app, game, info, model);
    }
    model->enhanced_tab = player->enhanced_tab;
    model->enhanced_row_count = 0;
    /* The library's value as a session uses it: the graphics preset's where it sets the
       part (#2150), which the library page names, "On (Ultra)". */
    const PlayerGraphicsPresetRow *preset =
        player_graphics_preset_row(player_app_graphics_preset(app));
    bool wide_shown_on = false;
    for (size_t layout_index = 0;
         layout_index < sizeof(k_player_ui_enhanced_layout) / sizeof(k_player_ui_enhanced_layout[0]);
         layout_index++) {
        const int p = k_player_ui_enhanced_layout[layout_index].part;
        if (p == PLAYER_PART_WIDE_SHAPE && !wide_shown_on) continue;
        const PlayerEnhancedPartInfo *info = player_enhanced_part(p);
        PlayerUiEnhancedRow *row = &model->enhanced_rows[model->enhanced_row_count++];
        int library = player_settings_library_part(settings, p);
        row->part = p;
        row->group = k_player_ui_enhanced_layout[layout_index].group;
        row->name = info->name;
        row->sentence = info->sentence;
        row->labels = info->labels;
        row->label_count = info->value_count;
        row->unavailable_label = 0;
        row->library_value = NULL;
        row->selected_index = player_ui_enhanced_value_index(p, library);
        row->inherited = false;
        row->needs_update = facts && (facts->missing & player_part_feature(p));
        row->disabled = false;
        row->disabled_reason = NULL;
        row->tag = player_ui_enhanced_tag(p);
        row->experimental = player_enhanced_part_experimental(p);
        row->value = player_enhanced_part_label(p, library);
        row->on = library != 0;
        row->stored_on = row->on;
        if (title < 0 && preset && preset->part[p] >= 0) {
            snprintf(player->enhanced_values[p], sizeof(player->enhanced_values[p]),
                     NK_UI_STR(ADAPTER_PART_VALUE_WITH_PRESET),
                     player_enhanced_part_label(p, library), preset->label);
            row->value = player->enhanced_values[p];
        }
        if (title >= 0) {
            int own = player_app_title_part(app, title, p);
            row->inherited = own < 0;
            row->selected_index = own < 0 ? 0 :
                player_ui_enhanced_value_index(p, own) + 1;
            snprintf(player->enhanced_library_values[p], sizeof(player->enhanced_library_values[p]),
                     NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE), player_enhanced_part_label(p, library));
            row->library_value = player->enhanced_library_values[p];
            if (own < 0) {
                snprintf(player->enhanced_values[p], sizeof(player->enhanced_values[p]),
                         NK_UI_STR(ADAPTER_MODE_LIBRARY_VALUE), player_enhanced_part_label(p, library));
                row->value = player->enhanced_values[p];
            } else {
                row->value = player_enhanced_part_label(p, own);
                row->on = own != 0;
            }
            if (p == PLAYER_PART_LOAD && !player_app_title_can_choose_short_waits(app, title)) {
                row->unavailable_label = player_ui_enhanced_value_index(p, ACE_LOAD_FAST) + 1;
                /* Keep the saved choice visible so it can be changed. In a title
                   without Ace it does not take effect on launch. */
                if ((own < 0 ? library : own) == ACE_LOAD_FAST) {
                    row->on = false;
                    row->sentence = NK_UI_STR(ADAPTER_LOADING_ACE_REQUIRED);
                }
            }
            /* A switch the game's own package does not have stays on the page and says so.
               The saved choice can still be changed, as Short waits' can. */
            const char *missing = player_app_title_part_missing(app, title, p);
            if (missing[0]) {
                row->on = false;
                row->sentence = missing;
            }
            /* A timing package turns smooth motion off but keeps the saved choice (contract 10.5). */
            if (p == PLAYER_PART_SMOOTH && logic_60) {
                snprintf(player->enhanced_smooth_sentence,
                         sizeof(player->enhanced_smooth_sentence),
                         NK_UI_STR(ADAPTER_SMOOTH_AT_60_DESCRIPTION), row->value);
                row->value = player_ui_host() == NK_HOST_ANDROID ? NK_UI_STR(SETTINGS_OFF)
                                                                : ENHANCED_SMOOTH_AT_60_VALUE;
                row->sentence = player->enhanced_smooth_sentence;
                /* The row marks what runs, Off; its sentence names the choice it keeps. */
                row->selected_index = player_ui_enhanced_value_index(p, 0) + 1;
                row->inherited = false;
                row->on = false;
            }
        }
        /* Supersampling at a render scale of 3x or 4x (owner, 2026-11-15): where 4x is picked,
           the row says what it costs and that games use 2x until 4x anyway is picked. */
        if (p == PLAYER_PART_SSAA) {
            int own = title >= 0 ? player_app_title_part(app, title, p) : -1;
            row->sentence = player_ssaa_sentence(
                own >= 0 ? own : library,
                title >= 0 ? player_settings_title_render_scale(settings, app->games[title].disc_id, NULL)
                           : player_settings_enhanced_render_scale(settings));
        }
        if (player_display_part_sentence(app, p)) row->sentence = player_display_part_sentence(app, p);
        if (model->enhanced_on) {
            const char *unavailable =
                player_enhanced_part_unavailable_label(p, row->on, smooth_on);
            if (unavailable) {
                /* The row shows what runs, as its line did before the tabs: "Off" while Smooth
                   motion is on. The choice it keeps is in the settings and comes back with
                   Smooth motion off. Widescreen is the one part with such a value
                   (player_enhanced_part_unavailable_label). */
                row->disabled = true;
                row->disabled_reason = NK_UI_STR(ADAPTER_SMOOTH_BLOCKS_WIDESCREEN);
                row->value = unavailable;
                row->selected_index = player_ui_enhanced_value_index(p, 0) + (title >= 0 ? 1 : 0);
                row->inherited = false;
                row->on = false;
            }
        }
        if (!model->enhanced_on) {
            row->disabled = true;
            row->disabled_reason = NK_UI_STR(ADAPTER_PART_AUTHENTIC_DISABLES);
        } else if (p == PLAYER_PART_HDR && !player_ui_hdr_available(app, player->window)) {
            row->disabled = true;
            row->disabled_reason = NK_UI_STR(ADAPTER_HDR_UNAVAILABLE);
        } else if (title >= 0 && row->tag != NULL &&
                   (chosen != PLAYER_PLAY_ACE || !player_app_title_has_ace(app, title))) {
            /* A saved Ace whose package has gone is no Ace: its Ace-only rows stay dimmed. */
            row->disabled = true;
            row->disabled_reason = player_app_title_has_ace(app, title)
                ? NK_UI_STR(ADAPTER_PART_ACE_REQUIRED)
                : PLAYER_UI_ACE_NEEDS_PACKAGE;
        } else if (p == PLAYER_PART_SMOOTH && title >= 0 && logic_60) {
            row->disabled = true;
            row->disabled_reason = NK_UI_STR(ADAPTER_PART_LOGIC_60_ON);
        }
        /* Performance mode (#5339) holds the part off: the row keeps the player's choice, which
           can still be changed, and the panel says what runs. */
        if (row->on && player_settings_performance_holds_part(settings, p)) {
            row->sentence = NK_UI_STR(SETTINGS_PERFORMANCE_HELD_SENTENCE);
        }
        if (p == PLAYER_PART_WIDE) wide_shown_on = row->on;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    {
        /* Whose page it is, its play mode and each row's value, as drawn; printed on change. */
        char line[sizeof(player->enhanced_reported)];
        int used = snprintf(line, sizeof(line), "title=%s|mode=%s|sentence=%s",
                            title >= 0 ? app->games[title].disc_id : "library",
                            model->enhanced_mode, model->enhanced_mode_sentence);
        for (int p = 0; p < (int)model->enhanced_row_count && used > 0 &&
                        (size_t)used < sizeof(line); p++) {
            used += snprintf(line + used, sizeof(line) - (size_t)used, "|%s=%s",
                             player_enhanced_part(model->enhanced_rows[p].part)->key,
                             model->enhanced_rows[p].value);
        }
        if (model->render_scale_value != NULL && used > 0 && (size_t)used < sizeof(line)) {
            used += snprintf(line + used, sizeof(line) - (size_t)used, "|render_scale=%s",
                             model->render_scale_value);
        }
        /* The sentences that change with the run: Supersampling's, which warns at a render scale of
           3x or 4x, and those of the two parts a display or driver may not have. */
        for (int p = 0; p < (int)model->enhanced_row_count; p++) {
            const int part = model->enhanced_rows[p].part;
            if ((part == PLAYER_PART_SSAA || part == PLAYER_PART_LATENCY || part == PLAYER_PART_HDR) &&
                used > 0 && (size_t)used < sizeof(line)) {
                used += snprintf(line + used, sizeof(line) - (size_t)used, "|%s_sentence=%s",
                                 player_enhanced_part(part)->key, model->enhanced_rows[p].sentence);
            }
        }
        /* Each switch this game's own package does not have, with the reason its row shows. */
        for (int p = 0; title >= 0 && p < (int)model->enhanced_row_count; p++) {
            const PlayerUiEnhancedRow *row = &model->enhanced_rows[p];
            if (used > 0 && (size_t)used < sizeof(line) &&
                player_app_title_part_missing(app, title, row->part)[0]) {
                used += snprintf(line + used, sizeof(line) - (size_t)used, "|%s_missing=%s",
                                 player_enhanced_part(row->part)->key, row->sentence);
            }
        }
        if (strcmp(line, player->enhanced_reported) != 0) {
            snprintf(player->enhanced_reported, sizeof(player->enhanced_reported), "%s", line);
            printf("[PLAYER_UI_TEST] next_ui_enhanced_page %s\n", line);
        }
    }
    {
        char groups[768] = "";
        char line[sizeof(player->enhanced_layout_reported)];
        size_t used = 0u;
        PlayerUiEnhancedGroup previous = PLAYER_UI_ENHANCED_GROUP_COUNT;
        for (int i = 0; i < model->enhanced_row_count && used < sizeof(groups); i++) {
            const PlayerUiEnhancedRow *row = &model->enhanced_rows[i];
            if (row->group != previous) {
                int n = snprintf(groups + used, sizeof(groups) - used, "%s%s:",
                                 used == 0u ? "" : ";",
                                 player_ui_enhanced_group_label(row->group));
                if (n < 0 || (size_t)n >= sizeof(groups) - used) break;
                used += (size_t)n;
                previous = row->group;
            } else {
                int n = snprintf(groups + used, sizeof(groups) - used, ",");
                if (n < 0 || (size_t)n >= sizeof(groups) - used) break;
                used += (size_t)n;
            }
            {
                const char *key = player_enhanced_part(row->part)->key;
                int n = snprintf(groups + used, sizeof(groups) - used, "%s", key);
                if (n < 0 || (size_t)n >= sizeof(groups) - used) break;
                used += (size_t)n;
            }
        }
        snprintf(line, sizeof(line), "title=%s|preset=%s|groups=%s|tab=%d",
                 title >= 0 ? app->games[title].disc_id : "library",
                 model->preset != NULL ? model->preset : "Custom", groups,
                 model->enhanced_tab);
        if (strcmp(line, player->enhanced_layout_reported) != 0) {
            snprintf(player->enhanced_layout_reported, sizeof(player->enhanced_layout_reported),
                     "%s", line);
            printf("[PLAYER_UI_TEST] next_ui_enhanced_layout %s\n", line);
        }
    }
#endif
}

/* Local play (#4085): the Online play page's switch sentence, its card's role line, and, while
   it is on, the Online and developer row's value and the page's status. */
static void player_ui_local_play_fill(PlayerUiNk *player, const PlayerApp *app,
                                      PlayerUiSettingsModel *model) {
    char shown[PLAYER_LOCAL_PLAY_ADDRESS_MAX];
    bool hosting = false;
    /* The address is not this device's any more (#5662): what the player must act on. */
    const char *address_gone = player_app_local_play_address_gone_text(app, true);
    model->local_play = player_app_local_play_consented(&app->settings);
    if (model->local_play) {
        (void)player_local_play_address_problem(app->settings.local_play_address, &hosting);
        snprintf(shown, sizeof(shown), "%.*s",
                 (int)strcspn(app->settings.local_play_address, "/"),
                 app->settings.local_play_address);
        if (address_gone != NULL) {
            snprintf(player->settings_local_play_sentence,
                     sizeof(player->settings_local_play_sentence), "%s", address_gone);
        } else {
            snprintf(player->settings_local_play_sentence,
                     sizeof(player->settings_local_play_sentence),
                     hosting ? NK_UI_STR(SETTINGS_LOCAL_PLAY_HOSTING_FORMAT)
                             : NK_UI_STR(SETTINGS_LOCAL_PLAY_JOINING_FORMAT), shown);
        }
        if (!app->online_play_notice[0]) {
            snprintf(player->settings_online_play_status,
                     sizeof(player->settings_online_play_status), "%s",
                     player->settings_local_play_sentence);
        }
    } else {
        snprintf(player->settings_local_play_sentence, sizeof(player->settings_local_play_sentence),
                 "%s", NK_UI_STR(SETTINGS_LOCAL_PLAY_OFF_SENTENCE));
    }
    if (app->local_play_notice[0] && address_gone == NULL) {
        snprintf(player->settings_local_play_sentence, sizeof(player->settings_local_play_sentence),
                 "%s", app->local_play_notice);
    }
    /* The host refuses Local play's network (#5103): that is what the player must act on. */
    if (player_app_local_play_blocked_text(app) != NULL) {
        snprintf(player->settings_local_play_sentence, sizeof(player->settings_local_play_sentence),
                 "%s", player_app_local_play_blocked_text(app));
    }
    model->local_play_sentence = player->settings_local_play_sentence;
    model->local_play_card = app->local_play_card;
    model->hosting_room = player_app_can_show_room(app);
    model->discovery = &app->discovery;
    model->discovery_status = app->discovery_status;
    model->local_play_card_ready = false;
    player->settings_local_play_card_line[0] = '\0';
    if (app->local_play_card) {
        const char *address = app->local_play_card_address;
        model->local_play_card_already_on =
            model->local_play && app->settings.local_play_consent_card < PLAYER_LOCAL_PLAY_CARD &&
            strcmp(app->settings.local_play_consent, address) == 0;
        if (address[0] && player_local_play_address_problem(address, &hosting) == NULL) {
            if (hosting) {
                /* The subnet the host accepts devices from, as the card names it. */
                uint32_t ip = 0u;
                unsigned prefix = 0u;
                char subnet[24];
                (void)nk_relay_parse_ipv4_prefix(address, &ip, &prefix);
                const uint32_t net = prefix >= 32u ? ip : ip & ~(UINT32_MAX >> prefix);
                snprintf(subnet, sizeof(subnet), "%u.%u.%u.%u/%u", (unsigned)(net >> 24),
                         (unsigned)((net >> 16) & 0xffu), (unsigned)((net >> 8) & 0xffu),
                         (unsigned)(net & 0xffu), prefix);
                snprintf(shown, sizeof(shown), "%.*s", (int)strcspn(address, "/"), address);
                snprintf(player->settings_local_play_card_line,
                         sizeof(player->settings_local_play_card_line),
                         NK_UI_STR(SETTINGS_LOCAL_CONSENT_HOST_FORMAT), shown, subnet,
                         (unsigned)NK_LAN_HOST_MAX_LOBBY);
            } else {
                snprintf(player->settings_local_play_card_line,
                         sizeof(player->settings_local_play_card_line),
                         NK_UI_STR(SETTINGS_LOCAL_CONSENT_JOIN_FORMAT), address);
            }
            model->local_play_card_ready = true;
        } else {
            snprintf(player->settings_local_play_card_line,
                     sizeof(player->settings_local_play_card_line), "%s",
                     NK_UI_STR(SETTINGS_LOCAL_CONSENT_NO_ADDRESS));
        }
    }
    model->local_play_card_line = player->settings_local_play_card_line;
}

/* The Settings pages' model, from the player's settings. */
#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* NK_UI_TEST_ONLINE_ROWS_ALL (player_ui_test.c): Discord status and Achievements both on offer. */
bool player_ui_test_online_rows_all(void);
#endif

static void player_ui_choose_section(PlayerUiNk *player, PlayerUiSection section) {
    PlayerUiSection from = player->settings_section;
    player->settings_section = section;
    NkUiId focus = player_ui_section_first(section);
    if (section == PLAYER_UI_SECTIONS && from < PLAYER_UI_DISPLAY)
        focus = PLAYER_UI_ID_SETTINGS_SECTION + from;
    if (section == PLAYER_UI_GAMES && from == PLAYER_UI_DISPLAY)
        focus = PLAYER_UI_ID_SETTINGS_DISPLAY;
    /* The old list is still being laid out when a section is activated.
       Its focus graph cannot resolve a control from the next list. */
    player->section_focus = focus;
}

static UiKeyboardPaste player_ui_paste_clipboard(UiKeyboard *keyboard);

static void player_ui_settings_search(PlayerUiNk *player, bool open) {
    player->text_box_press = false;
    player->settings_query[0] = '\0';
    player->settings_paste = UI_KEYBOARD_PASTE_WHOLE;
    if (open) {
        ui_keyboard_init(&player->settings_search, player->settings_query,
                         sizeof(player->settings_query) - 1, player_ui_find_accepts, NULL);
        player->section_focus = PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_DEFAULT;
    } else {
        player->settings_search.text = NULL;
        player->section_focus = player->settings_portrait && player->settings_section != PLAYER_UI_SECTIONS
            ? player_ui_section_first(player->settings_section) : PLAYER_UI_ID_SETTINGS_SEARCH;
    }
}

static void player_ui_settings_edited(PlayerUiNk *player, UiKeyboardPaste paste, bool hardware) {
    player->settings_paste = paste;
    nk_ui_scroll_to(player->ui, PLAYER_UI_ID_SETTINGS_RESULTS, 0);
    if (hardware) player->section_focus = PLAYER_UI_ID_LIBRARY_FIND_DONE;
}

bool player_ui_nk_settings_back(PlayerUiNk *player) {
    if (!player || player->last_view != VIEW_SETTINGS ||
        player->last_move_page || player->last_performance_page) return false;
    if (player->settings_search.text)
        player_ui_settings_search(player, false);
    else if (player->settings_section == PLAYER_UI_DISPLAY)
        player_ui_choose_section(player, PLAYER_UI_GAMES);
    else if (player->settings_portrait && player->settings_section != PLAYER_UI_SECTIONS)
        player_ui_choose_section(player, PLAYER_UI_SECTIONS);
    else return false;
    return true;
}

static PlayerUiAction player_ui_render_settings(PlayerUiNk *player, PlayerApp *app,
                                                NkUiScale scale) {
    PlayerUiSettingsModel model;
    memset(&model, 0, sizeof(model));
    model.host = player_ui_nk_host();
    /* Settings > Online and developer builds its Discord status row from these (#4896); they
       are set for every page, not only Updates. */
    model.go_offline = nk_offline();
    model.go_offline_game = player_app_go_offline_text(app, model.host);
    model.discord_presence = app->settings.discord_presence;
    model.discord_available = nk_discord_available();
    model.build_unavailable = !title_page_can_build_here(model.host);
    switch (app->active_view) {
        case VIEW_ONLINE_SETTINGS:
            model.page = app->achievements_sign_out_asked
                ? PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_OUT
                : app->steam_art_settings_open ? PLAYER_UI_SETTINGS_PAGE_STEAM_ART
                                               : PLAYER_UI_SETTINGS_PAGE_ONLINE;
            break;
        case VIEW_CHEAT_DB:
        case VIEW_CHEAT_DB_BUSY: model.page = PLAYER_UI_SETTINGS_PAGE_CHEAT_DB; break;
        case VIEW_CHEAT_DB_CONFIRM: model.page = PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM; break;
        case VIEW_ONLINE_CHECK: model.page = PLAYER_UI_SETTINGS_PAGE_ONLINE_CHECK; break;
        case VIEW_ONLINE_PLAY_SETTINGS: model.page = PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY; break;
        case VIEW_ONLINE_PLAY_CARD: model.page = PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD; break;
        case VIEW_ONLINE_PLAY_SERVERS:
            model.page = PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS;
            break;
        case VIEW_ACHIEVEMENTS_CARD: model.page = PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD; break;
        case VIEW_ACHIEVEMENTS_SIGN_IN:
            model.page = PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN;
            break;
        case VIEW_ACCESSIBILITY_SETTINGS: model.page = PLAYER_UI_SETTINGS_PAGE_ACCESSIBILITY; break;
        case VIEW_ACE_SETTINGS: model.page = PLAYER_UI_SETTINGS_PAGE_ACE; break;
        case VIEW_PREREQ_ABOUT:
            model.notices_from_about = app->notices_from_about;
            if (app->license_doc.open) {
                model.page = PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC;
                model.license_doc_kind = (PlayerUiLicenseDoc)app->license_doc.kind;
                model.license_doc_lines = app->license_doc.lines;
                model.license_doc_line_count = app->license_doc.line_count;
            } else {
                model.page = PLAYER_UI_SETTINGS_PAGE_NOTICES;
                if (!player->bundled_license_docs_ready) {
                    for (size_t doc = 0u; doc < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++doc) {
                        player->bundled_license_docs[doc] = player_app_bundled_license_path(
                            app, (PlayerLicenseDocument)doc, NULL, 0u);
                    }
                    player->bundled_license_docs_ready = true;
                }
                for (size_t doc = 0u; doc < (size_t)PLAYER_UI_LICENSE_DOC_COUNT; ++doc) {
                    model.bundled_license_docs[doc] = player->bundled_license_docs[doc];
                }
            }
            break;
        case VIEW_CONFIRM_REMOVE_TOOLS:
            model.page = PLAYER_UI_SETTINGS_PAGE_REMOVE_TOOLS;
            model.tools_packed = app->tools_packed;
            break;
        case VIEW_BUILD_CACHE: model.page = PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE; break;
        case VIEW_UPDATES: model.page = PLAYER_UI_SETTINGS_PAGE_UPDATES; break;
        case VIEW_PROBLEM_REPORT: model.page = PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT; break;
        case VIEW_CONFIRM_FACTORY_RESET:
            model.page = app->factory_delete_asked ? PLAYER_UI_SETTINGS_PAGE_FACTORY_DELETE
                                                   : PLAYER_UI_SETTINGS_PAGE_FACTORY_RESET;
            model.factory_delete_extra = app->factory_delete_extra;
            model.factory_delete_size = model.factory_delete_extra_size =
                app->factory_delete_size == PLAYER_FACTORY_DELETE_MEASURING
                    ? NK_UI_STR(SETTINGS_MEASURING) : NK_UI_STR(SETTINGS_UNKNOWN);
            if (app->factory_delete_size == PLAYER_FACTORY_DELETE_MEASURED) {
                scr_flow_bytes(player->reset_size, sizeof(player->reset_size),
                               app->factory_delete_bytes +
                                   (app->factory_delete_extra ? app->factory_delete_extra_bytes
                                                              : 0u));
                scr_flow_bytes(player->reset_extra_size, sizeof(player->reset_extra_size),
                               app->factory_delete_extra_bytes);
                model.factory_delete_size = player->reset_size;
                model.factory_delete_extra_size = player->reset_extra_size;
            }
            if (!player->reset_folders_ready) {
                player->reset_folder_count = player_app_factory_reset_folders(
                    app, player->reset_folders, PLAYER_UI_RESET_FOLDERS);
                for (size_t i = 0; i < player->reset_folder_count; ++i) {
                    player_ui_display_in_place(player->reset_folders[i], NK_MAX_PATH);
                }
                player->reset_folders_ready = true;
            }
            for (size_t i = 0; i < player->reset_folder_count; ++i) {
                model.reset_folders[model.reset_folder_count++] = player->reset_folders[i];
            }
            break;
        case VIEW_PSP_FONTS: {
            const GameRecord *disc = player_app_fonts_disc(app);
            model.page = PLAYER_UI_SETTINGS_PAGE_FONTS;
            model.fonts_from_title = app->fonts_page_from_title;
            if (app->wizard.font_slot_detail[0][0] == '\0') player_app_refresh_font_status(app);
            model.font_line_count = player_ui_font_lines(
                app, model.font_lines, sizeof(model.font_lines) / sizeof(model.font_lines[0]));
            model.font_message = player_ui_font_message(app, &model.font_message_kind);
            model.font_own_count = app->wizard.font_own_count;
            model.font_imports_present = app->wizard.font_imports_present;
            model.font_disc_title = disc ? (disc->title_name[0] ? disc->title_name : disc->disc_id)
                                         : NULL;
            model.font_details = app->fonts_page_details;
            break;
        }
        case VIEW_SETTINGS:
        default:
            model.page = app->move.open ? PLAYER_UI_SETTINGS_PAGE_SAVES
                       : app->performance_page ? PLAYER_UI_SETTINGS_PAGE_PERFORMANCE
                                               : PLAYER_UI_SETTINGS_PAGE_MAIN;
            break;
    }
    model.performance_mode = app->settings.performance_mode;
    model.resolution_native = app->settings.resolution_scale == 1;
    if (model.page == PLAYER_UI_SETTINGS_PAGE_PERFORMANCE) {
        model.gpu_kill_variants = app->settings.gpu_kill_variants;
        model.gpu_prewarm = app->settings.gpu_prewarm;
        model.gpu_startup_check = app->settings.gpu_startup_check;
        for (int s = PLAYER_SPARES_NOTHING + 1; s < PLAYER_SPARES_COUNT; ++s) {
            (void)player_performance_part_names((PlayerPerformanceSaving)s,
                                                player->performance_parts[s],
                                                sizeof(player->performance_parts[s]));
        }
        model.performance_gpu = player->performance_parts[PLAYER_SPARES_GPU];
        model.performance_gpu_memory = player->performance_parts[PLAYER_SPARES_GPU_MEMORY];
        model.performance_cpu = player->performance_parts[PLAYER_SPARES_CPU];
    }
    if (player_app_asking_remove_fonts(app)) model.page = PLAYER_UI_SETTINGS_PAGE_REMOVE_FONTS;
    model.resolution = player_ui_resolution_word(app->settings.resolution_scale);
    if (app->settings.enhanced.library != PLAYER_PLAY_ENHANCED) {
        /* The library plays in Authentic, which always draws at 1x: the row says where a higher scale
           counts, and it is the preset's while one is chosen. In Performance mode it is still the
           choice, which the page marks as held. */
        const int scale = player_settings_title_render_scale(&app->settings, NULL, NULL);
        snprintf(player->settings_resolution, sizeof(player->settings_resolution),
                 NK_UI_STR(ADAPTER_RESOLUTION_ENHANCED_FORMAT), scale);
        model.resolution = scale > 1 ? player->settings_resolution : player_ui_resolution_word(scale);
        model.resolution_native = scale == 1;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (model.page == PLAYER_UI_SETTINGS_PAGE_MAIN &&
        strcmp(player->settings_resolution_reported, model.resolution) != 0) {
        snprintf(player->settings_resolution_reported, sizeof(player->settings_resolution_reported), "%s",
                 model.resolution);
        printf("[PLAYER_UI_TEST] next_ui_settings_resolution value=%s%s\n", model.resolution,
               model.performance_mode && !model.resolution_native ? " held" : "");
    }
#endif
    model.pacing = app->settings.fps_cap < 0 ? NK_UI_STR(SETTINGS_PACING_PSP_TIMING)
                                            : NK_UI_STR(SETTINGS_PACING_NO_EXTRA_CAP);
    model.pacing_sentence = NK_UI_STR(ADAPTER_PACING_DESCRIPTION);
    model.scaling = player_present_scaling_label(app->settings.present_scaling);
    model.preset = player_app_graphics_preset_label(app);
    model.vsync = app->settings.vsync;
    model.pause_in_background = app->settings.pause_in_background;
    model.display_refresh_hz = player_ui_display_refresh_hz(player->window);
    model.fullscreen = app->settings.fullscreen;
    model.volume = app->settings.master_volume;
    model.moving_icons = app->settings.moving_icons;
    model.ui_sounds = app->settings.ui_sounds;
    model.launcher_music = app->settings.launcher_music;
    model.launcher_music_value = player_ui_music_row_value(app->settings.launcher_music,
                                                           player_ui_music_state(player->music));
    model.music_volume = app->settings.launcher_music_volume;
    model.save_backup_keep = app->settings.save_backup_keep;
    model.move_summary = app->move.summary;
    model.move_restart = app->move.restart;
    model.move_use = app->move.review.choices > 0u;
    model.move_next = app->move.review.choices > 1u;
    model.move_remove = app->move.review.folders > 0u;
    if (app->move.question == PLAYER_MOVE_RESTART) {
        model.move_question = NK_UI_STR(SETTINGS_MOVE_RESTART_ASK);
        model.move_confirm = NK_UI_STR(SETTINGS_MOVE_RESTART);
    } else if (app->move.question == PLAYER_MOVE_REMOVE) {
        model.move_question = NK_UI_STR(SETTINGS_MOVE_REMOVE_ASK);
        model.move_confirm = NK_UI_STR(SETTINGS_REMOVE);
    } else if (app->move.question == PLAYER_MOVE_USE) {
        model.move_question = NK_UI_STR(SETTINGS_MOVE_USE_ASK);
        model.move_confirm = NK_UI_STR(REMOVE_SAVES_REPLACE);
    }
    model.game_music = app->settings.launcher_game_music;
    model.launcher_fullscreen = app->settings.launcher_fullscreen;
    model.launcher_fullscreen_choice = player->launcher_fullscreen_choice;
    model.nickname = app->settings.nickname;
    model.language = player_language_label(app->settings.game_language);
    model.build_speed = package_build_speed_name(app->settings.build_speed);
    switch (app->settings.build_speed) {
    case PACKAGE_BUILD_SPEED_BACKGROUND:
        model.build_speed_sentence = NK_UI_STR(ADAPTER_BUILD_SPEED_BACKGROUND);
        break;
    case PACKAGE_BUILD_SPEED_FASTEST:
        model.build_speed_sentence = NK_UI_STR(ADAPTER_BUILD_SPEED_FASTEST);
        break;
    default:
        model.build_speed_sentence = NK_UI_STR(ADAPTER_BUILD_SPEED_BALANCED);
        break;
    }
    player_ui_fill_enhanced(player, app, &model);
    if (app->settings.interface_size_pct > 0) {
        snprintf(player->settings_interface_size, sizeof(player->settings_interface_size),
                 NK_UI_STR(ADAPTER_INTERFACE_SIZE_PERCENT),
                 app->settings.interface_size_pct);
        model.interface_size = player->settings_interface_size;
    } else {
        model.interface_size = NK_UI_STR(ADAPTER_INTERFACE_SIZE_AUTO);
    }
    model.text_size = player_text_size_label(app->settings.text_size_pct);
    model.high_contrast_choice = player_system_choice_label(app->settings.high_contrast_choice);
    model.icon_size = app->settings.icon_size;
    model.reduce_motion_choice = player_system_choice_label(app->settings.reduce_motion_choice);
    model.high_contrast = player_app_high_contrast_focus(app);
    model.reduce_motion = player_app_reduce_motion(app);
    model.system_name = nk_platform_host_kind() == NK_HOST_WINDOWS
        ? "Windows" : NK_UI_STR(ADAPTER_SYSTEM_FALLBACK);
    model.system_scale_pct = player->system_scale_pct;
    model.system_high_contrast = app->system_high_contrast;
    model.system_reduced_motion = app->system_reduced_motion;
    model.launcher_theme = player_ui_launcher_theme_name(app);
    snprintf(player->settings_controller, sizeof(player->settings_controller), "%s",
             player_ui_controller_label(&app->settings));
    if (player_ui_host_is_pc(model.host) || app->settings.controller_connected)
        model.controller_line = player->settings_controller;
    /* nk_platform_get_path creates the folder, and it cannot change while the
       player runs, so it is looked up once. */
    if (player->settings_saves[0] == '\0' &&
        !nk_platform_get_path(NK_PATH_SAVES, player->settings_saves,
                              sizeof(player->settings_saves))) {
        player->settings_saves[0] = '\0';
    }
    model.saves_folder = player->settings_saves;
    model.online_news = app->settings.online_news;
    model.news_available = app->news_available;
    model.online_reports = app->settings.online_reports;
    model.developer_mode = app->settings.developer_mode;
    {
        /* Online play (#1139): on only with the consent card's answer for the server. */
        const char *srv = app->settings.online_play_server[0] ? app->settings.online_play_server
                                                              : NK_ADHOC_DEFAULT_SERVER;
        const char *label = NULL;
        size_t rows = 0u;
        model.online_play = player_app_online_play_consented(&app->settings);
        model.online_play_server = srv;
        for (size_t i = 0u; i < nk_adhoc_server_preset_count() &&
                            rows < PLAYER_UI_ONLINE_PLAY_SERVERS_MAX; ++i) {
            const NkAdhocServerPreset *p = nk_adhoc_server_preset(i);
            if (!p || !p->host) continue;
            if (strcmp(srv, p->host) == 0) label = p->label;
            player->settings_online_play_servers[rows++] =
                (PlayerUiOnlineServer){p->label, p->host, "", false};
        }
        for (size_t i = 0u; i < app->online_play_list.count &&
                            rows < PLAYER_UI_ONLINE_PLAY_SERVERS_MAX; ++i) {
            const NkAdhocListEntry *e = &app->online_play_list.entries[i];
            if (!label && strcmp(srv, e->host) == 0) label = e->name;
            player->settings_online_play_servers[rows++] =
                (PlayerUiOnlineServer){e->name, e->host, e->location, true};
        }
        model.online_play_servers = player->settings_online_play_servers;
        model.online_play_server_count = rows;
        /* NULL where no list names it: a host typed in, or a downloaded list's entry while that
           list (kept one session) is not loaded; the page then says "Other server". */
        model.online_play_server_label = label;
        model.online_play_list_status = app->online_play_list_status;
        model.online_play_list_busy = app->online_play_list_busy;
        model.online_play_list_live = app->online_play_list_live;
        model.online_play_list_downloadable = app->online_play_list_downloadable;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (app->active_view == VIEW_ONLINE_PLAY_SERVERS && !model.online_play_list_busy) {
            static char last[256];
            if (strcmp(last, model.online_play_list_status) != 0) {
                snprintf(last, sizeof(last), "%s", model.online_play_list_status);
                printf("[PLAYER_UI_TEST] picker live=%d first=%s status=%s\n", model.online_play_list_live,
                       app->online_play_list.count ? app->online_play_list.entries[0].host : "", last);
            }
        }
#endif
        model.update_check_available = app->update_check_available;
        model.online_play_card_server = app->online_play_card_server;
        {
            const NkAdhocStatusSource *status =
                nk_adhoc_status_source_for(app->online_play_card_server);
            model.online_play_card_count_host = status ? status->host : NULL;
        }
        model.online_play_card_already_on =
            player_app_online_play_consented(&app->settings) &&
            strcmp(app->settings.online_play_consent, app->online_play_card_server) == 0;
        {
            /* The card names exactly what a game will contact: the runtime's own parser
               (nk_launch.c passes the same string to it). */
            uint16_t lobby_port = 0u;
            uint16_t data_port = 0u;
            if (nk_adhoc_relay_parse_server(app->online_play_card_server,
                                            player->settings_online_play_card_host,
                                            sizeof(player->settings_online_play_card_host),
                                            &lobby_port, &data_port)) {
                model.online_play_card_lobby_port = lobby_port;
                model.online_play_card_data_port = data_port;
            }
            model.online_play_card_host = player->settings_online_play_card_host;
        }
        snprintf(player->settings_online_play_row, sizeof(player->settings_online_play_row),
                 model.online_play ? NK_UI_STR(ADAPTER_ONLINE_PLAY_ON)
                                   : NK_UI_STR(ADAPTER_ONLINE_PLAY_OFF), srv);
        if (app->online_play_notice[0]) {
            snprintf(player->settings_online_play_status,
                     sizeof(player->settings_online_play_status), "%s", app->online_play_notice);
        } else if (model.online_play) {
            snprintf(player->settings_online_play_status,
                     sizeof(player->settings_online_play_status),
                     NK_UI_STR(ADAPTER_ONLINE_PLAY_ACTIVE), srv);
        } else {
            snprintf(player->settings_online_play_status,
                     sizeof(player->settings_online_play_status), "%s",
                     NK_UI_STR(ADAPTER_ONLINE_PLAY_INACTIVE));
        }
        /* The host refuses the server's network (#5103): that is what the player must act on. */
        model.online_play_blocked = player_app_online_play_blocked_text(app);
        if (model.online_play_blocked != NULL) {
            snprintf(player->settings_online_play_status,
                     sizeof(player->settings_online_play_status), "%s", model.online_play_blocked);
        }
        model.online_play_row_value = player->settings_online_play_row;
        model.online_play_status = player->settings_online_play_status;
        model.online_play_console_id = app->online_play_console_id;
        model.online_play_console_id_shown = app->online_play_console_id_ok;
        model.online_play_console_id_locked = app->is_game_running;
        model.online_play_console_note = app->online_play_console_note;
        snprintf(player->settings_online_play_port, sizeof(player->settings_online_play_port),
                 "%u", (unsigned)(app->settings.online_play_port_offset <= 65535u
                                      ? app->settings.online_play_port_offset
                                      : NK_RELAY_PORT_OFFSET));
        model.online_play_port_offset = player->settings_online_play_port;
        model.cross_play = app->settings.multiplayer_cross_play;
        model.cross_play_waits = app->is_game_running;
        player_ui_local_play_fill(player, app, &model);
    }
    model.download_cover_art = app->settings.download_cover_art;
    model.cover_art_available = app->cover_art_available;
    model.steam_art = app->settings.steam_artwork;
    model.steam_art_available = nk_steam_host_supported(model.host);
    model.steam_art_key_chars = app->steam_art_key_chars;
    model.steam_art_key_note = app->steam_art_key_note;
    /* RetroAchievements (#1316) is on the Online and developer page. */
    model.achievements_enabled = app->settings.achievements_enabled;
    model.achievements_available = app->achievements_store_available;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (player_ui_test_online_rows_all()) {
        model.discord_available = true;
        model.achievements_available = true;
    }
#endif
    model.achievements_signed_in = app->achievements_signed_in;
    model.achievements_account = app->achievements_account[0] ? app->achievements_account : NULL;
    model.achievements_status = player_app_achievements_status_line(app);
    if (!model.achievements_status[0]) model.achievements_status = NULL;
    model.achievements_username = player->ra_form.username;
    model.achievements_password_chars = player_ui_sign_in_password_chars(&player->ra_form);
    model.achievements_sign_in_pending = app->achievements_sign_in_pending;
    model.achievements_unsent = app->achievements_unsent;
    /* Cheats turn achievements off for every game, so this page says so too
       (player_app_achievements_block; the title page adds the 60 FPS package). */
    if (model.achievements_enabled) {
        const char *blocked = player_app_achievements_block(app, -1);
        if (blocked) model.achievements_status = blocked;
        if (nk_offline()) model.achievements_status = NK_UI_STR(SHARED_OFFLINE);
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    {
        /* The RetroAchievements account row's line each time it changes, in hex so every byte reads back. */
        static char reported[sizeof(app->achievements_status) + 8];
        const char *line = model.achievements_status ? model.achievements_status : "";
        if (strcmp(reported, line) != 0) {
            snprintf(reported, sizeof(reported), "%s", line);
            printf("[PLAYER_UI_TEST] next_ui_settings_achievements enabled=%d status_hex=",
                   model.achievements_enabled ? 1 : 0);
            for (const char *c = line; *c; c++) printf("%02x", (unsigned)(unsigned char)*c);
            printf("\n");
        }
    }
#endif
    model.cheats = app->settings.cheats;
    model.cheat_db_status = app->cheat_db.status;
    model.cheat_db_detail = app->cheat_db.detail;
    model.cheat_db_installed = app->cheat_db.installed;
    model.cheat_db_status_ok = app->cheat_db.status_ok;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    {
        /* What the Cheat database page says, each time it changes: the installed day, the
           result line and its detail (test_next_ui_cheat_database_says_what_happened). */
        static char reported[sizeof(app->cheat_db.status) + sizeof(app->cheat_db.detail) +
                               sizeof(app->cheat_db.installed) + 48];
        char line[sizeof(reported)];
        snprintf(line, sizeof(line), "ok=%d installed=%s status=%s detail=%s",
                 app->cheat_db.status_ok ? 1 : 0, app->cheat_db.installed,
                 app->cheat_db.status, app->cheat_db.detail);
        if (strcmp(reported, line) != 0) {
            memcpy(reported, line, sizeof(reported));
            printf("[PLAYER_UI_TEST] next_ui_cheat_db %s\n", line);
        }
    }
#endif
    model.cheat_db_source = app->cheat_db.source.name;
    model.cheat_db_maintainer = app->cheat_db.source.maintainer;
    model.cheat_db_licence = app->cheat_db.source.licence;
    model.cheat_db_import = app->cheat_db.import_path[0] != '\0';
    model.cheat_db_replace = app->cheat_db.replace;
    model.cheat_db_download_available = app->cheat_db.download_available &&
                                        !nk_offline();
    model.cheat_db_busy = app->cheat_db.busy || app->cheat_db.picking;
    model.cheat_db_fetching_sources = app->cheat_db.fetching_sources;
    for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) {
        const PlayerOnlineCheckLine *line = &app->online_check.lines[i];
        PlayerUiOnlineCheckLine *row = &model.online_check[i];
        row->name = player_online_check_name((PlayerOnlineCheckFeature)i);
        row->text = player_online_check_text((PlayerOnlineCheckFeature)i, line->state);
        row->detail = line->detail;
        switch (line->state) {
            case PLAYER_ONLINE_CHECK_OK: row->tone = PLAYER_UI_ONLINE_CHECK_GOOD; break;
            case PLAYER_ONLINE_CHECK_NOT_SIGNED_IN: row->tone = PLAYER_UI_ONLINE_CHECK_PLAIN; break;
            case PLAYER_ONLINE_CHECK_OFF:
            case PLAYER_ONLINE_CHECK_NO_DATABASE:
            case PLAYER_ONLINE_CHECK_OFFLINE:
            case PLAYER_ONLINE_CHECK_READY:
            case PLAYER_ONLINE_CHECK_RUNNING:
            case PLAYER_ONLINE_CHECK_UNAVAILABLE:
            case PLAYER_ONLINE_CHECK_CANCELLED: row->tone = PLAYER_UI_ONLINE_CHECK_QUIET; break;
            default: row->tone = PLAYER_UI_ONLINE_CHECK_BAD; break;
        }
    }
    model.online_check_running = app->online_check.running;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (app->active_view == VIEW_ONLINE_CHECK) {
        /* Each line of Check online features when it changes. */
        static PlayerOnlineCheckLine reported[PLAYER_ONLINE_CHECK_COUNT];
        static bool any_reported;
        for (int i = 0; i < PLAYER_ONLINE_CHECK_COUNT; i++) {
            const PlayerOnlineCheckLine *line = &app->online_check.lines[i];
            if (any_reported && reported[i].state == line->state &&
                strcmp(reported[i].detail, line->detail) == 0) continue;
            reported[i] = *line;
            printf("[PLAYER_UI_TEST] next_ui_online_check %s: %s|%s\n",
                   player_online_check_name((PlayerOnlineCheckFeature)i),
                   player_online_check_text((PlayerOnlineCheckFeature)i, line->state),
                   line->detail);
        }
        any_reported = true;
    }
#endif
    /* An empty label is "Measuring…" while its result is on the way, else unknown. */
    model.shared_cache_size = app->shared_cache_size_label[0] || !app->build_storage_measuring
                                  ? app->shared_cache_size_label : NK_UI_STR(SETTINGS_MEASURING);
    model.tools_size = app->tools_size_label[0] || !app->build_storage_measuring
                           ? app->tools_size_label : NK_UI_STR(SETTINGS_MEASURING);
    model.cover_art_cache_size = app->cover_art_cache_size_label[0] || !app->cover_storage_measuring
                                     ? app->cover_art_cache_size_label
                                     : NK_UI_STR(SETTINGS_MEASURING);
    model.build_stopping = player_app_build_stopping_text(app);
    model.disc_list_imported = app->disc_list_source == NK_DISC_LIST_IMPORTED;
    model.disc_list_date = app->disc_list.date[0] ? app->disc_list.date : app->disc_list.version;
    model.disc_list_count = app->disc_list.rom_count;
    model.disc_list_note = app->disc_list_note;
    model.reset_waiting = player_app_factory_reset_asked(app);
    model.share_system_libraries = app->settings.share_system_libraries;
    model.build_when_added = app->settings.build_when_added;
    /* A warning about the settings file or the launcher window shows on every Settings page
       (#4763), and so do settings that could not be saved (#5585). What Clear, Remove or
       Refresh just did comes first, on the page that has those buttons, and goes when the
       player leaves it. */
    static char warnings[PLAYER_SETTINGS_NOTICES_MAX];
    player_app_settings_notices_join(app, warnings, sizeof(warnings));
    if (warnings[0] != '\0') model.notice = warnings;
    if (model.page == PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE && app->settings_result[0] != '\0') {
        static char shown[sizeof(app->settings_result) + sizeof(warnings) + 2];
        snprintf(shown, sizeof(shown), "%s%s%s", app->settings_result,
                 warnings[0] != '\0' ? " " : "", warnings);
        model.notice = shown;
    }
    /* The graphics preset's note (#2150) says where it applies, on the page that has its row:
       Settings > Enhanced. It is derived from the choice, so it goes with Custom and is back
       after a restart. */
    if (model.page == PLAYER_UI_SETTINGS_PAGE_ACE &&
        player_app_graphics_preset_note(app, player->settings_preset_note,
                                        sizeof(player->settings_preset_note))) {
        model.preset_notice = player->settings_preset_note;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (model.page == PLAYER_UI_SETTINGS_PAGE_ACE) {
        /* The Enhanced page's first row shows the global preset; printed on change. */
        char line[sizeof(player->preset_note_reported)];
        snprintf(line, sizeof(line), "value=%s|note=%s", model.preset,
                 model.preset_notice != NULL ? model.preset_notice : "");
        if (strcmp(line, player->preset_note_reported) != 0) {
            snprintf(player->preset_note_reported, sizeof(player->preset_note_reported), "%s",
                     line);
            printf("[PLAYER_UI_TEST] next_ui_settings_preset %s\n", line);
        }
    }
    if (model.page == PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE) {
        char line[sizeof(player->cover_cache_reported)];
        const char *shared = model.shared_cache_size[0] ? model.shared_cache_size : NK_UI_STR(SETTINGS_UNKNOWN);
        const char *tools = model.tools_size[0] ? model.tools_size : NK_UI_STR(SETTINGS_UNKNOWN);
        const char *covers = model.cover_art_cache_size[0] ? model.cover_art_cache_size : NK_UI_STR(SETTINGS_UNKNOWN);
        snprintf(line, sizeof(line), "size=%s|notice=%s|shared=%s|tools=%s", covers,
                 model.notice != NULL ? model.notice : "", shared, tools);
        if (strcmp(line, player->cover_cache_reported) != 0) {
            snprintf(player->cover_cache_reported, sizeof(player->cover_cache_reported), "%s",
                     line);
            printf("[PLAYER_UI_TEST] next_ui_cover_cache %s\n", line);
            printf("[PLAYER_UI_TEST] next_ui_build_cache shared=%s|tools=%s|covers=%s\n",
                   shared, tools, covers);
        }
    }
    if (model.page == PLAYER_UI_SETTINGS_PAGE_MAIN) {
        /* The main page's notice (a settings-file warning, #4763), printed when it changes. */
        static char reported[sizeof(warnings)];
        const char *line = model.notice != NULL ? model.notice : "";
        if (strcmp(reported, line) != 0) {
            snprintf(reported, sizeof(reported), "%s", line);
            printf("[PLAYER_UI_TEST] next_ui_settings_notice %s\n", line);
        }
    }
#endif
    model.tools_incomplete = app->prerequisites.items.status == PACKAGE_TOOLS_INCOMPLETE;
    for (size_t i = 0u; i < app->prerequisites.items.count &&
                        model.tool_count < PLAYER_UI_SETTINGS_TOOLS; ++i) {
        const PackagePrerequisite *item = &app->prerequisites.items.items[i];
        char *line = player->settings_tools[model.tool_count];
        if (!item->installed) continue;
        snprintf(line, sizeof(player->settings_tools[0]), NK_UI_STR(ADAPTER_TOOL_DESCRIPTION), item->name,
                 item->version,
                 strcmp(item->license, "NOASSERTION") == 0 ? NK_UI_STR(ADAPTER_TOOL_LICENSE_UNREVIEWED)
                                                            : item->license);
        model.tools[model.tool_count++] = line;
    }
    if (model.page == PLAYER_UI_SETTINGS_PAGE_UPDATES) {
        const PlayerUpdateState *update = &app->update;
        const NkUpdateRelease *newest = &update->check.newest;
        bool checked = update->phase >= PLAYER_UPDATE_CURRENT &&
                       (update->phase != PLAYER_UPDATE_FAILED ||
                        update->failed_step != PLAYER_UPDATE_CHECKING);
        model.update_step = (PlayerUiUpdateStep)update->phase;
        model.update_failed_step = (PlayerUiUpdateStep)update->failed_step;
        model.check_updates_at_start = app->settings.check_updates_at_start;
        model.current_version = NK_PLAYER_VERSION;
        if (checked) {
            model.update_version = newest->version;
            model.update_prerelease = newest->prerelease;
            model.update_published = newest->published;
            model.update_notes = newest->notes;
            model.update_page_url = newest->page_url;
            model.update_has_zip = newest->has_zip;
            /* A copy the Windows installer put in place updates through the next
               release's Setup.exe: the release page, never a ZIP unpacked beside it. */
            model.update_installed_by_setup = nk_update_installed_by_setup(app->install_root);
            if (nk_update_download_supported() && !model.update_installed_by_setup) {
                /* Download is offered only when the file can be checked: both keys in
                   this build and both signatures in the release (update_check.h). */
                model.update_unverifiable = !update->can_verify;
                model.update_unsigned = !nk_update_release_signed(newest);
                model.update_can_download = newest->has_zip && update->check.newer &&
                                            update->can_verify && nk_update_release_signed(newest);
            }
            model.update_charge_question = update->charge_question && model.update_can_download;
            model.update_zip_name = newest->zip_name;
            model.update_zip_bytes = newest->zip_size;
        }
        model.update_download_only = !nk_update_install_supported();
        model.update_install_wait = player_update_install_blocker(app);
        model.update_received_bytes = update->received_bytes;
        /* The folder the last step left something in: the new version, or the
           downloaded ZIP's folder. */
        player->update_folder[0] = '\0';
        if (update->phase == PLAYER_UPDATE_INSTALLED) {
            snprintf(player->update_folder, sizeof(player->update_folder), "%s",
                     update->install_dir);
        } else if (update->zip_path[0] != '\0') {
            size_t cut = strlen(update->zip_path);
            while (cut > 0u && update->zip_path[cut - 1u] != '/' &&
                   update->zip_path[cut - 1u] != '\\') {
                --cut;
            }
            snprintf(player->update_folder, sizeof(player->update_folder), "%.*s",
                     (int)(cut > 0u ? cut - 1u : 0u), update->zip_path);
        }
        /* The page shortens a long folder from the middle; the profile folder
           becomes "~" first, so a cut never keeps part of the user name. */
        player_ui_display_in_place(player->update_folder, sizeof(player->update_folder));
        model.update_folder = player->update_folder;
        /* Portable mode and --user-data-root keep the data where a new version started
           from its own folder doesn't look (#4583): before and after Install the page
           names that folder and the step to take, never that the data carries over.
           --user-data-root wins over the marker, as at start (main.c). The portable
           answer is the root this session started with, not whether portable.txt is
           still there: moving the marker while the player runs moves no data. */
        player->update_data_folder[0] = '\0';
        if ((update->phase == PLAYER_UPDATE_DOWNLOADED || update->phase == PLAYER_UPDATE_INSTALLED) &&
            (app->user_data_root[0] != '\0' || player_app_uses_portable_data(app)) &&
            nk_platform_resolve_app_data_dir(player->update_data_folder,
                                             sizeof(player->update_data_folder))) {
            player_ui_display_in_place(player->update_data_folder,
                                       sizeof(player->update_data_folder));
            model.update_data_folder = player->update_data_folder;
            model.update_data_portable = app->user_data_root[0] == '\0';
        }
        model.update_error_title = update->error.title;
        model.update_error_message = update->error.message;
        model.update_distrusted = player_update_release_refused(update);
    }
    if (model.page == PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT) {
        const PlayerReportState *report = &app->report;
        model.report_step = (PlayerUiReportStep)report->phase;
        model.report_game = report->game.title_name[0] ? report->game.title_name
                          : report->game.disc_id[0] ? report->game.disc_id : NULL;
        if (app->report_next_waiting) {
            model.report_next_game = app->report_next.title_name[0] ? app->report_next.title_name
                                                                    : app->report_next.disc_id;
        }
        model.report_command = report->command;
        model.report_message = report->message;
        snprintf(player->report_path, sizeof(player->report_path), "%s", report->path);
        player_ui_display_in_place(player->report_path, sizeof(player->report_path));
        model.report_path = player->report_path;
        for (int i = 0; i < report->file_count && (unsigned)i < PLAYER_UI_REPORT_LINES; ++i) {
            unsigned long long bytes = report->file_bytes[i];
            snprintf(player->report_lines[i], sizeof(player->report_lines[i]),
                     NK_UI_STR(ADAPTER_REPORT_FILE_SIZE),
                     report->file_names[i], bytes >= 1024u ? (bytes + 1023u) / 1024u : bytes,
                     bytes >= 1024u ? NK_UI_STR(ADAPTER_REPORT_KB) : NK_UI_STR(ADAPTER_REPORT_BYTES));
            model.report_lines[model.report_line_count++] = player->report_lines[i];
        }
        model.report_file_total = report->file_total > 0 ? (size_t)report->file_total : 0u;
        if (!player_ui_host_is_pc(model.host) || report->phase == PLAYER_REPORT_DISK_FULL) {
            /* No ZIP: the page shows the log's newest lines, which Copy details takes along. */
            const size_t count = player_dev_log_count(app);
            const size_t shown = count < PLAYER_UI_REPORT_LOG_LINES ? count : PLAYER_UI_REPORT_LOG_LINES;
            model.report_copied = report->copied;
            model.report_line_count = 0u;
            for (size_t i = 0u; i < shown; ++i) {
                if (player_report_log_line(app, count - shown + i, player->report_log[i],
                                           sizeof(player->report_log[i]))) {
                    model.report_lines[model.report_line_count++] = player->report_log[i];
                }
            }
            model.report_file_total = model.report_line_count;
        }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        {
            static size_t reported_more = (size_t)-1;
            size_t more = player_ui_report_more_count(&model);
            if (more != reported_more) {
                reported_more = more;
                printf("[PLAYER_UI_TEST] next_ui_report_more lines=%zu total=%zu more=%zu\n",
                       model.report_line_count, model.report_file_total, more);
                fflush(stdout);
            }
            /* The game the page names, on every new step of its report. */
            static int reported_step = -1;
            if ((int)model.report_step != reported_step) {
                reported_step = (int)model.report_step;
                printf("[PLAYER_UI_TEST] next_ui_report_game step=%d game=%s\n", reported_step,
                       model.report_game ? model.report_game : "none");
                fflush(stdout);
            }
        }
#endif
    }
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    {
        /* The tab is the page's session state: the screen hands a chosen one back here, apart
           from the frame's action. */
        int chosen_tab = -1;
        PlayerUiAction action;
        model.enhanced_tab_chosen = &chosen_tab;
        model.section = player->settings_section;
        if (player->settings_search.text) {
            model.search = &player->settings_search;
            model.search_paste = player->settings_paste;
        }
        action = player_ui_screen_settings(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_FIND_OPEN) {
            player_ui_settings_search(player, true);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_FIND_KEY) {
            if (action.title_index == PLAYER_UI_FIND_CANCEL) player_ui_settings_search(player, false);
            else player_ui_settings_edited(player, action.title_index == PLAYER_UI_FIND_PASTE
                ? player_ui_paste_clipboard(&player->settings_search) : UI_KEYBOARD_PASTE_WHOLE, false);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS_SECTION) {
            player_ui_choose_section(player, (PlayerUiSection)action.choice_index);
            if (action.title_index) {
                player->settings_search.text = NULL;
                player->section_focus = (NkUiId)action.title_index;
            }
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS && model.page == PLAYER_UI_SETTINGS_PAGE_MAIN) {
            player->settings_return = nk_ui_focused(player->ui);
        }
        if (chosen_tab >= 0 && chosen_tab < PLAYER_UI_ENHANCED_GROUP_COUNT)
            player->enhanced_tab = chosen_tab;
        return action;
    }
}

/* A share of the full axis range, as a whole percent. */
static int player_ui_axis_percent(int value) {
    return (value * 100) / 32767;
}

/* Whose names a controller's pills carry, from the glyph set it is shown in. */
static InputPadNames player_ui_pad_names(NkUiPromptStyle style) {
    switch (style) {
    case NK_UI_PROMPT_LETTERS_A_SOUTH: return INPUT_PAD_NAMES_A_SOUTH;
    case NK_UI_PROMPT_LETTERS_A_EAST: return INPUT_PAD_NAMES_A_EAST;
    case NK_UI_PROMPT_SHAPES: return INPUT_PAD_NAMES_SHAPES;
    default: return INPUT_PAD_NAMES_NEUTRAL;
    }
}

/* A binding's glyph as the prompt glyph that draws it (#1299): face buttons, the
   shoulders, Start and the D-pad as the prompt bar draws them, the arrow keys as the
   arrow cluster, and every other key or pad input as a keycap or pill with its legend. */
static PlayerUiBindingGlyph player_ui_binding_glyph(const InputBindingGlyph *glyph) {
    PlayerUiBindingGlyph out;
    memset(&out, 0, sizeof(out));
    out.shown = true;
    switch (glyph->kind) {
    case INPUT_GLYPH_FACE_SOUTH: out.action = NK_UI_PROMPT_ACT_CONFIRM; break;
    case INPUT_GLYPH_FACE_EAST: out.action = NK_UI_PROMPT_ACT_BACK; break;
    case INPUT_GLYPH_FACE_WEST: out.action = NK_UI_PROMPT_ACT_OPTIONS; break;
    case INPUT_GLYPH_FACE_NORTH: out.action = NK_UI_PROMPT_ACT_DETAILS; break;
    case INPUT_GLYPH_SHOULDER_LEFT: out.action = NK_UI_PROMPT_ACT_TAB_PREV; break;
    case INPUT_GLYPH_SHOULDER_RIGHT: out.action = NK_UI_PROMPT_ACT_TAB_NEXT; break;
    case INPUT_GLYPH_PAD_START: out.action = NK_UI_PROMPT_ACT_MENU; break;
    case INPUT_GLYPH_DPAD:
    case INPUT_GLYPH_ARROW_KEY: out.action = NK_UI_PROMPT_ACT_MOVE; break;
    case INPUT_GLYPH_PAD_LEGEND:
        out.action = NK_UI_PROMPT_ACT_TAB_PREV;   /* the shoulder's pill */
        out.label = glyph->legend;
        break;
    case INPUT_GLYPH_KEY:
        out.action = NK_UI_PROMPT_ACT_CONFIRM;    /* a keycap */
        out.label = glyph->legend;
        break;
    case INPUT_GLYPH_NONE:
    default: out.shown = false; break;
    }
    return out;
}

/* The setup page's words for the step it is on (#2576). */
static void player_ui_pad_setup_model(PlayerUiNk *player, const InputSettingsState *input,
                                      PlayerUiControllerModel *model) {
    static const struct { const char *title; const char *lead; } steps[INPUT_PAD_STEP_COUNT] = {
#define STEP(step, lead) \
        [INPUT_PAD_STEP_##step] = {NK_UI_STR(CONTROLLER_SETUP_##step), NK_UI_STR(CONTROLLER_SETUP_##lead)}
        STEP(SOUTH, FACE_LEAD), STEP(EAST, FACE_LEAD),
        STEP(WEST, PRESS_LEAD), STEP(NORTH, PRESS_LEAD),
        STEP(DPAD_UP, PRESS_LEAD), STEP(DPAD_DOWN, PRESS_LEAD),
        STEP(DPAD_LEFT, PRESS_LEAD), STEP(DPAD_RIGHT, PRESS_LEAD),
        STEP(LEFT_SHOULDER, PRESS_LEAD), STEP(RIGHT_SHOULDER, PRESS_LEAD),
        STEP(LEFT_TRIGGER, PRESS_LEAD), STEP(RIGHT_TRIGGER, PRESS_LEAD),
        STEP(BACK, SMALL_LEFT_LEAD), STEP(START, SMALL_RIGHT_LEAD),
        STEP(LEFT_X, PUSH_LEAD), STEP(LEFT_Y, PUSH_LEAD),
        STEP(RIGHT_X, PUSH_LEAD), STEP(RIGHT_Y, PUSH_LEAD),
        STEP(LEFT_STICK, PRESS_LEAD), STEP(RIGHT_STICK, PRESS_LEAD),
        STEP(GUIDE, HOME_LEAD)
#undef STEP
    };
    const InputPadSetup *setup = &input->pad_setup;
    const int step = setup->step < INPUT_PAD_STEP_COUNT ? setup->step : INPUT_PAD_STEP_COUNT - 1;
    model->page = PLAYER_UI_CONTROLLER_PAGE_SETUP;
    model->setup_title = steps[step].title;
    model->setup_lead = steps[step].lead;
    if (setup->stage == INPUT_PAD_SETUP_REST) {
        model->setup_title = NK_UI_STR(CONTROLLER_SETUP_REST_TITLE);
        model->setup_lead = NK_UI_STR(CONTROLLER_SETUP_REST_LEAD);
    }
    snprintf(player->pad_status, sizeof(player->pad_status), NK_UI_STR(CONTROLLER_SETUP_STEP_FORMAT),
             step + 1, INPUT_PAD_STEP_COUNT);
    model->setup_step = player->pad_status;
    model->setup_fraction = (float)setup->step / (float)INPUT_PAD_STEP_COUNT;
    model->setup_can_skip = input_settings_pad_setup_can_skip(input);
    /* The controller can skip and cancel itself once the menus' two buttons are known. */
    model->setup_how_to_stop = setup->step > INPUT_PAD_STEP_EAST ? NK_UI_STR(CONTROLLER_SETUP_HOLD)
        : setup->known ? NK_UI_STR(CONTROLLER_SETUP_HOW_TO_STOP_AGAIN)
                       : NK_UI_STR(CONTROLLER_SETUP_HOW_TO_STOP);
    if (setup->stage == INPUT_PAD_SETUP_LET_GO) {
        model->setup_note = setup->held_step == INPUT_PAD_STEP_SOUTH ? NK_UI_STR(CONTROLLER_SETUP_KEEP_HOLDING_SKIP)
            : setup->held_step == INPUT_PAD_STEP_EAST ? NK_UI_STR(CONTROLLER_SETUP_KEEP_HOLDING_CANCEL)
                                                      : NK_UI_STR(CONTROLLER_SETUP_LET_GO);
    } else if (setup->note != INPUT_PAD_SETUP_NOTE_NONE) {
        model->setup_note = setup->note == INPUT_PAD_SETUP_NOTE_TAKEN ? NK_UI_STR(CONTROLLER_SETUP_TAKEN)
                                                                     : NK_UI_STR(CONTROLLER_SETUP_NO_STICK);
        model->setup_note_error = true;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    {
        static const char *reported;
        if (reported != model->setup_how_to_stop) {
            reported = model->setup_how_to_stop;
            printf("[PLAYER_UI_TEST] next_ui_pad_setup_stop %s\n", reported);
        }
    }
#endif
}

/* The controller settings model, from the player's input_settings state. */
static PlayerUiAction player_ui_render_controller(PlayerUiNk *player, PlayerApp *app,
                                                  NkUiScale scale) {
    const InputSettingsState *input = &app->input_settings;
    const int16_t *axes = app->host_axes_live;
    /* The stick chosen as the PSP's, left or right. */
    const int16_t stick_x = input_settings_stick_value(input, NK_PSP_AXIS_ANALOG_X, axes);
    const int16_t stick_y = input_settings_stick_value(input, NK_PSP_AXIS_ANALOG_Y, axes);
    PlayerUiControllerModel model;
    memset(&model, 0, sizeof(model));
    model.keyboard = input->device == INPUT_DEVICE_KEYBOARD;
    model.capturing = input->capturing ? input->capture_control : -1;
    /* The control that waits keeps the focus, whatever is held or pressed meanwhile. */
    if (model.capturing >= 0 &&
        nk_ui_focused(player->ui) != PLAYER_UI_ID_CONTROLLER_BUTTON((size_t)model.capturing)) {
        nk_ui_focus(player->ui, PLAYER_UI_ID_CONTROLLER_BUTTON((size_t)model.capturing));
    }
    /* Keys as keycaps; the controller in the set of the pad the user would pick up,
       even while the keyboard drives the page. */
    model.glyph_style = model.keyboard ? NK_UI_PROMPT_KEYCAPS
                                       : nk_ui_input_pad_prompt_style(&player->input.input);
    /* The binding words, and the note a binding leaves, in that pad's words (#4987). */
    input_settings_set_pad_names(&app->input_settings,
                                 player_ui_pad_names(nk_ui_input_pad_prompt_style(&player->input.input)));
    for (size_t i = 0u; i < PLAYER_UI_CONTROLLER_CONTROLS; ++i) {
        model.names[i] = input_settings_control_name((int)i);
        player->pad_bindings[i][0] = '\0';
        memset(&player->pad_glyphs[i], 0, sizeof(player->pad_glyphs[i]));
        if (!input_settings_control_bindable(input, (int)i)) {
            /* The stick's own entry, and on the controller its keys: no row. */
        } else if (model.keyboard) {
            /* A key taken from another control swaps with this one's, so keys never
               conflict. */
            input_settings_format_key_binding(input, (int)i, player->pad_bindings[i],
                                              sizeof(player->pad_bindings[i]));
            input_settings_key_glyph(input, (int)i, &player->pad_glyphs[i]);
        } else {
            input_settings_format_binding(input, (int)i, player->pad_bindings[i],
                                          sizeof(player->pad_bindings[i]));
            model.conflicted[i] = input_settings_is_control_conflicted(input, (int)i);
            input_settings_pad_glyph(input, (int)i, player_ui_pad_names(model.glyph_style),
                                     &player->pad_glyphs[i]);
        }
        model.bindings[i] = player->pad_bindings[i];
        model.glyphs[i] = player_ui_binding_glyph(&player->pad_glyphs[i]);
    }
    model.scope_title = input_settings_is_title_scope(input);
    const PlayerOnlinePackageFacts *facts = player_app_package_facts(app, app->selected_game_index);
    model.second_unavailable = model.scope_title && facts && (facts->missing & NK_RUNTIME_SECOND_STICK);
    model.offer_scope = player_app_selected_disc_id(app) != NULL;
    model.has_own = input_settings_has_title_mapping(input, player_app_selected_disc_id(app));
    model.offer_touch_pad = nk_platform_host_kind() == NK_HOST_ANDROID;
    model.touch_pad_on = !input->profile.touch_pad_off;
    if (input->touch_open) {
        model.editor = &player->touch_editor;
        model.touch = app->input_settings.profile.touch;
        model.per_mm = player->touch_per_mm / scale.density;
    }
    model.confirm_east = app->settings.confirm_east;
    model.setup_offer = input->pad_setup_offer == INPUT_PAD_SETUP_OFFER_NEW
        ? NK_UI_STR(CONTROLLER_SETUP_THIS)
        : input->pad_setup_offer == INPUT_PAD_SETUP_OFFER_AGAIN ? NK_UI_STR(CONTROLLER_SETUP_THIS_AGAIN)
                                                               : NULL;
    if (model.scope_title) {
        snprintf(player->pad_scope, sizeof(player->pad_scope), NK_UI_STR(ADAPTER_CONTROL_SCOPE_GAME),
                 input_settings_scope_label(input));
    } else {
        snprintf(player->pad_scope, sizeof(player->pad_scope), NK_UI_STR(ADAPTER_CONTROL_SCOPE_GLOBAL));
    }
    model.scope = player->pad_scope;
    model.noted = input->note[0] != '\0' ? input->note_control : -1;
    model.stick_right = input_settings_stick_is_right(input);
    /* A write that failed comes first: the mapping on screen is not the one on disk. */
    if (input->leave_unsaved) {
        /* The page stayed for this: alone, since the reason, shown until now, would leave the
           line no room for it. */
        model.status = NK_UI_STR(ADAPTER_CONTROL_LEAVE_WITHOUT_SAVING);
        model.status_error = true;
    } else if (input->has_save_diagnostic) {
        snprintf(player->pad_status, sizeof(player->pad_status), NK_UI_STR(ADAPTER_CONTROL_NOT_SAVED),
                 input->save_diagnostic);
        model.status = player->pad_status;
        model.status_error = true;
    } else if (input->note[0] != '\0') {
        model.status = input->note;
        model.status_error = input->note_error;
    } else if (!model.keyboard && input_settings_has_conflicts(input)) {
        model.status = input_settings_get_conflict_summary(input);
        model.status_error = true;
    } else if (input->has_load_diagnostic) {
        snprintf(player->pad_status, sizeof(player->pad_status), "%s", input->load_diagnostic);
        model.status = player->pad_status;
    } else if (model.capturing >= 0) {
        snprintf(player->pad_status, sizeof(player->pad_status),
                 model.keyboard ? NK_UI_STR(ADAPTER_CONTROL_WAIT_KEY)
                                : NK_UI_STR(ADAPTER_CONTROL_WAIT_BUTTON),
                 input_settings_control_name(model.capturing),
                 (input_settings_get_capture_remaining_ms(input) + 999) / 1000);
        model.status = player->pad_status;
    } else if (input->pad_setup_offer == INPUT_PAD_SETUP_OFFER_NEW) {
        model.status = NK_UI_STR(ADAPTER_CONTROL_UNKNOWN_CONTROLLER);
    } else if (model.keyboard) {
        model.status = NK_UI_STR(ADAPTER_CONTROL_CHOOSE_KEY);
    } else if (app->settings.controller_connected) {
        snprintf(player->pad_status, sizeof(player->pad_status),
                 NK_UI_STR(ADAPTER_CONTROL_CHOOSE_BUTTON),
                 app->settings.controller_name[0] != '\0' ? app->settings.controller_name
                                                          : NK_UI_STR(ADAPTER_CONTROLLER_FALLBACK));
        model.status = player->pad_status;
    } else {
        model.status = NK_UI_STR(ADAPTER_CONTROL_NO_CONTROLLER);
    }
    snprintf(player->pad_deadzone, sizeof(player->pad_deadzone), NK_UI_STR(ADAPTER_CONTROL_DEAD_ZONE),
             player_ui_axis_percent(input->profile.axes[NK_PSP_AXIS_ANALOG_X].deadzone_inner));
    snprintf(player->pad_trigger, sizeof(player->pad_trigger), NK_UI_STR(ADAPTER_CONTROL_TRIGGERS),
             player_ui_axis_percent(input->profile.trigger_threshold));
    model.deadzone = player->pad_deadzone;
    model.trigger = player->pad_trigger;
    /* Mouse aiming (#1791), from the mapping being edited. */
    model.aim_on = input->profile.aim.mouse;
    model.aim_invert_x = input->profile.aim.invert_x;
    model.aim_invert_y = input->profile.aim.invert_y;
    snprintf(player->pad_aim, sizeof(player->pad_aim), NK_UI_STR(ADAPTER_CONTROL_MOUSE_AIM),
             model.aim_on ? NK_UI_STR(ADAPTER_CONTROL_ON) : NK_UI_STR(ADAPTER_CONTROL_OFF));
    snprintf(player->pad_aim_speed, sizeof(player->pad_aim_speed), NK_UI_STR(ADAPTER_CONTROL_AIM_SPEED),
             (int)input->profile.aim.sensitivity);
    snprintf(player->pad_aim_smoothing, sizeof(player->pad_aim_smoothing),
             NK_UI_STR(ADAPTER_CONTROL_AIM_SMOOTHING),
             (int)input->profile.aim.smoothing);
    model.aim = player->pad_aim;
    model.aim_speed = player->pad_aim_speed;
    model.aim_smoothing = player->pad_aim_smoothing;
    model.aim_buttons = input->profile.aim.second_stick;
    model.aim_no_buttons = !input_settings_second_stick_on(input);
    /* The second stick's buttons (#1791). */
    model.second_stick_left = model.stick_right;
    model.second_stick_for_mouse = input_settings_aim_is_open(input);
    snprintf(player->pad_second, sizeof(player->pad_second), NK_UI_STR(ADAPTER_CONTROL_SECOND_STICK),
             input_settings_second_stick_on(input) ? NK_UI_STR(ADAPTER_CONTROL_ON)
                                                   : NK_UI_STR(ADAPTER_CONTROL_OFF));
    model.second_stick = player->pad_second;
    for (size_t d = 0u; d < PLAYER_UI_CONTROLLER_STICK_KEYS; ++d) {
        static const char *const directions[PLAYER_UI_CONTROLLER_STICK_KEYS] = {
            NK_UI_STR(CONTROLLER_UP), NK_UI_STR(CONTROLLER_DOWN), NK_UI_STR(CONTROLLER_LEFT),
            NK_UI_STR(CONTROLLER_RIGHT)
        };
        const char *button = input_settings_second_stick_button(input, (NkPspStickDir)d);
        snprintf(player->pad_second_buttons[d], sizeof(player->pad_second_buttons[d]),
                 NK_UI_STR(ADAPTER_CONTROL_SECOND_STICK_BUTTON), directions[d],
                 button != NULL ? button : NK_UI_STR(ADAPTER_CONTROL_NO_PSP_BUTTON));
        model.second_buttons[d] = player->pad_second_buttons[d];
    }
    snprintf(player->pad_second_points[0], sizeof(player->pad_second_points[0]),
             NK_UI_STR(ADAPTER_CONTROL_DEAD_ZONE),
             player_ui_axis_percent(input->profile.second_stick.deadzone));
    snprintf(player->pad_second_points[1], sizeof(player->pad_second_points[1]),
             NK_UI_STR(ADAPTER_CONTROL_SECOND_STICK_PRESS),
             player_ui_axis_percent(input->profile.second_stick.threshold));
    model.second_deadzone = player->pad_second_points[0];
    model.second_press = player->pad_second_points[1];
    if (input_settings_pad_setup_active(input)) {
        player_ui_pad_setup_model(player, input, &model);
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        return player_ui_screen_controller(player->ui, &model);
    }
    if (!input_settings_is_calibrating(input) &&
        (input_settings_aim_is_open(input) || input_settings_second_stick_is_open(input))) {
        model.page = input_settings_second_stick_is_open(input)
                         ? PLAYER_UI_CONTROLLER_PAGE_SECOND_STICK : PLAYER_UI_CONTROLLER_PAGE_AIM;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        return player_ui_screen_controller(player->ui, &model);
    }
    switch (input_settings_is_calibrating(input) ? input_settings_get_calibration_stage(input)
                                                 : CALIBRATION_STAGE_INACTIVE) {
        case CALIBRATION_STAGE_REST: {
            int ms = input->calib.elapsed_ms > 1000 ? 1000 : input->calib.elapsed_ms;
            model.page = PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_REST;
            model.calibration_fraction = ms > 0 ? (float)ms / 1000.0f : 0.0f;
            snprintf(player->pad_live[0], sizeof(player->pad_live[0]),
                     NK_UI_STR(ADAPTER_CONTROL_STICK_REST), input->calib.sampled_rest_x,
                     input->calib.sampled_rest_y);
            snprintf(player->pad_live[1], sizeof(player->pad_live[1]),
                     NK_UI_STR(ADAPTER_CONTROL_TRIGGERS_REST), input->calib.sampled_rest_lt,
                     input->calib.sampled_rest_rt);
            model.live_count = 2u;
            break;
        }
        case CALIBRATION_STAGE_EXTREMES:
            model.page = PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_EXTREMES;
            snprintf(player->pad_live[0], sizeof(player->pad_live[0]),
                     NK_UI_STR(ADAPTER_CONTROL_STICK_X_SAMPLE), input->calib.sampled_min_x,
                     input->calib.sampled_max_x, stick_x);
            snprintf(player->pad_live[1], sizeof(player->pad_live[1]),
                     NK_UI_STR(ADAPTER_CONTROL_STICK_Y_SAMPLE), input->calib.sampled_min_y,
                     input->calib.sampled_max_y, stick_y);
            snprintf(player->pad_live[2], sizeof(player->pad_live[2]),
                     NK_UI_STR(ADAPTER_CONTROL_LEFT_TRIGGER_SAMPLE), input->calib.sampled_rest_lt,
                     input->calib.sampled_max_lt);
            snprintf(player->pad_live[3], sizeof(player->pad_live[3]),
                     NK_UI_STR(ADAPTER_CONTROL_RIGHT_TRIGGER_SAMPLE), input->calib.sampled_rest_rt,
                     input->calib.sampled_max_rt);
            model.live_count = 4u;
            break;
        case CALIBRATION_STAGE_RESULT:
            model.page = PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_RESULT;
            snprintf(player->pad_live[0], sizeof(player->pad_live[0]),
                     NK_UI_STR(ADAPTER_CONTROL_STICK_X_RESULT), input->calib.result_rest_x,
                     input->calib.result_min_x, input->calib.result_max_x);
            snprintf(player->pad_live[1], sizeof(player->pad_live[1]),
                     NK_UI_STR(ADAPTER_CONTROL_STICK_Y_RESULT), input->calib.result_rest_y,
                     input->calib.result_min_y, input->calib.result_max_y);
            snprintf(player->pad_live[2], sizeof(player->pad_live[2]),
                     NK_UI_STR(ADAPTER_CONTROL_TRIGGERS_RESULT), input->calib.result_trigger_rest,
                     input->calib.result_trigger_extreme);
            model.live_count = 3u;
            break;
        default: {
            uint8_t psp_x = 128u;
            uint8_t psp_y = 128u;
            size_t used;
            int pressed = 0;
            nk_input_profile_eval_analog(&input->profile, axes, &psp_x, &psp_y);
            snprintf(player->pad_live[0], sizeof(player->pad_live[0]), NK_UI_STR(ADAPTER_CONTROL_STICK_LIVE),
                     stick_x, stick_y);
            snprintf(player->pad_live[1], sizeof(player->pad_live[1]),
                     NK_UI_STR(ADAPTER_CONTROL_PSP_STICK_LIVE),
                     (unsigned)psp_x, (unsigned)psp_y,
                     psp_x != 128u || psp_y != 128u ? NK_UI_STR(ADAPTER_CONTROL_STICK_MOVING)
                                                   : NK_UI_STR(ADAPTER_CONTROL_STICK_IN_DEAD_ZONE));
            snprintf(player->pad_live[2], sizeof(player->pad_live[2]),
                     NK_UI_STR(ADAPTER_CONTROL_TRIGGERS_LIVE),
                     axes[NK_HOST_AXIS_LEFT_TRIGGER], axes[NK_HOST_AXIS_RIGHT_TRIGGER]);
            used = (size_t)snprintf(player->pad_live[3], sizeof(player->pad_live[3]),
                                    NK_UI_STR(ADAPTER_CONTROL_BUTTONS_DOWN));
            for (int b = 0; b < NK_HOST_BUTTON_COUNT && pressed < 4 &&
                            used < sizeof(player->pad_live[3]); ++b) {
                if (!app->host_buttons_live[b]) continue;
                used += (size_t)snprintf(player->pad_live[3] + used,
                                         sizeof(player->pad_live[3]) - used, "%s%s",
                                         pressed > 0 ? ", " : "",
                                         input_settings_pad_button_name(input, b));
                ++pressed;
            }
            if (pressed == 0) {
                snprintf(player->pad_live[3] + used, sizeof(player->pad_live[3]) - used,
                         NK_UI_STR(ADAPTER_CONTROL_NO_BUTTONS_DOWN));
            }
            model.live_count = 4u;
            break;
        }
    }
    for (size_t i = 0u; i < model.live_count; ++i) model.live[i] = player->pad_live[i];
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    return player_ui_screen_controller(player->ui, &model);
}

/* The developer log panel's model: the log lines player_state.c keeps. */
static PlayerUiAction player_ui_render_developer_log(PlayerUiNk *player, PlayerApp *app,
                                                     NkUiScale scale) {
    PlayerUiDeveloperLogModel model;
    size_t count = player_dev_log_count(app);
    memset(&model, 0, sizeof(model));
    if (count > PLAYER_UI_DEVELOPER_LOG_LINES) count = PLAYER_UI_DEVELOPER_LOG_LINES;
    for (size_t i = 0u; i < count; ++i) model.lines[i] = player_dev_log_line(app, i);
    model.line_count = count;
    model.notice = app->dev_log.notice;
    model.inspecting = app->dev_log.inspect_layout;
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    return player_ui_screen_developer_log(player->ui, &model);
}

/* The build queue screen's games: the one building, then the ones that wait,
   in queue order, as indices into app->rebuild_queue.entries, with each one's
   library index in `games`. A game no longer in the library is left out (the
   queue skips it): player_app_build_queue_entry_game, the rule Remove build
   tools also asks before it names Pause. Each entry's game is looked up once. */
static size_t player_ui_queue_list(const PlayerApp *app, int *list, int *games, size_t cap) {
    static int entry_game[MAX_LIBRARY_GAMES];
    const PlayerRebuildQueue *queue = &app->rebuild_queue;
    int entries = queue->count < MAX_LIBRARY_GAMES ? queue->count : MAX_LIBRARY_GAMES;
    size_t count = 0u;
    if (!queue->active) return 0u;
    for (int i = 0; i < entries; ++i) entry_game[i] = player_app_build_queue_entry_game(app, i);
    for (int pass = 0; pass < 2; ++pass) {
        PlayerRebuildState want = pass == 0 ? PLAYER_REBUILD_ACTIVE : PLAYER_REBUILD_PENDING;
        for (int i = 0; i < entries && count < cap; ++i) {
            if (queue->entries[i].state != want || entry_game[i] < 0) continue;
            games[count] = entry_game[i];
            list[count++] = i;
        }
    }
    return count;
}

static void player_ui_follow_entry(PlayerUiNk *player, const PlayerRebuildEntry *entry) {
    snprintf(player->queue_follow_disc, sizeof(player->queue_follow_disc), "%s", entry->disc_id);
    snprintf(player->queue_follow_variant, sizeof(player->queue_follow_variant), "%s", entry->variant);
}

/* A press that waits for a row's button goes with the game that stood there, or is dropped with it. */
static void player_ui_queue_presses(PlayerUiNk *player, const PlayerRebuildQueue *queue,
                                    const int *list, size_t shown) {
    static const NkUiId bases[] = {PLAYER_UI_ID_QUEUE_UP_BASE, PLAYER_UI_ID_QUEUE_DOWN_BASE,
                                   PLAYER_UI_ID_QUEUE_REMOVE_BASE};
    NkUiId from[3u * PLAYER_UI_QUEUE_ROW_CAP], to[3u * PLAYER_UI_QUEUE_ROW_CAP];
    size_t count = 0u;
    for (size_t old = 0u; old < PLAYER_UI_QUEUE_ROW_CAP; ++old) {
        size_t now = 0u;
        while (now < shown) {
            const PlayerRebuildEntry *entry = &queue->entries[list[player->queue_first + now]];
            if (strcmp(entry->disc_id, player->queue_shown[old].disc) == 0 &&
                strcmp(entry->variant, player->queue_shown[old].variant) == 0) break;
            ++now;
        }
        for (size_t b = 0u; b < 3u; ++b, ++count) {
            from[count] = bases[b] + (NkUiId)old;
            to[count] = now < shown ? bases[b] + (NkUiId)now : 0u;
        }
    }
    nk_ui_move_presses(player->ui, from, to, count);
    memset(player->queue_shown, 0, sizeof(player->queue_shown));
    for (size_t r = 0u; r < shown; ++r) {
        const PlayerRebuildEntry *entry = &queue->entries[list[player->queue_first + r]];
        snprintf(player->queue_shown[r].disc, sizeof(player->queue_shown[r].disc), "%s", entry->disc_id);
        snprintf(player->queue_shown[r].variant, sizeof(player->queue_shown[r].variant), "%s", entry->variant);
    }
}

/* The build queue (PLAYER_UI_ROUTE_QUEUE): a page of rows, and after Up,
   Down or Remove the focus stays with the game it moved (or, after a
   removal, the next game's Remove, or Back when one game or none is left to
   wait). A paging button that turns off hands the focus to the other one.
   The changes themselves go to main.c. */
static PlayerUiAction player_ui_render_queue(PlayerUiNk *player, const PlayerApp *app,
                                             NkUiScale scale) {
    static int list[MAX_LIBRARY_GAMES];
    static int list_games[MAX_LIBRARY_GAMES];
    const PlayerRebuildQueue *queue = &app->rebuild_queue;
    PlayerUiQueueModel model;
    PlayerUiAction result;
    size_t total = player_ui_queue_list(app, list, list_games, MAX_LIBRARY_GAMES);
    size_t follow = total;
    size_t shown;
    if (player->queue_follow_disc[0] != '\0') {
        for (size_t i = 0; i < total; ++i) {
            const PlayerRebuildEntry *entry = &queue->entries[list[i]];
            if (strcmp(entry->disc_id, player->queue_follow_disc) == 0 &&
                strcmp(entry->variant, player->queue_follow_variant) == 0) {
                follow = i;
                break;
            }
        }
        if (follow < total) player->queue_first = follow - follow % PLAYER_UI_QUEUE_ROW_CAP;
    }
    if (player->queue_first >= total) {
        player->queue_first = total > 0u
            ? (total - 1u) - (total - 1u) % PLAYER_UI_QUEUE_ROW_CAP : 0u;
    }
    shown = total - player->queue_first;
    if (shown > PLAYER_UI_QUEUE_ROW_CAP) shown = PLAYER_UI_QUEUE_ROW_CAP;
    for (size_t r = 0u; r < shown; ++r) {
        size_t at = player->queue_first + r;
        const PlayerRebuildEntry *entry = &queue->entries[list[at]];
        int game = list_games[at];
        PlayerUiQueueRow *row = &player->queue_rows[r];
        bool first_waiting = at == 0u ||
            (at == 1u && queue->entries[list[0]].state == PLAYER_REBUILD_ACTIVE);
        memset(row, 0, sizeof(*row));
        row->title = app->games[game].title_name[0] ? app->games[game].title_name
                                                    : app->games[game].disc_id;
        if (entry->pinned) {
            const char *mode = !entry->variant[0] ? NK_UI_STR(ADAPTER_MODE_AUTHENTIC)
                : strchr(entry->variant, '+') ? NK_UI_STR(ADAPTER_QUEUE_BOTH)
                : strcmp(entry->variant, app->title_enhancements[game].cull_package_id) == 0
                    ? NK_UI_STR(ADAPTER_QUEUE_CULL) : NK_UI_STR(ADAPTER_QUEUE_TIMING);
            snprintf(player->queue_names[r], sizeof(player->queue_names[r]), "%s - %.320s",
                     mode, row->title);
            row->title = player->queue_names[r];
        }
        /* Within the screen each row identifies a package, not just a game. */
        row->title_index = at;
        /* While its disc is checked nothing is built yet: it can still be removed, not moved. */
        const bool checking_disc = entry->state == PLAYER_REBUILD_ACTIVE &&
                                   player_app_build_checks_disc(app, &app->games[game]);
        row->building = entry->state == PLAYER_REBUILD_ACTIVE && !checking_disc;
        if (checking_disc) {
            snprintf(player->queue_status[r], sizeof(player->queue_status[r]), "%s",
                     NK_UI_STR(DISC_CHECKING_BADGE));
        } else if (row->building) {
            float fraction = app->build_session.is_building &&
                strcmp(app->build_session.disc_id, entry->disc_id) == 0
                ? package_builder_compile_fraction(&app->build_session) : -1.0f;
            if (fraction >= 0.0f) {
                snprintf(player->queue_status[r], sizeof(player->queue_status[r]),
                         NK_UI_STR(ADAPTER_QUEUE_BUILD_PROGRESS), (int)(fraction * 100.0f + 0.5f));
            } else {
                snprintf(player->queue_status[r], sizeof(player->queue_status[r]), "%s",
                         NK_UI_STR(ADAPTER_QUEUE_BUILDING));
            }
        } else {
            snprintf(player->queue_status[r], sizeof(player->queue_status[r]), "%s",
                     first_waiting ? (queue->paused || queue->held ? NK_UI_STR(ADAPTER_QUEUE_PAUSED)
                                                                   : NK_UI_STR(ADAPTER_QUEUE_NEXT))
                                       : NK_UI_STR(ADAPTER_QUEUE_WAITING));
        }
        row->status = player->queue_status[r];
        row->can_move_up = !row->building && !checking_disc && at > 0u &&
            queue->entries[list[at - 1u]].state == PLAYER_REBUILD_PENDING;
        row->can_move_down = !row->building && !checking_disc && at + 1u < total;
    }
    player_ui_queue_presses(player, queue, list, shown);
    if (follow < total && follow >= player->queue_first &&
        follow < player->queue_first + shown) {
        const PlayerUiQueueRow *row = &player->queue_rows[follow - player->queue_first];
        NkUiId slot = (NkUiId)(follow - player->queue_first);
        NkUiId base = player->queue_follow_base;
        if (base == PLAYER_UI_ID_QUEUE_UP_BASE && !row->can_move_up) {
            base = row->can_move_down ? PLAYER_UI_ID_QUEUE_DOWN_BASE
                                      : PLAYER_UI_ID_QUEUE_REMOVE_BASE;
        } else if (base == PLAYER_UI_ID_QUEUE_DOWN_BASE && !row->can_move_down) {
            base = row->can_move_up ? PLAYER_UI_ID_QUEUE_UP_BASE
                                    : PLAYER_UI_ID_QUEUE_REMOVE_BASE;
        }
        nk_ui_focus(player->ui, row->building ? PLAYER_UI_ID_QUEUE_BACK : base + slot);
    } else if (player->queue_follow_disc[0] != '\0') {
        nk_ui_focus(player->ui, PLAYER_UI_ID_QUEUE_BACK);
    } else if (player->queue_follow_button != 0u) {
        nk_ui_focus(player->ui, player->queue_follow_button);
    }
    player->queue_follow_disc[0] = '\0';
    player->queue_follow_button = 0u;
    memset(&model, 0, sizeof(model));
    model.host = nk_platform_host_kind();
    model.rows = player->queue_rows;
    model.row_count = shown;
    model.first_row = player->queue_first;
    model.total = total;
    model.paused = queue->active && queue->paused;
    /* The queue can be reordered or emptied while it waits. Only promise a
       retry for the same game if it still comes first. */
    model.tools_cancelled = model.paused && total > 0u &&
        app->prerequisites.phase == PLAYER_PREREQ_CANCELLED &&
        player_app_prereq_resume_game(app) == list_games[0];
    model.tools_packed = app->tools_packed;
    model.held = player_app_build_queue_held(app);
    model.building = total > 0u && queue->entries[list[0]].state == PLAYER_REBUILD_ACTIVE;
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    result = player_ui_screen_queue(player->ui, &model);
    if (result.kind == PLAYER_UI_ACTION_QUEUE) {
        PlayerUiQueueOp op = (PlayerUiQueueOp)result.primary;
        size_t at = result.title_index;
        if (at < total && (op == PLAYER_UI_QUEUE_EARLIER || op == PLAYER_UI_QUEUE_LATER ||
                           op == PLAYER_UI_QUEUE_REMOVE)) {
            result.choice_index = list[at];
            result.title_index = (size_t)list_games[at];
        }
        if (op == PLAYER_UI_QUEUE_PAGE_BACK || op == PLAYER_UI_QUEUE_PAGE_NEXT) {
            if (op == PLAYER_UI_QUEUE_PAGE_BACK && player->queue_first >= PLAYER_UI_QUEUE_ROW_CAP) {
                player->queue_first -= PLAYER_UI_QUEUE_ROW_CAP;
            } else if (op == PLAYER_UI_QUEUE_PAGE_NEXT &&
                       player->queue_first + PLAYER_UI_QUEUE_ROW_CAP < total) {
                player->queue_first += PLAYER_UI_QUEUE_ROW_CAP;
            }
            /* At either end the pressed button turns off: the other still works. */
            if (player->queue_first == 0u) {
                player->queue_follow_button = PLAYER_UI_ID_QUEUE_PAGE_NEXT;
            } else if (player->queue_first + PLAYER_UI_QUEUE_ROW_CAP >= total) {
                player->queue_follow_button = PLAYER_UI_ID_QUEUE_PAGE_BACK;
            }
            result.kind = PLAYER_UI_ACTION_NONE;
        } else if ((op == PLAYER_UI_QUEUE_EARLIER || op == PLAYER_UI_QUEUE_LATER) && at < total) {
            player_ui_follow_entry(player, &queue->entries[list[at]]);
            player->queue_follow_base = op == PLAYER_UI_QUEUE_EARLIER
                ? PLAYER_UI_ID_QUEUE_UP_BASE : PLAYER_UI_ID_QUEUE_DOWN_BASE;
        } else if (op == PLAYER_UI_QUEUE_REMOVE && at < total) {
            /* The next game's Remove takes the focus, or the one before; Back when at most
               one game is left to wait, so a press too many doesn't remove the last. */
            size_t next = at + 1u < total ? at + 1u : at > 0u ? at - 1u : total;
            size_t left = total - 1u - (model.building ? 1u : 0u);
            if (next < total && left > 1u) {
                player_ui_follow_entry(player, &queue->entries[list[next]]);
                player->queue_follow_base = PLAYER_UI_ID_QUEUE_REMOVE_BASE;
            } else {
                player->queue_follow_button = PLAYER_UI_ID_QUEUE_BACK;
            }
        }
        /* Pause and Resume are one button: the focus stays on it. */
    }
    return result;
}

static PlayerUiAction player_ui_render_flow(PlayerUiNk *player, PlayerApp *app,
                                            NkUiScale scale, double now_s) {
    PlayerUiAction none = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    if (app->active_view == VIEW_SETUP_WIZARD) {
        return player_ui_render_wizard(player, app, scale);
    }
    if (app->active_view == VIEW_CONTROLLER_SETTINGS) {
        return player_ui_render_controller(player, app, scale);
    }
    if (app->active_view == VIEW_DEVELOPER_LOG) {
        return player_ui_render_developer_log(player, app, scale);
    }
    if (player_ui_disc_view(app->active_view)) {
        if (app->collection.phase != PLAYER_COLLECTION_CLOSED)
            return player_ui_collection(player, app, scale);
        return player_ui_render_disc(player, app, scale, now_s);
    }
    if (player_ui_settings_view(app->active_view)) {
        return player_ui_render_settings(player, app, scale);
    }
    if (app->active_view == VIEW_BUILDING_PACKAGE) {
        const PackageBuildSession *build = &app->build_session;
        PlayerUiBuildModel model;
        int count = build->output_line_count;
        int first = count > 4 ? count - 4 : 0;
        memset(&model, 0, sizeof(model));
        if (build->title_name[0] != '\0') {
            snprintf(player->flow_title, sizeof(player->flow_title), NK_UI_STR(ADAPTER_FLOW_TITLE_WITH_STATUS),
                     build->title_name, build->disc_id);
        } else {
            snprintf(player->flow_title, sizeof(player->flow_title), NK_UI_STR(ADAPTER_FLOW_PACKAGE_BUILD),
                     build->disc_id);
        }
        model.title_line = player->flow_title;
        model.asking_cancel = app->asking_cancel;
        model.built = build->is_complete && !build->is_failed;
        player->build_built = model.built ? 1 : 0;
        model.checking = model.built && player_app_build_being_checked(app);
        model.details = app->build_details_generation == build->session_generation;
        player->build_checking = model.checking ? 1 : 0;
        player->build_details = model.details ? 1 : 0;
        switch (build->current_stage) {
            case PACKAGE_BUILD_STAGE_EXTRACT: model.stage = 1; break;
            case PACKAGE_BUILD_STAGE_COMPILE: model.stage = 2; break;
            case PACKAGE_BUILD_STAGE_PACKAGE: model.stage = 3; break;
            case PACKAGE_BUILD_STAGE_COMPLETE: model.stage = 4; break;
            case PACKAGE_BUILD_STAGE_PREFLIGHT:
            default: model.stage = 0; break;
        }
        model.fraction = package_builder_compile_fraction(build);
        model.notice = package_builder_compile_notice(build);
        model.speed_line = package_builder_speed_line(build);
        model.message = build->checking_disc ? NK_UI_STR(DISC_CHECKING_BADGE)
                                             : build->current_message;
        model.elapsed_ms = build->elapsed_ms;
        for (int i = first; i < count && model.line_count < 4u; ++i) {
            const char *sentence = NULL;
            PackageBuildLineMark mark = package_builder_get_output_mark(build, i, &sentence);
            model.marks[model.line_count] =
                mark == PACKAGE_BUILD_LINE_STARTED  ? PLAYER_UI_BUILD_LINE_STARTED
                : mark == PACKAGE_BUILD_LINE_PASSED ? PLAYER_UI_BUILD_LINE_PASSED
                : mark == PACKAGE_BUILD_LINE_FAILED ? PLAYER_UI_BUILD_LINE_FAILED
                                                    : PLAYER_UI_BUILD_LINE_RAW;
            model.sentences[model.line_count] = sentence;
            model.lines[model.line_count++] = package_builder_get_output_line(build, i);
        }
        model.now_s = player_app_reduce_motion(app) ? 0.0 : now_s;
        {
            /* The games the queue screen lists behind this build, by its rule. */
            int waiting = 0;
            for (int i = 0; app->rebuild_queue.active && i < app->rebuild_queue.count; ++i) {
                if (app->rebuild_queue.entries[i].state == PLAYER_REBUILD_PENDING &&
                    player_app_build_queue_entry_game(app, i) >= 0) waiting++;
            }
            if (waiting > 0) {
                if (waiting == 1) {
                    snprintf(player->build_queue_line, sizeof(player->build_queue_line), "%s",
                             NK_UI_STR(ADAPTER_BUILD_QUEUE_ONE_MORE));
                } else {
                    snprintf(player->build_queue_line, sizeof(player->build_queue_line),
                             NK_UI_STR(ADAPTER_BUILD_QUEUE_MORE_GAMES), waiting);
                }
                model.queue_line = player->build_queue_line;
            }
        }
        if (player->build_scroll_session != build->session_generation) {
            memset(&player->build_scroll, 0, sizeof(player->build_scroll));
            player->build_scroll_session = build->session_generation;
        }
        model.scroll = &player->build_scroll;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        return player_ui_screen_build(player->ui, &model);
    }
    if (app->active_view == VIEW_PREREQ_CONSENT || app->active_view == VIEW_PREREQ_PROGRESS) {
        const PlayerPrerequisiteState *pre = &app->prerequisites;
        PlayerUiPrereqModel model;
        size_t count = pre->items.count < PLAYER_UI_PREREQ_CAP ? pre->items.count
                                                                : PLAYER_UI_PREREQ_CAP;
        memset(&model, 0, sizeof(model));
        for (size_t i = 0u; i < count; ++i) {
            const PackagePrerequisite *item = &pre->items.items[i];
            player->prereq_items[i].name = item->name;
            player->prereq_items[i].version = item->version;
            player->prereq_items[i].host = item->host;
            player->prereq_items[i].license = item->license;
            player->prereq_items[i].bytes = (unsigned long long)item->size_bytes;
        }
        model.in_progress = app->active_view == VIEW_PREREQ_PROGRESS;
        model.asking_cancel = app->asking_cancel;
        model.unpacking = pre->phase == PLAYER_PREREQ_UNPACK;
        model.report_only = model.unpacking && pre->disc_id[0] == '\0';
        model.repair = pre->repair;
        model.go_offline = nk_offline();
        model.items = player->prereq_items;
        model.item_count = count;
        model.total_bytes = (unsigned long long)pre->total_bytes;
        model.current_item = pre->current_item[0] != '\0' ? pre->current_item
            : (pre->phase == PLAYER_PREREQ_BOOTSTRAP ? "cpython-embed-amd64" : NULL);
        model.item_received_bytes = (unsigned long long)pre->item_received_bytes;
        model.item_total_bytes = (unsigned long long)pre->item_total_bytes;
        model.total_received_bytes = (unsigned long long)pre->total_received_bytes;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        return player_ui_screen_prereq(player->ui, &model);
    }
    if (app->active_view == VIEW_ERROR) {
        const ErrorState *error = &app->last_error;
        bool launch_readiness = player_error_leads_with_message(error);
        PlayerUiErrorModel model;
        memset(&model, 0, sizeof(model));
        model.badge = player_error_badge(error);
        model.title = error->title;
        /* The failed stage is in the copied details, not on the card (#1286). */
        model.failed_stage = NULL;
        model.retry_label = player_error_retry_label(error);
        model.copy_available = true;
        model.copied = error->details_copied;
        model.report_available = player_error_offers_report(error) &&
            player_app_find_game_by_disc_id(app, error->subject_disc_id) >= 0;
        model.known_issue = player_error_known_issue(error);
        /* Plain errors lead with the sentence and show the technical boundary
           as details. */
        model.message = launch_readiness ? error->message
            : (error->boundary_text[0] != '\0' ? error->boundary_text : error->message);
        model.details = player_error_card_details(error);
        model.log_path = error->log_file_path;
        model.recovery_label = error->recovery_action_label;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        return player_ui_screen_error(player->ui, &model);
    }
    return none;
}

/* The flow screens open with focus on their main action. The view changes after
   the frame that asked for it, so without this the first frame of a new screen
   would still focus the control that opened it, and a press on that frame would
   be lost. Leaving the flow gives the library back the focus it had. */
/* The flow screen the app is on: its view, plus the sub-screen some views
   step through (the wizard's step and copy, a finished build, a calibration
   step, an update step). 0 off the flow views. */
/* The Controls page's screens after the mapping (0): the calibration steps 1 to 3
   (GuidedCalibrationStage), then the mouse aiming settings (#1791). */
#define PLAYER_UI_CONTROLLER_AIM_SCREEN 4u
/* Then setting up a controller SDL has no layout for (#2576). */
#define PLAYER_UI_CONTROLLER_SETUP_SCREEN 5u
/* And the second stick's buttons (#1791). */
#define PLAYER_UI_CONTROLLER_SECOND_SCREEN 6u
#define PLAYER_UI_CONTROLLER_LAYOUT_SCREEN 7u
typedef char player_ui_aim_screen_follows_the_calibration_steps[
    PLAYER_UI_CONTROLLER_AIM_SCREEN > (unsigned)CALIBRATION_STAGE_RESULT ? 1 : -1];

/* Past every step the setup wizard's own screens count (#5592). */
#define PLAYER_UI_REMOVE_FONTS_SCREEN 62u

static unsigned player_ui_flow_screen(const PlayerApp *app) {
    unsigned screen;
    if (!player_ui_nk_flow_view(app->active_view)) return 0u;
    screen = (unsigned)app->active_view * 64u + 1u;
    if (app->asking_cancel && (app->active_view == VIEW_BUILDING_PACKAGE ||
                               app->active_view == VIEW_PREREQ_PROGRESS))
        return screen + 2u;
    if (player_app_asking_remove_fonts(app)) return screen + PLAYER_UI_REMOVE_FONTS_SCREEN;
    switch (app->active_view) {
        case VIEW_SETUP_WIZARD:
            screen += (unsigned)app->wizard.step * 2u + (app->wizard.is_extracting ? 1u : 0u);
            break;
        case VIEW_BUILDING_PACKAGE:
            if (app->build_session.is_complete && !app->build_session.is_failed) screen += 1u;
            break;
        case VIEW_CONTROLLER_SETTINGS:
            /* The calibration steps are 1 to 3; the mouse aiming settings (#1791) are the
               screen after them. */
            screen += input_settings_pad_setup_active(&app->input_settings)
                ? PLAYER_UI_CONTROLLER_SETUP_SCREEN
                : input_settings_is_calibrating(&app->input_settings)
                ? (unsigned)input_settings_get_calibration_stage(&app->input_settings)
                : app->input_settings.touch_open ? PLAYER_UI_CONTROLLER_LAYOUT_SCREEN
                : input_settings_second_stick_is_open(&app->input_settings)
                    ? PLAYER_UI_CONTROLLER_SECOND_SCREEN
                : input_settings_aim_is_open(&app->input_settings)
                    ? PLAYER_UI_CONTROLLER_AIM_SCREEN
                    : (unsigned)CALIBRATION_STAGE_INACTIVE;
            break;
        case VIEW_ONLINE_SETTINGS:
            screen += app->achievements_sign_out_asked ? 1u : app->steam_art_settings_open ? 2u : 0u;
            break;
        case VIEW_SETTINGS:
            screen += app->move.open ? (app->move.question ? 3u : 2u) : app->performance_page ? 1u : 0u;
            break;
        case VIEW_UPDATES:
            /* The question before a download that may cost money opens on its own control. */
            screen += (unsigned)app->update.phase + (app->update.charge_question ? 16u : 0u);
            break;
        /* The second question opens with the focus on Back, never on the button under it. */
        case VIEW_CONFIRM_FACTORY_RESET: screen += app->factory_delete_asked ? 1u : 0u; break;
        case VIEW_PROBLEM_REPORT: screen += (unsigned)app->report.phase; break;
        default: break;
    }
    return screen;
}

/* The control Settings > Online and developer opens on: its first row, Developer mode, or,
   back from a page that one of its rows opened (`from`), that row (#5914). */
static NkUiId player_ui_online_settings_focus(const PlayerApp *app, PlayerView from) {
    switch (from) {
        case VIEW_ONLINE_PLAY_SETTINGS: return PLAYER_UI_ID_SETTINGS_ONLINE_PLAY;
        /* Only Local play's card comes back here; Online play's goes to its own page. */
        case VIEW_ONLINE_PLAY_CARD: return PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE;
        case VIEW_CHEAT_DB:
        case VIEW_CHEAT_DB_BUSY:
        case VIEW_CHEAT_DB_CONFIRM: return PLAYER_UI_ID_SETTINGS_CHEAT_DB;
        case VIEW_ACHIEVEMENTS_CARD: return PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS;
        /* The account's row is there while RetroAchievements is on. */
        case VIEW_ACHIEVEMENTS_SIGN_IN:
            return app->settings.achievements_enabled ? PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT
                                                      : PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS;
        /* So is the log's button while Developer mode is. */
        case VIEW_DEVELOPER_LOG:
            return app->settings.developer_mode ? PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG
                                                : PLAYER_UI_ID_SETTINGS_DEVELOPER;
        default: return PLAYER_UI_ID_SETTINGS_DEVELOPER;
    }
}

static void player_ui_flow_focus(PlayerUiNk *player, const PlayerApp *app) {
    unsigned screen = player_ui_flow_screen(app);
    NkUiId focus = 0u;
    /* The focus is the control another page was opened from: it is shown, where a page's first
       focus leaves the page at its top. */
    bool returns = false;
    if (player_ui_nk_flow_view(app->active_view)) {
        switch (app->active_view) {
            case VIEW_SETUP_WIZARD:
                /* CANCEL COPY is never the default focus either: a second Enter or South would
                   stop the copy the first one started (#5594). */
                if (app->wizard.step != WIZARD_STEP_INSPECT_VERIFY || !app->wizard.is_extracting) {
                    bool second = (app->wizard.step == WIZARD_STEP_LOOK &&
                                   app->settings.enhanced.library == PLAYER_PLAY_ENHANCED) ||
                                  (app->wizard.step == WIZARD_STEP_CONTROLS && app->settings.confirm_east);
                    focus = second ? PLAYER_UI_ID_WIZARD_SECOND
                            : app->wizard.step == WIZARD_STEP_NAME ? PLAYER_UI_ID_WIZARD_CANCEL /* Continue */
                                                                   : PLAYER_UI_ID_WIZARD_PRIMARY;
                }
                break;
            case VIEW_BUILDING_PACKAGE:
                /* CANCEL BUILD is never the default focus, so a stray Enter or
                   South cannot stop a build; a move reaches it. A finished
                   build focuses BACK TO LIBRARY. */
                if (app->build_session.is_complete && !app->build_session.is_failed) {
                    focus = PLAYER_UI_ID_BUILD_ACTION;
                }
                break;
            case VIEW_PREREQ_CONSENT: focus = PLAYER_UI_ID_PREREQ_ACCEPT; break;
            case VIEW_PREREQ_PROGRESS: focus = PLAYER_UI_ID_PREREQ_CANCEL; break;
            /* The error card draws its own buttons (scr_error.c), never the
               disc card's: its recovery action has the focus. */
            case VIEW_ERROR: focus = PLAYER_UI_ID_ERROR_RECOVER; break;
            case VIEW_INSPECTING:
            case VIEW_SUPPORTED_TITLE:
            case VIEW_EXPERIMENTAL_TITLE:
            case VIEW_UNSUPPORTED_TITLE: focus = PLAYER_UI_ID_DISC_PRIMARY; break;
            case VIEW_SETTINGS:
                /* Back from one of its pages, focus the button that opened it. */
                focus = app->move.open ? PLAYER_UI_ID_SETTINGS_BACK
                    : player->last_move_page ? PLAYER_UI_ID_SETTINGS_MOVE_SHOW
                    : app->performance_page ? PLAYER_UI_ID_SETTINGS_PERFORMANCE_TOGGLE
                    : player->last_performance_page ? PLAYER_UI_ID_SETTINGS_PERFORMANCE
                    : player->last_view == VIEW_ONLINE_SETTINGS ? PLAYER_UI_ID_SETTINGS_ONLINE
                    : player->last_view == VIEW_ACCESSIBILITY_SETTINGS
                        ? PLAYER_UI_ID_SETTINGS_ACCESSIBILITY
                    : player->last_view == VIEW_ACE_SETTINGS ? PLAYER_UI_ID_SETTINGS_ACE_OPEN
                    : player->last_view == VIEW_PREREQ_ABOUT ? PLAYER_UI_ID_SETTINGS_NOTICES
                    : player->last_view == VIEW_BUILD_CACHE ||
                            player->last_view == VIEW_CONFIRM_REMOVE_TOOLS
                        ? PLAYER_UI_ID_SETTINGS_BUILD_CACHE
                    : player->last_view == VIEW_PSP_FONTS ? PLAYER_UI_ID_SETTINGS_FONTS
                    : player->last_view == VIEW_UPDATES ? PLAYER_UI_ID_SETTINGS_UPDATES
                    : player->last_view == VIEW_PROBLEM_REPORT
                        ? PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT
                    : player->last_view == VIEW_CONFIRM_FACTORY_RESET
                        ? PLAYER_UI_ID_SETTINGS_FACTORY_RESET
                    : player->last_view == VIEW_CONTROLLER_SETTINGS
                        ? PLAYER_UI_ID_SETTINGS_CONTROLLER
                        : PLAYER_UI_ID_SETTINGS_RESOLUTION;
                returns = focus != PLAYER_UI_ID_SETTINGS_RESOLUTION;
                if (screen != player->flow_screen && !app->move.open && !app->performance_page) {
                    if (!returns) {
                        player->settings_section = player->settings_portrait ? PLAYER_UI_SECTIONS : PLAYER_UI_GAMES;
                        player->settings_return = 0;
                        focus = player_ui_section_first(player->settings_section);
                    } else if (player->settings_return) {
                        focus = player->settings_return;
                        player->settings_return = 0;
                    } else {
                        /* A page can also open directly, without visiting the sidebar first. */
                        switch (focus) {
                            case PLAYER_UI_ID_SETTINGS_CONTROLLER: player->settings_section = PLAYER_UI_CONTROLS; break;
                            case PLAYER_UI_ID_SETTINGS_BUILD_CACHE:
                            case PLAYER_UI_ID_SETTINGS_FONTS: player->settings_section = PLAYER_UI_LIBRARY; break;
                            case PLAYER_UI_ID_SETTINGS_ACCESSIBILITY: player->settings_section = PLAYER_UI_ACCESS; break;
                            case PLAYER_UI_ID_SETTINGS_MOVE_SHOW: player->settings_section = PLAYER_UI_SAVES; break;
                            case PLAYER_UI_ID_SETTINGS_ONLINE: player->settings_section = PLAYER_UI_CONNECTIONS; break;
                            case PLAYER_UI_ID_SETTINGS_NOTICES:
                            case PLAYER_UI_ID_SETTINGS_UPDATES:
                            case PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT:
                            case PLAYER_UI_ID_SETTINGS_FACTORY_RESET: player->settings_section = PLAYER_UI_DEVICE; break;
                            default: player->settings_section = PLAYER_UI_GAMES; break;
                        }
                    }
                }
                break;
            case VIEW_CONTROLLER_SETTINGS: {
                /* Each calibration step is a screen of its own; the mapping
                   opens on the first button, or on Calibrate after a step. The
                   mouse aiming settings (#1791) open on their switch, the second
                   stick's buttons on the first direction, and what they were opened
                   from on the button that opened them. */
                GuidedCalibrationStage stage =
                    input_settings_is_calibrating(&app->input_settings)
                        ? input_settings_get_calibration_stage(&app->input_settings)
                        : CALIBRATION_STAGE_INACTIVE;
                const unsigned base = (unsigned)VIEW_CONTROLLER_SETTINGS * 64u + 1u;
                bool aiming = stage == CALIBRATION_STAGE_INACTIVE &&
                              input_settings_aim_is_open(&app->input_settings);
                if (app->input_settings.touch_open && screen != player->flow_screen) {
                    memset(&player->touch_editor, 0, sizeof(player->touch_editor));
                    player->touch_editor.upright = player->viewport.pixel_h > player->viewport.pixel_w;
                }
                focus = input_settings_pad_setup_active(&app->input_settings)
                        ? PLAYER_UI_ID_CONTROLLER_SETUP_CANCEL
                    : app->input_settings.touch_open ? PLAYER_UI_ID_CONTROLLER_NEXT
                    : player->flow_screen == screen + PLAYER_UI_CONTROLLER_LAYOUT_SCREEN
                        ? PLAYER_UI_ID_CONTROLLER_LAYOUT
                    : stage == CALIBRATION_STAGE_REST ? PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL
                    : stage != CALIBRATION_STAGE_INACTIVE
                        ? PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY
                    : stage == CALIBRATION_STAGE_INACTIVE &&
                            input_settings_second_stick_is_open(&app->input_settings)
                        ? (NkUiId)(PLAYER_UI_ID_CONTROLLER_SECOND_BUTTONS + 1u)
                    : aiming && player->flow_screen == base + PLAYER_UI_CONTROLLER_SECOND_SCREEN
                        ? PLAYER_UI_ID_CONTROLLER_AIM_BUTTONS
                    : aiming ? PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE
                    : player->flow_screen == screen + PLAYER_UI_CONTROLLER_SECOND_SCREEN
                        ? PLAYER_UI_ID_CONTROLLER_SECOND_OPEN
                    : player->flow_screen == screen + PLAYER_UI_CONTROLLER_AIM_SCREEN
                        ? PLAYER_UI_ID_CONTROLLER_AIM_OPEN
                    : player->flow_screen > screen &&
                            player->flow_screen < screen + PLAYER_UI_CONTROLLER_AIM_SCREEN
                        ? PLAYER_UI_ID_CONTROLLER_CALIBRATE
                        : PLAYER_UI_ID_CONTROLLER_BUTTON(0u);
                returns = focus == PLAYER_UI_ID_CONTROLLER_AIM_OPEN ||
                          focus == PLAYER_UI_ID_CONTROLLER_LAYOUT ||
                          focus == PLAYER_UI_ID_CONTROLLER_AIM_BUTTONS ||
                          focus == PLAYER_UI_ID_CONTROLLER_SECOND_OPEN ||
                          focus == PLAYER_UI_ID_CONTROLLER_CALIBRATE;
                break;
            }
            case VIEW_DEVELOPER_LOG: focus = PLAYER_UI_ID_DEVELOPER_LOG_CLOSE; break;
            case VIEW_PSP_FONTS:
                focus = player_app_fonts_disc(app) ? PLAYER_UI_ID_SETTINGS_IMPORT_DISC_FONTS
                    : player_ui_host_is_pc(nk_platform_host_kind()) ? PLAYER_UI_ID_SETTINGS_PSP_FONTS
                                                                   : PLAYER_UI_ID_SETTINGS_IMPORT_FONTS;
                break;
            case VIEW_UPDATES:
                /* Each step's result is a screen of its own, focused on what comes
                   next. CANCEL is the download's only control; a failed install whose
                   download is still good focuses INSTALL; a finished check with
                   nothing newer, any other failure or a release without a Windows
                   ZIP focuses CHECK FOR UPDATES. */
                switch (app->update.phase) {
                    case PLAYER_UPDATE_AVAILABLE:
                        if (app->update.charge_question) {
                            /* The press that asked must not also answer: Cancel has the focus. */
                            focus = PLAYER_UI_ID_UPDATE_CANCEL;
                            break;
                        }
                        focus = nk_update_download_supported() &&
                                !nk_update_installed_by_setup(app->install_root) &&
                                app->update.check.newest.has_zip &&
                                nk_update_release_signed(&app->update.check.newest) &&
                                app->update.can_verify
                            ? PLAYER_UI_ID_UPDATE_DOWNLOAD
                            : player_update_release_refused(&app->update)
                                ? PLAYER_UI_ID_SETTINGS_BACK : PLAYER_UI_ID_UPDATE_PAGE;
                        break;
                    case PLAYER_UPDATE_DOWNLOADING: focus = PLAYER_UI_ID_UPDATE_CANCEL; break;
                    case PLAYER_UPDATE_DOWNLOADED:
                        focus = nk_update_install_supported() ? PLAYER_UI_ID_UPDATE_INSTALL
                                                              : PLAYER_UI_ID_UPDATE_FOLDER;
                        break;
                    case PLAYER_UPDATE_INSTALLED:
                        /* Android installs the APK itself: there is no folder to open. */
                        focus = player_ui_host_is_pc(nk_platform_host_kind())
                            ? PLAYER_UI_ID_UPDATE_FOLDER : PLAYER_UI_ID_SETTINGS_BACK;
                        break;
                    case PLAYER_UPDATE_CHECKING:
                    case PLAYER_UPDATE_INSTALLING: focus = PLAYER_UI_ID_SETTINGS_BACK; break;
                    default:
                        focus = player_update_can_install(&app->update) ? PLAYER_UI_ID_UPDATE_INSTALL
                            : app->update_check_available ? PLAYER_UI_ID_UPDATE_CHECK
                                                          : PLAYER_UI_ID_SETTINGS_BACK;
                        break;
                }
                if ((nk_offline() && (focus == PLAYER_UI_ID_UPDATE_CHECK ||
                                      focus == PLAYER_UI_ID_UPDATE_DOWNLOAD)) ||
                    (focus == PLAYER_UI_ID_UPDATE_INSTALL && player_update_install_blocker(app))) {
                    focus = PLAYER_UI_ID_SETTINGS_BACK;
                }
                break;
            case VIEW_PROBLEM_REPORT:
                focus = !player_ui_host_is_pc(player_ui_nk_host()) || app->report.phase == PLAYER_REPORT_DISK_FULL
                    ? PLAYER_UI_ID_REPORT_COPY
                    : app->report.phase == PLAYER_REPORT_PREVIEWED
                    ? PLAYER_UI_ID_REPORT_CREATE : PLAYER_UI_ID_SETTINGS_BACK;
                break;
            case VIEW_ONLINE_SETTINGS:
                /* Questions start on safe answers. Returning from a row's page restores that row. */
                focus = app->achievements_sign_out_asked ? PLAYER_UI_ID_ACHIEVEMENTS_STAY
                    : app->steam_art_settings_open ? PLAYER_UI_ID_STEAM_ART_NOT_NOW
                    : player->flow_screen == screen + 1u
                        ? PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT
                    : player->flow_screen == screen + 2u
                        ? PLAYER_UI_ID_SETTINGS_STEAM_ART
                    : player->last_view == VIEW_ONLINE_CHECK
                        ? PLAYER_UI_ID_SETTINGS_ONLINE_CHECK
                    : player_ui_online_settings_focus(app, player->last_view);
                returns = focus != PLAYER_UI_ID_SETTINGS_DEVELOPER &&
                          !app->achievements_sign_out_asked && !app->steam_art_settings_open;
                break;
            case VIEW_ONLINE_CHECK:
                focus = nk_offline() ? PLAYER_UI_ID_SETTINGS_BACK : PLAYER_UI_ID_ONLINE_CHECK_START;
                break;
            case VIEW_CHEAT_DB:
                focus = app->cheat_db.download_available && !app->cheat_db.busy &&
                        !nk_offline()
                    ? PLAYER_UI_ID_CHEAT_DB_DOWNLOAD : PLAYER_UI_ID_CHEAT_DB_IMPORT;
                break;
            case VIEW_CHEAT_DB_BUSY:
            case VIEW_CHEAT_DB_CONFIRM:
                focus = PLAYER_UI_ID_SETTINGS_BACK;
                break;
            case VIEW_ONLINE_PLAY_SETTINGS:
                /* Back from the picker, its Server row; else the switch. */
                focus = player->last_view == VIEW_ONLINE_PLAY_SERVERS
                    ? PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PRESET
                    : PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_TOGGLE;
                returns = focus == PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PRESET;
                break;
            /* The card's safe answer, NOT NOW, has the focus. */
            case VIEW_ONLINE_PLAY_CARD: focus = PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW; break;
            /* RetroAchievements' card: NOT NOW too; its sign-in form: Username. */
            case VIEW_ACHIEVEMENTS_CARD: focus = PLAYER_UI_ID_ACHIEVEMENTS_NOT_NOW; break;
            case VIEW_ACHIEVEMENTS_SIGN_IN: focus = PLAYER_UI_ID_ACHIEVEMENTS_USERNAME; break;
            case VIEW_ONLINE_PLAY_SERVERS: focus = PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE; break;
            case VIEW_ACCESSIBILITY_SETTINGS: focus = PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE; break;
            /* Settings > Enhanced, the library's or a game's, opens on its first row. */
            case VIEW_ACE_SETTINGS: focus = PLAYER_UI_ID_SETTINGS_PRESET; break;
            case VIEW_PREREQ_ABOUT:
            case VIEW_CONFIRM_REMOVE_TOOLS:
            /* The safe answer, Keep everything, has the focus. */
            case VIEW_CONFIRM_FACTORY_RESET: focus = PLAYER_UI_ID_SETTINGS_BACK; break;
            case VIEW_BUILD_CACHE:
                /* Back from the removal check, focus the button that opened it. */
                focus = player->last_view == VIEW_CONFIRM_REMOVE_TOOLS
                    ? PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS : PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES;
                returns = focus == PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS;
                break;
            default: break;
        }
    }
    player->last_view = app->active_view;
    player->last_move_page = app->move.open;
    player->last_performance_page = app->performance_page;
    if (app->active_view != VIEW_CONFIRM_FACTORY_RESET) player->reset_folders_ready = false;
    if (app->active_view != VIEW_PREREQ_ABOUT) {
        player->bundled_license_docs_ready = false;
        player->last_license_doc_open = false;
        player_ui_settings_license_doc_cache_free(player->ui);
    } else if (app->license_doc.open != player->last_license_doc_open) {
        player->last_license_doc_open = app->license_doc.open;
        if (app->license_doc.open) {
            nk_ui_focus(player->ui, PLAYER_UI_ID_SETTINGS_BACK);
        } else {
            player_ui_settings_license_doc_cache_free(player->ui);
            NkUiId doc_btn = app->license_doc.kind == PLAYER_LICENSE_DOC_NOTICE
                ? PLAYER_UI_ID_SETTINGS_DOC_NOTICE
                : app->license_doc.kind == PLAYER_LICENSE_DOC_CREDITS
                    ? PLAYER_UI_ID_SETTINGS_DOC_CREDITS
                    : PLAYER_UI_ID_SETTINGS_DOC_LICENSE;
            nk_ui_focus_return(player->ui, doc_btn);
        }
    }
    if (screen == player->flow_screen) return;
    player_ui_access_page(player->access);
    if (player_app_asking_remove_fonts(app)) {
        focus = PLAYER_UI_ID_SETTINGS_BACK; /* the question's Cancel */
    } else if (app->wizard.font_imports_present &&
               player->flow_screen == (unsigned)app->active_view * 64u + 1u +
                                          PLAYER_UI_REMOVE_FONTS_SCREEN) {
        /* Canceled, or a font that could not be removed: the button that asked. */
        focus = PLAYER_UI_ID_SETTINGS_REMOVE_FONTS;
        returns = true;
    }
    if (app->asking_cancel && (app->active_view == VIEW_BUILDING_PACKAGE ||
                               app->active_view == VIEW_PREREQ_PROGRESS)) {
        player->job_screen = player->flow_screen;
        player->job_focus = nk_ui_focused(player->ui);
        focus = PLAYER_UI_ID_JOB_KEEP;
    } else if (player->job_screen) {
        if (screen == player->job_screen) {
            focus = player->job_focus;
            returns = true;
        }
        player->job_screen = 0u;
    }
    if (player->flow_screen == 0u) {
        player->pre_flow_focus = nk_ui_focused(player->ui);
        player->pre_flow_game_count = app->game_count;
    }
    if (screen != 0u) {
        if (returns) nk_ui_focus_return(player->ui, focus);
        else nk_ui_focus(player->ui, focus);
    } else if (app->game_count > player->pre_flow_game_count &&
               app->selected_game_index >= 0 &&
               app->selected_game_index < app->game_count) {
        /* A flow that added a game (ADD TO LIBRARY) ends on its card. */
        player->library_focus_pending = true;
        player->library_focus_by_place = false;
        player->library_focus_index = (size_t)app->selected_game_index;
    } else if (player->pre_flow_focus != 0u) {
        nk_ui_focus_return(player->ui, player->pre_flow_focus);
    }
    player->flow_screen = screen;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
const PlayerUiTitle *player_ui_nk_test_title(const PlayerUiNk *player, size_t index) {
    return player != NULL && index < PLAYER_UI_TITLE_CAP ? &player->titles[index] : NULL;
}

int player_ui_nk_test_route(const PlayerUiNk *player) {
    /* The start picture covers the router's library. */
    if (player && player->opening.page == PLAYER_OPEN_START) return 0;
    return player != NULL ? (int)nk_ui_router_current(player->router) : 0;
}

bool player_ui_nk_test_no_start_note(const PlayerUiNk *player) {
    bool note = false;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    note = player != NULL && player->test_no_start_note;
#else
    (void)player;
#endif
    return note;
}

int player_ui_nk_test_build_built(const PlayerUiNk *player) {
    return player != NULL ? player->build_built : -1;
}

int player_ui_nk_test_build_checking(const PlayerUiNk *player) {
    return player != NULL ? player->build_checking : -1;
}

int player_ui_nk_test_build_details(const PlayerUiNk *player) {
    return player != NULL ? player->build_details : -1;
}

unsigned player_ui_nk_test_focus(const PlayerUiNk *player) {
    return player != NULL && player->ui != NULL ? (unsigned)nk_ui_focused(player->ui) : 0u;
}

bool player_ui_nk_test_focus_rect(const PlayerUiNk *player, NkUiRect *rect) {
    NkUiId focused = player != NULL && player->ui != NULL ? nk_ui_focused(player->ui) : 0u;
    return focused != 0u && rect != NULL && nk_ui_element_rect(player->ui, focused, rect);
}

/* Whether a scroll's edge cuts away, at this device px, everything the last frame drew for
   control `id`. A command's clip is its own box inside the scissors around it, so only an edge
   that is shorter than the box was cut. */
static bool player_ui_test_point_cut(const NkUiDrawList *draw, unsigned id, int x, int y) {
    bool cut = false;
    for (uint32_t i = 0u; draw != NULL && i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const int *clip = cmd->clip;
        const int *box = cmd->bounds;
        if (cmd->element_id != id || cmd->kind == NK_UI_DRAW_SCISSOR_START ||
            cmd->kind == NK_UI_DRAW_SCISSOR_END) continue;
        cut = clip[2] <= clip[0] || clip[3] <= clip[1] ||
              (clip[0] > box[0] && x < clip[0]) || (clip[1] > box[1] && y < clip[1]) ||
              (clip[2] < box[2] && x >= clip[2]) || (clip[3] < box[3] && y >= clip[3]);
        if (!cut) return false;
    }
    return cut;
}

bool player_ui_nk_test_control_point(const PlayerUiNk *player, unsigned id, float *x, float *y) {
    NkUiRect rect;
    NkUiScale scale;
    if (player == NULL || player->ui == NULL || x == NULL || y == NULL || id == 0u ||
        !nk_ui_element_rect(player->ui, (NkUiId)id, &rect) || rect.w <= 0.0f || rect.h <= 0.0f ||
        !(player->input.event_scale > 0.0f)) {
        return false;
    }
    /* A control laid out below or beside the window is not one a click reaches. */
    scale = nk_ui_scale_for_viewport(&player->viewport);
    if (rect.x + rect.w * 0.5f < 0.0f || rect.x + rect.w * 0.5f >= scale.logical_w ||
        rect.y + rect.h * 0.5f < 0.0f || rect.y + rect.h * 0.5f >= scale.logical_h) {
        fprintf(stderr, "[PLAYER_UI_TEST] MOUSE_ON control=%u outside window\n", id);
        return false;
    }
    /* Nor is one the page has scrolled under its foot or past its list's edge. */
    if (player_ui_test_point_cut(player->test_draw, id,
                                 (int)((rect.x + rect.w * 0.5f) * scale.density),
                                 (int)((rect.y + rect.h * 0.5f) * scale.density))) {
        fprintf(stderr, "[PLAYER_UI_TEST] MOUSE_ON control=%u scrolled out of sight\n", id);
        return false;
    }
    /* The inverse of nk_ui_sdl_x: logical = (window - origin) * scale. */
    *x = (rect.x + rect.w * 0.5f) / player->input.event_scale + player->input.event_origin_x;
    *y = (rect.y + rect.h * 0.5f) / player->input.event_scale + player->input.event_origin_y;
    return true;
}

const char *player_ui_nk_test_paste(const PlayerUiNk *player) {
    UiKeyboardPaste paste;
    if (player != NULL && player->nickname_open) {
        paste = player->nickname_paste;
    } else if (player_ui_nk_find_open(player)) {
        paste = player->settings_search.text ? player->settings_paste : player->find_paste;
    } else {
        return NULL;
    }
    return paste == UI_KEYBOARD_PASTE_PART ? "part"
         : paste == UI_KEYBOARD_PASTE_NOTHING ? "nothing" : "none";
}

const char *player_ui_nk_test_find(const PlayerUiNk *player) {
    if (!player_ui_nk_find_open(player)) return NULL;
    return player->settings_search.text ? player->settings_query : player->find_query;
}

const char *player_ui_nk_test_library_notice(const PlayerUiNk *player) {
    return player != NULL ? player->library_notice : "";
}

bool player_ui_nk_test_library_notice_fit(const PlayerUiNk *player, float *right,
                                          float *layout_width) {
    if (player == NULL || player->ui == NULL ||
        !player_ui_library_right_edge(player->ui, right)) {
        return false;
    }
    *layout_width = nk_ui_layout_width(player->ui);
    return true;
}

size_t player_ui_nk_test_library_grid(const PlayerUiNk *player, size_t *total) {
    if (total != NULL) *total = player != NULL ? player->library_game_total : 0u;
    return player != NULL ? player->library_grid_count : 0u;
}

const char *player_ui_nk_test_nickname(const PlayerUiNk *player, char *count, size_t cap) {
    if (count != NULL && cap > 0u) count[0] = '\0';
    if (player == NULL || !player->nickname_open) return NULL;
    if (count != NULL) (void)ui_keyboard_count_text(&player->nickname_keyboard, count, cap);
    if (player->nickname_is_ra_password || player->nickname_is_steam_key) {
        /* A password or a key is reported as the editor shows it: one star per character. */
        static char stars[PLAYER_UI_RA_PASSWORD_MAX + 1u];
        size_t n = 0u;
        for (const unsigned char *c = (const unsigned char *)player->nickname_text;
             *c != '\0' && n + 1u < sizeof(stars); ++c) {
            if ((*c & 0xC0u) != 0x80u) stars[n++] = '*';
        }
        stars[n] = '\0';
        return stars;
    }
    return player->nickname_text;
}

bool player_ui_nk_test_nickname_refused(const PlayerUiNk *player) {
    return player != NULL && player->nickname_open && player->nickname_refused;
}

bool player_ui_nk_test_touch(const PlayerUiNk *player) {
    return player != NULL && nk_ui_input_touch_active(&player->input.input);
}

bool player_ui_nk_test_laid_out(const PlayerUiNk *player) {
    return player != NULL && player->ui != NULL && nk_ui_laid_out(player->ui);
}

bool player_ui_nk_test_finals_ready(const PlayerUiNk *player) {
    return player != NULL && player->ui != NULL && nk_ui_finals_ready(player->ui);
}

bool player_ui_nk_test_art_busy(const PlayerUiNk *player) {
    return player != NULL && player_ui_art_busy(player->art);
}

int player_ui_nk_test_device_resets(const PlayerUiNk *player) {
    NkUiSdlrStats stats;
    if (player == NULL || player->backend == NULL) return -1;
    nk_ui_sdlr_get_stats(player->backend, &stats);
    return (int)stats.device_resets;
}

int player_ui_nk_test_prompt_style(const PlayerUiNk *player) {
    return player != NULL ? (int)nk_ui_input_prompt_style(&player->input.input) : -1;
}

int player_ui_nk_test_backdrop(const PlayerUiNk *player, bool *shown) {
    if (shown != NULL) *shown = false;
    if (player == NULL || player->backdrop_index == SIZE_MAX) return -1;
    if (shown != NULL) *shown = player->backdrop_hidden_s >= player->rest_since_s &&
                                player->rest_index == player->backdrop_index;
    return (int)player->backdrop_index;
}

size_t player_ui_nk_test_font_bytes(const PlayerUiNk *player) {
    return player != NULL ? nk_ui_ttf_loaded_bytes(player->ttf) : 0u;
}

size_t player_ui_nk_test_dump(const PlayerUiNk *player, char *out, size_t cap) {
    if (out != NULL && cap > 0u) out[0] = '\0';
    return player != NULL && player->ui != NULL ? nk_ui_dump(player->ui, out, cap) : 0u;
}
#endif

/* The sizes of the Remove from library dialog, added up on a worker of its own (#5531). */
typedef struct PlayerUiRemoveSizes {
    SDL_Thread *thread;
    SDL_AtomicInt done;
    SDL_AtomicInt cancel;
    PlayerApp *app;   /* a copy for the worker */
    int index;
    PlayerRemovalPlan plan;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    SDL_AtomicInt shown;   /* the dialog is drawn without the sizes */
#endif
} PlayerUiRemoveSizes;

static bool player_ui_remove_sizes_stopped(void *ctx) {
    return SDL_GetAtomicInt(&((PlayerUiRemoveSizes *)ctx)->cancel) != 0;
}

static int SDLCALL player_ui_remove_sizes_worker(void *userdata) {
    PlayerUiRemoveSizes *job = (PlayerUiRemoveSizes *)userdata;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    const char *hold = getenv("NK_UI_TEST_REMOVE_MEASURE_HOLD_MS");
    /* A time, or "shown": until the dialog is there, however long a busy computer takes to draw it. A
       launcher that waits for the sizes before it draws gets them after 15 s, and the test says so. */
    const bool shown = hold && strcmp(hold, "shown") == 0;
    const uint64_t held_until = SDL_GetTicks() + (shown ? 15000u : hold ? strtoul(hold, NULL, 10) : 0u);
    while (SDL_GetTicks() < held_until && !(shown && SDL_GetAtomicInt(&job->shown)) &&
           !SDL_GetAtomicInt(&job->cancel)) SDL_Delay(1u);
#endif
    (void)player_app_measure_game_removal(job->app, job->index, &job->plan,
                                          player_ui_remove_sizes_stopped, job);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

/* Ends the worker. Bounded: it asks at every file. */
static void player_ui_remove_sizes_end(PlayerUiNk *player) {
    PlayerUiRemoveSizes *job = player->remove_sizes;
    if (job == NULL) return;
    SDL_SetAtomicInt(&job->cancel, 1);
    SDL_WaitThread(job->thread, NULL);
    free(job->app);
    free(job);
    player->remove_sizes = NULL;
}

/* The plan's kinds as the dialog's rows. */
static void player_ui_remove_rows(PlayerUiNk *player) {
    static const char *const labels[PLAYER_REMOVAL_KIND_COUNT] = {
        NK_UI_STR(ADAPTER_REMOVE_BUILT_PACKAGE), NK_UI_STR(ADAPTER_REMOVE_BUILD_CACHE),
        NK_UI_STR(ADAPTER_REMOVE_COPIED_DISC_FILES), NK_UI_STR(ADAPTER_REMOVE_TEXTURE_PACK)
    };
    player->remove_item_count = 0u;
    for (int kind = 0; kind < PLAYER_REMOVAL_KIND_COUNT; ++kind) {
        if (!player->remove_plan.kind_present[kind] ||
            player->remove_item_count >= PLAYER_UI_REMOVE_ITEM_CAP) {
            continue;
        }
        player->remove_items[player->remove_item_count].label = labels[kind];
        player->remove_items[player->remove_item_count].bytes =
            player->remove_plan.kind_bytes[kind];
        ++player->remove_item_count;
    }
}

/* Takes the sizes once the worker has them. */
static void player_ui_remove_sizes_poll(PlayerUiNk *player) {
    PlayerUiRemoveSizes *job = player->remove_sizes;
    if (job == NULL || !SDL_GetAtomicInt(&job->done)) return;
    player->remove_plan = job->plan;
    player->remove_sized = true;
    player_ui_remove_rows(player);
    player_ui_remove_sizes_end(player);
}

/* Opens the Remove from library dialog for a title, listing what Nakagawa
   built for it as it is on disk now. A worker adds the sizes. */
static bool player_ui_open_remove(PlayerUiNk *player, const PlayerApp *app, int index) {
    PlayerUiRemoveSizes *job;
    player_ui_remove_sizes_end(player);
    if (!player_app_list_game_removal(app, index, &player->remove_plan)) return false;
    player->remove_sized = false;
    job = (PlayerUiRemoveSizes *)calloc(1u, sizeof(*job));
    if (job != NULL) {
        job->app = player_app_worker_copy(app);
        job->index = index;
        job->plan = player->remove_plan;
        if (job->app != NULL && !player_ui_test_fail_remove_thread_create()) {
            job->thread = SDL_CreateThread(player_ui_remove_sizes_worker, NULL, job);
        }
    }
    if (job != NULL && job->thread != NULL) {
        player->remove_sizes = job;
    } else {
        if (job != NULL) free(job->app);
        free(job);
    }
    player_ui_remove_rows(player);
    player->remove_delete_saves = false;
    player->remove_delete_disc_copy = false;
    player->remove_focus_pending = true;
    player->remove_no_backup = PLAYER_NO_BACKUP_NONE;
    return true;
}

/* The removal ran and its saves could not be backed up (#5807): its game's page and dialog
   again, as they were, with the question over the dialog. */
static void player_ui_ask_no_backup(PlayerUiNk *player, PlayerApp *app) {
    const PlayerRemoveAsk ask = app->remove_ask;
    const int index = player_app_resolve_game(app, &ask.game);
    memset(&app->remove_ask, 0, sizeof(app->remove_ask));
    if (index < 0 || !player_ui_open_remove(player, app, index)) return;
    player->remove_delete_saves = (ask.also & PLAYER_REMOVE_ALSO_SAVES) != 0u;
    player->remove_delete_disc_copy = (ask.also & PLAYER_REMOVE_ALSO_DISC_COPY) != 0u;
    player->remove_no_backup = ask.why;
    app->selected_game_index = index;
    player->title_game = ask.game;
    player->game_page = PLAYER_UI_GAME_HOME;
    (void)nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_TITLE);
    nk_ui_router_set_focus(player->router, PLAYER_UI_ID_TITLE_REMOVE);
    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_REMOVE);
}

/* Saves (#1883). The dialog reads the save folder and the backups when it
   opens and after each action, never every frame. */
static void player_ui_saves_bytes(char *out, size_t cap, uint64_t bytes) {
    if (bytes < 1024u) {
        (void)snprintf(out, cap, NK_UI_STR(ADAPTER_SIZE_BYTES), (unsigned)bytes);
    } else if (bytes < 1024u * 1024u) {
        (void)snprintf(out, cap, NK_UI_STR(ADAPTER_SIZE_KB), (double)bytes / 1024.0);
    } else if (bytes < 1024ull * 1024u * 1024u) {
        (void)snprintf(out, cap, NK_UI_STR(ADAPTER_SIZE_MB), (double)bytes / (1024.0 * 1024.0));
    } else {
        (void)snprintf(out, cap, NK_UI_STR(ADAPTER_SIZE_GB), (double)bytes / (1024.0 * 1024.0 * 1024.0));
    }
}

static bool player_copy_progress(void *ctx, uint64_t done, uint64_t total) {
    PlayerCopyJob *job = ctx;
    if (total) {
        int percent = (int)(100.0 * done / total);
        if (percent != SDL_GetAtomicInt(&job->percent)) SDL_SetAtomicInt(&job->percent, percent);
    }
    return !SDL_GetAtomicInt(&job->cancel);
}

static int SDLCALL player_copy_worker(void *ctx) {
    PlayerCopyJob *job = ctx;
    PlayerSavesWatch watch = {.step = player_copy_progress, .context = job};
    if (job->app) {
        job->image_bytes = nk_platform_get_file_size(job->path);
        job->measured = player_copy_save_size(job->app, job->index, &watch, &job->bytes);
    } else {
        (void)player_copy_sha256(job->path, job->digest, &watch);
    }
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

static bool player_copy_start(PlayerCopyPage *page, const PlayerApp *app, int index) {
    PlayerCopyJob *job = calloc(1, sizeof(*job));
    if (!job) return false;
    job->index = index;
    if (app) job->app = player_app_worker_copy(app);
    memcpy(job->path, page->path, sizeof(job->path));
    if (!app || job->app) job->thread = SDL_CreateThread(player_copy_worker, NULL, job);
    if (!job->thread) {
        free(job->app);
        free(job);
        return false;
    }
    page->job = job;
    return true;
}

/* Back cancels the work. Only collect it once it has stopped, and never
 * show the result on a later visit or another copy's page. */
static void player_copy_poll(PlayerCopyPage *page, bool showing) {
    PlayerCopyJob *job = page->job;
    if (!showing) {
        page->open = false;
        if (job) SDL_SetAtomicInt(&job->cancel, 1);
    }
    if (!job || !SDL_GetAtomicInt(&job->done)) return;
    if (!SDL_GetAtomicInt(&job->cancel)) {
        if (job->app) {
            if (job->image_bytes >= 0)
                player_ui_saves_bytes(page->image_size, sizeof(page->image_size), job->image_bytes);
            if (job->measured) player_ui_saves_bytes(page->save_size, sizeof(page->save_size), job->bytes);
        } else if (*job->digest) {
            memcpy(page->hash, job->digest, sizeof(page->hash));
        } else {
            page->note = NK_UI_STR(INPUT_FILES_UNREADABLE);
        }
    }
    player_copy_end(page);
}

static void player_copy_model(PlayerCopyPage *page, const PlayerApp *app, int index,
                              PlayerUiTitleModel *model) {
    const GameRecord *game = &app->games[index];
    uint64_t now = SDL_GetTicks();
    const char *path = *game->source_image_path ? game->source_image_path : game->iso_path;
    if (strcmp(page->game.iso_path, game->iso_path) || strcmp(page->game.disc_id, game->disc_id) ||
        strcmp(page->path, path) || strcmp(page->sha1, game->content_sha1)) {
        player_copy_poll(page, false);
        snprintf(page->path, sizeof(page->path), "%s", path);
        memcpy(page->sha1, game->content_sha1, sizeof(page->sha1));
        page->game = player_game_identity(game);
        page->next_read = 0;
    }
    if (!page->next_read || page->running != app->is_game_running ||
        strcmp(page->last_played, game->last_played) || (app->is_game_running && now >= page->next_read)) {
        memcpy(page->last_played, game->last_played, sizeof(page->last_played));
        page->unread = !player_game_play_time(game, false, &page->played);
        page->next_read = now + 30000;
        page->running = app->is_game_running;
    }
    model->played_ms = page->played;
    if (model->page != PLAYER_UI_GAME_COPY || (!page->open && page->job)) return;
    if (!page->open) {
        page->open = true;
        page->confirm = false;
        page->note = NULL;
        page->hash[0] = page->save_size[0] = page->image_size[0] = 0;
        (void)player_copy_start(page, app, index);
    }
    const PlayerRuntimePackageCacheEntry *entry = &app->runtime_package_cache[index];
    if (player_runtime_package_cache_entry_is_for(entry, game) && entry->status_valid &&
        entry->status == NK_RUNTIME_PACKAGE_OK)
        model->built_with = entry->built_with;
    model->time_locked = app->is_game_running || app->launch_pending;
    model->confirm_time = page->confirm;
    model->image_path = player_game_added_image(game);
    model->measuring = page->job && page->job->app;
    model->image_size = model->measuring ? NK_UI_STR(REMOVE_MEASURING) : page->image_size;
    model->save_size = model->measuring ? NK_UI_STR(REMOVE_MEASURING) : page->save_size;
    model->copy_note = page->note ? page->note : page->unread ? NK_UI_STR(GAME_TIME_UNREAD) : NULL;
    model->sha256 = *page->hash ? page->hash : NULL;
    model->hashing = page->job && !page->job->app;
    if (model->hashing) model->hash_percent = SDL_GetAtomicInt(&page->job->percent);
}

static void player_copy_action(PlayerCopyPage *page, const GameRecord *game, PlayerUiAction *action) {
    switch (action->kind) {
        case PLAYER_UI_ACTION_GAME_HASH:
            page->note = player_copy_start(page, NULL, 0) ? NULL : NK_UI_STR(INPUT_FILES_UNREADABLE);
            break;
        case PLAYER_UI_ACTION_GAME_CANCEL_HASH:
            SDL_SetAtomicInt(&page->job->cancel, 1);
            break;
        case PLAYER_UI_ACTION_GAME_COPY_HASH:
            page->note = SDL_SetClipboardText(page->hash) ? NK_UI_STR(GAME_COPIED) :
                         NK_UI_STR(WIZARD_DISC_BADGE_COPY_FAILED);
            break;
        case PLAYER_UI_ACTION_GAME_RESET_TIME:
            if (!page->confirm) {
                page->confirm = true;
                action->kind = PLAYER_UI_ACTION_NONE;
                return;
            }
            if (!player_game_play_time(game, true, &page->played)) {
                page->note = NK_UI_STR(GAME_TIME_FAILED);
                page->next_read = 0;
            }
            break;
        default: return;
    }
    page->confirm = false;
    action->kind = PLAYER_UI_ACTION_NONE;
}

/* Why the game's saves are not listed: the page says the sentence, the log keeps its code. */
static void player_ui_saves_problem(PlayerUiNk *player, const char *problem) {
    char code[48];
    (void)snprintf(player->saves_units_problem, sizeof(player->saves_units_problem), "%s",
                   player_saves_error_split(problem, code, sizeof(code)));
    fprintf(stderr, "[PLAYER] The Saves page could not list the saves: %s\n", problem);
}

/* Whether a worker copies saves of the Saves page's game: the card shows that and nothing else. */
static bool player_ui_saves_working(const PlayerUiNk *player, const PlayerApp *app) {
    const PlayerUiSavesJob *job = player->saves_job;
    const int index = job ? player_app_resolve_game(app, &player->title_game) : -1;
    return index >= 0 && strcmp(app->games[index].disc_id,
                                job->bring_in ? job->bringing.disc_id : job->saves.disc_id) == 0;
}

/* The page offers nothing to bring in until a look has an answer again. */
static void player_ui_saves_look_forget(PlayerUiNk *player) {
    memset(&player->saves_look, 0, sizeof(player->saves_look));
    player->saves_look_known = false;
    player->saves_look_disc[0] = '\0';
    player->saves_bring_in_problem[0] = '\0';
    player->saves_bring_in_question[0] = '\0';
    player->saves_bring_in_note[0] = '\0';
}

static void player_ui_saves_look_keep(PlayerUiNk *player, const char *disc_id,
                                      const NkMemstickBringLook *found) {
    const NkMemstickCollisionResult result = found->result;
    player_ui_saves_look_forget(player);
    player->saves_look = *found;
    player->saves_look_known = true;
    (void)snprintf(player->saves_look_disc, sizeof(player->saves_look_disc), "%s", disc_id);
    if (found->offer.name[0])
        player_app_bring_in_words(found, player->saves_bring_in_question,
                                  sizeof(player->saves_bring_in_question),
                                  player->saves_bring_in_note,
                                  sizeof(player->saves_bring_in_note));
    if (result != NK_MEMSTICK_COLLISION_COPIED && result != NK_MEMSTICK_COLLISION_LAYOUT_BLOCKED &&
        result != NK_MEMSTICK_COLLISION_INVALID) {
        player_bring_in_problem(nk_platform_host_kind(), result, true,
                                player->saves_bring_in_problem,
                                sizeof(player->saves_bring_in_problem));
        fprintf(stderr, "SAVES_BRING_IN_CHECK %s\n", nk_memstick_bring_in_result_code(result));
    }
}

/* The shared stick's room (#5716), in words; NULL when there is no such stick. */
static void player_ui_saves_room_fill(PlayerUiNk *player, const PlayerStickUsage *usage) {
    char used[24], size[24], room[24];
    char *low = player->saves_stick_low;
    const size_t cap = sizeof(player->saves_stick_low);
    player->saves_stick_usage[0] = '\0';
    low[0] = '\0';
    if (!usage) return;
    if (!usage->readable) {
        (void)snprintf(player->saves_stick_usage, sizeof(player->saves_stick_usage), "%s",
                       NK_UI_STR(REMOVE_SAVES_STICK_UNREADABLE));
        return;
    }
    player_ui_saves_bytes(used, sizeof(used), usage->used);
    player_ui_saves_bytes(size, sizeof(size), usage->size);
    (void)snprintf(player->saves_stick_usage, sizeof(player->saves_stick_usage),
                   NK_UI_STR(REMOVE_SAVES_STICK_USAGE_FORMAT), used, size);
    if (!usage->low) return;
    player_ui_saves_bytes(room, sizeof(room), usage->free_bytes);
    player_saves_room_text(nk_platform_host_kind(),
                           usage->drive_limits ? PLAYER_SAVES_TEXT_DRIVE_LOW
                                              : PLAYER_SAVES_TEXT_STICK_LOW, room, low, cap);
    for (size_t i = 0u; i < usage->largest_count; ++i) {
        size_t at = strlen(low);
        player_ui_saves_bytes(size, sizeof(size), usage->largest[i].bytes);
        (void)snprintf(low + at, cap - at, NK_UI_STR(REMOVE_SAVES_STICK_LARGEST_ITEM_FORMAT),
                       i == 0u ? NK_UI_STR(REMOVE_SAVES_STICK_LARGEST) : ", ",
                       usage->largest[i].path, size);
    }
    if (usage->largest_count > 0u) {
        size_t at = strlen(low);
        (void)snprintf(low + at, cap - at, ".");
    }
}

/* The backups of the page shown, in words. */
static void player_ui_saves_rows_fill(PlayerUiNk *player) {
    static const char *const kinds[PLAYER_SAVE_BACKUP_KIND_COUNT] = {
        NK_UI_STR(ADAPTER_SAVES_BACKUP_REGULAR), NK_UI_STR(ADAPTER_SAVES_BACKUP_BEFORE_RESTORE),
        NK_UI_STR(ADAPTER_SAVES_BACKUP_BEFORE_ADD), NK_UI_STR(ADAPTER_SAVES_BACKUP_BEFORE_REMOVE),
        NK_UI_STR(ADAPTER_SAVES_BACKUP_BEFORE_LAUNCH)
    };
    if (player->saves_first >= player->saves_list_count) player->saves_first = 0u;
    for (size_t row = 0u; row < PLAYER_UI_SAVES_ROW_CAP; ++row) {
        size_t at = player->saves_first + row;
        const PlayerSaveBackup *backup;
        const char *st;
        char size[24];
        if (at >= player->saves_list_count) break;
        backup = &player->saves_list[at];
        st = backup->stamp;
        char stamp[24];
        snprintf(stamp, sizeof(stamp), "%.4s-%.2s-%.2s %.2s:%.2s", st, st + 4, st + 6, st + 9, st + 11);
        if (!scr_local_date(player->ui, stamp, player->saves_when[row], sizeof(player->saves_when[row]), st + 13))
            snprintf(player->saves_when[row], sizeof(player->saves_when[row]), "%s", NK_UI_STR(DATE_UNKNOWN));
        if (backup->sequence > 1u) {
            size_t used = strlen(player->saves_when[row]);
            (void)snprintf(player->saves_when[row] + used,
                           sizeof(player->saves_when[row]) - used, " (%u)", backup->sequence);
        }
        player_ui_saves_bytes(size, sizeof(size), backup->bytes);
        (void)snprintf(player->saves_detail[row], sizeof(player->saves_detail[row]),
                       NK_UI_STR(ADAPTER_SAVES_BACKUP_DETAIL),
                       (unsigned)backup->kind < PLAYER_SAVE_BACKUP_KIND_COUNT
                           ? kinds[backup->kind] : NK_UI_STR(ADAPTER_SAVES_BACKUP_REGULAR),
                       size);
        player->saves_rows[row].when = player->saves_when[row];
        player->saves_rows[row].detail = player->saves_detail[row];
    }
}

/* What the worker read becomes what the page says. */
static void player_ui_saves_fill(PlayerUiNk *player, const PlayerSavesPage *page) {
    char folder[NK_MAX_PATH];
    const PlayerSaveUnit *units = page->units;
    const PlayerSaveUnitSummary *summary = &page->summary;
    const size_t listed = page->unit_count;
    player->saves_listed = true;
    player->saves_has = false;
    player->saves_part_unread = false;
    player->saves_bytes = 0u;
    player->saves_unit_count = 0u;
    player->saves_units_more = 0u;
    player->saves_units_note[0] = '\0';
    player->saves_unsure = false;
    player->saves_units_problem[0] = '\0';
    player->saves_kept_count = 0u;
    player->saves_kept_more = 0u;
    player->saves_refused_count = 0u;
    player->saves_refused_more = 0u;
    /* A READY shared stick (#2744): the game's saves are its units there. */
    player->saves_place = summary->place;
    player->saves_part_missing = summary->record_missing || summary->stick_missing;
    if (summary->place == PLAYER_SAVES_SHARED_STICK) {
        for (size_t i = 0u; i < listed; ++i) {
            char size[24];
            if (units[i].unread) snprintf(size, sizeof(size), "—");
            else player_ui_saves_bytes(size, sizeof(size), units[i].bytes);
            char *text = player->saves_unit_text[i];
            size_t cap = sizeof(player->saves_unit_text[i]);
            int written = snprintf(text, cap, NK_UI_STR(REMOVE_SAVES_UNIT_FORMAT), units[i].path,
                                   size, units[i].shared ? NK_UI_STR(REMOVE_SAVES_UNIT_SHARED) : "");
            /* A stick path longer than the row is cut, and says so with "...". */
            if (written < 0) {
                text[0] = '\0';
            } else if ((size_t)written >= cap && cap > 4u) {
                memcpy(text + cap - 4u, "...", 4u);
            }
            player->saves_units[i] = player->saves_unit_text[i];
        }
        player->saves_unit_count = listed;
        player->saves_units_more = summary->unit_count > listed ? summary->unit_count - listed : 0u;
        player->saves_unsure = summary->unsure_count > 0u;
        if (player->saves_unsure) {
            (void)snprintf(player->saves_units_note, sizeof(player->saves_units_note),
                           NK_UI_STR(REMOVE_SAVES_UNSURE_FORMAT),
                           (unsigned long)summary->unsure_count);
        } else if (summary->unclaimed_count > 0u) {
            player_saves_unclaimed_text((unsigned long)summary->unclaimed_count,
                                        player->saves_units_note, sizeof(player->saves_units_note));
        }
        if (summary->left_out_own) {
            (void)snprintf(player->saves_units_problem, sizeof(player->saves_units_problem),
                           NK_UI_STR(ADAPTER_SAVES_LEFT_OUT_OWN_FORMAT), summary->left_out);
        } else if (summary->left_out_count > 0u) {
            size_t used = strlen(player->saves_units_note);
            char *at = player->saves_units_note + used;
            size_t room = sizeof(player->saves_units_note) - used;
            if (summary->left_out_count == 1u) {
                (void)snprintf(at, room, NK_UI_STR(REMOVE_SAVES_LEFT_OUT_FORMAT), used ? " " : "",
                               summary->left_out);
            } else {
                (void)snprintf(at, room, NK_UI_STR(REMOVE_SAVES_LEFT_OUT_MORE_FORMAT),
                               used ? " " : "", summary->left_out,
                               (unsigned long)(summary->left_out_count - 1u));
            }
        }
        if (summary->problem[0] != '\0') player_ui_saves_problem(player, summary->problem);
        if (summary->unit_count > 0u) {
            player->saves_has = true;
            player->saves_bytes = summary->bytes;
        }
        player->saves_part_unread = summary->part_unread || summary->problem[0] != '\0';
    } else if (summary->place == PLAYER_SAVES_REFUSED) {
        player->saves_part_unread = true;
        if (summary->problem_kind != PLAYER_SAVE_UNITS_PROBLEM_OTHER &&
            summary->recovery_path[0] != '\0') {
            const char *format = NK_UI_STR(REMOVE_SAVES_RECOVERY_UNKNOWN_FORMAT);
            if (summary->problem_kind == PLAYER_SAVE_UNITS_RECOVERY_OLD)
                format = NK_UI_STR(REMOVE_SAVES_RECOVERY_OLD_FORMAT);
            else if (summary->problem_kind == PLAYER_SAVE_UNITS_RECOVERY_SHARED)
                format = NK_UI_STR(REMOVE_SAVES_RECOVERY_SHARED_FORMAT);
            (void)snprintf(player->saves_units_problem, sizeof(player->saves_units_problem),
                           format, summary->recovery_path);
        } else if (player->saves_part_missing &&
                   nk_platform_get_path(NK_PATH_SAVES, folder, sizeof(folder))) {
            (void)snprintf(player->saves_units_problem, sizeof(player->saves_units_problem),
                           summary->stick_missing ? NK_UI_STR(REMOVE_SAVES_STICK_MISSING_FORMAT)
                                                  : NK_UI_STR(REMOVE_SAVES_RECORD_MISSING_FORMAT),
                           folder);
        } else {
            player_ui_saves_problem(player, summary->problem);
        }
    } else {
        /* Back up stays on for a folder that was not read whole: it names the save it can't read. */
        player->saves_part_unread = page->old_part_unread;
        player->saves_has = page->old_bytes > 0u || page->old_part_unread;
        player->saves_bytes = page->old_bytes;
    }
    /* The game's kept copies, and the saves its last run could not use (#4850). */
    player->saves_kept_count = page->kept_count;
    player->saves_kept_more = page->kept_total - page->kept_count;
    memcpy(player->saves_kept_text, page->kept, sizeof(player->saves_kept_text));
    for (size_t i = 0u; i < page->kept_count; ++i) player->saves_kept[i] = player->saves_kept_text[i];
    player->saves_refused_count = page->refused_count;
    player->saves_refused_more = page->refused_total - page->refused_count;
    memcpy(player->saves_refused_text, page->refused, sizeof(player->saves_refused_text));
    for (size_t i = 0u; i < page->refused_count; ++i)
        player->saves_refused[i] = player->saves_refused_text[i];
    memcpy(player->saves_list, page->backups, sizeof(player->saves_list));
    player->saves_list_count = page->backup_count;
    player->saves_total = page->backup_total;
    player->saves_backups_unread = page->backups_unread;
    player_ui_saves_rows_fill(player);
}

static size_t player_ui_saves_page_rows(const PlayerUiNk *player) {
    size_t rows;
    if (player->saves_first >= player->saves_list_count) return 0u;
    rows = player->saves_list_count - player->saves_first;
    return rows > PLAYER_UI_SAVES_ROW_CAP ? PLAYER_UI_SAVES_ROW_CAP : rows;
}

static void player_ui_saves_status(PlayerUiNk *player, PlayerUiNoteKind kind, const char *text) {
    (void)snprintf(player->saves_status, sizeof(player->saves_status), "%s", text);
    player->saves_status_kind = kind;
    player->saves_status_now[0] = '\0';
}

/* The page knows nothing of the saves until its list is read. */
static void player_ui_saves_list_forget(PlayerUiNk *player) {
    player->saves_listed = false;
    player->saves_has = false;
    player->saves_part_unread = false;
    player->saves_bytes = 0u;
    player->saves_place = PLAYER_SAVES_OLD_FOLDER;
    player->saves_part_missing = false;
    player->saves_read_blocked = false;
    player->saves_unsure = false;
    player->saves_unit_count = player->saves_units_more = 0u;
    player->saves_units_note[0] = '\0';
    player->saves_stick_usage[0] = player->saves_stick_low[0] = '\0';
    player->saves_units_problem[0] = '\0';
    player->saves_kept_count = player->saves_kept_more = 0u;
    player->saves_refused_count = player->saves_refused_more = 0u;
    player->saves_list_count = player->saves_total = 0u;
    player->saves_backups_unread = false;
}

static NkUiId player_ui_saves_initial_focus(const PlayerUiNk *player) {
    if (player->saves_part_missing || !player->saves_listed) return PLAYER_UI_ID_SAVES_BACK;
    if (player->saves_look.offer.name[0]) return PLAYER_UI_ID_SAVES_BRING_IN;
    return player->saves_has ? PLAYER_UI_ID_SAVES_BACK_UP : PLAYER_UI_ID_SAVES_ADD;
}

/* Add to Steam (#2152): finds Steam, its accounts and the shortcut; writes nothing. */
static void player_ui_open_steam(PlayerUiNk *player, const PlayerApp *app, int index) {
    PlayerSteamPlan *plan = &player->steam_plan;
    const char *base;
    size_t length;
    player->steam_chosen = 0u;
    player->steam_status[0] = '\0';
    player->steam_status_kind = PLAYER_UI_NOTE_NEUTRAL;
    player->steam_blocked[0] = '\0';
    (void)player_app_plan_steam_shortcut(app, index, NULL, NULL, plan);
    if (!plan->ready) {
        (void)player_steam_outcome_text(plan, player->steam_blocked,
                                        sizeof(player->steam_blocked));
    }
    for (size_t i = 0u; i < plan->account_count && i < PLAYER_UI_STEAM_ACCOUNT_CAP; ++i) {
        if (plan->account_names[i][0] != '\0') {
            (void)snprintf(player->steam_account_labels[i],
                           sizeof(player->steam_account_labels[i]), "%s",
                           plan->account_names[i]);
        } else {
            (void)snprintf(player->steam_account_labels[i],
                           sizeof(player->steam_account_labels[i]), NK_UI_STR(ADAPTER_STEAM_ACCOUNT_FALLBACK),
                           plan->accounts[i].id);
        }
        player->steam_accounts[i] = player->steam_account_labels[i];
    }
    /* The program's file name and the launch options: what Steam starts. */
    length = strlen(plan->exe);
    while (length > 0u && !nk_platform_is_path_separator(plan->exe[length - 1u])) length--;
    base = plan->exe + length;
    {
        char options[PLAYER_STEAM_OPTIONS_MAX];
        (void)player_display_text(plan->launch_options, options, sizeof(options));
        (void)snprintf(player->steam_command, sizeof(player->steam_command), "%s %s",
                       base[0] != '\0' ? base : "nakagawa_player", options);
    }
    player->steam_focus = plan->ready ? PLAYER_UI_ID_STEAM_ADD : PLAYER_UI_ID_STEAM_BACK;
}

/* One Add to Steam dialog control: choose an account, or write the shortcut. */
static void player_ui_steam_op(PlayerUiNk *player, PlayerApp *app, unsigned op) {
    PlayerSteamPlan *plan = &player->steam_plan;
    if (!plan->ready) return;
    if (op >= PLAYER_UI_STEAM_ACCOUNT_BASE) {
        size_t row = (size_t)(op - PLAYER_UI_STEAM_ACCOUNT_BASE);
        if (row < plan->account_count) {
            player->steam_chosen = row;
            player->steam_status[0] = '\0';
            player->steam_focus = (NkUiId)(PLAYER_UI_ID_STEAM_ACCOUNT_BASE + (NkUiId)row);
        }
    } else if (op == PLAYER_UI_STEAM_FIND_ART) {
        nk_steam_art_page_open(&app->steam_art, plan->app_name, plan->disc_id);
        /* Said at once, not after a press: what is missing. */
        if (!app->settings.steam_artwork) app->steam_art.status = NK_STEAM_ART_OFF;
        else if (app->steam_art_key_chars == 0u) app->steam_art.status = NK_STEAM_ART_NO_KEY;
        player->steam_art_ask = false;
        player->steam_art_note[0] = '\0';
        player->steam_art_screen = 0u;
        nk_ui_router_set_focus(player->router, PLAYER_UI_ID_STEAM_FIND_ART);
        (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_STEAM_ART);
    } else if (op == PLAYER_UI_STEAM_ADD) {
        char stamp[24];
        PlayerSteamOutcome outcome;
        player_app_save_stamp_now(stamp, sizeof(stamp));
        outcome = player_steam_add(plan, player->steam_chosen, NULL, stamp);
        (void)player_steam_outcome_text(plan, player->steam_status,
                                        sizeof(player->steam_status));
        player->steam_status_kind =
            outcome == PLAYER_STEAM_ADDED || outcome == PLAYER_STEAM_UPDATED
                ? PLAYER_UI_NOTE_DONE
                : outcome == PLAYER_STEAM_ALREADY ? PLAYER_UI_NOTE_NEUTRAL
                                                  : PLAYER_UI_NOTE_WARNING;
        player->steam_focus = player_steam_outcome_ok(outcome) ? PLAYER_UI_ID_STEAM_BACK
                                                               : PLAYER_UI_ID_STEAM_ADD;
    }
}

static void player_ui_steam_text_open(PlayerUiNk *player, const char *text);

/* One Find artwork control (#2810). What asks SteamGridDB only marks the page; main.c's worker
   makes the request. A picture is written here, as Add to Steam's shortcut is. */
static void player_ui_steam_art_op(PlayerUiNk *player, PlayerApp *app, unsigned op) {
    NkSteamArtPage *page = &app->steam_art;
    player->steam_art_note[0] = '\0';
    if ((op == PLAYER_UI_STEAM_ART_SEARCH || op >= PLAYER_UI_STEAM_ART_GAME_BASE) && nk_offline()) {
        /* These ask SteamGridDB. */
        snprintf(player->steam_art_note, sizeof(player->steam_art_note), "%s",
                 NK_UI_STR(SHARED_OFFLINE_REASON));
        player->steam_art_note_kind = PLAYER_UI_NOTE_WARNING;
        return;
    }
    if (op >= PLAYER_UI_STEAM_ART_PICTURE_BASE) {
        nk_steam_art_page_pick_picture(page, op - PLAYER_UI_STEAM_ART_PICTURE_BASE);
    } else if (op >= PLAYER_UI_STEAM_ART_GAME_BASE) {
        nk_steam_art_page_pick_game(page, op - PLAYER_UI_STEAM_ART_GAME_BASE);
    } else if (op >= PLAYER_UI_STEAM_ART_KIND_BASE) {
        nk_steam_art_page_set_slot(page,
                                   player_ui_steam_art_kind(op - PLAYER_UI_STEAM_ART_KIND_BASE));
    } else if (op == PLAYER_UI_STEAM_ART_EDIT_TEXT) {
        player_ui_steam_text_open(player, page->text);
    } else if (op == PLAYER_UI_STEAM_ART_USE_TITLE) {
        nk_steam_art_page_set_text(page, page->title);
    } else if (op == PLAYER_UI_STEAM_ART_USE_DISC_ID) {
        nk_steam_art_page_set_text(page, page->disc_id);
    } else if (op == PLAYER_UI_STEAM_ART_SEARCH) {
        nk_steam_art_page_search(page);
    } else if (op == PLAYER_UI_STEAM_ART_KEEP) {
        player->steam_art_ask = false;
    } else if ((op == PLAYER_UI_STEAM_ART_USE_PICTURE ||
                (op == PLAYER_UI_STEAM_ART_REPLACE && player->steam_art_ask)) &&
               page->stage == NK_STEAM_ART_STAGE_PICTURE && page->png != NULL) {
        const PlayerSteamPictureResult saved = player_steam_save_picture(
            &player->steam_plan, player->steam_chosen, page->slot, page->png, page->png_size,
            op == PLAYER_UI_STEAM_ART_REPLACE, NULL, player->steam_art_note,
            sizeof(player->steam_art_note));
        player->steam_art_ask = saved == PLAYER_STEAM_PICTURE_ASK;
        player->steam_art_note_kind = saved == PLAYER_STEAM_PICTURE_SAVED ? PLAYER_UI_NOTE_DONE
                                                                         : PLAYER_UI_NOTE_WARNING;
        player_dev_log_add(app, "steam", "artwork slot %u: %s", (unsigned)page->slot,
                           saved == PLAYER_STEAM_PICTURE_SAVED ? "saved"
                           : saved == PLAYER_STEAM_PICTURE_ASK ? "a picture is there, asked"
                                                               : "not saved");
    }
}

/* Build for Android (#3956): what the dialog shows for this game now
   (player_app_android_export_state_for: another game's or image's export shows as nothing
   built yet). */
static PlayerUiAndroidStage player_ui_android_stage(const PlayerApp *app, int index) {
    switch (player_app_android_export_state_for(app, index)) {
    case PLAYER_ANDROID_EXPORT_BUILDING: return PLAYER_UI_ANDROID_BUILDING;
    case PLAYER_ANDROID_EXPORT_READY: return PLAYER_UI_ANDROID_READY;
    case PLAYER_ANDROID_EXPORT_FAILED: return PLAYER_UI_ANDROID_FAILED;
    case PLAYER_ANDROID_EXPORT_NDK_MISSING: return PLAYER_UI_ANDROID_NDK_MISSING;
    case PLAYER_ANDROID_EXPORT_IDLE:
    default: return PLAYER_UI_ANDROID_CHOOSE;
    }
}

static void player_ui_open_android(PlayerUiNk *player, const PlayerApp *app) {
    player->android_shown = (PlayerAndroidExportState)-1;
    player->android_more = false;
    player->android_focus = app->android_export.apk_path[0] ? PLAYER_UI_ID_ANDROID_BUILD
                                                            : PLAYER_UI_ID_ANDROID_CHOOSE;
}

/* One Build for Android control. Leaving the NDK screen is handled by the route. */
static void player_ui_android_op(PlayerUiNk *player, PlayerApp *app, int index, unsigned op) {
    PlayerAndroidExport *export_state = &app->android_export;
    switch ((PlayerUiAndroidOp)op) {
    case PLAYER_UI_ANDROID_OP_CHOOSE_APK:
        /* Another build doesn't use this choice, so only the game's own turns the button off. */
        export_state->request_apk_picker = true;
        break;
    case PLAYER_UI_ANDROID_OP_BUILD:
    case PLAYER_UI_ANDROID_OP_CHECK_AGAIN:
        if (player_app_start_android_export(app, index)) {
            player->android_focus = PLAYER_UI_ID_ANDROID_BACK;
        }
        break;
    case PLAYER_UI_ANDROID_OP_STOP:
        if (player_app_build_session_is_android_export(app) && app->build_session.is_building) {
            player_app_cancel_package_build(app);
        }
        break;
    case PLAYER_UI_ANDROID_OP_OPEN_FOLDER:
        if (export_state->folder[0]) {
            (void)player_app_request_open_folder(app, export_state->folder);
        }
        break;
    case PLAYER_UI_ANDROID_OP_MORE:
        player->android_more = !player->android_more;
        break;
    case PLAYER_UI_ANDROID_OP_NONE:
    default:
        break;
    }
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
void player_ui_test_hold_worker(const char *name, SDL_AtomicInt *cancel);   /* player_ui_test.c */

/* NK_UI_TEST_SAVES_LIST_HOLD_MS, a slow drive: a time, "until-release", or for a list that is read again
   alone "again-until-release" or "question". */
static bool player_ui_saves_list_hold_is(const char *word) {
    const char *hold = getenv("NK_UI_TEST_SAVES_LIST_HOLD_MS");
    return hold != NULL && strcmp(hold, word) == 0;
}

/* "question" in place of a time: a list that is read again comes while a question is up, however slow the
   frames are. Leaving the page ends the hold too, so a script that asks nothing doesn't hang. */
static void player_ui_saves_list_hold(PlayerUiSavesReadJob *job) {
    if (!player_ui_saves_list_hold_is("question")) {
        if (job->again || !player_ui_saves_list_hold_is("again-until-release"))
            player_ui_test_hold_worker("NK_UI_TEST_SAVES_LIST_HOLD_MS", &job->cancel);
        return;
    }
    while (job->again && !SDL_GetAtomicInt(&job->question) && !SDL_GetAtomicInt(&job->cancel)) SDL_Delay(1u);
}

bool player_ui_nk_test_saves_late(const PlayerUiNk *player, bool released) {
    const PlayerUiSavesReadJob *job = player ? player->saves_read_job : NULL;
    if (released) return job || (player && player->save_copy_job);
    if (!job || !job->list || job->taken) return false;
    if (player_ui_saves_list_hold_is("again-until-release")) return !job->again;
    if (!player_ui_saves_list_hold_is("question")) return false;
    const bool asks = player->saves_ask != PLAYER_UI_SAVES_ASK_NONE;
    /* A list that is read waits for the answer. One that is not waits for the question, unless it is the first. */
    return SDL_GetAtomicInt(&((PlayerUiSavesReadJob *)job)->listed) ? !asks : asks || !job->again;
}
#endif

/* On the worker: whether to stop, asked before each entry and each block of a file. */
static bool player_ui_saves_read_step(void *context, uint64_t done, uint64_t total) {
    PlayerUiSavesReadJob *job = (PlayerUiSavesReadJob *)context;
    (void)done;
    (void)total;
    return SDL_GetAtomicInt(&job->cancel) == 0;
}

/* Wakes an idle launcher, which waits for an event, once a worker is done. */
static void player_ui_wake(void) {
    SDL_Event event;
    SDL_zero(event);
    event.type = SDL_EVENT_USER;
    event.user.code = -1;
    (void)SDL_PushEvent(&event);
}

static int SDLCALL player_ui_saves_read_worker(void *userdata) {
    PlayerUiSavesReadJob *job = (PlayerUiSavesReadJob *)userdata;
    if (job->list) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        player_ui_saves_list_hold(job);
#endif
        player_saves_page_run(&job->page);
        SDL_SetAtomicInt(&job->listed, 1);
        player_ui_wake();
    }
    if (job->look && !SDL_GetAtomicInt(&job->cancel)) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        SDL_SetAtomicInt(&job->asked, 1);
        player_ui_test_hold_worker("NK_UI_TEST_SAVES_LOOK_HOLD_MS", &job->cancel);
#endif
        player_bring_in_look_run(&job->offer);
    } else if (job->look) {
        job->offer.found.result = NK_MEMSTICK_COLLISION_STOPPED;
    }
    SDL_SetAtomicInt(&job->looked, 1);
    if (job->look) player_ui_wake();
    if (job->room && !SDL_GetAtomicInt(&job->cancel)) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        player_ui_test_hold_worker("NK_UI_TEST_SAVES_ROOM_HOLD_MS", &job->cancel);
#endif
        job->has_usage = player_app_stick_usage(&job->usage, &job->room_watch);
    }
    SDL_SetAtomicInt(&job->done, 1);
    player_ui_wake(); /* `job` may be gone by then */
    return 0;
}

/* The game of the Saves page that is open, or -1. */
static int player_ui_saves_page_game(const PlayerUiNk *player, const PlayerApp *app) {
    return nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_SAVES
               ? player_app_resolve_game(app, &player->title_game) : -1;
}

/* What is new gives the page's own choice of a focus, unless the player moved it. */
static void player_ui_saves_refocus(PlayerUiNk *player, NkUiId first) {
    if (player->saves_ask == PLAYER_UI_SAVES_ASK_NONE &&
        (player->saves_focus == first ||
         (player->saves_focus == 0u && nk_ui_focused(player->ui) == first)))
        player->saves_focus = player_ui_saves_initial_focus(player);
}

/* Takes the list the worker has read. Not while a question is up: its row would be another backup. */
static void player_ui_saves_list_take(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSavesReadJob *job = player->saves_read_job;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (job && player->saves_ask != PLAYER_UI_SAVES_ASK_NONE) {
        SDL_SetAtomicInt(&job->question, 1);
        if (job->list && !job->taken && SDL_GetAtomicInt(&job->listed) && !job->waits_reported) {
            job->waits_reported = true;
            printf("[PLAYER_UI_TEST] saves_list waits for the answer\n");
        }
    }
#endif
    if (!job || !job->list || job->taken || !SDL_GetAtomicInt(&job->listed)) return;
    const int index = player_ui_saves_page_game(player, app);
    const bool page = index >= 0 && strcmp(app->games[index].disc_id, job->page.disc_id) == 0;
    if (page && !SDL_GetAtomicInt(&job->cancel) && player->saves_ask != PLAYER_UI_SAVES_ASK_NONE) return;
    job->taken = true;
    if (!player_app_saves_page_finish(app, &job->page, index >= 0 ? app->games[index].disc_id : NULL))
        return;
    const NkUiId first = player_ui_saves_initial_focus(player);
    const bool opened = !player->saves_listed;
    player->saves_list_due = false;
    player->saves_status_now[0] = '\0'; /* the whole line is true now */
    player_ui_saves_fill(player, &job->page);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    printf("[PLAYER_UI_TEST] saves_list read\n");
#endif
    if (opened) player_ui_saves_refocus(player, first);
    player_ui_nk_request_present(player);
}

/* Starts what the page lacks. The list also while a game runs; the look in the older folder reads whole
   saves, so it leaves them alone while something writes there and while a game starts or runs. */
static void player_ui_saves_read_start(PlayerUiNk *player, PlayerApp *app) {
    const int index = player_ui_saves_page_game(player, app);
    if (player->saves_read_job || player->saves_job || player->saves_closing || index < 0) return;
    const bool blocked = player_app_saves_blocker(app, index) != NULL;
    const bool list = player->saves_list_due && !app->launch_pending;
    bool look = !player->saves_look_known && !blocked;
    const bool room = player->saves_room_due && !app->launch_pending;
    if (!list && !look && !room) return;
    PlayerUiSavesReadJob *job = (PlayerUiSavesReadJob *)calloc(1, sizeof(*job));
    if (!job) return;
    if (list) {
        if (!player_app_saves_page_begin(app, index, &job->page)) {
            free(job);
            return;
        }
        player->saves_read_blocked = blocked;
        job->page.watch.step = player_ui_saves_read_step;
        job->page.watch.context = job;
    }
    if (look && !player_app_bring_in_look_begin(app, index, &job->offer)) {
        player_ui_saves_look_keep(player, app->games[index].disc_id, &job->offer.found);
        look = false;
    }
    job->offer.watch.step = player_ui_saves_read_step;
    job->offer.watch.context = job;
    job->room_watch.step = player_ui_saves_read_step;
    job->room_watch.context = job;
    job->list = list;
    job->look = look;
    job->room = room;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    job->again = player->saves_listed;
#endif
    (void)snprintf(job->disc_id, sizeof(job->disc_id), "%s", app->games[index].disc_id);
    if (!list && !look && !room) {
        free(job);
        return;
    }
    player->saves_read_job = job;
    job->thread = SDL_CreateThread(player_ui_saves_read_worker, NULL, job);
    if (!job->thread) {
        fprintf(stderr, "[PLAYER] The Saves page has no worker (%s); reading now.\n", SDL_GetError());
        (void)player_ui_saves_read_worker(job);
    }
}

/* Takes the save to bring in, after the list, once the worker has looked for one. */
static void player_ui_saves_look_take(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSavesReadJob *job = player->saves_read_job;
    const int index = player_ui_saves_page_game(player, app);
    if (!job || !job->look || job->look_taken || !SDL_GetAtomicInt(&job->looked) ||
        (job->list && !job->taken)) return;
    job->look_taken = true;
    if (index < 0 || strcmp(app->games[index].disc_id, job->disc_id) != 0 ||
        job->offer.found.result == NK_MEMSTICK_COLLISION_STOPPED) return;
    const NkUiId first = player_ui_saves_initial_focus(player);
    player_ui_saves_look_keep(player, job->offer.disc_id, &job->offer.found);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    printf("[PLAYER_UI_TEST] saves_look found=%s\n", player->saves_look.offer.name);
#endif
    /* The offer takes the focus the page opened with, and none that was moved. */
    if (player->saves_look.offer.name[0]) player_ui_saves_refocus(player, first);
    player_ui_nk_request_present(player);
}

/* Takes the stick's room once the worker, which reads it last, is done. */
static void player_ui_saves_room_take(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSavesReadJob *job = player->saves_read_job;
    const int index = player_ui_saves_page_game(player, app);
    if (!job || !job->room || !SDL_GetAtomicInt(&job->done)) return;
    job->room = false;
    if (index < 0 || strcmp(app->games[index].disc_id, job->disc_id) != 0 ||
        SDL_GetAtomicInt(&job->cancel)) return; /* it stays due */
    player->saves_room_due = false;
    player_ui_saves_room_fill(player, job->has_usage ? &job->usage : NULL);
    player_ui_nk_request_present(player);
}

static void player_ui_saves_read_free(PlayerUiNk *player) {
    PlayerUiSavesReadJob *job = player->saves_read_job;
    if (job->thread) SDL_WaitThread(job->thread, NULL);
    if (job->list && !job->taken) (void)player_app_saves_page_finish(NULL, &job->page, NULL);
    free(job);
    player->saves_read_job = NULL;
}

static void player_ui_saves_read_stop(PlayerUiNk *player) {
    PlayerUiSavesReadJob *job = player->saves_read_job;
    if (!job) return;
    SDL_SetAtomicInt(&job->cancel, 1);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (!SDL_GetAtomicInt(&job->looked) || (job->list && !job->taken))
        printf("[PLAYER_UI_TEST] saves_look stopped\n");
#endif
    player_ui_saves_read_free(player);
}

/* The list is to be read: after the page opened, and after each thing done there. */
static void player_ui_saves_list_read(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSavesReadJob *running = player->saves_read_job;
    /* The list doesn't wait for the rest of the stick: that is read again after it. */
    if (running && SDL_GetAtomicInt(&running->looked) && (!running->list || running->taken)) {
        player_ui_saves_look_take(player, app);
        player_ui_saves_room_take(player, app);
        player_ui_saves_read_stop(player);
    }
    player->saves_list_due = true;
    player_ui_saves_read_start(player, app);
    uint64_t wait = PLAYER_UI_SAVES_LIST_WAIT_MS;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    const char *longer = getenv("NK_UI_TEST_SAVES_LIST_WAIT_MS");
    if (longer != NULL) wait = strtoul(longer, NULL, 10);
#endif
    const uint64_t start = SDL_GetTicks();
    while (player->saves_read_job && player->saves_read_job->list &&
           !SDL_GetAtomicInt(&player->saves_read_job->listed) &&
           SDL_GetTicks() - start < wait) SDL_Delay(1u);
    /* On an ordinary drive the room is there with the first frame too, and no line moves later. */
    while (player->saves_read_job && player->saves_read_job->room &&
           !SDL_GetAtomicInt(&player->saves_read_job->done) &&
           SDL_GetTicks() - start < PLAYER_UI_SAVES_LIST_WAIT_MS) SDL_Delay(1u);
    player_ui_saves_list_take(player, app);
    player_ui_saves_room_take(player, app);
}

void player_ui_nk_update_saves_look(PlayerUiNk *player, PlayerApp *app) {
    if (!player || !player->ready || !app) return;
    if (player->saves_status_now[0] != '\0' &&
        nk_ui_router_current(player->router) != PLAYER_UI_ROUTE_SAVES) {
        /* The page was left before its line was whole. */
        player_app_say_saves_in_library(app, player->saves_status);
        player->saves_status_now[0] = '\0';
        player_ui_nk_request_present(player);
    }
    PlayerUiSavesReadJob *job = player->saves_read_job;
    if (job) {
        const int index = player_ui_saves_page_game(player, app);
        const bool page = index >= 0 && strcmp(app->games[index].disc_id, job->disc_id) == 0;
        if (!page) SDL_SetAtomicInt(&job->cancel, 1);
        player_ui_saves_list_take(player, app);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (!job->asked_reported && SDL_GetAtomicInt(&job->asked)) {
            job->asked_reported = true;
            printf("[PLAYER_UI_TEST] saves_look reading\n");
        }
#endif
        player_ui_saves_look_take(player, app);
        player_ui_saves_room_take(player, app);
        if (!SDL_GetAtomicInt(&job->done) || (job->list && !job->taken)) return;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (!page) printf("[PLAYER_UI_TEST] saves_look left\n");
#endif
        player_ui_saves_read_free(player);
    }
    player_ui_saves_read_start(player, app);
}

static void player_ui_open_saves(PlayerUiNk *player, PlayerApp *app) {
    player->saves_first = 0u;
    player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    player->saves_waiting_pick = false;
    player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    player_ui_saves_look_forget(player);
    player_ui_saves_list_forget(player);
    player->saves_room_due = true;
    player->saves_focus = player_ui_saves_working(player, app)
        ? PLAYER_UI_ID_SAVES_CANCEL : player_ui_saves_initial_focus(player);
    player_ui_saves_list_read(player, app);
}

/* ---- Cheats (#2639): the title page's panel over cheat_db.h's list ---- */

static void player_ui_cheats_status(PlayerUiNk *player, PlayerUiNoteKind kind, const char *text) {
    player->cheats_status_kind = kind;
    (void)snprintf(player->cheats_status, sizeof(player->cheats_status), "%s", text);
}

static bool player_ui_contains(const char *text, const char *query);

/* Only a new list or a new query needs a scan. The names live until the next panel load. */
static void player_ui_cheats_filter(PlayerUiNk *player) {
    player->cheats_matches = 0;
    for (size_t i = 0; i < player->cheats.count; ++i) {
        NkCheatInfo info;
        if (nk_cheats_info(player->cheats.set, i, &info) &&
            player_ui_contains(info.name, player->cheats_query)) {
            player->cheats_rows[player->cheats_matches++] = (PlayerUiCheatsRow){
                info.name, info.note, info.reason, info.refused_line, info.max_bytes,
                (uint16_t)i, info.state != NK_CHEAT_OFF};
        }
    }
    nk_cheat_panel_counts(&player->cheats, &player->cheats_on, &player->cheats_refused);
}

/* Reads the list for the title as a launch would read it. The title page's count is read
   again once the panel closes, since the panel may have changed it. */
static void player_ui_open_cheats(PlayerUiNk *player, const PlayerApp *app, int index) {
    char root[NK_MAX_PATH];
    const GameRecord *game = &app->games[index];
    const char *package = player_app_package_root(app, game);
    nk_cheat_panel_close(&player->cheats);
    player->cheats_query[0] = '\0';
    player->cheats_details = 0;
    player->cheats_label_stale = true;
    player_ui_cheats_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    if (!nk_platform_get_app_data_dir(root, sizeof(root)) ||
        !nk_cheat_panel_open_for_arena(&player->cheats, root, game->disc_id,
                                       player_game_arena_size(game, package ? package : root))) {
        player_ui_cheats_status(player, PLAYER_UI_NOTE_WARNING, NK_UI_STR(ADAPTER_CHEATS_NO_FOLDER));
    }
    player_ui_cheats_filter(player);
    player->cheats_focus = PLAYER_UI_ID_CHEATS_SWITCH;
}

static void player_ui_cheats_fill(PlayerUiNk *player, const PlayerApp *app, PlayerUiCheatsModel *model) {
    const bool cheats_on = app->settings.cheats || app->cheats_session;
    const uint32_t on = player->cheats_on, refused = player->cheats_refused;
    model->switch_on = app->settings.cheats;
    model->rows = player->cheats_rows;
    model->row_count = player->cheats_matches;
    model->query = player->cheats_query;
    model->details = player->cheats_details;
    model->total = player->cheats.count;
    model->problem = player->cheats.problem;
    model->status = player->cheats_status;
    model->status_kind = player->cheats_status_kind;
    if (player->cheats.file[0] == '\0') {
        player->cheats_lead[0] = '\0';
    } else if (!player->cheats.has_file) {
        (void)player_ui_cheats_lead(player->cheats_lead, sizeof(player->cheats_lead), player->cheats.file,
                                    false, player_ui_nk_host());
    } else if (player->cheats.count == 0u) {
        (void)snprintf(player->cheats_lead, sizeof(player->cheats_lead), "%s",
                       player->cheats.problem[0] ? "" : NK_UI_STR(ADAPTER_CHEATS_EMPTY));
    } else if (player->cheats.database) {
        (void)snprintf(player->cheats_lead, sizeof(player->cheats_lead), "%s",
                       NK_UI_STR(ADAPTER_CHEATS_LEAD_DATABASE));
    } else {
        (void)player_ui_cheats_lead(player->cheats_lead, sizeof(player->cheats_lead), player->cheats.file,
                                    true, player_ui_nk_host());
    }
    model->lead = player->cheats_lead;
    model->note_kind = PLAYER_UI_NOTE_NEUTRAL;
    if (app->cheats_session && app->cheats_session_file[0]) {
        (void)snprintf(player->cheats_note, sizeof(player->cheats_note), "%s",
                       NK_UI_STR(ADAPTER_CHEATS_NOTE_SESSION_FILE));
    } else if (!cheats_on) {
        (void)snprintf(player->cheats_note, sizeof(player->cheats_note), "%s",
                       NK_UI_STR(ADAPTER_CHEATS_NOTE_OFF));
    } else if (on == 0u && refused == 0u) {
        (void)snprintf(player->cheats_note, sizeof(player->cheats_note), "%s",
                       NK_UI_STR(ADAPTER_CHEATS_NOTE_NONE));
    } else if (refused > 0u) {
        model->note_kind = PLAYER_UI_NOTE_WARNING;
        (void)snprintf(player->cheats_note, sizeof(player->cheats_note),
                       NK_UI_STR(ADAPTER_CHEATS_NOTE_ON_REFUSED_FORMAT), (unsigned long)on,
                       (unsigned long)refused);
    } else {
        model->note_kind = PLAYER_UI_NOTE_DONE;
        (void)snprintf(player->cheats_note, sizeof(player->cheats_note),
                       NK_UI_STR(ADAPTER_CHEATS_NOTE_ON_FORMAT), (unsigned long)on);
    }
    model->note = player->cheats_note;
}

static void player_ui_cheats_op(PlayerUiNk *player, PlayerApp *app, unsigned op) {
    if (op == PLAYER_UI_CHEATS_SWITCH) {
        player_app_toggle_cheats(app);
    } else if (op == PLAYER_UI_CHEATS_CLEAR) {
        player->cheats_query[0] = '\0';
        player_ui_cheats_filter(player);
        player->cheats_focus = PLAYER_UI_ID_CHEATS_SEARCH;
        nk_ui_scroll_to(player->ui, FLOW_ID_ROWS, 0);
    } else if (op >= PLAYER_UI_CHEATS_INFO_BASE) {
        size_t row = op - PLAYER_UI_CHEATS_INFO_BASE;
        if (row < player->cheats_matches) {
            player->cheats_details = row + 1;
            player->cheats_focus = PLAYER_UI_ID_CHEATS_BACK;
        }
    } else {
        char error[NK_CHEATS_REASON_MAX + 96];
        if (op == PLAYER_UI_CHEATS_ALL_OFF) {
            if (!nk_cheat_panel_all_off(&player->cheats, error, sizeof(error))) {
                player_ui_cheats_status(player, PLAYER_UI_NOTE_WARNING, error);
                return;
            }
            player_dev_log_add(app, "cheats", "%s: all cheats turned off", player->title_game.disc_id);
        } else {
            const size_t cheat = op - PLAYER_UI_CHEATS_ROW_BASE;
            if (cheat >= player->cheats.count) return;
            const bool turn_on = !player->cheats.on[cheat];
            if (!nk_cheat_panel_set(&player->cheats, cheat, turn_on, error, sizeof(error))) {
                player_ui_cheats_status(player, PLAYER_UI_NOTE_WARNING, error);
                return;
            }
            player_dev_log_add(app, "cheats", "%s: cheat %lu turned %s", player->title_game.disc_id,
                               (unsigned long)(cheat + 1u), turn_on ? "on" : "off");
        }
        player_ui_cheats_filter(player);
        player_ui_cheats_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    }
}

/* The title page's Cheats button, for one of the user's own games. While the Cheats setting is
   on its words count the cheats a launch applies ("Cheats (2 on)"), which is the note the
   page gives that a start will change the game; the game's window shows its own marker. */
static void player_ui_title_cheats(PlayerUiNk *player, const PlayerApp *app, int index,
                                   PlayerUiTitleModel *title) {
    const GameRecord *game = &app->games[index];
    title->cheats_shown = game->disc_id[0] != '\0' && !game->is_showcase_package;
    title->cheats_label = NK_UI_STR(TITLE_CHEATS);
    player->cheats_offered = title->cheats_shown;
    if (!title->cheats_shown || !(app->settings.cheats || app->cheats_session) ||
        app->cheats_session_file[0]) {
        player->cheats_label_disc[0] = '\0';
        return;
    }
    if (player->cheats_label_stale || player->cheats_label_installs != app->cheat_db.installs ||
        strcmp(player->cheats_label_disc, game->disc_id) != 0) {
        NkCheatPanel list;
        char root[NK_MAX_PATH];
        const char *package = player_app_package_root(app, game);
        uint32_t refused = 0u;
        memset(&list, 0, sizeof(list));
        player->cheats_label_on = 0u;
        if (nk_platform_get_app_data_dir(root, sizeof(root)) &&
            nk_cheat_panel_open_for_arena(&list, root, game->disc_id,
                                         player_game_arena_size(game, package ? package : root))) {
            nk_cheat_panel_counts(&list, &player->cheats_label_on, &refused);
        }
        nk_cheat_panel_close(&list);
        (void)snprintf(player->cheats_label_disc, sizeof(player->cheats_label_disc), "%s", game->disc_id);
        player->cheats_label_installs = app->cheat_db.installs;
        player->cheats_label_stale = false;
    }
    if (player->cheats_label_on > 0u) {
        (void)snprintf(player->cheats_label, sizeof(player->cheats_label),
                       NK_UI_STR(TITLE_CHEATS_ON_FORMAT), (unsigned long)player->cheats_label_on);
        title->cheats_label = player->cheats_label;
    }
}

/* The title page's Session recording card (#4969). */
static void player_ui_title_recording(PlayerUiNk *player, PlayerApp *app, int index,
                                      PlayerUiTitleModel *title) {
    const PlayerRecordingState state = player_app_recording_state(app, index);
    title->record_shown = player_ui_host_offers_recording(title->host, app->games[index].disc_id);
    if (title->record_shown && !title->build_unavailable) {
        title->learning = app->games[index].learn_from_play;
        title->play_offer = player_app_play_offer(app, index) &&
                            title->title->package_state == PLAYER_UI_PACKAGE_READY &&
                            !app->is_game_running && !app->launch_pending &&
                            !title->title->queue_remove_offered &&
                            !(app->build_session.is_building &&
                              strcmp(app->build_session.disc_id, app->games[index].disc_id) == 0);
    }
    title->record_next = player_app_record_next(app, index);
    title->record_enabled = !app->is_game_running && !app->launch_pending;
    if (title->record_shown && title->record_next) {   /* read again once a second */
        const uint64_t now = SDL_GetTicks();
        if (now >= player->record_space_next_ms) {
            uint64_t available;
            player->record_space[0] = '\0';
            if (player_app_recording_space(&available))
                player_ui_format_size(player->record_space, sizeof(player->record_space), available);
            player->record_space_next_ms = now + 1000u;
        }
        if (player->record_space[0]) title->record_space = player->record_space;
    }
    if (state == PLAYER_RECORDING_RUNNING) {
        title->record_line = NK_UI_STR(TITLE_RECORD_RUNNING);
    } else if (state == PLAYER_RECORDING_MISSING) {
        title->record_line = NK_UI_STR(TITLE_RECORD_MISSING);
    } else if (state != PLAYER_RECORDING_NONE) {
        char size[32];
        player_ui_format_size(size, sizeof(size), app->recording_bytes);
        if (state == PLAYER_RECORDING_WHOLE) {
            (void)snprintf(player->title_record_line, sizeof(player->title_record_line),
                           NK_UI_STR(TITLE_RECORD_WHOLE_FORMAT), size);
        } else {
            (void)snprintf(player->title_record_line, sizeof(player->title_record_line),
                           NK_UI_STR(TITLE_RECORD_CUT_SHORT_FORMAT), size);
        }
        title->record_line = player->title_record_line;
        title->record_path = app->recording_path;
    }
}

/* Add a save with the folder picked: a save of that name already there asks
   before it is replaced, and on a READY shared stick a name that is not the
   game's asks before it is added (#2744). */
static bool player_ui_saves_page_has_pick(const PlayerUiNk *player, const PlayerApp *app) {
    int index = player_app_resolve_game(app, &app->saves_pick_game);
    return player && nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_SAVES && index >= 0 &&
           player_app_resolve_game(app, &player->title_game) == index &&
           (player->saves_waiting_pick || player->saves_ask == PLAYER_UI_SAVES_ASK_REPLACE ||
            player->saves_ask == PLAYER_UI_SAVES_ASK_OTHER_NAME) &&
           player_app_saves_blocker(app, index) == NULL;
}

bool player_ui_nk_holds_save_pick(const PlayerUiNk *player, const PlayerApp *app) {
    /* A worker reads the picked folder, which on Android is a copy that goes once nobody holds it. */
    if (player && player->saves_job && !player->saves_job->bring_in &&
        player->saves_job->saves.job == PLAYER_SAVES_JOB_ADD) return true;
    return player_ui_saves_page_has_pick(player, app) && !player_ui_nk_flow_view(app->active_view);
}

bool player_ui_nk_save_pick_waits(const PlayerUiNk *player, const PlayerApp *app) {
    return (app->active_view == VIEW_ERROR || app->active_view == VIEW_PREREQ_CONSENT ||
            app->active_view == VIEW_PREREQ_PROGRESS) &&
           player_ui_saves_page_has_pick(player, app);
}

bool player_ui_nk_question_open(const PlayerUiNk *player, const PlayerApp *app) {
    /* Back takes "Tell me when a newer version is out?" down before the next frame notes the answer:
       a card opened in between would lose it, and the question would come back. */
    return player && (nk_ui_route_is_question(nk_ui_router_current(player->router)) ||
                      player->update_question_pushed || player_app_add_build_asked(app));
}

unsigned player_ui_nk_nav_serial(const PlayerUiNk *player) {
    return player ? nk_ui_router_generation(player->router) : 0u;
}

void player_ui_nk_cancel_save_pick(PlayerUiNk *player, PlayerApp *app) {
    app->request_save_folder_picker = false;
    app->saves_pick_ready = false;
    app->saves_picked[0] = '\0';
    if (!player) return;
    if (player->saves_waiting_pick) {
        player->saves_waiting_pick = false;
        player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    }
    if (player->saves_ask == PLAYER_UI_SAVES_ASK_REPLACE ||
        player->saves_ask == PLAYER_UI_SAVES_ASK_OTHER_NAME) {
        player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    }
    player->saves_ask_path[0] = '\0';
    player->saves_ask_other_name = false;
}

/* Where the end of a job is said: on the Saves page while it still shows the game (its index),
   else (-1) in the library's notice. */
static int player_ui_saves_page_of(const PlayerUiNk *player, const PlayerApp *app,
                                   const char *disc_id) {
    const int index = player_app_resolve_game(app, &player->title_game);
    return nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_SAVES && index >= 0 &&
           strcmp(app->games[index].disc_id, disc_id) == 0 ? index : -1;
}

/* What became of a Bring in. */
static void player_ui_bring_in_show(PlayerUiNk *player, PlayerApp *app,
                                    const PlayerBringInWork *work,
                                    NkMemstickCollisionResult result) {
    const NkMemstickPlanUnit *unit = &work->offer;
    const int page = player_ui_saves_page_of(player, app, work->disc_id);
    PlayerUiNoteKind kind = PLAYER_UI_NOTE_WARNING;
    char text[sizeof(player->saves_status)];
    _Static_assert(sizeof(NK_UI_STR(REMOVE_SAVES_BRING_IN_KEPT)) + sizeof(NK_UI_STR(REMOVE_SAVES_BRING_IN_ALREADY)) +
                   sizeof(NK_UI_STR(REMOVE_SAVES_BRING_IN_DONE)) + sizeof(unit->name) <= sizeof(text),
                   "the status holds what Bring in says with the save's whole name");
    if (result == NK_MEMSTICK_COLLISION_COPIED) {
        kind = PLAYER_UI_NOTE_DONE;
        (void)snprintf(text, sizeof(text),
                       unit->decision == NK_MEMSTICK_PLAN_KEEP ? NK_UI_STR(REMOVE_SAVES_BRING_IN_KEPT)
                       : unit->decision == NK_MEMSTICK_PLAN_DEDUPLICATE
                           ? NK_UI_STR(REMOVE_SAVES_BRING_IN_ALREADY)
                           : NK_UI_STR(REMOVE_SAVES_BRING_IN_DONE), unit->name);
    } else if (result == NK_MEMSTICK_COLLISION_STOPPED) {
        kind = PLAYER_UI_NOTE_NEUTRAL;
        (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(SETTINGS_CHEAT_DB_CANCELLED));
    } else {
        player_bring_in_problem(nk_platform_host_kind(), result, false, text, sizeof(text));
    }
    fprintf(stderr, "SAVES_BRING_IN %s: %s\n", nk_memstick_bring_in_result_code(result), text);
    if (page >= 0) {
        player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
        if (work->next.result != NK_MEMSTICK_COLLISION_STOPPED)
            player_ui_saves_look_keep(player, work->disc_id, &work->next);
        if (result != NK_MEMSTICK_COLLISION_STOPPED) player->saves_room_due = true;
        player_ui_saves_list_read(player, app);
        player->saves_focus = player_ui_saves_initial_focus(player);
        player_ui_saves_status(player, kind, text);
    } else {
        player_app_say_saves_in_library(app, text);
    }
    player_ui_nk_request_present(player);
}

/* What was done and every warning; with `list` also what is true of the page's list once that is new. */
static void player_ui_saves_done_line(const PlayerSavesWork *work, const char *name, bool on_stick,
                                      bool list, char *out, size_t size) {
    const char *more = work->error[0] != '\0' ? " " : "";
    size_t used;
    _Static_assert(sizeof(NK_UI_STR(ADAPTER_SAVES_BACKUP_SUCCESS)) + sizeof(NK_UI_STR(ADAPTER_SAVES_BACKUP_IN_LIST)) <=
                       PLAYER_SAVES_STATUS_LEAD_MAX &&
                   sizeof(NK_UI_STR(ADAPTER_SAVES_RESTORE_RESULT)) + sizeof(((PlayerUiSavesJob *)0)->name) +
                       sizeof(NK_UI_STR(ADAPTER_SAVES_RESTORE_KEPT_COPIES)) +
                       sizeof(NK_UI_STR(ADAPTER_SAVES_RESTORE_OLD_FOLDER)) <= PLAYER_SAVES_STATUS_LEAD_MAX &&
                   sizeof(NK_UI_STR(ADAPTER_SAVES_ADD_RESULT)) + sizeof(NK_UI_STR(ADAPTER_SAVES_REPLACED)) +
                       sizeof(NK_UI_STR(ADAPTER_SAVES_ADDED)) + sizeof(work->added) +
                       sizeof(NK_UI_STR(ADAPTER_SAVES_REPLACE_KEPT_COPIES)) +
                       sizeof(NK_UI_STR(ADAPTER_SAVES_REPLACE_BACKUP)) <= PLAYER_SAVES_STATUS_LEAD_MAX,
                   "what a job on the saves says first fits its part of the status");
    if (work->job == PLAYER_SAVES_JOB_BACK_UP) {
        (void)snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_BACKUP_SUCCESS),
                       list ? NK_UI_STR(ADAPTER_SAVES_BACKUP_IN_LIST) : "", more);
    } else if (work->job == PLAYER_SAVES_JOB_RESTORE) {
        (void)snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_RESTORE_RESULT), name,
                       work->kept[0] == '\0' ? ""
                       : on_stick            ? NK_UI_STR(ADAPTER_SAVES_RESTORE_KEPT_COPIES)
                       : list                ? NK_UI_STR(ADAPTER_SAVES_RESTORE_OLD_FOLDER)
                                             : "", more);
    } else if (!strncmp(work->added, "EXDATA/", 7)) {
        (void)snprintf(out, size, NK_UI_STR(ADAPTER_EXDATA_ADDED), work->added, more);
    } else {
        (void)snprintf(out, size, NK_UI_STR(ADAPTER_SAVES_ADD_RESULT),
                       work->replace ? NK_UI_STR(ADAPTER_SAVES_REPLACED)
                                     : NK_UI_STR(ADAPTER_SAVES_ADDED), work->added,
                       !work->replace || !list ? ""
                       : on_stick              ? NK_UI_STR(ADAPTER_SAVES_REPLACE_KEPT_COPIES)
                                               : NK_UI_STR(ADAPTER_SAVES_REPLACE_BACKUP), more);
    }
    used = strlen(out);
    (void)snprintf(out + used, size - used, "%s", work->error);
}

/* What became of a Back up, a Restore or an Add a save (`name`: the backup's date, for a Restore). */
static void player_ui_saves_work_show(PlayerUiNk *player, PlayerApp *app,
                                      const PlayerSavesWork *work, const char *name,
                                      PlayerSavesResult result) {
    const char *error = work->error;
    const int page = player_ui_saves_page_of(player, app, work->disc_id);
    const bool on_stick = player->saves_place == PLAYER_SAVES_SHARED_STICK;
    PlayerUiNoteKind kind = error[0] != '\0' ? PLAYER_UI_NOTE_WARNING : PLAYER_UI_NOTE_DONE;
    char text[sizeof(player->saves_status)] = "";
    char now[sizeof(player->saves_status_now)] = ""; /* the same without what it says of the list */
    _Static_assert(PLAYER_SAVES_STATUS_LEAD_MAX + sizeof(work->error) <= sizeof(text) &&
                   sizeof(now) == sizeof(text),
                   "the status holds what a job says first and all of the state's own text");
    player_ui_nk_request_present(player);
    if (page >= 0 && (result == PLAYER_SAVES_EXISTS || result == PLAYER_SAVES_ASK_NAME)) {
        (void)snprintf(player->saves_ask_path, sizeof(player->saves_ask_path), "%s", work->path);
        (void)snprintf(player->saves_ask_name, sizeof(player->saves_ask_name), "%s", work->added);
        player->saves_ask_other_name = work->other_name;
        player->saves_ask = result == PLAYER_SAVES_EXISTS ? PLAYER_UI_SAVES_ASK_REPLACE
                                                          : PLAYER_UI_SAVES_ASK_OTHER_NAME;
        player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
        return;
    }
    if (page >= 0) {
        player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
        player->saves_ask_other_name = false;
        player->saves_focus = work->job == PLAYER_SAVES_JOB_ADD ? PLAYER_UI_ID_SAVES_ADD
                                                                : PLAYER_UI_ID_SAVES_BACK_UP;
        player->saves_first = 0u;
        /* The stick's saves are others now; a backup changed none, and nor did work that stopped. */
        if (work->job != PLAYER_SAVES_JOB_BACK_UP && result != PLAYER_SAVES_STOPPED) {
            player_ui_saves_look_forget(player);
            player->saves_room_due = true;
        }
        player_ui_saves_list_read(player, app);
    }
    if (result == PLAYER_SAVES_STOPPED) {
        kind = PLAYER_UI_NOTE_NEUTRAL;
        (void)snprintf(text, sizeof(text), "%s", NK_UI_STR(SETTINGS_CHEAT_DB_CANCELLED));
    } else if (work->job == PLAYER_SAVES_JOB_BACK_UP && result == PLAYER_SAVES_NOTHING) {
        kind = PLAYER_UI_NOTE_NEUTRAL;
        (void)snprintf(text, sizeof(text), "%s",
                       page >= 0 && player->saves_unsure ? NK_UI_STR(ADAPTER_SAVES_UNSURE_TO_BACK_UP)
                                                         : NK_UI_STR(ADAPTER_SAVES_NONE_TO_BACK_UP));
    } else if (result != PLAYER_SAVES_DONE) {
        const char *back = NK_UI_STR(ADAPTER_RECOVERY_BACK);
        if (page >= 0) player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
        if (work->job == PLAYER_SAVES_JOB_BACK_UP) {
            player_app_set_saves_error(app, "SAVES_BACKUP_FAILED",
                                       NK_UI_STR(ADAPTER_SAVES_BACKUP_ERROR_TITLE),
                                       error[0] != '\0' ? error : NK_UI_STR(ADAPTER_SAVES_BACKUP_ERROR),
                                       back, VIEW_LIBRARY);
        } else if (work->job == PLAYER_SAVES_JOB_RESTORE) {
            /* Not "Your saves were not restored" when some of them were. */
            char title[sizeof(app->last_error.title)];
            player_app_restore_failed_title(app, title, sizeof(title));
            player_app_set_saves_error(app, "SAVES_RESTORE_FAILED", title,
                                       error[0] != '\0' ? error : NK_UI_STR(ADAPTER_SAVES_RESTORE_ERROR),
                                       back, VIEW_LIBRARY);
        } else {
            player_app_set_saves_error(app, "SAVES_ADD_FAILED",
                                       NK_UI_STR(ADAPTER_SAVES_ADD_ERROR_TITLE),
                                       error[0] != '\0' ? error : NK_UI_STR(ADAPTER_SAVES_ADD_ERROR),
                                       back, VIEW_LIBRARY);
        }
        return;
    } else {
        player_ui_saves_done_line(work, name, on_stick, true, text, sizeof(text));
        player_ui_saves_done_line(work, name, on_stick, false, now, sizeof(now));
    }
    if (page >= 0) {
        player_ui_saves_status(player, kind, text);
        if (player->saves_list_due && strcmp(now, text) != 0)
            memcpy(player->saves_status_now, now, sizeof(now));
    } else {
        player_app_say_saves_in_library(app, text);
    }
}

/* On the worker, before each entry and each block of a file. */
static bool player_ui_saves_job_step(void *context, uint64_t done, uint64_t total) {
    PlayerUiSavesJob *job = (PlayerUiSavesJob *)context;
    if (total != 0u) {
        SDL_SetAtomicInt(&job->percent, done >= total ? 100 : (int)(done * 100u / total));
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        /* A slow drive, once the first block is copied. */
        if (getenv("NK_UI_TEST_SAVES_HOLD_MS") && done != 0u && !SDL_SetAtomicInt(&job->held, 1))
            player_ui_test_hold_worker("NK_UI_TEST_SAVES_HOLD_MS", &job->cancel);
#endif
    }
    return SDL_GetAtomicInt(&job->cancel) == 0;
}

static bool player_ui_bring_in_closing(void *context) {
    return SDL_GetAtomicInt(&((PlayerUiSavesJob *)context)->closing) != 0;
}

static int SDLCALL player_ui_saves_job_worker(void *userdata) {
    PlayerUiSavesJob *job = (PlayerUiSavesJob *)userdata;
    if (job->bring_in) player_bring_in_work_run(&job->bringing);
    else player_saves_work_run(&job->saves);
    SDL_SetAtomicInt(&job->done, 1);
    player_ui_wake(); /* `job` may be gone by then */
    return 0;
}

void player_ui_nk_update_saves_job(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSavesJob *job = player ? player->saves_job : NULL;
    if (!job || !app) return;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (!job->held_reported && SDL_GetAtomicInt(&job->held)) {
        job->held_reported = true;
        printf("[PLAYER_UI_TEST] saves copying percent=%d pick_held=%d\n",
               SDL_GetAtomicInt(&job->percent), player_ui_nk_holds_save_pick(player, app));
    }
#endif
    if (!SDL_GetAtomicInt(&job->done)) return;
    if (!player->saves_closing && app->active_view == VIEW_ERROR) return;
    if (job->thread) SDL_WaitThread(job->thread, NULL);
    player->saves_job = NULL;
    if (job->bring_in) {
        player_ui_bring_in_show(player, app, &job->bringing,
                                player_app_bring_in_finish(app, &job->bringing));
        player_older_saves_check_release(&job->bringing.older);
    } else {
        player_ui_saves_work_show(player, app, &job->saves, job->name,
                                  player_app_saves_work_finish(app, &job->saves));
    }
    free(job);
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
bool player_ui_nk_saves_job_runs(const PlayerUiNk *player) { return player && player->saves_job; }

bool player_ui_nk_test_saves_held(const PlayerUiNk *player) {
    return player && ((player->saves_job && player->saves_job->held_reported) ||
                      (player->save_copy_job && SDL_GetAtomicInt(&player->save_copy_job->held)));
}
#endif

bool player_ui_nk_close_saves_job(PlayerUiNk *player, PlayerApp *app, uint32_t wait_ms) {
    PlayerUiSavesJob *job = player ? player->saves_job : NULL;
    if (player) player->saves_closing = true;
    if (!job) return true;
    const uint64_t start = SDL_GetTicks();
    SDL_SetAtomicInt(&job->closing, 1);
    SDL_SetAtomicInt(&job->cancel, 1);
    while (!SDL_GetAtomicInt(&job->done)) {
        if (SDL_GetTicks() - start >= wait_ms) {
            SDL_DetachThread(job->thread);
            player->saves_job = NULL;
            return false;
        }
        SDL_Delay(5u);
    }
    player_ui_nk_update_saves_job(player, app);
    return true;
}

/* The work is ready: it runs on a worker, and the card shows it with Cancel. */
static void player_ui_saves_job_start(PlayerUiNk *player, PlayerUiSavesJob *job, const char *name) {
    (void)snprintf(job->name, sizeof(job->name), "%s", name);
    SDL_SetAtomicInt(&job->percent, -1);
    player->saves_job = job;
    player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
    player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    job->thread = SDL_CreateThread(player_ui_saves_job_worker, NULL, job);
    if (!job->thread) {
        fprintf(stderr, "[PLAYER] The work on the saves has no worker (%s); copying now.\n",
                SDL_GetError());
        (void)player_ui_saves_job_worker(job);
    }
}

/* Bring in, confirmed. */
static void player_ui_saves_bring_in(PlayerUiNk *player, PlayerApp *app, int index) {
    PlayerUiSavesJob *job = player->saves_job ? NULL : (PlayerUiSavesJob *)calloc(1, sizeof(*job));
    PlayerBringInWork refused;
    PlayerBringInWork *work = job ? &job->bringing : &refused;
    player_ui_nk_stop_older_saves(player); /* it reads in the old folder */
    NkMemstickCollisionResult result =
        player_app_bring_in_begin(app, index, &player->saves_look.offer, work);
    if (!job && result == NK_MEMSTICK_COLLISION_COPIED) {
        app->saves_job.running = false;
        result = NK_MEMSTICK_COLLISION_IO; /* no memory for the worker's job */
    }
    if (result != NK_MEMSTICK_COLLISION_COPIED) {
        work->offer = player->saves_look.offer;
        work->next.result = NK_MEMSTICK_COLLISION_STOPPED; /* the offer stays */
        (void)snprintf(work->disc_id, sizeof(work->disc_id), "%s", app->games[index].disc_id);
        player_ui_bring_in_show(player, app, work, result);
        free(job);
        return;
    }
    job->bring_in = true;
    work->step = player_ui_saves_job_step;
    work->closing = player_ui_bring_in_closing;
    work->context = job;
    player_ui_saves_job_start(player, job, work->offer.name);
}

/* Back up, Restore or Add a save, confirmed; `name` is what the card says beside it. */
static void player_ui_saves_work(PlayerUiNk *player, PlayerApp *app, int index, PlayerSavesJob kind,
                                 const char *path, bool replace, bool other_name,
                                 const char *name) {
    bool available = !player->saves_job;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (getenv("NK_UI_TEST_SAVES_NO_MEMORY")) available = false;
#endif
    PlayerUiSavesJob *job = available ? (PlayerUiSavesJob *)calloc(1, sizeof(*job)) : NULL;
    /* It reads in the folders that this writes to. */
    if (kind != PLAYER_SAVES_JOB_BACK_UP || player->saves_list_due) player_ui_nk_stop_older_saves(player);
    if (!player_app_saves_work_begin(app, index, kind, path, replace, other_name,
                                     job ? &job->saves : NULL)) {
        /* Reporting an allocation failure cannot depend on another allocation. */
        PlayerSavesWork fallback = {0};
        PlayerSavesWork *refused = job ? &job->saves : &fallback;
        refused->job = kind;
        (void)snprintf(refused->disc_id, sizeof(refused->disc_id), "%s", app->games[index].disc_id);
        player_ui_saves_work_show(player, app, refused, name, PLAYER_SAVES_FAILED);
        free(job);
        return;
    }
    job->saves.watch.step = player_ui_saves_job_step;
    job->saves.watch.context = job;
    player_ui_saves_job_start(player, job, name);
}

/* Add a save with the folder picked: a save of that name already there asks before it is
   replaced, and on a READY shared stick a name that is not the game's asks before it is added
   (#2744). */
static void player_ui_saves_add(PlayerUiNk *player, PlayerApp *app, int index,
                                const char *picked, bool replace, bool other_name) {
    size_t end = strlen(picked), start;
    char name[NK_MAX_PATH];
    while (end > 0u && nk_platform_is_path_separator(picked[end - 1u])) --end;
    for (start = end; start > 0u && !nk_platform_is_path_separator(picked[start - 1u]);) --start;
    (void)snprintf(name, sizeof(name), "%.*s", (int)(end - start), picked + start);
    player_ui_saves_work(player, app, index, PLAYER_SAVES_JOB_ADD, picked, replace, other_name, name);
}

/* Set this save aside, confirmed: the save saves_ask_name (#4850). */
static void player_ui_saves_set_aside(PlayerUiNk *player, PlayerApp *app, int index) {
    char stamp[24];
    char error[sizeof(app->last_error.message)];
    char text[sizeof(player->saves_status)];
    _Static_assert(sizeof(NK_UI_STR(REMOVE_SAVES_ASIDE_DONE_FORMAT)) + sizeof(player->saves_ask_name) <=
                   PLAYER_SAVES_STATUS_LEAD_MAX &&
                   sizeof(error) + PLAYER_SAVES_STATUS_LEAD_MAX <= sizeof(text),
                   "the status holds what Set aside says and all of the state's own text");
    player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    player_app_save_stamp_now(stamp, sizeof(stamp));
    player_ui_nk_stop_older_saves(player); /* it reads in the old folder the save can be in */
    const PlayerSavesResult result = player_app_set_save_aside(
        app, index, player->saves_ask_name, stamp, NULL, 0u, error, sizeof(error));
    player_ui_saves_look_forget(player);
    player->saves_room_due = true;
    player_ui_saves_list_read(player, app);
    player->saves_focus = player_ui_saves_initial_focus(player);
    if (result == PLAYER_SAVES_DONE) {
        (void)snprintf(text, sizeof(text), NK_UI_STR(REMOVE_SAVES_ASIDE_DONE_FORMAT),
                       player->saves_ask_name, error[0] != '\0' ? " " : "");
        if (error[0] != '\0') {
            const size_t used = strlen(text);
            (void)snprintf(text + used, sizeof(text) - used, "%s", error);
        }
        player_ui_saves_status(player, error[0] != '\0' ? PLAYER_UI_NOTE_WARNING
                                                         : PLAYER_UI_NOTE_DONE, text);
        return;
    }
    player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    player_app_set_error(app, "SAVES_SET_ASIDE_FAILED", NK_UI_STR(REMOVE_SAVES_ASIDE_ERROR_TITLE),
                         error[0] != '\0' ? error : NK_UI_STR(REMOVE_SAVES_ASIDE_ERROR),
                         NK_UI_STR(ADAPTER_RECOVERY_BACK), VIEW_LIBRARY);
}

/* One Saves dialog control. What copies saves runs on a worker (player_ui_saves_job_start). */
bool player_ui_nk_holds_save_copy(const PlayerUiNk *player, const PlayerApp *app) {
    return player && nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_SAVES &&
           player->saves_ask == PLAYER_UI_SAVES_ASK_COPYING &&
           player_app_resolve_game(app, &player->title_game) >= 0;
}

void player_ui_nk_save_copy_over(PlayerUiNk *player, const char *text, bool done) {
    player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    player->saves_focus = PLAYER_UI_ID_SAVES_COPY_OUT;
    player_ui_saves_status(player, done ? PLAYER_UI_NOTE_DONE
                                 : text[0] ? PLAYER_UI_NOTE_WARNING : PLAYER_UI_NOTE_NEUTRAL, text);
}

static bool player_ui_save_copy_step(void *context, uint64_t bytes) {
    PlayerUiSaveCopyJob *job = (PlayerUiSaveCopyJob *)context;
    /* Writing and verifying the ZIP each count the bytes; the look in between that no save changed
       meanwhile asks with 0 (nk_zip.h). A retry can repeat a pass, so keep the shown progress monotone and below completion. */
    if (job->done_bytes < job->total_bytes) {
        const uint64_t left = job->total_bytes - job->done_bytes;
        job->done_bytes += bytes > left ? left : bytes;
    }
    if (job->total_bytes > 0u && bytes > 0u) {
        int percent = (int)((long double)job->done_bytes * 100.0L /
                            (long double)job->total_bytes);
        if (percent > 99) percent = 99;
        if (percent > SDL_GetAtomicInt(&job->percent))
            SDL_SetAtomicInt(&job->percent, percent);
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* A slow drive, once the first block is read. */
    if (getenv("NK_UI_TEST_SAVES_HOLD_MS") && bytes > 0u && !SDL_SetAtomicInt(&job->held, 1))
        player_ui_test_hold_worker("NK_UI_TEST_SAVES_HOLD_MS", &job->cancel);
#endif
    return SDL_GetAtomicInt(&job->cancel) == 0;
}

static int SDLCALL player_ui_save_copy_worker(void *userdata) {
    PlayerUiSaveCopyJob *job = (PlayerUiSaveCopyJob *)userdata;
    player_save_copy_work_run(&job->work);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

void player_ui_nk_update_save_copy(PlayerUiNk *player, PlayerApp *app, bool running) {
    PlayerUiSaveCopyJob *job = player ? player->save_copy_job : NULL;
    if (!job) return;
    const bool held = running && player_ui_nk_holds_save_copy(player, app);
    if (!held) SDL_SetAtomicInt(&job->cancel, 1);
    if (!SDL_GetAtomicInt(&job->done) && running) return;
    if (job->thread) SDL_WaitThread(job->thread, NULL);
    player->save_copy_job = NULL;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    const int worker = (int)job->work.result; /* 5: the worker stopped by itself, before the end */
#endif
    const PlayerSavesResult result =
        player_app_save_copy_finish(app, &job->work, SDL_GetAtomicInt(&job->cancel) == 0);
    /* DONE: the card stays, and main.c asks the host for the folder. */
    if (held && result != PLAYER_SAVES_DONE) {
        const char *error = job->work.error;
        player_ui_nk_save_copy_over(player, result == PLAYER_SAVES_STOPPED ? ""
                                    : result == PLAYER_SAVES_NOTHING ? NK_UI_STR(ADAPTER_SAVES_NONE_TO_COPY)
                                    : error[0] ? error : NK_UI_STR(ADAPTER_SAVES_COPY_ERROR), false);
        if (result == PLAYER_SAVES_NOTHING) player->saves_status_kind = PLAYER_UI_NOTE_NEUTRAL;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    printf("[PLAYER_UI_TEST] save_copy prepared worker=%d result=%d held=%d zip=%d\n", worker, (int)result, held,
           job->work.copy.zip[0] && nk_platform_file_exists(job->work.copy.zip));
#endif
    free(job);
}

/* Copy to a folder: a worker writes the ZIP and verifies it, and the card shows how far that is. */
static void player_ui_saves_copy_out(PlayerUiNk *player, PlayerApp *app, int index) {
    /* The copy before this one is over for this page, but main.c has not taken its end yet. */
    if (app->save_copy.state != PLAYER_SAVE_COPY_IDLE || player->save_copy_job) return;
    PlayerUiSaveCopyJob *job = (PlayerUiSaveCopyJob *)calloc(1, sizeof(*job));
    if (!job || !player_app_save_copy_begin(app, index, &job->work)) {
        player_ui_saves_status(player, PLAYER_UI_NOTE_WARNING,
                               job && job->work.error[0] ? job->work.error
                                                         : NK_UI_STR(ADAPTER_SAVES_COPY_ERROR));
        free(job);
        return;
    }
    job->total_bytes = player->saves_bytes > UINT64_MAX / 2u
        ? UINT64_MAX : player->saves_bytes * 2u;
    job->work.watch.step = player_ui_save_copy_step;
    job->work.watch.ctx = job;
    player->save_copy_job = job;
    player->saves_ask = PLAYER_UI_SAVES_ASK_COPYING;
    player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
    player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
    job->thread = SDL_CreateThread(player_ui_save_copy_worker, NULL, job);
    if (!job->thread) {
        fprintf(stderr, "[PLAYER] The copy of the saves has no worker (%s); reading them now.\n",
                SDL_GetError());
        (void)player_ui_save_copy_worker(job);
    }
}

static void player_ui_saves_op(PlayerUiNk *player, PlayerApp *app, int index, unsigned op,
                               PlayerUiAction *out_action) {
    char path[NK_MAX_PATH];
    bool blocked = player_app_saves_blocker(app, index) != NULL || player->saves_part_missing ||
                   !player->saves_listed;
    if (player_ui_saves_working(player, app)) {
        /* Only its Cancel is on the card: the worker stops before its next block. */
        if (op == PLAYER_UI_SAVES_CANCEL) SDL_SetAtomicInt(&player->saves_job->cancel, 1);
        return;
    }
    if (op == PLAYER_UI_SAVES_OPEN_FOLDER) {
        if (out_action != NULL) {
            out_action->kind = PLAYER_UI_ACTION_OPEN_SAVE_FOLDER;
            out_action->primary = PLAYER_UI_PRIMARY_NONE;
            out_action->title_index = (size_t)index;
        }
    } else if (op == PLAYER_UI_SAVES_OLDER) {
        if (player->saves_first + PLAYER_UI_SAVES_ROW_CAP < player->saves_list_count) {
            player->saves_first += PLAYER_UI_SAVES_ROW_CAP;
        }
        player_ui_saves_rows_fill(player);
        player->saves_focus = player->saves_first + PLAYER_UI_SAVES_ROW_CAP <
                                      player->saves_list_count
                                  ? PLAYER_UI_ID_SAVES_OLDER : PLAYER_UI_ID_SAVES_NEWER;
    } else if (op == PLAYER_UI_SAVES_NEWER) {
        player->saves_first = player->saves_first > PLAYER_UI_SAVES_ROW_CAP
                                  ? player->saves_first - PLAYER_UI_SAVES_ROW_CAP : 0u;
        player_ui_saves_rows_fill(player);
        player->saves_focus = player->saves_first > 0u ? PLAYER_UI_ID_SAVES_NEWER
                                                       : PLAYER_UI_ID_SAVES_OLDER;
    } else if (player->saves_ask == PLAYER_UI_SAVES_ASK_COPYING) {
        /* Stop: main.c ends the copy and gives the card its result. */
        if (player->save_copy_job) SDL_SetAtomicInt(&player->save_copy_job->cancel, 1);
        else app->save_copy.state = PLAYER_SAVE_COPY_STOPPING;
    } else if (blocked) {
        player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    } else if (op == PLAYER_UI_SAVES_COPY_OUT) {
        player_ui_saves_copy_out(player, app, index);
    } else if (op == PLAYER_UI_SAVES_BACK_UP) {
        player_ui_saves_work(player, app, index, PLAYER_SAVES_JOB_BACK_UP, NULL, false, false, "");
    } else if (op == PLAYER_UI_SAVES_ADD) {
        player->saves_waiting_pick = true;
        app->saves_pick_ready = false;
        app->saves_pick_game = player->title_game;
        app->request_save_folder_picker = true;
        player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL,
                               nk_platform_host_kind() == NK_HOST_ANDROID
                                   ? "" : NK_UI_STR(ADAPTER_SAVES_PICK_FOLDER));
    } else if (op == PLAYER_UI_SAVES_BRING_IN && !blocked && player->saves_look.offer.name[0]) {
        player->saves_ask = PLAYER_UI_SAVES_ASK_BRING_IN;
        player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
    } else if (op >= PLAYER_UI_SAVES_ASIDE_BASE) {
        size_t row = (size_t)(op - PLAYER_UI_SAVES_ASIDE_BASE);
        if (row < player->saves_refused_count) {
            (void)snprintf(player->saves_ask_name, sizeof(player->saves_ask_name), "%s",
                           player->saves_refused_text[row]);
            player->saves_ask = PLAYER_UI_SAVES_ASK_ASIDE;
            player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
        }
    } else if (op >= PLAYER_UI_SAVES_RESTORE_BASE) {
        size_t row = (size_t)(op - PLAYER_UI_SAVES_RESTORE_BASE);
        if (row < player_ui_saves_page_rows(player)) {
            player->saves_ask = PLAYER_UI_SAVES_ASK_RESTORE;
            player->saves_ask_row = row;
            player->saves_focus = PLAYER_UI_ID_SAVES_CANCEL;
        }
    } else if (op == PLAYER_UI_SAVES_CANCEL) {
        player->saves_focus = player->saves_ask == PLAYER_UI_SAVES_ASK_BRING_IN
                            ? PLAYER_UI_ID_SAVES_BRING_IN
                            : player->saves_has ? PLAYER_UI_ID_SAVES_BACK_UP : PLAYER_UI_ID_SAVES_ADD;
        player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
    } else if (op == PLAYER_UI_SAVES_CONFIRM && player->saves_ask == PLAYER_UI_SAVES_ASK_BRING_IN) {
        player_ui_saves_bring_in(player, app, index);
    } else if (op == PLAYER_UI_SAVES_CONFIRM && player->saves_ask == PLAYER_UI_SAVES_ASK_ASIDE) {
        player_ui_saves_set_aside(player, app, index);
    } else if (op == PLAYER_UI_SAVES_CONFIRM &&
               player->saves_ask == PLAYER_UI_SAVES_ASK_REPLACE) {
        (void)snprintf(path, sizeof(path), "%s", player->saves_ask_path);
        player_ui_saves_add(player, app, index, path, true, player->saves_ask_other_name);
    } else if (op == PLAYER_UI_SAVES_CONFIRM &&
               player->saves_ask == PLAYER_UI_SAVES_ASK_OTHER_NAME) {
        (void)snprintf(path, sizeof(path), "%s", player->saves_ask_path);
        player_ui_saves_add(player, app, index, path, false, true);
    } else if (op == PLAYER_UI_SAVES_CONFIRM &&
               player->saves_ask == PLAYER_UI_SAVES_ASK_RESTORE &&
               player->saves_ask_row < player_ui_saves_page_rows(player)) {
        char when[96];
        const PlayerSaveBackup *backup =
            &player->saves_list[player->saves_first + player->saves_ask_row];
        (void)snprintf(path, sizeof(path), "%s", backup->path);
        (void)snprintf(when, sizeof(when), "%s", player->saves_when[player->saves_ask_row]);
        player_ui_saves_work(player, app, index, PLAYER_SAVES_JOB_RESTORE, path, false, false, when);
    }
}

PlayerOpening *player_ui_opening(PlayerUiNk *player) {
    return &player->opening;
}

bool player_ui_nk_queue_open(const PlayerUiNk *player) {
    return player != NULL && player->ready &&
           nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_QUEUE;
}

bool player_ui_nk_confirm_choice_focused(const PlayerUiNk *player) {
    if (!player || !player->ready) return false;
    NkUiId id = nk_ui_focused(player->ui);
    return id == PLAYER_UI_ID_WIZARD_PRIMARY || id == PLAYER_UI_ID_WIZARD_SECOND;
}

bool player_ui_nk_at_library_root(const PlayerUiNk *player) {
    return player != NULL && player->ready &&
           nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_LIBRARY &&
           nk_ui_router_depth(player->router) == 1u;
}

bool player_ui_nk_about_open(const PlayerUiNk *player) {
    return player != NULL && player->ready && player->about_drawn &&
           nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_ABOUT;
}

bool player_ui_nk_player_counts_open(const PlayerUiNk *player) {
    if (player == NULL || !player->ready) return false;
    return nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_LIBRARY ||
           nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_TITLE;
}

size_t player_ui_nk_shown_titles(const PlayerUiNk *player, int *out, size_t cap) {
    size_t count;
    if (player == NULL || out == NULL) return 0u;
    count = player->shown_count < cap ? player->shown_count : cap;
    memcpy(out, player->shown_titles, count * sizeof(out[0]));
    return count;
}

static void player_ui_library_start(PlayerUiNk *player) {
    player->library_page = 0;
    player->library_jump = true;
}

/* The library's find box. From a hardware keyboard, which types straight into
   it, focus goes to DONE, so Enter moves on to the matches; otherwise to the
   on-screen keyboard's q, ready for a controller or the mouse. */
static void player_ui_find_open(PlayerUiNk *player, bool from_keyboard) {
    player->library_menu = player->library_filters = false;
    player->find_open = true;
    player->find_query[0] = '\0';
    ui_keyboard_init(&player->find_keyboard, player->find_query,
                     sizeof(player->find_query) - 1u, player_ui_find_accepts, NULL);
    player->find_paste = UI_KEYBOARD_PASTE_WHOLE;
    player_ui_library_start(player);
    player->find_focus = from_keyboard
        ? PLAYER_UI_ID_LIBRARY_FIND_DONE
        : PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE + UI_KEYBOARD_KEY_DEFAULT;
}

/* Clears and closes the box; focus goes back to FIND. */
static void player_ui_find_close(PlayerUiNk *player) {
    player->text_box_press = false; /* even a reopen in the same event batch is a new box */
    player->find_open = false;
    player->find_query[0] = '\0';
    player->find_paste = UI_KEYBOARD_PASTE_WHOLE;
    player_ui_library_start(player);
    player->find_focus = PLAYER_UI_ID_LIBRARY_FIND;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* The harness's clipboard (player_ui_test.c, CLIPBOARD=): a UI regression run never reads
   or changes the clipboard of the person running it. */
char *player_ui_test_clipboard_text(void);
#endif

/* Pastes the clipboard's text into `keyboard` through its filter and cap (#4542). Reading
   the clipboard is local: SDL asks the system's clipboard on this machine, nothing more.
   SDL's copy is wiped before it is freed, since it may be a password; the text is never
   logged, and only what the field took stays, in the field. */
static UiKeyboardPaste player_ui_paste_clipboard(UiKeyboard *keyboard) {
    UiKeyboardPaste pasted = UI_KEYBOARD_PASTE_NOTHING;
    char *text;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    text = player_ui_test_clipboard_text();
#else
    text = SDL_HasClipboardText() ? SDL_GetClipboardText() : NULL;
#endif
    if (text == NULL) return pasted;
    pasted = ui_keyboard_paste(keyboard, text);
    {
        volatile char *bytes = text;
        for (size_t i = 0u; bytes[i] != '\0'; ++i) bytes[i] = '\0';
    }
    SDL_free(text);
    return pasted;
}

/* Ctrl+V (Cmd+V on a Mac) or the on-screen keyboard's PASTE in the find box. */
static void player_ui_find_paste(PlayerUiNk *player) {
    if (player->settings_search.text) {
        player_ui_settings_edited(player, player_ui_paste_clipboard(&player->settings_search), true);
        return;
    }
    player->find_paste = player_ui_paste_clipboard(&player->find_keyboard);
    if (player->find_paste != UI_KEYBOARD_PASTE_NOTHING) player_ui_library_start(player);
    player->find_focus = PLAYER_UI_ID_LIBRARY_FIND_DONE;
}

/* A hardware keyboard's text (SDL's UTF-8), typed through the on-screen keyboard's
   filter and cap (player_ui_find_accepts): control characters and bytes that are not
   a whole UTF-8 character are left out. */
static void player_ui_find_type(PlayerUiNk *player, const char *text) {
    if (player->settings_search.text) {
        ui_keyboard_type(&player->settings_search, text);
        player_ui_settings_edited(player, UI_KEYBOARD_PASTE_WHOLE, true);
        return;
    }
    player->find_paste = UI_KEYBOARD_PASTE_WHOLE;
    if (ui_keyboard_type(&player->find_keyboard, text)) player_ui_library_start(player);
    /* As in a box opened from the keyboard: Enter after typing moves on to the
       matches, never types the on-screen key that had focus. */
    player->find_focus = PLAYER_UI_ID_LIBRARY_FIND_DONE;
}

/* Removes the last character, all of its UTF-8 bytes. */
static void player_ui_find_delete(PlayerUiNk *player) {
    if (player->settings_search.text) {
        ui_keyboard_delete(&player->settings_search);
        player_ui_settings_edited(player, UI_KEYBOARD_PASTE_WHOLE, true);
        return;
    }
    player->find_paste = UI_KEYBOARD_PASTE_WHOLE;
    if (ui_keyboard_delete(&player->find_keyboard)) player_ui_library_start(player);
    player->find_focus = PLAYER_UI_ID_LIBRARY_FIND_DONE;
}

/* The nickname editor starts empty, showing the nickname in use until
   something is typed, and opens on its keyboard's first letter. Its keyboard
   takes only what nk_nickname_valid would, up to NK_NICKNAME_MAX_BYTES. */
static void player_ui_nickname_open(PlayerUiNk *player, bool first_launch, bool server_mode) {
    player->nickname_open = true;
    player->nickname_first_launch = first_launch && !server_mode;
    player->nickname_is_server = server_mode;
    player->nickname_is_local_play = false;
    player->nickname_is_port = false;
    player->nickname_is_ra_user = false;
    player->nickname_is_ra_password = false;
    player->nickname_is_steam_key = false;
    player->nickname_is_cheat_search = false;
    player->nickname_is_steam_text = false;
    player->nickname_refused = false;
    player->nickname_paste = UI_KEYBOARD_PASTE_WHOLE;
    player->nickname_focus = PLAYER_UI_ID_NICKNAME_KEY_BASE + UI_KEYBOARD_KEY_DEFAULT;
    player->nickname_text[0] = '\0';
    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text,
                     server_mode ? NK_ADHOC_SERVER_MAX_LEN : NK_NICKNAME_MAX_BYTES,
                     server_mode ? player_ui_server_accepts : player_ui_nickname_accepts, NULL);
}

/* The same editor for Online play's port offset (#1139): digits only, five at most. */
static void player_ui_port_open(PlayerUiNk *player) {
    player_ui_nickname_open(player, false, false);
    player->nickname_is_port = true;
    player->nickname_focus = PLAYER_UI_ID_NICKNAME_KEY_BASE; /* "1", the first digit key */
    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text, 5u,
                     player_ui_port_accepts, NULL);
}

/* The same editor for RetroAchievements' sign-in form (#1316): it opens on what the form holds,
   so a typo can be deleted, and its Done copies the text back into the form. */
static void player_ui_ra_field_open(PlayerUiNk *player, bool password) {
    const char *from = password ? player->ra_form.password : player->ra_form.username;
    player_ui_nickname_open(player, false, false);
    player->nickname_is_ra_user = !password;
    player->nickname_is_ra_password = password;
    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text,
                     password ? PLAYER_UI_RA_PASSWORD_MAX : PLAYER_UI_RA_USERNAME_MAX,
                     password ? player_ui_ra_password_accepts : player_ui_ra_username_accepts,
                     NULL);
    (void)snprintf(player->nickname_text, sizeof(player->nickname_text), "%s", from);
}

/* The same editor for the SteamGridDB key (#2810). It opens empty: the key in use is not shown
   again, not even to be edited. */
static void player_ui_steam_key_open(PlayerUiNk *player) {
    player_ui_nickname_open(player, false, false);
    player->nickname_is_steam_key = true;
    player->nickname_return_focus = PLAYER_UI_ID_STEAM_ART_KEY;
    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text, NK_STEAM_ART_KEY_MAX,
                     player_ui_steam_key_accepts, NULL);
}

/* And for the text Find artwork searches for, opened on the text it holds. */
static void player_ui_steam_text_open(PlayerUiNk *player, const char *text) {
    player_ui_nickname_open(player, false, false);
    player->nickname_is_steam_text = true;
    player->nickname_return_focus = PLAYER_UI_ID_STEAM_ART_TEXT;
    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text, NK_STEAM_ART_TEXT_MAX - 1u,
                     player_ui_ra_password_accepts, NULL);
    (void)snprintf(player->nickname_text, sizeof(player->nickname_text), "%s", text);
}

/* What Done saves: the typed text without the spaces (U+0020) before and after
   it, so "  Kai " is "Kai" and a nickname of spaces alone is empty, which
   nk_nickname_valid refuses. The typed text itself is left as it is. */
static const char *player_ui_nickname_trimmed(const char *text, char *out, size_t cap) {
    size_t start = 0u, end = strlen(text);
    while (start < end && text[start] == ' ') start++;
    while (end > start && text[end - 1u] == ' ') end--;
    if (end - start >= cap) end = start + cap - 1u;
    memcpy(out, text + start, end - start);
    out[end - start] = '\0';
    return out;
}

static void player_ui_nickname_close(PlayerUiNk *player) {
    volatile char *text = player->nickname_text;
    player->text_box_press = false;
    player->nickname_open = false;
    player->nickname_is_server = false;
    player->nickname_is_local_play = false;
    player->nickname_is_port = false;
    player->nickname_is_ra_user = false;
    player->nickname_is_ra_password = false;
    player->nickname_is_steam_key = false;
    player->nickname_is_cheat_search = false;
    player->nickname_is_steam_text = false;
    player->nickname_refused = false;
    player->nickname_paste = UI_KEYBOARD_PASTE_WHOLE;
    /* The whole buffer: it may have held a password. */
    for (size_t i = 0u; i < sizeof(player->nickname_text); ++i) text[i] = '\0';
}

/* A physical keyboard types through the on-screen keyboard's rules (its filter
   and the 32-byte cap), and moves the focus to Done, so Enter after typing saves.
   Done still checks the whole rule (nk_nickname_valid). */
static void player_ui_nickname_type(PlayerUiNk *player, const char *text) {
    (void)ui_keyboard_type(&player->nickname_keyboard, text);
    player->nickname_focus = PLAYER_UI_ID_NICKNAME_SAVE;
    player->nickname_refused = false;
    player->nickname_paste = UI_KEYBOARD_PASTE_WHOLE;
}

/* Removes the last character, all of its UTF-8 bytes. */
static void player_ui_nickname_delete(PlayerUiNk *player) {
    (void)ui_keyboard_delete(&player->nickname_keyboard);
    player->nickname_focus = PLAYER_UI_ID_NICKNAME_SAVE;
    player->nickname_refused = false;
    player->nickname_paste = UI_KEYBOARD_PASTE_WHOLE;
}

/* Ctrl+V or PASTE in the editor (#4542): the clipboard's text, through the same filter and
   cap as typing (a password up to 255 bytes, a nickname 32), and focus to Done. */
static void player_ui_nickname_paste(PlayerUiNk *player) {
    player->nickname_paste = player_ui_paste_clipboard(&player->nickname_keyboard);
    player->nickname_focus = PLAYER_UI_ID_NICKNAME_SAVE;
    player->nickname_refused = false;
}

bool player_ui_nk_take_sign_in(PlayerUiNk *player, char *username, size_t username_cap,
                               char *password, size_t password_cap) {
    return player != NULL && player_ui_sign_in_take(&player->ra_form, username, username_cap,
                                                    password, password_cap);
}

bool player_ui_nk_take_steam_art_key(PlayerUiNk *player, char *key, size_t cap) {
    bool ok;
    if (key == NULL || cap == 0u) return false;
    key[0] = '\0';
    if (player == NULL) return false;
    ok = player->steam_art_key[0] != '\0' && strlen(player->steam_art_key) < cap;
    if (ok) memcpy(key, player->steam_art_key, strlen(player->steam_art_key) + 1u);
    nk_secure_zero(player->steam_art_key, sizeof(player->steam_art_key));
    return ok;
}

bool player_ui_nk_update_question_open(const PlayerUiNk *player) {
    return player != NULL && player->ready && player->update_question_pushed;
}

bool player_ui_nk_nickname_open(const PlayerUiNk *player) {
    /* The build queue can lie over the editor: until it closes, the keys are the queue's. */
    return player != NULL && player->ready && player->nickname_open && !player_ui_nk_queue_open(player);
}

/* Whether `route` is the page on the screen while `view` shows: a flow view (Settings, an
   error card) is drawn over the routes and leaves them as they were. */
static bool player_ui_route_shown(const PlayerUiNk *player, PlayerUiRoute route, PlayerView view) {
    return nk_ui_router_current(player->router) == route && !player_ui_nk_flow_view(view);
}

/* The find box is open and on the screen: only then does it take keys and text input. */
static bool player_ui_find_shown(const PlayerUiNk *player, PlayerView view) {
    if (view == VIEW_SETTINGS) return player->settings_search.text != NULL;
    return player->find_open && !player->library_menu && !player->library_filters &&
           player_ui_route_shown(player, PLAYER_UI_ROUTE_LIBRARY, view);
}

bool player_ui_nk_find_open(const PlayerUiNk *player) {
    return player != NULL && player->ready && player_ui_find_shown(player, player->last_view);
}

/* A text box (the find box, the nickname editor) takes what is typed: SDL's text
   input brings the characters, Backspace deletes one, Ctrl+V (Cmd+V on a Mac) pastes
   the clipboard's text (#4542), and a printable key is not also a shortcut (D, Q, E).
   A release is never the box's: the launcher's input must see it, or the key that opened
   the box stays down there and its next press does nothing (#5916).
   Returns true when the event was the box's. */
static bool player_ui_take_typing(PlayerUiNk *player, const SDL_Event *event,
                                  void (*type)(PlayerUiNk *, const char *),
                                  void (*erase)(PlayerUiNk *),
                                  void (*paste)(PlayerUiNk *)) {
    if (event->type == SDL_EVENT_TEXT_INPUT && event->text.text != NULL) {
        if (!player->typing_stale) type(player, event->text.text);
        return true;
    }
    if (event->type == SDL_EVENT_KEY_DOWN) {
        bool control = (event->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_ALT | SDL_KMOD_GUI)) != 0;
        if (!event->key.repeat) player->typing_key = event->key.key;
        player->typing_stale = event->key.key != player->typing_key;
        if (player->typing_stale) return true;
        if (event->key.key == SDLK_BACKSPACE) {
            erase(player);
            return true;
        }
        if (event->key.key == SDLK_V && (event->key.mod & SDL_KMOD_ALT) == 0 &&
            (event->key.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0) {
            /* One paste for each press: a held key's repeats paste nothing more. */
            if (!event->key.repeat) paste(player);
            return true;
        }
        if (!control && event->key.key >= 0x20u && event->key.key < 0x7Fu) return true;
    }
    return false;
}

/* Love All's list: Up, Down, held or not, and the page keys scroll it (it has one control,
   Back), and any scroll stops it rolling by itself. Under Settings or an editor it takes
   nothing. True when the event was the list's. */
static bool player_ui_love_all_take(PlayerUiNk *player, const NkUiEvent *translated) {
    NkUiScrollState state;
    bool vertical = translated->type == NK_UI_EV_NAV &&
                    (translated->dir == NK_UI_DIR_UP || translated->dir == NK_UI_DIR_DOWN);
    bool forward;
    float step;
    if (player->nickname_open ||
        !player_ui_route_shown(player, PLAYER_UI_ROUTE_LOVE_ALL, player->last_view)) {
        return false;
    }
    if (translated->type == NK_UI_EV_WHEEL || translated->type == NK_UI_EV_SCROLL) {
        player->love_all_rolling = false;
    }
    if (!translated->down || !(vertical || translated->type == NK_UI_EV_PAGE)) return false;
    player->love_all_rolling = false;
    if (nk_ui_scroll_state(player->ui, player_ui_love_all_list_id(), &state) &&
        state.max_offset > 0.0f) {
        forward = translated->dir == NK_UI_DIR_DOWN || translated->dir == NK_UI_DIR_RIGHT;
        step = translated->type == NK_UI_EV_PAGE ? state.viewport * 0.8f : 72.0f;
        /* Several in one frame add up. */
        if (!player->love_all_scroll_set) player->love_all_scroll = state.offset;
        player->love_all_scroll += forward ? step : -step;
        if (player->love_all_scroll > state.max_offset) player->love_all_scroll = state.max_offset;
        if (player->love_all_scroll < 0.0f) player->love_all_scroll = 0.0f;
        player->love_all_scroll_set = true;
    }
    return true;
}

int player_ui_nk_pad_face(const PlayerUiNk *player, const SDL_Event *event) {
    return player != NULL ? nk_ui_sdl_input_face(&player->input, event->gbutton.which,
                                                 event->gbutton.button)
                          : (int)event->gbutton.button;
}

/* The setting as the page left it: a change lets go of a Confirm or Back the pad still holds,
   so the press that made it is not taken again as the other one (#2576). */
static void player_ui_follow_confirm_button(PlayerUiNk *player, const PlayerApp *app) {
    NkUiEvent released[NK_UI_INPUT_MAX_EVENTS];
    size_t count = nk_ui_input_set_confirm_east(&player->input.input, app->settings.confirm_east,
                                                released, sizeof(released) / sizeof(released[0]));
    for (size_t i = 0u; i < count; ++i) nk_ui_push_event(player->ui, &released[i]);
}

/* A key or pad press as the launcher reads it (the same keys nk_ui_sdl_input gives Back and
   Select: Esc, which Backspace already is here, the pad's B; Enter, the pad's A; the two
   change places with the confirm button setting), for the
   code. Releases, repeats, the stick and the pointer are no press. */
static NkUiEvent player_ui_secret_press(const PlayerUiNk *player, const SDL_Event *event) {
    NkUiEvent press;
    memset(&press, 0, sizeof(press));
    press.type = NK_UI_EV_POINTER; /* no press */
    if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat) {
        press.down = true;
        switch (event->key.key) {
            case SDLK_UP: press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_UP; break;
            case SDLK_DOWN: press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_DOWN; break;
            case SDLK_LEFT: press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_LEFT; break;
            case SDLK_RIGHT: press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_RIGHT; break;
            case SDLK_ESCAPE: press.type = NK_UI_EV_BACK; break;
            case SDLK_RETURN:
            case SDLK_KP_ENTER: press.type = NK_UI_EV_ACTIVATE; break;
            default: press.type = NK_UI_EV_PAGE; break; /* another key: the code starts again */
        }
    } else if (event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) {
        press.down = true;
        switch (player_ui_nk_pad_face(player, event)) {
            case SDL_GAMEPAD_BUTTON_DPAD_UP: press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_UP; break;
            case SDL_GAMEPAD_BUTTON_DPAD_DOWN:
                press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_DOWN; break;
            case SDL_GAMEPAD_BUTTON_DPAD_LEFT:
                press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_LEFT; break;
            case SDL_GAMEPAD_BUTTON_DPAD_RIGHT:
                press.type = NK_UI_EV_NAV; press.dir = NK_UI_DIR_RIGHT; break;
            case SDL_GAMEPAD_BUTTON_EAST: press.type = NK_UI_EV_BACK; break;
            case SDL_GAMEPAD_BUTTON_SOUTH: press.type = NK_UI_EV_ACTIVATE; break;
            default: press.type = NK_UI_EV_PAGE; break;
        }
    }
    return press;
}

/* The classic cheat code (launcher_secret.h), from a controller or the keyboard only, in the
   launcher while no game starts or runs and no text box is open. True when the press is the
   code's alone: the B after the eight directions, and the A that completes it. */
bool player_ui_nk_take_secret(PlayerUiNk *player, const SDL_Event *event) {
    NkUiEvent press;
    if (player == NULL || event == NULL || !player->ready || !player->secret_allowed ||
        player->nickname_open || player_ui_nk_find_open(player)) {
        return false;
    }
    press = player_ui_secret_press(player, event);
    switch (launcher_secret_feed(&player->secret_detector, launcher_secret_key_for_event(&press),
                                 player_ui_nk_now_s(player))) {
        case LAUNCHER_SECRET_FOUND:
            player->secret_found = true;
            return true;
        case LAUNCHER_SECRET_SWALLOW:
            return true;
        case LAUNCHER_SECRET_PASS:
        default:
            return false;
    }
}

/* Whether (x, y) is on the text box the page shows: the find box's, or the nickname editor's. */
static bool player_ui_on_text_box(const PlayerUiNk *player, float x, float y) {
    NkUiRect box;
    return player->find_text_input &&
           nk_ui_element_rect(player->ui, player->nickname_open ? FLOW_ID_NICKNAME_FIELD
                                                                : player_ui_library_find_box(), &box) &&
           x >= box.x && x < box.x + box.w && y >= box.y && y < box.y + box.h;
}

/* The pages with a text box draw keys of their own, for a controller and for touch. Android's
   keyboard opened by itself on top of them, over Skip and Done, so there it waits for a tap on
   the box. A keyboard that is plugged in types into the box without it. */
static bool player_ui_keyboard_waits_for_tap(void) {
    return nk_platform_host_kind() == NK_HOST_ANDROID;
}

static void player_ui_start_text_input(SDL_Window *window) {
    if (!SDL_StartTextInput(window)) return;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (SDL_GetHintBoolean(SDL_HINT_ENABLE_SCREEN_KEYBOARD, false))
        puts("[PLAYER_UI_TEST] screen_keyboard_start");
#endif
}

static void player_ui_text_box_pointer(PlayerUiNk *player, const NkUiEvent *event) {
    const bool on_box = player_ui_on_text_box(player, event->x, event->y);
    if (event->down && !player->pointer_down) {
        player->text_box_press = on_box;
    } else if (!event->down && player->pointer_down) {
        if (!event->cancelled && player->text_box_press && on_box && player_ui_keyboard_waits_for_tap()) {
            (void)SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "1");
            player_ui_start_text_input(player->window);
        }
        player->text_box_press = false;
    }
}

/* A tap or click beside the card of "Add this game build?" closes it, as Back does. The press
   that opened the question began before it, so it never counts. */
static void player_ui_add_build_pointer(PlayerUiNk *player, const NkUiEvent *event) {
    const bool pressed = event->down && !player->pointer_down;
    const bool released = !event->down && player->pointer_down;
    player->pointer_down = event->down;
    if (nk_ui_router_current(player->router) != PLAYER_UI_ROUTE_ADD_BUILD) {
        player->add_build_press_beside = false;
        return;
    }
    if (pressed) {
        player->add_build_press_beside = player_ui_beside_flow_card(player->ui, event->x, event->y);
    } else if (released && player->add_build_press_beside) {
        player->add_build_press_beside = false;
        if (!event->cancelled && player_ui_beside_flow_card(player->ui, event->x, event->y))
            (void)nk_ui_router_pop(player->router);
    }
}

static void player_ui_game_back(PlayerUiNk *player) {
    PlayerUiGamePage closing = player->game_page;
    player->game_page = player->game_parent[closing];
    player->game_focus = player->game_return[closing];
}

/* With stay, what would leave the page is dropped (player_ui_nk_try_pad_button). */
static bool player_ui_take_event(PlayerUiNk *player, const SDL_Event *event, bool stay) {
    NkUiEvent translated[8];
    size_t count;
    double now_s;
    if (player == NULL || event == NULL) return false;
    if (event->type == SDL_EVENT_RENDER_DEVICE_RESET) {
        /* SDL3: after a device reset every texture must be made again (a Direct3D
           device lost to a driver reset or update). The backend drops its atlas, image
           and waves textures and the next frame uploads what it draws. */
        nk_ui_sdlr_reset(player->backend);
        return true;
    }
    if (!player->ready) return false;
    now_s = player_ui_nk_now_s(player);
    if (event->type == SDL_EVENT_KEY_UP) {
        player->typing_stale = false;
        /* Backspace's own release arrives as Esc's on a page where it is Back. */
        if (event->key.key == player->typing_key || event->key.key == SDLK_ESCAPE)
            player->typing_key = SDLK_UNKNOWN;
    }
    if (player_ui_nk_nickname_open(player)) {
        /* The nickname editor takes what is typed as the find box does; Esc or the
           pad's B is its Skip or Cancel, below. */
        if (player_ui_take_typing(player, event, player_ui_nickname_type,
                                  player_ui_nickname_delete, player_ui_nickname_paste)) {
            return true;
        }
    } else if (player_ui_nk_find_open(player)) {
        /* Esc or the pad's B clears and closes the find box, below. */
        if (player_ui_take_typing(player, event, player_ui_find_type, player_ui_find_delete,
                                  player_ui_find_paste)) {
            return true;
        }
    } else if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat &&
               player->last_view == VIEW_SETTINGS && !player->last_move_page && !player->last_performance_page &&
               (event->key.key == SDLK_SLASH ||
                (event->key.key == SDLK_F && (event->key.mod & SDL_KMOD_CTRL) != 0))) {
        player_ui_settings_search(player, true);
        return true;
    } else if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat &&
               /* Only on the library itself, not under Settings or a card (#5024). */
               player_ui_route_shown(player, PLAYER_UI_ROUTE_LIBRARY, player->last_view) &&
               player->library_game_total > 0u &&
               (event->key.key == SDLK_SLASH ||
                (event->key.key == SDLK_F && (event->key.mod & SDL_KMOD_CTRL) != 0))) {
        /* "/" or Ctrl+F opens the box from a hardware keyboard. */
        player_ui_find_open(player, true);
        return true;
    }
    count = nk_ui_sdl_input_translate(&player->input, event, now_s,
                                     translated,
                                     sizeof(translated) / sizeof(translated[0]));
    for (size_t i = 0u; i < count; ++i) {
        if (stay && (translated[i].type == NK_UI_EV_TAB || translated[i].type == NK_UI_EV_MENU ||
                     translated[i].type == NK_UI_EV_BACK)) {
            continue;
        }
        if (player->opening.page == PLAYER_OPEN_WELCOME && translated[i].type == NK_UI_EV_BACK)
            continue;
        if (player_ui_love_all_take(player, &translated[i])) continue;
        if (translated[i].type == NK_UI_EV_BACK && translated[i].down) {
            player->pending_sound = PLAYER_UI_SOUND_BACK;
        } else if (translated[i].type == NK_UI_EV_ACTIVATE && translated[i].down &&
                   !translated[i].repeat && player->pending_sound < 0) {
            player->pending_sound = PLAYER_UI_SOUND_CONFIRM;
        }
        if (translated[i].type == NK_UI_EV_BACK && player_ui_nk_nickname_open(player)) {
            /* The editor answers Back itself (Skip or Cancel); the routes stay. */
            if (translated[i].down) nk_ui_push_event(player->ui, &translated[i]);
        } else if (translated[i].type == NK_UI_EV_BACK &&
                   player_ui_route_shown(player, PLAYER_UI_ROUTE_TITLE, player->last_view) &&
                   player->game_page != PLAYER_UI_GAME_HOME) {
            if (translated[i].down) player_ui_game_back(player);
        } else if (translated[i].type == NK_UI_EV_BACK && player->library_filters &&
                   player_ui_route_shown(player, PLAYER_UI_ROUTE_LIBRARY, player->last_view)) {
            if (translated[i].down) {
                player->library_filters = false;
                nk_ui_focus(player->ui, PLAYER_UI_ID_LIBRARY_FILTER);
            }
        } else if (translated[i].type == NK_UI_EV_BACK && player->library_menu &&
                   player_ui_route_shown(player, PLAYER_UI_ROUTE_LIBRARY, player->last_view)) {
            if (translated[i].down) player->library_menu = false;
        } else if (translated[i].type == NK_UI_EV_BACK && player_ui_nk_find_open(player)) {
            if (translated[i].down) {
                if (player->settings_search.text) player_ui_settings_search(player, false);
                else player_ui_find_close(player);
            }
        } else if (translated[i].type == NK_UI_EV_BACK &&
                   nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_CHEATS && player->cheats_details) {
            if (translated[i].down) nk_ui_push_event(player->ui, &translated[i]);
        } else if (translated[i].type == NK_UI_EV_BACK &&
                   nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_SAVES &&
                   (player->saves_ask != PLAYER_UI_SAVES_ASK_NONE || player->saves_job != NULL)) {
            /* The Saves card's question, or a save on its way in, answers Back with Cancel and the
               card stays (docs/PLAYER_UI_DESIGN.md); the router would close it. */
            if (translated[i].down) nk_ui_push_event(player->ui, &translated[i]);
        } else if (translated[i].type == NK_UI_EV_BACK &&
                   nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_REMOVE &&
                   player->remove_no_backup != PLAYER_NO_BACKUP_NONE) {
            /* So does the removal's question about a backup that failed. */
            if (translated[i].down) nk_ui_push_event(player->ui, &translated[i]);
        } else if (translated[i].type == NK_UI_EV_BACK &&
                   nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_STEAM_ART) {
            /* Find artwork goes back a stage at a time (#2810). */
            if (translated[i].down) nk_ui_push_event(player->ui, &translated[i]);
        } else if (translated[i].type == NK_UI_EV_BACK && player->online_start_waiting) {
            if (translated[i].down) player->online_start_back = true;
        } else if (translated[i].type == NK_UI_EV_BACK) {
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            if (nk_ui_router_depth(player->router) == 1u) {
                /* The library, with no page to go back to: ask (#5343). */
                if (translated[i].down) {
                    player->leave_focus_pending =
                        nk_ui_router_push(player->router, PLAYER_UI_ROUTE_LEAVE);
                }
            } else {
                (void)nk_ui_router_handle_event(player->router, &translated[i]);
            }
        } else {
            if (translated[i].type == NK_UI_EV_POINTER) {
                player_ui_text_box_pointer(player, &translated[i]); /* before the next one: it reads pointer_down */
                player_ui_add_build_pointer(player, &translated[i]);
            }
            nk_ui_push_event(player->ui, &translated[i]);
        }
    }
    return true;
}

bool player_ui_nk_handle_event(PlayerUiNk *player, const SDL_Event *event) {
    return player_ui_take_event(player, event, false);
}

void player_ui_nk_hold_sticks(PlayerUiNk *player, bool hold) {
    if (player == NULL || !player->ready) return;
    nk_ui_input_hold_sticks(&player->input.input, hold, player_ui_nk_now_s(player));
}

bool player_ui_nk_try_pad_button(PlayerUiNk *player, const SDL_Event *event) {
    return player_ui_take_event(player, event, true);
}

/* A tapped Back on the prompt bar is the system's Back, so every view goes back the way it
   takes Android's back button (the host gives that key Esc's routes), and touch stays the
   active input. */
static void player_ui_push_system_back(const PlayerUiNk *player) {
    SDL_Event back;
    memset(&back, 0, sizeof(back));
    back.type = SDL_EVENT_KEY_DOWN;
    back.key.windowID = player->window != NULL ? SDL_GetWindowID(player->window) : 0u;
    back.key.key = SDLK_AC_BACK;
    back.key.scancode = SDL_SCANCODE_AC_BACK;
    back.key.down = true;
    (void)SDL_PushEvent(&back);
    back.type = SDL_EVENT_KEY_UP;
    back.key.down = false;
    (void)SDL_PushEvent(&back);
}

void player_ui_nk_note_window_focus(PlayerUiNk *player, bool focused) {
    if (player == NULL) return;
    player->window_unfocused = !focused;
    /* Someone who comes back to "Add this game build?" starts at Cancel again. */
    if (!focused && player->add_build_pushed) player->add_build_focus_pending = true;
}

/* Sounds follow the setting, and stay closed while a game starts or runs so its own
   audio is left alone: the launch starts the game's process only once they have let
   go of the device (player_ui_nk_launcher_audio_closed). */
static void player_ui_nk_follow_sounds(PlayerUiNk *player, const PlayerApp *app) {
    player_ui_sounds_set_enabled(player->sounds, player_app_ui_sounds_on(app) &&
                                                     !app->is_game_running &&
                                                     !app->launch_pending);
}

/* A clip that could not be read or decoded, or no audio device for it, is logged
   once by state, never with the game's path or title. A disc without one is not. */
static void player_ui_nk_report_snd0(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiSnd0State state = player_ui_snd0_state(player->snd0);
    if ((int)state == player->snd0_reported) return;
    player->snd0_reported = (int)state;
    if (state == PLAYER_UI_SND0_DAMAGED || state == PLAYER_UI_SND0_NO_DEVICE) {
        const char *code = state == PLAYER_UI_SND0_DAMAGED ? "GAME_MUSIC_DAMAGED"
                                                           : "GAME_MUSIC_NO_DEVICE";
        fprintf(stderr, "[PLAYER] %s: %s\n", code, player_ui_snd0_detail(player->snd0));
        player_dev_log_add(app, "audio", "%s: %s", code, player_ui_snd0_detail(player->snd0));
    }
}

void player_ui_nk_update_music(PlayerUiNk *player, PlayerApp *app) {
    PlayerUiMusicRequest request;
    PlayerUiMusicState state;
    if (player == NULL || app == NULL) return;
    /* The launch waits on the sounds as on the music, so they follow it here too. */
    player_ui_nk_follow_sounds(player, app);
    request.enabled = player_app_launcher_music_on(app);
    /* A game that is starting counts as running: the music fades out and lets go
       of the audio device before the launch starts the game's process. */
    request.in_launcher = !app->is_game_running && !app->launch_pending;
    request.focused = !player->window_unfocused;
    request.volume = app->settings.launcher_music_volume;
    {
        /* The open game page's own clip, at the Music volume; the launcher music
           pauses while one loads or plays, and picks up where it stopped. */
        PlayerUiSnd0Request clip;
        clip.enabled = player_app_launcher_game_music_on(app);
        clip.in_launcher = request.in_launcher;
        clip.focused = request.focused;
        clip.volume = request.volume;
        clip.iso_path = player->snd0_index < (size_t)(app->game_count > 0 ? app->game_count : 0)
                            ? app->games[player->snd0_index].iso_path
                            : NULL;
        player_ui_snd0_update(player->snd0, &clip, SDL_GetTicks());
        if (player_ui_snd0_quiets_music(player->snd0)) request.focused = false;
        player_ui_nk_report_snd0(player, app);
    }
    player_ui_music_update(player->music, &request, SDL_GetTicks());
    {
        uint32_t timeout_ms = player_ui_music_take_release_timeout(player->music);
        if (timeout_ms != 0u) {
            fprintf(stderr,
                    "[PLAYER] LAUNCHER_MUSIC_RELEASE_TIMEOUT: the audio device stopped taking "
                    "data; released after %u ms\n", (unsigned)timeout_ms);
            player_dev_log_add(app, "audio",
                               "LAUNCHER_MUSIC_RELEASE_TIMEOUT: the audio device stopped "
                               "taking data; released after %u ms", (unsigned)timeout_ms);
        }
    }
    state = player_ui_music_state(player->music);
    if ((int)state == player->music_reported) return;
    player->music_reported = (int)state;
    if (state == PLAYER_UI_MUSIC_MISSING || state == PLAYER_UI_MUSIC_DAMAGED ||
        state == PLAYER_UI_MUSIC_NO_DEVICE) {
        const char *code = state == PLAYER_UI_MUSIC_MISSING ? "LAUNCHER_MUSIC_MISSING"
                           : state == PLAYER_UI_MUSIC_DAMAGED ? "LAUNCHER_MUSIC_DAMAGED"
                                                              : "LAUNCHER_MUSIC_NO_DEVICE";
        fprintf(stderr, "[PLAYER] %s: %s\n", code, player_ui_music_detail(player->music));
        player_dev_log_add(app, "audio", "%s: %s", code, player_ui_music_detail(player->music));
    }
}

bool player_ui_nk_launcher_audio_closed(const PlayerUiNk *player) {
    return player == NULL || (!player_ui_music_holds_audio(player->music) &&
                              !player_ui_music_decoding(player->music) &&
                              !player_ui_snd0_holds_audio(player->snd0) &&
                              !player_ui_snd0_decoding(player->snd0) &&
                              !player_ui_sounds_hold_audio(player->sounds));
}

bool player_ui_nk_ui_sounds_hold_audio(const PlayerUiNk *player) {
    return player != NULL && player_ui_sounds_hold_audio(player->sounds);
}

bool player_ui_nk_music_decoding(const PlayerUiNk *player) {
    return player != NULL && player_ui_music_decoding(player->music);
}

int player_ui_nk_music_state(const PlayerUiNk *player) {
    return player != NULL ? (int)player_ui_music_state(player->music) : (int)PLAYER_UI_MUSIC_OFF;
}

const char *player_ui_nk_music_state_name(const PlayerUiNk *player) {
    return player_ui_music_state_name((PlayerUiMusicState)player_ui_nk_music_state(player));
}

const char *player_ui_nk_snd0_state_name(const PlayerUiNk *player) {
    return player_ui_snd0_state_name(player != NULL ? player_ui_snd0_state(player->snd0)
                                                    : PLAYER_UI_SND0_OFF);
}

void player_ui_nk_note_gamepad(PlayerUiNk *player, uint32_t which, bool connected) {
    SDL_Event event;
    if (player == NULL || !player->ready) return;
    memset(&event, 0, sizeof(event));
    event.type = connected ? SDL_EVENT_GAMEPAD_ADDED : SDL_EVENT_GAMEPAD_REMOVED;
    event.gdevice.which = (SDL_JoystickID)which;
    (void)player_ui_nk_handle_event(player, &event);
}

void player_ui_nk_let_go(PlayerUiNk *player) {
    NkUiEvent stopped[NK_UI_INPUT_MAX_EVENTS];
    NkUiSdlInput *input;
    size_t count;
    if (player == NULL || !player->ready) return;
    input = &player->input;
    /* The right stick's push is the one state the UI keeps itself. */
    count = nk_ui_input_scroll(&input->input, 0.0f, input->input.scroll_device,
                               nk_ui_input_last_family(&input->input), stopped,
                               sizeof(stopped) / sizeof(stopped[0]));
    for (size_t i = 0u; i < count; ++i) nk_ui_push_event(player->ui, &stopped[i]);
    nk_ui_input_reset(&input->input);
    input->stick_x = input->stick_y = 0.0f;
    input->trigger_down[0] = input->trigger_down[1] = false;
}

void player_ui_nk_note_host_press(PlayerUiNk *player, const SDL_Event *event) {
    NkUiEvent noted[NK_UI_INPUT_MAX_EVENTS];
    size_t count;
    if (player == NULL || event == NULL || !player->ready) return;
    count = nk_ui_sdl_input_host_press(&player->input, event, noted,
                                       sizeof(noted) / sizeof(noted[0]));
    for (size_t i = 0u; i < count; ++i) nk_ui_push_event(player->ui, &noted[i]);
}

/* A disc ID can name several images. The date and version belong to this run,
   not to the library entry's last-played time. */
static bool player_ui_device_test(NkUi *ui, const GameRecord *game, const char *version,
                                  PlayerUiTitleModel *model) {
    const NkDeviceTest *test = &game->device_test;
    NkSemver current, previous;
    char date[96], earlier[96], line[512], stopped[160];
    if (!test->outcome[0] || !game->content_sha1[0] || strcmp(test->sha1, game->content_sha1) ||
        strcmp(test->version, version) || !nk_semver_parse(version, &current) ||
        !scr_local_date(ui, test->date, date, sizeof(date), NULL)) return false;

    const char *result;
    if (!strcmp(test->outcome, "stopped")) {
        if (!test->stop[0]) return false;
        for (const char *p = test->stop; *p; p++)
            if (!isalnum((unsigned char)*p) && *p != '-' && *p != '_') return false;
        if (!model) return true;
        snprintf(stopped, sizeof(stopped), NK_UI_STR(TITLE_LAST_STOP), test->stop);
        result = stopped;
        if (nk_semver_parse(test->ran_version, &previous) &&
            nk_semver_compare(&previous, &current) < 0 && strcmp(test->ran_date, test->date) <= 0 &&
            scr_local_date(ui, test->ran_date, earlier, sizeof(earlier), NULL)) {
            snprintf(line, sizeof(line), NK_UI_STR(TITLE_RAN_BEFORE), test->ran_version, earlier);
            model->earlier_run = nk_ui_frame_text(ui, line);
        }
    } else if (test->stop[0]) {
        return false;
    } else if (!strcmp(test->outcome, "frame")) {
        result = NK_UI_STR(TITLE_FIRST_FRAME);
    } else if (!strcmp(test->outcome, "started")) {
        result = NK_UI_STR(TITLE_GAME_STARTED);
    } else {
        return false;
    }
    if (!model) return true;
    snprintf(line, sizeof(line), NK_UI_STR(TITLE_DEVICE_TEST), date, version, result);
    model->device_result = nk_ui_frame_text(ui, line);
    return true;
}

static bool player_ui_has_seen_boot(const GameRecord *game) {
    return game != NULL && (game->status == NK_STATUS_BOOTS ||
                            game->status == NK_STATUS_PLAYABLE);
}

/* The project's own showcase demos carry project-drawn pictures. */
static unsigned player_ui_art_kind(const GameRecord *game) {
    if (!player_game_is_showcase(game)) return NK_UI_ART_NONE;
    if (strcmp(game->title_id, "showcase-scene-v1") == 0) return NK_UI_ART_SHOWCASE_SCENE;
    if (strcmp(game->title_id, "showcase-breakout-v1") == 0) return NK_UI_ART_SHOWCASE_BREAKOUT;
    return NK_UI_ART_NONE;
}

/* The play mode on a title (#2055; src/rt/ace.h): the library card's badge, and for the open
   title the ENHANCEMENTS card's buttons, its line and the last session's line. */
static void player_ui_title_ace(PlayerUiNk *player, const PlayerApp *app, int index,
                                PlayerUiTitle *out) {
    const GameRecord *game = &app->games[index];
    PlayerPlayResolved play;
    player_play_resolve(&app->settings, game->disc_id, &play);
    bool smooth_wanted = play.on && play.part[PLAYER_PART_SMOOTH] != 0;
    player_play_apply_logic_60(&play, out->enhancement_on);
    /* A start with cheats or mods on isn't Authentic, and the page doesn't call it that (#6091). No words
       are decided for mods alone: the button is just "Play mode" then, with no sentence under it. */
    const unsigned changes = player_app_run_changes(app);
    const bool altered = play.mode == PLAYER_PLAY_AUTHENTIC && !player_run_is_authentic(play.mode, changes);
    out->with_cheats = (changes & PLAYER_RUN_CHEATS) != 0u;
    out->with_mods = (changes & PLAYER_RUN_MODS) != 0u;
    out->ace_shown = !out->is_demo;
    out->own_settings = !out->is_demo && player_app_has_game_settings(app, game->disc_id);
    out->ace_in_effect = play.on;
    out->play_badge = out->is_demo ? NULL
                    : play.mode == PLAYER_PLAY_ACE ? NK_UI_STR(ADAPTER_MODE_ACE)
                    : play.mode == PLAYER_PLAY_ENHANCED ? NK_UI_STR(ADAPTER_MODE_ENHANCED) : NULL;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (index >= 0 && index < PLAYER_UI_TITLE_CAP) {
        /* The library card's badge and the title's own choice, printed when either changes. */
        char reported[sizeof(player->play_reported[0])];
        const char *badge = out->play_badge != NULL ? out->play_badge : "none";
        snprintf(reported, sizeof(reported), "%s|%d", badge, (int)play.chosen);
        if (strcmp(player->play_reported[index], reported) != 0) {
            snprintf(player->play_reported[index], sizeof(player->play_reported[index]), "%s",
                     reported);
            printf("[PLAYER_UI_TEST] next_ui_play_badge index=%d disc=%s badge=%s chosen=%s\n",
                   index, game->disc_id, badge, player_play_mode_name(play.chosen));
        }
    }
#endif
    switch (play.chosen) {
        case PLAYER_PLAY_AUTHENTIC:
            out->ace_label = altered ? NK_UI_STR(ADAPTER_TITLE_MODE_CHEATS)
                                     : NK_UI_STR(ADAPTER_TITLE_MODE_AUTHENTIC);
            break;
        case PLAYER_PLAY_ENHANCED: out->ace_label = NK_UI_STR(ADAPTER_TITLE_MODE_ENHANCED); break;
        case PLAYER_PLAY_ACE: out->ace_label = NK_UI_STR(ADAPTER_TITLE_MODE_ACE); break;
        default:
            out->ace_label = play.on ? NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_ENHANCED)
                             : altered ? NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_CHEATS)
                                     : NK_UI_STR(ADAPTER_TITLE_MODE_LIBRARY_AUTHENTIC);
            break;
    }
    if (altered && !out->with_cheats) out->ace_label = NK_UI_STR(TITLE_PLAY_MODE);
    out->ace_enabled = out->ace_shown && !app->launch_pending && !app->is_game_running &&
        !(app->build_session.is_building &&
          strcmp(app->build_session.disc_id, game->disc_id) == 0);
    out->options_shown = out->ace_shown;
    out->options_enabled = out->ace_enabled;
    out->ace_line = "";
    out->ace_last_session = "";
    out->package_notice = "";
    /* The 60 FPS switch is Ace's own part: it shows while Ace is in effect (the session flag
       makes a title on Enhanced with a usable package run as Ace). Authentic is the game as
       released, with no 60 FPS game logic. */
    if (play.mode == PLAYER_PLAY_AUTHENTIC) {
        out->enhancement_shown = false;
        out->enhancement_enabled = false;
        out->enhancement_on = false;
    } else if (play.mode != PLAYER_PLAY_ACE && !out->enhancement_session) {
        out->enhancement_shown = false;
    }
    if (index != app->selected_game_index || !out->ace_shown) return;
    player_app_title_package_notice(app, index, player->package_notice,
                                    sizeof(player->package_notice));
    out->package_notice = player->package_notice;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (strcmp(player->package_notice_reported, out->package_notice) != 0) {
        snprintf(player->package_notice_reported, sizeof(player->package_notice_reported), "%s",
                 out->package_notice);
        printf("[PLAYER_UI_TEST] next_ui_package_notice disc=%s line=%s\n", game->disc_id,
               out->package_notice);
    }
#endif
    if (play.mode == PLAYER_PLAY_AUTHENTIC) {
        out->ace_line = !altered ? NK_UI_STR(ADAPTER_TITLE_AUTHENTIC_DESCRIPTION)
                        : out->with_cheats ? NK_UI_STR(ADAPTER_TITLE_CHEATS_DESCRIPTION) : "";
    } else {
        /* Every part: each as long as its part[64], with the ", " before it. */
        char words[PLAYER_PART_COUNT * (64 + 2)] = "";
        size_t used = 0;
        size_t count = 0;
        for (int p = 0; p < PLAYER_PART_COUNT; p++) {
            const PlayerEnhancedPartInfo *info = player_enhanced_part(p);
            char part[64];
            if (info == NULL || play.part[p] == 0) continue;
            if (p == PLAYER_PART_WIDE_SHAPE && play.part[PLAYER_PART_WIDE] == 0) continue;
            /* "16x texture filtering" for a part with levels, else "crisp system text". */
            if (info->value_count > 2) {
                snprintf(part, sizeof(part), NK_UI_STR(ADAPTER_TITLE_PART_WITH_VALUE),
                         player_enhanced_part_label(p, play.part[p]),
                         info->name);
            } else {
                snprintf(part, sizeof(part), "%s", info->name);
            }
            /* Lower case, but for a "2D" and "HDR": the Smart 2D filter reads "smart 2D filter". */
            for (char *c = part; *c; c++) {
                if (strncmp(c, "HDR", 3u) == 0) {
                    c += 2;
                    continue;
                }
                if (*c == 'D' && c > part && c[-1] >= '0' && c[-1] <= '9') continue;
                *c = (char)tolower((unsigned char)*c);
            }
            int n = snprintf(words + used, sizeof(words) - used, "%s%s", count ? ", " : "", part);
            if (n < 0 || used + (size_t)n >= sizeof(words)) break;
            used += (size_t)n;
            count++;
        }
        bool ace = play.mode == PLAYER_PLAY_ACE;
        /* Smooth motion turned on, but off for this launch: the line says why (contract
           10.5), as the launch line carries smooth=off. */
        bool smooth_held = smooth_wanted && play.logic_60;
        /* Wider culling on with a culling package the player cannot use (contract 11.3.6):
           the launch keeps the title's other build, and the line says why by name. */
        const char *cull_problem = player_app_title_cull_problem(app, index);
        snprintf(player->ace_line, sizeof(player->ace_line), NK_UI_STR(ADAPTER_TITLE_ENHANCED_SUMMARY),
                 ace ? NK_UI_STR(ADAPTER_MODE_ACE_DESCRIPTION)
                     : NK_UI_STR(ADAPTER_MODE_ENHANCED_DESCRIPTION),
                 ace ? NK_UI_STR(ADAPTER_MODE_ACE) : NK_UI_STR(ADAPTER_MODE_ENHANCED),
                 ace && out->enhancement_on ? NK_UI_STR(ADAPTER_TITLE_LOGIC_60) : "",
                 ace && out->enhancement_on && count ? ", " : "",
                 count ? words : (ace && out->enhancement_on ? "" : NK_UI_STR(ADAPTER_TITLE_ALL_PARTS_OFF)),
                 !smooth_held ? "" : player_ui_host() == NK_HOST_ANDROID
                     ? NK_UI_STR(ADAPTER_TITLE_SMOOTH_HELD_ANDROID) : NK_UI_STR(ADAPTER_TITLE_SMOOTH_HELD),
                 cull_problem[0] ? NK_UI_STR(ADAPTER_TITLE_CULL_UNSUPPORTED) : "",
                 cull_problem);
        out->ace_line = player->ace_line;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (strcmp(player->ace_line_reported, out->ace_line) != 0) {
        snprintf(player->ace_line_reported, sizeof(player->ace_line_reported), "%s",
                 out->ace_line);
        printf("[PLAYER_UI_TEST] next_ui_title_play_line disc=%s line=%s\n", game->disc_id,
               out->ace_line);
        printf("[PLAYER_UI_TEST] next_ui_title_play_button disc=%s label=%s\n", game->disc_id,
               out->ace_label);
    }
#endif
    {
        double now_s = player_ui_nk_now_s(player);
        if (strcmp(player->ace_last_disc, game->disc_id) != 0 || now_s - player->ace_last_read_s >= 2.0) {
            snprintf(player->ace_last_disc, sizeof(player->ace_last_disc), "%s", game->disc_id);
            player->ace_last_read_s = now_s;
            (void)player_app_ace_last_session(app, index, player->ace_last_session,
                                              sizeof(player->ace_last_session));
        }
        out->ace_last_session = player->ace_last_session;
    }
}

/* How often an open title page looks at the inbox again. A look whose file metadata
   matches the last finished check reuses it once every file it read opens again: it
   hashes only the inbox's identity record, and reads the library file. */
#define PLAYER_UI_INBOX_RECHECK_MS 2000u

static bool player_ui_nk_inbox_cancelled(void *user) {
    return SDL_GetAtomicInt(&((PlayerUiInboxJob *)user)->cancel) != 0;
}

static void player_ui_nk_inbox_rechecking(void *user) {
    SDL_SetAtomicInt(&((PlayerUiInboxJob *)user)->rechecking, 1);
}

static int SDLCALL player_ui_nk_inbox_worker(void *userdata) {
    PlayerUiInboxJob *job = userdata;
    job->copy = player_android_inbox_check(job->inbox, job->root, job->library, &job->game,
                                           player_ui_nk_inbox_cancelled,
                                           player_ui_nk_inbox_rechecking, job,
                                           &job->previous, &job->report);
    SDL_SetAtomicInt(&job->done, 1);
    return 0;
}

/* A check that could not start still ends with an answer (#5924), and the page's next turn tries
   again. */
static void player_ui_nk_inbox_not_checked(PlayerUiNk *player, const GameRecord *game) {
    player->inbox_check.game = *game;
    memset(&player->inbox_check.report, 0, sizeof(player->inbox_check.report));
    player->inbox_check.copy = NK_INBOX_UNAVAILABLE;
    player->inbox_check.report_file_serial = player->inbox_check.file_serial;
    player->inbox_check.report_valid = true;
    player->inbox_check.checked_this_visit = true;
    player_ui_nk_request_present(player);
}

/* Called by the event loop, outside layout and painting. Leaving the page, or a
 * different game's page, cancels the check; only a check of this visit's game is
 * ever shown. */
/* Whether the open game's page offers its build, one log line for each change, on a host with a
   package inbox. A build is offered once its button is there and has the focus. The emulator smoke
   (tools/android_test_runner.py) presses Enter by it. */
static void player_ui_log_android_page(PlayerUiNk *player, const PlayerUiTitle *title,
                                       const char *disc_id, bool import_ready) {
    char line[sizeof(player->inbox_check.logged)];
    bool inbox = nk_platform_android_package_inbox() != NULL;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    inbox = inbox || getenv("NK_UI_TEST_ANDROID_TITLE") != NULL;
#endif
    if (!inbox) return;
    const char *build = "none";
    switch (title->package_state) {
    case PLAYER_UI_PACKAGE_CHECKING: build = "checking"; break;
    case PLAYER_UI_PACKAGE_CHECK_FAILED: build = "check_failed"; break;
    case PLAYER_UI_PACKAGE_READY: build = "installed"; break;
    case PLAYER_UI_PACKAGE_MISSING:
        if (import_ready)
            build = nk_ui_focused(player->ui) == PLAYER_UI_ID_TITLE_PRIMARY ? "offered" : "ready";
        break;
    default: build = "busy"; break; /* its game starts or runs, or a build of it does */
    }
    snprintf(line, sizeof(line), "disc_id=%s build=%s", disc_id, build);
    if (strcmp(line, player->inbox_check.logged) == 0) return;
    memcpy(player->inbox_check.logged, line, sizeof(line));
    printf("[PLAYER] ANDROID_GAME_PAGE %s\n", line);
}

bool player_ui_nk_inbox_changed(const PlayerUiNk *player) {
    PlayerUiInboxJob *job = player->inbox_check.job;
    return job && !SDL_GetAtomicInt(&job->cancel) && SDL_GetAtomicInt(&job->rechecking);
}

void player_ui_nk_update_inbox(PlayerUiNk *player, const PlayerApp *app) {
    if (player && nk_ui_router_current(player->router) != PLAYER_UI_ROUTE_TITLE)
        player->inbox_check.logged[0] = '\0';
    /* Only a host with a package inbox (nk_platform_android_package_inbox) checks one. */
    if (!player || !nk_platform_android_package_inbox()) return;
    uint64_t now = SDL_GetTicks();
    int index = nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_TITLE
        ? player_app_resolve_game(app, &player->title_game) : -1;
    bool on_page = index >= 0;
    const GameRecord *game = on_page ? &app->games[index] : NULL;
    PlayerUiInboxJob *job = player->inbox_check.job;
    if (!on_page) {
        player->inbox_check.visit = false;
        player->inbox_check.checked_this_visit = false;
    }
    if (job) {
        if (!on_page || !player_android_inbox_same_game(&job->game, game))
            SDL_SetAtomicInt(&job->cancel, 1);
        if (!SDL_GetAtomicInt(&job->done)) {
            if (player_ui_nk_inbox_changed(player) &&
                player_android_inbox_changed(&player->inbox_check.report,
                                             &player->inbox_check.checked_this_visit))
                player_ui_nk_request_present(player);
            return;
        }
        SDL_WaitThread(job->thread, NULL);
        if (!SDL_GetAtomicInt(&job->cancel) && job->report.result != NK_ANDROID_INBOX_CANCELLED) {
            /* The page says nothing about a folder it can't read; the log says it once, not on
               every look or every page (#5902). */
            if (player_android_inbox_log_unreadable(&job->report,
                                                    &player->inbox_check.unreadable_logged))
                fprintf(stderr, "[PLAYER] The package-import folder can't be read, so it was not "
                                "checked for builds.\n");
            player->inbox_check.game = job->game;
            player->inbox_check.report = job->report;
            player->inbox_check.copy = job->copy;
            player->inbox_check.report_file_serial = job->file_serial;
            player->inbox_check.report_valid = true;
            player->inbox_check.checked_this_visit = true;
            /* A slow failed comparison must not go straight back into another check. */
            player->inbox_check.next_ms = now + PLAYER_UI_INBOX_RECHECK_MS;
            player_ui_nk_request_present(player);
        }
        free(job);
        player->inbox_check.job = NULL;
    }
    if (!on_page) return;
    bool same = player->inbox_check.report_valid &&
                player_android_inbox_same_game(&player->inbox_check.game, game);
    if (!same) player->inbox_check.checked_this_visit = false;
    /* An exported file was just unpacked into the inbox (#4212): look again at once, not at the
       next two-second turn, so the page reaches its ready notice without waiting. */
    if (player->inbox_check.file_serial != app->android_file.finished_serial) {
        player->inbox_check.checked_this_visit = false;
        player->inbox_check.file_serial = app->android_file.finished_serial;
        player->inbox_check.next_ms = 0u;
    }
    if (player->inbox_check.visit && player->inbox_check.checked_this_visit &&
        now < player->inbox_check.next_ms) return;
    player->inbox_check.visit = true;
    player->inbox_check.next_ms = now + PLAYER_UI_INBOX_RECHECK_MS;
    job = (PlayerUiInboxJob *)calloc(1, sizeof(*job));
    if (!job) {
        player_ui_nk_inbox_not_checked(player, game);
        return;
    }
    job->game = *game;
    job->file_serial = app->android_file.finished_serial;
    job->inbox = nk_platform_android_package_inbox();
    if (same) job->previous = player->inbox_check.report;
    if (!job->inbox || !player_app_data_root(app, job->root, sizeof(job->root)) ||
        !player_android_inbox_library_path(app, job->library, sizeof(job->library))) {
        free(job);
        player_ui_nk_inbox_not_checked(player, game);
        return;
    }
    SDL_SetAtomicInt(&job->done, 0);
    SDL_SetAtomicInt(&job->cancel, 0);
    SDL_SetAtomicInt(&job->rechecking, 0);
    job->thread = SDL_CreateThread(player_ui_nk_inbox_worker, NULL, job);
    if (!job->thread) {
        fprintf(stderr, "[PLAYER] Could not start inbox check.\n");
        free(job);
        player_ui_nk_inbox_not_checked(player, game);
        return;
    }
    player->inbox_check.job = job;
}

/* On the worker: whether to stop, asked before each folder and each block of a file. */
static bool player_ui_older_saves_cancelled(void *user) {
    PlayerUiOlderSavesJob *job = (PlayerUiOlderSavesJob *)user;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (!SDL_SetAtomicInt(&job->asked, 1) && getenv("NK_UI_TEST_HOLD_OLDER_SAVES") != NULL) {
        /* Held at its first folder until the player stops it, as on a very slow disk. */
        while (!SDL_GetAtomicInt(&job->cancel)) SDL_Delay(5u);
    }
#endif
    return SDL_GetAtomicInt(&job->cancel) != 0;
}

static int SDLCALL player_ui_older_saves_worker(void *userdata) {
    PlayerUiOlderSavesJob *job = (PlayerUiOlderSavesJob *)userdata;
    SDL_Event event;
    player_older_saves_check_run(&job->check);
    SDL_SetAtomicInt(&job->done, 1);
    /* An idle launcher waits for an event. This one only wakes it: `job` may be gone by then. */
    SDL_zero(event);
    event.type = SDL_EVENT_USER;
    event.user.code = -1;
    (void)SDL_PushEvent(&event);
    return 0;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* From the UI thread, so the line never lands inside another. */
static void player_ui_older_saves_report(PlayerUiOlderSavesJob *job) {
    if (job->asked_reported || !SDL_GetAtomicInt(&job->asked)) return;
    job->asked_reported = true;
    printf("[PLAYER_UI_TEST] older_saves reading frames=%u\n", (unsigned)job->frames);
}
#endif

void player_ui_nk_stop_older_saves(PlayerUiNk *player) {
    PlayerUiOlderSavesJob *job = player ? player->older_saves_job : NULL;
    if (player) player_ui_saves_read_stop(player);
    if (!job) return;
    SDL_SetAtomicInt(&job->cancel, 1);
    SDL_WaitThread(job->thread, NULL);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    player_ui_older_saves_report(job);
    printf("[PLAYER_UI_TEST] older_saves stopped\n");
#endif
    player_older_saves_check_release(&job->check);
    free(job);
    player->older_saves_job = NULL;
}

void player_ui_nk_update_older_saves(PlayerUiNk *player, PlayerApp *app) {
    if (!player || !app) return;
    PlayerUiOlderSavesJob *job = player->older_saves_job;
    if (job) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        player_ui_older_saves_report(job);
#endif
        if (!SDL_GetAtomicInt(&job->done)) return;
        SDL_WaitThread(job->thread, NULL);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        player_ui_older_saves_report(job);
#endif
        player_app_older_saves_check_finish(app, &job->check, !app->older_saves_announced);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        printf("[PLAYER_UI_TEST] older_saves found=%u\n", (unsigned)app->older_save_count);
#endif
        free(job);
        player->older_saves_job = NULL;
        player_ui_nk_request_present(player);
    }
    if (!player_app_older_saves_check_due(app, player->presented_count)) return;
    job = (PlayerUiOlderSavesJob *)calloc(1, sizeof(*job));
    if (!job) return;
    job->check.stop = player_ui_older_saves_cancelled;
    job->check.stop_context = job;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    job->frames = player->presented_count;
#endif
    job->thread = SDL_CreateThread(player_ui_older_saves_worker, NULL, job);
    if (!job->thread) {
        /* Without a worker the look runs once here, as it did before the window opened. */
        fprintf(stderr, "[PLAYER] The check for older saves has no worker (%s); checking now.\n",
                SDL_GetError());
        free(job);
        player_app_check_older_saves(app, !app->older_saves_announced);
        return;
    }
    player->older_saves_job = job;
}

/* Only the live launch gate can offer Import. A worker result explains a
   missing copy, but cannot authorize one after either record disappears. */
static NkInboxCopy player_ui_inbox_copy(const PlayerUiNk *player, const GameRecord *game,
                                        bool import_ready) {
    if (import_ready) return NK_INBOX_READY;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* The regression run's Android page: its import folder is the one NK_UI_TEST_ANDROID_INBOX
       names, read as the worker reads the app's, or an empty stand-in. */
    if (getenv("NK_UI_TEST_ANDROID_TITLE")) {
        const char *inbox = getenv("NK_UI_TEST_ANDROID_INBOX");
        return inbox ? nk_title_manifest_inspect_inbox(inbox, game->disc_id) : NK_INBOX_EMPTY;
    }
#endif
    if (!nk_platform_android_package_inbox()) return NK_INBOX_UNAVAILABLE;
    if (!player->inbox_check.checked_this_visit ||
        !player_android_inbox_same_game(&player->inbox_check.game, game))
        return NK_INBOX_PENDING;
    return player_ui_inbox_answer(player->inbox_check.report.result, player->inbox_check.copy);
}

static PlayerUiPrimaryAction player_ui_fill_title(PlayerUiNk *player,
                                                   const PlayerApp *app,
                                                   int index, bool on_title_page,
                                                   bool can_build, PlayerUiTitle *out,
                                                   PlayerUiTitleModel *page) {
    const GameRecord *game;
    NkRuntimePackageStatus package_status;
    const char *reason;
    bool package_ready;
    bool checking;
    bool check_failed;
    bool starting;
    bool running;
    const PlayerPreflightCheck *build_blocker;
    bool unrecorded;
    PlayerUiPrimaryAction primary = PLAYER_UI_PRIMARY_NONE;
    if (player == NULL || app == NULL || out == NULL || index < 0 ||
        index >= app->game_count || index >= (int)PLAYER_UI_TITLE_CAP) {
        return primary;
    }
    game = &app->games[index];
    const bool tested = player_ui_device_test(player->ui, game, app->player_version, page);
    unrecorded = game->is_experimental && !tested;
    package_status = player_app_cached_runtime_package_status(app, game);
    package_ready = player_app_cached_game_has_runtime(app, game);
    checking = player_app_runtime_package_check_pending(app, game);
    if (on_title_page && can_build && !package_ready &&
        app->program_check.program == PLAYER_PROGRAM_PAGE &&
        (!player_app_package_build_input(app, index) ||
         !strcmp(app->program_check.image.iso_path, game->iso_path))) checking = true;
    check_failed = player_app_runtime_package_check_failed(app, game);
    reason = player_app_runtime_package_reason(app, game);
    /* This title is the game being started or the one that runs now. A game
       whose window is not up yet is still starting. */
    starting = player_app_game_is_starting(app, index);
    running = player_app_game_is_running(app, index);
    player_library_status_text(package_ready, checking, check_failed,
                               game->assets_staged,
                               game->extracted_asset_count, reason,
                               player->status_text[index],
                               sizeof(player->status_text[index]));
    out->title = game->title_name;
    out->disc_id = game->disc_id;
    out->render_notice = player_app_render_card_notice(app, game->disc_id);
    player_ui_library_status(out, nk_ui_theme(player->ui), package_ready, unrecorded,
                             player_ui_has_seen_boot(game));
    out->library_status_detail = package_ready || checking
        ? "" : player->status_text[index];
    /* The package card's text follows the package, not the primary action
       (#1297): a ready package stays ready while its game runs. */
    out->saves_move_active = starting && app->launch_pending && app->stick_move_active;
    out->saves_move_cancelling = out->saves_move_active && app->stick_move_cancel_requested;
    out->saves_move_done = out->saves_move_active ? (unsigned long)app->stick_move_done : 0ul;
    out->saves_move_total = out->saves_move_active ? (unsigned long)app->stick_move_total : 0ul;
    if (starting) {
        out->package_state = PLAYER_UI_PACKAGE_STARTING;
    } else if (running) {
        out->package_state = player_app_game_stopping(app) ? PLAYER_UI_PACKAGE_STOPPING
                                                           : PLAYER_UI_PACKAGE_RUNNING;
    } else if (app->build_session.is_building &&
               !player_app_build_session_is_android_export(app) &&
               strcmp(app->build_session.disc_id, game->disc_id) == 0 &&
               strcmp(app->build_session.enhancement_package_id,
                      game->enhancement_package_id) == 0) {
        /* A build of the other variant, or for Android, is not this package's build. */
        out->package_state = PLAYER_UI_PACKAGE_BUILDING;
    } else if (package_ready) {
        out->package_state = PLAYER_UI_PACKAGE_READY;
    } else if (check_failed && !checking) {
        /* A failed check leaves the status unknown: it is the failure, with
           its retry, not a check still running (#2071). */
        out->package_state = PLAYER_UI_PACKAGE_CHECK_FAILED;
    } else if (checking || package_status == NK_RUNTIME_PACKAGE_UNKNOWN) {
        out->package_state = PLAYER_UI_PACKAGE_CHECKING;
    } else {
        out->package_state = PLAYER_UI_PACKAGE_MISSING;
    }
    bool android_import_ready = package_status == NK_RUNTIME_PACKAGE_MISSING &&
        !checking && !check_failed && !starting && !running &&
        on_title_page &&
        index == app->selected_game_index && player_app_android_package_available(app, game);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* The regression run's Android page with a build in the inbox (a PC has none). */
    const char *test_android = getenv("NK_UI_TEST_ANDROID_TITLE");
    if (test_android && strcmp(test_android, "offered") == 0)
        android_import_ready = on_title_page && package_status == NK_RUNTIME_PACKAGE_MISSING && !checking;
#endif
    build_blocker = (!can_build || package_ready || checking || check_failed || starting || running ||
                     android_import_ready)
        ? NULL : player_app_package_build_preflight_blocker(app, index);
    out->build_preflight_message = build_blocker
        ? player_preflight_plain_message(build_blocker) : "";
    out->build_preflight_folder = build_blocker
        ? app->package_build_preflight.action_folder : "";
    /* The disc's executable is encrypted: the player decrypts it from the
       disc (#295). The title screen shows this only while the package still
       needs it. */
    out->input_note =
        can_build && player_ui_host_is_pc(nk_platform_host_kind()) && !android_import_ready &&
        game->executable_eboot_kind == NK_ISO_EXEC_PSP_ENCRYPTED &&
        game->executable_selection == NK_ISO_EXEC_SELECTION_NONE
            ? NK_UI_STR(ADAPTER_TITLE_DECRYPT_LOCALLY)
            : "";
    if (starting) {
        out->library_status = NK_UI_STR(ADAPTER_LIBRARY_STARTING);
        out->status_rgba = PLAYER_UI_INFO;
        out->status_marker = "◆";
    } else if (out->package_state == PLAYER_UI_PACKAGE_CHECKING && !unrecorded) {
        /* Launcher review B4: until the background check has looked at the
           package, the card does not know it needs setup. */
        out->library_status = NK_UI_STR(ADAPTER_LIBRARY_CHECKING);
        out->status_rgba = PLAYER_UI_INFO;
        out->status_marker = "◆";
    } else if (running && player_app_game_stopping(app)) {
        out->library_status = NK_UI_STR(ADAPTER_LIBRARY_STOPPING);
        out->status_rgba = PLAYER_UI_INFO;
        out->status_marker = "◆";
    } else if (running) {
        out->library_status = NK_UI_STR(ADAPTER_LIBRARY_RUNNING);
        out->status_rgba = PLAYER_UI_READY;
        out->status_marker = "●";
    }
    /* An older Nakagawa built this package: it still
       plays, and the cards say what a rebuild would do, that it is queued or
       running, or that its disc is missing. */
    PlayerRebuildCard rebuild;
    bool older = can_build && !starting && !running && player_app_rebuild_card(app, game, &rebuild);
    out->rebuild_offered = false;
    if (older) {
        bool queued = !rebuild.rebuilding && rebuild.queue_place > 0;
        if ((rebuild.rebuilding || rebuild.other_building) && rebuild.fraction >= 0.0f) {
            snprintf(player->rebuild_word[index], sizeof(player->rebuild_word[index]),
                     NK_UI_STR(ADAPTER_LIBRARY_ACTIVITY_PROGRESS), rebuild.word,
                     (int)(rebuild.fraction * 100.0f + 0.5f));
            out->library_status = player->rebuild_word[index];
        } else if (queued) {
            snprintf(player->rebuild_word[index], sizeof(player->rebuild_word[index]),
                     NK_UI_STR(ADAPTER_LIBRARY_ACTIVITY_PLACE), rebuild.word,
                     rebuild.queue_place, rebuild.queue_total);
            out->library_status = player->rebuild_word[index];
        } else {
            out->library_status = rebuild.word;
        }
        out->library_status_detail = rebuild.detail;
        if (queued) {
            snprintf(player->queue_detail[index], sizeof(player->queue_detail[index]),
                     NK_UI_STR(ADAPTER_LIBRARY_QUEUE_PLACE), rebuild.queue_place,
                     rebuild.queue_total, rebuild.detail);
            out->library_status_detail = player->queue_detail[index];
        }
        /* A first build that waits or runs is news, not a warning. */
        bool calm = rebuild.rebuilding || rebuild.other_building ||
                    (queued && rebuild.kind == PLAYER_QUEUE_BUILD);
        out->status_rgba = calm ? PLAYER_UI_INFO : PLAYER_UI_WARNING;
        out->status_marker = calm ? "◆" : "▲";
        if (rebuild.rebuilding) out->package_state = PLAYER_UI_PACKAGE_BUILDING;
        out->rebuild_offered = rebuild.can_rebuild && package_ready && !app->launch_pending &&
                               !app->is_game_running && !app->build_session.is_building;
    }
    /* An older Nakagawa saved to this game's old folder after the move (#4585): said with the
       date until the save is brought in, whatever the game's build says (#5919). It has its own
       text, so no sentence about the build ever stands under its heading. The library card has
       room for one status: the save, because playing on from the wrong one can't be undone. */
    const PlayerOlderSave *older_save = starting || running
        ? NULL : player_app_older_save(app, index);
    char older_date[64];
    out->older_save_detail = NULL;
    if (older_save && player_app_save_date_text(older_save->saved_at, older_date,
                                                sizeof(older_date))) {
        (void)snprintf(player->older_save_text[index], sizeof(player->older_save_text[index]),
                       NK_UI_STR(ADAPTER_LIBRARY_OLDER_SAVE_DETAIL), older_date);
        out->older_save_detail = player->older_save_text[index];
        if (!on_title_page) {
            out->library_status = NK_UI_STR(ADAPTER_LIBRARY_OLDER_SAVE);
            out->status_rgba = PLAYER_UI_WARNING;
            out->status_marker = "▲";
            out->library_status_detail = out->older_save_detail;
        }
    }
    if (on_title_page && out->package_state == PLAYER_UI_PACKAGE_READY &&
        !older && game->last_startup_stop[0] && !tested) {
        out->library_status = NK_UI_STR(TITLE_STOPPED);
        out->status_rgba = PLAYER_UI_WARNING;
        out->status_marker = "▲";
        int n = snprintf(player->status_text[index], sizeof(player->status_text[index]),
                         NK_UI_STR(TITLE_LAST_STOP), game->last_startup_stop);
        out->library_status_detail = n > 0 && (size_t)n < sizeof(player->status_text[index])
            ? player->status_text[index] : game->last_startup_stop;
    }
    /* The other card's game uses this one's package and saves, which is why the buttons that
       change them are off here too. */
    if (on_title_page && player_app_other_image_is_live(app, index)) {
        out->library_status_detail = NK_UI_STR(ADAPTER_TITLE_OTHER_RUNNING);
    }
    out->art_kind = player_ui_art_kind(game);
    /* The showcase packages beside the player are the demos under TEST THIS
       PC. The --demo fixtures are the project's test programs, not a disc the
       user added. */
    out->is_demo = game->is_showcase_package;
    /* A disc whose own ID is not a retail ID (a beta or a prototype) has a
       library key Nakagawa derived from its contents (nk_iso.h). */
    out->badge = out->is_demo || out->art_kind != NK_UI_ART_NONE ? NK_UI_STR(ADAPTER_BADGE_SHOWCASE)
               : game->is_sample ? NK_UI_STR(ADAPTER_BADGE_TEST_PROGRAM)
               : nk_disc_id_is_non_retail_key(game->disc_id) ? NK_UI_STR(ADAPTER_BADGE_UNOFFICIAL)
               : NK_UI_STR(ADAPTER_BADGE_YOUR_DISC);
    /* Disc verification: a checked image says how it compares with the user's
       disc list; the check's progress is the library's heading line, so the
       badge changes once. A beta's own badge says more than "Unknown dump", and
       the title page's sentence covers both. */
    if (!out->is_demo && !game->is_sample && out->art_kind == NK_UI_ART_NONE) {
        const char *tier = player_disc_tier_badge(game->disc_verification);
        if (tier != NULL && !(game->disc_verification == NK_DISC_TIER_UNKNOWN &&
                              nk_disc_id_is_non_retail_key(game->disc_id))) {
            out->badge = tier;
        }
    }
    out->disc_check_note = out->is_demo || game->is_sample
        ? NULL : player_disc_tier_note(game->disc_verification);
    /* Disc art is asked for by the screen that shows it
       (player_ui_title_art), not for every title in the library. */
    out->icon = NULL;
    out->grey = NULL;
    out->last_played = game->last_played[0] >= '0' && game->last_played[0] <= '9'
                           ? game->last_played : NULL;
    out->setting_up = player_app_game_build_running(app, game);
    out->setup_percent = out->setting_up ? nk_ui_bar_status(player->ui)->progress : -1;
    out->picture = NULL;
    out->cover = NULL;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (strcmp(player->status_reported[index], out->library_status) != 0) {
        snprintf(player->status_reported[index], sizeof(player->status_reported[index]), "%s",
                 out->library_status);
        printf("[PLAYER_UI_TEST] next_ui_library_status index=%d status=%s\n", index,
               out->library_status);
        printf("[PLAYER_UI_TEST] next_ui_library_badge index=%d disc=%s badge=%s\n", index,
               game->disc_id, out->badge);
    }
#endif
    out->save_folder_enabled = game->disc_id[0] != '\0';
    out->can_remove = player_app_removal_offered(app, index);
    /* Only the title page offers Add to Steam, so only it pays for the shared
       disc ID scan (player_ui_fill_title_page): the library fills every title
       each frame. */
    out->can_add_to_steam = false;
    out->can_build_for_android = false;
    {
        const PlayerTitleEnhancement *enhancement = &app->title_enhancements[index];
        bool saved = player_app_title_60hz_saved(app, game->disc_id);
        out->enhancement_shown = enhancement->available || saved;
        out->enhancement_on = player_app_title_60hz_on(app, index);
        out->enhancement_session = app->experimental_60hz_session &&
                                   enhancement->available && !saved;
        out->enhancement_released = player_app_title_60hz_released(app, index);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        /* The word scr_title.c tags the card with, from the value the screen reads. */
        const char *tag = !out->enhancement_shown ? "none"
                          : out->enhancement_released ? "Optional" : "Experimental";
        if (strcmp(player->enhancement_tag_reported[index], tag) != 0) {
            snprintf(player->enhancement_tag_reported[index],
                     sizeof(player->enhancement_tag_reported[index]), "%s", tag);
            printf("[PLAYER_UI_TEST] next_ui_enhancement_tag disc=%s tag=%s\n", game->disc_id,
                   tag);
        }
#endif
        out->enhancement_enabled = !app->launch_pending && !app->is_game_running &&
            !out->enhancement_session &&
            !(app->build_session.is_building &&
              strcmp(app->build_session.disc_id, game->disc_id) == 0);
        out->enhancement_problem = player_app_title_60hz_blocked(app, index)
            ? (enhancement->problem[0] ? enhancement->problem
                                       : NK_UI_STR(ADAPTER_TITLE_ENHANCEMENT_MISSING))
            : "";
    }
    player_ui_title_ace(player, app, index, out);
    out->primary_action_enabled = false;
    out->primary_action = PLAYER_UI_PRIMARY_NONE;
    if (app->launch_pending || player_app_online_start_waiting(app)) {
        /* The launch worker hands back STOP GAME or an error card. */
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_STARTING);
    } else if (player_app_game_stopping(app)) {
        /* Stopped, and its program still ends: nothing to press until it is gone. */
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_STOPPING);
    } else if (app->is_game_running) {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_STOP);
        out->primary_action_enabled = true;
        primary = PLAYER_UI_PRIMARY_STOP_GAME;
    } else if (game->needs_disc_setup) {
        out->primary_action_label = NK_UI_STR(COLLECTION_SETUP_ONE);
        out->primary_action_enabled = true;
        primary = PLAYER_UI_PRIMARY_BUILD;
    } else if (older && rebuild.rebuilding) {
        /* Its package is about to be replaced (or written for the first time,
           from the build queue); the package card says so. */
        out->primary_action_label = rebuild.kind == PLAYER_QUEUE_BUILD
            ? NK_UI_STR(ADAPTER_TITLE_ACTION_BUILDING) : NK_UI_STR(ADAPTER_TITLE_ACTION_REBUILDING);
    } else if (on_title_page && !can_build && !checking && !package_ready &&
               nk_android_disc_needs_picker(reason)) {
        out->library_status_detail = reason;
        player_ui_package_action(out, false, package_status, false, false);
    } else if (player_app_title_60hz_blocked(app, index)) {
        /* 60 FPS game logic is on but its package is gone: neither variant
           builds or plays until the user turns it off or brings it back. */
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_ACE_UNAVAILABLE);
    } else if (package_ready && player_app_game_build_running(app, game)) {
        /* Its package is ready, but a build of this game runs (the queue
           rebuilds its other package, or its Android export): the game does
           not launch until it ends (player_app_request_play), so PLAY is off.
           The card, or the Android dialog, says why. */
        out->primary_action_label = player_app_build_session_is_android_export(app)
            ? NK_UI_STR(ADAPTER_TITLE_ACTION_BUILDING) : NK_UI_STR(ADAPTER_TITLE_ACTION_REBUILDING);
    } else if (package_ready) {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_PLAY);
        out->primary_action_enabled = true;
        primary = PLAYER_UI_PRIMARY_PLAY;
    } else if (check_failed && !checking) {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_RETRY_PACKAGE_CHECK);
        out->primary_action_enabled = true;
        primary = PLAYER_UI_PRIMARY_RETRY_PACKAGE_CHECK;
    } else if (checking || package_status == NK_RUNTIME_PACKAGE_UNKNOWN) {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_CHECKING_PACKAGE);
    } else if (package_status == NK_RUNTIME_PACKAGE_STALE ||
               package_status == NK_RUNTIME_PACKAGE_MISSING ||
               package_status == NK_RUNTIME_PACKAGE_INCOMPATIBLE) {
        player_ui_package_action(out, can_build, package_status, android_import_ready, build_blocker != NULL);
        primary = out->primary_action;
        if (!can_build && on_title_page && package_status == NK_RUNTIME_PACKAGE_MISSING) {
            NkInboxCopy copy = player_ui_inbox_copy(player, game, android_import_ready);
            player_ui_title_inbox(out, copy);
        } else if (package_status == NK_RUNTIME_PACKAGE_INCOMPATIBLE) {
            (void)player_incompatible_reason_line(reason, player->status_text[index],
                                                  sizeof(player->status_text[index]));
        }
    } else if (game->assets_staged) {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_RUNTIME_REQUIRED);
    } else {
        out->primary_action_label = NK_UI_STR(ADAPTER_TITLE_ACTION_PREPARATION_UNAVAILABLE);
    }
    {
        /* The build queue: a game BUILD PACKAGE would build can wait its turn
           instead, and one that waits can leave. */
        int queue_total = 0;
        int queue_place = player_app_build_queue_place(app, game->disc_id, &queue_total);
        bool building_this = app->build_session.is_building &&
            strcmp(app->build_session.disc_id, game->disc_id) == 0;
        /* While another version of the game builds, this one can still wait its turn. */
        out->queue_add_offered = !game->needs_disc_setup && queue_place == 0 && primary == PLAYER_UI_PRIMARY_BUILD &&
                                 (!building_this || (older && rebuild.other_building));
        out->queue_remove_offered = queue_place > 0 &&
            (!(older && rebuild.rebuilding) || player_app_build_checks_disc(app, game));
    }
    out->primary_action = primary;
    return primary;
}

static void player_ui_fill_titles(PlayerUiNk *player, const PlayerApp *app,
                                  size_t count) {
    const bool can_build = title_page_can_build_here(nk_platform_host_kind());
    for (size_t i = 0u; i < count; ++i) {
        /* A status filter needs all cards. The usual view only needs demos,
           the selected game and the rows in the scrolling window. */
        player->titles[i].is_demo = app->games[i].is_showcase_package;
        /* Offscreen names determine row heights before any art is requested. */
        player->titles[i].title = app->games[i].title_name;
        if (player->titles[i].is_demo || player->library_filter != PLAYER_UI_SHOW_ALL ||
            (int)i == app->selected_game_index)
            (void)player_ui_fill_title(player, app, (int)i, false, can_build, &player->titles[i], NULL);
    }
    player_app_image_labels(app, player->image_labels, (int)count);
}

/* Asks the art cache for one title's disc icon (and its picture, for the
   title page). Only titles on screen ask: the cache holds PLAYER_UI_ART_SLOTS
   discs, and a library that asked for every title on every frame filled it
   with the first ones, so later pages never showed their art. */
static void player_ui_note_shown(PlayerUiNk *player, size_t index) {
    if (player->shown_count < PLAYER_UI_SHOWN_TITLES_MAX && index <= (size_t)INT_MAX) {
        player->shown_titles[player->shown_count++] = (int)index;
    }
}

static void player_ui_title_art(PlayerUiNk *player, const PlayerApp *app, size_t index,
                                bool want_picture, bool want_cover) {
    PlayerUiTitle *title = &player->titles[index];
    char cover_path[NK_MAX_PATH];
    const char *cover_arg = NULL;
    if (title->art_kind != NK_UI_ART_NONE) return;
    if (want_cover && app->settings.download_cover_art &&
        app->cover_art_state[index] == PLAYER_COVER_CACHED &&
        player->cover_data_root[0] != '\0' &&
        nk_cover_art_cache_path(player->cover_data_root, app->games[index].content_sha1,
                                cover_path, sizeof(cover_path))) {
        cover_arg = cover_path;
    }
    player_ui_art_get_title(player->art, app->games[index].iso_path, cover_arg, want_picture,
                            &title->icon, want_picture ? &title->picture : NULL,
                            &title->cover);
    title->grey = player_ui_art_grey(player->art, title->icon,
        (title->setting_up ||
        title->primary_action == PLAYER_UI_PRIMARY_BUILD || title->package_state == PLAYER_UI_PACKAGE_MISSING));
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (title->icon != NULL && !player->icon_reported[index]) {
        player->icon_reported[index] = true;
        printf("[PLAYER_UI_TEST] next_ui_disc_icon index=%zu width=%u height=%u\n", index,
               (unsigned)title->icon->width, (unsigned)title->icon->height);
    }
    if (title->cover != NULL) {
        if (!player->cover_reported[index]) {
            player->cover_reported[index] = true;
            printf("[PLAYER_UI_TEST] next_ui_cover_art index=%zu width=%u height=%u\n", index,
                   (unsigned)title->cover->width, (unsigned)title->cover->height);
        }
    } else {
        player->cover_reported[index] = false;
    }
#endif
}

/* Sorts the library grid: the user's games (not the demos) in the order the
   settings ask for. */
static const PlayerApp *g_sort_app;

/* "YYYY-MM-DD HH:MM" when the game was played, as player_state stamps it, or
   NULL for "Never" and older records. */
static const char *player_ui_played_at(const GameRecord *game) {
    return game->last_played[0] >= '0' && game->last_played[0] <= '9' ? game->last_played : NULL;
}

/* By name, ignoring ASCII case, then by disc id, so the order is stable. */
static int player_ui_compare_name(const void *a, const void *b) {
    const GameRecord *x = &g_sort_app->games[*(const size_t *)a];
    const GameRecord *y = &g_sort_app->games[*(const size_t *)b];
    const unsigned char *p = (const unsigned char *)x->title_name;
    const unsigned char *q = (const unsigned char *)y->title_name;
    while (*p != '\0' && tolower(*p) == tolower(*q)) {
        ++p;
        ++q;
    }
    if (tolower(*p) != tolower(*q)) return tolower(*p) < tolower(*q) ? -1 : 1;
    return strcmp(x->disc_id, y->disc_id);
}

/* The most recently played first (the stamp sorts as text); games never
   played after them, in the order they were added, as the library was shown
   before it had a sort. */
static int player_ui_compare_played(const void *a, const void *b) {
    size_t i = *(const size_t *)a;
    size_t j = *(const size_t *)b;
    const char *x = player_ui_played_at(&g_sort_app->games[i]);
    const char *y = player_ui_played_at(&g_sort_app->games[j]);
    if (x != NULL && y != NULL && strcmp(x, y) != 0) return strcmp(y, x);
    if ((x == NULL) != (y == NULL)) return x == NULL ? 1 : -1;
    return i < j ? -1 : i > j ? 1 : 0;
}

/* The library keeps games in the order they were added: the last added first. */
static int player_ui_compare_added(const void *a, const void *b) {
    size_t x = *(const size_t *)a;
    size_t y = *(const size_t *)b;
    return x < y ? 1 : x > y ? -1 : 0;
}

static void player_ui_library_order(PlayerUiNk *player, const PlayerApp *app, size_t count) {
    bool matches[PLAYER_UI_TITLE_CAP] = {false};
    for (size_t i = 0u; i < count; ++i) {
        if (player->titles[i].is_demo) continue;
        if (!player_ui_library_matches(&player->titles[i], player->library_filter)) continue;
        /* The find box keeps the games whose name or disc ID holds what is typed. */
        if (player->find_open &&
            !player_ui_contains(app->games[i].title_name, player->find_query) &&
            !player_ui_contains(app->games[i].disc_id, player->find_query) &&
            !(player->image_labels[i] && player_ui_contains(player->image_labels[i], player->find_query))) {
            continue;
        }
        matches[i] = true;
    }
    size_t n = player_ui_library_group(app->games, count, matches, player->library_grid,
                                       &player->library_game_total);
    player->library_grid_count = n;
    g_sort_app = app;
    qsort(player->library_grid, n, sizeof(player->library_grid[0]),
          app->settings.library_sort == PLAYER_LIBRARY_SORT_NAME ? player_ui_compare_name
          : app->settings.library_sort == PLAYER_LIBRARY_SORT_ADDED ? player_ui_compare_added
          : player_ui_compare_played);
    g_sort_app = NULL;
}

/* The library's titles and grid, for the grid helpers. */
static PlayerUiLibraryModel player_ui_library_view(const PlayerUiNk *player, size_t count) {
    PlayerUiLibraryModel view;
    memset(&view, 0, sizeof(view));
    view.titles = player->titles;
    view.title_count = count;
    view.grid = player->library_grid;
    view.grid_count = player->library_grid_count;
    view.host = nk_platform_host_kind();
    view.build_unavailable = !title_page_can_build_here(view.host);
    view.image_labels = player->image_labels;
    return view;
}

/* Has the next frame focus the card at `place` in the grid it then shows. */
static void player_ui_library_focus_place(PlayerUiNk *player, size_t place) {
    player->library_focus_pending = true;
    player->library_focus_by_place = true;
    player->library_focus_index = place;
}

/* Has the library focus, once `index` is removed, what is then at its place in the grid: the
   place it has now, in the order and among the matches the library shows, which is not its
   index (#5914). */
static void player_ui_library_focus_place_of(PlayerUiNk *player, const PlayerApp *app,
                                             size_t index) {
    size_t count = app->game_count > 0 ? (size_t)app->game_count : 0u;
    PlayerUiLibraryModel view;
    if (count > PLAYER_UI_TITLE_CAP) count = PLAYER_UI_TITLE_CAP;
    player_ui_fill_titles(player, app, count);
    player_ui_library_order(player, app, count);
    view = player_ui_library_view(player, count);
    player_ui_library_focus_place(player, player_ui_library_grid_position(&view, index));
}

/* Request just the rows the scroller lays out, including its margin. */
static void player_ui_library_page_art(PlayerUiNk *player, const PlayerApp *app,
                                       const PlayerUiLibraryModel *model) {
    for (size_t i = 0; i < model->title_count; ++i)
        if (model->titles[i].is_demo) player_ui_note_shown(player, i);
    /* Fill visible slots before requesting any overscan. */
    size_t last = model->first + model->visible;
    if (last > model->grid_count) last = model->grid_count;
    size_t start = model->first;
    if (last > start + PLAYER_UI_ART_SLOTS && start > 0) start += model->columns;
    if (last > start + PLAYER_UI_ART_SLOTS) last = start + PLAYER_UI_ART_SLOTS;
    for (size_t i = start; i < last; ++i) {
        size_t index = model->grid[i];
        if (player->library_filter == PLAYER_UI_SHOW_ALL && (int)index != app->selected_game_index)
            (void)player_ui_fill_title(player, app, (int)index, false,
                                       title_page_can_build_here(nk_platform_host_kind()), &player->titles[index], NULL);
        player_ui_title_art(player, app, index, false, false);
        /* Prefetch icons outside the viewport without scheduling disc checks there. */
        if (i >= model->first_visible && i - model->first_visible < model->page_size)
            player_ui_note_shown(player, index);
    }
}

static size_t player_ui_focused_title_index(NkUiId focused, size_t count);

static void player_ui_library_backdrop(PlayerUiNk *player, const PlayerApp *app, size_t count,
                                       double now_s, PlayerUiLibraryModel *model) {
    size_t focused = player_ui_focused_title_index(nk_ui_focused(player->ui), count);
    bool shown = false;
    if (!model->list || model->performance || player_app_reduce_motion(app) || model->find_open ||
        (focused < count && player->titles[focused].art_kind != NK_UI_ART_NONE)) {
        focused = SIZE_MAX;
    }
    if (focused >= count) focused = SIZE_MAX;
    if (focused != player->rest_index) {
        player->rest_index = focused;
        player->rest_since_s = now_s;
    }
    if (focused != SIZE_MAX && now_s - player->rest_since_s >= NK_UI_MOTION_ART_REST) {
        player_ui_title_art(player, app, focused, true, false);
        if (player->titles[focused].picture != NULL) {
            player->backdrop_index = focused;
            shown = true;
        }
    }
    if (player->backdrop_index >= count) {
        player->backdrop_index = SIZE_MAX;
        return;
    }
    if (shown) {
        player->backdrop_hidden_s = now_s;
    } else if (now_s - player->backdrop_hidden_s > NK_UI_MOTION_SLOW + 0.1) {
        player->backdrop_index = SIZE_MAX;   /* faded out */
        return;
    }
    /* Asked for every frame it is drawn, so the cache keeps it through the fade. */
    player_ui_title_art(player, app, player->backdrop_index, true, false);
    model->backdrop = player->titles[player->backdrop_index].picture;
    model->backdrop_shown = shown;
    if (model->backdrop == NULL) player->backdrop_index = SIZE_MAX;
}

static size_t player_ui_focused_title_index(NkUiId focused, size_t count) {
    uint32_t value = focused;
    if (value < PLAYER_UI_ID_LIBRARY_ITEM_BASE) return count;
    value -= PLAYER_UI_ID_LIBRARY_ITEM_BASE;
    return value < count ? (size_t)value : count;
}

/* Shows library page `page`. A card with focus hands it to the card in the
   same place on the new page (the last one when the page is shorter), since
   each slot in the grid belongs to a game. */
static void player_ui_library_turn_page(PlayerUiNk *player, size_t count, size_t page_size,
                                        size_t slots, size_t page) {
    NkUiId focused = nk_ui_focused(player->ui);
    PlayerUiLibraryModel view = player_ui_library_view(player, count);
    size_t index = player_ui_focused_title_index(focused, count);
    size_t slot = SIZE_MAX;
    if (index < count) {
        size_t position = player_ui_library_grid_position(&view, index);
        if (position < count) slot = position % page_size;
    }
    player->library_page = page;
    if (slot != SIZE_MAX) {
        size_t position = page * page_size + slot;
        if (position >= slots) position = slots - 1u;
        index = player_ui_library_grid_title(&view, position);
        nk_ui_focus(player->ui, index < count ? PLAYER_UI_ID_LIBRARY_ITEM(index)
                                              : PLAYER_UI_ID_LIBRARY_ADD);
    }
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Settings > Enhanced's detail panel as drawn, printed on change: the focused control, how
   many text runs are shown on the panel, how many of those run past its box (across, or down
   where its scrolling column leaves them showing), and their text in drawing order, each run
   ending in '^'. */
static void player_ui_report_enhanced_panel(PlayerUiNk *player, const NkUiDrawList *draw) {
    const NkUiDrawCmd *panel = NULL;
    char line[sizeof(player->enhanced_panel_reported)];
    char text[768];
    size_t used = 0u;
    int runs = 0;
    int outside = 0;
    text[0] = '\0';
    for (uint32_t i = 0u; i < draw->ncmd && panel == NULL; ++i) {
        if (draw->cmd[i].kind == NK_UI_DRAW_RECTANGLE &&
            draw->cmd[i].element_id == PLAYER_UI_ID_ENHANCED_DETAIL) {
            panel = &draw->cmd[i];
        }
    }
    if (panel == NULL) {
        player->enhanced_panel_reported[0] = '\0';
        return;
    }
    for (uint32_t i = 0u; i < draw->ncmd; ++i) {
        const NkUiDrawCmd *cmd = &draw->cmd[i];
        const NkUiTextRun *run = cmd->kind == NK_UI_DRAW_TEXT
                                     ? (const NkUiTextRun *)cmd->custom : NULL;
        int top = cmd->bounds[1] > cmd->clip[1] ? cmd->bounds[1] : cmd->clip[1];
        int bottom = cmd->bounds[3] < cmd->clip[3] ? cmd->bounds[3] : cmd->clip[3];
        if (run == NULL || run->text == NULL || bottom <= top ||
            cmd->bounds[0] < panel->bounds[0] || cmd->bounds[0] >= panel->bounds[2] ||
            bottom <= panel->bounds[1] || top >= panel->bounds[3]) {
            continue;
        }
        ++runs;
        if (cmd->bounds[2] > panel->bounds[2] || bottom > panel->bounds[3]) ++outside;
        for (size_t c = 0u; c <= run->length && used + 1u < sizeof(text); ++c) {
            char ch = c < run->length ? run->text[c] : '^';
            if (ch != '|' && ch != '\n') text[used++] = ch;
        }
        text[used] = '\0';
    }
    (void)snprintf(line, sizeof(line), "focus=%u|runs=%d|outside=%d|text=%s",
                   (unsigned)nk_ui_focused(player->ui), runs, outside, text);
    if (strcmp(line, player->enhanced_panel_reported) != 0) {
        (void)snprintf(player->enhanced_panel_reported, sizeof(player->enhanced_panel_reported),
                       "%s", line);
        printf("[PLAYER_UI_TEST] next_ui_enhanced_panel %s\n", line);
    }
}
#endif

/* ---- The hidden moment, Love All and the launcher theme (launcher_secret.h) ------------- */

/* The unlocks kept and today's local date, for the themes' rules. */
static LauncherThemeContext player_ui_theme_context(const PlayerApp *app) {
    LauncherThemeContext context;
    time_t now = time(NULL);
    const struct tm *local = localtime(&now);
    memset(&context, 0, sizeof(context));
    context.unlocks = (const char (*)[LAUNCHER_THEME_ID_MAX])app->settings.theme_unlocks;
    context.unlock_count = app->settings.theme_unlock_count > 0
        ? (size_t)app->settings.theme_unlock_count : 0u;
    if (local != NULL) {
        context.month = local->tm_mon + 1;
        context.day = local->tm_mday;
    }
    return context;
}

const char *player_ui_launcher_theme_name(const PlayerApp *app) {
    LauncherThemeContext context;
    if (app == NULL) return NULL;
    context = player_ui_theme_context(app);
    if (launcher_theme_available_count(&context) < 2u) return NULL;
    return launcher_theme_pick(app->settings.launcher_theme, &context)->name;
}

void player_ui_cycle_launcher_theme(PlayerApp *app) {
    LauncherThemeContext context;
    if (app == NULL) return;
    context = player_ui_theme_context(app);
    (void)player_app_set_launcher_theme(app,
                                        launcher_theme_next(app->settings.launcher_theme,
                                                            &context)->id);
}

/* The frames are drawn with the theme the settings pick, from the next frame on. */
static void player_ui_follow_theme(PlayerUiNk *player, const PlayerApp *app) {
    LauncherThemeContext context = player_ui_theme_context(app);
    const LauncherTheme *theme = launcher_theme_pick(app->settings.launcher_theme, &context);
    if (theme != player->theme_drawn) {
        NkUiTheme colors;
        launcher_theme_colors(theme, &colors);
        nk_ui_set_theme(player->ui, &colors);
        player->theme_drawn = theme;
    }
}

/* The greeting for this PC's local time. The UI tests give the time in NK_UI_TEST_LOCAL_TIME
   ("HH:MM"), so a picture says the same words whenever it is taken. */
static const char *player_ui_secret_greeting(void) {
    int hour = 12;
    int minute = 0;
    time_t now;
    const struct tm *local;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    const char *fake = getenv("NK_UI_TEST_LOCAL_TIME");
    if (fake != NULL && sscanf(fake, "%d:%d", &hour, &minute) == 2) {
        return launcher_secret_greeting(hour, minute);
    }
#endif
    now = time(NULL);
    local = localtime(&now);
    if (local != NULL) {
        hour = local->tm_hour;
        minute = local->tm_min;
    }
    return launcher_secret_greeting(hour, minute);
}

static void player_ui_secret_jingle(PlayerUiNk *player) {
    if (player->secret_jingle == NULL) {
        size_t samples = launcher_jingle_pcm(NULL, 0u, LAUNCHER_JINGLE_RATE);
        player->secret_jingle = samples > 0u ? (int16_t *)malloc(samples * sizeof(int16_t)) : NULL;
        if (player->secret_jingle == NULL) return;
        player->secret_jingle_samples =
            launcher_jingle_pcm(player->secret_jingle, samples, LAUNCHER_JINGLE_RATE);
    }
    player_ui_sounds_play_pcm(player->sounds, player->secret_jingle,
                              player->secret_jingle_samples, LAUNCHER_JINGLE_RATE);
}

static void player_ui_love_all_open(PlayerUiNk *player, bool reduce_motion, double now_s) {
    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
    if (!nk_ui_router_push(player->router, PLAYER_UI_ROUTE_LOVE_ALL)) return;
    player->love_all_rolling = !reduce_motion;
    player->love_all_since_s = now_s;
    player->love_all_scroll = 0.0f;
    player->love_all_scroll_set = true;
    player->secret_last_route = PLAYER_UI_ROUTE_LOVE_ALL;
}

/* Before the frame: start what the code or leaving Love All asks for, and hand the code's
   moment over to Love All once the ripple is done. */
static void player_ui_secret_begin(PlayerUiNk *player, PlayerApp *app, double now_s) {
    PlayerUiRoute route = nk_ui_router_current(player->router);
    bool reduce_motion = player_app_reduce_motion(app);
    LauncherMomentFrame frame;
    player->secret_allowed = !app->is_game_running && !app->launch_pending;
    if (!player->secret_allowed) {
        launcher_secret_reset(&player->secret_detector);
        player->secret_found = false;
    }
    if (player->secret_found) {
        player->secret_found = false;
        launcher_moment_start(&player->secret_moment, LAUNCHER_MOMENT_FOUND, now_s, reduce_motion,
                              player_ui_sounds_enabled(player->sounds), player_ui_secret_greeting());
        (void)player_app_record_theme_unlock(app, LAUNCHER_THEME_UNLOCK_WAVE);
        if (player->secret_moment.sound) player_ui_secret_jingle(player);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        printf("[PLAYER_UI_TEST] launcher_secret found motion=%d sound=%d toast=%s\n",
               player->secret_moment.motion ? 1 : 0, player->secret_moment.sound ? 1 : 0,
               player->secret_moment.toast);
#endif
    } else if (player->secret_last_route == PLAYER_UI_ROUTE_LOVE_ALL &&
               route != PLAYER_UI_ROUTE_LOVE_ALL) {
        launcher_moment_start(&player->secret_moment, LAUNCHER_MOMENT_FAREWELL, now_s,
                              reduce_motion, false, LAUNCHER_SECRET_FAREWELL);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        printf("[PLAYER_UI_TEST] launcher_secret left_love_all toast=%s\n",
               LAUNCHER_SECRET_FAREWELL);
#endif
    }
    frame = launcher_moment_frame(&player->secret_moment, player->secret_prev_s, now_s);
    /* Love All opens over the routes; a Settings page or the nickname editor drawn over
       them keeps the moment and leaves the page for About. */
    if (frame.open_love_all && route != PLAYER_UI_ROUTE_LOVE_ALL && !player->nickname_open &&
        !player_ui_nk_flow_view(app->active_view)) {
        player_ui_love_all_open(player, reduce_motion, now_s);
        route = nk_ui_router_current(player->router);
    }
    if (player->love_all_rolling && reduce_motion) player->love_all_rolling = false;
    const bool rolling = player->love_all_rolling && !player->nickname_open &&
                         player_ui_route_shown(player, PLAYER_UI_ROUTE_LOVE_ALL, app->active_view);
    if (player->love_all_rolling && !rolling) {
        /* Under Settings the roll waits where it is. */
        player->love_all_since_s += now_s - player->secret_prev_s;
    }
    if (rolling) {
        /* A slow roll after a moment's rest, until its end or the user scrolls. */
        NkUiScrollState state;
        double t = now_s - player->love_all_since_s - 1.2;
        player->love_all_scroll = t > 0.0 ? (float)(t * 28.0) : 0.0f;
        player->love_all_scroll_set = true;
        if (nk_ui_scroll_state(player->ui, player_ui_love_all_list_id(), &state) && t > 0.0 &&
            state.max_offset > 0.0f && player->love_all_scroll >= state.max_offset) {
            player->love_all_rolling = false;
        }
    }
    if (!frame.active) player->secret_moment.kind = LAUNCHER_MOMENT_NONE;
    player->secret_last_route = route;
    player->secret_prev_s = now_s;
    player->secret_animating = frame.active || (rolling && player->love_all_rolling);
}

static PlayerUiAction player_ui_render_love_all(PlayerUiNk *player, NkUiScale scale, bool shown) {
    PlayerUiLoveAllModel model;
    NkUiScrollState state;
    NkUiId focus = nk_ui_focused(player->ui);
    memset(&model, 0, sizeof(model));
    if (!shown) {
        /* The page opens at its top, or where Settings covered it. Its one control, Back, is at
           the list's end, so the focus enters the page without scrolling there. */
        player->love_all_scroll_set = true;
        if (focus != PLAYER_UI_ID_TAB_LIBRARY && focus != PLAYER_UI_ID_TAB_ABOUT &&
            focus != PLAYER_UI_ID_TAB_SETTINGS) {
            nk_ui_focus(player->ui, 0u);
        }
    } else if (nk_ui_scrolled_by_player(player->ui, player_ui_love_all_list_id())) {
        /* A drag, the wheel or the stick has moved the list this frame: it stays there. */
        player->love_all_rolling = false;
        player->love_all_scroll_set = false;
    }
    model.logical_width = scale.logical_w;
    model.logical_height = scale.logical_h;
    model.scroll_set = player->love_all_scroll_set;
    model.scroll_offset = player->love_all_scroll;
    player->love_all_scroll_set = false;
    PlayerUiAction action = player_ui_screen_love_all(player->ui, &model);
    if (!nk_ui_scroll_state(player->ui, player_ui_love_all_list_id(), &state) ||
        state.max_offset <= 0.0f) {
        /* Not laid out yet: asked for again, or the first layout would keep it at its top. */
        player->love_all_scroll_set = true;
    } else {
        player->love_all_scroll = state.offset;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        static int reported = -1;
        if ((int)state.offset != reported) {
            reported = (int)state.offset;
            printf("[PLAYER_UI_TEST] love_all_scroll offset=%d max=%d rolling=%d\n", reported,
                   (int)state.max_offset, player->love_all_rolling ? 1 : 0);
        }
#endif
    }
    return action;
}

/* After the screen: the moment's frame over it. */
static void player_ui_secret_draw(PlayerUiNk *player, NkUiScale scale, double now_s) {
    LauncherMomentFrame frame = launcher_moment_frame(&player->secret_moment, now_s, now_s);
    launcher_moment_draw(player->ui, &player->secret_shapes, &frame, player->secret_moment.toast,
                         scale.logical_w, scale.logical_h);
}

/* A close can come from any page. Keep the warning above the prompt bar
   for as long as another close would force the game to quit. */
static void player_ui_quit_notice(NkUi *ui, NkUiScale scale) {
    const NkUiTheme *theme = nk_ui_theme(ui);
    NkUiTextStyle text = nk_ui_type(NK_UI_TYPE_BODY, theme->paper);
    NkUiLayout layer = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fixed(scale.logical_w),
                                    sizing_fixed(scale.logical_h), 0.0f);
    layer.align_x = NK_UI_ALIGN_CENTER;
    layer.align_y = NK_UI_ALIGN_END;
    layer.padding_left = layer.padding_right = NK_UI_SPACE_4;
    layer.padding_bottom = NK_UI_PROMPT_BAR_HEIGHT + NK_UI_SPACE_4;
    if (!nk_ui_begin_overlay(ui, PLAYER_UI_ID_QUIT_LAYER, &layer, NULL, 13)) return;
    NkUiLayout card = layout_make(NK_UI_LAYOUT_COLUMN, sizing_fit(), sizing_fit(), 0.0f);
    card.padding_left = card.padding_right = NK_UI_SPACE_4;
    card.padding_top = card.padding_bottom = NK_UI_SPACE_3;
    NkUiStyle style = {0};
    style.fill_rgba = theme->surface_high;
    style.border_rgba = theme->warning;
    style.border_width = NK_UI_BORDER_HAIRLINE;
    style.corner_radius = NK_UI_RADIUS_CONTROL;
    if (nk_ui_begin_container(ui, PLAYER_UI_ID_QUIT_NOTICE, &card, &style)) {
        nk_ui_text(ui, PLAYER_UI_ID_QUIT_TEXT, NK_UI_STR(ADAPTER_QUIT_NOTICE), &text);
        nk_ui_end_container(ui);
    }
    nk_ui_end_container(ui);
}

/* What a frame shows, for player_launcher_present_due: its draw list's digest with the
   output's size, the safe area the list is drawn in and the ground colour around it. */
static uint64_t player_ui_frame_key(uint64_t list_digest, int pixel_w, int pixel_h,
                                    NkUiPixelRect safe_px, uint32_t ground) {
    const uint32_t values[] = { (uint32_t)pixel_w, (uint32_t)pixel_h, (uint32_t)safe_px.x0,
                                (uint32_t)safe_px.y0, (uint32_t)safe_px.x1,
                                (uint32_t)safe_px.y1, ground };
    uint64_t key = list_digest;
    for (size_t i = 0u; i < sizeof(values) / sizeof(values[0]); ++i) {
        key = (key ^ values[i]) * UINT64_C(1099511628211);
    }
    return key;
}

#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* PRESENT_FAILS=<n> (player_ui_test.c): how many of the next frames SDL refuses to present. */
static unsigned s_ui_test_present_failures;

void player_ui_nk_test_fail_presents(unsigned count) {
    s_ui_test_present_failures = count;
}
#endif

/* Puts the drawn frame on the window; false when SDL could not (its error says why). A frame
   drawn into a texture target (a --screenshot capture, a UI regression run) is complete
   there and is read back by the caller: SDL refuses to present one, as its documentation
   says, so it is not handed to SDL_RenderPresent. */
static bool player_ui_nk_present(SDL_Renderer *renderer) {
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Inject a presentation error even on SDL builds that accept a texture target. */
    if (s_ui_test_present_failures > 0u) {
        s_ui_test_present_failures--;
        return SDL_SetError("Simulated presentation failure");
    }
#endif
    if (SDL_GetRenderTarget(renderer) != NULL) return true;
    return player_host_present(renderer);
}

/* The pending Ace offer the frame now on the window showed whole (player_ui_title_offer_seen)
   has been seen: it is recorded, and it stays up for the rest of this visit. */
static void player_ui_nk_note_offer_seen(PlayerUiNk *player, PlayerApp *app) {
    int index = player->ace_offer_unseen;
    player->ace_offer_unseen = -1;
    if (index < 0 || index >= app->game_count || !player_app_take_ace_offer(app, index)) return;
    snprintf(player->ace_offer_disc, sizeof(player->ace_offer_disc), "%s",
             app->games[index].disc_id);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    printf("[PLAYER_UI_TEST] next_ui_ace_offer disc=%s\n", app->games[index].disc_id);
#endif
}

static void player_ui_status(PlayerUiNk *player, const PlayerApp *app, bool compact) {
    NkUiBarStatus *bar = nk_ui_bar_status(player->ui);
    const PackageBuildSession *build = &app->build_session;
    bar->has_page = app->active_view != VIEW_SETUP_WIZARD && nk_ui_sdlr_has_page(player->backend);
    bar->compact = compact;
    bar->still = app->settings.performance_mode;
    bar->open_queue = false;
    bar->build = build->is_building ? PLAYER_UI_ID_BUILD_RING : 0;
    if (bar->build) {
        float fraction = package_builder_compile_fraction(build);
        bar->progress = fraction < 0 ? -1 : (int)(fraction * 100 + 0.5f);
    }
    Uint64 now = SDL_GetTicks();
    if (compact && now >= player->next_power_ms) {
        SDL_PowerState power = SDL_GetPowerInfo(NULL, &bar->charge);
        bar->charging = power == SDL_POWERSTATE_CHARGING;
        bar->battery = bar->charging || power == SDL_POWERSTATE_ON_BATTERY ||
                       power == SDL_POWERSTATE_CHARGED;
        player->next_power_ms = now + 30000;
    }
    SDL_Time ticks;
    if (SDL_GetCurrentTime(&ticks) && ticks / SDL_SECONDS_TO_NS(60) != player->clock_minute) {
        SDL_DateTime local;
        SDL_TimeFormat format;
        player->clock_minute = ticks / SDL_SECONDS_TO_NS(60);
        bar->clock[0] = 0;
        if (SDL_TimeToDateTime(ticks, &local, true)) {
            bool twelve = !SDL_GetDateTimeLocalePreferences(NULL, &format) || format == SDL_TIME_FORMAT_12HR;
            bar->year = local.year;
            bar->month = local.month;
            bar->day = local.day;
            bar->twelve_hour = twelve;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            /* Date-sensitive backup assertions have a fixed local day and clock format. */
            const char *calendar = getenv("NK_UI_TEST_LOCAL_DATE");
            if (calendar && sscanf(calendar, "%4d-%2d-%2d", &bar->year, &bar->month, &bar->day) == 3)
                bar->twelve_hour = true;
#endif
            snprintf(bar->clock, sizeof(bar->clock), !twelve ? NK_UI_STR(SHARED_CLOCK_24) :
                     local.hour < 12 ? NK_UI_STR(SHARED_CLOCK_AM) : NK_UI_STR(SHARED_CLOCK_PM),
                     twelve ? (local.hour + 11) % 12 + 1 : local.hour, local.minute);
        }
    }
}

bool player_ui_nk_render(PlayerUiNk *player, PlayerApp *app,
                         SDL_Renderer *renderer, SDL_Window *window,
                         PlayerUiAction *out_action) {
    int pixel_w = 0;
    int pixel_h = 0;
    int window_w = 0;
    int window_h = 0;
    NkUiPixelRect safe_px;
    SDL_Rect safe_area;
    float display_scale;
    float point_to_pixel;
    double now_s;
    NkUiScale scale;
    NkUiEvent repeats[8];
    size_t repeat_count;
    const NkUiDrawList *draw_list;
    PlayerUiAction action = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    PlayerUiAction rebuild_answer = {PLAYER_UI_ACTION_NONE, PLAYER_UI_PRIMARY_NONE, 0u, -1};
    PlayerUiRoute route;
    if (out_action != NULL) {
        out_action->kind = PLAYER_UI_ACTION_NONE;
        out_action->primary = PLAYER_UI_PRIMARY_NONE;
        out_action->title_index = 0u;
    }
    if (player == NULL || !player->ready || app == NULL || renderer == NULL ||
        window == NULL) {
        return false;
    }
    player->drawn_page = 0u;
    player->last_presented = false;
    player->about_drawn = false;
    player->build_built = -1;
    player->build_checking = -1;
    player->build_details = -1;
    player->ace_offer_unseen = -1;
    if (!SDL_GetRenderOutputSize(renderer, &pixel_w, &pixel_h) ||
        pixel_w <= 0 || pixel_h <= 0) {
        return false;
    }
    (void)SDL_GetWindowSize(window, &window_w, &window_h);
    if (app->active_view != VIEW_SETTINGS || app->move.open || app->performance_page)
        player->settings_search.text = NULL;
    const bool text_input = player_ui_find_shown(player, app->active_view) || player_ui_nk_nickname_open(player);
    if (text_input != player->find_text_input) {
        /* SDL's text input is on while the find box or the nickname editor is on the
           screen, so typing (and an input method's text) reaches it; off otherwise, or a
           phone's keyboard would stay up over another page. */
        player->text_box_press = false; /* a page over the editor also ends a press */
        player->find_text_input = text_input;
        if (player->find_text_input) {
            if (player_ui_keyboard_waits_for_tap()) (void)SDL_SetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD, "0");
            player_ui_start_text_input(window);
        } else {
            (void)SDL_StopTextInput(window); /* hides the keyboard a tap brought */
            if (player_ui_keyboard_waits_for_tap()) (void)SDL_ResetHint(SDL_HINT_ENABLE_SCREEN_KEYBOARD);
        }
    }
    display_scale = SDL_GetWindowDisplayScale(window);
    if (!(display_scale > 0.0f)) display_scale = 1.0f;
    /* The UI is laid out and drawn inside the window's safe area: on Android, the app draws
       edge to edge, and a control under the gesture-navigation area lost its taps to the
       system's back gesture. Everywhere else the safe area is the whole window. */
    safe_px = (NkUiPixelRect){ 0, 0, pixel_w, pixel_h };
    if (SDL_GetWindowSafeArea(window, &safe_area)) {
        safe_px = player_ui_safe_pixel_rect(
            window_w, window_h, pixel_w, pixel_h,
            (NkUiPixelRect){ safe_area.x, safe_area.y, safe_area.x + safe_area.w,
                             safe_area.y + safe_area.h });
    }
    player->viewport.pixel_w = safe_px.x1 - safe_px.x0;
    player->viewport.pixel_h = safe_px.y1 - safe_px.y0;
    player->viewport.display_scale = display_scale;
    player->touch_per_mm = nk_touch_per_mm(display_scale);
    {
        /* Prompts follow the last input device ("Match input"), and an Automatic
           accessibility setting follows the system's, read every frame so a
           change there applies at once. */
        PlayerUiDisplay display;
        player_app_read_system_preferences(app);
        memset(&display, 0, sizeof(display));
        display.reduce_motion = app->settings.performance_mode || player_app_reduce_motion(app);
        display.high_contrast_focus = player_app_high_contrast_focus(app);
        display.interface_size_pct = app->settings.interface_size_pct;
        display.text_size_pct = app->settings.text_size_pct;
        display.touch = nk_ui_input_touch_active(&player->input.input);
        player_ui_follow_confirm_button(player, app);
        display.confirm_east = nk_ui_sdl_input_confirm_east(&player->input);
        player_ui_apply_display(player->ui, &player->viewport, &display,
                                nk_ui_input_prompt_style(&player->input.input));
    }
    bool compact = player_ui_compact(nk_platform_device_form(), pixel_w / display_scale,
                                     pixel_h / display_scale);
    player_ui_status(player, app, compact);
    player->launcher_fullscreen_choice = player_ui_launcher_fullscreen_choice(pixel_w, pixel_h, compact);
    player->system_scale_pct = player_ui_fit_viewport(&player->viewport, compact);
    scale = nk_ui_scale_for_viewport(&player->viewport);
    point_to_pixel = window_w > 0 ? (float)pixel_w / (float)window_w
                                  : display_scale;
    nk_ui_sdl_input_set_event_origin(&player->input, (float)safe_px.x0 / point_to_pixel,
                                     (float)safe_px.y0 / point_to_pixel);
    nk_ui_sdl_input_set_event_scale(&player->input,
                                    point_to_pixel / scale.density);
    nk_ui_set_viewport(player->ui, &player->viewport);
    nk_ui_set_layout_debug(player->ui,
                           app->settings.developer_mode && app->dev_log.inspect_layout);
    nk_ui_sdlr_set_scale(player->backend, scale.density);
    now_s = player_ui_nk_now_s(player);
    player_ui_art_pump(player->art);
    player->snd0_index = SIZE_MAX;   /* set again below while a game's page shows */
    const bool play_pressed = player->title_focus.pressed;
    player->title_focus.pressed = false;   /* the same */
    player_ui_nk_follow_sounds(player, app);
    player_ui_follow_theme(player, app);
    player_ui_secret_begin(player, app, now_s);
    /* A launch can finish while the library is showing. Bring the one page
       with the notice forward once, leaving Back free to leave it. */
    if (app->startup_stop_open_page && !player_ui_nk_flow_view(app->active_view)) {
        app->startup_stop_open_page = false;
        int index = player_app_find_built_game(app, app->launch_session.disc_id, app->running_iso_path);
        if (index >= 0 && nk_ui_router_current(player->router) == PLAYER_UI_ROUTE_LIBRARY) {
            app->selected_game_index = index;
            player->title_game = player_game_identity(&app->games[index]);
            player->game_page = PLAYER_UI_GAME_HOME;
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            (void)nk_ui_router_push_by_launcher(player->router, PLAYER_UI_ROUTE_TITLE);
        }
    }
    /* Add to library ended (#4917): the new game's page, whichever page its card came from. */
    if (app->open_added_title && !player_ui_nk_flow_view(app->active_view)) {
        app->open_added_title = false;
        int index = player_app_resolve_game(app, &app->added_title);
        if (index >= 0) {
            app->selected_game_index = index;
            player->title_game = app->added_title;
            player->game_page = PLAYER_UI_GAME_HOME;
            (void)nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
            nk_ui_router_set_focus(player->router, PLAYER_UI_ID_LIBRARY_ITEM(index));
            (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_TITLE);
            player->title_focus = (PlayerUiTitleFocus){.pending = true};
        }
    }
    /* Back to build while Android's build runs (#5427): its game's page with the Build for
       Android dialog over it, or the library when that game is gone. A view that opened before
       this frame takes its place, so leaving that view later does not open the dialog. The game
       is the export's, not the session's: the build can have ended since, and the queue's next
       build can own the session. */
    const bool open_android = app->android_export.open_dialog;
    app->android_export.open_dialog = false;
    if (open_android && !player_ui_nk_flow_view(app->active_view)) {
        int index = player_app_find_built_game(app, app->android_export.disc_id,
                                               app->android_export.iso_path);
        (void)nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
        if (index >= 0) {
            app->selected_game_index = index;
            player->title_game = player_game_identity(&app->games[index]);
            /* Build for other devices lives in Options. A build that finishes
               outside its dialog must restore a page containing the opener. */
            player->game_page = PLAYER_UI_GAME_OPTIONS;
            player->game_parent[PLAYER_UI_GAME_OPTIONS] = PLAYER_UI_GAME_HOME;
            player->game_return[PLAYER_UI_GAME_OPTIONS] = PLAYER_UI_ID_GAME_OPTIONS;
            (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_TITLE);
            nk_ui_router_set_focus(player->router, PLAYER_UI_ID_TITLE_ANDROID);
            player_ui_open_android(player, app);
            player->android_focus = player_ui_android_focus_for(player_ui_android_stage(app, index));
            (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ANDROID);
        }
    }
    if (app->remove_ask.why != PLAYER_NO_BACKUP_NONE &&
        !player_ui_nk_flow_view(app->active_view)) {
        player_ui_ask_no_backup(player, app);
    }
    {
        /* The owner's first run: one click on COPY FILES AND CONTINUE swapped
           in the copy screen, whose CANCEL sits where the button was, and the
           rest of the click cancelled the copy. A click that began on another
           screen activates nothing on this one, and a direction held since then
           moves nothing on it (#5916). */
        /* A sheet or a Settings group can replace its parent's controls
           without pushing a new router entry. Give it a distinct press and
           scroll scope, including when going back to the virtual shelf. */
        unsigned flow = player_ui_flow_screen(app);
        route = nk_ui_router_current(player->router);
        unsigned part = 0;
        if (app->active_view == VIEW_SETTINGS)
            part = player->settings_search.text ? PLAYER_UI_SECTIONS + 1 : player->settings_section;
        else if (!flow && route == PLAYER_UI_ROUTE_TITLE) part = player->game_page;
        else if (!flow && route == PLAYER_UI_ROUTE_CHEATS) part = player->cheats_details != 0;
        else if (!flow && route == PLAYER_UI_ROUTE_LIBRARY)
            part = player->library_menu ? 1 : player->library_filters ? 2 : player->find_open ? 3 : 0;
        unsigned screen = flow * (PLAYER_UI_ROUTE_ONLINE_UPDATE + 1u) + route;
        screen = screen * (PLAYER_UI_GAME_PAGE_COUNT + PLAYER_UI_SECTIONS + 1u) + part;
        unsigned page = screen * 4u + (player->nickname_open ? 2u : 0u) +
                        (app->active_view == VIEW_PREREQ_ABOUT && app->license_doc.open ? 1u : 0u);
        if (screen != player->press_screen) {
            player->text_box_press = false;
            nk_ui_cancel_press(player->ui);
            nk_ui_input_end_repeat(&player->input.input);
            player->press_screen = screen;
        }
        /* Every page opens at its top (#4817). The nickname editor and a licence text are
           pages over the ones they open from. */
        if (page != player->open_page) {
            if (!flow && route == PLAYER_UI_ROUTE_LIBRARY) player->library_jump = true;
            nk_ui_open_page(player->ui);
            player->open_page = page;
        }
    }
    repeat_count = nk_ui_input_poll(&player->input.input, now_s, repeats,
                                    sizeof(repeats) / sizeof(repeats[0]));
    for (size_t i = 0u; i < repeat_count; ++i) {
        if (!player_ui_love_all_take(player, &repeats[i])) nk_ui_push_event(player->ui, &repeats[i]);
    }
    /* A press meant for the question must not activate the result card that
       replaced it during this frame's poll. */
    if (player->job_screen && !app->asking_cancel &&
        player_ui_flow_screen(app) != player->job_screen)
        nk_ui_drop_input(player->ui);
    const double refresh_hz = player_ui_display_refresh_hz(window);
    nk_ui_set_frame_period(player->ui, refresh_hz > 0.0 ? 1.0 / refresh_hz : 0.0);
    PlayerOpening *opening = &player->opening;
    /* The first start frame needs no controller pictures. */
    if (!player->prompts_loaded && (opening->drawn || !opening->start)) {
        (void)nk_ui_prompt_images_load(&player->prompt_images);
        nk_ui_set_prompt_images(player->ui, &player->prompt_images);
        player->prompts_loaded = true;
    }
    int destination = app->active_view == VIEW_SETUP_WIZARD ? PLAYER_OPEN_SETUP + (int)app->wizard.step :
        !player_ui_nk_flow_view(app->active_view) &&
            (player_ui_nk_at_library_root(player) || player->update_question_pushed)
            ? PLAYER_OPEN_LIBRARY : PLAYER_OPEN_OTHER;
    player_ui_opening_frame(opening, player->ui, scale, now_s,
                            app->settings.performance_mode || player_app_reduce_motion(app), destination);
    bool intro = opening->page == PLAYER_OPEN_START || opening->page == PLAYER_OPEN_WELCOME;
    nk_ui_begin(player->ui, now_s);
    if (player->online_start_back) {
        player->online_start_back = false;
        if (player_app_online_start_waiting(app)) player_app_discard_launch_request(app);
    }
    player->online_start_waiting = player_app_online_start_waiting(app);
    player->shown_count = 0u;
    {
        NkUiId restore = nk_ui_router_take_focus_restore(player->router);
        if (restore != 0u) nk_ui_focus_return(player->ui, restore);
    }
    route = nk_ui_router_current(player->router);
    player_copy_poll(&player->copy, route == PLAYER_UI_ROUTE_TITLE && player->game_page == PLAYER_UI_GAME_COPY);
    if (route != PLAYER_UI_ROUTE_TITLE) player->copy.next_read = 0;
    const bool love_all_shown = player->love_all_drawn;
    player->love_all_drawn = false;
    player->settings_portrait = nk_ui_page(scale.logical_w, scale.logical_h, nk_ui_text_scale(player->ui)).portrait;
    if (!player->settings_portrait && player->settings_section == PLAYER_UI_SECTIONS)
        player->settings_section = PLAYER_UI_GAMES;
    player_ui_flow_focus(player, app);
    if (player->game_focus) {
        if (player_ui_route_shown(player, PLAYER_UI_ROUTE_TITLE, app->active_view))
            nk_ui_focus(player->ui, player->game_focus);
        player->game_focus = 0;
    }
    if (player->section_focus) {
        /* A search hit can be below the fold on the section's first frame. */
        if (app->active_view == VIEW_SETTINGS) nk_ui_focus_return(player->ui, player->section_focus);
        player->section_focus = 0;
    }
    if (route == PLAYER_UI_ROUTE_LEAVE && player_ui_nk_flow_view(app->active_view)) {
        /* A card or another view over the quit question is Cancel: once it closes, the library
           is back on the control the question was asked from (#5916). */
        (void)nk_ui_router_pop(player->router);
        player->pre_flow_focus = nk_ui_router_take_focus_restore(player->router);
        player->leave_focus_pending = false;
        route = nk_ui_router_current(player->router);
    }
    if (!intro && !opening->moving && !player_ui_nk_flow_view(app->active_view)) {
        /* Games an older Nakagawa built: player_state says when the prompt or
           a launch's reminder is up, and the route follows it, over the
           library or the title page. Back pops the route; that answers with
           the second choice (Later, Play anyway). */
        if (player->rebuild_origin == PLAYER_UI_REBUILD_TITLE &&
            player_app_resolve_game(app, &player->title_game) < 0) {
            player->rebuild_origin = PLAYER_UI_REBUILD_NONE;
        }
        bool rebuild_modal = player->rebuild_origin != PLAYER_UI_REBUILD_NONE ||
                             player_app_rebuild_prompt_visible(app) ||
                             player_app_rebuild_reminder_visible(app);
        if (player->rebuild_pushed && route != PLAYER_UI_ROUTE_REBUILD) {
            player->rebuild_pushed = false;
            if (player->rebuild_origin != PLAYER_UI_REBUILD_NONE) {
                player->rebuild_origin = PLAYER_UI_REBUILD_NONE;
            } else if (rebuild_modal) {
                rebuild_answer.kind = PLAYER_UI_ACTION_REBUILD;
                rebuild_answer.primary = (PlayerUiPrimaryAction)(
                    player_app_rebuild_reminder_visible(app) ? PLAYER_UI_REBUILD_PLAY_ANYWAY
                                                             : PLAYER_UI_REBUILD_LATER);
            }
        } else if (rebuild_modal && (route == PLAYER_UI_ROUTE_LIBRARY ||
                                     route == PLAYER_UI_ROUTE_TITLE)) {
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            if (nk_ui_router_push(player->router, PLAYER_UI_ROUTE_REBUILD)) {
                player->rebuild_pushed = true;
                player->rebuild_focus_pending = true;
                route = PLAYER_UI_ROUTE_REBUILD;
            }
        } else if (!rebuild_modal && route == PLAYER_UI_ROUTE_REBUILD) {
            (void)nk_ui_router_pop(player->router);
            player->rebuild_pushed = false;
            route = nk_ui_router_current(player->router);
        }
        /* The question about a build from the inbox follows player_state the same way; closing it
           without a button is Cancel. */
        const bool add_build = player_app_add_build_asked(app);
        if (player->add_build_pushed && route != PLAYER_UI_ROUTE_ADD_BUILD) {
            player->add_build_pushed = false;
            if (add_build) {
                rebuild_answer.kind = PLAYER_UI_ACTION_ADD_BUILD;
                rebuild_answer.choice_index = 0;
            }
        } else if (add_build && (route == PLAYER_UI_ROUTE_LIBRARY || route == PLAYER_UI_ROUTE_TITLE)) {
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            if (nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ADD_BUILD)) {
                player->add_build_pushed = true;
                player->add_build_focus_pending = true;
                player->add_build_press_beside = false;
                route = PLAYER_UI_ROUTE_ADD_BUILD;
            }
        } else if (!add_build && route == PLAYER_UI_ROUTE_ADD_BUILD) {
            (void)nk_ui_router_pop(player->router);
            player->add_build_pushed = false;
            route = nk_ui_router_current(player->router);
        }
        /* A newer version before an online game (#5839), the same way; closing it is Cancel. */
        const bool online_update = player_app_online_update_asked(app);
        if (player->online_update_pushed && route != PLAYER_UI_ROUTE_ONLINE_UPDATE) {
            player->online_update_pushed = false;
            if (online_update) {
                rebuild_answer.kind = PLAYER_UI_ACTION_ONLINE_UPDATE;
                rebuild_answer.choice_index = PLAYER_ONLINE_UPDATE_CANCEL;
            }
        } else if (online_update && (route == PLAYER_UI_ROUTE_LIBRARY || route == PLAYER_UI_ROUTE_TITLE)) {
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            if (nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ONLINE_UPDATE)) {
                player->online_update_pushed = true;
                player->online_update_focus_pending = true;
                route = PLAYER_UI_ROUTE_ONLINE_UPDATE;
            }
        } else if (!online_update && route == PLAYER_UI_ROUTE_ONLINE_UPDATE) {
            (void)nk_ui_router_pop(player->router);
            player->online_update_pushed = false;
            route = nk_ui_router_current(player->router);
        }
    } else if (player->online_update_pushed) {
        /* Another view over the question ended the launch (player_app_set_view). */
        if (route == PLAYER_UI_ROUTE_ONLINE_UPDATE) (void)nk_ui_router_pop(player->router);
        player->online_update_pushed = false;
        route = nk_ui_router_current(player->router);
    } else if (player->add_build_pushed) {
        /* A card or another view over the question is Cancel, however it got there: the question
           does not come back with it, nor with the focus it had. */
        if (route == PLAYER_UI_ROUTE_ADD_BUILD) (void)nk_ui_router_pop(player->router);
        player->add_build_pushed = false;
        if (app->add_build_ask.visible) {
            rebuild_answer.kind = PLAYER_UI_ACTION_ADD_BUILD;
            rebuild_answer.choice_index = 0;
        }
        route = nk_ui_router_current(player->router);
    }
    /* The question about newer versions (#5840) follows player_state the same way, over the
       library only. Another view, a game or a build takes it down unanswered. */
    const bool update_question = !intro && !opening->welcomed &&
                                 player_app_update_question_visible(app);
    if (player->update_question_pushed && route != PLAYER_UI_ROUTE_UPDATE_QUESTION) {
        player->update_question_pushed = false;
        if (update_question) {
            rebuild_answer.kind = PLAYER_UI_ACTION_UPDATE_QUESTION;
            rebuild_answer.choice_index = 0;
        }
    } else if (update_question && route == PLAYER_UI_ROUTE_LIBRARY &&
               !player_ui_nk_find_open(player)) {
        nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
        if (nk_ui_router_push(player->router, PLAYER_UI_ROUTE_UPDATE_QUESTION)) {
            /* A press made before the question was drawn does not answer it. */
            nk_ui_drop_input(player->ui);
            nk_ui_focus(player->ui, PLAYER_UI_ID_UPDATE_QUESTION_YES);
            player->update_question_pushed = true;
            route = PLAYER_UI_ROUTE_UPDATE_QUESTION;
        }
    } else if (!update_question && route == PLAYER_UI_ROUTE_UPDATE_QUESTION) {
        (void)nk_ui_router_pop(player->router);
        /* The focus of a view over the library is that view's own. */
        if (player_ui_nk_flow_view(app->active_view)) {
            (void)nk_ui_router_take_focus_restore(player->router);
        }
        player->update_question_pushed = false;
        route = nk_ui_router_current(player->router);
    }
    if (route != PLAYER_UI_ROUTE_REMOVE) player_ui_remove_sizes_end(player);
    if (route != PLAYER_UI_ROUTE_ANDROID &&
        player->android_shown == PLAYER_ANDROID_EXPORT_NDK_MISSING) {
        /* The dialog was left on the NDK screen, by Back, Esc, B or another page (#5910): that
           screen is shown again only by the next build that needs it. */
        player_app_android_export_leave_ndk(app);
        player->android_shown = PLAYER_ANDROID_EXPORT_IDLE;
    }
    if (route != PLAYER_UI_ROUTE_TITLE || player_ui_nk_flow_view(app->active_view)) {
        player->ace_offer_disc[0] = '\0';
        player->ace_build.disc_id[0] = '\0';
    }
    /* Find artwork (#2810) closed, by its Back or because its page went: the answer on its way is
       dropped, and the picture freed between frames (nk_steam_art_page_tidy). */
    if (app->steam_art.open && route != PLAYER_UI_ROUTE_STEAM_ART) {
        nk_steam_art_page_close(&app->steam_art);
    }
    /* RetroAchievements' sign-in form (#1316) keeps what was typed only while its page or one of
       its fields is open: any other page wipes it. */
    if (app->active_view != VIEW_ACHIEVEMENTS_SIGN_IN && !player->nickname_is_ra_user &&
        !player->nickname_is_ra_password &&
        (player->ra_form.username[0] != '\0' || player->ra_form.password[0] != '\0')) {
        player_ui_sign_in_wipe(&player->ra_form);
    }
    /* The nickname editor (#2197) draws over every screen while it is open: the
       first-launch prompt until it is answered, or Settings > Nickname. */
    if (!player->nickname_open && player_app_nickname_prompt_visible(app)) {
        player->nickname_return_focus = nk_ui_focused(player->ui);
        player_ui_nickname_open(player, true, false);
    } else if (!player->nickname_open && player->nickname_return_focus != 0u) {
        nk_ui_focus_return(player->ui, player->nickname_return_focus);
        player->nickname_return_focus = 0u;
    }
    /* What this frame draws. A control that answers while it is drawn can open another page:
       that one is the next frame's. */
    const uint64_t page_key = player_ui_nk_page_key(player, app);
    if (route == PLAYER_UI_ROUTE_QUEUE) {
        action = player_ui_render_queue(player, app, scale);
        if (action.kind == PLAYER_UI_ACTION_BACK) {
            (void)nk_ui_router_pop(player->router);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (player->nickname_open) {
        PlayerUiNicknameModel model;
        memset(&model, 0, sizeof(model));
        if (player->nickname_focus != 0u) {
            nk_ui_focus(player->ui, player->nickname_focus);
            player->nickname_focus = 0u;
        }
        model.first_launch = player->nickname_first_launch;
        model.server_mode = player->nickname_is_server;
        model.local_play_mode = player->nickname_is_local_play;
        model.port_mode = player->nickname_is_port;
        model.ra_username_mode = player->nickname_is_ra_user;
        model.ra_password_mode = player->nickname_is_ra_password;
        model.steam_key_mode = player->nickname_is_steam_key;
        model.cheat_search = player->nickname_is_cheat_search;
        model.steam_text_mode = player->nickname_is_steam_text;
        model.keyboard = &player->nickname_keyboard;
        model.current = model.cheat_search || player->nickname_is_ra_user || player->nickname_is_ra_password ||
                                player->nickname_is_steam_key || player->nickname_is_steam_text
                            ? NULL
                        : player->nickname_is_port ? player->settings_online_play_port
                        : player->nickname_is_local_play
                            ? (app->local_play_card_address[0] &&
                                       strchr(app->local_play_card_address, '/') == NULL
                                   ? app->local_play_card_address : NULL)
                        : player->nickname_is_server ? app->settings.online_play_server
                                                     : app->settings.nickname;
        model.refused = player->nickname_refused;
        if (model.refused && model.local_play_mode) {
            char typed[NK_ADHOC_SERVER_MAX_LEN + 1u];
            model.refused_reason = player_local_play_join_problem(
                player_ui_nickname_trimmed(player->nickname_text, typed, sizeof(typed)));
        } else if (model.refused && model.server_mode) {
            /* The Done refused said why: the text is as it was then (an edit clears refused). */
            char typed[NK_ADHOC_SERVER_MAX_LEN + 1u];
            model.refused_reason = nk_adhoc_relay_server_problem(
                player_ui_nickname_trimmed(player->nickname_text, typed, sizeof(typed)));
        }
        model.paste = player->nickname_paste;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_nickname(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_NICKNAME &&
            (unsigned)action.primary == PLAYER_UI_NICKNAME_EDITED) {
            player->nickname_refused = false;
            player->nickname_paste = UI_KEYBOARD_PASTE_WHOLE;
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_NICKNAME &&
                   (unsigned)action.primary == PLAYER_UI_NICKNAME_PASTE) {
            /* PASTE keeps the focus on itself, so a controller can press it again. */
            player_ui_nickname_paste(player);
            player->nickname_focus = 0u;
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_NICKNAME && model.cheat_search) {
            if ((unsigned)action.primary == PLAYER_UI_NICKNAME_SAVE) {
                player_ui_nickname_trimmed(player->nickname_text, player->cheats_query,
                                           sizeof(player->cheats_query));
                player_ui_cheats_filter(player);
            }
            player_ui_nickname_close(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_NICKNAME &&
                   (player->nickname_is_steam_key || player->nickname_is_steam_text)) {
            const bool save = (unsigned)action.primary == PLAYER_UI_NICKNAME_SAVE &&
                              player->nickname_text[0] != '\0';
            action.kind = PLAYER_UI_ACTION_NONE;
            if (save && player->nickname_is_steam_text) {
                nk_steam_art_page_set_text(&app->steam_art, player->nickname_text);
                player->nickname_return_focus = PLAYER_UI_ID_STEAM_ART_SEARCH;
            } else if (save && strlen(player->nickname_text) < sizeof(player->steam_art_key)) {
                /* main.c takes it in this frame (player_ui_nk_take_steam_art_key). */
                memcpy(player->steam_art_key, player->nickname_text,
                       strlen(player->nickname_text) + 1u);
                if (!app->settings.steam_artwork) {
                    player->nickname_return_focus = PLAYER_UI_ID_STEAM_ART_TURN_ON;
                }
                if (out_action != NULL) {
                    memset(out_action, 0, sizeof(*out_action));
                    out_action->kind = PLAYER_UI_ACTION_SETTINGS;
                    out_action->primary =
                        (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_TAKE_STEAM_ART_KEY;
                }
            }
            player_ui_nickname_close(player);
        } else if (action.kind == PLAYER_UI_ACTION_NICKNAME &&
                   (player->nickname_is_ra_user || player->nickname_is_ra_password)) {
            const bool save = (unsigned)action.primary == PLAYER_UI_NICKNAME_SAVE;
            /* RetroAchievements' sign-in form (#1316): Done keeps what is typed, untrimmed
               (a password may begin or end with a space); Cancel keeps the form as it was.
               Focus goes back to the field, or to SIGN IN once both are filled. */
            const bool password = player->nickname_is_ra_password;
            if (save) {
                char *into = password ? player->ra_form.password : player->ra_form.username;
                const size_t cap = password ? sizeof(player->ra_form.password)
                                            : sizeof(player->ra_form.username);
                (void)snprintf(into, cap, "%s", player->nickname_text);
            }
            player->nickname_return_focus =
                save && player->ra_form.username[0] && player->ra_form.password[0]
                    ? PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN
                    : password ? PLAYER_UI_ID_ACHIEVEMENTS_PASSWORD
                               : PLAYER_UI_ID_ACHIEVEMENTS_USERNAME;
            player_ui_nickname_close(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_NICKNAME) {
            /* Skip keeps the value; a Save the rule refuses keeps the editor open, with the old
               value, and says why. In the nickname editor, Done with nothing typed keeps what
               the field shows (like Skip/Cancel), while only spaces is still refused (#4873). */
            char trimmed[NK_ADHOC_SERVER_MAX_LEN + 1u];
            bool save = (unsigned)action.primary == PLAYER_UI_NICKNAME_SAVE;
            bool nickname_keep = save && !player->nickname_is_port &&
                                 !player->nickname_is_server &&
                                 player->nickname_text[0] == '\0';
            const char *chosen = player_ui_nickname_trimmed(player->nickname_text, trimmed,
                                                            sizeof(trimmed));
            /* Other server opens the consent card for it, as any server picked does. */
            bool done = player->nickname_is_port
                ? !save || player_app_set_online_play_port_offset(app, chosen)
                : player->nickname_is_local_play
                ? !save || player_app_local_play_card_join(app, chosen)
                : player->nickname_is_server
                ? !save || player_app_open_online_play_card(app, chosen)
                : player->nickname_first_launch
                    ? player_app_nickname_prompt_answer(app, save && !nickname_keep ? chosen : NULL)
                    : !save || nickname_keep || player_app_set_nickname(app, chosen);
            if (done && save && player->nickname_is_server) {
                player->nickname_return_focus = PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW;
            }
            if (done) {
                player_ui_nickname_close(player);
            } else {
                player->nickname_refused = true;
            }
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (player_ui_nk_flow_view(app->active_view)) {
        action = player_ui_render_flow(player, app, scale, now_s);
        if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
            (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_NICKNAME) {
            player->nickname_return_focus = PLAYER_UI_ID_SETTINGS_NICKNAME;
            player_ui_nickname_open(player, false, false);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
                   (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_SERVER) {
            player->nickname_return_focus = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER;
            player_ui_nickname_open(player, false, true);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
                   (unsigned)action.primary == PLAYER_UI_SETTINGS_LOCAL_PLAY_JOIN) {
            /* Local play's JOIN ANOTHER DEVICE (#4085): Online play's server editor, for the
               hosting device's address; its Done reopens the card naming it. */
            player_app_discovery_stop(app);
            player->nickname_return_focus = PLAYER_UI_ID_LOCAL_PLAY_JOIN;
            player_ui_nickname_open(player, false, true);
            player->nickname_is_local_play = true;
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
                   (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT) {
            player->nickname_return_focus = PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT;
            player_ui_port_open(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
                   (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_STEAM_ART_KEY) {
            player_ui_steam_key_open(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_SETTINGS &&
                   ((unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_USERNAME ||
                    (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_PASSWORD)) {
            const bool password =
                (unsigned)action.primary == PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_PASSWORD;
            player->nickname_return_focus = password ? PLAYER_UI_ID_ACHIEVEMENTS_PASSWORD
                                                     : PLAYER_UI_ID_ACHIEVEMENTS_USERNAME;
            player_ui_ra_field_open(player, password);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
        if ((player_ui_settings_view(app->active_view) ||
             app->active_view == VIEW_CONTROLLER_SETTINGS) &&
            (action.kind == PLAYER_UI_ACTION_OPEN_LIBRARY ||
             action.kind == PLAYER_UI_ACTION_OPEN_ABOUT ||
             action.kind == PLAYER_UI_ACTION_OPEN_SETTINGS)) {
            /* A top-bar section closes Settings and opens that screen; the
               SETTINGS tab and Start close it, as Done does. */
            if (action.kind == PLAYER_UI_ACTION_OPEN_ABOUT) {
                if (route != PLAYER_UI_ROUTE_ABOUT) {
                    nk_ui_router_set_focus(player->router, PLAYER_UI_ID_TAB_ABOUT);
                    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ABOUT);
                }
                player->pre_flow_focus = PLAYER_UI_ID_TAB_ABOUT;
            } else if (action.kind == PLAYER_UI_ACTION_OPEN_LIBRARY) {
                (void)nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
                player->pre_flow_focus = PLAYER_UI_ID_TAB_LIBRARY;
            }
            if (app->active_view == VIEW_CONTROLLER_SETTINGS) {
                action.kind = PLAYER_UI_ACTION_CONTROLLER;
                action.primary = (PlayerUiPrimaryAction)PLAYER_UI_CONTROLLER_CLOSE;
            } else {
                action.kind = PLAYER_UI_ACTION_SETTINGS;
                action.primary = (PlayerUiPrimaryAction)PLAYER_UI_SETTINGS_DONE;
            }
        }
        if (action.kind != PLAYER_UI_ACTION_NONE && out_action != NULL) {
            *out_action = action;
        }
    } else if (route == PLAYER_UI_ROUTE_LIBRARY) {
        size_t count = app->game_count > 0 ? (size_t)app->game_count : 0u;
        size_t page_size;
        size_t games;
        size_t slots;
        PlayerUiLibraryModel view;
        if (count > PLAYER_UI_TITLE_CAP) count = PLAYER_UI_TITLE_CAP;
        player_ui_fill_titles(player, app, count);
        if (!player->find_open && !player->library_menu && !player->library_filters &&
            nk_ui_take_event(player->ui, NK_UI_EV_OPTIONS, NULL) &&
            player_ui_library_demo_count(player->titles, count) < count) {
            /* The library's Options action (the pad's west button, Space) is Find. */
            player_ui_find_open(player, false);
        }
        if (player->find_focus != 0u) {
            /* This frame lays the box out (or FIND, once it closed). */
            nk_ui_focus(player->ui, player->find_focus);
            player->find_focus = 0u;
        }
        player_ui_library_order(player, app, count);
        view = player_ui_library_view(player, count);
        games = player->library_grid_count;
        view.logical_width = scale.logical_w;
        view.logical_height = scale.logical_h;
        view.performance = app->settings.performance_mode;
        view.list = player->library_list;
        view.icon_size = app->settings.icon_size;
        view.menu = player->library_menu;
        view.filters = player->library_filters;
        view.filter = player->library_filter;
        view.find_open = player->find_open;
        view.game_total = player->library_game_total;
        if (app->update.notice) {
            snprintf(player->update_notice, sizeof(player->update_notice),
                     NK_UI_STR(ADAPTER_LIBRARY_UPDATE_NOTICE), app->update.check.newest.version);
            view.update_notice = player->update_notice;
        }
        view.page_index = player->library_page;
        player_ui_library_window(player->ui, &view, false);
        bool jump = player->library_jump || player->library_focus_pending;
        player->library_jump = false;
        const NkAdhocStatusReport *online = player->find_open ? NULL
            : nk_adhoc_counts_now(app->online_counts, SDL_GetTicks());
        const unsigned online_players = online != NULL ? online->players : 0u;
        page_size = view.page_size;
        slots = games;
        {
            size_t focused_index = player_ui_focused_title_index(
                nk_ui_focused(player->ui), count);
            if (focused_index < count) {
                size_t position = player_ui_library_grid_position(&view, focused_index);
                float x, y;
                if (!nk_ui_pointer_at(player->ui, &x, &y) && !nk_ui_touch_input(player->ui))
                    app->selected_game_index = (int)focused_index;
                if (position < count) player->library_page = position / page_size;
            }
        }
        if (player->library_focus_pending) {
            size_t index = player->library_focus_index;
            size_t position;
            if (player->library_focus_by_place) {
                /* If the last match went away, select the preceding one. */
                if (games > 0u && index >= games) index = games - 1u;
                index = index < games ? player_ui_library_grid_title(&view, index) : count;
            }
            position = player_ui_library_grid_position(&view, index);
            player->library_focus_pending = false;
            if (position < count) {
                nk_ui_focus_return(player->ui, PLAYER_UI_ID_LIBRARY_ITEM(index));
                app->selected_game_index = (int)index;
                player->library_page = position / page_size;
            } else if (player->find_open) {
                /* No match is left, or the game is none: DONE under the field, where a press
                   types no letter. */
                nk_ui_focus(player->ui, PLAYER_UI_ID_LIBRARY_FIND_DONE);
            } else if (games > 0u) {
                nk_ui_focus_return(player->ui, PLAYER_UI_ID_LIBRARY_ADD);
                player->library_page = (slots - 1u) / page_size;
            } else {
                nk_ui_focus_return(player->ui, PLAYER_UI_ID_LIBRARY_EMPTY_ADD);
            }
        }
        if (slots == 0u) player->library_page = 0u;
        else if (player->library_page > (slots - 1u) / page_size) {
            player->library_page = (slots - 1u) / page_size;
        }
        if (slots > page_size) {
            /* Page Down and Page Up, the pad's triggers and the mouse wheel turn
               the page, so a library of hundreds of games is not a hundred
               presses of NEXT. */
            NkUiNavDir dir = NK_UI_DIR_NONE;
            size_t last_page = (slots - 1u) / page_size;
            while (nk_ui_take_event(player->ui, NK_UI_EV_PAGE, &dir) ||
                   (view.performance && nk_ui_take_event(player->ui, NK_UI_EV_WHEEL, &dir))) {
                size_t page = player->library_page;
                if ((dir == NK_UI_DIR_RIGHT || dir == NK_UI_DIR_DOWN) && page < last_page) {
                    ++page;
                } else if ((dir == NK_UI_DIR_LEFT || dir == NK_UI_DIR_UP) && page > 0u) {
                    --page;
                } else {
                    continue;
                }
                jump = true;
                player_ui_library_turn_page(player, count, page_size, slots, page);
            }
        }
        if (games > 0u) {
            /* Home and End: the first game, or the last on the last page. */
            NkUiNavDir dir = NK_UI_DIR_NONE;
            while (nk_ui_take_event(player->ui, NK_UI_EV_EDGE, &dir)) {
                size_t position = dir == NK_UI_DIR_DOWN ? games - 1u : 0u;
                size_t index = player_ui_library_grid_title(&view, position);
                if (index >= count) continue;
                jump = true;
                player->library_page = position / page_size;
                nk_ui_focus(player->ui, PLAYER_UI_ID_LIBRARY_ITEM(index));
                app->selected_game_index = (int)index;
            }
        }
        view.page_index = player->library_page;
        player_ui_library_window(player->ui, &view, jump);
        player_ui_library_page_art(player, app, &view);
        PlayerUiLibraryModel model = view;
        player_ui_library_backdrop(player, app, count, now_s, &model);
        model.online_players = online_players;
        model.online_nakagawa = online != NULL ? online->nakagawa : 0u;
        model.sort_label = player_library_sort_label(app->settings.library_sort);
        model.find_open = player->find_open;
        model.find_query = player->find_query;
        model.find_keyboard = player->find_open ? &player->find_keyboard : NULL;
        model.find_paste = player->find_open ? player->find_paste : UI_KEYBOARD_PASTE_WHOLE;
        model.game_total = player->library_game_total;
        model.page_index = player->library_page;
        model.page_size = page_size;
        model.selected_index = app->selected_game_index >= 0
            ? (size_t)app->selected_game_index : 0u;
        /* Returning by touch has no focused tile to restore the selection. */
        if (model.selected_index < count && app->games[model.selected_index].disc_number &&
            player_ui_library_grid_position(&view, model.selected_index) == count) {
            int other = player_ui_other_disc(app->games, count, model.selected_index);
            if (other >= 0) model.selected_index = (size_t)other;
        }
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        if (slots > page_size) {
            size_t page_count = (slots + page_size - 1u) / page_size;
            snprintf(player->library_page_label,
                     sizeof(player->library_page_label), NK_UI_STR(ADAPTER_LIBRARY_PAGE_NUMBER),
                     player->library_page + 1u, page_count);
            model.page_label = player->library_page_label;
        } else {
            player->library_page_label[0] = '\0';
            model.page_label = player->library_page_label;
        }
        model.import_line = player_ui_import_line(app);
        if (player_app_rebuild_banner_visible(app)) {
            (void)player_app_rebuild_banner_text(app, player->rebuild_notice,
                                                 sizeof(player->rebuild_notice),
                                                 &model.rebuild_notice_offers_all);
            model.rebuild_notice = player->rebuild_notice;
            model.rebuild_notice_offers_queue = player_app_build_queue_offers_screen(app);
        }
        if (player_app_disc_check_line(app, player->verify_notice, sizeof(player->verify_notice),
                                       &model.verify_offers_cancel)) {
            model.verify_notice = player->verify_notice;
        }
        /* Copy and verification keep their Cancel action. Let the player
           read each warning in full, without stacking messages over the games. */
        size_t warnings;
        model.library_notice = player_app_library_notice_at(app, 0, &warnings);
        size_t first_warning = !!model.verify_notice + !!model.rebuild_notice;
        model.notice_count = first_warning + warnings + (!model.find_open && model.update_notice);
        if (player->notice_count != model.notice_count || model.import_line) player->notice_index = 0;
        player->notice_count = model.notice_count;
        model.notice_index = player->notice_index;
        if (model.notice_index >= first_warning && warnings)
            model.library_notice = player_app_library_notice_at(app, model.notice_index - first_warning, &warnings);
        bool showing_warning = !model.import_line && model.notice_index >= first_warning &&
                               model.library_notice && !model.menu && !model.filters && !intro;
        snprintf(player->library_notice, sizeof(player->library_notice), "%s",
                 showing_warning ? model.library_notice : "");
        if (intro) {
            action = player_ui_screen_welcome(player->ui, scale.logical_w, scale.logical_h,
                                              opening->page == PLAYER_OPEN_START, app->settings.performance_mode, player->titles,
                                              app->vulkan_missing ? 0 : count);
            if (action.kind == PLAYER_UI_ACTION_WELCOME) {
                opening->welcome = false;
                opening->welcomed = true;
            }
        } else {
            if (!model.menu && !model.filters && !model.find_open && player_app_moving_icon(app, true)) {
                size_t index = model.selected_index;
                size_t pos = player_ui_library_grid_position(&model, index);
                if (index < count && pos < model.grid_count && pos >= model.first_visible &&
                    pos - model.first_visible < model.page_size)
                    model.moving_icon = player_ui_art_motion(player->art, app->games[index].iso_path,
                                                             true, now_s);
            }
            action = player_ui_screen_library(player->ui, &model);
            if (!model.menu && !model.filters && action.kind == PLAYER_UI_ACTION_NONE && action.title_index < count)
                app->selected_game_index = (int)action.title_index;
        }
        if (action.kind != PLAYER_UI_ACTION_NONE) player->library_menu = false;
        if (action.kind == PLAYER_UI_ACTION_LIBRARY_FILTER) {
            player->library_filters = !model.filters;
            nk_ui_focus(player->ui, PLAYER_UI_ID_LIBRARY_FILTER);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_LIBRARY_SHOW) {
            player->library_filter = (PlayerUiFilter)action.choice_index;
            player->library_filters = false;
            player_ui_library_focus_place(player, 0);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_LIBRARY_MENU) {
            player->library_menu = !model.menu;
            nk_ui_focus(player->ui, PLAYER_UI_ID_LIBRARY_MENU);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_LIBRARY_NOTICE && model.notice_count) {
            player->notice_index = (model.notice_index + 1) % model.notice_count;
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_LIBRARY_VIEW) {
            player->library_filters = false;
            player->library_list = !player->library_list;
            player_ui_library_start(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_PRIMARY && action.title_index < count) {
            app->selected_game_index = (int)action.title_index;
        }
        bool demo = action.kind == PLAYER_UI_ACTION_WELCOME && action.choice_index == 1;
        if ((demo || action.kind == PLAYER_UI_ACTION_OPEN_TITLE) && action.title_index < count) {
            if (app->request_launch && (size_t)app->request_launch_index != action.title_index)
                player_app_discard_launch_request(app);
            app->selected_game_index = (int)action.title_index;
            app->play_cache[action.title_index].next_ms = 0;
            player->title_game = player_game_identity(&app->games[action.title_index]);
            player->game_page = PLAYER_UI_GAME_HOME;
            nk_ui_router_set_focus(player->router, demo ? PLAYER_UI_ID_LIBRARY_ITEM(action.title_index)
                                                        : nk_ui_focused(player->ui));
            (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_TITLE);
            /* A page opened while PLAY is still off (its package check has not ended)
               puts focus on the next button; arm the refocus so PLAY takes it back
               when it turns on, unless the user moves first. */
            player->title_focus = (PlayerUiTitleFocus){.pending = true};
            /* Welcome still saves the choice and holds the update question. */
            if (!demo) action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_PAGE_PREVIOUS) {
            if (player->library_page > 0u && --player->library_page == 0u) {
                player_ui_library_focus_place(player, 0u);   /* PREVIOUS turns off */
            }
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_PAGE_NEXT) {
            if ((player->library_page + 1u) * page_size < slots) {
                ++player->library_page;
                if ((player->library_page + 1u) * page_size >= slots) {
                    /* NEXT turns off: on to the first card of the last page. */
                    player_ui_library_focus_place(player, player->library_page * page_size);
                }
            }
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_FIND_OPEN) {
            player_ui_find_open(player, false);
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_FIND_KEY) {
            if (action.title_index == PLAYER_UI_FIND_DONE) {
                /* Done: on to the first match, the box stays open with it. */
                nk_ui_focus(player->ui, games > 0u
                                            ? PLAYER_UI_ID_LIBRARY_ITEM(player->library_grid[0])
                                            : PLAYER_UI_ID_LIBRARY_FIND_DONE);
            } else if (action.title_index == PLAYER_UI_FIND_CANCEL) {
                player_ui_find_close(player);
            } else if (action.title_index == PLAYER_UI_FIND_PASTE) {
                /* PASTE (#4542); the focus stays on it. */
                player->find_paste = player_ui_paste_clipboard(&player->find_keyboard);
                if (player->find_paste != UI_KEYBOARD_PASTE_NOTHING) player_ui_library_start(player);
            } else {
                /* A key edited the text (or the letter case): the matches start over. */
                player->find_paste = UI_KEYBOARD_PASTE_WHOLE;
                player_ui_library_start(player);
            }
            action.kind = PLAYER_UI_ACTION_NONE;
        } else if (action.kind == PLAYER_UI_ACTION_CYCLE_SORT) {
            /* The next frame lays the grid out in the new order, from its
               first page; focus stays on the button. */
            player_app_cycle_library_sort(app);
            player_ui_library_start(player);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_TITLE) {
        int index = player_app_resolve_game(app, &player->title_game);
        if (index < 0 || index >= (int)PLAYER_UI_TITLE_CAP) {
            nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
        } else {
            app->selected_game_index = index;
            PlayerUiTitleModel model;
            const GameRecord *game = &app->games[index];
            memset(&model, 0, sizeof(model));
            model.host = player_ui_host();
            const bool can_build = title_page_can_build_here(model.host);
            model.build_unavailable = !can_build;
            model.vulkan_missing = app->vulkan_missing;
            model.document_name = game->document_name;
            /* The page plays this game's own startup clip (player_ui_snd0.h). */
            player->snd0_index = (size_t)index;
            if (can_build && !game->needs_disc_setup && !app->launch_pending && !app->is_game_running &&
                !player_app_cached_game_has_runtime(app, game) &&
                !player_app_runtime_package_check_pending(app, game) &&
                !player_app_runtime_package_check_failed(app, game)) {
                (void)player_app_build_package_preflight(app, index, false);
            }
            /* The page shows this title alone, so only it is filled. */
            (void)player_ui_fill_title(player, app, index, true, can_build, &player->titles[index], &model);
            player_ui_log_android_page(player, &player->titles[index], game->disc_id,
                                       player->titles[index].primary_action == PLAYER_UI_PRIMARY_PLAY &&
                                       player->titles[index].package_state == PLAYER_UI_PACKAGE_MISSING);
            {
                /* Only where a shortcut can be written (#4002): the host's answer is the one
                   the dialog would give (nk_steam_find_root). */
                char value[PLAYER_LAUNCH_TITLE_VALUE_MAX];
                player->titles[index].can_add_to_steam =
                    nk_steam_host_supported(nk_platform_host_kind()) &&
                    player_app_launch_title_value(app, index, value, sizeof(value));
            }
            player->titles[index].can_build_for_android =
                player_app_can_build_for_android(app, index);
            model.skip_android_note = app->settings.skip_android_build_note;
            model.remember_android = player->remember_android;
            model.page = player->game_page;
            model.picture_index = player->game_picture;
            model.disc_version = game->disc_version;
            int other = player_ui_other_disc(app->games, app->game_count, index);
            if (other >= 0) {
                model.disc_number = (int)game->disc_number;
                model.other_disc = (size_t)other;
            }
            model.copy_label = player_app_image_label(app, index);
            player_copy_model(&player->copy, app, index, &model);
            model.performance = app->settings.performance_mode;
            model.music = player_app_launcher_game_music_on(app);
            player_ui_note_shown(player, (size_t)index);
            player_ui_title_art(player, app, (size_t)index, true, true);
            if (model.page == PLAYER_UI_GAME_HOME && player_app_moving_icon(app, false))
                model.moving_icon = player_ui_art_motion(player->art, game->iso_path, false, now_s);
            model.title = &player->titles[index];
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            {
                /* Whether this page shows box art, and its package card's own line. */
                static char reported[512];
                char now[sizeof(reported)];
                snprintf(now, sizeof(now), "%s cover=%d index=%d detail=%s", game->disc_id,
                         model.title->cover != NULL ? 1 : 0, index,
                         model.title->library_status_detail);
                if (strcmp(now, reported) != 0) {
                    snprintf(reported, sizeof(reported), "%s", now);
                    printf("[PLAYER_UI_TEST] next_ui_title_page disc=%s\n", now);
                }
            }
#endif
            if (!can_build &&
                player_app_cached_runtime_package_status(app, game) == NK_RUNTIME_PACKAGE_MISSING &&
                model.title->package_state == PLAYER_UI_PACKAGE_MISSING)
                model.inbox_folder = nk_platform_android_package_inbox();
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            /* A PC has no inbox: the regression run's Android page gets a stand-in path, so the
               page's inbox folder and its Choose exported file can be looked at. */
            if (model.host == NK_HOST_ANDROID && !model.inbox_folder &&
                player_app_cached_runtime_package_status(app, game) == NK_RUNTIME_PACKAGE_MISSING &&
                model.title->package_state == PLAYER_UI_PACKAGE_MISSING)
                model.inbox_folder = "Android/data/test/files/package-import";
#endif
            model.inbox_folder_shown = app->settings.developer_mode;
            model.input_note = player_app_input_files_note(app, game->disc_id);
            model.import_line = player_ui_import_line(app);
            /* A game with a package keeps the button, or a newer build could never come in
               (#5524): the file goes to the inbox, whose notice then offers Replace and play. */
            {
                const char *inbox = nk_platform_android_package_inbox();
#ifdef NK_PLAYER_UI_REGRESSION_TEST
                if (model.host == NK_HOST_ANDROID && !inbox) inbox = "Android/data/test/files/package-import";
#endif
                model.android_file_offered =
                    model.inbox_folder != NULL ||
                    (inbox != NULL &&
                     model.title->package_state != PLAYER_UI_PACKAGE_CHECKING &&
                     player_app_android_file_can_replace(app, index));
            }
            {
                /* The exported file being added for this game: one line with its percent. */
                static char working[96];
                if (app->android_file.busy && strcmp(app->android_file.disc_id, game->disc_id) == 0) {
                    if (app->android_file.percent >= 0) {
                        (void)snprintf(working, sizeof(working),
                                       NK_UI_STR(TITLE_ANDROID_FILE_WORKING_FORMAT),
                                       app->android_file.percent);
                        model.android_file_working = working;
                    } else {
                        model.android_file_working = NK_UI_STR(TITLE_ANDROID_FILE_WORKING);
                    }
                }
                model.android_file_busy = app->android_file.busy && model.android_file_working == NULL;
            }
            static PlayerAndroidInboxNotice inbox_notice; /* the model points at its space line */
            NkAndroidInboxReport inbox_report = player->inbox_check.report;
            inbox_report.just_added = player_app_android_file_just_added(
                app, game, player->inbox_check.report_file_serial);
            model.android_inbox_checking = nk_platform_android_package_inbox() &&
                (!player->inbox_check.checked_this_visit || player_ui_nk_inbox_changed(player) ||
                 !player_android_inbox_same_game(&player->inbox_check.game, game) ||
                 player->inbox_check.report_file_serial != app->android_file.finished_serial);
            if (!model.android_inbox_checking && player->inbox_check.checked_this_visit &&
                player_android_inbox_notice(
                    &player->inbox_check.game, game, &inbox_report,
                    player_app_count_games_with_disc_id(app, game->disc_id) > 1,
                    &inbox_notice)) {
                model.android_inbox_state = inbox_notice.state;
                model.android_inbox_plays = inbox_notice.plays;
                model.android_inbox_reason = inbox_notice.reason;
                /* Not while a game runs or starts: the launch would be dropped. Not while a file
                   is being added for this game: it takes the place of the build shown here. */
                if (player_app_can_replace_and_play(app, index) && model.android_file_working == NULL)
                    model.android_inbox_replace = inbox_notice.replace;
            }
            if (!model.android_inbox_checking && inbox_report.just_added)
                player_ui_title_added_file(&model, &player->titles[index], player->inbox_check.copy);
            model.title_index = (size_t)index;
            player_ui_title_cheats(player, app, index, &model);
            player_ui_title_recording(player, app, index, &model);
            const PlayerOnlinePackageFacts *facts = player_app_package_facts(app, index);
            if (facts) {
                model.builder = facts->builder;
                model.missing_features = facts->missing;
                if (facts->missing & NK_RUNTIME_RECORD) model.record_enabled = false;
                if (facts->previous_bytes) {
                    player_ui_format_size(model.previous_size, sizeof(model.previous_size), facts->previous_bytes);
                    bool idle = !app->is_game_running && !app->launch_pending &&
                                !player_app_game_build_running(app, game);
                    model.remove_previous = idle && facts->can_remove_previous;
                    model.go_back = idle && facts->can_go_back;
                }
            }
            if (app->settings.achievements_enabled) {
                /* Static: the rows outlive this function, for the frame that draws them. */
                static PlayerUiAchievementRow rows[PLAYER_ACHIEVEMENTS_LIST_MAX];
                if (app->achievements_list_loaded &&
                    strcmp(app->achievements_list_disc_id, game->disc_id) == 0) {
                    model.achievements_status = player_app_achievements_status_line(app);
                    if (!model.achievements_status[0])
                        model.achievements_status = NK_UI_STR(ADAPTER_ACHIEVEMENT_SET_READY);
                    model.achievement_count = app->achievements_list_count <
                            PLAYER_ACHIEVEMENTS_LIST_MAX
                        ? app->achievements_list_count : PLAYER_ACHIEVEMENTS_LIST_MAX;
                    model.achievement_total = app->achievements_list_total;
                    for (size_t i = 0; i < model.achievement_count; i++) {
                        const PlayerAchievementRow *row = &app->achievements_list[i];
                        rows[i].title = row->title;
                        rows[i].description = row->description;
                        rows[i].points = row->points;
                        rows[i].unlocked = row->unlocked;
                        rows[i].badge = row->badge;
                    }
                    model.achievement_rows = rows;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
                    g_title_achievement_rows = rows;
                    g_title_achievement_count = model.achievement_count;
#endif
                    model.achievements_unlocked = app->achievements_unlocked;
                    model.achievements_points_unlocked = app->achievements_points_unlocked;
                    model.achievements_points_total = app->achievements_points_total;
                    /* The page scrolls and lists every row the player keeps; only a set larger
                       than that says how many it shows and where the rest are. */
                    if (model.achievement_total > model.achievement_count)
                        (void)snprintf(model.achievements_more, sizeof model.achievements_more,
                                       NK_UI_STR(ADAPTER_ACHIEVEMENT_MORE),
                                       model.achievement_count, model.achievement_total);
                } else if (!app->achievements_signed_in) {
                    model.achievements_status = NK_UI_STR(ADAPTER_ACHIEVEMENT_SIGN_IN);
                } else {
                    model.achievements_status = NK_UI_STR(ADAPTER_ACHIEVEMENT_PLAY_TO_LOAD);
                }
                if (nk_offline()) model.achievements_status = NK_UI_STR(SHARED_OFFLINE);
                /* With cheats, the 60 FPS game-logic package or a game whose memory is not
                   where a PSP has it nothing is earned, and the page
                   says why before the game starts (player_app_achievements_block), in the
                   notice shape. */
                model.achievements_notice = player_app_achievements_block(app, index);
                /* Neither signing in nor playing would load a set for such a game. */
                if (player_app_achievements_unsupported(app, index)) model.achievements_status = NULL;
            }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            {
                /* The card's sentence (its notice, else its status line) each time it changes,
                   in hex so every byte reads back, then each row once per change: its state,
                   whether it shows a badge picture or the page's own icon, and its title. */
                static char reported[sizeof app->achievements_status + MAX_DISC_ID_LEN +
                                     sizeof model.achievements_more + 8];
                char now[sizeof(reported)];
                const char *said = model.achievements_notice ? model.achievements_notice
                                                             : model.achievements_status;
                snprintf(now, sizeof(now), "%s|%s|%s", game->disc_id, said ? said : "",
                         model.achievements_more);
                if (strcmp(reported, now) != 0) {
                    snprintf(reported, sizeof(reported), "%s", now);
                    printf("[PLAYER_UI_TEST] next_ui_title_achievements disc=%s status_hex=",
                           game->disc_id);
                    for (const char *c = said; c && *c; c++)
                        printf("%02x", (unsigned)(unsigned char)*c);
                    printf(" more_hex=");
                    for (const char *c = model.achievements_more; *c; c++)
                        printf("%02x", (unsigned)(unsigned char)*c);
                    printf(" notice=%d rows=%zu unlocked=%u points=%u/%u line=%d\n",
                           model.achievements_notice ? 1 : 0, model.achievement_count,
                           (unsigned)model.achievements_unlocked,
                           (unsigned)model.achievements_points_unlocked,
                           (unsigned)model.achievements_points_total,
                           model.achievements_status ? 1 : 0);
                    for (size_t i = 0; i < model.achievement_count; i++) {
                        printf("[PLAYER_UI_TEST] next_ui_title_achievement disc=%s index=%zu "
                               "state=%s icon=%s points=%u title_hex=",
                               game->disc_id, i,
                               model.achievement_rows[i].unlocked ? "unlocked" : "locked",
                               model.achievement_rows[i].badge ? "badge" : "drawn",
                               (unsigned)model.achievement_rows[i].points);
                        for (const char *c = model.achievement_rows[i].title; c && *c; c++)
                            printf("%02x", (unsigned)(unsigned char)*c);
                        printf("\n");
                    }
                }
            }
#endif
            /* The build check's refusal is on the page only while the build
               waits for it; so are the files it waits for (#308). */
            player_ui_input_guide(&model.input_guide,
                                  player->titles[index].build_preflight_message[0] != '\0'
                                      ? player_app_package_build_input(app, index) : NULL,
                                  model.host, player->title_input_summary,
                                  sizeof(player->title_input_summary));
            model.startup_stop = app->is_game_running && app->game_stop == PLAYER_GAME_STOP_NONE &&
                app->startup_stop[0] &&
                player_app_find_built_game(app, app->launch_session.disc_id, app->running_iso_path) == index
                ? app->startup_stop : NULL;
            model.stalled_game_notice_visible = app->stalled_game_notice_visible &&
                (model.startup_stop || (!app->startup_stop[0] &&
                 player->titles[index].package_state == PLAYER_UI_PACKAGE_RUNNING));
            model.stalled_game_dark_picture = app->stalled_game_dark_picture;
            (void)player_app_render_notice(app, app->games[index].disc_id,
                                           &model.render_notice_heading,
                                           &model.render_notice_text);
            model.mode_by_play = player_app_title_has_ace(app, index);
            if (model.mode_by_play && model.title->ace_enabled && !app->build_session.is_building &&
                player_app_title_play_mode(app, index) != PLAYER_PLAY_ACE) {
                /* A pending offer is drawn until the player has seen it (the frame's end,
                   player_ui_title_offer_seen); one seen stays for the rest of this visit. */
                bool kept = player->ace_offer_disc[0] &&
                    strcmp(player->ace_offer_disc, game->disc_id) == 0;
                model.offer_ace = kept || player_app_ace_offer_pending(app, index);
                if (model.offer_ace && !kept) player->ace_offer_unseen = index;
            }
            if (!model.offer_ace) player->ace_offer_disc[0] = '\0';
            model.online_players = nk_adhoc_status_players(
                nk_adhoc_counts_now(app->online_counts, SDL_GetTicks()), game->disc_id);
            /* Local play (#4085): the game this page runs hosts the room, only while the
               runtime says the room is open (#4747). When this device lost the address it
               hosts at, every game's page says that instead, before a game starts (#5662). */
            model.local_play_line = player_app_local_play_address_gone_text(app, false);
            if (model.local_play_line != NULL) {
                model.local_play_warning = true;
            } else if (player->titles[index].package_state == PLAYER_UI_PACKAGE_RUNNING &&
                player_app_local_play_hosting(app)) {
                const char *host = app->launch_session.config.local_play_host;
                char shown[PLAYER_LOCAL_PLAY_ADDRESS_MAX];
                snprintf(shown, sizeof(shown), "%.*s", (int)strcspn(host, "/"), host);
                snprintf(player->title_local_play_line, sizeof(player->title_local_play_line),
                         NK_UI_STR(TITLE_LOCAL_PLAY_HOSTING_FORMAT), shown);
                /* Nobody can join while Android refuses the home network (#5103). */
                if (player_app_local_play_blocked_text(app) != NULL) {
                    snprintf(player->title_local_play_line, sizeof(player->title_local_play_line),
                             "%s", player_app_local_play_blocked_text(app));
                    model.local_play_line_blocked = true;
                }
                model.local_play_line = player->title_local_play_line;
            }
            if (!app->launch_pending && !app->is_game_running &&
                !player_app_game_build_running(app, game)) {
                const PlayerPlayOnline online = player_app_play_online_offer(app, index);
                model.play_online = online != PLAYER_PLAY_ONLINE_NONE;
                model.play_online_builds = online == PLAYER_PLAY_ONLINE_BUILD;
                model.play_online_offline = nk_offline();
            }
            /* The font note is about the next start, so a running game's page leaves it out. */
            if (!app->is_game_running) {
                if (app->wizard.font_slot_detail[0][0] == '\0') {
                    player_app_refresh_font_status(app);
                }
                model.font_note_text = player_app_font_note(app, index);
            }
            model.now_s =player_app_reduce_motion(app) ? 0.0 : now_s;
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            player->title_focus.pressed = play_pressed && !player->title_focus.pending;
            model.primary_focus = &player->title_focus;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            player->test_no_start_note = model.recorded_no_start;
#endif
            action = player_ui_screen_title(player->ui, &model);
            if (model.page == PLAYER_UI_GAME_COPY) player_copy_action(&player->copy, game, &action);
            if (action.kind == PLAYER_UI_ACTION_OPEN_TITLE && other >= 0) {
                if (app->request_launch) player_app_discard_launch_request(app);
                player->ace_build.disc_id[0] = '\0';
                player->title_game = player_game_identity(&app->games[other]);
                app->play_cache[other].next_ms = 0;
                player->title_focus = (PlayerUiTitleFocus){.pending = true};
                player->game_focus = PLAYER_UI_ID_TITLE_PRIMARY;
                player->game_picture = 0;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_GAME_PAGE) {
                player->game_page = (PlayerUiGamePage)action.choice_index;
                player->game_return[player->game_page] = nk_ui_focused(player->ui);
                player->game_parent[player->game_page] = model.page;
                if (player->game_page == PLAYER_UI_GAME_ANDROID_NOTE)
                    player->remember_android = app->settings.skip_android_build_note;
                player->game_picture = 0;
                player->title_focus.pending = false;
                player->game_focus = player->game_page == PLAYER_UI_GAME_DETAILS ? PLAYER_UI_ID_TITLE_PRIMARY :
                                     player->game_page == PLAYER_UI_GAME_OPTIONS ? PLAYER_UI_ID_GAME_DETAILS :
                                     PLAYER_UI_ID_TITLE_BACK;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_ANDROID_NOTE_TOGGLE) {
                player->remember_android = !player->remember_android;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_GAME_PICTURE) {
                ++player->game_picture;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_BACK && model.page != PLAYER_UI_GAME_HOME) {
                player_ui_game_back(player);
                action.kind = PLAYER_UI_ACTION_NONE;
            }
            /* The package worker checks the newly selected variant. Never build
               on an empty cache, a failed check, a different card or a later visit. */
            if (player->ace_build.disc_id[0]) {
                const PlayerRuntimePackageCacheEntry *entry = &app->runtime_package_cache[index];
                if (action.kind != PLAYER_UI_ACTION_NONE ||
                    app->launch_pending || app->is_game_running || app->build_session.is_building ||
                    !player_game_same_package(&player->ace_build, game) ||
                    strcmp(player->ace_build.iso_path, game->iso_path) != 0 ||
                    player_app_runtime_package_check_failed(app, game)) {
                    player->ace_build.disc_id[0] = '\0';
                } else if (player_runtime_package_cache_entry_is_for(entry, game) &&
                           entry->status_valid && !entry->validation_pending) {
                    player->ace_build.disc_id[0] = '\0';
                    if (entry->status == NK_RUNTIME_PACKAGE_MISSING ||
                        entry->status == NK_RUNTIME_PACKAGE_STALE ||
                        entry->status == NK_RUNTIME_PACKAGE_INCOMPATIBLE) {
                        action.kind = PLAYER_UI_ACTION_PRIMARY;
                        action.primary = entry->status == NK_RUNTIME_PACKAGE_INCOMPATIBLE
                            ? PLAYER_UI_PRIMARY_REBUILD : PLAYER_UI_PRIMARY_BUILD;
                        action.title_index = (size_t)index;
                    }
                }
            }
            if (action.kind == PLAYER_UI_ACTION_TURN_ON_ACE ||
                action.kind == PLAYER_UI_ACTION_ACE_NOT_NOW) {
                if (model.offer_ace) {
                    /* An answer is the player's own: the offer was seen. */
                    (void)player_app_take_ace_offer(app, index);
                    player->ace_offer_unseen = -1;
                    player->ace_offer_disc[0] = '\0';
                    nk_ui_focus(player->ui, PLAYER_UI_ID_TITLE_PRIMARY);
                    if (action.kind == PLAYER_UI_ACTION_TURN_ON_ACE) {
                        if (app->title_enhancements[index].available)
                            player_app_set_title_60hz(app, index, true);
                        else
                            player_app_set_title_play_mode(app, index, PLAYER_PLAY_ACE);
                        if (can_build && game->enhancement_package_id[0]) player->ace_build = *game;
                    }
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_BACK) {
                nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_STALL_STOP_GAME && model.startup_stop) {
                player_app_stop_game(app);
                /* While the game still ends, its page stays and says so. */
                if (!app->is_game_running) (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_TOGGLE_60FPS) {
                if (player->titles[index].enhancement_enabled) {
                    player_app_set_title_60hz(app, index,
                                              !player->titles[index].enhancement_on);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_TOGGLE_LEARN) {
                (void)player_app_set_learning(app, index, !model.learning);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_TOGGLE_RECORD_NEXT) {
                player_app_set_record_next(app, index, !player_app_record_next(app, index));
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_CYCLE_PLAY_MODE) {
                if (player->titles[index].ace_enabled) {
                    player_app_cycle_title_play_mode(app, index);
                    /* The Fonts card can appear above Play mode. Reveal the button
                       again unless a later input has already moved focus away. */
                    if (nk_ui_focused(player->ui) == PLAYER_UI_ID_TITLE_ACE) {
                        nk_ui_focus(player->ui, PLAYER_UI_ID_TITLE_ACE);
                    }
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_OPEN_PLAY_OPTIONS) {
                if (player->titles[index].options_enabled) {
                    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                    player_app_open_title_enhanced(app, index);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS ||
                       action.kind == PLAYER_UI_ACTION_FONT_NOTE_CHOOSE_FONTS) {
                /* main.c opens Settings > PSP fonts and looks for a PSP, or on a device that is
                   not a PC opens its font picker; Back comes here. */
                nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            } else if (action.kind == PLAYER_UI_ACTION_OPEN_SAVES) {
                if (player->titles[index].save_folder_enabled) {
                    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                    if (nk_ui_router_push(player->router, PLAYER_UI_ROUTE_SAVES))
                        player_ui_open_saves(player, app); /* it reads for the page that is open */
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_OPEN_CHEATS) {
                if (player->cheats_offered) {
                    player_ui_open_cheats(player, app, index);
                    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_CHEATS);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_ADD_TO_STEAM) {
                if (player->titles[index].can_add_to_steam) {
                    player_ui_open_steam(player, app, index);
                    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_STEAM);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_BUILD_FOR_ANDROID) {
                if (player->titles[index].can_build_for_android) {
                    if (model.page == PLAYER_UI_GAME_ANDROID_NOTE) {
                        player_app_skip_android_build_note(app, player->remember_android);
                        player_ui_game_back(player);
                    }
                    player_ui_open_android(player, app);
                    /* Continue closed the note. Return to Android on the device list. */
                    nk_ui_router_set_focus(player->router, PLAYER_UI_ID_DEVICE_ANDROID);
                    player->game_focus = 0;
                    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ANDROID);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_REMOVE_TITLE) {
                if (player_ui_open_remove(player, app, index)) {
                    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                    (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_REMOVE);
                } else {
                    /* No plan, so nothing is removed: say why rather than ignore the press. */
                    const char *blocker = player_app_removal_blocker(app, index);
                    player_app_set_error(
                        app, "REMOVE_PLAN_FAILED", NK_UI_STR(ADAPTER_REMOVE_ERROR_TITLE),
                        blocker != NULL
                            ? blocker
                            : NK_UI_STR(ADAPTER_REMOVE_PATH_TOO_LONG),
                        NK_UI_STR(ADAPTER_RECOVERY_BACK), VIEW_LIBRARY);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_PRIMARY &&
                       action.primary == PLAYER_UI_PRIMARY_STOP_GAME) {
                /* Stopping loses what was not saved, so it asks first, as
                   quitting with a game running does. */
                player->stop_focus_pending = true;
                nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
                (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_STOP);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_PRIMARY ||
                       action.kind == PLAYER_UI_ACTION_PLAY_ONLINE ||
                       action.kind == PLAYER_UI_ACTION_OPEN_SAVE_FOLDER ||
                       action.kind == PLAYER_UI_ACTION_REPORT_PROBLEM) {
                if (out_action != NULL) *out_action = action;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_STOP) {
        int index = player_app_resolve_game(app, &player->title_game);
        /* The question goes when there is nothing left to stop: the game
           ended by itself, or its title left the library. */
        if (!app->is_game_running || player_app_game_stopping(app) || index < 0) {
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerUiStopModel model;
            if (player->stop_focus_pending) {
                nk_ui_focus(player->ui, PLAYER_UI_ID_STOP_KEEP);
                player->stop_focus_pending = false;
            }
            memset(&model, 0, sizeof(model));
            /* STOP GAME stops the game that runs, which may not be this page's. */
            model.title = app->launch_session.game_title[0] != '\0'
                ? app->launch_session.game_title : app->games[index].title_name;
            model.title_index = (size_t)index;
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_stop(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_PRIMARY) {
                if (out_action != NULL) *out_action = action;
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_LEAVE) {
        PlayerUiLeaveModel model;
        char running[NK_MAX_TITLE_LEN + 128];
        if (player->leave_focus_pending) {
            nk_ui_focus(player->ui, PLAYER_UI_ID_LEAVE_CANCEL);
            player->leave_focus_pending = false;
        }
        memset(&model, 0, sizeof(model));
        NkHostKind host = nk_platform_host_kind();
#ifdef NK_PLAYER_UI_REGRESSION_TEST
        if (getenv("NK_UI_TEST_ANDROID_LEAVE")) host = NK_HOST_ANDROID;
#endif
        /* On Android the setting hides the system bars: there is no window to go back to. */
        model.full_screen = app->settings.launcher_fullscreen && player_ui_host_is_pc(host);
        if (app->is_game_running && app->game_stop == PLAYER_GAME_STOP_NONE) {
            /* The close box's words, on one line: this card is that question too. */
            (void)player_app_quit_confirmation_message(app, running, sizeof(running));
            for (char *at = running; (at = strchr(at, '\n')) != NULL;) *at = ' ';
            model.running_game = nk_ui_frame_text(player->ui, running);
        }
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_leave(player->ui, &model);
        if (action.kind != PLAYER_UI_ACTION_NONE) {
            if (action.kind != PLAYER_UI_ACTION_BACK && out_action != NULL) *out_action = action;
            (void)nk_ui_router_pop(player->router);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_ADD_BUILD) {
        PlayerUiAddBuildModel model;
        if (player->add_build_focus_pending) {
            nk_ui_focus(player->ui, PLAYER_UI_ID_ADD_BUILD_CANCEL);
            player->add_build_focus_pending = false;
        }
        memset(&model, 0, sizeof(model));
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_add_build(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_ADD_BUILD) {
            if (out_action != NULL) *out_action = action;
            (void)nk_ui_router_pop(player->router);
            player->add_build_pushed = false;
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_UPDATE_QUESTION) {
        PlayerUiUpdateQuestionModel model;
        memset(&model, 0, sizeof(model));
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_update_question(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_UPDATE_QUESTION) {
            if (out_action != NULL) *out_action = action;
            (void)nk_ui_router_pop(player->router);
            player->update_question_pushed = false;
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_REMOVE && player_app_removal_running(app)) {
        PlayerUiRemoveModel model;
        memset(&model, 0, sizeof(model));
        model.title = app->removal.title;
        model.removing = true;
        model.progress = player->remove_progress;
        if (app->removal.phase == PLAYER_REMOVAL_CHECKING_DISC) {
            (void)snprintf(player->remove_progress, sizeof(player->remove_progress),
                           NK_UI_STR(REMOVE_RUNNING_DISC_FORMAT), app->removal.percent);
        } else if (app->removal.phase == PLAYER_REMOVAL_DELETING) {
            (void)snprintf(player->remove_progress, sizeof(player->remove_progress),
                           NK_UI_STR(REMOVE_RUNNING_FILES_FORMAT),
                           (unsigned long)app->removal.files);
        } else {
            (void)snprintf(player->remove_progress, sizeof(player->remove_progress), "%s",
                           NK_UI_STR(REMOVE_RUNNING_START));
        }
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_remove(player->ui, &model);
    } else if (route == PLAYER_UI_ROUTE_ONLINE_UPDATE) {
        PlayerUiOnlineUpdateModel model;
        if (player->online_update_focus_pending) {
            nk_ui_focus(player->ui, PLAYER_UI_ID_ONLINE_UPDATE_UPDATE);
            player->online_update_focus_pending = false;
        }
        memset(&model, 0, sizeof(model));
        model.version = app->update.check.newest.version;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_online_update(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_ONLINE_UPDATE) {
            if (out_action != NULL) *out_action = action;
            (void)nk_ui_router_pop(player->router);
            player->online_update_pushed = false;
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_REMOVE) {
        int index = player_app_resolve_game(app, &player->title_game);
        player_ui_remove_sizes_poll(player);
        /* The dialog closes if its title left the library or can no longer
           be removed (a build or a launch started under it). A cancelled build that is
           still ending keeps it open: Remove waits for that (#5921). */
        if (index < 0 || !player_app_removal_offered(app, index)) {
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerUiRemoveModel model;
            if (player->remove_focus_pending) {
                nk_ui_focus(player->ui, player->remove_no_backup != PLAYER_NO_BACKUP_NONE
                                            ? PLAYER_UI_ID_REMOVE_NO_BACKUP_BACK
                                            : PLAYER_UI_ID_REMOVE_CANCEL);
                player->remove_focus_pending = false;
            }
            memset(&model, 0, sizeof(model));
            model.title = app->games[index].title_name;
            model.disc_id = app->games[index].disc_id;
            model.image_label = player_app_image_label(app, index);
            /* A file picked on Android is named here even when it is the disc's only copy (#6184). */
            if (!model.image_label && app->games[index].document_name[0]) {
                model.image_label = app->games[index].document_name;
            }
            model.title_index = (size_t)index;
            model.items = player->remove_items;
            model.item_count = player->remove_item_count;
            model.measuring = player->remove_sizes != NULL;
#ifdef NK_PLAYER_UI_REGRESSION_TEST
            if (player->remove_sizes) SDL_SetAtomicInt(&player->remove_sizes->shown, 1);
#endif
            model.sizes_unknown = !model.measuring && !player->remove_sized;
            model.has_saves = player->remove_plan.has_saves;
            model.saves_bytes = player->remove_plan.saves_bytes;
            model.delete_saves = player->remove_delete_saves;
            model.has_disc_copy = player->remove_plan.has_disc_copy;
            model.disc_copy_bytes = player->remove_plan.disc_copy_bytes;
            model.delete_disc_copy = player->remove_delete_disc_copy;
            model.files_shared = player->remove_plan.files_shared;
            model.imported_bytes = player->remove_plan.imported_bytes;
            model.wait = player_app_build_stopping_text(app);
            if (player->remove_no_backup != PLAYER_NO_BACKUP_NONE) {
                model.no_backup = player_no_backup_text(player->remove_no_backup);
            }
            for (size_t i = 0; i < sizeof(model.imported_discs) / sizeof(model.imported_discs[0]); i++) {
                const char *path = player->remove_plan.imported_discs[i];
                const char *name = path + strlen(path);
                while (name > path && name[-1] != '/' && name[-1] != '\\') name--;
                model.imported_discs[i] = name;
            }
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_remove(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_REMOVE_NO_BACKUP_BACK) {
                player->remove_no_backup = PLAYER_NO_BACKUP_NONE;
                player->remove_focus_pending = true;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_REMOVE_TOGGLE_SAVES) {
                player->remove_delete_saves = !player->remove_delete_saves;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_REMOVE_TOGGLE_DISC_COPY) {
                player->remove_delete_disc_copy = !player->remove_delete_disc_copy;
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_REMOVE_CONFIRM) {
                /* The removal starts after this frame, and this card shows it until
                   player_ui_nk_removal_ended; the library then focuses the card that takes
                   this one's place on the screen. The size worker holds none of the files it
                   deletes. */
                if (out_action != NULL) *out_action = action;
                player_ui_remove_sizes_end(player);
                player_ui_library_focus_place_of(player, app, (size_t)index);
                player->library_focus_pending = false;
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_SAVES) {
        int index = player_app_resolve_game(app, &player->title_game);
        /* The dialog closes if its title left the library. */
        if (index < 0) {
            player->saves_waiting_pick = false;
            app->saves_pick_ready = false;
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerUiSavesModel model;
            const char *blocked = player_app_saves_blocker(app, index);
            /* A copy uses its private ZIP, so starting a game does not cancel it. */
            if (blocked != NULL) {
                if (player->saves_ask != PLAYER_UI_SAVES_ASK_COPYING)
                    player->saves_ask = PLAYER_UI_SAVES_ASK_NONE;
            } else if (player->saves_read_blocked && !player->saves_list_due) {
                player->saves_read_blocked = false;
                player->saves_room_due = true;
                player_ui_saves_list_read(player, app);
            }
            if (player->saves_focus != 0u) {
                nk_ui_focus(player->ui, player->saves_focus);
                player->saves_focus = 0u;
            }
            memset(&model, 0, sizeof(model));
            model.title = app->games[index].title_name;
            model.title_index = (size_t)index;
            model.host = player_ui_nk_host();
            model.has_saves = player->saves_has;
            model.saves_unsure = player->saves_unsure;
            model.saves_bytes = player->saves_bytes;
            model.saves_part_unread = player->saves_part_unread;
            model.rows = player->saves_rows;
            model.row_count = player_ui_saves_page_rows(player);
            model.first_row = player->saves_first;
            model.total = player->saves_total;
            model.listed = player->saves_list_count;
            model.backups_unread = player->saves_backups_unread;
            model.ask = player->saves_ask;
            model.now_s = player_ui_nk_now_s(player);
            if (player_ui_saves_working(player, app)) {
                model.ask = PLAYER_UI_SAVES_COPYING;
                model.copy_name = player->saves_job->name;
                model.copy_percent = SDL_GetAtomicInt(&player->saves_job->percent);
                model.copy_stopping = SDL_GetAtomicInt(&player->saves_job->cancel) != 0;
            }
            model.ask_row = player->saves_ask_row;
            model.ask_name = player->saves_ask_name;
            if (player->save_copy_job) {
                model.copy_preparing = true;
                model.copy_percent = SDL_GetAtomicInt(&player->save_copy_job->percent);
                model.now_s = player_app_reduce_motion(app) ? 0.0 : player_ui_nk_now_s(player);
            }
            if (player->saves_look.offer.name[0]) {
                model.bring_in_name = player->saves_look.offer.name;
                model.bring_in_question = player->saves_bring_in_question;
                model.bring_in_note = player->saves_bring_in_note;
            }
            model.bring_in_problem = player->saves_bring_in_problem;
            if (player->saves_place == PLAYER_SAVES_SHARED_STICK) {
                model.units = player->saves_units;
                model.unit_count = player->saves_unit_count;
                model.units_more = player->saves_units_more;
                model.units_note = player->saves_units_note;
                model.stick_usage = player->saves_stick_usage;
                model.stick_low = player->saves_stick_low;
            }
            model.refused = player->saves_refused;
            model.refused_count = player->saves_refused_count;
            model.refused_more = player->saves_refused_more;
            model.kept = player->saves_kept;
            model.kept_count = player->saves_kept_count;
            model.kept_more = player->saves_kept_more;
            model.units_problem = player->saves_units_problem;
            model.unusable = player->saves_part_missing;
            model.status = player->saves_status_now[0] != '\0' ? player->saves_status_now : player->saves_status;
            model.status_kind = player->saves_status_kind;
            model.blocked = blocked;
            if (!player->saves_listed && !player_ui_saves_working(player, app)) {
                /* A slow drive: the card is there, and says what it waits for. */
                model.reading = true;
                if (!blocked) model.blocked = NK_UI_STR(ADAPTER_SAVES_READING);
            }
            if (!blocked && player->saves_waiting_pick && nk_platform_host_kind() == NK_HOST_ANDROID) {
                model.blocked = NK_UI_STR(ADAPTER_SAVES_READING);
                model.status = "";
            }
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_saves(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                if (model.ask != PLAYER_UI_SAVES_ASK_NONE) {
                    /* Back answers the question with Cancel first. */
                    player_ui_saves_op(player, app, index, PLAYER_UI_SAVES_CANCEL, NULL);
                } else {
                    player_ui_nk_cancel_save_pick(player, app);
                    (void)nk_ui_router_pop(player->router);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_SAVES) {
                if (!player->saves_waiting_pick) {
                    player_ui_saves_op(player, app, index, (unsigned)action.primary, out_action);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_STEAM) {
        int index = player_app_resolve_game(app, &player->title_game);
        /* The dialog closes if its title left the library. */
        if (index < 0) {
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerUiSteamModel model;
            if (player->steam_focus != 0u) {
                nk_ui_focus(player->ui, player->steam_focus);
                player->steam_focus = 0u;
            }
            memset(&model, 0, sizeof(model));
            model.title = player->steam_plan.app_name;
            model.title_index = (size_t)index;
            model.accounts = player->steam_accounts;
            model.account_count = player->steam_plan.account_count;
            model.chosen = player->steam_chosen;
            model.command = player->steam_command;
            model.portable = player->steam_plan.portable;
            model.achievements = player_app_achievements_need_play(app, index);
            model.blocked = player->steam_plan.ready ? NULL : player->steam_blocked;
            model.status = player->steam_status;
            model.status_kind = player->steam_status_kind;
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_steam(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_STEAM) {
                player_ui_steam_op(player, app, (unsigned)action.primary);
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_STEAM_ART) {
        int index = player_app_resolve_game(app, &player->title_game);
        if (index < 0) {
            /* Add to Steam under it closes next, as this one does. */
            (void)nk_ui_router_pop(player->router);
        } else {
            const NkSteamArtPage *page = &app->steam_art;
            PlayerUiSteamArtModel model;
            /* A stage, a request and the question each open on their own control. */
            const unsigned screen = 1u + (unsigned)page->stage * 4u +
                                    (nk_steam_art_page_waiting(page) ? 1u : 0u) +
                                    (player->steam_art_ask ? 2u : 0u);
            memset(&model, 0, sizeof(model));
            if (screen != player->steam_art_screen) {
                player->steam_art_screen = screen;
                nk_ui_focus(player->ui, player_ui_steam_art_focus(page, player->steam_art_ask));
            }
            model.title = player->steam_plan.app_name;
            model.title_index = (size_t)index;
            model.page = page;
            model.ask_replace = player->steam_art_ask;
            if (player->steam_art_note[0] != '\0') {
                model.note = player->steam_art_note;
                model.note_kind = player->steam_art_note_kind;
            } else {
                model.note = nk_steam_art_status_text(page->status);
                model.note_kind = PLAYER_UI_NOTE_WARNING;
            }
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_steam_art(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                player->steam_art_note[0] = '\0';
                player->steam_art_ask = false;
                if (!nk_steam_art_page_back(&app->steam_art)) {
                    (void)nk_ui_router_pop(player->router);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_STEAM_ART) {
                player_ui_steam_art_op(player, app, (unsigned)action.primary);
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_ANDROID) {
        int index = player_app_resolve_game(app, &player->title_game);
        /* The dialog closes if its title left the library. */
        if (index < 0) {
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerAndroidExport *export_state = &app->android_export;
            const PackageBuildSession *build = &app->build_session;
            PlayerUiAndroidModel model;
            const char *apk_path = export_state->apk_path;
            const char *apk_name;
            memset(&model, 0, sizeof(model));
            GameRecord target;
            bool available = player_app_android_export_variant(app, index, &target);
            const char *version = !available ? NK_UI_STR(ADAPTER_MODE_ACE)
                : !target.enhancement_package_id[0] ? NK_UI_STR(SETTINGS_STANDARD)
                : target.enhancement_hook_only ? NK_UI_STR(ADAPTER_QUEUE_CULL)
                : strchr(target.enhancement_package_id, '+') ? NK_UI_STR(ADAPTER_QUEUE_BOTH)
                : NK_UI_STR(ADAPTER_QUEUE_TIMING);
            snprintf(player->android_title, sizeof(player->android_title), "%s - %s",
                     version, app->games[index].title_name);
            model.title = player->android_title;
            model.title_index = (size_t)index;
            const PlayerAndroidExportState shown = player_app_android_export_state_for(app, index);
            model.stage = player_ui_android_stage(app, index);
            /* Focus follows what changed: a new APK goes to Build, a stage this dialog has
               just reached to the control it leads to. */
            if (export_state->apk_pick_ready) {
                export_state->apk_pick_ready = false;
                player->android_focus = PLAYER_UI_ID_ANDROID_BUILD;
            }
            if (shown != player->android_shown) {
                if ((int)player->android_shown >= 0) {
                    player->android_focus = player_ui_android_focus_for(model.stage);
                    nk_ui_open_page(player->ui); /* each stage is a card of its own */
                }
                player->android_shown = shown;
            }
            if (player->android_focus != 0u) {
                nk_ui_focus(player->ui, player->android_focus);
                player->android_focus = 0u;
            }
            /* An APK chosen in another game's dialog meanwhile is not this build's. */
            if (model.stage == PLAYER_UI_ANDROID_BUILDING) apk_path = build->android_apk_path;
            apk_name = apk_path;
            for (const char *p = apk_path; *p != '\0'; ++p) {
                if (*p == '/' || *p == '\\') apk_name = p + 1;
            }
            model.apk_name = apk_name[0] != '\0' ? apk_name : NULL;
            if (model.stage == PLAYER_UI_ANDROID_BUILDING) {
                model.progress = build->current_message[0] ? build->current_message
                                                           : build->current_stage_name;
                model.parts_done = build->parts_completed;
                model.parts_total = build->parts_total;
            } else if (player_app_android_export_blocked(app, index)) {
                /* One build at a time: the PC build, or Android's for another game. */
                model.blocked = NK_UI_STR(REMOVE_ANDROID_BUSY);
            } else if (!available) {
                model.blocked = player_app_title_60hz_blocked(app, index)
                    ? NK_UI_STR(ADAPTER_TITLE_ENHANCEMENT_MISSING)
                    : player_app_title_cull_problem(app, index);
                if (!model.blocked[0]) model.blocked = NK_UI_STR(ADAPTER_PART_CULL_NOT_IN_GAME);
            }
            model.replaces_other_image = player_app_android_export_replaces_other_image(app, index);
            model.folder = export_state->folder;
            model.more = player->android_more;
            model.problem = export_state->failure_message;
            model.log_path = export_state->log_file_path;
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_android(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                (void)nk_ui_router_pop(player->router);
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_ANDROID) {
                player_ui_android_op(player, app, index, (unsigned)action.primary);
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_CHEATS) {
        int index = player_app_resolve_game(app, &player->title_game);
        /* The panel closes if its title left the library. */
        if (index < 0) {
            (void)nk_ui_router_pop(player->router);
        } else {
            PlayerUiCheatsModel model;
            if (player->cheats_focus != 0u) {
                nk_ui_focus_return(player->ui, player->cheats_focus);
                player->cheats_focus = 0u;
            }
            memset(&model, 0, sizeof(model));
            model.title = app->games[index].title_name;
            model.title_index = (size_t)index;
            player_ui_cheats_fill(player, app, &model);
            model.logical_width = scale.logical_w;
            model.logical_height = scale.logical_h;
            action = player_ui_screen_cheats(player->ui, &model);
            if (action.kind == PLAYER_UI_ACTION_BACK) {
                if (model.details) {
                    player->cheats_focus = PLAYER_UI_ID_CHEATS_INFO_BASE + (NkUiId)(model.details - 1);
                    player->cheats_details = 0;
                } else {
                    (void)nk_ui_router_pop(player->router);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            } else if (action.kind == PLAYER_UI_ACTION_CHEATS) {
                if ((unsigned)action.primary == PLAYER_UI_CHEATS_SEARCH) {
                    player_ui_nickname_open(player, false, false);
                    player->nickname_is_cheat_search = true;
                    player->nickname_return_focus = PLAYER_UI_ID_CHEATS_SEARCH;
                    ui_keyboard_init(&player->nickname_keyboard, player->nickname_text,
                                     sizeof(player->cheats_query) - 1u, player_ui_find_accepts, NULL);
                    snprintf(player->nickname_text, sizeof(player->nickname_text), "%s", player->cheats_query);
                } else {
                    player_ui_cheats_op(player, app, (unsigned)action.primary);
                }
                action.kind = PLAYER_UI_ACTION_NONE;
            }
        }
    } else if (route == PLAYER_UI_ROUTE_REBUILD) {
        PlayerUiRebuildModel model;
        memset(&model, 0, sizeof(model));
        if (player->rebuild_focus_pending) {
            nk_ui_focus(player->ui, PLAYER_UI_ID_REBUILD_PRIMARY);
            player->rebuild_focus_pending = false;
        }
        model.origin = player->rebuild_origin;
        const PlayerGameIdentity *target = model.origin == PLAYER_UI_REBUILD_TITLE
            ? &player->title_game
            : player_app_rebuild_reminder_visible(app) ? &app->outdated.reminder_game : NULL;
        int index = player_app_resolve_game(app, target);
        model.offer_others = player_app_rebuild_has_others(app, target ? target->disc_id : NULL);
        if (index >= 0) {
            model.title = app->games[index].title_name[0]
                ? app->games[index].title_name : NK_UI_STR(ADAPTER_TITLE_FALLBACK);
            model.text = PLAYER_REBUILD_REMINDER_TEXT;
        } else {
            (void)player_app_rebuild_prompt_text(app, player->rebuild_text,
                                                 sizeof(player->rebuild_text));
            model.text = player->rebuild_text;
        }
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_rebuild(player->ui, &model);
        if (action.kind == PLAYER_UI_ACTION_REBUILD) {
            if (model.origin == PLAYER_UI_REBUILD_TITLE) action.title_index = (size_t)index;
            player->rebuild_origin = PLAYER_UI_REBUILD_NONE;
            if (out_action != NULL) *out_action = action;
            (void)nk_ui_router_pop(player->router);
            player->rebuild_pushed = false;
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_ABOUT) {
        PlayerUiAboutModel model;
        memset(&model, 0, sizeof(model));
        model.version_line = player->version_line;
        model.build_commit = NK_PLAYER_BUILD_COMMIT;
        model.data_root_line = player->data_root_line;
        model.love_all = player_app_has_theme_unlock(app, LAUNCHER_THEME_UNLOCK_WAVE);
        /* Stored On in a build that cannot fetch the news shows no card (#5061). */
        model.news_on = app->settings.online_news && app->news_available;
        model.go_offline = nk_offline();
        model.news_state = app->news_state;
        model.news_feed = &app->news_feed;
        model.news_error = app->news_error;
        model.logical_width = scale.logical_w;
        model.logical_height = scale.logical_h;
        action = player_ui_screen_about(player->ui, &model);
        player->about_drawn = !app->close_confirmation_pending;
        if (action.kind == PLAYER_UI_ACTION_OPEN_LOVE_ALL) {
            player_ui_love_all_open(player, player_app_reduce_motion(app), now_s);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    } else if (route == PLAYER_UI_ROUTE_LOVE_ALL) {
        action = player_ui_render_love_all(player, scale, love_all_shown);
        player->love_all_drawn = true;
        if (action.kind == PLAYER_UI_ACTION_BACK) {
            (void)nk_ui_router_pop(player->router);
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    }
    /* The top-bar sections switch the root screen. */
    if ((action.kind == PLAYER_UI_ACTION_QUEUE && (PlayerUiQueueOp)action.primary == PLAYER_UI_QUEUE_OPEN) ||
        nk_ui_bar_status(player->ui)->open_queue) {
        if (route != PLAYER_UI_ROUTE_QUEUE) {
            player->queue_first = 0u;
            player->queue_follow_disc[0] = 0;
            player->queue_follow_button = 0u;
            nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
            (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_QUEUE);
        }
        action.kind = PLAYER_UI_ACTION_NONE;
    } else if (action.kind == PLAYER_UI_ACTION_OPEN_ABOUT) {
        /* About opens over the screen it was chosen from, so Back returns
           there with the ABOUT tab focused. */
        nk_ui_router_set_focus(player->router, PLAYER_UI_ID_TAB_ABOUT);
        (void)nk_ui_router_push(player->router, PLAYER_UI_ROUTE_ABOUT);
        nk_ui_focus(player->ui, PLAYER_UI_ID_TAB_ABOUT);
        action.kind = PLAYER_UI_ACTION_NONE;
    } else if (action.kind == PLAYER_UI_ACTION_OPEN_LIBRARY) {
        (void)nk_ui_router_replace(player->router, PLAYER_UI_ROUTE_LIBRARY);
        nk_ui_focus(player->ui, PLAYER_UI_ID_TAB_LIBRARY);
        action.kind = PLAYER_UI_ACTION_NONE;
    }
    if (app->request_launch && route == PLAYER_UI_ROUTE_TITLE &&
        nk_ui_router_current(player->router) != route)
        player_app_discard_launch_request(app);
    /* Another page opened while the launch waits for the version check: that page wins. */
    if (player_app_online_start_waiting(app) &&
        nk_ui_router_current(player->router) != PLAYER_UI_ROUTE_LIBRARY &&
        nk_ui_router_current(player->router) != PLAYER_UI_ROUTE_TITLE)
        player_app_discard_launch_request(app);
    /* The action is handed back before the frame is finished: its route has
       already changed (a confirmation dialog closed, the rebuild prompt was
       answered), so a frame that cannot be drawn must not drop it. */
    /* The two pages normally rebuild immediately. Only ask a second
       question when this game (or one in the banner) has another old build. */
    if (action.kind == PLAYER_UI_ACTION_REBUILD) {
        PlayerUiRebuildOp op = (PlayerUiRebuildOp)action.primary;
        bool title = op == PLAYER_UI_REBUILD_TITLE && action.title_index < (size_t)app->game_count;
        const char *disc = title ? player->title_game.disc_id : NULL;
        if ((title || op == PLAYER_UI_REBUILD_ALL) && player_app_rebuild_has_others(app, disc)) {
            player->rebuild_origin = op;
            action.kind = PLAYER_UI_ACTION_NONE;
        }
    }
    if (action.kind == PLAYER_UI_ACTION_NONE) action = rebuild_answer;
    if (out_action != NULL && action.kind != PLAYER_UI_ACTION_NONE) {
        *out_action = action;
    }
    nk_ui_router_set_focus(player->router, nk_ui_focused(player->ui));
    player_ui_secret_draw(player, scale, now_s);
    if (app->close_confirmation_pending) player_ui_quit_notice(player->ui, scale);
    player_ui_art_end(player->art);
    draw_list = nk_ui_end(player->ui);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    player->test_draw = draw_list;
#endif
    if (nk_ui_take_prompt_back(player->ui)) {
        /* Back closes a card over the Saves page, not the pick under it. */
        if (player->saves_waiting_pick && !player_ui_nk_save_pick_waits(player, app))
            player_ui_nk_cancel_save_pick(player, app);
        player_ui_push_system_back(player);
    } else if (app->saves_pick_ready && !player_ui_nk_save_pick_waits(player, app)) {
        /* Consume a completed save only after the card and prompt bar have both
           handled this frame's input. Back must beat a simultaneous completion,
           and Enter cannot also answer a new question or start another pick. */
        if (player->saves_waiting_pick && player_ui_nk_holds_save_pick(player, app)) {
            app->saves_pick_ready = false;
            player->saves_waiting_pick = false;
            player_ui_saves_status(player, PLAYER_UI_NOTE_NEUTRAL, "");
            player_ui_saves_add(player, app, player_app_resolve_game(app, &player->title_game),
                                app->saves_picked, false, false);
        } else {
            player_ui_nk_cancel_save_pick(player, app);
        }
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    if (g_title_achievement_count) {
        player_ui_title_report_achievement_rows(draw_list, g_title_achievement_count,
                                                g_title_achievement_rows);
        g_title_achievement_count = 0u;
    }
    if (player_ui_nk_test_route(player) == PLAYER_UI_ROUTE_TITLE) {
        player_ui_title_report_scroll(player->ui, draw_list);
    }
#endif
    /* The inspector's own close button turns it off in Clay; the setting follows, so the
       next frame does not turn the panel on again. */
    if (app->settings.developer_mode && app->dev_log.inspect_layout &&
        !nk_ui_layout_debug(player->ui)) {
        app->dev_log.inspect_layout = false;
        player_dev_log_add(app, "ui", "layout inspector off (closed from its panel)");
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    /* Stands in for a frame nk_ui could not finish, on the frame that confirms
       Remove from library. */
    if (getenv("NK_UI_TEST_FAIL_REMOVE_CONFIRM_FRAME") != NULL && out_action != NULL &&
        out_action->kind == PLAYER_UI_ACTION_REMOVE_CONFIRM) {
        puts("[PLAYER_UI_TEST] UI_FRAME_NOT_DRAWN");
        draw_list = NULL;
    }
#endif
    if (draw_list == NULL) return false;
    player_ui_access_frame(player->access, (float)safe_px.x0, (float)safe_px.y0);
    /* Counted once the frame is on the window, below. */
    if (player->ace_offer_unseen >= 0 &&
        !player_ui_title_offer_seen(player->ui, draw_list, player->window_seen)) {
        player->ace_offer_unseen = -1;
    }
#ifdef NK_PLAYER_UI_REGRESSION_TEST
    {
        /* The focused control, and whether this frame drew it and drew it whole (no scroll or
           bar cut any of its parts), each time one of them changes. */
        static NkUiId reported_focus;
        static int reported_whole = -1;
        NkUiId focus = nk_ui_focused(player->ui);
        int drawn = 0;
        int whole = 1;
        for (uint32_t i = 0; focus != 0u && i < draw_list->ncmd; ++i) {
            const NkUiDrawCmd *c = &draw_list->cmd[i];
            if (c->element_id != focus || c->kind == NK_UI_DRAW_SCISSOR_START ||
                c->kind == NK_UI_DRAW_SCISSOR_END) {
                continue;
            }
            drawn = 1;
            if (c->clip[0] > c->bounds[0] || c->clip[1] > c->bounds[1] ||
                c->clip[2] < c->bounds[2] || c->clip[3] < c->bounds[3] ||
                c->clip[2] <= c->clip[0] || c->clip[3] <= c->clip[1]) {
                whole = 0;
            }
        }
        whole = drawn && whole;
        if (focus != reported_focus || whole != reported_whole) {
            reported_focus = focus;
            reported_whole = whole;
            printf("[PLAYER_UI_TEST] next_ui_focus_drawn focus=%u route=%d drawn=%d whole=%d\n",
                   (unsigned)focus, (int)route, drawn, whole);
        }
    }
    {
        /* The page and how far its card is scrolled, each time one of them changes. */
        static unsigned reported_page;
        static int reported_offset = -1;
        NkUiRect card;
        NkUiScrollState scroll;
        if (nk_ui_element_rect(player->ui, FLOW_ID_CARD, &card) &&
            nk_ui_scroll_state(player->ui, FLOW_ID_CARD, &scroll) &&
            (player->open_page != reported_page || (int)scroll.offset != reported_offset)) {
            reported_page = player->open_page;
            reported_offset = (int)scroll.offset;
            printf("[PLAYER_UI_TEST] next_ui_card_scroll page=%u offset=%d max=%d\n",
                   reported_page, reported_offset, (int)scroll.max_offset);
        }
    }
    player_ui_report_enhanced_panel(player, draw_list);
    if (getenv("NK_UI_TEST_GAME_EVENTS") && route == PLAYER_UI_ROUTE_TITLE) {
        printf("[PLAYER_UI_TEST] title_draw running=%d ", app->is_game_running);
        for (uint32_t j = 0; j < draw_list->ncmd; ++j) {
            const NkUiDrawCmd *cmd = &draw_list->cmd[j];
            if (cmd->kind != NK_UI_DRAW_TEXT || cmd->clip[3] <= cmd->clip[1]) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            if (run && run->text) printf("%.*s ", (int)run->length, run->text);
        }
        printf("\n");
    }
    /* The page's drawn text, in one line however it wraps. */
    if (getenv("NK_UI_TEST_PAGE_TEXT") != NULL) {
        printf("[PLAYER_UI_TEST] page_text ");
        for (uint32_t j = 0; j < draw_list->ncmd; ++j) {
            const NkUiDrawCmd *cmd = &draw_list->cmd[j];
            if (cmd->kind != NK_UI_DRAW_TEXT) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            if (run && run->text) printf("%.*s ", (int)run->length, run->text);
        }
        /* The key caps or buttons its prompts show, as an NkUiPromptStyle. */
        printf("\n[PLAYER_UI_TEST] page_prompts %d\n", (int)nk_ui_input_prompt_style(&player->input.input));
    }
    /* The Saves page's problem, in one line however it wraps. */
    if (route == PLAYER_UI_ROUTE_SAVES && player->saves_units_problem[0] != '\0') {
        printf("[PLAYER_UI_TEST] saves_problem text=");
        for (uint32_t j = 0; j < draw_list->ncmd; ++j) {
            const NkUiDrawCmd *cmd = &draw_list->cmd[j];
            if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != FLOW_ID_DETAILS + 2u) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            printf("%.*s ", (int)run->length, run->text);
        }
        printf("\n");
    }
    /* Report only the visible lines of the warning, including any wrapping. */
    if (app->close_confirmation_pending) {
        for (uint32_t j = 0; j < draw_list->ncmd; ++j) {
            const NkUiDrawCmd *cmd = &draw_list->cmd[j];
            if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != PLAYER_UI_ID_QUIT_TEXT ||
                memcmp(cmd->clip, cmd->bounds, sizeof(cmd->bounds)) != 0) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            printf("[PLAYER_UI_TEST] quit_notice text=%.*s\n", (int)run->length, run->text);
        }
    }
    /* Only fully visible message runs from Verify and Game found. Both
       screens use eight ids per check, with the sentence at offset three. */
    if (getenv("NK_UI_TEST_CHECK_ROWS") != NULL &&
        (app->active_view == VIEW_SETUP_WIZARD || app->active_view == VIEW_SUPPORTED_TITLE ||
         app->active_view == VIEW_EXPERIMENTAL_TITLE)) {
        bool wizard = app->active_view == VIEW_SETUP_WIZARD;
        NkUiId first = wizard ? NK_UI_ID(NK_UI_ID_SCREEN_WIZARD, 0x200u)
                              : NK_UI_ID(NK_UI_ID_SCREEN_DISC, 0x100u);
        size_t count = wizard ? PLAYER_UI_WIZARD_CHECKS : PLAYER_UI_DISC_CHECKS;
        for (uint32_t j = 0u; j < draw_list->ncmd; ++j) {
            const NkUiDrawCmd *cmd = &draw_list->cmd[j];
            if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id < first ||
                cmd->element_id >= first + count * 8u || (cmd->element_id - first) % 8u != 3u ||
                memcmp(cmd->clip, cmd->bounds, sizeof(cmd->bounds)) != 0) continue;
            const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
            printf("[PLAYER_UI_TEST] next_ui_check_text %s %.*s\n", wizard ? "verify" : "disc",
                   (int)run->length, run->text);
        }
    }
    /* The showcase cards draw their own status line (child 5). Observe its
       actual text and the package check behind it, including on --screenshot. */
    if (route == PLAYER_UI_ROUTE_LIBRARY) {
        for (int i = 0; i < app->game_count; ++i) {
            const GameRecord *game = &app->games[i];
            if (!game->is_showcase_package) continue;
            NkUiId status = nk_ui_child_id(PLAYER_UI_ID_LIBRARY_ITEM(i), 5u);
            for (uint32_t j = 0; j < draw_list->ncmd; ++j) {
                const NkUiDrawCmd *cmd = &draw_list->cmd[j];
                if (cmd->kind != NK_UI_DRAW_TEXT || cmd->element_id != status) continue;
                const NkUiTextRun *run = (const NkUiTextRun *)cmd->custom;
                if (run && run->text) {
                    printf("[PLAYER_UI_TEST] demo_status disc=%s pending=%d text=%.*s\n",
                           game->disc_id, player_app_runtime_package_check_pending(app, game),
                           (int)run->length, run->text);
                }
            }
        }
    }
#endif
    {
        NkUiId focus_now = nk_ui_focused(player->ui);
#if !defined(NDEBUG) || defined(NK_PLAYER_UI_REGRESSION_TEST)
        /* Android sees one SDL surface. A debug build there tells the picker test which button
           would take Enter (#4972). */
        if (focus_now != player->sound_focus && player_ui_host() == NK_HOST_ANDROID)
            printf("[PLAYER] ANDROID_FOCUS %x\n", (unsigned)focus_now);
#endif
        if (player->pending_sound < 0 && player->sound_focus != 0u && focus_now != 0u &&
            focus_now != player->sound_focus) {
            player->pending_sound = PLAYER_UI_SOUND_MOVE;
        }
        player->sound_focus = focus_now;
        if (player->pending_sound >= 0) {
            player_ui_sounds_play(player->sounds, (PlayerUiSound)player->pending_sound);
            player->pending_sound = -1;
        }
    }
    /* The window's ground is the theme's page colour (N1: #0B0F14). */
    uint32_t page = nk_ui_theme(player->ui)->surface;
    /* Draw on change (#4027): a frame that shows what the window already shows is laid
       out (its actions, focus and sounds above are taken) but not drawn or presented. */
    uint64_t frame_key = player_ui_frame_key(nk_ui_draw_list_digest(draw_list), pixel_w,
                                             pixel_h, safe_px, page);
    uint64_t now_ms = SDL_GetTicks();
    bool active = repeat_count || nk_ui_pointer_held(player->ui) ||
                  nk_ui_in_motion(player->ui) || player->secret_animating;
    uint64_t *waves_ns = player_host_launcher_frame(window, active);
    if (!player_launcher_present_due(&player->shown, player->present_requested, frame_key,
                                     now_ms)) {
        /* The window already shows this very frame. */
        player->drawn_page = page_key;
        player->drawn_ns = SDL_GetTicksNS();
        player_ui_nk_note_offer_seen(player, app);
        return true;
    }
    (void)SDL_SetRenderDrawColor(renderer, (Uint8)(page >> 24), (Uint8)(page >> 16),
                                 (Uint8)(page >> 8), 255u);
    (void)SDL_RenderClear(renderer);   /* the whole window, the viewport aside */
    {
        SDL_Rect ui_rect = { safe_px.x0, safe_px.y0, safe_px.x1 - safe_px.x0,
                             safe_px.y1 - safe_px.y0 };
        bool inset = ui_rect.x != 0 || ui_rect.y != 0 || ui_rect.w != pixel_w ||
                     ui_rect.h != pixel_h;
        bool drawn;
        if (inset) (void)SDL_SetRenderViewport(renderer, &ui_rect);
        drawn = nk_ui_sdlr_launcher(player->backend, draw_list,
                                    nk_ui_bar_status(player->ui)->dialog, waves_ns);
        if (inset) (void)SDL_SetRenderViewport(renderer, NULL);
        if (!drawn) return false;
    }
    if (!player_ui_nk_present(renderer)) {
        /* The window does not show this frame: nothing it drew counts as shown (the Ace
           offer stays pending), and the next pass presents again whatever it shows. Said
           once for each run of refusals. */
        if (player->present_failures++ == 0u) {
            fprintf(stderr, "[PLAYER] The launcher's frame could not be shown: %s\n",
                    SDL_GetError());
        }
        player->present_requested = true;
        return false;
    }
    player->drawn_page = page_key;
    player->drawn_ns = SDL_GetTicksNS();
    if (player->present_failures != 0u) {
        fprintf(stderr, "[PLAYER] The launcher's frames are shown again, after %u refused\n",
                (unsigned)player->present_failures);
        player->present_failures = 0u;
    }
    player_launcher_note_presented(&player->shown, frame_key, now_ms);
    player->present_requested = false;
    player->last_presented = true;
    player->presented_count++;
    player_ui_nk_note_offer_seen(player, app);
    return true;
}

void player_ui_nk_removal_ended(PlayerUiNk *player) {
    if (player == NULL) return;
    while (nk_ui_router_depth(player->router) > 1u) (void)nk_ui_router_pop(player->router);
    player->library_focus_pending = true;
}

void player_ui_nk_set_window_seen(PlayerUiNk *player, bool seen) {
    if (player != NULL) player->window_seen = seen;
}

void player_ui_nk_request_present(PlayerUiNk *player) {
    if (player != NULL) player->present_requested = true;
}

bool player_ui_nk_last_presented(const PlayerUiNk *player) {
    return player != NULL && player->last_presented;
}

uint32_t player_ui_nk_presented_count(const PlayerUiNk *player) {
    return player != NULL ? player->presented_count : 0u;
}
