/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_ISO_H
#define NK_ISO_H

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#include "nk_shared_helpers.h"
/* NkResult: the shared reader returns it, so the runtime's build (NK_ISO_NO_PLAYER_EXTRAS)
 * needs it too. nk_types.h includes only standard headers. */
#include "nk_types.h"

#ifndef NK_ISO_NO_PLAYER_EXTRAS
#include "generated/nk_title_catalog.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Physical primary-volume reader used by inspection and staging. Runtime
 * names and logical multi-extent tokens belong to the iso.h interface. */
typedef struct NkIsoReader NkIsoReader;

typedef struct {
    char name[256];
    uint32_t lba;
    uint32_t size;
    bool is_directory;
    bool multi_extent;
} NkIsoDirEntry;

/* PSP guest-module source roots are traversed recursively with this shared
 * bound. Depth is measured below SYSDIR/USRDIR; depth 4 includes the observed
 * USRDIR/DATA/MODULE/MODULE layout (depth 3). */
#define NK_ISO_MODULE_TREE_MAX_DEPTH 4u
#define NK_ISO_MODULE_TREE_MAX_DIRECTORIES 1024u
#ifndef NK_ISO_MODULE_TREE_MAX_PATH_BYTES
#define NK_ISO_MODULE_TREE_MAX_PATH_BYTES 1200u
#endif

typedef enum {
    NK_ISO_MODULE_WALK_OK = 0,
    NK_ISO_MODULE_WALK_INVALID_ARGUMENT,
    NK_ISO_MODULE_WALK_DIRECTORY_LIMIT,
    NK_ISO_MODULE_WALK_PATH_LIMIT,
    NK_ISO_MODULE_WALK_INVALID_TREE,
    NK_ISO_MODULE_WALK_CALLBACK_STOPPED
} NkIsoModuleWalkStatus;

typedef bool (*NkIsoModuleWalkCallback)(const char *member_path,
                                        const NkIsoDirEntry *entry,
                                        void *userdata);

/* Open an ISO image for reading. Returns NULL on failure, and without opening anything
 * when iso_path names a Windows device rather than a file (nk_shared_path_is_device: \\.\,
 * \??\, a reserved name such as NUL or COM1). Every reader of a disc image below refuses
 * such a path before opening it; nk_iso_inspect names it DISC_PATH_IS_DEVICE. */
NkIsoReader *nk_iso_reader_open(const char *iso_path);

#ifndef NK_ISO_NO_PLAYER_EXTRAS
/* Borrow a block reader for lookup and read until close. */
typedef bool (*NkIsoReadAt)(void *context, uint64_t offset, void *dst, uint32_t size);
NkIsoReader *nk_iso_reader_open_blocks(NkIsoReadAt read_at, void *context, uint64_t size);

/* Only these IDs are library keys without reading the main program. */
bool nk_disc_id_keyed_as_is(const char *id);
#define NK_ISO_MAX_SFO_BYTES (64u * 1024u)
#endif

/* Close an open ISO reader. */
void nk_iso_reader_close(NkIsoReader *reader);

/* Resolve a path (e.g. "PSP_GAME/PARAM.SFO") to its extent LBA and size.
 * If out_is_dir is non-NULL, sets whether it is a directory.
 * Returns 0 on success, -1 if not found or if the path is longer than the
 * reader resolves (it is refused, never shortened).
 */
int nk_iso_reader_lookup(NkIsoReader *reader, const char *path, uint32_t *out_lba, uint32_t *out_size, bool *out_is_dir);

/* Read bytes from extent at lba + offset into dst.
 * Returns bytes read, or -1 on error.
 */
int nk_iso_reader_read(NkIsoReader *reader, uint32_t lba, uint64_t offset, void *dst, uint32_t bytes);

/* Return the directory entry at 0-based index in directory at dir_path.
 * Returns 1 on success, 0 on end of directory, -1 on invalid / not a directory,
 * including a record up to `index` whose both-endian fields disagree or whose
 * extent leaves the image.
 */
int nk_iso_reader_list(NkIsoReader *reader, const char *dir_path, uint32_t index, NkIsoDirEntry *out_entry);

/* Visit files recursively below PSP_GAME/SYSDIR and PSP_GAME/USRDIR. The
 * walk skips KMODULE subtrees, bounds depth and directory count, and reports
 * each member's complete ISO path. It reads each directory it visits once. A
 * directory it would enter whose extent starts where the one being walked
 * does, or one above it up to the disc root, is a cycle and
 * NK_ISO_MODULE_WALK_INVALID_TREE; at the depth bound no directory is entered,
 * so none is compared. A callback returning false stops the walk. */
NkIsoModuleWalkStatus nk_iso_reader_walk_module_tree(
    NkIsoReader *reader, NkIsoModuleWalkCallback callback, void *userdata);

/* Return volume ID of reader */
const char *nk_iso_reader_volume_id(const NkIsoReader *reader);

/* Return total file size in bytes */
uint64_t nk_iso_reader_file_size(const NkIsoReader *reader);

/* The bytes of directory extents this reader has read since it was opened, for
 * tests: what a lookup, a listing or a walk cost. */
uint64_t nk_iso_reader_directory_bytes_read(const NkIsoReader *reader);

/* Read exactly `bytes` bytes at `offset` from the start of one image (a file or
 * an ISO extent). Returns false when the range is not fully readable. */
typedef bool (*NkElfImageRead)(void *context, uint64_t offset, void *dst,
                               uint32_t bytes);

/* The PSP ELF32/MIPS image layout rule (the shared definition; the Python mirror is
 * tools/nk_core/iso_inspect.py _elf32_mips_layout_violation). `module` selects the
 * guest-module entry rule (a PSP PRX needs a code segment, not an e_entry). Returns
 * NULL when the image is usable, or the name of the first rule it breaks. */
const char *nk_elf32_mips_layout_violation(NkElfImageRead read, void *context,
                                           uint64_t image_size, bool module);
const char *nk_iso_elf32_mips_layout_violation(NkIsoReader *reader, uint32_t lba,
                                               uint32_t size, bool module);
bool nk_iso_elf32_mips_layout_usable(NkIsoReader *reader, uint32_t lba,
                                     uint32_t size, bool module);

typedef enum {
    NK_ISO_EXEC_UNKNOWN = 0,
    NK_ISO_EXEC_MIPS_ELF32,
    NK_ISO_EXEC_PSP_ENCRYPTED,
    NK_ISO_EXEC_SCE_WRAPPER,
    NK_ISO_EXEC_EMPTY_OR_ZERO,
    NK_ISO_EXEC_PBP
} NkIsoExecutableKind;

typedef enum {
    NK_ISO_EXEC_SELECTION_NONE = 0,
    NK_ISO_EXEC_SELECTION_EBOOT,
    NK_ISO_EXEC_SELECTION_BOOT
} NkIsoExecutableSelection;

typedef struct {
    NkIsoExecutableKind kind;
    uint32_t size_bytes;
    bool present;
} NkIsoExecutableCandidate;

typedef struct {
    NkIsoExecutableCandidate eboot;
    NkIsoExecutableCandidate boot;
    NkIsoExecutableSelection selected;
    char selected_path[16];
    bool boot_fallback;
} NkIsoExecutableReport;

typedef struct {
    char disc_id[NK_MAX_DISC_ID_LEN];
    char title_name[NK_MAX_TITLE_LEN];
    char disc_version[16];
    uint32_t disc_number; /* Only for a two-disc set. */
    char volume_id[33];
    int64_t file_size_bytes;
    bool is_supported;
    bool param_sfo_parsed;
    NkIsoExecutableReport executables;
    char matched_title_id[65];
    NkGameSupportStatus status;
    char error_message[256];
    /* Named format boundary (for example "PBP_PACKAGE_UNSUPPORTED") set beside
       error_message when the input was identified as a file kind Nakagawa
       cannot use. Empty for ordinary ISO errors, where the text is the result. */
    char boundary_code[48];
    /* The image's root holds a PSP_GAME folder record. A valid ISO9660 image
       without one is a disc image of something other than a PSP game. */
    bool has_psp_game_folder;
    /* The DISC_ID exactly as PARAM.SFO carries it (1 to 31 printable ASCII
       characters), kept for display and diagnostics. */
    char sfo_disc_id[NK_MAX_DISC_ID_LEN];
    /* A disc whose own ID is not a retail ID (a beta, a prototype, an SDK
       placeholder): disc_id is then the key nk_non_retail_disc_key derived from
       identity_sha256, the digest of its PARAM.SFO and main executable (and of
       BOOT.BIN when it boots BOOT.BIN beside an empty or zero-filled EBOOT.BIN). */
    bool non_retail;
    char identity_sha256[65];
    /* Which key disc_id is: 0 for the disc's own ID (a retail or test ID), 1 for the
       v1 content key (PARAM.SFO and EBOOT.BIN), 2 for the v2 content key of a disc
       that boots BOOT.BIN beside an empty or zero-filled EBOOT.BIN. */
    uint32_t disc_key_version;
    /* For a v2-keyed disc, its v1 key and digest: the key a library entry made
       before v2 existed holds, which that entry keeps (nk_iso_library_key_match).
       Empty for every other disc. */
    char legacy_disc_id[NK_MAX_DISC_ID_LEN];
    char legacy_identity_sha256[65];
} NkIsoMetadata;

/* Candidate ID for an EXDATA folder. Before mounting, match the marker too when present. */
const char *nk_iso_hd_candidate(const char *id, const char **marker);

/* Parse an in-memory PARAM.SFO buffer and extract metadata.
 * Returns true if valid, false if malformed or duplicate conflict.
 */
bool nk_iso_parse_sfo_buffer(const uint8_t *sfo, size_t sfo_size, NkIsoMetadata *meta);

#ifndef NK_ISO_NO_PLAYER_EXTRAS

/* How a disc image's key relates to a library entry's (docs/YOUR_OWN_GAMES.md,
 * "Discs that aren't retail"; key_match_for_library_entry in
 * tools/nk_core/iso_inspect.py). An entry records the version of its key
 * (NkGameEntry.disc_key_version; 0 for an entry written before versions were
 * recorded, read as 1): an entry of version 2 is this image's only under its v2
 * key, and an entry of version 0 or 1 only under its v1 key, which for a v2-keyed
 * image is legacy_key (NK_ISO_KEY_MATCH_LEGACY). The two kinds never stand for
 * each other. */
typedef enum {
    NK_ISO_KEY_NO_MATCH = 0,
    NK_ISO_KEY_MATCH = 1,
    NK_ISO_KEY_MATCH_LEGACY = 2
} NkIsoKeyMatch;

NkIsoKeyMatch nk_iso_library_key_match(const char *image_key, uint32_t image_key_version,
                                       const char *legacy_key, const char *entry_key,
                                       uint32_t entry_key_version);

/* The title catalog's entry for disc_id, the search nk_iso_inspect makes: true
 * when one is found, with its ID and display name copied out (each emptied when
 * none is). */
bool nk_iso_catalog_match(const char *disc_id, char *out_title_id, size_t out_title_id_size,
                          char *out_display_name, size_t out_display_name_size);

/* The title of an image re-keyed from image_key to key: a name nk_iso_inspect
 * made from image_key because PARAM.SFO has no TITLE ("PSP Title (<image_key>)")
 * is made again, from the catalog's display name for key when catalog_name is
 * not empty, else from key; any other title is kept (keyed_as_legacy in
 * tools/nk_core/iso_inspect.py makes the same name from key). */
void nk_iso_title_for_key(char *title, size_t title_size, const char *image_key,
                          const char *key, const char *catalog_name);

/* The key a disc image is added under, given the library's entries: an entry
 * that holds the image's own key first; else a v2-keyed image whose v1 key
 * (legacy_key) an entry made before v2 holds keeps that v1 key, so adding the
 * same disc again finds its entry rather than adding a second one; else the
 * image's own key. Writes the key to out_key and returns its version
 * (NkGameEntry.disc_key_version). Nothing in the library changes. A caller that
 * gets the v1 key searches the title catalog again under it
 * (nk_iso_catalog_match), as nk_iso_inspect searched it under the v2 key. */
uint32_t nk_iso_library_key_for_image(const NkGameEntry *entries, int count,
                                      const char *image_key, uint32_t image_key_version,
                                      const char *legacy_key, char *out_key,
                                      size_t out_key_size);

/* SHA-256 (NkSha256, nk_sha256_*), used by the disc identity below and the package and
 * profile identities in nk_title_manifest.c, is declared in nk_shared_helpers.h. */

/* Library keys of non-retail discs start with this letter. Retail disc IDs
 * start with U or N and the project's synthetic IDs with TEST, so a key that
 * starts with it was always derived from a disc's contents, and the player
 * labels the disc "Beta / unofficial". The rule and the derivation are
 * disc_id_library_key and non_retail_disc_key in tools/nk_core/iso_inspect.py;
 * the two tiers give every disc the same key. */
#define NK_NON_RETAIL_KEY_PREFIX 'X'

/* Writes the nine-character key of a non-retail disc for its identity digest:
 * the prefix, then the first eight digest bytes (big-endian) modulo
 * 26^3 * 10^5 as three letters and five digits. */
void nk_non_retail_disc_key(const uint8_t digest[32], char out_key[10]);

/* True for a library key nk_non_retail_disc_key made. */
bool nk_disc_id_is_non_retail_key(const char *disc_id);

/* Inspect a raw PSP ISO9660 disc image directly.
 * Parses PVD, locates PSP_GAME/PARAM.SFO, extracts metadata,
 * and matches against the generated native title catalog.
 * A path that names a Windows device is NK_ERROR_INVALID_ISO with boundary_code
 * DISC_PATH_IS_DEVICE, before the path is looked up or opened.
 */
NkResult nk_iso_inspect(const char *iso_path, NkIsoMetadata *out_meta);

/* Classify PSP_GAME/SYSDIR/EBOOT.BIN and BOOT.BIN using bounded reads from
 * the ISO. A validated plaintext MIPS ELF32 is selected for analysis; BOOT.BIN
 * is selected only when EBOOT.BIN is encrypted or zero-filled and BOOT.BIN is
 * plaintext ELF. */
NkResult nk_iso_classify_executables(const char *iso_path,
                                     NkIsoExecutableReport *out_report);

/* Extract a file from an ISO9660 disc image to the host filesystem.
 * disc_rel_path: path inside ISO (e.g. "PSP_GAME/PARAM.SFO" or "PSP_GAME/ICON0.PNG")
 * host_dest_path: destination file path on host
 * The path resolves as nk_iso_reader_lookup resolves it. A path that names a
 * directory, or that is not on the disc, is NK_ERROR_FILE_NOT_FOUND; a damaged
 * image or directory is NK_ERROR_INVALID_ISO; a path refused before the disc is
 * read (too long, or a ".." component) is NK_ERROR_GENERIC. An iso_path that
 * names a Windows device is NK_ERROR_INVALID_ISO, before it is opened. A
 * zero-length file is extracted as an empty file. A read, write or close failure
 * is NK_ERROR_IO and leaves no file at host_dest_path.
 */
NkResult nk_iso_extract_file(const char *iso_path, const char *disc_rel_path, const char *host_dest_path);

/* Progress callback used by the first-time setup staging route. The callback
 * is invoked while a selected file is copied and once more after that file is
 * closed successfully. It is also invoked, under the path of the file that is
 * kept, while a later member of its directory that shares its host name is
 * compared with it; on the first pass that is before anything is written, with
 * the totals counted so far. Returning false aborts the walk with
 * NK_ERROR_CANCELLED.
 * `bytes_complete` and `bytes_total` are cumulative across the selected
 * EBOOT.BIN and the configured loose-content roots found in the ISO. */
typedef bool (*NkIsoProgressCallback)(const char *relative_path,
                                      uint64_t bytes_complete,
                                      uint64_t bytes_total,
                                      size_t files_complete,
                                      size_t total_files,
                                      void *userdata);

/* Extract EBOOT.BIN and any configured loose-content roots found below
 * PSP_GAME/USRDIR into a caller-owned staging root. Each root is a validated
 * relative path and is also the destination path below host_root. The ISO is
 * walked from its own directory records; no host-side directory listing or
 * external extractor is involved. An iso_path that names a Windows device is
 * NK_ERROR_INVALID_ISO, before it is opened. Staging never replaces an
 * earlier member's file. A member whose name is not plain ASCII is stored
 * under an ASCII name made from the disc's bytes (sr_vfs_host_name_from_disc
 * in src/rt/asset_index.h), and that name is the one the progress callback
 * gets. A member that aliases an existing host file, whose stored name is
 * longer than a host file name, or that matches an adjacent XB archive's
 * "<archive>.d" output folder (nk_xb_is_archive_name) is refused by name
 * with NK_ERROR_INVALID_ISO. So is a top-level staged entry, a member under
 * the "." root or a root's first component, that is stored as EBOOT.BIN or
 * EXTRACTED, setup's own folder ([STAGE_RESERVED_NAME]). */
NkResult nk_iso_extract_game(const char *iso_path, const char *host_root,
                             const char *const *loose_content_roots,
                             size_t loose_content_root_count,
                             NkIsoProgressCallback progress, void *userdata);
#endif

#ifdef __cplusplus
}
#endif

#endif /* NK_ISO_H */
