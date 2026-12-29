// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* The checks a mod must pass even without a disc (#6047). */
#ifndef NK_MOD_RULES_H
#define NK_MOD_RULES_H

#include "nk_shared_helpers.h"
#include <string.h>

#define MODS_MAX 256u             /* mods in one run */
#define MODS_NAME_MAX 255u        /* bytes of a mod's folder name */
#define MODS_PATH_MAX 511u        /* bytes of a disc path, as iso_lookup takes them */
#define MODS_DEPTH_MAX 16u        /* bound the recursive walk */
#define MODS_FILES_MAX 65536u     /* files of all mods together */
#define MODS_FILE_BYTES_MAX 0x7fffffffu /* a guest reads sizes and positions as signed words */
/* Allow as many folders and ignored entries as data files. */
#define MODS_ENTRIES_MAX (2u * MODS_FILES_MAX)

static inline bool mods_host_litter(const char *name) {
    return name[0] == '.' || !nk_ascii_casecmp(name, "Thumbs.db") || !nk_ascii_casecmp(name, "desktop.ini");
}

/* A single component, safe to show, save and pass to either host. */
static inline bool mods_name_usable(const char *name) {
    const unsigned char *c = (const unsigned char *)name;
    size_t n = strlen(name);
    if (!n || name[0] == '.' || name[n - 1] == '.' || name[n - 1] == ' ') return false;
    while (n) {
        size_t k = nk_utf8_char_len(c, n, NK_UTF8_REJECT_C1);
        if (!k || *c < 32 || *c == 127 || strchr("/\\:;*?\"<>|", *c)) return false;
        /* Direction marks, embeddings, overrides, isolates and line breaks. */
        if ((*c == 0xd8 && c[1] == 0x9c) ||
            (*c == 0xe2 && ((c[1] == 0x80 && (c[2] == 0x8e || c[2] == 0x8f ||
                                               (c[2] >= 0xa8 && c[2] <= 0xae))) ||
                            (c[1] == 0x81 && c[2] >= 0xa6 && c[2] <= 0xa9)))) return false;
        n -= k;
        c += k;
    }
    return !nk_shared_device_component(name, strlen(name));
}

static inline bool mods_is_program(const uint8_t *data, size_t size) {
    return size >= 4 && (!memcmp(data, "\177ELF", 4) || !memcmp(data, "~PSP", 4) ||
                         !memcmp(data, "~SCE", 4) || !memcmp(data, "\0PBP", 4));
}

static inline const char *mods_path_reason(const char *path) {
    size_t n = strlen(path);
    if (n < strlen("PSP_GAME/")) return "the path has no PSP_GAME folder";
    const char *below = path + strlen("PSP_GAME/");
    if (n > MODS_PATH_MAX) return "the path is too long";
    char first[sizeof("SYSDIR/")] = {0};
    if (strlen(below) >= 7) memcpy(first, below, 7);
    if (!strchr(below, '/') || !nk_ascii_casecmp(first, "SYSDIR/"))
        return "it replaces the game's program or its description, not its data";
    if (!nk_ascii_casecmp(path + n - 4, ".prx")) return "it replaces a program";
    return NULL;
}
#endif
