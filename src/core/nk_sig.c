/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 the Nakagawa Recomp authors */

#include "nk_sig.h"

#include "monocypher.h"
#include "monocypher-ed25519.h"
#include "nk_shared_helpers.h"   /* NkSha256: the project's one SHA-256 */

#include <string.h>

bool nk_ed25519_verify(const uint8_t sig[NK_ED25519_SIGNATURE_BYTES],
                       const uint8_t pub[NK_ED25519_PUBLIC_KEY_BYTES],
                       const uint8_t *msg, size_t len) {
    static const uint8_t empty[1] = {0};
    if (sig == NULL || pub == NULL || (msg == NULL && len != 0u)) {
        return false;
    }
    if (msg == NULL) {
        msg = empty;
    }
    /* crypto_ed25519_check returns 0 for a valid signature and -1 otherwise. */
    return crypto_ed25519_check(sig, pub, msg, len) == 0;
}

/* ---- minisign ---------------------------------------------------------------------- */

#define MINISIGN_UNTRUSTED_PREFIX "untrusted comment: "
#define MINISIGN_TRUSTED_PREFIX "trusted comment: "
/* minisign's TRUSTEDCOMMENTMAXBYTES (minisign.h): the "trusted comment: " line,
   with its prefix and line end, fits in 8192 bytes, so `minisign -S` refuses a
   longer comment and `minisign -V` cannot read one. */
#define MINISIGN_TRUSTED_LINE_MAX 8192u
#define MINISIGN_TRUSTED_COMMENT_MAX \
    (MINISIGN_TRUSTED_LINE_MAX - (sizeof(MINISIGN_TRUSTED_PREFIX) - 1u) - 2u)
/* Algorithm (2), key ID (8), Ed25519 public key or signature. */
#define MINISIGN_KEY_BYTES (2u + NK_MINISIGN_KEY_ID_BYTES + NK_ED25519_PUBLIC_KEY_BYTES)
#define MINISIGN_SIG_BYTES (2u + NK_MINISIGN_KEY_ID_BYTES + NK_ED25519_SIGNATURE_BYTES)

static int base64_value(char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* Standard base64 of exactly out_size bytes: the padded length, '=' only where
   the padding goes, and zero bits in what the padding drops (the one encoding
   minisign writes), else false. */
static bool base64_decode_exact(const char *text, size_t length, uint8_t *out,
                                size_t out_size) {
    size_t groups = (out_size + 2u) / 3u;
    size_t pad = groups * 3u - out_size;
    size_t used = 0;
    if (out_size == 0u || length != groups * 4u) return false;
    for (size_t g = 0; g < groups; g++) {
        uint32_t bits = 0;
        bool last = g + 1u == groups;
        for (size_t k = 0; k < 4u; k++) {
            char c = text[g * 4u + k];
            int value;
            if (last && k >= 4u - pad) {
                if (c != '=') return false;
                value = 0;
            } else if ((value = base64_value(c)) < 0) {
                return false;
            }
            bits = (bits << 6) | (uint32_t)value;
        }
        for (size_t k = 0; k < 3u; k++) {
            uint8_t byte = (uint8_t)(bits >> (16u - 8u * k));
            if (used < out_size) {
                out[used++] = byte;
            } else if (byte != 0u) {
                return false;   /* a non-canonical tail */
            }
        }
    }
    return true;
}

typedef struct {
    const char *text;
    size_t length;
    size_t pos;
} LineReader;

/* The next line without its LF or CRLF. A NUL or a CR inside a line fails. */
static bool read_line(LineReader *reader, const char **line, size_t *line_length) {
    size_t start = reader->pos;
    size_t end = start;
    if (start >= reader->length) return false;
    while (end < reader->length && reader->text[end] != '\n') end++;
    reader->pos = end < reader->length ? end + 1u : end;
    if (end > start && reader->text[end - 1u] == '\r') end--;
    for (size_t i = start; i < end; i++) {
        if (reader->text[i] == '\r' || reader->text[i] == '\0') return false;
    }
    *line = reader->text + start;
    *line_length = end - start;
    return true;
}

/* Nothing but line ends is left. */
static bool at_end(const LineReader *reader) {
    for (size_t i = reader->pos; i < reader->length; i++) {
        if (reader->text[i] != '\r' && reader->text[i] != '\n') return false;
    }
    return true;
}

static bool starts_with(const char *line, size_t length, const char *prefix) {
    size_t n = strlen(prefix);
    return length >= n && memcmp(line, prefix, n) == 0;
}

bool nk_minisign_parse_key(const char *text, size_t length, NkMinisignKey *out) {
    LineReader reader;
    const char *line;
    size_t line_length;
    uint8_t raw[MINISIGN_KEY_BYTES];
    if (text == NULL || out == NULL) return false;
    reader.text = text;
    reader.length = length;
    reader.pos = 0;
    if (!read_line(&reader, &line, &line_length)) return false;
    if (starts_with(line, line_length, MINISIGN_UNTRUSTED_PREFIX) &&
        !read_line(&reader, &line, &line_length)) {
        return false;
    }
    /* A public key is always "Ed": the algorithm byte of a signature says
       whether the file was prehashed, not the key. */
    if (!base64_decode_exact(line, line_length, raw, sizeof(raw)) || memcmp(raw, "Ed", 2) != 0 ||
        !at_end(&reader)) {
        return false;
    }
    memcpy(out->key_id, raw + 2, NK_MINISIGN_KEY_ID_BYTES);
    memcpy(out->public_key, raw + 2 + NK_MINISIGN_KEY_ID_BYTES, NK_ED25519_PUBLIC_KEY_BYTES);
    return true;
}

NkMinisignResult nk_minisign_verify(const NkMinisignKey *key, const char *signature,
                                    size_t signature_length, const uint8_t *msg,
                                    size_t msg_length, const char **trusted_comment,
                                    size_t *trusted_comment_length) {
    static const uint8_t empty[1] = {0};
    /* The global signature's message: the file signature, then the comment. */
    uint8_t signed_comment[NK_ED25519_SIGNATURE_BYTES + MINISIGN_TRUSTED_COMMENT_MAX];
    uint8_t sig[MINISIGN_SIG_BYTES];
    uint8_t global[NK_ED25519_SIGNATURE_BYTES];
    uint8_t digest[64];
    const uint8_t *file_signature = sig + 2 + NK_MINISIGN_KEY_ID_BYTES;
    LineReader reader;
    const char *line;
    const char *comment;
    size_t line_length;
    size_t comment_length;
    bool prehashed;
    bool ok;
    if (trusted_comment) *trusted_comment = NULL;
    if (trusted_comment_length) *trusted_comment_length = 0;
    if (key == NULL || signature == NULL || (msg == NULL && msg_length != 0u)) {
        return NK_MINISIGN_MALFORMED;
    }
    if (msg == NULL) msg = empty;
    reader.text = signature;
    reader.length = signature_length;
    reader.pos = 0;
    if (!read_line(&reader, &line, &line_length) ||
        !starts_with(line, line_length, MINISIGN_UNTRUSTED_PREFIX) ||
        !read_line(&reader, &line, &line_length) ||
        !base64_decode_exact(line, line_length, sig, sizeof(sig)) ||
        !read_line(&reader, &line, &line_length) ||
        !starts_with(line, line_length, MINISIGN_TRUSTED_PREFIX)) {
        return NK_MINISIGN_MALFORMED;
    }
    comment = line + (sizeof(MINISIGN_TRUSTED_PREFIX) - 1u);
    comment_length = line_length - (sizeof(MINISIGN_TRUSTED_PREFIX) - 1u);
    if (comment_length > MINISIGN_TRUSTED_COMMENT_MAX ||
        !read_line(&reader, &line, &line_length) ||
        !base64_decode_exact(line, line_length, global, sizeof(global)) || !at_end(&reader)) {
        return NK_MINISIGN_MALFORMED;
    }
    if (memcmp(sig, "ED", 2) == 0) {
        prehashed = true;
    } else if (memcmp(sig, "Ed", 2) == 0) {
        prehashed = false;
    } else {
        return NK_MINISIGN_MALFORMED;
    }
    if (memcmp(sig + 2, key->key_id, NK_MINISIGN_KEY_ID_BYTES) != 0) {
        return NK_MINISIGN_UNKNOWN_KEY;
    }
    if (prehashed) {
        /* minisign's crypto_generichash with the largest output: unkeyed BLAKE2b-512. */
        crypto_blake2b(digest, sizeof(digest), msg, msg_length);
        ok = nk_ed25519_verify(file_signature, key->public_key, digest, sizeof(digest));
    } else {
        ok = nk_ed25519_verify(file_signature, key->public_key, msg, msg_length);
    }
    if (!ok) return NK_MINISIGN_BAD_SIGNATURE;
    memcpy(signed_comment, file_signature, NK_ED25519_SIGNATURE_BYTES);
    memcpy(signed_comment + NK_ED25519_SIGNATURE_BYTES, comment, comment_length);
    if (!nk_ed25519_verify(global, key->public_key, signed_comment,
                           NK_ED25519_SIGNATURE_BYTES + comment_length)) {
        return NK_MINISIGN_BAD_COMMENT;
    }
    if (trusted_comment) *trusted_comment = comment;
    if (trusted_comment_length) *trusted_comment_length = comment_length;
    return NK_MINISIGN_VALID;
}

/* ---- SLH-DSA-SHA2-128s verification (FIPS 205) -------------------------------------
 *
 * Names follow FIPS 205. Parameters from its Table 2 for SLH-DSA-SHA2-128s; lg_w = 4,
 * so w = 16, len1 = 32 and len2 = 3 (Section 5). */

#define SLH_N 16u            /* n: hash output and seed bytes */
#define SLH_H 63u            /* h: total hypertree height */
#define SLH_D 7u             /* d: hypertree layers */
#define SLH_HP 9u            /* h': XMSS tree height, h / d */
#define SLH_A 12u            /* a: FORS tree height */
#define SLH_K 14u            /* k: FORS trees */
#define SLH_LGW 4u
#define SLH_W 16u
#define SLH_M 30u            /* m: message digest bytes */
#define SLH_LEN1 32u         /* 8n / lg_w */
#define SLH_LEN2 3u
#define SLH_LEN (SLH_LEN1 + SLH_LEN2)
#define SLH_ADRS_BYTES 22u   /* the compressed address ADRS^c (Section 11.2, Figure 18) */
#define SLH_MD_BYTES 21u     /* ceil(k * a / 8) */
#define SLH_TREE_BYTES 7u    /* ceil((h - h / d) / 8) */
#define SLH_LEAF_BYTES 2u    /* ceil(h / (8 d)) */
#define SLH_FORS_BYTES (SLH_K * (1u + SLH_A) * SLH_N)
#define SLH_XMSS_BYTES ((SLH_HP + SLH_LEN) * SLH_N)

/* ADRS types (FIPS 205 Section 4.2). */
#define SLH_WOTS_HASH 0u
#define SLH_WOTS_PK 1u
#define SLH_TREE 2u
#define SLH_FORS_TREE 3u
#define SLH_FORS_ROOTS 4u

typedef char slh_signature_size_check
    [(1u + SLH_K * (1u + SLH_A) + SLH_H + SLH_D * SLH_LEN) * SLH_N == NK_SLHDSA_SIGNATURE_BYTES
         ? 1 : -1];
typedef char slh_digest_size_check[SLH_MD_BYTES + SLH_TREE_BYTES + SLH_LEAF_BYTES == SLH_M ? 1 : -1];

typedef struct {
    NkSha256 seeded;   /* SHA-256 state after PK.seed || toByte(0, 64 - n) */
} SlhContext;

/* Compressed-address member functions (FIPS 205 Table 3). */
static void slh_put32(uint8_t *out, uint32_t value) {
    out[0] = (uint8_t)(value >> 24);
    out[1] = (uint8_t)(value >> 16);
    out[2] = (uint8_t)(value >> 8);
    out[3] = (uint8_t)value;
}

static uint32_t slh_get32(const uint8_t *in) {
    return ((uint32_t)in[0] << 24) | ((uint32_t)in[1] << 16) | ((uint32_t)in[2] << 8) |
           (uint32_t)in[3];
}

static void slh_set_layer(uint8_t adrs[SLH_ADRS_BYTES], uint32_t layer) {
    adrs[0] = (uint8_t)layer;
}

static void slh_set_tree(uint8_t adrs[SLH_ADRS_BYTES], uint64_t tree) {
    for (unsigned i = 0; i < 8u; i++) adrs[1u + i] = (uint8_t)(tree >> (56u - 8u * i));
}

static void slh_set_type_and_clear(uint8_t adrs[SLH_ADRS_BYTES], uint32_t type) {
    adrs[9] = (uint8_t)type;
    memset(adrs + 10, 0, SLH_ADRS_BYTES - 10u);
}

static void slh_set_key_pair(uint8_t adrs[SLH_ADRS_BYTES], uint32_t key_pair) {
    slh_put32(adrs + 10, key_pair);
}

/* setChainAddress and setTreeHeight share bytes 14..17; setHashAddress and
   setTreeIndex share bytes 18..21. */
static void slh_set_word1(uint8_t adrs[SLH_ADRS_BYTES], uint32_t value) {
    slh_put32(adrs + 14, value);
}

static void slh_set_word2(uint8_t adrs[SLH_ADRS_BYTES], uint32_t value) {
    slh_put32(adrs + 18, value);
}

/* F, H and T_l (Section 11.2.1): Trunc_n(SHA-256(PK.seed || toByte(0, 64 - n) ||
   ADRS^c || M)). The first block is the same for every call, so it is hashed once. */
static void slh_thash(const SlhContext *context, const uint8_t adrs[SLH_ADRS_BYTES],
                      const uint8_t *in, size_t in_length, uint8_t out[SLH_N]) {
    NkSha256 sha = context->seeded;
    uint8_t digest[32];
    nk_sha256_update(&sha, adrs, SLH_ADRS_BYTES);
    nk_sha256_update(&sha, in, in_length);
    nk_sha256_finish(&sha, digest);
    memcpy(out, digest, SLH_N);
}

/* base_2b (Algorithm 4). */
static void slh_base_2b(const uint8_t *x, unsigned b, unsigned out_length, uint32_t *out) {
    size_t in = 0;
    unsigned bits = 0;
    uint32_t total = 0;
    for (unsigned i = 0; i < out_length; i++) {
        while (bits < b) {
            total = (total << 8) | x[in++];
            bits += 8u;
        }
        bits -= b;
        out[i] = (total >> bits) & ((1u << b) - 1u);
    }
}

/* A Merkle authentication path from node at index idx up height levels (the loops of
   Algorithms 11 and 17). adrs carries the tree's type; its word 2 holds the index of
   the starting node on entry. */
static void slh_climb(const SlhContext *context, uint8_t adrs[SLH_ADRS_BYTES], uint32_t idx,
                      const uint8_t *auth, unsigned height, uint8_t node[SLH_N]) {
    uint8_t pair[2u * SLH_N];
    uint32_t index = slh_get32(adrs + 18);
    for (unsigned j = 0; j < height; j++) {
        slh_set_word1(adrs, j + 1u);
        if (((idx >> j) & 1u) == 0u) {
            index /= 2u;
            memcpy(pair, node, SLH_N);
            memcpy(pair + SLH_N, auth + j * SLH_N, SLH_N);
        } else {
            index = (index - 1u) / 2u;
            memcpy(pair, auth + j * SLH_N, SLH_N);
            memcpy(pair + SLH_N, node, SLH_N);
        }
        slh_set_word2(adrs, index);
        slh_thash(context, adrs, pair, sizeof(pair), node);
    }
}

/* wots_pkFromSig (Algorithm 8) with chain (Algorithm 5). */
static void slh_wots_pk_from_sig(const SlhContext *context, const uint8_t *sig,
                                 const uint8_t msg[SLH_N], uint8_t adrs[SLH_ADRS_BYTES],
                                 uint8_t pk[SLH_N]) {
    uint32_t digits[SLH_LEN];
    uint8_t csum_bytes[2];
    uint8_t chains[SLH_LEN * SLH_N];
    uint8_t pk_adrs[SLH_ADRS_BYTES];
    uint32_t csum = 0;
    slh_base_2b(msg, SLH_LGW, SLH_LEN1, digits);
    for (unsigned i = 0; i < SLH_LEN1; i++) csum += SLH_W - 1u - digits[i];
    csum <<= (8u - ((SLH_LEN2 * SLH_LGW) % 8u)) % 8u;
    csum_bytes[0] = (uint8_t)(csum >> 8);
    csum_bytes[1] = (uint8_t)csum;
    slh_base_2b(csum_bytes, SLH_LGW, SLH_LEN2, digits + SLH_LEN1);
    for (unsigned i = 0; i < SLH_LEN; i++) {
        uint8_t *node = chains + i * SLH_N;
        memcpy(node, sig + i * SLH_N, SLH_N);
        slh_set_word1(adrs, i);
        for (uint32_t j = digits[i]; j < SLH_W - 1u; j++) {
            slh_set_word2(adrs, j);
            slh_thash(context, adrs, node, SLH_N, node);
        }
    }
    memcpy(pk_adrs, adrs, SLH_ADRS_BYTES);
    slh_set_type_and_clear(pk_adrs, SLH_WOTS_PK);
    memcpy(pk_adrs + 10, adrs + 10, 4u);   /* setKeyPairAddress(ADRS.getKeyPairAddress()) */
    slh_thash(context, pk_adrs, chains, sizeof(chains), pk);
}

/* xmss_pkFromSig (Algorithm 11). */
static void slh_xmss_pk_from_sig(const SlhContext *context, uint32_t idx, const uint8_t *sig_xmss,
                                 const uint8_t msg[SLH_N], uint8_t adrs[SLH_ADRS_BYTES],
                                 uint8_t node[SLH_N]) {
    slh_set_type_and_clear(adrs, SLH_WOTS_HASH);
    slh_set_key_pair(adrs, idx);
    slh_wots_pk_from_sig(context, sig_xmss, msg, adrs, node);
    slh_set_type_and_clear(adrs, SLH_TREE);
    slh_set_word2(adrs, idx);
    slh_climb(context, adrs, idx, sig_xmss + SLH_LEN * SLH_N, SLH_HP, node);
}

/* fors_pkFromSig (Algorithm 17). */
static void slh_fors_pk_from_sig(const SlhContext *context, const uint8_t *sig_fors,
                                 const uint8_t md[SLH_MD_BYTES], uint8_t adrs[SLH_ADRS_BYTES],
                                 uint8_t pk[SLH_N]) {
    uint32_t indices[SLH_K];
    uint8_t roots[SLH_K * SLH_N];
    uint8_t roots_adrs[SLH_ADRS_BYTES];
    slh_base_2b(md, SLH_A, SLH_K, indices);
    for (unsigned i = 0; i < SLH_K; i++) {
        const uint8_t *part = sig_fors + i * (1u + SLH_A) * SLH_N;
        uint8_t *node = roots + i * SLH_N;
        slh_set_word1(adrs, 0);
        slh_set_word2(adrs, (i << SLH_A) + indices[i]);
        slh_thash(context, adrs, part, SLH_N, node);
        slh_climb(context, adrs, indices[i], part + SLH_N, SLH_A, node);
    }
    memcpy(roots_adrs, adrs, SLH_ADRS_BYTES);
    slh_set_type_and_clear(roots_adrs, SLH_FORS_ROOTS);
    memcpy(roots_adrs + 10, adrs + 10, 4u);
    slh_thash(context, roots_adrs, roots, sizeof(roots), pk);
}

/* slh_verify (Algorithm 24) and slh_verify_internal (Algorithm 20), with the message
   M given in two parts, M = m1 || m2. */
static bool slh_verify_parts(const uint8_t *sig, size_t sig_length, const uint8_t *ctx,
                             size_t ctx_length, const uint8_t *m1, size_t m1_length,
                             const uint8_t *m2, size_t m2_length,
                             const uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES]) {
    static const uint8_t zeros[64 - SLH_N] = {0};
    const uint8_t *pk_seed = pub;
    const uint8_t *pk_root;
    const uint8_t *r = sig;
    const uint8_t *sig_fors;
    const uint8_t *sig_ht;
    SlhContext context;
    NkSha256 sha;
    uint8_t inner[32];
    uint8_t digest[32];
    uint8_t prefix[2];
    uint8_t adrs[SLH_ADRS_BYTES];
    uint8_t node[SLH_N];
    uint8_t counter[4] = {0, 0, 0, 0};
    uint64_t idx_tree = 0;
    uint32_t idx_leaf;
    uint8_t difference = 0;
    if (sig == NULL || pub == NULL || sig_length != NK_SLHDSA_SIGNATURE_BYTES ||
        ctx_length > 255u || (ctx == NULL && ctx_length != 0u) ||
        (m1 == NULL && m1_length != 0u) || (m2 == NULL && m2_length != 0u)) {
        return false;
    }
    /* After the check: a refused call may pass a null signature or key. */
    pk_root = pub + SLH_N;
    sig_fors = sig + SLH_N;
    sig_ht = sig + SLH_N + SLH_FORS_BYTES;
    /* H_msg(R, PK.seed, PK.root, M') = MGF1-SHA-256(R || PK.seed ||
       SHA-256(R || PK.seed || PK.root || M'), m), M' = 0x00 || |ctx| || ctx || M. */
    prefix[0] = 0;
    prefix[1] = (uint8_t)ctx_length;
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, r, SLH_N);
    nk_sha256_update(&sha, pub, NK_SLHDSA_PUBLIC_KEY_BYTES);
    nk_sha256_update(&sha, prefix, sizeof(prefix));
    if (ctx_length) nk_sha256_update(&sha, ctx, ctx_length);
    if (m1_length) nk_sha256_update(&sha, m1, m1_length);
    if (m2_length) nk_sha256_update(&sha, m2, m2_length);
    nk_sha256_finish(&sha, inner);
    nk_sha256_init(&sha);   /* MGF1: m = 30 bytes fit in the first block, counter 0 */
    nk_sha256_update(&sha, r, SLH_N);
    nk_sha256_update(&sha, pk_seed, SLH_N);
    nk_sha256_update(&sha, inner, sizeof(inner));
    nk_sha256_update(&sha, counter, sizeof(counter));
    nk_sha256_finish(&sha, digest);
    for (unsigned i = 0; i < SLH_TREE_BYTES; i++) {
        idx_tree = (idx_tree << 8) | digest[SLH_MD_BYTES + i];
    }
    idx_tree &= ((uint64_t)1u << (SLH_H - SLH_HP)) - 1u;
    idx_leaf = (((uint32_t)digest[SLH_MD_BYTES + SLH_TREE_BYTES] << 8) |
                digest[SLH_MD_BYTES + SLH_TREE_BYTES + 1u]) & ((1u << SLH_HP) - 1u);

    nk_sha256_init(&context.seeded);
    nk_sha256_update(&context.seeded, pk_seed, SLH_N);
    nk_sha256_update(&context.seeded, zeros, sizeof(zeros));

    memset(adrs, 0, sizeof(adrs));
    slh_set_tree(adrs, idx_tree);
    slh_set_type_and_clear(adrs, SLH_FORS_TREE);
    slh_set_key_pair(adrs, idx_leaf);
    slh_fors_pk_from_sig(&context, sig_fors, digest, adrs, node);

    /* ht_verify (Algorithm 13). */
    memset(adrs, 0, sizeof(adrs));
    slh_set_tree(adrs, idx_tree);
    slh_xmss_pk_from_sig(&context, idx_leaf, sig_ht, node, adrs, node);
    for (unsigned j = 1; j < SLH_D; j++) {
        idx_leaf = (uint32_t)(idx_tree & ((1u << SLH_HP) - 1u));
        idx_tree >>= SLH_HP;
        slh_set_layer(adrs, j);
        slh_set_tree(adrs, idx_tree);
        slh_xmss_pk_from_sig(&context, idx_leaf, sig_ht + j * SLH_XMSS_BYTES, node, adrs, node);
    }
    for (unsigned i = 0; i < SLH_N; i++) difference |= (uint8_t)(node[i] ^ pk_root[i]);
    return difference == 0u;
}

bool nk_slhdsa_sha2_128s_verify(const uint8_t *sig, size_t sig_length, const uint8_t *msg,
                                size_t msg_length, const uint8_t *ctx, size_t ctx_length,
                                const uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES]) {
    return slh_verify_parts(sig, sig_length, ctx, ctx_length, msg, msg_length, NULL, 0u, pub);
}

#ifdef NK_SIG_TEST_SIGNER
/* ---- TEST-ONLY SLH-DSA-SHA2-128s key generation and signing --------------------------
 *
 * Compiled only into the test programs (NK_SIG_TEST_SIGNER), never into the player:
 * FIPS 205 Algorithms 6, 7, 9, 10, 12, 14, 15, 16, 18 and 19, so the tests can make
 * signatures with TEST-ONLY keys. The tests check it against NIST's ACVP keyGen and
 * sigGen known answers. It is plain and slow; nothing here is hardened for secrets. */

#define SLH_WOTS_PRF 5u
#define SLH_FORS_PRF 6u

typedef struct {
    SlhContext context;
    const uint8_t *sk_seed;
} SlhSigner;

/* PRF (Section 11.2.1): the same shape as F, over SK.seed. */
static void slh_prf(const SlhSigner *signer, const uint8_t adrs[SLH_ADRS_BYTES], uint8_t out[SLH_N]) {
    slh_thash(&signer->context, adrs, signer->sk_seed, SLH_N, out);
}

/* wots_pkGen (Algorithm 6) when digits is NULL, else wots_sign (Algorithm 7) into out. */
static void slh_wots_gen(const SlhSigner *signer, const uint32_t *digits, uint8_t adrs[SLH_ADRS_BYTES],
                         uint8_t *out) {
    uint8_t sk_adrs[SLH_ADRS_BYTES];
    uint8_t chains[SLH_LEN * SLH_N];
    memcpy(sk_adrs, adrs, SLH_ADRS_BYTES);
    slh_set_type_and_clear(sk_adrs, SLH_WOTS_PRF);
    memcpy(sk_adrs + 10, adrs + 10, 4u);
    for (unsigned i = 0; i < SLH_LEN; i++) {
        uint8_t *node = (digits ? out : chains) + i * SLH_N;
        uint32_t steps = digits ? digits[i] : SLH_W - 1u;
        slh_set_word1(sk_adrs, i);
        slh_prf(signer, sk_adrs, node);
        slh_set_word1(adrs, i);
        for (uint32_t j = 0; j < steps; j++) {
            slh_set_word2(adrs, j);
            slh_thash(&signer->context, adrs, node, SLH_N, node);
        }
    }
    if (!digits) {
        uint8_t pk_adrs[SLH_ADRS_BYTES];
        memcpy(pk_adrs, adrs, SLH_ADRS_BYTES);
        slh_set_type_and_clear(pk_adrs, SLH_WOTS_PK);
        memcpy(pk_adrs + 10, adrs + 10, 4u);
        slh_thash(&signer->context, pk_adrs, chains, sizeof(chains), out);
    }
}

/* xmss_node (Algorithm 9). */
static void slh_xmss_node(const SlhSigner *signer, uint32_t i, unsigned z,
                          uint8_t adrs[SLH_ADRS_BYTES], uint8_t out[SLH_N]) {
    uint8_t pair[2u * SLH_N];
    if (z == 0u) {
        slh_set_type_and_clear(adrs, SLH_WOTS_HASH);
        slh_set_key_pair(adrs, i);
        slh_wots_gen(signer, NULL, adrs, out);
        return;
    }
    slh_xmss_node(signer, 2u * i, z - 1u, adrs, pair);
    slh_xmss_node(signer, 2u * i + 1u, z - 1u, adrs, pair + SLH_N);
    slh_set_type_and_clear(adrs, SLH_TREE);
    slh_set_word1(adrs, z);
    slh_set_word2(adrs, i);
    slh_thash(&signer->context, adrs, pair, sizeof(pair), out);
}

/* xmss_sign (Algorithm 10): WOTS+ signature, then the authentication path. */
static void slh_xmss_sign(const SlhSigner *signer, const uint8_t msg[SLH_N], uint32_t idx,
                          uint8_t adrs[SLH_ADRS_BYTES], uint8_t *out) {
    uint32_t digits[SLH_LEN];
    uint8_t csum_bytes[2];
    uint32_t csum = 0;
    for (unsigned j = 0; j < SLH_HP; j++) {
        slh_xmss_node(signer, (idx >> j) ^ 1u, j, adrs, out + (SLH_LEN + j) * SLH_N);
    }
    slh_base_2b(msg, SLH_LGW, SLH_LEN1, digits);
    for (unsigned i = 0; i < SLH_LEN1; i++) csum += SLH_W - 1u - digits[i];
    csum <<= (8u - ((SLH_LEN2 * SLH_LGW) % 8u)) % 8u;
    csum_bytes[0] = (uint8_t)(csum >> 8);
    csum_bytes[1] = (uint8_t)csum;
    slh_base_2b(csum_bytes, SLH_LGW, SLH_LEN2, digits + SLH_LEN1);
    slh_set_type_and_clear(adrs, SLH_WOTS_HASH);
    slh_set_key_pair(adrs, idx);
    slh_wots_gen(signer, digits, adrs, out);
}

/* fors_skGen (Algorithm 14). */
static void slh_fors_sk(const SlhSigner *signer, const uint8_t adrs[SLH_ADRS_BYTES], uint32_t idx,
                        uint8_t out[SLH_N]) {
    uint8_t sk_adrs[SLH_ADRS_BYTES];
    memcpy(sk_adrs, adrs, SLH_ADRS_BYTES);
    slh_set_type_and_clear(sk_adrs, SLH_FORS_PRF);
    memcpy(sk_adrs + 10, adrs + 10, 4u);
    slh_set_word2(sk_adrs, idx);
    slh_prf(signer, sk_adrs, out);
}

/* fors_node (Algorithm 15). */
static void slh_fors_node(const SlhSigner *signer, uint32_t i, unsigned z,
                          uint8_t adrs[SLH_ADRS_BYTES], uint8_t out[SLH_N]) {
    uint8_t pair[2u * SLH_N];
    if (z == 0u) {
        uint8_t sk[SLH_N];
        slh_fors_sk(signer, adrs, i, sk);
        slh_set_word1(adrs, 0);
        slh_set_word2(adrs, i);
        slh_thash(&signer->context, adrs, sk, SLH_N, out);
        return;
    }
    slh_fors_node(signer, 2u * i, z - 1u, adrs, pair);
    slh_fors_node(signer, 2u * i + 1u, z - 1u, adrs, pair + SLH_N);
    slh_set_word1(adrs, z);
    slh_set_word2(adrs, i);
    slh_thash(&signer->context, adrs, pair, sizeof(pair), out);
}

static void slh_signer_init(SlhSigner *signer, const uint8_t sk[64]) {
    static const uint8_t zeros[64 - SLH_N] = {0};
    nk_sha256_init(&signer->context.seeded);
    nk_sha256_update(&signer->context.seeded, sk + 2u * SLH_N, SLH_N);
    nk_sha256_update(&signer->context.seeded, zeros, sizeof(zeros));
    signer->sk_seed = sk;
}

bool nk_slhdsa_sha2_128s_test_keygen(const uint8_t seed[48], uint8_t sk[64],
                                     uint8_t pub[NK_SLHDSA_PUBLIC_KEY_BYTES]) {
    SlhSigner signer;
    uint8_t adrs[SLH_ADRS_BYTES];
    if (seed == NULL || sk == NULL || pub == NULL) return false;
    memcpy(sk, seed, 3u * SLH_N);   /* SK.seed, SK.prf, PK.seed (Algorithm 18) */
    slh_signer_init(&signer, sk);
    memset(adrs, 0, sizeof(adrs));
    slh_set_layer(adrs, SLH_D - 1u);
    slh_xmss_node(&signer, 0, SLH_HP, adrs, sk + 3u * SLH_N);
    memcpy(pub, sk + 2u * SLH_N, NK_SLHDSA_PUBLIC_KEY_BYTES);
    return true;
}

bool nk_slhdsa_sha2_128s_test_sign(uint8_t sig[NK_SLHDSA_SIGNATURE_BYTES], const uint8_t *msg,
                                   size_t msg_length, const uint8_t *ctx, size_t ctx_length,
                                   const uint8_t sk[64], const uint8_t *addrnd) {
    const uint8_t *sk_prf = sk + SLH_N;
    const uint8_t *pk = sk + 2u * SLH_N;
    SlhSigner signer;
    NkSha256 sha;
    uint8_t block[64];
    uint8_t inner[32];
    uint8_t digest[32];
    uint8_t prefix[2];
    uint8_t adrs[SLH_ADRS_BYTES];
    uint8_t node[SLH_N];
    uint8_t counter[4] = {0, 0, 0, 0};
    uint64_t idx_tree = 0;
    uint32_t idx_leaf;
    uint32_t indices[SLH_K];
    uint8_t *out;
    if (sig == NULL || sk == NULL || ctx_length > 255u || (ctx == NULL && ctx_length != 0u) ||
        (msg == NULL && msg_length != 0u)) {
        return false;
    }
    prefix[0] = 0;
    prefix[1] = (uint8_t)ctx_length;
    /* R = PRF_msg(SK.prf, opt_rand, M') = Trunc_n(HMAC-SHA-256(SK.prf, opt_rand || M')),
       opt_rand = PK.seed when deterministic (Algorithm 22). */
    memset(block, 0x36, sizeof(block));
    for (unsigned i = 0; i < SLH_N; i++) block[i] ^= sk_prf[i];
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, block, sizeof(block));
    nk_sha256_update(&sha, addrnd ? addrnd : pk, SLH_N);
    nk_sha256_update(&sha, prefix, sizeof(prefix));
    if (ctx_length) nk_sha256_update(&sha, ctx, ctx_length);
    if (msg_length) nk_sha256_update(&sha, msg, msg_length);
    nk_sha256_finish(&sha, inner);
    memset(block, 0x5c, sizeof(block));
    for (unsigned i = 0; i < SLH_N; i++) block[i] ^= sk_prf[i];
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, block, sizeof(block));
    nk_sha256_update(&sha, inner, sizeof(inner));
    nk_sha256_finish(&sha, digest);
    memcpy(sig, digest, SLH_N);
    /* H_msg, as in slh_verify_parts. */
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, sig, SLH_N);
    nk_sha256_update(&sha, pk, NK_SLHDSA_PUBLIC_KEY_BYTES);
    nk_sha256_update(&sha, prefix, sizeof(prefix));
    if (ctx_length) nk_sha256_update(&sha, ctx, ctx_length);
    if (msg_length) nk_sha256_update(&sha, msg, msg_length);
    nk_sha256_finish(&sha, inner);
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, sig, SLH_N);
    nk_sha256_update(&sha, pk, SLH_N);
    nk_sha256_update(&sha, inner, sizeof(inner));
    nk_sha256_update(&sha, counter, sizeof(counter));
    nk_sha256_finish(&sha, digest);
    for (unsigned i = 0; i < SLH_TREE_BYTES; i++) {
        idx_tree = (idx_tree << 8) | digest[SLH_MD_BYTES + i];
    }
    idx_tree &= ((uint64_t)1u << (SLH_H - SLH_HP)) - 1u;
    idx_leaf = (((uint32_t)digest[SLH_MD_BYTES + SLH_TREE_BYTES] << 8) |
                digest[SLH_MD_BYTES + SLH_TREE_BYTES + 1u]) & ((1u << SLH_HP) - 1u);
    slh_signer_init(&signer, sk);

    /* fors_sign (Algorithm 16), then fors_pkFromSig for the message of the hypertree. */
    memset(adrs, 0, sizeof(adrs));
    slh_set_tree(adrs, idx_tree);
    slh_set_type_and_clear(adrs, SLH_FORS_TREE);
    slh_set_key_pair(adrs, idx_leaf);
    slh_base_2b(digest, SLH_A, SLH_K, indices);
    out = sig + SLH_N;
    for (unsigned i = 0; i < SLH_K; i++) {
        slh_fors_sk(&signer, adrs, (i << SLH_A) + indices[i], out);
        out += SLH_N;
        for (unsigned j = 0; j < SLH_A; j++) {
            slh_fors_node(&signer, (i << (SLH_A - j)) + ((indices[i] >> j) ^ 1u), j, adrs, out);
            out += SLH_N;
        }
    }
    slh_fors_pk_from_sig(&signer.context, sig + SLH_N, digest, adrs, node);

    /* ht_sign (Algorithm 12). */
    memset(adrs, 0, sizeof(adrs));
    slh_set_tree(adrs, idx_tree);
    for (unsigned j = 0; j < SLH_D; j++) {
        uint8_t *xmss = sig + SLH_N + SLH_FORS_BYTES + j * SLH_XMSS_BYTES;
        if (j > 0u) {
            idx_leaf = (uint32_t)(idx_tree & ((1u << SLH_HP) - 1u));
            idx_tree >>= SLH_HP;
            slh_set_layer(adrs, j);
            slh_set_tree(adrs, idx_tree);
        }
        slh_xmss_sign(&signer, node, idx_leaf, adrs, xmss);
        if (j + 1u < SLH_D) slh_xmss_pk_from_sig(&signer.context, idx_leaf, xmss, node, adrs, node);
    }
    return true;
}
#endif /* NK_SIG_TEST_SIGNER */

/* ---- minisign 2 --------------------------------------------------------------------- */

/* minisign's SLHDSA_CTX (src/minisign.h, 2.0.0). */
#define MINISIGN2_CONTEXT "minisign"
#define MINISIGN2_KEY_BYTES (2u + NK_MINISIGN_KEY_ID_BYTES + NK_SLHDSA_PUBLIC_KEY_BYTES)
#define MINISIGN2_SIG_BYTES (2u + NK_MINISIGN_KEY_ID_BYTES + NK_SLHDSA_SIGNATURE_BYTES)

bool nk_minisign2_parse_key(const char *text, size_t length, NkMinisign2Key *out) {
    LineReader reader;
    const char *line;
    size_t line_length;
    uint8_t raw[MINISIGN2_KEY_BYTES];
    if (text == NULL || out == NULL) return false;
    reader.text = text;
    reader.length = length;
    reader.pos = 0;
    if (!read_line(&reader, &line, &line_length)) return false;
    if (starts_with(line, line_length, MINISIGN_UNTRUSTED_PREFIX) &&
        !read_line(&reader, &line, &line_length)) {
        return false;
    }
    if (!base64_decode_exact(line, line_length, raw, sizeof(raw)) || memcmp(raw, "SL", 2) != 0 ||
        !at_end(&reader)) {
        return false;
    }
    memcpy(out->key_id, raw + 2, NK_MINISIGN_KEY_ID_BYTES);
    memcpy(out->public_key, raw + 2 + NK_MINISIGN_KEY_ID_BYTES, NK_SLHDSA_PUBLIC_KEY_BYTES);
    return true;
}

NkMinisignResult nk_minisign2_verify(const NkMinisign2Key *key, const char *signature,
                                     size_t signature_length, const uint8_t *msg,
                                     size_t msg_length, const char **trusted_comment,
                                     size_t *trusted_comment_length) {
    static const uint8_t empty[1] = {0};
    uint8_t sig[MINISIGN2_SIG_BYTES];
    uint8_t digest[32];
    NkSha256 sha;
    LineReader reader;
    const char *line;
    const char *comment;
    size_t line_length;
    size_t comment_length;
    if (trusted_comment) *trusted_comment = NULL;
    if (trusted_comment_length) *trusted_comment_length = 0;
    if (key == NULL || signature == NULL || (msg == NULL && msg_length != 0u)) {
        return NK_MINISIGN_MALFORMED;
    }
    if (msg == NULL) msg = empty;
    reader.text = signature;
    reader.length = signature_length;
    reader.pos = 0;
    if (!read_line(&reader, &line, &line_length) ||
        !starts_with(line, line_length, MINISIGN_UNTRUSTED_PREFIX) ||
        !read_line(&reader, &line, &line_length) ||
        !base64_decode_exact(line, line_length, sig, sizeof(sig)) ||
        !read_line(&reader, &line, &line_length) ||
        !starts_with(line, line_length, MINISIGN_TRUSTED_PREFIX)) {
        return NK_MINISIGN_MALFORMED;
    }
    comment = line + (sizeof(MINISIGN_TRUSTED_PREFIX) - 1u);
    comment_length = line_length - (sizeof(MINISIGN_TRUSTED_PREFIX) - 1u);
    if (comment_length > MINISIGN_TRUSTED_COMMENT_MAX || !at_end(&reader) ||
        memcmp(sig, "SL", 2) != 0) {
        return NK_MINISIGN_MALFORMED;
    }
    if (memcmp(sig + 2, key->key_id, NK_MINISIGN_KEY_ID_BYTES) != 0) {
        return NK_MINISIGN_UNKNOWN_KEY;
    }
    /* minisign 2's message: SHA-256 of the file, then the trusted comment. */
    nk_sha256_init(&sha);
    nk_sha256_update(&sha, msg, msg_length);
    nk_sha256_finish(&sha, digest);
    if (!slh_verify_parts(sig + 2 + NK_MINISIGN_KEY_ID_BYTES, NK_SLHDSA_SIGNATURE_BYTES,
                          (const uint8_t *)MINISIGN2_CONTEXT, sizeof(MINISIGN2_CONTEXT) - 1u,
                          digest, sizeof(digest), (const uint8_t *)comment, comment_length,
                          key->public_key)) {
        return NK_MINISIGN_BAD_SIGNATURE;
    }
    if (trusted_comment) *trusted_comment = comment;
    if (trusted_comment_length) *trusted_comment_length = comment_length;
    return NK_MINISIGN_VALID;
}
