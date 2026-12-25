/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 the Nakagawa Recomp authors
 *
 * savecrypt_selftest.c - what reading a save that a PSP encrypted stands on (#2577, stage 2).
 *
 * So far only the ground: AES, CBC and CMAC against their published vectors, and the KIRK passes
 * 4 and 7, which refuse a size that is not whole blocks and write nothing then. The save modes
 * themselves are not here yet. The one KIRK key is made up here; no PSP key is in this file.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "nk_psp_aes.h"
#include "nk_psp_keystore.h"
#include "nk_psp_kirk.h"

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

int main(void) {
    test_published_vectors();
    test_kirk_passes();
    printf("savecrypt-selftest: %d checks, %d failures\n", s_checks, s_failures);
    return s_failures ? 1 : 0;
}
