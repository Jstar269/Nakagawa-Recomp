// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2025-2026 the psp-recomp authors
// Copyright (C) 2026 the Nakagawa Recomp authors
// Derived from sal063/PSP-recompilation-project (GPL-2.0-or-later)
// Modified by Nakagawa Recomp contributors, 2026-08-10.
// See NOTICE.md for upstream lineage and modification provenance.

#ifndef PSP_RECOMP_ISO_H
#define PSP_RECOMP_ISO_H

#include <stddef.h>
#include <stdint.h>

int iso_init(void);
/* Resolve a guest path to a physical LBA or opaque multi-extent token and
 * total byte size. Tokens last until the image changes. Returns 0 on success,
 * ISO_LOOKUP_ABSENT when the disc has no such file (so when this run has no disc, or
 * the name is another device's), and ISO_LOOKUP_FAILED when that can't be told: the
 * image can't be opened, or a folder or an entry on the way can't be read. */
#define ISO_LOOKUP_ABSENT (-1)
#define ISO_LOOKUP_FAILED (-2)
int iso_lookup(const char *guest_path, uint32_t *out_lba, uint32_t *out_size);
/* 1 when the path names a folder on the disc, also with a slash at the end, or the root
 * ("disc0:/"); 0 for a file or a name that is not there. The folder's entries are not read. */
int iso_is_folder(const char *guest_path);
/* Write the one spelling of a raw sector extent ("disc0:/sce_lbn0x<LBN>_size0x<SIZE>", lower
 * case, no leading zeros) that a disc path names. Returns 1, or 0 for any other path. */
int iso_sector_extent_path(const char *guest_path, char *out, size_t out_size);
/* Read from lba*2048 + offset, or from the logical offset in a split file.
 * Returns bytes read, zero at EOF or -1 on error. Raw sectors stay physical. */
int iso_read(uint32_t lba, uint32_t offset, void *dst, uint32_t bytes);

/* Bytes laid over the disc image (docs/ENHANCEMENT_CONTRACT.md section 9.6.1). Once set, every
 * iso_read passes what it read through `overlay`: `at` is the first byte's position in the image
 * (sector * 2048 + offset), so a file, a raw sector read and a named extent see the same bytes.
 * It may run on any thread that reads, one call at a time. The image file is never written.
 * NULL removes it, and so does opening another image. */
typedef void (*IsoOverlay)(uint64_t at, uint8_t *dst, uint32_t bytes);
void iso_set_overlay(IsoOverlay overlay);

/* Return the first physical LBA for stat. It does not imply that later
 * sections are contiguous. Pass the original lookup token to iso_read. */
uint32_t iso_physical_lba(uint32_t lba_or_token);
/* 1 ready (zeros for no disc), 0 pending, -1 read error. Only a fresh load may finish synchronously. */
enum IsoDigestMode { ISO_CACHED, ISO_STEP, ISO_FINISH };
int iso_digest(enum IsoDigestMode mode, uint8_t out[32]);
/* Number of whole 2048-byte sectors in the open disc image. Returns 0 on success, -1 when no
 * image is open. */
int iso_sector_count(uint32_t *out_sectors);

typedef struct IsoDirEntry {
    char name[256];
    uint32_t lba; /* First physical sector, as for iso_physical_lba. */
    uint32_t size;
    int is_dir;
    int is_symlink;
} IsoDirEntry;

/* Return one cached child of a directory.  1=entry, 0=end, -1=invalid/not a directory. */
int iso_list(const char *guest_path, uint32_t index, IsoDirEntry *out);

/* A mod folder's files in place of the disc's (#6047, iso_mods.c). They are read when the image
 * opens. After that every call above answers for the disc with those files on it. */
typedef enum {
    ISO_MODS_OFF_NOT,
    ISO_MODS_OFF_ONLINE,       /* Online play or Local play is on */
    ISO_MODS_OFF_RECORDING,
    ISO_MODS_OFF_STATES,
    ISO_MODS_OFF_ACCEPTANCE,
    ISO_MODS_OFF_NO_FOLDER,    /* SR_MODS_DIR is not set */
} IsoModsOff;

typedef struct {
    int asked;                 /* SR_MODS names mods */
    IsoModsOff off;            /* the run takes none of them */
    int failed;                /* the disc's folders could not be read for them: none is used */
    unsigned mods, files;      /* in use */
    unsigned left_out;         /* mods left out, whole */
    unsigned overruled;        /* files of a mod that an upper mod has too */
    char first_left_out[256];  /* the first mod left out, as the log names it, and why */
    const char *first_reason;
} IsoModsState;

void iso_mods_state(IsoModsState *out);
/* 1 and the mod's name, as the log names it, once, when a read failed because a mod's file was
 * changed or taken away. */
int iso_mods_lost(char mod[256]);
/* No mod may replace this file, named below PSP_GAME/USRDIR. Asked before the image opens. */
int iso_mods_keep_disc_file(const char *usrdir_path);

#endif
