// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
// Copyright (c) 2012- PPSSPP Project.
// Adapted from PPSSPP Core/FileSystems/ISOFileSystem.cpp at revision 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 (PPSSPP's notice: GPL-2.0-or-later; conveyed here as GPL-3.0-or-later): the sector-local record walk of ReadDirectory and the physical starting sector of GetFileInfo / GetDirListing. Modified 2026-12-17 for checked directory views and split files. See src/core/PROVENANCE.md.
// PPSSPP-derived, not PSP-measured (derived-translated).

#include "iso_internal.h"

/* What a folder's walk passed over, for one line in the log. */
typedef struct {
    const char *reason;
    unsigned count;
    uint32_t at;
} IsoSkipped;

static void iso_skip(IsoSkipped *skipped, const char *reason, uint32_t at) {
    if (skipped->count++) return;
    skipped->reason = reason;
    skipped->at = at;
}

/* Why a record whose length and name length are sound can't be used, or NULL. `first` is the
 * first record of the split file `m` that this one continues, or NULL. */
static const char *iso_record_damage(const uint8_t *r, const uint8_t *first, const IsoMember *m,
                                     NkIsoExtent part) {
    bool more = (r[25] & 128) != 0;
    bool multi = first || more;
    if (multi && ((r[25] & 2) || r[1] || r[26] || r[27] || !s_reader->volume_sequence ||
                  nk_iso_volume_sequence(r + 28) != s_reader->volume_sequence ||
                  (first && (first[32] != r[32] || memcmp(first + 33, r + 33, r[32]) ||
                             ((r[25] ^ first[25]) & 0x7f)))))
        return "ISO_MULTI_EXTENT";
    if (part.lba != read_be32(r + 6) || part.size != read_be32(r + 14) || !iso_span(s_reader, part))
        return multi ? "ISO_MULTI_EXTENT" : "ISO_EXTENT_RANGE";
    if ((more && (!part.size || part.size % SECTOR_SIZE)) ||
        (first && part.size > UINT32_MAX - m->info.size))
        return "ISO_MULTI_EXTENT";
    if ((r[25] & 2) && (!part.size || part.size > NK_ISO_MAX_DIR_BYTES)) return "ISO_DIRECTORY_RANGE";
    return NULL;
}

/* Give up a file of `dir`. Its name stays taken (IsoMember.damage). */
static void iso_give_up(IsoDirectory *dir, IsoMember *m, const char *reason) {
    free(m->sections);
    m->sections = NULL;
    m->count = m->capacity = 0;
    m->damage = reason;
    dir->damaged++;
}

/* Whether a file of this name was given up: its further records, wherever they stand in the
 * folder, are the rest of it and no file of their own. */
static bool iso_name_given_up(const IsoDirectory *dir, const char *name) {
    for (size_t i = 0; dir->damaged && i < dir->count; i++) {
        const IsoMember *m = &dir->members[i];
        if (!m->damage) continue;
        char plain[256];
        if (!m->supplementary) iso_primary_name(m->original, plain);
        if (iso_same_name(m->supplementary ? m->info.name : plain, name)) return true;
    }
    return false;
}

/* ECMA-119 9.1. A file section must be followed by another record
 * of the same file, possibly across the unused tail of a sector.
 *
 * One entry that can't be used costs only itself (#5901): a long name that can't be used leaves
 * the plain name, and a damaged entry is passed over with the rest of its split file. A record
 * whose own length is wrong ends the list by name, because nothing after it can be found
 * safely: a plain list refuses its folder, a list of long names is only marked malformed. A
 * damaged system use field, which could hide that the entry is a link, refuses the folder. */
static bool iso_records(IsoDirectory *dir, const uint8_t *buf, NkIsoExtent extent,
                        bool joliet, const char *path) {
    const uint8_t *first = NULL; /* the split file being read, and where it starts */
    uint32_t first_at = 0;
    bool plain_only = false;     /* its Rock Ridge name can't be used */
    IsoMember *m = NULL;
    char last[256] = "";         /* the name of the file read last */
    IsoSkipped damaged = {0}, names = {0};
    for (uint32_t pos = 0; pos < extent.size;) {
        const uint8_t *r = buf + pos;
        const uint32_t at = pos;
        unsigned length = r[0];
        if (!length) {
            pos += SECTOR_SIZE - pos % SECTOR_SIZE;
            continue;
        }
        if (length < 34 || length > extent.size - pos || length > SECTOR_SIZE - pos % SECTOR_SIZE ||
            !r[32] || 33u + r[32] > length) {
            dir->malformed = true;
            fprintf(stderr, "ISO_MALFORMED_DIRECTORY: directory '%s' has a malformed record at byte %u%s\n",
                    path, (unsigned)pos, joliet ? " of its long file names" : "");
            return false;
        }
        bool dot = r[32] == 1 && r[33] <= 1;
        bool root_dot = !pos && dot && !r[33] && extent.lba == s_reader->root_lba;
        pos += length;
        bool more = (r[25] & 128) != 0;
        char original[256] = "", name[256] = "";
        bool named = !dot;
        if (named && joliet) {
            named = nk_iso_joliet_name(r + 33, r[32], name, sizeof(name));
        } else if (named) {
            memcpy(original, r + 33, r[32]);
            iso_primary_name(original, name);
        }
        bool same = named && iso_same_name(last, name);
        if (first && !same) { /* the split file before this record has no last section */
            iso_skip(&damaged, "ISO_MULTI_EXTENT", first_at);
            iso_give_up(dir, m, "ISO_MULTI_EXTENT");
            first = NULL;
        }
        if (dot) {
            NkIsoRockRidge unused = {0};
            if (!joliet && !iso_system_use(r, root_dot, true, &unused)) return false;
            continue;
        }
        if (!named) {
            iso_skip(&names, "ISO_JOLIET_NAME", at);
            last[0] = '\0';
            continue;
        }
        memcpy(last, name, sizeof(last));
        if (!first && iso_name_given_up(dir, name)) continue;

        NkIsoRockRidge rr = {0};
        NkIsoExtent part = {read_le32(r + 2), read_le32(r + 10)};
        const char *damage = iso_record_damage(r, first, m, part);
        if (!damage && !joliet) {
            if (!iso_system_use(r, false, false, &rr)) return false;
            if (!first && rr.link && ((r[25] & 2) || more)) return nk_iso_refuse("ISO_MALFORMED_SUSP");
            if (first && (rr.link || (rr.len && !plain_only &&
                                      (!m->rr_name || strcmp(m->info.name, rr.name)))))
                damage = "ISO_MULTI_EXTENT";
        }
        if (!first) {
            m = iso_append(dir);
            if (!m) return nk_iso_refuse("ISO_NO_MEMORY");
            m->supplementary = joliet;
            m->record = (uint64_t)extent.lba * SECTOR_SIZE + (uint64_t)(r - buf);
            m->info.lba = part.lba;
            m->info.is_dir = (r[25] & 2) != 0;
            m->info.is_symlink = rr.link;
            memcpy(m->original, original, sizeof(m->original));
            memcpy(m->info.name, name, sizeof(m->info.name));
            if (rr.len) {
                m->rr_name = true;
                memcpy(m->info.name, rr.name, rr.len + 1);
            }
            if (m->info.is_dir) *(joliet ? &m->joliet_child : &m->child) = part;
            if (rr.bad_name) iso_skip(&names, "ISO_RR_NAME", at);
        }
        if (damage) {
            iso_skip(&damaged, damage, at);
            iso_give_up(dir, m, damage);
            first = NULL;
            continue;
        }
        if (!first && more) {
            first = r;
            first_at = at;
            plain_only = rr.bad_name;
        }
        if (!m->info.is_dir && !iso_add_section(m, part, more)) return false;
        if (!more) first = NULL;
    }
    if (first) {
        iso_skip(&damaged, "ISO_MULTI_EXTENT", first_at);
        iso_give_up(dir, m, "ISO_MULTI_EXTENT");
    }
    if (names.count)
        fprintf(stderr, "%s: disc folder '%s': long file names that can't be used: %u, the first at "
                "byte %u; those files keep their plain names\n",
                names.reason, path, names.count, (unsigned)names.at);
    if (damaged.count)
        fprintf(stderr, "%s: disc folder '%s': damaged entries in its %s names: %u, the first at byte "
                "%u; %s\n",
                damaged.reason, path, joliet ? "long" : "plain", damaged.count, (unsigned)damaged.at,
                joliet ? "these long names aren't used" : "they can't be opened, the rest can");
    return true;
}

bool iso_load_tree(IsoDirectory *dir, NkIsoExtent extent, bool joliet, const char *path) {
    if (!extent.size) return true;
    uint8_t *buf;
    if (iso_read_directory(s_reader, extent.lba, extent.size, &buf) != NK_OK)
        return nk_iso_refuse("ISO_DIRECTORY_READ");
    bool ok = iso_records(dir, buf, extent, joliet, path);
    free(buf);
    return ok;
}

uint32_t iso_physical_lba(uint32_t lba_or_token) {
    ISO_LOCK();
    const IsoMap *map = iso_map(lba_or_token);
    uint32_t lba = map ? map->sections[0].lba : lba_or_token;
    ISO_UNLOCK();
    return lba;
}
