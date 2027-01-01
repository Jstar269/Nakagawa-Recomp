/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_TITLE_MANIFEST_H
#define NK_TITLE_MANIFEST_H

#include "generated/nk_title_catalog.h"
#include "nk_types.h"
#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Security Limit Classification:
 * The 256 KB manifest ceiling is NOT a PSP hardware or UMD format limit.
 * LIMIT_CLASS = PRODUCT_SECURITY_POLICY
 *
 * Rationale:
 * Canonical Nakagawa title manifests define declarative title bindings (executable
 * entry, module definitions, filesystem data roots, memory stick paths). The largest
 * canonical repository manifest is ~4 KB. A 256 KB limit provides a >50x safety margin
 * for future title bindings while preventing hostile memory exhaustion and unbounded
 * JSON parsing attacks.
 */
#define NK_MANIFEST_MAX_BYTES (256 * 1024)
/* Keep equal to tools/nk_core/package_cache.py:MAX_BUILD_REPORT_JSON_BYTES. */
#define NK_BUILD_REPORT_MAX_BYTES (4 * 1024 * 1024)
/* Upper bound on an on-disc executable hashed for build identity (#2140).
 * Matches tools/nk_core/iso_inspect.py:MAX_EXECUTABLE_BYTES (512 MiB). */
#ifndef NK_TITLE_MANIFEST_MAX_EXECUTABLE_BYTES
#define NK_TITLE_MANIFEST_MAX_EXECUTABLE_BYTES (512u * 1024u * 1024u)
#endif
/* Shared by declaration selection and the independent launch check. */
#define NK_ACE_DECLARATION_MAX_BYTES (8u * 1024u * 1024u)
#define NK_MANIFEST_LIMIT_CLASS "PRODUCT_SECURITY_POLICY"
#define NK_MANIFEST_MAX_JSON_DEPTH 16
/* Highest schema emitted; v2 packages remain readable for existing installs. */
#define NK_AOT_PACKAGE_SCHEMA_VERSION 3
#define NK_AOT_CACHE_SCHEMA_VERSION 2
#define NK_AOT_COMPLETION_SCHEMA_VERSION 2
/* Keep equal to tools/nk_core/package_cache.py GENERATED_CODE_ABI_EPOCH and RUNTIME_ABI_EPOCH;
 * both follow the CpuState layout version (CPUSTATE_ABI_EPOCHS there, pinned by
 * tools/test_package_cache.py): epoch 2 = CpuState ABI v3. */
#define NK_AOT_GENERATED_CODE_ABI_EPOCH 3
#define NK_AOT_RUNTIME_ABI_EPOCH 2
#define NK_AOT_COMPLETION_MANIFEST "completion-manifest.json"

typedef enum {
    NK_RUNTIME_PACKAGE_OK = 0,
    NK_RUNTIME_PACKAGE_MISSING,
    NK_RUNTIME_PACKAGE_INCOMPATIBLE,
    NK_RUNTIME_PACKAGE_STALE,
    /* A cached check has not produced a trustworthy package result. */
    NK_RUNTIME_PACKAGE_UNKNOWN = 4
} NkRuntimePackageStatus;

typedef struct {
    char fingerprint[65];
    char symbol_map_sha256[65];
} NkEnhancementDeclarationIdentity;

typedef struct {
    char package_root[NK_MAX_PATH];
    char executable_path[NK_MAX_PATH];
    char image_path[NK_MAX_PATH];
    /* Experimental packages may carry the exact manifest used by their build.
     * Only the package validator fills these, after checking its input digest. */
    char launch_manifest_path[NK_MAX_PATH];
    char launch_manifest_sha256[65];
    bool validation_cache_hit;
    /* SHA-256 of the validated completion manifest bytes. */
    char completion_digest[65];
    char runtime_version[32];
    char runtime_build_date[9];
    /* The runtime source commit the package records (#2875): 40 lowercase hex, or empty
     * when the package predates the record or records it as unknown. origin is
     * "install-record", "git", "unknown", or empty when not recorded; reason names why
     * an unknown commit is unknown. */
    char runtime_source_commit[41];
    char runtime_source_origin[16];
    char runtime_source_reason[128];
    NkEnhancementDeclarationIdentity enhancement_declaration;
    NkEnhancementDeclarationIdentity code_hook_declaration;
    bool enhancement_explicit_symbol_map;
    /* The build report counts imports that open an ad hoc socket or a peer search
     * (coverage.ad_hoc_play_import_count). False too for a package built before the count. */
    bool ad_hoc_play;
} NkRuntimePackageInfo;

/* Read an owned title snapshot from a package that passed normal validation.
 * Rechecks the manifest bytes against the validated digest before parsing. */
bool nk_title_manifest_read_package_title(
    const NkRuntimePackageInfo *package, const char *disc_id, const char *title_id,
    NkTitleEntrySnapshot *out_title, char *error_buf, size_t error_buf_len);

/* Data-root display probe: reads only bounded package/manifest metadata. This
 * does not qualify source media or runtime artifacts and cannot authorize Play. */
bool nk_title_manifest_read_package_title_for_display(
    const char *user_data_root, const char *disc_id, const char *enhancement_package_id,
    const char *title_id, uint32_t player_abi_version, NkTitleEntrySnapshot *out_title,
    char *error_buf, size_t error_buf_len);

/* Parse and validate a manifest from a memory buffer.
 * If allow_override is false, collisions with public catalog entries are rejected.
 * If allow_override is true, collisions generate a noisy warning and are accepted.
 * The optional out_entry borrows parser overlay storage and is valid only until
 * the next manifest parse or overlay clear; callers that retain parsed titles
 * across catalog operations must copy them into an owned catalog snapshot while
 * holding nk_title_catalog_lock().
 */
bool nk_title_manifest_parse_buffer(
    const char *json_str,
    size_t json_len,
    bool allow_override,
    NkTitleEntry *out_entry,
    char *error_buf,
    size_t error_buf_len
);

/* Load and validate an external canonical title manifest JSON file, registering it
 * as an in-memory overlay in nk_title_catalog.
 *
 * Conforms strictly to the canonical manifest schema (tools/title_manifest.py schema_version 1).
 *
 * Returns true if the manifest was parsed and validated successfully.
 * On failure, returns false and fills error_buf with a descriptive message.
 */
bool nk_title_manifest_load_overlay(
    const char *manifest_path,
    char *error_buf,
    size_t error_buf_len
);

/* Load every *.json title manifest in dir as an overlay, in file-name order,
 * up to the overlay capacity. A missing dir loads nothing and is not an error.
 * Returns the number loaded; each refused or skipped file is described in
 * report (one line per file, truncated to report_len). */
int nk_title_manifest_load_overlay_dir(const char *dir, char *report, size_t report_len);

bool nk_title_manifest_load_overlay_ext(
    const char *manifest_path,
    bool allow_override,
    char *error_buf,
    size_t error_buf_len
);

/* Create a generic, user-local experimental profile for an uncatalogued PSP
 * disc. The profile is written below <user_data_root>/experimental/<DISC_ID>,
 * its embedded canonical manifest is validated by the native manifest parser,
 * and executable hashes are retained only in that user data directory.
 * Validation registers nothing: it takes no parser overlay slot and publishes
 * no catalog epoch change (#670).
 */
bool nk_title_manifest_write_experimental_profile(
    const char *iso_path,
    bool param_sfo_parsed,
    const char *disc_id,
    const char *title,
    const char *selected_executable,
    const char *user_data_root,
    char *out_profile_id,
    size_t out_profile_id_len,
    char *error_buf,
    size_t error_buf_len
);

/* Read the private experimental profile for one library identity. The embedded
 * manifest is fully validated and, when requested, returned as an owned title
 * snapshot that survives subsequent overlay reloads. Release the snapshot with
 * nk_title_catalog_snapshot_release(). Like the writer, the reader only
 * validates: registered overlays, parser overlay storage and the catalog epoch
 * are unchanged, so package validation of an experimental title cannot evict a
 * registered overlay or invalidate other cached package statuses (#670). */
bool nk_title_manifest_read_experimental_profile(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    const char *selected_executable,
    NkTitleEntrySnapshot *out_title,
    char out_executable_sha256[65],
    char *error_buf,
    size_t error_buf_len
);

/* Validate an experimental profile created before an executable was selected.
 * This accepts only the identity-bound profile form with an empty executable
 * and null executable hashes; it never treats a bound profile as a match. */
bool nk_title_manifest_read_unbound_experimental_profile(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    NkTitleEntrySnapshot *out_title,
    char *error_buf,
    size_t error_buf_len
);

/* The executable leaf ("EBOOT.BIN" or "BOOT.BIN") that an experimental
 * profile binds, returned only when the whole profile validates for that leaf.
 * A disc imported while its EBOOT.BIN was encrypted has a library entry with
 * no selected executable; a later build with a user-supplied decrypted
 * EBOOT.elf rewrites the profile to bind EBOOT.BIN, and the library entry
 * adopts it from here (#1276). */
/* Which build of its executable a user's disc holds, against the builds the
 * title's manifest records under disc.builds (#2140). The digest is the
 * SHA-256 of PSP_GAME/SYSDIR/<executable_name> as the image stores it. */
typedef enum {
    NK_BUILD_UNTRACKED = 0,   /* the title records no builds: neither confirmed nor questioned */
    NK_BUILD_SUPPORTED,
    NK_BUILD_EXPERIMENTAL,
    NK_BUILD_KNOWN_BAD,
    NK_BUILD_UNLISTED         /* the title records builds and this copy matches none */
} NkBuildStatus;

typedef struct {
    NkBuildStatus status;
    char executable[16];
    char sha256[65];      /* empty when the executable could not be read */
    bool unreadable;      /* named but not found or not read in the image */
    char label[65];       /* the matched build's label */
    char reason[201];     /* a known-bad build's reason */
    char supported[256];  /* the supported builds' labels, "; " apart */
} NkBuildIdentity;

/* False only for an unusable disc ID or argument; a title without builds is
 * NK_BUILD_UNTRACKED. iso_path or executable_name may be NULL: the build is
 * then NK_BUILD_UNLISTED when the title records any. A named executable the
 * image does not hold, or one that cannot be read, is NK_BUILD_UNLISTED with
 * `unreadable` set, and its description names the read failure. */
bool nk_title_manifest_identify_build(const char *disc_id, const char *iso_path,
                                      const char *executable_name, NkBuildIdentity *out);
/* The same answer for a screen (the game card, the library details), which may take the
 * executable's digest from the display memo (NK_SOURCE_MEDIA_DISPLAY, below) instead of
 * hashing it again. A display shortcut, not a security check: a launch calls
 * nk_title_manifest_identify_build, which always hashes. */
bool nk_title_manifest_identify_build_for_display(const char *disc_id, const char *iso_path,
                                                  const char *executable_name,
                                                  NkBuildIdentity *out);
/* A one-sentence description for the game card; empty for an untracked title. */
void nk_title_manifest_describe_build(const NkBuildIdentity *id, char *out, size_t out_size);

bool nk_title_manifest_experimental_profile_executable(
    const char *user_data_root,
    const char *disc_id,
    const char *title_id,
    char *out_leaf,
    size_t out_leaf_size
);

/* True when `id` is an enhancement package id as tools/enhancement_package.py
 * accepts it: ^[a-z0-9][a-z0-9._-]{0,63}$. Such an id is one path component
 * that cannot climb out of the packages folder. */
bool nk_title_manifest_enhancement_id_valid(const char *id);

/* Resolve a live declaration from the user's enhancements folder, then the
 * shipped enhancements folder. The filename derives from the normalized disc ID. */
bool nk_title_manifest_enhancement_declaration_path(
    const char *user_root, const char *shipped_root, const char *disc_id,
    bool code_hook, char *out, size_t out_size, bool *out_shipped);

/* Fingerprint the selected source object and, when used, its adjacent symbol map.
 * Published declarations resolve against their own site map. */
bool nk_title_manifest_enhancement_declaration_identity(
    const char *path, const char *id, const char *title_id, bool read_symbol_map,
    NkEnhancementDeclarationIdentity *out);

/* True when `variant` names an enhanced build: an enhancement package id, or
 * <timing id>+<code-hook id> (docs/ENHANCEMENT_CONTRACT.md section 9.9), two
 * different valid ids joined by the one `+` no id holds, 64 characters at most
 * in all, as `nk_cli.py build-package` names them. */
bool nk_title_manifest_enhancement_variant_valid(const char *variant);

/* The folder name of a title's package under <user_data_root>/packages:
 * <DISC_ID> for the authentic package (enhancement_package_id NULL or empty),
 * <DISC_ID>-enhanced-<id> for an enhanced build, as `nk_cli.py build-package`
 * names them. False, with `out` empty, when the disc ID is not a PSP disc ID,
 * the id fails nk_title_manifest_enhancement_variant_valid, or `out` is too
 * small. */
bool nk_title_manifest_package_dir_name(const char *disc_id,
                                        const char *enhancement_package_id,
                                        char *out, size_t out_size);

/* A saved package uses the current library's inputs, profile and disc. */
NkRuntimePackageStatus nk_title_manifest_validate_previous_package(
    const char *package_base, const char *user_data_root, const char *disc_id,
    const char *variant, const char *title_id, bool experimental, const char *executable,
    const char *version, const char *media, uint32_t abi, NkRuntimePackageInfo *info
);

/* Validate the v2 generated package at <user_data_root>/packages/<DISC_ID>, or
 * at <user_data_root>/packages/<DISC_ID>-enhanced-<id> when
 * `enhancement_package_id` names one. The package must be the variant its
 * folder names: an authentic package records no enhancement package in its
 * codegen options, and an enhanced one records this id, or for
 * <timing id>+<hook id> the timing id and the code-hook package id, and a
 * variant without a `+` records no code-hook package. An invalid id is
 * refused before any path is formed. Experimental entries use the build's
 * digest-bound title-manifest.json when present; older packages additionally
 * bind to their private profile's selected executable hash.
 * `current_disc_version` comes from the selected library ISO inspection;
 * `player_abi_version` comes from recomp.h. */
NkRuntimePackageStatus nk_title_manifest_validate_aot_package(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
);

/* Presence only. Import still validates the staged files against the disc. */
typedef enum {
    NK_INBOX_PENDING,
    NK_INBOX_UNAVAILABLE,
    NK_INBOX_EMPTY,
    NK_INBOX_NESTED,
    NK_INBOX_MISSING_IDENTITY,
    NK_INBOX_MISSING_MANIFEST,
    NK_INBOX_READY,
    /* The page's, never nk_title_manifest_inspect_inbox's: the inbox has a build, but an installed
       one with files missing is in Import's way (player_ui_inbox_answer). */
    NK_INBOX_INSTALLED_INCOMPLETE,
    /* The player's too: the build is of another play mode, or of other Ace parts, than the game's. */
    NK_INBOX_OTHER_MODE
} NkInboxCopy;

NkInboxCopy nk_title_manifest_inspect_inbox(const char *inbox, const char *disc_id);
/* The same two records, without searching subfolders, for the launch gate. */
bool nk_title_manifest_inbox_ready(const char *inbox, const char *disc_id);
/* Compare the selected mode with package.json. Only a match offers Import. */
typedef enum { NK_VARIANT_MATCH, NK_VARIANT_OTHER, NK_VARIANT_UNREADABLE } NkInboxVariant;
NkInboxVariant nk_title_manifest_inbox_variant(const char *inbox, const char *disc_id, const char *variant);
/* Names the build of `disc_id` that is in `inbox` now, by its records and the metadata of the files
 * they list: another build, or a file that was changed, has another stamp. False while a listed
 * file is missing or unreadable. */
bool nk_title_manifest_inbox_stamp(const char *inbox, const char *disc_id, char out[65]);

/* True when `root` has no installed build of the disc: no packages/<DISC> folder, or one without
 * the package.json every build has. A removal that was stopped leaves such a folder, since
 * nk_title_manifest_retire_package goes first; Import takes its place. */
bool nk_title_manifest_no_variant(const char *root, const char *disc_id, const char *variant);
bool nk_title_manifest_no_package(const char *root, const char *disc_id);
/* Before a package folder is deleted: deletes its package.json, so what a stopped deletion leaves
 * is no build. A link, a file or a folder without one is left alone. */
void nk_title_manifest_retire_package(const char *package_dir);

/* The exported file (#4212): <disc-id>.nkandroid or <disc-id>-enhanced-<variant>.nkandroid.
 * Each holds packages/<disc>/ and title-input-identities/<disc>/ uncompressed. The file is
 * hostile input. On true, both folders for `disc_id` are in `inbox` (the same layout
 * nk_title_manifest_inspect_inbox reads), a folder already there for that disc replaced. On false
 * nothing in `inbox` changed and `error` holds one plain sentence for the player. An unpacked copy
 * gets the inbox's unpack record (unpacked-packages/<DISC>.json), which says it is the app's own
 * (#4577). The archive is never trusted: format in docs/ANDROID_DEVELOPMENT.md, "The exported file".
 * `stamp` (65 bytes, may be NULL) is, on true, the nk_title_manifest_inbox_stamp of the build this
 * call unpacked, "" when it could not be read. */
#define NK_ANDROID_FILE_MAX_BYTES (2ULL * 1024ULL * 1024ULL * 1024ULL)
bool nk_title_manifest_unpack_android_file(const char *file_path, const char *disc_id,
                                           const char *inbox, char *stamp, char *error,
                                           size_t error_size);
/* Removes the inbox's .unpack folder, up to 2 GiB that a killed unpack left (#5085). Call it only
 * while no unpack or import can run: at the start, once this launcher holds the data folder's
 * single-instance lock. NULL (a host with no inbox) does nothing. */
void nk_title_manifest_clear_android_unpack(const char *inbox);

/* The page and Import check the selected version against the same declarations as Play. */
typedef const char *(*NkAndroidDeclarationCheck)(const char *root, const NkGameEntry *game,
                                                 const NkRuntimePackageInfo *info);
bool nk_title_manifest_install_android_package(
    const char *inbox, const char *root, const NkGameEntry *game, uint32_t player_abi_version,
    NkAndroidDeclarationCheck check, bool replace, char *reason, size_t reason_size);

/* Import a stock PC-built arm64 Android package for an existing library disc.
 * The inbox mirrors packages/ and title-input-identities/. Validate a private
 * staging copy against the live disc before publishing it, without replacing a
 * package already in the library, or a different identity record that a package there
 * needs; one that no installed package needs is replaced. What a stopped removal left of a
 * package (nk_title_manifest_no_package) is not one, and goes. Once the new one is in place, the
 * import record (imported-packages/<DISC>.json) names it for the title page (#4942), and the inbox
 * copy is removed when this app unpacked it there itself and it holds only the package's own
 * files (#4577). A copy a person put there stays.
 * On false `reason` is "ANDROID_IMPORT_<WHAT>: <detail>", for the details; the player's sentence
 * for each code is player_android_import_refusal_text's. */
bool nk_title_manifest_import_android_package(
    const char *inbox, const char *user_data_root, const char *disc_id,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    char *reason, size_t reason_size);

/* Replace the installed package with the inbox's (#4498): the same staging copy and check as
 * Import, and the installed package is swapped out only after that check passes. On false the
 * installed package is as it was, except where `reason` says otherwise: it could not be put back
 * and is kept in the folder the reason names (ADAPTER_REPLACE_LOST), or the new one is in place
 * but the device did not confirm the change (ADAPTER_REPLACE_UNCONFIRMED). Saves, the identity
 * record and the library are untouched. */
bool nk_title_manifest_replace_android_package(
    const char *inbox, const char *user_data_root, const char *disc_id,
    const char *title_id, bool is_experimental, const char *selected_executable,
    const char *disc_version, const char *iso_path, uint32_t player_abi_version,
    char *reason, size_t reason_size);

/* Remove from library's last step for a disc (#5902): deletes its identity record,
 * title-input-identities/<DISC>/title-input-identity.json, and the folder when that leaves it
 * empty. Nothing else is deleted, and nothing through a link. The record stays, and this is
 * true, while packages/ holds a package of the disc or can't be read. False only when the
 * record could not be looked up or deleted; calling it again is safe. */
bool nk_title_manifest_remove_unused_identity(const char *user_data_root, const char *disc_id);

/* Settles the private staging folders (.android-import-*) that an import or a replace left when the
 * app was killed (#5414). A build that a replace had set aside goes back when its game has no
 * installed package; then the folder is removed. A build that cannot be put back is kept where it
 * is. At startup, skip recovery if an import or another recovery holds the import lock. */
void nk_title_manifest_settle_android_imports(const char *user_data_root);

/* How a validation checks the source disc image against the digests its title input identity
 * records (its "source_media": the executable and the modules).
 *
 * NK_SOURCE_MEDIA_FULL hashes every recorded member of the image in full, every time. It is
 * the security check: nk_title_manifest_validate_aot_package (the launch path, prepare and the
 * pre-spawn gate) and nk_title_manifest_identify_build use it, and it never reads the memo.
 *
 * NK_SOURCE_MEDIA_DISPLAY is a display shortcut for a screen (the library list, the details,
 * the picker's status) and is NOT a security check. It may answer a member's digest from an
 * in-memory memo, never written to disk, of digests this process computed in full. A memo
 * entry is keyed by the image's path as given, its size, its last-write and change times, its
 * creation time (Windows), and its file ID (Windows: volume serial and file index) or device
 * and inode (POSIX); a digest is stored only while those are unchanged across the hash and
 * both times are at least 3 seconds old, so a write inside the file system's timestamp
 * granularity is not mistaken for no write. Metadata does not prove content: someone who
 * rewrites an image in place and restores its times (which Windows allows) gets the old
 * answer on a screen. The launch path still hashes and refuses that image, and a full check
 * whose digest differs from the memo drops that image's memo entry, so the next screen
 * re-hashes and shows the new result. */
typedef enum {
    NK_SOURCE_MEDIA_FULL = 0,
    NK_SOURCE_MEDIA_DISPLAY = 1
} NkSourceMediaCheck;

/* nk_title_manifest_validate_aot_package for a screen: the same checks, with the source
 * media checked as NK_SOURCE_MEDIA_DISPLAY. Never use its result to start a game. */
NkRuntimePackageStatus nk_title_manifest_validate_aot_package_for_display(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    NkRuntimePackageInfo *out_info,
    char *reason,
    size_t reason_size
);

typedef enum {
    NK_ANDROID_INBOX_NONE = 0, /* No installed/inbox pair to compare. */
    NK_ANDROID_INBOX_SAME,
    NK_ANDROID_INBOX_DIFFERENT, /* differs, and Import would accept it */
    NK_ANDROID_INBOX_UNKNOWN,   /* not confirmed: no offer (`doubt` says why) */
    NK_ANDROID_INBOX_ARRIVING,  /* inbox files missing, or changing while read */
    NK_ANDROID_INBOX_UNUSABLE,  /* complete and unchanged, but Import would refuse it */
    NK_ANDROID_INBOX_BLOCKED,   /* differs, but Import refuses its identity record */
    NK_ANDROID_INBOX_CANCELLED,
    NK_ANDROID_INBOX_UNREADABLE /* a folder can't be searched: nothing is known of a build */
} NkAndroidInboxComparison;

/* Why a result is UNKNOWN. READ is looked at again on every check; the others hold for
 * as long as the stamp does. */
typedef enum {
    NK_ANDROID_INBOX_DOUBT_READ = 0, /* a file it reads changed, or is there but unreadable */
    NK_ANDROID_INBOX_DOUBT_INSTALLED /* the installed build's file list is missing or invalid */
} NkAndroidInboxDoubt;

typedef struct {
    NkAndroidInboxComparison result;
    NkAndroidInboxDoubt doubt; /* for UNKNOWN */
    bool installed_plays; /* the installed package passed the launch validator */
    bool library_shared;  /* the player's: the library file holds another image of the disc */
    /* DIFFERENT or UNUSABLE, with an installed package that plays: the inbox copy is the one
       Import last installed (its import record, imported-packages/<DISC>.json), so it is not
       needed: the installed build has replaced it since (#4942), or this version of the app
       refuses the copy and not the installed build (#5423). Never a copy of the build that is
       installed now. */
    bool inbox_imported;
    bool just_added; /* the player's: this answers the file the user just chose (#5532) */
    bool other_mode; /* the player's: the inbox copy is of another variant, so nothing was compared */
    bool stamp_ok;
    char stamp[65];       /* file metadata of both trees and the disc image */
} NkAndroidInboxReport;

/* Read-only package comparison, not approval to import or launch. The inbox
 * package goes through Import's own acceptance check (package_import_check), read
 * as Import's staging copy of it (only the files its completion record lists). A
 * `previous` report with the same stamp is reused, as the validation cache does, but
 * only after every file the decision reads opens again; otherwise `rechecking` (may be
 * NULL) is called before anything is validated, and a result is given only if every
 * input still has its first stamp afterwards. `cancel` stops a package hash within one
 * 32 KiB read (source-media hashing reads 1 MiB). Both callbacks get `cancel_user`.
 * The player's rule for offering Replace and play is at player_android_package_recheck. */
NkAndroidInboxComparison nk_title_manifest_compare_android_package(
    const char *inbox, const char *root, const NkGameEntry *game, uint32_t player_abi_version,
    NkAndroidDeclarationCheck check_declaration,
    bool (*cancel)(void *user), void (*rechecking)(void *user), void *cancel_user,
    const NkAndroidInboxReport *previous, NkAndroidInboxReport *out);

/* The source-media step of validation on its own: true when the image at iso_path holds the
 * executable and every module that the title input identity record (JSON text, an object
 * with a "source_media" object) names, with the recorded SHA-256 digests. False with the
 * reason in `error` (the sentence validation reports). Each member is hashed at most once per
 * call, even when the record names it twice. */
bool nk_title_manifest_check_source_media(const char *iso_path, const char *identity_json,
                                          size_t identity_length, NkSourceMediaCheck check,
                                          char *error, size_t error_size);

/* The number of disc image members this process has hashed in full: a diagnostic, and what
 * the tests count to see which checks read the image. */
uint64_t nk_title_manifest_source_media_hash_count(void);

/* Validation hashes the package's files, which takes seconds for a large
 * package. A host that is shutting down can stop it early: once `cancelled`
 * returns true, the file being hashed is abandoned between reads (32 KiB for a
 * package file, 1 MiB for a disc image member) and
 * the validation fails with NK_RUNTIME_PACKAGE_UNKNOWN and the reason
 * "Package validation was cancelled.".
 * The check must be safe to call from any thread. Install it before any
 * validation starts; NULL (the default) never cancels. */
typedef bool (*NkTitleManifestCancelFn)(void *user);
void nk_title_manifest_set_cancel_check(NkTitleManifestCancelFn cancelled, void *user);
/* The same for what the calling thread reads, beside that check: a worker's own Cancel. A
 * worker sets it before it reads and sets NULL again after. */
void nk_title_manifest_set_thread_cancel_check(NkTitleManifestCancelFn cancelled, void *user);
/* Whether that check stops the calling thread's work now, for what a worker reads or writes itself. */
bool nk_title_manifest_thread_cancelled(void);

/* Build a metadata identity for package status caches. It covers package.json,
 * build-report.json, the declared executable, every artifact in the completion
 * manifest, and the experimental profile identity when applicable. Missing
 * files are part of the identity too. `enhancement_package_id` selects the
 * package folder as nk_title_manifest_validate_aot_package does. */
bool nk_title_manifest_aot_package_cache_identity(
    const char *user_data_root,
    const char *disc_id,
    const char *enhancement_package_id,
    const char *title_id,
    bool is_experimental,
    const char *selected_executable,
    const char *current_disc_version,
    const char *source_iso_path,
    uint32_t player_abi_version,
    char out_identity[65]
);

/* The Nakagawa a package was built by (the player
 * suggests a rebuild for a package an older Nakagawa built, and still launches
 * it). Every package build since v0.0.1 records these four values in its cache
 * key, and they are the parts of that key that come from Nakagawa itself rather
 * than from the disc, the compiler or the build options:
 *
 *   runtime_source_digest  cache.key.native.components: the runtime, core and
 *                          player C sources, the Makefile and assets/vfpu
 *                          (tools/nk_core/package_cache.py source_tree_digest)
 *   analyzer_sha256        cache.key.aot.components: tools/analyze.py and the other project files
 *                          that decide the generated code (package_cache.ANALYZER_SOURCES)
 *   codegen_sha256         cache.key.aot.components: tools/codegen.py
 *   planner_sha256         cache.codegen_options: tools/title_codegen_plan.py
 *
 * A package whose values differ from the ones the player's own source tree
 * gives was built by a different Nakagawa: rebuilding it compiles this
 * version's runtime and, when the translator changed, regenerates its C. No
 * release bumps anything by hand; any change to those files moves the identity.
 * The package format, the ABI epochs and the validator are untouched, so such a
 * package still validates and launches. Each value is 64 lowercase hex digits. */
typedef struct {
    char runtime_source_digest[65];
    char analyzer_sha256[65];
    char codegen_sha256[65];
    char planner_sha256[65];
} NkPackageBuildIdentity;

/* The identity a build from the source tree at `source_root` (the folder that
 * holds tools/nk_cli.py's tools/ folder: a checkout, or a release's source/)
 * records. Hashes about 20 MB, so it belongs on a worker thread; the cancel
 * check stops it like a package validation. False when a tool file is missing
 * or a file cannot be read. */
bool nk_title_manifest_source_build_identity(const char *source_root,
                                             NkPackageBuildIdentity *out);

/* The identity recorded by one package of a game: the authentic one at
 * <user_data_root>/packages/<DISC_ID> when `enhancement_package_id` is NULL or
 * empty, else the variant's own folder (nk_title_manifest_package_dir_name).
 * Each package of a game is built on its own, so each records its own identity.
 * Reads package.json only (no validation, no hashing), so a library-wide scan
 * stays cheap. False when there is no package or it does not record all four
 * values: such a package is not judged here, and the validator says what is
 * wrong with it. */
bool nk_title_manifest_aot_package_build_identity(const char *user_data_root,
                                                  const char *disc_id,
                                                  const char *enhancement_package_id,
                                                  NkPackageBuildIdentity *out);

/* Whether one package of a game (as above) was built from the disc image at iso_path: *matches
 * is true when the image holds the executable and modules the package records. False when there
 * is no package or it records no source media. Reads the whole executable and modules afresh, so
 * never on the thread that draws; a cancelled read is no match. */
bool nk_title_manifest_aot_package_source_disc(const char *user_data_root, const char *disc_id,
                                               const char *enhancement_package_id,
                                               const char *iso_path, bool *matches);

/* Whether that package records the disc it was built from, so that an image can be checked
 * against it. Reads package.json, no image. */
bool nk_title_manifest_aot_package_records_disc(const char *user_data_root, const char *disc_id,
                                                const char *enhancement_package_id);

bool nk_package_build_identity_equal(const NkPackageBuildIdentity *a,
                                     const NkPackageBuildIdentity *b);

/* White-box seams for the package-validation cache epoch contract (#670).
 * Declared and defined only when the test build defines
 * NK_TITLE_MANIFEST_TEST_SEAMS, the same shape as SR_CD_TEST_HOOKS and
 * SR_PROFILER_SELFTEST; production builds do not carry them. A native
 * regression installs a checkpoint to land a catalog clear/reload
 * deterministically at the cache publication point, and reads the published
 * entry back so it can assert that the epoch stamped on the entry is the epoch
 * its identity digest was computed under. */
#if defined(NK_TITLE_MANIFEST_TEST_SEAMS)
typedef void (*NkPackageValidationCheckpointFn)(void *ctx);
void nk_title_manifest_test_set_validation_checkpoint(
    NkPackageValidationCheckpointFn checkpoint, void *ctx);
/* Fail the nth folder or file creation, write or move of nk_title_manifest_unpack_android_file
   (0 turns it off). */
void nk_title_manifest_test_fail_android_file_step(unsigned step);
/* Folders for which this returns false are as unusable as one another user owns (#5535). */
extern bool (*nk_title_manifest_test_folder_usable)(const char *path);
/* Folders for which this returns true can't be searched for the inbox comparison (#5902). */
extern bool (*nk_title_manifest_test_folder_denied)(const char *folder);
/* Fail the steps of nk_title_manifest_replace_android_package's swap whose bits are set: 1 the
   installed package's move aside, 2 the new one's move into place, 4 the old one's move back
   after that fails, 8 the packages folder's sync after both moves, 16 the deletion of the staging
   folder, there and at the next start, as if the app stopped right before it (0 turns it off). */
void nk_title_manifest_test_fail_android_replace_steps(unsigned steps);
/* Stands in for the free space Import reads before it copies (NULL: the real one). */
extern bool (*nk_title_manifest_test_available_bytes)(const char *path, uint64_t *available);
/* Fail the writes of Import's staging copy with this errno (0 turns it off). */
extern int nk_title_manifest_test_import_write_error;
/* Runs before each read of a disc image member that is hashed, on the thread that reads. */
extern void (*nk_title_manifest_test_media_read)(void);
/* Advance only the display memo's clock, leaving the file identity intact. */
extern unsigned nk_title_manifest_test_media_age_seconds;
/* Runs where the inbox comparison has its result and is about to read every input's
   stamp again before giving it, and where Import has found a record in the library and is
   about to look again whether it may replace it. */
void nk_title_manifest_test_set_android_inbox_checkpoint(
    NkPackageValidationCheckpointFn checkpoint, void *ctx);
/* Runs once Import has moved the inbox copy it is about to remove into `stage`. */
extern void (*nk_title_manifest_test_inbox_copy_moved)(const char *stage);
/* Runs where a start takes away the identity folder such a removal left in the inbox: step 1 before
   its file is deleted, 2 before the folder is. True stops there, as a killed app would. */
extern bool (*nk_title_manifest_test_inbox_copy_finish)(const char *folder, int step);
/* How many files package_hash_file has hashed in this process. */
size_t nk_title_manifest_test_hashed_files(void);
/* The opens ahead of the source digest (#4820): the threads to open on (0: as many as it chooses,
   1: no opens ahead), and what runs just before and after each open, on the opening thread. */
void nk_title_manifest_test_source_opens(size_t threads, void (*hook)(bool entering));
bool nk_title_manifest_test_package_cache_entry(uint64_t *out_catalog_epoch,
                                                char out_status_identity[65]);
bool nk_title_manifest_test_source_iso_path_valid(const char *path);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NK_TITLE_MANIFEST_H */
