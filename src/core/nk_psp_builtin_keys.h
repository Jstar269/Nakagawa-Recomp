/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (c) 2012- PPSSPP Project
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * Built-in PSP game-decryption key tables (issue #295): the ~PSP tag recipes and
 * the KIRK values the decryption boundary needs, so a user's own game disc
 * decrypts without a key file. The tags the boundary refuses as firmware are listed so it
 * can refuse them by name before any key lookup; none of them has a key in the game table.
 * Two user-module tags that firmware and game discs both carry have their own table,
 * nk_psp_disc_library_tags: the boundary opens them only for a file it read itself from
 * PSP_GAME/USRDIR of the user's game disc image (nk_container_decrypt_disc_member).
 */

#ifndef NK_PSP_BUILTIN_KEYS_H
#define NK_PSP_BUILTIN_KEYS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One ~PSP tag recipe, the fields nk_psp_keystore.h names. */
typedef struct NkPspBuiltinTag {
    uint32_t tag;            /* the u32 at file offset 0xD0 */
    uint8_t code;            /* KIRK keyvault slot */
    const uint8_t *key;      /* 16 bytes (types 2, 5, 6), or NULL */
    const uint32_t *key144;  /* 36 words (types 0, 1), or NULL */
    const uint8_t *xorpad;   /* 16-byte type-5 pad, or NULL */
} NkPspBuiltinTag;

/* The flag-2 PGD header authentication key. */
#define NK_PSP_PGD_DNAS_KEY "amctrl.dnas_key1A90"

/* One flat KeyStore value ("kirk.cmd1.key", "kirk.keyvault.66", ...). */
typedef struct NkPspBuiltinValue {
    const char *name;
    const uint8_t *bytes;
    size_t len;
} NkPspBuiltinValue;

/* A tag the boundary refuses as firmware, with what it is. */
typedef struct NkPspFirmwareTag {
    uint32_t tag;
    const char *what;
} NkPspFirmwareTag;

/* Experimental PSAR reader only. Raw block recipe (144 bytes), outer AES key (16 bytes) and
 * the file lists' DES key and IV (8 bytes each; NULL past the last set), deliberately outside
 * the game recipes and flat KeyStore values. */
const uint8_t *nk_psar_list_key(size_t set);
const uint8_t *nk_psar_updater_key(void);
const uint8_t *nk_psar_demangle_key(void);

extern const NkPspBuiltinTag nk_psp_builtin_tags[];
extern const size_t nk_psp_builtin_tag_count;
/* Library modules on a game's own disc; every tag here is also in nk_psp_firmware_tags. */
extern const NkPspBuiltinTag nk_psp_disc_library_tags[];
extern const size_t nk_psp_disc_library_tag_count;
extern const NkPspBuiltinValue nk_psp_builtin_values[];
extern const size_t nk_psp_builtin_value_count;
extern const NkPspFirmwareTag nk_psp_firmware_tags[];
extern const size_t nk_psp_firmware_tag_count;

#ifdef __cplusplus
}
#endif

#endif /* NK_PSP_BUILTIN_KEYS_H */
