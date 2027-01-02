/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NAKAGAWA_PLAYER_STATE_H
#define NAKAGAWA_PLAYER_STATE_H

#include "nk_types.h"
#include "nk_platform.h"
#include "nk_iso.h"
#include "nk_disc_expand.h"
#include "nk_library.h"
#include "nk_memstick_layout.h"
#include "nk_disc_verify.h"
#include "nk_launch.h"
#include "nk_steam_shortcuts.h"
#include "nk_font.h"
#include "nk_psp_psar_fonts.h"
#include "nk_nickname.h"
#include "nk_adhoc_relay.h"
#include "nk_adhoc_lan_host.h"
#include "nk_shared_helpers.h"
#include "input_settings.h"
#include "package_builder.h"
#include "update_check.h"
#include "discord_presence.h"
#include "cover_art.h"
#include "steam_art.h"
#include "adhoc_servers.h"
#include "cheat_db.h"
#include "news.h"
#include "setup_staging.h"
#include "nk_title_manifest.h"
#include "nk_zip.h"
#include "generated/nk_title_catalog.h"

#include <stdbool.h>
#include <stdint.h>

/* The most dropped disc images the player queues from one drop; the summary says when
   more arrived. */
#define PLAYER_DROP_QUEUE_MAX NK_MAX_GAMES

/* The most save folders one run's notice names as refused by save recovery (#4584); the notice
   says how many more there were. */
#define PLAYER_SAVE_REFUSED_MAX 4u
/* The refused saves the launcher remembers for Set this save aside, all games together. */
#define PLAYER_REFUSED_SAVES_MAX 64u
/* Those names in one list, and how many more. */
#define PLAYER_SAVE_REFUSED_NAMES_MAX \
    (PLAYER_SAVE_REFUSED_MAX * (NK_SAVEDATA_EVENT_NAME_MAX + 2u) + 64u)

/* The library notice names at most this many games, then how many more. */
#define PLAYER_OLDER_SAVES_NOTICE_GAMES 3u

/* An old per-game save folder an older Nakagawa wrote a save to after the move to the shared
   Memory Stick (#4585), by its folder name (a disc ID) and when that save was written. */
typedef struct {
    char slot[NK_MAX_DISC_ID_LEN];
    int64_t saved_at; /* Unix seconds */
} PlayerOlderSave;

/* What app->older_saves says of a game that is not in it (#5919). */
typedef enum {
    PLAYER_OLDER_SAVES_UNKNOWN = 0, /* not looked yet, or looking: the launcher's worker checks */
    PLAYER_OLDER_SAVES_FAILED,      /* the check could not read a folder; a later start tries again */
    PLAYER_OLDER_SAVES_KNOWN        /* it has no such save */
} PlayerOlderSavesState;

/* A save folder the last run of a game could not use (#4584, #4850), by its own name. */
typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char name[NK_SAVEDATA_EVENT_NAME_MAX];
    bool on_stick; /* the run used the shared Memory Stick, not the game's own folder */
} PlayerRefusedSave;

/* Saves > Copy to a folder on Android (#4495): one private ZIP on its way into one new folder. */
typedef enum {
    PLAYER_SAVE_COPY_IDLE = 0,
    PLAYER_SAVE_COPY_PREPARING, /* a worker makes the private ZIP; the host was not asked yet */
    PLAYER_SAVE_COPY_ASKED,     /* prepared; the host is to open its folder picker */
    PLAYER_SAVE_COPY_RUNNING,
    PLAYER_SAVE_COPY_STOPPING   /* the user chose Stop */
} PlayerSaveCopyState;

typedef struct {
    PlayerSaveCopyState state;
    char zip[NK_MAX_PATH];      /* the private ZIP, deleted when the copy ends */
    char folder[96];            /* ASCII letters, digits, spaces, '-' and '_' only */
    char file[NK_MAX_DISC_ID_LEN + 32]; /* the name Back up gives, so Restore can list it */
} PlayerSaveCopy;

typedef enum {
    PLAYER_SAVE_COPY_DONE = 0,
    PLAYER_SAVE_COPY_CANCELLED,     /* nothing was made */
    PLAYER_SAVE_COPY_STOPPED,
    PLAYER_SAVE_COPY_UNAVAILABLE,   /* the picker did not open */
    PLAYER_SAVE_COPY_BUSY,          /* earlier copies still wait for their providers */
    PLAYER_SAVE_COPY_NO_FOLDER,     /* no folder could be made */
    PLAYER_SAVE_COPY_RENAMED,       /* the provider gave another name */
    PLAYER_SAVE_COPY_NOT_WRITTEN,
    PLAYER_SAVE_COPY_NOT_CHECKED,   /* the bytes did not read back, or read back differently */
    PLAYER_SAVE_COPY_SHARED         /* `other`, not made by this copy, is in the folder (#4646) */
} PlayerSaveCopyEnd;

typedef struct {
    PlayerSaveCopyEnd end;
    char folder[324];           /* the new folder's name as the provider gave it, UTF-8 */
    char other[324];            /* empty when the provider lists it without a name */
} PlayerSaveCopyResult;

#define MAX_LIBRARY_GAMES NK_MAX_GAMES
#define MAX_TITLE_LEN NK_MAX_TITLE_LEN
/* Why the backup before play failed, and the library's notice about it: the game's title, that reason
   and the sentence around them (ADAPTER_SAVE_BACKUP_FAILED_FORMAT), whole. */
#define PLAYER_SAVE_BACKUP_ERROR_MAX (NK_MAX_PATH + 256)
#define PLAYER_SAVE_BACKUP_NOTICE_MAX (MAX_TITLE_LEN + PLAYER_SAVE_BACKUP_ERROR_MAX + 160)
#define MAX_PATH_LEN NK_MAX_PATH
#define MAX_DISC_ID_LEN NK_MAX_DISC_ID_LEN
#define MAX_SHOWCASE_GAMES 8
/* A launcher theme id and the unlocks kept (LAUNCHER_THEME_ID_MAX and
   LAUNCHER_THEME_UNLOCK_MAX in src/player/ui/launcher_themes.h, which checks they match). */
#define PLAYER_THEME_ID_MAX 24
#define PLAYER_THEME_UNLOCK_MAX 8
/* The rows a game's page lists: every achievement of a set this large, the rest counted. */
#define PLAYER_ACHIEVEMENTS_LIST_MAX 256u
#define PLAYER_ACHIEVEMENT_TITLE_MAX 128u
#define PLAYER_ACHIEVEMENT_DESCRIPTION_MAX 192u
#define PLAYER_ACHIEVEMENT_BADGE_NAME_MAX 8u

struct NkUiImage;
/* One achievement as the game's page lists it. The text is the bridge's, already cleaned. */
typedef struct PlayerAchievementRow {
    char title[PLAYER_ACHIEVEMENT_TITLE_MAX];
    char description[PLAYER_ACHIEVEMENT_DESCRIPTION_MAX];
    char badge_name[PLAYER_ACHIEVEMENT_BADGE_NAME_MAX]; /* "" when the set gave none usable */
    uint32_t points;
    bool unlocked;
    /* The badge picture for this row's state, decoded, or NULL while there is none: the page
       draws its own icon then. The player's badge store owns it (src/player/main.c). */
    const struct NkUiImage *badge;
} PlayerAchievementRow;

/* ---- RetroAchievements badge pictures (#1316) -------------------------------------------
 * The player keeps the decoded pictures of one run in PLAYER_ACH_BADGE_SLOTS slots
 * (src/player/main.c holds each slot's picture beside it) and their files in its badge folder,
 * at most PLAYER_ACH_BADGE_CACHE_FILES_MAX of them. */
#define PLAYER_ACH_BADGE_SLOTS 512u
#define PLAYER_ACH_BADGE_CACHE_FILES_MAX 2048u
typedef enum {
    PLAYER_ACH_BADGE_FREE = 0,
    PLAYER_ACH_BADGE_ASKED,  /* requested from the bridge, no answer yet */
    PLAYER_ACH_BADGE_SHOWN,  /* decoded: the page shows it */
    PLAYER_ACH_BADGE_FAILED  /* tried this run: the page draws its own icon */
} PlayerAchBadgeState;
typedef struct PlayerAchBadgeSlot {
    char name[PLAYER_ACHIEVEMENT_BADGE_NAME_MAX];
    bool locked; /* the "_lock" picture */
    PlayerAchBadgeState state;
} PlayerAchBadgeSlot;

/* The slot holding name's picture in that state, or slot_count when none does. */
size_t player_ach_badge_find(const PlayerAchBadgeSlot *slots, size_t slot_count,
                             const char *name, bool locked);
/* Whether a page of these rows uses name's picture in that state: a locked row its "_lock"
 * picture and its unlocked one (the in-game toast shows that one when it unlocks), an unlocked
 * row its unlocked one. */
bool player_ach_badge_in_use(const PlayerAchievementRow *rows, size_t row_count,
                             const char *name, bool locked);
/* A new list (a game's rows, or none): every slot it does not use is freed, and released[i] is
 * set for each slot freed so the caller frees its picture (released may be NULL when no slot
 * holds one). Returns how many were freed. The pictures stay in the badge folder, so a game's
 * page opened again reads them from this PC. */
size_t player_ach_badges_release_unused(PlayerAchBadgeSlot *slots, size_t slot_count,
                                        const PlayerAchievementRow *rows, size_t row_count,
                                        bool *released);
/* The next picture the rows lack, in the order the page wants them: each row's own state
 * first, then the unlocked picture of each locked row. False when no slot is missing one. */
bool player_ach_badge_next(const PlayerAchievementRow *rows, size_t row_count,
                           const PlayerAchBadgeSlot *slots, size_t slot_count,
                           size_t *out_row, bool *out_locked);
/* A free slot, or slot_count when every slot is in use. */
size_t player_ach_badge_free_slot(const PlayerAchBadgeSlot *slots, size_t slot_count);

/* The badge folder. player_ach_badge_cache_open removes the "*.part" files an interrupted
 * write left (they would count toward the folder's limit) and returns how many it removed. */
size_t player_ach_badge_cache_open(const char *dir);
/* Whether a picture's bytes are a badge the player can show (it decodes them). */
typedef bool (*PlayerAchBadgeCheck)(const uint8_t *bytes, size_t size, void *context);
typedef enum {
    PLAYER_ACH_BADGE_CACHE_MISSING = 0, /* no file, or it could not be read */
    PLAYER_ACH_BADGE_CACHE_HIT,         /* *out holds the file's bytes (the caller frees them) */
    PLAYER_ACH_BADGE_CACHE_REMOVED      /* the file failed check and was removed */
} PlayerAchBadgeCacheRead;
/* Reads dir/file, at most max_bytes. A file that is larger or fails check is removed, so the
 * picture is asked for again. */
PlayerAchBadgeCacheRead player_ach_badge_cache_read(const char *dir, const char *file,
                                                    size_t max_bytes, PlayerAchBadgeCheck check,
                                                    void *context, uint8_t **out,
                                                    size_t *out_size);
/* Keeps bytes as dir/file: written to dir/file.part, put on the disk, then renamed over
 * dir/file. Not written when the folder already holds max_files files. False when nothing was
 * kept; no ".part" file is left then. */
bool player_ach_badge_cache_write(const char *dir, const char *file, const uint8_t *bytes,
                                  size_t size, size_t max_files);

typedef enum {
    VIEW_LIBRARY = 0,
    VIEW_INSPECTING,
    VIEW_SUPPORTED_TITLE,
    VIEW_EXPERIMENTAL_TITLE,
    VIEW_UNSUPPORTED_TITLE,
    VIEW_SETTINGS,
    VIEW_ERROR,
    VIEW_SETUP_WIZARD,
    /* Dedicated post-staging library state. It renders the normal library
       card, but lets tests and the event loop distinguish a newly completed
       setup transaction from an ordinary library visit. */
    PLAYER_VIEW_READY_LIBRARY,
    VIEW_CONTROLLER_SETTINGS,
    VIEW_BUILDING_PACKAGE,
    VIEW_PREREQ_CONSENT,
    VIEW_PREREQ_PROGRESS,
    VIEW_PREREQ_ABOUT,
    VIEW_CONFIRM_REMOVE_TOOLS,
    VIEW_ONLINE_SETTINGS,   /* Settings > Online and developer options */
    VIEW_ONLINE_PLAY_SETTINGS, /* Settings > Online play: community ad hoc relay (#1139) */
    VIEW_BUILD_CACHE,       /* Settings > Build tools and cache (#1306) */
    VIEW_DEVELOPER_LOG,     /* the developer log panel (developer mode, F12) */
    VIEW_PSP_FONTS,         /* Settings > PSP fonts: import your PSP's own fonts */
    VIEW_UPDATES,           /* Settings > Updates: check for and fetch a newer version */
    VIEW_CONFIRM_FACTORY_RESET, /* Settings > Factory reset: what moves aside */
    VIEW_ACCESSIBILITY_SETTINGS, /* Settings > Accessibility: size, contrast, motion */
    VIEW_ACE_SETTINGS,          /* Settings > Enhanced, the library's or one title's (#2055) */
    VIEW_PROBLEM_REPORT,        /* Settings > Problem report (#1849) */
    VIEW_ONLINE_PLAY_CARD,      /* Settings > Online play: the consent card (#1139) */
    VIEW_ONLINE_PLAY_SERVERS,   /* Settings > Online play: the server picker */
    VIEW_ACHIEVEMENTS_CARD,     /* Settings > Online and developer: RetroAchievements' consent
                                   card (#1316) */
    VIEW_ACHIEVEMENTS_SIGN_IN,  /* RetroAchievements' sign-in form (#1316) */
    VIEW_CHEAT_DB,
    VIEW_CHEAT_DB_CONFIRM,
    VIEW_CHEAT_DB_BUSY,
    VIEW_ONLINE_CHECK           /* Settings > Online and developer: Check online features (#4759).
                                   Last value; the UI harness's view mask has 64 bits. */
} PlayerView;

/* The most folders a factory reset moves (player_app_factory_reset_folders). */
#define PLAYER_FACTORY_RESET_FOLDERS 5

/* What the factory reset's second question knows of the space it frees. */
typedef enum {
    PLAYER_FACTORY_DELETE_MEASURING = 0,
    PLAYER_FACTORY_DELETE_UNKNOWN,
    PLAYER_FACTORY_DELETE_MEASURED
} PlayerFactoryDeleteSize;

/* "Check online features" (#4759): one line per feature that goes online, in this order. */
typedef enum {
    PLAYER_ONLINE_CHECK_ONLINE_PLAY = 0,
    PLAYER_ONLINE_CHECK_COVER_ART,
    PLAYER_ONLINE_CHECK_CHEAT_DB,
    PLAYER_ONLINE_CHECK_ACHIEVEMENTS,
    PLAYER_ONLINE_CHECK_NEWS,
    PLAYER_ONLINE_CHECK_UPDATES,
    PLAYER_ONLINE_CHECK_COUNT
} PlayerOnlineCheckFeature;

typedef enum {
    PLAYER_ONLINE_CHECK_OFF = 0,        /* the feature is off: never contacted */
    PLAYER_ONLINE_CHECK_NO_DATABASE,    /* off: Cheats is on, but DOWNLOAD fetched no database */
    PLAYER_ONLINE_CHECK_OFFLINE,        /* on, but Go offline is too (#4959): never contacted */
    PLAYER_ONLINE_CHECK_READY,          /* on, not checked yet */
    PLAYER_ONLINE_CHECK_RUNNING,
    PLAYER_ONLINE_CHECK_OK,
    PLAYER_ONLINE_CHECK_NOT_SIGNED_IN,  /* Achievements without a stored sign-in: nothing sent */
    PLAYER_ONLINE_CHECK_UNAVAILABLE,    /* this device cannot run it: nothing sent */
    PLAYER_ONLINE_CHECK_NO_CLIENT,      /* Linux: no libcurl to use; nothing sent */
    PLAYER_ONLINE_CHECK_LOCAL_CURL,     /* Linux: a libcurl beside the program; nothing sent */
    PLAYER_ONLINE_CHECK_NOT_REACHED,
    PLAYER_ONLINE_CHECK_BAD_ANSWER,
    PLAYER_ONLINE_CHECK_TIMED_OUT,
    PLAYER_ONLINE_CHECK_CANCELLED,
    PLAYER_ONLINE_CHECK_NOT_STARTED     /* no worker could start */
} PlayerOnlineCheckState;

typedef struct {
    PlayerOnlineCheckState state;
    char detail[160];                   /* a failure's code and reason, shown small; "" else */
} PlayerOnlineCheckLine;

/* "255.255.255.255/32" and its terminator. */
#define PLAYER_LOCAL_PLAY_ADDRESS_MAX 20u

typedef enum {
    STATUS_UNIDENTIFIED = NK_STATUS_UNIDENTIFIED,
    STATUS_IDENTIFIED = NK_STATUS_IDENTIFIED,
    STATUS_SUPPORTED_PREPARATION = NK_STATUS_SUPPORTED_PREPARATION,
    STATUS_PREPARED = NK_STATUS_PREPARED,
    STATUS_BOOTS = NK_STATUS_BOOTS,
    STATUS_PLAYABLE = NK_STATUS_PLAYABLE,
    STATUS_VERIFIED = NK_STATUS_VERIFIED
} GameSupportStatus;

typedef NkGameEntry GameRecord;

/* A library position is valid only until the next sync. Two images can share a disc ID. */
typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char iso_path[NK_MAX_PATH];
} PlayerGameIdentity;

/* Why the backup before a removal cannot be made (#5807). A save that cannot be read, or that
   changed while it was read, is none of these: another program may be using it. */
typedef enum {
    PLAYER_NO_BACKUP_NONE = 0,
    PLAYER_NO_BACKUP_DRIVE_FULL,
    PLAYER_NO_BACKUP_TOO_BIG,     /* past what one backup holds, NK_ZIP_MAX_* */
    PLAYER_NO_BACKUP_NAME,        /* a file name a backup cannot hold */
    PLAYER_NO_BACKUP_FOLDER,      /* the backup folder cannot be made or written to */
    PLAYER_NO_BACKUP_UNCHECKED    /* it was written, but could not be read back or confirmed */
} PlayerNoBackup;

/* The question a removal leaves for the launcher to ask, once `why` is set. */
typedef struct {
    PlayerNoBackup why;
    PlayerGameIdentity game;
    unsigned also;                /* the PLAYER_REMOVE_ALSO_* the removal was asked with */
} PlayerRemoveAsk;

/* Requested client-area geometry in SDL screen/window coordinate units. */
typedef struct {
    int x;
    int y;
    int width;
    int height;
} PlayerWindowRect;

/* Window decoration sizes in the same coordinate units as PlayerWindowRect. */
typedef struct {
    int top;
    int left;
    int bottom;
    int right;
} PlayerWindowFrame;

/* The launcher's design size, and the range of output pixels per layout unit
   the UI (and its font rasteriser) is drawn at. */
#define PLAYER_UI_DESIGN_WIDTH 1280
#define PLAYER_UI_DESIGN_HEIGHT 720
#define PLAYER_UI_MIN_SCALE 0.25f
#define PLAYER_UI_MAX_SCALE 8.0f

typedef enum {
    PLAYER_CLOSE_QUIT = 0,
    PLAYER_CLOSE_CONFIRM_REQUIRED
} PlayerCloseDecision;

/* What Play online needs to know of a game's packages (#5842). It starts the original game's
   package, which is not the one PLAY starts while the game's page is on Ace. */
typedef struct {
    unsigned missing;
    char builder[64];
    uint64_t previous_bytes;
    bool can_remove_previous;
    bool can_go_back;
    bool selected_ad_hoc;        /* the package PLAY starts: usable, and it imports ad hoc play */
    bool original_available;     /* the original game's package is there and usable */
    bool original_ad_hoc;
    char original_identity[65];  /* the package files original_* was read from; "" when unread */
} PlayerOnlinePackageFacts;

typedef enum {
    PLAYER_PLAY_ONLINE_NONE = 0,  /* no ad hoc play, or nothing says so: no button */
    PLAYER_PLAY_ONLINE_READY,     /* the original game's package is there */
    PLAYER_PLAY_ONLINE_BUILD      /* only the Ace package is there: the original is built first */
} PlayerPlayOnline;

typedef struct {
    bool status_valid;
    bool identity_valid;
    bool validation_pending;
    bool validation_failed;
    bool explicit_retry_pending;
    bool runtime_available;
    bool is_showcase_package;
    char disc_id[MAX_DISC_ID_LEN];
    char title_id[64];
    char selected_executable[MAX_PATH_LEN];
    /* The package variant the status is for (GameRecord.enhancement_package_id):
       the authentic package's status never answers for the enhanced build. */
    char enhancement_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    char package_identity[65];
    /* The package's runtime source commit line for the problem report (#2875), e.g.
     * "<40 hex> (install record)" or "unknown (reason)"; empty when not recorded. */
    char runtime_source[192];
    char built_with[48];
    NkRuntimePackageStatus status;
    uint64_t last_checked_ms;
    /* Why the package is not usable, as the validator said it (may be empty). */
    char reason[256];
    PlayerOnlinePackageFacts online;
} PlayerRuntimePackageCacheEntry;

/* A worker-create failure has no validator result to keep in the cache. Keep
 * that unresolved state in a bounded, title-keyed side record so a successful
 * validation of another title can invalidate the cache without making this
 * title look like MISSING. The key includes the selected executable because a
 * title may legitimately switch between EBOOT.BIN and a fallback. */
typedef struct {
    bool valid;
    bool is_showcase_package;
    char disc_id[MAX_DISC_ID_LEN];
    char title_id[64];
    char selected_executable[MAX_PATH_LEN];
    char enhancement_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    uint32_t failure_count;
    uint64_t retry_after_ms;
} PlayerRuntimePackageWorkerFailure;

/* The player and runtime are offline by default (AGENTS.md section 5). Later
 * opt-in modes ("lan", "online") get their own values; a value this build does
 * not know always reads back as offline, never as something more permissive. */
typedef enum {
    NK_NETWORK_MODE_OFFLINE = 0
} NkNetworkMode;

/* An accessibility setting that follows the operating system's own preference
 * until the user picks On or Off. Saved as "auto", "on" or "off". */
typedef enum {
    PLAYER_SYSTEM_CHOICE_AUTO = 0,
    PLAYER_SYSTEM_CHOICE_ON,
    PLAYER_SYSTEM_CHOICE_OFF
} PlayerSystemChoice;

/* The order of the library's grid. Saved as "played", "name" or "added". */
typedef enum {
    PLAYER_LIBRARY_SORT_PLAYED = 0,  /* most recently played first; never played last */
    PLAYER_LIBRARY_SORT_NAME,        /* by name, A to Z */
    PLAYER_LIBRARY_SORT_ADDED,       /* most recently added first */
    PLAYER_LIBRARY_SORT_COUNT
} PlayerLibrarySort;

/* A PSP disc ID as the settings file keeps it: four letters, five digits, NUL. */
#define PLAYER_DISC_ID_KEY_LEN 10

/* A title's 60 FPS game-logic enhancement package (docs/ENHANCEMENT_CONTRACT.md
 * section 9): <user data>/enhancements/<disc ID, lowercase>-60hz.json, else the
 * published package the source tree ships at assets/enhancements/ (section 5.1). */
typedef struct {
    /* The file parses, its id is a valid package name
       (nk_title_manifest_enhancement_id_valid) and its target_title_id is the
       title's own. */
    bool available;
    char package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* The file read is the shipped published package, not one in the user's
       data folder. */
    bool shipped;
    /* The package is experimental: true unless it is the usable shipped package and
       declares "experimental": false (docs/ENHANCEMENT_CONTRACT.md section 9.10). A
       file in the user's data folder stays experimental whatever it declares. */
    bool experimental;
    /* Why a file that exists cannot be used; empty when there is no file or it
       is usable. */
    char problem[160];
    /* The title's culling package (section 11.3.6), read the same way from
       <disc ID, lowercase>-cull.json: it parses, its category is
       guest_memory_code_hook, its id is a valid package name other than the
       timing package's, and its target_title_id is the title's own. An Ace
       launch with Wider culling on builds and launches with it (section 9.9). */
    bool cull_available;
    bool cull_offers_ace; /* A versioned hook with a switch the player knows. */
    char cull_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    bool cull_shipped;
    char cull_problem[160];
    /* Both packages are usable, but not together: a culling site has the id or the
       instruction of one of the timing package's sites, which the package build refuses
       (section 9.9). Each still works without the other. */
    bool cull_conflict;
    /* The named switches the timing package declares (section 9.8, "ace_parts"): a game's
       page offers Short waits and Soft shadows only where its own package has them. */
    bool has_load_waits;
    bool has_soft_shadows;
    /* Files in the user's enhancements folder named for this disc that Nakagawa does not
       read: how many, and the first by name (cut to fit). */
    int unread_count;
    char unread_file[96];
} PlayerTitleEnhancement;

/* The three play modes (docs/ENHANCEMENT_CONTRACT.md section 10, #2055). Authentic is the
   game as released; Enhanced adds the parts that work for every game; Ace is Enhanced plus the
   improvements made for that game (today its 60 FPS game logic package). The library's default
   is Authentic or Enhanced; a title follows it or chooses one of the three for itself. The
   launcher resolves the choice into the one SR_ACE line a launch exports (src/rt/ace.h keeps
   the internal name). */
typedef enum {
    PLAYER_PLAY_LIBRARY = 0,   /* a title's choice only: follow the library's default */
    PLAYER_PLAY_AUTHENTIC,     /* everything off, 60 FPS game logic included */
    PLAYER_PLAY_ENHANCED,
    PLAYER_PLAY_ACE            /* offered only for a title with a usable package */
} PlayerPlayMode;

/* Enhanced's parts. Each is one row of player_enhanced_part(), and the enum's order is the
   Enhanced pages' row order and the settings file's order, so a new part is appended at the end.
   The SR_ACE line has its own fixed key order (ace_format's; player_play_launch_line writes the
   later keys, stick to cull, in that order after the others), where a part that the line carries
   takes its place. A part's value 0 is off. */
typedef enum {
    PLAYER_PART_FILTERING = 0, /* texture filtering: 0, 2, 4, 8 or 16 */
    PLAYER_PART_TEXT,          /* crisp system text (the on-screen keyboard): 0 or 1 */
    PLAYER_PART_READOUT,       /* the speed readout: 0 or 1 */
    PLAYER_PART_NOTICE,        /* the in-game badge at start: 0 or 1 */
    PLAYER_PART_WIDE,          /* widescreen Fill (#1881): 0 off, 1 fill */
    PLAYER_PART_SMOOTH,        /* smooth motion (#1272): 0 off, 1 x2, 2 match */
    PLAYER_PART_SAS,           /* band-limited SAS resampling (#2054, section 11.3.1): 0 off, 1 sinc */
    PLAYER_PART_TESS,          /* finer Bezier and spline patches (#2053, section 11.3.7): 0 off, or the
                                  factor 2, 3 or 4. Off in a fresh file; alters GE timing */
    PLAYER_PART_CULL,          /* wider culling (section 11.3.6): 0 off, 1 on. A title's own culling is
                                  widened to Widescreen's wings; a title without a package ignores it */
    PLAYER_PART_UPSCALE,       /* the presentation upscaler (#2122): 0 off, 1 FSR 1. It reaches the
                                  runtime as SR_PRESENT_UPSCALE (NkRuntimeConfig.present_upscale),
                                  not in the SR_ACE line */
    PLAYER_PART_STICK,         /* stick dead-zone remap (section 11.3.11): 0 off, 1 on. Acts only for a
                                  title whose catalog entry declares a stick dead zone. Appended: the
                                  enum fixes the Settings > Enhanced rows and the saved order; the Ace
                                  line still writes stick before cull */
    PLAYER_PART_LOAD,          /* loading speed: 0 off, 1 fast (Ace package waits), 2 auto
                                  (silent disc loads in Enhanced or Ace) */
    PLAYER_PART_TWIN,          /* full 32-bit colour, the host twin (#2050, section 10.11): 0 off, 1 on.
                                  Appended; the Ace line writes twin after tess */
    PLAYER_PART_SSAA,          /* supersampling (#2073, section 10.21): 0 off, or the factor 2 or 4 per
                                  axis on top of the render scale, or PLAYER_SSAA_4_ANYWAY. Host
                                  presentation only; off in a fresh file and in every preset. 4 runs
                                  at 2 at a render scale of 3x and above (player_ssaa_factor) */
    PLAYER_PART_MIPS,          /* host-built mip chains (section 11.3.8): 0 off, 1 on. Appended; the
                                  SR_ACE line carries mips=on, right after twin, only when on; off in
                                  a fresh file */
    PLAYER_PART_TEXPACK,       /* the title's texture pack (#1880, contract 11.3.4): 0 off, 1 on. In
                                  effect only for a title with a pack chosen (PlayerTitlePack); the
                                  line carries texpack=on and the folder reaches the runtime as
                                  SR_TEX_REPLACE (NkRuntimeConfig.texpack_dir) */
    PLAYER_PART_PAD,           /* late pad sampling (section 11.3.9): 0 off, 1 late. Each 60 FPS logic
                                  update starts nearer its VBLANK deadline; a title without a 60 FPS
                                  logic package ignores it. Appended; the Ace line writes pad after
                                  texpack, before cull */
    PLAYER_PART_SHADOW,        /* soft shadows (section 11.3.13): 0 off, 1 soft. A title's declared blob
                                  shadows get soft edges; Ace only, and a title whose package declares
                                  none ignores it. Appended after pad; the Ace line writes shadow after
                                  pad, before cull */
    PLAYER_PART_PEAK,          /* unclipped sound (#2137, section 10.22): 0 off, 1 limit. The host plays
                                  SAS mixes unsaturated, through a true-peak limiter; the guest's SAS
                                  bytes are the PSP's. Enhanced and Ace; off in a fresh file and in
                                  every preset. Appended; the Ace line writes peak after ssaa, before
                                  texpack */
    PLAYER_PART_TEXSCALE,      /* texture scaling, xBRZ (#1273, sections 10.10 and 11.3.3): 0 off, or the
                                  factor 2 to 6. Guest-visible; off in a fresh file and in every preset.
                                  Appended; the line carries texscale=<factor> after shadow,
                                  before cull, in either tier, only when on */
    PLAYER_PART_SMART2D,       /* the smart 2D filter (#1273, sections 10.10 and 11.3.3): 0 off, 1 on.
                                  Guest-visible; off in a fresh file and in every preset. Appended; the
                                  line carries smart2d=on after texscale, before cull, only when on */
    PLAYER_PART_DEPTH,         /* the 32-bit host depth buffer (#2051, sections 10.20 and 11.3.12): 0 off
                                  (the PSP's 16 bits), 1 on. Guest-visible; off in a fresh file and in
                                  every preset. Appended; the line carries depth=32 after load, before
                                  ssaa, in either tier, only when on */
    PLAYER_PART_WIDE_SHAPE,    /* widescreen Fill picture shape (#4966, contract 10.8): 0 adaptive
                                  (follow the window), 1 = 16:9, 2 = 21:9, 3 = 32:9. Shown only when
                                  Widescreen is on; the line carries wideshape=<shape> after smart2d,
                                  before cull, only when Widescreen is on and a fixed shape is chosen */
    PLAYER_PART_LATENCY,       /* low latency (#2299, section 10.26): 0 off, 1 on. Host presentation only;
                                  off in a fresh file and in every preset. It reaches the runtime as
                                  SR_LOW_LATENCY (NkRuntimeConfig.low_latency), not in the SR_ACE line */
    PLAYER_PART_HDR,           /* HDR output (#2298, section 10.27): 0 off, or the luminance of white in
                                  cd/m2 (200, 300 or 400). Host presentation only; off in a fresh file and in
                                  every preset. It reaches the runtime as SR_HDR (NkRuntimeConfig.hdr_nits) */
    PLAYER_PART_FF_SPEED,      /* fast forward's speed (#2579, contract 10.15): 0 the default 3x, else
                                  2, 4, 5, 6 or 8. Host presentation speed only; it reaches the runtime
                                  as SR_FAST_FORWARD_SPEED (NkRuntimeConfig.fast_forward_speed), not in
                                  the SR_ACE line */
    PLAYER_PART_LINES,         /* smooth lines (sections 10.29 and 11.3.14): 0 off, 1 smooth. Guest-visible;
                                  Ace only; off in a fresh file and in every preset. Appended; the Ace line
                                  writes lines after wideshape, before cull */
    PLAYER_PART_GLYPHS,        /* sharp game text (#2110, sections 10.13 and 11.3.5): 0 off, 1 on. The
                                  GE rebuilds small 1:1 text sprites at the render scale. Guest-visible;
                                  off in a fresh file and in every preset. Appended; the line carries
                                  glyphs=on after peak, before texpack, in either tier, only when on */
    PLAYER_PART_MOVIE,         /* the movie upscaler (#2111, section 2.2): 0 off, 1 FSR 1, 2 Anime4K. Host
                                  presentation only; off in a fresh file and in every preset. It reaches
                                  the runtime as SR_MOVIE_UPSCALE (NkRuntimeConfig.movie_upscale), not in
                                  the SR_ACE line */
    PLAYER_PART_CAPTIONS,      /* movie captions (section 10.28), off by default */
    PLAYER_PART_COUNT
} PlayerEnhancedPart;

typedef struct {
    const char *key;            /* the settings.json and SR_ACE key */
    const char *name;           /* the row's name: "Texture filtering" */
    const char *sentence;       /* what it does and what it costs, beside the row */
    int value_count;
    const int *values;          /* in the order a row cycles them; each part has 0 (off) */
    const char *const *labels;  /* the row's word for each value: "16x", "On", "Off" */
    const char *const *words;   /* the SR_ACE and settings.json word for each value */
    int fresh;                  /* the value a new settings file starts with */
    bool ace_only;              /* acts only in Ace: a game's page tags its row "Ace only" and
                                   dims it outside Ace */
} PlayerEnhancedPartInfo;

/* The library's choice. The parts' values are kept while the default is Authentic. */
typedef struct {
    PlayerPlayMode library;    /* PLAYER_PLAY_AUTHENTIC (the default) or PLAYER_PLAY_ENHANCED */
    int part[PLAYER_PART_COUNT];
} PlayerEnhancedSettings;

typedef enum {
    PLAYER_ACE_OFFER_NONE,
    PLAYER_ACE_OFFER_PENDING,
    PLAYER_ACE_OFFER_SHOWN
} PlayerAceOffer;

/* A title's own choices and whether it has had its introduction to Ace. */
typedef struct {
    char key[PLAYER_DISC_ID_KEY_LEN];
    PlayerPlayMode mode;
    int part[PLAYER_PART_COUNT];   /* -1 follows the library, else one of the part's values */
    /* Ace's own parts, each -1 (on, the default) or 0 (off for this title). */
    int logic_60;                  /* the title's 60 FPS game logic package */
    int render_scale;              /* the scale its Enhanced and Ace sessions draw at, 1 to 4 or 8, set on
                                      its page or kept from its pause menu (#3391); 0 follows the
                                      library (player_settings_enhanced_render_scale) */
    PlayerAceOffer ace_offer;
} PlayerTitlePlay;

/* A title's texture pack (docs/ENHANCEMENT_CONTRACT.md 10.12): the folder the player chose for it,
   kept in settings.json's "texture_packs" map by disc ID. The folder is the player's own; the
   project ships no pack. At most PLAYER_MAX_TITLE_PACKS titles have one: choosing one more says
   so and stores nothing. */
#define PLAYER_MAX_TITLE_PACKS 256
typedef struct {
    char key[PLAYER_DISC_ID_KEY_LEN];
    char path[NK_MAX_PATH];
} PlayerTitlePack;

/* What a pack holds, as the title's page shows it, from reading it the way the runtime does
   (src/rt/texrepl.h). A pack that fails that reading is refused whole, never half-applied. */
typedef struct {
    bool ok;
    char name[128];        /* the folder's own name */
    size_t textures;       /* the textures it lists, replacements and "leave alone" lines alike */
    size_t notes;          /* what it holds that this build reads and does not apply */
    size_t missing;        /* the images it names that are not in it; counted for a title's page only */
    char error[256];       /* why it was refused, when !ok */
    char other_game[16];   /* refused as made for another game: the first disc ID its [games] lists */
} PlayerTexturePackInfo;

/* What a title launches with (player_play_resolve). */
typedef struct {
    PlayerPlayMode chosen;     /* the title's own choice; LIBRARY when it follows */
    PlayerPlayMode mode;       /* in effect: AUTHENTIC, ENHANCED or ACE */
    bool on;                   /* Enhanced or Ace: the launch line is not "off" */
    int part[PLAYER_PART_COUNT];
    bool logic_60;             /* Ace with its 60 FPS game logic on (the package may be gone) */
    int stick_counts;          /* the square stick dead zone the title's catalog entry declares
                                  (NkTitleEntry.analog_dead_zone_counts), 0 when none */
    int render_scale;          /* the render scale the session runs at, when on: the title's own,
                                  else player_settings_enhanced_render_scale; 1 in Performance mode */
    bool ssaa_lowered;         /* Supersampling 4x was chosen, without 4x anyway, at a render scale
                                  of 3x and above: part[PLAYER_PART_SSAA] is 2 (player_ssaa_factor) */
} PlayerPlayResolved;

/* Supersampling's "4x anyway" (owner, 2026-11-15): 4x kept at a render scale of 3x and above, where
   plain 4x runs at 2x. A value no factor has; settings.json writes it "4-anyway". */
#define PLAYER_SSAA_4_ANYWAY 0x104
/* The render scales from which plain 4x runs at 2x: 3x and 4x make the twin 9 to 16 times the
   pixels of 1x before supersampling multiplies them by 16 (contract section 10.21, Cost). */
#define PLAYER_SSAA_GUARD_SCALE 3

#define PLAYER_SAVE_BACKUP_KEEP_MAX 20

typedef struct {
    int resolution_scale; /* 1 = Native 480x272, 2 = 2x Vita, 3 = 3x 720p, 4 = 4x 1080p, 8 = 8x 4K. For Enhanced
                             and Ace sessions: an Authentic one always draws at 1x (#6091) */
    int present_scaling;  /* NK_PRESENT_SCALING_*: how the game window scales its frames */
    bool fullscreen;
    bool launcher_fullscreen;
    bool vsync;
    bool gpu_kill_variants, gpu_kill_variants_set;
    bool gpu_prewarm, gpu_prewarm_set;
    bool gpu_startup_check, gpu_startup_check_set;
    /* A game pauses when the player goes to another window (#5865): "pause_in_background" in
       settings.json, off by default. Not on Android, where leaving the app pauses already. */
    bool pause_in_background;
    /* PLAYER_PRESET_*: the graphics preset chosen (#2150), for Enhanced and Ace sessions
       only. Editing a row it sets makes it Custom. */
    int graphics_preset;
    /* Performance mode (#5339), "performance_mode" in settings.json: an overlay that holds the
       extras off while it is on. The choices it holds stay as the player made them. */
    bool performance_mode;
    int fps_cap;          /* -1 = PSP scanout, 0 = uncapped host presentation */
    int master_volume;    /* 0..100 */
    /* Launcher accessibility (Settings > Accessibility). Reduce motion holds the
       waves still and turns pulses and sweeps into cuts; high-contrast focus
       draws the white-and-black ring. Read them through player_app_reduce_motion
       and player_app_high_contrast_focus, which resolve AUTO. */
    PlayerSystemChoice reduce_motion_choice;
    PlayerSystemChoice high_contrast_choice;
    /* A pad's east button selects in Nakagawa's menus and its south one goes back:
       "confirm_button" in settings.json, "south" (the default) or "east" (#2576). A game's
       buttons and the PSP's own dialogs never follow it. */
    bool confirm_east;
    int interface_size_pct; /* 0 = automatic (the display's scale), or 100, 125, 150, 200 */
    int text_size_pct;      /* 100 Standard, 125 Large, 150 Larger, 200 Largest: the type only */
    bool ui_sounds;       /* launcher move/confirm/back sounds; off by default */
    /* Launcher background music (#2207): off by default, at its own level, apart
       from the game's volume, as the menu sounds are. */
    bool launcher_music;
    int launcher_music_volume; /* 0..100 */
    int save_backup_keep;      /* before-launch backups per title, 0 switches them off */
    /* A game's own startup clip on its page (its disc's PSP_GAME/SND0.AT3), at the
       Music volume (player_ui_snd0.h): "launcher_game_music" in settings.json, on by
       default, as a PSP's home menu plays it. */
    bool launcher_game_music;
    bool skip_android_build_note; /* only the introduction, never the export checks */
    /* The launcher's colour theme (src/player/ui/launcher_themes.h): the id chosen, "" for
       none (the launcher picks), and the unlocks found (the classic cheat code's "wave").
       "launcher_theme" and "theme_unlocks" in settings.json, additions to schema version 2
       as text_size is; an id is lower-case letters, digits and '-'. Launcher-only: no game
       reads them. */
    char launcher_theme[PLAYER_THEME_ID_MAX];
    char theme_unlocks[PLAYER_THEME_UNLOCK_MAX][PLAYER_THEME_ID_MAX];
    int theme_unlock_count;
    PlayerLibrarySort library_sort;
    int icon_size; /* 0 large, 1 medium, 2 small */
    bool moving_icons;
    bool launcher_window_maximized;
    bool launcher_window_position_valid;
    int launcher_window_x;
    int launcher_window_y;
    int launcher_window_width;
    int launcher_window_height;
    char controller_name[64];
    bool controller_connected;
    NkNetworkMode network_mode; /* reserved master switch; offline is the only mode today */
    /* Online and developer options (docs/ONLINE_FEATURES.md). Each shipped online feature
       has its own opt-in. The reserved network_mode remains offline. */
    bool online_news;      /* About news card, off by default */
    bool online_reports;   /* reserved for in-player reports, off by default */
    bool developer_mode;   /* shows the developer log panel (F12, Select + R) */
    /* Opt-in ad hoc online play (#1139): off by default, never enabled by
       network_mode or inherited environment. Stores a validated community relay
       server (preset or host[:port]). */
    bool online_play;
    char online_play_server[NK_ADHOC_SERVER_MAX_LEN + 1u];
    /* The server the player chose TURN ON for on the consent card. Online play is on only
       while it names online_play_server: a server the card did not name never connects. */
    char online_play_consent[NK_ADHOC_SERVER_MAX_LEN + 1u];
    /* TURN ON was chosen on a card that also said a game's start asks GitHub for a newer
       version (#5839). False for a yes from before that sentence: the card shows once more. */
    bool online_play_update_check;
    /* The launch-time GitHub permission card was answered, including NOT NOW. */
    bool online_play_update_question_asked;
    uint32_t online_play_consent_card; /* the version of that card (PLAYER_ONLINE_PLAY_CARD) */
    /* Added to the game's ports on the wire (0-65535, default NK_RELAY_PORT_OFFSET).
       Players who want to play together need the same value. */
    uint32_t online_play_port_offset;
    /* "Play with PSP and PPSSPP players" (#4952), for Online play and Local play: on by
       default. Off, a game sees only Nakagawa players whose game has the same build. */
    bool multiplayer_cross_play;
    /* Local play (#4085, Experimental): off by default. local_play_address names the room:
       "a.b.c.d/nn", this device's own address and subnet prefix, when it hosts; "a.b.c.d",
       the hosting device's address, when it joins. Local play is on only while
       local_play_consent names local_play_address (the card's TURN ON), and never with
       Online play: turning either on turns the other off. */
    bool local_play;
    char local_play_address[PLAYER_LOCAL_PLAY_ADDRESS_MAX];
    char local_play_consent[PLAYER_LOCAL_PLAY_ADDRESS_MAX];
    uint32_t local_play_consent_card; /* the version of that card; 0: before PLAYER_LOCAL_PLAY_CARD */
    /* The play modes (#2055): "enhanced" and the sparse "title_play" in settings.json,
       additions to schema version 2 as text_size is. A file without them is read from the
       development builds' "ace", "ace_titles" and "enhancement_60hz_discs"
       (docs/ENHANCEMENT_CONTRACT.md section 10.9). A title in Ace launches its enhanced
       build, packages/<disc_id>-enhanced-<id> (section 9), unless its 60 FPS game logic is
       turned off. */
    PlayerEnhancedSettings enhanced;
    PlayerTitlePlay title_play[MAX_LIBRARY_GAMES];
    int title_play_count;
    PlayerTitlePack title_packs[PLAYER_MAX_TITLE_PACKS];
    int title_pack_count;
    /* The games whose page no longer shows the font note (player_app_font_note), by disc ID:
       "font_note_hidden" in settings.json, a list, an addition to schema version 2 as
       text_size is. An older player ignores it. */
    char font_note_hidden[MAX_LIBRARY_GAMES][PLAYER_DISC_ID_KEY_LEN];
    int font_note_hidden_count;
    /* Builds keep the compiled system libraries a disc carries in the data folder and
       reuse them for other games with the same library (#1306). On by default; the
       copies never leave this PC. */
    bool share_system_libraries;
    /* Settings > Build games when added (#4009): a game just added joins the build queue by
       itself. On by default. "build_when_added" in settings.json, an addition to schema version 2
       that an older player ignores. */
    bool build_when_added;
    /* Settings > Build speed: how much of the PC a package build takes (Background,
       Balanced, Fastest). "build_speed" in settings.json, an addition to schema version 2
       as text_size is; a value this build does not know keeps Balanced. */
    PackageBuildSpeed build_speed;
    /* Ask GitHub for a newer version once each time the player starts. Off until
       the user turns it on (AGENTS.md section 5; the button needs no switch). */
    bool check_updates_at_start;
    /* "Tell me when a newer version is out?" was answered, or the switch above was used
       (#5840), so the question is asked once. Missing in a file reads as not asked. */
    bool update_question_asked;
    bool welcome_done;
    /* Discord status (#2259): while a game runs, the Discord app on this PC shows its title,
       play mode and elapsed time. Off by default (owner decision 2026-11-08); it cannot be
       turned on while the build has no Discord application ID (nk_discord_available). */
    bool discord_presence;
    /* RetroAchievements (#1316) is opt-in, off by default, and independent of network_mode. */
    bool achievements_enabled;
    /* Opt-in cover art (#2632): fetch Redump-matched PSP box art from thumbnails.libretro.com
       to the local cache folder. Off by default. */
    bool download_cover_art;
    /* Opt-in Steam artwork (#2810): Find artwork on Add to Steam may ask SteamGridDB with the
       user's own key. False by default; only its consent page turns it on. The key is never in
       these settings or in this file (steam_art_key in main.c). */
    bool steam_artwork;
    /* Cheats (#2639): a launch applies the user's CWCheat file for the title,
       cheats/<DISC-ID>.ini in the user data folder, and the game shows a marker while any
       cheat is on (src/rt/cheats.h). Off by default; an optional "cheats" key in the file. */
    bool cheats;
    /* The installed cheat database came with DOWNLOAD on its page, whose card names GitHub; an
       import clears it. The optional key is "cheat_db_downloaded". Check online features asks
       GitHub about the database only then (player_app_online_check_on). */
    bool cheat_db_downloaded;
    /* The folder the last file picker picked from (Add disc, PSP fonts), where
       the next one opens. Empty on a first run: the pickers then open at the
       Desktop (player_app_picker_start_folder). */
    char picker_folder[MAX_PATH_LEN];
    char collection_folder[NK_MAX_PATH]; /* Look again, only on request */
    /* The player version whose "built by an older Nakagawa" prompt was shown
       (Rebuild all or Later), so it shows once per update. Empty until then. */
    char rebuild_prompt_version[32];
    /* Save locations are not a setting: nk_launch_prepare_session resolves a
       writable per-disc Memory Stick root at launch (SR_MEMSTICK). The settings
       screen shows that real root instead of a configurable dead field. */
    /* The console nickname games read (#2197, src/core/nk_nickname.h): the
       neutral NK_NICKNAME_DEFAULT until the user chooses one, and never taken
       from the PC's user name. Kept only in settings.json. nickname_asked
       records that the first-launch prompt was answered (Save or Skip), so it
       is shown once. */
    char nickname[NK_NICKNAME_MAX_BYTES + 1];
    bool nickname_asked;
    int game_language; /* 0 is automatic, 1..12 are PSP language IDs plus one. */
    int device_language;
} PlayerSettings;

/* Check for updates (update_check.h). Each step runs on its own worker thread,
   started by a click; nothing repeats on its own. */
typedef enum {
    PLAYER_UPDATE_IDLE = 0,
    PLAYER_UPDATE_CHECKING,
    PLAYER_UPDATE_CURRENT,       /* this is the newest version */
    PLAYER_UPDATE_AVAILABLE,     /* a newer version is out */
    PLAYER_UPDATE_DOWNLOADING,
    PLAYER_UPDATE_DOWNLOADED,    /* the checked ZIP is in the downloads folder */
    PLAYER_UPDATE_INSTALLING,
    PLAYER_UPDATE_INSTALLED,     /* unpacked into its own folder */
    PLAYER_UPDATE_FAILED
} PlayerUpdatePhase;

typedef struct {
    PlayerUpdatePhase phase;
    PlayerUpdatePhase failed_step;   /* CHECKING, DOWNLOADING or INSTALLING */
    bool from_start;                 /* the check at start: a failure stays quiet */
    bool from_launch;                /* a game started with Online play on (#5839): quiet too, and
                                        until it answers the page's last result stands */
    bool asked;                      /* a check ran since Nakagawa started, at asked_ms */
    uint64_t asked_ms;
    uint64_t answered_ms;            /* when the last check ended, by its own thread's clock */
    bool notice;                     /* the library says a newer version is out */
    bool can_verify;                 /* this build has an update-signing key to check with */
    bool charge_question;            /* Download waits for a yes: the connection may charge (#5103) */
    NkUpdateCheckResult check;
    uint64_t received_bytes;
    char zip_path[NK_MAX_PATH];
    NkUpdateArchiveIdentity archive_identity;
    char install_dir[NK_MAX_PATH];
    /* The release whose files were refused (nk_update_error_distrusts_release), by its tag,
       until a download of it passes the check or the player closes. Never saved. */
    char refused_tag[sizeof(((NkUpdateRelease *)0)->tag)];
    NkUpdateError error;
} PlayerUpdateState;

/* Starting a game with Online play on (#5839): everyone in a room needs the same version, so the
   event loop first looks whether a newer one is out. It keeps request_launch waiting meanwhile,
   so the launch's one-time choices stay with it, and any end of the request ends this too. */
typedef enum {
    PLAYER_ONLINE_START_NONE = 0,
    PLAYER_ONLINE_START_CARD,        /* the Online play card, for a yes from before it said this */
    PLAYER_ONLINE_START_CHECKING,    /* waiting for the check, never past the limit */
    PLAYER_ONLINE_START_ASKING,      /* "Nakagawa 0.1.2 is out": Update or Play anyway */
    PLAYER_ONLINE_START_CLEARED      /* answered: the game starts */
} PlayerOnlineStartPhase;

typedef struct {
    PlayerOnlineStartPhase phase;
    uint64_t since_ms;               /* when this launch began to wait for the check */
    char played_tag[sizeof(((NkUpdateRelease *)0)->tag)]; /* Play anyway's release, until restart */
} PlayerOnlineStart;

/* The game is held for less than two seconds: the event loop looks every 50 ms. */
#define PLAYER_ONLINE_START_LIMIT_MS 1900u
/* A launch asks GitHub only when no check of any kind ran in the last hour. */
#define PLAYER_ONLINE_START_AGAIN_MS (60u * 60u * 1000u)

/* Whether the release the Updates page shows is the refused one: the page then offers no
   release page and no address, while Download and Check again stay. */
bool player_update_release_refused(const PlayerUpdateState *update);

/* The Updates page after a check or a download that Go offline ended (#4959): no failure, and the
   page as it was before the click, which for a download is the release it offered. A check that
   a game's start began (#5839) cleared nothing, so its page goes back to `before`, the phase that
   check found: a release an earlier check found is still offered there. */
PlayerUpdatePhase player_update_phase_after_go_offline(const PlayerUpdateState *update, bool check,
                                                       PlayerUpdatePhase before);

/* Download was chosen: whether it starts now. On a connection that may charge for data the first
   press only puts the question on the page (charge_question), and the next one starts it. False
   when no update waits to be downloaded. */
bool player_update_download_chosen(PlayerUpdateState *update, bool may_charge);

/* Whether Install can start: a checked download waits for it, or an install of one failed and
   left it in its folder. Install checks the file again first either way. */
bool player_update_can_install(const PlayerUpdateState *update);

/* What this launcher knows of a game's last recorded session (#4969). */
typedef enum {
    PLAYER_RECORDING_NONE = 0,
    PLAYER_RECORDING_RUNNING,
    PLAYER_RECORDING_WHOLE,        /* ends where the player quit the game */
    PLAYER_RECORDING_CUT_SHORT,    /* holds what was written before the game or the disk stopped it */
    PLAYER_RECORDING_MISSING       /* there is no file, or an empty one */
} PlayerRecordingState;

/* Settings > Problem report (#1849): `python tools/nk_cli.py report` writes a redacted
   bundle on this PC. The page lists what it would contain, then writes it on a click.
   Nothing is uploaded. */
typedef enum {
    PLAYER_REPORT_IDLE = 0,
    PLAYER_REPORT_PREVIEWING,   /* listing the files */
    PLAYER_REPORT_PREVIEWED,    /* the list is shown; Create is offered */
    PLAYER_REPORT_CREATING,     /* writing the ZIP (runs the toolchain check) */
    PLAYER_REPORT_DONE,         /* the ZIP is at path */
    PLAYER_REPORT_FAILED,
    PLAYER_REPORT_NO_PYTHON,    /* no interpreter: the page gives the command to run */
    PLAYER_REPORT_DISK_FULL    /* Copy details without a ZIP */
} PlayerReportPhase;

/* nk_cli.py report --json signals a full drive by exit status even if it can't write a log. */
static inline PlayerReportPhase player_report_failure_phase(int exit_code) {
    return exit_code == 28 ? PLAYER_REPORT_DISK_FULL : PLAYER_REPORT_FAILED;
}

#define PLAYER_REPORT_MAX_FILES 24
#define PLAYER_REPORT_FILE_NAME 72

/* The game a problem report is about: empty strings for a report about no game. */
typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char title_name[NK_MAX_TITLE_LEN];
} PlayerReportGame;

typedef struct {
    PlayerReportPhase phase;
    PlayerReportGame game;      /* the page names it, and Create writes its report */
    char path[NK_MAX_PATH];     /* the written ZIP */
    char message[480];          /* why it failed */
    char command[160];          /* what to run by hand */
    int file_count;             /* entries kept below, at most PLAYER_REPORT_MAX_FILES */
    int file_total;             /* every file the ZIP holds, kept or not */
    char file_names[PLAYER_REPORT_MAX_FILES][PLAYER_REPORT_FILE_NAME];
    unsigned long long file_bytes[PLAYER_REPORT_MAX_FILES];
    bool copied;                /* Android's Copy details put its text on the clipboard */
} PlayerReportState;

typedef enum {
    PLAYER_PREREQ_IDLE = 0,
    PLAYER_PREREQ_CONSENT,
    PLAYER_PREREQ_BOOTSTRAP,
    PLAYER_PREREQ_DOWNLOAD,
    PLAYER_PREREQ_UNPACK,      /* the ZIP's own packed tools (#4266): no consent, no download */
    PLAYER_PREREQ_INSTALLED,
    PLAYER_PREREQ_FAILED,
    PLAYER_PREREQ_CANCELLED
} PlayerPrerequisitePhase;

typedef struct {
    PlayerPrerequisitePhase phase;
    PackagePrerequisiteList items;
    /* The title the download was started for, by identity: the build resumes for this
       image, wherever the library has moved it meanwhile (player_app_prereq_resume_game). */
    char disc_id[NK_MAX_DISC_ID_LEN];
    char iso_path[NK_MAX_PATH];
    int item_count;
    uint64_t total_bytes;
    uint64_t total_received_bytes;
    uint64_t item_received_bytes;
    uint64_t item_total_bytes;
    char current_item[96];
    char error_code[48];
    char error_message[512];
    bool cancel_requested;
    bool bootstrap_python;
    /* The consent card offers to download installed build tools again because files of
       theirs are missing or empty (#4477), not to download them for the first time. */
    bool repair;
    bool resume_build_pending;
    /* A visible download failure pauses its queue: Retry download makes that game its
       build again (#4470). Behind another card it fails in the queue immediately. */
    bool queue_retry;
    bool from_queue;
    bool pinned;
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* The problem report page waits for the unpacking, with a build or alone (#4266). */
    bool open_report;
    /* The unpacking just ended well, for the build that resumes: a file that is gone again by
       then is taken by another program, and unpacking once more would not end. */
    bool unpacked;
    /* The verified release bundle (#1285) the About screen listed, or empty
       when it listed the per-user download; licence texts open from here. */
    char bundle_root[NK_MAX_PATH];
} PlayerPrerequisiteState;

/* Build for Android (#3956, Experimental): a game's page builds its selected package for the
   Nakagawa Android app here on the PC (nk_cli.py build-package --target android
   --android-apk) into <user data>/exports/android/<package>/, laid out as the app's import
   folder. The export runs in the one build session and never touches the PC package, its
   check or its status. */
typedef enum {
    PLAYER_ANDROID_EXPORT_IDLE = 0,    /* nothing built for this game yet, or it was stopped */
    PLAYER_ANDROID_EXPORT_BUILDING,
    PLAYER_ANDROID_EXPORT_READY,       /* folder holds the export */
    PLAYER_ANDROID_EXPORT_NDK_MISSING, /* ANDROID_NDK_MISSING or _UNUSABLE: the NDK screen */
    PLAYER_ANDROID_EXPORT_FAILED       /* failure_code (may be empty) and failure_message */
} PlayerAndroidExportState;

typedef struct {
    /* The APK chosen in the dialog, kept for every game until the player closes. */
    char apk_path[NK_MAX_PATH];
    /* The game the rest is for. */
    char disc_id[NK_MAX_DISC_ID_LEN];
    char iso_path[NK_MAX_PATH];
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    PlayerAndroidExportState state;
    uint64_t session_generation;       /* the export's build session, 0 before one */
    char folder[NK_MAX_PATH];          /* READY: <user data>/exports/android/<package> */
    char failure_code[48];             /* an ANDROID_* code nk_cli.py named, or "" */
    char failure_message[512];         /* what the build said, without the code */
    char log_file_path[NK_MAX_PATH];
    /* The dialog's Choose APK asks main.c for the file picker; main.c puts the file picked
       in apk_path and sets apk_pick_ready. A cancelled picker changes nothing. */
    bool request_apk_picker;
    bool apk_pick_ready;
    /* The build tools download was started by this export: it builds for Android when the
       download ends, not for the PC. */
    bool resume_after_tools;
    /* Back to build was chosen while the running build was this export: the UI opens its
       dialog once, on the library, or drops the request when another view opened first
       (#5427). */
    bool open_dialog;
} PlayerAndroidExport;

/* The single exported file (#4212): a game's page asks main.c for Android's file picker, and a
   worker copies the picked file and unpacks it into the package inbox. `disc_id` is the game the
   page asked for; the file is unpacked for that game alone. The picked file waits in `picked` until
   "Add this game build?" is answered, and nothing reads it before Add. */
#define PLAYER_ANDROID_FILE_YES_MAX 8
typedef struct {
    bool request_picker;               /* the page asked for the picker; main.c clears it */
    bool start;                        /* Add was chosen for `picked`: main.c starts the worker */
    bool busy;                         /* a copy and unpack is running: no second one starts */
    int percent;                       /* of the copy, 0 to 100; -1 when the size is not known */
    unsigned finished_serial;          /* counts the jobs that put a package in the inbox */
    bool note;                         /* the last of them may still get its answer on the page */
    unsigned page;                     /* the page on screen, by its navigation serial */
    char disc_id[NK_MAX_DISC_ID_LEN];  /* the game the request or the running job is for */
    PlayerGameIdentity game;           /* the same game, for the question */
    char picked[NK_MAX_PATH];
    /* The builds that this run unpacked after Add, by inbox stamp: importing one of them asks no
       second time. The oldest goes first, and its import asks again. */
    char yes[PLAYER_ANDROID_FILE_YES_MAX][65];
    unsigned yes_next;
} PlayerAndroidFile;

/* A texture pack's .zip (#4081): a game's Enhanced page asks main.c for the file picker, and a
   worker copies the picked file and checks the copy. One at a time. */
typedef struct {
    bool request_picker;               /* the page asked for the picker; main.c clears it */
    bool busy;                         /* a copy is made, checked or waits for its game to stop */
    bool cancel;                       /* the page asked to stop it */
    int percent;                       /* of the copy, 100 while it is checked; -1: size not known */
    char key[PLAYER_DISC_ID_KEY_LEN];  /* the game the request or the running copy is for */
} PlayerTexpackZip;

/* The host's file pickers answer when the user is done, which can be after the player moved on
   (SDL cannot cancel a dialog). Each request therefore gets a number and remembers the screen
   it was asked on; a reply that is not the latest request's, or whose screen was left, is
   dropped (player_app_pick_begin, player_app_pick_accept). */
typedef enum {
    PLAYER_PICK_DISC = 0,      /* Add disc, Choose another disc, the wizard's Choose */
    PLAYER_PICK_APK,           /* Build for Android > Choose APK */
    PLAYER_PICK_ANDROID_FILE,  /* an Android game's page > Choose exported file (#4212) */
    PLAYER_PICK_FONTS,         /* Choose font files (#5398) */
    PLAYER_PICK_SAVE,          /* Saves > Add a save, on a desktop (#4824) */
    PLAYER_PICK_TEXPACK_ZIP,   /* a game's Enhanced page > Add a texture pack (.zip) (#4081) */
    PLAYER_PICK_INPUT_FILES,   /* Choose files, for a disc that needs decrypted files (#4871) */
    PLAYER_PICK_DISC_LIST,
    PLAYER_PICK_KIND_COUNT
} PlayerPickKind;

typedef struct {
    unsigned serial;           /* the request now waiting for its reply; 0: none */
    int view;                  /* PlayerView where it was asked */
    int wizard_step;           /* WizardStep, for the setup wizard's view */
    unsigned flow_serial;      /* PlayerApp.content_flow_serial then */
    unsigned nav_serial;       /* player_ui_nk_nav_serial then */
    bool held;                 /* its reply was accepted and waits for a job (player_app_pick_hold) */
} PlayerPickTicket;

/* The reply of one Choose APK request, held between the dialog's callback (which SDL may run on
   a thread of its own) and the main thread. The request number, what was answered and the path
   or error are one record: every call below runs under the caller's lock, so an older request's
   callback can neither replace a newer request's reply nor lend its path to the newer number. */
typedef enum {
    PLAYER_PICK_REPLY_NONE = 0,
    PLAYER_PICK_REPLY_PICKED,
    PLAYER_PICK_REPLY_CANCELLED,
    PLAYER_PICK_REPLY_FAILED,      /* the picker could not open: text is SDL's error */
    PLAYER_PICK_REPLY_TOO_LONG     /* the picked path does not fit NK_MAX_PATH */
} PlayerPickReplyState;

typedef struct {
    unsigned latest;               /* the request now waiting; older ones are dropped */
    bool open;                     /* its picker is on screen, or its reply was not taken yet */
    unsigned serial;               /* the request the held reply answers */
    PlayerPickReplyState state;
    char path[NK_MAX_PATH];
    char error[256];
    struct PlayerFontPick *files;  /* PICKED by a picker of several files: every one, owned */
} PlayerPickReply;

/* The user's own decrypted program files, chosen in Android's file picker (#4871): the disc's
   folder is inside the app there, where no file manager reaches. The disc card and the wizard's
   Verify step ask for the disc being added, a game's page for its game; main.c opens the picker
   and runs player_input_files_run on a worker. */
typedef struct {
    bool request_picker;           /* the page asked for the picker; main.c clears it */
    bool for_title;                /* a library game's, not the disc's being added */
    PlayerGameIdentity game;       /* the game the request or the running copy is for */
    char note[512];                /* what the last pick left out and why, for note_disc */
    char note_disc[NK_MAX_DISC_ID_LEN];
} PlayerInputFilesPick;

/* Room for six named folders or a partial restore's reason, full name lists and
 * page-visibility notices. The restore's bound is checked in player_state.c. */
#define PLAYER_ERROR_DETAILS_MAX (MAX_PATH_LEN * 6 + 1024)

/* What an action on the saves says of itself, before the reason, on their page and in the library. */
#define PLAYER_SAVES_STATUS_LEAD_MAX 1024u

/* The error card's second action, next to its recovery action. */
typedef enum {
    PLAYER_ERROR_RETRY_NONE = 0,
    PLAYER_ERROR_RETRY_RESTART_GAME,  /* "Restart game": launch subject_disc_id again */
    PLAYER_ERROR_RETRY_BUILD,         /* "Try again": build subject_disc_id again */
    PLAYER_ERROR_RETRY_ANDROID,       /* "Try again": build for Android again */
    PLAYER_ERROR_RETRY_QUEUE,         /* "Try again": resume the build queue, whose build of
                                         subject_disc_id could not start */
    PLAYER_ERROR_RETRY_DELETE_KEPT,   /* "Delete kept copy": delete what the import of the
                                         program subject_disc_id kept after it left the
                                         library (player_app_delete_kept_homebrew) */
    PLAYER_ERROR_RETRY_WITHOUT_PACK,  /* "Play without the pack": launch subject_disc_id once with
                                         its texture pack left out; the stored choice is kept */
    PLAYER_ERROR_RETRY_WITHOUT_SAVES, /* "Start without these saves" (#2744): launch
                                         subject_disc_id again, leaving the old save folders the
                                         card names (leave_out_saves) out of the first move */
    PLAYER_ERROR_RETRY_PLAY,          /* "Play anyway" (#5919): launch subject_disc_id, whose save
                                         to bring in the card names */
    PLAYER_ERROR_RETRY_OPEN_DATA_FOLDER, /* "Open data folder" (#5056): show the data folder in
                                         use in a file manager; the card stays, and needs no game */
    PLAYER_ERROR_RETRY_OPEN_SAVES     /* "Open save folder" (#5988): show the saves folder, in
                                         which the card says what to look at; the card stays */
} PlayerErrorRetry;

/* The choices one start runs with ("Play without the pack", "Start without these saves", Add and
   Replace and play for a build from the inbox). They belong to that start alone. */
typedef struct {
    bool without_pack;
    bool add_build;
    bool replace_package;
    bool leave_out_unreadable;
    char leave_out_saves[NK_LAUNCH_STICK_FOLDERS_CAPACITY]; /* one per line, "" for none */
} PlayerLaunchChoices;

typedef struct {
    char error_code[48]; /* PACKAGE_REBUILD_NOT_INCOMPATIBLE is 32 characters */
    char title[128];
    char message[PLAYER_ERROR_DETAILS_MAX]; /* it can name six folders (#5807) */
    char details[PLAYER_ERROR_DETAILS_MAX];
    /* Copy details only, never drawn on the card: where the by-hand steps for this card are
       ("" for none). The report prints it as its "Steps:" line. */
    char report_steps[96];
    /* The card's Details box stays empty: the code and the steps are in Copy details only. */
    bool card_without_details;
    char recovery_action_label[64];
    PlayerView return_view;
    bool pick_again; /* Open the disc picker after returning to return_view. */
    char failed_stage[64];
    /* Copy details carries the whole build failure or launcher reason (2048 bytes
       including the terminator, as in NkLaunchSession.last_error). */
    char boundary_text[PACKAGE_BUILD_MESSAGE_LEN];
    char log_file_path[MAX_PATH_LEN];
    /* The game the card is about, for its retry action; "" for none. */
    char subject_disc_id[32];
    /* That card's own image when it is known, "" otherwise: two images can
       share a disc ID (player_app_error_subject_index). */
    char subject_iso_path[MAX_PATH_LEN];
    PlayerErrorRetry retry;
    bool retry_build_pinned;
    char retry_build_variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    bool retry_failed_entry;
    bool retry_pinned;
    char retry_variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* Copy details has put this card's report on the clipboard. */
    bool details_copied;
    /* A game that ended on its own (player_app_set_game_stop_error): the named
       stop boundary, a letter and then [A-Za-z0-9_-] only, "" for none, and the
       child's exit code.
       Report this game names them; they never hold a path. */
    char stop_boundary[96];
    int stop_exit_code;
    bool stop_has_exit_code;
    /* The card is about one launch of its game (#2998): the run stopped
       (player_app_set_game_stop_error) or the launch refused its texture pack
       before a child started. Copy details then names only the package that
       launch spawned, as the launch session recorded it, and never the library's
       stored status for the title, which can describe another build. Both lines
       are "" when no package was spawned. */
    bool about_launch;
    char launch_package[96];  /* the report's Package line: "ready, identity <12 hex>" */
    char launch_runtime_source[192];  /* as PlayerRuntimePackageCacheEntry.runtime_source */
    char launch_renderer[32];  /* PlayerApp.child_renderer when the run stopped */
    /* The old save folders a SAVES_NOT_MOVED card names, one per line, for its "Start without
       these saves"; "" for any other card. Folder names only, never a path. */
    char leave_out_saves[NK_LAUNCH_STICK_FOLDERS_CAPACITY];
    bool leave_out_unreadable;
    /* The choices the refused start of this card ran with (#5912). The card's own retry adds its
       choice to them, so two refusals can both be answered; nothing else reads them, so they end
       with the card. */
    PlayerLaunchChoices launch_choices;
} ErrorState;

typedef struct PlayerDeferredCard {
    ErrorState error;
    struct PlayerDeferredCard *next;
} PlayerDeferredCard;

typedef enum {
    WIZARD_STEP_SELECT_GAME = 0,
    WIZARD_STEP_INSPECT_VERIFY,
    WIZARD_STEP_LOOK,
    WIZARD_STEP_CONTROLS,
    WIZARD_STEP_NAME,
    WIZARD_STEP_UPDATES,
    WIZARD_STEP_PLAY
} WizardStep;

typedef enum {
    PREFLIGHT_OK = 0,
    PREFLIGHT_MISSING,
    PREFLIGHT_INCOMPATIBLE,
    PREFLIGHT_STALE,
    PREFLIGHT_UNSUPPORTED,
    PREFLIGHT_IN_PROGRESS,
    PREFLIGHT_INVALID,
    /* Usable, but not the real thing: every PSP font is served, and at least one by a
       stand-in (a project font or another imported size), not the user's own (#1300). */
    PREFLIGHT_SYNTHETIC
} PlayerPreflightStatus;

typedef struct {
    char code[32];
    PlayerPreflightStatus status;
    char message[2048];
    /* The row's player sentence when it needs this check's own facts (a
       folder to put a file in); empty uses the sentence for code and status. */
    char plain[640];
    unsigned int issue_numbers[2];
    size_t issue_count;
} PlayerPreflightCheck;

/* One slot per code the player's builder can emit (DISC_SFO, EXECUTABLE,
 * EXPERIMENTAL, GUEST_MODULES, RUNTIME_PACKAGE, SYSTEM_FONTS, AUDIO_OUTPUT: 7)
 * plus headroom, so adding a check never silently displaces another. */
#define PLAYER_PREFLIGHT_MAX_CHECKS 10

/* What kind of program input a disc is (#308), so every card can say whether
   Nakagawa can use it as it is, with files the user supplies, or not at all.
   An encrypted program file is usable through the built-in decryption (#295)
   or, when that stops, a decrypted copy the user puts in the title's folder. */
typedef enum {
    PLAYER_INPUT_UNCHECKED = 0,     /* no disc has been checked */
    PLAYER_INPUT_PLAIN_ELF,         /* the disc's own program files are plain MIPS ELF */
    PLAYER_INPUT_HOMEBREW,          /* plain, and catalogued as homebrew or project-made */
    PLAYER_INPUT_DECRYPTED_RETAIL,  /* encrypted on the disc; every encrypted file has a
                                       usable decrypted copy, built in or from the user */
    PLAYER_INPUT_ENCRYPTED_RETAIL,  /* encrypted on the disc; built-in decryption stopped
                                       and no usable copy was supplied, so Nakagawa cannot
                                       prepare it yet */
    PLAYER_INPUT_UNSUPPORTED        /* unreadable disc, or an empty, unknown or malformed
                                       program or module tree */
} PlayerInputClass;

/* At most this many files are named on a card; the rest are counted. */
#define PLAYER_INPUT_FILES_MAX 8
/* player_module_name_is_safe() allows 128 characters. */
#define PLAYER_INPUT_FILE_NAME_MAX 132
#define PLAYER_INPUT_FILE_SOURCE_MAX 160

typedef enum {
    PLAYER_INPUT_FILE_NEEDED = 0,   /* not in the folder yet */
    PLAYER_INPUT_FILE_UNUSABLE      /* in the folder, but not a usable plain ELF or PRX */
} PlayerInputFileState;

typedef struct {
    char name[PLAYER_INPUT_FILE_NAME_MAX];      /* the file to put in the folder */
    char source[PLAYER_INPUT_FILE_SOURCE_MAX];  /* the encrypted file on the disc */
    PlayerInputFileState state;
} PlayerInputFile;

/* The program input of the checked disc: its class, the folder its decrypted
   copies go in, and the first files still to supply, in disc order. */
typedef struct {
    PlayerInputClass input_class;
    char folder[NK_MAX_PATH * 2];
    PlayerInputFile files[PLAYER_INPUT_FILES_MAX];
    size_t file_count;       /* entries in files[] */
    size_t files_needed;     /* every file still to supply or replace, listed or not */
    size_t encrypted_total;  /* encrypted program files on the disc */
    size_t encrypted_ready;  /* of those, how many have a usable decrypted copy, or can be
                                decrypted once the others are supplied */
    bool copies_changed;     /* this check began to change the folder's copies: too late to cancel */
} PlayerInputReport;

/* A stable lower-case name for the developer log and tests ("encrypted-retail"). */
const char *player_input_class_name(PlayerInputClass input_class);

typedef struct {
    PlayerPreflightCheck checks[PLAYER_PREFLIGHT_MAX_CHECKS];
    size_t count;
    PlayerInputReport input;
} PlayerCompatibilityPreflight;

/* The input check that must pass before the Library offers BUILD PACKAGE.
   The complete checks are built for the wizard; the selected title keeps the
   first blocking result and the identity it was checked against. */
typedef struct {
    bool checked;
    bool passed;
    bool is_experimental;
    char disc_id[MAX_DISC_ID_LEN];
    char title_id[64];
    char iso_path[NK_MAX_PATH];
    char runtime_root[NK_MAX_PATH];
    char selected_executable[MAX_PATH_LEN];
    char action_folder[NK_MAX_PATH];
    int64_t source_size_bytes;
    int64_t profile_size_bytes;
    int64_t decrypted_executable_size_bytes;
    PlayerPreflightCheck blocker;
    /* The program input the last check found. The sizes of the files it still
       asked for (-1: absent) are part of the cache key, so supplying one runs
       the check again without the disc being added again. */
    PlayerInputReport input;
    int64_t input_file_sizes[PLAYER_INPUT_FILES_MAX];
} PlayerPackageBuildPreflight;

/* A preflight row in plain words for the cards (#1280, #1302): a name for what
   was checked, a status word, and one player sentence. Every code and status has
   its own sentence; the developer message stays in the log. */
const char *player_preflight_label(const PlayerPreflightCheck *check);
const char *player_preflight_status_word(const PlayerPreflightCheck *check);
const char *player_preflight_status_word_for_host(const PlayerPreflightCheck *check, NkHostKind host);
const char *player_preflight_plain_message(const PlayerPreflightCheck *check);
const char *player_preflight_plain_message_for_host(const PlayerPreflightCheck *check, NkHostKind host);
/* True for a check that keeps the game out of the library in this version: an
   unreadable disc or an executable Nakagawa cannot use. Only these rows read as
   errors; the rest are steps for later, on a card that offers ADD TO LIBRARY. */
bool player_preflight_check_blocks(const PlayerPreflightCheck *check);
/* The first blocking check, or NULL when the game can be added. */
const PlayerPreflightCheck *player_preflight_blocking_check(
    const PlayerCompatibilityPreflight *preflight);
/* True when the disc card points to Settings, PSP fonts (#4031): the fonts check is there
   and not every PSP font is the user's own. */
bool player_preflight_fonts_pointer(const PlayerCompatibilityPreflight *preflight);

#define PLAYER_DEV_LOG_LINES 256
#define PLAYER_DEV_LOG_LINE_MAX 240

typedef struct {
    char lines[PLAYER_DEV_LOG_LINES][PLAYER_DEV_LOG_LINE_MAX];
    size_t head;            /* index of the oldest line */
    size_t count;
    char notice[256];       /* the last copy or save result, redacted */
    PlayerView return_view; /* where closing the panel goes */
    bool inspect_layout;    /* Clay's layout inspector, on every launcher screen while
                               developer mode lasts */
} PlayerDevLog;

/* What a one-line outcome says, which picks its colour on screen (the UI's
   PlayerUiNoteKind, in the same order): nothing went wrong, it worked, there
   is something to do, or it failed. */
typedef enum {
    PLAYER_NOTE_NEUTRAL = 0,
    PLAYER_NOTE_DONE,
    PLAYER_NOTE_WARNING,
    PLAYER_NOTE_ERROR
} PlayerNoteKind;

typedef struct {
    WizardStep step;
    bool setup_copy, skip_build, waiting_tools, mapping;
    bool controls, name, updates, notifications;
    bool updates_answered;  /* Back passes that step by; its chip stays */
    bool copy_left;         /* leaving the setup ended its picked file's copy: the next one says so */
    ErrorState build_error;
    bool iso_selected;
    char status_message[256];
    int extraction_percent;
    int files_extracted;
    int total_files;
    bool is_extracting;
    bool extraction_complete; /* The library accepted the game, even without a copy. */
    bool files_copied;         /* This staging run extracted the files instead of reusing them. */
    bool extraction_failed;
    bool extraction_requested;
    bool from_disc_card;  /* the card's Add to library started it: the game's page opens after */
    bool extraction_cancel_requested;
    NkResult extraction_result;
    char extraction_current_file[MAX_PATH_LEN];
    char extraction_error[256];
    char staging_root[MAX_PATH_LEN];
    PlayerCompatibilityPreflight preflight;
    /* The Fonts & System step's status: one line per PSP font slot (imported, project, or
       missing), refreshed from the cache, and the outcome of the last import or removal. */
    char font_slot_detail[NK_FONT_SLOT_COUNT][NK_FONT_TEXT_MAX];
    /* One explicit line per Latin registry index, including the exact file or fallback. */
    char font_latin_index_detail[NK_FONT_LATIN_INDEX_COUNT][160];
    char font_message[NK_FONT_TEXT_MAX];
    const char *font_manifest_message; /* static recovery text when no action has a message */
    PlayerNoteKind font_message_kind; /* what font_message says: done, a warning, ... */
    int font_own_count;
    bool font_imports_present; /* there is an import to remove (nk_font_has_imports) */
} SetupWizardState;

/* A file the player turns into a private ISO once, on its conversion worker,
 * and then imports exactly as a picked disc image:
 *  - a PSN release of a UMD game (an EBOOT.PBP whose DATA.PSAR is an NPUMDIMG
 *    image, #295 phase 2), converted into <data>/discs/<DISC_ID>/<sha256>.<n>.iso;
 *  - a compressed disc image (.cso, .zso, .chd; disc_format names which),
 *    expanded into <data>/discs/<DISC_ID>/<DISC_ID>.<fingerprint>.<ext>.iso by
 *    nk_disc_import (src/core/nk_disc_expand.h). */
typedef struct {
    char pbp_path[MAX_PATH_LEN]; /* the picked file: the package or the compressed image */
    char iso_path[MAX_PATH_LEN];
    char disc_id[MAX_DISC_ID_LEN];
    char title[MAX_TITLE_LEN];
    /* A checked conversion is already at iso_path. */
    bool iso_ready;
    /* Set by player_disc_image_expand: an expansion of the same bytes was in place, and
       nothing was written. */
    bool reused;
    /* An EBOOT.PBP holding unencrypted homebrew (#2143): iso_path is a small private disc
       image written from the package, and disc_id is the library key that image will have. */
    bool homebrew;
    /* For homebrew, the full digest the key is cut from (NkPbpHomebrew.identity_sha256). */
    char identity_sha256[65];
    /* NK_DISC_FORMAT_NONE for a PSN package; otherwise the compressed image's
       format, and iso_path and disc_id are known once it is expanded. */
    NkDiscFormat disc_format;
    /* The library file the disc is added to (PlayerApp.library.library_path; empty
       for the default one): player_disc_image_expand reads it to expand the disc
       into the folder of the key it is added under. */
    char library_path[NK_MAX_PATH];
    /* The disc a compressed image must be (--prepare --expect-disc); NULL takes any.
       player_disc_image_expand refuses another as NK_DISC_WRONG_DISC, leaving nothing. */
    const char *expect_disc;
} PlayerPsnPackage;

typedef struct {
    void (*on_progress)(uint64_t done_bytes, uint64_t total_bytes, void *userdata);
    bool (*is_cancelled)(void *userdata);
    void *userdata;
} PlayerPsnConvertCallbacks;

/* Games built by an older Nakagawa. A package
 * records the Nakagawa that built it (NkPackageBuildIdentity in
 * nk_title_manifest.h); one whose identity is not this player's is outdated.
 * It still validates and launches: the player suggests a rebuild and never
 * forces one. "Rebuild all" runs a queue in the background, one title at a
 * time, through the same package builder as BUILD PACKAGE; the old package is
 * replaced only once the new one is built and verified (tools/nk_cli.py), and
 * saves are never touched. */
#define PLAYER_OUTDATED_CARD_TEXT "Built by an older Nakagawa. Rebuild for the latest fixes."

typedef struct {
    char disc_id[MAX_DISC_ID_LEN];
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* At most three other buildable combinations of timing and culling. */
    int other_count;
    char others[3][NK_MAX_ENHANCEMENT_PACKAGE_ID];
    bool disc_missing;      /* its source disc image is not where the library says */
    uint64_t image;         /* the card's image, as PlayerRebuildEntry.image: two cards can
                               share the disc ID and the package */
} PlayerOutdatedTitle;

typedef struct {
    /* A scan result is in. Until then nothing is called outdated. */
    bool scanned;
    /* main.c runs a scan: at start, after a library change, after the queue. */
    bool scan_requested;
    /* A scan began and its result is not in yet: its worker reads the packages in the
       user data, so a factory reset waits for it. */
    bool scan_running;
    /* This player's own identity, from its source tree; read once a session. */
    bool identity_known;
    NkPackageBuildIdentity identity;
    /* The outdated titles, sorted by disc ID. */
    int count;
    PlayerOutdatedTitle titles[MAX_LIBRARY_GAMES];
    /* The once-per-update prompt, and the library banner after Later. Hiding
       the banner lasts for this session only: it comes back at the next start
       while outdated games remain. */
    bool prompt_visible;
    bool banner_dismissed;
    char player_version[32];
    /* The reminder a launch of an outdated game shows. Play anyway is kept
       for the rest of the session, so the same game does not ask again. */
    bool reminder_visible;
    bool reminder_online;   /* Play online asked: Play anyway starts that */
    PlayerGameIdentity reminder_game;
    int played_anyway_count;
    char played_anyway[64][MAX_DISC_ID_LEN];
} PlayerOutdatedState;

/* The question "Add this game build?" while it is up (player_app_ask_add_build). */
typedef struct {
    bool visible;
    bool replace;   /* Replace and play asked, not Import and play */
    bool online;    /* Play online asked (#5842): Add starts that, without cheats */
    bool file;      /* a file was just picked (player_app_android_file_picked) */
    PlayerGameIdentity game;
} PlayerAddBuildAsk;

typedef enum {
    PLAYER_REBUILD_PENDING = 0,
    PLAYER_REBUILD_ACTIVE,      /* its build is starting or running */
    PLAYER_REBUILD_DONE,
    PLAYER_REBUILD_NO_DISC,     /* skipped: its disc image is missing */
    PLAYER_REBUILD_FAILED       /* the build did not finish (a rebuild keeps the old package) */
} PlayerRebuildState;

/* Why a game is in the build queue. */
typedef enum {
    PLAYER_QUEUE_REBUILD = 0,   /* an older Nakagawa built it: Rebuild all, Rebuild now */
    PLAYER_QUEUE_BUILD          /* it has no package yet: the title page's Add to queue */
} PlayerQueueKind;

#define PLAYER_REBUILD_IMAGE_NO_CARD UINT64_MAX

typedef struct {
    char disc_id[MAX_DISC_ID_LEN];
    PlayerRebuildState state;
    PlayerQueueKind kind;
    bool pinned;  /* false follows PLAY at start, true with "" means Authentic */
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* The image whose page queued it (#4923), as a hash of its iso_path: two images can
       share a disc ID and its package folder, and the build reads this one. A whole path
       would add 2 MB to a queue of NK_MAX_GAMES entries. 0, for Rebuild all and old
       entries without an image, is the first card with the disc ID; when several share it, a
       rebuild takes the image the package was built from, which the disc check at its turn
       finds (PlayerBuildDiscCheck.choose).
       PLAYER_REBUILD_IMAGE_NO_CARD is no card's: that check found that the package says of
       every image here that it was not built from it, so it is left alone, skipped as for a
       missing disc, and every card of the disc ID shows that note. */
    uint64_t image;
    /* This session's library.json did not load, and the game is not in the one that took its
       place: it waits here until it is added again, or until the next start, instead of being
       dropped as gone (#5584). Memory only. */
    bool awaits_game;
} PlayerRebuildEntry;

/* The build queue: one queue for Add to queue and Rebuild all, one build at a
 * time, in its order. Its file, rebuild-queue.json beside settings.json:
 *   {"format": "nakagawa-rebuild-queue", "schema_version": 3,
 *    "titles": [{"disc_id": "TEST00006", "kind": "build", "state": "pending"}, ...]}
 * The titles are in queue order. kind is "build" or "rebuild"; state is
 * "pending", "done", "missing_disc" or "failed", and a title whose build was
 * running when the player closed is saved as "pending" and starts again.
 * Schema 1 had no kind: every title in it is a rebuild, and the next save
 * writes schema 3. Schema 3 adds an optional "variant" for pinned rebuilds. An
 * entry without one (always so in schemas 1 and 2) follows PLAY.
 * A queue with an image selection uses schema 4 and a hexadecimal "image" key.
 * Schema 5, written only when it is needed, lets a "build" have a "variant" too: a
 * game's first build of one version beside another version of it in the queue.
 * A file with another format or an unknown member is not resumed. A file with a
 * newer schema_version is not resumed and never replaced or removed: this
 * player's queue then lasts until it closes. The file goes once nothing is
 * pending.
 *
 * The queue screen's Pause lives beside it in rebuild-queue-paused, a marker
 * whose presence alone means "paused" (its bytes are never read).
 * A newer queue and its marker are left together for the newer player.
 * The marker exists only while a queue is paused; a marker with no queue file
 * beside it is stale (an older player finished the queue) and goes at start. */
#define PLAYER_REBUILD_QUEUE_FORMAT "nakagawa-rebuild-queue"
#define PLAYER_REBUILD_QUEUE_VARIANT_SCHEMA_VERSION 3
#define PLAYER_REBUILD_QUEUE_IMAGE_SCHEMA_VERSION 4
#define PLAYER_REBUILD_QUEUE_SCHEMA_VERSION 5
#define PLAYER_REBUILD_QUEUE_FILE "rebuild-queue.json"
#define PLAYER_REBUILD_QUEUE_PAUSED_FILE "rebuild-queue-paused"

typedef struct {
    int count;
    PlayerRebuildEntry entries[MAX_LIBRARY_GAMES];
    /* Titles are pending or one is being built. */
    bool active;
    /* A build could not start for a reason outside its title (its card is up,
       or the build tool download was cancelled); Resume, Rebuild all or Add to
       queue starts it again. */
    bool paused;
    /* Background cards wait behind the open card, in arrival order. A later
       result for the same game replaces its earlier waiting result. Setup uses
       this same slot. Session only. */
    ErrorState deferred_start_error;
    PlayerDeferredCard *deferred_start_next;
    bool deferred_ready_view;
    /* The next build has to ask for the build tools download, and a disc is being set up:
       nothing starts until the library shows. Session only. */
    bool tools_after_setup;
    /* The person paused it (the queue screen's Pause): the build that runs
       finishes, and no next one starts until Resume. Saved as the
       rebuild-queue-paused marker, so it stays paused after a restart; Add to
       queue does not resume it. */
    bool held;
    /* The build session the queue started, once the builder runs; 0 before. */
    uint64_t build_generation;
    /* rebuild-queue.json was written by a newer Nakagawa: it stays as it is. */
    bool file_is_newer;
} PlayerRebuildQueue;

/* Disc verification (src/core/nk_disc_verify.h): each image the player adds is
   hashed once, after the add, on a worker main.c owns, and compared with the
   disc list the user imported; the result goes into its library record. One
   image at a time. The library's line shows the progress, and its Cancel stops
   the check and the ones waiting (the games stay, unchecked). */
#define PLAYER_DISC_CHECK_QUEUE NK_MAX_GAMES

typedef struct {
    char disc_id[MAX_DISC_ID_LEN];
    char iso_path[MAX_PATH_LEN];
} PlayerDiscCheckItem;

typedef struct {
    /* The images waiting, in order; while running, the first is being hashed. */
    PlayerDiscCheckItem first[16];
    PlayerDiscCheckItem *queue; /* first, or larger storage for a batch */
    int capacity;
    int count;
    bool running;
    bool cancel_requested;
    int percent;
    /* The line after a check that could not finish, until Hide; empty for none. */
    char note[96];
} PlayerDiscCheckState;

/* The disc check before a build (#6154). A game that has a package is built again only from an
   image that holds the executable and modules the package records. They are hashed in full on a
   worker main.c owns: the check is the first part of the build session
   (PackageBuildSession.checking_disc), so Cancel, the queue's Pause and the refusal of a second
   build are the build's own. */
typedef struct {
    uint64_t session_generation;    /* the session that waits for the answer; 0 for none */
    uint64_t library;               /* runtime_package_cache_generation when a worker took it */
    bool taken;                     /* a worker has it */
    bool from_queue;
    /* Rebuild all: several images share the disc ID, and the check says which one the package
       was built from. The session has no iso_path until then. */
    bool choose;
    /* The build tools were unpacked right before this check, for the build that waits for it
       (PlayerPrerequisiteState.unpacked). */
    bool after_unpack;
} PlayerBuildDiscCheck;

/* Checks that share the build's reader but never start a build. */
typedef enum {
    PLAYER_PROGRAM_NONE, PLAYER_PROGRAM_PAGE, PLAYER_PROGRAM_AGAIN, PLAYER_PROGRAM_INSPECT
} PlayerProgramCheck;

/* What the worker needs, so that it never reads the app. */
typedef struct {
    uint64_t session_generation;
    PlayerProgramCheck program;
    bool renew, android_export;
    bool param_sfo_parsed;
    NkIsoExecutableReport executables;
    NkLaunchEnhancementSources sources;
    char root[NK_MAX_PATH];         /* the folder that holds packages/ */
    char disc_id[MAX_DISC_ID_LEN];
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    bool choose;
    GameRecord image;     /* without choose: no memory to run out of */
    int image_count;                /* with choose */
    GameRecord *images;   /* player_build_disc_request_free */
} PlayerBuildDiscRequest;

typedef enum {
    PLAYER_BUILD_DISC_CANCELLED = 0,
    PLAYER_BUILD_DISC_MATCHES,      /* iso_path was read whole and is the package's */
    PLAYER_BUILD_DISC_DIFFERS,      /* no image that is there is the package's */
    PLAYER_BUILD_DISC_GONE,         /* the package is from an image whose file is gone: iso_path */
    PLAYER_BUILD_DISC_UNRECORDED    /* the package records no disc: there is nothing to compare */
} PlayerBuildDiscResult;

/* The answer names the session, the package and the image it is about. */
typedef struct {
    uint64_t session_generation;
    char variant[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    char iso_path[MAX_PATH_LEN];
    /* What the files it rests on were before they were read (player_build_disc_file): the one at
       iso_path, or all of the disc ID's, added up, when none of several is the package's. */
    uint64_t files;
    PlayerBuildDiscResult result;
    PlayerProgramCheck program;
    PlayerCompatibilityPreflight inspection;
    PlayerPackageBuildPreflight preflight;   /* for the chosen image only */
} PlayerBuildDiscAnswer;

/* Also forward-declared by ui/player_ui_nk.h; C99 allows one typedef of a name. */
#ifndef NK_PLAYER_APP_TYPEDEF
#define NK_PLAYER_APP_TYPEDEF
typedef struct PlayerApp PlayerApp;
#endif
typedef struct PlayerRuntimeCheck PlayerRuntimeCheck;

/* What stopped the running game: the player's own Stop, or a notice or limit with a card. */
typedef enum {
    PLAYER_GAME_STOP_NONE = 0,
    PLAYER_GAME_STOP_REQUESTED,
    PLAYER_GAME_STOP_NO_NEW_FRAMES,
    PLAYER_GAME_STOP_NO_PICTURE,
    PLAYER_GAME_STOP_START_TIMEOUT
} PlayerGameStop;

/* Work on the saves that can be watched and stopped (PlayerSavesWork). */
typedef struct {
    bool (*step)(void *context, uint64_t done, uint64_t total);
    void *context;
    uint64_t done, total;   /* bytes read of those to read; total 0 until the copy begins */
    bool stopped;
    bool committed;         /* its last step has begun: it is not asked again */
    /* The saves folder while the work holds its lock, else empty: only then does it note its
       unfinished copy for the next start (PLAYER_WORK_RECORD), and noted says that one is there. */
    char root[NK_MAX_PATH];
    bool noted;
} PlayerSavesWatch;

typedef enum {
    PLAYER_COVER_UNCHECKED = 0,
    PLAYER_COVER_CACHED,
    PLAYER_COVER_FETCHING,
    PLAYER_COVER_UNAVAILABLE,
    PLAYER_COVER_HELD   /* not on this device, and Performance mode downloads none (#5339) */
} PlayerCoverArtState;

/* One press of Refresh cover art, until every eligible disc has its answer. */
typedef struct {
    bool active;
    NkCoverArtMisses done;  /* the discs answered so far; a library sync does not lose them */
    int updated;            /* a new picture is in place */
    int unchanged;          /* the source has the same picture */
    int kept;               /* the person's own picture stays */
    int missing;            /* the source has no picture, or no list names the disc */
    int unreachable;        /* no whole answer */
    int failed;             /* a damaged or refused answer, or one that couldn't be saved */
    char result[160];       /* how it went, while the page that says so is closed */
} PlayerCoverArtRefresh;

/* What a removal does now (#5531), for its card. */
typedef enum {
    PLAYER_REMOVAL_STARTING = 0,     /* the saves' backup too, when they go */
    PLAYER_REMOVAL_DELETING,
    PLAYER_REMOVAL_CHECKING_DISC     /* reading the disc copy whole before it goes */
} PlayerRemovalPhase;

typedef enum {
    PLAYER_MOVE_SHOW, PLAYER_MOVE_NEXT, PLAYER_MOVE_USE, PLAYER_MOVE_REMOVE,
    PLAYER_MOVE_RESTART, PLAYER_MOVE_CONFIRM
} PlayerMoveAction;

typedef struct {
    bool open, restart;
    PlayerMoveAction question;
    NkMemstickMoveReview review;
    char summary[2 * NK_MAX_PATH + 256];
} PlayerMovePage;

typedef struct PlayerCollectionWork PlayerCollectionWork;
typedef struct {
    GameRecord game;
    const char *reason; /* NULL for a selectable game */
    bool ticked;
    bool profile_refused;
    char error[256];
} PlayerCollectionRow;

typedef enum {
    PLAYER_COLLECTION_CLOSED, PLAYER_COLLECTION_CHOOSE, PLAYER_COLLECTION_LOOKING,
    PLAYER_COLLECTION_REVIEW, PLAYER_COLLECTION_SAVING, PLAYER_COLLECTION_RESULT,
    PLAYER_COLLECTION_SETUP, PLAYER_COLLECTION_DONE
} PlayerCollectionPhase;

typedef struct {
    PlayerCollectionWork *work;
    PlayerCollectionWork *ended; /* cancelled searches that still wait for a slow drive */
    PlayerCollectionPhase phase;
    PlayerCollectionRow **rows;
    size_t count, capacity, found, selected, skipped, duplicates, added, no_room;
    char folder[NK_MAX_PATH];
    char line[192], button[64];
} PlayerCollection;

/* A document provider runs on the worker. Visit passes a stable, reopenable disc
   path and a display name, or NULL and the name on failure. False stops the walk. */
typedef bool (*PlayerDocumentVisit)(void *ctx, const char *path, const char *name);
typedef bool (*PlayerDocumentWalk)(const char *uri, PlayerDocumentVisit visit, void *ctx);

struct PlayerApp {
    PlayerCollection collection;
    bool request_game_folder;
    PlayerDocumentWalk walk_documents;
    PlayerView active_view;
    /* The removal a worker of main.c runs, from player_app_removal_begin to _finish. */
    struct {
        bool running;
        char title[NK_MAX_TITLE_LEN];
        PlayerRemovalPhase phase;
        uint32_t files;              /* deleted so far */
        int percent;                 /* of the disc copy's check */
    } removal;
    /* The work on the saves that a worker of the launcher's window runs: a Bring In, from
       player_app_bring_in_begin to _finish, or a Back up, a Restore or an Add a save, from
       player_app_saves_work_begin to _finish. No game starts, and no drop opens a page, meanwhile. */
    struct {
        bool running;
    } saves_job;
    /* On a worker's copy of the app: how its work on the saves is watched. NULL elsewhere. */
    PlayerSavesWatch *saves_watch;
    struct {
        NkCheatDbSource source;
        char import_path[NK_MAX_PATH];
        char destination[NK_MAX_PATH];
        char status[256];   /* the page's result or progress line, in plain words */
        char detail[256];   /* a refusal's code and reason, shown small beneath it */
        char installed[16]; /* YYYY-MM-DD the installed database was written; "" when none */
        bool status_ok;     /* the result line is a success */
        bool status_seen;   /* the page has shown the result */
        bool confirm_waiting; /* a database was found or a file chosen: the page asks about it */
        unsigned installs;  /* databases installed in this run: a game's page counts again */
        bool replace;
        bool download_available;
        bool picking;
        bool busy;
        bool fetching_sources;
    } cheat_db;
    struct {
        PlayerOnlineCheckLine lines[PLAYER_ONLINE_CHECK_COUNT];
        bool running;
        bool start_requested;   /* CHECK NOW; the frame starts the workers (main.c) */
        bool cancel_requested;
    } online_check;
    GameRecord games[MAX_LIBRARY_GAMES];
    PlayerRuntimePackageCacheEntry runtime_package_cache[MAX_LIBRARY_GAMES];
    PlayerRuntimePackageWorkerFailure runtime_package_worker_failures[MAX_LIBRARY_GAMES];
    /* Each title's enhancement package, read when the library is synchronised;
       index as games[] (player_app_refresh_title_enhancements). */
    PlayerTitleEnhancement title_enhancements[MAX_LIBRARY_GAMES];
    uint64_t runtime_package_cache_generation;
    int game_count;
    int selected_game_index;
    GameRecord inspecting_game;
    PlayerSettings settings;
    ErrorState last_error;
    SetupWizardState wizard;
    PlayerPackageBuildPreflight package_build_preflight;
    PackageBuildSession build_session;
    /* The stretch the system is kept awake for (player_app_update_build_awake), and where its
       request stands, so only one that holds, or may yet, is given back. */
    bool build_awake;
    NkAwake build_awake_request;
    bool build_awake_refusal_said;  /* the log says once that the PC may sleep */
    bool asking_cancel;  /* the question over the build or build tools progress card */
    /* The build session whose failure or cancellation has been shown, so the
       main loop shows it once and the user can leave the card (#1277). */
    uint64_t build_outcome_handled_generation;
    /* The finished build session whose package check has been taken but has not reported
       (player_app_take_build_check, player_app_build_check_reported). The build queue
       waits for it, so no other build takes the session before the check reports (#4558). */
    uint64_t build_check_outstanding_generation;
    /* A page build pinned to a version regardless of PLAY's selection, or 0 for none. */
    uint64_t pinned_build_generation;
    /* The card a build session started from (build_check_source_generation names the
       session), and whether another image shared its disc ID at any time since. A finished
       build's package check goes to that game only (#4485). */
    uint64_t build_check_source_generation;
    GameRecord build_check_game;
    bool build_check_had_siblings;
    /* The build session the prerequisite fetcher ran in. Its outcome belongs
       to the prerequisite card, not the package build card. */
    uint64_t prerequisite_session_generation;
    PlayerPrerequisiteState prerequisites;
    PlayerAndroidExport android_export;
    PlayerAndroidFile android_file;
    PlayerTexpackZip texpack_zip;
    PackageBootstrapSession bootstrap_session;
    bool prerequisite_job_started;
    bool prerequisite_fetcher_started;
    bool prerequisite_bootstrap_ready;
    bool prerequisite_cancel_sent;
    bool request_open_folder;
    char requested_open_path[NK_MAX_PATH];
    /* Bundled licence document open in the in-app viewer on VIEW_PREREQ_ABOUT (#4642). */
    struct {
        bool open;
        int kind;          /* PlayerLicenseDocument */
        char *text;        /* heap buffer of normalized, wrapped NUL-terminated lines */
        const char **lines;
        size_t line_count;
    } license_doc;
    PlayerUpdateState update;
    /* This build has a transport that can fetch the news (#5061): the native HTTPS sender, or the
       UI regression run's file-backed one. Elsewhere Show news is offered only while stored On, so
       it can be turned off. */
    bool news_available;
    /* The same for cover art (#5663), and false too once Linux has no libcurl the player can use
       (player_cover_art_ask_client). Without it no cover is requested; covers already in the cache
       still show while the setting is on. */
    bool cover_art_available;
    NkNewsState news_state;
    NkNewsFeed news_feed;
    char news_error[128];
    struct PlayerNewsJob *news_job;
    PlayerReportState report;
    /* The game whose page was opened while another game's report ran (#5913). */
    PlayerReportGame report_next;
    bool report_next_waiting;
    /* Live RetroAchievements status; credentials and the rc_client stay in PlayerRun, never in
       settings.json or PlayerApp's persisted state. */
    bool achievements_store_available;
    bool achievements_signed_in;
    /* A sign-in is on its way (main.c copies it each frame): the sign-in form's SIGN IN waits. */
    bool achievements_sign_in_pending;
    /* The sign-in form was left while a sign-in was on its way: if it was the form's own, main.c
       ends the request and drops its answer, so nothing is stored and nobody is signed in. */
    bool achievements_sign_in_abandoned;
    /* --view=achievements-sign-in shows the form as AGREE leaves it without turning the switch
       on: never saved, and SIGN IN is refused while it is set. A real AGREE clears it. */
    bool achievements_preview;
    /* Sign out asks first on VIEW_ONLINE_SETTINGS while unlocks are not sent yet, since they go
       with the account; achievements_unsent is how many (#5595). */
    bool achievements_sign_out_asked;
    size_t achievements_unsent;
    char achievements_account[64];
    char achievements_status[192];
    /* A bounded, memory-only preview for the currently identified game's page: the unlocked
       first, then the locked (nk_ach_copy_achievement_list), and the set's progress. */
    bool achievements_list_loaded;
    char achievements_list_disc_id[MAX_DISC_ID_LEN];
    PlayerAchievementRow achievements_list[PLAYER_ACHIEVEMENTS_LIST_MAX];
    size_t achievements_list_count;
    size_t achievements_list_total;
    uint32_t achievements_unlocked;
    uint32_t achievements_points_unlocked;
    uint32_t achievements_points_total;
    /* What one start has to say, such as why it earns nothing. It is shown in place of
       achievements_status, which stays the account's, and goes when that start is over (#5729). */
    char achievements_start_status[192];

    /* Native core state */
    NkLibrary library;
    NkLaunchSession launch_session;
    /* Optional repository/install root for runtime resolution. Empty means the
       launcher's normal current-directory default. Keeping it on the app makes
       demo and test launches use the same root as PLAY NOW. */
    char runtime_root[MAX_PATH_LEN];
    /* Validation report for refused user title profiles. Lines are keyed by
       their declared disc ID so inspection and the CLI can explain the same
       profile decision without treating it as a catalog entry. */
    char title_manifest_report[2048];
    /* Directory holding the player executable; the package builder finds
       tools/nk_cli.py relative to it. Empty when unknown. */
    char install_root[MAX_PATH_LEN];
    bool tools_packed;      /* this ZIP holds its build tools packed (#4266); set with install_root */
    /* The folder this process was started with --user-data-root, absolute, or empty
       for the default (or portable) folder. A Steam shortcut passes it on (#2152). */
    char user_data_root[MAX_PATH_LEN];
    /* Read-only package root beside the player executable. Bundled showcase
       records are transient and never enter the user's persisted library. */
    char showcase_root[MAX_PATH_LEN];
    GameRecord showcase_games[MAX_SHOWCASE_GAMES];
    int showcase_count;
    bool is_game_running;
    /* Why the running game was stopped, while its program still ends (player_app_game_stopping),
       and what its card says once it is gone. NONE otherwise. */
    PlayerGameStop game_stop;
    char game_stop_details[384];
    uint64_t game_stop_elapsed_ms;
    /* The first tick that saw the stop pending, on the monitor's clock (0: none yet), and
       whether PLAYER_GAME_STOP_OVERDUE_MS has passed since and the card was shown. A stop
       asked again after the card starts both anew. */
    uint64_t game_stop_since_ms;
    bool game_stop_overdue;
    /* Online play (#1139): the server the consent card names while it is open, and the
       page's last notice (what changed and when it applies), empty when none. */
    char online_play_card_server[NK_ADHOC_SERVER_MAX_LEN + 1u];
    /* The game whose Play online opened the card: TURN ON starts it, and NOT NOW goes back to
       its page. Only while the card or its server picker is open (player_app_set_view). */
    bool online_play_card_starts_game;
    PlayerGameIdentity online_play_card_game;
    /* Go offline (#4959). A change its file did not take, until it does or the next one; and the
       boot event file of the game that ran online when the switch was seen on. */
    enum { PLAYER_OFFLINE_WISH_NONE = 0, PLAYER_OFFLINE_WISH_ON, PLAYER_OFFLINE_WISH_OFF }
        go_offline_wish;
    char go_offline_game[MAX_PATH_LEN];
    char online_play_notice[256];
    /* The settings file's answer to the card is from before PLAYER_ONLINE_PLAY_CARD: the next visit
       to Online play's page opens the card (player_app_online_play_ask_again). Online play stays on
       meanwhile, unless the answer is from before PLAYER_ONLINE_PLAY_CARD_OLDEST.
       Saved with the settings, in later sessions too, until the card was shown. */
    bool online_play_ask_again;
    /* The same for Local play, whose card the next visit to Online and developer opens. */
    bool local_play_ask_again;
    /* The picker's list (main.c): PPSSPP's, downloaded this session only with Online play on,
       else the copy shipped with the player; and where it came from. Kept in memory only. */
    NkAdhocServerList online_play_list;
    char online_play_list_status[192];
    bool online_play_list_live;     /* the downloaded list, not the shipped copy */
    bool online_play_list_downloadable; /* this build has a transport for it (main.c, at start) */
    bool online_play_list_busy;     /* a download is running */
    /* What the server said of how many people play (main.c, #5842); NULL while Online play is
       off or its card did not say so. */
    const NkAdhocCountBoard *online_counts;
    /* The console ID the page shows (main.c reads it on opening the page), and the last
       New console ID's result. */
    char online_play_console_id[24];
    bool online_play_console_id_ok;
    char online_play_console_note[160];
    /* Local play (#4085): whether the consent card open now is Local play's (it shares
       VIEW_ONLINE_PLAY_CARD and its page with Online play's), and the address it names: ""
       while this device has no home-network address to host on and none was typed. */
    bool local_play_card;
    NkLanDiscovery discovery;
    bool discovery_requested;
    const char *discovery_status;
    char local_play_card_address[PLAYER_LOCAL_PLAY_ADDRESS_MAX];
    /* Local play's last notice (what changed and when it applies), shown as the Local play
       row's sentence on Online and developer; empty when none. */
    char local_play_notice[256];
    /* The home network and the host (#5103): TURN ON for Local play, or for Online play with a
       server on the home network, asks the host for what the sockets need (main.c takes the ask,
       player_host_ask_local_network), and main.c keeps local_network_refused as the host says
       while either is on (player_app_uses_local_network). */
    bool local_network_ask;
    bool local_network_refused;
    /* Local play is on to host at an address this device does not have now (#5662), as the last
       player_app_check_local_play_address found; main.c calls it with the check above. */
    bool local_play_address_gone;
    uint64_t launch_time_ms;
    bool exit_pending;
    uint64_t exit_time_ms;
    uint64_t boot_event_read_offset;
    /* A named boundary before first_frame, while the title process can still be alive. */
    char startup_stop[sizeof(((GameRecord *)0)->last_startup_stop)];
    bool startup_stop_open_page;
    /* The last SEMANTIC_BOUNDARY code before the first frame. The runtime writes such a line for
       an error it returns to the game too, so it names the stop only once the run has failed. */
    char startup_reason[sizeof(((GameRecord *)0)->last_startup_stop)];
    /* A relayed line started with "BOOT_EVENT " (#3750). */
    bool relay_boot_event_seen;
    /* The first named stop read from the relay or the file. Cleared by each launch. */
    bool relay_semantic_stop;
    char relay_stop_boundary[96];
    unsigned int relay_stop_issue;
    bool stalled_game_notice_visible;
    bool stalled_game_notice_dismissed;
    bool stalled_game_notice_raise_requested;
    bool stalled_game_restore_game_front_requested;
    uint32_t stalled_game_no_frame_vblanks;
    /* The notice is for a game that keeps flipping dark frames (the runtime's
       dark_picture observation), not one that stopped flipping (no_new_flip). */
    bool stalled_game_dark_picture;
    uint32_t stalled_game_seconds;
    uint32_t stalled_game_ready;
    uint32_t stalled_game_delay;
    uint32_t stalled_game_wait;
    uint32_t stalled_game_spin;
    /* The RUNNING count and the busy thread a runtime from #2875 on adds after spin; a stall
       event from an older runtime leaves stalled_game_running_known false. */
    bool stalled_game_running_known;
    uint32_t stalled_game_running;
    bool stalled_game_busy_known;
    uint32_t stalled_game_busy_uid;
    int32_t stalled_game_busy_priority;
    char stalled_game_busy_import[48];
    uint32_t stalled_game_busy_import_ret;
    uint32_t stalled_game_busy_repeats;
    /* Keep the launcher UI headless. An explicit presented-frame acceptance
       request may still open a window in the child runtime. */
    bool launch_headless;
    uint32_t headless_accept_presented_frames;
    uint32_t headless_launch_timeout_ms;
    /* Desktop bounds (x, y, w, h) of the display that holds the launcher window,
       refreshed by main.c before each launch so the game window opens there.
       A width of 0 means unknown (no window yet): the game uses the primary display. */
    int launcher_display_bounds[4];

    /* Set by the renderer when a control asks for the host file dialog. The
       renderer has no SDL_Window and must stay free of platform dialog calls,
       so it raises this and the event loop in main.c consumes it. */
    bool request_file_picker;
    unsigned content_flow_serial;
    /* What each kind of file picker was last asked for (player_app_pick_begin): its reply is
       used only while this is still the request and its screen is still showing. */
    PlayerPickTicket pick_ticket[PLAYER_PICK_KIND_COUNT];
    unsigned pick_serial;
    PlayerStageImportLease *pending_content_import;
    char pending_content_path[NK_MAX_PATH];
    /* A copy that was not kept, which main.c's worker checks and deletes (#5531). Only while
       the launcher's loop runs (declines_on_worker); elsewhere it is finished at once. */
    PlayerStageImportLease *declined_content_import;
    bool declines_on_worker;
    /* main.c's worker copies a picked disc into the imports folder, whose lock it holds. */
    bool disc_copy_running;
    /* An imported copy may have lost its last user while it could not be deleted (another disc is
       being copied, a game runs): player_app_clean_imports tries again. */
    bool imports_cleanup_due;
    bool imports_cleanup_blocked;  /* The library may still name imports at their old paths. */
    /* The running copy of a picked file, on every page the picker opens from (#4917):
       "Copying the picked file (42%)...", empty while none runs. The line's Cancel sets
       content_import_cancel_requested, which main.c's job takes. */
    PlayerInputFilesPick input_files;
    char content_import_notice[96];
    bool content_import_cancel_requested;
    /* Add to library ended: the UI opens this game's page once (player_app_show_added_game). */
    bool open_added_title;
    PlayerGameIdentity added_title;
    /* The Fonts & System step requests the host folder dialog for PSP font import through
       this flag; the event loop in main.c opens it. */
    bool request_font_folder_picker;
    bool request_cheat_db_picker;
    /* Saves > Add a save (#1883) asks for the host folder dialog for saves_pick_game;
       main.c opens it, and the folder picked waits in saves_picked (saves_pick_ready) until
       the Saves dialog takes it. A cancelled dialog leaves nothing. */
    bool request_save_folder_picker;
    /* Saves > Copy to a folder (#4495): the UI asks and stops, main.c drives the host's copy. */
    PlayerSaveCopy save_copy;
    /* A title's Enhanced page asks for the host folder dialog to choose its texture pack
       (player_app_begin_texpack_pick); main.c opens it and hands the folder to
       player_app_take_texpack_pick. texpack_pick_disc is the game the dialog was opened for, so
       a pick that completes after the page closed or moved still reaches that game alone. */
    bool request_texpack_folder_picker;
    char texpack_pick_disc[PLAYER_DISC_ID_KEY_LEN];
    /* The game (normalised disc ID) whose requested launch leaves its texture pack out, armed by
       the refusal card's "Play without the pack" together with its request_launch and taken by
       that launch alone (player_app_launch_begin), whether it starts or not. A new request clears
       it, and so does the event loop when it drops the request without a launch. */
    char launch_without_pack[PLAYER_DISC_ID_KEY_LEN];
    /* Play online (#5842): this launch starts the original game, taken like
       launch_without_pack. started_online keeps it for the latest launch, so an error card's
       Restart game starts the same thing. */
    char launch_online[PLAYER_DISC_ID_KEY_LEN];
    char started_online[PLAYER_DISC_ID_KEY_LEN];
    /* The game whose requested launch first replaces its installed package with the inbox's
       (#4498), armed by the title page's Replace and play (player_app_request_replace_and_play)
       and taken like launch_without_pack. */
    char launch_replace_package[PLAYER_DISC_ID_KEY_LEN];
    /* The game whose requested launch may add the inbox's build, by Import or by Replace: armed
       only by Add in the "Add this game build?" question (player_app_add_build_answer), here or
       for the exported file the build was unpacked from (player_app_ask_add_build), and taken
       like launch_without_pack. Without it no launch installs a build from the inbox. */
    char launch_add_build[PLAYER_DISC_ID_KEY_LEN];
    PlayerAddBuildAsk add_build_ask;
    PlayerOnlineStart online_start;
    bool update_check_available;   /* this build has a transport for it (main.c, at start) */
    /* "Start without these saves" (#2744), armed by the SAVES_NOT_MOVED card with its
       request_launch and taken by that launch alone, like launch_without_pack: the game's key
       and the old folders the user chose to leave out of the first move, one per line. */
    char launch_leave_out_key[PLAYER_DISC_ID_KEY_LEN];
    char launch_leave_out_saves[NK_LAUNCH_STICK_FOLDERS_CAPACITY];
    bool launch_leave_out_unreadable;
    /* The player's version, recorded in the shared stick's layout record when a launch writes
       it first (set by the event loop at start). */
    char player_version[32];
    /* The first move of the old save folders to the shared stick, while a launch runs it
       (#2744): the start card shows the groups copied of all, and Cancel asks the launch to
       stop after the group it copies (the event loop passes the request on). */
    bool stick_move_active;
    size_t stick_move_done;
    size_t stick_move_total;
    bool stick_move_cancel_requested;
    /* The pack of the title whose Enhanced page is open, read when the page opens or the pack
       changes (player_app_title_pack_info), so the page never scans a folder each frame. */
    char texpack_page_key[PLAYER_DISC_ID_KEY_LEN];
    char texpack_page_path[NK_MAX_PATH];
    PlayerTexturePackInfo texpack_page_info;
    PlayerGameIdentity saves_pick_game;
    bool saves_pick_ready;
    char saves_picked[NK_MAX_PATH];
    /* How far the last player_app_restore_saves got when it stopped after it had restored some
       of the saves, which only a restore onto the shared stick does: how many it restored, and
       how many it was to restore. Both 0 after any other restore. */
    size_t saves_restore_written;
    size_t saves_restore_to_write;
    /* The library card requests a package-status worker retry through this
       flag; worker creation and queue ownership stay on the main event loop. */
    bool request_package_status_retry;
    PlayerRuntimeCheck *runtime_check; /* Play waits for the packaged files to pass. */
    /* A control asked to start game `request_launch_index`. The launch runs
       on a worker the event loop in main.c owns (#1298), so renderers raise
       this instead of starting the game from draw code. */
    bool request_launch;
    int request_launch_index;
    PlayerGameIdentity request_launch_game;
    /* Factory reset's Reset button asked for the reset. The event loop runs
       it, because only it knows which background jobs are still working. */
    bool request_factory_reset;
    /* The same for Delete everything, the second question's button (#4318). */
    bool request_factory_delete;
    /* VIEW_CONFIRM_FACTORY_RESET shows that second question, and its box (off until the user
       ticks it): also delete the logs and the disc images in the folders. Both are off again
       whenever the view changes. */
    bool factory_delete_asked;
    bool factory_delete_extra;
    /* What the second question's reset frees, and what the box adds; the storage worker
       measures both when measure_factory_delete asks. */
    bool measure_factory_delete;
    PlayerFactoryDeleteSize factory_delete_size;
    uint64_t factory_delete_bytes;
    uint64_t factory_delete_extra_bytes;
    /* When the reset first had to wait for a job (player_app_factory_reset_step); 0: it
       has not. */
    uint64_t factory_reset_waiting_since_ms;
    /* The reset moved the user data aside: the player quits without saving
       anything and starts a fresh copy of itself, which opens on a first run. */
    bool factory_reset_done;
    /* What that reset could not delete, one path a line; empty when nothing is left. */
    char factory_reset_leftover[(PLAYER_FACTORY_RESET_FOLDERS + 1) * (NK_MAX_PATH + 66)];
    /* A launch is checking the package or starting the process on that
       worker; `launch_pending_disc_id` and its card's image, `launch_pending_iso_path`,
       name the game. The UI keeps drawing
       and shows the game as starting until the worker hands back. */
    bool launch_pending;
    char launch_pending_disc_id[NK_MAX_DISC_ID_LEN];
    char launch_pending_iso_path[NK_MAX_PATH];

    /* Controller settings and live input monitor (#357) */
    InputSettingsState input_settings;
    bool host_buttons_live[NK_HOST_BUTTON_COUNT];
    int16_t host_axes_live[NK_HOST_AXIS_COUNT];
    /* Why the last launch could not hand the runtime the mapping this disc
     * asked for, or an empty string. Drawn on the library card so a disc that
     * silently launched on the global mapping is never a mystery. */
    char input_profile_notice[192];

    /* Settings persistence */
    char settings_path[MAX_PATH_LEN];
    /* --experimental-60hz on the command line: for this session every title that
       has an enhancement package and does not resolve to Authentic launches its
       enhanced build, as Ace. Never saved with the settings. */
    bool experimental_60hz_session;
    /* --cheats or --cheats-file=<path> on the command line (#2639): cheats are on for this
       session's launches whatever the stored setting says, reading the named file when one
       was given (an absolute path) and the title's own file otherwise. Never saved. */
    bool cheats_session;
    char cheats_session_file[MAX_PATH_LEN];
    /* Session recording (#4969): the game whose next start is recorded, by its image, or empty
       for none. One game at a time and never saved: a start that works, choosing another game or
       closing Nakagawa turns it off. */
    PlayerGameIdentity record_next;
    NkProcessHandle play_review;
    NkFileLock play_review_lock;
    int play_cursor;
    uint64_t play_now;
    struct { uint64_t next_ms; bool offer; } play_cache[MAX_LIBRARY_GAMES];
#ifdef NK_PLAYER_STATE_TEST_SEAMS
    unsigned play_lookups;
#endif
    /* The running or last recorded session of this launcher: its game, its file, and what the
       file was found to hold when the session ended. */
    PlayerGameIdentity recording_game;
    char recording_path[NK_MAX_PATH];
    PlayerRecordingState recording_state;
    uint64_t recording_bytes;
    uint32_t recording_end_frame;
    /* Settings > Enhanced opened from a title's page (player_app_open_title_enhanced): that
       game's normalised disc key, so a re-sync that reorders the games cannot point the page at
       another game; empty for the library's page. Any other view clears it, and a re-sync that
       no longer lists the game closes the page. */
    char enhanced_page_disc[PLAYER_DISC_ID_KEY_LEN];
    /* Settings > PSP fonts was opened from a game's page (its font note's Get fonts from my
       PSP), so Back goes to that page rather than to Settings. Any other view clears it. */
    bool fonts_page_from_title;
    /* The third-party notices were opened from About, so Back goes there. Any other view clears it. */
    bool notices_from_about;
    bool fonts_page_details;
    /* The removal question stays over the PSP fonts page (#5592). */
    bool asking_remove_fonts;
    /* The build whose written card shows its output lines (its session_generation; 0 for
       none), so the next build's card starts with them hidden (#5357). */
    uint64_t build_details_generation;
    /* A warning about the settings file or the launcher window (load, fullscreen): every
       Settings page shows it, and it stays while the cause does. */
    char settings_notice[NK_MAX_PATH + 128];
    /* What Clear shared library cache, Remove build tools or Refresh cover art just did, for
       Settings > Build tools and cache alone (#4762, #4763). Another action or leaving the
       page clears it (player_app_set_view). Includes the folder of moved build tools. */
    char settings_result[NK_MAX_PATH + 128];
    /* Steam artwork (#2810): the Find artwork page, whether its consent page shows over Settings >
       Online, and what is known of the key: its length and where it is kept, never the key. */
    NkSteamArtPage steam_art;
    bool steam_art_settings_open;
    size_t steam_art_key_chars;
    const char *steam_art_key_note;
    /* Cover art cache state (#2632): a refresh bumps the generation, so a batch started
       before it no longer counts, and missing covers are asked for once more; size_label backs
       Settings > Build tools and cache without stat'ing every frame. */
    uint8_t cover_art_state[MAX_LIBRARY_GAMES];
    uint64_t cover_art_generation;
    /* Discs with no cover art found this session: a library sync resets
       cover_art_state, so these are not requested again until Refresh. */
    NkCoverArtMisses cover_art_misses;
    PlayerCoverArtRefresh cover_art_refresh;
    /* A request also invalidates an older result still on the worker. Empty
       labels mean the size is unknown, never zero. */
    bool measure_build_storage;
    bool measure_cover_storage;
    /* From a request until its result lands: an empty label then reads
       "Measuring…", not "unknown". */
    bool build_storage_measuring;
    bool cover_storage_measuring;
    char shared_cache_size_label[32];
    char tools_size_label[32];
    char cover_art_cache_size_label[32];
    bool request_cover_art_refresh;
    /* The operating system's display preferences, as player_app_read_system_preferences
       last read them: what an AUTO accessibility choice follows. */
    bool system_reduced_motion;
    bool system_high_contrast;
    /* A game cannot read the system's reduced motion itself (Android): it is told the
       launcher's answer when it starts (#5951). */
    bool game_takes_system_motion;
    /* settings.json was written by a newer player: it is kept as it is, and
     * settings_notice says so on every Settings page. Found at start, this session
     * runs on the defaults (player_app_load_settings); found by a later save, it
     * keeps the settings it has (player_app_persist_settings). */
    bool settings_newer_schema;
    /* settings.json is there but could not be opened or read in full (another
     * program holding it, an I/O error): it is kept as it is, this session runs
     * on the defaults, and player_app_save_settings does not replace it, so a
     * passing failure never costs the user their settings (audit 2026-11-17). */
    bool settings_unreadable;
    /* The last save of the settings failed, or no settings file could be named at start, so
     * what changed since is in memory only: every Settings page and the library say so until
     * a save works (#5585). Not set for a file this session never saves over (the two flags
     * above), which settings_notice names. */
    bool settings_save_failed;
    /* This run keeps the first-launch nickname prompt down (#2197): a --screenshot, --view
       or scripted run shows the page it names. Memory only: nickname_asked and settings.json
       are left as they are. */
    bool nickname_prompt_held;
    bool settings_found;
    /* The same for the question about newer versions (#5840), also where this player cannot
       check for updates. */
    bool update_question_held;
    /* Why the library shows no saved games although library.json exists (a newer
     * player wrote it, or it could not be read), or an empty string. Shown on the
     * Library screen. */
    char library_notice[PLAYER_SAVES_STATUS_LEAD_MAX + PLAYER_ERROR_DETAILS_MAX];
    /* library.json did not load at start, so the games it holds are unknown: the build
     * queue waits instead of dropping them as gone (#5584). A saved add ends it, since
     * that reads the file again; a waiting game still not in it then keeps its place
     * (PlayerRebuildEntry.awaits_game). A factory reset says then that it can't tell which
     * disc images of the library stay. */
    bool library_not_loaded;
    PlayerRemoveAsk remove_ask;  /* set by a removal whose saves could not be backed up (#5807) */
    /* The backup before play of save_backup_disc_id failed: save_backup_notice names the game and
     * why on the library, until a backup of that game works or it leaves the library. One that left
     * a homebrew program's folder out counts as failed (#5625). */
    bool save_backup_failed;
    char save_backup_disc_id[NK_MAX_DISC_ID_LEN];
    char save_backup_notice[PLAYER_SAVE_BACKUP_NOTICE_MAX];
    char save_backup_originals_disc_id[NK_MAX_DISC_ID_LEN];
    char save_backup_originals_notice[PLAYER_SAVE_BACKUP_NOTICE_MAX];
    char saves_left_out[NK_MAX_PATH]; /* the odd stick entry the log named last, so once each */
    bool vulkan_missing;       /* Android says it has no Vulkan 1.1 (player_vulkan_missing) */
    /* The earlier data folders of a Linux or macOS install are in use and the new one exists too
     * (#324, nk_data_layout_notice): both named, for the whole run, or an empty string. Shown on
     * the Library screen. */
    char data_folder_notice[4u * NK_MAX_PATH + 192u]; /* NK_DATA_LAYOUT_NOTICE_MAX */

    /* Files dropped on the window together (#2007): SDL sends them one event at a
     * time between a begin and a complete. The files and folders wait together for the collection worker. */
    char first_drop[16][NK_MAX_PATH];
    char (*drop_paths)[NK_MAX_PATH];
    size_t drop_capacity;
    size_t drop_count;       /* queued disc images, in drop order */
    size_t drop_next;        /* the next queued image to open */
    size_t drop_opened;      /* this batch's disc images opened before a later drop joined it */
    size_t drop_seen;        /* every file this batch has seen */
    size_t drop_new;         /* of those, the files of the drop that arrives or came last */
    size_t drop_not_taken;   /* of those, the files past the queue's limit */
    size_t drop_skipped;     /* of those, the files that are not disc images */
    size_t drop_demos;       /* copies of demos already in the library */
    char drop_skipped_name[96]; /* the first of them, by its file name */
    size_t drop_too_long;    /* of those, the files whose path does not fit a queue slot (#4737) */
    char drop_long_name[96]; /* the first of them, by its file name */
    bool drop_long_pending;  /* a lone file was refused for its path; player_app_drop_show_refusal says so */
    bool drop_joined;        /* a later drop joined this batch while files of it waited (#5909) */
    bool drop_active;        /* between player_app_drop_begin and player_app_drop_finish */
    bool drop_held;          /* dropped over the nickname question, which goes first (#4650) */
    PlayerView drop_held_view; /* the view it was dropped on, where it opens afterwards */
    char drop_notice[512];
    bool drop_notice_visible; /* the library has shown it; leaving the library clears it */
    /* What a start that opens the launcher ignored on its command line (an unknown option, or a
     * file handed to the program, by its file name only), for the whole run, or an empty string
     * (player_cli_notice in main.c). Shown on the Library screen with the notices above. */
    char cli_notice[640];
    /* After the start that finished the first move to the shared stick (#2744), whether the game
     * then ran or not: the saves two
     * old folders held with different bytes, which copy is on the stick and where the other
     * is kept, as the library shows it once. */
    char kept_copies_notice[1024];
    bool kept_copies_notice_visible; /* the library has shown it; leaving it clears it */
    /* After a run whose save recovery refused a save folder and had not recovered it by the end
     * of the run (#4584, BOOT_EVENT phase=savedata_recovery_refused): the game, the save folders
     * by name (never a path), that their files were kept and what to do, as the library shows it
     * once. It ends sooner when each of those saves was restored, or when a later run of the game
     * leaves none of them unfinished. */
    char save_refused_notice[768];
    bool save_refused_notice_visible; /* the library has shown it; leaving it clears it */
    /* A cancel that returns to the library (#4884): the build tools download, a build, or a
     * conversion started from the library, as the library shows it once. */
    char cancel_notice[192];
    bool cancel_notice_visible; /* the library has shown it; leaving it clears it */
    /* A game removed with its saves on the shared stick (#3511, #5918): its title, and how many
     * saves stayed there, as the library shows it once. Or what became of the saves of a removal
     * that stopped (#6038), with room for the path of the ones that are left. */
    char removed_notice[NK_MAX_PATH * 3 + 128];
    bool removed_notice_visible; /* the library has shown it; leaving it clears it */
    /* The old save folders an older Nakagawa wrote to after the move (#4585), as
     * player_app_older_saves_check_finish last kept them, every one, ordered by folder name
     * without case: the library marks those games, and older_saves_notice names them once on the
     * library after the player starts. Freed by player_app_free_older_saves. */
    PlayerOlderSave *older_saves;
    size_t older_save_count;
    PlayerOlderSavesState older_saves_state;
    bool older_saves_announced; /* the notice of this start was made, or found nothing to name */
    char older_saves_notice[768];
    bool older_saves_notice_visible; /* the library has shown it; leaving it clears it */
    /* The save folders the running launch's boot events name as refused and not recovered
     * since, by their own names, in a list that grows with the run (save_refused_cap rows), with
     * save_refused_index holding 1-based row indices in a power-of-two table so lookup stays fast
     * for long lists (#6249); save_refused_total is how many the runtime holds refused after its
     * last event, which also counts a folder the list had no memory left to keep. Freed by each
     * launch, and once the run's end has named them. */
    char (*save_refused)[NK_SAVEDATA_EVENT_NAME_MAX];
    size_t save_refused_count;
    size_t save_refused_cap;
    size_t *save_refused_index;
    size_t save_refused_index_cap;
    unsigned long save_refused_total;
    /* What the last run of each game left refused (#4850), oldest first, for its Saves page's Set
     * this save aside. Kept until the launcher closes and never written down: a refusal is what
     * one run found, and the next run that meets the save finds it again, while a list on the
     * disk could still name a save that another window or program had repaired since. */
    PlayerRefusedSave refused_saves[PLAYER_REFUSED_SAVES_MAX];
    size_t refused_save_count;
    /* What save_refused_notice is about: the game, and the saves still refused, which a restore or
     * a later run of the game takes off (#5918). save_noted_unnamed counts the ones the run had no
     * memory left to name. Freed with the notice. */
    char (*save_noted)[NK_SAVEDATA_EVENT_NAME_MAX];
    size_t save_noted_count;
    unsigned long save_noted_unnamed;
    char save_noted_disc_id[NK_MAX_DISC_ID_LEN];
    char save_noted_title[NK_MAX_TITLE_LEN];

    /* Window & layout metrics */
    int window_width;
    int window_height;
    bool enable_focus_handoff;
    bool child_window_ready;
    /* The runtime reported its first frame (BOOT_EVENT phase=first_frame) for the
       running launch. Decides whether a short clean exit ran the game (#306);
       child_window_ready, set earlier by window_ready, drives the start watch. */
    bool child_first_frame;
    bool child_guest_started;
    char running_sha1[41];
    /* The renderer the latest launch named in its window_ready event, "" until then. The kept
       run log can have lost that line (#4179). Cleared by each launch. */
    char child_renderer[32];
    /* The running launch's Local play room is open: the runtime wrote
       NK_LOCAL_PLAY_ROOM_OPEN_EVENT and not yet the closed line (#4747). */
    bool local_play_room_open;
    /* Start watch for the running launch (#1290): the first running check was
       logged, the child wrote its first boot event, and the "still no boot
       event" developer-log note was written. Cleared by each launch. */
    bool launch_running_check_logged;
    bool child_boot_event_seen;
    bool child_boot_wait_noted;
    /* How the latest launch draws its picture, from its render_path boot event (#2151):
       known once the event is read, for the disc that launch started. Cleared by each
       launch. Hide on the game's page hides that fallback's notice for the rest of this
       player session. */
    bool render_path_known;
    NkRenderPath render_path;
    char render_path_disc[MAX_DISC_ID_LEN];
    bool render_notice_hidden[NK_RENDER_FALLBACK_COUNT];
    /* Missing device features appear on the page and trigger the library indicator.
       Hide remembers each disc's dismissed features for this player session. */
    char render_features_text[512];
    char render_notice_with_features[1024];
    char render_card_text[640];
    struct {
        char disc_id[MAX_DISC_ID_LEN];
        uint32_t features;
    } render_feature_dismissals[MAX_LIBRARY_GAMES];
    int render_feature_dismissal_count;
    /* What the GPU renderer of the latest launch hands to the software renderer for long
       enough to slow the game, from its render_fallback boot events (#2151): one bit per
       NkRenderEffect, and the sentence that names them. Cleared by each launch. Hide on the
       game's page hides it for that game and the effects it named, for the rest of this
       player session: another game, or an effect it did not name, shows it again. The last
       game hidden is the one remembered. */
    int fsr1_session_preset;          /* requesting preset for the current launch */
    NkFsr1Refusal fsr1_session_refusal;
    int twin_session_preset;         /* only a preset that requested full colour for this launch */
    NkTwinRefusal twin_session_refusal;
    /* What the last session that asked said of each optional display part: 1 it runs here, -1 this
       display or graphics driver cannot (the part's row says so), 0 not asked in this player session. */
    int8_t display_option[NK_DISPLAY_OPTION_COUNT];
    int scale_session_preset;        /* only a preset that asked for more than 1x for this launch */
    int scale_session_asked;         /* the render scale it asked for */
    PlayerMovePage move;
    bool performance_page;           /* VIEW_SETTINGS shows its Performance mode page (#5339) */
    uint16_t render_effects;
    char render_effects_text[384];
    uint16_t render_effects_hidden;
    char render_effects_hidden_disc[MAX_DISC_ID_LEN];
    bool close_confirmation_pending;
    char boot_event_file_path[MAX_PATH_LEN];
    bool should_quit;

    /* The developer log: the player's own events, kept in memory on this PC
       and shown only with developer mode on. Lines are redacted (profile path
       and user name replaced) when they are added. */
    PlayerDevLog dev_log;

    /* A PSN package being converted to its disc image on a worker the event
       loop in main.c owns. Progress and cancel use the setup wizard's panel;
       return_view is where the picked disc continues once it is done. */
    PlayerPsnPackage psn_package;
    bool psn_conversion_active;
    bool psn_conversion_requested;
    PlayerView psn_conversion_return_view;
    /* inspecting_game as it was before the conversion took it for the package, for the card
       or the wizard the conversion goes back to. */
    GameRecord psn_conversion_return_game;
    bool psn_conversion_return_selected;    /* wizard.iso_selected then */

    /* Games built by an older Nakagawa, and the Rebuild all queue. */
    PlayerOutdatedState outdated;
    PlayerRebuildQueue rebuild_queue;
    PlayerBuildDiscCheck build_disc_check;
    bool defer_program_checks;   /* the window has a frame loop to take the answer */
    PlayerBuildDiscRequest program_check;
    PlayerView program_return;
    bool program_taken;
    bool stage_after_check;      /* --stage */
    bool build_disc_worker;     /* its worker still runs, a cancelled one too (main.c) */
    /* Games just added, in the order their setup ended, until their package check says whether
       they need a build (Settings > Build games when added, #4009). */
    PlayerRebuildEntry added_games[MAX_LIBRARY_GAMES];  /* disc_id and image, as in the queue */
    int added_game_count;
    bool added_games_read_only;  /* a newer file, or one we could not read or set aside */

    /* The added images waiting for their disc check, and the one running. */
    PlayerDiscCheckState disc_check;
    NkDiscDat disc_list;
    NkDiscListSource disc_list_source;
    bool disc_list_loaded;
    char disc_list_note[512];
    bool request_disc_list_picker;

    /* The library image the running game was started from (its card's iso_path):
       a card raised when it stops names that image, not only its disc ID. */
    char running_iso_path[NK_MAX_PATH];
    /* Discord status (#2259): what the running game shows, set when it starts, and the
       client that sends it (player_app_discord_tick). */
    char running_title[NK_MAX_TITLE_LEN];
    PlayerPlayMode running_play_mode;
    /* The game that runs, or is starting, took its settings with Online play or Local play on,
       and was not told to stop (player_app_launch_begin). */
    bool running_online_play;
    bool running_local_play;
    unsigned running_changes;      /* PLAYER_RUN_* */
    int64_t running_start_ms;      /* Unix time in milliseconds */
    NkDiscordClient discord;
    bool discord_ready;            /* discord is initialised */
};

/* State management API */
void player_app_init(PlayerApp *app);
/* Set up command-line options before opening the profile. */
void player_app_init_defaults(PlayerApp *app);

/* Start copies its paths. Poll on the main thread publishes rows
   while looking and adopts one saved library after Add. Read rows until close,
   except during SAVING and SETUP when the worker owns them. Only Setup checks
   whole discs and requests builds. The worker can also call candidate.
   Cancel discards a search without waiting. Only shutdown joins unfinished work. */
const char *player_path_base_name(const char *path);
bool player_collection_candidate(const char *name);
bool player_collection_start(PlayerApp *app, const char *const *paths, size_t count);
void player_collection_poll(PlayerApp *app);
void player_collection_tick(PlayerApp *app, size_t index); /* SIZE_MAX toggles all */
bool player_collection_add(PlayerApp *app);
bool player_collection_pending(PlayerApp *app, int index); /* -1 for all previews */
bool player_collection_queue(PlayerApp *app);
bool player_collection_setup(PlayerApp *app); /* explicit build queue request */
void player_collection_close(PlayerApp *app);
void player_collection_shutdown(PlayerApp *app);
/* Android draws the start mark between these two parts of player_app_init. */
void player_app_init_profile(PlayerApp *app);
void player_app_init_data(PlayerApp *app);
/* Sets library_notice and library_not_loaded from what nk_library_load returned into
 * app->library: a newer player's library.json is named and kept, and one that could not
 * be read is said, never read as empty. */
void player_app_note_library_load(PlayerApp *app, NkResult load_result);
bool player_app_add_game(PlayerApp *app, const GameRecord *game);
/* Re-adding a disc that is already in the library re-inspects it, which yields a
 * record with no staging state. When `incoming` is the same disc as `existing`
 * (disc ID, version and image size), carry over the staged-asset state, the
 * prepared root and last-played time so re-adding never discards a completed
 * extraction. Returns true when anything was carried over. */
bool player_merge_readded_game(const GameRecord *existing, GameRecord *incoming);

/* The Redump list the disc labels follow. The paths are filled in on the launcher's thread; the
   read itself touches no PlayerApp, so a worker can do it. */
typedef struct {
    char data_root[NK_MAX_PATH];
    char bundled[NK_MAX_PATH];
    NkDiscDat dat;
    NkDiscListSource source;
    NkDiscExpandStatus status;
} PlayerDiscListRead;
void player_app_disc_list_paths(const PlayerApp *app, PlayerDiscListRead *read);
void player_disc_list_read(PlayerDiscListRead *read);
/* Takes over what was read and corrects the labels. A list that the user imported or reset
   meanwhile stays, and the one read is freed. */
void player_app_disc_list_take(PlayerApp *app, PlayerDiscListRead *read);
/* All of it at once, before the first frame. */
void player_app_disc_list_load(PlayerApp *app);
/* A NULL file switches back to the bundled list. */
bool player_app_disc_list_change(PlayerApp *app, const char *file);

/* Disc verification (PlayerDiscCheckState). Queue the image of a game in the
 * library for a check: a disc the user added (not a sample or a showcase demo)
 * with an image path. False when it is not one, is waiting already, or the
 * queue is full (logged, and the library's line says so). */
bool player_app_disc_check_queue(PlayerApp *app, const GameRecord *game);
/* The next image to hash, when none is being hashed and nothing a whole-image
 * read would slow down is running (a game, a launch or a package build); it is
 * then the running check. verified_elsewhere: a verified image in the library
 * has its disc ID. */
bool player_app_disc_check_take(PlayerApp *app, PlayerDiscCheckItem *out,
                                bool *verified_elsewhere);
void player_app_disc_check_progress(PlayerApp *app, int percent);
/* The running check ended. A hashed image's record gets its hashes and tier,
 * under the library lock; a cancel the library asked for ends the checks
 * waiting too; anything else leaves the record unchecked and sets the note.
 * The reason goes to the developer log either way. */
void player_app_disc_check_finish(PlayerApp *app, const NkDiscVerification *check);
void player_app_disc_check_cancel(PlayerApp *app);
void player_app_disc_check_hide_note(PlayerApp *app);
/* The library's line: the running check's progress, else the note. False when
 * there is nothing to show; *offers_cancel says its button is Cancel, not Hide. */
bool player_app_disc_check_line(const PlayerApp *app, char *out, size_t out_size,
                                bool *offers_cancel);
/* A checked image's card badge ("Verified retail", "Unlisted copy", "Unknown
 * dump") and the title page's sentence about it; NULL when it is not checked. */
const char *player_disc_tier_badge(uint32_t tier);
const char *player_disc_tier_note(uint32_t tier);

/* Privacy: the user's profile folder is shown as "~" wherever text is drawn, so
 * a screenshot or screen share does not show the account name. Only whole path
 * components match (the profile "name" does not match "name2"), Windows matching
 * ignores case and accepts either separator, and the rewrite never grows the text.
 * player_display_text_with_home takes the profile folder explicitly;
 * player_display_text uses the current user's profile (USERPROFILE on Windows,
 * HOME elsewhere). The folder is found as given and as it resolves, so one behind a
 * link is hidden in both spellings. Stored paths never change. */
size_t player_display_text_with_home(const char *in, const char *home,
                                     char *out, size_t out_size);
size_t player_display_text(const char *in, char *out, size_t out_size);

bool player_app_remove_game(PlayerApp *app, int game_index);

/* Remove from library (#1304). What Nakagawa built for one game, found from
 * its disc ID under the player's own roots (never from a stored path): the
 * built package (with Android's import record of it, #4942), the build cache,
 * and the disc files it extracted. The disc image on the user's PC is never
 * part of it. Two groups are listed apart and
 * go only when asked: the saves, and the disc copy (#2003): the decrypted
 * files (titles/<ID>/decrypted, which may also hold files the user put there)
 * and the disc image Nakagawa expanded or converted (<data>/discs/<ID>). */
typedef enum {
    PLAYER_REMOVAL_PACKAGE = 0,
    PLAYER_REMOVAL_BUILD_CACHE,
    PLAYER_REMOVAL_EXTRACTED,
    PLAYER_REMOVAL_TEXPACK,      /* the pack added from a .zip (#4081), never a folder the player chose */
    PLAYER_REMOVAL_KIND_COUNT
} PlayerRemovalKind;

/* The fixed paths (thirteen folders, the import record, the disc's record and the texture pack,
   sixteen at most),
   enhanced builds and stopped-build copies share the plan's 31 tally walks. The last bit is
   reserved for imported copies. */
#define PLAYER_REMOVAL_PATH_CAP 31
#define PLAYER_REMOVAL_IMPORT_WALK 31u

typedef struct {
    char path[NK_MAX_PATH];
    /* A top-level child kept when the folder is deleted (the saves inside
       the extracted disc files), or empty. */
    char keep_child[16];
    PlayerRemovalKind kind;
    bool saves;              /* this path is save data */
    bool disc_copy;          /* this path is the opt-in disc copy and decrypted files */
    bool input_record;       /* this file is the disc's record: deleted last, if unused */
    uint64_t bytes;
} PlayerRemovalPath;

typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    PlayerRemovalPath paths[PLAYER_REMOVAL_PATH_CAP];
    size_t path_count;
    uint64_t kind_bytes[PLAYER_REMOVAL_KIND_COUNT];
    bool kind_present[PLAYER_REMOVAL_KIND_COUNT];
    bool has_saves;
    uint64_t saves_bytes;
    bool has_disc_copy;
    uint64_t disc_copy_bytes;
    char imported_discs[2][NK_MAX_PATH];
    /* What deleting them frees beside the folders above: a copy that is a hard link of a
       file in one of those counts there. */
    uint64_t imported_bytes;
    /* Another image in the library has this disc ID (a retail disc beside its
       fan translation) and uses the same folders and saves, so only the
       record goes and paths stays empty. */
    bool files_shared;
    /* The saves are the game's own units on the shared stick, not a path of this plan. */
    bool saves_on_stick;
} PlayerRemovalPlan;

/* The words for `why` in the question a removal asks (#5807), or "" for NONE. */
const char *player_no_backup_text(PlayerNoBackup why);
/* Why a title cannot be removed now, or NULL when it can: a showcase demo,
 * a game that starts or runs, a build, a disc copy or another removal in progress. */
const char *player_app_removal_blocker(const PlayerApp *app, int game_index);
/* What a cancelled build that is still ending, or the worker of its disc check, makes the player
 * wait for, or NULL when there is none. Remove, Factory reset and Clear shared library cache show
 * it while their button waits, and the button works again once both have ended (#5921, #6154). */
const char *player_app_build_stopping_text(const PlayerApp *app);
/* Whether Remove is offered for a title: nothing blocks it, or only a cancelled build that is
 * still ending, which the Remove card waits for. */
bool player_app_removal_offered(const PlayerApp *app, int game_index);
/* Fills plan with what exists now for the title, without sizes: no folder is walked and no
 * disc copy is read, so the card opens at once (#5531). False when Remove is
 * not offered for the title (player_app_removal_offered) or its disc ID is not a plain folder
 * name. */
bool player_app_list_game_removal(const PlayerApp *app, int game_index,
                                  PlayerRemovalPlan *plan);
/* Adds the sizes to a listed plan. Tens of thousands of files take seconds, so the launcher
 * runs it on a worker, over a player_app_worker_copy. stop (NULL for none) ends it early:
 * false, and the sizes are incomplete. */
bool player_app_measure_game_removal(const PlayerApp *app, int game_index, PlayerRemovalPlan *plan,
                                     bool (*stop)(void *ctx), void *stop_ctx);
/* Both: the list and its sizes. */
bool player_app_plan_game_removal(const PlayerApp *app, int game_index,
                                  PlayerRemovalPlan *plan);
/* This session keeps its library, saves and settings in the portable data folder beside
 * the executable (#1850): the root it started with, whether or not portable.txt is still
 * there (#4583). False when it was started with --user-data-root, which wins at start. */
bool player_app_uses_portable_data(const PlayerApp *app);
/* The one logs folder (NK_PATH_LOGS, #2003), created if missing: the player's, the games'
 * and the package builds' and build tools' logs, the folder Settings opens. */
bool player_app_logs_dir(char *out, size_t out_size);

/* What else goes with a removal: the saves, the disc copy and decrypted files. */
#define PLAYER_REMOVE_ALSO_SAVES 1u
#define PLAYER_REMOVE_ALSO_DISC_COPY 2u
/* The saves go without the backup before it: only the answer to remove_ask passes this (#5807). */
#define PLAYER_REMOVE_WITHOUT_BACKUP 4u
/* Removes the title from the library and deletes what the plan lists; the
 * saves and the disc copy only when `also` names them (PLAYER_REMOVE_ALSO_*).
 * Every folder is checked again just before it goes. Before anything goes, every save is
 * tried: it moves aside, to a ".<name>-remove-<stamp>" folder on the same disk and outside
 * every folder a removal deletes, and straight back. One that cannot move stops the removal
 * with nothing removed (#4947). So does a backup that no longer finds the saves the removal
 * saw (#4946). Then the built files go first and the saves last, so a folder that cannot be
 * deleted leaves the saves alone (#5921). The saves go together or not at all: one opened
 * since the try sends them all back, the game stays listed, and error says that the built
 * files are gone and the saves are not.
 * On failure the library entry stays and error says what was left.
 * A backup that cannot be made (PlayerNoBackup) stops it too, and app->remove_ask then holds
 * what to ask: whether to delete the saves without one (#5807). It is empty after every other
 * outcome, a save that cannot be read or that changed meanwhile and a stick in use included.
 * Then error names any save that could not go back, or could not be deleted.
 * With the saves on a READY shared stick (PlayerSavesPlace), the game's units are backed up
 * first and only its own are deleted, under the stick lock; the old per-game folder stays.
 * On success there, error and removed_notice name the removed game and count its shared units and
 * all unclaimed units left on the stick, each only when there are any.
 * While the first move runs, or with a layout record that cannot be used, a removal with
 * the saves is refused and nothing changes. */
bool player_app_remove_game_and_data(PlayerApp *app, int game_index, unsigned also,
                                     char *error, size_t error_size);
/* A removal in its three parts, so the launcher keeps drawing while it works (#5531). begin
 * and finish run on the thread that owns the app; player_removal_work_run runs on a worker and
 * touches only the work, which holds its own copy of the app. */
typedef struct {
    PlayerApp *app;       /* the copy */
    int game_index;
    unsigned also;
    char stamp[24];       /* the backup's, taken before the worker starts */
    /* How long an imported disc copy that goes waits for another copy's check, which holds the
       imports lock. It waits before anything is deleted, and refuses the removal after that. */
    unsigned imports_wait_ms;
    PlayerStageImportHold *imports; /* the lock, from then to the end of the run */
    /* Called on the worker while it waits for another copy's check, after each file deleted and
       while the disc copy is read. False stops the removal at that point. What is left stays
       the game's: it is still in the library, and the next Remove takes the rest. Once the library's entry goes, only the
       deletion of the checked disc copy follows, and nothing asks any more. */
    bool (*step)(void *context, PlayerRemovalPhase phase, uint32_t files, int percent);
    void *step_context;
    uint32_t files;
    bool stopped;
    bool library_written;
    bool noticed;
    bool ok;
    char error[PLAYER_ERROR_DETAILS_MAX];
} PlayerRemovalWork;
/* Takes the copy and sets app->removal. False, with the reason, when the title can't be
 * removed now. */
bool player_app_removal_begin(PlayerApp *app, int game_index, unsigned also,
                              PlayerRemovalWork *work, char *error, size_t error_size);
void player_removal_work_run(PlayerRemovalWork *work);
/* What player_app_remove_game_and_data returns and says; frees the copy. */
bool player_app_removal_finish(PlayerApp *app, PlayerRemovalWork *work, char *error,
                               size_t error_size);
/* From begin to finish. No game, build or disc check starts then, and nothing else writes the
 * library: main.c holds a disc or package check's result and a picked or dropped disc until it
 * is over. */
bool player_app_removal_running(const PlayerApp *app);
/* A removal or work on the saves (saves_job) runs: its page stays until it ends, so a picked or a
 * dropped disc waits. */
bool player_app_page_is_held(const PlayerApp *app);
/* A copy of the app for a worker that only reads it; free() releases it. What its pointers
 * name still belongs to the app. NULL without memory. */
PlayerApp *player_app_worker_copy(const PlayerApp *app);

/* ---- Saves: back up, restore, add a save (#1883) ----
 *
 * Every game's saves are on one shared Memory Stick, <saves>/Memory Stick (NK_PATH_SAVES,
 * #2744): the folder a package launch with no SR_MEMSTICK hands the runtime as SR_MEMSTICK
 * (nk_launch.c), once the first move has made it READY. A title's saves there are its units on
 * the stick, as nk_memstick_read_game_units gives them, and the Saves page works on those
 * (PlayerSavesPlace below). When the saves folder has
 * no layout record, and while the first move runs, a title's saves are still its old Memory
 * Stick folder, <saves>/<disc ID> (player_app_save_folder), and the whole folder is one backup.
 * A backup is a store-only
 * ZIP (src/core/nk_zip.h) in <user data>/titles/<disc ID>/save-backups, a folder Remove from
 * library and a disc-copy removal leave alone; its name is
 * "<disc ID>-saves-<YYYYMMDD-HHMMSS>[-before-restore|-before-add|-before-remove|-before-launch][-n].zip".
 * Nothing is uploaded: saves never leave this PC (AGENTS.md section 5). */
typedef enum {
    PLAYER_SAVE_BACKUP_MANUAL = 0,      /* Back up saves */
    PLAYER_SAVE_BACKUP_BEFORE_RESTORE,  /* the saves a restore replaced */
    PLAYER_SAVE_BACKUP_BEFORE_ADD,      /* the saves before Add a save replaced one */
    PLAYER_SAVE_BACKUP_BEFORE_REMOVE,   /* the saves Remove from library deleted */
    PLAYER_SAVE_BACKUP_BEFORE_LAUNCH   /* automatic snapshot before Play */
} PlayerSaveBackupKind;

#define PLAYER_SAVE_BACKUP_KIND_COUNT 5

typedef struct {
    char path[NK_MAX_PATH];
    char name[128];         /* the file name */
    char stamp[16];         /* YYYYMMDD-HHMMSS, local time */
    unsigned sequence;      /* 1, or n for a later backup in the same second */
    PlayerSaveBackupKind kind;
    uint64_t bytes;
} PlayerSaveBackup;

typedef enum {
    PLAYER_SAVES_DONE = 0,
    PLAYER_SAVES_NOTHING,   /* there are no saves to back up */
    PLAYER_SAVES_EXISTS,    /* Add a save: a save of that name is there; ask before replacing */
    PLAYER_SAVES_FAILED,    /* error says what, in plain words */
    /* Add a save on the shared stick: the save's name begins with none of the game's names, so
       it may be another game's save; ask before adding it */
    PLAYER_SAVES_ASK_NAME,
    PLAYER_SAVES_STOPPED    /* the work's step said to stop: everything is as it was */
} PlayerSavesResult;

/* Where the Saves page works (#2744), by the layout record of the saves folder
 * (nk_memstick_layout.h):
 * - OLD_FOLDER: there is no record and no shared stick, as always on Android. Every action works on
 *   <saves>/<slot>, all of which is the game's. Its backups leave out what they do on the stick
 *   (below), and the archive's comment then says so: Restore puts such a backup back unit by unit,
 *   and one of the whole folder in the place of the folder. Remove with saves deletes the folder, so
 *   it needs a backup of all of it, or asks.
 * - MOVING: the first move to the shared stick is under way, or stopped before its end (the
 *   refusal tells which by the stick lock: a game's start finishes it). Back up and Open save folder work
 *   on the old folder; Restore, Add a save and Remove with saves refuse with SAVES_NOT_MOVED,
 *   since a write there would change a folder the move has planned to copy.
 * - SHARED_STICK: the stick is READY. The actions work on the game's units on it, as
 *   nk_memstick_read_game_units classifies them (its own and shared units; an unclaimed unit is
 *   no game's), and every write holds the stick lock (<saves>/.nakagawa-stick.lock) taken with
 *   no wait: a held lock refuses at once with STICK_IN_USE.
 *   - Back up zips the game's units, named relative to the stick, in the same folder and with
 *     the same names as before. An install that the backup can't hold beside the saves
 *     (NK_ZIP_MAX_*) is left out and named (#5625): a PSP/GAME folder (a disc game's data, a
 *     homebrew program), or a PSP/SAVEDATA folder whose files are those of the disc's
 *     PSP_GAME/INSDIR. The backup before play leaves out all installs of a disc game. Of a homebrew
 *     program's own folder both hold what it wrote and its small own files, a save that came with
 *     the folder among them (nk_pbp_homebrew_written), and the archive's comment says so with the
 *     version of the program; where that can't be told, and before a removal, a restore or an added
 *     save, the folder is one unit. Before the first start, when nothing of the program is on the
 *     stick, both take those small files from its import.
 *   - Restore writes back the archive's units (an old whole-folder backup is stick-relative
 *     too), one at a time through a staged copy outside the stick, and records them as the
 *     game's in its claims record when no other rule gives them to it. A unit it replaces moves
 *     whole to Kept copies/<disc ID>-restore-<stamp>/; another game's unit and a shared one are
 *     not written, and are named. A homebrew program's files go back file by file into its folder,
 *     and one that the archive doesn't hold gets the import's bytes back if it was changed since. A
 *     file that the program made after the backup stays. When the program there is another version,
 *     its import is gone or a file has no place there, none of them does, and the folder is named.
 *   - Add a save copies into the stick's PSP/SAVEDATA, asks first (ASK_NAME) for a name that
 *     begins with none of the game's names, refuses another game's or a shared save of that
 *     name, and moves the save it replaces to Kept copies/<disc ID>-add-<stamp>/.
 *   - Open save folder opens the stick's PSP/SAVEDATA.
 *   - Remove from library with saves backs up the game's units, then deletes only its own. An
 *     install left out of that backup stays, and the removal names it.
 *   The old per-game folders are only read in this state: nothing here changes or deletes one.
 * - REFUSED: the record is newer, damaged or unreadable, or the stick or its record is gone. Every
 *   action refuses with the record's code (SAVES_LAYOUT_NEWER, SAVES_LAYOUT_DAMAGED,
 *   SAVES_LAYOUT_IO, SAVES_LAYOUT_RECORD_MISSING, SAVES_LAYOUT_STICK_MISSING).
 * In every place an action that needs the stick lock refuses with SAVES_FOLDER_NOT_WRITABLE, and
 * names the saves folder, when this account may not open or make the lock file there (#5988). */
typedef enum {
    PLAYER_SAVES_OLD_FOLDER = 0,
    PLAYER_SAVES_MOVING,
    PLAYER_SAVES_SHARED_STICK,
    PLAYER_SAVES_REFUSED
} PlayerSavesPlace;

/* One unit of a game on the shared stick, for the Saves card. */
typedef struct {
    char path[NK_MAX_PATH];  /* relative to the stick, with '/': "PSP/SAVEDATA/ULUS99999DATA00" */
    uint64_t bytes;
    bool unread;
    bool shared;             /* another library game claims it too */
} PlayerSaveUnit;

typedef enum {
    PLAYER_SAVE_UNITS_PROBLEM_OTHER = 0,
    PLAYER_SAVE_UNITS_RECOVERY_OLD,     /* in the listed game's own old folder */
    PLAYER_SAVE_UNITS_RECOVERY_SHARED,
    PLAYER_SAVE_UNITS_RECOVERY_UNKNOWN  /* an unreadable marker, or another game's old folder */
} PlayerSaveUnitsProblemKind;

typedef struct {
    PlayerSavesPlace place;
    size_t unit_count;       /* the game's units, its own and shared */
    size_t shared_count;     /* of them, the shared ones */
    uint64_t bytes;          /* the size of all of them, a file in several units once (#4892) */
    uint64_t own_bytes;      /* the size of its own ones, without a file a shared one also
                                names: what Remove with saves deletes */
    size_t unclaimed_count;  /* units on the stick no library game claims */
    bool part_unread;        /* a part of the units could not be read, so bytes is not all of it */
    /* Unclaimed save folders that an older build of this game may have made. */
    size_t unsure_count;
    /* Entries on the stick that are no saves Nakagawa can use (a link, a name such as "notes.",
       names that differ only in capitals): how many there are, and the first as text to show.
       With left_out_own it is one of this game's saves, and nothing that needs a backup of
       them works until it is gone. */
    size_t left_out_count;
    bool left_out_own;
    char left_out[NK_MAX_PATH];
    char problem[NK_MAX_PATH + 256]; /* why the units could not be read, "CODE: sentence", or "" */
    bool record_missing;     /* place is REFUSED: a stick is or was there, but its record is not */
    bool stick_missing;      /* place is REFUSED: the record says the stick is ready, but it is not there */
    PlayerSaveUnitsProblemKind problem_kind;
    char recovery_path[NK_MAX_PATH * 2]; /* the whole path of a failed swap recovery, or "" */
    char half_restored[NK_MAX_DISC_ID_LEN]; /* the game whose restore was cut off with some of its saves
                                               back and some not, or "" */
} PlayerSaveUnitSummary;

#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Trailing JSON whitespace to exercise the settings writer at its byte limit. */
extern int g_player_state_test_settings_padding;
/* Test seam: the most rows the list of refused saves may grow to; growing past it fails as it
   does when memory runs out (#4851). */
extern size_t g_player_state_test_save_refused_rows_max;
/* Test seam: the largest hash index table the refused-save list may allocate; growing past it
   fails as it does when memory runs out (#6249). */
extern size_t g_player_state_test_save_refused_index_cap_max;
/* Test seam: folder-name comparisons made while updating the run's refused-save list (#6249). */
extern size_t g_player_state_test_save_refused_compares;
/* Test seam (player-state test build only): called in player_app_monitor_game_session
   after its live read of the session file and before it checks whether the child
   still runs, so a test can append what a child wrote between those two points. */
extern void (*g_player_state_test_after_live_read)(PlayerApp *app);
/* Test seam: the first move's step callback of a start whose caller sets none (a start
   through player_app_launch_game), so a test can change an old folder during the copy. */
extern bool (*g_player_state_test_stick_move_step)(void *context, size_t done, size_t total);
/* Test seam: the nth deletion, and the nth put-back (of a disc image or, when a reset stops, of
   a folder), a factory reset makes from now fail, as one refused by the system would; 0 turns either off. */
void player_factory_reset_test_fail(unsigned delete_nth, unsigned stay_nth);
/* Test seam: a factory reset goes on although something that stays gets too long a path. */
void player_factory_reset_test_skip_length_check(bool skip);
/* Test seam: called once a factory reset has decided what stays and before it moves the first
   folder, where another program can still write the library file; NULL turns it off. */
void player_factory_reset_test_before_move(void (*fn)(void *context), void *context);
/* Test seam for the first write after a reset finds no library or backup. */
void player_factory_reset_test_library_missing(void (*fn)(void *), void *context);
/* Test seam: the host whose exit codes a finished run's card reads, so a test can end a game as
   Android's title process does. */
extern NkHostKind (*g_player_state_test_run_host)(void);
/* Test seam: the folder of a portable copy, whose packs settings.json keeps relative (#6037), in
   place of the running program's; NULL turns it off. */
void player_test_set_portable_folder(const char *folder);
/* Test seam: the nth deletion, and the nth put-back (of a disc image or, when a reset stops, of
   a folder), a factory reset makes from now fail, as one refused by the system would; 0 turns either off. */
void player_factory_reset_test_fail(unsigned delete_nth, unsigned stay_nth);
/* Test seam: a factory reset goes on although something that stays gets too long a path. */
void player_factory_reset_test_skip_length_check(bool skip);
#endif

/* The calls that put a removal's recovery record in its file, which a test may refuse. */
typedef enum {
    PLAYER_RECORD_STEP_START,    /* before the first of them; can't be refused */
    PLAYER_RECORD_STEP_MAKE,
    PLAYER_RECORD_STEP_WRITE,
    PLAYER_RECORD_STEP_CLOSE,
    PLAYER_RECORD_STEP_DELETE    /* of a file that isn't needed any more */
} PlayerRecordStep;

#if defined(NK_SAVES_TEST_SEAMS)
/* Test seam (player-state test build only): the nth rename the saves code makes from now
   fails, as a rename refused by the system would; 0 turns it off. */
void player_saves_test_fail_rename(unsigned nth);
/* The same, but the nth rename and every one after it fail, as a crash at that point would
   leave the folders. */
void player_saves_test_fail_renames_from(unsigned nth);
/* The nth rename, and with all_after every later one, is carried out and reported as failed, as a
   network drive does that loses the answer; 0 turns it off. */
void player_saves_test_lose_rename_replies(unsigned nth, bool all_after);
/* Asked before a new recovery record gets its name. True refuses it, after setting the system's error
   as the refused rename would. */
extern bool (*g_player_saves_test_refuse_record_name)(void);
/* The same for the calls that put the record in its file. */
extern bool (*g_player_saves_test_refuse_record_file)(PlayerRecordStep step);
/* The room for the text of a record: `bytes`, or as much as it always has for 0. With 1 there is no
   memory for it. */
void player_saves_test_record_room(size_t bytes);
/* While set, the swap record stays when a swap ends, as a stop before its removal leaves it. */
void player_saves_test_fail_swap_finish(bool fails);
/* While set, a restore's plan can't be removed, as while another program has it open. */
void player_saves_test_hold_plan(bool holds);
/* What becomes of the system's words in the middle of a sentence. */
void player_saves_test_drop_full_stop(char *text);
/* As if Nakagawa stopped at the nth rename: it and every later one fail, and the record of the
 * saves on their way stays. 0 ends it. */
void player_saves_test_stop_at_rename(unsigned nth);
/* Every delete while set is carried out and reports an error, as a network drive can. */
void player_saves_test_lie_at_removes(bool lies);
/* As if Nakagawa stopped at the nth delete of a save moved aside: it and every later one fail, and
 * the record stays. 0 ends it. */
void player_saves_test_stop_at_remove(unsigned nth);
/* Told of each step whose order on the disk matters: "sync" a folder, "end" the recovery record,
   "delete" a save a removal moved aside, each just before it is done. */
extern void (*g_player_saves_test_watch_disk)(const char *step, const char *path);
/* As the renames, for the folder syncs the saves code makes (not nk_zip's own): the nth from now
   fails, as a folder that cannot be put on the disk would; 0 turns it off. */
void player_saves_test_fail_sync_dir(unsigned nth);
/* The same for the deletes of the saves Remove from library moved aside (#4947): the nth from
   now fails and deletes nothing, as a file another program holds would; 0 turns it off. */
void player_saves_test_fail_remove(unsigned nth);
/* The same, but the nth delete and every one after it fail. */
void player_saves_test_fail_removes_from(unsigned nth);
/* Asked before a removal makes a folder for a save it moves aside (`folder`), and before it moves
   one to `path`. True refuses it, after setting the system's error as the refused call would. */
extern bool (*g_player_saves_test_refuse_aside)(const char *path, bool folder);
/* Called with what the saves code is about to rename, so a test can hold a file open (#5900). */
extern void (*g_player_saves_test_before_move)(const char *from);
/* Called with the folder at the start of every backup, before the writer looks at it, so a test
   can change the saves between an action's own look at them and the backup (#4946). */
extern void (*g_player_saves_test_before_backup)(const char *folder);
/* Called with the private ZIP of Copy to a folder once it is written, before it is read back. */
extern void (*g_player_saves_test_copy_written)(const char *zip);
#endif
#if defined(NK_SAVES_TEST_SEAMS) || defined(NK_PLAYER_UI_REGRESSION_TEST)
/* The size of the shared stick and the free space of its drive that player_app_stick_usage
   takes instead of the real ones, so a test need not fill either; 0 and 0 turn it off. */
void player_saves_test_stick_room(uint64_t size, uint64_t drive_free);
#endif

struct NkKeystore;
/* Fills the key store of the disc check: the built-in game tables, and for a guest module
   (module true) also the two library-module recipes of the disc route (#3235). The store
   the executable is decrypted with never holds those two. False with a reason in error. */
bool player_disc_keys_load(struct NkKeystore *keys, bool module, char *error, size_t error_size);

/* The title's old Memory Stick folder (not created): <saves>/<disc ID>, or the title ID or
 * "unidentified" for a record without one, as nk_launch.c chooses. The Saves page works on it
 * when the saves folder has no layout record and no stick (PLAYER_SAVES_OLD_FOLDER), and while the
 * first move runs; Bring In reads it on a READY stick. */
bool player_app_save_folder(const GameRecord *game, char *out, size_t out_size);
/* The space the saves in `folder` take, in *bytes: 0 and true when it is missing or holds no
   data. False when a part of them could not be read; *bytes is then what could be. */
bool player_app_measure_saves(const char *folder, uint64_t *bytes);
bool player_game_play_time(const GameRecord *game, bool reset, uint64_t *ms);
bool player_copy_save_size(PlayerApp *worker, int index, PlayerSavesWatch *watch, uint64_t *bytes);
bool player_copy_sha256(const char *path, char hex[65], PlayerSavesWatch *watch);
/* Where the Saves page works now (PlayerSavesPlace above). For REFUSED, *code (when given) is
   the record's code; otherwise NULL. */
PlayerSavesPlace player_app_saves_place(const char **code);
/* The shared stick's PSP/SAVEDATA folder (not created). False when the saves folder cannot be
   named. */
bool player_app_shared_save_folder(char *out, size_t out_size);
/* The folder Open save folder shows for the title, made when it is missing: the old folder
   (while the first move runs, only one that exists), or the shared stick's PSP/SAVEDATA, made
   under the stick lock. False with a plain sentence in error, which names the code
   (SAVES_NOT_MOVED, STICK_IN_USE, a SAVES_LAYOUT_* code). */
bool player_app_open_save_folder_path(const PlayerApp *app, int game_index, char *out,
                                      size_t out_size, char *error, size_t error_size);
/* The title's units on a READY shared stick, in stick order: up to `cap` in out, and what they
   are in *summary (its place is set in every state; the counts only on the shared stick, and
   problem names a reader's refusal). Only reads. Returns the number written to out. */
size_t player_app_list_save_units(const PlayerApp *app, int game_index, PlayerSaveUnit *out,
                                  size_t cap, PlayerSaveUnitSummary *summary);
/* How full the shared stick is (#5716), counted as the runtime counts it before it lets a game
   write (src/rt/hle_io.c): each file in whole clusters, links not followed. */
#define PLAYER_STICK_LARGEST_CAP 3u
#define PLAYER_STICK_LOW_BYTES (512ull * 1024ull * 1024ull) /* room for a game's data install */
typedef struct {
    bool readable;          /* false: a folder on it could not be read; nothing below is set */
    uint64_t size;          /* what it holds at most */
    uint64_t used;
    uint64_t free_bytes;    /* what a game can still write: the drive can have less than the stick */
    bool drive_limits;      /* the drive's free space is that limit */
    bool low;               /* free_bytes is below PLAYER_STICK_LOW_BYTES */
    /* The largest folders, largest first: a save, a folder in PSP/GAME, or any other folder at the
       top of the stick or of PSP. */
    struct {
        char path[NK_MAX_PATH];  /* relative to the stick, with '/' */
        uint64_t bytes;
    } largest[PLAYER_STICK_LARGEST_CAP];
    size_t largest_count;
} PlayerStickUsage;
/* False, with *out cleared, when there is no READY shared stick or `watch` (asked before each entry,
   or NULL) stopped it. Only reads, and touches no app; walks the whole stick, so it is for a worker. */
bool player_app_stick_usage(PlayerStickUsage *out, PlayerSavesWatch *watch);
/* The sentences about room on the stick and in a backup, by host: on Android the stick is in the
   app's private storage, so they leave out each step that needs its folders (#5716). `what` is
   the free space (LOW), the largest save (TOO_BIG, or NULL to name none) or the folders
   (LEFT_OUT, STAYED). */
typedef enum {
    PLAYER_SAVES_TEXT_STICK_LOW = 0,
    PLAYER_SAVES_TEXT_DRIVE_LOW,
    PLAYER_SAVES_TEXT_TOO_BIG,   /* the saves alone pass a backup's limits */
    PLAYER_SAVES_TEXT_LEFT_OUT,  /* a backup left these PSP/GAME folders out */
    PLAYER_SAVES_TEXT_STAYED     /* a removal left them on the stick */
} PlayerSavesText;
void player_saves_room_text(NkHostKind host, PlayerSavesText which, const char *what, char *out,
                            size_t out_size);
/* The title's kept copies: the saves set aside with player_app_set_save_aside, newest first,
   then on a READY shared stick those of the first move, in plan order: each save of the
   title's old folder (its disc ID or title ID) that another old folder also held with
   different bytes, whose other copy is on the stick. Each is named relative to the saves
   folder, with '/': "Kept copies/ULUS10001/PSP/SAVEDATA/COMMON01". Up to `cap` in out, and
   only those still there; *total counts all of them. Only reads. */
size_t player_app_list_kept_copies(const PlayerApp *app, int game_index,
                                   char (*out)[NK_MAX_PATH], size_t cap, size_t *total);
/* The saves the title's last run left refused (#4584, #4850) that Set this save aside can move: a
   folder that is still there and that no other game uses. Up to `cap` names in out; *total counts
   all of them. A save that is gone is forgotten, but not while a swap record waits for its
   recovery, which may put it back; a restore, Add a save and a set-aside forget theirs too.
   Nothing on the disk changes. */
size_t player_app_list_refused_saves(PlayerApp *app, int game_index,
                                     char (*out)[NK_SAVEDATA_EVENT_NAME_MAX], size_t cap,
                                     size_t *total);
/* Set this save aside (#4850): moves the refused save `name`, one of the list above, whole and
 * unchanged out of the way, so the game can make a new save there. On the shared stick it goes to
 * Kept copies/<disc ID>-aside-<stamp>/PSP/SAVEDATA/<name>; from the game's own folder to
 * <disc ID>-aside-<stamp>/PSP/SAVEDATA/<name> beside it, where a restore leaves its old folder
 * too. A taken name gets "-2" and on. It is one rename under the stick's lock and the swap record
 * of Restore, so a stop leaves the save whole in one place, and the next recovery puts back a
 * move that did not finish. Refuses for the reasons Restore does, with a sentence in error. DONE
 * with the save's new path in kept; error then says so when the disk did not confirm the move. */
PlayerSavesResult player_app_set_save_aside(PlayerApp *app, int game_index, const char *name,
                                            const char *stamp, char *kept, size_t kept_size,
                                            char *error, size_t error_size);
/* The title's backup folder (not created). False without a disc ID that names a folder. */
bool player_app_save_backup_folder(const GameRecord *game, char *out, size_t out_size);
/* Why the title's saves can't be changed now, or NULL: a disc ID that can't name a folder,
 * or a game that starts or runs (it has the folder open). */
const char *player_app_saves_blocker(const PlayerApp *app, int game_index);
/* A read-only offer for the selected title on a READY stick. player_app_bring_in_begin starts
 * the confirmed write. */
typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    NkMemstickBringWatch watch;
    NkMemstickBringLook found;
} PlayerBringInLook;
/* It reads every byte of the game's old folder, so it has a part that leaves the window's thread
 * (#6085): begin fills `look` from the app, and player_bring_in_look_run, which touches only the
 * look and takes no lock, may run on any thread. False when there is nothing to read:
 * look->found.result says why. */
bool player_app_bring_in_look_begin(const PlayerApp *app, int game_index, PlayerBringInLook *look);
void player_bring_in_look_run(PlayerBringInLook *look);
/* The step after a save file or folder that could not be used (#4886). On Android the saves are
 * in the app's private storage: no drive to connect and no folder to open. */
typedef enum {
    PLAYER_SAVES_STEP_NONE = 0,
    PLAYER_SAVES_STEP_WRITE,  /* it could not be made or written */
    PLAYER_SAVES_STEP_READ,   /* it could not be found or read: free space would not help */
    PLAYER_SAVES_STEP_IN_USE  /* it could not be moved, as when a program has it open */
} PlayerSavesStep;
const char *player_saves_step(NkHostKind host, PlayerSavesStep step);
/* What the Saves page says when looking for an older save (`checking`) or bringing it in ended
 * with `result`: what to do next (#4886). The code is in the sentence only when the step is to
 * report it, as the page has no Copy details; the log always has it. */
void player_bring_in_problem(NkHostKind host, NkMemstickCollisionResult result, bool checking,
                             char *out, size_t out_size);
/* The Bring In question and its note for what the look found, with the date each copy was saved
 * (#4585): the copy in the game's old folder is the one the older Nakagawa saved, and the note says
 * which copy is the later one and which stays active. A date that could not be read leaves the
 * words without it. Reads no file. */
void player_app_bring_in_words(const NkMemstickBringLook *look, char *question,
                               size_t question_size, char *note, size_t note_size);
/* One look for old save folders an older Nakagawa wrote to after the move (#4585). It reads
 * whole save folders, so it has a slow part that leaves the UI thread (#5919):
 * player_older_saves_check_run touches only the check, only reads, takes no lock, and may run on
 * any thread; player_app_older_saves_check_finish (UI thread) keeps the finding and frees it. A
 * stopped check is no answer: player_older_saves_check_release drops it. */
typedef struct {
    char slot[NK_MAX_DISC_ID_LEN]; /* the one old folder to read, or "" for all */
    bool (*stop)(void *context);   /* asked before each folder and block read, or NULL */
    void *stop_context;
    /* Results. */
    char saves[NK_MAX_PATH]; /* "" when there is no shared stick, so no such save */
    NkMemstickCollisionResult result;
    bool record_current;
    NkMemstickChangedSource *found;
    size_t count;
    size_t passed_over; /* folders made after the move that could not be read */
} PlayerOlderSavesCheck;
void player_older_saves_check_run(PlayerOlderSavesCheck *check);
/* A check of all folders replaces app->older_saves; one of a single folder changes only that
 * folder's entry. After one of all folders, when the record's statuses differ from the finding
 * and the stick's lock is free, the record is updated ("changed-after-move" or "moved" again);
 * nothing else is written, and no save is moved. With `announce`, older_saves_notice names the
 * library games among them. A stick that is not ready has none; a check that could not read the
 * saves says so in the output with its named code, and the games are not called free of one. A
 * full check skips unreadable folders made after the move and keeps the other findings.
 * Play checks the game's own folder if there was no finding for it. */
void player_app_older_saves_check_finish(PlayerApp *app, PlayerOlderSavesCheck *check,
                                         bool announce);
void player_older_saves_check_release(PlayerOlderSavesCheck *check);
/* The check of all folders in one call, on this thread. */
void player_app_check_older_saves(PlayerApp *app, bool announce);
/* Whether the launcher's worker should check the folders now: nobody has an answer yet, the
 * window has shown `frames_shown` frames, at least one, no game starts or runs, and no Bring In
 * works in the folders it reads. */
bool player_app_older_saves_check_due(const PlayerApp *app, uint32_t frames_shown);
/* Bring In in its three parts, so the launcher keeps drawing while it reads and copies whole save
 * folders. begin and finish run on the thread that owns the app; player_bring_in_work_run runs on
 * a worker, or on this thread without one, and touches only the work. */
typedef struct {
    char saves[NK_MAX_PATH];
    char disc_id[NK_MAX_DISC_ID_LEN];
    NkMemstickPlanUnit offer;
    /* Asked on the worker before each entry and each block (NkMemstickBringWatch). False stops
       it, and nothing is brought in; once the whole save is at its place it is not asked. */
    bool (*step)(void *context, uint64_t done, uint64_t total);
    /* Asked after the save is in place, while the old folder is read again for the page. */
    bool (*closing)(void *context);
    void *context;
    /* Results. */
    NkMemstickCollisionResult result;
    PlayerOlderSavesCheck older;           /* after COPIED: this game's old folder, read again */
    /* What the page offers now. STOPPED: it was not looked for, as after a stop or a stick in use,
       which leave the offer as it was. */
    NkMemstickBringLook next;
} PlayerBringInWork;
/* COPIED: the work is ready to run and app->saves_job.running is set. Anything else is why not. */
NkMemstickCollisionResult player_app_bring_in_begin(PlayerApp *app, int game_index,
                                                    const NkMemstickPlanUnit *offer,
                                                    PlayerBringInWork *work);
void player_bring_in_work_run(PlayerBringInWork *work);
/* Keeps what the worker found and returns its result. The game's own entry in app->older_saves is
 * the one read after the copy, and the launcher's worker checks all folders again, for the record. */
NkMemstickCollisionResult player_app_bring_in_finish(PlayerApp *app, PlayerBringInWork *work);
void player_app_free_older_saves(PlayerApp *app);
/* The game's entry in app->older_saves, or NULL. */
const PlayerOlderSave *player_app_older_save(const PlayerApp *app, int game_index);
/* The older-saves notice's sentence for the games it does not name: "1 more game has one
   too." or "<n> more games have one too.". */
void player_older_saves_more_text(unsigned long extra, char *out, size_t size);
/* The Saves page's line about the saves on the shared stick that belong to no game. */
void player_saves_unclaimed_text(unsigned long count, char *out, size_t size);
/* `when` as a date in local time, such as "December 15, 2025". False, with out empty, when it
   cannot be told. */
bool player_app_save_date_text(int64_t when, char *out, size_t out_size);
/* The current local time as a backup stamp, YYYYMMDD-HHMMSS. */
void player_app_save_stamp_now(char *out, size_t out_size);
/* Writes a backup of the title's save folder (on the shared stick, its units), named with
 * `stamp`, and reads it back whole before keeping it. PlayerSavesPlace says what it leaves out.
 * NOTHING when the folder is missing or empty, or the game has no units on the stick, or nothing that
 * goes into a backup. out_path gets the new file's path. On DONE,
 * error names what was too big for the backup and left out, or is empty. */
PlayerSavesResult player_app_back_up_saves(PlayerApp *app, int game_index, const char *stamp,
                                           PlayerSaveBackupKind kind, char *out_path,
                                           size_t out_path_size, char *error,
                                           size_t error_size);
/* Copy to a folder (#4495): puts the ZIP Back up saves would make, read and locked as Back up
 * reads and locks the saves, into the private cache as copy->zip, and names the folder and the
 * file the host is to make. The title's backups are not touched. NOTHING as for Back up. `watch`
 * (NULL for none) is asked before each entry and after each block, first while the ZIP is written
 * and then while it is read back; when it says no the ZIP goes: STOPPED. */
PlayerSavesResult player_app_prepare_save_copy(PlayerApp *app, int game_index, const char *stamp,
                                               const NkZipWatch *watch, PlayerSaveCopy *copy,
                                               char *error, size_t error_size);
/* The same in three parts, so the launcher keeps drawing while whole saves are read. begin and
 * finish run on the thread that owns the app; run is for a worker, and touches only the work and
 * its own copy of the app. From begin to finish app->save_copy is PREPARING, and no game starts. */
typedef struct {
    PlayerApp *app;               /* the worker's copy */
    int game_index;
    char stamp[24];
    NkZipWatch watch;             /* the caller's, set after begin */
    PlayerSaveCopy copy;
    PlayerSavesResult result;
    char error[NK_MAX_PATH + 160];
} PlayerSaveCopyWork;
/* False: nothing to run, and work->error says why (empty when another copy is not over yet). */
bool player_app_save_copy_begin(PlayerApp *app, int game_index, PlayerSaveCopyWork *work);
void player_save_copy_work_run(PlayerSaveCopyWork *work);
/* DONE leaves app->save_copy ASKED, for the host to open its picker; anything else IDLE, with no
 * ZIP. `keep` false: nobody waits for it any more, so a finished ZIP goes too (STOPPED). */
PlayerSavesResult player_app_save_copy_finish(PlayerApp *app, PlayerSaveCopyWork *work, bool keep);
/* Deletes the ZIP that a copy left when the app was killed. Call it only while no launcher can make
 * one on this data folder: at the start, once this one holds the folder's single-instance lock. */
void player_app_clear_save_copy(void);
/* The Saves page's sentence for the end of a copy; empty for CANCELLED. True for DONE. */
bool player_app_save_copy_text(const PlayerSaveCopyResult *result, char *out, size_t out_size);
/* The title's backups, newest first: up to `cap` in out, and the number found in *out_total.
 * Files in the folder that are not named as backups are not listed. */
size_t player_app_list_save_backups(const PlayerApp *app, int game_index, PlayerSaveBackup *out,
                                    size_t cap, size_t *out_total);
/* Restores one of the title's backups. The archive is checked whole first (nk_zip.h); the
 * current saves are backed up (BEFORE_RESTORE), and a restore over saves that the backup then
 * does not find stops (#4946); the backup goes into a new folder beside the
 * save folder; only then is the save folder renamed to "<folder>-backup-<stamp>" (its path
 * in `kept`, empty when there were no saves) and the new one put in its place. Any failure
 * before that swap deletes the new folder and leaves the saves as they were; a failed swap
 * puts the old folder back. A swap that cannot be confirmed on the disk afterwards still returns
 * DONE (the saves are restored, and the old ones kept), with `error` saying so.
 * On the shared stick, and for a backup that isn't the whole save folder, the archive's units are
 * written one by one instead (PlayerSavesPlace), `kept` gets the folder of the units it replaced, in
 * Kept copies or "<folder>-aside-<stamp>" (empty when none), and on DONE `error` names the units it
 * did not write because they are another game's or shared, or a homebrew program's that changed. A unit
 * whose write fails part way is put back; the units written before it stay restored, and `error`
 * says where each one replaced is. */
PlayerSavesResult player_app_restore_saves(PlayerApp *app, int game_index,
                                           const char *backup_path, const char *stamp,
                                           char *kept, size_t kept_size, char *error,
                                           size_t error_size);
/* The title of the card for the last restore, which did not return DONE: "Your saves were not
 * restored", or how many it restored ("Saves restored: 1 of 2.") when it stopped after it had
 * restored some of them, since the usual title is false then. */
void player_app_restore_failed_title(const PlayerApp *app, char *title, size_t title_size);
/* Copies the save folder the user picked (a SAVEDATA/<ID> folder holding PARAM.SFO) into the
 * title's PSP/SAVEDATA. A save of that name already there is replaced only when `replace`
 * is true, after a backup (BEFORE_ADD); otherwise EXISTS and nothing changes. `added` gets
 * the save's folder name. On DONE, error may hold a note about something left behind.
 * A save whose PARAM.SFO marks it encrypted or cannot be read is refused (FAILED) before any
 * question and any copy (#2577): the runtime cannot load it, nor lets the game save over it.
 * On the shared stick a name that begins with none of the game's names returns ASK_NAME, and
 * nothing changes, unless `other_name` is true (the user said yes); a save of that name that is
 * another game's or shared is refused (FAILED); the save it replaces moves to Kept copies. */
PlayerSavesResult player_app_add_save(PlayerApp *app, int game_index, const char *picked_folder,
                                      bool replace, bool other_name, const char *stamp,
                                      char *added, size_t added_size, char *error,
                                      size_t error_size);
/* Back up, Restore and Add a save in three parts, so the launcher keeps drawing while they read
 * and copy whole saves (#6086). begin and finish run on the thread that owns the app; run is for a
 * worker, or for this thread without one, and touches only the work and its own copy of the app. */
typedef enum { PLAYER_SAVES_JOB_BACK_UP = 0, PLAYER_SAVES_JOB_RESTORE, PLAYER_SAVES_JOB_ADD } PlayerSavesJob;
typedef struct {
    PlayerApp *app;               /* the worker's copy */
    int game_index;
    char disc_id[NK_MAX_DISC_ID_LEN];
    PlayerSavesJob job;
    char path[NK_MAX_PATH];       /* RESTORE: the backup. ADD: the folder that was picked */
    bool replace, other_name;     /* ADD */
    char stamp[24];
    /* Its step is asked before each entry and after each block. False stops the work: STOPPED, with
       the saves, the backups and the picked folder as they were and nothing left of the attempt.
       Once the last step has begun (the finished backup or save goes to its place) it is not
       asked again. `total` is 0 until the copy begins. */
    PlayerSavesWatch watch;
    /* Results, as the three functions above give them. */
    PlayerSavesResult result;
    char kept[NK_MAX_PATH];
    char added[72];
    char error[PLAYER_ERROR_DETAILS_MAX]; /* a restore names the saves it left alone, and all fit */
} PlayerSavesWork;
/* False: nothing to run, and work->error says why. `path` is NULL for a backup. */
bool player_app_saves_work_begin(PlayerApp *app, int game_index, PlayerSavesJob job,
                                 const char *path, bool replace, bool other_name,
                                 PlayerSavesWork *work);
void player_saves_work_run(PlayerSavesWork *work);
/* Keeps what the worker noted for the app, frees the work's copy and returns its result. */
PlayerSavesResult player_app_saves_work_finish(PlayerApp *app, PlayerSavesWork *work);

/* Everything the Saves page says about a game's saves and backups, read in one go. That lists folders and
 * asks for every file's size, so it is for a worker, over a copy of the app (#6100). begin and finish run
 * on the thread that owns the app. */
#define PLAYER_SAVES_PAGE_LINES 4u
#define PLAYER_SAVES_PAGE_BACKUPS 64u
typedef struct {
    PlayerApp *app;                       /* the worker's copy */
    int game_index;
    char disc_id[NK_MAX_DISC_ID_LEN];
    PlayerSavesWatch watch;               /* asked before each file; stopped: there is no answer */
    PlayerRefusedSave refused_before[PLAYER_REFUSED_SAVES_MAX];
    size_t refused_before_count;
    /* Results. */
    PlayerSaveUnit units[PLAYER_SAVES_PAGE_LINES];
    size_t unit_count;                    /* of units[]; summary counts all */
    PlayerSaveUnitSummary summary;
    uint64_t old_bytes;                   /* the game's own folder, where that is the place */
    bool old_part_unread;
    char kept[PLAYER_SAVES_PAGE_LINES][NK_MAX_PATH];
    size_t kept_count, kept_total;
    char refused[PLAYER_SAVES_PAGE_LINES][NK_SAVEDATA_EVENT_NAME_MAX];
    size_t refused_count, refused_total;
    PlayerSaveBackup backups[PLAYER_SAVES_PAGE_BACKUPS];
    size_t backup_count, backup_total;
    bool backups_unread;                  /* their folder was not listed whole: there may be more */
} PlayerSavesPage;
/* False while a game starts, and without the memory for the copy. */
bool player_app_saves_page_begin(PlayerApp *app, int game_index, PlayerSavesPage *page);
void player_saves_page_run(PlayerSavesPage *page);
/* Frees the copy. True when the page of `disc_id` (NULL: none is open) may show what was read: it was
 * not stopped, and it is that game's. One that wasn't stopped takes a refused save that is gone off the
 * app's list, unless a run changed that meanwhile. With a NULL app it only frees. */
bool player_app_saves_page_finish(PlayerApp *app, PlayerSavesPage *page, const char *disc_id);

void player_app_set_view(PlayerApp *app, PlayerView view);
/* As player_app_set_view, for a view that the launcher opens by itself, such as the library after
   a build's check: it is not the player's move, so it cancels no open file picker (#5909). */
void player_app_set_view_by_launcher(PlayerApp *app, PlayerView view);
void player_app_set_error(PlayerApp *app, const char *code, const char *title, const char *msg, const char *recovery_label, PlayerView return_view);
/* A background check finished while open_card was on screen: hold its card or ready page. */
void player_app_defer_background_result(PlayerApp *app, const ErrorState *open_card);
void player_app_set_pick_again_error(PlayerApp *app, const char *code, const char *title,
                                     const char *message, PlayerView return_view);
/* The error card's recovery button: back to its return view, opening the disc picker only for a
   card that still asks to pick again; a failed build tools download retries instead. */
void player_app_error_recover(PlayerApp *app);
/* Esc and the controller's B on the error card: to the screen its recovery button leads to,
   without the button's action. The library when that screen can't be shown any more. */
void player_app_error_back(PlayerApp *app);
/* player_app_set_error, plus the technical text a plain card keeps in its
   details box and in Copy details (a tool's own error line, a path). */
void player_app_set_error_with_details(PlayerApp *app, const char *code, const char *title,
                                       const char *msg, const char *details,
                                       const char *recovery_label, PlayerView return_view);
/* The saves code writes a refusal as "CODE: sentence" (STICK_IN_USE, a SAVES_* code), for the log
   and Copy details. The player reads the sentence, which this returns; code gets the code, or ""
   for an error that names none. */
const char *player_saves_error_split(const char *error, char *code, size_t code_size);
/* player_app_set_error for such an error: the sentence is the card's, its code the details'. */
void player_app_set_saves_error(PlayerApp *app, const char *code, const char *title,
                                const char *error, const char *recovery_label,
                                PlayerView return_view);
void player_app_set_cli_not_found_error(PlayerApp *app,
                                        const char *recovery_label,
                                        PlayerView return_view);
/* The LAUNCHER_UNAVAILABLE text when the launcher cannot start (reason is the
   launcher's own error). built_without_launcher is true when this build was
   compiled without the SDL_Renderer or SDL3_ttf support the launcher needs, so
   the fix is to build again with them, not to reinstall. Otherwise a file is
   missing at run time: on Windows the release ZIP was extracted incompletely,
   elsewhere SDL3_ttf or the installed assets are absent. */
void player_launcher_unavailable_message(const char *reason, bool built_without_launcher,
                                         char *out, size_t out_size);
/* The same text for a named host (nk_platform_host_kind), so every host's words
   can be tested on any host. */
void player_launcher_unavailable_message_for_host(NkHostKind host, const char *reason,
                                                  bool built_without_launcher,
                                                  char *out, size_t out_size);
/* The opening of every DATA_DIR_UNAVAILABLE card: what the host could not
   resolve and which environment variables fix it (nk_platform_get_app_data_dir).
   Plain words, no code (the card's details and Copy details carry it). Each
   card adds its own closing words. */
const char *player_data_dir_unavailable_text(NkHostKind host);
/* The FOLDER_OPEN_FAILED card's sentence on how the host was asked to show a
   folder: Windows' own shell, Android's (through SDL), or xdg-open (through SDL)
   elsewhere. */
const char *player_folder_open_failure_hint(NkHostKind host);
/* The BUILD_TOOLCHAIN_MISSING card's sentence for the missing tool
   package_builder_toolchain_missing named, or NULL where the card shows that function's own
   message (Android, and Windows, which offers a download). */
const char *player_build_tool_missing_text(NkHostKind host, const char *tool,
                                           bool system_read_only);
/* FOLDER_OPEN_FAILED: the file manager could not be asked to show path (reason
   is the host's error, or empty). The card names the folder so the user can
   open it themselves, and returns to the view it was raised from. The path is the
   card's details and the reason its boundary text, so Copy details masks the one
   and keeps the other (#4647). */
void player_app_set_folder_open_error(PlayerApp *app, const char *path, const char *reason);
/* Dropped files (#2007). player_app_drop_begin starts a drop, player_app_drop_add adds each
   file, and player_app_drop_finish closes it. The first file starts a new batch; while files of
   the last batch wait, it joins that one and its files wait behind them (#5909), but one that
   waits already is not added twice. A drop without a
   file, such as a drag that leaves the window again, changes nothing. player_app_drop_finish is
   true when the caller opens the first file now; false when no file came, or the files joined a
   batch, which the library opens in turn. A lone file is returned as it is, whatever it
   is: the caller runs the single-file path it always has. Of several, the disc images (.iso,
   .cso, .zso, .chd, .pbp) are queued and the rest are skipped; drop_notice says which, once.
   player_app_drop_take then hands the queued images out one at a time, oldest first, and
   returns false when none is left, and while a drop is still arriving: a batch is taken only
   whole, after player_app_drop_finish has filtered it (#4989). A queue is cleared with its summary when the library is
   left with nothing queued. A path too long for a queue slot (the player reads no path of
   NK_MAX_PATH bytes or more, the file picker's limit too) is never queued and never
   truncated: a lone one is refused by player_app_drop_show_refusal (the picker's
   DISC_PATH_TOO_LONG card, or the wizard's status line), and one among several is named in
   the summary (#4737). */
void player_app_drop_begin(PlayerApp *app);
void player_app_drop_add(PlayerApp *app, const char *path);
bool player_app_drop_finish(PlayerApp *app);
/* Seal a mixed drop for the folder worker. Never open a path on the event thread. */
bool player_app_drop_finish_paths(PlayerApp *app);
/* After a finish that was false: whether the files joined a batch of which none has opened yet, on
   the Controls page. That page can keep the first drop back to say that a change was not saved
   (#5915), and then the next drop opens the batch, as a drop on any page does. */
bool player_app_drop_kept_by_controls(const PlayerApp *app);
bool player_app_drop_take(PlayerApp *app, char *out, size_t out_size);
/* Says why a lone dropped file whose path is too long opened nothing; a no-op otherwise.
   Call it once after player_app_drop_finish, when a worker does not own the game's files. */
void player_app_drop_show_refusal(PlayerApp *app);
/* Ignores the files of a drop, queue and summary both, and logs why (the player cannot take
   a new disc image while a worker owns the current game's files). */
void player_app_drop_discard(PlayerApp *app, const char *reason);
/* The Library screen's one notice line into out: a failed automatic
   save backup before play (#3405), omitted originals (#6192), settings that could not be saved
   (settings_save_failed, #5585), the data folder notice, the library file's notice, the drop
   summary, what the command line had that was ignored (cli_notice), the first move's kept copies
   (#2744), the saves the last run's recovery refused (#4584), the last cancel (#4884), a game
   removed with its saves (#5918) and the games an older Nakagawa saved after the move (#4585), in
   that order, each one that is set, joined by a space.
   Empty when none is set; a notice that does not fit whole is cut at the end of out, which
   PLAYER_LIBRARY_NOTICES_MAX bytes never does. */
#define PLAYER_LIBRARY_NOTICES_MAX \
    (sizeof(((PlayerApp *)0)->save_backup_notice) + \
     sizeof(((PlayerApp *)0)->save_backup_originals_notice) + \
     sizeof(NK_UI_STR(ADAPTER_SETTINGS_NOT_SAVED)) + \
     sizeof(((PlayerApp *)0)->data_folder_notice) + sizeof(((PlayerApp *)0)->library_notice) + \
     sizeof(((PlayerApp *)0)->drop_notice) + sizeof(((PlayerApp *)0)->cli_notice) + \
     sizeof(((PlayerApp *)0)->kept_copies_notice) + \
     sizeof(((PlayerApp *)0)->save_refused_notice) + sizeof(((PlayerApp *)0)->cancel_notice) + \
     sizeof(((PlayerApp *)0)->removed_notice) + \
     sizeof(((PlayerApp *)0)->older_saves_notice))
const char *player_app_library_notice_at(const PlayerApp *app, size_t index, size_t *count);
void player_app_library_notices_join(const PlayerApp *app, char *out, size_t out_size);
/* What is said about the saves once their page was left: as long as that page's own line. */
void player_app_say_saves_in_library(PlayerApp *app, const char *text);
/* The notice every Settings page shows into out: settings_notice, then settings that could not
   be saved (settings_save_failed), joined by a space. Empty when neither is set. */
#define PLAYER_SETTINGS_NOTICES_MAX \
    (sizeof(((PlayerApp *)0)->settings_notice) + sizeof(NK_UI_STR(ADAPTER_SETTINGS_NOT_SAVED)))
void player_app_settings_notices_join(const PlayerApp *app, char *out, size_t out_size);
/* Copies the first `length` bytes of text (to its NUL) into out[0..size) for a notice or a log
   line (#3781): a control character (C0, DEL, C1, a line or paragraph separator), a
   bidirectional control (U+061C, U+200E, U+200F, U+202A-U+202E, U+2066-U+2069), an invisible
   U+200B, U+2060 or U+FEFF, and a byte that does not begin a well-formed UTF-8 character each
   become one '?', so text a program was handed cannot hide or reorder what is around it. The
   copy ends at the last whole character that fits. Returns the bytes written. */
size_t player_visible_text(const char *text, size_t length, char *out, size_t size);
/* A second start of the launcher when one is already open on the same data folder (#2006, #3781):
   what it was asked to do, and whether the open window came to the front. */
typedef struct {
    bool start_game;         /* --launch-now or --launch-index */
    const char *disc_path;   /* --iso, or NULL */
    const char *ignored;     /* the ignored arguments, quoted (PlayerCli.ignored), or "" */
    bool ignored_bare;       /* a file handed to the program is among them */
    bool window_shown;       /* the open window was brought to the front */
} PlayerSecondStart;
/* The second start's message for a box into out: what it did not do and where to do it instead,
   then whether the open window could not be shown. False, with out "", when the window came to
   the front and nothing was asked of it. A --launch-title start has a box of its own. */
bool player_second_start_message(const PlayerSecondStart *start, char *out, size_t size);
/* A .iso by its name, or a compressed disc image or PSN package by its contents. */
bool player_path_looks_like_disc_image(const char *path);

/* LIBRARY_WRITE_FAILED: a title could not be stored in the library file. */
void player_app_set_library_write_error(PlayerApp *app);
/* LIBRARY_TITLE_NOT_FOUND: the add succeeded, but the title is not in the library afterward. */
void player_app_set_added_title_missing_error(PlayerApp *app);
/* LINK_OPEN_FAILED: the browser could not be asked to open url (reason is the
   host's error, or empty). The card puts the address in its details so the
   user can paste it into a browser, and returns to the view it was raised
   from (the library when raised from a card). */
void player_app_set_link_open_error(PlayerApp *app, const char *url, const char *reason);
/* The error card's words. The badge is a plain word
   for the kind of problem; an unknown code gets "Problem", never the code. */
const char *player_error_badge(const ErrorState *error);
/* The card title for a picked file refused at a named format boundary
   (IsoInspectResult.boundary_code): a compressed disc image, a disc image that
   is not of a PSP game, or a file that is no disc image at all. */
const char *player_disc_refusal_title(const char *boundary_code);
/* True when the card leads with its plain message and shows boundary_text as
   details; otherwise boundary_text is the message. */
bool player_error_leads_with_message(const ErrorState *error);
/* What the error card's Details box shows: the card's details, else its technical boundary
   when the card leads with its sentence, else nothing. A card that keeps its code and steps
   in Copy details only (card_without_details) shows nothing there. */
const char *player_error_card_details(const ErrorState *error);
/* "Restart game", "Try again", "Open data folder", or NULL when the card has no such button. */
const char *player_error_retry_label(const ErrorState *error);
/* Run the card's retry action. False when it has none or its game is gone, which a card of
   its own then says. True once the action ran: Restart game asks for the launch
   (player_app_request_launch), Try again starts the build, and a new refusal shows its own
   card (#5912). */
bool player_app_retry_from_error(PlayerApp *app);
/* The card's Open data folder, which is about no game and so no retry: asks for the data folder
   its details name and leaves the card up. False when the card has no such button. */
bool player_app_open_error_folder(PlayerApp *app);
/* The report Copy details puts on the clipboard: version, problem, code, game,
   disc ID and version, stage, details, log file, the system, the renderer,
   the package check and the last runtime boot events. The user's profile
   folder is shown as "~", outside paths as "<path>", the user name as
   "<user>", and the machine name as "<host>", in each value on its own, so the
   report's labels stay whatever the names are (#4648). Only the clipboard sees it;
   nothing is sent anywhere. Returns its length, 0 when a value could not be
   redacted. */
size_t player_app_format_error_report(const PlayerApp *app, const char *version,
                                      char *out, size_t out_size);
/* The same report with the profile folder, user name and machine name given
   explicitly: the profile folder is shown as "~" (player_display_text_with_home),
   the user name as "<user>" and the machine name as "<host>". */
size_t player_app_format_error_report_for(const PlayerApp *app, const char *version,
                                          const char *profile, const char *user,
                                          const char *host, char *out, size_t out_size);
/* Settings > Problem report's Copy details on Android, which has no Python to write the ZIP
   with: the report above, of the last problem if there was one, then the newest developer log
   lines that fit after the same redaction, at most this many, oldest first. */
#define PLAYER_LOG_REPORT_LINES 40u
#define PLAYER_LOG_REPORT_LINE_MAX (PLAYER_DEV_LOG_LINE_MAX * 5u + 64u)
/* One redacted log line for the preview and Copy details. */
bool player_report_log_line(const PlayerApp *app, size_t index, char *out, size_t out_size);
size_t player_app_format_log_report(const PlayerApp *app, const char *version,
                                    char *out, size_t out_size);

/* Report this game (docs/ONLINE_FEATURES.md "Reports"). These are links the user
   opens in their own browser; the player makes no network call for them. */
#define PLAYER_REPORT_REPO_URL NK_UPDATE_REPOSITORY_URL
#define PLAYER_REPORT_CATEGORY "compatibility-reports"
/* The longest report link. Windows hands a link to the browser through the
   shell, whose limit is INTERNET_MAX_URL_LENGTH (2083 characters); GitHub's
   own 414 limit is far above that. 2000 keeps clear of the shell's limit. */
#define PLAYER_REPORT_URL_MAX 2000u
/* What a report link carries, and nothing else: no path, log or setting. */
typedef struct {
    const char *title_name;
    const char *disc_id;
    const char *disc_version;
    const char *version;      /* "v0.1.0 (commit 3efc890)" */
    const char *platform;     /* player_platform_name() */
    const char *problem;      /* the named boundary or stop code; "" from a title page */
    const char *recording;    /* how the game's last recorded session ended (#4969): its result,
                                 size and last frame, never its name, path or input; NULL or "" for none */
} PlayerReportFacts;
/* "Windows (x86-64)", "Linux (arm64)", ...: the system the player was built for. */
const char *player_platform_name(void);
/* Percent-encodes UTF-8 text for a query value: RFC 3986's unreserved set
   (A-Z a-z 0-9 - . _ ~) stays, every other byte becomes %XX. Appends to out
   at *used and stops before a character whose encoding would pass `limit`
   characters, so the cut is never inside an escape or a UTF-8 sequence.
   Returns false when it had to stop. */
bool player_url_encode_append(const char *in, char *out, size_t out_size, size_t *used,
                              size_t limit);
/* The new-discussion link in Compatibility reports, title and body filled in
   (at most PLAYER_REPORT_URL_MAX characters). The text passes through the
   same redaction as Copy details, with this profile folder, user name and
   machine name, before it is encoded. Returns false when out is too small. */
bool player_report_discussion_url(const PlayerReportFacts *facts, const char *profile,
                                  const char *user, const char *host,
                                  char *out, size_t out_size);
/* The Compatibility reports search for a disc ID. */
bool player_report_search_url(const char *disc_id, char *out, size_t out_size);
/* An issue's page. */
bool player_report_issue_url(unsigned int issue, char *out, size_t out_size);
/* The open issue that tracks a named stop boundary, from the player's table of
   known causes (player_state.c, k_known_causes); 0 when none does. */
unsigned int player_known_issue_for_boundary(const char *boundary);
unsigned int player_error_known_issue(const ErrorState *error);
/* The card is about a game that stopped, crashed or did not start, so it
   offers Report this game. */
bool player_error_offers_report(const ErrorState *error);
/* The short cause a report names: "stopped at <boundary>", or the stop code
   and its exit code. */
size_t player_error_report_problem(const ErrorState *error, char *out, size_t out_size);
/* The report link for library game `game_index`, from the error card when
   error is non-NULL, else from its title page; the current user's profile
   folder and name are redacted. */
bool player_app_report_url(const PlayerApp *app, int game_index, const ErrorState *error,
                           const char *version, char *out, size_t out_size);
/* Text after a leading "[CODE] " or "CODE: " prefix, so a card shows the
   sentence, not the code. */
const char *player_plain_reason(const char *text);
/* What a runtime stop boundary needed, in plain words ("ad hoc wireless play",
   "a processor feature", ...); "a system feature" for an unknown name. */
const char *player_runtime_stop_feature(const char *boundary);
/* True when Android answered that it has no Vulkan 1.1, which every game needs there (#4872).
   `answer` is NK_ANDROID_VULKAN_1_1 from the launcher: "1", "0", or empty or NULL when the device
   gave no answer, which says nothing. */
bool player_vulkan_missing(NkHostKind host, const char *answer);
/* For a game that ended during startup, reason is the Windows DLL error,
   the Android TitleLibrary.StartFailure word, or NULL. */
void player_early_exit_details(NkHostKind host, int exit_code, const char *reason,
                               uint64_t elapsed_ms, char *out, size_t out_size);
/* The title and message of the window-unavailable card (#5083). A PC's names a window and a
   display; Android's names neither, and says what a phone's player can do. */
typedef struct {
    const char *title;
    const char *message;
} PlayerCardText;
PlayerCardText player_window_unavailable_card_for_host(NkHostKind host);
/* The cards for a game that ended on its own: RUNTIME_SEMANTIC_BOUNDARY (the
   runtime stopped at a named boundary, tracked by issue when non-zero),
   RUNTIME_PREMATURE_EXIT, RUNTIME_ERROR_EXIT, and RUNTIME_START_TIMEOUT (the
   launcher stopped a child that wrote no boot event in time; elapsed_ms is how
   long it waited). The raw boundary and the exit code go into the details,
   never the headline. */
void player_app_set_game_stop_error(PlayerApp *app, const char *code,
                                    const char *boundary, unsigned int issue,
                                    int exit_code, uint64_t elapsed_ms,
                                    const char *disc_id, const char *log_file_path);
void player_app_populate_sample_games(PlayerApp *app);
/* Reads the library into games[]. A game keeps last_startup_stop, which only games[]
   holds, as long as its image is the same. */
void player_app_sync_library(PlayerApp *app);
/* Settings > Problem report (#5913). One report runs at a time, and the caller runs it.
   Open shows the page for the selected game. It is true when that game's file list is to be
   started now; a job of the same game goes on, and one of another game makes this game next.
   Begin marks start's job as running. Finish takes a job's result and is true when the next
   game's list is to be started: a list gives way to it, while a written report stays on the
   page and the next game is offered (player_app_next_problem_report takes the offer). */
bool player_app_open_problem_report(PlayerApp *app, bool job_running, PlayerReportGame *start);
void player_app_begin_problem_report(PlayerApp *app, const PlayerReportGame *start, bool create);
bool player_app_finish_problem_report(PlayerApp *app, const PlayerReportState *result,
                                      bool created, PlayerReportGame *start);
bool player_app_next_problem_report(PlayerApp *app, PlayerReportGame *start);
bool player_app_discover_showcase(PlayerApp *app, const char *executable_directory);
bool player_app_open_showcase_image(PlayerApp *app, const GameRecord *game);

/* True when a disc directory entry name is safe to write under the private
 * per-title folder (the tooling's FILENAME_RE and WINDOWS_RESERVED rules). */
bool player_module_name_is_safe(const char *name);
/* The path-qualified host name of a disc module whose file name another file in
 * the module tree shares (see player_state.c). False when it does not fit. */
bool player_module_qualified_name(const char *rel_path, const char *disc_name,
                            char *out, size_t out_size);
bool player_game_is_showcase(const GameRecord *game);
void player_app_set_runtime_root(PlayerApp *app, const char *root);
/* Pass NULL to wait for hashes. Otherwise poll from the library and join on exit. */
bool player_check_runtime_manifest(const char *exe, PlayerRuntimeCheck **pending, char *error, size_t cap);
bool player_app_runtime_refused(PlayerApp *app, bool wait, char *error, size_t cap);
/* Records the folder the player's executable is in (install_root; NULL or "" when unknown).
 * The library is loaded, and each title's package files read, before that folder is known, and
 * the packages the source tree ships are found through it (player_app_shipped_enhancements_root).
 * So this reads every title's package files again and re-selects what each title launches. */
void player_app_set_install_root(PlayerApp *app, const char *root);
bool player_app_title_profile_refusal_for_disc(
    const PlayerApp *app,
    const char *disc_id,
    char *reason,
    size_t reason_size
);
NkLaunchDataRootStatus player_app_game_data_root_status(
    const PlayerApp *app,
    const GameRecord *game,
    char *resolved_path,
    size_t resolved_path_size,
    char *reason,
    size_t reason_size
);
NkRuntimePackageStatus player_app_validate_runtime_package(
    const PlayerApp *app,
    const GameRecord *game,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
);
bool player_app_game_has_runtime(const PlayerApp *app, const GameRecord *game);
/* The one rule for "this title's runtime is there", given its package's validation status
 * and the root it was validated under (player_app_package_root): a valid package, or a
 * developer layout under that root standing in for a missing authentic package. A
 * developer layout never stands in for an experimental title or an enhanced build. */
bool player_runtime_available(NkRuntimePackageStatus status, const GameRecord *game,
                              const char *package_root);
/* The root a title's package is looked up under: the showcase folder for a bundled
 * showcase demo, else the runtime root; NULL for the per-user data folder. */
const char *player_app_package_root(const PlayerApp *app, const GameRecord *game);
/* The root that owns build-side files (packages, caches, experimental profiles): the
 * runtime root when one is set, else the per-user data folder. False when neither can be
 * named. */
bool player_app_data_root(const PlayerApp *app, char *out, size_t out_size);
/* The cache entry holds the status of exactly this title's package: the same
 * disc, title, selected executable and package variant. */
bool player_runtime_package_cache_entry_is_for(
    const PlayerRuntimePackageCacheEntry *entry, const GameRecord *game);
/* Two records name the same package (root, disc, title, executable and variant). */
bool player_game_same_package(const GameRecord *a, const GameRecord *b);
NkRuntimePackageStatus player_app_cached_runtime_package_status(
    const PlayerApp *app, const GameRecord *game);
bool player_app_cached_game_has_runtime(const PlayerApp *app,
                                        const GameRecord *game);
bool player_app_runtime_package_check_pending(const PlayerApp *app,
                                               const GameRecord *game);
bool player_app_runtime_package_check_failed(const PlayerApp *app,
                                              const GameRecord *game);
bool player_app_runtime_package_worker_start_failed(const PlayerApp *app,
                                                     const GameRecord *game);
bool player_app_runtime_package_worker_start_failed_retry_due(
    const PlayerApp *app, const GameRecord *game, uint64_t now_ms);
void player_app_runtime_package_worker_start_failed_record(
    PlayerApp *app, const GameRecord *game, uint64_t now_ms);
void player_app_runtime_package_worker_start_failed_clear(
    PlayerApp *app, const GameRecord *game);
void player_app_runtime_package_cache_mark_explicit_retry(PlayerApp *app,
                                                          int game_index);
void player_app_runtime_package_cache_mark_failed(PlayerApp *app,
                                                  int game_index,
                                                  uint64_t now_ms);
void player_app_runtime_package_cache_invalidate(PlayerApp *app);
void player_app_runtime_package_cache_mark_pending(PlayerApp *app, int game_index);
void player_app_runtime_package_cache_store(
    PlayerApp *app, int game_index, const GameRecord *game,
    bool identity_valid, const char *package_identity,
    NkRuntimePackageStatus status, bool runtime_available,
    uint64_t checked_ms);
/* Records the validator's reason for the entry stored at game_index. An empty
 * reason leaves the stored one in place: a warm cache hit does not re-validate,
 * so it has no new reason to give. */
void player_app_runtime_package_cache_set_reason(PlayerApp *app, int game_index,
                                                 const char *reason);
/* The library's package status check: validates with an info struct, so the runtime
 * source commit is read back and a package whose paths the player cannot hold is
 * INCOMPATIBLE here, not first at launch. */
NkRuntimePackageStatus player_runtime_package_status_check(
    const char *user_data_root, const GameRecord *game,
    const NkLaunchEnhancementSources *sources, NkRuntimePackageInfo *info,
    char *reason, size_t reason_size);
/* Records the runtime source commit the validated package records (#2875) for the entry
 * stored at game_index: commit and origin as NkRuntimePackageInfo holds them. Called
 * only after a validation ran; an empty origin (a package from before the record)
 * clears the line. */
void player_app_package_build(PlayerApp *app, int index, const NkRuntimePackageInfo *info);
void player_app_runtime_package_cache_set_runtime_source(PlayerApp *app, int game_index,
                                                         const char *commit,
                                                         const char *origin,
                                                         const char *reason);
void player_previous_recover(const char *root, const GameRecord *game);
bool player_app_previous_action(PlayerApp *app, int index, bool back);
void player_previous_session(PlayerApp *app, bool started, bool failed);
const PlayerOnlinePackageFacts *player_app_package_facts(const PlayerApp *app, int index);
unsigned player_part_feature(int part);
void player_fit_runtime_settings(unsigned missing, PlayerPlayResolved *play, NkRuntimeConfig *config);
/* Reads *out for the package check that just ran: its result (selected_ok and info) for the
 * package PLAY starts, and, when that is an Ace package, the original game's package too.
 * `out` holds the facts of the last check, whose original_* stay while that package's files are
 * the same. info NULL keeps selected_ad_hoc, for a check that found nothing changed. */
void player_online_package_facts_read(const char *user_data_root, const GameRecord *game,
                                      bool selected_ok, const NkRuntimePackageInfo *info,
                                      PlayerOnlinePackageFacts *out);
void player_app_runtime_package_cache_set_online(PlayerApp *app, int game_index,
                                                 const PlayerOnlinePackageFacts *facts);
/* The validator's reason for the title's current package state, or NULL. */
const char *player_app_runtime_package_reason(const PlayerApp *app,
                                              const GameRecord *game);
/* Library card status line. The card shows what is true of the package right
 * now and, when the package cannot be used, the validator's first sentence as
 * the reason. Returns the text length. */
size_t player_library_status_text(bool has_runtime, bool checking, bool check_failed,
                                  bool assets_staged, uint32_t staged_asset_count,
                                  const char *reason, char *out, size_t out_size);
/* The one line an INCOMPATIBLE card gives for why its package no longer fits
 * this player: the validator's first sentence when it gave one, or a plain
 * fallback. Both title cards show it beside REBUILD PACKAGE. */
size_t player_incompatible_reason_line(const char *reason, char *out, size_t out_size);
#ifdef NK_PLAYER_UI_REGRESSION_TEST
uint64_t player_app_ui_test_validation_calls(void);
#endif

#define NK_PLAYER_SETTINGS_SCHEMA_VERSION 2

/* Settings mutations. All values are validated and clamped; invalid inputs
 * are ignored so a stray click or keypress can never corrupt launch config.
 * Settings are persisted to a versioned JSON file (settings.json) in the
 * per-user config directory and applied to the child runtime where supported
 * via nk_launch_prepare_session. */
void player_app_settings_init_default(PlayerSettings *settings);
NkResult player_app_load_settings(PlayerApp *app, const char *file_path);
NkResult player_app_save_settings(const PlayerApp *app, const char *file_path);
/* player_app_save_settings to the file in use, for a change the person made: a failure is
 * kept in settings_save_failed for the notices, and the next save that works clears it. A
 * file a newer player wrote since the start is noted as one found at start is. */
NkResult player_app_persist_settings(PlayerApp *app);

/* The file pickers (Add disc, PSP fonts) open in the folder the user last
 * picked from (settings.picker_folder). With none kept, or when it is gone,
 * they open at the user's Desktop, so a first run, or one after a Factory
 * reset, does not show the folder Windows last remembered for this program.
 * False when there is neither; the picker then opens where the system picks. */
bool player_app_picker_start_folder(const PlayerApp *app, char *out, size_t out_size);
/* Keeps the folder of a picked file (or a picked folder) for the next picker
 * and saves the settings. */
void player_app_remember_picker_folder(PlayerApp *app, const char *picked, bool is_folder);
/* The folder holding `path` (either separator), with a root kept whole:
 * "<drive>:\x.iso" gives "<drive>:\", "/x.iso" gives "/". False for a bare name. */
bool player_path_parent_folder(const char *path, char *out, size_t out_size);
/* An absolute POSIX path as a file:// URL for SDL_OpenURL: bytes other than
 * letters, digits and "/-_.~:" are percent-encoded. False for a path that does
 * not start with "/" or a URL that does not fit. Pure, so it is tested on every
 * host; only non-Windows hosts open folders this way (player_host.c). */
bool player_file_url(const char *path, char *out, size_t out_size);

void player_app_set_resolution_scale(PlayerApp *app, int scale);
void player_app_cycle_resolution_scale(PlayerApp *app, int direction);
void player_app_set_present_scaling(PlayerApp *app, int scaling);
void player_app_cycle_present_scaling(PlayerApp *app, int direction);
/* "Sharp", "Integer" or "Bilinear" for a NK_PRESENT_SCALING_* value. */
const char *player_present_scaling_label(int scaling);

/* Graphics presets (#2150): a named set of values for display settings that already
   exist, in one table (k_graphics_presets in player_state.c). A preset is an overlay, not
   a writer: choosing one sets only PlayerSettings.graphics_preset, and an Enhanced or Ace
   session takes the preset's values in place of the Resolution, Scaling, VSync and Game
   fullscreen rows (player_session_apply_graphics_preset). An Authentic session always
   uses the Scaling, VSync and Game fullscreen rows as the user set them, whatever the preset,
   and always draws at 1x, whatever the Resolution row says: a render scale above 1x is
   guest-visible (every present commits to VRAM, docs/ENHANCEMENT_CONTRACT.md 10.3).
   Editing one of the rows a preset sets makes it Custom, which means the rows apply
   everywhere. The play mode is not in the table.
   A row also sets some Enhanced parts (PlayerGraphicsPresetRow.part) in place of the
   library's values: player_play_resolve uses them, so the launch line, the upscaler and the
   Enhanced pages agree. A game's own value for a part still wins over the preset. Editing a
   part the preset sets, for the library, makes the preset Custom; editing it for one game
   does not. Going Custom by any edit copies the preset's parts into the library's, so Custom
   keeps what the pages showed. */
typedef enum {
    PLAYER_PRESET_CUSTOM = 0,
    PLAYER_PRESET_LOW,
    PLAYER_PRESET_MEDIUM,
    PLAYER_PRESET_HIGH,
    PLAYER_PRESET_ULTRA,
    PLAYER_PRESET_HANDHELD,
    PLAYER_PRESET_COUNT
} PlayerGraphicsPreset;

typedef struct {
    const char *word;     /* settings.json "graphics_preset" */
    const char *label;    /* the preset's name, as the Settings notice line says it */
    const char *value;    /* the Settings row's value: the name, and anything not set */
    int resolution_scale;
    int present_scaling;  /* NK_PRESENT_SCALING_* */
    bool vsync;
    int fullscreen;       /* 1 on, 0 off, -1 left as the user set it */
    /* Each Enhanced part's value under this preset, or -1 where the library's own value
       stays. Only presentation parts are set: Crisp system text, Sharper enlarging and (under
       Ultra) Full 32-bit colour. */
    int part[PLAYER_PART_COUNT];
} PlayerGraphicsPresetRow;

/* The preset's row; NULL for Custom or a value out of range. */
const PlayerGraphicsPresetRow *player_graphics_preset_row(int preset);
/* The chosen preset, or PLAYER_PRESET_CUSTOM (also for a value out of range). */
int player_app_graphics_preset(const PlayerApp *app);
/* The Settings row's value: "Low", ..., "Ultra", "Handheld", or "Custom". */
const char *player_app_graphics_preset_label(const PlayerApp *app);
/* The main Settings page's notice line while a preset is chosen: where it applies, and the
   Enhanced parts it turns on and off. Returns false, with out empty, for Custom.
   Derived from the choice, so it goes when the preset becomes Custom and comes back with a
   saved preset. */
bool player_app_graphics_preset_note(const PlayerApp *app, char *out, size_t cap);
/* Chooses the preset. The rows keep their values: only Enhanced and Ace sessions use the
   preset's. */
void player_app_apply_graphics_preset(PlayerApp *app, int preset);
/* The next (or, with a negative direction, previous) preset, Custom stepping to Low. */
void player_app_cycle_graphics_preset(PlayerApp *app, int direction);
/* The overlay: for an Enhanced or Ace session (`enhanced`, the SR_ACE line not "off"), the
   chosen preset's values replace the rows player_app_apply_settings_to_session copied. An
   Authentic session, or Custom, leaves `config` as it is. */
void player_session_apply_graphics_preset(const PlayerSettings *settings, bool enhanced,
                                          NkRuntimeConfig *config);
/* Performance mode (#5339): one switch for slower devices. While it is on every session,
   Authentic included, draws at 1x, the Enhanced parts player_performance_part_saving names are off
   for every game (a game's own choice and the preset's included), and the launcher holds its
   motion, background pictures, music and sounds and downloads no covers. It changes no other
   setting: what a session or the launcher uses is resolved from the choices and this switch, so
   turning it off brings back every choice, one made meanwhile included. It removes optional work
   only: the game's timing, frame pacing, VSync and window stay, and so do Ace's own parts and its
   60 FPS game logic. */
typedef enum {
    PLAYER_SPARES_NOTHING = 0,  /* Performance mode leaves the part as the player set it */
    PLAYER_SPARES_GPU,
    PLAYER_SPARES_GPU_MEMORY,
    PLAYER_SPARES_CPU,
    PLAYER_SPARES_COUNT
} PlayerPerformanceSaving;
/* What turning an Enhanced part off saves, as Settings > Performance mode lists it. A part this
   build adds is held off, as graphics work, until it is named here. */
PlayerPerformanceSaving player_performance_part_saving(int part);
/* The names of the parts that save `saving`, "A, B and C" in the parts' order. False, with out
   empty, when there is none or it does not fit. */
bool player_performance_part_names(PlayerPerformanceSaving saving, char *out, size_t cap);
/* Performance mode is on and holds this part off. */
bool player_settings_performance_holds_part(const PlayerSettings *settings, int part);
/* The Resolution row's scale as a session without a preset runs it. */
int player_settings_render_scale(const PlayerSettings *settings);
void player_app_toggle_performance_mode(PlayerApp *app);
/* Settings > Performance mode, a page of VIEW_SETTINGS; any change of view closes it. */
void player_app_open_performance_page(PlayerApp *app);
bool player_review_move(PlayerMovePage *page, PlayerMoveAction action);
/* The launcher's extras as they are in effect: the player's choice, off in Performance mode. */
bool player_app_ui_sounds_on(const PlayerApp *app);
bool player_app_launcher_music_on(const PlayerApp *app);
bool player_app_launcher_game_music_on(const PlayerApp *app);
/* Covers may be downloaded. Covers already on this device show whenever the setting is on. */
bool player_app_cover_downloads_on(const PlayerApp *app);
/* The library's value for an Enhanced part: the chosen preset's where it sets the part, else the
   library's own (settings->enhanced.part). A session also applies Performance mode
   (player_play_resolve); the pages show this value, the choice it holds. */
int player_settings_library_part(const PlayerSettings *settings, int part);
void player_app_set_fps_cap(PlayerApp *app, int cap);
void player_app_cycle_fps_cap(PlayerApp *app, int direction);
void player_app_toggle_fullscreen(PlayerApp *app);
void player_app_toggle_launcher_fullscreen(PlayerApp *app);
PlayerCloseDecision player_app_close_decision(const PlayerApp *app,
                                              bool user_confirmed);
/* SDL may report one host close action with more than one close event type.
 * Claim the first such event in a drained event batch only. */
bool player_app_close_request_batch_claim(bool *close_request_handled);
/* If the host confirmation dialog cannot be shown, keep the running game
 * alive and require a second explicit close request before forcing quit. */
void player_app_note_close_confirmation_failure(PlayerApp *app);
bool player_app_take_close_confirmation_fallback(PlayerApp *app);
/* The quit confirmation is the host's native message box. SDL3's Windows box
 * does not widen a button for a long label: "Close game and quit" showed as
 * "ose game and qu". Every button label stays within
 * PLAYER_DIALOG_BUTTON_LABEL_MAX characters. Cancel is the Return and Escape
 * default, so a stray Enter never ends the game. */
#define PLAYER_DIALOG_BUTTON_LABEL_MAX 12
#define PLAYER_QUIT_DIALOG_TITLE "Quit Nakagawa?"
#define PLAYER_QUIT_DIALOG_CANCEL_LABEL "Cancel"
#define PLAYER_QUIT_DIALOG_QUIT_LABEL "Quit"
/* The quit confirmation's message. It names the running game by the title its
 * launch carries (the disc title the library card shows), with its line breaks
 * folded to spaces, or says "A game" when the launch has none. Two lines: the
 * first says the game is running, the second what quitting does. False only
 * for a missing or empty buffer. */
bool player_app_quit_confirmation_message(const PlayerApp *app, char *out,
                                          size_t out_size);
bool player_app_boot_event_is_window_ready(const char *line);
/* True while the running game hosts an open Local play room: its launch asked to host and the
   runtime has reported the room open and not closed (#4747). */
bool player_app_local_play_hosting(const PlayerApp *app);
bool player_app_can_show_room(const PlayerApp *app);
void player_app_discovery_request(PlayerApp *app);
void player_app_discovery_tick(PlayerApp *app, uint64_t now, bool allowed);
void player_app_discovery_stop(PlayerApp *app);
bool player_app_child_window_ready(PlayerApp *app);
/* Fit a requested client rectangle into a display. `usable` is the display's
 * usable bounds and `frame` the window decoration, so the client area is
 * `usable` reduced by `frame`; `out` receives a CLIENT rectangle that fits
 * inside that area, ready for SDL_SetWindowSize/SDL_SetWindowPosition and for
 * the launcher's persisted launcher_window_* geometry. */
bool player_window_fit_to_display(PlayerWindowRect requested,
                                  PlayerWindowRect usable,
                                  PlayerWindowFrame frame,
                                  bool requested_position_valid,
                                  PlayerWindowRect *out);
void player_app_toggle_vsync(PlayerApp *app);
void player_app_toggle_gpu_kill_variants(PlayerApp *app);
void player_app_toggle_gpu_prewarm(PlayerApp *app);
void player_app_toggle_gpu_startup_check(PlayerApp *app);
void player_app_toggle_pause_in_background(PlayerApp *app);
/* Settings > Accessibility. Each choice cycles Automatic, On, Off; the interface
 * size cycles Automatic, 100, 125, 150 and 200%; the text size cycles Standard
 * (100%), Large (125%) and Larger (150%). Each change is saved. */
void player_app_cycle_reduce_motion(PlayerApp *app);
void player_app_cycle_high_contrast_focus(PlayerApp *app);
void player_app_toggle_confirm_button(PlayerApp *app);
void player_app_cycle_interface_size(PlayerApp *app);
void player_app_cycle_text_size(PlayerApp *app);
void player_app_cycle_language(PlayerApp *app);
int player_device_language(const char *language, const char *country);
const char *player_language_label(int choice);
/* "Standard", "Large" or "Larger" for a text size; "Standard" for anything else. */
const char *player_text_size_label(int text_size_pct);
/* "Automatic", "On" or "Off". */
const char *player_system_choice_label(PlayerSystemChoice choice);
/* Reads the operating system's display preferences into the app (nk_platform); the
 * launcher calls it every frame, so a change in Windows applies at once. */
void player_app_read_system_preferences(PlayerApp *app);
/* The same for a named host (nk_platform_host_kind): it decides whether a game is told the
 * launcher's reduced motion, so every host's answer is tested on every host. */
void player_app_read_system_preferences_for_host(PlayerApp *app, NkHostKind host);
/* The effective settings: the user's On or Off, or for Automatic the operating
 * system's preference as last read. */
bool player_app_reduce_motion(const PlayerApp *app);
bool player_app_high_contrast_focus(const PlayerApp *app);
bool player_app_moving_icon(const PlayerApp *app, bool library);
void player_app_toggle_moving_icons(PlayerApp *app);
void player_app_toggle_ui_sounds(PlayerApp *app);
void player_app_toggle_launcher_music(PlayerApp *app);
void player_app_skip_android_build_note(PlayerApp *app, bool skip);
void player_app_toggle_launcher_game_music(PlayerApp *app);
/* The launcher theme's settings (PlayerSettings.launcher_theme, theme_unlocks). An id is
 * 1-23 lower-case letters, digits or '-'; anything else is refused. Recording an unlock
 * already kept, or past PLAYER_THEME_UNLOCK_MAX, changes nothing. Each change is saved. */
bool player_theme_id_valid(const char *id);
bool player_app_has_theme_unlock(const PlayerApp *app, const char *unlock);
bool player_app_record_theme_unlock(PlayerApp *app, const char *unlock);
bool player_app_set_launcher_theme(PlayerApp *app, const char *id);
/* The library's sort: Recently played, Name A to Z, Recently added, and round
 * again. The change is saved. */
void player_app_cycle_library_sort(PlayerApp *app);
/* "Recently played", "Name A to Z" or "Recently added". */
const char *player_library_sort_label(PlayerLibrarySort sort);
/* Either package offers Ace. Only the timing package offers 60 FPS game logic. */
bool player_app_title_has_ace(const PlayerApp *app, int game_index);

/* Reads <user_root>/enhancements/<disc ID, lowercase>-60hz.json for `game` with
 * nk_json; when that file does not exist, the same name in `shipped_root` (the
 * source tree's assets/enhancements folder, NULL for none), as tools/nk_cli.py
 * build-package --experimental-60hz does. A file in the user's data folder comes
 * first, even when it cannot be used. Returns out->available. A showcase demo, a
 * test program or a disc ID that is not a PSP disc ID has none. The folder itself is not
 * listed: unread_count is set by player_app_refresh_title_enhancements. */
bool player_read_title_enhancement(const char *user_root, const char *shipped_root,
                                   const GameRecord *game, PlayerTitleEnhancement *out);
/* The folder of published packages the source tree beside this player ships
 * (<source>/assets/enhancements, the tree package_builder_find_cli finds
 * tools/nk_cli.py in). False when there is no source tree. */
bool player_app_shipped_enhancements_root(const PlayerApp *app, char *out, size_t out_size);
void player_app_enhancement_sources(const PlayerApp *app, NkLaunchEnhancementSources *out);
/* Re-reads every title's enhancement package and sets each GameRecord's
 * enhancement_package_id. player_app_sync_library calls it. */
void player_app_refresh_title_enhancements(PlayerApp *app);
/* The disc's saved choice asks for its 60 FPS game logic: Ace, with that part on. */
bool player_app_title_60hz_saved(const PlayerApp *app, const char *disc_id);
/* The title's 60 FPS game logic is on: saved, or the session flag for a title with a usable
 * package. Never while the title resolves to Authentic, by its own choice or the library's. */
bool player_app_title_60hz_on(const PlayerApp *app, int game_index);
/* Saved on, but the title has no usable enhancement package: nothing launches
 * or builds until the package is back, or Ace or its 60 FPS game logic is turned off. */
bool player_app_title_60hz_blocked(const PlayerApp *app, int game_index);
/* The title's usable package is the shipped one and the maintainer released it
 * ("experimental": false, docs/ENHANCEMENT_CONTRACT.md section 9.10): the title page tags
 * the 60 FPS switch OPTIONAL, else EXPERIMENTAL. */
bool player_app_title_60hz_released(const PlayerApp *app, int game_index);
/* The title page's 60 FPS switch, Ace's own part: on chooses Ace for the title with its 60 FPS
 * game logic, off keeps Ace and turns that part off. Re-selects the title's package variant
 * and asks for its package to be checked. */
void player_app_set_title_60hz(PlayerApp *app, int game_index, bool on);
/* The --experimental-60hz flag: on for this session only, never saved. */
void player_app_set_experimental_60hz_session(PlayerApp *app, bool on);
/* The --cheats and --cheats-file flags (#2639): cheats on for this session only, never saved.
 * `file` is the cheat file to read, which must exist and is made absolute here, or NULL or ""
 * for each title's own (cheats/<DISC-ID>.ini in the user data folder). False, with nothing
 * changed, when `file` is not a file or cannot be made an absolute path that fits. */
bool player_app_set_cheats_session(PlayerApp *app, const char *file);
/* An Ace launch of the title with its Wider culling part on (section 11.3.6): the launch line
   carries cull=on, and the title builds and launches with its culling package when it has a
   usable one (PlayerTitleEnhancement.cull_available). Authentic and Enhanced never. */
bool player_app_title_cull_on(const PlayerApp *app, int game_index);
/* Why the title's culling package cannot be used while player_app_title_cull_on asks for it
   (PlayerTitleEnhancement.cull_problem, or cull_conflict while the 60 FPS game logic is on
   too), so the title page names it; "" when the part is off, the package is usable, or the
   title has no culling package file. */
const char *player_app_title_cull_problem(const PlayerApp *app, int game_index);
/* What the title page says about package files for this game that are not used and that no
   other line there names: a package that cannot be used, or a file Nakagawa does not read.
   Empty when there is nothing to say. PLAYER_PACKAGE_NOTICE_CAP holds the longest. */
#define PLAYER_PACKAGE_NOTICE_CAP 900
void player_app_title_package_notice(const PlayerApp *app, int game_index, char *out, size_t cap);
/* Why an Ace-only switch does nothing in this game although it is in Ace with a usable
   package: the game's own package does not declare it. "" when the switch works, is not a
   package's, or the game is not in Ace. */
const char *player_app_title_part_missing(const PlayerApp *app, int game_index, int part);
/* The title's selected build carries its timing package, so its launch runs with the 60 FPS
   game logic (player_play_config_session's logic_60_package): an enhanced build that is not
   the culling package alone (GameRecord.enhancement_hook_only). */
bool player_game_has_timing_package(const GameRecord *game);

/* ---- The play modes (#2055; src/rt/ace.h) ---- */

/* Enhanced's part `part` (PLAYER_PART_*), or NULL past the last. */
const PlayerEnhancedPartInfo *player_enhanced_part(int part);
/* Whether part `part` is Experimental: its row carries the "Experimental" tag beside its name,
   as an Ace-only part's carries "Ace only" (#5067). */
bool player_enhanced_part_experimental(int part);
/* The row's word for a part's value ("16x", "On", "Off"); "Off" for a value the part does not
 * have. */
const char *player_enhanced_part_label(int part, int value);
/* If a selected part will be dropped for the resolved Smooth value, its effective row label;
 * NULL when the selected value is available. Uses the runtime's shared compatibility rule. */
const char *player_enhanced_part_unavailable_label(int part, int value, int smooth);
/* "Authentic", "Enhanced", "Ace" or "Library default". */
const char *player_play_mode_name(PlayerPlayMode mode);
/* What changes the game itself in a run, beside its play mode (#6091). In Authentic such a run
 * still starts, but nothing calls it Authentic: not the game's page, not Discord, not the log. */
enum {
    PLAYER_RUN_CHEATS = 1u << 0,   /* the Cheats switch, or this session's --cheats */
    PLAYER_RUN_MODS = 1u << 1      /* SR_MODS names the game's mods (#6047, src/rt/iso_mods.c) */
};
unsigned player_run_changes(const NkRuntimeConfig *config);       /* of a session as it starts */
unsigned player_app_run_changes(const PlayerApp *app);            /* of a launch made now */
/* True when a run in `mode` with those changes may be called Authentic. */
bool player_run_is_authentic(PlayerPlayMode mode, unsigned changes);
/* The run's name in the log: player_play_mode_name, or "with cheats, so not Authentic", or the
 * same with mods. */
const char *player_run_log_name(PlayerPlayMode mode, unsigned changes);
bool player_app_has_game_settings(const PlayerApp *app, const char *disc_id);
/* The title's saved choice for a disc, or NULL when it follows the library everywhere. */
const PlayerTitlePlay *player_settings_title_play(const PlayerSettings *settings,
                                                 const char *disc_id);
/* What a disc launches with. The title's mode, else the library's default, decides the mode;
 * Authentic turns everything off. Enhanced and Ace take each part from the title where it has
 * a value, else from the library; Ace adds the title's 60 FPS game logic unless that part is
 * off for it. A part value the build does not know reads as off. Supersampling resolves to the
 * factor the launch uses (player_ssaa_factor at the session's render scale), so the launch line,
 * the pages and the log agree. */
void player_play_resolve(const PlayerSettings *settings, const char *disc_id,
                         PlayerPlayResolved *out);
/* The render scale an Enhanced or Ace session runs at: 1x in Performance mode, else the graphics
 * preset's where one is chosen, else the Resolution row's (player_session_apply_graphics_preset). */
int player_settings_enhanced_render_scale(const PlayerSettings *settings);
/* The render scale chosen for a title's Enhanced and Ace sessions: its own (PlayerTitlePlay), else the
 * library's, and the library's for a NULL `disc_id`. They draw at it unless Performance mode holds them at
 * 1x (player_play_resolve). `own`, when not NULL, is whether it has one. */
int player_settings_title_render_scale(const PlayerSettings *settings, const char *disc_id, bool *own);
/* The Render scale row of a title's Enhanced page: `step` above 0 goes on from Library through 1x to
 * 4x and round, below 0 the other way. Does nothing on the library's page. */
void player_app_enhanced_page_step_render_scale(PlayerApp *app, int step);
/* The supersampling factor a launch uses for the part's value `value` at `render_scale`: 0, 2 or
 * 4. Plain 4x at a render scale of PLAYER_SSAA_GUARD_SCALE or more is 2 (about 16 times the
 * graphics work of the render scale alone; on an RTX 3080 at 4x it stuttered); PLAYER_SSAA_4_ANYWAY
 * is 4 at any scale. Applied once, in player_play_resolve; the runtime is unchanged. */
int player_ssaa_factor(int value, int render_scale);
/* The Supersampling row's sentence for the value a page shows and the session's render scale: the
 * part's own sentence, or at PLAYER_SSAA_GUARD_SCALE and above the warning for 4x
 * (PLAYER_SSAA_WARNING) or the cost line for 4x anyway (PLAYER_SSAA_ANYWAY_SENTENCE). */
const char *player_ssaa_sentence(int value, int render_scale);
/* An optional display part's sentence: the part's own, or, once a session found that this display
 * or graphics driver cannot do it, one that says so. NULL for any other part. */
const char *player_display_part_sentence(const PlayerApp *app, int part);
#define PLAYER_SSAA_WARNING \
    "About 16 times the graphics work at this resolution; may stutter. Runs at 2x; pick 4x anyway."
#define PLAYER_SSAA_ANYWAY_SENTENCE \
    "About 16 times the graphics work at this resolution; may stutter. You chose 4x anyway."
/* A title that launches its enhanced 60 FPS build (GameRecord.enhancement_package_id set) calls
 * this with logic_60 true. An Enhanced or Ace launch then runs as Ace with its 60 FPS game logic
 * (the session flag on a title on Enhanced included), and smooth motion is off for it whatever
 * the settings say (docs/ENHANCEMENT_CONTRACT.md section 10.5).
 * The other parts are untouched, and an Authentic resolution stays off. */
void player_play_apply_logic_60(PlayerPlayResolved *play, bool logic_60);
/* The resolved Ace line for a session: "off", or "v1;tier=enhanced;af=16;text=on;readout=off;
 * notice=on;wide=off;smooth=off;sas=off;tess=off;twin=off" (tier=ace for Ace).
 * ";mips=on" follows twin only with the Smooth far textures part on; a missing mips is off.
 * ";stick=<counts>" follows only for Ace with the Stick dead zone part on and a title whose
 * catalog entry declares a dead zone (stick_counts > 0); a missing stick is off.
 * ";load=fast" follows only for Ace and ";load=auto" for Enhanced or Ace. A missing load is off.
 * nk_launch exports Automatic separately as SR_ACE_LOAD_AUTO and the rest of the line as SR_ACE.
 * ";depth=32" follows load, before ssaa, with the 32-bit depth part on, in either tier; a missing
 * depth is the PSP's 16 bits.
 * ";ssaa=2" or ";ssaa=4" follows with the Supersampling part on, in either tier: the resolved
 * factor, so plain 4x at a render scale of 3x and above writes ";ssaa=2" (player_ssaa_factor).
 * ";peak=limit" follows ssaa, before texpack, with the Unclipped sound part on, in either tier;
 * a missing peak is off.
 * ";glyphs=on" follows peak, before texpack, with the Sharp game text part on, in either tier; a
 * missing glyphs is off.
 * ";texpack=on" follows only with the Texture pack part on for a title that has a pack, in
 * either tier; a missing texpack is off.
 * ";pad=late" follows texpack, before cull, only for Ace with the Late pad sampling part on; a
 * missing pad is off.
 * ";shadow=soft" follows pad, before cull, only for Ace with the Soft shadows part on; a
 * missing shadow is off.
 * ";texscale=<factor>" (2 to 6) and ";smart2d=on" follow shadow, before cull, with the Texture
 * scaling or the Smart 2D filter part on, in either tier; a missing one is off.
 * ";lines=smooth" follows them, before cull, only for Ace with the Smooth lines part on; a missing
 * lines is off.
 * ";cull=on" follows, last, only for Ace with the Wider culling part on; a missing cull is off.
 * Returns false when it does not fit. */
bool player_play_launch_line(const PlayerPlayResolved *play, char *out, size_t cap);
/* The presentation upscaler a resolution asks for (NkRuntimeConfig.present_upscale, exported as
 * SR_PRESENT_UPSCALE): NK_PRESENT_UPSCALE_FSR1 for Enhanced or Ace with the part on, else
 * NK_PRESENT_UPSCALE_OFF. The launcher still exports off for an authentic session (#2122). */
int player_play_present_upscale(const PlayerPlayResolved *play);
/* The movie upscaler a resolution asks for (NkRuntimeConfig.movie_upscale, exported as
 * SR_MOVIE_UPSCALE): the Sharper movies part's NK_MOVIE_UPSCALE_* for Enhanced or Ace, else
 * NK_MOVIE_UPSCALE_OFF. The launcher still exports off for an authentic session (#2111). */
int player_play_movie_upscale(const PlayerPlayResolved *play);
/* The fast-forward speed a resolution asks for (NkRuntimeConfig.fast_forward_speed): 2 to 8. */
int player_play_fast_forward_speed(const PlayerPlayResolved *play);
/* A launch's play mode into its runtime configuration: the title's resolution (with Ace's 60 FPS
 * logic when its package is the build, and off for the acceptance checkpoint), its SR_ACE line in
 * ace_spec ("off" when it does not fit), its present_upscale and its movie_upscale. *out, when not NULL, receives
 * the resolution the launch runs with. */
void player_play_config_session(const PlayerSettings *settings, const char *disc_id,
                                bool logic_60_package, bool acceptance, NkRuntimeConfig *config,
                                PlayerPlayResolved *out);
/* The folder chosen as a disc's texture pack, or NULL when it has none. */
const char *player_settings_title_pack(const PlayerSettings *settings, const char *disc_id);
/* Reads the pack at `path` as the runtime will (src/rt/texrepl.h) and fills *out. Returns out->ok:
 * false, with out->error saying why, for a path that is not a full UTF-8 path under 512 bytes, a
 * folder that cannot be read, a malformed textures.ini, or, with disc_id given, a pack whose
 * [games] section names other games only (out->other_game names the first). It decodes no
 * image: an image that is missing or does not decode is skipped when the game draws it. */
bool player_texture_pack_inspect(const char *path, const char *disc_id,
                                 PlayerTexturePackInfo *out);
/* A title's texture pack (its Enhanced page). Choosing takes the pack in `path`, or the one in the
 * places nk_texrepl_find_pack looks below it (a memory stick's PSP/TEXTURES/<disc ID>, a folder it was
 * unpacked in), kept where it is, and reads it first: one that fails is refused with a
 * TEXTURE_PACK_REFUSED message and nothing changes; one that reads is stored and
 * the title's Texture pack part is set On. Returns whether it was stored. Removing forgets the
 * folder (the folder itself is untouched) and returns the part to the library's. A pack added from a
 * .zip (below) is Nakagawa's own copy: Remove deletes it, and so does choosing another pack, once
 * that one is stored. Choosing the copy's own folder changes nothing: it is the same pack. While a game runs, which may be reading it, both are refused with a card. */
bool player_app_set_title_pack(PlayerApp *app, int game_index, const char *path);
void player_app_clear_title_pack(PlayerApp *app, int game_index);
/* The same for the title whose Enhanced page is open; nothing for the library's page. */
bool player_app_set_enhanced_page_pack(PlayerApp *app, const char *path);
/* The folder dialog for the open title page's pack: asks main.c to open it and remembers the
 * game. Nothing on the library's page. */
void player_app_begin_texpack_pick(PlayerApp *app);
/* The dialog closed without a folder (cancelled, or it could not open): the next CHOOSE may open
   one again. */
void player_app_cancel_texpack_pick(PlayerApp *app);
/* The dialog's folder, for the game it was opened for, wherever the player is now; a game gone
 * from the library meanwhile takes nothing (and the developer log says so). */
bool player_app_take_texpack_pick(PlayerApp *app, const char *path);
void player_app_clear_enhanced_page_pack(PlayerApp *app);

/* A texture pack's .zip, added inside the player (#4081). The archive is copied whole to
 * <data>/texture-packs/<disc ID>/textures.zip and read there in place, never unpacked: one file to
 * replace, count and delete. The copy is made and checked under <data>/imports/texture-pack and
 * renamed over the old pack only when it is good. */
/* Whether the title's pack is that copy. */
bool player_app_title_pack_from_zip(const PlayerApp *app, const char *disc_id);
/* The open title page asks for a .zip: main.c opens the file picker. False while one is added. */
bool player_app_texpack_zip_ask(PlayerApp *app);
/* The folder the copy is made and checked in. */
bool player_texpack_zip_inbox(char *out, size_t cap);
/* What a refusal says: a sentence for the player, and the reader's own code and words. */
typedef struct {
    char message[384];
    char details[384];
} PlayerTexpackZipError;
/* Reads the archive at `path` as the runtime will, for the title `disc_id`, then every file's
 * CRC-32. False with *error filled, or untouched when it was cancelled. */
bool player_texpack_zip_check(const char *path, const char *disc_id, bool (*cancelled)(void *ctx),
                              void *ctx, PlayerTexpackZipError *error);
/* What the worker runs once a .zip was picked. `copy` reads `source` (a content:// URI, or a file
 * path on a host that has none) into a checked private file in dest_dir and names it in out_path. */
typedef bool (*PlayerTexpackZipCopyFn)(const char *source, const char *dest_dir,
                                       const PlayerStageImportOptions *options, char *out_path,
                                       size_t out_path_size, char *error, size_t error_size);
typedef struct {
    const char *source;
    const char *disc_id;
    const char *dest_dir;              /* player_texpack_zip_inbox */
    PlayerTexpackZipCopyFn copy;
    bool (*free_bytes)(const char *path, uint64_t *available); /* NULL: the volume's own */
    bool (*cancelled)(void *ctx);      /* optional */
    void (*progress)(void *ctx, uint64_t copied, int64_t expected); /* optional */
    void *ctx;
} PlayerTexpackZipJob;
/* True: the checked copy is at copy_path, for player_app_texpack_zip_end, and *inbox keeps its folder
 * for this window: release it (player_stage_release_inbox) once the copy was moved or deleted, not
 * before, or another window that starts deletes it. False: nothing is left or kept, and *error says
 * why unless the job was cancelled. */
bool player_texpack_zip_run(const PlayerTexpackZipJob *job, char copy_path[NK_MAX_PATH],
                            PlayerStageInbox **inbox, PlayerTexpackZipError *error);
/* The library index of the game the running copy is for, or -1 when it has left the library. */
int player_app_texpack_zip_title(const PlayerApp *app);
void player_app_texpack_zip_begin(PlayerApp *app);
void player_app_texpack_zip_progress(PlayerApp *app, int percent);
/* Whether a finished job can end now. No game may run: it could be reading the old pack, and Windows
 * replaces no open file; and none may be removed, or its pack would go in where the files are being
 * deleted. A refusal (`refused`) also waits for the page or the library, so that its
 * card interrupts nothing else. */
bool player_app_texpack_zip_can_end(const PlayerApp *app, bool refused);
/* The job ended. With copy_path, the checked copy becomes the pack of the game it was picked for
 * (deleted when that game has left the library) and true is returned; with an error, a card shows it. */
bool player_app_texpack_zip_end(PlayerApp *app, const char *copy_path,
                                const PlayerTexpackZipError *error);
/* The pack of the title whose page is open, as last read, or NULL when it has none. */
const PlayerTexturePackInfo *player_app_title_pack_info(const PlayerApp *app, int game_index);
/* <user_root>/ace/<disc ID>.json: the runtime's per-run report for that disc. */
bool player_ace_report_path(const char *user_root, const char *disc_id, char *out, size_t cap);
/* The title page's "Last session" line from that report ("Last session: 16x filtering,
 * game at 30 Hz."). Returns false, with out empty, when there is no readable report. */
bool player_ace_last_session_line(const char *user_root, const char *disc_id, char *out,
                                  size_t cap);
/* The library's settings (Settings > Enhanced). Each change is saved. */
void player_app_toggle_library_play_mode(PlayerApp *app);      /* Authentic, Enhanced */
/* Steps the library's part to its next value (texture filtering: 16x, 8x, 4x, 2x, Off). */
void player_app_cycle_enhanced_part(PlayerApp *app, int part);
/* The title page: Library default, Authentic, Enhanced, Ace (only while the title has a usable
 * package), then Library default again. Authentic also takes the title's 60 FPS game logic
 * off for as long as it is chosen. */
void player_app_cycle_title_play_mode(PlayerApp *app, int game_index);
void player_app_set_title_play_mode(PlayerApp *app, int game_index, PlayerPlayMode mode);
PlayerPlayMode player_app_title_play_mode(const PlayerApp *app, int game_index);
/* Whether the title's Ace offer waits to be seen (a clean play recorded it, #4263). */
bool player_app_ace_offer_pending(const PlayerApp *app, int game_index);
/* Records the pending offer as shown, once the player has seen it
   (player_ui_title_offer_seen); true when it was pending and the title is not in Ace. */
bool player_app_take_ace_offer(PlayerApp *app, int game_index);
/* A title's part: Library default, then each of the part's values, then Library default. */
void player_app_cycle_title_part(PlayerApp *app, int game_index, int part);
/* Sets the library part to `value_index`, or a title part to its index; -1 clears a title's
 * override and follows the library. Values use player_enhanced_part(part)->values. */
void player_app_enhanced_page_set_part(PlayerApp *app, int part, int value_index);
/* The title's own value for a part: -1 follows the library. */
int player_app_title_part(const PlayerApp *app, int game_index, int part);
/* The package-wait choice is offered when this title is in Ace with a usable package that
   declares loading waits: only those can be shortened. */
bool player_app_title_can_choose_short_waits(const PlayerApp *app, int game_index);
/* The title's "Last session" line from the report under the user data folder; false, with
 * out empty, when there is none. */
bool player_app_ace_last_session(const PlayerApp *app, int game_index, char *out, size_t cap);
/* Settings > Enhanced for one title (its page's Enhanced options): the same page, with the
 * title's play mode and its own value for each part. The page holds the game by its disc. */
void player_app_open_title_enhanced(PlayerApp *app, int game_index);
/* The index of the game whose Settings > Enhanced is shown, found again by its disc; -1 for the
 * library's page, another view, or a title's page whose game is no longer listed. */
int player_app_enhanced_page_title(const PlayerApp *app);
/* Leaves Settings > Enhanced: back to the library's title page when it is a title's page,
 * else to Settings. */
void player_app_close_enhanced_page(PlayerApp *app);
/* After the library is read again: a title's page whose game is no longer listed closes. */
void player_app_close_enhanced_page_if_title_gone(PlayerApp *app);
/* Settings > Enhanced's play mode row: the title's choice on a title's page, else the
 * library's default. On a title's page whose game is gone, it closes the page instead. */
void player_app_enhanced_page_cycle_mode(PlayerApp *app);
/* Selects Library, Authentic, Enhanced or Ace by its visible row index; the library has only
 * Authentic and Enhanced. */
void player_app_enhanced_page_set_mode(PlayerApp *app, int choice_index);
/* Settings > Enhanced's row for `part`: the title's value on a title's page, else the
 * library's. On a title's page whose game is gone, it closes the page instead. */
void player_app_enhanced_page_cycle_part(PlayerApp *app, int part);
void player_app_toggle_share_system_libraries(PlayerApp *app);
/* Settings > Build games when added; saved at once. Off, a game waits for BUILD GAME or Add to
   queue. A game already in the queue stays there. */
void player_app_toggle_build_when_added(PlayerApp *app);
/* Settings > Build speed: Background, Balanced, Fastest, then round; saved at once. The
   next build uses it; a running one keeps the speed it started with. */
void player_app_cycle_build_speed(PlayerApp *app);
void player_app_adjust_volume(PlayerApp *app, int delta);
/* Steps the launcher music's level, kept within 0 to 100, and saves it. */
void player_app_adjust_launcher_music_volume(PlayerApp *app, int delta);
void player_app_adjust_save_backup_keep(PlayerApp *app, int delta);

/* Index of the library entry carrying this disc ID, or -1 if there is none.
   nk_library_add_or_update updates an existing record IN PLACE, so the entry
   just written is not necessarily the last one; callers that need the record
   they have just added must look it up rather than assume it was appended. */
int player_app_find_game_by_disc_id(const PlayerApp *app, const char *disc_id);
/* The card of the image just added, by its disc ID and file, or -1 when the add
   failed. Two images can share a disc ID (a retail disc and a fan translation
   of it), so the disc ID alone could pick the other card. */
int player_app_find_added_game(const PlayerApp *app, const GameRecord *game);
/* The card of the image a build made: by its file, or by its disc ID when one
   card alone has it (a card added again from another folder meanwhile); -1
   when two images share the disc ID and neither names the file. */
int player_app_find_built_game(const PlayerApp *app, const char *disc_id,
                               const char *iso_path);
/* This card is the game being started, or the one that runs with its window up. It is its own
   image that counts: another card can share the disc ID (#5911). */
bool player_app_game_is_starting(const PlayerApp *app, int index);
bool player_app_game_is_running(const PlayerApp *app, int index);
/* Another card with this one's disc ID starts or runs. The two share the package and the saves,
   so this card's are in use too. */
bool player_app_other_image_is_live(const PlayerApp *app, int index);
/* The card an error card is about (subject_disc_id, and subject_iso_path when
   the card set it): the card with that file, and no other card with the disc ID,
   so Restart game, Play anyway and Try again never reach another image. A file
   that moved is the card's again once the library has taken the new file for
   the same image. -1 for none, when the named image left the library, or when
   two images share the disc ID and the card does not name its image. */
int player_app_error_subject_index(const PlayerApp *app, const ErrorState *error);
/* The card a package check of game is for: the same package and image, or else
   the first card of that package. Two images of a disc ID share its package
   folder, and each card's check lands on its own card. */
int player_app_find_package_card(const PlayerApp *app, const GameRecord *game);
/* How many cards carry disc_id (two images can share one). */
int player_app_count_games_with_disc_id(const PlayerApp *app, const char *disc_id);
/* Display only. Keep using the path for file access. */
const char *player_game_added_image(const GameRecord *game);
/* What tells a card's image apart when another card has its disc ID (#4415): the shortest
   end of the file's path, in whole names, that no other image of that disc ID ends with,
   such as "retail/Game.iso" beside "fan/Game.iso", or "Game (fan).iso" beside
   "Game.iso". It points into the card's own path (the compressed file the person added,
   else the ISO) or into the name of a file picked on Android. NULL for an image with a
   unique disc ID: its card shows that ID. */
const char *player_app_image_label(const PlayerApp *app, int index);
/* player_app_image_label for each of the first count cards, among those cards, into
   labels[0..count), with one sort instead of a scan of the library per card. */
void player_app_image_labels(const PlayerApp *app, const char **labels, int count);
/* The card of one image, by its disc ID and file, or -1. */
int player_app_find_game_by_image(const PlayerApp *app, const char *disc_id,
                                  const char *iso_path);
PlayerGameIdentity player_game_identity(const GameRecord *game);
int player_app_resolve_game(const PlayerApp *app, const PlayerGameIdentity *identity);

/* Disc ID of the selected library card, or NULL when no card is selected. The
   per-title controller mapping choice (#520) needs one to name. */
const char *player_app_selected_disc_id(const PlayerApp *app);

/* The Controls page's mapping button: the selected game's own mapping, or back to the global
   one (input_settings_toggle_scope). A removed game's mapping is kept for when the game is
   added again, but gives way when a game needs its place (#5589). */
void player_app_toggle_controls_scope(PlayerApp *app);

/* Whether the event loop should attempt the launcher-to-game focus handoff on
 * this frame. Pure state logic so the once-per-launch contract is tested
 * without SDL: the launcher stays open behind the game and hands it the
 * foreground once, after the game reports its window (#1298); retrying every
 * frame would take the foreground back from a user who moved away. */
bool player_app_should_attempt_window_handoff(bool interactive_window,
                                              bool game_running,
                                              bool handoff_attempted,
                                              bool child_window_ready);

typedef enum { PLAYER_FRAMES_OFF, PLAYER_FRAMES_LOG, PLAYER_FRAMES_NOASK } PlayerLauncherFrames;
PlayerLauncherFrames player_launcher_frames(const char *value);

typedef struct {
    uintptr_t window;  /* identity only */
    uint64_t active_until_ms;
    float asked;
} PlayerLauncherRate;

/* Negative means no call. Zero releases the display rate after three quiet seconds. */
float player_launcher_rate(PlayerLauncherRate *rate, uint64_t now_ms, bool active,
                           uintptr_t window, float highest, bool can_ask);

/* How the launcher's loop runs one pass (#3740): whether it draws, and the longest it waits
 * for an event before the next pass. A launcher no one can see (minimised, hidden or covered)
 * draws nothing. One that is seen but not focused while a game runs still draws, so a notice
 * about the game (a stall, its end) shows, but no more often than its wakes. Both wait at least
 * PLAYER_LAUNCHER_AWAY_WAIT_MS, so neither keeps a CPU core and the GPU busy at the UI's 30 to
 * 60 frames a second; input and worker events still wake the loop at once. A run with no
 * interactive window (a screenshot, a UI test) keeps its pace. ui_wait_ms is the wait the UI's
 * motion asks for. Pure, so the rule is tested without SDL. */
#define PLAYER_LAUNCHER_AWAY_WAIT_MS 250u
typedef struct {
    bool draw;
    uint32_t wait_ms;
} PlayerLauncherPace;
PlayerLauncherPace player_launcher_pace(bool interactive_window, bool window_seen,
                                        bool window_focused, bool game_running,
                                        uint32_t ui_wait_ms);

/* Whether the launcher presents the frame it has just laid out (#4027), the way the pause
 * menu draws only when something changed. `key` stands for everything the frame shows: its
 * draw list's digest (nk_ui_draw_list_digest), the window's size and the ground colour. A
 * frame is presented when nothing has been presented yet, when `requested` (an input,
 * window, device or worker event reached the loop this pass, or the last pass drew nothing),
 * when its key differs from the last frame presented, or when PLAYER_LAUNCHER_HEARTBEAT_MS
 * have passed since then, so a screen stays live even if its window lost what was shown.
 * Otherwise the window keeps the frame it already shows. A clock that went back counts as
 * due. Pure, so the rule is tested without SDL. */
#define PLAYER_LAUNCHER_HEARTBEAT_MS 1000u
typedef struct {
    bool presented;      /* a frame has been presented */
    uint64_t key;        /* the last presented frame's key */
    uint64_t at_ms;      /* when it was presented */
} PlayerLauncherShown;
bool player_launcher_present_due(const PlayerLauncherShown *shown, bool requested,
                                 uint64_t key, uint64_t now_ms);
/* Records a frame that was presented. */
void player_launcher_note_presented(PlayerLauncherShown *shown, uint64_t key, uint64_t now_ms);

/* The boot-event marker pathname the next interactive launch will use, without
 * consuming the sequence. Pure naming so tests can build a filesystem seam at
 * the exact path production will choose instead of assuming a sequence. */
void player_app_next_boot_event_path(char *out, size_t out_size);

/* Process launch integration */
/* Select the runtime for this launch without changing the library or its saved play mode. */
void player_app_select_launch_game(const PlayerApp *app, const GameRecord *game,
                                   GameRecord *launch_game);
bool player_app_launch_game(PlayerApp *app, int game_index);
/* Stops the running game. Its program normally ends within the bounded wait; when it has not,
 * the game still counts as running (is_game_running), player_app_game_stopping is true, and
 * player_app_monitor_game_session ends the session once the program is gone (#5952). It may
 * still write its save. When the end is still not seen PLAYER_GAME_STOP_OVERDUE_MS later, the
 * tick shows the GAME_STOP_FAILED card once; from then on player_app_game_stop_overdue is true
 * and the next stop asks the program to end again. */
void player_app_stop_game(PlayerApp *app);
/* Whether the running game was stopped and its program has not ended yet, before the card:
   there is nothing to press until it is gone or the card comes. */
bool player_app_game_stopping(const PlayerApp *app);
/* Whether that end is overdue and the GAME_STOP_FAILED card was shown: Stop tries again. */
bool player_app_game_stop_overdue(const PlayerApp *app);
/* Like Stop, returning the path actually kept for a command-line launch, or an empty string. */
void player_app_stop_game_with_log(PlayerApp *app, char *path, size_t size);
void player_app_stop_stalled_game(PlayerApp *app);
void player_app_keep_waiting_for_stalled_game(PlayerApp *app);

/* The render notice (#2151): a heading and a sentence that name the slower path a fallback
   takes, and what may fix it. False, with both NULL, for no fallback. */
bool player_render_notice_text(NkRenderFallback fallback, const char **heading,
                               const char **text);
/* The sentence naming what the GPU renderer hands to the software renderer: effects is one
   bit per NkRenderEffect. Writes "" and returns false for none or a sentence too long for out. */
bool player_render_effects_text(uint16_t effects, char *out, size_t out_capacity);
/* The notice for disc_id's page when the latest launch started this disc and its render_path
   event has been read: its start-up fallback, or else, while the GPU renderer draws, the
   effects it hands to the software renderer (render_fallback events), plus requested device
   features that are missing, unless hidden. A CPU fallback does not suppress the feature list. */
bool player_app_render_notice(const PlayerApp *app, const char *disc_id, const char **heading,
                              const char **text);
/* The same visible facts in short form for the library card; NULL unless this disc has a
   notice. Package status stays separate. */
const char *player_app_render_card_notice(const PlayerApp *app, const char *disc_id);
/* Hide: the notice shown stays hidden for the rest of this player session. */
void player_app_hide_render_notice(PlayerApp *app);

/* The game page's font note (owner request 2026-11-19). Authentic is the game as released, and
   text drawn in a stand-in or replacement font is not, so in Authentic the page says so in one
   line, with an action that gets the fonts from the user's PSP. NULL when the game does not
   start in Authentic, all 18 PSP fonts are the user's own (wizard.font_own_count), the font
   status has not been read (player_app_refresh_font_status), or the user hid the note for this
   game. It never blocks a start; Settings > PSP fonts always shows the full state. */
#define PLAYER_FONT_NOTE_TEXT \
    "Text uses stand-in fonts. For the original look, get the fonts from your PSP."
const char *player_app_font_note(const PlayerApp *app, int game_index);
/* Hide: the note stays hidden for that game, across sessions (settings.json "font_note_hidden"). */
void player_app_hide_font_note(PlayerApp *app, int game_index);
/* Get fonts from my PSP: opens Settings > PSP fonts with the font status read again, the same
   step as Settings, PSP fonts. The caller then looks for a PSP
   (player_app_fonts_import_from_psp), whose outcome that page shows. */
void player_app_font_note_open_fonts(PlayerApp *app);
/* Leaves Settings > PSP fonts: back to the game's page when the font note opened it, else to
   Settings. */
void player_app_close_fonts_page(PlayerApp *app);
/* Reads one line of the session's boot events for the render_path and render_fallback
   events. */
void player_app_consume_render_path_line(PlayerApp *app, const char *line);

/* One PLAY, split so its slow part can leave the UI thread (#1298). Checking a
 * package hashes every artifact it lists (hundreds of MB for a retail title),
 * and the launch checks it again while preparing and before spawning.
 *
 * player_app_launch_begin (UI thread) copies what the launch needs out of the
 * app; player_launch_work_run touches only the work and may run on any
 * thread; player_app_launch_finish (UI thread) adopts the started session or
 * shows the error card the old single call showed. player_app_launch_game is
 * all three in a row. */
typedef enum {
    PLAYER_LAUNCH_STEP_NONE = 0,
    PLAYER_LAUNCH_STEP_OLDER_SAVE, /* held for a save to bring in, or stopped while looking */
    PLAYER_LAUNCH_STEP_DISC,
    PLAYER_LAUNCH_STEP_PACKAGE,
    PLAYER_LAUNCH_STEP_DATA_ROOT,
    PLAYER_LAUNCH_STEP_PREPARE,
    PLAYER_LAUNCH_STEP_RECORDING,   /* the package cannot record a session (#4969) */
    PLAYER_LAUNCH_STEP_START
} PlayerLaunchStep;

typedef struct {
    int game_index;
    GameRecord game;
    char package_root[MAX_PATH_LEN];
    bool has_package_root;
    NkLaunchEnhancementSources enhancement_sources;
    PlayerSettings settings;
    bool launch_headless;
    uint32_t headless_accept_presented_frames;
    /* --cheats or --cheats-file for this session (#2639), and the file it named, if any. */
    bool cheats_session;
    char cheats_file[NK_MAX_PATH];
    char record_path[NK_MAX_PATH];   /* the file this session is recorded to, or "" (#4969) */
    char boot_event_file_path[MAX_PATH_LEN];
    char input_profile_path[NK_MAX_PATH];
    char guest_memory_channel[NK_GUEST_MEMORY_CHANNEL_NAME_MAX];
    char ui_root[MAX_PATH_LEN];
    int launcher_display_bounds[4];
    char save_backup_stamp[16];
    /* Every library game's disc ID, title ID and disc image, copied when the automatic save
       backup is on: on the shared Memory Stick the title's saves are the units its ownership
       reader gives it (#3951), and that reader weighs the whole library. Owned by the work;
       player_app_launch_finish or player_launch_work_release frees it. */
    struct PlayerStickLibraryGame *save_backup_library;
    size_t save_backup_library_count;
    /* Results, written by player_launch_work_run. */
    bool installed_android_package;
    /* The user answered Add: this launch may install the inbox's build. */
    bool add_android_package;
    /* This launch replaces the installed package with the inbox's first (#4498). */
    bool replace_android_package;
    bool without_pack; /* the user answered Play without the pack */
    bool replace_refused; /* that replace failed: package_error is its reason */
    PlayerLaunchStep failed_step;
    NkResult result;
    NkLaunchDataRootStatus data_root_status;
    char package_error[2048];
    char data_root_reason[1024];
    char save_backup_error[PLAYER_SAVE_BACKUP_ERROR_MAX];
    bool save_backup_redirected;
    size_t save_backup_unsure; /* saves on the shared stick that may be this game's, not backed up */
    /* The newest backup before play holds the saves as they are. False also when none was made. */
    bool save_backup_worked;
    char save_backup_originals[400]; /* unchanged files only the import holds */
    char save_backup_left_out[400]; /* installs too big for that backup, by name */
    /* The play mode the session runs in (Authentic, Enhanced or Ace). */
    bool timing_enabled;
    PlayerPlayMode play_mode;
    unsigned run_changes;      /* PLAYER_RUN_*: what else changes the game in it */
    /* The shared stick's first move (#2744): the player's version for the layout record, the
       folders "Start without these saves" leaves out, and the step the worker calls between
       groups (progress, and false to cancel). Copied into the session before it starts. */
    char stick_written_by[64];
    char stick_leave_out[NK_LAUNCH_STICK_FOLDERS_CAPACITY];
    bool stick_leave_out_unreadable;
    bool (*stick_move_step)(void *context, size_t groups_done, size_t groups_total);
    void *stick_move_context;
    /* PLAY came before the check for saves of an older Nakagawa had an answer for this game
       (#5919): the work looks in its old folder first. `hold` stops the start when it finds one,
       so the player reads of it as they would have on the library. A command-line start has
       nobody to ask and only says so in the output. */
    bool check_older_save;
    bool hold_for_older_save;
    PlayerOlderSavesCheck older_save;
    NkLaunchSession session;
} PlayerLaunchWork;

bool player_app_play_offer(PlayerApp *app, int index);
bool player_app_set_learning(PlayerApp *app, int index, bool on);
bool player_app_stop_review(PlayerApp *app);
/* Session recording (#4969): whether a start of games[index] is recorded, and turn that on or
 * off. Both are false or do nothing for a game with no disc ID, and the switch stays as it is
 * while a game starts or runs. */
bool player_app_record_next(const PlayerApp *app, int index);
void player_app_set_record_next(PlayerApp *app, int index, bool on);
/* The bytes free where recordings are saved. It creates no folder. */
bool player_app_recording_space(uint64_t *available);
/* What became of the last recorded session of games[index]: NONE when this launcher recorded
 * none. */
PlayerRecordingState player_app_recording_state(const PlayerApp *app, int index);

bool player_app_launch_begin(PlayerApp *app, int game_index, PlayerLaunchWork *work);
/* The card's sentence for a launch that stopped at its package. Only a launch the user answered Add
   for has a file to choose again, and only a full device is told to free up space (#4932). */
const char *player_package_not_ready_text(NkHostKind host, const PlayerLaunchWork *work);
bool player_app_android_package_available(const PlayerApp *app, const GameRecord *game);
/* Whether Replace and play can start for the game at `index` now: this host has an inbox, no
   game runs or is starting, and no build of this game runs. The page offers it only then. */
bool player_app_can_replace_and_play(const PlayerApp *app, int index);

/* Whether a newer exported file can be chosen for a game that has a package already (#5524):
   the games the inbox check compares (player_android_package_recheck), while no game runs or
   starts, this one is not being built and no file is being added, which is one at a time. The
   caller asks only on a host with an inbox. */
bool player_app_android_file_can_replace(const PlayerApp *app, int index);
/* The title page's Replace and play (#4498): asks for a launch of the game at `index` that
   first replaces its installed package with the inbox's, once that passes Import's check.
   It asks first (player_app_ask_add_build). False, with nothing asked, where
   player_app_can_replace_and_play is false. */
bool player_app_request_replace_and_play(PlayerApp *app, int index);

/* "Add this game build?": a build from the inbox is a program, so no launch installs one
   before the user said so, once for each import. A picked exported file asks before it is read
   (player_app_android_file_picked), and the import of what was unpacked from it takes that answer
   and asks no more; any other build in the inbox asks here. player_app_request_launch asks when
   its launch would import, player_app_request_replace_and_play always; a build that is installed
   already starts without it. ask_first returns true when the launch of games[index] would import,
   with the question open or, after such a file, the launch requested, for a caller that launches
   without a request. The answer Add requests that launch; Cancel changes nothing. */
bool player_app_add_build_ask_first(PlayerApp *app, int index);
/* On Android (`android`), two kinds of log lines once the launcher has drawn its first frame:
   ANDROID_START, the page it opens on (`welcome`: the very first start's page is over the
   library), how many games are in the library and how many of the user's own have their build installed, and ANDROID_GAME for each of the others, what the package inbox
   holds for it. A log then tells a game that is missing from a build that cannot be read, and both
   from an app that Android gave no folder ("no_folder"). */
void player_app_report_android_start(const PlayerApp *app, bool android, bool welcome);
void player_app_ask_add_build(PlayerApp *app, int index, bool replace);
bool player_app_add_build_asked(const PlayerApp *app);
void player_app_add_build_answer(PlayerApp *app, bool add);
/* `library` is the library file (player_android_inbox_library_path); Replace and play is
   offered only where it can be read. The rule the result follows is at
   player_android_package_recheck in player_state.c. */
NkAndroidInboxComparison player_android_package_probe(
    const char *inbox, const char *root, const char *library, const GameRecord *game,
    bool (*cancel)(void *user), void *cancel_user,
    const NkAndroidInboxReport *previous, NkAndroidInboxReport *out);
/* The probe, calling `rechecking(cancel_user)` when it found a change since `previous`
   and starts a new check. */
NkAndroidInboxComparison player_android_package_recheck(
    const char *inbox, const char *root, const char *library, const GameRecord *game,
    bool (*cancel)(void *user), void (*rechecking)(void *user), void *cancel_user,
    const NkAndroidInboxReport *previous, NkAndroidInboxReport *out);
/* What the title page's background check does: player_android_package_recheck, and what is in the
   inbox for this game, whatever the comparison said (#5924). NK_INBOX_PENDING only for a check
   that was stopped, whose answer nobody shows. */
NkInboxCopy player_android_inbox_check(
    const char *inbox, const char *root, const char *library, const GameRecord *game,
    bool (*cancel)(void *user), void (*rechecking)(void *user), void *cancel_user,
    const NkAndroidInboxReport *previous, NkAndroidInboxReport *out);
/* The player's sentence for a refused Import and play, or with `replace` for a refused Replace
   and play, which kept the installed build. It follows from the code the reason starts with
   (nk_title_manifest_import_android_package); NULL for any other reason. */
const char *player_android_import_refusal_text(const char *reason, bool replace);
bool player_android_inbox_library_path(const PlayerApp *app, char *out, size_t out_size);
/* What the page shows while a check that found a change runs: a result that offered
   Replace and play or a refusal, or that called the inbox copy an older one
   (`inbox_imported`), no longer holds, so it reads as being checked again, with no
   offer. True when it changed the report. */
bool player_android_inbox_pending(NkAndroidInboxReport *report);
/* Even an empty inbox was a completed check. A change invalidates that answer too. */
static inline bool player_android_inbox_changed(NkAndroidInboxReport *report, bool *checked) {
    if (!*checked) return false;
    *checked = false;
    (void)player_android_inbox_pending(report);
    return true;
}
/* True for the first report of a folder that can't be read, false for every later one, whatever
   came between: the player's log says it once per run (#5902). `logged` remembers it. */
bool player_android_inbox_log_unreadable(const NkAndroidInboxReport *report, bool *logged);
bool player_android_inbox_same_game(const GameRecord *checked, const GameRecord *shown);
/* What the title page says, in the order it is drawn; NULL lines are not drawn. Replace
   and play (`replace`, its line; the page draws the button with it) is offered only for
   DIFFERENT, where no other entry shares the disc ID in this window (`disc_id_shared`) or
   in the library file (the report's `library_shared`): they share the package. An inbox
   copy Import or Replace installed before, which the installed build has since replaced
   (the report's `inbox_imported`), gets its state line alone (#4942), also when this version
   of the app refuses the copy (#5423). A copy of the installed build itself has one only
   right after the user chose its file (the report's `just_added`, #5532). */
typedef struct {
    const char *state;
    const char *plays;
    const char *reason;
    const char *replace;
} PlayerAndroidInboxNotice;
bool player_android_inbox_notice(const GameRecord *checked, const GameRecord *shown,
                                 const NkAndroidInboxReport *report, bool disc_id_shared,
                                 PlayerAndroidInboxNotice *out);
void player_launch_work_run(PlayerLaunchWork *work);
bool player_app_can_finish_launch(const PlayerApp *app, const PlayerLaunchWork *work);
bool player_app_launch_finish(PlayerApp *app, PlayerLaunchWork *work);
/* Whether the start card shows the first move of the old saves (#2744), from the step callback's
   counts: while a group is left to copy, or while a Cancel ends the start. With nothing to move,
   and once the last copy is done and the start can't be cancelled any more, the card says that
   the game is starting (#3511). */
bool player_launch_move_shown(size_t groups_done, size_t groups_total, bool cancelled);
/* The start card's Cancel: the launch worker stops after the save it copies, and the player goes
   back to the library. Nothing when the card no longer shows the move. */
void player_app_cancel_saves_move(PlayerApp *app);
/* Frees what player_app_launch_begin gave the work, for a work that never reaches
   player_app_launch_finish (a launch dropped at shutdown). Safe to call twice. */
void player_launch_work_release(PlayerLaunchWork *work);

/* Ask the event loop to start game `game_index` (see request_launch). */
void player_app_request_launch(PlayerApp *app, int game_index);
/* Take a queued launch index, or discard the request and its choices if it cannot start. */
int player_app_take_launch_request(PlayerApp *app, bool launch_job_outstanding);

/* Why Install has to wait, or NULL. To install a new version Android ends the whole app, a running
   game with it, so an install and a game never run at once there; player_app_take_launch_request
   refuses a start the other way round. Elsewhere an install only unpacks a new folder. */
const char *player_update_install_blocker(const PlayerApp *app);
/* What the event loop does with request_launch now (#5839), before it takes the request. */
typedef enum {
    PLAYER_ONLINE_START_GO = 0,      /* take the request */
    PLAYER_ONLINE_START_WAIT,        /* leave it: a check runs or a question is open */
    PLAYER_ONLINE_START_ASK_GITHUB   /* start one check for this launch, and leave it */
} PlayerOnlineStartStep;
/* With Online play off, Go offline on, no transport or no request, always GO. An older yes sees
   the newest card once, here or on the Online play page. A newest-card yes without check permission
   sees it until answered. NOT NOW preserves either yes and starts the game without GitHub. */
PlayerOnlineStartStep player_app_online_start_step(PlayerApp *app, uint64_t now_ms);
/* The launch waits for the check: its game shows as starting, and Back cancels it. */
bool player_app_online_start_waiting(const PlayerApp *app);
bool player_app_online_update_asked(const PlayerApp *app);
typedef enum {
    PLAYER_ONLINE_UPDATE_CANCEL = 0, /* the game doesn't start */
    PLAYER_ONLINE_UPDATE_UPDATE,     /* nor here: Settings > Updates opens, or the release page */
    PLAYER_ONLINE_UPDATE_PLAY        /* it starts, and this release isn't offered again */
} PlayerOnlineUpdateAnswer;
/* True when the caller must open the release page: Update, where this copy can't update itself
   (`updates_itself` false). */
bool player_app_online_update_answer(PlayerApp *app, PlayerOnlineUpdateAnswer answer,
                                     bool updates_itself);
/* End the request and clear both of its one-launch choices. */
void player_app_discard_launch_request(PlayerApp *app);

/* Copy the launch-relevant player settings into a prepared session's runtime
 * configuration (resolution, frame cap, vsync, fullscreen, master volume).
 * These are the user's own rows, what an Authentic session runs with; an Enhanced or Ace
 * session then takes the graphics preset's values (player_session_apply_graphics_preset). An
 * Authentic one always draws at 1x: player_launch_work_run and nk_launch_start see to that.
 * The accessibility settings, ui_sounds and the launcher music are launcher-UI state and deliberately not copied. Kept as a
 * named seam so tests can pin the settings -> session mapping without
 * spawning a child. */
void player_app_apply_settings_to_session(const PlayerSettings *settings,
                                          NkRuntimeConfig *config);

/* The mapping a game built before the second stick (#1791) can read. Its runtime refuses a profile
 * that uses the second stick and would start on the default keys and buttons, so when the profile
 * at `path` does, `path` becomes a copy for this disc without it, and a log line says so. */
void player_fit_input_profile_to_runtime(const char *executable_path, const char *disc_id,
                                         char *path, size_t path_size);

/**
 * Copy the effective host input mapping for `game` into the prepared session's
 * runtime configuration as the NK_INPUT_PROFILE path the child will load.
 *
 * A disc with its own per-title mapping gets that mapping written to
 * <config>/input_profiles/<disc_id>.json and pointed at; every other disc is
 * handed the global profile path. Two discs in one session therefore use
 * different mappings without anyone editing a global file (#520). A mapping that
 * cannot be resolved is reported in `input_profile_notice` and the session keeps
 * the profile path it already had, rather than launching with a silent surprise.
 */
NkResult player_app_apply_input_profile_to_session(PlayerApp *app, const GameRecord *game);

/* Advance the running-game session state machine one tick at `now_ms`.
 *
 * Returns true when this tick observed the child's exit and finalized the
 * session. A named stop before first_frame raises the existing stall notice
 * while the child is live and stays on that game's page after it exits.
 * Otherwise a child that exits before 500 ms of wall time, with a non-zero
 * code or before it presented its first frame (BOOT_EVENT phase=first_frame),
 * is reported through the structured RUNTIME_PREMATURE_EXIT error (a clean
 * exit 0 after the first frame is a short successful run, #306). On Android
 * exit 126 or 127 without a boot event is that error at any time: the title's
 * process ended before its runtime ran (#4872). On Windows the same rule applies
 * to exit 10 and 11 when an SDL library could not load. Any other later non-zero exit
 * becomes RUNTIME_ERROR_EXIT. A child still running PLAYER_GAME_START_TIMEOUT_MS
 * after launch without a boot event or a named stop never started: the
 * tick stops it, reports RUNTIME_START_TIMEOUT and returns true (#1290).
 * After a stop whose program had not ended, the tick returns false until it has, then
 * finishes that stop (its log and card) and returns true. While it waits, it raises
 * GAME_STOP_FAILED once, PLAYER_GAME_STOP_OVERDUE_MS after the first tick that saw the stop
 * pending, and the game still counts as running.
 * Before a true return the session's process handles are released and
 * is_game_running is false, so a subsequent launch starts from clean state.
 * Pure state logic (no SDL): the caller supplies the clock so tests can drive
 * classification deterministically. */
#define PLAYER_GAME_START_NOTE_MS 5000u
#define PLAYER_GAME_START_TIMEOUT_MS 15000u
/* How long a stopped game's end may stay unseen before the player is told. */
#define PLAYER_GAME_STOP_OVERDUE_MS 10000u
bool player_app_monitor_game_session(PlayerApp *app, uint64_t now_ms);
/* Whether this frame looks at the running game. While an error card is open its end waits, because the
   card about it would replace the open one. A game that is being stopped is looked at always: that look
   is what sees it gone and what tells the player that it would not end (#5756).
   player_app_poll_game_session asks it. */
bool player_app_game_watch_due(const PlayerApp *app);
/* Frame poll: defer the monitor's end card while another error is open,
 * preserving the time the child first reported its exit. */
bool player_app_poll_game_session(PlayerApp *app, uint64_t now_ms);

/* For a caller that waited for the game itself (the command line's launches): finish reading
 * the ended game's output, so its run file is complete and every boot event read (#3750).
 * The game must have exited or been stopped. Nothing to do when its output was not relayed. */
void player_app_finish_game_output(PlayerApp *app);
/* Which SDL file Windows could not load for the game that ended with exit_code, NK_SDL_LOAD_ERROR
 * or NK_TTF_LOAD_ERROR (#6168); NULL when the game ran or ended for another reason. The game opens
 * no box of its own when the launcher started it, so the launcher has to say it. Ask before the
 * run's output moves to the logs folder. */
const char *player_app_sdl_start_failure(const PlayerApp *app, int exit_code);

/* Commit the inspected, successfully staged title to the persistent library
 * and open the library outside setup. Runtime readiness remains separate:
 * assets_staged may be true while is_prepared is false. */
bool player_app_register_staged_game(PlayerApp *app, PlayerStageTitleOutcome outcome);

/* Everything one staging run needs, taken from the title's manifest. The
 * request points into the plan's own storage, so a plan is built in place and
 * never copied. It owns its strings because the wizard's worker thread reads
 * it while the UI thread keeps running. */
typedef struct {
    char iso_path[NK_MAX_PATH];
    char disc_id[NK_MAX_DISC_ID_LEN];
    char disc_version[16];
    char user_data_root[NK_MAX_PATH];
    char data_root[257];
    char root_storage[NK_TITLE_MAX_LOOSE_CONTENT_ROOTS][241];
    const char *roots[NK_TITLE_MAX_LOOSE_CONTENT_ROOTS];
    PlayerStageTitleRequest request;
} PlayerStagePlan;


/* Fill the one staging request every route uses (the wizard's worker,
 * --stage-only, --launch-now, ADD TO LIBRARY) from the game's catalog or
 * experimental profile entry, which is read under player_app_data_root (the runtime
 * root when one is set), where the import writes it. Returns false when that entry
 * cannot be read. */
bool player_app_build_stage_plan(const PlayerApp *app, const GameRecord *game,
                                 PlayerStagePlan *plan);

/* True when the inspected disc's title takes its data from the disc and the
 * data is not in place yet, so ADD TO LIBRARY must set its files up first. */
bool player_app_inspected_game_needs_staging(const PlayerApp *app);

/* ADD TO LIBRARY for the inspected disc. A title that takes its data from the
 * disc goes through the setup wizard's staging worker first (the same
 * progress, cancel, retry and messages); the worker saves the game to the
 * library once its files are in place. Any other title is saved directly and
 * its page is shown. Returns false only when saving directly failed. */
bool player_app_add_inspected_game(PlayerApp *app);

/* The inspected disc was just added: back to the library, on that game's page, whichever page
 * its card was opened from (#4917). The UI takes open_added_title; Back goes to the library. */
void player_app_show_added_game(PlayerApp *app);

/* Start the wizard's staging worker for the inspected disc. */
void player_app_wizard_begin_extraction(PlayerApp *app);

/* PSN releases of UMD games (#295 phase 2). */
/* True when the file starts with the PBP package magic. */
bool player_path_is_pbp_package(const char *path);
/* Identify a picked package with no key lookup. For PSN, iso_path starts
 * with the older name. The conversion worker sets it to the image to use.
 * True for a PSN release of a UMD game; otherwise false with the named code
 * (PSONE_CLASSIC_UNSUPPORTED, FIRMWARE_OUT_OF_SCOPE, PBP_PACKAGE_UNSUPPORTED or
 * IO_FAILURE) and a plain sentence. A PSN release is never iso_ready here: that
 * needs the package's identity, which player_psn_package_convert reads. */
bool player_psn_package_inspect(const char *pbp_path, PlayerPsnPackage *package,
                                char *code, size_t code_size,
                                char *message, size_t message_size);
/* Convert the package into package->iso_path: written beside it, checked
 * (ISO9660 volume descriptor and the package's DISC_ID), then renamed into
 * place; a failure or a cancel removes the partial file. A PSN release is
 * first read whole for its identity (nk_disc_file_identity, reported as
 * progress over the package's size), and an image in place whose record names
 * that identity is used as it is, nothing written. On failure code is the
 * boundary's named result (CANCELLED for a cancel, DISC_IMAGE_READ_FAILED when
 * the package could not be read to its end). */
bool player_psn_package_convert(PlayerPsnPackage *package,
                                const PlayerPsnConvertCallbacks *callbacks,
                                char *code, size_t code_size,
                                char *message, size_t message_size);
/* The wizard's progress panel shows the conversion; the event loop starts the
 * worker once it takes the request. finish restores the view the package was
 * picked from and the disc that view showed, so the ISO is then imported exactly
 * as a picked disc, and a cancel or a failure leaves everything as it was. A disc
 * card whose disc is gone meanwhile goes to the library. */
void player_app_psn_conversion_begin(PlayerApp *app, const PlayerPsnPackage *package);
void player_app_psn_conversion_begin_for_host(PlayerApp *app, const PlayerPsnPackage *package,
                                              NkHostKind host);
bool player_app_psn_conversion_take_request(PlayerApp *app);
void player_app_psn_conversion_progress(PlayerApp *app, uint64_t done_bytes,
                                        uint64_t total_bytes);
void player_app_psn_conversion_finish(PlayerApp *app);
/* A conversion that was canceled, after player_app_psn_conversion_finish: its message goes on
   the wizard's status line when the wizard is open, else on the library once (#4884). */
void player_app_psn_conversion_canceled(PlayerApp *app, const char *message);

/* HOMEBREW_ALREADY_ADDED (review of #2426, S1): the program in package (its pbp_path,
 * iso_path, disc_id and title, which the inspection or the conversion filled in) was added
 * before from another folder. Shows the stop on the error card, naming what clears it:
 * while the title is in the library, its removal with "Also delete the decrypted files and
 * disc copy" ticked; once it has left the library, the card's "Delete kept copy". The
 * other folder's path is shown with the profile folder as "~". Nothing is changed. */
void player_app_refuse_homebrew_elsewhere(PlayerApp *app, const PlayerPsnPackage *package,
                                          char *log_line, size_t log_line_size);
/* Delete what the import of the program whose library key is key kept after the title left
 * the library (nk_pbp_homebrew_delete_import): its disc image, the copy of its folder and
 * their records. Its Memory Stick, with the files the program wrote, stays. False, with a
 * sentence in error and nothing deleted, while the title is in this library or the library
 * file, or when the library file cannot be read; false too when a part could not be
 * deleted. */
bool player_app_delete_kept_homebrew(PlayerApp *app, const char *key, char *error,
                                     size_t error_size);

/* Compressed disc images (.cso, .zso, .chd), expanded once at import. */
/* Check a picked compressed image's header (nk_disc_import_probe), reading no
 * more than that, so it runs on the UI thread. iso_ready stays false: the image
 * goes to the conversion worker (player_app_psn_conversion_begin), where
 * player_disc_image_expand reads it whole for its identity and reuses an
 * expansion of the same bytes. False with a named DISC_IMAGE_* code and a plain
 * sentence for an image the player refuses. */
bool player_disc_image_inspect(const char *image_path, PlayerPsnPackage *package,
                               char *code, size_t code_size,
                               char *message, size_t message_size);
/* Expand the image into its per-title folder (nk_disc_import) and fill in
 * package->iso_path and package->disc_id. A failure or a cancel keeps nothing
 * (code CANCELLED for a cancel). */
bool player_disc_image_expand(PlayerPsnPackage *package,
                              const PlayerPsnConvertCallbacks *callbacks,
                              char *code, size_t code_size,
                              char *message, size_t message_size);

/* Setup Wizard API */
void player_app_start_setup_wizard(PlayerApp *app);
void player_app_wizard_look(PlayerApp *app, bool enhanced, bool ace);
void player_app_wizard_add_experimental(PlayerApp *app);
void player_app_wizard_added(PlayerApp *app);
bool player_wizard_controller(const PlayerApp *app);
void player_app_wizard_next(PlayerApp *app);
/* An async pick can complete only in the same flow that started it. */
bool player_app_content_flow_current(const PlayerApp *app, PlayerView view,
                                     WizardStep step, unsigned serial);
/* A file picker is being opened: returns its request number (never 0) and remembers the screen
   it was asked on, nav_serial being player_ui_nk_nav_serial (0 with no launcher). A newer
   request of the same kind replaces it. */
unsigned player_app_pick_begin(PlayerApp *app, PlayerPickKind kind, unsigned nav_serial);
/* The answer to the latest request of `kind` has to wait: the launcher's own card (an error, the
   build tools question) lies over the page that asked, and the player did not leave that page.
   Ask before player_app_pick_accept, and again on the next frame (#5909). */
bool player_app_pick_waits(const PlayerApp *app, PlayerPickKind kind);
/* The same picker is asked for while it is still open (#5923). Android shows one at a time, so
   none is opened and its number stays: its answer now counts for the screen that asked last. */
void player_app_pick_ask_again(PlayerApp *app, PlayerPickKind kind, unsigned nav_serial);
/* A picker answered request `serial`, and the player is now at nav_serial. True once, when
   it is still the latest request of its kind and the player did not leave the screen that asked:
   that screen is showing, or the launcher itself went to the library meanwhile.
   Otherwise false: the answer is dropped, with a log line saying why, and must not be used. */
bool player_app_pick_accept(PlayerApp *app, PlayerPickKind kind, unsigned serial,
                            unsigned nav_serial);
/* The answer to request `serial` is a choice that cannot be used yet, because a job it needs the
   end of still runs (fonts picked while a disc is copied). It is judged now as
   player_app_pick_accept judges it, and when that says yes the request stays open: its next
   player_app_pick_accept is true on whatever page the player is by then, and it no longer waits
   (player_app_pick_waits). A choice that had to wait is not dropped for a page left meanwhile.
   False: the answer is dropped, as player_app_pick_accept drops it. Asking again while it is
   held changes nothing. */
bool player_app_pick_hold(PlayerApp *app, PlayerPickKind kind, unsigned serial,
                          unsigned nav_serial);
/* Names a picker reply that was not used (stderr and the developer log), without its path. */
void player_app_pick_dropped(PlayerApp *app, PlayerPickKind kind, const char *why);
/* Says once on the library that a chosen disc was not opened, as the player had left the page. */
void player_app_note_disc_not_opened(PlayerApp *app);
/* The disc picker could not open (#5055): a card says so, with `reason` (SDL's error, or empty)
   in its details, and returns to the screen that asked. */
void player_app_disc_picker_failed(PlayerApp *app, const char *reason);
/* The same for the font picker (#5398). */
void player_app_font_picker_failed(PlayerApp *app, const char *reason);
/* Add a save on Android copied no save (#4872): a card says which check refused it. `check` is the
   launcher's word for it (SaveTree in LauncherActivity.java), named in the details too; an empty
   or unknown one says that the save could not be read. */
void player_app_save_copy_failed(PlayerApp *app, const char *check);
/* A request began: whatever an older one left is dropped, and only `serial` may answer. True when
   a held reply was dropped by it (the caller reports that with player_app_pick_dropped). */
bool player_pick_reply_begin(PlayerPickReply *reply, unsigned serial);
/* The dialog of request `serial` answered with `state` and, for PICKED or FAILED, its text.
   False (nothing kept) when a newer request began. */
bool player_pick_reply_put(PlayerPickReply *reply, unsigned serial, PlayerPickReplyState state,
                           const char *text);
/* Takes the held reply, once: its state (NONE when there is none), the request it answers and its
   text copied into `text`. */
PlayerPickReplyState player_pick_reply_take(PlayerPickReply *reply, unsigned *serial,
                                            char *text, size_t text_size);
/* The same for a picker of several files: PICKED with every one of them. True: the reply owns
   `files`; false (a newer request began): the caller still does. */
bool player_pick_reply_put_files(PlayerPickReply *reply, unsigned serial,
                                 struct PlayerFontPick *files);
/* The files of a PICKED reply, now the caller's; under the same lock as the take. */
struct PlayerFontPick *player_pick_reply_take_files(PlayerPickReply *reply);
/* The single exported file (#4212). The page's Choose exported file asks for the picker for the
   game at `index` (false: a copy is running, or no such game); main.c then opens the picker, and
   hands the picked document to _picked, which asks "Add this game build?". Only after Add does _take
   give the document back, once; main.c then runs the job below on a worker and reports each step
   with the functions after it. Cancel forgets the document. */
bool player_app_android_file_ask(PlayerApp *app, int index);
void player_app_android_file_picked(PlayerApp *app, const char *source);
bool player_app_android_file_take(PlayerApp *app, char *source, size_t source_size);
void player_app_android_file_begin(PlayerApp *app);
void player_app_android_file_progress(PlayerApp *app, int percent);
void player_app_android_file_end(PlayerApp *app, bool unpacked);
/* The build with this inbox stamp was unpacked after Add, so its import asks no second time. The
   stamp is the unpacker's own (PlayerAndroidFileJob.stamp): the app may have been in the background
   since, and another build may be in the inbox by now. "" is no build. */
void player_app_android_file_remember_yes(PlayerApp *app, const char *stamp);

/* A chosen file that holds the installed build gets one line on its game's page (#5532), until
   the next action or another page. `page` is called on every frame with the page's navigation
   serial, `note_end` for each action. `just_added` is true while the line may show for `game`:
   `checked_serial` is the finished_serial the shown check started with, so an older check does
   not answer for the new file. */
void player_app_android_file_page(PlayerApp *app, unsigned nav_serial);
void player_app_android_file_note_end(PlayerApp *app);
bool player_app_android_file_just_added(const PlayerApp *app, const GameRecord *game,
                                        unsigned checked_serial);

/* What a worker runs once a document was picked. `copy` reads `source` (a content:// URI, or on a
   host that has none a file path) into a private temporary file in `dest_dir` under the options
   it is given, and returns false with a sentence when it could not. `unpack` is
   nk_title_manifest_unpack_android_file or a fake in a test. */
typedef bool (*PlayerAndroidFileCopyFn)(const char *source, const char *dest_dir,
                                        const PlayerStageImportOptions *options,
                                        char *error, size_t error_size);
typedef bool (*PlayerAndroidFileUnpackFn)(const char *file_path, const char *disc_id,
                                          const char *inbox, char *stamp, char *error,
                                          size_t error_size);
typedef struct {
    const char *source;                /* the picked document */
    const char *disc_id;               /* the game the page was for: the only one it may hold */
    const char *inbox;                 /* nk_platform_android_package_inbox() */
    const char *dest_dir;              /* <app data>/imports/android-file */
    PlayerAndroidFileCopyFn copy;
    PlayerAndroidFileUnpackFn unpack;
    char *stamp;                       /* optional, 65 bytes: the unpacked build's inbox stamp, or
                                          "" when nothing was added */
    bool (*cancelled)(void *ctx);      /* optional */
    void (*progress)(void *ctx, uint64_t copied, int64_t expected); /* optional */
    void *ctx;
} PlayerAndroidFileJob;
/* Copies the picked file (at most NK_ANDROID_FILE_MAX_BYTES) under the imports lock, unpacks the
   checked private copy for job->disc_id and deletes the copy, whatever the outcome. True: both of
   the game's folders are in the inbox. False: nothing was added and `error` holds one sentence
   (not worth showing when the job was cancelled). The unpacker is never called for a copy that was refused
   or cancelled, or for a disc image, which gets its own sentence (#5336). */
bool player_android_file_run(const PlayerAndroidFileJob *job, char *error, size_t error_size);
bool player_app_content_import_matches(const PlayerApp *app, const char *path);
/* True when the disc's picked file matches the pending content import copy.
 * Formats its size into copy_size for a direct ISO; leaves copy_size empty for
 * an expanded compressed image or when no size is known. */
bool player_app_disc_copy_info(const PlayerApp *app, const GameRecord *game,
                               char *copy_size, size_t copy_size_cap);
void player_app_finish_content_import(PlayerApp *app, bool committed);
/* Says in the library that a copy's write record could not be finished. */
void player_app_note_import_unfinished(PlayerApp *app);
void player_app_discard_import(PlayerApp *app, bool (*start)(PlayerStageImportLease *lease));
void player_app_content_import_inspected(PlayerApp *app);
/* Delete the imported copies nothing uses, when a removal or a merge noted one (#5922). What
 * cannot be deleted yet stays noted; the next start clears it at the latest. */
void player_app_clean_imports(PlayerApp *app);
void player_app_content_import_progress(PlayerApp *app, bool font, int percent);
/* The copy ended: its line goes. One that was cancelled leaves the disc card when the disc that
   card was for went with the new pick, as there is nothing left on it to add. */
void player_app_content_import_end(PlayerApp *app, bool cancelled);
/* The copy ended, however it did: the line above goes (in_setup: it stood on the setup's disc
   step). left: the player left the page it belonged to, which then says that it was canceled. */
void player_app_content_import_line_end(PlayerApp *app, bool font, bool in_setup, bool left);
/* The card of a disc picked here may open by itself over what the player sees: no question, sign-in,
   running setup or other card would be lost under it. A disc's own card gives way to it: Choose
   another disc asks from there. */
bool player_app_card_may_open(const PlayerApp *app);
/* So may a card about something else (an exported file that can't be added), which must not hide a
   disc's card either, nor drop a copied disc that is not added yet: Esc on it goes to the library. */
bool player_app_failure_may_open(const PlayerApp *app);
/* A picked disc whose copy ended, or that waits for one to end, for the page it was picked on
   (view, step and content_flow_serial then) (#5923). */
typedef enum {
    PLAYER_IMPORT_OPENS = 0,  /* its card opens now */
    PLAYER_IMPORT_WAITS,      /* until the library shows again and asks nothing */
    PLAYER_IMPORT_LEFT        /* the setup that asked for it was left: it is dropped */
} PlayerImportPlace;
PlayerImportPlace player_app_content_import_place(const PlayerApp *app, PlayerView view,
                                                  WizardStep step, unsigned serial);
/* Fonts were picked while a disc is copied: the fonts page says that they come next. */
void player_app_note_fonts_wait(PlayerApp *app);
void player_app_wizard_back(PlayerApp *app);
void player_app_wizard_cancel(PlayerApp *app);
void player_app_wizard_reset_extraction(PlayerApp *app);
/* The Setup wizard refuses a picked file by name: its status line is the plain sentence alone,
 * and the code goes to the developer log, as an error card's does. The wizard is the first-run
 * screen, so it never shows a code. */
void player_app_wizard_refuse(PlayerApp *app, const char *code, const char *message);
/* Whether a file to add is not there: says so by its file name, on the wizard's status line or on
   a card whose action picks again (#5363). False, with nothing changed, for any other path. */
bool player_app_refuse_missing_file(PlayerApp *app, const char *path);
bool player_app_wizard_take_extraction_request(PlayerApp *app);
bool player_app_wizard_cancel_requested(const PlayerApp *app);
void player_app_wizard_set_extraction_progress(PlayerApp *app, int percent,
                                               int files_extracted, int total_files,
                                               const char *current_file);
void player_app_wizard_finish_extraction(PlayerApp *app, NkResult result,
                                         const char *error_message);
void player_app_build_compatibility_preflight(
    PlayerApp *app, bool disc_readable, bool param_sfo_parsed,
    const NkIsoExecutableReport *executables);
/* Recheck the selected library title's current ISO and title profile before a
   build. force=true bypasses the title-page cache. In the window a cache miss
   returns false while the reader works. Only a refusal sets a blocker. */
bool player_app_build_package_preflight(PlayerApp *app, int game_index, bool force);
const PlayerPreflightCheck *player_app_package_build_preflight_blocker(
    const PlayerApp *app, int game_index);
/* The program input the selected library title's last build check found, or
   NULL when that check is not for this title. */
const PlayerInputReport *player_app_package_build_input(const PlayerApp *app, int game_index);
/* Check the disc being added again, from the same image, after the user put
   files in its folder: no file picker and no new import. The disc must still
   be the same game; the checks and their input report are rebuilt in
   app->wizard.preflight. Returns true when nothing keeps the disc out. */
bool player_app_recheck_inspected_disc(PlayerApp *app);
/* PSP system fonts: the Fonts & System step's import and removal. Each refreshes the
   per-slot status and the message. Import reads the folder's .pgf files once each, checks
   them with the native reader, and copies each slot's file into the per-user cache. */
bool player_app_fonts_import_folder(PlayerApp *app, const char *folder);
/* The selected library card owns the source of the explicit disc font import. */
const GameRecord *player_app_fonts_disc(const PlayerApp *app);
bool player_app_fonts_import_from_disc(PlayerApp *app);
/* The PSP fonts page's message for a disc font import's result (nk_psp_import_fonts): its own
   message when ok, else a next step for its status, then its message and status, as a warning,
   with one developer log line naming both (#5215). */
void player_app_note_disc_font_import(PlayerApp *app, bool ok, const NkPsarFontResult *result);
/* The message for an import's result: how many of its files were imported and, for each one
   that should have been and was not, its name and why, as a warning. A file left out by
   design (NkFontFileOutcome.not_game_font: a PSP's arib.pgf) is named after that and is no
   failure, so a complete import of a PSP's font folder reads as done. A list too long for
   the message ends with how many more it left out. One stderr line names each file that was
   not imported: a FONT_NOT_IMPORTED line for a failure, a plain line for one left out by
   design. */
bool player_app_note_font_import(PlayerApp *app, const NkFontImportResult *result, const char *error);

/* One answer of a picker of several files (the fonts, #4031, and program files, #4871), held whole until the main thread takes it: every
   path or content:// document it returned, in order. picked is how many it returned; count
   how many are held, at most NK_FONT_IMPORT_MAX_FILES. One allocation; free it with
   player_font_pick_free. */
typedef struct PlayerFontPick {
    int picked;
    int count;
    char *paths[NK_FONT_IMPORT_MAX_FILES];
} PlayerFontPick;
/* The picker's NULL-terminated list as one PlayerFontPick; NULL for an empty list or when
   memory runs out. */
PlayerFontPick *player_font_pick_from_list(const char *const *filelist);
void player_font_pick_free(PlayerFontPick *pick);
/* Copy one picked document and, with check_only, classify it without writing anything
   (nk_font_check_named_file), else import it into the font cache: as what an earlier check
   of it found when checked is that check's outcome (nk_font_import_checked_file: the
   provider may hand over other bytes or another name the second time), else as it is
   (nk_font_import_named_file, checked NULL).
   one is the result of that one file, step of steps which of the pick's copies this is. name
   receives the document's file name as soon as it is known (the provider's display name),
   also when the call then fails. False with error when the document could not be copied,
   checked or imported. */
typedef bool (*PlayerFontDocumentImportFn)(void *ctx, int step, int steps, const char *uri,
                                           bool check_only, const NkFontFileOutcome *checked,
                                           NkFontImportResult *one,
                                           char *name, size_t name_size,
                                           char *error, size_t error_size);
/* Import every document of a pick through import_one, merged into one result with one
   outcome per document, in the pick's order. A pick of several documents is checked first:
   documents that name the same Latin index, or the same generic slot, are all left
   unimported, as a folder holding them is (nk_font_import_folder), and only the others are
   then imported, each only as what its check found: a document whose second copy names
   another slot or Latin index, or no slot, or is refused, is not imported and says so, so no
   two documents of a pick are written to one cache file. A checked document that is not
   imported is a failure, never a file left out by design (not_game_font), so the message for
   the pick is a warning. A document that could not be copied or imported is an outcome that is not
   imported, with its name (the one import_one reported, else the .pgf name its URI carries,
   else its place in the pick) and the reason, never a silent skip. cancelled is asked before
   each copy. False with error only when the pick as a whole is refused (more files than one
   import holds, out of memory) or the import was cancelled; merged is then empty. */
bool player_font_import_documents(const PlayerFontPick *pick, PlayerFontDocumentImportFn import_one,
                                  bool (*cancelled)(void *ctx), void *ctx,
                                  NkFontImportResult *merged, char *error, size_t error_size);
/* The largest decrypted program file the player reads (the disc's checks and a pick). */
#define PLAYER_PROGRAM_FILE_MAX_BYTES (512ull * 1024ull * 1024ull)

/* One pick of decrypted program files for one game. `document_name` gives a document's file name
   without reading it; `copy` copies it into `inbox` under the options it is given
   (player_host_import_content_uri), which delete the private copy or let it be moved. */
typedef struct {
    const PlayerFontPick *pick;
    const PlayerInputReport *needed;  /* the files the last check asked for, and their folder */
    const char *inbox;                /* player_stage_program_inbox */
    bool (*document_name)(void *ctx, const char *uri, char *name, size_t name_size);
    bool (*copy)(void *ctx, const char *uri, const char *dest_dir,
                 const PlayerStageImportOptions *options, char *error, size_t error_size);
    bool (*cancelled)(void *ctx);               /* optional */
    void (*progress)(void *ctx, int percent);   /* optional: over every copy, -1 unknown */
    void *ctx;
} PlayerInputFilesJob;

typedef struct {
    int placed;        /* files moved into the game's folder */
    bool stopped;      /* cancelled before the last one */
    char note[512];    /* what was left out and why, in sentences; empty when nothing was */
} PlayerInputFilesResult;

/* Puts the picked files the check asked for into the game's folder, each under the name it was
   asked for by, letter case aside. A file that nothing asked for is not even copied. Each other
   one is copied into the inbox, checked there as the disc check does, and moved into place whole.
   It replaces only a copy the last check called unusable and that still is. Two picks for one name
   are both left out. A stop or a full disk leaves the files already placed, and no part of
   another. The note names what was left out by file name, never by document address. */
void player_input_files_run(const PlayerInputFilesJob *job, PlayerInputFilesResult *result);

/* Choose files for the library game at `index`, or for the disc being added (-1). False: that
   game's last check asks for no files, or a copy is running. */
bool player_app_input_files_ask(PlayerApp *app, int index);
/* The report the running request's game was last checked with, or NULL when it is gone. */
const PlayerInputReport *player_app_input_files_needed(const PlayerApp *app);
/* The pick ended: the game is checked again, as Check again does, and the note is kept for its
   card. page_current false: the page that asked was left, so nothing is said. */
void player_app_input_files_done(PlayerApp *app, const PlayerInputFilesResult *result,
                                 bool page_current);
/* The note for this disc's card, or NULL. */
const char *player_app_input_files_note(const PlayerApp *app, const char *disc_id);

/* "Get fonts from my PSP": find a PSP connected by USB (nk_font_find_psp_folder: its system
   storage's font folder, or the <drive>/NAKAGAWA/fonts folder Nakagawa Font Copy filled) and
   import it. The message names the storage and the drive's own name, never the folder's path,
   and says what to do when no PSP is connected. */
bool player_app_fonts_import_from_psp(PlayerApp *app);
/* The same over the given drive roots instead of the mounted drives (tests). */
bool player_app_fonts_import_from_psp_roots(PlayerApp *app, const char *const *roots,
                                            int root_count);
/* What that import says when it finds no PSP, by what the host can do: connect the PSP by USB,
   or on Android, which cannot read a USB drive's mount points, copy the .pgf files to the device
   and choose them (#4034). */
const char *player_psp_fonts_not_found_text(NkHostKind host);
bool player_app_fonts_remove_imports(PlayerApp *app);
/* Remove imported fonts asks first (#5592): the question, whether it is up, and its answer. Only
   an answer of true removes the fonts. */
void player_app_ask_remove_fonts(PlayerApp *app);
bool player_app_asking_remove_fonts(const PlayerApp *app);
void player_app_answer_remove_fonts(PlayerApp *app, bool remove);
void player_app_refresh_font_status(PlayerApp *app);

/* Package build actions. A game with a package is built only once its disc was checked: true
   then says that the check waits for its worker (build_session.checking_disc). */
bool player_app_start_package_build(PlayerApp *app, int game_index);
/* The disc check before a build (PlayerBuildDiscCheck), for the worker's owner. take: the check
   that waits for a worker, once; false when none does. read: on the worker, all of the reading;
   `cancelled` stops it between 1 MiB reads. waits: whether that session still wants an answer;
   its worker is cancelled when not. finish: an answer for the session, package and image that
   wait starts that build, or says why it does not, as when the image was replaced since; any
   other one starts nothing, and is false.
   run does the three in turn, for a caller with no window to keep drawing. */
bool player_app_build_disc_check_take(PlayerApp *app, PlayerBuildDiscRequest *out);
void player_build_disc_request_free(PlayerBuildDiscRequest *request);
void player_build_disc_read(const PlayerBuildDiscRequest *request,
                            bool (*cancelled)(void *user), void *user,
                            PlayerBuildDiscAnswer *out);
bool player_app_build_disc_check_waits(const PlayerApp *app, uint64_t session_generation);
bool player_app_build_disc_check_finish(PlayerApp *app, const PlayerBuildDiscAnswer *answer);
void player_app_build_disc_check_run(PlayerApp *app);
/* The disc of this game is checked for a build now. */
bool player_app_build_checks_disc(const PlayerApp *app, const GameRecord *game);
/* Rebuild an existing package when validation marks it incompatible, or when an
   older Nakagawa built it. Uses the same prerequisite consent and
   package-builder transaction as a new build. */
bool player_app_rebuild_package(PlayerApp *app, int game_index);

/* Games built by an older Nakagawa. The scan is split like a launch, so its
   hashing (this player's own source tree, about 20 MB, once a session) runs on
   a worker: begin (UI thread) copies what it needs, run touches only the work,
   finish (UI thread) applies it. begin returns false when there is nothing to
   scan; finish shows the once-per-update prompt when outdated games are found
   and settings.rebuild_prompt_version is not player_version.
   A game is judged by the package PLAY would start: the one its settings select
   (GameRecord.enhancement_package_id: its authentic package, or an Ace build),
   which is also the one a normal rebuild builds. Other ages only decide
   which extra packages to offer at confirmation (#4328). A change of that
   selection asks for a new scan. */
typedef struct {
    char source_root[NK_MAX_PATH];
    char user_data_root[NK_MAX_PATH];
    bool identity_known;
    NkPackageBuildIdentity identity;
    int count;
    char iso_paths[MAX_LIBRARY_GAMES][NK_MAX_PATH];
    /* PLAY's package and its buildable alternatives. The worker keeps
       only old alternatives and marks the selected package separately. */
    PlayerOutdatedTitle packages[MAX_LIBRARY_GAMES];
    bool outdated[MAX_LIBRARY_GAMES];
} PlayerOutdatedScan;

bool player_app_outdated_scan_begin(PlayerApp *app, PlayerOutdatedScan *scan);
void player_outdated_scan_run(PlayerOutdatedScan *scan);
void player_app_outdated_scan_finish(PlayerApp *app, const PlayerOutdatedScan *scan,
                                     const char *player_version);
/* The source tree a build would use: the folder above tools/nk_cli.py. */
bool player_app_build_source_root(const PlayerApp *app, char *out, size_t out_size);
/* That folder for the nk_cli.py path cli: "." for a relative tools/nk_cli.py, and the root
   itself ("/", "C:\") for a tree at a filesystem or drive root. */
bool player_source_root_from_cli(const char *cli, char *out, size_t out_size);

/* The same check run now, on this thread, for one game of the library: an older Nakagawa
   built the package the game selects at this moment. --prepare asks it for each package
   it is about to keep, so a new release builds each again on its own age. Nothing is shown
   or saved, but this player's own identity, once hashed, is kept for the next call. The first
   call can take seconds, so no launcher page calls it (#4820). */
bool player_app_selected_package_outdated(PlayerApp *app, const GameRecord *game);

bool player_app_game_is_outdated(const PlayerApp *app, const GameRecord *game);
int player_app_outdated_count(const PlayerApp *app);

/* The prompt: "N games were built by an older Nakagawa. ..." with Rebuild all
   and Later. Either answer records this version in settings, so the prompt
   does not come back until the next update. */
bool player_app_rebuild_prompt_visible(const PlayerApp *app);
size_t player_app_rebuild_prompt_text(const PlayerApp *app, char *out, size_t out_size);
void player_app_rebuild_prompt_answer(PlayerApp *app, bool rebuild_all);
/* The library banner: after Later, while outdated games remain and it was not
   hidden this session, or while the queue runs ("Rebuilding 2 of 5": the
   second game of the five this run builds; a game the queue dropped because
   it needed no build is in neither number). A queue that waits for a library that
   did not load reads as paused, and one whose waiting games must all be added again
   says so. Its text, and whether it offers Rebuild all (not
   while the queue runs). */
bool player_app_rebuild_banner_visible(const PlayerApp *app);
size_t player_app_rebuild_banner_text(const PlayerApp *app, char *out, size_t out_size,
                                      bool *offers_rebuild_all);
void player_app_rebuild_banner_dismiss(PlayerApp *app);

/* The console nickname (#2197). The first-launch prompt asks for a nickname or
   user name once: it shows until it is answered, and not while settings.json
   is a newer player's, which this session cannot save. Its answer is the
   nickname to save, or NULL for Skip, which keeps the current one (on a first
   launch, NK_NICKNAME_DEFAULT). A nickname nk_nickname_valid refuses is not
   taken: the answer returns false and the prompt stays. */
bool player_app_nickname_prompt_visible(const PlayerApp *app);
bool player_app_nickname_prompt_answer(PlayerApp *app, const char *nickname);
/* "Tell me when a newer version is out?" (#5840): asked once, on the library, after the
   nickname prompt; not while a game or a build runs, nor when Check at start is on. Yes turns
   Check at start on; the caller then starts the check. Anything else leaves it off. */
bool player_app_update_question_visible(const PlayerApp *app);
void player_app_update_question_answer(PlayerApp *app, bool yes);
/* Settings > Nickname: saves a new nickname at once. A value nk_nickname_valid
   refuses changes nothing and returns false, so the old nickname stays. */
bool player_app_set_nickname(PlayerApp *app, const char *nickname);

/* Play requests the installed game straight away, including an older build.
   A build in progress for that game still blocks Play. */
bool player_app_request_play(PlayerApp *app, int game_index);
/* A build of this game runs: any of its packages (the one PLAY starts or
   another the build queue rebuilds) or its Android export. The game does not
   launch until it ends, so the title page offers no PLAY meanwhile. */
bool player_app_game_build_running(const PlayerApp *app, const GameRecord *game);
bool player_app_rebuild_reminder_visible(const PlayerApp *app);
void player_app_rebuild_reminder_play_anyway(PlayerApp *app);
void player_app_rebuild_reminder_rebuild_now(PlayerApp *app);

/* The Rebuild all queue. rebuild_all queues every outdated game (keeping any
   still pending) and starts; enqueue adds one game. Both save the queue file
   and return false when nothing was queued. step runs once a frame: it starts
   the next title when no build, launch or tool download is under way, skips a
   title whose disc is missing, and finishes the queue (removing its file) when
   none is pending. load reads the file at start (the queue resumes); a file
   from a newer player is not read. */
bool player_app_rebuild_all(PlayerApp *app);
/* NULL disc_id means the games in Rebuild all. */
bool player_app_rebuild_has_others(const PlayerApp *app, const char *disc_id);
/* Queues every old package of one game, built from the disc image at iso_path: the page's own
   card, since another card can share the disc ID (#5911). NULL for both: every game in Rebuild
   all, each package once and from the image it was built from when the package says which
   (found at its turn, on the disc check's worker). */
bool player_app_rebuild_packages(PlayerApp *app, const char *disc_id, const char *iso_path);
/* Edit one visible package by queue index. Zero removes it, -1/+1 moves it. The one that builds
   is not edited; while its disc is still being checked it can be removed, which ends the check. */
bool player_app_build_queue_edit(PlayerApp *app, int index, int direction);
bool player_app_rebuild_enqueue(PlayerApp *app, const char *disc_id);
/* The title page's Add to queue: the game goes last in the build queue (a
   rebuild if an older Nakagawa built it), and the queue starts if it was idle.
   False when it is already waiting or building, or its disc ID is not one the
   queue file can hold. */
bool player_app_build_queue_add(PlayerApp *app, int game_index);
/* This game was just added and joins the build queue once its package check has ended, so that
   check goes even while the game is off screen (#4009). */
bool player_app_added_game_waits(const PlayerApp *app, int game_index);
/* Remove from queue: a game that waits leaves the queue (the one building
   stays; Cancel build stops it). The queue ends once nothing waits. */
bool player_app_build_queue_remove(PlayerApp *app, const char *disc_id);
/* Moves a waiting game one place earlier (direction < 0) or later (> 0), past
   the next game that waits. False at either end or for the one building. */
bool player_app_build_queue_move(PlayerApp *app, const char *disc_id, int direction);
/* The queue screen's Pause: the build that runs (if any) finishes, then the
   queue waits, even after a restart. False when no queue runs or it is already
   paused. A build cannot be suspended halfway; Cancel build stops one. */
bool player_app_build_queue_pause(PlayerApp *app);
/* A paused queue goes on: the person's Pause, or a build that could not start. */
bool player_app_build_queue_resume(PlayerApp *app);
/* The person paused the queue (player_app_build_queue_pause). */
bool player_app_build_queue_held(const PlayerApp *app);
/* The rebuild-queue-paused marker beside rebuild-queue.json. */
bool player_app_rebuild_queue_paused_path(const PlayerApp *app, char *out, size_t out_size);
/* The game's place in the queue, from 1 (the one building, or the next), and
   the number of games waiting or building in *out_total; 0 when it is not
   waiting or building. Both count the games the queue screen lists and no
   others (player_app_build_queue_entry_game): a waiting game that left the
   library, or is still to be added again, has no place and is not counted.
   While the library did not load, every game that waits is counted. */
int player_app_build_queue_place(const PlayerApp *app, const char *disc_id, int *out_total);
/* The library's queue line has something to show: games it counts wait or build
   (player_app_build_queue_place), or the queue waits for games to be added again. */
bool player_app_build_queue_has_waiting(const PlayerApp *app);
/* The library's queue line offers Queue: the queue screen has a game to list, the ones
   player_app_build_queue_place counts. It has none while the library is not loaded, or
   while only games that are not in the library wait. */
bool player_app_build_queue_offers_screen(const PlayerApp *app);
/* The library index of the game of queue entry `entry` while the queue still builds it: the
   one building or one that waits, whose game is in the library; else -1. The queue screen
   lists these games and no others (a waiting game that left the library is dropped at the
   queue's next step, unless it is one to add again: awaits_game). */
int player_app_build_queue_entry_game(const PlayerApp *app, int entry);
/* The queue screen offers Pause: it lists a game, and the queue is neither paused nor held
   (scr_build.c draws Pause then, and Resume when paused or held). */
bool player_app_build_queue_offers_pause(const PlayerApp *app);
void player_app_rebuild_queue_step(PlayerApp *app);
bool player_app_rebuild_queue_load(PlayerApp *app);
bool player_app_rebuild_queue_save(const PlayerApp *app);
bool player_app_rebuild_queue_path(const PlayerApp *app, char *out, size_t out_size);
/* The build session that runs belongs to the queue. Its outcome goes to the
   queue, not to a card, and the view stays where the user is. */
bool player_app_rebuild_queue_owns_build(const PlayerApp *app);
bool player_app_rebuild_check_target(const PlayerApp *app, int index, GameRecord *target);
/* The check after a queue build finished: ok when the new package passed. */
void player_app_rebuild_queue_build_checked(PlayerApp *app, bool ok);
/* The queue's entry for a game, or NULL. */
const PlayerRebuildEntry *player_app_rebuild_entry(const PlayerApp *app,
                                                   const GameRecord *game);

/* What a game's cards say about an older build: the library card's status
   word, the title page's package sentence, and whether its rebuild, or one of
   its other packages', runs (it cannot launch then). fraction is the rebuild's
   compile share, or -1. Returns false for a game with nothing to say (not
   outdated, not in the queue, no other package rebuilding). */
typedef struct {
    const char *word;
    const char *detail;
    bool rebuilding;
    /* Another package of this game rebuilds (the build queue's Ace or
       Authentic one). The package PLAY starts is untouched, but the game
       waits for that build: the card says so and PLAY is off. */
    bool other_building;
    /* Rebuild is offered on the title page: not while the game waits in the
       queue or rebuilds, and not without its disc. */
    bool can_rebuild;
    float fraction;
    /* Its build queue entry, when it has one: a first build (not a rebuild),
       and, while it waits or builds, its place in this run of the queue and
       the run's size. They are the library header's numbers ("Rebuilding 2 of
       3" is the game whose queue_place is 2), so games the run has finished
       are counted, unlike player_app_build_queue_place (#4311). */
    PlayerQueueKind kind;
    int queue_place;
    int queue_total;
} PlayerRebuildCard;
#define PLAYER_REBUILD_REMINDER_TEXT \
    "This game was built by an older Nakagawa. Rebuild it for the latest fixes."
bool player_app_rebuild_card(const PlayerApp *app, const GameRecord *game,
                             PlayerRebuildCard *out);
/* An experimental entry saved without a selected executable (its EBOOT.BIN was
   encrypted at import) takes the one its validated profile binds, and the
   library is saved. Returns true when the entry changed (#1276). */
bool player_app_adopt_profile_executable(PlayerApp *app, int game_index);
/* Show a failed or cancelled build session once per session: a failure opens
   the build error card after any card already open, and a cancel leaves the build
   screen only. Later calls for the same session do nothing (#1277). */
bool player_app_apply_build_outcome(PlayerApp *app);
/* The package passed its build but not the check that follows it. The internal
   code PACKAGE_REVALIDATION_FAILED goes to the developer log; the card does
   not claim the build failed (#1276). */
void player_app_set_package_revalidation_error(PlayerApp *app, const char *reason,
                                               const char *log_file_path);
/* Poll the active package builder once per player-loop iteration, independent
   of which view is currently visible. */
void player_app_poll_package_build(PlayerApp *app, uint64_t current_time_ms);
void player_app_cancel_package_build(PlayerApp *app);
/* Keep the PC awake while it builds (#5855): one request from the first build or tools download
   until nothing builds, a cancelled build's process has ended, and the queue starts no next game
   by itself. The player loop calls it once per pass, after the queue's step, always on the
   main thread, and it never waits for the system's answer. The first refused request is one log
   line; the next ones are not said again. */
void player_app_update_build_awake(PlayerApp *app);
/* The player closes, or an unattended set-up is over: give the request back whatever runs. */
void player_app_end_build_awake(PlayerApp *app);
#if defined(NK_PLAYER_STATE_TEST_SEAMS)
/* Test seam: the request itself, nk_platform_keep_awake unless a test counts it. */
extern NkAwake (*g_player_state_test_keep_awake)(bool on);
#endif
/* Back and the visible Cancel button on either build flow card. */
void player_app_back_from_build(PlayerApp *app);
void player_app_answer_cancel_job(PlayerApp *app, bool cancel);
bool player_app_build_ready_for_check(const PlayerApp *app);
/* Record a finished session once, even if its library entry has gone away. A session whose
   library entry exists now has its package check outstanding until
   player_app_build_check_reported. The entry is the game the build started from: it may have
   moved (its own file, or the only image left with its disc ID), but an image that was a
   second one with that disc ID, or that runs another executable, is not it (#4485). An entry
   saved without its executable takes the one the build bound before the check (#1276). */
bool player_app_take_build_check(PlayerApp *app, char disc_id[MAX_DISC_ID_LEN],
                                 uint64_t *generation, int *game_index);
/* The package check of the finished build session is outstanding: it was taken, has not
   reported, can still report (its library entry is there) and its session is still the
   current one. The build queue starts no build while this holds (#4558). */
bool player_app_build_check_outstanding(const PlayerApp *app);
/* The build session's package is written and its check runs or is about to (the helper is
   still exiting). False once the check has reported, and for a build that gets none: one for
   Android, or one whose library entry is gone (#5357). */
bool player_app_build_being_checked(const PlayerApp *app);
/* The library entry whose outstanding check must still reach a worker, or -1. A launcher that
   rebuilds its check requests asks for this entry again, off screen or not. */
int player_app_build_check_card(const PlayerApp *app);
/* The build session a check of games[game_index] reports for: the outstanding one when that
   entry is its card, else 0, as for an ordinary scan. A worker carries this from its start;
   when it no longer matches at the end, the result does not settle the build. */
uint64_t player_app_build_check_generation(const PlayerApp *app, int game_index);
/* The launcher's package checks (main.c): requested[] holds the titles queued for a check and
   force_requested[] those that go even while off screen (after a build or a staging).
   Queues one title, unless its worker failed to start and the retry is not due (now_ms) or its
   last check failed; force queues it regardless. */
void player_app_package_status_queue_game(PlayerApp *app, int game_index, bool force,
                                          uint64_t now_ms, bool requested[MAX_LIBRARY_GAMES],
                                          bool force_requested[MAX_LIBRARY_GAMES]);
/* The next queued title to check, or -1: the selected one, then those of `shown` (the titles the
   launcher draws, when shown_only), then any forced one or one just added that is to be built
   (player_app_added_game_waits). Any other title off screen waits until it is
   shown: a full check hashes the disc's executable and modules, and checking every title of a
   large library at every start read every disc. With shown_only false any queued title goes, in
   library order. */
int player_app_package_status_pick(const PlayerApp *app, bool shown_only, const int *shown,
                                   size_t shown_count,
                                   const bool requested[MAX_LIBRARY_GAMES],
                                   const bool force_requested[MAX_LIBRARY_GAMES]);
/* The package cache changed: every request is cleared and, with queue_all, each title queued
   again. A post-build check still outstanding (player_app_build_check_card) is queued forced
   once more, unless the running check is already the one for that build
   (running_check_generation, 0 with none running). */
void player_app_package_status_requests_rebuild(PlayerApp *app, bool queue_all,
                                                uint64_t running_check_generation,
                                                uint64_t now_ms,
                                                bool requested[MAX_LIBRARY_GAMES],
                                                bool force_requested[MAX_LIBRARY_GAMES]);
/* The package check of the finished build session has reported, whatever it found. */
void player_app_build_check_reported(PlayerApp *app);
/* Per-build consent and progress state. Consent is never persisted. */
bool player_app_prereq_begin(PlayerApp *app, int game_index,
                             bool python_missing, bool toolchain_missing);
/* A ZIP that holds its tools packed (#4266): a build that needs them starts the unpacking (phase
   PLAYER_PREREQ_UNPACK) and resumes by itself; the launcher's loop does the work
   (package_builder_unpack_tools) and hands its result to player_app_unpack_finished. A build of the
   queue unpacks behind whatever is open, and a card for it waits until the library is in front.
   player_app_unpack_for_report: true when the report page has to wait for the tools, whose progress
   card is then open; false when it can open now. */
bool player_app_unpack_for_report(PlayerApp *app);
void player_app_unpack_finished(PlayerApp *app, PackageUnpackResult result, const char *code,
                                const char *message);
/* Once, after an unpacking the report page waited for: open that page now. */
bool player_app_unpack_take_report(PlayerApp *app);
/* The install root for the report's Python and nk_cli.py (package_builder_report_root). False when a
   packed ZIP's are not there: the report then looks for no other Python. */
bool player_app_report_root(const PlayerApp *app, char *out, size_t out_size);
void player_app_prereq_accept(PlayerApp *app, bool bootstrap_python);
void player_app_prereq_update_progress(PlayerApp *app, const char *item,
                                       uint64_t item_received,
                                       uint64_t item_total,
                                       uint64_t total_received,
                                       uint64_t total_bytes);
void player_app_prereq_complete(PlayerApp *app);
void player_app_prereq_fail(PlayerApp *app, const char *code,
                            const char *message);
/* The build tools download has no Python to go on with: the card says that the system blocked
 * it, with no download offered (#5898), or else that it isn't there. */
void player_app_prereq_no_python(PlayerApp *app, const PackagePythonCheck *check);
/* The build tools download's fetcher did not start (package_builder_start_prerequisite_fetch
 * failed on the session): the card's sentence and code come from the session. */
void player_app_prereq_start_failed(PlayerApp *app, const PackageBuildSession *session);
/* Starts the build tools download's fetcher on the build session, as main.c does once the
 * tools are known to be missing. False when it did not start; a card then says why. */
bool player_app_prereq_start_fetch(PlayerApp *app, const char *python_path,
                                   const char *cli_path, const char *data_root,
                                   const char *log_dir);
void player_app_prereq_retry(PlayerApp *app);
void player_app_prereq_cancel(PlayerApp *app);
void player_app_prereq_finish_cancel(PlayerApp *app);
bool player_app_prereq_take_resume(PlayerApp *app);
/* The card the tools download was started for, found again by the image recorded at
   player_app_prereq_begin (its file, as player_app_error_subject_index), so a title added or
   removed during the download does not move the build to another game or another image of
   its disc ID; -1 when that image is no longer in the library. */
int player_app_prereq_resume_game(const PlayerApp *app);
/* After the tools download: starts the package build of the title it was started for, or,
   when that title has left the library, opens the PREREQUISITE_TITLE_GONE card. False when
   no build started (the card that says why is open). */
bool player_app_prereq_resume_build(PlayerApp *app);
/* True when the build session's state is the prerequisite fetcher's: it reuses the build
   session, and its outcome belongs to the prerequisite card, not to a package build. */
bool player_app_build_session_is_prerequisite_fetch(const PlayerApp *app);
/* Build for Android (#3956). Whether games[game_index]'s page offers it: a game of the
   user's own library (what Add to Steam offers it for), on a PC. */
bool player_app_can_build_for_android(const PlayerApp *app, int game_index);
/* The same, for the host `host` (player_app_can_build_for_android asks this host's kind). */
bool player_app_can_build_for_android_on(const PlayerApp *app, int game_index,
                                         NkHostKind host);
/* What games[game_index]'s dialog shows: android_export's state when the export is that
   game's own (disc ID, image and version), IDLE otherwise; BUILDING only while
   the build session is that export and runs. */
PlayerAndroidExportState player_app_android_export_state_for(const PlayerApp *app,
                                                             int game_index);
/* True when the export that is READY is another image's with games[game_index]'s disc ID.
   Building the same version for this image replaces that export. */
bool player_app_android_export_replaces_other_image(const PlayerApp *app, int game_index);
/* True when another build runs (a PC build, or Android's for another game or image) or the build
   tools download, in either of its parts, so games[game_index]'s Build waits. */
bool player_app_android_export_blocked(const PlayerApp *app, int game_index);
/* Back from the NDK screen: the export goes IDLE, so only the next build that needs the NDK
   shows that screen again. */
void player_app_android_export_leave_ndk(PlayerApp *app);
/* The version requested by Play mode, without the PC's fallback to a dual-use timing build. */
bool player_app_android_export_variant(const PlayerApp *app, int index, GameRecord *target);
/* Builds games[game_index]'s selected package for the Android app chosen in
   android_export.apk_path, when no build runs. False, with nothing started or changed, when
   there is no APK, or a build or the build tools download runs; a refusal on the way (no build tools, no data folder) opens its card as
   a PC build's does, and a needed build tools download builds for Android when it ends. */
bool player_app_start_android_export(PlayerApp *app, int game_index);
/* True when the build session is a build for Android: its outcome is the dialog's, never the
   PC package check's or the error card's. */
bool player_app_build_session_is_android_export(const PlayerApp *app);
/* Records a finished build for Android in android_export once per session: READY with the
   export's folder, NDK_MISSING, FAILED with the code and message nk_cli.py gave, or IDLE when
   it was stopped. False when there is nothing new to record. */
bool player_app_apply_android_export_outcome(PlayerApp *app);
/* The ANDROID_* code a build for Android stopped with, read from the start of its message
   ("ANDROID_NDK_MISSING: ..."); *rest (optional) gets the plain sentence after it. NULL, *rest
   the whole message, when the message starts with no code the player knows. */
const char *player_android_export_code(const char *message, const char **rest);
/* The third-party notices with the build tools there are, read from disk now; false, with an
   error card, when they cannot be read. A device that never builds shows its documents alone. */
bool player_app_open_prerequisite_about(PlayerApp *app);
/* The same from About, where Back and the error card's button then return. */
bool player_app_open_notices_from_about(PlayerApp *app);
/* Back on the notices: an open document closes, else the page they were opened from shows. */
void player_app_close_notices(PlayerApp *app);
/* Asks the main loop to open the downloaded tools' licence texts folder. Asks
   nothing, and returns false, when the per-user data folder can't be found. */
bool player_app_request_open_folder(PlayerApp *app, const char *path);
bool player_app_request_license_folder(PlayerApp *app);
/* Project licence documents bundled with the app (APK assets/licenses/ or desktop install,
   #4642): LICENSE, NOTICE.md and CREDITS.md. */
typedef enum {
    PLAYER_LICENSE_DOC_LICENSE = 0,
    PLAYER_LICENSE_DOC_NOTICE,
    PLAYER_LICENSE_DOC_CREDITS,
    PLAYER_LICENSE_DOC_COUNT
} PlayerLicenseDocument;
const char *player_license_document_filename(PlayerLicenseDocument doc);
/* Resolves the bundled file for `doc` (Android bundled assets/licenses/, or beside
   install_root on desktop). `out_path` may be NULL to only test presence. */
bool player_app_bundled_license_path(const PlayerApp *app, PlayerLicenseDocument doc,
                                     char *out_path, size_t out_size);
/* Reads `doc` into the in-app viewer on VIEW_PREREQ_ABOUT; leaves the view unchanged on error. */
bool player_app_open_license_document(PlayerApp *app, PlayerLicenseDocument doc);
/* Closes the in-app document viewer and frees its buffer. */
void player_app_close_license_document(PlayerApp *app);
/* Settings > Open data folder / Open logs (#2007): asks the main loop to show the
   per-user data folder (kind NK_PATH_DATA) or the logs folder (NK_PATH_LOGS),
   creating it first so there is something to show. When the folder can't be
   resolved or created it raises the DATA_DIR_UNAVAILABLE card, returning to
   Settings, and returns false. Other kinds are refused. */
bool player_app_request_user_folder(PlayerApp *app, NkPathType kind);
/* Settings > Build tools and cache > Remove build tools. Removed: back to that page, whose
   notice says so. Refused: a card that says why (the rule for its sentence is above the
   function). */
void player_app_remove_prerequisites(PlayerApp *app);

/* Factory reset: the player goes back to a first run by
 * moving its user data aside, or by deleting it when the user chooses that and confirms it a
 * second time (#4318, below). The folders that move are
 * the config, data, cache and saves folders (library, settings, saves,
 * imported PSP fonts, keys, built games and downloaded build tools); a folder
 * inside another one moves with it. A runtime root (--runtime-root) does not
 * move: it can be a checkout or an install folder.
 * Each is renamed in place to
 * "<folder>-backup-<stamp>", so the move is a rename on the same disk and the
 * user can move it back. Logs stay: the player is writing to them.
 *
 * player_app_open_factory_reset opens the confirmation for separate config and
 * data folders or a collocated, platform-selected legacy Linux folder. For a
 * rooted layout (--user-data-root, portable mode, Android), both opening and
 * executing report FACTORY_RESET_UNVERIFIED_ROOT before moving anything (#3742).
 * player_app_factory_reset_folders lists the folders that would move (at most
 * `cap`). player_app_factory_reset refuses while
 * a game, a launch, a build (a cancelled one that has not ended too) or a tool
 * download runs. When one rename
 * fails it moves the earlier ones back and raises FACTORY_RESET_FAILED naming
 * the folder. On success it sets factory_reset_done and should_quit. `stamp`
 * is the backup suffix (YYYYMMDD-HHMMSS). */
void player_app_open_factory_reset(PlayerApp *app);
/* The FACTORY_RESET_UNVERIFIED_ROOT card's text; folders_named: its details name a folder. */
const char *player_factory_reset_unverified_text(NkHostKind host, bool folders_named);
size_t player_app_factory_reset_folders(const PlayerApp *app, char out[][NK_MAX_PATH],
                                        size_t cap);
bool player_app_factory_reset(PlayerApp *app, const char *stamp);
/* A pressed Reset (request_factory_reset), or the second question's Delete everything
 * (request_factory_delete), waits here for the player's own workers, which only
 * the event loop knows, so it asks each frame. `busy`: a job that can take minutes runs (an
 * import, an update download): the FACTORY_RESET_BUSY card, at once. `settling`: a short one
 * reads or writes in the folders that move: WAIT, and the same card after
 * PLAYER_FACTORY_RESET_WAIT_MS. Otherwise GO: the request is taken and the caller resets now,
 * the way the request it read before this call asked for.
 * Leaving the page, or going back from the second question, takes the request back. */
#define PLAYER_FACTORY_RESET_WAIT_MS 10000u
typedef enum {
    PLAYER_FACTORY_RESET_NONE = 0,
    PLAYER_FACTORY_RESET_WAIT,
    PLAYER_FACTORY_RESET_GO
} PlayerFactoryResetStep;
PlayerFactoryResetStep player_app_factory_reset_step(PlayerApp *app, bool busy, bool settling,
                                                     uint64_t now_ms);
/* A reset of either kind was pressed and has not run yet (it waits in
 * player_app_factory_reset_step): no new job starts in the folders meanwhile. */
bool player_app_factory_reset_asked(const PlayerApp *app);

/* Reset and delete everything (#4318): the same folders, deleted instead of kept. The logs
 * and the disc images in those folders (discs/, imports/, every .iso, .cso, .zso, .chd and .pbp
 * file and any other image of the library) stay in their places unless `extra` is set; a disc
 * image outside the folders is never touched. When it cannot tell which images there are (the
 * library did not load, or a part of the folders cannot be read), a reset without `extra` deletes
 * nothing and raises FACTORY_RESET_FAILED naming what it could not read. So it does when something
 * that stays would get too long a path for the system under its folder's "-deleting-" name.
 *
 * player_app_open_factory_delete opens the second question. It refuses what
 * player_app_open_factory_reset refuses, and a folder that is a link, whose contents
 * would stay. player_app_factory_delete renames every folder to "<folder>-deleting-<stamp>"
 * first; when one rename fails it moves the earlier ones back, deletes nothing and raises
 * FACTORY_RESET_FAILED. Then it puts what stays back and deletes the renamed folders. A
 * folder it could not delete, or put something back from, is left whole or in part under
 * that name and listed in factory_reset_leftover; the reset is done all the same. */
void player_app_open_factory_delete(PlayerApp *app);
void player_app_toggle_factory_delete_extra(PlayerApp *app);
bool player_app_factory_delete(PlayerApp *app, const char *stamp, bool extra);
/* The folders and what the library says stays, read once on the UI thread so a worker can find
 * the other disc images and measure; NULL when out of memory or a folder's place cannot be read. Free it with
 * player_factory_delete_plan_free. */
typedef struct PlayerFactoryDeletePlan PlayerFactoryDeletePlan;
PlayerFactoryDeletePlan *player_app_factory_delete_plan(const PlayerApp *app);
void player_factory_delete_plan_free(PlayerFactoryDeletePlan *plan);
/* Finds the disc images in the folders, then what the reset frees and what `extra` adds. False when a part could not be read, or
 * `cancelled` (NULL for none) said to stop. */
bool player_factory_delete_plan_measure(PlayerFactoryDeletePlan *plan,
                                        bool (*cancelled)(void *context), void *context,
                                        uint64_t *bytes, uint64_t *extra_bytes);
/* Settings > Build tools and cache: delete the shared library cache and say so. */
void player_app_clear_shared_library_cache(PlayerApp *app);
/* Ask the storage worker for new sizes: build for the shared library cache and the
   downloaded tools, covers for the cover art cache. Their labels read
   "Measuring…" until the result lands. */
void player_app_request_storage_sizes(PlayerApp *app, bool build, bool covers);
bool player_app_cover_art_eligible(const PlayerApp *app, int index);
/* Refresh cover art: every eligible disc's cover is downloaded again, and each old one stays
   until its new one has arrived. Where nothing can download, it says so and starts nothing. */
void player_app_refresh_cover_art(PlayerApp *app);
/* Whether the running refresh has still to ask for this disc's cover. */
bool player_app_cover_art_refresh_due(const PlayerApp *app, const char *sha1);
/* Takes one disc's answer: what the library shows, the developer log and the refresh's count.
   had_picture: a cover was there when it was asked for. */
void player_app_cover_art_result(PlayerApp *app, const char *sha1, NkCoverArtStatus status,
                                 bool had_picture);
/* Every disc has its answer: the refresh ends and Build tools and cache says how it went, or
   says it when the page opens next. */
void player_app_finish_cover_art_refresh(PlayerApp *app);
void player_app_toggle_download_cover_art(PlayerApp *app);
/* Steam artwork (#2810): opens or closes its page over Settings > Online, and turns it on (only
   from that page and with a key) or off. Turning it off also drops a request on its way. */
void player_app_show_steam_art_settings(PlayerApp *app, bool open);
bool player_app_set_steam_artwork(PlayerApp *app, bool on);
/* The cheat database was replaced: by DOWNLOAD (downloaded) or by the user's own file. Stored. */
void player_app_cheat_db_replaced(PlayerApp *app, bool downloaded);
/* Check online features (#4759). Whether the user has turned the feature on. The cheat database
   has no switch of its own: it counts as on while Cheats is on and a database that DOWNLOAD
   fetched is installed (cheat_db.installed), so nothing goes to GitHub before that button. The
   update check is on while Check at start is, or while Online play is on with the check its card
   allows at a game's start (#5839). No feature is on while Go offline is (#4959). */
bool player_app_online_check_on(const PlayerApp *app, PlayerOnlineCheckFeature feature);
/* What the line of a feature that is not on says: PLAYER_ONLINE_CHECK_OFF, _NO_DATABASE or, for
   one the user turned on, _OFFLINE. */
PlayerOnlineCheckState player_app_online_check_off(const PlayerApp *app,
                                                   PlayerOnlineCheckFeature feature);
/* Every line back to Off or not checked yet, as the page opens and as a check starts. */
void player_app_online_check_reset(PlayerApp *app);
/* The line's name and its sentence, in plain words. */
const char *player_online_check_name(PlayerOnlineCheckFeature feature);
const char *player_online_check_text(PlayerOnlineCheckFeature feature,
                                     PlayerOnlineCheckState state);
/* Settings > Online and developer options: the Cheats switch (#2639), stored. */
void player_app_toggle_cheats(PlayerApp *app);
/* The card of the build session's own build, which Try again builds again. */
void player_app_set_build_error(
    PlayerApp *app,
    const char *failed_stage,
    const char *boundary_text,
    const char *log_file_path
);
/* The card of a build refused before a session of its own began, when build_session is still an
   earlier build's (#5912): about `game`, or about none (NULL). Try again is offered with `retry`. */
void player_app_set_build_refusal(PlayerApp *app, const GameRecord *game, bool retry,
                                  const char *reason);


/* Online and developer options. None of these opens a connection: they record
   the user's choice for the online features docs/ONLINE_FEATURES.md plans. */
void player_app_toggle_online_feature(PlayerApp *app, int feature); /* 0 news, 1 reports */
void player_app_toggle_update_check_at_start(PlayerApp *app);
/* Discord status (#2259). The switch stays off while nk_discord_available() is false. */
void player_app_toggle_discord_presence(PlayerApp *app);
/* RetroAchievements is a separate opt-in, not the reserved network_mode setting. */
const char *player_achievements_unavailable(void);
void player_app_set_achievements_enabled(PlayerApp *app, bool enabled);
/* RetroAchievements' consent card (#1316) is the only way to turn it on: the Achievements switch
   opens it, and nothing is enabled, created or sent while it is open. False (and a status that
   says why) when the platform has no credential store or it is already on. */
bool player_app_open_achievements_card(PlayerApp *app);
/* The card's AGREE AND TURN ON: the switch turns on and the card closes. False when no card is
   open. The caller (main.c) then starts the client. */
bool player_app_achievements_card_agree(PlayerApp *app);
/* The card's NOT NOW (and Back): nothing changes. */
void player_app_achievements_card_not_now(PlayerApp *app);
/* The sign-in form: opens only while RetroAchievements is on (or previewed) with a credential
   store; closes back to Online and developer options, abandoning a sign-in still on its way.
   The form's text stays in the UI (player_ui_nk.c), never in PlayerApp. */
bool player_app_open_achievements_sign_in(PlayerApp *app);
void player_app_close_achievements_sign_in(PlayerApp *app);
/* Sign out (#5595): with unsent unlocks it opens the question and returns true; with none it
   returns false and the caller signs out. The refresh follows the count while the question is
   open, and closes it once nobody is signed in. */
bool player_app_ask_achievements_sign_out(PlayerApp *app, size_t unsent);
void player_app_refresh_achievements_sign_out(PlayerApp *app, size_t unsent);
void player_app_close_achievements_sign_out(PlayerApp *app);
/* Why RetroAchievements is off for a game, or NULL when nothing stops it (#1316, maintainer
 * decision 2026-11-20): an unlock is earned only in the game as released. Cheats on (the stored
 * switch or this session's --cheats), mods (SR_MODS in this program's environment, #6047) or a launch with the title's 60 FPS game-logic package,
 * which changes the game's speed, turn it off for that launch: no achievement set is loaded and
 * no frame is evaluated. So does a title file that loads the game below PSP user memory, where an
 * achievement's PSP addresses are not the game's (#5659). The text says so in the UI. Presentation-only parts (filtering,
 * upscaling, widescreen, smooth motion, frame pacing) change nothing the game computes and do
 * not. player_app_achievements_block answers for the title the library shows,
 * player_launch_achievements_block for the launch about to start. */
const char *player_app_achievements_block(const PlayerApp *app, int game_index);
const char *player_launch_achievements_block(const PlayerLaunchWork *work);
uint32_t player_game_arena_size(const GameRecord *game, const char *root);
uint32_t player_launch_guest_arena_size(const PlayerLaunchWork *work);
/* The status line's two kinds (#5729): what the current start says (NULL: nothing any more), and
 * the line to show, which is the start's while it has one and the account's otherwise. */
void player_app_set_achievements_start_status(PlayerApp *app, const char *text);
const char *player_app_achievements_status_line(const PlayerApp *app);
/* Each frame: with no game running or starting, the start's line goes, however it ended. */
void player_app_achievements_start_over(PlayerApp *app);
/* Whether the reason is the game itself (#5659), so nothing the user does would load a set. */
bool player_app_achievements_unsupported(const PlayerApp *app, int game_index);
/* Whether the running game, started again with the settings as they are now, could track
   achievements (#6031). False when no game runs, when the launcher can't tell which of the
   library's games it is, or when player_app_achievements_block has a reason for that game. */
bool player_app_restart_would_track(const PlayerApp *app);
/* How long no saved unlock is looked at after a look for such games (#5693). None, so the next
   send is looked at too, unless a disc image took more than a second to fail (failed_read_ms), on
   a drive that does not answer: then 30 seconds, and twice the last wait (last_ms) up to 10
   minutes while that goes on, because each try holds the player up. */
uint32_t player_ach_unsupported_wait_ms(uint32_t last_ms, uint64_t failed_read_ms);

/* Whether this game can have achievements on this PC, but only when it is started with Play: a
   Steam shortcut's start signs in nowhere (#5660). False where Play can never have them. Cheats and
   60 FPS game logic are not looked at: the title page names those. */
bool player_app_achievements_need_play(const PlayerApp *app, int game_index);
/* What Discord shows now: the running game's title, play mode and start time. False when no
   game runs or nothing can be shown. It ignores the setting; player_app_discord_tick checks
   that. */
bool player_app_discord_activity(const PlayerApp *app, NkDiscordActivity *out);
/* Once per frame: with the setting on and the feature available, shows the running game (or
   clears it when none runs); otherwise closes any connection. */
void player_app_discord_tick(PlayerApp *app, uint64_t now_ms);
/* Clear Discord status and close the connection, as the player exits. */
void player_app_discord_shutdown(PlayerApp *app);
void player_app_set_developer_mode(PlayerApp *app, bool on);
/* Online play (#1139). The consent card is the only way to turn it on: the switch in
   Settings, or picking a different server, opens the card for that exact server.
   player_app_set_online_play(app, true) opens the card for the chosen server; false turns
   Online play off at once and, while a game runs, ends its connection (SR_ADHOC_OFF_FILE). */
void player_app_set_online_play(PlayerApp *app, bool on);
/* The version of what the Online play card says is sent. It goes up when the card names something
   new. 2 (v0.1.0): Nakagawa's mark on the name and the player count (#5842). 3: the game's build ID
   (the room tag, #4952). 4: the separate player-count status host. 5: the list host even
   without HTTPS. Cards before OLDEST no longer count. Later cards permit only what they named. */
#define PLAYER_ONLINE_PLAY_CARD 5
#define PLAYER_ONLINE_PLAY_CARD_BUILD_ID 3
#define PLAYER_ONLINE_PLAY_CARD_OLDEST 2
/* The same for the Local play card. 2: the game's build ID; v0.1.0 and before wrote no version. */
#define PLAYER_LOCAL_PLAY_CARD 2
/* Whether the login of a game launched now may carry its build ID: the answered card names it. */
bool player_app_room_tag_allowed(const PlayerSettings *settings);
/* Opens the card for the server in use when the answer on file is to an older card. True once,
   then false, in later sessions too; false when there is nothing new to ask. */
bool player_app_online_play_ask_again(PlayerApp *app);
/* The same for Local play: opens its card for the address in use, or for this device's when the
   stored one is no longer its own. Local play stays on meanwhile. */
bool player_app_local_play_ask_again(PlayerApp *app);
/* Opens the consent card for `server` (host[:lobby[,data]]). A server the relay codec
   refuses is refused here, with a notice, and no card opens. */
bool player_app_open_online_play_card(PlayerApp *app, const char *server);
/* The card's TURN ON: the card's server becomes the server, the consent and the switch.
   With a game running it applies from the next game. False when no card is open. */
bool player_app_online_play_turn_on(PlayerApp *app);
/* The card's NOT NOW (and Back): nothing changes. */
void player_app_online_play_not_now(PlayerApp *app);
/* The server picker's Back: the card again when Play online opened it, else Settings. */
void player_app_online_play_leave_servers(PlayerApp *app);
/* Play online on a game's page (#5842): what pressing it does, from the packages' own records. */
PlayerPlayOnline player_app_play_online_offer(const PlayerApp *app, int game_index);
/* The press. The first time it opens the consent card, whose TURN ON goes on with the start;
   later it starts at once. The start is the original game: its stock package, without cheats and
   with Ace as Enhanced, for this launch only. Without that package it is built, as BUILD GAME
   builds one. False when nothing was done. */
bool player_app_play_online(PlayerApp *app, int game_index);
/* `settings` for such a start: cheats off, and the title's Ace mode as Enhanced, which keeps
   every presentation part. */
void player_settings_original_game(PlayerSettings *settings, const char *disc_id);
/* Whether the build session is Play online's build of the original game's package. */
bool player_app_build_is_original(const PlayerApp *app);
bool player_app_build_is_pinned(const PlayerApp *app);
/* Port offset (advanced): decimal digits only, 0 to 65535. Applies from the next game. */
bool player_app_set_online_play_port_offset(PlayerApp *app, const char *text);
/* Back on a launch card cancels the launch and preserves its pending question. */
void player_app_online_play_card_back(PlayerApp *app);
/* Turns "Play with PSP and PPSSPP players" on or off (#4952). Applies from the next game. */
void player_app_toggle_multiplayer_cross_play(PlayerApp *app);
/* Whether the settings let a game launched now connect: on, with consent for the server. */
bool player_app_online_play_consented(const PlayerSettings *settings);
/* Whether the server may be asked how many people play (#5842): Online play is on, and this build
   can ask. */
bool player_app_online_counts_allowed(const PlayerApp *app);
/* Go offline (#4959): off by default. While it is on nothing connects (nk_offline), and no setting
   changes, so off brings back exactly what the player had chosen. It is a file beside settings.json,
   not a setting: every launcher and every game looks for it, and one launcher that saves its settings
   can't turn it off for another. This writes or deletes the file; whether that worked is
   nk_offline()'s answer. main.c ends what is on its way. */
void player_app_set_go_offline(PlayerApp *app, bool on);
/* nk_offline() changed, here or in another launcher: a game of this one that runs with Online play or
   Local play is told to leave it. It stays out until it is started again. */
void player_app_go_offline_changed(PlayerApp *app);
/* The sentence under the switch in place of its own: the change that did not work, what is true on
   Android, or the running game. NULL for its own. */
const char *player_app_go_offline_text(const PlayerApp *app, NkHostKind host);
/* Local play (#4085, Experimental): a home network's devices play together, one hosting the
   room (src/core/nk_adhoc_lan_host.h) and the others joining it by its address. Its consent
   card (VIEW_ONLINE_PLAY_CARD with local_play_card set) is the only way to turn it on and names
   the exact address and role. player_app_set_local_play(app, true) opens the card, hosting on
   this device's first home-network address; false turns Local play off at once and, while a
   game runs, ends its room (SR_ADHOC_OFF_FILE). */
void player_app_set_local_play(PlayerApp *app, bool on);
/* Whether `address` is a Local play address, and which role: "a.b.c.d/nn" (a private or
   link-local address that may host, nk_relay_lan_address_ok) hosts; "a.b.c.d" (a private or
   link-local address) joins. Loopback is refused: no other device could reach it. NULL when
   it is one, else why not, in words a player can act on. */
const char *player_local_play_address_problem(const char *address, bool *hosting);
/* Why `address` cannot be joined ("a.b.c.d", a private or link-local address), or NULL. */
const char *player_local_play_join_problem(const char *address);
/* The card's JOIN ANOTHER DEVICE, after the editor's Done: the card names joining the room at
   `address` ("a.b.c.d"). Refused, with the notice, for anything else. */
bool player_app_local_play_card_join(PlayerApp *app, const char *address);
/* The card's HOST HERE: the card names hosting on this device's next home-network address
   (nk_lan_host_local_addresses), from the first. False, with the notice, when it has none. */
bool player_app_local_play_card_host(PlayerApp *app);
/* The card's TURN ON: the card's address becomes the address, the consent and the switch, and
   Online play turns off. False when no Local play card names an address. */
bool player_app_local_play_turn_on(PlayerApp *app);
/* Whether a game launched now uses Local play: on, with consent for the address. */
bool player_app_local_play_consented(const PlayerSettings *settings);
/* Whether a game launched now connects to the home network (#5103): Local play is on, or Online
   play is on with a server there: a private, link-local or carrier-grade NAT IPv4 address, or a
   name only the home network answers for (one that ends in .local, or has no dot). Any other
   name may still lead there; only looking it up would tell, and the launcher looks up none. */
bool player_app_uses_local_network(const PlayerSettings *settings);
/* Whether TURN ON asked the host for the home network since the last call; clears the ask. */
bool player_app_take_local_network_ask(PlayerApp *app);
/* The sentence Local play's row shows while it is on and the host refuses its network
   (local_network_refused), else NULL. */
const char *player_app_local_play_blocked_text(const PlayerApp *app);
/* The same for Online play, while it is on with a server on the home network, else NULL. */
const char *player_app_online_play_blocked_text(const PlayerApp *app);
/* Asks the system whether this device still has the address Local play hosts at. It reads the
   interface list only. The developer log names the address once each time it is lost. */
void player_app_check_local_play_address(PlayerApp *app);
/* The sentence shown while that address is gone, for Local play's row in Settings or for a game's
   page, else NULL. */
const char *player_app_local_play_address_gone_text(const PlayerApp *app, bool settings_row);

/* Developer log. Adding is cheap and always on; the panel shows it only with
   developer mode. */
void player_dev_log_add(PlayerApp *app, const char *source, const char *fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 3, 4)))
#endif
    ;
size_t player_dev_log_count(const PlayerApp *app);
const char *player_dev_log_line(const PlayerApp *app, size_t index); /* 0 = oldest */
/* Replaces the profile path (as given and as it resolves; on Windows in both
   slash styles and any case) with %USERPROFILE%, the user name, as a whole
   word, with <user>, and the sound device names quoted on an "audio:" line
   with <device>. profile or user may be NULL or empty. Returns false when out
   was too small (out is still terminated). */
bool player_dev_log_redact(const char *in, const char *profile, const char *user,
                           char *out, size_t out_size);
/* The whole log as text, oldest first, one line per entry. */
size_t player_dev_log_text(const PlayerApp *app, char *out, size_t out_size);
/* Writes the log to developer-log.txt in the logs folder; notice says where,
   redacted. */
bool player_dev_log_save(PlayerApp *app);
bool player_app_open_developer_log(PlayerApp *app);  /* false without developer mode */
void player_app_close_developer_log(PlayerApp *app);

/* ---- Start one game directly: --launch-title (#2152) ----
 *
 * `nakagawa_player --launch-title=<value>` starts one library game without the launcher
 * window, through the same package check and launch as PLAY, and waits for the game to end,
 * so a Steam shortcut tracks the game while it runs. The value is the game's disc ID, or
 * "<disc ID>:<SHA-1 of the image>" when another image in the library has that disc ID (a
 * retail disc beside its fan translation). Library indexes change as games come and go, so a
 * shortcut never names one. */
#define PLAYER_LAUNCH_TITLE_ARG "--launch-title="
#define PLAYER_LAUNCH_TITLE_VALUE_MAX (NK_MAX_DISC_ID_LEN + 48)

typedef enum {
    PLAYER_LAUNCH_TITLE_FOUND = 0,
    PLAYER_LAUNCH_TITLE_MALFORMED,   /* not a disc ID with an optional :SHA-1 */
    PLAYER_LAUNCH_TITLE_MISSING,     /* no game in the library has it */
    PLAYER_LAUNCH_TITLE_AMBIGUOUS    /* several images have the disc ID; the value needs :SHA-1 */
} PlayerLaunchTitleResult;

/* The value that names the user's library game at game_index. False for a bundled demo or
 * sample, or a disc ID that is not letters, digits, '-' and '_'. */
bool player_app_launch_title_value(const PlayerApp *app, int game_index, char *out,
                                   size_t out_size);
/* The library game a --launch-title value names. `message` (optional) gets a sentence for the
 * user when it is not FOUND. */
PlayerLaunchTitleResult player_app_find_launch_title(const PlayerApp *app, const char *value,
                                                     int *game_index, char *message,
                                                     size_t message_size);

/* ---- Add to Steam (#2152) ----
 *
 * The title page's Add to Steam writes one non-Steam shortcut for the game into the user's
 * local Steam library (src/core/nk_steam_shortcuts.h): this program, started in its own folder
 * with --launch-title for the game (and --user-data-root when this process has one). Steam is
 * found from this PC's own settings; nothing is downloaded and no network call is made. The
 * shortcut carries no picture of its own: the player keeps disc art in memory only
 * (player_ui_art.h), so Steam shows the executable's icon. */
typedef enum {
    PLAYER_STEAM_READY = 0,         /* Steam and an account were found; nothing written yet */
    PLAYER_STEAM_ADDED,             /* a new shortcut */
    PLAYER_STEAM_UPDATED,           /* the game's shortcut from another Nakagawa folder points here */
    PLAYER_STEAM_ALREADY,           /* the same shortcut is there: nothing written */
    PLAYER_STEAM_NOT_A_GAME,        /* a demo or sample, or a disc ID a shortcut cannot name */
    PLAYER_STEAM_UNSUPPORTED,       /* this system cannot find Steam by itself */
    PLAYER_STEAM_NOT_FOUND,         /* Steam is not installed for this user */
    PLAYER_STEAM_NO_ACCOUNT,        /* no account has signed in to Steam on this PC */
    PLAYER_STEAM_RUNNING,           /* Steam runs (or may): nothing written */
    PLAYER_STEAM_UNREADABLE,        /* Steam's file does not parse or is too large: left alone */
    PLAYER_STEAM_BACKUP_FAILED,     /* no verified backup, so nothing written */
    PLAYER_STEAM_WRITE_FAILED,      /* the new file could not be written or did not verify */
    PLAYER_STEAM_NO_PROGRAM         /* this program's own path is unknown or unusable */
} PlayerSteamOutcome;

#define PLAYER_STEAM_NAME_MAX 64u
#define PLAYER_STEAM_OPTIONS_MAX (MAX_PATH_LEN + 96)

typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];   /* the game the plan is for */
    char app_name[NK_MAX_TITLE_LEN];
    char exe[NK_MAX_PATH];
    char start_dir[NK_MAX_PATH];
    char launch_options[PLAYER_STEAM_OPTIONS_MAX];
    char root[NK_MAX_PATH];             /* Steam's folder */
    NkSteamAccount accounts[NK_STEAM_ACCOUNT_CAP];
    char account_names[NK_STEAM_ACCOUNT_CAP][PLAYER_STEAM_NAME_MAX]; /* "" when unnamed */
    size_t account_count;
    bool ready;                         /* Steam and an account were found: Add can run */
    bool portable;                      /* moving the folder needs Add to Steam again */
    PlayerSteamOutcome outcome;
    char backup_path[NK_MAX_PATH];      /* the last add's backup, or "" */
    char iso_path[NK_MAX_PATH];         /* the game's local disc image (ICON0 / PIC1), or "" */
    char prepared_root[NK_MAX_PATH];    /* the game's staged root (fallback for local PNGs) */
    bool overwrite_artwork;             /* false keeps existing grid art; true replaces it */
    NkSteamGridResult grid;             /* last artwork write result, counts and failure detail */
} PlayerSteamPlan;

/* Fills plan for the game: its shortcut, Steam's folder and the accounts, and returns
 * plan->outcome (READY, or why nothing can be added). steam_root NULL finds Steam on this PC;
 * exe NULL is this program (a test names both). Writes nothing. */
PlayerSteamOutcome player_app_plan_steam_shortcut(const PlayerApp *app, int game_index,
                                                  const char *steam_root, const char *exe,
                                                  PlayerSteamPlan *plan);
/* Adds or updates the shortcut for plan->accounts[account], after a verified backup, unless
 * Steam runs (running NULL asks nk_steam_client_running). `stamp` names the backup
 * (YYYYMMDD-HHMMSS). Returns and records the outcome; a READY plan is needed. */
PlayerSteamOutcome player_steam_add(PlayerSteamPlan *plan, size_t account,
                                    NkSteamRunningFn running, const char *stamp);
/* The plain-words sentence for plan->outcome: what happened and what to do. Paths in the
 * user's profile are shown with the profile folder shortened (player_display_text). */
size_t player_steam_outcome_text(const PlayerSteamPlan *plan, char *out, size_t out_size);
/* Whether the outcome is a success the user can act on (ADDED, UPDATED, ALREADY). */
bool player_steam_outcome_ok(PlayerSteamOutcome outcome);

/* Writes one picture the player chose (#2810) into Steam's folder for this game's shortcut
 * (nk_steam_write_grid_picture). ASK: a picture is already there and nothing was written; the
 * player's yes calls again with replace. `text` gets the sentence for the page ("" for ASK). */
typedef enum {
    PLAYER_STEAM_PICTURE_SAVED = 0,
    PLAYER_STEAM_PICTURE_ASK,
    PLAYER_STEAM_PICTURE_FAILED
} PlayerSteamPictureResult;
PlayerSteamPictureResult player_steam_save_picture(const PlayerSteamPlan *plan, size_t account,
                                                   NkSteamGridSlot slot, const uint8_t *png,
                                                   size_t png_size, bool replace,
                                                   NkSteamRunningFn running, char *text,
                                                   size_t text_size);

#endif /* NAKAGAWA_PLAYER_STATE_H */
