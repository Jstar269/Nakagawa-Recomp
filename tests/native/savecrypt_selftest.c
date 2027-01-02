/* SPDX-License-Identifier: GPL-3.0-or-later */
/* SPDX-License-Identifier: MIT */
/* Copyright (C) 2026 the Nakagawa Recomp authors */
/*
 * savecrypt_selftest.c - what reading a save that a PSP encrypted stands on (#2577, stages 2 and 3).
 *
 * First the ground: AES, CBC and CMAC against their published vectors, and the KIRK passes 4 and 7.
 * Then the three save modes, on keys made up here: no PSP key is in this file, and no save from a
 * PSP. The side that encrypts and signs exists only in this test. It follows encrypt_data and
 * sign_param_sfo of the source that nk_psp_savecrypt.h names (Yakumo, MIT, Copyright (c) 2026 PSPRecomp
 * contributors, Copyright (c) 2026 Yakumo contributors; the licence text is in nk_psp_savecrypt.c), but
 * is made from single AES blocks and AES_CMAC instead of the unit's own passes, so that the two check
 * each other's steps. test_builtin_rows alone uses the built-in keys, on a known answer that PPSSPP's
 * code made. Whether any of this agrees with a PSP is a measurement still to come.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nk_psp_aes.h"
#include "nk_psp_keystore.h"
#include "nk_psp_kirk.h"
#include "nk_psp_savecrypt.h"

static int s_checks, s_failures;
#define CHECK(cond, what) do { \
    s_checks++; \
    if (!(cond)) { s_failures++; fprintf(stderr, "FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); } \
} while (0)

/* Published values of the standards, not secrets. */
static const uint8_t FIPS197_KAT_MATERIAL[16] = {
    0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
static const uint8_t FIPS197_PLAIN[16] = {
    0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
static const uint8_t FIPS197_CIPHER[16] = {
    0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
/* RFC 4493, section 4, and NIST SP 800-38A, F.2.1: the same key and the same 64 bytes. */
static const uint8_t RFC4493_KAT_MATERIAL[16] = {
    0x2b, 0x7e, 0x15, 0x16, 0x28, 0xae, 0xd2, 0xa6, 0xab, 0xf7, 0x15, 0x88, 0x09, 0xcf, 0x4f, 0x3c };
static const uint8_t RFC4493_MESSAGE[64] = {
    0x6b, 0xc1, 0xbe, 0xe2, 0x2e, 0x40, 0x9f, 0x96, 0xe9, 0x3d, 0x7e, 0x11, 0x73, 0x93, 0x17, 0x2a,
    0xae, 0x2d, 0x8a, 0x57, 0x1e, 0x03, 0xac, 0x9c, 0x9e, 0xb7, 0x6f, 0xac, 0x45, 0xaf, 0x8e, 0x51,
    0x30, 0xc8, 0x1c, 0x46, 0xa3, 0x5c, 0xe4, 0x11, 0xe5, 0xfb, 0xc1, 0x19, 0x1a, 0x0a, 0x52, 0xef,
    0xf6, 0x9f, 0x24, 0x45, 0xdf, 0x4f, 0x9b, 0x17, 0xad, 0x2b, 0x41, 0x7b, 0xe6, 0x6c, 0x37, 0x10 };
static const struct { int length; uint8_t mac[16]; } RFC4493_MACS[4] = {
    { 0, { 0xbb, 0x1d, 0x69, 0x29, 0xe9, 0x59, 0x37, 0x28, 0x7f, 0xa3, 0x7d, 0x12, 0x9b, 0x75, 0x67, 0x46 } },
    { 16, { 0x07, 0x0a, 0x16, 0xb4, 0x6b, 0x4d, 0x41, 0x44, 0xf7, 0x9b, 0xdd, 0x9d, 0xd0, 0x4a, 0x28, 0x7c } },
    { 40, { 0xdf, 0xa6, 0x67, 0x47, 0xde, 0x9a, 0xe6, 0x30, 0x30, 0xca, 0x32, 0x61, 0x14, 0x97, 0xc8, 0x27 } },
    { 64, { 0x51, 0xf0, 0xbe, 0xbf, 0x7e, 0x3b, 0x9d, 0x92, 0xfc, 0x49, 0x74, 0x17, 0x79, 0x36, 0x3c, 0xfe } },
};
static const uint8_t SP800_38A_CBC_CIPHER[64] = {
    0x76, 0x49, 0xab, 0xac, 0x81, 0x19, 0xb2, 0x46, 0xce, 0xe9, 0x8e, 0x9b, 0x12, 0xe9, 0x19, 0x7d,
    0x50, 0x86, 0xcb, 0x9b, 0x50, 0x72, 0x19, 0xee, 0x95, 0xdb, 0x11, 0x3a, 0x91, 0x76, 0x78, 0xb2,
    0x73, 0xbe, 0xd6, 0xb8, 0xe3, 0xc1, 0x74, 0x3b, 0x71, 0x16, 0xe6, 0x9e, 0x22, 0x22, 0x95, 0x16,
    0x3f, 0xf1, 0xca, 0xa1, 0x68, 0x1f, 0xac, 0x09, 0x12, 0x0e, 0xca, 0x30, 0x75, 0x86, 0xe1, 0xa7 };

static void test_published_vectors(void) {
    AES_ctx aes;
    uint8_t out[64], message[64];
    AES_set_key(&aes, FIPS197_KAT_MATERIAL, 128);
    AES_encrypt(&aes, FIPS197_PLAIN, out);
    CHECK(memcmp(out, FIPS197_CIPHER, 16) == 0, "FIPS 197 C.1: encrypt");
    AES_decrypt(&aes, FIPS197_CIPHER, out);
    CHECK(memcmp(out, FIPS197_PLAIN, 16) == 0, "FIPS 197 C.1: decrypt");
    AES_set_key(&aes, RFC4493_KAT_MATERIAL, 128);
    for (int i = 0; i < 4; i++) {
        memcpy(message, RFC4493_MESSAGE, sizeof(message));
        AES_CMAC(&aes, message, RFC4493_MACS[i].length, out);
        CHECK(memcmp(out, RFC4493_MACS[i].mac, 16) == 0, "RFC 4493: the four example MACs");
        CHECK(memcmp(message, RFC4493_MESSAGE, sizeof(message)) == 0, "RFC 4493: the message stays as it is");
    }
    /* These routines start from a block of zeros; the vector starts from FIPS197_KAT_MATERIAL, so
     * that goes into the first block. */
    memcpy(message, RFC4493_MESSAGE, sizeof(message));
    for (int i = 0; i < 16; i++) message[i] ^= FIPS197_KAT_MATERIAL[i];
    AES_cbc_encrypt(&aes, message, out, 64);
    CHECK(memcmp(out, SP800_38A_CBC_CIPHER, 64) == 0, "SP 800-38A F.2.1: CBC encrypt");
    AES_cbc_decrypt(&aes, SP800_38A_CBC_CIPHER, out, 64);
    CHECK(memcmp(out, message, 64) == 0, "SP 800-38A F.2.2: CBC decrypt");
}

/* The passes the modes will be made of. Slot 0x7e has the RFC's value, a slot no PSP container here uses. */
static void test_kirk_passes(void) {
    static const char json[] =
        "{\"format\": \"" NK_KEYSTORE_FORMAT "\", \"entries\": {"
        "\"kirk.keyvault.126\": \"2b7e151628aed2a6abf7158809cf4f3c\"}}";
    static const size_t bad[] = { 0u, 1u, 15u, 17u, 63u };
    char err[256] = "";
    uint8_t out[80], message[64];
    NkPspCtx ctx;
    NkKeystore *ks = nk_keystore_create();
    CHECK(ks && nk_keystore_load_json(ks, json, sizeof(json) - 1u, err, sizeof(err)) == 0, err);
    nk_psp_ctx_init(&ctx, ks);
    memcpy(message, RFC4493_MESSAGE, sizeof(message));
    for (int i = 0; i < 16; i++) message[i] ^= FIPS197_KAT_MATERIAL[i];
    memset(out, 0xa5, sizeof(out));
    CHECK(kirk4(&ctx, out, message, 64u, 0x7e) == 0 && memcmp(out, SP800_38A_CBC_CIPHER, 64) == 0 &&
              out[64] == 0xa5, "KIRK 4 is CBC from a block of zeros, and writes no more than its size");
    CHECK(kirk7(&ctx, out, SP800_38A_CBC_CIPHER, 64u, 0x7e) == 0 && memcmp(out, message, 64) == 0 &&
              out[64] == 0xa5, "KIRK 7 undoes it");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        memset(out, 0xa5, sizeof(out));
        int whole = 1;
        CHECK(kirk7(&ctx, out, SP800_38A_CBC_CIPHER, bad[i], 0x7e) != 0, "KIRK 7 refuses a size that is no whole blocks");
        for (size_t b = 0; b < sizeof(out); b++) whole &= out[b] == 0xa5;
        CHECK(whole, "a refused pass writes nothing");
    }
    CHECK(kirk7(&ctx, out, SP800_38A_CBC_CIPHER, 16u, 0x7d) != 0 && ctx.missing_entry[0],
          "a key slot that is not there is refused by name");
    nk_keystore_free(ks);
}

/* ---- the save modes ---------------------------------------------------------------------------- */

typedef uint8_t Block[16];
/* A made-up value for each key: the bytes only have to differ. */
static void made_up(uint8_t *out, size_t size, uint32_t seed) {
    uint32_t x = 0x9e3779b9u ^ (seed * 0x01000193u);
    for (size_t i = 0; i < size; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        out[i] = (uint8_t)(x >> 11);
    }
}
static const int SLOTS[9] = {0x03, 0x04, 0x53, 0x0C, 0x0E, 0x57, 0x10, 0x12, 0x64};
static uint32_t s_salt;   /* another set of made-up keys */
static void slot_value(int slot, Block out) { made_up(out, 16u, 100u + (uint32_t)slot + 1000u * s_salt); }
static void mask_value(int mask, Block out) { made_up(out, 16u, 900u + (uint32_t)mask); }

/* A KeyStore with every made-up entry but `without`. */
static NkKeystore *made_up_keys(const char *without) {
    char json[2048], name[40], err[256] = "";
    size_t at = (size_t)snprintf(json, sizeof(json), "{\"format\": \"" NK_KEYSTORE_FORMAT "\", \"entries\": {");
    int first = 1;
    for (int k = 0; k < 15; k++) {
        Block value;
        if (k < 9) {
            snprintf(name, sizeof(name), "kirk.keyvault.%d", SLOTS[k]);
            slot_value(SLOTS[k], value);
        } else {
            snprintf(name, sizeof(name), "savedata.mask_%d", k - 7);
            mask_value(k - 7, value);
        }
        if (without && strcmp(name, without) == 0) continue;
        at += (size_t)snprintf(json + at, sizeof(json) - at, "%s\"%s\": \"", first ? "" : ", ", name);
        for (int i = 0; i < 16; i++) at += (size_t)snprintf(json + at, sizeof(json) - at, "%02x", value[i]);
        at += (size_t)snprintf(json + at, sizeof(json) - at, "\"");
        first = 0;
    }
    at += (size_t)snprintf(json + at, sizeof(json) - at, "}}");
    NkKeystore *ks = nk_keystore_create();
    if (!ks || at >= sizeof(json) || nk_keystore_load_json(ks, json, at, err, sizeof(err)) != 0) {
        CHECK(0, err[0] ? err : "the made-up keys load");
        nk_keystore_free(ks);
        return NULL;
    }
    return ks;
}

static void aes_block(int slot, int encrypt, const Block in, Block out) {
    AES_ctx aes;
    Block key;
    slot_value(slot, key);
    AES_set_key(&aes, key, 128);
    if (encrypt) AES_encrypt(&aes, in, out);
    else AES_decrypt(&aes, in, out);
}
static void xor16(uint8_t *to, const uint8_t *with) { for (int i = 0; i < 16; i++) to[i] ^= with[i]; }
static void xor_made_up(uint8_t *to, int mask) {
    Block value;
    if (!mask) return;
    mask_value(mask, value);
    xor16(to, value);
}
typedef struct { int mode, flag, hash_slot, hash_mask, header_slot, mask_in, mask_out, stream_slot; } Mode;
static const Mode MODES[3] = {
    {1, 0x01, 0x03, 0, 0x04, 0, 0, 0x53},
    {3, 0x21, 0x0C, 2, 0x0E, 4, 3, 0x57},
    {5, 0x41, 0x10, 5, 0x12, 7, 6, 0x64},
};

static void make_hash(const Mode *m, const uint8_t *key, const uint8_t *data, size_t size, Block out) {
    AES_ctx aes;
    Block slot;
    uint8_t *copy = (uint8_t *)malloc(size + 16u);
    if (!copy) abort();
    memcpy(copy, data, size);
    slot_value(m->hash_slot, slot);
    AES_set_key(&aes, slot, 128);
    AES_CMAC(&aes, copy, (int)size, out);
    free(copy);
    xor_made_up(out, m->hash_mask);
    if (key) {
        Block mixed;
        memcpy(mixed, out, 16u);
        xor16(mixed, key);
        AES_encrypt(&aes, mixed, out);
    }
}

/* Encrypt `size` bytes as a PSP is said to: a header from 12 drawn bytes, then the data, filled with zeros to
 * whole blocks. Returns the file's size. */
static size_t make_file(const Mode *m, const uint8_t *key, const uint8_t *data, size_t size, uint32_t seed,
                        uint8_t *file) {
    Block prefix, before = {0};
    const size_t full = (size + 15u) / 16u * 16u;
    made_up(prefix, 16u, seed);
    memset(prefix + 12, 0, 4u);
    memcpy(file, prefix, 16u);
    xor_made_up(file, m->mask_out);
    Block drawn;
    memcpy(drawn, file, 16u);
    aes_block(m->header_slot, 1, drawn, file);
    xor_made_up(file, m->mask_in);
    if (key) xor16(file, key);
    memset(file + 16, 0, full);
    if (size) memcpy(file + 16, data, size);
    for (size_t at = 0; at < full; at += 16u) {
        Block counter, stream;
        const uint32_t n = (uint32_t)(at / 16u) + 1u;
        memcpy(counter, prefix, 12u);
        for (int k = 0; k < 4; k++) counter[12 + k] = (uint8_t)(n >> (8 * k));
        aes_block(m->stream_slot, 0, counter, stream);
        xor16(stream, before);
        memcpy(before, counter, 16u);
        xor16(file + 16 + at, stream);
    }
    return 16u + full;
}

static int all_bytes(const uint8_t *p, size_t size, uint8_t value) {
    for (size_t i = 0; i < size; i++) if (p[i] != value) return 0;
    return 1;
}

/* The size PPSSPP gives the same file: it ends where the data does, and the hash counts the rest of the
 * last block as zeros. Cuts make_file's result and returns the file's size. */
static size_t cut_file(uint8_t *file, size_t data_size) {
    const size_t size = 16u + data_size, full = 16u + (data_size + 15u) / 16u * 16u;
    memset(file + size, 0, full - size);
    return size;
}

/* A round trip per mode, in every size around a block and around a part of the stream.
 * MUTANT: the counter starts at 0; MUTANT: a part of the stream starts without the block before it. */
static void test_round_trips(void) {
    enum { MOST = 70000 };
    static const size_t sizes[] = {0u, 1u, 15u, 16u, 17u, 31u, 32u, 2031u, 2032u, 2033u, 2047u, 2048u, 2049u,
                                   2064u, 4096u, 4097u, 65536u, MOST};
    uint8_t *data = (uint8_t *)malloc(MOST), *file = (uint8_t *)malloc(MOST + 32u), *out = (uint8_t *)malloc(MOST + 64u);
    NkKeystore *ks = made_up_keys(NULL);
    NkPspCtx ctx;
    Block key, other, hash;
    if (!data || !file || !out || !ks) { CHECK(0, "round trip: set up"); free(data); free(file); free(out); return; }
    made_up(data, MOST, 7u);
    made_up(key, 16u, 8u);
    made_up(other, 16u, 9u);
    for (int m = 0; m < 3; m++) {
        const uint8_t *with = m ? key : NULL;
        int good = 1, in_place = 1, tight = 1, hashes = 1, padded = 1;
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            size_t written = 99u;
            nk_psp_ctx_init(&ctx, ks);
            const size_t size = make_file(&MODES[m], with, data, sizes[s], 40u + (uint32_t)s, file), body = size - 16u;
            memset(out, 0xa5, body + 32u);
            good &= nk_savecrypt_decrypt(&ctx, MODES[m].mode, with, file, size, out, body, &written) == NK_PSP_OK &&
                    written == body && memcmp(out, data, sizes[s]) == 0;
            padded &= all_bytes(out + sizes[s], body - sizes[s], 0u);
            tight &= all_bytes(out + body, 32u, 0xa5);
            make_hash(&MODES[m], with, file, size, hash);
            hashes &= nk_savecrypt_check_file(&ctx, MODES[m].mode, with, file, size, hash) == NK_PSP_OK;
            hash[s % 16u] ^= 1u;
            hashes &= nk_savecrypt_check_file(&ctx, MODES[m].mode, with, file, size, hash) == NK_PSP_ERR_INTEGRITY;
            in_place &= nk_savecrypt_decrypt(&ctx, MODES[m].mode, with, file, size, file + 16, body, &written) == NK_PSP_OK &&
                        memcmp(file + 16, data, sizes[s]) == 0;
        }
        CHECK(good, "round trip: each mode gives the data back in every size");
        CHECK(padded, "round trip: what follows the data is zeros");
        CHECK(tight, "round trip: nothing is written past the data");
        CHECK(hashes, "round trip: the file's hash is right, and one changed bit of it is not");
        CHECK(in_place, "round trip: a file can be decrypted where it is");
    }
    /* The same as PPSSPP writes them: a file that ends inside a block.
     * MUTANT: the hash takes what stands behind the file for zeros (the 0xa5 here);
     * MUTANT: a size that is no whole blocks is refused, as before #2577's stage 4. */
    for (int m = 0; m < 3; m++) {
        const uint8_t *with = m ? key : NULL;
        int good = 1, tight = 1, hashes = 1;
        for (size_t s = 0; s < sizeof(sizes) / sizeof(sizes[0]); s++) {
            size_t written = 99u;
            nk_psp_ctx_init(&ctx, ks);
            const size_t full = make_file(&MODES[m], with, data, sizes[s], 80u + (uint32_t)s, file);
            const size_t size = cut_file(file, sizes[s]);
            make_hash(&MODES[m], with, file, full, hash);
            memset(file + size, 0xa5, full - size);
            hashes &= nk_savecrypt_check_file(&ctx, MODES[m].mode, with, file, size, hash) == NK_PSP_OK;
            hash[s % 16u] ^= 1u;
            hashes &= nk_savecrypt_check_file(&ctx, MODES[m].mode, with, file, size, hash) == NK_PSP_ERR_INTEGRITY;
            memset(out, 0xa5, sizes[s] + 32u);
            good &= nk_savecrypt_decrypt(&ctx, MODES[m].mode, with, file, size, out, sizes[s], &written) == NK_PSP_OK &&
                    written == sizes[s] && memcmp(out, data, sizes[s]) == 0;
            tight &= all_bytes(out + sizes[s], 32u, 0xa5);
        }
        CHECK(good, "PPSSPP's sizes: each mode gives exactly the data back");
        CHECK(tight, "PPSSPP's sizes: nothing is written past the data");
        CHECK(hashes, "PPSSPP's sizes: the hash counts the missing end of the last block as zeros");
    }
    /* A changed file and a wrong key show in the hash. Mode 1 has no game key: one given is not used. */
    for (int m = 0; m < 3; m++) {
        const uint8_t *with = m ? key : NULL;
        size_t written = 0;
        nk_psp_ctx_init(&ctx, ks);
        const size_t size = make_file(&MODES[m], with, data, 100u, 5u, file);
        make_hash(&MODES[m], with, file, size, hash);
        int noticed = 1;
        for (size_t i = 0; i < size; i++) {
            file[i] ^= 0x10u;
            noticed &= nk_savecrypt_check_file(&ctx, MODES[m].mode, with, file, size, hash) == NK_PSP_ERR_INTEGRITY;
            file[i] ^= 0x10u;
        }
        CHECK(noticed, "hash: a change of any byte of the file is noticed");
        CHECK(nk_savecrypt_check_file(&ctx, MODES[m].mode, other, file, size, hash) ==
                  (m ? NK_PSP_ERR_INTEGRITY : NK_PSP_OK), "hash: a wrong game key is noticed, and mode 1 uses none");
        CHECK(nk_savecrypt_decrypt(&ctx, MODES[m].mode, other, file, size, out, 200u, &written) == NK_PSP_OK &&
                  (memcmp(out, data, 100u) == 0) == !m, "decrypt: a wrong game key gives other data, and mode 1 uses none");
        CHECK(nk_savecrypt_check_file(&ctx, MODES[(m + 1) % 3].mode, key, file, size, hash) == NK_PSP_ERR_INTEGRITY,
              "hash: another mode's hash is not this one's");
    }
    nk_keystore_free(ks);
    free(data);
    free(file);
    free(out);
}

/* Sizes and arguments no save of a PSP has: refused, and nothing is written. The buffers are as long
 * as they claim, so the address check sees one byte read or written too far. */
static void test_hostile_files(void) {
    NkKeystore *ks = made_up_keys(NULL);
    NkPspCtx ctx;
    Block key, hash = {0};
    uint8_t out[128];
    if (!ks) return;
    made_up(key, 16u, 8u);
    nk_psp_ctx_init(&ctx, ks);
    int refused = 1, quiet = 1;
    for (size_t size = 0; size <= 80u; size++) {
        uint8_t *file = (uint8_t *)malloc(size ? size : 1u);
        if (!file) abort();
        memset(file, 0x5a, size ? size : 1u);
        for (int m = 0; m < 3; m++) {
            size_t written = 99u;
            const int whole = size >= 16u;
            memset(out, 0xa5, sizeof(out));
            const int rc = nk_savecrypt_decrypt(&ctx, MODES[m].mode, key, file, size, out, sizeof(out), &written);
            refused &= whole ? rc == NK_PSP_OK && written == size - 16u : rc != NK_PSP_OK && written == 0u;
            quiet &= all_bytes(out + (whole ? size - 16u : 0u), sizeof(out) - (whole ? size - 16u : 0u), 0xa5);
            const int hashed = nk_savecrypt_check_file(&ctx, MODES[m].mode, key, file, size, hash);
            refused &= hashed == (whole ? NK_PSP_ERR_INTEGRITY : NK_PSP_ERR_INPUT);
        }
        free(file);
    }
    CHECK(refused, "hostile: a file without a whole header is refused, and any other size is read");
    CHECK(quiet, "hostile: a refused file writes nothing");
    uint8_t file[48];
    size_t written = 99u;
    memset(file, 0x5a, sizeof(file));
    memset(out, 0xa5, sizeof(out));
    CHECK(nk_savecrypt_decrypt(&ctx, 3, NULL, file, 48u, out, 128u, &written) == NK_PSP_ERR_INPUT && !written &&
              nk_savecrypt_check_file(&ctx, 5, NULL, file, 48u, hash) == NK_PSP_ERR_INPUT,
          "hostile: modes 3 and 5 are refused without a game key");
    CHECK(nk_savecrypt_decrypt(&ctx, 5, key, file, 48u, out, 31u, &written) == NK_PSP_ERR_INPUT && !written &&
              nk_savecrypt_decrypt(&ctx, 5, key, file, 48u, NULL, 128u, &written) == NK_PSP_ERR_INPUT,
          "hostile: too little room is refused");
    CHECK(nk_savecrypt_decrypt(&ctx, 5, key, NULL, 48u, out, 128u, &written) == NK_PSP_ERR_INPUT &&
              nk_savecrypt_decrypt(&ctx, 5, key, file, SIZE_MAX, out, 128u, &written) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_decrypt(&ctx, 5, key, file, SIZE_MAX - 15u, out, SIZE_MAX, &written) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_decrypt(&ctx, 5, key, file, (size_t)NK_SAVECRYPT_FILE_MAX + 1u, out, SIZE_MAX, &written) ==
                  NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_file(&ctx, 5, key, file, (size_t)NK_SAVECRYPT_FILE_MAX + 1u, hash) == NK_PSP_ERR_FORMAT,
          "hostile: no file, and sizes no file has");
    int modes = 1;
    for (int mode = -2; mode < 9; mode++)
        if (mode != 1 && mode != 3 && mode != 5)
            modes &= nk_savecrypt_decrypt(&ctx, mode, key, file, 48u, out, 128u, &written) == NK_PSP_ERR_UNSUPPORTED &&
                     nk_savecrypt_check_file(&ctx, mode, key, file, 48u, hash) == NK_PSP_ERR_UNSUPPORTED;
    CHECK(modes && all_bytes(out, sizeof(out), 0xa5), "hostile: a mode that is not 1, 3 or 5 is refused");
    int flags = 1;
    for (int flag = 0; flag < 256; flag++)
        flags &= nk_savecrypt_mode((uint8_t)flag) == (flag == 0x01 ? 1 : flag == 0x21 ? 3 : flag == 0x41 ? 5 : 0);
    CHECK(flags, "hostile: only 0x01, 0x21 and 0x41 name a mode");
    CHECK(nk_savecrypt_decrypt(NULL, 1, NULL, file, 48u, out, 128u, &written) == NK_PSP_ERR_INTERNAL &&
              nk_savecrypt_decrypt(&ctx, 1, NULL, file, 48u, out, 128u, NULL) == NK_PSP_ERR_INTERNAL &&
              nk_savecrypt_check_file(&ctx, 1, NULL, file, 48u, NULL) == NK_PSP_ERR_INTERNAL,
          "hostile: a call without its own arguments is refused");
    nk_keystore_free(ks);
}

/* Each key a mode uses, taken away: refused by its name, and nothing decrypted is left behind. */
static void test_missing_keys(void) {
    static const struct { int mode; const char *decrypt[4], *hash[2]; } rows[3] = {
        {0, {"kirk.keyvault.4", "kirk.keyvault.83", NULL, NULL}, {"kirk.keyvault.3", NULL}},
        {1, {"kirk.keyvault.14", "kirk.keyvault.87", "savedata.mask_4", "savedata.mask_3"}, {"kirk.keyvault.12", "savedata.mask_2"}},
        {2, {"kirk.keyvault.18", "kirk.keyvault.100", "savedata.mask_7", "savedata.mask_6"}, {"kirk.keyvault.16", "savedata.mask_5"}},
    };
    uint8_t file[64], out[64];
    Block key, hash = {0};
    made_up(file, sizeof(file), 3u);
    made_up(key, 16u, 8u);
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 6; k++) {
            const char *name = k < 4 ? rows[r].decrypt[k] : rows[r].hash[k - 4];
            if (!name) continue;
            NkKeystore *ks = made_up_keys(name);
            NkPspCtx ctx;
            size_t written = 99u;
            if (!ks) return;
            nk_psp_ctx_init(&ctx, ks);
            memset(out, 0xa5, sizeof(out));
            const int rc = k < 4 ? nk_savecrypt_decrypt(&ctx, MODES[r].mode, key, file, 64u, out, 64u, &written)
                                 : nk_savecrypt_check_file(&ctx, MODES[r].mode, key, file, 64u, hash);
            CHECK(rc == NK_PSP_ERR_MISSING_KEY && strcmp(ctx.missing_entry, name) == 0 && (k >= 4 || !written) &&
                      all_bytes(out, sizeof(out), 0xa5), name);
            nk_keystore_free(ks);
        }
}

/* The built-in key rows (nk_psp_builtin_keys.c): data and a game key made up here, encrypted by PPSSPP's
 * own code (v2.0, 30ac244e064748164c2ea4a135a597761aa1ab63: EncryptData over sceChnnlsv.cpp and
 * ext/libkirk), which was built outside this repository for it. A known answer for the rows, which every
 * other test here replaces: a wrong byte in one, or two of them exchanged, shows only here. It is
 * emulator-derived: no PSP made these bytes, and a known answer from a PSP is still open (#2577).
 * MUTANT: savedata.mask_3 and savedata.mask_4 exchanged. */
static void test_builtin_rows(void) {
    static const char text[] = "made up for the test", made_up_game[] = "a made-up key 01";
    static const struct { int mode; uint8_t file[36]; Block hash; } answers[3] = {
        {1, {0x77, 0x7e, 0xd9, 0xa9, 0x8b, 0x3b, 0x4b, 0x78, 0x37, 0xb8, 0x02, 0xbb, 0x89, 0x4b, 0x1e, 0x31,
             0x48, 0xd4, 0x60, 0x02, 0x88, 0xe7, 0xde, 0x5f, 0xf3, 0xfa, 0xe7, 0xde, 0xcd, 0x83, 0x63, 0xb2,
             0x5d, 0x9a, 0x2f, 0xc8},
         {0xb7, 0x04, 0x44, 0xda, 0xc7, 0x08, 0x1b, 0x50, 0x77, 0x13, 0x31, 0xf2, 0x6a, 0x17, 0x2b, 0x0d}},
        {3, {0x8a, 0x71, 0x25, 0x51, 0x19, 0xbe, 0xd1, 0x5a, 0xc6, 0xcf, 0x96, 0xa6, 0x7d, 0xe8, 0xd8, 0x50,
             0xfb, 0x6b, 0x28, 0x67, 0xda, 0x5d, 0xb8, 0xb8, 0xdd, 0x41, 0x2e, 0x25, 0x0f, 0x71, 0x1b, 0x9d,
             0xa1, 0xd0, 0x09, 0x31},
         {0x50, 0x38, 0xf8, 0xac, 0x2c, 0x1c, 0x6d, 0xc9, 0x5f, 0xc4, 0x9d, 0x38, 0xc2, 0xb6, 0x02, 0xa5}},
        {5, {0x81, 0x7b, 0xb5, 0x91, 0x46, 0x62, 0xaf, 0x25, 0x79, 0xe4, 0x82, 0x03, 0x66, 0xea, 0xd9, 0x26,
             0x87, 0xdf, 0x3c, 0x49, 0xc9, 0x73, 0xd4, 0xa8, 0x08, 0x85, 0x3c, 0x7a, 0xa9, 0x01, 0x57, 0xd2,
             0x98, 0xa1, 0x93, 0xda},
         {0xee, 0x37, 0xed, 0xcf, 0x77, 0x5c, 0x94, 0x71, 0x5c, 0xad, 0x66, 0x37, 0xc3, 0xb6, 0x44, 0xaf}},
    };
    char err[160] = "";
    NkKeystore *ks = nk_keystore_create();
    CHECK(ks && nk_keystore_load_builtin(ks, err, sizeof(err)) == NK_PSP_OK, err);
    for (int m = 0; ks && m < 3; m++) {
        NkPspCtx ctx;
        uint8_t out[20] = {0};
        size_t written = 0;
        nk_psp_ctx_init(&ctx, ks);
        CHECK(nk_savecrypt_check_file(&ctx, answers[m].mode, (const uint8_t *)made_up_game, answers[m].file, 36u,
                                      answers[m].hash) == NK_PSP_OK,
              "built-in rows: the hash PPSSPP's code made is right, in each mode");
        CHECK(nk_savecrypt_decrypt(&ctx, answers[m].mode, (const uint8_t *)made_up_game, answers[m].file, 36u, out,
                                   sizeof(out), &written) == NK_PSP_OK && written == 20u && memcmp(out, text, 20u) == 0,
              "built-in rows: what PPSSPP's code encrypted reads as the data, in each mode");
    }
    nk_keystore_free(ks);
}

/* PARAM.SFO's own hashes, with SAVEDATA_PARAMS first, in the middle, at an odd place, with a hash
 * across the unit's 2048-byte parts, and last. Each set of keys gives other CMAC subkeys, with and
 * without the carry.
 * MUTANT: a hash across two parts is not hashed as zeros. */
static void test_sfo(void) {
    enum { MOST = 4912 };
    static const size_t sizes[] = {MOST, 2048u, 128u, 144u};
    static const size_t places[] = {0u, 9u, 1057u, 1928u, 2024u, MOST - 128u};
    uint8_t *sfo = (uint8_t *)malloc(MOST);
    NkPspCtx ctx;
    if (!sfo) { CHECK(0, "SFO: set up"); return; }
    for (s_salt = 0; s_salt < 4u; s_salt++) {
        NkKeystore *ks = made_up_keys(NULL);
        int right = 1, noticed = 1, second = 1;
        if (!ks) break;
        nk_psp_ctx_init(&ctx, ks);
        for (int m = 0; m < 3; m++)
            for (size_t c = 0; c < 4u * 6u; c++) {
                const size_t size = sizes[c / 6u], at = places[c % 6u];
                uint8_t *params = sfo + at;
                if (at > size || size - at < 128u) continue;
                made_up(sfo, size, 60u + (uint32_t)c);
                memset(params, 0, 128u);
                made_up(params + 0x20, 16u, 77u);          /* the one bound to a console */
                params[0] = (uint8_t)MODES[m].flag;
                Block hash;
                if (m) {
                    make_hash(&MODES[m], NULL, sfo, size, hash);
                    memcpy(params + 0x70, hash, 16u);
                }
                make_hash(&MODES[0], NULL, sfo, size, hash);
                memcpy(params + 0x10, hash, 16u);
                right &= nk_savecrypt_check_sfo(&ctx, sfo, size, at) == NK_PSP_OK;
                for (size_t i = 0; i < size; i += i >= at && i < at + 128u ? 1u : 61u) {
                    sfo[i] ^= 0x04u;
                    const int rc = nk_savecrypt_check_sfo(&ctx, sfo, size, at);
                    noticed &= rc == (i == at ? NK_PSP_ERR_UNSUPPORTED : NK_PSP_ERR_INTEGRITY);
                    sfo[i] ^= 0x04u;
                }
                /* The mode's own hash changed, and mode 1's made to fit: the second one still tells. */
                if (m) {
                    params[0x7f] ^= 1u;
                    memset(params + 0x10, 0, 16u);
                    make_hash(&MODES[0], NULL, sfo, size, hash);
                    memcpy(params + 0x10, hash, 16u);
                    second &= nk_savecrypt_check_sfo(&ctx, sfo, size, at) == NK_PSP_ERR_INTEGRITY;
                }
            }
        CHECK(right, "SFO: its hashes are right");
        CHECK(noticed, "SFO: a changed byte is noticed, inside SAVEDATA_PARAMS and out");
        CHECK(second, "SFO: the mode's own hash is checked too");
        nk_keystore_free(ks);
    }
    s_salt = 0u;
    NkKeystore *ks = made_up_keys(NULL);
    nk_psp_ctx_init(&ctx, ks);
    CHECK(nk_savecrypt_check_sfo(&ctx, sfo, MOST, MOST - 127u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, sfo, MOST, SIZE_MAX) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, sfo, MOST, SIZE_MAX - 64u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, sfo, 100u, 0u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, sfo, 0u, 0u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, NULL, MOST, 0u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(NULL, sfo, MOST, 0u) == NK_PSP_ERR_INTERNAL,
          "SFO: one that does not hold a whole SAVEDATA_PARAMS is refused");
    /* Not whole blocks: refused, with every place SAVEDATA_PARAMS could have. */
    int uneven = 1;
    memset(sfo, 0, MOST);
    sfo[0] = 0x01u;
    for (size_t size = 128u; size < 200u; size++)
        uneven &= nk_savecrypt_check_sfo(&ctx, sfo, size, 0u) == (size % 16u ? NK_PSP_ERR_FORMAT : NK_PSP_ERR_INTEGRITY);
    CHECK(uneven, "SFO: only whole blocks are taken");
    /* The upper limit: the largest size is read whole, the next one is refused before anything is read.
     * MUTANT: no limit. */
    uint8_t *large = (uint8_t *)calloc(1u, NK_SAVECRYPT_FILE_MAX);
    if (!large) { CHECK(0, "SFO: 64 MiB for the largest size"); }
    else {
        large[0] = 0x01u;
        CHECK(nk_savecrypt_check_sfo(&ctx, large, NK_SAVECRYPT_FILE_MAX, 0u) == NK_PSP_ERR_INTEGRITY,
              "SFO: the largest size is taken");
        free(large);
    }
    CHECK(nk_savecrypt_check_sfo(&ctx, sfo, (size_t)NK_SAVECRYPT_FILE_MAX + 16u, 0u) == NK_PSP_ERR_FORMAT &&
              nk_savecrypt_check_sfo(&ctx, sfo, SIZE_MAX - 15u, 0u) == NK_PSP_ERR_FORMAT,
          "SFO: a larger one is refused");
    free(sfo);
    nk_keystore_free(ks);
}

int main(void) {
    test_published_vectors();
    test_kirk_passes();
    test_round_trips();
    test_hostile_files();
    test_missing_keys();
    test_builtin_rows();
    test_sfo();
    printf("savecrypt-selftest: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
