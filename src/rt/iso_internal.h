// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

#ifndef ISO_INTERNAL_H
#define ISO_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "iso.h"

#ifndef ISO_PUBLIC_IMPL
#include "../core/nk_types.h"

#ifndef SECTOR_SIZE
#define SECTOR_SIZE 2048
#endif
#ifndef NK_ISO_MAX_DIR_BYTES
#define NK_ISO_MAX_DIR_BYTES (512u * 1024u)
#endif

static inline uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

typedef struct NkIsoReader {
    FILE *f;
    uint64_t file_size;
    uint32_t root_lba;
    uint32_t root_size;
    uint16_t volume_sequence;
    char volume_id[33];
    uint64_t directory_bytes_read;
} NkIsoReader;

typedef struct {
    uint32_t lba, size;
} NkIsoExtent;

typedef struct {
    char name[256];
    size_t len;
    bool more_name, link, more_link, more_component;
    bool bad_name;
} NkIsoRockRidge;
#endif

/* An entry owns its sections until a successful lookup takes a copy for
 * an open file. The first LBA stays physical for directory stat callers. */
typedef struct {
    IsoDirEntry info;
    char original[256];
    char alternate[256];
    NkIsoExtent child, joliet_child;
    NkIsoExtent *sections;
    size_t count, capacity;
    uint64_t record, joliet_record; /* where the entry stands in the image; 0 = none of that kind */
    bool rr_name, supplementary;
    /* Why the entry can't be read, or NULL. A damaged entry keeps its plain name, so that no
     * other entry answers for it; it is not listed and opens nothing. A damaged entry of the long
     * names keeps its long name while they are read, and is not merged. */
    const char *damage;
} IsoMember;

typedef struct {
    IsoMember *members;
    size_t count, capacity;
    size_t damaged; /* members with a damage */
    bool malformed; /* a record's own length is wrong: the list can't be read to its end */
} IsoDirectory;

typedef struct {
    NkIsoExtent *sections;
    size_t count;
    uint32_t size;
} IsoMap;

void iso_lock(void);
void iso_unlock(void);
#define ISO_LOCK()   iso_lock()
#define ISO_UNLOCK() iso_unlock()

extern NkIsoReader *iso_reader;
#define s_reader iso_reader

IsoMember *iso_append(IsoDirectory *dir);
const IsoMap *iso_map(uint32_t token);
bool iso_system_use(const uint8_t *r, bool root_dot, bool dot, NkIsoRockRidge *rr);
bool iso_add_section(IsoMember *m, NkIsoExtent part, bool more);
void iso_primary_name(const char *original, char *out);
bool iso_same_name(const char *a, const char *b);

/* Under ISO_LOCK, by a path from the disc's root: a copy of the file's entry, whose sections stay
 * the reader's, and a folder's entries until the next call. iso_forget_folders drops what the
 * reader keeps of the folders it has read. */
bool iso_find_file(const char *path, IsoMember *out);
const IsoDirectory *iso_find_folder(const char *path);
void iso_forget_folders(void);

/* iso_mods.c, under ISO_LOCK. The reader asks iso_mods_active first, so a run without mods reads as
 * it did before there were any. */
extern int iso_mods_active;
void iso_mods_load(void);
void iso_mods_clear(void);
/* iso_read's answer for physical sectors. */
int iso_mods_read(uint32_t lba, uint32_t offset, uint8_t *dst, uint32_t bytes);
/* Puts the new places and sizes into directory bytes read from position `at` of the image. */
void iso_mods_patch(uint64_t at, uint8_t *dst, uint32_t bytes);
/* Where the disc ends, in bytes: after the new sectors. */
uint64_t iso_mods_end(uint64_t file_size);
/* Whether a plain and a long name's record are one file of a mod, which tells also for an empty one. */
bool iso_mods_one_file(uint64_t record, uint64_t joliet_record);
int nk_iso_reader_read(NkIsoReader *reader, uint32_t lba, uint64_t offset, void *dst, uint32_t bytes);

uint16_t iso_volume_sequence(const uint8_t *p);
bool iso_refuse(const char *reason);
bool iso_span(const NkIsoReader *reader, NkIsoExtent extent);
bool iso_joliet_name(const uint8_t *p, size_t bytes, char *out, size_t cap);
NkResult iso_read_directory(NkIsoReader *reader, uint32_t dir_lba, uint32_t dir_size,
                            uint8_t **out_buf);

#ifndef ISO_PUBLIC_IMPL
#define nk_iso_volume_sequence iso_volume_sequence
#define nk_iso_refuse iso_refuse
#define nk_iso_joliet_name iso_joliet_name
#endif

bool iso_load_tree(IsoDirectory *dir, NkIsoExtent extent, bool joliet, const char *path);

#endif
