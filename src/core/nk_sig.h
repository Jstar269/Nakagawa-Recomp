/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#ifndef NK_SIG_H
#define NK_SIG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NK_ED25519_SIGNATURE_BYTES 64u
#define NK_ED25519_PUBLIC_KEY_BYTES 32u

/* Checks an Ed25519 (RFC 8032, pure, no context) signature over msg[0..len).
 * Returns true only when the signature is valid for that public key; a NULL
 * signature or key, or a NULL msg with a nonzero len, is false. msg may be NULL
 * when len is 0. Verification only: this module holds no key, signs nothing and
 * makes no connection. The primitive is Monocypher's crypto_ed25519_check
 * (third_party/monocypher/), which rejects a non-canonical S (S >= L). */
bool nk_ed25519_verify(const uint8_t sig[NK_ED25519_SIGNATURE_BYTES],
                       const uint8_t pub[NK_ED25519_PUBLIC_KEY_BYTES],
                       const uint8_t *msg, size_t len);

/* ---- minisign ----------------------------------------------------------------------
 *
 * The signature and public-key formats of minisign (github.com/jedisct1/minisign,
 * checked against release 0.12), so a file signed offline with the stock minisign
 * tool can be checked here. A public key is the line
 *
 *     base64("Ed" || key ID (8 bytes) || Ed25519 public key (32 bytes))
 *
 * optionally after an "untrusted comment: " line, as `minisign -G` writes it. A
 * signature file has four lines:
 *
 *     untrusted comment: <anything; not signed, never read>
 *     base64(algorithm (2 bytes) || key ID (8 bytes) || signature (64 bytes))
 *     trusted comment: <text>
 *     base64(global signature (64 bytes))
 *
 * The algorithm is "ED" (minisign's default: the signature covers the BLAKE2b-512
 * digest of the file) or "Ed" (the legacy form, `minisign -l`: it covers the file
 * itself). The global signature covers the 64 signature bytes followed by the
 * trusted comment's bytes, so the comment cannot be changed either. Lines end in
 * LF or CRLF (minisign on Windows writes CRLF). Parsing is strict: base64 must be
 * canonical and exactly the expected length, and a NUL or a stray CR fails. */

#define NK_MINISIGN_KEY_ID_BYTES 8u

typedef struct {
    uint8_t key_id[NK_MINISIGN_KEY_ID_BYTES];
    uint8_t public_key[NK_ED25519_PUBLIC_KEY_BYTES];
} NkMinisignKey;

typedef enum {
    NK_MINISIGN_VALID = 0,
    NK_MINISIGN_MALFORMED,       /* not a minisign signature file, or an unknown algorithm */
    NK_MINISIGN_UNKNOWN_KEY,     /* made with another key: its key ID is not this key's */
    NK_MINISIGN_BAD_SIGNATURE,   /* the signature over the file does not verify */
    NK_MINISIGN_BAD_COMMENT      /* the global signature over the trusted comment does not */
} NkMinisignResult;

/* Reads a minisign public key: a whole `minisign -G` .pub file, or only its base64
   line. Trailing line ends are allowed; anything else after the key line fails. */
bool nk_minisign_parse_key(const char *text, size_t length, NkMinisignKey *out);

/* Checks a minisign signature file (signature[0..signature_length)) over
   msg[0..msg_length) with key. Only NK_MINISIGN_VALID means the file and the
   trusted comment are exactly what the key's holder signed. On VALID, when the
   pointers are given, *trusted_comment points into signature at the comment text
   (without its prefix or line end) and *trusted_comment_length is its length;
   otherwise they are set to NULL and 0. */
NkMinisignResult nk_minisign_verify(const NkMinisignKey *key, const char *signature,
                                    size_t signature_length, const uint8_t *msg,
                                    size_t msg_length, const char **trusted_comment,
                                    size_t *trusted_comment_length);

/* ---- SLH-DSA (FIPS 205) ------------------------------------------------------------
 *
 * Verification of SLH-DSA-SHA2-128s, the one parameter set minisign 2 uses: pure
 * SLH-DSA with a context string (FIPS 205 Algorithm 24, slh_verify), written from
 * FIPS 205 Algorithms 4, 5, 8, 11, 13, 17 and 20 with the SHA2 security-category-1
 * functions of its Section 11.2.1, on the project's SHA-256 (nk_shared_helpers.h).
 * Verification only: no key generation, no signing, no secret data. The tests run
 * it against NIST's ACVP SLH-DSA-sigVer-FIPS205 known answers. */

#define NK_SLHDSA_PUBLIC_KEY_BYTES 32u
#define NK_SLHDSA_SIGNATURE_BYTES 7856u

/* True only when sig[0..sig_length) is a valid SLH-DSA-SHA2-128s signature by pub over
   msg[0..msg_length) with the context string ctx[0..ctx_length). A signature of any
   other length, a context over 255 bytes, a NULL sig or pub, or a NULL msg or ctx with
   a nonzero length, is false. */
bool nk_slhdsa_sha2_128s_verify(const uint8_t *sig, size_t sig_length, const uint8_t *msg,
                                size_t msg_length, const uint8_t *ctx, size_t ctx_length,
                                const uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES]);

#ifdef NK_SIG_TEST_SIGNER
/* TEST-ONLY, compiled into the test programs alone (never the player): key generation
   from a 48-byte seed (SK.seed || SK.prf || PK.seed; sk is 64 bytes, FIPS 205's
   SK.seed || SK.prf || PK.seed || PK.root) and signing (FIPS 205 Algorithm 22;
   deterministic when addrnd is NULL, else hedged with its 16 bytes). Checked against
   NIST's ACVP keyGen and sigGen answers in tests/native/test_nk_sig.c. */
bool nk_slhdsa_sha2_128s_test_keygen(const uint8_t seed[48], uint8_t sk[64],
                                     uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES]);
bool nk_slhdsa_sha2_128s_test_sign(uint8_t sig[NK_SLHDSA_SIGNATURE_BYTES], const uint8_t *msg,
                                   size_t msg_length, const uint8_t *ctx, size_t ctx_length,
                                   const uint8_t sk[64], const uint8_t *addrnd);
#endif

/* ---- minisign 2 (post-quantum) ------------------------------------------------------
 *
 * The SLH-DSA formats minisign 2.0.0 added (src/minisign.h and src/minisign.c at
 * github.com/jedisct1/minisign tag 2.0.0), which `minisign -G` makes by default. A
 * public key (`minisign2.pub`) is the line
 *
 *     base64("SL" || key ID (8 bytes) || SLH-DSA-SHA2-128s public key (32 bytes))
 *
 * optionally after an "untrusted comment: " line. A signature file (`.minisig2`) has
 * three lines and no global signature:
 *
 *     untrusted comment: <anything; not signed, never read>
 *     base64("SL" || key ID (8 bytes) || signature (7856 bytes))
 *     trusted comment: <text>
 *
 * The one signature covers SHA-256 of the file followed by the trusted comment's
 * bytes, with the context string "minisign", so neither can be changed. Line and
 * base64 rules are those of the Ed25519 reader above. */

typedef struct {
    uint8_t key_id[NK_MINISIGN_KEY_ID_BYTES];
    uint8_t public_key[NK_SLHDSA_PUBLIC_KEY_BYTES];
} NkMinisign2Key;

/* Reads a minisign 2 SLH-DSA public key: a whole `minisign -G` minisign2.pub file, or
   only its base64 line. An Ed25519 ("Ed") key is refused. */
bool nk_minisign2_parse_key(const char *text, size_t length, NkMinisign2Key *out);

/* Checks a minisign 2 `.minisig2` file (signature[0..signature_length)) over
   msg[0..msg_length) with key. Returns NK_MINISIGN_VALID, NK_MINISIGN_MALFORMED (not
   such a file, or another algorithm such as an Ed25519 .minisig), NK_MINISIGN_UNKNOWN_KEY
   or NK_MINISIGN_BAD_SIGNATURE (the file or the trusted comment was changed); never
   NK_MINISIGN_BAD_COMMENT. The trusted comment is returned as nk_minisign_verify does. */
NkMinisignResult nk_minisign2_verify(const NkMinisign2Key *key, const char *signature,
                                     size_t signature_length, const uint8_t *msg,
                                     size_t msg_length, const char **trusted_comment,
                                     size_t *trusted_comment_length);

#ifdef __cplusplus
}
#endif

#endif /* NK_SIG_H */
