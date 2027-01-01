/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_TYPES_H
#define NK_TYPES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NK_MAX_PATH 512
#define NK_MAX_TITLE_LEN 128
#define NK_MAX_DISC_ID_LEN 32
/* The most titles one library holds: the same record limit as the Python
   tools (MAX_LIBRARY_GAMES in tools/nk_core/library.py), so a library the
   tools write always loads in the player. A library of this size is too large
   for a stack frame; keep NkLibrary and PlayerApp in static or heap storage. */
#define NK_MAX_GAMES 4096
#define NK_MAX_EXECUTABLE_PATH (255u + 1u) /* Python boot-name limit plus NUL */
#define NK_MAX_SELECTED_EXECUTABLE_PATH 16
/* An enhancement package id (at most 64 characters, see
   nk_title_manifest_enhancement_id_valid) plus NUL. */
#define NK_MAX_ENHANCEMENT_PACKAGE_ID (64u + 1u)
/* The longest title id, a manifest's $.id (^[a-z0-9][a-z0-9._-]{0,62}$ in
   assets/title_manifest.schema.json): every player and launch buffer that
   holds one is NK_TITLE_ID_MAX_CHARS + 1 bytes, so an id the manifest parsers
   accept always fits. */
#define NK_TITLE_ID_MAX_CHARS 63u

typedef enum {
    NK_OK = 0,
    NK_ERROR_GENERIC = -1,
    NK_ERROR_FILE_NOT_FOUND = -2,
    NK_ERROR_INVALID_ISO = -3,
    NK_ERROR_UNSUPPORTED_TITLE = -4,
    NK_ERROR_IO = -5,
    NK_ERROR_OUT_OF_MEMORY = -6,
    NK_ERROR_PROCESS_SPAWN = -7,
    NK_ERROR_PERMISSION = -8,
    NK_ERROR_CANCELLED = -9,
    NK_ERROR_ALREADY_EXISTS = -10,
    NK_ERROR_INVALID_XB = -11,
    NK_ERROR_INVALID_EXECUTABLE = -12,
    /* A host path the work needs is longer than the OS file APIs accept
       (nk_platform_path_exceeds_limit); the input itself is fine. */
    NK_ERROR_PATH_TOO_LONG = -13,
    /* A per-user file carries a schema_version newer than this build reads: a
       later player wrote it. It is left exactly as it is (nk_user_data_schema.h). */
    NK_ERROR_NEWER_SCHEMA = -14,
    /* A disc ID alone names more than one library record (a retail disc and a
       modified copy of it share the ID): the caller names the image's content
       hash instead (nk_library.h). Nothing was changed. */
    NK_ERROR_AMBIGUOUS = -15,
    /* The launcher refused the Memory Stick location before probing for write access. */
    NK_ERROR_MEMSTICK_ROOT_REFUSED = -16
} NkResult;

typedef enum {
    NK_STATUS_UNIDENTIFIED = 0,
    NK_STATUS_IDENTIFIED,
    NK_STATUS_SUPPORTED_PREPARATION,
    NK_STATUS_PREPARED,
    NK_STATUS_BOOTS,
    NK_STATUS_PLAYABLE,
    NK_STATUS_VERIFIED
} NkGameSupportStatus;

/* A run on this device and the last version that showed a frame and exited cleanly. */
typedef struct {
    char sha1[41];
    char date[11];
    char version[32];
    char outcome[16];
    char stop[96];
    char ran_version[32];
    char ran_date[11];
} NkDeviceTest;

typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char title_name[NK_MAX_TITLE_LEN];
    char disc_version[16];
    uint32_t disc_number; /* 1 or 2 for a two-disc set, otherwise zero */
    char iso_path[NK_MAX_PATH];
    /* A compressed disc image (.cso, .zso, .chd) the user added. iso_path is
       then the plain .iso it was expanded into (nk_disc_expand.h), which every
       later step reads; this path is only shown to the user. Empty for a disc
       added as an .iso. */
    char source_image_path[NK_MAX_PATH];
    char document_name[256]; /* Android's display name. Never used to open or remove a file. */
    /* The whole image's hashes (nk_disc_verify.h; of the expansion for a
       compressed image), lowercase hex, empty when it was never hashed. With
       disc_id they key the library: a fan translation and its retail disc
       share a disc ID and stay two records (nk_library.h). */
    char content_sha1[41];
    char content_crc32[9];
    char disc_stamp[65]; /* file identity and change times at verification, or empty */
    /* Which key disc_id is (NkIsoMetadata.disc_key_version): 1 or 2 for a content
       key, 0 for a disc's own ID or an entry written before versions were recorded.
       An entry keeps the key it was made with (nk_iso_library_key_match). */
    uint32_t disc_key_version;
    /* How the image compares with the Redump list it was checked against (the
       user's import, else the list bundled with Nakagawa): an NkDiscTier
       (nk_disc_verify.h), 0 when it was not checked. */
    uint32_t disc_verification;
    char prepared_root[NK_MAX_PATH];
    char title_id[NK_TITLE_ID_MAX_CHARS + 1u];
    uint64_t iso_size_bytes;
    NkGameSupportStatus status;
    bool needs_disc_setup; /* Collection preview. iso_path still names the original file. */
    bool is_experimental;
    bool learn_from_play;
    uint32_t executable_eboot_kind;
    uint32_t executable_boot_kind;
    uint32_t executable_selection;
    bool executable_boot_fallback;
    /* Original executable filename as loaded by the PSP, separate from the
       normalized executable selected for analysis/package identity. */
    char boot_executable[NK_MAX_EXECUTABLE_PATH];
    char selected_executable[NK_MAX_SELECTED_EXECUTABLE_PATH];
    bool is_prepared;
    /* Disc payload staging is deliberately separate from runtime readiness.
       A staged title has its EBOOT/XB data in prepared_root, but may still
       need a locally built recompiled runtime or module preparation before
       PLAY NOW can succeed. */
    bool assets_staged;
    uint32_t extracted_asset_count;
    uint32_t extracted_audio_count;
    uint32_t extracted_visual_count;
    uint32_t extracted_layout_count;
    char last_played[32];
    NkDeviceTest device_test;
    /* Player session only, like the package selection below. Never written to library.json. */
    char last_startup_stop[96];
    /* A bundled demo or UI fixture, shown as SAMPLE. It exists only in memory:
       nk_library_save never writes it, so it cannot reach the user's library.json. */
    bool is_sample;
    /* A catalog-discovered showcase package owns its compiled inputs and does
       not bind package validity to the companion synthetic ISO identity. */
    bool is_showcase_package;
    /* The package this entry validates and launches: empty for the authentic
       package, packages/<disc_id>; an enhancement package id for the enhanced
       build, packages/<disc_id>-enhanced-<id> (docs/ENHANCEMENT_CONTRACT.md
       section 9). The player sets it from its per-title setting; the library
       file never stores it. A build of a timing package with a code-hook
       package is named <timing id>+<hook id> (section 9.9). */
    char enhancement_package_id[NK_MAX_ENHANCEMENT_PACKAGE_ID];
    /* The enhanced build carries only a code-hook package, no timing package
       (Wider culling with the 60 FPS game logic off, section 11.3.6): its launch
       exports SR_EXPERIMENTAL_60HZ=0 and its build passes --ace-cull alone.
       The library file never stores it. */
    bool enhancement_hook_only;
} NkGameEntry;

#ifdef __cplusplus
}
#endif

#endif /* NK_TYPES_H */
