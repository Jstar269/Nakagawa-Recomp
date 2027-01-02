/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-License-Identifier: MIT */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * The mode logic is translated from Yakumo; nk_psp_savecrypt.h names the revision, the files and what
 * was changed. Its notice:
 *
 * MIT License
 *
 * Copyright (c) 2026 PSPRecomp contributors
 * Copyright (c) 2026 Yakumo contributors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
 * NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM, OUT
 * OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#include "nk_psp_savecrypt.h"

#include <string.h>

#include "nk_psp_keystore.h"
#include "nk_psp_kirk.h"

#define BLOCK NK_SAVECRYPT_BLOCK
#define CHUNK 2048u   /* bytes a pass handles at once; whole blocks */

/* What each mode uses: KIRK key slots, and the masks from the KeyStore (NULL: none). */
typedef struct {
    int hash_slot;
    const char *hash_mask;
    int header_slot;
    const char *header_mask_in;    /* on the header before it is decrypted */
    const char *header_mask_out;   /* and after */
    int stream_slot;
} ModeParameters;

static const ModeParameters *mode_parameters(int mode) {
    static const ModeParameters one = {0x03, NULL, 0x04, NULL, NULL, 0x53};
    static const ModeParameters three = {0x0C, "savedata.mask_2", 0x0E, "savedata.mask_4", "savedata.mask_3", 0x57};
    static const ModeParameters five = {0x10, "savedata.mask_5", 0x12, "savedata.mask_7", "savedata.mask_6", 0x64};
    return mode == 1 ? &one : mode == 3 ? &three : mode == 5 ? &five : NULL;
}

int nk_savecrypt_mode(uint8_t flag) { return flag == 0x01u ? 1 : flag == 0x21u ? 3 : flag == 0x41u ? 5 : 0; }

static void xor_block(uint8_t *to, const uint8_t *with) {
    for (size_t i = 0; i < BLOCK; i++) to[i] ^= with[i];
}

/* XOR the mask `name` into `block`; no name, no mask. */
static int xor_mask(NkPspCtx *ctx, uint8_t *block, const char *name) {
    const uint8_t *mask = NULL;
    size_t len = 0;
    if (!name) return NK_PSP_OK;
    const int rc = nk_psp_need(ctx, name, &mask, &len);
    if (rc != NK_PSP_OK) return rc;
    if (len != BLOCK) return nk_psp_fail(ctx, NK_PSP_ERR_KEYFILE, name, "key entry %s must be 16 bytes", name);
    xor_block(block, mask);
    return NK_PSP_OK;
}

/* A KIRK pass over whole blocks: command 4 encrypts, command 7 decrypts. */
static int kirk_pass(NkPspCtx *ctx, int encrypt, int slot, uint8_t *data, size_t size) {
    const int rc = encrypt ? kirk4(ctx, data, data, size, slot) : kirk7(ctx, data, data, size, slot);
    if (rc == KIRK_OPERATION_SUCCESS) return NK_PSP_OK;
    if (ctx->missing_entry[0]) return NK_PSP_ERR_MISSING_KEY;
    return nk_psp_fail(ctx, NK_PSP_ERR_INTERNAL, NULL, "the KIRK pass under key slot %d failed", slot);
}

static int unknown_mode(NkPspCtx *ctx) {
    return nk_psp_fail(ctx, NK_PSP_ERR_UNSUPPORTED, NULL, "this save's encryption mode is not known");
}

static void double_block(uint8_t *b) {
    const uint8_t carry = (b[0] & 0x80u) ? 0x87u : 0u;
    for (size_t i = 0; i + 1u < BLOCK; i++) b[i] = (uint8_t)((b[i] << 1) | (b[i + 1u] >> 7));
    b[BLOCK - 1u] = (uint8_t)((b[BLOCK - 1u] << 1) ^ carry);
}

/* A place in the data that is hashed as zeros. */
typedef struct { size_t at; } ZeroBlock;

static size_t whole_blocks(size_t n) { return (n + BLOCK - 1u) / BLOCK * BLOCK; }

/* A mode's hash of `size` bytes, at least one: AES-CMAC under the mode's slot, its mask, and with a game
 * key once more through the slot. A last block that is not whole counts as filled with zeros. The 16
 * bytes at each of `zeros` count as zero. */
static int mode_hash(NkPspCtx *ctx, const ModeParameters *p, const uint8_t *game_key, const uint8_t *data,
                     size_t size, const ZeroBlock *zeros, size_t zero_count, uint8_t hash[16]) {
    uint8_t work[CHUNK], last_key[BLOCK] = {0}, chain[BLOCK] = {0};
    size_t at = 0;
    /* CMAC's subkey for a whole last block. */
    int rc = kirk_pass(ctx, 1, p->hash_slot, last_key, BLOCK);
    double_block(last_key);
    while (rc == NK_PSP_OK) {
        const size_t n = size - at < CHUNK ? size - at : CHUNK;
        const int end = at + n == size;
        memcpy(work, data + at, n);
        for (size_t z = 0; z < zero_count; z++)
            for (size_t i = 0; i < BLOCK; i++)
                if (zeros[z].at + i >= at && zeros[z].at + i < at + n) work[zeros[z].at + i - at] = 0u;
        const size_t run = whole_blocks(n);
        memset(work + n, 0, run - n);
        at += n;
        if (end) xor_block(work + run - BLOCK, last_key);
        xor_block(work, chain);
        rc = kirk_pass(ctx, 1, p->hash_slot, work, run);
        memcpy(chain, work + run - BLOCK, BLOCK);
        if (end) break;
    }
    if (rc == NK_PSP_OK) rc = xor_mask(ctx, chain, p->hash_mask);
    if (rc == NK_PSP_OK && game_key) {
        xor_block(chain, game_key);
        rc = kirk_pass(ctx, 1, p->hash_slot, chain, BLOCK);
    }
    if (rc == NK_PSP_OK) memcpy(hash, chain, BLOCK);
    nk_secure_zero(work, sizeof(work));
    nk_secure_zero(last_key, sizeof(last_key));
    nk_secure_zero(chain, sizeof(chain));
    return rc;
}

/* Whether two hashes are the same, without stopping at the first difference. */
static int same_hash(const uint8_t *a, const uint8_t *b) {
    uint8_t differ = 0;
    for (size_t i = 0; i < BLOCK; i++) differ |= (uint8_t)(a[i] ^ b[i]);
    return differ == 0u;
}

/* What a data file must be, for either call: its header, a size a PSP can load, and a key where one is due. */
static int check_input(NkPspCtx *ctx, int mode, const uint8_t **game_key, const uint8_t *file, size_t file_size) {
    if (!mode_parameters(mode)) return unknown_mode(ctx);
    if (!file || file_size < NK_SAVECRYPT_HEADER)
        return nk_psp_fail(ctx, NK_PSP_ERR_INPUT, NULL, "this encrypted save file is shorter than its header");
    if (file_size > NK_SAVECRYPT_FILE_MAX)
        return nk_psp_fail(ctx, NK_PSP_ERR_FORMAT, NULL, "an encrypted save file cannot have this size");
    if (mode == 1) *game_key = NULL;
    else if (!*game_key)
        return nk_psp_fail(ctx, NK_PSP_ERR_INPUT, NULL, "this save needs the game's key, and there is none");
    return NK_PSP_OK;
}

int nk_savecrypt_decrypt(NkPspCtx *ctx, int mode, const uint8_t *game_key, const uint8_t *file,
                         size_t file_size, uint8_t *out, size_t out_size, size_t *written) {
    uint8_t counters[BLOCK], stream[BLOCK + CHUNK];
    if (written) *written = 0;
    if (!ctx || !written) return NK_PSP_ERR_INTERNAL;
    int rc = check_input(ctx, mode, &game_key, file, file_size);
    if (rc != NK_PSP_OK) return rc;
    const ModeParameters *p = mode_parameters(mode);
    const size_t size = file_size - NK_SAVECRYPT_HEADER;
    if (size == 0u) return NK_PSP_OK;
    if (!out || out_size < size)
        return nk_psp_fail(ctx, NK_PSP_ERR_INPUT, NULL, "no room for the decrypted save");

    /* The header gives the first 12 bytes of each counter block. */
    memcpy(counters, file, BLOCK);
    if (game_key) xor_block(counters, game_key);
    rc = xor_mask(ctx, counters, p->header_mask_in);
    if (rc == NK_PSP_OK) rc = kirk_pass(ctx, 0, p->header_slot, counters, BLOCK);
    if (rc == NK_PSP_OK) rc = xor_mask(ctx, counters, p->header_mask_out);

    /* The key stream is the counter blocks, 1 on, decrypted as one CBC run. Each part of it starts
     * with the counter block before it, whose own result is left out. */
    size_t done = 0;
    while (rc == NK_PSP_OK && done < size) {
        const size_t n = size - done < CHUNK ? size - done : CHUNK;
        const size_t lead = done ? BLOCK : 0u, run = lead + whole_blocks(n);
        for (size_t i = 0; i < run; i += BLOCK) {
            const uint32_t counter = (uint32_t)((done - lead + i) / BLOCK) + 1u;
            memcpy(stream + i, counters, 12u);
            for (unsigned k = 0; k < 4u; k++) stream[i + 12u + k] = (uint8_t)(counter >> (8u * k));
        }
        rc = kirk_pass(ctx, 0, p->stream_slot, stream, run);
        for (size_t i = 0; rc == NK_PSP_OK && i < n; i++)
            out[done + i] = (uint8_t)(file[NK_SAVECRYPT_HEADER + done + i] ^ stream[lead + i]);
        if (rc == NK_PSP_OK) done += n;
    }
    if (rc == NK_PSP_OK) *written = size;
    else nk_secure_zero(out, done);
    nk_secure_zero(counters, sizeof(counters));
    nk_secure_zero(stream, sizeof(stream));
    return rc;
}

int nk_savecrypt_check_file(NkPspCtx *ctx, int mode, const uint8_t *game_key, const uint8_t *file,
                            size_t file_size, const uint8_t hash[16]) {
    uint8_t made[BLOCK];
    if (!ctx || !hash) return NK_PSP_ERR_INTERNAL;
    int rc = check_input(ctx, mode, &game_key, file, file_size);
    if (rc == NK_PSP_OK) rc = mode_hash(ctx, mode_parameters(mode), game_key, file, file_size, NULL, 0u, made);
    if (rc != NK_PSP_OK) return rc;
    const int same = same_hash(made, hash);
    nk_secure_zero(made, sizeof(made));
    return same ? NK_PSP_OK
                : nk_psp_fail(ctx, NK_PSP_ERR_INTEGRITY, NULL,
                              "the save file was changed, or the key is not the one it was saved with");
}

int nk_savecrypt_check_sfo(NkPspCtx *ctx, const uint8_t *sfo, size_t sfo_size, size_t params) {
    uint8_t made[BLOCK];
    if (!ctx) return NK_PSP_ERR_INTERNAL;
    if (!sfo || sfo_size > NK_SAVECRYPT_FILE_MAX || params > sfo_size || sfo_size - params < NK_SAVECRYPT_PARAMS)
        return nk_psp_fail(ctx, NK_PSP_ERR_FORMAT, NULL, "this PARAM.SFO has no whole SAVEDATA_PARAMS");
    if (sfo_size % BLOCK != 0u)
        return nk_psp_fail(ctx, NK_PSP_ERR_FORMAT, NULL, "a PARAM.SFO of this size cannot be checked");
    const int mode = nk_savecrypt_mode(sfo[params + NK_SAVECRYPT_PARAMS_FLAG]);
    if (!mode) return unknown_mode(ctx);
    /* The mode's own hash was made first, with both places still zero, then mode 1's over the result. */
    const ZeroBlock zeros[2] = {{params + NK_SAVECRYPT_PARAMS_HASH_1}, {params + NK_SAVECRYPT_PARAMS_HASH_MODE}};
    int rc = mode_hash(ctx, mode_parameters(1), NULL, sfo, sfo_size, zeros, 1u, made);
    int same = rc == NK_PSP_OK && same_hash(made, sfo + zeros[0].at);
    if (same && mode != 1) {
        rc = mode_hash(ctx, mode_parameters(mode), NULL, sfo, sfo_size, zeros, 2u, made);
        same = rc == NK_PSP_OK && same_hash(made, sfo + zeros[1].at);
    }
    nk_secure_zero(made, sizeof(made));
    if (rc != NK_PSP_OK) return rc;
    return same ? NK_PSP_OK : nk_psp_fail(ctx, NK_PSP_ERR_INTEGRITY, NULL, "this PARAM.SFO was changed after it was saved");
}
