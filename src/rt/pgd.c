/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * Adapted from PPSSPP ext/libkirk/amctrl.c and amctrl.h, revision
 * 9e430c9729d2c0db6aeb0563d662a6f2c5a7a209 (amctrl.prx reverse engineering
 * written by tpu, distributed with PPSSPP under GPL-2.0-or-later).
 * LOCAL DELTA: disc members only, flag 2, caller-supplied version key,
 * bounded little-endian parsing and one decrypted block per open file.
 * PPSSPP-derived, not PSP-measured. See src/core/PROVENANCE.md.
 */

#include "pgd_api.h"
#include "iso.h"
#include "nk_psp_amctrl.h"
#include "nk_psp_builtin_keys.h"
#include "nk_psp_keystore.h"

#include <stdlib.h>
#include <string.h>

struct SrPgd {
    NkKeystore *keys;
    NkPspCtx ctx;
    uint8_t dkey[16], vkey[16];
    uint32_t member_size, size, block_size, data_offset;
    uint8_t *block;
};

static uint32_t pgd_le32(const uint8_t *b) {
    return b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

int sr_pgd_keys_available(void) {
    for (size_t i = 0; i < nk_psp_builtin_value_count; ++i) {
        const NkPspBuiltinValue *v = &nk_psp_builtin_values[i];
        if (!strcmp(v->name, NK_PSP_PGD_DNAS_KEY)) return v->len == 16 && v->bytes;
    }
    return 0;
}

const char *sr_pgd_keys_path(void) { return "built-in disc PGD"; }

static int pgd_crypt(NkPspCtx *ctx, const uint8_t *key, const uint8_t *version,
                     uint32_t counter, uint8_t *data, int size) {
    CIPHER_KEY cipher;
    int rc = sceDrmBBCipherInit(ctx, &cipher, 1, 2, key, version, counter);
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

SrPgd *sr_pgd_open(const uint8_t h[0x90], const uint8_t vkey[16],
                   uint32_t member_size, SrPgdError *error) {
    uint8_t desc[0x30] = {0};
    const uint8_t *fixed = NULL;
    size_t len = 0;
    *error = SR_PGD_HEADER_INVALID;
    if (!h || !vkey || memcmp(h, "\0PGD", 4)) return NULL;
    if (pgd_le32(h + 8) != 1) {
        *error = SR_PGD_CONTEXT_REQUIRED;
        return NULL;
    }
    int type = pgd_le32(h + 4) > 1 ? 3 : 1;
    *error = SR_PGD_SETUP_UNAVAILABLE;
    SrPgd *p = calloc(1, sizeof(*p));
    if (!p) return NULL;
    p->keys = nk_keystore_create();
    if (!p->keys || nk_keystore_load_builtin(p->keys, NULL, 0)) goto fail;
    nk_psp_ctx_init(&p->ctx, p->keys);
    if (nk_psp_need(&p->ctx, NK_PSP_PGD_DNAS_KEY, &fixed, &len) || len != 16) goto fail;

    int rc = pgd_check(&p->ctx, type, h, 0x80, fixed);
    if (rc) {
        if (rc == NK_PSP_ERR_INTEGRITY) *error = SR_PGD_MAC_MISMATCH;
        goto fail;
    }
    rc = pgd_check(&p->ctx, type, h, 0x70, vkey);
    if (rc) {
        if (rc == NK_PSP_ERR_INTEGRITY) *error = SR_PGD_KEY_WRONG;
        goto fail;
    }
    memcpy(desc, h + 0x30, sizeof(desc));
    if (pgd_crypt(&p->ctx, h + 0x10, vkey, 0, desc, sizeof(desc))) goto fail;
    p->member_size = member_size;
    p->size = pgd_le32(desc + 0x14);
    p->block_size = pgd_le32(desc + 0x18);
    p->data_offset = pgd_le32(desc + 0x1c);
    *error = SR_PGD_HEADER_INVALID;
    if (!p->block_size || p->block_size % 16 || p->block_size > 0x100000 ||
        (p->block_size & (p->block_size - 1)) || p->data_offset < 0x90) goto fail;
    /* The final ciphertext is padded to 16 bytes, not a full PGD block.
     * Never read beyond this member into the next file on the disc. */
    uint64_t padded = ((uint64_t)p->size + 15) & ~UINT64_C(15);
    if (p->data_offset + padded > member_size) {
        *error = SR_PGD_TRUNCATED;
        goto fail;
    }
    *error = SR_PGD_SETUP_UNAVAILABLE;
    p->block = malloc(p->block_size);
    if (!p->block) goto fail;
    memcpy(p->dkey, desc, 16);
    memcpy(p->vkey, vkey, 16);
    nk_secure_zero(desc, sizeof(desc));
    return p;
fail:
    nk_secure_zero(desc, sizeof(desc));
    sr_pgd_free(p);
    return NULL;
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

const uint8_t *sr_pgd_block(SrPgd *p, uint32_t lba, uint32_t index) {
    uint32_t len = sr_pgd_block_len(p, index);
    if (!len) return NULL;
    uint32_t offset = index * p->block_size;
    uint32_t bytes = (len + 15u) & ~15u;
    if (iso_read(lba, p->data_offset + offset, p->block, bytes) != (int)bytes ||
        pgd_crypt(&p->ctx, p->dkey, p->vkey, offset >> 4, p->block, (int)bytes))
        return NULL;
    return p->block;
}

int sr_pgd_selftest(void) {
    NkKeystore *keys = nk_keystore_create();
    NkPspCtx ctx;
    uint8_t data[16] = {1}, original[16] = {1}, key[16] = {0};
    nk_psp_ctx_init(&ctx, keys);
    int ok = keys && !nk_keystore_load_builtin(keys, NULL, 0) && sr_pgd_keys_available() &&
             !pgd_crypt(&ctx, key, key, 0, data, sizeof(data)) && memcmp(data, original, 16) &&
             !pgd_crypt(&ctx, key, key, 0, data, sizeof(data)) && !memcmp(data, original, 16);
    nk_keystore_free(keys);
    return ok;
}

#ifdef SR_HLE_THREAD_SELFTEST
SrPgd *sr_pgd_test_zero_view(void) {
    static SrPgd zero;
    return &zero;
}
#endif
