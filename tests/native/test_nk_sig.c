// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 the Nakagawa Recomp authors

/* nk_ed25519_verify against the RFC 8032 section 7.1 Ed25519 test vectors
 * (public key, message, signature; the secret keys are not needed to verify),
 * plus the rejections a signed update notice relies on; nk_minisign_verify against
 * real minisign output; nk_slhdsa_sha2_128s_verify against NIST's ACVP SLH-DSA known
 * answers; and nk_minisign2_verify against minisign 2 files made with a TEST-ONLY key. */

#include "nk_sig.h"
#include "nk_shared_helpers.h"   /* NkSha256 */

#ifndef NK_SIG_TEST_SIGNER
#error "build this test with -DNK_SIG_TEST_SIGNER (its nk_sig.c too): it signs with TEST-ONLY keys"
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    const char *pub_hex;
    const char *msg_hex;
    const char *sig_hex;
} SigVector;

static const SigVector k_vectors[] = {
    {"TEST 1",
        "d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a",
        "",
        "e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e06522490155"
        "5fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b"},
    {"TEST 2",
        "3d4017c3e843895a92b70aa74d1b7ebc9c982ccf2ec4968cc0cd55f12af4660c",
        "72",
        "92a009a9f0d4cab8720e820b5f642540a2b27b5416503f8fb3762223ebdb69da"
        "085ac1e43e15996e458f3613d0f11d8c387b2eaeb4302aeeb00d291612bb0c00"},
    {"TEST 3",
        "fc51cd8e6218a1a38da47ed00230f0580816ed13ba3303ac5deb911548908025",
        "af82",
        "6291d657deec24024827e69c3abe01a30ce548a284743a445e3680d7db5ac3ac"
        "18ff9b538d16f290ae67f760984dc6594a7c15e9716ed28dc027beceea1ec40a"},
    {"TEST 1024",
        "278117fc144c72340f67d0f2316e8386ceffbf2b2428c9c51fef7c597f1d426e",
        "08b8b2b733424243760fe426a4b54908632110a66c2f6591eabd3345e3e4eb98"
        "fa6e264bf09efe12ee50f8f54e9f77b1e355f6c50544e23fb1433ddf73be84d8"
        "79de7c0046dc4996d9e773f4bc9efe5738829adb26c81b37c93a1b270b20329d"
        "658675fc6ea534e0810a4432826bf58c941efb65d57a338bbd2e26640f89ffbc"
        "1a858efcb8550ee3a5e1998bd177e93a7363c344fe6b199ee5d02e82d522c4fe"
        "ba15452f80288a821a579116ec6dad2b3b310da903401aa62100ab5d1a36553e"
        "06203b33890cc9b832f79ef80560ccb9a39ce767967ed628c6ad573cb116dbef"
        "efd75499da96bd68a8a97b928a8bbc103b6621fcde2beca1231d206be6cd9ec7"
        "aff6f6c94fcd7204ed3455c68c83f4a41da4af2b74ef5c53f1d8ac70bdcb7ed1"
        "85ce81bd84359d44254d95629e9855a94a7c1958d1f8ada5d0532ed8a5aa3fb2"
        "d17ba70eb6248e594e1a2297acbbb39d502f1a8c6eb6f1ce22b3de1a1f40cc24"
        "554119a831a9aad6079cad88425de6bde1a9187ebb6092cf67bf2b13fd65f270"
        "88d78b7e883c8759d2c4f5c65adb7553878ad575f9fad878e80a0c9ba63bcbcc"
        "2732e69485bbc9c90bfbd62481d9089beccf80cfe2df16a2cf65bd92dd597b07"
        "07e0917af48bbb75fed413d238f5555a7a569d80c3414a8d0859dc65a46128ba"
        "b27af87a71314f318c782b23ebfe808b82b0ce26401d2e22f04d83d1255dc51a"
        "ddd3b75a2b1ae0784504df543af8969be3ea7082ff7fc9888c144da2af58429e"
        "c96031dbcad3dad9af0dcbaaaf268cb8fcffead94f3c7ca495e056a9b47acdb7"
        "51fb73e666c6c655ade8297297d07ad1ba5e43f1bca32301651339e22904cc8c"
        "42f58c30c04aafdb038dda0847dd988dcda6f3bfd15c4b4c4525004aa06eeff8"
        "ca61783aacec57fb3d1f92b0fe2fd1a85f6724517b65e614ad6808d6f6ee34df"
        "f7310fdc82aebfd904b01e1dc54b2927094b2db68d6f903b68401adebf5a7e08"
        "d78ff4ef5d63653a65040cf9bfd4aca7984a74d37145986780fc0b16ac451649"
        "de6188a7dbdf191f64b5fc5e2ab47b57f7f7276cd419c17a3ca8e1b939ae49e4"
        "88acba6b965610b5480109c8b17b80e1b7b750dfc7598d5d5011fd2dcc5600a3"
        "2ef5b52a1ecc820e308aa342721aac0943bf6686b64b2579376504ccc493d97e"
        "6aed3fb0f9cd71a43dd497f01f17c0e2cb3797aa2a2f256656168e6c496afc5f"
        "b93246f6b1116398a346f1a641f3b041e989f7914f90cc2c7fff357876e506b5"
        "0d334ba77c225bc307ba537152f3f1610e4eafe595f6d9d90d11faa933a15ef1"
        "369546868a7f3a45a96768d40fd9d03412c091c6315cf4fde7cb68606937380d"
        "b2eaaa707b4c4185c32eddcdd306705e4dc1ffc872eeee475a64dfac86aba41c"
        "0618983f8741c5ef68d3a101e8a3b8cac60c905c15fc910840b94c00a0b9d0",
        "0aab4c900501b3e24d7cdf4663326a3a87df5e4843b2cbdb67cbf6e460fec350"
        "aa5371b1508f9f4528ecea23c436d94b5e8fcd4f681e30a6ac00a9704a188a03"},
    {"TEST SHA(abc)",
        "ec172b93ad5e563bf4932c70e1245034c35467ef2efd4d64ebf819683467e2bf",
        "ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
        "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f",
        "dc2a4459e7369633a52b1bf277839a00201009a3efbf3ecb69bea2186c26b589"
        "09351fc9ac90b3ecfdfbc7c66431e0303dca179c138ac17ad9bef1177331a704"},
};

/* The Ed25519 group order L, little-endian. */
static const uint8_t k_order_l[32] = {
    0xed, 0xd3, 0xf5, 0x5c, 0x1a, 0x63, 0x12, 0x58, 0xd6, 0x9c, 0xf7, 0xa2, 0xde, 0xf9, 0xde, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10
};

static int g_failures;

static void check(int ok, const char *what, const char *name) {
    if (!ok) {
        fprintf(stderr, "FAIL: %s (%s)\n", what, name);
        ++g_failures;
    }
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

/* Decodes hex into a new buffer; *len gets the byte count. NULL on bad input. */
static uint8_t *decode_hex(const char *hex, size_t *len) {
    size_t n = strlen(hex);
    size_t i;
    uint8_t *out;
    if (n % 2u != 0u) {
        return NULL;
    }
    out = (uint8_t *)malloc(n / 2u + 1u);
    if (out == NULL) {
        return NULL;
    }
    for (i = 0; i < n / 2u; ++i) {
        int hi = hex_nibble(hex[2u * i]);
        int lo = hex_nibble(hex[2u * i + 1u]);
        if (hi < 0 || lo < 0) {
            free(out);
            return NULL;
        }
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    *len = n / 2u;
    return out;
}

/* S' = S + L in the signature's second half: the same point equation holds,
 * so only the S < L canonicality check can reject it. */
static void add_order_to_s(uint8_t sig[64]) {
    unsigned carry = 0u;
    size_t i;
    for (i = 0; i < 32u; ++i) {
        unsigned sum = (unsigned)sig[32u + i] + k_order_l[i] + carry;
        sig[32u + i] = (uint8_t)sum;
        carry = sum >> 8;
    }
}

/* ---- minisign ------------------------------------------------------------------------
 *
 * Real minisign output, so the format is checked against the tool the owner signs
 * releases with, not only against this project's reading of it. TEST-ONLY: the key
 * was made for this test with `minisign -G -W` (minisign 0.12, the newest release,
 * Windows x86_64 build) and its secret half was deleted after signing; it signs
 * nothing else and is not the update-signing key. Both signatures cover the
 * 105-byte checksum file below, once in the default prehashed form and once with
 * `-l` (legacy). minisign on Windows ends its lines in CRLF. */

static const char k_minisign_test_pub[] =
    "untrusted comment: minisign public key D0A699A2C54C0C9E\r\n"
    "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81\r\n";

static const char k_minisign_test_message[] =
    "2cf24dba5fb0a30e26e83b2ac5b9e29e1b161e5c1fa7425e73043362938b9824"
    "  nakagawa-recomp-0.0.2-windows-x64.zip\r\n";

static const char k_minisign_test_prehashed[] =
    "untrusted comment: TEST-ONLY signature for tests/native\r\n"
    "RUSeDEzFopmm0IiX23jdEjzmTHOAw6AfJC98fPtQU+kDZ64h1gF5D9wc+Pn85CUmfAegosjtlzFrlH9svmOykGUu"
    "uxM9Zs9aRQY=\r\n"
    "trusted comment: nakagawa-recomp 0.0.2 windows-x64 zip checksum, TEST-ONLY key\r\n"
    "SsnFMq8GKumiLOR/M6CeTgj5Ctxz+fXvZozm4UZZU7+lTV/lF41uuuegIOGzMOGScgx0k1gM/1tHvzYZNnwLAw==\r\n";

static const char k_minisign_test_legacy[] =
    "untrusted comment: TEST-ONLY legacy signature for tests/native\r\n"
    "RWSeDEzFopmm0Lr40CootHEj/wZzyjl/S153q4mVrlBHYguSVxMUVu1BVZSzi8y/mERJ+AEzBDfOZ9vUB1crwxYI"
    "aVeE4ov7YAQ=\r\n"
    "trusted comment: nakagawa-recomp 0.0.2 windows-x64 zip checksum, TEST-ONLY key, legacy\r\n"
    "oFNkHnhMFNeC9K/K+VFnkDUA8jP2J8siZok/+wu68GftlsWqlJd914riAow1cApDFgkuAT/9sNXaY6Owrn9BCA==\r\n";

static NkMinisignResult minisign_check(const NkMinisignKey *key, const char *sig,
                                       const char *msg, size_t msg_len) {
    return nk_minisign_verify(key, sig, strlen(sig), (const uint8_t *)msg, msg_len, NULL, NULL);
}

/* sig with the first occurrence of from replaced by to (same length). */
static char *edited(const char *sig, const char *from, const char *to) {
    size_t n = strlen(sig);
    char *copy = (char *)malloc(n + 1u);
    char *at;
    if (copy == NULL) return NULL;
    memcpy(copy, sig, n + 1u);
    at = strstr(copy, from);
    if (at == NULL || strlen(from) != strlen(to)) {
        free(copy);
        return NULL;
    }
    memcpy(at, to, strlen(to));
    return copy;
}

static void test_minisign(void) {
    static const char *const sigs[] = { k_minisign_test_prehashed, k_minisign_test_legacy };
    static const char *const names[] = { "minisign prehashed (ED)", "minisign legacy (Ed)" };
    const size_t msg_len = sizeof(k_minisign_test_message) - 1u;
    NkMinisignKey key;
    NkMinisignKey other;
    const char *comment = NULL;
    size_t comment_len = 0;
    char lf[512];

    /* The key: the whole .pub file, its base64 line alone, with LF line ends. */
    check(nk_minisign_parse_key(k_minisign_test_pub, strlen(k_minisign_test_pub), &key),
          "minisign .pub file parses", "minisign key");
    check(key.key_id[0] == 0x9eu && key.key_id[7] == 0xd0u,
          "key ID read in file order (shown reversed as D0A699A2C54C0C9E)", "minisign key");
    check(nk_minisign_parse_key("RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81", 56u,
                                &other) &&
              memcmp(&other, &key, sizeof(key)) == 0,
          "the bare base64 line parses to the same key", "minisign key");
    {
        static const char *const bad_keys[] = {
            "",
            "untrusted comment: minisign public key D0A699A2C54C0C9E\n",
            "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA8",     /* short */
            "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81A",   /* long */
            "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA8!",    /* not base64 */
            "RUSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81",    /* "ED", not a key */
            "RWSeDEzFopmm0LdwefFMjtRkQtZckksdhfycG9vMHzmHiu5pl16/wA81\nmore",
        };
        for (size_t i = 0; i < sizeof(bad_keys) / sizeof(bad_keys[0]); ++i) {
            check(!nk_minisign_parse_key(bad_keys[i], strlen(bad_keys[i]), &other),
                  "a malformed public key is refused", bad_keys[i]);
        }
    }

    for (size_t i = 0; i < 2u; ++i) {
        const char *sig = sigs[i];
        char *bad;
        check(nk_minisign_verify(&key, sig, strlen(sig), (const uint8_t *)k_minisign_test_message,
                                 msg_len, &comment, &comment_len) == NK_MINISIGN_VALID,
              "minisign's own signature verifies", names[i]);
        check(comment != NULL && comment_len >= 49u &&
                  strncmp(comment, "nakagawa-recomp 0.0.2 windows-x64 zip checksum, TEST-ONLY key",
                          49u) == 0 &&
                  comment[comment_len] == '\r',
              "the trusted comment is returned without its prefix or line end", names[i]);
        /* The same file with LF line ends (minisign elsewhere writes LF). */
        {
            size_t used = 0;
            for (const char *c = sig; *c && used + 1u < sizeof(lf); ++c) {
                if (*c != '\r') lf[used++] = *c;
            }
            lf[used] = '\0';
            check(minisign_check(&key, lf, k_minisign_test_message, msg_len) == NK_MINISIGN_VALID,
                  "LF line ends verify too", names[i]);
            /* and without the final line end */
            lf[used - 1u] = '\0';
            check(minisign_check(&key, lf, k_minisign_test_message, msg_len) == NK_MINISIGN_VALID,
                  "no final line end verifies too", names[i]);
        }
        /* The message: one changed byte, one byte short, one byte more. */
        {
            char changed[sizeof(k_minisign_test_message)];
            memcpy(changed, k_minisign_test_message, sizeof(changed));
            changed[0] = '3';
            check(minisign_check(&key, sig, changed, msg_len) == NK_MINISIGN_BAD_SIGNATURE,
                  "a changed checksum file is refused", names[i]);
            check(minisign_check(&key, sig, k_minisign_test_message, msg_len - 1u) ==
                      NK_MINISIGN_BAD_SIGNATURE,
                  "a truncated checksum file is refused", names[i]);
        }
        /* The trusted comment, changed by one letter: only the global signature
           covers it. */
        bad = edited(sig, "windows-x64 zip", "windows-x86 zip");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_BAD_COMMENT,
              "a changed trusted comment is refused", names[i]);
        free(bad);
        /* The untrusted comment is not signed and may say anything. */
        bad = edited(sig, "TEST-ONLY", "ANYTHING!");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_VALID,
              "the untrusted comment is not checked", names[i]);
        free(bad);
        /* A signature that names another key ID. */
        bad = edited(sig, "SeDEzFopmm0", "SeDEzFopmm1");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_UNKNOWN_KEY,
              "another key ID is refused before any check", names[i]);
        free(bad);
        /* The right key ID on another public key. */
        other = key;
        other.public_key[5] ^= 0x01u;
        check(minisign_check(&other, sig, k_minisign_test_message, msg_len) != NK_MINISIGN_VALID,
              "another public key with the same ID is refused", names[i]);
        /* Malformed files: cut short, garbled base64, missing lines, wrong prefixes. */
        {
            /* Every cut that takes more than the final line end. */
            size_t n = strlen(sig);
            for (size_t cut = 0; cut + 2u < n; ++cut) {
                NkMinisignResult r = nk_minisign_verify(
                    &key, sig, cut, (const uint8_t *)k_minisign_test_message, msg_len, NULL, NULL);
                if (r == NK_MINISIGN_VALID) {
                    check(0, "a signature cut short is refused", names[i]);
                    break;
                }
            }
        }
        bad = edited(sig, "untrusted comment:", "untrusted_comment:");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_MALFORMED,
              "a wrong first-line prefix is refused", names[i]);
        free(bad);
        bad = edited(sig, "trusted comment: nakagawa", "trusted_comment: nakagawa");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_MALFORMED,
              "a wrong trusted-comment prefix is refused", names[i]);
        free(bad);
        bad = edited(sig, "Fopmm0", "Fop*m0");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_MALFORMED,
              "garbled signature base64 is refused", names[i]);
        free(bad);
        bad = edited(sig, "==\r\n", "A=\r\n");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_MALFORMED,
              "global signature base64 without its padding is refused", names[i]);
        free(bad);
        {
            /* An extra line after the global signature. */
            size_t n = strlen(sig);
            char *longer = (char *)malloc(n + 8u);
            if (longer != NULL) {
                memcpy(longer, sig, n);
                memcpy(longer + n, "extra\r\n", 8u);
                check(minisign_check(&key, longer, k_minisign_test_message, msg_len) ==
                          NK_MINISIGN_MALFORMED,
                      "text after the global signature is refused", names[i]);
                free(longer);
            }
        }
    }
    /* An algorithm minisign does not define: "Ex". */
    {
        char *bad = edited(k_minisign_test_prehashed, "RUSeDEz", "RXSeDEz");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_MALFORMED,
              "an unknown signature algorithm is refused", "minisign");
        free(bad);
    }
    /* A prehashed signature relabelled as legacy, and the other way round. */
    {
        char *bad = edited(k_minisign_test_prehashed, "RUSeDEz", "RWSeDEz");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_BAD_SIGNATURE,
              "a prehashed signature read as legacy is refused", "minisign");
        free(bad);
        bad = edited(k_minisign_test_legacy, "RWSeDEz", "RUSeDEz");
        check(bad != NULL && minisign_check(&key, bad, k_minisign_test_message, msg_len) ==
                                 NK_MINISIGN_BAD_SIGNATURE,
              "a legacy signature read as prehashed is refused", "minisign");
        free(bad);
    }
    check(nk_minisign_verify(NULL, k_minisign_test_prehashed, strlen(k_minisign_test_prehashed),
                             (const uint8_t *)k_minisign_test_message, msg_len, NULL, NULL) ==
              NK_MINISIGN_MALFORMED,
          "no key is refused", "minisign");
    check(nk_minisign_verify(&key, NULL, 0u, (const uint8_t *)k_minisign_test_message, msg_len,
                             NULL, NULL) == NK_MINISIGN_MALFORMED,
          "no signature is refused", "minisign");
    printf("nk_sig selftest: minisign signatures OK\n");
}

/* ---- SLH-DSA-SHA2-128s (FIPS 205) ------------------------------------------------------
 *
 * Known answers from NIST's ACVP server (github.com/usnistgov/ACVP-Server, revision
 * c719d09ba78c58c8a2083f0967c23fafb2e088bc, gen-val/json-files/SLH-DSA-keyGen-FIPS205,
 * SLH-DSA-sigGen-FIPS205 and SLH-DSA-sigVer-FIPS205, internalProjection.json), the
 * SLH-DSA-SHA2-128s cases of the external interface with pure (not prehashed) signing,
 * the interface minisign 2 uses. NIST's signatures are 7856 bytes each, so most are kept
 * here as the inputs that produce them (the secret key, NIST's additionalRandomness,
 * context and message) plus SHA-256 of NIST's signature: the TEST-ONLY signer must
 * reproduce that signature exactly, which also checks the signer. A modified or resized
 * signature is given as the one byte NIST changed or added. Case 256 keeps NIST's whole
 * signature. Hex is lower case.
 *
 * Source: the National Institute of Standards and Technology. NIST's terms (the
 * ACVP-Server README's License section at that revision): software developed by NIST
 * employees is not subject to copyright protection within the United States; copies keep
 * NIST's notice; modified works say what changed and when; NIST is acknowledged as the
 * source. Changed 2026-12-07 as described above. CREDITS.md records it too. */

typedef struct {
    int tc_id;
    const char *sk_seed_hex;
    const char *sk_prf_hex;
    const char *pk_seed_hex;
    const char *pk_hex;
} SlhKeyGenCase;

typedef struct {
    int tc_id;
    long edit_at;              /* -1: NIST's signature is the signer's; else the changed byte */
    uint8_t edit_value;        /* NIST's byte there (one past the end: an added byte) */
    size_t signature_length;   /* NIST's signature length */
    const char *signature_sha256_hex;
    const char *sk_hex;
    const char *addrnd_hex;    /* "": deterministic signing */
    const char *ctx_hex;
    const char *msg_hex;
} SlhSignCase;

static const SlhKeyGenCase k_slh_keygen[] = {
    {1, "1010a04fbdbbe331ef54e52b4e58bcb0", "0a7334ac5998af386cd155d989d6246c",
     "50db57e8f03f02b7c670e4611f07c8cf",
     "50db57e8f03f02b7c670e4611f07c8cf3c91e93cd3e8586312337465d64b2056"},
    {2, "b7b737f12b3126a62c1ab73d2ca01ade", "c2167a2459932e6ff8f10367f8467f46",
     "9f564c6ab55a5f663f8bc049666efc89",
     "9f564c6ab55a5f663f8bc049666efc896b21acb2abf1d74e993fc76e06db1962"},
};

static const SlhSignCase k_slh_siggen[] = {
    {160, -1, 0x00u, 7856u,
     "174d85454652fac6a43517dbc38012de37acf14ff603291ba754d46c4a0cc83a",
     "ca58593f2303fb6eaf4784ab999f13da13a87cae95364fb9a5d11bcfb9967396d4e33a6b717c95b9248fba2ecdda072e"
     "e8640389b0c5cc723bd07642f59f6357",
     "",
     "ebee60c0e22046d478968a115c54ab447b1d8a9407d634da348b1b8659272d1502ae626c7f3a609e3a0072e3db9b8a7f"
     "38f5f053f200b14e5bdffa42bf80d4eb7a66ac",
     "e7"},
    {474, -1, 0x00u, 7856u,
     "a4907ba3b95b01ad46170e4810fa4928afe8b4098fce595dc63c7d509594a5a7",
     "4085aa627900b840e149131467ee210a349db60ad221a61d8f30c278b6219822a7c2591c9210fdff46aef06a5e85c67c"
     "37e9650533d3d5031144007de6e0661d",
     "6caf778985eb529567f28e9aa0c9e482",
     "265c4f768725885441a70c6e3de2d2cb18e56ac77ae4c4739eb27bb6dae931d526249bfccc1b89d776f16d495ef047e3"
     "a96884d19f",
     "0b"},
};

static const SlhSignCase k_slh_sigver[] = {
    /* tcId 258: valid signature and message - signature should verify successfully */
    {258, -1, 0x00u, 7856u,
     "417b3242f36fdc9bb6f9058c9e67d5fa394367877b321daaa83f0af1717e3004",
     "b2fdc3cea8de8fee12b71a0e483623b43706d4d7fdabc5bc9aefb02a53cb8ae8946cc074c7820b5c8f33fe39ec724f18"
     "c0385d658e74151f314dba668cdf9a01",
     "4e73eb026b1717c63d88a062e4cef761",
     "6e7f355b8df38979e40a13edbcaa357c2c71874ad4fbdda772f5e16e85958e99c15e6b64b06f64d5bebffe49be89bc1f"
     "f726f77368b8c0dae4e5cbf1c94739e353d27778c92ca224e5ef0395d6c18c3ee7abb6bf78e26c38d73491539349c5c1"
     "55d40a4bc8a3caade67055d4f1980f75385f3a8f098eb75e1e3f1b94da89943ac4f52de537c59d223abf4e2f408a77f3"
     "c96bdc28838ab782b9411065c5056c349f965f698bd8e01587be19c01171a02ea5e19946be34d1235eb8bd18da25e054"
     "7f60a1e1b91dd463b29a5c55ad153b7759eb8ba659ec9541",
     "7818865f3b93afe414c6d64de9fa1a3087f3335375493ce518f9ab890af51b56ad8adcd34e5c56e5edd29eeafb547005"
     "75959b744342cc54ecd4bc92789db6b2b0d1a15aff8fc623687696429d29b9d58b2327c1a7cc284fe5db63147fbf5b83"
     "143b13b529fc289c5642416b92b12f4fe93b52d421cbeec487cb57282b1d66a9e128f4cd79a310def8488c9690af1a3c"
     "048f32e5693dab08098c583ada21e4e3d9d11aaced33df1b21bb12ccd4f750df05314910003f7bfcd4e10158be32990a"
     "15618de08f1f6e4d9f3225e43a80ea0ae4166d742bf94466b1a9cb5b817f4e46a04c4dbf0134f672a6750a45a62da6a0"
     "3d82d70c793a5662208f15859214c2aa78cb11e020288dbb23e6af825c65f6c72f5e704429c612b22d6de78ef01a5956"
     "f767aa9cf4d6feaec700d38bec84d0081e059feb6aba11236706b71ed754bcf7729c062c6d14cccf49dbfe3bea79b8e4"
     "8cbfe3ad11cbf2fd9418b0c1a5478ac63cbd05a5685dc701b2b1b75db7a53b18c75c66611af8b477416e8934167f8000"
     "38b6e025917f40f320fea5c543336c1d4dc7402648c37d1de39625a950e8ff5877fa9124c388df0782ae259715970e66"
     "17d91d16d8f7fac9dba4ae7187c3a14696bb5d519a84f76add181d428d58c19107ac6cf12e9514d44b2ba8bbf2bc20a0"
     "f1b2f0d728161384cb4babeccc45f58360a02da76492f986938667ad08c3b58904ea8883db22313554d184271ba75ab2"
     "d9b17fa845258a7935cbf95a4c67554f73c79426f8ce34df4973ccee0c2e528de0b3145e1329509910805110017ba920"
     "bf90566d353b66ed0f92d296be9bfa87dcfbd5f58815e0ca35c9625ebc44721b0a8b8a06b62e88b6a99c74f3f3866273"
     "df0e547396b3ac4a960d9cbef10f8a8386c51d210ed995306f6ca9345f76d7d187536e46c8f8e127ac98e04c5ff72252"
     "d1d46acb58eac64e551c6c77db58e37659fbb513625b57f190750bd528ea4ddbe4858d43ed30cd3d67d0a220ea719db8"
     "6e0836acd306d85e1758fb25282e1ef73c56e97911517f8fa7891a3ab96e498c9b330347e28a32cdfe9e"},
    /* tcId 254: modified signature - SIGHT */
    {254, 7855, 0x57u, 7856u,
     "24c66128ef4c24355bd34d205eb2cf4ea1f521f8be1bc1b0c89cb66620772bcb",
     "728765ba40288715f2b6139577de454720cf4ce33f692894d724eb2b7e015ea3c61715c83f860a46418a312d8f246c34"
     "d6b12d388683cfb89a6efa79edd8fa0e",
     "dbd17c09af4c76a633d73a11789f71b9",
     "bc0f3b98625f4166e972c83fea3c99ae11a2f6194ede44d6248017d6564d5322c647646dbb949ed2eacae7f3239a264b"
     "ad905fccc13701207df72d01312c30d165ecda1087473f706fb8504ffec1",
     "cd51814902871fb90ea058ecb5fa050d8a3b19e6b5f1eba794af177e85d0d85a0c32f1320fbc674ab81bddc6b81bf756"
     "eff58828a90bf3bf83900569d1d7d4eb671107ac50f4031263c3f2a8b06f379a19e9565abb3f6b14de422612cecb0daa"
     "c38d35f0b5103f464f43671420d201aaa2d435df8298799c01bdbc903a5356cbd7137ab21ada6e4ec8d9f235dc6dd29b"
     "d361652597e5bd3e3f50ca245f071f42794381f36dd40c07f9ccc440d7b9edcce21c985996cf0f5906e88626e2671a8c"
     "19caeec939b4b76bbbfbf4a63ec427c676ad8b7a94390d680cbba82540c803ed720304fe80637a6e962d93a3371c14ae"
     "0dc7eee5558d901ec86e2db3234e994e9e2cc25373348e6593e1072558d5d7396fcb73da16a11a345778320ec90d4f9d"
     "52eb780e56837a80a105876fc2e796fb7df6c172ebec3a163a18d7edb5306a1a51c90defd05430303e5ec650b8554d2f"
     "65e73e3428a0665fda486386b4b8df685640c40f16fce2bc2ae913524c145f9e9e8ba59498c15b16d823ebb3105a1951"
     "b1126518f3ecba0a7cd6f583b73f83c5fc74e0cd0a907bbb58b8fcd1075f931f6cca91d0d95c127f59af25137db3ced4"
     "f5f212a37a861c43e33f74056c14baa1ea7237851479b70f185a5426d35efbcdbd68e6c1007d92a350a649916b2adaad"
     "d6f87178818c3ddcb313210c296ce92cd1e03047c2909a5beab81151556b2239677d93bd8accadeeafa9529bd97c5c62"
     "f79efd8e63412b69b6fc442f7aec8506aefa8986cfe0cbce6e9389eefa50572fe78c3dda71d133f003629e569a1c8138"
     "974ceb30ac43ee35796f5f97322fcc5452df4bfc241d539a2b35cabd16453ece2bbb1ec7a4a90e338862f8c46b5e25ce"
     "20b49bd9eaadf3b6148fdaba7777977134cbf657fded08edb836a918d3672a05ef4134aeb7729921121cb4ac97c76932"
     "7acb2c9564150f5562524b84cf06d2c83c7281e0a9123d60615b6c0d426a4004ba791ea52f66787122dec0f4d3fb7c7f"
     "29f617d8cb24ab99705bfcdc86313323471f7f4c86fbbe544a4d0555acaebc5e38f33f758d88233ac5a4a0eebbc3be27"
     "336da38f59b472686ba560ef5f703e114ab8a045596690eaaed901f8632afaab3c64c6ebc00616d83898dc1e73d214c6"
     "9d0419b56efb8cf9586396708cab0148c4d4c17337dc16636d0e40e660e84e454a8ea46573be7ffdd8fdc7d76a84e679"
     "7f3c07c1175e5441698c73eef865f71f3a01f473248085cb95d8d28c1e80f0e1fc394b570889463e01c9e5f88915d5ab"
     "89e5575b65e3b3cb940f4a5d9d560a4f84fc03ce108005925c5a57d74b19dbe0356fe229cf75de00085cd80e1ba29958"
     "a0301264f60b1b6b0e27d044e3bb276c1e66ff37afab809761f9d92bec14b92c9e3b937286f94734a791d44f0c3ffae1"
     "87c423d5ce389333a3985e3d3fc2fde377dd83dd9cae31413cce6f43df232fbf3719edeaf8310922182f21b73b830216"
     "d5b4733cff31fa75ae1b06d85aac63c55099c142d8d398eb19820f9724e05c43a6caf043e88058f85cc6bd901c23a528"
     "c7459797c6a9e0c5f85cbc5829563b6cab23fbffd52a0ae83187ecb9989047d6db38ee5f4c0866a2cac56ef3688a8048"
     "7f552163f98061b5a5e4a02d4caa8b664f25e2a99fbbc2cd87f58036e0afccd2b5386423f697fbbde28e1a0ed5ed974a"
     "fb4ea2355c3581e47918fbf53d4343c0f2761be3f486b5f25b3edf219f3be582eabd79246fbf48d01c59aaac8957fcc1"
     "afba4abb708107757312f5a5059e3d24c4844c3a05f37a3d318b65fcfc280450e3e4bfdc60a90736f77e17eafc7a5b82"
     "55a6d58ea7e0a66e97aa6477b8fff48bfcf21f612092cb9913f41aab6111e796021efcf0b401430346e06f2b431a2a12"
     "2a79fbe4115ea05297898febe3ec4f06d5a891e3121e04f8d631bfc1e56223a3dffe97b118bc3f94010e0fb8f91a3405"
     "a1558d66bd0a10c22a13a150f3a161a742890518f2f05b630e4eed22e12f0c7881b3634609652ce4168aa273204ee3ee"
     "31f0e80592b6b9049b97cceaee274ccc87c19ed69092972a8f97cfabf5f7fadb38dc4a2dfc94392089f3d8a190bc7ce5"
     "35976b1a291cca7b1de499ccd642f874385ca66b0d8164f2dbc8f25b0eb50f2963a5edee6b3337df4757af618615e87c"
     "4ee7569fe5e08b2386d64d60fb12d3cc4520e2bfbe465b8ffc8c4b99a5eac92928ee6de182554a4565ac34c7c2336b93"
     "f1544b503f116abbc9d8f53026f1d0bb9d0f9466a5c520917121d129022467f1bc718b75a56739bd5512a7a3e7bb6736"
     "d637eb292527047cc9f1b778cec0ce707bdceb8d28a6f28939ba8eaa42ea8329999fead194e3cea8ffb31c98f07277e3"
     "bde98d6ae401d6c008800df4cf0430e58aa8eb46a38b590947d08efe67fb0947ae5dae72cf0ed184e58e5deeec15788d"
     "b28394faba25416b5b5c78b685bc4f666efa0a4892e2691ea2a56be5f7b565c08714bbb6617842b8a64054382c742a51"
     "7354a352d6ffa26d3af573fcdde7acb095a52ab00dc2ba124de0483450a31415a149cca465fa66b1c4c8791c8b8f98ee"
     "75a5dc4089cc9a40f9094d3cb16736b411fe8c76d5225571e6b47ca802b41b9b1cf99c865826132dc0a2c6bb6c4c6541"
     "717bd0a62bb5e7112b34669df95be2c0c4ba8817a8a730e2a4b72cbd3481a64d527603e474e055a510442e8808b8e5ec"
     "5ffa3c1399b8b775604487805bf85659bc6f56de4741ba01cd22cf601d90272c3887b58adb63bca8544b262fe223c8e0"
     "a44b192fe51d741485187656600cc187736aa423d8fba5d59f3bfcbc5640194378306cde189a96dcab8d8680395ce451"
     "087c6ffc674110112a31ca7bf91fa20b99afb2455dc903e3660b64e80cd00769b7f5dbf84cb2f32b75c9a81c7efce80f"
     "76925140c59b46e475bbaf5a6c85dbd34d4878e12e189eeaef78e0a4ad799e1565d06ee7a354b22fd70a11ea9de3a355"
     "6e56951d124de0e57af49478ca1eee87a64c3d10db4929e2658a2f0ffe18de84f1abc29c004462a3e14a31cd3718b907"
     "1a0f037c67940130f3956174f1c12fabc1cb9184250896a9c8a4a5dc7a1c78c7ff20d02dc4a050822fe8a597ed2a4886"
     "27abe9afe0b927ea3dc71cb7173019982d4f9f39475757ab7b713d4df3d470e55cbc0d93b5a5179e5a18841b4ccbf36d"
     "35996b5e10a542343f9f55f7588203c2e268830a9d4f3299aeafde8a8b964ad16996cff696534ee0c7abe2e73fc54e38"
     "a210b1969c5c03059002b15e850adf228694bda6baa5d394ff2067a155c29b5f0d63946bb8d165263c8a9c69e74d002f"
     "4c38a9db255c9c367c6a67028340902c6c99ab85392b5a306fe30357dc4fff6722ebe1e5ee08f9b9e9cd971201d50940"
     "e278b9e7b4221a2d1d98e31e158504137d69d88d8072a425805fa8535978c8530119dce0627cd0fa796158932e791991"
     "21f08aca290b59bf591b64841d948f762b12982e16250408330199da31fe41e5e4c5e8e8eef4669948f306668503fc12"
     "3c8a916f5efd5609d979be8fa5a2b26082e98819a6cb00bd82f72c6d2fdd81f1903e7ce45ec3ce6dde8eb3eeb1e89074"
     "60364406f58d51b86ef0332d6a35988d67707736161396c6f07ea6f7846eaeb52496a2c76ae962087493f7f489beeb85"
     "86375d5f9db50b03fdaef05795c54b66e5bdec55ba1ec4c5d015eb22179474e0d53cbdcfd5937210ec5de62fae321d5f"
     "b50f89fe9fc1c1440732f310c5f860e4dd9f89b32501756ebb8b177c63ccf8c325b01a777852805fefe3d14a022e9c03"
     "d949fca7f54310d08601511f21b127d97df53e62fc3a2dda467ff736d2fc6f0cab382d8aa675b9641217b2a62cc6dfe6"
     "19a347713b473b07d4a21cafa723e739a77de60098417cc4677aa93841027c632f9e59b935178a9139c5cc233a21debc"
     "4ff3a8a9290f85735d7c89c6d974cca0c556d086e0362c50260f101eb4da41f14083ad0ea242b9ff253af06267b1a049"
     "e480fd7b121f3ffc014bebe30eabad4ddff1787abdb121c2d2e2a520332e9b12f21ec9622820e2b8fd6abfc3058ce2cb"
     "5a239102c49367ade3259bf4d73d67c10ef06ff176077170f43c0e255e04e86dd77d5d9af0aa02620f3f6a9990d6f40b"
     "901ec8edf9b948b7be81adc7f677ed4dbf2ccbcc48f7dfd7de69aabfbf2ff2a103049d4c51a79aa24aa692d081e1cbba"
     "fe29c98377f70f2e6a1995945b925d50512ea8c132ec7688af43c458264af073fd06511d8043cfabc6cf38c83049e50e"
     "feb81a7154c9c1504749c647a3d5fea2e1c5dd41a15c086ba0fc8af33dbdd2768a672e24ecd239db48f37a88af6fa751"
     "c3758502c070762ddc07438da40944c1d276b74a26c11867c89eb11889e572e4892ffc817ea4ed41b255e605390179fa"
     "0c046e22533180c0f704a7adb12982c30c7d8e1d0350c541990a7ca7820f6b704b63410ca87f61184d00d244e5864c2f"
     "fc6814a571c55d4d1017a1b44acdc0c9488d33fe587f2b212200e2619ed5583abfc67443d9b4fd7e629a8bd4a083192f"
     "6271193ec00cf571abee596f43c0e89beb423863fd233a62cbf40a4ef0d60f7b6f26218671437df72a72661417c9736c"
     "e87caab0ff885683f78b823e041fe311027038b72cd01896f337ec54a632ee4d320e6ed4e712eca7dd4e5789d9702f16"
     "c60c460516a67b565092c2eb3034d24f155baf3336a91e49764e5da7266928b5231d88788103a9e242a47e055b62f63b"
     "f67df3022653334e85c809c088bdfacf981d4e276fc8cc085ed5866af8a3117f0fe5652138c0d37244f8414e0c07b7c9"
     "0f76a96ce206205b9f2bc2f9c57846"},
    /* tcId 262: modified signature - R */
    {262, 0, 0x32u, 7856u,
     "7b1be5f9ebe881b16360bcb0805a8248c21eddf20fe7434482494ffe1e581987",
     "711668eee50bb08386d4a2c02e3443f28ee19efbd6f56daddbc98cb953728c5d5e4ea294b2614823bfae5101189aa515"
     "695daed43992ac161001222631a9fd8c",
     "9adc55d07bfc5e9c6ec051bc8aced8b6",
     "e64d482516c98017f65a71a733860d13b65b27c07ebc2aef7953afb459df615435d4",
     "62a74d3b6bc29cd48ca5ecd7ef1d75ab9bec220e8b49f59661818b1deb82005d7e22a482bf52474ace0a051f85dad43a"
     "d2456261b1b4f7062a0c8eb20c6bde92c571b2c45847f1fe4dd4c3824f1fa2f0349888ca15c5cf30e7fccab051951f92"
     "8d553f27cb09d35a10772681e5de02f4bde0472bfd6be704997dcd2ba201767455a86152145fd07bc48635fcca68aeb4"
     "276cb1c809743beea753879c8497e14674f1e993932a616ea851a0385a8f58201952c38347eb653f3cf47c76ce79cd65"
     "bf908c2288c707eaf0f9b36fb477e324c9561551fda0d60113725b9a1451675cc055b03db422762fa4c0231dec79b298"
     "8f91c836d58dba6fcd4145fff6abaa1416a0e8661072b6928cebdfb80fa34258725245bf667efca9bbc0b06ab4031a84"
     "7833c12fd224ead5512eb4d23776307eabf902112f2348d7cfbb8afa4807c041be172f4021ee52746375e3ae56cb6446"
     "bbf8727444d99ba774e21d24994e4a34dc0b9e9cbdec761e6e47eacacabcbaecdf2349923b9c4c5cb4ec2c980cc0bc4e"
     "3fae6a10b8446a058aae1191354f94a17b29e5559c89e2471c57e128f101cc7fd8201a5e5d3516c579e61c1ee368b395"
     "141e99d940956e5a0cc846cf09e4eba6ccf5fae9e4a8bf140325ea0be4ef0f6226eb0cdca79874d209ff071d4a19ea64"
     "f1000df3cbda8020fa4171b567785914e691e8f448dca7d9e9c6c365c9ba5574da52833d03f6f40fdf54b94f725d99cd"
     "64d0d8a08ec5b6753d10eabfe96074b390e3130045bee5bf3177bafe51e4ead385acc63e6ee658ed53c9fbe8b525869a"
     "520b335c311f7a2b0e4786e7b30a3f39f99fe56ffac7bfc440441fc0e9f306b85e6d08911de4736b1cc0052daa983273"
     "8ae4dcbbdee4075b9c5140a48a97ec1474317fe57dc91dd65bc35402235b1580e9aa57d5087be9de53865a3bbace2f71"
     "c32989c0191b1ee1b9e536c8c35ae1f68cfa73b908af3efef199019baad7bb928b175c0552a27b5c6460844779db7754"
     "2105137660bb891f2edb62957782413e2cb0a33aaf03fca071d47591cf6dd9542e791eec16e8422f520c084e42ec30d9"
     "f153b45230a6cd3ff2295ea3eadb2c3729a582a75c3392e002d4e07d43eec9cf775f6dfba502f9b0207a20a8c9450333"
     "894c3c0bbca7395f4f59552a57eeb912d128e8ee0eb58465b13e4f9592e13a58fe386bfd009bf8604e7bb02968abef70"
     "0fb389039d026bf4493da6b40888da0082bdd5465fc9c55b2b86f07aaacda258f3571d6de1bd15d47ecac7c6f623e63f"
     "f55bf70a03e3c82d206ac1b3d6eabf10039dd8efc7d05b7ac8d92a27f7e6c5ec3ac76469dea6f5cc46e53e3c37deada9"
     "f1beadbc1020065ac5d5b1f8af0f125fa7f8928393b1cfb059e90fce2a204f79d2da360a456de5cc4af71bad564eb556"
     "b3695d87587f8328c9f329f6ed5151e08307476565c6c8057fea0216d998a382dffd1f7c01d381193f9cd00e7265b64d"
     "0ef446fad19553d3e55e5ada98c2c49a019b5ba39f60d5ca0219fab999ae64dac49bd99e33a51e3ba0bfdcd79d84323a"
     "556abcd6407be9e793799ff0d0f492c236f75ecbfd1904be729b1e89476843a209cbad2c719ad22267d6b7376391d7bf"
     "48243fe1263b0603972d70129e50be4ab10381a8b4dbe775d98407031d9cece2aebcd906b3f5a58a746107580faba76e"
     "dad5d34f73857c222af3d6cbc67a659f8680bd45bf991f8552f52e30fd1168af4fcd7e823b72636b02999fd37af77fa2"
     "92056a785bf63b59570fc1d6f17ebbcac651c2451cf7a4f0f8183bfbf2779414cc1fafb9dc2f0112129b7ae0625b843d"
     "94924b0f0b4bc142be46a85c084ef4d1ef243276bc4f5c1161ce91de3a6336a175444ae7498338fe956c08384162e0a4"
     "7ab44399fdf982de799493444a57aec77eeabfe9f26e8632bd2f6f3f2dd5a6f413db36e82bb58b342d3c55cfb6f62e05"
     "ab360de756f37fb09d6e4f882eb01bce63493a795c5afe8cd115dd721e23a10cb89eef49a3093e4e54924229425d4a0b"
     "af74f25703e7a39b7fb1f19541d342df9791e578bbca4256a13e6000f57e3ec3aa1f466102399e9e16ab13e660df8cb4"
     "9238a78120f52af5d5f591a185ba4693985274ce88d5173f12066de5bf184b32dfe5ba3b11d7151fedce371a78b1a484"
     "91d3ffac126c9a4d73b958361517c40d100953293ed76798fe873a23238bf86b3c83fd84255c3c330ff912796f14a727"
     "f25aa5711ce1078e5725084f9faa468632c84abc3fb667b67b6f0b4666bfbd06d6d9ce6a112b33873f3d3b8d12b8a21b"
     "4079382d1a7d01c0c4b79d506847cc92b31a0742c587ff6bf5653941772c6d18bf748d32527121de1b94f1109629ec79"
     "7eb2b980d0628fceab8a9e3c5b1d55b5c8347955c04b456d9ad8a45555aaf694a1955ecce1364c39c94e7d98debcb6c0"
     "e946bb8dbd8e0edd7f9bb61d9b591c29227df812de3efc84c136e3ce28c50951f640ae71d419119aa73c0bdeba0e6fad"
     "1da65de70dac0198b890a6cf28b61a8b79702c0b0639cf806506bedfd7b41467050b85425183c2224cb4aba39a77a166"
     "1ce292ce7575b9a2e8af6bd0cf4e4d63334046c91d366e0c3fa181bfdcb830d0d78d2d241848a74cd5a279bf8f02c4cd"
     "74875cca4778f44a06aa171dc28e45626ffad2931bc1eb900a8e41118075b756bf434e211a9fcaa92149e504d8b2db17"
     "b3fa3546598311c2a9766a12211593ecaeefd09da5f85ca4412b162c84950675a16327146265468fe1f31a76440cd537"
     "756a99df277c7ada0e97ac9f13f2b6c3edae1ef74d095647cef71920d36a3bedcb291e3a58f424bf5a741db8ad1487fa"
     "14eee180f9a06194a4f1d34b3cd54f2c505ab49aeccab1cf2f1897af9dfb39a24356f523978c477fc40b050ac353d8f2"
     "23bbb4e7b7cb500911790c4120269fa9fc979f14c872e804416b653dd4c2483b59b8d53da53539e26abd967f9088eb29"
     "49d9cd0b8f32aaf8f9591df0adbbc7a7f89cca0b50e983c9a22e46726be15e5e5b13f99c6a41d823c3252729fedc11b1"
     "300161eee7463d4276374c68566e1d20821cccbe6df8a85a8bb1528d2cfa00ef969ce08902e17a28d26694129b64d515"
     "b25323ffcca74e118a64cf616f0fa90b4ae8cc2b83d074a61b9866bb0933be5b13c19cd5054bd862c86459768796c038"
     "229e4659bfe8d64f28284aa40a1676e4da56f73047cba990428b145a1f9cce663c70d2801899b20af1e4a0afdc1aeedc"
     "bf791356fcfda8f41e5ef371f3c833c9d726bef8f3355deeacf42defbfc8ef35fd07225266a68dfb68c5b575875efe1f"
     "d46077cb4febe3e1cc7afc89f910bad4d47ad0f2e7072a4ff20de3d7172968a97d27007a9cc3b0cdf90a5a90f57f094c"
     "9dcc9ff0087c46d4da148fffb8ddec260bf109025d57a0736bd86f2edc0564810d9cb40350739a87295ed23d371ba568"
     "383695590116e951cfef64a2047033ad52c61a5e45245da04b0a1847a97062cf7b739e0fb2b64828fbfa28ad14e69242"
     "a57bad9aeb21dbd646480f493ee54cf79c798996b2d828ff60068021fba3e95b54572cf667ff48040950e8dbb5a92e7b"
     "1c2350fd41e699d17115993325e5272e23c5f36c61681bed76ca7d4baa9a14fa39a50622d20c2048c38d5e83ecbfce86"
     "9c9276caa368212245230a612f5d5fd09886f3f46cc3c1999096d4828b6111812caca9096bad802d9973e594a6b0de98"
     "10e9e4fd41fb33459ce1782395bb962bb7b1120df56fba7d8334ef9f085d7b08ba6a3d218cc8323fba9e78252a046289"
     "12eef121b999024d0b71c6733aede31507a327f744a81aa9d2cca7f7bdc5ee4aa8298cec7282abe26182caa772050b61"
     "9535ea184e0bb39fdb64a4657b64d0d5183879464e794af1bb7603f748f50e7731225b8d9a06832270db65bd74675865"
     "7a129c807c3d84f1c3851fd12d237b402218ccd4c94ae7b4b9f683d36a0e76db48301bc336318ffef724d881bb3c18f3"
     "afd0cbea42a09595d5d3b10c3c7b169b06da0e46172a11ee030f755ee0bc886b02c04f80a97db5567632ed471f920e6c"
     "83b83e43a81bb3fe517568f8f70cc8c21bd19e4ae89953441eb661cb2862636b086c6aa97ea33ca10a371afdc2d40dd8"
     "fe15aa83fe16d9ee61bce6e4bcbe366c722acc05e4c6d8c5549c60c288b501059b1d895ecfd695d4714f6f5669913e6a"
     "f9a3b2c3d9a9f68774795a93eb4b3dd1134f76fa29300f25eea6aeda4e4c3fae304b0dc68715551218b28edefb847b1f"
     "29bea3a8406eb6076939d82ebb0e3a03585518666b678fb7f8b669df37785fc7d469e9884f970448b1782e16cc4dc881"
     "92c6565b4b4f891246f34045b768809750a57c8490ccc9aeb163b6f47ad6aa39fc2048b710af6c50ed79551946b6ac67"
     "6da9ed7687c4a2da7e670bb7a0768c9c0d87fb63d0ed403d1c034933a74815bc1a566b0773b7c0f78418a551ed885436"
     "acfd625c72c6bed8b0602e47bc27f224b8f93ff4ac38996fe36d2a8ec6f19e4a4b055a9a6cceb55a4b17400d27a465af"
     "a76b428cd39f3b0797ce2a272109f0f06d55ec21d79990fa851294e83f303d0e954c98b6e10ca037263133fcc83a6ddf"
     "007f3e65b2fafb3f22239873d76238cbcbf2628fe9f070abba9e1cd2d9b21e1d866b4a78fc0901f8db82a752b75ad642"
     "040dafe658f34b4bf83a6eb3f3d7c2ca754fceada53dd87ad9bb82353b68e528520faa9c7c946d5419f0b5d483dab35d"
     "b7e3ba9d832952aea92b7ac547643bae0ef18ea7357aad30ed51d6f7ec82a55380ca997717f41ae0b6df1629c45aa5ef"
     "e8a157292e3428515ad2919d09098ec0553f20ed542350651abcdb5dcb08027eefe0017a42fb93a1b7ed9b675a349c92"
     "3ce232c7d994d0e91c9924c1d5df3ef539ebd2a69bcaa28706f981240d6cff3f7db13d0afe3c6ac1879c45e583999a39"
     "12a8d35a741a437aec300343565785617fa85b7019519e0d4646c0de448eb80a3dd77c93cd7ee8d821565b9c49b00848"
     "7b8a733ba4d8118e3ba1d85cf265d048cc4df45e9f01ebf2e4ff482adfd9ae1ea3b34415d6845831361c94b871ccd86a"
     "813b75f7cfabfbbf9f4abffc0947aacf594a28cacf52834144c4099bc18b3da4fc52728aa80869cb7e14685ac59cf53f"
     "b75543af70d4bdf4c51dff39777ad308a58599ff8762249df9989f8c46495f44fd80159493e2299652faeccda663641d"
     "a0afa325e1f3c0cdead791996a0feeb2eba69cdb9774b748aa7bf348300f758b32099c35fb4aea9a5cad094a2bd41145"
     "421cdc1bef97263de49f6fcc8d1d7bf321bd6e7b5530cfc8c18c73beb29be81a488065ab039749a085f165cb13ac26cf"
     "6bbbe613ee59c6a7c7dfb23838ac2f496a8378b3ece6af07d15dd51bd897a874c5ab6ae1e5529dc1345191b29f1afd5b"
     "0d3d62bb20eb7ad69dcb668c1afaf95992515335073c87cc3e999f67bd4cd337e9f016d1f13ac518e0721d6d1fdc5ad3"
     "b94fff7252e74b240f53f6e6035b48bb38866875ceb2a892c4a61d52609720347fa3c305070cbd5265e58499cc8abefe"
     "c47e043f10da767c54077e1039b10993edc270c25a0d393dc5794f442ffd9943b65703692a0df7f0651d13414983ccb5"
     "29b49766cd7455c8e82f4d08cadc9a6749c7930666334785283e37afd6226c13811a21ca65e20a4a5d6a9d7292202e9d"
     "cce964b5974dd04b7efc49d8bfb23385a1e028f9796750ad7d2a54367ec5817216f66209a80df3a9139a31b6908775b1"
     "a11b38149244932ff20cc38bf7e3e5afb3d9603464d4a1d9f5ba3e0d9643ba40b64b1a6375344b762ac6de49e7e96452"
     "a8c7fa4ac82bfdbb7fad49ddbbbef5d156aa745c368d77ad24285f619020873e98f9cc8c1510eb2aa850f1ece2709e89"
     "276f696f27fc4b74540f5bb355a50c719a2b4e59481d40bf1a9b598101cbbc7fdbb4069d91226ae65314aa55d005c601"
     "d2f3b89ef0793e2e0cfb9292e39e88fe642bb91ba6df6453ca3ed3874c4cbaac2e3c208aca20ab94d0ad7cf675342426"
     "9cf6a18bb2f43df37e83be9b0e0fdc88f108c608c524f506b66b10e4d2e3d688d9e19628d5acb4f444e5afbf2662ffe0"
     "914ed94cbdfe08321f773767e982d82e43e5fd0eef6dd7cb548306cd57147deed2f966aa111a6ed7ef8696ad7709784a"
     "b307d4a450d2d9f8f9eb662bd5f7b9b524af7061cd8c3517894ee0c966d1b6bbafdcc510caa19d435b33374631f825d0"
     "50fc7e2dc5282778189f46ee15342b30329823fbc809b2a2dc3589f4044db7cf3cf5fe9101e854d3d78d1a7c447a78e4"
     "273b94e9c862c64f8e801519fbfe06331c8a688e19536cc681eb5e8e594022f24f85f30a80d35aa58418e56eaed6bf36"
     "1b74bd676cc86a1a4614bc22084a6874eec4efba3521a7daf1d556846eb2da3e0e67d8c1b411b63e3f282c27ad4c7adb"
     "9d53218914cd9df43672782306aa43723c696f832505c70f4d0388d315dd4d6af85d2eb12516a87deafec77c200342c8"
     "fb4205fab67338cb0546a0bc4a87f2fdef992749723fb5416425f65ed1cd56edc0d35a08da3c031fa7a1f0da580ca3e1"
     "5d984a77f1029b564bdf37ba93e06df621f8c8ee6850953a10184c0d9500219be0893e3ec478e589c1c35870771338f3"
     "ae86db79a8836a9cd60fefd78b5c1aa34faecdcbd31b7dfd727172d3ec6c49ffefd86aafa4714aae55125a427558fa33"
     "9744dcc11228cb18367feaf232c0ae3051642f8590b2e82b6fe0f49f34b47c5d63a4949a9c9b631f5efa628c9cba8f4a"
     "b18ef6f1b55dd82cdf785c76472913980c87adc10b5fbf4756e4e368dec8a4cc573cc8484c88e410659ffa5ce3ba0341"
     "6340544187e6867ad6427a996e3dccd9d440314b6b76d961c934a891da968ad07e52a6aaa1790d888834be26e9ae450d"
     "31d4f26e8a829409ebf6bb946f0fae95696448b44bfdaec7aebbceff80c55784c817a0892bf334c606f1a84f41bb4456"
     "343feb41320e25d25e1e61bf499afb9446fc4fb465e2d454a57bc270d00ce5107a179a7b599d8118cc066c0048d941c9"
     "62795c27cbbf6eceba44dfb426f1d9ca1faa988a645d0da2231b73d4b18f99842fe962a9d605ba13a2fed86640a4333f"
     "db1d8fe15e71b2c423322c86d311cd92ab1f595a31b4e7af8bf7fc162130d54fa146e57e2144a38843935ebeb4460a9e"
     "14f99715f4d586c09cb12602f9f65781f1e0ccdeafe28c43354d30b7758460b1f9f60c78b2c6306e249560ae87d9d674"
     "4ad44214f8049421724adc2543aa56fd5faddbd06aa15634f5c4e24403fe8d12737461cb81c05fd4c6771a09fb253206"
     "d964ac15eb49e8aca0c4d557d85b998c53d74b76b12f610cc3c619524ef6f8ca1cbb9f9c8be0e9beea13fbe3cc229be0"
     "ca68fff3f04ec1790137f5d507d2bf9ba7a17a743b63f552cb3bc573a96344b89c21250d92a06c962fdbff8033b5faaf"
     "86a54610db3701ef7691935de5f15401b8298a02824641edb256ac3c526be45f99ab64fe64fce22623a754d38d1feddb"
     "1752eb1814935aeba3aa0dbd5e2597ca65217cd2cd6c53a4419f95dd31e498bf140a62e9354a80157d316bb8a023c6b9"
     "8586b826de01e67a3c216295a9d81d0e63ade124de1c501d475bd4b3e690c5a3343fb64ff3fb6df52f40068667c87152"
     "e5524866c7faf83bd5ac214bf716ba42a8ca5d1a2b0260ab14a81fd65826c969a7cbc9a1d36e6e925ae15254a7819e4f"
     "175fad3131181daff31bd4358c521d2700c8cd9665d2a255fc8e3348b254c7e8deac29754eca3174612f7375c46a208d"
     "2a04a96e6a7dfb41d4fbfc638d7fde669098a0ade0472caa37371360137750f8f2c0c891bb57817f5a09bc7a7469ab75"
     "9086ec1463124ef29664c6ebfc554a917571cc39f56fed7cad03c02e3ac20efd2310b65d08c669bef9be00a8d42f821a"
     "38f63d8366cf8646e4f4dbccd148b1960d9a1b7f708388b3f432087cb5d17189d09177eb591b983e9027e1917a5df102"
     "3ab67a46b953acafe2969efe0d166ec686552ac24aec4d87e1d4d21d336a49933116932497f7dffb54c1d7a6a3791362"
     "4415fbc3f12218ceda123e984e0171b93c42772079b2db82191ce462ba2799206c201ea42486d5a8360dd67379f91738"
     "2391cd3c997f8362b9204ac6cb4fdbb185b891653a954b0a7f11a0fd1595a264e2afb196d91ed8fe8658396f9154bad7"
     "0aec081c5df9e8d527a65b727e0abbf38fdb1a8527e69d8dd4ef5f226a73b1da831f07d1883240fd35d87c77acadeee6"
     "7ba4e3422f3ef712bd904e9ef71eaea41d081f6cf03698731e4ac31ef85b1e228d56401817cfe3a28cf80721a55f47f9"
     "f674d2cad07b3dbcbdfa1212e0830ac5b2f3fd3f17a518f0d2efe82df2556d315ca4a10221d0168b9658bd2fc0b59274"
     "25fa761390a49d9876f39ae606d3147b2ad2c873f72fbf28068de3b43d8ee46dd5ee0106d0980324179931e0f81c1979"
     "0cfbbea4226863260147ab94c9b532a8d493031f4c2176e876eadb5b56c170b122ac6a7036b800d90e4d2747807a0ff3"
     "f488a268ce3b25776cf45c23417174298e2c0ed8a8273076fcd25a7298e3ddd30d1dcdcbeafede30841397662ffcab69"
     "c0c02a5e4d1d10c2538c67ad6baa8b045b8c20eddb34e9b98a5cf5b9e98402647fc61d23e738602e0aa800d3b8688d7a"
     "cd81ea32612a30dde41197ad4b1b6a535f2015f925588546be81180b12cdca210a41d454d7628495c0427b6c7f1eaf23"
     "b412a1838a97bba2d5c295e5c0f01f5f7e16ccfa3e1f6501a3a090e0fa5b085366d8fc322d4937d73c13733d63273551"
     "2376c7887216fbb144ceccc26ff8b549fff90df54142d5459e3f1039d0aacf6f62ffd8afa4084c73cd3d74038ed6164d"
     "4c44e733979751fc256c90bf89c9efb9d15b988545028ee72ca48d923ffbb22eff9a03bf63a0cafa851eb132f079185b"
     "d0b4fe400415e850044bd46292d61ad79f8038a224bf6dcf9c9d9b2d5292320007206959d251af383d287fd170679721"
     "4b04c52279207b390dd192b44e2578831c45c92af865db64a3b2c2a0f97ba12e51e953ca154f45d14b61bfaeb553ea00"
     "c8784c1295e90b9ecfdb71bff1c69bcd804708382641fc68575e140304ab3f1571b367944821755a22790c12b79c305f"
     "65c359f4695cb4300d94330b442e17dbed295b21260190d93c7295da7109fd8a6a59321b862c3fcdd48e96d8fbb1ccb8"
     "537d1bb4279ab897dfe020a92a89bea36d2ebc11e66a5909de83bbdf9970ba5d1bc06330ad6ab9266a1886df351d5190"
     "6d2f49b50ee878b6aec91fe0c023b066c056c77b192cd3b6e4cbf95e2107d2fd637b024ad67ab3e23b7c5c80219df263"
     "77a8e7081bb50c70791f2fc2cab4320a4a407eb387280ea75ee230259c4cd6138ec41254121d3ee22f8a72e52212c46c"
     "a1f9cdf7b180288afcfa2559973bfbeb0452d48f21d40418382f33afb20ba2843cc8609838db66625333281735761162"
     "3a24f0c4960135019106d217e37cbe24115ad0a89e3510f5166b9156d5961e0a47172b7030b3de0c70fecd48d07dcee4"
     "8afead5381587a65952078750da500"},
    /* tcId 266: modified signature - SIGFORS */
    {266, 16, 0x14u, 7856u,
     "d0979432c509d8e4f08fb43b76bca38d16dbdc8aaa2d7d2e6fa0c81ff6d7bb55",
     "ea31233ef96c04f71020bd6f6bf9e30cdb6f08f6b4d75527a7a6091804b484a86490cc21c6fedbb5eb2b5274a6953bbf"
     "a98d70988e961054b0aa9eb591e3e348",
     "8e17603a622254dd8dbe876d6c36a140",
     "",
     "8a79a8b4a4fa5972043c96e36f146dd50b423cb684910c975e6d7a4d200f3221b13c89485514edcbcee5cc6eb9b24b08"
     "0ca77c9e58537c14c2fec891c62757d1ab5096bb1c7a7c88e1950901a6ce9526ff407578e0dd7148f7a6c3d29cce60d7"
     "e6723d4fd94b49811f5c7cca9b74ba85d1656026fe3e43e89f6f0665fc9ce55d5fa4756054668b606773b623c511b7fe"
     "0cbf6e812cbf7c5cd391b664abb0f5d68042db5272c6443fe68de67a9b167a56d4b216f172659f3af7e82798a672ed4e"
     "ee513a40678cb022b0e1e7cbfa7344fb2a5cd799ffe427bb8243de22e9f520ce58e1eedf12a4b3ab4b15d59a20217ed6"
     "0a118ec740462fdc314ce41b37fb38867b08ed79494f0cb82418df2ec15907665e161e227c9cd6465a372f1e5dd7c42b"
     "4396f32888dded29340b63178d8914606b42f2fb277c1d6f307656367841c3872f6cb7d5ba73a95112459f9a0b07bcb1"
     "6ea85f215ef398fb6cad9b312eff6fd3a56e1f493a8308cb6350efbf788a1ccca78536e81469f54fb6f258c23e0da202"
     "05172428d46436a590748a54424eeec570da3ed00274ebca96f3ad71289940eea5320e664f8da6e655385c00338c4264"
     "63815c7efb4735137e74b57b4a8cdeec75bee085b35246cc583a1737876a3e4c6ef8fd0685b5ad86b8c1b9965aff216d"
     "70e46a72d8b15d6187e134a9cdedd5370b107a6cfa4ed0e030b93710b3ceae8ce3e5245da2495ce965f7545695dd3fef"
     "d26c65088c055394410dbb359bc259dc38c9860ddca7a4701807714de312edecefd2d30cabe6566af2010547ba75f1d6"
     "45376882c92ec2a57910efe26f4596465476aa8c999e14a14c503c9f4d1e8108eae193795941629a5f6cabc088a2ba2e"
     "a052653c7edbb7d8b1c2c42cc8211124d177852a743799b9b229685177c663107c05c05e4352806f0b07b0f2fb15c3c8"
     "bd2286ebb2373361b1a88efe4bc3e061b4bf418ce9ce4757623862a8984a614027b414582717cfbe91aa2d8aa9e3a76d"
     "b0493c5c56eb7cd17bae0282f6c50cde3338e2f33091abf11b977766a0c20565ba586da52994790aa745e9d209eb5608"
     "10ce4daf4962c61eee66f1cff5241764810c6e4ccd1dad80e72b55f7af99570d676c8ab727867129a53bc2d6156135fd"
     "3c986c61f9bd759b867535bb8b6b59b03d06302a2153fced6d670a42b833f61de6e162094a95149897ab0b2474de90af"
     "7e7a0a0b7e1cdf9ea1b6f60d550c479299a99a1b1ad82b4812af4700f29ea363745f4fffc58fc780fd7ce175dd2647de"
     "acfdc21742050fce7ad09b469ddc1b822bd3339debf38f5cc1dc2029a6a518adf6e4dd0d21cf37a8fd3bf355eb895d1e"
     "a6871bf6d43ec38a0be4e779ad0c096d2686cffbfbc10a47ca08dbaf7e9b40a956ce36af133f34c5e0d8ce2c1601b0d9"
     "ea71f12b32b4eddc362e360803a463d910fe7b5ee6f3df17b202afe89d41750010df53e17451a7d22d1ca2f357e6c88f"
     "c16b6d8c02c1b83d53657dda861af8d9228defcc3324457e8b7d209e31337d2fdd3502961b978dffac8606bacf32504d"
     "bbd426d416a5c5c30288248fc165c45a204c0dd667b4ad48610572f8e84707af0de104f68d9d7cea0c694ac8e0ef051e"
     "7fee02d6e25d2ebfcab4729290d12d4d51057fc68344482222f034967478fdd39702ca159558b58da8873ad6bf9edb40"
     "00bf41dec39c214904972f97ebd747058a31316b122d0c92e34263a58e4db952881f6dbb7d8805c86edc43a1eb98cf0b"
     "2cc92379f163606d7abe66c9658f2648381a30bbe274ceaeaa22ce729b8751490bc834b495f26db8da4f2f4b37b0eb3d"
     "4fdf283de2dbd3617db96b5e1c3bbdaa0a9d7950cd752761581396b6d54b681680ebae59315be785180129bc53c5cb71"
     "0505979fc66b28fd385a99c961ec63a776bf23e8adc3afa23c40bcf57260bbf1dcf7a238f2ded5a4d35b1ce0fd23c5d5"
     "f79b1d0fb6a869a83e8a7d9c10fb58553a96ec26c15a4293cfda90166bed2cb9dcccf1cab5f688c91e64933571a47e64"
     "7188ce2adda2a1e865d2063e71880cd1c0ef408f5fc9dd09c1cac86343a865d519029e78bfeca91d5b519492ff4993e7"
     "c7d6ded77a976610008d1786bffd39f9640688056fd3a89ec6bb27c6dade96d85088607ca2cadba1070e4c678b6fd882"
     "176e719622e470285381a155396e1e4df5a2f698805168d59caae9dffcfc1f67106034f82b8c7a4621e1ce0aa0784cf1"
     "ed4864aad6e9e34b669c229d2b9109218b41ce855f0b96594ccc82649dce72bf471570061eaba9dfe69404c1e5c713a3"
     "456bd9123894075e4e82557fc8cae06a5e08643f344f8d6554061a6669e4dba24c4a2e7d39d1c8ac54a555ab10fde500"
     "fb6ea6c16a60ee73e812e400415c03a42d667daecadbd805cacfa023c2757838075bc26d880909caf9f85812d6927cf5"
     "c918218836ec5cbddb2fca732be76c4125bb93bd51ccbc4eeeb39b2799b4349442cb0b2fb79df49a19143a4557f77e94"
     "20f2c60b26bfc0d447d8252a8775d21674226ba97c8c33ebc6b97c12a1042714de229d6bcaa8b6ae7587bceb88ba5496"
     "26db497f0c5cb7bd5d91b3dd6d365c04c4aee4db0bf8f2bda17706344a917d7997ea48fd08ebc3c2fea964bc6657267b"
     "bc077c0634eb806ed9526acf1fb566c14e193593b1180b40b518c78c67cb0f0c4725eab053cc93cc7df915142c78dbc5"
     "35cb8875636ea0a6b8cfd2c7b8fe68ee669748fb7b9c8cd68f980152bec31087e07f8acfb976a39020654ce0a223657f"
     "4cd3d83d00bb45c09a42ec07fec10b05af75eb1d7db4c23fd448b6c05c27187ba0ff13c9c8c0fdcb9c08837cb577d8d7"
     "26a907bb9f057f5f9da1fdfd87e2c81ebea17fd69932aeb7318a23fd1460e0d2453ea32445d71d1fd6adfc76782e55bf"
     "0597dc954a1e15c9cd4d93bc25560d9a17752bdca2ceb69b37c9f5affc7c05c447485321faf847711b45f3fc7254e8cc"
     "5cf8f37df29c0859b9d78d9190310ec14905110e2269920bf21e79aa276f72c55b85e00a3d4ec95856758b8d033a9095"
     "ef1a6be51943523c0330ccbcf55ece44"},
    /* tcId 260: invalid signature - too large */
    {260, 7856, 0xaau, 7857u,
     "98d0ad738ea243bfa7c7e253187c144a6eae5735337cf913c709ad2d8e9c99b1",
     "20962113b73cda8d009a7f6a4ca7003644b1d33d8c03f3ff88c9ecb66d33c1b98920c654fc2334642f14407e3991b9c5"
     "60dced55678e18ee95302352b0f3f7e6",
     "3c7b360235771776abc972d83c48f37f",
     "188c2f5a5559d502f3",
     "e59ddcf29d81376b265abe38ad5f2c8409642cbe56781879495f312c165096396faf95a39c7f10f5312fb4616cc878bd"
     "5b70a6ef0f71a27a417872ae76699adbbb2b01251d87f5af543b30f8f25af2bb0da795b02c526570d5b22b912e643062"
     "27a7bc5e848664f121d24274e1782c6d0aa112a6ccc182788a85ab8178178196af12701fc7fc5d204d6272aecaeff581"
     "34a4a9b0fbdf7598c6845be1a6b25394810c64d7f96011b3510e86415a49fce5675234ccac02a313ea6980d9b0af2ed3"
     "a4cdf8c6d55cd3687055b29ef35f02475d0b90d586f76279d33934ccc9820904ac79a15c905af1f728bac30e7c764c1e"
     "36495bb9b3db4d452a"},
};

/* tcId 256: modified message. The signature is NIST's, byte for byte (base64). */
static const char k_slh_tc256_pk[] =
    "2c9e4dbbf506e0594da29861ec83b1c81e464f05701705f29fe107311875e00c";
static const char k_slh_tc256_ctx[] =
    "c18065edb2a92cb967fff4bdd1c59557f2d54b73c96502b4c05927a4bd10b37c4b6238e6a38d89f20ba0604a2bb25a60"
    "f82a14df56893ef966087b3b9c375ac749206f2b268d8206b4a1fc075f68bd3c95c4db18d8fc9cbb8e5e7426933e9407"
    "a7c0b2e9eef025d442ecdbf244cd58db2e0f7a303f0188fc095d1c4b62c5f2909440d4b843ec4b10f41b1960f8a519ab"
    "aad6eb85ce28487c78f6d5390019ef5c4cd4985d7802b11a954958877e00f3de971d6551213e";
static const char k_slh_tc256_msg[] =
    "65";
static const char k_slh_tc256_sig_b64[] =
    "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"
    "02Hcs40dSHo=";
static void sha256_of(const uint8_t *data, size_t length, uint8_t out[32]) {
    NkSha256 sha;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, data, length);
    nk_sha256_finish(&sha, out);
}

static bool hex_equals(const uint8_t *data, size_t length, const char *hex) {
    size_t n = 0;
    uint8_t *expected = decode_hex(hex, &n);
    bool same = expected != NULL && n == length && memcmp(expected, data, length) == 0;
    free(expected);
    return same;
}

static int base64_digit(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Decodes padded base64 into out (at most capacity bytes); returns the byte count, or 0. */
static size_t decode_base64(const char *text, uint8_t *out, size_t capacity) {
    size_t used = 0;
    uint32_t bits = 0;
    unsigned count = 0;
    for (const char *c = text; *c && *c != '='; ++c) {
        int v = base64_digit(*c);
        if (v < 0) return 0;
        bits = (bits << 6) | (uint32_t)v;
        if (++count == 4u) {
            if (used + 3u > capacity) return 0;
            out[used++] = (uint8_t)(bits >> 16);
            out[used++] = (uint8_t)(bits >> 8);
            out[used++] = (uint8_t)bits;
            bits = 0;
            count = 0;
        }
    }
    if (count == 2u && used < capacity) out[used++] = (uint8_t)(bits >> 4);
    if (count == 3u && used + 1u < capacity) {
        out[used++] = (uint8_t)(bits >> 10);
        out[used++] = (uint8_t)(bits >> 2);
    }
    return used;
}

static void encode_base64(const uint8_t *data, size_t size, char *out) {
    static const char alphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t used = 0;
    for (size_t i = 0; i < size; i += 3) {
        uint32_t bits = (uint32_t)data[i] << 16;
        if (i + 1 < size) bits |= (uint32_t)data[i + 1] << 8;
        if (i + 2 < size) bits |= data[i + 2];
        out[used++] = alphabet[(bits >> 18) & 63u];
        out[used++] = alphabet[(bits >> 12) & 63u];
        out[used++] = i + 1 < size ? alphabet[(bits >> 6) & 63u] : '=';
        out[used++] = i + 2 < size ? alphabet[bits & 63u] : '=';
    }
    out[used] = '\0';
}

/* Signs case's message with the TEST-ONLY signer, applies NIST's edit and checks the
   result is NIST's signature byte for byte (by SHA-256). sig holds 7857 bytes. */
static bool slh_case_signature(const SlhSignCase *c, uint8_t *sig, size_t *sig_length,
                               uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES], uint8_t **msg,
                               size_t *msg_length, uint8_t **ctx, size_t *ctx_length) {
    size_t sk_length = 0;
    size_t rnd_length = 0;
    uint8_t *sk = decode_hex(c->sk_hex, &sk_length);
    uint8_t *rnd = decode_hex(c->addrnd_hex, &rnd_length);
    uint8_t digest[32];
    bool ok;
    *msg = decode_hex(c->msg_hex, msg_length);
    *ctx = decode_hex(c->ctx_hex, ctx_length);
    ok = sk != NULL && rnd != NULL && *msg != NULL && *ctx != NULL && sk_length == 64u &&
         (rnd_length == 0u || rnd_length == 16u) &&
         nk_slhdsa_sha2_128s_test_sign(sig, *msg, *msg_length, *ctx, *ctx_length, sk,
                                       rnd_length ? rnd : NULL);
    *sig_length = NK_SLHDSA_SIGNATURE_BYTES;
    if (ok && c->edit_at >= 0) {
        if ((size_t)c->edit_at == NK_SLHDSA_SIGNATURE_BYTES) *sig_length += 1u;
        sig[c->edit_at] = c->edit_value;
    }
    if (ok) {
        memcpy(pub, sk + 32, NK_SLHDSA_PUBLIC_KEY_BYTES);
        sha256_of(sig, *sig_length, digest);
        ok = *sig_length == c->signature_length && hex_equals(digest, 32u, c->signature_sha256_hex);
    }
    free(sk);
    free(rnd);
    return ok;
}

static void test_slhdsa(void) {
    static uint8_t sig[NK_SLHDSA_SIGNATURE_BYTES + 1u];
    static uint8_t bad[NK_SLHDSA_SIGNATURE_BYTES + 1u];
    char name[64];
    /* keyGen: the public key from SK.seed, SK.prf and PK.seed. */
    for (size_t i = 0; i < sizeof(k_slh_keygen) / sizeof(k_slh_keygen[0]); ++i) {
        const SlhKeyGenCase *c = &k_slh_keygen[i];
        uint8_t seed[48];
        uint8_t sk[64];
        uint8_t pub[32];
        size_t n = 0;
        uint8_t *part;
        snprintf(name, sizeof(name), "ACVP keyGen tcId %d", c->tc_id);
        part = decode_hex(c->sk_seed_hex, &n);
        if (part) memcpy(seed, part, 16), free(part);
        part = decode_hex(c->sk_prf_hex, &n);
        if (part) memcpy(seed + 16, part, 16), free(part);
        part = decode_hex(c->pk_seed_hex, &n);
        if (part) memcpy(seed + 32, part, 16), free(part);
        check(nk_slhdsa_sha2_128s_test_keygen(seed, sk, pub) && hex_equals(pub, 32u, c->pk_hex),
              "the TEST-ONLY key generation gives NIST's public key", name);
    }
    /* sigGen: the signer reproduces NIST's signature; the verifier accepts it. */
    for (size_t i = 0; i < sizeof(k_slh_siggen) / sizeof(k_slh_siggen[0]); ++i) {
        const SlhSignCase *c = &k_slh_siggen[i];
        uint8_t pub[32];
        uint8_t *msg = NULL;
        uint8_t *ctx = NULL;
        size_t msg_length = 0;
        size_t ctx_length = 0;
        size_t sig_length = 0;
        snprintf(name, sizeof(name), "ACVP sigGen tcId %d", c->tc_id);
        check(slh_case_signature(c, sig, &sig_length, pub, &msg, &msg_length, &ctx, &ctx_length),
              "the TEST-ONLY signer gives NIST's signature", name);
        check(nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
              "NIST's signature verifies", name);
        free(msg);
        free(ctx);
    }
    /* sigVer: NIST's accept and reject answers. */
    for (size_t i = 0; i < sizeof(k_slh_sigver) / sizeof(k_slh_sigver[0]); ++i) {
        const SlhSignCase *c = &k_slh_sigver[i];
        uint8_t pub[32];
        uint8_t *msg = NULL;
        uint8_t *ctx = NULL;
        size_t msg_length = 0;
        size_t ctx_length = 0;
        size_t sig_length = 0;
        bool expect = c->edit_at < 0;
        snprintf(name, sizeof(name), "ACVP sigVer tcId %d", c->tc_id);
        check(slh_case_signature(c, sig, &sig_length, pub, &msg, &msg_length, &ctx, &ctx_length),
              "NIST's signature rebuilt byte for byte", name);
        check(nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub) ==
                  expect,
              expect ? "NIST's valid signature is accepted" : "NIST's invalid signature is refused",
              name);
        if (expect) {
            /* Further refusals on the valid case: each part of the signature, the
               message, the context, the key, the length, and NULL arguments. */
            static const size_t flips[] = {0u, 15u, 16u, 2927u, 2928u, 4000u, 7855u};
            for (size_t f = 0; f < sizeof(flips) / sizeof(flips[0]); ++f) {
                memcpy(bad, sig, NK_SLHDSA_SIGNATURE_BYTES);
                bad[flips[f]] ^= 0x01u;
                check(!nk_slhdsa_sha2_128s_verify(bad, sig_length, msg, msg_length, ctx, ctx_length,
                                                  pub),
                      "a signature with one bit changed is refused", name);
            }
            msg[0] ^= 0x01u;
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
                  "a changed message is refused", name);
            msg[0] ^= 0x01u;
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length - 1u, ctx, ctx_length,
                                              pub),
                  "a shortened message is refused", name);
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length - 1u,
                                              pub),
                  "a shortened context is refused", name);
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, NULL, 0u, pub),
                  "an empty context is refused", name);
            pub[31] ^= 0x01u;
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
                  "another PK.root is refused", name);
            pub[31] ^= 0x01u;
            pub[0] ^= 0x01u;
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
                  "another PK.seed is refused", name);
            pub[0] ^= 0x01u;
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length - 1u, msg, msg_length, ctx, ctx_length,
                                              pub),
                  "a signature one byte short is refused", name);
            check(!nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, 256u, pub),
                  "a context over 255 bytes is refused", name);
            check(!nk_slhdsa_sha2_128s_verify(NULL, sig_length, msg, msg_length, ctx, ctx_length, pub) &&
                      !nk_slhdsa_sha2_128s_verify(sig, sig_length, NULL, msg_length, ctx, ctx_length,
                                                  pub) &&
                      !nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, NULL, ctx_length,
                                                  pub) &&
                      !nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length,
                                                  NULL),
                  "NULL arguments are refused", name);
            check(nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
                  "the valid case still verifies after the refusals", name);
        }
        free(msg);
        free(ctx);
    }
    /* tcId 256: NIST's own bytes, a signature over another message. */
    {
        size_t pub_length = 0;
        size_t ctx_length = 0;
        size_t msg_length = 0;
        uint8_t *pub = decode_hex(k_slh_tc256_pk, &pub_length);
        uint8_t *ctx = decode_hex(k_slh_tc256_ctx, &ctx_length);
        uint8_t *msg = decode_hex(k_slh_tc256_msg, &msg_length);
        size_t sig_length = decode_base64(k_slh_tc256_sig_b64, sig, sizeof(sig));
        check(pub != NULL && ctx != NULL && msg != NULL && pub_length == 32u &&
                  sig_length == NK_SLHDSA_SIGNATURE_BYTES &&
                  !nk_slhdsa_sha2_128s_verify(sig, sig_length, msg, msg_length, ctx, ctx_length, pub),
              "NIST's signature over a modified message is refused", "ACVP sigVer tcId 256");
        free(pub);
        free(ctx);
        free(msg);
    }
    /* A context of 256 bytes cannot be encoded: its length byte would wrap to 0, so
       M' = 0 || 0 || ctx || M would equal the M' of an empty context over ctx || M.
       A valid TEST-ONLY signature of that second message must not verify as the first. */
    {
        uint8_t seed[48];
        uint8_t sk[64];
        uint8_t pub[32];
        uint8_t joined[256u + 5u];
        memset(seed, 0x5a, sizeof(seed));
        memset(joined, 'C', 256u);
        memcpy(joined + 256u, "hello", 5u);
        check(nk_slhdsa_sha2_128s_test_keygen(seed, sk, pub) &&
                  nk_slhdsa_sha2_128s_test_sign(sig, joined, sizeof(joined), NULL, 0u, sk, NULL),
              "the TEST-ONLY key signs the joined message", "context length");
        check(nk_slhdsa_sha2_128s_verify(sig, NK_SLHDSA_SIGNATURE_BYTES, joined, sizeof(joined),
                                         NULL, 0u, pub),
              "the joined message verifies with an empty context", "context length");
        check(!nk_slhdsa_sha2_128s_verify(sig, NK_SLHDSA_SIGNATURE_BYTES, joined + 256u, 5u,
                                          joined, 256u, pub),
              "a 256-byte context is refused, not wrapped to an empty one", "context length");
    }
    /* Every byte of the final root compare. The secret key carries PK.root, which H_msg
       hashes on both sides: sign with PK.root changed in byte b and verify against that
       same changed key, and the verifier picks the same tree, leaf and FORS indices and
       walks the hypertree to the true root. Only the compare with PK.root can then
       refuse, so a compare that skips byte b accepts. */
    {
        uint8_t seed[48];
        uint8_t sk[64];
        uint8_t pub[32];
        static const uint8_t msg[] = "root compare";
        memset(seed, 0x3c, sizeof(seed));
        check(nk_slhdsa_sha2_128s_test_keygen(seed, sk, pub) && memcmp(sk + 32, pub, 32u) == 0,
              "the TEST-ONLY secret key ends with PK.seed and PK.root", "root compare");
        for (size_t b = 0; b < 16u; ++b) {
            uint8_t changed[64];
            char name[48];
            memcpy(changed, sk, sizeof(changed));
            changed[48u + b] ^= 0x01u;
            snprintf(name, sizeof(name), "root compare, byte %u", (unsigned)b);
            check(nk_slhdsa_sha2_128s_test_sign(sig, msg, sizeof(msg) - 1u, NULL, 0u, changed,
                                                NULL),
                  "the TEST-ONLY key signs with a changed PK.root", name);
            check(!nk_slhdsa_sha2_128s_verify(sig, NK_SLHDSA_SIGNATURE_BYTES, msg,
                                              sizeof(msg) - 1u, NULL, 0u, changed + 32),
                  "a computed root that differs from PK.root in one byte is refused", name);
        }
    }
    printf("nk_sig selftest: SLH-DSA-SHA2-128s NIST ACVP vectors OK\n");
}

/* ---- minisign 2 -----------------------------------------------------------------------
 *
 * No real minisign 2.0.0 output is used: this lane did not run minisign. These files are
 * made here in minisign 2.0.0's format (its src/minisign.c: sign(), sig_load(),
 * message_load_hashed()) with a TEST-ONLY key derived from a label, never the
 * update-signing key: SHA-256 of "<label>|seed" gives the first 32 seed bytes and of
 * "<label>|seed2" the last 16, and the first 8 bytes of SHA-256 of "<label>|id" are the
 * key ID. */

#define MINISIGN2_TEST_LABEL "Nakagawa Recomp TEST-ONLY post-quantum update signing key; never for releases"
#define MINISIGN2_TEST_COMMENT "nakagawa-recomp 0.0.2 windows-x64 zip checksum, TEST-ONLY key"

typedef struct {
    NkMinisign2Key key;
    uint8_t sk[64];
} Minisign2TestSigner;

static void minisign2_test_signer(const char *label, Minisign2TestSigner *out) {
    uint8_t seed[64];
    uint8_t id[32];
    char text[160];
    snprintf(text, sizeof(text), "%s|seed", label);
    sha256_of((const uint8_t *)text, strlen(text), seed);
    snprintf(text, sizeof(text), "%s|seed2", label);
    sha256_of((const uint8_t *)text, strlen(text), seed + 32);
    snprintf(text, sizeof(text), "%s|id", label);
    sha256_of((const uint8_t *)text, strlen(text), id);
    memcpy(out->key.key_id, id, NK_MINISIGN_KEY_ID_BYTES);
    check(nk_slhdsa_sha2_128s_test_keygen(seed, out->sk, out->key.public_key),
          "the TEST-ONLY minisign 2 key is made", label);
}

/* What `minisign -S -t comment` writes with an SLH-DSA key, lines ending in eol. Returns a
   new string. rnd stands in for minisign's 16 random bytes. */
static char *minisign2_test_sign(const Minisign2TestSigner *signer, const uint8_t *msg,
                                 size_t msg_length, const char *comment, const char *eol) {
    static const uint8_t rnd[16] = {'T', 'E', 'S', 'T', '-', 'O', 'N', 'L', 'Y', ' ', 'h', 'e',
                                    'd', 'g', 'e', '!'};
    uint8_t raw[2u + NK_MINISIGN_KEY_ID_BYTES + NK_SLHDSA_SIGNATURE_BYTES];
    size_t comment_length = strlen(comment);
    uint8_t *message = (uint8_t *)malloc(32u + comment_length);
    char *line = (char *)malloc(4u * (sizeof(raw) + 2u) / 3u + 4u);
    size_t size = 128u + 4u * sizeof(raw) / 3u + comment_length;
    char *out = (char *)malloc(size);
    if (message == NULL || line == NULL || out == NULL) {
        free(message);
        free(line);
        free(out);
        return NULL;
    }
    sha256_of(msg, msg_length, message);
    memcpy(message + 32, comment, comment_length);
    memcpy(raw, "SL", 2);
    memcpy(raw + 2, signer->key.key_id, NK_MINISIGN_KEY_ID_BYTES);
    check(nk_slhdsa_sha2_128s_test_sign(raw + 2 + NK_MINISIGN_KEY_ID_BYTES, message,
                                        32u + comment_length, (const uint8_t *)"minisign", 8u,
                                        signer->sk, rnd),
          "the TEST-ONLY minisign 2 signature is made", comment);
    encode_base64(raw, sizeof(raw), line);
    snprintf(out, size, "untrusted comment: signature from minisign2 secret key%s%s%strusted comment: %s%s",
             eol, line, eol, comment, eol);
    free(message);
    free(line);
    return out;
}

static NkMinisignResult minisign2_check(const NkMinisign2Key *key, const char *sig, const char *msg,
                                        size_t msg_length) {
    return nk_minisign2_verify(key, sig, strlen(sig), (const uint8_t *)msg, msg_length, NULL, NULL);
}

static void test_minisign2(void) {
    const size_t msg_length = sizeof(k_minisign_test_message) - 1u;
    Minisign2TestSigner signer;
    Minisign2TestSigner stranger;
    NkMinisign2Key key;
    NkMinisign2Key other;
    NkMinisignKey classic;
    const char *comment = NULL;
    size_t comment_length = 0;
    char raw_line[64];
    char pub_file[160];
    uint8_t raw[2u + NK_MINISIGN_KEY_ID_BYTES + NK_SLHDSA_PUBLIC_KEY_BYTES];
    char *sig;
    char *crlf;
    char *bad;

    minisign2_test_signer(MINISIGN2_TEST_LABEL, &signer);
    /* The public key as `minisign -G` writes minisign2.pub. */
    memcpy(raw, "SL", 2);
    memcpy(raw + 2, signer.key.key_id, NK_MINISIGN_KEY_ID_BYTES);
    memcpy(raw + 2 + NK_MINISIGN_KEY_ID_BYTES, signer.key.public_key, NK_SLHDSA_PUBLIC_KEY_BYTES);
    encode_base64(raw, sizeof(raw), raw_line);
    check(strlen(raw_line) == 56u && strncmp(raw_line, "U0", 2) == 0,
          "a minisign 2 key line is 56 characters starting U0", "minisign2 key");
    /* The same line tools/test_build_system_parity.py and tests/native/test_player_ui.py
       use; it was computed independently by a Python FIPS 205 key generation. */
    check(strcmp(raw_line, "U0z7SEbtFknfl8IE+9TtdBSuyfqGxBStgKIL1LMB4q7hFr5uzBzoXoJQ") == 0,
          "the TEST-ONLY minisign 2 key line is the one the other tests use", "minisign2 key");
    snprintf(pub_file, sizeof(pub_file), "untrusted comment: minisign2 public key 0123456789ABCDEF\n%s\n",
             raw_line);
    check(nk_minisign2_parse_key(pub_file, strlen(pub_file), &key) &&
              memcmp(&key, &signer.key, sizeof(key)) == 0,
          "a minisign2.pub file parses", "minisign2 key");
    check(nk_minisign2_parse_key(raw_line, strlen(raw_line), &other) &&
              memcmp(&other, &key, sizeof(key)) == 0,
          "the bare base64 line parses to the same key", "minisign2 key");
    check(!nk_minisign2_parse_key(k_minisign_test_pub, strlen(k_minisign_test_pub), &other),
          "an Ed25519 key is not a minisign 2 key", "minisign2 key");
    check(!nk_minisign_parse_key(pub_file, strlen(pub_file), &classic),
          "a minisign 2 key is not an Ed25519 key", "minisign2 key");
    check(!nk_minisign2_parse_key(raw_line, 55u, &other), "a short key line is refused",
          "minisign2 key");
    {
        /* After the key line only line ends may follow; a CR inside a line fails. */
        char longer[sizeof(pub_file) + 16u];
        snprintf(longer, sizeof(longer), "%s\r\n\n", pub_file);
        check(nk_minisign2_parse_key(longer, strlen(longer), &other) &&
                  memcmp(&other, &key, sizeof(key)) == 0,
              "line ends after the key line are allowed", "minisign2 key");
        snprintf(longer, sizeof(longer), "%sextra\n", pub_file);
        check(!nk_minisign2_parse_key(longer, strlen(longer), &other),
              "text after the key line is refused", "minisign2 key");
        snprintf(longer, sizeof(longer), "%s", pub_file);
        longer[strlen("untrusted comment: minisign2")] = '\r';
        check(!nk_minisign2_parse_key(longer, strlen(longer), &other),
              "a CR inside the comment line is refused", "minisign2 key");
    }

    sig = minisign2_test_sign(&signer, (const uint8_t *)k_minisign_test_message, msg_length,
                              MINISIGN2_TEST_COMMENT, "\n");
    crlf = minisign2_test_sign(&signer, (const uint8_t *)k_minisign_test_message, msg_length,
                               MINISIGN2_TEST_COMMENT, "\r\n");
    check(sig != NULL && crlf != NULL, "the TEST-ONLY .minisig2 files are made", "minisign2");
    if (sig == NULL || crlf == NULL) {
        free(sig);
        free(crlf);
        return;
    }
    check(nk_minisign2_verify(&key, sig, strlen(sig), (const uint8_t *)k_minisign_test_message,
                              msg_length, &comment, &comment_length) == NK_MINISIGN_VALID &&
              comment != NULL && comment_length == strlen(MINISIGN2_TEST_COMMENT) &&
              memcmp(comment, MINISIGN2_TEST_COMMENT, comment_length) == 0,
          "a minisign 2 signature verifies and returns its trusted comment", "minisign2");
    check(minisign2_check(&key, crlf, k_minisign_test_message, msg_length) == NK_MINISIGN_VALID,
          "CRLF line ends verify too", "minisign2");
    {
        size_t n = strlen(sig);
        sig[n - 1u] = '\0';
        check(minisign2_check(&key, sig, k_minisign_test_message, msg_length) == NK_MINISIGN_VALID,
              "no final line end verifies too", "minisign2");
        sig[n - 1u] = '\n';
    }
    /* The checksum file: one changed byte, one byte short. */
    {
        char changed[sizeof(k_minisign_test_message)];
        memcpy(changed, k_minisign_test_message, sizeof(changed));
        changed[0] = '3';
        check(minisign2_check(&key, sig, changed, msg_length) == NK_MINISIGN_BAD_SIGNATURE,
              "a changed checksum file is refused", "minisign2");
        check(minisign2_check(&key, sig, k_minisign_test_message, msg_length - 1u) ==
                  NK_MINISIGN_BAD_SIGNATURE,
              "a truncated checksum file is refused", "minisign2");
    }
    /* The trusted comment is covered by the one signature. */
    bad = edited(sig, "windows-x64 zip", "windows-x86 zip");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_BAD_SIGNATURE,
          "a changed trusted comment is refused", "minisign2");
    free(bad);
    bad = edited(sig, "TEST-ONLY key\n", "TEST-ONLY ke\n\n");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_BAD_SIGNATURE,
          "a shortened trusted comment is refused", "minisign2");
    free(bad);
    bad = edited(sig, "from minisign2", "FROM MINISIGN2");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_VALID,
          "the untrusted comment is not checked", "minisign2");
    free(bad);
    /* Keys: another key ID, the right ID on another key, another signer. */
    other = key;
    other.key_id[0] ^= 0x01u;
    check(minisign2_check(&other, sig, k_minisign_test_message, msg_length) ==
              NK_MINISIGN_UNKNOWN_KEY,
          "a signature by another key ID is refused before any check", "minisign2");
    for (size_t b = 1; b < NK_MINISIGN_KEY_ID_BYTES; ++b) {
        other = key;
        other.key_id[b] ^= 0x80u;
        check(minisign2_check(&other, sig, k_minisign_test_message, msg_length) ==
                  NK_MINISIGN_UNKNOWN_KEY,
              "a key ID that differs in any one byte is another key", "minisign2");
    }
    other = key;
    other.public_key[20] ^= 0x01u;
    check(minisign2_check(&other, sig, k_minisign_test_message, msg_length) ==
              NK_MINISIGN_BAD_SIGNATURE,
          "another public key with the same ID is refused", "minisign2");
    minisign2_test_signer("Nakagawa Recomp TEST-ONLY stranger key", &stranger);
    memcpy(stranger.key.key_id, key.key_id, NK_MINISIGN_KEY_ID_BYTES);
    {
        char *foreign = minisign2_test_sign(&stranger, (const uint8_t *)k_minisign_test_message,
                                            msg_length, MINISIGN2_TEST_COMMENT, "\n");
        check(foreign != NULL && minisign2_check(&key, foreign, k_minisign_test_message,
                                                 msg_length) == NK_MINISIGN_BAD_SIGNATURE,
              "a valid signature by another key that claims this key's ID is refused",
              "minisign2");
        check(foreign != NULL && minisign2_check(&stranger.key, foreign, k_minisign_test_message,
                                                 msg_length) == NK_MINISIGN_VALID,
              "that signature verifies with its own key", "minisign2");
        free(foreign);
    }
    /* Cut short anywhere before the final line end: never valid. Every cut that keeps
       the signature line whole lands in the trusted comment, which the signature covers. */
    {
        size_t n = strlen(sig);
        size_t valid = 0;
        for (size_t cut = 0; cut + 1u < n; ++cut) {
            if (nk_minisign2_verify(&key, sig, cut, (const uint8_t *)k_minisign_test_message,
                                    msg_length, NULL, NULL) == NK_MINISIGN_VALID) {
                ++valid;
            }
        }
        check(valid == 0u, "a signature cut short is refused", "minisign2");
    }
    /* One changed character in each part of the base64 signature (R, FORS, hypertree). */
    {
        static const size_t positions[] = {20u, 60u, 3000u, 9000u, 10480u};
        const char *line = strchr(sig, '\n') + 1;
        for (size_t p = 0; p < sizeof(positions) / sizeof(positions[0]); ++p) {
            char *copy = (char *)malloc(strlen(sig) + 1u);
            if (copy == NULL) continue;
            memcpy(copy, sig, strlen(sig) + 1u);
            copy[(size_t)(line - sig) + positions[p]] =
                copy[(size_t)(line - sig) + positions[p]] == 'A' ? 'B' : 'A';
            check(minisign2_check(&key, copy, k_minisign_test_message, msg_length) ==
                      NK_MINISIGN_BAD_SIGNATURE,
                  "a changed signature character is refused", "minisign2");
            free(copy);
        }
    }
    /* Malformed: wrong prefixes, an Ed25519 signature, a fourth line, the algorithm. */
    bad = edited(sig, "untrusted comment:", "untrusted_comment:");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_MALFORMED,
          "a wrong first-line prefix is refused", "minisign2");
    free(bad);
    bad = edited(sig, "trusted comment: nakagawa", "trusted_comment: nakagawa");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_MALFORMED,
          "a wrong trusted-comment prefix is refused", "minisign2");
    free(bad);
    {
        size_t n = strlen(sig);
        char *longer = (char *)malloc(n + 8u);
        if (longer != NULL) {
            memcpy(longer, sig, n);
            memcpy(longer + n, "extra\n", 7u);
            check(minisign2_check(&key, longer, k_minisign_test_message, msg_length) ==
                      NK_MINISIGN_MALFORMED,
                  "a line after the trusted comment is refused", "minisign2");
            free(longer);
        }
    }
    /* A CR inside a line fails, even in the untrusted comment the signature leaves out. */
    bad = edited(sig, "from minisign2", "from\rminisign2");
    check(bad != NULL && minisign2_check(&key, bad, k_minisign_test_message, msg_length) ==
                             NK_MINISIGN_MALFORMED,
          "a CR inside a line is refused", "minisign2");
    free(bad);
    /* minisign's limit: a trusted comment of 8173 bytes fits its 8192-byte line with the
       prefix and CRLF; one byte more is refused before any check, though signed. */
    {
        char *comment_text = (char *)malloc(8175u);
        if (comment_text != NULL) {
            memset(comment_text, 'c', 8174u);
            comment_text[8173] = '\0';
            char *at_limit = minisign2_test_sign(&signer, (const uint8_t *)k_minisign_test_message,
                                                 msg_length, comment_text, "\n");
            comment_text[8173] = 'c';
            comment_text[8174] = '\0';
            char *over = minisign2_test_sign(&signer, (const uint8_t *)k_minisign_test_message,
                                             msg_length, comment_text, "\n");
            check(at_limit != NULL && minisign2_check(&key, at_limit, k_minisign_test_message,
                                                      msg_length) == NK_MINISIGN_VALID,
                  "a signed trusted comment of 8173 bytes verifies", "minisign2");
            check(over != NULL && minisign2_check(&key, over, k_minisign_test_message,
                                                  msg_length) == NK_MINISIGN_MALFORMED,
                  "a signed trusted comment of 8174 bytes is refused", "minisign2");
            free(at_limit);
            free(over);
            free(comment_text);
        }
    }
    {
        /* "SL" relabelled "SM" ("U0w" becomes "U00"): another algorithm. */
        const char *line = strchr(sig, '\n') + 1;
        char *copy = (char *)malloc(strlen(sig) + 1u);
        if (copy != NULL) {
            memcpy(copy, sig, strlen(sig) + 1u);
            copy[(size_t)(line - sig) + 2u] = '0';
            check(minisign2_check(&key, copy, k_minisign_test_message, msg_length) ==
                      NK_MINISIGN_MALFORMED,
                  "an unknown signature algorithm is refused", "minisign2");
            free(copy);
        }
    }
    check(minisign2_check(&key, k_minisign_test_prehashed, k_minisign_test_message, msg_length) ==
              NK_MINISIGN_MALFORMED,
          "an Ed25519 .minisig is not a minisign 2 signature", "minisign2");
    check(nk_minisign_parse_key(k_minisign_test_pub, strlen(k_minisign_test_pub), &classic) &&
              minisign_check(&classic, sig, k_minisign_test_message, msg_length) ==
                  NK_MINISIGN_MALFORMED,
          "a .minisig2 is not an Ed25519 signature", "minisign2");
    check(nk_minisign2_verify(NULL, sig, strlen(sig), (const uint8_t *)k_minisign_test_message,
                              msg_length, NULL, NULL) == NK_MINISIGN_MALFORMED &&
              nk_minisign2_verify(&key, NULL, 0u, (const uint8_t *)k_minisign_test_message,
                                  msg_length, NULL, NULL) == NK_MINISIGN_MALFORMED &&
              nk_minisign2_verify(&key, sig, strlen(sig), NULL, msg_length, NULL, NULL) ==
                  NK_MINISIGN_MALFORMED,
          "NULL arguments are refused", "minisign2");
    free(sig);
    free(crlf);
    printf("nk_sig selftest: minisign 2 signatures OK\n");
}

int main(void) {
    const size_t count = sizeof(k_vectors) / sizeof(k_vectors[0]);
    size_t v;
    size_t pub_len = 0;
    size_t sig_len = 0;
    size_t msg_len = 0;
    uint8_t *other_pub = NULL;

    for (v = 0; v < count; ++v) {
        const SigVector *t = &k_vectors[v];
        uint8_t *pub = decode_hex(t->pub_hex, &pub_len);
        uint8_t *sig = decode_hex(t->sig_hex, &sig_len);
        uint8_t *msg = decode_hex(t->msg_hex, &msg_len);
        uint8_t bad_sig[64];
        uint8_t bad_pub[32];
        if (pub == NULL || sig == NULL || msg == NULL || pub_len != 32u || sig_len != 64u) {
            check(0, "vector decodes", t->name);
            free(pub);
            free(sig);
            free(msg);
            continue;
        }
        check(nk_ed25519_verify(sig, pub, msg, msg_len), "valid signature accepted", t->name);
        if (msg_len == 0u) {
            check(nk_ed25519_verify(sig, pub, NULL, 0u), "NULL empty message accepted", t->name);
        } else {
            uint8_t *flip = (uint8_t *)malloc(msg_len);
            if (flip != NULL) {
                memcpy(flip, msg, msg_len);
                flip[msg_len - 1u] ^= 0x01u;
                check(!nk_ed25519_verify(sig, pub, flip, msg_len), "flipped message bit rejected",
                      t->name);
                free(flip);
            }
            check(!nk_ed25519_verify(sig, pub, msg, msg_len - 1u), "truncated message rejected",
                  t->name);
            check(!nk_ed25519_verify(sig, pub, msg, 0u), "zero-length message rejected", t->name);
            check(!nk_ed25519_verify(sig, pub, NULL, msg_len), "NULL message with length rejected",
                  t->name);
        }
        memcpy(bad_sig, sig, 64u);
        bad_sig[0] ^= 0x01u;   /* R */
        check(!nk_ed25519_verify(bad_sig, pub, msg, msg_len), "flipped R bit rejected", t->name);
        memcpy(bad_sig, sig, 64u);
        bad_sig[40] ^= 0x01u;  /* S */
        check(!nk_ed25519_verify(bad_sig, pub, msg, msg_len), "flipped S bit rejected", t->name);
        memcpy(bad_sig, sig, 64u);
        add_order_to_s(bad_sig);
        check(!nk_ed25519_verify(bad_sig, pub, msg, msg_len), "non-canonical S (S + L) rejected",
              t->name);
        memcpy(bad_pub, pub, 32u);
        bad_pub[0] ^= 0x01u;
        check(!nk_ed25519_verify(sig, bad_pub, msg, msg_len), "flipped key bit rejected", t->name);
        if (other_pub != NULL) {
            check(!nk_ed25519_verify(sig, other_pub, msg, msg_len), "another vector's key rejected",
                  t->name);
        }
        check(!nk_ed25519_verify(NULL, pub, msg, msg_len), "NULL signature rejected", t->name);
        check(!nk_ed25519_verify(sig, NULL, msg, msg_len), "NULL key rejected", t->name);
        free(other_pub);
        other_pub = pub;
        free(sig);
        free(msg);
    }
    free(other_pub);
    test_minisign();
    test_slhdsa();
    test_minisign2();

    if (g_failures != 0) {
        fprintf(stderr, "nk_sig selftest: %d failure(s)\n", g_failures);
        return 1;
    }
    printf("nk_sig selftest: %u RFC 8032 vectors OK\n", (unsigned)count);
    return 0;
}
