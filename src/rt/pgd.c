/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * Adapted from PPSSPP ext/libkirk/amctrl.c and amctrl.h, revision
 * 9e430c9729d2c0db6aeb0563d662a6f2c5a7a209 (amctrl.prx reverse engineering
 * written by tpu, distributed with PPSSPP under GPL-2.0-or-later).
 * LOCAL DELTA: disc members only, flag 2, caller-supplied version key,
 * bounded little-endian parsing and one decrypted block per open file.
 * 2026-12-19 (#5124): a PSP-EDAT file's PGD, at offset 0x90 of the file, with
 * the version key taken from MAC_70 (pgd_open's bbmac_getkey branch, as
 * PPSSPP's sceNpDrmEdataSetupKey opens it with no key), read through the
 * caller's reader from a disc member or a Memory Stick file; every size and
 * offset is bounded to the stored file in 64-bit arithmetic.
 * 2026-12-23 (#5928): a disc member's PGD can start at the offset the game
 * sets with sceIoIoctl 0x04100002, as in PPSSPP's __IoIoctl.
 * PPSSPP-derived, not PSP-measured. See src/core/PROVENANCE.md.
 */

#include "pgd_api.h"
#include "nk_platform.h"
#include "nk_psp_amctrl.h"
#include "nk_psp_builtin_keys.h"
#include "nk_psp_keystore.h"
#include "nk_types.h"

#include <stdlib.h>
#include <string.h>

struct SrPgd {
    NkKeystore *keys;            /* the built-in tables, or NULL when the caller lent its own */
    NkPspCtx ctx;
    int cipher_type;
    uint8_t dkey[16], vkey[16];
    /* base: where the PGD header starts in the stored file (on a disc 0, or the start the game
     * set; 0x90 in an EDAT). */
    uint32_t member_size, size, block_size, data_offset, base;
    uint8_t *block;
};

#ifdef SR_HLE_THREAD_SELFTEST
static const NkKeystore *s_test_keys;
void sr_pgd_test_use_keys(const NkKeystore *keys) { s_test_keys = keys; }
static int s_test_no_keys;
void sr_pgd_test_no_keys(int none) { s_test_no_keys = none; }
#endif

static uint32_t pgd_le32(const uint8_t *b) {
    return b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

int sr_pgd_keys_available(void) {
#ifdef SR_HLE_THREAD_SELFTEST
    if (s_test_no_keys) return 0;
#endif
    for (size_t i = 0; i < nk_psp_builtin_value_count; ++i) {
        const NkPspBuiltinValue *v = &nk_psp_builtin_values[i];
        if (!strcmp(v->name, NK_PSP_PGD_DNAS_KEY)) return v->len == 16 && v->bytes;
    }
    return 0;
}

const char *sr_pgd_keys_path(void) { return "built-in disc PGD"; }

/* Only the runtime needs this path. Never look in the working directory or package. */
static int pgd_load_console(NkKeystore *keys) {
#ifdef __3DS__
    /* Lite has no private user data root. */
    (void)keys;
    return 0;
#else
    char root[NK_MAX_PATH], dir[NK_MAX_PATH + sizeof(NK_CONSOLE_FILE_DIR)];
    char path[sizeof(dir) + sizeof(NK_CONSOLE_FILE_NAME)];
    char sep = nk_platform_path_separator();
    uint64_t size;
    if (nk_platform_env_utf8("SR_USER_DATA_ROOT", root, sizeof(root)) != 1 ||
        !nk_platform_path_is_absolute(root)) return 0;
    snprintf(dir, sizeof(dir), "%s%c%s", root, sep, NK_CONSOLE_FILE_DIR);
    if (nk_platform_inspect_entry(dir, &size) != NK_ENTRY_DIRECTORY) return 0;
    snprintf(path, sizeof(path), "%s%c%s", dir, sep, NK_CONSOLE_FILE_NAME);
    return nk_platform_inspect_entry(path, &size) == NK_ENTRY_FILE &&
           nk_keystore_load_console_file(keys, path, NULL, 0) == NK_PSP_OK;
#endif
}

static int pgd_crypt(NkPspCtx *ctx, int type, const uint8_t *key, const uint8_t *version,
                     uint32_t counter, uint8_t *data, int size) {
    CIPHER_KEY cipher;
    int rc = sceDrmBBCipherInit(ctx, &cipher, type, 2, key, version, counter);
    if (!rc) rc = sceDrmBBCipherUpdate(ctx, &cipher, data, size);
    sceDrmBBCipherFinal(&cipher);
    return rc;
}

static int pgd_check(NkPspCtx *ctx, int type, const uint8_t *h, int end, const uint8_t *key) {
    MAC_KEY mac;
    int rc = sceDrmBBMacInit(ctx, &mac, type);
    if (!rc) rc = sceDrmBBMacUpdate(ctx, &mac, h, end);
    if (!rc) rc = sceDrmBBMacFinal2(ctx, &mac, h + end, key);
    return rc;
}

void sr_pgd_free(SrPgd *p) {
    if (!p) return;
    if (p->block) {
        nk_secure_zero(p->block, p->block_size);
        free(p->block);
    }
    nk_keystore_free(p->keys);
    nk_secure_zero(p, sizeof(*p));
    free(p);
}

/* Open the PGD whose 0x90-byte header h starts at byte base of a stored file of member_size
 * bytes. vkey is the game's key (disc PGD), or NULL to take it from MAC_70 (PSP-EDAT). */
static SrPgd *pgd_open_at(const uint8_t h[0x90], const uint8_t *vkey, uint32_t base,
                          uint32_t member_size, const NkKeystore *keys, SrPgdError *error) {
    uint8_t desc[0x30] = {0};
    const uint8_t *fixed = NULL;
    size_t len = 0;
    *error = SR_PGD_HEADER_INVALID;
    if (!h || memcmp(h, "\0PGD", 4)) return NULL;
    if ((uint64_t)base + 0x90u > member_size) {
        *error = SR_PGD_TRUNCATED;
        return NULL;
    }
    uint32_t drm = pgd_le32(h + 8);
    if (drm != 1 && drm != 2) {
        *error = SR_PGD_CONTEXT_REQUIRED;
        return NULL;
    }
    int type = drm == 2 ? 2 : (pgd_le32(h + 4) > 1 ? 3 : 1);
    *error = SR_PGD_SETUP_UNAVAILABLE;
    SrPgd *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    if (!keys) {
        p->keys = nk_keystore_create();
        if (!p->keys || nk_keystore_load_builtin(p->keys, NULL, 0)) goto fail;
        keys = p->keys;
    }
    if (drm == 2 && ((p->keys && !pgd_load_console(p->keys)) ||
                     nk_keystore_get(keys, NK_PSP_CONSOLE_FUSE_ID, NULL, NULL))) {
        *error = SR_PGD_CONTEXT_REQUIRED;
        goto fail;
    }
    p->cipher_type = (int)drm;
    nk_psp_ctx_init(&p->ctx, keys);
    if (nk_psp_need(&p->ctx, NK_PSP_PGD_DNAS_KEY, &fixed, &len) || len != 16) goto fail;

    /* MAC_80 covers MAC_70 too, so a damaged MAC_70 fails here before a key is taken from it. */
    int rc = pgd_check(&p->ctx, type, h, 0x80, fixed);
    if (rc) {
        if (rc == NK_PSP_ERR_INTEGRITY) *error = SR_PGD_MAC_MISMATCH;
        goto fail;
    }
    if (vkey) {
        rc = pgd_check(&p->ctx, type, h, 0x70, vkey);
        if (rc) {
            if (rc == NK_PSP_ERR_INTEGRITY) *error = SR_PGD_KEY_WRONG;
            goto fail;
        }
        memcpy(p->vkey, vkey, 16);
    } else {
        MAC_KEY mac;
        rc = sceDrmBBMacInit(&p->ctx, &mac, type);
        if (!rc) rc = sceDrmBBMacUpdate(&p->ctx, &mac, h, 0x70);
        if (!rc) rc = bbmac_getkey(&p->ctx, &mac, h + 0x70, p->vkey);
        nk_secure_zero(&mac, sizeof(mac));
        if (rc) goto fail;
    }
    memcpy(desc, h + 0x30, sizeof(desc));
    if (pgd_crypt(&p->ctx, p->cipher_type, h + 0x10, p->vkey, 0, desc, sizeof(desc))) goto fail;
    p->member_size = member_size;
    p->base = base;
    p->size = pgd_le32(desc + 0x14);
    p->block_size = pgd_le32(desc + 0x18);
    p->data_offset = pgd_le32(desc + 0x1c);
    *error = SR_PGD_HEADER_INVALID;
    if (!p->block_size || p->block_size % 16 || p->block_size > 0x100000 ||
        (p->block_size & (p->block_size - 1)) || p->data_offset < 0x90) goto fail;
    /* The final ciphertext is padded to 16 bytes, not a full PGD block.
     * Never read beyond this member into the next file on the disc. */
    uint64_t padded = ((uint64_t)p->size + 15) & ~UINT64_C(15);
    if ((uint64_t)base + p->data_offset + padded > member_size) {
        *error = SR_PGD_TRUNCATED;
        goto fail;
    }
    *error = SR_PGD_SETUP_UNAVAILABLE;
    p->block = malloc(p->block_size);
    if (!p->block) goto fail;
    memcpy(p->dkey, desc, 16);
    nk_secure_zero(desc, sizeof(desc));
    return p;
fail:
    nk_secure_zero(desc, sizeof(desc));
    sr_pgd_free(p);
    return NULL;
}

SrPgd *sr_pgd_open(const uint8_t h[0x90], const uint8_t vkey[16], uint32_t start,
                   uint32_t member_size, SrPgdError *error) {
    *error = SR_PGD_HEADER_INVALID;
    if (!vkey) return NULL;
    return pgd_open_at(h, vkey, start, member_size, NULL, error);
}

int sr_pgd_is_edata(const uint8_t *head, size_t len) {
    return head && len >= 8 && !memcmp(head, "\0PSPEDAT", 8);
}

SrPgd *sr_pgd_open_edata(const uint8_t head[SR_EDATA_PROBE_BYTES], uint32_t file_size,
                         const NkKeystore *keys, SrPgdError *error) {
    *error = SR_PGD_HEADER_INVALID;
    if (!sr_pgd_is_edata(head, SR_EDATA_PROBE_BYTES)) return NULL;
    if (file_size < SR_EDATA_PROBE_BYTES) {
        *error = SR_PGD_TRUNCATED;
        return NULL;
    }
    /* A data EDAT wraps a PGD; an NPDRM module wraps a "~PSP" executable instead. */
    if (memcmp(head + SR_EDATA_HEADER_BYTES, "\0PGD", 4)) {
        *error = SR_PGD_EDATA_NOT_DATA;
        return NULL;
    }
#ifdef SR_HLE_THREAD_SELFTEST
    if (!keys) keys = s_test_keys;
#endif
    return pgd_open_at(head + SR_EDATA_HEADER_BYTES, NULL, SR_EDATA_HEADER_BYTES, file_size,
                       keys, error);
}

uint32_t sr_pgd_member_size(const SrPgd *p) { return p->member_size; }
uint32_t sr_pgd_data_size(const SrPgd *p) { return p->size; }
uint32_t sr_pgd_block_size(const SrPgd *p) { return p->block_size; }
uint32_t sr_pgd_data_offset(const SrPgd *p) { return p->data_offset; }

uint32_t sr_pgd_block_len(const SrPgd *p, uint32_t index) {
    uint64_t offset = (uint64_t)index * p->block_size;
    if (offset >= p->size) return 0;
    uint32_t left = p->size - (uint32_t)offset;
    return left < p->block_size ? left : p->block_size;
}

const uint8_t *sr_pgd_block(SrPgd *p, SrPgdReadAt read, void *source, uint32_t index) {
    uint32_t len = sr_pgd_block_len(p, index);
    if (!len || !read) return NULL;
    uint32_t offset = index * p->block_size;
    uint32_t bytes = (len + 15u) & ~15u;
    uint64_t at = (uint64_t)p->base + p->data_offset + offset;
    if (at + bytes > p->member_size) return NULL;
    if (read(source, (uint32_t)at, p->block, bytes) != (int)bytes ||
        pgd_crypt(&p->ctx, p->cipher_type, p->dkey, p->vkey, offset >> 4, p->block, (int)bytes))
        return NULL;
    return p->block;
}

int sr_pgd_selftest(void) {
    NkKeystore *keys = nk_keystore_create();
    NkPspCtx ctx;
    uint8_t data[16] = {1}, original[16] = {1}, key[16] = {0};
    nk_psp_ctx_init(&ctx, keys);
    int ok = keys && !nk_keystore_load_builtin(keys, NULL, 0) && sr_pgd_keys_available() &&
             !pgd_crypt(&ctx, 1, key, key, 0, data, sizeof(data)) && memcmp(data, original, 16) &&
             !pgd_crypt(&ctx, 1, key, key, 0, data, sizeof(data)) && !memcmp(data, original, 16);
    nk_keystore_free(keys);
    return ok;
}

#ifdef SR_HLE_THREAD_SELFTEST
SrPgd *sr_pgd_test_zero_view(void) {
    return calloc(1, sizeof(SrPgd));
}
#endif
