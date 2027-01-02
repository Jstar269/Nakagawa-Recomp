/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef PLAYER_UI_NK_H
#define PLAYER_UI_NK_H

#include "../../ui/nk_ui.h"
#include "../../core/nk_input_profile.h"
#include "../../core/nk_title_manifest.h" /* NkRuntimePackageStatus, NkInboxCopy */
#include "../../ui/nk_ui_input.h"  /* NkUiPromptAction: the Controls page's binding glyphs */
#include "../../core/nk_nickname.h" /* the nickname editor's default and cap (#2197) */
#include "../../core/nk_platform.h" /* NkHostKind: the words a screen uses for the host */
#include "../package_builder.h"
#include "../news.h"
#include "../steam_art.h"            /* the Find artwork page's stages and lists */
#include "ui_keyboard.h"             /* its on-screen keyboard */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef NK_PLAYER_APP_TYPEDEF   /* also defined by player_state.h */
#define NK_PLAYER_APP_TYPEDEF
typedef struct PlayerApp PlayerApp;
#endif
typedef struct PlayerUiNk PlayerUiNk;
typedef struct NkUiRouter NkUiRouter;
struct NkUiImage;
struct SDL_Renderer;
struct SDL_Window;
union SDL_Event;

typedef enum {
    PLAYER_UI_ROUTE_LIBRARY = 1,
    PLAYER_UI_ROUTE_TITLE = 2,
    PLAYER_UI_ROUTE_ABOUT = 3,
    PLAYER_UI_ROUTE_REMOVE = 4,    /* confirm Remove from library (#1304) */
    /* Settings is a view over the routes, never pushed; the top bar takes it to
       show the SETTINGS tab as the active one. */
    PLAYER_UI_ROUTE_SETTINGS = 5,
    PLAYER_UI_ROUTE_STOP = 6,      /* confirm STOP GAME */
    /* An older Nakagawa built some games: the once-per-update prompt, or the
       reminder a launch of one shows. Pushed while player_state says so. */
    PLAYER_UI_ROUTE_REBUILD = 7,
    PLAYER_UI_ROUTE_SAVES = 8,     /* a title's saves: back up, restore, add (#1883) */
    PLAYER_UI_ROUTE_STEAM = 9,     /* a title's Add to Steam (#2152) */
    PLAYER_UI_ROUTE_QUEUE = 10,    /* the build queue: its order, Remove, Resume */
    PLAYER_UI_ROUTE_LOVE_ALL = 11, /* the hidden credits (launcher_secret.h) */
    PLAYER_UI_ROUTE_CHEATS = 12,   /* a title's cheats: each one on or off (#2639) */
    PLAYER_UI_ROUTE_ANDROID = 13,  /* a title's Build for Android (#3956, Experimental) */
    PLAYER_UI_ROUTE_LEAVE = 14,    /* Back at the library: leave full screen or quit (#5343) */
    PLAYER_UI_ROUTE_ADD_BUILD = 15, /* "Add this game build?" before a build from the inbox */
    PLAYER_UI_ROUTE_UPDATE_QUESTION = 16, /* "Tell me when a newer version is out?" (#5840) */
    PLAYER_UI_ROUTE_STEAM_ART = 17, /* Add to Steam's Find artwork (#2810) */
    PLAYER_UI_ROUTE_ONLINE_UPDATE = 18 /* "Nakagawa 0.1.2 is out" before an online game (#5839) */
} PlayerUiRoute;

/* The player's version: the one place it is written. The About page shows
   "v" NK_PLAYER_VERSION " (MM-DD-YYYY)". tools/make_app_icon.py reads it for
   the Windows executables, and android/app/build.gradle.kts for the APK's
   versionName and versionCode: keep it one string literal on this line, of
   the form X.Y.Z, X.Y.Z-dev or X.Y.Z-rc.N, or both refuse it. Tags, releases
   and the tools' package version do not read it. */
#define NK_PLAYER_VERSION "0.1.1-dev"

typedef enum {
    PLAYER_UI_PRIMARY_NONE = 0,
    PLAYER_UI_PRIMARY_PLAY,
    PLAYER_UI_PRIMARY_BUILD,
    PLAYER_UI_PRIMARY_RETRY_PACKAGE_CHECK,
    PLAYER_UI_PRIMARY_STOP_GAME,
    PLAYER_UI_PRIMARY_REBUILD   /* an INCOMPATIBLE package: check, then build again */
} PlayerUiPrimaryAction;

/* Where this title's package stands, which picks the package card's text
   (#1297). The primary action does not: while a game runs, it is STOP GAME
   whatever the package is. */
typedef enum {
    PLAYER_UI_PACKAGE_MISSING = 0, /* not built, stale or incompatible */
    PLAYER_UI_PACKAGE_READY,
    PLAYER_UI_PACKAGE_CHECKING,
    PLAYER_UI_PACKAGE_BUILDING,
    PLAYER_UI_PACKAGE_CHECK_FAILED,
    PLAYER_UI_PACKAGE_STARTING,    /* PLAY was pressed; the game window is not up yet */
    PLAYER_UI_PACKAGE_RUNNING,     /* this title is the game that runs now */
    PLAYER_UI_PACKAGE_STOPPING     /* it was stopped, and its program has not ended yet */
} PlayerUiPackageState;

/* The player tier on the title page's compatibility chip (#1297): the words
   players know from other compatibility lists. NONE draws no chip, for a
   result without a tier. */
typedef enum {
    PLAYER_UI_TIER_NONE = 0,
    PLAYER_UI_TIER_WONT_BOOT,
    PLAYER_UI_TIER_TITLE_SCREEN,
    PLAYER_UI_TIER_MENU,
    PLAYER_UI_TIER_IN_GAME,
    PLAYER_UI_TIER_PLAYABLE,
    PLAYER_UI_TIER_PERFECT
} PlayerUiTier;

/* The chip word for a tier ("Perfect" ... "Won't boot"); NULL for NONE. */
const char *player_ui_tier_word(PlayerUiTier tier);
/* The tier a docs/COMPATIBILITY.md category gives a title that has no
   player record of its own; NONE for Experimental, Untested and an unknown
   word. This is the one mapping table (scr_title.c). */
PlayerUiTier player_ui_tier_for_category(const char *category);

typedef enum {
    PLAYER_UI_ACTION_NONE = 0,
    PLAYER_UI_ACTION_OPEN_TITLE,
    PLAYER_UI_ACTION_ADD_DISC,
    PLAYER_UI_ACTION_COLLECTION,
    PLAYER_UI_ACTION_PAGE_PREVIOUS,
    PLAYER_UI_ACTION_PAGE_NEXT,
    PLAYER_UI_ACTION_BACK,
    PLAYER_UI_ACTION_PRIMARY,
    PLAYER_UI_ACTION_OPEN_SAVE_FOLDER,
    PLAYER_UI_ACTION_START_WIZARD,
    PLAYER_UI_ACTION_WELCOME,
    PLAYER_UI_ACTION_OPEN_SETTINGS,
    PLAYER_UI_ACTION_CANCEL_BUILD,     /* ask before stopping a running build */
    PLAYER_UI_ACTION_KEEP_JOB,
    PLAYER_UI_ACTION_CONFIRM_CANCEL_JOB,
    PLAYER_UI_ACTION_LEAVE_BUILD,      /* the package is written: back to the library */
    PLAYER_UI_ACTION_BUILD_DETAILS,    /* a written build's output lines: show or hide them */
    PLAYER_UI_ACTION_PREREQ_ACCEPT,    /* download the listed build tools */
    PLAYER_UI_ACTION_PREREQ_CANCEL,
    PLAYER_UI_ACTION_ERROR_RECOVER,    /* the error card's recovery action */
    PLAYER_UI_ACTION_ERROR_RETRY,      /* Restart game / Try again (ErrorState.retry) */
    PLAYER_UI_ACTION_ERROR_COPY,       /* put the problem report on the clipboard */
    PLAYER_UI_ACTION_WIZARD,           /* a setup wizard control; .primary carries the op */
    PLAYER_UI_ACTION_OPEN_LIBRARY,
    PLAYER_UI_ACTION_OPEN_ABOUT,
    PLAYER_UI_ACTION_OPEN_NOTICES,
    PLAYER_UI_ACTION_REMOVE_TITLE,         /* the title page asks to remove it (#1304) */
    PLAYER_UI_ACTION_REMOVE_TOGGLE_SAVES,  /* the confirm screen's saves box */
    PLAYER_UI_ACTION_REMOVE_TOGGLE_DISC_COPY, /* its decrypted files and disc copy box */
    /* remove it; .primary holds PLAYER_UI_REMOVE_ALSO_* for what goes with it */
    PLAYER_UI_ACTION_REMOVE_CONFIRM,
    PLAYER_UI_ACTION_REMOVE_NO_BACKUP_BACK,   /* back to the dialog: nothing is removed (#5807) */
    PLAYER_UI_ACTION_STALL_KEEP_WAITING,
    PLAYER_UI_ACTION_STALL_STOP_GAME,
    PLAYER_UI_ACTION_OPEN_BUILD_INPUT_FOLDER, /* fix a package-build preflight blocker */
    PLAYER_UI_ACTION_DISC,             /* a game-found card control; .primary carries the op */
    PLAYER_UI_ACTION_SETTINGS_SECTION, /* .choice_index names the section, .title_index a search hit to focus */
    PLAYER_UI_ACTION_SETTINGS,         /* a Settings control; .primary carries the op */
    PLAYER_UI_ACTION_CONTROLLER,       /* a controller settings control; .primary carries the
                                          op, .title_index the PSP control it rebinds */
    PLAYER_UI_ACTION_DEVELOPER_LOG,    /* a developer log control; .primary carries the op */
    PLAYER_UI_ACTION_REBUILD,          /* an older-build prompt, banner or reminder control;
                                          .primary carries the PlayerUiRebuildOp */
    PLAYER_UI_ACTION_ERROR_REPORT,     /* Report this game: the report link in the browser */
    PLAYER_UI_ACTION_ERROR_SEE_REPORTS, /* the reports already filed for this disc */
    PLAYER_UI_ACTION_ERROR_KNOWN_ISSUE, /* the issue that tracks a known cause */
    PLAYER_UI_ACTION_REPORT_PROBLEM,   /* the title page's Report a problem */
    PLAYER_UI_ACTION_CHECK_INPUT_AGAIN, /* the title page checks its files again (#308) */
    PLAYER_UI_ACTION_TOGGLE_60FPS,     /* the title page's 60 FPS game logic switch */
    PLAYER_UI_ACTION_TOGGLE_LEARN,
    PLAYER_UI_ACTION_TOGGLE_RECORD_NEXT, /* the title page's Record the next session (#4969) */
    PLAYER_UI_ACTION_CYCLE_PLAY_MODE,  /* the title page's play mode: library default,
                                          Authentic, Enhanced, Ace (#2055) */
    PLAYER_UI_ACTION_OPEN_PLAY_OPTIONS, /* the title page's Enhanced options: Settings >
                                           Enhanced for that game */
    PLAYER_UI_ACTION_GAME_PAGE,
    PLAYER_UI_ACTION_GAME_PICTURE,
    PLAYER_UI_ACTION_GAME_HASH,
    PLAYER_UI_ACTION_GAME_CANCEL_HASH,
    PLAYER_UI_ACTION_GAME_COPY_HASH,
    PLAYER_UI_ACTION_GAME_RESET_TIME,
    PLAYER_UI_ACTION_ANDROID_NOTE_TOGGLE,
    PLAYER_UI_ACTION_LIBRARY_NOTICE,
    PLAYER_UI_ACTION_LIBRARY_VIEW,
    PLAYER_UI_ACTION_LIBRARY_MENU,
    PLAYER_UI_ACTION_LIBRARY_FILTER,
    PLAYER_UI_ACTION_LIBRARY_SHOW,
    PLAYER_UI_ACTION_CYCLE_SORT,        /* the library's next sort */
    PLAYER_UI_ACTION_FIND_OPEN,         /* open the library's find box */
    PLAYER_UI_ACTION_FIND_KEY,          /* the find box's keyboard: title_index is
                                           PLAYER_UI_FIND_EDITED, _DONE or _CANCEL */
    PLAYER_UI_ACTION_DISC_VERIFY,       /* the library's disc check line; .primary carries
                                           the op (PlayerUiDiscVerifyOp) */
    PLAYER_UI_ACTION_CHOOSE_ANDROID_FILE, /* an Android game's page: Choose exported file (#4212);
                                             .title_index is the game */
    PLAYER_UI_ACTION_PLAY_ONLINE,       /* the title page's Play online (#5842);
                                           .title_index is the game */
    PLAYER_UI_ACTION_REPLACE_ANDROID_PACKAGE, /* an Android game's page: Replace and play
                                                 (#4498); .title_index is the game */
    PLAYER_UI_ACTION_OPEN_SAVES,        /* the title page's Saves (#1883) */
    PLAYER_UI_ACTION_SAVES,             /* a Saves dialog control; .primary carries the
                                           op (PlayerUiSavesOp) */
    PLAYER_UI_ACTION_OPEN_CHEATS,       /* the title page's Cheats (#2639) */
    PLAYER_UI_ACTION_CHEATS,            /* a Cheats panel control; .primary carries the op
                                           (PlayerUiCheatsOp) */
    PLAYER_UI_ACTION_ADD_TO_STEAM,      /* the title page's Add to Steam (#2152) */
    PLAYER_UI_ACTION_STEAM,             /* an Add to Steam dialog control; .primary carries
                                           the op (PlayerUiSteamOp) */
    PLAYER_UI_ACTION_STEAM_ART,         /* a Find artwork control; .primary carries the op
                                           (PlayerUiSteamArtOp) */
    PLAYER_UI_ACTION_NICKNAME,          /* a nickname editor control; .primary carries the
                                           op (PlayerUiNicknameOp) */
    PLAYER_UI_ACTION_HIDE_RENDER_NOTICE, /* the title page's render notice: Hide (#2151) */
    PLAYER_UI_ACTION_QUEUE,             /* a build queue control; .primary carries the op
                                           (PlayerUiQueueOp), .title_index its game */
    PLAYER_UI_ACTION_FONT_NOTE_GET_FONTS, /* the title page's font note: Get fonts from my PSP,
                                             which opens Settings > PSP fonts and looks for a PSP */
    PLAYER_UI_ACTION_TURN_ON_ACE,
    PLAYER_UI_ACTION_ACE_NOT_NOW,
    PLAYER_UI_ACTION_HIDE_FONT_NOTE,    /* the title page's font note: Hide, for .title_index's game */
    PLAYER_UI_ACTION_OPEN_LOVE_ALL,     /* About's Love All: the hidden credits */
    PLAYER_UI_ACTION_LEAVE_FULL_SCREEN, /* the library's Back question (#5343): */
    PLAYER_UI_ACTION_QUIT,              /* the launcher to a window, or closed */
    PLAYER_UI_ACTION_ADD_BUILD,         /* the answer to "Add this game build?": .choice_index is
                                           1 for Add, 0 for Cancel */
    PLAYER_UI_ACTION_UPDATE_QUESTION,   /* the answer to "Tell me when a newer version is out?":
                                           .choice_index is 1 for Yes, 0 for No */
    PLAYER_UI_ACTION_ONLINE_UPDATE,     /* the answer to "Nakagawa 0.1.2 is out": .choice_index
                                           is 1 for Update, 2 for Play anyway, 0 for Cancel
                                           (PlayerOnlineUpdateAnswer) */
    PLAYER_UI_ACTION_CANCEL_SAVES_MOVE, /* the start card's Cancel while the saves move (#2744) */
    PLAYER_UI_ACTION_BUILD_FOR_ANDROID, /* the title page's Build for Android (#3956) */
    PLAYER_UI_ACTION_ANDROID,           /* a Build for Android dialog control; .primary carries
                                           the op (PlayerUiAndroidOp) */
    PLAYER_UI_ACTION_CHOOSE_INPUT_FILES, /* the title page's Choose files, for the decrypted files
                                            .title_index's build waits for (#4871) */
    PLAYER_UI_ACTION_CANCEL_IMPORT,     /* the copied file's line: Cancel copying (#4917) */
    PLAYER_UI_ACTION_FONT_NOTE_CHOOSE_FONTS /* the title page's font note on a device that is
                                               not a PC: Choose font files, which opens
                                               Settings > PSP fonts and its font picker (#4034) */
} PlayerUiActionKind;

/* What a Cheats panel control asks for (PLAYER_UI_ACTION_CHEATS, #2639). Back is
   PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_CHEATS_NONE = 0,
    PLAYER_UI_CHEATS_SWITCH,         /* the Cheats setting, on or off */
    PLAYER_UI_CHEATS_SEARCH,
    PLAYER_UI_CHEATS_ALL_OFF,
    PLAYER_UI_CHEATS_CLEAR,
    PLAYER_UI_CHEATS_ROW_BASE = 0x100,  /* + file index */
    PLAYER_UI_CHEATS_INFO_BASE = 0x1100 /* + position in the filtered list */
} PlayerUiCheatsOp;

/* What a build queue control asks for (PLAYER_UI_ACTION_QUEUE). main.c runs
   the player_state handlers; the player UI opens the queue and turns its pages.
   Back is PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_QUEUE_NONE = 0,
    PLAYER_UI_QUEUE_OPEN,       /* the library's Queue: the build queue screen */
    PLAYER_UI_QUEUE_ADD,        /* the title page's Add to queue */
    PLAYER_UI_QUEUE_REMOVE,     /* Remove from queue (title page) or Remove (a queue row) */
    PLAYER_UI_QUEUE_EARLIER,    /* a queue row's Up: one place earlier */
    PLAYER_UI_QUEUE_LATER,      /* a queue row's Down: one place later */
    PLAYER_UI_QUEUE_RESUME,     /* a paused queue goes on */
    PLAYER_UI_QUEUE_PAGE_BACK,  /* the queue's earlier page */
    PLAYER_UI_QUEUE_PAGE_NEXT,  /* the queue's next page */
    PLAYER_UI_QUEUE_PAUSE       /* Pause: the build that runs finishes, then the queue waits */
} PlayerUiQueueOp;

/* What an Add to Steam dialog control asks for (PLAYER_UI_ACTION_STEAM). Back is
   PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_STEAM_NONE = 0,
    PLAYER_UI_STEAM_ADD,                 /* Add to Steam: write the shortcut */
    PLAYER_UI_STEAM_FIND_ART,            /* Find artwork: open its page (#2810) */
    PLAYER_UI_STEAM_ACCOUNT_BASE = 0x100 /* + the account's row: choose that account */
} PlayerUiSteamOp;

/* What a Find artwork control asks for (PLAYER_UI_ACTION_STEAM_ART, #2810). Back and Cancel
   are PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_STEAM_ART_NONE = 0,
    PLAYER_UI_STEAM_ART_EDIT_TEXT,       /* the editor for the text Search sends */
    PLAYER_UI_STEAM_ART_USE_TITLE,
    PLAYER_UI_STEAM_ART_USE_DISC_ID,
    PLAYER_UI_STEAM_ART_SEARCH,
    PLAYER_UI_STEAM_ART_USE_PICTURE,     /* write it, unless a picture is there: then ask */
    PLAYER_UI_STEAM_ART_REPLACE,         /* the question's yes */
    PLAYER_UI_STEAM_ART_KEEP,            /* its no */
    PLAYER_UI_STEAM_ART_KIND_BASE = 0x100,    /* + the kind's place in the row */
    PLAYER_UI_STEAM_ART_GAME_BASE = 0x200,    /* + the game's row */
    PLAYER_UI_STEAM_ART_PICTURE_BASE = 0x300  /* + the picture's row */
} PlayerUiSteamArtOp;
#define PLAYER_UI_STEAM_ART_KINDS 5u
/* The kind at a place in the row: cover, wide cover, background, logo, icon. */
NkSteamGridSlot player_ui_steam_art_kind(size_t place);

/* What a Build for Android dialog control asks for (PLAYER_UI_ACTION_ANDROID, #3956). Back
   is PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_ANDROID_OP_NONE = 0,
    PLAYER_UI_ANDROID_OP_CHOOSE_APK,     /* the host's file picker for the Nakagawa APK */
    PLAYER_UI_ANDROID_OP_BUILD,          /* build for the APK chosen (also Build again) */
    PLAYER_UI_ANDROID_OP_STOP,           /* stop the build for Android */
    PLAYER_UI_ANDROID_OP_OPEN_FOLDER,    /* show the export's folder */
    PLAYER_UI_ANDROID_OP_CHECK_AGAIN,    /* the NDK screen: look for the NDK and build again */
    PLAYER_UI_ANDROID_OP_MORE            /* the result card: show or hide the export's folder */
} PlayerUiAndroidOp;

/* What a nickname editor control asks for (PLAYER_UI_ACTION_NICKNAME, #2197). */
typedef enum {
    PLAYER_UI_NICKNAME_NONE = 0,
    PLAYER_UI_NICKNAME_SAVE,        /* Done: save what is typed */
    PLAYER_UI_NICKNAME_SKIP,        /* the prompt's Skip, or Settings' Cancel; Back too */
    PLAYER_UI_NICKNAME_EDITED,      /* an on-screen key changed the text or its case */
    PLAYER_UI_NICKNAME_PASTE        /* PASTE: paste the clipboard's text (#4542) */
} PlayerUiNicknameOp;

/* The nickname editor (#2197): the first-launch prompt (Done, Skip) or Settings >
   Nickname (Done, Cancel). Its on-screen keyboard edits `keyboard` in place, and a
   physical keyboard types into the same text (player_ui_nk.c). */
typedef struct {
    bool first_launch;
    bool server_mode;       /* false: console nickname; true: custom ad hoc relay host[:port] */
    bool port_mode;         /* Online play's port offset (#1139): digits, 0 to 65535 */
    bool ra_username_mode;  /* RetroAchievements' sign-in form: the username (#1316) */
    bool ra_password_mode;  /* its password: shown as one '*' per character, no count */
    bool local_play_mode;   /* with server_mode: Local play's host address (#4085) */
    bool steam_key_mode;    /* the SteamGridDB API key (#2810): shown as stars, no count */
    bool cheat_search;
    bool steam_text_mode;   /* the text Find artwork searches for */
    UiKeyboard *keyboard;   /* what is typed, its cap and filter, and the letter case */
    const char *current;    /* the nickname or server in use, shown while nothing is typed */
    bool refused;           /* the last Done was refused */
    const char *refused_reason; /* server_mode: why, in words (nk_adhoc_relay_server_problem) */
    UiKeyboardPaste paste;  /* the last paste, until the next edit: PART and NOTHING are said */
    float logical_width;
    float logical_height;
} PlayerUiNicknameModel;

/* What a Saves dialog control asks for (PLAYER_UI_ACTION_SAVES). Back is
   PLAYER_UI_ACTION_BACK. */
typedef enum {
    PLAYER_UI_SAVES_NONE = 0,
    PLAYER_UI_SAVES_BACK_UP,         /* Back up saves */
    PLAYER_UI_SAVES_ADD,             /* Add a save: the host folder picker */
    PLAYER_UI_SAVES_OPEN_FOLDER,     /* Open save folder */
    PLAYER_UI_SAVES_CONFIRM,         /* the question's Restore or Replace */
    PLAYER_UI_SAVES_CANCEL,          /* the question's Cancel */
    PLAYER_UI_SAVES_OLDER,           /* the list's next, older backups */
    PLAYER_UI_SAVES_NEWER,           /* the list's newer backups */
    PLAYER_UI_SAVES_BRING_IN,        /* bring in the offered legacy save */
    PLAYER_UI_SAVES_COPY_OUT,        /* Copy to a folder (Android) */
    PLAYER_UI_SAVES_RESTORE_BASE = 0x100, /* + the backup's row: Restore asks first */
    PLAYER_UI_SAVES_ASIDE_BASE = 0x200    /* + the refused save's row: Set aside asks first */
} PlayerUiSavesOp;

/* What the library's disc check line asks for (PLAYER_UI_ACTION_DISC_VERIFY). */
typedef enum {
    PLAYER_UI_DISC_VERIFY_NONE = 0,
    PLAYER_UI_DISC_VERIFY_CANCEL,   /* stop the check and the ones waiting; the games stay */
    PLAYER_UI_DISC_VERIFY_HIDE      /* hide the line about a check that could not finish */
} PlayerUiDiscVerifyOp;

/* What the find box's keyboard did (PLAYER_UI_ACTION_FIND_KEY). The keys edit the
   model's find_keyboard in place. */
#define PLAYER_UI_FIND_EDITED 1u /* the text or the letter case changed */
#define PLAYER_UI_FIND_DONE 2u   /* Done, or the pad's Start: on to the matches */
#define PLAYER_UI_FIND_CANCEL 3u /* Cancel: clear and close the box */
#define PLAYER_UI_FIND_PASTE 4u  /* PASTE: paste the clipboard's text (#4542) */

/* What a control about games an older Nakagawa built asks for
   (PLAYER_UI_ACTION_REBUILD). main.c runs the player_state handlers. */
typedef enum {
    PLAYER_UI_REBUILD_NONE = 0,
    PLAYER_UI_REBUILD_ALL,           /* the prompt's or the banner's Rebuild all */
    PLAYER_UI_REBUILD_LATER,         /* the prompt's Later */
    PLAYER_UI_REBUILD_HIDE_BANNER,   /* the banner's Hide: for this session */
    PLAYER_UI_REBUILD_NOW,           /* the launch reminder's Rebuild now */
    PLAYER_UI_REBUILD_PLAY_ANYWAY,   /* the launch reminder's Play anyway */
    PLAYER_UI_REMOVE_PREVIOUS,
    PLAYER_UI_GO_BACK,
    PLAYER_UI_REBUILD_TITLE          /* the title page's Rebuild (.title_index) */
} PlayerUiRebuildOp;

/* The update, library, launch and game page confirmations: one
   sentence each, with the primary choice focused first. */
typedef struct {
    bool offer_others;
    PlayerUiRebuildOp origin;   /* ALL or TITLE for the extra confirmation from a page */
    const char *title;          /* the reminder: the game's name; NULL for the prompt */
    const char *text;
    float logical_width;
    float logical_height;
} PlayerUiRebuildModel;

typedef struct {
    PlayerUiActionKind kind;
    PlayerUiPrimaryAction primary;
    size_t title_index;
    int choice_index;       /* selected value for setting actions; -1 when not used */
} PlayerUiAction;

/* The files a disc still needs before Nakagawa can use it (#308): decrypted
   copies, made from the user's own disc, of the encrypted program files the
   built-in decryption (#295) could not decrypt, each named with the file on
   the disc it is a copy of, and the folder they go in. file_count 0 draws no
   guide. */
#define PLAYER_UI_INPUT_FILES 8u

typedef struct {
    const char *name;     /* the file to put in the folder: EBOOT.elf, lib00.prx */
    const char *source;   /* the encrypted file on the disc it is a copy of */
    bool replace;         /* a copy is there, but it is not a working program file */
} PlayerUiInputFile;

typedef struct {
    PlayerUiInputFile files[PLAYER_UI_INPUT_FILES];
    size_t file_count;
    const char *summary;  /* "1 of 3 files ready" and how many are not listed */
    const char *folder;   /* where the files go; NULL or empty hides Open folder */
    bool choose_files;    /* Android: Choose files instead of a folder to put them in (#4871) */
} PlayerUiInputGuide;

typedef struct {
    const char *title;
    const char *disc_id;
    const char *library_status;
    const char *library_status_detail;
    /* The record still distinguishes a known game from an untested one.
       Its hand-written report is not displayed. */
    const char *compatibility_expect;
    const char *compatibility_known_issues;
    /* The docs/COMPATIBILITY.md category, for the developer view only: NULL
       or empty hides it. */
    const char *compatibility_category;
    const char *input_note;
    const char *build_preflight_message;
    const char *build_preflight_folder;
    const char *primary_action_label;
    const char *status_marker;
    uint32_t status_rgba;
    PlayerUiPrimaryAction primary_action;
    bool primary_action_enabled;
    bool save_folder_enabled;
    /* Presentation only (zero is fine): the project-drawn picture for the
       project's own showcase demos (an NkUiArtKind), and the badge over the art
       (NULL: "Your disc"). */
    unsigned art_kind;
    const char *badge;
    /* The disc's own ICON0.PNG and PIC1.PNG, decoded at run time from the
       user's disc image (never stored); NULL until read or when absent. */
    const struct NkUiImage *icon;
    const struct NkUiImage *picture;
    PlayerUiPackageState package_state;
    PlayerUiTier compatibility_tier;
    /* REMOVE FROM LIBRARY is offered: not for a showcase demo, and not while a
       game starts or runs, a package builds or a disc is copied (#1304). */
    bool can_remove;
    /* A demo that comes with Nakagawa (a showcase package beside the player),
       not one of the user's games: the Library lists it under TEST THIS DEVICE,
       apart from the grid. */
    bool is_demo;
    /* An older Nakagawa built this package (it still plays): the title page
       offers Rebuild beside PLAY, and library_status_detail says why. */
    bool rebuild_offered;
    /* The ENHANCEMENTS card (docs/ENHANCEMENT_CONTRACT.md section 9): shown when
       the title has an enhancement package, or when 60 FPS game logic is saved
       on but the package is gone (enhancement_problem then says why). */
    bool enhancement_shown;
    bool enhancement_on;
    /* The switch can change it now: not while a game starts or runs or this
       title's package builds, and not while --experimental-60hz turns it on
       for the session. */
    bool enhancement_enabled;
    bool enhancement_session;   /* on for this session by --experimental-60hz */
    const char *enhancement_problem;
    /* The play mode (#2055; src/rt/ace.h) on the title page's ENHANCEMENTS card: the button's
       words ("Play mode: Enhanced (library default)"), whether Enhanced or Ace is in effect
       for the title, whether the button can change it now (as enhancement_enabled), what it
       turns on in words, and the last session's line from the runtime's report ("" for
       none). A demo has no card. The 60 FPS switch shows while Ace is in effect. */
    bool ace_shown;
    const char *ace_label;
    bool ace_in_effect;
    bool ace_enabled;
    const char *ace_line;
    const char *ace_last_session;
    const char *play_badge;     /* the library card's badge: "Ace", "Enhanced" or NULL */
    /* Enhanced options beside the play mode: Settings > Enhanced for this game, where each
       part follows the library or has the game's own value. */
    bool options_shown;
    bool options_enabled;
    /* Disc verification: one sentence about how the image compares with the
       user's disc list, under the title page's tags; NULL when not checked. The
       card's badge carries the short word. */
    const char *disc_check_note;
    /* ADD TO STEAM is offered (#2152): one of the user's own games, named by a disc
       ID a shortcut can carry. */
    bool can_add_to_steam;
    /* The build queue: Add to queue beside BUILD PACKAGE for a game with no
       package, or Remove from queue while it waits (library_status_detail
       gives its place). Last, so the fixtures' positional lists stay valid. */
    bool queue_add_offered;
    bool queue_remove_offered;
    /* The title's shipped package is released (player_app_title_60hz_released,
       docs/ENHANCEMENT_CONTRACT.md section 9.10): the ENHANCEMENTS card's tag reads
       OPTIONAL, else EXPERIMENTAL. Last, after the queue's fields, for the same reason. */
    bool enhancement_released;
    /* Opt-in Redump-matched box cover art decoded from the user cache; NULL when
       the setting is off, the disc is unmatched, or no box art is cached yet. Last,
       so positional fixture lists stay explicit without shifting fields. */
    const struct NkUiImage *cover;
    /* The latest launch's render facts, separate from package status; NULL when absent or
       hidden. The library card shows only a GRAPHICS NOTE indicator for it and keeps its
       size; the title page holds the full text. Last so positional fixtures retain their
       existing fields. */
    const char *render_notice;
    /* While this title's start moves the old save folders to the shared Memory Stick (#2744):
       the start card shows the saves copied of all and offers Cancel, which stops after the
       save being copied (saves_move_cancelling once asked). Last, so positional fixture lists
       stay valid. */
    bool saves_move_active;
    bool saves_move_cancelling;
    unsigned long saves_move_done;
    unsigned long saves_move_total;
    /* BUILD FOR ANDROID (EXPERIMENTAL) is offered (#3956): one of the user's own games, on
       a PC. Last, so positional fixture lists stay valid. */
    bool can_build_for_android;
    /* The ENHANCEMENTS card's line about package files for this game that are not used
       (player_app_title_package_notice); NULL or "" for none. After the fields before it, so
       positional fixture lists stay valid. */
    const char *package_notice;
    /* An older Nakagawa saved to the game's old folder after the move: when, and the way to
       bring the save in (#5919). NULL or empty for none. The library card then shows it as its
       status; the title's page shows it beside library_status, which stays the game's own.
       Last, as above. */
    const char *older_save_detail;
    /* Cheats, or mods, are on, so a start in Authentic is not called that (#6091): the Play mode
       button doesn't say it at any width. Last, as above. */
    bool with_cheats;
    bool with_mods;
    const struct NkUiImage *grey;
    const char *last_played;
    bool setting_up;
    int setup_percent;
    bool own_settings;
} PlayerUiTitle;

/* The adapter and state share this decision. When the on-device builder
   lands, use package_builder_build_available_here() for the actual device.
   A simulated Android host must not inherit the test PC's toolchain. */
static inline bool title_page_can_build_here(NkHostKind host) {
    return host != NK_HOST_ANDROID;
}

/* What the page says once a check has ended and Import and play is not offered: a build in the
   inbox is then behind an installed one with files missing, or cannot be imported at all. */
NkInboxCopy player_ui_inbox_answer(NkAndroidInboxComparison compared, NkInboxCopy copy);
void player_ui_title_inbox(PlayerUiTitle *title, NkInboxCopy copy);

/* A checked package that is missing, stale or incompatible. */
void player_ui_package_action(PlayerUiTitle *title, bool can_build, NkRuntimePackageStatus status,
                              bool import_ready, bool blocked);

typedef enum {
    PLAYER_UI_SHOW_ALL, PLAYER_UI_SHOW_READY, PLAYER_UI_SHOW_SETUP, PLAYER_UI_SHOW_ACE,
    PLAYER_UI_SHOW_COUNT
} PlayerUiFilter;

bool player_ui_library_matches(const PlayerUiTitle *game, PlayerUiFilter filter);

typedef struct {
    const PlayerUiTitle *titles;
    size_t title_count;
    size_t page_index;
    size_t page_size;
    size_t first_visible; /* first without the icon cache's extra rows */
    const struct NkUiImage *backdrop;
    bool backdrop_shown;
    const struct NkUiImage *moving_icon; /* selected_index only */
    size_t columns;
    float card_height; /* zero for the roomy grid */
    size_t selected_index;
    float logical_width;
    const char *page_label;
    float logical_height;   /* 0 selects 800 */
    /* "Version 0.1.1 is out" after the opt-in check at start, or NULL. Its button
       opens Settings > Updates (PLAYER_UI_ACTION_SETTINGS). */
    const char *update_notice;
    /* The grid of the user's games, in order: title indices, none a demo. NULL
       shows every title that is not a demo, in the order of `titles`. */
    const size_t *grid;
    size_t grid_count;
    /* The sort on the SORT button ("Recently played"), or NULL for no button. */
    const char *sort_label;
    /* The find box is open: the grid holds the games that match find_query (the
       host filters `grid`), demos are left out, and the
       box and its on-screen keyboard sit above the grid. game_total is the
       number of games, for "3 of 40 titles". The box's keys are the shared
       on-screen keyboard (#2206): it edits find_keyboard's text, which is
       find_query; with find_keyboard NULL the box shows the text alone. */
    bool find_open;
    const char *find_query;
    UiKeyboard *find_keyboard;
    UiKeyboardPaste find_paste; /* the last paste, until the next edit: PART and NOTHING
                                   are said under the box (#4542) */
    size_t game_total;
    /* Why no saved games are listed although a library file exists (a newer
       Nakagawa wrote it, and it is kept as it is), or NULL. */
    const char *library_notice;
    size_t notice_index, notice_count; /* one message at a time, Next cycles through them */
    /* A picked file being copied (#4917): its line, drawn with Cancel; NULL when none is. */
    const char *import_line;
    /* Games an older Nakagawa built: "3 games were built by an older
       Nakagawa." with Rebuild all and Hide, or "Rebuilding 2 of 5" while the
       queue runs (no Rebuild all). NULL draws nothing. */
    const char *rebuild_notice;
    bool rebuild_notice_offers_all;
    /* Games wait in the build queue: the line offers Queue, which opens it. */
    bool rebuild_notice_offers_queue;
    bool performance, list, menu, filters;
    int icon_size; /* 0 large, 1 medium, 2 small */
    PlayerUiFilter filter;
    size_t first, visible; /* bounded art and layout window, in grid order */
    /* Disc verification: "Checking disc image: 40%" with Cancel while an added
       image is hashed, or a check that could not finish with Hide. NULL draws
       nothing. */
    const char *verify_notice;
    bool verify_offers_cancel;
    /* The host (nk_platform_host_kind): whether a file can be dropped onto the window
       (player_ui_host_is_pc). */
    NkHostKind host;
    bool build_unavailable;     /* no games are built here (title_page_can_build_here) */
    /* For each title index, when another card has its disc ID (#4415): the end of its
       image's path that tells the two apart (player_app_image_labels), which its card shows
       in place of the disc ID; else NULL. A NULL array shows every disc ID. */
    const char *const *image_labels;
    /* How many people play on the selected server (#5842); 0 shows no line. And how many of them
       play on Nakagawa, shown from PLAYER_UI_NAKAGAWA_PLAYERS_MIN on, so that nobody thinks that
       they are alone. */
    unsigned online_players;
    unsigned online_nakagawa;
} PlayerUiLibraryModel;

/* What a setup wizard control asks for (PLAYER_UI_ACTION_WIZARD; the op rides
   in PlayerUiAction.primary). main.c runs the same handlers the existing
   renderer's wizard buttons call. */
typedef enum {
    PLAYER_UI_WIZARD_NONE = 0,
    PLAYER_UI_WIZARD_NEXT,
    PLAYER_UI_WIZARD_SKIP_BUILD, PLAYER_UI_WIZARD_AUTHENTIC, PLAYER_UI_WIZARD_ENHANCED,
    PLAYER_UI_WIZARD_ACE, PLAYER_UI_WIZARD_TEXT, PLAYER_UI_WIZARD_MAP,
    PLAYER_UI_WIZARD_SOUTH, PLAYER_UI_WIZARD_EAST, PLAYER_UI_WIZARD_YES, PLAYER_UI_WIZARD_NO,
    PLAYER_UI_WIZARD_BACK,
    PLAYER_UI_WIZARD_CANCEL,             /* leave the wizard (skip to library, cancel) */
    PLAYER_UI_WIZARD_CHOOSE_ISO,         /* open the file picker */
    PLAYER_UI_WIZARD_CHOOSE_DIFFERENT,   /* back to Select Game and open the picker */
    PLAYER_UI_WIZARD_ADD_EXPERIMENTAL,   /* add the inspected experimental title */
    PLAYER_UI_WIZARD_FINISH,             /* launch the saved game */
    PLAYER_UI_WIZARD_GO_TO_LIBRARY,
    PLAYER_UI_WIZARD_CHECK_AGAIN,        /* check the same disc again, with no new import */
    PLAYER_UI_WIZARD_OPEN_INPUT_FOLDER,  /* open the folder the disc's files go in */
    PLAYER_UI_WIZARD_CHOOSE_FILES        /* Android: choose those files instead (#4871) */
} PlayerUiWizardOp;

/* One row of a disc's checks, in plain words (player_preflight_label and
   friends); the check's code stays in the developer log. */
typedef struct {
    const char *status;   /* "Ready", "Not built yet", "Can't use", ... */
    const char *name;     /* "Game program", "Game build", ... */
    const char *message;
    uint32_t rgba;        /* the status word's colour */
} PlayerUiCheckRow;

#define PLAYER_UI_WIZARD_CHECKS 10u

/* What a one-line outcome says, which picks its colour: muted, ready,
   warning or error (PlayerNoteKind in player_state.h, in the same order). */
typedef enum {
    PLAYER_UI_NOTE_NEUTRAL = 0,
    PLAYER_UI_NOTE_DONE,
    PLAYER_UI_NOTE_WARNING,
    PLAYER_UI_NOTE_ERROR
} PlayerUiNoteKind;

#define PLAYER_UI_WIZARD_ROUTE_STEPS 6

typedef struct {
    int step;
    unsigned omitted;
    bool enhanced, ace_available, ace, confirm_east, unknown_pad, building;
    const char *text_size;
    const char *nickname, *language;
    const char *south_name, *east_name;     /* what the pad prints on the two buttons */
    int percent;
    /* Select game */
    bool has_iso;
    bool iso_selected;
    const char *iso_path;
    const char *iso_detail;         /* "Size: ... · Disc ID: ..." */
    const char *status_message;
    /* A picked file being copied (#4917): its line, drawn with Cancel; NULL when none is. */
    const char *import_line;
    /* Verify */
    bool extracting;
    /* The progress is a PSN package turning back into its disc image (#295). */
    bool converting_package;
    bool extraction_complete;
    bool files_copied;
    bool extraction_failed;
    bool experimental;
    bool recorded;   /* experimental, but on the compatibility list (Hot Shots Tennis) */
    bool supported;
    /* Experimental, but this version cannot use the disc (#1280): the reason
       and its next step, and no Add to library. NULL when it can be added. */
    const char *blocked_reason;
    /* Why the copy failed, without its code (#1278). */
    const char *extraction_error;
    const char *disc_id;
    const char *title_name;
    PlayerUiCheckRow checks[PLAYER_UI_WIZARD_CHECKS];
    size_t check_count;
    int files_extracted;
    int total_files;
    int extraction_percent;
    const char *current_file;
    /* Play */
    bool runtime_ready;
    float logical_width;
    float logical_height;
    /* Verify, blocked: the files the disc needs (#308). With files, the step
       offers Check again and Open folder instead of only choosing another disc. */
    PlayerUiInputGuide input_guide;
    /* What the last pick of the game's own files left out (#4871), or NULL. */
    const char *input_note;
    NkHostKind host;                /* as PlayerUiLibraryModel.host */
    bool build_unavailable;         /* independent of the device wording */
} PlayerUiWizardModel;

/* The card a disc gets when it is added from the library: checking it
   (VIEW_INSPECTING), then found (VIEW_SUPPORTED_TITLE), found but not tested
   (VIEW_EXPERIMENTAL_TITLE, blocked when this version cannot use it), or not
   on the list (VIEW_UNSUPPORTED_TITLE). */
typedef enum {
    PLAYER_UI_DISC_CHECKING = 0,
    PLAYER_UI_DISC_SUPPORTED,
    PLAYER_UI_DISC_UNTESTED,
    PLAYER_UI_DISC_BLOCKED,
    PLAYER_UI_DISC_UNSUPPORTED
} PlayerUiDiscKind;

/* What a game-found card control asks for (PLAYER_UI_ACTION_DISC). */
typedef enum {
    PLAYER_UI_DISC_NONE = 0,
    PLAYER_UI_DISC_ADD,             /* add the disc to the library */
    PLAYER_UI_DISC_BACK,            /* back to the library, nothing added */
    PLAYER_UI_DISC_CHOOSE_ANOTHER,  /* open the file picker */
    PLAYER_UI_DISC_CHECK_AGAIN,     /* check the same disc again, with no new import */
    PLAYER_UI_DISC_OPEN_FOLDER,     /* open the folder the disc's files go in */
    PLAYER_UI_DISC_CHOOSE_FILES     /* Android: choose those files instead (#4871) */
} PlayerUiDiscOp;

#define PLAYER_UI_DISC_CHECKS 10u

typedef enum {
    PLAYER_UI_COLLECTION_CLOSE, PLAYER_UI_COLLECTION_FOLDER, PLAYER_UI_COLLECTION_FILES,
    PLAYER_UI_COLLECTION_AGAIN, PLAYER_UI_COLLECTION_TICK, PLAYER_UI_COLLECTION_ADD,
    PLAYER_UI_COLLECTION_SETUP, PLAYER_UI_COLLECTION_DETAILS, PLAYER_UI_COLLECTION_PENDING,
    PLAYER_UI_COLLECTION_PICK_SETUP
} PlayerUiCollectionOp;

typedef struct {
    const char *title, *file, *reason;
    const struct NkUiImage *icon;
    bool ticked;
    size_t index;
} PlayerUiCollectionRow;

typedef struct {
    const char *line, *button;
    bool choose, again, pending, looking, saving, result, can_setup, selected;
    bool details, has_details;
    bool performance, drop_hint, summary;
    size_t count;
    const PlayerUiCollectionRow *rows;   /* every one: the list scrolls */
    /* From player_ui_collection_window: the rows on the screen and those just outside it. Only
       these are drawn, and only these need an icon. */
    size_t first, visible;
    float width, height;
} PlayerUiCollectionModel;

void player_ui_collection_window(NkUi *ui, PlayerUiCollectionModel *model);

PlayerUiAction player_ui_screen_collection(NkUi *ui, const PlayerUiCollectionModel *model);

typedef struct {
    PlayerUiDiscKind kind;
    const char *title_name;
    const char *disc_id;
    const char *badge;              /* the disc's tag; NULL is "Your disc" */
    const char *iso_path;           /* checking: the file being read */
    const char *document_name;
    bool copied;
    char copy_size[48];             /* empty when only the expanded ISO's size is known */
    const char *reason;             /* blocked: why, and what to do next */
    const char *profile_note;       /* a refused local title profile, in words */
    const char *profile_details;    /* its refusal, shown as details */
    PlayerUiCheckRow checks[PLAYER_UI_DISC_CHECKS];
    size_t check_count;
    double now_s;                   /* drives the checking bar (0 holds it still) */
    float logical_width;
    float logical_height;
    /* Blocked: the files the disc needs (#308). With files, the card offers
       Check again and Open folder instead of only choosing another disc. */
    PlayerUiInputGuide input_guide;
    /* What the last pick of the game's own files left out (#4871), or NULL. */
    const char *input_note;
    /* Not every PSP font is the user's own: a card that offers Add to library has one
       line pointing to Settings, PSP fonts (#4031). */
    bool fonts_hint;
    bool build_unavailable;
    bool builds_when_added;         /* the game joins the build queue by itself (#4009) */
    /* A picked file being copied (#4917): its line, drawn with Cancel; NULL when none is. */
    const char *import_line;
} PlayerUiDiscModel;

/* One server the Online play picker offers (#1139): its name, its host[:ports], where it is
   (a list entry's location, or empty), and whether it is on PPSSPP's list rather than one
   the player ships. */
typedef struct PlayerUiOnlineServer {
    const char *name;
    const char *host;
    const char *line;
    bool listed;
} PlayerUiOnlineServer;

/* The Settings pages: the main page (VIEW_SETTINGS), online and developer
   options (VIEW_ONLINE_SETTINGS), the third-party notices for downloaded build
   tools (VIEW_PREREQ_ABOUT), the build tool removal check
   (VIEW_CONFIRM_REMOVE_TOOLS), build tools and cache (VIEW_BUILD_CACHE, #1306),
   the page that opens the removal check, Updates (VIEW_UPDATES), and
   Accessibility (VIEW_ACCESSIBILITY_SETTINGS). */
typedef enum {
    PLAYER_UI_SETTINGS_PAGE_MAIN = 0,
    PLAYER_UI_SETTINGS_PAGE_ONLINE,
    PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY,  /* VIEW_ONLINE_PLAY_SETTINGS: ad hoc relay (#1139) */
    PLAYER_UI_SETTINGS_PAGE_NOTICES,
    PLAYER_UI_SETTINGS_PAGE_REMOVE_TOOLS,
    PLAYER_UI_SETTINGS_PAGE_BUILD_CACHE,
    PLAYER_UI_SETTINGS_PAGE_FONTS,
    PLAYER_UI_SETTINGS_PAGE_REMOVE_FONTS, /* the question over PSP fonts (#5592) */
    PLAYER_UI_SETTINGS_PAGE_UPDATES,      /* VIEW_UPDATES: check for updates */
    PLAYER_UI_SETTINGS_PAGE_FACTORY_RESET, /* VIEW_CONFIRM_FACTORY_RESET */
    PLAYER_UI_SETTINGS_PAGE_FACTORY_DELETE, /* the same view, asking the second question */
    PLAYER_UI_SETTINGS_PAGE_ACCESSIBILITY, /* VIEW_ACCESSIBILITY_SETTINGS */
    PLAYER_UI_SETTINGS_PAGE_SAVES,
    PLAYER_UI_SETTINGS_PAGE_PERFORMANCE,   /* VIEW_SETTINGS with PlayerApp.performance_page */
    PLAYER_UI_SETTINGS_PAGE_ACE,           /* VIEW_ACE_SETTINGS */
    PLAYER_UI_SETTINGS_PAGE_PROBLEM_REPORT, /* VIEW_PROBLEM_REPORT */
    PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_CARD,   /* VIEW_ONLINE_PLAY_CARD: the consent card */
    PLAYER_UI_SETTINGS_PAGE_ONLINE_PLAY_SERVERS, /* VIEW_ONLINE_PLAY_SERVERS: the server picker */
    PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_CARD,   /* VIEW_ACHIEVEMENTS_CARD: the consent card */
    PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_IN, /* VIEW_ACHIEVEMENTS_SIGN_IN */
    PLAYER_UI_SETTINGS_PAGE_STEAM_ART,  /* SteamGridDB's consent, key and switch (#2810): a page
                                           of VIEW_ONLINE_SETTINGS, not a view of its own */
    PLAYER_UI_SETTINGS_PAGE_ACHIEVEMENTS_SIGN_OUT, /* VIEW_ONLINE_SETTINGS while Sign out asks */
    PLAYER_UI_SETTINGS_PAGE_CHEAT_DB,
    PLAYER_UI_SETTINGS_PAGE_CHEAT_DB_CONFIRM,
    PLAYER_UI_SETTINGS_PAGE_ONLINE_CHECK,  /* VIEW_ONLINE_CHECK: Check online features (#4759) */
    PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC
} PlayerUiSettingsPage;

/* Project licence documents bundled with the app (#4642), matching PlayerLicenseDocument. */
typedef enum {
    PLAYER_UI_LICENSE_DOC_LICENSE = 0,
    PLAYER_UI_LICENSE_DOC_NOTICE,
    PLAYER_UI_LICENSE_DOC_CREDITS,
    PLAYER_UI_LICENSE_DOC_COUNT
} PlayerUiLicenseDoc;

/* One line of Check online features (#4759): "name: text" in its tone's colour, and a failure's
   code small under it. */
#define PLAYER_UI_ONLINE_CHECK_LINES 6u
typedef enum {
    PLAYER_UI_ONLINE_CHECK_QUIET = 0,
    PLAYER_UI_ONLINE_CHECK_PLAIN,
    PLAYER_UI_ONLINE_CHECK_GOOD,
    PLAYER_UI_ONLINE_CHECK_BAD
} PlayerUiOnlineCheckTone;
typedef struct {
    const char *name;
    const char *text;
    const char *detail;
    PlayerUiOnlineCheckTone tone;
} PlayerUiOnlineCheckLine;

/* What a Settings control asks for (PLAYER_UI_ACTION_SETTINGS). main.c runs the
   player_state handler for each. */
typedef enum {
    PLAYER_UI_SETTINGS_NONE = 0,
    PLAYER_UI_SETTINGS_CYCLE_RESOLUTION,
    PLAYER_UI_SETTINGS_TOGGLE_PACING,
    PLAYER_UI_SETTINGS_TOGGLE_VSYNC,
    PLAYER_UI_SETTINGS_TOGGLE_FULLSCREEN,
    PLAYER_UI_SETTINGS_CYCLE_SCALING,
    PLAYER_UI_SETTINGS_VOLUME_DOWN,
    PLAYER_UI_SETTINGS_VOLUME_UP,
    PLAYER_UI_SETTINGS_TOGGLE_UI_SOUNDS,
    PLAYER_UI_SETTINGS_CYCLE_REDUCE_MOTION,   /* Automatic, On, Off */
    PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_FULLSCREEN,
    PLAYER_UI_SETTINGS_OPEN_CONTROLLER,
    PLAYER_UI_SETTINGS_OPEN_ONLINE,
    PLAYER_UI_SETTINGS_OPEN_NOTICES,
    PLAYER_UI_SETTINGS_OPEN_REMOVE_TOOLS,
    PLAYER_UI_SETTINGS_DONE,              /* save, back to the library */
    PLAYER_UI_SETTINGS_BACK,              /* a Settings page, back to the main page */
    PLAYER_UI_SETTINGS_TOGGLE_GO_OFFLINE, /* Settings > Online and developer (#4959) */
    PLAYER_UI_SETTINGS_TOGGLE_NEWS,
    PLAYER_UI_SETTINGS_TOGGLE_REPORTS,
    PLAYER_UI_SETTINGS_TOGGLE_DEVELOPER,
    PLAYER_UI_SETTINGS_OPEN_DEVELOPER_LOG,
    PLAYER_UI_SETTINGS_OPEN_LICENSE_TEXTS,
    PLAYER_UI_SETTINGS_REMOVE_TOOLS,
    PLAYER_UI_SETTINGS_OPEN_BUILD_CACHE,
    PLAYER_UI_SETTINGS_TOGGLE_SHARE_LIBRARIES,
    PLAYER_UI_SETTINGS_TOGGLE_BUILD_WHEN_ADDED, /* Build tools and cache: Build games when added (#4009) */
    PLAYER_UI_SETTINGS_CLEAR_SHARED_LIBRARIES,
    PLAYER_UI_SETTINGS_KEEP_TOOLS,         /* the removal check, back to build tools and cache */
    PLAYER_UI_SETTINGS_OPEN_FONTS,         /* Settings > PSP fonts */
    PLAYER_UI_SETTINGS_IMPORT_FONTS,       /* the folder picker, then the import */
    PLAYER_UI_SETTINGS_IMPORT_DISC_FONTS,  /* read the selected added disc's updater */
    PLAYER_UI_SETTINGS_TOGGLE_FONT_DETAILS,
    PLAYER_UI_SETTINGS_REMOVE_FONTS,       /* ask whether to remove the imported fonts (#5592) */
    PLAYER_UI_SETTINGS_KEEP_FONTS,         /* that question's Cancel */
    PLAYER_UI_SETTINGS_CONFIRM_REMOVE_FONTS, /* its Remove fonts */
    PLAYER_UI_SETTINGS_CHECK_UPDATES,      /* open Updates and ask GitHub now */
    PLAYER_UI_SETTINGS_OPEN_UPDATES,       /* open Updates as it is (the library notice) */
    PLAYER_UI_SETTINGS_TOGGLE_UPDATE_AT_START,
    PLAYER_UI_SETTINGS_DOWNLOAD_UPDATE,
    PLAYER_UI_SETTINGS_CANCEL_UPDATE,      /* stop the download */
    PLAYER_UI_SETTINGS_INSTALL_UPDATE,
    PLAYER_UI_SETTINGS_OPEN_UPDATE_FOLDER, /* the downloads or the new version's folder */
    PLAYER_UI_SETTINGS_OPEN_RELEASE_PAGE,  /* the release page, in the browser */
    PLAYER_UI_SETTINGS_OPEN_FACTORY_RESET, /* the factory reset check */
    PLAYER_UI_SETTINGS_FACTORY_RESET,      /* move the user data aside and start afresh */
    PLAYER_UI_SETTINGS_OPEN_FACTORY_DELETE,  /* the second question: delete it instead (#4318) */
    PLAYER_UI_SETTINGS_TOGGLE_FACTORY_DELETE_EXTRA, /* its box: logs and disc images too */
    PLAYER_UI_SETTINGS_FACTORY_DELETE,       /* its answer: delete the user data, start afresh */
    PLAYER_UI_SETTINGS_PSP_FONTS,          /* find a connected PSP's fonts and import them */
    PLAYER_UI_SETTINGS_OPEN_ACCESSIBILITY,
    PLAYER_UI_SETTINGS_OPEN_PERFORMANCE,     /* Settings > Performance mode (#5339) */
    PLAYER_UI_SETTINGS_MOVE_SHOW,
    PLAYER_UI_SETTINGS_MOVE_NEXT,
    PLAYER_UI_SETTINGS_MOVE_USE,
    PLAYER_UI_SETTINGS_MOVE_REMOVE,
    PLAYER_UI_SETTINGS_MOVE_RESTART,
    PLAYER_UI_SETTINGS_MOVE_CONFIRM,
    PLAYER_UI_SETTINGS_TOGGLE_PERFORMANCE,
    PLAYER_UI_SETTINGS_CYCLE_INTERFACE_SIZE, /* Automatic, 100, 125, 150, 200% */
    PLAYER_UI_SETTINGS_CYCLE_HIGH_CONTRAST,  /* Automatic, On, Off */
    PLAYER_UI_SETTINGS_LANGUAGE,
    PLAYER_UI_SETTINGS_CYCLE_TEXT_SIZE,      /* Standard through Largest (100, 125, 150, 200%) */
    PLAYER_UI_SETTINGS_CYCLE_ICON_SIZE,
    PLAYER_UI_SETTINGS_CYCLE_LAUNCHER_THEME, /* the next theme offered (launcher_themes.h) */
    PLAYER_UI_SETTINGS_OPEN_ACE,             /* Settings > Enhanced, the library's page */
    PLAYER_UI_SETTINGS_CYCLE_PRESET,         /* the graphics preset (#2150): the next one, or
                                                the one before for a choice_index under 0 */
    PLAYER_UI_SETTINGS_CYCLE_PLAY_MODE,      /* that page's play mode, to the next one (the select
                                                button): the library's default, or the title's
                                                choice on a title's page */
    PLAYER_UI_SETTINGS_CYCLE_ENHANCED_PART,  /* the part in title_index, to its next value (the
                                                select button) */
    PLAYER_UI_SETTINGS_SET_PLAY_MODE,        /* Left and Right: choice_index is the page's mode
                                                list index */
    PLAYER_UI_SETTINGS_SET_ENHANCED_PART,    /* Left, Right or a clicked value: title_index is the
                                                part; choice_index is its value, -1 the library's
                                                on a title's page */
    PLAYER_UI_SETTINGS_OPEN_PROBLEM_REPORT,  /* Settings > Problem report: lists the files */
    PLAYER_UI_SETTINGS_CREATE_REPORT,        /* write the bundle on this PC */
    PLAYER_UI_SETTINGS_NEXT_REPORT,          /* the game whose report waited for this one */
    PLAYER_UI_SETTINGS_OPEN_REPORT_FOLDER,
    PLAYER_UI_SETTINGS_COPY_REPORT,          /* Android: the report's text on the clipboard */
    PLAYER_UI_SETTINGS_OPEN_DATA_FOLDER,     /* the folder holding the library, games and settings */
    PLAYER_UI_SETTINGS_OPEN_LOGS,            /* the folder holding the logs */
    PLAYER_UI_SETTINGS_CYCLE_BUILD_SPEED,    /* Background, Balanced, Fastest */
    PLAYER_UI_SETTINGS_CHOOSE_TEXPACK,       /* a title's Enhanced page: pick its pack's folder */
    PLAYER_UI_SETTINGS_REMOVE_TEXPACK,       /* a title's Enhanced page: forget its pack */
    PLAYER_UI_SETTINGS_STEP_RENDER_SCALE,    /* a title's Enhanced page: its render scale, by choice_index
                                                (1 on, -1 back) */
    PLAYER_UI_SETTINGS_ADD_TEXPACK_ZIP,      /* a title's Enhanced page: pick a pack's .zip (#4081) */
    PLAYER_UI_SETTINGS_CANCEL_TEXPACK_ZIP,   /* and stop adding it */
    PLAYER_UI_SETTINGS_EDIT_NICKNAME,        /* the nickname editor (#2197) */
    PLAYER_UI_SETTINGS_TOGGLE_DISCORD,       /* Settings > Online and developer (#2259) */
    PLAYER_UI_SETTINGS_TOGGLE_ACHIEVEMENTS,  /* RetroAchievements opt-in (#1316) */
    PLAYER_UI_SETTINGS_SIGN_IN_ACHIEVEMENTS,
    PLAYER_UI_SETTINGS_SIGN_OUT_ACHIEVEMENTS, /* asks first while unlocks are not sent yet */
    PLAYER_UI_SETTINGS_TOGGLE_COVER_ART,     /* Settings > Online and developer (#2632) */
    PLAYER_UI_SETTINGS_REFRESH_COVER_ART,    /* Settings > Build tools and cache (#2632) */
    PLAYER_UI_SETTINGS_IMPORT_DISC_LIST,
    PLAYER_UI_SETTINGS_RESET_DISC_LIST,
    PLAYER_UI_SETTINGS_OPEN_STEAM_ART,       /* Steam artwork's page (#2810) */
    PLAYER_UI_SETTINGS_EDIT_STEAM_ART_KEY,   /* its API key: the editor, masked */
    PLAYER_UI_SETTINGS_TAKE_STEAM_ART_KEY,   /* the editor's Done: the player takes the key */
    PLAYER_UI_SETTINGS_STEAM_ART_TURN_ON,
    PLAYER_UI_SETTINGS_STEAM_ART_TURN_OFF,
    PLAYER_UI_SETTINGS_STEAM_ART_REMOVE_KEY,
    PLAYER_UI_SETTINGS_TOGGLE_CHEATS,        /* Settings > Online and developer (#2639) */
    PLAYER_UI_SETTINGS_OPEN_CHEAT_DB,
    PLAYER_UI_SETTINGS_FETCH_CHEAT_DB_SOURCES,
    PLAYER_UI_SETTINGS_CHOOSE_CHEAT_DB_FILE,
    PLAYER_UI_SETTINGS_CONFIRM_CHEAT_DB,
    PLAYER_UI_SETTINGS_OPEN_ONLINE_CHECK,    /* Check online features (#4759): its page */
    PLAYER_UI_SETTINGS_START_ONLINE_CHECK,
    PLAYER_UI_SETTINGS_CANCEL_ONLINE_CHECK,
    PLAYER_UI_SETTINGS_TOGGLE_LAUNCHER_MUSIC, /* launcher background music (#2207) */
    PLAYER_UI_SETTINGS_MUSIC_VOLUME_DOWN,
    PLAYER_UI_SETTINGS_MUSIC_VOLUME_UP,
    PLAYER_UI_SETTINGS_SAVE_BACKUPS_DOWN,
    PLAYER_UI_SETTINGS_SAVE_BACKUPS_UP,
    PLAYER_UI_SETTINGS_TOGGLE_PAUSE_IN_BACKGROUND, /* a game pauses in another window (#5865) */
    PLAYER_UI_SETTINGS_TOGGLE_GPU_KILL_VARIANTS,
    PLAYER_UI_SETTINGS_TOGGLE_GPU_PREWARM,
    PLAYER_UI_SETTINGS_TOGGLE_GPU_STARTUP_CHECK,
    PLAYER_UI_SETTINGS_TOGGLE_GAME_MUSIC, /* the open game page's SND0.AT3 clip */
    PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY,         /* opens Settings > Online play (#1139) */
    PLAYER_UI_SETTINGS_TOGGLE_ONLINE_PLAY,       /* Off: opens the card; On: turns it off */
    PLAYER_UI_SETTINGS_OPEN_ONLINE_PLAY_SERVERS, /* the server picker */
    PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_SERVER,  /* the picker's Other server: the editor */
    PLAYER_UI_SETTINGS_PICK_ONLINE_PLAY_SERVER,  /* choice_index: the picker's row; opens the card */
    PLAYER_UI_SETTINGS_REFRESH_ONLINE_PLAY_SERVERS, /* downloads the list again (Online play on) */
    PLAYER_UI_SETTINGS_ONLINE_PLAY_TURN_ON,      /* the card's TURN ON */
    PLAYER_UI_SETTINGS_ONLINE_PLAY_NOT_NOW,      /* the card's NOT NOW */
    PLAYER_UI_SETTINGS_ONLINE_PLAY_CHANGE_SERVER,/* the card's CHANGE SERVER: the picker */
    PLAYER_UI_SETTINGS_NEW_CONSOLE_ID,           /* a new random console ID */
    PLAYER_UI_SETTINGS_EDIT_ONLINE_PLAY_PORT,    /* the port offset editor (advanced) */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_AGREE,       /* RetroAchievements' card: AGREE AND TURN ON */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_NOT_NOW,     /* its NOT NOW (and Back) */
    PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_USERNAME, /* the sign-in form's Username: the editor */
    PLAYER_UI_SETTINGS_EDIT_ACHIEVEMENTS_PASSWORD, /* its Password: the editor, masked */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_SUBMIT,      /* its SIGN IN: the password is sent once */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_IN_CANCEL, /* its CANCEL (and Back): the form is wiped */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_SIGN_OUT_CONFIRM, /* the question's SIGN OUT */
    PLAYER_UI_SETTINGS_ACHIEVEMENTS_STAY,        /* its STAY SIGNED IN (and Back) */
    PLAYER_UI_SETTINGS_TOGGLE_LOCAL_PLAY,        /* Local play (#4085): Off opens its card */
    PLAYER_UI_SETTINGS_ROOM_DETAILS,
    PLAYER_UI_SETTINGS_DISCOVER,
    PLAYER_UI_SETTINGS_PICK_ROOM,
    PLAYER_UI_SETTINGS_LOCAL_PLAY_HOST_HERE,     /* its card's HOST HERE: the next own address */
    PLAYER_UI_SETTINGS_LOCAL_PLAY_JOIN,          /* its card's JOIN ANOTHER DEVICE: the editor */
    PLAYER_UI_SETTINGS_REFRESH_NEWS,             /* the About card's Refresh button */
    PLAYER_UI_SETTINGS_OPEN_NEWS_LINK,           /* choice_index names the item */
    PLAYER_UI_SETTINGS_OPEN_DOC_LICENSE,         /* notices: open bundled LICENSE in-app (#4642) */
    PLAYER_UI_SETTINGS_OPEN_DOC_NOTICE,          /* notices: open bundled NOTICE.md in-app */
    PLAYER_UI_SETTINGS_OPEN_DOC_CREDITS,         /* notices: open bundled CREDITS.md in-app */
    PLAYER_UI_SETTINGS_TOGGLE_MOVING_ICONS,
    PLAYER_UI_SETTINGS_TOGGLE_CROSS_PLAY         /* Play with PSP and PPSSPP players (#4952) */
} PlayerUiSettingsOp;

/* Settings > Enhanced: every PlayerEnhancedPart belongs to one visual group. The macro is the
   single row-to-group table used by the page and its native screen fixture. Its length is checked
   against PLAYER_PART_COUNT in both translation units that build it. */
#define PLAYER_UI_ENHANCED_ROWS 30
typedef enum {
    PLAYER_UI_ENHANCED_GROUP_PICTURE = 0,
    PLAYER_UI_ENHANCED_GROUP_MOTION,
    PLAYER_UI_ENHANCED_GROUP_SOUND,
    PLAYER_UI_ENHANCED_GROUP_CONTROLS,
    PLAYER_UI_ENHANCED_GROUP_ON_SCREEN,
    PLAYER_UI_ENHANCED_GROUP_ADVANCED,
    PLAYER_UI_ENHANCED_GROUP_COUNT
} PlayerUiEnhancedGroup;
/* A group's name as its tab shows it ("Picture", "On-screen"); "" for no group. */
const char *player_ui_enhanced_group_label(PlayerUiEnhancedGroup group);
#define PLAYER_UI_ENHANCED_LAYOUT(X) \
    X(PLAYER_PART_FILTERING, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_WIDE, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_WIDE_SHAPE, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_UPSCALE, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_TEXPACK, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_TWIN, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_SSAA, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_MIPS, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_TEXSCALE, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_SMART2D, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_DEPTH, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_TEXT, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_GLYPHS, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_MOVIE, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_HDR, PLAYER_UI_ENHANCED_GROUP_PICTURE) \
    X(PLAYER_PART_SMOOTH, PLAYER_UI_ENHANCED_GROUP_MOTION) \
    X(PLAYER_PART_LATENCY, PLAYER_UI_ENHANCED_GROUP_MOTION) \
    X(PLAYER_PART_SAS, PLAYER_UI_ENHANCED_GROUP_SOUND) \
    X(PLAYER_PART_PEAK, PLAYER_UI_ENHANCED_GROUP_SOUND) \
    X(PLAYER_PART_STICK, PLAYER_UI_ENHANCED_GROUP_CONTROLS) \
    X(PLAYER_PART_READOUT, PLAYER_UI_ENHANCED_GROUP_ON_SCREEN) \
    X(PLAYER_PART_NOTICE, PLAYER_UI_ENHANCED_GROUP_ON_SCREEN) \
    X(PLAYER_PART_CAPTIONS, PLAYER_UI_ENHANCED_GROUP_ON_SCREEN) \
    X(PLAYER_PART_TESS, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_CULL, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_LOAD, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_PAD, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_SHADOW, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_FF_SPEED, PLAYER_UI_ENHANCED_GROUP_ADVANCED) \
    X(PLAYER_PART_LINES, PLAYER_UI_ENHANCED_GROUP_ADVANCED)
typedef struct {
    int part;                   /* PlayerEnhancedPart; rows are in visual, not enum, order */
    PlayerUiEnhancedGroup group;
    /* Which of the row's choices is marked: an index into `labels`, after the library's choice
       (index 0) on a title's page. It is the value in `value`: a row that cannot apply marks
       the value that runs, not the one it keeps. */
    int selected_index;
    const char *name;           /* "Texture filtering" */
    const char *value;          /* "16x", "Off", "Library (On)" on a title's page */
    const char *sentence;
    bool on;                    /* the value that runs is other than Off: its box takes the accent */
    bool stored_on;             /* the library switch, even when another option overrides it */
    bool inherited;             /* this title follows the library value */
    bool disabled;              /* shown, dimmed and inert: it cannot apply as the page stands */
    bool needs_update;
    const char *disabled_reason;
    const char *tag;            /* a condition tag ("Ace only"), or NULL */
    bool experimental;          /* an Experimental part: "Experimental" tag beside the name */
    /* Every value the row offers: the part's own words ("16x" ... "Off") and, on a title's
       page, the library's ("Library (16x)") before them. */
    const char *const *labels;
    int label_count;
    int unavailable_label;      /* 1-based part label index, or 0 when all are available */
    const char *library_value;  /* NULL on the library's page */
} PlayerUiEnhancedRow;

#define PLAYER_UI_REPORT_LINES 24u   /* PLAYER_REPORT_MAX_FILES */
#define PLAYER_UI_REPORT_LOG_LINES 8u   /* the log lines Android's page shows instead */

/* Where the problem report is, in the order of player_state's PlayerReportPhase. */
typedef enum {
    PLAYER_UI_REPORT_IDLE = 0,
    PLAYER_UI_REPORT_PREVIEWING,
    PLAYER_UI_REPORT_PREVIEWED,
    PLAYER_UI_REPORT_CREATING,
    PLAYER_UI_REPORT_DONE,
    PLAYER_UI_REPORT_FAILED,
    PLAYER_UI_REPORT_NO_PYTHON,
    PLAYER_UI_REPORT_DISK_FULL
} PlayerUiReportStep;

#define PLAYER_UI_SETTINGS_TOOLS 16u
#define PLAYER_UI_RESET_FOLDERS 5u   /* PLAYER_FACTORY_RESET_FOLDERS */

/* Where Check for updates is, in the order of player_state's PlayerUpdatePhase. */
typedef enum {
    PLAYER_UI_UPDATE_IDLE = 0,
    PLAYER_UI_UPDATE_CHECKING,
    PLAYER_UI_UPDATE_CURRENT,
    PLAYER_UI_UPDATE_AVAILABLE,
    PLAYER_UI_UPDATE_DOWNLOADING,
    PLAYER_UI_UPDATE_DOWNLOADED,
    PLAYER_UI_UPDATE_INSTALLING,
    PLAYER_UI_UPDATE_INSTALLED,
    PLAYER_UI_UPDATE_FAILED
} PlayerUiUpdateStep;

typedef enum {
    PLAYER_UI_GAMES, PLAYER_UI_CONTROLS, PLAYER_UI_LIBRARY, PLAYER_UI_SOUND,
    PLAYER_UI_ACCESS, PLAYER_UI_SAVES, PLAYER_UI_CONNECTIONS, PLAYER_UI_DEVICE,
    PLAYER_UI_DISPLAY, PLAYER_UI_SECTIONS
} PlayerUiSection;

typedef struct {
    PlayerUiSection section;
    UiKeyboard *search;
    UiKeyboardPaste search_paste;
    PlayerUiSettingsPage page;
    /* Main page: the current value of each control, in words */
    const char *resolution;         /* "2x (960x544)" */
    const char *pacing;             /* "PSP timing" */
    const char *pacing_sentence;    /* what Frame pacing changes, for Enhanced's panel */
    const char *scaling;            /* "Sharp" */
    const char *preset;             /* "Medium", or "Custom" (#2150) */
    bool vsync;
    bool pause_in_background;       /* the row is not shown on Android */
    bool gpu_kill_variants;
    bool gpu_prewarm;
    bool gpu_startup_check;
    bool fullscreen;
    int volume;                     /* 0-100 */
    bool moving_icons;
    bool ui_sounds;
    /* Launcher music (#2207): the setting, the row's words ("Off", "On", or what
       stops it: "On: file missing") and its own level, 0-100 */
    bool launcher_music;
    const char *launcher_music_value;
    int music_volume;
    int save_backup_keep;
    const char *move_summary, *move_question, *move_confirm;
    bool move_restart, move_use, move_next, move_remove;
    bool game_music;          /* Game page music: the open page's own clip */
    bool launcher_fullscreen;
    bool launcher_fullscreen_choice;  /* Android landscape outside compact mode */
    /* Performance mode (#5339): whether it is on, so a row whose choice it holds says so, and
       what its page lists: the names of the Enhanced parts it turns off, by what that saves. */
    bool performance_mode;
    bool resolution_native;   /* Resolution is 1x: Performance mode holds nothing there */
    const char *performance_gpu;
    const char *performance_gpu_memory;
    const char *performance_cpu;
    /* Accessibility (VIEW_ACCESSIBILITY_SETTINGS): each setting's word, whether it
       is in effect, and what Automatic follows now */
    const char *interface_size;         /* "Automatic" or "125%" */
    const char *text_size;              /* "Standard", "Large" or "Larger" */
    int icon_size;
    const char *high_contrast_choice;   /* "Automatic", "On" or "Off" */
    const char *reduce_motion_choice;
    bool high_contrast;                 /* in effect */
    bool reduce_motion;                 /* in effect */
    const char *system_name;            /* "Windows", or "your system" elsewhere */
    int system_scale_pct;               /* the display's scale */
    bool system_high_contrast;
    bool system_reduced_motion;
    /* The launcher theme's name (launcher_themes.h), or NULL while only one theme is offered:
       the row is not shown then. */
    const char *launcher_theme;
    /* Settings > Enhanced (VIEW_ACE_SETTINGS, #2055). The graphics preset and the play mode stay
       above its tabs; the active tab lists its options, and one panel describes the focused
       one. The page is the library's, or one title's when enhanced_title is set. */
    bool enhanced_library_on;       /* the library's default is Enhanced */
    const NkUiImage *enhanced_icon;
    const char *enhanced_title;     /* the game's name on its own page; NULL for the library */
    const char *enhanced_mode;      /* "Enhanced", "Ace", "Library (Authentic)" */
    const char *enhanced_mode_sentence;
    /* Every play mode the play mode row steps through, in order. */
    const char *const *enhanced_modes;
    int enhanced_mode_count;
    int enhanced_mode_index;       /* index in enhanced_modes, or -1 if unavailable */
    bool enhanced_on;               /* Enhanced or Ace in effect: the part rows can change */
    int enhanced_row_count;
    PlayerUiEnhancedRow enhanced_rows[PLAYER_UI_ENHANCED_ROWS];
    int enhanced_tab;                /* session UI state, not a saved settings value */
    int *enhanced_tab_chosen;        /* where the page writes the tab chosen this frame (a click,
                                        Enter or a shoulder), else leaves it alone; NULL: nowhere.
                                        The tab is not an action, so a step on a row in the same
                                        frame keeps the frame's one action (audit 2026-11-17) */
    /* A title's page only (texpack_row): the Texture pack folder row, its pack's name and texture
       count or "None", and, with a pack chosen, a Remove row. */
    bool texpack_row;
    bool texpack_chosen;
    const char *texpack_value;      /* "HD pack · 1,204 textures", "None" */
    const char *texpack_sentence;
    /* The row after it, Add a texture pack (.zip) (#4081). */
    bool texpack_from_zip;          /* the title's pack was added from a .zip: this row shows it */
    bool texpack_zip_busy;          /* one is being added: the row's button is Cancel */
    const char *texpack_zip_value;  /* "1520 textures", "Copying: 42%", "None" */
    const char *texpack_zip_sentence;
    /* A title's page only: its Render scale row's value ("Library (2x)", "3x", "3x (held)"), or NULL for
       no row, and why it is held, or NULL. */
    const char *render_scale_value;
    const char *render_scale_note;
    const char *controller_line;    /* "Keyboard ready" or the pad's name */
    const char *saves_folder;
    const char *notice;             /* a settings notice (a failed save), or NULL */
    const char *language;
    const char *nickname;           /* the console nickname games read (#2197) */
    /* The graphics preset's note (#2150): where the preset applies, or NULL for Custom. Settings >
       Enhanced draws it in the panel while the Graphics preset row has focus. */
    const char *preset_notice;
    /* Build tools and cache: builds share compiled system libraries (#1306) */
    bool share_system_libraries;
    bool build_when_added;          /* a game just added joins the build queue (#4009) */
    const char *build_speed;        /* "Background", "Balanced" or "Fastest" */
    const char *build_speed_sentence;   /* what that speed does, one sentence */
    /* Updates (VIEW_UPDATES): what the last step found, in words */
    PlayerUiUpdateStep update_step;
    PlayerUiUpdateStep update_failed_step;   /* CHECKING, DOWNLOADING or INSTALLING */
    bool check_updates_at_start;
    /* Settings > Online and developer: Discord status (#2259), and whether this build can
       turn it on (it has a Discord application ID). */
    bool discord_presence;
    bool discord_available;
    /* RetroAchievements: disabled unless the platform has a credential store and the user
       accepts the named data/host consent screen. The service is always Casual Mode only. */
    bool achievements_enabled;
    bool achievements_available;
    bool achievements_signed_in;
    const char *achievements_account;
    const char *achievements_status;
    /* The sign-in form (#1316): the username typed, how many characters the password has (the
       form shows one '*' for each; the password itself never enters a model), and whether a
       sign-in is on its way (SIGN IN waits for it). */
    const char *achievements_username;
    size_t achievements_password_chars;
    bool achievements_sign_in_pending;
    size_t achievements_unsent;     /* the sign-out question: how many unlocks are not sent yet */
    /* Opt-in cover art (#2632): off by default, plus formatted cache size shown
       under Settings > Build tools and cache. */
    bool download_cover_art;
    /* Covers can be downloaded here (#5663); without it the row shows only while stored On, so it
       can be turned off, as Show news does. */
    bool cover_art_available;
    /* Steam artwork from SteamGridDB (#2810): the row shows where Add to Steam can work. */
    bool steam_art;
    bool steam_art_available;
    size_t steam_art_key_chars;      /* the key's length only, never the key; 0: none */
    const char *steam_art_key_note;  /* where the key is kept, or what went wrong with it */
    const char *shared_cache_size;
    const char *tools_size;
    bool tools_packed;           /* this copy unpacks its tools again (#4266) */
    const char *cover_art_cache_size;
    bool disc_list_imported;
    const char *disc_list_date;
    size_t disc_list_count;
    const char *disc_list_note;
    /* Cheats (#2639): the stored switch, off by default. */
    bool cheats;
    const char *cheat_db_status;
    const char *cheat_db_detail;     /* a refusal's code and reason, small under the status */
    const char *cheat_db_installed;  /* YYYY-MM-DD the installed database was written, or "" */
    bool cheat_db_status_ok;
    const char *cheat_db_source;
    const char *cheat_db_maintainer;
    const char *cheat_db_licence;
    bool cheat_db_import;
    bool cheat_db_replace;
    bool cheat_db_download_available;
    bool cheat_db_busy;
    bool cheat_db_fetching_sources;
    /* Check online features (#4759): one line per feature, unused ones with a NULL name. */
    PlayerUiOnlineCheckLine online_check[PLAYER_UI_ONLINE_CHECK_LINES];
    bool online_check_running;
    const char *current_version;    /* "0.1.0" */
    const char *update_version;     /* "0.1.1", once checked */
    bool update_prerelease;
    const char *update_published;   /* "2026-11-04", or "" */
    const char *update_notes;
    const char *update_page_url;
    bool update_has_zip;
    bool update_can_download;       /* this host's release file, checkable, on a host that offers Download */
    bool update_download_only;      /* no Install on this host: the downloaded file's folder is offered */
    const char *update_install_wait;   /* why Install can't be chosen yet (player_update_install_blocker), or NULL */
    bool update_charge_question;    /* Download asked first: the connection may charge for data (#5103) */
    bool update_unverifiable;       /* this build lacks the update-signing keys */
    bool update_unsigned;           /* the release lists not both signatures */
    bool update_installed_by_setup; /* put here by the installer: update by running its Setup.exe */
    const char *update_zip_name;
    unsigned long long update_zip_bytes;
    unsigned long long update_received_bytes;
    const char *update_folder;      /* the downloads folder or the new version's folder */
    /* Where this copy keeps the library, saves and settings when a new version started from
       its own folder would not find them (#4583): the portable data folder beside it, or the
       folder given with --user-data-root. NULL for the per-user folders every version finds. */
    const char *update_data_folder;
    bool update_data_portable;      /* update_data_folder is this copy's portable data folder */
    const char *update_error_title;
    const char *update_error_message;
    bool update_distrusted;   /* this release was refused (player_update_release_refused): no release page */
    /* Problem report (VIEW_PROBLEM_REPORT): the files it would hold, then where it went */
    PlayerUiReportStep report_step;
    const char *report_game;        /* the game this report is about; NULL for none */
    const char *report_next_game;   /* the game whose report comes after it; NULL for none */
    const char *report_lines[PLAYER_UI_REPORT_LINES];   /* "name  (size)" */
    size_t report_line_count;
    size_t report_file_total;       /* every file the ZIP holds; report_lines has the first */
    const char *report_path;        /* the written ZIP */
    const char *report_command;     /* what to run by hand without Python */
    const char *report_message;     /* why it failed */
    bool report_copied;             /* Android: report_lines are the newest log lines, and Copy
                                       details has put the report on the clipboard */
    /* Online and developer options */
    /* Go offline (#4959), on every page: nothing that would connect can be chosen. The text is
       what became of a game that ran online, or NULL. */
    bool go_offline;
    const char *go_offline_game;
    bool online_news;
    /* The build can fetch the news (#5061); without it the Show news row shows only while stored
       On, so it can be turned off, as the Discord status row does. */
    bool news_available;
    bool online_reports;
    bool developer_mode;
    /* Online play (#1139): off by default; its own page, the consent card and the picker. */
    bool online_play;
    const char *online_play_row_value;    /* "Off" or "On (socom.cc)" */
    const char *online_play_server;       /* current host[:port] */
    const char *online_play_server_label; /* the picker's name for it, or NULL: no list names it */
    const char *online_play_status;       /* what is in effect, or the last change's notice */
    const char *online_play_blocked;      /* what the host refuses it (#5103), or NULL */
    const char *online_play_console_id;   /* "a4:a1:b2:c3:d4:e5", or why there is none */
    bool online_play_console_id_shown;    /* the line above is an ID */
    bool online_play_console_id_locked;   /* a game runs: New console ID waits */
    const char *online_play_console_note; /* the last New console ID's result, or NULL */
    const char *online_play_port_offset;  /* "10000" */
    bool cross_play;                      /* Play with PSP and PPSSPP players (#4952) */
    bool cross_play_waits;                /* a game runs: a change counts from the next one */
    bool local_play_card_already_on;      /* on for that address by an answer to an older card */
    /* The card: the exact server it names and the nickname it sends. */
    const char *online_play_card_server;
    const char *online_play_card_count_host; /* the host the card's server publishes its player count on; NULL: none */
    bool online_play_card_already_on;     /* on for that server by an answer to an older card */
    /* What the card's server reads as (nk_adhoc_relay_parse_server): the host and the two
       ports a game connects to; "" and 0 where it does not parse. */
    const char *online_play_card_host;
    unsigned online_play_card_lobby_port;
    unsigned online_play_card_data_port;
    /* The picker: the shipped servers, then the list's (PlayerUiOnlineServer), and where the
       list came from. Online play on adds Refresh. */
    const PlayerUiOnlineServer *online_play_servers;
    size_t online_play_server_count;
    const char *online_play_list_status;
    bool online_play_list_busy;           /* a download is running: Refresh waits */
    bool online_play_list_live;           /* the list was downloaded, not the shipped copy */
    bool online_play_list_downloadable;   /* this build has a transport for it */
    bool update_check_available;          /* so the card says a game's start asks GitHub (#5839) */
    /* Local play (#4085, Experimental): its switch on the Online and developer page, and its card,
       which the card page shows instead of Online play's while local_play_card is set. */
    bool local_play;
    const char *local_play_sentence;      /* the switch's sentence: off, hosting or joining */
    bool local_play_card;
    bool hosting_room;
    const struct NkLanDiscovery *discovery;
    const char *discovery_status;
    const char *local_play_card_line;     /* what TURN ON turns on: the role and the address */
    bool local_play_card_ready;           /* the card names an address: TURN ON is enabled */
    /* Third-party notices: "name version · licence" per downloaded tool */
    const char *tools[PLAYER_UI_SETTINGS_TOOLS];
    size_t tool_count;
    bool tools_incomplete;
    /* Bundled project licence documents present on disk (LICENSE, NOTICE.md, CREDITS.md),
       and the open document's lines when page == PLAYER_UI_SETTINGS_PAGE_LICENSE_DOC (#4642). */
    bool bundled_license_docs[PLAYER_UI_LICENSE_DOC_COUNT];
    bool fonts_from_title;
    bool notices_from_about;    /* Back leaves the notices for About, not Settings */
    PlayerUiLicenseDoc license_doc_kind;
    const char *const *license_doc_lines;
    size_t license_doc_line_count;
    /* PSP fonts: one status line per slot (Japanese, the 16 Latin indices,
       Korean) and the last import's result */
    const char *font_lines[18];
    size_t font_line_count;
    const char *font_message;
    PlayerUiNoteKind font_message_kind;
    /* Factory reset (VIEW_CONFIRM_FACTORY_RESET): the folders that move aside, or that the
       second question deletes */
    const char *reset_folders[PLAYER_UI_RESET_FOLDERS];
    size_t reset_folder_count;
    /* The second question: its box, what the reset frees and what the box adds. The sizes are
       words ("Measuring…") while they are not known. */
    bool factory_delete_extra;
    const char *factory_delete_size;
    const char *factory_delete_extra_size;
    /* Reset was pressed and waits for the player's own work to end: its button waits too. */
    bool reset_waiting;
    /* What a cancelled build that is still ending makes the player wait for, or NULL: Reset and
       Clear shared library cache are off while it is set (#5921). */
    const char *build_stopping;
    int font_own_count;
    bool font_imports_present;      /* there is an imported font to remove */
    const char *font_disc_title;    /* the selected added disc, or NULL */
    bool font_details;
    /* The display the launcher is on, in Hz; 0 when unknown (no advisory then) */
    double display_refresh_hz;
    float logical_width;
    float logical_height;
    /* As PlayerUiLibraryModel.host: PSP fonts tells a device to copy the files to itself,
       and offers Get fonts from my PSP only on a PC (#4031). */
    NkHostKind host;
    bool build_unavailable;
} PlayerUiSettingsModel;

/* Whether a display refresh rate (Hz) gives the game's 60 Hz (59.94 Hz) frames even motion.
   A whole multiple of either (60, 120, 180, 240, 59.94 ...) is silent, and so is an unknown
   rate (0 or less, NaN); anything else (75, 90, 144, 165 ...) earns the Settings advisory. */
typedef enum {
    PLAYER_UI_REFRESH_SILENT = 0,
    PLAYER_UI_REFRESH_ADVISORY
} PlayerUiRefreshAdvice;

PlayerUiRefreshAdvice player_ui_refresh_advice(double refresh_hz);
/* The Problem report page lists at most this many of the ZIP's files (scr_settings.c). */
#define PLAYER_UI_REPORT_SHOWN 16u
/* How many files its "and N more" line names: the files the ZIP holds beyond those the
   page lists, counted from report_file_total (every file), not from the lines kept; 0 when
   the page lists them all. */
size_t player_ui_report_more_count(const PlayerUiSettingsModel *model);
/* The advisory sentence for `refresh_hz` into out, or an empty string when it is silent. */
void player_ui_refresh_advisory_text(double refresh_hz, char *out, size_t out_size);

/* The controller settings page (VIEW_CONTROLLER_SETTINGS): the controller or
   keyboard mapping, or a step of the guided stick and trigger calibration while
   one runs. */
typedef enum {
    PLAYER_UI_CONTROLLER_PAGE_MAPPING = 0,
    PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_REST,      /* step 1: leave the stick alone */
    PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_EXTREMES,  /* step 2: move it to its limits */
    PLAYER_UI_CONTROLLER_PAGE_CALIBRATE_RESULT,    /* step 3: accept or cancel */
    PLAYER_UI_CONTROLLER_PAGE_AIM,                 /* the mouse aiming settings (#1791) */
    PLAYER_UI_CONTROLLER_PAGE_SECOND_STICK,        /* the second stick's buttons (#1791) */
    PLAYER_UI_CONTROLLER_PAGE_SETUP                /* a controller SDL has no layout for (#2576) */
} PlayerUiControllerPage;

/* What a controller settings control asks for (PLAYER_UI_ACTION_CONTROLLER).
   main.c runs the input_settings handler for each. */
typedef enum {
    PLAYER_UI_CONTROLLER_NONE = 0,
    PLAYER_UI_CONTROLLER_REBIND,             /* wait for a press for .title_index, or stop */
    PLAYER_UI_CONTROLLER_DEADZONE_DOWN,
    PLAYER_UI_CONTROLLER_DEADZONE_UP,
    PLAYER_UI_CONTROLLER_TRIGGER_DOWN,
    PLAYER_UI_CONTROLLER_TRIGGER_UP,
    PLAYER_UI_CONTROLLER_CALIBRATE,
    PLAYER_UI_CONTROLLER_STICK,              /* the PSP stick follows the other controller stick */
    PLAYER_UI_CONTROLLER_RESET,
    PLAYER_UI_CONTROLLER_BACK,               /* back to Settings */
    PLAYER_UI_CONTROLLER_CLOSE,              /* a top-bar tab or Start: Settings closes */
    PLAYER_UI_CONTROLLER_TOGGLE_SCOPE,       /* this game's own mapping, or the global one */
    PLAYER_UI_CONTROLLER_SHOW_OTHER_MAPPING, /* edit the other of the two, dropping neither */
    PLAYER_UI_CONTROLLER_CALIBRATION_FINISH, /* step 2 done: show the result */
    PLAYER_UI_CONTROLLER_CALIBRATION_ACCEPT,
    PLAYER_UI_CONTROLLER_CALIBRATION_CANCEL,
    PLAYER_UI_CONTROLLER_SHOW_CONTROLLER,    /* show and edit the controller buttons */
    PLAYER_UI_CONTROLLER_SHOW_KEYBOARD,      /* show and edit the keyboard keys (#1299) */
    /* Mouse aiming (#1791): with the keyboard keys shown, the button at the right opens its
       settings, which replace the cards until Done. */
    PLAYER_UI_CONTROLLER_AIM_OPEN,
    PLAYER_UI_CONTROLLER_AIM_DONE,           /* back to the keyboard keys */
    PLAYER_UI_CONTROLLER_AIM_TOGGLE,         /* mouse movement drives the PSP stick, or not */
    PLAYER_UI_CONTROLLER_AIM_SPEED_DOWN,
    PLAYER_UI_CONTROLLER_AIM_SPEED_UP,
    PLAYER_UI_CONTROLLER_AIM_SMOOTHING_DOWN,
    PLAYER_UI_CONTROLLER_AIM_SMOOTHING_UP,
    PLAYER_UI_CONTROLLER_AIM_INVERT_X,       /* left and right swap */
    PLAYER_UI_CONTROLLER_AIM_INVERT_Y,       /* up and down swap */
    PLAYER_UI_CONTROLLER_AIM_TARGET,         /* the mouse moves the stick, or presses buttons */
    /* The second stick's buttons (#1791): opened with the controller buttons shown,
       and from the mouse aiming settings, where Done returns to. */
    PLAYER_UI_CONTROLLER_SECOND_OPEN,
    PLAYER_UI_CONTROLLER_SECOND_DONE,
    PLAYER_UI_CONTROLLER_SECOND_PREVIOUS,    /* the direction .title_index's previous button */
    PLAYER_UI_CONTROLLER_SECOND_NEXT,
    PLAYER_UI_CONTROLLER_SECOND_DEADZONE_DOWN,
    PLAYER_UI_CONTROLLER_SECOND_DEADZONE_UP,
    PLAYER_UI_CONTROLLER_SECOND_PRESS_DOWN,
    PLAYER_UI_CONTROLLER_SECOND_PRESS_UP,
    PLAYER_UI_CONTROLLER_TOGGLE_TOUCH_PAD,
    PLAYER_UI_CONTROLLER_LAYOUT_OPEN,
    PLAYER_UI_CONTROLLER_LAYOUT_CHANGED,
    PLAYER_UI_CONTROLLER_LAYOUT_DONE,
    PLAYER_UI_CONTROLLER_TOGGLE_CONFIRM,     /* the pad button that selects in the menus (#2576) */
    /* Setting up a controller SDL has no layout for (#2576) */
    PLAYER_UI_CONTROLLER_SETUP_START,
    PLAYER_UI_CONTROLLER_SETUP_SKIP,         /* it has no such button */
    PLAYER_UI_CONTROLLER_SETUP_CANCEL
} PlayerUiControllerOp;

#define PLAYER_UI_CONTROLLER_BUTTONS 14u   /* INPUT_CONTROL_DIGITAL_COUNT */
/* Every control the page names, by InputControlIndex: the buttons, the stick (14, which
   has no row of its own) and the stick's four keys (15-18, keyboard only). */
#define PLAYER_UI_CONTROLLER_CONTROLS 19u  /* INPUT_CONTROL_TOTAL_COUNT */
#define PLAYER_UI_CONTROLLER_STICK_KEY 15u /* INPUT_CONTROL_STICK_UP, then down, left, right */
#define PLAYER_UI_CONTROLLER_STICK_KEYS 4u
/* The characters a binding's button shows whole at every launcher size: the
   label is mono caps, so this is a width (INPUT_SETTINGS_BINDING_TEXT_MAX). */
#define PLAYER_UI_CONTROLLER_BINDING_CHARS 20u
#define PLAYER_UI_CONTROLLER_LIVE_LINES 4u

/* A binding's prompt glyph (#1299): the shape `action` has in the model's glyph
   style, with `label` in place of the action's own text when set. */
typedef struct {
    bool shown;                     /* false: unbound, no glyph */
    NkUiPromptAction action;
    const char *label;              /* a key's legend, a pad button's name; NULL: the action's */
} PlayerUiBindingGlyph;

typedef struct {
    int selected;
    bool upright, resize, held, dragging;
    float start_x, start_y;
    NkTouchButton start;
} PlayerUiTouchEditor;

typedef struct {
    PlayerUiControllerPage page;
    PlayerUiTouchEditor *editor;
    NkTouchLayout *touch; /* both orientations of the mapping being edited */
    float per_mm;
    bool keyboard;                  /* the mapping shows the keyboard keys, not the controller */
    /* Mapping: each PSP control's name and what it is bound to, in words */
    const char *names[PLAYER_UI_CONTROLLER_CONTROLS];
    const char *bindings[PLAYER_UI_CONTROLLER_CONTROLS];
    /* and as the glyph the device shown prints: keycaps for the keys, the pad's own set
       for the controller */
    NkUiPromptStyle glyph_style;
    PlayerUiBindingGlyph glyphs[PLAYER_UI_CONTROLLER_CONTROLS];
    bool conflicted[PLAYER_UI_CONTROLLER_CONTROLS];
    int capturing;                  /* the control waiting for a press, or -1 */
    int noted;                      /* the control the status note names (it gave up its
                                       input to the last binding), or -1 */
    bool stick_right;               /* the PSP stick follows the controller's right stick */
    const char *scope;              /* "global mapping", "TEST00005 only" */
    bool scope_title;               /* editing one game's own mapping */
    bool offer_scope;               /* a game is selected, so the choice is offered */
    bool has_own;                   /* that game has its own mapping: either can be edited */
    bool offer_touch_pad;           /* the host has an on-screen pad */
    bool touch_pad_on;
    bool confirm_east;              /* the pad's east button selects in Nakagawa's menus */
    /* A controller SDL has no layout for (#2576): what the mapping page offers, and on the setup
       page the step it is on. */
    const char *setup_offer;        /* the button's label, or NULL */
    const char *setup_step;         /* "Set up a controller, 3 of 21" */
    const char *setup_title;        /* "Press the bottom button" */
    const char *setup_lead;
    const char *setup_note;         /* why the last press was not taken, or "Now let go", or NULL */
    bool setup_note_error;
    const char *setup_how_to_stop;  /* what skips and cancels on this step */
    bool setup_can_skip;
    float setup_fraction;           /* 0-1 of the steps */
    const char *status;             /* a binding's note, a load or save problem, or the pad */
    bool status_error;              /* status is something to fix */
    const char *deadzone;           /* "Dead zone 9%" */
    const char *trigger;            /* "Trigger point 49%" */
    /* Mouse aiming (#1791): the keyboard keys' button that opens its settings, and on the
       aiming page each setting */
    const char *aim;                /* "Mouse aim: Off" */
    bool aim_on;                    /* mouse movement drives the PSP stick */
    const char *aim_speed;          /* "Speed 100%" */
    const char *aim_smoothing;      /* "Smoothing 0%" */
    bool aim_invert_x;              /* left and right are swapped */
    bool aim_invert_y;              /* up and down are swapped */
    bool aim_buttons;               /* the mouse presses the second stick's buttons instead */
    bool aim_no_buttons;            /* and none is chosen yet: the mouse does nothing */
    /* The second stick (#1791): the controller buttons' button that opens its page, and on the
       page each direction's button, up, down, left and right, and its two points */
    bool second_unavailable;
    const char *second_stick;       /* "Second stick: Off" */
    bool second_stick_left;         /* the second stick is the controller's left one */
    bool second_stick_for_mouse;    /* opened from the mouse aiming settings */
    const char *second_buttons[PLAYER_UI_CONTROLLER_STICK_KEYS]; /* "Up: Triangle" */
    const char *second_deadzone;    /* "Dead zone 30%" */
    const char *second_press;       /* "Presses at 50%" */
    /* The live input, and on a calibration page its numbers */
    const char *live[PLAYER_UI_CONTROLLER_LIVE_LINES];
    size_t live_count;
    float calibration_fraction;     /* step 1: 0-1 of the sampling time */
    float logical_width;
    float logical_height;
} PlayerUiControllerModel;

/* What a developer log control asks for (PLAYER_UI_ACTION_DEVELOPER_LOG). */
typedef enum {
    PLAYER_UI_DEVELOPER_LOG_NONE = 0,
    PLAYER_UI_DEVELOPER_LOG_COPY,
    PLAYER_UI_DEVELOPER_LOG_SAVE,
    PLAYER_UI_DEVELOPER_LOG_CLOSE,
    PLAYER_UI_DEVELOPER_LOG_INSPECT   /* turn Clay's layout inspector on or off */
} PlayerUiDeveloperLogOp;

#define PLAYER_UI_DEVELOPER_LOG_LINES 256u   /* PLAYER_DEV_LOG_LINES */

/* The developer log panel (VIEW_DEVELOPER_LOG): the log's lines, oldest first. */
typedef struct {
    const char *lines[PLAYER_UI_DEVELOPER_LOG_LINES];
    size_t line_count;
    const char *notice;             /* "Copied 12 lines.", or NULL */
    bool inspecting;                /* Clay's layout inspector is on */
    float logical_width;
    float logical_height;
} PlayerUiDeveloperLogModel;

/* The build card's scrolling from one frame to the next (player_ui_screen_build): the card
   keeps the newest output line in view until the player scrolls it away. The host keeps one
   for each build and zeroes it when a new build starts. */
typedef struct {
    float offset;                  /* where the last frame left the card */
    bool known;                    /* offset is the last frame's */
    /* The player moved the card away from the newest line, so it stays where it was put.
       Only the player's input sets or clears it: Page Up or Down, the wheel, a drag. */
    bool held;
} PlayerUiBuildScroll;

/* What the builder knew of an output line (package_builder_get_output_mark): a step of a
   known stage that starts, passes or fails, shown as its sentence after a mark. RAW, the
   zero, shows the line as it is. */
typedef enum {
    PLAYER_UI_BUILD_LINE_RAW = 0,
    PLAYER_UI_BUILD_LINE_STARTED,
    PLAYER_UI_BUILD_LINE_PASSED,
    PLAYER_UI_BUILD_LINE_FAILED
} PlayerUiBuildLineMark;

/* Package build progress (VIEW_BUILDING_PACKAGE). stage is 0-3 for Preflight,
   Extract, Compile and Package, 4 when every stage is done. */
typedef struct {
    const char *title_line;        /* "Game name (DISC-ID)" */
    int stage;
    bool asking_cancel;
    bool built;                    /* the package is written */
    bool checking;                 /* built: its check before PLAY has not ended */
    bool details;                  /* built: the output lines show, not just that compiling ended */
    float fraction;                /* compiled share of the parts, -1 when unknown */
    const char *notice;            /* compile-stage "other apps may feel slower" note */
    /* "Build speed: Balanced. 6 parts at a time, ..." while building, or NULL */
    const char *speed_line;
    const char *message;
    unsigned elapsed_ms;
    const char *lines[4];          /* the last output lines, oldest first */
    /* Each line's mark and, for a marked one, its sentence (a part of lines[i]): the card
       shows the mark and the sentence. The screen never reads a mark from a line's text. */
    PlayerUiBuildLineMark marks[4];
    const char *sentences[4];
    size_t line_count;
    double now_s;                  /* drives the running bar (0 holds it still) */
    const char *queue_line;        /* "2 more games wait in the build queue.", or NULL */
    PlayerUiBuildScroll *scroll;   /* the host's, kept between frames; NULL follows always */
    float logical_width;
    float logical_height;
} PlayerUiBuildModel;

typedef struct {
    const char *name;
    const char *version;
    const char *host;
    const char *license;
    unsigned long long bytes;
} PlayerUiPrereqItem;

/* The build tool download: consent (VIEW_PREREQ_CONSENT) or progress
   (VIEW_PREREQ_PROGRESS). */
typedef struct {
    bool in_progress;
    bool asking_cancel;
    /* The ZIP's own packed tools are unpacked, not downloaded (#4266): one bar, no single items. */
    bool unpacking;
    /* Only the problem report page waits for it, so no build starts afterwards. */
    bool report_only;
    /* Installed tools were found incomplete: the card offers to download them again. */
    bool repair;
    bool go_offline;            /* the card says so and Download is off (#4959) */
    const PlayerUiPrereqItem *items;
    size_t item_count;
    unsigned long long total_bytes;
    const char *current_item;
    unsigned long long item_received_bytes;
    unsigned long long item_total_bytes;
    unsigned long long total_received_bytes;
    float logical_width;
    float logical_height;
} PlayerUiPrereqModel;

/* The error card (VIEW_ERROR); the words come from player_state's error. */
typedef struct {
    const char *badge;
    const char *title;
    const char *failed_stage;
    const char *message;
    const char *details;
    const char *log_path;
    const char *recovery_label;
    const char *retry_label;    /* "Restart game", "Try again", or NULL for none */
    bool copy_available;        /* offer Copy details */
    bool copied;                /* the report is on the clipboard: say so */
    /* A game that stopped, closed or did not start: offer Report this game
       and See existing reports (links the user's browser opens). */
    bool report_available;
    /* The open issue behind a known cause, 0 for none: the card says so,
       links it, and Report this game becomes a secondary button. */
    unsigned int known_issue;
    float logical_width;
    float logical_height;
} PlayerUiErrorModel;

/* One achievement on a game's page: title, description, points, whether it is unlocked, and
   its badge picture when one was fetched (NULL: the page draws a trophy or a padlock). */
typedef struct {
    const char *title;
    const char *description;
    uint32_t points;
    bool unlocked;
    const struct NkUiImage *badge;
} PlayerUiAchievementRow;

/* The detail sheet also serves direct links to recovery and package checks. */
typedef enum {
    PLAYER_UI_GAME_DETAILS, PLAYER_UI_GAME_HOME, PLAYER_UI_GAME_OPTIONS,
    PLAYER_UI_GAME_PICTURES, PLAYER_UI_GAME_ACHIEVEMENTS, PLAYER_UI_GAME_COPY,
    PLAYER_UI_GAME_DEVICES, PLAYER_UI_GAME_ANDROID_NOTE, PLAYER_UI_GAME_MENU,
    PLAYER_UI_GAME_PAGE_COUNT
} PlayerUiGamePage;

typedef struct {
    bool pending;
    bool pressed; /* Play was pressed while the game's build is checked */
    NkUiId fallback;
} PlayerUiTitleFocus;

typedef struct {
    const PlayerUiTitle *title;
    const struct NkUiImage *moving_icon;
    PlayerUiGamePage page;
    const char *disc_version;
    int disc_number; /* zero unless both discs are in the library */
    size_t other_disc;
    const char *copy_label;
    uint64_t played_ms;
    const char *built_with, *image_path, *image_size, *save_size;
    const char *sha256, *copy_note;
    bool hashing, measuring, confirm_time, time_locked;
    int hash_percent;
    bool performance, music;
    bool skip_android_note, remember_android;
    size_t picture_index;
    PlayerUiTitleFocus *primary_focus;
    const char *inbox_folder; /* The destination for a missing package. */
    bool inbox_folder_shown;  /* Developer mode: the page draws that path (#5509). */
    /* The Android inbox notice (#4498), in drawing order; NULL lines are not drawn. */
    const char *android_inbox_state;
    const char *android_inbox_plays;
    const char *android_inbox_reason;
    bool android_inbox_checking; /* wait for this visit and this file before offering Play */
    /* What Replace and play does (#4498). */
    const char *android_inbox_replace;
    /* The exported file (#4212): the page offers Choose exported file, for a game with no
       package and for one whose package a newer file replaces (#5524). While a copy runs,
       android_file_working is its one line ("... 42%") and the button is not drawn. */
    bool android_file_offered;
    bool android_file_busy; /* a file is being added for another game: the button is disabled */
    const char *android_file_working;
    /* A picked file being copied (#4917): its line, drawn with Cancel; NULL when none is. */
    const char *import_line;
    size_t title_index;
    const char *achievements_status; /* the signed-in game's achievement status, or NULL */
    /* Why nothing is earned now (cheats on, the 60 FPS game-logic package), or NULL: the card
       shows it in the notice shape, with an icon and no points. */
    const char *achievements_notice;
    /* The set's rows, unlocked first, and its progress; count 0 with no set loaded. */
    const PlayerUiAchievementRow *achievement_rows;
    size_t achievement_count;
    size_t achievement_total;
    uint32_t achievements_unlocked;
    uint32_t achievements_points_unlocked;
    uint32_t achievements_points_total;
    /* With more in the set than the page lists: how many it shows and where to see the rest. */
    char achievements_more[160];
    bool stalled_game_notice_visible;
    const char *startup_stop;
    /* The notice is for frames that show nothing, not for frames that stopped. */
    bool stalled_game_dark_picture;
    /* The render notice (#2151): the slower path this game's latest launch draws with, in
       a heading and a sentence (player_render_notice_text), with Hide; NULL hides it. */
    const char *render_notice_heading;
    const char *render_notice_text;
    /* Local play (#4085): while this title's running game hosts the room, the sentence that
       says so and names the address the others join, or, blocked, what keeps them out (#5103);
       with local_play_warning, on any title's page, the sentence that this device no longer has
       the address it hosts at (#5662); NULL otherwise. */
    const char *local_play_line;
    bool local_play_line_blocked;
    /* How many people play this game on the selected server (#5842); 0 shows no line. */
    unsigned online_players;
    bool local_play_warning;
    /* Play online (#5842), for a game with ad hoc play while nothing runs or builds it: the
       button and the line that says what it does, or that it builds the original game first. */
    bool play_online;
    bool play_online_builds;
    bool play_online_offline;   /* Go offline is on (#4959): the line says so, the button is off */
    /* The font note (player_app_font_note): in Authentic, the sentence that the game's text uses
       stand-in fonts, with Get fonts from my PSP and Hide; NULL hides it. */
    const char *font_note_text;
    bool mode_by_play;
    bool offer_ace;
    /* Cheats (#2639) is offered: one of the user's own games with a disc ID, never a showcase
       demo. The button's words say how many cheats a start applies while the Cheats setting
       is on ("Cheats (2 on)"); NULL reads "Cheats". */
    unsigned missing_features;
    const char *builder;
    char previous_size[48];
    bool remove_previous;
    bool go_back;
    bool cheats_shown;
    const char *cheats_label;
    bool learning, play_offer;
    /* Session recording (#4969): the card is there for a game with a disc ID on a PC. The switch
       is off while a game starts or runs. `record_space` is the space free for the recording while
       the switch is on, NULL when it is off or cannot be measured. `record_line` is what became of
       this launcher's last recorded session of the game (NULL for none), and `record_path` its
       file, or NULL. */
    bool record_shown;
    bool record_next;
    bool record_enabled;
    const char *record_space;
    const char *record_line;
    const char *record_path;
    double now_s;           /* drives the starting bar (0 holds it still) */
    float logical_width;    /* 0 selects 1280 */
    float logical_height;   /* 0 selects 800 */
    /* The files the title's package build still waits for, with Check again
       and Open folder (#308); file_count 0 when it waits for none. */
    PlayerUiInputGuide input_guide;
    /* What the last pick of the game's own files left out (#4871), or NULL. */
    const char *input_note;
    NkHostKind host;        /* as PlayerUiLibraryModel.host */
    bool build_unavailable;
    /* The game has a compatibility record and its rating is Won't boot. An unrecorded game
       can show that tier from its status alone, which nobody has tried (#5355). */
    bool recorded_no_start;
    const char *device_result;
    const char *earlier_run;
    const char *document_name;
    bool vulkan_missing;    /* PlayerApp.vulkan_missing: the page says no game runs here yet */
} PlayerUiTitleModel;

typedef struct {
    const char *version_line;   /* "v0.0.1 (10-23-2026)" (player_ui_version_line) */
    const char *build_commit;   /* short source commit, or NULL / "" */
    const char *data_root_line; /* which data folder is in use (#1850), or NULL / "" */
    bool love_all;              /* the classic cheat code was found: About offers Love All */
    bool news_on;
    bool go_offline;            /* the news card says so and Refresh is off (#4959) */
    NkNewsState news_state;
    const NkNewsFeed *news_feed;
    const char *news_error;
    float logical_width;
    float logical_height;
} PlayerUiAboutModel;

enum {
    PLAYER_UI_ID_LIBRARY_EMPTY_ADD = 0x1001u,
    PLAYER_UI_ID_LIBRARY_ADD = 0x1002u,
    PLAYER_UI_ID_LIBRARY_PAGE_PREVIOUS = 0x1003u,
    PLAYER_UI_ID_LIBRARY_PAGE_NEXT = 0x1004u,
    PLAYER_UI_ID_LIBRARY_EMPTY_WIZARD = 0x1005u,
    PLAYER_UI_ID_LIBRARY_SORT = 0x1006u,
    PLAYER_UI_ID_LIBRARY_FIND = 0x1007u,          /* FIND in the heading */
    PLAYER_UI_ID_LIBRARY_FIND_DONE = 0x1008u,     /* the find box keyboard's Done */
    PLAYER_UI_ID_LIBRARY_FIND_CANCEL = 0x1009u,   /* and its Cancel */
    PLAYER_UI_ID_LIBRARY_VIEW = 0x100Au,
    PLAYER_UI_ID_LIBRARY_PLAY = 0x100Bu,
    PLAYER_UI_ID_LIBRARY_OPEN = 0x100Cu,
    PLAYER_UI_ID_LIBRARY_MENU = 0x100Du,
    PLAYER_UI_ID_LIBRARY_NOTICE = 0x100Fu,
    PLAYER_UI_ID_LIBRARY_FILTER = 0x100Eu,
    PLAYER_UI_ID_LIBRARY_SHOW = 0x1010u, /* + PlayerUiFilter */
    PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE = 0x1080u, /* + the key's place: UI_KEYBOARD_KEY_COUNT */
    PLAYER_UI_ID_BUILD_ACTION = 0x4001u,
    PLAYER_UI_ID_JOB_KEEP = 0x4002u,
    PLAYER_UI_ID_JOB_CANCEL = 0x4003u,
    PLAYER_UI_ID_BUILD_DETAILS = 0x4004u,
    PLAYER_UI_ID_PREREQ_ACCEPT = 0x4101u,
    PLAYER_UI_ID_PREREQ_CANCEL = 0x4102u,
    PLAYER_UI_ID_ERROR_RECOVER = 0x4201u,
    PLAYER_UI_ID_ERROR_RETRY = 0x4202u,
    PLAYER_UI_ID_ERROR_COPY = 0x4203u,
    PLAYER_UI_ID_ERROR_REPORT = 0x4204u,
    PLAYER_UI_ID_ERROR_REPORTS = 0x4205u,
    PLAYER_UI_ID_ERROR_ISSUE = 0x4206u,
    PLAYER_UI_ID_WIZARD_ACE = 0x430Bu,
    PLAYER_UI_ID_WIZARD_TEXT = 0x430Cu,
    PLAYER_UI_ID_LANGUAGE = 0x430Du,
    PLAYER_UI_ID_WIZARD_PRIMARY = 0x4301u,
    PLAYER_UI_ID_WIZARD_SECOND = 0x4302u,
    PLAYER_UI_ID_WIZARD_BACK = 0x4303u,
    PLAYER_UI_ID_WIZARD_CANCEL = 0x4304u,
    PLAYER_UI_ID_WIZARD_OPEN_FOLDER = 0x4309u,
    PLAYER_UI_ID_WIZARD_CHOOSE_FILES = 0x430Eu,
    PLAYER_UI_ID_LIBRARY_ITEM_BASE = 0x10000u,       /* + the title's index, up to NK_MAX_GAMES */
    PLAYER_UI_ID_TITLE_BACK = 0x2001u,
    PLAYER_UI_ID_TITLE_PRIMARY = 0x2002u,
    PLAYER_UI_ID_TITLE_SAVES = 0x2003u,              /* Saves (#1883) */
    PLAYER_UI_ID_TITLE_REMOVE = 0x2004u,
    PLAYER_UI_ID_TITLE_STALL_KEEP_WAITING = 0x2005u,
    PLAYER_UI_ID_TITLE_STALL_STOP_GAME = 0x2006u,
    PLAYER_UI_ID_TITLE_CHECK_AGAIN = 0x2007u,
    PLAYER_UI_ID_TITLE_OPEN_INPUT_FOLDER = 0x2008u,
    PLAYER_UI_ID_TITLE_REPORT = 0x2020u,
    PLAYER_UI_ID_TITLE_60FPS = 0x2009u,
    PLAYER_UI_ID_TITLE_ACE = 0x200Au,                /* Play mode */
    PLAYER_UI_ID_TITLE_TURN_ON_ACE = 0x2011u,
    PLAYER_UI_ID_TITLE_ACE_NOT_NOW = 0x2012u,
    PLAYER_UI_ID_TITLE_PLAY_OPTIONS = 0x200Bu,       /* the ENHANCEMENTS card's Enhanced options */
    PLAYER_UI_ID_TITLE_STEAM = 0x200Cu,              /* Add to Steam (#2152) */
    PLAYER_UI_ID_TITLE_RENDER_NOTICE_HIDE = 0x200Du, /* the render notice's Hide (#2151) */
    PLAYER_UI_ID_TITLE_FONT_NOTE_GET = 0x200Eu,      /* the font note's Get fonts from my PSP */
    PLAYER_UI_ID_TITLE_FONT_NOTE_HIDE = 0x200Fu,     /* the font note's Hide */
    PLAYER_UI_ID_TITLE_FONT_NOTE_CHOOSE = 0x2010u,   /* the font note's Choose font files, on a
                                                        device that is not a PC (#4034) */
    PLAYER_UI_ID_REMOVE_CANCEL = 0x4401u,
    PLAYER_UI_ID_REMOVE_CONFIRM = 0x4402u,
    PLAYER_UI_ID_REMOVE_SAVES = 0x4403u,
    PLAYER_UI_ID_REMOVE_DISC_COPY = 0x4404u,
    PLAYER_UI_ID_REMOVE_NO_BACKUP_BACK = 0x4405u,    /* the question when the saves could not be */
    PLAYER_UI_ID_REMOVE_NO_BACKUP_DELETE = 0x4406u,  /* backed up (#5807) */
    PLAYER_UI_ID_STOP_KEEP = 0x4411u,
    PLAYER_UI_ID_STOP_CONFIRM = 0x4412u,
    PLAYER_UI_ID_LEAVE_CANCEL = 0x4413u,
    PLAYER_UI_ID_LEAVE_FULL_SCREEN = 0x4414u,
    PLAYER_UI_ID_LEAVE_QUIT = 0x4415u,
    PLAYER_UI_ID_ADD_BUILD_CANCEL = 0x4416u,
    PLAYER_UI_ID_ADD_BUILD_ADD = 0x4417u,
    PLAYER_UI_ID_UPDATE_QUESTION_YES = 0x4418u,
    PLAYER_UI_ID_UPDATE_QUESTION_NO = 0x4419u,
    PLAYER_UI_ID_ONLINE_UPDATE_UPDATE = 0x441Au,
    PLAYER_UI_ID_ONLINE_UPDATE_PLAY = 0x441Bu,
    PLAYER_UI_ID_SAVES_BACK_UP = 0x4421u,
    PLAYER_UI_ID_SAVES_ADD = 0x4422u,
    PLAYER_UI_ID_SAVES_OPEN_FOLDER = 0x4423u,
    PLAYER_UI_ID_SAVES_BACK = 0x4424u,
    PLAYER_UI_ID_SAVES_CONFIRM = 0x4425u,
    PLAYER_UI_ID_SAVES_CANCEL = 0x4426u,
    PLAYER_UI_ID_SAVES_OLDER = 0x4427u,
    PLAYER_UI_ID_SAVES_NEWER = 0x4428u,
    PLAYER_UI_ID_SAVES_BRING_IN = 0x4429u,
    PLAYER_UI_ID_SAVES_COPY_OUT = 0x442Au,
    PLAYER_UI_ID_SAVES_RESTORE_BASE = 0x4430u,      /* + the backup's row */
    PLAYER_UI_ID_SAVES_ASIDE_BASE = 0x4438u,        /* + the refused save's row */
    PLAYER_UI_ID_STEAM_ADD = 0x4441u,
    PLAYER_UI_ID_STEAM_BACK = 0x4442u,
    PLAYER_UI_ID_STEAM_ACCOUNT_BASE = 0x4450u,      /* + the account's row, up to 16 */
    PLAYER_UI_ID_STEAM_FIND_ART = 0x4443u,
    PLAYER_UI_ID_STEAM_ART_BACK = 0x4490u,          /* Find artwork (#2810): Back or Cancel */
    PLAYER_UI_ID_STEAM_ART_TEXT = 0x4491u,
    PLAYER_UI_ID_STEAM_ART_USE_TITLE = 0x4492u,
    PLAYER_UI_ID_STEAM_ART_USE_DISC_ID = 0x4493u,
    PLAYER_UI_ID_STEAM_ART_SEARCH = 0x4494u,
    PLAYER_UI_ID_STEAM_ART_USE_PICTURE = 0x4495u,
    PLAYER_UI_ID_STEAM_ART_REPLACE = 0x4496u,
    PLAYER_UI_ID_STEAM_ART_KEEP = 0x4497u,
    PLAYER_UI_ID_STEAM_ART_KIND_BASE = 0x4498u,     /* + the kind's place, 5 */
    PLAYER_UI_ID_STEAM_ART_ROW_BASE = 0x44A0u,      /* + a game's or a picture's row */
    PLAYER_UI_ID_TITLE_ANDROID = 0x2024u,           /* Build for Android (#3956) */
    PLAYER_UI_ID_TITLE_ANDROID_FILE = 0x2025u,      /* Choose exported file (#4212) */
    PLAYER_UI_ID_TITLE_LEARN = 0x2028u,
    PLAYER_UI_ID_TITLE_RECORD = 0x2026u,            /* Record the next session (#4969) */
    PLAYER_UI_ID_TITLE_CHOOSE_INPUT = 0x2027u,      /* Choose files (#4871) */
    PLAYER_UI_ID_TITLE_PLAY_ONLINE = 0x2031u,       /* Play online (#5842) */
    PLAYER_UI_ID_TITLE_PLAY_INSTALLED = 0x2032u,
    PLAYER_UI_ID_TITLE_INBOX_REPLACE = 0x2030u,     /* the inbox notice's Replace and play (#4498) */
    PLAYER_UI_ID_GAME_PREVIOUS = 0x204du,
    PLAYER_UI_ID_GAME_GO_BACK = 0x204eu,
    PLAYER_UI_ID_GAME_OPTIONS = 0x2040u,
    PLAYER_UI_ID_GAME_DISC = 0x204cu,
    PLAYER_UI_ID_GAME_DETAILS = 0x2041u,
    PLAYER_UI_ID_GAME_COPY = 0x2042u,
    PLAYER_UI_ID_GAME_PICTURES = 0x2043u,
    PLAYER_UI_ID_GAME_ACHIEVEMENTS = 0x2044u,
    PLAYER_UI_ID_GAME_CONTROLS = 0x2045u,
    PLAYER_UI_ID_GAME_MUSIC = 0x2046u,
    PLAYER_UI_ID_GAME_NEXT = 0x2047u,
    PLAYER_UI_ID_DEVICE_ANDROID = 0x2048u,
    PLAYER_UI_ID_DEVICE_REMEMBER = 0x2049u,
    PLAYER_UI_ID_DEVICE_CONTINUE = 0x204au,
    PLAYER_UI_ID_DEVICE_SHOW = 0x204bu,
    PLAYER_UI_ID_GAME_HASH = 0x204fu,
    PLAYER_UI_ID_GAME_RESET_TIME = 0x2050u,
    PLAYER_UI_ID_ANDROID_CHOOSE = 0x4481u,
    PLAYER_UI_ID_ANDROID_BUILD = 0x4482u,
    PLAYER_UI_ID_ANDROID_BACK = 0x4483u,
    PLAYER_UI_ID_ANDROID_STOP = 0x4484u,
    PLAYER_UI_ID_ANDROID_OPEN_FOLDER = 0x4485u,
    PLAYER_UI_ID_ANDROID_CHECK_AGAIN = 0x4486u,
    PLAYER_UI_ID_ANDROID_MORE = 0x4487u,            /* Show more: the export's folder */
    PLAYER_UI_ID_TITLE_CHEATS = 0x2023u,            /* Cheats (#2639) */
    PLAYER_UI_ID_CHEATS_SWITCH = 0x4461u,           /* the panel's Cheats: On / Off */
    PLAYER_UI_ID_CHEATS_BACK = 0x4462u,
    PLAYER_UI_ID_CHEATS_SEARCH = 0x4463u,
    PLAYER_UI_ID_CHEATS_ALL_OFF = 0x4464u,
    PLAYER_UI_ID_CHEATS_CLEAR = 0x4465u,
    PLAYER_UI_ID_CHEATS_ROW_BASE = 0x12000u,       /* + file index */
    PLAYER_UI_ID_CHEATS_INFO_BASE = 0x11000u,
    PLAYER_UI_ID_TAB_LIBRARY = 0x0F01u,
    PLAYER_UI_ID_TAB_ABOUT = 0x0F02u,
    PLAYER_UI_ID_TAB_SETTINGS = 0x0F03u,
    PLAYER_UI_ID_QUIT_LAYER = 0x0F04u,
    PLAYER_UI_ID_QUIT_NOTICE = 0x0F05u,
    PLAYER_UI_ID_QUIT_TEXT = 0x0F06u,
    PLAYER_UI_ID_BUILD_RING = 0x0F07u,
    PLAYER_UI_ID_ABOUT_NOTICES = 0x3001u,
    PLAYER_UI_ID_ABOUT_LOVE_ALL = 0x3002u,         /* About's Love All, once the code is found */
    PLAYER_UI_ID_LOVE_ALL_BACK = 0x3003u,          /* Love All's Back */
    PLAYER_UI_ID_ABOUT_NEWS_REFRESH = 0x3004u,
    PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE = 0x3005u,    /* + the visible item's index (0 to 2) */
    PLAYER_UI_ID_ABOUT_BACK = 0x3009u,
    PLAYER_UI_ID_SETTINGS_LAUNCHER_THEME = 0x4512u, /* Accessibility: the launcher theme */
    PLAYER_UI_ID_SETTINGS_ICON_SIZE = 0x45F6u,
    PLAYER_UI_ID_DISC_PRIMARY = 0x4801u,
    PLAYER_UI_ID_DISC_SECOND = 0x4802u,
    PLAYER_UI_ID_DISC_OPEN_FOLDER = 0x4803u,
    PLAYER_UI_ID_DISC_CHOOSE_FILES = 0x4805u,
    PLAYER_UI_ID_IMPORT_CANCEL = 0x4804u,            /* Cancel copying, on every page (#4917) */
    PLAYER_UI_ID_DISC_VERIFY_BASE = 0x4900u,         /* reserved: disc verification's controls */
    PLAYER_UI_ID_SETTINGS_SECTION = 0x4740u,
    PLAYER_UI_ID_SETTINGS_DISPLAY = 0x4750u,
    PLAYER_UI_ID_SETTINGS_ENHANCED = 0x4751u,
    PLAYER_UI_ID_SETTINGS_SECTIONS = 0x4752u,
    PLAYER_UI_ID_SETTINGS_SEARCH = 0x4753u,
    PLAYER_UI_ID_SETTINGS_RESULTS = 0x4754u,
    PLAYER_UI_ID_SETTINGS_RESOLUTION = 0x4501u,
    PLAYER_UI_ID_SETTINGS_PACING = 0x4502u,           /* Frame pacing, on Enhanced's Motion tab */
    PLAYER_UI_ID_SETTINGS_VSYNC = 0x4503u,
    PLAYER_UI_ID_SETTINGS_FULLSCREEN = 0x4504u,
    PLAYER_UI_ID_SETTINGS_SCALING = 0x4505u,
    PLAYER_UI_ID_SETTINGS_VOLUME_DOWN = 0x4506u,
    PLAYER_UI_ID_SETTINGS_VOLUME_UP = 0x4507u,
    PLAYER_UI_ID_SETTINGS_UI_SOUNDS = 0x4508u,
    PLAYER_UI_ID_SETTINGS_REDUCE_MOTION = 0x4509u,
    PLAYER_UI_ID_SETTINGS_LAUNCHER_FULLSCREEN = 0x450Au,
    PLAYER_UI_ID_SETTINGS_CONTROLLER = 0x450Bu,
    PLAYER_UI_ID_SETTINGS_DONE = 0x450Cu,
    PLAYER_UI_ID_SETTINGS_ONLINE = 0x450Du,
    PLAYER_UI_ID_SETTINGS_NOTICES = 0x450Eu,
    PLAYER_UI_ID_SETTINGS_REMOVE_TOOLS = 0x450Fu,
    PLAYER_UI_ID_SETTINGS_PRESET = 0x4510u,           /* Enhanced's first row: global preset */
    PLAYER_UI_ID_SETTINGS_NEWS = 0x4513u,
    PLAYER_UI_ID_SETTINGS_REPORTS = 0x4514u,
    PLAYER_UI_ID_SETTINGS_DEVELOPER = 0x4515u,
    PLAYER_UI_ID_SETTINGS_DEVELOPER_LOG = 0x4516u,
    PLAYER_UI_ID_SETTINGS_BACK = 0x4517u,
    PLAYER_UI_ID_SETTINGS_LICENSE_TEXTS = 0x4518u,
    PLAYER_UI_ID_SETTINGS_CONFIRM_REMOVE = 0x4519u,  /* the build tools' and the fonts' */
    PLAYER_UI_ID_SETTINGS_BUILD_CACHE = 0x451Au,
    PLAYER_UI_ID_SETTINGS_SHARE_LIBRARIES = 0x451Bu,
    PLAYER_UI_ID_SETTINGS_CLEAR_LIBRARIES = 0x451Cu,
    PLAYER_UI_ID_SETTINGS_MOVING_ICONS = 0x45F7u,
    PLAYER_UI_ID_SETTINGS_FONTS = 0x451Du,
    PLAYER_UI_ID_SETTINGS_IMPORT_FONTS = 0x451Eu,
    PLAYER_UI_ID_SETTINGS_REMOVE_FONTS = 0x451Fu,
    PLAYER_UI_ID_SETTINGS_UPDATES = 0x4520u,          /* the Updates row's button */
    PLAYER_UI_ID_UPDATE_CHECK = 0x4521u,
    PLAYER_UI_ID_UPDATE_AT_START = 0x4522u,
    PLAYER_UI_ID_UPDATE_DOWNLOAD = 0x4523u,
    PLAYER_UI_ID_UPDATE_CANCEL = 0x4524u,
    PLAYER_UI_ID_UPDATE_INSTALL = 0x4525u,
    PLAYER_UI_ID_UPDATE_FOLDER = 0x4526u,
    PLAYER_UI_ID_UPDATE_PAGE = 0x4527u,
    PLAYER_UI_ID_UPDATE_DOWNLOAD_ANYWAY = 0x4536u,    /* the charge question's Download (#5103) */
    PLAYER_UI_ID_LIBRARY_UPDATE_NOTICE = 0x4528u,     /* "Version 0.1.1 is out" on the library */
    PLAYER_UI_ID_LIBRARY_REBUILD_ALL = 0x4530u,       /* the older-build banner's Rebuild all */
    PLAYER_UI_ID_LIBRARY_REBUILD_HIDE = 0x4531u,      /* the older-build banner's Hide */
    PLAYER_UI_ID_REBUILD_PRIMARY = 0x4532u,           /* Rebuild all / Rebuild now */
    PLAYER_UI_ID_REBUILD_OTHERS = 0x4534u,
    PLAYER_UI_ID_REBUILD_SECOND = 0x4533u,            /* Later / Play anyway */
    PLAYER_UI_ID_TITLE_REBUILD = 0x2021u,             /* the title page's Rebuild */
    PLAYER_UI_ID_TITLE_QUEUE = 0x2022u,               /* Add to / Remove from queue */
    PLAYER_UI_ID_LIBRARY_QUEUE = 0x4A01u,             /* the queue line's Queue */
    PLAYER_UI_ID_QUEUE_BACK = 0x4A02u,
    PLAYER_UI_ID_QUEUE_PAUSE = 0x4A03u,               /* one button: Pause, or Resume */
    PLAYER_UI_ID_QUEUE_PAGE_BACK = 0x4A04u,
    PLAYER_UI_ID_QUEUE_PAGE_NEXT = 0x4A05u,
    PLAYER_UI_ID_QUEUE_UP_BASE = 0x4A10u,             /* + the row on this page */
    PLAYER_UI_ID_QUEUE_DOWN_BASE = 0x4A20u,           /* + the row on this page */
    PLAYER_UI_ID_QUEUE_REMOVE_BASE = 0x4A30u,         /* + the row on this page */
    PLAYER_UI_ID_SETTINGS_FACTORY_RESET = 0x4529u,    /* Settings: opens the check */
    PLAYER_UI_ID_SETTINGS_CONFIRM_RESET = 0x452Au,    /* the check's Reset and keep a backup */
    PLAYER_UI_ID_SETTINGS_PSP_FONTS = 0x452Bu,        /* Settings > PSP fonts: from a PSP */
    PLAYER_UI_ID_SETTINGS_ACCESSIBILITY = 0x452Cu,    /* Settings: opens Accessibility */
    PLAYER_UI_ID_SETTINGS_INTERFACE_SIZE = 0x452Du,
    PLAYER_UI_ID_SETTINGS_HIGH_CONTRAST = 0x452Eu,
    PLAYER_UI_ID_SETTINGS_TEXT_SIZE = 0x452Fu,
    PLAYER_UI_ID_SETTINGS_ACE = 0x4540u,              /* retired: the GAME card's old switch */
    PLAYER_UI_ID_SETTINGS_ACE_OPEN = 0x4541u,         /* the GAME card's row that opens Enhanced */
    PLAYER_UI_ID_SETTINGS_ACE_MODE = 0x4542u,         /* the Enhanced page's play mode row */
    /* The part rows (PlayerEnhancedPart), PLAYER_UI_ENHANCED_ROWS of them, take their ids from
       PLAYER_UI_ID_ENHANCED_PART(part), whichever tab shows them: parts 0 to 12 at 0x4543 to
       0x454F (the range ends before 0x4550), parts 13 and on at 0x4680 to 0x469F (room for
       PLAYER_UI_ENHANCED_MORE_IDS, 32 parts), so adding a part moves no other part's id. A
       row's values are pointer targets with ids of the settings screen's own
       (scr_settings.c). */
    PLAYER_UI_ID_SETTINGS_ENHANCED_PART = 0x4543u,
    PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE = 0x4680u,
    PLAYER_UI_ID_SETTINGS_PROBLEM_REPORT = 0x4550u,   /* Settings: opens the Problem report page */
    PLAYER_UI_ID_REPORT_CREATE = 0x4551u,
    PLAYER_UI_ID_REPORT_FOLDER = 0x4552u,
    PLAYER_UI_ID_REPORT_NEXT = 0x45E0u,               /* Problem report: the next game's report */
    PLAYER_UI_ID_SETTINGS_OPEN_DATA_FOLDER = 0x4553u, /* Settings: shows the data folder */
    PLAYER_UI_ID_SETTINGS_OPEN_LOGS = 0x4554u,        /* Settings: shows the logs folder */
    PLAYER_UI_ID_SETTINGS_BUILD_SPEED = 0x4555u,      /* Build tools and cache: Build speed */
    PLAYER_UI_ID_SETTINGS_DISCORD = 0x4556u,          /* Settings > Online: Discord status */
    PLAYER_UI_ID_SETTINGS_LAUNCHER_MUSIC = 0x4557u,   /* Settings: launcher music on or off */
    PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_DOWN = 0x4558u,
    PLAYER_UI_ID_SETTINGS_MUSIC_VOLUME_UP = 0x4559u,
    PLAYER_UI_ID_SETTINGS_GAME_MUSIC = 0x455Eu,       /* Settings: a game's own clip on its page */
    PLAYER_UI_ID_SETTINGS_TEXPACK_CHOOSE = 0x455Au,   /* a title's Enhanced page: Texture pack folder */
    PLAYER_UI_ID_SETTINGS_TEXPACK_REMOVE = 0x455Bu,   /* a title's Enhanced page: Remove texture pack */
    PLAYER_UI_ID_SETTINGS_TITLE_RENDER_SCALE = 0x4535u, /* a title's Enhanced page: Render scale */
    PLAYER_UI_ID_SETTINGS_TEXPACK_ZIP = 0x4713u, /* a title's Enhanced page: Add a texture pack (.zip) */
    PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS = 0x455Cu,    /* Settings > Online: RA opt-in */
    PLAYER_UI_ID_SETTINGS_ACHIEVEMENTS_ACCOUNT = 0x455Du,
    PLAYER_UI_ID_ACHIEVEMENTS_NOT_NOW = 0x455Fu,      /* RA's card: NOT NOW */
    PLAYER_UI_ID_NICKNAME_SAVE = 0x4560u,             /* the nickname editor's Save */
    PLAYER_UI_ID_NICKNAME_SKIP = 0x4561u,             /* its Skip (first launch) or Cancel */
    PLAYER_UI_ID_SETTINGS_NICKNAME = 0x4562u,         /* Settings: opens the nickname editor */
    PLAYER_UI_ID_SETTINGS_COVER_ART = 0x4563u,        /* Settings > Online: Download cover art */
    PLAYER_UI_ID_SETTINGS_REFRESH_COVER_ART = 0x4564u,/* Settings > Build cache: Refresh cover art */
    PLAYER_UI_ID_SETTINGS_CHEATS = 0x4565u,           /* Settings > Online: Cheats */
    PLAYER_UI_ID_SETTINGS_STEAM_ART = 0x45D0u,        /* Settings > Online: Steam artwork */
    PLAYER_UI_ID_STEAM_ART_KEY = 0x45D1u,             /* its page: API key */
    PLAYER_UI_ID_STEAM_ART_TURN_ON = 0x45D2u,
    PLAYER_UI_ID_STEAM_ART_NOT_NOW = 0x45D3u,         /* Not now, or Back once it is on */
    PLAYER_UI_ID_STEAM_ART_TURN_OFF = 0x45D4u,
    PLAYER_UI_ID_STEAM_ART_REMOVE_KEY = 0x45D5u,
    PLAYER_UI_ID_STEAM_ART_CONSENT_TEXT = 0x45D6u,    /* its scrolling text */
    PLAYER_UI_ID_SETTINGS_CONSOLE_ID = 0x4566u,       /* Online play: New console ID */
    PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PORT = 0x4567u, /* Online play: Port offset (advanced) */
    PLAYER_UI_ID_ONLINE_PLAY_TURN_ON = 0x4568u,       /* the Online play card's TURN ON */
    PLAYER_UI_ID_ONLINE_PLAY_NOT_NOW = 0x4569u,       /* its NOT NOW */
    PLAYER_UI_ID_ONLINE_PLAY_CHANGE_SERVER = 0x456Au, /* its CHANGE SERVER */
    PLAYER_UI_ID_ONLINE_PLAY_REFRESH = 0x456Bu,       /* the picker's Refresh list */
    PLAYER_UI_ID_SETTINGS_ONLINE_PLAY = 0x456Cu,      /* Settings > Online: opens Online play */
    PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_TOGGLE = 0x456Du, /* Online play: On / Off switch */
    PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_PRESET = 0x456Eu, /* Online play: Server, opens the picker */
    PLAYER_UI_ID_SETTINGS_ONLINE_PLAY_SERVER = 0x456Fu, /* the picker: Other server (editor) */
    PLAYER_UI_ID_NICKNAME_KEY_BASE = 0x4570u,         /* + its keyboard key's place */
    PLAYER_UI_ID_ACHIEVEMENTS_USERNAME = 0x45B0u,     /* RA's sign-in form: Username */
    PLAYER_UI_ID_ACHIEVEMENTS_PASSWORD = 0x45B1u,     /* its Password */
    PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN = 0x45B2u,      /* its SIGN IN */
    PLAYER_UI_ID_ACHIEVEMENTS_SIGN_IN_CANCEL = 0x45B3u, /* its CANCEL */
    PLAYER_UI_ID_ACHIEVEMENTS_CONSENT_TEXT = 0x45B4u, /* RA's consent card: its scrolling text */
    PLAYER_UI_ID_ACHIEVEMENTS_AGREE = 0x45B5u,        /* RA's card: AGREE AND TURN ON */
    PLAYER_UI_ID_ONLINE_PLAY_CONSENT_TEXT = 0x45C0u,  /* Online and Local play's scrolling text */
    PLAYER_UI_ID_SETTINGS_CHEAT_DB = 0x45B6u,
    PLAYER_UI_ID_CHEAT_DB_DOWNLOAD = 0x45B7u,
    PLAYER_UI_ID_CHEAT_DB_IMPORT = 0x45B8u,
    PLAYER_UI_ID_CHEAT_DB_CONFIRM = 0x45B9u,
    PLAYER_UI_ID_SETTINGS_HELP = 0x45C8u,             /* the row's sentence above the prompts; not focusable */
    PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_DOWN = 0x45BAu,
    PLAYER_UI_ID_SETTINGS_SAVE_BACKUPS_UP = 0x45BBu,
    PLAYER_UI_ID_SETTINGS_PAUSE_IN_BACKGROUND = 0x45C9u,
    PLAYER_UI_ID_SETTINGS_GPU_KILL_VARIANTS = 0x45CAu,
    PLAYER_UI_ID_SETTINGS_GPU_PREWARM = 0x45CBu,
    PLAYER_UI_ID_SETTINGS_GPU_STARTUP_CHECK = 0x45CCu,
    PLAYER_UI_ID_SETTINGS_IMPORT_DISC_FONTS = 0x45BCu,
    PLAYER_UI_ID_SETTINGS_FONT_DETAILS = 0x45BDu,
    PLAYER_UI_ID_SETTINGS_DOC_LICENSE = 0x45BEu,      /* notices: open bundled LICENSE (#4642) */
    PLAYER_UI_ID_SETTINGS_DOC_NOTICE = 0x45BFu,       /* notices: open bundled NOTICE.md */
    PLAYER_UI_ID_SETTINGS_DOC_CREDITS = 0x45C1u,      /* notices: open bundled CREDITS.md */
    PLAYER_UI_ID_ACHIEVEMENTS_STAY = 0x45C5u,         /* RA's sign-out question: STAY SIGNED IN */
    PLAYER_UI_ID_ACHIEVEMENTS_SIGN_OUT = 0x45C6u,     /* its SIGN OUT */
    PLAYER_UI_ID_SETTINGS_ONLINE_CHECK = 0x45C2u,     /* Online and developer: the last row */
    PLAYER_UI_ID_ONLINE_CHECK_START = 0x45C3u,        /* its page: CHECK NOW, or CANCEL */
    PLAYER_UI_ID_SETTINGS_CROSS_PLAY = 0x45C4u,       /* Settings > Online: Play with PSP and PPSSPP players */
    PLAYER_UI_ID_SETTINGS_GO_OFFLINE = 0x45E4u,       /* Settings > Online: Go offline (#4959) */
    PLAYER_UI_ID_SETTINGS_BUILD_WHEN_ADDED = 0x45E5u, /* Build tools and cache: Build games when added */
    PLAYER_UI_ID_SETTINGS_MOVE_SHOW = 0x45F0u,
    PLAYER_UI_ID_SETTINGS_MOVE_NEXT = 0x45F1u,
    PLAYER_UI_ID_SETTINGS_MOVE_USE = 0x45F2u,
    PLAYER_UI_ID_SETTINGS_MOVE_REMOVE = 0x45F3u,
    PLAYER_UI_ID_SETTINGS_MOVE_RESTART = 0x45F4u,
    PLAYER_UI_ID_SETTINGS_MOVE_CONFIRM = 0x45F5u,
    PLAYER_UI_ID_SETTINGS_PERFORMANCE = 0x45E2u,      /* Settings: opens Performance mode */
    PLAYER_UI_ID_SETTINGS_PERFORMANCE_TOGGLE = 0x45E3u, /* that page's switch */
    PLAYER_UI_ID_REPORT_COPY = 0x45D8u,               /* Problem report on Android: Copy details */
    PLAYER_UI_ID_SETTINGS_FACTORY_DELETE = 0x45E8u,   /* the check's Reset and delete everything */
    PLAYER_UI_ID_SETTINGS_DELETE_EXTRA = 0x45E9u,     /* the second question's box */
    PLAYER_UI_ID_SETTINGS_CONFIRM_DELETE = 0x45EAu,   /* the second question's Delete everything */
    PLAYER_UI_ID_CONTROLLER_BUTTON_BASE = 0x4600u,   /* + the control, 0-18 */
    PLAYER_UI_ID_CONTROLLER_DEADZONE_DOWN = 0x4621u,
    PLAYER_UI_ID_CONTROLLER_DEADZONE_UP = 0x4622u,
    PLAYER_UI_ID_CONTROLLER_TRIGGER_DOWN = 0x4623u,
    PLAYER_UI_ID_CONTROLLER_TRIGGER_UP = 0x4624u,
    PLAYER_UI_ID_CONTROLLER_CALIBRATE = 0x4625u,
    PLAYER_UI_ID_CONTROLLER_STICK = 0x4626u,         /* LEFT STICK / RIGHT STICK */
    PLAYER_UI_ID_CONTROLLER_RESET = 0x4627u,
    PLAYER_UI_ID_CONTROLLER_BACK = 0x4628u,
    PLAYER_UI_ID_CONTROLLER_SCOPE = 0x4629u,
    PLAYER_UI_ID_CONTROLLER_CALIBRATION_PRIMARY = 0x462Au,
    PLAYER_UI_ID_CONTROLLER_CALIBRATION_CANCEL = 0x462Bu,
    PLAYER_UI_ID_CONTROLLER_SHOW_PAD = 0x462Cu,
    PLAYER_UI_ID_CONTROLLER_SHOW_KEYBOARD = 0x462Du,
    PLAYER_UI_ID_CONTROLLER_AIM_OPEN = 0x462Eu,      /* the keyboard keys' MOUSE AIM button (#1791) */
    PLAYER_UI_ID_CONTROLLER_AIM_TOGGLE = 0x462Fu,    /* the aiming page's controls, 0x462F to 0x4636 */
    PLAYER_UI_ID_CONTROLLER_AIM_SPEED_DOWN = 0x4630u,
    PLAYER_UI_ID_CONTROLLER_AIM_SPEED_UP = 0x4631u,
    PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_DOWN = 0x4632u,
    PLAYER_UI_ID_CONTROLLER_AIM_SMOOTHING_UP = 0x4633u,
    PLAYER_UI_ID_CONTROLLER_AIM_INVERT_X = 0x4634u,
    PLAYER_UI_ID_CONTROLLER_AIM_INVERT_Y = 0x4635u,
    PLAYER_UI_ID_CONTROLLER_AIM_DONE = 0x4636u,
    PLAYER_UI_ID_CONTROLLER_TOUCH_PAD = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x34u),
    PLAYER_UI_ID_CONTROLLER_LAYOUT = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x36u),
    PLAYER_UI_ID_CONTROLLER_NEXT = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x37u),
    PLAYER_UI_ID_CONTROLLER_CONFIRM = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x3Au),
    PLAYER_UI_ID_CONTROLLER_SETUP = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x3Bu),
    PLAYER_UI_ID_CONTROLLER_SETUP_SKIP = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x3Cu),
    PLAYER_UI_ID_CONTROLLER_SETUP_CANCEL = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x3Du),
    PLAYER_UI_ID_CONTROLLER_OTHER_MAPPING = NK_UI_ID(NK_UI_ID_SCREEN_CONTROLS, 0x35u),
    PLAYER_UI_ID_CONTROLLER_GLYPH_BASE = 0x4640u,    /* + the control, 0-18; not focusable */
    PLAYER_UI_ID_CONTROLLER_SECOND_OPEN = 0x4660u,   /* the controller buttons' SECOND STICK (#1791) */
    PLAYER_UI_ID_CONTROLLER_SECOND_BUTTONS = 0x4661u, /* + a direction * 2, + 0 previous, 1 next */
    PLAYER_UI_ID_CONTROLLER_SECOND_DEADZONE_DOWN = 0x4669u,
    PLAYER_UI_ID_CONTROLLER_SECOND_DEADZONE_UP = 0x466Au,
    PLAYER_UI_ID_CONTROLLER_SECOND_PRESS_DOWN = 0x466Bu,
    PLAYER_UI_ID_CONTROLLER_SECOND_PRESS_UP = 0x466Cu,
    PLAYER_UI_ID_CONTROLLER_SECOND_DONE = 0x466Du,
    PLAYER_UI_ID_CONTROLLER_AIM_TARGET = 0x466Eu,    /* the aiming page's last row: what the mouse does */
    PLAYER_UI_ID_CONTROLLER_AIM_BUTTONS = 0x466Fu,   /* and, for buttons, which */
    PLAYER_UI_ID_DEVELOPER_LOG_COPY = 0x4701u,
    PLAYER_UI_ID_DEVELOPER_LOG_SAVE = 0x4702u,
    PLAYER_UI_ID_DEVELOPER_LOG_CLOSE = 0x4703u,
    PLAYER_UI_ID_DEVELOPER_LOG_INSPECT = 0x4704u,
    PLAYER_UI_ID_SETTINGS_LOCAL_PLAY_TOGGLE = 0x4710u, /* Online play page: Local play switch */
    PLAYER_UI_ID_LOCAL_PLAY_HOST_HERE = 0x4711u,       /* the Local play card's HOST HERE */
    PLAYER_UI_ID_LOCAL_PLAY_JOIN = 0x4712u,            /* its JOIN ANOTHER DEVICE */
    PLAYER_UI_ID_ROOM_DETAILS = 0x4714u,
    PLAYER_UI_ID_DISCOVER = 0x4715u,
    PLAYER_UI_ID_ROOM_FIRST = 0x4720u,
    PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE = 0x4B00u    /* + the picker's row */
};

/* The shared id families (nk_ui.h's id scheme): each holds every id made from it. */
#define PLAYER_UI_ID_LIBRARY_SHOW_SPAN 4u /* PlayerUiFilter */
#define PLAYER_UI_ID_LIBRARY_FIND_KEY_BASE_SPAN 0x40u  /* UI_KEYBOARD_KEY_COUNT */
#define PLAYER_UI_ID_SAVES_RESTORE_BASE_SPAN 0x08u     /* a page of backups */
#define PLAYER_UI_ID_SAVES_ASIDE_BASE_SPAN 0x04u       /* PLAYER_UI_SAVES_UNIT_CAP */
#define PLAYER_UI_ID_STEAM_ACCOUNT_BASE_SPAN 0x10u     /* NK_STEAM_ACCOUNT_CAP */
#define PLAYER_UI_ID_STEAM_ART_KIND_BASE_SPAN 0x08u    /* PLAYER_UI_STEAM_ART_KINDS */
#define PLAYER_UI_ID_STEAM_ART_ROW_BASE_SPAN 0x10u     /* NK_STEAM_ART_PICTURES_MAX */
#define PLAYER_UI_ID_CHEATS_ROW_BASE_SPAN 0x1000u      /* NK_CHEATS_MAX_CHEATS */
#define PLAYER_UI_ID_CHEATS_INFO_BASE_SPAN 0x1000u
#define PLAYER_UI_ID_QUEUE_UP_BASE_SPAN 0x10u          /* a page of the build queue */
#define PLAYER_UI_ID_QUEUE_DOWN_BASE_SPAN 0x10u
#define PLAYER_UI_ID_QUEUE_REMOVE_BASE_SPAN 0x10u
#define PLAYER_UI_ID_ABOUT_NEWS_LINK_BASE_SPAN 3u /* visible news items */
#define PLAYER_UI_ID_CONTROLLER_BUTTON_BASE_SPAN 0x20u  /* PLAYER_UI_CONTROLLER_CONTROLS */
#define PLAYER_UI_ID_CONTROLLER_GLYPH_BASE_SPAN 0x20u
#define PLAYER_UI_ID_CONTROLLER_SECOND_BUTTONS_SPAN 0x08u  /* two arrows for each direction */
#define PLAYER_UI_ID_ROOM_FIRST_SPAN 0x08u            /* NkLanDiscovery.rooms */
#define PLAYER_UI_ID_LIBRARY_ITEM_BASE_SPAN 0x1000u    /* NK_MAX_GAMES */
#define PLAYER_UI_ID_DISC_VERIFY_BASE_SPAN 0x100u      /* progress, cancel, results */
#define PLAYER_UI_ID_NICKNAME_KEY_BASE_SPAN 0x40u     /* UI_KEYBOARD_KEY_COUNT */
#define PLAYER_UI_ID_ONLINE_PLAY_SERVER_BASE_SPAN 0x60u /* PLAYER_UI_ONLINE_PLAY_SERVERS_MAX */
#define PLAYER_UI_ID_ROOM_FIRST_SPAN 0x08u             /* NkLanDiscovery's rooms */
/* The most rows the Online play picker shows: the shipped servers and the list's. */
#define PLAYER_UI_ONLINE_PLAY_SERVERS_MAX 80u

/* Disc verification's controls and lines, in PLAYER_UI_ID_DISC_VERIFY_BASE's family. */
#define PLAYER_UI_ID_DISC_VERIFY_CANCEL ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x01u))
#define PLAYER_UI_ID_DISC_VERIFY_HIDE ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x02u))
#define PLAYER_UI_ID_DISC_LIST_IMPORT ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x03u))
#define PLAYER_UI_ID_DISC_LIST_RESET ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x04u))
#define PLAYER_UI_ID_DISC_VERIFY_TITLE_NOTE ((NkUiId)(PLAYER_UI_ID_DISC_VERIFY_BASE + 0x10u))

#define PLAYER_UI_ID_CONTROLLER_BUTTON(control) \
    ((NkUiId)(PLAYER_UI_ID_CONTROLLER_BUTTON_BASE + (uint32_t)(control)))
#define PLAYER_UI_ID_CONTROLLER_GLYPH(control) \
    ((NkUiId)(PLAYER_UI_ID_CONTROLLER_GLYPH_BASE + (uint32_t)(control)))

#define PLAYER_UI_ID_LIBRARY_ITEM(index) \
    ((NkUiId)(PLAYER_UI_ID_LIBRARY_ITEM_BASE + (uint32_t)(index)))

/* Settings > Enhanced's part rows: the first PLAYER_UI_ENHANCED_FIRST_IDS parts in the first
   range, the rest in the second (player_ui_nk.c checks that both hold every row). */
#define PLAYER_UI_ENHANCED_FIRST_IDS 13u
#define PLAYER_UI_ENHANCED_MORE_IDS 32u
#define PLAYER_UI_ID_SETTINGS_SECTION_SPAN 8u
#define PLAYER_UI_ID_SETTINGS_ENHANCED_PART_SPAN PLAYER_UI_ENHANCED_FIRST_IDS
#define PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE_SPAN PLAYER_UI_ENHANCED_MORE_IDS
#define PLAYER_UI_ID_ENHANCED_PART(part)                                                     \
    ((NkUiId)((uint32_t)(part) < PLAYER_UI_ENHANCED_FIRST_IDS                                  \
                  ? PLAYER_UI_ID_SETTINGS_ENHANCED_PART + (uint32_t)(part)                     \
                  : PLAYER_UI_ID_SETTINGS_ENHANCED_PART_MORE +                                 \
                        ((uint32_t)(part) - PLAYER_UI_ENHANCED_FIRST_IDS)))
/* Settings > Enhanced's detail panel and the column inside it that scrolls (scr_settings.c).
   Neither is a focus stop; they are named here so that a test finds them in a frame's draw
   list and scroll state. */
#define PLAYER_UI_ID_ENHANCED_DETAIL NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000B00u)
#define PLAYER_UI_ID_ENHANCED_DETAIL_BODY NK_UI_ID(NK_UI_ID_SCREEN_SETTINGS, 0x000B01u)

NkUiRouter *nk_ui_router_create(void);
void nk_ui_router_destroy(NkUiRouter *router);
bool nk_ui_router_replace(NkUiRouter *router, PlayerUiRoute route);
bool nk_ui_router_push(NkUiRouter *router, PlayerUiRoute route);
/* As push, for a page that the launcher opens by itself: neither opening it nor going back from
   it is the player's move (nk_ui_router_generation). */
bool nk_ui_router_push_by_launcher(NkUiRouter *router, PlayerUiRoute route);
bool nk_ui_router_pop(NkUiRouter *router);
bool nk_ui_router_handle_event(NkUiRouter *router, const NkUiEvent *event);
PlayerUiRoute nk_ui_router_current(const NkUiRouter *router);
size_t nk_ui_router_depth(const NkUiRouter *router);
/* Moves when the player goes to another page (replace to another route, push, pop): a reply to a
   file picker is used only if it has not moved since the picker was asked for (#5909). A question
   (nk_ui_route_is_question) and a page the launcher opened do not move it, in or out. */
unsigned nk_ui_router_generation(const NkUiRouter *router);
/* A question that lies over the page it is asked on, such as "Rebuild your games?". */
bool nk_ui_route_is_question(PlayerUiRoute route);
void nk_ui_router_set_focus(NkUiRouter *router, NkUiId id);
NkUiId nk_ui_router_take_focus_restore(NkUiRouter *router);

/* Page keys and Performance mode use the same number of rows and
   columns as the visible shelf. Find also reserves its keyboard. */
size_t player_ui_library_page_size_finding(float logical_width, float logical_height,
                                           size_t *columns_out);
size_t player_ui_library_page_size(float logical_width, float logical_height,
                                   size_t *columns_out);
/* The same with `demo_count` demos under TEST THIS DEVICE, whose rows take their
   height from the grid's. */
size_t player_ui_library_page_size_with_demos(float logical_width, float logical_height,
                                              size_t demo_count, size_t *columns_out);
bool player_ui_launcher_fullscreen_choice(int w, int h, bool compact);
/* Returns the display scale in percent for Accessibility. */
int player_ui_fit_viewport(NkUiViewport *viewport, bool compact);
bool player_ui_compact(int form, float width_dp, float height_dp);

/* Any of those at a text scale (nk_ui_text_scale_for_viewport): the functions
   above are 1, the design text size. A larger text size widens the narrowest
   card and makes cards, the heading row and TEST THIS DEVICE taller, so a page
   holds fewer cards. `finding` is the find box's page; it ignores demo_count. */
void player_ui_library_window(NkUi *ui, PlayerUiLibraryModel *model, bool jump);
size_t player_ui_library_grid_size(float width, float height, bool finding, size_t demos,
                                   float text_scale, bool compact, size_t *columns, float *card_height);
size_t player_ui_library_page_size_at(float logical_width, float logical_height,
                                      float text_scale, bool finding, size_t demo_count,
                                      size_t *columns_out);
#define PLAYER_UI_NAKAGAWA_PLAYERS_MIN 10u
/* How many titles are demos (PlayerUiTitle.is_demo). */
size_t player_ui_library_demo_count(const PlayerUiTitle *titles, size_t count);
/* The grid of the user's games, as the model orders it: how many it holds, the
   title at a position, and the position of a title. A position or index with
   no match gives model->title_count. */
size_t player_ui_library_grid_count(const PlayerUiLibraryModel *model);
int player_ui_other_disc(const NkGameEntry *games, size_t count, size_t index);
size_t player_ui_library_group(const NkGameEntry *games, size_t count, const bool *matches,
                               size_t *grid, size_t *total);
size_t player_ui_library_grid_title(const PlayerUiLibraryModel *model, size_t position);
size_t player_ui_library_grid_position(const PlayerUiLibraryModel *model, size_t index);
/* The right edge of the library page, its body and the empty library's card by the last
   layout (nk_ui_element_rect), whichever reaches furthest; false before one was laid out. */
bool player_ui_library_right_edge(const NkUi *ui, float *right);

/* Base status before launch, package check and rebuild notices take precedence. */
void player_ui_library_status(PlayerUiTitle *title, const NkUiTheme *theme, bool package_ready,
                              bool unrecorded, bool seen_boot);

/* The library's find box, for a tap on it. */
NkUiId player_ui_library_find_box(void);
typedef enum {
    PLAYER_OPEN_OTHER, PLAYER_OPEN_START, PLAYER_OPEN_WELCOME, PLAYER_OPEN_LIBRARY,
    PLAYER_OPEN_SETUP /* plus the step number */
} PlayerOpeningPage;

typedef struct {
    bool start, welcome, loading, drawn, moving;
    bool welcomed; /* this run showed the welcome page: it asks nothing over the library */
    int page, from;
    double since, tick;
    float level;
} PlayerOpening;

PlayerOpening *player_ui_opening(PlayerUiNk *player);
PlayerOpening player_ui_start(bool direct, bool named, bool window, bool games, bool saved,
                              bool nickname);
bool player_ui_skip_start(PlayerOpening *opening);
void player_ui_opening_frame(PlayerOpening *opening, NkUi *ui, NkUiScale scale, double now,
                             bool reduce, int destination);
PlayerUiAction player_ui_screen_welcome(NkUi *ui, float w, float h, bool start, bool performance,
                                        const PlayerUiTitle *titles, size_t count);
/* Which of the setup's chips (GAME is 0, PLAY the last) a wizard step belongs to. */
int player_ui_wizard_chip(int step);

PlayerUiAction player_ui_screen_library(NkUi *ui,
                                        const PlayerUiLibraryModel *model);
void player_ui_title_added_file(PlayerUiTitleModel *model, PlayerUiTitle *title, NkInboxCopy copy);
PlayerUiAction player_ui_screen_title(NkUi *ui,
                                      const PlayerUiTitleModel *model);
/* Whether the player has seen the title page's Try Ace card (#4263), read after nk_ui_end
   with the frame's draw list: the window is seen (not minimised, hidden or covered), the page
   is at rest (nk_ui_scroll_settled: not passing the card on its way elsewhere), and this
   frame drew the whole card inside the page's visible body with nothing floating over it. A
   page just opened, before its first draw, a card scrolled partly or wholly out of view or
   under a bar, one shown only for the frame before the page scrolls back to the focus, one
   covered by a dialog or another page, and one drawn in a window no one can see are not
   seen. */
bool player_ui_title_offer_seen(const NkUi *ui, const NkUiDrawList *list, bool window_seen);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* After a frame of the title page, for a UI regression run: prints each drawn achievement row's
   state, whether it has its icon slot, and whether a part was clipped (scr_title.c). */
void player_ui_title_report_achievement_rows(const NkUiDrawList *list, size_t count,
                                             const PlayerUiAchievementRow *rows);
/* The same, each time it changes: how far the page is scrolled, whether the game's title was
   drawn whole, and the focused control (#5337). */
void player_ui_title_report_scroll(const NkUi *ui, const NkUiDrawList *list);
#endif
PlayerUiAction player_ui_screen_build(NkUi *ui, const PlayerUiBuildModel *model);

/* Remove from library (#1304): what goes, with sizes, and the saves box. */
#define PLAYER_UI_REMOVE_ITEM_CAP 4u
/* What a confirmed removal also deletes, in PLAYER_UI_ACTION_REMOVE_CONFIRM's .primary. */
#define PLAYER_UI_REMOVE_ALSO_SAVES 1u
#define PLAYER_UI_REMOVE_ALSO_DISC_COPY 2u
#define PLAYER_UI_REMOVE_WITHOUT_BACKUP 4u   /* only from the question about it (#5807) */
typedef struct {
    const char *label;          /* "Built package" */
    uint64_t bytes;
} PlayerUiRemoveItem;

typedef struct {
    const char *title;
    const char *disc_id;
    size_t title_index;
    const PlayerUiRemoveItem *items;   /* what Nakagawa built; may be empty */
    size_t item_count;
    bool has_saves;             /* the game has saves; false hides the saves box */
    uint64_t saves_bytes;
    bool delete_saves;          /* the saves box; off until the user ticks it */
    /* The decrypted files and the disc copy Nakagawa made (#2003); false hides the box. */
    bool has_disc_copy;
    uint64_t disc_copy_bytes;
    bool delete_disc_copy;      /* that box; off until the user ticks it */
    /* A worker still adds up the sizes: "Measuring" stands in for each (#5531). */
    bool measuring;
    bool sizes_unknown; /* the worker could not start */
    /* The removal runs: the card says so, with what it does now, and nothing on it works. */
    bool removing;
    const char *progress;
    /* Another image in the library has this disc ID and uses its folders and
       saves: only the record goes, and the dialog says so. */
    bool files_shared;
    const char *imported_discs[2];
    uint64_t imported_bytes;    /* what deleting those frees, in the total */
    /* Which image leaves when another has its disc ID (#4415) or when it was picked on Android
       (#6184), else NULL. */
    const char *image_label;
    /* What Remove waits for, or NULL: the button is off while it is set. */
    const char *wait;
    /* Why the saves could not be backed up: the screen is then the question whether to delete
       them anyway (#5807). NULL: the dialog itself. */
    const char *no_backup;
    float logical_width;
    float logical_height;
} PlayerUiRemoveModel;

PlayerUiAction player_ui_screen_remove(NkUi *ui, const PlayerUiRemoveModel *model);

/* Stop game: STOP GAME asks first, as quitting with a game running does. KEEP
   PLAYING holds focus first and Back is KEEP PLAYING; STOP GAME returns
   PLAYER_UI_ACTION_PRIMARY with PLAYER_UI_PRIMARY_STOP_GAME. */
typedef struct {
    const char *title;          /* the game that runs */
    size_t title_index;
    float logical_width;
    float logical_height;
} PlayerUiStopModel;

PlayerUiAction player_ui_screen_stop(NkUi *ui, const PlayerUiStopModel *model);

/* Back at the library, where there is no page to go back to (#5343): leave full
   screen, quit, or CANCEL, which holds focus first and is Back. A launcher in a
   window, and Android, have no full screen to leave: CANCEL and QUIT only. */
typedef struct {
    bool full_screen;
    const char *running_game;   /* what quitting does to the game that runs, or NULL */
    float logical_width;
    float logical_height;
} PlayerUiLeaveModel;

PlayerUiAction player_ui_screen_leave(NkUi *ui, const PlayerUiLeaveModel *model);

/* "Add this game build?", before a build from the Android inbox is installed. CANCEL holds focus
   first and is Back; a press and release beside the card is Cancel too
   (player_ui_beside_flow_card, on the last frame's layout). */
typedef struct {
    float logical_width;
    float logical_height;
} PlayerUiAddBuildModel;

PlayerUiAction player_ui_screen_add_build(NkUi *ui, const PlayerUiAddBuildModel *model);

/* "Nakagawa 0.1.2 is out", before a game starts with Online play on (#5839). UPDATE holds focus
   first; Back cancels the launch. */
typedef struct {
    const char *version;
    float logical_width;
    float logical_height;
} PlayerUiOnlineUpdateModel;

PlayerUiAction player_ui_screen_online_update(NkUi *ui, const PlayerUiOnlineUpdateModel *model);
bool player_ui_beside_flow_card(const NkUi *ui, float x, float y);

/* "Tell me when a newer version is out?", once after the nickname prompt (#5840). YES holds
   focus first; Back is NO. */
typedef struct {
    float logical_width;
    float logical_height;
} PlayerUiUpdateQuestionModel;

PlayerUiAction player_ui_screen_update_question(NkUi *ui, const PlayerUiUpdateQuestionModel *model);

/* Saves (#1883, #2744): back up, restore and add saves, open the save folder,
   or confirm bringing in an older player's save on a READY shared stick.
   Restore and Add back up first. Bring in publishes without overwriting. */
#define PLAYER_UI_SAVES_ROW_CAP 4u
typedef struct {
    const char *when;           /* "2026-11-04 14:05" */
    const char *detail;         /* "Before a restore · 120 KB" */
} PlayerUiSavesRow;

typedef enum {
    PLAYER_UI_SAVES_ASK_NONE = 0,
    PLAYER_UI_SAVES_ASK_RESTORE,    /* Restore the backup in row ask_row? */
    PLAYER_UI_SAVES_ASK_REPLACE,    /* Replace the save named ask_name? */
    PLAYER_UI_SAVES_ASK_BRING_IN,   /* Bring in the older player's save? */
    PLAYER_UI_SAVES_ASK_OTHER_NAME, /* Add the save ask_name, whose name is not this game's? */
    PLAYER_UI_SAVES_ASK_ASIDE,      /* Set the refused save ask_name aside? (#4850) */
    PLAYER_UI_SAVES_COPYING,    /* no question: a worker copies saves now, with Cancel */
    PLAYER_UI_SAVES_ASK_COPYING     /* Copy to a folder is under way: only Stop, which is CANCEL */
} PlayerUiSavesAsk;

/* On a READY shared stick the card lists the game's saves there, a few at a time. */
#define PLAYER_UI_SAVES_UNIT_CAP 4u

typedef struct {
    const char *title;
    size_t title_index;
    NkHostKind host;
    bool has_saves;             /* false: Back up saves is off */
    bool saves_unsure;          /* without saves: some there may be this game's all the same */
    uint64_t saves_bytes;
    bool saves_part_unread;     /* some saves could not be read: no size and no "no saves" */
    const PlayerUiSavesRow *rows;   /* this page of backups, newest first */
    size_t row_count;           /* up to PLAYER_UI_SAVES_ROW_CAP */
    size_t first_row;           /* the page's first backup, from 0 (the newest) */
    size_t total;               /* backups found */
    size_t listed;              /* the newest of them listed, which the pages reach;
                                   0 lists all of total */
    bool backups_unread;        /* there may be backups that were not found: never "no backups" */
    PlayerUiSavesAsk ask;
    size_t ask_row;             /* the row Restore asks about, on this page */
    const char *ask_name;       /* the save Add a save would replace, or Set aside would move */
    bool copy_preparing;        /* COPYING: the saves are being read, before the folder is asked for */
    int copy_percent;           /* of either copy: 0 until it is known, -1 before a COPYING one begins */
    double now_s;               /* the clock of its moving bar (0 holds it still) */
    const char *bring_in_name;  /* the next legacy save offered, or NULL */
    const char *bring_in_question; /* the question with the save's date (#4585), or NULL */
    const char *bring_in_note;  /* where the offered save will go */
    const char *bring_in_problem; /* why an older save could not be inspected */
    bool reading;               /* the list is not read yet: nothing is said of the saves */
    const char *copy_name;      /* COPYING: the save or the backup's date, or empty */
    bool copy_stopping;         /* COPYING: Cancel was chosen */
    const char *const *units;   /* on a READY shared stick, the game's saves there, one line
                                   each ("PSP/SAVEDATA/ULUS10001DATA00 · 120 KB"), or NULL */
    size_t unit_count;          /* lines in units, up to PLAYER_UI_SAVES_UNIT_CAP */
    size_t units_more;          /* the game's saves there not listed */
    const char *units_note;     /* how many saves there belong to no known game, and what was
                                   left out, or NULL */
    const char *const *refused; /* the saves the last run could not use (#4850), by folder name,
                                   each with Set this save aside, or NULL */
    size_t refused_count;       /* names in refused, up to PLAYER_UI_SAVES_UNIT_CAP */
    size_t refused_more;        /* the refused saves not listed */
    const char *const *kept;    /* the game's kept copies, relative to the
                                   saves folder ("Kept copies/ULUS10001/PSP/SAVEDATA/X"), or NULL */
    size_t kept_count;          /* lines in kept, up to PLAYER_UI_SAVES_UNIT_CAP */
    size_t kept_more;           /* the game's kept copies not listed */
    const char *stick_usage;    /* how much of the shared stick is used (#5716), or NULL */
    const char *stick_low;      /* that little room is left, with the largest folders, or NULL */
    const char *units_problem;  /* why the game's saves there could not be told, or NULL */
    const char *status;         /* what the last action did, or NULL */
    PlayerUiNoteKind status_kind;
    const char *blocked;        /* why the saves can't change now, or NULL */
    bool unusable;              /* the saves can't be used at all, and units_problem says why:
                                   every button that reads or changes them is off */
    float logical_width;
    float logical_height;
} PlayerUiSavesModel;

PlayerUiAction player_ui_screen_saves(NkUi *ui, const PlayerUiSavesModel *model);

/* Add to Steam (#2152): what the shortcut is and what Nakagawa changes, the Steam account
   when there are several (each a button; the chosen one is marked Chosen, not by colour
   alone), Add to Steam, and what the last add did. Nothing is written until Add to
   Steam is chosen. When Steam or an account is missing, `blocked` says so and no button
   remains. */
#define PLAYER_UI_STEAM_ACCOUNT_CAP 16u
typedef struct {
    const char *title;          /* the game */
    size_t title_index;
    const char *const *accounts;   /* each account's name, or "Account <id>" */
    size_t account_count;
    size_t chosen;              /* the account Add to Steam writes to */
    const char *command;        /* what the shortcut starts: "nakagawa_player.exe --launch-title=..." */
    bool portable;              /* the shortcut breaks if this folder moves */
    bool achievements;          /* the game can have achievements here, with Play (#5660) */
    const char *blocked;        /* why nothing can be added, or NULL */
    const char *status;         /* what the last Add to Steam did, or NULL */
    PlayerUiNoteKind status_kind;
    float logical_width;
    float logical_height;
} PlayerUiSteamModel;

PlayerUiAction player_ui_screen_steam(NkUi *ui, const PlayerUiSteamModel *model);

/* Find artwork (#2810), Add to Steam's page for one picture from SteamGridDB: the text Search
   sends and the kind of picture; the games found; that game's pictures, by size and author (none
   is loaded until it is picked); the picked one, with Use this picture. When Steam already has a
   picture there, ask_replace shows the question instead, with Keep it focused first. */
typedef struct {
    const char *title;          /* the game */
    size_t title_index;
    const NkSteamArtPage *page;
    bool ask_replace;
    const char *note;           /* what the last step came to, or NULL */
    PlayerUiNoteKind note_kind;
    float logical_width;
    float logical_height;
} PlayerUiSteamArtModel;

PlayerUiAction player_ui_screen_steam_art(NkUi *ui, const PlayerUiSteamArtModel *model);
/* The control a stage opens on. */
NkUiId player_ui_steam_art_focus(const NkSteamArtPage *page, bool ask_replace);

/* Build for Android (#3956, Experimental): what it makes and that nothing is sent, the
   Nakagawa APK chosen (Choose APK) and Build; while it builds, what it is doing and
   Stop build; once built, Open folder, the three steps onto the phone and, behind Show
   more, the export's folder; a failure in words, with the build's log. Without the NDK the dialog is one
   screen saying how to install it, with Check again. */
typedef enum {
    PLAYER_UI_ANDROID_CHOOSE = 0,   /* nothing built yet: choose the APK, then Build */
    PLAYER_UI_ANDROID_BUILDING,
    PLAYER_UI_ANDROID_READY,
    PLAYER_UI_ANDROID_FAILED,
    PLAYER_UI_ANDROID_NDK_MISSING
} PlayerUiAndroidStage;

typedef struct {
    const char *title;          /* the game */
    size_t title_index;
    PlayerUiAndroidStage stage;
    const char *apk_name;       /* the chosen APK's file name, or NULL for none */
    const char *progress;       /* BUILDING: what the build is doing now */
    unsigned parts_done;        /* BUILDING: compile parts, when parts_total is not 0 */
    unsigned parts_total;
    const char *folder;         /* READY: the export's folder */
    bool more;                  /* READY: the folder shows (Show more) */
    const char *problem;        /* FAILED: what the build said */
    const char *log_path;       /* FAILED: the build's log, or NULL */
    const char *blocked;        /* why Build can't start now, or NULL */
    float logical_width;
    float logical_height;
    /* Another image with this disc ID was built into the same folder: Build replaces it. */
    bool replaces_other_image;
} PlayerUiAndroidModel;

PlayerUiAction player_ui_screen_android(NkUi *ui, const PlayerUiAndroidModel *model);
/* The control a stage the dialog has just reached leads to: Open folder once built, Check
   again on the NDK screen, Back while it builds (never Stop build), Build otherwise. */
NkUiId player_ui_android_focus_for(PlayerUiAndroidStage stage);

/* Cheats (#2639). Search changes the order on screen, never a choice's file index. */
typedef struct {
    const char *name;
    const char *note;
    const char *reason;
    uint32_t refused_line;
    uint32_t max_bytes;
    uint16_t index;
    bool on;
} PlayerUiCheatsRow;

typedef struct {
    const char *title;          /* the game */
    size_t title_index;
    bool switch_on;             /* the Cheats setting */
    const char *lead;           /* which file the list is from, or where to put one */
    const char *note;           /* what a launch applies */
    PlayerUiNoteKind note_kind;
    const char *problem;        /* the file or the saved choices cannot be used, or NULL */
    const PlayerUiCheatsRow *rows;  /* matches in file order */
    size_t row_count;
    size_t total;
    const char *query;
    size_t details;             /* one-based match, or zero for the list */
    const char *status;         /* why the last change was refused, or NULL */
    PlayerUiNoteKind status_kind;
    float logical_width;
    float logical_height;
} PlayerUiCheatsModel;

PlayerUiAction player_ui_screen_cheats(NkUi *ui, const PlayerUiCheatsModel *model);
/* The Cheats panel's lead for the cheat file at `path`: the file a launch reads (`has_file`),
   or where to put one of the user's own. It names the path's last part after "cheats/". A
   launch's file is <DISC>.ini, so a real name is always whole; a name of
   PLAYER_UI_CHEATS_NAME_SHOWN bytes or more keeps its start and its end (the extension) around
   an ellipsis, each cut on a character boundary, so the shortening shows and the sentence
   around the name stays whole. A sentence that still does not fit `out_size` (a catalog's
   longer words) ends in an ellipsis on a character boundary. Writes "" for an empty path.
   False when anything was shortened. */
#define PLAYER_UI_CHEATS_NAME_SHOWN 48u
#define PLAYER_UI_CHEATS_LEAD_SIZE 320u
bool player_ui_cheats_lead(char *out, size_t out_size, const char *path, bool has_file,
                           NkHostKind host);
/* The older-build prompt (model->title NULL: Rebuild all, Later) and the launch
   reminder (Rebuild now, Play anyway). Back is the second choice. */
PlayerUiAction player_ui_screen_rebuild(NkUi *ui, const PlayerUiRebuildModel *model);

/* The build queue: the games that wait, in the order they build, a page at a
   time. The one building comes first with its progress; each one that waits
   has Up, Down and Remove. One button pauses the queue and resumes it. */
#define PLAYER_UI_QUEUE_ROW_CAP 4u
typedef struct {
    const char *title;          /* the game's name */
    const char *status;         /* "Building 40%", "Checking the disc", "Next", "Waiting" */
    size_t title_index;         /* its library index, for the row's actions */
    bool building;              /* the one building: no Up, Down or Remove */
    bool can_move_up;
    bool can_move_down;
} PlayerUiQueueRow;

typedef struct {
    const PlayerUiQueueRow *rows;   /* this page, in queue order */
    size_t row_count;           /* up to PLAYER_UI_QUEUE_ROW_CAP */
    size_t first_row;           /* the page's first row, from 0 */
    size_t total;               /* games waiting or building */
    bool paused;                /* a build could not start: Resume goes on */
    bool tools_cancelled;       /* the first game's build tools request was cancelled */
    bool tools_packed;          /* that was the unpacking of this copy's own tools (#4266) */
    bool held;                  /* the person paused it: Resume goes on */
    bool building;              /* a game builds now (it finishes while paused) */
    NkHostKind host;            /* as PlayerUiLibraryModel.host */
    float logical_width;
    float logical_height;
} PlayerUiQueueModel;

PlayerUiAction player_ui_screen_queue(NkUi *ui, const PlayerUiQueueModel *model);
PlayerUiAction player_ui_screen_prereq(NkUi *ui, const PlayerUiPrereqModel *model);
PlayerUiAction player_ui_screen_error(NkUi *ui, const PlayerUiErrorModel *model);
PlayerUiAction player_ui_screen_wizard(NkUi *ui, const PlayerUiWizardModel *model);
PlayerUiAction player_ui_screen_about(NkUi *ui,
                                      const PlayerUiAboutModel *model);
PlayerUiAction player_ui_screen_disc(NkUi *ui, const PlayerUiDiscModel *model);
NkUiId player_ui_section_first(PlayerUiSection section);
PlayerUiAction player_ui_screen_settings(NkUi *ui, const PlayerUiSettingsModel *model);
/* Frees the in-app document viewer's wrapped rows when the UI's screen cache holds them;
   another screen's cache stays (#5031). */
void player_ui_settings_license_doc_cache_free(NkUi *ui);
PlayerUiAction player_ui_screen_controller(NkUi *ui, const PlayerUiControllerModel *model);
PlayerUiAction player_ui_screen_developer_log(NkUi *ui, const PlayerUiDeveloperLogModel *model);
/* The nickname editor over any screen: the keyboard, Done, and Skip or Cancel, which
   Back also answers. */
PlayerUiAction player_ui_screen_nickname(NkUi *ui, const PlayerUiNicknameModel *model);
/* The nickname editor's character filter (UiKeyboardFilter): a character
   nk_nickname_valid takes inside a nickname, so no control character is ever
   typed. A space is typed; a nickname of spaces alone is refused on Done. */
bool player_ui_nickname_accepts(uint32_t codepoint, void *user);
/* The server editor's character filter (UiKeyboardFilter): characters allowed
   in host[:lobby_port[,data_port]] strings. */
bool player_ui_server_accepts(uint32_t codepoint, void *user);
bool player_ui_port_accepts(uint32_t codepoint, void *user);
/* RetroAchievements' sign-in form (#1316). RetroAchievements offers third-party clients no
   browser or OAuth sign-in (rcheevos' rc_client signs in only with a password or a token it
   gave), so the form takes the username and password here, as other emulators do; the password
   is sent once, for the token, and never kept. The username takes printable ASCII without
   spaces; the password takes any character but a control character. */
#define PLAYER_UI_RA_USERNAME_MAX 64u
#define PLAYER_UI_RA_PASSWORD_MAX 255u
bool player_ui_ra_username_accepts(uint32_t codepoint, void *user);
bool player_ui_ra_password_accepts(uint32_t codepoint, void *user);
/* The SteamGridDB key's filter: visible ASCII, what one header can carry (#2810). */
bool player_ui_steam_key_accepts(uint32_t codepoint, void *user);
typedef struct {
    char username[PLAYER_UI_RA_USERNAME_MAX + 1u];
    char password[PLAYER_UI_RA_PASSWORD_MAX + 1u];
} PlayerUiSignInForm;
/* Overwrites the whole form, both buffers, with zero bytes (a compiler may not drop it). */
void player_ui_sign_in_wipe(PlayerUiSignInForm *form);
/* SIGN IN: copies the username and the password out for the one sign-in request, then wipes
   the form's password whatever the result, so it is sent at most once; the username stays for a
   retry. False, with nothing copied, when either is empty or does not fit its buffer. */
bool player_ui_sign_in_take(PlayerUiSignInForm *form, char *username, size_t username_cap,
                            char *password, size_t password_cap);
/* How many characters (not bytes) the password has: the form shows that many '*'. */
size_t player_ui_sign_in_password_chars(const PlayerUiSignInForm *form);
/* The find box's character filter (UiKeyboardFilter): any character a title name or
   a disc ID can hold, so nothing but control characters is refused. */
bool player_ui_find_accepts(uint32_t codepoint, void *user);

/* The launcher's display settings, as every frame hands them to the design
   system. */
typedef struct {
    bool reduce_motion;        /* hold the waves on one frame, and every pulse and sweep */
    bool high_contrast_focus;  /* the white ring between black keylines */
    int interface_size_pct;    /* NkUiViewport.ui_scale_pct: 0 follows the display */
    int text_size_pct;         /* NkUiViewport.text_size_pct: 100, 125, 150 or 200 (0 is 100) */
    bool touch;                /* NkUiPrefs.touch: the last press was a touch */
    bool confirm_east;         /* NkUiPrefs.confirm_east: a pad's east button confirms */
} PlayerUiDisplay;

/* Gives the design system the launcher's display settings and the prompt
   style: its preferences, and the UI scale and text size in the viewport, which
   the caller then sets with nk_ui_set_viewport. The interface size scales the
   whole layout; the text size scales the type alone, and the screens reflow
   around it. Every launcher frame goes through here, so no setting is left out
   on the way (Reduce motion was, and the waves kept moving). */
void player_ui_apply_display(NkUi *ui, NkUiViewport *viewport, const PlayerUiDisplay *display,
                             NkUiPromptStyle prompt_style);

/* The launcher runs on a PC's system: its window takes dropped disc images and it can look
   for a PSP connected by USB. Android does neither. */
bool player_ui_host_is_pc(NkHostKind host);

/* The title page's Session recording card (#4969): only a PC keeps the file where the player can
   reach it, and the file is named for the game's disc ID. */
bool player_ui_host_offers_recording(NkHostKind host, const char *disc_id);

/* Where the launcher draws its UI, in output pixels (x0, y0 inclusive; x1, y1 exclusive):
   the window's safe area (SDL_GetWindowSafeArea, in window points; edges x0 y0 x1 y1),
   scaled from the window's size to the output's and rounded inward, so no control sits
   under a system bar, a gesture area or a display cutout. The page colour still fills the
   whole window. The whole output when the window or the output has no size, or when the
   safe area leaves nothing inside the output. */
NkUiPixelRect player_ui_safe_pixel_rect(int window_w, int window_h, int pixel_w, int pixel_h,
                                        NkUiPixelRect safe_points);

/* The launcher's window for a screen reader (player_ui_access.c, #2748): Windows' UI Automation
   reads `ui`'s last frame through it. `window` is the native window (an HWND). NULL, which the
   others take, on any other system or when the window cannot be served. Create, call and
   destroy it on the thread that draws, and destroy it before `ui` and the window. */
typedef struct PlayerUiAccess PlayerUiAccess;
PlayerUiAccess *player_ui_access_create(void *window, NkUi *ui);
/* After each finished frame, with where the UI's top left corner is in the window's pixels:
   says where the focus went and what changed, when a program listens. */
void player_ui_access_frame(PlayerUiAccess *access, float left_px, float top_px);
/* Another page opened: the next frame names the focused control even when it has the id the last
   page's had, as the setup wizard's main button does on every step. */
void player_ui_access_page(PlayerUiAccess *access);
void player_ui_access_destroy(PlayerUiAccess *access);

/* The build date for an epoch (Unix seconds, UTC) as MM-DD-YYYY. Returns false
   for a negative epoch or a short buffer. */
bool player_ui_build_date(long long epoch, char *out, size_t cap);
/* "v<version> (MM-DD-YYYY)", or "v<version> (dev build)" when epoch is
   negative (no SOURCE_DATE_EPOCH and no commit time at build). */
void player_ui_version_line(const char *version, long long epoch, char *out, size_t cap);

/* app receives the launcher's layout errors in its developer log. */
PlayerUiNk *player_ui_nk_create(struct SDL_Renderer *renderer,
                                struct SDL_Window *window, PlayerApp *app,
                                char *error, size_t error_size);
/* False when this build was compiled without the SDL_Renderer or SDL3_ttf
   support player_ui_nk_create needs, so it can never succeed here. */
bool player_ui_nk_built_with_launcher(void);
void player_ui_nk_destroy(PlayerUiNk *player);
/* Clear decoded box art thumbnails after a refresh replaced one of the cached covers. */
void player_ui_nk_invalidate_cover_art(PlayerUiNk *player);
/* True while the disc-art worker may still hold a cached cover file open. */
/* Whether a worker of the launcher's screens (a game's pictures, its music clip, the package
   inbox) reads files now, which can be in the user data. */
bool player_ui_nk_reading_files(const PlayerUiNk *player);
bool player_ui_nk_cover_art_reading(const PlayerUiNk *player);
/* Copies out the SteamGridDB key the editor's Done left, and wipes it here, so the UI holds it
   for one frame at most (#2810). False, with "" copied, when there is none. */
bool player_ui_nk_take_steam_art_key(PlayerUiNk *player, char *key, size_t cap);
bool player_ui_nk_view_active(const PlayerUiNk *player, const PlayerApp *app);
/* nk_ui_press_waits: the next frame comes before the next press. */
bool player_ui_nk_press_waits(const PlayerUiNk *player);
/* nk_ui_drop_input, for a pass that draws nothing: no later frame answers its presses. */
void player_ui_nk_drop_input(PlayerUiNk *player);
/* What the player is on: a view, a wizard step, a page, a question or a text box. Another one has
   another key, which is never 0. */
uint64_t player_ui_nk_page_key(const PlayerUiNk *player, const PlayerApp *app);
/* The key of the page the last frame drew, and when it was on the screen; 0 when it could not be shown. */
uint64_t player_ui_nk_drawn_page(const PlayerUiNk *player, uint64_t *shown_ns);
/* How long the host's loop may wait for input, at most idle_ms, before it
   draws the next frame (nk_ui_wait_s): the rest of the display frame while something on
   screen still moves (a drag's momentum, a ring, rule or fill easing), until
   the waves' next 30 Hz step while they play, else idle_ms. */
uint32_t player_ui_nk_wait_ms(const PlayerUiNk *player, uint32_t idle_ms);
/* Draws every later frame at now_s instead of the time since SDL started, so
   whatever moves with time (the waves, the progress sweeps, fades) is drawn
   the same way on every run. --screenshot holds it (#2124): two captures of
   one view from one build are then byte-identical. A NULL player or a
   non-finite time is ignored. */
void player_ui_nk_hold_clock(PlayerUiNk *player, double now_s);
/* True when the launcher draws this view. Every PlayerView is drawn by it: the
   shipped player has no other launcher. */
bool player_ui_nk_draws_view(int view);
/* The host the Settings pages are drawn for and their buttons act for: this one, or Android in a
   regression run with NK_UI_TEST_ANDROID_HOST set. */
NkHostKind player_ui_nk_host(void);
/* True while the library's find box is open and on the screen: what the keyboard types
   goes into it, so the host's letter shortcuts and Backspace-as-Back wait. Under Settings
   or a card it keeps its text and takes nothing. */
bool player_ui_nk_find_open(const PlayerUiNk *player);
/* A pick belongs to the Saves card that opened it, through both Add questions and the copy. */
bool player_ui_nk_holds_save_pick(const PlayerUiNk *player, const PlayerApp *app);
/* The launcher's own card (an error, the build tools question) lies over that Saves card: the
   pick waits until it is closed (#5909). */
bool player_ui_nk_save_pick_waits(const PlayerUiNk *player, const PlayerApp *app);
void player_ui_nk_cancel_save_pick(PlayerUiNk *player, PlayerApp *app);
/* A copy to a folder belongs to the Saves card that started it; save_copy_over gives that card
   its result. */
bool player_ui_nk_holds_save_copy(const PlayerUiNk *player, const PlayerApp *app);
void player_ui_nk_save_copy_over(PlayerUiNk *player, const char *text, bool done);
/* Each frame: takes the end of the worker that makes the copy's ZIP. Its card gone, or `running`
   false (the launcher closes): stops it, and when closing also waits: for one block of a file, or, once all is written,
   until the ZIP is on the storage. */
void player_ui_nk_update_save_copy(PlayerUiNk *player, PlayerApp *app, bool running);
/* Where the player is in its screens, for a file picker's request to remember (0 with no
   launcher): it moves when the player goes to another page. See player_app_pick_begin. */
unsigned player_ui_nk_nav_serial(const PlayerUiNk *player);
/* A question is open over the page, opens on the next frame, or has an answer that is not noted
   yet: a picked or waiting disc comes after its answer. */
bool player_ui_nk_question_open(const PlayerUiNk *player, const PlayerApp *app);
/* RetroAchievements' SIGN IN (#1316): hands the sign-in form's username and password to the one
   sign-in request (player_ui_sign_in_take: the form's password is wiped whatever the result). */
bool player_ui_nk_take_sign_in(PlayerUiNk *player, char *username, size_t username_cap,
                               char *password, size_t password_cap);
/* True while the nickname editor is open (#2197): the keyboard types into it in the same way. */
bool player_ui_nk_nickname_open(const PlayerUiNk *player);
/* True while "Tell me when a newer version is out?" is on screen (#5840). */
bool player_ui_nk_update_question_open(const PlayerUiNk *player);
/* True while the build queue's page is on screen, over a setup page too (#6152). */
bool player_ui_nk_queue_open(const PlayerUiNk *player);
/* Physical South and East choose directly only on the two answer buttons. */
bool player_ui_nk_confirm_choice_focused(const PlayerUiNk *player);
/* True when the next UI shows the Library at the bottom of its stack (Esc
   there asks to quit, as in the existing UI). */
bool player_ui_nk_settings_back(PlayerUiNk *player);
bool player_ui_nk_at_library_root(const PlayerUiNk *player);
/* True when the latest frame drew About and its route is still current. */
bool player_ui_nk_about_open(const PlayerUiNk *player);
/* The launcher shows the library or a game's page, which have the player count (#5842). */
bool player_ui_nk_player_counts_open(const PlayerUiNk *player);
/* The most titles one frame shows: a library page's cards and its demos. */
#define PLAYER_UI_SHOWN_TITLES_MAX 256u
/* The library indices of the titles the last frame showed (the cards of the
   library page and its demos, or the title page's title), at most `cap` of
   them. The package check looks at these first: checking every title of a
   large library reads every disc. */
size_t player_ui_nk_shown_titles(const PlayerUiNk *player, int *out, size_t cap);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
/* Test only: a title's model as the last frame filled it, or NULL. */
const PlayerUiTitle *player_ui_nk_test_title(const PlayerUiNk *player, size_t index);
/* Test only: the route the next UI shows, or 0 when it has none. */
int player_ui_nk_test_route(const PlayerUiNk *player);
/* Regression builds: the title page's model says the game is recorded as not starting. */
bool player_ui_nk_test_no_start_note(const PlayerUiNk *player);
/* Test only: what the last frame's build screen drew: 1 a written package
   ("Package built", Back to library), 0 a build running, -1 no build screen. */
int player_ui_nk_test_build_built(const PlayerUiNk *player);
/* The same for whether that card said the build is being checked, and showed its lines. */
int player_ui_nk_test_build_checking(const PlayerUiNk *player);
int player_ui_nk_test_build_details(const PlayerUiNk *player);
/* Test only: the control the next UI focuses, or 0. */
unsigned player_ui_nk_test_focus(const PlayerUiNk *player);
/* Test only: where that control is by the last layout, in logical px; false when nothing
   is focused or it was not laid out. A mouse walk clicks where a control is drawn. */
bool player_ui_nk_test_focus_rect(const PlayerUiNk *player, NkUiRect *rect);
/* The window point at the centre of control `id` by the last frame's layout, as a scripted
   mouse event takes it. False when the control's centre is outside the window. */
bool player_ui_nk_test_control_point(const PlayerUiNk *player, unsigned id, float *x, float *y);
/* Test only: what the nickname editor holds and its count ("12 / 32 bytes") in
   count, or NULL (and "") while it is closed. */
const char *player_ui_nk_test_nickname(const PlayerUiNk *player, char *count, size_t cap);
/* Test only: true while the nickname editor is open and showing its refusal note. */
bool player_ui_nk_test_nickname_refused(const PlayerUiNk *player);
/* Test only: true while touch is the active input, when no focus ring is drawn (#4629). */
bool player_ui_nk_test_touch(const PlayerUiNk *player);
/* What the library's find box holds while it is open, else NULL. */
const char *player_ui_nk_test_find(const PlayerUiNk *player);
/* What the open editor's or find box's note says of the last paste (#4542): "part",
   "nothing", or "none" (no note); NULL while neither is open. */
const char *player_ui_nk_test_paste(const PlayerUiNk *player);
/* Test only: how many of the library's games the last library frame's grid held (the
   find box's matches while it is open), and in *total how many games it has. */
size_t player_ui_nk_test_library_grid(const PlayerUiNk *player, size_t *total);
/* Test only: the notice line the last library frame drew (its data folder, library file, drop
   and command-line notices together), or "" when it drew none. */
const char *player_ui_nk_test_library_notice(const PlayerUiNk *player);
/* Test only: how far right the library page reaches by the last layout
   (player_ui_library_right_edge), and the layout's width, in logical px; false before the
   library was laid out. */
bool player_ui_nk_test_library_notice_fit(const PlayerUiNk *player, float *right,
                                          float *layout_width);
/* Test only: the next UI's last frame was laid out (nk_ui_laid_out), so the
   next frame takes a move at once; false without a next UI. */
bool player_ui_nk_test_laid_out(const PlayerUiNk *player);
/* Test only: every NK_UI_BUTTON_FINAL button drawn on the last frame takes a press begun now
   (nk_ui_finals_ready); false without a next UI. */
bool player_ui_nk_test_finals_ready(const PlayerUiNk *player);
/* Whether a disc's icon, picture or cover is still to be read. */
bool player_ui_nk_test_art_busy(const PlayerUiNk *player);
/* Whether something that no hold keeps back (any more) hasn't reached the Saves page yet. `released`: the
   script's RELEASE_HOLD was there. A hold that is a time says nothing about it. */
bool player_ui_nk_test_saves_late(const PlayerUiNk *player, bool released);
/* Test only: how many SDL render device resets the next UI's backend has taken
   (NkUiSdlrStats.device_resets), -1 without a backend. */
int player_ui_nk_test_device_resets(const PlayerUiNk *player);
/* Test only: the prompt glyph set the launcher draws now (an NkUiPromptStyle), -1 without a
   next UI. */
int player_ui_nk_test_prompt_style(const PlayerUiNk *player);
/* Test only: the game whose picture is behind the library (the art rest), -1 for
   none; *shown tells it fading in or whole from fading out. */
int player_ui_nk_test_backdrop(const PlayerUiNk *player, bool *shown);
/* Test only: the font file bytes the launcher has read so far (nk_ui_ttf_loaded_bytes). */
size_t player_ui_nk_test_font_bytes(const PlayerUiNk *player);
/* Test only: the last drawn frame's draw list as nk_ui_dump writes it, so a run can
   read the text the page showed (#4583). */
size_t player_ui_nk_test_dump(const PlayerUiNk *player, char *out, size_t cap);
/* Test only: SDL refuses to present the next `count` frames drawn; 0 ends the refusals. */
void player_ui_nk_test_fail_presents(unsigned count);
#endif
bool player_ui_nk_handle_event(PlayerUiNk *player,
                               const union SDL_Event *event);
/* While `hold` is true the sticks move nothing in the launcher (nk_ui_input_hold_sticks): the
   Controls page reads them. NULL player is a no-op. */
void player_ui_nk_hold_sticks(PlayerUiNk *player, bool hold);
/* A pad button pressed while the Controls page is open, where a pad's buttons are tried: as
   player_ui_nk_handle_event, but it changes no section, opens no Settings and goes nowhere back. */
bool player_ui_nk_try_pad_button(PlayerUiNk *player, const union SDL_Event *event);
/* The button whose job a pad button event's button does (nk_ui_sdl_input_face): East goes back
   and South confirms, whichever of the two the player chose to confirm with (#2576). */
int player_ui_nk_pad_face(const PlayerUiNk *player, const union SDL_Event *event);
/* A pad was opened (connected) or went away: the prompt glyphs and the top
   bar's input chip follow it. `which` is the SDL joystick id. NULL player is a
   no-op. */
void player_ui_nk_note_gamepad(PlayerUiNk *player, uint32_t which, bool connected);
/* Lets go of everything the launcher holds as pressed, for a host that keeps the releases from it
   (the controller setup, #2576): the next press of the same button counts. */
void player_ui_nk_let_go(PlayerUiNk *player);
/* A key or pad press the player answers itself, before this UI sees it (a shortcut, or
   Esc or B leaving a page): it ends touch input as any press does, so the focus ring shows
   again (#4629). The system's Back keeps touch. NULL player is a no-op. */
void player_ui_nk_note_host_press(PlayerUiNk *player, const union SDL_Event *event);
/* The launcher window gained or lost input focus: the launcher music pauses
   while it is away. NULL player is a no-op. */
void player_ui_nk_note_window_focus(PlayerUiNk *player, bool focused);
/* Once per loop, whatever view shows: the launcher music follows its setting,
   whether a game is starting or running, and the window's focus (#2207). */
void player_ui_nk_update_music(PlayerUiNk *player, PlayerApp *app);
void player_ui_nk_update_inbox(PlayerUiNk *player, const PlayerApp *app);
bool player_ui_nk_inbox_changed(const PlayerUiNk *player);
/* Once per loop: looks for saves an older Nakagawa wrote after the move on a worker, once the
   window has shown a frame, and keeps what it found (#5919). The worker only reads. */
void player_ui_nk_update_older_saves(PlayerUiNk *player, PlayerApp *app);
/* Stops that worker, and the Saves page's look, and waits for them, one file block at most: called before anything that
   writes or moves saves, starts a game, or closes. A later loop looks again from the start.
   NULL player is a no-op. */
void player_ui_nk_stop_older_saves(PlayerUiNk *player);
/* Once per loop: what the Saves page reads, its list (#6100) and then a save to bring in (#6085),
   starts when the page has no answer yet, is stopped when the page was left, and is shown when it
   is there. */
void player_ui_nk_update_saves_look(PlayerUiNk *player, PlayerApp *app);
/* Once per loop: a Bring in, Back up, Restore or Add a save that ended on its worker is shown on the
   Saves page, or in the library's notice when that page was left. */
void player_ui_nk_update_saves_job(PlayerUiNk *player, PlayerApp *app);
/* Closing stops it at its next block and waits for it, at most wait_ms. It leaves the whole save
   or nothing. False when a slow drive kept it longer: it then ends with the process, and a part of
   the copy can stay, never at a save's place. NULL player is a no-op. */
bool player_ui_nk_close_saves_job(PlayerUiNk *player, PlayerApp *app, uint32_t wait_ms);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
bool player_ui_nk_saves_job_runs(const PlayerUiNk *player);
/* Whether NK_UI_TEST_SAVES_HOLD_MS has stopped that copy, or the one to a folder, at its first block. */
bool player_ui_nk_test_saves_held(const PlayerUiNk *player);
#endif
/* True when neither the launcher music, an open game page's clip nor the UI sounds
   hold an audio stream and no worker is decoding a track or clip: a game may start.
   True for a NULL player. */
bool player_ui_nk_launcher_audio_closed(const PlayerUiNk *player);
/* Whether the UI sounds hold an audio stream, for reports. */
bool player_ui_nk_ui_sounds_hold_audio(const PlayerUiNk *player);
/* The launcher music's state (PlayerUiMusicState) and its name, for reports. */
int player_ui_nk_music_state(const PlayerUiNk *player);
/* Whether the launcher music's worker is reading or decoding the track. */
bool player_ui_nk_music_decoding(const PlayerUiNk *player);
const char *player_ui_nk_music_state_name(const PlayerUiNk *player);
/* The open game page's clip state (player_ui_snd0_state_name), for reports. */
const char *player_ui_nk_snd0_state_name(const PlayerUiNk *player);
/* The next frame is presented whatever it shows (player_launcher_present_due): an event
   reached the loop, or a pass drew nothing. NULL player is a no-op. */
void player_ui_nk_request_present(PlayerUiNk *player);
/* Whether the player can see the window the next frames are drawn in (not minimised, hidden
   or covered), for what counts as seen (player_ui_title_offer_seen). Seen until set. */
void player_ui_nk_set_window_seen(PlayerUiNk *player, bool seen);
/* A confirmed Remove from library is over, done or refused (#5531): its card and the title page
   close, and the library focuses the tile at the game's place. */
void player_ui_nk_removal_ended(PlayerUiNk *player);
/* Whether the last frame player_ui_nk_render finished was presented; false when it showed
   the same as the frame already in the window and was not drawn again. */
bool player_ui_nk_last_presented(const PlayerUiNk *player);
/* How many frames the window has presented (player_ui_nk_render). The UI test harness reads
   it to tell whether a pushed expose presented a frame. NULL player counts as 0. */
uint32_t player_ui_nk_presented_count(const PlayerUiNk *player);
/* Lays out one launcher frame and presents it when something changed
   (player_launcher_present_due); an unchanged frame is laid out, not drawn, and still
   counts as drawn. False when it could not be drawn, or SDL could not present it (nothing
   it drew counts as shown, and the next frame is presented whatever it shows);
   *out_action still holds an action the frame committed, which the caller applies either
   way. */
bool player_ui_nk_render(PlayerUiNk *player, PlayerApp *app,
                         struct SDL_Renderer *renderer,
                         struct SDL_Window *window,
                         PlayerUiAction *out_action);

#ifdef __cplusplus
}
#endif

#endif /* PLAYER_UI_NK_H */
