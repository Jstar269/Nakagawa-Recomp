/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * KeyStore for the PSP decryption boundary (issue #295).
 *
 * The player and the tools fill it from the built-in game tables
 * (nk_keystore_load_builtin).  nk_decrypt can
 * instead be given a JSON key file (--key-file), which the synthetic tests
 * use so their per-run keys never mix with the built-in set.  Validation is
 * fail-closed: shape, names and value lengths are checked, and every
 * consumer learns the exact entry name that is missing for a given
 * container.  No firmware (PSAR) entry name exists.
 */

#ifndef NK_PSP_KEYSTORE_H
#define NK_PSP_KEYSTORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NK_KEYSTORE_FORMAT "nakagawa-psp-keystore-1"
#define NK_KEYSTORE_MAX_ENTRIES 512
#define NK_KEYSTORE_MAX_BYTES (64u * 1024u)

/*
 * The player's own console value (#5126): the 8-byte Fuse ID of the user's
 * own PSP, big-endian as the console reports it (16 hexadecimal digits).
 * Console-bound DRM (DRM BB MAC and cipher type 2, KIRK commands 5 and 8)
 * derives its per-console key from it. It comes only from the user: the
 * built-in tables never carry a "console." entry, and its place on the
 * user's device is the private console file, NK_CONSOLE_FILE_NAME in the
 * NK_CONSOLE_FILE_DIR folder of the per-user data folder. Nothing logs,
 * exports or sends it; messages say only whether one is present.
 */
#define NK_PSP_CONSOLE_FUSE_ID "console.fuse_id"
#define NK_PSP_CONSOLE_FUSE_ID_BYTES 8
#define NK_CONSOLE_FILE_DIR "keys"
#define NK_CONSOLE_FILE_NAME "console_fuse_id.json"

typedef struct NkKeystore NkKeystore;

/*
 * Overwrite `len` bytes at `p` with zeros in a way the compiler may not
 * discard as a dead store.
 *
 * The decryption boundary holds its PSP keys in ordinary heap memory.
 * free() returns that memory to the allocator without clearing it, so without
 * this the key bytes stay readable in freed heap for the life of the process
 * and can be picked up by any later allocation of the same size.  memset() is
 * not sufficient on its own: a compiler is entitled to delete a memset whose
 * result is never read, which is exactly the case for a buffer being freed.
 *
 * Route through the platform's documented non-eliding primitive where one
 * exists (explicit_bzero on glibc, SecureZeroMemory on Windows), and otherwise
 * fall back to a volatile byte loop, which the standard forbids the optimizer
 * from removing. The `volatile` qualifier is load-bearing and must not be
 * "simplified" away.
 */
void nk_secure_zero(void *p, size_t len);

/*
 * Byte size of each internal entry array, i.e. the size of the allocations
 * nk_keystore_create() makes and nk_keystore_free() releases.
 *
 * FlatEntry and TagEntry are private to nk_psp_keystore.c, so a test that
 * wants to observe those allocations has no way to name sizeof() for them.
 * These accessors are the single source of truth: they are defined next to the
 * calloc() calls that use the same sizeof(), so the erasure harness cannot drift
 * out of step with the real layout. A change to either struct changes these
 * numbers automatically instead of silently invalidating a mirror.
 */
size_t nk_keystore_flat_bytes(void);
size_t nk_keystore_tag_bytes(void);

/* Structured view of a "prx.tag.0xXXXXXXXX" recipe entry. */
typedef struct NkPrxTagEntry {
    int have_code;
    int code;                     /* KIRK keyvault slot, 0..127 */
    const uint8_t *key;           /* 16 bytes, or NULL */
    const uint8_t *key144;        /* 144 bytes (pre-expanded XOR buffer), or NULL */
    const uint8_t *seed;          /* 16 bytes, or NULL */
    const uint8_t *xorpad;        /* 16 bytes, or NULL */
} NkPrxTagEntry;

NkKeystore *nk_keystore_create(void);
void nk_keystore_free(NkKeystore *ks);

/* Load the built-in game tables.  Returns 0, or NK_PSP_ERR_INTERNAL with err
 * when the compiled table breaks the KeyStore rules (a build defect). */
int nk_keystore_load_builtin(NkKeystore *ks, char *err, size_t err_len);
/* Add the recipes of the library modules games ship on their own disc
 * (nk_psp_disc_library_tags) to a KeyStore that holds the built-in tables.
 * Only the disc route loads them (nk_container_decrypt_disc_member): the
 * boundary refuses their tags from every other source before any lookup. */
int nk_keystore_load_builtin_disc_libraries(NkKeystore *ks, char *err, size_t err_len);
/* Parse and validate JSON text.  Returns 0 or NK_PSP_ERR_KEYFILE with err. */
int nk_keystore_load_json(NkKeystore *ks, const char *text, size_t len,
                          char *err, size_t err_len);
/* Read, parse and validate a key file.  Distinguishes absent vs invalid. */
int nk_keystore_load_file(NkKeystore *ks, const char *path,
                          char *err, size_t err_len);

/* Read the player's private console file at `path` (the KeyStore format,
 * with "console." entries only) and add its entries to ks.  Returns 0 when
 * it was read, 1 when there is no file at `path` (ks unchanged), or
 * NK_PSP_ERR_KEYFILE with err when it cannot be read or breaks a rule: any
 * other entry name (so the player still reads no key file this way), a value
 * of the wrong length or not hexadecimal, or an entry ks already holds.  A
 * refused file adds nothing.  err never holds a value from the file. */
int nk_keystore_load_console_file(NkKeystore *ks, const char *path,
                                  char *err, size_t err_len);

/* Flat (hex-string) entry lookup by canonical name.  0 on success. */
int nk_keystore_get(const NkKeystore *ks, const char *name,
                    const uint8_t **out, size_t *out_len);
/* Structured tag-entry lookup.  0 on success, -1 when absent. */
int nk_keystore_get_prx_tag(const NkKeystore *ks, uint32_t tag,
                            NkPrxTagEntry *out);
/* Number of loaded entries (0 for an absent/empty file). */
size_t nk_keystore_count(const NkKeystore *ks);

#ifdef __cplusplus
}
#endif

#endif /* NK_PSP_KEYSTORE_H */
