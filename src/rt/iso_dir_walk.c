// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors
// Copyright (c) 2012- PPSSPP Project.
// Adapted from PPSSPP Core/FileSystems/ISOFileSystem.cpp at revision 22ceb12c0afa96a801a48feb4f9f69bcbb986d19 (PPSSPP's notice: GPL-2.0-or-later; conveyed here as GPL-3.0-or-later): the sector-local record walk of ReadDirectory and the physical starting sector of GetFileInfo / GetDirListing. Modified 2026-12-17 for checked directory views and split files. See src/core/PROVENANCE.md.
// PPSSPP-derived, not PSP-measured (derived-translated).

#include "iso_internal.h"

/* ECMA-119 9.1. A file section must be followed by another record
 * of the same file, possibly across the unused tail of a sector. */
static bool iso_records(IsoDirectory *dir, const uint8_t *buf, NkIsoExtent extent,
                        bool joliet, const char *path) {
    const uint8_t *first = NULL;
    IsoMember *m = NULL;
    for (uint32_t pos = 0; pos < extent.size;) {
        const uint8_t *r = buf + pos;
        unsigned length = r[0];
        if (!length) {
            pos += SECTOR_SIZE - pos % SECTOR_SIZE;
            continue;
        }
        if (length < 34 || length > extent.size - pos || length > SECTOR_SIZE - pos % SECTOR_SIZE ||
            !r[32] || 33u + r[32] > length) {
            fprintf(stderr, "ISO_MALFORMED_DIRECTORY: directory '%s' has a malformed record at byte %u\n",
                    path, (unsigned)pos);
            return false;
        }
        bool dot = r[32] == 1 && r[33] <= 1;
        bool root_dot = !pos && dot && !r[33] && extent.lba == s_reader->root_lba;
        pos += length;
        bool more = (r[25] & 128) != 0;
        bool multi = first || more;
        if (multi && (dot || (r[25] & 2) || r[1] || r[26] || r[27] ||
                      !s_reader->volume_sequence || nk_iso_volume_sequence(r + 28) != s_reader->volume_sequence ||
                      (first && (first[32] != r[32] || memcmp(first + 33, r + 33, r[32]) ||
                                 ((r[25] ^ first[25]) & 0x7f)))))
            return nk_iso_refuse("ISO_MULTI_EXTENT");
        NkIsoRockRidge rr = {0};
        if (!joliet && !iso_system_use(r, root_dot, dot, &rr)) return false;
        if (dot) continue;
        NkIsoExtent part = {read_le32(r + 2), read_le32(r + 10)};
        if (part.lba != read_be32(r + 6) || part.size != read_be32(r + 14) ||
            !iso_span(s_reader, part))
            return nk_iso_refuse(multi ? "ISO_MULTI_EXTENT" : "ISO_EXTENT_RANGE");
        if (first) {
            if (rr.link || (rr.len && (!m->rr_name || strcmp(m->info.name, rr.name))))
                return nk_iso_refuse("ISO_MULTI_EXTENT");
        } else {
            m = iso_append(dir);
            if (!m) return nk_iso_refuse("ISO_NO_MEMORY");
            m->supplementary = joliet;
            m->record = (uint64_t)extent.lba * SECTOR_SIZE + (uint64_t)(r - buf);
            m->info.lba = part.lba;
            m->info.is_dir = (r[25] & 2) != 0;
            m->info.is_symlink = rr.link;
            if (rr.link && (m->info.is_dir || more)) return nk_iso_refuse("ISO_MALFORMED_SUSP");
            if (joliet) {
                if (!nk_iso_joliet_name(r + 33, r[32], m->info.name, sizeof(m->info.name)))
                    return nk_iso_refuse("ISO_JOLIET_NAME");
                if (m->info.is_dir) m->joliet_child = part;
            } else {
                memcpy(m->original, r + 33, r[32]);
                if (rr.len) {
                    m->rr_name = true;
                    memcpy(m->info.name, rr.name, rr.len + 1);
                } else {
                    iso_primary_name(m->original, m->info.name);
                }
                if (m->info.is_dir) m->child = part;
            }
            if (m->info.is_dir && (!part.size || part.size > NK_ISO_MAX_DIR_BYTES))
                return nk_iso_refuse("ISO_DIRECTORY_RANGE");
            if (more) first = r;
        }
        if (!m->info.is_dir && !iso_add_section(m, part, more)) return false;
        if (!more) first = NULL;
    }
    return !first || nk_iso_refuse("ISO_MULTI_EXTENT");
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
